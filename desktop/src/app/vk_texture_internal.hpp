// app/vk_texture_internal.hpp — internal async decode worker contract shared by vk_texture*.cpp.
#pragma once

#include "app/texture_decode.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace upix::app::tex_detail {

struct DecodedAnimPreview {
    std::vector<RgbaImage> frames;
    std::vector<int> delaysMs;
    bool valid() const noexcept { return frames.size() > 1; }
};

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

struct DecodedStageImage {
    RgbaImage rgba;
    DecodedAnimPreview anim;
    bool valid() const noexcept { return anim.valid() || rgba.valid(); }
};

DecodedStageImage decodeStageImage(const std::string& path, int maxDim);

class AsyncDecodeManager {
public:
    ~AsyncDecodeManager();

    void setWakeupCallback(std::function<void()> cb);
    void shutdown();
    uint64_t enqueueStage(DecodeRequest::Kind kind, const std::string& path, int maxDim);
    void cancelStage(DecodeRequest::Kind kind);
    void enqueueThumb(const std::string& path, int maxDim);
    void drainReady(std::vector<DecodeResult>& outStage, std::vector<DecodeResult>& outThumbs,
                    size_t maxThumbs, bool& moreThumbsPending);

private:
    struct Impl;
    Impl* impl_ = nullptr;
    Impl& ensureImpl();
};

AsyncDecodeManager& decodeManager();

} // namespace upix::app::tex_detail
