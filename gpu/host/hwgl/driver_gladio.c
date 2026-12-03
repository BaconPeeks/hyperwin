/* Host HwGL backend powered by Gladio (Winlator's OpenGL-to-GLES translator), running
 * synchronously in-process (no sockets or ring-pump threads) with triple-buffered
 * AHardwareBuffer -> SurfaceControl direct presentation and glReadPixels fallback.
 */
#define _GNU_SOURCE
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gl_context.h"
#include "gl_framebuffer.h"
#include "gl_renderer.h"
#include "request_handler.h"

#include "hw_gl.h"
#include "hw_gl_driver.h"
#include "hwgpu_host.h"
#include "hwgpu_ring.h"
#include "gladio_sync_ring.h"

/* Generated symbol lookup table for Gladio's renamed client GL API */
#include "gladio_symtab.inc"

EGLContext globalEGLContext = EGL_NO_CONTEXT; /* required by gladiorenderer/src/gl_context.c */

extern void *gladio_cli_alloc_context(int id, void *req_ring, void *rep_ring, void *share_cli_ctx);
extern void gladio_cli_free_context(void *p);
extern void gladio_cli_set_current(void *p);
extern void gladio_cli_set_server_fd(int fd);

/* Gladio hands each buffer's shared memory from its server half to its client half as a file handle
 * on a socket. Both halves live in this process and calls are serialized, so one pair serves all. */
static int g_fd_pair[2] = {-1, -1};

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "HwGL-Gladio", __VA_ARGS__)
#define GLADIO_OUTPUT_BUFFERS HWGPU_SCANOUT_BUFFERS
#define GLADIO_REQ_RING_BYTES (16u << 20)
#define GLADIO_REP_RING_BYTES (8u << 20)

typedef EGLClientBuffer (EGLAPIENTRYP get_native_client_buffer_fn)(const AHardwareBuffer *);
typedef EGLSyncKHR (EGLAPIENTRYP create_sync_fn)(EGLDisplay, EGLenum, const EGLint *);
typedef EGLint (EGLAPIENTRYP client_wait_sync_fn)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);
typedef EGLint (EGLAPIENTRYP dup_native_fence_fn)(EGLDisplay, EGLSyncKHR);
typedef EGLBoolean (EGLAPIENTRYP destroy_sync_fn)(EGLDisplay, EGLSyncKHR);

static get_native_client_buffer_fn p_get_native_client_buffer;
static create_sync_fn p_create_sync;
static client_wait_sync_fn p_client_wait_sync;
static dup_native_fence_fn p_dup_native_fence;
static destroy_sync_fn p_destroy_sync;
static PFNEGLCREATEIMAGEKHRPROC p_create_image;
static PFNEGLDESTROYIMAGEKHRPROC p_destroy_image;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_image_target_texture;

struct output_buffer {
    AHardwareBuffer *ahb;
    EGLImageKHR image;
    GLuint texture;
    uint32_t sequence;
};

struct output_ring {
    uint32_t width, height;
    uint32_t current;
    uint32_t next_sequence;
    GLuint framebuffer, depth_stencil;
    GLuint previous_display_buffer;
    short previous_display_size[2];
    bool direct_active;
    struct output_buffer buffers[GLADIO_OUTPUT_BUFFERS];
};

struct gladio_ctx {
    int id;
    EGLDisplay display;
    EGLSurface surface;
    GLXContext *srv_glx;
    GLContext *srv_ctx;
    void *cli_ctx;
    RingBuffer *req_ring;
    RingBuffer *rep_ring;
    struct output_ring output;
    uint32_t width;
    uint32_t height;
};

struct gladio_drv {
    struct hwgl_driver base;
    _Atomic int next_id;
};

static _Thread_local struct gladio_ctx *tls_ctx = NULL;

