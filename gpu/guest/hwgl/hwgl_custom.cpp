/* Custom OpenGL function implementations for HwGL guest ICD (222 canonical functions).
 * Must stay wire-compatible with hwgl_host_custom_call in gpu/host/hwgl/hwgl.cpp.
 */
#include "hwgl_internal.h"
#include <string.h>
#include <unordered_set>

namespace {

static SRWLOCK g_warn_lock = SRWLOCK_INIT;
static std::unordered_set<std::string> g_warned_unsup;

struct HwGlModuleRange {
    uintptr_t first;
    uintptr_t last;
};

static HwGlModuleRange hwgl_module_range(const char *name) {
    HMODULE module = GetModuleHandleA(name);
    if (!module) return {};
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(module);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return {};
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(
        reinterpret_cast<const uint8_t *>(module) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || !nt->OptionalHeader.SizeOfImage) return {};
    uintptr_t first = reinterpret_cast<uintptr_t>(module);
    return {first, first + nt->OptionalHeader.SizeOfImage};
}

static bool hwgl_in_module(const void *address, const HwGlModuleRange &range) {
    uintptr_t p = reinterpret_cast<uintptr_t>(address);
    return range.first && p >= range.first && p < range.last;
}

/* Windows' OpenGL32 SwapBuffers wrapper calls the ICD's glFinish through GDI before
 * DrvSwapBuffers. For a direct, uncapped present, the following ordered present is the
 * completion boundary: the host executes all queued GL work before handing that frame to
 * Vulkan/scanout. Keep explicit application glFinish calls synchronous by identifying the
 * wrapper's OpenGL32 -> GDI stack, rather than weakening Finish globally. */
static bool hwgl_is_swap_wrapper_finish(void) {
    static const HwGlModuleRange gl32 = hwgl_module_range("opengl32.dll");
    static const HwGlModuleRange gdi = hwgl_module_range("gdi32full.dll");
    static const HwGlModuleRange gdi_legacy = hwgl_module_range("gdi32.dll");
    if (!gl32.first || (!gdi.first && !gdi_legacy.first)) return false;

    void *frames[10]{};
    USHORT count = CaptureStackBackTrace(0, 10, frames, nullptr);
    bool seen_gl32 = false;
    for (USHORT i = 0; i < count; ++i) {
        if (hwgl_in_module(frames[i], gl32)) {
            seen_gl32 = true;
        } else if (seen_gl32 && (hwgl_in_module(frames[i], gdi) ||
                                 hwgl_in_module(frames[i], gdi_legacy))) {
            return true;
        }
    }
    return false;
}

static void put_wire_upload(HwGlWriter &w, bool is_pbo, const void *ptr, uint64_t bytes) {
    if (is_pbo) {
        w.write(uint32_t(HWGL_PTR_OFFSET));
        w.write(uint64_t(uintptr_t(ptr)));
    } else if (!ptr) {
        w.write(uint32_t(HWGL_PTR_NULL));
    } else {
        uint32_t len = bytes <= (32ull << 20) ? uint32_t(bytes) : 0u;
        w.write(len);
        if (len) w.put(ptr, len);
    }
}

static void put_wire_str_list(HwGlWriter &w, GLsizei count, const GLchar *const *strs,
                              const GLint *lengths) {
    if (count <= 0 || !strs) return;
    for (GLsizei i = 0; i < count; i++) {
        const GLchar *s = strs[i];
        if (!s) {
            w.write(uint32_t(HWGL_PTR_NULL));
            continue;
        }
        uint32_t slen = (lengths && lengths[i] >= 0) ? uint32_t(lengths[i]) : uint32_t(strlen(s));
        w.write(slen);
        if (slen) w.put(s, slen);
    }
}

template <typename LenT>
static void finish_info_string_query(HwGlContext *ctx, HwGlWriter &w, GLsizei buf_size,
                                     LenT *length, GLchar *out_str) {
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) {
        if (length) *length = 0;
        if (out_str && buf_size > 0) out_str[0] = '\0';
        return;
    }
    HwGlReader rr(rbuf.data(), rbuf.size());
    int32_t actual_len = 0;
    uint32_t wb = 0;
    if (!rr.read(actual_len) || !rr.read(wb)) return;
    if (length) *length = LenT(actual_len);
    if (wb > 0) {
        const uint8_t *sp = rr.view(hwgl_align4(wb));
        if (sp && out_str && buf_size > 0) {
            size_t cp = std::min<size_t>(wb, size_t(buf_size));
            memcpy(out_str, sp, cp);
            out_str[cp - 1u] = '\0';
        }
    } else if (out_str && buf_size > 0) {
        out_str[0] = '\0';
    }
}

static bool local_state_lookup(HwGlContext *ctx, GLenum pname, int64_t &out_val) {
    switch (pname) {
        case GL_ARRAY_BUFFER_BINDING:
            out_val = ctx->bound_buf(GL_ARRAY_BUFFER); return true;
        case GL_ELEMENT_ARRAY_BUFFER_BINDING:
            out_val = ctx->bound_buf(GL_ELEMENT_ARRAY_BUFFER); return true;
        case GL_PIXEL_PACK_BUFFER_BINDING:
            out_val = ctx->bound_buf(GL_PIXEL_PACK_BUFFER); return true;
        case GL_PIXEL_UNPACK_BUFFER_BINDING:
            out_val = ctx->bound_buf(GL_PIXEL_UNPACK_BUFFER); return true;
        case GL_UNIFORM_BUFFER_BINDING:
            out_val = ctx->bound_buf(GL_UNIFORM_BUFFER); return true;
        case GL_DRAW_INDIRECT_BUFFER_BINDING:
            out_val = ctx->bound_buf(GL_DRAW_INDIRECT_BUFFER); return true;
        case GL_VERTEX_ARRAY_BINDING:
            out_val = ctx->cur_vao; return true;
        case GL_CLIENT_ACTIVE_TEXTURE:
            out_val = ctx->client_active_tex; return true;
        case GL_UNPACK_ALIGNMENT:    out_val = ctx->unpack.alignment; return true;
        case GL_UNPACK_ROW_LENGTH:   out_val = ctx->unpack.row_length; return true;
        case GL_UNPACK_IMAGE_HEIGHT: out_val = ctx->unpack.image_height; return true;
        case GL_UNPACK_SKIP_PIXELS:  out_val = ctx->unpack.skip_pixels; return true;
        case GL_UNPACK_SKIP_ROWS:    out_val = ctx->unpack.skip_rows; return true;
        case GL_UNPACK_SKIP_IMAGES:  out_val = ctx->unpack.skip_images; return true;
        case GL_PACK_ALIGNMENT:      out_val = ctx->pack.alignment; return true;
        case GL_PACK_ROW_LENGTH:     out_val = ctx->pack.row_length; return true;
        case GL_PACK_IMAGE_HEIGHT:   out_val = ctx->pack.image_height; return true;
        case GL_PACK_SKIP_PIXELS:    out_val = ctx->pack.skip_pixels; return true;
        case GL_PACK_SKIP_ROWS:      out_val = ctx->pack.skip_rows; return true;
        case GL_PACK_SKIP_IMAGES:    out_val = ctx->pack.skip_images; return true;
        default: break;
    }
    auto it = ctx->caps.find(pname);
    if (it != ctx->caps.end()) {
        out_val = it->second;
        return true;
    }
    return false;
}

template <typename T>
static void custom_get_paramv(uint32_t func_id, GLenum pname, T *params) {
    if (!params) return;
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;

    int64_t lv = 0;
    if (local_state_lookup(ctx, pname, lv)) {
        *params = static_cast<T>(lv);
        return;
    }

    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, func_id, 1);
    w.write(uint32_t(pname));
    w.write(uint32_t(1u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (!rr.read(cnt) || !cnt) return;
    uint32_t bytes = cnt * uint32_t(sizeof(T));
    const uint8_t *p = rr.view(hwgl_align4(bytes));
    if (p) memcpy(params, p, bytes);
}

static void record_client_attr(HwGlClientAttrState &a, GLuint vbo, GLint size, GLenum type,
                               GLboolean norm, GLsizei stride, const void *ptr,
                               uint32_t generic_kind = HWGL_ATTR_GENERIC_FLOAT) {
    a.is_client = (vbo == 0);
    a.generic_kind = generic_kind;
    a.vbo = vbo;
    a.pointer = ptr;
    a.size = size;
    a.type = type;
    a.normalized = norm;
    a.stride = stride;
}

static void sync_or_queue_pointer(HwGlWriter &w, HwGlClientAttrState &a, GLuint vbo,
                                  GLint size, GLenum type, GLboolean norm, GLsizei stride,
                                  const void *ptr, uint32_t generic_kind = HWGL_ATTR_GENERIC_FLOAT) {
    record_client_attr(a, vbo, size, type, norm, stride, ptr, generic_kind);
    if (vbo != 0) {
        w.write(uint32_t(HWGL_PTR_OFFSET));
        w.write(uint64_t(uintptr_t(ptr)));
        hwgl_send_async_call(hwgl_current_ctx(), w);
    } else if (!ptr) {
        w.write(uint32_t(HWGL_PTR_NULL));
        hwgl_send_async_call(hwgl_current_ctx(), w);
    }
    /* When vbo == 0 && ptr != nullptr: uploaded tightly on draw via HWGL_OP_UPLOAD_CLIENT_ARRAYS. */
}

static void forward_draw_with_client_check(HwGlContext *ctx, HwGlWriter &draw_w,
                                           bool is_indexed, GLint first_arg, GLsizei count,
                                           GLenum index_type, const void *indices_arg,
                                           GLint basevertex, GLsizei instance_count,
                                           size_t first_patch_off = 0, size_t idx_tag_off = 0) {
    GLint first_eff = first_arg;
    const void *idx_eff = indices_arg;
    bool used_ebo = false;
    HwGlWriter up_w;
    bool uploaded = hwgl_build_client_upload(ctx, up_w, is_indexed, first_eff, count,
                                             index_type, idx_eff, basevertex, instance_count,
                                             used_ebo);
    if (!is_indexed && first_patch_off && first_eff != first_arg) {
        int32_t v = first_eff;
        memcpy(draw_w.data() + first_patch_off, &v, sizeof(v));
    }
    if (is_indexed && used_ebo && idx_tag_off) {
        uint32_t tag = HWGL_PTR_OFFSET;
        uint64_t off = uint64_t(uintptr_t(idx_eff));
        memcpy(draw_w.data() + idx_tag_off, &tag, 4);
        memcpy(draw_w.data() + idx_tag_off + 4, &off, 8);
    }
    if (uploaded) {
        hwgl_send_two_async(up_w, draw_w);
    } else {
        hwgl_send_async_call(ctx, draw_w);
    }
}

}  // namespace

void hwgl_warn_unsupported(const char *name) {
    if (!name) return;
    AcquireSRWLockExclusive(&g_warn_lock);
    bool inserted = g_warned_unsup.insert(name).second;
    ReleaseSRWLockExclusive(&g_warn_lock);
    if (inserted) {
        char buf[256];
        snprintf(buf, sizeof(buf), "hwgl: unsupported OpenGL function %s called (ignored)\n", name);
        OutputDebugStringA(buf);
    }
}

/* ========================================================================== */
/* Flush / Finish / Error / Sync                                              */
/* ========================================================================== */

void hwgl_custom_Flush(void) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_Flush, 0);
    hwgl_send_async_call(ctx, w);
    // A direct frame's following SwapBuffers flushes this batch together with its present.
    if (!ctx->direct_present) hwgl_flush_batch();
}

void hwgl_custom_Finish(void) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    if (ctx->direct_present && ctx->swap_interval == 0 && hwgl_is_swap_wrapper_finish()) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_Finish, 1);
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    hwgl_send_sync_call(ctx, w, ret_bits, rbuf);
}

GLenum hwgl_custom_GetError(void) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return GL_INVALID_OPERATION;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetError, 1);
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return GL_NO_ERROR;
    return GLenum(ret_bits);
}

GLsync hwgl_custom_FenceSync(GLenum condition, GLbitfield flags) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return nullptr;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_FenceSync, 1);
    w.write(uint32_t(condition));
    w.write(uint32_t(flags));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return nullptr;
    return reinterpret_cast<GLsync>(uintptr_t(uint32_t(ret_bits)));
}

GLboolean hwgl_custom_IsSync(GLsync sync) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !sync) return GL_FALSE;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_IsSync, 1);
    w.write(uint32_t(uintptr_t(sync)));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return GL_FALSE;
    return GLboolean(ret_bits);
}

