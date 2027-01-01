// app/vk_texture_decode.cpp — async animated & static image decode worker for desktop textures.
#include "app/vk_texture_internal.hpp"
#include "app/internal.hpp"
#include "utils/animated_image.hpp"
#include "utils/image.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;

namespace upix::app::tex_detail {
namespace {

constexpr int kMaxAnimPreviewFrames = 64;
constexpr uint64_t kMaxAnimPreviewBytes = 64ull * 1024ull * 1024ull; // 64 MiB VRAM cap per stage slot
constexpr uint64_t kMaxAnimPreviewFileBytes = 128ull * 1024ull * 1024ull;

std::string animatedFormatForPath(const std::string& path) {
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos || dot + 1 >= path.size()) return {};
    std::string ext = path.substr(dot + 1);
    for (char& c : ext) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (ext == "gif" || ext == "webp") return ext;
    return {};
}

DecodedAnimPreview decodeAnimatedPreviewFromMemory(const std::string& fmt,
                                                   const std::vector<uint8_t>& bytes,
                                                   int maxDim) {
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

} // namespace

DecodedStageImage decodeStageImage(const std::string& path, int maxDim) {
    DecodedStageImage out;
    const std::string fmt = animatedFormatForPath(path);
    if (fmt.empty()) {
        out.rgba = decodeCappedRgba(path, maxDim);
        return out;
    }

    std::error_code ec;
    const auto fsize = fs::file_size(path, ec);
    if (ec || fsize > kMaxAnimPreviewFileBytes) {
        out.rgba = decodeCappedRgba(path, maxDim);
        return out;
    }
    if (fsize == 0) {
        return out;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return out;
    std::vector<uint8_t> bytes(static_cast<size_t>(fsize));
    if (!ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return out;
    }

    out.anim = decodeAnimatedPreviewFromMemory(fmt, bytes, maxDim);
    if (!out.anim.valid()) {
        out.rgba = decodeCappedRgbaFromMemory(fmt, bytes, maxDim);
    }
    return out;
}

struct AsyncDecodeManager::Impl {
    void ensureWorkerLocked() {
        if (worker.joinable()) return;
        worker = std::jthread([this](std::stop_token) { runLoop(); });
    }

    void runLoop() {
        while (true) {
            DecodeRequest req;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [this] { return stop || !stageQueue.empty() || !thumbQueue.empty(); });
                if (stop) break;
                if (!stageQueue.empty()) {
                    req = std::move(stageQueue.front());
                    stageQueue.pop_front();
                    if ((req.kind == DecodeRequest::Kind::StageBefore && req.generation != beforeGen) ||
                        (req.kind == DecodeRequest::Kind::StageAfter && req.generation != afterGen)) {
                        continue;
                    }
                } else {
                    req = std::move(thumbQueue.front());
                    thumbQueue.pop_front();
                }
            }

            RgbaImage img;
            DecodedAnimPreview anim;
            if (req.kind != DecodeRequest::Kind::Thumb) {
                DecodedStageImage stage = decodeStageImage(req.path, req.maxDim);
                img = std::move(stage.rgba);
                anim = std::move(stage.anim);
            } else {
                img = decodeCappedRgba(req.path, req.maxDim);
            }
            const bool ok = anim.valid() || img.valid();

            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (stop) break;
                if ((req.kind == DecodeRequest::Kind::StageBefore && req.generation != beforeGen) ||
                    (req.kind == DecodeRequest::Kind::StageAfter && req.generation != afterGen)) {
                    continue;
                }
                readyQueue.push_back(
                    DecodeResult{req.kind, std::move(req.path), req.generation, ok, std::move(img), std::move(anim)});
                cb = wakeup;
            }
            if (cb) cb();
        }
    }

    std::mutex mtx;
    std::condition_variable cv;
    std::deque<DecodeRequest> stageQueue;
    std::deque<DecodeRequest> thumbQueue;
    std::deque<DecodeResult> readyQueue;
    std::unordered_set<std::string> inflightThumbs;
    uint64_t beforeGen = 0;
    uint64_t afterGen = 0;
    bool stop = false;
    std::function<void()> wakeup;
    std::jthread worker;
};

