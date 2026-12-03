/* libhwgl.so: phone-side OpenGL host server for HwGL channels (include/hw_gl.h).
 * Loaded lazily by libhwgpu.so on channels opening with magic == HWGL_MAGIC.
 *
 * Responsibilities:
 *  - Hand off channels arriving in :gpu (hwgpu_host_role() == 0) to :games via hwgpu_host_handoff.
 *  - Dynamically load the user-selected OpenGL backend (Zink, Gladio, or HWGPU_OPENGL_ICD adapter)
 *    behind include/hw_gl_driver.h, with zero Windows changes required to swap renderers.
 *  - Dispatch generated HWGL_OP_CALL requests (hwgl_host.inc), custom client-pointer/pixel/query
 *    calls, streaming client-array VBO uploads, mapped buffer read/write, batches, and presents.
 */
#include <android/log.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <GL/gl.h>
#include <GL/glext.h>

#include "egl_icd_adapter.h"
#include "hw_gl.h"
#include "hw_gl_driver.h"
#include "hw_gl_pixel.h"
#include "hwgpu_host.h"
#include "hwgpu_ring.h"
#include "hwgl_funcs.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "hwgl", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "hwgl", __VA_ARGS__)

namespace {

static inline size_t align4(size_t n) { return (n + 3u) & ~3u; }

struct Reader {
    const uint8_t *p;
    size_t left;
    bool ok = true;

    Reader(const uint8_t *data, size_t len) : p(data), left(len) {}

    bool take(void *dst, size_t n) {
        if (!ok || n > left) { ok = false; return false; }
        if (n) memcpy(dst, p, n);
        p += n;
        left -= n;
        return true;
    }

    template <typename T>
    bool read(T &out) {
        return take(&out, sizeof(T));
    }

    const uint8_t *view(size_t n) {
        if (!ok || n > left) { ok = false; return nullptr; }
        const uint8_t *r = p;
        p += n;
        left -= n;
        return r;
    }

    bool skip(size_t n) {
        if (!ok || n > left) { ok = false; return false; }
        p += n;
        left -= n;
        return true;
    }
};

struct Writer {
    std::vector<uint8_t> buf;

    void reserve(size_t n) { buf.reserve(n); }
    size_t size() const { return buf.size(); }
    const uint8_t *data() const { return buf.data(); }
    uint8_t *data() { return buf.data(); }

    template <typename T>
    void write(const T &v) {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(&v);
        buf.insert(buf.end(), p, p + sizeof(T));
    }

    void put_raw(const void *p, size_t n) {
        if (!n) return;
        const uint8_t *b = reinterpret_cast<const uint8_t *>(p);
        buf.insert(buf.end(), b, b + n);
    }

    /* Appends n bytes followed by (align4(n) - n) zero padding bytes. */
    void put(const void *p, size_t n) {
        put_raw(p, n);
        size_t pad = align4(n) - n;
        if (pad) buf.insert(buf.end(), pad, 0u);
    }
};

struct HwGlHostCtx {
    uint32_t ctx_id = 0;
    void *drv_ctx = nullptr;
    uint32_t width = 1;
    uint32_t height = 1;
    struct hwgl_pixel_store unpack{};
    struct hwgl_pixel_store pack{};
    GLuint client_vbo = 0;
    GLuint client_ebo = 0;
    bool restore_ebo_after_draw = false;
    GLuint saved_ebo = 0;
    uint32_t next_sync = 1;
    uint32_t diag_present_frames = 0;
    uint32_t diag_flush_calls = 0;
    uint32_t diag_finish_calls = 0;
    uint32_t diag_client_wait_calls = 0;
    uint32_t diag_wait_calls = 0;
    std::unordered_map<uint32_t, GLsync> syncs;

    HwGlHostCtx() {
        hwgl_pixel_store_init(&unpack);
        hwgl_pixel_store_init(&pack);
    }

    uint32_t alloc_sync(GLsync s) {
        if (!s) return 0u;
        uint32_t id = next_sync++;
        if (!id) id = next_sync++;
        syncs[id] = s;
        return id;
    }

    GLsync lookup_sync(uint32_t id) const {
        if (!id) return nullptr;
        auto it = syncs.find(id);
        return it != syncs.end() ? it->second : nullptr;
    }

    void erase_sync(uint32_t id) {
        if (id) syncs.erase(id);
    }
};

struct DriverMeta {
    std::vector<uint8_t> func_bitmap;
    std::vector<hwgl_cap_kv> caps;
    std::string vendor;
    std::string renderer;
    std::string version_str;
    std::string glsl_str;
    std::string ext_str;
    bool direct_available = false;
};

struct GlobalDriver {
    std::mutex mu;
    std::mutex serialize_mu; /* serializes access when backend uses process-wide globals (Gladio) */
    bool initialized = false;
    bool serialize_calls = false;
    void *so = nullptr;
    struct hwgl_driver *drv = nullptr;
    void *procs[HWGL_FN_COUNT]{};
    DriverMeta default_meta;
};

static GlobalDriver g_drv;

static void set_bitmap_bit(std::vector<uint8_t> &bm, uint32_t id) {
    size_t byte_i = id / 8u;
    if (byte_i < bm.size()) bm[byte_i] |= uint8_t(1u << (id % 8u));
}

static bool query_context_meta(struct hwgl_driver *drv, void *const *procs, void *drv_ctx,
                               DriverMeta &out) {
    auto p_getString = reinterpret_cast<const GLubyte *(APIENTRY *)(GLenum)>(procs[HWGL_FN_GetString]);
    auto p_getStringi = reinterpret_cast<const GLubyte *(APIENTRY *)(GLenum, GLuint)>(procs[HWGL_FN_GetStringi]);
    auto p_getIntegerv = reinterpret_cast<void (APIENTRY *)(GLenum, GLint *)>(procs[HWGL_FN_GetIntegerv]);
    auto p_getFloatv = reinterpret_cast<void (APIENTRY *)(GLenum, GLfloat *)>(procs[HWGL_FN_GetFloatv]);
    auto p_getError = reinterpret_cast<GLenum (APIENTRY *)(void)>(procs[HWGL_FN_GetError]);

    auto read_str = [&](GLenum pname) -> std::string {
        if (!p_getString) return {};
        const GLubyte *s = p_getString(pname);
        return s ? reinterpret_cast<const char *>(s) : "";
    };

    out.vendor = read_str(GL_VENDOR);
    out.renderer = read_str(GL_RENDERER);
    out.version_str = read_str(GL_VERSION);
    out.glsl_str = read_str(GL_SHADING_LANGUAGE_VERSION);
    out.ext_str = read_str(GL_EXTENSIONS);
    if (out.ext_str.empty() && p_getIntegerv && p_getStringi) {
        GLint nexts = 0;
        p_getIntegerv(GL_NUM_EXTENSIONS, &nexts);
        for (GLint i = 0; i < nexts && i < 4096; i++) {
            const GLubyte *e = p_getStringi(GL_EXTENSIONS, GLuint(i));
            if (e && *e) {
                if (!out.ext_str.empty()) out.ext_str.push_back(' ');
                out.ext_str.append(reinterpret_cast<const char *>(e));
            }
        }
    }
    if (p_getError) {
        for (int i = 0; i < 64 && p_getError() != GL_NO_ERROR; i++) {}
    }

    static const GLenum kIntCaps[] = {
        GL_MAJOR_VERSION, GL_MINOR_VERSION, GL_NUM_EXTENSIONS, GL_CONTEXT_FLAGS,
        GL_CONTEXT_PROFILE_MASK, GL_MAX_TEXTURE_SIZE, GL_MAX_3D_TEXTURE_SIZE,
        GL_MAX_CUBE_MAP_TEXTURE_SIZE, GL_MAX_ARRAY_TEXTURE_LAYERS, GL_MAX_TEXTURE_IMAGE_UNITS,
        GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, GL_MAX_VERTEX_ATTRIBS, GL_MAX_VERTEX_UNIFORM_COMPONENTS,
        GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, GL_MAX_VARYING_FLOATS, GL_MAX_DRAW_BUFFERS,
        GL_MAX_COLOR_ATTACHMENTS, GL_MAX_RENDERBUFFER_SIZE, GL_MAX_SAMPLES,
        GL_MAX_UNIFORM_BUFFER_BINDINGS, GL_MAX_UNIFORM_BLOCK_SIZE, GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT,
        GL_MAX_ELEMENTS_VERTICES, GL_MAX_ELEMENTS_INDICES, GL_MAX_VIEWPORTS, GL_MAX_CLIP_DISTANCES,
        GL_MAX_LIGHTS, GL_MAX_TEXTURE_UNITS, GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS,
        GL_MAX_GEOMETRY_TEXTURE_IMAGE_UNITS, GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS,
        GL_SUBPIXEL_BITS, GL_MAX_RECTANGLE_TEXTURE_SIZE, GL_MAX_TEXTURE_LOD_BIAS,
        GL_MAX_TEXTURE_MAX_ANISOTROPY,
    };
    out.caps.clear();
    if (p_getIntegerv) {
        for (GLenum cap : kIntCaps) {
            if (p_getError) p_getError();
            GLint v = 0;
            p_getIntegerv(cap, &v);
            GLenum err = p_getError ? p_getError() : GL_NO_ERROR;
            if (err == GL_NO_ERROR) out.caps.push_back({cap, 0u, int64_t(v)});
        }
    }
    if (p_getFloatv) {
        if (p_getError) p_getError();
        GLfloat fv = 0.0f;
        p_getFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &fv);
        if (!p_getError || p_getError() == GL_NO_ERROR) {
            for (auto &kv : out.caps) {
                if (kv.pname == GL_MAX_TEXTURE_MAX_ANISOTROPY && fv > 0.0f) kv.val = int64_t(fv);
            }
        }
    }
    auto push_fixed_cap = [&](GLenum pname, int64_t val) {
        out.caps.push_back({pname, 0u, val});
    };
    push_fixed_cap(GL_DOUBLEBUFFER, 1);
    push_fixed_cap(GL_STEREO, 0);
    push_fixed_cap(GL_RED_BITS, 8);
    push_fixed_cap(GL_GREEN_BITS, 8);
    push_fixed_cap(GL_BLUE_BITS, 8);
    push_fixed_cap(GL_ALPHA_BITS, 8);
    push_fixed_cap(GL_DEPTH_BITS, 24);
    push_fixed_cap(GL_STENCIL_BITS, 8);

    out.direct_available = drv && drv->ops->direct_available && drv_ctx &&
                           drv->ops->direct_available(drv, drv_ctx);
    return true;
}

static bool init_driver_locked();

/* Forward declared so hwgl_dispatch_call in hwgl_host.inc can call it */
static bool hwgl_host_custom_call(HwGlHostCtx *ctx, void *const *procs, uint32_t func_id,
                                  Reader &r, Writer &out, uint64_t &ret_bits, bool &want_reply);

#include "hwgl_host.inc"

static struct hwgl_driver *open_builtin_driver(const char *so_name, void **out_so) {
    void *lib = dlopen(so_name, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        LOGW("dlopen(%s) failed: %s", so_name, dlerror());
        return nullptr;
    }
    auto create_fn = reinterpret_cast<hwgl_driver_create_fn>(dlsym(lib, HWGL_DRIVER_CREATE_SYMBOL));
    if (!create_fn) {
        LOGW("%s missing %s: %s", so_name, HWGL_DRIVER_CREATE_SYMBOL, dlerror());
        dlclose(lib);
        return nullptr;
    }
    struct hwgl_driver *drv = create_fn(nullptr);
    if (!drv || !drv->ops || drv->ops->abi_version != HWGL_DRIVER_ABI_VERSION) {
        LOGW("%s hwgl_driver_create failed or ABI mismatch", so_name);
        if (drv && drv->ops && drv->ops->destroy) drv->ops->destroy(drv);
        dlclose(lib);
        return nullptr;
    }
    *out_so = lib;
    return drv;
}

static bool init_driver_locked() {
    if (g_drv.initialized && g_drv.drv) return true;

    const char *custom_icd = getenv("HWGPU_OPENGL_ICD");
    const char *backend = getenv("HWGPU_OPENGL_BACKEND");
    struct hwgl_driver *drv = nullptr;
    void *so = nullptr;

    if (custom_icd && *custom_icd) {
        drv = hwgl_egl_icd_adapter_create(custom_icd);
        if (drv) LOGI("loaded HWGPU_OPENGL_ICD adapter: %s", custom_icd);
    }
    if (!drv && backend && strcmp(backend, "gladio") == 0) {
        drv = open_builtin_driver("libhwgl_gladio.so", &so);
    }
    if (!drv) {
        drv = open_builtin_driver("libhwgl_zink.so", &so);
        if (!drv) {
            LOGW("falling back from Zink to Gladio backend");
            drv = open_builtin_driver("libhwgl_gladio.so", &so);
        }
    }
    if (!drv) {
        LOGW("no HwGL OpenGL driver backend could be initialized");
        return false;
    }

    g_drv.drv = drv;
    g_drv.so = so;
    g_drv.serialize_calls = (drv->ops->name && strcmp(drv->ops->name, "gladio") == 0);

    /* Probe procs and default caps on a temporary 1x1 context. */
    struct hwgl_ctx_cfg probe_cfg{0u, 3u, 0u, 0u, 1u, 1u};
    void *probe = drv->ops->create_context(drv, &probe_cfg, nullptr);
    if (probe) drv->ops->make_current(drv, probe, 1u, 1u);

    size_t bm_bytes = align4((HWGL_FN_COUNT + 7u) / 8u);
    g_drv.default_meta.func_bitmap.assign(bm_bytes, 0u);
    for (uint32_t id = 1; id < HWGL_FN_COUNT; id++) {
        const char *fn_name = hwgl_func_names[id];
        if (!fn_name || hwgl_func_table[id].is_unsupported) continue;
        void *p = drv->ops->get_proc ? drv->ops->get_proc(drv, fn_name) : nullptr;
        g_drv.procs[id] = p;
        if (p) set_bitmap_bit(g_drv.default_meta.func_bitmap, id);
    }
    /* Custom client/guest-tracked functions exist cleanly even if backend exposes subsets. */
    set_bitmap_bit(g_drv.default_meta.func_bitmap, HWGL_FN_GetBufferPointerv);
    set_bitmap_bit(g_drv.default_meta.func_bitmap, HWGL_FN_GetNamedBufferPointerv);
    set_bitmap_bit(g_drv.default_meta.func_bitmap, HWGL_FN_GetNamedBufferPointervEXT);
    set_bitmap_bit(g_drv.default_meta.func_bitmap, HWGL_FN_GetVertexAttribPointerv);
    set_bitmap_bit(g_drv.default_meta.func_bitmap, HWGL_FN_GetPointerv);

    if (probe) {
        query_context_meta(drv, g_drv.procs, probe, g_drv.default_meta);
        drv->ops->make_current(drv, nullptr, 0u, 0u);
        drv->ops->destroy_context(drv, probe);
    }

    g_drv.initialized = true;
    LOGI("active driver=%s renderer='%s' version='%s'",
         drv->ops->name ? drv->ops->name : "unknown",
         g_drv.default_meta.renderer.c_str(),
         g_drv.default_meta.version_str.c_str());
    return true;
}

static uint32_t find_canon_func_id(const char *name) {
    if (!name) return 0u;
    size_t lo = 1u, hi = HWGL_FN_COUNT;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        int cmp = strcmp(name, hwgl_func_names[mid]);
        if (cmp == 0) return uint32_t(mid);
        if (cmp < 0) hi = mid;
        else lo = mid + 1u;
    }
    return 0u;
}

static bool send_msg(void *chan, uint32_t generation, uint16_t op, uint32_t seq,
                     int32_t status, uint16_t extra_flags,
                     const void *fixed_hdr, size_t fixed_hdr_sz,
                     const void *payload, size_t payload_sz) {
    (void)status;
    size_t padded_payload = align4(payload_sz);
    size_t total = fixed_hdr_sz + padded_payload;
    if (total < sizeof(hwgl_msg) || total > HWGL_MAX_MSG) return false;
    std::vector<uint8_t> pkt(total, 0u);
    memcpy(pkt.data(), fixed_hdr, fixed_hdr_sz);
    if (payload_sz && payload) memcpy(pkt.data() + fixed_hdr_sz, payload, payload_sz);
    auto *hdr = reinterpret_cast<hwgl_msg *>(pkt.data());
    hdr->size = uint32_t(total);
    hdr->magic = HWGL_MAGIC;
    hdr->op = op;
    hdr->flags = uint16_t(HWGL_FLAG_REPLY | extra_flags);
    hdr->seq = seq;
    return hwgpu_write_all(chan, generation, 0, pkt.data(), pkt.size()) != 0;
}

/* Custom Wire Helpers */

static bool read_wire_ptr_blob(Reader &r, const void *&out_ptr, std::vector<uint8_t> &scratch,
                               bool allow_offset = true) {
    uint32_t tag = 0;
    if (!r.read(tag)) return false;
    if (tag == HWGL_PTR_NULL) {
        out_ptr = nullptr;
        return true;
    }
    if (tag == HWGL_PTR_OFFSET) {
        if (!allow_offset) return false;
        uint64_t off = 0;
        if (!r.read(off)) return false;
        out_ptr = reinterpret_cast<const void *>(uintptr_t(off));
        return true;
    }
    if (tag > (32u << 20)) return false;
    const uint8_t *vp = r.view(align4(tag));
    if (!vp) return false;
    if (tag == 0u) {
        out_ptr = scratch.data(); /* valid empty buffer rather than null when non-null pointer was sent */
        scratch.resize(0);
    } else {
        out_ptr = vp;
    }
    return true;
}

static bool read_string_array(Reader &r, int32_t count, std::vector<std::string> &strs,
                              std::vector<const GLchar *> &ptrs, std::vector<GLint> &lens) {
    if (count < 0 || count > 65536) return false;
    strs.resize(size_t(count));
    ptrs.resize(size_t(count));
    lens.resize(size_t(count));
    for (int32_t i = 0; i < count; i++) {
        uint32_t slen = 0;
        if (!r.read(slen)) return false;
        if (slen == HWGL_PTR_NULL) {
            ptrs[size_t(i)] = "";
            lens[size_t(i)] = 0;
            continue;
        }
        if (slen > (16u << 20)) return false;
        const uint8_t *sp = r.view(align4(slen));
        if (!sp) return false;
        strs[size_t(i)].assign(reinterpret_cast<const char *>(sp), slen);
        ptrs[size_t(i)] = strs[size_t(i)].c_str();
        lens[size_t(i)] = GLint(slen);
    }
    return true;
}

