// End-to-end tests for 16-bit PNG/TIFF color depth preservation:
//   1. Lossless 16-bit PNG & TIFF round-trip (1/2/3/4ch) + metadata (ICC/EXIF/XMP)
//   2. Streaming 16-bit PNG writer parity
//   3. 16-bit gradient upscale through TileProcessor::process_image_u16_multipass (>256 levels)
//   4. 16-bit RGBA float32 bicubic alpha bypass (>256 alpha levels)
//   5. 16-bit post-upscale resize_image with premultiplied alpha
//   6. Rounded down-conversion for 8-bit-only formats (BMP/JPEG/WebP) and --bit-depth 8/16 overrides
//   7. Memory safety limit enforcement for 16-bit decoded buffers

#include "core/bicubic_rows.hpp"
#include "core/engine.hpp"
#include "core/tile_processor.hpp"
#include "native_decode.hpp"
#include "utils/encoder_options.hpp"
#include "utils/image.hpp"
#include "utils/sr_marker.hpp"
#include "utils/streaming_encoder.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <vector>
#include <expected>

namespace fs = std::filesystem;
using namespace upix;

namespace {

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL [test_bit_depth_16:" << line << "]: " << expr << '\n';
        ++g_failures;
    }
}

#define CHECK(expr) check_impl((expr), #expr, __LINE__)

// Deterministic 2x bilinear mock engine for float32 inference tests.
class Bilinear2xMockEngine final : public Engine {
public:
    explicit Bilinear2xMockEngine(int model_ch = 3, int scale = 2)
        : model_ch_(model_ch), scale_(scale) {}

    auto initialize(DeviceType, int) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float* input_data, float* output_data, int width, int height, int channels,
                 const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        seen_channels.insert(channels);
        const int out_w = width * scale_;
        const int out_h = height * scale_;
        for (int dy = 0; dy < out_h; ++dy) {
            const float sy = (static_cast<float>(dy) + 0.5f) / static_cast<float>(scale_) - 0.5f;
            const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, height - 1);
            const int y1 = std::clamp(y0 + 1, 0, height - 1);
            const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);
            for (int dx = 0; dx < out_w; ++dx) {
                const float sx = (static_cast<float>(dx) + 0.5f) / static_cast<float>(scale_) - 0.5f;
                const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, width - 1);
                const int x1 = std::clamp(x0 + 1, 0, width - 1);
                const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);
                const auto w = static_cast<size_t>(width);
                const auto ow = static_cast<size_t>(out_w);
                const auto ch = static_cast<size_t>(channels);
                for (int c = 0; c < channels; ++c) {
                    const auto cc = static_cast<size_t>(c);
                    const float p00 = input_data[(static_cast<size_t>(y0) * w + static_cast<size_t>(x0)) * ch + cc];
                    const float p10 = input_data[(static_cast<size_t>(y0) * w + static_cast<size_t>(x1)) * ch + cc];
                    const float p01 = input_data[(static_cast<size_t>(y1) * w + static_cast<size_t>(x0)) * ch + cc];
                    const float p11 = input_data[(static_cast<size_t>(y1) * w + static_cast<size_t>(x1)) * ch + cc];
                    const float top = p00 + (p10 - p00) * fx;
                    const float bot = p01 + (p11 - p01) * fx;
                    output_data[(static_cast<size_t>(dy) * ow + static_cast<size_t>(dx)) * ch + cc] =
                        top + (bot - top) * fy;
                }
            }
        }
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::CPU; }
    auto is_initialized() const -> bool override { return true; }
    auto model_name() const -> std::string override { return "mock-bilinear"; }
    auto get_scale_factor() const -> int override { return scale_; }
    auto set_scale_factor(int s) -> void override { scale_ = s; }
    auto model_input_channels() const -> int override { return model_ch_; }
    auto get_recommended_tile_size() const -> int override { return 64; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return {4096, 2048}; }

    std::set<int> seen_channels;

private:
    int model_ch_;
    int scale_;
};

auto build_test_exif_tiff() -> std::vector<uint8_t> {
    std::vector<uint8_t> blob = {
        'I', 'I', 42, 0,
        8, 0, 0, 0,
        2, 0,
        0x0F, 0x01, 2, 0, 5, 0, 0, 0, 38, 0, 0, 0,  // Make = "Upix\0"
        0x12, 0x01, 3, 0, 1, 0, 0, 0, 1, 0, 0, 0,   // Orientation = 1
        0, 0, 0, 0,
        'U', 'p', 'i', 'x', 0
    };
    return blob;
}

auto make_u16_pattern(int w, int h, int ch) -> Image {
    Image img(w, h, ch, 16);
    uint16_t* dst = img.data16();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            for (int c = 0; c < ch; ++c) {
                const uint32_t v =
                    (static_cast<uint32_t>(x) * 1021u +
                     static_cast<uint32_t>(y) * 2053u +
                     static_cast<uint32_t>(c) * 16381u + 137u) & 0xFFFFu;
                dst[(static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * static_cast<size_t>(ch) + static_cast<size_t>(c)] = static_cast<uint16_t>(v);
            }
        }
    }
    return img;
}

