/* WGL ICD context lifecycle, channel transport, batching, WGL extensions, and presentation. */
#define WGL_WGLEXT_PROTOTYPES 0
#include "hwgl_internal.h"
#include <GL/wglext.h>
#include <stdio.h>
#include <stdlib.h>

#include <hwgpu_ioctl.h>
#include <hwgpu_ring.h>
#include <hww_user.h>
#include <stdarg.h>

#define HWGL_BATCH_MAX_BYTES   (64u << 10)
#define HWGL_BATCH_FLUSH_BYTES (48u << 10)
#define HWGL_BATCH_MAX_COUNT   512u

namespace {

struct PendingAttribCfg {
    bool active = false;
    uint32_t major = 1;
    uint32_t minor = 0;
    uint32_t profile = 0; /* 0 = compat, 1 = core */
    uint32_t flags = 0;
    DHGLRC share_dh = 0;
};

struct BatchAccum {
    uint32_t count = 0;
    std::vector<uint8_t> buf;

    void reset() {
        count = 0;
        buf.clear();
    }
};

struct ChannelSingleton {
    SRWLOCK lock = SRWLOCK_INIT; /* protects I/O and batch */
    bool opened = false;
    bool failed = false;
    struct hww adapter{};
    struct hww_open chan_open{};
    void *chan = nullptr;
    uint32_t generation = 0;
    uint32_t next_seq = 1;

    uint32_t server_flags = 0;
    std::vector<uint8_t> func_bitmap;
    struct {
        std::string vendor;
        std::string renderer;
        std::string version_str;
        std::string glsl_str;
        std::string ext_str;
        std::vector<std::string> ext_list;
        std::unordered_map<uint32_t, int64_t> caps;
    } defaults;

