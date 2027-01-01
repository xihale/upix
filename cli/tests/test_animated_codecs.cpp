// Animated GIF & WebP codec, header probing, cross-format conversion, error
// handling, pixel budget enforcement, and frame-sequence upscaling tests.
// Built as `test_animated_codecs`.
#include "core/animated_upscale.hpp"
#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/tile_processor.hpp"
#include "utils/animated_image.hpp"
#include "utils/image.hpp"
#include "utils/image_internal.hpp"
#include "utils/sr_marker.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <limits>
#include <print>
#include <stop_token>
#include <string>
#include <thread>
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

// Deterministic 2x nearest-neighbor mock Engine for testing the sequential
// frame-sequence upscale pipeline without requiring downloaded neural models.
class MockScaleEngine final : public Engine {
public:
    explicit MockScaleEngine(int scale = 2) : scale_(scale) {}

    auto initialize(DeviceType /*preferred*/, int /*gpu_id*/) -> std::expected<void, EngineError> override {
        return {};
    }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string& /*param_path*/,
                    const std::string& /*bin_path*/) -> std::expected<void, EngineError> override {
        return {};
    }
    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& /*cancel_flag*/) -> std::expected<void, EngineError> override {
        const int out_w = width * scale_;
        const int out_h = height * scale_;
        for (int y = 0; y < out_h; ++y) {
            const int sy = y / scale_;
            for (int x = 0; x < out_w; ++x) {
                const int sx = x / scale_;
                const size_t s_idx =
                    (static_cast<size_t>(sy) * static_cast<size_t>(width) +
                     static_cast<size_t>(sx)) * static_cast<size_t>(channels);
                const size_t d_idx =
                    (static_cast<size_t>(y) * static_cast<size_t>(out_w) +
                     static_cast<size_t>(x)) * static_cast<size_t>(channels);
                for (int c = 0; c < channels; ++c) {
                    output[d_idx + static_cast<size_t>(c)] =
                        input[s_idx + static_cast<size_t>(c)];
                }
            }
        }
        return {};
    }
    auto process_u8(const uint8_t* input, uint8_t* output, int width, int height, int channels,
                    const std::atomic<bool>& /*cancel_flag*/,
                    std::function<void(const ProcessingProgress&)> /*progress_callback*/)
        -> std::expected<void, EngineError> override {
        const int out_w = width * scale_;
        const int out_h = height * scale_;
        for (int y = 0; y < out_h; ++y) {
            const int sy = y / scale_;
            for (int x = 0; x < out_w; ++x) {
                const int sx = x / scale_;
                const size_t s_idx =
                    (static_cast<size_t>(sy) * static_cast<size_t>(width) +
                     static_cast<size_t>(sx)) * static_cast<size_t>(channels);
                const size_t d_idx =
                    (static_cast<size_t>(y) * static_cast<size_t>(out_w) +
                     static_cast<size_t>(x)) * static_cast<size_t>(channels);
                for (int c = 0; c < channels; ++c) {
                    output[d_idx + static_cast<size_t>(c)] =
                        input[s_idx + static_cast<size_t>(c)];
                }
            }
        }
        return {};
    }
    auto benchmark(int /*test_tile_size*/) -> float override { return 1.0f; }
    void unload_model() override {}
    DeviceType current_device() const override { return DeviceType::CPU; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "mock-x2"; }
    int get_scale_factor() const override { return scale_; }
    int model_input_channels() const override { return 3; }

private:
    int scale_ = 2;
};

auto make_solid_frame(int w, int h, int ch, uint8_t r, uint8_t g, uint8_t b,
                      uint8_t a = 255) -> Image {
    Image img(w, h, ch);
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < n; ++i) {
        img.data()[i * static_cast<size_t>(ch) + 0] = r;
        img.data()[i * static_cast<size_t>(ch) + 1] = g;
        img.data()[i * static_cast<size_t>(ch) + 2] = b;
        if (ch == 4) {
            img.data()[i * static_cast<size_t>(ch) + 3] = a;
        }
    }
    return img;
}

// Half transparent (left), half solid color (right) RGBA frame.
auto make_half_transparent_frame(int w, int h, uint8_t r, uint8_t g, uint8_t b)
    -> Image {
    Image img(w, h, 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx =
                (static_cast<size_t>(y) * static_cast<size_t>(w) +
                 static_cast<size_t>(x)) * 4u;
            if (x < w / 2) {
                img.data()[idx + 0] = 0;
                img.data()[idx + 1] = 0;
                img.data()[idx + 2] = 0;
                img.data()[idx + 3] = 0;
            } else {
                img.data()[idx + 0] = r;
                img.data()[idx + 1] = g;
                img.data()[idx + 2] = b;
                img.data()[idx + 3] = 255;
            }
        }
    }
    return img;
}

// Build a minimal hand-crafted GIF89a with custom sub-frames and disposal
// methods (testing logical screen size, sub-frame offsets, transparency index,
// disposal=1 none, disposal=2 background, disposal=3 previous, and NETSCAPE2.0).
auto build_handcrafted_disposal_gif() -> std::vector<uint8_t> {
    std::vector<uint8_t> out;
    auto push = [&](std::initializer_list<uint8_t> bytes) {
        out.insert(out.end(), bytes.begin(), bytes.end());
    };
    // Header + Logical Screen Descriptor: 4x4, GCT=4 entries (index 0=red, 1=green, 2=blue, 3=transparent)
    push({'G', 'I', 'F', '8', '9', 'a'});
    push({0x04, 0x00, 0x04, 0x00, 0x91, 0x00, 0x00});
    // Global Color Table (4 entries * 3 bytes)
    push({255, 0, 0,   0, 255, 0,   0, 0, 255,   0, 0, 0});
    // NETSCAPE2.0 loop_count = 3
    push({0x21, 0xFF, 0x0B,
          'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0',
          0x03, 0x01, 0x03, 0x00, 0x00});

    // Helper: append uncompressed LZW stream for min_code_size=2 (clear=4, eoi=5, 3-bit codes)
    auto push_lzw2 = [&](const std::vector<uint8_t>& px) {
        out.push_back(2u);  // min_code_size = 2
        std::vector<uint8_t> packed;
        uint32_t bits = 0;
        int nbits = 0;
        auto emit3 = [&](uint8_t code) {
            bits |= static_cast<uint32_t>(code) << nbits;
            nbits += 3;
            while (nbits >= 8) {
                packed.push_back(static_cast<uint8_t>(bits & 0xFFu));
                bits >>= 8;
                nbits -= 8;
            }
        };
        emit3(4);  // clear
        for (uint8_t c : px) {
            emit3(c);
            emit3(4);  // keep code size at 3 bits for simplicity
        }
        emit3(5);  // eoi
        if (nbits > 0) {
            packed.push_back(static_cast<uint8_t>(bits & 0xFFu));
        }
        out.push_back(static_cast<uint8_t>(packed.size()));
        out.insert(out.end(), packed.begin(), packed.end());
        out.push_back(0x00);
    };

    // Frame 0: full 4x4 red (index 0), disposal=1 (none), delay=50ms (5 cs), trans=3
    push({0x21, 0xF9, 0x04, 0x05, 0x05, 0x00, 0x03, 0x00});
    push({0x2C, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x04, 0x00, 0x00});
    push_lzw2(std::vector<uint8_t>(16, 0));

    // Frame 1: 2x2 sub-frame at (1, 1) green (index 1) with top-left pixel transparent (3),
    // disposal=3 (restore to previous -> restores all-red canvas after this frame), delay=80ms (8 cs)
    push({0x21, 0xF9, 0x04, 0x0D, 0x08, 0x00, 0x03, 0x00});
    push({0x2C, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00});
    push_lzw2({3, 1, 1, 1});

    // Frame 2: 2x2 sub-frame at (0, 0) blue (index 2), disposal=2 (restore to background), delay=120ms (12 cs)
    push({0x21, 0xF9, 0x04, 0x09, 0x0C, 0x00, 0x03, 0x00});
    push({0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00});
    push_lzw2({2, 2, 2, 2});

    // Frame 3: 1x1 sub-frame at (3, 3) green (index 1), disposal=1, delay=40ms (4 cs)
    // Because Frame 2 had disposal=2 on (0,0,2,2), pixel (0,0) must now be transparent!
    push({0x21, 0xF9, 0x04, 0x05, 0x04, 0x00, 0x03, 0x00});
    push({0x2C, 0x03, 0x00, 0x03, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00});
    push_lzw2({1});

    out.push_back(0x3B);  // Trailer
    return out;
}

