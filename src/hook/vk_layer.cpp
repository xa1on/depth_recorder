#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include "slot_ring.h"
#include "fps_overlay_font.h"
#include "depth_convert_spv.h"
#include "depth_convert_msaa_spv.h"

#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

dr::SharedConfigView g_config_view;
dr::IpcRing g_ipc_ring;
std::recursive_mutex g_mutex;
LONG g_last_unload_seq = -1;
ULONGLONG g_last_inst_check_ms = 0;

constexpr uint32_t kStagingSlots = 3;

inline void* dispatch_key(const void* handle) {
    return *reinterpret_cast<void* const*>(handle);
}

template<typename Handle>
uint64_t handle_id(Handle handle) {
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<uintptr_t>(handle);
    else return static_cast<uint64_t>(handle);
}

template<typename Handle>
Handle handle_from_id(uint64_t id) {
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<Handle>(static_cast<uintptr_t>(id));
    else return static_cast<Handle>(id);
}

bool is_depth_format(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return true;
        default:
            return false;
    }
}

VkImageAspectFlags depth_aspect_mask(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
    }
}

bool is_rgba_swapchain_format(VkFormat fmt) {
    return fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB;
}

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    PFN_vkDestroyInstance DestroyInstance = nullptr;
    PFN_vkCreateWin32SurfaceKHR CreateWin32SurfaceKHR = nullptr;
    PFN_vkDestroySurfaceKHR DestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    std::unordered_map<VkSurfaceKHR, HWND> windows;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
};

struct ImageInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool is_depth = false;
    bool sampleable = false;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageLayout last_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    float last_clear_depth = std::numeric_limits<float>::quiet_NaN();
};

struct ImageViewInfo {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

struct RenderPassInfo {
    int32_t depth_attachment_index = -1;
    VkImageLayout depth_final_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool depth_clears_on_load = false;
};

struct CmdEvent {
    bool is_layout_change = false;
    VkImage img = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    dr::DepthRegion region{};
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct FramebufferInfo {
    std::vector<VkImageView> attachments;
};

struct SwapchainInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::vector<VkImage> images;
    HWND window = nullptr;
    std::vector<VkSemaphore> present_ready;
    bool can_transfer_src = true;
    bool can_transfer_dst = true;
};

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    InstanceData* inst = nullptr;
    PFN_vkGetDeviceProcAddr next_gdpa = nullptr;

    // Next-layer dispatch pointers
    PFN_vkDestroyDevice DestroyDevice = nullptr;
    PFN_vkGetDeviceQueue GetDeviceQueue = nullptr;
    PFN_vkGetDeviceQueue2 GetDeviceQueue2 = nullptr;
    PFN_vkCreateImage CreateImage = nullptr;
    PFN_vkDestroyImage DestroyImage = nullptr;
    PFN_vkCreateImageView CreateImageView = nullptr;
    PFN_vkDestroyImageView DestroyImageView = nullptr;
    PFN_vkCreateBuffer CreateBuffer = nullptr;
    PFN_vkDestroyBuffer DestroyBuffer = nullptr;
    PFN_vkAllocateMemory AllocateMemory = nullptr;
    PFN_vkFreeMemory FreeMemory = nullptr;
    PFN_vkBindBufferMemory BindBufferMemory = nullptr;
    PFN_vkBindImageMemory BindImageMemory = nullptr;
    PFN_vkMapMemory MapMemory = nullptr;
    PFN_vkUnmapMemory UnmapMemory = nullptr;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements = nullptr;
    PFN_vkCreateCommandPool CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
    PFN_vkResetCommandPool ResetCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers FreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;
    PFN_vkQueueSubmit QueueSubmit = nullptr;
    PFN_vkQueueSubmit2 QueueSubmit2 = nullptr;
    PFN_vkQueueSubmit2KHR QueueSubmit2KHR = nullptr;
    PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
    PFN_vkCreateFence CreateFence = nullptr;
    PFN_vkDestroyFence DestroyFence = nullptr;
    PFN_vkGetFenceStatus GetFenceStatus = nullptr;
    PFN_vkResetFences ResetFences = nullptr;
    PFN_vkCreateSemaphore CreateSemaphore = nullptr;
    PFN_vkDestroySemaphore DestroySemaphore = nullptr;
    PFN_vkCreateSampler CreateSampler = nullptr;
    PFN_vkDestroySampler DestroySampler = nullptr;
    PFN_vkCreateShaderModule CreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule DestroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout = nullptr;
    PFN_vkCreatePipelineLayout CreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout DestroyPipelineLayout = nullptr;
    PFN_vkCreateComputePipelines CreateComputePipelines = nullptr;
    PFN_vkDestroyPipeline DestroyPipeline = nullptr;
    PFN_vkCreateDescriptorPool CreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool DestroyDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets AllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets UpdateDescriptorSets = nullptr;
    PFN_vkCmdBindPipeline CmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets = nullptr;
    PFN_vkCmdPushConstants CmdPushConstants = nullptr;
    PFN_vkCmdDispatch CmdDispatch = nullptr;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
    PFN_vkCmdPipelineBarrier2 CmdPipelineBarrier2 = nullptr;
    PFN_vkCmdPipelineBarrier2KHR CmdPipelineBarrier2KHR = nullptr;
    PFN_vkCmdExecuteCommands CmdExecuteCommands = nullptr;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer = nullptr;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImage CmdCopyImage = nullptr;
    PFN_vkCmdBlitImage CmdBlitImage = nullptr;
    PFN_vkCmdClearAttachments CmdClearAttachments = nullptr;
    PFN_vkCmdClearDepthStencilImage CmdClearDepthStencilImage = nullptr;
    PFN_vkCmdSetViewport CmdSetViewport = nullptr;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass = nullptr;
    PFN_vkCmdBeginRenderPass2 CmdBeginRenderPass2 = nullptr;
    PFN_vkCmdBeginRenderPass2KHR CmdBeginRenderPass2KHR = nullptr;
    PFN_vkCmdBeginRendering CmdBeginRendering = nullptr;
    PFN_vkCmdBeginRenderingKHR CmdBeginRenderingKHR = nullptr;
    PFN_vkCreateRenderPass CreateRenderPass = nullptr;
    PFN_vkCreateRenderPass2 CreateRenderPass2 = nullptr;
    PFN_vkCreateRenderPass2KHR CreateRenderPass2KHR = nullptr;
    PFN_vkDestroyRenderPass DestroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer CreateFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer DestroyFramebuffer = nullptr;
    PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
    PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;

    // Tracked app objects
    std::unordered_map<VkImage, ImageInfo> images;
    std::unordered_map<VkImageView, ImageViewInfo> image_views;
    std::unordered_map<VkRenderPass, RenderPassInfo> render_passes;
    std::unordered_map<VkFramebuffer, FramebufferInfo> framebuffers;
    std::unordered_map<VkSwapchainKHR, SwapchainInfo> swapchains;
    std::unordered_map<VkCommandBuffer, VkImage> cmd_active_depth;
    std::unordered_map<VkCommandBuffer, dr::DepthRegion> cmd_viewports;
    std::unordered_map<VkCommandBuffer, std::vector<CmdEvent>> cmd_events;
    std::unordered_map<VkCommandPool, std::vector<VkCommandBuffer>> pool_cmd_bufs;
    std::unordered_map<VkQueue, uint32_t> queue_families;
    uint32_t default_queue_family = 0;

    // Heuristic & frame state
    dr::DepthHeuristic heuristic;
    uint64_t frame_idx = 0;
    int64_t qpc_freq = 0;
    int64_t last_qpc = 0;
    double smoothed_fps = 0.0;
    dr::DepthSelection depth_sel;
    uint32_t swap_w = 0;
    uint32_t swap_h = 0;
    float observed_clear_depth = std::numeric_limits<float>::quiet_NaN();

    // Internal capture & overlay resources
    bool res_initialized = false;
    bool queue_supports_compute = true;
    uint32_t res_w = 0;
    uint32_t res_h = 0;

    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd_bufs[kStagingSlots]{};
    VkFence fences[kStagingSlots]{};
    uint32_t capture_queue_family = UINT32_MAX;
    VkQueue capture_queue = VK_NULL_HANDLE;

    VkSampler depth_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkShaderModule comp_shader = VK_NULL_HANDLE;
    VkShaderModule comp_shader_msaa = VK_NULL_HANDLE;
    VkPipeline comp_pipeline = VK_NULL_HANDLE;
    VkPipeline comp_pipeline_msaa = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    VkDescriptorSet desc_set[kStagingSlots]{};

    VkImage out_gray_img = VK_NULL_HANDLE;
    VkDeviceMemory out_gray_mem = VK_NULL_HANDLE;
    VkImageView out_gray_view = VK_NULL_HANDLE;

    VkImage out_rgba_img = VK_NULL_HANDLE;
    VkDeviceMemory out_rgba_mem = VK_NULL_HANDLE;
    VkImageView out_rgba_view = VK_NULL_HANDLE;

    std::unordered_map<VkImage, VkImageView> depth_sample_views;

    // Copy-before-clear snapshot for mid-frame Vulkan LOAD_OP_CLEAR / ClearDepthStencilImage
    VkImage clear_snap_img = VK_NULL_HANDLE;
    VkDeviceMemory clear_snap_mem = VK_NULL_HANDLE;
    VkImageView clear_snap_view = VK_NULL_HANDLE;
    uint32_t clear_snap_w = 0;
    uint32_t clear_snap_h = 0;
    VkFormat clear_snap_fmt = VK_FORMAT_UNDEFINED;
    VkSampleCountFlagBits clear_snap_samples = VK_SAMPLE_COUNT_1_BIT;
    uint64_t clear_snap_key = 0;
    bool clear_snap_valid_this_frame = false;

    VkBuffer color_buf[kStagingSlots]{};
    VkDeviceMemory color_mem[kStagingSlots]{};
    void* color_mapped[kStagingSlots]{};

    VkBuffer depth_buf[kStagingSlots]{};
    VkDeviceMemory depth_mem[kStagingSlots]{};
    void* depth_mapped[kStagingSlots]{};

    dr::CaptureSlotTracker<kStagingSlots> slots;
    dr::CaptureCadence cadence;

    // FPS overlay resources (per-slot so pipelined frames can update without waiting for all fences)
    VkImage overlay_img[kStagingSlots]{};
    VkDeviceMemory overlay_mem[kStagingSlots]{};
    VkBuffer overlay_buf[kStagingSlots]{};
    VkDeviceMemory overlay_buf_mem[kStagingSlots]{};
    void* overlay_buf_mapped[kStagingSlots]{};
    uint32_t overlay_w[kStagingSlots]{};
    uint32_t overlay_h[kStagingSlots]{};
    uint64_t overlay_slot_ver[kStagingSlots]{};
    uint64_t overlay_ver = 0;
    dr::OverlayBitmapCache overlay_cache;
};

std::unordered_map<void*, std::unique_ptr<InstanceData>> g_instances;
std::unordered_map<void*, std::unique_ptr<DeviceData>> g_devices;

DeviceData* find_device(const void* handle) {
    std::lock_guard lock(g_mutex);
    auto it = g_devices.find(dispatch_key(handle));
    return (it != g_devices.end()) ? it->second.get() : nullptr;
}

void clear_cmd_tracking_locked(DeviceData* dev, VkCommandBuffer cmd) {
    dev->cmd_active_depth.erase(cmd);
    dev->cmd_viewports.erase(cmd);
    dev->cmd_events.erase(cmd);
}

