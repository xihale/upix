#include "animated_image.hpp"
#include "image_internal.hpp"
#include "logger.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#include <webp/decode.h>
#include <webp/demux.h>
#include <webp/encode.h>
#include <webp/mux.h>
}

namespace upix {

namespace {

auto looks_like_gif(std::span<const uint8_t> data) -> bool {
    return data.size() >= 6 &&
           (std::memcmp(data.data(), "GIF87a", 6) == 0 ||
            std::memcmp(data.data(), "GIF89a", 6) == 0);
}

auto looks_like_webp(std::span<const uint8_t> data) -> bool {
    return data.size() >= 12 &&
           std::memcmp(data.data(), "RIFF", 4) == 0 &&
           std::memcmp(data.data() + 8, "WEBP", 4) == 0;
}

auto webp_animation_has_alpha(const WebPDemuxer* dm, const WebPAnimInfo& anim_info,
                              bool bitstream_has_alpha) -> bool {
    if (bitstream_has_alpha) {
        return true;
    }
    if (dm == nullptr) {
        return false;
    }
    WebPIterator iter{};
    if (!WebPDemuxGetFrame(dm, 1, &iter)) {
        return false;
    }
    bool found_alpha = false;
    bool first = true;
    do {
        if (iter.has_alpha != 0) {
            found_alpha = true;
            break;
        }
        // WebPAnimDecoder always initializes the canvas to transparent (0,0,0,0)
        // and disposes WEBP_MUX_DISPOSE_BACKGROUND to transparent (0,0,0,0)
        // regardless of ANIM.bgcolor.
        if (first && (iter.x_offset > 0 || iter.y_offset > 0 ||
                      static_cast<uint32_t>(iter.width) < anim_info.canvas_width ||
                      static_cast<uint32_t>(iter.height) < anim_info.canvas_height)) {
            found_alpha = true;
            break;
        }
        if (iter.dispose_method == WEBP_MUX_DISPOSE_BACKGROUND) {
            found_alpha = true;
            break;
        }
        first = false;
    } while (WebPDemuxNextFrame(&iter));
    WebPDemuxReleaseIterator(&iter);
    return found_alpha;
}

auto probe_webp_animation(std::span<const uint8_t> data) -> AnimationInfo {
    AnimationInfo info;
    WebPBitstreamFeatures features{};
    if (WebPGetFeatures(data.data(), data.size(), &features) != VP8_STATUS_OK ||
        features.width <= 0 || features.height <= 0) {
        return info;
    }

    info.width = features.width;
    info.height = features.height;
    info.has_alpha = features.has_alpha != 0;
    info.frame_count = 1;
    if (features.has_animation == 0) {
        return info;
    }

    WebPAnimDecoderOptions dec_opts;
    if (!WebPAnimDecoderOptionsInit(&dec_opts)) {
        return info;
    }
    const WebPData webp_data{data.data(), data.size()};
    WebPAnimDecoder* dec = WebPAnimDecoderNew(&webp_data, &dec_opts);
    if (dec == nullptr) {
        return info;
    }
    WebPAnimInfo anim_info{};
    if (WebPAnimDecoderGetInfo(dec, &anim_info) != 0) {
        info.width = static_cast<int>(anim_info.canvas_width);
        info.height = static_cast<int>(anim_info.canvas_height);
        info.frame_count = static_cast<int>(anim_info.frame_count);
        info.loop_count = static_cast<int>(anim_info.loop_count);
        info.is_animated = anim_info.frame_count > 1;
        info.has_alpha = webp_animation_has_alpha(
            WebPAnimDecoderGetDemuxer(dec), anim_info, features.has_alpha != 0);
    }
    WebPAnimDecoderDelete(dec);
    return info;
}

class WebPAnimatedDecoder final : public AnimatedDecoder {
public:
    static auto create(std::span<const uint8_t> data, uint64_t max_total_pixels)
        -> expected<std::unique_ptr<AnimatedDecoder>, ImageError> {
        WebPBitstreamFeatures features{};
        if (WebPGetFeatures(data.data(), data.size(), &features) != VP8_STATUS_OK ||
            features.width <= 0 || features.height <= 0) {
            return std::unexpected(ImageError{7, "Invalid WebP header"});
        }

        auto dec = std::unique_ptr<WebPAnimatedDecoder>(new WebPAnimatedDecoder());
        dec->bytes_.assign(data.begin(), data.end());

        WebPAnimDecoderOptions dec_opts;
        if (!WebPAnimDecoderOptionsInit(&dec_opts)) {
            return std::unexpected(ImageError{7, "WebP anim decoder options init failed"});
        }
        dec_opts.color_mode = MODE_RGBA;
        dec_opts.use_threads = 1;

        const WebPData webp_data{dec->bytes_.data(), dec->bytes_.size()};
        dec->dec_ = WebPAnimDecoderNew(&webp_data, &dec_opts);
        if (dec->dec_ == nullptr) {
            return std::unexpected(ImageError{7, "WebP animated decode init failed"});
        }

        WebPAnimInfo anim_info{};
        if (WebPAnimDecoderGetInfo(dec->dec_, &anim_info) == 0 ||
            anim_info.canvas_width == 0 || anim_info.canvas_height == 0 ||
            anim_info.frame_count == 0) {
            return std::unexpected(ImageError{7, "Invalid WebP animation info"});
        }
        if (anim_info.canvas_width > static_cast<uint32_t>(detail::kMaxImageDimension) ||
            anim_info.canvas_height > static_cast<uint32_t>(detail::kMaxImageDimension)) {
            return std::unexpected(ImageError{7, "WebP animation dimensions out of range"});
        }

        const uint64_t frame_pixels =
            static_cast<uint64_t>(anim_info.canvas_width) *
            static_cast<uint64_t>(anim_info.canvas_height);
        if (frame_pixels == 0 ||
            frame_pixels > std::numeric_limits<uint64_t>::max() /
                               static_cast<uint64_t>(anim_info.frame_count)) {
            return std::unexpected(ImageError{7, "WebP animation pixel count overflow"});
        }
        const uint64_t total_pixels =
            frame_pixels * static_cast<uint64_t>(anim_info.frame_count);
        const uint64_t budget =
            max_total_pixels > 0 ? max_total_pixels : max_animated_pixels_from_env();
        if (total_pixels > budget) {
            return std::unexpected(ImageError{
                7,
                "Animated WebP exceeds pixel budget (" + std::to_string(total_pixels) +
                    " > " + std::to_string(budget) + " pixels)"});
        }

        dec->width_ = static_cast<int>(anim_info.canvas_width);
        dec->height_ = static_cast<int>(anim_info.canvas_height);
        dec->frame_count_ = static_cast<int>(anim_info.frame_count);
        dec->loop_count_ = static_cast<int>(anim_info.loop_count);
        dec->has_alpha_ = webp_animation_has_alpha(
            WebPAnimDecoderGetDemuxer(dec->dec_), anim_info, features.has_alpha != 0);
        dec->metadata_ = detail::extract_webp_metadata_chunks(dec->bytes_);
        return dec;
    }

