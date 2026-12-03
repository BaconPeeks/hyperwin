/* Host HwGL backend powered by Mesa desktop OpenGL + Gallium Zink over Android Vulkan
 * (ANDROID_EMU_VK_LOADER_PATH -> vendor Vulkan / MaliVK / Vortek / wrappers).
 * Presents triple-buffered AHardwareBuffer frames directly to SurfaceControl, with clean
 * glReadPixels fallback for windowed/non-direct presents.
 */
#define _GNU_SOURCE
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hw_gl.h"
#include "hw_gl_driver.h"
#include "hwgpu_host.h"
#include "hwgpu_ring.h"

/* Mesa / Gallium headers */
#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "frontend/api.h"
#include "main/menums.h"
#include "state_tracker/st_context.h"
#include "glapi/glapi.h"
#include "util/format/u_formats.h"
#include "util/u_inlines.h"
#include "util/u_math.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "HwGL-Zink", __VA_ARGS__)

/* Declared in Mesa (gpu/work/mesa/src/mesa/main/framebuffer.c / state_tracker/st_manager.c) */
extern void st_manager_validate_framebuffers(struct st_context *st);

/* Patched helpers in Mesa Zink (gpu/host/hwpipe/zink-android.patch) */
struct sw_winsys;
extern struct pipe_screen *zink_create_screen(struct sw_winsys *winsys,
                                              const struct pipe_screen_config *config);
extern struct pipe_resource *zink_resource_from_ahb(struct pipe_screen *pscreen,
                                                    const struct pipe_resource *templ,
                                                    void *ahb_ptr);
extern void zink_resource_prepare_present(struct pipe_context *pctx,
                                          struct pipe_resource *pres);

/* GL constants & entrypoints resolved from libglapi.a (avoids desktop GL header collisions) */
#define GL_BACK                       0x0405
#define GL_RGBA                       0x1908
#define GL_UNSIGNED_BYTE              0x1401
#define GL_PACK_ROW_LENGTH            0x0D02
#define GL_PACK_SKIP_ROWS             0x0D03
#define GL_PACK_SKIP_PIXELS           0x0D04
#define GL_PACK_ALIGNMENT             0x0D05
#define GL_READ_BUFFER                0x0C02
#define GL_READ_FRAMEBUFFER           0x8CA8
#define GL_READ_FRAMEBUFFER_BINDING   0x8CAA
#define GL_PIXEL_PACK_BUFFER          0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING  0x88ED

typedef void (*PFN_glGetIntegerv)(uint32_t pname, int32_t *data);
typedef void (*PFN_glBindFramebuffer)(uint32_t target, uint32_t fb);
typedef void (*PFN_glBindBuffer)(uint32_t target, uint32_t buf);
typedef void (*PFN_glPixelStorei)(uint32_t pname, int32_t param);
typedef void (*PFN_glReadBuffer)(uint32_t src);
typedef void (*PFN_glReadPixels)(int32_t x, int32_t y, int32_t w, int32_t h,
                                 uint32_t format, uint32_t type, void *pixels);
typedef void (*PFN_glFlush)(void);

struct zink_drv {
    struct hwgl_driver base;
    pthread_mutex_t lock;
    struct pipe_screen *screen;
    struct pipe_frontend_screen fscreen;
    enum pipe_format zs_format;
    PFN_glGetIntegerv p_glGetIntegerv;
    PFN_glBindFramebuffer p_glBindFramebuffer;
    PFN_glBindBuffer p_glBindBuffer;
    PFN_glPixelStorei p_glPixelStorei;
    PFN_glReadBuffer p_glReadBuffer;
    PFN_glReadPixels p_glReadPixels;
    PFN_glFlush p_glFlush;
};

