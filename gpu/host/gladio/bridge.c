/* libgladio.so: serves one HyperWin GPU channel with Gladio's Android GLES renderer (Winlator, LGPL-2.1,
 * fetched by build.sh and not part of this repository), headless: a pbuffer, no window, no Java.
 * gladio_serve is called as hwd3d_serve is (gpu/host/hwgpu_host.cpp), on a thread of its own.
 *
 * Gladio reads and writes its own rings, so two pumps move bytes between those and the channel.
 *
 * Prototype only: Gladio's upstream request handlers still need a complete bounds-checking audit
 * before this server can ship. The private WGL present/cursor packets stay one-way on this channel. */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <stdbool.h>
#include <stdatomic.h>
#include <android/hardware_buffer.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <android/log.h>

#include "gl_context.h"
#include "gl_framebuffer.h"
#include "gl_renderer.h"
#include "request_handler.h"
#include "glclient.h"
#include "../hwgpu_host.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "hwgladio", __VA_ARGS__)
#define RING_BYTES (4u << 20)
#define GLADIO_OUTPUT_BUFFERS 3u

EGLContext globalEGLContext = EGL_NO_CONTEXT; /* Winlator's Java side owns this in their app */

struct pump {
    void *chan;
    uint32_t gen;
    RingBuffer *in, *out;
    atomic_int done;
};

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

typedef EGLClientBuffer (EGLAPIENTRYP get_native_client_buffer_fn)(const AHardwareBuffer*);
typedef EGLSyncKHR (EGLAPIENTRYP create_sync_fn)(EGLDisplay, EGLenum, const EGLint*);
typedef EGLint (EGLAPIENTRYP client_wait_sync_fn)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);
typedef EGLint (EGLAPIENTRYP dup_native_fence_fn)(EGLDisplay, EGLSyncKHR);
typedef EGLBoolean (EGLAPIENTRYP destroy_sync_fn)(EGLDisplay, EGLSyncKHR);

static get_native_client_buffer_fn get_native_client_buffer;
static create_sync_fn create_sync;
static client_wait_sync_fn client_wait_sync;
static dup_native_fence_fn dup_native_fence;
static destroy_sync_fn destroy_sync;
static PFNEGLCREATEIMAGEKHRPROC create_image;
static PFNEGLDESTROYIMAGEKHRPROC destroy_image;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture;

static void rings_exit(struct pump *p)
{
    RingBuffer_setStatus(p->in, RING_STATUS_EXIT);
    RingBuffer_setStatus(p->out, RING_STATUS_EXIT);
}

static void *pump_in(void *arg)
{
    struct pump *p = arg;
    struct hwgpu_ctl *c = hwgpu_chan_ctl(p->chan);
    uint8_t buf[65536];
    uint32_t misses = 0;
    while (hwgpu_alive(c, p->gen) && !atomic_load(&p->done)) {
        size_t n = hwgpu_read_some(hwgpu_tx(p->chan), HWGPU_TX_BYTES, &c->tx_head, &c->tx_tail, buf, sizeof buf);
        if (!n) {
            hwgpu_backoff(&misses);
            continue;
        }
        misses = 0;
        if (!RingBuffer_write(p->in, buf, n)) break;
    }
    rings_exit(p); /* the server's read returns */
    return NULL;
}

static void *pump_out(void *arg)
{
    struct pump *p = arg;
    uint8_t buf[65536];
    uint32_t misses = 0;
    for (;;) {
        uint32_t n = RingBuffer_size(p->out);
        if (!n) {
            if (atomic_load(&p->done) || !hwgpu_alive(hwgpu_chan_ctl(p->chan), p->gen)) break;
            hwgpu_backoff(&misses);
            continue;
        }
        misses = 0;
        if (n > sizeof buf) n = sizeof buf;
        /* What is already in the ring stays readable after RING_STATUS_EXIT. */
        if (!RingBuffer_read(p->out, buf, n) || !hwgpu_write_all(p->chan, p->gen, 0, buf, n)) break;
    }
    RingBuffer_setStatus(p->out, RING_STATUS_EXIT);
    return NULL;
}

