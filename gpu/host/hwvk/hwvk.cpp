/* libhwvk.so: phone-side Vulkan server for HwVk channels (include/hw_vk.h).
 * Loaded lazily by libhwgpu.so on the first channel whose opening message has magic == HWVK_MAGIC.
 * Replays Vulkan calls onto the phone's Vulkan stack (ANDROID_EMU_VK_LOADER_PATH -> MaliVK/layers ->
 * libvulkan.so), with AHardwareBuffer-backed swapchains presented through hwgpu_host_show_*_buffer.
 */
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_ANDROID_KHR

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/prctl.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan.h>

#include "hw_vk.h"
#include "hw_vk_pack.h"
#include "hwgpu_ring.h"
#include "../hwgpu_host.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "hwvk", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "hwvk", __VA_ARGS__)

namespace {

static inline size_t align4(size_t n) { return (n + 3u) & ~3u; }
static inline uint64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

static void flush_cache_range(uint8_t* p, uint64_t size) {
#if defined(__aarch64__)
    static uint64_t line = 0;
    if (!line) {
        uint64_t ctr = 0;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        line = 4ull << ((ctr >> 16) & 0xf);
        if (line < 64) line = 64;
    }
    uintptr_t a = uintptr_t(p) & ~(line - 1);
    uintptr_t end = uintptr_t(p) + size;
    for (; a < end; a += line) __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
#else
    (void)p; (void)size;
#endif
}

/* 4-thread parallel dc civac for large shared-heap buffers (>= 256 KB) */
static void flush_cache_parallel(uint8_t* p, uint64_t size) {
    if (size < (256u << 10)) {
        flush_cache_range(p, size);
        return;
    }
    struct Pool {
        enum { kW = 3 };
        std::mutex m;
        std::condition_variable cv, done_cv;
        std::thread th[kW];
        uint8_t* base = nullptr;
        uint64_t chunk = 0;
        uint64_t total = 0;
        uint64_t gen = 0;
        int remaining = 0;
        Pool() {
            for (int i = 0; i < kW; i++) {
                th[i] = std::thread([this, i] {
                    uint64_t seen = 0;
                    for (;;) {
                        uint8_t* b; uint64_t off, len;
                        {
                            std::unique_lock<std::mutex> lk(m);
                            cv.wait(lk, [&] { return gen != seen; });
                            seen = gen;
                            b = base;
                            off = uint64_t(i + 1) * chunk;
                            len = (off < total) ? std::min(chunk, total - off) : 0;
                        }
                        if (len) flush_cache_range(b + off, len);
                        {
                            std::lock_guard<std::mutex> lk(m);
                            if (--remaining == 0) done_cv.notify_one();
                        }
                    }
                });
                th[i].detach();
            }
        }
        void run(uint8_t* ptr, uint64_t sz) {
            uint64_t c = ((sz / 4) + 63ull) & ~63ull;
            {
                std::lock_guard<std::mutex> lk(m);
                base = ptr; chunk = c; total = sz; remaining = kW; gen++;
            }
            cv.notify_all();
            flush_cache_range(ptr, std::min(c, sz));
            std::unique_lock<std::mutex> lk(m);
            done_cv.wait(lk, [&] { return remaining == 0; });
        }
    };
    static Pool pool;
    pool.run(p, size);
}

struct Reader {
    const uint8_t* p;
    size_t left;
    bool ok = true;
    Reader(const uint8_t* data, size_t len) : p(data), left(len) {}
    bool take(void* dst, size_t n) {
        if (!ok || n > left) { ok = false; return false; }
        if (n) memcpy(dst, p, n);
        p += n;
        left -= n;
        return true;
    }
    template <typename T>
    bool read(T& out) { return take(&out, sizeof(T)); }
    const uint8_t* view(size_t n) {
        if (!ok || n > left) { ok = false; return nullptr; }
        const uint8_t* r = p;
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

/* Global Vulkan loader entry */
struct VkLoader {
    void* lib = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkCreateInstance createInstance = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties enumInstExt = nullptr;

    bool init() {
        if (gipa) return true;
        if (const char* wrapper = getenv("ANDROID_EMU_VK_LOADER_PATH")) {
            if (*wrapper) lib = dlopen(wrapper, RTLD_NOW | RTLD_LOCAL);
        }
        if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            LOGW("dlopen Vulkan failed: %s", dlerror());
            return false;
        }
        gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
        if (!gipa) gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
        if (!gipa) {
            LOGW("missing vkGetInstanceProcAddr / vk_icdGetInstanceProcAddr");
            return false;
        }
        createInstance = reinterpret_cast<PFN_vkCreateInstance>(dlsym(lib, "vkCreateInstance"));
        if (!createInstance) createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        enumInstExt = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        return createInstance != nullptr;
    }
};

static VkLoader g_vk;

struct SwapchainImg {
    AHardwareBuffer* ahb = nullptr;
    VkImage ahb_img = VK_NULL_HANDLE;
    VkDeviceMemory ahb_mem = VK_NULL_HANDLE;
    VkImage render_img = VK_NULL_HANDLE;      // equals ahb_img when direct, else separate B8G8R8A8 image
    VkDeviceMemory render_mem = VK_NULL_HANDLE;
    uint32_t client_img_id = 0;
    VkFence fence = VK_NULL_HANDLE;
    bool in_flight = false;
    uint32_t render_fence_id = 0;
    uint32_t render_fence_gen = 0;
};

struct Swapchain {
    uint32_t width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool needs_blit = false;
    std::vector<SwapchainImg> imgs;
    VkCommandPool blit_pool = VK_NULL_HANDLE;
    VkCommandBuffer blit_cb = VK_NULL_HANDLE;
    uint64_t last_show_ns = 0;
};

struct ActiveFence {
    VkDevice dev;
    PFN_vkGetFenceStatus getStatus;
    VkFence vk;
    uint32_t id;
    uint32_t slot;
    uint32_t gen;
    uint64_t submit_ns;
};

struct PendingPresent {
    uint32_t dev_id = 0;
    uint32_t swap_id = 0;
    uint32_t image_idx = 0;
    void* ahb = nullptr;
    uint32_t width = 0, height = 0;
    int32_t x = 0, y = 0;
    uint32_t cw = 0, ch = 0;
    uint32_t slot = 0, generation = 0;
    uint32_t render_fence_id = 0, render_fence_gen = 0;
    bool fullscreen = false, vsync = false;
};

struct Dev {
    VkDevice vk = VK_NULL_HANDLE;
    uint32_t graphics_qf = 0;
    bool has_ahb_ext = false;
    bool has_ext_mem_host = false;
    PFN_vkGetMemoryHostPointerPropertiesEXT GetMemoryHostPointerPropertiesEXT = nullptr;

    /* Device function pointers */
#define DFN(name) PFN_vk##name name = nullptr
    DFN(DestroyDevice);
    DFN(GetDeviceQueue);
    DFN(DeviceWaitIdle);
    DFN(QueueWaitIdle);
    DFN(QueueSubmit);
    DFN(AllocateMemory);
    DFN(FreeMemory);
    DFN(MapMemory);
    DFN(UnmapMemory);
    DFN(FlushMappedMemoryRanges);
    DFN(InvalidateMappedMemoryRanges);
    DFN(CreateBuffer);
    DFN(DestroyBuffer);
    DFN(BindBufferMemory);
    DFN(GetBufferMemoryRequirements);
    DFN(CreateImage);
    DFN(DestroyImage);
    DFN(BindImageMemory);
    DFN(GetImageMemoryRequirements);
    DFN(GetImageSubresourceLayout);
    PFN_vkGetImageSubresourceLayout2KHR GetImageSubresourceLayout2KHR = nullptr;
    PFN_vkGetDeviceImageSubresourceLayoutKHR GetDeviceImageSubresourceLayoutKHR = nullptr;
    PFN_vkGetRenderingAreaGranularityKHR GetRenderingAreaGranularityKHR = nullptr;
    DFN(CreateImageView);
    DFN(DestroyImageView);
    DFN(CreateBufferView);
    DFN(DestroyBufferView);
    DFN(CreateSampler);
    DFN(DestroySampler);
    DFN(CreateShaderModule);
    DFN(DestroyShaderModule);
    DFN(CreateDescriptorSetLayout);
    DFN(DestroyDescriptorSetLayout);
    DFN(CreatePipelineLayout);
    DFN(DestroyPipelineLayout);
    DFN(CreateDescriptorPool);
    DFN(DestroyDescriptorPool);
    DFN(ResetDescriptorPool);
    DFN(AllocateDescriptorSets);
    DFN(FreeDescriptorSets);
    DFN(UpdateDescriptorSets);
    DFN(CreateRenderPass);
    DFN(DestroyRenderPass);
    DFN(CreateFramebuffer);
    DFN(DestroyFramebuffer);
    DFN(CreatePipelineCache);
    DFN(DestroyPipelineCache);
    DFN(CreateGraphicsPipelines);
    DFN(CreateComputePipelines);
    DFN(DestroyPipeline);
    DFN(CreateFence);
    DFN(DestroyFence);
    DFN(ResetFences);
    DFN(WaitForFences);
    DFN(GetFenceStatus);
    DFN(CreateSemaphore);
    DFN(DestroySemaphore);
    PFN_vkGetSemaphoreCounterValue GetSemaphoreCounterValue = nullptr;
    PFN_vkSignalSemaphore SignalSemaphore = nullptr;
    PFN_vkWaitSemaphores WaitSemaphores = nullptr;
    DFN(CreateQueryPool);
    DFN(DestroyQueryPool);
    DFN(GetQueryPoolResults);
    DFN(CreateCommandPool);
    DFN(DestroyCommandPool);
    DFN(ResetCommandPool);
    DFN(AllocateCommandBuffers);
    DFN(FreeCommandBuffers);
    DFN(BeginCommandBuffer);
    DFN(EndCommandBuffer);
    DFN(ResetCommandBuffer);
    DFN(CmdBeginRenderPass);
    DFN(CmdNextSubpass);
    DFN(CmdEndRenderPass);
    DFN(CmdBindPipeline);
    DFN(CmdSetViewport);
    DFN(CmdSetScissor);
    DFN(CmdSetLineWidth);
    DFN(CmdSetDepthBias);
    DFN(CmdSetBlendConstants);
    DFN(CmdSetDepthBounds);
    DFN(CmdSetStencilCompareMask);
    DFN(CmdSetStencilWriteMask);
    DFN(CmdSetStencilReference);
    DFN(CmdBindDescriptorSets);
    DFN(CmdBindIndexBuffer);
    PFN_vkCmdBindIndexBuffer2KHR CmdBindIndexBuffer2KHR = nullptr;
    DFN(CmdBindVertexBuffers);
    PFN_vkCmdBeginRenderingKHR CmdBeginRenderingKHR = nullptr;
    PFN_vkCmdEndRenderingKHR CmdEndRenderingKHR = nullptr;
    DFN(CmdDraw);
    DFN(CmdDrawIndexed);
    DFN(CmdDrawIndirect);
    DFN(CmdDrawIndexedIndirect);
    DFN(CmdDispatch);
    DFN(CmdDispatchIndirect);
    DFN(CmdCopyBuffer);
    DFN(CmdCopyImage);
    DFN(CmdBlitImage);
    DFN(CmdCopyBufferToImage);
    DFN(CmdCopyImageToBuffer);
    DFN(CmdUpdateBuffer);
    DFN(CmdFillBuffer);
    DFN(CmdClearColorImage);
    DFN(CmdClearDepthStencilImage);
    DFN(CmdClearAttachments);
    DFN(CmdResolveImage);
    DFN(CmdPipelineBarrier);
    DFN(CmdPushConstants);
    DFN(CmdBeginQuery);
    DFN(CmdEndQuery);
    DFN(CmdResetQueryPool);
    DFN(CmdWriteTimestamp);
    DFN(CmdCopyQueryPoolResults);
    DFN(CmdExecuteCommands);
    DFN(GetAndroidHardwareBufferPropertiesANDROID);
#undef DFN

    /* Object tables (client uint32_t ID -> host Vk handle) */
    std::unordered_map<uint32_t, VkQueue> queues;
    std::unordered_map<uint32_t, VkDeviceMemory> mems;
    std::unordered_map<uint32_t, uint64_t> mem_sizes;
    std::unordered_map<uint32_t, uint8_t*> mem_mapped;
    std::unordered_map<uint32_t, uint8_t*> mem_shared_heap; // heap_grant ptrs for VK_EXT_external_memory_host
    std::unordered_map<uint32_t, VkBuffer> bufs;
    std::unordered_map<uint32_t, VkImage> imgs;
    std::unordered_map<uint32_t, VkImageView> img_views;
    std::unordered_map<uint32_t, VkBufferView> buf_views;
    std::unordered_map<uint32_t, VkSampler> samplers;
    std::unordered_map<uint32_t, VkShaderModule> shaders;
    std::unordered_map<uint32_t, VkDescriptorSetLayout> dsls;
    std::unordered_map<uint32_t, VkPipelineLayout> pipe_layouts;
    std::unordered_map<uint32_t, VkDescriptorPool> desc_pools;
    std::unordered_map<uint32_t, VkDescriptorSet> desc_sets;
    std::unordered_map<uint32_t, VkRenderPass> rps;
    std::unordered_map<uint32_t, VkFramebuffer> fbs;
    std::unordered_map<uint32_t, VkPipelineCache> pipe_caches;
    std::unordered_map<uint32_t, VkPipeline> pipes;
    std::unordered_map<uint32_t, VkFence> fences;
    std::unordered_map<uint32_t, uint32_t> fence_slots; // fence_id -> shared fence page slot (0..1023)
    std::unordered_map<uint32_t, VkSemaphore> sems;
    std::unordered_map<uint32_t, VkQueryPool> qpools;
    std::unordered_map<uint32_t, VkCommandPool> cmd_pools;
    std::unordered_map<uint32_t, std::pair<VkCommandPool, VkCommandBuffer>> cbs;
    std::unordered_map<uint32_t, std::unique_ptr<Swapchain>> swaps;

    void load_fns(PFN_vkGetDeviceProcAddr gdpa) {
#define L(name) name = reinterpret_cast<PFN_vk##name>(gdpa(vk, "vk" #name))
        L(DestroyDevice); L(GetDeviceQueue); L(DeviceWaitIdle); L(QueueWaitIdle); L(QueueSubmit);
        L(AllocateMemory); L(FreeMemory); L(MapMemory); L(UnmapMemory);
        L(FlushMappedMemoryRanges); L(InvalidateMappedMemoryRanges);
        L(CreateBuffer); L(DestroyBuffer); L(BindBufferMemory); L(GetBufferMemoryRequirements);
        L(CreateImage); L(DestroyImage); L(BindImageMemory); L(GetImageMemoryRequirements);
        L(GetImageSubresourceLayout); L(CreateImageView); L(DestroyImageView);
        GetImageSubresourceLayout2KHR = reinterpret_cast<PFN_vkGetImageSubresourceLayout2KHR>(gdpa(vk, "vkGetImageSubresourceLayout2KHR"));
        GetDeviceImageSubresourceLayoutKHR = reinterpret_cast<PFN_vkGetDeviceImageSubresourceLayoutKHR>(gdpa(vk, "vkGetDeviceImageSubresourceLayoutKHR"));
        GetRenderingAreaGranularityKHR = reinterpret_cast<PFN_vkGetRenderingAreaGranularityKHR>(gdpa(vk, "vkGetRenderingAreaGranularityKHR"));
        L(CreateBufferView); L(DestroyBufferView); L(CreateSampler); L(DestroySampler);
        L(CreateShaderModule); L(DestroyShaderModule);
        L(CreateDescriptorSetLayout); L(DestroyDescriptorSetLayout);
        L(CreatePipelineLayout); L(DestroyPipelineLayout);
        L(CreateDescriptorPool); L(DestroyDescriptorPool); L(ResetDescriptorPool);
        L(AllocateDescriptorSets); L(FreeDescriptorSets); L(UpdateDescriptorSets);
        L(CreateRenderPass); L(DestroyRenderPass); L(CreateFramebuffer); L(DestroyFramebuffer);
        L(CreatePipelineCache); L(DestroyPipelineCache);
        L(CreateGraphicsPipelines); L(CreateComputePipelines); L(DestroyPipeline);
        L(CreateFence); L(DestroyFence); L(ResetFences); L(WaitForFences); L(GetFenceStatus);
        L(CreateSemaphore); L(DestroySemaphore);
        GetSemaphoreCounterValue = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(gdpa(vk, "vkGetSemaphoreCounterValueKHR"));
        if (!GetSemaphoreCounterValue) GetSemaphoreCounterValue = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(gdpa(vk, "vkGetSemaphoreCounterValue"));
        SignalSemaphore = reinterpret_cast<PFN_vkSignalSemaphore>(gdpa(vk, "vkSignalSemaphoreKHR"));
        if (!SignalSemaphore) SignalSemaphore = reinterpret_cast<PFN_vkSignalSemaphore>(gdpa(vk, "vkSignalSemaphore"));
        WaitSemaphores = reinterpret_cast<PFN_vkWaitSemaphores>(gdpa(vk, "vkWaitSemaphoresKHR"));
        if (!WaitSemaphores) WaitSemaphores = reinterpret_cast<PFN_vkWaitSemaphores>(gdpa(vk, "vkWaitSemaphores"));
        L(CreateQueryPool); L(DestroyQueryPool); L(GetQueryPoolResults);
        L(CreateCommandPool); L(DestroyCommandPool); L(ResetCommandPool);
        L(AllocateCommandBuffers); L(FreeCommandBuffers);
        L(BeginCommandBuffer); L(EndCommandBuffer); L(ResetCommandBuffer);
        L(CmdBeginRenderPass); L(CmdNextSubpass); L(CmdEndRenderPass); L(CmdBindPipeline);
        L(CmdSetViewport); L(CmdSetScissor); L(CmdSetLineWidth); L(CmdSetDepthBias);
        L(CmdSetBlendConstants); L(CmdSetDepthBounds);
        L(CmdSetStencilCompareMask); L(CmdSetStencilWriteMask); L(CmdSetStencilReference);
        L(CmdBindDescriptorSets); L(CmdBindIndexBuffer); L(CmdBindVertexBuffers);
        CmdBindIndexBuffer2KHR = reinterpret_cast<PFN_vkCmdBindIndexBuffer2KHR>(gdpa(vk, "vkCmdBindIndexBuffer2KHR"));
        CmdBeginRenderingKHR = reinterpret_cast<PFN_vkCmdBeginRenderingKHR>(gdpa(vk, "vkCmdBeginRenderingKHR"));
        if (!CmdBeginRenderingKHR) CmdBeginRenderingKHR = reinterpret_cast<PFN_vkCmdBeginRenderingKHR>(gdpa(vk, "vkCmdBeginRendering"));
        CmdEndRenderingKHR = reinterpret_cast<PFN_vkCmdEndRenderingKHR>(gdpa(vk, "vkCmdEndRenderingKHR"));
        if (!CmdEndRenderingKHR) CmdEndRenderingKHR = reinterpret_cast<PFN_vkCmdEndRenderingKHR>(gdpa(vk, "vkCmdEndRendering"));
        L(CmdDraw); L(CmdDrawIndexed); L(CmdDrawIndirect); L(CmdDrawIndexedIndirect);
        L(CmdDispatch); L(CmdDispatchIndirect);
        L(CmdCopyBuffer); L(CmdCopyImage); L(CmdBlitImage);
        L(CmdCopyBufferToImage); L(CmdCopyImageToBuffer);
        L(CmdUpdateBuffer); L(CmdFillBuffer);
        L(CmdClearColorImage); L(CmdClearDepthStencilImage); L(CmdClearAttachments);
        L(CmdResolveImage); L(CmdPipelineBarrier); L(CmdPushConstants);
        L(CmdBeginQuery); L(CmdEndQuery); L(CmdResetQueryPool);
        L(CmdWriteTimestamp); L(CmdCopyQueryPoolResults); L(CmdExecuteCommands);
        L(GetAndroidHardwareBufferPropertiesANDROID);
        L(GetMemoryHostPointerPropertiesEXT);
#undef L
    }

    void destroy_swapchain(Swapchain* sc) {
        if (!sc) return;
        if (DeviceWaitIdle) DeviceWaitIdle(vk);
        if (sc->blit_pool) DestroyCommandPool(vk, sc->blit_pool, nullptr);
        for (auto& si : sc->imgs) {
            imgs.erase(si.client_img_id);
            if (si.fence) DestroyFence(vk, si.fence, nullptr);
            if (si.render_img && si.render_img != si.ahb_img) DestroyImage(vk, si.render_img, nullptr);
            if (si.render_mem && si.render_mem != si.ahb_mem) FreeMemory(vk, si.render_mem, nullptr);
            if (si.ahb_img) DestroyImage(vk, si.ahb_img, nullptr);
            if (si.ahb_mem) FreeMemory(vk, si.ahb_mem, nullptr);
            if (si.ahb) AHardwareBuffer_release(si.ahb);
        }
        sc->imgs.clear();
    }

