/* HwGL wire protocol (docs/VULKAN-OPENGL-FORWARDING-PLAN.md): thin OpenGL ICD in Windows
 * (gpu/guest/hwgl -> hwopengl.dll / hwopengl_x86.dll) to pluggable phone-side OpenGL drivers
 * (gpu/host/hwgl -> libhwgl.so -> libhwgl_zink.so | libhwgl_gladio.so | user ICD) over a
 * HyperWin GPU channel (gpu/include/hwgpu_ring.h).
 *
 * Rules:
 *  - Every message starts with struct hwgl_msg (16 bytes, size a multiple of 4, little-endian).
 *  - Fixed-width fields only (no size_t, long, or raw pointers across 32/64-bit guests & host).
 *  - All GL functions go through HWGL_OP_CALL with generated func_id + signature metadata from
 *    Mesa's GL XML registry; HWGL_OP_RESOLVE_PROC extends beyond the static XML if the active
 *    host driver supports additional extensions.
 */
#ifndef HYPERWIN_HW_GL_H
#define HYPERWIN_HW_GL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HWGL_MAGIC    0x4C475748u /* "HWGL" little-endian */
#define HWGL_VERSION  1u

/* Messages may stream across the 1 MiB TX / 512 KiB RX ring; cap single logical message at 64 MiB. */
#define HWGL_MAX_MSG  (64u << 20)

/* hwgl_msg.flags */
#define HWGL_FLAG_REPLY (1u << 0)
#define HWGL_FLAG_SYNC  (1u << 1)
#define HWGL_FLAG_ERROR (1u << 2)

/* hwgl_hello_reply / hwgl_create_context_reply server_flags */
#define HWGL_SERVER_DIRECT_WINDOW (1u << 0)

/* hwgl_present.flags */
#define HWGL_PRESENT_DIRECT_WINDOW (1u << 0)
#define HWGL_PRESENT_READBACK      (1u << 1)

/* Wire pointer sentinels for 32-bit/64-bit safe pointer parameters */
#define HWGL_PTR_NULL   0xFFFFFFFFu
#define HWGL_PTR_OFFSET 0xFFFFFFFEu /* followed by uint64_t integer offset (VBO/EBO/PBO) */

enum hwgl_op {
    HWGL_OP_HELLO                 = 1,
    HWGL_OP_CREATE_CONTEXT        = 2,
    HWGL_OP_DESTROY_CONTEXT       = 3,
    HWGL_OP_MAKE_CURRENT          = 4,
    HWGL_OP_RESIZE                = 5,
    HWGL_OP_PRESENT               = 6,
    HWGL_OP_CURSOR                = 7,
    HWGL_OP_BATCH                 = 8,
    HWGL_OP_CALL                  = 9,
    HWGL_OP_RESOLVE_PROC          = 10,
    HWGL_OP_UPLOAD_CLIENT_ARRAYS  = 11,
    HWGL_OP_MAP_BUFFER_READ       = 12,
    HWGL_OP_MAP_BUFFER_WRITE      = 13,
};

struct hwgl_msg {
    uint32_t size;  /* total bytes including this 16-byte header, multiple of 4 */
    uint32_t magic; /* HWGL_MAGIC */
    uint16_t op;    /* enum hwgl_op */
    uint16_t flags; /* HWGL_FLAG_* */
    uint32_t seq;   /* guest request sequence number */
};

/* Must be >= sizeof(uint32_t) + sizeof(vgpu_hdr) == 28 bytes for hwgpu_host prefix handoff. */
struct hwgl_hello {
    struct hwgl_msg hdr;
    uint32_t version;     /* HWGL_VERSION */
    uint32_t pid;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t schema_hash; /* HWGL_SCHEMA_HASH from gen_gl.py */
    uint32_t path_bytes;  /* UTF-8 guest executable path follows, align4 */
    uint32_t pad;
};

