#pragma once

// Internal declarations for the Vulkan helper functions shared across the
// split GPU pipeline translation units (ncnn_gpu_pipeline*.cpp).

#include "engine.hpp"
#include "ncnn_engine_impl.hpp"
#include "tile_types.hpp"
#include <platform.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <expected>
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#include <gpu.h>
#include <command.h>
#include <mat.h>
#include <option.h>
#include <chrono>
#include <format>
#include <future>
#include <memory>
#include <string_view>

namespace ncnn {
class Net;
class Pipeline;
} // namespace ncnn
#endif

namespace upix {

class NCNNEngineImpl;

namespace detail {

struct TilePadInfo {
    int in_w = 0;
    int in_h = 0;
    int pad_left = 0;
    int pad_top = 0;
    int pad_right = 0;
    int pad_bottom = 0;
    int tile_x = 0;
    int tile_y = 0;
    // Net input rect (blend-space tile grown by model_prepadding_ on
    // every side): what actually goes into the model. Its internal
    // border crops shrink the output back to in_w x in_h, so every
    // blend / shape check below keeps using the fields above.
    int net_in_w = 0;
    int net_in_h = 0;
    int net_tile_x = 0;
    int net_tile_y = 0;
};

TilePadInfo compute_tile_pad(const TileRegion& region,
                             int input_width,
                             int input_height,
                             int overlap,
                             int scale_factor,
                             int model_prepadding);

// Extract a net-input HWC tile from an interleaved host image into a caller-owned
// buffer (reusing its capacity), replicating (clamping) at the image border when
// `replicate` is true (pre-padding models) or mirroring otherwise.
template <typename T>
void extract_tile_hwc(const T* input_data,
                      int input_width,
                      int input_height,
                      int channels,
                      const TilePadInfo& pad_info,
                      bool replicate,
                      std::vector<T>& tile_input) {
    tile_input.resize(
        static_cast<size_t>(pad_info.net_in_w) *
        static_cast<size_t>(pad_info.net_in_h) * static_cast<size_t>(channels));
    for (int y = 0; y < pad_info.net_in_h; ++y) {
        int src_y = pad_info.net_tile_y + y;
        src_y = replicate
            ? std::clamp(src_y, 0, input_height - 1)
            : (input_height - 1) - std::abs(std::abs(src_y) - (input_height - 1));
        for (int x = 0; x < pad_info.net_in_w; ++x) {
            int src_x = pad_info.net_tile_x + x;
            src_x = replicate
                ? std::clamp(src_x, 0, input_width - 1)
                : (input_width - 1) - std::abs(std::abs(src_x) - (input_width - 1));
            const size_t src_idx =
                (static_cast<size_t>(src_y) * static_cast<size_t>(input_width) +
                 static_cast<size_t>(src_x)) *
                static_cast<size_t>(channels);
            const size_t dst_idx =
                (static_cast<size_t>(y) * static_cast<size_t>(pad_info.net_in_w) +
                 static_cast<size_t>(x)) *
                static_cast<size_t>(channels);
            std::memcpy(
                tile_input.data() + dst_idx,
                input_data + src_idx,
                static_cast<size_t>(channels) * sizeof(T));
        }
    }
}

template <typename T>
std::vector<T> extract_tile_hwc(const T* input_data,
                                int input_width,
                                int input_height,
                                int channels,
                                const TilePadInfo& pad_info,
                                bool replicate) {
    std::vector<T> tile_input;
    extract_tile_hwc(input_data, input_width, input_height, channels, pad_info, replicate,
                     tile_input);
    return tile_input;
}

template <typename T>
struct BatchWork {
    size_t begin = 0;
    size_t end = 0;
    std::vector<std::vector<T>> input_buffers;
};

template <typename T>
auto build_tile_batch(const T* input_data,
                      int input_width,
                      int input_height,
                      int channels,
                      const std::vector<TileRegion>& regions,
                      size_t start_idx,
                      size_t tiles_per_cmd,
                      int overlap,
                      int scale_factor,
                      int model_prepadding,
                      const std::atomic<bool>& cancel_flag,
                      BatchWork<T>&& reuse_batch)
    -> std::optional<BatchWork<T>> {
    if (start_idx >= regions.size() || cancel_flag) {
        return std::nullopt;
    }

    BatchWork<T> batch = std::move(reuse_batch);
    batch.begin = start_idx;
    batch.end = std::min(regions.size(), start_idx + tiles_per_cmd);
    const size_t batch_count = batch.end - batch.begin;
    batch.input_buffers.resize(batch_count);

    const bool replicate = model_prepadding > 0;
    for (size_t idx = 0; idx < batch_count; ++idx) {
        const auto& region = regions[batch.begin + idx];
        const TilePadInfo pad_info = compute_tile_pad(
            region, input_width, input_height, overlap, scale_factor, model_prepadding);
        const size_t tile_in_total =
            static_cast<size_t>(pad_info.in_w) * static_cast<size_t>(pad_info.in_h) *
            static_cast<size_t>(channels);
        if (tile_in_total == 0) {
            return std::nullopt;
        }
        extract_tile_hwc(input_data, input_width, input_height, channels,
                         pad_info, replicate, batch.input_buffers[idx]);
    }

    return batch;
}

template <typename T>
auto build_tile_batch(const T* input_data,
                      int input_width,
                      int input_height,
                      int channels,
                      const std::vector<TileRegion>& regions,
                      size_t start_idx,
                      size_t tiles_per_cmd,
                      int overlap,
                      int scale_factor,
                      int model_prepadding,
                      const std::atomic<bool>& cancel_flag)
    -> std::optional<BatchWork<T>> {
    return build_tile_batch(input_data, input_width, input_height, channels, regions,
                            start_idx, tiles_per_cmd, overlap, scale_factor,
                            model_prepadding, cancel_flag, BatchWork<T>{});
}

// Persistent single-worker batch prefetcher: lazily spawns one std::jthread
// per instance and reuses it across all start()/finish() cycles. Safe to
// destroy with in-flight work (stops and joins the worker before returning).
template <typename T>
class BatchPrefetch {
public:
    BatchPrefetch() = default;
    BatchPrefetch(const BatchPrefetch&) = delete;
    BatchPrefetch& operator=(const BatchPrefetch&) = delete;

    ~BatchPrefetch() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    template <typename Builder>
    void start(Builder&& build_fn) {
        ensure_worker_started();
        if (in_flight_) {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return done_; });
            in_flight_ = false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            task_ = std::forward<Builder>(build_fn);
            result_.reset();
            exc_ = nullptr;
            has_task_ = true;
            done_ = false;
        }
        in_flight_ = true;
        cv_.notify_one();
    }