    BatchAccum batch;
    std::vector<uint8_t> cursor_pkt;
};

static ChannelSingleton g_ch;
static SRWLOCK g_ctx_lock = SRWLOCK_INIT;
static std::unordered_map<DHGLRC, HwGlContext *> g_contexts;
static volatile LONG g_next_dhglrc = 1;
static volatile LONG g_next_ctx_id = 1;
static PFN_GETDHGLRC g_pfnGetDhglrc = nullptr;

static thread_local HwGlContext *tls_current_ctx = nullptr;
static thread_local PendingAttribCfg tls_pending_attribs;

static std::string utf8_exe_path() {
    wchar_t wpath[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, wpath, sizeof(wpath) / sizeof(wpath[0]));
    if (!n) return "unknown.exe";
    int bytes = WideCharToMultiByte(CP_UTF8, 0, wpath, int(n), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return "unknown.exe";
    std::string out(size_t(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wpath, int(n), &out[0], bytes, nullptr, nullptr);
    return out;
}

static void split_extensions(const std::string &s, std::vector<std::string> &out) {
    out.clear();
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && s[i] == ' ') i++;
        if (i >= n) break;
        size_t j = i;
        while (j < n && s[j] != ' ') j++;
        out.emplace_back(s, i, j - i);
        i = j;
    }
}

static bool parse_caps_and_strings(HwGlReader &r, uint32_t caps_cnt,
                                   uint32_t v_len, uint32_t r_len, uint32_t vs_len,
                                   uint32_t glsl_len, uint32_t ext_len,
                                   std::unordered_map<uint32_t, int64_t> &caps,
                                   std::string &vendor, std::string &renderer,
                                   std::string &version_str, std::string &glsl_str,
                                   std::string &ext_str, std::vector<std::string> &ext_list) {
    caps.clear();
    for (uint32_t i = 0; i < caps_cnt; i++) {
        hwgl_cap_kv kv{};
        if (!r.read(kv)) return false;
        caps[kv.pname] = kv.val;
    }
    auto read_s = [&](uint32_t len, std::string &dst) -> bool {
        if (!len) { dst.clear(); return true; }
        const uint8_t *p = r.view(hwgl_align4(len));
        if (!p) return false;
        dst.assign(reinterpret_cast<const char *>(p), len);
        return true;
    };
    if (!read_s(v_len, vendor) || !read_s(r_len, renderer) ||
        !read_s(vs_len, version_str) || !read_s(glsl_len, glsl_str) ||
        !read_s(ext_len, ext_str)) {
        return false;
    }
    split_extensions(ext_str, ext_list);
    return true;
}

static bool read_one_msg_locked(std::vector<uint8_t> &out) {
    hwgl_msg hdr{};
    if (!hwgpu_read_all(g_ch.chan, g_ch.generation, 1, &hdr, sizeof(hdr))) return false;
    if (hdr.magic != HWGL_MAGIC || hdr.size < sizeof(hwgl_msg) ||
        (hdr.size & 3u) || hdr.size > HWGL_MAX_MSG) {
        return false;
    }
    out.resize(hdr.size);
    memcpy(out.data(), &hdr, sizeof(hdr));
    if (hdr.size > sizeof(hdr) &&
        !hwgpu_read_all(g_ch.chan, g_ch.generation, 1,
                        out.data() + sizeof(hdr), hdr.size - sizeof(hdr))) {
        return false;
    }
    return true;
}

static bool flush_batch_locked() {
    BatchAccum &b = g_ch.batch;
    if (!b.count || b.buf.empty()) {
        b.reset();
        return true;
    }
    if (!g_ch.opened) {
        b.reset();
        return false;
    }
    bool ok = false;
    if (b.count == 1u) {
        ok = hwgpu_write_all(g_ch.chan, g_ch.generation, 1, b.buf.data(), b.buf.size()) != 0;
    } else {
        hwgl_batch hdr{};
        hdr.hdr.size = uint32_t(sizeof(hdr) + b.buf.size());
        hdr.hdr.magic = HWGL_MAGIC;
        hdr.hdr.op = HWGL_OP_BATCH;
        hdr.hdr.flags = 0u;
        hdr.hdr.seq = g_ch.next_seq++;
        hdr.count = b.count;
        const struct hwgpu_iovec iov[2] = {
            {&hdr, sizeof(hdr)},
            {b.buf.data(), b.buf.size()},
        };
        ok = hwgpu_writev_all(g_ch.chan, g_ch.generation, 1, iov, 2) != 0;
    }
    b.reset();
    return ok;
}

void hwgl_dbg_log(const char *fmt, ...) {
    char path[MAX_PATH]{};
    DWORD plen = GetEnvironmentVariableA("HWGL_LOG", path, sizeof(path));
    if (!plen || plen >= sizeof(path)) return;
    char buf[512];
    va_list a;
    va_start(a, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    OutputDebugStringA(buf);
    if (n > 0) {
        HANDLE f = CreateFileA(path, FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(f, buf, DWORD(n), &w, nullptr);
            CloseHandle(f);
        }
    }
}

static bool ensure_channel_locked() {
    if (g_ch.opened) return true;
    if (g_ch.failed) return false;

    if (!hww_open(&g_ch.adapter)) {
        hwgl_dbg_log("hwgl: hww_open failed (err=%lu)\n", GetLastError());
        g_ch.failed = true;
        return false;
    }
    LONG ch_st = hww_open_channel(&g_ch.adapter, &g_ch.chan_open);
    if (ch_st < 0) {
        hwgl_dbg_log("hwgl: hww_open_channel failed st=0x%08lx\n", (unsigned long)ch_st);
        hww_close(&g_ch.adapter);
        g_ch.failed = true;
        return false;
    }
    g_ch.chan = reinterpret_cast<void *>(uintptr_t(g_ch.chan_open.chan));
    g_ch.generation = g_ch.chan_open.generation;

    struct hwgpu_ctl *ctl = hwgpu_chan_ctl(g_ch.chan);
    for (unsigned i = 0; i < 5000 &&
                         __atomic_load_n(&ctl->host_state, __ATOMIC_ACQUIRE) != HWGPU_HOST_READY;
         i++) {
        Sleep(1);
    }
    if (!hwgpu_alive(ctl, g_ch.generation)) {
        hwgl_dbg_log("hwgl: channel not alive host_state=%u gen=%u expected=%u\n",
                     ctl->host_state, ctl->generation, g_ch.generation);
        g_ch.failed = true;
        return false;
    }

    std::string exe = utf8_exe_path();
    HwGlWriter hw;
    hwgl_begin_msg(hw, HWGL_OP_HELLO, HWGL_FLAG_SYNC, sizeof(hwgl_hello));
    uint32_t seq = g_ch.next_seq++;
    {
        auto *h = reinterpret_cast<hwgl_hello *>(hw.data());
        h->hdr.seq = seq;
        h->version = HWGL_VERSION;
        h->pid = GetCurrentProcessId();
        h->width = 1;
        h->height = 1;
        h->flags = 0;
        h->schema_hash = HWGL_SCHEMA_HASH;
        h->path_bytes = uint32_t(exe.size());
    }
    hw.put(exe.data(), exe.size());
    reinterpret_cast<hwgl_msg *>(hw.data())->size = uint32_t(hw.size());

    if (!hwgpu_write_all(g_ch.chan, g_ch.generation, 1, hw.data(), hw.size())) {
        hwgl_dbg_log("hwgl: hello write failed\n");
        g_ch.failed = true;
        return false;
    }
    std::vector<uint8_t> rbuf;
    if (!read_one_msg_locked(rbuf) || rbuf.size() < sizeof(hwgl_hello_reply)) {
        hwgl_dbg_log("hwgl: hello read failed rbuf=%zu\n", rbuf.size());
        g_ch.failed = true;
        return false;
    }
    hwgl_hello_reply rep{};
    memcpy(&rep, rbuf.data(), sizeof(rep));
    if (rep.status != 0 || rep.version != HWGL_VERSION || rep.schema_hash != HWGL_SCHEMA_HASH) {
        hwgl_dbg_log("hwgl: hello reply bad status=%d ver=%u hash=0x%x\n",
                     rep.status, rep.version, rep.schema_hash);
        g_ch.failed = true;
        return false;
    }
    g_ch.server_flags = rep.server_flags;

    HwGlReader rr(rbuf.data() + sizeof(rep), rbuf.size() - sizeof(rep));
    if (rep.func_bitmap_bytes) {
        const uint8_t *bp = rr.view(hwgl_align4(rep.func_bitmap_bytes));
        if (!bp) { g_ch.failed = true; return false; }
        g_ch.func_bitmap.assign(bp, bp + rep.func_bitmap_bytes);
    }
    if (!parse_caps_and_strings(rr, rep.caps_count, rep.vendor_bytes, rep.renderer_bytes,
                                rep.version_str_bytes, rep.glsl_str_bytes, rep.ext_str_bytes,
                                g_ch.defaults.caps, g_ch.defaults.vendor, g_ch.defaults.renderer,
                                g_ch.defaults.version_str, g_ch.defaults.glsl_str,
                                g_ch.defaults.ext_str, g_ch.defaults.ext_list)) {
        g_ch.failed = true;
        return false;
    }

    g_ch.opened = true;
    return true;
}

static bool send_async_locked(uint8_t *msg, size_t msg_len) {
    if (!ensure_channel_locked()) return false;
    auto *h = reinterpret_cast<hwgl_msg *>(msg);
    h->size = uint32_t(msg_len);
    h->seq = g_ch.next_seq++;

    if (msg_len > HWGL_BATCH_MAX_BYTES) {
        return flush_batch_locked() &&
               hwgpu_write_all(g_ch.chan, g_ch.generation, 1, msg, msg_len) != 0;
    }
    BatchAccum &b = g_ch.batch;
    if (b.count >= HWGL_BATCH_MAX_COUNT || b.buf.size() + msg_len > HWGL_BATCH_MAX_BYTES) {
        if (!flush_batch_locked()) return false;
    }
    b.buf.insert(b.buf.end(), msg, msg + msg_len);
    b.count++;
    if (b.buf.size() >= HWGL_BATCH_FLUSH_BYTES) {
        return flush_batch_locked();
    }
    return true;
}

static bool send_sync_raw_locked(uint8_t *msg, size_t msg_len, std::vector<uint8_t> &reply_buf) {
    if (!ensure_channel_locked() || !flush_batch_locked()) return false;
    auto *h = reinterpret_cast<hwgl_msg *>(msg);
    h->size = uint32_t(msg_len);
    h->flags |= HWGL_FLAG_SYNC;
    h->seq = g_ch.next_seq++;
    if (!hwgpu_write_all(g_ch.chan, g_ch.generation, 1, msg, msg_len)) return false;
    return read_one_msg_locked(reply_buf);
}

static void client_rect_dims(HWND window, uint32_t &w, uint32_t &h, bool &valid_wnd) {
    RECT r{};
    if (window && GetClientRect(window, &r)) {
        LONG cw = r.right - r.left;
        LONG ch = r.bottom - r.top;
        if (cw >= 1 && ch >= 1 && cw <= 4096 && ch <= 4096 &&
            uint64_t(cw) * uint64_t(ch) <= 16ull * 1024ull * 1024ull) {
            w = uint32_t(cw);
            h = uint32_t(ch);
            valid_wnd = true;
            return;
        }
    }
    w = 1;
    h = 1;
    valid_wnd = false;
}

static void send_cursor_shape_cb(uint32_t width, uint32_t height, int32_t hot_x, int32_t hot_y,
                                 const uint32_t *rgba) {
    if (!rgba || !width || !height || width > 64 || height > 64) return;
    HwGlWriter w;
    hwgl_begin_msg(w, HWGL_OP_CURSOR, 0u, sizeof(hwgl_cursor));
    auto *c = reinterpret_cast<hwgl_cursor *>(w.data());
    c->width = width;
    c->height = height;
    c->hot_x = hot_x;
    c->hot_y = hot_y;
    w.put(rgba, size_t(width) * size_t(height) * 4u);
    /* Caller (hwgl_wgl_swap_buffers) does not hold g_ch.lock around hwgpu_update_cursor_ex. */
    AcquireSRWLockExclusive(&g_ch.lock);
    send_async_locked(w.data(), w.size());
    ReleaseSRWLockExclusive(&g_ch.lock);
}

static void send_resize_locked(HwGlContext *ctx, uint32_t new_w, uint32_t new_h) {
    HwGlWriter w;
    hwgl_begin_msg(w, HWGL_OP_RESIZE, 0u, sizeof(hwgl_resize));
    auto *r = reinterpret_cast<hwgl_resize *>(w.data());
    r->ctx_id = ctx->ctx_id;
    r->width = new_w;
    r->height = new_h;
    send_async_locked(w.data(), w.size());
    ctx->width = new_w;
    ctx->height = new_h;
}

static HwGlContext *find_ctx_by_dh(DHGLRC dh) {
    if (!dh) return nullptr;
    AcquireSRWLockShared(&g_ctx_lock);
    auto it = g_contexts.find(dh);
    HwGlContext *c = (it != g_contexts.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&g_ctx_lock);
    return c;
}

static bool init_host_ctx_for_guest(HwGlContext *ctx, uint32_t share_ctx_id) {
    HwGlWriter req;
    hwgl_begin_msg(req, HWGL_OP_CREATE_CONTEXT, HWGL_FLAG_SYNC, sizeof(hwgl_create_context));
    auto *c = reinterpret_cast<hwgl_create_context *>(req.data());
    c->ctx_id = ctx->ctx_id;
    c->share_ctx_id = share_ctx_id;
    c->profile = ctx->profile;
    c->major = ctx->major;
    c->minor = ctx->minor;
    c->ctx_flags = ctx->ctx_flags;
    c->width = ctx->width;
    c->height = ctx->height;

    std::vector<uint8_t> rbuf;
    if (!hwgl_send_raw_sync(req, rbuf) || rbuf.size() < sizeof(hwgl_create_context_reply)) return false;
    hwgl_create_context_reply rep{};
    memcpy(&rep, rbuf.data(), sizeof(rep));
    if (rep.status != 0) return false;

    ctx->server_flags = rep.server_flags;
    HwGlReader rr(rbuf.data() + sizeof(rep), rbuf.size() - sizeof(rep));
    if (!parse_caps_and_strings(rr, rep.caps_count, rep.vendor_bytes, rep.renderer_bytes,
                                rep.version_str_bytes, rep.glsl_str_bytes, rep.ext_str_bytes,
                                ctx->caps, ctx->vendor, ctx->renderer,
                                ctx->version_str, ctx->glsl_str, ctx->ext_str, ctx->ext_list)) {
        return false;
    }
    return true;
}

/* WGL extension implementations */

static const char *WINAPI hwgl_wglGetExtensionsStringARB(HDC dc) {
    (void)dc;
    return "WGL_ARB_extensions_string "
           "WGL_EXT_extensions_string "
           "WGL_ARB_create_context "
           "WGL_ARB_create_context_profile "
           "WGL_ARB_pixel_format "
           "WGL_ARB_make_current_read "
           "WGL_EXT_swap_control "
           "WGL_EXT_swap_control_tear";
}

static const char *WINAPI hwgl_wglGetExtensionsStringEXT(void) {
    return hwgl_wglGetExtensionsStringARB(nullptr);
}

static BOOL WINAPI hwgl_wglGetPixelFormatAttribivARB(HDC hdc, int iPixelFormat, int iLayerPlane,
                                                    UINT nAttributes, const int *piAttributes,
                                                    int *piValues) {
    (void)hdc;
    if (!piAttributes || !piValues) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (iLayerPlane != 0) {
        if (nAttributes == 1 && piAttributes[0] == WGL_NUMBER_PIXEL_FORMATS_ARB) {
            piValues[0] = 1;
            return TRUE;
        }
        return FALSE;
    }
    for (UINT i = 0; i < nAttributes; i++) {
        int attr = piAttributes[i];
        if (attr == WGL_NUMBER_PIXEL_FORMATS_ARB) {
            piValues[i] = 1;
            continue;
        }
        if (iPixelFormat != 1) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        switch (attr) {
            case WGL_DRAW_TO_WINDOW_ARB:     piValues[i] = TRUE; break;
            case WGL_DRAW_TO_BITMAP_ARB:     piValues[i] = FALSE; break;
            case WGL_ACCELERATION_ARB:       piValues[i] = WGL_FULL_ACCELERATION_ARB; break;
            case WGL_NEED_PALETTE_ARB:       piValues[i] = FALSE; break;
            case WGL_NEED_SYSTEM_PALETTE_ARB:piValues[i] = FALSE; break;
            case WGL_SWAP_LAYER_BUFFERS_ARB: piValues[i] = FALSE; break;
            case WGL_SWAP_METHOD_ARB:        piValues[i] = WGL_SWAP_EXCHANGE_ARB; break;
            case WGL_NUMBER_OVERLAYS_ARB:    piValues[i] = 0; break;
            case WGL_NUMBER_UNDERLAYS_ARB:   piValues[i] = 0; break;
            case WGL_TRANSPARENT_ARB:        piValues[i] = FALSE; break;
            case WGL_SHARE_DEPTH_ARB:        piValues[i] = TRUE; break;
            case WGL_SHARE_STENCIL_ARB:      piValues[i] = TRUE; break;
            case WGL_SHARE_ACCUM_ARB:        piValues[i] = FALSE; break;
            case WGL_SUPPORT_GDI_ARB:        piValues[i] = FALSE; break;
            case WGL_SUPPORT_OPENGL_ARB:     piValues[i] = TRUE; break;
            case WGL_DOUBLE_BUFFER_ARB:      piValues[i] = TRUE; break;
            case WGL_STEREO_ARB:             piValues[i] = FALSE; break;
            case WGL_PIXEL_TYPE_ARB:         piValues[i] = WGL_TYPE_RGBA_ARB; break;
            case WGL_COLOR_BITS_ARB:         piValues[i] = 32; break;
            case WGL_RED_BITS_ARB:           piValues[i] = 8; break;
            case WGL_RED_SHIFT_ARB:          piValues[i] = 0; break;
            case WGL_GREEN_BITS_ARB:         piValues[i] = 8; break;
            case WGL_GREEN_SHIFT_ARB:        piValues[i] = 8; break;
            case WGL_BLUE_BITS_ARB:          piValues[i] = 8; break;
            case WGL_BLUE_SHIFT_ARB:         piValues[i] = 16; break;
            case WGL_ALPHA_BITS_ARB:         piValues[i] = 8; break;
            case WGL_ALPHA_SHIFT_ARB:        piValues[i] = 24; break;
            case WGL_ACCUM_BITS_ARB:         piValues[i] = 0; break;
            case WGL_DEPTH_BITS_ARB:         piValues[i] = 24; break;
            case WGL_STENCIL_BITS_ARB:       piValues[i] = 8; break;
            case WGL_AUX_BUFFERS_ARB:        piValues[i] = 0; break;
            case WGL_SAMPLE_BUFFERS_ARB:     piValues[i] = 0; break;
            case WGL_SAMPLES_ARB:            piValues[i] = 0; break;
            case 0x20A9 /* WGL_FRAMEBUFFER_SRGB_CAPABLE_ARB */: piValues[i] = TRUE; break;
            default:                         piValues[i] = 0; break;
        }
    }
    return TRUE;
}

static BOOL WINAPI hwgl_wglGetPixelFormatAttribfvARB(HDC hdc, int iPixelFormat, int iLayerPlane,
                                                    UINT nAttributes, const int *piAttributes,
                                                    FLOAT *pfValues) {
    if (!piAttributes || !pfValues) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    std::vector<int> iv(nAttributes, 0);
    if (!hwgl_wglGetPixelFormatAttribivARB(hdc, iPixelFormat, iLayerPlane,
                                           nAttributes, piAttributes, iv.data())) {
        return FALSE;
    }
    for (UINT i = 0; i < nAttributes; i++) pfValues[i] = FLOAT(iv[i]);
    return TRUE;
}

static BOOL WINAPI hwgl_wglChoosePixelFormatARB(HDC hdc, const int *piAttribIList,
                                                const FLOAT *pfAttribFList, UINT nMaxFormats,
                                                int *piFormats, UINT *nNumFormats) {
    (void)hdc; (void)pfAttribFList;
    if (!piFormats || !nNumFormats) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (piAttribIList) {
        for (int i = 0; piAttribIList[i]; i += 2) {
            if (piAttribIList[i] == WGL_STEREO_ARB && piAttribIList[i + 1]) {
                *nNumFormats = 0;
                return TRUE;
            }
        }
    }
    if (nMaxFormats > 0) {
        piFormats[0] = 1;
        *nNumFormats = 1;
    } else {
        *nNumFormats = 0;
    }
    return TRUE;
}

static HGLRC WINAPI hwgl_wglCreateContextAttribsARB(HDC hdc, HGLRC hShareContext,
                                                    const int *attribList) {
    if (!hdc) { SetLastError(ERROR_INVALID_HANDLE); return nullptr; }
    int major = 1, minor = 0, flags = 0, profile = WGL_CONTEXT_CORE_PROFILE_BIT_ARB;
    if (attribList) {
        for (int i = 0; attribList[i]; i += 2) {
            switch (attribList[i]) {
                case WGL_CONTEXT_MAJOR_VERSION_ARB: major = attribList[i + 1]; break;
                case WGL_CONTEXT_MINOR_VERSION_ARB: minor = attribList[i + 1]; break;
                case WGL_CONTEXT_FLAGS_ARB:         flags = attribList[i + 1]; break;
                case WGL_CONTEXT_PROFILE_MASK_ARB:  profile = attribList[i + 1]; break;
                default: break;
            }
        }
    }
    HMODULE gl32 = GetModuleHandleA("opengl32.dll");
    auto p_wglCreateContext = gl32 ? reinterpret_cast<HGLRC (WINAPI *)(HDC)>(
                                         GetProcAddress(gl32, "wglCreateContext"))
                                   : nullptr;
    if (!p_wglCreateContext) return nullptr;

    DHGLRC share_dh = 0;
    if (hShareContext) {
        share_dh = g_pfnGetDhglrc ? g_pfnGetDhglrc(hShareContext)
                                  : DHGLRC(uintptr_t(hShareContext));
    }

    PendingAttribCfg prev = tls_pending_attribs;
    tls_pending_attribs.active = true;
    tls_pending_attribs.major = major > 0 ? uint32_t(major) : 1u;
    tls_pending_attribs.minor = minor >= 0 ? uint32_t(minor) : 0u;
    tls_pending_attribs.flags = uint32_t(flags);
    bool compat_ver = (tls_pending_attribs.major < 3u) ||
                      (tls_pending_attribs.major == 3u && tls_pending_attribs.minor < 2u);
    tls_pending_attribs.profile =
        (compat_ver || (profile & WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB)) ? 0u : 1u;
    tls_pending_attribs.share_dh = share_dh;

    HGLRC hrc = p_wglCreateContext(hdc);
    tls_pending_attribs = prev;
    return hrc;
}

static BOOL WINAPI hwgl_wglSwapIntervalEXT(int interval) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return FALSE;
    ctx->swap_interval = interval;
    return TRUE;
}

static int WINAPI hwgl_wglGetSwapIntervalEXT(void) {
    HwGlContext *ctx = hwgl_current_ctx();
    return ctx ? ctx->swap_interval : 0;
}

static BOOL WINAPI hwgl_wglMakeContextCurrentARB(HDC draw_dc, HDC read_dc, HGLRC hglrc) {
    HMODULE gl32 = GetModuleHandleA("opengl32.dll");
    auto p_makeCurrent = gl32 ? reinterpret_cast<BOOL (WINAPI *)(HDC, HGLRC)>(
                                    GetProcAddress(gl32, "wglMakeCurrent"))
                              : nullptr;
    if (!p_makeCurrent) return FALSE;
    if (!p_makeCurrent(draw_dc, hglrc)) return FALSE;
    if (HwGlContext *ctx = hwgl_current_ctx()) ctx->read_dc = read_dc;
    return TRUE;
}

static HDC WINAPI hwgl_wglGetCurrentReadDCARB(void) {
    HwGlContext *ctx = hwgl_current_ctx();
    return ctx ? (ctx->read_dc ? ctx->read_dc : ctx->dc) : nullptr;
}

}  // namespace

