#pragma once

// Internal class declaration for the ncnn engine implementation. Extracted from
// ncnn_engine.cpp so that the GPU init / GPU pipeline split files can define
// member functions out-of-line. No logic lives here — declarations only.
//
// Includes: ncnn types are forward-declared to avoid pulling ncnn headers into
// every TU that references the class; the complete types are required only at
// member-variable destruction (in the .cpp that owns the definitions).

#include "engine.hpp"
#include <platform.h> // defines NCNN_VULKAN, needed by the member guards below
#if NCNN_VULKAN
#include <allocator.h> // VkAllocator complete base type (BudgetedVkBlobAllocator below)
#include <gpu.h>       // VulkanDevice complete type
#endif
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <expected>

// Forward declarations of ncnn types used by the class members / detail helpers.
namespace ncnn {
class Allocator;
class Mat;
class Net;
class VulkanDevice;
class VkCompute;
class Pipeline;
class VkAllocator;
class VkBufferMemory;
class VkImageMemory;
}

namespace upix {

namespace detail {

// Resolve ncnn::Option::openmp_blocktime (ms).
// UPIX_OPENMP_BLOCKTIME override (non-negative integer ms) wins on all
// platforms; malformed or negative values fall back to 0 ms on all platforms
// and devices (Android, desktop CPU, and GPU) to stop OpenMP post-barrier
// busy-spinning.
int resolve_openmp_blocktime(bool is_android, int default_blocktime,
                             const char* env_value_or_null,
                             bool is_gpu = false);

// Convert interleaved HWC float buffer to planar CHW ncnn::Mat using
// pixel-outer (for h, then for w) loops: 3-channel RGB specialized with a
// generic pixel-outer fallback for other channel counts.
void pack_hwc_to_planar(const float* input, ncnn::Mat& dst, int width, int height, int channels);

// Convert planar CHW ncnn::Mat to interleaved HWC float buffer using
// pixel-outer (for h, then for w) loops: 3-channel RGB specialized with a
// generic pixel-outer fallback for other channel counts. Supports cropped
// outputs where src.w > out_width or src.h > out_height.
void unpack_planar_to_hwc(const ncnn::Mat& src, float* output, int out_width, int out_height, int channels);

// Reuse `scratch` in place when its 3D float32 shape and allocator match and
// its reference count is 1; otherwise allocate a fresh ncnn::Mat. Returns true
// if the resulting Mat is non-empty.
bool acquire_reusable_cpu_mat(ncnn::Mat& scratch, int width, int height, int channels,
                              ncnn::Allocator* allocator = nullptr);

struct CpuTileScratchState;
struct CpuTileScratchStateDeleter {
    void operator()(CpuTileScratchState* ptr) const noexcept;
};

// Resolve ncnn::set_cpu_powersave() mode (0 = all, 1 = little, 2 = big) for
// CPU execution paths. UPIX_CPU_POWERSAVE override (0, 1, or 2) wins on all
// platforms; malformed or out-of-range values fall back to the platform
// default: 2 (big cores) on Android, std::nullopt (do not override) on
// non-Android hosts.
std::optional<int> resolve_cpu_powersave(bool is_android,
                                         const char* env_value_or_null);

// Resolve CPU inference thread count for net_->opt.num_threads.
// Explicit inference_threads (> 0, e.g. EnginePool partitioning) always wins.
// Otherwise, on Android when big-core powersave (mode 2) is active and
// big_cpu_count > 0, default to big_cpu_count. For little-core powersave
// (mode 1) with little_cpu_count > 0, default to little_cpu_count. Otherwise
// preserve default_threads (ncnn's default).
int resolve_cpu_num_threads(bool is_android, int inference_threads,
                            std::optional<int> powersave, int big_cpu_count,
                            int little_cpu_count, int default_threads);

} // namespace detail

#if NCNN_VULKAN
namespace detail {

// Vulkan init is global (one-time device selection). Defined in
// ncnn_gpu_init.cpp; the engine guards try_init_vulkan() with this mutex so
// parallel engine instances don't race the ncnn global Vulkan state.
extern std::mutex g_vulkan_init_mutex;

// Per-VulkanDevice model-load mutex registry: distinct Vulkan devices load
// models concurrently while workers targeting the same VulkanDevice remain
// serialized across load_param, weight upload, and GPU pipeline init.
// Null vkdev returns a standalone mutex; clear_vulkan_device_model_load_mutexes()
// drops map entries on GPU stack teardown without invalidating live shared_ptrs.
std::shared_ptr<std::mutex> acquire_vulkan_device_model_load_mutex(const ncnn::VulkanDevice* vkdev);
void clear_vulkan_device_model_load_mutexes();

// Blob-cache budget in bytes. UPIX_GPU_BLOB_BUDGET_MB wins (0 disables the
// cap, malformed/negative falls back); default = 50% of heap_budget_mb clamped
// to [256, 4096] MB and bounded by heap_budget_mb, with a 1024 MB fallback
// when the heap query failed (heap_budget_mb == 0).
size_t gpu_blob_budget_from(size_t heap_budget_mb, const char* env_value_or_null);

// Cached environment-variable budget helpers (UPIX_GPU_STAGING_BUDGET_MB and
// UPIX_GPU_FORCE_BUDGET_MB). Cached on first query to avoid per-tile getenv;
// tests can call reset_gpu_env_budget_caches() after changing env vars.
std::optional<size_t> gpu_force_budget_mb_from(const char* env_value_or_null);
std::optional<size_t> cached_gpu_force_budget_mb();
void reset_gpu_env_budget_caches();

struct NetIoIndexes {
    int input_idx = -1;
    int output_idx = -1;
};

struct FloatStreamSlot;
struct FloatStreamState;
struct FloatStreamStateDeleter {
    void operator()(FloatStreamState* ptr) const noexcept;
};

struct WholeImageRecordConfig;
struct RecordedWholeImagePass {
    bool use_direct_staging = false;
    bool dims_changed = false;
    size_t stage_total = 0;
    size_t out_total = 0;
    uint64_t staging_ns = 0;
    uint64_t record_ns = 0;
};

struct FloatTileRuntimeState;
struct FloatTileRuntimeStateDeleter {
    void operator()(FloatTileRuntimeState* ptr) const noexcept;
};

struct U8QueueRuntimeState;
struct U8QueueRuntimeStateDeleter {
    void operator()(U8QueueRuntimeState* ptr) const noexcept;
};

// Insert [offset, offset + capacity) into a block's sorted free-range vector,
// coalescing with adjacent left, right, or both ranges in place, and return
// the size of the resulting coalesced range.
size_t coalesce_free_range(std::vector<std::pair<size_t, size_t>>& ranges, size_t offset, size_t capacity);

// Idempotent per VulkanDevice instance: drain the device's blob-allocator
// pool (ncnn pre-allocates one VkBlobAllocator per compute queue) and refill
// every slot with a BudgetedVkBlobAllocator, so every acquire_blob_allocator()
// from any pipeline path hands out the capped allocator. When
// destroy_gpu_instance() + create_gpu_instance() rebuilds the device, the
// old device's allocators unregister on destruction and the new device is
// automatically re-seeded. UPIX_GPU_BLOB_BUDGET_MB=0 leaves the pool untouched
// (stock ncnn behavior).
void seed_budgeted_blob_allocator(const ncnn::VulkanDevice* dev);

// Acquire a blob allocator from `dev`, ensuring that when the blob budget is
// enabled (UPIX_GPU_BLOB_BUDGET_MB != 0), extra allocators beyond
// `dev->info.compute_queue_count()` are also registered BudgetedVkBlobAllocator
// instances rather than unbudgeted plain VkBlobAllocators.
ncnn::VkAllocator* acquire_budgeted_blob_allocator(ncnn::VulkanDevice* dev);

// Called by VkAllocGuard's constructor/destructor to track active GPU passes
// per seeded allocator and, at the proven-quiescent point of a pipeline pass
// (all submits waited), enforce the per-device cap across all seeded
// allocators on the same VulkanDevice with hysteresis and a fair per-queue
// floor: over-share idle queues are evicted first, active allocators
// (active_passes > 0) are never evicted, and a finishing queue keeps its fair
// share while a sibling on the same device is still active.
void begin_budgeted_blob_pass(ncnn::VkAllocator* allocator);
void end_budgeted_blob_pass(ncnn::VkAllocator* allocator);
void trim_budgeted_blob_allocator(ncnn::VkAllocator* allocator);
bool is_budgeted_blob_allocator_within_high_watermark(const ncnn::VkAllocator* allocator) noexcept;

class BudgetedVkBlobAllocator;
void register_budgeted_blob_allocator(BudgetedVkBlobAllocator* allocator);
void unregister_budgeted_blob_allocator(BudgetedVkBlobAllocator* allocator);
bool is_budgeted_blob_allocator(const ncnn::VkAllocator* allocator);

// ncnn VkBlobAllocator (20260526) port with a total-bound-bytes cap. Same
// block sub-allocation behavior (first-fit reuse, merged free ranges, 16 MB
// preferred block); the cap releases FULLY-FREE blocks back to the driver
// whenever binding a new block would push the bound total over budget. Live
// allocations are never evicted (soft cap — inference never fails because of
// the cap), so the working-set peak becomes max(budget, live set + 1 block).
class BudgetedVkBlobAllocator final : public ncnn::VkAllocator {
public:
    BudgetedVkBlobAllocator(const ncnn::VulkanDevice* dev, size_t budget_bytes, bool device_seeded = false,
                            const ncnn::VulkanDevice* budget_device = nullptr);
    ~BudgetedVkBlobAllocator() override;