    auto finish() -> std::optional<BatchWork<T>> {
        if (!in_flight_) {
            return std::nullopt;
        }
        in_flight_ = false;
        std::optional<BatchWork<T>> out;
        std::exception_ptr err;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return done_; });
            out = std::move(result_);
            result_.reset();
            err = std::exchange(exc_, nullptr);
        }
        if (err) {
            std::rethrow_exception(err);
        }
        return out;
    }

private:
    void ensure_worker_started() {
        if (thread_.joinable()) {
            return;
        }
        thread_ = std::jthread([this]() {
            while (true) {
                std::function<std::optional<BatchWork<T>>()> fn;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [this]() { return has_task_ || stop_; });
                    if (stop_) {
                        break;
                    }
                    fn = std::move(task_);
                    task_ = nullptr;
                    has_task_ = false;
                }
                std::optional<BatchWork<T>> res;
                std::exception_ptr err;
                try {
                    res = fn();
                } catch (...) {
                    err = std::current_exception();
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    result_ = std::move(res);
                    exc_ = err;
                    done_ = true;
                }
                cv_.notify_one();
            }
        });
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::function<std::optional<BatchWork<T>>()> task_;
    std::optional<BatchWork<T>> result_;
    std::exception_ptr exc_;
    bool has_task_ = false;
    bool done_ = false;
    bool stop_ = false;
    bool in_flight_ = false;
    std::jthread thread_;
};

struct BlendTileParams {
    int tile_out_inner_w = 0;
    int tile_out_inner_h = 0;
    int channels = 0;
    int out_width = 0;
    int out_height = 0;
    int out_x = 0;
    int out_y = 0;
    int overlap_scaled = 0;
    int tile_out_full_w = 0;
    int tile_out_full_h = 0;
    int src_offset_x = 0;
    int src_offset_y = 0;
    int dst_row0 = 0;
    int clip_y0 = 0;
    int clip_y1 = 0;
    int transform_id = 0;
    float weight_scale = 1.0f;
};

// Populate the 12 tile-geometry fields of BlendTileParams (window fields remain 0).
inline BlendTileParams make_blend_tile_params(const TileRegion& region, const TilePadInfo& pad_info, int channels,
                                              int out_width, int out_height, int overlap, int scale_factor) {
    BlendTileParams p;
    p.tile_out_inner_w = static_cast<int>(region.width) * scale_factor;
    p.tile_out_inner_h = static_cast<int>(region.height) * scale_factor;
    p.channels = channels;
    p.out_width = out_width;
    p.out_height = out_height;
    p.out_x = static_cast<int>(region.x) * scale_factor;
    p.out_y = static_cast<int>(region.y) * scale_factor;
    p.overlap_scaled = overlap * scale_factor;
    p.tile_out_full_w = pad_info.in_w * scale_factor;
    p.tile_out_full_h = pad_info.in_h * scale_factor;
    p.src_offset_x = pad_info.pad_left * scale_factor;
    p.src_offset_y = pad_info.pad_top * scale_factor;
    return p;
}

// Convert a tile's BlendTileParams into the post-TTA-accumulation blend params
// that read directly from the even-width per-tile scratch accumulator
// `tta_tile_acc` with identity orientation and unit weight scale.
inline BlendTileParams make_tta_blend_params(const BlendTileParams& base, int acc_w, int acc_h) {
    BlendTileParams p = base;
    p.tile_out_full_w = acc_w;
    p.tile_out_full_h = acc_h;
    p.src_offset_x = 0;
    p.src_offset_y = 0;
    p.transform_id = 0;
    p.weight_scale = 1.0f;
    return p;
}

// Compute adaptive per-submit tile chunk budget for the banded GPU pipelines
// (u8 queue and float). Under TTA, each tile retains only one per-tile scratch
// accumulator (instead of 8 out_gpu outputs) while still executing 8 inference
// passes, so VRAM and pixel caps restore multi-tile chunking on >=256px tiles
// while keeping per-chunk dispatch counts and VRAM bounds safe.
constexpr size_t compute_gpu_chunk_submit_budget(size_t max_keepalive_per_tile, size_t max_tile_in_pixels,
                                                 size_t avail_mb, size_t layer_count, bool any_tta,
                                                 size_t tta_num_transforms = 8) noexcept {
    const size_t safe_keepalive = std::max<size_t>(1, max_keepalive_per_tile);
    const size_t safe_pixels = std::max<size_t>(1, max_tile_in_pixels);
    const size_t safe_layers = std::max<size_t>(1, layer_count);
    const size_t avail_bytes = (avail_mb > 0 ? avail_mb : size_t{1024}) * 1024ull * 1024ull;
    const size_t chunk_vram_cap = std::min<size_t>(256ull * 1024ull * 1024ull, avail_bytes / 4);
    const size_t tta_scale = any_tta ? std::max<size_t>(1, tta_num_transforms) : size_t{1};
    const size_t min_cap = any_tta ? size_t{1} : size_t{2};
    const size_t max_cap = any_tta ? size_t{4} : size_t{16};
    const size_t vram_tiles_cap = std::clamp<size_t>(chunk_vram_cap / safe_keepalive, min_cap, max_cap);
    const size_t dispatch_cap =
        std::clamp<size_t>(8000 / (safe_layers * tta_scale), any_tta ? size_t{1} : size_t{4}, max_cap);
    const size_t pixel_cap = std::clamp<size_t>((size_t{512} * 1024) / safe_pixels, min_cap, max_cap);
    return std::min({vram_tiles_cap, dispatch_cap, pixel_cap});
}

// Partition tile indices into 4 disjoint parity passes (gx % 2, gy % 2) when
// overlap > 0, or place all indices in pass 0 when overlap <= 0.
std::array<std::vector<size_t>, 4> partition_disjoint_tile_passes(
    const std::vector<TileRegion>& regions, const TileConfig& config);

constexpr size_t max_tiles_per_submit_for_heap(size_t heap_budget_mb) noexcept {
    return (heap_budget_mb > 2000) ? 64u : 16u;
}

// Enable direct-staging layout shaders only on unified-memory integrated GPUs
// (ncnn::GpuInfo::type() == 1 with a DEVICE_LOCAL | HOST_VISIBLE memory type),
// unless overridden by UPIX_GPU_DIRECT_STAGING ("0" or "1") for diagnostics.
bool should_use_direct_staging_shaders_from(int device_type, bool has_unified_memory,
                                            const char* env_value_or_null) noexcept;

