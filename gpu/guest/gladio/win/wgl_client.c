/* App-local WGL entry layer for Gladio. OpenGL calls use Gladio's LGPL client wrappers; this file
 * establishes a Triton channel and gives each WGL context a phone-side GLES pbuffer. Frame output
 * is read back on swap and blitted to the guest window as a bring-up path. */
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <GL/gl.h>

#include <hwgpu_ioctl.h>
#include <hww_user.h>
#include "glclient.h"
#include "gl_context.h"

struct __GLXcontextRec {
    Display *dpy;
    int id;
    GLXDrawable drawable;
    GLClientState clientState;
};

#define GLADIO_BATCH_BYTES       (64u << 10)
#define GLADIO_BATCH_FLUSH_BYTES (32u << 10)

struct channel_pipe {
    void *chan;
    uint32_t generation;
    SRWLOCK write_lock;
    uint32_t pending_bytes;
    uint8_t pending[GLADIO_BATCH_BYTES];
};
struct gladio_wgl_context {
    struct __GLXcontextRec glx;
    GLContext gl;
    struct hww_open opened;
    struct RingBuffer tx, rx;
    struct channel_pipe pipe;
    HDC dc;
    HWND window;
    DWORD ownerThread;
    int swap_interval;
    uint32_t width, height;
    uint32_t server_flags;
    bool direct_present;
    uint32_t icd_handle;
    uint8_t *pixels;
    struct gladio_wgl_context *next;
};

static struct hww adapter;
static SRWLOCK adapter_lock = SRWLOCK_INIT;
static bool adapter_ready;
static LONG next_context_id = 1;
static volatile LONG next_icd_handle = 1;
static SRWLOCK contexts_lock = SRWLOCK_INIT;
static struct gladio_wgl_context *contexts;
static HMODULE this_module;
void APIENTRY gladio_glFlush_impl(void);
static void gladio_send_cursor_shape(uint32_t width, uint32_t height, int32_t hot_x, int32_t hot_y,
                                    const uint32_t *rgba);

__thread GLContext *currentGLContext;
ArrayBuffer outputBuffer = {0};
ArrayBuffer inputBuffer = {0};
int serverFd = -1;
SparseArray glxContexts = {0};

void getRangeIndices(const void *indices, GLsizei count, GLenum type, GLint basevertex, GLuint *range)
{
    range[0] = INT32_MAX;
    range[1] = 0;
    for (GLsizei i = 0; i < count; i++) {
        GLuint index = 0;
        if (type == GL_UNSIGNED_BYTE) index = ((const GLubyte *)indices)[i];
        else if (type == GL_UNSIGNED_SHORT) index = ((const GLushort *)indices)[i];
        else if (type == GL_UNSIGNED_INT) index = ((const GLuint *)indices)[i];
        index += basevertex;
        range[0] = MIN(index, range[0]);
        range[1] = MAX(index, range[1]);
    }
}

