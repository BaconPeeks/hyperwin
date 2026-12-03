/* HwVk's wire format (docs/VULKAN-OPENGL-FORWARDING-PLAN.md): Vulkan 1.1/1.2 calls from a thin
 * Windows ICD (vulkan_hwvk.dll) to the phone's Vulkan stack (gpu/host/hwvk -> libhwvk.so ->
 * MaliVK / layers / libvulkan.so), over a HyperWin GPU channel (gpu/include/hwgpu_ring.h).
 *
 * A channel speaks HwVk when its first message has magic == HWVK_MAGIC ("HWVK"). Every message
 * starts with struct hwvk_msg (16 bytes, size a multiple of 4). Client assigns uint32_t object IDs
 * so creation calls need no reply and batch freely.
 */
#ifndef HYPERWIN_HW_VK_H
#define HYPERWIN_HW_VK_H

#include <stdint.h>
#include <stddef.h>

#define HWVK_MAGIC    0x4B565748u   /* "HWVK" little endian */
#define HWVK_VERSION  2u

/* hwvk_msg.flags */
#define HWVK_NO_REPLY 0x0001u   /* host sends no answer */
#define HWVK_REPLY    0x8000u   /* set on every answer from host */

/* Maximum single message payload (ring is 2 MiB; keep individual messages <= 1.5 MiB) */
#define HWVK_MAX_MSG  (1536u << 10)

struct hwvk_msg {
    uint32_t size;   /* total bytes including this header, multiple of 4 */
    uint32_t magic;  /* HWVK_MAGIC */
    uint16_t op;     /* HWVK_OP_* */
    uint16_t flags;  /* HWVK_NO_REPLY / HWVK_REPLY */
    uint32_t seq;    /* request sequence number */
};

struct hwvk_reply {
    struct hwvk_msg hdr;
    int32_t result;  /* VkResult */
    uint32_t pad;
};

/* Opcodes */
enum hwvk_op {
    /* Control */
    HWVK_OP_HELLO = 0x0001,
    HWVK_OP_BATCH = 0x0002,
    HWVK_OP_PING  = 0x0003,

    /* Device & Queue */
    HWVK_OP_CREATE_DEVICE    = 0x0010,
    HWVK_OP_DESTROY_DEVICE   = 0x0011,
    HWVK_OP_DEVICE_WAIT_IDLE = 0x0012,
    HWVK_OP_QUEUE_WAIT_IDLE  = 0x0013,

    /* Memory */
    HWVK_OP_ALLOC_MEMORY     = 0x0020,
    HWVK_OP_FREE_MEMORY      = 0x0021,
    HWVK_OP_MEM_WRITE        = 0x0022,
    HWVK_OP_MEM_READ         = 0x0023,
    HWVK_OP_GET_STAGE        = 0x0024,
    HWVK_OP_MEM_READ_STAGE   = 0x0025,
    HWVK_OP_ALLOC_SHARED_MEM = 0x0026,
    HWVK_OP_SYNC_SHARED_MEM  = 0x0027,

    /* Buffers, Images, Views, Samplers */
    HWVK_OP_CREATE_BUFFER              = 0x0030,
    HWVK_OP_DESTROY_BUFFER             = 0x0031,
    HWVK_OP_BIND_BUFFER_MEMORY         = 0x0032,
    HWVK_OP_GET_BUFFER_MEM_REQ         = 0x0033,
    HWVK_OP_CREATE_IMAGE               = 0x0034,
    HWVK_OP_DESTROY_IMAGE              = 0x0035,
    HWVK_OP_BIND_IMAGE_MEMORY          = 0x0036,
    HWVK_OP_GET_IMAGE_MEM_REQ          = 0x0037,
    HWVK_OP_GET_IMAGE_SUBRES_LAYOUT    = 0x0038,
    HWVK_OP_CREATE_IMAGE_VIEW          = 0x0039,
    HWVK_OP_DESTROY_IMAGE_VIEW         = 0x003A,
    HWVK_OP_CREATE_BUFFER_VIEW         = 0x003B,
    HWVK_OP_DESTROY_BUFFER_VIEW        = 0x003C,
    HWVK_OP_CREATE_SAMPLER             = 0x003D,
    HWVK_OP_DESTROY_SAMPLER            = 0x003E,
    HWVK_OP_GET_DEVICE_IMAGE_SUBRES_LAYOUT = 0x003F,
    HWVK_OP_GET_RENDERING_AREA_GRANULARITY = 0x0040,