/* ---- Transport helpers exposed to hwgl_state.cpp / hwgl_custom.cpp / hwgl_icd.cpp ---- */

HwGlContext *hwgl_current_ctx(void) {
    return tls_current_ctx;
}

void hwgl_flush_batch(void) {
    AcquireSRWLockExclusive(&g_ch.lock);
    flush_batch_locked();
    ReleaseSRWLockExclusive(&g_ch.lock);
}

void hwgl_send_async_call(HwGlContext *ctx, HwGlWriter &w) {
    (void)ctx;
    AcquireSRWLockExclusive(&g_ch.lock);
    send_async_locked(w.data(), w.size());
    ReleaseSRWLockExclusive(&g_ch.lock);
}

bool hwgl_send_two_async(HwGlWriter &first, HwGlWriter &second) {
    AcquireSRWLockExclusive(&g_ch.lock);
    bool ok = send_async_locked(first.data(), first.size()) &&
              send_async_locked(second.data(), second.size());
    ReleaseSRWLockExclusive(&g_ch.lock);
    return ok;
}

bool hwgl_send_async_present(HwGlWriter &req) {
    AcquireSRWLockExclusive(&g_ch.lock);
    auto *hdr = reinterpret_cast<hwgl_msg *>(req.data());
    hdr->flags &= ~HWGL_FLAG_SYNC;
    bool ok = send_async_locked(req.data(), req.size()) && flush_batch_locked();
    ReleaseSRWLockExclusive(&g_ch.lock);
    return ok;
}