void hwgl_custom_DeleteSync(GLsync sync) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !sync) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DeleteSync, 0);
    w.write(uint32_t(uintptr_t(sync)));
    hwgl_send_async_call(ctx, w);
}

GLenum hwgl_custom_ClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !sync) return GL_WAIT_FAILED;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ClientWaitSync, 1);
    w.write(uint32_t(uintptr_t(sync)));
    w.write(uint32_t(flags));
    w.write(uint64_t(timeout));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return GL_WAIT_FAILED;
    return GLenum(ret_bits);
}

void hwgl_custom_WaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !sync) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_WaitSync, 0);
    w.write(uint32_t(uintptr_t(sync)));
    w.write(uint32_t(flags));
    w.write(uint64_t(timeout));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_GetSynciv(GLsync sync, GLenum pname, GLsizei bufSize, GLsizei *length, GLint *values) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !sync) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetSynciv, 1);
    w.write(uint32_t(uintptr_t(sync)));
    w.write(uint32_t(pname));
    w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr ? 1u : 0u));
    w.write(uint32_t(values != nullptr ? 1u : 0u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    int32_t al = 0;
    uint32_t cnt = 0;
    if (!rr.read(al) || !rr.read(cnt)) return;
    if (length) *length = al;
    if (cnt > 0 && values) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLint)));
        if (p) memcpy(values, p, cnt * sizeof(GLint));
    }
}

/* ========================================================================== */
/* Strings                                                                    */
/* ========================================================================== */

const GLubyte *hwgl_custom_GetString(GLenum name) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return nullptr;
    switch (name) {
        case GL_VENDOR:   return reinterpret_cast<const GLubyte *>(ctx->vendor.c_str());
        case GL_RENDERER: return reinterpret_cast<const GLubyte *>(ctx->renderer.c_str());
        case GL_VERSION:  return reinterpret_cast<const GLubyte *>(ctx->version_str.c_str());
        case GL_SHADING_LANGUAGE_VERSION: return reinterpret_cast<const GLubyte *>(ctx->glsl_str.c_str());
        case GL_EXTENSIONS:
            return ctx->ext_str.empty() ? reinterpret_cast<const GLubyte *>("")
                                        : reinterpret_cast<const GLubyte *>(ctx->ext_str.c_str());
        default: break;
    }
    auto it = ctx->extra_strings.find(uint64_t(name));
    if (it != ctx->extra_strings.end()) {
        return reinterpret_cast<const GLubyte *>(it->second.c_str());
    }
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetString, 1);
    w.write(uint32_t(name));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return nullptr;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t len = 0;
    if (!rr.read(len) || !len) return nullptr;
    const uint8_t *p = rr.view(hwgl_align4(len));
    if (!p) return nullptr;
    auto &cached = ctx->extra_strings[uint64_t(name)];
    cached.assign(reinterpret_cast<const char *>(p), strnlen(reinterpret_cast<const char *>(p), len));
    return reinterpret_cast<const GLubyte *>(cached.c_str());
}

const GLubyte *hwgl_custom_GetStringi(GLenum name, GLuint index) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return nullptr;
    if (name == GL_EXTENSIONS && !ctx->ext_list.empty()) {
        if (index >= ctx->ext_list.size()) return nullptr;
        return reinterpret_cast<const GLubyte *>(ctx->ext_list[index].c_str());
    }
    uint64_t key = (uint64_t(name) << 32) | uint64_t(index);
    auto it = ctx->extra_strings.find(key);
    if (it != ctx->extra_strings.end()) {
        return reinterpret_cast<const GLubyte *>(it->second.c_str());
    }
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetStringi, 1);
    w.write(uint32_t(name));
    w.write(uint32_t(index));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return nullptr;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t len = 0;
    if (!rr.read(len) || !len) return nullptr;
    const uint8_t *p = rr.view(hwgl_align4(len));
    if (!p) return nullptr;
    auto &cached = ctx->extra_strings[key];
    cached.assign(reinterpret_cast<const char *>(p), strnlen(reinterpret_cast<const char *>(p), len));
    return reinterpret_cast<const GLubyte *>(cached.c_str());
}

void hwgl_custom_GetProgramStringARB(GLenum target, GLenum pname, GLvoid *string) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetProgramStringARB, 1);
    w.write(uint32_t(target));
    w.write(uint32_t(pname));
    w.write(uint32_t(string != nullptr ? 1u : 0u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t bytes = 0;
    if (rr.read(bytes) && bytes && string) {
        const uint8_t *p = rr.view(hwgl_align4(bytes));
        if (p) memcpy(string, p, bytes);
    }
}

void hwgl_custom_GetProgramStringNV(GLuint id, GLenum pname, GLubyte *program) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetProgramStringNV, 1);
    w.write(uint32_t(id));
    w.write(uint32_t(pname));
    w.write(uint32_t(program != nullptr ? 1u : 0u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t bytes = 0;
    if (rr.read(bytes) && bytes && program) {
        const uint8_t *p = rr.view(hwgl_align4(bytes));
        if (p) memcpy(program, p, bytes);
    }
}

void hwgl_custom_GetNamedProgramStringEXT(GLuint program, GLenum target, GLenum pname, GLvoid *string) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetNamedProgramStringEXT, 1);
    w.write(uint32_t(program));
    w.write(uint32_t(target));
    w.write(uint32_t(pname));
    w.write(uint32_t(string != nullptr ? 1u : 0u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t bytes = 0;
    if (rr.read(bytes) && bytes && string) {
        const uint8_t *p = rr.view(hwgl_align4(bytes));
        if (p) memcpy(string, p, bytes);
    }
}

/* ========================================================================== */
/* PixelStore & Uploads                                                       */
/* ========================================================================== */

void hwgl_custom_PixelStorei(GLenum pname, GLint param) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    hwgl_pixel_store_set(&ctx->unpack, &ctx->pack, pname, param);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_PixelStorei, 0);
    w.write(uint32_t(pname));
    w.write(int32_t(param));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_PixelStoref(GLenum pname, GLfloat param) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    hwgl_pixel_store_set(&ctx->unpack, &ctx->pack, pname, int32_t(param));
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_PixelStoref, 0);
    w.write(uint32_t(pname));
    w.write(float(param));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_Bitmap(GLsizei width, GLsizei height, GLfloat xorig, GLfloat yorig,
                        GLfloat xmove, GLfloat ymove, const GLubyte *bitmap) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_UNPACK_BUFFER) != 0;
    uint64_t bytes = (!pbo && bitmap && width > 0 && height > 0)
                         ? hwgl_pixel_image_bytes(&ctx->unpack, 2u, width, height, 1, GL_COLOR_INDEX, GL_BITMAP)
                         : 0ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_Bitmap, 0);
    w.write(int32_t(width)); w.write(int32_t(height));
    w.write(float(xorig)); w.write(float(yorig));
    w.write(float(xmove)); w.write(float(ymove));
    put_wire_upload(w, pbo, bitmap, bytes);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_DrawPixels(GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid *pixels) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_UNPACK_BUFFER) != 0;
    uint64_t bytes = (!pbo && pixels) ? hwgl_pixel_image_bytes(&ctx->unpack, 2u, width, height, 1, format, type) : 0ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawPixels, 0);
    w.write(int32_t(width)); w.write(int32_t(height));
    w.write(uint32_t(format)); w.write(uint32_t(type));
    put_wire_upload(w, pbo, pixels, bytes);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_PolygonStipple(const GLubyte *mask) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_UNPACK_BUFFER) != 0;
    uint64_t bytes = (!pbo && mask) ? 128ull : 0ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_PolygonStipple, 0);
    put_wire_upload(w, pbo, mask, bytes);
    hwgl_send_async_call(ctx, w);
}

static void send_tex_image(uint32_t fid, uint32_t dims, bool has_obj, GLuint obj, GLenum target,
                           GLint level, GLint internalformat, GLsizei width, GLsizei height,
                           GLsizei depth, GLint border, GLenum format, GLenum type,
                           const GLvoid *pixels) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_UNPACK_BUFFER) != 0;
    uint64_t bytes = (!pbo && pixels)
                         ? hwgl_pixel_image_bytes(&ctx->unpack, dims, width, height, depth, format, type)
                         : 0ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, 0);
    if (has_obj) w.write(uint32_t(obj));
    w.write(uint32_t(target));
    w.write(int32_t(level));
    w.write(int32_t(internalformat));
    w.write(int32_t(width));
    if (dims >= 2) w.write(int32_t(height));
    if (dims >= 3) w.write(int32_t(depth));
    w.write(int32_t(border));
    w.write(uint32_t(format));
    w.write(uint32_t(type));
    put_wire_upload(w, pbo, pixels, bytes);
    hwgl_send_async_call(ctx, w);
}

static void send_tex_subimage(uint32_t fid, uint32_t dims, bool has_obj, GLuint obj, bool has_target,
                              GLenum target, GLint level, GLint xo, GLint yo, GLint zo,
                              GLsizei width, GLsizei height, GLsizei depth,
                              GLenum format, GLenum type, const GLvoid *pixels) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_UNPACK_BUFFER) != 0;
    uint64_t bytes = (!pbo && pixels)
                         ? hwgl_pixel_image_bytes(&ctx->unpack, dims, width, height, depth, format, type)
                         : 0ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, 0);
    if (has_obj) w.write(uint32_t(obj));
    if (has_target) w.write(uint32_t(target));
    w.write(int32_t(level));
    w.write(int32_t(xo));
    if (dims >= 2) w.write(int32_t(yo));
    if (dims >= 3) w.write(int32_t(zo));
    w.write(int32_t(width));
    if (dims >= 2) w.write(int32_t(height));
    if (dims >= 3) w.write(int32_t(depth));
    w.write(uint32_t(format));
    w.write(uint32_t(type));
    put_wire_upload(w, pbo, pixels, bytes);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_TexImage1D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_TexImage1D, 1u, false, 0, target, level, internalformat, width, 1, 1, border, format, type, pixels);
}
void hwgl_custom_TexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_TexImage2D, 2u, false, 0, target, level, internalformat, width, height, 1, border, format, type, pixels);
}
void hwgl_custom_TexImage3D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_TexImage3D, 3u, false, 0, target, level, internalformat, width, height, depth, border, format, type, pixels);
}

void hwgl_custom_TextureImage1DEXT(GLuint texture, GLenum target, GLint level, GLint internalFormat, GLsizei width, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_TextureImage1DEXT, 1u, true, texture, target, level, internalFormat, width, 1, 1, border, format, type, pixels);
}
void hwgl_custom_TextureImage2DEXT(GLuint texture, GLenum target, GLint level, GLint internalFormat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_TextureImage2DEXT, 2u, true, texture, target, level, internalFormat, width, height, 1, border, format, type, pixels);
}
void hwgl_custom_TextureImage3DEXT(GLuint texture, GLenum target, GLint level, GLint internalFormat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_TextureImage3DEXT, 3u, true, texture, target, level, internalFormat, width, height, depth, border, format, type, pixels);
}
void hwgl_custom_MultiTexImage1DEXT(GLenum texunit, GLenum target, GLint level, GLint internalformat, GLsizei width, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_MultiTexImage1DEXT, 1u, true, texunit, target, level, internalformat, width, 1, 1, border, format, type, pixels);
}
void hwgl_custom_MultiTexImage2DEXT(GLenum texunit, GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_MultiTexImage2DEXT, 2u, true, texunit, target, level, internalformat, width, height, 1, border, format, type, pixels);
}
void hwgl_custom_MultiTexImage3DEXT(GLenum texunit, GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_image(HWGL_FN_MultiTexImage3DEXT, 3u, true, texunit, target, level, internalformat, width, height, depth, border, format, type, pixels);
}

