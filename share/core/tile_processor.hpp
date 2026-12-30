#pragma once

#include <vector>
#include <functional>
#include <atomic>
#include <chrono>
#include <string>
#include <cstdint>
#include "core/tile_types.hpp"
#include <expected>

namespace upix {

struct TileProcessorError {
    int code;
    std::string message;
    // Retry classification propagated from the inner EngineError (see
    // core/gpu_retry.hpp): transient_gpu = device-lost aftermath the batch
    // layer may retry after a stack rebuild; submit_stalled = the submit
    // watchdog fired, engines must be leaked, never retried.
    bool transient_gpu = false;
    bool submit_stalled = false;
};

class Image;
class Engine;

class TileProcessor {
public:
    auto compute_tile_layout(
        int image_width,
        int image_height,
        const TileConfig& config
    ) -> std::vector<TileRegion>;

    // Float tiled pipeline. A 4-channel image fed to an engine whose model
    // takes 3 input channels (engine.model_input_channels() == 3) has its alpha
    // split off: the net sees RGB and the output's 4th channel is carried by
    // the same host-side bicubic the u8 path's alpha bypass uses.
    auto process_image(const float* input_data, float* output_data, int input_width, int input_height, int channels,
                       Engine& engine, const TileConfig& config,
                       std::function<void(const ProcessingProgress&)> progress_callback = {},
                       const std::atomic<bool>& cancel_flag = {},
                       RowBandSinkF32 row_band_sink = {}) -> std::expected<void, TileProcessorError>;

    auto process_image_u8(const uint8_t* input_data, uint8_t* output_data, int input_width, int input_height,
                          int channels, Engine& engine, const TileConfig& config,
                          std::function<void(const ProcessingProgress&)> progress_callback = {},
                          const std::atomic<bool>& cancel_flag = {}, bool enable_alpha_bicubic = true,
                          // Optional streaming sink (RowBandSink in tile_types.hpp): when set,
                          // finalized output bands are handed to it in order and `output_data`
                          // may be null — no whole-frame buffer is written (or required). The
                          // banded GPU queue tier and the host banded path both honor it, and so
                          // does the alpha-bicubic bypass (its alpha rows are scaled per band,
                          // in flush order).
                          RowBandSink row_band_sink = {}) -> std::expected<void, TileProcessorError>;

    // Single-pass or two-pass (Double-Upscale) u8 orchestration shared by CLI
    // and BatchRunner. When `double_upscale` is false, delegates directly to
    // `process_image_u8`. When true, enforces kOutputDimMax (16384 px) and
    // overflow bounds on both intermediate and final dimensions before Pass 1,
    // writes Pass 1 to an intermediate Image, checks `cancel_flag`, and feeds
    // that buffer into Pass 2 (honoring `row_band_sink` on Pass 2).
    auto process_image_u8_multipass(const uint8_t* input_data, uint8_t* output_data, int input_width, int input_height,
                                    int channels, Engine& engine, const TileConfig& config, bool double_upscale,
                                    std::function<void(const ProcessingProgress&)> progress_callback = {},
                                    const std::atomic<bool>& cancel_flag = {}, bool enable_alpha_bicubic = true,
                                    RowBandSink row_band_sink = {}) -> std::expected<void, TileProcessorError>;

    // Single-pass or two-pass (Double-Upscale) 16-bit orchestration using the
    // float32 inference pipeline. Accepts either 8-bit or 16-bit input Image
    // and either streams quantized 16-bit bands to `row_band_sink` (leaving
    // `output` untouched/unallocated) or writes them into `output`.
    auto
    process_image_u16_multipass(const Image& input, Image& output, Engine& engine, const TileConfig& config,
                                bool double_upscale,
                                std::function<void(const ProcessingProgress&)> progress_callback = {},
                                const std::atomic<bool>& cancel_flag = {},
                                RowBandSinkU16 row_band_sink = {}) -> std::expected<void, TileProcessorError>;