struct hwgl_cap_kv {
    uint32_t pname;
    uint32_t pad;
    int64_t  val;
};

struct hwgl_hello_reply {
    struct hwgl_msg hdr;
    int32_t  status;            /* 0 = ok, non-zero = error */
    uint32_t version;
    uint32_t schema_hash;
    uint32_t server_flags;      /* HWGL_SERVER_* */
    uint32_t func_bitmap_bytes; /* align4((HWGL_FN_COUNT + 7) / 8) */
    uint32_t caps_count;
    uint32_t vendor_bytes;
    uint32_t renderer_bytes;
    uint32_t version_str_bytes;
    uint32_t glsl_str_bytes;
    uint32_t ext_str_bytes;
    uint32_t pad;
    /* Followed by:
     *   uint8_t func_bitmap[func_bitmap_bytes]
     *   struct hwgl_cap_kv caps[caps_count]
     *   vendor string   (align4(vendor_bytes))
     *   renderer string (align4(renderer_bytes))
     *   version string  (align4(version_str_bytes))
     *   glsl string     (align4(glsl_str_bytes))
     *   extensions str  (align4(ext_str_bytes))
     */
};

struct hwgl_create_context {
    struct hwgl_msg hdr;
    uint32_t ctx_id;
    uint32_t share_ctx_id; /* 0 = unshared */
    uint32_t profile;      /* 0 = compatibility, 1 = core */
    uint32_t major;
    uint32_t minor;
    uint32_t ctx_flags;
    uint32_t width;
    uint32_t height;
};

struct hwgl_create_context_reply {
    struct hwgl_msg hdr;
    int32_t  status;
    uint32_t server_flags;
    uint32_t caps_count;
    uint32_t vendor_bytes;
    uint32_t renderer_bytes;
    uint32_t version_str_bytes;
    uint32_t glsl_str_bytes;
    uint32_t ext_str_bytes;
    /* Followed by caps[caps_count] and aligned strings (same order as hwgl_hello_reply). */
};

struct hwgl_ctx_op {
    struct hwgl_msg hdr;
    uint32_t ctx_id;
    uint32_t pad;
};

struct hwgl_make_current {
    struct hwgl_msg hdr;
    uint32_t ctx_id; /* 0 = release current */
    uint32_t width;
    uint32_t height;
    uint32_t pad;
};

struct hwgl_resize {
    struct hwgl_msg hdr;
    uint32_t ctx_id;
    uint32_t width;
    uint32_t height;
    uint32_t pad;
};

struct hwgl_status_reply {
    struct hwgl_msg hdr;
    int32_t  status;
    uint32_t value;
};

struct hwgl_present {
    struct hwgl_msg hdr;
    uint32_t ctx_id;
    int32_t  swap_interval;
    uint32_t flags;         /* HWGL_PRESENT_* */
    int32_t  x;
    int32_t  y;
    uint32_t width;
    uint32_t height;
    uint32_t crop[4];       /* left, top, right, bottom in surface pixels */
};

struct hwgl_present_reply {
    struct hwgl_msg hdr;
    int32_t  status;
    uint32_t width;
    uint32_t height;
    uint32_t data_bytes; /* 0 for direct window present, else width * height * 4 RGBA */
    /* Followed by align4(data_bytes) RGBA pixels */
};

struct hwgl_cursor {
    struct hwgl_msg hdr;
    uint32_t width;
    uint32_t height;
    int32_t  hot_x;
    int32_t  hot_y;
    /* Followed by width * height * 4 RGBA pixels */
};

struct hwgl_batch {
    struct hwgl_msg hdr;
    uint32_t count;
    uint32_t pad;
    /* Followed by count packed sub-messages, each starting with hwgl_msg */
};

struct hwgl_call {
    struct hwgl_msg hdr;
    uint32_t ctx_id;
    uint32_t func_id;
    /* Followed by generated fixed-width arguments + inline pointer payloads */
};

