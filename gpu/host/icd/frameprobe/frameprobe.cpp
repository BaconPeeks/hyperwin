// frameprobe: an offscreen Vulkan frame with the shape of a measured game menu, for the phone's shell with Windows
// and the app closed. TEST ONLY. The shaders are synthetic stand-ins sized from draw-weighted counts of the two
// games' shaders (vkreplay with VKREPLAY_STATS=1); none of the games' code or data is in here.
//
//   frameprobe <driver or wrapper.so> <borderlands|stickman> <mode> [options]
// modes (float rules of both stages; NoContraction stays where the shader has it):
//   strict   SignedZeroInfNanPreserve + DenormPreserve execution modes
//   default  none: what both games ship
//   ftz      DenormFlushToZero
//   medium   mediump fragment shader (RelaxedPrecision); neither game asks for it
// options:
//   --frames N      measured frames (default 200, after 30 unmeasured)
//   --cpu-ms X      processor time the program spends between frames (busy), as the Windows side does
//   --inflight N    1: wait for each frame before the next, as the D3D11 path's FINISH does (default); 2: overlap
//   --coverage F    part of the target each draw covers (default per game, the same for every mode)
//   --ppm FILE      save the last frame's final colour target
// one factor at a time, from the measured shape (anything not given stays as measured):
//   --passes N --submits N --barriers N --binds N
//   --colour-load all|none   every colour pass loads, or every one clears
//   --barrier-scope narrow   the change-of-target barriers name only what they need (colour output <-> fragment
//                            reads) instead of all commands against all commands
//   --depth-store all|none   every depth pass stores, or none does
// mode fp16: the fragment shader's colour arithmetic in 16-bit floats (needs shaderFloat16)
// thread placement, applied when the measured frames start (all threads exist by then):
//   --pin-self CPU     the submitting thread may run only on that core
//   --pin-others MASK  every other thread of the process (the driver's) may run only on those cores (hex)
//   --holder CPU       one more thread spins on that core, to hold its cluster's clock up
//   --sample 1         every 20 ms: each cluster's clock, the GPU's, and the core the submitting thread is on
//
// What it does not model: Windows, the Direct3D runtime, our driver, the ring, the phone's D3D9 batch and present
// decoding, DXVK's own threads and pipeline compiles during play, block-compressed textures, or either game's shaders.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <thread>
#include <string>
#include <vector>

#include "shaders.h"

#define GLOBAL_FNS(X) X(vkCreateInstance)
#define INSTANCE_FNS(X) \
    X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceProperties2) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define DEVICE_FNS(X) \
    X(vkGetDeviceQueue) X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) \
    X(vkCreateSampler) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateShaderModule) X(vkCreateRenderPass) \
    X(vkCreateFramebuffer) X(vkCreateGraphicsPipelines) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdPipelineBarrier) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdSetViewport) \
    X(vkCmdSetScissor) X(vkCmdDraw) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdResetQueryPool) \
    X(vkCmdWriteTimestamp) X(vkCreateQueryPool) X(vkGetQueryPoolResults) X(vkCreateFence) X(vkResetFences) \
    X(vkWaitForFences) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage)

#define DECLARE(n) static PFN_##n n;
GLOBAL_FNS(DECLARE) INSTANCE_FNS(DECLARE) DEVICE_FNS(DECLARE)

#define OK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { printf("FAIL %s: %d (line %d)\n", #call, int(r_), __LINE__); exit(1); } } while (0)

// Counts per frame measured on 2026-11-28 (state-0928/results.md, Run A).
struct Workload {
    const char* name;
    int draws, passes, barriers, submits;
    int colour_passes, colour_clears;   // the other passes have depth only
    int depth_passes, depth_clears, depth_stores;
    int pipeline_binds, vertices;
    float coverage;                     // of the target, per draw: chosen to give a GPU time of the measured order
};
static const Workload kWorkloads[] = {
    {"borderlands", 746, 32, 22, 10, 23, 5, 19, 5, 18, 238, 1536, 0.0060f},
    {"stickman", 169, 67, 61, 11, 67, 18, 19, 5, 19, 121, 744, 0.060f},
};

constexpr uint32_t W = 848, H = 480, TARGETS = 3, TEXTURES = 8, TEX = 256;

static double now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return double(t.tv_sec) * 1e3 + double(t.tv_nsec) / 1e6;
}

static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mem_props;

static VkDeviceMemory allocate(const VkMemoryRequirements& need, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++)
        if ((need.memoryTypeBits >> i & 1) && (mem_props.memoryTypes[i].propertyFlags & want) == want) {
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, need.size, i};
            VkDeviceMemory m;
            OK(vkAllocateMemory(dev, &ai, nullptr, &m));
            return m;
        }
    printf("FAIL no memory type\n");
    exit(1);
}

