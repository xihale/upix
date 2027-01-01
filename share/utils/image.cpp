#include "image.hpp"
#include "image_internal.hpp"
#include "image_avif.hpp"
#include "logger.hpp"

#include <algorithm>
#include <atomic>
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

auto read_file(const std::filesystem::path& path) -> std::expected<std::vector<uint8_t>, ImageError> {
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
                         const std::filesystem::path& path) -> std::expected<void, ImageError> {
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        return std::unexpected(ImageError{22, "Failed to publish output: " + ec.message()});
    }
    return {};
}

auto write_file(const std::filesystem::path& path, std::span<const uint8_t> data) -> std::expected<void, ImageError> {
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

Image::Image(int width, int height, int channels, int bit_depth)
    : width_(width), height_(height), channels_(channels),
      bit_depth_(bit_depth == 16 ? 16 : 8) {
    const size_t samples = static_cast<size_t>(width) * static_cast<size_t>(height) *
                           static_cast<size_t>(channels);
    if (bit_depth_ == 16) {
        data16_.resize(samples);
    } else {
        // +16 slack: the Vulkan upload path (ncnn record_clone on a 1-D u8 Mat)
        // copies rounded-up-to-16 bytes, which reads past a exactly-sized buffer.
        // size() stays w*h*c; the tail is never part of the image.
        data_.resize(samples + 16);
    }
}

Image::Image(Image&& other) noexcept
    : data_(std::move(other.data_))
    , data16_(std::move(other.data16_))
    , width_(other.width_)
    , height_(other.height_)
    , channels_(other.channels_)
    , bit_depth_(other.bit_depth_)
    , metadata_(std::move(other.metadata_)) {
    other.width_ = 0;
    other.height_ = 0;
    other.bit_depth_ = 8;
}

Image& Image::operator=(Image&& other) noexcept {
    if (this != &other) {
        data_ = std::move(other.data_);
        data16_ = std::move(other.data16_);
        width_ = other.width_;
        height_ = other.height_;
        channels_ = other.channels_;
        bit_depth_ = other.bit_depth_;
        metadata_ = std::move(other.metadata_);
        other.width_ = 0;
        other.height_ = 0;
        other.bit_depth_ = 8;
    }
    return *this;
}

auto Image::to_8bit() const -> Image {
    if (!valid()) {
        return {};
    }
    Image out(width_, height_, channels_, 8);
    const size_t n = sample_count();
    if (bit_depth_ == 16) {
        const uint16_t* src = data16_.data();
        uint8_t* dst = out.data();
        for (size_t i = 0; i < n; ++i) {
            dst[i] = downconvert_u16_to_u8(src[i]);
        }
    } else {
        std::copy_n(data_.data(), n, out.data());
    }
    out.set_metadata(metadata_);
    return out;
}

auto Image::ensure_8bit() -> Image& {
    if (is_16bit()) {
        *this = to_8bit();
    }
    return *this;
}

auto Image::as_8bit(Image& scratch) const -> const Image& {
    if (is_16bit()) {
        scratch = to_8bit();
        return scratch;
    }
    return *this;
}

auto Image::take_u8_pixels() -> std::vector<uint8_t> {
    if (!valid()) {
        data_.clear();
        data16_.clear();
        width_ = 0;
        height_ = 0;
        bit_depth_ = 8;
        return {};
    }
    std::vector<uint8_t> out;
    if (bit_depth_ == 16) {
        const size_t n = sample_count();
        out.resize(n);
        const uint16_t* src = data16_.data();
        for (size_t i = 0; i < n; ++i) {
            out[i] = downconvert_u16_to_u8(src[i]);
        }
        data16_.clear();
    } else {
        // Trim off the +16 Vulkan upload slack in place (shrinking never
        // reallocates) and transfer ownership out without copying.
        data_.resize(size());
        out = std::move(data_);
    }
    data_.clear();
    data16_.clear();
    width_ = 0;
    height_ = 0;
    bit_depth_ = 8;
    return out;
}

auto Image::load(const std::filesystem::path& path) -> std::expected<Image, ImageError> {
    auto file_data = load_raw(path);
    if (!file_data.has_value()) {
        return std::unexpected(file_data.error());
    }

    std::string ext = path.extension().string();
    return load_from_memory(ext, file_data.value());
}

auto Image::load_raw(const std::filesystem::path& path) -> std::expected<std::vector<uint8_t>, ImageError> {
    std::error_code exists_ec;
    const bool present = std::filesystem::exists(path, exists_ec);
    if (exists_ec || !present) {
        return std::unexpected(ImageError{1, "File not found: " + path.string()});
    }
    return detail::read_file(path);
}

auto Image::load_from_memory(const std::string& format,
                             std::span<const uint8_t> data) -> std::expected<Image, ImageError> {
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
        if (fmt == "bmp") {
            return detail::load_bmp(data);
        }
        if (fmt == "tif" || fmt == "tiff") {
            return detail::load_tiff(data);
        }
        if (fmt == "gif") {
            return detail::load_gif(data);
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
                             const std::vector<uint8_t>& data) -> std::expected<Image, ImageError> {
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
    Image out(dst_w, dst_h, channels, image.bit_depth());
    if (!out.valid()) {
        return false;
    }
    // Box filter: every destination pixel averages the source rectangle it
    // covers, so nothing is skipped (no aliasing) and a solid region keeps its
    // exact value. Source ranges are computed in 64-bit to keep large frames
    // from overflowing, and every range spans at least one pixel.
    if (image.is_16bit()) {
        for (int y = 0; y < dst_h; ++y) {
            const int sy0 = static_cast<int>(static_cast<int64_t>(y) * src_h / dst_h);
            const int sy1 = std::max(
                sy0 + 1, static_cast<int>(static_cast<int64_t>(y + 1) * src_h / dst_h));
            for (int x = 0; x < dst_w; ++x) {
                const int sx0 = static_cast<int>(static_cast<int64_t>(x) * src_w / dst_w);
                const int sx1 = std::max(
                    sx0 + 1, static_cast<int>(static_cast<int64_t>(x + 1) * src_w / dst_w));
                uint64_t acc[4] = {0, 0, 0, 0};
                for (int sy = sy0; sy < sy1; ++sy) {
                    const uint16_t* row =
                        image.data16() + static_cast<size_t>(sy) * static_cast<size_t>(src_w) *
                                             static_cast<size_t>(channels);
                    for (int sx = sx0; sx < sx1; ++sx) {
                        const uint16_t* px =
                            row + static_cast<size_t>(sx) * static_cast<size_t>(channels);
                        for (int k = 0; k < channels; ++k) {
                            acc[k] += px[k];
                        }
                    }
                }
                const uint64_t count = static_cast<uint64_t>(sx1 - sx0) *
                                       static_cast<uint64_t>(sy1 - sy0);
                uint16_t* dst = out.data16() +
                                (static_cast<size_t>(y) * static_cast<size_t>(dst_w) +
                                 static_cast<size_t>(x)) *
                                    static_cast<size_t>(channels);
                for (int k = 0; k < channels; ++k) {
                    dst[k] = static_cast<uint16_t>((acc[k] + count / 2) / count);
                }
            }
        }
    } else {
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
    }
    out.set_metadata(std::move(image.metadata()));
    image = std::move(out);
    return true;
}

namespace {

constexpr double kPi = 3.14159265358979323846;

auto sinc(double x) -> double {
    if (std::abs(x) < 1e-8) {
        return 1.0;
    }
    const double pix = kPi * x;
    return std::sin(pix) / pix;
}

auto lanczos3_weight(double x) -> double {
    const double ax = std::abs(x);
    if (ax >= 3.0) {
        return 0.0;
    }
    return sinc(ax) * sinc(ax / 3.0);
}

// Catmull-Rom bicubic (a = -0.5, support radius = 2).
auto bicubic_weight(double x) -> double {
    const double ax = std::abs(x);
    if (ax < 1.0) {
        return (1.5 * ax - 2.5) * ax * ax + 1.0;
    }
    if (ax < 2.0) {
        return ((-0.5 * ax + 2.5) * ax - 4.0) * ax + 2.0;
    }
    return 0.0;
}

struct TapPlan {
    struct Entry {
        int start = 0;
        int count = 0;
        size_t offset = 0;
    };
    std::vector<Entry> entries;
    std::vector<float> weights;
};

auto build_tap_plan(int src_dim, int dst_dim, ResizeFilter filter) -> TapPlan {
    TapPlan plan;
    plan.entries.resize(static_cast<size_t>(dst_dim));

    const double radius = (filter == ResizeFilter::Lanczos3) ? 3.0 : 2.0;
    const double scale = static_cast<double>(src_dim) / static_cast<double>(dst_dim);
    const double filter_scale = std::max(1.0, scale);
    const double support = radius * filter_scale;

    const size_t approx_taps = static_cast<size_t>(std::ceil(support * 2.0)) + 2u;
    plan.weights.reserve(static_cast<size_t>(dst_dim) * approx_taps);

    for (int dst = 0; dst < dst_dim; ++dst) {
        const double center = (static_cast<double>(dst) + 0.5) * scale - 0.5;
        int first = static_cast<int>(std::floor(center - support));
        int last = static_cast<int>(std::ceil(center + support));
        first = std::clamp(first, 0, src_dim - 1);
        last = std::clamp(last, 0, src_dim - 1);

        const size_t offset = plan.weights.size();
        double sum = 0.0;
        for (int s = first; s <= last; ++s) {
            const double dist = (static_cast<double>(s) - center) / filter_scale;
            const double w = (filter == ResizeFilter::Lanczos3)
                                 ? lanczos3_weight(dist)
                                 : bicubic_weight(dist);
            plan.weights.push_back(static_cast<float>(w));
            sum += w;
        }

        const int count = last - first + 1;
        if (std::abs(sum) > 1e-12) {
            const double inv_sum = 1.0 / sum;
            for (int k = 0; k < count; ++k) {
                plan.weights[offset + static_cast<size_t>(k)] =
                    static_cast<float>(plan.weights[offset + static_cast<size_t>(k)] * inv_sum);
            }
        } else {
            plan.weights.resize(offset);
            const int nearest = std::clamp(static_cast<int>(std::llround(center)), 0, src_dim - 1);
            plan.weights.push_back(1.0f);
            first = nearest;
            plan.entries[static_cast<size_t>(dst)] = {first, 1, offset};
            continue;
        }

        plan.entries[static_cast<size_t>(dst)] = {first, count, offset};
    }
    return plan;
}

inline auto clamp_u8(float v) -> uint8_t {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return static_cast<uint8_t>(v + 0.5f);
}

inline auto clamp_u16(float v) -> uint16_t {
    if (v <= 0.0f) return 0;
    if (v >= 65535.0f) return 65535;
    return static_cast<uint16_t>(v + 0.5f);
}

template <typename SampleT, int Channels>
void resample_row_horizontal(const SampleT* src_row, int dst_width,
                             const TapPlan& plan_x, float* dst_row) {
    constexpr bool kHasAlpha = (Channels == 2 || Channels == 4);
    constexpr int kAlphaCh = Channels - 1;
    constexpr float kInvMaxSample =
        std::is_same_v<SampleT, uint16_t> ? (1.0f / 65535.0f) : (1.0f / 255.0f);
    for (int x = 0; x < dst_width; ++x) {
        const auto& tap = plan_x.entries[static_cast<size_t>(x)];
        const float* w_ptr = plan_x.weights.data() + tap.offset;
        float acc[Channels]{};
        if constexpr (kHasAlpha) {
            for (int k = 0; k < tap.count; ++k) {
                const float w = w_ptr[k];
                const SampleT* px =
                    src_row + static_cast<size_t>(tap.start + k) *
                                  static_cast<size_t>(Channels);
                const float a = static_cast<float>(px[kAlphaCh]) * kInvMaxSample;
                const float wa = w * a;
                for (int c = 0; c < kAlphaCh; ++c) {
                    acc[c] += static_cast<float>(px[c]) * wa;
                }
                acc[kAlphaCh] += static_cast<float>(px[kAlphaCh]) * w;
            }
        } else {
            for (int k = 0; k < tap.count; ++k) {
                const float w = w_ptr[k];
                const SampleT* px =
                    src_row + static_cast<size_t>(tap.start + k) *
                                  static_cast<size_t>(Channels);
                for (int c = 0; c < Channels; ++c) {
                    acc[c] += static_cast<float>(px[c]) * w;
                }
            }
        }
        float* dst_px = dst_row + static_cast<size_t>(x) * static_cast<size_t>(Channels);
        for (int c = 0; c < Channels; ++c) {
            dst_px[c] = acc[c];
        }
    }
}

}  // namespace

auto parse_resize_filter(std::string_view name) -> ResizeFilter {
    const std::string norm = detail::normalize_image_format(name);
    if (norm == "bicubic") {
        return ResizeFilter::Bicubic;
    }
    return ResizeFilter::Lanczos3;
}

auto resize_image(const Image& source, int dst_width, int dst_height, ResizeFilter filter,
                  size_t max_threads) -> std::expected<Image, ImageError> {
    if (!source.valid()) {
        return std::unexpected(ImageError{30, "Cannot resize invalid source image"});
    }
    if (dst_width <= 0 || dst_height <= 0) {
        return std::unexpected(ImageError{31, "Target resize dimensions must be positive"});
    }
    const int src_w = source.width();
    const int src_h = source.height();
    const int channels = source.channels();
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{32, "Unsupported channel count for resize"});
    }

    if (dst_width == src_w && dst_height == src_h) {
        Image copy(dst_width, dst_height, channels, source.bit_depth());
        if (source.is_16bit()) {
            std::copy_n(source.data16(), source.sample_count(), copy.data16());
        } else {
            std::copy_n(source.data(), source.sample_count(), copy.data());
        }
        return copy;
    }

    const bool has_alpha = (channels == 2 || channels == 4);
    const int alpha_ch = channels - 1;

    const TapPlan plan_x = build_tap_plan(src_w, dst_width, filter);
    const TapPlan plan_y = build_tap_plan(src_h, dst_height, filter);

    Image out;
    try {
        out = Image(dst_width, dst_height, channels, source.bit_depth());
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{33, "Out of memory allocating resized image"});
    }

    const size_t src_row_samples =
        static_cast<size_t>(src_w) * static_cast<size_t>(channels);
    const size_t row_floats =
        static_cast<size_t>(dst_width) * static_cast<size_t>(channels);

    std::atomic<bool> oom{false};

    auto run_resize = [&]<typename SampleT>(const SampleT* src_data, SampleT* out_data) {
        constexpr float kMaxSample =
            std::is_same_v<SampleT, uint16_t> ? 65535.0f : 255.0f;
        auto clamp_sample = [](float v) -> SampleT {
            if constexpr (std::is_same_v<SampleT, uint16_t>) {
                return clamp_u16(v);
            } else {
                return clamp_u8(v);
            }
        };

        auto process_strip = [&](int y_begin, int y_end) {
            int max_y_taps = 1;
            for (int y = y_begin; y < y_end; ++y) {
                max_y_taps = std::max(max_y_taps, plan_y.entries[static_cast<size_t>(y)].count);
            }
            const size_t ring_rows = static_cast<size_t>(max_y_taps);

            std::vector<float> ring_buf;
            std::vector<float> acc_row;
            std::vector<int> slot_src_y;
            try {
                ring_buf.resize(ring_rows * row_floats);
                acc_row.resize(row_floats);
                slot_src_y.assign(ring_rows, -1);
            } catch (const std::bad_alloc&) {
                oom.store(true, std::memory_order_relaxed);
                return;
            }

            for (int y = y_begin; y < y_end; ++y) {
                if (oom.load(std::memory_order_relaxed)) {
                    return;
                }
                const auto& tap = plan_y.entries[static_cast<size_t>(y)];
                const float* w_ptr = plan_y.weights.data() + tap.offset;

                // Pass 1 (horizontal, on demand): populate only the source rows needed
                // by output row y into the compact per-worker ring buffer.
                for (int k = 0; k < tap.count; ++k) {
                    const int sy = tap.start + k;
                    const size_t slot = static_cast<size_t>(sy) % ring_rows;
                    if (slot_src_y[slot] != sy) {
                        const SampleT* src_row = src_data + static_cast<size_t>(sy) * src_row_samples;
                        float* ring_row = ring_buf.data() + slot * row_floats;
                        switch (channels) {
                            case 1:
                                resample_row_horizontal<SampleT, 1>(src_row, dst_width, plan_x, ring_row);
                                break;
                            case 2:
                                resample_row_horizontal<SampleT, 2>(src_row, dst_width, plan_x, ring_row);
                                break;
                            case 3:
                                resample_row_horizontal<SampleT, 3>(src_row, dst_width, plan_x, ring_row);
                                break;
                            case 4:
                                resample_row_horizontal<SampleT, 4>(src_row, dst_width, plan_x, ring_row);
                                break;
                            default:
                                break;
                        }
                        slot_src_y[slot] = sy;
                    }
                }

                // Pass 2 (vertical, row-major): outer loop over tap index k, inner loop
                // linear across the contiguous float row for cache locality and SIMD.
                const float w0 = w_ptr[0];
                const float* row0 =
                    ring_buf.data() + (static_cast<size_t>(tap.start) % ring_rows) * row_floats;
                for (size_t i = 0; i < row_floats; ++i) {
                    acc_row[i] = row0[i] * w0;
                }
                for (int k = 1; k < tap.count; ++k) {
                    const float w = w_ptr[k];
                    const float* row_k =
                        ring_buf.data() +
                        (static_cast<size_t>(tap.start + k) % ring_rows) * row_floats;
                    for (size_t i = 0; i < row_floats; ++i) {
                        acc_row[i] += row_k[i] * w;
                    }
                }

                SampleT* out_row = out_data + static_cast<size_t>(y) * row_floats;
                if (has_alpha) {
                    for (int x = 0; x < dst_width; ++x) {
                        const size_t x_off = static_cast<size_t>(x) * static_cast<size_t>(channels);
                        const float* acc = acc_row.data() + x_off;
                        SampleT* dst_px = out_row + x_off;
                        const float alpha_clamped = std::clamp(acc[alpha_ch], 0.0f, kMaxSample);
                        const SampleT a_out = clamp_sample(alpha_clamped);
                        if (alpha_clamped > 1e-3f) {
                            const float inv_a = kMaxSample / alpha_clamped;
                            for (int c = 0; c < alpha_ch; ++c) {
                                dst_px[c] = clamp_sample(acc[c] * inv_a);
                            }
                        } else {
                            for (int c = 0; c < alpha_ch; ++c) {
                                dst_px[c] = 0;
                            }
                        }
                        dst_px[alpha_ch] = a_out;
                    }
                } else {
                    for (size_t i = 0; i < row_floats; ++i) {
                        out_row[i] = clamp_sample(acc_row[i]);
                    }
                }
            }
        };

        const size_t hw = static_cast<size_t>(std::max(1u, std::thread::hardware_concurrency()));
        const size_t auto_cap = std::min(hw, size_t{8});
        const size_t thread_cap = (max_threads > 0) ? std::min(max_threads, auto_cap) : auto_cap;
        const size_t dst_pixels = static_cast<size_t>(dst_width) * static_cast<size_t>(dst_height);

        if (thread_cap > 1 && dst_pixels >= (256u * 1024u) && dst_height >= 16) {
            const size_t threads = std::min(thread_cap, static_cast<size_t>(dst_height));
            const int rows_per_thread =
                static_cast<int>((static_cast<size_t>(dst_height) + threads - 1) / threads);
            std::vector<std::jthread> workers;
            workers.reserve(threads - 1);
            int y0 = 0;
            for (size_t i = 0; i < threads && y0 < dst_height; ++i) {
                const int y1 = std::min(dst_height, y0 + rows_per_thread);
                if (i + 1 < threads && y1 < dst_height) {
                    workers.emplace_back([&, y0, y1]() { process_strip(y0, y1); });
                } else {
                    process_strip(y0, y1);
                }
                y0 = y1;
            }
        } else {
            process_strip(0, dst_height);
        }
    };

    if (source.is_16bit()) {
        run_resize(source.data16(), out.data16());
    } else {
        run_resize(source.data(), out.data());
    }

    if (oom.load(std::memory_order_relaxed)) {
        return std::unexpected(ImageError{33, "Out of memory allocating resize buffer"});
    }

    return out;
}

