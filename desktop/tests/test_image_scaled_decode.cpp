// Scaled decode (utils/image): decoding at most `max_dim` on the longest edge.
//
// The GUI thumbnail/stage paths only ever upload a capped texture
// (kThumbTextureMaxDim / kStageTextureMaxDim), so decoding a 12-50 MP source
// at full size first is pure wasted RAM and CPU: libjpeg can emit 1/2, 1/4 or
// 1/8 of the DCT coefficients at decode time, and the remaining formats fall
// back to a box-averaged downsample after a normal decode.
//
// Content assertions use a 4-quadrant color chart (each quadrant a solid
// primary color) and sample the quadrant centers, so JPEG chroma subsampling
// blur at the quadrant borders never affects the expectation. Tolerance is
// stated per check.
#include "app/texture_decode.hpp"
#include "utils/image.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <print>
#include <string>
#include <vector>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::println(stderr, "CHECK failed ({}:{}): {}", __FILE__, __LINE__,    \
                         #expr);                                                    \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

namespace {

void fillQuadrants(upix::Image& img) {
    // TL red, TR green, BL blue, BR white — maximally distinguishable in every
    // format and unaffected by lossy chroma subsampling except at the seams.
    const int w = img.width();
    const int h = img.height();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const bool right = x >= w / 2;
            const bool bottom = y >= h / 2;
            const bool left = !right;
            const bool top = !bottom;
            // TL red, TR green, BL blue, BR white.
            uint8_t r = (left == top) ? 255 : 0;
            uint8_t g = right ? 255 : 0;
            uint8_t b = bottom ? 255 : 0;
            uint8_t* px = img.data() +
                          (static_cast<size_t>(y) * static_cast<size_t>(w) +
                           static_cast<size_t>(x)) *
                              static_cast<size_t>(img.channels());
            px[0] = r;
            px[1] = g;
            px[2] = b;
        }
    }
}

struct Rgb {
    int r, g, b;
};

Rgb sampleCenter(const upix::Image& img, int cx, int cy) {
    // 3x3 average around (cx, cy) — robust against resampling ringing.
    long acc[3] = {0, 0, 0};
    int n = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            int x = std::clamp(cx + dx, 0, img.width() - 1);
            int y = std::clamp(cy + dy, 0, img.height() - 1);
            const uint8_t* px = img.data() +
                                (static_cast<size_t>(y) * static_cast<size_t>(img.width()) +
                                 static_cast<size_t>(x)) *
                                    static_cast<size_t>(img.channels());
            for (int k = 0; k < 3; ++k) acc[k] += px[k];
            ++n;
        }
    }
    return Rgb{static_cast<int>(acc[0] / n), static_cast<int>(acc[1] / n),
               static_cast<int>(acc[2] / n)};
}

// Quadrant centers of a w x h image, in TL/TR/BL/BR order.
void checkQuadrants(const upix::Image& img, int tolerance, const char* what) {
    const int w = img.width();
    const int h = img.height();
    const Rgb tl = sampleCenter(img, w / 4, h / 4);
    const Rgb tr = sampleCenter(img, w * 3 / 4, h / 4);
    const Rgb bl = sampleCenter(img, w / 4, h * 3 / 4);
    const Rgb br = sampleCenter(img, w * 3 / 4, h * 3 / 4);
    const auto near = [&](const Rgb& got, const Rgb& want, const char* cell) {
        const bool ok = std::abs(got.r - want.r) <= tolerance &&
                        std::abs(got.g - want.g) <= tolerance &&
                        std::abs(got.b - want.b) <= tolerance;
        if (!ok) {
            std::println(stderr,
                         "{}: {} quadrant got ({},{},{}) want ({},{},{}) tol={}",
                         what, cell, got.r, got.g, got.b, want.r, want.g, want.b,
                         tolerance);
        }
        CHECK(ok);
    };
    near(tl, Rgb{255, 0, 0}, "TL");
    near(tr, Rgb{0, 255, 0}, "TR");
    near(bl, Rgb{0, 0, 255}, "BL");
    near(br, Rgb{255, 255, 255}, "BR");
}

upix::Image quadrants(int w, int h) {
    upix::Image img(w, h, 3);
    fillQuadrants(img);
    return img;
}

} // namespace

