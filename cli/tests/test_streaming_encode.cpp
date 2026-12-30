// Streaming row-band output — pipeline sink + line-encodable formats.
//
// Contract under test:
//   1. TileProcessor::process_image_u8 accepts an optional row-band sink; when
//      it is set the finalized output bands are handed to it strictly in
//      order, non-overlapping, covering [0, out_height) exactly once, and the
//      bytes match a full-frame run bit for bit (same blend + quantize math,
//      only the destination of the finalized band differs). output_data may
//      be nullptr in sink mode — no whole-frame buffer exists there. That
//      holds for the alpha-bicubic bypass too: the host-side alpha is scaled
//      per band into the band's 4th channel, so an RGBA image into a
//      3-channel model streams with no whole-frame buffer at all.
//   2. StreamingImageEncoder (PNG via libpng, JPEG via libjpeg) turns those
//      bands into the same bytes the whole-frame encoders produce: the PNG
//      file is bit-identical to the libpng whole-frame streaming writer and
//      decodes to pixels identical to the libdeflate whole-frame writer;
//      the JPEG decodes to >= 40 dB PSNR vs the whole-frame libjpeg encode.
//   3. Misuse is reported, not crashed on: out-of-order or incomplete band
//      feeds fail finish() (and leave no staged file behind).
//   4. On a real Vulkan device the banded queue tier honors the sink the same
//      way (skipped loudly when no device/model is available, like
//      test_gpu_band_pipeline).
//
// Built as `test_streaming_encode`.
#include "core/tile_processor.hpp"
#include "core/engine.hpp"
#include "core/engine_setup.hpp"
#include "core/gpu_deep_idle.hpp"
#include "utils/image.hpp"
#include "utils/image_internal.hpp"
#include "utils/streaming_encoder.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <expected>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

constexpr const char* kXmp =
    "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">test-packet</x:xmpmeta>";

// Deterministic stub engine: out[i] = in[i % in_count] * 2 + 0.25f (exact in
// binary floating point; same oracle pattern as test_tile_band_pipeline).
class StubEngine final : public Engine {
public:
    StubEngine(int scale_factor, int model_input_channels)
        : scale_factor_(scale_factor), model_input_channels_(model_input_channels) {}

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        if (cancel_flag.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        const size_t in_count =
            static_cast<size_t>(width) * static_cast<size_t>(height) *
            static_cast<size_t>(channels);
        const size_t out_count =
            in_count * static_cast<size_t>(scale_factor_) *
            static_cast<size_t>(scale_factor_);
        process_calls_++;
        for (size_t i = 0; i < out_count; ++i) {
            output[i] = input[i % in_count] * 2.0f + 0.25f;
        }
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::CPU; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "stub"; }
    int get_scale_factor() const override { return scale_factor_; }
    int model_input_channels() const override { return model_input_channels_; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override {
        return {1u << 20, 1u << 20};
    }

private:
    int scale_factor_ = 2;
    int model_input_channels_ = 3;

public:
    int process_calls_ = 0;
};

// Collects the bands handed to a sink: arrival-ordered (y0, rows) ranges plus
// the concatenated bytes (stride = out_width * channels).
struct SinkCapture {
    int out_width = 0;
    int channels = 0;
    std::vector<std::pair<int, int>> ranges;
    std::vector<uint8_t> bytes;

    void reset(int width, int chans) {
        out_width = width;
        channels = chans;
        ranges.clear();
        bytes.clear();
    }
    void sink(int y0, int rows, const uint8_t* data) noexcept {
        ranges.emplace_back(y0, rows);
        bytes.insert(bytes.end(), data,
                     data + static_cast<size_t>(rows) * static_cast<size_t>(out_width) *
                                static_cast<size_t>(channels));
    }

    // Ordered, contiguous, exact coverage of [0, out_height).
    void check_coverage(int out_height, const char* what) const {
        CHECK(!ranges.empty());
        int expect_y0 = 0;
        for (const auto& [y0, rows] : ranges) {
            (void)what;
            CHECK(rows > 0);
            CHECK(y0 == expect_y0);
            expect_y0 = y0 + rows;
        }
        CHECK(expect_y0 == out_height);
    }
};

struct CaseConfig {
    int width = 10;
    int height = 7;
    int channels = 3;
    int tile_size = 4;
    int overlap = 1;
    int batch_size = 1;
    int scale = 2;
    int model_channels = 3;
};

// Runs the u8 pipeline full-frame and with a sink (output_data = nullptr),
// then asserts ordered/exact coverage and byte equality between the two.
void run_host_sink_case(const CaseConfig& cfg, bool alpha_bicubic = true) {
    StubEngine engine(cfg.scale, cfg.model_channels);

    const int out_width = cfg.width * cfg.scale;
    const int out_height = cfg.height * cfg.scale;
    std::vector<uint8_t> input(static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height) *
                               static_cast<size_t>(cfg.channels));
    for (size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<uint8_t>((i * 31 + 7) % 256);
    }
    std::vector<uint8_t> full_frame(static_cast<size_t>(out_width) *
                                        static_cast<size_t>(out_height) *
                                        static_cast<size_t>(cfg.channels),
                                    0xAB);

    std::atomic<bool> cancel{false};
    TileProcessor processor;
    auto full_result = processor.process_image_u8(
        input.data(), full_frame.data(), cfg.width, cfg.height, cfg.channels,
        engine, TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size},
        {}, cancel, alpha_bicubic);
    CHECK(full_result.has_value());
    if (!full_result.has_value()) {
        std::println(stderr, "  full-frame error: {}",
                     full_result.error().message);
    }

    SinkCapture captured;
    captured.reset(out_width, cfg.channels);
    auto sink_result = processor.process_image_u8(
        input.data(), /*output_data=*/nullptr, cfg.width, cfg.height, cfg.channels,
        engine, TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size},
        {}, cancel, alpha_bicubic,
        /*row_band_sink=*/[&captured](int y0, int rows, const uint8_t* data) {
            captured.sink(y0, rows, data);
        });
    CHECK(sink_result.has_value());
    if (!sink_result.has_value()) {
        std::println(stderr, "  sink error: {}", sink_result.error().message);
    }

    captured.check_coverage(out_height, "host");
    CHECK(captured.bytes == full_frame);
}

