// app/internal.hpp — shared Vulkan, texture, audit, and window-asset declarations for desktop main.
#pragma once

#include "app_state.hpp"
#include "views/common.hpp"

#include "imgui.h"
#include "backends/imgui_impl_vulkan.h"

#include <SDL3/SDL.h>
#include <vulkan/vulkan.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace upix::app {

struct OffscreenTarget {
    uint32_t width = 1280;
    uint32_t height = 840;
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkClearValue clearValue{};
};

struct StagingSlot {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize capacity = 0;
    VkDeviceSize used = 0;
    void* mapped = nullptr;
    uint64_t lastUsedFrame = UINT64_MAX;
};

struct PendingTextureUpload {
    VkBuffer srcBuffer = VK_NULL_HANDLE;
    VkDeviceSize srcOffset = 0;
    VkImage dstImage = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct VkContext {
    VkAllocationCallbacks* allocator = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queueFamily = static_cast<uint32_t>(-1);
    VkQueue queue = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    ImGui_ImplVulkanH_Window mainWindowData{};
    uint32_t minImageCount = 2;
    bool swapChainRebuild = false;
    bool offscreenMode = false;

    OffscreenTarget offscreen;

    // Dedicated upload command pool + fence (isolated from swapchain frame pools)
    VkCommandPool uploadPool = VK_NULL_HANDLE;
    VkCommandBuffer uploadCmd = VK_NULL_HANDLE;
    VkFence uploadFence = VK_NULL_HANDLE;

    // Shared samplers & per-frame persistently mapped staging ring
    VkSampler linearSampler = VK_NULL_HANDLE;
    VkSampler nearestSampler = VK_NULL_HANDLE;
    VkSampler repeatNearestSampler = VK_NULL_HANDLE;
    VkDeviceSize optimalBufferCopyOffsetAlignment = 4;
    std::vector<StagingSlot> stagingRing;
    std::vector<PendingTextureUpload> pendingUploads;
    std::chrono::steady_clock::time_point lastStagingUploadAt{};

    uint64_t frameCounter = 0;
};

VkContext& vk();

// vk_backend.cpp
void checkVkResult(VkResult err);
uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties);
bool createDeviceLocalImage2D(uint32_t width, uint32_t height, VkFormat format,
                              VkImageUsageFlags usage, VkImage& outImage,
                              VkDeviceMemory& outMemory, VkImageView& outView);
bool setupVulkan(std::vector<const char*> instanceExtensions, bool withSwapchain);
bool setupVulkanWindow(ImGui_ImplVulkanH_Window* wd, VkSurfaceKHR surface, int width, int height,
                       VkImageUsageFlags extraUsage);
void cleanupVulkanWindow();
void cleanupVulkan();
void frameRender(ImGui_ImplVulkanH_Window* wd, ImDrawData* drawData);
void framePresent(ImGui_ImplVulkanH_Window* wd);
bool captureSwapchainToPng(ImGui_ImplVulkanH_Window* wd, const std::string& outPath);
void createOffscreenTarget(OffscreenTarget* ot, uint32_t w, uint32_t h);
void destroyOffscreenTarget(OffscreenTarget* ot);
void offscreenFrameRender(OffscreenTarget* ot, ImDrawData* drawData);
bool captureOffscreenToPng(OffscreenTarget* ot, const std::string& outPath);
bool captureDrawDataToTexture(ImDrawData* drawData, uint32_t w, uint32_t h, VkFormat format,
                              VkClearValue clearValue, upix::views::VulkanTexture& outTex);

// vk_texture.cpp
void destroyVulkanTextureImmediate(upix::views::VulkanTexture& tex);
void destroyStagingBuffersImmediate();
bool hasOversizedStagingBuffers();
void reclaimStagingBuffersForIdle();
void reclaimStagingBuffersOnNonVisible();
void flushDestroyQueue(bool forceAll = false);
void queueDestroyVulkanTexture(upix::views::VulkanTexture& tex);
void recordPendingTextureUploads(VkCommandBuffer cmd);
void setTextureWakeupCallback(std::function<void()> cb);
void shutdownAsyncTextureWorker();
bool ensureStageTextures(upix::views::UiViewState& ui, const upix::gui::Snapshot& snap,
                         bool syncUpload = false);

// audit_runner.cpp
bool runAuditMotion(ImGui_ImplVulkanH_Window* wd, OffscreenTarget* ot, SDL_Window* window,
                    upix::gui::AppState& app, upix::views::UiViewState& ui,
                    std::optional<bool> themeOverride, float offscreenScale = 1.0f);

// window_assets.cpp
void loadUiFonts(ImGuiIO& io, upix::views::UiViewState& ui);
void releaseUiFontPages(const upix::views::UiViewState& ui);
void unmapUiFonts(upix::views::UiViewState& ui);
SDL_Surface* createUpixWindowIcon();
SDL_HitTestResult SDLCALL windowHitTestCallback(SDL_Window* win, const SDL_Point* area, void* data);
void getWindowPixelScale(SDL_Window* window, int& outWinW, int& outWinH,
                         int& outFbW, int& outFbH, float& outScaleX, float& outScaleY);
void installSdlImeScaleWrapper(SDL_Window* window);
void syncImGuiStyleScale(float dpiScale);
void beginSdlPhysicalFrame(SDL_Window* window, bool scanAllQueuedEvents = true);

// notice_toast.cpp
void renderNoticeToast(ImDrawList* rootDl, ImVec2 winSize, upix::views::UiViewState& ui,
                       upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                       int& redrawFrames);

} // namespace upix::app