void hwgl_custom_TexSubImage1D(GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TexSubImage1D, 1u, false, 0, true, target, level, xoffset, 0, 0, width, 1, 1, format, type, pixels);
}
void hwgl_custom_TexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TexSubImage2D, 2u, false, 0, true, target, level, xoffset, yoffset, 0, width, height, 1, format, type, pixels);
}
void hwgl_custom_TexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TexSubImage3D, 3u, false, 0, true, target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, pixels);
}
void hwgl_custom_TextureSubImage1D(GLuint texture, GLint level, GLint xoffset, GLsizei width, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TextureSubImage1D, 1u, true, texture, false, 0, level, xoffset, 0, 0, width, 1, 1, format, type, pixels);
}
void hwgl_custom_TextureSubImage2D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TextureSubImage2D, 2u, true, texture, false, 0, level, xoffset, yoffset, 0, width, height, 1, format, type, pixels);
}
void hwgl_custom_TextureSubImage3D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TextureSubImage3D, 3u, true, texture, false, 0, level, xoffset, yoffset, zoffset, width, height, depth, format, type, pixels);
}
void hwgl_custom_TextureSubImage1DEXT(GLuint texture, GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TextureSubImage1DEXT, 1u, true, texture, true, target, level, xoffset, 0, 0, width, 1, 1, format, type, pixels);
}
void hwgl_custom_TextureSubImage2DEXT(GLuint texture, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TextureSubImage2DEXT, 2u, true, texture, true, target, level, xoffset, yoffset, 0, width, height, 1, format, type, pixels);
}
void hwgl_custom_TextureSubImage3DEXT(GLuint texture, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_TextureSubImage3DEXT, 3u, true, texture, true, target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, pixels);
}
void hwgl_custom_MultiTexSubImage1DEXT(GLenum texunit, GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_MultiTexSubImage1DEXT, 1u, true, texunit, true, target, level, xoffset, 0, 0, width, 1, 1, format, type, pixels);
}
void hwgl_custom_MultiTexSubImage2DEXT(GLenum texunit, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_MultiTexSubImage2DEXT, 2u, true, texunit, true, target, level, xoffset, yoffset, 0, width, height, 1, format, type, pixels);
}
void hwgl_custom_MultiTexSubImage3DEXT(GLenum texunit, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const GLvoid *pixels) {
    send_tex_subimage(HWGL_FN_MultiTexSubImage3DEXT, 3u, true, texunit, true, target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, pixels);
}

static void send_comp_tex_image(uint32_t fid, uint32_t dims, bool has_obj, GLuint obj, GLenum target,
                                GLint level, GLenum intfmt, GLsizei width, GLsizei height, GLsizei depth,
                                GLint border, GLsizei imageSize, const GLvoid *data) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_UNPACK_BUFFER) != 0;
    uint64_t bytes = (!pbo && data && imageSize > 0) ? uint64_t(imageSize) : 0ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, 0);
    if (has_obj) w.write(uint32_t(obj));
    w.write(uint32_t(target));
    w.write(int32_t(level));
    w.write(uint32_t(intfmt));
    w.write(int32_t(width));
    if (dims >= 2) w.write(int32_t(height));
    if (dims >= 3) w.write(int32_t(depth));
    w.write(int32_t(border));
    w.write(int32_t(imageSize));
    put_wire_upload(w, pbo, data, bytes);
    hwgl_send_async_call(ctx, w);
}

static void send_comp_tex_subimage(uint32_t fid, uint32_t dims, bool has_obj, GLuint obj, bool has_target,
                                   GLenum target, GLint level, GLint xo, GLint yo, GLint zo,
                                   GLsizei width, GLsizei height, GLsizei depth,
                                   GLenum format, GLsizei imageSize, const GLvoid *data) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_UNPACK_BUFFER) != 0;
    uint64_t bytes = (!pbo && data && imageSize > 0) ? uint64_t(imageSize) : 0ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, 0);
    if (has_obj) w.write(uint32_t(obj));
    if (has_target) w.write(uint32_t(target));
    w.write(int32_t(level));
    w.write(int32_t(xo));
    if (dims >= 2) w.write(int32_t(yo));
    if (dims >= 3) w.write(int32_t(zo));
    w.write(int32_t(width));
    if (dims >= 2) w.write(int32_t(height));
    if (dims >= 3) w.write(int32_t(depth));
    w.write(uint32_t(format));
    w.write(int32_t(imageSize));
    put_wire_upload(w, pbo, data, bytes);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_CompressedTexImage1D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedTexImage1D, 1u, false, 0, target, level, internalformat, width, 1, 1, border, imageSize, data);
}
void hwgl_custom_CompressedTexImage2D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedTexImage2D, 2u, false, 0, target, level, internalformat, width, height, 1, border, imageSize, data);
}
void hwgl_custom_CompressedTexImage3D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedTexImage3D, 3u, false, 0, target, level, internalformat, width, height, depth, border, imageSize, data);
}
void hwgl_custom_CompressedTextureImage1DEXT(GLuint texture, GLenum target, GLint level, GLenum internalFormat, GLsizei width, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedTextureImage1DEXT, 1u, true, texture, target, level, internalFormat, width, 1, 1, border, imageSize, data);
}
void hwgl_custom_CompressedTextureImage2DEXT(GLuint texture, GLenum target, GLint level, GLenum internalFormat, GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedTextureImage2DEXT, 2u, true, texture, target, level, internalFormat, width, height, 1, border, imageSize, data);
}
void hwgl_custom_CompressedTextureImage3DEXT(GLuint texture, GLenum target, GLint level, GLenum internalFormat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedTextureImage3DEXT, 3u, true, texture, target, level, internalFormat, width, height, depth, border, imageSize, data);
}
void hwgl_custom_CompressedMultiTexImage1DEXT(GLenum texunit, GLenum target, GLint level, GLenum internalFormat, GLsizei width, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedMultiTexImage1DEXT, 1u, true, texunit, target, level, internalFormat, width, 1, 1, border, imageSize, data);
}
void hwgl_custom_CompressedMultiTexImage2DEXT(GLenum texunit, GLenum target, GLint level, GLenum internalFormat, GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedMultiTexImage2DEXT, 2u, true, texunit, target, level, internalFormat, width, height, 1, border, imageSize, data);
}
void hwgl_custom_CompressedMultiTexImage3DEXT(GLenum texunit, GLenum target, GLint level, GLenum internalFormat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_image(HWGL_FN_CompressedMultiTexImage3DEXT, 3u, true, texunit, target, level, internalFormat, width, height, depth, border, imageSize, data);
}

void hwgl_custom_CompressedTexSubImage1D(GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTexSubImage1D, 1u, false, 0, true, target, level, xoffset, 0, 0, width, 1, 1, format, imageSize, data);
}
void hwgl_custom_CompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTexSubImage2D, 2u, false, 0, true, target, level, xoffset, yoffset, 0, width, height, 1, format, imageSize, data);
}
void hwgl_custom_CompressedTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTexSubImage3D, 3u, false, 0, true, target, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize, data);
}
void hwgl_custom_CompressedTextureSubImage1D(GLuint texture, GLint level, GLint xoffset, GLsizei width, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTextureSubImage1D, 1u, true, texture, false, 0, level, xoffset, 0, 0, width, 1, 1, format, imageSize, data);
}
void hwgl_custom_CompressedTextureSubImage2D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTextureSubImage2D, 2u, true, texture, false, 0, level, xoffset, yoffset, 0, width, height, 1, format, imageSize, data);
}
void hwgl_custom_CompressedTextureSubImage3D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTextureSubImage3D, 3u, true, texture, false, 0, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize, data);
}
void hwgl_custom_CompressedTextureSubImage1DEXT(GLuint texture, GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTextureSubImage1DEXT, 1u, true, texture, true, target, level, xoffset, 0, 0, width, 1, 1, format, imageSize, data);
}
void hwgl_custom_CompressedTextureSubImage2DEXT(GLuint texture, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTextureSubImage2DEXT, 2u, true, texture, true, target, level, xoffset, yoffset, 0, width, height, 1, format, imageSize, data);
}
void hwgl_custom_CompressedTextureSubImage3DEXT(GLuint texture, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedTextureSubImage3DEXT, 3u, true, texture, true, target, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize, data);
}
void hwgl_custom_CompressedMultiTexSubImage1DEXT(GLenum texunit, GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedMultiTexSubImage1DEXT, 1u, true, texunit, true, target, level, xoffset, 0, 0, width, 1, 1, format, imageSize, data);
}
void hwgl_custom_CompressedMultiTexSubImage2DEXT(GLenum texunit, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedMultiTexSubImage2DEXT, 2u, true, texunit, true, target, level, xoffset, yoffset, 0, width, height, 1, format, imageSize, data);
}
void hwgl_custom_CompressedMultiTexSubImage3DEXT(GLenum texunit, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const GLvoid *data) {
    send_comp_tex_subimage(HWGL_FN_CompressedMultiTexSubImage3DEXT, 3u, true, texunit, true, target, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize, data);
}

/* ========================================================================== */
/* Readbacks (PBO-aware)                                                      */
/* ========================================================================== */

static void finish_readback_bytes(HwGlContext *ctx, HwGlWriter &w, void *dst, bool has_pbo) {
    if (has_pbo) {
        w.write(uint32_t(HWGL_PTR_OFFSET));
        w.write(uint64_t(uintptr_t(dst)));
        hwgl_send_async_call(ctx, w);
        return;
    }
    if (!dst) {
        w.write(uint32_t(HWGL_PTR_NULL));
        uint64_t rb_ret = 0;
        std::vector<uint8_t> rb;
        hwgl_send_sync_call(ctx, w, rb_ret, rb);
        return;
    }
    w.write(uint32_t(0u));
    reinterpret_cast<hwgl_msg *>(w.data())->flags |= HWGL_FLAG_SYNC;
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t bytes = 0;
    if (rr.read(bytes) && bytes) {
        const uint8_t *p = rr.view(hwgl_align4(bytes));
        if (p) memcpy(dst, p, bytes);
    }
}

void hwgl_custom_ReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid *pixels) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_PACK_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ReadPixels, pbo ? 0 : 1);
    w.write(int32_t(x)); w.write(int32_t(y));
    w.write(int32_t(width)); w.write(int32_t(height));
    w.write(uint32_t(format)); w.write(uint32_t(type));
    finish_readback_bytes(ctx, w, pixels, pbo);
}

void hwgl_custom_ReadnPixelsARB(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLsizei bufSize, GLvoid *data) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_PACK_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ReadnPixelsARB, pbo ? 0 : 1);
    w.write(int32_t(x)); w.write(int32_t(y));
    w.write(int32_t(width)); w.write(int32_t(height));
    w.write(uint32_t(format)); w.write(uint32_t(type));
    w.write(int32_t(bufSize));
    finish_readback_bytes(ctx, w, data, pbo);
}

void hwgl_custom_GetPolygonStipple(GLubyte *mask) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_PACK_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetPolygonStipple, pbo ? 0 : 1);
    finish_readback_bytes(ctx, w, mask, pbo);
}

void hwgl_custom_GetnPolygonStippleARB(GLsizei bufSize, GLubyte *pattern) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_PACK_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetnPolygonStippleARB, pbo ? 0 : 1);
    w.write(int32_t(bufSize));
    finish_readback_bytes(ctx, w, pattern, pbo);
}

static void send_get_tex(uint32_t fid, bool has_obj, GLuint obj, bool has_target, GLenum target,
                         GLint level, GLenum fmt, GLenum typ, bool has_bufsz, GLsizei bufsz,
                         void *pixels) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_PACK_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, pbo ? 0 : 1);
    if (has_obj) w.write(uint32_t(obj));
    if (has_target) w.write(uint32_t(target));
    w.write(int32_t(level));
    w.write(uint32_t(fmt));
    w.write(uint32_t(typ));
    if (has_bufsz) w.write(int32_t(bufsz));
    finish_readback_bytes(ctx, w, pixels, pbo);
}

void hwgl_custom_GetTexImage(GLenum target, GLint level, GLenum format, GLenum type, GLvoid *pixels) {
    send_get_tex(HWGL_FN_GetTexImage, false, 0, true, target, level, format, type, false, 0, pixels);
}
void hwgl_custom_GetnTexImageARB(GLenum target, GLint level, GLenum format, GLenum type, GLsizei bufSize, GLvoid *img) {
    send_get_tex(HWGL_FN_GetnTexImageARB, false, 0, true, target, level, format, type, true, bufSize, img);
}
void hwgl_custom_GetTextureImage(GLuint texture, GLint level, GLenum format, GLenum type, GLsizei bufSize, GLvoid *pixels) {
    send_get_tex(HWGL_FN_GetTextureImage, true, texture, false, 0, level, format, type, true, bufSize, pixels);
}
void hwgl_custom_GetTextureImageEXT(GLuint texture, GLenum target, GLint level, GLenum format, GLenum type, GLvoid *pixels) {
    send_get_tex(HWGL_FN_GetTextureImageEXT, true, texture, true, target, level, format, type, false, 0, pixels);
}
void hwgl_custom_GetMultiTexImageEXT(GLenum texunit, GLenum target, GLint level, GLenum format, GLenum type, GLvoid *pixels) {
    send_get_tex(HWGL_FN_GetMultiTexImageEXT, true, texunit, true, target, level, format, type, false, 0, pixels);
}