double psnr_db(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    CHECK(a.size() == b.size() && !a.empty());
    double squared = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
        squared += d * d;
    }
    const double mse = squared / static_cast<double>(a.size());
    return mse > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 1e9;
}

std::vector<uint8_t> read_file_bytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>());
}

// The libpng compression level the whole-frame paths use (mirrored from
// share/utils: png_zlib_level with -1 = derive from quality).
int png_level_from_quality(int quality, const EncoderOptions& opts) {
    if (opts.png_level >= 0) {
        return std::clamp(opts.png_level, 0, 9);
    }
    const int clamped = std::clamp(quality, 1, 100);
    return std::clamp(((100 - clamped) * 9 + 50) / 100, 0, 9);
}

std::filesystem::path test_dir() {
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                "upix_test_streaming_encode";
    std::filesystem::create_directories(dir);
    return dir;
}

// Synthetic image the codec-parity sections share (gradient + stripes, no
// engine involved): bands of 7 rows must reassemble the exact same file the
// whole-frame writers produce.
struct SyntheticImage {
    int width = 61;
    int height = 37;
    int channels = 3;
    std::vector<uint8_t> pixels;

    static SyntheticImage make(int width, int height, int channels) {
        SyntheticImage img;
        img.width = width;
        img.height = height;
        img.channels = channels;
        img.pixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height) *
                          static_cast<size_t>(channels));
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                uint8_t* px = img.pixels.data() +
                              (static_cast<size_t>(y) * static_cast<size_t>(width) +
                               static_cast<size_t>(x)) *
                                  static_cast<size_t>(channels);
                for (int c = 0; c < channels; ++c) {
                    px[c] = static_cast<uint8_t>((x * 4 + y * 7 + c * 61) % 256);
                }
            }
        }
        return img;
    }

    Image to_image() const {
        Image image(width, height, channels);
        std::memcpy(image.data(), pixels.data(), pixels.size());
        return image;
    }
};

void test_png_band_parity(const std::filesystem::path& dir) {
    const SyntheticImage img = SyntheticImage::make(61, 37, 3);
    const int quality = 90;
    const int level = png_level_from_quality(quality, EncoderOptions{});
    const Image image = img.to_image();

    // Whole-frame references: the libdeflate fast writer (Image::save below
    // the streaming threshold) and the libpng whole-frame streaming writer
    // (Image::save at/above it).
    auto ref_mem = detail::save_png_to_memory(image, quality, kXmp, {});
    CHECK(ref_mem.has_value());
    const auto ref_stream_path = dir / "ref_whole.png";
    auto ref_stream = detail::save_png_streaming(image, ref_stream_path, level, kXmp);
    CHECK(ref_stream.has_value());

    // Streaming encoder fed 7-row bands through the same interface the
    // pipeline's sink uses.
    const auto stream_path = dir / "banded.png";
    auto enc = StreamingImageEncoder::open(stream_path, "png", img.width, img.height,
                                           img.channels, quality, kXmp, {});
    CHECK(enc != nullptr);
    for (int y0 = 0; y0 < img.height; y0 += 7) {
        const int rows = std::min(7, img.height - y0);
        enc->write_rows(y0, rows,
                        img.pixels.data() + static_cast<size_t>(y0) *
                                                static_cast<size_t>(img.width) *
                                                static_cast<size_t>(img.channels));
    }
    auto finished = enc->finish();
    CHECK(finished.has_value());
    if (!finished.has_value()) {
        std::println(stderr, "  png finish error: {}", finished.error().message);
    }

    // Bit-identical to the libpng whole-frame streaming writer.
    const auto banded_bytes = read_file_bytes(stream_path);
    const auto ref_stream_bytes = read_file_bytes(ref_stream_path);
    if (banded_bytes != ref_stream_bytes) {
        std::println(stderr,
                     "  png bytes differ: banded={} whole-stream={} whole-mem={}",
                     banded_bytes.size(), ref_stream_bytes.size(), ref_mem->size());
    }
    CHECK(banded_bytes == ref_stream_bytes);

    // Decoded pixels identical to the libdeflate whole-frame writer's output.
    auto banded_img = Image::load(stream_path);
    CHECK(banded_img.has_value());
    auto ref_img = Image::load(ref_stream_path);
    CHECK(ref_img.has_value());
    CHECK(banded_img->width() == img.width && banded_img->height() == img.height);
    CHECK(std::memcmp(banded_img->data(), ref_img->data(),
                      static_cast<size_t>(img.width) * static_cast<size_t>(img.height) *
                          static_cast<size_t>(img.channels)) == 0);
    auto mem_img = Image::load_from_memory("png", ref_mem.value());
    CHECK(mem_img.has_value());
    CHECK(std::memcmp(banded_img->data(), mem_img->data(),
                      static_cast<size_t>(img.width) * static_cast<size_t>(img.height) *
                          static_cast<size_t>(img.channels)) == 0);
}