    /* Shaders, Descriptors, RenderPasses, Framebuffers, Pipelines */
    HWVK_OP_CREATE_SHADER_MODULE       = 0x0050,
    HWVK_OP_DESTROY_SHADER_MODULE      = 0x0051,
    HWVK_OP_CREATE_DESC_SET_LAYOUT     = 0x0052,
    HWVK_OP_DESTROY_DESC_SET_LAYOUT    = 0x0053,
    HWVK_OP_CREATE_PIPELINE_LAYOUT     = 0x0054,
    HWVK_OP_DESTROY_PIPELINE_LAYOUT    = 0x0055,
    HWVK_OP_CREATE_DESC_POOL           = 0x0056,
    HWVK_OP_DESTROY_DESC_POOL          = 0x0057,
    HWVK_OP_RESET_DESC_POOL            = 0x0058,
    HWVK_OP_ALLOC_DESC_SETS            = 0x0059,
    HWVK_OP_FREE_DESC_SETS             = 0x005A,
    HWVK_OP_UPDATE_DESC_SETS           = 0x005B,
    HWVK_OP_CREATE_RENDER_PASS         = 0x005C,
    HWVK_OP_DESTROY_RENDER_PASS        = 0x005D,
    HWVK_OP_CREATE_FRAMEBUFFER         = 0x005E,
    HWVK_OP_DESTROY_FRAMEBUFFER        = 0x005F,
    HWVK_OP_CREATE_PIPELINE_CACHE      = 0x0060,
    HWVK_OP_DESTROY_PIPELINE_CACHE     = 0x0061,
    HWVK_OP_CREATE_GRAPHICS_PIPELINE   = 0x0062,
    HWVK_OP_CREATE_COMPUTE_PIPELINE    = 0x0063,
    HWVK_OP_DESTROY_PIPELINE           = 0x0064,

    /* Sync, Queries, Command Buffers */
    HWVK_OP_CREATE_FENCE           = 0x0080,
    HWVK_OP_DESTROY_FENCE          = 0x0081,
    HWVK_OP_RESET_FENCES           = 0x0082,
    HWVK_OP_WAIT_FOR_FENCES        = 0x0083,
    HWVK_OP_GET_FENCE_STATUS       = 0x0084,
    HWVK_OP_CREATE_SEMAPHORE       = 0x0085,
    HWVK_OP_DESTROY_SEMAPHORE      = 0x0086,
    HWVK_OP_SEMAPHORE_GET_VALUE    = 0x008A,
    HWVK_OP_SEMAPHORE_SIGNAL       = 0x008B,
    HWVK_OP_SEMAPHORE_WAIT         = 0x008C,
    HWVK_OP_CREATE_QUERY_POOL      = 0x0087,
    HWVK_OP_DESTROY_QUERY_POOL     = 0x0088,
    HWVK_OP_GET_QUERY_POOL_RESULTS = 0x0089,
    HWVK_OP_CREATE_CMD_POOL        = 0x0090,
    HWVK_OP_DESTROY_CMD_POOL       = 0x0091,
    HWVK_OP_RESET_CMD_POOL         = 0x0092,
    HWVK_OP_CB_RECORD              = 0x0093,
    HWVK_OP_CB_FREE                = 0x0094,
    HWVK_OP_QUEUE_SUBMIT           = 0x0095,