void test_png_and_tiff_16bit_roundtrip(const fs::path& tmp) {
    ImageMetadata meta;
    meta.icc = {0x00, 0x00, 0x00, 0x20, 'a', 'c', 's', 'p', 1, 2, 3, 4, 5, 6, 7, 8};
    meta.exif = build_test_exif_tiff();
    const std::string xmp = sr_marker::build_xmp("TestModel-x2", 2, 1735000000);

    for (int ch : {1, 2, 3, 4}) {
        const Image src = make_u16_pattern(23, 17, ch);
        CHECK(src.valid() && src.bit_depth() == 16 && src.is_16bit());
        CHECK(src.size() == static_cast<size_t>(23 * 17 * ch * 2));

        // 16-bit PNG memory round-trip + IHDR bit depth check + metadata check
        auto png_bytes = src.save_to_memory("png", 90, xmp, {}, meta);
        CHECK(png_bytes.has_value());
        CHECK(png_bytes->size() > 26);
        CHECK((*png_bytes)[24] == 16);  // IHDR bit depth byte
        auto png_dec = Image::load_from_memory("png", *png_bytes);
        CHECK(png_dec.has_value());
        CHECK(png_dec->width() == 23 && png_dec->height() == 17 && png_dec->channels() == ch);
        CHECK(png_dec->bit_depth() == 16 && png_dec->is_16bit());
        CHECK(std::memcmp(src.data16(), png_dec->data16(), src.size()) == 0);
        CHECK(png_dec->metadata().icc == meta.icc);
        CHECK(!png_dec->metadata().exif.empty());
        auto png_marker = sr_marker::probe(png_bytes->data(), png_bytes->size());
        CHECK(png_marker.has_value() && png_marker->model == "TestModel-x2");

        // 16-bit PNG streaming writer round-trip
        const fs::path stream_png = tmp / ("stream16_ch" + std::to_string(ch) + ".png");
        auto enc = StreamingImageEncoder::open(
            stream_png, "png", 23, 17, ch, 90, xmp, {}, meta, 16);
        CHECK(enc != nullptr);
        const size_t row_samples = static_cast<size_t>(23) * static_cast<size_t>(ch);
        enc->write_rows_u16(0, 7, src.data16());
        enc->write_rows_u16(7, 10, src.data16() + 7u * row_samples);
        auto fin = enc->finish();
        CHECK(fin.has_value());
        auto stream_dec = Image::load(stream_png);
        CHECK(stream_dec.has_value());
        CHECK(stream_dec->bit_depth() == 16 && stream_dec->channels() == ch);
        CHECK(std::memcmp(src.data16(), stream_dec->data16(), src.size()) == 0);

        // 16-bit TIFF memory round-trip + metadata check
        auto tiff_bytes = src.save_to_memory("tiff", 90, xmp, {}, meta);
        CHECK(tiff_bytes.has_value());
        auto tiff_dec = Image::load_from_memory("tiff", *tiff_bytes);
        CHECK(tiff_dec.has_value());
        CHECK(tiff_dec->width() == 23 && tiff_dec->height() == 17 && tiff_dec->channels() == ch);
        CHECK(tiff_dec->bit_depth() == 16 && tiff_dec->is_16bit());
        CHECK(std::memcmp(src.data16(), tiff_dec->data16(), src.size()) == 0);
        CHECK(tiff_dec->metadata().icc == meta.icc);
        CHECK(!tiff_dec->metadata().exif.empty());
        auto tiff_marker = sr_marker::probe(tiff_bytes->data(), tiff_bytes->size());
        CHECK(tiff_marker.has_value() && tiff_marker->model == "TestModel-x2");
    }

    // Explicit --bit-depth 8 override on 16-bit image for PNG & TIFF
    {
        const Image src16 = make_u16_pattern(16, 12, 3);
        EncoderOptions force8;
        force8.bit_depth = BitDepth::Bit8;
        for (const char* fmt : {"png", "tiff"}) {
            auto bytes = src16.save_to_memory(fmt, 90, "", force8);
            CHECK(bytes.has_value());
            auto dec = Image::load_from_memory(fmt, *bytes);
            CHECK(dec.has_value());
            CHECK(dec->bit_depth() == 8 && !dec->is_16bit());
            for (size_t i = 0; i < src16.sample_count(); ++i) {
                CHECK(dec->data()[i] == Image::downconvert_u16_to_u8(src16.data16()[i]));
            }
        }
    }

    // Explicit --bit-depth 16 override on 8-bit image for PNG & TIFF
    {
        Image src8(16, 12, 3, 8);
        for (size_t i = 0; i < src8.sample_count(); ++i) {
            src8.data()[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
        }
        EncoderOptions force16;
        force16.bit_depth = BitDepth::Bit16;
        for (const char* fmt : {"png", "tiff"}) {
            auto bytes = src8.save_to_memory(fmt, 90, "", force16);
            CHECK(bytes.has_value());
            auto dec = Image::load_from_memory(fmt, *bytes);
            CHECK(dec.has_value());
            CHECK(dec->bit_depth() == 16 && dec->is_16bit());
            for (size_t i = 0; i < src8.sample_count(); ++i) {
                CHECK(dec->data16()[i] == Image::upconvert_u8_to_u16(src8.data()[i]));
            }
        }
    }
}

void test_u16_gradient_upscale_and_alpha_bypass() {
    // 16-bit smooth RGB gradient: 64x16 with 1024 distinct 16-bit values
    {
        Image input(64, 16, 3, 16);
        uint16_t* p = input.data16();
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 64; ++x) {
                const uint16_t v = static_cast<uint16_t>(
                    (static_cast<uint32_t>(y * 64 + x) * 65535u) / 1023u);
                const size_t idx = (static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 3;
                p[idx + 0] = v;
                p[idx + 1] = static_cast<uint16_t>(65535u - v);
                p[idx + 2] = static_cast<uint16_t>(v / 2u);
            }
        }

        Bilinear2xMockEngine engine(/*model_ch=*/3, /*scale=*/2);
        TileConfig cfg;
        cfg.tile_size = 32;
        cfg.overlap = 4;
        cfg.batch_size = 1;

        Image output;
        TileProcessor proc;
        auto res = proc.process_image_u16_multipass(input, output, engine, cfg, /*double_upscale=*/false);
        CHECK(res.has_value());
        CHECK(output.valid() && output.bit_depth() == 16);
        CHECK(output.width() == 128 && output.height() == 32 && output.channels() == 3);

        std::set<uint16_t> distinct_r;
        for (size_t i = 0; i < static_cast<size_t>(output.width()) * static_cast<size_t>(output.height()); ++i) {
            distinct_r.insert(output.data16()[i * 3]);
        }
        CHECK(distinct_r.size() > 256);

        // Double upscale (2x -> 4x) also preserves 16-bit depth
        Image output_4x;
        auto res2 = proc.process_image_u16_multipass(input, output_4x, engine, cfg, /*double_upscale=*/true);
        CHECK(res2.has_value());
        CHECK(output_4x.valid() && output_4x.bit_depth() == 16);
        CHECK(output_4x.width() == 256 && output_4x.height() == 64 && output_4x.channels() == 3);
    }

    // 16-bit RGBA with smooth 16-bit alpha gradient routed through 3-channel model
    // (alpha bypass must run in float32 and preserve >256 distinct alpha levels)
    {
        Image input(64, 16, 4, 16);
        uint16_t* p = input.data16();
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 64; ++x) {
                const uint16_t alpha = static_cast<uint16_t>(
                    (static_cast<uint32_t>(y * 64 + x) * 65535u) / 1023u);
                const size_t idx = (static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 4;
                p[idx + 0] = 30000;
                p[idx + 1] = 40000;
                p[idx + 2] = 50000;
                p[idx + 3] = alpha;
            }
        }

        Bilinear2xMockEngine engine(/*model_ch=*/3, /*scale=*/2);
        TileConfig cfg;
        cfg.tile_size = 32;
        cfg.overlap = 4;

        Image output;
        TileProcessor proc;
        auto res = proc.process_image_u16_multipass(input, output, engine, cfg, false);
        CHECK(res.has_value());
        CHECK(output.valid() && output.bit_depth() == 16 && output.channels() == 4);

        std::set<uint16_t> distinct_alpha;
        for (size_t i = 0; i < static_cast<size_t>(output.width()) * static_cast<size_t>(output.height()); ++i) {
            distinct_alpha.insert(output.data16()[i * 4 + 3]);
        }
        CHECK(distinct_alpha.size() > 256);

        // Two-pass 16-bit RGBA with 3-channel model: Pass 1 runs RGB-only (3 channels)
        // and Pass 2 merges a single direct 1x -> S^2x float32 bicubic alpha pass.
        Bilinear2xMockEngine engine_2pass(/*model_ch=*/3, /*scale=*/2);
        Image output_4x;
        auto res_4x = proc.process_image_u16_multipass(input, output_4x, engine_2pass, cfg, /*double_upscale=*/true);
        CHECK(res_4x.has_value());
        CHECK(output_4x.valid() && output_4x.bit_depth() == 16);
        CHECK(output_4x.width() == 256 && output_4x.height() == 64 && output_4x.channels() == 4);
        CHECK(engine_2pass.seen_channels.size() == 1 && engine_2pass.seen_channels.count(3) == 1);

        std::vector<float> alpha_1x(64u * 16u);
        constexpr float kInv65535 = 1.0f / 65535.0f;
        for (size_t i = 0; i < alpha_1x.size(); ++i) {
            alpha_1x[i] = static_cast<float>(input.data16()[i * 4 + 3]) * kInv65535;
        }
        std::vector<float> expected_alpha_4x(256u * 64u, 0.0f);
        TileProcessor::bicubic_scale_f32(alpha_1x.data(), 64u, 16u, expected_alpha_4x.data(), 256u, 64u);

        std::set<uint16_t> distinct_alpha_4x;
        for (size_t i = 0; i < expected_alpha_4x.size(); ++i) {
            const uint16_t expected_u16 = static_cast<uint16_t>(
                std::lround(std::clamp(expected_alpha_4x[i], 0.0f, 1.0f) * 65535.0f));
            CHECK(output_4x.data16()[i * 4 + 3] == expected_u16);
            distinct_alpha_4x.insert(output_4x.data16()[i * 4 + 3]);
        }
        CHECK(distinct_alpha_4x.size() > 256);

        // Two-pass 16-bit RGBA with 4-channel model keeps 4 channels on both passes.
        Bilinear2xMockEngine engine_4ch(/*model_ch=*/4, /*scale=*/2);
        Image output_4ch;
        auto res_4ch = proc.process_image_u16_multipass(input, output_4ch, engine_4ch, cfg, /*double_upscale=*/true);
        CHECK(res_4ch.has_value());
        CHECK(output_4ch.valid() && output_4ch.width() == 256 && output_4ch.height() == 64 && output_4ch.channels() == 4);
        CHECK(engine_4ch.seen_channels.size() == 1 && engine_4ch.seen_channels.count(4) == 1);
    }
}