    ~WebPAnimatedDecoder() override {
        if (dec_ != nullptr) {
            WebPAnimDecoderDelete(dec_);
            dec_ = nullptr;
        }
    }

    auto width() const -> int override { return width_; }
    auto height() const -> int override { return height_; }
    auto frame_count() const -> int override { return frame_count_; }
    auto loop_count() const -> int override { return loop_count_; }
    auto has_alpha() const -> bool override { return has_alpha_; }
    auto metadata() const -> const ImageMetadata& override { return metadata_; }
    auto has_more_frames() const -> bool override {
        return dec_ != nullptr && WebPAnimDecoderHasMoreFrames(dec_) != 0;
    }

    auto next_frame() -> expected<AnimationFrame, ImageError> override {
        if (!has_more_frames()) {
            return std::unexpected(ImageError{7, "No more WebP animation frames"});
        }
        uint8_t* rgba_buf = nullptr;
        int timestamp_ms = 0;
        if (WebPAnimDecoderGetNext(dec_, &rgba_buf, &timestamp_ms) == 0 ||
            rgba_buf == nullptr) {
            return std::unexpected(ImageError{7, "WebP animation frame decode failed"});
        }
        const int delay_ms = std::max(0, timestamp_ms - prev_timestamp_ms_);
        prev_timestamp_ms_ = timestamp_ms;

        const int out_ch = has_alpha_ ? 4 : 3;
        Image img(width_, height_, out_ch);
        const size_t n = static_cast<size_t>(width_) * static_cast<size_t>(height_);
        if (out_ch == 4) {
            std::memcpy(img.data(), rgba_buf, n * 4u);
        } else {
            uint8_t* dst = img.data();
            for (size_t i = 0; i < n; ++i) {
                dst[i * 3u + 0u] = rgba_buf[i * 4u + 0u];
                dst[i * 3u + 1u] = rgba_buf[i * 4u + 1u];
                dst[i * 3u + 2u] = rgba_buf[i * 4u + 2u];
            }
        }
        return AnimationFrame{std::move(img), delay_ms};
    }

private:
    WebPAnimatedDecoder() = default;