    /* Swapchain & Present */
    HWVK_OP_CREATE_SWAPCHAIN       = 0x00A0,
    HWVK_OP_DESTROY_SWAPCHAIN      = 0x00A1,
    HWVK_OP_QUEUE_PRESENT          = 0x00A2,
};

/* Command buffer stream records (inside HWVK_OP_CB_RECORD) */
enum hwvk_cmd_id {
    HWVK_CMD_BEGIN_RENDER_PASS = 1,
    HWVK_CMD_NEXT_SUBPASS,
    HWVK_CMD_END_RENDER_PASS,
    HWVK_CMD_BIND_PIPELINE,
    HWVK_CMD_SET_VIEWPORT,
    HWVK_CMD_SET_SCISSOR,
    HWVK_CMD_SET_LINE_WIDTH,
    HWVK_CMD_SET_DEPTH_BIAS,
    HWVK_CMD_SET_BLEND_CONSTANTS,
    HWVK_CMD_SET_DEPTH_BOUNDS,
    HWVK_CMD_SET_STENCIL_COMPARE_MASK,
    HWVK_CMD_SET_STENCIL_WRITE_MASK,
    HWVK_CMD_SET_STENCIL_REFERENCE,
    HWVK_CMD_BIND_DESC_SETS,
    HWVK_CMD_BIND_INDEX_BUFFER,
    HWVK_CMD_BIND_VERTEX_BUFFERS,
    HWVK_CMD_DRAW,
    HWVK_CMD_DRAW_INDEXED,
    HWVK_CMD_DRAW_INDIRECT,
    HWVK_CMD_DRAW_INDEXED_INDIRECT,
    HWVK_CMD_DISPATCH,
    HWVK_CMD_DISPATCH_INDIRECT,
    HWVK_CMD_COPY_BUFFER,
    HWVK_CMD_COPY_IMAGE,
    HWVK_CMD_BLIT_IMAGE,
    HWVK_CMD_COPY_BUFFER_TO_IMAGE,
    HWVK_CMD_COPY_IMAGE_TO_BUFFER,
    HWVK_CMD_UPDATE_BUFFER,
    HWVK_CMD_FILL_BUFFER,
    HWVK_CMD_CLEAR_COLOR_IMAGE,
    HWVK_CMD_CLEAR_DEPTH_STENCIL_IMAGE,
    HWVK_CMD_CLEAR_ATTACHMENTS,
    HWVK_CMD_RESOLVE_IMAGE,
    HWVK_CMD_PIPELINE_BARRIER,
    HWVK_CMD_PUSH_CONSTANTS,
    HWVK_CMD_BEGIN_QUERY,
    HWVK_CMD_END_QUERY,
    HWVK_CMD_RESET_QUERY_POOL,
    HWVK_CMD_WRITE_TIMESTAMP,
    HWVK_CMD_COPY_QUERY_POOL_RESULTS,
    HWVK_CMD_EXECUTE_COMMANDS,
    HWVK_CMD_BEGIN_RENDERING,
    HWVK_CMD_END_RENDERING,
    HWVK_CMD_BIND_INDEX_BUFFER2,
};

struct hwvk_cmd_hdr {
    uint16_t cmd;
    uint16_t pad;
    uint32_t size; /* total bytes including this 8-byte header, multiple of 4 */
};

/* ---- HELLO ---- */

#define HWVK_MAX_QUEUE_FAMILIES 8u
#define HWVK_FORMAT_CACHE_COUNT 185u  /* VK_FORMAT_UNDEFINED (0) .. VK_FORMAT_ASTC_12x12_SRGB_BLOCK (184) */
#define HWVK_MAX_EXTENSIONS     128u

struct hwvk_hello {
    struct hwvk_msg hdr;
    uint32_t version;
    uint32_t pid;
    uint32_t path_bytes;   /* UTF-8 program path follows, padded to 4 */
    uint32_t reserved;
};

struct hwvk_ext_prop {
    char name[256];
    uint32_t spec_version;
};