/* The calls that add to an immediate-mode batch (matching bridge.c / gl_context.c). */
static bool keeps_batch(short code) {
    switch (code) {
    case REQUEST_CODE_GL_BEGIN: case REQUEST_CODE_GL_END:
    case REQUEST_CODE_GL_DRAW_ARRAYS: case REQUEST_CODE_GL_DRAW_ELEMENTS:
    case REQUEST_CODE_GL_ENABLE_CLIENT_STATE: case REQUEST_CODE_GL_DISABLE_CLIENT_STATE:
    case REQUEST_CODE_GL_VERTEX_POINTER: case REQUEST_CODE_GL_COLOR_POINTER:
    case REQUEST_CODE_GL_NORMAL_POINTER: case REQUEST_CODE_GL_TEX_COORD_POINTER:
    case REQUEST_CODE_GL_VERTEX4F: case REQUEST_CODE_GL_COLOR4F: case REQUEST_CODE_GL_NORMAL3F:
    case REQUEST_CODE_GL_TEX_COORD4F: case REQUEST_CODE_GL_MULTI_TEX_COORD4F: case REQUEST_CODE_GL_ARRAY_ELEMENT:
        return true;
    default:
        return false;
    }
}

static void gladio_drain_active(void) {
    struct gladio_ctx *c = tls_ctx;
    if (!c || !c->srv_ctx || !c->req_ring) return;
    GLContext *srv = c->srv_ctx;
    uint8_t h[6];
    while (RingBuffer_size(c->req_ring) >= 6u) {
        if (!RingBuffer_read(c->req_ring, h, sizeof h)) break;
        short code = 0;
        int size = 0;
        memcpy(&code, h, 2);
        memcpy(&size, h + 2, 4);
        HandleRequestFunc f = getHandleRequestFunc(code);
        if (!f || size < 0 || (uint32_t)size > c->req_ring->bufferSize) {
            LOG("gladio drain: invalid request code=%d size=%d", (int)code, size);
            break;
        }
        ArrayBuffer_rewind(&srv->inputBuffer);
        if (size > 0) {
            ENSURE_ARRAY_CAPACITY(size, srv->inputBuffer.capacity, srv->inputBuffer.buffer, 1);
            if (!RingBuffer_read(c->req_ring, srv->inputBuffer.buffer, (uint32_t)size)) break;
            srv->inputBuffer.size = size;
        }
        if (!keeps_batch(code))
            GLRenderer_drawImmediate(currentRenderer);
        f(srv);
    }
}

static bool load_output_extensions(void) {
    if (!p_get_native_client_buffer)
        p_get_native_client_buffer = (get_native_client_buffer_fn)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    if (!p_create_image) p_create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    if (!p_destroy_image) p_destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    if (!p_image_target_texture)
        p_image_target_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!p_create_sync) p_create_sync = (create_sync_fn)eglGetProcAddress("eglCreateSyncKHR");
    if (!p_client_wait_sync) p_client_wait_sync = (client_wait_sync_fn)eglGetProcAddress("eglClientWaitSyncKHR");
    if (!p_dup_native_fence) p_dup_native_fence = (dup_native_fence_fn)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    if (!p_destroy_sync) p_destroy_sync = (destroy_sync_fn)eglGetProcAddress("eglDestroySyncKHR");
    return p_get_native_client_buffer && p_create_image && p_destroy_image && p_image_target_texture &&
           p_create_sync && p_client_wait_sync && p_dup_native_fence && p_destroy_sync;
}

static void output_ring_destroy(struct gladio_ctx *c) {
    struct output_ring *ring = &c->output;
    if (!ring->framebuffer && !ring->depth_stencil && !ring->buffers[0].ahb) return;
    /* GLFramebuffer_delete() takes glx_context_mutex internally; hwgl.cpp already serializes Gladio calls. */
    if (c->srv_glx && ring->framebuffer) {
        GLRenderer *renderer = &c->srv_glx->renderer;
        if (renderer->displayBuffer == ring->framebuffer) {
            renderer->displayBuffer = ring->previous_display_buffer;
            renderer->displaySize[0] = ring->previous_display_size[0];
            renderer->displaySize[1] = ring->previous_display_size[1];
        }
        GLFramebuffer_delete(ring->framebuffer);
    }
    if (ring->depth_stencil) glDeleteRenderbuffers(1, &ring->depth_stencil);
    for (uint32_t i = 0; i < GLADIO_OUTPUT_BUFFERS; i++) {
        if (ring->buffers[i].texture) glDeleteTextures(1, &ring->buffers[i].texture);
        if (ring->buffers[i].image && p_destroy_image)
            p_destroy_image(c->display, ring->buffers[i].image);
        if (ring->buffers[i].ahb) AHardwareBuffer_release(ring->buffers[i].ahb);
    }
    memset(ring, 0, sizeof *ring);
}