uint32_t find_memory_type(DeviceData* dev, uint32_t type_filter, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mem_props{};
    dev->inst->GetPhysicalDeviceMemoryProperties(dev->physical_device, &mem_props);
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if ((type_filter & (1u << i)) && (mem_props.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool create_buffer_and_mem(DeviceData* dev, VkDeviceSize size, VkBufferUsageFlags usage,
                           VkMemoryPropertyFlags props, VkBuffer& out_buf, VkDeviceMemory& out_mem, void** out_mapped) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (dev->CreateBuffer(dev->device, &bci, nullptr, &out_buf) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    dev->GetBufferMemoryRequirements(dev->device, out_buf, &req);

    uint32_t mem_idx = find_memory_type(dev, req.memoryTypeBits, props);
    if (mem_idx == UINT32_MAX && (props & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
        mem_idx = find_memory_type(dev, req.memoryTypeBits, props & ~VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    }
    if (mem_idx == UINT32_MAX) return false;

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_idx;
    if (dev->AllocateMemory(dev->device, &mai, nullptr, &out_mem) != VK_SUCCESS) return false;
    if (dev->BindBufferMemory(dev->device, out_buf, out_mem, 0) != VK_SUCCESS) return false;
    if (out_mapped) {
        if (dev->MapMemory(dev->device, out_mem, 0, size, 0, out_mapped) != VK_SUCCESS) return false;
    }
    return true;
}

bool create_image_and_mem(DeviceData* dev, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                          VkImage& out_img, VkDeviceMemory& out_mem,
                          VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT) {
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (dev->CreateImage(dev->device, &ici, nullptr, &out_img) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    dev->GetImageMemoryRequirements(dev->device, out_img, &req);

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = find_memory_type(dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (dev->AllocateMemory(dev->device, &mai, nullptr, &out_mem) != VK_SUCCESS) return false;
    return dev->BindImageMemory(dev->device, out_img, out_mem, 0) == VK_SUCCESS;
}

void cmd_barrier(DeviceData* dev, VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                 VkImageLayout old_layout, VkImageLayout new_layout,
                 VkAccessFlags src_access, VkAccessFlags dst_access,
                 VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    dev->CmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void release_size_dependent(DeviceData* dev) {
    dev->slots.reset_all();
    for (uint32_t i = 0; i < kStagingSlots; ++i) {
        if (dev->color_mapped[i]) { dev->UnmapMemory(dev->device, dev->color_mem[i]); dev->color_mapped[i] = nullptr; }
        if (dev->color_buf[i]) { dev->DestroyBuffer(dev->device, dev->color_buf[i], nullptr); dev->color_buf[i] = VK_NULL_HANDLE; }
        if (dev->color_mem[i]) { dev->FreeMemory(dev->device, dev->color_mem[i], nullptr); dev->color_mem[i] = VK_NULL_HANDLE; }

        if (dev->depth_mapped[i]) { dev->UnmapMemory(dev->device, dev->depth_mem[i]); dev->depth_mapped[i] = nullptr; }
        if (dev->depth_buf[i]) { dev->DestroyBuffer(dev->device, dev->depth_buf[i], nullptr); dev->depth_buf[i] = VK_NULL_HANDLE; }
        if (dev->depth_mem[i]) { dev->FreeMemory(dev->device, dev->depth_mem[i], nullptr); dev->depth_mem[i] = VK_NULL_HANDLE; }
    }

    if (dev->out_gray_view) { dev->DestroyImageView(dev->device, dev->out_gray_view, nullptr); dev->out_gray_view = VK_NULL_HANDLE; }
    if (dev->out_gray_img) { dev->DestroyImage(dev->device, dev->out_gray_img, nullptr); dev->out_gray_img = VK_NULL_HANDLE; }
    if (dev->out_gray_mem) { dev->FreeMemory(dev->device, dev->out_gray_mem, nullptr); dev->out_gray_mem = VK_NULL_HANDLE; }

    if (dev->out_rgba_view) { dev->DestroyImageView(dev->device, dev->out_rgba_view, nullptr); dev->out_rgba_view = VK_NULL_HANDLE; }
    if (dev->out_rgba_img) { dev->DestroyImage(dev->device, dev->out_rgba_img, nullptr); dev->out_rgba_img = VK_NULL_HANDLE; }
    if (dev->out_rgba_mem) { dev->FreeMemory(dev->device, dev->out_rgba_mem, nullptr); dev->out_rgba_mem = VK_NULL_HANDLE; }

    if (dev->clear_snap_view) { dev->DestroyImageView(dev->device, dev->clear_snap_view, nullptr); dev->clear_snap_view = VK_NULL_HANDLE; }
    if (dev->clear_snap_img) { dev->DestroyImage(dev->device, dev->clear_snap_img, nullptr); dev->clear_snap_img = VK_NULL_HANDLE; }
    if (dev->clear_snap_mem) { dev->FreeMemory(dev->device, dev->clear_snap_mem, nullptr); dev->clear_snap_mem = VK_NULL_HANDLE; }
    dev->clear_snap_w = 0;
    dev->clear_snap_h = 0;
    dev->clear_snap_fmt = VK_FORMAT_UNDEFINED;
    dev->clear_snap_valid_this_frame = false;

    dev->res_w = 0;
    dev->res_h = 0;
}

void destroy_all_internal_resources(DeviceData* dev) {
    dev->DeviceWaitIdle(dev->device);
    release_size_dependent(dev);

    for (auto& [img, view] : dev->depth_sample_views) {
        if (view) dev->DestroyImageView(dev->device, view, nullptr);
    }
    dev->depth_sample_views.clear();

    for (uint32_t i = 0; i < kStagingSlots; ++i) {
        if (dev->overlay_buf_mapped[i]) { dev->UnmapMemory(dev->device, dev->overlay_buf_mem[i]); dev->overlay_buf_mapped[i] = nullptr; }
        if (dev->overlay_buf[i]) { dev->DestroyBuffer(dev->device, dev->overlay_buf[i], nullptr); dev->overlay_buf[i] = VK_NULL_HANDLE; }
        if (dev->overlay_buf_mem[i]) { dev->FreeMemory(dev->device, dev->overlay_buf_mem[i], nullptr); dev->overlay_buf_mem[i] = VK_NULL_HANDLE; }
        if (dev->overlay_img[i]) { dev->DestroyImage(dev->device, dev->overlay_img[i], nullptr); dev->overlay_img[i] = VK_NULL_HANDLE; }
        if (dev->overlay_mem[i]) { dev->FreeMemory(dev->device, dev->overlay_mem[i], nullptr); dev->overlay_mem[i] = VK_NULL_HANDLE; }
        dev->overlay_w[i] = 0;
        dev->overlay_h[i] = 0;
        dev->overlay_slot_ver[i] = 0;
    }
    dev->overlay_ver = 0;

    if (dev->desc_pool) { dev->DestroyDescriptorPool(dev->device, dev->desc_pool, nullptr); dev->desc_pool = VK_NULL_HANDLE; }
    if (dev->comp_pipeline) { dev->DestroyPipeline(dev->device, dev->comp_pipeline, nullptr); dev->comp_pipeline = VK_NULL_HANDLE; }
    if (dev->comp_pipeline_msaa) { dev->DestroyPipeline(dev->device, dev->comp_pipeline_msaa, nullptr); dev->comp_pipeline_msaa = VK_NULL_HANDLE; }
    if (dev->comp_shader) { dev->DestroyShaderModule(dev->device, dev->comp_shader, nullptr); dev->comp_shader = VK_NULL_HANDLE; }
    if (dev->comp_shader_msaa) { dev->DestroyShaderModule(dev->device, dev->comp_shader_msaa, nullptr); dev->comp_shader_msaa = VK_NULL_HANDLE; }
    if (dev->pipe_layout) { dev->DestroyPipelineLayout(dev->device, dev->pipe_layout, nullptr); dev->pipe_layout = VK_NULL_HANDLE; }
    if (dev->dsl) { dev->DestroyDescriptorSetLayout(dev->device, dev->dsl, nullptr); dev->dsl = VK_NULL_HANDLE; }
    if (dev->depth_sampler) { dev->DestroySampler(dev->device, dev->depth_sampler, nullptr); dev->depth_sampler = VK_NULL_HANDLE; }

    for (const auto& [swapchain, info] : dev->swapchains) {
        for (const auto semaphore : info.present_ready) {
            if (semaphore) dev->DestroySemaphore(dev->device, semaphore, nullptr);
        }
    }
    for (uint32_t i = 0; i < kStagingSlots; ++i) {
        if (dev->fences[i]) { dev->DestroyFence(dev->device, dev->fences[i], nullptr); dev->fences[i] = VK_NULL_HANDLE; }
    }
    if (dev->cmd_pool) { dev->DestroyCommandPool(dev->device, dev->cmd_pool, nullptr); dev->cmd_pool = VK_NULL_HANDLE; }
    dev->res_initialized = false;
}

bool ensure_resources(DeviceData* dev, uint32_t w, uint32_t h, uint32_t queue_family) {
    if (w == 0 || h == 0) return false;
    if (dev->res_initialized && dev->capture_queue_family != queue_family) return false;

    if (!dev->res_initialized) {
        dev->qpc_freq = dr::qpc_frequency();
        if (dev->inst && dev->inst->GetPhysicalDeviceQueueFamilyProperties) {
            uint32_t qf_count = 0;
            dev->inst->GetPhysicalDeviceQueueFamilyProperties(dev->physical_device, &qf_count, nullptr);
            if (queue_family < qf_count) {
                std::vector<VkQueueFamilyProperties> qfps(qf_count);
                dev->inst->GetPhysicalDeviceQueueFamilyProperties(dev->physical_device, &qf_count, qfps.data());
                dev->queue_supports_compute = (qfps[queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
            }
        }

        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = queue_family;
        dev->capture_queue_family = queue_family;
        if (dev->CreateCommandPool(dev->device, &cpci, nullptr, &dev->cmd_pool) != VK_SUCCESS) return false;

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = dev->cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = kStagingSlots;
        if (dev->AllocateCommandBuffers(dev->device, &cbai, dev->cmd_bufs) != VK_SUCCESS) return false;

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (uint32_t i = 0; i < kStagingSlots; ++i) {
            if (dev->CreateFence(dev->device, &fci, nullptr, &dev->fences[i]) != VK_SUCCESS) return false;
        }

        VkSamplerCreateInfo smci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        smci.magFilter = VK_FILTER_NEAREST;
        smci.minFilter = VK_FILTER_NEAREST;
        smci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        smci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        smci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (dev->CreateSampler(dev->device, &smci, nullptr, &dev->depth_sampler) != VK_SUCCESS) return false;

        VkDescriptorSetLayoutBinding bindings[4]{};
        bindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[3] = {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dslci.bindingCount = 4;
        dslci.pBindings = bindings;
        if (dev->CreateDescriptorSetLayout(dev->device, &dslci, nullptr, &dev->dsl) != VK_SUCCESS) return false;

        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dr::DepthConvertParams)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &dev->dsl;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
        if (dev->CreatePipelineLayout(dev->device, &plci, nullptr, &dev->pipe_layout) != VK_SUCCESS) return false;

        VkShaderModuleCreateInfo shci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        shci.codeSize = sizeof(g_depth_convert_spv);
        shci.pCode = g_depth_convert_spv;
        if (dev->CreateShaderModule(dev->device, &shci, nullptr, &dev->comp_shader) != VK_SUCCESS) return false;

        VkComputePipelineCreateInfo cpci_pipe{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci_pipe.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci_pipe.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci_pipe.stage.module = dev->comp_shader;
        cpci_pipe.stage.pName = "main";
        cpci_pipe.layout = dev->pipe_layout;
        if (dev->CreateComputePipelines(dev->device, VK_NULL_HANDLE, 1, &cpci_pipe, nullptr, &dev->comp_pipeline) != VK_SUCCESS) return false;

        VkShaderModuleCreateInfo shci_msaa{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        shci_msaa.codeSize = sizeof(g_depth_convert_msaa_spv);
        shci_msaa.pCode = g_depth_convert_msaa_spv;
        if (dev->CreateShaderModule(dev->device, &shci_msaa, nullptr, &dev->comp_shader_msaa) == VK_SUCCESS) {
            cpci_pipe.stage.module = dev->comp_shader_msaa;
            dev->CreateComputePipelines(dev->device, VK_NULL_HANDLE, 1, &cpci_pipe, nullptr, &dev->comp_pipeline_msaa);
        }

        VkDescriptorPoolSize pool_sizes[2] = {
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * kStagingSlots},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kStagingSlots},
        };
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = kStagingSlots;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = pool_sizes;
        if (dev->CreateDescriptorPool(dev->device, &dpci, nullptr, &dev->desc_pool) != VK_SUCCESS) return false;

        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = dev->desc_pool;
        VkDescriptorSetLayout layouts[kStagingSlots];
        std::fill_n(layouts, kStagingSlots, dev->dsl);
        dsai.descriptorSetCount = kStagingSlots;
        dsai.pSetLayouts = layouts;
        if (dev->AllocateDescriptorSets(dev->device, &dsai, dev->desc_set) != VK_SUCCESS) return false;

        dev->res_initialized = true;
    }

    if (dev->res_w != w || dev->res_h != h) {
        for (const auto fence : dev->fences) {
            if (fence == VK_NULL_HANDLE || dev->GetFenceStatus(dev->device, fence) != VK_SUCCESS) return false;
        }
        release_size_dependent(dev);

        auto fail_resize = [&] {
            release_size_dependent(dev);
            return false;
        };

        if (!create_image_and_mem(dev, w, h, VK_FORMAT_R8_UNORM,
                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                  dev->out_gray_img, dev->out_gray_mem)) return fail_resize();
        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = dev->out_gray_img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = VK_FORMAT_R8_UNORM;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (dev->CreateImageView(dev->device, &ivci, nullptr, &dev->out_gray_view) != VK_SUCCESS) return fail_resize();

        if (!create_image_and_mem(dev, w, h, VK_FORMAT_R8G8B8A8_UNORM,
                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                  dev->out_rgba_img, dev->out_rgba_mem)) return fail_resize();
        ivci.image = dev->out_rgba_img;
        ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
        if (dev->CreateImageView(dev->device, &ivci, nullptr, &dev->out_rgba_view) != VK_SUCCESS) return fail_resize();

        const VkDeviceSize frame_bytes = static_cast<VkDeviceSize>(w) * h * 4;
        const VkMemoryPropertyFlags host_props =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        for (uint32_t i = 0; i < kStagingSlots; ++i) {
            if (!create_buffer_and_mem(dev, frame_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host_props,
                                       dev->color_buf[i], dev->color_mem[i], &dev->color_mapped[i])) return fail_resize();
            if (!create_buffer_and_mem(dev, frame_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host_props,
                                       dev->depth_buf[i], dev->depth_mem[i], &dev->depth_mapped[i])) return fail_resize();
        }
        dev->res_w = w;
        dev->res_h = h;
    }
    return true;
}

bool ensure_overlay_image(DeviceData* dev, uint32_t slot, uint32_t bw, uint32_t bh) {
    if (dev->overlay_img[slot] && dev->overlay_buf_mapped[slot] &&
        dev->overlay_w[slot] == bw && dev->overlay_h[slot] == bh) return true;
    dev->overlay_slot_ver[slot] = 0;
    if (dev->overlay_buf_mapped[slot]) { dev->UnmapMemory(dev->device, dev->overlay_buf_mem[slot]); dev->overlay_buf_mapped[slot] = nullptr; }
    if (dev->overlay_buf[slot]) { dev->DestroyBuffer(dev->device, dev->overlay_buf[slot], nullptr); dev->overlay_buf[slot] = VK_NULL_HANDLE; }
    if (dev->overlay_buf_mem[slot]) { dev->FreeMemory(dev->device, dev->overlay_buf_mem[slot], nullptr); dev->overlay_buf_mem[slot] = VK_NULL_HANDLE; }
    if (dev->overlay_img[slot]) { dev->DestroyImage(dev->device, dev->overlay_img[slot], nullptr); dev->overlay_img[slot] = VK_NULL_HANDLE; }
    if (dev->overlay_mem[slot]) { dev->FreeMemory(dev->device, dev->overlay_mem[slot], nullptr); dev->overlay_mem[slot] = VK_NULL_HANDLE; }
    dev->overlay_w[slot] = 0;
    dev->overlay_h[slot] = 0;

    if (!create_image_and_mem(dev, bw, bh, VK_FORMAT_R8G8B8A8_UNORM,
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                              dev->overlay_img[slot], dev->overlay_mem[slot])) return false;

    const VkDeviceSize sz = static_cast<VkDeviceSize>(bw) * bh * 4;
    if (!create_buffer_and_mem(dev, sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                               dev->overlay_buf[slot], dev->overlay_buf_mem[slot], &dev->overlay_buf_mapped[slot])) return false;

    dev->overlay_w[slot] = bw;
    dev->overlay_h[slot] = bh;
    return true;
}

VkImageView get_depth_sample_view(DeviceData* dev, VkImage depth_img, VkFormat fmt) {
    auto it = dev->depth_sample_views.find(depth_img);
    if (it != dev->depth_sample_views.end()) return it->second;

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = depth_img;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = fmt;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (dev->CreateImageView(dev->device, &ivci, nullptr, &view) == VK_SUCCESS) {
        dev->depth_sample_views[depth_img] = view;
    }
    return view;
}

// --- Intercepted Vulkan Functions ---

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateImage(
    VkDevice device, const VkImageCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkImage* pImage) {
    DeviceData* dev = find_device(device);
    if (!dev || !dev->CreateImage) return VK_ERROR_INITIALIZATION_FAILED;

    VkImageCreateInfo mod{};
    bool is_depth = false;
    bool sampleable = false;
    if (pCreateInfo && is_depth_format(pCreateInfo->format)) {
        is_depth = true;
        if ((pCreateInfo->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) == 0) {
            mod = *pCreateInfo;
            mod.usage |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            pCreateInfo = &mod;
            sampleable = true;
        }
    }

    const VkResult res = dev->CreateImage(device, pCreateInfo, pAllocator, pImage);
    if (res == VK_SUCCESS && pImage && *pImage && pCreateInfo) {
        std::lock_guard lock(g_mutex);
        dev->images[*pImage] = {pCreateInfo->extent.width, pCreateInfo->extent.height,
                                pCreateInfo->format, is_depth, sampleable, pCreateInfo->samples,
                                pCreateInfo->initialLayout};
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroyImage(
    VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dev = nullptr;
    VkImageView view_to_destroy = VK_NULL_HANDLE;
    {
        std::lock_guard lock(g_mutex);
        auto it = g_devices.find(dispatch_key(device));
        if (it != g_devices.end()) {
            dev = it->second.get();
            dev->images.erase(image);
            auto vit = dev->depth_sample_views.find(image);
            if (vit != dev->depth_sample_views.end()) {
                view_to_destroy = vit->second;
                dev->depth_sample_views.erase(vit);
            }
        }
    }
    if (dev && view_to_destroy && dev->DestroyImageView) dev->DestroyImageView(device, view_to_destroy, nullptr);
    if (dev && dev->DestroyImage) dev->DestroyImage(device, image, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateImageView(
    VkDevice device, const VkImageViewCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkImageView* pView) {
    DeviceData* dev = find_device(device);
    if (!dev || !dev->CreateImageView) return VK_ERROR_INITIALIZATION_FAILED;

    const VkResult res = dev->CreateImageView(device, pCreateInfo, pAllocator, pView);
    if (res == VK_SUCCESS && pView && *pView && pCreateInfo) {
        std::lock_guard lock(g_mutex);
        dev->image_views[*pView] = {pCreateInfo->image, pCreateInfo->format};
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroyImageView(
    VkDevice device, VkImageView imageView, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dev = find_device(device);
    if (dev) {
        std::lock_guard lock(g_mutex);
        dev->image_views.erase(imageView);
    }
    if (dev && dev->DestroyImageView) dev->DestroyImageView(device, imageView, pAllocator);
}

template <typename CreateInfoT, typename CreateFn>
VkResult create_render_pass_common(VkDevice device, const CreateInfoT* pCreateInfo,
                                   const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass,
                                   CreateFn DeviceData::* fn_member) {
    DeviceData* dev = find_device(device);
    if (!dev || !(dev->*fn_member)) return VK_ERROR_INITIALIZATION_FAILED;

    // Force STORE_OP_STORE on depth attachments so drivers do not discard depth contents
    // at vkCmdEndRenderPass before our vkQueuePresentKHR readback (e.g. Minecraft VulkanMod).
    CreateInfoT mod_ci{};
    using AttachT = std::remove_const_t<std::remove_pointer_t<decltype(pCreateInfo->pAttachments)>>;
    std::vector<AttachT> mod_atts;
    if (pCreateInfo && pCreateInfo->attachmentCount > 0 && pCreateInfo->pAttachments) {
        bool need_mod = false;
        for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i) {
            if (is_depth_format(pCreateInfo->pAttachments[i].format) &&
                pCreateInfo->pAttachments[i].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE) {
                need_mod = true;
                break;
            }
        }
        if (need_mod) {
            mod_ci = *pCreateInfo;
            mod_atts.assign(pCreateInfo->pAttachments, pCreateInfo->pAttachments + pCreateInfo->attachmentCount);
            for (auto& a : mod_atts) {
                if (is_depth_format(a.format) && a.storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE) {
                    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                }
            }
            mod_ci.pAttachments = mod_atts.data();
            pCreateInfo = &mod_ci;
        }
    }

    const VkResult res = (dev->*fn_member)(device, pCreateInfo, pAllocator, pRenderPass);
    if (res == VK_SUCCESS && pRenderPass && *pRenderPass && pCreateInfo) {
        int32_t d_idx = -1;
        VkImageLayout d_final = VK_IMAGE_LAYOUT_UNDEFINED;
        bool d_clears = false;
        for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i) {
            if (is_depth_format(pCreateInfo->pAttachments[i].format)) {
                d_idx = static_cast<int32_t>(i);
                d_final = pCreateInfo->pAttachments[i].finalLayout;
                d_clears = (pCreateInfo->pAttachments[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
                break;
            }
        }
        std::lock_guard lock(g_mutex);
        dev->render_passes[*pRenderPass] = {d_idx, d_final, d_clears};
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateRenderPass(
    VkDevice device, const VkRenderPassCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass) {
    return create_render_pass_common(device, pCreateInfo, pAllocator, pRenderPass, &DeviceData::CreateRenderPass);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateRenderPass2(
    VkDevice device, const VkRenderPassCreateInfo2* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass) {
    return create_render_pass_common(device, pCreateInfo, pAllocator, pRenderPass, &DeviceData::CreateRenderPass2);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateRenderPass2KHR(
    VkDevice device, const VkRenderPassCreateInfo2* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass) {
    return create_render_pass_common(device, pCreateInfo, pAllocator, pRenderPass, &DeviceData::CreateRenderPass2KHR);
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroyRenderPass(
    VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dev = find_device(device);
    if (dev) {
        std::lock_guard lock(g_mutex);
        dev->render_passes.erase(renderPass);
    }
    if (dev && dev->DestroyRenderPass) dev->DestroyRenderPass(device, renderPass, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateFramebuffer(
    VkDevice device, const VkFramebufferCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkFramebuffer* pFramebuffer) {
    DeviceData* dev = find_device(device);
    if (!dev || !dev->CreateFramebuffer) return VK_ERROR_INITIALIZATION_FAILED;

    const VkResult res = dev->CreateFramebuffer(device, pCreateInfo, pAllocator, pFramebuffer);
    if (res == VK_SUCCESS && pFramebuffer && *pFramebuffer && pCreateInfo && pCreateInfo->pAttachments) {
        FramebufferInfo info;
        info.attachments.assign(pCreateInfo->pAttachments, pCreateInfo->pAttachments + pCreateInfo->attachmentCount);
        std::lock_guard lock(g_mutex);
        dev->framebuffers[*pFramebuffer] = std::move(info);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroyFramebuffer(
    VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dev = find_device(device);
    if (dev) {
        std::lock_guard lock(g_mutex);
        dev->framebuffers.erase(framebuffer);
    }
    if (dev && dev->DestroyFramebuffer) dev->DestroyFramebuffer(device, framebuffer, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain) {
    DeviceData* dev = find_device(device);
    if (!dev || !dev->CreateSwapchainKHR) return VK_ERROR_INITIALIZATION_FAILED;

    VkSwapchainCreateInfoKHR mod{};
    bool can_src = true;
    bool can_dst = true;
    if (pCreateInfo) {
        mod = *pCreateInfo;
        VkImageUsageFlags supported = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (dev->inst && dev->inst->GetPhysicalDeviceSurfaceCapabilitiesKHR) {
            VkSurfaceCapabilitiesKHR caps{};
            if (dev->inst->GetPhysicalDeviceSurfaceCapabilitiesKHR(dev->physical_device, pCreateInfo->surface, &caps) == VK_SUCCESS) {
                supported = caps.supportedUsageFlags;
            }
        }
        can_src = (supported & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
        can_dst = (supported & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0;
        if (can_src) mod.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (can_dst) mod.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        pCreateInfo = &mod;
    }

    const VkResult res = dev->CreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);
    if (res == VK_SUCCESS && pSwapchain && *pSwapchain && pCreateInfo) {
        uint32_t count = 0;
        dev->GetSwapchainImagesKHR(device, *pSwapchain, &count, nullptr);
        std::vector<VkImage> imgs(count);
        if (count > 0) dev->GetSwapchainImagesKHR(device, *pSwapchain, &count, imgs.data());

        std::lock_guard lock(g_mutex);
        const uint64_t new_area = static_cast<uint64_t>(pCreateInfo->imageExtent.width) * pCreateInfo->imageExtent.height;
        const uint64_t cur_area = static_cast<uint64_t>(dev->swap_w) * dev->swap_h;
        if (dev->swap_w == 0 || new_area >= cur_area) {
            dev->swap_w = pCreateInfo->imageExtent.width;
            dev->swap_h = pCreateInfo->imageExtent.height;
        }
        HWND window = nullptr;
        if (auto it = dev->inst->windows.find(pCreateInfo->surface); it != dev->inst->windows.end()) window = it->second;
        dev->swapchains[*pSwapchain] = {pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
                                        pCreateInfo->imageFormat, std::move(imgs), window,
                                        std::vector<VkSemaphore>(count), can_src, can_dst};
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroySwapchainKHR(
    VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dev = find_device(device);
    std::vector<VkSemaphore> sems_to_destroy;
    if (dev) {
        std::lock_guard lock(g_mutex);
        if (auto swap = dev->swapchains.find(swapchain); swap != dev->swapchains.end()) {
            sems_to_destroy = std::move(swap->second.present_ready);
            dev->swapchains.erase(swap);
        }
    }
    if (dev && std::any_of(sems_to_destroy.begin(), sems_to_destroy.end(),
                           [](VkSemaphore s) { return s != VK_NULL_HANDLE; })) {
        dev->DeviceWaitIdle(device);
        for (const auto semaphore : sems_to_destroy) {
            if (semaphore) dev->DestroySemaphore(device, semaphore, nullptr);
        }
    }
    if (dev && dev->DestroySwapchainKHR) dev->DestroySwapchainKHR(device, swapchain, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL hook_vkGetDeviceQueue(
    VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue* pQueue) {
    DeviceData* dev = find_device(device);
    if (dev && dev->GetDeviceQueue) {
        dev->GetDeviceQueue(device, queueFamilyIndex, queueIndex, pQueue);
        if (pQueue && *pQueue) {
            std::lock_guard lock(g_mutex);
            dev->queue_families[*pQueue] = queueFamilyIndex;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL hook_vkGetDeviceQueue2(
    VkDevice device, const VkDeviceQueueInfo2* pQueueInfo, VkQueue* pQueue) {
    DeviceData* dev = find_device(device);
    if (dev && dev->GetDeviceQueue2) {
        dev->GetDeviceQueue2(device, pQueueInfo, pQueue);
        if (pQueueInfo && pQueue && *pQueue) {
            std::lock_guard lock(g_mutex);
            dev->queue_families[*pQueue] = pQueueInfo->queueFamilyIndex;
        }
    }
}

static void maybe_snapshot_before_vk_clear(DeviceData* dev, VkCommandBuffer cmd, VkImage depth_img,
                                           const ImageInfo& img_info, VkImageLayout cur_layout) {
    if (!dev->CmdCopyImage || !img_info.sampleable || !dev->res_initialized) return;
    dr::SharedConfig* cfg = g_config_view.get();
    if (!cfg || !cfg->depth_enabled || (!cfg->recording && !cfg->preview_enabled)) return;
    const uint64_t key = handle_id(depth_img);
    const auto ranked = dev->heuristic.ranked_candidates();
    const uint64_t target_key = dr::active_depth_key_for_clear(ranked, dev->depth_sel);
    if (target_key != key) return;
    bool cmd_has_draws_to_img = false;
    if (auto eit = dev->cmd_events.find(cmd); eit != dev->cmd_events.end()) {
        for (const auto& e : eit->second) {
            if (!e.is_layout_change && e.img == depth_img) { cmd_has_draws_to_img = true; break; }
        }
    }
    if (!cmd_has_draws_to_img && !dev->heuristic.has_multi_clear_history(key)) return;
    if (!dev->heuristic.should_snapshot_before_clear(key, 1)) return;

    if (!dev->clear_snap_img || dev->clear_snap_w != img_info.width || dev->clear_snap_h != img_info.height ||
        dev->clear_snap_fmt != img_info.format || dev->clear_snap_samples != img_info.samples) {
        if (dev->clear_snap_img) {
            // Avoid destroying an image that might still be referenced by an in-flight capture command buffer.
            return;
        }
        if (!create_image_and_mem(dev, img_info.width, img_info.height, img_info.format,
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                  dev->clear_snap_img, dev->clear_snap_mem, img_info.samples)) {
            return;
        }
        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = dev->clear_snap_img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = img_info.format;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        if (dev->CreateImageView(dev->device, &ivci, nullptr, &dev->clear_snap_view) != VK_SUCCESS) {
            dev->DestroyImage(dev->device, dev->clear_snap_img, nullptr);
            dev->FreeMemory(dev->device, dev->clear_snap_mem, nullptr);
            dev->clear_snap_img = VK_NULL_HANDLE;
            dev->clear_snap_mem = VK_NULL_HANDLE;
            return;
        }
        dev->clear_snap_w = img_info.width;
        dev->clear_snap_h = img_info.height;
        dev->clear_snap_fmt = img_info.format;
        dev->clear_snap_samples = img_info.samples;
    }

    const VkImageAspectFlags aspect = depth_aspect_mask(img_info.format);
    const VkImageLayout src_layout = (cur_layout != VK_IMAGE_LAYOUT_UNDEFINED)
        ? cur_layout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    cmd_barrier(dev, cmd, depth_img, aspect,
                src_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    cmd_barrier(dev, cmd, dev->clear_snap_img, aspect,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy region{};
    region.srcSubresource = {aspect, 0, 0, 1};
    region.dstSubresource = {aspect, 0, 0, 1};
    region.extent = {img_info.width, img_info.height, 1};
    dev->CmdCopyImage(cmd, depth_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      dev->clear_snap_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    cmd_barrier(dev, cmd, dev->clear_snap_img, aspect,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    cmd_barrier(dev, cmd, depth_img, aspect,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src_layout,
                VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    dev->clear_snap_key = key;
    dev->clear_snap_valid_this_frame = true;
}

static void record_cmd_depth_use(DeviceData* dev, VkCommandBuffer cmd, VkImage depth_img,
                                 uint32_t w, uint32_t h, VkImageLayout final_layout) {
    const uint64_t key = handle_id(depth_img);
    dev->heuristic.record_draw(key, w, h, dev->swap_w, dev->swap_h);
    dr::DepthRegion region{};
    auto vpit = dev->cmd_viewports.find(cmd);
    if (vpit != dev->cmd_viewports.end()) {
        region = vpit->second;
        dev->heuristic.set_region(key, region);
    }
    dev->cmd_active_depth[cmd] = depth_img;
    dev->cmd_events[cmd].push_back({false, depth_img, w, h, region, final_layout});
}

static void track_render_pass_depth(DeviceData* dev, VkCommandBuffer cmd, const VkRenderPassBeginInfo* info) {
    dev->cmd_active_depth.erase(cmd);
    if (!info || dev->swap_w == 0) return;
    auto rpit = dev->render_passes.find(info->renderPass);
    if (rpit == dev->render_passes.end()) return;
    const int32_t d_idx = rpit->second.depth_attachment_index;
    if (d_idx < 0) return;

    VkImageView depth_view = VK_NULL_HANDLE;
    for (const auto* next = static_cast<const VkBaseInStructure*>(info->pNext); next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
            const auto* abi = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(next);
            if (abi->pAttachments && static_cast<uint32_t>(d_idx) < abi->attachmentCount) {
                depth_view = abi->pAttachments[d_idx];
            }
            break;
        }
    }
    if (depth_view == VK_NULL_HANDLE) {
        auto fbit = dev->framebuffers.find(info->framebuffer);
        if (fbit == dev->framebuffers.end() || static_cast<size_t>(d_idx) >= fbit->second.attachments.size()) return;
        depth_view = fbit->second.attachments[d_idx];
    }

    auto ivit = dev->image_views.find(depth_view);
    if (ivit == dev->image_views.end()) return;
    VkImage depth_img = ivit->second.image;
    auto iit = dev->images.find(depth_img);
    if (iit != dev->images.end() && iit->second.is_depth && iit->second.sampleable) {
        if (rpit->second.depth_clears_on_load) {
            if (info->pClearValues && static_cast<uint32_t>(d_idx) < info->clearValueCount) {
                iit->second.last_clear_depth = info->pClearValues[d_idx].depthStencil.depth;
            }
            maybe_snapshot_before_vk_clear(dev, cmd, depth_img, iit->second, iit->second.last_layout);
            dev->heuristic.record_clear(handle_id(depth_img), iit->second.width, iit->second.height, dev->swap_w, dev->swap_h);
        }
        record_cmd_depth_use(dev, cmd, depth_img, iit->second.width, iit->second.height,
                             rpit->second.depth_final_layout);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers) {
    DeviceData* dev = find_device(device);
    if (!dev || !dev->AllocateCommandBuffers) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult res = dev->AllocateCommandBuffers(device, pAllocateInfo, pCommandBuffers);
    if (res == VK_SUCCESS && pAllocateInfo && pCommandBuffers) {
        std::lock_guard lock(g_mutex);
        auto& vec = dev->pool_cmd_bufs[pAllocateInfo->commandPool];
        vec.insert(vec.end(), pCommandBuffers, pCommandBuffers + pAllocateInfo->commandBufferCount);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkBeginCommandBuffer(
    VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* pBeginInfo) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev) {
        std::lock_guard lock(g_mutex);
        clear_cmd_tracking_locked(dev, commandBuffer);
    }
    return (dev && dev->BeginCommandBuffer) ? dev->BeginCommandBuffer(commandBuffer, pBeginInfo) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkCommandBufferResetFlags flags) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev) {
        std::lock_guard lock(g_mutex);
        clear_cmd_tracking_locked(dev, commandBuffer);
    }
    return (dev && dev->ResetCommandBuffer) ? dev->ResetCommandBuffer(commandBuffer, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkResetCommandPool(VkDevice device, VkCommandPool commandPool, VkCommandPoolResetFlags flags) {
    DeviceData* dev = find_device(device);
    if (dev) {
        std::lock_guard lock(g_mutex);
        auto it = dev->pool_cmd_bufs.find(commandPool);
        if (it != dev->pool_cmd_bufs.end()) {
            for (VkCommandBuffer cb : it->second) clear_cmd_tracking_locked(dev, cb);
        }
    }
    return (dev && dev->ResetCommandPool) ? dev->ResetCommandPool(device, commandPool, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroyCommandPool(
    VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dev = find_device(device);
    if (dev) {
        std::lock_guard lock(g_mutex);
        auto it = dev->pool_cmd_bufs.find(commandPool);
        if (it != dev->pool_cmd_bufs.end()) {
            for (VkCommandBuffer cb : it->second) clear_cmd_tracking_locked(dev, cb);
            dev->pool_cmd_bufs.erase(it);
        }
    }
    if (dev && dev->DestroyCommandPool) dev->DestroyCommandPool(device, commandPool, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL hook_vkFreeCommandBuffers(
    VkDevice device, VkCommandPool commandPool, uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers) {
    DeviceData* dev = find_device(device);
    if (dev && pCommandBuffers) {
        std::lock_guard lock(g_mutex);
        auto pit = dev->pool_cmd_bufs.find(commandPool);
        for (uint32_t i = 0; i < commandBufferCount; ++i) {
            clear_cmd_tracking_locked(dev, pCommandBuffers[i]);
            if (pit != dev->pool_cmd_bufs.end()) {
                std::erase(pit->second, pCommandBuffers[i]);
            }
        }
    }
    if (dev && dev->FreeCommandBuffers) dev->FreeCommandBuffers(device, commandPool, commandBufferCount, pCommandBuffers);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdPipelineBarrier(
    VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
    VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev && imageMemoryBarrierCount > 0 && pImageMemoryBarriers) {
        std::lock_guard lock(g_mutex);
        auto& events = dev->cmd_events[commandBuffer];
        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
            const auto& b = pImageMemoryBarriers[i];
            auto iit = dev->images.find(b.image);
            if (iit != dev->images.end() && iit->second.is_depth) {
                events.push_back({true, b.image, 0, 0, {}, b.newLayout});
            }
        }
    }
    if (dev && dev->CmdPipelineBarrier) {
        dev->CmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                                memoryBarrierCount, pMemoryBarriers,
                                bufferMemoryBarrierCount, pBufferMemoryBarriers,
                                imageMemoryBarrierCount, pImageMemoryBarriers);
    }
}

template <typename Fn>
void pipeline_barrier2_common(VkCommandBuffer commandBuffer, const VkDependencyInfo* pDependencyInfo, Fn DeviceData::* fn_member) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev && pDependencyInfo && pDependencyInfo->imageMemoryBarrierCount > 0 && pDependencyInfo->pImageMemoryBarriers) {
        std::lock_guard lock(g_mutex);
        auto& events = dev->cmd_events[commandBuffer];
        for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; ++i) {
            const auto& b = pDependencyInfo->pImageMemoryBarriers[i];
            auto iit = dev->images.find(b.image);
            if (iit != dev->images.end() && iit->second.is_depth) {
                events.push_back({true, b.image, 0, 0, {}, b.newLayout});
            }
        }
    }
    if (dev && (dev->*fn_member)) (dev->*fn_member)(commandBuffer, pDependencyInfo);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdPipelineBarrier2(VkCommandBuffer commandBuffer, const VkDependencyInfo* pDependencyInfo) {
    pipeline_barrier2_common(commandBuffer, pDependencyInfo, &DeviceData::CmdPipelineBarrier2);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdPipelineBarrier2KHR(VkCommandBuffer commandBuffer, const VkDependencyInfo* pDependencyInfo) {
    pipeline_barrier2_common(commandBuffer, pDependencyInfo, &DeviceData::CmdPipelineBarrier2KHR);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdExecuteCommands(
    VkCommandBuffer commandBuffer, uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev && commandBufferCount > 0 && pCommandBuffers) {
        std::lock_guard lock(g_mutex);
        auto& dst = dev->cmd_events[commandBuffer];
        for (uint32_t i = 0; i < commandBufferCount; ++i) {
            if (pCommandBuffers[i] == commandBuffer) continue;
            auto it = dev->cmd_events.find(pCommandBuffers[i]);
            if (it != dev->cmd_events.end() && !it->second.empty()) {
                dst.insert(dst.end(), it->second.begin(), it->second.end());
            }
        }
    }
    if (dev && dev->CmdExecuteCommands) {
        dev->CmdExecuteCommands(commandBuffer, commandBufferCount, pCommandBuffers);
    }
}

static void replay_cmd_events(DeviceData* dev, VkCommandBuffer cmd) {
    auto it = dev->cmd_events.find(cmd);
    if (it == dev->cmd_events.end()) return;
    for (const auto& e : it->second) {
        auto iit = dev->images.find(e.img);
        if (iit == dev->images.end()) continue;
        if (!e.is_layout_change && dev->swap_w > 0) {
            const uint64_t key = handle_id(e.img);
            dev->heuristic.record_draw(key, e.width, e.height, dev->swap_w, dev->swap_h);
            if (e.region.width > 0 && e.region.height > 0) dev->heuristic.set_region(key, e.region);
        }
        if (e.layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            iit->second.last_layout = e.layout;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkQueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence) {
    DeviceData* dev = find_device(queue);
    if (dev) {
        std::lock_guard lock(g_mutex);
        for (uint32_t i = 0; i < submitCount && pSubmits; ++i) {
            for (uint32_t j = 0; j < pSubmits[i].commandBufferCount && pSubmits[i].pCommandBuffers; ++j) {
                replay_cmd_events(dev, pSubmits[i].pCommandBuffers[j]);
            }
        }
    }
    return (dev && dev->QueueSubmit) ? dev->QueueSubmit(queue, submitCount, pSubmits, fence) : VK_ERROR_INITIALIZATION_FAILED;
}

template <typename Fn>
VkResult queue_submit2_common(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits,
                              VkFence fence, Fn DeviceData::* fn_member) {
    DeviceData* dev = find_device(queue);
    if (dev) {
        std::lock_guard lock(g_mutex);
        for (uint32_t i = 0; i < submitCount && pSubmits; ++i) {
            for (uint32_t j = 0; j < pSubmits[i].commandBufferInfoCount && pSubmits[i].pCommandBufferInfos; ++j) {
                replay_cmd_events(dev, pSubmits[i].pCommandBufferInfos[j].commandBuffer);
            }
        }
    }
    return (dev && (dev->*fn_member)) ? (dev->*fn_member)(queue, submitCount, pSubmits, fence) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkQueueSubmit2(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, VkFence fence) {
    return queue_submit2_common(queue, submitCount, pSubmits, fence, &DeviceData::QueueSubmit2);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkQueueSubmit2KHR(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, VkFence fence) {
    return queue_submit2_common(queue, submitCount, pSubmits, fence, &DeviceData::QueueSubmit2KHR);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdBeginRenderPass(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, VkSubpassContents contents) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev) {
        std::lock_guard lock(g_mutex);
        track_render_pass_depth(dev, commandBuffer, pRenderPassBegin);
    }
    if (dev && dev->CmdBeginRenderPass) dev->CmdBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
}

template <typename Fn>
void begin_render_pass2_common(VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin,
                               const VkSubpassBeginInfo* pSubpassBeginInfo, Fn DeviceData::* fn_member) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev) {
        std::lock_guard lock(g_mutex);
        track_render_pass_depth(dev, commandBuffer, pRenderPassBegin);
    }
    if (dev && (dev->*fn_member)) (dev->*fn_member)(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdBeginRenderPass2(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, const VkSubpassBeginInfo* pSubpassBeginInfo) {
    begin_render_pass2_common(commandBuffer, pRenderPassBegin, pSubpassBeginInfo, &DeviceData::CmdBeginRenderPass2);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdBeginRenderPass2KHR(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, const VkSubpassBeginInfo* pSubpassBeginInfo) {
    begin_render_pass2_common(commandBuffer, pRenderPassBegin, pSubpassBeginInfo, &DeviceData::CmdBeginRenderPass2KHR);
}

static void track_dynamic_rendering_depth(DeviceData* dev, VkCommandBuffer cmd, const VkRenderingInfo* info) {
    dev->cmd_active_depth.erase(cmd);
    if (!info || !info->pDepthAttachment || info->pDepthAttachment->imageView == VK_NULL_HANDLE || dev->swap_w == 0) return;
    auto ivit = dev->image_views.find(info->pDepthAttachment->imageView);
    if (ivit == dev->image_views.end()) return;
    VkImage depth_img = ivit->second.image;
    auto iit = dev->images.find(depth_img);
    if (iit != dev->images.end() && iit->second.is_depth && iit->second.sampleable) {
        if (info->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
            iit->second.last_clear_depth = info->pDepthAttachment->clearValue.depthStencil.depth;
            maybe_snapshot_before_vk_clear(dev, cmd, depth_img, iit->second, iit->second.last_layout);
            dev->heuristic.record_clear(handle_id(depth_img), iit->second.width, iit->second.height, dev->swap_w, dev->swap_h);
        }
        record_cmd_depth_use(dev, cmd, depth_img, iit->second.width, iit->second.height,
                             info->pDepthAttachment->imageLayout);
    }
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdSetViewport(
    VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewport* pViewports) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev && firstViewport == 0 && viewportCount >= 1 && pViewports) {
        std::lock_guard lock(g_mutex);
        const dr::DepthRegion region{pViewports[0].x, pViewports[0].y,
                                     pViewports[0].width, pViewports[0].height};
        dev->cmd_viewports[commandBuffer] = region;
        auto dit = dev->cmd_active_depth.find(commandBuffer);
        if (dit != dev->cmd_active_depth.end()) {
            dev->heuristic.set_region(handle_id(dit->second), region);
        }
    }
    if (dev && dev->CmdSetViewport) dev->CmdSetViewport(commandBuffer, firstViewport, viewportCount, pViewports);
}

template <typename Fn>
void begin_rendering_common(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo, Fn DeviceData::* fn_member) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev) {
        std::lock_guard lock(g_mutex);
        track_dynamic_rendering_depth(dev, commandBuffer, pRenderingInfo);
    }
    VkRenderingInfo mod_ri{};
    VkRenderingAttachmentInfo mod_depth{};
    if (pRenderingInfo && pRenderingInfo->pDepthAttachment &&
        pRenderingInfo->pDepthAttachment->storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE) {
        mod_ri = *pRenderingInfo;
        mod_depth = *pRenderingInfo->pDepthAttachment;
        mod_depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        mod_ri.pDepthAttachment = &mod_depth;
        pRenderingInfo = &mod_ri;
    }
    if (dev && (dev->*fn_member)) (dev->*fn_member)(commandBuffer, pRenderingInfo);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdBeginRendering(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo) {
    begin_rendering_common(commandBuffer, pRenderingInfo, &DeviceData::CmdBeginRendering);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdBeginRenderingKHR(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo) {
    begin_rendering_common(commandBuffer, pRenderingInfo, &DeviceData::CmdBeginRenderingKHR);
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdClearAttachments(
    VkCommandBuffer commandBuffer, uint32_t attachmentCount, const VkClearAttachment* pAttachments,
    uint32_t rectCount, const VkClearRect* pRects) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev) {
        std::lock_guard lock(g_mutex);
        bool clears_depth = false;
        float clear_d = std::numeric_limits<float>::quiet_NaN();
        for (uint32_t i = 0; i < attachmentCount; ++i) {
            if (pAttachments[i].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) {
                clears_depth = true;
                clear_d = pAttachments[i].clearValue.depthStencil.depth;
                break;
            }
        }
        if (clears_depth && dev->swap_w > 0) {
            // ponytail: vkCmdClearAttachments executes inside an active VkRenderPass where vkCmdCopyImage is illegal;
            // we record per-image clear_depth telemetry here without injecting an invalid mid-pass copy barrier.
            auto dit = dev->cmd_active_depth.find(commandBuffer);
            if (dit != dev->cmd_active_depth.end()) {
                auto iit = dev->images.find(dit->second);
                if (iit != dev->images.end()) {
                    iit->second.last_clear_depth = clear_d;
                    dev->heuristic.record_clear(handle_id(dit->second),
                                                iit->second.width, iit->second.height,
                                                dev->swap_w, dev->swap_h);
                }
            }
        }
    }
    if (dev && dev->CmdClearAttachments) {
        dev->CmdClearAttachments(commandBuffer, attachmentCount, pAttachments, rectCount, pRects);
    }
}

VKAPI_ATTR void VKAPI_CALL hook_vkCmdClearDepthStencilImage(
    VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout,
    const VkClearDepthStencilValue* pDepthStencil, uint32_t rangeCount, const VkImageSubresourceRange* pRanges) {
    DeviceData* dev = find_device(commandBuffer);
    if (dev && pDepthStencil) {
        std::lock_guard lock(g_mutex);
        auto iit = dev->images.find(image);
        if (iit != dev->images.end() && iit->second.is_depth && dev->swap_w > 0) {
            iit->second.last_clear_depth = pDepthStencil->depth;
            maybe_snapshot_before_vk_clear(dev, commandBuffer, image, iit->second, imageLayout);
            dev->heuristic.record_clear(handle_id(image), iit->second.width, iit->second.height, dev->swap_w, dev->swap_h);
        }
    }
    if (dev && dev->CmdClearDepthStencilImage) {
        dev->CmdClearDepthStencilImage(commandBuffer, image, imageLayout, pDepthStencil, rangeCount, pRanges);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    DeviceData* dev = find_device(queue);
    if (!dev || !dev->QueuePresentKHR) return VK_ERROR_INITIALIZATION_FAILED;
    if (!pPresentInfo || pPresentInfo->swapchainCount == 0) {
        return dev->QueuePresentKHR(queue, pPresentInfo);
    }

    VkPresentInfoKHR modified_present = *pPresentInfo;
    bool submitted_internal = false;

    {
        std::lock_guard lock(g_mutex);
        dr::ensure_ipc_connected(g_config_view, g_ipc_ring);
        dr::SharedConfig* cfg = g_config_view.get();
        if (cfg) {
            bool stale = false;
            if (g_last_unload_seq < 0) {
                g_last_unload_seq = cfg->unload_seq;
            } else if (cfg->unload_seq != g_last_unload_seq) {
                stale = true;
            } else {
                const ULONGLONG now_ms = GetTickCount64();
                if (now_ms - g_last_inst_check_ms >= 500) {
                    g_last_inst_check_ms = now_ms;
                    if (HANDLE inst_m = OpenMutexW(SYNCHRONIZE, FALSE, LR"(Local\DepthRecorderInstance)")) {
                        CloseHandle(inst_m);
                    } else {
                        stale = true;
                    }
                }
            }
            if (stale) {
                std::lock_guard ipc_lock(dr::ipc_mutex());
                g_ipc_ring.close();
                g_config_view.close();
                g_last_unload_seq = -1;
                cfg = nullptr;
            }
        }
        const LONG generation = cfg ? cfg->capture_generation : -1;
        auto scit = dev->swapchains.end();
        uint32_t img_idx = 0;
        for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
            const auto swapchain = pPresentInfo->pSwapchains[i];
            const auto target = dev->swapchains.find(swapchain);
            if (target == dev->swapchains.end()) continue;
            const auto& info = target->second;
            if (dr::register_and_is_selected_swapchain(cfg, handle_id(swapchain), info.width, info.height, info.window)) {
                scit = target;
                img_idx = pPresentInfo->pImageIndices[i];
            }
        }
        if (scit != dev->swapchains.end() && img_idx < scit->second.images.size()) {
            SwapchainInfo& sci = scit->second;
            const uint32_t w = sci.width;
            const uint32_t h = sci.height;
            dev->swap_w = w;
            dev->swap_h = h;
            const VkImage swap_img = sci.images[img_idx];
            uint32_t q_fam = dev->default_queue_family;
            if (auto qfit = dev->queue_families.find(queue); qfit != dev->queue_families.end()) {
                q_fam = qfit->second;
            }

            const bool color_supported = sci.can_transfer_src && (is_rgba_swapchain_format(sci.format) ||
                sci.format == VK_FORMAT_B8G8R8A8_UNORM || sci.format == VK_FORMAT_B8G8R8A8_SRGB);
            bool res_ready = false;
            if (!color_supported) {
                static VkFormat last_bad_fmt = VK_FORMAT_UNDEFINED;
                if (last_bad_fmt != sci.format) {
                    last_bad_fmt = sci.format;
                    dr::log_push(cfg, "VK", "Unsupported swapchain format=%d (%ux%u src=%d)",
                                 static_cast<int>(sci.format), w, h, sci.can_transfer_src ? 1 : 0);
                }
            } else if (!dev->capture_queue || dev->capture_queue == queue) {
                res_ready = ensure_resources(dev, w, h, q_fam);
                if (!res_ready) {
                    static bool logged_res_err = false;
                    if (!logged_res_err) {
                        logged_res_err = true;
                        dr::log_push(cfg, "VK", "ensure_resources failed (%ux%u qfam=%u)", w, h, q_fam);
                    }
                }
            }
            if (res_ready) {
                dev->capture_queue = queue;
                int64_t now_qpc = 0;
                const double fps = dr::tick_fps_and_telemetry(cfg, 3, dev->last_qpc, dev->qpc_freq,
                                                              dev->smoothed_fps, dev->depth_sel, now_qpc);

                const bool ipc_active = (cfg && (cfg->recording != 0 || cfg->preview_enabled != 0) && g_ipc_ring.event_handle() != nullptr);

                // 1. Drain completed readback slot(s)
                if (ipc_active) {
                    while (true) {
                        const uint32_t read_slot = dev->slots.pick_oldest_pending(generation);
                        if (read_slot >= kStagingSlots) break;
                        if (dev->fences[read_slot] == VK_NULL_HANDLE ||
                            dev->GetFenceStatus(dev->device, dev->fences[read_slot]) != VK_SUCCESS) break;
                        const bool has_color = dev->slots.slots[read_slot].has_color;
                        const bool has_depth = dev->slots.slots[read_slot].has_depth;
                        const bool published = dev->slots.try_publish_slot(
                            read_slot, g_ipc_ring, cfg, dev->frame_idx, dev->qpc_freq, w, h,
                            [&](uint8_t* dst) -> bool {
                                if (!has_color) return false;
                                dr::memcpy_streaming(dst, static_cast<const uint8_t*>(dev->color_mapped[read_slot]),
                                                     static_cast<size_t>(w) * h * 4);
                                return true;
                            },
                            [&](uint8_t* dst) -> bool {
                                if (!has_depth) return false;
                                dr::memcpy_streaming(dst, static_cast<const uint8_t*>(dev->depth_mapped[read_slot]),
                                                     static_cast<size_t>(w) * h * dev->slots.slots[read_slot].depth_bpp);
                                return true;
                            });
                        if (!published) break;
                    }
                } else {
                    dev->slots.reset_all();
                }

                // 2. Record current frame capture + overlay command buffer
                const uint32_t free_slot = dev->slots.acquire_free_slot();
                const uint32_t write_slot = (free_slot < kStagingSlots)
                    ? free_slot
                    : static_cast<uint32_t>(dev->frame_idx % kStagingSlots);
                VkSemaphore& present_ready = sci.present_ready[img_idx];
                const bool fence_ready = (dev->fences[write_slot] != VK_NULL_HANDLE) &&
                    (dev->GetFenceStatus(dev->device, dev->fences[write_slot]) == VK_SUCCESS);
                const auto decision = dr::decide_capture(cfg, g_ipc_ring, free_slot < kStagingSlots && fence_ready,
                                                         now_qpc, dev->qpc_freq, dev->cadence);
                const bool can_capture = decision.capture_now();
                const bool can_overlay = sci.can_transfer_dst && (cfg && cfg->overlay_enabled != 0) &&
                                         fence_ready &&
                                         (free_slot < kStagingSlots || !dev->slots.slots[write_slot].pending);
                const auto ranked = dev->heuristic.ranked_candidates();
                dr::DepthCandidate cand{};
                const bool has_cand = dr::select_depth_candidate(ranked, cfg, dev->depth_sel, cand);
                if (can_capture || can_overlay) {
                    if (!present_ready) {
                        VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                        dev->CreateSemaphore(dev->device, &create, nullptr, &present_ready);
                    }
                }
                if ((can_capture || can_overlay) && present_ready) {

                    VkCommandBuffer cmd = dev->cmd_bufs[write_slot];
                    dev->ResetCommandBuffer(cmd, 0);
                    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    dev->BeginCommandBuffer(cmd, &cbbi);

                    VkImageLayout swap_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                    bool queued_capture = false;

                    if (can_capture) {
                        const bool want_depth = (cfg->depth_enabled != 0);
                        const uint32_t mode = static_cast<uint32_t>(cfg->depth_mode);
                        bool captured_depth = false;
                        uint32_t depth_src_w = 0, depth_src_h = 0, depth_src_fmt = 0;
                        uint32_t capture_flags = dr::kCaptureFlagNone;

                        if (want_depth && has_cand && dev->queue_supports_compute) {
                            VkImage depth_img = handle_from_id<VkImage>(cand.key);
                            auto iit = dev->images.find(depth_img);
                            if (iit != dev->images.end() && iit->second.sampleable) {
                                dev->observed_clear_depth = iit->second.last_clear_depth;
                                dr::write_observed_clear_depth(cfg, dev->observed_clear_depth);
                                depth_src_w = iit->second.width;
                                depth_src_h = iit->second.height;
                                depth_src_fmt = static_cast<uint32_t>(iit->second.format);
                                const bool multisampled = (iit->second.samples > VK_SAMPLE_COUNT_1_BIT);
                                if (multisampled) capture_flags |= dr::kCaptureFlagMsaaDepth;
                                if (depth_src_w != w || depth_src_h != h) capture_flags |= dr::kCaptureFlagResMismatch;
                                VkPipeline comp_pipe = (multisampled && dev->comp_pipeline_msaa) ? dev->comp_pipeline_msaa : dev->comp_pipeline;
                                VkImageView d_view = get_depth_sample_view(dev, depth_img, iit->second.format);
                                if (d_view && comp_pipe) {
                                    const bool using_snap = dev->clear_snap_valid_this_frame &&
                                                            dev->clear_snap_key == cand.key &&
                                                            dev->clear_snap_view != VK_NULL_HANDLE &&
                                                            dev->heuristic.prefer_clear_snap(cand.key);
                                    if (using_snap) capture_flags |= dr::kCaptureFlagClearSnapUsed;
                                    const bool composite_post = using_snap &&
                                                                dev->heuristic.draws_after_clear(cand.key) > 0 &&
                                                                std::isfinite(dev->observed_clear_depth);
                                    VkImageView primary_view = using_snap ? dev->clear_snap_view : d_view;
                                    VkImageView post_view = composite_post ? d_view : primary_view;
                                    VkDescriptorImageInfo d_info{dev->depth_sampler, primary_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                                    VkDescriptorImageInfo g_info{VK_NULL_HANDLE, dev->out_gray_view, VK_IMAGE_LAYOUT_GENERAL};
                                    VkDescriptorImageInfo r_info{VK_NULL_HANDLE, dev->out_rgba_view, VK_IMAGE_LAYOUT_GENERAL};
                                    VkDescriptorImageInfo p_info{dev->depth_sampler, post_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                                    VkWriteDescriptorSet writes[4]{};
                                    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dev->desc_set[write_slot], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &d_info, nullptr, nullptr};
                                    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dev->desc_set[write_slot], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &g_info, nullptr, nullptr};
                                    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dev->desc_set[write_slot], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &r_info, nullptr, nullptr};
                                    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dev->desc_set[write_slot], 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &p_info, nullptr, nullptr};
                                    dev->UpdateDescriptorSets(dev->device, 4, writes, 0, nullptr);

                                    const bool is_gray = (mode == static_cast<uint32_t>(dr::DepthMode::Gray8));
                                    VkImage out_img = is_gray ? dev->out_gray_img : dev->out_rgba_img;
                                    const VkImageAspectFlags d_aspect = depth_aspect_mask(iit->second.format);
                                    const VkImageLayout orig_layout = (iit->second.last_layout != VK_IMAGE_LAYOUT_UNDEFINED)
                                        ? iit->second.last_layout
                                        : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

                                    if (!using_snap || composite_post) {
                                        cmd_barrier(dev, cmd, depth_img, d_aspect,
                                                    orig_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                                    VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                                    }
                                    cmd_barrier(dev, cmd, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                                0, VK_ACCESS_SHADER_WRITE_BIT,
                                                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

                                    const auto pc = dr::make_depth_convert_params(
                                        w, h, iit->second.width, iit->second.height, mode, cfg, &cand.region,
                                        composite_post, dev->observed_clear_depth);

                                    dev->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipe);
                                    dev->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pipe_layout, 0, 1, &dev->desc_set[write_slot], 0, nullptr);
                                    dev->CmdPushConstants(cmd, dev->pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                                    dev->CmdDispatch(cmd, (w + 15) / 16, (h + 15) / 16, 1);

                                    cmd_barrier(dev, cmd, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                                    if (!using_snap || composite_post) {
                                        cmd_barrier(dev, cmd, depth_img, d_aspect,
                                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, orig_layout,
                                                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                                    }

                                    VkBufferImageCopy dbic{};
                                    dbic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                                    dbic.imageExtent = {w, h, 1};
                                    dev->CmdCopyImageToBuffer(cmd, out_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dev->depth_buf[write_slot], 1, &dbic);
                                    captured_depth = true;
                                }
                            }
                        }

                        if (want_depth && has_cand && !captured_depth) {
                            static bool logged_cap_fail = false;
                            if (!logged_cap_fail) {
                                logged_cap_fail = true;
                                VkImage depth_img = handle_from_id<VkImage>(cand.key);
                                auto iit = dev->images.find(depth_img);
                                dr::log_push(cfg, "VK", "Depth capture skipped (in_images=%d w=%u h=%u compute=%d)",
                                             iit != dev->images.end() ? 1 : 0, cand.width, cand.height,
                                             dev->queue_supports_compute ? 1 : 0);
                            }
                        }
                        if (!want_depth || captured_depth) {
                            const bool capture_color = !decision.is_preview || (cfg->preview_pair_generation != generation);
                            if (capture_color) {
                                cmd_barrier(dev, cmd, swap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                            swap_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                                swap_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

                                VkBufferImageCopy bic{};
                                bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                                bic.imageExtent = {w, h, 1};
                                dev->CmdCopyImageToBuffer(cmd, swap_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dev->color_buf[write_slot], 1, &bic);
                            }

                            const uint32_t depth_bpp = captured_depth
                                ? ((mode == static_cast<uint32_t>(dr::DepthMode::Gray8)) ? 1u : 4u)
                                : 0u;
                            dev->slots.mark_queued(write_slot, now_qpc, generation, decision.is_preview, mode, capture_color,
                                                   captured_depth, depth_bpp, is_rgba_swapchain_format(sci.format),
                                                   dev->frame_idx, depth_src_w, depth_src_h, depth_src_fmt,
                                                   dev->observed_clear_depth, capture_flags);
                            queued_capture = true;
                        }
                    }

                    bool overlay_uploaded = false;
                    if (can_overlay) {
                        const double rec_fps = cfg->actual_rec_fps_x10 / 10.0;
                        const bool text_changed = dev->overlay_cache.update(
                            fps, rec_fps, cfg->recording != 0, dr::recording_activity(cfg), now_qpc, dev->qpc_freq);
                        if (text_changed || dev->overlay_ver == 0) ++dev->overlay_ver;

                        const uint32_t cache_bw = dev->overlay_cache.bw;
                        const uint32_t cache_bh = dev->overlay_cache.bh;
                        const bool needs_upload = dev->overlay_slot_ver[write_slot] != dev->overlay_ver ||
                            dev->overlay_w[write_slot] != cache_bw || dev->overlay_h[write_slot] != cache_bh;
                        if (needs_upload && cache_bw > 0 && cache_bh > 0 && cache_bw <= w && cache_bh <= h &&
                            ensure_overlay_image(dev, write_slot, cache_bw, cache_bh)) {
                            std::memcpy(dev->overlay_buf_mapped[write_slot],
                                        dev->overlay_cache.rgba.data(), dev->overlay_cache.rgba.size());

                            cmd_barrier(dev, cmd, dev->overlay_img[write_slot], VK_IMAGE_ASPECT_COLOR_BIT,
                                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

                            VkBufferImageCopy obic{};
                            obic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                            obic.imageExtent = {cache_bw, cache_bh, 1};
                            dev->CmdCopyBufferToImage(cmd, dev->overlay_buf[write_slot], dev->overlay_img[write_slot],
                                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &obic);

                            cmd_barrier(dev, cmd, dev->overlay_img[write_slot], VK_IMAGE_ASPECT_COLOR_BIT,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                            overlay_uploaded = true;
                        }

                        const uint32_t bw = dev->overlay_w[write_slot];
                        const uint32_t bh = dev->overlay_h[write_slot];
                        if ((overlay_uploaded || dev->overlay_slot_ver[write_slot] != 0) &&
                            dev->overlay_img[write_slot] && bw > 0 && bh > 0 && bw <= w && bh <= h) {
                            cmd_barrier(dev, cmd, swap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                        swap_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                            swap_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

                            int32_t dx = 0, dy = 0;
                            dr::compute_overlay_pixel_rect(bw, bh, w, h, static_cast<dr::OverlayCorner>(cfg->overlay_corner), dx, dy);
                            dx = std::max<int32_t>(0, dx);
                            dy = std::max<int32_t>(0, dy);

                            VkImageBlit blit{};
                            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                            blit.srcOffsets[0] = {0, 0, 0};
                            blit.srcOffsets[1] = {static_cast<int32_t>(bw), static_cast<int32_t>(bh), 1};
                            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                            blit.dstOffsets[0] = {dx, dy, 0};
                            blit.dstOffsets[1] = {dx + static_cast<int32_t>(bw), dy + static_cast<int32_t>(bh), 1};
                            dev->CmdBlitImage(cmd, dev->overlay_img[write_slot], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                              swap_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
                        }
                    }

                    if (swap_layout != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
                        cmd_barrier(dev, cmd, swap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                    swap_layout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                    VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
                    }

                    dev->EndCommandBuffer(cmd);

                    VkPipelineStageFlags stack_stages[8]{};
                    std::vector<VkPipelineStageFlags> heap_stages;
                    const VkPipelineStageFlags* wait_stages_ptr = nullptr;
                    if (pPresentInfo->waitSemaphoreCount > 0) {
                        if (pPresentInfo->waitSemaphoreCount <= std::size(stack_stages)) {
                            std::fill_n(stack_stages, pPresentInfo->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                            wait_stages_ptr = stack_stages;
                        } else {
                            heap_stages.assign(pPresentInfo->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                            wait_stages_ptr = heap_stages.data();
                        }
                    }

                    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                    si.waitSemaphoreCount = pPresentInfo->waitSemaphoreCount;
                    si.pWaitSemaphores = pPresentInfo->pWaitSemaphores;
                    si.pWaitDstStageMask = wait_stages_ptr;
                    si.commandBufferCount = 1;
                    si.pCommandBuffers = &cmd;
                    si.signalSemaphoreCount = 1;
                    si.pSignalSemaphores = &present_ready;

                    if (dev->ResetFences(dev->device, 1, &dev->fences[write_slot]) == VK_SUCCESS) {
                        if (dev->QueueSubmit(queue, 1, &si, dev->fences[write_slot]) == VK_SUCCESS) {
                            if (!queued_capture) dev->slots.slots[write_slot].pending = false;
                            if (overlay_uploaded) dev->overlay_slot_ver[write_slot] = dev->overlay_ver;
                            modified_present.waitSemaphoreCount = 1;
                            modified_present.pWaitSemaphores = &present_ready;
                            submitted_internal = true;
                        } else {
                            // Recreate signaled fence so a failed submit does not permanently wedge this slot.
                            dev->DestroyFence(dev->device, dev->fences[write_slot], nullptr);
                            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
                            fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
                            dev->fences[write_slot] = VK_NULL_HANDLE;
                            dev->CreateFence(dev->device, &fci, nullptr, &dev->fences[write_slot]);
                            if (queued_capture) dev->slots.slots[write_slot].pending = false;
                        }
                    } else if (queued_capture) {
                        dev->slots.slots[write_slot].pending = false;
                    }
                }
            }
        }
        dev->frame_idx++;
        dev->heuristic.end_frame_prune();
        dev->heuristic.begin_frame(dev->frame_idx);
        dev->clear_snap_valid_this_frame = false;
    }

    return dev->QueuePresentKHR(queue, submitted_internal ? &modified_present : pPresentInfo);
}

// --- Instance & Device Lifecycle ---

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateWin32SurfaceKHR(
    VkInstance instance, const VkWin32SurfaceCreateInfoKHR* info,
    const VkAllocationCallbacks* allocator, VkSurfaceKHR* surface) {
    InstanceData* inst = nullptr;
    {
        std::lock_guard lock(g_mutex);
        const auto it = g_instances.find(dispatch_key(instance));
        if (it != g_instances.end()) inst = it->second.get();
    }
    if (!inst || !inst->CreateWin32SurfaceKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkResult result = inst->CreateWin32SurfaceKHR(instance, info, allocator, surface);
    if (result == VK_SUCCESS && surface && info) {
        std::lock_guard lock(g_mutex);
        inst->windows[*surface] = info->hwnd;
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroySurfaceKHR(
    VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* allocator) {
    InstanceData* inst = nullptr;
    {
        std::lock_guard lock(g_mutex);
        const auto it = g_instances.find(dispatch_key(instance));
        if (it != g_instances.end()) {
            inst = it->second.get();
            inst->windows.erase(surface);
        }
    }
    if (inst && inst->DestroySurfaceKHR) inst->DestroySurfaceKHR(instance, surface, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateInstance(
    const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance) {
    auto* layer_info = const_cast<VkLayerInstanceCreateInfo*>(
        reinterpret_cast<const VkLayerInstanceCreateInfo*>(pCreateInfo->pNext));
    while (layer_info && !(layer_info->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                           layer_info->function == VK_LAYER_LINK_INFO)) {
        layer_info = const_cast<VkLayerInstanceCreateInfo*>(
            reinterpret_cast<const VkLayerInstanceCreateInfo*>(layer_info->pNext));
    }
    if (!layer_info || !layer_info->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = layer_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    layer_info->u.pLayerInfo = layer_info->u.pLayerInfo->pNext;

    auto next_create = reinterpret_cast<PFN_vkCreateInstance>(next_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    const VkResult res = next_create(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS) return res;

    auto inst = std::make_unique<InstanceData>();
    inst->instance = *pInstance;
    inst->next_gipa = next_gipa;
    inst->DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(next_gipa(*pInstance, "vkDestroyInstance"));
    inst->CreateWin32SurfaceKHR = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(next_gipa(*pInstance, "vkCreateWin32SurfaceKHR"));
    inst->DestroySurfaceKHR = reinterpret_cast<PFN_vkDestroySurfaceKHR>(next_gipa(*pInstance, "vkDestroySurfaceKHR"));
    inst->GetPhysicalDeviceSurfaceCapabilitiesKHR = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(next_gipa(*pInstance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    inst->GetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(next_gipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties"));
    inst->GetPhysicalDeviceQueueFamilyProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(next_gipa(*pInstance, "vkGetPhysicalDeviceQueueFamilyProperties"));

    std::lock_guard lock(g_mutex);
    g_instances[dispatch_key(*pInstance)] = std::move(inst);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator) {
    std::unique_ptr<InstanceData> inst;
    {
        std::lock_guard lock(g_mutex);
        auto it = g_instances.find(dispatch_key(instance));
        if (it != g_instances.end()) {
            inst = std::move(it->second);
            g_instances.erase(it);
        }
    }
    if (inst && inst->DestroyInstance) inst->DestroyInstance(instance, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hook_vkCreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    auto* layer_info = const_cast<VkLayerDeviceCreateInfo*>(
        reinterpret_cast<const VkLayerDeviceCreateInfo*>(pCreateInfo->pNext));
    while (layer_info && !(layer_info->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                           layer_info->function == VK_LAYER_LINK_INFO)) {
        layer_info = const_cast<VkLayerDeviceCreateInfo*>(
            reinterpret_cast<const VkLayerDeviceCreateInfo*>(layer_info->pNext));
    }
    if (!layer_info || !layer_info->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = layer_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = layer_info->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    layer_info->u.pLayerInfo = layer_info->u.pLayerInfo->pNext;

    InstanceData* inst_ptr = nullptr;
    {
        std::lock_guard lock(g_mutex);
        auto it = g_instances.find(dispatch_key(physicalDevice));
        if (it != g_instances.end()) inst_ptr = it->second.get();
    }
    if (!inst_ptr) return VK_ERROR_INITIALIZATION_FAILED;

    auto next_create = reinterpret_cast<PFN_vkCreateDevice>(next_gipa(inst_ptr->instance, "vkCreateDevice"));
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    const VkResult res = next_create(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (res != VK_SUCCESS) return res;

    auto dev = std::make_unique<DeviceData>();
    dev->device = *pDevice;
    dev->physical_device = physicalDevice;
    dev->inst = inst_ptr;
    dev->next_gdpa = next_gdpa;
    if (pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos) {
        dev->default_queue_family = pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex;
    }

#define LOAD_DEV(name) dev->name = reinterpret_cast<PFN_vk##name>(next_gdpa(*pDevice, "vk" #name))
    LOAD_DEV(DestroyDevice);
    LOAD_DEV(GetDeviceQueue);
    LOAD_DEV(GetDeviceQueue2);
    LOAD_DEV(CreateImage);
    LOAD_DEV(DestroyImage);
    LOAD_DEV(CreateImageView);
    LOAD_DEV(DestroyImageView);
    LOAD_DEV(CreateBuffer);
    LOAD_DEV(DestroyBuffer);
    LOAD_DEV(AllocateMemory);
    LOAD_DEV(FreeMemory);
    LOAD_DEV(BindBufferMemory);
    LOAD_DEV(BindImageMemory);
    LOAD_DEV(MapMemory);
    LOAD_DEV(UnmapMemory);
    LOAD_DEV(GetBufferMemoryRequirements);
    LOAD_DEV(GetImageMemoryRequirements);
    LOAD_DEV(CreateCommandPool);
    LOAD_DEV(DestroyCommandPool);
    LOAD_DEV(ResetCommandPool);
    LOAD_DEV(AllocateCommandBuffers);
    LOAD_DEV(FreeCommandBuffers);
    LOAD_DEV(BeginCommandBuffer);
    LOAD_DEV(EndCommandBuffer);
    LOAD_DEV(ResetCommandBuffer);
    LOAD_DEV(QueueSubmit);
    LOAD_DEV(QueueSubmit2);
    LOAD_DEV(QueueSubmit2KHR);
    LOAD_DEV(DeviceWaitIdle);
    LOAD_DEV(CreateFence);
    LOAD_DEV(DestroyFence);
    LOAD_DEV(GetFenceStatus);
    LOAD_DEV(ResetFences);
    LOAD_DEV(CreateSemaphore);
    LOAD_DEV(DestroySemaphore);
    LOAD_DEV(CreateSampler);
    LOAD_DEV(DestroySampler);
    LOAD_DEV(CreateShaderModule);
    LOAD_DEV(DestroyShaderModule);
    LOAD_DEV(CreateDescriptorSetLayout);
    LOAD_DEV(DestroyDescriptorSetLayout);
    LOAD_DEV(CreatePipelineLayout);
    LOAD_DEV(DestroyPipelineLayout);
    LOAD_DEV(CreateComputePipelines);
    LOAD_DEV(DestroyPipeline);
    LOAD_DEV(CreateDescriptorPool);
    LOAD_DEV(DestroyDescriptorPool);
    LOAD_DEV(AllocateDescriptorSets);
    LOAD_DEV(UpdateDescriptorSets);
    LOAD_DEV(CmdBindPipeline);
    LOAD_DEV(CmdBindDescriptorSets);
    LOAD_DEV(CmdPushConstants);
    LOAD_DEV(CmdDispatch);
    LOAD_DEV(CmdPipelineBarrier);
    LOAD_DEV(CmdPipelineBarrier2);
    LOAD_DEV(CmdPipelineBarrier2KHR);
    LOAD_DEV(CmdExecuteCommands);
    LOAD_DEV(CmdCopyImageToBuffer);
    LOAD_DEV(CmdCopyBufferToImage);
    LOAD_DEV(CmdCopyImage);
    LOAD_DEV(CmdBlitImage);
    LOAD_DEV(CmdClearAttachments);
    LOAD_DEV(CmdClearDepthStencilImage);
    LOAD_DEV(CmdSetViewport);
    LOAD_DEV(CmdBeginRenderPass);
    LOAD_DEV(CmdBeginRenderPass2);
    LOAD_DEV(CmdBeginRenderPass2KHR);
    LOAD_DEV(CmdBeginRendering);
    LOAD_DEV(CmdBeginRenderingKHR);
    LOAD_DEV(CreateRenderPass);
    LOAD_DEV(CreateRenderPass2);
    LOAD_DEV(CreateRenderPass2KHR);
    LOAD_DEV(DestroyRenderPass);
    LOAD_DEV(CreateFramebuffer);
    LOAD_DEV(DestroyFramebuffer);
    LOAD_DEV(CreateSwapchainKHR);
    LOAD_DEV(DestroySwapchainKHR);
    LOAD_DEV(GetSwapchainImagesKHR);
    LOAD_DEV(QueuePresentKHR);
#undef LOAD_DEV

    std::lock_guard lock(g_mutex);
    g_devices[dispatch_key(*pDevice)] = std::move(dev);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL hook_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
    std::unique_ptr<DeviceData> dev;
    {
        std::lock_guard lock(g_mutex);
        auto it = g_devices.find(dispatch_key(device));
        if (it != g_devices.end()) {
            dev = std::move(it->second);
            g_devices.erase(it);
        }
    }
    if (dev) {
        destroy_all_internal_resources(dev.get());
        if (dev->DestroyDevice) dev->DestroyDevice(device, pAllocator);
    }
}

std::pair<bool, PFN_vkVoidFunction> lookup_device_proc(const DeviceData* dev, const char* pName) {
    if (!pName) return {false, nullptr};
#define MATCH_DEV(name) \
    if (std::strcmp(pName, "vk" #name) == 0) \
        return {true, (!dev || dev->name) ? reinterpret_cast<PFN_vkVoidFunction>(hook_vk##name) : nullptr}
    MATCH_DEV(DestroyDevice);
    MATCH_DEV(GetDeviceQueue);
    MATCH_DEV(GetDeviceQueue2);
    MATCH_DEV(CreateImage);
    MATCH_DEV(DestroyImage);
    MATCH_DEV(CreateImageView);
    MATCH_DEV(DestroyImageView);
    MATCH_DEV(CreateRenderPass);
    MATCH_DEV(CreateRenderPass2);
    MATCH_DEV(CreateRenderPass2KHR);
    MATCH_DEV(DestroyRenderPass);
    MATCH_DEV(CreateFramebuffer);
    MATCH_DEV(DestroyFramebuffer);
    MATCH_DEV(CreateSwapchainKHR);
    MATCH_DEV(DestroySwapchainKHR);
    MATCH_DEV(AllocateCommandBuffers);
    MATCH_DEV(FreeCommandBuffers);
    MATCH_DEV(BeginCommandBuffer);
    MATCH_DEV(ResetCommandBuffer);
    MATCH_DEV(ResetCommandPool);
    MATCH_DEV(DestroyCommandPool);
    MATCH_DEV(CmdPipelineBarrier);
    MATCH_DEV(CmdPipelineBarrier2);
    MATCH_DEV(CmdPipelineBarrier2KHR);
    MATCH_DEV(CmdExecuteCommands);
    MATCH_DEV(QueueSubmit);
    MATCH_DEV(QueueSubmit2);
    MATCH_DEV(QueueSubmit2KHR);
    MATCH_DEV(CmdSetViewport);
    MATCH_DEV(CmdBeginRenderPass);
    MATCH_DEV(CmdBeginRenderPass2);
    MATCH_DEV(CmdBeginRenderPass2KHR);
    MATCH_DEV(CmdBeginRendering);
    MATCH_DEV(CmdBeginRenderingKHR);
    MATCH_DEV(CmdClearAttachments);
    MATCH_DEV(CmdClearDepthStencilImage);
    MATCH_DEV(QueuePresentKHR);
#undef MATCH_DEV
    return {false, nullptr};
}

} // namespace

extern "C" {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!device || !pName) return nullptr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);
    }
    DeviceData* dev = find_device(device);
    if (!dev) return nullptr;
    if (const auto [matched, fn] = lookup_device_proc(dev, pName); matched) return fn;
    if (dev->next_gdpa) return dev->next_gdpa(device, pName);
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(vkGetInstanceProcAddr);
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);
    if (std::strcmp(pName, "vkCreateInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hook_vkCreateInstance);
    if (std::strcmp(pName, "vkDestroyInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hook_vkDestroyInstance);
    if (std::strcmp(pName, "vkCreateDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hook_vkCreateDevice);

    InstanceData* inst = nullptr;
    if (instance) {
        std::lock_guard lock(g_mutex);
        auto it = g_instances.find(dispatch_key(instance));
        if (it != g_instances.end()) inst = it->second.get();
    }
    if (inst && inst->CreateWin32SurfaceKHR && std::strcmp(pName, "vkCreateWin32SurfaceKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(hook_vkCreateWin32SurfaceKHR);
    if (inst && inst->DestroySurfaceKHR && std::strcmp(pName, "vkDestroySurfaceKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(hook_vkDestroySurfaceKHR);

    // Only expose a device hook through vkGetInstanceProcAddr if the next layer/ICD actually supports it.
    if (inst && inst->next_gipa) {
        PFN_vkVoidFunction next_fn = inst->next_gipa(instance, pName);
        if (!next_fn) return nullptr;
        if (const auto [matched, hook_fn] = lookup_device_proc(nullptr, pName); matched) return hook_fn;
        return next_fn;
    }
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > 2) {
        pVersionStruct->loaderLayerInterfaceVersion = 2;
    }
    pVersionStruct->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpvReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
    } else if (reason == DLL_PROCESS_DETACH && lpvReserved == nullptr) {
        g_ipc_ring.close();
        g_config_view.close();
    }
    return TRUE;
}
