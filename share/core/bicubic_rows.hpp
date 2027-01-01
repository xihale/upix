#pragma once

#include "core/worker_pool.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace upix::detail {

// Bicubic interpolation kernel (Catmull-Rom, a = -0.5)
inline auto bicubic_kernel(float t) -> float {
    constexpr float a = -0.5f;
    t = std::abs(t);
    if (t <= 1.0f) {
        return (a + 2.0f) * t * t * t - (a + 3.0f) * t * t + 1.0f;
    } else if (t < 2.0f) {
        return a * t * t * t - 5.0f * a * t * t + 8.0f * a * t - 4.0f * a;
    }
    return 0.0f;
}

// Bounded worker pool shared by BicubicRows<uint8_t> and BicubicRows<float>.
// Spawns at most min(hardware_concurrency, 8) - 1 background threads lazily on
// demand and retires idle workers after `idle_timeout_` of inactivity so
// long-lived processes hold 0 idle OS threads between jobs. Concurrent or
// reentrant callers fall back to inline execution on the calling thread without
// blocking or deadlocking.
using BicubicWorkerPool = BoundedWorkerPool<true, 8>;

auto bicubic_worker_pool() -> BicubicWorkerPool&;

// Separable Catmull-Rom bicubic scale of one uint8_t or float32 [0, 1] channel,
// split into "build the horizontal tap table once" and "produce any output row
// range on demand".
//
// The source is read interleaved: pixel `i` of a source row is at
// `src[i * src_stride + src_offset]`, so an RGBA alpha plane is read in place
// instead of being de-interleaved into a scratch plane first.
//
// Destination addressing is (row pitch, pixel stride):
// output pixel (dst_y0 + i, x) lands at `dst[i * dst_row_pitch +
// x * dst_pixel_stride]`, so a caller can write a plain plane (pitch = dst_w,
// stride = 1) or one channel of an interleaved band (pitch = row bytes, stride
// = channel count) without a staging copy.
template <typename Sample>
class BicubicRows {
    static_assert(std::is_same_v<Sample, uint8_t> || std::is_same_v<Sample, float>,
                  "BicubicRows supports uint8_t and float samples");

public:
    BicubicRows(const Sample* src, uint32_t src_w, uint32_t src_h,
                uint32_t dst_w, uint32_t dst_h,
                uint32_t src_stride = 1, uint32_t src_offset = 0)
        : src_(src), src_w_(src_w), src_h_(src_h), dst_w_(dst_w), dst_h_(dst_h),
          src_stride_(std::max(1u, src_stride)), src_offset_(src_offset) {
        if (src_ == nullptr || src_w_ == 0 || src_h_ == 0 || dst_w_ == 0 || dst_h_ == 0) {
            return;
        }
        const float scale_x = static_cast<float>(src_w_) / static_cast<float>(dst_w_);
        const int max_sx = static_cast<int>(src_w_) - 1;
        h_taps_.resize(dst_w_);
        for (uint32_t dx = 0; dx < dst_w_; ++dx) {
            const float sx = (static_cast<float>(dx) + 0.5f) * scale_x - 0.5f;
            const int sx0 = static_cast<int>(std::floor(sx));
            const float w0 = bicubic_kernel(sx - static_cast<float>(sx0 - 1));
            const float w1 = bicubic_kernel(sx - static_cast<float>(sx0));
            const float w2 = bicubic_kernel(sx - static_cast<float>(sx0 + 1));
            const float w3 = bicubic_kernel(sx - static_cast<float>(sx0 + 2));
            const float wsum = w0 + w1 + w2 + w3;
            const float inv = std::abs(wsum) > 1e-6f ? (1.0f / wsum) : 0.0f;
            h_taps_[dx] = HTap{
                static_cast<size_t>(std::clamp(sx0 - 1, 0, max_sx)),
                static_cast<size_t>(std::clamp(sx0,     0, max_sx)),
                static_cast<size_t>(std::clamp(sx0 + 1, 0, max_sx)),
                static_cast<size_t>(std::clamp(sx0 + 2, 0, max_sx)),
                w0 * inv, w1 * inv, w2 * inv, w3 * inv,
            };
        }
        scale_y_ = static_cast<float>(src_h_) / static_cast<float>(dst_h_);
        max_sy_ = static_cast<int>(src_h_) - 1;
        valid_ = true;
    }

