/* Generic EGL/GL .so backend adapter for HWGL (HWGPU_OPENGL_ICD), implementing hwgl_driver_ops
 * around any user-selected Android OpenGL or EGL/GLES shared library. */
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "egl_icd_adapter.h"
#include "hw_gl.h"
#include "hwgpu_host.h"
#include "hwgpu_ring.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "HwGL-ICD", __VA_ARGS__)

namespace {

using pfn_eglGetDisplay = EGLDisplay (*)(EGLNativeDisplayType);
using pfn_eglInitialize = EGLBoolean (*)(EGLDisplay, EGLint *, EGLint *);
using pfn_eglBindAPI = EGLBoolean (*)(EGLenum);
using pfn_eglChooseConfig = EGLBoolean (*)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
using pfn_eglCreateContext = EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
using pfn_eglDestroyContext = EGLBoolean (*)(EGLDisplay, EGLContext);
using pfn_eglCreatePbufferSurface = EGLSurface (*)(EGLDisplay, EGLConfig, const EGLint *);
using pfn_eglDestroySurface = EGLBoolean (*)(EGLDisplay, EGLSurface);
using pfn_eglMakeCurrent = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
using pfn_eglGetProcAddress = __eglMustCastToProperFunctionPointerType (*)(const char *);

using pfn_eglGetNativeClientBufferANDROID = EGLClientBuffer (EGLAPIENTRY *)(const AHardwareBuffer *);
using pfn_eglCreateImageKHR = EGLImageKHR (EGLAPIENTRY *)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
using pfn_eglDestroyImageKHR = EGLBoolean (EGLAPIENTRY *)(EGLDisplay, EGLImageKHR);
using pfn_glEGLImageTargetTexture2DOES = void (GL_APIENTRY *)(GLenum, void *);
using pfn_eglCreateSyncKHR = EGLSyncKHR (EGLAPIENTRY *)(EGLDisplay, EGLenum, const EGLint *);
using pfn_eglClientWaitSyncKHR = EGLint (EGLAPIENTRY *)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);
using pfn_eglDupNativeFenceFDANDROID = EGLint (EGLAPIENTRY *)(EGLDisplay, EGLSyncKHR);
using pfn_eglDestroySyncKHR = EGLBoolean (EGLAPIENTRY *)(EGLDisplay, EGLSyncKHR);

struct AdapterDrv {
    struct hwgl_driver base{};
    void *lib = nullptr;
    void *egl_lib = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    bool desktop_api = false;

    pfn_eglGetDisplay eglGetDisplay = nullptr;
    pfn_eglInitialize eglInitialize = nullptr;
    pfn_eglBindAPI eglBindAPI = nullptr;
    pfn_eglChooseConfig eglChooseConfig = nullptr;
    pfn_eglCreateContext eglCreateContext = nullptr;
    pfn_eglDestroyContext eglDestroyContext = nullptr;
    pfn_eglCreatePbufferSurface eglCreatePbufferSurface = nullptr;
    pfn_eglDestroySurface eglDestroySurface = nullptr;
    pfn_eglMakeCurrent eglMakeCurrent = nullptr;
    pfn_eglGetProcAddress eglGetProcAddress = nullptr;

    pfn_eglGetNativeClientBufferANDROID get_native_cb = nullptr;
    pfn_eglCreateImageKHR create_image = nullptr;
    pfn_eglDestroyImageKHR destroy_image = nullptr;
    pfn_glEGLImageTargetTexture2DOES target_tex = nullptr;
    pfn_eglCreateSyncKHR create_sync = nullptr;
    pfn_eglClientWaitSyncKHR wait_sync = nullptr;
    pfn_eglDupNativeFenceFDANDROID dup_fence = nullptr;
    pfn_eglDestroySyncKHR destroy_sync = nullptr;