struct hwvk_fmt_prop {
    uint32_t linear;
    uint32_t optimal;
    uint32_t buffer;
};

/* Followed by:
 *   VkPhysicalDeviceProperties        (props_size bytes)
 *   VkPhysicalDeviceFeatures          (feats_size bytes)
 *   VkPhysicalDeviceMemoryProperties  (mem_size bytes)
 *   VkQueueFamilyProperties[queue_family_count]
 *   hwvk_fmt_prop[format_count]
 *   hwvk_ext_prop[ext_count]
 */
struct hwvk_hello_reply {
    struct hwvk_msg hdr;
    int32_t  result;
    uint32_t version;
    uint32_t api_version;
    uint32_t props_size;
    uint32_t feats_size;
    uint32_t mem_size;
    uint32_t queue_family_count;
    uint32_t format_count;
    uint32_t ext_count;
    uint32_t has_ext_mem_host;
    uint64_t fence_heap_offset;
    uint64_t fence_heap_size;
    /* Extended Vulkan 1.1/1.2 properties & features queried once at HELLO */
    uint32_t subgroup_size;
    uint32_t subgroup_stages;
    uint32_t subgroup_ops;
    uint32_t subgroup_quad_all_stages;
    uint32_t max_per_set_descriptors;
    uint32_t driver_id;
    uint64_t max_memory_allocation_size;
    char     driver_name[256];
    char     driver_info[256];
    uint8_t  device_uuid[16];
    uint8_t  driver_uuid[16];
    uint32_t max_vtx_attrib_divisor;
    uint32_t ext_flags; /* bitmask of supported 1.1/EXT feature flags */
    uint32_t maintenance5_props; /* HWVK_MAINT5_PROP_* */
    uint32_t max_custom_border_color_samplers;
};

#define HWVK_FEAT_16BIT_STORAGE         (1u << 0)
#define HWVK_FEAT_8BIT_STORAGE          (1u << 1)
#define HWVK_FEAT_SHADER_F16            (1u << 2)
#define HWVK_FEAT_SHADER_INT8           (1u << 3)
#define HWVK_FEAT_UBO_STD_LAYOUT        (1u << 4)
#define HWVK_FEAT_SCALAR_BLOCK_LAYOUT   (1u << 5)
#define HWVK_FEAT_TIMELINE_SEMAPHORE    (1u << 6)
#define HWVK_FEAT_SHADER_DRAW_PARAMS    (1u << 7)
#define HWVK_FEAT_VAR_PTRS              (1u << 8)
#define HWVK_FEAT_MULTIVIEW             (1u << 9)
#define HWVK_FEAT_SAMPLER_YCBCR         (1u << 10)
#define HWVK_FEAT_VTX_DIVISOR           (1u << 11)
#define HWVK_FEAT_DEPTH_CLIP_ENABLE     (1u << 12)
#define HWVK_FEAT_EXT_DYN_STATE         (1u << 13)
#define HWVK_FEAT_CUSTOM_BORDER_COLOR   (1u << 14)
#define HWVK_FEAT_TRANSFORM_FEEDBACK    (1u << 15)
#define HWVK_FEAT_LINE_RAST_RECT        (1u << 16)
#define HWVK_FEAT_LINE_RAST_BRESENHAM   (1u << 17)
#define HWVK_FEAT_ROBUSTNESS2_NULL_DESC (1u << 18)
#define HWVK_FEAT_DYNAMIC_RENDERING     (1u << 19)
#define HWVK_FEAT_MAINTENANCE5          (1u << 20)

#define HWVK_MAINT5_PROP_EARLY_MSAA_COVERAGE (1u << 0)
#define HWVK_MAINT5_PROP_EARLY_SAMPLE_MASK   (1u << 1)
#define HWVK_MAINT5_PROP_DEPTH_STENCIL_SWIZZLE (1u << 2)
#define HWVK_MAINT5_PROP_POLYGON_MODE_POINT_SIZE (1u << 3)
#define HWVK_MAINT5_PROP_NONSTRICT_THIN_LINES (1u << 4)
#define HWVK_MAINT5_PROP_NONSTRICT_WIDE_LINES (1u << 5)