static bool output_ring_bind(struct gladio_ctx *c, uint32_t index) {
    struct output_ring *ring = &c->output;
    if (!c->srv_glx || index >= GLADIO_OUTPUT_BUFFERS) return false;
    GLRenderer *renderer = &c->srv_glx->renderer;
    GLClientState *state = &renderer->clientState;
    const GLuint old_fb = state->framebuffer[0];
    const GLuint old_draw = state->framebuffer[1];
    const GLuint old_read = state->framebuffer[2];

    GLFramebuffer_bind(GL_FRAMEBUFFER, ring->framebuffer);
    GLFramebuffer_setAttachment(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                ring->buffers[index].texture, 0);
    bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (old_fb != ring->framebuffer) GLFramebuffer_bind(GL_FRAMEBUFFER, old_fb);
    if (old_draw != old_fb) GLFramebuffer_bind(GL_DRAW_FRAMEBUFFER, old_draw);
    if (old_read != old_fb) GLFramebuffer_bind(GL_READ_FRAMEBUFFER, old_read);
    ring->current = index;
    return complete;
}

static bool output_ring_create(struct gladio_ctx *c, uint32_t width, uint32_t height) {
    struct output_ring *ring = &c->output;
    output_ring_destroy(c);
    if (!c->srv_glx || !width || !height || width > 4096 || height > 4096 || !load_output_extensions())
        return false;
    ring->width = width;
    ring->height = height;
    ring->current = 0;
    for (uint32_t i = 0; i < GLADIO_OUTPUT_BUFFERS; i++) {
        AHardwareBuffer_Desc desc;
        memset(&desc, 0, sizeof desc);
        desc.width = width;
        desc.height = height;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                     AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                     AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        if (AHardwareBuffer_allocate(&desc, &ring->buffers[i].ahb) != 0) {
            desc.usage &= ~(uint64_t)AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
            if (AHardwareBuffer_allocate(&desc, &ring->buffers[i].ahb) != 0) {
                output_ring_destroy(c);
                return false;
            }
        }
        EGLClientBuffer client = p_get_native_client_buffer(ring->buffers[i].ahb);
        if (!client) { output_ring_destroy(c); return false; }
        const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        ring->buffers[i].image = p_create_image(c->display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, attrs);
        if (ring->buffers[i].image == EGL_NO_IMAGE_KHR) { output_ring_destroy(c); return false; }
        glGenTextures(1, &ring->buffers[i].texture);
        glBindTexture(GL_TEXTURE_2D, ring->buffers[i].texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_image_target_texture(GL_TEXTURE_2D, ring->buffers[i].image);
    }

    ring->framebuffer = GLFramebuffer_create();
    if (!ring->framebuffer) { output_ring_destroy(c); return false; }
    GLRenderer *renderer = &c->srv_glx->renderer;
    ring->previous_display_buffer = renderer->displayBuffer;
    ring->previous_display_size[0] = renderer->displaySize[0];
    ring->previous_display_size[1] = renderer->displaySize[1];
    renderer->displayBuffer = ring->framebuffer;
    renderer->displaySize[0] = (short)width;
    renderer->displaySize[1] = (short)height;
    GLFramebuffer_bind(GL_FRAMEBUFFER, ring->framebuffer);
    glGenRenderbuffers(1, &ring->depth_stencil);
    glBindRenderbuffer(GL_RENDERBUFFER, ring->depth_stencil);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)width, (GLsizei)height);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    GLFramebuffer_setAttachment(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                                ring->depth_stencil, 0);
    GLFramebuffer_setAttachment(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                ring->buffers[0].texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        output_ring_destroy(c);
        return false;
    }
    GLFramebuffer_bind(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glViewport(0, 0, (GLsizei)width, (GLsizei)height);
    return true;
}