auto Image::load_scaled(const std::filesystem::path& path, int max_dim) -> std::expected<Image, ImageError> {
    auto file_data = load_raw(path);
    if (!file_data.has_value()) {
        return std::unexpected(file_data.error());
    }
    return load_from_memory_scaled(path.extension().string(), *file_data, max_dim);
}

auto Image::load_from_memory_scaled(const std::string& format, const std::vector<uint8_t>& data,
                                    int max_dim) -> std::expected<Image, ImageError> {
    // JPEG and static WebP perform the reduction inside the decoder (see
    // load_jpeg / load_webp); the other formats (and animated WebP frame 0
    // fallback) have no cheap decode-time scaling here, so they decode at full
    // size and are box-downsampled below. avif has no in-memory scaled entry
    // point in this build, so it takes the same fallback.
    std::expected<Image, ImageError> decoded = [&]() -> std::expected<Image, ImageError> {
        const std::string fmt = detail::normalize_image_format(format);
        if ((fmt == "jpg" || fmt == "jpeg") && max_dim > 0) {
            try {
                return detail::load_jpeg(data, max_dim);
            } catch (const std::exception& e) {
                return std::unexpected(
                    ImageError{9, "Exception during load: " + std::string(e.what())});
            }
        }
        if (fmt == "webp" && max_dim > 0) {
            try {
                return detail::load_webp(data, max_dim);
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
    // Finishes the cap for formats without decoder-level scaling, animated WebP
    // frame 0 fallback, and the 1/8 floor of libjpeg (a huge source still
    // overshoots `max_dim`).
    downscale_image(*decoded, max_dim);
    return decoded;
}

auto Image::save(const std::filesystem::path& path, int quality, const std::string& xmp, const EncoderOptions& opts,
                 const ImageMetadata& metadata) const -> std::expected<void, ImageError> {
    const ImageMetadata& effective_meta = metadata.empty() ? metadata_ : metadata;
    // Very large PNG outputs go straight to disk row-by-row instead of
    // materializing the whole compressed file (plus the fast path's ~2x raw
    // transient) in RAM.
    const std::string fmt = detail::normalize_image_format(path.extension().string());
    const int target_depth = resolve_output_bit_depth(bit_depth_, opts.bit_depth, fmt);
    const size_t target_raw_bytes = sample_count() * (target_depth == 16 ? 2u : 1u);
    if ((fmt.empty() || fmt == "png") && target_raw_bytes >= detail::kPngStreamingThresholdBytes) {
        return detail::save_png_streaming(*this, path,
                                          detail::png_libdeflate_level(quality, opts), xmp,
                                          effective_meta, opts);
    }

    if (fmt == "tif" || fmt == "tiff") {
        return detail::save_tiff_streaming(*this, path, xmp, effective_meta, opts);
    }

    if (fmt == "bmp") {
        if (opts.bit_depth == BitDepth::Bit16) {
            LOG_WARNING("Image",
                        "16-bit output requested (--bit-depth 16) is not supported for '{}' format; "
                        "falling back to 8-bit",
                        fmt);
        }
        return detail::save_bmp_streaming(*this, path);
    }

    auto encoded = save_to_memory(path.extension().string(), quality, xmp, opts, effective_meta);
    if (!encoded.has_value()) {
        return std::unexpected(encoded.error());
    }
    return detail::write_file(path, *encoded);
}

auto Image::save_to_memory(const std::string& format, int quality, const std::string& xmp, const EncoderOptions& opts,
                           const ImageMetadata& metadata) const -> std::expected<std::vector<uint8_t>, ImageError> {
    const ImageMetadata& effective_meta = metadata.empty() ? metadata_ : metadata;
    const std::string normalized_format = detail::normalize_image_format(format);
    const std::string output_format = normalized_format.empty() ? "png" : normalized_format;
    // volatile: this value must survive libpng/libjpeg setjmp/longjmp error unwinding.
    const volatile int clamped_quality = std::clamp(quality, 1, 100);

    try {
        if (output_format == "png") {
            return detail::save_png_to_memory(*this, clamped_quality, xmp, opts, effective_meta);
        }

        if (output_format == "tif" || output_format == "tiff") {
            return detail::save_tiff_to_memory(*this, xmp, effective_meta, opts);
        }

        if (opts.bit_depth == BitDepth::Bit16 && !format_supports_16bit(output_format)) {
            LOG_WARNING("Image",
                        "16-bit output requested (--bit-depth 16) is not supported for '{}' format; "
                        "falling back to 8-bit",
                        output_format);
        }

        // 8-bit-only formats: convert 16-bit images with rounded scaling once.
        Image downconverted;
        const Image& src8 = as_8bit(downconverted);

        if (output_format == "jpg" || output_format == "jpeg") {
            return detail::save_jpeg_to_memory(src8, clamped_quality, xmp, opts, effective_meta);
        }

        if (output_format == "avif") {
            return avif_codec::save(src8, clamped_quality, xmp, opts, effective_meta);
        }

        if (output_format == "webp") {
            return detail::save_webp_to_memory(src8, clamped_quality, xmp, opts, effective_meta);
        }

        if (output_format == "bmp") {
            return detail::save_bmp_to_memory(src8);
        }

        if (output_format == "gif") {
            return detail::save_gif_to_memory(*this, xmp);
        }

        return std::unexpected(ImageError{22, "Unsupported save format: " + output_format});
    } catch (const std::exception& e) {
        return std::unexpected(ImageError{23, "Exception during memory save: " + std::string(e.what())});
    }
}

} // namespace upix