static uint32_t uniform_type_components(GLenum type) {
    switch (type) {
        case GL_FLOAT_VEC2: case GL_INT_VEC2: case GL_UNSIGNED_INT_VEC2: case GL_BOOL_VEC2:
        case GL_DOUBLE_VEC2: case GL_INT64_VEC2_ARB: case GL_UNSIGNED_INT64_VEC2_ARB:
            return 2u;
        case GL_FLOAT_VEC3: case GL_INT_VEC3: case GL_UNSIGNED_INT_VEC3: case GL_BOOL_VEC3:
        case GL_DOUBLE_VEC3: case GL_INT64_VEC3_ARB: case GL_UNSIGNED_INT64_VEC3_ARB:
            return 3u;
        case GL_FLOAT_VEC4: case GL_INT_VEC4: case GL_UNSIGNED_INT_VEC4: case GL_BOOL_VEC4:
        case GL_DOUBLE_VEC4: case GL_INT64_VEC4_ARB: case GL_UNSIGNED_INT64_VEC4_ARB:
        case GL_FLOAT_MAT2: case GL_DOUBLE_MAT2:
            return 4u;
        case GL_FLOAT_MAT2x3: case GL_FLOAT_MAT3x2:
        case GL_DOUBLE_MAT2x3: case GL_DOUBLE_MAT3x2:
            return 6u;
        case GL_FLOAT_MAT2x4: case GL_FLOAT_MAT4x2:
        case GL_DOUBLE_MAT2x4: case GL_DOUBLE_MAT4x2:
            return 8u;
        case GL_FLOAT_MAT3: case GL_DOUBLE_MAT3:
            return 9u;
        case GL_FLOAT_MAT3x4: case GL_FLOAT_MAT4x3:
        case GL_DOUBLE_MAT3x4: case GL_DOUBLE_MAT4x3:
            return 12u;
        case GL_FLOAT_MAT4: case GL_DOUBLE_MAT4:
            return 16u;
        default:
            return 1u;
    }
}

static uint32_t query_uniform_components(void *const *procs, GLuint program, GLint location) {
    if (location < 0) return 0u;
    auto p_getProgiv = reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint *)>(procs[HWGL_FN_GetProgramiv]);
    auto p_getActive = reinterpret_cast<void (APIENTRY *)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *)>(
        procs[HWGL_FN_GetActiveUniform]);
    auto p_getLoc = reinterpret_cast<GLint (APIENTRY *)(GLuint, const GLchar *)>(procs[HWGL_FN_GetUniformLocation]);
    if (!p_getProgiv || !p_getActive || !p_getLoc) return 1u;
    GLint active = 0, max_len = 0;
    p_getProgiv(program, GL_ACTIVE_UNIFORMS, &active);
    p_getProgiv(program, GL_ACTIVE_UNIFORM_MAX_LENGTH, &max_len);
    if (active <= 0 || max_len <= 0 || max_len > 4096) return 1u;
    std::vector<char> name(size_t(max_len) + 32u, 0);
    for (GLint i = 0; i < active; i++) {
        GLsizei len = 0;
        GLint size = 0;
        GLenum type = 0;
        p_getActive(program, GLuint(i), max_len, &len, &size, &type, name.data());
        if (len <= 0) continue;
        name[size_t(len)] = '\0';
        GLint base_loc = p_getLoc(program, name.data());
        if (base_loc == location) return uniform_type_components(type);
        if (size > 1 && base_loc >= 0 && location >= base_loc && location < base_loc + size) {
            return uniform_type_components(type);
        }
        if (size > 1) {
            /* Some drivers return array names ending with "[0]"; strip and probe if needed */
            std::string base(name.data(), size_t(len));
            if (base.size() >= 3 && base.compare(base.size() - 3, 3, "[0]") == 0) base.resize(base.size() - 3);
            for (GLint elem = 1; elem < size; elem++) {
                std::string ename = base + "[" + std::to_string(elem) + "]";
                if (p_getLoc(program, ename.c_str()) == location) return uniform_type_components(type);
            }
        }
    }
    return 1u;
}

static bool query_tex_dims_level(void *const *procs, bool dsa, bool ext_tex, bool multi_ext,
                                 GLenum texunit, GLuint texture, GLenum target, GLint level,
                                 int32_t &w, int32_t &h, int32_t &d, int32_t &comp_size) {
    w = h = d = 0;
    comp_size = 0;
    if (dsa) {
        auto fn = reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLint *)>(
            procs[HWGL_FN_GetTextureLevelParameteriv]);
        if (!fn) return false;
        fn(texture, level, GL_TEXTURE_WIDTH, &w);
        fn(texture, level, GL_TEXTURE_HEIGHT, &h);
        fn(texture, level, GL_TEXTURE_DEPTH, &d);
        fn(texture, level, GL_TEXTURE_COMPRESSED_IMAGE_SIZE, &comp_size);
        return true;
    }
    if (ext_tex) {
        auto fn = reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLenum, GLint *)>(
            procs[HWGL_FN_GetTextureLevelParameterivEXT]);
        if (fn) {
            fn(texture, target, level, GL_TEXTURE_WIDTH, &w);
            fn(texture, target, level, GL_TEXTURE_HEIGHT, &h);
            fn(texture, target, level, GL_TEXTURE_DEPTH, &d);
            fn(texture, target, level, GL_TEXTURE_COMPRESSED_IMAGE_SIZE, &comp_size);
            return true;
        }
        return false;
    }
    if (multi_ext) {
        auto fn = reinterpret_cast<void (APIENTRY *)(GLenum, GLenum, GLint, GLenum, GLint *)>(
            procs[HWGL_FN_GetMultiTexLevelParameterivEXT]);
        if (fn) {
            fn(texunit, target, level, GL_TEXTURE_WIDTH, &w);
            fn(texunit, target, level, GL_TEXTURE_HEIGHT, &h);
            fn(texunit, target, level, GL_TEXTURE_DEPTH, &d);
            fn(texunit, target, level, GL_TEXTURE_COMPRESSED_IMAGE_SIZE, &comp_size);
            return true;
        }
        return false;
    }
    auto fn = reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLenum, GLint *)>(
        procs[HWGL_FN_GetTexLevelParameteriv]);
    if (!fn) return false;
    fn(target, level, GL_TEXTURE_WIDTH, &w);
    fn(target, level, GL_TEXTURE_HEIGHT, &h);
    fn(target, level, GL_TEXTURE_DEPTH, &d);
    fn(target, level, GL_TEXTURE_COMPRESSED_IMAGE_SIZE, &comp_size);
    return true;
}

static bool handle_info_string_query(void *fn_ptr, uint32_t arg_mode, Reader &r, Writer &out) {
    /* arg_mode:
     *  0 = (u32 obj, i32 bufSize) -> GetShaderInfoLog/GetProgramInfoLog/GetShaderSource/GetProgramPipelineInfoLog/GetInfoLogARB
     *  1 = (u32 identifier, u32 name, i32 bufSize) -> GetObjectLabel/GetObjectLabelEXT
     *  2 = (u32 sync_id, i32 bufSize) -> GetObjectPtrLabel (handled cleanly below)
     *  3 = (u32 program, u32 iface, u32 index, i32 bufSize) -> GetProgramResourceName
     *  4 = (u32 program, u32 shadertype, u32 index, i32 bufSize) -> GetActiveSubroutineUniformName / GetActiveSubroutineName
     *  5 = (u32 program, u32 uniformIndex, i32 bufSize) -> GetActiveUniformName / GetActiveUniformBlockName
     */
    uint32_t a0 = 0, a1 = 0, a2 = 0, want_len = 0, want_str = 0;
    int32_t buf_size = 0;
    if (!r.read(a0)) return false;
    if (arg_mode == 1 || arg_mode == 5 || arg_mode == 3 || arg_mode == 4) {
        if (!r.read(a1)) return false;
    }
    if (arg_mode == 3 || arg_mode == 4) {
        if (!r.read(a2)) return false;
    }
    if (!r.read(buf_size) || !r.read(want_len) || !r.read(want_str)) return false;
    if (buf_size < 0 || buf_size > (16 << 20)) buf_size = 0;

    GLsizei actual_len = 0;
    std::vector<char> tmp(want_str && buf_size > 0 ? size_t(buf_size) : 0u, '\0');
    GLsizei *plen = want_len ? &actual_len : nullptr;
    char *pstr = (want_str && buf_size > 0) ? tmp.data() : nullptr;

    if (fn_ptr) {
        if (arg_mode == 0) {
            using fn_t = void (APIENTRY *)(GLuint, GLsizei, GLsizei *, GLchar *);
            reinterpret_cast<fn_t>(fn_ptr)(a0, buf_size, plen, pstr);
        } else if (arg_mode == 1) {
            using fn_t = void (APIENTRY *)(GLenum, GLuint, GLsizei, GLsizei *, GLchar *);
            reinterpret_cast<fn_t>(fn_ptr)(a0, a1, buf_size, plen, pstr);
        } else if (arg_mode == 3 || arg_mode == 4) {
            using fn_t = void (APIENTRY *)(GLuint, GLenum, GLuint, GLsizei, GLsizei *, GLchar *);
            reinterpret_cast<fn_t>(fn_ptr)(a0, a1, a2, buf_size, plen, pstr);
        } else if (arg_mode == 5) {
            using fn_t = void (APIENTRY *)(GLuint, GLuint, GLsizei, GLsizei *, GLchar *);
            reinterpret_cast<fn_t>(fn_ptr)(a0, a1, buf_size, plen, pstr);
        }
    }

    uint32_t write_bytes = 0;
    if (want_str && buf_size > 0) {
        size_t n = strnlen(tmp.data(), size_t(buf_size) - 1u);
        write_bytes = uint32_t(n + 1u);
    }
    out.write(int32_t(actual_len));
    out.write(write_bytes);
    if (write_bytes) out.put(tmp.data(), write_bytes);
    return true;
}

static uint32_t dynamic_get_count(void *const *procs, GLenum pname) {
    auto p_getIntegerv = reinterpret_cast<void (APIENTRY *)(GLenum, GLint *)>(procs[HWGL_FN_GetIntegerv]);
    if (p_getIntegerv) {
        if (pname == GL_COMPRESSED_TEXTURE_FORMATS) {
            GLint n = 0;
            p_getIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &n);
            return n > 0 && n < 4096 ? uint32_t(n) : 0u;
        }
        if (pname == GL_PROGRAM_BINARY_FORMATS) {
            GLint n = 0;
            p_getIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &n);
            return n > 0 && n < 4096 ? uint32_t(n) : 0u;
        }
        if (pname == GL_SHADER_BINARY_FORMATS) {
            GLint n = 0;
            p_getIntegerv(GL_NUM_SHADER_BINARY_FORMATS, &n);
            return n > 0 && n < 4096 ? uint32_t(n) : 0u;
        }
    }
    return hwgl_pname_count(pname);
}

