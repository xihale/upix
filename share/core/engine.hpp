#pragma once

#include <string>
#include <functional>
#include <atomic>
#include <memory>
#include <optional>
#include <vector>
#include <exception>
#include <mutex>
#include <thread>
#include <cstdint>
#include "core/tile_types.hpp"
#include "core/gpu_deep_idle.hpp"
#include <expected>

namespace upix {

enum class DeviceType {
    CPU,
    GPU_VULKAN
};

struct DeviceCapability {
    DeviceType type;
    std::string name;
    int compute_units;
    size_t memory_mb;
    float benchmark_score;
    int device_index = -1;
    // Matches ncnn::GpuInfo::type(): 0 = discrete, 1 = integrated, 2 = virtual,
    // 3 = cpu/other; -1 when unknown or non-Vulkan.
    int vulkan_device_type = -1;
};

struct EngineError {
    int code;
    std::string message;
    // Structured retry classification, stamped at the error's creation site
    // (never inferred from message text — see core/gpu_retry.hpp):
    //  - transient_gpu: device-lost aftermath (submit/fence-level failures
    //    and the empty-GPU-output signature). The batch/single-file layers
    //    may rebuild the Vulkan stack and re-run this file.
    //  - submit_stalled: the u8 submit watchdog fired (phenotype B). Final —
    //    no retry; the engine owner must LEAK the engine because the
    //    abandoned submit thread still references its Vulkan state.
    bool transient_gpu = false;
    bool submit_stalled = false;
};

// Error code reserved for "allocation refused by preflight or the device ran
// out of memory mid-run". Callers use is_oom_error() to trigger the shrink /
// fallback ladder instead of failing the whole job.
inline constexpr int kErrOutOfMemory = 230;

// Error code reserved for "the u8 submit watchdog declared the submit thread
// abandoned" (phenotype B: a fence that will never signal). Carries
// submit_stalled=true — final, no retry; the engine owner must leak the
// engine because the detached submit thread is pinned inside the old
// context (see core/gpu_retry.hpp).
inline constexpr int kErrSubmitStalled = 215;

inline bool is_oom_error(const EngineError& e) {
    return e.code == kErrOutOfMemory || e.message.contains("out of memory");
}

// ncnn propagates mid-run Vulkan allocation failure as an empty (0x0x0) output
// mat — VkMat::create guards the failed fastMalloc — so an all-zero result
// from a shape check is OOM, not a shape bug. Classify it as kErrOutOfMemory
// so the fallback ladder picks it up instead of failing the whole job.
inline std::optional<EngineError> empty_gpu_output_error(int w, int h, int c) {
    if (w == 0 && h == 0 && c == 0) {
        // Marked transient: on NVIDIA a lost device surfaces as mid-run
        // allocation refusals, so an empty output that survived the whole
        // tile-shrink ladder is the observed end-state of device loss, not a
        // shape bug and usually not a healable OOM either. is_oom_error
        // still holds, so the ladder runs first and a genuine OOM it heals
        // never reaches the retry layer.
        return EngineError{kErrOutOfMemory, "Vulkan output empty (out of GPU memory)",
                           /*transient_gpu=*/true};
    }
    return std::nullopt;
}

struct GPUTileTaskU8 {
    const uint8_t* input_data = nullptr;
    uint8_t* output_data = nullptr;
    int input_width = 0;
    int input_height = 0;
    int channels = 0;
    // Optional input/output pixel channel strides (defaults to `channels` when
    // <= 0). Enables e.g. 4-channel RGBA input/output on a 3-channel model
    // without CPU alpha stripping or RGB-to-RGBA band expansion.
    int input_channels = 0;
    int output_channels = 0;
    const std::vector<TileRegion>* regions = nullptr;
    TileConfig config{};
    std::function<void(const ProcessingProgress&)> progress_callback{};
    // Optional streaming sink (see RowBandSink in tile_types.hpp). When set,
    // the banded queue tier hands each finalized band to it instead of
    // writing into output_data — output_data may then be null. Engines
    // without a banded implementation must refuse sink tasks (the base-class
    // default below does) so TileProcessor falls back to a tier that can.
    RowBandSink row_band_sink{};
};

class Engine {
public:
    // Live-engine tracking for the GPU deep-idle teardown: the base ctor/dtor
    // counts every engine, so the reaper can refuse to release the global
    // Vulkan stack while any engine (GPU or CPU, coordinator, pool or
    // stack-local) still exists. Cheap relaxed atomics; see gpu_deep_idle.hpp.
    Engine() noexcept { note_engine_alive(1); }
    virtual ~Engine() { note_engine_alive(-1); }