struct zink_ctx {
    struct pipe_frontend_drawable drawable; /* MUST be first or container_of */
    struct st_visual visual;
    struct zink_drv *drv;
    struct st_context *st;
    pthread_mutex_t lock;
    uint32_t width;
    uint32_t height;
    AHardwareBuffer *ahb[HWGPU_SCANOUT_BUFFERS];
    struct pipe_resource *present_res[HWGPU_SCANOUT_BUFFERS];
    struct pipe_resource *color_res[HWGPU_SCANOUT_BUFFERS];
    struct pipe_fence_handle *draw_fence[HWGPU_SCANOUT_BUFFERS];
    uint32_t buf_seq[HWGPU_SCANOUT_BUFFERS];
    struct pipe_resource *zs_res;
    uint32_t current_buf;
    uint32_t next_draw_buf;
    uint32_t next_seq;
    uint32_t current_ahb_idx;
    uint32_t diag_frames;
    uint32_t diag_no_buffer;
    uint32_t diag_fence_fd_ok;
    uint32_t diag_fence_fd_fail;
    uint64_t diag_flush_ns;
    uint64_t diag_copy_ns;
    uint64_t diag_submit_ns;
    uint64_t diag_fallback_wait_ns;
    uint64_t diag_show_ns;
    bool have_ahb;
    bool direct_active;
    bool current_is_ahb;
    bool flush_deferred;
};

static _Atomic uint32_t g_drawable_id = 1;

static uint64_t zink_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static enum pipe_format pick_zs_format(struct pipe_screen *screen) {
    static const enum pipe_format cands[] = {
        PIPE_FORMAT_Z24_UNORM_S8_UINT,
        PIPE_FORMAT_S8_UINT_Z24_UNORM,
        PIPE_FORMAT_Z32_FLOAT_S8X24_UINT,
        PIPE_FORMAT_Z24X8_UNORM,
        PIPE_FORMAT_Z32_FLOAT,
        PIPE_FORMAT_Z16_UNORM,
    };
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (screen->is_format_supported(screen, cands[i], PIPE_TEXTURE_2D, 0, 0,
                                        PIPE_BIND_DEPTH_STENCIL))
            return cands[i];
    }
    return PIPE_FORMAT_NONE;
}

static void free_drawable_buffers(struct pipe_screen *screen, struct zink_ctx *c) {
    for (uint32_t i = 0; i < HWGPU_SCANOUT_BUFFERS; i++) {
        if (c->color_res[i])
            pipe_resource_reference(&c->color_res[i], NULL);
        if (c->present_res[i])
            pipe_resource_reference(&c->present_res[i], NULL);
        if (c->draw_fence[i] && screen) {
            screen->fence_reference(screen, &c->draw_fence[i], NULL);
            c->draw_fence[i] = NULL;
        }
        if (c->ahb[i]) {
            AHardwareBuffer_release(c->ahb[i]);
            c->ahb[i] = NULL;
        }
        c->buf_seq[i] = 0;
    }
    if (c->zs_res)
        pipe_resource_reference(&c->zs_res, NULL);
    c->have_ahb = false;
    c->current_buf = 0;
    c->next_draw_buf = 0;
    c->next_seq = 0;
    c->current_ahb_idx = 0;
    c->current_is_ahb = false;
    (void)screen;
}