void test_gif_header_probing() {
    const std::vector<uint8_t> gif87a = {'G', 'I', 'F', '8', '7', 'a', 0x40, 0x01, 0xF0, 0x00};
    auto d87 = Image::probe_header_dimensions(gif87a.data(), gif87a.size());
    CHECK(d87.has_value());
    CHECK(d87->first == 320 && d87->second == 240);

    const std::vector<uint8_t> gif89a = {'G', 'I', 'F', '8', '9', 'a', 0x20, 0x00, 0x10, 0x00};
    auto d89 = Image::probe_header_dimensions(gif89a.data(), gif89a.size());
    CHECK(d89.has_value());
    CHECK(d89->first == 32 && d89->second == 16);

    // Zero dimensions must be rejected.
    const std::vector<uint8_t> bad_gif = {'G', 'I', 'F', '8', '9', 'a', 0x00, 0x00, 0x10, 0x00};
    CHECK(!Image::probe_header_dimensions(bad_gif.data(), bad_gif.size()).has_value());

    std::println("OK gif header probing");
}

void test_gif_disposal_and_subframes() {
    const auto bytes = build_handcrafted_disposal_gif();
    const auto info = probe_animation("gif", bytes);
    CHECK(info.is_animated);
    CHECK(info.width == 4 && info.height == 4);
    CHECK(info.frame_count == 4);
    CHECK(info.loop_count == 3);
    CHECK(info.has_alpha);

    auto anim_res = load_animated_from_memory("gif", bytes);
    CHECK(anim_res.has_value());
    const auto& anim = anim_res.value();
    CHECK(anim.frames.size() == 4);
    CHECK(anim.loop_count == 3);
    CHECK(anim.frames[0].delay_ms == 50);
    CHECK(anim.frames[1].delay_ms == 80);
    CHECK(anim.frames[2].delay_ms == 120);
    CHECK(anim.frames[3].delay_ms == 40);

    auto px_at = [](const Image& img, int x, int y) -> std::array<uint8_t, 4> {
        const size_t i =
            (static_cast<size_t>(y) * static_cast<size_t>(img.width()) +
             static_cast<size_t>(x)) * 4u;
        return {img.data()[i], img.data()[i + 1], img.data()[i + 2], img.data()[i + 3]};
    };

    // Frame 0: all red
    CHECK((px_at(anim.frames[0].image, 0, 0) == std::array<uint8_t, 4>{255, 0, 0, 255}));
    CHECK((px_at(anim.frames[0].image, 2, 2) == std::array<uint8_t, 4>{255, 0, 0, 255}));

    // Frame 1: (1,1) was transparent so stays red; (2,1) and (2,2) become green
    CHECK((px_at(anim.frames[1].image, 1, 1) == std::array<uint8_t, 4>{255, 0, 0, 255}));
    CHECK((px_at(anim.frames[1].image, 2, 1) == std::array<uint8_t, 4>{0, 255, 0, 255}));
    CHECK((px_at(anim.frames[1].image, 2, 2) == std::array<uint8_t, 4>{0, 255, 0, 255}));

    // Frame 2: after disposal=3 on Frame 1, (2,2) reverted to red; (0,0) is now blue
    CHECK((px_at(anim.frames[2].image, 0, 0) == std::array<uint8_t, 4>{0, 0, 255, 255}));
    CHECK((px_at(anim.frames[2].image, 2, 2) == std::array<uint8_t, 4>{255, 0, 0, 255}));

    // Frame 3: after disposal=2 on Frame 2, (0,0) cleared to transparent; (3,3) is green
    CHECK(px_at(anim.frames[3].image, 0, 0)[3] == 0);
    CHECK((px_at(anim.frames[3].image, 3, 3) == std::array<uint8_t, 4>{0, 255, 0, 255}));

    std::println("OK gif disposal methods & sub-frame compositing");
}

void test_static_and_animated_gif_roundtrip() {
    // Static single-frame GIF via Image::save_to_memory / Image::load_from_memory
    {
        Image img = make_solid_frame(16, 12, 3, 40, 180, 90);
        const std::string xmp = sr_marker::build_xmp("test-gif-model", 2, 1724500000);
        auto encoded = img.save_to_memory("gif", 90, xmp);
        CHECK(encoded.has_value());
        auto marker = sr_marker::probe(encoded->data(), encoded->size());
        CHECK(marker.has_value());
        CHECK(marker->model == "test-gif-model" && marker->scale == 2);

        const auto info = probe_animation("gif", *encoded);
        CHECK(!info.is_animated);
        CHECK(info.frame_count == 1);

        auto decoded = Image::load_from_memory("gif", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->width() == 16 && decoded->height() == 12);
        CHECK(std::abs(static_cast<int>(decoded->data()[0]) - 40) <= 2);
        CHECK(std::abs(static_cast<int>(decoded->data()[1]) - 180) <= 2);
        CHECK(std::abs(static_cast<int>(decoded->data()[2]) - 90) <= 2);
    }

    // Multi-frame animated GIF with transparency, delays, and loop count
    {
        AnimatedImage anim;
        anim.width = 16;
        anim.height = 16;
        anim.loop_count = 0;  // infinite
        anim.frames.push_back({make_half_transparent_frame(16, 16, 220, 30, 30), 60});
        anim.frames.push_back({make_half_transparent_frame(16, 16, 30, 220, 30), 110});
        anim.frames.push_back({make_half_transparent_frame(16, 16, 30, 30, 220), 150});

        auto encoded = save_animated_to_memory(anim, "gif");
        CHECK(encoded.has_value());

        auto decoded = load_animated_from_memory("gif", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->width == 16 && decoded->height == 16);
        CHECK(decoded->loop_count == 0);
        CHECK(decoded->frames.size() == 3);
        CHECK(std::abs(decoded->frames[0].delay_ms - 60) <= 10);
        CHECK(std::abs(decoded->frames[1].delay_ms - 110) <= 10);
        CHECK(std::abs(decoded->frames[2].delay_ms - 150) <= 10);
        // Check transparency preserved on left half, opaque on right half
        for (const auto& f : decoded->frames) {
            CHECK(f.image.channels() == 4);
            CHECK(f.image.data()[(8 * 16 + 2) * 4 + 3] == 0);
            CHECK(f.image.data()[(8 * 16 + 12) * 4 + 3] == 255);
        }
    }

    std::println("OK static and animated gif roundtrip");
}

void test_animated_webp_roundtrip_and_single_frame_load() {
    AnimatedImage anim;
    anim.width = 20;
    anim.height = 16;
    anim.loop_count = 2;
    anim.frames.push_back({make_half_transparent_frame(20, 16, 240, 20, 20), 75});
    anim.frames.push_back({make_half_transparent_frame(20, 16, 20, 240, 20), 125});
    anim.frames.push_back({make_half_transparent_frame(20, 16, 20, 20, 240), 200});

    EncoderOptions lossless;
    lossless.webp_lossless = true;
    const std::string xmp = sr_marker::build_xmp("anim-webp-model", 4, 1724500001);
    auto encoded = save_animated_to_memory(anim, "webp", 95, xmp, lossless);
    CHECK(encoded.has_value());

    // SR marker must survive animated WebP muxing.
    auto marker = sr_marker::probe(encoded->data(), encoded->size());
    CHECK(marker.has_value());
    CHECK(marker->model == "anim-webp-model" && marker->scale == 4);

    // probe_animation must detect animated WebP.
    const auto info = probe_animation("webp", *encoded);
    CHECK(info.is_animated);
    CHECK(info.width == 20 && info.height == 16);
    CHECK(info.frame_count == 3);
    CHECK(info.loop_count == 2);
    CHECK(info.has_alpha);

    // Full animated decode must preserve timestamps, transparency, and loop count.
    auto decoded = load_animated_from_memory("webp", *encoded);
    CHECK(decoded.has_value());
    CHECK(decoded->width == 20 && decoded->height == 16);
    CHECK(decoded->loop_count == 2);
    CHECK(decoded->frames.size() == 3);
    CHECK(decoded->frames[0].delay_ms == 75);
    CHECK(decoded->frames[1].delay_ms == 125);
    CHECK(decoded->frames[2].delay_ms == 200);
    CHECK(decoded->frames[0].image.channels() == 4);
    CHECK(decoded->frames[0].image.data()[(8 * 20 + 2) * 4 + 3] == 0);
    CHECK(decoded->frames[0].image.data()[(8 * 20 + 15) * 4 + 3] == 255);
    CHECK(decoded->frames[0].image.data()[(8 * 20 + 15) * 4 + 0] == 240);

    // Single-frame Image::load_from_memory on an animated WebP must succeed
    // (decoding frame 0) instead of failing with "WebP decode failed".
    auto first = Image::load_from_memory("webp", *encoded);
    CHECK(first.has_value());
    CHECK(first->width() == 20 && first->height() == 16);
    CHECK(first->channels() == 4);

    std::println("OK animated webp roundtrip & single-frame load");
}