bool hwgl_send_raw_sync(HwGlWriter &req, std::vector<uint8_t> &reply_buf) {
    AcquireSRWLockExclusive(&g_ch.lock);
    bool ok = send_sync_raw_locked(req.data(), req.size(), reply_buf);
    ReleaseSRWLockExclusive(&g_ch.lock);
    return ok;
}

bool hwgl_send_sync_call(HwGlContext *ctx, HwGlWriter &w, uint64_t &ret_bits,
                         std::vector<uint8_t> &out_buf) {
    (void)ctx;
    out_buf.clear();
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_raw_sync(w, rbuf) || rbuf.size() < sizeof(hwgl_call_reply)) return false;
    hwgl_call_reply rep{};
    memcpy(&rep, rbuf.data(), sizeof(rep));
    if (rep.status != 0) return false;
    ret_bits = rep.ret_bits;
    if (rep.out_bytes > 0) {
        size_t avail = rbuf.size() - sizeof(rep);
        if (rep.out_bytes > avail) return false;
        out_buf.assign(rbuf.data() + sizeof(rep), rbuf.data() + sizeof(rep) + rep.out_bytes);
    }
    return true;
}

bool hwgl_host_func_available(uint32_t func_id) {
    AcquireSRWLockExclusive(&g_ch.lock);
    bool ok = ensure_channel_locked();
    if (ok && func_id > 0 && func_id < HWGL_FN_COUNT) {
        size_t bi = func_id / 8u;
        ok = bi < g_ch.func_bitmap.size() && ((g_ch.func_bitmap[bi] >> (func_id % 8u)) & 1u) != 0;
    } else {
        ok = false;
    }
    ReleaseSRWLockExclusive(&g_ch.lock);
    return ok;
}

