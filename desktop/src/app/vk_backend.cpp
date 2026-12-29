#include "app/internal.hpp"
#include "utils/image.hpp"
#include "utils/logger.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;

namespace upix::app {

namespace {

bool IsExtensionAvailable(const std::vector<VkExtensionProperties>& props, const char* ext) {
    for (const auto& p : props) {
        if (std::strcmp(p.extensionName, ext) == 0) return true;
    }
    return false;
}

VkPhysicalDevice SelectGuiPhysicalDevice(VkInstance instance) {
    uint32_t gpuCount = 0;
    vkEnumeratePhysicalDevices(instance, &gpuCount, nullptr);
    if (gpuCount == 0) return VK_NULL_HANDLE;
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumeratePhysicalDevices(instance, &gpuCount, gpus.data());

    for (VkPhysicalDevice dev : gpus) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(dev, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
            return dev;
    }
    for (VkPhysicalDevice dev : gpus) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(dev, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            return dev;
    }
    return gpus[0];
}

bool CaptureVkImageToPng(VkImage image, VkImageLayout currentLayout, VkFormat format,
                         uint32_t w, uint32_t h, const std::string& outPath) {
    auto& ctx = vk();
    vkDeviceWaitIdle(ctx.device);
    VkDeviceSize bufSize = static_cast<VkDeviceSize>(w) * h * 4;

    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;

    VkBufferCreateInfo bufInfo = {};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = bufSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(ctx.device, &bufInfo, ctx.allocator, &stagingBuf) != VK_SUCCESS) return false;