ImageMetadata make_rich_png_metadata() {
    ImageMetadata meta;
    meta.icc = {0x00, 0x00, 0x00, 0x20, 't', 'e', 's', 't', 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    meta.png_phys = PngPhys{2835u, 2835u, 1u};
    // Minimal valid little-endian TIFF header (II, 42, IFD0 offset 8, 0 entries, next IFD 0).
    meta.exif = {'I', 'I', 0x2A, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    PngTextChunk text_chunk;
    text_chunk.type = {'t', 'E', 'X', 't'};
    const std::string text_payload = std::string("Comment") + '\0' + "striped-memory-test";
    text_chunk.data.assign(text_payload.begin(), text_payload.end());
    meta.png_text_chunks.push_back(std::move(text_chunk));
    return meta;
}

void test_striped_png_memory_sink_parity(const std::filesystem::path& dir) {
    const ImageMetadata meta = make_rich_png_metadata();
    const int quality = 61; // PNG zlib level 4 (matches remote Coordinator path)
    const int level = detail::png_libdeflate_level(quality, EncoderOptions{});

    // 8-bit RGB + RGBA parity against FilePngSink and save_png_libdeflate.
    for (int ch : {3, 4}) {
        const SyntheticImage syn = SyntheticImage::make(73, 51, ch);
        const Image img = syn.to_image();

        const auto file_path = dir / ("mem_sink_u8_c" + std::to_string(ch) + ".png");
        auto file_res = detail::save_png_streaming(img, file_path, level, kXmp, meta);
        CHECK(file_res.has_value());
        const auto file_bytes = read_file_bytes(file_path);

        std::vector<uint8_t> mem_bytes;
        auto writer = detail::StripedPngWriter::open_memory(mem_bytes, img.width(), img.height(), img.channels(), level,
                                                            kXmp, meta, 8);
        CHECK(writer.has_value());
        const size_t stride = static_cast<size_t>(img.width()) * static_cast<size_t>(ch);
        for (int y0 = 0; y0 < img.height(); y0 += 11) {
            const int rows = std::min(11, img.height() - y0);
            (*writer)->write_rows(y0, rows, img.data() + static_cast<size_t>(y0) * stride);
        }
        auto fin = (*writer)->finish();
        CHECK(fin.has_value());
        CHECK(mem_bytes == file_bytes);

        auto ref_libdeflate = detail::save_png_to_memory(img, quality, kXmp, {}, meta);
        CHECK(ref_libdeflate.has_value());

        auto dec_mem = Image::load_from_memory("png", mem_bytes);
        auto dec_ref = Image::load_from_memory("png", *ref_libdeflate);
        CHECK(dec_mem.has_value() && dec_ref.has_value());
        CHECK(dec_mem->width() == img.width() && dec_mem->height() == img.height() && dec_mem->channels() == ch &&
              dec_mem->bit_depth() == 8);
        CHECK(std::memcmp(dec_mem->data(), dec_ref->data(), img.size()) == 0);

        const auto extracted = extract_image_metadata(mem_bytes, false);
        CHECK(extracted.icc == meta.icc);
        CHECK(extracted.png_phys.has_value());
        CHECK(extracted.png_phys->pixels_per_unit_x == 2835u && extracted.png_phys->pixels_per_unit_y == 2835u &&
              extracted.png_phys->unit_specifier == 1u);
        CHECK(extracted.exif == meta.exif);
        CHECK(!extracted.png_text_chunks.empty());
    }

    // 16-bit RGB parity through StripedPngWriter::open_memory.
    {
        Image img16(53, 41, 3, 16);
        for (size_t i = 0; i < img16.sample_count(); ++i) {
            img16.data16()[i] = static_cast<uint16_t>((i * 1031u + 17u) & 0xFFFFu);
        }
        EncoderOptions opts16;
        opts16.bit_depth = BitDepth::Bit16;
        const auto file_path = dir / "mem_sink_u16.png";
        auto file_res = detail::save_png_streaming(img16, file_path, level, kXmp, meta, opts16);
        CHECK(file_res.has_value());
        const auto file_bytes = read_file_bytes(file_path);

        std::vector<uint8_t> mem_bytes;
        auto writer = detail::StripedPngWriter::open_memory(mem_bytes, img16.width(), img16.height(), img16.channels(),
                                                            level, kXmp, meta, 16);
        CHECK(writer.has_value());
        const size_t row_samples = static_cast<size_t>(img16.width()) * 3u;
        for (int y0 = 0; y0 < img16.height(); y0 += 9) {
            const int rows = std::min(9, img16.height() - y0);
            (*writer)->write_rows_u16(y0, rows, img16.data16() + static_cast<size_t>(y0) * row_samples);
        }
        auto fin = (*writer)->finish();
        CHECK(fin.has_value());
        CHECK(mem_bytes == file_bytes);

        auto dec16 = Image::load_from_memory("png", mem_bytes);
        CHECK(dec16.has_value());
        CHECK(dec16->is_16bit() && dec16->width() == 53 && dec16->height() == 41 && dec16->channels() == 3);
        CHECK(std::memcmp(dec16->data16(), img16.data16(), img16.size()) == 0);
    }

    // Incomplete feed to memory sink must fail and clear output buffer.
    {
        std::vector<uint8_t> mem_bytes{0xAA, 0xBB};
        auto writer = detail::StripedPngWriter::open_memory(mem_bytes, 16, 16, 3, level, "", {});
        CHECK(writer.has_value());
        std::vector<uint8_t> partial(static_cast<size_t>(16) * 4u * 3u, 42);
        (*writer)->write_rows(0, 4, partial.data());
        auto fin = (*writer)->finish();
        CHECK(!fin.has_value());
        CHECK(mem_bytes.empty());
    }
}

void test_save_png_to_memory_parallel_threshold(const std::filesystem::path& dir) {
    const ImageMetadata meta = make_rich_png_metadata();
    const int quality = 61;
    const int level = detail::png_libdeflate_level(quality, EncoderOptions{});

    // 2400x2400 RGB = 17,280,000 raw bytes (>= kPngParallelMemoryThresholdBytes = 16 MiB).
    Image big(2400, 2400, 3, 8);
    CHECK(big.size() >= detail::kPngParallelMemoryThresholdBytes);
    for (int y = 0; y < big.height(); ++y) {
        uint8_t* row = big.data() + static_cast<size_t>(y) * static_cast<size_t>(big.width()) * 3u;
        for (int x = 0; x < big.width(); ++x) {
            row[x * 3 + 0] = static_cast<uint8_t>((x + y) & 0xFF);
            row[x * 3 + 1] = static_cast<uint8_t>((x * 3 + y) & 0xFF);
            row[x * 3 + 2] = static_cast<uint8_t>((y * 5) & 0xFF);
        }
    }

    auto mem_png = big.save_to_memory("png", quality, kXmp, {}, meta);
    CHECK(mem_png.has_value());

    // Must match save_png_streaming bit-for-bit, confirming parallel StripedPngWriter path.
    const auto stream_path = dir / "big_parallel_ref.png";
    auto stream_res = detail::save_png_streaming(big, stream_path, level, kXmp, meta);
    CHECK(stream_res.has_value());
    const auto stream_bytes = read_file_bytes(stream_path);
    CHECK(*mem_png == stream_bytes);

    auto decoded = Image::load_from_memory("png", *mem_png);
    CHECK(decoded.has_value());
    CHECK(decoded->width() == big.width() && decoded->height() == big.height() && decoded->channels() == 3 &&
          decoded->bit_depth() == 8);
    CHECK(std::memcmp(decoded->data(), big.data(), big.size()) == 0);

    const auto extracted = extract_image_metadata(*mem_png, false);
    CHECK(extracted.icc == meta.icc);
    CHECK(extracted.png_phys.has_value() && extracted.png_phys->pixels_per_unit_x == 2835u);
    CHECK(extracted.exif == meta.exif);
    CHECK(!extracted.png_text_chunks.empty());
}

void test_jpeg_band_parity(const std::filesystem::path& dir) {
    const SyntheticImage img = SyntheticImage::make(61, 37, 3);
    const int quality = 90;

    auto ref_mem = detail::save_jpeg_to_memory(img.to_image(), quality, kXmp, {});
    CHECK(ref_mem.has_value());

    const auto stream_path = dir / "banded.jpg";
    auto enc = StreamingImageEncoder::open(stream_path, "jpg", img.width, img.height,
                                           img.channels, quality, kXmp, {});
    CHECK(enc != nullptr);
    constexpr int kBandRows = 5;
    for (int y0 = 0; y0 < img.height; y0 += kBandRows) {
        const int rows = std::min(kBandRows, img.height - y0);
        enc->write_rows(y0, rows,
                        img.pixels.data() + static_cast<size_t>(y0) *
                                                static_cast<size_t>(img.width) *
                                                static_cast<size_t>(img.channels));
    }
    auto finished = enc->finish();
    CHECK(finished.has_value());
    if (!finished.has_value()) {
        std::println(stderr, "  jpeg finish error: {}", finished.error().message);
    }

    auto banded_img = Image::load(stream_path);
    CHECK(banded_img.has_value());
    auto ref_img = Image::load_from_memory("jpg", ref_mem.value());
    CHECK(ref_img.has_value());
    const double psnr = psnr_db(
        std::vector<uint8_t>(banded_img->data(),
                             banded_img->data() + banded_img->size()),
        std::vector<uint8_t>(ref_img->data(), ref_img->data() + ref_img->size()));
    std::println("jpeg banded vs whole-frame psnr = {:.1f} dB", psnr);
    CHECK(psnr >= 40.0);
}

void test_jpeg_rgba_band_parity(const std::filesystem::path& dir) {
    const int width = 32;
    const int height = 24;
    Image rgba(width, height, 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t idx =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
            rgba.data()[idx + 0] = 200;
            rgba.data()[idx + 1] = 40;
            rgba.data()[idx + 2] = 80;
            rgba.data()[idx + 3] = x < width / 2 ? 0 : (y < height / 2 ? 128 : 255);
        }
    }

    auto check_matte = [&](const char* name, const EncoderOptions& opts) {
        const int quality = 95;
        auto ref_mem = detail::save_jpeg_to_memory(rgba, quality, kXmp, opts);
        CHECK(ref_mem.has_value());

        const auto stream_path = dir / name;
        auto enc = StreamingImageEncoder::open(stream_path, "jpg", width, height, 4,
                                               quality, kXmp, opts);
        CHECK(enc != nullptr);
        constexpr int kBandRows = 5;
        for (int y0 = 0; y0 < height; y0 += kBandRows) {
            const int rows = std::min(kBandRows, height - y0);
            enc->write_rows(y0, rows,
                            rgba.data() + static_cast<size_t>(y0) * static_cast<size_t>(width) * 4);
        }
        auto finished = enc->finish();
        CHECK(finished.has_value());

        auto banded_img = Image::load(stream_path);
        CHECK(banded_img.has_value());
        CHECK(banded_img->channels() == 3);
        auto ref_img = Image::load_from_memory("jpg", ref_mem.value());
        CHECK(ref_img.has_value());
        const double psnr = psnr_db(
            std::vector<uint8_t>(banded_img->data(), banded_img->data() + banded_img->size()),
            std::vector<uint8_t>(ref_img->data(), ref_img->data() + ref_img->size()));
        std::println("jpeg rgba ({}) banded vs whole-frame psnr = {:.1f} dB", name, psnr);
        CHECK(psnr >= 40.0);
    };

    check_matte("banded_rgba_white.jpg", EncoderOptions{});
    EncoderOptions custom;
    custom.jpeg_matte_rgb = {20, 120, 220};
    check_matte("banded_rgba_custom.jpg", custom);
}

void test_encoder_rejects_bad_feeds(const std::filesystem::path& dir) {
    const SyntheticImage img = SyntheticImage::make(16, 12, 3);

    // Out-of-order feed: finish must fail, no staged file may survive.
    {
        const auto path = dir / "bad_order.png";
        auto enc = StreamingImageEncoder::open(path, "png", img.width, img.height,
                                               img.channels, 90, {}, {});
        CHECK(enc != nullptr);
        enc->write_rows(5, 3, img.pixels.data() + 5 * img.width * img.channels);
        auto finished = enc->finish();
        CHECK(!finished.has_value());
        enc.reset();
        CHECK(!std::filesystem::exists(path));
    }
    // Incomplete coverage: finish must fail and clean up.
    {
        const auto path = dir / "incomplete.jpg";
        auto enc = StreamingImageEncoder::open(path, "jpg", img.width, img.height,
                                               img.channels, 90, {}, {});
        CHECK(enc != nullptr);
        enc->write_rows(0, 4, img.pixels.data());
        auto finished = enc->finish();
        CHECK(!finished.has_value());
        enc.reset();
        CHECK(!std::filesystem::exists(path));
    }
    // Unsupported channel count for JPEG: open returns null (caller falls
    // back to the whole-frame path, which reports the same restriction).
    {
        auto enc = StreamingImageEncoder::open(dir / "unused.jpg", "jpg",
                                               img.width, img.height, 2, 90, {}, {});
        CHECK(enc == nullptr);
    }

    // supports_format contract across supported and unsupported formats.
    CHECK(StreamingImageEncoder::supports_format("png"));
    CHECK(StreamingImageEncoder::supports_format(".PNG"));
    CHECK(StreamingImageEncoder::supports_format("jpg"));
    CHECK(StreamingImageEncoder::supports_format("jpeg"));
    CHECK(StreamingImageEncoder::supports_format("bmp"));
    CHECK(StreamingImageEncoder::supports_format(".BMP"));
#ifdef UPIX_WITH_TIFF
    CHECK(StreamingImageEncoder::supports_format("tif"));
    CHECK(StreamingImageEncoder::supports_format(".TIFF"));
#else
    CHECK(!StreamingImageEncoder::supports_format("tif"));
    CHECK(!StreamingImageEncoder::supports_format("tiff"));
#endif
    CHECK(!StreamingImageEncoder::supports_format("webp"));
    CHECK(!StreamingImageEncoder::supports_format("avif"));
    CHECK(!StreamingImageEncoder::supports_format("gif"));

    // BMP out-of-order, incomplete, and 16-bit mismatch feeds fail & clean up.
    {
        const auto sub = dir / "bad_bmp";
        std::filesystem::create_directories(sub);
        const auto path = sub / "bad_order.bmp";
        auto enc = StreamingImageEncoder::open(path, "bmp", img.width, img.height,
                                               img.channels, 90, {}, {});
        CHECK(enc != nullptr);
        enc->write_rows(4, 3, img.pixels.data() + 4 * img.width * img.channels);
        CHECK(!enc->finish().has_value());
        enc.reset();
        CHECK(std::filesystem::is_empty(sub));
    }
    {
        const auto sub = dir / "incomplete_bmp";
        std::filesystem::create_directories(sub);
        const auto path = sub / "incomplete.bmp";
        auto enc = StreamingImageEncoder::open(path, "bmp", img.width, img.height,
                                               img.channels, 90, {}, {});
        CHECK(enc != nullptr);
        enc->write_rows(0, 4, img.pixels.data());
        CHECK(!enc->finish().has_value());
        enc.reset();
        CHECK(std::filesystem::is_empty(sub));
    }
    {
        const auto sub = dir / "u16_bmp";
        std::filesystem::create_directories(sub);
        // 16-bit BMP open returns nullptr (8-bit only)
        CHECK(StreamingImageEncoder::open(sub / "u16.bmp", "bmp", img.width, img.height,
                                          img.channels, 90, {}, {}, {}, 16) == nullptr);
        // Feeding write_rows_u16 to an 8-bit BMP writer poisons and cleans up.
        const auto path = sub / "mismatch.bmp";
        auto enc = StreamingImageEncoder::open(path, "bmp", img.width, img.height,
                                               img.channels, 90, {}, {}, {}, 8);
        CHECK(enc != nullptr);
        std::vector<uint16_t> u16_band(static_cast<size_t>(img.width) * 4u * static_cast<size_t>(img.channels), 0);
        enc->write_rows_u16(0, 4, u16_band.data());
        CHECK(!enc->finish().has_value());
        enc.reset();
        CHECK(std::filesystem::is_empty(sub));
    }

#ifdef UPIX_WITH_TIFF
    // TIFF out-of-order, incomplete, and bit-depth mismatch feeds fail & clean up.
    {
        const auto sub = dir / "bad_tiff";
        std::filesystem::create_directories(sub);
        const auto path = sub / "bad_order.tiff";
        auto enc = StreamingImageEncoder::open(path, "tiff", img.width, img.height,
                                               img.channels, 90, {}, {});
        CHECK(enc != nullptr);
        enc->write_rows(3, 4, img.pixels.data() + 3 * img.width * img.channels);
        CHECK(!enc->finish().has_value());
        enc.reset();
        CHECK(std::filesystem::is_empty(sub));
    }
    {
        const auto sub = dir / "incomplete_tiff";
        std::filesystem::create_directories(sub);
        const auto path = sub / "incomplete.tif";
        auto enc = StreamingImageEncoder::open(path, "tif", img.width, img.height,
                                               img.channels, 90, {}, {});
        CHECK(enc != nullptr);
        enc->write_rows(0, 5, img.pixels.data());
        CHECK(!enc->finish().has_value());
        enc.reset();
        CHECK(std::filesystem::is_empty(sub));
    }
    {
        const auto sub = dir / "mismatch_tiff";
        std::filesystem::create_directories(sub);
        const auto path = sub / "mismatch.tiff";
        auto enc = StreamingImageEncoder::open(path, "tiff", img.width, img.height,
                                               img.channels, 90, {}, {}, {}, 16);
        CHECK(enc != nullptr);
        enc->write_rows(0, 4, img.pixels.data());
        auto fin = enc->finish();
        CHECK(!fin.has_value());
        CHECK(fin.error().code == 3);
        enc.reset();
        CHECK(std::filesystem::is_empty(sub));
    }
#endif
}

void test_bmp_band_parity(const std::filesystem::path& dir) {
    // Odd width (61) exercises 4-byte row padding on 24-bit (1/3 ch) and
    // BITMAPV4HEADER on 32-bit (2/4 ch).
    for (int ch : {1, 2, 3, 4}) {
        const SyntheticImage syn = SyntheticImage::make(61, 37, ch);
        const Image img = syn.to_image();

        auto ref_mem = detail::save_bmp_to_memory(img);
        CHECK(ref_mem.has_value());

        const auto stream_path = dir / ("banded_c" + std::to_string(ch) + ".bmp");
        auto enc = StreamingImageEncoder::open(stream_path, "bmp", img.width(), img.height(),
                                               ch, 90, kXmp, {});
        CHECK(enc != nullptr);
        constexpr int kBandRows = 7;
        const size_t row_bytes = static_cast<size_t>(img.width()) * static_cast<size_t>(ch);
        for (int y0 = 0; y0 < img.height(); y0 += kBandRows) {
            const int rows = std::min(kBandRows, img.height() - y0);
            enc->write_rows(y0, rows, syn.pixels.data() + static_cast<size_t>(y0) * row_bytes);
        }
        auto finished = enc->finish();
        CHECK(finished.has_value());

        // Wire-format parity: streamed BMP is byte-identical to save_bmp_to_memory.
        const auto streamed_bytes = read_file_bytes(stream_path);
        CHECK(streamed_bytes == *ref_mem);

        auto dec = Image::load(stream_path);
        CHECK(dec.has_value());
        CHECK(dec->width() == img.width() && dec->height() == img.height());
        if (ch == 3 || ch == 4) {
            CHECK(dec->channels() == ch);
            CHECK(std::memcmp(dec->data(), img.data(), img.size()) == 0);
        } else if (ch == 1) {
            CHECK(dec->channels() == 3);
            for (int i = 0; i < img.width() * img.height(); ++i) {
                const uint8_t g = img.data()[static_cast<size_t>(i)];
                CHECK(dec->data()[static_cast<size_t>(i) * 3u + 0u] == g);
                CHECK(dec->data()[static_cast<size_t>(i) * 3u + 1u] == g);
                CHECK(dec->data()[static_cast<size_t>(i) * 3u + 2u] == g);
            }
        } else {
            CHECK(dec->channels() == 4);
            for (int i = 0; i < img.width() * img.height(); ++i) {
                const uint8_t g = img.data()[static_cast<size_t>(i) * 2u + 0u];
                const uint8_t a = img.data()[static_cast<size_t>(i) * 2u + 1u];
                CHECK(dec->data()[static_cast<size_t>(i) * 4u + 0u] == g);
                CHECK(dec->data()[static_cast<size_t>(i) * 4u + 1u] == g);
                CHECK(dec->data()[static_cast<size_t>(i) * 4u + 2u] == g);
                CHECK(dec->data()[static_cast<size_t>(i) * 4u + 3u] == a);
            }
        }
    }
}

#ifdef UPIX_WITH_TIFF
void test_tiff_band_parity(const std::filesystem::path& dir) {
    const ImageMetadata meta = make_rich_png_metadata();

    // 8-bit 1, 2, 3, and 4 channels via both "tif" and "tiff"
    for (int ch : {1, 2, 3, 4}) {
        const SyntheticImage syn = SyntheticImage::make(61, 37, ch);
        const Image img = syn.to_image();
        const std::string fmt = (ch % 2 == 0) ? "tif" : "tiff";

        auto ref_mem = detail::save_tiff_to_memory(img, kXmp, meta, {});
        CHECK(ref_mem.has_value());

        const auto stream_path = dir / ("banded_u8_c" + std::to_string(ch) + "." + fmt);
        auto enc = StreamingImageEncoder::open(stream_path, fmt, img.width(), img.height(),
                                               ch, 90, kXmp, {}, meta, 8);
        CHECK(enc != nullptr);
        constexpr int kBandRows = 7;
        const size_t row_bytes = static_cast<size_t>(img.width()) * static_cast<size_t>(ch);
        for (int y0 = 0; y0 < img.height(); y0 += kBandRows) {
            const int rows = std::min(kBandRows, img.height() - y0);
            enc->write_rows(y0, rows, syn.pixels.data() + static_cast<size_t>(y0) * row_bytes);
        }
        auto finished = enc->finish();
        CHECK(finished.has_value());

        auto dec_stream = Image::load(stream_path);
        auto dec_ref = Image::load_from_memory(fmt, *ref_mem);
        CHECK(dec_stream.has_value() && dec_ref.has_value());
        CHECK(dec_stream->width() == img.width() && dec_stream->height() == img.height() &&
              dec_stream->channels() == ch && dec_stream->bit_depth() == 8);
        CHECK(std::memcmp(dec_stream->data(), img.data(), img.size()) == 0);
        CHECK(std::memcmp(dec_stream->data(), dec_ref->data(), img.size()) == 0);
        CHECK(dec_stream->metadata().icc == meta.icc);
    }

    // 16-bit 1, 2, 3, and 4 channels via write_rows_u16
    for (int ch : {1, 2, 3, 4}) {
        Image img16(53, 39, ch, 16);
        for (size_t i = 0; i < img16.sample_count(); ++i) {
            img16.data16()[i] = static_cast<uint16_t>((i * 1031u + 29u) & 0xFFFFu);
        }
        EncoderOptions opts16;
        opts16.bit_depth = BitDepth::Bit16;
        auto ref_mem = detail::save_tiff_to_memory(img16, kXmp, meta, opts16);
        CHECK(ref_mem.has_value());

        const auto stream_path = dir / ("banded_u16_c" + std::to_string(ch) + ".tiff");
        auto enc = StreamingImageEncoder::open(stream_path, "tiff", img16.width(), img16.height(),
                                               ch, 90, kXmp, opts16, meta, 16);
        CHECK(enc != nullptr);
        constexpr int kBandRows = 9;
        const size_t row_samples = static_cast<size_t>(img16.width()) * static_cast<size_t>(ch);
        for (int y0 = 0; y0 < img16.height(); y0 += kBandRows) {
            const int rows = std::min(kBandRows, img16.height() - y0);
            enc->write_rows_u16(y0, rows, img16.data16() + static_cast<size_t>(y0) * row_samples);
        }
        auto finished = enc->finish();
        CHECK(finished.has_value());

        auto dec_stream = Image::load(stream_path);
        auto dec_ref = Image::load_from_memory("tiff", *ref_mem);
        CHECK(dec_stream.has_value() && dec_ref.has_value());
        CHECK(dec_stream->width() == img16.width() && dec_stream->height() == img16.height() &&
              dec_stream->channels() == ch && dec_stream->is_16bit());
        CHECK(std::memcmp(dec_stream->data16(), img16.data16(), img16.size()) == 0);
        CHECK(std::memcmp(dec_stream->data16(), dec_ref->data16(), img16.size()) == 0);
        CHECK(dec_stream->metadata().icc == meta.icc);
    }
}
#endif

// Real-device section: the banded GPU queue tier must honor the sink exactly
// like the host path. Skips loudly without a Vulkan device + model.
int test_gpu_queue_tier_sink() {
    auto env_or = [](const char* name, const char* fallback) -> std::string {
        const char* v = std::getenv(name);
        return (v != nullptr && *v != '\0') ? std::string(v) : std::string(fallback);
    };
    const std::string models_dir = env_or("UPIX_TEST_MODELS_DIR", "./models");
    const std::string model_name = env_or("UPIX_TEST_MODEL", "");

    auto setup = setup_engine(SetupDevice::GPU, models_dir, model_name);
    if (!setup.has_value()) {
        std::println("SKIP: GPU engine + model setup failed: {}", setup.error());
        return 0;
    }
    Engine& engine = *setup->engine;
    if (engine.current_device() != DeviceType::GPU_VULKAN) {
        std::println("SKIP: engine initialized on CPU, not Vulkan");
        return 0;
    }
    if (!engine.supports_gpu_tile_pipeline_u8_queue()) {
        std::println("SKIP: device/model does not support the banded u8 queue tier");
        return 0;
    }

    constexpr int kWidth = 96;
    constexpr int kHeight = 176;
    constexpr int kChannels = 3;
    constexpr int kTileSize = 64;
    constexpr int kOverlap = 8;
    const int scale = engine.get_scale_factor();
    const int out_w = kWidth * scale;
    const int out_h = kHeight * scale;

    std::vector<uint8_t> input(static_cast<size_t>(kWidth) * kHeight * kChannels);
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            uint8_t* px = input.data() +
                          (static_cast<size_t>(y) * kWidth + static_cast<size_t>(x)) * kChannels;
            const bool stripe = (y / 8) % 2 == 0;
            px[0] = static_cast<uint8_t>(x * 255 / (kWidth - 1));
            px[1] = static_cast<uint8_t>(y * 255 / (kHeight - 1));
            px[2] = stripe ? 32 : 224;
        }
    }

    const TileConfig config{kTileSize, kOverlap, 1};
    const std::atomic<bool> cancel{false};

    std::vector<uint8_t> full_frame(
        static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * kChannels, 0xEE);
    {
        TileProcessor processor;
        auto result = processor.process_image_u8(input.data(), full_frame.data(),
                                                 kWidth, kHeight, kChannels, engine,
                                                 config, {}, cancel, true);
        CHECK(result.has_value());
        if (!result.has_value()) {
            std::println(stderr, "  gpu full-frame error: {}",
                         result.error().message);
        }
    }

    SinkCapture captured;
    captured.reset(out_w, kChannels);
    {
        TileProcessor processor;
        auto result = processor.process_image_u8(
            input.data(), /*output_data=*/nullptr, kWidth, kHeight, kChannels,
            engine, config, {}, cancel, true,
            [&captured](int y0, int rows, const uint8_t* data) {
                captured.sink(y0, rows, data);
            });
        CHECK(result.has_value());
        if (!result.has_value()) {
            std::println(stderr, "  gpu sink error: {}",
                         result.error().message);
        }
    }

    captured.check_coverage(out_h, "gpu");
    if (captured.bytes != full_frame) {
        size_t first = 0;
        while (first < captured.bytes.size() &&
               captured.bytes[first] == full_frame[first]) {
            ++first;
        }
        std::println(stderr,
                     "FAIL: gpu sink bytes differ from full-frame run "
                     "(first differing byte {} of {})",
                     first, full_frame.size());
        std::abort();
    }
    std::println("gpu queue tier sink: {} bands cover {} rows, bytes identical",
                 static_cast<int>(captured.ranges.size()), out_h);
    return 0;
}