struct Image { VkImage image; VkImageView view; };
static Image make_image(VkFormat format, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = format; ci.extent = {w, h, 1}; ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = usage;
    Image out;
    OK(vkCreateImage(dev, &ci, nullptr, &out.image));
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(dev, out.image, &need);
    OK(vkBindImageMemory(dev, out.image, allocate(need, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = format; vi.subresourceRange = {aspect, 0, 1, 0, 1};
    OK(vkCreateImageView(dev, &vi, nullptr, &out.view));
    return out;
}

static VkBuffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, void** map) {
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size; ci.usage = usage;
    VkBuffer b;
    OK(vkCreateBuffer(dev, &ci, nullptr, &b));
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(dev, b, &need);
    VkDeviceMemory m = allocate(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    OK(vkBindBufferMemory(dev, b, m, 0));
    OK(vkMapMemory(dev, m, 0, size, 0, map));
    return b;
}

// The same two transitions as the pair in the frame, with only the stages and accesses a sampled target needs.
static void narrow_barrier(VkCommandBuffer cb, VkImage image, bool to_read) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = to_read ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0;
    b.dstAccessMask = to_read ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.oldLayout = to_read ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.newLayout = to_read ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.image = image; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    vkCmdPipelineBarrier(cb, to_read ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         to_read ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
}

static void barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to; b.image = image; b.subresourceRange = {aspect, 0, 1, 0, 1};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// Adds float-controls execution modes (32-bit) to a module's entry point, with the capabilities and extension.
static std::vector<uint32_t> with_modes(const uint32_t* code, size_t words, const std::vector<std::pair<uint32_t, uint32_t>>& modes) {
    std::vector<uint32_t> in(code, code + words), out(in.begin(), in.begin() + 5);
    if (modes.empty()) return in;
    uint32_t entry = 0;
    size_t after_entry = 0;
    for (size_t i = 5; i < in.size(); i += in[i] >> 16) {
        const uint32_t op = in[i] & 0xffff;
        if (op == 15) entry = in[i + 2];
        if (op == 15 || op == 16) after_entry = i + (in[i] >> 16);
    }
    for (const auto& m : modes) out.insert(out.end(), {2u << 16 | 17u, m.first});  // OpCapability
    const char name[] = "SPV_KHR_float_controls";
    const uint32_t n = uint32_t(sizeof name + 3) / 4;
    std::vector<uint32_t> ext(n, 0);
    memcpy(ext.data(), name, sizeof name);
    bool extension_added = false;
    for (size_t i = 5; i < in.size(); i += in[i] >> 16) {
        const uint32_t op = in[i] & 0xffff;
        if (!extension_added && op != 17) {
            out.push_back((n + 1) << 16 | 10u);  // OpExtension
            out.insert(out.end(), ext.begin(), ext.end());
            extension_added = true;
        }
        if (i == after_entry)
            for (const auto& m : modes) out.insert(out.end(), {4u << 16 | 16u, entry, m.second, 32u});  // OpExecutionMode
        out.insert(out.end(), in.begin() + long(i), in.begin() + long(i + (in[i] >> 16)));
    }
    return out;
}

static bool set_affinity(pid_t tid, uint64_t mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 64; i++)
        if (mask >> i & 1) CPU_SET(i, &set);
    return sched_setaffinity(tid, sizeof set, &set) == 0;
}

static std::string read_line(const char* path) {
    char b[512] = "";
    if (FILE* f = fopen(path, "r")) {
        if (!fgets(b, sizeof b, f)) b[0] = 0;
        fclose(f);
    }
    b[strcspn(b, "\n")] = 0;
    return b;
}

// What the clocks did while the frames were measured.
struct Samples {
    std::atomic<bool> stop{false};
    std::vector<double> cpu0, cpu4, cpu6, gpu;  // MHz
    long on[8] = {};                            // samples with the submitting thread on core n
    long n = 0;
    void run(pid_t main_tid) {
        auto mhz = [](const char* path) { return atof(read_line(path).c_str()) / 1000.0; };
        char stat_path[64];
        snprintf(stat_path, sizeof stat_path, "/proc/self/task/%d/stat", main_tid);
        while (!stop.load()) {
            cpu0.push_back(mhz("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq"));
            cpu4.push_back(mhz("/sys/devices/system/cpu/cpu4/cpufreq/scaling_cur_freq"));
            cpu6.push_back(mhz("/sys/devices/system/cpu/cpu6/cpufreq/scaling_cur_freq"));
            gpu.push_back(mhz("/sys/devices/platform/1c500000.mali/cur_freq"));
            const std::string st = read_line(stat_path);
            const size_t close = st.rfind(')');
            if (close != std::string::npos) {  // field 39, the processor; field 3 follows the name
                int field = 3;
                size_t i = close + 2;
                while (field < 39 && i < st.size()) field += st[i++] == ' ';
                const int core = atoi(st.c_str() + i);
                if (core >= 0 && core < 8) on[core]++;
            }
            n++;
            usleep(20000);
        }
    }
};

struct Pass {
    bool colour, colour_clear, depth, depth_clear, depth_store;
    int target, draws;
};

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 4) { printf("usage: frameprobe <driver.so> <borderlands|stickman> <strict|default|ftz|medium> [options]\n"); return 2; }
    const Workload* w = nullptr;
    for (const Workload& k : kWorkloads) if (!strcmp(argv[2], k.name)) w = &k;
    const std::string mode = argv[3];
    if (!w || (mode != "strict" && mode != "default" && mode != "ftz" && mode != "medium" && mode != "fp16")) { printf("FAIL unknown workload or mode\n"); return 2; }
    Workload shape = *w;
    int new_passes = 0, new_submits = 0, new_barriers = -1, new_binds = 0;
    std::string colour_load, depth_store;
    bool narrow = false;
    int frames = 200, inflight = 1;
    double cpu_ms = 0;
    float coverage = w->coverage;
    const char* ppm = nullptr;
    int pin_self = -1, holder_cpu = -1;
    uint64_t pin_others = 0;
    bool sample = false;
    for (int i = 4; i + 1 < argc; i += 2) {
        const std::string o = argv[i];
        if (o == "--frames") frames = atoi(argv[i + 1]);
        else if (o == "--cpu-ms") cpu_ms = atof(argv[i + 1]);
        else if (o == "--inflight") inflight = atoi(argv[i + 1]) == 2 ? 2 : 1;
        else if (o == "--coverage") coverage = float(atof(argv[i + 1]));
        else if (o == "--ppm") ppm = argv[i + 1];
        else if (o == "--pin-self") pin_self = atoi(argv[i + 1]);
        else if (o == "--pin-others") pin_others = strtoull(argv[i + 1], nullptr, 16);
        else if (o == "--holder") holder_cpu = atoi(argv[i + 1]);
        else if (o == "--sample") sample = atoi(argv[i + 1]) != 0;
        else if (o == "--passes") new_passes = atoi(argv[i + 1]);
        else if (o == "--submits") new_submits = atoi(argv[i + 1]);
        else if (o == "--barriers") new_barriers = atoi(argv[i + 1]);
        else if (o == "--binds") new_binds = atoi(argv[i + 1]);
        else if (o == "--colour-load") colour_load = argv[i + 1];
        else if (o == "--barrier-scope") narrow = std::string(argv[i + 1]) == "narrow";
        else if (o == "--depth-store") depth_store = argv[i + 1];
    }

    if (new_passes > 0) {
        const double k = double(new_passes) / shape.passes;
        auto scale = [&](int v) { return std::max(1, int(v * k + 0.5)); };
        shape.colour_passes = std::min(new_passes, scale(shape.colour_passes));
        shape.colour_clears = std::min(shape.colour_passes, scale(shape.colour_clears));
        shape.depth_passes = std::max(new_passes - shape.colour_passes, std::min(new_passes, scale(shape.depth_passes)));
        shape.depth_clears = std::min(shape.depth_passes, scale(shape.depth_clears));
        shape.depth_stores = std::min(shape.depth_passes, scale(shape.depth_stores));
        shape.pipeline_binds = std::max(new_passes, shape.pipeline_binds);
        shape.passes = new_passes;
    }
    if (new_submits > 0) shape.submits = new_submits;
    if (new_barriers >= 0) shape.barriers = new_barriers;
    if (new_binds > 0) shape.pipeline_binds = new_binds;
    shape.submits = std::min(shape.submits, shape.passes);
    shape.pipeline_binds = std::min(std::max(shape.pipeline_binds, shape.passes), shape.draws);
    w = &shape;

    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printf("FAIL dlopen %s\n", dlerror()); return 1; }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!gipa) gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
    if (!gipa) { printf("FAIL no vkGetInstanceProcAddr\n"); return 1; }