    uint8_t* map_persistent(uint32_t mem_id) {
        auto it = mem_mapped.find(mem_id);
        if (it != mem_mapped.end()) return it->second;
        VkDeviceMemory mem = mems[mem_id];
        if (!mem) return nullptr;
        void* p = nullptr;
        if (MapMemory(vk, mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) return nullptr;
        auto* b = static_cast<uint8_t*>(p);
        mem_mapped[mem_id] = b;
        return b;
    }

    ~Dev() {
        if (!vk) return;
        if (DeviceWaitIdle) DeviceWaitIdle(vk);
        for (auto& kv : swaps) destroy_swapchain(kv.second.get());
        swaps.clear();
        if (DestroyDevice) DestroyDevice(vk, nullptr);
        for (auto& kv : mem_shared_heap) if (kv.second) hwgpu_host_heap_free(kv.second);
        mem_shared_heap.clear();
    }
};

struct Chan {
    void* chan = nullptr;
    uint32_t slot = 0;
    uint32_t gen = 0;
    bool presented = false;
    uint8_t* stage_ptr = nullptr;
    uint64_t stage_off = 0;
    uint64_t stage_size = 0;
    uint32_t* fence_page = nullptr;
    uint64_t fence_off = 0;
    uint64_t fence_size = 0;
    std::vector<ActiveFence> active_fences;
    std::vector<PendingPresent> pending_presents;
    std::unordered_map<uint32_t, uint32_t> completed_fence_gens;
    uint64_t stat_submits = 0, stat_presents = 0, stat_fences = 0, stat_mem_wr = 0, stat_mem_rd = 0;
    uint64_t stat_mem_wr_bytes = 0, stat_mem_rd_bytes = 0;
    uint64_t stat_submit_ns = 0, stat_present_ns = 0, stat_fence_ns = 0, stat_mem_wr_ns = 0, stat_mem_rd_ns = 0;
    uint64_t stat_submit_driver_ns = 0, stat_submit_poll_ns = 0;
    uint64_t stat_present_wait_ns = 0, stat_present_submit_ns = 0;
    uint64_t stat_active_fence_ns = 0, stat_active_fence_count = 0;

    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem_props{};
    std::vector<VkExtensionProperties> avail_dev_exts;
    uint32_t ext_flags = 0;

    PFN_vkDestroyInstance destroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices enumPds = nullptr;
    PFN_vkGetPhysicalDeviceProperties getPdProps = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 getPdProps2 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures getPdFeats = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 getPdFeats2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties getPdMemProps = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getPdQfProps = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties getPdFmtProps = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties enumDevExt = nullptr;
    PFN_vkCreateDevice createDevice = nullptr;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;

    std::unordered_map<uint32_t, std::unique_ptr<Dev>> devs;

    ~Chan() {
        for (auto& p : pending_presents)
            if (p.ahb) AHardwareBuffer_release(static_cast<AHardwareBuffer*>(p.ahb));
        pending_presents.clear();
        if (presented) hwgpu_host_hide_game_buffer(slot);
        devs.clear();
        if (stage_ptr) hwgpu_host_heap_free(stage_ptr);
        if (fence_page) hwgpu_host_heap_free(fence_page);
        if (inst && destroyInstance) destroyInstance(inst, nullptr);
        hwgpu_host_set_current_program("");
    }

    void set_fence_slot(uint32_t fslot, uint32_t val) {
        if (!fence_page || fslot >= 1024u) return;
        __atomic_store_n(&fence_page[fslot], val, __ATOMIC_RELEASE);
        flush_cache_range(reinterpret_cast<uint8_t*>(&fence_page[fslot]), sizeof(uint32_t));
    }

    void poll_active_fences() {
        if (!fence_page || active_fences.empty()) return;
        for (size_t i = 0; i < active_fences.size(); ) {
            const auto& af = active_fences[i];
            if (af.getStatus(af.dev, af.vk) == VK_SUCCESS) {
                stat_active_fence_ns += now_ns() - af.submit_ns;
                ++stat_active_fence_count;
                completed_fence_gens[af.id] = af.gen;
                set_fence_slot(af.slot, af.gen);
                active_fences[i] = active_fences.back();
                active_fences.pop_back();
            } else {
                i++;
            }
        }
    }

    void deliver_present(size_t index) {
        PendingPresent p = pending_presents[index];
        pending_presents.erase(pending_presents.begin() + index);
        Dev* d = find_dev(p.dev_id);
        if (d) {
            auto it = d->swaps.find(p.swap_id);
            if (it != d->swaps.end()) {
                it->second->last_show_ns = now_ns();
                if (p.image_idx < it->second->imgs.size()) {
                    SwapchainImg& si = it->second->imgs[p.image_idx];
                    if (!p.render_fence_id ||
                        (si.render_fence_id == p.render_fence_id && si.render_fence_gen == p.render_fence_gen))
                        si.in_flight = false;
                }
            }
        }
        if (p.fullscreen)
            hwgpu_host_show_game_buffer(p.slot, p.generation, p.ahb, p.width, p.height, int(p.vsync));
        else
            hwgpu_host_show_window_buffer(p.slot, p.ahb, p.width, p.height, p.x, p.y,
                                          p.cw ? p.cw : p.width, p.ch ? p.ch : p.height, nullptr, int(p.vsync));
        if (p.ahb) AHardwareBuffer_release(static_cast<AHardwareBuffer*>(p.ahb));
    }

    void poll_pending_presents() {
        for (size_t i = 0; i < pending_presents.size();) {
            const PendingPresent& p = pending_presents[i];
            Dev* d = find_dev(p.dev_id);
            VkResult ready = VK_ERROR_DEVICE_LOST;
            if (d) {
                auto it = d->swaps.find(p.swap_id);
                if (it != d->swaps.end() && p.image_idx < it->second->imgs.size()) {
                    SwapchainImg& si = it->second->imgs[p.image_idx];
                    if (p.render_fence_id) {
                        auto done = completed_fence_gens.find(p.render_fence_id);
                        ready = done != completed_fence_gens.end() && done->second == p.render_fence_gen
                                    ? VK_SUCCESS : VK_NOT_READY;
                    } else {
                        ready = d->GetFenceStatus(d->vk, si.fence);
                    }
                }
            }
            if (ready == VK_SUCCESS) deliver_present(i);
            else if (ready != VK_NOT_READY) {
                if (pending_presents[i].ahb)
                    AHardwareBuffer_release(static_cast<AHardwareBuffer*>(pending_presents[i].ahb));
                pending_presents.erase(pending_presents.begin() + i);
            } else i++;
        }
    }

    void deliver_image_present(uint32_t dev_id, uint32_t swap_id, uint32_t image_idx) {
        for (size_t i = 0; i < pending_presents.size(); ++i) {
            const auto& p = pending_presents[i];
            if (p.dev_id != dev_id || p.swap_id != swap_id || p.image_idx != image_idx) continue;
            Dev* d = find_dev(dev_id);
            if (d) {
                bool ready = false;
                if (p.render_fence_id) {
                    auto done = completed_fence_gens.find(p.render_fence_id);
                    ready = done != completed_fence_gens.end() && done->second == p.render_fence_gen;
                } else {
                    ready = d->GetFenceStatus(d->vk, d->swaps[swap_id]->imgs[image_idx].fence) == VK_SUCCESS;
                }
                if (ready) deliver_present(i);
            }
            return;
        }
    }

    void drain_swapchain_presents(uint32_t dev_id, uint32_t swap_id) {
        Dev* d = find_dev(dev_id);
        if (d) {
            auto it = d->swaps.find(swap_id);
            if (it != d->swaps.end()) {
                bool wait_idle = false;
                for (const auto& si : it->second->imgs) wait_idle |= si.in_flight && si.render_fence_id;
                if (wait_idle && d->DeviceWaitIdle) {
                    d->DeviceWaitIdle(d->vk);
                    poll_active_fences();
                }
                for (auto& si : it->second->imgs) {
                    if (!si.in_flight) continue;
                    if (!si.render_fence_id)
                        d->WaitForFences(d->vk, 1, &si.fence, VK_TRUE, UINT64_MAX);
                }
            }
        }
        for (size_t i = 0; i < pending_presents.size();) {
            if (pending_presents[i].dev_id == dev_id && pending_presents[i].swap_id == swap_id)
                deliver_present(i);
            else i++;
        }
    }

    bool send(const void* data, size_t len) {
        return hwgpu_write_all(chan, gen, 0, data, len);
    }

    bool send_result(uint16_t op, uint32_t seq, VkResult res) {
        hwvk_reply r{};
        r.hdr.size = sizeof(r);
        r.hdr.magic = HWVK_MAGIC;
        r.hdr.op = op;
        r.hdr.flags = HWVK_REPLY;
        r.hdr.seq = seq;
        r.result = res;
        return send(&r, sizeof(r));
    }

    Dev* find_dev(uint32_t id) {
        auto it = devs.find(id);
        return it != devs.end() ? it->second.get() : nullptr;
    }

    int find_mem_type(uint32_t type_bits, VkMemoryPropertyFlags req) const {
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
            if ((type_bits & (1u << i)) &&
                (mem_props.memoryTypes[i].propertyFlags & req) == req)
                return int(i);
        }
        return -1;
    }
};

/* Helper: check if host physical device supports an extension */
static bool has_ext(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts)
        if (strcmp(e.extensionName, name) == 0) return true;
    return false;
}

/* ---- Opcode Handlers ---- */

static bool handle_hello(Chan& c, const hwvk_msg& hdr, const uint8_t* payload, size_t len) {
    Reader r(payload, len);
    uint32_t version = 0, pid = 0, path_bytes = 0, reserved = 0;
    if (!r.read(version) || !r.read(pid) || !r.read(path_bytes) || !r.read(reserved)) return false;
    std::string prog;
    if (path_bytes && path_bytes <= 4096) {
        const uint8_t* p = r.view(align4(path_bytes));
        if (!p) return false;
        prog.assign(reinterpret_cast<const char*>(p), path_bytes);
    }
    hwgpu_host_set_current_program(prog.c_str());
    LOGI("channel %u HELLO v%u pid=%u prog=%s", c.slot, version, pid, prog.c_str());
    if (version != HWVK_VERSION) return c.send_result(hdr.op, hdr.seq, VK_ERROR_INCOMPATIBLE_DRIVER);

    if (!g_vk.init()) return c.send_result(hdr.op, hdr.seq, VK_ERROR_INITIALIZATION_FAILED);

    if (!c.inst) {
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "HyperWin-HwVk";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app;
        VkResult vr = g_vk.createInstance(&ici, nullptr, &c.inst);
        if (vr != VK_SUCCESS) {
            LOGW("vkCreateInstance failed: %d", vr);
            return c.send_result(hdr.op, hdr.seq, vr);
        }
#define GI(field, name) c.field = reinterpret_cast<PFN_vk##name>(g_vk.gipa(c.inst, "vk" #name))
        GI(destroyInstance, DestroyInstance);
        GI(enumPds, EnumeratePhysicalDevices);
        GI(getPdProps, GetPhysicalDeviceProperties);
        GI(getPdProps2, GetPhysicalDeviceProperties2);
        GI(getPdFeats, GetPhysicalDeviceFeatures);
        GI(getPdFeats2, GetPhysicalDeviceFeatures2);
        GI(getPdMemProps, GetPhysicalDeviceMemoryProperties);
        GI(getPdQfProps, GetPhysicalDeviceQueueFamilyProperties);
        GI(getPdFmtProps, GetPhysicalDeviceFormatProperties);
        GI(enumDevExt, EnumerateDeviceExtensionProperties);
        GI(createDevice, CreateDevice);
        GI(getDeviceProcAddr, GetDeviceProcAddr);
#undef GI
        uint32_t n = 1;
        vr = c.enumPds(c.inst, &n, &c.pd);
        if ((vr != VK_SUCCESS && vr != VK_INCOMPLETE) || !n || !c.pd) {
            LOGW("vkEnumeratePhysicalDevices failed: %d (n=%u)", vr, n);
            return c.send_result(hdr.op, hdr.seq, VK_ERROR_INITIALIZATION_FAILED);
        }
    }

    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceFeatures feats{};
    c.getPdProps(c.pd, &props);
    c.getPdFeats(c.pd, &feats);
    c.getPdMemProps(c.pd, &c.mem_props);

    uint32_t qf_count = 0;
    c.getPdQfProps(c.pd, &qf_count, nullptr);
    if (qf_count > HWVK_MAX_QUEUE_FAMILIES) qf_count = HWVK_MAX_QUEUE_FAMILIES;
    VkQueueFamilyProperties qfs[HWVK_MAX_QUEUE_FAMILIES]{};
    c.getPdQfProps(c.pd, &qf_count, qfs);

    hwvk_fmt_prop fmts[HWVK_FORMAT_CACHE_COUNT]{};
    for (uint32_t f = 0; f < HWVK_FORMAT_CACHE_COUNT; f++) {
        VkFormatProperties fp{};
        c.getPdFmtProps(c.pd, static_cast<VkFormat>(f), &fp);
        fmts[f] = {fp.linearTilingFeatures, fp.optimalTilingFeatures, fp.bufferFeatures};
    }

    uint32_t ext_n = 0;
    c.enumDevExt(c.pd, nullptr, &ext_n, nullptr);
    c.avail_dev_exts.resize(ext_n);
    if (ext_n) c.enumDevExt(c.pd, nullptr, &ext_n, c.avail_dev_exts.data());

    /* Advertise VK_KHR_swapchain + extensions whose entrypoints are implemented (or pure SPIR-V/feature) */
    static const char* const kAllowExts[] = {
        "VK_KHR_maintenance1", "VK_KHR_maintenance2", "VK_KHR_maintenance3",
        "VK_KHR_dedicated_allocation", "VK_KHR_get_memory_requirements2",
        "VK_KHR_bind_memory2", "VK_KHR_shader_draw_parameters",
        "VK_KHR_storage_buffer_storage_class", "VK_KHR_variable_pointers",
        "VK_KHR_16bit_storage", "VK_KHR_8bit_storage", "VK_KHR_shader_float16_int8",
        "VK_KHR_relaxed_block_layout", "VK_KHR_uniform_buffer_standard_layout",
        "VK_KHR_scalar_block_layout", "VK_KHR_driver_properties",
        "VK_KHR_imageless_framebuffer", "VK_KHR_timeline_semaphore",
        "VK_KHR_create_renderpass2", "VK_KHR_dynamic_rendering", "VK_KHR_maintenance5",
        "VK_EXT_vertex_attribute_divisor",
        "VK_EXT_depth_clip_enable", "VK_EXT_robustness2",
        "VK_EXT_custom_border_color",
    };
    std::vector<hwvk_ext_prop> out_exts;
    {
        hwvk_ext_prop sc{};
        strcpy(sc.name, "VK_KHR_swapchain");
        sc.spec_version = 70;
        out_exts.push_back(sc);
    }
    for (const char* name : kAllowExts) {
        for (const auto& e : c.avail_dev_exts) {
            if (strcmp(e.extensionName, name) == 0) {
                hwvk_ext_prop ep{};
                strncpy(ep.name, e.extensionName, sizeof(ep.name) - 1);
                ep.spec_version = e.specVersion;
                out_exts.push_back(ep);
                break;
            }
        }
    }

    size_t body = sizeof(props) + sizeof(feats) + sizeof(c.mem_props) +
                  qf_count * sizeof(VkQueueFamilyProperties) +
                  sizeof(fmts) + out_exts.size() * sizeof(hwvk_ext_prop);
    std::vector<uint8_t> out(sizeof(hwvk_hello_reply) + align4(body), 0);
    auto* rep = reinterpret_cast<hwvk_hello_reply*>(out.data());
    rep->hdr.size = uint32_t(out.size());
    rep->hdr.magic = HWVK_MAGIC;
    rep->hdr.op = hdr.op;
    rep->hdr.flags = HWVK_REPLY;
    rep->hdr.seq = hdr.seq;
    rep->result = VK_SUCCESS;
    rep->version = HWVK_VERSION;
    rep->api_version = std::min(props.apiVersion, VK_API_VERSION_1_1);
    rep->props_size = sizeof(props);
    rep->feats_size = sizeof(feats);
    rep->mem_size = sizeof(c.mem_props);
    rep->queue_family_count = qf_count;
    rep->format_count = HWVK_FORMAT_CACHE_COUNT;
    rep->ext_count = uint32_t(out_exts.size());
    rep->has_ext_mem_host = has_ext(c.avail_dev_exts, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) ? 1u : 0u;
    if (!c.fence_page) {
        uint64_t foff = 0;
        if (void* fp = hwgpu_host_heap_grant(c.slot, 4096, &foff)) {
            memset(fp, 0, 4096);
            flush_cache_range(static_cast<uint8_t*>(fp), 4096);
            c.fence_page = static_cast<uint32_t*>(fp);
            c.fence_off = foff;
            c.fence_size = 4096;
        }
    }
    rep->fence_heap_offset = c.fence_off;
    rep->fence_heap_size = c.fence_size;

    /* Query extended 1.1/1.2 properties & features once at HELLO */
    rep->subgroup_size = 16;
    rep->subgroup_stages = VK_SHADER_STAGE_ALL;
    rep->subgroup_ops = VK_SUBGROUP_FEATURE_BASIC_BIT;
    rep->max_per_set_descriptors = 1024;
    rep->max_memory_allocation_size = 1ull << 30;
    rep->max_vtx_attrib_divisor = 0xFFFFFFFFu;
    rep->max_custom_border_color_samplers = 4096u;
    strncpy(rep->driver_name, "Mali", sizeof(rep->driver_name) - 1);
    strncpy(rep->driver_info, "HyperWin HwVk", sizeof(rep->driver_info) - 1);
    if (c.getPdProps2) {
        VkPhysicalDeviceSubgroupProperties sg{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, nullptr};
        VkPhysicalDeviceMaintenance3Properties m3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES, &sg};
        VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, &m3};
        VkPhysicalDeviceMaintenance5Properties m5p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_PROPERTIES, nullptr};
        VkPhysicalDeviceCustomBorderColorPropertiesEXT bcp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT, nullptr};
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &idp};
        VkBaseOutStructure* prop_tail = reinterpret_cast<VkBaseOutStructure*>(&drv);
        if (has_ext(c.avail_dev_exts, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
            prop_tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&m5p);
            prop_tail = reinterpret_cast<VkBaseOutStructure*>(&m5p);
        }
        if (has_ext(c.avail_dev_exts, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME))
            prop_tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&bcp);
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
        c.getPdProps2(c.pd, &p2);
        if (sg.subgroupSize) {
            rep->subgroup_size = sg.subgroupSize;
            rep->subgroup_stages = sg.supportedStages;
            rep->subgroup_ops = sg.supportedOperations;
            rep->subgroup_quad_all_stages = sg.quadOperationsInAllStages;
        }
        if (m3.maxPerSetDescriptors) rep->max_per_set_descriptors = m3.maxPerSetDescriptors;
        if (m3.maxMemoryAllocationSize) rep->max_memory_allocation_size = m3.maxMemoryAllocationSize;
        rep->driver_id = uint32_t(drv.driverID);
        if (drv.driverName[0]) strncpy(rep->driver_name, drv.driverName, sizeof(rep->driver_name) - 1);
        if (drv.driverInfo[0]) strncpy(rep->driver_info, drv.driverInfo, sizeof(rep->driver_info) - 1);
        if (has_ext(c.avail_dev_exts, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME) && bcp.maxCustomBorderColorSamplers)
            rep->max_custom_border_color_samplers = bcp.maxCustomBorderColorSamplers;
        if (has_ext(c.avail_dev_exts, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
            if (m5p.earlyFragmentMultisampleCoverageAfterSampleCounting) rep->maintenance5_props |= HWVK_MAINT5_PROP_EARLY_MSAA_COVERAGE;
            if (m5p.earlyFragmentSampleMaskTestBeforeSampleCounting) rep->maintenance5_props |= HWVK_MAINT5_PROP_EARLY_SAMPLE_MASK;
            if (m5p.depthStencilSwizzleOneSupport) rep->maintenance5_props |= HWVK_MAINT5_PROP_DEPTH_STENCIL_SWIZZLE;
            if (m5p.polygonModePointSize) rep->maintenance5_props |= HWVK_MAINT5_PROP_POLYGON_MODE_POINT_SIZE;
            if (m5p.nonStrictSinglePixelWideLinesUseParallelogram) rep->maintenance5_props |= HWVK_MAINT5_PROP_NONSTRICT_THIN_LINES;
            if (m5p.nonStrictWideLinesUseParallelogram) rep->maintenance5_props |= HWVK_MAINT5_PROP_NONSTRICT_WIDE_LINES;
        }
        memcpy(rep->device_uuid, idp.deviceUUID, 16);
        memcpy(rep->driver_uuid, idp.driverUUID, 16);
    }
    if (c.getPdFeats2) {
        VkPhysicalDevice16BitStorageFeatures f16s{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, nullptr};
        VkPhysicalDevice8BitStorageFeatures f8s{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES, &f16s};
        VkPhysicalDeviceShaderFloat16Int8Features ff16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, &f8s};
        VkPhysicalDeviceUniformBufferStandardLayoutFeatures fubo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES, &ff16};
        VkPhysicalDeviceScalarBlockLayoutFeatures fsc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES, &fubo};
        VkPhysicalDeviceShaderDrawParametersFeatures fsdp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES, &fsc};
        VkPhysicalDeviceVariablePointersFeatures fvp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES, &fsdp};
        VkPhysicalDeviceMultiviewFeatures fmv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES, &fvp};
        VkPhysicalDeviceSamplerYcbcrConversionFeatures fyc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES, &fmv};
        VkPhysicalDeviceTimelineSemaphoreFeatures fts{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, &fyc};
        VkPhysicalDeviceRobustness2FeaturesEXT fr2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, &fts};
        VkPhysicalDeviceDynamicRenderingFeatures fdr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, nullptr};
        VkPhysicalDeviceMaintenance5Features fm5{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES, nullptr};
        VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT fdiv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT, nullptr};
        VkPhysicalDeviceDepthClipEnableFeaturesEXT fdepth{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, nullptr};
        VkPhysicalDeviceCustomBorderColorFeaturesEXT fbc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, nullptr};
        VkBaseOutStructure* feature_tail = reinterpret_cast<VkBaseOutStructure*>(&f16s);
        if (has_ext(c.avail_dev_exts, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME)) {
            feature_tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&fdiv);
            feature_tail = reinterpret_cast<VkBaseOutStructure*>(&fdiv);
        }
        if (has_ext(c.avail_dev_exts, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME)) {
            feature_tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&fdepth);
            feature_tail = reinterpret_cast<VkBaseOutStructure*>(&fdepth);
        }
        if (has_ext(c.avail_dev_exts, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
            feature_tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&fbc);
            feature_tail = reinterpret_cast<VkBaseOutStructure*>(&fbc);
        }
        if (has_ext(c.avail_dev_exts, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
            feature_tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&fdr);
            feature_tail = reinterpret_cast<VkBaseOutStructure*>(&fdr);
        }
        if (has_ext(c.avail_dev_exts, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
            feature_tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&fm5);
        }
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fr2};
        c.getPdFeats2(c.pd, &f2);
        uint32_t ef = 0;
        if (f16s.storageBuffer16BitAccess) ef |= HWVK_FEAT_16BIT_STORAGE;
        if (f8s.storageBuffer8BitAccess) ef |= HWVK_FEAT_8BIT_STORAGE;
        if (ff16.shaderFloat16) ef |= HWVK_FEAT_SHADER_F16;
        if (ff16.shaderInt8) ef |= HWVK_FEAT_SHADER_INT8;
        if (fubo.uniformBufferStandardLayout) ef |= HWVK_FEAT_UBO_STD_LAYOUT;
        if (fsc.scalarBlockLayout) ef |= HWVK_FEAT_SCALAR_BLOCK_LAYOUT;
        if (fsdp.shaderDrawParameters) ef |= HWVK_FEAT_SHADER_DRAW_PARAMS;
        if (fvp.variablePointers) ef |= HWVK_FEAT_VAR_PTRS;
        if (fmv.multiview) ef |= HWVK_FEAT_MULTIVIEW;
        if (fyc.samplerYcbcrConversion) ef |= HWVK_FEAT_SAMPLER_YCBCR;
        if (fts.timelineSemaphore) ef |= HWVK_FEAT_TIMELINE_SEMAPHORE;
        if (fr2.nullDescriptor) ef |= HWVK_FEAT_ROBUSTNESS2_NULL_DESC;
        if (fdiv.vertexAttributeInstanceRateDivisor) ef |= HWVK_FEAT_VTX_DIVISOR;
        if (fdepth.depthClipEnable) ef |= HWVK_FEAT_DEPTH_CLIP_ENABLE;
        if (fbc.customBorderColors && fbc.customBorderColorWithoutFormat) ef |= HWVK_FEAT_CUSTOM_BORDER_COLOR;
        if (fdr.dynamicRendering) ef |= HWVK_FEAT_DYNAMIC_RENDERING;
        if (fm5.maintenance5) ef |= HWVK_FEAT_MAINTENANCE5;
        rep->ext_flags = ef;
        c.ext_flags = ef;
    }

    uint8_t* dst = out.data() + sizeof(hwvk_hello_reply);
    memcpy(dst, &props, sizeof(props)); dst += sizeof(props);
    memcpy(dst, &feats, sizeof(feats)); dst += sizeof(feats);
    memcpy(dst, &c.mem_props, sizeof(c.mem_props)); dst += sizeof(c.mem_props);
    memcpy(dst, qfs, qf_count * sizeof(VkQueueFamilyProperties)); dst += qf_count * sizeof(VkQueueFamilyProperties);
    memcpy(dst, fmts, sizeof(fmts)); dst += sizeof(fmts);
    if (!out_exts.empty()) memcpy(dst, out_exts.data(), out_exts.size() * sizeof(hwvk_ext_prop));

    LOGI("channel %u HELLO ok: %s api=0x%x exts=%zu", c.slot, props.deviceName, rep->api_version, out_exts.size());
    return c.send(out.data(), out.size());
}

