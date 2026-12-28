#include "tile_processor.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "band_geometry.hpp"
#include "tta.hpp"
#include "utils/image.hpp"
#include "utils/logger.hpp"
#include <cmath>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <format>
#include <functional>
#include <limits>
#include <new>
#include <optional>
#include <cstring>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <stop_token>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

namespace upix {

auto TileProcessor::compute_tile_layout(int image_width, int image_height,
                                         const TileConfig& config) -> std::vector<TileRegion> {
    std::vector<TileRegion> regions;

    const int tile_size = std::max(1, config.tile_size);
    const int overlap = std::clamp(config.overlap, 0, tile_size - 1);
    const int step = std::max(1, tile_size - overlap);

    std::vector<int> starts_x;
    std::vector<int> starts_y;
    for (int x = 0; x < image_width; x += step) {
        starts_x.push_back(x);
        if (x + tile_size >= image_width) {
            break;
        }
    }
    for (int y = 0; y < image_height; y += step) {
        starts_y.push_back(y);
        if (y + tile_size >= image_height) {
            break;
        }
    }
    if (starts_x.empty()) {
        starts_x.push_back(0);
    }
    if (starts_y.empty()) {
        starts_y.push_back(0);
    }

    regions.reserve(starts_x.size() * starts_y.size());
    for (int y : starts_y) {
        for (int x : starts_x) {
            TileRegion region;
            region.x = static_cast<uint32_t>(x);
            region.y = static_cast<uint32_t>(y);
            region.width = static_cast<uint32_t>(std::min(tile_size, image_width - x));
            region.height = static_cast<uint32_t>(std::min(tile_size, image_height - y));
            region.overlap = static_cast<uint32_t>(overlap);
            regions.push_back(region);
        }
    }

    return regions;
}

namespace {

// Shared plumbing for the host-side tiled pipelines used by process_image
// (float) and process_image_u8. The two entry points differ only in tile
// extraction (float memcpy vs u8→float) and the final normalize/store step;
// batching, engine invocation, blending and error handling are identical.
//
// Device note: everything in this file except the engine call runs on the host
// (tile extraction, blend, normalize). The inference itself runs on whatever
// device the Engine was initialized with, so the "host-side"/"CPU" naming here
// describes where the staging and blending happen, never a CPU guarantee.

// One batch of same-sized tiles staged between the load/proc/blend stages.
struct BatchWork {
    size_t begin = 0;
    size_t end = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<std::vector<float>> input_buffers;
    std::vector<const float*> batch_inputs;
    std::vector<std::vector<float>> output_buffers;
    std::vector<float*> batch_outputs;
};

// A processed batch handed from the proc stage to the blend stage.
struct CompletedBatch {
    size_t begin = 0;
    std::vector<std::vector<float>> output_buffers;
};

void blend_tile_rows_impl(
    const float* tile_data, float* output_data, float* weight_data,
    int output_width, int output_height, int channels,
    const TileRegion& region, int scale_factor, int overlap,
    int dst_row0, int dst_rows,
    std::vector<float>& x_weight, std::vector<float>& y_weight)
{
    const auto sf_u = static_cast<uint32_t>(scale_factor);
    const auto out_w_u = static_cast<size_t>(output_width);
    const auto ch_u = static_cast<size_t>(channels);
    uint32_t out_x = region.x * sf_u;
    uint32_t out_y = region.y * sf_u;
    uint32_t out_w = region.width * sf_u;
    uint32_t out_h = region.height * sf_u;
    int scaled_overlap = overlap * scale_factor;
    const bool has_left_neighbor = out_x > 0;
    const bool has_top_neighbor = out_y > 0;
    const bool has_right_neighbor = (out_x + out_w) < static_cast<uint32_t>(output_width);
    const bool has_bottom_neighbor = (out_y + out_h) < static_cast<uint32_t>(output_height);

    // Clip the tile's rows to the destination window.
    uint32_t y_begin = 0;
    uint32_t y_end = out_h;
    if (dst_row0 > 0 || dst_rows < output_height) {
        const int64_t first = std::max<int64_t>(0, static_cast<int64_t>(dst_row0) - static_cast<int64_t>(out_y));
        const int64_t last = std::min<int64_t>(static_cast<int64_t>(out_h),
                                               static_cast<int64_t>(dst_row0 + dst_rows) - static_cast<int64_t>(out_y));
        if (first >= last) {
            return;
        }
        y_begin = static_cast<uint32_t>(first);
        y_end = static_cast<uint32_t>(last);
    }

    const auto dst_row0_i64 = static_cast<int64_t>(dst_row0);
    if (scaled_overlap <= 0) {
        for (uint32_t y = y_begin; y < y_end; ++y) {
            const auto rel_y = static_cast<size_t>(static_cast<int64_t>(out_y + y) - dst_row0_i64);
            for (uint32_t x = 0; x < out_w; ++x) {
                const size_t dst_pixel = rel_y * out_w_u + out_x + x;
                const size_t src_idx = (static_cast<size_t>(y) * out_w + x) * ch_u;
                const size_t dst_idx = dst_pixel * ch_u;
                for (size_t c = 0; c < ch_u; ++c) {
                    output_data[dst_idx + c] += tile_data[src_idx + c];
                }
                weight_data[dst_pixel] += 1.0f;
            }
        }
        return;
    }

    x_weight.resize(out_w);
    y_weight.resize(out_h);
    const uint32_t overlap_x = std::min<uint32_t>(static_cast<uint32_t>(std::max(0, scaled_overlap)), out_w);
    const uint32_t overlap_y = std::min<uint32_t>(static_cast<uint32_t>(std::max(0, scaled_overlap)), out_h);
    for (uint32_t x = 0; x < out_w; ++x) {
        float w = 1.0f;
        if (overlap_x > 0) {
            if (has_left_neighbor && x < overlap_x) {
                w = static_cast<float>(x + 1) / static_cast<float>(overlap_x);
            } else if (has_right_neighbor && x >= out_w - overlap_x) {
                w = static_cast<float>(out_w - x) / static_cast<float>(overlap_x);
            }
        }
        x_weight[x] = w * w;
    }
    for (uint32_t y = 0; y < out_h; ++y) {
        float w = 1.0f;
        if (overlap_y > 0) {
            if (has_top_neighbor && y < overlap_y) {
                w = static_cast<float>(y + 1) / static_cast<float>(overlap_y);
            } else if (has_bottom_neighbor && y >= out_h - overlap_y) {
                w = static_cast<float>(out_h - y) / static_cast<float>(overlap_y);
            }
        }
        y_weight[y] = w * w;
    }

    for (uint32_t y = y_begin; y < y_end; ++y) {
        const float yw = y_weight[y];
        const auto rel_y = static_cast<size_t>(static_cast<int64_t>(out_y + y) - dst_row0_i64);
        for (uint32_t x = 0; x < out_w; ++x) {
            float weight = x_weight[x] * yw;

            const size_t dst_pixel = rel_y * out_w_u + out_x + x;
            const size_t dst_idx = dst_pixel * ch_u;
            const size_t src_idx = (static_cast<size_t>(y) * out_w + x) * ch_u;

            for (size_t c = 0; c < ch_u; ++c) {
                output_data[dst_idx + c] += tile_data[src_idx + c] * weight;
            }
            weight_data[dst_pixel] += weight;
        }
    }
}

// In-place tile extraction helpers used by both the public extract_tile* APIs
// and the run-scoped TileBufferPool inside run_tiled_cpu_pipeline.
void extract_tile_into(const float* image_data, int image_width,
                       int src_channels, int dst_channels,
                       const TileRegion& region, std::vector<float>& dst) {
    const auto img_w = static_cast<size_t>(image_width);
    const auto src_ch = static_cast<size_t>(src_channels);
    const auto dst_ch = static_cast<size_t>(dst_channels);
    dst.resize(static_cast<size_t>(region.width) * region.height * dst_ch);

    for (uint32_t y = 0; y < region.height; ++y) {
        const size_t src_idx = (static_cast<size_t>(region.y + y) * img_w + region.x) * src_ch;
        const size_t dst_idx = static_cast<size_t>(y) * region.width * dst_ch;
        if (src_channels == dst_channels) {
            std::memcpy(
                dst.data() + dst_idx,
                image_data + src_idx,
                static_cast<size_t>(region.width) * dst_ch * sizeof(float)
            );
        } else {
            // De-interleave: keep the leading dst_channels of every source
            // pixel (how an RGBA source feeds an RGB model).
            for (uint32_t x = 0; x < region.width; ++x) {
                std::memcpy(
                    dst.data() + dst_idx + static_cast<size_t>(x) * dst_ch,
                    image_data + src_idx + static_cast<size_t>(x) * src_ch,
                    dst_ch * sizeof(float)
                );
            }
        }
    }
}

void extract_tile_u8_into(const uint8_t* image_data, int image_width,
                          int src_channels, int dst_channels,
                          const TileRegion& region, std::vector<float>& dst) {
    const auto img_w = static_cast<size_t>(image_width);
    const auto src_ch = static_cast<size_t>(src_channels);
    const auto dst_ch = static_cast<size_t>(dst_channels);
    const size_t tile_values = static_cast<size_t>(region.width) * region.height * dst_ch;
    dst.resize(tile_values);
    constexpr float kInv255 = 1.0f / 255.0f;

    for (uint32_t y = 0; y < region.height; ++y) {
        const size_t src_idx = (static_cast<size_t>(region.y + y) * img_w + region.x) * src_ch;
        const size_t dst_idx = static_cast<size_t>(y) * region.width * dst_ch;
        if (src_channels == dst_channels) {
            for (size_t c = 0, cw = static_cast<size_t>(region.width) * dst_ch; c < cw; ++c) {
                dst[dst_idx + c] = static_cast<float>(image_data[src_idx + c]) * kInv255;
            }
        } else {
            // De-interleave: convert only the leading dst_channels of each
            // source pixel (how an RGBA source feeds an RGB model).
            for (uint32_t x = 0; x < region.width; ++x) {
                const uint8_t* src_px = image_data + src_idx + static_cast<size_t>(x) * src_ch;
                float* dst_px = dst.data() + dst_idx + static_cast<size_t>(x) * dst_ch;
                for (size_t c = 0; c < dst_ch; ++c) {
                    dst_px[c] = static_cast<float>(src_px[c]) * kInv255;
                }
            }
        }
    }
}

// Run-scoped recycle pool for tile float vectors. Lives inside the OOM-restart
// loop of run_tiled_cpu_pipeline so tile-size restarts drop stale larger
// buffers before allocating smaller ones.
struct TileBufferPool {
    std::mutex mutex;
    std::vector<std::vector<float>> free_inputs;
    std::vector<std::vector<float>> free_outputs;

    auto acquire_input(size_t count) -> std::vector<float> {
        std::vector<float> buf;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!free_inputs.empty()) {
                buf = std::move(free_inputs.back());
                free_inputs.pop_back();
            }
        }
        buf.resize(count);
        return buf;
    }

    auto acquire_output(size_t count) -> std::vector<float> {
        std::vector<float> buf;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!free_outputs.empty()) {
                buf = std::move(free_outputs.back());
                free_outputs.pop_back();
            }
        }
        buf.resize(count);
        return buf;
    }

    void release_inputs(std::vector<std::vector<float>>& bufs) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& b : bufs) {
            free_inputs.push_back(std::move(b));
        }
        bufs.clear();
    }

    void release_outputs(std::vector<std::vector<float>>& bufs) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& b : bufs) {
            free_outputs.push_back(std::move(b));
        }
        bufs.clear();
    }
};