    void clear() override;

    ncnn::VkBufferMemory* fastMalloc(size_t size) override;
    void fastFree(ncnn::VkBufferMemory* ptr) override;
    ncnn::VkImageMemory* fastMalloc(int w, int h, int c, size_t elemsize, int elempack) override;
    void fastFree(ncnn::VkImageMemory* ptr) override;

    size_t budget_bytes() const { return budget_bytes_; }
    bool is_device_seeded() const { return device_seeded_; }
    const ncnn::VulkanDevice* budget_device() const { return budget_device_; }
    std::atomic<size_t>* device_bound_bytes() const { return device_bound_bytes_.load(std::memory_order_acquire); }
    // Total bytes bound to the driver across buffer/image blocks (cache + live).
    size_t bound_bytes() const;
    size_t bound_image_bytes() const;
    size_t total_bound_bytes() const;

    size_t active_passes() const;
    void begin_pass();
    void end_pass();

    void on_register(std::atomic<size_t>* device_bound_bytes);
    void on_unregister();

    // Release fully-free blocks (buffer + image) back to the driver until the
    // bound total is at or under the budget, ONLY when active_passes_ == 0.
    // ONLY valid at a quiescent point — every submit that references this
    // allocator's memory must have completed (VkAllocGuard destructor).
    // Mid-pass frees are a device-loss hazard.
    void trim_to_budget();