    void (*p_glFlush)() = nullptr;
    void (*p_glFinish)() = nullptr;
    void (*p_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *) = nullptr;
    void (*p_glPixelStorei)(GLenum, GLint) = nullptr;
    void (*p_glBindBuffer)(GLenum, GLuint) = nullptr;
    void (*p_glBindFramebuffer)(GLenum, GLuint) = nullptr;
    void (*p_glGetIntegerv)(GLenum, GLint *) = nullptr;
    void (*p_glGenFramebuffers)(GLsizei, GLuint *) = nullptr;
    void (*p_glDeleteFramebuffers)(GLsizei, const GLuint *) = nullptr;
    void (*p_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
    void (*p_glGenRenderbuffers)(GLsizei, GLuint *) = nullptr;
    void (*p_glDeleteRenderbuffers)(GLsizei, const GLuint *) = nullptr;
    void (*p_glBindRenderbuffer)(GLenum, GLuint) = nullptr;
    void (*p_glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei) = nullptr;
    void (*p_glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint) = nullptr;
    GLenum (*p_glCheckFramebufferStatus)(GLenum) = nullptr;
    void (*p_glGenTextures)(GLsizei, GLuint *) = nullptr;
    void (*p_glDeleteTextures)(GLsizei, const GLuint *) = nullptr;
    void (*p_glBindTexture)(GLenum, GLuint) = nullptr;
    void (*p_glTexParameteri)(GLenum, GLenum, GLint) = nullptr;
    void (*p_glViewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
};

struct AdapterCtx {
    AdapterDrv *drv = nullptr;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    uint32_t width = 1;
    uint32_t height = 1;

    AHardwareBuffer *ahb[HWGPU_SCANOUT_BUFFERS]{};
    EGLImageKHR image[HWGPU_SCANOUT_BUFFERS]{};
    GLuint tex[HWGPU_SCANOUT_BUFFERS]{};
    uint32_t seq[HWGPU_SCANOUT_BUFFERS]{};
    GLuint fbo = 0;
    GLuint rbo_ds = 0;
    uint32_t current = 0;
    uint32_t next_seq = 0;
    bool have_ahb = false;
    bool direct_active = false;
};

template <typename Fn>
Fn resolve_sym(AdapterDrv *d, const char *name) {
    if (d->eglGetProcAddress) {
        if (auto p = d->eglGetProcAddress(name)) return reinterpret_cast<Fn>(p);
    }
    if (d->lib) {
        if (void *p = dlsym(d->lib, name)) return reinterpret_cast<Fn>(p);
    }
    if (d->egl_lib) {
        if (void *p = dlsym(d->egl_lib, name)) return reinterpret_cast<Fn>(p);
    }
    return nullptr;
}

void free_ahb_ring(AdapterCtx *c) {
    AdapterDrv *d = c->drv;
    if (c->fbo && d->p_glDeleteFramebuffers) { d->p_glDeleteFramebuffers(1, &c->fbo); c->fbo = 0; }
    if (c->rbo_ds && d->p_glDeleteRenderbuffers) { d->p_glDeleteRenderbuffers(1, &c->rbo_ds); c->rbo_ds = 0; }
    for (uint32_t i = 0; i < HWGPU_SCANOUT_BUFFERS; i++) {
        if (c->tex[i] && d->p_glDeleteTextures) { d->p_glDeleteTextures(1, &c->tex[i]); c->tex[i] = 0; }
        if (c->image[i] && d->destroy_image) { d->destroy_image(d->display, c->image[i]); c->image[i] = EGL_NO_IMAGE_KHR; }
        if (c->ahb[i]) { AHardwareBuffer_release(c->ahb[i]); c->ahb[i] = nullptr; }
        c->seq[i] = 0;
    }
    c->have_ahb = false;
}

void init_ahb_ring(AdapterCtx *c, uint32_t w, uint32_t h) {
    AdapterDrv *d = c->drv;
    free_ahb_ring(c);
    if (!d->get_native_cb || !d->create_image || !d->target_tex || !d->p_glGenFramebuffers ||
        !d->p_glFramebufferTexture2D || !d->p_glCheckFramebufferStatus)
        return;

    for (uint32_t i = 0; i < HWGPU_SCANOUT_BUFFERS; i++) {
        AHardwareBuffer_Desc desc{};
        desc.width = w;
        desc.height = h;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                     AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        if (AHardwareBuffer_allocate(&desc, &c->ahb[i]) != 0) {
            desc.usage &= ~(uint64_t)AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
            if (AHardwareBuffer_allocate(&desc, &c->ahb[i]) != 0) { free_ahb_ring(c); return; }
        }
        EGLClientBuffer cb = d->get_native_cb(c->ahb[i]);
        const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        c->image[i] = cb ? d->create_image(d->display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, attrs) : EGL_NO_IMAGE_KHR;
        if (!c->image[i]) { free_ahb_ring(c); return; }
        d->p_glGenTextures(1, &c->tex[i]);
        d->p_glBindTexture(GL_TEXTURE_2D, c->tex[i]);
        d->p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        d->p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        d->target_tex(GL_TEXTURE_2D, c->image[i]);
    }
    d->p_glGenFramebuffers(1, &c->fbo);
    d->p_glBindFramebuffer(GL_FRAMEBUFFER, c->fbo);
    d->p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->tex[0], 0);
    if (d->p_glGenRenderbuffers && d->p_glRenderbufferStorage && d->p_glFramebufferRenderbuffer) {
        d->p_glGenRenderbuffers(1, &c->rbo_ds);
        d->p_glBindRenderbuffer(GL_RENDERBUFFER, c->rbo_ds);
        d->p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, GLsizei(w), GLsizei(h));
        d->p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, c->rbo_ds);
        d->p_glBindRenderbuffer(GL_RENDERBUFFER, 0);
    }
    if (d->p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        free_ahb_ring(c);
        return;
    }
    c->current = 0;
    c->have_ahb = true;
    if (d->p_glViewport) d->p_glViewport(0, 0, GLsizei(w), GLsizei(h));
}

