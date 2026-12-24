// Unit tests for separable Lanczos-3 and Catmull-Rom bicubic resampling across
// 1, 3, and 4 channels (solid color preservation, downscaling, upscaling,
// transparent RGBA edges, identity copy, and invalid inputs).
#include "utils/image.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <vector>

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

static auto make_pattern(int w, int h, int c) -> Image {
    Image img(w, h, c);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* px = img.data() +
                          (static_cast<size_t>(y) * static_cast<size_t>(w) +
                           static_cast<size_t>(x)) *
                              static_cast<size_t>(c);
            for (int ch = 0; ch < c; ++ch) {
                if ((c == 2 || c == 4) && ch == c - 1) {
                    // Exercise transparent, semi-transparent, and opaque alpha values.
                    px[ch] = ((x + y) % 11 == 0)
                                 ? 0
                                 : static_cast<uint8_t>((x * 19 + y * 23 + 37) % 256);
                } else {
                    px[ch] = static_cast<uint8_t>((x * 13 + y * 29 + ch * 71 + 17) % 256);
                }
            }
        }
    }
    return img;
}

namespace {

auto ref_lanczos3(double x) -> double {
    constexpr double kPi = 3.14159265358979323846;
    const double ax = std::abs(x);
    if (ax < 1e-8) return 1.0;
    if (ax >= 3.0) return 0.0;
    const double pix = kPi * ax;
    return (std::sin(pix) / pix) * (std::sin(pix / 3.0) / (pix / 3.0));
}

auto ref_bicubic(double x) -> double {
    const double ax = std::abs(x);
    if (ax < 1.0) return (1.5 * ax - 2.5) * ax * ax + 1.0;
    if (ax < 2.0) return ((-0.5 * ax + 2.5) * ax - 4.0) * ax + 2.0;
    return 0.0;
}

auto ref_clamp_u8(double v) -> uint8_t {
    if (v <= 0.0) return 0;
    if (v >= 255.0) return 255;
    return static_cast<uint8_t>(v + 0.5);
}

// Independent double-precision scalar two-pass reference resampler.
auto reference_resize_scalar(const Image& src, int dst_w, int dst_h,
                             ResizeFilter filter) -> Image {
    const int src_w = src.width();
    const int src_h = src.height();
    const int ch = src.channels();
    const bool has_alpha = (ch == 2 || ch == 4);
    const int alpha_ch = ch - 1;
    const double radius = (filter == ResizeFilter::Lanczos3) ? 3.0 : 2.0;

    auto kernel = [&](double d) {
        return (filter == ResizeFilter::Lanczos3) ? ref_lanczos3(d) : ref_bicubic(d);
    };

    // Pass 1: horizontal
    std::vector<double> tmp(static_cast<size_t>(dst_w) * static_cast<size_t>(src_h) *
                            static_cast<size_t>(ch),
                            0.0);
    const double scale_x = static_cast<double>(src_w) / static_cast<double>(dst_w);
    const double fscale_x = std::max(1.0, scale_x);
    const double support_x = radius * fscale_x;

    for (int x = 0; x < dst_w; ++x) {
        const double center = (static_cast<double>(x) + 0.5) * scale_x - 0.5;
        int first = std::clamp(static_cast<int>(std::floor(center - support_x)), 0, src_w - 1);
        int last = std::clamp(static_cast<int>(std::ceil(center + support_x)), 0, src_w - 1);
        std::vector<double> ws;
        double wsum = 0.0;
        for (int s = first; s <= last; ++s) {
            const double w = kernel((static_cast<double>(s) - center) / fscale_x);
            ws.push_back(w);
            wsum += w;
        }
        if (std::abs(wsum) > 1e-12) {
            for (double& w : ws) w /= wsum;
        } else {
            first = std::clamp(static_cast<int>(std::llround(center)), 0, src_w - 1);
            last = first;
            ws = {1.0};
        }
        for (int y = 0; y < src_h; ++y) {
            double acc[4] = {0.0, 0.0, 0.0, 0.0};
            for (int s = first; s <= last; ++s) {
                const double w = ws[static_cast<size_t>(s - first)];
                const uint8_t* px = src.data() +
                                    (static_cast<size_t>(y) * static_cast<size_t>(src_w) +
                                     static_cast<size_t>(s)) *
                                        static_cast<size_t>(ch);
                if (has_alpha) {
                    const double a = static_cast<double>(px[alpha_ch]) / 255.0;
                    for (int c = 0; c < alpha_ch; ++c) {
                        acc[c] += static_cast<double>(px[c]) * w * a;
                    }
                    acc[alpha_ch] += static_cast<double>(px[alpha_ch]) * w;
                } else {
                    for (int c = 0; c < ch; ++c) {
                        acc[c] += static_cast<double>(px[c]) * w;
                    }
                }
            }
            double* dst_px = tmp.data() +
                             (static_cast<size_t>(y) * static_cast<size_t>(dst_w) +
                              static_cast<size_t>(x)) *
                                 static_cast<size_t>(ch);
            for (int c = 0; c < ch; ++c) dst_px[c] = acc[c];
        }
    }

    // Pass 2: vertical
    Image out(dst_w, dst_h, ch);
    const double scale_y = static_cast<double>(src_h) / static_cast<double>(dst_h);
    const double fscale_y = std::max(1.0, scale_y);
    const double support_y = radius * fscale_y;

    for (int y = 0; y < dst_h; ++y) {
        const double center = (static_cast<double>(y) + 0.5) * scale_y - 0.5;
        int first = std::clamp(static_cast<int>(std::floor(center - support_y)), 0, src_h - 1);
        int last = std::clamp(static_cast<int>(std::ceil(center + support_y)), 0, src_h - 1);
        std::vector<double> ws;
        double wsum = 0.0;
        for (int s = first; s <= last; ++s) {
            const double w = kernel((static_cast<double>(s) - center) / fscale_y);
            ws.push_back(w);
            wsum += w;
        }
        if (std::abs(wsum) > 1e-12) {
            for (double& w : ws) w /= wsum;
        } else {
            first = std::clamp(static_cast<int>(std::llround(center)), 0, src_h - 1);
            last = first;
            ws = {1.0};
        }
        for (int x = 0; x < dst_w; ++x) {
            double acc[4] = {0.0, 0.0, 0.0, 0.0};
            for (int s = first; s <= last; ++s) {
                const double w = ws[static_cast<size_t>(s - first)];
                const double* px = tmp.data() +
                                   (static_cast<size_t>(s) * static_cast<size_t>(dst_w) +
                                    static_cast<size_t>(x)) *
                                       static_cast<size_t>(ch);
                for (int c = 0; c < ch; ++c) acc[c] += px[c] * w;
            }
            uint8_t* dst_px = out.data() +
                              (static_cast<size_t>(y) * static_cast<size_t>(dst_w) +
                               static_cast<size_t>(x)) *
                                  static_cast<size_t>(ch);
            if (has_alpha) {
                const double alpha_clamped = std::clamp(acc[alpha_ch], 0.0, 255.0);
                const uint8_t a_u8 = ref_clamp_u8(alpha_clamped);
                if (alpha_clamped > 1e-3) {
                    const double inv_a = 255.0 / alpha_clamped;
                    for (int c = 0; c < alpha_ch; ++c) {
                        dst_px[c] = ref_clamp_u8(acc[c] * inv_a);
                    }
                } else {
                    for (int c = 0; c < alpha_ch; ++c) dst_px[c] = 0;
                }
                dst_px[alpha_ch] = a_u8;
            } else {
                for (int c = 0; c < ch; ++c) dst_px[c] = ref_clamp_u8(acc[c]);
            }
        }
    }
    return out;
}

void check_matches_scalar_reference(int src_w, int src_h, int dst_w, int dst_h,
                                    int channels, ResizeFilter filter,
                                    size_t max_threads = 0) {
    const Image src = make_pattern(src_w, src_h, channels);
    const Image ref = reference_resize_scalar(src, dst_w, dst_h, filter);
    auto actual = resize_image(src, dst_w, dst_h, filter, max_threads);
    CHECK(actual.has_value());
    CHECK(actual->width() == dst_w && actual->height() == dst_h &&
          actual->channels() == channels);
    const size_t n = ref.size();
    for (size_t i = 0; i < n; ++i) {
        const int diff = std::abs(static_cast<int>(actual->data()[i]) -
                                  static_cast<int>(ref.data()[i]));
        CHECK(diff <= 1);
    }
}

void check_parallel_determinism() {
    // Exceeds the 256K-pixel and >= 16-row parallel threshold across both
    // downscaling and upscaling with odd target dimensions.
    struct Case {
        int sw, sh, dw, dh, ch;
        ResizeFilter filter;
    };
    const Case cases[] = {
        {803, 601, 641, 453, 4, ResizeFilter::Lanczos3},
        {511, 409, 643, 467, 3, ResizeFilter::Bicubic},
        {701, 523, 557, 479, 2, ResizeFilter::Lanczos3},
        {600, 500, 521, 513, 1, ResizeFilter::Bicubic},
    };
    for (const auto& tc : cases) {
        const Image src = make_pattern(tc.sw, tc.sh, tc.ch);
        auto single = resize_image(src, tc.dw, tc.dh, tc.filter, /*max_threads=*/1);
        CHECK(single.has_value());
        for (size_t t : {size_t{0}, size_t{2}, size_t{4}, size_t{8}}) {
            auto par = resize_image(src, tc.dw, tc.dh, tc.filter, t);
            CHECK(par.has_value());
            CHECK(par->size() == single->size());
            for (size_t i = 0; i < single->size(); ++i) {
                CHECK(par->data()[i] == single->data()[i]);
            }
        }
        // Also cross-check against independent scalar reference on the first case.
        if (tc.ch == 4 || tc.ch == 3) {
            const Image ref = reference_resize_scalar(src, tc.dw, tc.dh, tc.filter);
            for (size_t i = 0; i < ref.size(); ++i) {
                const int diff = std::abs(static_cast<int>(single->data()[i]) -
                                          static_cast<int>(ref.data()[i]));
                CHECK(diff <= 1);
            }
        }
    }
}

}  // namespace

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

    // Invalid inputs return expected error codes.
    {
        Image empty;
        auto e_empty = resize_image(empty, 16, 16);
        CHECK(!e_empty.has_value());
        CHECK(e_empty.error().code == 30);
        Image valid(8, 8, 3);
        auto e_w = resize_image(valid, 0, 8);
        CHECK(!e_w.has_value());
        CHECK(e_w.error().code == 31);
        auto e_h = resize_image(valid, 8, -4);
        CHECK(!e_h.has_value());
        CHECK(e_h.error().code == 31);
    }

    // Scalar-reference equivalence across odd dimensions, upscaling,
    // downscaling, mixed axis scaling, and 1..4 channels.
    for (ResizeFilter f : {ResizeFilter::Lanczos3, ResizeFilter::Bicubic}) {
        for (int ch = 1; ch <= 4; ++ch) {
            check_matches_scalar_reference(37, 29, 19, 13, ch, f);   // odd downscale
            check_matches_scalar_reference(23, 17, 41, 31, ch, f);   // odd upscale
            check_matches_scalar_reference(35, 19, 17, 33, ch, f);   // down X, up Y
            check_matches_scalar_reference(15, 21, 15, 11, ch, f);   // same X, down Y
            check_matches_scalar_reference(9, 7, 1, 1, ch, f);       // extreme downscale to 1x1
        }
    }

    // Parallel strip execution (>= 256K pixels, >= 16 rows) determinism across
    // max_threads settings and equivalence with scalar reference.
    check_parallel_determinism();

    CHECK(parse_resize_filter("bicubic") == ResizeFilter::Bicubic);
    CHECK(parse_resize_filter("lanczos") == ResizeFilter::Lanczos3);
    CHECK(parse_resize_filter("") == ResizeFilter::Lanczos3);

    std::cout << "OK test_image_resize\n";
    return 0;
}
