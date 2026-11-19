#include "app/image_scale.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace upix::app {

namespace {

// Expand one source pixel (1..4 channels) to RGBA.
inline void loadRgba(const std::uint8_t* p, int channels, std::uint8_t out[4]) {
    switch (channels) {
        case 1:
            out[0] = out[1] = out[2] = p[0];
            out[3] = 255;
            break;
        case 2:  // gray + alpha
            out[0] = out[1] = out[2] = p[0];
            out[3] = p[1];
            break;
        case 3:
            out[0] = p[0];
            out[1] = p[1];
            out[2] = p[2];
            out[3] = 255;
            break;
        default:
            out[0] = p[0];
            out[1] = p[1];
            out[2] = p[2];
            out[3] = p[3];
            break;
    }
}

// Bilinear resample of `src` (w x h, `channels` interleaved) into a fresh RGBA
// buffer of exactly nw x nh. Sources equal to the target are converted 1:1.
RgbaImage resampleTo(const std::uint8_t* src, int w, int h, int channels, int nw, int nh) {
    RgbaImage out;
    out.width = nw;
    out.height = nh;
    const auto w_u = static_cast<std::size_t>(w);
    const auto ch_u = static_cast<std::size_t>(channels);
    out.pixels.resize(static_cast<std::size_t>(nw) * static_cast<std::size_t>(nh) * 4);

    if (nw == w && nh == h) {
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* row = src + static_cast<std::size_t>(y) * w_u * ch_u;
            std::uint8_t* dst = out.pixels.data() + static_cast<std::size_t>(y) * w_u * 4;
            for (int x = 0; x < w; ++x) {
                loadRgba(row + static_cast<std::size_t>(x) * ch_u, channels, dst + x * 4);
            }
        }
        return out;
    }

    for (int y = 0; y < nh; ++y) {
        const float sy =
            (static_cast<float>(y) + 0.5f) * static_cast<float>(h) / static_cast<float>(nh) - 0.5f;
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, h - 1);
        const int y1 = std::min(h - 1, y0 + 1);
        const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);
        for (int x = 0; x < nw; ++x) {
            const float sx =
                (static_cast<float>(x) + 0.5f) * static_cast<float>(w) / static_cast<float>(nw) - 0.5f;
            const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, w - 1);
            const int x1 = std::min(w - 1, x0 + 1);
            const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);

            std::uint8_t p00[4], p10[4], p01[4], p11[4];
            const std::size_t rowStride = w_u * ch_u;
            loadRgba(src + static_cast<std::size_t>(y0) * rowStride + static_cast<std::size_t>(x0) * ch_u,
                     channels, p00);
            loadRgba(src + static_cast<std::size_t>(y0) * rowStride + static_cast<std::size_t>(x1) * ch_u,
                     channels, p10);
            loadRgba(src + static_cast<std::size_t>(y1) * rowStride + static_cast<std::size_t>(x0) * ch_u,
                     channels, p01);
            loadRgba(src + static_cast<std::size_t>(y1) * rowStride + static_cast<std::size_t>(x1) * ch_u,
                     channels, p11);

            std::uint8_t* dst = out.pixels.data() +
                                (static_cast<std::size_t>(y) * static_cast<std::size_t>(nw) +
                                 static_cast<std::size_t>(x)) * 4;
            for (int c = 0; c < 4; ++c) {
                const float top = static_cast<float>(p00[c]) +
                                  (static_cast<float>(p10[c]) - static_cast<float>(p00[c])) * fx;
                const float bot = static_cast<float>(p01[c]) +
                                  (static_cast<float>(p11[c]) - static_cast<float>(p01[c])) * fx;
                dst[c] = static_cast<std::uint8_t>(
                    std::clamp(top + (bot - top) * fy, 0.0f, 255.0f));
            }
        }
    }
    return out;
}

} // namespace

std::pair<int, int> fitWithin(int width, int height, int maxDim) {
    if (width <= 0 || height <= 0 || maxDim <= 0) return {0, 0};
    if (width <= maxDim && height <= maxDim) return {width, height};
    const double scale = static_cast<double>(maxDim) / static_cast<double>(std::max(width, height));
    const int nw = std::max(1, static_cast<int>(std::lround(width * scale)));
    const int nh = std::max(1, static_cast<int>(std::lround(height * scale)));
    return {nw, nh};
}

RgbaImage toRgbaCapped(const std::uint8_t* src, int width, int height, int channels, int maxDim) {
    if (!src || width <= 0 || height <= 0 || channels < 1 || channels > 4 || maxDim <= 0) {
        return RgbaImage{};
    }
    const auto dims = fitWithin(width, height, maxDim);
    if (dims.first <= 0 || dims.second <= 0) return RgbaImage{};
    return resampleTo(src, width, height, channels, dims.first, dims.second);
}

void downscaleRgba(std::vector<std::uint8_t>& rgba, int& width, int& height, int maxDim) {
    if (width <= 0 || height <= 0) return;
    const std::size_t expected =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4;
    if (rgba.size() < expected) return;  // malformed buffer: leave it untouched
    const auto dims = fitWithin(width, height, maxDim);
    if (dims.first <= 0 || (dims.first == width && dims.second == height)) return;
    RgbaImage out = resampleTo(rgba.data(), width, height, 4, dims.first, dims.second);
    if (!out.valid()) return;
    rgba = std::move(out.pixels);
    width = out.width;
    height = out.height;
}

bool texturePathPending(const std::unordered_set<std::string>& failed, std::string_view path) {
    if (path.empty()) return false;
    return failed.find(std::string(path)) == failed.end();
}

void noteTextureFailure(std::unordered_set<std::string>& failed, std::string path, std::size_t cap) {
    if (path.empty()) return;
    // Bounded: a long input list with many unreadable files must not grow this
    // set without limit. Evict one old entry (FIFO-ish, since the set has no
    // order we drop an arbitrary stale one) instead of clearing the whole set:
    // clearing on every overflow re-enabled every earlier failure for retry,
    // which reintroduced the per-frame full-image decode storm this set exists
    // to prevent.
    if (cap > 0 && failed.size() >= cap) failed.erase(failed.begin());
    failed.insert(std::move(path));
}

} // namespace upix::app