    VkMemoryRequirements memReq;
    vkGetBufferMemoryRequirements(ctx.device, stagingBuf, &memReq);
    uint32_t memIdx = findMemoryType(memReq.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (memIdx == UINT32_MAX) {
        vkDestroyBuffer(ctx.device, stagingBuf, ctx.allocator);
        return false;
    }
    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = memIdx;
    if (vkAllocateMemory(ctx.device, &allocInfo, ctx.allocator, &stagingMem) != VK_SUCCESS) {
        vkDestroyBuffer(ctx.device, stagingBuf, ctx.allocator);
        return false;
    }
    vkBindBufferMemory(ctx.device, stagingBuf, stagingMem, 0);

    vkResetFences(ctx.device, 1, &ctx.uploadFence);
    vkResetCommandPool(ctx.device, ctx.uploadPool, 0);
    VkCommandBufferBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(ctx.uploadCmd, &beginInfo);

    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = currentLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(ctx.uploadCmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(ctx.uploadCmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuf, 1, &region);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = currentLayout;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(ctx.uploadCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(ctx.uploadCmd);
    VkSubmitInfo submit = {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &ctx.uploadCmd;
    vkQueueSubmit(ctx.queue, 1, &submit, ctx.uploadFence);
    vkWaitForFences(ctx.device, 1, &ctx.uploadFence, VK_TRUE, UINT64_MAX);

    void* mapped = nullptr;
    vkMapMemory(ctx.device, stagingMem, 0, bufSize, 0, &mapped);
    upix::Image img(static_cast<int>(w), static_cast<int>(h), 3);
    const uint8_t* src = static_cast<const uint8_t*>(mapped);
    uint8_t* dst = img.data();
    const bool isBgra = (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB);
    for (uint32_t i = 0; i < w * h; ++i) {
        if (isBgra) {
            dst[i * 3 + 0] = src[i * 4 + 2];
            dst[i * 3 + 1] = src[i * 4 + 1];
            dst[i * 3 + 2] = src[i * 4 + 0];
        } else {
            dst[i * 3 + 0] = src[i * 4 + 0];
            dst[i * 3 + 1] = src[i * 4 + 1];
            dst[i * 3 + 2] = src[i * 4 + 2];
        }
    }
    vkUnmapMemory(ctx.device, stagingMem);
    vkDestroyBuffer(ctx.device, stagingBuf, ctx.allocator);
    vkFreeMemory(ctx.device, stagingMem, ctx.allocator);

    std::error_code ec;
    fs::path p(outPath);
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    auto saved = img.save(outPath);
    return saved.has_value();
}

} // namespace

VkContext& vk() {
    static VkContext ctx;
    return ctx;
}

void checkVkResult(VkResult err) {
    if (err == VK_SUCCESS) return;
    LOG_ERROR("Vulkan", "VkResult = {}", static_cast<int>(err));
    if (err < 0) std::abort();
}

uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(vk().physicalDevice, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((typeFilter & (1 << i)) && (memProps.memoryTypes[i].propertyFlags & properties) == properties)
            return i;
    }
    return UINT32_MAX;
}

bool createDeviceLocalImage2D(uint32_t width, uint32_t height, VkFormat format,
                              VkImageUsageFlags usage, VkImage& outImage,
                              VkDeviceMemory& outMemory, VkImageView& outView) {
    outImage = VK_NULL_HANDLE;
    outMemory = VK_NULL_HANDLE;
    outView = VK_NULL_HANDLE;
    if (width == 0 || height == 0) return false;

    auto& ctx = vk();
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    auto cleanup = [&]() {
        if (view != VK_NULL_HANDLE) vkDestroyImageView(ctx.device, view, ctx.allocator);
        if (image != VK_NULL_HANDLE) vkDestroyImage(ctx.device, image, ctx.allocator);
        if (memory != VK_NULL_HANDLE) vkFreeMemory(ctx.device, memory, ctx.allocator);
    };

    VkImageCreateInfo imgInfo = {};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = format;
    imgInfo.extent = {width, height, 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = usage;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(ctx.device, &imgInfo, ctx.allocator, &image) != VK_SUCCESS) {
        cleanup();
        return false;
    }

    VkMemoryRequirements memReq;
    vkGetImageMemoryRequirements(ctx.device, image, &memReq);
    uint32_t memIdx = findMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memIdx == UINT32_MAX) {
        cleanup();
        return false;
    }

    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = memIdx;
    if (vkAllocateMemory(ctx.device, &allocInfo, ctx.allocator, &memory) != VK_SUCCESS ||
        vkBindImageMemory(ctx.device, image, memory, 0) != VK_SUCCESS) {
        cleanup();
        return false;
    }

    VkImageViewCreateInfo viewInfo = {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(ctx.device, &viewInfo, ctx.allocator, &view) != VK_SUCCESS) {
        cleanup();
        return false;
    }

    outImage = image;
    outMemory = memory;
    outView = view;
    return true;
}

bool setupVulkan(std::vector<const char*> instanceExtensions, bool withSwapchain) {
    auto& ctx = vk();
    auto failInit = [&](const char* step, VkResult err = VK_SUCCESS) -> bool {
        if (err != VK_SUCCESS) {
            LOG_ERROR("Vulkan", "{} failed (VkResult = {})", step, static_cast<int>(err));
        } else {
            LOG_ERROR("Vulkan", "{} failed", step);
        }
        cleanupVulkan();
        return false;
    };

    VkResult err = VK_SUCCESS;
    VkInstanceCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;

    uint32_t propsCount = 0;
    err = vkEnumerateInstanceExtensionProperties(nullptr, &propsCount, nullptr);
    if (err != VK_SUCCESS) return failInit("vkEnumerateInstanceExtensionProperties", err);
    std::vector<VkExtensionProperties> props(propsCount);
    if (propsCount > 0) {
        err = vkEnumerateInstanceExtensionProperties(nullptr, &propsCount, props.data());
        if (err != VK_SUCCESS) return failInit("vkEnumerateInstanceExtensionProperties", err);
    }

    if (IsExtensionAvailable(props, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME))
        instanceExtensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
#ifdef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
    if (IsExtensionAvailable(props, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        instanceExtensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        createInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif

    createInfo.enabledExtensionCount = static_cast<uint32_t>(instanceExtensions.size());
    createInfo.ppEnabledExtensionNames = instanceExtensions.empty() ? nullptr : instanceExtensions.data();
    err = vkCreateInstance(&createInfo, ctx.allocator, &ctx.instance);
    if (err != VK_SUCCESS || ctx.instance == VK_NULL_HANDLE) return failInit("vkCreateInstance", err);

    ctx.physicalDevice = SelectGuiPhysicalDevice(ctx.instance);
    if (ctx.physicalDevice == VK_NULL_HANDLE) return failInit("SelectGuiPhysicalDevice (no physical devices)");

    ctx.queueFamily = ImGui_ImplVulkanH_SelectQueueFamilyIndex(ctx.physicalDevice);
    if (ctx.queueFamily == static_cast<uint32_t>(-1)) {
        return failInit("ImGui_ImplVulkanH_SelectQueueFamilyIndex (no graphics queue)");
    }
    {
        VkPhysicalDeviceProperties devPropsLimits{};
        vkGetPhysicalDeviceProperties(ctx.physicalDevice, &devPropsLimits);
        ctx.optimalBufferCopyOffsetAlignment =
            std::max<VkDeviceSize>(1, devPropsLimits.limits.optimalBufferCopyOffsetAlignment);
    }

    uint32_t devPropsCount = 0;
    err = vkEnumerateDeviceExtensionProperties(ctx.physicalDevice, nullptr, &devPropsCount, nullptr);
    if (err != VK_SUCCESS) return failInit("vkEnumerateDeviceExtensionProperties", err);
    std::vector<VkExtensionProperties> devProps(devPropsCount);
    if (devPropsCount > 0) {
        err = vkEnumerateDeviceExtensionProperties(ctx.physicalDevice, nullptr, &devPropsCount, devProps.data());
        if (err != VK_SUCCESS) return failInit("vkEnumerateDeviceExtensionProperties", err);
    }

    std::vector<const char*> deviceExtensions;
    if (withSwapchain) {
        if (!IsExtensionAvailable(devProps, "VK_KHR_swapchain")) {
            return failInit("VK_KHR_swapchain not supported by selected physical device");
        }
        deviceExtensions.push_back("VK_KHR_swapchain");
    }

    // MoltenVK requires VK_KHR_portability_subset whenever the device advertises it;
    // check by string so vulkan_beta.h is not needed.
    if (IsExtensionAvailable(devProps, "VK_KHR_portability_subset"))
        deviceExtensions.push_back("VK_KHR_portability_subset");

    const float queuePriority[] = {1.0f};
    VkDeviceQueueCreateInfo queueInfo[1] = {};
    queueInfo[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo[0].queueFamilyIndex = ctx.queueFamily;
    queueInfo[0].queueCount = 1;
    queueInfo[0].pQueuePriorities = queuePriority;

    VkDeviceCreateInfo devInfo = {};
    devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    devInfo.queueCreateInfoCount = 1;
    devInfo.pQueueCreateInfos = queueInfo;
    devInfo.enabledExtensionCount = static_cast<uint32_t>(deviceExtensions.size());
    devInfo.ppEnabledExtensionNames = deviceExtensions.empty() ? nullptr : deviceExtensions.data();
    err = vkCreateDevice(ctx.physicalDevice, &devInfo, ctx.allocator, &ctx.device);
    if (err != VK_SUCCESS || ctx.device == VK_NULL_HANDLE) return failInit("vkCreateDevice", err);
    vkGetDeviceQueue(ctx.device, ctx.queueFamily, 0, &ctx.queue);

    VkCommandPoolCreateInfo poolInfo = {};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = ctx.queueFamily;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    err = vkCreateCommandPool(ctx.device, &poolInfo, ctx.allocator, &ctx.uploadPool);
    if (err != VK_SUCCESS) return failInit("vkCreateCommandPool", err);

    VkCommandBufferAllocateInfo cmdAlloc = {};
    cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAlloc.commandPool = ctx.uploadPool;
    cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAlloc.commandBufferCount = 1;
    err = vkAllocateCommandBuffers(ctx.device, &cmdAlloc, &ctx.uploadCmd);
    if (err != VK_SUCCESS) return failInit("vkAllocateCommandBuffers", err);

    VkFenceCreateInfo fenceInfo = {};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    err = vkCreateFence(ctx.device, &fenceInfo, ctx.allocator, &ctx.uploadFence);
    if (err != VK_SUCCESS) return failInit("vkCreateFence", err);

    auto makeSampler = [&](VkFilter filter, VkSamplerMipmapMode mipMode, VkSamplerAddressMode addr,
                           VkSampler& outSampler) -> bool {
        VkSamplerCreateInfo sInfo = {};
        sInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sInfo.magFilter = filter;
        sInfo.minFilter = filter;
        sInfo.mipmapMode = mipMode;
        sInfo.addressModeU = addr;
        sInfo.addressModeV = addr;
        sInfo.addressModeW = addr;
        sInfo.maxAnisotropy = 1.0f;
        const VkResult sampErr = vkCreateSampler(ctx.device, &sInfo, ctx.allocator, &outSampler);
        if (sampErr != VK_SUCCESS) {
            return failInit("vkCreateSampler", sampErr);
        }
        return true;
    };
    if (!makeSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                     ctx.linearSampler)) {
        return false;
    }
    if (!makeSampler(VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                     ctx.nearestSampler)) {
        return false;
    }
    if (!makeSampler(VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT,
                     ctx.repeatNearestSampler)) {
        return false;
    }
    return true;
}

bool setupVulkanWindow(ImGui_ImplVulkanH_Window* wd, VkSurfaceKHR surface, int width, int height,
                       VkImageUsageFlags extraUsage) {
    auto& ctx = vk();
    VkBool32 res = VK_FALSE;
    const VkResult err = vkGetPhysicalDeviceSurfaceSupportKHR(ctx.physicalDevice, ctx.queueFamily, surface, &res);
    if (err != VK_SUCCESS || res != VK_TRUE) {
        LOG_ERROR("Vulkan", "No WSI support on physical device (VkResult = {}, supported = {})", static_cast<int>(err),
                  static_cast<int>(res));
        if (surface != VK_NULL_HANDLE && ctx.instance != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(ctx.instance, surface, ctx.allocator);
        }
        wd->Surface = VK_NULL_HANDLE;
        return false;
    }

    wd->Surface = surface;

    const VkFormat requestSurfaceImageFormat[] = {
        VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_B8G8R8_UNORM, VK_FORMAT_R8G8B8_UNORM
    };
    const VkColorSpaceKHR requestSurfaceColorSpace = VK_COLORSPACE_SRGB_NONLINEAR_KHR;
    wd->SurfaceFormat = ImGui_ImplVulkanH_SelectSurfaceFormat(
        ctx.physicalDevice, wd->Surface, requestSurfaceImageFormat,
        static_cast<size_t>(IM_ARRAYSIZE(requestSurfaceImageFormat)), requestSurfaceColorSpace);

    VkPresentModeKHR presentModes[] = {VK_PRESENT_MODE_FIFO_KHR};
    wd->PresentMode = ImGui_ImplVulkanH_SelectPresentMode(
        ctx.physicalDevice, wd->Surface, &presentModes[0], IM_ARRAYSIZE(presentModes));

    ImGui_ImplVulkanH_CreateOrResizeWindow(
        ctx.instance, ctx.physicalDevice, ctx.device, wd, ctx.queueFamily,
        ctx.allocator, width, height, ctx.minImageCount, extraUsage);
    return true;
}

void cleanupVulkanWindow() {
    auto& ctx = vk();
    if (ctx.instance != VK_NULL_HANDLE && ctx.device != VK_NULL_HANDLE) {
        ImGui_ImplVulkanH_DestroyWindow(ctx.instance, ctx.device, &ctx.mainWindowData, ctx.allocator);
    }
    ctx.mainWindowData = ImGui_ImplVulkanH_Window{};
}

void cleanupVulkan() {
    auto& ctx = vk();
    ctx.pendingUploads.clear();
    if (ctx.device != VK_NULL_HANDLE) {
        destroyStagingBuffersImmediate();
        if (ctx.linearSampler) {
            vkDestroySampler(ctx.device, ctx.linearSampler, ctx.allocator);
            ctx.linearSampler = VK_NULL_HANDLE;
        }
        if (ctx.nearestSampler) {
            vkDestroySampler(ctx.device, ctx.nearestSampler, ctx.allocator);
            ctx.nearestSampler = VK_NULL_HANDLE;
        }
        if (ctx.repeatNearestSampler) {
            vkDestroySampler(ctx.device, ctx.repeatNearestSampler, ctx.allocator);
            ctx.repeatNearestSampler = VK_NULL_HANDLE;
        }
        if (ctx.uploadFence) {
            vkDestroyFence(ctx.device, ctx.uploadFence, ctx.allocator);
            ctx.uploadFence = VK_NULL_HANDLE;
        }
        if (ctx.uploadPool) {
            vkDestroyCommandPool(ctx.device, ctx.uploadPool, ctx.allocator);
            ctx.uploadPool = VK_NULL_HANDLE;
        }
        ctx.uploadCmd = VK_NULL_HANDLE;
        vkDestroyDevice(ctx.device, ctx.allocator);
        ctx.device = VK_NULL_HANDLE;
    }
    ctx.queue = VK_NULL_HANDLE;
    ctx.physicalDevice = VK_NULL_HANDLE;
    ctx.queueFamily = static_cast<uint32_t>(-1);
    if (ctx.instance != VK_NULL_HANDLE) {
        vkDestroyInstance(ctx.instance, ctx.allocator);
        ctx.instance = VK_NULL_HANDLE;
    }
}

void frameRender(ImGui_ImplVulkanH_Window* wd, ImDrawData* drawData) {
    auto& ctx = vk();
    const auto semIdx = static_cast<int>(wd->SemaphoreIndex);
    VkSemaphore imageAcquiredSemaphore = wd->FrameSemaphores[semIdx].ImageAcquiredSemaphore;
    VkSemaphore renderCompleteSemaphore = wd->FrameSemaphores[semIdx].RenderCompleteSemaphore;
    VkResult err = vkAcquireNextImageKHR(ctx.device, wd->Swapchain, UINT64_MAX,
                                         imageAcquiredSemaphore, VK_NULL_HANDLE, &wd->FrameIndex);
    if (err == VK_ERROR_OUT_OF_DATE_KHR || err == VK_SUBOPTIMAL_KHR)
        ctx.swapChainRebuild = true;
    if (err == VK_ERROR_OUT_OF_DATE_KHR)
        return;
    if (err != VK_SUBOPTIMAL_KHR)
        checkVkResult(err);

    ImGui_ImplVulkanH_Frame* fd = &wd->Frames[static_cast<int>(wd->FrameIndex)];
    {
        err = vkWaitForFences(ctx.device, 1, &fd->Fence, VK_TRUE, UINT64_MAX);
        checkVkResult(err);
        err = vkResetFences(ctx.device, 1, &fd->Fence);
        checkVkResult(err);
    }
    {
        err = vkResetCommandPool(ctx.device, fd->CommandPool, 0);
        checkVkResult(err);
        VkCommandBufferBeginInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        info.flags |= VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        err = vkBeginCommandBuffer(fd->CommandBuffer, &info);
        checkVkResult(err);
    }
    recordPendingTextureUploads(fd->CommandBuffer);
    {
        VkRenderPassBeginInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        info.renderPass = wd->RenderPass;
        info.framebuffer = fd->Framebuffer;
        info.renderArea.extent.width = static_cast<uint32_t>(wd->Width);
        info.renderArea.extent.height = static_cast<uint32_t>(wd->Height);
        info.clearValueCount = 1;
        info.pClearValues = &wd->ClearValue;
        vkCmdBeginRenderPass(fd->CommandBuffer, &info, VK_SUBPASS_CONTENTS_INLINE);
    }

    ImGui_ImplVulkan_RenderDrawData(drawData, fd->CommandBuffer);
    vkCmdEndRenderPass(fd->CommandBuffer);

    {
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &imageAcquiredSemaphore;
        info.pWaitDstStageMask = &waitStage;
        info.commandBufferCount = 1;
        info.pCommandBuffers = &fd->CommandBuffer;
        info.signalSemaphoreCount = 1;
        info.pSignalSemaphores = &renderCompleteSemaphore;

        err = vkEndCommandBuffer(fd->CommandBuffer);
        checkVkResult(err);
        err = vkQueueSubmit(ctx.queue, 1, &info, fd->Fence);
        checkVkResult(err);
    }
}

void framePresent(ImGui_ImplVulkanH_Window* wd) {
    auto& ctx = vk();
    if (ctx.swapChainRebuild) return;
    VkSemaphore renderCompleteSemaphore =
        wd->FrameSemaphores[static_cast<int>(wd->SemaphoreIndex)].RenderCompleteSemaphore;
    VkPresentInfoKHR info = {};
    info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    info.waitSemaphoreCount = 1;
    info.pWaitSemaphores = &renderCompleteSemaphore;
    info.swapchainCount = 1;
    info.pSwapchains = &wd->Swapchain;
    info.pImageIndices = &wd->FrameIndex;
    VkResult err = vkQueuePresentKHR(ctx.queue, &info);
    if (err == VK_ERROR_OUT_OF_DATE_KHR || err == VK_SUBOPTIMAL_KHR)
        ctx.swapChainRebuild = true;
    if (err == VK_ERROR_OUT_OF_DATE_KHR)
        return;
    if (err != VK_SUBOPTIMAL_KHR)
        checkVkResult(err);
    wd->SemaphoreIndex = (wd->SemaphoreIndex + 1) % wd->SemaphoreCount;
}

bool captureSwapchainToPng(ImGui_ImplVulkanH_Window* wd, const std::string& outPath) {
    ImGui_ImplVulkanH_Frame* fd = &wd->Frames[static_cast<int>(wd->FrameIndex)];
    return CaptureVkImageToPng(fd->Backbuffer, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                               wd->SurfaceFormat.format, static_cast<uint32_t>(wd->Width),
                               static_cast<uint32_t>(wd->Height), outPath);
}

void createOffscreenTarget(OffscreenTarget* ot, uint32_t w, uint32_t h) {
    auto& ctx = vk();
    ot->width = w;
    ot->height = h;
    ot->format = VK_FORMAT_R8G8B8A8_UNORM;

    if (!createDeviceLocalImage2D(
            w, h, ot->format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            ot->image, ot->memory, ot->view)) {
        LOG_ERROR("Vulkan", "Failed to create 2D image resources for offscreen target");
        std::abort();
    }

    VkAttachmentDescription attachment = {};
    attachment.format = ot->format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef = {};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkSubpassDependency dep = {};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpInfo = {};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 1;
    rpInfo.pAttachments = &attachment;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 1;
    rpInfo.pDependencies = &dep;
    checkVkResult(vkCreateRenderPass(ctx.device, &rpInfo, ctx.allocator, &ot->renderPass));

    VkFramebufferCreateInfo fbInfo = {};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = ot->renderPass;
    fbInfo.attachmentCount = 1;
    fbInfo.pAttachments = &ot->view;
    fbInfo.width = w;
    fbInfo.height = h;
    fbInfo.layers = 1;
    checkVkResult(vkCreateFramebuffer(ctx.device, &fbInfo, ctx.allocator, &ot->framebuffer));

    VkCommandPoolCreateInfo poolInfo = {};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = ctx.queueFamily;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    checkVkResult(vkCreateCommandPool(ctx.device, &poolInfo, ctx.allocator, &ot->commandPool));

    VkCommandBufferAllocateInfo cmdAlloc = {};
    cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAlloc.commandPool = ot->commandPool;
    cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAlloc.commandBufferCount = 1;
    checkVkResult(vkAllocateCommandBuffers(ctx.device, &cmdAlloc, &ot->commandBuffer));

    VkFenceCreateInfo fenceInfo = {};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    checkVkResult(vkCreateFence(ctx.device, &fenceInfo, ctx.allocator, &ot->fence));
}

void destroyOffscreenTarget(OffscreenTarget* ot) {
    auto& ctx = vk();
    if (ot->fence) vkDestroyFence(ctx.device, ot->fence, ctx.allocator);
    if (ot->commandPool) vkDestroyCommandPool(ctx.device, ot->commandPool, ctx.allocator);
    if (ot->framebuffer) vkDestroyFramebuffer(ctx.device, ot->framebuffer, ctx.allocator);
    if (ot->renderPass) vkDestroyRenderPass(ctx.device, ot->renderPass, ctx.allocator);
    if (ot->view) vkDestroyImageView(ctx.device, ot->view, ctx.allocator);
    if (ot->image) vkDestroyImage(ctx.device, ot->image, ctx.allocator);
    if (ot->memory) vkFreeMemory(ctx.device, ot->memory, ctx.allocator);
    *ot = OffscreenTarget{};
}

void offscreenFrameRender(OffscreenTarget* ot, ImDrawData* drawData) {
    auto& ctx = vk();
    checkVkResult(vkWaitForFences(ctx.device, 1, &ot->fence, VK_TRUE, UINT64_MAX));
    checkVkResult(vkResetFences(ctx.device, 1, &ot->fence));
    checkVkResult(vkResetCommandPool(ctx.device, ot->commandPool, 0));

    VkCommandBufferBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    checkVkResult(vkBeginCommandBuffer(ot->commandBuffer, &beginInfo));

    recordPendingTextureUploads(ot->commandBuffer);

    VkRenderPassBeginInfo rpBegin = {};
    rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpBegin.renderPass = ot->renderPass;
    rpBegin.framebuffer = ot->framebuffer;
    rpBegin.renderArea.extent = {ot->width, ot->height};
    rpBegin.clearValueCount = 1;
    rpBegin.pClearValues = &ot->clearValue;
    vkCmdBeginRenderPass(ot->commandBuffer, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    ImGui_ImplVulkan_RenderDrawData(drawData, ot->commandBuffer);
    vkCmdEndRenderPass(ot->commandBuffer);
    checkVkResult(vkEndCommandBuffer(ot->commandBuffer));

    VkSubmitInfo submit = {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &ot->commandBuffer;
    checkVkResult(vkQueueSubmit(ctx.queue, 1, &submit, ot->fence));
}

bool captureOffscreenToPng(OffscreenTarget* ot, const std::string& outPath) {
    checkVkResult(vkWaitForFences(vk().device, 1, &ot->fence, VK_TRUE, UINT64_MAX));
    return CaptureVkImageToPng(ot->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                               ot->format, ot->width, ot->height, outPath);
}

bool captureDrawDataToTexture(ImDrawData* drawData, uint32_t w, uint32_t h, VkFormat format,
                              VkClearValue clearValue, upix::views::VulkanTexture& outTex) {
    if (!drawData || w == 0 || h == 0) return false;
    auto& ctx = vk();
    queueDestroyVulkanTexture(outTex);

    upix::views::VulkanTexture tex;
    if (!createDeviceLocalImage2D(
            w, h, format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            tex.image, tex.memory, tex.view)) {
        return false;
    }

    tex.sampler = ctx.linearSampler;
    tex.ownsSamplers = false;
    if (tex.sampler == VK_NULL_HANDLE) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }

    VkAttachmentDescription attachment = {};
    attachment.format = format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkAttachmentReference colorRef = {};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkSubpassDependency deps[2] = {};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo rpInfo = {};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 1;
    rpInfo.pAttachments = &attachment;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 2;
    rpInfo.pDependencies = deps;

    VkRenderPass rp = VK_NULL_HANDLE;
    if (vkCreateRenderPass(ctx.device, &rpInfo, ctx.allocator, &rp) != VK_SUCCESS) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }

    VkFramebufferCreateInfo fbInfo = {};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = rp;
    fbInfo.attachmentCount = 1;
    fbInfo.pAttachments = &tex.view;
    fbInfo.width = w;
    fbInfo.height = h;
    fbInfo.layers = 1;

    VkFramebuffer fb = VK_NULL_HANDLE;
    if (vkCreateFramebuffer(ctx.device, &fbInfo, ctx.allocator, &fb) != VK_SUCCESS) {
        vkDestroyRenderPass(ctx.device, rp, ctx.allocator);
        destroyVulkanTextureImmediate(tex);
        return false;
    }

    checkVkResult(vkResetFences(ctx.device, 1, &ctx.uploadFence));
    checkVkResult(vkResetCommandPool(ctx.device, ctx.uploadPool, 0));

    VkCommandBufferBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    checkVkResult(vkBeginCommandBuffer(ctx.uploadCmd, &beginInfo));

    if (!ctx.pendingUploads.empty()) {
        recordPendingTextureUploads(ctx.uploadCmd);
    }

    VkRenderPassBeginInfo rpBegin = {};
    rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpBegin.renderPass = rp;
    rpBegin.framebuffer = fb;
    rpBegin.renderArea.extent = {w, h};
    rpBegin.clearValueCount = 1;
    rpBegin.pClearValues = &clearValue;
    vkCmdBeginRenderPass(ctx.uploadCmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    ImGui_ImplVulkan_RenderDrawData(drawData, ctx.uploadCmd);
    vkCmdEndRenderPass(ctx.uploadCmd);
    checkVkResult(vkEndCommandBuffer(ctx.uploadCmd));

    VkSubmitInfo submit = {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &ctx.uploadCmd;
    checkVkResult(vkQueueSubmit(ctx.queue, 1, &submit, ctx.uploadFence));
    checkVkResult(vkWaitForFences(ctx.device, 1, &ctx.uploadFence, VK_TRUE, UINT64_MAX));

    vkDestroyFramebuffer(ctx.device, fb, ctx.allocator);
    vkDestroyRenderPass(ctx.device, rp, ctx.allocator);

    tex.desc = ImGui_ImplVulkan_AddTexture(tex.sampler, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    tex.width = static_cast<int>(w);
    tex.height = static_cast<int>(h);
    outTex = tex;
    return true;
}

} // namespace upix::app