static RingBuffer *new_ring(void)
{
    int fd = syscall(__NR_memfd_create, "gladio-ring", 0);
    if (fd < 0) return NULL;
    RingBuffer *r = ftruncate(fd, RingBuffer_getSHMemSize(RING_BYTES)) ? NULL : RingBuffer_create(fd, RING_BYTES);
    close(fd);
    return r;
}

static bool load_output_extensions(void)
{
    if (!get_native_client_buffer)
        get_native_client_buffer = (get_native_client_buffer_fn)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    if (!create_image) create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    if (!destroy_image) destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    if (!image_target_texture)
        image_target_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!create_sync) create_sync = (create_sync_fn)eglGetProcAddress("eglCreateSyncKHR");
    if (!client_wait_sync) client_wait_sync = (client_wait_sync_fn)eglGetProcAddress("eglClientWaitSyncKHR");
    if (!dup_native_fence) dup_native_fence = (dup_native_fence_fn)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    if (!destroy_sync) destroy_sync = (destroy_sync_fn)eglGetProcAddress("eglDestroySyncKHR");
    return get_native_client_buffer && create_image && destroy_image && image_target_texture &&
           create_sync && client_wait_sync && dup_native_fence && destroy_sync;
}

static void output_ring_destroy(GLContext *ctx, struct output_ring *ring)
{
    if (!ring) return;
    GLX_CONTEXT_LOCK();
    if (ctx && ctx->glxContext && ring->framebuffer) {
        GLRenderer *renderer = &ctx->glxContext->renderer;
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
        if (ring->buffers[i].image && destroy_image)
            destroy_image(eglGetDisplay(EGL_DEFAULT_DISPLAY), ring->buffers[i].image);
        if (ring->buffers[i].ahb) AHardwareBuffer_release(ring->buffers[i].ahb);
    }
    GLX_CONTEXT_UNLOCK();
    memset(ring, 0, sizeof *ring);
}