bool hwgl_host_resolve_proc(const char *name, uint32_t &out_func_id) {
    out_func_id = 0;
    if (!name || !*name) return false;
    size_t len = strlen(name) + 1u;
    HwGlWriter req;
    hwgl_begin_msg(req, HWGL_OP_RESOLVE_PROC, HWGL_FLAG_SYNC, sizeof(hwgl_resolve_proc));
    auto *p = reinterpret_cast<hwgl_resolve_proc *>(req.data());
    p->name_bytes = uint32_t(len);
    req.put(name, len);
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_raw_sync(req, rbuf) || rbuf.size() < sizeof(hwgl_resolve_proc_reply)) return false;
    hwgl_resolve_proc_reply rep{};
    memcpy(&rep, rbuf.data(), sizeof(rep));
    out_func_id = rep.func_id;
    return rep.status == 0 && rep.available != 0;
}

/* ---- WGL ICD entry implementations called by hwgl_icd.cpp ---- */

void hwgl_wgl_set_callbacks(INT count, PROC *procs) {
    if (procs && count >= 3) {
        g_pfnGetDhglrc = reinterpret_cast<PFN_GETDHGLRC>(procs[2]);
    }
}

void hwgl_wgl_process_attach(HMODULE mod) {
    (void)mod;
}