void test_u16_resize_and_premultiplied_alpha() {
    // Smooth 16-bit RGB gradient resize preserves >256 levels
    {
        Image src(64, 16, 3, 16);
        uint16_t* p = src.data16();
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 64; ++x) {
                const uint16_t v = static_cast<uint16_t>(
                    (static_cast<uint32_t>(y * 64 + x) * 65535u) / 1023u);
                const size_t idx = (static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 3;
                p[idx + 0] = v;
                p[idx + 1] = v;
                p[idx + 2] = v;
            }
        }
        auto resized = resize_image(src, 96, 24, ResizeFilter::Lanczos3);
        CHECK(resized.has_value());
        CHECK(resized->bit_depth() == 16 && resized->width() == 96 && resized->height() == 24);
        std::set<uint16_t> distinct_vals;
        for (size_t i = 0; i < static_cast<size_t>(96 * 24); ++i) {
            distinct_vals.insert(resized->data16()[i * 3]);
        }
        CHECK(distinct_vals.size() > 256);
    }

    // Premultiplied alpha: transparent red next to opaque green must not bleed red
    {
        Image rgba(16, 8, 4, 16);
        uint16_t* p = rgba.data16();
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 16; ++x) {
                const size_t idx = (static_cast<size_t>(y) * 16 + static_cast<size_t>(x)) * 4;
                if (x < 8) {
                    p[idx + 0] = 65535;
                    p[idx + 1] = 0;
                    p[idx + 2] = 0;
                    p[idx + 3] = 0;      // fully transparent red
                } else {
                    p[idx + 0] = 0;
                    p[idx + 1] = 65535;
                    p[idx + 2] = 0;
                    p[idx + 3] = 65535;  // fully opaque green
                }
            }
        }
        auto resized = resize_image(rgba, 8, 4, ResizeFilter::Bicubic);
        CHECK(resized.has_value() && resized->bit_depth() == 16);
        for (size_t i = 0; i < static_cast<size_t>(8 * 4); ++i) {
            const uint16_t* px = resized->data16() + i * 4;
            if (px[3] > 0) {
                CHECK(px[0] == 0);  // no red bleed from transparent region
            }
        }
    }
}