void hwgl_custom_GetTextureSubImage(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset,
                                    GLsizei width, GLsizei height, GLsizei depth,
                                    GLenum format, GLenum type, GLsizei bufSize, GLvoid *pixels) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_PACK_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetTextureSubImage, pbo ? 0 : 1);
    w.write(uint32_t(texture)); w.write(int32_t(level));
    w.write(int32_t(xoffset)); w.write(int32_t(yoffset)); w.write(int32_t(zoffset));
    w.write(int32_t(width)); w.write(int32_t(height)); w.write(int32_t(depth));
    w.write(uint32_t(format)); w.write(uint32_t(type)); w.write(int32_t(bufSize));
    finish_readback_bytes(ctx, w, pixels, pbo);
}

static void send_get_comp_tex(uint32_t fid, bool has_obj, GLuint obj, bool has_target, GLenum target,
                              GLint level, bool has_bufsz, GLsizei bufsz, void *img) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_PACK_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, pbo ? 0 : 1);
    if (has_obj) w.write(uint32_t(obj));
    if (has_target) w.write(uint32_t(target));
    w.write(int32_t(level));
    if (has_bufsz) w.write(int32_t(bufsz));
    finish_readback_bytes(ctx, w, img, pbo);
}

void hwgl_custom_GetCompressedTexImage(GLenum target, GLint level, GLvoid *img) {
    send_get_comp_tex(HWGL_FN_GetCompressedTexImage, false, 0, true, target, level, false, 0, img);
}
void hwgl_custom_GetnCompressedTexImageARB(GLenum target, GLint lod, GLsizei bufSize, GLvoid *img) {
    send_get_comp_tex(HWGL_FN_GetnCompressedTexImageARB, false, 0, true, target, lod, true, bufSize, img);
}
void hwgl_custom_GetCompressedTextureImage(GLuint texture, GLint level, GLsizei bufSize, GLvoid *pixels) {
    send_get_comp_tex(HWGL_FN_GetCompressedTextureImage, true, texture, false, 0, level, true, bufSize, pixels);
}
void hwgl_custom_GetCompressedTextureImageEXT(GLuint texture, GLenum target, GLint level, GLvoid *img) {
    send_get_comp_tex(HWGL_FN_GetCompressedTextureImageEXT, true, texture, true, target, level, false, 0, img);
}
void hwgl_custom_GetCompressedMultiTexImageEXT(GLenum texunit, GLenum target, GLint level, GLvoid *img) {
    send_get_comp_tex(HWGL_FN_GetCompressedMultiTexImageEXT, true, texunit, true, target, level, false, 0, img);
}
void hwgl_custom_GetCompressedTextureSubImage(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset,
                                              GLsizei width, GLsizei height, GLsizei depth,
                                              GLsizei bufSize, GLvoid *pixels) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool pbo = ctx->bound_buf(GL_PIXEL_PACK_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetCompressedTextureSubImage, pbo ? 0 : 1);
    w.write(uint32_t(texture)); w.write(int32_t(level));
    w.write(int32_t(xoffset)); w.write(int32_t(yoffset)); w.write(int32_t(zoffset));
    w.write(int32_t(width)); w.write(int32_t(height)); w.write(int32_t(depth));
    w.write(int32_t(bufSize));
    finish_readback_bytes(ctx, w, pixels, pbo);
}

/* ========================================================================== */
/* ClearTex / ClearBuffer                                                     */
/* ========================================================================== */

void hwgl_custom_ClearTexImage(GLuint texture, GLint level, GLenum format, GLenum type, const GLvoid *data) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ClearTexImage, 0);
    w.write(uint32_t(texture)); w.write(int32_t(level));
    w.write(uint32_t(format)); w.write(uint32_t(type));
    put_wire_upload(w, false, data, data ? hwgl_pixel_bytes(format, type) : 0ull);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_ClearTexSubImage(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset,
                                  GLsizei width, GLsizei height, GLsizei depth,
                                  GLenum format, GLenum type, const GLvoid *data) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ClearTexSubImage, 0);
    w.write(uint32_t(texture)); w.write(int32_t(level));
    w.write(int32_t(xoffset)); w.write(int32_t(yoffset)); w.write(int32_t(zoffset));
    w.write(int32_t(width)); w.write(int32_t(height)); w.write(int32_t(depth));
    w.write(uint32_t(format)); w.write(uint32_t(type));
    put_wire_upload(w, false, data, data ? hwgl_pixel_bytes(format, type) : 0ull);
    hwgl_send_async_call(ctx, w);
}

static void send_clear_buffer(uint32_t fid, bool is_sub, uint32_t obj, GLenum intfmt,
                              GLintptr off, GLsizeiptr sz, GLenum fmt, GLenum typ, const void *data) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, 0);
    w.write(uint32_t(obj));
    w.write(uint32_t(intfmt));
    if (is_sub) { w.write(int64_t(off)); w.write(int64_t(sz)); }
    w.write(uint32_t(fmt)); w.write(uint32_t(typ));
    put_wire_upload(w, false, data, data ? hwgl_pixel_bytes(fmt, typ) : 0ull);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_ClearBufferData(GLenum target, GLenum internalformat, GLenum format, GLenum type, const GLvoid *data) {
    send_clear_buffer(HWGL_FN_ClearBufferData, false, target, internalformat, 0, 0, format, type, data);
}
void hwgl_custom_ClearNamedBufferData(GLuint buffer, GLenum internalformat, GLenum format, GLenum type, const GLvoid *data) {
    send_clear_buffer(HWGL_FN_ClearNamedBufferData, false, buffer, internalformat, 0, 0, format, type, data);
}
void hwgl_custom_ClearNamedBufferDataEXT(GLuint buffer, GLenum internalformat, GLenum format, GLenum type, const GLvoid *data) {
    send_clear_buffer(HWGL_FN_ClearNamedBufferDataEXT, false, buffer, internalformat, 0, 0, format, type, data);
}
void hwgl_custom_ClearBufferSubData(GLenum target, GLenum internalformat, GLintptr offset, GLsizeiptr size, GLenum format, GLenum type, const GLvoid *data) {
    send_clear_buffer(HWGL_FN_ClearBufferSubData, true, target, internalformat, offset, size, format, type, data);
}
void hwgl_custom_ClearNamedBufferSubData(GLuint buffer, GLenum internalformat, GLintptr offset, GLsizeiptr size, GLenum format, GLenum type, const GLvoid *data) {
    send_clear_buffer(HWGL_FN_ClearNamedBufferSubData, true, buffer, internalformat, offset, size, format, type, data);
}
void hwgl_custom_ClearNamedBufferSubDataEXT(GLuint buffer, GLenum internalformat, GLintptr offset, GLsizeiptr size, GLenum format, GLenum type, const GLvoid *data) {
    send_clear_buffer(HWGL_FN_ClearNamedBufferSubDataEXT, true, buffer, internalformat, offset, size, format, type, data);
}

/* ========================================================================== */
/* Buffers & Mapped Buffers                                                   */
/* ========================================================================== */

void hwgl_custom_BindBuffer(GLenum target, GLuint buffer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    hwgl_state_bind_buffer(ctx, target, buffer);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_BindBuffer, 0);
    w.write(uint32_t(target));
    w.write(uint32_t(buffer));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_BindBufferBase(GLenum target, GLuint index, GLuint buffer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    hwgl_state_bind_buffer(ctx, target, buffer);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_BindBufferBase, 0);
    w.write(uint32_t(target));
    w.write(uint32_t(index));
    w.write(uint32_t(buffer));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_BindBufferRange(GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    hwgl_state_bind_buffer(ctx, target, buffer);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_BindBufferRange, 0);
    w.write(uint32_t(target)); w.write(uint32_t(index)); w.write(uint32_t(buffer));
    w.write(int64_t(offset)); w.write(int64_t(size));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_BindBuffersBase(GLenum target, GLuint first, GLsizei count, const GLuint *buffers) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_BindBuffersBase, 0);
    w.write(uint32_t(target)); w.write(uint32_t(first)); w.write(int32_t(count));
    if (!buffers) {
        w.write(uint32_t(HWGL_PTR_NULL));
    } else {
        uint32_t bl = count > 0 ? uint32_t(count) * 4u : 0u;
        w.write(bl);
        if (bl) w.put(buffers, bl);
    }
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_BindBuffersRange(GLenum target, GLuint first, GLsizei count, const GLuint *buffers,
                                  const GLintptr *offsets, const GLsizeiptr *sizes) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_BindBuffersRange, 0);
    w.write(uint32_t(target)); w.write(uint32_t(first)); w.write(int32_t(count));
    if (!buffers || count <= 0) {
        w.write(uint32_t(HWGL_PTR_NULL));
    } else {
        w.write(uint32_t(1u));
        for (GLsizei i = 0; i < count; i++) w.write(uint32_t(buffers[i]));
        for (GLsizei i = 0; i < count; i++) w.write(offsets ? int64_t(offsets[i]) : 0ll);
        for (GLsizei i = 0; i < count; i++) w.write(sizes ? int64_t(sizes[i]) : 0ll);
    }
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_DeleteBuffers(GLsizei n, const GLuint *buffer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    hwgl_state_delete_buffers(ctx, n, buffer);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DeleteBuffers, 0);
    w.write(int32_t(n));
    if (!buffer) w.write(uint32_t(HWGL_PTR_NULL));
    else {
        uint32_t bl = n > 0 ? uint32_t(n) * 4u : 0u;
        w.write(bl);
        if (bl) w.put(buffer, bl);
    }
    hwgl_send_async_call(ctx, w);
}

GLvoid *hwgl_custom_MapBuffer(GLenum target, GLenum access) {
    return hwgl_state_map_buffer(hwgl_current_ctx(), target, 0u, access, false, 0, 0);
}
GLvoid *hwgl_custom_MapNamedBuffer(GLuint buffer, GLenum access) {
    return hwgl_state_map_buffer(hwgl_current_ctx(), 0u, buffer, access, false, 0, 0);
}
GLvoid *hwgl_custom_MapNamedBufferEXT(GLuint buffer, GLenum access) {
    return hwgl_state_map_buffer(hwgl_current_ctx(), 0u, buffer, access, false, 0, 0);
}
GLvoid *hwgl_custom_MapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    return hwgl_state_map_buffer(hwgl_current_ctx(), target, 0u, access, true, offset, length);
}
GLvoid *hwgl_custom_MapNamedBufferRange(GLuint buffer, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    return hwgl_state_map_buffer(hwgl_current_ctx(), 0u, buffer, access, true, offset, length);
}
GLvoid *hwgl_custom_MapNamedBufferRangeEXT(GLuint buffer, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    return hwgl_state_map_buffer(hwgl_current_ctx(), 0u, buffer, access, true, offset, length);
}
GLboolean hwgl_custom_UnmapBuffer(GLenum target) {
    return hwgl_state_unmap_buffer(hwgl_current_ctx(), target, 0u);
}
GLboolean hwgl_custom_UnmapNamedBufferEXT(GLuint buffer) {
    return hwgl_state_unmap_buffer(hwgl_current_ctx(), 0u, buffer);
}
void hwgl_custom_FlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
    hwgl_state_flush_mapped(hwgl_current_ctx(), target, 0u, offset, length);
}
void hwgl_custom_FlushMappedNamedBufferRange(GLuint buffer, GLintptr offset, GLsizeiptr length) {
    hwgl_state_flush_mapped(hwgl_current_ctx(), 0u, buffer, offset, length);
}
void hwgl_custom_FlushMappedNamedBufferRangeEXT(GLuint buffer, GLintptr offset, GLsizeiptr length) {
    hwgl_state_flush_mapped(hwgl_current_ctx(), 0u, buffer, offset, length);
}

static void get_buf_subdata_impl(uint32_t fid, uint32_t obj, GLintptr offset, GLsizeiptr size, GLvoid *data) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, 1);
    w.write(uint32_t(obj)); w.write(int64_t(offset)); w.write(int64_t(size));
    w.write(uint32_t(data != nullptr ? 1u : 0u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t bytes = 0;
    if (rr.read(bytes) && bytes && data) {
        const uint8_t *p = rr.view(hwgl_align4(bytes));
        if (p) memcpy(data, p, bytes);
    }
}

void hwgl_custom_GetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, GLvoid *data) {
    get_buf_subdata_impl(HWGL_FN_GetBufferSubData, target, offset, size, data);
}
void hwgl_custom_GetNamedBufferSubData(GLuint buffer, GLintptr offset, GLsizeiptr size, GLvoid *data) {
    get_buf_subdata_impl(HWGL_FN_GetNamedBufferSubData, buffer, offset, size, data);
}
void hwgl_custom_GetNamedBufferSubDataEXT(GLuint buffer, GLintptr offset, GLsizeiptr size, GLvoid *data) {
    get_buf_subdata_impl(HWGL_FN_GetNamedBufferSubDataEXT, buffer, offset, size, data);
}

