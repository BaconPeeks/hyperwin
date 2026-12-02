/* Client-side vertex array packing, pixel-store/VAO/buffer shadow state for HwGL guest ICD. */
#include "hwgl_internal.h"

static GLuint attr_elem_size(const HwGlClientAttrState &a) {
    uint32_t comps = (a.size == GL_BGRA) ? 4u : (a.size > 0 ? uint32_t(a.size) : 4u);
    return comps * hwgl_gltype_bytes(a.type);
}

GLuint hwgl_effective_elem_stride(const HwGlClientAttrState &a) {
    if (a.stride > 0) return GLuint(a.stride);
    return attr_elem_size(a);
}

template <typename Fn>
static void for_each_attr(HwGlVaoState &vao, Fn &&fn) {
    fn(HWGL_ATTR_VERTEX, 0u, vao.vertex);
    fn(HWGL_ATTR_NORMAL, 0u, vao.normal);
    fn(HWGL_ATTR_COLOR, 0u, vao.color);
    fn(HWGL_ATTR_SECONDARY_COLOR, 0u, vao.secondary_color);
    fn(HWGL_ATTR_INDEX, 0u, vao.index);
    fn(HWGL_ATTR_FOG_COORD, 0u, vao.fog_coord);
    fn(HWGL_ATTR_EDGE_FLAG, 0u, vao.edge_flag);
    for (uint32_t i = 0; i < 8u; i++) fn(HWGL_ATTR_TEX_COORD, i, vao.tex_coord[i]);
    for (uint32_t i = 0; i < 32u; i++) fn(vao.generic[i].generic_kind, i, vao.generic[i]);
}

bool hwgl_has_client_arrays(HwGlContext *ctx) {
    if (!ctx) return false;
    bool any = false;
    for_each_attr(ctx->vao(), [&](uint32_t, uint32_t, const HwGlClientAttrState &a) {
        if (a.enabled && a.is_client && a.pointer != nullptr) any = true;
    });
    return any;
}

static bool scan_index_range(const void *indices, GLsizei count, GLenum type,
                             uint32_t &out_min, uint32_t &out_max) {
    out_min = UINT32_MAX;
    out_max = 0;
    if (!indices || count <= 0) {
        out_min = 0;
        return false;
    }
    if (type == GL_UNSIGNED_BYTE) {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(indices);
        for (GLsizei i = 0; i < count; i++) {
            uint32_t v = p[i];
            if (v < out_min) out_min = v;
            if (v > out_max) out_max = v;
        }
        return true;
    }
    if (type == GL_UNSIGNED_SHORT) {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(indices);
        for (GLsizei i = 0; i < count; i++) {
            uint32_t v = p[i];
            if (v < out_min) out_min = v;
            if (v > out_max) out_max = v;
        }
        return true;
    }
    if (type == GL_UNSIGNED_INT) {
        const uint32_t *p = reinterpret_cast<const uint32_t *>(indices);
        for (GLsizei i = 0; i < count; i++) {
            uint32_t v = p[i];
            if (v < out_min) out_min = v;
            if (v > out_max) out_max = v;
        }
        return true;
    }
    out_min = 0;
    return false;
}