static bool alloc_drawable_buffers(struct zink_ctx *c, uint32_t width, uint32_t height) {
    struct pipe_screen *screen = c->drv->screen;
    free_drawable_buffers(screen, c);

    if (!width) width = 1;
    if (!height) height = 1;
    c->width = width;
    c->height = height;

    struct pipe_resource ctempl;
    memset(&ctempl, 0, sizeof ctempl);
    ctempl.target = PIPE_TEXTURE_2D;
    ctempl.format = PIPE_FORMAT_R8G8B8A8_UNORM;
    ctempl.width0 = width;
    ctempl.height0 = height;
    ctempl.depth0 = 1;
    ctempl.array_size = 1;
    ctempl.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_DISPLAY_TARGET;
    ctempl.usage = PIPE_USAGE_DEFAULT;

    bool all_ahb = true;
    for (uint32_t i = 0; i < HWGPU_SCANOUT_BUFFERS; i++) {
        AHardwareBuffer_Desc desc;
        memset(&desc, 0, sizeof desc);
        desc.width = width;
        desc.height = height;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                     AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                     AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        if (AHardwareBuffer_allocate(&desc, &c->ahb[i]) != 0) {
            desc.usage &= ~(uint64_t)AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
            if (AHardwareBuffer_allocate(&desc, &c->ahb[i]) != 0) {
                all_ahb = false;
                break;
            }
        }
        c->present_res[i] = zink_resource_from_ahb(screen, &ctempl, c->ahb[i]);
        if (!c->present_res[i]) {
            all_ahb = false;
            break;
        }
    }

    if (!all_ahb) {
        free_drawable_buffers(screen, c);
        c->color_res[0] = screen->resource_create(screen, &ctempl);
        if (!c->color_res[0])
            return false;
        c->have_ahb = false;
    } else {
        /* Keep the drawable off SurfaceFlinger's buffers. Direct presents copy the completed
         * frame into a released AHB when one is available, then rotate this private render ring
         * immediately so uncapped applications never wait for a display release fence. */
        for (uint32_t i = 0; i < HWGPU_SCANOUT_BUFFERS; i++) {
            c->color_res[i] = screen->resource_create(screen, &ctempl);
            if (!c->color_res[i]) {
                free_drawable_buffers(screen, c);
                return false;
            }
        }
        c->have_ahb = true;
    }

    if (c->visual.depth_stencil_format != PIPE_FORMAT_NONE) {
        struct pipe_resource ztempl;
        memset(&ztempl, 0, sizeof ztempl);
        ztempl.target = PIPE_TEXTURE_2D;
        ztempl.format = c->visual.depth_stencil_format;
        ztempl.width0 = width;
        ztempl.height0 = height;
        ztempl.depth0 = 1;
        ztempl.array_size = 1;
        ztempl.bind = PIPE_BIND_DEPTH_STENCIL;
        ztempl.usage = PIPE_USAGE_DEFAULT;
        c->zs_res = screen->resource_create(screen, &ztempl);
        if (!c->zs_res) {
            free_drawable_buffers(screen, c);
            return false;
        }
    }

    p_atomic_inc(&c->drawable.stamp);
    return true;
}

static bool zink_drawable_validate(struct st_context *st,
                                   struct pipe_frontend_drawable *drawable,
                                   const enum st_attachment_type *statts,
                                   unsigned count,
                                   struct pipe_resource **out,
                                   struct pipe_resource **resolve) {
    struct zink_ctx *c = (struct zink_ctx *)drawable;
    (void)st;
    pthread_mutex_lock(&c->lock);
    if (resolve) *resolve = NULL;
    for (unsigned i = 0; i < count; i++) {
        out[i] = NULL;
        switch (statts[i]) {
        case ST_ATTACHMENT_BACK_LEFT:
        case ST_ATTACHMENT_FRONT_LEFT:
            if (c->current_is_ahb && c->present_res[c->current_ahb_idx])
                pipe_resource_reference(&out[i], c->present_res[c->current_ahb_idx]);
            else if (c->color_res[c->current_buf])
                pipe_resource_reference(&out[i], c->color_res[c->current_buf]);
            break;
        case ST_ATTACHMENT_DEPTH_STENCIL:
            if (c->zs_res)
                pipe_resource_reference(&out[i], c->zs_res);
            break;
        default:
            break;
        }
    }
    pthread_mutex_unlock(&c->lock);
    return true;
}

static bool zink_drawable_flush_front(struct st_context *st,
                                      struct pipe_frontend_drawable *drawable,
                                      enum st_attachment_type statt) {
    (void)st;
    (void)drawable;
    (void)statt;
    return true;
}