// Driver for the host-side tiled pipeline. ExtractFn extracts one tile into a
// recycled float buffer:
//   void(int image_width, int model_channels, const TileRegion&, std::vector<float>&).
// FinalizeFn consumes one completed output row band after blending:
//   void(const float* band_output, const float* band_weight, int row0, int rows).
// Only extraction/blending/finalizing are host work — the engine call inside
// runs on the engine's own device (GPU for a Vulkan engine).
// ReadyQueueCapacity bounds the Load → Proc handoff queue:
//   2 — float path (deeper prefetch keeps the engine fed).
//   1 — u8 path (keeps peak tile-buffer working set low).
// Both paths run two persistent std::jthread stages (load_stage + blend_stage)
// and recycle tile input/output buffers through a run-scoped TileBufferPool.
// `model_channels` is the channel count the engine and the blend work in — the
// model's own count, which is 3 when an RGBA image was split for an RGB model.
// The output accumulator and the engine call both follow it; the FinalizeFn
// maps it back onto the caller's real pixel stride.
template <size_t ReadyQueueCapacity, typename ExtractFn, typename FinalizeFn>
auto run_tiled_cpu_pipeline(TileProcessor& processor, Engine& engine, const std::vector<TileRegion>& initial_regions,
                            const TileConfig& initial_config, int input_width, int input_height, int model_channels,
                            int output_bytes_per_value,
                            const std::function<void(const ProcessingProgress&)>& progress_callback,
                            const std::atomic<bool>& cancel_flag, ExtractFn extract_tile_fn,
                            // Consumes one completed output band: acc/weight are band-local buffers
                            // covering rows [row0, row0 + rows) of the output; the final store/normalize
                            // for those rows happens here. Called from the blend thread while bands
                            // complete, in strict top-to-bottom order.
                            FinalizeFn finalize_fn) -> std::expected<void, TileProcessorError> {
    const int scale_factor = engine.get_scale_factor();
    const int output_width = input_width * scale_factor;
    const int output_height = input_height * scale_factor;

    TileConfig active_config = initial_config;
    active_config.tile_size = std::max(1, active_config.tile_size);
    active_config.overlap =
        std::clamp(active_config.overlap, 0, active_config.tile_size - 1);
    active_config.batch_size = std::max(1, active_config.batch_size);
    std::vector<TileRegion> active_regions = initial_regions;
    bool allow_vulkan_batch_bump = true;

    while (true) {
        // Row-band merging: instead of holding a full-output float accumulator and
        // weight map for the whole run (the dominant allocation on large 4x jobs),
        // output rows are grouped into bands of `band_rows` rows and each tile is
        // blended into the 1..2 bands its output rect intersects. Tiles are laid
        // out row-major and handed to the blend stage strictly in layout order
        // (FIFO batches of consecutive regions), so once a tile is blended, every
        // region intersecting a band whose "last intersecting region" index is ≤
        // that tile's index has been blended — the band is final and can be
        // normalized, written out, and its buffers reused. The live working set is
        // O(band rows × output width × (channels+1) floats) instead of the whole
        // image, while the accumulate/divide/round sequence per pixel is unchanged
        // (same tile order, same weights, same math).
        // Band height, band count, the per-band "last intersecting region" map and
        // the ring size come from band_geometry.hpp, the implementation the GPU
        // pipelines use too — so the ring invariant is unit-tested on the host.
        const auto band_geo =
            band_geometry::compute(active_regions, scale_factor, active_config, output_height);
        const int band_rows = band_geo.band_rows;
        const int band_count = band_geo.band_count;
        // Bands complete in order and a region spans at most max_band_span
        // consecutive bands, so a ring of max_band_span + 1 slots always has a
        // free (flushed) slot for the next band (proof in band_geometry.hpp).
        const std::vector<int>& band_last_region = band_geo.last_region;
        const size_t band_ring_slots = band_geo.ring_slots;
        struct BandSlot {
            int band = -1;  // band index held, -1 = free (flushed or never used)
            std::vector<float> acc;
            std::vector<float> weight;
        };
        std::vector<BandSlot> band_slots(band_ring_slots);
        for (auto& slot : band_slots) {
            slot.acc.assign(
                static_cast<size_t>(band_rows) * static_cast<size_t>(output_width) *
                    static_cast<size_t>(model_channels),
                0.0f);
            slot.weight.assign(
                static_cast<size_t>(band_rows) * static_cast<size_t>(output_width),
                0.0f);
        }
        int next_band_to_flush = 0;

        int init_batch_size = std::max(1, active_config.batch_size);
        if (allow_vulkan_batch_bump && init_batch_size == 1 &&
            engine.current_device() == DeviceType::GPU_VULKAN) {
            // A small implicit batch helps keep GPU busy when callers keep the default batch_size.
            init_batch_size = 2;
        }
        // Proc → blend handoff queue bound (shared with the RAM preflight below).
        constexpr size_t kMaxQueuedBatches = 2;
        static_assert(ReadyQueueCapacity >= 1, "ready queue capacity must be at least 1");

        // Host RAM preflight: band working set + bounded pooled tile working set
        // + the final output buffer the finalize step writes into — refuse with
        // a clean error instead of std::bad_alloc mid-run.
        {
            const auto [total_mb, avail_mb] = engine.get_memory_info();
            if (avail_mb > 0) {
                const size_t max_tile_in_floats =
                    static_cast<size_t>(std::min(active_config.tile_size, input_width)) *
                    static_cast<size_t>(std::min(active_config.tile_size, input_height)) *
                    static_cast<size_t>(model_channels);
                const size_t max_tile_out_floats =
                    max_tile_in_floats * static_cast<size_t>(scale_factor) *
                    static_cast<size_t>(scale_factor);
                const size_t live_input_batches = ReadyQueueCapacity + 2;
                const size_t live_output_batches = ReadyQueueCapacity + kMaxQueuedBatches + 3;
                const size_t tile_pool_bytes =
                    static_cast<size_t>(init_batch_size) *
                    (live_input_batches * max_tile_in_floats +
                     live_output_batches * max_tile_out_floats) *
                    sizeof(float);
                const size_t host_need =
                    band_ring_slots * static_cast<size_t>(band_rows) *
                        static_cast<size_t>(output_width) *
                        (static_cast<size_t>(model_channels) + 1) * sizeof(float) +
                    tile_pool_bytes +
                    static_cast<size_t>(output_width) * static_cast<size_t>(output_height) *
                        static_cast<size_t>(model_channels) *
                        static_cast<size_t>(output_bytes_per_value);
                if (host_need > avail_mb * 1024 * 1024) {
                    return std::unexpected(TileProcessorError{
                        kErrOutOfMemory,
                        std::format("out of host memory: need ~{}MB, available {}MB",
                                    host_need / (1024 * 1024), avail_mb)});
                }
            }
        }

        const bool tta_mode = active_config.tta_mode;
        ProcessingProgress progress;
        progress.total_tiles =
            static_cast<int>(active_regions.size()) * (tta_mode ? tta::kNumTransforms : 1);
        progress.completed_tiles = 0;

        // Atomic because the persistent load_stage thread reads it while
        // the proc thread may downgrade batching to 1 on OOM.
        std::atomic<int> effective_batch_size{init_batch_size};

        // Run-scoped buffer recycle pool declared before blend_stage and
        // load_stage so both threads join before the pool is destroyed (and
        // OOM tile-size restarts drop stale larger buffers before restarting).
        TileBufferPool buffer_pool;

        auto build_batch = [&](size_t start_idx) -> std::optional<BatchWork> {
            if (start_idx >= active_regions.size() || cancel_flag) {
                return std::nullopt;
            }

            const size_t batch_limit = static_cast<size_t>(
                std::max(1, effective_batch_size.load(std::memory_order_relaxed)));
            BatchWork batch;
            batch.begin = start_idx;
            batch.width = active_regions[start_idx].width;
            batch.height = active_regions[start_idx].height;
            batch.end = start_idx + 1;

            while (batch.end < active_regions.size() &&
                   batch.end - start_idx < batch_limit &&
                   active_regions[batch.end].width == batch.width &&
                   active_regions[batch.end].height == batch.height) {
                ++batch.end;
            }

            size_t batch_count = batch.end - batch.begin;
            batch.input_buffers.reserve(batch_count);
            batch.batch_inputs.reserve(batch_count);
            batch.output_buffers.reserve(batch_count);
            batch.batch_outputs.reserve(batch_count);

            for (size_t j = batch.begin; j < batch.end; ++j) {
                const size_t in_count =
                    static_cast<size_t>(active_regions[j].width) *
                    static_cast<size_t>(active_regions[j].height) *
                    static_cast<size_t>(model_channels);
                std::vector<float> in_buf = buffer_pool.acquire_input(in_count);
                extract_tile_fn(input_width, model_channels, active_regions[j], in_buf);
                batch.input_buffers.push_back(std::move(in_buf));
                batch.batch_inputs.push_back(batch.input_buffers.back().data());

                const int tile_out_w = static_cast<int>(active_regions[j].width) * scale_factor;
                const int tile_out_h = static_cast<int>(active_regions[j].height) * scale_factor;
                const size_t out_count =
                    static_cast<size_t>(tile_out_w) * static_cast<size_t>(tile_out_h) *
                    static_cast<size_t>(model_channels);
                batch.output_buffers.push_back(buffer_pool.acquire_output(out_count));
                batch.batch_outputs.push_back(batch.output_buffers.back().data());
            }

            return batch;
        };

        // Proc → blend handoff queue.
        // condition_variable_any so a stage stop wakes the wait regardless of the
        // queue predicate. Producer side is bounded (kMaxQueuedBatches) so slow
        // blending cannot make completed float batches pile up unboundedly.
        std::deque<CompletedBatch> completed_queue;
        std::mutex completed_mutex;
        std::condition_variable_any completed_cv;
        bool process_done = false;
        std::string load_error;
        std::string process_error;
        std::string blend_error;
        // Recovery markers from the engine error that set process_error (same
        // single-writer discipline: the proc stage writes them before
        // process_done, the main thread reads them after the joins).
        bool process_transient_gpu = false;
        bool process_submit_stalled = false;
        bool oom_at_batch1 = false;

        // --- Blend stage (blend/save thread) ---
        // Structured std::jthread stage: if the main thread throws between spawn
        // and the explicit join below, ~jthread() requests stop (waking
        // condition_variable_any) and joins instead of terminating during unwind.
        // The lambda catch-and-records so a throwing stage degrades to a reported
        // error rather than a crash.
        std::jthread blend_stage([&](std::stop_token stop_tok) {
            try {
                std::vector<float> x_weight_scratch;
                std::vector<float> y_weight_scratch;
                while (true) {
                    CompletedBatch completed_batch;
                    {
                        std::unique_lock<std::mutex> lock(completed_mutex);
                        completed_cv.wait(lock, stop_tok, [&]() {
                            return !completed_queue.empty() || process_done;
                        });
                        if (completed_queue.empty()) {
                            // Queue drained and producer done, or stop requested
                            // (cancel / exceptional shutdown): either way, exit.
                            break;
                        }
                        completed_batch = std::move(completed_queue.front());
                        completed_queue.pop_front();
                    }
                    // Hand the slot freed by the pop back to a producer waiting on
                    // the queue bound.
                    completed_cv.notify_one();

                    for (size_t idx = 0; idx < completed_batch.output_buffers.size(); ++idx) {
                        const size_t region_idx = completed_batch.begin + idx;
                        const auto& region = active_regions[region_idx];

                        // Blend the tile into every band its output rect touches.
                        const int64_t tile_top = static_cast<int64_t>(region.y) * scale_factor;
                        const int64_t tile_bottom =
                            tile_top + static_cast<int64_t>(region.height) * scale_factor;
                        const int first_band = static_cast<int>(tile_top / band_rows);
                        const int last_band = static_cast<int>((tile_bottom - 1) / band_rows);
                        for (int b = first_band; b <= last_band; ++b) {
                            BandSlot& slot = band_slots[static_cast<size_t>(b) % band_ring_slots];
                            if (slot.band != b) {
                                // The ring invariant: bands complete (flush) in
                                // order, and each region spans at most
                                // max_band_span bands, so the slot for a band not
                                // yet flushed is never claimed by another band.
                                if (slot.band >= 0) {
                                    throw std::runtime_error(
                                        "tile band ring underflow: slot reuse before flush");
                                }
                                slot.band = b;
                                std::fill(slot.acc.begin(), slot.acc.end(), 0.0f);
                                std::fill(slot.weight.begin(), slot.weight.end(), 0.0f);
                            }
                            blend_tile_rows_impl(
                                completed_batch.output_buffers[idx].data(),
                                slot.acc.data(), slot.weight.data(),
                                output_width, output_height, model_channels,
                                region, scale_factor, active_config.overlap,
                                /*dst_row0=*/b * band_rows,
                                /*dst_rows=*/std::min(band_rows, output_height - b * band_rows),
                                x_weight_scratch, y_weight_scratch);
                        }

                        if (!tta_mode) {
                            progress.completed_tiles++;
                            progress.current_tile_x = region.x;
                            progress.current_tile_y = region.y;
                            if (progress_callback) progress_callback(progress);
                        }

                        // Every region intersecting a band whose last intersecting
                        // region index is ≤ the just-blended index has now been
                        // blended (regions blend strictly in layout order), so
                        // those bands are final: normalize them into the caller's
                        // output and recycle their slots.
                        while (next_band_to_flush < band_count &&
                               band_geometry::is_final(band_last_region, next_band_to_flush,
                                                       static_cast<int>(region_idx))) {
                            const int b = next_band_to_flush++;
                            BandSlot& slot =
                                band_slots[band_geometry::slot_index(b, band_ring_slots)];
                            if (slot.band != b) {
                                throw std::runtime_error(
                                    "tile band flushed before its last region");
                            }
                            const int row0 = b * band_rows;
                            finalize_fn(slot.acc.data(), slot.weight.data(), row0,
                                        std::min(band_rows, output_height - row0));
                            slot.band = -1;
                        }
                    }
                    buffer_pool.release_outputs(completed_batch.output_buffers);
                }
            } catch (const std::exception& e) {
                {
                    std::lock_guard<std::mutex> lock(completed_mutex);
                    blend_error = e.what();
                }
                // The producer waits on completed_queue capacity with blend_error
                // in its predicate; without this notify a full queue would block
                // it forever after the blend stage died.
                completed_cv.notify_all();
            } catch (...) {
                {
                    std::lock_guard<std::mutex> lock(completed_mutex);
                    blend_error = "unknown exception in blend thread";
                }
                completed_cv.notify_all();
            }
        });

        auto record_engine_failure = [&](const EngineError& err, bool is_single_tile_oom) {
            process_error = "Batch processing failed: " + err.message;
            process_transient_gpu = err.transient_gpu;
            process_submit_stalled = err.submit_stalled;
            oom_at_batch1 = is_single_tile_oom;
        };

        auto run_single_tiles = [&](const std::vector<const float*>& inputs,
                                    const std::vector<float*>& outputs,
                                    int tile_w, int tile_h) -> bool {
            for (size_t i = 0; i < inputs.size(); ++i) {
                if (cancel_flag) {
                    return false;
                }
                std::vector<const float*> single_in{inputs[i]};
                std::vector<float*> single_out{outputs[i]};
                auto single_result = engine.process_batch(
                    single_in,
                    single_out,
                    tile_w,
                    tile_h,
                    model_channels,
                    cancel_flag
                );
                if (!single_result.has_value()) {
                    const EngineError& err = single_result.error();
                    const bool retryable_oom = is_oom_error(err) && !err.submit_stalled;
                    record_engine_failure(err, retryable_oom);
                    return false;
                }
            }
            return true;
        };

        auto run_engine_batch_with_oom_fallback = [&](const std::vector<const float*>& inputs,
                                                      const std::vector<float*>& outputs,
                                                      int tile_w, int tile_h) -> bool {
            const int cur_batch_limit = effective_batch_size.load(std::memory_order_relaxed);
            if (cur_batch_limit == 1 && inputs.size() > 1) {
                // Already downgraded to batch_size=1 on an earlier batch; split
                // this prefetched multi-tile batch without incurring another OOM.
                return run_single_tiles(inputs, outputs, tile_w, tile_h);
            }
            auto result = engine.process_batch(
                inputs,
                outputs,
                tile_w,
                tile_h,
                model_channels,
                cancel_flag
            );
            if (!result.has_value()) {
                const EngineError& err = result.error();
                if (is_oom_error(err) && !err.submit_stalled) {
                    effective_batch_size.store(1, std::memory_order_relaxed);
                    if (inputs.size() > 1) {
                        LOG_WARNING("TileProcessor",
                            "Tile batch of {} out of memory, retrying individually with batch_size=1",
                            inputs.size());
                        return run_single_tiles(inputs, outputs, tile_w, tile_h);
                    }
                    record_engine_failure(err, /*is_single_tile_oom=*/true);
                    return false;
                }
                record_engine_failure(err, /*is_single_tile_oom=*/false);
                return false;
            }
            return true;
        };

        // Reusable per-batch TTA scratch buffers (tile-sized only, never full-frame).
        std::vector<std::vector<float>> tta_in_buffers;
        std::vector<std::vector<float>> tta_out_buffers;
        std::vector<const float*> tta_in_ptrs;
        std::vector<float*> tta_out_ptrs;
        // Bounded multi-orientation TTA sub-batch limit: starts at one same-shape
        // 4-orientation group per spatial tile in the batch, and halves on OOM.
        size_t tta_max_subbatch = static_cast<size_t>(std::max(1, init_batch_size)) * 4u;

        auto run_tta_batch_with_oom_fallback = [&](const std::vector<const float*>& inputs,
                                                   const std::vector<float*>& outputs,
                                                   int tile_w, int tile_h) -> bool {
            auto run_slice = [&](auto&& self, size_t offset, size_t count) -> bool {
                if (cancel_flag) {
                    return false;
                }
                const size_t limit = std::max<size_t>(1, tta_max_subbatch);
                if (count > limit) {
                    for (size_t pos = 0; pos < count; ) {
                        const size_t cur_limit = std::max<size_t>(1, tta_max_subbatch);
                        const size_t step = std::min(cur_limit, count - pos);
                        if (!self(self, offset + pos, step)) {
                            return false;
                        }
                        pos += step;
                    }
                    return true;
                }

                std::expected<void, EngineError> result;
                if (offset == 0 && count == inputs.size()) {
                    result = engine.process_batch(
                        inputs, outputs, tile_w, tile_h, model_channels, cancel_flag);
                } else {
                    std::vector<const float*> sub_in(
                        inputs.begin() + static_cast<std::ptrdiff_t>(offset),
                        inputs.begin() + static_cast<std::ptrdiff_t>(offset + count));
                    std::vector<float*> sub_out(
                        outputs.begin() + static_cast<std::ptrdiff_t>(offset),
                        outputs.begin() + static_cast<std::ptrdiff_t>(offset + count));
                    result = engine.process_batch(
                        sub_in, sub_out, tile_w, tile_h, model_channels, cancel_flag);
                }

                if (!result.has_value()) {
                    const EngineError& err = result.error();
                    if (is_oom_error(err) && !err.submit_stalled) {
                        effective_batch_size.store(1, std::memory_order_relaxed);
                        if (count > 1) {
                            const size_t half = std::max<size_t>(1, count / 2);
                            tta_max_subbatch = std::min(tta_max_subbatch, half);
                            LOG_WARNING("TileProcessor",
                                "TTA tile batch of {} out of memory, retrying with sub-batch size {}",
                                count, half);
                            return self(self, offset, half) &&
                                   self(self, offset + half, count - half);
                        }
                        record_engine_failure(err, /*is_single_tile_oom=*/true);
                        return false;
                    }
                    record_engine_failure(err, /*is_single_tile_oom=*/false);
                    return false;
                }
                return true;
            };
            return run_slice(run_slice, 0, inputs.size());
        };

        // Shared batch processing + bounded handoff to blend_stage for both
        // scheduling modes (UseLoadThread and !UseLoadThread). Returns false
        // when the proc loop should break (error, cancel, or blend stopped).
        auto process_batch_step = [&](BatchWork& batch) -> bool {
            const int tile_w = static_cast<int>(batch.width);
            const int tile_h = static_cast<int>(batch.height);
            if (!tta_mode) {
                if (!run_engine_batch_with_oom_fallback(
                        batch.batch_inputs, batch.batch_outputs, tile_w, tile_h)) {
                    return false;
                }
            } else {
                const size_t batch_count = batch.batch_inputs.size();
                const int out_w = tile_w * scale_factor;
                const int out_h = tile_h * scale_factor;
                const size_t in_floats =
                    static_cast<size_t>(tile_w) * static_cast<size_t>(tile_h) *
                    static_cast<size_t>(model_channels);
                const size_t out_floats =
                    static_cast<size_t>(out_w) * static_cast<size_t>(out_h) *
                    static_cast<size_t>(model_channels);

                // Group the 8 dihedral transforms into 2 same-shape batches:
                //   Group 0: {0, 2, 4, 6} -> shape (tile_w, tile_h)
                //   Group 1: {1, 3, 5, 7} -> shape (tile_h, tile_w)
                // Orientation-major ordering guarantees t=0 writes directly into
                // batch.output_buffers before t=2,4,6 accumulate, and t=7 runs
                // last so the final 1/8 scaling is fused into its accumulation.
                constexpr std::array<std::array<int, 4>, 2> kOrientationGroups{{
                    {{0, 2, 4, 6}},
                    {{1, 3, 5, 7}},
                }};
                constexpr float kInvTransforms =
                    1.0f / static_cast<float>(tta::kNumTransforms);
                const auto& last_region = active_regions[batch.end - 1];

                struct TtaItem {
                    int t;
                    size_t tile;
                };
                std::vector<TtaItem> group_items;
                group_items.reserve(4 * batch_count);

                for (const auto& group : kOrientationGroups) {
                    if (cancel_flag) {
                        return false;
                    }
                    const auto [tw, th] = tta::transformed_dims(group[0], tile_w, tile_h);
                    group_items.clear();
                    for (int t : group) {
                        for (size_t i = 0; i < batch_count; ++i) {
                            group_items.push_back(TtaItem{t, i});
                        }
                    }

                    for (size_t chunk_start = 0; chunk_start < group_items.size(); ) {
                        if (cancel_flag) {
                            return false;
                        }
                        const size_t chunk_limit = std::max<size_t>(1, tta_max_subbatch);
                        const size_t chunk_len =
                            std::min(chunk_limit, group_items.size() - chunk_start);

                        size_t scratch_needed = 0;
                        for (size_t k = 0; k < chunk_len; ++k) {
                            if (group_items[chunk_start + k].t != 0) {
                                ++scratch_needed;
                            }
                        }
                        if (tta_in_buffers.size() < scratch_needed) {
                            tta_in_buffers.resize(scratch_needed);
                            tta_out_buffers.resize(scratch_needed);
                        }
                        for (size_t s = 0; s < scratch_needed; ++s) {
                            if (tta_in_buffers[s].size() < in_floats) {
                                tta_in_buffers[s].resize(in_floats);
                            }
                            if (tta_out_buffers[s].size() < out_floats) {
                                tta_out_buffers[s].resize(out_floats);
                            }
                        }

                        tta_in_ptrs.resize(chunk_len);
                        tta_out_ptrs.resize(chunk_len);
                        size_t slot = 0;
                        for (size_t k = 0; k < chunk_len; ++k) {
                            const TtaItem item = group_items[chunk_start + k];
                            if (item.t == 0) {
                                tta_in_ptrs[k] = batch.input_buffers[item.tile].data();
                                tta_out_ptrs[k] = batch.output_buffers[item.tile].data();
                            } else {
                                tta::apply_transform_hwc(
                                    batch.input_buffers[item.tile].data(),
                                    tta_in_buffers[slot].data(),
                                    tile_w, tile_h, model_channels, item.t);
                                tta_in_ptrs[k] = tta_in_buffers[slot].data();
                                tta_out_ptrs[k] = tta_out_buffers[slot].data();
                                ++slot;
                            }
                        }

                        if (!run_tta_batch_with_oom_fallback(
                                tta_in_ptrs, tta_out_ptrs, tw, th)) {
                            return false;
                        }

                        for (size_t k = 0; k < chunk_len; ++k) {
                            const TtaItem item = group_items[chunk_start + k];
                            if (item.t != 0) {
                                const float final_scale =
                                    (item.t == 7) ? kInvTransforms : 1.0f;
                                tta::accumulate_inverse_transform_hwc(
                                    tta_out_ptrs[k],
                                    batch.output_buffers[item.tile].data(),
                                    out_w, out_h, model_channels, item.t, final_scale);
                            }
                            if (item.tile + 1 == batch_count) {
                                progress.completed_tiles += static_cast<int>(batch_count);
                                progress.current_tile_x = last_region.x;
                                progress.current_tile_y = last_region.y;
                                if (progress_callback) {
                                    progress_callback(progress);
                                }
                            }
                        }

                        chunk_start += chunk_len;
                    }
                }
            }

            // Input tile buffers are no longer read after inference finishes:
            // recycle them immediately for load_stage's next batch.
            batch.batch_inputs.clear();
            buffer_pool.release_inputs(batch.input_buffers);

            CompletedBatch completed_batch;
            completed_batch.begin = batch.begin;
            completed_batch.output_buffers = std::move(batch.output_buffers);
            // Bounded handoff: wait while ≥ 2 batches are queued. Blending is
            // slower than inference per batch, and an unbounded queue here let
            // completed float batches pile up without limit on cancel-free
            // long runs; blend pops (and notifies) free slots as it drains.
            {
                std::unique_lock<std::mutex> lock(completed_mutex);
                completed_cv.wait(lock, [&]() {
                    return completed_queue.size() < kMaxQueuedBatches ||
                           blend_stage.get_stop_token().stop_requested() || cancel_flag ||
                           !blend_error.empty();
                });
                const bool can_push = completed_queue.size() < kMaxQueuedBatches &&
                                      !blend_stage.get_stop_token().stop_requested() &&
                                      !cancel_flag && blend_error.empty();
                if (!can_push) {
                    // Blend stage stopped or the run is being cancelled: drop
                    // the batch, the shutdown below reports the cause.
                    return false;
                }
                completed_queue.emplace_back(std::move(completed_batch));
            }
            completed_cv.notify_one();
            return true;
        };

        // --- Three-stage pipeline: Load | Proc | Save ---
        // Load thread extracts tiles into recycled buffers, Proc (main thread)
        // processes via engine, blend thread blends and recycles output buffers.
        // Bounded queues connect stages to keep hardware busy with a bounded
        // memory footprint (ReadyQueueCapacity = 1 for u8, 2 for float).
        constexpr size_t kReadyQueueCapacity = ReadyQueueCapacity;
        std::deque<std::optional<BatchWork>> ready_queue;
        std::mutex ready_mutex;
        std::condition_variable_any ready_cv;
        bool load_done = false;

        // --- Stage 1: Load thread (tile extraction) ---
        // Stop-token-aware wait: an exception on the main thread no longer
        // strands this thread during unwind (~jthread() requests stop and
        // joins, and condition_variable_any wakes the bounded-queue wait).
        std::jthread load_stage([&](std::stop_token stop_tok) {
            size_t next_idx = 0;
            try {
                while (!cancel_flag && !stop_tok.stop_requested()) {
                    auto batch = build_batch(next_idx);
                    if (!batch.has_value()) {
                        break;
                    }
                    next_idx = batch->end;

                    {
                        std::unique_lock<std::mutex> lock(ready_mutex);
                        ready_cv.wait(lock, stop_tok, [&]() {
                            return ready_queue.size() < kReadyQueueCapacity || cancel_flag;
                        });
                        if (cancel_flag || stop_tok.stop_requested()) break;
                        ready_queue.emplace_back(std::move(batch));
                    }
                    ready_cv.notify_one();
                }
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> lock(ready_mutex);
                load_error = e.what();
            } catch (...) {
                std::lock_guard<std::mutex> lock(ready_mutex);
                load_error = "unknown exception in tile-load thread";
            }
            {
                std::lock_guard<std::mutex> lock(ready_mutex);
                load_done = true;
            }
            ready_cv.notify_one();
        });

        // --- Stage 2: Proc (main thread) - process batches through engine ---
        while (!cancel_flag) {
            std::optional<BatchWork> current_batch;
            {
                std::unique_lock<std::mutex> lock(ready_mutex);
                ready_cv.wait(lock, [&]() {
                    return !ready_queue.empty() || load_done || cancel_flag;
                });
                if (cancel_flag || (ready_queue.empty() && load_done)) {
                    break;
                }
                if (!ready_queue.empty()) {
                    current_batch = std::move(ready_queue.front());
                    ready_queue.pop_front();
                }
            }
            ready_cv.notify_one();  // Signal load thread to fill the queue

            if (!current_batch.has_value()) {
                break;
            }

            if (!process_batch_step(*current_batch)) {
                break;
            }
        }

        // Shutdown pipeline: wake load_stage first if it is sleeping on a
        // full ready_queue (e.g. cancelled mid-run before draining).
        {
            std::lock_guard<std::mutex> lock(completed_mutex);
            process_done = true;
        }
        completed_cv.notify_all();
        load_stage.request_stop();
        load_stage.join();
        {
            std::lock_guard<std::mutex> lock(ready_mutex);
            if (!load_error.empty() && process_error.empty()) {
                process_error = "Tile loading failed: " + load_error;
            }
        }

        blend_stage.join();
        {
            std::lock_guard<std::mutex> lock(completed_mutex);
            if (!blend_error.empty() && process_error.empty()) {
                process_error = "Blending failed: " + blend_error;
            }
        }

        // Only restart with smaller tiles if no band has been flushed yet
        // (`next_band_to_flush == 0`, checked after blend_stage.join() so there is
        // no race and streaming sinks never receive duplicate rows).
        const bool can_restart_smaller =
            oom_at_batch1 &&
            !cancel_flag &&
            load_error.empty() &&
            blend_error.empty() &&
            next_band_to_flush == 0 &&
            active_config.tile_size > 32;
        if (can_restart_smaller) {
            const int prev_tile = active_config.tile_size;
            active_config.tile_size = std::max(32, active_config.tile_size / 2);
            active_config.overlap =
                std::min(active_config.overlap, active_config.tile_size / 4);
            active_config.batch_size = 1;
            allow_vulkan_batch_bump = false;
            active_regions =
                processor.compute_tile_layout(input_width, input_height, active_config);
            LOG_WARNING("TileProcessor",
                "Tile processing out of memory at tile_size={} (batch_size=1), restarting with tile_size={}, overlap={}",
                prev_tile, active_config.tile_size, active_config.overlap);
            continue;
        }

        if (!process_error.empty()) {
            return std::unexpected(TileProcessorError{1, process_error,
                                                      process_transient_gpu,
                                                      process_submit_stalled});
        }

        if (cancel_flag) {
            return std::unexpected(TileProcessorError{2, "Processing cancelled"});
        }

        // Safety net for the degenerate no-tile case (empty layout): the blend
        // stage never ran its flush loop, so emit the remaining bands (zero-filled
        // accumulate + caller-side finalize) to keep the full-image finalize
        // contract. On a normal run every band was already flushed in order.
        while (next_band_to_flush < band_count) {
            const int b = next_band_to_flush++;
            BandSlot& slot = band_slots[band_geometry::slot_index(b, band_ring_slots)];
            const int row0 = b * band_rows;
            finalize_fn(slot.acc.data(), slot.weight.data(), row0,
                        std::min(band_rows, output_height - row0));
            // Release like the in-loop flush does: the run is over here, but a slot
            // left marked as held would trip the reuse guard if this tail ever runs
            // before the stages are joined.
            slot.band = -1;
        }
        return {};
    }
}