void hwgl_custom_GetBufferPointerv(GLenum target, GLenum pname, GLvoid **params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !params) return;
    (void)pname;
    GLuint id = ctx->bound_buf(target);
    auto it = ctx->mapped_buffers.find(id);
    *params = (it != ctx->mapped_buffers.end() && !it->second.shadow.empty())
                  ? it->second.shadow.data() : nullptr;
}
void hwgl_custom_GetNamedBufferPointerv(GLuint buffer, GLenum pname, GLvoid **params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !params) return;
    (void)pname;
    auto it = ctx->mapped_buffers.find(buffer);
    *params = (it != ctx->mapped_buffers.end() && !it->second.shadow.empty())
                  ? it->second.shadow.data() : nullptr;
}
void hwgl_custom_GetNamedBufferPointervEXT(GLuint buffer, GLenum pname, GLvoid **params) {
    hwgl_custom_GetNamedBufferPointerv(buffer, pname, params);
}

/* ========================================================================== */
/* VAOs / Client Arrays / Pointer Getters                                     */
/* ========================================================================== */

void hwgl_custom_GenVertexArrays(GLsizei n, GLuint *arrays) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GenVertexArrays, 1);
    w.write(int32_t(n)); w.write(uint32_t(arrays != nullptr ? 1u : 0u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt && arrays) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLuint)));
        if (p) memcpy(arrays, p, cnt * sizeof(GLuint));
    }
}

void hwgl_custom_CreateVertexArrays(GLsizei n, GLuint *arrays) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_CreateVertexArrays, 1);
    w.write(int32_t(n)); w.write(uint32_t(arrays != nullptr ? 1u : 0u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt && arrays) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLuint)));
        if (p) memcpy(arrays, p, cnt * sizeof(GLuint));
    }
}

void hwgl_custom_DeleteVertexArrays(GLsizei n, const GLuint *arrays) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    if (n > 0 && arrays) {
        for (GLsizei i = 0; i < n; i++) {
            if (arrays[i]) {
                ctx->vaos.erase(arrays[i]);
                if (ctx->cur_vao == arrays[i]) ctx->cur_vao = 0;
            }
        }
    }
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DeleteVertexArrays, 0);
    w.write(int32_t(n));
    if (!arrays) w.write(uint32_t(HWGL_PTR_NULL));
    else {
        uint32_t bl = n > 0 ? uint32_t(n) * 4u : 0u;
        w.write(bl);
        if (bl) w.put(arrays, bl);
    }
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_BindVertexArray(GLuint array) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    ctx->cur_vao = array;
    ctx->vao(); /* ensures entry in map */
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_BindVertexArray, 0);
    w.write(uint32_t(array));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_ClientActiveTexture(GLenum texture) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    ctx->client_active_tex = texture;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ClientActiveTexture, 0);
    w.write(uint32_t(texture));
    hwgl_send_async_call(ctx, w);
}

static void toggle_client_state(GLenum array, bool on) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlVaoState &v = ctx->vao();
    switch (array) {
        case GL_VERTEX_ARRAY:          v.vertex.enabled = on; break;
        case GL_NORMAL_ARRAY:          v.normal.enabled = on; break;
        case GL_COLOR_ARRAY:           v.color.enabled = on; break;
        case GL_SECONDARY_COLOR_ARRAY: v.secondary_color.enabled = on; break;
        case GL_INDEX_ARRAY:           v.index.enabled = on; break;
        case GL_FOG_COORD_ARRAY:       v.fog_coord.enabled = on; break;
        case GL_EDGE_FLAG_ARRAY:       v.edge_flag.enabled = on; break;
        case GL_TEXTURE_COORD_ARRAY: {
            uint32_t u = ctx->client_active_tex >= GL_TEXTURE0 ? (ctx->client_active_tex - GL_TEXTURE0) : 0u;
            if (u < 8u) v.tex_coord[u].enabled = on;
            break;
        }
        default: break;
    }
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, on ? HWGL_FN_EnableClientState : HWGL_FN_DisableClientState, 0);
    w.write(uint32_t(array));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_EnableClientState(GLenum array) { toggle_client_state(array, true); }
void hwgl_custom_DisableClientState(GLenum array) { toggle_client_state(array, false); }

void hwgl_custom_EnableVertexAttribArray(GLuint index) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    if (index < 32u) ctx->vao().generic[index].enabled = true;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_EnableVertexAttribArray, 0);
    w.write(uint32_t(index));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_DisableVertexAttribArray(GLuint index) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    if (index < 32u) ctx->vao().generic[index].enabled = false;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DisableVertexAttribArray, 0);
    w.write(uint32_t(index));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_EnableVertexArrayAttrib(GLuint vaobj, GLuint index) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    if (index < 32u) ctx->vaos[vaobj].generic[index].enabled = true;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_EnableVertexArrayAttrib, 0);
    w.write(uint32_t(vaobj)); w.write(uint32_t(index));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_DisableVertexArrayAttrib(GLuint vaobj, GLuint index) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    if (index < 32u) ctx->vaos[vaobj].generic[index].enabled = false;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DisableVertexArrayAttrib, 0);
    w.write(uint32_t(vaobj)); w.write(uint32_t(index));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_VertexAttribDivisor(GLuint index, GLuint divisor) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    if (index < 32u) ctx->vao().generic[index].divisor = divisor;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_VertexAttribDivisor, 0);
    w.write(uint32_t(index)); w.write(uint32_t(divisor));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_VertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_VertexPointer, 0);
    w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().vertex, vbo, size, type, GL_FALSE, stride, pointer);
}

void hwgl_custom_NormalPointer(GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_NormalPointer, 0);
    w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().normal, vbo, 3, type, GL_TRUE, stride, pointer);
}

void hwgl_custom_ColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ColorPointer, 0);
    w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().color, vbo, size, type, GL_TRUE, stride, pointer);
}

void hwgl_custom_SecondaryColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_SecondaryColorPointer, 0);
    w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().secondary_color, vbo, size, type, GL_TRUE, stride, pointer);
}

void hwgl_custom_IndexPointer(GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_IndexPointer, 0);
    w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().index, vbo, 1, type, GL_FALSE, stride, pointer);
}

void hwgl_custom_FogCoordPointer(GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_FogCoordPointer, 0);
    w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().fog_coord, vbo, 1, type, GL_FALSE, stride, pointer);
}

void hwgl_custom_EdgeFlagPointer(GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_EdgeFlagPointer, 0);
    w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().edge_flag, vbo, 1, GL_UNSIGNED_BYTE, GL_FALSE, stride, pointer);
}

void hwgl_custom_TexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    uint32_t u = ctx->client_active_tex >= GL_TEXTURE0 ? (ctx->client_active_tex - GL_TEXTURE0) : 0u;
    if (u >= 8u) u = 0u;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_TexCoordPointer, 0);
    w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().tex_coord[u], vbo, size, type, GL_FALSE, stride, pointer);
}

void hwgl_custom_MultiTexCoordPointerEXT(GLenum texunit, GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    uint32_t u = texunit >= GL_TEXTURE0 ? (texunit - GL_TEXTURE0) : 0u;
    if (u >= 8u) u = 0u;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_MultiTexCoordPointerEXT, 0);
    w.write(uint32_t(texunit)); w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, ctx->vao().tex_coord[u], vbo, size, type, GL_FALSE, stride, pointer);
}

void hwgl_custom_PointSizePointerOES(GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_PointSizePointerOES, 0);
    w.write(uint32_t(type)); w.write(int32_t(stride));
    HwGlClientAttrState dummy{};
    sync_or_queue_pointer(w, dummy, vbo, 1, type, GL_FALSE, stride, pointer);
}

void hwgl_custom_VertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                                     GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlClientAttrState dummy{};
    HwGlClientAttrState &slot = (index < 32u) ? ctx->vao().generic[index] : dummy;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_VertexAttribPointer, 0);
    w.write(uint32_t(index)); w.write(int32_t(size)); w.write(uint32_t(type));
    w.write(uint32_t(normalized)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, slot, vbo, size, type, normalized, stride, pointer, HWGL_ATTR_GENERIC_FLOAT);
}

void hwgl_custom_VertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlClientAttrState dummy{};
    HwGlClientAttrState &slot = (index < 32u) ? ctx->vao().generic[index] : dummy;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_VertexAttribIPointer, 0);
    w.write(uint32_t(index)); w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, slot, vbo, size, type, GL_FALSE, stride, pointer, HWGL_ATTR_GENERIC_INT);
}

void hwgl_custom_VertexAttribLPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlClientAttrState dummy{};
    HwGlClientAttrState &slot = (index < 32u) ? ctx->vao().generic[index] : dummy;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_VertexAttribLPointer, 0);
    w.write(uint32_t(index)); w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride));
    sync_or_queue_pointer(w, slot, vbo, size, type, GL_FALSE, stride, pointer, HWGL_ATTR_GENERIC_DOUBLE);
}

void hwgl_custom_VertexPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_VertexPointerEXT, 0);
    w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride)); w.write(int32_t(count));
    sync_or_queue_pointer(w, ctx->vao().vertex, vbo, size, type, GL_FALSE, stride, pointer);
}
void hwgl_custom_NormalPointerEXT(GLenum type, GLsizei stride, GLsizei count, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_NormalPointerEXT, 0);
    w.write(uint32_t(type)); w.write(int32_t(stride)); w.write(int32_t(count));
    sync_or_queue_pointer(w, ctx->vao().normal, vbo, 3, type, GL_TRUE, stride, pointer);
}
void hwgl_custom_ColorPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ColorPointerEXT, 0);
    w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride)); w.write(int32_t(count));
    sync_or_queue_pointer(w, ctx->vao().color, vbo, size, type, GL_TRUE, stride, pointer);
}
void hwgl_custom_TexCoordPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    uint32_t u = ctx->client_active_tex >= GL_TEXTURE0 ? (ctx->client_active_tex - GL_TEXTURE0) : 0u;
    if (u >= 8u) u = 0u;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_TexCoordPointerEXT, 0);
    w.write(int32_t(size)); w.write(uint32_t(type)); w.write(int32_t(stride)); w.write(int32_t(count));
    sync_or_queue_pointer(w, ctx->vao().tex_coord[u], vbo, size, type, GL_FALSE, stride, pointer);
}
void hwgl_custom_EdgeFlagPointerEXT(GLsizei stride, GLsizei count, const GLboolean *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_EdgeFlagPointerEXT, 0);
    w.write(int32_t(stride)); w.write(int32_t(count));
    sync_or_queue_pointer(w, ctx->vao().edge_flag, vbo, 1, GL_UNSIGNED_BYTE, GL_FALSE, stride, pointer);
}
void hwgl_custom_IndexPointerEXT(GLenum type, GLsizei stride, GLsizei count, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_IndexPointerEXT, 0);
    w.write(uint32_t(type)); w.write(int32_t(stride)); w.write(int32_t(count));
    sync_or_queue_pointer(w, ctx->vao().index, vbo, 1, type, GL_FALSE, stride, pointer);
}
void hwgl_custom_VertexAttribPointerNV(GLuint index, GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    hwgl_custom_VertexAttribPointer(index, size, type, GL_FALSE, stride, pointer);
}