    std::vector<uint8_t> bytes_;
    WebPAnimDecoder* dec_ = nullptr;
    ImageMetadata metadata_;
    int width_ = 0;
    int height_ = 0;
    int frame_count_ = 0;
    int loop_count_ = 0;
    int prev_timestamp_ms_ = 0;
    bool has_alpha_ = false;
};

class WebPAnimatedEncoder final : public AnimatedEncoder {
public:
    static auto create(int width, int height, int loop_count, int quality,
                       const std::string& xmp, const EncoderOptions& opts,
                       const ImageMetadata& metadata)
        -> expected<std::unique_ptr<AnimatedEncoder>, ImageError> {
        if (width <= 0 || height <= 0 || width > 16383 || height > 16383) {
            return std::unexpected(ImageError{
                18, "Animated WebP dimensions must be within 1..16383"});
        }

        auto enc = std::unique_ptr<WebPAnimatedEncoder>(new WebPAnimatedEncoder());
        enc->width_ = width;
        enc->height_ = height;
        enc->xmp_ = xmp;
        enc->metadata_ = metadata;

        WebPAnimEncoderOptions enc_opts;
        if (!WebPAnimEncoderOptionsInit(&enc_opts)) {
            return std::unexpected(ImageError{19, "WebP anim encoder options init failed"});
        }
        enc_opts.anim_params.loop_count = std::clamp(loop_count, 0, 65535);
        enc_opts.allow_mixed = opts.webp_lossless ? 0 : 1;

        enc->enc_ = WebPAnimEncoderNew(width, height, &enc_opts);
        if (enc->enc_ == nullptr) {
            return std::unexpected(ImageError{19, "WebP animated encoder init failed"});
        }

        if (!WebPConfigInit(&enc->cfg_)) {
            return std::unexpected(ImageError{19, "WebP encoder config init failed"});
        }
        enc->cfg_.quality = static_cast<float>(std::clamp(quality, 1, 100));
        enc->cfg_.lossless = opts.webp_lossless ? 1 : 0;
        enc->cfg_.thread_level = 1;
        if (opts.webp_method >= 0) {
            enc->cfg_.method = std::clamp(opts.webp_method, 0, 6);
        }
        return enc;
    }

    ~WebPAnimatedEncoder() override {
        if (enc_ != nullptr) {
            WebPAnimEncoderDelete(enc_);
            enc_ = nullptr;
        }
    }

    auto add_frame(const Image& frame, int delay_ms)
        -> expected<void, ImageError> override {
        if (finished_ || enc_ == nullptr) {
            return std::unexpected(ImageError{19, "WebP animated encoder already finished"});
        }
        if (!frame.valid() || frame.width() != width_ || frame.height() != height_) {
            return std::unexpected(ImageError{18, "WebP animated frame dimensions mismatch"});
        }
        const int ch = frame.channels();
        if (ch != 3 && ch != 4) {
            return std::unexpected(ImageError{18, "WebP animated encode requires 3 or 4 channels"});
        }

        WebPPicture pic;
        if (!WebPPictureInit(&pic)) {
            return std::unexpected(ImageError{19, "WebP picture init failed"});
        }
        struct PicGuard {
            WebPPicture* p;
            ~PicGuard() { WebPPictureFree(p); }
        } guard{&pic};

        pic.use_argb = 1;
        pic.width = width_;
        pic.height = height_;
        const int stride = width_ * ch;
        const bool imported = (ch == 4)
            ? (WebPPictureImportRGBA(&pic, frame.data(), stride) != 0)
            : (WebPPictureImportRGB(&pic, frame.data(), stride) != 0);
        if (!imported) {
            return std::unexpected(ImageError{19, "WebP animated frame import failed"});
        }

        if (WebPAnimEncoderAdd(enc_, &pic, current_timestamp_ms_, &cfg_) == 0) {
            const char* err = WebPAnimEncoderGetError(enc_);
            return std::unexpected(ImageError{
                19, std::string("WebP animated encode frame failed: ") +
                        (err != nullptr ? err : "unknown error")});
        }
        current_timestamp_ms_ += std::max(1, delay_ms);
        ++frame_count_;
        return {};
    }