void test_corrupt_and_budget_limits() {
    // Truncated / corrupt GIF
    const std::vector<uint8_t> trunc_gif = {'G', 'I', 'F', '8', '9', 'a', 0x10, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00};
    CHECK(!load_animated_from_memory("gif", trunc_gif).has_value());
    CHECK(!Image::load_from_memory("gif", trunc_gif).has_value());

    const std::vector<uint8_t> garbage = {0x01, 0x02, 0x03, 0x04, 0x05};
    CHECK(!load_animated_from_memory("gif", garbage).has_value());
    CHECK(!load_animated_from_memory("webp", garbage).has_value());

    // Truncated animated WebP
    AnimatedImage anim;
    anim.width = 16;
    anim.height = 16;
    anim.loop_count = 0;
    anim.frames.push_back({make_solid_frame(16, 16, 3, 255, 0, 0), 50});
    anim.frames.push_back({make_solid_frame(16, 16, 3, 0, 255, 0), 50});
    auto webp = save_animated_to_memory(anim, "webp", 80);
    CHECK(webp.has_value());
    std::vector<uint8_t> half_webp(webp->begin(), webp->begin() + static_cast<std::ptrdiff_t>(webp->size() / 2));
    CHECK(!load_animated_from_memory("webp", half_webp).has_value());
    CHECK(!Image::load_from_memory("webp", half_webp).has_value());

    // Pixel budget enforcement (16*16*2 = 512 pixels; budget=200 must fail cleanly)
    auto gif = save_animated_to_memory(anim, "gif");
    CHECK(gif.has_value());
    CHECK(!load_animated_from_memory("gif", *gif, /*max_total_pixels=*/200).has_value());
    CHECK(!load_animated_from_memory("webp", *webp, /*max_total_pixels=*/200).has_value());

    std::println("OK corrupt input & pixel budget checks");
}

void test_frame_sequence_upscale_pipeline() {
    MockScaleEngine engine(/*scale=*/2);
    ProcessingConfig cfg;
    cfg.tile_size = 64;
    cfg.tile_overlap = 8;
    cfg.output_quality = 90;
    cfg.encoder.webp_lossless = true;

    TileConfig tile_cfg;
    tile_cfg.tile_size = cfg.tile_size;
    tile_cfg.overlap = cfg.tile_overlap;
    tile_cfg.batch_size = 1;

    AnimatedImage src;
    src.width = 12;
    src.height = 10;
    src.loop_count = 4;
    src.frames.push_back({make_half_transparent_frame(12, 10, 220, 40, 40), 70});
    src.frames.push_back({make_half_transparent_frame(12, 10, 40, 220, 40), 130});

    auto src_gif = save_animated_to_memory(src, "gif");
    CHECK(src_gif.has_value());
    auto src_webp = save_animated_to_memory(src, "webp", 90, {}, cfg.encoder);
    CHECK(src_webp.has_value());

    const std::string xmp = sr_marker::build_xmp("mock-x2", 2, 1724500002);
    std::atomic<bool> cancel{false};

    // 1. GIF -> GIF (2x upscale: 24x20)
    {
        auto res = upscale_animated_from_memory(
            "gif", *src_gif, "gif", "in.gif", engine, cfg, tile_cfg, 3, xmp, {}, cancel);
        CHECK(res.has_value());
        CHECK(!res->wrote_static_fallback);
        CHECK(res->out_width == 24 && res->out_height == 20);
        CHECK(res->frame_count == 2);
        auto out = load_animated_from_memory("gif", res->encoded_bytes);
        CHECK(out.has_value());
        CHECK(out->width == 24 && out->height == 20);
        CHECK(out->loop_count == 4);
        CHECK(out->frames.size() == 2);
        CHECK(std::abs(out->frames[0].delay_ms - 70) <= 10);
        CHECK(std::abs(out->frames[1].delay_ms - 130) <= 10);
    }

    // 2. GIF -> WebP conversion (2x upscale: 24x20)
    {
        auto res = upscale_animated_from_memory(
            "gif", *src_gif, "webp", "in.gif", engine, cfg, tile_cfg, 3, xmp, {}, cancel);
        CHECK(res.has_value());
        CHECK(!res->wrote_static_fallback);
        auto out = load_animated_from_memory("webp", res->encoded_bytes);
        CHECK(out.has_value());
        CHECK(out->width == 24 && out->height == 20);
        CHECK(out->loop_count == 4);
        CHECK(out->frames.size() == 2);
        CHECK(std::abs(out->frames[0].delay_ms - 70) <= 10);
        CHECK(std::abs(out->frames[1].delay_ms - 130) <= 10);
    }

    // 3. WebP -> GIF conversion with custom resize (output_width=18 -> 18x15)
    {
        ProcessingConfig resize_cfg = cfg;
        resize_cfg.output_width = 18;
        auto res = upscale_animated_from_memory(
            "webp", *src_webp, "gif", "in.webp", engine, resize_cfg, tile_cfg, 3, xmp, {}, cancel);
        CHECK(res.has_value());
        CHECK(!res->wrote_static_fallback);
        CHECK(res->out_width == 18 && res->out_height == 15);
        auto out = load_animated_from_memory("gif", res->encoded_bytes);
        CHECK(out.has_value());
        CHECK(out->width == 18 && out->height == 15);
        CHECK(out->loop_count == 4);
        CHECK(out->frames.size() == 2);
    }

    // 4. Animated input targeting static-only format ("png") -> warning + first upscaled frame
    {
        auto res = upscale_animated_from_memory(
            "gif", *src_gif, "png", "in.gif", engine, cfg, tile_cfg, 3, xmp, {}, cancel);
        CHECK(res.has_value());
        CHECK(res->wrote_static_fallback);
        CHECK(res->frame_count == 1);
        CHECK(res->static_first_frame.valid());
        CHECK(res->static_first_frame.width() == 24);
        CHECK(res->static_first_frame.height() == 20);
        auto png = res->static_first_frame.save_to_memory("png", 90);
        CHECK(png.has_value());
    }

    std::println("OK frame-sequence upscale pipeline (GIF/WebP/cross-convert/static-fallback)");
}

// Parse RIFF/WEBP ANMF chunks and count VP8 (lossy) vs VP8L (lossless) frame payloads.
struct WebPFrameCodecCounts {
    int anmf_chunks = 0;
    int vp8_lossy = 0;
    int vp8l_lossless = 0;
};

auto inspect_webp_anim_frame_codecs(std::span<const uint8_t> data) -> WebPFrameCodecCounts {
    WebPFrameCodecCounts counts;
    auto read_le32 = [](const uint8_t* p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8u) |
               (static_cast<uint32_t>(p[2]) << 16u) |
               (static_cast<uint32_t>(p[3]) << 24u);
    };
    if (data.size() < 12 || std::memcmp(data.data(), "RIFF", 4) != 0 ||
        std::memcmp(data.data() + 8, "WEBP", 4) != 0) {
        return counts;
    }
    size_t pos = 12;
    while (pos + 8 <= data.size()) {
        const uint8_t* hdr = data.data() + pos;
        const uint32_t chunk_size = read_le32(hdr + 4);
        const size_t payload_pos = pos + 8;
        if (payload_pos + chunk_size > data.size()) {
            break;
        }
        if (std::memcmp(hdr, "ANMF", 4) == 0 && chunk_size >= 16) {
            ++counts.anmf_chunks;
            // ANMF header is 16 bytes, followed by subchunks (ALPH, VP8 , VP8L).
            size_t sub = payload_pos + 16;
            const size_t sub_end = payload_pos + chunk_size;
            while (sub + 8 <= sub_end) {
                const uint8_t* sh = data.data() + sub;
                const uint32_t sub_size = read_le32(sh + 4);
                if (std::memcmp(sh, "VP8 ", 4) == 0) {
                    ++counts.vp8_lossy;
                } else if (std::memcmp(sh, "VP8L", 4) == 0) {
                    ++counts.vp8l_lossless;
                }
                sub += 8 + sub_size + (sub_size & 1u);
            }
        }
        pos = payload_pos + chunk_size + (chunk_size & 1u);
    }
    return counts;
}

void test_webp_allow_mixed_disabled_by_default() {
    // Solid/flat frames strongly prefer VP8L when allow_mixed=1. With
    // allow_mixed=0 by default, lossy animated WebP must encode every frame as
    // VP8 without testing or emitting VP8L.
    AnimatedImage anim;
    anim.width = 32;
    anim.height = 32;
    anim.loop_count = 0;
    anim.frames.push_back({make_solid_frame(32, 32, 3, 220, 30, 30), 60});
    anim.frames.push_back({make_solid_frame(32, 32, 3, 30, 220, 30), 80});
    anim.frames.push_back({make_solid_frame(32, 32, 3, 30, 30, 220), 100});

    // Default lossy options: webp_lossless == false -> VP8 only, zero VP8L.
    EncoderOptions default_opts;
    CHECK(!default_opts.webp_lossless);
    auto lossy_bytes = save_animated_to_memory(anim, "webp", 85, {}, default_opts);
    CHECK(lossy_bytes.has_value());
    const auto lossy_counts = inspect_webp_anim_frame_codecs(*lossy_bytes);
    CHECK(lossy_counts.anmf_chunks == 3);
    CHECK(lossy_counts.vp8_lossy == 3);
    CHECK(lossy_counts.vp8l_lossless == 0);

    // Explicit lossless options: webp_lossless == true -> VP8L only, zero VP8.
    EncoderOptions lossless_opts;
    lossless_opts.webp_lossless = true;
    auto lossless_bytes = save_animated_to_memory(anim, "webp", 85, {}, lossless_opts);
    CHECK(lossless_bytes.has_value());
    const auto lossless_counts = inspect_webp_anim_frame_codecs(*lossless_bytes);
    CHECK(lossless_counts.anmf_chunks == 3);
    CHECK(lossless_counts.vp8_lossy == 0);
    CHECK(lossless_counts.vp8l_lossless == 3);

    std::println("OK webp allow_mixed=0 default & lossless preservation");
}