void writeUnboundVertexArrays(GLint first, GLsizei count, const void *indices,
                              GLenum indexType, GLint basevertex)
{
    GLClientState *clientState = currentGLContext->clientState;
    if (indexType != GL_NONE) {
        GLBuffer *element = GLBuffer_getBound(GL_ELEMENT_ARRAY_BUFFER);
        if (element) {
            ArrayBuffer_putInt(&outputBuffer, (uint64_t)indices);
            indices = element->mappedData + (uintptr_t)indices;
        } else {
            ArrayBuffer_putBytes(&outputBuffer, indices, count * sizeofGLType(indexType));
        }
        int indexCount = 0;
        for (int i = 0; i < clientState->vao->maxEnabledAttribs; i++) {
            GLVertexAttrib *a = &clientState->vao->attribs[i];
            if (!a->state || !a->pointer) continue;
            int stride = a->stride;
            if (a->state == VERTEX_ATTRIB_ENABLED || GLClientState_isLegacyEnabledWithProgram(clientState, i)) {
                if (!indexCount) {
                    GLuint range[2];
                    getRangeIndices(indices, count, indexType, basevertex, range);
                    indexCount = (int)range[1] + 1;
                }
                ArrayBuffer_putInt(&outputBuffer, indexCount * stride);
                ArrayBuffer_putBytes(&outputBuffer, a->pointer, indexCount * stride);
            } else if (a->state == VERTEX_ATTRIB_LEGACY_ENABLED) {
                for (GLsizei j = 0; j < count; j++) {
                    GLuint index = 0;
                    if (indexType == GL_UNSIGNED_BYTE) index = ((const GLubyte *)indices)[j];
                    else if (indexType == GL_UNSIGNED_SHORT) index = ((const GLushort *)indices)[j];
                    else index = ((const GLuint *)indices)[j];
                    index += basevertex;
                    ArrayBuffer_putBytes(&outputBuffer, (char *)a->pointer + index * stride, stride);
                }
            }
        }
    } else {
        for (int i = 0; i < clientState->vao->maxEnabledAttribs; i++) {
            GLVertexAttrib *a = &clientState->vao->attribs[i];
            if (!a->state || !a->pointer) continue;
            int stride = a->stride;
            bool generic = a->state == VERTEX_ATTRIB_ENABLED && clientState->program > 0;
            if (a->state == VERTEX_ATTRIB_ENABLED || generic) {
                ArrayBuffer_putInt(&outputBuffer, (first + count) * stride);
                ArrayBuffer_putBytes(&outputBuffer, a->pointer, (first + count) * stride);
            } else if (a->state == VERTEX_ATTRIB_LEGACY_ENABLED) {
                ArrayBuffer_putBytes(&outputBuffer, (char *)a->pointer + first * stride, count * stride);
            }
        }
    }
}

static bool ensure_adapter(void)
{
    AcquireSRWLockExclusive(&adapter_lock);
    if (!adapter_ready) adapter_ready = hww_open(&adapter) != 0;
    bool ready = adapter_ready;
    ReleaseSRWLockExclusive(&adapter_lock);
    return ready;
}

static bool pipe_flush_locked(struct channel_pipe *p)
{
    if (!p->pending_bytes) return true;
    if (!hwgpu_write_all(p->chan, p->generation, 1, p->pending, p->pending_bytes)) return false;
    p->pending_bytes = 0;
    return true;
}

static bool pipe_flush(struct channel_pipe *p)
{
    if (!p) return false;
    AcquireSRWLockExclusive(&p->write_lock);
    bool ok = pipe_flush_locked(p);
    ReleaseSRWLockExclusive(&p->write_lock);
    return ok;
}

bool RingBuffer_write(RingBuffer *ring, const void *data, uint32_t size)
{
    struct channel_pipe *p = ring ? ring->sharedData : NULL;
    if (!p || (size && !data)) return false;
    if (!size) return true;

    AcquireSRWLockExclusive(&p->write_lock);
    bool ok = true;
    if (size > GLADIO_BATCH_BYTES) {
        ok = pipe_flush_locked(p) && hwgpu_write_all(p->chan, p->generation, 1, data, size);
    } else {
        if (p->pending_bytes + size > GLADIO_BATCH_BYTES) ok = pipe_flush_locked(p);
        if (ok) {
            memcpy(p->pending + p->pending_bytes, data, size);
            p->pending_bytes += size;
            if (p->pending_bytes >= GLADIO_BATCH_FLUSH_BYTES) ok = pipe_flush_locked(p);
        }
    }
    ReleaseSRWLockExclusive(&p->write_lock);
    return ok;
}

bool RingBuffer_writePacket(RingBuffer *ring, const void *header, uint32_t headerSize,
                            const void *data, uint32_t dataSize)
{
    struct channel_pipe *p = ring ? ring->sharedData : NULL;
    if (!p || (headerSize && !header) || (dataSize && !data) ||
        dataSize > UINT32_MAX - headerSize) return false;
    uint32_t size = headerSize + dataSize;
    if (!size) return true;

    AcquireSRWLockExclusive(&p->write_lock);
    bool ok = true;
    if (size > GLADIO_BATCH_BYTES) {
        const struct hwgpu_iovec packet[] = {{header, headerSize}, {data, dataSize}};
        ok = pipe_flush_locked(p) && hwgpu_writev_all(p->chan, p->generation, 1, packet, 2);
    } else {
        if (p->pending_bytes + size > GLADIO_BATCH_BYTES) ok = pipe_flush_locked(p);
        if (ok) {
            if (headerSize) memcpy(p->pending + p->pending_bytes, header, headerSize);
            if (dataSize) memcpy(p->pending + p->pending_bytes + headerSize, data, dataSize);
            p->pending_bytes += size;
            if (p->pending_bytes >= GLADIO_BATCH_FLUSH_BYTES) ok = pipe_flush_locked(p);
        }
    }
    ReleaseSRWLockExclusive(&p->write_lock);
    return ok;
}