static bool init_screen_locked(struct zink_drv *d) {
    if (d->screen)
        return true;

    d->screen = zink_create_screen(NULL, NULL);
    if (!d->screen) {
        LOG("zink_create_screen failed");
        return false;
    }
    memset(&d->fscreen, 0, sizeof d->fscreen);
    d->fscreen.screen = d->screen;
    d->zs_format = pick_zs_format(d->screen);

    d->p_glGetIntegerv = (PFN_glGetIntegerv)_mesa_glapi_get_proc_address("glGetIntegerv");
    d->p_glBindFramebuffer = (PFN_glBindFramebuffer)_mesa_glapi_get_proc_address("glBindFramebuffer");
    d->p_glBindBuffer = (PFN_glBindBuffer)_mesa_glapi_get_proc_address("glBindBuffer");
    d->p_glPixelStorei = (PFN_glPixelStorei)_mesa_glapi_get_proc_address("glPixelStorei");
    d->p_glReadBuffer = (PFN_glReadBuffer)_mesa_glapi_get_proc_address("glReadBuffer");
    d->p_glReadPixels = (PFN_glReadPixels)_mesa_glapi_get_proc_address("glReadPixels");
    d->p_glFlush = (PFN_glFlush)_mesa_glapi_get_proc_address("glFlush");

    const struct pipe_caps *caps = &d->screen->caps;
    LOG("Zink ready: %s (%s), GLSL %u (compat %u), MSAA/depth=%d",
        d->screen->get_name(d->screen), d->screen->get_vendor(d->screen),
        caps->glsl_feature_level, caps->glsl_feature_level_compatibility, (int)d->zs_format);
    return true;
}

static void drv_destroy(struct hwgl_driver *drv) {
    struct zink_drv *d = (struct zink_drv *)drv;
    if (!d) return;
    if (d->screen) {
        d->screen->destroy(d->screen);
        d->screen = NULL;
    }
    pthread_mutex_destroy(&d->lock);
    free(d);
}

static void *drv_create_context(struct hwgl_driver *drv,
                                const struct hwgl_ctx_cfg *cfg,
                                void *share_ctx) {
    struct zink_drv *d = (struct zink_drv *)drv;
    pthread_mutex_lock(&d->lock);
    if (!init_screen_locked(d)) {
        pthread_mutex_unlock(&d->lock);
        return NULL;
    }
    pthread_mutex_unlock(&d->lock);

    struct zink_ctx *c = (struct zink_ctx *)calloc(1, sizeof *c);
    if (!c) return NULL;
    pthread_mutex_init(&c->lock, NULL);
    c->drv = d;

    c->visual.buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK |
                            ST_ATTACHMENT_BACK_LEFT_MASK |
                            (d->zs_format != PIPE_FORMAT_NONE ? ST_ATTACHMENT_DEPTH_STENCIL_MASK : 0);
    c->visual.color_format = PIPE_FORMAT_R8G8B8A8_UNORM;
    c->visual.depth_stencil_format = d->zs_format;
    c->visual.accum_format = PIPE_FORMAT_NONE;
    c->visual.samples = 0;

    c->drawable.stamp = 1;
    c->drawable.ID = atomic_fetch_add(&g_drawable_id, 1);
    c->drawable.fscreen = &d->fscreen;
    c->drawable.visual = &c->visual;
    c->drawable.validate = zink_drawable_validate;
    c->drawable.flush_front = zink_drawable_flush_front;

    uint32_t w = cfg && cfg->width ? cfg->width : 1;
    uint32_t h = cfg && cfg->height ? cfg->height : 1;
    if (!alloc_drawable_buffers(c, w, h)) {
        pthread_mutex_destroy(&c->lock);
        free(c);
        return NULL;
    }

    struct st_context_attribs attribs;
    memset(&attribs, 0, sizeof attribs);
    attribs.profile = (cfg && cfg->profile == 1) ? API_OPENGL_CORE : API_OPENGL_COMPAT;
    attribs.major = (cfg && cfg->major) ? (int)cfg->major : 1;
    attribs.minor = cfg ? (int)cfg->minor : 0;
    attribs.visual = c->visual;

    enum st_context_error err = ST_CONTEXT_SUCCESS;
    struct zink_ctx *share = (struct zink_ctx *)share_ctx;
    pthread_mutex_lock(&d->lock);
    c->st = st_api_create_context(&d->fscreen, &attribs, &err, share ? share->st : NULL);
    pthread_mutex_unlock(&d->lock);
    if (!c->st) {
        LOG("st_api_create_context failed (profile=%u %u.%u err=%d)",
            cfg ? cfg->profile : 0, cfg ? cfg->major : 1, cfg ? cfg->minor : 0, (int)err);
        free_drawable_buffers(d->screen, c);
        pthread_mutex_destroy(&c->lock);
        free(c);
        return NULL;
    }
    return c;
}