// Single-image and multi-task u8 queue runs submit chunks through a single
// FIFO WatchdogSubmitter worker, so cross-chunk band-slot overlap cannot occur
// and 1x `base_ring_slots` suffices for all task counts.
constexpr size_t u8_queue_band_ring_slots(size_t /*task_count*/, size_t base_ring_slots, int /*band_count*/) noexcept {
    return base_ring_slots;
}

// Exact resident device VRAM for one u8_queue task: 1x band_geo.ring_slots
// of float accumulator + weight map (+ device-local packed u8 band output when
// direct-staging layout shaders are disabled) plus the u8 input upload.
constexpr size_t u8_queue_task_resident_bytes(size_t input_width, size_t input_height, size_t out_width,
                                              size_t out_height, size_t channels, size_t band_rows,
                                              size_t base_ring_slots, int band_count, size_t task_count = 1,
                                              bool use_direct_staging = true, size_t input_channels = 0,
                                              size_t output_channels = 0) noexcept {
    const size_t in_ch = (input_channels > 0) ? input_channels : channels;
    const size_t out_ch = (output_channels > 0) ? output_channels : channels;
    const size_t max_band_rows = std::min(band_rows, out_height);
    const size_t band_acc_elems = max_band_rows * out_width * channels;
    const size_t band_weight_elems = max_band_rows * out_width;
    const size_t band_u8_words = use_direct_staging ? size_t{0} : (max_band_rows * out_width * out_ch + 3u) / 4u;
    const size_t ring_slots = u8_queue_band_ring_slots(task_count, base_ring_slots, band_count);
    const size_t in_bytes = input_width * input_height * in_ch;
    return ring_slots * (band_acc_elems + band_weight_elems + band_u8_words) * 4u + in_bytes;
}

// Model-aware per-tile working-set multiplier tiered by graph layer_count.
// Heavy RRDB graphs (>= 600 layers, or unknown layer_count == 0) keep the
// conservative 64ch x 16-blob estimate; mid-size graphs (200..599 layers) and
// compact/SPAN graphs (< 200 layers) use smaller multipliers so mid-VRAM GPUs
// do not unnecessarily halve tiles or under-fill coalesced batches.
struct TileWorkingSetTier {
    size_t feature_channels = 64;
    size_t live_blobs = 16;
};

constexpr TileWorkingSetTier tile_working_set_tier_for_layers(size_t layer_count) noexcept {
    if (layer_count == 0 || layer_count >= 600) {
        return {64u, 16u};
    }
    if (layer_count >= 200) {
        return {64u, 8u};
    }
    return {48u, 6u};
}

constexpr size_t tile_working_set_bytes_for_layers(int tile_size, int overlap, int batch_size, int channels,
                                                   int prepadding, size_t layer_count) noexcept {
    const auto tier = tile_working_set_tier_for_layers(layer_count);
    const double t = static_cast<double>(std::max(1, tile_size)) + 2.0 * static_cast<double>(std::max(0, overlap)) +
                     2.0 * static_cast<double>(std::max(0, prepadding));
    const double batch = static_cast<double>(std::max(1, batch_size));
    const double feature_bytes_per_px =
        static_cast<double>(tier.feature_channels) * 2.0 * static_cast<double>(tier.live_blobs);
    const double io_bytes_per_px = static_cast<double>(std::max(1, channels)) * 2.0;
    return static_cast<size_t>(t * t * (feature_bytes_per_px + io_bytes_per_px) * batch);
}

// VRAM- and model-aware tile size recommendation. Preserves the 128px cap for
// heavy RRDB graphs (layer_count >= 600) and shrinks until the tiered per-tile
// feature-map working set fits within 1/8 of heap_budget_mb.
constexpr int recommend_tile_size(size_t heap_budget_mb, bool is_mobile_gpu, size_t layer_count,
                                  int model_prepadding = 0) noexcept {
    int tilesize = 32;
    if (heap_budget_mb > 6000 && !is_mobile_gpu) {
        tilesize = 384;
    } else if (heap_budget_mb > 2800) {
        tilesize = is_mobile_gpu ? 160 : 256;
    } else if (heap_budget_mb > 1600) {
        tilesize = is_mobile_gpu ? 128 : 192;
    } else if (heap_budget_mb > 800) {
        tilesize = is_mobile_gpu ? 96 : 128;
    } else if (heap_budget_mb > 200) {
        tilesize = 64;
    } else {
        tilesize = 32; // extremely constrained
    }

    if (layer_count >= 600 && tilesize > 128) {
        tilesize = 128;
    }

    const auto tier = tile_working_set_tier_for_layers(layer_count);
    const double feature_bytes_per_px =
        static_cast<double>(tier.feature_channels) * 2.0 * static_cast<double>(tier.live_blobs);
    while (tilesize > 32) {
        const double t =
            static_cast<double>(tilesize) + 2.0 * 16.0 + 2.0 * static_cast<double>(std::max(0, model_prepadding));
        const double working_set_mb = t * t * feature_bytes_per_px * 2.0 / (1024.0 * 1024.0);
        if (working_set_mb <= static_cast<double>(heap_budget_mb) / 8.0) {
            break;
        }
        tilesize /= 2;
    }
    return tilesize;
}

// Coalesced u8 queue tasks allocate per-task resident buffers (input + band
// ring) while sharing one VkPipelineContext blob allocator for sequential tile
// inference. Total preflight VRAM is therefore the sum of per-task resident
// bytes plus the single largest tile working set across the batch.
struct U8QueueVramBudget {
    size_t resident_bytes = 0;
    size_t max_working_set_bytes = 0;

    constexpr void add_task(size_t task_resident_bytes, size_t task_working_set_bytes) noexcept {
        resident_bytes += task_resident_bytes;
        max_working_set_bytes = std::max(max_working_set_bytes, task_working_set_bytes);
    }

    constexpr size_t total_bytes() const noexcept { return resident_bytes + max_working_set_bytes; }
};

// Separates whole-image input upload staging (allocated on vk_ctx) from
// per-band output download staging (allocated on chunk slot_vk_ctx[0..1]) so
// chunk slots retain warm band staging buffers even when whole-image input
// exceeds gpu_staging_retention_budget_bytes().
struct U8QueueStagingBudget {
    size_t input_staging_bytes = 0;
    size_t slot_staging_bytes = 0;