#define LOAD_G(n) n = reinterpret_cast<PFN_##n>(gipa(VK_NULL_HANDLE, #n));
    GLOBAL_FNS(LOAD_G)
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "frameprobe"; app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance instance;
    OK(vkCreateInstance(&ici, nullptr, &instance));
#define LOAD_I(n) n = reinterpret_cast<PFN_##n>(gipa(instance, #n));
    INSTANCE_FNS(LOAD_I)
    uint32_t count = 1;
    VkPhysicalDevice gpu;
    vkEnumeratePhysicalDevices(instance, &count, &gpu);
    VkPhysicalDeviceFloatControlsProperties fc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &fc};
    vkGetPhysicalDeviceProperties2(gpu, &props);
    vkGetPhysicalDeviceMemoryProperties(gpu, &mem_props);
    uint32_t nf = 16, family = 0;
    VkQueueFamilyProperties fams[16];
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &nf, fams);
    while (family < nf && !(fams[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;

    printf("device float controls, 32-bit: signed-zero/inf/nan preserve %u, denorm preserve %u, denorm flush %u\n",
           fc.shaderSignedZeroInfNanPreserveFloat32, fc.shaderDenormPreserveFloat32, fc.shaderDenormFlushToZeroFloat32);
    std::vector<std::pair<uint32_t, uint32_t>> modes;  // capability, execution mode
    if (mode == "strict") {
        if (fc.shaderSignedZeroInfNanPreserveFloat32) modes.push_back({4466, 4461});
        if (fc.shaderDenormPreserveFloat32) modes.push_back({4464, 4459});
    } else if (mode == "ftz" && fc.shaderDenormFlushToZeroFloat32) modes.push_back({4465, 4460});
    if ((mode == "strict" || mode == "ftz") && modes.empty()) { printf("SKIP %s: the device offers none of these modes\n", mode.c_str()); return 0; }

    const float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &prio};
    const char* dext[2] = {"VK_KHR_shader_float_controls", "VK_KHR_shader_float16_int8"};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci; dci.enabledExtensionCount = mode == "fp16" ? 2 : 1; dci.ppEnabledExtensionNames = dext;
    VkPhysicalDeviceShaderFloat16Int8Features f16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    f16.shaderFloat16 = VK_TRUE;
    if (mode == "fp16") dci.pNext = &f16;
    OK(vkCreateDevice(gpu, &dci, nullptr, &dev));
#define LOAD_D(n) n = reinterpret_cast<PFN_##n>(vkGetDeviceProcAddr(dev, #n));
    DEVICE_FNS(LOAD_D)
    vkGetDeviceQueue(dev, family, 0, &queue);

    // ---- images ----
    const VkFormat colour_format = VK_FORMAT_R8G8B8A8_UNORM, depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
    const VkImageAspectFlags ds = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    // Each frame in flight draws into images of its own, so two frames in flight share nothing they write.
    Image target[2][TARGETS], depth[2], shadow[2], tex[TEXTURES];
    for (int f = 0; f < 2; f++) {
        for (auto& t : target[f])
            t = make_image(colour_format, W, H, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        depth[f] = make_image(depth_format, W, H, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, ds);
        shadow[f] = make_image(depth_format, 1024, 1024, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, ds);
    }
    for (auto& t : tex) t = make_image(colour_format, TEX, TEX, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    VkCommandPool pool;
    OK(vkCreateCommandPool(dev, &pci, nullptr, &pool));
    auto new_cb = [&] {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkCommandBuffer cb;
        OK(vkAllocateCommandBuffers(dev, &ai, &cb));
        return cb;
    };
    VkCommandBuffer once = new_cb();
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    auto run_once = [&](auto&& record) {
        OK(vkBeginCommandBuffer(once, &begin));
        record(once);
        OK(vkEndCommandBuffer(once));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &once;
        OK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        OK(vkQueueWaitIdle(queue));
    };

    uint8_t* staging_map;
    VkBuffer staging = make_buffer(VkDeviceSize(TEX) * TEX * 4 * TEXTURES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, reinterpret_cast<void**>(&staging_map));
    for (uint32_t t = 0; t < TEXTURES; t++)
        for (uint32_t y = 0; y < TEX; y++)
            for (uint32_t x = 0; x < TEX; x++) {
                uint8_t* p = staging_map + (size_t(t) * TEX * TEX + y * TEX + x) * 4;
                p[0] = uint8_t((x * (t + 1)) ^ y); p[1] = uint8_t(((y + 13 * t) * 3) ^ (x >> 2)); p[2] = uint8_t(40 * t + ((x * y) >> 8)); p[3] = uint8_t(64 + ((x ^ y) & 191));
            }
    run_once([&](VkCommandBuffer cb) {
        for (uint32_t t = 0; t < TEXTURES; t++) {
            barrier(cb, tex[t].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy r{};
            r.bufferOffset = VkDeviceSize(t) * TEX * TEX * 4; r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; r.imageExtent = {TEX, TEX, 1};
            vkCmdCopyBufferToImage(cb, staging, tex[t].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            barrier(cb, tex[t].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        // Known contents from the start: a LOAD of an image never written reads whatever the memory held.
        const VkClearColorValue black{};
        const VkClearDepthStencilValue far{1.0f, 0};
        const VkImageSubresourceRange c{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, z{ds, 0, 1, 0, 1};
        for (int fi = 0; fi < 2; fi++)
        for (auto& t : target[fi]) {
            barrier(cb, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdClearColorImage(cb, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &c);
            barrier(cb, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
        for (Image* d : {&depth[0], &shadow[0], &depth[1], &shadow[1]}) {
            barrier(cb, d->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ds);
            vkCmdClearDepthStencilImage(cb, d->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &z);
            barrier(cb, d->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, ds);
        }
    });

    // ---- descriptors: a per-draw uniform block (dynamic offset) and eight textures ----
    constexpr VkDeviceSize kStride = 256;
    uint8_t* ubo_map;
    VkBuffer ubo = make_buffer(kStride * VkDeviceSize(w->draws), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, reinterpret_cast<void**>(&ubo_map));
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    VkSampler sampler;
    OK(vkCreateSampler(dev, &sci, nullptr, &sampler));
    VkDescriptorSetLayoutBinding binds[2] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, TEXTURES, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, binds};
    VkDescriptorSetLayout set_layout;
    OK(vkCreateDescriptorSetLayout(dev, &lci, nullptr, &set_layout));
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set_layout, 0, nullptr};
    VkPipelineLayout layout;
    OK(vkCreatePipelineLayout(dev, &plci, nullptr, &layout));
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, TEXTURES}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, sizes};
    VkDescriptorPool dpool;
    OK(vkCreateDescriptorPool(dev, &dpci, nullptr, &dpool));
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dpool, 1, &set_layout};
    VkDescriptorSet set;
    OK(vkAllocateDescriptorSets(dev, &dsai, &set));
    VkDescriptorBufferInfo bi{ubo, 0, kStride};
    VkDescriptorImageInfo ii[TEXTURES];
    for (uint32_t t = 0; t < TEXTURES; t++) ii[t] = {sampler, tex[t].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    writes[0].dstSet = writes[1].dstSet = set;
    writes[0].descriptorCount = 1; writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; writes[0].pBufferInfo = &bi;
    writes[1].dstBinding = 1; writes[1].descriptorCount = TEXTURES; writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[1].pImageInfo = ii;
    vkUpdateDescriptorSets(dev, 2, writes, 0, nullptr);

    // ---- the frame's passes, from the measured counts ----
    std::vector<Pass> passes(size_t(w->passes));
    {
        const int depth_only = w->passes - w->colour_passes;
        const int switches = w->barriers / 2;  // each change of colour target is two barriers
        uint32_t used_targets = 0;
        bool used_depth = false, used_shadow = false;
        int colour_seen = 0, depth_seen = 0, clears = 0, depth_clears = 0, stores = 0, target_now = 0, changes = 0;
        for (int p = 0; p < w->passes; p++) {
            Pass& q = passes[size_t(p)];
            q.colour = !(depth_only && p < depth_only * 2 && (p & 1));  // depth-only passes early and between, as shadow maps
            if (q.colour) {
                if (colour_seen && changes < switches && (colour_seen + 1) * switches / w->colour_passes > changes) { target_now = (target_now + 1) % TARGETS; changes++; }
                q.target = target_now;
                // A target's first pass of the frame clears it, so a frame's picture does not depend on the one before;
                // the rest of the measured clears are spread over the other passes.
                const bool first_use = !(used_targets >> q.target & 1u);
                used_targets |= 1u << q.target;
                q.colour_clear = first_use || (clears < w->colour_clears - int(TARGETS) + 1 &&
                                               colour_seen % std::max(1, w->colour_passes / w->colour_clears) == 0);
                clears += q.colour_clear;
                colour_seen++;
            }
            const int colour_with_depth = w->depth_passes - depth_only;
            q.depth = !q.colour || (colour_with_depth > 0 && depth_seen < colour_with_depth && p % std::max(1, w->colour_passes / std::max(1, colour_with_depth)) == 0);
            if (q.depth) {
                if (q.colour) depth_seen++;
                bool& used = q.colour ? used_depth : used_shadow;
                q.depth_clear = !used || depth_clears < w->depth_clears - 1;
                used = true;
                depth_clears += q.depth_clear;
                q.depth_store = stores < w->depth_stores;
                stores += q.depth_store;
            }
            q.draws = w->draws / w->passes + (p < w->draws % w->passes);
        }
    }

    for (Pass& q : passes) {
        if (q.colour && colour_load == "all") q.colour_clear = false;
        if (q.colour && colour_load == "none") q.colour_clear = true;
        if (q.depth && depth_store == "all") q.depth_store = true;
        if (q.depth && depth_store == "none") q.depth_store = false;
    }
    int n_load = 0, n_store = 0;
    for (const Pass& q : passes) { n_load += q.colour && !q.colour_clear; n_store += q.depth && q.depth_store; }
    printf("SHAPE passes=%d colour_loads=%d depth_stores=%d submits=%d barriers=%d binds=%d\n", w->passes, n_load, n_store, w->submits,
           w->barriers, w->pipeline_binds);

    auto make_pass = [&](const Pass& q) {
        VkAttachmentDescription a[2] = {};
        VkAttachmentReference cref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dref{q.colour ? 1u : 0u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        uint32_t n = 0;
        if (q.colour) {
            a[n].format = colour_format; a[n].samples = VK_SAMPLE_COUNT_1_BIT;
            a[n].loadOp = q.colour_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD; a[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            a[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            a[n].initialLayout = a[n].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; n++;
        }
        if (q.depth) {
            a[n].format = depth_format; a[n].samples = VK_SAMPLE_COUNT_1_BIT;
            a[n].loadOp = a[n].stencilLoadOp = q.depth_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            a[n].storeOp = a[n].stencilStoreOp = q.depth_store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            a[n].initialLayout = a[n].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; n++;
        }
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = q.colour ? 1 : 0; sub.pColorAttachments = q.colour ? &cref : nullptr;
        sub.pDepthStencilAttachment = q.depth ? &dref : nullptr;
        VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        ci.attachmentCount = n; ci.pAttachments = a; ci.subpassCount = 1; ci.pSubpasses = &sub;
        // Passes follow each other on the same images: this pass waits for the writes before it. Not one of the
        // counted barriers; a render pass states it here.
        const VkPipelineStageFlags writes = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        const VkSubpassDependency dep{VK_SUBPASS_EXTERNAL, 0, writes, writes,
                                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0};
        ci.dependencyCount = 1; ci.pDependencies = &dep;
        VkRenderPass rp;
        OK(vkCreateRenderPass(dev, &ci, nullptr, &rp));
        return rp;
    };

    // ---- shaders and pipelines ----
    const bool bl = !strcmp(w->name, "borderlands");
    auto module = [&](const uint32_t* code, size_t bytes) {
        std::vector<uint32_t> words = with_modes(code, bytes / 4, modes);
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, words.size() * 4, words.data()};
        VkShaderModule m;
        OK(vkCreateShaderModule(dev, &ci, nullptr, &m));
        return m;
    };
    const VkShaderModule vs = bl ? module(bl_vert, sizeof bl_vert) : module(st_vert, sizeof st_vert);
    const VkShaderModule fs = mode == "fp16" ? (bl ? module(bl_fp16_frag, sizeof bl_fp16_frag) : module(st_fp16_frag, sizeof st_fp16_frag))
                              : mode == "medium" ? (bl ? module(bl_medium_frag, sizeof bl_medium_frag) : module(st_medium_frag, sizeof st_medium_frag))
                                               : (bl ? module(bl_frag, sizeof bl_frag) : module(st_frag, sizeof st_frag));
    auto make_pipeline = [&](VkRenderPass rp, const Pass& q, bool blend) {
        VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dss.depthTestEnable = q.depth; dss.depthWriteEnable = q.depth && !blend; dss.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        VkPipelineColorBlendAttachmentState att{};
        att.blendEnable = blend; att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        att.colorBlendOp = att.alphaBlendOp = VK_BLEND_OP_ADD; att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; att.colorWriteMask = 0xf;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = q.colour ? 1 : 0; cb.pAttachments = &att;
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dyn};
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = q.colour ? 2 : 1; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
        ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &dss; ci.pColorBlendState = &cb;
        ci.pDynamicState = &dy; ci.layout = layout; ci.renderPass = rp;
        VkPipeline p;
        OK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
        return p;
    };

    struct Built { VkRenderPass rp; VkFramebuffer fb[2]; VkPipeline pipe[2]; uint32_t w, h; };
    std::vector<Built> built;
    const double compile_start = now_ms();
    for (const Pass& q : passes) {
        Built b{};
        b.rp = make_pass(q);
        b.w = q.colour ? W : 1024; b.h = q.colour ? H : 1024;
        for (int f = 0; f < 2; f++) {
            VkImageView views[2];
            uint32_t n = 0;
            if (q.colour) views[n++] = target[f][q.target].view;
            if (q.depth) views[n++] = q.colour ? depth[f].view : shadow[f].view;
            VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, b.rp, n, views, b.w, b.h, 1};
            OK(vkCreateFramebuffer(dev, &fci, nullptr, &b.fb[f]));
        }
        for (int k = 0; k < 2; k++) b.pipe[k] = make_pipeline(b.rp, q, k == 1);
        built.push_back(b);
    }
    const double compile_ms = now_ms() - compile_start;

    // Each draw's block: where it lands, its depth and which textures it leads with. The same in every mode and frame.
    uint32_t seed = 7;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return float(seed >> 8) / float(1u << 24); };
    const float side = __builtin_sqrtf(coverage) * 2.0f;
    for (int d = 0; d < w->draws; d++) {
        float block[16] = {side * (0.5f + rnd()), side * (0.5f + rnd()), rnd() * 1.8f - 0.9f, rnd() * 1.8f - 0.9f,
                           0.95f - 0.9f * float(d) / float(w->draws), rnd() * 6.28f, 0.3f + rnd(), 0.3f + rnd(),
                           rnd(), rnd(), rnd(), 0.6f + 0.4f * rnd(), 1.0f + rnd(), rnd(), rnd(), rnd()};
        memcpy(ubo_map + size_t(d) * kStride, block, sizeof block);
    }

    // ---- frames ----
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP; qpci.queryCount = 2;
    struct Slot { std::vector<VkCommandBuffer> cbs; VkFence fence; VkQueryPool q; bool used = false; } slot[2];
    for (auto& s : slot) {
        for (int i = 0; i < w->submits; i++) s.cbs.push_back(new_cb());
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        OK(vkCreateFence(dev, &fci, nullptr, &s.fence));
        OK(vkCreateQueryPool(dev, &qpci, nullptr, &s.q));
    }
    std::vector<double> t_record, t_submit, t_gpu, t_wait, t_frame;
    uint64_t n_draws = 0, n_passes = 0, n_barriers = 0, n_submits = 0, n_binds = 0;
    // Pipeline binds: one at each pass's first draw, and the rest of the measured number spread over the other draws.
    std::vector<char> rebind(size_t(w->draws), 0);
    {
        const int extra = w->pipeline_binds - w->passes, other = w->draws - w->passes;
        int draw = 0, seen = 0, done = 0;
        for (const Pass& q : passes)
            for (int k = 0; k < q.draws; k++, draw++) {
                if (!k) continue;
                if ((++seen) * extra / other > done) { rebind[size_t(draw)] = 1; done++; }
            }
    }
    const int warmup = 30, total = warmup + frames;
    int last_target = 0, last_slot = 0;
    auto collect = [&](Slot& s, bool measured) {
        const double t0 = now_ms();
        OK(vkWaitForFences(dev, 1, &s.fence, VK_TRUE, 5000000000ull));
        const double waited = now_ms() - t0;
        uint64_t ts[2];
        OK(vkGetQueryPoolResults(dev, s.q, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        if (measured) {
            t_wait.push_back(waited);
            t_gpu.push_back(double(ts[1] - ts[0]) * double(props.properties.limits.timestampPeriod) / 1e6);
        }
        OK(vkResetFences(dev, 1, &s.fence));
        s.used = false;
    };
    // ---- thread placement and the clock watcher ----
    const pid_t self = pid_t(syscall(SYS_gettid));
    Samples samples;
    std::thread watcher, holder;
    std::atomic<bool> holder_stop{false};
    std::atomic<pid_t> holder_tid{0}, watcher_tid{0};
    auto place = [&] {
        if (holder_cpu >= 0) {
            holder = std::thread([&] {
                holder_tid = pid_t(syscall(SYS_gettid));
                pthread_setname_np(pthread_self(), "probe-holder");
                set_affinity(0, 1ull << holder_cpu);
                volatile uint64_t x = 0;
                while (!holder_stop.load(std::memory_order_relaxed)) x = x + 1;
            });
            while (!holder_tid) sched_yield();
        }
        if (sample) {
            watcher = std::thread([&] { watcher_tid = pid_t(syscall(SYS_gettid)); pthread_setname_np(pthread_self(), "probe-watch"); samples.run(self); });
            while (!watcher_tid) sched_yield();
        }
        std::string others;
        int moved = 0, refused = 0;
        if (DIR* d = opendir("/proc/self/task")) {
            while (dirent* e = readdir(d)) {
                const pid_t tid = pid_t(atoi(e->d_name));
                if (tid <= 0 || tid == self || tid == holder_tid || tid == watcher_tid) continue;
                char path[64];
                snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
                others += " " + read_line(path);
                if (pin_others) set_affinity(tid, pin_others) ? moved++ : refused++;
            }
            closedir(d);
        }
        if (pin_self >= 0 && !set_affinity(0, 1ull << pin_self)) printf("FAIL pin-self %d refused\n", pin_self);
        printf("PLACEMENT self=%d others=%llx (%d moved, %d refused) holder=%d | other threads:%s\n", pin_self,
               (unsigned long long)pin_others, moved, refused, holder_cpu, others.c_str());
    };
    double frame_start = now_ms();
    for (int f = 0; f < total; f++) {
        const bool measured = f >= warmup;
        if (f == warmup) { place(); usleep(200000); frame_start = now_ms(); }
        if (cpu_ms > 0) { const double until = now_ms() + cpu_ms; while (now_ms() < until) {} }
        Slot& s = slot[f % inflight];
        if (s.used) collect(s, measured);
        const double r0 = now_ms();
        const int fi = f % inflight;
        int draw = 0, binds_done = 0, current = passes[0].target, barriers_done = 0, variant = 0;
        for (int c = 0; c < w->submits; c++) {
            VkCommandBuffer cb = s.cbs[size_t(c)];
            OK(vkBeginCommandBuffer(cb, &begin));
            if (!c) { vkCmdResetQueryPool(cb, s.q, 0, 2); vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s.q, 0); }
            for (int p = c * w->passes / w->submits; p < (c + 1) * w->passes / w->submits; p++) {
                const Pass& q = passes[size_t(p)];
                const Built& b = built[size_t(p)];
                if (q.colour && q.target != current) {
                    if (narrow) {
                        narrow_barrier(cb, target[fi][current].image, true);
                        narrow_barrier(cb, target[fi][current].image, false);
                    } else {
                        barrier(cb, target[fi][current].image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        barrier(cb, target[fi][current].image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    }
                    barriers_done += 2;
                    current = q.target;
                }
                VkClearValue clear[2] = {};
                if (q.colour) { clear[0].color.float32[0] = 0.1f; clear[0].color.float32[2] = 0.3f; clear[0].color.float32[3] = 1; clear[1].depthStencil = {1.0f, 0}; }
                else clear[0].depthStencil = {1.0f, 0};
                VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, b.rp, b.fb[fi], {{0, 0}, {b.w, b.h}}, 2, clear};
                vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
                VkViewport vp{0, 0, float(b.w), float(b.h), 0, 1};
                VkRect2D sc{{0, 0}, {b.w, b.h}};
                vkCmdSetViewport(cb, 0, 1, &vp);
                vkCmdSetScissor(cb, 0, 1, &sc);
                for (int k = 0; k < q.draws; k++, draw++) {
                    if (rebind[size_t(draw)]) variant ^= 1;
                    if (!k || rebind[size_t(draw)]) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, b.pipe[variant]); binds_done++; }
                    const uint32_t offset = uint32_t(draw) * uint32_t(kStride);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &offset);
                    vkCmdDraw(cb, uint32_t(w->vertices), 1, 0, 0);
                }
                vkCmdEndRenderPass(cb);
            }
            if (c == w->submits - 1) {
                // An odd measured barrier count: the changes of target give pairs, the rest come at the frame's end.
                for (int extra = w->barriers - barriers_done; extra > 0; extra--, barriers_done++)
                    barrier(cb, depth[fi].image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, ds);
                vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.q, 1);
            }
            OK(vkEndCommandBuffer(cb));
        }
        const double r1 = now_ms();
        for (int c = 0; c < w->submits; c++) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1; si.pCommandBuffers = &s.cbs[size_t(c)];
            OK(vkQueueSubmit(queue, 1, &si, c == w->submits - 1 ? s.fence : VK_NULL_HANDLE));
        }
        const double r2 = now_ms();
        s.used = true;
        last_target = current;
        last_slot = fi;
        if (inflight == 1) collect(s, measured);
        const double end = now_ms();
        if (measured) { t_record.push_back(r1 - r0); t_submit.push_back(r2 - r1); t_frame.push_back(end - frame_start); }
        frame_start = end;
        n_draws = uint64_t(draw); n_passes = uint64_t(w->passes); n_barriers = uint64_t(barriers_done); n_submits = uint64_t(w->submits); n_binds = uint64_t(binds_done);
    }
    for (auto& s : slot) if (s.used) collect(s, false);
    samples.stop = true;
    holder_stop = true;
    if (watcher.joinable()) watcher.join();
    if (holder.joinable()) holder.join();
    if (sample && samples.n) {
        auto med = [](std::vector<double>& v) { std::sort(v.begin(), v.end()); return v.empty() ? 0.0 : v[v.size() / 2]; };
        printf("CLOCKS median MHz little=%.0f middle=%.0f big=%.0f gpu=%.0f | submitting thread on cores 0-3 %.0f%%, 4-5 %.0f%%, 6-7 %.0f%% (%ld samples)\n",
               med(samples.cpu0), med(samples.cpu4), med(samples.cpu6), med(samples.gpu),
               100.0 * double(samples.on[0] + samples.on[1] + samples.on[2] + samples.on[3]) / double(samples.n),
               100.0 * double(samples.on[4] + samples.on[5]) / double(samples.n),
               100.0 * double(samples.on[6] + samples.on[7]) / double(samples.n), samples.n);
    }

    if (ppm) {
        uint8_t* back;
        VkBuffer rb = make_buffer(VkDeviceSize(W) * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, reinterpret_cast<void**>(&back));
        run_once([&](VkCommandBuffer cb) {
            barrier(cb, target[last_slot][last_target].image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; r.imageExtent = {W, H, 1};
            vkCmdCopyImageToBuffer(cb, target[last_slot][last_target].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &r);
        });
        FILE* out = fopen(ppm, "wb");
        if (!out) { printf("FAIL cannot write %s\n", ppm); return 1; }
        fprintf(out, "P6\n%u %u\n255\n", W, H);
        for (uint32_t i = 0; i < W * H; i++) fwrite(back + i * 4, 1, 3, out);
        fclose(out);
    }

    auto stat = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        char s[64];
        snprintf(s, sizeof s, "%.2f %.2f %.2f", v[v.size() / 2], v[v.size() / 10], v[v.size() * 9 / 10]);
        return std::string(s);
    };
    printf("RESULT %s %s inflight=%d cpu_ms=%.0f coverage=%.4f frames=%d | per frame: draws=%llu passes=%llu barriers=%llu submits=%llu pipeline_binds=%llu"
           " | ms median p10 p90: record %s | submit %s | gpu %s | wait %s | frame %s | pipelines_ms=%.0f\n",
           w->name, mode.c_str(), inflight, cpu_ms, double(coverage), frames, (unsigned long long)n_draws, (unsigned long long)n_passes,
           (unsigned long long)n_barriers, (unsigned long long)n_submits, (unsigned long long)n_binds, stat(t_record).c_str(),
           stat(t_submit).c_str(), stat(t_gpu).c_str(), stat(t_wait).c_str(), stat(t_frame).c_str(), compile_ms);
    return 0;
}