static int output_acquire_fence(EGLDisplay display) {
    if (!p_create_sync || !p_client_wait_sync || !p_dup_native_fence || !p_destroy_sync) {
        glFinish();
        return -1;
    }
    const EGLint attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
    EGLSyncKHR sync = p_create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
    if (sync == EGL_NO_SYNC_KHR) {
        glFinish();
        return -1;
    }
    glFlush();
    int fd = p_dup_native_fence(display, sync);
    if (fd < 0) p_client_wait_sync(display, sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, EGL_FOREVER_KHR);
    p_destroy_sync(display, sync);
    return fd;
}

static bool output_next_buffer(struct gladio_ctx *c, void *chan, uint32_t generation) {
    struct output_ring *ring = &c->output;
    struct hwgpu_ctl *ctl = hwgpu_chan_ctl(chan);
    for (;;) {
        for (uint32_t i = 0; i < GLADIO_OUTPUT_BUFFERS; i++) {
            const uint32_t free_seq = __atomic_load_n(&ctl->scanout_free[i], __ATOMIC_ACQUIRE);
            if (free_seq == ring->buffers[i].sequence && i != ring->current)
                return output_ring_bind(c, i);
        }
        if (!hwgpu_alive(ctl, generation)) return false;
        usleep(1000);
    }
}

static void drv_destroy(struct hwgl_driver *drv) {
    free(drv);
}

static void *drv_create_context(struct hwgl_driver *drv, const struct hwgl_ctx_cfg *cfg, void *share_ctx) {
    struct gladio_drv *d = (struct gladio_drv *)drv;
    struct gladio_ctx *share = (struct gladio_ctx *)share_ctx;
    struct gladio_ctx *c = (struct gladio_ctx *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->id = atomic_fetch_add(&d->next_id, 1);
    c->width = (cfg && cfg->width) ? cfg->width : 1;
    c->height = (cfg && cfg->height) ? cfg->height : 1;
    c->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(c->display, NULL, NULL);

    c->req_ring = gladio_mem_ring_create(GLADIO_REQ_RING_BYTES);
    c->rep_ring = gladio_mem_ring_create(GLADIO_REP_RING_BYTES);
    c->srv_ctx = (GLContext *)calloc(1, sizeof(GLContext));
    if (!c->req_ring || !c->rep_ring || !c->srv_ctx) {
        if (c->req_ring) gladio_mem_ring_destroy(c->req_ring);
        if (c->rep_ring) gladio_mem_ring_destroy(c->rep_ring);
        free(c->srv_ctx);
        free(c);
        return NULL;
    }

    static const EGLint config_attr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };
    EGLConfig config = NULL;
    EGLint count = 0;
    const EGLint pbuf_attr[] = {EGL_WIDTH, (EGLint)c->width, EGL_HEIGHT, (EGLint)c->height, EGL_NONE};
    c->srv_glx = createGLXContext(c->id, share ? share->srv_glx : NULL);
    if (!c->srv_glx || !eglChooseConfig(c->display, config_attr, &config, 1, &count) || count != 1) {
        if (c->srv_glx) { destroyGLXContext(c->srv_glx); free(c->srv_glx); }
        gladio_mem_ring_destroy(c->req_ring);
        gladio_mem_ring_destroy(c->rep_ring);
        free(c->srv_ctx);
        free(c);
        return NULL;
    }
    c->surface = eglCreatePbufferSurface(c->display, config, pbuf_attr);
    c->cli_ctx = gladio_cli_alloc_context(c->id, c->req_ring, c->rep_ring, share ? share->cli_ctx : NULL);
    if (c->surface == EGL_NO_SURFACE || !c->cli_ctx) {
        if (c->surface != EGL_NO_SURFACE) eglDestroySurface(c->display, c->surface);
        gladio_cli_free_context(c->cli_ctx);
        destroyGLXContext(c->srv_glx);
        free(c->srv_glx);
        gladio_mem_ring_destroy(c->req_ring);
        gladio_mem_ring_destroy(c->rep_ring);
        free(c->srv_ctx);
        free(c);
        return NULL;
    }

    c->srv_ctx->glxContext = c->srv_glx;
    c->srv_ctx->serverRing = c->req_ring;
    c->srv_ctx->clientRing = c->rep_ring;
    c->srv_ctx->clientFd = g_fd_pair[0];
    c->srv_ctx->currentWindowId = 0;
    c->srv_ctx->threadPool = ThreadPool_init(THREAD_POOL_NUM_THREADS);

    EGLContext prev_ctx = eglGetCurrentContext();
    EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW);
    EGLSurface prev_read = eglGetCurrentSurface(EGL_READ);
    GLRenderer *prev_renderer = currentRenderer;

    eglMakeCurrent(c->display, c->surface, c->surface, c->srv_glx->eglContext);
    currentRenderer = &c->srv_glx->renderer;
    currentRenderer->displaySize[0] = (short)c->width;
    currentRenderer->displaySize[1] = (short)c->height;
    if (!output_ring_create(c, c->width, c->height))
        LOG("Gladio AHB output ring unavailable; using pbuffer readback");

    currentRenderer = prev_renderer;
    eglMakeCurrent(c->display, prev_draw, prev_read, prev_ctx);
    return c;
}