void icd_destroy(struct hwgl_driver *drv) {
    auto *d = reinterpret_cast<AdapterDrv *>(drv);
    if (!d) return;
    if (d->lib) dlclose(d->lib);
    if (d->egl_lib && d->egl_lib != d->lib) dlclose(d->egl_lib);
    delete d;
}

void *icd_create_context(struct hwgl_driver *drv, const struct hwgl_ctx_cfg *cfg, void *share_ctx) {
    auto *d = reinterpret_cast<AdapterDrv *>(drv);
    auto *share = reinterpret_cast<AdapterCtx *>(share_ctx);
    uint32_t w = (cfg && cfg->width) ? cfg->width : 1;
    uint32_t h = (cfg && cfg->height) ? cfg->height : 1;

    EGLint renderable = d->desktop_api ? EGL_OPENGL_BIT : EGL_OPENGL_ES3_BIT;
    if (d->eglBindAPI)
        d->eglBindAPI(d->desktop_api ? EGL_OPENGL_API : EGL_OPENGL_ES_API);

    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, renderable,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };
    EGLConfig ecfg = nullptr;
    EGLint cnt = 0;
    if (!d->eglChooseConfig(d->display, cfg_attrs, &ecfg, 1, &cnt) || cnt != 1)
        return nullptr;

    const EGLint pbuf_attrs[] = {EGL_WIDTH, EGLint(w), EGL_HEIGHT, EGLint(h), EGL_NONE};
    EGLSurface surf = d->eglCreatePbufferSurface(d->display, ecfg, pbuf_attrs);
    if (surf == EGL_NO_SURFACE) return nullptr;

    const EGLint es_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    const EGLint gl_attrs[] = {
        EGL_CONTEXT_MAJOR_VERSION, cfg && cfg->major ? EGLint(cfg->major) : 3,
        EGL_CONTEXT_MINOR_VERSION, cfg ? EGLint(cfg->minor) : 3,
        EGL_NONE
    };
    EGLContext ctx = d->eglCreateContext(d->display, ecfg, share ? share->ctx : EGL_NO_CONTEXT,
                                         d->desktop_api ? gl_attrs : es_attrs);
    if (ctx == EGL_NO_CONTEXT) {
        d->eglDestroySurface(d->display, surf);
        return nullptr;
    }

    auto *c = new AdapterCtx{};
    c->drv = d;
    c->ctx = ctx;
    c->surf = surf;
    c->width = w;
    c->height = h;
    d->eglMakeCurrent(d->display, surf, surf, ctx);
    d->p_glFlush = resolve_sym<void (*)()>(d, "glFlush");
    d->p_glFinish = resolve_sym<void (*)()>(d, "glFinish");
    d->p_glReadPixels = resolve_sym<void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)>(d, "glReadPixels");
    d->p_glPixelStorei = resolve_sym<void (*)(GLenum, GLint)>(d, "glPixelStorei");
    d->p_glBindBuffer = resolve_sym<void (*)(GLenum, GLuint)>(d, "glBindBuffer");
    d->p_glBindFramebuffer = resolve_sym<void (*)(GLenum, GLuint)>(d, "glBindFramebuffer");
    d->p_glGetIntegerv = resolve_sym<void (*)(GLenum, GLint *)>(d, "glGetIntegerv");
    d->p_glGenFramebuffers = resolve_sym<void (*)(GLsizei, GLuint *)>(d, "glGenFramebuffers");
    d->p_glDeleteFramebuffers = resolve_sym<void (*)(GLsizei, const GLuint *)>(d, "glDeleteFramebuffers");
    d->p_glFramebufferTexture2D = resolve_sym<void (*)(GLenum, GLenum, GLenum, GLuint, GLint)>(d, "glFramebufferTexture2D");
    d->p_glGenRenderbuffers = resolve_sym<void (*)(GLsizei, GLuint *)>(d, "glGenRenderbuffers");
    d->p_glDeleteRenderbuffers = resolve_sym<void (*)(GLsizei, const GLuint *)>(d, "glDeleteRenderbuffers");
    d->p_glBindRenderbuffer = resolve_sym<void (*)(GLenum, GLuint)>(d, "glBindRenderbuffer");
    d->p_glRenderbufferStorage = resolve_sym<void (*)(GLenum, GLenum, GLsizei, GLsizei)>(d, "glRenderbufferStorage");
    d->p_glFramebufferRenderbuffer = resolve_sym<void (*)(GLenum, GLenum, GLenum, GLuint)>(d, "glFramebufferRenderbuffer");
    d->p_glCheckFramebufferStatus = resolve_sym<GLenum (*)(GLenum)>(d, "glCheckFramebufferStatus");
    d->p_glGenTextures = resolve_sym<void (*)(GLsizei, GLuint *)>(d, "glGenTextures");
    d->p_glDeleteTextures = resolve_sym<void (*)(GLsizei, const GLuint *)>(d, "glDeleteTextures");
    d->p_glBindTexture = resolve_sym<void (*)(GLenum, GLuint)>(d, "glBindTexture");
    d->p_glTexParameteri = resolve_sym<void (*)(GLenum, GLenum, GLint)>(d, "glTexParameteri");
    d->p_glViewport = resolve_sym<void (*)(GLint, GLint, GLsizei, GLsizei)>(d, "glViewport");
    init_ahb_ring(c, w, h);
    d->eglMakeCurrent(d->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return c;
}