    virtual auto initialize(DeviceType preferred = DeviceType::GPU_VULKAN,
                            int gpu_id = -1) -> std::expected<void, EngineError> = 0;

    virtual auto list_devices() -> std::vector<DeviceCapability> = 0;

    virtual auto load_model(const std::string& param_path,
                            const std::string& bin_path) -> std::expected<void, EngineError> = 0;

    virtual auto process(const float* input, float* output, int width, int height, int channels,
                         const std::atomic<bool>& cancel_flag = {}) -> std::expected<void, EngineError> = 0;

    // Pipelined single-stream float submission interface.
    // Callers may keep up to float_stream_depth() tiles in flight at once,
    // provided each in-flight tile has distinct input and output buffers that
    // remain valid until its corresponding await_next_float() returns.
    // Completed outputs are always delivered in strict FIFO submission order.
    // The base implementation is synchronous (depth 1) so existing Engine
    // subclasses and test mocks remain compatible without overrides.
    virtual size_t float_stream_depth() const { return 1; }

    virtual auto submit_float_async(const float* input, float* output, int width, int height, int channels,
                                    const std::atomic<bool>& cancel_flag = {}) -> std::expected<void, EngineError> {
        if (sync_float_pending_) {
            return std::unexpected(EngineError{19, "Float stream queue full (await_next_float required)"});
        }
        auto result = process(input, output, width, height, channels, cancel_flag);
        if (!result) {
            return result;
        }
        sync_float_pending_ = true;
        return {};
    }

    virtual auto await_next_float() -> std::expected<void, EngineError> {
        sync_float_pending_ = false;
        return {};
    }

    virtual auto flush_float_stream() -> std::expected<void, EngineError> {
        sync_float_pending_ = false;
        return {};
    }

    virtual auto process_u8(const uint8_t* input, uint8_t* output, int width, int height, int channels,
                            const std::atomic<bool>& cancel_flag = {},
                            std::function<void(const ProcessingProgress&)> progress_callback = {})
        -> std::expected<void, EngineError> {
        (void)input;
        (void)output;
        (void)width;
        (void)height;
        (void)channels;
        (void)cancel_flag;
        (void)progress_callback;
        return std::unexpected(EngineError{102, "u8 process path not supported"});
    }

    // Diagnostic: run one whole-image inference on the loaded device and
    // report per-blob value ranges (min/max/mean/non-finite count). Used to
    // pinpoint the first layer that produces garbage on a misbehaving GPU.
    virtual std::string debug_blob_scan(
        const uint8_t* /*input*/,
        int /*width*/,
        int /*height*/,
        int /*channels*/
    ) {
        return "debug_blob_scan not supported";
    }