void test_png_worker_pool_lazy_spawn_and_idle_eviction(const std::filesystem::path& dir) {
    // Pool must start with 0 background threads before first PNG encode.
    const auto initial = detail::png_worker_pool_stats();
    CHECK(initial.live_workers == 0);
    CHECK(initial.running_threads == 0);

    const auto saved_timeout = detail::png_worker_pool_idle_timeout();
    detail::set_png_worker_pool_idle_timeout(std::chrono::milliseconds{30});

    constexpr int w = 512;
    constexpr int h = 512;
    constexpr int c = 3;
    std::vector<uint8_t> pixels(static_cast<size_t>(w) * static_cast<size_t>(h) * c);
    for (size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }

    auto wait_for_idle_exit = []() -> bool {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (std::chrono::steady_clock::now() < deadline) {
            const auto st = detail::png_worker_pool_stats();
            if (st.live_workers == 0 && st.running_threads == 0) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return false;
    };

    // Repeated idle/wake cycles must respawn cleanly, produce pixel-identical
    // PNGs, and retire back to 0 threads + 0 inline_slot scratch capacity.
    for (int cycle = 0; cycle < 3; ++cycle) {
        const auto out_path = dir / ("pool_idle_cycle_" + std::to_string(cycle) + ".png");
        auto writer = detail::StripedPngWriter::open(out_path, w, h, c, 1, "");
        CHECK(writer.has_value());
        (*writer)->write_rows(0, h, pixels.data());
        auto fin = (*writer)->finish();
        CHECK(fin.has_value());

        auto decoded = Image::load(out_path);
        CHECK(decoded.has_value());
        CHECK(decoded->width() == w && decoded->height() == h && decoded->channels() == c);
        CHECK(std::memcmp(decoded->data(), pixels.data(), pixels.size()) == 0);

        CHECK(wait_for_idle_exit());

        detail::png_worker_pool_touch_inline_slot_for_test(64 * 1024);
        CHECK(detail::png_worker_pool_stats().inline_slot_initialized);
        CHECK(detail::png_worker_pool_stats().inline_slot_scratch_capacity >= 64 * 1024);

        trim_process_memory();
        const auto after_trim = detail::png_worker_pool_stats();
        CHECK(after_trim.live_workers == 0);
        CHECK(after_trim.running_threads == 0);
        CHECK(!after_trim.inline_slot_initialized);
        CHECK(after_trim.inline_slot_scratch_capacity == 0);
    }

    detail::set_png_worker_pool_idle_timeout(saved_timeout);
}

} // namespace