bool hwgl_build_client_upload(HwGlContext *ctx, HwGlWriter &out_msg,
                              bool is_indexed, GLint &first, GLsizei count,
                              GLenum index_type, const void *&indices, GLint basevertex,
                              GLsizei instance_count, bool &out_used_client_ebo) {
    out_used_client_ebo = false;
    if (!ctx) return false;

    HwGlVaoState &vao = ctx->vao();
    GLuint ebo = vao.ebo;
    bool need_client_idx = is_indexed && (ebo == 0) && (indices != nullptr) && (count > 0);

    bool any_client_attr = false;
    bool any_vbo_attr = false;
    for_each_attr(vao, [&](uint32_t, uint32_t, const HwGlClientAttrState &a) {
        if (!a.enabled || !a.pointer) return;
        if (a.is_client) any_client_attr = true;
        else any_vbo_attr = true;
    });

    if (!need_client_idx && !any_client_attr) return false;

    /* Scan client index buffer when needed so we only upload touched client vertex range. */
    uint32_t idx_min = 0, idx_max = 0;
    bool have_range = false;
    if (!is_indexed) {
        if (count > 0) {
            idx_min = first >= 0 ? uint32_t(first) : 0u;
            idx_max = idx_min + uint32_t(count) - 1u;
            have_range = true;
        }
    } else if (ebo == 0 && indices != nullptr && count > 0) {
        have_range = scan_index_range(indices, count, index_type, idx_min, idx_max);
    } else if (ebo != 0 && any_client_attr) {
        /* EBO is on the host; see if guest shadows it, else query via GetBufferSubData. */
        uint32_t it_sz = hwgl_gltype_bytes(index_type);
        uint64_t off = uint64_t(uintptr_t(indices));
        uint64_t need = uint64_t(count) * it_sz;
        auto mit = ctx->mapped_buffers.find(ebo);
        if (mit != ctx->mapped_buffers.end() && off >= uint64_t(mit->second.offset) &&
            off + need <= uint64_t(mit->second.offset) + mit->second.shadow.size()) {
            const uint8_t *p = mit->second.shadow.data() + (off - uint64_t(mit->second.offset));
            have_range = scan_index_range(p, count, index_type, idx_min, idx_max);
        } else if (need > 0 && need <= (8u << 20)) {
            std::vector<uint8_t> tmp(size_t(need), 0u);
            HwGlWriter gr;
            hwgl_begin_call(gr, ctx->ctx_id, HWGL_FN_GetBufferSubData, 1);
            gr.write(uint32_t(GL_ELEMENT_ARRAY_BUFFER));
            gr.write(int64_t(off));
            gr.write(int64_t(need));
            gr.write(uint32_t(1u));
            uint64_t rb_ret = 0;
            std::vector<uint8_t> rbuf;
            if (hwgl_send_sync_call(ctx, gr, rb_ret, rbuf)) {
                HwGlReader rr(rbuf.data(), rbuf.size());
                uint32_t ob = 0;
                if (rr.read(ob) && ob == need) {
                    const uint8_t *vp = rr.view(hwgl_align4(ob));
                    if (vp) have_range = scan_index_range(vp, count, index_type, idx_min, idx_max);
                }
            }
        }
    }

    int64_t noninst_start = 0, noninst_end = -1;
    if (have_range) {
        noninst_start = int64_t(idx_min) + (is_indexed ? int64_t(basevertex) : 0ll);
        noninst_end = int64_t(idx_max) + (is_indexed ? int64_t(basevertex) : 0ll);
        if (noninst_start < 0) noninst_start = 0;
    }

    /* If non-indexed DrawArrays has only client attribs and first > 0, rebase first -> 0 cleanly. */
    bool rebase_first_zero = (!is_indexed && !any_vbo_attr && first > 0);
    uint32_t noninst_base_vertex = rebase_first_zero ? 0u : uint32_t(noninst_start);
    if (rebase_first_zero) first = 0;

    std::vector<hwgl_client_attr_desc> descs;
    std::vector<uint8_t> blob;

    if (any_client_attr && count > 0) {
        for_each_attr(vao, [&](uint32_t kind, uint32_t index, const HwGlClientAttrState &a) {
            if (!a.enabled || !a.is_client || !a.pointer) return;
            GLuint stride = hwgl_effective_elem_stride(a);
            GLuint esz = attr_elem_size(a);
            uint64_t v_start = 0, v_cnt = 0;
            uint32_t send_base_vertex = 0;
            if (a.divisor > 0) {
                uint64_t inst = instance_count > 0 ? uint64_t(instance_count) : 1ull;
                v_start = 0;
                v_cnt = (inst + a.divisor - 1ull) / a.divisor;
                send_base_vertex = 0;
            } else if (have_range && noninst_end >= noninst_start) {
                v_start = uint64_t(noninst_start);
                v_cnt = uint64_t(noninst_end - noninst_start + 1ll);
                send_base_vertex = noninst_base_vertex;
            } else {
                return;
            }
            if (!v_cnt || v_cnt > (16ull << 20)) return;
            /* Last element only reads esz bytes even if stride > esz! */
            uint64_t slice_bytes = (v_cnt - 1ull) * stride + esz;
            if (slice_bytes > (32ull << 20)) return;

            size_t blob_off = (blob.size() + 15u) & ~15u;
            blob.resize(blob_off, 0u);
            const uint8_t *src = reinterpret_cast<const uint8_t *>(a.pointer) + v_start * stride;
            blob.insert(blob.end(), src, src + size_t(slice_bytes));

            hwgl_client_attr_desc desc{};
            desc.kind = kind;
            desc.index = index;
            desc.size = a.size;
            desc.type = a.type;
            desc.normalized = a.normalized;
            desc.stride = stride;
            desc.divisor = a.divisor;
            desc.base_vertex = send_base_vertex;
            desc.data_offset = uint32_t(blob_off);
            desc.data_bytes = uint32_t(slice_bytes);
            descs.push_back(desc);
        });
    }

    uint32_t idx_blob_off = 0, idx_blob_bytes = 0;
    if (need_client_idx) {
        size_t off = (blob.size() + 3u) & ~3u;
        blob.resize(off, 0u);
        uint32_t it_sz = hwgl_gltype_bytes(index_type);
        uint64_t ibytes = uint64_t(count) * it_sz;
        const uint8_t *src = reinterpret_cast<const uint8_t *>(indices);
        blob.insert(blob.end(), src, src + size_t(ibytes));
        idx_blob_off = uint32_t(off);
        idx_blob_bytes = uint32_t(ibytes);
        indices = nullptr;
        out_used_client_ebo = true;
    }

    if (descs.empty() && !out_used_client_ebo) return false;

    hwgl_begin_msg(out_msg, HWGL_OP_UPLOAD_CLIENT_ARRAYS, 0u, sizeof(hwgl_upload_client_arrays));
    auto *hdr = reinterpret_cast<hwgl_upload_client_arrays *>(out_msg.data());
    hdr->ctx_id = ctx->ctx_id;
    hdr->attr_count = uint32_t(descs.size());
    hdr->has_indices = out_used_client_ebo ? 1u : 0u;
    hdr->index_offset = idx_blob_off;
    hdr->index_bytes = idx_blob_bytes;
    hdr->data_bytes = uint32_t(blob.size());
    if (!descs.empty()) out_msg.put_raw(descs.data(), descs.size() * sizeof(hwgl_client_attr_desc));
    if (!blob.empty()) out_msg.put(blob.data(), blob.size());
    return true;
}