// Bicubic interpolation kernel (Mitchell-Netravali, B=1/3, C=1/3)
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

// Separable Catmull-Rom bicubic scale of one uint8_t or float32 [0, 1] channel,
// split into "build the horizontal tap table once" and "produce any output row
// range on demand".
//
// Producing rows on demand is what lets the alpha bypass stream: the tile
// pipeline finalizes output bands in flush order, so the alpha channel can be
// scaled band by band into the band being finalized instead of into a
// whole-plane buffer (1 byte per OUTPUT pixel — 36 MB for a 7680x4800 output).
// Nothing is cached across calls and an output row's value depends only on its
// own index and the source rows it taps, so rows produced band-by-band are
// bit-identical to the same rows of a whole-plane call. That invariant is what
// streaming correctness rests on (test_streaming_encode compares a sink run
// against a full-frame run byte for byte).
//
// Operating directly on float32 [0, 1] samples lets 16-bit alpha channels
// bypass neural inference without 8-bit quantization.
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
// Bounded worker pool shared by BicubicRows<uint8_t> and BicubicRows<float>.
// Spawns at most min(hardware_concurrency, 8) - 1 background threads lazily on
// demand and retires idle workers after `idle_timeout_` of inactivity so
// long-lived processes hold 0 idle OS threads between jobs. Concurrent or
// reentrant callers fall back to inline execution on the calling thread without
// blocking or deadlocking.
class BicubicWorkerPool {
public:
    static constexpr size_t kMaxThreads = 8;
    static constexpr std::chrono::milliseconds kDefaultIdleTimeout{30000};