    // Produce output rows [dst_y0, dst_y0 + rows) into `dst`.
    void scale_rows(Sample* dst, size_t dst_row_pitch, size_t dst_pixel_stride,
                    uint32_t dst_y0, uint32_t rows) const {
        scale_rows_impl(dst, dst_row_pitch, dst_pixel_stride, dst_y0, rows,
                        [](float val) noexcept -> Sample {
                            constexpr float kMaxVal = std::is_same_v<Sample, uint8_t> ? 255.0f : 1.0f;
                            return static_cast<Sample>(std::clamp(val, 0.0f, kMaxVal));
                        });
    }

    // Produce output rows [dst_y0, dst_y0 + rows) quantized directly to uint16_t
    // using the same clamp + rounding formula as quantize_f32_to_u16.
    void scale_rows_u16(uint16_t* dst, size_t dst_row_pitch, size_t dst_pixel_stride,
                        uint32_t dst_y0, uint32_t rows) const
        requires std::is_same_v<Sample, float>
    {
        scale_rows_impl(dst, dst_row_pitch, dst_pixel_stride, dst_y0, rows,
                        [](float val) noexcept -> uint16_t {
                            const float v = (val > 0.0f) ? (val < 1.0f ? val : 1.0f) : 0.0f;
                            return static_cast<uint16_t>(v * 65535.0f + 0.5f);
                        });
    }

private:
    template <typename DstSample, typename ConvertFn>
    void scale_rows_impl(DstSample* dst, size_t dst_row_pitch, size_t dst_pixel_stride,
                         uint32_t dst_y0, uint32_t rows, ConvertFn&& convert) const {
        if (!valid_ || dst == nullptr || rows == 0 || dst_y0 >= dst_h_) {
            return;
        }
        rows = std::min(rows, dst_h_ - dst_y0);
        const size_t dst_w_sz = static_cast<size_t>(dst_w_);
        const size_t src_w_sz = static_cast<size_t>(src_w_);

        auto process_rows = [&](uint32_t local_begin, uint32_t row_count) {
            std::array<int, 4> cached_cy{-1, -1, -1, -1};
            std::vector<float> row_cache(dst_w_sz * 4, 0.0f);

            for (uint32_t local_y = 0; local_y < row_count; ++local_y) {
                const uint32_t dy = dst_y0 + local_begin + local_y;
                DstSample* drow = dst + static_cast<size_t>(local_begin + local_y) *
                                            dst_row_pitch;

                const float sy = (static_cast<float>(dy) + 0.5f) * scale_y_ - 0.5f;
                const int sy0 = static_cast<int>(std::floor(sy));
                const std::array<int, 4> cys{
                    std::clamp(sy0 - 1, 0, max_sy_),
                    std::clamp(sy0,     0, max_sy_),
                    std::clamp(sy0 + 1, 0, max_sy_),
                    std::clamp(sy0 + 2, 0, max_sy_),
                };

                float wy0 = bicubic_kernel(sy - static_cast<float>(sy0 - 1));
                float wy1 = bicubic_kernel(sy - static_cast<float>(sy0));
                float wy2 = bicubic_kernel(sy - static_cast<float>(sy0 + 1));
                float wy3 = bicubic_kernel(sy - static_cast<float>(sy0 + 2));
                const float wysum = wy0 + wy1 + wy2 + wy3;
                // The kernel has negative lobes, so weight_sum can collapse to
                // (near) zero on degenerate size pairs; clamp to black instead of NaN/inf.
                if (std::abs(wysum) <= 1e-6f) {
                    if constexpr (std::is_same_v<DstSample, uint8_t>) {
                        if (dst_pixel_stride == 1) {
                            std::memset(drow, 0, dst_w_sz);
                            continue;
                        }
                    }
                    for (size_t dx = 0; dx < dst_w_sz; ++dx) {
                        drow[dx * dst_pixel_stride] = DstSample{0};
                    }
                    continue;
                }
                const float inv_wy = 1.0f / wysum;
                wy0 *= inv_wy;
                wy1 *= inv_wy;
                wy2 *= inv_wy;
                wy3 *= inv_wy;

                for (const int cy : cys) {
                    const size_t slot = static_cast<size_t>(cy) & 3u;
                    if (cached_cy[slot] != cy) {
                        const Sample* srow = src_ +
                            static_cast<size_t>(cy) * src_w_sz * src_stride_ + src_offset_;
                        float* cbuf = row_cache.data() + slot * dst_w_sz;
                        for (size_t dx = 0; dx < dst_w_sz; ++dx) {
                            const HTap& t = h_taps_[dx];
                            cbuf[dx] = static_cast<float>(srow[t.c0 * src_stride_]) * t.w0 +
                                       static_cast<float>(srow[t.c1 * src_stride_]) * t.w1 +
                                       static_cast<float>(srow[t.c2 * src_stride_]) * t.w2 +
                                       static_cast<float>(srow[t.c3 * src_stride_]) * t.w3;
                        }
                        cached_cy[slot] = cy;
                    }
                }

                const float* r0 = row_cache.data() + (static_cast<size_t>(cys[0]) & 3u) * dst_w_sz;
                const float* r1 = row_cache.data() + (static_cast<size_t>(cys[1]) & 3u) * dst_w_sz;
                const float* r2 = row_cache.data() + (static_cast<size_t>(cys[2]) & 3u) * dst_w_sz;
                const float* r3 = row_cache.data() + (static_cast<size_t>(cys[3]) & 3u) * dst_w_sz;

                for (size_t dx = 0; dx < dst_w_sz; ++dx) {
                    const float val = r0[dx] * wy0 + r1[dx] * wy1 + r2[dx] * wy2 + r3[dx] * wy3;
                    drow[dx * dst_pixel_stride] = convert(val);
                }
            }
        };

        if (static_cast<size_t>(rows) * dst_w_sz >= (256u * 1024u) && rows >= 16) {
            auto& pool = bicubic_worker_pool();
            const size_t threads = std::min(pool.num_threads(), static_cast<size_t>(rows));
            if (threads > 1) {
                const uint32_t rows_per_slice =
                    static_cast<uint32_t>((static_cast<size_t>(rows) + threads - 1) / threads);
                const size_t slices =
                    (static_cast<size_t>(rows) + static_cast<size_t>(rows_per_slice) - 1) /
                    static_cast<size_t>(rows_per_slice);
                pool.parallel_for(slices, [&](size_t slice_idx) {
                    const uint32_t y0 = static_cast<uint32_t>(slice_idx) * rows_per_slice;
                    const uint32_t count = std::min(rows_per_slice, rows - y0);
                    process_rows(y0, count);
                });
                return;
            }
        }
        process_rows(0, rows);
    }

    struct HTap {
        size_t c0, c1, c2, c3;
        float w0, w1, w2, w3;
    };

    const Sample* src_ = nullptr;
    uint32_t src_w_ = 0;
    uint32_t src_h_ = 0;
    uint32_t dst_w_ = 0;
    uint32_t dst_h_ = 0;
    uint32_t src_stride_ = 1;
    uint32_t src_offset_ = 0;
    float scale_y_ = 1.0f;
    int max_sy_ = 0;
    bool valid_ = false;
    std::vector<HTap> h_taps_;
};

} // namespace upix::detail