static void drv_destroy_context(struct hwgl_driver *drv, void *ctx_ptr) {
    struct zink_drv *d = (struct zink_drv *)drv;
    struct zink_ctx *c = (struct zink_ctx *)ctx_ptr;
    if (!c) return;
    if (st_api_get_current() == c->st)
        st_api_make_current(NULL, NULL, NULL);
    if (c->st) {
        if (d->screen->fence_finish) {
            struct pipe_fence_handle *f = NULL;
            c->st->pipe->flush(c->st->pipe, &f, 0);
            if (f) {
                d->screen->fence_finish(d->screen, c->st->pipe, f, OS_TIMEOUT_INFINITE);
                d->screen->fence_reference(d->screen, &f, NULL);
            }
        }
        pthread_mutex_lock(&d->lock);
        st_destroy_context(c->st);
        pthread_mutex_unlock(&d->lock);
        c->st = NULL;
    }
    st_api_destroy_drawable(&c->drawable);
    free_drawable_buffers(d->screen, c);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static bool drv_make_current(struct hwgl_driver *drv, void *ctx_ptr, uint32_t width, uint32_t height) {
    (void)drv;
    struct zink_ctx *c = (struct zink_ctx *)ctx_ptr;
    if (!c)
        return st_api_make_current(NULL, NULL, NULL);
    if (width && height && (width != c->width || height != c->height)) {
        pthread_mutex_lock(&c->lock);
        alloc_drawable_buffers(c, width, height);
        pthread_mutex_unlock(&c->lock);
    }
    return st_api_make_current(c->st, &c->drawable, &c->drawable);
}

static bool drv_resize(struct hwgl_driver *drv, void *ctx_ptr, uint32_t width, uint32_t height) {
    (void)drv;
    struct zink_ctx *c = (struct zink_ctx *)ctx_ptr;
    if (!c || !width || !height) return false;
    if (width == c->width && height == c->height) return true;
    pthread_mutex_lock(&c->lock);
    bool ok = alloc_drawable_buffers(c, width, height);
    pthread_mutex_unlock(&c->lock);
    if (ok && st_api_get_current() == c->st)
        st_manager_validate_framebuffers(c->st);
    return ok;
}

static void *drv_get_proc(struct hwgl_driver *drv, const char *name) {
    (void)drv;
    return (void *)_mesa_glapi_get_proc_address(name);
}

static bool drv_direct_available(struct hwgl_driver *drv, void *ctx_ptr) {
    (void)drv;
    struct zink_ctx *c = (struct zink_ctx *)ctx_ptr;
    return c && c->have_ahb && hwgpu_host_gladio_direct_available() != 0;
}

static void validate_draw_target(struct zink_ctx *c) {
    p_atomic_inc(&c->drawable.stamp);
    if (st_api_get_current() == c->st)
        st_manager_validate_framebuffers(c->st);
}

static int find_output_buffer(struct zink_ctx *c, void *chan) {
    struct hwgpu_ctl *ctl = hwgpu_chan_ctl(chan);
    for (uint32_t i = 0; i < HWGPU_SCANOUT_BUFFERS; i++) {
        const uint32_t free_seq = __atomic_load_n(&ctl->scanout_free[i], __ATOMIC_ACQUIRE);
        if (free_seq == c->buf_seq[i]) return (int)i;
    }
    return -1;
}

static void select_next_draw_target(struct zink_ctx *c, void *chan, bool just_drew_private) {
    if (just_drew_private)
        c->current_buf = (c->current_buf + 1u) % HWGPU_SCANOUT_BUFFERS;

    const int ahb_idx = find_output_buffer(c, chan);
    if (ahb_idx >= 0) {
        c->current_is_ahb = true;
        c->current_ahb_idx = (uint32_t)ahb_idx;
        validate_draw_target(c);
        return;
    }

    c->current_is_ahb = false;
    if (c->draw_fence[c->current_buf] && c->drv->screen->fence_finish)
        c->drv->screen->fence_finish(c->drv->screen, c->st->pipe,
                                     c->draw_fence[c->current_buf], OS_TIMEOUT_INFINITE);
    if (c->draw_fence[c->current_buf])
        c->drv->screen->fence_reference(c->drv->screen, &c->draw_fence[c->current_buf], NULL);
    c->next_draw_buf = c->current_buf;
    validate_draw_target(c);
}

static bool valid_present_geom(const struct hwgl_present_info *p, uint32_t bw, uint32_t bh) {
    if (!p || !bw || !bh || p->width != bw || p->height != bh ||
        p->x < -8192 || p->x > 8192 || p->y < -8192 || p->y > 8192)
        return false;
    bool crop_empty = !p->crop[0] && !p->crop[1] && !p->crop[2] && !p->crop[3];
    return crop_empty || (p->crop[0] < p->crop[2] && p->crop[1] < p->crop[3] &&
                          p->crop[2] <= bw && p->crop[3] <= bh);
}

static void readback_default_fb(struct zink_drv *d, uint32_t fb_w, uint32_t fb_h,
                                uint32_t dst_w, uint32_t dst_h, uint8_t *dst) {
    if (!d->p_glReadPixels || !d->p_glGetIntegerv || !d->p_glPixelStorei ||
        !d->p_glBindFramebuffer || !d->p_glBindBuffer || !d->p_glReadBuffer)
        return;
    uint32_t rw = fb_w < dst_w ? fb_w : dst_w;
    uint32_t rh = fb_h < dst_h ? fb_h : dst_h;
    if (!rw || !rh) return;
    int32_t prev_fb = 0, prev_pbo = 0, prev_rb = 0;
    int32_t prev_align = 4, prev_row = 0, prev_sr = 0, prev_sp = 0;
    d->p_glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_fb);
    d->p_glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prev_pbo);
    d->p_glGetIntegerv(GL_PACK_ALIGNMENT, &prev_align);
    d->p_glGetIntegerv(GL_PACK_ROW_LENGTH, &prev_row);
    d->p_glGetIntegerv(GL_PACK_SKIP_ROWS, &prev_sr);
    d->p_glGetIntegerv(GL_PACK_SKIP_PIXELS, &prev_sp);

    d->p_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    d->p_glGetIntegerv(GL_READ_BUFFER, &prev_rb);
    d->p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    d->p_glPixelStorei(GL_PACK_ALIGNMENT, 1);
    d->p_glPixelStorei(GL_PACK_ROW_LENGTH, rw < dst_w ? (int32_t)dst_w : 0);
    d->p_glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    d->p_glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    d->p_glReadBuffer(GL_BACK);
    d->p_glReadPixels(0, 0, (int32_t)rw, (int32_t)rh, GL_RGBA, GL_UNSIGNED_BYTE, dst);

    d->p_glReadBuffer((uint32_t)prev_rb);
    d->p_glPixelStorei(GL_PACK_ALIGNMENT, prev_align);
    d->p_glPixelStorei(GL_PACK_ROW_LENGTH, prev_row);
    d->p_glPixelStorei(GL_PACK_SKIP_ROWS, prev_sr);
    d->p_glPixelStorei(GL_PACK_SKIP_PIXELS, prev_sp);
    d->p_glBindBuffer(GL_PIXEL_PACK_BUFFER, (uint32_t)prev_pbo);
    d->p_glBindFramebuffer(GL_READ_FRAMEBUFFER, (uint32_t)prev_fb);
}