void test_u8_only_format_fallbacks_and_rounding() {
    // Verify canonical rounded scaling (v * 255 + 32767) / 65535
    CHECK(Image::downconvert_u16_to_u8(0) == 0);
    CHECK(Image::downconvert_u16_to_u8(128) == 0);
    CHECK(Image::downconvert_u16_to_u8(129) == 1);
    CHECK(Image::downconvert_u16_to_u8(32767) == 127);
    CHECK(Image::downconvert_u16_to_u8(32768) == 128);
    CHECK(Image::downconvert_u16_to_u8(65535) == 255);

    const Image src16 = make_u16_pattern(16, 12, 3);
    EncoderOptions req16;
    req16.bit_depth = BitDepth::Bit16;

    // BMP: lossless 8-bit, verify exact rounded down-conversion
    auto bmp_bytes = src16.save_to_memory("bmp", 90, "", req16);
    CHECK(bmp_bytes.has_value());
    auto bmp_dec = Image::load_from_memory("bmp", *bmp_bytes);
    CHECK(bmp_dec.has_value() && bmp_dec->bit_depth() == 8);
    for (size_t i = 0; i < src16.sample_count(); ++i) {
        CHECK(bmp_dec->data()[i] == Image::downconvert_u16_to_u8(src16.data16()[i]));
    }

    // JPEG & WebP: succeed cleanly and decode as 8-bit
    for (const char* fmt : {"jpg", "webp"}) {
        auto enc = src16.save_to_memory(fmt, 90, "", req16);
        CHECK(enc.has_value());
        auto dec = Image::load_from_memory(fmt, *enc);
        CHECK(dec.has_value() && dec->bit_depth() == 8);
        CHECK(dec->width() == 16 && dec->height() == 12);
    }
}

void test_16bit_memory_safety_cap() {
    // Craft a minimal valid PNG header with 16384x16384 16-bit RGB:
    //   8-bit size  = 16384 * 16384 * 3     = 805,306,368 bytes (< 1 GiB)
    //   16-bit size = 16384 * 16384 * 3 * 2 = 1,610,612,736 bytes (> 1 GiB)
    // load_png must reject it using the 16-bit byte size before allocating.
    Image tiny(1, 1, 3, 16);
    tiny.data16()[0] = 1000;
    tiny.data16()[1] = 2000;
    tiny.data16()[2] = 3000;
    auto png = tiny.save_to_memory("png", 90);
    CHECK(png.has_value() && png->size() > 33);

    // Patch width & height in IHDR (bytes 16..23) to 16384x16384 and recompute IHDR CRC
    // using a simple IEEE 802.3 CRC32.
    auto put_be32 = [](uint8_t* p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v >> 24);
        p[1] = static_cast<uint8_t>(v >> 16);
        p[2] = static_cast<uint8_t>(v >> 8);
        p[3] = static_cast<uint8_t>(v);
    };
    put_be32(png->data() + 16, 16384u);
    put_be32(png->data() + 20, 16384u);
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 12; i < 29; ++i) {
        crc ^= (*png)[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u)));
        }
    }
    crc ^= 0xFFFFFFFFu;
    put_be32(png->data() + 29, crc);

    auto res = Image::load_from_memory("png", *png);
    CHECK(!res.has_value());
    if (!res.has_value()) {
        CHECK(res.error().code == 12);
    }
}

void test_streaming_u16_error_cases(const fs::path& tmp) {
    const Image src = make_u16_pattern(16, 12, 3);
    const size_t row_samples = static_cast<size_t>(16) * static_cast<size_t>(3);

    // Null band on 16-bit streaming PNG writer
    {
        const fs::path path = tmp / "u16_err_null.png";
        auto enc = StreamingImageEncoder::open(path, "png", 16, 12, 3, 90, {}, {}, {}, 16);
        CHECK(enc != nullptr);
        enc->write_rows_u16(0, 4, nullptr);
        auto fin = enc->finish();
        CHECK(!fin.has_value());
        if (!fin.has_value()) {
            CHECK(fin.error().code == 3);
            CHECK(fin.error().message == "streaming encoder fed a null band");
        }
        enc.reset();
        CHECK(!fs::exists(path));
    }

    // Out-of-order rows on 16-bit streaming PNG writer
    {
        const fs::path path = tmp / "u16_err_order.png";
        auto enc = StreamingImageEncoder::open(path, "png", 16, 12, 3, 90, {}, {}, {}, 16);
        CHECK(enc != nullptr);
        enc->write_rows_u16(5, 3, src.data16() + 5u * row_samples);
        auto fin = enc->finish();
        CHECK(!fin.has_value());
        if (!fin.has_value()) {
            CHECK(fin.error().code == 3);
            CHECK(fin.error().message == "streaming encoder fed out of order: expected y0=0, got 5");
        }
        enc.reset();
        CHECK(!fs::exists(path));
    }

    // Height overflow on 16-bit streaming PNG writer
    {
        const fs::path path = tmp / "u16_err_overflow.png";
        auto enc = StreamingImageEncoder::open(path, "png", 16, 12, 3, 90, {}, {}, {}, 16);
        CHECK(enc != nullptr);
        enc->write_rows_u16(0, 8, src.data16());
        enc->write_rows_u16(8, 5, src.data16() + 8u * row_samples);
        auto fin = enc->finish();
        CHECK(!fin.has_value());
        if (!fin.has_value()) {
            CHECK(fin.error().code == 3);
            CHECK(fin.error().message == "streaming encoder fed rows beyond the image height");
        }
        enc.reset();
        CHECK(!fs::exists(path));
    }

    // 16-bit write to an 8-bit streaming PNG writer
    {
        const fs::path path = tmp / "u16_err_8bit_writer.png";
        auto enc = StreamingImageEncoder::open(path, "png", 16, 12, 3, 90, {}, {}, {}, 8);
        CHECK(enc != nullptr);
        enc->write_rows_u16(0, 4, src.data16());
        auto fin = enc->finish();
        CHECK(!fin.has_value());
        if (!fin.has_value()) {
            CHECK(fin.error().code == 3);
            CHECK(fin.error().message == "streaming encoder fed 16-bit rows to an 8-bit writer");
        }
        enc.reset();
        CHECK(!fs::exists(path));
    }

    // Bit-depth mismatch must take precedence over row-band validation
    {
        const fs::path path = tmp / "u16_err_8bit_writer_precedence.png";
        auto enc = StreamingImageEncoder::open(path, "png", 16, 12, 3, 90, {}, {}, {}, 8);
        CHECK(enc != nullptr);
        enc->write_rows_u16(5, 4, nullptr);
        auto fin = enc->finish();
        CHECK(!fin.has_value());
        if (!fin.has_value()) {
            CHECK(fin.error().code == 3);
            CHECK(fin.error().message == "streaming encoder fed 16-bit rows to an 8-bit writer");
        }
        enc.reset();
        CHECK(!fs::exists(path));
    }
}