    // Evicts a single fully-free block (buffer first, then image) ONLY when
    // active_passes_ == 0. Returns bytes freed, or 0 if active/none available.
    size_t evict_one_block_if_idle();

private:
    static constexpr size_t kMaxPooledBufferHeaders = 256;

    struct BufferBlock {
        ncnn::VkBufferMemory* header = nullptr;
        size_t capacity = 0;
        size_t free_bytes = 0;
        size_t max_free_range = 0;
        uint64_t last_used_generation = 0;
        // Carved-free ranges sorted by offset: (offset, size), merge-on-free.
        std::vector<std::pair<size_t, size_t>> free_ranges;
    };
    struct ImageBlock {
        VkDeviceMemory memory = 0;
        size_t capacity = 0;
        size_t free_bytes = 0;
        size_t max_free_range = 0;
        uint64_t last_used_generation = 0;
        // Carved-free ranges sorted by offset: (offset, size), merge-on-free.
        std::vector<std::pair<size_t, size_t>> free_ranges;
    };

    void select_memory_type_index(uint32_t& memory_type_index, uint32_t memory_type_bits);
    ncnn::VkBufferMemory* acquire_buffer_header();
    void release_buffer_header(ncnn::VkBufferMemory* ptr);
    bool evict_fully_free_buffer_block();
    bool evict_fully_free_image_block();

    mutable std::mutex mutex_;
    size_t block_size_ = 0;
    size_t buffer_offset_alignment_ = 0;
    size_t bind_memory_offset_alignment_ = 0;
    std::vector<BufferBlock> buffer_blocks_;
    std::vector<ImageBlock> image_blocks_;
    std::unordered_map<VkBuffer, size_t> buffer_block_index_;
    std::unordered_map<VkDeviceMemory, size_t> image_block_index_;
    std::vector<ncnn::VkBufferMemory*> buffer_header_pool_;
    uint64_t generation_ = 0;
    size_t budget_bytes_ = 0;
    std::atomic<size_t> bound_bytes_{0};
    std::atomic<size_t> bound_image_bytes_{0};
    std::atomic<size_t> active_passes_{0};
    const ncnn::VulkanDevice* budget_device_ = nullptr;
    std::atomic<std::atomic<size_t>*> device_bound_bytes_{nullptr};
    bool registered_ = false;
    bool device_seeded_ = false;
};

} // namespace detail
#endif

class NCNNEngineImpl : public Engine {
public:
    NCNNEngineImpl();
    ~NCNNEngineImpl() override;