    // Extract one tile as interleaved floats. `src_channels` is the source
    // pixel stride, `dst_channels` the tile stride; copying only the leading
    // `dst_channels` is how an RGBA source feeds an RGB model (or vice versa)
    // without a whole-image conversion.
    static auto extract_tile(
        const float* image_data,
        int image_width,
        int src_channels,
        int dst_channels,
        const TileRegion& region
    ) -> std::vector<float>;

    // Extract tile from u8 data and convert to float per-tile (avoids whole-image conversion)
    static auto extract_tile_u8(
        const uint8_t* image_data,
        int image_width,
        int src_channels,
        int dst_channels,
        const TileRegion& region
    ) -> std::vector<float>;

    // Bicubic interpolation for a single-channel u8 image (used for alpha bypass)
    static void bicubic_scale_u8(
        const uint8_t* src, uint32_t src_w, uint32_t src_h,
        uint8_t* dst, uint32_t dst_w, uint32_t dst_h
    );

    // Bicubic interpolation for a single-channel float32 [0, 1] image (used for
    // high-bit-depth alpha bypass without 8-bit quantization).
    static void bicubic_scale_f32(
        const float* src, uint32_t src_w, uint32_t src_h,
        float* dst, uint32_t dst_w, uint32_t dst_h
    );

    auto blend_tile(
        const float* tile_data,
        float* output_data,
        float* weight_data,
        int output_width,
        int output_height,
        int channels,
        const TileRegion& region,
        int scale_factor,
        int overlap
    ) -> void;

    // Band-scoped blend: `output_data`/`weight_data` hold the output row
    // window [dst_row0, dst_row0 + dst_rows) instead of the whole image; rows
    // outside the window are skipped. Weights always come from the tile's
    // absolute position (out_x/out_y vs the full image extents), so a
    // window-scoped call accumulates exactly the values the full-image blend
    // would — with dst_row0 = 0 and dst_rows = output_height it is identical
    // to blend_tile.
    auto blend_tile_rows(
        const float* tile_data,
        float* output_data,
        float* weight_data,
        int output_width,
        int output_height,
        int channels,
        const TileRegion& region,
        int scale_factor,
        int overlap,
        int dst_row0,
        int dst_rows
    ) -> void;

private:
    struct DirectAlphaSourceU8 {
        const uint8_t* data = nullptr;
        int width = 0;
        int height = 0;
        uint32_t stride = 4;
        uint32_t offset = 3;
    };

    struct DirectAlphaSourceF32 {
        const float* data = nullptr;
        int width = 0;
        int height = 0;
        uint32_t stride = 4;
        uint32_t offset = 3;
    };

    auto process_image_impl(
        const float* input_data,
        float* output_data,
        int input_width,
        int input_height,
        int input_channels,
        int output_channels,
        Engine& engine,
        const TileConfig& config,
        std::function<void(const ProcessingProgress&)> progress_callback,
        const std::atomic<bool>& cancel_flag,
        const DirectAlphaSourceF32* direct_alpha,
        RowBandSinkF32 row_band_sink = {}
    ) -> std::expected<void, TileProcessorError>;

    auto process_image_u8_impl(
        const uint8_t* input_data,
        uint8_t* output_data,
        int input_width,
        int input_height,
        int input_channels,
        int output_channels,
        Engine& engine,
        const TileConfig& config,
        std::function<void(const ProcessingProgress&)> progress_callback,
        const std::atomic<bool>& cancel_flag,
        bool enable_alpha_bicubic,
        RowBandSink row_band_sink,
        const DirectAlphaSourceU8* direct_alpha
    ) -> std::expected<void, TileProcessorError>;
};

namespace detail {

struct BicubicWorkerPoolStats {
    size_t max_workers = 0;
    size_t live_workers = 0;
    size_t running_threads = 0;
};

void set_bicubic_worker_pool_idle_timeout(std::chrono::milliseconds timeout) noexcept;
auto bicubic_worker_pool_idle_timeout() noexcept -> std::chrono::milliseconds;
auto bicubic_worker_pool_stats() noexcept -> BicubicWorkerPoolStats;

} // namespace detail

} // namespace upix
