/* Variable-length serialization structs shared between vulkan_hwvk.dll (guest) and libhwvk.so (host)
 * for RenderPass, Graphics/Compute Pipelines, and Command Buffer stream records.
 * All structs are 4-byte aligned, little-endian, fixed-width, no pointers.
 */
#ifndef HYPERWIN_HW_VK_PACK_H
#define HYPERWIN_HW_VK_PACK_H

#include <stdint.h>

/* ---- RenderPass ---- */

struct hwvk_rp_attachment {
    uint32_t flags, format, samples;
    uint32_t load_op, store_op, stencil_load_op, stencil_store_op;
    uint32_t initial_layout, final_layout;
};

struct hwvk_rp_attach_ref {
    uint32_t attachment;
    uint32_t layout;
};

struct hwvk_rp_subpass {
    uint32_t flags, pipeline_bind_point;
    uint32_t input_count, color_count, has_resolve, has_depth_stencil, preserve_count, pad;
    /* followed by:
     *   input_count * hwvk_rp_attach_ref
     *   color_count * hwvk_rp_attach_ref
     *   (has_resolve ? color_count : 0) * hwvk_rp_attach_ref
     *   (has_depth_stencil ? 1 : 0) * hwvk_rp_attach_ref
     *   preserve_count * uint32_t
     */
};

struct hwvk_rp_dep {
    uint32_t src_subpass, dst_subpass;
    uint32_t src_stage_mask, dst_stage_mask;
    uint32_t src_access_mask, dst_access_mask;
    uint32_t dependency_flags;
};

struct hwvk_create_render_pass {
    struct hwvk_msg hdr;
    uint32_t device_id, rp_id, flags;
    uint32_t attachment_count, subpass_count, dep_count;
    /* attachment_count * hwvk_rp_attachment,
     * subpass_count variable hwvk_rp_subpass,
     * dep_count * hwvk_rp_dep */
};

/* ---- Pipelines ---- */

struct hwvk_spec_entry {
    uint32_t constant_id, offset, size;
};

struct hwvk_shader_stage {
    uint32_t flags, stage, mod_id;
    uint32_t name_len;        /* null-terminated entry name bytes (padded to 4) */
    uint32_t spec_entry_count;
    uint32_t spec_data_size;  /* padded to 4 */
    /* name bytes, spec_entry_count * hwvk_spec_entry, spec_data bytes */
};

struct hwvk_vertex_binding {
    uint32_t binding, stride, input_rate;
};

struct hwvk_vertex_attr {
    uint32_t location, binding, format, offset;
};

struct hwvk_viewport {
    float x, y, width, height, min_depth, max_depth;
};

struct hwvk_rect2d {
    int32_t x, y;
    uint32_t width, height;
};

struct hwvk_stencil_op_state {
    uint32_t fail_op, pass_op, depth_fail_op, compare_op;
    uint32_t compare_mask, write_mask, reference;
};

struct hwvk_blend_attach {
    uint32_t blend_enable;
    uint32_t src_color, dst_color, color_op;
    uint32_t src_alpha, dst_alpha, alpha_op;
    uint32_t color_write_mask;
};

struct hwvk_create_graphics_pipeline {
    struct hwvk_msg hdr;
    uint32_t device_id, pipe_id, cache_id, flags;
    uint32_t layout_id, render_pass_id, subpass;
    uint32_t stage_count;

    /* Vertex input */
    uint32_t vi_binding_count, vi_attr_count;

    /* Input assembly */
    uint32_t ia_topology, ia_prim_restart;

    /* Tessellation */
    uint32_t has_tess, tess_patch_ctrl_points;

    /* Viewport */
    uint32_t has_viewport, vp_count, sc_count;

    /* Rasterization */
    uint32_t rast_depth_clamp, rast_discard, rast_poly_mode, rast_cull_mode, rast_front_face;
    uint32_t rast_depth_bias_enable;
    float    rast_depth_bias_const, rast_depth_bias_clamp, rast_depth_bias_slope, rast_line_width;

    /* Multisample */
    uint32_t has_ms, ms_samples, ms_sample_shading;
    float    ms_min_sample_shading;
    uint32_t ms_alpha_to_cov, ms_alpha_to_one, ms_mask0, ms_mask1;

    /* Depth/Stencil */
    uint32_t has_ds, ds_depth_test, ds_depth_write, ds_depth_compare;
    uint32_t ds_depth_bounds_test, ds_stencil_test;
    struct hwvk_stencil_op_state ds_front, ds_back;
    float    ds_min_depth_bounds, ds_max_depth_bounds;

    /* Color blend */
    uint32_t has_cb, cb_logic_op_enable, cb_logic_op, cb_attach_count;
    float    cb_blend_constants[4];

    /* Dynamic state */
    uint32_t dyn_state_count;
    uint32_t has_dyn_rendering; /* if 1, hwvk_dyn_rendering_info + color_count*uint32_t follow dyn_states */
};

struct hwvk_dyn_rendering_info {
    uint32_t view_mask;
    uint32_t color_count;
    uint32_t depth_fmt;
    uint32_t stencil_fmt;
    /* color_count * uint32_t VkFormat follow */
};