static bool hwgl_host_custom_call(HwGlHostCtx *ctx, void *const *procs, uint32_t func_id,
                                  Reader &r, Writer &out, uint64_t &ret_bits, bool &want_reply) {
    void *fn_ptr = procs[func_id];
    switch (func_id) {
        /* ------------------------------------------------------------------ */
        /* Flush / Finish / Error / Sync                                      */
        /* ------------------------------------------------------------------ */
        case HWGL_FN_Flush:
            ctx->diag_flush_calls++;
            if (g_drv.drv && g_drv.drv->ops->on_context_flush)
                g_drv.drv->ops->on_context_flush(g_drv.drv, ctx->drv_ctx);
            if (fn_ptr && !(g_drv.drv && g_drv.drv->ops->defer_explicit_flush &&
                            g_drv.drv->ops->defer_explicit_flush(g_drv.drv, ctx->drv_ctx)))
                reinterpret_cast<void (APIENTRY *)(void)>(fn_ptr)();
            return true;

        case HWGL_FN_Finish:
            ctx->diag_finish_calls++;
            if (g_drv.drv && g_drv.drv->ops->on_context_flush)
                g_drv.drv->ops->on_context_flush(g_drv.drv, ctx->drv_ctx);
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(void)>(fn_ptr)();
            want_reply = true;
            return true;

        case HWGL_FN_GetError: {
            want_reply = true;
            if (fn_ptr) ret_bits = reinterpret_cast<GLenum (APIENTRY *)(void)>(fn_ptr)();
            return true;
        }

        case HWGL_FN_FenceSync: {
            uint32_t cond = 0, flags = 0;
            if (!r.read(cond) || !r.read(flags)) return false;
            want_reply = true;
            if (fn_ptr) {
                GLsync s = reinterpret_cast<GLsync (APIENTRY *)(GLenum, GLbitfield)>(fn_ptr)(cond, flags);
                ret_bits = ctx->alloc_sync(s);
            }
            return true;
        }

        case HWGL_FN_IsSync: {
            uint32_t sid = 0;
            if (!r.read(sid)) return false;
            want_reply = true;
            GLsync s = ctx->lookup_sync(sid);
            if (fn_ptr && s) ret_bits = reinterpret_cast<GLboolean (APIENTRY *)(GLsync)>(fn_ptr)(s);
            return true;
        }

        case HWGL_FN_DeleteSync: {
            uint32_t sid = 0;
            if (!r.read(sid)) return false;
            GLsync s = ctx->lookup_sync(sid);
            ctx->erase_sync(sid);
            if (fn_ptr && s) reinterpret_cast<void (APIENTRY *)(GLsync)>(fn_ptr)(s);
            return true;
        }

        case HWGL_FN_ClientWaitSync: {
            ctx->diag_client_wait_calls++;
            uint32_t sid = 0, flags = 0;
            uint64_t timeout = 0;
            if (!r.read(sid) || !r.read(flags) || !r.read(timeout)) return false;
            want_reply = true;
            if (g_drv.drv && g_drv.drv->ops->on_context_flush)
                g_drv.drv->ops->on_context_flush(g_drv.drv, ctx->drv_ctx);
            GLsync s = ctx->lookup_sync(sid);
            if (fn_ptr && s) {
                ret_bits = reinterpret_cast<GLenum (APIENTRY *)(GLsync, GLbitfield, GLuint64)>(fn_ptr)(
                    s, flags, timeout);
            } else {
                ret_bits = GL_WAIT_FAILED;
            }
            return true;
        }

        case HWGL_FN_WaitSync: {
            ctx->diag_wait_calls++;
            uint32_t sid = 0, flags = 0;
            uint64_t timeout = 0;
            if (!r.read(sid) || !r.read(flags) || !r.read(timeout)) return false;
            if (g_drv.drv && g_drv.drv->ops->on_context_flush)
                g_drv.drv->ops->on_context_flush(g_drv.drv, ctx->drv_ctx);
            GLsync s = ctx->lookup_sync(sid);
            if (fn_ptr && s) {
                reinterpret_cast<void (APIENTRY *)(GLsync, GLbitfield, GLuint64)>(fn_ptr)(s, flags, timeout);
            }
            return true;
        }

        case HWGL_FN_GetSynciv: {
            uint32_t sid = 0, pname = 0, want_len = 0, want_vals = 0;
            int32_t buf_size = 0;
            if (!r.read(sid) || !r.read(pname) || !r.read(buf_size) ||
                !r.read(want_len) || !r.read(want_vals)) return false;
            want_reply = true;
            if (buf_size < 0 || buf_size > 1024) buf_size = 0;
            GLsync s = ctx->lookup_sync(sid);
            GLsizei actual_len = 0;
            std::vector<GLint> vals(want_vals && buf_size > 0 ? size_t(buf_size) : 0u, 0);
            if (fn_ptr && s) {
                reinterpret_cast<void (APIENTRY *)(GLsync, GLenum, GLsizei, GLsizei *, GLint *)>(fn_ptr)(
                    s, pname, buf_size, want_len ? &actual_len : nullptr,
                    (want_vals && buf_size > 0) ? vals.data() : nullptr);
            }
            uint32_t cnt = (want_vals && buf_size > 0)
                               ? uint32_t(std::min<int32_t>(std::max<int32_t>(actual_len, 1), buf_size))
                               : 0u;
            out.write(int32_t(actual_len));
            out.write(cnt);
            if (cnt) out.put(vals.data(), cnt * sizeof(GLint));
            return true;
        }

        /* ------------------------------------------------------------------ */
        /* Immutable & program strings                                        */
        /* ------------------------------------------------------------------ */
        case HWGL_FN_GetString: {
            uint32_t pname = 0;
            if (!r.read(pname)) return false;
            want_reply = true;
            const GLubyte *s = fn_ptr ? reinterpret_cast<const GLubyte *(APIENTRY *)(GLenum)>(fn_ptr)(pname) : nullptr;
            if (!s) {
                out.write(uint32_t(0u));
            } else {
                const char *cs = reinterpret_cast<const char *>(s);
                uint32_t len = uint32_t(strlen(cs)) + 1u;
                out.write(len);
                out.put(cs, len);
            }
            return true;
        }

        case HWGL_FN_GetStringi: {
            uint32_t pname = 0, index = 0;
            if (!r.read(pname) || !r.read(index)) return false;
            want_reply = true;
            const GLubyte *s =
                fn_ptr ? reinterpret_cast<const GLubyte *(APIENTRY *)(GLenum, GLuint)>(fn_ptr)(pname, index) : nullptr;
            if (!s) {
                out.write(uint32_t(0u));
            } else {
                const char *cs = reinterpret_cast<const char *>(s);
                uint32_t len = uint32_t(strlen(cs)) + 1u;
                out.write(len);
                out.put(cs, len);
            }
            return true;
        }

        case HWGL_FN_GetProgramStringARB: {
            uint32_t target = 0, pname = 0, want_s = 0;
            if (!r.read(target) || !r.read(pname) || !r.read(want_s)) return false;
            want_reply = true;
            GLint len = 0;
            auto p_getiv = reinterpret_cast<void (APIENTRY *)(GLenum, GLenum, GLint *)>(
                procs[HWGL_FN_GetProgramivARB]);
            if (p_getiv) p_getiv(target, GL_PROGRAM_LENGTH_ARB, &len);
            if (len < 0 || len > (4 << 20)) len = 0;
            std::vector<uint8_t> buf(want_s && len > 0 ? size_t(len) : 0u, 0u);
            if (fn_ptr && want_s && len > 0)
                reinterpret_cast<void (APIENTRY *)(GLenum, GLenum, GLvoid *)>(fn_ptr)(target, pname, buf.data());
            uint32_t bytes = want_s ? uint32_t(len) : 0u;
            out.write(bytes);
            if (bytes) out.put(buf.data(), bytes);
            return true;
        }

        case HWGL_FN_GetProgramStringNV: {
            uint32_t id = 0, pname = 0, want_s = 0;
            if (!r.read(id) || !r.read(pname) || !r.read(want_s)) return false;
            want_reply = true;
            GLint len = 0;
            auto p_getiv = reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint *)>(
                procs[HWGL_FN_GetProgramivNV]);
            if (p_getiv) p_getiv(id, GL_PROGRAM_LENGTH_NV, &len);
            if (len < 0 || len > (4 << 20)) len = 0;
            std::vector<GLubyte> buf(want_s && len > 0 ? size_t(len) : 0u, 0u);
            if (fn_ptr && want_s && len > 0)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLubyte *)>(fn_ptr)(id, pname, buf.data());
            uint32_t bytes = want_s ? uint32_t(len) : 0u;
            out.write(bytes);
            if (bytes) out.put(buf.data(), bytes);
            return true;
        }

        case HWGL_FN_GetNamedProgramStringEXT: {
            uint32_t prog = 0, target = 0, pname = 0, want_s = 0;
            if (!r.read(prog) || !r.read(target) || !r.read(pname) || !r.read(want_s)) return false;
            want_reply = true;
            GLint len = 0;
            auto p_getiv = reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLenum, GLint *)>(
                procs[HWGL_FN_GetNamedProgramivEXT]);
            if (p_getiv) p_getiv(prog, target, GL_PROGRAM_LENGTH_ARB, &len);
            if (len < 0 || len > (4 << 20)) len = 0;
            std::vector<uint8_t> buf(want_s && len > 0 ? size_t(len) : 0u, 0u);
            if (fn_ptr && want_s && len > 0)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLenum, GLvoid *)>(fn_ptr)(
                    prog, target, pname, buf.data());
            uint32_t bytes = want_s ? uint32_t(len) : 0u;
            out.write(bytes);
            if (bytes) out.put(buf.data(), bytes);
            return true;
        }

        /* ------------------------------------------------------------------ */
        /* PixelStore & Uploads                                               */
        /* ------------------------------------------------------------------ */
        case HWGL_FN_PixelStorei: {
            uint32_t pname = 0;
            int32_t param = 0;
            if (!r.read(pname) || !r.read(param)) return false;
            hwgl_pixel_store_set(&ctx->unpack, &ctx->pack, pname, param);
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLenum, GLint)>(fn_ptr)(pname, param);
            return true;
        }

        case HWGL_FN_PixelStoref: {
            uint32_t pname = 0;
            float param = 0.0f;
            if (!r.read(pname) || !r.read(param)) return false;
            hwgl_pixel_store_set(&ctx->unpack, &ctx->pack, pname, int32_t(param));
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLenum, GLfloat)>(fn_ptr)(pname, param);
            return true;
        }

        case HWGL_FN_Bitmap: {
            int32_t w = 0, h = 0;
            float xo = 0, yo = 0, xm = 0, ym = 0;
            if (!r.read(w) || !r.read(h) || !r.read(xo) || !r.read(yo) || !r.read(xm) || !r.read(ym))
                return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                reinterpret_cast<void (APIENTRY *)(GLsizei, GLsizei, GLfloat, GLfloat, GLfloat, GLfloat, const GLubyte *)>(
                    fn_ptr)(w, h, xo, yo, xm, ym, reinterpret_cast<const GLubyte *>(ptr));
            }
            return true;
        }

        case HWGL_FN_DrawPixels: {
            int32_t w = 0, h = 0;
            uint32_t fmt = 0, typ = 0;
            if (!r.read(w) || !r.read(h) || !r.read(fmt) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)>(fn_ptr)(
                    w, h, fmt, typ, ptr);
            return true;
        }

        case HWGL_FN_PolygonStipple: {
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(const GLubyte *)>(fn_ptr)(
                reinterpret_cast<const GLubyte *>(ptr));
            return true;
        }

        case HWGL_FN_TexImage1D:
        case HWGL_FN_TexImage2D:
        case HWGL_FN_TexImage3D: {
            uint32_t target = 0, fmt = 0, typ = 0;
            int32_t level = 0, intfmt = 0, w = 0, h = 1, d = 1, border = 0;
            if (!r.read(target) || !r.read(level) || !r.read(intfmt) || !r.read(w)) return false;
            if (func_id != HWGL_FN_TexImage1D && !r.read(h)) return false;
            if (func_id == HWGL_FN_TexImage3D && !r.read(d)) return false;
            if (!r.read(border) || !r.read(fmt) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (func_id == HWGL_FN_TexImage1D) {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(target, level, intfmt, w, border, fmt, typ, ptr);
                } else if (func_id == HWGL_FN_TexImage2D) {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(target, level, intfmt, w, h, border, fmt, typ, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(target, level, intfmt, w, h, d, border, fmt, typ, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_TexSubImage1D:
        case HWGL_FN_TexSubImage2D:
        case HWGL_FN_TexSubImage3D: {
            uint32_t target = 0, fmt = 0, typ = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 1, d = 1;
            if (!r.read(target) || !r.read(level) || !r.read(xo)) return false;
            if (func_id != HWGL_FN_TexSubImage1D && !r.read(yo)) return false;
            if (func_id == HWGL_FN_TexSubImage3D && !r.read(zo)) return false;
            if (!r.read(w)) return false;
            if (func_id != HWGL_FN_TexSubImage1D && !r.read(h)) return false;
            if (func_id == HWGL_FN_TexSubImage3D && !r.read(d)) return false;
            if (!r.read(fmt) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (func_id == HWGL_FN_TexSubImage1D) {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(target, level, xo, w, fmt, typ, ptr);
                } else if (func_id == HWGL_FN_TexSubImage2D) {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(target, level, xo, yo, w, h, fmt, typ, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(target, level, xo, yo, zo, w, h, d, fmt, typ, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_TextureSubImage1D:
        case HWGL_FN_TextureSubImage2D:
        case HWGL_FN_TextureSubImage3D: {
            uint32_t tex = 0, fmt = 0, typ = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 1, d = 1;
            if (!r.read(tex) || !r.read(level) || !r.read(xo)) return false;
            if (func_id != HWGL_FN_TextureSubImage1D && !r.read(yo)) return false;
            if (func_id == HWGL_FN_TextureSubImage3D && !r.read(zo)) return false;
            if (!r.read(w)) return false;
            if (func_id != HWGL_FN_TextureSubImage1D && !r.read(h)) return false;
            if (func_id == HWGL_FN_TextureSubImage3D && !r.read(d)) return false;
            if (!r.read(fmt) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (func_id == HWGL_FN_TextureSubImage1D) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(tex, level, xo, w, fmt, typ, ptr);
                } else if (func_id == HWGL_FN_TextureSubImage2D) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(tex, level, xo, yo, w, h, fmt, typ, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(tex, level, xo, yo, zo, w, h, d, fmt, typ, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_TextureImage1DEXT:
        case HWGL_FN_TextureImage2DEXT:
        case HWGL_FN_TextureImage3DEXT:
        case HWGL_FN_MultiTexImage1DEXT:
        case HWGL_FN_MultiTexImage2DEXT:
        case HWGL_FN_MultiTexImage3DEXT: {
            uint32_t obj = 0, target = 0, fmt = 0, typ = 0;
            int32_t level = 0, intfmt = 0, w = 0, h = 1, d = 1, border = 0;
            if (!r.read(obj) || !r.read(target) || !r.read(level) || !r.read(intfmt) || !r.read(w)) return false;
            bool is_2d = (func_id == HWGL_FN_TextureImage2DEXT || func_id == HWGL_FN_MultiTexImage2DEXT);
            bool is_3d = (func_id == HWGL_FN_TextureImage3DEXT || func_id == HWGL_FN_MultiTexImage3DEXT);
            if ((is_2d || is_3d) && !r.read(h)) return false;
            if (is_3d && !r.read(d)) return false;
            if (!r.read(border) || !r.read(fmt) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (is_3d) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(obj, target, level, intfmt, w, h, d, border, fmt, typ, ptr);
                } else if (is_2d) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(obj, target, level, intfmt, w, h, border, fmt, typ, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(obj, target, level, intfmt, w, border, fmt, typ, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_TextureSubImage1DEXT:
        case HWGL_FN_TextureSubImage2DEXT:
        case HWGL_FN_TextureSubImage3DEXT:
        case HWGL_FN_MultiTexSubImage1DEXT:
        case HWGL_FN_MultiTexSubImage2DEXT:
        case HWGL_FN_MultiTexSubImage3DEXT: {
            uint32_t obj = 0, target = 0, fmt = 0, typ = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 1, d = 1;
            if (!r.read(obj) || !r.read(target) || !r.read(level) || !r.read(xo)) return false;
            bool is_2d = (func_id == HWGL_FN_TextureSubImage2DEXT || func_id == HWGL_FN_MultiTexSubImage2DEXT);
            bool is_3d = (func_id == HWGL_FN_TextureSubImage3DEXT || func_id == HWGL_FN_MultiTexSubImage3DEXT);
            if ((is_2d || is_3d) && !r.read(yo)) return false;
            if (is_3d && !r.read(zo)) return false;
            if (!r.read(w)) return false;
            if ((is_2d || is_3d) && !r.read(h)) return false;
            if (is_3d && !r.read(d)) return false;
            if (!r.read(fmt) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (is_3d) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(obj, target, level, xo, yo, zo, w, h, d, fmt, typ, ptr);
                } else if (is_2d) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(obj, target, level, xo, yo, w, h, fmt, typ, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(obj, target, level, xo, w, fmt, typ, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_CompressedTexImage1D:
        case HWGL_FN_CompressedTexImage2D:
        case HWGL_FN_CompressedTexImage3D: {
            uint32_t target = 0, intfmt = 0;
            int32_t level = 0, w = 0, h = 1, d = 1, border = 0, img_sz = 0;
            if (!r.read(target) || !r.read(level) || !r.read(intfmt) || !r.read(w)) return false;
            if (func_id != HWGL_FN_CompressedTexImage1D && !r.read(h)) return false;
            if (func_id == HWGL_FN_CompressedTexImage3D && !r.read(d)) return false;
            if (!r.read(border) || !r.read(img_sz)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (func_id == HWGL_FN_CompressedTexImage1D) {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLenum, GLsizei, GLint, GLsizei, const GLvoid *)>(
                        fn_ptr)(target, level, intfmt, w, border, img_sz, ptr);
                } else if (func_id == HWGL_FN_CompressedTexImage2D) {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const GLvoid *)>(
                        fn_ptr)(target, level, intfmt, w, h, border, img_sz, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLsizei, GLint, GLsizei, const GLvoid *)>(
                        fn_ptr)(target, level, intfmt, w, h, d, border, img_sz, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_CompressedTexSubImage1D:
        case HWGL_FN_CompressedTexSubImage2D:
        case HWGL_FN_CompressedTexSubImage3D: {
            uint32_t target = 0, fmt = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 1, d = 1, img_sz = 0;
            if (!r.read(target) || !r.read(level) || !r.read(xo)) return false;
            if (func_id != HWGL_FN_CompressedTexSubImage1D && !r.read(yo)) return false;
            if (func_id == HWGL_FN_CompressedTexSubImage3D && !r.read(zo)) return false;
            if (!r.read(w)) return false;
            if (func_id != HWGL_FN_CompressedTexSubImage1D && !r.read(h)) return false;
            if (func_id == HWGL_FN_CompressedTexSubImage3D && !r.read(d)) return false;
            if (!r.read(fmt) || !r.read(img_sz)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (func_id == HWGL_FN_CompressedTexSubImage1D) {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(target, level, xo, w, fmt, img_sz, ptr);
                } else if (func_id == HWGL_FN_CompressedTexSubImage2D) {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(target, level, xo, yo, w, h, fmt, img_sz, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(target, level, xo, yo, zo, w, h, d, fmt, img_sz, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_CompressedTextureSubImage1D:
        case HWGL_FN_CompressedTextureSubImage2D:
        case HWGL_FN_CompressedTextureSubImage3D: {
            uint32_t tex = 0, fmt = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 1, d = 1, img_sz = 0;
            if (!r.read(tex) || !r.read(level) || !r.read(xo)) return false;
            if (func_id != HWGL_FN_CompressedTextureSubImage1D && !r.read(yo)) return false;
            if (func_id == HWGL_FN_CompressedTextureSubImage3D && !r.read(zo)) return false;
            if (!r.read(w)) return false;
            if (func_id != HWGL_FN_CompressedTextureSubImage1D && !r.read(h)) return false;
            if (func_id == HWGL_FN_CompressedTextureSubImage3D && !r.read(d)) return false;
            if (!r.read(fmt) || !r.read(img_sz)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (func_id == HWGL_FN_CompressedTextureSubImage1D) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(tex, level, xo, w, fmt, img_sz, ptr);
                } else if (func_id == HWGL_FN_CompressedTextureSubImage2D) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(tex, level, xo, yo, w, h, fmt, img_sz, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(tex, level, xo, yo, zo, w, h, d, fmt, img_sz, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_CompressedTextureImage1DEXT:
        case HWGL_FN_CompressedTextureImage2DEXT:
        case HWGL_FN_CompressedTextureImage3DEXT:
        case HWGL_FN_CompressedMultiTexImage1DEXT:
        case HWGL_FN_CompressedMultiTexImage2DEXT:
        case HWGL_FN_CompressedMultiTexImage3DEXT: {
            uint32_t obj = 0, target = 0, intfmt = 0;
            int32_t level = 0, w = 0, h = 1, d = 1, border = 0, img_sz = 0;
            if (!r.read(obj) || !r.read(target) || !r.read(level) || !r.read(intfmt) || !r.read(w)) return false;
            bool is_2d = (func_id == HWGL_FN_CompressedTextureImage2DEXT || func_id == HWGL_FN_CompressedMultiTexImage2DEXT);
            bool is_3d = (func_id == HWGL_FN_CompressedTextureImage3DEXT || func_id == HWGL_FN_CompressedMultiTexImage3DEXT);
            if ((is_2d || is_3d) && !r.read(h)) return false;
            if (is_3d && !r.read(d)) return false;
            if (!r.read(border) || !r.read(img_sz)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (is_3d) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLenum, GLsizei, GLsizei, GLsizei, GLint, GLsizei, const GLvoid *)>(
                        fn_ptr)(obj, target, level, intfmt, w, h, d, border, img_sz, ptr);
                } else if (is_2d) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const GLvoid *)>(
                        fn_ptr)(obj, target, level, intfmt, w, h, border, img_sz, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLenum, GLsizei, GLint, GLsizei, const GLvoid *)>(
                        fn_ptr)(obj, target, level, intfmt, w, border, img_sz, ptr);
                }
            }
            return true;
        }

        case HWGL_FN_CompressedTextureSubImage1DEXT:
        case HWGL_FN_CompressedTextureSubImage2DEXT:
        case HWGL_FN_CompressedTextureSubImage3DEXT:
        case HWGL_FN_CompressedMultiTexSubImage1DEXT:
        case HWGL_FN_CompressedMultiTexSubImage2DEXT:
        case HWGL_FN_CompressedMultiTexSubImage3DEXT: {
            uint32_t obj = 0, target = 0, fmt = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 1, d = 1, img_sz = 0;
            if (!r.read(obj) || !r.read(target) || !r.read(level) || !r.read(xo)) return false;
            bool is_2d = (func_id == HWGL_FN_CompressedTextureSubImage2DEXT || func_id == HWGL_FN_CompressedMultiTexSubImage2DEXT);
            bool is_3d = (func_id == HWGL_FN_CompressedTextureSubImage3DEXT || func_id == HWGL_FN_CompressedMultiTexSubImage3DEXT);
            if ((is_2d || is_3d) && !r.read(yo)) return false;
            if (is_3d && !r.read(zo)) return false;
            if (!r.read(w)) return false;
            if ((is_2d || is_3d) && !r.read(h)) return false;
            if (is_3d && !r.read(d)) return false;
            if (!r.read(fmt) || !r.read(img_sz)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc)) return false;
            if (fn_ptr) {
                if (is_3d) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(obj, target, level, xo, yo, zo, w, h, d, fmt, img_sz, ptr);
                } else if (is_2d) {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(obj, target, level, xo, yo, w, h, fmt, img_sz, ptr);
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLint, GLsizei, GLenum, GLsizei, const GLvoid *)>(
                        fn_ptr)(obj, target, level, xo, w, fmt, img_sz, ptr);
                }
            }
            return true;
        }

        /* ------------------------------------------------------------------ */
        /* Pixel & Texture Readbacks                                          */
        /* ------------------------------------------------------------------ */
        case HWGL_FN_ReadPixels:
        case HWGL_FN_ReadnPixelsARB: {
            int32_t x = 0, y = 0, w = 0, h = 0, buf_size = 0;
            uint32_t fmt = 0, typ = 0, tag = 0;
            if (!r.read(x) || !r.read(y) || !r.read(w) || !r.read(h) || !r.read(fmt) || !r.read(typ))
                return false;
            if (func_id == HWGL_FN_ReadnPixelsARB && !r.read(buf_size)) return false;
            if (!r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET) {
                uint64_t off = 0;
                if (!r.read(off)) return false;
                if (fn_ptr) {
                    if (func_id == HWGL_FN_ReadPixels) {
                        reinterpret_cast<void (APIENTRY *)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLvoid *)>(
                            fn_ptr)(x, y, w, h, fmt, typ, reinterpret_cast<GLvoid *>(uintptr_t(off)));
                    } else {
                        reinterpret_cast<void (APIENTRY *)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLsizei, GLvoid *)>(
                            fn_ptr)(x, y, w, h, fmt, typ, buf_size, reinterpret_cast<GLvoid *>(uintptr_t(off)));
                    }
                }
                return true;
            }
            want_reply = true;
            if (tag == HWGL_PTR_NULL) { out.write(uint32_t(0u)); return true; }
            uint64_t need = hwgl_pixel_image_bytes(&ctx->pack, 2u, w, h, 1, fmt, typ);
            if (func_id == HWGL_FN_ReadnPixelsARB && buf_size >= 0)
                need = std::min(need, uint64_t(buf_size));
            if (need > (32u << 20)) return false;
            std::vector<uint8_t> pix(size_t(need), 0u);
            if (fn_ptr && need) {
                if (func_id == HWGL_FN_ReadPixels) {
                    reinterpret_cast<void (APIENTRY *)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLvoid *)>(
                        fn_ptr)(x, y, w, h, fmt, typ, pix.data());
                } else {
                    reinterpret_cast<void (APIENTRY *)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLsizei, GLvoid *)>(
                        fn_ptr)(x, y, w, h, fmt, typ, GLsizei(need), pix.data());
                }
            }
            out.write(uint32_t(need));
            if (need) out.put(pix.data(), size_t(need));
            return true;
        }

        case HWGL_FN_GetPolygonStipple:
        case HWGL_FN_GetnPolygonStippleARB: {
            int32_t buf_size = 128;
            uint32_t tag = 0;
            if (func_id == HWGL_FN_GetnPolygonStippleARB && !r.read(buf_size)) return false;
            if (!r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET) {
                uint64_t off = 0;
                if (!r.read(off)) return false;
                if (fn_ptr) {
                    if (func_id == HWGL_FN_GetPolygonStipple)
                        reinterpret_cast<void (APIENTRY *)(GLubyte *)>(fn_ptr)(reinterpret_cast<GLubyte *>(uintptr_t(off)));
                    else
                        reinterpret_cast<void (APIENTRY *)(GLsizei, GLubyte *)>(fn_ptr)(
                            buf_size, reinterpret_cast<GLubyte *>(uintptr_t(off)));
                }
                return true;
            }
            want_reply = true;
            if (tag == HWGL_PTR_NULL) { out.write(uint32_t(0u)); return true; }
            uint32_t bytes = (func_id == HWGL_FN_GetnPolygonStippleARB && buf_size >= 0 && buf_size < 128)
                                 ? uint32_t(buf_size) : 128u;
            std::vector<GLubyte> buf(bytes, 0u);
            if (fn_ptr && bytes) {
                if (func_id == HWGL_FN_GetPolygonStipple)
                    reinterpret_cast<void (APIENTRY *)(GLubyte *)>(fn_ptr)(buf.data());
                else
                    reinterpret_cast<void (APIENTRY *)(GLsizei, GLubyte *)>(fn_ptr)(GLsizei(bytes), buf.data());
            }
            out.write(bytes);
            if (bytes) out.put(buf.data(), bytes);
            return true;
        }

        case HWGL_FN_GetTexImage:
        case HWGL_FN_GetnTexImageARB:
        case HWGL_FN_GetTextureImage:
        case HWGL_FN_GetTextureImageEXT:
        case HWGL_FN_GetMultiTexImageEXT: {
            uint32_t obj = 0, target = 0, fmt = 0, typ = 0, tag = 0;
            int32_t level = 0, buf_size = 0;
            bool is_dsa = (func_id == HWGL_FN_GetTextureImage);
            bool is_ext_dsa = (func_id == HWGL_FN_GetTextureImageEXT);
            bool is_ext_multi = (func_id == HWGL_FN_GetMultiTexImageEXT);
            bool has_bufsz = (func_id == HWGL_FN_GetnTexImageARB || is_dsa);
            if (is_dsa || is_ext_dsa || is_ext_multi) {
                if (!r.read(obj)) return false;
            }
            if (!is_dsa && !r.read(target)) return false;
            if (!r.read(level) || !r.read(fmt) || !r.read(typ)) return false;
            if (has_bufsz && !r.read(buf_size)) return false;
            if (!r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET) {
                uint64_t off = 0;
                if (!r.read(off)) return false;
                GLvoid *p = reinterpret_cast<GLvoid *>(uintptr_t(off));
                if (fn_ptr) {
                    if (func_id == HWGL_FN_GetTexImage)
                        reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLenum, GLenum, GLvoid *)>(fn_ptr)(
                            target, level, fmt, typ, p);
                    else if (func_id == HWGL_FN_GetnTexImageARB)
                        reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLenum, GLenum, GLsizei, GLvoid *)>(fn_ptr)(
                            target, level, fmt, typ, buf_size, p);
                    else if (is_dsa)
                        reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLenum, GLsizei, GLvoid *)>(fn_ptr)(
                            obj, level, fmt, typ, buf_size, p);
                    else
                        reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLenum, GLenum, GLvoid *)>(fn_ptr)(
                            obj, target, level, fmt, typ, p);
                }
                return true;
            }
            want_reply = true;
            if (tag == HWGL_PTR_NULL) { out.write(uint32_t(0u)); return true; }
            int32_t tw = 0, th = 0, td = 0, cs = 0;
            query_tex_dims_level(procs, is_dsa, is_ext_dsa, is_ext_multi, obj, obj, target, level, tw, th, td, cs);
            uint32_t dims = (td > 1) ? 3u : 2u;
            uint64_t need = hwgl_pixel_image_bytes(&ctx->pack, dims, tw, th, td > 0 ? td : 1, fmt, typ);
            if (has_bufsz && buf_size >= 0) need = std::min(need, uint64_t(buf_size));
            if (need > (32u << 20)) return false;
            std::vector<uint8_t> buf(size_t(need), 0u);
            if (fn_ptr && need) {
                if (func_id == HWGL_FN_GetTexImage)
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLenum, GLenum, GLvoid *)>(fn_ptr)(
                        target, level, fmt, typ, buf.data());
                else if (func_id == HWGL_FN_GetnTexImageARB)
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLenum, GLenum, GLsizei, GLvoid *)>(fn_ptr)(
                        target, level, fmt, typ, GLsizei(need), buf.data());
                else if (is_dsa)
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLenum, GLsizei, GLvoid *)>(fn_ptr)(
                        obj, level, fmt, typ, GLsizei(need), buf.data());
                else
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLenum, GLenum, GLvoid *)>(fn_ptr)(
                        obj, target, level, fmt, typ, buf.data());
            }
            out.write(uint32_t(need));
            if (need) out.put(buf.data(), size_t(need));
            return true;
        }

        case HWGL_FN_GetTextureSubImage: {
            uint32_t tex = 0, fmt = 0, typ = 0, tag = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 0, d = 0, buf_size = 0;
            if (!r.read(tex) || !r.read(level) || !r.read(xo) || !r.read(yo) || !r.read(zo) ||
                !r.read(w) || !r.read(h) || !r.read(d) || !r.read(fmt) || !r.read(typ) ||
                !r.read(buf_size) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET) {
                uint64_t off = 0;
                if (!r.read(off)) return false;
                if (fn_ptr)
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, GLsizei, GLvoid *)>(
                        fn_ptr)(tex, level, xo, yo, zo, w, h, d, fmt, typ, buf_size,
                                reinterpret_cast<GLvoid *>(uintptr_t(off)));
                return true;
            }
            want_reply = true;
            if (tag == HWGL_PTR_NULL) { out.write(uint32_t(0u)); return true; }
            uint64_t need = hwgl_pixel_image_bytes(&ctx->pack, d > 1 ? 3u : 2u, w, h, d > 0 ? d : 1, fmt, typ);
            if (buf_size >= 0) need = std::min(need, uint64_t(buf_size));
            if (need > (32u << 20)) return false;
            std::vector<uint8_t> buf(size_t(need), 0u);
            if (fn_ptr && need)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, GLsizei, GLvoid *)>(
                    fn_ptr)(tex, level, xo, yo, zo, w, h, d, fmt, typ, GLsizei(need), buf.data());
            out.write(uint32_t(need));
            if (need) out.put(buf.data(), size_t(need));
            return true;
        }

        case HWGL_FN_GetCompressedTexImage:
        case HWGL_FN_GetnCompressedTexImageARB:
        case HWGL_FN_GetCompressedTextureImage:
        case HWGL_FN_GetCompressedTextureImageEXT:
        case HWGL_FN_GetCompressedMultiTexImageEXT: {
            uint32_t obj = 0, target = 0, tag = 0;
            int32_t level = 0, buf_size = 0;
            bool is_dsa = (func_id == HWGL_FN_GetCompressedTextureImage);
            bool is_ext_dsa = (func_id == HWGL_FN_GetCompressedTextureImageEXT);
            bool is_ext_multi = (func_id == HWGL_FN_GetCompressedMultiTexImageEXT);
            bool has_bufsz = (func_id == HWGL_FN_GetnCompressedTexImageARB || is_dsa);
            if ((is_dsa || is_ext_dsa || is_ext_multi) && !r.read(obj)) return false;
            if (!is_dsa && !r.read(target)) return false;
            if (!r.read(level)) return false;
            if (has_bufsz && !r.read(buf_size)) return false;
            if (!r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET) {
                uint64_t off = 0;
                if (!r.read(off)) return false;
                GLvoid *p = reinterpret_cast<GLvoid *>(uintptr_t(off));
                if (fn_ptr) {
                    if (func_id == HWGL_FN_GetCompressedTexImage)
                        reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLvoid *)>(fn_ptr)(target, level, p);
                    else if (has_bufsz)
                        reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLsizei, GLvoid *)>(fn_ptr)(
                            is_dsa ? obj : target, level, buf_size, p);
                    else
                        reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLvoid *)>(fn_ptr)(
                            obj, target, level, p);
                }
                return true;
            }
            want_reply = true;
            if (tag == HWGL_PTR_NULL) { out.write(uint32_t(0u)); return true; }
            int32_t tw = 0, th = 0, td = 0, cs = 0;
            query_tex_dims_level(procs, is_dsa, is_ext_dsa, is_ext_multi, obj, obj, target, level, tw, th, td, cs);
            uint64_t need = cs > 0 ? uint64_t(cs) : 0ull;
            if (has_bufsz && buf_size >= 0) need = need ? std::min(need, uint64_t(buf_size)) : uint64_t(buf_size);
            if (need > (32u << 20)) return false;
            std::vector<uint8_t> buf(size_t(need), 0u);
            if (fn_ptr && need) {
                if (func_id == HWGL_FN_GetCompressedTexImage)
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLvoid *)>(fn_ptr)(target, level, buf.data());
                else if (func_id == HWGL_FN_GetnCompressedTexImageARB)
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLsizei, GLvoid *)>(fn_ptr)(
                        target, level, GLsizei(need), buf.data());
                else if (is_dsa)
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLsizei, GLvoid *)>(fn_ptr)(
                        obj, level, GLsizei(need), buf.data());
                else
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint, GLvoid *)>(fn_ptr)(
                        obj, target, level, buf.data());
            }
            out.write(uint32_t(need));
            if (need) out.put(buf.data(), size_t(need));
            return true;
        }

        case HWGL_FN_GetCompressedTextureSubImage: {
            uint32_t tex = 0, tag = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 0, d = 0, buf_size = 0;
            if (!r.read(tex) || !r.read(level) || !r.read(xo) || !r.read(yo) || !r.read(zo) ||
                !r.read(w) || !r.read(h) || !r.read(d) || !r.read(buf_size) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET) {
                uint64_t off = 0;
                if (!r.read(off)) return false;
                if (fn_ptr)
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLsizei, GLvoid *)>(
                        fn_ptr)(tex, level, xo, yo, zo, w, h, d, buf_size, reinterpret_cast<GLvoid *>(uintptr_t(off)));
                return true;
            }
            want_reply = true;
            if (tag == HWGL_PTR_NULL || buf_size <= 0 || buf_size > (32 << 20)) {
                out.write(uint32_t(0u));
                return true;
            }
            std::vector<uint8_t> buf(size_t(buf_size), 0u);
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLsizei, GLvoid *)>(
                    fn_ptr)(tex, level, xo, yo, zo, w, h, d, buf_size, buf.data());
            out.write(uint32_t(buf_size));
            out.put(buf.data(), size_t(buf_size));
            return true;
        }

        /* ------------------------------------------------------------------ */
        /* ClearTex / ClearBuffer                                             */
        /* ------------------------------------------------------------------ */
        case HWGL_FN_ClearTexImage:
        case HWGL_FN_ClearTexSubImage: {
            uint32_t tex = 0, fmt = 0, typ = 0;
            int32_t level = 0, xo = 0, yo = 0, zo = 0, w = 0, h = 0, d = 0;
            if (!r.read(tex) || !r.read(level)) return false;
            if (func_id == HWGL_FN_ClearTexSubImage) {
                if (!r.read(xo) || !r.read(yo) || !r.read(zo) || !r.read(w) || !r.read(h) || !r.read(d))
                    return false;
            }
            if (!r.read(fmt) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc, false)) return false;
            if (fn_ptr) {
                if (func_id == HWGL_FN_ClearTexImage)
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLenum, const GLvoid *)>(fn_ptr)(
                        tex, level, fmt, typ, ptr);
                else
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(tex, level, xo, yo, zo, w, h, d, fmt, typ, ptr);
            }
            return true;
        }

        case HWGL_FN_ClearBufferData:
        case HWGL_FN_ClearBufferSubData:
        case HWGL_FN_ClearNamedBufferData:
        case HWGL_FN_ClearNamedBufferDataEXT:
        case HWGL_FN_ClearNamedBufferSubData:
        case HWGL_FN_ClearNamedBufferSubDataEXT: {
            uint32_t obj = 0, intfmt = 0, fmt = 0, typ = 0;
            int64_t off = 0, sz = 0;
            bool is_sub = (func_id == HWGL_FN_ClearBufferSubData || func_id == HWGL_FN_ClearNamedBufferSubData ||
                           func_id == HWGL_FN_ClearNamedBufferSubDataEXT);
            if (!r.read(obj) || !r.read(intfmt)) return false;
            if (is_sub && (!r.read(off) || !r.read(sz))) return false;
            if (!r.read(fmt) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc, false)) return false;
            if (fn_ptr) {
                if (is_sub)
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLintptr, GLsizeiptr, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(obj, intfmt, GLintptr(off), GLsizeiptr(sz), fmt, typ, ptr);
                else
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLenum, GLenum, const GLvoid *)>(
                        fn_ptr)(obj, intfmt, fmt, typ, ptr);
            }
            return true;
        }

        /* ------------------------------------------------------------------ */
        /* Buffers & Maps                                                     */
        /* ------------------------------------------------------------------ */
        case HWGL_FN_BindBuffer: {
            uint32_t target = 0, buf = 0;
            if (!r.read(target) || !r.read(buf)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLenum, GLuint)>(fn_ptr)(target, buf);
            return true;
        }

        case HWGL_FN_BindBufferBase: {
            uint32_t target = 0, index = 0, buf = 0;
            if (!r.read(target) || !r.read(index) || !r.read(buf)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLenum, GLuint, GLuint)>(fn_ptr)(target, index, buf);
            return true;
        }

        case HWGL_FN_BindBufferRange: {
            uint32_t target = 0, index = 0, buf = 0;
            int64_t off = 0, sz = 0;
            if (!r.read(target) || !r.read(index) || !r.read(buf) || !r.read(off) || !r.read(sz)) return false;
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLenum, GLuint, GLuint, GLintptr, GLsizeiptr)>(fn_ptr)(
                    target, index, buf, GLintptr(off), GLsizeiptr(sz));
            return true;
        }

        case HWGL_FN_BindBuffersBase: {
            uint32_t target = 0, first = 0, tag = 0;
            int32_t count = 0;
            if (!r.read(target) || !r.read(first) || !r.read(count) || !r.read(tag)) return false;
            const GLuint *bufs = nullptr;
            if (tag != HWGL_PTR_NULL) {
                if (count < 0 || tag != uint32_t(count) * 4u) return false;
                bufs = reinterpret_cast<const GLuint *>(r.view(align4(tag)));
                if (!bufs && tag) return false;
            }
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLenum, GLuint, GLsizei, const GLuint *)>(fn_ptr)(
                    target, first, count, bufs);
            return true;
        }

        case HWGL_FN_BindBuffersRange: {
            uint32_t target = 0, first = 0, tag = 0;
            int32_t count = 0;
            if (!r.read(target) || !r.read(first) || !r.read(count) || !r.read(tag)) return false;
            std::vector<GLuint> bufs;
            std::vector<GLintptr> offs;
            std::vector<GLsizeiptr> szs;
            bool has = (tag != HWGL_PTR_NULL && count > 0);
            if (has) {
                if (count > 4096) return false;
                bufs.resize(size_t(count));
                offs.resize(size_t(count));
                szs.resize(size_t(count));
                for (int32_t i = 0; i < count; i++) if (!r.read(bufs[size_t(i)])) return false;
                for (int32_t i = 0; i < count; i++) {
                    int64_t v = 0;
                    if (!r.read(v)) return false;
                    offs[size_t(i)] = GLintptr(v);
                }
                for (int32_t i = 0; i < count; i++) {
                    int64_t v = 0;
                    if (!r.read(v)) return false;
                    szs[size_t(i)] = GLsizeiptr(v);
                }
            }
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLenum, GLuint, GLsizei, const GLuint *, const GLintptr *, const GLsizeiptr *)>(
                    fn_ptr)(target, first, count, has ? bufs.data() : nullptr,
                            has ? offs.data() : nullptr, has ? szs.data() : nullptr);
            return true;
        }

        case HWGL_FN_DeleteBuffers: {
            int32_t n = 0;
            uint32_t blen = 0;
            if (!r.read(n) || !r.read(blen)) return false;
            const GLuint *bufs = nullptr;
            if (blen != HWGL_PTR_NULL) {
                if (blen > (4u << 20)) return false;
                bufs = reinterpret_cast<const GLuint *>(r.view(align4(blen)));
                if (!bufs && blen) return false;
            }
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLsizei, const GLuint *)>(fn_ptr)(n, bufs);
            return true;
        }

        case HWGL_FN_GetBufferSubData:
        case HWGL_FN_GetNamedBufferSubData:
        case HWGL_FN_GetNamedBufferSubDataEXT: {
            uint32_t obj = 0, want = 0;
            int64_t off = 0, sz = 0;
            if (!r.read(obj) || !r.read(off) || !r.read(sz) || !r.read(want)) return false;
            want_reply = true;
            if (!want || sz <= 0 || sz > (32ll << 20)) { out.write(uint32_t(0u)); return true; }
            std::vector<uint8_t> buf(size_t(sz), 0u);
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLintptr, GLsizeiptr, GLvoid *)>(fn_ptr)(
                    obj, GLintptr(off), GLsizeiptr(sz), buf.data());
            out.write(uint32_t(sz));
            out.put(buf.data(), size_t(sz));
            return true;
        }

        case HWGL_FN_MapBuffer:
        case HWGL_FN_MapBufferRange:
        case HWGL_FN_MapNamedBuffer:
        case HWGL_FN_MapNamedBufferEXT:
        case HWGL_FN_MapNamedBufferRange:
        case HWGL_FN_MapNamedBufferRangeEXT:
        case HWGL_FN_UnmapBuffer:
        case HWGL_FN_UnmapNamedBufferEXT:
        case HWGL_FN_FlushMappedBufferRange:
        case HWGL_FN_FlushMappedNamedBufferRange:
        case HWGL_FN_FlushMappedNamedBufferRangeEXT:
        case HWGL_FN_GetBufferPointerv:
        case HWGL_FN_GetNamedBufferPointerv:
        case HWGL_FN_GetNamedBufferPointervEXT:
        case HWGL_FN_GetVertexAttribPointerv:
        case HWGL_FN_GetPointerv:
        case HWGL_FN_GetPointerIndexedvEXT:
        case HWGL_FN_GetVertexArrayPointervEXT:
        case HWGL_FN_GetVertexArrayPointeri_vEXT:
            /* Mapped buffers use HWGL_OP_MAP_BUFFER_{READ,WRITE}; pointers are tracked locally. */
            return true;

        /* ------------------------------------------------------------------ */
        /* VAOs / Client arrays / Draws                                       */
        /* ------------------------------------------------------------------ */
        case HWGL_FN_GenVertexArrays:
        case HWGL_FN_CreateVertexArrays: {
            int32_t n = 0;
            uint32_t want = 0;
            if (!r.read(n) || !r.read(want)) return false;
            want_reply = true;
            uint32_t cnt = (want && n > 0 && n < 65536) ? uint32_t(n) : 0u;
            std::vector<GLuint> arr(cnt, 0u);
            if (fn_ptr && cnt) reinterpret_cast<void (APIENTRY *)(GLsizei, GLuint *)>(fn_ptr)(n, arr.data());
            out.write(cnt);
            if (cnt) out.put(arr.data(), cnt * sizeof(GLuint));
            return true;
        }

        case HWGL_FN_DeleteVertexArrays: {
            int32_t n = 0;
            uint32_t blen = 0;
            if (!r.read(n) || !r.read(blen)) return false;
            const GLuint *arr = nullptr;
            if (blen != HWGL_PTR_NULL) {
                if (blen > (4u << 20)) return false;
                arr = reinterpret_cast<const GLuint *>(r.view(align4(blen)));
                if (!arr && blen) return false;
            }
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLsizei, const GLuint *)>(fn_ptr)(n, arr);
            return true;
        }

        case HWGL_FN_BindVertexArray:
        case HWGL_FN_ClientActiveTexture:
        case HWGL_FN_EnableClientState:
        case HWGL_FN_DisableClientState:
        case HWGL_FN_EnableVertexAttribArray:
        case HWGL_FN_DisableVertexAttribArray: {
            uint32_t a0 = 0;
            if (!r.read(a0)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLuint)>(fn_ptr)(a0);
            return true;
        }

        case HWGL_FN_EnableVertexArrayAttrib:
        case HWGL_FN_DisableVertexArrayAttrib:
        case HWGL_FN_VertexAttribDivisor: {
            uint32_t a0 = 0, a1 = 0;
            if (!r.read(a0) || !r.read(a1)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLuint, GLuint)>(fn_ptr)(a0, a1);
            return true;
        }

        case HWGL_FN_VertexPointer:
        case HWGL_FN_ColorPointer:
        case HWGL_FN_SecondaryColorPointer:
        case HWGL_FN_TexCoordPointer: {
            int32_t size = 0, stride = 0;
            uint32_t typ = 0, tag = 0;
            uint64_t off = 0;
            if (!r.read(size) || !r.read(typ) || !r.read(stride) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *p = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLint, GLenum, GLsizei, const GLvoid *)>(fn_ptr)(
                    size, typ, stride, p);
            }
            return true;
        }

        case HWGL_FN_NormalPointer:
        case HWGL_FN_IndexPointer:
        case HWGL_FN_FogCoordPointer:
        case HWGL_FN_PointSizePointerOES: {
            uint32_t typ = 0, tag = 0;
            int32_t stride = 0;
            uint64_t off = 0;
            if (!r.read(typ) || !r.read(stride) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *p = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, const GLvoid *)>(fn_ptr)(typ, stride, p);
            }
            return true;
        }

        case HWGL_FN_EdgeFlagPointer: {
            int32_t stride = 0;
            uint32_t tag = 0;
            uint64_t off = 0;
            if (!r.read(stride) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *p = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLsizei, const GLvoid *)>(fn_ptr)(stride, p);
            }
            return true;
        }

        case HWGL_FN_VertexAttribPointer: {
            uint32_t index = 0, typ = 0, norm = 0, tag = 0;
            int32_t size = 0, stride = 0;
            uint64_t off = 0;
            if (!r.read(index) || !r.read(size) || !r.read(typ) || !r.read(norm) ||
                !r.read(stride) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *p = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *)>(fn_ptr)(
                    index, size, typ, GLboolean(norm), stride, p);
            }
            return true;
        }

        case HWGL_FN_VertexAttribIPointer:
        case HWGL_FN_VertexAttribLPointer:
        case HWGL_FN_MultiTexCoordPointerEXT:
        case HWGL_FN_VertexAttribPointerNV: {
            uint32_t idx_or_unit = 0, typ = 0, tag = 0;
            int32_t size = 0, stride = 0;
            uint64_t off = 0;
            if (!r.read(idx_or_unit) || !r.read(size) || !r.read(typ) || !r.read(stride) || !r.read(tag))
                return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *p = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLsizei, const GLvoid *)>(fn_ptr)(
                    idx_or_unit, size, typ, stride, p);
            }
            return true;
        }

        case HWGL_FN_VertexPointerEXT:
        case HWGL_FN_ColorPointerEXT:
        case HWGL_FN_TexCoordPointerEXT: {
            int32_t size = 0, stride = 0, count = 0;
            uint32_t typ = 0, tag = 0;
            uint64_t off = 0;
            if (!r.read(size) || !r.read(typ) || !r.read(stride) || !r.read(count) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *p = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLint, GLenum, GLsizei, GLsizei, const GLvoid *)>(fn_ptr)(
                    size, typ, stride, count, p);
            }
            return true;
        }

        case HWGL_FN_NormalPointerEXT:
        case HWGL_FN_IndexPointerEXT: {
            uint32_t typ = 0, tag = 0;
            int32_t stride = 0, count = 0;
            uint64_t off = 0;
            if (!r.read(typ) || !r.read(stride) || !r.read(count) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *p = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, GLsizei, const GLvoid *)>(fn_ptr)(
                    typ, stride, count, p);
            }
            return true;
        }

        case HWGL_FN_EdgeFlagPointerEXT: {
            int32_t stride = 0, count = 0;
            uint32_t tag = 0;
            uint64_t off = 0;
            if (!r.read(stride) || !r.read(count) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLboolean *p = (tag == HWGL_PTR_OFFSET)
                                         ? reinterpret_cast<const GLboolean *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLsizei, GLsizei, const GLboolean *)>(fn_ptr)(stride, count, p);
            }
            return true;
        }

        case HWGL_FN_InterleavedArrays: {
            uint32_t format = 0, tag = 0;
            int32_t stride = 0;
            uint64_t off = 0;
            if (!r.read(format) || !r.read(stride) || !r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *p = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, const GLvoid *)>(fn_ptr)(format, stride, p);
            }
            return true;
        }

        case HWGL_FN_DrawArrays: {
            uint32_t mode = 0;
            int32_t first = 0, count = 0;
            if (!r.read(mode) || !r.read(first) || !r.read(count)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLsizei)>(fn_ptr)(mode, first, count);
            return true;
        }

        case HWGL_FN_DrawArraysInstanced: {
            uint32_t mode = 0;
            int32_t first = 0, count = 0, prim = 0;
            if (!r.read(mode) || !r.read(first) || !r.read(count) || !r.read(prim)) return false;
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLsizei, GLsizei)>(fn_ptr)(mode, first, count, prim);
            return true;
        }

        case HWGL_FN_DrawArraysInstancedBaseInstance: {
            uint32_t mode = 0, baseinst = 0;
            int32_t first = 0, count = 0, inst = 0;
            if (!r.read(mode) || !r.read(first) || !r.read(count) || !r.read(inst) || !r.read(baseinst)) return false;
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLenum, GLint, GLsizei, GLsizei, GLuint)>(fn_ptr)(
                    mode, first, count, inst, baseinst);
            return true;
        }

        case HWGL_FN_DrawElements:
        case HWGL_FN_DrawElementsBaseVertex:
        case HWGL_FN_DrawElementsInstanced: {
            uint32_t mode = 0, typ = 0, tag = 0;
            int32_t count = 0, extra = 0;
            uint64_t off = 0;
            if (!r.read(mode) || !r.read(count) || !r.read(typ)) return false;
            if (func_id != HWGL_FN_DrawElements && !r.read(extra)) return false;
            if (!r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *idx = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                if (func_id == HWGL_FN_DrawElements)
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, GLenum, const GLvoid *)>(fn_ptr)(
                        mode, count, typ, idx);
                else
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, GLenum, const GLvoid *, GLint)>(fn_ptr)(
                        mode, count, typ, idx, extra);
            }
            return true;
        }

        case HWGL_FN_DrawRangeElements:
        case HWGL_FN_DrawRangeElementsBaseVertex: {
            uint32_t mode = 0, start = 0, end = 0, typ = 0, tag = 0;
            int32_t count = 0, bv = 0;
            uint64_t off = 0;
            if (!r.read(mode) || !r.read(start) || !r.read(end) || !r.read(count) || !r.read(typ)) return false;
            if (func_id == HWGL_FN_DrawRangeElementsBaseVertex && !r.read(bv)) return false;
            if (!r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *idx = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                if (func_id == HWGL_FN_DrawRangeElements)
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLuint, GLuint, GLsizei, GLenum, const GLvoid *)>(
                        fn_ptr)(mode, start, end, count, typ, idx);
                else
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLuint, GLuint, GLsizei, GLenum, const GLvoid *, GLint)>(
                        fn_ptr)(mode, start, end, count, typ, idx, bv);
            }
            return true;
        }

        case HWGL_FN_DrawElementsInstancedBaseInstance: {
            uint32_t mode = 0, typ = 0, tag = 0, baseinst = 0;
            int32_t count = 0, prim = 0;
            uint64_t off = 0;
            if (!r.read(mode) || !r.read(count) || !r.read(typ) || !r.read(prim) || !r.read(baseinst) || !r.read(tag))
                return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *idx = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, GLenum, const GLvoid *, GLsizei, GLuint)>(fn_ptr)(
                    mode, count, typ, idx, prim, baseinst);
            }
            return true;
        }

        case HWGL_FN_DrawElementsInstancedBaseVertex: {
            uint32_t mode = 0, typ = 0, tag = 0;
            int32_t count = 0, prim = 0, bv = 0;
            uint64_t off = 0;
            if (!r.read(mode) || !r.read(count) || !r.read(typ) || !r.read(prim) || !r.read(bv) || !r.read(tag))
                return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *idx = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, GLenum, const GLvoid *, GLsizei, GLint)>(fn_ptr)(
                    mode, count, typ, idx, prim, bv);
            }
            return true;
        }

        case HWGL_FN_DrawElementsInstancedBaseVertexBaseInstance:
        case HWGL_FN_DrawElementsInstancedBaseVertexBaseInstanceDrawID: {
            uint32_t mode = 0, typ = 0, baseinst = 0, drawid = 0, tag = 0;
            int32_t count = 0, inst = 0, bv = 0;
            uint64_t off = 0;
            if (!r.read(mode) || !r.read(count) || !r.read(typ) || !r.read(inst) ||
                !r.read(bv) || !r.read(baseinst)) return false;
            if (func_id == HWGL_FN_DrawElementsInstancedBaseVertexBaseInstanceDrawID && !r.read(drawid)) return false;
            if (!r.read(tag)) return false;
            if (tag == HWGL_PTR_OFFSET && !r.read(off)) return false;
            if (fn_ptr) {
                const GLvoid *idx = (tag == HWGL_PTR_OFFSET) ? reinterpret_cast<const GLvoid *>(uintptr_t(off)) : nullptr;
                if (func_id == HWGL_FN_DrawElementsInstancedBaseVertexBaseInstance)
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, GLenum, const GLvoid *, GLsizei, GLint, GLuint)>(
                        fn_ptr)(mode, count, typ, idx, inst, bv, baseinst);
                else
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, GLenum, const GLvoid *, GLsizei, GLint, GLuint, GLuint)>(
                        fn_ptr)(mode, count, typ, idx, inst, bv, baseinst, drawid);
            }
            return true;
        }

        case HWGL_FN_MultiDrawArrays: {
            uint32_t mode = 0;
            int32_t prim = 0;
            if (!r.read(mode) || !r.read(prim)) return false;
            if (prim <= 0 || prim > 65536) return true;
            const GLint *firsts = reinterpret_cast<const GLint *>(r.view(size_t(prim) * sizeof(GLint)));
            const GLsizei *counts = reinterpret_cast<const GLsizei *>(r.view(size_t(prim) * sizeof(GLsizei)));
            if (!firsts || !counts) return false;
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLenum, const GLint *, const GLsizei *, GLsizei)>(fn_ptr)(
                    mode, firsts, counts, prim);
            return true;
        }

        case HWGL_FN_MultiDrawElements:
        case HWGL_FN_MultiDrawElementsBaseVertex: {
            uint32_t mode = 0, typ = 0;
            int32_t prim = 0;
            if (!r.read(mode) || !r.read(typ) || !r.read(prim)) return false;
            if (prim <= 0 || prim > 65536) return true;
            const GLsizei *counts = reinterpret_cast<const GLsizei *>(r.view(size_t(prim) * sizeof(GLsizei)));
            if (!counts) return false;
            std::vector<const GLvoid *> idx_ptrs(size_t(prim), nullptr);
            for (int32_t i = 0; i < prim; i++) {
                uint64_t off = 0;
                if (!r.read(off)) return false;
                idx_ptrs[size_t(i)] = reinterpret_cast<const GLvoid *>(uintptr_t(off));
            }
            const GLint *bv = nullptr;
            if (func_id == HWGL_FN_MultiDrawElementsBaseVertex) {
                bv = reinterpret_cast<const GLint *>(r.view(size_t(prim) * sizeof(GLint)));
                if (!bv) return false;
            }
            if (fn_ptr) {
                if (func_id == HWGL_FN_MultiDrawElements)
                    reinterpret_cast<void (APIENTRY *)(GLenum, const GLsizei *, GLenum, const GLvoid *const *, GLsizei)>(
                        fn_ptr)(mode, counts, typ, idx_ptrs.data(), prim);
                else
                    reinterpret_cast<void (APIENTRY *)(GLenum, const GLsizei *, GLenum, const GLvoid *const *, GLsizei, const GLint *)>(
                        fn_ptr)(mode, counts, typ, idx_ptrs.data(), prim, bv);
            }
            return true;
        }

        case HWGL_FN_DrawArraysIndirect:
        case HWGL_FN_DrawElementsIndirect: {
            uint32_t mode = 0, typ = 0, tag = 0;
            uint64_t off = 0;
            if (!r.read(mode)) return false;
            if (func_id == HWGL_FN_DrawElementsIndirect && !r.read(typ)) return false;
            if (!r.read(tag)) return false;
            const void *ind = nullptr;
            if (tag == HWGL_PTR_OFFSET) {
                if (!r.read(off)) return false;
                ind = reinterpret_cast<const void *>(uintptr_t(off));
            } else if (tag != HWGL_PTR_NULL) {
                if (tag > 4096) return false;
                ind = r.view(align4(tag));
                if (!ind) return false;
            }
            if (fn_ptr) {
                if (func_id == HWGL_FN_DrawArraysIndirect)
                    reinterpret_cast<void (APIENTRY *)(GLenum, const GLvoid *)>(fn_ptr)(mode, ind);
                else
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLenum, const GLvoid *)>(fn_ptr)(mode, typ, ind);
            }
            return true;
        }

        case HWGL_FN_MultiDrawArraysIndirect:
        case HWGL_FN_MultiDrawElementsIndirect: {
            uint32_t mode = 0, typ = 0, tag = 0;
            int32_t prim = 0, stride = 0;
            uint64_t off = 0;
            if (!r.read(mode)) return false;
            if (func_id == HWGL_FN_MultiDrawElementsIndirect && !r.read(typ)) return false;
            if (!r.read(prim) || !r.read(stride) || !r.read(tag)) return false;
            const void *ind = nullptr;
            if (tag == HWGL_PTR_OFFSET) {
                if (!r.read(off)) return false;
                ind = reinterpret_cast<const void *>(uintptr_t(off));
            } else if (tag != HWGL_PTR_NULL) {
                if (tag > (16u << 20)) return false;
                ind = r.view(align4(tag));
                if (!ind) return false;
            }
            if (fn_ptr) {
                if (func_id == HWGL_FN_MultiDrawArraysIndirect)
                    reinterpret_cast<void (APIENTRY *)(GLenum, const GLvoid *, GLsizei, GLsizei)>(fn_ptr)(
                        mode, ind, prim, stride);
                else
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLenum, const GLvoid *, GLsizei, GLsizei)>(fn_ptr)(
                        mode, typ, ind, prim, stride);
            }
            return true;
        }

        case HWGL_FN_ArrayElement: {
            int32_t i = 0;
            if (!r.read(i)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLint)>(fn_ptr)(i);
            return true;
        }

        case HWGL_FN_CallLists: {
            int32_t n = 0;
            uint32_t typ = 0;
            if (!r.read(n) || !r.read(typ)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc, false)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLsizei, GLenum, const GLvoid *)>(fn_ptr)(n, typ, ptr);
            return true;
        }

        /* ------------------------------------------------------------------ */
        /* Shaders / Programs / Introspection / Labels / Queries              */
        /* ------------------------------------------------------------------ */
        case HWGL_FN_ShaderSource:
        case HWGL_FN_CompileShaderIncludeARB: {
            uint32_t shader = 0;
            int32_t count = 0;
            if (!r.read(shader) || !r.read(count)) return false;
            std::vector<std::string> strs;
            std::vector<const GLchar *> ptrs;
            std::vector<GLint> lens;
            if (!read_string_array(r, count, strs, ptrs, lens)) return false;
            if (fn_ptr) {
                reinterpret_cast<void (APIENTRY *)(GLuint, GLsizei, const GLchar *const *, const GLint *)>(fn_ptr)(
                    shader, count, count ? ptrs.data() : nullptr, count ? lens.data() : nullptr);
            }
            return true;
        }

        case HWGL_FN_CreateShaderProgramv: {
            uint32_t typ = 0;
            int32_t count = 0;
            if (!r.read(typ) || !r.read(count)) return false;
            want_reply = true;
            std::vector<std::string> strs;
            std::vector<const GLchar *> ptrs;
            std::vector<GLint> lens;
            if (!read_string_array(r, count, strs, ptrs, lens)) return false;
            if (fn_ptr) {
                ret_bits = reinterpret_cast<GLuint (APIENTRY *)(GLenum, GLsizei, const GLchar *const *)>(fn_ptr)(
                    typ, count, count ? ptrs.data() : nullptr);
            }
            return true;
        }

        case HWGL_FN_TransformFeedbackVaryings: {
            uint32_t prog = 0, mode = 0;
            int32_t count = 0;
            if (!r.read(prog) || !r.read(count) || !r.read(mode)) return false;
            std::vector<std::string> strs;
            std::vector<const GLchar *> ptrs;
            std::vector<GLint> lens;
            if (!read_string_array(r, count, strs, ptrs, lens)) return false;
            if (fn_ptr) {
                reinterpret_cast<void (APIENTRY *)(GLuint, GLsizei, const GLchar *const *, GLenum)>(fn_ptr)(
                    prog, count, count ? ptrs.data() : nullptr, mode);
            }
            return true;
        }

        case HWGL_FN_GetShaderInfoLog:
        case HWGL_FN_GetProgramInfoLog:
        case HWGL_FN_GetShaderSource:
        case HWGL_FN_GetProgramPipelineInfoLog:
        case HWGL_FN_GetInfoLogARB:
            want_reply = true;
            return handle_info_string_query(fn_ptr, 0u, r, out);

        case HWGL_FN_GetObjectLabel:
        case HWGL_FN_GetObjectLabelEXT:
            want_reply = true;
            return handle_info_string_query(fn_ptr, 1u, r, out);

        case HWGL_FN_ObjectPtrLabel: {
            uint32_t sid = 0, slen = 0;
            int32_t length = 0;
            if (!r.read(sid) || !r.read(length) || !r.read(slen)) return false;
            const GLchar *label = nullptr;
            std::string tmp;
            if (slen != HWGL_PTR_NULL) {
                if (slen > (1u << 20)) return false;
                const uint8_t *sp = r.view(align4(slen));
                if (!sp) return false;
                tmp.assign(reinterpret_cast<const char *>(sp), slen);
                label = tmp.c_str();
            }
            GLsync s = ctx->lookup_sync(sid);
            if (fn_ptr && s) reinterpret_cast<void (APIENTRY *)(const GLvoid *, GLsizei, const GLchar *)>(fn_ptr)(
                s, length, label);
            return true;
        }

        case HWGL_FN_GetObjectPtrLabel: {
            uint32_t sid = 0, want_len = 0, want_str = 0;
            int32_t buf_size = 0;
            if (!r.read(sid) || !r.read(buf_size) || !r.read(want_len) || !r.read(want_str)) return false;
            want_reply = true;
            if (buf_size < 0 || buf_size > (1u << 20)) buf_size = 0;
            GLsync s = ctx->lookup_sync(sid);
            GLsizei actual_len = 0;
            std::vector<char> tmp(want_str && buf_size > 0 ? size_t(buf_size) : 0u, '\0');
            if (fn_ptr && s) {
                reinterpret_cast<void (APIENTRY *)(const GLvoid *, GLsizei, GLsizei *, GLchar *)>(fn_ptr)(
                    s, buf_size, want_len ? &actual_len : nullptr,
                    (want_str && buf_size > 0) ? tmp.data() : nullptr);
            }
            uint32_t wb = (want_str && buf_size > 0) ? uint32_t(strnlen(tmp.data(), size_t(buf_size) - 1u) + 1u) : 0u;
            out.write(int32_t(actual_len));
            out.write(wb);
            if (wb) out.put(tmp.data(), wb);
            return true;
        }

        case HWGL_FN_GetProgramResourceName:
        case HWGL_FN_GetActiveSubroutineUniformName:
        case HWGL_FN_GetActiveSubroutineName:
            want_reply = true;
            return handle_info_string_query(fn_ptr, 3u, r, out);

        case HWGL_FN_GetActiveUniformName:
        case HWGL_FN_GetActiveUniformBlockName:
            want_reply = true;
            return handle_info_string_query(fn_ptr, 5u, r, out);

        case HWGL_FN_GetNamedStringARB: {
            int32_t namelen = 0, buf_size = 0;
            uint32_t nbytes = 0, want_len = 0, want_str = 0;
            if (!r.read(namelen) || !r.read(nbytes)) return false;
            std::string name;
            const GLchar *pname = nullptr;
            if (nbytes != HWGL_PTR_NULL) {
                if (nbytes > (1u << 20)) return false;
                const uint8_t *sp = r.view(align4(nbytes));
                if (!sp) return false;
                name.assign(reinterpret_cast<const char *>(sp), nbytes);
                pname = name.c_str();
            }
            if (!r.read(buf_size) || !r.read(want_len) || !r.read(want_str)) return false;
            want_reply = true;
            if (buf_size < 0 || buf_size > (1u << 20)) buf_size = 0;
            GLint actual_len = 0;
            std::vector<char> tmp(want_str && buf_size > 0 ? size_t(buf_size) : 0u, '\0');
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLint, const GLchar *, GLsizei, GLint *, GLchar *)>(fn_ptr)(
                    namelen, pname, buf_size, want_len ? &actual_len : nullptr,
                    (want_str && buf_size > 0) ? tmp.data() : nullptr);
            uint32_t wb = (want_str && buf_size > 0) ? uint32_t(strnlen(tmp.data(), size_t(buf_size) - 1u) + 1u) : 0u;
            out.write(int32_t(actual_len));
            out.write(wb);
            if (wb) out.put(tmp.data(), wb);
            return true;
        }

        case HWGL_FN_GetActiveAttrib:
        case HWGL_FN_GetActiveUniform:
        case HWGL_FN_GetTransformFeedbackVarying: {
            uint32_t prog = 0, index = 0, wl = 0, ws = 0, wt = 0, wn = 0;
            int32_t buf_size = 0;
            if (!r.read(prog) || !r.read(index) || !r.read(buf_size) ||
                !r.read(wl) || !r.read(ws) || !r.read(wt) || !r.read(wn)) return false;
            want_reply = true;
            if (buf_size < 0 || buf_size > (1u << 20)) buf_size = 0;
            GLsizei actual_len = 0;
            GLint size = 0;
            GLenum type = 0;
            std::vector<char> name(wn && buf_size > 0 ? size_t(buf_size) : 0u, '\0');
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *)>(
                    fn_ptr)(prog, index, buf_size, wl ? &actual_len : nullptr, ws ? &size : nullptr,
                            wt ? &type : nullptr, (wn && buf_size > 0) ? name.data() : nullptr);
            uint32_t wb = (wn && buf_size > 0) ? uint32_t(strnlen(name.data(), size_t(buf_size) - 1u) + 1u) : 0u;
            out.write(int32_t(actual_len));
            out.write(int32_t(size));
            out.write(uint32_t(type));
            out.write(wb);
            if (wb) out.put(name.data(), wb);
            return true;
        }

        case HWGL_FN_GetAttachedShaders:
        case HWGL_FN_GetAttachedObjectsARB: {
            uint32_t prog = 0, wc = 0, wo = 0;
            int32_t max_cnt = 0;
            if (!r.read(prog) || !r.read(max_cnt) || !r.read(wc) || !r.read(wo)) return false;
            want_reply = true;
            if (max_cnt < 0 || max_cnt > 65536) max_cnt = 0;
            GLsizei actual_cnt = 0;
            std::vector<GLuint> objs(wo && max_cnt > 0 ? size_t(max_cnt) : 0u, 0u);
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLsizei, GLsizei *, GLuint *)>(fn_ptr)(
                    prog, max_cnt, &actual_cnt, (wo && max_cnt > 0) ? objs.data() : nullptr);
            uint32_t wcnt = (wo && max_cnt > 0) ? uint32_t(std::min<int32_t>(actual_cnt, max_cnt)) : 0u;
            out.write(int32_t(actual_cnt));
            out.write(wcnt);
            if (wcnt) out.put(objs.data(), wcnt * sizeof(GLuint));
            return true;
        }

        case HWGL_FN_GetUniformIndices: {
            uint32_t prog = 0, want = 0;
            int32_t count = 0;
            if (!r.read(prog) || !r.read(count)) return false;
            std::vector<std::string> strs;
            std::vector<const GLchar *> ptrs;
            std::vector<GLint> lens;
            if (!read_string_array(r, count, strs, ptrs, lens)) return false;
            if (!r.read(want)) return false;
            want_reply = true;
            uint32_t oc = (want && count > 0) ? uint32_t(count) : 0u;
            std::vector<GLuint> idxs(oc, GL_INVALID_INDEX);
            if (fn_ptr && oc)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLsizei, const GLchar *const *, GLuint *)>(fn_ptr)(
                    prog, count, ptrs.data(), idxs.data());
            out.write(oc);
            if (oc) out.put(idxs.data(), oc * sizeof(GLuint));
            return true;
        }

        case HWGL_FN_GetActiveUniformsiv: {
            uint32_t prog = 0, pname = 0, want = 0;
            int32_t count = 0;
            if (!r.read(prog) || !r.read(count) || !r.read(pname) || !r.read(want)) return false;
            want_reply = true;
            if (count < 0 || count > 65536) return false;
            const GLuint *idxs = count ? reinterpret_cast<const GLuint *>(r.view(size_t(count) * sizeof(GLuint))) : nullptr;
            if (count && !idxs) return false;
            uint32_t oc = (want && count > 0) ? uint32_t(count) : 0u;
            std::vector<GLint> params(oc, 0);
            if (fn_ptr && oc)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLsizei, const GLuint *, GLenum, GLint *)>(fn_ptr)(
                    prog, count, idxs, pname, params.data());
            out.write(oc);
            if (oc) out.put(params.data(), oc * sizeof(GLint));
            return true;
        }

        case HWGL_FN_GetActiveUniformBlockiv: {
            uint32_t prog = 0, ubi = 0, pname = 0, want = 0;
            if (!r.read(prog) || !r.read(ubi) || !r.read(pname) || !r.read(want)) return false;
            want_reply = true;
            uint32_t oc = want ? 1u : 0u;
            if (want && pname == GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES && fn_ptr) {
                GLint n = 0;
                reinterpret_cast<void (APIENTRY *)(GLuint, GLuint, GLenum, GLint *)>(fn_ptr)(
                    prog, ubi, GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS, &n);
                oc = (n > 0 && n < 65536) ? uint32_t(n) : 0u;
            }
            std::vector<GLint> params(oc, 0);
            if (fn_ptr && oc)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLuint, GLenum, GLint *)>(fn_ptr)(
                    prog, ubi, pname, params.data());
            out.write(oc);
            if (oc) out.put(params.data(), oc * sizeof(GLint));
            return true;
        }

        case HWGL_FN_GetProgramBinary: {
            uint32_t prog = 0, wl = 0, wf = 0, wb = 0;
            int32_t buf_size = 0;
            if (!r.read(prog) || !r.read(buf_size) || !r.read(wl) || !r.read(wf) || !r.read(wb)) return false;
            want_reply = true;
            if (buf_size < 0 || buf_size > (32 << 20)) buf_size = 0;
            GLsizei actual_len = 0;
            GLenum bin_fmt = 0;
            std::vector<uint8_t> bin(wb && buf_size > 0 ? size_t(buf_size) : 0u, 0u);
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLsizei, GLsizei *, GLenum *, GLvoid *)>(fn_ptr)(
                    prog, buf_size, wl ? &actual_len : nullptr, wf ? &bin_fmt : nullptr,
                    (wb && buf_size > 0) ? bin.data() : nullptr);
            uint32_t wbytes = (wb && buf_size > 0)
                                  ? uint32_t(std::min<int32_t>(std::max<int32_t>(actual_len, 0), buf_size))
                                  : 0u;
            out.write(int32_t(actual_len));
            out.write(uint32_t(bin_fmt));
            out.write(wbytes);
            if (wbytes) out.put(bin.data(), wbytes);
            return true;
        }

        case HWGL_FN_ProgramBinary: {
            uint32_t prog = 0, fmt = 0;
            int32_t length = 0;
            if (!r.read(prog) || !r.read(fmt) || !r.read(length)) return false;
            const void *ptr = nullptr;
            std::vector<uint8_t> sc;
            if (!read_wire_ptr_blob(r, ptr, sc, false)) return false;
            if (fn_ptr) reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, const GLvoid *, GLsizei)>(fn_ptr)(
                prog, fmt, ptr, length);
            return true;
        }

        case HWGL_FN_GetProgramResourceiv: {
            uint32_t prog = 0, iface = 0, idx = 0, wl = 0, wp = 0;
            int32_t prop_cnt = 0, buf_size = 0;
            if (!r.read(prog) || !r.read(iface) || !r.read(idx) || !r.read(prop_cnt)) return false;
            if (prop_cnt < 0 || prop_cnt > 1024) return false;
            const GLenum *props = prop_cnt ? reinterpret_cast<const GLenum *>(r.view(size_t(prop_cnt) * sizeof(GLenum))) : nullptr;
            if (prop_cnt && !props) return false;
            if (!r.read(buf_size) || !r.read(wl) || !r.read(wp)) return false;
            want_reply = true;
            if (buf_size < 0 || buf_size > 65536) buf_size = 0;
            GLsizei actual_len = 0;
            std::vector<GLint> params(wp && buf_size > 0 ? size_t(buf_size) : 0u, 0);
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLuint, GLsizei, const GLenum *, GLsizei, GLsizei *, GLint *)>(
                    fn_ptr)(prog, iface, idx, prop_cnt, props, buf_size, &actual_len,
                            (wp && buf_size > 0) ? params.data() : nullptr);
            uint32_t wc = (wp && buf_size > 0)
                              ? uint32_t(std::min<int32_t>(std::max<int32_t>(actual_len, 0), buf_size))
                              : 0u;
            out.write(int32_t(actual_len));
            out.write(wc);
            if (wc) out.put(params.data(), wc * sizeof(GLint));
            return true;
        }

        case HWGL_FN_GetUniformfv:
        case HWGL_FN_GetUniformiv:
        case HWGL_FN_GetUniformuiv:
        case HWGL_FN_GetUniformdv:
        case HWGL_FN_GetUniformi64vARB:
        case HWGL_FN_GetUniformui64vARB:
        case HWGL_FN_GetnUniformfvARB:
        case HWGL_FN_GetnUniformivARB:
        case HWGL_FN_GetnUniformuivARB:
        case HWGL_FN_GetnUniformdvARB:
        case HWGL_FN_GetnUniformi64vARB:
        case HWGL_FN_GetnUniformui64vARB: {
            uint32_t prog = 0, want = 0;
            int32_t loc = 0, buf_size = 0;
            bool is_n = (func_id == HWGL_FN_GetnUniformfvARB || func_id == HWGL_FN_GetnUniformivARB ||
                         func_id == HWGL_FN_GetnUniformuivARB || func_id == HWGL_FN_GetnUniformdvARB ||
                         func_id == HWGL_FN_GetnUniformi64vARB || func_id == HWGL_FN_GetnUniformui64vARB);
            bool is_64 = (func_id == HWGL_FN_GetUniformdv || func_id == HWGL_FN_GetUniformi64vARB ||
                          func_id == HWGL_FN_GetUniformui64vARB || func_id == HWGL_FN_GetnUniformdvARB ||
                          func_id == HWGL_FN_GetnUniformi64vARB || func_id == HWGL_FN_GetnUniformui64vARB);
            if (!r.read(prog) || !r.read(loc)) return false;
            if (is_n && !r.read(buf_size)) return false;
            if (!r.read(want)) return false;
            want_reply = true;
            uint32_t elem_sz = is_64 ? 8u : 4u;
            uint32_t cnt = want ? query_uniform_components(procs, prog, loc) : 0u;
            if (is_n && buf_size >= 0) cnt = std::min(cnt, uint32_t(buf_size) / elem_sz);
            std::vector<uint8_t> buf(std::max<uint32_t>(cnt, 16u) * elem_sz, 0u);
            if (fn_ptr && cnt) {
                if (is_n)
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLsizei, void *)>(fn_ptr)(
                        prog, loc, GLsizei(cnt * elem_sz), buf.data());
                else
                    reinterpret_cast<void (APIENTRY *)(GLuint, GLint, void *)>(fn_ptr)(prog, loc, buf.data());
            }
            uint32_t bytes = cnt * elem_sz;
            out.write(bytes);
            if (bytes) out.put(buf.data(), bytes);
            return true;
        }

        case HWGL_FN_GetMultisamplefv: {
            uint32_t pname = 0, idx = 0, want = 0;
            if (!r.read(pname) || !r.read(idx) || !r.read(want)) return false;
            want_reply = true;
            GLfloat v[4]{};
            if (fn_ptr && want) reinterpret_cast<void (APIENTRY *)(GLenum, GLuint, GLfloat *)>(fn_ptr)(pname, idx, v);
            uint32_t cnt = want ? 2u : 0u;
            out.write(cnt);
            if (cnt) out.put(v, cnt * sizeof(GLfloat));
            return true;
        }

        case HWGL_FN_GetShaderPrecisionFormat: {
            uint32_t st = 0, pt = 0, wr = 0, wp = 0;
            if (!r.read(st) || !r.read(pt) || !r.read(wr) || !r.read(wp)) return false;
            want_reply = true;
            GLint range[2]{}, prec = 0;
            if (fn_ptr)
                reinterpret_cast<void (APIENTRY *)(GLenum, GLenum, GLint *, GLint *)>(fn_ptr)(
                    st, pt, wr ? range : nullptr, wp ? &prec : nullptr);
            out.write(wr ? uint32_t(2u) : uint32_t(0u));
            if (wr) out.put(range, sizeof(range));
            out.write(wp ? uint32_t(1u) : uint32_t(0u));
            if (wp) out.write(int32_t(prec));
            return true;
        }

        case HWGL_FN_GetDebugMessageLog: {
            /* Drain all fields matching guest packing; return 0 cleanly */
            want_reply = true;
            ret_bits = 0u;
            return true;
        }

        case HWGL_FN_GetIntegerv:
        case HWGL_FN_GetFloatv:
        case HWGL_FN_GetDoublev:
        case HWGL_FN_GetBooleanv:
        case HWGL_FN_GetInteger64v: {
            uint32_t pname = 0, want = 0;
            if (!r.read(pname) || !r.read(want)) return false;
            want_reply = true;
            uint32_t cnt = want ? dynamic_get_count(procs, pname) : 0u;
            uint32_t elem_sz = (func_id == HWGL_FN_GetDoublev || func_id == HWGL_FN_GetInteger64v) ? 8u
                             : (func_id == HWGL_FN_GetBooleanv ? 1u : 4u);
            std::vector<uint8_t> buf(std::max<uint32_t>(cnt, 16u) * elem_sz, 0u);
            if (fn_ptr && cnt) reinterpret_cast<void (APIENTRY *)(GLenum, void *)>(fn_ptr)(pname, buf.data());
            out.write(cnt);
            if (cnt) out.put(buf.data(), cnt * elem_sz);
            return true;
        }

        case HWGL_FN_GetUnsignedBytevEXT:
        case HWGL_FN_GetUnsignedBytei_vEXT: {
            uint32_t pname = 0, idx = 0, want = 0;
            if (!r.read(pname)) return false;
            if (func_id == HWGL_FN_GetUnsignedBytei_vEXT && !r.read(idx)) return false;
            if (!r.read(want)) return false;
            want_reply = true;
            uint32_t cnt = want ? ((pname == 0x9597u /* GL_DEVICE_UUID_EXT */ ||
                                    pname == 0x9598u /* GL_DRIVER_UUID_EXT */) ? 16u
                                  : (pname == 0x9599u /* GL_DEVICE_LUID_EXT */ ? 8u : 1u))
                                : 0u;
            std::vector<GLubyte> buf(std::max<uint32_t>(cnt, 16u), 0u);
            if (fn_ptr && cnt) {
                if (func_id == HWGL_FN_GetUnsignedBytevEXT)
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLubyte *)>(fn_ptr)(pname, buf.data());
                else
                    reinterpret_cast<void (APIENTRY *)(GLenum, GLuint, GLubyte *)>(fn_ptr)(pname, idx, buf.data());
            }
            out.write(cnt);
            if (cnt) out.put(buf.data(), cnt);
            return true;
        }

        case HWGL_FN_GetNamedStringivARB: {
            int32_t namelen = 0;
            uint32_t nbytes = 0, pname = 0, want = 0;
            if (!r.read(namelen) || !r.read(nbytes)) return false;
            std::string name;
            const GLchar *p = nullptr;
            if (nbytes != HWGL_PTR_NULL) {
                if (nbytes > (1u << 20)) return false;
                const uint8_t *sp = r.view(align4(nbytes));
                if (!sp) return false;
                name.assign(reinterpret_cast<const char *>(sp), nbytes);
                p = name.c_str();
            }
            if (!r.read(pname) || !r.read(want)) return false;
            want_reply = true;
            GLint v = 0;
            if (fn_ptr && want)
                reinterpret_cast<void (APIENTRY *)(GLint, const GLchar *, GLenum, GLint *)>(fn_ptr)(
                    namelen, p, pname, &v);
            out.write(want ? uint32_t(1u) : uint32_t(0u));
            if (want) out.write(int32_t(v));
            return true;
        }

        case HWGL_FN_GetNamedProgramLocalParameterfvEXT:
        case HWGL_FN_GetNamedProgramLocalParameterdvEXT: {
            uint32_t prog = 0, target = 0, idx = 0, want = 0;
            if (!r.read(prog) || !r.read(target) || !r.read(idx) || !r.read(want)) return false;
            want_reply = true;
            uint32_t elem_sz = (func_id == HWGL_FN_GetNamedProgramLocalParameterdvEXT) ? 8u : 4u;
            uint32_t bytes = want ? 4u * elem_sz : 0u;
            uint8_t buf[32]{};
            if (fn_ptr && want)
                reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLuint, void *)>(fn_ptr)(prog, target, idx, buf);
            out.write(want ? uint32_t(4u) : uint32_t(0u));
            if (bytes) out.put(buf, bytes);
            return true;
        }

        default:
            LOGW("unhandled custom func_id=%u", func_id);
            return false;
    }
}

