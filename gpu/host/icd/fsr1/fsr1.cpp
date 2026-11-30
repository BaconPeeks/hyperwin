// Built-in Vulkan layer that virtualizes a lower-resolution swapchain and scales it with AMD FSR1.
#include "wrap.h"

#include <vulkan/vk_layer.h>

#include <android/log.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "shaders.h"

#define A_CPU 1
#define A_GCC 1
#include "ffx_a.h"
#include "ffx_fsr1.h"

namespace {

constexpr VkFormat kFsrFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

struct FsrConstants {
    AU1 Const0[4]{};
    AU1 Const1[4]{};
    AU1 Const2[4]{};
    AU1 Const3[4]{};
    AU1 Sample[4]{};
};
static_assert(sizeof(FsrConstants) == 80);

struct SurfaceCaps {
    VkSurfaceCapabilitiesKHR native{};
    VkExtent2D render{};
    bool enabled = false;
};

struct DeviceState {
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    std::unordered_map<uint32_t, VkQueueFlags> queueFlags;
    std::unordered_map<uint32_t, VkQueue> queues;
    std::vector<uint32_t> queueFamilies;
    VkQueue computeQueue = VK_NULL_HANDLE;
    uint32_t computeFamily = VK_QUEUE_FAMILY_IGNORED;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline easu = VK_NULL_HANDLE;
    VkPipeline rcas = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    bool pipelineAttempted = false;
    bool pipelineReady = false;
    std::mutex lock;
    std::mutex queueLock;
};

struct ImageResource {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

struct SwapchainState {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkQueue computeQueue = VK_NULL_HANDLE;
    uint32_t computeFamily = VK_QUEUE_FAMILY_IGNORED;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;  // The native swapchain is hidden behind this handle.
    VkExtent2D renderExtent{};
    VkExtent2D outputExtent{};
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags appUsage = 0;
    bool active = false;
    bool scratchInitialized = false;
    std::vector<VkImage> outputImages;
    std::vector<bool> outputInitialized;
    std::vector<ImageResource> renderImages;
    std::vector<ImageResource> easuImages;
    std::vector<ImageResource> rcasImages;
    std::vector<VkSemaphore> ready;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> easuSets;
    std::vector<VkDescriptorSet> rcasSets;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> commands;
    std::mutex lock;
};

// The settings of VkLayer_hyperwin_fsr1.json. Anything unreadable or out of range gives the default.
float setting(const char* name, float def, float lo, float hi) {
    const char* text = std::getenv(name);
    if (!text || !*text) return def;
    char* end = nullptr;
    const float value = std::strtof(text, &end);
    if (*end || !(value >= lo && value <= hi)) {
        __android_log_print(ANDROID_LOG_WARN, "hwgpu-icd", "fsr1: %s=%s is not %.1f to %.1f, using %.1f", name, text, lo, hi, def);
        return def;
    }
    return value;
}

// Read once, so the surface size and the swapchain always agree.
struct Settings {
    float upscale = setting("VK_HYPERWIN_FSR1_QUALITY", 1.5f, 1.3f, 2.0f);   // output size over render size
    float sharpness = setting("VK_HYPERWIN_FSR1_SHARPNESS", 1.0f, 0.0f, 2.0f);  // stops: 0 is sharpest
};

const Settings& settings() {
    static const Settings value = [] {
        Settings s;
        __android_log_print(ANDROID_LOG_INFO, "hwgpu-icd", "fsr1: upscale %.2f, sharpness %.2f", s.upscale, s.sharpness);
        return s;
    }();
    return value;
}

std::mutex g_lock;
std::unordered_map<VkSurfaceKHR, SurfaceCaps> g_surfaces;
std::unordered_map<VkDevice, std::shared_ptr<DeviceState>> g_devices;
std::unordered_map<VkSwapchainKHR, std::shared_ptr<SwapchainState>> g_swapchains;
std::unordered_map<VkImage, VkDevice> g_images;

std::shared_ptr<DeviceState> device_state(VkDevice device) {
    std::lock_guard<std::mutex> guard(g_lock);
    auto it = g_devices.find(device);
    return it == g_devices.end() ? nullptr : it->second;
}

std::shared_ptr<SwapchainState> swapchain_state(VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> guard(g_lock);
    auto it = g_swapchains.find(swapchain);
    return it == g_swapchains.end() ? nullptr : it->second;
}

bool is_render_image(VkImage image) {
    std::lock_guard<std::mutex> guard(g_lock);
    return g_images.find(image) != g_images.end();
}

VkExtent2D scaled_extent(VkExtent2D extent) {
    VkExtent2D result{};
    const float scale = 1.0f / settings().upscale;
    result.width = std::max(1u, static_cast<uint32_t>(std::floor(extent.width * scale + 0.5f)));
    result.height = std::max(1u, static_cast<uint32_t>(std::floor(extent.height * scale + 0.5f)));
    return result;
}

uint32_t memory_type(DeviceState& state, uint32_t bits, VkMemoryPropertyFlags preferred) {
    for (uint32_t i = 0; i < state.memory.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (state.memory.memoryTypes[i].propertyFlags & preferred) == preferred) return i;
    }
    for (uint32_t i = 0; i < state.memory.memoryTypeCount; ++i) if (bits & (1u << i)) return i;
    return UINT32_MAX;
}

bool create_image(DeviceState& d, VkDevice dev, VkFormat format, VkExtent2D extent, VkImageUsageFlags usage,
                  ImageResource* out) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {extent.width, extent.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = d.queueFamilies.size() > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    ci.queueFamilyIndexCount = ci.sharingMode == VK_SHARING_MODE_CONCURRENT ? d.queueFamilies.size() : 0;
    ci.pQueueFamilyIndices = ci.sharingMode == VK_SHARING_MODE_CONCURRENT ? d.queueFamilies.data() : nullptr;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (NEXT_D(dev, vkCreateImage)(dev, &ci, nullptr, &out->image) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    NEXT_D(dev, vkGetImageMemoryRequirements)(dev, out->image, &req);
    uint32_t type = memory_type(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (NEXT_D(dev, vkAllocateMemory)(dev, &ai, nullptr, &out->memory) != VK_SUCCESS) return false;
    if (NEXT_D(dev, vkBindImageMemory)(dev, out->image, out->memory, 0) != VK_SUCCESS) return false;

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (NEXT_D(dev, vkCreateImageView)(dev, &vi, nullptr, &out->view) != VK_SUCCESS) return false;
    return true;
}

void destroy_image(VkDevice dev, ImageResource& image) {
    if (image.view) NEXT_D(dev, vkDestroyImageView)(dev, image.view, nullptr);
    if (image.image) NEXT_D(dev, vkDestroyImage)(dev, image.image, nullptr);
    if (image.memory) NEXT_D(dev, vkFreeMemory)(dev, image.memory, nullptr);
    image = {};
}

bool init_pipeline(DeviceState& d, VkDevice dev) {
    std::lock_guard<std::mutex> guard(d.lock);
    if (d.pipelineReady) return true;
    if (d.pipelineAttempted) return false;
    d.pipelineAttempted = true;
    VkFormatProperties fp{};
    NEXT_I(wrap::instance_of(d.physical), vkGetPhysicalDeviceFormatProperties)(d.physical, kFsrFormat, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                     VK_FORMAT_FEATURE_BLIT_SRC_BIT;
    if ((fp.optimalTilingFeatures & need) != need) return false;

    VkDescriptorSetLayoutBinding bindings[3] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 3;
    dli.pBindings = bindings;
    if (NEXT_D(dev, vkCreateDescriptorSetLayout)(dev, &dli, nullptr, &d.setLayout) != VK_SUCCESS) return false;

    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FsrConstants)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &d.setLayout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &push;
    if (NEXT_D(dev, vkCreatePipelineLayout)(dev, &pli, nullptr, &d.pipelineLayout) != VK_SUCCESS) return false;

    auto module = [&](const uint32_t* code, size_t bytes, VkShaderModule* out) {
        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = bytes;
        sm.pCode = code;
        return NEXT_D(dev, vkCreateShaderModule)(dev, &sm, nullptr, out) == VK_SUCCESS;
    };
    VkShaderModule easuModule = VK_NULL_HANDLE, rcasModule = VK_NULL_HANDLE;
    if (!module(fsr1_easu, sizeof(fsr1_easu), &easuModule) || !module(fsr1_rcas, sizeof(fsr1_rcas), &rcasModule)) {
        if (easuModule) NEXT_D(dev, vkDestroyShaderModule)(dev, easuModule, nullptr);
        if (rcasModule) NEXT_D(dev, vkDestroyShaderModule)(dev, rcasModule, nullptr);
        return false;
    }
    VkComputePipelineCreateInfo pi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                easuModule, "main", nullptr};
    pi.layout = d.pipelineLayout;
    VkResult er = NEXT_D(dev, vkCreateComputePipelines)(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &d.easu);
    pi.stage.module = rcasModule;
    VkResult rr = er == VK_SUCCESS ? NEXT_D(dev, vkCreateComputePipelines)(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &d.rcas) : er;
    NEXT_D(dev, vkDestroyShaderModule)(dev, easuModule, nullptr);
    NEXT_D(dev, vkDestroyShaderModule)(dev, rcasModule, nullptr);
    if (er != VK_SUCCESS || rr != VK_SUCCESS) return false;

    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = VK_FILTER_NEAREST;
    si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    if (NEXT_D(dev, vkCreateSampler)(dev, &si, nullptr, &d.sampler) != VK_SUCCESS) return false;
    d.pipelineReady = true;
    return true;
}

bool create_swapchain_resources(DeviceState& d, SwapchainState& s) {
    VkDevice dev = s.device;
    uint32_t count = 0;
    if (NEXT_D(dev, vkGetSwapchainImagesKHR)(dev, s.swapchain, &count, nullptr) != VK_SUCCESS || !count) return false;
    s.outputImages.resize(count);
    s.outputInitialized.resize(count, false);
    if (NEXT_D(dev, vkGetSwapchainImagesKHR)(dev, s.swapchain, &count, s.outputImages.data()) != VK_SUCCESS) return false;
    s.renderImages.resize(count);
    s.easuImages.resize(1);
    s.rcasImages.resize(1);
    s.ready.resize(count, VK_NULL_HANDLE);

    for (uint32_t i = 0; i < count; ++i) {
        if (!create_image(d, dev, s.format, s.renderExtent,
                          s.appUsage | VK_IMAGE_USAGE_SAMPLED_BIT, &s.renderImages[i])) return false;
        VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (NEXT_D(dev, vkCreateSemaphore)(dev, &sem, nullptr, &s.ready[i]) != VK_SUCCESS) return false;
    }
    if (!create_image(d, dev, kFsrFormat, s.outputExtent,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                      &s.easuImages[0])) return false;
    if (!create_image(d, dev, kFsrFormat, s.outputExtent,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &s.rcasImages[0])) return false;

    VkDescriptorPoolSize sizes[3] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, count * 2},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, count * 2},
        {VK_DESCRIPTOR_TYPE_SAMPLER, count * 2},
    };
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = count * 2;
    pool.poolSizeCount = 3;
    pool.pPoolSizes = sizes;
    if (NEXT_D(dev, vkCreateDescriptorPool)(dev, &pool, nullptr, &s.descriptorPool) != VK_SUCCESS) return false;
    std::vector<VkDescriptorSetLayout> layouts(count * 2, d.setLayout);
    std::vector<VkDescriptorSet> sets(count * 2);
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = s.descriptorPool;
    alloc.descriptorSetCount = static_cast<uint32_t>(layouts.size());
    alloc.pSetLayouts = layouts.data();
    if (NEXT_D(dev, vkAllocateDescriptorSets)(dev, &alloc, sets.data()) != VK_SUCCESS) return false;
    s.easuSets.assign(sets.begin(), sets.begin() + count);
    s.rcasSets.assign(sets.begin() + count, sets.end());

    for (uint32_t i = 0; i < count; ++i) {
        VkDescriptorImageInfo easuInfo[3] = {
            {VK_NULL_HANDLE, s.renderImages[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {VK_NULL_HANDLE, s.easuImages[0].view, VK_IMAGE_LAYOUT_GENERAL},
            {d.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED},
        };
        VkDescriptorImageInfo rcasInfo[3] = {
            {VK_NULL_HANDLE, s.easuImages[0].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {VK_NULL_HANDLE, s.rcasImages[0].view, VK_IMAGE_LAYOUT_GENERAL},
            {d.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED},
        };
        VkWriteDescriptorSet writes[6]{};
        for (uint32_t j = 0; j < 3; ++j) {
            writes[j] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.easuSets[i], j, 0, 1,
                         j == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : j == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
                         &easuInfo[j], nullptr, nullptr};
            writes[j + 3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.rcasSets[i], j, 0, 1,
                             j == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : j == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
                             &rcasInfo[j], nullptr, nullptr};
        }
        NEXT_D(dev, vkUpdateDescriptorSets)(dev, 6, writes, 0, nullptr);
    }
    s.active = true;
    return true;
}

void destroy_swapchain_resources(SwapchainState& s) {
    VkDevice dev = s.device;
    if (!dev) return;
    if (s.commandPool) NEXT_D(dev, vkDestroyCommandPool)(dev, s.commandPool, nullptr);
    if (s.descriptorPool) NEXT_D(dev, vkDestroyDescriptorPool)(dev, s.descriptorPool, nullptr);
    for (VkSemaphore sem : s.ready) if (sem) NEXT_D(dev, vkDestroySemaphore)(dev, sem, nullptr);
    for (auto& image : s.renderImages) {
        { std::lock_guard<std::mutex> guard(g_lock); g_images.erase(image.image); }
        destroy_image(dev, image);
    }
    for (auto& image : s.easuImages) destroy_image(dev, image);
    for (auto& image : s.rcasImages) destroy_image(dev, image);
    s.active = false;
}

bool ensure_commands(SwapchainState& s) {
    if (s.commandPool) return true;
    if (!s.computeQueue || s.computeFamily == VK_QUEUE_FAMILY_IGNORED) return false;
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = s.computeFamily;
    if (NEXT_D(s.device, vkCreateCommandPool)(s.device, &pi, nullptr, &s.commandPool) != VK_SUCCESS) return false;
    s.commands.resize(s.outputImages.size());
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = s.commandPool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = static_cast<uint32_t>(s.commands.size());
    if (NEXT_D(s.device, vkAllocateCommandBuffers)(s.device, &ai, s.commands.data()) != VK_SUCCESS) return false;
    return true;
}

void barrier_image(VkDevice dev, VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                   VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = oldLayout;
    b.newLayout = newLayout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    NEXT_D(dev, vkCmdPipelineBarrier)(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool record_fsr(DeviceState& d, SwapchainState& s, uint32_t index) {
    if (!init_pipeline(d, s.device) || !ensure_commands(s) || index >= s.commands.size()) return false;
    VkCommandBuffer cmd = s.commands[index];
    if (NEXT_D(s.device, vkResetCommandBuffer)(cmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (NEXT_D(s.device, vkBeginCommandBuffer)(cmd, &bi) != VK_SUCCESS) return false;

    // The application's final PRESENT transition was translated to shader-read for its virtual image.
    const VkImageLayout easuOld = s.scratchInitialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    const VkAccessFlags easuAccess = s.scratchInitialized ? VK_ACCESS_SHADER_READ_BIT : 0;
    const VkPipelineStageFlags easuStage = s.scratchInitialized ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    barrier_image(s.device, cmd, s.easuImages[0].image, easuOld, VK_IMAGE_LAYOUT_GENERAL,
                  easuAccess, VK_ACCESS_SHADER_WRITE_BIT, easuStage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    const VkImageLayout rcasOld = s.scratchInitialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    const VkAccessFlags rcasAccess = s.scratchInitialized ? VK_ACCESS_TRANSFER_READ_BIT : 0;
    const VkPipelineStageFlags rcasStage = s.scratchInitialized ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    barrier_image(s.device, cmd, s.rcasImages[0].image, rcasOld, VK_IMAGE_LAYOUT_GENERAL,
                  rcasAccess, VK_ACCESS_SHADER_WRITE_BIT, rcasStage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    FsrConstants easu{};
    FsrEasuCon(easu.Const0, easu.Const1, easu.Const2, easu.Const3,
               static_cast<float>(s.renderExtent.width), static_cast<float>(s.renderExtent.height),
               static_cast<float>(s.renderExtent.width), static_cast<float>(s.renderExtent.height),
               static_cast<float>(s.outputExtent.width), static_cast<float>(s.outputExtent.height));
    NEXT_D(s.device, vkCmdBindPipeline)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.easu);
    NEXT_D(s.device, vkCmdBindDescriptorSets)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.pipelineLayout, 0, 1,
                                              &s.easuSets[index], 0, nullptr);
    NEXT_D(s.device, vkCmdPushConstants)(cmd, d.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(easu), &easu);
    NEXT_D(s.device, vkCmdDispatch)(cmd, (s.outputExtent.width + 15) / 16, (s.outputExtent.height + 15) / 16, 1);
    barrier_image(s.device, cmd, s.easuImages[0].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    FsrConstants rcas{};
    FsrRcasCon(rcas.Const0, settings().sharpness);
    NEXT_D(s.device, vkCmdBindPipeline)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.rcas);
    NEXT_D(s.device, vkCmdBindDescriptorSets)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.pipelineLayout, 0, 1,
                                              &s.rcasSets[index], 0, nullptr);
    NEXT_D(s.device, vkCmdPushConstants)(cmd, d.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rcas), &rcas);
    NEXT_D(s.device, vkCmdDispatch)(cmd, (s.outputExtent.width + 15) / 16, (s.outputExtent.height + 15) / 16, 1);
    barrier_image(s.device, cmd, s.rcasImages[0].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT);

    const VkImageLayout oldOutputLayout = s.outputInitialized[index] ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED;
    barrier_image(s.device, cmd, s.outputImages[index], oldOutputLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<int32_t>(s.outputExtent.width), static_cast<int32_t>(s.outputExtent.height), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {static_cast<int32_t>(s.outputExtent.width), static_cast<int32_t>(s.outputExtent.height), 1};
    NEXT_D(s.device, vkCmdBlitImage)(cmd, s.rcasImages[0].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     s.outputImages[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    barrier_image(s.device, cmd, s.outputImages[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                  VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    if (NEXT_D(s.device, vkEndCommandBuffer)(cmd) != VK_SUCCESS) return false;
    s.outputInitialized[index] = true;
    s.scratchInitialized = true;
    return true;
}

VKAPI_ATTR VkResult VKAPI_CALL get_surface_caps(VkPhysicalDevice pd, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* caps) {
    VkInstance inst = wrap::instance_of(pd);
    VkResult r = NEXT_I(inst, vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(pd, surface, caps);
    if (r != VK_SUCCESS || !caps) return r;
    SurfaceCaps state{};
    state.native = *caps;
    const bool fixed = caps->currentExtent.width != UINT32_MAX && caps->currentExtent.height != UINT32_MAX;
    state.enabled = fixed && (caps->supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
                    caps->currentExtent.width > 1 && caps->currentExtent.height > 1;
    if (state.enabled) {
        uint32_t count = 0;
        NEXT_I(inst, vkGetPhysicalDeviceQueueFamilyProperties)(pd, &count, nullptr);
        std::vector<VkQueueFamilyProperties> queues(count);
        NEXT_I(inst, vkGetPhysicalDeviceQueueFamilyProperties)(pd, &count, queues.data());
        bool computePresent = false;
        for (uint32_t family = 0; family < count; ++family) {
            const VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if (!queues[family].queueCount || (queues[family].queueFlags & need) != need) continue;
            VkBool32 supported = VK_FALSE;
            if (NEXT_I(inst, vkGetPhysicalDeviceSurfaceSupportKHR)(pd, family, surface, &supported) == VK_SUCCESS && supported) {
                computePresent = true;
                break;
            }
        }
        state.enabled = computePresent;
    }
    if (state.enabled) {
        uint32_t count = 0;
        VkResult formatsResult = NEXT_I(inst, vkGetPhysicalDeviceSurfaceFormatsKHR)(pd, surface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        if (formatsResult != VK_SUCCESS || !count ||
            NEXT_I(inst, vkGetPhysicalDeviceSurfaceFormatsKHR)(pd, surface, &count, formats.data()) != VK_SUCCESS) {
            state.enabled = false;
        } else {
            VkFormatProperties fsr{};
            NEXT_I(inst, vkGetPhysicalDeviceFormatProperties)(pd, kFsrFormat, &fsr);
            const VkFormatFeatureFlags fsrNeed = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT;
            if ((fsr.optimalTilingFeatures & fsrNeed) != fsrNeed) state.enabled = false;
            for (const auto& surfaceFormat : formats) {
                if (surfaceFormat.format == VK_FORMAT_UNDEFINED) { state.enabled = false; break; }
                const VkFormat format = surfaceFormat.format;
                VkFormatProperties props{};
                NEXT_I(inst, vkGetPhysicalDeviceFormatProperties)(pd, format, &props);
                const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
                if ((props.optimalTilingFeatures & need) != need) { state.enabled = false; break; }
            }
        }
    }
    if (state.enabled) {
        state.render = scaled_extent(caps->currentExtent);
        if (state.render.width >= caps->currentExtent.width || state.render.height >= caps->currentExtent.height) state.enabled = false;
    }
    if (state.enabled) {
        caps->currentExtent = state.render;
        caps->minImageExtent = scaled_extent(caps->minImageExtent);
        caps->maxImageExtent = scaled_extent(caps->maxImageExtent);
    }
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_surfaces[surface] = state;
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL create_swapchain(VkDevice dev, const VkSwapchainCreateInfoKHR* info,
                                                 const VkAllocationCallbacks* alloc, VkSwapchainKHR* out) {
    if (!info || !out) return NEXT_D(dev, vkCreateSwapchainKHR)(dev, info, alloc, out);
    SurfaceCaps surface{};
    {
        std::lock_guard<std::mutex> guard(g_lock);
        auto it = g_surfaces.find(info->surface);
        if (it != g_surfaces.end()) surface = it->second;
    }
    if (!surface.enabled || info->imageExtent.width >= surface.native.currentExtent.width ||
        info->imageExtent.height >= surface.native.currentExtent.height) {
        return NEXT_D(dev, vkCreateSwapchainKHR)(dev, info, alloc, out);
    }
    auto d = device_state(dev);
    if (!d || !init_pipeline(*d, dev)) return VK_ERROR_FEATURE_NOT_PRESENT;

    // Use a created queue family that supports graphics, compute, and presentation for this
    // surface. Without that, scaling would need explicit queue ownership transfers.
    VkInstance instance = wrap::instance_of(d->physical);
    uint32_t computeFamily = VK_QUEUE_FAMILY_IGNORED;
    for (uint32_t family : d->queueFamilies) {
        if ((d->queueFlags[family] & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) !=
            (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) continue;
        VkBool32 supported = VK_FALSE;
        if (NEXT_I(instance, vkGetPhysicalDeviceSurfaceSupportKHR)(d->physical, family, info->surface, &supported) == VK_SUCCESS && supported) {
            computeFamily = family;
            break;
        }
    }
    if (computeFamily == VK_QUEUE_FAMILY_IGNORED) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkQueue computeQueue = VK_NULL_HANDLE;
    NEXT_D(dev, vkGetDeviceQueue)(dev, computeFamily, 0, &computeQueue);
    if (!computeQueue) return VK_ERROR_FEATURE_NOT_PRESENT;

    std::vector<uint32_t> surfaceFamilies;
    for (uint32_t family : d->queueFamilies) {
        VkBool32 supported = VK_FALSE;
        if (NEXT_I(instance, vkGetPhysicalDeviceSurfaceSupportKHR)(d->physical, family, info->surface, &supported) == VK_SUCCESS && supported)
            surfaceFamilies.push_back(family);
    }
    if (std::find(surfaceFamilies.begin(), surfaceFamilies.end(), computeFamily) == surfaceFamilies.end())
        return VK_ERROR_FEATURE_NOT_PRESENT;

    // Confirm that the selected format still matches the surface-format capabilities we advertised.
    VkFormatProperties inputFormat{};
    NEXT_I(wrap::instance_of(d->physical), vkGetPhysicalDeviceFormatProperties)(d->physical, info->imageFormat, &inputFormat);
    const VkFormatFeatureFlags inputNeed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((inputFormat.optimalTilingFeatures & inputNeed) != inputNeed) return VK_ERROR_FORMAT_NOT_SUPPORTED;

    VkSwapchainCreateInfoKHR native = *info;
    native.imageExtent = surface.native.currentExtent;
    native.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (surfaceFamilies.size() > 1) {
        native.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        native.queueFamilyIndexCount = static_cast<uint32_t>(surfaceFamilies.size());
        native.pQueueFamilyIndices = surfaceFamilies.data();
    } else {
        native.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        native.queueFamilyIndexCount = 0;
        native.pQueueFamilyIndices = nullptr;
    }
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkResult r = NEXT_D(dev, vkCreateSwapchainKHR)(dev, &native, alloc, &swapchain);
    if (r != VK_SUCCESS) return r;

    auto s = std::make_shared<SwapchainState>();
    s->device = dev;
    s->physical = d->physical;
    s->computeQueue = computeQueue;
    s->computeFamily = computeFamily;
    s->swapchain = swapchain;
    s->renderExtent = info->imageExtent;
    s->outputExtent = surface.native.currentExtent;
    s->format = info->imageFormat;
    s->appUsage = info->imageUsage & ~VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    r = create_swapchain_resources(*d, *s) ? VK_SUCCESS : VK_ERROR_FEATURE_NOT_PRESENT;
    if (r != VK_SUCCESS) {
        destroy_swapchain_resources(*s);
        NEXT_D(dev, vkDestroySwapchainKHR)(dev, swapchain, alloc);
        return r;
    }
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (const auto& image : s->renderImages) g_images[image.image] = dev;
        g_swapchains[swapchain] = s;
    }
    *out = swapchain;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL get_swapchain_images(VkDevice dev, VkSwapchainKHR handle, uint32_t* count, VkImage* images) {
    auto s = swapchain_state(handle);
    if (!s || !s->active) return NEXT_D(dev, vkGetSwapchainImagesKHR)(dev, handle, count, images);
    if (!count) return VK_ERROR_INITIALIZATION_FAILED;
    if (!images) { *count = static_cast<uint32_t>(s->renderImages.size()); return VK_SUCCESS; }
    uint32_t n = std::min(*count, static_cast<uint32_t>(s->renderImages.size()));
    for (uint32_t i = 0; i < n; ++i) images[i] = s->renderImages[i].image;
    *count = n;
    return n < s->renderImages.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL acquire_next_image(VkDevice dev, VkSwapchainKHR swapchain, uint64_t timeout,
                                                   VkSemaphore semaphore, VkFence fence, uint32_t* index) {
    return NEXT_D(dev, vkAcquireNextImageKHR)(dev, swapchain, timeout, semaphore, fence, index);
}

VKAPI_ATTR VkResult VKAPI_CALL acquire_next_image2(VkDevice dev, const VkAcquireNextImageInfoKHR* info, uint32_t* index) {
    return NEXT_D(dev, vkAcquireNextImage2KHR)(dev, info, index);
}

VKAPI_ATTR void VKAPI_CALL get_device_queue(VkDevice dev, uint32_t family, uint32_t index, VkQueue* queue) {
    NEXT_D(dev, vkGetDeviceQueue)(dev, family, index, queue);
    if (queue && *queue) {
        auto d = device_state(dev);
        if (d) {
            std::lock_guard<std::mutex> guard(d->lock);
            d->queues[family] = *queue;
            if (d->computeFamily == family) d->computeQueue = *queue;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL get_device_queue2(VkDevice dev, const VkDeviceQueueInfo2* info, VkQueue* queue) {
    NEXT_D(dev, vkGetDeviceQueue2)(dev, info, queue);
    if (info && queue && *queue) {
        auto d = device_state(dev);
        if (d) {
            std::lock_guard<std::mutex> guard(d->lock);
            d->queues[info->queueFamilyIndex] = *queue;
            if (d->computeFamily == info->queueFamilyIndex) d->computeQueue = *queue;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    VkDevice dev = wrap::device_of(queue);
    auto d = device_state(dev);
    if (!d) return NEXT_D(dev, vkQueueSubmit)(queue, count, submits, fence);
    std::lock_guard<std::mutex> guard(d->queueLock);
    return NEXT_D(dev, vkQueueSubmit)(queue, count, submits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL queue_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence) {
    VkDevice dev = wrap::device_of(queue);
    auto d = device_state(dev);
    if (!d) return NEXT_D(dev, vkQueueSubmit2)(queue, count, submits, fence);
    std::lock_guard<std::mutex> guard(d->queueLock);
    return NEXT_D(dev, vkQueueSubmit2)(queue, count, submits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL queue_present(VkQueue queue, const VkPresentInfoKHR* info) {
    VkDevice dev = wrap::device_of(queue);
    auto d = device_state(dev);
    if (!d || !info || !info->swapchainCount)
        return NEXT_D(dev, vkQueuePresentKHR)(queue, info);
    std::vector<std::shared_ptr<SwapchainState>> states;
    states.reserve(info->swapchainCount);
    bool anyVirtualized = false;
    for (uint32_t i = 0; i < info->swapchainCount; ++i) {
        auto s = swapchain_state(info->pSwapchains[i]);
        anyVirtualized |= s && s->active;
        states.push_back(std::move(s));
    }
    if (!anyVirtualized) return NEXT_D(dev, vkQueuePresentKHR)(queue, info);
    if (std::any_of(states.begin(), states.end(), [](const auto& s) { return !s || !s->active; }))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    for (const auto& s : states) if (!s->computeQueue || s->computeQueue != states.front()->computeQueue)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    for (uint32_t i = 0; i < info->swapchainCount; ++i) {
        if (info->pImageIndices[i] >= states[i]->outputImages.size()) return VK_ERROR_OUT_OF_DATE_KHR;
    }

    std::vector<std::unique_lock<std::mutex>> stateLocks;
    for (auto& s : states) stateLocks.emplace_back(s->lock);
    std::vector<VkCommandBuffer> commands;
    commands.reserve(states.size());
    for (uint32_t i = 0; i < states.size(); ++i) {
        if (!record_fsr(*d, *states[i], info->pImageIndices[i]))
            return VK_ERROR_DEVICE_LOST;
        commands.push_back(states[i]->commands[info->pImageIndices[i]]);
    }
    if (info->waitSemaphoreCount == 0 && states.front()->computeQueue != queue)
        NEXT_D(dev, vkQueueWaitIdle)(queue);

    std::lock_guard<std::mutex> queueGuard(d->queueLock);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = info->waitSemaphoreCount;
    submit.pWaitSemaphores = info->pWaitSemaphores;
    std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    submit.pWaitDstStageMask = stages.data();
    submit.commandBufferCount = static_cast<uint32_t>(commands.size());
    submit.pCommandBuffers = commands.data();
    std::vector<VkSemaphore> ready;
    ready.reserve(states.size());
    for (uint32_t i = 0; i < states.size(); ++i) ready.push_back(states[i]->ready[info->pImageIndices[i]]);
    submit.signalSemaphoreCount = static_cast<uint32_t>(ready.size());
    submit.pSignalSemaphores = ready.data();
    VkResult r = NEXT_D(dev, vkQueueSubmit)(states.front()->computeQueue, 1, &submit, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) return r;

    VkPresentInfoKHR present = *info;
    present.waitSemaphoreCount = static_cast<uint32_t>(ready.size());
    present.pWaitSemaphores = ready.data();
    return NEXT_D(dev, vkQueuePresentKHR)(queue, &present);
}

VKAPI_ATTR void VKAPI_CALL pipeline_barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                                             VkDependencyFlags dep, uint32_t mc, const VkMemoryBarrier* mb,
                                             uint32_t bc, const VkBufferMemoryBarrier* bb, uint32_t ic,
                                             const VkImageMemoryBarrier* ib) {
    std::vector<VkImageMemoryBarrier> copy;
    if (ib && ic) {
        copy.assign(ib, ib + ic);
        for (auto& b : copy) if (is_render_image(b.image)) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (b.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        ib = copy.data();
    }
    NEXT_D(wrap::device_of(cmd), vkCmdPipelineBarrier)(cmd, src, dst, dep, mc, mb, bc, bb, ic, ib);
}

VKAPI_ATTR void VKAPI_CALL pipeline_barrier2(VkCommandBuffer cmd, const VkDependencyInfo* info) {
    if (!info || !info->imageMemoryBarrierCount) return NEXT_D(wrap::device_of(cmd), vkCmdPipelineBarrier2)(cmd, info);
    std::vector<VkImageMemoryBarrier2> images(info->pImageMemoryBarriers,
                                               info->pImageMemoryBarriers + info->imageMemoryBarrierCount);
    for (auto& b : images) if (is_render_image(b.image)) {
        if (b.oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (b.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VkDependencyInfo copy = *info;
    copy.pImageMemoryBarriers = images.data();
    NEXT_D(wrap::device_of(cmd), vkCmdPipelineBarrier2)(cmd, &copy);
}

VKAPI_ATTR VkResult VKAPI_CALL create_render_pass(VkDevice dev, const VkRenderPassCreateInfo* info,
                                                  const VkAllocationCallbacks* alloc, VkRenderPass* pass) {
    if (!info || !info->attachmentCount) return NEXT_D(dev, vkCreateRenderPass)(dev, info, alloc, pass);
    std::vector<VkAttachmentDescription> attachments(info->pAttachments, info->pAttachments + info->attachmentCount);
    for (auto& a : attachments) {
        if (a.initialLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) a.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (a.finalLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VkRenderPassCreateInfo copy = *info;
    copy.pAttachments = attachments.data();
    return NEXT_D(dev, vkCreateRenderPass)(dev, &copy, alloc, pass);
}

VKAPI_ATTR VkResult VKAPI_CALL create_render_pass2(VkDevice dev, const VkRenderPassCreateInfo2* info,
                                                   const VkAllocationCallbacks* alloc, VkRenderPass* pass) {
    if (!info || !info->attachmentCount) return NEXT_D(dev, vkCreateRenderPass2)(dev, info, alloc, pass);
    std::vector<VkAttachmentDescription2> attachments(info->pAttachments, info->pAttachments + info->attachmentCount);
    for (auto& a : attachments) {
        if (a.initialLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) a.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (a.finalLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VkRenderPassCreateInfo2 copy = *info;
    copy.pAttachments = attachments.data();
    return NEXT_D(dev, vkCreateRenderPass2)(dev, &copy, alloc, pass);
}

VKAPI_ATTR void VKAPI_CALL destroy_swapchain(VkDevice dev, VkSwapchainKHR handle, const VkAllocationCallbacks* alloc) {
    auto s = swapchain_state(handle);
    if (s) {
        {
            std::lock_guard<std::mutex> guard(g_lock);
            g_swapchains.erase(handle);
        }
        if (s->active) {
            NEXT_D(dev, vkDeviceWaitIdle)(dev);
            destroy_swapchain_resources(*s);
        }
    }
    NEXT_D(dev, vkDestroySwapchainKHR)(dev, handle, alloc);
}

}  // namespace

namespace wrap {

void on_device(VkPhysicalDevice pd, VkDevice dev, const VkDeviceCreateInfo* info) {
    auto d = std::make_shared<DeviceState>();
    d->physical = pd;
    NEXT_I(instance_of(pd), vkGetPhysicalDeviceMemoryProperties)(pd, &d->memory);
    uint32_t count = 0;
    NEXT_I(instance_of(pd), vkGetPhysicalDeviceQueueFamilyProperties)(pd, &count, nullptr);
    std::vector<VkQueueFamilyProperties> props(count);
    NEXT_I(instance_of(pd), vkGetPhysicalDeviceQueueFamilyProperties)(pd, &count, props.data());
    for (uint32_t i = 0; i < count; ++i) d->queueFlags[i] = props[i].queueFlags;
    for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i) {
        uint32_t family = info->pQueueCreateInfos[i].queueFamilyIndex;
        if (std::find(d->queueFamilies.begin(), d->queueFamilies.end(), family) == d->queueFamilies.end())
            d->queueFamilies.push_back(family);
        auto flags = d->queueFlags[family];
        if (info->pQueueCreateInfos[i].queueCount && (flags & VK_QUEUE_COMPUTE_BIT) && d->computeFamily == VK_QUEUE_FAMILY_IGNORED) {
            d->computeFamily = family;
            NEXT_D(dev, vkGetDeviceQueue)(dev, family, 0, &d->computeQueue);
        }
    }
    if (d->computeFamily != VK_QUEUE_FAMILY_IGNORED &&
        std::find(d->queueFamilies.begin(), d->queueFamilies.end(), d->computeFamily) == d->queueFamilies.end())
        d->queueFamilies.push_back(d->computeFamily);
    std::lock_guard<std::mutex> guard(g_lock);
    g_devices[dev] = d;
}

void on_device_destroy(VkDevice dev) {
    auto d = device_state(dev);
    if (d) {
        NEXT_D(dev, vkDeviceWaitIdle)(dev);
        std::vector<std::shared_ptr<SwapchainState>> states;
        {
            std::lock_guard<std::mutex> guard(g_lock);
            for (auto it = g_swapchains.begin(); it != g_swapchains.end();) {
                if (it->second->device == dev) { states.push_back(it->second); it = g_swapchains.erase(it); }
                else ++it;
            }
            g_devices.erase(dev);
        }
        for (auto& s : states) if (s->active) destroy_swapchain_resources(*s);
        if (d->sampler) NEXT_D(dev, vkDestroySampler)(dev, d->sampler, nullptr);
        if (d->easu) NEXT_D(dev, vkDestroyPipeline)(dev, d->easu, nullptr);
        if (d->rcas) NEXT_D(dev, vkDestroyPipeline)(dev, d->rcas, nullptr);
        if (d->pipelineLayout) NEXT_D(dev, vkDestroyPipelineLayout)(dev, d->pipelineLayout, nullptr);
        if (d->setLayout) NEXT_D(dev, vkDestroyDescriptorSetLayout)(dev, d->setLayout, nullptr);
    }
}

const Hook* hooks() {
    static const Hook table[] = {
        {"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", reinterpret_cast<PFN_vkVoidFunction>(get_surface_caps)},
        {"vkCreateSwapchainKHR", reinterpret_cast<PFN_vkVoidFunction>(create_swapchain)},
        {"vkGetSwapchainImagesKHR", reinterpret_cast<PFN_vkVoidFunction>(get_swapchain_images)},
        {"vkAcquireNextImageKHR", reinterpret_cast<PFN_vkVoidFunction>(acquire_next_image)},
        {"vkAcquireNextImage2KHR", reinterpret_cast<PFN_vkVoidFunction>(acquire_next_image2)},
        {"vkDestroySwapchainKHR", reinterpret_cast<PFN_vkVoidFunction>(destroy_swapchain)},
        {"vkGetDeviceQueue", reinterpret_cast<PFN_vkVoidFunction>(get_device_queue)},
        {"vkGetDeviceQueue2", reinterpret_cast<PFN_vkVoidFunction>(get_device_queue2)},
        {"vkQueueSubmit", reinterpret_cast<PFN_vkVoidFunction>(queue_submit)},
        {"vkQueueSubmit2", reinterpret_cast<PFN_vkVoidFunction>(queue_submit2)},
        {"vkQueueSubmit2KHR", reinterpret_cast<PFN_vkVoidFunction>(queue_submit2)},
        {"vkQueuePresentKHR", reinterpret_cast<PFN_vkVoidFunction>(queue_present)},
        {"vkCmdPipelineBarrier", reinterpret_cast<PFN_vkVoidFunction>(pipeline_barrier)},
        {"vkCmdPipelineBarrier2", reinterpret_cast<PFN_vkVoidFunction>(pipeline_barrier2)},
        {"vkCmdPipelineBarrier2KHR", reinterpret_cast<PFN_vkVoidFunction>(pipeline_barrier2)},
        {"vkCreateRenderPass", reinterpret_cast<PFN_vkVoidFunction>(create_render_pass)},
        {"vkCreateRenderPass2", reinterpret_cast<PFN_vkVoidFunction>(create_render_pass2)},
        {"vkCreateRenderPass2KHR", reinterpret_cast<PFN_vkVoidFunction>(create_render_pass2)},
        {nullptr, nullptr},
    };
    return table;
}

}  // namespace wrap