void test_ensure_and_as_8bit_helpers() {
    // 8-bit image: zero-copy no-op for both ensure_8bit() and as_8bit().
    {
        Image img8(8, 6, 3, 8);
        for (size_t i = 0; i < img8.sample_count(); ++i) {
            img8.data()[i] = static_cast<uint8_t>((i * 19u + 7u) & 0xFFu);
        }
        const uint8_t* orig_ptr = img8.data();

        Image scratch;
        const Image& view = img8.as_8bit(scratch);
        CHECK(&view == &img8);
        CHECK(view.data() == orig_ptr);
        CHECK(!scratch.valid());

        Image& ref = img8.ensure_8bit();
        CHECK(&ref == &img8);
        CHECK(img8.data() == orig_ptr);
        CHECK(!img8.is_16bit() && img8.bit_depth() == 8);
    }

    // 16-bit image: converts with downconvert_u16_to_u8 and preserves metadata.
    {
        Image img16 = make_u16_pattern(11, 7, 4);
        ImageMetadata meta;
        meta.icc = {1, 2, 3, 4, 5};
        meta.exif = build_test_exif_tiff();
        img16.set_metadata(meta);

        Image scratch;
        const Image& view = img16.as_8bit(scratch);
        CHECK(&view == &scratch);
        CHECK(view.valid() && !view.is_16bit() && view.bit_depth() == 8);
        CHECK(view.data() != nullptr);
        CHECK(view.size() == img16.sample_count());
        CHECK(view.metadata().icc == meta.icc);
        CHECK(view.metadata().exif == meta.exif);
        for (size_t i = 0; i < img16.sample_count(); ++i) {
            CHECK(view.data()[i] == Image::downconvert_u16_to_u8(img16.data16()[i]));
        }

        img16.ensure_8bit();
        CHECK(img16.valid() && !img16.is_16bit() && img16.bit_depth() == 8);
        CHECK(img16.data() != nullptr);
        CHECK(img16.size() == view.size());
        CHECK(std::memcmp(img16.data(), view.data(), view.size()) == 0);
        CHECK(img16.metadata().icc == meta.icc);
    }

    // Invalid 16-bit image: safe no-crash normalization.
    {
        Image empty16(0, 0, 3, 16);
        CHECK(!empty16.valid());
        empty16.ensure_8bit();
        CHECK(!empty16.valid() && !empty16.is_16bit());
    }
}

void test_android_native_decode_16bit() {
    ImageMetadata meta;
    meta.icc = {0x00, 0x00, 0x00, 0x20, 'a', 'c', 's', 'p', 9, 8, 7, 6};

    for (const char* fmt : {"png", "tiff"}) {
        for (int ch : {1, 2, 3, 4}) {
            const Image src = make_u16_pattern(13, 9, ch);
            auto encoded = src.save_to_memory(fmt, 90, {}, {}, meta);
            CHECK(encoded.has_value());

            bool consumed = false;
            int failed_orientation = 0;
            auto decoded = upix::jni::decode_to_rgb8(
                fmt, *encoded, /*exif_orientation=*/1, [&] { consumed = true; }, &failed_orientation);
            CHECK(consumed);
            CHECK(failed_orientation == 0);
            CHECK(decoded.has_value());
            if (!decoded.has_value()) continue;

            CHECK(decoded->valid());
            CHECK(!decoded->is_16bit() && decoded->bit_depth() == 8);
            CHECK(decoded->data() != nullptr);
            CHECK(decoded->width() == 13 && decoded->height() == 9);
            CHECK(decoded->channels() == 3);
            CHECK(decoded->size() == static_cast<size_t>(13 * 9 * 3));
            CHECK(decoded->metadata().icc == meta.icc);

            for (size_t i = 0; i < 13u * 9u; ++i) {
                const uint16_t* s = src.data16() + i * static_cast<size_t>(ch);
                const uint8_t* d = decoded->data() + i * 3u;
                const uint8_t exp_r = Image::downconvert_u16_to_u8(s[0]);
                const uint8_t exp_g = Image::downconvert_u16_to_u8(ch >= 3 ? s[1] : s[0]);
                const uint8_t exp_b = Image::downconvert_u16_to_u8(ch >= 3 ? s[2] : s[0]);
                CHECK(d[0] == exp_r && d[1] == exp_g && d[2] == exp_b);
            }
        }
    }

    // 16-bit PNG with EXIF orientation 6 (90 deg CW) swaps width and height.
    {
        const Image src = make_u16_pattern(10, 6, 3);
        auto encoded = src.save_to_memory("png");
        CHECK(encoded.has_value());
        int failed_orientation = 0;
        auto rotated = upix::jni::decode_to_rgb8("png", *encoded, /*exif_orientation=*/6, &failed_orientation);
        CHECK(failed_orientation == 0);
        CHECK(rotated.has_value());
        if (rotated.has_value()) {
            CHECK(!rotated->is_16bit() && rotated->data() != nullptr);
            CHECK(rotated->width() == 6 && rotated->height() == 10 && rotated->channels() == 3);
        }
    }
}