    constexpr void add_task(size_t in_total_bytes, size_t band_u8_words) noexcept {
        input_staging_bytes += (in_total_bytes + 3u) & ~size_t(3u);
        slot_staging_bytes += band_u8_words * 4u;
    }
};

struct PipelineStagingBytes {
    size_t main_ctx_bytes = 0;
    size_t slot_ctx_bytes = 0;
};

constexpr PipelineStagingBytes compute_float_tile_staging_bytes(bool use_gpu_crop, size_t in_total_full,
                                                                size_t band_acc_elems) noexcept {
    const size_t band_bytes = band_acc_elems * sizeof(float);
    if (use_gpu_crop) {
        return {in_total_full * sizeof(float), band_bytes};
    }
    return {band_bytes, 0};
}

inline void report_tile_progress_step(const TileRegion& region, ProcessingProgress& progress,
                                      const std::function<void(const ProcessingProgress&)>& progress_callback) {
    progress.completed_tiles++;
    progress.current_tile_x = region.x;
    progress.current_tile_y = region.y;
    if (progress_callback) progress_callback(progress);
}

inline void report_tile_progress_range(const std::vector<TileRegion>& regions, size_t begin, size_t end,
                                       ProcessingProgress& progress,
                                       const std::function<void(const ProcessingProgress&)>& progress_callback) {
    for (size_t i = begin; i < end; ++i) report_tile_progress_step(regions[i], progress, progress_callback);
}

inline void report_tile_progress_indexed(const std::vector<TileRegion>& regions, const std::vector<size_t>& indices,
                                         size_t begin, size_t end, ProcessingProgress& progress,
                                         const std::function<void(const ProcessingProgress&)>& progress_callback) {
    for (size_t i = begin; i < end; ++i) report_tile_progress_step(regions[indices[i]], progress, progress_callback);
}

template <typename T, typename ProcessBatchFn>
auto run_prefetched_tile_batches(const T* input_data, int input_width, int input_height, int channels,
                                 const std::vector<TileRegion>& regions, const TileConfig& config, int scale_factor,
                                 int model_prepadding, const std::atomic<bool>& cancel_flag,
                                 ProcessBatchFn&& process_batch) -> std::expected<void, EngineError> {
    const size_t tiles_per_cmd = static_cast<size_t>(std::max(1, config.batch_size));
    auto build_batch = [&](size_t start_idx, BatchWork<T>&& storage) {
        return build_tile_batch(input_data, input_width, input_height, channels, regions, start_idx, tiles_per_cmd,
                                config.overlap, scale_factor, model_prepadding, cancel_flag, std::move(storage));
    };
    // Declare spare_batch before prefetch so ~BatchPrefetch() joins before spare_batch is destroyed.
    BatchWork<T> spare_batch;
    BatchPrefetch<T> prefetch;
    auto current_batch = build_batch(0, BatchWork<T>{});
    while (current_batch.has_value()) {
        if (current_batch->end < regions.size()) {
            const size_t next_start = current_batch->end;
            prefetch.start([&, next_start]() { return build_batch(next_start, std::move(spare_batch)); });
        }
        if (auto res = process_batch(*current_batch); !res.has_value()) return std::unexpected(res.error());
        auto next_batch = prefetch.finish();
        spare_batch = std::move(*current_batch);
        current_batch = std::move(next_batch);
    }
    return {};
}

#if NCNN_VULKAN
// Acquires blob + staging allocators, owns VkAllocGuard, and wires ncnn::Option.
struct VkPipelineContext {
    ncnn::VkAllocator* blob = nullptr;
    ncnn::VkAllocator* staging = nullptr;
    VkAllocGuard alloc_guard;
    ncnn::Option opt;

    VkPipelineContext(ncnn::VulkanDevice* vkdev, const ncnn::Option& base_opt,
                      size_t staging_pass_bytes = std::numeric_limits<size_t>::max())
        : blob(acquire_budgeted_blob_allocator(vkdev)), staging(vkdev->acquire_staging_allocator()),
          alloc_guard(vkdev, blob, staging, staging_pass_bytes), opt(base_opt) {
        opt.blob_vkallocator = blob;
        opt.workspace_vkallocator = blob;
        opt.staging_vkallocator = staging;
    }
    VkPipelineContext(const VkPipelineContext&) = delete;
    VkPipelineContext& operator=(const VkPipelineContext&) = delete;
    void disarm() { alloc_guard.dev = nullptr; }
};

NetIoIndexes resolve_net_io_indexes(const ncnn::Net& net);

struct ExtractUnpackOptions {
    int input_error_code = 207;
    int extract_error_code = 208;
    int shape_error_code = 209;
    int unpack_error_code = 211;
    const char* unpack_error_message = "Vulkan output unpacking failed";
    const std::atomic<bool>* cancel_flag = nullptr;
    std::vector<ncnn::VkMat>* unpack_keepalive = nullptr;
};

auto extract_and_unpack_tile(ncnn::Net& net, ncnn::VulkanDevice* vkdev, ncnn::VkCompute& cmd,
                             ncnn::VkAllocator* blob_vkallocator, ncnn::VkAllocator* staging_vkallocator,
                             const ncnn::Option& opt, const NetIoIndexes& io, const ncnn::VkMat& in_gpu_chw,
                             int expected_w, int expected_h, int expected_c,
                             const ExtractUnpackOptions& options = {}) -> std::expected<ncnn::VkMat, EngineError>;

std::shared_ptr<ncnn::Pipeline> acquire_custom_pipeline(
    const ncnn::VulkanDevice* vkdev,
    const ncnn::Option& opt,
    CustomShader shader,
    const char* src,
    int local_size_x,
    int local_size_y = 1,
    int local_size_z = 1);

void record_clear_acc_weight(ncnn::VkCompute& cmd,
                             const ncnn::Pipeline* clear_pipeline,
                             const ncnn::VkMat& acc,
                             int acc_elems,
                             const ncnn::VkMat& weight,
                             int weight_elems);

void record_crop_to_chw(ncnn::VkCompute& cmd, const ncnn::Pipeline* crop_pipeline, const ncnn::VkMat& in_gpu_full,
                        const ncnn::VkMat& in_gpu_chw, int input_width, int input_height, int channels,
                        const TilePadInfo& pad_info, bool border_replicate, int transform_id = 0, int src_channels = 0);