struct ChannelState {
    void *chan = nullptr;
    uint32_t slot = 0;
    uint32_t generation = 0;
    uint32_t current_ctx_id = 0;
    std::unordered_map<uint32_t, std::unique_ptr<HwGlHostCtx>> ctxs;

    HwGlHostCtx *find_ctx(uint32_t id) {
        auto it = ctxs.find(id);
        return it != ctxs.end() ? it->second.get() : nullptr;
    }

    HwGlHostCtx *ensure_current(uint32_t ctx_id) {
        HwGlHostCtx *ctx = find_ctx(ctx_id);
        if (!ctx) return nullptr;
        if (current_ctx_id != ctx_id) {
            if (!g_drv.drv->ops->make_current(g_drv.drv, ctx->drv_ctx, ctx->width, ctx->height)) return nullptr;
            current_ctx_id = ctx_id;
        }
        return ctx;
    }
};

static bool is_draw_func_id(uint32_t func_id) {
    switch (func_id) {
        case HWGL_FN_DrawArrays:
        case HWGL_FN_DrawArraysInstanced:
        case HWGL_FN_DrawArraysInstancedBaseInstance:
        case HWGL_FN_DrawElements:
        case HWGL_FN_DrawElementsBaseVertex:
        case HWGL_FN_DrawElementsInstanced:
        case HWGL_FN_DrawElementsInstancedBaseVertex:
        case HWGL_FN_DrawElementsInstancedBaseInstance:
        case HWGL_FN_DrawElementsInstancedBaseVertexBaseInstance:
        case HWGL_FN_DrawElementsInstancedBaseVertexBaseInstanceDrawID:
        case HWGL_FN_DrawRangeElements:
        case HWGL_FN_DrawRangeElementsBaseVertex:
        case HWGL_FN_MultiDrawArrays:
        case HWGL_FN_MultiDrawElements:
        case HWGL_FN_MultiDrawElementsBaseVertex:
            return true;
        default:
            return false;
    }
}