    // Process a batch of tiles. All tiles must have same width, height, channels.
    // inputs: vector of input data pointers (each tile: interleaved HWC float)
    // outputs: vector of output data pointers (each tile: interleaved HWC float, pre-allocated)
    virtual auto process_batch(const std::vector<const float*>& inputs, const std::vector<float*>& outputs, int width,
                               int height, int channels,
                               const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
        if (inputs.size() != outputs.size()) {
            return std::unexpected(EngineError{100, "Batch input/output size mismatch"});
        }
        // Vulkan backend is not safe for concurrent submits from multiple async tasks.
        // Keep GPU batch execution serialized and let upper layers pipeline CPU prep.
        if (current_device() == DeviceType::GPU_VULKAN) {
            for (size_t i = 0; i < inputs.size(); ++i) {
                auto result = process(inputs[i], outputs[i], width, height, channels, cancel_flag);
                if (!result) return result;
            }
            return {};
        }

        if (inputs.size() == 1) {
            return process(inputs[0], outputs[0], width, height, channels, cancel_flag);
        }

        std::vector<std::expected<void, EngineError>> results(inputs.size());
        std::exception_ptr first_exc;
        std::mutex exc_mutex;
        {
            std::vector<std::jthread> workers;
            workers.reserve(inputs.size());
            for (size_t i = 0; i < inputs.size(); ++i) {
                workers.emplace_back([&, i]() {
                    try {
                        results[i] = process(inputs[i], outputs[i], width, height, channels, cancel_flag);
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(exc_mutex);
                        if (!first_exc) {
                            first_exc = std::current_exception();
                        }
                    }
                });
            }
        }
        if (first_exc) {
            std::rethrow_exception(first_exc);
        }

        for (auto& result : results) {
            if (!result) return result;
        }
        return {};
    }

    virtual auto benchmark(int test_tile_size = 256) -> float = 0;

    virtual void unload_model() = 0;

    virtual DeviceType current_device() const = 0;
    virtual bool is_initialized() const = 0;
    virtual std::string model_name() const = 0;

    virtual int get_scale_factor() const { return 2; }

    // True when the engine inferred the scale from the param graph itself
    // (Interp chain, image-channel deconv, or PixelShuffle trunk). In that
    // case the engine's value describes what the net actually outputs and
    // callers must not overwrite it with a filename-derived guess; the
    // filename is the fallback for engines that cannot detect (CPU) or
    // params whose upsampling structure defeats the scan.
    virtual bool scale_factor_detected() const { return false; }

    // Channel count the loaded model reads on its input blob (3 = RGB). The
    // host-side tile pipeline uses it to decide whether a 4-channel image's
    // alpha can be split off before inference: handing alpha to a 3-channel
    // model makes process()'s output-shape check demand a 4th channel the net
    // never emits. 0 = unknown, which keeps the caller's channel count.
    virtual int model_input_channels() const { return 0; }

    // Layer count of the loaded model graph (0 = unknown / not loaded).
    // Used to tier tile working-set estimates across compact/SPAN, mid-size,
    // and heavy RRDB architectures.
    virtual size_t model_layer_count() const { return 0; }

    // Provide the scale factor parsed from the model filename (parsed by
    // model_manager, e.g. "x4" -> 4). Called after load_model(); engines
    // with a successful param-graph detection ignore it. No-op for engines
    // without a mutable scale.
    virtual void set_scale_factor(int /*scale*/) {}

    // Cap inference threads for CPU engines. A pool of engines divides the
    // machine's physical cores among its engines so N concurrent engines do
    // not each spawn a thread per logical CPU. Must be called before
    // load_model(); <= 0 or unset keeps the engine default.
    virtual void set_inference_threads(int /*threads*/) {}

    // Get recommended tile size based on GPU VRAM (0 = not available)
    virtual int get_recommended_tile_size() const { return 256; }

    // Device memory available for allocations, in MB (0 = unknown). Used by
    // the OOM preflight to size the full-output buffers and by callers to
    // pick a default worker count. Honors UPIX_GPU_FORCE_BUDGET_MB
    // (testing: simulate a weaker device).
    virtual size_t get_device_memory_budget_mb() const { return 0; }

    // Get memory info: {total_mb, available_mb}
    virtual auto get_memory_info() const -> std::pair<size_t, size_t> {
        return {0, 0};
    }

    // Stable hardware identity for the auto-tile benchmark cache: the string
    // must change whenever inference performance could change (different GPU,
    // GPU driver update, different CPU core count / SIMD feature set). An
    // empty string means "unknown" — callers then keep the benchmark cache
    // process-local instead of persisting it to disk.
    virtual auto hardware_id() const -> std::string { return {}; }

