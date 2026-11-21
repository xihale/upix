#include "image.hpp"
#include "image_internal.hpp"
#include "image_avif.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <new>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace upix {

namespace detail {

auto normalize_image_format(std::string_view format) -> std::string {
    auto normalized = format
        | std::views::filter([](unsigned char ch) {
              return ch != '.' && !std::isspace(ch);
          })
        | std::views::transform([](unsigned char ch) {
              return static_cast<char>(std::tolower(ch));
          });
    return {normalized.begin(), normalized.end()};
}

auto read_file(const std::filesystem::path& path) -> expected<std::vector<uint8_t>, ImageError> {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return std::unexpected(ImageError{1, "Cannot open file: " + path.string()});
    }
    // file_size (error_code) instead of tellg(): tellg returns -1 for a
    // non-seekable source (FIFO, /dev/stdin, most /proc entries) and the
    // implicit size_t conversion turned that into a SIZE_MAX-sized vector
    // whose std::length_error escaped this expected-returning API and
    // terminated callers that had no handler. The read below still rejects
    // a file that changed size in between.
    std::error_code size_ec;
    const auto file_size = std::filesystem::file_size(path, size_ec);
    if (size_ec) {
        return std::unexpected(ImageError{2, "Cannot determine file size: " + path.string()});
    }
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> buffer;
    try {
        buffer.resize(static_cast<size_t>(file_size));
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{2, "File too large to load: " + path.string()});
    }
    if (!file.read(reinterpret_cast<char*>(buffer.data()),
                   static_cast<std::streamsize>(file_size))) {
        return std::unexpected(ImageError{2, "Failed to read file: " + path.string()});
    }
    return buffer;
}

auto staging_path_for(const std::filesystem::path& path) -> std::filesystem::path {
#ifdef _WIN32
    const long pid = static_cast<long>(::_getpid());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    auto tmp = path;
    tmp += std::format(".upix-tmp-{}-{}", pid,
                       std::hash<std::thread::id>{}(std::this_thread::get_id()));
    return tmp;
}

auto publish_staged_file(const std::filesystem::path& tmp,
                         const std::filesystem::path& path) -> expected<void, ImageError> {
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        return std::unexpected(ImageError{22, "Failed to publish output: " + ec.message()});
    }
    return {};
}

auto write_file(const std::filesystem::path& path, std::span<const uint8_t> data) -> expected<void, ImageError> {
    // Publish via rename: two writers can target the same output path
    // concurrently (two daemon connections deriving one default name, or a
    // daemon racing an inline run), and in-place ofstream writes would
    // interleave their streams into a corrupt file both sides report as
    // saved. Readers only ever see complete files; the last publisher
    // wins. POSIX/macOS rename replaces existing targets (no Windows CLI
    // target).
    const std::filesystem::path tmp = staging_path_for(path);
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            return std::unexpected(ImageError{3, "Cannot open file for writing: " + tmp.string()});
        }
        if (!file.write(reinterpret_cast<const char*>(data.data()),
                        static_cast<std::streamsize>(data.size()))) {
            std::error_code rm_ec;
            std::filesystem::remove(tmp, rm_ec);
            return std::unexpected(ImageError{4, "Failed to write file: " + tmp.string()});
        }
    }
    return publish_staged_file(tmp, path);
}

} // namespace detail

Image::Image(int width, int height, int channels)
    : width_(width), height_(height), channels_(channels) {
    // +16 slack: the Vulkan upload path (ncnn record_clone on a 1-D u8 Mat)
    // copies rounded-up-to-16 bytes, which reads past a exactly-sized buffer.
    // size() stays w*h*c; the tail is never part of the image.
    data_.resize(static_cast<size_t>(width) * static_cast<size_t>(height) *
                     static_cast<size_t>(channels) +
                 16);
}

Image::Image(Image&& other) noexcept
    : data_(std::move(other.data_))
    , width_(other.width_)
    , height_(other.height_)
    , channels_(other.channels_) {
    other.width_ = 0;
    other.height_ = 0;
}

Image& Image::operator=(Image&& other) noexcept {
    if (this != &other) {
        data_ = std::move(other.data_);
        width_ = other.width_;
        height_ = other.height_;
        channels_ = other.channels_;
        other.width_ = 0;
        other.height_ = 0;
    }
    return *this;
}