static bool handle_upload_client_arrays(ChannelState &cs, Reader &r) {
    uint32_t ctx_id = 0, attr_cnt = 0, has_idx = 0, idx_off = 0, idx_bytes = 0, data_bytes = 0;
    if (!r.read(ctx_id) || !r.read(attr_cnt) || !r.read(has_idx) ||
        !r.read(idx_off) || !r.read(idx_bytes) || !r.read(data_bytes)) return false;
    if (attr_cnt > 128u || data_bytes > (32u << 20)) return false;

    const auto *attrs = attr_cnt ? reinterpret_cast<const hwgl_client_attr_desc *>(
                                       r.view(size_t(attr_cnt) * sizeof(hwgl_client_attr_desc)))
                                 : nullptr;
    if (attr_cnt && !attrs) return false;
    const uint8_t *blob = data_bytes ? r.view(align4(data_bytes)) : nullptr;
    if (data_bytes && !blob) return false;

    HwGlHostCtx *ctx = cs.ensure_current(ctx_id);
    if (!ctx) return true;

    void *const *procs = g_drv.procs;
    auto p_genBuf = reinterpret_cast<void (APIENTRY *)(GLsizei, GLuint *)>(procs[HWGL_FN_GenBuffers]);
    auto p_bindBuf = reinterpret_cast<void (APIENTRY *)(GLenum, GLuint)>(procs[HWGL_FN_BindBuffer]);
    auto p_bufData = reinterpret_cast<void (APIENTRY *)(GLenum, GLsizeiptr, const GLvoid *, GLenum)>(
        procs[HWGL_FN_BufferData]);
    auto p_bufSub = reinterpret_cast<void (APIENTRY *)(GLenum, GLintptr, GLsizeiptr, const GLvoid *)>(
        procs[HWGL_FN_BufferSubData]);
    auto p_getInt = reinterpret_cast<void (APIENTRY *)(GLenum, GLint *)>(procs[HWGL_FN_GetIntegerv]);
    if (!p_genBuf || !p_bindBuf || !p_bufData || !p_getInt) return false;

    if (!ctx->client_vbo) p_genBuf(1, &ctx->client_vbo);
    if (has_idx && !ctx->client_ebo) p_genBuf(1, &ctx->client_ebo);

    GLint prev_vbo = 0, prev_cat = GL_TEXTURE0;
    p_getInt(GL_ARRAY_BUFFER_BINDING, &prev_vbo);

    bool touched_tex = false;
    for (uint32_t i = 0; i < attr_cnt; i++) {
        if (attrs[i].kind == HWGL_ATTR_TEX_COORD) { touched_tex = true; break; }
    }
    if (touched_tex) p_getInt(GL_CLIENT_ACTIVE_TEXTURE, &prev_cat);

    if (attr_cnt && blob) {
        /* Compute required VBO capacity covering every attribute slice placed at base_vertex * stride. */
        uint64_t need_cap = 0;
        std::vector<uint64_t> vbo_offs(attr_cnt, 0ull);
        for (uint32_t i = 0; i < attr_cnt; i++) {
            const auto &a = attrs[i];
            if (uint64_t(a.data_offset) + a.data_bytes > data_bytes) return false;
            uint64_t base_off = uint64_t(a.base_vertex) * uint64_t(a.stride);
            need_cap = (need_cap + 15ull) & ~15ull;
            if (base_off == 0) {
                vbo_offs[i] = need_cap;
                need_cap += align4(a.data_bytes);
            } else {
                uint64_t rel_base = (need_cap > base_off) ? ((need_cap - base_off + 15ull) & ~15ull) : 0ull;
                vbo_offs[i] = rel_base + base_off;
                need_cap = std::max(need_cap, vbo_offs[i] + a.data_bytes);
            }
        }
        p_bindBuf(GL_ARRAY_BUFFER, ctx->client_vbo);
        if (need_cap <= (32ull << 20)) {
            p_bufData(GL_ARRAY_BUFFER, GLsizeiptr(need_cap), nullptr, GL_STREAM_DRAW);
            for (uint32_t i = 0; i < attr_cnt; i++) {
                const auto &a = attrs[i];
                if (a.data_bytes) p_bufSub(GL_ARRAY_BUFFER, GLintptr(vbo_offs[i]), GLsizeiptr(a.data_bytes), blob + a.data_offset);
                uint64_t ptr_off = vbo_offs[i] - uint64_t(a.base_vertex) * uint64_t(a.stride);
                const GLvoid *ptr = reinterpret_cast<const GLvoid *>(uintptr_t(ptr_off));
                switch (a.kind) {
                    case HWGL_ATTR_VERTEX:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLint, GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_VertexPointer]))
                            f(a.size, a.type, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_NORMAL:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_NormalPointer]))
                            f(a.type, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_COLOR:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLint, GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_ColorPointer]))
                            f(a.size, a.type, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_SECONDARY_COLOR:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLint, GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_SecondaryColorPointer]))
                            f(a.size, a.type, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_INDEX:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_IndexPointer]))
                            f(a.type, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_FOG_COORD:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_FogCoordPointer]))
                            f(a.type, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_EDGE_FLAG:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLsizei, const GLvoid *)>(procs[HWGL_FN_EdgeFlagPointer]))
                            f(GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_TEX_COORD:
                        if (auto fc = reinterpret_cast<void (APIENTRY *)(GLenum)>(procs[HWGL_FN_ClientActiveTexture]))
                            fc(GL_TEXTURE0 + a.index);
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLint, GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_TexCoordPointer]))
                            f(a.size, a.type, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_GENERIC_FLOAT:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *)>(procs[HWGL_FN_VertexAttribPointer]))
                            f(a.index, a.size, a.type, a.normalized, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_GENERIC_INT:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_VertexAttribIPointer]))
                            f(a.index, a.size, a.type, GLsizei(a.stride), ptr);
                        break;
                    case HWGL_ATTR_GENERIC_DOUBLE:
                        if (auto f = reinterpret_cast<void (APIENTRY *)(GLuint, GLint, GLenum, GLsizei, const GLvoid *)>(procs[HWGL_FN_VertexAttribLPointer]))
                            f(a.index, a.size, a.type, GLsizei(a.stride), ptr);
                        break;
                    default:
                        break;
                }
            }
        }
        p_bindBuf(GL_ARRAY_BUFFER, GLuint(prev_vbo));
        if (touched_tex) {
            if (auto fc = reinterpret_cast<void (APIENTRY *)(GLenum)>(procs[HWGL_FN_ClientActiveTexture]))
                fc(GLenum(prev_cat));
        }
    }

    if (has_idx) {
        if (uint64_t(idx_off) + idx_bytes > data_bytes) return false;
        GLint prev_ebo = 0;
        p_getInt(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prev_ebo);
        ctx->saved_ebo = GLuint(prev_ebo);
        ctx->restore_ebo_after_draw = true;
        p_bindBuf(GL_ELEMENT_ARRAY_BUFFER, ctx->client_ebo);
        p_bufData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx_bytes), idx_bytes ? blob + idx_off : nullptr, GL_STREAM_DRAW);
    }
    return true;
}