void test_multiframe_strict_ordering_and_metadata() {
    MockScaleEngine engine(/*scale=*/2);
    ProcessingConfig cfg;
    cfg.tile_size = 64;
    cfg.tile_overlap = 8;
    cfg.output_quality = 90;
    cfg.encoder.webp_lossless = true;

    TileConfig tile_cfg;
    tile_cfg.tile_size = cfg.tile_size;
    tile_cfg.overlap = cfg.tile_overlap;
    tile_cfg.batch_size = 1;

    constexpr int kFrames = 12;
    AnimatedImage src;
    src.width = 16;
    src.height = 12;
    src.loop_count = 5;
    for (int i = 0; i < kFrames; ++i) {
        const uint8_t r = static_cast<uint8_t>(20 + i * 20);
        const uint8_t g = static_cast<uint8_t>(240 - i * 18);
        const uint8_t b = static_cast<uint8_t>(40 + (i % 4) * 50);
        src.frames.push_back({make_solid_frame(16, 12, 3, r, g, b), 50 + i * 10});
    }

    auto src_webp = save_animated_to_memory(src, "webp", 95, {}, cfg.encoder);
    CHECK(src_webp.has_value());
    auto src_gif = save_animated_to_memory(src, "gif");
    CHECK(src_gif.has_value());

    const std::string xmp = sr_marker::build_xmp("mock-order-x2", 2, 1724500010);
    std::atomic<bool> cancel{false};

    // WebP -> WebP (12 frames, lossless): exact pixel values, delays, order, SR marker.
    {
        int last_completed = -1;
        auto progress = [&](const ProcessingProgress& prog) {
            CHECK(prog.total_tiles >= kFrames);
            CHECK(prog.completed_tiles >= last_completed);
            last_completed = prog.completed_tiles;
        };
        auto res = upscale_animated_from_memory(
            "webp", *src_webp, "webp", "order.webp", engine, cfg, tile_cfg, 3, xmp, progress, cancel);
        CHECK(res.has_value());
        CHECK(res->frame_count == kFrames);
        CHECK(res->out_width == 32 && res->out_height == 24);
        auto marker = sr_marker::probe(res->encoded_bytes.data(), res->encoded_bytes.size());
        CHECK(marker.has_value());
        CHECK(marker->model == "mock-order-x2" && marker->scale == 2);

        auto decoded = load_animated_from_memory("webp", res->encoded_bytes);
        CHECK(decoded.has_value());
        CHECK(decoded->loop_count == 5);
        CHECK(decoded->frames.size() == static_cast<size_t>(kFrames));
        for (int i = 0; i < kFrames; ++i) {
            const auto& f = decoded->frames[static_cast<size_t>(i)];
            CHECK(f.delay_ms == 50 + i * 10);
            const uint8_t exp_r = static_cast<uint8_t>(20 + i * 20);
            const uint8_t exp_g = static_cast<uint8_t>(240 - i * 18);
            const uint8_t exp_b = static_cast<uint8_t>(40 + (i % 4) * 50);
            CHECK(f.image.data()[0] == exp_r);
            CHECK(f.image.data()[1] == exp_g);
            CHECK(f.image.data()[2] == exp_b);
        }
    }

    // GIF -> GIF with resize (12 frames): strict order and dimensions preserved.
    {
        ProcessingConfig resize_cfg = cfg;
        resize_cfg.output_width = 24;
        auto res = upscale_animated_from_memory(
            "gif", *src_gif, "gif", "order.gif", engine, resize_cfg, tile_cfg, 3, xmp, {}, cancel);
        CHECK(res.has_value());
        CHECK(res->frame_count == kFrames);
        CHECK(res->out_width == 24 && res->out_height == 18);
        auto decoded = load_animated_from_memory("gif", res->encoded_bytes);
        CHECK(decoded.has_value());
        CHECK(decoded->loop_count == 5);
        CHECK(decoded->frames.size() == static_cast<size_t>(kFrames));
        for (int i = 0; i < kFrames; ++i) {
            const auto& f = decoded->frames[static_cast<size_t>(i)];
            CHECK(std::abs(f.delay_ms - (50 + i * 10)) <= 10);
            const uint8_t exp_r = static_cast<uint8_t>(20 + i * 20);
            const uint8_t exp_g = static_cast<uint8_t>(240 - i * 18);
            const uint8_t exp_b = static_cast<uint8_t>(40 + (i % 4) * 50);
            CHECK(std::abs(static_cast<int>(f.image.data()[0]) - static_cast<int>(exp_r)) <= 6);
            CHECK(std::abs(static_cast<int>(f.image.data()[1]) - static_cast<int>(exp_g)) <= 6);
            CHECK(std::abs(static_cast<int>(f.image.data()[2]) - static_cast<int>(exp_b)) <= 6);
        }
    }

    std::println("OK multi-frame strict ordering & metadata");
}

class MockAnimatedDecoder final : public AnimatedDecoder {
public:
    MockAnimatedDecoder(int w, int h, int total_frames, int fail_at_frame = -1,
                        int delay_per_frame_ms = 0, std::atomic<int>* in_flight = nullptr,
                        std::atomic<int>* max_in_flight = nullptr)
        : w_(w),
          h_(h),
          total_frames_(total_frames),
          fail_at_frame_(fail_at_frame),
          delay_per_frame_ms_(delay_per_frame_ms),
          in_flight_(in_flight),
          max_in_flight_(max_in_flight) {}

    auto width() const -> int override { return w_; }
    auto height() const -> int override { return h_; }
    auto frame_count() const -> int override { return total_frames_; }
    auto loop_count() const -> int override { return 0; }
    auto has_alpha() const -> bool override { return false; }
    auto metadata() const -> const ImageMetadata& override { return meta_; }
    auto has_more_frames() const -> bool override { return next_idx_ < total_frames_; }

    auto next_frame() -> std::expected<AnimationFrame, ImageError> override {
        if (delay_per_frame_ms_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_per_frame_ms_));
        }
        if (fail_at_frame_ >= 0 && next_idx_ == fail_at_frame_) {
            return std::unexpected(ImageError{77, "mock decode failure"});
        }
        const int idx = next_idx_++;
        if (in_flight_ != nullptr) {
            const int cur = in_flight_->fetch_add(1, std::memory_order_acq_rel) + 1;
            if (max_in_flight_ != nullptr) {
                int prev = max_in_flight_->load(std::memory_order_relaxed);
                while (cur > prev && !max_in_flight_->compare_exchange_weak(prev, cur)) {}
            }
        }
        const uint8_t tag = static_cast<uint8_t>((idx * 17 + 10) & 0xFF);
        return AnimationFrame{make_solid_frame(w_, h_, 3, tag, tag, tag), 40 + idx * 5};
    }

private:
    int w_ = 0;
    int h_ = 0;
    int total_frames_ = 0;
    int fail_at_frame_ = -1;
    int delay_per_frame_ms_ = 0;
    int next_idx_ = 0;
    ImageMetadata meta_;
    std::atomic<int>* in_flight_ = nullptr;
    std::atomic<int>* max_in_flight_ = nullptr;
};

class MockAnimatedEncoder final : public AnimatedEncoder {
public:
    MockAnimatedEncoder(int fail_at_frame = -1, bool fail_finish = false,
                        int delay_per_frame_ms = 0, std::atomic<int>* in_flight = nullptr)
        : fail_at_frame_(fail_at_frame),
          fail_finish_(fail_finish),
          delay_per_frame_ms_(delay_per_frame_ms),
          in_flight_(in_flight) {}

    auto add_frame(const Image& frame, int delay_ms) -> std::expected<void, ImageError> override {
        if (delay_per_frame_ms_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_per_frame_ms_));
        }
        const int idx = received_frames_++;
        if (in_flight_ != nullptr) {
            in_flight_->fetch_sub(1, std::memory_order_acq_rel);
        }
        if (fail_at_frame_ >= 0 && idx == fail_at_frame_) {
            return std::unexpected(ImageError{91, "mock encode add_frame failure"});
        }
        observed_tags_.push_back(frame.data()[0]);
        observed_delays_.push_back(delay_ms);
        return {};
    }

    auto finish() -> std::expected<std::vector<uint8_t>, ImageError> override {
        if (fail_finish_) {
            return std::unexpected(ImageError{92, "mock encode finish failure"});
        }
        return std::vector<uint8_t>{0xDE, 0xAD, 0xBE, 0xEF};
    }

    const std::vector<uint8_t>& observed_tags() const { return observed_tags_; }
    const std::vector<int>& observed_delays() const { return observed_delays_; }