    auto finish() -> expected<std::vector<uint8_t>, ImageError> override {
        if (finished_ || enc_ == nullptr) {
            return std::unexpected(ImageError{19, "WebP animated encoder already finished"});
        }
        if (frame_count_ <= 0) {
            return std::unexpected(ImageError{19, "WebP animated encoder received no frames"});
        }
        finished_ = true;

        // Flush final frame duration.
        if (WebPAnimEncoderAdd(enc_, nullptr, current_timestamp_ms_, nullptr) == 0) {
            const char* err = WebPAnimEncoderGetError(enc_);
            return std::unexpected(ImageError{
                19, std::string("WebP animated encode flush failed: ") +
                        (err != nullptr ? err : "unknown error")});
        }

        WebPData webp_data;
        WebPDataInit(&webp_data);
        struct DataGuard {
            WebPData* d;
            ~DataGuard() { WebPDataClear(d); }
        } guard{&webp_data};

        if (WebPAnimEncoderAssemble(enc_, &webp_data) == 0 ||
            webp_data.bytes == nullptr || webp_data.size == 0) {
            const char* err = WebPAnimEncoderGetError(enc_);
            return std::unexpected(ImageError{
                19, std::string("WebP animated assemble failed: ") +
                        (err != nullptr ? err : "unknown error")});
        }

        std::vector<uint8_t> encoded(webp_data.bytes, webp_data.bytes + webp_data.size);
        const bool has_meta =
            !xmp_.empty() || !metadata_.exif.empty() || !metadata_.icc.empty();
        if (has_meta && !detail::webp_attach_metadata_to_anim(encoded, xmp_, metadata_)) {
            LOG_WARNING("Image", "Animated WebP metadata mux failed; writing without metadata");
        }
        return encoded;
    }

private:
    WebPAnimatedEncoder() = default;

