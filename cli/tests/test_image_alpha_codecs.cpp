// WebP/AVIF RGBA decode preservation + in-memory/streaming RGBA->JPEG matte compositing.
// Built as `test_image_alpha_codecs`.
#include "utils/image.hpp"
#include "utils/image_avif.hpp"
#include "utils/image_internal.hpp"
#include "utils/streaming_encoder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <print>
#include <vector>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

auto make_quadrant_rgba(int width, int height) -> Image {
    Image img(width, height, 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t idx =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
            if (x < width / 2 && y < height / 2) {
                // Top-left: fully transparent
                img.data()[idx + 0] = 240;
                img.data()[idx + 1] = 10;
                img.data()[idx + 2] = 10;
                img.data()[idx + 3] = 0;
            } else if (x >= width / 2 && y < height / 2) {
                // Top-right: 50% semi-transparent red-ish
                img.data()[idx + 0] = 200;
                img.data()[idx + 1] = 40;
                img.data()[idx + 2] = 20;
                img.data()[idx + 3] = 128;
            } else if (x < width / 2 && y >= height / 2) {
                // Bottom-left: fully opaque green
                img.data()[idx + 0] = 20;
                img.data()[idx + 1] = 200;
                img.data()[idx + 2] = 40;
                img.data()[idx + 3] = 255;
            } else {
                // Bottom-right: 25% alpha blue
                img.data()[idx + 0] = 30;
                img.data()[idx + 1] = 60;
                img.data()[idx + 2] = 240;
                img.data()[idx + 3] = 64;
            }
        }
    }
    return img;
}

auto blend_channel(uint8_t fg, uint8_t bg, uint8_t alpha) -> int {
    return static_cast<int>((static_cast<unsigned int>(fg) * alpha +
                             static_cast<unsigned int>(bg) * (255u - alpha) + 127u) /
                            255u);
}

void check_pixel_near(const Image& img, int x, int y,
                      std::array<int, 3> expected, int tolerance) {
    CHECK(img.channels() == 3);
    const size_t idx =
        (static_cast<size_t>(y) * static_cast<size_t>(img.width()) + static_cast<size_t>(x)) * 3;
    for (int c = 0; c < 3; ++c) {
        const int actual = img.data()[idx + static_cast<size_t>(c)];
        const int delta = std::abs(actual - expected[static_cast<size_t>(c)]);
        if (delta > tolerance) {
            std::println(stderr, "pixel ({},{}) ch {} expected {} got {} (tol {})",
                         x, y, c, expected[static_cast<size_t>(c)], actual, tolerance);
            std::abort();
        }
    }
}

void test_webp_transparent_and_opaque() {
    // Opaque 3-channel WebP must decode back as 3-channel RGB.
    {
        Image rgb(16, 16, 3);
        for (int i = 0; i < 16 * 16; ++i) {
            rgb.data()[i * 3 + 0] = static_cast<uint8_t>(i);
            rgb.data()[i * 3 + 1] = static_cast<uint8_t>(255 - i);
            rgb.data()[i * 3 + 2] = 100;
        }
        EncoderOptions lossless;
        lossless.webp_lossless = true;
        auto encoded = rgb.save_to_memory("webp", 100, {}, lossless);
        CHECK(encoded.has_value());
        auto decoded = Image::load_from_memory("webp", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->width() == 16);
        CHECK(decoded->height() == 16);
        CHECK(decoded->channels() == 3);
        int max_delta = 0;
        for (size_t i = 0; i < rgb.size(); ++i) {
            max_delta = std::max(
                max_delta,
                std::abs(static_cast<int>(decoded->data()[i]) - static_cast<int>(rgb.data()[i])));
        }
        CHECK(max_delta < 20);
    }

    // Transparent 4-channel WebP (lossless) must decode as 4-channel RGBA with exact alpha.
    {
        Image rgba = make_quadrant_rgba(16, 16);
        EncoderOptions lossless;
        lossless.webp_lossless = true;
        auto encoded = rgba.save_to_memory("webp", 100, {}, lossless);
        CHECK(encoded.has_value());
        auto decoded = Image::load_from_memory("webp", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->width() == 16);
        CHECK(decoded->height() == 16);
        CHECK(decoded->channels() == 4);
        for (int i = 0; i < 16 * 16; ++i) {
            CHECK(decoded->data()[i * 4 + 3] == rgba.data()[i * 4 + 3]);
        }
        // Check interior opaque/semi-transparent quadrant RGB values survive round-trip.
        check_pixel_near(
            [&] {
                Image rgb_view(16, 16, 3);
                for (int i = 0; i < 16 * 16; ++i) {
                    rgb_view.data()[i * 3 + 0] = decoded->data()[i * 4 + 0];
                    rgb_view.data()[i * 3 + 1] = decoded->data()[i * 4 + 1];
                    rgb_view.data()[i * 3 + 2] = decoded->data()[i * 4 + 2];
                }
                return rgb_view;
            }(),
            4, 12, {20, 200, 40}, 8);
    }

    // Transparent 4-channel WebP (lossy) must also decode as 4-channel RGBA.
    {
        Image rgba = make_quadrant_rgba(32, 32);
        auto encoded = rgba.save_to_memory("webp", 90);
        CHECK(encoded.has_value());
        auto decoded = Image::load_from_memory("webp", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->channels() == 4);
        CHECK(decoded->data()[(4 * 32 + 4) * 4 + 3] == 0);
        CHECK(std::abs(static_cast<int>(decoded->data()[(4 * 32 + 24) * 4 + 3]) - 128) <= 2);
        CHECK(decoded->data()[(24 * 32 + 4) * 4 + 3] == 255);
    }

    std::println("OK webp transparent and opaque decode");
}