    auto initialize(DeviceType preferred, int gpu_id = -1) -> std::expected<void, EngineError> override;
    auto list_devices() -> std::vector<DeviceCapability> override;
    auto load_model(const std::string& param_path,
                    const std::string& bin_path) -> std::expected<void, EngineError> override;
    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override;
    size_t float_stream_depth() const override;
    auto submit_float_async(const float* input, float* output, int width, int height, int channels,
                            const std::atomic<bool>& cancel_flag = {}) -> std::expected<void, EngineError> override;
    auto await_next_float() -> std::expected<void, EngineError> override;
    auto flush_float_stream() -> std::expected<void, EngineError> override;
    auto process_u8(const uint8_t* input, uint8_t* output, int width, int height, int channels,
                    const std::atomic<bool>& cancel_flag = {},
                    std::function<void(const ProcessingProgress&)> progress_callback = {})
        -> std::expected<void, EngineError> override;
    auto process_batch(const std::vector<const float*>& inputs, const std::vector<float*>& outputs, int width,
                       int height, int channels,
                       const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override;
    auto benchmark(int test_tile_size) -> float override;
    void unload_model() override;

    // Diagnostic/test accessors for per-engine CPU scratch buffers.
    const void* cpu_input_scratch_data() const noexcept;
    const void* cpu_padded_scratch_data() const noexcept;
#if NCNN_VULKAN
    // Diagnostic/test accessors for float-stream slot state.
    const void* float_stream_reusable_in_staging_ptr(size_t slot_idx) const noexcept;
    const void* float_stream_reusable_in_hwc_data(size_t slot_idx) const noexcept;
    const void* float_stream_reusable_in_chw_data(size_t slot_idx) const noexcept;
    const void* float_stream_reusable_out_hwc_data(size_t slot_idx) const noexcept;
    const void* float_stream_reusable_out_staging_ptr(size_t slot_idx) const noexcept;
    bool float_stream_blob_pass_active(size_t slot_idx) const noexcept;
#endif

    DeviceType current_device() const override;
    bool is_initialized() const override;
    std::string model_name() const override;
    int get_scale_factor() const override;
    bool scale_factor_detected() const override;
    int model_input_channels() const override;
    size_t model_layer_count() const override;

    std::string debug_blob_scan(const uint8_t* input, int width, int height, int channels) override;

    void set_scale_factor(int scale) override;
    void set_inference_threads(int threads) override;
    auto get_memory_info() const -> std::pair<size_t, size_t> override;
    auto hardware_id() const -> std::string override;
    int get_recommended_tile_size() const override;
    size_t get_device_memory_budget_mb() const override;

    bool supports_gpu_tile_pipeline() const override;
    bool supports_gpu_tile_pipeline_u8() const override;
    bool supports_gpu_tile_pipeline_u8_queue() const override;
    bool supports_gpu_tile_pipeline_tta() const override;

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                    const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override;
    auto process_tiles_gpu(const float* input_data, float* output_data, int input_width, int input_height, int channels,
                           const std::vector<TileRegion>& regions, const TileConfig& config,
                           std::function<void(const ProcessingProgress&)> progress_callback,
                           const std::atomic<bool>& cancel_flag,
                           RowBandSinkF32 row_band_sink = {}) -> std::expected<void, EngineError> override;
    auto process_tiles_gpu_u8(const uint8_t* input_data, uint8_t* output_data, int input_width, int input_height,
                              int channels, const std::vector<TileRegion>& regions, const TileConfig& config,
                              std::function<void(const ProcessingProgress&)> progress_callback,
                              const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override;

private:
    auto format_vulkan_runtime_snapshot(std::string_view stage, int width = -1, int height = -1,
        int channels = -1, size_t submit_budget = 0, size_t submit_budget_cap = 0,
        size_t submit_memory_budget_mb = 0, double avg_tile_pixels = -1.0) const -> std::string;
    bool init_gpu_layout_pipelines();
    void kernel_selftest();
    bool init_gpu_crop_pipeline();
    bool init_gpu_tile_pipelines();
    auto process_vulkan_with_gpu_layout(const float* input, float* output, int width, int height, int channels,
                                        const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError>;
    auto try_init_vulkan(int gpu_id) -> std::expected<void, EngineError>;
    void detect_model_info(const std::string& param_path);
#if NCNN_VULKAN
    auto record_whole_image_vulkan_layout(detail::FloatStreamSlot& slot, const float* input, float* output, int width,
                                          int height, int channels, const std::atomic<bool>& cancel_flag,
                                          const detail::WholeImageRecordConfig& config)
        -> std::expected<detail::RecordedWholeImagePass, EngineError>;
    void invalidate_heap_budget_cache() const;
    void clear_retained_staging_allocators();
    void teardown_float_stream_state();
    void teardown_float_tile_runtime_state();
    void teardown_u8_queue_runtime_state();
#endif

    // Declared before net_ so the per-engine CPU pool allocator outlives net_
    // during destruction even if unload_model() is skipped.
    std::unique_ptr<detail::CpuTileScratchState, detail::CpuTileScratchStateDeleter> cpu_tile_scratch_;
    std::unique_ptr<ncnn::Net> net_;
#if NCNN_VULKAN
    ncnn::VulkanDevice* vkdev_ = nullptr;
    detail::NetIoIndexes cached_net_io_{};
    std::unique_ptr<detail::FloatStreamState, detail::FloatStreamStateDeleter> float_stream_;
    std::unique_ptr<detail::FloatTileRuntimeState, detail::FloatTileRuntimeStateDeleter> float_tile_runtime_;
    std::unique_ptr<detail::U8QueueRuntimeState, detail::U8QueueRuntimeStateDeleter> u8_queue_runtime_;
    std::shared_ptr<ncnn::Pipeline> preproc_hwc_to_chw_;
    std::shared_ptr<ncnn::Pipeline> preproc_hwc_u8_to_chw_;
    std::shared_ptr<ncnn::Pipeline> preproc_hwc_crop_to_chw_;
    std::shared_ptr<ncnn::Pipeline> preproc_hwc_crop_u8_to_chw_;
    std::shared_ptr<ncnn::Pipeline> postproc_chw_to_hwc_;
    std::shared_ptr<ncnn::Pipeline> postproc_chw_to_hwc_u8_;
    std::shared_ptr<ncnn::Pipeline> quantize_hwc_to_u8_;
    std::shared_ptr<ncnn::Pipeline> clear_output_pipeline_;
    std::shared_ptr<ncnn::Pipeline> blend_tile_pipeline_;
    std::shared_ptr<ncnn::Pipeline> accumulate_tta_tile_pipeline_;
    std::shared_ptr<ncnn::Pipeline> normalize_output_pipeline_;
    std::shared_ptr<ncnn::Pipeline> normalize_to_dst_output_pipeline_;
    std::shared_ptr<ncnn::Pipeline> normalize_quantize_output_pipeline_;
    bool gpu_layout_pipeline_ready_ = false;
    bool gpu_layout_u8_pipeline_ready_ = false;
    bool gpu_crop_pipeline_ready_ = false;
    bool gpu_crop_u8_pipeline_ready_ = false;
    bool gpu_tile_pipeline_ready_ = false;
    bool is_mobile_gpu_ = false;
    bool staging_cache_dirty_ = false;
    size_t retained_staging_high_water_ = 0;
    mutable std::atomic<size_t> cached_heap_budget_mb_{0};
    mutable std::atomic<int64_t> cached_heap_budget_ts_ns_{0};
#endif
    DeviceType current_device_ = DeviceType::CPU;
    bool initialized_ = false;
    bool model_loaded_ = false;
    std::string model_name_;
    int scale_factor_ = 2;
    // True when detect_model_info inferred the scale from the param graph
    // (Interp chain, image-channel deconv, or PixelShuffle trunk); callers
    // should trust the engine over a filename guess only in that case.
    bool scale_detected_ = false;
    int input_channels_ = 3;
    // Fixed replicate-border prepadding required by the loaded model
    // (Real-CUGAN "se" family crops its receptive-field border internally;
    // callers must pad input so out == in*scale still holds). 0 = none.
    // The GPU tile pipelines honor it by growing each tile's net-input rect
    // by this margin (replicate at the image border).
    int model_prepadding_ = 0;
    // True when the param contains Crop layers, even at scales where no known
    // prepadding margin exists — only those margin-less models are barred
    // from the GPU tile pipelines (the internal crops would silently eat
    // tile borders with no prepadding to cancel them).
    bool model_has_border_crop_ = false;
    // Per-engine CPU inference thread cap; 0 = ncnn default (all logical CPUs).
    int inference_threads_ = 0;
};

} // namespace upix