static bool handle_map_buffer_read(ChannelState &cs, uint32_t seq, Reader &r) {
    uint32_t ctx_id = 0, target = 0, buf_id = 0, access = 0, is_range = 0;
    int64_t off = 0, len = 0;
    if (!r.read(ctx_id) || !r.read(target) || !r.read(buf_id) || !r.read(access) ||
        !r.read(is_range) || !r.read(off) || !r.read(len)) return false;

    hwgl_map_buffer_reply rep{};
    rep.status = 0;

    HwGlHostCtx *ctx = cs.ensure_current(ctx_id);
    if (!ctx) {
        rep.status = -1;
        return send_msg(cs.chan, cs.generation, HWGL_OP_MAP_BUFFER_READ, seq, -1, 0u,
                        &rep, sizeof(rep), nullptr, 0u);
    }

    void *const *procs = g_drv.procs;
    auto p_getNamed64 = reinterpret_cast<void (APIENTRY *)(GLuint, GLenum, GLint64 *)>(
        procs[HWGL_FN_GetNamedBufferParameteri64v]);
    auto p_get64 = reinterpret_cast<void (APIENTRY *)(GLenum, GLenum, GLint64 *)>(
        procs[HWGL_FN_GetBufferParameteri64v]);
    auto p_get32 = reinterpret_cast<void (APIENTRY *)(GLenum, GLenum, GLint *)>(
        procs[HWGL_FN_GetBufferParameteriv]);
    auto p_bind = reinterpret_cast<void (APIENTRY *)(GLenum, GLuint)>(procs[HWGL_FN_BindBuffer]);
    auto p_getInt = reinterpret_cast<void (APIENTRY *)(GLenum, GLint *)>(procs[HWGL_FN_GetIntegerv]);
    auto p_getNamedSub = reinterpret_cast<void (APIENTRY *)(GLuint, GLintptr, GLsizeiptr, GLvoid *)>(
        procs[HWGL_FN_GetNamedBufferSubData]);
    auto p_getSub = reinterpret_cast<void (APIENTRY *)(GLenum, GLintptr, GLsizeiptr, GLvoid *)>(
        procs[HWGL_FN_GetBufferSubData]);

    int64_t buf_sz = 0;
    GLenum bind_target = target ? target : GL_COPY_READ_BUFFER;
    GLint prev_bind = 0;
    bool temp_bound = false;
    if (buf_id && (!p_getNamed64 || !p_getNamedSub)) {
        if (p_getInt && p_bind) {
            p_getInt(GL_COPY_READ_BUFFER_BINDING, &prev_bind);
            p_bind(GL_COPY_READ_BUFFER, buf_id);
            bind_target = GL_COPY_READ_BUFFER;
            temp_bound = true;
        }
    }

    if (buf_id && p_getNamed64) {
        GLint64 v = 0;
        p_getNamed64(buf_id, GL_BUFFER_SIZE, &v);
        buf_sz = v;
    } else if (p_get64) {
        GLint64 v = 0;
        p_get64(bind_target, GL_BUFFER_SIZE, &v);
        buf_sz = v;
    } else if (p_get32) {
        GLint v = 0;
        p_get32(bind_target, GL_BUFFER_SIZE, &v);
        buf_sz = v;
    }

    if (!is_range) {
        off = 0;
        len = buf_sz;
    }
    if (off < 0 || len < 0 || off + len > buf_sz || len > (64ll << 20)) {
        if (temp_bound && p_bind) p_bind(GL_COPY_READ_BUFFER, GLuint(prev_bind));
        rep.status = -1;
        return send_msg(cs.chan, cs.generation, HWGL_OP_MAP_BUFFER_READ, seq, -1, 0u,
                        &rep, sizeof(rep), nullptr, 0u);
    }

    bool need_read = false;
    if (!is_range) {
        need_read = (access != GL_WRITE_ONLY) && len > 0;
    } else {
        bool read_bit = (access & GL_MAP_READ_BIT) != 0;
        bool inv_bit = (access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT)) != 0;
        need_read = read_bit || (!inv_bit && len > 0 && !(access & GL_MAP_UNSYNCHRONIZED_BIT) &&
                                 !(access == GL_MAP_WRITE_BIT));
    }

    std::vector<uint8_t> data;
    if (need_read) {
        data.resize(size_t(len), 0u);
        if (buf_id && !temp_bound && p_getNamedSub) {
            p_getNamedSub(buf_id, GLintptr(off), GLsizeiptr(len), data.data());
        } else if (p_getSub) {
            p_getSub(bind_target, GLintptr(off), GLsizeiptr(len), data.data());
        } else {
            auto p_mapRange = reinterpret_cast<void *(APIENTRY *)(GLenum, GLintptr, GLsizeiptr, GLbitfield)>(
                procs[HWGL_FN_MapBufferRange]);
            auto p_unmap = reinterpret_cast<GLboolean (APIENTRY *)(GLenum)>(procs[HWGL_FN_UnmapBuffer]);
            if (p_mapRange && p_unmap) {
                void *m = p_mapRange(bind_target, GLintptr(off), GLsizeiptr(len), GL_MAP_READ_BIT);
                if (m) {
                    memcpy(data.data(), m, size_t(len));
                    p_unmap(bind_target);
                }
            }
        }
    }
    if (temp_bound && p_bind) p_bind(GL_COPY_READ_BUFFER, GLuint(prev_bind));

    rep.total_length = len;
    rep.data_bytes = uint32_t(data.size());
    return send_msg(cs.chan, cs.generation, HWGL_OP_MAP_BUFFER_READ, seq, 0, 0u,
                    &rep, sizeof(rep), data.data(), data.size());
}