void record_normalize_quantize_by_weight(ncnn::VkCompute& cmd, const ncnn::Pipeline* normalize_quantize_pipeline,
                                         const ncnn::VkMat& acc, const ncnn::VkMat& weight, const ncnn::VkMat& out_u8,
                                         int total_pixels, int channels, int out_channels = 0);

void record_hwc_to_chw(ncnn::VkCompute& cmd,
                       const ncnn::Pipeline* hwc_to_chw_pipeline,
                       const ncnn::VkMat& in_gpu_hwc,
                       const ncnn::VkMat& in_gpu_chw,
                       int width,
                       int height,
                       int channels);

void record_hwc_u8_to_chw(ncnn::VkCompute& cmd,
                          const ncnn::Pipeline* hwc_u8_to_chw_pipeline,
                          const ncnn::VkMat& in_gpu_hwc_u8,
                          const ncnn::VkMat& in_gpu_chw,
                          int width,
                          int height,
                          int channels);

void record_chw_to_hwc(ncnn::VkCompute& cmd,
                       const ncnn::Pipeline* chw_to_hwc_pipeline,
                       const ncnn::VkMat& in_gpu_chw,
                       const ncnn::VkMat& out_gpu_hwc,
                       int width,
                       int height,
                       int channels);

void record_chw_to_hwc_u8(ncnn::VkCompute& cmd,
                          const ncnn::Pipeline* chw_to_hwc_u8_pipeline,
                          const ncnn::VkMat& in_gpu_chw,
                          const ncnn::VkMat& out_gpu_hwc_u8,
                          int width,
                          int height,
                          int channels);

void record_blend_tile(ncnn::VkCompute& cmd,
                       const ncnn::Pipeline* blend_pipeline,
                       const ncnn::VkMat& out_gpu,
                       const ncnn::VkMat& acc,
                       const ncnn::VkMat& weight,
                       const BlendTileParams& params);

auto allocate_tta_tile_acc(int tile_out_inner_w, int tile_out_inner_h, int channels,
                           ncnn::VkAllocator* blob_vkallocator) -> std::expected<ncnn::VkMat, EngineError>;

void record_accumulate_tta_tile(ncnn::VkCompute& cmd, const ncnn::Pipeline* accumulate_pipeline,
                                const ncnn::VkMat& out_gpu, const ncnn::VkMat& tta_tile_acc,
                                const BlendTileParams& params, int transform_id, bool accumulate, float scale);

struct ExtractedTile {
    ncnn::VkMat out_gpu;
    BlendTileParams blend_params;
};

auto extract_tile_for_blend(ncnn::Net& net, ncnn::VulkanDevice* vkdev, ncnn::VkCompute& cmd,
                            const VkPipelineContext& vk_ctx, const NetIoIndexes& io, const ncnn::VkMat& in_gpu_chw,
                            const TileRegion& region, const TilePadInfo& pad_info, int channels, int out_width,
                            int out_height, int overlap, int scale_factor, int transform_id = 0,
                            float weight_scale = 1.0f, std::vector<ncnn::VkMat>* unpack_keepalive = nullptr)
    -> std::expected<ExtractedTile, EngineError>;

struct PreparedTile {
    TilePadInfo pad_info;
    ncnn::VkMat in_gpu_chw;
};

auto allocate_tile_net_input(const TileRegion& region, int input_width, int input_height, int channels, int overlap,
                             int scale_factor, int model_prepadding, size_t in_elemsize,
                             ncnn::VkAllocator* blob_vkallocator) -> std::expected<PreparedTile, EngineError>;

auto prepare_gpu_crop_tile(ncnn::VkCompute& cmd, const ncnn::Pipeline* crop_pipeline, const ncnn::VkMat& in_gpu_full,
                           const TileRegion& region, int input_width, int input_height, int channels, int overlap,
                           int scale_factor, int model_prepadding, size_t in_elemsize,
                           ncnn::VkAllocator* blob_vkallocator) -> std::expected<PreparedTile, EngineError>;

bool should_use_direct_staging_shaders(const ncnn::GpuInfo& info) noexcept;

bool stage_raw_input_direct(ncnn::VkAllocator* staging_vkallocator, const void* bytes, size_t total_bytes,
                            size_t elemsize, ncnn::VkMat& dst);

bool stage_u8_input_direct(ncnn::VkAllocator* staging_vkallocator, const uint8_t* bytes, size_t total,
                           ncnn::VkMat& dst);

bool stage_raw_input(ncnn::VkCompute& cmd,
                     ncnn::VkAllocator* staging_vkallocator,
                     const void* bytes,
                     size_t total_bytes,
                     size_t elemsize,
                     ncnn::Option& opt,
                     ncnn::VkMat& dst,
                     std::vector<ncnn::VkMat>& keepalive);

bool stage_u8_input(ncnn::VkCompute& cmd,
                    ncnn::VkAllocator* staging_vkallocator,
                    const uint8_t* bytes,
                    size_t total,
                    ncnn::Option& opt,
                    ncnn::VkMat& dst,
                    std::vector<ncnn::VkMat>& keepalive);

bool stage_raw_input_for_device(ncnn::VkCompute* cmd, ncnn::VkAllocator* staging_vkallocator, const void* bytes,
                                size_t total_bytes, size_t elemsize, ncnn::Option& opt, ncnn::VkMat& dst,
                                std::vector<ncnn::VkMat>* keepalive, bool use_direct_staging);

bool stage_u8_input_for_device(ncnn::VkCompute* cmd, ncnn::VkAllocator* staging_vkallocator, const uint8_t* bytes,
                               size_t total, ncnn::Option& opt, ncnn::VkMat& dst, std::vector<ncnn::VkMat>* keepalive,
                               bool use_direct_staging);

ncnn::Mat record_u8_download(ncnn::VkCompute& cmd, const ncnn::VkMat& gpu_u8, ncnn::Option& opt);

size_t full_output_gpu_bytes(size_t out_width, size_t out_height, int channels,
                             bool with_u8_staging);

size_t tile_working_set_bytes(const TileConfig& config, int channels, int prepadding, size_t layer_count = 0);

auto check_gpu_memory_budget(const NCNNEngineImpl& engine, size_t need_bytes,
                             std::string_view what) -> std::optional<EngineError>;

auto check_vkmat_allocated(const ncnn::VkMat& mat, std::string_view what)
    -> std::optional<EngineError>;

