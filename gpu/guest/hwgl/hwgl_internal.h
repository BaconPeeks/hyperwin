/* Internal declarations shared across hwopengl*.dll translation units (gpu/guest/hwgl). */
#ifndef HYPERWIN_GUEST_HWGL_INTERNAL_H
#define HYPERWIN_GUEST_HWGL_INTERNAL_H

#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include <GL/gl.h>
#include <GL/glext.h>
#ifndef __in_range
#define __in_range(a, b)
#endif
extern "C" {
#include <gldrv.h>
}

#include "hw_gl.h"
#include "hw_gl_pixel.h"
#include "hwgl_funcs.h"

#ifndef APIENTRY
#define APIENTRY WINAPI
#endif

static inline uint32_t hwgl_align4(size_t n) {
    return uint32_t((n + 3u) & ~3u);
}

void hwgl_dbg_log(const char *fmt, ...);

class HwGlReader {
public:
    HwGlReader(const uint8_t *data, size_t len) : p_(data), left_(len) {}

    bool take(void *dst, size_t n) {
        if (!ok_ || n > left_) { ok_ = false; return false; }
        if (n) memcpy(dst, p_, n);
        p_ += n;
        left_ -= n;
        return true;
    }

    template <typename T>
    bool read(T &out) { return take(&out, sizeof(T)); }

    const uint8_t *view(size_t n) {
        if (!ok_ || n > left_) { ok_ = false; return nullptr; }
        const uint8_t *r = p_;
        p_ += n;
        left_ -= n;
        return r;
    }

    bool ok() const { return ok_; }
    size_t left() const { return left_; }

private:
    const uint8_t *p_;
    size_t left_;
    bool ok_ = true;
};

class HwGlWriter {
public:
    HwGlWriter() { buf_.reserve(128); }

    std::vector<uint8_t> &buf() { return buf_; }
    const uint8_t *data() const { return buf_.data(); }
    uint8_t *data() { return buf_.data(); }
    size_t size() const { return buf_.size(); }

    void reserve(size_t n) { buf_.reserve(n); }

    template <typename T>
    void write(const T &v) {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(&v);
        buf_.insert(buf_.end(), p, p + sizeof(T));
    }

    void put_raw(const void *p, size_t n) {
        if (!n) return;
        const uint8_t *b = reinterpret_cast<const uint8_t *>(p);
        buf_.insert(buf_.end(), b, b + n);
    }

    /* Appends n bytes followed by (align4(n) - n) zero padding bytes. */
    void put(const void *p, size_t n) {
        put_raw(p, n);
        size_t pad = size_t(hwgl_align4(n)) - n;
        if (pad) buf_.insert(buf_.end(), pad, 0u);
    }

    /* Reserves n bytes initialized to zero; returns starting offset in buf_. */
    size_t alloc_zeros(size_t n) {
        size_t off = buf_.size();
        buf_.insert(buf_.end(), n, 0u);
        return off;
    }

private:
    std::vector<uint8_t> buf_;
};

static inline void hwgl_begin_msg(HwGlWriter &w, uint16_t op, uint16_t flags, size_t hdr_bytes) {
    w.alloc_zeros(hdr_bytes);
    auto *h = reinterpret_cast<hwgl_msg *>(w.data());
    h->magic = HWGL_MAGIC;
    h->op = op;
    h->flags = flags;
}

static inline void hwgl_begin_call(HwGlWriter &w, uint32_t ctx_id, uint32_t func_id, int is_sync) {
    hwgl_begin_msg(w, HWGL_OP_CALL, is_sync ? HWGL_FLAG_SYNC : 0u, sizeof(hwgl_call));
    auto *c = reinterpret_cast<hwgl_call *>(w.data());
    c->ctx_id = ctx_id;
    c->func_id = func_id;
}

struct HwGlClientAttrState {
    bool enabled = false;
    bool is_client = true;
    uint32_t generic_kind = HWGL_ATTR_GENERIC_FLOAT;
    GLuint vbo = 0;
    const void *pointer = nullptr;
    GLint size = 4;
    GLenum type = GL_FLOAT;
    GLboolean normalized = GL_FALSE;
    GLsizei stride = 0;
    GLuint divisor = 0;
};

struct HwGlVaoState {
    GLuint ebo = 0;
    HwGlClientAttrState vertex;
    HwGlClientAttrState normal;
    HwGlClientAttrState color;
    HwGlClientAttrState secondary_color;
    HwGlClientAttrState index;
    HwGlClientAttrState fog_coord;
    HwGlClientAttrState edge_flag;
    HwGlClientAttrState tex_coord[8];
    HwGlClientAttrState generic[32];

    HwGlVaoState() {
        normal.size = 3;
        secondary_color.size = 3;
        index.size = 1;
        fog_coord.size = 1;
        edge_flag.size = 1;
        edge_flag.type = GL_UNSIGNED_BYTE;
    }
};

struct HwGlMappedBuffer {
    GLuint buffer_id = 0;
    GLenum target = 0;
    GLbitfield access = 0;
    bool is_range = false;
    bool write_on_unmap = false;
    bool flush_explicit = false;
    int64_t offset = 0;
    int64_t length = 0;
    std::vector<uint8_t> shadow;
};

