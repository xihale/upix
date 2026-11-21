#include "app/image_scale.hpp"
#include "app/internal.hpp"
#include "utils/image.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_set>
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

bool ensureStagingBuffer(VkContext& ctx, VkDeviceSize uploadSize) {
    if (uploadSize <= ctx.stagingCapacity && ctx.stagingBuffer != VK_NULL_HANDLE && ctx.stagingMapped) {
        return true;
    }
    if (ctx.stagingMapped && ctx.stagingMemory) {
        vkUnmapMemory(ctx.device, ctx.stagingMemory);
        ctx.stagingMapped = nullptr;
    }
    if (ctx.stagingBuffer) {
        vkDestroyBuffer(ctx.device, ctx.stagingBuffer, ctx.allocator);
        ctx.stagingBuffer = VK_NULL_HANDLE;
    }
    if (ctx.stagingMemory) {
        vkFreeMemory(ctx.device, ctx.stagingMemory, ctx.allocator);
        ctx.stagingMemory = VK_NULL_HANDLE;
    }
    ctx.stagingCapacity = 0;

    const VkDeviceSize allocCap = std::max<VkDeviceSize>(uploadSize, 256u * 1024u);
    VkBufferCreateInfo bufInfo = {};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = allocCap;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(ctx.device, &bufInfo, ctx.allocator, &ctx.stagingBuffer) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements bufReq;
    vkGetBufferMemoryRequirements(ctx.device, ctx.stagingBuffer, &bufReq);
    uint32_t bufMemIdx = findMemoryType(bufReq.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (bufMemIdx == UINT32_MAX) {
        vkDestroyBuffer(ctx.device, ctx.stagingBuffer, ctx.allocator);
        ctx.stagingBuffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = bufReq.size;
    allocInfo.memoryTypeIndex = bufMemIdx;
    if (vkAllocateMemory(ctx.device, &allocInfo, ctx.allocator, &ctx.stagingMemory) != VK_SUCCESS) {
        vkDestroyBuffer(ctx.device, ctx.stagingBuffer, ctx.allocator);
        ctx.stagingBuffer = VK_NULL_HANDLE;
        return false;
    }
    if (vkBindBufferMemory(ctx.device, ctx.stagingBuffer, ctx.stagingMemory, 0) != VK_SUCCESS) {
        vkDestroyBuffer(ctx.device, ctx.stagingBuffer, ctx.allocator);
        vkFreeMemory(ctx.device, ctx.stagingMemory, ctx.allocator);
        ctx.stagingBuffer = VK_NULL_HANDLE;
        ctx.stagingMemory = VK_NULL_HANDLE;
        return false;
    }
    if (vkMapMemory(ctx.device, ctx.stagingMemory, 0, allocCap, 0, &ctx.stagingMapped) != VK_SUCCESS || !ctx.stagingMapped) {
        vkDestroyBuffer(ctx.device, ctx.stagingBuffer, ctx.allocator);
        vkFreeMemory(ctx.device, ctx.stagingMemory, ctx.allocator);
        ctx.stagingBuffer = VK_NULL_HANDLE;
        ctx.stagingMemory = VK_NULL_HANDLE;
        ctx.stagingMapped = nullptr;
        return false;
    }
    ctx.stagingCapacity = allocCap;
    return true;
}

bool UploadVulkanTextureFromRgba(std::vector<uint8_t> rgba, int w, int h,
                                 VulkanTexture& outTex, bool withNearest = false,
                                 bool repeatNearest = false) {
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

    tex.ownsSamplers = false;
    tex.sampler = repeatNearest ? ctx.repeatNearestSampler : ctx.linearSampler;
    if (tex.sampler == VK_NULL_HANDLE) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }
    if (withNearest) {
        tex.samplerNearest = ctx.nearestSampler;
        if (tex.samplerNearest == VK_NULL_HANDLE) {
            destroyVulkanTextureImmediate(tex);
            return false;
        }
    }

    if (!ensureStagingBuffer(ctx, uploadSize)) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }
    std::memcpy(ctx.stagingMapped, rgba.data(), uploadSize);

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
    vkCmdCopyBufferToImage(ctx.uploadCmd, ctx.stagingBuffer, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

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

RgbaImage decodeCappedRgba(const std::string& path, int maxDim) {
    auto loaded = maxDim > 0 ? upix::Image::load_scaled(path, maxDim)
                             : upix::Image::load(path);
    if (!loaded || !loaded->valid()) return {};
    const upix::Image& srcImg = *loaded;
    return toRgbaCapped(srcImg.data(), srcImg.width(), srcImg.height(),
                        srcImg.channels(), maxDim);
}

bool LoadVulkanTextureFromFile(const std::string& path, VulkanTexture& outTex,
                               int maxDim = kStageTextureMaxDim, bool withNearest = false) {
    RgbaImage rgba = decodeCappedRgba(path, maxDim);
    if (!rgba.valid()) return false;
    return UploadVulkanTextureFromRgba(std::move(rgba.pixels), rgba.width, rgba.height,
                                       outTex, withNearest);
}

void ensureCheckerboardTexture(UiViewState& ui) {
    const auto& t = upix::ui::geist::tokens();
    if (ui.checkerTex.valid() && ui.checkerTexA == t.checkerA && ui.checkerTexB == t.checkerB) {
        return;
    }
    auto putPx = [](std::vector<uint8_t>& px, size_t idx, ImU32 c) {
        px[idx * 4 + 0] = static_cast<uint8_t>((c >> IM_COL32_R_SHIFT) & 0xFF);
        px[idx * 4 + 1] = static_cast<uint8_t>((c >> IM_COL32_G_SHIFT) & 0xFF);
        px[idx * 4 + 2] = static_cast<uint8_t>((c >> IM_COL32_B_SHIFT) & 0xFF);
        px[idx * 4 + 3] = static_cast<uint8_t>((c >> IM_COL32_A_SHIFT) & 0xFF);
    };
    std::vector<uint8_t> px(16, 255);
    putPx(px, 0, t.checkerA);
    putPx(px, 1, t.checkerB);
    putPx(px, 2, t.checkerB);
    putPx(px, 3, t.checkerA);
    if (UploadVulkanTextureFromRgba(std::move(px), 2, 2, ui.checkerTex, false, true)) {
        ui.checkerTexA = t.checkerA;
        ui.checkerTexB = t.checkerB;
    }
}

struct DecodeRequest {
    enum class Kind { StageBefore, StageAfter, Thumb };
    Kind kind = Kind::Thumb;
    std::string path;
    int maxDim = kThumbTextureMaxDim;
    uint64_t generation = 0;
};

struct DecodeResult {
    DecodeRequest::Kind kind = DecodeRequest::Kind::Thumb;
    std::string path;
    uint64_t generation = 0;
    bool ok = false;
    RgbaImage rgba;
};

class AsyncDecodeManager {
public:
    ~AsyncDecodeManager() { shutdown(); }

    void setWakeupCallback(std::function<void()> cb) {
        std::lock_guard<std::mutex> lk(mtx_);
        wakeup_ = std::move(cb);
    }

    void shutdown() {
        std::jthread t;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
            stageQueue_.clear();
            thumbQueue_.clear();
            readyQueue_.clear();
            inflightThumbs_.clear();
            wakeup_ = {};
            t = std::move(worker_);
        }
        cv_.notify_all();
        if (t.joinable()) t.join();
    }

    uint64_t enqueueStage(DecodeRequest::Kind kind, const std::string& path, int maxDim) {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = false;
        ensureWorkerLocked();
        uint64_t gen = (kind == DecodeRequest::Kind::StageBefore) ? ++beforeGen_ : ++afterGen_;
        stageQueue_.push_back(DecodeRequest{kind, path, maxDim, gen});
        cv_.notify_one();
        return gen;
    }

    void cancelStage(DecodeRequest::Kind kind) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (kind == DecodeRequest::Kind::StageBefore) ++beforeGen_;
        else ++afterGen_;
    }

    void enqueueThumb(const std::string& path, int maxDim) {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = false;
        if (!inflightThumbs_.insert(path).second) return;
        ensureWorkerLocked();
        if (thumbQueue_.size() >= 96) {
            inflightThumbs_.erase(thumbQueue_.front().path);
            thumbQueue_.pop_front();
        }
        thumbQueue_.push_back(DecodeRequest{DecodeRequest::Kind::Thumb, path, maxDim, 0});
        cv_.notify_one();
    }

    void drainReady(std::vector<DecodeResult>& outStage, std::vector<DecodeResult>& outThumbs,
                    size_t maxThumbs, bool& moreThumbsPending) {
        std::lock_guard<std::mutex> lk(mtx_);
        std::deque<DecodeResult> remaining;
        while (!readyQueue_.empty()) {
            DecodeResult res = std::move(readyQueue_.front());
            readyQueue_.pop_front();
            if (res.kind == DecodeRequest::Kind::Thumb) {
                if (outThumbs.size() < maxThumbs) {
                    inflightThumbs_.erase(res.path);
                    outThumbs.push_back(std::move(res));
                } else {
                    remaining.push_back(std::move(res));
                }
            } else {
                outStage.push_back(std::move(res));
            }
        }
        readyQueue_.swap(remaining);
        moreThumbsPending = !readyQueue_.empty();
    }

private:
    void ensureWorkerLocked() {
        if (worker_.joinable()) return;
        worker_ = std::jthread([this](std::stop_token) { runLoop(); });
    }

    void runLoop() {
        while (true) {
            DecodeRequest req;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [this] { return stop_ || !stageQueue_.empty() || !thumbQueue_.empty(); });
                if (stop_) break;
                if (!stageQueue_.empty()) {
                    req = std::move(stageQueue_.front());
                    stageQueue_.pop_front();
                    if ((req.kind == DecodeRequest::Kind::StageBefore && req.generation != beforeGen_) ||
                        (req.kind == DecodeRequest::Kind::StageAfter && req.generation != afterGen_)) {
                        continue;
                    }
                } else {
                    req = std::move(thumbQueue_.front());
                    thumbQueue_.pop_front();
                }
            }

            RgbaImage img = decodeCappedRgba(req.path, req.maxDim);
            const bool ok = img.valid();

            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (stop_) break;
                if ((req.kind == DecodeRequest::Kind::StageBefore && req.generation != beforeGen_) ||
                    (req.kind == DecodeRequest::Kind::StageAfter && req.generation != afterGen_)) {
                    continue;
                }
                readyQueue_.push_back(DecodeResult{req.kind, std::move(req.path), req.generation, ok, std::move(img)});
                cb = wakeup_;
            }
            if (cb) cb();
        }
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<DecodeRequest> stageQueue_;
    std::deque<DecodeRequest> thumbQueue_;
    std::deque<DecodeResult> readyQueue_;
    std::unordered_set<std::string> inflightThumbs_;
    uint64_t beforeGen_ = 0;
    uint64_t afterGen_ = 0;
    bool stop_ = false;
    std::function<void()> wakeup_;
    std::jthread worker_;
};