private:
    int fail_at_frame_ = -1;
    bool fail_finish_ = false;
    int delay_per_frame_ms_ = 0;
    int received_frames_ = 0;
    std::atomic<int>* in_flight_ = nullptr;
    std::vector<uint8_t> observed_tags_;
    std::vector<int> observed_delays_;
};

class ConfigurableMockEngine final : public Engine {
public:
    explicit ConfigurableMockEngine(int scale = 2, int delay_ms = 0, int fail_at_call = -1,
                                    bool transient_gpu = false, bool submit_stalled = false,
                                    int cancel_at_call = -1, std::atomic<bool>* cancel_target = nullptr)
        : scale_(scale),
          delay_ms_(delay_ms),
          fail_at_call_(fail_at_call),
          transient_gpu_(transient_gpu),
          submit_stalled_(submit_stalled),
          cancel_at_call_(cancel_at_call),
          cancel_target_(cancel_target) {}

    auto initialize(DeviceType, int) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }

    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        const int call = calls_.fetch_add(1, std::memory_order_acq_rel);
        if (cancel_at_call_ >= 0 && call == cancel_at_call_ && cancel_target_ != nullptr) {
            cancel_target_->store(true, std::memory_order_release);
        }
        if (cancel_flag.load(std::memory_order_acquire)) {
            return std::unexpected(EngineError{1, "Processing cancelled"});
        }
        if (delay_ms_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        if (fail_at_call_ >= 0 && call == fail_at_call_) {
            return std::unexpected(EngineError{42, "mock inference gpu lost", transient_gpu_, submit_stalled_});
        }
        const int out_w = width * scale_;
        const int out_h = height * scale_;
        for (int y = 0; y < out_h; ++y) {
            const int sy = y / scale_;
            for (int x = 0; x < out_w; ++x) {
                const int sx = x / scale_;
                const size_t s = (static_cast<size_t>(sy) * static_cast<size_t>(width) + static_cast<size_t>(sx)) *
                                 static_cast<size_t>(channels);
                const size_t d = (static_cast<size_t>(y) * static_cast<size_t>(out_w) + static_cast<size_t>(x)) *
                                 static_cast<size_t>(channels);
                for (int c = 0; c < channels; ++c) {
                    output[d + static_cast<size_t>(c)] = input[s + static_cast<size_t>(c)];
                }
            }
        }
        return {};
    }

    auto process_u8(const uint8_t* input, uint8_t* output, int width, int height, int channels,
                    const std::atomic<bool>& cancel_flag,
                    std::function<void(const ProcessingProgress&)>) -> std::expected<void, EngineError> override {
        const int call = calls_.fetch_add(1, std::memory_order_acq_rel);
        if (cancel_at_call_ >= 0 && call == cancel_at_call_ && cancel_target_ != nullptr) {
            cancel_target_->store(true, std::memory_order_release);
        }
        if (cancel_flag.load(std::memory_order_acquire)) {
            return std::unexpected(EngineError{1, "Processing cancelled"});
        }
        if (delay_ms_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        if (fail_at_call_ >= 0 && call == fail_at_call_) {
            return std::unexpected(EngineError{42, "mock inference gpu lost", transient_gpu_, submit_stalled_});
        }
        const int out_w = width * scale_;
        const int out_h = height * scale_;
        for (int y = 0; y < out_h; ++y) {
            const int sy = y / scale_;
            for (int x = 0; x < out_w; ++x) {
                const int sx = x / scale_;
                const size_t s = (static_cast<size_t>(sy) * static_cast<size_t>(width) + static_cast<size_t>(sx)) *
                                 static_cast<size_t>(channels);
                const size_t d = (static_cast<size_t>(y) * static_cast<size_t>(out_w) + static_cast<size_t>(x)) *
                                 static_cast<size_t>(channels);
                for (int c = 0; c < channels; ++c) {
                    output[d + static_cast<size_t>(c)] = input[s + static_cast<size_t>(c)];
                }
            }
        }
        return {};
    }

    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    DeviceType current_device() const override { return DeviceType::CPU; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "config-mock-x2"; }
    int get_scale_factor() const override { return scale_; }
    int model_input_channels() const override { return 3; }
    int calls() const { return calls_.load(std::memory_order_acquire); }

private:
    int scale_ = 2;
    int delay_ms_ = 0;
    int fail_at_call_ = -1;
    bool transient_gpu_ = false;
    bool submit_stalled_ = false;
    int cancel_at_call_ = -1;
    std::atomic<bool>* cancel_target_ = nullptr;
    std::atomic<int> calls_{0};
};