static bool handle_create_device(Chan& c, const hwvk_msg& hdr, const uint8_t* payload, size_t len) {
    Reader r(payload, len);
    uint32_t device_id = 0, qr_count = 0, feats_size = 0, ext_count = 0;
    if (!r.read(device_id) || !r.read(qr_count) || !r.read(feats_size) || !r.read(ext_count)) return false;

    std::vector<hwvk_queue_req> qrs(qr_count);
    for (uint32_t i = 0; i < qr_count; i++) if (!r.read(qrs[i])) return false;

    VkPhysicalDeviceFeatures feats{};
    bool has_feats = feats_size > 0;
    if (has_feats) {
        if (feats_size > sizeof(feats)) return false;
        if (!r.take(&feats, feats_size)) return false;
    }

    std::vector<std::string> req_exts;
    std::vector<const char*> ext_ptrs;
    for (uint32_t i = 0; i < ext_count; i++) {
        const uint8_t* p = r.view(256);
        if (!p) return false;
        char buf[257]{};
        memcpy(buf, p, 256);
        if (strcmp(buf, "VK_KHR_swapchain") == 0) continue; // implemented via AHB on phone
        if (has_ext(c.avail_dev_exts, buf)) req_exts.emplace_back(buf);
    }

    /* Always enable AHB external memory + external_memory_host when supported */
    bool has_ahb = has_ext(c.avail_dev_exts, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
    bool has_emh = has_ext(c.avail_dev_exts, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    if (has_ahb || has_emh) {
        const char* extra_exts[] = {
            VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
            VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
            VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
            VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
            VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        };
        for (const char* e : extra_exts) {
            if (has_ext(c.avail_dev_exts, e) &&
                std::find(req_exts.begin(), req_exts.end(), e) == req_exts.end())
                req_exts.emplace_back(e);
        }
    }
    for (const auto& s : req_exts) ext_ptrs.push_back(s.c_str());

    std::vector<std::vector<float>> prios(qr_count);
    std::vector<VkDeviceQueueCreateInfo> qcis(qr_count);
    for (uint32_t i = 0; i < qr_count; i++) {
        prios[i].assign(qrs[i].queue_count, 1.0f);
        qcis[i] = {};
        qcis[i].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qcis[i].queueFamilyIndex = qrs[i].family_index;
        qcis[i].queueCount = qrs[i].queue_count;
        qcis[i].pQueuePriorities = prios[i].data();
    }

    auto wants = [&](const char* name) {
        return std::find(req_exts.begin(), req_exts.end(), name) != req_exts.end();
    };
    void* dci_pnext = nullptr;
    auto chain_feature = [&](auto& feature) {
        feature.pNext = dci_pnext;
        dci_pnext = &feature;
    };
    VkPhysicalDevice16BitStorageFeatures f16{};
    f16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
    f16.storageBuffer16BitAccess = (c.ext_flags & HWVK_FEAT_16BIT_STORAGE) ? VK_TRUE : VK_FALSE;
    f16.uniformAndStorageBuffer16BitAccess = f16.storageBuffer16BitAccess;
    if (wants("VK_KHR_16bit_storage")) chain_feature(f16);
    VkPhysicalDevice8BitStorageFeatures f8{};
    f8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES;
    f8.storageBuffer8BitAccess = (c.ext_flags & HWVK_FEAT_8BIT_STORAGE) ? VK_TRUE : VK_FALSE;
    f8.uniformAndStorageBuffer8BitAccess = f8.storageBuffer8BitAccess;
    if (wants("VK_KHR_8bit_storage")) chain_feature(f8);
    VkPhysicalDeviceShaderFloat16Int8Features ff16{};
    ff16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
    ff16.shaderFloat16 = (c.ext_flags & HWVK_FEAT_SHADER_F16) ? VK_TRUE : VK_FALSE;
    ff16.shaderInt8 = (c.ext_flags & HWVK_FEAT_SHADER_INT8) ? VK_TRUE : VK_FALSE;
    if (wants("VK_KHR_shader_float16_int8")) chain_feature(ff16);
    VkPhysicalDeviceUniformBufferStandardLayoutFeatures fubo{};
    fubo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES;
    fubo.uniformBufferStandardLayout = (c.ext_flags & HWVK_FEAT_UBO_STD_LAYOUT) ? VK_TRUE : VK_FALSE;
    if (wants("VK_KHR_uniform_buffer_standard_layout")) chain_feature(fubo);
    VkPhysicalDeviceScalarBlockLayoutFeatures fscalar{};
    fscalar.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES;
    fscalar.scalarBlockLayout = (c.ext_flags & HWVK_FEAT_SCALAR_BLOCK_LAYOUT) ? VK_TRUE : VK_FALSE;
    if (wants("VK_KHR_scalar_block_layout")) chain_feature(fscalar);
    VkPhysicalDeviceShaderDrawParametersFeatures fdraw{};
    fdraw.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
    fdraw.shaderDrawParameters = (c.ext_flags & HWVK_FEAT_SHADER_DRAW_PARAMS) ? VK_TRUE : VK_FALSE;
    if (wants("VK_KHR_shader_draw_parameters")) chain_feature(fdraw);
    VkPhysicalDeviceVariablePointersFeatures fvp{};
    fvp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES;
    fvp.variablePointersStorageBuffer = (c.ext_flags & HWVK_FEAT_VAR_PTRS) ? VK_TRUE : VK_FALSE;
    fvp.variablePointers = fvp.variablePointersStorageBuffer;
    if (wants("VK_KHR_variable_pointers")) chain_feature(fvp);
    VkPhysicalDeviceMultiviewFeatures fmv{};
    fmv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
    fmv.multiview = (c.ext_flags & HWVK_FEAT_MULTIVIEW) ? VK_TRUE : VK_FALSE;
    if (wants("VK_KHR_multiview")) chain_feature(fmv);
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT fdiv{};
    fdiv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT;
    fdiv.vertexAttributeInstanceRateDivisor = (c.ext_flags & HWVK_FEAT_VTX_DIVISOR) ? VK_TRUE : VK_FALSE;
    if (wants(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME)) chain_feature(fdiv);
    VkPhysicalDeviceDepthClipEnableFeaturesEXT fdepth{};
    fdepth.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT;
    fdepth.depthClipEnable = (c.ext_flags & HWVK_FEAT_DEPTH_CLIP_ENABLE) ? VK_TRUE : VK_FALSE;
    if (wants(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME)) chain_feature(fdepth);
    VkPhysicalDeviceCustomBorderColorFeaturesEXT fbc{};
    fbc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
    fbc.customBorderColors = (c.ext_flags & HWVK_FEAT_CUSTOM_BORDER_COLOR) ? VK_TRUE : VK_FALSE;
    fbc.customBorderColorWithoutFormat = fbc.customBorderColors;
    if (wants(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) chain_feature(fbc);
    VkPhysicalDeviceTimelineSemaphoreFeatures ts_feat{};
    ts_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    ts_feat.timelineSemaphore = (c.ext_flags & HWVK_FEAT_TIMELINE_SEMAPHORE) ? VK_TRUE : VK_FALSE;
    if (wants("VK_KHR_timeline_semaphore")) chain_feature(ts_feat);
    VkPhysicalDeviceRobustness2FeaturesEXT r2_feat{};
    r2_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
    r2_feat.nullDescriptor = (c.ext_flags & HWVK_FEAT_ROBUSTNESS2_NULL_DESC) ? VK_TRUE : VK_FALSE;
    if (wants("VK_EXT_robustness2")) chain_feature(r2_feat);
    VkPhysicalDeviceDynamicRenderingFeatures dr_feat{};
    dr_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
    dr_feat.dynamicRendering = (c.ext_flags & HWVK_FEAT_DYNAMIC_RENDERING) ? VK_TRUE : VK_FALSE;
    if (wants(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) chain_feature(dr_feat);
    VkPhysicalDeviceMaintenance5Features m5_feat{};
    m5_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES;
    m5_feat.maintenance5 = (c.ext_flags & HWVK_FEAT_MAINTENANCE5) ? VK_TRUE : VK_FALSE;
    if (wants(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) chain_feature(m5_feat);

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = dci_pnext;
    dci.queueCreateInfoCount = uint32_t(qcis.size());
    dci.pQueueCreateInfos = qcis.data();
    dci.enabledExtensionCount = uint32_t(ext_ptrs.size());
    dci.ppEnabledExtensionNames = ext_ptrs.data();
    dci.pEnabledFeatures = has_feats ? &feats : nullptr;

    VkDevice vkdev = VK_NULL_HANDLE;
    VkResult vr = c.createDevice(c.pd, &dci, nullptr, &vkdev);
    if (vr != VK_SUCCESS) {
        LOGW("vkCreateDevice failed: %d", vr);
        if (!(hdr.flags & HWVK_NO_REPLY)) return c.send_result(hdr.op, hdr.seq, vr);
        return true;
    }

    auto dev = std::make_unique<Dev>();
    dev->vk = vkdev;
    dev->has_ahb_ext = has_ahb;
    dev->has_ext_mem_host = has_emh;
    dev->load_fns(c.getDeviceProcAddr);
    if (!qrs.empty()) dev->graphics_qf = qrs[0].family_index;

    for (const auto& qr : qrs) {
        for (uint32_t q = 0; q < qr.queue_count; q++) {
            VkQueue vq = VK_NULL_HANDLE;
            dev->GetDeviceQueue(vkdev, qr.family_index, q, &vq);
            dev->queues[qr.first_queue_id + q] = vq;
        }
    }
    c.devs[device_id] = std::move(dev);
    if (!(hdr.flags & HWVK_NO_REPLY)) return c.send_result(hdr.op, hdr.seq, VK_SUCCESS);
    return true;
}

static bool handle_cb_record(Chan& c, const uint8_t* payload, size_t len) {
    Reader r(payload, len);
    uint32_t dev_id = 0, pool_id = 0, cb_id = 0, level = 0, begin_flags = 0, stream_bytes = 0;
    if (!r.read(dev_id) || !r.read(pool_id) || !r.read(cb_id) || !r.read(level) ||
        !r.read(begin_flags) || !r.read(stream_bytes)) return false;
    const uint8_t* stream = r.view(align4(stream_bytes));
    if (!stream) return false;

    Dev* d = c.find_dev(dev_id);
    if (!d) return true;
    VkCommandPool pool = d->cmd_pools[pool_id];
    if (!pool) return true;

    VkCommandBuffer cb = VK_NULL_HANDLE;
    auto it = d->cbs.find(cb_id);
    if (it == d->cbs.end()) {
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool;
        ai.level = static_cast<VkCommandBufferLevel>(level);
        ai.commandBufferCount = 1;
        if (d->AllocateCommandBuffers(d->vk, &ai, &cb) != VK_SUCCESS) return true;
        d->cbs[cb_id] = {pool, cb};
    } else {
        cb = it->second.second;
    }

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = begin_flags;
    if (d->BeginCommandBuffer(cb, &bi) != VK_SUCCESS) return true;

    Reader sr(stream, stream_bytes);
    while (sr.left >= sizeof(hwvk_cmd_hdr)) {
        hwvk_cmd_hdr ch{};
        if (!sr.read(ch) || ch.size < sizeof(hwvk_cmd_hdr) || ch.size - sizeof(hwvk_cmd_hdr) > sr.left) break;
        const uint8_t* cp = sr.view(ch.size - sizeof(hwvk_cmd_hdr));
        if (!cp) break;
        Reader cr(cp, ch.size - sizeof(hwvk_cmd_hdr));

        switch (ch.cmd) {
            case HWVK_CMD_BEGIN_RENDER_PASS: {
                hwvk_cmd_begin_rp b{};
                if (!cr.read(b)) break;
                std::vector<VkClearValue> clears(b.clear_count);
                if (b.clear_count && !cr.take(clears.data(), b.clear_count * sizeof(VkClearValue))) break;
                VkRenderPassBeginInfo rpbi{};
                rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                rpbi.renderPass = d->rps[b.rp_id];
                rpbi.framebuffer = d->fbs[b.fb_id];
                rpbi.renderArea = {{b.area.x, b.area.y}, {b.area.width, b.area.height}};
                rpbi.clearValueCount = b.clear_count;
                rpbi.pClearValues = clears.data();
                d->CmdBeginRenderPass(cb, &rpbi, static_cast<VkSubpassContents>(b.contents));
                break;
            }
            case HWVK_CMD_NEXT_SUBPASS: {
                uint32_t contents = 0;
                if (cr.read(contents)) d->CmdNextSubpass(cb, static_cast<VkSubpassContents>(contents));
                break;
            }
            case HWVK_CMD_END_RENDER_PASS:
                d->CmdEndRenderPass(cb);
                break;
            case HWVK_CMD_BEGIN_RENDERING: {
                hwvk_cmd_begin_rendering b{};
                if (!cr.read(b)) break;
                std::vector<VkRenderingAttachmentInfo> colors(b.color_count);
                auto read_attachment = [&](VkRenderingAttachmentInfo& a) -> bool {
                    hwvk_rendering_attachment wa{};
                    if (!cr.read(wa)) return false;
                    a = {};
                    a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                    a.imageView = wa.image_view_id ? d->img_views[wa.image_view_id] : VK_NULL_HANDLE;
                    a.imageLayout = static_cast<VkImageLayout>(wa.image_layout);
                    a.resolveMode = static_cast<VkResolveModeFlagBits>(wa.resolve_mode);
                    a.resolveImageView = wa.resolve_view_id ? d->img_views[wa.resolve_view_id] : VK_NULL_HANDLE;
                    a.resolveImageLayout = static_cast<VkImageLayout>(wa.resolve_layout);
                    a.loadOp = static_cast<VkAttachmentLoadOp>(wa.load_op);
                    a.storeOp = static_cast<VkAttachmentStoreOp>(wa.store_op);
                    memcpy(&a.clearValue, wa.clear_value, sizeof(a.clearValue));
                    return true;
                };
                bool ok = true;
                for (auto& a : colors) ok = read_attachment(a) && ok;
                VkRenderingAttachmentInfo depth{}, stencil{};
                if (b.has_depth) ok = read_attachment(depth) && ok;
                if (b.has_stencil) ok = read_attachment(stencil) && ok;
                if (!ok || !d->CmdBeginRenderingKHR) break;
                VkRenderingInfo ri{};
                ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
                ri.flags = b.flags;
                ri.renderArea = {{b.area.x, b.area.y}, {b.area.width, b.area.height}};
                ri.layerCount = b.layer_count;
                ri.viewMask = b.view_mask;
                ri.colorAttachmentCount = b.color_count;
                ri.pColorAttachments = colors.empty() ? nullptr : colors.data();
                ri.pDepthAttachment = b.has_depth ? &depth : nullptr;
                ri.pStencilAttachment = b.has_stencil ? &stencil : nullptr;
                d->CmdBeginRenderingKHR(cb, &ri);
                break;
            }
            case HWVK_CMD_END_RENDERING:
                if (d->CmdEndRenderingKHR) d->CmdEndRenderingKHR(cb);
                break;
            case HWVK_CMD_BIND_PIPELINE: {
                hwvk_cmd_bind_pipe bp{};
                if (cr.read(bp)) d->CmdBindPipeline(cb, static_cast<VkPipelineBindPoint>(bp.bind_point), d->pipes[bp.pipe_id]);
                break;
            }
            case HWVK_CMD_SET_VIEWPORT: {
                hwvk_cmd_set_vp sv{};
                if (!cr.read(sv)) break;
                std::vector<VkViewport> vps(sv.count);
                for (uint32_t i = 0; i < sv.count; i++) {
                    hwvk_viewport v{};
                    cr.read(v);
                    vps[i] = {v.x, v.y, v.width, v.height, v.min_depth, v.max_depth};
                }
                if (cr.ok && sv.count) d->CmdSetViewport(cb, sv.first, sv.count, vps.data());
                break;
            }
            case HWVK_CMD_SET_SCISSOR: {
                hwvk_cmd_set_sc ss{};
                if (!cr.read(ss)) break;
                std::vector<VkRect2D> scs(ss.count);
                for (uint32_t i = 0; i < ss.count; i++) {
                    hwvk_rect2d rc{};
                    cr.read(rc);
                    scs[i] = {{rc.x, rc.y}, {rc.width, rc.height}};
                }
                if (cr.ok && ss.count) d->CmdSetScissor(cb, ss.first, ss.count, scs.data());
                break;
            }
            case HWVK_CMD_SET_LINE_WIDTH: {
                float w = 1.0f;
                if (cr.read(w)) d->CmdSetLineWidth(cb, w);
                break;
            }
            case HWVK_CMD_SET_DEPTH_BIAS: {
                float c0 = 0, cl = 0, sl = 0;
                if (cr.read(c0) && cr.read(cl) && cr.read(sl)) d->CmdSetDepthBias(cb, c0, cl, sl);
                break;
            }
            case HWVK_CMD_SET_BLEND_CONSTANTS: {
                float bc[4]{};
                if (cr.take(bc, sizeof(bc))) d->CmdSetBlendConstants(cb, bc);
                break;
            }
            case HWVK_CMD_SET_DEPTH_BOUNDS: {
                float mn = 0, mx = 1;
                if (cr.read(mn) && cr.read(mx)) d->CmdSetDepthBounds(cb, mn, mx);
                break;
            }
            case HWVK_CMD_SET_STENCIL_COMPARE_MASK: {
                uint32_t face = 0, mask = 0;
                if (cr.read(face) && cr.read(mask)) d->CmdSetStencilCompareMask(cb, face, mask);
                break;
            }
            case HWVK_CMD_SET_STENCIL_WRITE_MASK: {
                uint32_t face = 0, mask = 0;
                if (cr.read(face) && cr.read(mask)) d->CmdSetStencilWriteMask(cb, face, mask);
                break;
            }
            case HWVK_CMD_SET_STENCIL_REFERENCE: {
                uint32_t face = 0, ref = 0;
                if (cr.read(face) && cr.read(ref)) d->CmdSetStencilReference(cb, face, ref);
                break;
            }
            case HWVK_CMD_BIND_DESC_SETS: {
                hwvk_cmd_bind_ds bd{};
                if (!cr.read(bd)) break;
                std::vector<VkDescriptorSet> sets(bd.set_count);
                for (uint32_t i = 0; i < bd.set_count; i++) {
                    uint32_t id = 0; cr.read(id);
                    sets[i] = d->desc_sets[id];
                }
                std::vector<uint32_t> doffs(bd.dyn_off_count);
                if (bd.dyn_off_count) cr.take(doffs.data(), bd.dyn_off_count * sizeof(uint32_t));
                if (cr.ok) d->CmdBindDescriptorSets(cb, static_cast<VkPipelineBindPoint>(bd.bind_point),
                                                    d->pipe_layouts[bd.layout_id], bd.first_set,
                                                    bd.set_count, sets.data(),
                                                    bd.dyn_off_count, doffs.data());
                break;
            }
            case HWVK_CMD_BIND_INDEX_BUFFER: {
                hwvk_cmd_bind_ib bi{};
                if (cr.read(bi)) d->CmdBindIndexBuffer(cb, d->bufs[bi.buf_id], bi.offset, static_cast<VkIndexType>(bi.index_type));
                break;
            }
            case HWVK_CMD_BIND_INDEX_BUFFER2: {
                hwvk_cmd_bind_ib2 bi{};
                if (cr.read(bi)) {
                    VkBuffer buffer = bi.buf_id ? d->bufs[bi.buf_id] : VK_NULL_HANDLE;
                    if (d->CmdBindIndexBuffer2KHR)
                        d->CmdBindIndexBuffer2KHR(cb, buffer, bi.offset, bi.size, static_cast<VkIndexType>(bi.index_type));
                    else if (d->CmdBindIndexBuffer)
                        d->CmdBindIndexBuffer(cb, buffer, bi.offset, static_cast<VkIndexType>(bi.index_type));
                }
                break;
            }
            case HWVK_CMD_BIND_VERTEX_BUFFERS: {
                hwvk_cmd_bind_vb bv{};
                if (!cr.read(bv)) break;
                std::vector<VkBuffer> bufs(bv.count);
                std::vector<VkDeviceSize> offs(bv.count);
                for (uint32_t i = 0; i < bv.count; i++) { uint32_t id = 0; cr.read(id); bufs[i] = d->bufs[id]; }
                for (uint32_t i = 0; i < bv.count; i++) { uint64_t o = 0; cr.read(o); offs[i] = o; }
                if (cr.ok && bv.count) d->CmdBindVertexBuffers(cb, bv.first_binding, bv.count, bufs.data(), offs.data());
                break;
            }
            case HWVK_CMD_DRAW: {
                hwvk_cmd_draw dr{};
                if (cr.read(dr)) d->CmdDraw(cb, dr.vertex_count, dr.instance_count, dr.first_vertex, dr.first_instance);
                break;
            }
            case HWVK_CMD_DRAW_INDEXED: {
                hwvk_cmd_draw_idx dr{};
                if (cr.read(dr)) d->CmdDrawIndexed(cb, dr.index_count, dr.instance_count, dr.first_index, dr.vertex_offset, dr.first_instance);
                break;
            }
            case HWVK_CMD_DISPATCH: {
                hwvk_cmd_dispatch dp{};
                if (cr.read(dp)) d->CmdDispatch(cb, dp.gx, dp.gy, dp.gz);
                break;
            }
            case HWVK_CMD_COPY_BUFFER: {
                hwvk_cmd_copy_buf cb_op{};
                if (!cr.read(cb_op)) break;
                std::vector<VkBufferCopy> regs(cb_op.region_count);
                if (cb_op.region_count && cr.take(regs.data(), cb_op.region_count * sizeof(VkBufferCopy)))
                    d->CmdCopyBuffer(cb, d->bufs[cb_op.src_id], d->bufs[cb_op.dst_id], cb_op.region_count, regs.data());
                break;
            }
            case HWVK_CMD_COPY_BUFFER_TO_IMAGE: {
                hwvk_cmd_copy_buf_img op{};
                if (!cr.read(op)) break;
                std::vector<VkBufferImageCopy> regs(op.region_count);
                if (op.region_count && cr.take(regs.data(), op.region_count * sizeof(VkBufferImageCopy)))
                    d->CmdCopyBufferToImage(cb, d->bufs[op.buf_id], d->imgs[op.img_id],
                                            static_cast<VkImageLayout>(op.img_layout), op.region_count, regs.data());
                break;
            }
            case HWVK_CMD_COPY_IMAGE_TO_BUFFER: {
                hwvk_cmd_copy_buf_img op{};
                if (!cr.read(op)) break;
                std::vector<VkBufferImageCopy> regs(op.region_count);
                if (op.region_count && cr.take(regs.data(), op.region_count * sizeof(VkBufferImageCopy)))
                    d->CmdCopyImageToBuffer(cb, d->imgs[op.img_id], static_cast<VkImageLayout>(op.img_layout),
                                            d->bufs[op.buf_id], op.region_count, regs.data());
                break;
            }
            case HWVK_CMD_COPY_IMAGE: {
                hwvk_cmd_copy_img op{};
                if (!cr.read(op)) break;
                std::vector<VkImageCopy> regs(op.region_count);
                if (op.region_count && cr.take(regs.data(), op.region_count * sizeof(VkImageCopy)))
                    d->CmdCopyImage(cb, d->imgs[op.src_id], static_cast<VkImageLayout>(op.src_layout),
                                    d->imgs[op.dst_id], static_cast<VkImageLayout>(op.dst_layout),
                                    op.region_count, regs.data());
                break;
            }
            case HWVK_CMD_BLIT_IMAGE: {
                hwvk_cmd_blit_img op{};
                if (!cr.read(op)) break;
                std::vector<VkImageBlit> regs(op.region_count);
                if (op.region_count && cr.take(regs.data(), op.region_count * sizeof(VkImageBlit)))
                    d->CmdBlitImage(cb, d->imgs[op.src_id], static_cast<VkImageLayout>(op.src_layout),
                                    d->imgs[op.dst_id], static_cast<VkImageLayout>(op.dst_layout),
                                    op.region_count, regs.data(), static_cast<VkFilter>(op.filter));
                break;
            }
            case HWVK_CMD_RESOLVE_IMAGE: {
                hwvk_cmd_copy_img op{};
                if (!cr.read(op)) break;
                std::vector<VkImageResolve> regs(op.region_count);
                if (op.region_count && cr.take(regs.data(), op.region_count * sizeof(VkImageResolve)))
                    d->CmdResolveImage(cb, d->imgs[op.src_id], static_cast<VkImageLayout>(op.src_layout),
                                       d->imgs[op.dst_id], static_cast<VkImageLayout>(op.dst_layout),
                                       op.region_count, regs.data());
                break;
            }
            case HWVK_CMD_PUSH_CONSTANTS: {
                hwvk_cmd_push_const pc{};
                if (!cr.read(pc)) break;
                const uint8_t* data = cr.view(align4(pc.size));
                if (data) d->CmdPushConstants(cb, d->pipe_layouts[pc.layout_id], pc.stage_flags, pc.offset, pc.size, data);
                break;
            }
            case HWVK_CMD_PIPELINE_BARRIER: {
                hwvk_cmd_barrier br{};
                if (!cr.read(br)) break;
                std::vector<VkMemoryBarrier> mbs(br.mem_count);
                for (uint32_t i = 0; i < br.mem_count; i++) {
                    hwvk_mem_barrier m{}; cr.read(m);
                    mbs[i] = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, m.src_access, m.dst_access};
                }
                std::vector<VkBufferMemoryBarrier> bbs(br.buf_count);
                for (uint32_t i = 0; i < br.buf_count; i++) {
                    hwvk_buf_barrier b{}; cr.read(b);
                    bbs[i] = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, b.src_access, b.dst_access,
                              b.src_qf, b.dst_qf, d->bufs[b.buf_id], b.offset, b.size};
                }
                std::vector<VkImageMemoryBarrier> ibs(br.img_count);
                for (uint32_t i = 0; i < br.img_count; i++) {
                    hwvk_img_barrier im{}; cr.read(im);
                    ibs[i] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, im.src_access, im.dst_access,
                              static_cast<VkImageLayout>(im.old_layout), static_cast<VkImageLayout>(im.new_layout),
                              im.src_qf, im.dst_qf, d->imgs[im.img_id],
                              {im.aspect_mask, im.base_mip, im.level_count, im.base_layer, im.layer_count}};
                }
                if (cr.ok) d->CmdPipelineBarrier(cb, br.src_stage, br.dst_stage, br.dep_flags,
                                                 br.mem_count, mbs.data(), br.buf_count, bbs.data(),
                                                 br.img_count, ibs.data());
                break;
            }
            case HWVK_CMD_FILL_BUFFER: {
                hwvk_cmd_fill_buf fb{};
                if (cr.read(fb)) d->CmdFillBuffer(cb, d->bufs[fb.buf_id], fb.offset, fb.size, fb.data);
                break;
            }
            case HWVK_CMD_UPDATE_BUFFER: {
                hwvk_cmd_update_buf ub{};
                if (!cr.read(ub)) break;
                const uint8_t* data = cr.view(align4(ub.data_size));
                if (data) d->CmdUpdateBuffer(cb, d->bufs[ub.buf_id], ub.offset, ub.data_size, data);
                break;
            }
            case HWVK_CMD_CLEAR_COLOR_IMAGE: {
                hwvk_cmd_clear_color cc{};
                if (!cr.read(cc)) break;
                std::vector<VkImageSubresourceRange> rngs(cc.range_count);
                if (cc.range_count && cr.take(rngs.data(), cc.range_count * sizeof(VkImageSubresourceRange))) {
                    VkClearColorValue cv{};
                    memcpy(&cv, cc.color, sizeof(cc.color));
                    d->CmdClearColorImage(cb, d->imgs[cc.img_id], static_cast<VkImageLayout>(cc.layout),
                                          &cv, cc.range_count, rngs.data());
                }
                break;
            }
            case HWVK_CMD_CLEAR_DEPTH_STENCIL_IMAGE: {
                hwvk_cmd_clear_ds cd{};
                if (!cr.read(cd)) break;
                std::vector<VkImageSubresourceRange> rngs(cd.range_count);
                if (cd.range_count && cr.take(rngs.data(), cd.range_count * sizeof(VkImageSubresourceRange))) {
                    VkClearDepthStencilValue dv{cd.depth, cd.stencil};
                    d->CmdClearDepthStencilImage(cb, d->imgs[cd.img_id], static_cast<VkImageLayout>(cd.layout),
                                                 &dv, cd.range_count, rngs.data());
                }
                break;
            }
            case HWVK_CMD_BEGIN_QUERY: {
                hwvk_cmd_query q{};
                if (cr.read(q)) d->CmdBeginQuery(cb, d->qpools[q.pool_id], q.query, q.flags);
                break;
            }
            case HWVK_CMD_END_QUERY: {
                hwvk_cmd_query q{};
                if (cr.read(q)) d->CmdEndQuery(cb, d->qpools[q.pool_id], q.query);
                break;
            }
            case HWVK_CMD_RESET_QUERY_POOL: {
                hwvk_cmd_query q{};
                if (cr.read(q)) d->CmdResetQueryPool(cb, d->qpools[q.pool_id], q.query, q.count);
                break;
            }
            case HWVK_CMD_WRITE_TIMESTAMP: {
                hwvk_cmd_query q{};
                if (cr.read(q)) d->CmdWriteTimestamp(cb, static_cast<VkPipelineStageFlagBits>(q.flags), d->qpools[q.pool_id], q.query);
                break;
            }
            case HWVK_CMD_COPY_QUERY_POOL_RESULTS: {
                hwvk_cmd_copy_query_results q{};
                if (cr.read(q))
                    d->CmdCopyQueryPoolResults(cb, d->qpools[q.pool_id], q.first_query, q.query_count,
                                               d->bufs[q.dst_buffer_id], q.dst_offset, q.stride,
                                               static_cast<VkQueryResultFlags>(q.flags));
                break;
            }
            default:
                LOGW("unhandled cmd %u", ch.cmd);
                break;
        }
    }

    d->EndCommandBuffer(cb);
    return true;
}

static bool handle_create_swapchain(Chan& c, const hwvk_msg& hdr, const uint8_t* payload, size_t len) {
    Reader r(payload, len);
    uint32_t dev_id = 0, swap_id = 0, w = 0, h = 0, fmt = 0, count = 0, usage = 0, pmode = 0;
    if (!r.read(dev_id) || !r.read(swap_id) || !r.read(w) || !r.read(h) ||
        !r.read(fmt) || !r.read(count) || !r.read(usage) || !r.read(pmode)) return false;
    std::vector<uint32_t> img_ids(count);
    for (uint32_t i = 0; i < count; i++) if (!r.read(img_ids[i])) return false;

    Dev* d = c.find_dev(dev_id);
    if (!d || !d->has_ahb_ext || !d->GetAndroidHardwareBufferPropertiesANDROID) {
        return c.send_result(hdr.op, hdr.seq, VK_ERROR_INITIALIZATION_FAILED);
    }

    auto sc = std::make_unique<Swapchain>();
    sc->width = w;
    sc->height = h;
    sc->format = static_cast<VkFormat>(fmt);
    sc->needs_blit = (sc->format != VK_FORMAT_R8G8B8A8_UNORM && sc->format != VK_FORMAT_R8G8B8A8_SRGB);

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = d->graphics_qf;
    d->CreateCommandPool(d->vk, &cpci, nullptr, &sc->blit_pool);
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = sc->blit_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    d->AllocateCommandBuffers(d->vk, &cbai, &sc->blit_cb);

    static const bool custom_driver = getenv("HWGPU_VK_DRIVER") && *getenv("HWGPU_VK_DRIVER");
    for (uint32_t i = 0; i < count; i++) {
        SwapchainImg si{};
        si.client_img_id = img_ids[i];
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
        d->CreateFence(d->vk, &fci, nullptr, &si.fence);

        AHardwareBuffer_Desc ad{};
        ad.width = w;
        ad.height = h;
        ad.layers = 1;
        ad.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        ad.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                   AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        if (custom_driver) ad.usage |= AHARDWAREBUFFER_USAGE_CPU_READ_RARELY;
        if (AHardwareBuffer_allocate(&ad, &si.ahb) != 0) {
            ad.usage &= ~uint64_t(AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
            if (AHardwareBuffer_allocate(&ad, &si.ahb) != 0) {
                LOGW("AHardwareBuffer_allocate %ux%u failed", w, h);
                d->destroy_swapchain(sc.get());
                return c.send_result(hdr.op, hdr.seq, VK_ERROR_OUT_OF_DEVICE_MEMORY);
            }
        }

        VkAndroidHardwareBufferFormatPropertiesANDROID ahb_fmt{};
        ahb_fmt.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
        VkAndroidHardwareBufferPropertiesANDROID ahb_props{};
        ahb_props.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        ahb_props.pNext = &ahb_fmt;
        VkResult vr = d->GetAndroidHardwareBufferPropertiesANDROID(d->vk, si.ahb, &ahb_props);
        if (vr != VK_SUCCESS) {
            LOGW("GetAndroidHardwareBufferPropertiesANDROID failed: %d", vr);
            d->destroy_swapchain(sc.get());
            return c.send_result(hdr.op, hdr.seq, vr);
        }

        VkExternalMemoryImageCreateInfo emi{};
        emi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.pNext = &emi;
        ici.flags = (sc->format == VK_FORMAT_R8G8B8A8_SRGB) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = sc->needs_blit ? VK_FORMAT_R8G8B8A8_UNORM : sc->format;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = sc->needs_blit
                        ? (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
                        : (usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        vr = d->CreateImage(d->vk, &ici, nullptr, &si.ahb_img);
        if (vr != VK_SUCCESS) {
            LOGW("swapchain AHB vkCreateImage failed: %d", vr);
            d->destroy_swapchain(sc.get());
            return c.send_result(hdr.op, hdr.seq, vr);
        }

        VkImportAndroidHardwareBufferInfoANDROID imp{};
        imp.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
        imp.buffer = si.ahb;
        VkMemoryDedicatedAllocateInfo ded{};
        ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ded.pNext = &imp;
        ded.image = si.ahb_img;
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.pNext = &ded;
        mai.allocationSize = ahb_props.allocationSize;
        int mt = c.find_mem_type(ahb_props.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt < 0) mt = c.find_mem_type(ahb_props.memoryTypeBits, 0);
        mai.memoryTypeIndex = mt >= 0 ? uint32_t(mt) : 0;
        vr = d->AllocateMemory(d->vk, &mai, nullptr, &si.ahb_mem);
        if (vr != VK_SUCCESS || d->BindImageMemory(d->vk, si.ahb_img, si.ahb_mem, 0) != VK_SUCCESS) {
            LOGW("swapchain AHB alloc/bind failed: %d", vr);
            d->destroy_swapchain(sc.get());
            return c.send_result(hdr.op, hdr.seq, vr != VK_SUCCESS ? vr : VK_ERROR_OUT_OF_DEVICE_MEMORY);
        }

        if (!sc->needs_blit) {
            si.render_img = si.ahb_img;
            si.render_mem = si.ahb_mem;
        } else {
            VkImageCreateInfo rci = ici;
            rci.pNext = nullptr;
            rci.flags = 0;
            rci.format = sc->format;
            rci.usage = usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            vr = d->CreateImage(d->vk, &rci, nullptr, &si.render_img);
            if (vr != VK_SUCCESS) {
                d->destroy_swapchain(sc.get());
                return c.send_result(hdr.op, hdr.seq, vr);
            }
            VkMemoryRequirements req{};
            d->GetImageMemoryRequirements(d->vk, si.render_img, &req);
            VkMemoryAllocateInfo rmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, 0};
            int rmt = c.find_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (rmt < 0) rmt = c.find_mem_type(req.memoryTypeBits, 0);
            rmai.memoryTypeIndex = rmt >= 0 ? uint32_t(rmt) : 0;
            vr = d->AllocateMemory(d->vk, &rmai, nullptr, &si.render_mem);
            if (vr != VK_SUCCESS || d->BindImageMemory(d->vk, si.render_img, si.render_mem, 0) != VK_SUCCESS) {
                d->destroy_swapchain(sc.get());
                return c.send_result(hdr.op, hdr.seq, VK_ERROR_OUT_OF_DEVICE_MEMORY);
            }
        }

        d->imgs[si.client_img_id] = si.render_img;
        sc->imgs.push_back(si);
    }

    d->swaps[swap_id] = std::move(sc);
    LOGI("channel %u swapchain %u created: %ux%u fmt=%u imgs=%u blit=%d",
         c.slot, swap_id, w, h, fmt, count, d->swaps[swap_id]->needs_blit);
    return c.send_result(hdr.op, hdr.seq, VK_SUCCESS);
}

static bool handle_queue_present(Chan& c, const uint8_t* payload, size_t len) {
    Reader r(payload, len);
    uint32_t dev_id = 0, q_id = 0, swap_id = 0, idx = 0, cw = 0, ch = 0, fs = 0, vsync = 0, ws_n = 0, pad = 0;
    int32_t x = 0, y = 0;
    uint32_t render_fence_id = 0, render_fence_gen = 0;
    if (!r.read(dev_id) || !r.read(q_id) || !r.read(swap_id) || !r.read(idx) ||
        !r.read(x) || !r.read(y) || !r.read(cw) || !r.read(ch) ||
        !r.read(fs) || !r.read(vsync) || !r.read(render_fence_id) || !r.read(render_fence_gen) ||
        !r.read(ws_n) || !r.read(pad)) return false;

    Dev* d = c.find_dev(dev_id);
    if (!d) return true;
    VkQueue q = d->queues[q_id];
    auto it = d->swaps.find(swap_id);
    if (!q || it == d->swaps.end()) return true;
    Swapchain* sc = it->second.get();
    if (idx >= sc->imgs.size()) return true;

    std::vector<VkSemaphore> wait_sems(ws_n);
    std::vector<VkPipelineStageFlags> wait_stages(ws_n, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    for (uint32_t i = 0; i < ws_n; i++) {
        uint32_t sid = 0; r.read(sid);
        wait_sems[i] = d->sems[sid];
    }

    SwapchainImg& si = sc->imgs[idx];
    uint64_t pt0 = now_ns();
    if (si.in_flight) {
        const uint64_t wait_t0 = now_ns();
        VkResult wr = VK_SUCCESS;
        if (si.render_fence_id) {
            auto done = c.completed_fence_gens.find(si.render_fence_id);
            if (done == c.completed_fence_gens.end() || done->second != si.render_fence_gen) {
                auto fit = d->fences.find(si.render_fence_id);
                c.poll_active_fences();
                done = c.completed_fence_gens.find(si.render_fence_id);
                if (done == c.completed_fence_gens.end() || done->second != si.render_fence_gen) {
                    if (fit == d->fences.end()) return true;
                    wr = d->WaitForFences(d->vk, 1, &fit->second, VK_TRUE, 2000000000ull);
                    if (wr == VK_SUCCESS) c.completed_fence_gens[si.render_fence_id] = si.render_fence_gen;
                }
            }
        } else {
            wr = d->WaitForFences(d->vk, 1, &si.fence, VK_TRUE, 2000000000ull);
        }
        c.stat_present_wait_ns += now_ns() - wait_t0;
        if (wr != VK_SUCCESS) return true;
        c.deliver_image_present(dev_id, swap_id, idx);
        if (!si.render_fence_id) d->ResetFences(d->vk, 1, &si.fence);
        si.in_flight = false;
        si.render_fence_id = 0;
        si.render_fence_gen = 0;
    }

    const uint64_t now = now_ns();
    const bool coalesce_skip = (!vsync && !hwgpu_host_vsync() && sc->last_show_ns && (now - sc->last_show_ns < 4000000ull));

    if (coalesce_skip && !ws_n) {
        c.presented = true;
        c.stat_presents++;
        hwgpu_host_note_game_present(20);
        c.poll_active_fences();
        c.stat_present_ns += now_ns() - pt0;
        return true;
    }

    const bool coalesced_render_fence = !sc->needs_blit && render_fence_id && render_fence_gen && !ws_n;
    if (sc->needs_blit && !coalesce_skip) {
        VkCommandBuffer cb = sc->blit_cb;
        d->ResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        d->BeginCommandBuffer(cb, &bi);

        VkImageMemoryBarrier bars[2]{};
        bars[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bars[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        bars[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bars[0].oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        bars[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bars[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bars[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bars[0].image = si.render_img;
        bars[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        bars[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bars[1].srcAccessMask = 0;
        bars[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bars[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bars[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        bars[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bars[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bars[1].image = si.ahb_img;
        bars[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, nullptr, 0, nullptr, 2, bars);

        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(sc->width), int32_t(sc->height), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {int32_t(sc->width), int32_t(sc->height), 1};
        d->CmdBlitImage(cb, si.render_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        si.ahb_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);

        bars[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bars[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        bars[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bars[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        bars[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bars[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        bars[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        bars[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                              0, 0, nullptr, 0, nullptr, 2, bars);
        d->EndCommandBuffer(cb);

        VkSubmitInfo sub{};
        sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        sub.waitSemaphoreCount = ws_n;
        sub.pWaitSemaphores = wait_sems.data();
        sub.pWaitDstStageMask = wait_stages.data();
        sub.commandBufferCount = 1;
        sub.pCommandBuffers = &cb;
        const uint64_t submit_t0 = now_ns();
        d->QueueSubmit(q, 1, &sub, si.fence);
        c.stat_present_submit_ns += now_ns() - submit_t0;
        si.in_flight = true;
    } else if (!coalesced_render_fence && (ws_n || !coalesce_skip)) {
        VkSubmitInfo sub{};
        sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        sub.waitSemaphoreCount = ws_n;
        sub.pWaitSemaphores = wait_sems.data();
        sub.pWaitDstStageMask = wait_stages.data();
        const uint64_t submit_t0 = now_ns();
        d->QueueSubmit(q, 1, &sub, si.fence);
        c.stat_present_submit_ns += now_ns() - submit_t0;
        si.in_flight = true;
    }

    c.presented = true;
    c.stat_presents++;
    hwgpu_host_note_game_present(20);
    if (!coalesce_skip) {
        AHardwareBuffer_acquire(si.ahb);
        c.pending_presents.push_back(PendingPresent{dev_id, swap_id, idx, si.ahb,
            sc->width, sc->height, x, y, cw, ch, c.slot, c.gen,
            coalesced_render_fence ? render_fence_id : 0u,
            coalesced_render_fence ? render_fence_gen : 0u, fs != 0, vsync != 0});
        if (coalesced_render_fence) {
            si.in_flight = true;
            si.render_fence_id = render_fence_id;
            si.render_fence_gen = render_fence_gen;
        }
    }
    c.poll_active_fences();
    c.poll_pending_presents();
    c.stat_present_ns += now_ns() - pt0;
    return true;
}

static bool dispatch(Chan& c, const hwvk_msg& hdr, const uint8_t* payload, size_t len);

static bool handle_batch(Chan& c, const uint8_t* payload, size_t len) {
    Reader r(payload, len);
    while (r.left >= sizeof(hwvk_msg)) {
        hwvk_msg sub{};
        if (!r.read(sub) || sub.magic != HWVK_MAGIC || sub.size < sizeof(hwvk_msg) ||
            sub.size - sizeof(hwvk_msg) > r.left) {
            LOGW("malformed batch record op=%u size=%u left=%zu", sub.op, sub.size, r.left);
            return false;
        }
        const uint8_t* sp = r.view(sub.size - sizeof(hwvk_msg));
        if (!sp) return false;
        if (!dispatch(c, sub, sp, sub.size - sizeof(hwvk_msg))) return false;
    }
    return true;
}

static bool handle_create_render_pass(Chan& c, const uint8_t* payload, size_t len) {
    Reader r(payload, len);
    uint32_t dev_id = 0, rp_id = 0, flags = 0, att_n = 0, sub_n = 0, dep_n = 0;
    if (!r.read(dev_id) || !r.read(rp_id) || !r.read(flags) ||
        !r.read(att_n) || !r.read(sub_n) || !r.read(dep_n)) return false;
    Dev* d = c.find_dev(dev_id);
    if (!d) return true;

    std::vector<VkAttachmentDescription> atts(att_n);
    for (uint32_t i = 0; i < att_n; i++) {
        hwvk_rp_attachment a{};
        if (!r.read(a)) return false;
        atts[i] = {a.flags, static_cast<VkFormat>(a.format), static_cast<VkSampleCountFlagBits>(a.samples),
                   static_cast<VkAttachmentLoadOp>(a.load_op), static_cast<VkAttachmentStoreOp>(a.store_op),
                   static_cast<VkAttachmentLoadOp>(a.stencil_load_op), static_cast<VkAttachmentStoreOp>(a.stencil_store_op),
                   static_cast<VkImageLayout>(a.initial_layout), static_cast<VkImageLayout>(a.final_layout)};
    }

    struct SubHold {
        std::vector<VkAttachmentReference> in, col, res;
        VkAttachmentReference ds{};
        bool has_ds = false;
        std::vector<uint32_t> pres;
    };
    std::vector<SubHold> holds(sub_n);
    std::vector<VkSubpassDescription> subs(sub_n);
    for (uint32_t i = 0; i < sub_n; i++) {
        hwvk_rp_subpass s{};
        if (!r.read(s)) return false;
        auto& h = holds[i];
        h.in.resize(s.input_count);
        for (uint32_t j = 0; j < s.input_count; j++) { hwvk_rp_attach_ref x{}; r.read(x); h.in[j] = {x.attachment, static_cast<VkImageLayout>(x.layout)}; }
        h.col.resize(s.color_count);
        for (uint32_t j = 0; j < s.color_count; j++) { hwvk_rp_attach_ref x{}; r.read(x); h.col[j] = {x.attachment, static_cast<VkImageLayout>(x.layout)}; }
        if (s.has_resolve) {
            h.res.resize(s.color_count);
            for (uint32_t j = 0; j < s.color_count; j++) { hwvk_rp_attach_ref x{}; r.read(x); h.res[j] = {x.attachment, static_cast<VkImageLayout>(x.layout)}; }
        }
        if (s.has_depth_stencil) {
            hwvk_rp_attach_ref x{}; r.read(x);
            h.ds = {x.attachment, static_cast<VkImageLayout>(x.layout)};
            h.has_ds = true;
        }
        h.pres.resize(s.preserve_count);
        if (s.preserve_count) r.take(h.pres.data(), s.preserve_count * sizeof(uint32_t));
        if (!r.ok) return false;

        subs[i] = {};
        subs[i].flags = s.flags;
        subs[i].pipelineBindPoint = static_cast<VkPipelineBindPoint>(s.pipeline_bind_point);
        subs[i].inputAttachmentCount = s.input_count;
        subs[i].pInputAttachments = h.in.data();
        subs[i].colorAttachmentCount = s.color_count;
        subs[i].pColorAttachments = h.col.data();
        subs[i].pResolveAttachments = s.has_resolve ? h.res.data() : nullptr;
        subs[i].pDepthStencilAttachment = h.has_ds ? &h.ds : nullptr;
        subs[i].preserveAttachmentCount = s.preserve_count;
        subs[i].pPreserveAttachments = h.pres.data();
    }

    std::vector<VkSubpassDependency> deps(dep_n);
    for (uint32_t i = 0; i < dep_n; i++) {
        hwvk_rp_dep dp{};
        if (!r.read(dp)) return false;
        deps[i] = {dp.src_subpass, dp.dst_subpass, dp.src_stage_mask, dp.dst_stage_mask,
                   dp.src_access_mask, dp.dst_access_mask, dp.dependency_flags};
    }

    VkRenderPassCreateInfo rpci{};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.flags = flags;
    rpci.attachmentCount = att_n;
    rpci.pAttachments = atts.data();
    rpci.subpassCount = sub_n;
    rpci.pSubpasses = subs.data();
    rpci.dependencyCount = dep_n;
    rpci.pDependencies = deps.data();

    VkRenderPass rp = VK_NULL_HANDLE;
    VkResult vr = d->CreateRenderPass(d->vk, &rpci, nullptr, &rp);
    if (vr != VK_SUCCESS) LOGW("vkCreateRenderPass failed: %d", vr);
    d->rps[rp_id] = rp;
    return true;
}

struct StageHold {
    std::string name;
    std::vector<VkSpecializationMapEntry> entries;
    std::vector<uint8_t> data;
    VkSpecializationInfo spec{};
};

static bool read_stage(Reader& r, Dev* d, StageHold& h, VkPipelineShaderStageCreateInfo& out) {
    hwvk_shader_stage s{};
    if (!r.read(s)) return false;
    const uint8_t* np = r.view(align4(s.name_len));
    if (!np) return false;
    h.name.assign(reinterpret_cast<const char*>(np), s.name_len);
    if (!h.name.empty() && h.name.back() == '\0') h.name.pop_back();
    h.entries.resize(s.spec_entry_count);
    for (uint32_t i = 0; i < s.spec_entry_count; i++) {
        hwvk_spec_entry e{};
        if (!r.read(e)) return false;
        h.entries[i] = {e.constant_id, e.offset, e.size};
    }
    if (s.spec_data_size) {
        const uint8_t* dp = r.view(align4(s.spec_data_size));
        if (!dp) return false;
        h.data.assign(dp, dp + s.spec_data_size);
        h.spec = {s.spec_entry_count, h.entries.data(), h.data.size(), h.data.data()};
    }
    out = {};
    out.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    out.flags = s.flags;
    out.stage = static_cast<VkShaderStageFlagBits>(s.stage);
    out.module = d->shaders[s.mod_id];
    out.pName = h.name.c_str();
    out.pSpecializationInfo = s.spec_entry_count ? &h.spec : nullptr;
    return true;
}

static bool handle_create_graphics_pipeline(Chan& c, const uint8_t* payload, size_t len) {
    if (len < sizeof(hwvk_create_graphics_pipeline) - sizeof(hwvk_msg)) return false;
    hwvk_create_graphics_pipeline gp{};
    memcpy(reinterpret_cast<uint8_t*>(&gp) + sizeof(hwvk_msg), payload, sizeof(gp) - sizeof(hwvk_msg));
    Reader r(payload + (sizeof(gp) - sizeof(hwvk_msg)), len - (sizeof(gp) - sizeof(hwvk_msg)));
    Dev* d = c.find_dev(gp.device_id);
    if (!d) return true;

    std::vector<StageHold> sholds(gp.stage_count);
    std::vector<VkPipelineShaderStageCreateInfo> stages(gp.stage_count);
    for (uint32_t i = 0; i < gp.stage_count; i++)
        if (!read_stage(r, d, sholds[i], stages[i])) return false;

    std::vector<VkVertexInputBindingDescription> vbs(gp.vi_binding_count);
    for (uint32_t i = 0; i < gp.vi_binding_count; i++) {
        hwvk_vertex_binding b{}; if (!r.read(b)) return false;
        vbs[i] = {b.binding, b.stride, static_cast<VkVertexInputRate>(b.input_rate)};
    }
    std::vector<VkVertexInputAttributeDescription> vas(gp.vi_attr_count);
    for (uint32_t i = 0; i < gp.vi_attr_count; i++) {
        hwvk_vertex_attr a{}; if (!r.read(a)) return false;
        vas[i] = {a.location, a.binding, static_cast<VkFormat>(a.format), a.offset};
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0,
                                            gp.vi_binding_count, vbs.data(), gp.vi_attr_count, vas.data()};

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                              static_cast<VkPrimitiveTopology>(gp.ia_topology), gp.ia_prim_restart};

    VkPipelineTessellationStateCreateInfo tess{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, nullptr, 0,
                                               gp.tess_patch_ctrl_points};

    uint32_t vp_n = gp.vp_count & 0x7FFFFFFFu;
    bool vp_data = (gp.vp_count & 0x80000000u) != 0;
    uint32_t sc_n = gp.sc_count & 0x7FFFFFFFu;
    bool sc_data = (gp.sc_count & 0x80000000u) != 0;
    std::vector<VkViewport> vps;
    if (vp_data) {
        vps.resize(vp_n);
        for (uint32_t i = 0; i < vp_n; i++) {
            hwvk_viewport v{}; if (!r.read(v)) return false;
            vps[i] = {v.x, v.y, v.width, v.height, v.min_depth, v.max_depth};
        }
    }
    std::vector<VkRect2D> scs;
    if (sc_data) {
        scs.resize(sc_n);
        for (uint32_t i = 0; i < sc_n; i++) {
            hwvk_rect2d rc{}; if (!r.read(rc)) return false;
            scs[i] = {{rc.x, rc.y}, {rc.width, rc.height}};
        }
    }
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0,
                                         vp_n, vp_data ? vps.data() : nullptr,
                                         sc_n, sc_data ? scs.data() : nullptr};

    VkPipelineRasterizationStateCreateInfo rast{};
    rast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rast.depthClampEnable = gp.rast_depth_clamp;
    rast.rasterizerDiscardEnable = gp.rast_discard;
    rast.polygonMode = static_cast<VkPolygonMode>(gp.rast_poly_mode);
    rast.cullMode = gp.rast_cull_mode;
    rast.frontFace = static_cast<VkFrontFace>(gp.rast_front_face);
    rast.depthBiasEnable = gp.rast_depth_bias_enable;
    rast.depthBiasConstantFactor = gp.rast_depth_bias_const;
    rast.depthBiasClamp = gp.rast_depth_bias_clamp;
    rast.depthBiasSlopeFactor = gp.rast_depth_bias_slope;
    rast.lineWidth = gp.rast_line_width;

    VkSampleMask masks[2] = {gp.ms_mask0, gp.ms_mask1};
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(gp.ms_samples ? gp.ms_samples : 1);
    ms.sampleShadingEnable = gp.ms_sample_shading;
    ms.minSampleShading = gp.ms_min_sample_shading;
    ms.pSampleMask = (gp.ms_mask0 || gp.ms_mask1) ? masks : nullptr;
    ms.alphaToCoverageEnable = gp.ms_alpha_to_cov;
    ms.alphaToOneEnable = gp.ms_alpha_to_one;

    auto to_stencil = [](const hwvk_stencil_op_state& s) -> VkStencilOpState {
        return {static_cast<VkStencilOp>(s.fail_op), static_cast<VkStencilOp>(s.pass_op),
                static_cast<VkStencilOp>(s.depth_fail_op), static_cast<VkCompareOp>(s.compare_op),
                s.compare_mask, s.write_mask, s.reference};
    };
    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = gp.ds_depth_test;
    ds.depthWriteEnable = gp.ds_depth_write;
    ds.depthCompareOp = static_cast<VkCompareOp>(gp.ds_depth_compare);
    ds.depthBoundsTestEnable = gp.ds_depth_bounds_test;
    ds.stencilTestEnable = gp.ds_stencil_test;
    ds.front = to_stencil(gp.ds_front);
    ds.back = to_stencil(gp.ds_back);
    ds.minDepthBounds = gp.ds_min_depth_bounds;
    ds.maxDepthBounds = gp.ds_max_depth_bounds;

    std::vector<VkPipelineColorBlendAttachmentState> cbas(gp.cb_attach_count);
    for (uint32_t i = 0; i < gp.cb_attach_count; i++) {
        hwvk_blend_attach a{}; if (!r.read(a)) return false;
        cbas[i] = {a.blend_enable, static_cast<VkBlendFactor>(a.src_color), static_cast<VkBlendFactor>(a.dst_color),
                   static_cast<VkBlendOp>(a.color_op), static_cast<VkBlendFactor>(a.src_alpha),
                   static_cast<VkBlendFactor>(a.dst_alpha), static_cast<VkBlendOp>(a.alpha_op), a.color_write_mask};
    }
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.logicOpEnable = gp.cb_logic_op_enable;
    cb.logicOp = static_cast<VkLogicOp>(gp.cb_logic_op);
    cb.attachmentCount = gp.cb_attach_count;
    cb.pAttachments = cbas.data();
    memcpy(cb.blendConstants, gp.cb_blend_constants, sizeof(cb.blendConstants));

    std::vector<VkDynamicState> dyns(gp.dyn_state_count);
    for (uint32_t i = 0; i < gp.dyn_state_count; i++) {
        uint32_t v = 0; if (!r.read(v)) return false;
        dyns[i] = static_cast<VkDynamicState>(v);
    }
    hwvk_dyn_rendering_info dri{};
    std::vector<VkFormat> dyn_color_formats;
    VkPipelineRenderingCreateInfo dyn_rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr};
    if (gp.has_dyn_rendering) {
        if (!r.read(dri)) return false;
        dyn_color_formats.resize(dri.color_count);
        for (uint32_t i = 0; i < dri.color_count; i++) {
            uint32_t fmt = 0;
            if (!r.read(fmt)) return false;
            dyn_color_formats[i] = static_cast<VkFormat>(fmt);
        }
        dyn_rendering.viewMask = dri.view_mask;
        dyn_rendering.colorAttachmentCount = dri.color_count;
        dyn_rendering.pColorAttachmentFormats = dyn_color_formats.empty() ? nullptr : dyn_color_formats.data();
        dyn_rendering.depthAttachmentFormat = static_cast<VkFormat>(dri.depth_fmt);
        dyn_rendering.stencilAttachmentFormat = static_cast<VkFormat>(dri.stencil_fmt);
    }
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0,
                                         gp.dyn_state_count, dyns.data()};

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.pNext = gp.has_dyn_rendering ? &dyn_rendering : nullptr;
    pci.flags = gp.flags;
    pci.stageCount = gp.stage_count;
    pci.pStages = stages.data();
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pTessellationState = gp.has_tess ? &tess : nullptr;
    pci.pViewportState = gp.has_viewport ? &vp : nullptr;
    pci.pRasterizationState = &rast;
    pci.pMultisampleState = gp.has_ms ? &ms : nullptr;
    pci.pDepthStencilState = gp.has_ds ? &ds : nullptr;
    pci.pColorBlendState = gp.has_cb ? &cb : nullptr;
    pci.pDynamicState = gp.dyn_state_count ? &dyn : nullptr;
    pci.layout = d->pipe_layouts[gp.layout_id];
    pci.renderPass = d->rps[gp.render_pass_id];
    pci.subpass = gp.subpass;

    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult vr = d->CreateGraphicsPipelines(d->vk, gp.cache_id ? d->pipe_caches[gp.cache_id] : VK_NULL_HANDLE,
                                             1, &pci, nullptr, &pipe);
    if (vr != VK_SUCCESS) LOGW("vkCreateGraphicsPipelines failed: %d", vr);
    d->pipes[gp.pipe_id] = pipe;
    return true;
}

static bool handle_create_compute_pipeline(Chan& c, const uint8_t* payload, size_t len) {
    Reader r(payload, len);
    uint32_t dev_id = 0, pipe_id = 0, cache_id = 0, flags = 0, layout_id = 0, pad = 0;
    if (!r.read(dev_id) || !r.read(pipe_id) || !r.read(cache_id) ||
        !r.read(flags) || !r.read(layout_id) || !r.read(pad)) return false;
    Dev* d = c.find_dev(dev_id);
    if (!d) return true;
    StageHold sh;
    VkPipelineShaderStageCreateInfo st{};
    if (!read_stage(r, d, sh, st)) return false;
    VkComputePipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pci.flags = flags;
    pci.stage = st;
    pci.layout = d->pipe_layouts[layout_id];
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult vr = d->CreateComputePipelines(d->vk, cache_id ? d->pipe_caches[cache_id] : VK_NULL_HANDLE,
                                            1, &pci, nullptr, &pipe);
    if (vr != VK_SUCCESS) LOGW("vkCreateComputePipelines failed: %d", vr);
    d->pipes[pipe_id] = pipe;
    return true;
}

static bool dispatch(Chan& c, const hwvk_msg& hdr, const uint8_t* payload, size_t len) {
    switch (hdr.op) {
        case HWVK_OP_HELLO:
            return handle_hello(c, hdr, payload, len);
        case HWVK_OP_BATCH:
            return handle_batch(c, payload, len);
        case HWVK_OP_PING:
            return c.send_result(hdr.op, hdr.seq, VK_SUCCESS);

        case HWVK_OP_CREATE_DEVICE:
            return handle_create_device(c, hdr, payload, len);
        case HWVK_OP_DESTROY_DEVICE: {
            Reader r(payload, len);
            uint32_t dev_id = 0, id = 0;
            if (r.read(dev_id) && r.read(id)) c.devs.erase(dev_id);
            return true;
        }
        case HWVK_OP_DEVICE_WAIT_IDLE: {
            Reader r(payload, len);
            uint32_t dev_id = 0, id = 0;
            if (!r.read(dev_id) || !r.read(id)) return false;
            Dev* d = c.find_dev(dev_id);
            VkResult vr = d ? d->DeviceWaitIdle(d->vk) : VK_SUCCESS;
            return c.send_result(hdr.op, hdr.seq, vr);
        }
        case HWVK_OP_QUEUE_WAIT_IDLE: {
            Reader r(payload, len);
            uint32_t dev_id = 0, q_id = 0;
            if (!r.read(dev_id) || !r.read(q_id)) return false;
            Dev* d = c.find_dev(dev_id);
            VkQueue q = d ? d->queues[q_id] : VK_NULL_HANDLE;
            VkResult vr = (d && q) ? d->QueueWaitIdle(q) : VK_SUCCESS;
            return c.send_result(hdr.op, hdr.seq, vr);
        }

        case HWVK_OP_ALLOC_MEMORY: {
            Reader r(payload, len);
            uint32_t dev_id = 0, mem_id = 0, mt = 0, ded_img = 0, ded_buf = 0, pad = 0;
            uint64_t size = 0;
            if (!r.read(dev_id) || !r.read(mem_id) || !r.read(size) ||
                !r.read(mt) || !r.read(ded_img) || !r.read(ded_buf) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            if (!d) return true;
            /* Upgrade uncached HOST_VISIBLE allocations to HOST_CACHED on the phone:
             * libhwvk always calls Flush/InvalidateMappedMemoryRanges explicitly, and HOST_CACHED
             * reads at ~8 GB/s vs ~300 MB/s for uncached Mali memory. */
            uint32_t host_mt = mt;
            if (mt < c.mem_props.memoryTypeCount) {
                VkMemoryPropertyFlags pf = c.mem_props.memoryTypes[mt].propertyFlags;
                if ((pf & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !(pf & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
                    uint32_t heap = c.mem_props.memoryTypes[mt].heapIndex;
                    for (uint32_t i = 0; i < c.mem_props.memoryTypeCount; i++) {
                        VkMemoryPropertyFlags f2 = c.mem_props.memoryTypes[i].propertyFlags;
                        if (c.mem_props.memoryTypes[i].heapIndex == heap &&
                            (f2 & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
                                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
                            host_mt = i;
                            break;
                        }
                    }
                }
            }
            VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr,
                                              ded_img ? d->imgs[ded_img] : VK_NULL_HANDLE,
                                              ded_buf ? d->bufs[ded_buf] : VK_NULL_HANDLE};
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     (ded_img || ded_buf) ? &ded : nullptr, size, host_mt};
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkResult vr = d->AllocateMemory(d->vk, &mai, nullptr, &mem);
            if (vr != VK_SUCCESS) LOGW("vkAllocateMemory(%llu, mt=%u) failed: %d", (unsigned long long)size, mt, vr);
            d->mems[mem_id] = mem;
            d->mem_sizes[mem_id] = size;
            if (!(hdr.flags & HWVK_NO_REPLY)) return c.send_result(hdr.op, hdr.seq, vr);
            return true;
        }
        case HWVK_OP_FREE_MEMORY: {
            Reader r(payload, len);
            uint32_t dev_id = 0, mem_id = 0;
            if (!r.read(dev_id) || !r.read(mem_id)) return false;
            if (Dev* d = c.find_dev(dev_id)) {
                auto mit = d->mem_mapped.find(mem_id);
                if (mit != d->mem_mapped.end()) {
                    if (d->mems.count(mem_id)) d->UnmapMemory(d->vk, d->mems[mem_id]);
                    d->mem_mapped.erase(mit);
                }
                d->mem_sizes.erase(mem_id);
                auto it = d->mems.find(mem_id);
                if (it != d->mems.end()) { d->FreeMemory(d->vk, it->second, nullptr); d->mems.erase(it); }
                auto sit = d->mem_shared_heap.find(mem_id);
                if (sit != d->mem_shared_heap.end()) {
                    if (sit->second) hwgpu_host_heap_free(sit->second);
                    d->mem_shared_heap.erase(sit);
                }
            }
            return true;
        }
        case HWVK_OP_ALLOC_SHARED_MEM: {
            Reader r(payload, len);
            uint32_t dev_id = 0, mem_id = 0, mt = 0, ded_img = 0, ded_buf = 0, pad = 0;
            uint64_t size = 0;
            if (!r.read(dev_id) || !r.read(mem_id) || !r.read(size) ||
                !r.read(mt) || !r.read(ded_img) || !r.read(ded_buf) || !r.read(pad)) return false;
            hwvk_stage_reply rep{};
            rep.hdr = {sizeof(rep), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            rep.result = VK_ERROR_OUT_OF_HOST_MEMORY;
            Dev* d = c.find_dev(dev_id);
            if (d && d->has_ext_mem_host && d->GetMemoryHostPointerPropertiesEXT) {
                uint64_t aligned = (size + 4095ull) & ~4095ull;
                uint64_t heap_off = 0;
                void* host_ptr = hwgpu_host_heap_grant(c.slot, aligned, &heap_off);
                if (host_ptr) {
                    VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, nullptr, 0};
                    VkResult vr = d->GetMemoryHostPointerPropertiesEXT(
                        d->vk, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host_ptr, &hp);
                    int imp_mt = (vr == VK_SUCCESS) ? c.find_mem_type(hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT) : -1;
                    if (imp_mt < 0 && vr == VK_SUCCESS) imp_mt = c.find_mem_type(hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
                    if (imp_mt < 0 && vr == VK_SUCCESS) imp_mt = c.find_mem_type(hp.memoryTypeBits, 0);
                    if (imp_mt >= 0) {
                        VkImportMemoryHostPointerInfoEXT imp{
                            VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, nullptr,
                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host_ptr};
                        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, aligned, uint32_t(imp_mt)};
                        VkDeviceMemory mem = VK_NULL_HANDLE;
                        vr = d->AllocateMemory(d->vk, &mai, nullptr, &mem);
                        if (vr == VK_SUCCESS && mem) {
                            d->mems[mem_id] = mem;
                            d->mem_sizes[mem_id] = aligned;
                            d->mem_shared_heap[mem_id] = static_cast<uint8_t*>(host_ptr);
                            rep.result = VK_SUCCESS;
                            rep.heap_offset = heap_off;
                            rep.size = aligned;
                        } else {
                            hwgpu_host_heap_free(host_ptr);
                        }
                    } else {
                        hwgpu_host_heap_free(host_ptr);
                    }
                }
            }
            return c.send(&rep, sizeof(rep));
        }
        case HWVK_OP_SYNC_SHARED_MEM: {
            Reader r(payload, len);
            uint32_t dev_id = 0, mem_id = 0, to_host = 0, pad = 0;
            uint64_t off = 0, sz = 0;
            if (!r.read(dev_id) || !r.read(mem_id) || !r.read(off) || !r.read(sz) || !r.read(to_host) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            if (d && sz) {
                auto sit = d->mem_shared_heap.find(mem_id);
                if (sit != d->mem_shared_heap.end() && sit->second) {
                    uint64_t t0 = now_ns();
                    uint64_t msz = d->mem_sizes[mem_id];
                    if (off < msz) {
                        if (off + sz > msz) sz = msz - off;
                        flush_cache_parallel(sit->second + off, sz);
                        c.stat_mem_rd++;
                        c.stat_mem_rd_bytes += sz;
                        c.stat_mem_rd_ns += now_ns() - t0;
                    }
                }
            }
            if (!(hdr.flags & HWVK_NO_REPLY)) return c.send_result(hdr.op, hdr.seq, VK_SUCCESS);
            return true;
        }
        case HWVK_OP_MEM_WRITE: {
            Reader r(payload, len);
            uint32_t dev_id = 0, mem_id = 0;
            uint64_t off = 0, sz = 0;
            if (!r.read(dev_id) || !r.read(mem_id) || !r.read(off) || !r.read(sz)) return false;
            const uint8_t* src = r.view(align4(sz));
            if (!src) return false;
            Dev* d = c.find_dev(dev_id);
            if (d && sz) {
                uint8_t* base = d->map_persistent(mem_id);
                if (base) {
                    memcpy(base + off, src, sz);
                    uint64_t a_off = off & ~63ull;
                    uint64_t a_end = (off + sz + 63ull) & ~63ull;
                    uint64_t msz = d->mem_sizes[mem_id];
                    VkDeviceSize rsz = (a_end >= msz) ? VK_WHOLE_SIZE : (a_end - a_off);
                    VkMappedMemoryRange rng{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, d->mems[mem_id], a_off, rsz};
                    d->FlushMappedMemoryRanges(d->vk, 1, &rng);
                    c.stat_mem_wr++;
                    c.stat_mem_wr_bytes += sz;
                }
            }
            return true;
        }
        case HWVK_OP_MEM_READ: {
            Reader r(payload, len);
            uint32_t dev_id = 0, mem_id = 0;
            uint64_t off = 0, sz = 0;
            if (!r.read(dev_id) || !r.read(mem_id) || !r.read(off) || !r.read(sz)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<uint8_t> out(sizeof(hwvk_reply) + align4(sz), 0);
            auto* rep = reinterpret_cast<hwvk_reply*>(out.data());
            rep->hdr = {uint32_t(out.size()), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            rep->result = VK_ERROR_MEMORY_MAP_FAILED;
            if (d && sz) {
                uint8_t* base = d->map_persistent(mem_id);
                if (base) {
                    uint64_t a_off = off & ~63ull;
                    uint64_t a_end = (off + sz + 63ull) & ~63ull;
                    uint64_t msz = d->mem_sizes[mem_id];
                    VkDeviceSize rsz = (a_end >= msz) ? VK_WHOLE_SIZE : (a_end - a_off);
                    VkMappedMemoryRange rng{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, d->mems[mem_id], a_off, rsz};
                    d->InvalidateMappedMemoryRanges(d->vk, 1, &rng);
                    memcpy(out.data() + sizeof(hwvk_reply), base + off, sz);
                    rep->result = VK_SUCCESS;
                    c.stat_mem_rd++;
                    c.stat_mem_rd_bytes += sz;
                }
            }
            return c.send(out.data(), out.size());
        }
        case HWVK_OP_GET_STAGE: {
            hwvk_stage_reply rep{};
            rep.hdr = {sizeof(rep), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            if (!c.stage_ptr) {
                const uint64_t want = 16u << 20;
                uint64_t off = 0;
                void* p = hwgpu_host_heap_grant(c.slot, want, &off);
                if (p) {
                    c.stage_ptr = static_cast<uint8_t*>(p);
                    c.stage_off = off;
                    c.stage_size = want;
                }
            }
            if (c.stage_ptr) {
                rep.result = VK_SUCCESS;
                rep.heap_offset = c.stage_off;
                rep.size = c.stage_size;
            } else {
                rep.result = VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            return c.send(&rep, sizeof(rep));
        }
        case HWVK_OP_MEM_READ_STAGE: {
            Reader r(payload, len);
            uint32_t dev_id = 0, mem_id = 0;
            uint64_t off = 0, sz = 0;
            if (!r.read(dev_id) || !r.read(mem_id) || !r.read(off) || !r.read(sz)) return false;
            Dev* d = c.find_dev(dev_id);
            VkResult vr = VK_ERROR_MEMORY_MAP_FAILED;
            if (d && c.stage_ptr && sz && sz <= c.stage_size) {
                uint64_t t0 = now_ns();
                uint8_t* base = d->map_persistent(mem_id);
                if (base) {
                    uint64_t a_off = off & ~63ull;
                    uint64_t a_end = (off + sz + 63ull) & ~63ull;
                    uint64_t msz = d->mem_sizes[mem_id];
                    VkDeviceSize rsz = (a_end >= msz) ? VK_WHOLE_SIZE : (a_end - a_off);
                    VkMappedMemoryRange rng{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, d->mems[mem_id], a_off, rsz};
                    d->InvalidateMappedMemoryRanges(d->vk, 1, &rng);
                    memcpy(c.stage_ptr, base + off, sz);
                    flush_cache_parallel(c.stage_ptr, sz);
                    vr = VK_SUCCESS;
                    c.stat_mem_rd++;
                    c.stat_mem_rd_bytes += sz;
                    c.stat_mem_rd_ns += now_ns() - t0;
                }
            }
            return c.send_result(hdr.op, hdr.seq, vr);
        }

        case HWVK_OP_CREATE_BUFFER: {
            Reader r(payload, len);
            uint32_t dev_id = 0, buf_id = 0, flags = 0, usage = 0, sm = 0, qfc = 0;
            uint64_t size = 0;
            if (!r.read(dev_id) || !r.read(buf_id) || !r.read(flags) || !r.read(usage) ||
                !r.read(size) || !r.read(sm) || !r.read(qfc)) return false;
            std::vector<uint32_t> qfs(qfc);
            if (qfc && !r.take(qfs.data(), qfc * sizeof(uint32_t))) return false;
            if (Dev* d = c.find_dev(dev_id)) {
                VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, flags, size, usage,
                                       static_cast<VkSharingMode>(sm), qfc, qfs.data()};
                VkBuffer buf = VK_NULL_HANDLE;
                VkResult vr = d->CreateBuffer(d->vk, &bci, nullptr, &buf);
                if (vr != VK_SUCCESS) LOGW("vkCreateBuffer failed: %d", vr);
                d->bufs[buf_id] = buf;
            }
            return true;
        }
        case HWVK_OP_DESTROY_BUFFER: {
            Reader r(payload, len);
            uint32_t dev_id = 0, id = 0;
            if (r.read(dev_id) && r.read(id)) {
                if (Dev* d = c.find_dev(dev_id)) {
                    auto it = d->bufs.find(id);
                    if (it != d->bufs.end()) { d->DestroyBuffer(d->vk, it->second, nullptr); d->bufs.erase(it); }
                }
            }
            return true;
        }
        case HWVK_OP_BIND_BUFFER_MEMORY: {
            Reader r(payload, len);
            uint32_t dev_id = 0, obj_id = 0, mem_id = 0, pad = 0;
            uint64_t off = 0;
            if (r.read(dev_id) && r.read(obj_id) && r.read(mem_id) && r.read(pad) && r.read(off)) {
                if (Dev* d = c.find_dev(dev_id))
                    d->BindBufferMemory(d->vk, d->bufs[obj_id], d->mems[mem_id], off);
            }
            return true;
        }
        case HWVK_OP_GET_BUFFER_MEM_REQ: {
            Reader r(payload, len);
            uint32_t dev_id = 0, id = 0;
            if (!r.read(dev_id) || !r.read(id)) return false;
            hwvk_mem_req_reply rep{};
            rep.hdr = {sizeof(rep), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            if (Dev* d = c.find_dev(dev_id)) {
                VkMemoryRequirements mr{};
                d->GetBufferMemoryRequirements(d->vk, d->bufs[id], &mr);
                rep.size = mr.size; rep.alignment = mr.alignment; rep.memory_type_bits = mr.memoryTypeBits;
            }
            return c.send(&rep, sizeof(rep));
        }

        case HWVK_OP_CREATE_IMAGE: {
            Reader r(payload, len);
            uint32_t dev_id, img_id, flags, itype, fmt, w, h, dep, mips, layers, samples, tiling, usage, sm, layout, qfc;
            if (!r.read(dev_id) || !r.read(img_id) || !r.read(flags) || !r.read(itype) || !r.read(fmt) ||
                !r.read(w) || !r.read(h) || !r.read(dep) || !r.read(mips) || !r.read(layers) ||
                !r.read(samples) || !r.read(tiling) || !r.read(usage) || !r.read(sm) || !r.read(layout) || !r.read(qfc))
                return false;
            std::vector<uint32_t> qfs(qfc);
            if (qfc && !r.take(qfs.data(), qfc * sizeof(uint32_t))) return false;
            if (Dev* d = c.find_dev(dev_id)) {
                VkImageCreateInfo ici{};
                ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
                ici.flags = flags;
                ici.imageType = static_cast<VkImageType>(itype);
                ici.format = static_cast<VkFormat>(fmt);
                ici.extent = {w, h, dep};
                ici.mipLevels = mips;
                ici.arrayLayers = layers;
                ici.samples = static_cast<VkSampleCountFlagBits>(samples);
                ici.tiling = static_cast<VkImageTiling>(tiling);
                ici.usage = usage;
                ici.sharingMode = static_cast<VkSharingMode>(sm);
                ici.queueFamilyIndexCount = qfc;
                ici.pQueueFamilyIndices = qfs.data();
                ici.initialLayout = static_cast<VkImageLayout>(layout);
                VkImage img = VK_NULL_HANDLE;
                VkResult vr = d->CreateImage(d->vk, &ici, nullptr, &img);
                if (vr != VK_SUCCESS) LOGW("vkCreateImage(%ux%u fmt=%u) failed: %d", w, h, fmt, vr);
                d->imgs[img_id] = img;
            }
            return true;
        }
        case HWVK_OP_DESTROY_IMAGE: {
            Reader r(payload, len);
            uint32_t dev_id = 0, id = 0;
            if (r.read(dev_id) && r.read(id)) {
                if (Dev* d = c.find_dev(dev_id)) {
                    auto it = d->imgs.find(id);
                    if (it != d->imgs.end()) { d->DestroyImage(d->vk, it->second, nullptr); d->imgs.erase(it); }
                }
            }
            return true;
        }
        case HWVK_OP_BIND_IMAGE_MEMORY: {
            Reader r(payload, len);
            uint32_t dev_id = 0, obj_id = 0, mem_id = 0, pad = 0;
            uint64_t off = 0;
            if (r.read(dev_id) && r.read(obj_id) && r.read(mem_id) && r.read(pad) && r.read(off)) {
                if (Dev* d = c.find_dev(dev_id))
                    d->BindImageMemory(d->vk, d->imgs[obj_id], d->mems[mem_id], off);
            }
            return true;
        }
        case HWVK_OP_GET_IMAGE_MEM_REQ: {
            Reader r(payload, len);
            uint32_t dev_id = 0, id = 0;
            if (!r.read(dev_id) || !r.read(id)) return false;
            hwvk_mem_req_reply rep{};
            rep.hdr = {sizeof(rep), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            if (Dev* d = c.find_dev(dev_id)) {
                VkMemoryRequirements mr{};
                d->GetImageMemoryRequirements(d->vk, d->imgs[id], &mr);
                rep.size = mr.size; rep.alignment = mr.alignment; rep.memory_type_bits = mr.memoryTypeBits;
            }
            return c.send(&rep, sizeof(rep));
        }
        case HWVK_OP_GET_IMAGE_SUBRES_LAYOUT: {
            Reader r(payload, len);
            uint32_t dev_id, img_id, aspect, mip, layer, pad;
            if (!r.read(dev_id) || !r.read(img_id) || !r.read(aspect) || !r.read(mip) || !r.read(layer) || !r.read(pad)) return false;
            hwvk_subres_layout_reply rep{};
            rep.hdr = {sizeof(rep), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            if (Dev* d = c.find_dev(dev_id)) {
                VkImageSubresource sr{aspect, mip, layer};
                VkSubresourceLayout sl{};
                d->GetImageSubresourceLayout(d->vk, d->imgs[img_id], &sr, &sl);
                rep.offset = sl.offset; rep.size = sl.size; rep.row_pitch = sl.rowPitch;
                rep.array_pitch = sl.arrayPitch; rep.depth_pitch = sl.depthPitch;
            }
            return c.send(&rep, sizeof(rep));
        }
        case HWVK_OP_GET_DEVICE_IMAGE_SUBRES_LAYOUT: {
            Reader r(payload, len);
            hwvk_get_device_image_subres_layout q{};
            if (!r.read(q.device_id) || !r.read(q.flags) || !r.read(q.image_type) || !r.read(q.format) ||
                !r.read(q.width) || !r.read(q.height) || !r.read(q.depth) || !r.read(q.mip_levels) ||
                !r.read(q.array_layers) || !r.read(q.samples) || !r.read(q.tiling) || !r.read(q.usage) ||
                !r.read(q.sharing_mode) || !r.read(q.initial_layout) || !r.read(q.qf_count) ||
                !r.read(q.aspect_mask) || !r.read(q.mip_level) || !r.read(q.array_layer)) return false;
            std::vector<uint32_t> qfs(q.qf_count);
            for (auto& qf : qfs) if (!r.read(qf)) return false;
            hwvk_subres_layout_reply rep{};
            rep.hdr = {sizeof(rep), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            rep.result = VK_ERROR_INITIALIZATION_FAILED;
            if (Dev* d = c.find_dev(q.device_id); d && d->GetDeviceImageSubresourceLayoutKHR) {
                VkImageCreateInfo ci{};
                ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
                ci.flags = q.flags;
                ci.imageType = static_cast<VkImageType>(q.image_type);
                ci.format = static_cast<VkFormat>(q.format);
                ci.extent = {q.width, q.height, q.depth};
                ci.mipLevels = q.mip_levels;
                ci.arrayLayers = q.array_layers;
                ci.samples = static_cast<VkSampleCountFlagBits>(q.samples);
                ci.tiling = static_cast<VkImageTiling>(q.tiling);
                ci.usage = q.usage;
                ci.sharingMode = static_cast<VkSharingMode>(q.sharing_mode);
                ci.queueFamilyIndexCount = q.qf_count;
                ci.pQueueFamilyIndices = qfs.empty() ? nullptr : qfs.data();
                ci.initialLayout = static_cast<VkImageLayout>(q.initial_layout);
                VkImageSubresource2 sub{VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2, nullptr,
                                        {q.aspect_mask, q.mip_level, q.array_layer}};
                VkDeviceImageSubresourceInfo info{VK_STRUCTURE_TYPE_DEVICE_IMAGE_SUBRESOURCE_INFO, nullptr, &ci, &sub};
                VkSubresourceLayout2 layout{VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2, nullptr, {}};
                d->GetDeviceImageSubresourceLayoutKHR(d->vk, &info, &layout);
                rep.result = VK_SUCCESS;
                rep.offset = layout.subresourceLayout.offset;
                rep.size = layout.subresourceLayout.size;
                rep.row_pitch = layout.subresourceLayout.rowPitch;
                rep.array_pitch = layout.subresourceLayout.arrayPitch;
                rep.depth_pitch = layout.subresourceLayout.depthPitch;
            }
            return c.send(&rep, sizeof(rep));
        }
        case HWVK_OP_GET_RENDERING_AREA_GRANULARITY: {
            Reader r(payload, len);
            uint32_t dev_id = 0, view_mask = 0, color_count = 0, depth_format = 0, stencil_format = 0;
            if (!r.read(dev_id) || !r.read(view_mask) || !r.read(color_count) ||
                !r.read(depth_format) || !r.read(stencil_format)) return false;
            std::vector<uint32_t> formats(color_count);
            for (auto& fmt : formats) if (!r.read(fmt)) return false;
            hwvk_extent2d_reply rep{};
            rep.hdr = {sizeof(rep), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            rep.result = VK_ERROR_INITIALIZATION_FAILED;
            if (Dev* d = c.find_dev(dev_id); d && d->GetRenderingAreaGranularityKHR) {
                std::vector<VkFormat> vk_formats;
                vk_formats.reserve(formats.size());
                for (uint32_t fmt : formats) vk_formats.push_back(static_cast<VkFormat>(fmt));
                VkRenderingAreaInfo info{VK_STRUCTURE_TYPE_RENDERING_AREA_INFO, nullptr, view_mask,
                                         color_count, vk_formats.empty() ? nullptr : vk_formats.data(),
                                         static_cast<VkFormat>(depth_format), static_cast<VkFormat>(stencil_format)};
                VkExtent2D granularity{};
                d->GetRenderingAreaGranularityKHR(d->vk, &info, &granularity);
                rep.result = VK_SUCCESS;
                rep.width = granularity.width;
                rep.height = granularity.height;
            }
            return c.send(&rep, sizeof(rep));
        }

        case HWVK_OP_CREATE_IMAGE_VIEW: {
            hwvk_create_image_view v{};
            if (len < sizeof(v) - sizeof(hwvk_msg)) return false;
            memcpy(reinterpret_cast<uint8_t*>(&v) + sizeof(hwvk_msg), payload, sizeof(v) - sizeof(hwvk_msg));
            if (Dev* d = c.find_dev(v.device_id)) {
                VkImageViewCreateInfo ci{};
                ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                ci.flags = v.flags;
                ci.image = d->imgs[v.img_id];
                ci.viewType = static_cast<VkImageViewType>(v.view_type);
                ci.format = static_cast<VkFormat>(v.format);
                ci.components = {static_cast<VkComponentSwizzle>(v.comp_r), static_cast<VkComponentSwizzle>(v.comp_g),
                                 static_cast<VkComponentSwizzle>(v.comp_b), static_cast<VkComponentSwizzle>(v.comp_a)};
                ci.subresourceRange = {v.aspect_mask, v.base_mip_level, v.level_count, v.base_array_layer, v.layer_count};
                VkImageView iv = VK_NULL_HANDLE;
                VkResult vr = d->CreateImageView(d->vk, &ci, nullptr, &iv);
                if (vr != VK_SUCCESS) LOGW("vkCreateImageView failed: %d", vr);
                d->img_views[v.view_id] = iv;
            }
            return true;
        }
        case HWVK_OP_DESTROY_IMAGE_VIEW: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->img_views.find(id);
                if (it != d->img_views.end()) { d->DestroyImageView(d->vk, it->second, nullptr); d->img_views.erase(it); }
            }
            return true;
        }
        case HWVK_OP_CREATE_BUFFER_VIEW: {
            hwvk_create_buffer_view v{};
            if (len < sizeof(v) - sizeof(hwvk_msg)) return false;
            memcpy(reinterpret_cast<uint8_t*>(&v) + sizeof(hwvk_msg), payload, sizeof(v) - sizeof(hwvk_msg));
            if (Dev* d = c.find_dev(v.device_id)) {
                VkBufferViewCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, nullptr, v.flags,
                                          d->bufs[v.buf_id], static_cast<VkFormat>(v.format), v.offset, v.range};
                VkBufferView bv = VK_NULL_HANDLE;
                d->CreateBufferView(d->vk, &ci, nullptr, &bv);
                d->buf_views[v.view_id] = bv;
            }
            return true;
        }
        case HWVK_OP_DESTROY_BUFFER_VIEW: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->buf_views.find(id);
                if (it != d->buf_views.end()) { d->DestroyBufferView(d->vk, it->second, nullptr); d->buf_views.erase(it); }
            }
            return true;
        }
        case HWVK_OP_CREATE_SAMPLER: {
            hwvk_create_sampler s{};
            if (len < sizeof(s) - sizeof(hwvk_msg)) return false;
            memcpy(reinterpret_cast<uint8_t*>(&s) + sizeof(hwvk_msg), payload, sizeof(s) - sizeof(hwvk_msg));
            if (Dev* d = c.find_dev(s.device_id)) {
                VkSamplerCreateInfo ci{};
                ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                ci.flags = s.flags;
                ci.magFilter = static_cast<VkFilter>(s.mag_filter);
                ci.minFilter = static_cast<VkFilter>(s.min_filter);
                ci.mipmapMode = static_cast<VkSamplerMipmapMode>(s.mipmap_mode);
                ci.addressModeU = static_cast<VkSamplerAddressMode>(s.addr_u);
                ci.addressModeV = static_cast<VkSamplerAddressMode>(s.addr_v);
                ci.addressModeW = static_cast<VkSamplerAddressMode>(s.addr_w);
                ci.mipLodBias = s.mip_lod_bias;
                ci.anisotropyEnable = s.anisotropy_enable;
                ci.maxAnisotropy = s.max_anisotropy;
                ci.compareEnable = s.compare_enable;
                ci.compareOp = static_cast<VkCompareOp>(s.compare_op);
                ci.minLod = s.min_lod;
                ci.maxLod = s.max_lod;
                ci.borderColor = static_cast<VkBorderColor>(s.border_color);
                ci.unnormalizedCoordinates = s.unnormalized_coords;
                VkSampler smp = VK_NULL_HANDLE;
                d->CreateSampler(d->vk, &ci, nullptr, &smp);
                d->samplers[s.sampler_id] = smp;
            }
            return true;
        }
        case HWVK_OP_DESTROY_SAMPLER: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->samplers.find(id);
                if (it != d->samplers.end()) { d->DestroySampler(d->vk, it->second, nullptr); d->samplers.erase(it); }
            }
            return true;
        }

        case HWVK_OP_CREATE_SHADER_MODULE: {
            Reader r(payload, len);
            uint32_t dev_id, mod_id, flags, code_size;
            if (!r.read(dev_id) || !r.read(mod_id) || !r.read(flags) || !r.read(code_size)) return false;
            const uint8_t* spv = r.view(align4(code_size));
            if (!spv) return false;
            if (Dev* d = c.find_dev(dev_id)) {
                VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, flags,
                                            code_size, reinterpret_cast<const uint32_t*>(spv)};
                VkShaderModule sm = VK_NULL_HANDLE;
                VkResult vr = d->CreateShaderModule(d->vk, &ci, nullptr, &sm);
                if (vr != VK_SUCCESS) LOGW("vkCreateShaderModule failed: %d", vr);
                d->shaders[mod_id] = sm;
            }
            return true;
        }
        case HWVK_OP_DESTROY_SHADER_MODULE: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->shaders.find(id);
                if (it != d->shaders.end()) { d->DestroyShaderModule(d->vk, it->second, nullptr); d->shaders.erase(it); }
            }
            return true;
        }
        case HWVK_OP_CREATE_DESC_SET_LAYOUT: {
            Reader r(payload, len);
            uint32_t dev_id, dsl_id, flags, cnt;
            if (!r.read(dev_id) || !r.read(dsl_id) || !r.read(flags) || !r.read(cnt)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<hwvk_dsl_binding> wire(cnt);
            for (uint32_t i = 0; i < cnt; i++) if (!r.read(wire[i])) return false;
            std::vector<std::vector<VkSampler>> imm(cnt);
            std::vector<VkDescriptorSetLayoutBinding> b(cnt);
            for (uint32_t i = 0; i < cnt; i++) {
                b[i] = {wire[i].binding, static_cast<VkDescriptorType>(wire[i].descriptor_type),
                        wire[i].descriptor_count, wire[i].stage_flags, nullptr};
                if (wire[i].has_immutable_samplers && wire[i].descriptor_count) {
                    imm[i].resize(wire[i].descriptor_count);
                    for (uint32_t j = 0; j < wire[i].descriptor_count; j++) {
                        uint32_t sid = 0; if (!r.read(sid)) return false;
                        imm[i][j] = d ? d->samplers[sid] : VK_NULL_HANDLE;
                    }
                    b[i].pImmutableSamplers = imm[i].data();
                }
            }
            if (d) {
                VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, flags, cnt, b.data()};
                VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
                d->CreateDescriptorSetLayout(d->vk, &ci, nullptr, &dsl);
                d->dsls[dsl_id] = dsl;
            }
            return true;
        }
        case HWVK_OP_DESTROY_DESC_SET_LAYOUT: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->dsls.find(id);
                if (it != d->dsls.end()) { d->DestroyDescriptorSetLayout(d->vk, it->second, nullptr); d->dsls.erase(it); }
            }
            return true;
        }
        case HWVK_OP_CREATE_PIPELINE_LAYOUT: {
            Reader r(payload, len);
            uint32_t dev_id, lid, flags, sl_n, pc_n, pad;
            if (!r.read(dev_id) || !r.read(lid) || !r.read(flags) || !r.read(sl_n) || !r.read(pc_n) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<VkDescriptorSetLayout> sls(sl_n);
            for (uint32_t i = 0; i < sl_n; i++) { uint32_t id = 0; if (!r.read(id)) return false; sls[i] = d ? d->dsls[id] : VK_NULL_HANDLE; }
            std::vector<VkPushConstantRange> pcs(pc_n);
            for (uint32_t i = 0; i < pc_n; i++) { hwvk_push_const_range p{}; if (!r.read(p)) return false; pcs[i] = {p.stage_flags, p.offset, p.size}; }
            if (d) {
                VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, flags, sl_n, sls.data(), pc_n, pcs.data()};
                VkPipelineLayout pl = VK_NULL_HANDLE;
                d->CreatePipelineLayout(d->vk, &ci, nullptr, &pl);
                d->pipe_layouts[lid] = pl;
            }
            return true;
        }
        case HWVK_OP_DESTROY_PIPELINE_LAYOUT: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->pipe_layouts.find(id);
                if (it != d->pipe_layouts.end()) { d->DestroyPipelineLayout(d->vk, it->second, nullptr); d->pipe_layouts.erase(it); }
            }
            return true;
        }
        case HWVK_OP_CREATE_DESC_POOL: {
            Reader r(payload, len);
            uint32_t dev_id, pid, flags, max_sets, ps_n, pad;
            if (!r.read(dev_id) || !r.read(pid) || !r.read(flags) || !r.read(max_sets) || !r.read(ps_n) || !r.read(pad)) return false;
            std::vector<VkDescriptorPoolSize> pss(ps_n);
            for (uint32_t i = 0; i < ps_n; i++) { hwvk_desc_pool_size p{}; if (!r.read(p)) return false; pss[i] = {static_cast<VkDescriptorType>(p.type), p.count}; }
            if (Dev* d = c.find_dev(dev_id)) {
                VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, flags, max_sets, ps_n, pss.data()};
                VkDescriptorPool dp = VK_NULL_HANDLE;
                d->CreateDescriptorPool(d->vk, &ci, nullptr, &dp);
                d->desc_pools[pid] = dp;
            }
            return true;
        }
        case HWVK_OP_DESTROY_DESC_POOL: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->desc_pools.find(id);
                if (it != d->desc_pools.end()) { d->DestroyDescriptorPool(d->vk, it->second, nullptr); d->desc_pools.erase(it); }
            }
            return true;
        }
        case HWVK_OP_RESET_DESC_POOL: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id))
                d->ResetDescriptorPool(d->vk, d->desc_pools[id], 0);
            return true;
        }
        case HWVK_OP_ALLOC_DESC_SETS: {
            Reader r(payload, len);
            uint32_t dev_id, pool_id, cnt, pad;
            if (!r.read(dev_id) || !r.read(pool_id) || !r.read(cnt) || !r.read(pad)) return false;
            std::vector<uint32_t> set_ids(cnt), dsl_ids(cnt);
            if (cnt && (!r.take(set_ids.data(), cnt * 4) || !r.take(dsl_ids.data(), cnt * 4))) return false;
            if (Dev* d = c.find_dev(dev_id)) {
                std::vector<VkDescriptorSetLayout> dsls(cnt);
                for (uint32_t i = 0; i < cnt; i++) dsls[i] = d->dsls[dsl_ids[i]];
                std::vector<VkDescriptorSet> sets(cnt, VK_NULL_HANDLE);
                VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                               d->desc_pools[pool_id], cnt, dsls.data()};
                if (d->AllocateDescriptorSets(d->vk, &ai, sets.data()) == VK_SUCCESS)
                    for (uint32_t i = 0; i < cnt; i++) d->desc_sets[set_ids[i]] = sets[i];
            }
            return true;
        }
        case HWVK_OP_FREE_DESC_SETS: {
            Reader r(payload, len);
            uint32_t dev_id, pool_id, cnt, pad;
            if (!r.read(dev_id) || !r.read(pool_id) || !r.read(cnt) || !r.read(pad)) return false;
            std::vector<uint32_t> ids(cnt);
            if (cnt && !r.take(ids.data(), cnt * 4)) return false;
            if (Dev* d = c.find_dev(dev_id)) {
                std::vector<VkDescriptorSet> sets;
                for (uint32_t id : ids) {
                    auto it = d->desc_sets.find(id);
                    if (it != d->desc_sets.end()) { sets.push_back(it->second); d->desc_sets.erase(it); }
                }
                if (!sets.empty()) d->FreeDescriptorSets(d->vk, d->desc_pools[pool_id], uint32_t(sets.size()), sets.data());
            }
            return true;
        }
        case HWVK_OP_UPDATE_DESC_SETS: {
            Reader r(payload, len);
            uint32_t dev_id, wn, cn, pad;
            if (!r.read(dev_id) || !r.read(wn) || !r.read(cn) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            struct WHold {
                std::vector<VkDescriptorImageInfo> imgs;
                std::vector<VkDescriptorBufferInfo> bufs;
                std::vector<VkBufferView> bvs;
            };
            std::vector<WHold> wh(wn);
            std::vector<VkWriteDescriptorSet> ws(wn);
            for (uint32_t i = 0; i < wn; i++) {
                hwvk_write_desc wd{};
                if (!r.read(wd)) return false;
                ws[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                         d ? d->desc_sets[wd.dst_set_id] : VK_NULL_HANDLE,
                         wd.dst_binding, wd.dst_array_elem, wd.desc_count,
                         static_cast<VkDescriptorType>(wd.desc_type), nullptr, nullptr, nullptr};
                if (wd.info_kind == 1) {
                    wh[i].imgs.resize(wd.desc_count);
                    for (uint32_t j = 0; j < wd.desc_count; j++) {
                        hwvk_desc_img_info x{}; if (!r.read(x)) return false;
                        wh[i].imgs[j] = {d && x.sampler_id ? d->samplers[x.sampler_id] : VK_NULL_HANDLE,
                                         d && x.view_id ? d->img_views[x.view_id] : VK_NULL_HANDLE,
                                         static_cast<VkImageLayout>(x.layout)};
                    }
                    ws[i].pImageInfo = wh[i].imgs.data();
                } else if (wd.info_kind == 2) {
                    wh[i].bufs.resize(wd.desc_count);
                    for (uint32_t j = 0; j < wd.desc_count; j++) {
                        hwvk_desc_buf_info x{}; if (!r.read(x)) return false;
                        wh[i].bufs[j] = {d && x.buf_id ? d->bufs[x.buf_id] : VK_NULL_HANDLE, x.offset, x.range};
                    }
                    ws[i].pBufferInfo = wh[i].bufs.data();
                } else if (wd.info_kind == 3) {
                    wh[i].bvs.resize(wd.desc_count);
                    for (uint32_t j = 0; j < wd.desc_count; j++) {
                        uint32_t id = 0; if (!r.read(id)) return false;
                        wh[i].bvs[j] = d ? d->buf_views[id] : VK_NULL_HANDLE;
                    }
                    ws[i].pTexelBufferView = wh[i].bvs.data();
                }
            }
            std::vector<VkCopyDescriptorSet> cs(cn);
            for (uint32_t i = 0; i < cn; i++) {
                hwvk_copy_desc cd{}; if (!r.read(cd)) return false;
                cs[i] = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, nullptr,
                         d ? d->desc_sets[cd.src_set_id] : VK_NULL_HANDLE, cd.src_binding, cd.src_array_elem,
                         d ? d->desc_sets[cd.dst_set_id] : VK_NULL_HANDLE, cd.dst_binding, cd.dst_array_elem,
                         cd.desc_count};
            }
            if (d) d->UpdateDescriptorSets(d->vk, wn, ws.data(), cn, cs.data());
            return true;
        }

        case HWVK_OP_CREATE_RENDER_PASS:
            return handle_create_render_pass(c, payload, len);
        case HWVK_OP_DESTROY_RENDER_PASS: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->rps.find(id);
                if (it != d->rps.end()) { d->DestroyRenderPass(d->vk, it->second, nullptr); d->rps.erase(it); }
            }
            return true;
        }
        case HWVK_OP_CREATE_FRAMEBUFFER: {
            Reader r(payload, len);
            uint32_t dev_id, fb_id, rp_id, flags, w, h, layers, att_n;
            if (!r.read(dev_id) || !r.read(fb_id) || !r.read(rp_id) || !r.read(flags) ||
                !r.read(w) || !r.read(h) || !r.read(layers) || !r.read(att_n)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<VkImageView> views(att_n);
            for (uint32_t i = 0; i < att_n; i++) { uint32_t id = 0; if (!r.read(id)) return false; views[i] = d ? d->img_views[id] : VK_NULL_HANDLE; }
            if (d) {
                VkFramebufferCreateInfo ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, flags,
                                           d->rps[rp_id], att_n, views.data(), w, h, layers};
                VkFramebuffer fb = VK_NULL_HANDLE;
                VkResult vr = d->CreateFramebuffer(d->vk, &ci, nullptr, &fb);
                if (vr != VK_SUCCESS) LOGW("vkCreateFramebuffer failed: %d", vr);
                d->fbs[fb_id] = fb;
            }
            return true;
        }
        case HWVK_OP_DESTROY_FRAMEBUFFER: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->fbs.find(id);
                if (it != d->fbs.end()) { d->DestroyFramebuffer(d->vk, it->second, nullptr); d->fbs.erase(it); }
            }
            return true;
        }
        case HWVK_OP_CREATE_PIPELINE_CACHE: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0, 0, nullptr};
                VkPipelineCache pc = VK_NULL_HANDLE;
                d->CreatePipelineCache(d->vk, &ci, nullptr, &pc);
                d->pipe_caches[id] = pc;
            }
            return true;
        }
        case HWVK_OP_DESTROY_PIPELINE_CACHE: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->pipe_caches.find(id);
                if (it != d->pipe_caches.end()) { d->DestroyPipelineCache(d->vk, it->second, nullptr); d->pipe_caches.erase(it); }
            }
            return true;
        }
        case HWVK_OP_CREATE_GRAPHICS_PIPELINE:
            return handle_create_graphics_pipeline(c, payload, len);
        case HWVK_OP_CREATE_COMPUTE_PIPELINE:
            return handle_create_compute_pipeline(c, payload, len);
        case HWVK_OP_DESTROY_PIPELINE: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->pipes.find(id);
                if (it != d->pipes.end()) { d->DestroyPipeline(d->vk, it->second, nullptr); d->pipes.erase(it); }
            }
            return true;
        }

        case HWVK_OP_CREATE_FENCE: {
            Reader r(payload, len); uint32_t dev_id, fid, flags, fslot;
            if (r.read(dev_id) && r.read(fid) && r.read(flags) && r.read(fslot)) if (Dev* d = c.find_dev(dev_id)) {
                VkFenceCreateInfo ci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, flags};
                VkFence f = VK_NULL_HANDLE;
                d->CreateFence(d->vk, &ci, nullptr, &f);
                d->fences[fid] = f;
                d->fence_slots[fid] = fslot;
                if (fslot < 1024u) c.set_fence_slot(fslot, (flags & VK_FENCE_CREATE_SIGNALED_BIT) ? 1u : 0u);
            }
            return true;
        }
        case HWVK_OP_DESTROY_FENCE: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->fences.find(id);
                if (it != d->fences.end()) {
                    for (size_t i = 0; i < c.active_fences.size(); ) {
                        if (c.active_fences[i].vk == it->second) {
                            c.active_fences[i] = c.active_fences.back();
                            c.active_fences.pop_back();
                        } else i++;
                    }
                    d->DestroyFence(d->vk, it->second, nullptr);
                    d->fences.erase(it);
                }
                d->fence_slots.erase(id);
            }
            return true;
        }
        case HWVK_OP_RESET_FENCES: {
            Reader r(payload, len); uint32_t dev_id, pool_id, cnt, pad;
            if (!r.read(dev_id) || !r.read(pool_id) || !r.read(cnt) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<VkFence> fs(cnt);
            for (uint32_t i = 0; i < cnt; i++) {
                uint32_t id = 0; if (!r.read(id)) return false;
                fs[i] = d ? d->fences[id] : VK_NULL_HANDLE;
                if (d && d->fence_slots.count(id)) {
                    uint32_t fslot = d->fence_slots[id];
                    if (fslot < 1024u) c.set_fence_slot(fslot, 0u);
                }
            }
            if (d && cnt) d->ResetFences(d->vk, cnt, fs.data());
            return true;
        }
        case HWVK_OP_WAIT_FOR_FENCES: {
            Reader r(payload, len); uint32_t dev_id, wait_all, cnt, sync_mem_id; uint64_t timeout, sync_off, sync_sz;
            if (!r.read(dev_id) || !r.read(wait_all) || !r.read(timeout) || !r.read(cnt) ||
                !r.read(sync_mem_id) || !r.read(sync_off) || !r.read(sync_sz)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<VkFence> fs(cnt);
            for (uint32_t i = 0; i < cnt; i++) { uint32_t id = 0; if (!r.read(id)) return false; fs[i] = d ? d->fences[id] : VK_NULL_HANDLE; }
            uint64_t t0 = now_ns();
            VkResult vr = (d && cnt) ? d->WaitForFences(d->vk, cnt, fs.data(), wait_all, timeout) : VK_SUCCESS;
            c.stat_fences++;
            c.stat_fence_ns += now_ns() - t0;
            if (vr == VK_SUCCESS && d && sync_mem_id && sync_sz) {
                auto sit = d->mem_shared_heap.find(sync_mem_id);
                if (sit != d->mem_shared_heap.end() && sit->second) {
                    uint64_t mt0 = now_ns();
                    uint64_t msz = d->mem_sizes[sync_mem_id];
                    if (sync_off < msz) {
                        if (sync_off + sync_sz > msz) sync_sz = msz - sync_off;
                        flush_cache_parallel(sit->second + sync_off, sync_sz);
                        c.stat_mem_rd++;
                        c.stat_mem_rd_bytes += sync_sz;
                        c.stat_mem_rd_ns += now_ns() - mt0;
                    }
                }
            }
            c.poll_active_fences();
            return c.send_result(hdr.op, hdr.seq, vr);
        }
        case HWVK_OP_GET_FENCE_STATUS: {
            Reader r(payload, len); uint32_t dev_id, fid;
            if (!r.read(dev_id) || !r.read(fid)) return false;
            Dev* d = c.find_dev(dev_id);
            VkResult vr = (d && d->fences[fid]) ? d->GetFenceStatus(d->vk, d->fences[fid]) : VK_SUCCESS;
            return c.send_result(hdr.op, hdr.seq, vr);
        }
        case HWVK_OP_CREATE_SEMAPHORE: {
            Reader r(payload, len); uint32_t dev_id, id, stype = 0, pad = 0; uint64_t init_val = 0;
            if (r.read(dev_id) && r.read(id) && r.read(stype) && r.read(pad) && r.read(init_val)) if (Dev* d = c.find_dev(dev_id)) {
                VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr,
                                              stype ? VK_SEMAPHORE_TYPE_TIMELINE : VK_SEMAPHORE_TYPE_BINARY, init_val};
                VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, stype ? &tci : nullptr, 0};
                VkSemaphore s = VK_NULL_HANDLE;
                d->CreateSemaphore(d->vk, &ci, nullptr, &s);
                d->sems[id] = s;
            }
            return true;
        }
        case HWVK_OP_DESTROY_SEMAPHORE: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->sems.find(id);
                if (it != d->sems.end()) { d->DestroySemaphore(d->vk, it->second, nullptr); d->sems.erase(it); }
            }
            return true;
        }
        case HWVK_OP_SEMAPHORE_GET_VALUE: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (!r.read(dev_id) || !r.read(id)) return false;
            hwvk_sem_value_reply rep{};
            rep.hdr = {sizeof(rep), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            Dev* d = c.find_dev(dev_id);
            rep.result = (d && d->GetSemaphoreCounterValue && d->sems[id])
                             ? d->GetSemaphoreCounterValue(d->vk, d->sems[id], &rep.value)
                             : VK_SUCCESS;
            return c.send(&rep, sizeof(rep));
        }
        case HWVK_OP_SEMAPHORE_SIGNAL: {
            Reader r(payload, len); uint32_t dev_id, id; uint64_t val;
            if (r.read(dev_id) && r.read(id) && r.read(val)) if (Dev* d = c.find_dev(dev_id)) {
                if (d->SignalSemaphore && d->sems[id]) {
                    VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, d->sems[id], val};
                    d->SignalSemaphore(d->vk, &si);
                }
            }
            return true;
        }
        case HWVK_OP_SEMAPHORE_WAIT: {
            Reader r(payload, len); uint32_t dev_id, flags, cnt, pad; uint64_t timeout;
            if (!r.read(dev_id) || !r.read(flags) || !r.read(timeout) || !r.read(cnt) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<VkSemaphore> sems(cnt);
            std::vector<uint64_t> vals(cnt);
            for (uint32_t i = 0; i < cnt; i++) { uint32_t id = 0; if (!r.read(id)) return false; sems[i] = d ? d->sems[id] : VK_NULL_HANDLE; }
            for (uint32_t i = 0; i < cnt; i++) if (!r.read(vals[i])) return false;
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, flags, cnt, sems.data(), vals.data()};
            VkResult vr = (d && d->WaitSemaphores && cnt) ? d->WaitSemaphores(d->vk, &wi, timeout) : VK_SUCCESS;
            return c.send_result(hdr.op, hdr.seq, vr);
        }
        case HWVK_OP_CREATE_QUERY_POOL: {
            Reader r(payload, len); uint32_t dev_id, pid, flags, qtype, qcnt, pstats;
            if (r.read(dev_id) && r.read(pid) && r.read(flags) && r.read(qtype) && r.read(qcnt) && r.read(pstats))
                if (Dev* d = c.find_dev(dev_id)) {
                    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, flags,
                                             static_cast<VkQueryType>(qtype), qcnt, pstats};
                    VkQueryPool qp = VK_NULL_HANDLE;
                    d->CreateQueryPool(d->vk, &ci, nullptr, &qp);
                    d->qpools[pid] = qp;
                }
            return true;
        }
        case HWVK_OP_DESTROY_QUERY_POOL: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->qpools.find(id);
                if (it != d->qpools.end()) { d->DestroyQueryPool(d->vk, it->second, nullptr); d->qpools.erase(it); }
            }
            return true;
        }
        case HWVK_OP_GET_QUERY_POOL_RESULTS: {
            Reader r(payload, len); uint32_t dev_id, pid, fq, qc, flags, pad; uint64_t dsz, stride;
            if (!r.read(dev_id) || !r.read(pid) || !r.read(fq) || !r.read(qc) ||
                !r.read(dsz) || !r.read(stride) || !r.read(flags) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<uint8_t> out(sizeof(hwvk_reply) + align4(dsz), 0);
            auto* rep = reinterpret_cast<hwvk_reply*>(out.data());
            rep->hdr = {uint32_t(out.size()), HWVK_MAGIC, hdr.op, HWVK_REPLY, hdr.seq};
            rep->result = (d && d->qpools[pid])
                              ? d->GetQueryPoolResults(d->vk, d->qpools[pid], fq, qc, dsz,
                                                       out.data() + sizeof(hwvk_reply), stride, flags)
                              : VK_SUCCESS;
            return c.send(out.data(), out.size());
        }

        case HWVK_OP_CREATE_CMD_POOL: {
            Reader r(payload, len); uint32_t dev_id, pid, flags, qf;
            if (r.read(dev_id) && r.read(pid) && r.read(flags) && r.read(qf)) if (Dev* d = c.find_dev(dev_id)) {
                VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                           flags | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qf};
                VkCommandPool cp = VK_NULL_HANDLE;
                d->CreateCommandPool(d->vk, &ci, nullptr, &cp);
                d->cmd_pools[pid] = cp;
            }
            return true;
        }
        case HWVK_OP_DESTROY_CMD_POOL: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id)) {
                auto it = d->cmd_pools.find(id);
                if (it != d->cmd_pools.end()) {
                    VkCommandPool cp = it->second;
                    for (auto cit = d->cbs.begin(); cit != d->cbs.end(); )
                        if (cit->second.first == cp) cit = d->cbs.erase(cit); else ++cit;
                    d->DestroyCommandPool(d->vk, cp, nullptr);
                    d->cmd_pools.erase(it);
                }
            }
            return true;
        }
        case HWVK_OP_RESET_CMD_POOL: {
            Reader r(payload, len); uint32_t dev_id, id;
            if (r.read(dev_id) && r.read(id)) if (Dev* d = c.find_dev(dev_id))
                d->ResetCommandPool(d->vk, d->cmd_pools[id], 0);
            return true;
        }
        case HWVK_OP_CB_RECORD:
            return handle_cb_record(c, payload, len);
        case HWVK_OP_CB_FREE: {
            Reader r(payload, len); uint32_t dev_id, pool_id, cnt, pad;
            if (!r.read(dev_id) || !r.read(pool_id) || !r.read(cnt) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            std::vector<VkCommandBuffer> cbs;
            for (uint32_t i = 0; i < cnt; i++) {
                uint32_t id = 0; if (!r.read(id)) return false;
                if (d) {
                    auto it = d->cbs.find(id);
                    if (it != d->cbs.end()) { cbs.push_back(it->second.second); d->cbs.erase(it); }
                }
            }
            if (d && !cbs.empty()) d->FreeCommandBuffers(d->vk, d->cmd_pools[pool_id], uint32_t(cbs.size()), cbs.data());
            return true;
        }
        case HWVK_OP_QUEUE_SUBMIT: {
            Reader r(payload, len);
            uint32_t dev_id, q_id, fence_id, sub_n, fence_gen, pad;
            if (!r.read(dev_id) || !r.read(q_id) || !r.read(fence_id) || !r.read(sub_n) ||
                !r.read(fence_gen) || !r.read(pad)) return false;
            Dev* d = c.find_dev(dev_id);
            struct SHold {
                std::vector<VkSemaphore> ws, ss;
                std::vector<VkPipelineStageFlags> wmask;
                std::vector<VkCommandBuffer> cbs;
                std::vector<uint64_t> wvals, svals;
                VkTimelineSemaphoreSubmitInfo tsi{};
            };
            std::vector<SHold> sh(sub_n);
            std::vector<VkSubmitInfo> subs(sub_n);
            for (uint32_t i = 0; i < sub_n; i++) {
                hwvk_submit_rec sr{};
                if (!r.read(sr)) return false;
                sh[i].ws.resize(sr.wait_sem_count);
                sh[i].wmask.resize(sr.wait_sem_count);
                sh[i].cbs.resize(sr.cb_count);
                sh[i].ss.resize(sr.signal_sem_count);
                for (uint32_t j = 0; j < sr.wait_sem_count; j++) { uint32_t id = 0; r.read(id); sh[i].ws[j] = d ? d->sems[id] : VK_NULL_HANDLE; }
                for (uint32_t j = 0; j < sr.wait_sem_count; j++) { uint32_t m = 0; r.read(m); sh[i].wmask[j] = m; }
                for (uint32_t j = 0; j < sr.cb_count; j++) { uint32_t id = 0; r.read(id); sh[i].cbs[j] = (d && d->cbs.count(id)) ? d->cbs[id].second : VK_NULL_HANDLE; }
                for (uint32_t j = 0; j < sr.signal_sem_count; j++) { uint32_t id = 0; r.read(id); sh[i].ss[j] = d ? d->sems[id] : VK_NULL_HANDLE; }
                void* sub_pnext = nullptr;
                if (sr.has_timeline) {
                    sh[i].wvals.resize(sr.wait_sem_count);
                    sh[i].svals.resize(sr.signal_sem_count);
                    for (uint32_t j = 0; j < sr.wait_sem_count; j++) r.read(sh[i].wvals[j]);
                    for (uint32_t j = 0; j < sr.signal_sem_count; j++) r.read(sh[i].svals[j]);
                    sh[i].tsi = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr,
                                 sr.wait_sem_count, sh[i].wvals.data(), sr.signal_sem_count, sh[i].svals.data()};
                    sub_pnext = &sh[i].tsi;
                }
                if (!r.ok) return false;
                subs[i] = {VK_STRUCTURE_TYPE_SUBMIT_INFO, sub_pnext,
                           sr.wait_sem_count, sh[i].ws.data(), sh[i].wmask.data(),
                           sr.cb_count, sh[i].cbs.data(),
                           sr.signal_sem_count, sh[i].ss.data()};
            }
            if (d && d->queues[q_id]) {
                uint64_t t0 = now_ns();
                VkFence f = fence_id ? d->fences[fence_id] : VK_NULL_HANDLE;
                VkResult vr = d->QueueSubmit(d->queues[q_id], sub_n, subs.data(), f);
                c.stat_submit_driver_ns += now_ns() - t0;
                if (vr != VK_SUCCESS) LOGW("vkQueueSubmit failed: %d", vr);
                if (f && fence_gen && d->fence_slots.count(fence_id)) {
                    uint32_t fslot = d->fence_slots[fence_id];
                    if (fslot < 1024u) {
                        if (d->GetFenceStatus(d->vk, f) == VK_SUCCESS) {
                            c.completed_fence_gens[fence_id] = fence_gen;
                            c.set_fence_slot(fslot, fence_gen);
                        } else {
                            c.active_fences.push_back({d->vk, d->GetFenceStatus, f, fence_id, fslot, fence_gen, now_ns()});
                        }
                    }
                }
                const uint64_t poll_t0 = now_ns();
                c.poll_active_fences();
                c.stat_submit_poll_ns += now_ns() - poll_t0;
                c.stat_submits++;
                c.stat_submit_ns += now_ns() - t0;
            }
            return true;
        }

        case HWVK_OP_CREATE_SWAPCHAIN:
            return handle_create_swapchain(c, hdr, payload, len);
        case HWVK_OP_DESTROY_SWAPCHAIN: {
            Reader r(payload, len); uint32_t dev_id, sid;
            if (r.read(dev_id) && r.read(sid)) if (Dev* d = c.find_dev(dev_id)) {
                c.drain_swapchain_presents(dev_id, sid);
                auto it = d->swaps.find(sid);
                if (it != d->swaps.end()) { d->destroy_swapchain(it->second.get()); d->swaps.erase(it); }
            }
            return true;
        }
        case HWVK_OP_QUEUE_PRESENT:
            return handle_queue_present(c, payload, len);

        default:
            LOGW("unknown HwVk op 0x%x", hdr.op);
            if (!(hdr.flags & HWVK_NO_REPLY)) return c.send_result(hdr.op, hdr.seq, VK_ERROR_FEATURE_NOT_PRESENT);
            return true;
    }
}

}  // namespace