AsyncDecodeManager& decodeManager() {
    static AsyncDecodeManager mgr;
    return mgr;
}

bool fileExistsCached(UiViewState& ui, const std::string& path) {
    if (path.empty()) return false;
    auto it = ui.fileExistsCache.find(path);
    if (it != ui.fileExistsCache.end()) return it->second;
    if (ui.fileExistsCache.size() > 4096) ui.fileExistsCache.clear();
    std::error_code ec;
    const bool ex = fs::exists(path, ec);
    ui.fileExistsCache.emplace(path, ex);
    return ex;
}

void touchThumbLru(UiViewState& ui, const std::string& path) {
    auto it = std::find(ui.thumbLru.begin(), ui.thumbLru.end(), path);
    if (it != ui.thumbLru.end()) {
        std::rotate(it, it + 1, ui.thumbLru.end());
    } else {
        ui.thumbLru.push_back(path);
    }
}

void insertThumbLru(UiViewState& ui, const std::string& path, VulkanTexture tex,
                    size_t cap, const std::unordered_set<std::string>& protectedPaths) {
    while (ui.thumbLru.size() >= cap) {
        auto evIt = std::find_if(ui.thumbLru.begin(), ui.thumbLru.end(),
                                 [&](const std::string& p) { return !protectedPaths.count(p); });
        if (evIt == ui.thumbLru.end()) break;
        const std::string evict = *evIt;
        ui.thumbLru.erase(evIt);
        auto cit = ui.thumbCache.find(evict);
        if (cit != ui.thumbCache.end()) {
            queueDestroyVulkanTexture(cit->second);
            ui.thumbCache.erase(cit);
        }
    }
    ui.thumbCache[path] = tex;
    touchThumbLru(ui, path);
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
    if (tex.ownsSamplers) {
        if (tex.sampler) vkDestroySampler(ctx.device, tex.sampler, ctx.allocator);
        if (tex.samplerNearest) vkDestroySampler(ctx.device, tex.samplerNearest, ctx.allocator);
    }
    if (tex.view) vkDestroyImageView(ctx.device, tex.view, ctx.allocator);
    if (tex.image) vkDestroyImage(ctx.device, tex.image, ctx.allocator);
    if (tex.memory) vkFreeMemory(ctx.device, tex.memory, ctx.allocator);
    tex = VulkanTexture{};
}