void test_avif_transparent_and_opaque() {
    EncoderOptions opts;
    opts.avif_speed = 10;
    opts.avif_subsampling = 444;

    // Opaque 3-channel AVIF must decode back as 3-channel RGB.
    {
        Image rgb(16, 16, 3);
        for (int i = 0; i < 16 * 16; ++i) {
            rgb.data()[i * 3 + 0] = 180;
            rgb.data()[i * 3 + 1] = 100;
            rgb.data()[i * 3 + 2] = 60;
        }
        auto encoded = rgb.save_to_memory("avif", 90, {}, opts);
        if (!encoded.has_value()) {
            std::println("SKIP avif alpha tests: {}", encoded.error().message);
            return;
        }
        auto decoded = Image::load_from_memory("avif", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->width() == 16);
        CHECK(decoded->height() == 16);
        CHECK(decoded->channels() == 3);
    }

    // Transparent 4-channel AVIF must decode as 4-channel RGBA with preserved alpha.
    {
        Image rgba = make_quadrant_rgba(32, 32);
        auto encoded = rgba.save_to_memory("avif", 95, {}, opts);
        CHECK(encoded.has_value());
        auto decoded = Image::load_from_memory("avif", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->width() == 32);
        CHECK(decoded->height() == 32);
        CHECK(decoded->channels() == 4);
        CHECK(decoded->data()[(8 * 32 + 8) * 4 + 3] < 10);
        CHECK(std::abs(static_cast<int>(decoded->data()[(8 * 32 + 24) * 4 + 3]) - 128) < 15);
        CHECK(decoded->data()[(24 * 32 + 8) * 4 + 3] > 245);
    }

    std::println("OK avif transparent and opaque decode");
}