/* ---- Device & Queue ---- */

struct hwvk_queue_req {
    uint32_t family_index;
    uint32_t queue_count;
    uint32_t first_queue_id;  /* client assigns consecutive IDs [first_queue_id .. +queue_count) */
    uint32_t pad;
};

/* Followed by:
 *   hwvk_queue_req[queue_req_count]
 *   enabled_features (feats_size bytes, 0 if none)
 *   ext_count * 256-byte null-terminated extension names
 */
struct hwvk_create_device {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t queue_req_count;
    uint32_t feats_size;
    uint32_t ext_count;
};

struct hwvk_id_op {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t id;
};

/* ---- Memory ---- */

struct hwvk_alloc_memory {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t mem_id;
    uint64_t size;
    uint32_t memory_type_index;
    uint32_t dedicated_image_id;
    uint32_t dedicated_buffer_id;
    uint32_t pad;
};

struct hwvk_mem_io {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t mem_id;
    uint64_t offset;
    uint64_t size;
    /* For MEM_WRITE: size bytes follow (padded to 4). */
};

struct hwvk_stage_reply {
    struct hwvk_msg hdr;
    int32_t  result;
    uint32_t pad;
    uint64_t heap_offset;
    uint64_t size;
};

/* ---- Buffer & Image ---- */

struct hwvk_create_buffer {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t buf_id;
    uint32_t flags;
    uint32_t usage;
    uint64_t size;
    uint32_t sharing_mode;
    uint32_t qf_count;
    /* qf_count * uint32_t follow */
};

struct hwvk_bind_memory {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t obj_id;
    uint32_t mem_id;
    uint32_t pad;
    uint64_t offset;
};

struct hwvk_mem_req_reply {
    struct hwvk_msg hdr;
    int32_t  result;
    uint32_t memory_type_bits;
    uint64_t size;
    uint64_t alignment;
};

struct hwvk_create_image {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t img_id;
    uint32_t flags;
    uint32_t image_type;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mip_levels;
    uint32_t array_layers;
    uint32_t samples;
    uint32_t tiling;
    uint32_t usage;
    uint32_t sharing_mode;
    uint32_t initial_layout;
    uint32_t qf_count;
    /* qf_count * uint32_t follow */
};

struct hwvk_get_subres_layout {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t img_id;
    uint32_t aspect_mask;
    uint32_t mip_level;
    uint32_t array_layer;
    uint32_t pad;
};

struct hwvk_get_device_image_subres_layout {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t flags, image_type, format;
    uint32_t width, height, depth, mip_levels, array_layers, samples;
    uint32_t tiling, usage, sharing_mode, initial_layout, qf_count;
    uint32_t aspect_mask, mip_level, array_layer;
    /* qf_count * uint32_t queue-family indices follow */
};

struct hwvk_get_rendering_area_granularity {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t view_mask, color_count, depth_format, stencil_format;
    /* color_count * uint32_t VkFormat values follow */
};

struct hwvk_extent2d_reply {
    struct hwvk_msg hdr;
    int32_t result;
    uint32_t width, height;
};

struct hwvk_subres_layout_reply {
    struct hwvk_msg hdr;
    int32_t  result;
    uint32_t pad;
    uint64_t offset;
    uint64_t size;
    uint64_t row_pitch;
    uint64_t array_pitch;
    uint64_t depth_pitch;
};

struct hwvk_create_image_view {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t view_id;
    uint32_t img_id;
    uint32_t flags;
    uint32_t view_type;
    uint32_t format;
    uint32_t comp_r, comp_g, comp_b, comp_a;
    uint32_t aspect_mask;
    uint32_t base_mip_level;
    uint32_t level_count;
    uint32_t base_array_layer;
    uint32_t layer_count;
    uint32_t pad;
};