struct hwvk_create_compute_pipeline {
    struct hwvk_msg hdr;
    uint32_t device_id, pipe_id, cache_id, flags;
    uint32_t layout_id, pad;
    /* 1 variable hwvk_shader_stage follows */
};

/* ---- Command Buffer Stream Payloads (each follows struct hwvk_cmd_hdr) ---- */

struct hwvk_cmd_begin_rp {
    uint32_t rp_id, fb_id, contents;
    struct hwvk_rect2d area;
    uint32_t clear_count;
    /* clear_count * 16-byte VkClearValue */
};

struct hwvk_cmd_bind_pipe {
    uint32_t bind_point, pipe_id;
};

struct hwvk_cmd_set_vp {
    uint32_t first, count;
    /* count * hwvk_viewport */
};

struct hwvk_cmd_set_sc {
    uint32_t first, count;
    /* count * hwvk_rect2d */
};

struct hwvk_cmd_bind_ds {
    uint32_t bind_point, layout_id, first_set, set_count, dyn_off_count;
    /* set_count * uint32_t, dyn_off_count * uint32_t */
};

struct hwvk_cmd_bind_ib {
    uint32_t buf_id, index_type;
    uint64_t offset;
};

struct hwvk_cmd_bind_ib2 {
    uint32_t buf_id, index_type;
    uint64_t offset, size;
};

struct hwvk_cmd_begin_rendering {
    uint32_t flags;
    struct hwvk_rect2d area;
    uint32_t layer_count, view_mask, color_count;
    uint32_t has_depth, has_stencil;
    /* color_count + has_depth + has_stencil hwvk_rendering_attachment follow */
};

struct hwvk_rendering_attachment {
    uint32_t image_view_id, image_layout, resolve_mode, resolve_view_id;
    uint32_t resolve_layout, load_op, store_op;
    uint32_t clear_value[4];
};

struct hwvk_cmd_bind_vb {
    uint32_t first_binding, count;
    /* count * uint32_t buf_ids, count * uint64_t offsets */
};

struct hwvk_cmd_draw {
    uint32_t vertex_count, instance_count, first_vertex, first_instance;
};

struct hwvk_cmd_draw_idx {
    uint32_t index_count, instance_count, first_index;
    int32_t  vertex_offset;
    uint32_t first_instance;
};

struct hwvk_cmd_dispatch {
    uint32_t gx, gy, gz;
};

struct hwvk_cmd_copy_buf {
    uint32_t src_id, dst_id, region_count, pad;
    /* region_count * (uint64_t srcOffset, dstOffset, size) */
};

struct hwvk_cmd_copy_buf_img {
    uint32_t buf_id, img_id, img_layout, region_count;
    /* region_count * VkBufferImageCopy (56 bytes each, 8-byte aligned) */
};

struct hwvk_cmd_copy_img {
    uint32_t src_id, src_layout, dst_id, dst_layout, region_count;
    /* region_count * VkImageCopy (68 bytes each) */
};

struct hwvk_cmd_blit_img {
    uint32_t src_id, src_layout, dst_id, dst_layout, filter, region_count;
    /* region_count * VkImageBlit (80 bytes each) */
};

struct hwvk_cmd_push_const {
    uint32_t layout_id, stage_flags, offset, size;
    /* size bytes follow (padded to 4) */
};

struct hwvk_mem_barrier {
    uint32_t src_access, dst_access;
};

struct hwvk_buf_barrier {
    uint32_t src_access, dst_access, src_qf, dst_qf, buf_id, pad;
    uint64_t offset, size;
};

struct hwvk_img_barrier {
    uint32_t src_access, dst_access, old_layout, new_layout, src_qf, dst_qf, img_id;
    uint32_t aspect_mask, base_mip, level_count, base_layer, layer_count;
};

struct hwvk_cmd_barrier {
    uint32_t src_stage, dst_stage, dep_flags;
    uint32_t mem_count, buf_count, img_count;
    /* mem_count * hwvk_mem_barrier, buf_count * hwvk_buf_barrier, img_count * hwvk_img_barrier */
};

struct hwvk_cmd_fill_buf {
    uint32_t buf_id, data;
    uint64_t offset, size;
};

struct hwvk_cmd_update_buf {
    uint32_t buf_id, data_size;
    uint64_t offset;
    /* data_size bytes follow */
};

struct hwvk_cmd_clear_color {
    uint32_t img_id, layout, range_count;
    uint32_t color[4];
    /* range_count * (aspect, baseMip, levelCount, baseLayer, layerCount) */
};

struct hwvk_cmd_clear_ds {
    uint32_t img_id, layout, range_count;
    float    depth;
    uint32_t stencil;
    /* range_count * (aspect, baseMip, levelCount, baseLayer, layerCount) */
};

struct hwvk_cmd_query {
    uint32_t pool_id, query, count, flags;
};

struct hwvk_cmd_copy_query_results {
    uint32_t pool_id, first_query, query_count, dst_buffer_id;
    uint64_t dst_offset, stride;
    uint32_t flags, pad;
};

#endif /* HYPERWIN_HW_VK_PACK_H */