void test_pipeline_cancellation_and_stage_errors() {
    ProcessingConfig cfg;
    cfg.tile_size = 64;
    cfg.tile_overlap = 8;
    cfg.output_quality = 90;

    TileConfig tile_cfg;
    tile_cfg.tile_size = cfg.tile_size;
    tile_cfg.overlap = cfg.tile_overlap;
    tile_cfg.batch_size = 1;

    // 1. Pre-cancelled flag returns immediately without running inference.
    {
        MockAnimatedDecoder dec(8, 8, 10);
        MockAnimatedEncoder enc;
        ConfigurableMockEngine engine(2);
        std::atomic<bool> cancel{true};
        auto res = detail::run_animated_upscale_pipeline(
            dec, &enc, true, "precancel.webp", engine, cfg, tile_cfg, 3, {}, cancel);
        CHECK(!res.has_value());
        CHECK(engine.calls() == 0);
    }

    // 2. Mid-animation cancellation during inference exits cleanly without hanging.
    {
        std::atomic<bool> cancel{false};
        MockAnimatedDecoder dec(8, 8, 20);
        MockAnimatedEncoder enc(-1, false, /*delay_per_frame_ms=*/5);
        ConfigurableMockEngine engine(2, /*delay_ms=*/5, -1, false, false,
                                      /*cancel_at_call=*/2, &cancel);
        auto res = detail::run_animated_upscale_pipeline(
            dec, &enc, true, "midcancel.webp", engine, cfg, tile_cfg, 3, {}, cancel);
        CHECK(!res.has_value());
        CHECK(engine.calls() < 20);
    }

    // 3. External cancellation while inference is backpressured on a slow encode stage.
    {
        std::atomic<bool> cancel{false};
        MockAnimatedDecoder dec(8, 8, 30);
        MockAnimatedEncoder enc(-1, false, /*delay_per_frame_ms=*/30);
        ConfigurableMockEngine engine(2, /*delay_ms=*/1);
        std::jthread canceller([&cancel] {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            cancel.store(true, std::memory_order_release);
        });
        auto t0 = std::chrono::steady_clock::now();
        auto res = detail::run_animated_upscale_pipeline(
            dec, &enc, true, "extcancel.webp", engine, cfg, tile_cfg, 3, {}, cancel);
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        CHECK(!res.has_value());
        CHECK(elapsed_ms < 500);
    }

    // 3b. Pre-cancelled std::stop_token returns immediately without running inference
    //     (both pipelined multi-frame and synchronous single-frame/static-fallback paths).
    {
        std::atomic<bool> cancel{false};
        std::stop_source stop_src;
        stop_src.request_stop();

        {
            MockAnimatedDecoder dec(8, 8, 10);
            MockAnimatedEncoder enc;
            ConfigurableMockEngine engine(2);
            auto res = detail::run_animated_upscale_pipeline(dec, &enc, true, "precancel_stop_token.webp", engine, cfg,
                                                             tile_cfg, 3, {}, cancel, {}, stop_src.get_token());
            CHECK(!res.has_value());
            CHECK(res.error().message.contains("cancelled"));
            CHECK(engine.calls() == 0);
        }

        {
            MockAnimatedDecoder dec(8, 8, 10);
            ConfigurableMockEngine engine(2);
            auto res =
                detail::run_animated_upscale_pipeline(dec, nullptr, false, "precancel_stop_token_sync.png", engine, cfg,
                                                      tile_cfg, 3, {}, cancel, {}, stop_src.get_token());
            CHECK(!res.has_value());
            CHECK(res.error().message.contains("cancelled"));
            CHECK(engine.calls() == 0);
        }
    }

    // 3c. Mid-run std::stop_source::request_stop() while decode_thread blocks on full
    //     decoded_queue and encode_thread blocks on empty encoded_queue (slow inference).
    {
        std::atomic<bool> cancel{false};
        std::stop_source stop_src;
        MockAnimatedDecoder dec(8, 8, 30);
        MockAnimatedEncoder enc;
        ConfigurableMockEngine engine(2, /*delay_ms=*/40);
        std::jthread canceller([&stop_src] {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            stop_src.request_stop();
        });
        auto t0 = std::chrono::steady_clock::now();
        auto res = detail::run_animated_upscale_pipeline(dec, &enc, true, "stop_token_full_decoded.webp", engine, cfg,
                                                         tile_cfg, 3, {}, cancel, {}, stop_src.get_token());
        auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(!res.has_value());
        CHECK(res.error().message.contains("cancelled"));
        CHECK(engine.calls() < 30);
        CHECK(elapsed_ms < 500);
    }

    // 3d. Mid-run std::stop_source::request_stop() while inference blocks on full
    //     encoded_queue (slow encode) and decode_thread blocks on full decoded_queue.
    {
        std::atomic<bool> cancel{false};
        std::stop_source stop_src;
        MockAnimatedDecoder dec(8, 8, 30);
        MockAnimatedEncoder enc(-1, false, /*delay_per_frame_ms=*/40);
        ConfigurableMockEngine engine(2, /*delay_ms=*/1);
        std::jthread canceller([&stop_src] {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            stop_src.request_stop();
        });
        auto t0 = std::chrono::steady_clock::now();
        auto res = detail::run_animated_upscale_pipeline(dec, &enc, true, "stop_token_full_encoded.webp", engine, cfg,
                                                         tile_cfg, 3, {}, cancel, {}, stop_src.get_token());
        auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(!res.has_value());
        CHECK(res.error().message.contains("cancelled"));
        CHECK(elapsed_ms < 500);
    }

    // 3e. Mid-run std::stop_source::request_stop() while inference blocks on empty
    //     decoded_queue (slow decode) and encode_thread blocks on empty encoded_queue.
    {
        std::atomic<bool> cancel{false};
        std::stop_source stop_src;
        MockAnimatedDecoder dec(8, 8, 30, /*fail_at_frame=*/-1, /*delay_per_frame_ms=*/40);
        MockAnimatedEncoder enc;
        ConfigurableMockEngine engine(2, /*delay_ms=*/1);
        std::jthread canceller([&stop_src] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            stop_src.request_stop();
        });
        auto t0 = std::chrono::steady_clock::now();
        auto res = detail::run_animated_upscale_pipeline(dec, &enc, true, "stop_token_empty_decoded.webp", engine, cfg,
                                                         tile_cfg, 3, {}, cancel, {}, stop_src.get_token());
        auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(!res.has_value());
        CHECK(res.error().message.contains("cancelled"));
        CHECK(elapsed_ms < 500);
    }

    // 4. Decode stage error propagation.
    {
        std::atomic<bool> cancel{false};
        MockAnimatedDecoder dec(8, 8, 10, /*fail_at_frame=*/2);
        MockAnimatedEncoder enc;
        ConfigurableMockEngine engine(2);
        auto res = detail::run_animated_upscale_pipeline(
            dec, &enc, true, "decerr.gif", engine, cfg, tile_cfg, 3, {}, cancel);
        CHECK(!res.has_value());
        CHECK(res.error().code == 77);
        CHECK(res.error().message.contains("mock decode failure"));
    }

    // 5. Inference stage error propagation with structured GPU error fields.
    {
        std::atomic<bool> cancel{false};
        MockAnimatedDecoder dec(8, 8, 10);
        MockAnimatedEncoder enc;
        ConfigurableMockEngine engine(2, 0, /*fail_at_call=*/2,
                                      /*transient_gpu=*/true, /*submit_stalled=*/true);
        auto res = detail::run_animated_upscale_pipeline(
            dec, &enc, true, "infererr.webp", engine, cfg, tile_cfg, 3, {}, cancel);
        CHECK(!res.has_value());
        CHECK(res.error().message.contains("mock inference gpu lost"));
        CHECK(res.error().transient_gpu);
        CHECK(res.error().submit_stalled);
    }

    // 6. Resize stage error propagation on the encode thread.
    {
        std::atomic<bool> cancel{false};
        ProcessingConfig resize_cfg = cfg;
        resize_cfg.output_width = 12;
        MockAnimatedDecoder dec(8, 8, 10);
        MockAnimatedEncoder enc;
        ConfigurableMockEngine engine(2);
        int resize_calls = 0;
        detail::AnimatedResizeFn failing_resize =
            [&resize_calls](const Image& src, int dst_w, int dst_h,
                            ResizeFilter filter) -> std::expected<Image, ImageError> {
            if (resize_calls++ == 1) {
                return std::unexpected(ImageError{88, "mock resize failure"});
            }
            return resize_image(src, dst_w, dst_h, filter);
        };
        auto res = detail::run_animated_upscale_pipeline(
            dec, &enc, true, "resizeerr.gif", engine, resize_cfg, tile_cfg, 3, {}, cancel,
            failing_resize);
        CHECK(!res.has_value());
        CHECK(res.error().code == 88);
        CHECK(res.error().message.contains("mock resize failure"));
    }

    // 7. Encode add_frame error propagation.
    {
        std::atomic<bool> cancel{false};
        MockAnimatedDecoder dec(8, 8, 10);
        MockAnimatedEncoder enc(/*fail_at_frame=*/2, /*fail_finish=*/false);
        ConfigurableMockEngine engine(2);
        auto res = detail::run_animated_upscale_pipeline(
            dec, &enc, true, "encerr.webp", engine, cfg, tile_cfg, 3, {}, cancel);
        CHECK(!res.has_value());
        CHECK(res.error().code == 91);
        CHECK(res.error().message.contains("mock encode add_frame failure"));
    }

    // 8. Encode finish error propagation.
    {
        std::atomic<bool> cancel{false};
        MockAnimatedDecoder dec(8, 8, 4);
        MockAnimatedEncoder enc(/*fail_at_frame=*/-1, /*fail_finish=*/true);
        ConfigurableMockEngine engine(2);
        auto res = detail::run_animated_upscale_pipeline(
            dec, &enc, true, "finerr.webp", engine, cfg, tile_cfg, 3, {}, cancel);
        CHECK(!res.has_value());
        CHECK(res.error().code == 92);
        CHECK(res.error().message.contains("mock encode finish failure"));
    }

    std::println("OK pipeline cancellation & stage error propagation (decode/infer/resize/encode)");
}

void test_pipeline_stage_overlap_and_bounded_inflight() {
    ProcessingConfig cfg;
    cfg.tile_size = 64;
    cfg.tile_overlap = 8;

    TileConfig tile_cfg;
    tile_cfg.tile_size = cfg.tile_size;
    tile_cfg.overlap = cfg.tile_overlap;
    tile_cfg.batch_size = 1;

    constexpr int kFrames = 16;
    std::atomic<int> in_flight{0};
    std::atomic<int> max_in_flight{0};
    std::atomic<bool> cancel{false};

    // Each stage sleeps per frame: decode=8ms, infer=12ms, encode=12ms.
    // Serial runtime would be >= 16 * (8 + 12 + 12) = 512 ms.
    // Overlapped 3-stage pipeline should finish near ~16 * 12 + 20 = ~212 ms.
    MockAnimatedDecoder dec(8, 8, kFrames, -1, /*delay_per_frame_ms=*/8, &in_flight, &max_in_flight);
    MockAnimatedEncoder enc(-1, false, /*delay_per_frame_ms=*/12, &in_flight);
    ConfigurableMockEngine engine(2, /*delay_ms=*/12);

    auto t0 = std::chrono::steady_clock::now();
    auto res = detail::run_animated_upscale_pipeline(
        dec, &enc, true, "overlap.webp", engine, cfg, tile_cfg, 3, {}, cancel);
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();

    CHECK(res.has_value());
    CHECK(res->frame_count == kFrames);
    CHECK(enc.observed_tags().size() == static_cast<size_t>(kFrames));
    for (int i = 0; i < kFrames; ++i) {
        const uint8_t exp_tag = static_cast<uint8_t>((i * 17 + 10) & 0xFF);
        CHECK(enc.observed_tags()[static_cast<size_t>(i)] == exp_tag);
        CHECK(enc.observed_delays()[static_cast<size_t>(i)] == 40 + i * 5);
    }
    // Bounded queue window: max decoded + infer + encoded + active stages must
    // stay well below total frame count (3 decoded + 3 encoded + up to 3 active <= 9).
    CHECK(max_in_flight.load(std::memory_order_acquire) <= 9);
    // Strict overlap check: significantly faster than the 512 ms serial sum.
    CHECK(elapsed_ms < 380);

    std::println("OK pipeline stage overlap ({} ms vs >=512 ms serial) & bounded in-flight (max={}/{})",
                 elapsed_ms, max_in_flight.load(), kFrames);
}

// Reference linear scan matching the baseline weighted squared RGB distance.
auto reference_nearest_palette_index(const uint8_t* palette_rgb, int palette_size,
                                     uint8_t r, uint8_t g, uint8_t b) -> uint8_t {
    int best = 0;
    int best_dist = std::numeric_limits<int>::max();
    for (int i = 0; i < palette_size; ++i) {
        const int dr = static_cast<int>(r) - static_cast<int>(palette_rgb[static_cast<size_t>(i) * 3u + 0u]);
        const int dg = static_cast<int>(g) - static_cast<int>(palette_rgb[static_cast<size_t>(i) * 3u + 1u]);
        const int db = static_cast<int>(b) - static_cast<int>(palette_rgb[static_cast<size_t>(i) * 3u + 2u]);
        const int dist = dr * dr * 2 + dg * dg * 4 + db * db;
        if (dist < best_dist) {
            best_dist = dist;
            best = i;
            if (dist == 0) {
                break;
            }
        }
    }
    return static_cast<uint8_t>(best);
}