bool RingBuffer_read(RingBuffer *ring, void *data, uint32_t size)
{
    struct channel_pipe *p = ring ? ring->sharedData : NULL;
    if (!p) return false;
    AcquireSRWLockExclusive(&p->write_lock);
    bool ok = pipe_flush_locked(p) && hwgpu_read_all(p->chan, p->generation, 1, data, size);
    ReleaseSRWLockExclusive(&p->write_lock);
    return ok;
}

void RingBuffer_free(RingBuffer *ring)
{
    (void)ring; /* the two pipe shims are embedded in gladio_wgl_context */
}

char *getCachedString(int name)
{
    return SparseArray_get(&glxContexts, name);
}

char *putCachedString(int name, char *string, int length)
{
    char *copy = malloc((size_t)length + 1);
    if (!copy) return NULL;
    memcpy(copy, string, (size_t)length);
    copy[length] = 0;
    SparseArray_put(&glxContexts, name, copy);
    return copy;
}

static bool client_size(HWND window, uint32_t *width, uint32_t *height)
{
    RECT r;
    if (!window || !GetClientRect(window, &r)) return false;
    LONG w = r.right - r.left, h = r.bottom - r.top;
    if (w < 1 || h < 1 || w > 4096 || h > 4096 || (uint64_t)w * (uint64_t)h > 8u * 1024u * 1024u)
        return false;
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    return true;
}

static bool queue_present(struct gladio_wgl_context *ctx)
{
    const short code = GLADIO_REQUEST_PRESENT;
    struct gladio_present present = {0};
    present.swap_interval = ctx->swap_interval;
    present.width = ctx->width;
    present.height = ctx->height;
    bool direct = false;
    if ((ctx->server_flags & GLADIO_SERVER_DIRECT_WINDOW) && ctx->window &&
        ctx->width && ctx->height) {
        RECT client = {0}, visible = {0}, covers[HWGPU_COVERS];
        int ncovers = 0;
        g_hwgpu_take_covers = 1;
        if (hwgpu_window_overlay_covers(ctx->window, &client, &visible, covers, &ncovers) &&
            (uint32_t)(client.right - client.left) == ctx->width &&
            (uint32_t)(client.bottom - client.top) == ctx->height) {
            present.flags = GLADIO_PRESENT_DIRECT_WINDOW;
            present.x = client.left;
            present.y = client.top;
            present.crop[0] = (uint32_t)visible.left;
            present.crop[1] = (uint32_t)visible.top;
            present.crop[2] = (uint32_t)visible.right;
            present.crop[3] = (uint32_t)visible.bottom;
            hwgpu_set_covers(hwgpu_chan_ctl(ctx->pipe.chan), covers, ncovers);
            hwgpu_update_cursor_ex(hwgpu_chan_ctl(ctx->pipe.chan), ctx->window, gladio_send_cursor_shape, 1);
            direct = true;
        }
    }
    if (!direct && (ctx->server_flags & GLADIO_SERVER_DIRECT_WINDOW))
        hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(ctx->pipe.chan));
    ctx->direct_present = direct;
    const int size = sizeof present;
    uint8_t header[6];
    memcpy(header, &code, sizeof code);
    memcpy(header + sizeof code, &size, sizeof size);
    return RingBuffer_writePacket(&ctx->tx, header, sizeof header,
                                  &present, sizeof present) && pipe_flush(&ctx->pipe);
}

static struct gladio_wgl_context *ctx_from_hrc(HGLRC hrc)
{
    return (struct gladio_wgl_context *)(uintptr_t)hrc;
}

