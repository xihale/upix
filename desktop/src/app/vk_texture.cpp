#include "app/image_scale.hpp"
#include "app/internal.hpp"
#include "app/texture_upload_helpers.hpp"
#include "utils/animated_image.hpp"
#include "utils/image.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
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

struct PendingBufferDestroy {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint64_t retireFrame = 0;
};

std::vector<PendingTexDestroy> g_DestroyQueue;
std::vector<PendingBufferDestroy> g_BufferDestroyQueue;

uint64_t retireLagFrames(const VkContext& ctx) {
    return ctx.offscreenMode
        ? 2ULL
        : static_cast<uint64_t>(std::max<uint32_t>(2u, ctx.mainWindowData.ImageCount)) + 1ULL;
}

void destroyStagingSlotImmediate(VkContext& ctx, StagingSlot& slot) {
    if (slot.mapped && slot.memory) {
        vkUnmapMemory(ctx.device, slot.memory);
        slot.mapped = nullptr;
    }
    if (slot.buffer) {
        vkDestroyBuffer(ctx.device, slot.buffer, ctx.allocator);
        slot.buffer = VK_NULL_HANDLE;
    }
    if (slot.memory) {
        vkFreeMemory(ctx.device, slot.memory, ctx.allocator);
        slot.memory = VK_NULL_HANDLE;
    }
    slot.capacity = 0;
    slot.used = 0;
    slot.lastUsedFrame = UINT64_MAX;
}

void queueDestroyStagingBuffer(VkContext& ctx, StagingSlot& slot) {
    if (slot.mapped && slot.memory) {
        vkUnmapMemory(ctx.device, slot.memory);
        slot.mapped = nullptr;
    }
    if (slot.buffer != VK_NULL_HANDLE || slot.memory != VK_NULL_HANDLE) {
        g_BufferDestroyQueue.push_back(PendingBufferDestroy{
            slot.buffer,
            slot.memory,
            ctx.frameCounter + retireLagFrames(ctx),
        });
        slot.buffer = VK_NULL_HANDLE;
        slot.memory = VK_NULL_HANDLE;
    }
    slot.capacity = 0;
    slot.used = 0;
    slot.lastUsedFrame = UINT64_MAX;
}