void hwgl_wgl_process_detach(void) {
    AcquireSRWLockExclusive(&g_ch.lock);
    if (g_ch.opened) {
        flush_batch_locked();
        struct hww_escape e{};
        e.op = HWW_ESC_CLOSE;
        e.u.slot = g_ch.chan_open.slot;
        hww_call(&g_ch.adapter, &e);
        hww_close(&g_ch.adapter);
        g_ch.opened = false;
    }
    ReleaseSRWLockExclusive(&g_ch.lock);
}

DHGLRC hwgl_wgl_create_context(HDC dc, int layer) {
    if (layer != 0 || !dc) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    AcquireSRWLockExclusive(&g_ch.lock);
    bool ch_ok = ensure_channel_locked();
    ReleaseSRWLockExclusive(&g_ch.lock);
    if (!ch_ok) { SetLastError(ERROR_DEVICE_NOT_AVAILABLE); return 0; }

    auto *ctx = new HwGlContext();
    ctx->ctx_id = uint32_t(InterlockedIncrement(&g_next_ctx_id));
    ctx->dhglrc = DHGLRC(InterlockedIncrement(&g_next_dhglrc));
    ctx->dc = dc;
    ctx->window = WindowFromDC(dc);
    bool valid_wnd = false;
    client_rect_dims(ctx->window, ctx->width, ctx->height, valid_wnd);

    uint32_t share_id = 0;
    if (tls_pending_attribs.active) {
        ctx->profile = tls_pending_attribs.profile;
        ctx->major = tls_pending_attribs.major;
        ctx->minor = tls_pending_attribs.minor;
        ctx->ctx_flags = tls_pending_attribs.flags;
        if (tls_pending_attribs.share_dh) {
            if (HwGlContext *sh = find_ctx_by_dh(tls_pending_attribs.share_dh)) share_id = sh->ctx_id;
        }
    }
    ctx->share_ctx_id = share_id;

    if (!init_host_ctx_for_guest(ctx, share_id)) {
        delete ctx;
        SetLastError(ERROR_INVALID_DATA);
        return 0;
    }

    AcquireSRWLockExclusive(&g_ctx_lock);
    g_contexts[ctx->dhglrc] = ctx;
    ReleaseSRWLockExclusive(&g_ctx_lock);
    return ctx->dhglrc;
}