    explicit BicubicWorkerPool(std::chrono::milliseconds idle_timeout = kDefaultIdleTimeout)
        : idle_timeout_(std::max(idle_timeout, std::chrono::milliseconds{1})) {
        const unsigned hw = std::thread::hardware_concurrency();
        const unsigned total = std::clamp(hw == 0 ? 1u : hw, 1u, static_cast<unsigned>(kMaxThreads));
        num_threads_ = static_cast<size_t>(total);
        workers_.reserve(num_threads_ - 1);
    }

    ~BicubicWorkerPool() {
        std::vector<WorkerEntry> to_join;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            for (auto& w : workers_) {
                w.thread.request_stop();
            }
            to_join = std::move(workers_);
            workers_.clear();
        }
        start_cv_.notify_all();
        to_join.clear();
        std::unique_lock<std::mutex> lock(mutex_);
        exit_cv_.wait(lock, [this]() { return running_threads_ == 0; });
    }

    BicubicWorkerPool(const BicubicWorkerPool&) = delete;
    BicubicWorkerPool& operator=(const BicubicWorkerPool&) = delete;

    auto num_threads() const noexcept -> size_t { return num_threads_; }

    void set_idle_timeout(std::chrono::milliseconds timeout) noexcept {
        const auto clamped = std::max(timeout, std::chrono::milliseconds{1});
        {
            std::lock_guard<std::mutex> lock(mutex_);
            idle_timeout_ = clamped;
            ++timeout_generation_;
        }
        start_cv_.notify_all();
    }

    auto idle_timeout() const noexcept -> std::chrono::milliseconds {
        std::lock_guard<std::mutex> lock(mutex_);
        return idle_timeout_;
    }

    auto stats() const noexcept -> detail::BicubicWorkerPoolStats {
        detail::BicubicWorkerPoolStats out{};
        out.max_workers = num_threads_ > 1 ? num_threads_ - 1 : 0;
        std::lock_guard<std::mutex> lock(mutex_);
        out.live_workers = workers_.size();
        out.running_threads = running_threads_;
        return out;
    }

    template <typename Fn>
    void parallel_for(size_t count, Fn&& fn) {
        if (count == 0) {
            return;
        }
        if (num_threads_ <= 1 || count <= 1) {
            for (size_t i = 0; i < count; ++i) {
                fn(i);
            }
            return;
        }

        // Fall back to inline execution if another caller is already using the
        // pool or if a reentrant/nested call happens on the same thread.
        if (busy_.exchange(true, std::memory_order_acquire)) {
            for (size_t i = 0; i < count; ++i) {
                fn(i);
            }
            return;
        }
        struct BusyGuard {
            std::atomic<bool>& flag;
            ~BusyGuard() { flag.store(false, std::memory_order_release); }
        } busy_guard{busy_};

        const size_t active_threads = std::min(num_threads_, count);
        const size_t desired_workers = active_threads - 1;

        auto invoke = [&fn](size_t idx) { fn(idx); };
        auto trampoline = [](void* ctx, size_t idx) {
            (*static_cast<decltype(invoke)*>(ctx))(idx);
        };

        size_t actual_workers = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stop_) {
                ensure_workers_locked(desired_workers);
                actual_workers = std::min(desired_workers, workers_.size());
                if (actual_workers > 0) {
                    task_fn_ = trampoline;
                    task_ctx_ = &invoke;
                    task_count_ = count;
                    next_index_.store(0, std::memory_order_relaxed);
                    active_workers_ = actual_workers;
                    remaining_workers_.store(actual_workers, std::memory_order_relaxed);
                    ++generation_;
                }
            }
        }
        if (actual_workers == 0) {
            for (size_t i = 0; i < count; ++i) {
                invoke(i);
            }
            return;
        }
        start_cv_.notify_all();

        std::exception_ptr caller_exception;
        try {
            for (;;) {
                const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed);
                if (idx >= count) {
                    break;
                }
                invoke(idx);
            }
        } catch (...) {
            caller_exception = std::current_exception();
        }

        if (remaining_workers_.load(std::memory_order_acquire) != 0) {
            std::unique_lock<std::mutex> lock(done_mutex_);
            done_cv_.wait(lock, [this]() {
                return remaining_workers_.load(std::memory_order_acquire) == 0;
            });
        }

        std::exception_ptr worker_exception = std::exchange(worker_exception_, nullptr);
        if (caller_exception) {
            std::rethrow_exception(caller_exception);
        }
        if (worker_exception) {
            std::rethrow_exception(worker_exception);
        }
    }

private:
    struct WorkerEntry {
        uint64_t id = 0;
        std::jthread thread;
    };

    void ensure_workers_locked(size_t target) noexcept {
        while (workers_.size() < target) {
            const uint64_t worker_id = ++next_worker_id_;
            const uint64_t start_gen = generation_;
            ++running_threads_;
            try {
                workers_.push_back(WorkerEntry{
                    worker_id,
                    std::jthread(
                        [this, worker_id, start_gen](std::stop_token st) { worker_loop(st, worker_id, start_gen); }),
                });
            } catch (const std::system_error&) {
                --running_threads_;
                break;
            }
        }
    }

    auto detach_worker_locked(uint64_t worker_id) noexcept -> std::jthread {
        for (size_t i = 0; i < workers_.size(); ++i) {
            if (workers_[i].id == worker_id) {
                std::jthread self = std::move(workers_[i].thread);
                if (i + 1 < workers_.size()) {
                    workers_[i] = std::move(workers_.back());
                }
                workers_.pop_back();
                return self;
            }
        }
        return {};
    }

    void worker_loop(std::stop_token st, uint64_t worker_id, uint64_t seen_gen) noexcept {
        bool detached_on_idle = false;
        std::jthread self_thread;
        for (;;) {
            void (*fn)(void*, size_t) = nullptr;
            void* ctx = nullptr;
            size_t count = 0;
            bool participate = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const uint64_t timeout_gen = timeout_generation_;
                const auto timeout = idle_timeout_;
                const bool woke = start_cv_.wait_for(lock, st, timeout, [this, seen_gen, timeout_gen]() {
                    return stop_ || generation_ != seen_gen || timeout_generation_ != timeout_gen;
                });
                if (stop_ || st.stop_requested()) {
                    break;
                }
                if (generation_ != seen_gen) {
                    seen_gen = generation_;
                    if (active_workers_ > 0) {
                        --active_workers_;
                        participate = true;
                        fn = task_fn_;
                        ctx = task_ctx_;
                        count = task_count_;
                    }
                } else if (timeout_generation_ != timeout_gen) {
                    continue;
                } else if (!woke) {
                    self_thread = detach_worker_locked(worker_id);
                    detached_on_idle = true;
                    break;
                }
            }
            if (!participate) {
                continue;
            }
            try {
                for (;;) {
                    const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= count) {
                        break;
                    }
                    fn(ctx, idx);
                }
            } catch (...) {
                std::lock_guard<std::mutex> lock(done_mutex_);
                if (!worker_exception_) {
                    worker_exception_ = std::current_exception();
                }
            }
            if (remaining_workers_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lock(done_mutex_);
                done_cv_.notify_one();
            }
        }
        if (detached_on_idle && self_thread.joinable()) {
            self_thread.detach();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (--running_threads_ == 0) {
            exit_cv_.notify_all();
        }
    }

    size_t num_threads_ = 1;
    std::atomic<bool> busy_{false};
    mutable std::mutex mutex_;
    std::condition_variable_any start_cv_;
    std::condition_variable exit_cv_;
    std::mutex done_mutex_;
    std::condition_variable done_cv_;
    std::chrono::milliseconds idle_timeout_ = kDefaultIdleTimeout;
    uint64_t timeout_generation_ = 0;
    uint64_t next_worker_id_ = 0;
    size_t running_threads_ = 0;
    bool stop_ = false;
    uint64_t generation_ = 0;
    size_t active_workers_ = 0;
    void (*task_fn_)(void*, size_t) = nullptr;
    void* task_ctx_ = nullptr;
    size_t task_count_ = 0;
    std::atomic<size_t> next_index_{0};
    std::atomic<size_t> remaining_workers_{0};
    std::exception_ptr worker_exception_;
    std::vector<WorkerEntry> workers_;
};