void hwgl_custom_InterleavedArrays(GLenum format, GLsizei stride, const GLvoid *pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    GLuint vbo = ctx->bound_buf(GL_ARRAY_BUFFER);
    if (vbo != 0 || !pointer) {
        HwGlWriter w;
        hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_InterleavedArrays, 0);
        w.write(uint32_t(format)); w.write(int32_t(stride));
        if (vbo != 0) { w.write(uint32_t(HWGL_PTR_OFFSET)); w.write(uint64_t(uintptr_t(pointer))); }
        else w.write(uint32_t(HWGL_PTR_NULL));
        hwgl_send_async_call(ctx, w);
        return;
    }
    /* Decode standard interleaved formats locally onto client pointers so draws upload cleanly. */
    int tc = 0, csize = 0, vsize = 2;
    GLenum ctype = GL_FLOAT;
    bool has_n = false;
    switch (format) {
        case GL_V2F: vsize = 2; break;
        case GL_V3F: vsize = 3; break;
        case GL_C4UB_V2F: csize = 4; ctype = GL_UNSIGNED_BYTE; vsize = 2; break;
        case GL_C4UB_V3F: csize = 4; ctype = GL_UNSIGNED_BYTE; vsize = 3; break;
        case GL_C3F_V3F:  csize = 3; ctype = GL_FLOAT; vsize = 3; break;
        case GL_N3F_V3F:  has_n = true; vsize = 3; break;
        case GL_C4F_N3F_V3F: csize = 4; ctype = GL_FLOAT; has_n = true; vsize = 3; break;
        case GL_T2F_V3F: tc = 2; vsize = 3; break;
        case GL_T4F_V4F: tc = 4; vsize = 4; break;
        case GL_T2F_C4UB_V3F: tc = 2; csize = 4; ctype = GL_UNSIGNED_BYTE; vsize = 3; break;
        case GL_T2F_C3F_V3F: tc = 2; csize = 3; ctype = GL_FLOAT; vsize = 3; break;
        case GL_T2F_N3F_V3F: tc = 2; has_n = true; vsize = 3; break;
        case GL_T2F_C4F_N3F_V3F: tc = 2; csize = 4; ctype = GL_FLOAT; has_n = true; vsize = 3; break;
        case GL_T4F_C4F_N3F_V4F: tc = 4; csize = 4; ctype = GL_FLOAT; has_n = true; vsize = 4; break;
        default: return;
    }
    size_t cbytes = csize ? (ctype == GL_UNSIGNED_BYTE ? 4u : size_t(csize) * 4u) : 0u;
    size_t tbytes = size_t(tc) * 4u;
    size_t nbytes = has_n ? 12u : 0u;
    size_t vbytes = size_t(vsize) * 4u;
    GLsizei eff_stride = stride > 0 ? stride : GLsizei(tbytes + cbytes + nbytes + vbytes);
    const uint8_t *base = reinterpret_cast<const uint8_t *>(pointer);
    size_t off = 0;
    if (tc) {
        hwgl_custom_EnableClientState(GL_TEXTURE_COORD_ARRAY);
        hwgl_custom_TexCoordPointer(tc, GL_FLOAT, eff_stride, base + off);
        off += tbytes;
    } else {
        hwgl_custom_DisableClientState(GL_TEXTURE_COORD_ARRAY);
    }
    if (csize) {
        hwgl_custom_EnableClientState(GL_COLOR_ARRAY);
        hwgl_custom_ColorPointer(csize, ctype, eff_stride, base + off);
        off += cbytes;
    } else {
        hwgl_custom_DisableClientState(GL_COLOR_ARRAY);
    }
    if (has_n) {
        hwgl_custom_EnableClientState(GL_NORMAL_ARRAY);
        hwgl_custom_NormalPointer(GL_FLOAT, eff_stride, base + off);
        off += nbytes;
    } else {
        hwgl_custom_DisableClientState(GL_NORMAL_ARRAY);
    }
    hwgl_custom_EnableClientState(GL_VERTEX_ARRAY);
    hwgl_custom_VertexPointer(vsize, GL_FLOAT, eff_stride, base + off);
}

void hwgl_custom_GetVertexAttribPointerv(GLuint index, GLenum pname, GLvoid **pointer) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !pointer) return;
    (void)pname;
    *pointer = (index < 32u) ? const_cast<void *>(ctx->vao().generic[index].pointer) : nullptr;
}

void hwgl_custom_GetPointerv(GLenum pname, GLvoid **params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !params) return;
    HwGlVaoState &v = ctx->vao();
    switch (pname) {
        case GL_VERTEX_ARRAY_POINTER:          *params = const_cast<void *>(v.vertex.pointer); break;
        case GL_NORMAL_ARRAY_POINTER:          *params = const_cast<void *>(v.normal.pointer); break;
        case GL_COLOR_ARRAY_POINTER:           *params = const_cast<void *>(v.color.pointer); break;
        case GL_SECONDARY_COLOR_ARRAY_POINTER: *params = const_cast<void *>(v.secondary_color.pointer); break;
        case GL_INDEX_ARRAY_POINTER:           *params = const_cast<void *>(v.index.pointer); break;
        case GL_FOG_COORD_ARRAY_POINTER:       *params = const_cast<void *>(v.fog_coord.pointer); break;
        case GL_EDGE_FLAG_ARRAY_POINTER:       *params = const_cast<void *>(v.edge_flag.pointer); break;
        case GL_TEXTURE_COORD_ARRAY_POINTER: {
            uint32_t u = ctx->client_active_tex >= GL_TEXTURE0 ? (ctx->client_active_tex - GL_TEXTURE0) : 0u;
            *params = (u < 8u) ? const_cast<void *>(v.tex_coord[u].pointer) : nullptr;
            break;
        }
        default: *params = nullptr; break;
    }
}
void hwgl_custom_GetPointerIndexedvEXT(GLenum target, GLuint index, GLvoid **params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !params) return;
    if (target == GL_TEXTURE_COORD_ARRAY_POINTER && index < 8u)
        *params = const_cast<void *>(ctx->vao().tex_coord[index].pointer);
    else
        *params = nullptr;
}
void hwgl_custom_GetVertexArrayPointervEXT(GLuint vaobj, GLenum pname, GLvoid **param) {
    (void)vaobj;
    hwgl_custom_GetPointerv(pname, param);
}
void hwgl_custom_GetVertexArrayPointeri_vEXT(GLuint vaobj, GLuint index, GLenum pname, GLvoid **param) {
    (void)vaobj;
    hwgl_custom_GetPointerIndexedvEXT(pname, index, param);
}

/* ========================================================================== */
/* Draw Calls & CallLists                                                     */
/* ========================================================================== */

void hwgl_custom_DrawArrays(GLenum mode, GLint first, GLsizei count) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawArrays, 0);
    w.write(uint32_t(mode));
    size_t first_off = w.size();
    w.write(int32_t(first));
    w.write(int32_t(count));
    forward_draw_with_client_check(ctx, w, false, first, count, GL_NONE, nullptr, 0, 1, first_off, 0);
}

void hwgl_custom_DrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei primcount) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawArraysInstanced, 0);
    w.write(uint32_t(mode));
    size_t first_off = w.size();
    w.write(int32_t(first));
    w.write(int32_t(count));
    w.write(int32_t(primcount));
    forward_draw_with_client_check(ctx, w, false, first, count, GL_NONE, nullptr, 0, primcount, first_off, 0);
}

void hwgl_custom_DrawArraysInstancedBaseInstance(GLenum mode, GLint first, GLsizei count,
                                                 GLsizei instance_count, GLuint baseinstance) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawArraysInstancedBaseInstance, 0);
    w.write(uint32_t(mode));
    size_t first_off = w.size();
    w.write(int32_t(first));
    w.write(int32_t(count));
    w.write(int32_t(instance_count));
    w.write(uint32_t(baseinstance));
    forward_draw_with_client_check(ctx, w, false, first, count, GL_NONE, nullptr, 0, instance_count, first_off, 0);
}

void hwgl_custom_DrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawElements, 0);
    w.write(uint32_t(mode)); w.write(int32_t(count)); w.write(uint32_t(type));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, 0, 1, 0, idx_off);
}

void hwgl_custom_DrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices, GLint basevertex) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawElementsBaseVertex, 0);
    w.write(uint32_t(mode)); w.write(int32_t(count)); w.write(uint32_t(type)); w.write(int32_t(basevertex));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, basevertex, 1, 0, idx_off);
}

void hwgl_custom_DrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices, GLsizei instance_count) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawElementsInstanced, 0);
    w.write(uint32_t(mode)); w.write(int32_t(count)); w.write(uint32_t(type)); w.write(int32_t(instance_count));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, 0, instance_count, 0, idx_off);
}

void hwgl_custom_DrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid *indices) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawRangeElements, 0);
    w.write(uint32_t(mode)); w.write(uint32_t(start)); w.write(uint32_t(end));
    w.write(int32_t(count)); w.write(uint32_t(type));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, 0, 1, 0, idx_off);
}

void hwgl_custom_DrawRangeElementsBaseVertex(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid *indices, GLint basevertex) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawRangeElementsBaseVertex, 0);
    w.write(uint32_t(mode)); w.write(uint32_t(start)); w.write(uint32_t(end));
    w.write(int32_t(count)); w.write(uint32_t(type)); w.write(int32_t(basevertex));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, basevertex, 1, 0, idx_off);
}

void hwgl_custom_DrawElementsInstancedBaseInstance(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices, GLsizei primcount, GLuint baseinstance) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawElementsInstancedBaseInstance, 0);
    w.write(uint32_t(mode)); w.write(int32_t(count)); w.write(uint32_t(type));
    w.write(int32_t(primcount)); w.write(uint32_t(baseinstance));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, 0, primcount, 0, idx_off);
}

void hwgl_custom_DrawElementsInstancedBaseVertex(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices, GLsizei primcount, GLint basevertex) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawElementsInstancedBaseVertex, 0);
    w.write(uint32_t(mode)); w.write(int32_t(count)); w.write(uint32_t(type));
    w.write(int32_t(primcount)); w.write(int32_t(basevertex));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, basevertex, primcount, 0, idx_off);
}

void hwgl_custom_DrawElementsInstancedBaseVertexBaseInstance(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices, GLsizei instance_count, GLint basevertex, GLuint baseinstance) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawElementsInstancedBaseVertexBaseInstance, 0);
    w.write(uint32_t(mode)); w.write(int32_t(count)); w.write(uint32_t(type));
    w.write(int32_t(instance_count)); w.write(int32_t(basevertex)); w.write(uint32_t(baseinstance));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, basevertex, instance_count, 0, idx_off);
}

void hwgl_custom_DrawElementsInstancedBaseVertexBaseInstanceDrawID(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices, GLsizei instance_count, GLint basevertex, GLuint baseinstance, GLuint drawid) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawElementsInstancedBaseVertexBaseInstanceDrawID, 0);
    w.write(uint32_t(mode)); w.write(int32_t(count)); w.write(uint32_t(type));
    w.write(int32_t(instance_count)); w.write(int32_t(basevertex));
    w.write(uint32_t(baseinstance)); w.write(uint32_t(drawid));
    size_t idx_off = w.size();
    w.write(indices ? uint32_t(HWGL_PTR_OFFSET) : uint32_t(HWGL_PTR_NULL));
    if (indices) w.write(uint64_t(uintptr_t(indices))); else w.alloc_zeros(8);
    GLint dummy_first = 0;
    forward_draw_with_client_check(ctx, w, true, dummy_first, count, type, indices, basevertex, instance_count, 0, idx_off);
}