bool createStagingBuffer(VkContext& ctx, VkDeviceSize capacity,
                         VkBuffer& outBuffer, VkDeviceMemory& outMemory, void*& outMapped) {
    outBuffer = VK_NULL_HANDLE;
    outMemory = VK_NULL_HANDLE;
    outMapped = nullptr;

    VkBufferCreateInfo bufInfo = {};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = capacity;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(ctx.device, &bufInfo, ctx.allocator, &outBuffer) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements bufReq;
    vkGetBufferMemoryRequirements(ctx.device, outBuffer, &bufReq);
    uint32_t bufMemIdx = findMemoryType(
        bufReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (bufMemIdx == UINT32_MAX) {
        vkDestroyBuffer(ctx.device, outBuffer, ctx.allocator);
        outBuffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = bufReq.size;
    allocInfo.memoryTypeIndex = bufMemIdx;
    if (vkAllocateMemory(ctx.device, &allocInfo, ctx.allocator, &outMemory) != VK_SUCCESS) {
        vkDestroyBuffer(ctx.device, outBuffer, ctx.allocator);
        outBuffer = VK_NULL_HANDLE;
        return false;
    }
    if (vkBindBufferMemory(ctx.device, outBuffer, outMemory, 0) != VK_SUCCESS) {
        vkDestroyBuffer(ctx.device, outBuffer, ctx.allocator);
        vkFreeMemory(ctx.device, outMemory, ctx.allocator);
        outBuffer = VK_NULL_HANDLE;
        outMemory = VK_NULL_HANDLE;
        return false;
    }
    if (vkMapMemory(ctx.device, outMemory, 0, capacity, 0, &outMapped) != VK_SUCCESS || !outMapped) {
        vkDestroyBuffer(ctx.device, outBuffer, ctx.allocator);
        vkFreeMemory(ctx.device, outMemory, ctx.allocator);
        outBuffer = VK_NULL_HANDLE;
        outMemory = VK_NULL_HANDLE;
        outMapped = nullptr;
        return false;
    }
    return true;
}

bool stagingBufferHasPendingUploads(const VkContext& ctx, VkBuffer buffer) {
    if (buffer == VK_NULL_HANDLE) return false;
    for (const auto& u : ctx.pendingUploads) {
        if (u.srcBuffer == buffer) return true;
    }
    return false;
}

bool allocateStagingSlice(VkContext& ctx, VkDeviceSize uploadSize,
                          VkBuffer& outBuffer, VkDeviceSize& outOffset, void*& outMapped) {
    const size_t desiredSlots =
        static_cast<size_t>(std::max<uint32_t>(2u, ctx.mainWindowData.ImageCount)) + 1u;
    if (ctx.stagingRing.size() < desiredSlots) {
        ctx.stagingRing.resize(desiredSlots);
    }

    StagingSlot& slot = ctx.stagingRing[static_cast<size_t>(ctx.frameCounter % ctx.stagingRing.size())];
    if (slot.lastUsedFrame != ctx.frameCounter && !stagingBufferHasPendingUploads(ctx, slot.buffer)) {
        slot.used = 0;
    }

    VkDeviceSize alignedOffset =
        alignStagingOffset(slot.used, ctx.optimalBufferCopyOffsetAlignment);
    if (slot.buffer == VK_NULL_HANDLE || !slot.mapped || alignedOffset + uploadSize > slot.capacity) {
        const VkDeviceSize needed = std::max<VkDeviceSize>(uploadSize, alignedOffset + uploadSize);
        const VkDeviceSize grown = std::max<VkDeviceSize>(slot.capacity * 2u, 256u * 1024u);
        const VkDeviceSize allocCap = std::max<VkDeviceSize>(needed, grown);

        VkBuffer newBuf = VK_NULL_HANDLE;
        VkDeviceMemory newMem = VK_NULL_HANDLE;
        void* newMapped = nullptr;
        if (!createStagingBuffer(ctx, allocCap, newBuf, newMem, newMapped)) {
            return false;
        }
        queueDestroyStagingBuffer(ctx, slot);
        slot.buffer = newBuf;
        slot.memory = newMem;
        slot.capacity = allocCap;
        slot.used = 0;
        slot.mapped = newMapped;
        alignedOffset = 0;
    }

    outBuffer = slot.buffer;
    outOffset = alignedOffset;
    outMapped = static_cast<uint8_t*>(slot.mapped) + alignedOffset;
    slot.used = alignedOffset + uploadSize;
    slot.lastUsedFrame = ctx.frameCounter;
    ctx.lastStagingUploadAt = std::chrono::steady_clock::now();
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

    if (!createDeviceLocalImage2D(
            static_cast<uint32_t>(w), static_cast<uint32_t>(h), VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            tex.image, tex.memory, tex.view)) {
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

    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceSize stagingOffset = 0;
    void* stagingDst = nullptr;
    if (!allocateStagingSlice(ctx, uploadSize, stagingBuf, stagingOffset, stagingDst)) {
        destroyVulkanTextureImmediate(tex);
        return false;
    }
    std::memcpy(stagingDst, rgba.data(), static_cast<size_t>(uploadSize));

    tex.desc = ImGui_ImplVulkan_AddTexture(tex.sampler, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (withNearest) {
        tex.descNearest = ImGui_ImplVulkan_AddTexture(
            tex.samplerNearest, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    tex.width = w;
    tex.height = h;
    ctx.pendingUploads.push_back(PendingTextureUpload{
        stagingBuf,
        stagingOffset,
        tex.image,
        static_cast<uint32_t>(w),
        static_cast<uint32_t>(h),
    });
    outTex = tex;
    return true;
}

constexpr int kMaxAnimPreviewFrames = 64;
constexpr uint64_t kMaxAnimPreviewBytes = 64ull * 1024ull * 1024ull; // 64 MiB VRAM cap per stage slot
constexpr uint64_t kMaxAnimPreviewFileBytes = 128ull * 1024ull * 1024ull;

struct DecodedAnimPreview {
    std::vector<RgbaImage> frames;
    std::vector<int> delaysMs;
    bool valid() const noexcept { return frames.size() > 1; }
};

std::string animatedFormatForPath(const std::string& path) {
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos || dot + 1 >= path.size()) return {};
    std::string ext = path.substr(dot + 1);
    for (char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == "gif" || ext == "webp") return ext;
    return {};
}

DecodedAnimPreview decodeAnimatedPreview(const std::string& path, int maxDim) {
    const std::string fmt = animatedFormatForPath(path);
    if (fmt.empty()) return {};

    std::error_code ec;
    const auto fsize = fs::file_size(path, ec);
    if (ec || fsize == 0 || fsize > kMaxAnimPreviewFileBytes) return {};

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(fsize));
    if (!ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return {};
    }

    const upix::AnimationInfo info = upix::probe_animation(fmt, bytes);
    if (!info.is_animated || info.frame_count <= 1 || info.width <= 0 || info.height <= 0) {
        return {};
    }

    const int targetFrames = std::min(info.frame_count, kMaxAnimPreviewFrames);
    const uint64_t perFrameBytes = kMaxAnimPreviewBytes / static_cast<uint64_t>(std::max(1, targetFrames));
    const double srcPixels = static_cast<double>(info.width) * static_cast<double>(info.height);
    const double maxPixels = static_cast<double>(perFrameBytes) / 4.0;
    int effectiveMaxDim = maxDim > 0 ? maxDim : kStageTextureMaxDim;
    if (srcPixels > maxPixels && srcPixels > 0.0) {
        const double scale = std::sqrt(maxPixels / srcPixels);
        const int longest = std::max(info.width, info.height);
        effectiveMaxDim = std::min(effectiveMaxDim, std::max(64, static_cast<int>(std::floor(longest * scale))));
    }

    auto dec = upix::AnimatedDecoder::open(fmt, bytes);
    if (!dec) return {};

    DecodedAnimPreview out;
    out.frames.reserve(static_cast<size_t>(targetFrames));
    out.delaysMs.reserve(static_cast<size_t>(targetFrames));
    while ((*dec)->has_more_frames() && static_cast<int>(out.frames.size()) < targetFrames) {
        auto frameRes = (*dec)->next_frame();
        if (!frameRes || !frameRes->image.valid()) break;
        RgbaImage rgba = toRgbaCapped(frameRes->image.data(), frameRes->image.width(), frameRes->image.height(),
                                      frameRes->image.channels(), effectiveMaxDim);
        if (!rgba.valid()) break;
        out.frames.push_back(std::move(rgba));
        out.delaysMs.push_back(std::clamp(frameRes->delay_ms, 20, 10000));
    }
    if (out.frames.size() <= 1) {
        out.frames.clear();
        out.delaysMs.clear();
    }
    return out;
}

void clearSlotAnimFrames(std::vector<VulkanTexture>& frames, std::vector<int>& delays) {
    for (auto& tex : frames) {
        if (tex.valid() || tex.image != VK_NULL_HANDLE) {
            queueDestroyVulkanTexture(tex);
        }
    }
    frames.clear();
    delays.clear();
}

bool uploadAnimatedFrames(DecodedAnimPreview& anim, std::vector<VulkanTexture>& outFrames, std::vector<int>& outDelays,
                          bool withNearest) {
    clearSlotAnimFrames(outFrames, outDelays);
    outFrames.reserve(anim.frames.size());
    outDelays.reserve(anim.delaysMs.size());
    for (size_t i = 0; i < anim.frames.size(); ++i) {
        VulkanTexture tex;
        if (!UploadVulkanTextureFromRgba(std::move(anim.frames[i].pixels), anim.frames[i].width, anim.frames[i].height,
                                         tex, withNearest)) {
            clearSlotAnimFrames(outFrames, outDelays);
            return false;
        }
        outFrames.push_back(tex);
        outDelays.push_back(i < anim.delaysMs.size() ? anim.delaysMs[i] : 100);
    }
    return outFrames.size() > 1;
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
    DecodedAnimPreview anim;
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

            RgbaImage img;
            DecodedAnimPreview anim;
            if (req.kind != DecodeRequest::Kind::Thumb) {
                anim = decodeAnimatedPreview(req.path, req.maxDim);
            }
            if (!anim.valid()) {
                img = decodeCappedRgba(req.path, req.maxDim);
            }
            const bool ok = anim.valid() || img.valid();

            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (stop_) break;
                if ((req.kind == DecodeRequest::Kind::StageBefore && req.generation != beforeGen_) ||
                    (req.kind == DecodeRequest::Kind::StageAfter && req.generation != afterGen_)) {
                    continue;
                }
                readyQueue_.push_back(
                    DecodeResult{req.kind, std::move(req.path), req.generation, ok, std::move(img), std::move(anim)});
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

struct StageSlot {
    DecodeRequest::Kind kind;
    const char* fixturePath;
    bool highResFixture;
    VulkanTexture& tex;
    std::string& texPath;
    std::string& pendingPath;
    uint64_t& decodeGen;
    std::vector<VulkanTexture>& animFrames;
    std::vector<int>& animDelaysMs;
};

void applyStageDecodeResult(UiViewState& ui, StageSlot& slot, DecodeResult& res) {
    if (res.generation != slot.decodeGen || res.path != slot.pendingPath) {
        return;
    }
    if (res.ok && res.anim.valid()) {
        if (slot.tex.valid()) queueDestroyVulkanTexture(slot.tex);
        if (uploadAnimatedFrames(res.anim, slot.animFrames, slot.animDelaysMs, true)) {
            slot.texPath = res.path;
        } else {
            slot.texPath.clear();
            noteTextureFailure(ui.failedTexPaths, res.path);
        }
    } else if (res.ok && UploadVulkanTextureFromRgba(std::move(res.rgba.pixels), res.rgba.width, res.rgba.height,
                                                     slot.tex, true)) {
        clearSlotAnimFrames(slot.animFrames, slot.animDelaysMs);
        slot.texPath = res.path;
    } else {
        if (slot.tex.valid()) queueDestroyVulkanTexture(slot.tex);
        clearSlotAnimFrames(slot.animFrames, slot.animDelaysMs);
        slot.texPath.clear();
        noteTextureFailure(ui.failedTexPaths, res.path);
    }
    slot.pendingPath.clear();
}

void syncStageSlot(UiViewState& ui, StageSlot& slot, const std::string& targetPath, bool syncUpload) {
    if (targetPath == slot.texPath || !texturePathPending(ui.failedTexPaths, targetPath)) {
        return;
    }
    if (targetPath == slot.fixturePath) {
        clearSlotAnimFrames(slot.animFrames, slot.animDelaysMs);
        UploadSyntheticStageTexture(slot.highResFixture, slot.tex);
        slot.texPath = targetPath;
        slot.pendingPath.clear();
    } else if (syncUpload) {
        DecodedAnimPreview anim = decodeAnimatedPreview(targetPath, kStageTextureMaxDim);
        if (anim.valid()) {
            if (slot.tex.valid()) queueDestroyVulkanTexture(slot.tex);
            if (uploadAnimatedFrames(anim, slot.animFrames, slot.animDelaysMs, true)) {
                slot.texPath = targetPath;
            } else {
                slot.texPath.clear();
                noteTextureFailure(ui.failedTexPaths, targetPath);
            }
        } else if (LoadVulkanTextureFromFile(targetPath, slot.tex, kStageTextureMaxDim, true)) {
            clearSlotAnimFrames(slot.animFrames, slot.animDelaysMs);
            slot.texPath = targetPath;
        } else {
            if (slot.tex.valid()) queueDestroyVulkanTexture(slot.tex);
            clearSlotAnimFrames(slot.animFrames, slot.animDelaysMs);
            slot.texPath.clear();
            noteTextureFailure(ui.failedTexPaths, targetPath);
        }
    } else if (targetPath != slot.pendingPath) {
        if (slot.tex.valid()) queueDestroyVulkanTexture(slot.tex);
        clearSlotAnimFrames(slot.animFrames, slot.animDelaysMs);
        slot.texPath.clear();
        slot.pendingPath = targetPath;
        slot.decodeGen = decodeManager().enqueueStage(slot.kind, targetPath, kStageTextureMaxDim);
    }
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

void destroyStagingBuffersImmediate() {
    auto& ctx = vk();
    for (auto& slot : ctx.stagingRing) {
        destroyStagingSlotImmediate(ctx, slot);
    }
    ctx.stagingRing.clear();
    for (auto& pending : g_BufferDestroyQueue) {
        if (pending.buffer) vkDestroyBuffer(ctx.device, pending.buffer, ctx.allocator);
        if (pending.memory) vkFreeMemory(ctx.device, pending.memory, ctx.allocator);
    }
    g_BufferDestroyQueue.clear();
    ctx.lastStagingUploadAt = {};
}

bool hasOversizedStagingBuffers() {
    const auto& ctx = vk();
    if (!g_BufferDestroyQueue.empty()) {
        return true;
    }
    for (const auto& slot : ctx.stagingRing) {
        if ((slot.buffer != VK_NULL_HANDLE || slot.memory != VK_NULL_HANDLE) &&
            slot.capacity > kStagingSlotRetainCapBytes) {
            return true;
        }
    }
    return false;
}

void reclaimStagingBuffersForIdle() {
    auto& ctx = vk();
    if (ctx.device == VK_NULL_HANDLE || !ctx.pendingUploads.empty()) {
        return;
    }
    bool hasEligible = !g_BufferDestroyQueue.empty();
    if (!hasEligible) {
        for (const auto& slot : ctx.stagingRing) {
            const bool pending = stagingBufferHasPendingUploads(ctx, slot.buffer);
            if (shouldReleaseStagingSlot(slot.capacity, slot.lastUsedFrame, ctx.frameCounter,
                                         /*retireLagFrames=*/0, pending, /*forceRelease=*/false)) {
                hasEligible = true;
                break;
            }
        }
    }
    if (!hasEligible) {
        return;
    }
    vkDeviceWaitIdle(ctx.device);
    for (auto& slot : ctx.stagingRing) {
        const bool pending = stagingBufferHasPendingUploads(ctx, slot.buffer);
        if (shouldReleaseStagingSlot(slot.capacity, slot.lastUsedFrame, ctx.frameCounter,
                                     /*retireLagFrames=*/0, pending, /*forceRelease=*/false)) {
            destroyStagingSlotImmediate(ctx, slot);
        }
    }
    for (auto& pending : g_BufferDestroyQueue) {
        if (pending.buffer) vkDestroyBuffer(ctx.device, pending.buffer, ctx.allocator);
        if (pending.memory) vkFreeMemory(ctx.device, pending.memory, ctx.allocator);
    }
    g_BufferDestroyQueue.clear();
    if (!hasOversizedStagingBuffers()) {
        ctx.lastStagingUploadAt = {};
    }
}

void reclaimStagingBuffersOnNonVisible() {
    auto& ctx = vk();
    if (ctx.device == VK_NULL_HANDLE || !ctx.pendingUploads.empty()) {
        return;
    }
    bool hasResident = !g_BufferDestroyQueue.empty();
    if (!hasResident) {
        for (const auto& slot : ctx.stagingRing) {
            if (slot.buffer != VK_NULL_HANDLE || slot.memory != VK_NULL_HANDLE) {
                hasResident = true;
                break;
            }
        }
    }
    if (!hasResident) {
        return;
    }
    vkDeviceWaitIdle(ctx.device);
    destroyStagingBuffersImmediate();
    flushDestroyQueue(true);
}

void recordPendingTextureUploads(VkCommandBuffer cmd) {
    auto& ctx = vk();
    if (ctx.pendingUploads.empty()) return;

    std::vector<VkImageMemoryBarrier> barriers;
    barriers.reserve(ctx.pendingUploads.size());
    for (const auto& u : ctx.pendingUploads) {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = u.dstImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barriers.push_back(b);
    }

    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr,
                         static_cast<uint32_t>(barriers.size()), barriers.data());

    for (const auto& u : ctx.pendingUploads) {
        VkBufferImageCopy region = {};
        region.bufferOffset = u.srcOffset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {u.width, u.height, 1};
        vkCmdCopyBufferToImage(cmd, u.srcBuffer, u.dstImage,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }

    for (auto& b : barriers) {
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    }

    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr,
                         static_cast<uint32_t>(barriers.size()), barriers.data());

    ctx.pendingUploads.clear();
}

void setTextureWakeupCallback(std::function<void()> cb) {
    decodeManager().setWakeupCallback(std::move(cb));
}

void shutdownAsyncTextureWorker() {
    decodeManager().shutdown();
}

void flushDestroyQueue(bool forceAll) {
    auto& ctx = vk();
    const uint64_t frame = ctx.frameCounter;
    auto it = g_DestroyQueue.begin();
    while (it != g_DestroyQueue.end()) {
        if (forceAll || frame >= it->retireFrame) {
            destroyVulkanTextureImmediate(it->tex);
            it = g_DestroyQueue.erase(it);
        } else {
            ++it;
        }
    }
    auto bit = g_BufferDestroyQueue.begin();
    while (bit != g_BufferDestroyQueue.end()) {
        if (forceAll || frame >= bit->retireFrame) {
            if (bit->buffer) vkDestroyBuffer(ctx.device, bit->buffer, ctx.allocator);
            if (bit->memory) vkFreeMemory(ctx.device, bit->memory, ctx.allocator);
            bit = g_BufferDestroyQueue.erase(bit);
        } else {
            ++bit;
        }
    }
    const uint64_t lag = forceAll ? 0ULL : retireLagFrames(ctx);
    for (auto& slot : ctx.stagingRing) {
        const bool pending = stagingBufferHasPendingUploads(ctx, slot.buffer);
        if (shouldReleaseStagingSlot(slot.capacity, slot.lastUsedFrame, frame, lag, pending, forceAll)) {
            destroyStagingSlotImmediate(ctx, slot);
        }
    }
    if (!hasOversizedStagingBuffers()) {
        ctx.lastStagingUploadAt = {};
    }
}

void queueDestroyVulkanTexture(VulkanTexture& tex) {
    if (!tex.valid() && tex.image == VK_NULL_HANDLE) return;
    auto& ctx = vk();
    g_DestroyQueue.push_back(PendingTexDestroy{tex, ctx.frameCounter + retireLagFrames(ctx)});
    tex = VulkanTexture{};
}

bool ensureStageTextures(UiViewState& ui, const upix::gui::Snapshot& snap, bool syncUpload) {
    ensureCheckerboardTexture(ui);

    if (snap.inputs.empty() && snap.job.phase == upix::gui::JobPhase::Idle) {
        if (ui.beforeTex.valid()) {
            queueDestroyVulkanTexture(ui.beforeTex);
            ui.beforeTexPath.clear();
        }
        clearSlotAnimFrames(ui.beforeAnimFrames, ui.beforeAnimDelaysMs);
        if (ui.afterTex.valid()) {
            queueDestroyVulkanTexture(ui.afterTex);
            ui.afterTexPath.clear();
        }
        clearSlotAnimFrames(ui.afterAnimFrames, ui.afterAnimDelaysMs);
        ui.beforeTexPath.clear();
        ui.afterTexPath.clear();
        ui.animPlaying = false;
        ui.animFrameIdx = 0;
        ui.animTotalFrames = 0;
        ui.animAccumMs = 0.0;
        ui.animSourcePath.clear();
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
        ui.outputExistsCache.clear();
        auto& ctx = vk();
        bool queuedAnyStaging = false;
        for (auto& slot : ctx.stagingRing) {
            const bool pending = stagingBufferHasPendingUploads(ctx, slot.buffer);
            if (shouldReleaseStagingSlot(slot.capacity, slot.lastUsedFrame, ctx.frameCounter,
                                         /*retireLagFrames=*/0, pending, /*forceRelease=*/true)) {
                queueDestroyStagingBuffer(ctx, slot);
                queuedAnyStaging = true;
            }
        }
        if (queuedAnyStaging && ctx.lastStagingUploadAt == std::chrono::steady_clock::time_point{}) {
            ctx.lastStagingUploadAt = std::chrono::steady_clock::now();
        }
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

    StageSlot beforeSlot{DecodeRequest::Kind::StageBefore,
                         "__fixture_before__",
                         false,
                         ui.beforeTex,
                         ui.beforeTexPath,
                         ui.beforePendingPath,
                         ui.beforeDecodeGen,
                         ui.beforeAnimFrames,
                         ui.beforeAnimDelaysMs};
    StageSlot afterSlot{DecodeRequest::Kind::StageAfter,
                        "__fixture_after__",
                        true,
                        ui.afterTex,
                        ui.afterTexPath,
                        ui.afterPendingPath,
                        ui.afterDecodeGen,
                        ui.afterAnimFrames,
                        ui.afterAnimDelaysMs};

    bool moreReady = false;
    if (!syncUpload) {
        std::vector<DecodeResult> stageReady;
        std::vector<DecodeResult> thumbReady;
        decodeManager().drainReady(stageReady, thumbReady, 2, moreReady);
        for (auto& res : stageReady) {
            if (res.kind == DecodeRequest::Kind::StageBefore) {
                applyStageDecodeResult(ui, beforeSlot, res);
            } else if (res.kind == DecodeRequest::Kind::StageAfter) {
                applyStageDecodeResult(ui, afterSlot, res);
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
    const auto now = std::chrono::steady_clock::now();
    std::string activeOutputPath;
    if (!snap.inputs.empty()) {
        int active = std::clamp(snap.active_input, 0, static_cast<int>(snap.inputs.size()) - 1);
        activeOutputPath = snap.inputs[static_cast<size_t>(active)].output_path;
    }
    ui.outputExistsCache.syncOutputs(snap.job.outputs, activeOutputPath);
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
            if (inp.output_path == "__fixture_after__" ||
                ui.outputExistsCache.exists(inp.output_path, now)) {
                targetAfter = inp.output_path;
            }
        }
    }
    if (targetAfter.empty() && allowLastOutputFallback && !snap.job.outputs.empty()) {
        const auto& out = snap.job.outputs.back();
        if (out == "__fixture_after__" || ui.outputExistsCache.exists(out, now)) {
            targetAfter = out;
        }
    }
    if (targetBefore.empty()) targetBefore = "__fixture_before__";

    syncStageSlot(ui, beforeSlot, targetBefore, syncUpload);
    if (targetAfter.empty()) {
        if (ui.afterTex.valid()) {
            queueDestroyVulkanTexture(ui.afterTex);
            ui.afterTexPath.clear();
        }
        if (!ui.afterAnimFrames.empty()) {
            clearSlotAnimFrames(ui.afterAnimFrames, ui.afterAnimDelaysMs);
            ui.afterTexPath.clear();
        }
        if (!ui.afterPendingPath.empty()) {
            ui.afterPendingPath.clear();
            decodeManager().cancelStage(DecodeRequest::Kind::StageAfter);
        }
    } else {
        syncStageSlot(ui, afterSlot, targetAfter, syncUpload);
    }

    const int animCount = ui.activeAnimFrameCount();
    if (ui.beforeTexPath != ui.animSourcePath) {
        ui.animSourcePath = ui.beforeTexPath;
        ui.animFrameIdx = 0;
        ui.animAccumMs = 0.0;
        ui.animLastTick = std::chrono::steady_clock::now();
        ui.animTotalFrames = animCount;
        ui.animPlaying = (animCount > 1) && !snap.reduce_motion;
    } else if (animCount != ui.animTotalFrames) {
        const bool wasStatic = (ui.animTotalFrames <= 1);
        ui.animTotalFrames = animCount;
        if (animCount <= 1) {
            ui.animPlaying = false;
            ui.animFrameIdx = 0;
            ui.animAccumMs = 0.0;
        } else {
            ui.animFrameIdx = std::clamp(ui.animFrameIdx, 0, animCount - 1);
            if (wasStatic) {
                ui.animPlaying = !snap.reduce_motion;
                ui.animLastTick = std::chrono::steady_clock::now();
            }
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