struct hwvk_create_buffer_view {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t view_id;
    uint32_t buf_id;
    uint32_t flags;
    uint32_t format;
    uint32_t pad;
    uint64_t offset;
    uint64_t range;
};

struct hwvk_create_sampler {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t sampler_id;
    uint32_t flags;
    uint32_t mag_filter;
    uint32_t min_filter;
    uint32_t mipmap_mode;
    uint32_t addr_u, addr_v, addr_w;
    float    mip_lod_bias;
    uint32_t anisotropy_enable;
    float    max_anisotropy;
    uint32_t compare_enable;
    uint32_t compare_op;
    float    min_lod;
    float    max_lod;
    uint32_t border_color;
    uint32_t unnormalized_coords;
};

/* ---- Shader, Descriptors, RenderPass, Framebuffer, Pipeline ---- */

struct hwvk_create_shader_module {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t mod_id;
    uint32_t flags;
    uint32_t code_size;
    /* code_size bytes of SPIR-V follow (padded to 4) */
};

struct hwvk_dsl_binding {
    uint32_t binding;
    uint32_t descriptor_type;
    uint32_t descriptor_count;
    uint32_t stage_flags;
    uint32_t has_immutable_samplers;
    uint32_t pad;
    /* If has_immutable_samplers: descriptor_count * uint32_t sampler_ids follow in a separate tail */
};

struct hwvk_create_dsl {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t dsl_id;
    uint32_t flags;
    uint32_t binding_count;
    /* binding_count * hwvk_dsl_binding, then immutable sampler IDs */
};

struct hwvk_push_const_range {
    uint32_t stage_flags;
    uint32_t offset;
    uint32_t size;
};

struct hwvk_create_pipeline_layout {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t layout_id;
    uint32_t flags;
    uint32_t set_layout_count;
    uint32_t push_const_count;
    uint32_t pad;
    /* set_layout_count * uint32_t dsl_ids, then push_const_count * hwvk_push_const_range */
};

struct hwvk_desc_pool_size {
    uint32_t type;
    uint32_t count;
};

struct hwvk_create_desc_pool {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t pool_id;
    uint32_t flags;
    uint32_t max_sets;
    uint32_t pool_size_count;
    uint32_t pad;
    /* pool_size_count * hwvk_desc_pool_size */
};

struct hwvk_alloc_desc_sets {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t pool_id;
    uint32_t count;
    uint32_t pad;
    /* count * uint32_t set_ids, then count * uint32_t dsl_ids */
};

struct hwvk_free_ids {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t pool_id;
    uint32_t count;
    uint32_t pad;
    /* count * uint32_t ids */
};

/* Packed descriptor write record inside HWVK_OP_UPDATE_DESC_SETS */
struct hwvk_desc_img_info {
    uint32_t sampler_id;
    uint32_t view_id;
    uint32_t layout;
    uint32_t pad;
};

struct hwvk_desc_buf_info {
    uint32_t buf_id;
    uint32_t pad;
    uint64_t offset;
    uint64_t range;
};

struct hwvk_write_desc {
    uint32_t dst_set_id;
    uint32_t dst_binding;
    uint32_t dst_array_elem;
    uint32_t desc_count;
    uint32_t desc_type;
    uint32_t info_kind; /* 1=image, 2=buffer, 3=texel_buffer_view */
    /* info payload follows */
};

struct hwvk_copy_desc {
    uint32_t src_set_id, src_binding, src_array_elem;
    uint32_t dst_set_id, dst_binding, dst_array_elem;
    uint32_t desc_count, pad;
};

struct hwvk_update_desc_sets {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t write_count;
    uint32_t copy_count;
    uint32_t pad;
    /* write_count variable-size hwvk_write_desc records, then copy_count * hwvk_copy_desc */
};

struct hwvk_create_framebuffer {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t fb_id;
    uint32_t render_pass_id;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t attachment_count;
    /* attachment_count * uint32_t view_ids */
};

/* ---- Sync, Queries, Command Buffers ---- */