    WebPAnimEncoder* enc_ = nullptr;
    WebPConfig cfg_{};
    std::string xmp_;
    ImageMetadata metadata_;
    int width_ = 0;
    int height_ = 0;
    int current_timestamp_ms_ = 0;
    int frame_count_ = 0;
    bool finished_ = false;
};

} // namespace

auto max_animated_pixels_from_env() -> uint64_t {
    if (const char* env = std::getenv("UPIX_MAX_ANIMATED_PIXELS");
        env != nullptr && *env != '\0') {
        uint64_t val = 0;
        const std::string_view sv(env);
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
        if (ec == std::errc{} && ptr == sv.data() + sv.size() && val > 0) {
            return val;
        }
    }
    return kDefaultMaxAnimatedPixels;
}

auto is_animated_output_format(std::string_view format) -> bool {
    const std::string fmt = detail::normalize_image_format(format);
    return fmt == "gif" || fmt == "webp";
}

auto probe_animation(std::string_view format, std::span<const uint8_t> data)
    -> AnimationInfo {
    const std::string fmt = detail::normalize_image_format(format);
    if (fmt == "gif" || (fmt.empty() && looks_like_gif(data))) {
        return detail::probe_gif_animation(data);
    }
    if (fmt == "webp" || (fmt.empty() && looks_like_webp(data))) {
        return probe_webp_animation(data);
    }
    return {};
}

auto AnimatedDecoder::open(std::string_view format,
                           std::span<const uint8_t> data,
                           uint64_t max_total_pixels)
    -> expected<std::unique_ptr<AnimatedDecoder>, ImageError> {
    const std::string fmt = detail::normalize_image_format(format);
    if (fmt == "gif" || (fmt.empty() && looks_like_gif(data))) {
        return detail::open_gif_decoder(data, max_total_pixels);
    }
    if (fmt == "webp" || (fmt.empty() && looks_like_webp(data))) {
        return WebPAnimatedDecoder::create(data, max_total_pixels);
    }
    return std::unexpected(ImageError{
        8, "Unsupported animated image format: " + std::string(format)});
}

auto AnimatedEncoder::open(std::string_view format,
                           int width,
                           int height,
                           int loop_count,
                           int quality,
                           const std::string& xmp,
                           const EncoderOptions& opts,
                           const ImageMetadata& metadata)
    -> expected<std::unique_ptr<AnimatedEncoder>, ImageError> {
    const std::string fmt = detail::normalize_image_format(format);
    if (fmt == "gif") {
        return detail::open_gif_encoder(width, height, loop_count, xmp,
                                        /*write_netscape_loop=*/true);
    }
    if (fmt == "webp") {
        return WebPAnimatedEncoder::create(width, height, loop_count, quality,
                                           xmp, opts, metadata);
    }
    return std::unexpected(ImageError{
        22, "Unsupported animated output format: " + std::string(format)});
}

auto load_animated_from_memory(std::string_view format,
                               std::span<const uint8_t> data,
                               uint64_t max_total_pixels)
    -> expected<AnimatedImage, ImageError> {
    auto dec_res = AnimatedDecoder::open(format, data, max_total_pixels);
    if (!dec_res.has_value()) {
        return std::unexpected(dec_res.error());
    }
    auto& dec = *dec_res.value();
    AnimatedImage anim;
    anim.width = dec.width();
    anim.height = dec.height();
    anim.loop_count = dec.loop_count();
    anim.metadata = dec.metadata();
    anim.frames.reserve(static_cast<size_t>(std::max(0, dec.frame_count())));
    while (dec.has_more_frames()) {
        auto frame_res = dec.next_frame();
        if (!frame_res.has_value()) {
            return std::unexpected(frame_res.error());
        }
        anim.frames.push_back(std::move(frame_res.value()));
    }
    if (anim.frames.empty()) {
        return std::unexpected(ImageError{7, "Animated image contains no frames"});
    }
    return anim;
}

auto load_animated(const std::filesystem::path& path, uint64_t max_total_pixels)
    -> expected<AnimatedImage, ImageError> {
    auto raw = Image::load_raw(path);
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    return load_animated_from_memory(path.extension().string(), raw.value(),
                                     max_total_pixels);
}

auto save_animated_to_memory(const AnimatedImage& anim,
                             std::string_view format,
                             int quality,
                             const std::string& xmp,
                             const EncoderOptions& opts,
                             const ImageMetadata& metadata)
    -> expected<std::vector<uint8_t>, ImageError> {
    if (anim.frames.empty()) {
        return std::unexpected(ImageError{18, "Cannot save empty animation"});
    }
    const int w = anim.width > 0 ? anim.width : anim.frames.front().image.width();
    const int h = anim.height > 0 ? anim.height : anim.frames.front().image.height();
    const ImageMetadata& effective_meta = metadata.empty() ? anim.metadata : metadata;
    auto enc_res = AnimatedEncoder::open(format, w, h, anim.loop_count, quality,
                                         xmp, opts, effective_meta);
    if (!enc_res.has_value()) {
        return std::unexpected(enc_res.error());
    }
    auto& enc = *enc_res.value();
    for (const auto& frame : anim.frames) {
        auto add_res = enc.add_frame(frame.image, frame.delay_ms);
        if (!add_res.has_value()) {
            return std::unexpected(add_res.error());
        }
    }
    return enc.finish();
}

auto save_animated(const AnimatedImage& anim,
                   const std::filesystem::path& path,
                   int quality,
                   const std::string& xmp,
                   const EncoderOptions& opts,
                   const ImageMetadata& metadata)
    -> expected<void, ImageError> {
    auto encoded = save_animated_to_memory(anim, path.extension().string(),
                                           quality, xmp, opts, metadata);
    if (!encoded.has_value()) {
        return std::unexpected(encoded.error());
    }
    return detail::write_file(path, encoded.value());
}

} // namespace upix