// GPU-capable 2x mock engine for verifying TileProcessor routes 16-bit RGBA
// on 3-channel models through Engine::process_tiles_gpu with RowBandSinkF32
// instead of falling back to the CPU tile loop.
class GpuFloatTileMockEngine final : public Engine {
public:
    explicit GpuFloatTileMockEngine(int model_ch = 3, int scale = 2)
        : model_ch_(model_ch), scale_(scale) {}

    auto initialize(DeviceType, int) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float*, float*, int, int, int, const std::atomic<bool>&)
        -> std::expected<void, EngineError> override {
        cpu_process_calls++;
        return std::unexpected(EngineError{1, "unexpected CPU fallback"});
    }
    bool supports_gpu_tile_pipeline() const override { return true; }
    auto process_tiles_gpu(const float* input_data, float* output_data, int input_width, int input_height,
                           int channels, const std::vector<TileRegion>&, const TileConfig& config,
                           std::function<void(const ProcessingProgress&)>,
                           const std::atomic<bool>&,
                           RowBandSinkF32 row_band_sink = {},
                           int input_channels = 0) -> std::expected<void, EngineError> override {
        gpu_tile_calls++;
        last_channels = channels;
        last_input_channels = (input_channels > 0) ? input_channels : channels;
        last_input_ptr = input_data;
        last_output_was_null = (output_data == nullptr);
        last_had_sink = static_cast<bool>(row_band_sink);
        seen_tile_sizes.push_back(config.tile_size);

        const int effective_in_ch = last_input_channels;
        const int out_w = input_width * scale_;
        const int out_h = input_height * scale_;
        const int band_rows = std::max(1, std::min(out_h, 16));
        std::vector<float> band_buf(
            static_cast<size_t>(band_rows) * static_cast<size_t>(out_w) * static_cast<size_t>(channels));

        for (int y0 = 0; y0 < out_h; y0 += band_rows) {
            const int rows = std::min(band_rows, out_h - y0);
            for (int dy = 0; dy < rows; ++dy) {
                const int oy = y0 + dy;
                const int sy = std::clamp(oy / scale_, 0, input_height - 1);
                for (int ox = 0; ox < out_w; ++ox) {
                    const int sx = std::clamp(ox / scale_, 0, input_width - 1);
                    const size_t s_idx =
                        (static_cast<size_t>(sy) * static_cast<size_t>(input_width) + static_cast<size_t>(sx)) *
                        static_cast<size_t>(effective_in_ch);
                    const size_t d_idx =
                        (static_cast<size_t>(dy) * static_cast<size_t>(out_w) + static_cast<size_t>(ox)) *
                        static_cast<size_t>(channels);
                    for (int c = 0; c < channels; ++c) {
                        band_buf[d_idx + static_cast<size_t>(c)] = input_data[s_idx + static_cast<size_t>(c)];
                    }
                }
            }
            if (row_band_sink) {
                row_band_sink(y0, rows, band_buf.data());
            } else if (output_data != nullptr) {
                std::memcpy(
                    output_data + static_cast<size_t>(y0) * static_cast<size_t>(out_w) * static_cast<size_t>(channels),
                    band_buf.data(),
                    static_cast<size_t>(rows) * static_cast<size_t>(out_w) * static_cast<size_t>(channels) *
                        sizeof(float));
            }
            if (fail_oom_after_first_band) {
                return std::unexpected(EngineError{kErrOutOfMemory, "simulated mid-stream GPU OOM"});
            }
        }
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
    auto is_initialized() const -> bool override { return true; }
    auto model_name() const -> std::string override { return "mock-gpu-float"; }
    auto get_scale_factor() const -> int override { return scale_; }
    auto model_input_channels() const -> int override { return model_ch_; }
    auto get_recommended_tile_size() const -> int override { return 64; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return {4096, 2048}; }

    int gpu_tile_calls = 0;
    int cpu_process_calls = 0;
    int last_channels = 0;
    int last_input_channels = 0;
    const float* last_input_ptr = nullptr;
    bool last_output_was_null = false;
    bool last_had_sink = false;
    bool fail_oom_after_first_band = false;
    std::vector<int> seen_tile_sizes;

private:
    int model_ch_;
    int scale_;
};

