#include "app/image_scale.hpp"
#include "app/internal.hpp"
#include "utils/image.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;

namespace upix::app {

namespace {

using upix::views::UiViewState;
using upix::views::VulkanTexture;

struct PendingTexDestroy {
    VulkanTexture tex;
    uint64_t retireFrame = 0;
};

std::vector<PendingTexDestroy> g_DestroyQueue;

bool UploadVulkanTextureFromRgba(std::vector<uint8_t> rgba, int w, int h,
                                 VulkanTexture& outTex, bool withNearest = false) {
    if (w <= 0 || h <= 0 || rgba.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4) return false;
    // Last-line guard: a VkImage may never exceed kMaxTextureDim. Callers have
    // already capped to the stage/thumbnail budget, so this is a no-op there.
    downscaleRgba(rgba, w, h, kMaxTextureDim);

    auto& ctx = vk();
    queueDestroyVulkanTexture(outTex);
    VulkanTexture tex;
    VkDeviceSize uploadSize = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * 4;

    VkImageCreateInfo imgInfo = {};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imgInfo.extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(ctx.device, &imgInfo, ctx.allocator, &tex.image) != VK_SUCCESS) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }

    VkMemoryRequirements imgReq;
    vkGetImageMemoryRequirements(ctx.device, tex.image, &imgReq);
    uint32_t imgMemIdx = findMemoryType(imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imgMemIdx == UINT32_MAX) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }
    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = imgReq.size;
    allocInfo.memoryTypeIndex = imgMemIdx;
    if (vkAllocateMemory(ctx.device, &allocInfo, ctx.allocator, &tex.memory) != VK_SUCCESS) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }
    if (vkBindImageMemory(ctx.device, tex.image, tex.memory, 0) != VK_SUCCESS) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }

    VkImageViewCreateInfo viewInfo = {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = tex.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(ctx.device, &viewInfo, ctx.allocator, &tex.view) != VK_SUCCESS) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }

    VkSamplerCreateInfo sampInfo = {};
    sampInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampInfo.magFilter = VK_FILTER_LINEAR;
    sampInfo.minFilter = VK_FILTER_LINEAR;
    sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.maxAnisotropy = 1.0f;
    if (vkCreateSampler(ctx.device, &sampInfo, ctx.allocator, &tex.sampler) != VK_SUCCESS) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }
    if (withNearest) {
        VkSamplerCreateInfo nearInfo = {};
        nearInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        nearInfo.magFilter = VK_FILTER_NEAREST;
        nearInfo.minFilter = VK_FILTER_NEAREST;
        nearInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        nearInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearInfo.maxAnisotropy = 1.0f;
        if (vkCreateSampler(ctx.device, &nearInfo, ctx.allocator, &tex.samplerNearest) != VK_SUCCESS) {
            destroyVulkanTextureImmediate(tex);
            return false;
        }
    }

    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bufInfo = {};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = uploadSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(ctx.device, &bufInfo, ctx.allocator, &stagingBuf) != VK_SUCCESS) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }

    VkMemoryRequirements bufReq;
    vkGetBufferMemoryRequirements(ctx.device, stagingBuf, &bufReq);
    uint32_t bufMemIdx = findMemoryType(bufReq.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (bufMemIdx == UINT32_MAX) {
        vkDestroyBuffer(ctx.device, stagingBuf, ctx.allocator);
        destroyVulkanTextureImmediate(tex);
        return false;
    }
    allocInfo.allocationSize = bufReq.size;
    allocInfo.memoryTypeIndex = bufMemIdx;
    if (vkAllocateMemory(ctx.device, &allocInfo, ctx.allocator, &stagingMem) != VK_SUCCESS) {
        vkDestroyBuffer(ctx.device, stagingBuf, ctx.allocator);
        destroyVulkanTextureImmediate(tex);
        return false;
    }
    vkBindBufferMemory(ctx.device, stagingBuf, stagingMem, 0);

    void* mapped = nullptr;
    vkMapMemory(ctx.device, stagingMem, 0, uploadSize, 0, &mapped);
    std::memcpy(mapped, rgba.data(), uploadSize);
    vkUnmapMemory(ctx.device, stagingMem);

    vkResetFences(ctx.device, 1, &ctx.uploadFence);
    vkResetCommandPool(ctx.device, ctx.uploadPool, 0);
    VkCommandBufferBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(ctx.uploadCmd, &beginInfo);

    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.image = tex.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(ctx.uploadCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    vkCmdCopyBufferToImage(ctx.uploadCmd, stagingBuf, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(ctx.uploadCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(ctx.uploadCmd);
    VkSubmitInfo submit = {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &ctx.uploadCmd;
    vkQueueSubmit(ctx.queue, 1, &submit, ctx.uploadFence);
    vkWaitForFences(ctx.device, 1, &ctx.uploadFence, VK_TRUE, UINT64_MAX);

    vkDestroyBuffer(ctx.device, stagingBuf, ctx.allocator);
    vkFreeMemory(ctx.device, stagingMem, ctx.allocator);

    tex.desc = ImGui_ImplVulkan_AddTexture(tex.sampler, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (withNearest) {
        tex.descNearest = ImGui_ImplVulkan_AddTexture(
            tex.samplerNearest, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    tex.width = w;
    tex.height = h;
    outTex = tex;
    return true;
}

bool LoadVulkanTextureFromFile(const std::string& path, VulkanTexture& outTex,
                               int maxDim = kStageTextureMaxDim, bool withNearest = false) {
    // Decode already capped to the texture budget: libjpeg emits 1/2, 1/4 or
    // 1/8 of the DCT coefficients for JPEG sources, so a 12-50 MP photo never
    // materializes a full-resolution pixel buffer just to become a 128 px
    // thumbnail (or a 2048 px stage texture). Non-JPEG formats decode whole and
    // are box-downsampled inside load_scaled. The RGBA resample below then only
    // has to shrink within budget (usually 1:1).
    auto loaded = maxDim > 0 ? upix::Image::load_scaled(path, maxDim)
                             : upix::Image::load(path);
    if (!loaded || !loaded->valid()) return false;
    const upix::Image& srcImg = *loaded;
    // Resample straight from the decoded pixels into the capped RGBA buffer:
    // a 192 MP result never materializes as a 768 MB full-resolution RGBA copy.
    RgbaImage rgba = toRgbaCapped(srcImg.data(), srcImg.width(), srcImg.height(),
                                  srcImg.channels(), maxDim);
    if (!rgba.valid()) return false;
    return UploadVulkanTextureFromRgba(std::move(rgba.pixels), rgba.width, rgba.height,
                                       outTex, withNearest);
}

// Synthetic high-contrast test pattern so Before/After split is unmistakably distinct in --state done.
void UploadSyntheticStageTexture(bool highRes, VulkanTexture& outTex) {
    constexpr int W = 640;
    constexpr int H = 427;
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 255);
    const int block = highRes ? 1 : 6;
    for (int y = 0; y < H; ++y) {
        const int sy = (y / block) * block;
        for (int x = 0; x < W; ++x) {
            const int sx = (x / block) * block;
            float u = static_cast<float>(sx) / static_cast<float>(W);
            float v = static_cast<float>(sy) / static_cast<float>(H);
            // Architectural dark slate + glowing teal/blue wave + crisp grid lines in highRes
            float wave = std::sin(u * 9.0f) * 0.12f + 0.52f;
            float ridge = std::exp(-std::pow((v - wave) * 14.0f, 2.0f));
            float r = 18.0f + 26.0f * u + 40.0f * ridge;
            float g = 24.0f + 46.0f * (1.0f - v) + 125.0f * ridge;
            float b = 34.0f + 85.0f * u + 195.0f * ridge;
            if (highRes) {
                bool grid = (x % 32 == 0) || (y % 32 == 0);
                float dx = static_cast<float>(x) - W * 0.55f;
                float dy = static_cast<float>(y) - H * 0.44f;
                float dist = std::sqrt(dx * dx + dy * dy);
                float ring = std::exp(-std::pow(dist - 92.0f, 2.0f) * 0.18f);
                if (grid) { r += 26.0f; g += 36.0f; b += 48.0f; }
                r += 160.0f * ring;
                g += 190.0f * ring;
                b += 255.0f * ring;
            } else {
                // Deliberately soft / muted before state
                r *= 0.78f;
                g *= 0.78f;
                b *= 0.80f;
            }
            size_t idx = (static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4;
            px[idx + 0] = static_cast<uint8_t>(std::clamp(r, 0.0f, 255.0f));
            px[idx + 1] = static_cast<uint8_t>(std::clamp(g, 0.0f, 255.0f));
            px[idx + 2] = static_cast<uint8_t>(std::clamp(b, 0.0f, 255.0f));
            px[idx + 3] = 255;
        }
    }
    UploadVulkanTextureFromRgba(std::move(px), W, H, outTex, true);
}

} // namespace

void destroyVulkanTextureImmediate(VulkanTexture& tex) {
    auto& ctx = vk();
    if (tex.desc) ImGui_ImplVulkan_RemoveTexture(tex.desc);
    if (tex.descNearest) ImGui_ImplVulkan_RemoveTexture(tex.descNearest);
    if (tex.sampler) vkDestroySampler(ctx.device, tex.sampler, ctx.allocator);
    if (tex.samplerNearest) vkDestroySampler(ctx.device, tex.samplerNearest, ctx.allocator);
    if (tex.view) vkDestroyImageView(ctx.device, tex.view, ctx.allocator);
    if (tex.image) vkDestroyImage(ctx.device, tex.image, ctx.allocator);
    if (tex.memory) vkFreeMemory(ctx.device, tex.memory, ctx.allocator);
    tex = VulkanTexture{};
}

void flushDestroyQueue(bool forceAll) {
    const uint64_t frame = vk().frameCounter;
    auto it = g_DestroyQueue.begin();
    while (it != g_DestroyQueue.end()) {
        if (forceAll || frame >= it->retireFrame) {
            destroyVulkanTextureImmediate(it->tex);
            it = g_DestroyQueue.erase(it);
        } else {
            ++it;
        }
    }
}

void queueDestroyVulkanTexture(VulkanTexture& tex) {
    if (!tex.valid() && tex.image == VK_NULL_HANDLE) return;
    auto& ctx = vk();
    const uint64_t lag = ctx.offscreenMode
        ? 2ULL
        : static_cast<uint64_t>(std::max<uint32_t>(2u, ctx.mainWindowData.ImageCount)) + 1;
    g_DestroyQueue.push_back(PendingTexDestroy{tex, ctx.frameCounter + lag});
    tex = VulkanTexture{};
}

void ensureStageTextures(UiViewState& ui, const upix::gui::Snapshot& snap) {
    if (snap.inputs.empty() && snap.job.phase == upix::gui::JobPhase::Idle) {
        if (ui.beforeTex.valid()) {
            queueDestroyVulkanTexture(ui.beforeTex);
            ui.beforeTexPath.clear();
        }
        if (ui.afterTex.valid()) {
            queueDestroyVulkanTexture(ui.afterTex);
            ui.afterTexPath.clear();
        }
        for (auto& [_, tex] : ui.thumbCache) {
            queueDestroyVulkanTexture(tex);
        }
        ui.thumbCache.clear();
        ui.thumbLru.clear();
        ui.failedTexPaths.clear();
        return;
    }

    std::string targetBefore;
    std::string targetAfter;
    bool allowLastOutputFallback = snap.inputs.empty() || snap.inputs.size() == 1;
    if (!snap.inputs.empty()) {
        int active = std::clamp(snap.active_input, 0, static_cast<int>(snap.inputs.size()) - 1);
        const auto& inp = snap.inputs[static_cast<size_t>(active)];
        if (inp.is_dir) allowLastOutputFallback = true;
        if (inp.path == "__fixture_before__") {
            targetBefore = "__fixture_before__";
        } else if (!inp.is_dir && fs::exists(inp.path)) {
            targetBefore = inp.path;
        }
        if (!inp.output_path.empty()) {
            if (inp.output_path == "__fixture_after__" || fs::exists(inp.output_path)) {
                targetAfter = inp.output_path;
            }
        }
    }
    if (targetAfter.empty() && allowLastOutputFallback && !snap.job.outputs.empty()) {
        const auto& out = snap.job.outputs.back();
        if (out == "__fixture_after__" || fs::exists(out)) {
            targetAfter = out;
        }
    }
    if (targetBefore.empty()) targetBefore = "__fixture_before__";

    if (targetBefore != ui.beforeTexPath &&
        texturePathPending(ui.failedTexPaths, targetBefore)) {
        if (targetBefore == "__fixture_before__") {
            UploadSyntheticStageTexture(false, ui.beforeTex);
            ui.beforeTexPath = targetBefore;
        } else if (LoadVulkanTextureFromFile(targetBefore, ui.beforeTex, kStageTextureMaxDim, true)) {
            ui.beforeTexPath = targetBefore;
        } else {
            // Unreadable input: drop the stale texture and remember the failure
            // instead of re-decoding (and re-allocating) it every frame.
            if (ui.beforeTex.valid()) queueDestroyVulkanTexture(ui.beforeTex);
            ui.beforeTexPath.clear();
            noteTextureFailure(ui.failedTexPaths, targetBefore);
        }
    }
    if (targetAfter.empty()) {
        if (ui.afterTex.valid()) {
            queueDestroyVulkanTexture(ui.afterTex);
            ui.afterTexPath.clear();
        }
    } else if (targetAfter != ui.afterTexPath &&
               texturePathPending(ui.failedTexPaths, targetAfter)) {
        if (targetAfter == "__fixture_after__") {
            UploadSyntheticStageTexture(true, ui.afterTex);
            ui.afterTexPath = targetAfter;
        } else if (LoadVulkanTextureFromFile(targetAfter, ui.afterTex, kStageTextureMaxDim, true)) {
            ui.afterTexPath = targetAfter;
        } else {
            if (ui.afterTex.valid()) queueDestroyVulkanTexture(ui.afterTex);
            ui.afterTexPath.clear();
            noteTextureFailure(ui.failedTexPaths, targetAfter);
        }
    }

    // Populate bounded LRU filmstrip cache (up to 24 mini thumbnails)
    for (const auto& inp : snap.inputs) {
        if (inp.is_dir || inp.path.empty() || inp.path.rfind("__", 0) == 0) continue;
        if (ui.thumbCache.find(inp.path) != ui.thumbCache.end()) continue;
        if (!texturePathPending(ui.failedTexPaths, inp.path)) continue;
        if (!fs::exists(inp.path)) continue;
        VulkanTexture thumb;
        if (LoadVulkanTextureFromFile(inp.path, thumb, kThumbTextureMaxDim)) {
            if (ui.thumbLru.size() >= 24) {
                std::string evict = ui.thumbLru.front();
                ui.thumbLru.erase(ui.thumbLru.begin());
                auto it = ui.thumbCache.find(evict);
                if (it != ui.thumbCache.end()) {
                    queueDestroyVulkanTexture(it->second);
                    ui.thumbCache.erase(it);
                }
            }
            ui.thumbCache[inp.path] = thumb;
            ui.thumbLru.push_back(inp.path);
        } else {
            noteTextureFailure(ui.failedTexPaths, inp.path);
        }
    }
}

} // namespace upix::app