void hwgl_custom_MultiDrawArrays(GLenum mode, const GLint *first, const GLsizei *count, GLsizei primcount) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || primcount <= 0 || !first || !count) return;
    if (hwgl_has_client_arrays(ctx)) {
        for (GLsizei i = 0; i < primcount; i++) hwgl_custom_DrawArrays(mode, first[i], count[i]);
        return;
    }
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_MultiDrawArrays, 0);
    w.write(uint32_t(mode)); w.write(int32_t(primcount));
    w.put(first, size_t(primcount) * sizeof(GLint));
    w.put(count, size_t(primcount) * sizeof(GLsizei));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_MultiDrawElements(GLenum mode, const GLsizei *count, GLenum type,
                                   const GLvoid *const *indices, GLsizei primcount) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || primcount <= 0 || !count || !indices) return;
    if (hwgl_has_client_arrays(ctx) || ctx->vao().ebo == 0) {
        for (GLsizei i = 0; i < primcount; i++) hwgl_custom_DrawElements(mode, count[i], type, indices[i]);
        return;
    }
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_MultiDrawElements, 0);
    w.write(uint32_t(mode)); w.write(uint32_t(type)); w.write(int32_t(primcount));
    w.put(count, size_t(primcount) * sizeof(GLsizei));
    for (GLsizei i = 0; i < primcount; i++) w.write(uint64_t(uintptr_t(indices[i])));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_MultiDrawElementsBaseVertex(GLenum mode, const GLsizei *count, GLenum type,
                                             const GLvoid *const *indices, GLsizei primcount,
                                             const GLint *basevertex) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || primcount <= 0 || !count || !indices) return;
    if (hwgl_has_client_arrays(ctx) || ctx->vao().ebo == 0) {
        for (GLsizei i = 0; i < primcount; i++)
            hwgl_custom_DrawElementsBaseVertex(mode, count[i], type, indices[i], basevertex ? basevertex[i] : 0);
        return;
    }
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_MultiDrawElementsBaseVertex, 0);
    w.write(uint32_t(mode)); w.write(uint32_t(type)); w.write(int32_t(primcount));
    w.put(count, size_t(primcount) * sizeof(GLsizei));
    for (GLsizei i = 0; i < primcount; i++) w.write(uint64_t(uintptr_t(indices[i])));
    if (basevertex) w.put(basevertex, size_t(primcount) * sizeof(GLint));
    else w.alloc_zeros(size_t(primcount) * sizeof(GLint));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_DrawArraysIndirect(GLenum mode, const GLvoid *indirect) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool ibo = ctx->bound_buf(GL_DRAW_INDIRECT_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawArraysIndirect, 0);
    w.write(uint32_t(mode));
    put_wire_upload(w, ibo, indirect, (!ibo && indirect) ? 16ull : 0ull);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_DrawElementsIndirect(GLenum mode, GLenum type, const GLvoid *indirect) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool ibo = ctx->bound_buf(GL_DRAW_INDIRECT_BUFFER) != 0;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_DrawElementsIndirect, 0);
    w.write(uint32_t(mode)); w.write(uint32_t(type));
    put_wire_upload(w, ibo, indirect, (!ibo && indirect) ? 20ull : 0ull);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_MultiDrawArraysIndirect(GLenum mode, const GLvoid *indirect, GLsizei primcount, GLsizei stride) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool ibo = ctx->bound_buf(GL_DRAW_INDIRECT_BUFFER) != 0;
    uint64_t es = stride > 0 ? uint64_t(stride) : 16ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_MultiDrawArraysIndirect, 0);
    w.write(uint32_t(mode)); w.write(int32_t(primcount)); w.write(int32_t(stride));
    put_wire_upload(w, ibo, indirect, (!ibo && indirect && primcount > 0) ? uint64_t(primcount) * es : 0ull);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_MultiDrawElementsIndirect(GLenum mode, GLenum type, const GLvoid *indirect, GLsizei primcount, GLsizei stride) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    bool ibo = ctx->bound_buf(GL_DRAW_INDIRECT_BUFFER) != 0;
    uint64_t es = stride > 0 ? uint64_t(stride) : 20ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_MultiDrawElementsIndirect, 0);
    w.write(uint32_t(mode)); w.write(uint32_t(type)); w.write(int32_t(primcount)); w.write(int32_t(stride));
    put_wire_upload(w, ibo, indirect, (!ibo && indirect && primcount > 0) ? uint64_t(primcount) * es : 0ull);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_ArrayElement(GLint i) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ArrayElement, 0);
    w.write(int32_t(i));
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_CallLists(GLsizei n, GLenum type, const GLvoid *lists) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    uint32_t es = 1u;
    switch (type) {
        case GL_BYTE: case GL_UNSIGNED_BYTE: es = 1u; break;
        case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_2_BYTES: es = 2u; break;
        case GL_3_BYTES: es = 3u; break;
        case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: case GL_4_BYTES: es = 4u; break;
        default: es = 1u; break;
    }
    uint64_t bytes = (lists && n > 0) ? uint64_t(n) * es : 0ull;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_CallLists, 0);
    w.write(int32_t(n)); w.write(uint32_t(type));
    put_wire_upload(w, false, lists, bytes);
    hwgl_send_async_call(ctx, w);
}

/* ========================================================================== */
/* Shaders / Programs / Introspection / Labels / Queries                      */
/* ========================================================================== */

void hwgl_custom_ShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ShaderSource, 0);
    w.write(uint32_t(shader)); w.write(int32_t(count));
    put_wire_str_list(w, count, string, length);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_CompileShaderIncludeARB(GLuint shader, GLsizei count, const GLchar *const *path, const GLint *length) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_CompileShaderIncludeARB, 0);
    w.write(uint32_t(shader)); w.write(int32_t(count));
    put_wire_str_list(w, count, path, length);
    hwgl_send_async_call(ctx, w);
}

GLuint hwgl_custom_CreateShaderProgramv(GLenum type, GLsizei count, const GLchar *const *strings) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return 0u;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_CreateShaderProgramv, 1);
    w.write(uint32_t(type)); w.write(int32_t(count));
    put_wire_str_list(w, count, strings, nullptr);
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return 0u;
    return GLuint(ret_bits);
}

void hwgl_custom_TransformFeedbackVaryings(GLuint program, GLsizei count, const GLchar *const *varyings, GLenum bufferMode) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_TransformFeedbackVaryings, 0);
    w.write(uint32_t(program)); w.write(int32_t(count)); w.write(uint32_t(bufferMode));
    put_wire_str_list(w, count, varyings, nullptr);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_GetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *infoLog) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetShaderInfoLog, 1);
    w.write(uint32_t(shader)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(infoLog != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, infoLog);
}

void hwgl_custom_GetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei *length, GLchar *infoLog) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetProgramInfoLog, 1);
    w.write(uint32_t(program)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(infoLog != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, infoLog);
}

void hwgl_custom_GetShaderSource(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *source) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetShaderSource, 1);
    w.write(uint32_t(shader)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(source != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, source);
}

void hwgl_custom_GetProgramPipelineInfoLog(GLuint pipeline, GLsizei bufSize, GLsizei *length, GLchar *infoLog) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetProgramPipelineInfoLog, 1);
    w.write(uint32_t(pipeline)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(infoLog != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, infoLog);
}

void hwgl_custom_GetInfoLogARB(GLhandleARB obj, GLsizei maxLength, GLsizei *length, GLcharARB *infoLog) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetInfoLogARB, 1);
    w.write(uint32_t(obj)); w.write(int32_t(maxLength));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(infoLog != nullptr));
    finish_info_string_query(ctx, w, maxLength, length, infoLog);
}

void hwgl_custom_GetObjectLabel(GLenum identifier, GLuint name, GLsizei bufSize, GLsizei *length, GLchar *label) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetObjectLabel, 1);
    w.write(uint32_t(identifier)); w.write(uint32_t(name)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(label != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, label);
}

void hwgl_custom_GetObjectLabelEXT(GLenum type, GLuint object, GLsizei bufSize, GLsizei *length, GLchar *label) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetObjectLabelEXT, 1);
    w.write(uint32_t(type)); w.write(uint32_t(object)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(label != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, label);
}

void hwgl_custom_ObjectPtrLabel(const GLvoid *ptr, GLsizei length, const GLchar *label) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ObjectPtrLabel, 0);
    w.write(uint32_t(uintptr_t(ptr))); w.write(int32_t(length));
    if (!label) {
        w.write(uint32_t(HWGL_PTR_NULL));
    } else {
        uint32_t sl = length >= 0 ? uint32_t(length) : uint32_t(strlen(label));
        w.write(sl);
        if (sl) w.put(label, sl);
    }
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_GetObjectPtrLabel(const GLvoid *ptr, GLsizei bufSize, GLsizei *length, GLchar *label) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetObjectPtrLabel, 1);
    w.write(uint32_t(uintptr_t(ptr))); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(label != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, label);
}

void hwgl_custom_GetProgramResourceName(GLuint program, GLenum programInterface, GLuint index,
                                        GLsizei bufSize, GLsizei *length, GLchar *name) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetProgramResourceName, 1);
    w.write(uint32_t(program)); w.write(uint32_t(programInterface)); w.write(uint32_t(index));
    w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(name != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, name);
}

void hwgl_custom_GetActiveSubroutineUniformName(GLuint program, GLenum shadertype, GLuint index,
                                                GLsizei bufsize, GLsizei *length, GLchar *name) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetActiveSubroutineUniformName, 1);
    w.write(uint32_t(program)); w.write(uint32_t(shadertype)); w.write(uint32_t(index));
    w.write(int32_t(bufsize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(name != nullptr));
    finish_info_string_query(ctx, w, bufsize, length, name);
}

void hwgl_custom_GetActiveSubroutineName(GLuint program, GLenum shadertype, GLuint index,
                                         GLsizei bufsize, GLsizei *length, GLchar *name) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetActiveSubroutineName, 1);
    w.write(uint32_t(program)); w.write(uint32_t(shadertype)); w.write(uint32_t(index));
    w.write(int32_t(bufsize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(name != nullptr));
    finish_info_string_query(ctx, w, bufsize, length, name);
}

void hwgl_custom_GetActiveUniformName(GLuint program, GLuint uniformIndex, GLsizei bufSize,
                                      GLsizei *length, GLchar *uniformName) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetActiveUniformName, 1);
    w.write(uint32_t(program)); w.write(uint32_t(uniformIndex)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(uniformName != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, uniformName);
}

void hwgl_custom_GetActiveUniformBlockName(GLuint program, GLuint uniformBlockIndex, GLsizei bufSize,
                                           GLsizei *length, GLchar *uniformBlockName) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetActiveUniformBlockName, 1);
    w.write(uint32_t(program)); w.write(uint32_t(uniformBlockIndex)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(uniformBlockName != nullptr));
    finish_info_string_query(ctx, w, bufSize, length, uniformBlockName);
}

void hwgl_custom_GetNamedStringARB(GLint namelen, const GLchar *name, GLsizei bufSize,
                                   GLint *stringlen, GLchar *string) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetNamedStringARB, 1);
    w.write(int32_t(namelen));
    if (!name) w.write(uint32_t(HWGL_PTR_NULL));
    else {
        uint32_t nl = namelen >= 0 ? uint32_t(namelen) : uint32_t(strlen(name));
        w.write(nl);
        if (nl) w.put(name, nl);
    }
    w.write(int32_t(bufSize));
    w.write(uint32_t(stringlen != nullptr)); w.write(uint32_t(string != nullptr));
    finish_info_string_query(ctx, w, bufSize, stringlen, string);
}

static void get_active_common(uint32_t fid, GLuint program, GLuint index, GLsizei bufSize,
                              GLsizei *length, GLint *size, GLenum *type, GLchar *name) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, 1);
    w.write(uint32_t(program)); w.write(uint32_t(index)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(size != nullptr));
    w.write(uint32_t(type != nullptr)); w.write(uint32_t(name != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    int32_t al = 0, sz = 0;
    uint32_t tp = 0, wb = 0;
    if (!rr.read(al) || !rr.read(sz) || !rr.read(tp) || !rr.read(wb)) return;
    if (length) *length = al;
    if (size) *size = sz;
    if (type) *type = tp;
    if (wb > 0) {
        const uint8_t *sp = rr.view(hwgl_align4(wb));
        if (sp && name && bufSize > 0) {
            size_t cp = std::min<size_t>(wb, size_t(bufSize));
            memcpy(name, sp, cp);
            name[cp - 1u] = '\0';
        }
    }
}

void hwgl_custom_GetActiveAttrib(GLuint program, GLuint index, GLsizei bufSize, GLsizei *length, GLint *size, GLenum *type, GLchar *name) {
    get_active_common(HWGL_FN_GetActiveAttrib, program, index, bufSize, length, size, type, name);
}
void hwgl_custom_GetActiveUniform(GLuint program, GLuint index, GLsizei bufSize, GLsizei *length, GLint *size, GLenum *type, GLchar *name) {
    get_active_common(HWGL_FN_GetActiveUniform, program, index, bufSize, length, size, type, name);
}
void hwgl_custom_GetTransformFeedbackVarying(GLuint program, GLuint index, GLsizei bufSize, GLsizei *length, GLsizei *size, GLenum *type, GLchar *name) {
    GLint sz = 0;
    get_active_common(HWGL_FN_GetTransformFeedbackVarying, program, index, bufSize, length, size ? &sz : nullptr, type, name);
    if (size) *size = sz;
}

void hwgl_custom_GetAttachedShaders(GLuint program, GLsizei maxCount, GLsizei *count, GLuint *obj) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetAttachedShaders, 1);
    w.write(uint32_t(program)); w.write(int32_t(maxCount));
    w.write(uint32_t(count != nullptr)); w.write(uint32_t(obj != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    int32_t ac = 0;
    uint32_t wc = 0;
    if (!rr.read(ac) || !rr.read(wc)) return;
    if (count) *count = ac;
    if (wc > 0 && obj) {
        const uint8_t *p = rr.view(hwgl_align4(wc * sizeof(GLuint)));
        if (p) memcpy(obj, p, wc * sizeof(GLuint));
    }
}

void hwgl_custom_GetAttachedObjectsARB(GLhandleARB containerObj, GLsizei maxLength, GLsizei *length, GLhandleARB *infoLog) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetAttachedObjectsARB, 1);
    w.write(uint32_t(containerObj)); w.write(int32_t(maxLength));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(infoLog != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    int32_t ac = 0;
    uint32_t wc = 0;
    if (!rr.read(ac) || !rr.read(wc)) return;
    if (length) *length = ac;
    if (wc > 0 && infoLog) {
        const uint8_t *p = rr.view(hwgl_align4(wc * sizeof(GLhandleARB)));
        if (p) memcpy(infoLog, p, wc * sizeof(GLhandleARB));
    }
}