void setTextureWakeupCallback(std::function<void()> cb) {
    decodeManager().setWakeupCallback(std::move(cb));
}

void shutdownAsyncTextureWorker() {
    decodeManager().shutdown();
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

bool ensureStageTextures(UiViewState& ui, const upix::gui::Snapshot& snap, bool syncUpload) {
    ensureCheckerboardTexture(ui);

    if (snap.inputs.empty() && snap.job.phase == upix::gui::JobPhase::Idle) {
        if (ui.beforeTex.valid()) {
            queueDestroyVulkanTexture(ui.beforeTex);
            ui.beforeTexPath.clear();
        }
        if (ui.afterTex.valid()) {
            queueDestroyVulkanTexture(ui.afterTex);
            ui.afterTexPath.clear();
        }
        ui.beforePendingPath.clear();
        ui.afterPendingPath.clear();
        decodeManager().cancelStage(DecodeRequest::Kind::StageBefore);
        decodeManager().cancelStage(DecodeRequest::Kind::StageAfter);
        for (auto& [_, tex] : ui.thumbCache) {
            queueDestroyVulkanTexture(tex);
        }
        ui.thumbCache.clear();
        ui.thumbLru.clear();
        ui.failedTexPaths.clear();
        ui.fileExistsCache.clear();
        return false;
    }

    const int nInputs = static_cast<int>(snap.inputs.size());
    int winFirst = 0;
    int winLast = -1;
    if (nInputs > 0) {
        if (ui.filmstripLastVis >= ui.filmstripFirstVis && ui.filmstripFirstVis < nInputs) {
            winFirst = std::max(0, ui.filmstripFirstVis - 4);
            winLast = std::min(nInputs - 1, ui.filmstripLastVis + 4);
        } else {
            const int active = std::clamp(snap.active_input, 0, nInputs - 1);
            winFirst = std::max(0, active - 8);
            winLast = std::min(nInputs - 1, active + 8);
        }
    }
    const size_t winCount = (winLast >= winFirst) ? static_cast<size_t>(winLast - winFirst + 1) : 0;
    const size_t thumbCap = std::max<size_t>(48, winCount + 16);
    std::unordered_set<std::string> protectedThumbs;
    protectedThumbs.reserve(winCount);
    for (int i = winFirst; i <= winLast; ++i) {
        const auto& inp = snap.inputs[static_cast<size_t>(i)];
        if (!inp.is_dir && !inp.path.empty() && inp.path.rfind("__", 0) != 0) {
            protectedThumbs.insert(inp.path);
            if (ui.thumbCache.find(inp.path) != ui.thumbCache.end()) {
                touchThumbLru(ui, inp.path);
            }
        }
    }

    bool moreReady = false;
    if (!syncUpload) {
        std::vector<DecodeResult> stageReady;
        std::vector<DecodeResult> thumbReady;
        decodeManager().drainReady(stageReady, thumbReady, 2, moreReady);
        for (auto& res : stageReady) {
            if (res.kind == DecodeRequest::Kind::StageBefore) {
                if (res.generation == ui.beforeDecodeGen && res.path == ui.beforePendingPath) {
                    if (res.ok && UploadVulkanTextureFromRgba(std::move(res.rgba.pixels), res.rgba.width, res.rgba.height, ui.beforeTex, true)) {
                        ui.beforeTexPath = res.path;
                    } else {
                        if (ui.beforeTex.valid()) queueDestroyVulkanTexture(ui.beforeTex);
                        ui.beforeTexPath.clear();
                        noteTextureFailure(ui.failedTexPaths, res.path);
                    }
                    ui.beforePendingPath.clear();
                }
            } else if (res.kind == DecodeRequest::Kind::StageAfter) {
                if (res.generation == ui.afterDecodeGen && res.path == ui.afterPendingPath) {
                    if (res.ok && UploadVulkanTextureFromRgba(std::move(res.rgba.pixels), res.rgba.width, res.rgba.height, ui.afterTex, true)) {
                        ui.afterTexPath = res.path;
                    } else {
                        if (ui.afterTex.valid()) queueDestroyVulkanTexture(ui.afterTex);
                        ui.afterTexPath.clear();
                        noteTextureFailure(ui.failedTexPaths, res.path);
                    }
                    ui.afterPendingPath.clear();
                }
            }
        }
        for (auto& res : thumbReady) {
            if (ui.thumbCache.find(res.path) != ui.thumbCache.end()) continue;
            if (res.ok) {
                VulkanTexture thumb;
                if (UploadVulkanTextureFromRgba(std::move(res.rgba.pixels), res.rgba.width, res.rgba.height, thumb)) {
                    insertThumbLru(ui, res.path, thumb, thumbCap, protectedThumbs);
                } else {
                    noteTextureFailure(ui.failedTexPaths, res.path);
                }
            } else {
                noteTextureFailure(ui.failedTexPaths, res.path);
            }
        }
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
        } else if (!inp.is_dir && fileExistsCached(ui, inp.path)) {
            targetBefore = inp.path;
        }
        if (!inp.output_path.empty()) {
            std::error_code ec;
            if (inp.output_path == "__fixture_after__" || fs::exists(inp.output_path, ec)) {
                targetAfter = inp.output_path;
            }
        }
    }
    if (targetAfter.empty() && allowLastOutputFallback && !snap.job.outputs.empty()) {
        const auto& out = snap.job.outputs.back();
        std::error_code ec;
        if (out == "__fixture_after__" || fs::exists(out, ec)) {
            targetAfter = out;
        }
    }
    if (targetBefore.empty()) targetBefore = "__fixture_before__";

    if (targetBefore != ui.beforeTexPath &&
        texturePathPending(ui.failedTexPaths, targetBefore)) {
        if (targetBefore == "__fixture_before__") {
            UploadSyntheticStageTexture(false, ui.beforeTex);
            ui.beforeTexPath = targetBefore;
            ui.beforePendingPath.clear();
        } else if (syncUpload) {
            if (LoadVulkanTextureFromFile(targetBefore, ui.beforeTex, kStageTextureMaxDim, true)) {
                ui.beforeTexPath = targetBefore;
            } else {
                if (ui.beforeTex.valid()) queueDestroyVulkanTexture(ui.beforeTex);
                ui.beforeTexPath.clear();
                noteTextureFailure(ui.failedTexPaths, targetBefore);
            }
        } else if (targetBefore != ui.beforePendingPath) {
            if (ui.beforeTex.valid()) queueDestroyVulkanTexture(ui.beforeTex);
            ui.beforeTexPath.clear();
            ui.beforePendingPath = targetBefore;
            ui.beforeDecodeGen = decodeManager().enqueueStage(
                DecodeRequest::Kind::StageBefore, targetBefore, kStageTextureMaxDim);
        }
    }
    if (targetAfter.empty()) {
        if (ui.afterTex.valid()) {
            queueDestroyVulkanTexture(ui.afterTex);
            ui.afterTexPath.clear();
        }
        if (!ui.afterPendingPath.empty()) {
            ui.afterPendingPath.clear();
            decodeManager().cancelStage(DecodeRequest::Kind::StageAfter);
        }
    } else if (targetAfter != ui.afterTexPath &&
               texturePathPending(ui.failedTexPaths, targetAfter)) {
        if (targetAfter == "__fixture_after__") {
            UploadSyntheticStageTexture(true, ui.afterTex);
            ui.afterTexPath = targetAfter;
            ui.afterPendingPath.clear();
        } else if (syncUpload) {
            if (LoadVulkanTextureFromFile(targetAfter, ui.afterTex, kStageTextureMaxDim, true)) {
                ui.afterTexPath = targetAfter;
            } else {
                if (ui.afterTex.valid()) queueDestroyVulkanTexture(ui.afterTex);
                ui.afterTexPath.clear();
                noteTextureFailure(ui.failedTexPaths, targetAfter);
            }
        } else if (targetAfter != ui.afterPendingPath) {
            if (ui.afterTex.valid()) queueDestroyVulkanTexture(ui.afterTex);
            ui.afterTexPath.clear();
            ui.afterPendingPath = targetAfter;
            ui.afterDecodeGen = decodeManager().enqueueStage(
                DecodeRequest::Kind::StageAfter, targetAfter, kStageTextureMaxDim);
        }
    }

    // Populate bounded LRU filmstrip cache only for the visible window + prefetch margin
    for (int i = winFirst; i <= winLast; ++i) {
        const auto& inp = snap.inputs[static_cast<size_t>(i)];
        if (inp.is_dir || inp.path.empty() || inp.path.rfind("__", 0) == 0) continue;
        if (ui.thumbCache.find(inp.path) != ui.thumbCache.end()) continue;
        if (!texturePathPending(ui.failedTexPaths, inp.path)) continue;
        if (!fileExistsCached(ui, inp.path)) continue;
        if (syncUpload) {
            VulkanTexture thumb;
            if (LoadVulkanTextureFromFile(inp.path, thumb, kThumbTextureMaxDim)) {
                insertThumbLru(ui, inp.path, thumb, thumbCap, protectedThumbs);
            } else {
                noteTextureFailure(ui.failedTexPaths, inp.path);
            }
        } else {
            decodeManager().enqueueThumb(inp.path, kThumbTextureMaxDim);
        }
    }
    return moreReady;
}

} // namespace upix::app