static bool handle_map_buffer_write(ChannelState &cs, Reader &r) {
    uint32_t ctx_id = 0, target = 0, buf_id = 0, pad = 0;
    int64_t off = 0, len = 0;
    if (!r.read(ctx_id) || !r.read(target) || !r.read(buf_id) || !r.read(pad) ||
        !r.read(off) || !r.read(len)) return false;
    if (len < 0 || len > (64ll << 20)) return false;
    const uint8_t *data = len ? r.view(align4(size_t(len))) : nullptr;
    if (len && !data) return false;

    HwGlHostCtx *ctx = cs.ensure_current(ctx_id);
    if (!ctx || len == 0) return true;

    void *const *procs = g_drv.procs;
    auto p_namedSub = reinterpret_cast<void (APIENTRY *)(GLuint, GLintptr, GLsizeiptr, const GLvoid *)>(
        procs[HWGL_FN_NamedBufferSubData]);
    auto p_sub = reinterpret_cast<void (APIENTRY *)(GLenum, GLintptr, GLsizeiptr, const GLvoid *)>(
        procs[HWGL_FN_BufferSubData]);
    if (buf_id && p_namedSub) {
        p_namedSub(buf_id, GLintptr(off), GLsizeiptr(len), data);
    } else if (buf_id && p_sub) {
        auto p_getInt = reinterpret_cast<void (APIENTRY *)(GLenum, GLint *)>(procs[HWGL_FN_GetIntegerv]);
        auto p_bind = reinterpret_cast<void (APIENTRY *)(GLenum, GLuint)>(procs[HWGL_FN_BindBuffer]);
        GLint prev = 0;
        if (p_getInt && p_bind) {
            p_getInt(GL_COPY_WRITE_BUFFER_BINDING, &prev);
            p_bind(GL_COPY_WRITE_BUFFER, buf_id);
            p_sub(GL_COPY_WRITE_BUFFER, GLintptr(off), GLsizeiptr(len), data);
            p_bind(GL_COPY_WRITE_BUFFER, GLuint(prev));
        }
    } else if (p_sub && target) {
        p_sub(target, GLintptr(off), GLsizeiptr(len), data);
    }
    return true;
}

static void write_caps_and_strings(Writer &w, const DriverMeta &meta) {
    if (!meta.caps.empty()) w.put(meta.caps.data(), meta.caps.size() * sizeof(hwgl_cap_kv));
    w.put(meta.vendor.data(), meta.vendor.size());
    w.put(meta.renderer.data(), meta.renderer.size());
    w.put(meta.version_str.data(), meta.version_str.size());
    w.put(meta.glsl_str.data(), meta.glsl_str.size());
    w.put(meta.ext_str.data(), meta.ext_str.size());
}

