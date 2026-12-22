// Unit tests for separable Lanczos-3 and Catmull-Rom bicubic resampling across
// 1, 3, and 4 channels (solid color preservation, downscaling, upscaling,
// transparent RGBA edges, identity copy, and invalid inputs).
#include "utils/image.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>

using namespace upix;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "      \
                      << #cond << '\n';                                      \
            std::abort();                                                    \
        }                                                                    \
    } while (0)

static auto make_solid(int w, int h, int c, const uint8_t color[4]) -> Image {
    Image img(w, h, c);
    for (int i = 0; i < w * h; ++i) {
        for (int ch = 0; ch < c; ++ch) {
            img.data()[i * c + ch] = color[ch];
        }
    }
    return img;
}

static void check_solid_preserved(int channels, ResizeFilter filter) {
    const uint8_t color[4] = {123, 45, 200, 180};
    const Image src = make_solid(32, 24, channels, color);

    // Downscale 2x
    auto down = resize_image(src, 16, 12, filter);
    CHECK(down.has_value());
    CHECK(down->width() == 16 && down->height() == 12 && down->channels() == channels);
    for (int i = 0; i < 16 * 12; ++i) {
        for (int ch = 0; ch < channels; ++ch) {
            const int diff = std::abs(static_cast<int>(down->data()[i * channels + ch]) -
                                      static_cast<int>(color[ch]));
            CHECK(diff <= 1);
        }
    }

    // Upscale 1.5x
    auto up = resize_image(src, 48, 36, filter);
    CHECK(up.has_value());
    CHECK(up->width() == 48 && up->height() == 36 && up->channels() == channels);
    for (int i = 0; i < 48 * 36; ++i) {
        for (int ch = 0; ch < channels; ++ch) {
            const int diff = std::abs(static_cast<int>(up->data()[i * channels + ch]) -
                                      static_cast<int>(color[ch]));
            CHECK(diff <= 1);
        }
    }
}

static void check_rgba_transparent_edge(ResizeFilter filter) {
    // Left half: opaque red (255, 0, 0, 255); right half: transparent black (0, 0, 0, 0).
    // Premultiplied alpha resampling must keep red channel near 255 on all
    // non-transparent pixels without dark-fringing.
    Image src(32, 16, 4);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 32; ++x) {
            uint8_t* px = src.data() + (y * 32 + x) * 4;
            if (x < 16) {
                px[0] = 255; px[1] = 0; px[2] = 0; px[3] = 255;
            } else {
                px[0] = 0; px[1] = 0; px[2] = 0; px[3] = 0;
            }
        }
    }

    auto dst = resize_image(src, 16, 8, filter);
    CHECK(dst.has_value());
    CHECK(dst->width() == 16 && dst->height() == 8 && dst->channels() == 4);
    // Deep interior opaque pixel stays pure opaque red.
    const uint8_t* left_px = dst->data() + (4 * 16 + 2) * 4;
    CHECK(left_px[0] >= 250 && left_px[1] <= 5 && left_px[2] <= 5 && left_px[3] >= 250);
    // Deep interior transparent pixel stays fully transparent.
    const uint8_t* right_px = dst->data() + (4 * 16 + 13) * 4;
    CHECK(right_px[3] <= 5);
    // Any semi-transparent boundary pixel should stay red (not darkened toward black).
    for (int x = 0; x < 16; ++x) {
        const uint8_t* px = dst->data() + (4 * 16 + x) * 4;
        if (px[3] >= 32) {
            CHECK(px[0] >= 240);
        }
    }
}

int main() {
    for (ResizeFilter f : {ResizeFilter::Lanczos3, ResizeFilter::Bicubic}) {
        check_solid_preserved(1, f);
        check_solid_preserved(3, f);
        check_solid_preserved(4, f);
        check_rgba_transparent_edge(f);
    }

    // Identity resize returns exact pixel copy.
    {
        Image src(8, 6, 3);
        for (size_t i = 0; i < src.size(); ++i) {
            src.data()[i] = static_cast<uint8_t>((i * 37) & 0xFF);
        }
        auto copy = resize_image(src, 8, 6, ResizeFilter::Lanczos3);
        CHECK(copy.has_value());
        CHECK(copy->size() == src.size());
        for (size_t i = 0; i < src.size(); ++i) {
            CHECK(copy->data()[i] == src.data()[i]);
        }
    }

    // Invalid inputs return errors.
    {
        Image empty;
        CHECK(!resize_image(empty, 16, 16).has_value());
        Image valid(8, 8, 3);
        CHECK(!resize_image(valid, 0, 8).has_value());
        CHECK(!resize_image(valid, 8, -4).has_value());
    }

    CHECK(parse_resize_filter("bicubic") == ResizeFilter::Bicubic);
    CHECK(parse_resize_filter("lanczos") == ResizeFilter::Lanczos3);
    CHECK(parse_resize_filter("") == ResizeFilter::Lanczos3);

    std::cout << "OK test_image_resize\n";
    return 0;
}