int main() {
    // ---- 1. JPEG: the DCT-domain scale factors do the work (no full decode).
    {
        auto src = quadrants(512, 256);
        auto encoded = src.save_to_memory("jpg", 95);
        CHECK(encoded.has_value());

        // Longest edge 512, target 256 → libjpeg 1/2 → exactly 256x128.
        auto half = upix::Image::load_from_memory_scaled("jpg", *encoded, 256);
        CHECK(half.has_value());
        CHECK(half->width() == 256);
        CHECK(half->height() == 128);
        CHECK(half->channels() == 3);
        CHECK(half->data() != nullptr);
        // JPEG is lossy: 4:2:0 chroma + DCT quantization, so 32/255 per channel
        // is a generous but still meaningful color-chart check.
        checkQuadrants(*half, 32, "jpeg 1/2");

        // Target 128 → 1/4 → 128x64.
        auto quarter = upix::Image::load_from_memory_scaled("jpg", *encoded, 128);
        CHECK(quarter.has_value());
        CHECK(quarter->width() == 128);
        CHECK(quarter->height() == 64);
        checkQuadrants(*quarter, 40, "jpeg 1/4");

        // Target 64 needs 1/8 → 64x32 exactly (libjpeg's coarsest factor).
        auto eighth = upix::Image::load_from_memory_scaled("jpg", *encoded, 64);
        CHECK(eighth.has_value());
        CHECK(eighth->width() == 64);
        CHECK(eighth->height() == 32);

        // A very small target keeps the 1/8 decode and downscales the rest:
        // the result must still respect the cap (and not be empty).
        auto tiny = upix::Image::load_from_memory_scaled("jpg", *encoded, 40);
        CHECK(tiny.has_value());
        CHECK(std::max(tiny->width(), tiny->height()) <= 40);
        CHECK(tiny->width() > 0 && tiny->height() > 0);
    }

    // ---- 2. No upscaling and no-op for in-budget sources.
    {
        auto src = quadrants(512, 256);
        auto encoded = src.save_to_memory("jpg", 90);
        CHECK(encoded.has_value());
        auto same = upix::Image::load_from_memory_scaled("jpg", *encoded, 1024);
        CHECK(same.has_value());
        CHECK(same->width() == 512);
        CHECK(same->height() == 256);

        // max_dim <= 0 means "no cap" — identical to the unscaled decode.
        auto uncapped = upix::Image::load_from_memory_scaled("jpg", *encoded, 0);
        CHECK(uncapped.has_value());
        CHECK(uncapped->width() == 512);
        CHECK(uncapped->height() == 256);
        auto negative = upix::Image::load_from_memory_scaled("jpg", *encoded, -7);
        CHECK(negative.has_value());
        CHECK(negative->width() == 512);
    }

    // ---- 3. PNG: no decoder scaling, so a post-decode box downsample.
    {
        auto src = quadrants(200, 100);
        auto encoded = src.save_to_memory("png", 90);
        CHECK(encoded.has_value());
        auto scaled = upix::Image::load_from_memory_scaled("png", *encoded, 100);
        CHECK(scaled.has_value());
        CHECK(scaled->width() == 100);
        CHECK(scaled->height() == 50);
        // Lossless: the exact chart colors survive the box average (each
        // destination pixel averages inside one quadrant only — 200x100 → 100x50
        // is 2x2 blocks that never straddle the halfway seam at 100/50).
        checkQuadrants(*scaled, 2, "png box");
    }

    // ---- 4. WebP: same post-decode fallback.
    {
        auto src = quadrants(256, 128);
        auto encoded = src.save_to_memory("webp", 95);
        CHECK(encoded.has_value());
        auto scaled = upix::Image::load_from_memory_scaled("webp", *encoded, 64);
        CHECK(scaled.has_value());
        CHECK(std::max(scaled->width(), scaled->height()) <= 64);
        CHECK(scaled->width() == 64);
        CHECK(scaled->height() == 32);
        checkQuadrants(*scaled, 32, "webp box");
    }

    // ---- 5. File path entry point (what the GUI texture loader calls).
    {
        auto src = quadrants(400, 300);
        const std::string path = "test_image_scaled_decode.jpg";
        auto saved = src.save(path, 92);
        CHECK(saved.has_value());
        auto scaled = upix::Image::load_scaled(path, 100);
        std::remove(path.c_str());
        CHECK(scaled.has_value());
        CHECK(std::max(scaled->width(), scaled->height()) <= 100);
        CHECK(scaled->width() == 100);
        CHECK(scaled->height() == 75);
        checkQuadrants(*scaled, 40, "file 1/4");
    }

    // ---- 5b. Channel counts survive the box downsample (1 = gray, 4 = RGBA).
    // Added after the implementation as regression pinning for the box filter's
    // per-channel accumulator, not as a TDD driver.
    {
        upix::Image rgba(120, 60, 4);
        for (int y = 0; y < rgba.height(); ++y) {
            for (int x = 0; x < rgba.width(); ++x) {
                uint8_t* px = rgba.data() +
                              (static_cast<size_t>(y) * static_cast<size_t>(rgba.width()) +
                               static_cast<size_t>(x)) * 4;
                px[0] = 10;
                px[1] = 20;
                px[2] = 30;
                px[3] = static_cast<uint8_t>(x < 60 ? 0 : 255);  // alpha seam
            }
        }
        auto encoded = rgba.save_to_memory("png", 90);
        CHECK(encoded.has_value());
        auto scaled = upix::Image::load_from_memory_scaled("png", *encoded, 30);
        CHECK(scaled.has_value());
        CHECK(scaled->channels() == 4);
        CHECK(scaled->width() == 30);
        CHECK(scaled->height() == 15);
        const uint8_t* left = scaled->data() + (7 * scaled->width() + 3) * 4;
        const uint8_t* right = scaled->data() + (7 * scaled->width() + 25) * 4;
        CHECK(left[0] == 10 && left[1] == 20 && left[2] == 30);
        CHECK(left[3] == 0);      // left half keeps the transparent alpha
        CHECK(right[3] == 255);   // right half keeps the opaque alpha

        upix::Image gray(90, 30, 1);
        for (int y = 0; y < gray.height(); ++y) {
            for (int x = 0; x < gray.width(); ++x) {
                gray.data()[static_cast<size_t>(y) * static_cast<size_t>(gray.width()) +
                            static_cast<size_t>(x)] = 77;
            }
        }
        auto gray_encoded = gray.save_to_memory("png", 90);
        CHECK(gray_encoded.has_value());
        auto gray_scaled =
            upix::Image::load_from_memory_scaled("png", *gray_encoded, 10);
        CHECK(gray_scaled.has_value());
        // libpng expands gray to RGB in this loader; either 1 or 3 channels is
        // fine — what matters is that the value is preserved and the cap holds.
        CHECK(gray_scaled->channels() >= 1 && gray_scaled->channels() <= 4);
        CHECK(gray_scaled->width() == 10);
        CHECK(gray_scaled->height() > 0);
        CHECK(std::max(gray_scaled->width(), gray_scaled->height()) <= 10);
        CHECK(gray_scaled->data()[0] == 77);
    }

    // ---- 6. Corrupt input still reports an error (no crash / no silent empty).
    {
        const std::vector<uint8_t> garbage{'n', 'o', 't', 'a', 'n', 'i', 'm', 'g'};
        auto bad = upix::Image::load_from_memory_scaled("jpg", garbage, 128);
        CHECK(!bad.has_value());
    }

    // ---- 7. Desktop decodeCappedRgba on 16-bit PNG and TIFF (1..4 channels)
    //         at both thumbnail (128) and stage (2048) caps.
    {
        namespace fs = std::filesystem;
        const fs::path tmpDir = fs::temp_directory_path() / "upix-test-decode-capped-16bit";
        std::error_code ec;
        fs::create_directories(tmpDir, ec);

        for (const char* ext : {"png", "tiff"}) {
            for (int ch : {1, 2, 3, 4}) {
                // Solid-color 16-bit image so downscaling preserves exact values.
                upix::Image img16(200, 100, ch, 16);
                const uint16_t vals[4] = {0x8000u, 0x4000u, 0xC000u, 0x2000u};
                for (int y = 0; y < img16.height(); ++y) {
                    for (int x = 0; x < img16.width(); ++x) {
                        uint16_t* px = img16.data16() + (static_cast<size_t>(y) * static_cast<size_t>(img16.width()) +
                                                         static_cast<size_t>(x)) *
                                                            static_cast<size_t>(ch);
                        for (int c = 0; c < ch; ++c) {
                            px[c] = vals[c];
                        }
                    }
                }
                const fs::path filePath = tmpDir / (std::string("sample16_ch") + std::to_string(ch) + "." + ext);
                CHECK(img16.save(filePath).has_value());

                const uint8_t expR = upix::Image::downconvert_u16_to_u8(vals[0]);
                const uint8_t expG = upix::Image::downconvert_u16_to_u8(ch >= 3 ? vals[1] : vals[0]);
                const uint8_t expB = upix::Image::downconvert_u16_to_u8(ch >= 3 ? vals[2] : vals[0]);
                const uint8_t expA = (ch == 4) ? upix::Image::downconvert_u16_to_u8(vals[3])
                                               : (ch == 2 ? upix::Image::downconvert_u16_to_u8(vals[1]) : 255);

                // Thumbnail cap (128)
                auto thumb = upix::app::decodeCappedRgba(filePath.string(), upix::app::kThumbTextureMaxDim);
                CHECK(thumb.valid());
                CHECK(thumb.width == 128 && thumb.height == 64);
                CHECK(thumb.pixels.size() == 128u * 64u * 4u);
                CHECK(thumb.pixels[0] == expR && thumb.pixels[1] == expG && thumb.pixels[2] == expB &&
                      thumb.pixels[3] == expA);

                // Stage cap (2048) — smaller than cap, stays 200x100
                auto stage = upix::app::decodeCappedRgba(filePath.string(), upix::app::kStageTextureMaxDim);
                CHECK(stage.valid());
                CHECK(stage.width == 200 && stage.height == 100);
                CHECK(stage.pixels.size() == 200u * 100u * 4u);
                CHECK(stage.pixels[0] == expR && stage.pixels[1] == expG && stage.pixels[2] == expB &&
                      stage.pixels[3] == expA);
            }
        }

        fs::remove_all(tmpDir, ec);
    }

    std::println("test_image_scaled_decode: all checks passed");
    return 0;
}