static bool dispatch_single_msg(ChannelState &cs, const hwgl_msg &hdr, const uint8_t *msg,
                                size_t msg_len, int depth) {
    const uint8_t *payload = msg + sizeof(hwgl_msg);
    size_t plen = msg_len - sizeof(hwgl_msg);
    Reader r(payload, plen);

    switch (hdr.op) {
        case HWGL_OP_CREATE_CONTEXT: {
            if (msg_len < sizeof(hwgl_create_context)) return false;
            hwgl_create_context req{};
            memcpy(&req, msg, sizeof(req));
            HwGlHostCtx *share = req.share_ctx_id ? cs.find_ctx(req.share_ctx_id) : nullptr;
            struct hwgl_ctx_cfg cfg{
                req.profile,
                req.major ? req.major : 1u,
                req.minor,
                req.ctx_flags,
                req.width ? req.width : 1u,
                req.height ? req.height : 1u,
            };
            void *drv_ctx = g_drv.drv->ops->create_context(g_drv.drv, &cfg, share ? share->drv_ctx : nullptr);
            hwgl_create_context_reply rep{};
            if (!drv_ctx) {
                rep.status = -1;
                return send_msg(cs.chan, cs.generation, HWGL_OP_CREATE_CONTEXT, hdr.seq, -1, 0u,
                                &rep, sizeof(rep), nullptr, 0u);
            }
            auto hc = std::make_unique<HwGlHostCtx>();
            hc->ctx_id = req.ctx_id;
            hc->drv_ctx = drv_ctx;
            hc->width = cfg.width;
            hc->height = cfg.height;

            DriverMeta meta;
            HwGlHostCtx *prev = cs.current_ctx_id ? cs.find_ctx(cs.current_ctx_id) : nullptr;
            g_drv.drv->ops->make_current(g_drv.drv, drv_ctx, cfg.width, cfg.height);
            query_context_meta(g_drv.drv, g_drv.procs, drv_ctx, meta);
            if (prev) g_drv.drv->ops->make_current(g_drv.drv, prev->drv_ctx, prev->width, prev->height);
            else g_drv.drv->ops->make_current(g_drv.drv, nullptr, 0u, 0u);

            cs.ctxs[req.ctx_id] = std::move(hc);

            Writer tail;
            write_caps_and_strings(tail, meta);
            rep.status = 0;
            rep.server_flags = meta.direct_available ? HWGL_SERVER_DIRECT_WINDOW : 0u;
            rep.caps_count = uint32_t(meta.caps.size());
            rep.vendor_bytes = uint32_t(meta.vendor.size());
            rep.renderer_bytes = uint32_t(meta.renderer.size());
            rep.version_str_bytes = uint32_t(meta.version_str.size());
            rep.glsl_str_bytes = uint32_t(meta.glsl_str.size());
            rep.ext_str_bytes = uint32_t(meta.ext_str.size());
            return send_msg(cs.chan, cs.generation, HWGL_OP_CREATE_CONTEXT, hdr.seq, 0, 0u,
                            &rep, sizeof(rep), tail.data(), tail.size());
        }

        case HWGL_OP_DESTROY_CONTEXT: {
            if (msg_len < sizeof(hwgl_ctx_op)) return false;
            hwgl_ctx_op req{};
            memcpy(&req, msg, sizeof(req));
            auto it = cs.ctxs.find(req.ctx_id);
            if (it != cs.ctxs.end()) {
                HwGlHostCtx *hc = it->second.get();
                if (hc->client_vbo || hc->client_ebo) {
                    g_drv.drv->ops->make_current(g_drv.drv, hc->drv_ctx, hc->width, hc->height);
                    auto p_delBuf = reinterpret_cast<void (APIENTRY *)(GLsizei, const GLuint *)>(
                        g_drv.procs[HWGL_FN_DeleteBuffers]);
                    if (p_delBuf) {
                        GLuint bufs[2]{hc->client_vbo, hc->client_ebo};
                        for (GLuint b : bufs) if (b) p_delBuf(1, &b);
                    }
                    cs.current_ctx_id = hc->ctx_id;
                }
                if (cs.current_ctx_id == req.ctx_id) {
                    g_drv.drv->ops->make_current(g_drv.drv, nullptr, 0u, 0u);
                    cs.current_ctx_id = 0;
                }
                g_drv.drv->ops->destroy_context(g_drv.drv, hc->drv_ctx);
                cs.ctxs.erase(it);
            }
            if (hdr.flags & HWGL_FLAG_SYNC) {
                hwgl_status_reply rep{};
                return send_msg(cs.chan, cs.generation, HWGL_OP_DESTROY_CONTEXT, hdr.seq, 0, 0u,
                                &rep, sizeof(rep), nullptr, 0u);
            }
            return true;
        }

        case HWGL_OP_MAKE_CURRENT: {
            if (msg_len < sizeof(hwgl_make_current)) return false;
            hwgl_make_current req{};
            memcpy(&req, msg, sizeof(req));
            bool ok = true;
            if (req.ctx_id == 0) {
                ok = g_drv.drv->ops->make_current(g_drv.drv, nullptr, 0u, 0u);
                cs.current_ctx_id = 0;
            } else {
                HwGlHostCtx *hc = cs.find_ctx(req.ctx_id);
                if (!hc) ok = false;
                else {
                    uint32_t w = req.width ? req.width : hc->width;
                    uint32_t h = req.height ? req.height : hc->height;
                    ok = g_drv.drv->ops->make_current(g_drv.drv, hc->drv_ctx, w, h);
                    if (ok) {
                        hc->width = w;
                        hc->height = h;
                        cs.current_ctx_id = req.ctx_id;
                    }
                }
            }
            if (hdr.flags & HWGL_FLAG_SYNC) {
                hwgl_status_reply rep{};
                rep.status = ok ? 0 : -1;
                return send_msg(cs.chan, cs.generation, HWGL_OP_MAKE_CURRENT, hdr.seq, rep.status, 0u,
                                &rep, sizeof(rep), nullptr, 0u);
            }
            return true;
        }

        case HWGL_OP_RESIZE: {
            if (msg_len < sizeof(hwgl_resize)) return false;
            hwgl_resize req{};
            memcpy(&req, msg, sizeof(req));
            HwGlHostCtx *hc = cs.ensure_current(req.ctx_id);
            bool ok = hc && req.width && req.height &&
                      g_drv.drv->ops->resize(g_drv.drv, hc->drv_ctx, req.width, req.height);
            if (ok) { hc->width = req.width; hc->height = req.height; }
            if (hdr.flags & HWGL_FLAG_SYNC) {
                hwgl_status_reply rep{};
                rep.status = ok ? 0 : -1;
                return send_msg(cs.chan, cs.generation, HWGL_OP_RESIZE, hdr.seq, rep.status, 0u,
                                &rep, sizeof(rep), nullptr, 0u);
            }
            return true;
        }

        case HWGL_OP_CURSOR: {
            if (msg_len < sizeof(hwgl_cursor)) return false;
            hwgl_cursor cur{};
            memcpy(&cur, msg, sizeof(cur));
            if (cur.width && cur.height && cur.width <= 64u && cur.height <= 64u) {
                uint64_t need = uint64_t(cur.width) * cur.height * 4ull;
                if (msg_len >= sizeof(cur) + need) {
                    hwgpu_host_set_cursor_shape(cs.slot, cur.width, cur.height, cur.hot_x, cur.hot_y,
                                                msg + sizeof(cur));
                }
            }
            return true;
        }

        case HWGL_OP_PRESENT: {
            if (msg_len < sizeof(hwgl_present)) return false;
            hwgl_present req{};
            memcpy(&req, msg, sizeof(req));
            const bool want_reply = (hdr.flags & HWGL_FLAG_SYNC) != 0;
            HwGlHostCtx *hc = cs.ensure_current(req.ctx_id);
            hwgl_present_reply rep{};
            if (!hc) {
                rep.status = -1;
                return want_reply ? send_msg(cs.chan, cs.generation, HWGL_OP_PRESENT, hdr.seq, -1, 0u,
                                             &rep, sizeof(rep), nullptr, 0u) : true;
            }
            if (++hc->diag_present_frames >= 240) {
                LOGI("channel %u: calls/240 presents glFlush=%u glFinish=%u clientWaitSync=%u waitSync=%u",
                     cs.slot, hc->diag_flush_calls, hc->diag_finish_calls,
                     hc->diag_client_wait_calls, hc->diag_wait_calls);
                hc->diag_present_frames = hc->diag_flush_calls = hc->diag_finish_calls = 0;
                hc->diag_client_wait_calls = hc->diag_wait_calls = 0;
            }
            struct hwgl_present_info pi{};
            pi.x = req.x;
            pi.y = req.y;
            pi.width = req.width ? req.width : hc->width;
            pi.height = req.height ? req.height : hc->height;
            memcpy(pi.crop, req.crop, sizeof(pi.crop));
            pi.swap_interval = req.swap_interval;
            pi.flags = req.flags;

            bool want_direct = (req.flags & HWGL_PRESENT_DIRECT_WINDOW) &&
                               g_drv.drv->ops->direct_available(g_drv.drv, hc->drv_ctx);
            bool was_direct = false;
            std::vector<uint8_t> readback;
            if (want_direct) {
                if (!g_drv.drv->ops->present(g_drv.drv, hc->drv_ctx, cs.chan, cs.slot, cs.generation,
                                             &pi, &was_direct, nullptr))
                    return false;
            }
            if (!was_direct) {
                // An asynchronous present is only valid for a direct surface. Never fall back to
                // a large readback whose reply the guest intentionally will not wait for.
                if (!want_reply) {
                    LOGW("async present was not direct (channel %u)", cs.slot);
                    return true;
                }
                pi.flags &= ~uint32_t(HWGL_PRESENT_DIRECT_WINDOW);
                pi.flags |= HWGL_PRESENT_READBACK;
                uint64_t rbytes = uint64_t(pi.width) * pi.height * 4ull;
                if (rbytes > (64ull << 20)) return false;
                readback.resize(size_t(rbytes), 0u);
                if (!g_drv.drv->ops->present(g_drv.drv, hc->drv_ctx, cs.chan, cs.slot, cs.generation,
                                             &pi, &was_direct, readback.data()))
                    return false;
            }
            if (pi.width != hc->width || pi.height != hc->height) {
                hc->width = pi.width;
                hc->height = pi.height;
            }
            rep.status = 0;
            rep.width = pi.width;
            rep.height = pi.height;
            rep.data_bytes = uint32_t(readback.size());
            return want_reply ? send_msg(cs.chan, cs.generation, HWGL_OP_PRESENT, hdr.seq, 0, 0u,
                                         &rep, sizeof(rep), readback.data(), readback.size()) : true;
        }

        case HWGL_OP_BATCH: {
            if (depth > 0 || msg_len < sizeof(hwgl_batch)) return false;
            hwgl_batch batch{};
            memcpy(&batch, msg, sizeof(batch));
            Reader br(msg + sizeof(hwgl_batch), msg_len - sizeof(hwgl_batch));
            for (uint32_t i = 0; i < batch.count; i++) {
                const uint8_t *sub_p = br.p;
                hwgl_msg sub{};
                if (!br.read(sub)) return false;
                if (sub.magic != HWGL_MAGIC || sub.size < sizeof(hwgl_msg) || (sub.size & 3u) ||
                    sub.size - sizeof(hwgl_msg) > br.left)
                    return false;
                if (!br.skip(sub.size - sizeof(hwgl_msg))) return false;
                if (!dispatch_single_msg(cs, sub, sub_p, sub.size, depth + 1)) return false;
            }
            return true;
        }

        case HWGL_OP_RESOLVE_PROC: {
            if (msg_len < sizeof(hwgl_resolve_proc)) return false;
            hwgl_resolve_proc req{};
            memcpy(&req, msg, sizeof(req));
            const uint8_t *np = (req.name_bytes && msg_len >= sizeof(req) + align4(req.name_bytes))
                                    ? (msg + sizeof(req))
                                    : nullptr;
            std::string name;
            if (np) name.assign(reinterpret_cast<const char *>(np), strnlen(reinterpret_cast<const char *>(np), req.name_bytes));
            void *p = !name.empty() && g_drv.drv->ops->get_proc
                          ? g_drv.drv->ops->get_proc(g_drv.drv, name.c_str())
                          : nullptr;
            hwgl_resolve_proc_reply rep{};
            rep.status = 0;
            rep.available = p ? 1u : 0u;
            rep.func_id = find_canon_func_id(name.c_str());
            return send_msg(cs.chan, cs.generation, HWGL_OP_RESOLVE_PROC, hdr.seq, 0, 0u,
                            &rep, sizeof(rep), nullptr, 0u);
        }

        case HWGL_OP_UPLOAD_CLIENT_ARRAYS:
            return handle_upload_client_arrays(cs, r);

        case HWGL_OP_MAP_BUFFER_READ:
            return handle_map_buffer_read(cs, hdr.seq, r);

        case HWGL_OP_MAP_BUFFER_WRITE:
            return handle_map_buffer_write(cs, r);

        case HWGL_OP_CALL: {
            if (msg_len < sizeof(hwgl_call)) return false;
            hwgl_call call{};
            memcpy(&call, msg, sizeof(call));
            HwGlHostCtx *hc = cs.ensure_current(call.ctx_id);
            Writer out;
            uint64_t ret_bits = 0;
            bool want_reply = (hdr.flags & HWGL_FLAG_SYNC) != 0;
            Reader cr(msg + sizeof(hwgl_call), msg_len - sizeof(hwgl_call));
            bool ok = true;
            if (hc) {
                ok = hwgl_dispatch_call(hc, g_drv.procs, call.func_id, cr, out, ret_bits, want_reply);
                if (hc->restore_ebo_after_draw && is_draw_func_id(call.func_id)) {
                    if (auto p_bind = reinterpret_cast<void (APIENTRY *)(GLenum, GLuint)>(
                            g_drv.procs[HWGL_FN_BindBuffer])) {
                        p_bind(GL_ELEMENT_ARRAY_BUFFER, hc->saved_ebo);
                    }
                    hc->restore_ebo_after_draw = false;
                }
            }
            if (!ok) return false;
            if (want_reply) {
                hwgl_call_reply rep{};
                rep.status = hc ? 0 : -1;
                rep.out_bytes = uint32_t(out.size());
                rep.ret_bits = ret_bits;
                return send_msg(cs.chan, cs.generation, HWGL_OP_CALL, hdr.seq, rep.status, 0u,
                                &rep, sizeof(rep), out.data(), out.size());
            }
            return true;
        }

        default:
            LOGW("unknown HwGL op %u", hdr.op);
            return false;
    }
}

static void name_thread(const std::string &exe) {
    if (exe.empty()) return;
    size_t slash = exe.find_last_of("\\/");
    std::string base = (slash == std::string::npos) ? exe : exe.substr(slash + 1);
    std::string tname = "hwgl:" + base;
    if (tname.size() > 15) tname.resize(15);
    prctl(PR_SET_NAME, tname.c_str(), 0, 0, 0);
}

static bool send_hello_reply(ChannelState &cs, uint32_t seq, int32_t status) {
    const DriverMeta &m = g_drv.default_meta;
    Writer tail;
    if (status == 0) {
        if (!m.func_bitmap.empty()) tail.put(m.func_bitmap.data(), m.func_bitmap.size());
        write_caps_and_strings(tail, m);
    }
    hwgl_hello_reply rep{};
    rep.status = status;
    rep.version = HWGL_VERSION;
    rep.schema_hash = HWGL_SCHEMA_HASH;
    if (status == 0) {
        rep.server_flags = m.direct_available ? HWGL_SERVER_DIRECT_WINDOW : 0u;
        rep.func_bitmap_bytes = uint32_t(m.func_bitmap.size());
        rep.caps_count = uint32_t(m.caps.size());
        rep.vendor_bytes = uint32_t(m.vendor.size());
        rep.renderer_bytes = uint32_t(m.renderer.size());
        rep.version_str_bytes = uint32_t(m.version_str.size());
        rep.glsl_str_bytes = uint32_t(m.glsl_str.size());
        rep.ext_str_bytes = uint32_t(m.ext_str.size());
    }
    return send_msg(cs.chan, cs.generation, HWGL_OP_HELLO, seq, status, 0u,
                    &rep, sizeof(rep), tail.data(), tail.size());
}

static void serve_loop(ChannelState &cs) {
    std::vector<uint8_t> msg;
    for (;;) {
        hwgl_msg hdr{};
        if (!hwgpu_read_all(cs.chan, cs.generation, 0, &hdr, sizeof(hdr))) break;
        if (hdr.magic != HWGL_MAGIC || hdr.size < sizeof(hwgl_msg) || (hdr.size & 3u) || hdr.size > HWGL_MAX_MSG) {
            LOGW("channel %u: bad header magic=0x%x size=%u op=%u", cs.slot, hdr.magic, hdr.size, hdr.op);
            break;
        }
        msg.resize(hdr.size);
        memcpy(msg.data(), &hdr, sizeof(hdr));
        if (hdr.size > sizeof(hdr) &&
            !hwgpu_read_all(cs.chan, cs.generation, 0, msg.data() + sizeof(hdr), hdr.size - sizeof(hdr))) {
            break;
        }

        bool ok = false;
        if (g_drv.serialize_calls) {
            std::lock_guard<std::mutex> sl(g_drv.serialize_mu);
            ok = dispatch_single_msg(cs, hdr, msg.data(), msg.size(), 0);
        } else {
            ok = dispatch_single_msg(cs, hdr, msg.data(), msg.size(), 0);
        }
        if (!ok) {
            LOGW("channel %u: dispatch failed op=%u", cs.slot, hdr.op);
            break;
        }
        if (msg.capacity() > (4u << 20)) std::vector<uint8_t>().swap(msg);
    }

    auto cleanup = [&]() {
        if (g_drv.drv) {
            if (cs.current_ctx_id) {
                g_drv.drv->ops->make_current(g_drv.drv, nullptr, 0u, 0u);
                cs.current_ctx_id = 0;
            }
            for (auto &kv : cs.ctxs) {
                if (kv.second && kv.second->drv_ctx)
                    g_drv.drv->ops->destroy_context(g_drv.drv, kv.second->drv_ctx);
            }
        }
        cs.ctxs.clear();
        hwgpu_host_hide_game_buffer(cs.slot);
    };
    if (g_drv.serialize_calls) {
        std::lock_guard<std::mutex> sl(g_drv.serialize_mu);
        cleanup();
    } else {
        cleanup();
    }
    LOGI("channel %u closed", cs.slot);
}

}  // namespace

extern "C" __attribute__((visibility("default")))
void hwgl_serve(void *chan, uint32_t slot, uint32_t generation, const uint8_t *first, size_t first_len) {
    if (!first || first_len < sizeof(hwgl_msg)) return;
    hwgl_msg hdr{};
    memcpy(&hdr, first, sizeof(hdr));
    if (hdr.magic != HWGL_MAGIC || hdr.op != HWGL_OP_HELLO || hdr.size < sizeof(hwgl_hello) ||
        hdr.size < first_len || hdr.size > HWGL_MAX_MSG || (hdr.size & 3u)) {
        LOGW("channel %u: invalid HwGL hello prefix (magic=0x%x op=%u size=%u)",
             slot, hdr.magic, hdr.op, hdr.size);
        return;
    }

    std::vector<uint8_t> msg(hdr.size);
    memcpy(msg.data(), first, first_len);
    if (hdr.size > first_len &&
        !hwgpu_read_all(chan, generation, 0, msg.data() + first_len, hdr.size - first_len)) {
        return;
    }

    hwgl_hello hello{};
    memcpy(&hello, msg.data(), sizeof(hello));
    if (hello.version != HWGL_VERSION || hello.schema_hash != HWGL_SCHEMA_HASH ||
        hello.path_bytes > 4096u || sizeof(hello) + align4(hello.path_bytes) > msg.size()) {
        LOGW("channel %u: hello version/schema mismatch (ver=%u hash=0x%x expected=0x%x)",
             slot, hello.version, hello.schema_hash, HWGL_SCHEMA_HASH);
        ChannelState err_cs{chan, slot, generation};
        send_hello_reply(err_cs, hdr.seq, -1);
        return;
    }

    std::string exe_path;
    if (hello.path_bytes) {
        const char *p = reinterpret_cast<const char *>(msg.data() + sizeof(hello));
        exe_path.assign(p, strnlen(p, hello.path_bytes));
    }

    if (hwgpu_host_role() == 0) {
        char conf[128];
        snprintf(conf, sizeof(conf), "hwgl:%u:%u:%u:%u:%u:%u",
                 hdr.seq, hello.pid, hello.width, hello.height, hello.flags, hello.schema_hash);
        if (!hwgpu_host_handoff(slot, generation, exe_path.c_str(), conf)) {
            LOGW("channel %u: handoff to :games failed for %s", slot, exe_path.c_str());
            return;
        }
        LOGI("channel %u: handed off %s to :games", slot, exe_path.c_str());
        return;
    }

    hwgpu_host_set_current_program(exe_path.c_str());
    name_thread(exe_path);
    {
        std::lock_guard<std::mutex> lk(g_drv.mu);
        if (!init_driver_locked()) {
            ChannelState err_cs{chan, slot, generation};
            send_hello_reply(err_cs, hdr.seq, -1);
            return;
        }
    }

    ChannelState cs;
    cs.chan = chan;
    cs.slot = slot;
    cs.generation = generation;
    if (!send_hello_reply(cs, hdr.seq, 0)) return;
    serve_loop(cs);
}

extern "C" __attribute__((visibility("default")))
void hwgl_adopt(void *chan, uint32_t slot, uint32_t generation, const char *exe, const char *conf) {
    uint32_t seq = 0, pid = 0, w = 0, h = 0, flags = 0, schema_hash = 0;
    if (!conf || sscanf(conf, "hwgl:%u:%u:%u:%u:%u:%u", &seq, &pid, &w, &h, &flags, &schema_hash) != 6) {
        LOGW("channel %u: malformed adopt conf '%s'", slot, conf ? conf : "");
        return;
    }
    std::string exe_str(exe ? exe : "");
    hwgpu_host_set_current_program(exe_str.c_str());
    name_thread(exe_str);
    {
        std::lock_guard<std::mutex> lk(g_drv.mu);
        if (!init_driver_locked()) {
            ChannelState err_cs{chan, slot, generation};
            send_hello_reply(err_cs, seq, -1);
            return;
        }
    }
    LOGI("channel %u: adopted %s (pid=%u %ux%u driver=%s)",
         slot, exe_str.empty() ? "<unknown>" : exe_str.c_str(), pid, w, h,
         g_drv.drv && g_drv.drv->ops->name ? g_drv.drv->ops->name : "?");

    ChannelState cs;
    cs.chan = chan;
    cs.slot = slot;
    cs.generation = generation;
    if (!send_hello_reply(cs, seq, 0)) return;
    serve_loop(cs);
}