void test_u16_streaming_and_gpu_rgba_tiling(const fs::path& tmp) {
    TileProcessor proc;
    TileConfig cfg;
    cfg.tile_size = 32;
    cfg.overlap = 4;
    cfg.batch_size = 1;
    const std::atomic<bool> no_cancel{false};

    // 1. Streamed RowBandSinkU16 vs buffered Image parity (single-pass + double-upscale, RGB + RGBA)
    for (int ch : {3, 4}) {
        const Image input = make_u16_pattern(40, 28, ch);
        for (bool dbl : {false, true}) {
            Bilinear2xMockEngine eng_buf(/*model_ch=*/3, /*scale=*/2);
            Image buffered;
            auto res_buf = proc.process_image_u16_multipass(input, buffered, eng_buf, cfg, dbl, {}, no_cancel);
            CHECK(res_buf.has_value());
            CHECK(buffered.valid() && buffered.is_16bit());

            Bilinear2xMockEngine eng_stream(/*model_ch=*/3, /*scale=*/2);
            Image untouched_output;
            const int out_w = buffered.width();
            const int out_h = buffered.height();
            std::vector<uint16_t> streamed_samples(
                static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * static_cast<size_t>(ch), 0);
            int expected_y = 0;
            int band_count = 0;
            RowBandSinkU16 sink = [&](int y0, int rows, const uint16_t* data) {
                CHECK(y0 == expected_y);
                CHECK(rows > 0 && y0 + rows <= out_h);
                CHECK(data != nullptr);
                const size_t row_elems = static_cast<size_t>(out_w) * static_cast<size_t>(ch);
                std::memcpy(streamed_samples.data() + static_cast<size_t>(y0) * row_elems, data,
                            static_cast<size_t>(rows) * row_elems * sizeof(uint16_t));
                expected_y += rows;
                ++band_count;
            };
            auto res_stream = proc.process_image_u16_multipass(
                input, untouched_output, eng_stream, cfg, dbl, {}, no_cancel, std::move(sink));
            CHECK(res_stream.has_value());
            CHECK(!untouched_output.valid());
            CHECK(expected_y == out_h);
            CHECK(band_count > 0);
            CHECK(std::memcmp(buffered.data16(), streamed_samples.data(), buffered.size()) == 0);
        }
    }

    // 2. End-to-end 16-bit RGBA PNG streaming via StreamingImageEncoder::write_rows_u16
    {
        const Image input = make_u16_pattern(36, 24, 4);
        Bilinear2xMockEngine eng_ref(/*model_ch=*/3, /*scale=*/2);
        Image buffered;
        CHECK(proc.process_image_u16_multipass(input, buffered, eng_ref, cfg, false, {}, no_cancel).has_value());

        const fs::path out_png = tmp / "u16_stream_rgba.png";
        auto enc = StreamingImageEncoder::open(
            out_png, "png", buffered.width(), buffered.height(), 4, 90, "", {}, {}, 16);
        CHECK(enc != nullptr);

        Bilinear2xMockEngine eng_stream(/*model_ch=*/3, /*scale=*/2);
        Image unused_out;
        RowBandSinkU16 sink = [e = enc.get()](int y0, int rows, const uint16_t* data) {
            e->write_rows_u16(y0, rows, data);
        };
        CHECK(proc.process_image_u16_multipass(input, unused_out, eng_stream, cfg, false, {}, no_cancel, std::move(sink))
                  .has_value());
        CHECK(!unused_out.valid());
        CHECK(enc->finish().has_value());

        auto decoded = Image::load(out_png);
        CHECK(decoded.has_value());
        CHECK(decoded->is_16bit() && decoded->channels() == 4);
        CHECK(decoded->width() == buffered.width() && decoded->height() == buffered.height());
        CHECK(std::memcmp(decoded->data16(), buffered.data16(), buffered.size()) == 0);
    }

    // 3. 16-bit RGBA on a 3-channel GPU-capable engine must route to process_tiles_gpu
    //    (not CPU process()) with channels == 3 and output_data == nullptr.
    {
        const Image input = make_u16_pattern(48, 32, 4);
        GpuFloatTileMockEngine gpu_eng(/*model_ch=*/3, /*scale=*/2);
        Image unused_out;
        const int out_w = 96;
        const int out_h = 64;
        std::vector<uint16_t> streamed(static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 4u, 0);
        int expected_y = 0;
        RowBandSinkU16 sink = [&](int y0, int rows, const uint16_t* data) {
            CHECK(y0 == expected_y);
            std::memcpy(streamed.data() + static_cast<size_t>(y0) * static_cast<size_t>(out_w) * 4u, data,
                        static_cast<size_t>(rows) * static_cast<size_t>(out_w) * 4u * sizeof(uint16_t));
            expected_y += rows;
        };
        auto res = proc.process_image_u16_multipass(
            input, unused_out, gpu_eng, cfg, /*double_upscale=*/false, {}, no_cancel, std::move(sink));
        CHECK(res.has_value());
        CHECK(!unused_out.valid());
        CHECK(gpu_eng.gpu_tile_calls == 1);
        CHECK(gpu_eng.cpu_process_calls == 0);
        CHECK(gpu_eng.last_channels == 3);
        CHECK(gpu_eng.last_output_was_null);
        CHECK(gpu_eng.last_had_sink);
        CHECK(expected_y == out_h);

        // Compare against buffered GPU run: must be bit-for-bit identical.
        GpuFloatTileMockEngine gpu_eng_buf(/*model_ch=*/3, /*scale=*/2);
        Image buffered;
        auto res_buf = proc.process_image_u16_multipass(
            input, buffered, gpu_eng_buf, cfg, /*double_upscale=*/false, {}, no_cancel);
        CHECK(res_buf.has_value());
        CHECK(gpu_eng_buf.gpu_tile_calls == 1);
        CHECK(gpu_eng_buf.cpu_process_calls == 0);
        CHECK(std::memcmp(buffered.data16(), streamed.data(), buffered.size()) == 0);

        // Two-pass GPU 16-bit RGBA: streamed vs buffered parity.
        GpuFloatTileMockEngine gpu_eng_dbl_stream(/*model_ch=*/3, /*scale=*/2);
        Image unused_dbl_out;
        const int dbl_w = 48 * 4;
        const int dbl_h = 32 * 4;
        std::vector<uint16_t> dbl_streamed(static_cast<size_t>(dbl_w) * static_cast<size_t>(dbl_h) * 4u, 0);
        int dbl_expected_y = 0;
        RowBandSinkU16 dbl_sink = [&](int y0, int rows, const uint16_t* data) {
            CHECK(y0 == dbl_expected_y);
            CHECK(rows > 0 && rows <= 64);
            std::memcpy(dbl_streamed.data() + static_cast<size_t>(y0) * static_cast<size_t>(dbl_w) * 4u, data,
                        static_cast<size_t>(rows) * static_cast<size_t>(dbl_w) * 4u * sizeof(uint16_t));
            dbl_expected_y += rows;
        };
        auto res_dbl_stream = proc.process_image_u16_multipass(
            input, unused_dbl_out, gpu_eng_dbl_stream, cfg, /*double_upscale=*/true, {}, no_cancel,
            std::move(dbl_sink));
        CHECK(res_dbl_stream.has_value());
        CHECK(!unused_dbl_out.valid());
        CHECK(gpu_eng_dbl_stream.gpu_tile_calls == 2);
        CHECK(gpu_eng_dbl_stream.cpu_process_calls == 0);
        CHECK(gpu_eng_dbl_stream.last_channels == 3);
        CHECK(dbl_expected_y == dbl_h);

        GpuFloatTileMockEngine gpu_eng_dbl_buf(/*model_ch=*/3, /*scale=*/2);
        Image dbl_buffered;
        auto res_dbl_buf = proc.process_image_u16_multipass(
            input, dbl_buffered, gpu_eng_dbl_buf, cfg, /*double_upscale=*/true, {}, no_cancel);
        CHECK(res_dbl_buf.has_value());
        CHECK(gpu_eng_dbl_buf.gpu_tile_calls == 2);
        CHECK(gpu_eng_dbl_buf.cpu_process_calls == 0);
        CHECK(std::memcmp(dbl_buffered.data16(), dbl_streamed.data(), dbl_buffered.size()) == 0);
    }

    // 3b. Direct 4-channel float input into TileProcessor::process_image on a
    //     3-channel GPU-capable engine must forward input_data directly with
    //     input_channels == 4 and channels == 3 without allocating rgb_input.
    {
        constexpr int kW = 32;
        constexpr int kH = 24;
        std::vector<float> rgba_in(static_cast<size_t>(kW) * static_cast<size_t>(kH) * 4u);
        for (size_t i = 0; i < rgba_in.size(); ++i) {
            rgba_in[i] = static_cast<float>((i * 37u) % 256u) / 255.0f;
        }
        std::vector<float> rgba_out(static_cast<size_t>(kW * 2) * static_cast<size_t>(kH * 2) * 4u, -1.0f);
        GpuFloatTileMockEngine gpu_eng(/*model_ch=*/3, /*scale=*/2);
        auto res = proc.process_image(rgba_in.data(), rgba_out.data(), kW, kH, 4, gpu_eng, cfg, {}, no_cancel);
        CHECK(res.has_value());
        CHECK(gpu_eng.gpu_tile_calls == 1);
        CHECK(gpu_eng.cpu_process_calls == 0);
        CHECK(gpu_eng.last_channels == 3);
        CHECK(gpu_eng.last_input_channels == 4);
        CHECK(gpu_eng.last_input_ptr == rgba_in.data());
    }

    // 3c. BicubicRows<float>::scale_rows_u16 must be bit-exact with scale_rows
    //     followed by quantize_f32_to_u16 across strided RGBA output.
    {
        constexpr uint32_t kSrcW = 19;
        constexpr uint32_t kSrcH = 13;
        constexpr uint32_t kDstW = 76;
        constexpr uint32_t kDstH = 52;
        std::vector<float> src_alpha(static_cast<size_t>(kSrcW) * kSrcH);
        for (uint32_t y = 0; y < kSrcH; ++y) {
            for (uint32_t x = 0; x < kSrcW; ++x) {
                // Sharp transitions (0.0 <-> 1.0) plus smooth gradient to exercise
                // Catmull-Rom overshoot/undershoot clamping and 16-bit rounding.
                const float v = ((x + y) % 5 == 0) ? 1.0f
                              : ((x + y) % 7 == 0) ? 0.0f
                                                   : static_cast<float>(y * kSrcW + x) /
                                                         static_cast<float>(kSrcW * kSrcH - 1);
                src_alpha[static_cast<size_t>(y) * kSrcW + x] = v;
            }
        }
        upix::detail::BicubicRows<float> scaler(src_alpha.data(), kSrcW, kSrcH, kDstW, kDstH, 1u, 0u);
        std::vector<float> dst_f32(static_cast<size_t>(kDstW) * kDstH * 4u, 0.25f);
        std::vector<uint16_t> dst_u16(static_cast<size_t>(kDstW) * kDstH * 4u, 12345u);
        scaler.scale_rows(dst_f32.data() + 3u, static_cast<size_t>(kDstW) * 4u, 4u, 0u, kDstH);
        scaler.scale_rows_u16(dst_u16.data() + 3u, static_cast<size_t>(kDstW) * 4u, 4u, 0u, kDstH);
        for (size_t i = 0; i < static_cast<size_t>(kDstW) * kDstH; ++i) {
            CHECK(dst_u16[i * 4u + 0] == 12345u);
            CHECK(dst_u16[i * 4u + 1] == 12345u);
            CHECK(dst_u16[i * 4u + 2] == 12345u);
            const float x = dst_f32[i * 4u + 3];
            const float v = (x > 0.0f) ? (x < 1.0f ? x : 1.0f) : 0.0f;
            const uint16_t expected = static_cast<uint16_t>(v * 65535.0f + 0.5f);
            CHECK(dst_u16[i * 4u + 3] == expected);
        }
    }

    // 4. emitted_to_caller_sink guard: if GPU fails with OOM after emitting the
    //    first band to a caller's RowBandSinkU16, TileProcessor must NOT retry
    //    with a smaller tile size and must NOT fall back to CPU process().
    {
        const Image input = make_u16_pattern(48, 32, 4);
        GpuFloatTileMockEngine failing_gpu(/*model_ch=*/3, /*scale=*/2);
        failing_gpu.fail_oom_after_first_band = true;
        Image unused_out;
        int bands_seen = 0;
        RowBandSinkU16 sink = [&](int, int, const uint16_t*) { ++bands_seen; };
        auto res = proc.process_image_u16_multipass(
            input, unused_out, failing_gpu, cfg, /*double_upscale=*/false, {}, no_cancel, std::move(sink));
        CHECK(!res.has_value());
        CHECK(bands_seen == 1);
        CHECK(failing_gpu.gpu_tile_calls == 1);
        CHECK(failing_gpu.cpu_process_calls == 0);
    }
}

}  // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() /
        ("upix_test_bit_depth_16_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    fs::create_directories(tmp, ec);

    test_png_and_tiff_16bit_roundtrip(tmp);
    test_u16_gradient_upscale_and_alpha_bypass();
    test_u16_streaming_and_gpu_rgba_tiling(tmp);
    test_u16_resize_and_premultiplied_alpha();
    test_u8_only_format_fallbacks_and_rounding();
    test_16bit_memory_safety_cap();
    test_streaming_u16_error_cases(tmp);
    test_ensure_and_as_8bit_helpers();
    test_android_native_decode_16bit();

    fs::remove_all(tmp, ec);

    if (g_failures != 0) {
        std::cerr << "test_bit_depth_16: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "test_bit_depth_16: all checks passed\n";
    return 0;
}