void hwgl_state_bind_buffer(HwGlContext *ctx, GLenum target, GLuint buffer) {
    if (!ctx) return;
    if (target == GL_ELEMENT_ARRAY_BUFFER) {
        ctx->vao().ebo = buffer;
    }
    ctx->bound_buffers[target] = buffer;
}

void hwgl_state_delete_buffers(HwGlContext *ctx, GLsizei n, const GLuint *buffers) {
    if (!ctx || n <= 0 || !buffers) return;
    for (GLsizei i = 0; i < n; i++) {
        GLuint b = buffers[i];
        if (!b) continue;
        for (auto &kv : ctx->bound_buffers) {
            if (kv.second == b) kv.second = 0;
        }
        ctx->mapped_buffers.erase(b);
        for (auto &vkv : ctx->vaos) {
            HwGlVaoState &v = vkv.second;
            if (v.ebo == b) v.ebo = 0;
            for_each_attr(v, [&](uint32_t, uint32_t, HwGlClientAttrState &a) {
                if (!a.is_client && a.vbo == b) a.vbo = 0;
            });
        }
    }
}

void *hwgl_state_map_buffer(HwGlContext *ctx, GLenum target, GLuint buffer_id,
                            GLbitfield access, bool is_range, int64_t offset, int64_t length) {
    if (!ctx) return nullptr;
    GLuint real_id = buffer_id ? buffer_id : ctx->bound_buf(target);
    if (!real_id) return nullptr;

    HwGlWriter req;
    hwgl_begin_msg(req, HWGL_OP_MAP_BUFFER_READ, HWGL_FLAG_SYNC, sizeof(hwgl_map_buffer_req));
    auto *m = reinterpret_cast<hwgl_map_buffer_req *>(req.data());
    m->ctx_id = ctx->ctx_id;
    m->target = target;
    m->buffer_id = buffer_id;
    m->access = access;
    m->is_range = is_range ? 1u : 0u;
    m->offset = offset;
    m->length = length;

    std::vector<uint8_t> rbuf;
    if (!hwgl_send_raw_sync(req, rbuf) || rbuf.size() < sizeof(hwgl_map_buffer_reply)) return nullptr;
    hwgl_map_buffer_reply rep{};
    memcpy(&rep, rbuf.data(), sizeof(rep));
    if (rep.status != 0 || rep.total_length < 0 || rep.total_length > (64ll << 20)) return nullptr;

    HwGlMappedBuffer mb{};
    mb.buffer_id = real_id;
    mb.target = target;
    mb.access = access;
    mb.is_range = is_range;
    mb.offset = is_range ? offset : 0;
    mb.length = rep.total_length;
    if (!is_range) {
        mb.write_on_unmap = (access != GL_READ_ONLY);
        mb.flush_explicit = false;
    } else {
        mb.flush_explicit = (access & GL_MAP_FLUSH_EXPLICIT_BIT) != 0;
        mb.write_on_unmap = ((access & GL_MAP_WRITE_BIT) != 0) && !mb.flush_explicit;
    }
    mb.shadow.resize(size_t(rep.total_length), 0u);
    if (rep.data_bytes > 0 && sizeof(rep) + rep.data_bytes <= rbuf.size()) {
        uint32_t cp = std::min<uint32_t>(rep.data_bytes, uint32_t(mb.shadow.size()));
        memcpy(mb.shadow.data(), rbuf.data() + sizeof(rep), cp);
    }
    auto &slot = ctx->mapped_buffers[real_id];
    slot = std::move(mb);
    return slot.shadow.empty() ? reinterpret_cast<void *>(1) : slot.shadow.data();
}