auto Image::load(const std::filesystem::path& path)
    -> expected<Image, ImageError> {
    auto file_data = load_raw(path);
    if (!file_data.has_value()) {
        return std::unexpected(file_data.error());
    }

    std::string ext = path.extension().string();
    return load_from_memory(ext, file_data.value());
}

auto Image::load_raw(const std::filesystem::path& path)
    -> expected<std::vector<uint8_t>, ImageError> {
    std::error_code exists_ec;
    const bool present = std::filesystem::exists(path, exists_ec);
    if (exists_ec || !present) {
        return std::unexpected(ImageError{1, "File not found: " + path.string()});
    }
    return detail::read_file(path);
}

auto Image::load_from_memory(const std::string& format,
                             std::span<const uint8_t> data)
    -> expected<Image, ImageError> {
    try {
        const std::string fmt = detail::normalize_image_format(format);
        if (fmt == "png") {
            return detail::load_png(data);
        }
        if (fmt == "jpg" || fmt == "jpeg") {
            return detail::load_jpeg(data);
        }
        if (fmt == "webp") {
            return detail::load_webp(data);
        }
        if (fmt == "avif" || avif_codec::looks_like_avif(
                                        data.data(), data.size())) {
            return avif_codec::load(data);
        }
        return std::unexpected(ImageError{8, "Unsupported image format: " + format});
    } catch (const std::exception& e) {
        return std::unexpected(ImageError{9, "Exception during load: " + std::string(e.what())});
    }
}

auto Image::load_from_memory(const std::string& format,
                             const std::vector<uint8_t>& data)
    -> expected<Image, ImageError> {
    return load_from_memory(format, std::span<const uint8_t>{data});
}

auto fit_within(int width, int height, int max_dim) -> std::pair<int, int> {
    if (width <= 0 || height <= 0 || max_dim <= 0) {
        return {0, 0};
    }
    const int longest = std::max(width, height);
    if (longest <= max_dim) {
        return {width, height};  // never upscale
    }
    const double ratio = static_cast<double>(max_dim) / static_cast<double>(longest);
    int scaled_w = static_cast<int>(std::lround(width * ratio));
    int scaled_h = static_cast<int>(std::lround(height * ratio));
    scaled_w = std::clamp(scaled_w, 1, max_dim);
    scaled_h = std::clamp(scaled_h, 1, max_dim);
    return {scaled_w, scaled_h};
}

auto downscale_image(Image& image, int max_dim) -> bool {
    if (!image.valid()) {
        return false;
    }
    const auto [dst_w, dst_h] = fit_within(image.width(), image.height(), max_dim);
    if (dst_w <= 0 || dst_h <= 0) {
        return false;
    }
    if (dst_w == image.width() && dst_h == image.height()) {
        return false;
    }
    const int src_w = image.width();
    const int src_h = image.height();
    const int channels = image.channels();
    if (channels < 1 || channels > 4) {
        return false;  // the accumulator below is sized for the Image contract
    }
    Image out(dst_w, dst_h, channels);
    if (!out.valid()) {
        return false;
    }
    // Box filter: every destination pixel averages the source rectangle it
    // covers, so nothing is skipped (no aliasing) and a solid region keeps its
    // exact value. Source ranges are computed in 64-bit to keep large frames
    // from overflowing, and every range spans at least one pixel.
    for (int y = 0; y < dst_h; ++y) {
        const int sy0 = static_cast<int>(static_cast<int64_t>(y) * src_h / dst_h);
        const int sy1 = std::max(
            sy0 + 1, static_cast<int>(static_cast<int64_t>(y + 1) * src_h / dst_h));
        for (int x = 0; x < dst_w; ++x) {
            const int sx0 = static_cast<int>(static_cast<int64_t>(x) * src_w / dst_w);
            const int sx1 = std::max(
                sx0 + 1, static_cast<int>(static_cast<int64_t>(x + 1) * src_w / dst_w));
            uint32_t acc[4] = {0, 0, 0, 0};
            for (int sy = sy0; sy < sy1; ++sy) {
                const uint8_t* row =
                    image.data() + static_cast<size_t>(sy) * static_cast<size_t>(src_w) *
                                       static_cast<size_t>(channels);
                for (int sx = sx0; sx < sx1; ++sx) {
                    const uint8_t* px =
                        row + static_cast<size_t>(sx) * static_cast<size_t>(channels);
                    for (int k = 0; k < channels; ++k) {
                        acc[k] += px[k];
                    }
                }
            }
            const uint32_t count = static_cast<uint32_t>(sx1 - sx0) *
                                   static_cast<uint32_t>(sy1 - sy0);
            uint8_t* dst = out.data() +
                           (static_cast<size_t>(y) * static_cast<size_t>(dst_w) +
                            static_cast<size_t>(x)) *
                               static_cast<size_t>(channels);
            for (int k = 0; k < channels; ++k) {
                dst[k] = static_cast<uint8_t>((acc[k] + count / 2) / count);
            }
        }
    }
    image = std::move(out);
    return true;
}