static bool output_ring_bind(GLContext *ctx, struct output_ring *ring, uint32_t index)
{
    if (!ctx || !ctx->glxContext || !ring || index >= GLADIO_OUTPUT_BUFFERS) return false;
    GLRenderer *renderer = &ctx->glxContext->renderer;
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

static bool output_ring_create(GLContext *ctx, struct output_ring *ring, uint32_t width, uint32_t height)
{
    if (!ctx || !ctx->glxContext || !ring || !width || !height ||
        width > 4096 || height > 4096 || !hwgpu_host_gladio_direct_available() || !load_output_extensions())
        return false;
    memset(ring, 0, sizeof *ring);
    ring->width = width;
    ring->height = height;
    /* The framebuffer is attached to buffer 0 below; the first swap must present that buffer. */
    ring->current = 0;
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    for (uint32_t i = 0; i < GLADIO_OUTPUT_BUFFERS; i++) {
        AHardwareBuffer_Desc desc = {
            .width = width,
            .height = height,
            .layers = 1,
            .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
            .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                     AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
        };
        if (AHardwareBuffer_allocate(&desc, &ring->buffers[i].ahb) != 0) {
            desc.usage &= ~(uint64_t)AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
            if (AHardwareBuffer_allocate(&desc, &ring->buffers[i].ahb) != 0) goto fail;
        }
        EGLClientBuffer client = get_native_client_buffer(ring->buffers[i].ahb);
        if (!client) goto fail;
        const EGLint image_attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        ring->buffers[i].image = create_image(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, image_attrs);
        if (ring->buffers[i].image == EGL_NO_IMAGE_KHR) goto fail;
        glGenTextures(1, &ring->buffers[i].texture);
        glBindTexture(GL_TEXTURE_2D, ring->buffers[i].texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        image_target_texture(GL_TEXTURE_2D, ring->buffers[i].image);
    }

    ring->framebuffer = GLFramebuffer_create();
    if (!ring->framebuffer) goto fail;
    GLRenderer *renderer = &ctx->glxContext->renderer;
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
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) goto fail;
    GLFramebuffer_bind(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glViewport(0, 0, (GLsizei)width, (GLsizei)height);
    LOG("direct window output ready: %ux%u, %u AHardwareBuffers", width, height, GLADIO_OUTPUT_BUFFERS);
    return true;

fail:
    LOG("direct window output unavailable: EGL 0x%x, GL 0x%x", eglGetError(), glGetError());
    output_ring_destroy(ctx, ring);
    return false;
}

static int output_acquire_fence(EGLDisplay display)
{
    if (!create_sync || !client_wait_sync || !dup_native_fence || !destroy_sync) {
        glFinish();
        return -1;
    }
    const EGLint attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
    EGLSyncKHR sync = create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
    if (sync == EGL_NO_SYNC_KHR) {
        glFinish();
        return -1;
    }
    glFlush();
    int fd = dup_native_fence(display, sync);
    if (fd < 0) client_wait_sync(display, sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, EGL_FOREVER_KHR);
    destroy_sync(display, sync);
    return fd;
}

static bool output_next_buffer(GLContext *ctx, struct output_ring *ring, void *chan, uint32_t slot,
                               uint32_t generation)
{
    struct hwgpu_ctl *ctl = hwgpu_chan_ctl(chan);
    for (;;) {
        for (uint32_t i = 0; i < GLADIO_OUTPUT_BUFFERS; i++) {
            const uint32_t free_seq = __atomic_load_n(&ctl->scanout_free[i], __ATOMIC_ACQUIRE);
            if (free_seq == ring->buffers[i].sequence && i != ring->current) {
                if (output_ring_bind(ctx, ring, i)) return true;
                LOG("direct output FBO incomplete for buffer %u", i);
                hwgpu_host_hide_game_buffer(slot);
                ring->direct_active = false;
                return false;
            }
        }
        if (!hwgpu_alive(ctl, generation)) return false;
        usleep(1000);  // normal swapchain backpressure; no per-frame guest reply or busy spin
    }
}

/* The calls that add to an immediate-mode batch; any other draws it first (gl_context.c, isCanDrawImmediate). */
static bool keeps_batch(short code)
{
    switch (code) {
    case REQUEST_CODE_GL_BEGIN: case REQUEST_CODE_GL_END:
    case REQUEST_CODE_GL_DRAW_ARRAYS: case REQUEST_CODE_GL_DRAW_ELEMENTS:
    case REQUEST_CODE_GL_ENABLE_CLIENT_STATE: case REQUEST_CODE_GL_DISABLE_CLIENT_STATE:
    case REQUEST_CODE_GL_VERTEX_POINTER: case REQUEST_CODE_GL_COLOR_POINTER:
    case REQUEST_CODE_GL_NORMAL_POINTER: case REQUEST_CODE_GL_TEX_COORD_POINTER:
    case REQUEST_CODE_GL_VERTEX4F: case REQUEST_CODE_GL_COLOR4F: case REQUEST_CODE_GL_NORMAL3F:
    case REQUEST_CODE_GL_TEX_COORD4F: case REQUEST_CODE_GL_MULTI_TEX_COORD4F: case REQUEST_CODE_GL_ARRAY_ELEMENT:
        return true;
    }
    return false;
}

static bool valid_direct_present(const struct gladio_present *p, const struct output_ring *ring)
{
    if (!p || !ring || (p->flags & ~GLADIO_PRESENT_DIRECT_WINDOW) ||
        p->width != ring->width || p->height != ring->height ||
        p->x < -8192 || p->x > 8192 || p->y < -8192 || p->y > 8192)
        return false;
    const bool crop_empty = !p->crop[0] && !p->crop[1] && !p->crop[2] && !p->crop[3];
    return crop_empty || (p->crop[0] < p->crop[2] && p->crop[1] < p->crop[3] &&
                          p->crop[2] <= p->width && p->crop[3] <= p->height);
}

static void serve_requests(GLContext *ctx, uint32_t slot, uint32_t generation, void *chan,
                           struct output_ring *output, EGLDisplay display)
{
    uint8_t h[6];
    while (RingBuffer_read(ctx->serverRing, h, sizeof h)) {
        short code;
        int size;
        memcpy(&code, h, 2);
        memcpy(&size, h + 2, 4);
        if (code == GLADIO_REQUEST_PRESENT) {
            struct gladio_present present;
            if (size != sizeof present || !RingBuffer_read(ctx->serverRing, &present, sizeof present)) {
                LOG("bad swap request, size %d", size);
                return;
            }
            GLRenderer_drawImmediate(currentRenderer);
            if (present.flags & GLADIO_PRESENT_DIRECT_WINDOW && !valid_direct_present(&present, output)) {
                LOG("invalid direct swap geometry %d,%d %ux%u crop %u,%u-%u,%u",
                    present.x, present.y, present.width, present.height,
                    present.crop[0], present.crop[1], present.crop[2], present.crop[3]);
                return;
            }
            bool direct = output && output->framebuffer && (present.flags & GLADIO_PRESENT_DIRECT_WINDOW);
            if (direct) {
                const uint32_t index = output->current;
                uint32_t seq = ++output->next_sequence;
                if (!seq) seq = ++output->next_sequence;
                output->buffers[index].sequence = seq;
                const int fence = output_acquire_fence(display);
                if (!hwgpu_host_show_gladio_buffer(slot, generation, index, seq, output->buffers[index].ahb,
                                                   output->width, output->height, present.x, present.y,
                                                   output->width, output->height,
                                                   present.crop, present.swap_interval > 0, fence)) {
                    __atomic_store_n(&hwgpu_chan_ctl(chan)->scanout_free[index], seq, __ATOMIC_RELEASE);
                    output->direct_active = false;
                    LOG("direct window present rejected; next swap will retry the negotiated path");
                } else {
                    if (!output->direct_active)
                        LOG("channel %u: direct SurfaceControl presents active (%ux%u)", slot,
                            output->width, output->height);
                    output->direct_active = true;
                    if (!output_next_buffer(ctx, output, chan, slot, generation)) return;
                }
            } else {
                if (output && output->direct_active) {
                    LOG("channel %u: direct presents paused; window is using the compatibility path", slot);
                    hwgpu_host_hide_game_buffer(slot);
                    output->direct_active = false;
                }
                hwgpu_host_pace_vsync(slot, present.swap_interval > 0);
            }
            continue;
        }
        if (code == GLADIO_REQUEST_CURSOR) {
            struct gladio_cursor_shape shape;
            if (size < (int)sizeof shape || size > (int)(sizeof shape + 64u * 64u * 4u) ||
                !RingBuffer_read(ctx->serverRing, &shape, sizeof shape) || !shape.width || !shape.height ||
                shape.width > 64 || shape.height > 64 ||
                size != (int)(sizeof shape + (size_t)shape.width * shape.height * 4u)) {
                LOG("bad cursor request, size %d", size);
                return;
            }
            uint8_t pixels[64 * 64 * 4];
            const size_t pixels_size = (size_t)shape.width * shape.height * 4u;
            if (!RingBuffer_read(ctx->serverRing, pixels, pixels_size)) return;
            GLRenderer_drawImmediate(currentRenderer);
            hwgpu_host_set_cursor_shape(slot, shape.width, shape.height, shape.hot_x, shape.hot_y, pixels);
            continue;
        }
        HandleRequestFunc f = getHandleRequestFunc(code);
        if (!f || size < 0 || size > (int)RING_BYTES) {
            LOG("bad request %d, size %d", code, size);
            return;
        }
        ArrayBuffer_rewind(&ctx->inputBuffer);
        if (size) {
            ENSURE_ARRAY_CAPACITY(size, ctx->inputBuffer.capacity, ctx->inputBuffer.buffer, 1);
            if (!RingBuffer_read(ctx->serverRing, ctx->inputBuffer.buffer, size)) return;
            ctx->inputBuffer.size = size;
        }
        if (!keeps_batch(code)) GLRenderer_drawImmediate(currentRenderer);
        f(ctx);
    }
}

__attribute__((visibility("default")))
void gladio_serve(void *chan, uint32_t slot, uint32_t generation, const void *first, size_t first_len)
{
    struct gladio_hello hello;
    struct gladio_hello_reply reply = {GLADIO_MAGIC, 1, 0};
    if (!chan || !first || first_len < sizeof(uint32_t) * 2 || first_len > sizeof hello) {
        LOG("channel %u: invalid hello prefix (%zu bytes)", slot, first_len);
        return;
    }
    memset(&hello, 0, sizeof hello);
    memcpy(&hello, first, first_len);
    if (first_len < sizeof hello &&
        !hwgpu_read_all(chan, generation, 0, (uint8_t *)&hello + first_len,
                        sizeof hello - first_len)) {
        LOG("channel %u: incomplete hello (%zu of %zu bytes)", slot, first_len, sizeof hello);
        return;
    }
    if (hello.len != sizeof hello || hello.magic != GLADIO_MAGIC) {
        LOG("channel %u: invalid hello len=%u magic=0x%x", slot, hello.len, hello.magic);
        return;
    }

    GLXContext *glx = NULL;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    struct output_ring output = {0};
    GLContext *ctx = calloc(1, sizeof *ctx);
    struct pump p = {chan, generation, new_ring(), new_ring(), 0};

    static const EGLint config_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                         EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
                                         EGL_NONE};
    EGLConfig config;
    EGLint count = 0;
    if (ctx && p.in && p.out && hello.width && hello.width <= 4096 && hello.height && hello.height <= 4096 &&
        (glx = createGLXContext(1, NULL)) && eglChooseConfig(display, config_attr, &config, 1, &count) && count == 1) {
        const EGLint size_attr[] = {EGL_WIDTH, (EGLint)hello.width, EGL_HEIGHT, (EGLint)hello.height, EGL_NONE};
        surface = eglCreatePbufferSurface(display, config, size_attr);
        if (surface != EGL_NO_SURFACE && eglMakeCurrent(display, surface, surface, glx->eglContext)) reply.status = 0;
    }

    if (!reply.status) {
        EGLint depth_bits = 0, stencil_bits = 0;
        eglGetConfigAttrib(display, config, EGL_DEPTH_SIZE, &depth_bits);
        eglGetConfigAttrib(display, config, EGL_STENCIL_SIZE, &stencil_bits);
        currentRenderer = &glx->renderer;
        currentRenderer->displaySize[0] = hello.width;
        currentRenderer->displaySize[1] = hello.height;
        ctx->glxContext = glx;
        ctx->serverRing = p.in;
        ctx->clientRing = p.out;
        if (output_ring_create(ctx, &output, hello.width, hello.height))
            reply.flags |= GLADIO_SERVER_DIRECT_WINDOW;
        LOG("channel %u: %ux%u, %s, %s, depth %d stencil %d", slot, hello.width, hello.height,
            (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION), depth_bits, stencil_bits);
    } else {
        LOG("channel %u: no context (EGL 0x%x)", slot, eglGetError());
    }

    pthread_t in, out;
    if (hwgpu_write_all(chan, generation, 0, &reply, sizeof reply) && !reply.status &&
        !pthread_create(&in, NULL, pump_in, &p)) {
        if (!pthread_create(&out, NULL, pump_out, &p)) {
            serve_requests(ctx, slot, generation, chan, &output, display);
            atomic_store(&p.done, 1);
            RingBuffer_setStatus(p.in, RING_STATUS_EXIT);
            pthread_join(out, NULL);
        }
        atomic_store(&p.done, 1);
        rings_exit(&p);
        pthread_join(in, NULL);
    }
    LOG("channel %u: done", slot);

    if (output.direct_active) hwgpu_host_hide_game_buffer(slot);
    output_ring_destroy(ctx, &output);

    if (glx) {
        destroyGLXContext(glx);
        free(glx);
    }
    if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
    eglReleaseThread();
    currentRenderer = NULL;
    RingBuffer_free(p.in);
    RingBuffer_free(p.out);
    if (ctx) free(ctx->inputBuffer.buffer);
    free(ctx);
}