auto bicubic_worker_pool() -> BicubicWorkerPool& {
    static BicubicWorkerPool pool;
    return pool;
}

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
                Sample* drow = dst + static_cast<size_t>(local_begin + local_y) *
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
                    if constexpr (std::is_same_v<Sample, uint8_t>) {
                        if (dst_pixel_stride == 1) {
                            std::memset(drow, 0, dst_w_sz);
                            continue;
                        }
                    }
                    for (size_t dx = 0; dx < dst_w_sz; ++dx) {
                        drow[dx * dst_pixel_stride] = Sample{0};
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

                constexpr float kMaxVal = std::is_same_v<Sample, uint8_t> ? 255.0f : 1.0f;
                for (size_t dx = 0; dx < dst_w_sz; ++dx) {
                    const float val = r0[dx] * wy0 + r1[dx] * wy1 + r2[dx] * wy2 + r3[dx] * wy3;
                    drow[dx * dst_pixel_stride] =
                        static_cast<Sample>(std::clamp(val, 0.0f, kMaxVal));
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

private:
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

// Advance the GPU-tier OOM ladder by one step: drop batch_size to 1 once
// tile_size <= 64, then halve tile_size down to 32 (clamping overlap <=
// tile_size / 4). Returns true if the caller should retry with the updated
// config/regions, or false when the ladder is exhausted and should fall back
// to host-side blending.
auto step_gpu_oom_ladder(
    TileProcessor& processor,
    int input_width,
    int input_height,
    TileConfig& pipeline_config,
    std::vector<TileRegion>& regions
) -> bool {
    if (pipeline_config.tile_size <= 64 && pipeline_config.batch_size > 1) {
        pipeline_config.batch_size = 1;
        LOG_WARNING("TileProcessor",
            "GPU out of memory, retrying tile_size={} with batch_size=1",
            pipeline_config.tile_size);
        return true;
    }
    if (pipeline_config.tile_size <= 32) {
        LOG_WARNING("TileProcessor",
            "GPU out of memory at tile_size={}, falling back to host-side blending (inference device unchanged)",
            pipeline_config.tile_size);
        return false;
    }
    pipeline_config.tile_size = std::max(32, pipeline_config.tile_size / 2);
    pipeline_config.overlap = std::min(pipeline_config.overlap, pipeline_config.tile_size / 4);
    LOG_WARNING("TileProcessor",
        "GPU out of memory, retrying with tile_size={}", pipeline_config.tile_size);
    regions = processor.compute_tile_layout(input_width, input_height, pipeline_config);
    return true;
}

} // namespace

namespace detail {

void set_bicubic_worker_pool_idle_timeout(std::chrono::milliseconds timeout) noexcept {
    bicubic_worker_pool().set_idle_timeout(timeout);
}

auto bicubic_worker_pool_idle_timeout() noexcept -> std::chrono::milliseconds {
    return bicubic_worker_pool().idle_timeout();
}

auto bicubic_worker_pool_stats() noexcept -> BicubicWorkerPoolStats { return bicubic_worker_pool().stats(); }

} // namespace detail

auto TileProcessor::process_image(const float* input_data, float* output_data, int input_width, int input_height,
                                  int channels, Engine& engine, const TileConfig& config,
                                  std::function<void(const ProcessingProgress&)> progress_callback,
                                  const std::atomic<bool>& cancel_flag) -> std::expected<void, TileProcessorError> {
    return process_image_impl(
        input_data, output_data, input_width, input_height, channels, channels,
        engine, config, std::move(progress_callback), cancel_flag, nullptr);
}

auto TileProcessor::process_image_impl(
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
    const DirectAlphaSourceF32* direct_alpha
) -> std::expected<void, TileProcessorError> {

    if (input_data == nullptr || output_data == nullptr) {
        return std::unexpected(TileProcessorError{3, "Null image buffer for processing"});
    }
    if (input_width <= 0 || input_height <= 0 || input_channels <= 0 || output_channels <= 0) {
        return std::unexpected(TileProcessorError{4, "Invalid image dimensions"});
    }

    // One normalized config for every stage. compute_tile_layout clamps the
    // overlap to tile_size-1, so blend_tile must weight that same overlap —
    // passing the raw value let a config with overlap >= tile_size lay out
    // 1-pixel steps but blend them with a whole-tile fade ramp. The tile
    // pipeline_config carries the size the OOM ladder last ran with, so the
    // blend weights always match the regions handed to the host-side stage.
    TileConfig pipeline_config = config;
    pipeline_config.tile_size = std::max(1, pipeline_config.tile_size);
    pipeline_config.overlap =
        std::clamp(pipeline_config.overlap, 0, pipeline_config.tile_size - 1);
    pipeline_config.batch_size = std::max(1, pipeline_config.batch_size);

    auto regions = compute_tile_layout(input_width, input_height, pipeline_config);

    // An RGBA image fed to an RGB model: the alpha channel is not part of the
    // model's input, and the net never emits a 4th channel, so keeping it in
    // the pipeline makes process()'s output-shape check reject every tile
    // ("expected=WxHx4, actual=WxHx3"). Split it instead — the net sees RGB
    // only (a quarter less input staging) and the output's 4th channel is
    // filled from the host-side bicubic below, the same kernel
    // process_image_u8's alpha bypass uses, so both entry points agree.
    const bool alpha_split = (output_channels == 4 && engine.model_input_channels() == 3);
    const int model_channels = alpha_split ? 3 : std::min(input_channels, output_channels);
    const bool channel_mismatch = (input_channels != model_channels || output_channels != model_channels);

    if ((!pipeline_config.tta_mode || engine.supports_gpu_tile_pipeline_tta()) &&
        engine.supports_gpu_tile_pipeline() &&
        !channel_mismatch) {
        if (engine.current_device() == DeviceType::GPU_VULKAN && pipeline_config.batch_size == 1) {
            // Keep the device fed when the caller left the default batch size.
            pipeline_config.batch_size = 2;
        }
        // OOM ladder: shrink the tile (the per-tile working set scales with
        // tile²); when that stops helping, fall through to the host-side tiled
        // pipeline below (which blends with exactly what the ladder ended on;
        // the inference device is unchanged).
        while (true) {
            auto result = engine.process_tiles_gpu(
                input_data,
                output_data,
                input_width,
                input_height,
                model_channels,
                regions,
                pipeline_config,
                progress_callback,
                cancel_flag
            );
            if (result.has_value()) {
                return {};
            }
            if (result.error().submit_stalled || !is_oom_error(result.error())) {
                // Propagate the recovery markers (gpu_retry.hpp): a
                // transient-marked failure stays retryable after a stack
                // rebuild, an unmarked one stays final.
                return std::unexpected(TileProcessorError{1,
                    "GPU tile processing failed: " + result.error().message,
                    result.error().transient_gpu, result.error().submit_stalled});
            }
            if (!step_gpu_oom_ladder(*this, input_width, input_height, pipeline_config, regions)) {
                break;
            }
        }
    }

    const int scale_factor = engine.get_scale_factor();
    const int output_width = input_width * scale_factor;
    const int output_height = input_height * scale_factor;

    // Keep the alpha bypass in float32 [0.0f, 1.0f] so 16-bit RGBA inputs
    // preserve smooth alpha gradients without 8-bit quantization. Rows are
    // produced directly per output band (avoiding a full-frame float alpha
    // scratch buffer) and can read directly from the 1x source on Pass 2.
    std::optional<BicubicRows<float>> alpha_scaler;
    if (alpha_split && scale_factor > 0) {
        if (direct_alpha != nullptr && direct_alpha->data != nullptr &&
            direct_alpha->width > 0 && direct_alpha->height > 0) {
            alpha_scaler.emplace(
                direct_alpha->data,
                static_cast<uint32_t>(direct_alpha->width),
                static_cast<uint32_t>(direct_alpha->height),
                static_cast<uint32_t>(output_width),
                static_cast<uint32_t>(output_height),
                direct_alpha->stride,
                direct_alpha->offset);
        } else {
            alpha_scaler.emplace(
                input_data,
                static_cast<uint32_t>(input_width),
                static_cast<uint32_t>(input_height),
                static_cast<uint32_t>(output_width),
                static_cast<uint32_t>(output_height),
                /*src_stride=*/static_cast<uint32_t>(input_channels),
                /*src_offset=*/3u);
        }
        LOG_INFO("TileProcessor", "Alpha channel bypassed neural network (bicubic float32)");
    }

    // Host-side float path: persistent load thread + bounded ready queue
    // (capacity 2 keeps the engine fed), in-place tile extraction, float normalize.
    return run_tiled_cpu_pipeline</*ReadyQueueCapacity=*/2>(
        *this, engine, regions, pipeline_config, input_width, input_height, model_channels,
        /*output_bytes_per_value=*/4, progress_callback, cancel_flag,
        [&](int image_width, int ch, const TileRegion& region, std::vector<float>& dst) {
            extract_tile_into(input_data, image_width, input_channels, ch, region, dst);
        },
        [&](const float* band_output, const float* band_weight, int row0, int rows) {
            // Finalize one output row band: same per-pixel math as the old
            // whole-image finalize, restricted to [row0, row0+rows). Bands are
            // flushed strictly top-to-bottom, so the global write order and
            // every accumulated value match the unwindowed run bit for bit.
            const size_t band_width = static_cast<size_t>(output_width);
            for (int y = 0; y < rows; ++y) {
                const size_t band_row = static_cast<size_t>(y) * band_width;
                const size_t out_row = static_cast<size_t>(row0 + y) * band_width;
                for (int x = 0; x < output_width; ++x) {
                    const float w = band_weight[band_row + static_cast<size_t>(x)];
                    const size_t src_base = (band_row + static_cast<size_t>(x)) *
                                            static_cast<size_t>(model_channels);
                    const size_t dst_base = (out_row + static_cast<size_t>(x)) *
                                            static_cast<size_t>(output_channels);
                    for (int c = 0; c < model_channels; ++c) {
                        // Unweighted pixels (no tile contributed) stay 0, which
                        // is what the accumulator already held for them.
                        output_data[dst_base + static_cast<size_t>(c)] =
                            w > 1e-6f ? band_output[src_base + static_cast<size_t>(c)] / w : 0.0f;
                    }
                }
            }

            if (alpha_scaler.has_value()) {
                alpha_scaler->scale_rows(
                    output_data +
                        static_cast<size_t>(row0) * band_width * static_cast<size_t>(output_channels) +
                        static_cast<size_t>(output_channels - 1),
                    band_width * static_cast<size_t>(output_channels),
                    static_cast<size_t>(output_channels),
                    static_cast<uint32_t>(row0),
                    static_cast<uint32_t>(rows));
                if (row0 + rows >= output_height) {
                    LOG_INFO("TileProcessor", "Merged bicubic float32 alpha into output");
                }
            }
        });
}

auto TileProcessor::process_image_u8(const uint8_t* input_data, uint8_t* output_data, int input_width, int input_height,
                                     int channels, Engine& engine, const TileConfig& config,
                                     std::function<void(const ProcessingProgress&)> progress_callback,
                                     const std::atomic<bool>& cancel_flag, bool enable_alpha_bicubic,
                                     RowBandSink row_band_sink) -> std::expected<void, TileProcessorError> {
    return process_image_u8_impl(
        input_data, output_data, input_width, input_height, channels, channels,
        engine, config, std::move(progress_callback), cancel_flag,
        enable_alpha_bicubic, std::move(row_band_sink), nullptr);
}

auto TileProcessor::process_image_u8_impl(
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
) -> std::expected<void, TileProcessorError> {
    if (input_data == nullptr || (output_data == nullptr && !row_band_sink)) {
        return std::unexpected(TileProcessorError{3, "Null image buffer for u8 processing"});
    }
    if (input_width <= 0 || input_height <= 0 || input_channels <= 0 || output_channels <= 0) {
        return std::unexpected(TileProcessorError{4, "Invalid image dimensions"});
    }

    // TEST-ONLY injection (UPIX_TEST_INJECT_VK_LOST=1, default off): fail the
    // FIRST process_image_u8 call of the process with a device-lost
    // (transient) signature so the in-process retry can be exercised on a
    // healthy device. Injected above the tier logic on purpose: a deeper
    // one-shot injection would be masked by the tier/host fallbacks, which
    // legitimately succeed on a live device — only the file-level failure
    // reproduces what phenotype A looks like to the batch layer.
    if (const char* inject = std::getenv("UPIX_TEST_INJECT_VK_LOST");
        inject != nullptr && inject[0] == '1') {
        static std::atomic<bool> injected{false};
        if (!injected.exchange(true)) {
            LOG_WARNING("TileProcessor",
                        "TEST-ONLY: injected Vulkan device-lost failure "
                        "(UPIX_TEST_INJECT_VK_LOST)");
            return std::unexpected(TileProcessorError{1,
                "injected device lost (test): Vulkan submit failed (error -4)",
                /*transient_gpu=*/true, /*submit_stalled=*/false});
        }
    }
    // The alpha bypass now scales alpha band by band into the band being
    // finalized (see the finalize lambda), so it streams like any other
    // channel: a sink caller gets 4-channel rows with alpha already merged and
    // needs no whole-frame buffer.

    // Same normalized config as the float path: the blend weights must use the
    // overlap the layout actually applied, and the host-side stage must see the
    // size the OOM ladder ended on.
    TileConfig pipeline_config = config;
    pipeline_config.tile_size = std::max(1, pipeline_config.tile_size);
    pipeline_config.overlap =
        std::clamp(pipeline_config.overlap, 0, pipeline_config.tile_size - 1);
    pipeline_config.batch_size = std::max(1, pipeline_config.batch_size);

    auto regions = compute_tile_layout(input_width, input_height, pipeline_config);

    const int scale_factor = engine.get_scale_factor();
    const int output_width = input_width * scale_factor;
    const int output_height = input_height * scale_factor;

    // Alpha channel bypass for RGBA images: the 3-channel model must not be
    // handed a 4th channel it never emits back (process()'s output-shape check
    // would reject every tile), so the tiles handed to the engine are RGB and
    // alpha is scaled here on the host and merged into the output's 4th
    // channel band by band, in flush order.
    // `enable_alpha_bicubic=false` keeps alpha on the network input path, which
    // only a 4-channel model can consume.
    //
    // In two-pass RGBA mode with alpha bypass:
    //   - Pass 1 runs with input_channels=4, output_channels=3 (strip_input_alpha=true,
    //     merge_output_alpha=false), writing 3-channel RGB directly to mid_image.
    //   - Pass 2 runs with input_channels=3, output_channels=4 and `direct_alpha`
    //     pointing to the original 1x RGBA input (strip_input_alpha=false,
    //     merge_output_alpha=true), reading mid_image directly with zero rgb_input copy
    //     and scaling alpha once directly from 1x -> S^2x.
    const bool merge_output_alpha =
        (output_channels == 4) && enable_alpha_bicubic &&
        (engine.model_input_channels() == 3);
    const int model_channels =
        merge_output_alpha ? 3 : std::min(input_channels, output_channels);
    const bool strip_input_alpha = (input_channels == 4 && model_channels == 3);

    // Only the horizontal tap table is held here (4 floats + 4 indices per
    // output column, built once); the alpha rows are produced on demand from
    // the interleaved input plane, so neither a whole-plane alpha buffer nor a
    // whole-frame output buffer is required for the alpha bypass. Constructed
    // once above the GPU branch so both the GPU adapter and the host fallback
    // reuse it.
    std::optional<BicubicRows<uint8_t>> alpha_scaler;
    if (merge_output_alpha && scale_factor > 0) {
        if (direct_alpha != nullptr && direct_alpha->data != nullptr &&
            direct_alpha->width > 0 && direct_alpha->height > 0) {
            alpha_scaler.emplace(direct_alpha->data,
                                 static_cast<uint32_t>(direct_alpha->width),
                                 static_cast<uint32_t>(direct_alpha->height),
                                 static_cast<uint32_t>(output_width),
                                 static_cast<uint32_t>(output_height),
                                 direct_alpha->stride,
                                 direct_alpha->offset);
        } else {
            alpha_scaler.emplace(input_data,
                                 static_cast<uint32_t>(input_width),
                                 static_cast<uint32_t>(input_height),
                                 static_cast<uint32_t>(output_width),
                                 static_cast<uint32_t>(output_height),
                                 static_cast<uint32_t>(input_channels),
                                 /*src_offset=*/3u);
        }
        LOG_INFO("TileProcessor", "Alpha channel bypassed neural network (bicubic)");
    }

    const bool can_run_gpu_u8 =
        (!pipeline_config.tta_mode || engine.supports_gpu_tile_pipeline_tta()) &&
        engine.supports_gpu_tile_pipeline_u8() &&
        (!row_band_sink || engine.supports_gpu_tile_pipeline_u8_queue()) &&
        (!merge_output_alpha || (scale_factor > 0 && alpha_scaler.has_value()));
    if (can_run_gpu_u8) {
        if (engine.current_device() == DeviceType::GPU_VULKAN && pipeline_config.batch_size == 1) {
            pipeline_config.batch_size = 2;
        }

        // Scoped to the GPU branch so any fallback to the host pipeline frees
        // these buffers before host-side accumulators are allocated.
        std::vector<uint8_t> rgb_input;
        std::vector<uint8_t> rgb_output;
        std::vector<uint8_t> gpu_band_rgba_staging;
        bool gpu_input_ready = true;
        constexpr size_t kMaxSize = std::numeric_limits<size_t>::max();
        if (strip_input_alpha) {
            const size_t w_sz = static_cast<size_t>(input_width);
            const size_t h_sz = static_cast<size_t>(input_height);
            if (w_sz > kMaxSize / h_sz || (w_sz * h_sz) > kMaxSize / 3u) {
                LOG_WARNING("TileProcessor",
                    "Input dimensions overflow 3-channel GPU staging buffer, falling back to host-side banded pipeline");
                gpu_input_ready = false;
            } else {
                const size_t pixel_count = w_sz * h_sz;
                try {
                    rgb_input.resize(pixel_count * 3u);
                    for (size_t i = 0; i < pixel_count; ++i) {
                        const uint8_t* src = input_data + i * 4u;
                        uint8_t* dst = rgb_input.data() + i * 3u;
                        dst[0] = src[0];
                        dst[1] = src[1];
                        dst[2] = src[2];
                    }
                } catch (const std::bad_alloc&) {
                    LOG_WARNING("TileProcessor",
                        "Failed to allocate 3-channel GPU staging buffer, falling back to host-side banded pipeline");
                    rgb_input.clear();
                    gpu_input_ready = false;
                }
            }
        }

        // GPU tier: prefer the banded queue pipeline — row-band accumulators
        // sized by band_geometry.hpp, the same scheme the host pipeline uses
        // and the one the host tests cover — and keep the legacy whole-image
        // u8 pipeline only as the fallback for engines without it. The two
        // tiers used to be called independently (this entry point always took
        // the legacy one), which let them drift.
        //
        // Multi-task vs single-task semantics: the queue scheduler round-robins
        // *tasks* and each task owns its band ring, region cursor and flush
        // order, so a one-task call is the same sequential work the legacy
        // single-image call does — submit batching only changes how many of
        // that task's tiles share a command buffer.
        bool use_queue_tier = engine.supports_gpu_tile_pipeline_u8_queue();

        // OOM ladder (same as the float path): shrink the tile, then blend on
        // the host with only tile-sized GPU work (the inference device is
        // unchanged — this is not a CPU fallback). An OOM keeps the ladder on
        // the banded tier: its working set is the smaller one, so shrinking is
        // what helps; switching tiers would allocate more, not less.
        while (gpu_input_ready) {
            if (use_queue_tier) {
                bool emitted_to_caller_sink = false;
                GPUTileTaskU8 task;
                task.input_data = strip_input_alpha ? rgb_input.data() : input_data;
                task.output_data = merge_output_alpha ? nullptr : output_data;
                task.input_width = input_width;
                task.input_height = input_height;
                task.channels = model_channels;
                task.regions = &regions;
                task.config = pipeline_config;
                task.progress_callback = progress_callback;
                if (merge_output_alpha) {
                    task.row_band_sink = [&](int row0, int rows, const uint8_t* rgb_band) {
                        if (rows <= 0 || rgb_band == nullptr ||
                            row0 < 0 || row0 >= output_height) {
                            return;
                        }
                        const int clamped_rows = std::min(rows, output_height - row0);
                        const size_t band_width = static_cast<size_t>(output_width);
                        const size_t band_pixels =
                            static_cast<size_t>(clamped_rows) * band_width;
                        uint8_t* dst_band = nullptr;
                        if (row_band_sink) {
                            const size_t need = band_pixels * 4u;
                            if (gpu_band_rgba_staging.size() < need) {
                                gpu_band_rgba_staging.resize(need);
                            }
                            dst_band = gpu_band_rgba_staging.data();
                        } else {
                            dst_band = output_data +
                                       static_cast<size_t>(row0) * band_width * 4u;
                        }
                        for (size_t i = 0; i < band_pixels; ++i) {
                            const uint8_t* s = rgb_band + i * 3u;
                            uint8_t* d = dst_band + i * 4u;
                            d[0] = s[0];
                            d[1] = s[1];
                            d[2] = s[2];
                        }
                        alpha_scaler->scale_rows(
                            dst_band + 3u,
                            band_width * 4u,
                            4u,
                            static_cast<uint32_t>(row0),
                            static_cast<uint32_t>(clamped_rows));
                        if (row0 + clamped_rows >= output_height) {
                            LOG_INFO("TileProcessor", "Merged bicubic alpha into output");
                        }
                        if (row_band_sink) {
                            emitted_to_caller_sink = true;
                            row_band_sink(row0, clamped_rows, dst_band);
                        }
                    };
                } else if (row_band_sink) {
                    task.row_band_sink = [&](int row0, int rows, const uint8_t* band_data) {
                        emitted_to_caller_sink = true;
                        row_band_sink(row0, rows, band_data);
                    };
                }
                auto queue_result = engine.process_tiles_gpu_u8_queue({task}, cancel_flag);
                if (queue_result.has_value()) {
                    return {};
                }
                if (queue_result.error().submit_stalled) {
                    // The submit watchdog declared the submit thread
                    // abandoned: the old context is pinned by a detached
                    // thread and every further submit on it could wedge or
                    // fault. Return immediately — no tier fallback, no
                    // shrink ladder, no host-side pipeline.
                    return std::unexpected(TileProcessorError{
                        queue_result.error().code, queue_result.error().message,
                        queue_result.error().transient_gpu,
                        queue_result.error().submit_stalled});
                }
                if (emitted_to_caller_sink) {
                    // At least one band was already delivered to the caller's
                    // streaming sink: neither a tile-shrink retry nor a
                    // fallback may run, because either would emit rows from 0
                    // a second time.
                    if (cancel_flag) {
                        return std::unexpected(TileProcessorError{2, "Processing cancelled"});
                    }
                    return std::unexpected(TileProcessorError{
                        queue_result.error().code, queue_result.error().message,
                        queue_result.error().transient_gpu,
                        queue_result.error().submit_stalled});
                }
                if (!is_oom_error(queue_result.error())) {
                    if (cancel_flag) {
                        // Cancellation is not a tier problem: report it the way
                        // the host pipeline does instead of starting a second
                        // GPU attempt.
                        return std::unexpected(TileProcessorError{2, "Processing cancelled"});
                    }
                    if (row_band_sink) {
                        // The legacy whole-image tier cannot stream: sink tasks
                        // have no frame buffer to hand it. Re-route to the host
                        // banded pipeline below, which honors the sink too.
                        LOG_WARNING("TileProcessor",
                            "banded u8 GPU pipeline failed ({}), falling back to the host-side banded pipeline (streaming sink)",
                            queue_result.error().message);
                        break;
                    }
                    // Genuine capability/dispatch failure, not memory pressure:
                    // retry the same geometry on the legacy tier instead of
                    // failing the job.
                    LOG_WARNING("TileProcessor",
                        "banded u8 GPU pipeline failed ({}), falling back to the whole-image u8 tile pipeline",
                        queue_result.error().message);
                    use_queue_tier = false;
                    continue;
                }
            } else {
                if (row_band_sink) {
                    // The legacy whole-image tier cannot stream.
                    break;
                }
                uint8_t* legacy_dst = output_data;
                if (merge_output_alpha) {
                    const size_t ow_sz = static_cast<size_t>(output_width);
                    const size_t oh_sz = static_cast<size_t>(output_height);
                    if (output_width <= 0 || output_height <= 0 ||
                        ow_sz > kMaxSize / oh_sz || (ow_sz * oh_sz) > kMaxSize / 3u) {
                        LOG_WARNING("TileProcessor",
                            "Output dimensions overflow 3-channel legacy GPU staging buffer, falling back to host-side banded pipeline");
                        break;
                    }
                    const size_t need = ow_sz * oh_sz * 3u;
                    if (rgb_output.size() < need) {
                        try {
                            rgb_output.resize(need);
                        } catch (const std::bad_alloc&) {
                            LOG_WARNING("TileProcessor",
                                "Failed to allocate 3-channel legacy GPU output buffer, falling back to host-side banded pipeline");
                            break;
                        }
                    }
                    legacy_dst = rgb_output.data();
                }
                auto result = engine.process_tiles_gpu_u8(
                    strip_input_alpha ? rgb_input.data() : input_data,
                    legacy_dst,
                    input_width,
                    input_height,
                    model_channels,
                    regions,
                    pipeline_config,
                    progress_callback,
                    cancel_flag
                );
                if (result.has_value()) {
                    if (merge_output_alpha) {
                        const size_t ow_sz = static_cast<size_t>(output_width);
                        const size_t oh_sz = static_cast<size_t>(output_height);
                        const size_t out_pixels = ow_sz * oh_sz;
                        for (size_t i = 0; i < out_pixels; ++i) {
                            const uint8_t* s = rgb_output.data() + i * 3u;
                            uint8_t* d = output_data + i * 4u;
                            d[0] = s[0];
                            d[1] = s[1];
                            d[2] = s[2];
                        }
                        alpha_scaler->scale_rows(
                            output_data + 3u,
                            ow_sz * 4u,
                            4u,
                            0u,
                            static_cast<uint32_t>(output_height));
                        LOG_INFO("TileProcessor", "Merged bicubic alpha into output");
                    }
                    return {};
                }
                if (result.error().submit_stalled) {
                    // Same contract as the queue tier's stall above: final,
                    // no ladder, no host pipeline.
                    return std::unexpected(TileProcessorError{
                        result.error().code, result.error().message,
                        result.error().transient_gpu, result.error().submit_stalled});
                }
                if (!is_oom_error(result.error())) {
                    return std::unexpected(TileProcessorError{1,
                        "GPU u8 tile processing failed: " + result.error().message,
                        result.error().transient_gpu, result.error().submit_stalled});
                }
            }
            if (!step_gpu_oom_ladder(*this, input_width, input_height, pipeline_config, regions)) {
                break;
            }
        }
    }

    // Per-tile host path: extract from u8, convert to float per-tile, process, blend.
    // This avoids the full-image u8→float copy, saving O(W*H*C) float allocation.
    // `scale_factor`, `output_width`, `output_height`, `merge_output_alpha`,
    // `model_channels`, and `alpha_scaler` were computed above before the GPU
    // branch and are reused here.

    // Host-side u8 path: persistent load thread with ready queue capacity 1
    // (per-tile u8→float extraction into recycled buffers keeps memory footprint
    // low), u8 normalize/quantize on the way out.
    // Sink mode: bands are quantized into a reusable band-local staging buffer
    // and handed to the consumer in flush order; the whole-frame output term
    // drops out of the host-memory preflight because there is no frame buffer.
    std::vector<uint8_t> band_u8_staging;
    return run_tiled_cpu_pipeline</*ReadyQueueCapacity=*/1>(
        *this, engine, regions, pipeline_config, input_width, input_height, model_channels,
        /*output_bytes_per_value=*/row_band_sink ? 0 : 1, progress_callback, cancel_flag,
        [&](int image_width, int ch, const TileRegion& region, std::vector<float>& dst) {
            // Per-tile u8→float extraction (avoids full-image float copy);
            // drops the alpha channel when the net only wants RGB.
            extract_tile_u8_into(input_data, image_width, input_channels, ch, region, dst);
        },
        [&](const float* band_output, const float* band_weight, int row0, int rows) {
            // Normalize and convert one output row band to u8, back onto the
            // caller's pixel stride (which is wider than the model's when
            // alpha was split). Same math as the old whole-image finalize,
            // band by band in flush order.
            // Sink mode: destination is a reusable band-local staging buffer
            // (zero-filled, since the skip-unweighted rule below must leave a
            // defined value where no tile contributed), and the finalized
            // rows go straight to the consumer.
            uint8_t* sink_staging = nullptr;
            if (row_band_sink) {
                const size_t need = static_cast<size_t>(rows) * static_cast<size_t>(output_width) *
                                    static_cast<size_t>(output_channels);
                if (band_u8_staging.size() < need) {
                    band_u8_staging.resize(need);
                }
                std::memset(band_u8_staging.data(), 0, need);
                sink_staging = band_u8_staging.data();
            }
            uint8_t* const dst_base_ptr = row_band_sink ? sink_staging : output_data;
            const size_t dst_row0 = row_band_sink ? 0u : static_cast<size_t>(row0);
            const size_t band_width = static_cast<size_t>(output_width);
            for (int y = 0; y < rows; ++y) {
                const size_t band_row = static_cast<size_t>(y) * band_width;
                const size_t out_row = (dst_row0 + static_cast<size_t>(y)) * band_width;
                for (int x = 0; x < output_width; ++x) {
                    const float w = band_weight[band_row + static_cast<size_t>(x)];
                    if (w <= 1e-6f) {
                        continue;
                    }
                    const size_t src_base =
                        (band_row + static_cast<size_t>(x)) * static_cast<size_t>(model_channels);
                    const size_t dst_base =
                        (out_row + static_cast<size_t>(x)) * static_cast<size_t>(output_channels);
                    for (int c = 0; c < model_channels; ++c) {
                        const float v = std::clamp(
                            (band_output[src_base + static_cast<size_t>(c)] / w) * 255.0f,
                            0.0f, 255.0f);
                        dst_base_ptr[dst_base + static_cast<size_t>(c)] = static_cast<uint8_t>(v);
                    }
                }
            }

            // Replace alpha with bicubic-scaled alpha (bypasses the neural
            // network for alpha), produced for THIS band and written straight
            // into the destination's 4th channel — the band staging buffer
            // when streaming, the caller's frame otherwise. Bands are
            // finalized in flush order, so alpha lands in the same rows the
            // whole-frame path would write, with the same per-row kernel
            // result. Logged once, when the last band lands.
            if (alpha_scaler.has_value()) {
                alpha_scaler->scale_rows(
                    dst_base_ptr +
                        dst_row0 * band_width * static_cast<size_t>(output_channels) +
                        static_cast<size_t>(output_channels - 1),
                    band_width * static_cast<size_t>(output_channels),
                    static_cast<size_t>(output_channels),
                    static_cast<uint32_t>(row0), static_cast<uint32_t>(rows));
                if (row0 + rows >= output_height) {
                    LOG_INFO("TileProcessor", "Merged bicubic alpha into output");
                }
            }

            if (row_band_sink) {
                row_band_sink(row0, rows, sink_staging);
            }
        });
}

auto TileProcessor::process_image_u8_multipass(const uint8_t* input_data, uint8_t* output_data, int input_width,
                                               int input_height, int channels, Engine& engine, const TileConfig& config,
                                               bool double_upscale,
                                               std::function<void(const ProcessingProgress&)> progress_callback,
                                               const std::atomic<bool>& cancel_flag, bool enable_alpha_bicubic,
                                               RowBandSink row_band_sink) -> std::expected<void, TileProcessorError> {
    if (!double_upscale) {
        return process_image_u8(
            input_data, output_data, input_width, input_height, channels,
            engine, config, std::move(progress_callback), cancel_flag,
            enable_alpha_bicubic, std::move(row_band_sink));
    }

    if (input_data == nullptr || (output_data == nullptr && !row_band_sink)) {
        return std::unexpected(TileProcessorError{3, "Null image buffer for u8 processing"});
    }
    if (input_width <= 0 || input_height <= 0 || channels <= 0) {
        return std::unexpected(TileProcessorError{4, "Invalid image dimensions"});
    }

    const int scale = engine.get_scale_factor();
    if (scale <= 0) {
        return std::unexpected(TileProcessorError{4, "Invalid model scale factor for two-pass upscaling"});
    }

    const int64_t mid_w64 = static_cast<int64_t>(input_width) * scale;
    const int64_t mid_h64 = static_cast<int64_t>(input_height) * scale;
    if (mid_w64 <= 0 || mid_h64 <= 0 ||
        mid_w64 > std::numeric_limits<int>::max() ||
        mid_h64 > std::numeric_limits<int>::max()) {
        return std::unexpected(TileProcessorError{4, "Intermediate two-pass dimensions exceed integer range"});
    }
    if (mid_w64 > kOutputDimMax || mid_h64 > kOutputDimMax) {
        return std::unexpected(TileProcessorError{
            4,
            std::format("Intermediate two-pass dimensions {}x{} exceed maximum edge limit ({} px)",
                        mid_w64, mid_h64, kOutputDimMax)});
    }
    if (mid_w64 > std::numeric_limits<int64_t>::max() / scale ||
        mid_h64 > std::numeric_limits<int64_t>::max() / scale) {
        return std::unexpected(TileProcessorError{4, "Two-pass output dimensions exceed integer range"});
    }
    const int64_t final_w64 = mid_w64 * scale;
    const int64_t final_h64 = mid_h64 * scale;
    if (final_w64 <= 0 || final_h64 <= 0 ||
        final_w64 > std::numeric_limits<int>::max() ||
        final_h64 > std::numeric_limits<int>::max()) {
        return std::unexpected(TileProcessorError{4, "Two-pass output dimensions exceed integer range"});
    }
    if (final_w64 > kOutputDimMax || final_h64 > kOutputDimMax) {
        return std::unexpected(TileProcessorError{
            4,
            std::format("Two-pass output dimensions {}x{} exceed maximum edge limit ({} px)",
                        final_w64, final_h64, kOutputDimMax)});
    }

    const bool rgba_alpha_bypass =
        (channels == 4) && enable_alpha_bicubic && (engine.model_input_channels() == 3);
    const int mid_channels = rgba_alpha_bypass ? 3 : channels;

    const auto overflows_size = [](int64_t w, int64_t h, int ch) -> bool {
        const uint64_t wu = static_cast<uint64_t>(w);
        const uint64_t hu = static_cast<uint64_t>(h);
        const uint64_t bpp = static_cast<uint64_t>(ch);
        return hu > std::numeric_limits<size_t>::max() / bpp ||
               wu > std::numeric_limits<size_t>::max() / (hu * bpp);
    };
    if (overflows_size(mid_w64, mid_h64, mid_channels) ||
        overflows_size(final_w64, final_h64, channels)) {
        return std::unexpected(TileProcessorError{4, "Two-pass buffer size exceeds addressable memory"});
    }

    if (cancel_flag.load(std::memory_order_relaxed)) {
        return std::unexpected(TileProcessorError{2, "Processing cancelled"});
    }

    const int mid_w = static_cast<int>(mid_w64);
    const int mid_h = static_cast<int>(mid_h64);

    Image mid_image;
    try {
        mid_image = Image(mid_w, mid_h, mid_channels);
    } catch (const std::bad_alloc&) {
        return std::unexpected(TileProcessorError{
            kErrOutOfMemory,
            std::format("Failed to allocate {}x{} intermediate buffer for two-pass upscaling",
                        mid_w, mid_h)});
    }

    TileConfig norm_cfg = config;
    norm_cfg.tile_size = std::max(1, norm_cfg.tile_size);
    norm_cfg.overlap = std::clamp(norm_cfg.overlap, 0, norm_cfg.tile_size - 1);
    norm_cfg.batch_size = std::max(1, norm_cfg.batch_size);
    const int tta_mult = norm_cfg.tta_mode ? tta::kNumTransforms : 1;
    const int pass1_units =
        static_cast<int>(compute_tile_layout(input_width, input_height, norm_cfg).size()) * tta_mult;
    const int pass2_units =
        static_cast<int>(compute_tile_layout(mid_w, mid_h, norm_cfg).size()) * tta_mult;

    int last_reported = 0;
    int pass1_completed = 0;

    std::function<void(const ProcessingProgress&)> pass1_cb;
    if (progress_callback) {
        pass1_cb = [&](const ProcessingProgress& p) {
            const int p1_total = std::max(pass1_units, p.total_tiles);
            ProcessingProgress combined;
            combined.total_tiles = p1_total + pass2_units;
            combined.completed_tiles = std::max(last_reported, std::min(p.completed_tiles, p1_total));
            combined.current_tile_x = p.current_tile_x;
            combined.current_tile_y = p.current_tile_y;
            last_reported = combined.completed_tiles;
            pass1_completed = combined.completed_tiles;
            progress_callback(combined);
        };
    }

    LOG_INFO("TileProcessor", "Two-pass upscale: Pass 1 ({}x{} -> {}x{})",
             input_width, input_height, mid_w, mid_h);
    auto pass1_res = process_image_u8_impl(
        input_data, mid_image.data(), input_width, input_height, channels, mid_channels,
        engine, config, std::move(pass1_cb), cancel_flag,
        rgba_alpha_bypass ? false : enable_alpha_bicubic, RowBandSink{}, nullptr);
    if (!pass1_res.has_value()) {
        return pass1_res;
    }

    if (cancel_flag.load(std::memory_order_relaxed)) {
        return std::unexpected(TileProcessorError{2, "Processing cancelled"});
    }

    const int pass1_base = std::max(pass1_units, pass1_completed);
    std::function<void(const ProcessingProgress&)> pass2_cb;
    if (progress_callback) {
        pass2_cb = [&](const ProcessingProgress& p) {
            const int p2_total = std::max(pass2_units, p.total_tiles);
            ProcessingProgress combined;
            combined.total_tiles = pass1_base + p2_total;
            combined.completed_tiles = std::max(last_reported, pass1_base + p.completed_tiles);
            combined.current_tile_x = p.current_tile_x;
            combined.current_tile_y = p.current_tile_y;
            last_reported = combined.completed_tiles;
            progress_callback(combined);
        };
    }

    LOG_INFO("TileProcessor", "Two-pass upscale: Pass 2 ({}x{} -> {}x{})",
             mid_w, mid_h, static_cast<int>(final_w64), static_cast<int>(final_h64));
    DirectAlphaSourceU8 direct_alpha;
    const DirectAlphaSourceU8* direct_alpha_ptr = nullptr;
    if (rgba_alpha_bypass) {
        direct_alpha.data = input_data;
        direct_alpha.width = input_width;
        direct_alpha.height = input_height;
        direct_alpha.stride = 4u;
        direct_alpha.offset = 3u;
        direct_alpha_ptr = &direct_alpha;
    }
    return process_image_u8_impl(
        mid_image.data(), output_data, mid_w, mid_h, mid_channels, channels,
        engine, config, std::move(pass2_cb), cancel_flag,
        enable_alpha_bicubic, std::move(row_band_sink), direct_alpha_ptr);
}

auto TileProcessor::process_image_u16_multipass(
    const Image& input, Image& output, Engine& engine, const TileConfig& config, bool double_upscale,
    std::function<void(const ProcessingProgress&)> progress_callback,
    const std::atomic<bool>& cancel_flag) -> std::expected<void, TileProcessorError> {
    if (!input.valid()) {
        return std::unexpected(TileProcessorError{3, "Null image buffer for 16-bit processing"});
    }
    const int scale = engine.get_scale_factor();
    if (scale <= 0) {
        return std::unexpected(TileProcessorError{4, "Invalid engine scale factor"});
    }
    const int in_w = input.width();
    const int in_h = input.height();
    const int channels = input.channels();
    if (in_w <= 0 || in_h <= 0 || channels <= 0) {
        return std::unexpected(TileProcessorError{4, "Invalid image dimensions"});
    }

    const int64_t mid_w64 = static_cast<int64_t>(in_w) * scale;
    const int64_t mid_h64 = static_cast<int64_t>(in_h) * scale;
    const int64_t final_w64 = double_upscale ? (mid_w64 * scale) : mid_w64;
    const int64_t final_h64 = double_upscale ? (mid_h64 * scale) : mid_h64;
    if (double_upscale &&
        (mid_w64 <= 0 || mid_h64 <= 0 || final_w64 <= 0 || final_h64 <= 0 ||
         final_w64 > kOutputDimMax || final_h64 > kOutputDimMax)) {
        return std::unexpected(TileProcessorError{
            4,
            std::format("double upscale output {}x{} exceeds limit {}x{}",
                        final_w64, final_h64, kOutputDimMax, kOutputDimMax)});
    }
    if (final_w64 <= 0 || final_h64 <= 0 ||
        final_w64 > std::numeric_limits<int>::max() ||
        final_h64 > std::numeric_limits<int>::max()) {
        return std::unexpected(TileProcessorError{4, "Upscaled output dimensions out of range"});
    }

    const bool rgba_alpha_bypass =
        double_upscale && (channels == 4) && (engine.model_input_channels() == 3);
    const int pass1_channels = rgba_alpha_bypass ? 3 : channels;

    const size_t in_pixels = static_cast<size_t>(in_w) * static_cast<size_t>(in_h);
    const size_t in_samples = in_pixels * static_cast<size_t>(pass1_channels);
    std::vector<float> in_f32;
    std::vector<float> in_alpha_f32;
    try {
        in_f32.resize(in_samples);
        if (rgba_alpha_bypass) {
            in_alpha_f32.resize(in_pixels);
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(TileProcessorError{kErrOutOfMemory, "Out of memory converting 16-bit input"});
    }
    if (rgba_alpha_bypass) {
        if (input.is_16bit()) {
            constexpr float kInv65535 = 1.0f / 65535.0f;
            const uint16_t* src16 = input.data16();
            for (size_t i = 0; i < in_pixels; ++i) {
                const uint16_t* s = src16 + i * 4u;
                float* d = in_f32.data() + i * 3u;
                d[0] = static_cast<float>(s[0]) * kInv65535;
                d[1] = static_cast<float>(s[1]) * kInv65535;
                d[2] = static_cast<float>(s[2]) * kInv65535;
                in_alpha_f32[i] = static_cast<float>(s[3]) * kInv65535;
            }
        } else {
            constexpr float kInv255 = 1.0f / 255.0f;
            const uint8_t* src8 = input.data();
            for (size_t i = 0; i < in_pixels; ++i) {
                const uint8_t* s = src8 + i * 4u;
                float* d = in_f32.data() + i * 3u;
                d[0] = static_cast<float>(s[0]) * kInv255;
                d[1] = static_cast<float>(s[1]) * kInv255;
                d[2] = static_cast<float>(s[2]) * kInv255;
                in_alpha_f32[i] = static_cast<float>(s[3]) * kInv255;
            }
        }
    } else if (input.is_16bit()) {
        constexpr float kInv65535 = 1.0f / 65535.0f;
        const uint16_t* src16 = input.data16();
        for (size_t i = 0; i < in_samples; ++i) {
            in_f32[i] = static_cast<float>(src16[i]) * kInv65535;
        }
    } else {
        constexpr float kInv255 = 1.0f / 255.0f;
        const uint8_t* src8 = input.data();
        for (size_t i = 0; i < in_samples; ++i) {
            in_f32[i] = static_cast<float>(src8[i]) * kInv255;
        }
    }

    std::vector<float> final_f32;
    if (!double_upscale) {
        const size_t out_samples =
            static_cast<size_t>(final_w64) * static_cast<size_t>(final_h64) *
            static_cast<size_t>(channels);
        try {
            final_f32.resize(out_samples);
        } catch (const std::bad_alloc&) {
            return std::unexpected(TileProcessorError{kErrOutOfMemory, "Out of memory allocating 16-bit float output"});
        }
        auto res = process_image(
            in_f32.data(), final_f32.data(), in_w, in_h, channels,
            engine, config, std::move(progress_callback), cancel_flag);
        if (!res.has_value()) {
            return res;
        }
    } else {
        const int mid_w = static_cast<int>(mid_w64);
        const int mid_h = static_cast<int>(mid_h64);
        const size_t mid_samples =
            static_cast<size_t>(mid_w) * static_cast<size_t>(mid_h) *
            static_cast<size_t>(pass1_channels);
        std::vector<float> mid_f32;
        try {
            mid_f32.resize(mid_samples);
        } catch (const std::bad_alloc&) {
            return std::unexpected(TileProcessorError{kErrOutOfMemory, "Out of memory allocating two-pass float intermediate"});
        }

        const int tta_mult = config.tta_mode ? tta::kNumTransforms : 1;
        const int pass1_tiles = static_cast<int>(compute_tile_layout(in_w, in_h, config).size()) * tta_mult;
        const int pass2_tiles = static_cast<int>(compute_tile_layout(mid_w, mid_h, config).size()) * tta_mult;
        const int combined_total = pass1_tiles + pass2_tiles;

        std::function<void(const ProcessingProgress&)> pass1_cb;
        if (progress_callback) {
            pass1_cb = [&](const ProcessingProgress& p) {
                ProcessingProgress combined = p;
                combined.total_tiles = combined_total;
                progress_callback(combined);
            };
        }

        LOG_INFO("TileProcessor", "Two-pass 16-bit upscale: Pass 1 ({}x{} -> {}x{})",
                 in_w, in_h, mid_w, mid_h);
        auto res1 = process_image_impl(
            in_f32.data(), mid_f32.data(), in_w, in_h, pass1_channels, pass1_channels,
            engine, config, std::move(pass1_cb), cancel_flag, nullptr);
        if (!res1.has_value()) {
            return res1;
        }
        in_f32.clear();
        in_f32.shrink_to_fit();

        if (cancel_flag.load()) {
            return std::unexpected(TileProcessorError{2, "Processing cancelled"});
        }

        const size_t final_samples =
            static_cast<size_t>(final_w64) * static_cast<size_t>(final_h64) *
            static_cast<size_t>(channels);
        try {
            final_f32.resize(final_samples);
        } catch (const std::bad_alloc&) {
            return std::unexpected(TileProcessorError{kErrOutOfMemory, "Out of memory allocating two-pass float output"});
        }

        std::function<void(const ProcessingProgress&)> pass2_cb;
        if (progress_callback) {
            pass2_cb = [&](const ProcessingProgress& p) {
                ProcessingProgress combined = p;
                combined.completed_tiles = pass1_tiles + p.completed_tiles;
                combined.total_tiles = combined_total;
                progress_callback(combined);
            };
        }

        LOG_INFO("TileProcessor", "Two-pass 16-bit upscale: Pass 2 ({}x{} -> {}x{})",
                 mid_w, mid_h, static_cast<int>(final_w64), static_cast<int>(final_h64));
        DirectAlphaSourceF32 direct_alpha;
        const DirectAlphaSourceF32* direct_alpha_ptr = nullptr;
        if (rgba_alpha_bypass) {
            direct_alpha.data = in_alpha_f32.data();
            direct_alpha.width = in_w;
            direct_alpha.height = in_h;
            direct_alpha.stride = 1u;
            direct_alpha.offset = 0u;
            direct_alpha_ptr = &direct_alpha;
        }
        auto res2 = process_image_impl(
            mid_f32.data(), final_f32.data(), mid_w, mid_h, pass1_channels, channels,
            engine, config, std::move(pass2_cb), cancel_flag, direct_alpha_ptr);
        if (!res2.has_value()) {
            return res2;
        }
        mid_f32.clear();
        mid_f32.shrink_to_fit();
        in_alpha_f32.clear();
        in_alpha_f32.shrink_to_fit();
    }

    const int final_w = static_cast<int>(final_w64);
    const int final_h = static_cast<int>(final_h64);
    if (!output.valid() || output.width() != final_w || output.height() != final_h ||
        output.channels() != channels || !output.is_16bit()) {
        try {
            output = Image(final_w, final_h, channels, 16);
        } catch (const std::bad_alloc&) {
            return std::unexpected(TileProcessorError{kErrOutOfMemory, "Out of memory allocating 16-bit output image"});
        }
    }
    uint16_t* dst16 = output.data16();
    const size_t out_samples = final_f32.size();
    for (size_t i = 0; i < out_samples; ++i) {
        const float v = std::clamp(final_f32[i], 0.0f, 1.0f);
        dst16[i] = static_cast<uint16_t>(std::lround(v * 65535.0f));
    }
    return {};
}

auto TileProcessor::extract_tile(const float* image_data, int image_width,
                                  int src_channels, int dst_channels,
                                  const TileRegion& region) -> std::vector<float> {
    std::vector<float> tile;
    extract_tile_into(image_data, image_width, src_channels, dst_channels, region, tile);
    return tile;
}

// Per-tile extraction from u8 data with u8→float conversion on-the-fly.
// Avoids the full-image u8→float copy, saving O(W*H*C) float allocation.
auto TileProcessor::extract_tile_u8(const uint8_t* image_data, int image_width,
                                     int src_channels, int dst_channels,
                                     const TileRegion& region) -> std::vector<float> {
    std::vector<float> tile;
    extract_tile_u8_into(image_data, image_width, src_channels, dst_channels, region, tile);
    return tile;
}

auto TileProcessor::blend_tile(const float* tile_data, float* output_data,
                                float* weight_data,
                                int output_width, int output_height, int channels,
                                const TileRegion& region, int scale_factor,
                                int overlap) -> void {
    blend_tile_rows(tile_data, output_data, weight_data,
                    output_width, output_height, channels,
                    region, scale_factor, overlap, /*dst_row0=*/0, /*dst_rows=*/output_height);
}

// `output_data`/`weight_data` represent the output row window
// [dst_row0, dst_row0 + dst_rows) instead of the whole image: writes land at
// (absolute_row - dst_row0) and rows outside the window are skipped. The
// weight ramps still come from the tile's ABSOLUTE position and the full
// image extents (has_top/has_bottom from out_y/out_h), so a windowed call
// accumulates precisely the values the full-image blend would, in the same
// order. With dst_row0 = 0 and dst_rows = output_height this is the exact
// former full-image behavior.
auto TileProcessor::blend_tile_rows(const float* tile_data, float* output_data,
                                     float* weight_data,
                                     int output_width, int output_height, int channels,
                                     const TileRegion& region, int scale_factor,
                                     int overlap, int dst_row0, int dst_rows) -> void {
    std::vector<float> x_weight;
    std::vector<float> y_weight;
    blend_tile_rows_impl(tile_data, output_data, weight_data,
                         output_width, output_height, channels,
                         region, scale_factor, overlap, dst_row0, dst_rows,
                         x_weight, y_weight);
}

// Whole-plane convenience wrapper: the same BicubicRows kernel driven over
// every output row. The streaming path calls BicubicRows::scale_rows directly,
// band by band, and both produce identical bytes for the same rows.
void TileProcessor::bicubic_scale_u8(
    const uint8_t* src, uint32_t src_w, uint32_t src_h,
    uint8_t* dst, uint32_t dst_w, uint32_t dst_h)
{
    if (src == nullptr || dst == nullptr ||
        src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        return;
    }
    const BicubicRows<uint8_t> scaler(src, src_w, src_h, dst_w, dst_h);
    scaler.scale_rows(dst, static_cast<size_t>(dst_w), /*dst_pixel_stride=*/1,
                      /*dst_y0=*/0, dst_h);
}

void TileProcessor::bicubic_scale_f32(
    const float* src, uint32_t src_w, uint32_t src_h,
    float* dst, uint32_t dst_w, uint32_t dst_h)
{
    if (src == nullptr || dst == nullptr ||
        src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        return;
    }
    const BicubicRows<float> scaler(src, src_w, src_h, dst_w, dst_h);
    scaler.scale_rows(dst, static_cast<size_t>(dst_w), /*dst_pixel_stride=*/1,
                      /*dst_y0=*/0, dst_h);
}

} // namespace upix