static void send_write_buffer_range(HwGlContext *ctx, GLenum target, GLuint buffer_id,
                                    int64_t offset, int64_t length, const uint8_t *data) {
    if (!ctx || length <= 0 || !data) return;
    HwGlWriter req;
    hwgl_begin_msg(req, HWGL_OP_MAP_BUFFER_WRITE, 0u, sizeof(hwgl_write_buffer_range));
    auto *w = reinterpret_cast<hwgl_write_buffer_range *>(req.data());
    w->ctx_id = ctx->ctx_id;
    w->target = target;
    w->buffer_id = buffer_id;
    w->offset = offset;
    w->length = length;
    req.put(data, size_t(length));
    hwgl_send_async_call(ctx, req);
}

GLboolean hwgl_state_unmap_buffer(HwGlContext *ctx, GLenum target, GLuint buffer_id) {
    if (!ctx) return GL_FALSE;
    GLuint real_id = buffer_id ? buffer_id : ctx->bound_buf(target);
    auto it = ctx->mapped_buffers.find(real_id);
    if (it == ctx->mapped_buffers.end()) return GL_FALSE;
    if (it->second.write_on_unmap && it->second.length > 0) {
        send_write_buffer_range(ctx, target, buffer_id, it->second.offset,
                                it->second.length, it->second.shadow.data());
    }
    ctx->mapped_buffers.erase(it);
    return GL_TRUE;
}

void hwgl_state_flush_mapped(HwGlContext *ctx, GLenum target, GLuint buffer_id,
                             int64_t offset, int64_t length) {
    if (!ctx || offset < 0 || length <= 0) return;
    GLuint real_id = buffer_id ? buffer_id : ctx->bound_buf(target);
    auto it = ctx->mapped_buffers.find(real_id);
    if (it == ctx->mapped_buffers.end()) return;
    if (uint64_t(offset) + uint64_t(length) > it->second.shadow.size()) return;
    send_write_buffer_range(ctx, target, buffer_id, it->second.offset + offset, length,
                            it->second.shadow.data() + offset);
}
