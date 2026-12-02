// The legacy Gfxstream virtio-gpu protocol has been removed from the APK. These ABI stubs keep
// malformed or stale guest requests on that protocol fail-closed while HwVk/HwD3D use their own
// channel protocols and remain available.
#include "stream_renderer_abi.h"

#include <cerrno>

extern "C" {
int stream_renderer_init(stream_renderer_param*, uint64_t) { return -ENOSYS; }
int stream_renderer_resource_create(stream_renderer_resource_create_args*, iovec*, uint32_t) { return -ENOSYS; }
void stream_renderer_resource_unref(uint32_t) {}
void stream_renderer_context_destroy(uint32_t) {}
int stream_renderer_submit_cmd(stream_renderer_command*) { return -ENOSYS; }
int stream_renderer_transfer_read_iov(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                      stream_renderer_box*, uint64_t, iovec*, int) { return -ENOSYS; }
int stream_renderer_transfer_write_iov(uint32_t, uint32_t, int, uint32_t, uint32_t,
                                       stream_renderer_box*, uint64_t, iovec*, unsigned int) { return -ENOSYS; }
void stream_renderer_get_cap_set(uint32_t, uint32_t* version, uint32_t* size) {
    if (version) *version = 0;
    if (size) *size = 0;
}
void stream_renderer_fill_caps(uint32_t, uint32_t, void*) {}
int stream_renderer_resource_attach_iov(int, iovec*, int) { return -ENOSYS; }
void stream_renderer_resource_detach_iov(int, iovec** iov, int* count) {
    if (iov) *iov = nullptr;
    if (count) *count = 0;
}
void stream_renderer_ctx_attach_resource(int, int) {}
void stream_renderer_ctx_detach_resource(int, int) {}
int stream_renderer_create_blob(uint32_t, uint32_t, const struct stream_renderer_create_blob*,
                                const iovec*, uint32_t, const stream_renderer_handle*) { return -ENOSYS; }
int stream_renderer_resource_map(uint32_t, void** address, uint64_t* size) {
    if (address) *address = nullptr;
    if (size) *size = 0;
    return -ENOSYS;
}
int stream_renderer_resource_unmap(uint32_t) { return -ENOSYS; }
int stream_renderer_context_create(uint32_t, uint32_t, const char*, uint32_t) { return -ENOSYS; }
int stream_renderer_create_fence(const stream_renderer_fence*) { return -ENOSYS; }
int stream_renderer_resource_map_info(uint32_t, uint32_t* info) {
    if (info) *info = 0;
    return -ENOSYS;
}
void* stream_renderer_resource_get_ahb(uint32_t) { return nullptr; }
}