static bool drv_present(struct hwgl_driver *drv, void *ctx_ptr, void *chan,
                        uint32_t slot, uint32_t generation,
                        const struct hwgl_present_info *p,
                        bool *out_direct, uint8_t *readback_rgba) {
    struct zink_drv *d = (struct zink_drv *)drv;
    struct zink_ctx *c = (struct zink_ctx *)ctx_ptr;
    if (out_direct) *out_direct = false;
    if (!c || !c->st || !p) return false;

    bool ok = true;
    bool want_direct = (p->flags & HWGL_PRESENT_DIRECT_WINDOW) && c->have_ahb &&
                       hwgpu_host_gladio_direct_available() && valid_present_geom(p, c->width, c->height);

    if (want_direct) {
        struct hwgpu_ctl *ctl = hwgpu_chan_ctl(chan);
        const bool drew_private = !c->current_is_ahb;
        const int out_idx = c->current_is_ahb ? (int)c->current_ahb_idx : find_output_buffer(c, chan);
        if (out_idx >= 0) {
            const uint32_t idx = (uint32_t)out_idx;
            struct pipe_context *pipe = c->st->pipe;
            struct pipe_resource *src = drew_private ? c->color_res[c->current_buf] : NULL;
            struct pipe_resource *dst = c->present_res[idx];
            const struct pipe_box full = {0, 0, 0, (int)c->width, (int)c->height, 1};
            uint64_t t0 = zink_now_ns();
            st_context_flush(c->st, 0, NULL, NULL, NULL);
            c->flush_deferred = false;
            c->diag_flush_ns += zink_now_ns() - t0;
            if (drew_private) {
                t0 = zink_now_ns();
                pipe->resource_copy_region(pipe, dst, 0, 0, 0, 0, src, 0, &full);
                c->diag_copy_ns += zink_now_ns() - t0;
            }
            zink_resource_prepare_present(pipe, dst);

            struct pipe_fence_handle *fence = NULL;
            t0 = zink_now_ns();
            pipe->flush(pipe, &fence, PIPE_FLUSH_FENCE_FD | PIPE_FLUSH_END_OF_FRAME);
            c->diag_submit_ns += zink_now_ns() - t0;
            int fence_fd = -1;
            if (fence) {
                if (d->screen->fence_get_fd)
                    fence_fd = d->screen->fence_get_fd(d->screen, fence);
                if (fence_fd >= 0) c->diag_fence_fd_ok++;
                else {
                    c->diag_fence_fd_fail++;
                    t0 = zink_now_ns();
                    if (d->screen->fence_finish)
                        d->screen->fence_finish(d->screen, pipe, fence, OS_TIMEOUT_INFINITE);
                    c->diag_fallback_wait_ns += zink_now_ns() - t0;
                }
                if (drew_private)
                    c->draw_fence[c->current_buf] = fence;
                else
                    d->screen->fence_reference(d->screen, &fence, NULL);
            }

            uint32_t seq = ++c->next_seq;
            if (!seq) seq = ++c->next_seq;
            c->buf_seq[idx] = seq;
            t0 = zink_now_ns();
            if (hwgpu_host_show_gladio_buffer(slot, generation, idx, seq, c->ahb[idx],
                                              c->width, c->height, p->x, p->y, c->width, c->height,
                                              p->crop, p->swap_interval > 0, fence_fd, 0)) {
                if (!c->direct_active)
                    LOG("channel %u: Zink direct AHB presents active (%ux%u)", slot, c->width, c->height);
                c->direct_active = true;
                if (out_direct) *out_direct = true;
            } else {
                __atomic_store_n(&ctl->scanout_free[idx], seq, __ATOMIC_RELEASE);
                c->direct_active = false;
                LOG("channel %u: Zink direct present rejected; falling back", slot);
            }
            c->diag_show_ns += zink_now_ns() - t0;
        } else {
            /* All composer buffers are in use. Keep rendering on the private drawable and drop
             * this scanout copy; the next released AHB will receive a newer complete frame. */
            st_context_flush(c->st, 0, NULL, NULL, NULL);
            struct pipe_fence_handle *fence = NULL;
            c->st->pipe->flush(c->st->pipe, &fence, PIPE_FLUSH_END_OF_FRAME);
            c->draw_fence[c->current_buf] = fence;
            c->diag_no_buffer++;
            if (out_direct) *out_direct = true;
        }
        if (++c->diag_frames == 240) {
            LOG("channel %u: direct-present240 avg us flush=%llu copy=%llu submit=%llu fence_wait=%llu show=%llu no_buffer=%u fence_fd=%u/%u",
                slot,
                (unsigned long long)(c->diag_flush_ns / 240 / 1000),
                (unsigned long long)(c->diag_copy_ns / 240 / 1000),
                (unsigned long long)(c->diag_submit_ns / 240 / 1000),
                (unsigned long long)(c->diag_fallback_wait_ns / 1000),
                (unsigned long long)(c->diag_show_ns / 240 / 1000),
                c->diag_no_buffer, c->diag_fence_fd_ok, c->diag_fence_fd_fail);
            c->diag_frames = 0;
            c->diag_no_buffer = c->diag_fence_fd_ok = c->diag_fence_fd_fail = 0;
            c->diag_flush_ns = c->diag_copy_ns = c->diag_submit_ns = 0;
            c->diag_fallback_wait_ns = c->diag_show_ns = 0;
        }
        if (c->direct_active || out_idx < 0) {
            hwgpu_host_note_game_present(1);
            select_next_draw_target(c, chan, drew_private);
            goto after_present;
        }
    }

    if (c->direct_active) {
        hwgpu_host_hide_game_buffer(slot);
        c->direct_active = false;
    }
    if (d->p_glFlush) {
        d->p_glFlush();
        c->flush_deferred = false;
    }
    if (readback_rgba) {
        readback_default_fb(d, c->width, c->height, p->width, p->height, readback_rgba);
        hwgpu_host_note_game_present(1);
    }
    hwgpu_host_pace_vsync(slot, p->swap_interval > 0);
    if (c->current_is_ahb) {
        c->current_is_ahb = false;
        if (c->draw_fence[c->current_buf] && d->screen->fence_finish)
            d->screen->fence_finish(d->screen, c->st->pipe,
                                    c->draw_fence[c->current_buf], OS_TIMEOUT_INFINITE);
        if (c->draw_fence[c->current_buf])
            d->screen->fence_reference(d->screen, &c->draw_fence[c->current_buf], NULL);
        validate_draw_target(c);
    }

after_present:
    if (ok && p->width && p->height && (p->width != c->width || p->height != c->height))
        drv_resize(drv, c, p->width, p->height);
    return ok;
}

