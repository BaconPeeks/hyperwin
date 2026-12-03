// Loads the app's own libhwphysx.so on the phone, outside the app, and serves the harness's channel with
// it: what libhwgpu.so does for a new channel. Built twice:
//   -DSTANDIN_LIB  a stand-in libhwgpu.so, only the two heap calls libhwphysx.so needs
//   (without)      hwphysx-loader, to be named in HWPHYSX_SERVER; takes the ring file
#include "hwgpu_ring.h"
#include "hwphysx_wire.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

#ifdef STANDIN_LIB
static uint8_t *g_area;
extern "C" void standin_area(uint8_t *area) { g_area = area; }
extern "C" void *hwgpu_host_heap_grant(uint32_t, uint64_t size, uint64_t *offset)
{
    *offset = 0;
    return size <= HWPHYSX_SHARED_BYTES ? g_area : nullptr;
}
extern "C" void hwgpu_host_heap_free(void *) {}
#else
int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    const size_t size = HWGPU_CHAN_STRIDE + HWPHYSX_SHARED_BYTES;
    const int fd = open(argv[1], O_RDWR);
    if (fd < 0) return 2;
    uint8_t *map = static_cast<uint8_t *>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (map == MAP_FAILED) return 2;
    // as the app has it: libhwgpu.so already loaded, not global; then libhwphysx.so by name
    void *gpu = dlopen("libhwgpu.so", RTLD_NOW | RTLD_LOCAL);
    void *physx = gpu ? dlopen("libhwphysx.so", RTLD_NOW | RTLD_LOCAL) : nullptr;
    using serve_fn = void (*)(void *, uint32_t, uint32_t, const void *, size_t);
    serve_fn serve = physx ? reinterpret_cast<serve_fn>(dlsym(physx, "hwphysx_serve")) : nullptr;
    if (!serve) {
        fprintf(stderr, "loader: %s\n", dlerror());
        return 2;
    }
    Dl_info from{};
    dladdr(reinterpret_cast<void *>(serve), &from);
    fprintf(stderr, "loader: serving with %s\n", from.dli_fname);
    reinterpret_cast<void (*)(uint8_t *)>(dlsym(gpu, "standin_area"))(map + HWGPU_CHAN_STRIDE);
    hwgpu_ctl *ctl = hwgpu_chan_ctl(map);
    const pid_t parent = getppid();
    std::thread([ctl, parent] {
        while (getppid() == parent) usleep(20000);
        __atomic_store_n(&ctl->guest_state, HWGPU_CLOSING, __ATOMIC_RELEASE);
    }).detach();
    __atomic_store_n(&ctl->host_state, HWGPU_HOST_READY, __ATOMIC_RELEASE);
    uint8_t prefix[28];
    if (!hwgpu_read_all(map, 1, 0, prefix, sizeof prefix)) return 0;
    serve(map, 0, 1, prefix, sizeof prefix);
    _exit(0);
}
#endif