struct HwGlContext {
    uint32_t ctx_id = 0;
    uint32_t dhglrc = 0;
    uint32_t share_ctx_id = 0;
    uint32_t profile = 0;
    uint32_t major = 1;
    uint32_t minor = 0;
    uint32_t ctx_flags = 0;

    HDC dc = nullptr;
    HDC read_dc = nullptr;
    HWND window = nullptr;
    DWORD owner_thread = 0;
    uint32_t width = 1;
    uint32_t height = 1;
    int swap_interval = 0;
    bool direct_present = false;
    uint32_t server_flags = 0;

    /* Immutable strings & capabilities queried once at context creation */
    std::string vendor;
    std::string renderer;
    std::string version_str;
    std::string glsl_str;
    std::string ext_str;
    std::vector<std::string> ext_list;
    std::unordered_map<uint64_t, std::string> extra_strings;
    std::unordered_map<uint32_t, int64_t> caps;

    /* Client pixel store & local bindings */
    struct hwgl_pixel_store unpack{};
    struct hwgl_pixel_store pack{};
    std::unordered_map<GLenum, GLuint> bound_buffers;
    std::unordered_map<GLuint, HwGlMappedBuffer> mapped_buffers;

    /* VAO & client-array shadow state */
    GLuint cur_vao = 0;
    GLenum client_active_tex = GL_TEXTURE0;
    std::unordered_map<GLuint, HwGlVaoState> vaos;

    std::vector<uint8_t> readback_pixels;

    HwGlContext() {
        hwgl_pixel_store_init(&unpack);
        hwgl_pixel_store_init(&pack);
        vaos[0] = HwGlVaoState{};
    }

    HwGlVaoState &vao() {
        auto it = vaos.find(cur_vao);
        if (it == vaos.end()) it = vaos.emplace(cur_vao, HwGlVaoState{}).first;
        return it->second;
    }

    GLuint bound_buf(GLenum target) const {
        if (target == GL_ELEMENT_ARRAY_BUFFER) {
            auto vit = vaos.find(cur_vao);
            if (vit != vaos.end()) return vit->second.ebo;
            return 0;
        }
        auto it = bound_buffers.find(target);
        return it != bound_buffers.end() ? it->second : 0;
    }
};

/* Transport & lifecycle (hwgl_wgl.cpp) */
HwGlContext *hwgl_current_ctx(void);
void hwgl_flush_batch(void);
void hwgl_send_async_call(HwGlContext *ctx, HwGlWriter &w);
bool hwgl_send_sync_call(HwGlContext *ctx, HwGlWriter &w, uint64_t &ret_bits, std::vector<uint8_t> &out_buf);
bool hwgl_send_two_async(HwGlWriter &first, HwGlWriter &second);
bool hwgl_send_async_present(HwGlWriter &req);
bool hwgl_send_raw_sync(HwGlWriter &req, std::vector<uint8_t> &reply_buf);
bool hwgl_host_func_available(uint32_t func_id);
bool hwgl_host_resolve_proc(const char *name, uint32_t &out_func_id);
void hwgl_warn_unsupported(const char *name);

/* State helpers (hwgl_state.cpp) */
bool hwgl_has_client_arrays(HwGlContext *ctx);
bool hwgl_build_client_upload(HwGlContext *ctx, HwGlWriter &out_msg,
                              bool is_indexed, GLint &first, GLsizei count,
                              GLenum index_type, const void *&indices, GLint basevertex,
                              GLsizei instance_count, bool &out_used_client_ebo);
GLuint hwgl_effective_elem_stride(const HwGlClientAttrState &a);
void hwgl_state_bind_buffer(HwGlContext *ctx, GLenum target, GLuint buffer);
void hwgl_state_delete_buffers(HwGlContext *ctx, GLsizei n, const GLuint *buffers);
void *hwgl_state_map_buffer(HwGlContext *ctx, GLenum target, GLuint buffer_id,
                            GLbitfield access, bool is_range, int64_t offset, int64_t length);
GLboolean hwgl_state_unmap_buffer(HwGlContext *ctx, GLenum target, GLuint buffer_id);
void hwgl_state_flush_mapped(HwGlContext *ctx, GLenum target, GLuint buffer_id,
                             int64_t offset, int64_t length);

/* WGL ICD / extension entrypoints (hwgl_wgl.cpp) */
void hwgl_wgl_set_callbacks(INT count, PROC *procs);
void hwgl_wgl_process_attach(HMODULE mod);
void hwgl_wgl_process_detach(void);
DHGLRC hwgl_wgl_create_context(HDC dc, int layer);
BOOL hwgl_wgl_delete_context(DHGLRC dh);
BOOL hwgl_wgl_release_context(DHGLRC dh);
BOOL hwgl_wgl_set_context(HDC dc, DHGLRC dh);
BOOL hwgl_wgl_share_lists(DHGLRC first, DHGLRC second);
BOOL hwgl_wgl_swap_buffers(HDC dc);
PROC hwgl_wgl_get_ext_proc(const char *name);

#endif /* HYPERWIN_GUEST_HWGL_INTERNAL_H */