extern "C" __attribute__((visibility("default")))
void hwvk_serve(void* chan, uint32_t slot, uint32_t generation, const uint8_t* first, size_t first_len) {
#ifdef __ANDROID__
    pthread_setname_np(pthread_self(), "hwvk-submit");
#endif
    bool tight_slack = true;  // the host starts this thread with exact sleeps
    Chan c;
    c.chan = chan;
    c.slot = slot;
    c.gen = generation;

    std::vector<uint8_t> buf;
    bool have_first = (first && first_len >= sizeof(hwvk_msg));

    for (;;) {
        hwvk_msg hdr{};
        if (have_first) {
            memcpy(&hdr, first, sizeof(hdr));
            if (hdr.magic != HWVK_MAGIC || hdr.size < first_len || hdr.size > HWVK_MAX_MSG) {
                LOGW("channel %u bad first msg magic=0x%x size=%u", slot, hdr.magic, hdr.size);
                break;
            }
            buf.resize(hdr.size - sizeof(hdr));
            size_t pref = first_len - sizeof(hdr);
            if (pref) memcpy(buf.data(), first + sizeof(hdr), pref);
            size_t rem = hdr.size - first_len;
            if (rem && !hwgpu_read_all(chan, generation, 0, buf.data() + pref, rem)) break;
            have_first = false;
        } else {
            /* Poll active fences while waiting for the next ring message so the 4 KB shared fence page
             * updates within microseconds of GPU completion even when the ring is idle. */
            struct hwgpu_ctl* ctl = hwgpu_chan_ctl(chan);
            uint8_t* dst = reinterpret_cast<uint8_t*>(&hdr);
            size_t got = 0;
            uint32_t misses = 0;
            bool alive = true;
            while (got < sizeof(hdr)) {
                if (!hwgpu_alive(ctl, generation)) { alive = false; break; }
                size_t n = hwgpu_read_some(hwgpu_tx(chan), HWGPU_TX_BYTES, &ctl->tx_head, &ctl->tx_tail, dst + got, sizeof(hdr) - got);
                if (n) {
                    got += n; misses = 0;
#ifdef __ANDROID__
                    if (!tight_slack) { prctl(PR_SET_TIMERSLACK, 1); tight_slack = true; }
#endif
                    continue;
                }
                if (!c.active_fences.empty()) c.poll_active_fences();
                c.poll_pending_presents();
                /* While a Vulkan submission is in flight, the guest may be polling the shared
                 * fence page instead of sending WAIT_FOR_FENCES. Do not let the generic idle
                 * backoff stretch this completion notification to several milliseconds: that
                 * turns an asynchronous frame into a guest/host ring round-trip. Keep the short
                 * poll only until the active fence and its queued present have drained. */
                if (!c.active_fences.empty() || !c.pending_presents.empty()) {
                    misses = 0;
                    hwgpu_pause(5);
                    continue;
                }
#ifdef __ANDROID__
                /* A quiet channel sleeps loosely, like the serve loop, so it does not keep a core awake. */
                if (misses >= 250 && tight_slack) { prctl(PR_SET_TIMERSLACK, 1000000); tight_slack = false; }
#endif
                hwgpu_backoff(&misses);
            }
            if (!alive) break;
            if (hdr.magic != HWVK_MAGIC || hdr.size < sizeof(hdr) || hdr.size > HWVK_MAX_MSG) {
                LOGW("channel %u bad msg magic=0x%x size=%u op=0x%x", slot, hdr.magic, hdr.size, hdr.op);
                break;
            }
            buf.resize(hdr.size - sizeof(hdr));
            if (!buf.empty() && !hwgpu_read_all(chan, generation, 0, buf.data(), buf.size())) break;
        }

        if (!dispatch(c, hdr, buf.data(), buf.size())) {
            LOGW("channel %u dispatch failed on op=0x%x", slot, hdr.op);
            break;
        }
        c.poll_pending_presents();
    }
    LOGI("channel %u closed: submits=%llu(%.1fms total %.1fms driver %.1fms poll) presents=%llu(%.1fms submit %.1fms imagewait %.1fms total) fences=%llu(%.1fms) active_fences=%llu(%.1fms %.1fus avg) mem_wr=%llu(%lluKB) mem_rd=%llu(%lluKB %.1fms)",
         slot, (unsigned long long)c.stat_submits, c.stat_submit_ns / 1e6,
         c.stat_submit_driver_ns / 1e6, c.stat_submit_poll_ns / 1e6,
         (unsigned long long)c.stat_presents, c.stat_present_submit_ns / 1e6,
         c.stat_present_wait_ns / 1e6, c.stat_present_ns / 1e6,
         (unsigned long long)c.stat_fences, c.stat_fence_ns / 1e6,
         (unsigned long long)c.stat_active_fence_count, c.stat_active_fence_ns / 1e6,
         c.stat_active_fence_count ? (double(c.stat_active_fence_ns) / double(c.stat_active_fence_count)) / 1000.0 : 0.0,
         (unsigned long long)c.stat_mem_wr, (unsigned long long)(c.stat_mem_wr_bytes >> 10),
         (unsigned long long)c.stat_mem_rd, (unsigned long long)(c.stat_mem_rd_bytes >> 10),
         c.stat_mem_rd_ns / 1e6);
}
