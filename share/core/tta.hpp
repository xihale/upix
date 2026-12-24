#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

namespace upix::tta {

inline constexpr int kNumTransforms = 8;

// 8-way dihedral (D4) symmetry group indices:
//   0: Identity       (x, y) -> (x, y)
//   1: Rot90 CW       (x, y) -> (H - 1 - y, x)          [swaps W/H]
//   2: Rot180         (x, y) -> (W - 1 - x, H - 1 - y)
//   3: Rot270 CW      (x, y) -> (y, W - 1 - x)          [swaps W/H]
//   4: FlipH          (x, y) -> (W - 1 - x, y)
//   5: FlipH + Rot90  (x, y) -> (H - 1 - y, W - 1 - x)  [swaps W/H, involution]
//   6: FlipH + Rot180 (x, y) -> (x, H - 1 - y)          [FlipV, involution]
//   7: FlipH + Rot270 (x, y) -> (y, x)                  [Transpose, involution]
inline constexpr auto swaps_dimensions(int transform) noexcept -> bool {
    return (transform & 1) != 0;
}

inline constexpr auto transformed_dims(int transform, int width, int height) noexcept
    -> std::pair<int, int> {
    if (swaps_dimensions(transform)) {
        return {height, width};
    }
    return {width, height};
}

inline constexpr auto inverse_transform(int transform) noexcept -> int {
    constexpr std::array<int, kNumTransforms> kInv{0, 3, 2, 1, 4, 5, 6, 7};
    return kInv[static_cast<size_t>(transform & 7)];
}

// Apply dihedral transform `transform` (0..7) to an interleaved HWC float tile
// of shape (src_w, src_h, channels), writing to `dst` of shape
// transformed_dims(transform, src_w, src_h).
inline void apply_transform_hwc(
    const float* src,
    float* dst,
    int src_w,
    int src_h,
    int channels,
    int transform
) noexcept {
    const int t = transform & 7;
    const auto w = static_cast<size_t>(src_w);
    const auto h = static_cast<size_t>(src_h);
    const auto ch = static_cast<size_t>(channels);
    const auto [dst_w_i, dst_h_i] = transformed_dims(t, src_w, src_h);
    (void)dst_h_i;
    const auto dst_w = static_cast<size_t>(dst_w_i);

    if (t == 0) {
        std::memcpy(dst, src, w * h * ch * sizeof(float));
        return;
    }

    for (size_t sy = 0; sy < h; ++sy) {
        for (size_t sx = 0; sx < w; ++sx) {
            size_t dx = 0;
            size_t dy = 0;
            switch (t) {
                case 1: dx = h - 1 - sy; dy = sx;         break; // Rot90 CW
                case 2: dx = w - 1 - sx; dy = h - 1 - sy; break; // Rot180
                case 3: dx = sy;         dy = w - 1 - sx; break; // Rot270 CW
                case 4: dx = w - 1 - sx; dy = sy;         break; // FlipH
                case 5: dx = h - 1 - sy; dy = w - 1 - sx; break; // FlipH + Rot90
                case 6: dx = sx;         dy = h - 1 - sy; break; // FlipV
                case 7: dx = sy;         dy = sx;         break; // Transpose
                default: dx = sx;        dy = sy;         break;
            }
            const float* sp = src + (sy * w + sx) * ch;
            float* dp = dst + (dy * dst_w + dx) * ch;
            for (size_t c = 0; c < ch; ++c) {
                dp[c] = sp[c];
            }
        }
    }
}

// Inverse-transform an interleaved HWC float tile `src` (produced by forward
// transform `forward_transform`, so its shape is
// transformed_dims(forward_transform, dst_w, dst_h)) and accumulate (`+=`)
// directly into `dst_acc` of shape (dst_w, dst_h, channels).
inline void accumulate_inverse_transform_hwc(
    const float* src,
    float* dst_acc,
    int dst_w,
    int dst_h,
    int channels,
    int forward_transform
) noexcept {
    const int inv = inverse_transform(forward_transform);
    const auto [src_w_i, src_h_i] = transformed_dims(forward_transform, dst_w, dst_h);
    const auto src_w = static_cast<size_t>(src_w_i);
    const auto src_h = static_cast<size_t>(src_h_i);
    const auto dw = static_cast<size_t>(dst_w);
    const auto ch = static_cast<size_t>(channels);

    if (inv == 0) {
        const size_t total = src_w * src_h * ch;
        for (size_t i = 0; i < total; ++i) {
            dst_acc[i] += src[i];
        }
        return;
    }

    for (size_t sy = 0; sy < src_h; ++sy) {
        for (size_t sx = 0; sx < src_w; ++sx) {
            size_t dx = 0;
            size_t dy = 0;
            switch (inv) {
                case 1: dx = src_h - 1 - sy; dy = sx;             break; // Rot90 CW
                case 2: dx = src_w - 1 - sx; dy = src_h - 1 - sy; break; // Rot180
                case 3: dx = sy;             dy = src_w - 1 - sx; break; // Rot270 CW
                case 4: dx = src_w - 1 - sx; dy = sy;             break; // FlipH
                case 5: dx = src_h - 1 - sy; dy = src_w - 1 - sx; break; // FlipH + Rot90
                case 6: dx = sx;             dy = src_h - 1 - sy; break; // FlipV
                case 7: dx = sy;             dy = sx;             break; // Transpose
                default: dx = sx;            dy = sy;             break;
            }
            const float* sp = src + (sy * src_w + sx) * ch;
            float* dp = dst_acc + (dy * dw + dx) * ch;
            for (size_t c = 0; c < ch; ++c) {
                dp[c] += sp[c];
            }
        }
    }
}

} // namespace upix::tta