static bool drv_make_current(struct hwgl_driver *drv, void *ctx_ptr, uint32_t width, uint32_t height) {
    (void)drv;
    gladio_drain_active();
    struct gladio_ctx *c = (struct gladio_ctx *)ctx_ptr;
    if (!c) {
        tls_ctx = NULL;
        gladio_cli_set_current(NULL);
        currentRenderer = NULL;
        eglMakeCurrent(eglGetDisplay(EGL_DEFAULT_DISPLAY), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        return true;
    }
    if (!eglMakeCurrent(c->display, c->surface, c->surface, c->srv_glx->eglContext))
        return false;
    tls_ctx = c;
    gladio_cli_set_current(c->cli_ctx);
    currentRenderer = &c->srv_glx->renderer;
    if (width && height && (width != c->width || height != c->height)) {
        c->width = width;
        c->height = height;
        currentRenderer->displaySize[0] = (short)width;
        currentRenderer->displaySize[1] = (short)height;
        output_ring_create(c, width, height);
    }
    return true;
}

static void drv_destroy_context(struct hwgl_driver *drv, void *ctx_ptr) {
    (void)drv;
    struct gladio_ctx *c = (struct gladio_ctx *)ctx_ptr;
    if (!c) return;
    if (tls_ctx == c) gladio_drain_active();
    eglMakeCurrent(c->display, c->surface, c->surface, c->srv_glx->eglContext);
    currentRenderer = &c->srv_glx->renderer;
    output_ring_destroy(c);
    if (tls_ctx == c) {
        tls_ctx = NULL;
        gladio_cli_set_current(NULL);
        currentRenderer = NULL;
    }
    eglMakeCurrent(c->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (c->srv_ctx->threadPool) {
        ThreadPool_destroy(c->srv_ctx->threadPool);
        c->srv_ctx->threadPool = NULL;
    }
    if (c->srv_glx) { destroyGLXContext(c->srv_glx); free(c->srv_glx); }
    if (c->surface != EGL_NO_SURFACE) eglDestroySurface(c->display, c->surface);
    gladio_cli_free_context(c->cli_ctx);
    ArrayBuffer_free(&c->srv_ctx->inputBuffer);
    ArrayBuffer_free(&c->srv_ctx->outputBuffer);
    free(c->srv_ctx);
    gladio_mem_ring_destroy(c->req_ring);
    gladio_mem_ring_destroy(c->rep_ring);
    free(c);
}

static bool drv_resize(struct hwgl_driver *drv, void *ctx_ptr, uint32_t width, uint32_t height) {
    (void)drv;
    struct gladio_ctx *c = (struct gladio_ctx *)ctx_ptr;
    if (!c || !width || !height) return false;
    if (width == c->width && height == c->height) return true;
    gladio_drain_active();
    c->width = width;
    c->height = height;
    if (currentRenderer == &c->srv_glx->renderer) {
        currentRenderer->displaySize[0] = (short)width;
        currentRenderer->displaySize[1] = (short)height;
        output_ring_create(c, width, height);
    }
    return true;
}

typedef const GLubyte *(*gladio_getstringi_fn)(GLenum, GLuint);
static const GLubyte *gladio_safe_glGetStringi(GLenum name, GLuint index) {
    if (name != GL_EXTENSIONS) return NULL;
    return ((gladio_getstringi_fn)(void *)&gladio_api_glGetStringi)(name, index);
}

static void *drv_get_proc(struct hwgl_driver *drv, const char *name) {
    (void)drv;
    if (!name) return NULL;
    if (strcmp(name, "glGetStringi") == 0) return (void *)gladio_safe_glGetStringi;
    size_t lo = 0, hi = gladio_api_sym_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = strcmp(name, gladio_api_syms[mid].name);
        if (cmp == 0) return gladio_api_syms[mid].fn;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return NULL;
}

static bool drv_direct_available(struct hwgl_driver *drv, void *ctx_ptr) {
    (void)drv;
    struct gladio_ctx *c = (struct gladio_ctx *)ctx_ptr;
    return c && c->output.framebuffer && hwgpu_host_gladio_direct_available() != 0;
}

static bool valid_direct_present(const struct hwgl_present_info *p, const struct output_ring *ring) {
    if (!p || !ring || p->width != ring->width || p->height != ring->height ||
        p->x < -8192 || p->x > 8192 || p->y < -8192 || p->y > 8192)
        return false;
    bool crop_empty = !p->crop[0] && !p->crop[1] && !p->crop[2] && !p->crop[3];
    return crop_empty || (p->crop[0] < p->crop[2] && p->crop[1] < p->crop[3] &&
                          p->crop[2] <= p->width && p->crop[3] <= p->height);
}

static bool drv_present(struct hwgl_driver *drv, void *ctx_ptr, void *chan,
                        uint32_t slot, uint32_t generation,
                        const struct hwgl_present_info *p,
                        bool *out_direct, uint8_t *readback_rgba) {
    struct gladio_ctx *c = (struct gladio_ctx *)ctx_ptr;
    if (out_direct) *out_direct = false;
    if (!c || !p) return false;
    gladio_drain_active();
    GLRenderer_drawImmediate(currentRenderer);

    bool ok = true;
    bool direct = c->output.framebuffer && (p->flags & HWGL_PRESENT_DIRECT_WINDOW) &&
                  hwgpu_host_gladio_direct_available() && valid_direct_present(p, &c->output);
    if (direct) {
        const uint32_t idx = c->output.current;
        uint32_t seq = ++c->output.next_sequence;
        if (!seq) seq = ++c->output.next_sequence;
        c->output.buffers[idx].sequence = seq;
        int fence = output_acquire_fence(c->display);
        if (hwgpu_host_show_gladio_buffer(slot, generation, idx, seq, c->output.buffers[idx].ahb,
                                          c->output.width, c->output.height, p->x, p->y,
                                          c->output.width, c->output.height, p->crop,
                                          p->swap_interval > 0, fence, 1)) {
            if (!c->output.direct_active)
                LOG("channel %u: Gladio direct AHB presents active (%ux%u)", slot,
                    c->output.width, c->output.height);
            c->output.direct_active = true;
            if (out_direct) *out_direct = true;
            hwgpu_host_note_game_present(1);
            ok = output_next_buffer(c, chan, generation);
            goto after_present;
        } else {
            __atomic_store_n(&hwgpu_chan_ctl(chan)->scanout_free[idx], seq, __ATOMIC_RELEASE);
            c->output.direct_active = false;
        }
    }

    if (c->output.direct_active) {
        hwgpu_host_hide_game_buffer(slot);
        c->output.direct_active = false;
    }
    if (readback_rgba && p->width && p->height) {
        uint32_t rw = c->width < p->width ? c->width : p->width;
        uint32_t rh = c->height < p->height ? c->height : p->height;
        if (rw && rh) {
            GLClientState *state = &c->srv_glx->renderer.clientState;
            const GLuint old_read = state->framebuffer[2];
            const GLuint old_draw = state->framebuffer[1];
            GLint prev_pbo = 0, prev_align = 4, prev_row = 0, prev_sr = 0, prev_sp = 0;
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prev_pbo);
            glGetIntegerv(GL_PACK_ALIGNMENT, &prev_align);
            glGetIntegerv(GL_PACK_ROW_LENGTH, &prev_row);
            glGetIntegerv(GL_PACK_SKIP_ROWS, &prev_sr);
            glGetIntegerv(GL_PACK_SKIP_PIXELS, &prev_sp);
            GLFramebuffer_bind(GL_READ_FRAMEBUFFER, c->output.framebuffer ? c->output.framebuffer : 0);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glPixelStorei(GL_PACK_ROW_LENGTH, rw < p->width ? (GLint)p->width : 0);
            glPixelStorei(GL_PACK_SKIP_ROWS, 0);
            glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
            glReadPixels(0, 0, (GLsizei)rw, (GLsizei)rh, GL_RGBA, GL_UNSIGNED_BYTE, readback_rgba);
            glPixelStorei(GL_PACK_ALIGNMENT, prev_align);
            glPixelStorei(GL_PACK_ROW_LENGTH, prev_row);
            glPixelStorei(GL_PACK_SKIP_ROWS, prev_sr);
            glPixelStorei(GL_PACK_SKIP_PIXELS, prev_sp);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)prev_pbo);
            GLFramebuffer_bind(GL_READ_FRAMEBUFFER, old_read);
            if (old_draw != old_read) GLFramebuffer_bind(GL_DRAW_FRAMEBUFFER, old_draw);
            hwgpu_host_note_game_present(1);
        }
    }
    hwgpu_host_pace_vsync(slot, p->swap_interval > 0);