static struct gladio_wgl_context *ctx_from_gl(GLContext *gl)
{
    return gl ? (struct gladio_wgl_context *)((char *)gl - offsetof(struct gladio_wgl_context, gl)) : NULL;
}

static void gladio_send_cursor_shape(uint32_t width, uint32_t height, int32_t hot_x, int32_t hot_y,
                                    const uint32_t *rgba)
{
    struct gladio_wgl_context *ctx = ctx_from_gl(currentGLContext);
    if (!ctx || !rgba || !width || !height || width > 64 || height > 64) return;
    const uint32_t pixels_size = width * height * 4;
    const uint32_t payload_size = sizeof(struct gladio_cursor_shape) + pixels_size;
    uint8_t packet[6 + sizeof(struct gladio_cursor_shape) + 64 * 64 * 4];
    const short code = GLADIO_REQUEST_CURSOR;
    const int32_t size = (int32_t)payload_size;
    const struct gladio_cursor_shape shape = {width, height, hot_x, hot_y};
    memcpy(packet, &code, sizeof code);
    memcpy(packet + sizeof code, &size, sizeof size);
    memcpy(packet + 6, &shape, sizeof shape);
    memcpy(packet + 6 + sizeof shape, rgba, pixels_size);
    RingBuffer_write(&ctx->tx, packet, 6 + payload_size);
}

static void flush_current_context(void)
{
    struct gladio_wgl_context *ctx = ctx_from_gl(currentGLContext);
    if (ctx) pipe_flush(&ctx->pipe);
}

static void forget_context(struct gladio_wgl_context *ctx)
{
    AcquireSRWLockExclusive(&contexts_lock);
    struct gladio_wgl_context **at = &contexts;
    while (*at && *at != ctx) at = &(*at)->next;
    if (*at) *at = ctx->next;
    ReleaseSRWLockExclusive(&contexts_lock);
}

static void close_channel(struct gladio_wgl_context *ctx)
{
    struct hww_escape e;
    memset(&e, 0, sizeof e);
    e.op = HWW_ESC_CLOSE;
    e.u.slot = ctx->opened.slot;
    hww_call(&adapter, &e);
}

HGLRC WINAPI gladio_wglCreateContext(HDC dc)
{
    if (!dc) { SetLastError(ERROR_INVALID_HANDLE); return NULL; }
    if (!ensure_adapter()) { SetLastError(ERROR_DEVICE_NOT_AVAILABLE); return NULL; }
    HWND window = WindowFromDC(dc);
    uint32_t width, height;
    if (!client_size(window, &width, &height)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return NULL; }

    struct gladio_wgl_context *ctx = calloc(1, sizeof *ctx);
    if (!ctx) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    AcquireSRWLockExclusive(&adapter_lock);
    LONG status = hww_open_channel(&adapter, &ctx->opened);
    ReleaseSRWLockExclusive(&adapter_lock);
    if (status < 0) { SetLastError((DWORD)status); free(ctx); return NULL; }

    void *chan = (void *)(uintptr_t)ctx->opened.chan;
    struct hwgpu_ctl *ctl = hwgpu_chan_ctl(chan);
    for (unsigned i = 0; i < 5000 && __atomic_load_n(&ctl->host_state, __ATOMIC_ACQUIRE) != HWGPU_HOST_READY; i++) Sleep(1);
    if (!hwgpu_alive(ctl, ctx->opened.generation)) { SetLastError(ERROR_TIMEOUT); goto fail; }

    struct gladio_hello hello = {sizeof hello, GLADIO_MAGIC, width, height, {0}};
    struct gladio_hello_reply reply = {0, 1, 0};
    if (!hwgpu_write_all(chan, ctx->opened.generation, 1, &hello, sizeof hello) ||
        !hwgpu_read_all(chan, ctx->opened.generation, 1, &reply, sizeof reply) ||
        reply.magic != GLADIO_MAGIC || reply.status) { SetLastError(ERROR_INVALID_DATA); goto fail; }

    ctx->pipe.chan = chan;
    ctx->pipe.generation = ctx->opened.generation;
    InitializeSRWLock(&ctx->pipe.write_lock);
    ctx->tx.sharedData = &ctx->pipe;
    ctx->rx.sharedData = &ctx->pipe;
    ctx->gl.id = (int)InterlockedIncrement(&next_context_id);
    ctx->icd_handle = (uint32_t)InterlockedIncrement(&next_icd_handle);
    ctx->glx.id = ctx->gl.id;
    ctx->glx.drawable = (GLXDrawable)(uintptr_t)window;
    GLClientState_init(&ctx->glx.clientState, NULL);
    GLVertexArrayObject_setBound(&ctx->glx.clientState, 0);
    ctx->gl.clientState = &ctx->glx.clientState;
    ctx->gl.glxContext = (GLXContext)&ctx->glx;
    ctx->gl.serverRing = &ctx->tx;
    ctx->gl.clientRing = &ctx->rx;
    ctx->dc = dc;
    ctx->window = window;
    ctx->width = width;
    ctx->height = height;
    ctx->server_flags = reply.flags;
    ctx->pixels = malloc((size_t)width * height * 4);
    if (!ctx->pixels) goto fail_state;

    AcquireSRWLockExclusive(&contexts_lock);
    ctx->next = contexts;
    contexts = ctx;
    ReleaseSRWLockExclusive(&contexts_lock);
    return (HGLRC)(uintptr_t)ctx;

fail_state:
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    GLClientState_destroy(&ctx->glx.clientState);
fail:
    close_channel(ctx);
    free(ctx);
    return NULL;
}

