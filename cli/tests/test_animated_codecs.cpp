// Animated GIF & WebP codec, header probing, cross-format conversion, error
// handling, pixel budget enforcement, and frame-sequence upscaling tests.
// Built as `test_animated_codecs`.
#include "core/animated_upscale.hpp"
#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/tile_processor.hpp"
#include "utils/animated_image.hpp"
#include "utils/image.hpp"
#include "utils/sr_marker.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <print>
#include <string>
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

}  // namespace

int main() {
    test_gif_header_probing();
    test_gif_disposal_and_subframes();
    test_static_and_animated_gif_roundtrip();
    test_animated_webp_roundtrip_and_single_frame_load();
    test_corrupt_and_budget_limits();
    test_frame_sequence_upscale_pipeline();
    std::println("test_animated_codecs: all OK");
    return 0;
}