struct hwgl_call_reply {
    struct hwgl_msg hdr;
    int32_t  status;
    uint32_t out_bytes;
    uint64_t ret_bits;
    /* Followed by align4(out_bytes) of output payloads */
};

struct hwgl_resolve_proc {
    struct hwgl_msg hdr;
    uint32_t name_bytes;
    uint32_t pad;
    /* Followed by align4(name_bytes) NUL-terminated UTF-8 function name */
};

struct hwgl_resolve_proc_reply {
    struct hwgl_msg hdr;
    int32_t  status;
    uint32_t available; /* 1 if host driver exposes proc */
    uint32_t func_id;   /* canonical func_id in schema if known, else 0 */
    uint32_t pad;
};

enum hwgl_client_attr_kind {
    HWGL_ATTR_VERTEX         = 0,
    HWGL_ATTR_NORMAL         = 1,
    HWGL_ATTR_COLOR          = 2,
    HWGL_ATTR_SECONDARY_COLOR = 3,
    HWGL_ATTR_INDEX          = 4,
    HWGL_ATTR_FOG_COORD      = 5,
    HWGL_ATTR_EDGE_FLAG      = 6,
    HWGL_ATTR_TEX_COORD      = 7,
    HWGL_ATTR_GENERIC_FLOAT  = 8,
    HWGL_ATTR_GENERIC_INT    = 9,
    HWGL_ATTR_GENERIC_DOUBLE = 10,
};

struct hwgl_client_attr_desc {
    uint32_t kind;        /* enum hwgl_client_attr_kind */
    uint32_t index;       /* attribute index or texture unit */
    int32_t  size;        /* components 1..4 or GL_BGRA */
    uint32_t type;        /* GLenum element type */
    uint8_t  normalized;
    uint8_t  pad[3];
    uint32_t stride;      /* byte stride in uploaded buffer */
    uint32_t divisor;     /* instanced divisor */
    uint32_t base_vertex; /* vertex index at which uploaded slice begins */
    uint32_t data_offset; /* byte offset into trailing blob */
    uint32_t data_bytes;  /* byte count of uploaded slice */
};

struct hwgl_upload_client_arrays {
    struct hwgl_msg hdr;
    uint32_t ctx_id;
    uint32_t attr_count;
    uint32_t has_indices;
    uint32_t index_offset; /* byte offset into trailing blob */
    uint32_t index_bytes;
    uint32_t data_bytes;   /* total byte length of trailing blob */
    /* Followed by:
     *   struct hwgl_client_attr_desc attrs[attr_count]
     *   align4(data_bytes) raw attribute + index payload
     */
};

struct hwgl_map_buffer_req {
    struct hwgl_msg hdr;
    uint32_t ctx_id;
    uint32_t target;    /* GLenum target, or 0 when buffer_id != 0 */
    uint32_t buffer_id; /* DSA buffer id, or 0 to use target */
    uint32_t access;    /* access enum or GLbitfield */
    uint32_t is_range;  /* 0 = Map[Named]Buffer, 1 = Map[Named]BufferRange */
    int64_t  offset;
    int64_t  length;
};

struct hwgl_map_buffer_reply {
    struct hwgl_msg hdr;
    int32_t  status;
    uint32_t data_bytes;
    int64_t  total_length; /* actual mapped length */
    /* Followed by align4(data_bytes) initial contents */
};

struct hwgl_write_buffer_range {
    struct hwgl_msg hdr;
    uint32_t ctx_id;
    uint32_t target;    /* GLenum target, or 0 when buffer_id != 0 */
    uint32_t buffer_id; /* DSA buffer id, or 0 to use target */
    uint32_t pad;
    int64_t  offset;
    int64_t  length;
    /* Followed by align4(length) bytes */
};

#ifdef __cplusplus
}
#endif

#endif /* HYPERWIN_HW_GL_H */