BOOL hwgl_wgl_release_context(DHGLRC dh) {
    HwGlContext *ctx = dh ? find_ctx_by_dh(dh) : tls_current_ctx;
    if (!ctx) return FALSE;
    if (tls_current_ctx != ctx) return TRUE;

    HwGlWriter req;
    hwgl_begin_msg(req, HWGL_OP_MAKE_CURRENT, HWGL_FLAG_SYNC, sizeof(hwgl_make_current));
    std::vector<uint8_t> rbuf;
    hwgl_send_raw_sync(req, rbuf);
    ctx->owner_thread = 0;
    tls_current_ctx = nullptr;
    return TRUE;
}

BOOL hwgl_wgl_delete_context(DHGLRC dh) {
    HwGlContext *ctx = find_ctx_by_dh(dh);
    if (!ctx) return FALSE;

    if (tls_current_ctx == ctx) tls_current_ctx = nullptr;
    if (ctx->owner_thread == 0 || ctx->owner_thread == GetCurrentThreadId()) {
        ctx->owner_thread = 0;
    }

    AcquireSRWLockExclusive(&g_ctx_lock);
    g_contexts.erase(dh);
    ReleaseSRWLockExclusive(&g_ctx_lock);

    HwGlWriter req;
    hwgl_begin_msg(req, HWGL_OP_DESTROY_CONTEXT, HWGL_FLAG_SYNC, sizeof(hwgl_ctx_op));
    reinterpret_cast<hwgl_ctx_op *>(req.data())->ctx_id = ctx->ctx_id;
    std::vector<uint8_t> rbuf;
    hwgl_send_raw_sync(req, rbuf);
    delete ctx;
    return TRUE;
}

BOOL hwgl_wgl_set_context(HDC dc, DHGLRC dh) {
    if (!dc || !dh) {
        if (tls_current_ctx) hwgl_wgl_release_context(tls_current_ctx->dhglrc);
        return TRUE;
    }
    HwGlContext *ctx = find_ctx_by_dh(dh);
    if (!ctx) return FALSE;
    DWORD tid = GetCurrentThreadId();
    if (ctx->owner_thread && ctx->owner_thread != tid) return FALSE;

    if (tls_current_ctx && tls_current_ctx != ctx) {
        tls_current_ctx->owner_thread = 0;
    }

    HWND wnd = WindowFromDC(dc);
    uint32_t nw = ctx->width, nh = ctx->height;
    bool valid_wnd = false;
    client_rect_dims(wnd, nw, nh, valid_wnd);
    if (!valid_wnd) {
        nw = ctx->width;
        nh = ctx->height;
    }

    HwGlWriter req;
    hwgl_begin_msg(req, HWGL_OP_MAKE_CURRENT, HWGL_FLAG_SYNC, sizeof(hwgl_make_current));
    auto *m = reinterpret_cast<hwgl_make_current *>(req.data());
    m->ctx_id = ctx->ctx_id;
    m->width = nw;
    m->height = nh;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_raw_sync(req, rbuf) || rbuf.size() < sizeof(hwgl_status_reply)) return FALSE;
    hwgl_status_reply rep{};
    memcpy(&rep, rbuf.data(), sizeof(rep));
    if (rep.status != 0) return FALSE;

    ctx->dc = dc;
    ctx->window = wnd;
    ctx->width = nw;
    ctx->height = nh;
    ctx->owner_thread = tid;
    tls_current_ctx = ctx;
    return TRUE;
}

BOOL hwgl_wgl_share_lists(DHGLRC first, DHGLRC second) {
    HwGlContext *a = find_ctx_by_dh(first);
    HwGlContext *b = find_ctx_by_dh(second);
    if (!a || !b) return FALSE;
    if (a == b || b->share_ctx_id == a->ctx_id) return TRUE;
    if (tls_current_ctx == b) hwgl_wgl_release_context(second);

    HwGlWriter dreq;
    hwgl_begin_msg(dreq, HWGL_OP_DESTROY_CONTEXT, HWGL_FLAG_SYNC, sizeof(hwgl_ctx_op));
    reinterpret_cast<hwgl_ctx_op *>(dreq.data())->ctx_id = b->ctx_id;
    std::vector<uint8_t> rbuf;
    hwgl_send_raw_sync(dreq, rbuf);

    b->ctx_id = uint32_t(InterlockedIncrement(&g_next_ctx_id));
    b->share_ctx_id = a->ctx_id;
    return init_host_ctx_for_guest(b, a->ctx_id) ? TRUE : FALSE;
}

