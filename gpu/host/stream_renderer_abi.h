/*
 * Minimal stream_renderer ABI declarations used by HyperWin's legacy virtio-gpu protocol handler.
 * The struct layout follows Android Open Source Project's
 * virtio-gpu-gfxstream-renderer.h (Copyright 2023 The Android Open Source Project,
 * Apache License 2.0). HyperWin no longer packages or loads the Gfxstream implementation;
 * stream_renderer_disabled.cpp returns ENOSYS for this compatibility path.
 */
#ifndef HYPERWIN_STREAM_RENDERER_ABI_H
#define HYPERWIN_STREAM_RENDERER_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STREAM_RENDERER_DEBUG_ERROR 0x1
#define STREAM_RENDERER_DEBUG_WARN 0x2
#define STREAM_RENDERER_FLAG_FENCE (1u << 0)
#define STREAM_RENDERER_FLAG_FENCE_RING_IDX (1u << 1)
#define STREAM_BLOB_MEM_GUEST 1u

struct stream_renderer_box { uint32_t x, y, z, w, h, d; };
struct stream_renderer_resource_create_args {
    uint32_t handle, target, format, bind, width, height, depth, array_size;
    uint32_t last_level, nr_samples, flags;
};
struct stream_renderer_fence { uint32_t flags; uint64_t fence_id; uint32_t ctx_id; uint8_t ring_idx; };
struct stream_renderer_handle { int64_t os_handle; uint32_t handle_type; };
struct stream_renderer_debug { uint32_t debug_type; const char* message; };
struct stream_renderer_param { uint64_t key, value; };
struct stream_renderer_command {
    uint32_t ctx_id, cmd_size;
    uint8_t* cmd;
    uint32_t num_in_fences;
    struct stream_renderer_handle* fences;
};
struct stream_renderer_create_blob { uint32_t blob_mem, blob_flags; uint64_t blob_id, size; };

int stream_renderer_init(struct stream_renderer_param* params, uint64_t count);
int stream_renderer_resource_create(struct stream_renderer_resource_create_args* args,
                                    struct iovec* iov, uint32_t count);
void stream_renderer_resource_unref(uint32_t resource);
void stream_renderer_context_destroy(uint32_t context);
int stream_renderer_submit_cmd(struct stream_renderer_command* command);
int stream_renderer_transfer_read_iov(uint32_t resource, uint32_t context, uint32_t level,
                                      uint32_t stride, uint32_t layer_stride,
                                      struct stream_renderer_box* box, uint64_t offset,
                                      struct iovec* iov, int count);
int stream_renderer_transfer_write_iov(uint32_t resource, uint32_t context, int level,
                                       uint32_t stride, uint32_t layer_stride,
                                       struct stream_renderer_box* box, uint64_t offset,
                                       struct iovec* iov, unsigned int count);
void stream_renderer_get_cap_set(uint32_t set, uint32_t* version, uint32_t* size);
void stream_renderer_fill_caps(uint32_t set, uint32_t version, void* caps);
int stream_renderer_resource_attach_iov(int resource, struct iovec* iov, int count);
void stream_renderer_resource_detach_iov(int resource, struct iovec** iov, int* count);
void stream_renderer_ctx_attach_resource(int context, int resource);
void stream_renderer_ctx_detach_resource(int context, int resource);
int stream_renderer_create_blob(uint32_t context, uint32_t resource,
                                const struct stream_renderer_create_blob* create,
                                const struct iovec* iov, uint32_t count,
                                const struct stream_renderer_handle* handle);
int stream_renderer_resource_map(uint32_t resource, void** address, uint64_t* size);
int stream_renderer_resource_unmap(uint32_t resource);
int stream_renderer_context_create(uint32_t context, uint32_t name_length, const char* name,
                                   uint32_t context_init);
int stream_renderer_create_fence(const struct stream_renderer_fence* fence);
int stream_renderer_resource_map_info(uint32_t resource, uint32_t* info);
void* stream_renderer_resource_get_ahb(uint32_t resource);

#ifdef __cplusplus
}
#endif

#endif