void icd_destroy_context(struct hwgl_driver *drv, void *ctx_ptr) {
    auto *d = reinterpret_cast<AdapterDrv *>(drv);
    auto *c = reinterpret_cast<AdapterCtx *>(ctx_ptr);
    if (!c) return;
    d->eglMakeCurrent(d->display, c->surf, c->surf, c->ctx);
    free_ahb_ring(c);
    d->eglMakeCurrent(d->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (c->ctx != EGL_NO_CONTEXT) d->eglDestroyContext(d->display, c->ctx);
    if (c->surf != EGL_NO_SURFACE) d->eglDestroySurface(d->display, c->surf);
    delete c;
}

bool icd_make_current(struct hwgl_driver *drv, void *ctx_ptr, uint32_t width, uint32_t height) {
    auto *d = reinterpret_cast<AdapterDrv *>(drv);
    auto *c = reinterpret_cast<AdapterCtx *>(ctx_ptr);
    if (!c) return d->eglMakeCurrent(d->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (!d->eglMakeCurrent(d->display, c->surf, c->surf, c->ctx)) return false;
    if (width && height && (width != c->width || height != c->height)) {
        c->width = width;
        c->height = height;
        init_ahb_ring(c, width, height);
    } else if (c->have_ahb && c->fbo && d->p_glBindFramebuffer) {
        d->p_glBindFramebuffer(GL_FRAMEBUFFER, c->fbo);
    }
    return true;
}

bool icd_resize(struct hwgl_driver *drv, void *ctx_ptr, uint32_t width, uint32_t height) {
    (void)drv;
    auto *c = reinterpret_cast<AdapterCtx *>(ctx_ptr);
    if (!c || !width || !height) return false;
    c->width = width;
    c->height = height;
    init_ahb_ring(c, width, height);
    return true;
}

void *icd_get_proc(struct hwgl_driver *drv, const char *name) {
    return resolve_sym<void *>(reinterpret_cast<AdapterDrv *>(drv), name);
}

bool icd_direct_available(struct hwgl_driver *, void *ctx_ptr) {
    auto *c = reinterpret_cast<AdapterCtx *>(ctx_ptr);
    return c && c->have_ahb && hwgpu_host_gladio_direct_available() != 0;
}

bool icd_present(struct hwgl_driver *drv, void *ctx_ptr, void *chan, uint32_t slot, uint32_t generation,
                 const struct hwgl_present_info *p, bool *out_direct, uint8_t *readback_rgba) {
    auto *d = reinterpret_cast<AdapterDrv *>(drv);
    auto *c = reinterpret_cast<AdapterCtx *>(ctx_ptr);
    if (out_direct) *out_direct = false;
    if (!c || !p) return false;

    bool direct = c->have_ahb && (p->flags & HWGL_PRESENT_DIRECT_WINDOW) &&
                  hwgpu_host_gladio_direct_available() && p->width == c->width && p->height == c->height;
    if (direct) {
        const uint32_t idx = c->current;
        uint32_t seq = ++c->next_seq;
        if (!seq) seq = ++c->next_seq;
        c->seq[idx] = seq;

        int fence = -1;
        if (d->create_sync && d->dup_fence && d->destroy_sync) {
            const EGLint attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
            EGLSyncKHR s = d->create_sync(d->display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
            if (s != EGL_NO_SYNC_KHR) {
                if (d->p_glFlush) d->p_glFlush();
                fence = d->dup_fence(d->display, s);
                if (fence < 0 && d->wait_sync) d->wait_sync(d->display, s, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, EGL_FOREVER_KHR);
                d->destroy_sync(d->display, s);
            } else if (d->p_glFinish) {
                d->p_glFinish();
            }
        } else if (d->p_glFinish) {
            d->p_glFinish();
        }

        if (hwgpu_host_show_gladio_buffer(slot, generation, idx, seq, c->ahb[idx],
                                          c->width, c->height, p->x, p->y, c->width, c->height,
                                          p->crop, p->swap_interval > 0, fence, 0)) {
            c->direct_active = true;
            if (out_direct) *out_direct = true;
            hwgpu_host_note_game_present(1);
            struct hwgpu_ctl *ctl = hwgpu_chan_ctl(chan);
            for (;;) {
                for (uint32_t i = 0; i < HWGPU_SCANOUT_BUFFERS; i++) {
                    if (__atomic_load_n(&ctl->scanout_free[i], __ATOMIC_ACQUIRE) == c->seq[i] && i != c->current) {
                        c->current = i;
                        if (d->p_glBindFramebuffer && d->p_glFramebufferTexture2D) {
                            d->p_glBindFramebuffer(GL_FRAMEBUFFER, c->fbo);
                            d->p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->tex[i], 0);
                        }
                        return true;
                    }
                }
                if (!hwgpu_alive(ctl, generation)) return false;
                usleep(1000);
            }
        }
        __atomic_store_n(&hwgpu_chan_ctl(chan)->scanout_free[idx], seq, __ATOMIC_RELEASE);
        c->direct_active = false;
    }

    if (c->direct_active) {
        hwgpu_host_hide_game_buffer(slot);
        c->direct_active = false;
    }
    if (readback_rgba && d->p_glReadPixels) {
        if (d->p_glBindFramebuffer && c->fbo) d->p_glBindFramebuffer(GL_READ_FRAMEBUFFER, c->fbo);
        if (d->p_glBindBuffer) d->p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        if (d->p_glPixelStorei) {
            d->p_glPixelStorei(GL_PACK_ALIGNMENT, 1);
            d->p_glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        }
        d->p_glReadPixels(0, 0, GLsizei(p->width), GLsizei(p->height), GL_RGBA, GL_UNSIGNED_BYTE, readback_rgba);
        hwgpu_host_note_game_present(1);
    }
    hwgpu_host_pace_vsync(slot, p->swap_interval > 0);
    return true;
}

const struct hwgl_driver_ops kAdapterOps = {
    .abi_version = HWGL_DRIVER_ABI_VERSION,
    .name = "egl_icd",
    .destroy = icd_destroy,
    .create_context = icd_create_context,
    .destroy_context = icd_destroy_context,
    .make_current = icd_make_current,
    .resize = icd_resize,
    .get_proc = icd_get_proc,
    .direct_available = icd_direct_available,
    .present = icd_present,
    .on_context_flush = nullptr,
};

}  // namespace

extern "C" struct hwgl_driver *hwgl_egl_icd_adapter_create(const char *so_path) {
    if (!so_path || !*so_path) return nullptr;
    auto *d = new AdapterDrv{};
    d->base.ops = &kAdapterOps;
    d->lib = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!d->lib) {
        LOG("failed to open HWGPU_OPENGL_ICD=%s: %s", so_path, dlerror());
        delete d;
        return nullptr;
    }
    d->egl_lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);

    auto egl_sym = [&](const char *name) -> void * {
        void *p = dlsym(d->lib, name);
        if (!p && d->egl_lib) p = dlsym(d->egl_lib, name);
        return p;
    };
    d->eglGetDisplay = reinterpret_cast<pfn_eglGetDisplay>(egl_sym("eglGetDisplay"));
    d->eglInitialize = reinterpret_cast<pfn_eglInitialize>(egl_sym("eglInitialize"));
    d->eglBindAPI = reinterpret_cast<pfn_eglBindAPI>(egl_sym("eglBindAPI"));
    d->eglChooseConfig = reinterpret_cast<pfn_eglChooseConfig>(egl_sym("eglChooseConfig"));
    d->eglCreateContext = reinterpret_cast<pfn_eglCreateContext>(egl_sym("eglCreateContext"));
    d->eglDestroyContext = reinterpret_cast<pfn_eglDestroyContext>(egl_sym("eglDestroyContext"));
    d->eglCreatePbufferSurface = reinterpret_cast<pfn_eglCreatePbufferSurface>(egl_sym("eglCreatePbufferSurface"));
    d->eglDestroySurface = reinterpret_cast<pfn_eglDestroySurface>(egl_sym("eglDestroySurface"));
    d->eglMakeCurrent = reinterpret_cast<pfn_eglMakeCurrent>(egl_sym("eglMakeCurrent"));
    d->eglGetProcAddress = reinterpret_cast<pfn_eglGetProcAddress>(egl_sym("eglGetProcAddress"));
    if (!d->eglGetDisplay || !d->eglInitialize || !d->eglChooseConfig || !d->eglCreateContext ||
        !d->eglDestroyContext || !d->eglCreatePbufferSurface || !d->eglDestroySurface ||
        !d->eglMakeCurrent || !d->eglGetProcAddress) {
        LOG("missing required EGL symbols for %s", so_path);
        icd_destroy(&d->base);
        return nullptr;
    }
    d->display = d->eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!d->display || !d->eglInitialize(d->display, nullptr, nullptr)) {
        LOG("eglInitialize failed for %s", so_path);
        icd_destroy(&d->base);
        return nullptr;
    }
    d->desktop_api = d->eglBindAPI && d->eglBindAPI(EGL_OPENGL_API);
    if (!d->desktop_api && d->eglBindAPI) d->eglBindAPI(EGL_OPENGL_ES_API);

    d->get_native_cb = resolve_sym<pfn_eglGetNativeClientBufferANDROID>(d, "eglGetNativeClientBufferANDROID");
    d->create_image = resolve_sym<pfn_eglCreateImageKHR>(d, "eglCreateImageKHR");
    d->destroy_image = resolve_sym<pfn_eglDestroyImageKHR>(d, "eglDestroyImageKHR");
    d->target_tex = resolve_sym<pfn_glEGLImageTargetTexture2DOES>(d, "glEGLImageTargetTexture2DOES");
    d->create_sync = resolve_sym<pfn_eglCreateSyncKHR>(d, "eglCreateSyncKHR");
    d->wait_sync = resolve_sym<pfn_eglClientWaitSyncKHR>(d, "eglClientWaitSyncKHR");
    d->dup_fence = resolve_sym<pfn_eglDupNativeFenceFDANDROID>(d, "eglDupNativeFenceFDANDROID");
    d->destroy_sync = resolve_sym<pfn_eglDestroySyncKHR>(d, "eglDestroySyncKHR");

    LOG("loaded custom OpenGL ICD adapter: %s (desktop=%d)", so_path, int(d->desktop_api));
    return &d->base;
}