BOOL hwgl_wgl_swap_buffers(HDC dc) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return FALSE;
    HWND wnd = WindowFromDC(dc);
    if (!wnd) wnd = ctx->window;

    uint32_t client_w = ctx->width, client_h = ctx->height;
    bool valid_wnd = false;
    client_rect_dims(wnd, client_w, client_h, valid_wnd);

    HwGlWriter req;
    hwgl_begin_msg(req, HWGL_OP_PRESENT, HWGL_FLAG_SYNC, sizeof(hwgl_present));
    auto *p = reinterpret_cast<hwgl_present *>(req.data());
    p->ctx_id = ctx->ctx_id;
    p->swap_interval = ctx->swap_interval;
    p->width = ctx->width;
    p->height = ctx->height;

    bool direct = false;
    if ((ctx->server_flags & HWGL_SERVER_DIRECT_WINDOW) && wnd &&
        ctx->width && ctx->height && valid_wnd &&
        client_w == ctx->width && client_h == ctx->height) {
        RECT client{}, visible{}, covers[HWGPU_COVERS]{};
        int ncovers = 0;
        bool full_screen = hwgpu_window_fills_screen(wnd) != 0;
        bool have_geometry = false;
        if (full_screen) {
            POINT origin{0, 0};
            if (GetClientRect(wnd, &client) && ClientToScreen(wnd, &origin)) {
                client.left = origin.x;
                client.top = origin.y;
                client.right += origin.x;
                client.bottom += origin.y;
                visible = {0, 0, LONG(ctx->width), LONG(ctx->height)};
                have_geometry = uint32_t(client.right - client.left) == ctx->width &&
                                uint32_t(client.bottom - client.top) == ctx->height;
            }
        } else {
            g_hwgpu_take_covers = 1;
            have_geometry = hwgpu_window_overlay_covers(wnd, &client, &visible, covers, &ncovers) &&
                            uint32_t(client.right - client.left) == ctx->width &&
                            uint32_t(client.bottom - client.top) == ctx->height;
        }
        if (have_geometry) {
            p->flags = HWGL_PRESENT_DIRECT_WINDOW;
            p->x = client.left;
            p->y = client.top;
            p->crop[0] = uint32_t(visible.left);
            p->crop[1] = uint32_t(visible.top);
            p->crop[2] = uint32_t(visible.right);
            p->crop[3] = uint32_t(visible.bottom);
            if (g_ch.chan) {
                hwgpu_set_covers(hwgpu_chan_ctl(g_ch.chan), covers, ncovers);
                hwgpu_update_cursor_ex(hwgpu_chan_ctl(g_ch.chan), wnd, send_cursor_shape_cb, 1);
            }
            direct = true;
        }
    }
    if (!direct) {
        if ((ctx->server_flags & HWGL_SERVER_DIRECT_WINDOW) && g_ch.chan) {
            hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_ch.chan));
        }
        p->flags = HWGL_PRESENT_READBACK;
    }
    ctx->direct_present = direct;

    if (direct) {
        // Keep this frame's GL calls and present in one ordered ring submit. The host owns
        // execution and scanout; waiting for its reply here only throttles guest submission.
        return hwgl_send_async_present(req) ? TRUE : FALSE;
    }

    std::vector<uint8_t> rbuf;
    if (!hwgl_send_raw_sync(req, rbuf) || rbuf.size() < sizeof(hwgl_present_reply)) return FALSE;
    hwgl_present_reply rep{};
    memcpy(&rep, rbuf.data(), sizeof(rep));
    if (rep.status != 0) return FALSE;

    if (rep.data_bytes > 0 && dc && rep.width && rep.height &&
        sizeof(rep) + rep.data_bytes <= rbuf.size()) {
        struct {
            BITMAPINFOHEADER header;
            DWORD masks[3];
        } dib{};
        dib.header.biSize = sizeof(dib.header);
        dib.header.biWidth = LONG(rep.width);
        dib.header.biHeight = LONG(rep.height); /* bottom-up RGBA from glReadPixels */
        dib.header.biPlanes = 1;
        dib.header.biBitCount = 32;
        dib.header.biCompression = BI_BITFIELDS;
        dib.masks[0] = 0x000000FFu;
        dib.masks[1] = 0x0000FF00u;
        dib.masks[2] = 0x00FF0000u;
        const int dst_w = valid_wnd ? int(client_w) : int(rep.width);
        const int dst_h = valid_wnd ? int(client_h) : int(rep.height);
        StretchDIBits(dc, 0, 0, dst_w, dst_h,
                      0, 0, int(rep.width), int(rep.height),
                      rbuf.data() + sizeof(rep),
                      reinterpret_cast<const BITMAPINFO *>(&dib),
                      DIB_RGB_COLORS, SRCCOPY);
    }

    if (valid_wnd && (client_w != ctx->width || client_h != ctx->height)) {
        AcquireSRWLockExclusive(&g_ch.lock);
        send_resize_locked(ctx, client_w, client_h);
        ReleaseSRWLockExclusive(&g_ch.lock);
    }
    return TRUE;
}

PROC hwgl_wgl_get_ext_proc(const char *name) {
    if (!name) return nullptr;
    if (strcmp(name, "wglGetExtensionsStringARB") == 0)
        return reinterpret_cast<PROC>(hwgl_wglGetExtensionsStringARB);
    if (strcmp(name, "wglGetExtensionsStringEXT") == 0)
        return reinterpret_cast<PROC>(hwgl_wglGetExtensionsStringEXT);
    if (strcmp(name, "wglCreateContextAttribsARB") == 0)
        return reinterpret_cast<PROC>(hwgl_wglCreateContextAttribsARB);
    if (strcmp(name, "wglChoosePixelFormatARB") == 0)
        return reinterpret_cast<PROC>(hwgl_wglChoosePixelFormatARB);
    if (strcmp(name, "wglGetPixelFormatAttribivARB") == 0)
        return reinterpret_cast<PROC>(hwgl_wglGetPixelFormatAttribivARB);
    if (strcmp(name, "wglGetPixelFormatAttribfvARB") == 0)
        return reinterpret_cast<PROC>(hwgl_wglGetPixelFormatAttribfvARB);
    if (strcmp(name, "wglSwapIntervalEXT") == 0)
        return reinterpret_cast<PROC>(hwgl_wglSwapIntervalEXT);
    if (strcmp(name, "wglGetSwapIntervalEXT") == 0)
        return reinterpret_cast<PROC>(hwgl_wglGetSwapIntervalEXT);
    if (strcmp(name, "wglMakeContextCurrentARB") == 0)
        return reinterpret_cast<PROC>(hwgl_wglMakeContextCurrentARB);
    if (strcmp(name, "wglGetCurrentReadDCARB") == 0)
        return reinterpret_cast<PROC>(hwgl_wglGetCurrentReadDCARB);
    return nullptr;
}