void test_jpeg_in_memory_compositing() {
    Image rgba = make_quadrant_rgba(32, 32);

    auto verify_jpeg_matte = [&](const EncoderOptions& opts) {
        EncoderOptions enc_opts = opts;
        enc_opts.jpeg_subsampling = 444;
        auto encoded = detail::save_jpeg_to_memory(rgba, 98, {}, enc_opts);
        CHECK(encoded.has_value());
        auto decoded = Image::load_from_memory("jpg", *encoded);
        CHECK(decoded.has_value());
        CHECK(decoded->width() == 32);
        CHECK(decoded->height() == 32);
        CHECK(decoded->channels() == 3);

        const auto bg = opts.jpeg_matte_rgb;
        // Center of top-left (alpha=0) -> matte color
        check_pixel_near(*decoded, 8, 8, {bg[0], bg[1], bg[2]}, 6);
        // Center of top-right (200, 40, 20, alpha=128) -> blended over matte
        check_pixel_near(*decoded, 24, 8,
                         {blend_channel(200, bg[0], 128),
                          blend_channel(40, bg[1], 128),
                          blend_channel(20, bg[2], 128)},
                         6);
        // Center of bottom-left (20, 200, 40, alpha=255) -> unchanged foreground
        check_pixel_near(*decoded, 8, 24, {20, 200, 40}, 6);
        // Center of bottom-right (30, 60, 240, alpha=64) -> blended over matte
        check_pixel_near(*decoded, 24, 24,
                         {blend_channel(30, bg[0], 64),
                          blend_channel(60, bg[1], 64),
                          blend_channel(240, bg[2], 64)},
                         6);
    };

    // Default matte (white: 255, 255, 255)
    verify_jpeg_matte(EncoderOptions{});

    // Black matte
    EncoderOptions black;
    black.jpeg_matte_rgb = {0, 0, 0};
    verify_jpeg_matte(black);

    // Custom colored matte
    EncoderOptions custom;
    custom.jpeg_matte_rgb = {20, 120, 220};
    verify_jpeg_matte(custom);

    // 2-channel grayscale-alpha compositing over default white and black mattes
    {
        Image ga(32, 32, 2);
        for (int y = 0; y < 32; ++y) {
            for (int x = 0; x < 32; ++x) {
                const size_t idx = (static_cast<size_t>(y) * 32 + static_cast<size_t>(x)) * 2;
                ga.data()[idx + 0] = 60;
                ga.data()[idx + 1] = x < 16 ? 0 : 128;
            }
        }
        auto enc_white = detail::save_jpeg_to_memory(ga, 98, {}, EncoderOptions{});
        CHECK(enc_white.has_value());
        auto dec_white = Image::load_from_memory("jpg", *enc_white);
        CHECK(dec_white.has_value());
        check_pixel_near(*dec_white, 8, 16, {255, 255, 255}, 6);
        const int half_white = blend_channel(60, 255, 128);
        check_pixel_near(*dec_white, 24, 16, {half_white, half_white, half_white}, 6);

        auto enc_black = detail::save_jpeg_to_memory(ga, 98, {}, black);
        CHECK(enc_black.has_value());
        auto dec_black = Image::load_from_memory("jpg", *enc_black);
        CHECK(dec_black.has_value());
        check_pixel_near(*dec_black, 8, 16, {0, 0, 0}, 6);
        const int half_black = blend_channel(60, 0, 128);
        check_pixel_near(*dec_black, 24, 16, {half_black, half_black, half_black}, 6);
    }

    std::println("OK jpeg in-memory RGBA/GA compositing");
}

void test_jpeg_streaming_compositing() {
    const auto dir = std::filesystem::temp_directory_path() / "upix_test_alpha_codecs";
    std::filesystem::create_directories(dir);

    Image rgba = make_quadrant_rgba(32, 32);

    auto run_streaming = [&](const char* filename, const EncoderOptions& opts) {
        EncoderOptions enc_opts = opts;
        enc_opts.jpeg_subsampling = 444;
        const auto out_path = dir / filename;
        auto enc = StreamingImageEncoder::open(out_path, "jpg", rgba.width(), rgba.height(),
                                               4, 98, {}, enc_opts);
        CHECK(enc != nullptr);
        constexpr int kBandRows = 6;
        for (int y0 = 0; y0 < rgba.height(); y0 += kBandRows) {
            const int rows = std::min(kBandRows, rgba.height() - y0);
            enc->write_rows(y0, rows,
                            rgba.data() + static_cast<size_t>(y0) *
                                              static_cast<size_t>(rgba.width()) * 4);
        }
        auto finished = enc->finish();
        CHECK(finished.has_value());

        auto decoded = Image::load(out_path);
        CHECK(decoded.has_value());
        CHECK(decoded->width() == 32);
        CHECK(decoded->height() == 32);
        CHECK(decoded->channels() == 3);

        const auto bg = opts.jpeg_matte_rgb;
        check_pixel_near(*decoded, 8, 8, {bg[0], bg[1], bg[2]}, 6);
        check_pixel_near(*decoded, 24, 8,
                         {blend_channel(200, bg[0], 128),
                          blend_channel(40, bg[1], 128),
                          blend_channel(20, bg[2], 128)},
                         6);
        check_pixel_near(*decoded, 8, 24, {20, 200, 40}, 6);
        check_pixel_near(*decoded, 24, 24,
                         {blend_channel(30, bg[0], 64),
                          blend_channel(60, bg[1], 64),
                          blend_channel(240, bg[2], 64)},
                         6);
    };

    run_streaming("stream_white.jpg", EncoderOptions{});
    EncoderOptions custom;
    custom.jpeg_matte_rgb = {40, 180, 90};
    run_streaming("stream_custom.jpg", custom);

    std::filesystem::remove_all(dir);
    std::println("OK jpeg streaming RGBA compositing");
}

} // namespace

int main() {
    test_webp_transparent_and_opaque();
    test_avif_transparent_and_opaque();
    test_jpeg_in_memory_compositing();
    test_jpeg_streaming_compositing();
    std::println("test_image_alpha_codecs: all OK");
    return 0;
}