template <typename T>
auto prepare_cpu_crop_tile(ncnn::VkCompute& cmd, const ncnn::Pipeline* hwc_to_chw_pipeline, const T* tile_input_data,
                           const TileRegion& region, int input_width, int input_height, int channels, int overlap,
                           int scale_factor, int model_prepadding, size_t in_elemsize, VkPipelineContext& vk_ctx,
                           std::vector<ncnn::VkMat>& batch_keepalive,
                           bool use_direct_staging = false) -> std::expected<PreparedTile, EngineError> {
    auto prep = allocate_tile_net_input(region, input_width, input_height, channels, overlap, scale_factor,
                                        model_prepadding, in_elemsize, vk_ctx.blob);
    if (!prep.has_value()) return std::unexpected(prep.error());
    const size_t net_in_total = static_cast<size_t>(prep->pad_info.net_in_w) *
                                static_cast<size_t>(prep->pad_info.net_in_h) * static_cast<size_t>(channels);
    ncnn::VkMat in_hwc;
    if constexpr (std::is_same_v<T, float>) {
        if (!stage_raw_input_for_device(&cmd, vk_ctx.staging, tile_input_data, net_in_total * sizeof(float), 4u,
                                        vk_ctx.opt, in_hwc, &batch_keepalive, use_direct_staging)) {
            return std::unexpected(EngineError{210, "Vulkan input upload failed (staging)"});
        }
        record_hwc_to_chw(cmd, hwc_to_chw_pipeline, in_hwc, prep->in_gpu_chw, prep->pad_info.net_in_w,
                          prep->pad_info.net_in_h, channels);
    } else {
        if (!stage_u8_input_for_device(&cmd, vk_ctx.staging, tile_input_data, net_in_total, vk_ctx.opt, in_hwc,
                                       &batch_keepalive, use_direct_staging)) {
            return std::unexpected(EngineError{212, "Vulkan u8 input upload failed (staging)"});
        }
        record_hwc_u8_to_chw(cmd, hwc_to_chw_pipeline, in_hwc, prep->in_gpu_chw, prep->pad_info.net_in_w,
                             prep->pad_info.net_in_h, channels);
    }
    batch_keepalive.emplace_back(std::move(in_hwc));
    return prep;
}

// A 1-D ncnn::Mat over a host buffer that holds exactly `elems` elements.
//
// ncnn rounds a 1-D Mat's cstep up to a 16-byte boundary and Mat::total()
// returns cstep * c, so the plain `ncnn::Mat(w, ptr, elemsize)` reports
// total() == cstep and record_clone copies cstep elements -- up to 3 past
// the end of a buffer that holds exactly w. AddressSanitizer caught that
// read on a real batch: a 125x83 edge tile (31125 elements) was read as
// 31128, 12 bytes past the allocation.
//
// The host buffer really is a flat array of exactly `elems` elements, so
// declare it as one: cstep == elems, total() == elems. record_clone then
// copies exactly as many elements as the buffer holds.
//
// This also keeps record_clone's destination pointer. Its
// record_clone(VkMat, Mat) calls dst.create_like(src), which reallocates
// the destination unless w and the allocator match bit-exactly. Sizing the
// Mat's w to the padded cstep instead made that guard fail, so the result
// was written to a throwaway buffer and the caller's output buffer was
// silently left untouched -- a corrupted tile with no error anywhere.
//
// `data` must point to at least `elems` elements of `elemsize` bytes.
inline ncnn::Mat flat_1d_mat(size_t elems, void* data, size_t elemsize = 4u) {
    ncnn::Mat m(static_cast<int>(elems), data, elemsize);
    // Flat array: no row padding, so total() == elems.
    m.cstep = elems;
    return m;
}

// A 1-D VkMat view over the first `elems` elements of a capacity-sized band
// accumulator, for downloading a band whose row count is smaller than the
// accumulator's maximum.
//
// record_clone(VkMat, Mat) keeps the caller's destination only when the two
// Mats' shapes match bit-exactly (dims/w/elemsize/elempack via
// create_like()); otherwise it reallocates the destination and the download
// lands in a throwaway buffer -- the caller's band silently stays untouched.
// A slot accumulator is sized for max_band_rows rows, so a short final band
// downloaded straight from it never reaches the caller's buffer.
//
// The view shares the slot's device buffer: a VkMat copy shares the refcount
// but owns its geometry fields, so shrinking the view's logical shape leaves
// the slot untouched and the ring free to reuse it. total() for a 1-D Mat is
// cstep, so cstep must shrink with w for the copy length to be exactly
// `elems`.
inline ncnn::VkMat flat_1d_vkmat_prefix(const ncnn::VkMat& src, size_t elems) {
    ncnn::VkMat view = src;
    view.dims = 1;
    view.w = static_cast<int>(elems);
    view.cstep = elems;
    return view;
}

// Process-wide per-VulkanDevice submit mutex registry. Concurrent engines and
// pipelines sharing one ncnn::VulkanDevice* serialize submit_and_wait() on the
// same mutex while distinct devices submit in parallel. Null returns a fresh
// standalone mutex; clear_vulkan_device_submit_mutexes() drops map entries on
// global Vulkan teardown without invalidating shared_ptrs held by live or
// abandoned threads.
std::shared_ptr<std::mutex> acquire_vulkan_device_submit_mutex(const ncnn::VulkanDevice* vkdev);
void clear_vulkan_device_submit_mutexes();

inline int submit_and_wait_locked(ncnn::VkCompute& cmd, const std::shared_ptr<std::mutex>& submit_mutex) {
    if (submit_mutex) {
        std::lock_guard<std::mutex> submit_lock(*submit_mutex);
        return cmd.submit_and_wait();
    }
    return cmd.submit_and_wait();
}

// Bounded-wait wrapper around ncnn::VkCompute::submit_and_wait() honoring
// gpu_submit_watchdog_from_env(). On timeout the worker thread is detached and
// leaked, and the caller must likewise leak any VkCompute / VkMat / allocators
// still referenced by the hung command before returning submit_stalled=true.
class WatchdogSubmitter {
public:
    explicit WatchdogSubmitter(size_t worker_count = 1, std::shared_ptr<std::mutex> submit_mutex = {});
    WatchdogSubmitter(size_t worker_count, std::chrono::milliseconds timeout_override,
                      std::shared_ptr<std::mutex> submit_mutex = {});
    ~WatchdogSubmitter();
    WatchdogSubmitter(const WatchdogSubmitter&) = delete;
    WatchdogSubmitter& operator=(const WatchdogSubmitter&) = delete;