static void drv_on_context_flush(struct hwgl_driver *drv, void *ctx_ptr) {
    (void)drv;
    struct zink_ctx *c = (struct zink_ctx *)ctx_ptr;
    if (!c || !c->flush_deferred || !c->st) return;
    st_context_flush(c->st, 0, NULL, NULL, NULL);
    struct pipe_fence_handle *fence = NULL;
    c->st->pipe->flush(c->st->pipe, &fence, 0);
    if (fence && c->drv->screen->fence_reference)
        c->drv->screen->fence_reference(c->drv->screen, &fence, NULL);
    c->flush_deferred = false;
}

static bool drv_defer_explicit_flush(struct hwgl_driver *drv, void *ctx_ptr) {
    (void)drv;
    struct zink_ctx *c = (struct zink_ctx *)ctx_ptr;
    if (!c || !c->direct_active) return false;
    c->flush_deferred = true;
    return true;
}

static const struct hwgl_driver_ops kZinkOps = {
    .abi_version = HWGL_DRIVER_ABI_VERSION,
    .name = "zink",
    .destroy = drv_destroy,
    .create_context = drv_create_context,
    .destroy_context = drv_destroy_context,
    .make_current = drv_make_current,
    .resize = drv_resize,
    .get_proc = drv_get_proc,
    .direct_available = drv_direct_available,
    .present = drv_present,
    .on_context_flush = drv_on_context_flush,
    .defer_explicit_flush = drv_defer_explicit_flush,
};

__attribute__((visibility("default")))
struct hwgl_driver *hwgl_driver_create(const char *arg) {
    (void)arg;
    struct zink_drv *d = (struct zink_drv *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->base.ops = &kZinkOps;
    pthread_mutex_init(&d->lock, NULL);
    pthread_mutex_lock(&d->lock);
    bool ok = init_screen_locked(d);
    pthread_mutex_unlock(&d->lock);
    if (!ok) {
        drv_destroy(&d->base);
        return NULL;
    }
    return &d->base;
}