after_present:
    if (ok && p->width && p->height && (p->width != c->width || p->height != c->height))
        drv_resize(drv, c, p->width, p->height);
    return ok;
}

static void drv_on_context_flush(struct hwgl_driver *drv, void *ctx_ptr) {
    (void)drv;
    (void)ctx_ptr;
    gladio_drain_active();
    if (currentRenderer) GLRenderer_drawImmediate(currentRenderer);
}

static const struct hwgl_driver_ops kGladioOps = {
    .abi_version = HWGL_DRIVER_ABI_VERSION,
    .name = "gladio",
    .destroy = drv_destroy,
    .create_context = drv_create_context,
    .destroy_context = drv_destroy_context,
    .make_current = drv_make_current,
    .resize = drv_resize,
    .get_proc = drv_get_proc,
    .direct_available = drv_direct_available,
    .present = drv_present,
    .on_context_flush = drv_on_context_flush,
};

__attribute__((visibility("default")))
struct hwgl_driver *hwgl_driver_create(const char *arg) {
    (void)arg;
    gladio_set_drain_callback(gladio_drain_active);
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!dpy || !eglInitialize(dpy, NULL, NULL)) {
        LOG("eglInitialize failed");
        return NULL;
    }
    if (g_fd_pair[0] < 0 && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, g_fd_pair) != 0) {
        LOG("socketpair failed");
        return NULL;
    }
    gladio_cli_set_server_fd(g_fd_pair[1]);
    struct gladio_drv *d = (struct gladio_drv *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->base.ops = &kGladioOps;
    atomic_init(&d->next_id, 1);
    return &d->base;
}