    auto submit(ncnn::VkCompute& cmd) -> std::expected<int, EngineError>;
    auto submit_async(ncnn::VkCompute& cmd) -> std::future<int>;
    auto submit_async_fn(std::function<int()> fn) -> std::future<int>;
    auto wait_inflight(std::future<int>& future) -> std::expected<int, EngineError>;

private:
    void ensure_threads_started();
    struct State;
    std::chrono::milliseconds timeout_;
    size_t worker_count_;
    std::shared_ptr<std::mutex> submit_mutex_;
    std::unique_ptr<State> state_;
};

// Dedicated per-slot persistent submitter with fixed atomic handoff state.
// Eliminates per-tile std::promise/std::future heap allocations and shared
// submission-queue mutex contention on hot-path double-buffered streams while
// preserving the bounded watchdog timeout and abandon-and-leak stall policy.
class SlotSubmitter {
public:
    SlotSubmitter();
    explicit SlotSubmitter(std::chrono::milliseconds timeout_override);
    ~SlotSubmitter();
    SlotSubmitter(const SlotSubmitter&) = delete;
    SlotSubmitter& operator=(const SlotSubmitter&) = delete;

    void submit_async(ncnn::VkCompute& cmd);
    void submit_async_fn(std::function<int()> fn);
    auto wait_inflight() -> std::expected<int, EngineError>;
    void abandon_and_leak() noexcept;

private:
    void ensure_thread_started();
    struct State;
    std::chrono::milliseconds timeout_;
    std::unique_ptr<State> state_;
};

// Reusable ordered host publisher pooled per NCNNEngineImpl: offloads band
// copies / row_band_sink and progress callbacks off the Vulkan recording thread
// while preserving strict chunk/band order, synchronizing at the end of every
// call without tearing down and respawning the worker thread between images.
template <typename Job, auto PublishCopiesFn> class PooledHostPublisher {
public:
    PooledHostPublisher() = default;
    ~PooledHostPublisher() { shutdown(); }

    PooledHostPublisher(const PooledHostPublisher&) = delete;
    PooledHostPublisher& operator=(const PooledHostPublisher&) = delete;

    void begin_call(std::function<void(const Job&)> progress_fn) {
        std::lock_guard<std::mutex> lock(mutex_);
        progress_fn_ = std::move(progress_fn);
        call_cancelled_ = false;
        error_.reset();
        uncaught_exc_ = nullptr;
        has_error_.store(false, std::memory_order_release);
    }

    void enqueue(Job job) {
        ensure_started();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(std::move(job));
        }
        cv_.notify_one();
    }

    auto check_error() -> std::optional<EngineError> {
        if (!has_error_.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        return error_;
    }

    // Reclaim completed staging VkMats on the producer thread so
    // VkStagingAllocator::fastFree() never races with fastMalloc().
    void reclaim_retired_staging() {
        std::vector<ncnn::VkMat> to_release;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            to_release.swap(retired_staging_);
        }
    }

    std::vector<ncnn::VkMat> take_retired_staging() {
        std::vector<ncnn::VkMat> out;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            out.swap(retired_staging_);
        }
        return out;
    }

    auto finish_call() -> std::optional<EngineError> {
        std::optional<EngineError> err;
        std::exception_ptr exc;
        std::vector<ncnn::VkMat> to_release;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            done_cv_.wait(lock, [&] { return queue_.empty() && !worker_busy_; });
            to_release.swap(retired_staging_);
            progress_fn_ = {};
            err = std::move(error_);
            error_.reset();
            exc = uncaught_exc_;
            uncaught_exc_ = nullptr;
            has_error_.store(false, std::memory_order_release);
        }
        to_release.clear();
        if (err.has_value()) {
            return err;
        }
        if (exc) {
            std::rethrow_exception(exc);
        }
        return std::nullopt;
    }

    void cancel_call() {
        std::deque<Job> cancelled_jobs;
        std::vector<ncnn::VkMat> to_release;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            call_cancelled_ = true;
            cancelled_jobs.swap(queue_);
            done_cv_.wait(lock, [&] { return queue_.empty() && !worker_busy_; });
            to_release.swap(retired_staging_);
            progress_fn_ = {};
            error_.reset();
            uncaught_exc_ = nullptr;
            has_error_.store(false, std::memory_order_release);
        }
        cancelled_jobs.clear();
        to_release.clear();
    }

    void detach_for_leak() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            call_cancelled_ = true;
            shutdown_requested_ = true;
            queue_.clear();
            progress_fn_ = {};
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.detach();
        }
    }

    void shutdown() {
        if (worker_.joinable()) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                call_cancelled_ = true;
                shutdown_requested_ = true;
                queue_.clear();
            }
            cv_.notify_all();
            worker_.join();
        }
    }

private:
    void ensure_started() {
        if (worker_.joinable()) {
            return;
        }
        worker_ = std::jthread([this]() { run(); });
    }

    void run() {
        while (true) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [&] { return shutdown_requested_ || !queue_.empty(); });
                if (shutdown_requested_) {
                    queue_.clear();
                    done_cv_.notify_all();
                    return;
                }
                if (queue_.empty()) {
                    continue;
                }
                job = std::move(queue_.front());
                queue_.pop_front();
                worker_busy_ = true;
            }
            if (!has_error_.load(std::memory_order_acquire)) {
                bool cancelled = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    cancelled = call_cancelled_;
                }
                if (!cancelled) {
                    if (!job.band_flush_copies.empty()) {
                        if (auto published = PublishCopiesFn(job.band_flush_copies); !published.has_value()) {
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (!error_.has_value()) {
                                error_ = published.error();
                            }
                            has_error_.store(true, std::memory_order_release);
                        }
                    }
                    if (!has_error_.load(std::memory_order_acquire)) {
                        try {
                            if (progress_fn_) {
                                progress_fn_(job);
                            }
                        } catch (...) {
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (!uncaught_exc_) {
                                uncaught_exc_ = std::current_exception();
                            }
                            has_error_.store(true, std::memory_order_release);
                        }
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& copy : job.band_flush_copies) {
                    if (!copy.staging.empty()) {
                        retired_staging_.push_back(std::move(copy.staging));
                    }
                }
                worker_busy_ = false;
                if (queue_.empty()) {
                    done_cv_.notify_all();
                }
            }
        }
    }

    std::function<void(const Job&)> progress_fn_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::deque<Job> queue_;
    std::vector<ncnn::VkMat> retired_staging_;
    bool worker_busy_ = false;
    bool call_cancelled_ = false;
    bool shutdown_requested_ = false;
    std::atomic<bool> has_error_{false};
    std::optional<EngineError> error_;
    std::exception_ptr uncaught_exc_;
    std::jthread worker_;
};