void hwgl_custom_GetUniformIndices(GLuint program, GLsizei uniformCount, const GLchar *const *uniformNames, GLuint *uniformIndices) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetUniformIndices, 1);
    w.write(uint32_t(program)); w.write(int32_t(uniformCount));
    put_wire_str_list(w, uniformCount, uniformNames, nullptr);
    w.write(uint32_t(uniformIndices != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt && uniformIndices) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLuint)));
        if (p) memcpy(uniformIndices, p, cnt * sizeof(GLuint));
    }
}

void hwgl_custom_GetActiveUniformsiv(GLuint program, GLsizei uniformCount, const GLuint *uniformIndices,
                                     GLenum pname, GLint *params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || uniformCount <= 0) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetActiveUniformsiv, 1);
    w.write(uint32_t(program)); w.write(int32_t(uniformCount));
    w.write(uint32_t(pname)); w.write(uint32_t(params != nullptr));
    if (uniformIndices) w.put(uniformIndices, size_t(uniformCount) * sizeof(GLuint));
    else w.alloc_zeros(size_t(uniformCount) * sizeof(GLuint));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt && params) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLint)));
        if (p) memcpy(params, p, cnt * sizeof(GLint));
    }
}

void hwgl_custom_GetActiveUniformBlockiv(GLuint program, GLuint uniformBlockIndex, GLenum pname, GLint *params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetActiveUniformBlockiv, 1);
    w.write(uint32_t(program)); w.write(uint32_t(uniformBlockIndex));
    w.write(uint32_t(pname)); w.write(uint32_t(params != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt && params) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLint)));
        if (p) memcpy(params, p, cnt * sizeof(GLint));
    }
}

void hwgl_custom_GetProgramBinary(GLuint program, GLsizei bufSize, GLsizei *length, GLenum *binaryFormat, GLvoid *binary) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetProgramBinary, 1);
    w.write(uint32_t(program)); w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(binaryFormat != nullptr));
    w.write(uint32_t(binary != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    int32_t al = 0;
    uint32_t fmt = 0, wb = 0;
    if (!rr.read(al) || !rr.read(fmt) || !rr.read(wb)) return;
    if (length) *length = al;
    if (binaryFormat) *binaryFormat = fmt;
    if (wb && binary) {
        const uint8_t *p = rr.view(hwgl_align4(wb));
        if (p) memcpy(binary, p, wb);
    }
}

void hwgl_custom_ProgramBinary(GLuint program, GLenum binaryFormat, const GLvoid *binary, GLsizei length) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_ProgramBinary, 0);
    w.write(uint32_t(program)); w.write(uint32_t(binaryFormat)); w.write(int32_t(length));
    put_wire_upload(w, false, binary, (binary && length > 0) ? uint64_t(length) : 0ull);
    hwgl_send_async_call(ctx, w);
}

void hwgl_custom_GetProgramResourceiv(GLuint program, GLenum programInterface, GLuint index,
                                      GLsizei propCount, const GLenum *props, GLsizei bufSize,
                                      GLsizei *length, GLint *params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || propCount < 0) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetProgramResourceiv, 1);
    w.write(uint32_t(program)); w.write(uint32_t(programInterface)); w.write(uint32_t(index));
    w.write(int32_t(propCount));
    if (propCount > 0 && props) w.put(props, size_t(propCount) * sizeof(GLenum));
    else if (propCount > 0) w.alloc_zeros(size_t(propCount) * sizeof(GLenum));
    w.write(int32_t(bufSize));
    w.write(uint32_t(length != nullptr)); w.write(uint32_t(params != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    int32_t al = 0;
    uint32_t wc = 0;
    if (!rr.read(al) || !rr.read(wc)) return;
    if (length) *length = al;
    if (wc && params) {
        const uint8_t *p = rr.view(hwgl_align4(wc * sizeof(GLint)));
        if (p) memcpy(params, p, wc * sizeof(GLint));
    }
}

static void get_uniform_common(uint32_t fid, GLuint program, GLint location,
                               bool is_n, GLsizei bufSize, void *params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, fid, 1);
    w.write(uint32_t(program)); w.write(int32_t(location));
    if (is_n) w.write(int32_t(bufSize));
    w.write(uint32_t(params != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t bytes = 0;
    if (rr.read(bytes) && bytes && params) {
        const uint8_t *p = rr.view(hwgl_align4(bytes));
        if (p) memcpy(params, p, bytes);
    }
}

void hwgl_custom_GetUniformfv(GLuint program, GLint location, GLfloat *params) { get_uniform_common(HWGL_FN_GetUniformfv, program, location, false, 0, params); }
void hwgl_custom_GetUniformiv(GLuint program, GLint location, GLint *params) { get_uniform_common(HWGL_FN_GetUniformiv, program, location, false, 0, params); }
void hwgl_custom_GetUniformuiv(GLuint program, GLint location, GLuint *params) { get_uniform_common(HWGL_FN_GetUniformuiv, program, location, false, 0, params); }
void hwgl_custom_GetUniformdv(GLuint program, GLint location, GLdouble *params) { get_uniform_common(HWGL_FN_GetUniformdv, program, location, false, 0, params); }
void hwgl_custom_GetUniformi64vARB(GLuint program, GLint location, GLint64 *params) { get_uniform_common(HWGL_FN_GetUniformi64vARB, program, location, false, 0, params); }
void hwgl_custom_GetUniformui64vARB(GLuint program, GLint location, GLuint64 *params) { get_uniform_common(HWGL_FN_GetUniformui64vARB, program, location, false, 0, params); }
void hwgl_custom_GetnUniformfvARB(GLuint program, GLint location, GLsizei bufSize, GLfloat *params) { get_uniform_common(HWGL_FN_GetnUniformfvARB, program, location, true, bufSize, params); }
void hwgl_custom_GetnUniformivARB(GLuint program, GLint location, GLsizei bufSize, GLint *params) { get_uniform_common(HWGL_FN_GetnUniformivARB, program, location, true, bufSize, params); }
void hwgl_custom_GetnUniformuivARB(GLuint program, GLint location, GLsizei bufSize, GLuint *params) { get_uniform_common(HWGL_FN_GetnUniformuivARB, program, location, true, bufSize, params); }
void hwgl_custom_GetnUniformdvARB(GLuint program, GLint location, GLsizei bufSize, GLdouble *params) { get_uniform_common(HWGL_FN_GetnUniformdvARB, program, location, true, bufSize, params); }
void hwgl_custom_GetnUniformi64vARB(GLuint program, GLint location, GLsizei bufSize, GLint64 *params) { get_uniform_common(HWGL_FN_GetnUniformi64vARB, program, location, true, bufSize, params); }
void hwgl_custom_GetnUniformui64vARB(GLuint program, GLint location, GLsizei bufSize, GLuint64 *params) { get_uniform_common(HWGL_FN_GetnUniformui64vARB, program, location, true, bufSize, params); }

void hwgl_custom_GetMultisamplefv(GLenum pname, GLuint index, GLfloat *val) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetMultisamplefv, 1);
    w.write(uint32_t(pname)); w.write(uint32_t(index)); w.write(uint32_t(val != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt && val) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLfloat)));
        if (p) memcpy(val, p, cnt * sizeof(GLfloat));
    }
}

void hwgl_custom_GetShaderPrecisionFormat(GLenum shadertype, GLenum precisiontype, GLint *range, GLint *precision) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetShaderPrecisionFormat, 1);
    w.write(uint32_t(shadertype)); w.write(uint32_t(precisiontype));
    w.write(uint32_t(range != nullptr)); w.write(uint32_t(precision != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t rc = 0, pc = 0;
    if (rr.read(rc) && rc && range) {
        const uint8_t *p = rr.view(hwgl_align4(rc * sizeof(GLint)));
        if (p) memcpy(range, p, rc * sizeof(GLint));
    }
    int32_t pv = 0;
    if (rr.read(pc) && pc && rr.read(pv) && precision) *precision = pv;
}

GLuint hwgl_custom_GetDebugMessageLog(GLuint count, GLsizei bufsize, GLenum *sources, GLenum *types,
                                      GLuint *ids, GLenum *severities, GLsizei *lengths, GLchar *messageLog) {
    (void)count; (void)bufsize; (void)sources; (void)types; (void)ids; (void)severities; (void)lengths;
    if (messageLog && bufsize > 0) messageLog[0] = '\0';
    return 0u;
}

void hwgl_custom_GetIntegerv(GLenum pname, GLint *params)       { custom_get_paramv(HWGL_FN_GetIntegerv, pname, params); }
void hwgl_custom_GetFloatv(GLenum pname, GLfloat *params)       { custom_get_paramv(HWGL_FN_GetFloatv, pname, params); }
void hwgl_custom_GetDoublev(GLenum pname, GLdouble *params)     { custom_get_paramv(HWGL_FN_GetDoublev, pname, params); }
void hwgl_custom_GetBooleanv(GLenum pname, GLboolean *params)   { custom_get_paramv(HWGL_FN_GetBooleanv, pname, params); }
void hwgl_custom_GetInteger64v(GLenum pname, GLint64 *params)   { custom_get_paramv(HWGL_FN_GetInteger64v, pname, params); }

void hwgl_custom_GetUnsignedBytevEXT(GLenum pname, GLubyte *data) {
    custom_get_paramv(HWGL_FN_GetUnsignedBytevEXT, pname, data);
}

void hwgl_custom_GetUnsignedBytei_vEXT(GLenum target, GLuint index, GLubyte *data) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !data) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetUnsignedBytei_vEXT, 1);
    w.write(uint32_t(target)); w.write(uint32_t(index)); w.write(uint32_t(1u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt) {
        const uint8_t *p = rr.view(hwgl_align4(cnt));
        if (p) memcpy(data, p, cnt);
    }
}

void hwgl_custom_GetNamedStringivARB(GLint namelen, const GLchar *name, GLenum pname, GLint *params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetNamedStringivARB, 1);
    w.write(int32_t(namelen));
    if (!name) w.write(uint32_t(HWGL_PTR_NULL));
    else {
        uint32_t nl = namelen >= 0 ? uint32_t(namelen) : uint32_t(strlen(name));
        w.write(nl);
        if (nl) w.put(name, nl);
    }
    w.write(uint32_t(pname)); w.write(uint32_t(params != nullptr));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t wc = 0;
    int32_t v = 0;
    if (rr.read(wc) && wc && rr.read(v) && params) *params = v;
}

void hwgl_custom_GetNamedProgramLocalParameterfvEXT(GLuint program, GLenum target, GLuint index, GLfloat *params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !params) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetNamedProgramLocalParameterfvEXT, 1);
    w.write(uint32_t(program)); w.write(uint32_t(target)); w.write(uint32_t(index)); w.write(uint32_t(1u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLfloat)));
        if (p) memcpy(params, p, cnt * sizeof(GLfloat));
    }
}

void hwgl_custom_GetNamedProgramLocalParameterdvEXT(GLuint program, GLenum target, GLuint index, GLdouble *params) {
    HwGlContext *ctx = hwgl_current_ctx();
    if (!ctx || !params) return;
    HwGlWriter w;
    hwgl_begin_call(w, ctx->ctx_id, HWGL_FN_GetNamedProgramLocalParameterdvEXT, 1);
    w.write(uint32_t(program)); w.write(uint32_t(target)); w.write(uint32_t(index)); w.write(uint32_t(1u));
    uint64_t ret_bits = 0;
    std::vector<uint8_t> rbuf;
    if (!hwgl_send_sync_call(ctx, w, ret_bits, rbuf)) return;
    HwGlReader rr(rbuf.data(), rbuf.size());
    uint32_t cnt = 0;
    if (rr.read(cnt) && cnt) {
        const uint8_t *p = rr.view(hwgl_align4(cnt * sizeof(GLdouble)));
        if (p) memcpy(params, p, cnt * sizeof(GLdouble));
    }
}