void test_gif_palette_kd_tree_parity() {
    auto verify_palette = [](const std::vector<uint8_t>& pal, int pal_size) {
        detail::GifPaletteKdTree tree;
        tree.build(pal.data(), pal_size);

        // Exhaustively verify all 32,768 RGB555 query points (r<<3, g<<3, b<<3).
        for (int r5 = 0; r5 < 32; ++r5) {
            for (int g5 = 0; g5 < 32; ++g5) {
                for (int b5 = 0; b5 < 32; ++b5) {
                    const uint8_t r = static_cast<uint8_t>(r5 << 3);
                    const uint8_t g = static_cast<uint8_t>(g5 << 3);
                    const uint8_t b = static_cast<uint8_t>(b5 << 3);
                    const uint8_t expected = reference_nearest_palette_index(pal.data(), pal_size, r, g, b);
                    const uint8_t actual = tree.nearest(r, g, b);
                    CHECK(actual == expected);
                }
            }
        }
        // Also verify representative off-grid 8-bit RGB queries including exact corners.
        for (int r = 0; r <= 255; r += 51) {
            for (int g = 0; g <= 255; g += 51) {
                for (int b = 0; b <= 255; b += 51) {
                    const uint8_t expected = reference_nearest_palette_index(
                        pal.data(), pal_size, static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b));
                    const uint8_t actual = tree.nearest(
                        static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b));
                    CHECK(actual == expected);
                }
            }
        }
    };

    // Edge sizes: 1, 2, 17, 255, 256 with deterministic pseudo-random RGB entries.
    for (int pal_size : {1, 2, 17, 255, 256}) {
        std::vector<uint8_t> pal(static_cast<size_t>(pal_size) * 3u, 0u);
        uint32_t state = 0x12345678u + static_cast<uint32_t>(pal_size) * 997u;
        for (size_t i = 0; i < pal.size(); ++i) {
            state = state * 1664525u + 1013904223u;
            pal[i] = static_cast<uint8_t>((state >> 24) & 0xFFu);
        }
        verify_palette(pal, pal_size);
    }

    // Duplicate colors and exact equidistant tie-breaking (smaller index must win).
    {
        std::vector<uint8_t> tie_pal = {
            100, 100, 100,  // idx 0
            100, 100, 100,  // idx 1 (duplicate of 0)
            108, 100, 100,  // idx 2 (equidistant with idx 0 at r=104)
            100, 108, 100,  // idx 3
            100, 100, 108,  // idx 4
            92,  100, 100,  // idx 5
        };
        verify_palette(tie_pal, 6);
    }

    std::println("OK gif palette k-d tree exact nearest-index parity");
}

struct GifFrameDescriptorInfo {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
    int lct_entries = 0;
    uint8_t disposal = 0;
    bool has_transparency = false;
};

auto parse_gif_frame_descriptors(std::span<const uint8_t> data) -> std::vector<GifFrameDescriptorInfo> {
    std::vector<GifFrameDescriptorInfo> out;
    if (data.size() < 13u) {
        return out;
    }
    auto rd16 = [&](size_t off) -> int {
        return static_cast<int>(static_cast<unsigned>(data[off]) |
                                (static_cast<unsigned>(data[off + 1u]) << 8));
    };
    auto skip_sb = [&](size_t& p) -> bool {
        while (p < data.size()) {
            const uint8_t len = data[p++];
            if (len == 0u) return true;
            if (static_cast<size_t>(len) > data.size() - p) return false;
            p += len;
        }
        return false;
    };

    size_t pos = 13u;
    if ((data[10] & 0x80u) != 0u) {
        pos += (size_t{1} << ((data[10] & 0x07u) + 1u)) * 3u;
    }
    uint8_t cur_disposal = 0u;
    bool cur_trans = false;
    while (pos < data.size()) {
        const uint8_t b = data[pos++];
        if (b == 0x3Bu) break;
        if (b == 0x21u) {
            if (pos >= data.size()) break;
            const uint8_t label = data[pos++];
            if (label == 0xF9u && pos + 5u <= data.size() && data[pos] == 4u) {
                cur_disposal = static_cast<uint8_t>((data[pos + 1u] >> 2) & 0x07u);
                cur_trans = (data[pos + 1u] & 0x01u) != 0u;
            }
            if (!skip_sb(pos)) break;
        } else if (b == 0x2Cu) {
            if (pos + 9u > data.size()) break;
            GifFrameDescriptorInfo info;
            info.left = rd16(pos);
            info.top = rd16(pos + 2u);
            info.width = rd16(pos + 4u);
            info.height = rd16(pos + 6u);
            const uint8_t packed = data[pos + 8u];
            pos += 9u;
            if ((packed & 0x80u) != 0u) {
                info.lct_entries = static_cast<int>(size_t{1} << ((packed & 0x07u) + 1u));
                pos += static_cast<size_t>(info.lct_entries) * 3u;
            }
            info.disposal = cur_disposal;
            info.has_transparency = cur_trans;
            out.push_back(info);
            if (pos >= data.size()) break;
            ++pos;  // min_code_size
            if (!skip_sb(pos)) break;
            cur_disposal = 0u;
            cur_trans = false;
        }
    }
    return out;
}