int main() {
    // ── 1. Host banded path: ordered coverage + full-frame byte parity ──────
    // Multi-band: bands cut through tile interiors, several flush cycles.
    run_host_sink_case(CaseConfig{.width = 10, .height = 7, .channels = 3,
                                  .tile_size = 4, .overlap = 1, .batch_size = 1});
    // Single band: whole output in one callback.
    run_host_sink_case(CaseConfig{.width = 3, .height = 2, .channels = 3,
                                  .tile_size = 8, .overlap = 1, .batch_size = 1});
    // Batched tiles + non-divisible edges.
    run_host_sink_case(CaseConfig{.width = 16, .height = 40, .channels = 3,
                                  .tile_size = 8, .overlap = 2, .batch_size = 2});
    // band_count > ring_slots: the band ring wraps more than once.
    run_host_sink_case(CaseConfig{.width = 9, .height = 33, .channels = 3,
                                  .tile_size = 6, .overlap = 3, .batch_size = 1});

    // ── 2. Alpha-bypass and sink interaction ────────────────────────────────
    // RGBA into an RGB model: the alpha channel is bicubic-scaled on the host,
    // and that scaling is driven band by band in flush order, so the sink
    // receives 4-channel rows with the alpha already merged and the bytes
    // match the whole-frame run exactly. Single band...
    run_host_sink_case(CaseConfig{.width = 8, .height = 6, .channels = 4,
                                  .tile_size = 4, .overlap = 1, .batch_size = 1,
                                  .model_channels = 3},
                       /*alpha_bicubic=*/true);
    // ...and multiple bands that cut through tile interiors, with batching and
    // a scale-3 vertical window (bicubic rows come from neighbouring bands).
    run_host_sink_case(CaseConfig{.width = 13, .height = 21, .channels = 4,
                                  .tile_size = 6, .overlap = 1, .batch_size = 2,
                                  .scale = 3, .model_channels = 3},
                       /*alpha_bicubic=*/true);
    run_host_sink_case(CaseConfig{.width = 9, .height = 33, .channels = 4,
                                  .tile_size = 6, .overlap = 3, .batch_size = 1,
                                  .model_channels = 3},
                       /*alpha_bicubic=*/true);
    // No alpha bypass (4-channel-capable path): sink works, matches full-frame.
    run_host_sink_case(CaseConfig{.width = 8, .height = 6, .channels = 4,
                                  .tile_size = 4, .overlap = 1, .batch_size = 1,
                                  .model_channels = 4},
                       /*alpha_bicubic=*/false);

    // ── 3. Encoder parity (PNG bit-identical, JPEG >= 40 dB) ───────────────
    const auto dir = test_dir();
    test_png_worker_pool_lazy_spawn_and_idle_eviction(dir);
    test_png_band_parity(dir);
    test_striped_png_memory_sink_parity(dir);
    test_save_png_to_memory_parallel_threshold(dir);
    test_jpeg_band_parity(dir);
    test_jpeg_rgba_band_parity(dir);
    test_bmp_band_parity(dir);
#ifdef UPIX_WITH_TIFF
    test_tiff_band_parity(dir);
#endif
    test_encoder_rejects_bad_feeds(dir);

    // ── 4. GPU queue tier sink (skips without a device) ─────────────────────
    test_gpu_queue_tier_sink();

    std::filesystem::remove_all(dir);
    std::println("test_streaming_encode: all OK");
    return 0;
}