auto Image::load_scaled(const std::filesystem::path& path, int max_dim)
    -> expected<Image, ImageError> {
    auto file_data = load_raw(path);
    if (!file_data.has_value()) {
        return std::unexpected(file_data.error());
    }
    return load_from_memory_scaled(path.extension().string(), *file_data, max_dim);
}

auto Image::load_from_memory_scaled(const std::string& format,
                                    const std::vector<uint8_t>& data, int max_dim)
    -> expected<Image, ImageError> {
    // JPEG does the reduction inside the decoder (see load_jpeg); the other
    // formats have no cheap decode-time scaling here, so they decode at full
    // size and are box-downsampled below. avif has no in-memory scaled entry
    // point in this build, so it takes the same fallback.
    expected<Image, ImageError> decoded = [&]() -> expected<Image, ImageError> {
        const std::string fmt = detail::normalize_image_format(format);
        if ((fmt == "jpg" || fmt == "jpeg") && max_dim > 0) {
            try {
                return detail::load_jpeg(data, max_dim);
            } catch (const std::exception& e) {
                return std::unexpected(
                    ImageError{9, "Exception during load: " + std::string(e.what())});
            }
        }
        return load_from_memory(format, data);
    }();
    if (!decoded.has_value()) {
        return decoded;
    }
    // Finishes the cap for formats without decoder-level scaling and for the
    // 1/8 floor of libjpeg (a huge source still overshoots `max_dim`).
    downscale_image(*decoded, max_dim);
    return decoded;
}

auto Image::save(const std::filesystem::path& path, int quality,
                 const std::string& xmp, const EncoderOptions& opts) const
    -> expected<void, ImageError> {
    // Very large PNG outputs go straight to disk row-by-row instead of
    // materializing the whole compressed file (plus the fast path's ~2x raw
    // transient) in RAM.
    const std::string fmt = detail::normalize_image_format(path.extension().string());
    if ((fmt.empty() || fmt == "png") && size() >= detail::kPngStreamingThresholdBytes) {
        return detail::save_png_streaming(*this, path,
                                          detail::png_libdeflate_level(quality, opts), xmp);
    }

    auto encoded = save_to_memory(path.extension().string(), quality, xmp, opts);
    if (!encoded.has_value()) {
        return std::unexpected(encoded.error());
    }
    return detail::write_file(path, *encoded);
}

auto Image::save_to_memory(const std::string& format, int quality,
                           const std::string& xmp, const EncoderOptions& opts) const
    -> expected<std::vector<uint8_t>, ImageError> {
    const std::string normalized_format = detail::normalize_image_format(format);
    const std::string output_format = normalized_format.empty() ? "png" : normalized_format;
    // volatile: this value must survive libpng/libjpeg setjmp/longjmp error unwinding.
    const volatile int clamped_quality = std::clamp(quality, 1, 100);

    try {
        if (output_format == "png") {
            return detail::save_png_to_memory(*this, clamped_quality, xmp, opts);
        }

        if (output_format == "jpg" || output_format == "jpeg") {
            return detail::save_jpeg_to_memory(*this, clamped_quality, xmp, opts);
        }

        if (output_format == "avif") {
            return avif_codec::save(*this, clamped_quality, xmp, opts);
        }

        if (output_format == "webp") {
            return detail::save_webp_to_memory(*this, clamped_quality, xmp, opts);
        }

        return std::unexpected(ImageError{22, "Unsupported save format: " + output_format});
    } catch (const std::exception& e) {
        return std::unexpected(ImageError{23, "Exception during memory save: " + std::string(e.what())});
    }
}

} // namespace upix