void test_gif_delta_crop_and_disposal_roundtrip() {
    auto px3 = [](const Image& img, int x, int y) -> std::array<uint8_t, 3> {
        const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(img.width()) + static_cast<size_t>(x)) * 3u;
        return {img.data()[i], img.data()[i + 1], img.data()[i + 2]};
    };
    auto px4 = [](const Image& img, int x, int y) -> std::array<uint8_t, 4> {
        const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(img.width()) + static_cast<size_t>(x)) * 4u;
        return {img.data()[i], img.data()[i + 1], img.data()[i + 2], img.data()[i + 3]};
    };
    auto paint_rect = [](Image& img, int rx, int ry, int rw, int rh,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255u) {
        const int ch = img.channels();
        for (int y = ry; y < ry + rh; ++y) {
            for (int x = rx; x < rx + rw; ++x) {
                const size_t i =
                    (static_cast<size_t>(y) * static_cast<size_t>(img.width()) + static_cast<size_t>(x)) *
                    static_cast<size_t>(ch);
                img.data()[i + 0] = r;
                img.data()[i + 1] = g;
                img.data()[i + 2] = b;
                if (ch == 4) {
                    img.data()[i + 3] = a;
                }
            }
        }
    };

    // 1. Static background + moving sub-region (opaque RGB)
    {
        constexpr int W = 64;
        constexpr int H = 48;
        AnimatedImage anim;
        anim.width = W;
        anim.height = H;
        anim.loop_count = 0;

        for (int f = 0; f < 4; ++f) {
            Image frame = make_solid_frame(W, H, 3, 25, 50, 90);
            paint_rect(frame, 8 + f * 6, 10 + f * 4, 8, 8, 230, 40, 40);
            anim.frames.push_back({std::move(frame), 50 + f * 20});
        }

        auto encoded = save_animated_to_memory(anim, "gif");
        CHECK(encoded.has_value());

        const auto descs = parse_gif_frame_descriptors(*encoded);
        CHECK(descs.size() == 4u);
        // Frame 0 is full canvas; frames 1..3 must be delta-cropped sub-frames with compact LCT.
        CHECK(descs[0].width == W && descs[0].height == H);
        for (size_t f = 1; f < descs.size(); ++f) {
            CHECK(descs[f].width < W && descs[f].height < H);
            CHECK(descs[f].lct_entries <= 4);
            CHECK(descs[f].disposal == 1u);
        }

        auto decoded = load_animated_from_memory("gif", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->frames.size() == 4u);
        for (int f = 0; f < 4; ++f) {
            const auto& img = decoded->frames[static_cast<size_t>(f)].image;
            CHECK(img.channels() == 3);
            // Static corner stays background color.
            CHECK((px3(img, 0, 0) == std::array<uint8_t, 3>{25, 50, 90}));
            // Current sprite position is red.
            CHECK((px3(img, 10 + f * 6, 12 + f * 4) == std::array<uint8_t, 3>{230, 40, 40}));
            // Previous sprite position (if non-overlapping) restored to background.
            if (f >= 2) {
                CHECK((px3(img, 8, 10) == std::array<uint8_t, 3>{25, 50, 90}));
            }
        }
    }

    // 2. Identical consecutive frames (opaque RGB): preserves frame count, delays, has_alpha=false, 1x1 delta
    {
        AnimatedImage anim;
        anim.width = 32;
        anim.height = 24;
        anim.loop_count = 1;
        const std::array<int, 4> delays = {40, 80, 120, 160};
        for (int d : delays) {
            anim.frames.push_back({make_solid_frame(32, 24, 3, 100, 150, 200), d});
        }

        auto encoded = save_animated_to_memory(anim, "gif");
        CHECK(encoded.has_value());
        const auto info = probe_animation("gif", *encoded);
        CHECK(info.frame_count == 4);
        CHECK(!info.has_alpha);

        const auto descs = parse_gif_frame_descriptors(*encoded);
        CHECK(descs.size() == 4u);
        for (size_t f = 1; f < 4u; ++f) {
            CHECK(descs[f].width == 1 && descs[f].height == 1);
            CHECK(descs[f].lct_entries == 2);
        }

        auto decoded = load_animated_from_memory("gif", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->frames.size() == 4u);
        for (size_t f = 0; f < 4u; ++f) {
            CHECK(decoded->frames[f].delay_ms == delays[f]);
            CHECK(decoded->frames[f].image.channels() == 3);
            CHECK((px3(decoded->frames[f].image, 0, 0) == std::array<uint8_t, 3>{100, 150, 200}));
            CHECK((px3(decoded->frames[f].image, 16, 12) == std::array<uint8_t, 3>{100, 150, 200}));
        }
    }

    // 3. Opaque-to-transparent transitions: moving sprite on transparent background
    {
        constexpr int W = 32;
        constexpr int H = 32;
        AnimatedImage anim;
        anim.width = W;
        anim.height = H;
        anim.loop_count = 0;

        // Frame 0: sprite at (2, 2, 8, 8)
        Image f0 = make_solid_frame(W, H, 4, 0, 0, 0, 0);
        paint_rect(f0, 2, 2, 8, 8, 250, 30, 30, 255);
        anim.frames.push_back({std::move(f0), 60});

        // Frame 1: sprite moves to (18, 18, 8, 8) -> old (2, 2, 8, 8) becomes transparent
        Image f1 = make_solid_frame(W, H, 4, 0, 0, 0, 0);
        paint_rect(f1, 18, 18, 8, 8, 30, 240, 30, 255);
        anim.frames.push_back({std::move(f1), 70});

        // Frame 2: identical to Frame 1
        Image f2 = make_solid_frame(W, H, 4, 0, 0, 0, 0);
        paint_rect(f2, 18, 18, 8, 8, 30, 240, 30, 255);
        anim.frames.push_back({std::move(f2), 80});

        // Frame 3: completely transparent canvas
        Image f3 = make_solid_frame(W, H, 4, 0, 0, 0, 0);
        anim.frames.push_back({std::move(f3), 90});

        auto encoded = save_animated_to_memory(anim, "gif");
        CHECK(encoded.has_value());

        const auto descs = parse_gif_frame_descriptors(*encoded);
        CHECK(descs.size() == 4u);
        // Frame 0 must have been patched to disposal=2 when Frame 1 cleared (2,2,8,8).
        CHECK(descs[0].disposal == 2u);

        auto decoded = load_animated_from_memory("gif", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->frames.size() == 4u);

        // Frame 0: (4,4) red opaque, (20,20) transparent
        CHECK((px4(decoded->frames[0].image, 4, 4) == std::array<uint8_t, 4>{250, 30, 30, 255}));
        CHECK(px4(decoded->frames[0].image, 20, 20)[3] == 0);
        // Frame 1: (4,4) cleared to transparent, (20,20) green opaque
        CHECK(px4(decoded->frames[1].image, 4, 4)[3] == 0);
        CHECK((px4(decoded->frames[1].image, 20, 20) == std::array<uint8_t, 4>{30, 240, 30, 255}));
        // Frame 2: identical to Frame 1
        CHECK(px4(decoded->frames[2].image, 4, 4)[3] == 0);
        CHECK((px4(decoded->frames[2].image, 20, 20) == std::array<uint8_t, 4>{30, 240, 30, 255}));
        // Frame 3: all transparent
        CHECK(px4(decoded->frames[3].image, 4, 4)[3] == 0);
        CHECK(px4(decoded->frames[3].image, 20, 20)[3] == 0);
    }

    // 4. Opaque-to-transparent OUTSIDE previous delta sub-frame + opaque-to-alpha first transition
    {
        constexpr int W = 24;
        constexpr int H = 24;
        AnimatedImage anim;
        anim.width = W;
        anim.height = H;
        anim.loop_count = 0;

        // Frame 0: completely opaque red
        anim.frames.push_back({make_solid_frame(W, H, 4, 200, 40, 40, 255), 50});

        // Frame 1: small green delta at (14, 14, 6, 6), rest stays opaque red
        Image f1 = make_solid_frame(W, H, 4, 200, 40, 40, 255);
        paint_rect(f1, 14, 14, 6, 6, 40, 200, 40, 255);
        anim.frames.push_back({std::move(f1), 60});

        // Frame 2: pixel region (2, 2, 4, 4) — OUTSIDE Frame 1's (14,14,6,6) delta — becomes transparent!
        Image f2 = make_solid_frame(W, H, 4, 200, 40, 40, 255);
        paint_rect(f2, 14, 14, 6, 6, 40, 200, 40, 255);
        paint_rect(f2, 2, 2, 4, 4, 0, 0, 0, 0);
        anim.frames.push_back({std::move(f2), 70});

        auto encoded = save_animated_to_memory(anim, "gif");
        CHECK(encoded.has_value());

        auto decoded = load_animated_from_memory("gif", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->frames.size() == 3u);
        CHECK(decoded->frames[0].image.channels() == 4);
        CHECK((px4(decoded->frames[0].image, 3, 3) == std::array<uint8_t, 4>{200, 40, 40, 255}));
        CHECK((px4(decoded->frames[1].image, 3, 3) == std::array<uint8_t, 4>{200, 40, 40, 255}));
        CHECK((px4(decoded->frames[1].image, 16, 16) == std::array<uint8_t, 4>{40, 200, 40, 255}));
        CHECK(px4(decoded->frames[2].image, 3, 3)[3] == 0);
        CHECK((px4(decoded->frames[2].image, 16, 16) == std::array<uint8_t, 4>{40, 200, 40, 255}));
        CHECK((px4(decoded->frames[2].image, 0, 0) == std::array<uint8_t, 4>{200, 40, 40, 255}));
    }

    std::println("OK gif delta-crop, compact LCT, identical frames, & alpha disposal roundtrip");
}

void run_gif_1080p_benchmark() {
    constexpr int W = 1920;
    constexpr int H = 1080;
    constexpr int kFrames = 100;

    Image bg(W, H, 3);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 3u;
            bg.data()[i + 0] = static_cast<uint8_t>((x * 255) / W);
            bg.data()[i + 1] = static_cast<uint8_t>((y * 255) / H);
            bg.data()[i + 2] = static_cast<uint8_t>(((x + y) * 127) / (W + H));
        }
    }

    Image frame(W, H, 3);
    auto enc_res = AnimatedEncoder::open("gif", W, H, 0);
    CHECK(enc_res.has_value());
    auto& enc = *enc_res.value();

    const auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < kFrames; ++f) {
        std::copy_n(bg.data(), bg.size(), frame.data());
        const int sx = 100 + (f * 14) % (W - 400);
        const int sy = 100 + (f * 7) % (H - 400);
        constexpr int sz = 240;
        for (int y = sy; y < sy + sz; ++y) {
            for (int x = sx; x < sx + sz; ++x) {
                const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 3u;
                const int lx = x - sx;
                const int ly = y - sy;
                frame.data()[i + 0] = static_cast<uint8_t>((lx * 255 / sz + f * 7) & 255);
                frame.data()[i + 1] = static_cast<uint8_t>((ly * 255 / sz + f * 13) & 255);
                frame.data()[i + 2] = static_cast<uint8_t>(((lx ^ ly) + f * 19) & 255);
            }
        }
        auto r = enc.add_frame(frame, 40);
        CHECK(r.has_value());
    }
    auto out = enc.finish();
    const auto t1 = std::chrono::steady_clock::now();
    CHECK(out.has_value());
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::println("BENCH gif 100x1080p: {:.2f} ms ({:.2f} ms/frame), {} bytes",
                 ms, ms / static_cast<double>(kFrames), out->size());
}

}  // namespace

int main(int argc, char** argv) {
    bool run_bench = (std::getenv("UPIX_GIF_BENCH") != nullptr);
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bench") == 0) {
            run_bench = true;
        }
    }

    test_gif_header_probing();
    test_gif_disposal_and_subframes();
    test_static_and_animated_gif_roundtrip();
    test_gif_palette_kd_tree_parity();
    test_gif_delta_crop_and_disposal_roundtrip();
    test_animated_webp_roundtrip_and_single_frame_load();
    test_corrupt_and_budget_limits();
    test_frame_sequence_upscale_pipeline();
    test_webp_allow_mixed_disabled_by_default();
    test_multiframe_strict_ordering_and_metadata();
    test_pipeline_cancellation_and_stage_errors();
    test_pipeline_stage_overlap_and_bounded_inflight();
    if (run_bench) {
        run_gif_1080p_benchmark();
    }
    std::println("test_animated_codecs: all OK");
    return 0;
}
