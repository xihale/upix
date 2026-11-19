// GUI texture budget: CPU-side resampling must bound the RGBA buffer that
// reaches the GPU, and must never materialize a full-resolution RGBA copy of a
// 4x SR output (192 MP => 768 MB as RGBA) just to fill a viewport-sized image.
#include "app/image_scale.hpp"

#include <cstdlib>
#include <cstdint>
#include <print>
#include <string>
#include <unordered_set>
#include <utility>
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

// Solid-fill producer so subsampling/interpolation results are predictable.
std::vector<std::uint8_t> solid(int w, int h, int ch, std::uint8_t value) {
    return std::vector<std::uint8_t>(
        static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * static_cast<std::size_t>(ch),
        value);
}

int roundToInt(double v) { return static_cast<int>(v + (v < 0 ? -0.5 : 0.5)); }

} // namespace

int main() {
    using namespace upix::app;

    // ---- 1. fitWithin: cap the longest edge, preserve aspect, never upscale.
    {
        const auto a = fitWithin(8000, 6000, kStageTextureMaxDim);
        CHECK(a.first == 2048);
        CHECK(a.second == 1536);

        const auto b = fitWithin(640, 427, kStageTextureMaxDim);
        CHECK(b.first == 640);
        CHECK(b.second == 427);

        const auto c = fitWithin(1000, 200, 256);
        CHECK(c.first == 256);
        CHECK(roundToInt(200.0 * 256.0 / 1000.0) == c.second);

        const auto d = fitWithin(200, 1000, 256);
        CHECK(d.second == 256);
        CHECK(roundToInt(200.0 * 256.0 / 1000.0) == d.first);

        CHECK(fitWithin(0, 100, 256).first == 0);
        CHECK(fitWithin(100, 100, 0).first == 0);
        CHECK(fitWithin(-4, 10, 256).second == 0);
    }

    // ---- 2. Texture budget contract for a 12 MP input at 4x (8192x6144).
    {
        CHECK(kStageTextureMaxDim <= 2048);
        CHECK(kThumbTextureMaxDim <= 128);
        CHECK(kMaxTextureDim >= kStageTextureMaxDim);

        const auto dims = fitWithin(8192, 6144, kStageTextureMaxDim);
        const long long texPixels = static_cast<long long>(dims.first) * dims.second;
        // VRAM: one R8G8B8A8 image, capped well under the 50 MB a 4096x3072
        // texture would take (and far under the 768 MB full-RGBA upload).
        CHECK(texPixels * 4 <= 16LL * 1024 * 1024);
        const long long srcPixels = 8192LL * 6144;
        CHECK(texPixels * 16 <= srcPixels);
    }

    // ---- 3. toRgbaCapped: output is bounded, decodes straight to RGBA.
    {
        constexpr int W = 4000, H = 3000;  // 12 MP source, 36 MB as RGB
        auto src = solid(W, H, 3, 0);
        // Horizontal gradient so bilinear sampling lands on predictable values.
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                std::uint8_t* px =
                    &src[(static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 3];
                px[0] = static_cast<std::uint8_t>(x * 255 / (W - 1));
                px[1] = static_cast<std::uint8_t>(y * 255 / (H - 1));
                px[2] = 7;
            }
        }
        const RgbaImage out = toRgbaCapped(src.data(), W, H, 3, kStageTextureMaxDim);
        CHECK(out.width == 2048);
        CHECK(out.height == 1536);
        CHECK(out.pixels.size() ==
              static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4);
        // No full-resolution RGBA intermediate: the buffer handed to the
        // uploader is bounded by the cap, not by the source (48 MB here).
        CHECK(out.pixels.size() < static_cast<std::size_t>(W) * H * 4 / 2);
        CHECK(out.valid());

        // Corners keep the source colors; alpha is opaque.
        auto pixel = [&](int x, int y, int c) {
            return out.pixels[(static_cast<std::size_t>(y) * static_cast<std::size_t>(out.width) +
                               static_cast<std::size_t>(x)) *
                                  4 +
                              static_cast<std::size_t>(c)];
        };
        CHECK(pixel(0, 0, 2) == 7);
        CHECK(pixel(out.width - 1, out.height - 1, 2) == 7);
        CHECK(pixel(0, 0, 0) <= 2);
        CHECK(pixel(out.width - 1, out.height - 1, 0) >= 253);
        CHECK(pixel(0, 0, 1) <= 2);
        CHECK(pixel(out.width - 1, out.height - 1, 1) >= 253);
        for (int y = 0; y < out.height; y += 97) {
            for (int x = 0; x < out.width; x += 89) {
                CHECK(pixel(x, y, 3) == 255);
            }
        }
    }

    // ---- 4. Solid colors survive the resample exactly (no tinting).
    {
        auto src = solid(64, 48, 3, 0);
        for (std::size_t i = 0; i < src.size(); i += 3) {
            src[i + 0] = 10;
            src[i + 1] = 200;
            src[i + 2] = 30;
        }
        const RgbaImage out = toRgbaCapped(src.data(), 64, 48, 3, 16);
        CHECK(out.width == 16);
        CHECK(out.height == 12);
        for (std::size_t i = 0; i < out.pixels.size(); i += 4) {
            CHECK(out.pixels[i + 0] == 10);
            CHECK(out.pixels[i + 1] == 200);
            CHECK(out.pixels[i + 2] == 30);
            CHECK(out.pixels[i + 3] == 255);
        }
    }

    // ---- 5. Within-budget sources are converted 1:1, not resampled.
    {
        std::vector<std::uint8_t> src = {
            1, 2, 3, 4, 5, 6, 7, 8,
            9, 10, 11, 12, 13, 14, 15, 16,
        };
        const RgbaImage out = toRgbaCapped(src.data(), 2, 2, 4, 512);
        CHECK(out.width == 2);
        CHECK(out.height == 2);
        CHECK(out.pixels.size() == 16);
        for (std::size_t i = 0; i < src.size(); ++i) CHECK(out.pixels[i] == src[i]);
    }

    // ---- 6. Grayscale and alpha handling.
    {
        auto gray = solid(32, 32, 1, 128);
        const RgbaImage g = toRgbaCapped(gray.data(), 32, 32, 1, 8);
        CHECK(g.width == 8);
        CHECK(g.height == 8);
        CHECK(g.pixels.size() == 8 * 8 * 4);
        for (std::size_t i = 0; i < g.pixels.size(); i += 4) {
            CHECK(g.pixels[i + 0] == 128);
            CHECK(g.pixels[i + 1] == 128);
            CHECK(g.pixels[i + 2] == 128);
            CHECK(g.pixels[i + 3] == 255);
        }

        std::vector<std::uint8_t> rgba = {
            9, 9, 9, 10,  9, 9, 9, 20,
            9, 9, 9, 30,  9, 9, 9, 40,
        };
        const RgbaImage a = toRgbaCapped(rgba.data(), 2, 2, 4, 1);
        CHECK(a.width == 1);
        CHECK(a.height == 1);
        CHECK(a.pixels[3] >= 24 && a.pixels[3] <= 26);
    }

    // ---- 7. Degenerate inputs produce an empty buffer, never a bogus upload.
    {
        auto src = solid(4, 4, 3, 0);
        CHECK(!toRgbaCapped(nullptr, 4, 4, 3, 64).valid());
        CHECK(!toRgbaCapped(src.data(), 0, 4, 3, 64).valid());
        CHECK(!toRgbaCapped(src.data(), 4, 0, 3, 64).valid());
        CHECK(!toRgbaCapped(src.data(), 4, 4, 0, 64).valid());
        CHECK(!toRgbaCapped(src.data(), 4, 4, 5, 64).valid());
        CHECK(!toRgbaCapped(src.data(), 4, 4, 3, 0).valid());
    }

    // ---- 8. downscaleRgba caps in place and keeps colors for already-RGBA data
    //         (synthetic fixture stages still go through this path).
    {
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(4000) * 3000 * 4);
        for (std::size_t i = 0; i < rgba.size(); i += 4) {
            rgba[i + 0] = 21;
            rgba[i + 1] = 22;
            rgba[i + 2] = 23;
            rgba[i + 3] = 24;
        }
        int w = 4000, h = 3000;
        downscaleRgba(rgba, w, h, kStageTextureMaxDim);
        CHECK(w == 2048);
        CHECK(h == 1536);
        CHECK(rgba.size() == static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
        for (std::size_t i = 0; i < rgba.size(); i += 4) {
            CHECK(rgba[i + 0] == 21);
            CHECK(rgba[i + 1] == 22);
            CHECK(rgba[i + 2] == 23);
            CHECK(rgba[i + 3] == 24);
        }

        // Under the cap: untouched (no reallocation / no quality loss).
        std::vector<std::uint8_t> small = solid(32, 16, 4, 99);
        int sw = 32, sh = 16;
        downscaleRgba(small, sw, sh, kStageTextureMaxDim);
        CHECK(sw == 32);
        CHECK(sh == 16);
        CHECK(small.size() == 32u * 16u * 4u);
    }

    // ---- 9. Failed texture loads are remembered so a corrupt/huge file is not
    //         re-decoded at frame rate (bounded bookkeeping, no unbounded set).
    {
        std::unordered_set<std::string> failed;
        CHECK(texturePathPending(failed, "/tmp/a.png"));
        noteTextureFailure(failed, "/tmp/a.png");
        CHECK(!texturePathPending(failed, "/tmp/a.png"));
        CHECK(texturePathPending(failed, "/tmp/b.png"));
        // Empty path is never pending (nothing to load).
        CHECK(!texturePathPending(failed, ""));
        noteTextureFailure(failed, "");
        CHECK(failed.size() == 1);

        for (int i = 0; i < 200; ++i) {
            noteTextureFailure(failed, "/tmp/f" + std::to_string(i), 8);
        }
        CHECK(failed.size() <= 8);
        CHECK(!texturePathPending(failed, "/tmp/f199"));
    }

    std::println("test_gui_image_scale: PASS");
    return 0;
}