AsyncDecodeManager::Impl& AsyncDecodeManager::ensureImpl() {
    if (!impl_) impl_ = new Impl();
    return *impl_;
}

AsyncDecodeManager::~AsyncDecodeManager() {
    if (impl_) {
        shutdown();
        delete impl_;
        impl_ = nullptr;
    }
}

void AsyncDecodeManager::setWakeupCallback(std::function<void()> cb) {
    auto& d = ensureImpl();
    std::lock_guard<std::mutex> lk(d.mtx);
    d.wakeup = std::move(cb);
}

void AsyncDecodeManager::shutdown() {
    if (!impl_) return;
    auto& d = *impl_;
    std::jthread t;
    {
        std::lock_guard<std::mutex> lk(d.mtx);
        d.stop = true;
        d.stageQueue.clear();
        d.thumbQueue.clear();
        d.readyQueue.clear();
        d.inflightThumbs.clear();
        d.wakeup = {};
        t = std::move(d.worker);
    }
    d.cv.notify_all();
    if (t.joinable()) t.join();
}

uint64_t AsyncDecodeManager::enqueueStage(DecodeRequest::Kind kind, const std::string& path, int maxDim) {
    auto& d = ensureImpl();
    std::lock_guard<std::mutex> lk(d.mtx);
    d.stop = false;
    d.ensureWorkerLocked();
    const uint64_t gen = (kind == DecodeRequest::Kind::StageBefore) ? ++d.beforeGen : ++d.afterGen;
    d.stageQueue.push_back(DecodeRequest{kind, path, maxDim, gen});
    d.cv.notify_one();
    return gen;
}

void AsyncDecodeManager::cancelStage(DecodeRequest::Kind kind) {
    if (!impl_) return;
    auto& d = *impl_;
    std::lock_guard<std::mutex> lk(d.mtx);
    if (kind == DecodeRequest::Kind::StageBefore) ++d.beforeGen;
    else ++d.afterGen;
}

void AsyncDecodeManager::enqueueThumb(const std::string& path, int maxDim) {
    auto& d = ensureImpl();
    std::lock_guard<std::mutex> lk(d.mtx);
    d.stop = false;
    if (!d.inflightThumbs.insert(path).second) return;
    d.ensureWorkerLocked();
    if (d.thumbQueue.size() >= 96) {
        d.inflightThumbs.erase(d.thumbQueue.front().path);
        d.thumbQueue.pop_front();
    }
    d.thumbQueue.push_back(DecodeRequest{DecodeRequest::Kind::Thumb, path, maxDim, 0});
    d.cv.notify_one();
}

void AsyncDecodeManager::drainReady(std::vector<DecodeResult>& outStage, std::vector<DecodeResult>& outThumbs,
                                    size_t maxThumbs, bool& moreThumbsPending) {
    if (!impl_) {
        moreThumbsPending = false;
        return;
    }
    auto& d = *impl_;
    std::lock_guard<std::mutex> lk(d.mtx);
    std::deque<DecodeResult> remaining;
    while (!d.readyQueue.empty()) {
        DecodeResult res = std::move(d.readyQueue.front());
        d.readyQueue.pop_front();
        if (res.kind == DecodeRequest::Kind::Thumb) {
            if (outThumbs.size() < maxThumbs) {
                d.inflightThumbs.erase(res.path);
                outThumbs.push_back(std::move(res));
            } else {
                remaining.push_back(std::move(res));
            }
        } else {
            outStage.push_back(std::move(res));
        }
    }
    d.readyQueue.swap(remaining);
    moreThumbsPending = !d.readyQueue.empty();
}

AsyncDecodeManager& decodeManager() {
    static AsyncDecodeManager mgr;
    return mgr;
}

} // namespace upix::app::tex_detail

namespace upix::app {

void setTextureWakeupCallback(std::function<void()> cb) {
    tex_detail::decodeManager().setWakeupCallback(std::move(cb));
}

void shutdownAsyncTextureWorker() {
    tex_detail::decodeManager().shutdown();
}

} // namespace upix::app