    // GPU tile tiers. Three virtuals, in order of preference:
    //   supports_gpu_tile_pipeline_u8_queue() / process_tiles_gpu_u8_queue()
    //       banded u8 queue pipeline (per-task row-band accumulators; the
    //       preferred production tier and the one the band geometry tests
    //       cover). Tasks are independent: each owns its band ring and blends
    //       its regions in layout order, so a one-task call is the sequential
    //       single-image pipeline and a multi-task call just interleaves
    //       independent images into shared submits.
    //   supports_gpu_tile_pipeline()      -> process_tiles_gpu()  float tiles
    //   supports_gpu_tile_pipeline_u8()   -> process_tiles_gpu_u8()  legacy
    //       whole-image-u8 accumulator: the fallback when the queue tier's
    //       shaders/pipelines are unavailable. TileProcessor::process_image_u8
    //       prefers the queue tier and falls back here only on a failure that
    //       is not an OOM (memory pressure walks the shrink ladder on the
    //       cheaper banded tier instead).
    virtual bool supports_gpu_tile_pipeline() const { return false; }
    virtual bool supports_gpu_tile_pipeline_u8() const { return false; }
    virtual bool supports_gpu_tile_pipeline_u8_queue() const { return false; }
    virtual bool supports_gpu_tile_pipeline_tta() const { return false; }

    virtual auto process_tiles_gpu(const float* input_data, float* output_data, int input_width, int input_height,
                                   int channels, const std::vector<TileRegion>& regions, const TileConfig& config,
                                   std::function<void(const ProcessingProgress&)> progress_callback,
                                   const std::atomic<bool>& cancel_flag, RowBandSinkF32 row_band_sink = {},
                                   int input_channels = 0) -> std::expected<void, EngineError> {
        (void)input_data;
        (void)output_data;
        (void)input_width;
        (void)input_height;
        (void)channels;
        (void)regions;
        (void)config;
        (void)progress_callback;
        (void)cancel_flag;
        (void)row_band_sink;
        (void)input_channels;
        return std::unexpected(EngineError{200, "GPU tile pipeline not supported"});
    }

    // Legacy whole-image-u8 tile pipeline (fallback tier; see the tier note
    // above supports_gpu_tile_pipeline). Kept so devices without the queue
    // tier's shaders still have a GPU u8 path.
    virtual auto process_tiles_gpu_u8(const uint8_t* input_data, uint8_t* output_data, int input_width,
                                      int input_height, int channels, const std::vector<TileRegion>& regions,
                                      const TileConfig& config,
                                      std::function<void(const ProcessingProgress&)> progress_callback,
                                      const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
        (void)input_data;
        (void)output_data;
        (void)input_width;
        (void)input_height;
        (void)channels;
        (void)regions;
        (void)config;
        (void)progress_callback;
        (void)cancel_flag;
        return std::unexpected(EngineError{201, "GPU u8 tile pipeline not supported"});
    }

    virtual auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                            const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
        for (const auto& task : tasks) {
            if (task.regions == nullptr) {
                return std::unexpected(EngineError{202, "GPU u8 queue task has null regions"});
            }
            // The legacy fallback writes whole frames into output_data; a
            // streaming task has no frame buffer. Refuse so TileProcessor
            // re-routes the job to a tier that honors the sink.
            if (task.row_band_sink) {
                return std::unexpected(EngineError{205,
                    "streaming sink task reached an engine without a banded queue pipeline"});
            }
            auto result = process_tiles_gpu_u8(
                task.input_data,
                task.output_data,
                task.input_width,
                task.input_height,
                task.channels,
                *task.regions,
                task.config,
                task.progress_callback,
                cancel_flag
            );
            if (!result.has_value()) {
                return result;
            }
        }
        return {};
    }

private:
    bool sync_float_pending_ = false;
};

std::unique_ptr<Engine> create_ncnn_engine();

} // namespace upix