BOOL WINAPI gladio_wglMakeCurrent(HDC dc, HGLRC hrc)
{
    if (!dc && !hrc) {
        if (currentGLContext) {
            struct gladio_wgl_context *old = ctx_from_gl(currentGLContext);
            if (!pipe_flush(&old->pipe)) return FALSE;
            old->ownerThread = 0;
            currentGLContext = NULL;
        }
        return TRUE;
    }
    if (!dc || !hrc) return FALSE;
    struct gladio_wgl_context *ctx = ctx_from_hrc(hrc);
    if (!ctx || (ctx->ownerThread && ctx->ownerThread != GetCurrentThreadId())) return FALSE;
    if (currentGLContext && currentGLContext != &ctx->gl) {
        struct gladio_wgl_context *old = ctx_from_gl(currentGLContext);
        if (!pipe_flush(&old->pipe)) return FALSE;
        old->ownerThread = 0;
    }
    uint32_t w, h;
    if (!client_size(WindowFromDC(dc), &w, &h)) return FALSE;
    ctx->dc = dc;
    ctx->window = WindowFromDC(dc);
    ctx->ownerThread = GetCurrentThreadId();
    ctx->width = MIN(w, ctx->width);
    ctx->height = MIN(h, ctx->height);
    currentGLContext = &ctx->gl;
    glViewport(0, 0, (GLsizei)ctx->width, (GLsizei)ctx->height);
    return TRUE;
}

BOOL WINAPI gladio_wglDeleteContext(HGLRC hrc)
{
    struct gladio_wgl_context *ctx = ctx_from_hrc(hrc);
    if (!ctx || (ctx->ownerThread && ctx->ownerThread != GetCurrentThreadId())) return FALSE;
    pipe_flush(&ctx->pipe);
    if (currentGLContext == &ctx->gl) currentGLContext = NULL;
    forget_context(ctx);
    GLClientState_destroy(&ctx->glx.clientState);
    RingBuffer_free(&ctx->tx);
    RingBuffer_free(&ctx->rx);
    close_channel(ctx);
    free(ctx->pixels);
    free(ctx);
    return TRUE;
}

HGLRC WINAPI gladio_wglGetCurrentContext(void)
{
    return (HGLRC)(uintptr_t)ctx_from_gl(currentGLContext);
}

HDC WINAPI gladio_wglGetCurrentDC(void)
{
    struct gladio_wgl_context *ctx = ctx_from_gl(currentGLContext);
    return ctx ? ctx->dc : NULL;
}

BOOL WINAPI gladio_wglShareLists(HGLRC first, HGLRC second)
{
    (void)first; (void)second;
    return FALSE;
}