struct hwvk_sync_shared_mem {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t mem_id;
    uint64_t offset;
    uint64_t size;
    uint32_t to_host;  /* 1 = guest->host (flush), 0 = host->guest (invalidate + dc civac) */
    uint32_t pad;
};

struct hwvk_create_fence {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t fence_id;
    uint32_t flags;
    uint32_t slot;     /* index in 4 KB shared fence page (0..1023), or 0xFFFFFFFF if none */
};

struct hwvk_wait_fences {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t wait_all;
    uint64_t timeout_ns;
    uint32_t count;
    uint32_t sync_mem_id;  /* optional shared-heap mem_id to dc civac on wait completion (0=none) */
    uint64_t sync_offset;
    uint64_t sync_size;
    /* count * uint32_t fence_ids */
};

struct hwvk_create_query_pool {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t pool_id;
    uint32_t flags;
    uint32_t query_type;
    uint32_t query_count;
    uint32_t pipeline_stats;
};

struct hwvk_get_query_results {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t pool_id;
    uint32_t first_query;
    uint32_t query_count;
    uint64_t data_size;
    uint64_t stride;
    uint32_t flags;
    uint32_t pad;
};

struct hwvk_create_cmd_pool {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t pool_id;
    uint32_t flags;
    uint32_t queue_family_index;
};

struct hwvk_cb_record {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t pool_id;
    uint32_t cb_id;
    uint32_t level;
    uint32_t begin_flags;
    uint32_t stream_bytes;
    /* stream_bytes of hwvk_cmd_hdr records follow (padded to 4) */
};

struct hwvk_create_semaphore {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t sem_id;
    uint32_t sem_type;      /* 0=BINARY, 1=TIMELINE */
    uint32_t pad;
    uint64_t initial_value;
};

struct hwvk_sem_value_reply {
    struct hwvk_msg hdr;
    int32_t  result;
    uint32_t pad;
    uint64_t value;
};

struct hwvk_sem_signal {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t sem_id;
    uint64_t value;
};

struct hwvk_sem_wait {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t flags;
    uint64_t timeout_ns;
    uint32_t count;
    uint32_t pad;
    /* count * uint32_t sem_ids, count * uint64_t values */
};

struct hwvk_submit_rec {
    uint32_t wait_sem_count;
    uint32_t cb_count;
    uint32_t signal_sem_count;
    uint32_t has_timeline;
    /* wait_sem_count * uint32_t wait_sem_ids,
     * wait_sem_count * uint32_t wait_dst_stage_masks,
     * cb_count * uint32_t cb_ids,
     * signal_sem_count * uint32_t signal_sem_ids,
     * if has_timeline: wait_sem_count * uint64_t wait_vals, signal_sem_count * uint64_t sig_vals */
};

struct hwvk_queue_submit {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t queue_id;
    uint32_t fence_id;
    uint32_t submit_count;
    uint32_t fence_gen; /* value host writes to fence_page[slot] when fence signals */
    uint32_t pad;
    /* submit_count variable-size hwvk_submit_rec records */
};

/* ---- Swapchain & Present ---- */

struct hwvk_create_swapchain {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t swap_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t image_count;
    uint32_t usage;
    uint32_t present_mode;
    /* image_count * uint32_t image_ids follow */
};

struct hwvk_queue_present {
    struct hwvk_msg hdr;
    uint32_t device_id;
    uint32_t queue_id;
    uint32_t swap_id;
    uint32_t image_index;
    int32_t  x;
    int32_t  y;
    uint32_t cw;
    uint32_t ch;
    uint32_t fullscreen;
    uint32_t vsync;
    uint32_t render_fence_id;  /* coalesced queue-submit completion fence, if available */
    uint32_t render_fence_gen;
    uint32_t wait_sem_count;
    uint32_t pad;
    /* wait_sem_count * uint32_t wait_sem_ids follow */
};

#endif /* HYPERWIN_HW_VK_H */