template <typename RuntimeState> struct HostPublisherCallGuard {
    RuntimeState*& runtime_ref;
    bool finished = false;
    ~HostPublisherCallGuard() {
        if (!finished && runtime_ref != nullptr) {
            runtime_ref->host_publisher.cancel_call();
        }
    }
};

inline auto acquire_slot_in_chw(std::vector<ncnn::VkMat>& in_chw_pool, ncnn::VkAllocator* slot_blob, int w, int h,
                                int c, size_t in_elemsize) -> std::expected<ncnn::VkMat, EngineError> {
    for (size_t i = 0; i < in_chw_pool.size(); ++i) {
        ncnn::VkMat& cand = in_chw_pool[i];
        if (cand.w == w && cand.h == h && cand.c == c && cand.elemsize == in_elemsize && cand.elempack == 1) {
            ncnn::VkMat reused = std::move(cand);
            if (i + 1 < in_chw_pool.size()) {
                cand = std::move(in_chw_pool.back());
            }
            in_chw_pool.pop_back();
            return reused;
        }
    }
    ncnn::VkMat fresh;
    fresh.create(w, h, c, in_elemsize, 1, slot_blob);
    if (auto oom = detail::check_vkmat_allocated(fresh, "tile net input")) {
        return std::unexpected(*oom);
    }
    return fresh;
}

template <typename RuntimeState, typename ChunkSlot, typename LeakFn>
auto drain_pending_slots(RuntimeState*& runtime, bool& init_pending, std::future<int>& init_future,
                         std::vector<ncnn::VkMat>& upload_staging, ChunkSlot (&chunk_slots)[2],
                         size_t last_submitted_slot, LeakFn&& leak_resources) -> std::optional<EngineError> {
    if (runtime == nullptr) {
        return std::nullopt;
    }
    if (init_pending) {
        auto wait_res = runtime->watchdog_submitter.wait_inflight(init_future);
        if (!wait_res.has_value()) {
            leak_resources({}, {});
            return wait_res.error();
        }
        init_pending = false;
        upload_staging.clear();
        if (runtime->init_cmd && runtime->init_cmd->reset() != 0) {
            runtime->init_cmd.reset();
        }
    }
    // Drain older submitted slot first so watchdog timeout applies per-slot.
    for (size_t offset = 1; offset <= 2; ++offset) {
        ChunkSlot& slot = chunk_slots[(last_submitted_slot + offset) & 1];
        if (!slot.pending) {
            continue;
        }
        auto wait_res = runtime->watchdog_submitter.wait_inflight(slot.pending_future);
        if (!wait_res.has_value()) {
            leak_resources({}, {});
            return wait_res.error();
        }
        slot.pending = false;
    }
    return std::nullopt;
}

template <typename DrainFn> struct PendingSlotsGuard {
    DrainFn drain;
    ~PendingSlotsGuard() { (void)drain(); }
};
template <typename DrainFn> PendingSlotsGuard(DrainFn) -> PendingSlotsGuard<DrainFn>;

template <typename RuntimeState, typename DrainFn>
auto fail_with_drain(RuntimeState*& runtime, HostPublisherCallGuard<RuntimeState>& host_publisher_guard,
                     DrainFn&& drain, EngineError err) -> std::expected<void, EngineError> {
    auto stall = drain();
    if (runtime != nullptr) {
        runtime->host_publisher.cancel_call();
        host_publisher_guard.finished = true;
    }
    if (stall) {
        return std::unexpected(*stall);
    }
    return std::unexpected(std::move(err));
}

template <typename RuntimeState, typename ChunkSlot, typename ClearBandMaskFn, typename BuildPublishJobFn,
          typename LeakFn, typename WaitTimingFn = std::nullptr_t>
auto flush_chunk_slot(RuntimeState* runtime, ChunkSlot (&chunk_slots)[2], size_t s, size_t pool_cap,
                      std::string_view download_error_prefix, ClearBandMaskFn&& clear_band_mask,
                      BuildPublishJobFn&& build_publish_job, LeakFn&& leak_resources,
                      WaitTimingFn&& on_wait_elapsed = nullptr) -> std::expected<void, EngineError> {
    ChunkSlot& cs = chunk_slots[s];
    if (!cs.pending) {
        return {};
    }
    std::expected<int, EngineError> wait_res;
    if constexpr (!std::is_same_v<std::decay_t<WaitTimingFn>, std::nullptr_t>) {
        const auto wait_start = std::chrono::steady_clock::now();
        wait_res = runtime->watchdog_submitter.wait_inflight(cs.pending_future);
        on_wait_elapsed(std::chrono::steady_clock::now() - wait_start);
    } else {
        wait_res = runtime->watchdog_submitter.wait_inflight(cs.pending_future);
    }
    if (!wait_res.has_value()) {
        leak_resources({}, {});
        return std::unexpected(wait_res.error());
    }
    cs.pending = false;
    clear_band_mask(static_cast<uint8_t>(1u << s));
    const int submit_ret = wait_res.value();
    if (submit_ret != 0) {
        if (cs.all_tiles_scheduled) {
            return std::unexpected(EngineError{214, std::format("{} (error {})", download_error_prefix, submit_ret),
                                               /*transient_gpu=*/true});
        }
        return std::unexpected(EngineError{210, std::format("Vulkan submit failed (error {})", submit_ret),
                                           /*transient_gpu=*/true});
    }

    if (auto pub_err = runtime->host_publisher.check_error()) {
        return std::unexpected(*pub_err);
    }
    runtime->host_publisher.reclaim_retired_staging();
    runtime->host_publisher.enqueue(build_publish_job(cs));

    // Fence signaled: return in_chw_used back to this slot's scratch pool
    // and release out_gpu keepalives before resetting the command buffer.
    for (auto& m : cs.in_chw_used) {
        if (cs.in_chw_pool.size() < pool_cap) {
            cs.in_chw_pool.push_back(std::move(m));
        }
    }
    cs.in_chw_used.clear();
    cs.keepalive.clear();
    if (runtime->chunk_cmds[s]) {
        const int reset_ret = runtime->chunk_cmds[s]->reset();
        if (reset_ret != 0) {
            runtime->chunk_cmds[s].reset();
            return std::unexpected(EngineError{210,
                                               std::format("Vulkan command buffer reset failed (error {})", reset_ret),
                                               /*transient_gpu=*/true});
        }
    }
    return {};
}

#endif
} // namespace detail

} // namespace upix