static void present_current(void)
{
    if (!currentGLContext) return;
    struct gladio_wgl_context *ctx = ctx_from_gl(currentGLContext);
    if (!ctx->dc || !ctx->window || !ctx->pixels) return;

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    /* glReadPixels is synchronous; it drains earlier draws and the transport batch. */
    glReadPixels(0, 0, (GLsizei)ctx->width, (GLsizei)ctx->height, GL_RGBA, GL_UNSIGNED_BYTE, ctx->pixels);
    /* GDI can consume bottom-up RGBA directly when the DIB describes its channel masks. */
    struct { BITMAPINFOHEADER header; DWORD masks[3]; } dib = {0};
    dib.header.biSize = sizeof dib.header;
    dib.header.biWidth = (LONG)ctx->width;
    dib.header.biHeight = (LONG)ctx->height;
    dib.header.biPlanes = 1;
    dib.header.biBitCount = 32;
    dib.header.biCompression = BI_BITFIELDS;
    dib.masks[0] = 0x000000ff;
    dib.masks[1] = 0x0000ff00;
    dib.masks[2] = 0x00ff0000;
    StretchDIBits(ctx->dc, 0, 0, (int)ctx->width, (int)ctx->height,
                  0, 0, (int)ctx->width, (int)ctx->height,
                  ctx->pixels, (const BITMAPINFO *)&dib, DIB_RGB_COLORS, SRCCOPY);
}

uint32_t gladio_icd_handle(HGLRC hrc)
{
    struct gladio_wgl_context *ctx = ctx_from_hrc(hrc);
    return ctx ? ctx->icd_handle : 0;
}

HGLRC gladio_hrc_from_icd(uint32_t handle)
{
    HGLRC result = NULL;
    AcquireSRWLockShared(&contexts_lock);
    for (struct gladio_wgl_context *ctx = contexts; ctx; ctx = ctx->next) {
        if (ctx->icd_handle == handle) {
            result = (HGLRC)(uintptr_t)ctx;
            break;
        }
    }
    ReleaseSRWLockShared(&contexts_lock);
    return result;
}

void gladio_present(HDC dc)
{
    if (currentGLContext && dc == gladio_wglGetCurrentDC()) {
        struct gladio_wgl_context *ctx = ctx_from_gl(currentGLContext);
        if (queue_present(ctx) && !ctx->direct_present) present_current();
    }
}

/* The system opengl32 dispatcher invokes this table entry directly, so glFlush must submit the
 * accumulated one-way command batch here. The exported GL symbol below is only the fallback path. */
void APIENTRY gladio_glFlush(void)
{
    gladio_glFlush_impl();
    flush_current_context();
}

PROC gladio_get_proc(LPCSTR name)
{
    return name && this_module ? (PROC)(void *)GetProcAddress(this_module, name) : NULL;
}

__declspec(dllexport) void APIENTRY glFlush(void)
{
    gladio_glFlush();
}

__declspec(dllexport) BOOL WINAPI wglSwapLayerBuffers(HDC dc, UINT planes)
{
    (void)planes;
    if (!currentGLContext || dc != gladio_wglGetCurrentDC()) return FALSE;
    gladio_present(dc);
    return TRUE;
}

__declspec(dllexport) PROC WINAPI wglGetProcAddress(LPCSTR name)
{
    return gladio_get_proc(name);
}

__declspec(dllexport) const char *WINAPI wglGetExtensionsStringARB(HDC dc)
{
    (void)dc;
    return "WGL_ARB_extensions_string WGL_EXT_swap_control";
}

__declspec(dllexport) BOOL WINAPI wglSwapIntervalEXT(int interval)
{
    if (!currentGLContext || interval < 0) return FALSE;
    ctx_from_gl(currentGLContext)->swap_interval = interval;
    return TRUE;
}

__declspec(dllexport) int WINAPI wglGetSwapIntervalEXT(void)
{
    struct gladio_wgl_context *ctx = ctx_from_gl(currentGLContext);
    return ctx ? ctx->swap_interval : 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) this_module = instance;
    return TRUE;
}
