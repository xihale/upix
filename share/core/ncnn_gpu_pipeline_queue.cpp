// GPU u8-queue tile-processing pipeline (multi-task concurrent scheduling).
// Split out of ncnn_gpu_pipeline.cpp for readability.

#include "engine.hpp"
#include "ncnn_engine_impl.hpp"
#include "ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#endif
#include "tile_types.hpp"
#include "band_geometry.hpp"
#include "utils/logger.hpp"
#include <net.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <pipeline.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace upix {

    auto NCNNEngineImpl::process_tiles_gpu_u8_queue(
        const std::vector<GPUTileTaskU8>& tasks,
        const std::atomic<bool>& cancel_flag
    ) -> expected<void, EngineError> {
#if NCNN_VULKAN
        if (tasks.empty()) {
            return {};
        }
        if (!supports_gpu_tile_pipeline_u8_queue()) {
            return Engine::process_tiles_gpu_u8_queue(tasks, cancel_flag);
        }
        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        // TEST-ONLY (UPIX_TEST_INJECT_SUBMIT_STALL=1, default off): fail at
        // dispatch so the caller falls back to the legacy whole-image u8
        // tier, where the submit-thread stall injection lives (see
        // ncnn_gpu_pipeline_u8.cpp). Deliberately not marked transient/OOM:
        // the fallback must look like an ordinary capability failure.
        if (const char* inject = std::getenv("UPIX_TEST_INJECT_SUBMIT_STALL");
            inject != nullptr && inject[0] == '1') {
            return std::unexpected(EngineError{206,
                "injected queue dispatch failure (test-only "
                "UPIX_TEST_INJECT_SUBMIT_STALL)"});
        }

        ncnn::VkAllocator* blob_vkallocator = vkdev_->acquire_blob_allocator();
        ncnn::VkAllocator* staging_vkallocator = vkdev_->acquire_staging_allocator();
        detail::VkAllocGuard alloc_guard{vkdev_, blob_vkallocator, staging_vkallocator};

        ncnn::Option opt = net_->opt;
        opt.blob_vkallocator = blob_vkallocator;
        opt.workspace_vkallocator = blob_vkallocator;
        opt.staging_vkallocator = staging_vkallocator;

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

        struct QueueTaskState {
            const GPUTileTaskU8* task = nullptr;
            size_t task_index = 0;
            int out_width = 0;
            int out_height = 0;
            size_t out_total = 0;
            size_t out_total_pixels = 0;
            // Row-band state (same scheme as the float pipeline): bands
            // complete in layout order per task; slots cycle clear -> blend ->
            // quantize -> download and are then reused.
            struct BandSlot {
                int band = -1;
                bool needs_clear = false;  // set after flush; cleared in the next claiming chunk
                ncnn::VkMat acc;
                ncnn::VkMat weight;
                ncnn::VkMat u8;  // quantized words for the band
            };
            int band_rows = 0;
            int band_count = 0;
            int max_band_span = 1;
            int band_acc_elems = 0;
            int band_weight_elems = 0;
            int band_u8_words = 0;
            size_t band_ring_slots = 1;
            int next_band_to_flush = 0;
            std::vector<int> band_last_region;
            std::vector<BandSlot> band_slots;
            ncnn::VkMat in_gpu_full;
            size_t region_cursor = 0;
            ProcessingProgress progress;
        };

        auto compute_pad = [&](const GPUTileTaskU8& task, const TileRegion& region) -> TilePadInfo {
            TilePadInfo info;
            const int rx = static_cast<int>(region.x);
            const int ry = static_cast<int>(region.y);
            const int rw = static_cast<int>(region.width);
            const int rh = static_cast<int>(region.height);
            const int pad = std::max(0, task.config.overlap);
            const int align = (scale_factor_ == 2 || scale_factor_ == 4) ? 2 : 4;

            info.pad_left = (rx == 0) ? pad : 0;
            info.pad_top = (ry == 0) ? pad : 0;
            info.pad_right = (rx + rw >= task.input_width) ? pad : 0;
            info.pad_bottom = (ry + rh >= task.input_height) ? pad : 0;

            int tile_in_w = rw + info.pad_left + info.pad_right;
            int tile_in_h = rh + info.pad_top + info.pad_bottom;
            if (align > 1) {
                const int aligned_w = (tile_in_w + align - 1) / align * align;
                const int aligned_h = (tile_in_h + align - 1) / align * align;
                info.pad_right += aligned_w - tile_in_w;
                info.pad_bottom += aligned_h - tile_in_h;
                tile_in_w = aligned_w;
                tile_in_h = aligned_h;
            }

            info.in_w = tile_in_w;
            info.in_h = tile_in_h;
            info.tile_x = rx - info.pad_left;
            info.tile_y = ry - info.pad_top;
            // Pre-padding models: the net needs a replicate-border margin.
            // Growing the crop rect into real neighboring pixels provides it
            // in the interior; the shader clamps (replicates) at the image
            // border. The 2*prepad the internal crops remove brings the
            // output back to in_w*scale, so blend math is unaffected.
            const int prepad = model_prepadding_;
            info.net_in_w = tile_in_w + 2 * prepad;
            info.net_in_h = tile_in_h + 2 * prepad;
            info.net_tile_x = info.tile_x - prepad;
            info.net_tile_y = info.tile_y - prepad;
            return info;
        };

        std::vector<QueueTaskState> states;
        states.reserve(tasks.size());
        std::vector<std::vector<TilePadInfo>> task_pad_infos;
        task_pad_infos.reserve(tasks.size());
        size_t total_tiles = 0;
        size_t total_need_bytes = 0;
        for (const auto& task : tasks) {
            if (task.input_data == nullptr ||
                (task.output_data == nullptr && !task.row_band_sink) ||
                task.regions == nullptr) {
                return std::unexpected(EngineError{205, "GPU queue task has null buffers"});
            }
            if (task.channels <= 0 || task.input_width <= 0 || task.input_height <= 0) {
                return std::unexpected(EngineError{202, "Invalid input dimensions"});
            }

            QueueTaskState state;
            state.task = &task;
            state.task_index = states.size();
            state.out_width = task.input_width * scale_factor_;
            state.out_height = task.input_height * scale_factor_;
            state.out_total = static_cast<size_t>(state.out_width) *
                              static_cast<size_t>(state.out_height) *
                              static_cast<size_t>(task.channels);
            state.out_total_pixels =
                static_cast<size_t>(state.out_width) * static_cast<size_t>(state.out_height);
            if (state.out_total > static_cast<size_t>(std::numeric_limits<int>::max()) ||
                state.out_total_pixels > static_cast<size_t>(std::numeric_limits<int>::max())) {
                return std::unexpected(EngineError{203, "Output image too large for Vulkan tile pipeline"});
            }

            // Band metadata (from band_geometry.hpp, shared with the host
            // pipeline and the float GPU pipeline).
            const auto band_geo = band_geometry::compute(*task.regions, scale_factor_,
                                                         task.config, state.out_height);
            state.band_rows = band_geo.band_rows;
            state.band_count = band_geo.band_count;
            state.band_last_region = band_geo.last_region;
            state.max_band_span = band_geo.max_band_span;
            state.band_ring_slots = band_geo.ring_slots;
            state.next_band_to_flush = 0;

            state.progress.total_tiles = static_cast<int>(task.regions->size());
            state.progress.completed_tiles = 0;
            states.emplace_back(std::move(state));

            total_tiles += task.regions->size();
            std::vector<TilePadInfo> pad_infos;
            pad_infos.reserve(task.regions->size());
            for (const auto& region : *task.regions) {
                pad_infos.emplace_back(compute_pad(task, region));
            }
            task_pad_infos.emplace_back(std::move(pad_infos));
        }
        if (total_tiles == 0) {
            // Nothing to process: the other tile pipelines normalize an empty
            // accumulator, so they hand back a black frame. Returning success
            // with the caller's output buffer untouched published uninitialized
            // memory as a valid image instead.
            for (const auto& state : states) {
                if (state.task->output_data != nullptr) {
                    std::memset(state.task->output_data, 0, state.out_total);
                } else if (state.task->row_band_sink) {
                    // Streaming task: no region touched any band, so every
                    // row is unweighted — hand the sink the zeroed bands the
                    // frame buffer would have received.
                    const size_t row_bytes =
                        static_cast<size_t>(state.out_width) *
                        static_cast<size_t>(state.task->channels);
                    const int rows_per_band = std::min(state.band_rows, state.out_height);
                    std::vector<uint8_t> zeros(row_bytes * static_cast<size_t>(rows_per_band), 0);
                    for (int y = 0; y < state.out_height; y += rows_per_band) {
                        try {
                            state.task->row_band_sink(
                                y, std::min(rows_per_band, state.out_height - y), zeros.data());
                        } catch (const std::exception& e) {
                            return std::unexpected(EngineError{1,
                                std::format("output sink failed: {}", e.what())});
                        } catch (...) {
                            return std::unexpected(EngineError{1,
                                "output sink failed (unknown exception)"});
                        }
                    }
                }
            }
            return {};
        }

        // OOM preflight: band accumulator ring + weight maps + u8 staging +
        // the u8 input upload + the per-tile working set, summed over tasks.
        // Nothing has been allocated yet — a refusal here is free.
        for (size_t i = 0; i < tasks.size(); ++i) {
            const auto& task = tasks[i];
            auto& state = states[i];
            const int max_band_rows = std::min(state.band_rows, state.out_height);
            state.band_acc_elems = max_band_rows * state.out_width * task.channels;
            state.band_weight_elems = max_band_rows * state.out_width;
            state.band_u8_words = (state.band_acc_elems + 3) / 4;
            total_need_bytes +=
                state.band_ring_slots *
                    (static_cast<size_t>(state.band_acc_elems) +
                     static_cast<size_t>(state.band_weight_elems) +
                     static_cast<size_t>(state.band_u8_words)) * 4 +
                static_cast<size_t>(task.input_width) * static_cast<size_t>(task.input_height) *
                    static_cast<size_t>(task.channels) +
                detail::tile_working_set_bytes(task.config, task.channels, model_prepadding_);
        }
        if (auto oom = detail::check_gpu_memory_budget(*this, total_need_bytes, "u8 queue pipeline")) {
            return std::unexpected(*oom);
        }
        for (auto& state : states) {
            state.band_slots.resize(state.band_ring_slots);
            for (auto& slot : state.band_slots) {
                slot.acc.create(state.band_acc_elems, 4u, blob_vkallocator);
                slot.weight.create(state.band_weight_elems, 4u, blob_vkallocator);
                // u8 band staging as uint32 words: whole-word stores in the
                // quantize kernel never cross the allocation or the
                // descriptor range.
                slot.u8.create(state.band_u8_words, 4u, blob_vkallocator);
                if (auto oom = detail::check_vkmat_allocated(slot.acc, "u8 queue band output accumulator")) {
                    return std::unexpected(*oom);
                }
                if (auto oom = detail::check_vkmat_allocated(slot.weight, "u8 queue band weight map")) {
                    return std::unexpected(*oom);
                }
                if (auto oom = detail::check_vkmat_allocated(slot.u8, "u8 queue band output staging")) {
                    return std::unexpected(*oom);
                }
            }
        }

        // Bands flushed per chunk: scratch (owning the downloaded bytes) +
        // where they land. Whole-frame tasks memcpy into their output buffer;
        // streaming tasks hand the finalized band to their row-band sink.
        struct BandFlushCopy {
            ncnn::Mat scratch;
            uint8_t* dst = nullptr;                    // whole-frame path
            const GPUTileTaskU8* sink_task = nullptr;  // streaming path
            int sink_row0 = 0;
            int sink_rows = 0;
            size_t bytes = 0;
        };

        // Double-buffered chunk slots: declared BEFORE watchdog_submitter so
        // ~WatchdogSubmitter() always joins its submit thread before any
        // ChunkSlot's cmd or VkMats are destroyed on early return.
        struct ChunkSlot {
            std::unique_ptr<ncnn::VkCompute> cmd;
            std::vector<ncnn::VkMat> keepalive;
            std::vector<ncnn::VkMat> in_chw_pool;
            std::vector<ncnn::VkMat> in_chw_used;
            std::vector<BandFlushCopy> band_flush_copies;
            std::vector<int> submitted_tiles;
            std::vector<std::pair<uint32_t, uint32_t>> last_tile_xy;
            bool all_tiles_scheduled = false;
            bool pending = false;
            std::future<int> pending_future;
        };
        ChunkSlot chunk_slots[2];
        detail::WatchdogSubmitter watchdog_submitter;

        auto leak_queue_resources = [&](std::unique_ptr<ncnn::VkCompute> hung_cmd,
                                        std::vector<ncnn::VkMat> extra_mats) {
            struct StalledQueueContext {
                std::vector<std::unique_ptr<ncnn::VkCompute>> cmds;
                std::vector<ncnn::VkMat> mats;
            };
            auto* leaked = new StalledQueueContext();
            if (hung_cmd) {
                leaked->cmds.push_back(std::move(hung_cmd));
            }
            leaked->mats = std::move(extra_mats);
            for (auto& cs : chunk_slots) {
                cs.pending = false;
                if (cs.cmd) {
                    leaked->cmds.push_back(std::move(cs.cmd));
                }
                for (auto& m : cs.keepalive) leaked->mats.push_back(std::move(m));
                for (auto& m : cs.in_chw_pool) leaked->mats.push_back(std::move(m));
                for (auto& m : cs.in_chw_used) leaked->mats.push_back(std::move(m));
                cs.keepalive.clear();
                cs.in_chw_pool.clear();
                cs.in_chw_used.clear();
            }
            for (auto& st : states) {
                leaked->mats.push_back(std::move(st.in_gpu_full));
                for (auto& slot : st.band_slots) {
                    leaked->mats.push_back(std::move(slot.acc));
                    leaked->mats.push_back(std::move(slot.weight));
                    leaked->mats.push_back(std::move(slot.u8));
                }
            }
            alloc_guard.dev = nullptr;
        };

        size_t last_submitted_slot = 1;
        auto drain_pending_slots = [&]() -> std::optional<EngineError> {
            // Drain older submitted slot first so watchdog timeout applies per-slot.
            for (size_t offset = 1; offset <= 2; ++offset) {
                ChunkSlot& slot = chunk_slots[(last_submitted_slot + offset) & 1];
                if (!slot.pending) {
                    continue;
                }
                auto wait_res = watchdog_submitter.wait_inflight(slot.pending_future);
                if (!wait_res.has_value()) {
                    leak_queue_resources({}, {});
                    return wait_res.error();
                }
                slot.pending = false;
            }
            return std::nullopt;
        };

        // Declared AFTER watchdog_submitter so any unwinding exit drains every
        // pending ChunkSlot via bounded wait_inflight() (+ leak on timeout)
        // before ~WatchdogSubmitter() runs jthread::join().
        struct PendingSlotsGuard {
            decltype(drain_pending_slots)& drain;
            ~PendingSlotsGuard() { (void)drain(); }
        } pending_slots_guard{drain_pending_slots};

        auto fail_with_drain = [&](EngineError err) -> expected<void, EngineError> {
            if (auto stall = drain_pending_slots()) {
                return std::unexpected(*stall);
            }
            return std::unexpected(std::move(err));
        };

        const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;
        // ---- TEMP PERF INSTRUMENTATION (remove after measuring) ----
        const bool cs_perf = std::getenv("UPIX_PIPELINE_TIMER") != nullptr;
        double perf_record_ms = 0.0, perf_submit_ms = 0.0;
        long perf_submits = 0;
        long perf_tiles_total = static_cast<long>(total_tiles);
        auto perf_t0 = std::chrono::steady_clock::now();
        // ---- END TEMP ----

        // Coalesce initial band-slot clears and whole-image u8 input uploads
        // into a single dedicated pre-submit before any tile command buffer.
        {
            auto init_cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
            std::vector<ncnn::VkMat> clear_bindings(1);
            std::vector<ncnn::vk_constant_type> clear_constants(1);
            ncnn::VkMat clear_dispatcher{};
            clear_dispatcher.h = 1;
            clear_dispatcher.c = 1;
            for (auto& state : states) {
                for (auto& slot : state.band_slots) {
                    clear_bindings[0] = slot.acc;
                    clear_constants[0].i = state.band_acc_elems;
                    clear_dispatcher.w = state.band_acc_elems;
                    init_cmd->record_pipeline(clear_output_pipeline_.get(), clear_bindings,
                                              clear_constants, clear_dispatcher);
                    clear_bindings[0] = slot.weight;
                    clear_constants[0].i = state.band_weight_elems;
                    clear_dispatcher.w = state.band_weight_elems;
                    init_cmd->record_pipeline(clear_output_pipeline_.get(), clear_bindings,
                                              clear_constants, clear_dispatcher);
                    slot.needs_clear = false;
                }
            }

            std::vector<ncnn::VkMat> u8_upload_staging;
            for (auto& state : states) {
                const size_t in_total = static_cast<size_t>(state.task->input_width) *
                                        static_cast<size_t>(state.task->input_height) *
                                        static_cast<size_t>(state.task->channels);
                if (in_total > static_cast<size_t>(std::numeric_limits<int>::max())) {
                    return std::unexpected(EngineError{205, "Input image too large for Vulkan tile pipeline"});
                }
                if (!detail::stage_u8_input(*init_cmd, staging_vkallocator,
                                            state.task->input_data, in_total,
                                            opt, state.in_gpu_full, u8_upload_staging)) {
                    return std::unexpected(EngineError{212, "Vulkan u8 input upload failed (staging)"});
                }
            }

            auto init_res = watchdog_submitter.submit(*init_cmd);
            if (cs_perf) {
                perf_submits++;
            }
            if (!init_res.has_value()) {
                leak_queue_resources(std::move(init_cmd), std::move(u8_upload_staging));
                return std::unexpected(init_res.error());
            }
            if (init_res.value() != 0) {
                return std::unexpected(EngineError{206, std::format("Vulkan queue init failed (error {})", init_res.value()),
                                                   /*transient_gpu=*/true});
            }
        }

        // Decouple per-submit tile batch size from states.size() while keeping
        // per-VkCompute command buffers lean (~1400 layer dispatches, ~512K input
        // pixels, and <=25% of VRAM budget) so deep-graph models (x4plus,
        // RealPLKSR) and large tiles (>=256) submit Chunk 0 promptly and avoid
        // command-buffer bloat while preserving full double-buffered overlap.
        size_t max_keepalive_per_tile = 1;
        size_t max_tile_in_pixels = 1;
        for (const auto& task : tasks) {
            const size_t t_in = static_cast<size_t>(task.config.tile_size) +
                                2u * static_cast<size_t>(std::max(0, task.config.overlap)) +
                                2u * static_cast<size_t>(std::max(0, model_prepadding_));
            const size_t t_out = t_in * static_cast<size_t>(std::max(1, scale_factor_));
            const size_t in_px = t_in * t_in;
            const size_t tile_bytes =
                (in_px + t_out * t_out) * static_cast<size_t>(task.channels) * in_elemsize;
            max_keepalive_per_tile = std::max(max_keepalive_per_tile, tile_bytes);
            max_tile_in_pixels = std::max(max_tile_in_pixels, in_px);
        }
        const size_t avail_mb = get_device_memory_budget_mb();
        const size_t avail_bytes = (avail_mb > 0 ? avail_mb : size_t{1024}) * 1024ull * 1024ull;
        const size_t chunk_vram_cap = std::min<size_t>(256ull * 1024ull * 1024ull, avail_bytes / 4);
        const size_t vram_tiles_cap = std::clamp<size_t>(
            chunk_vram_cap / max_keepalive_per_tile, 2, 16);
        const size_t layer_count = std::max<size_t>(1, net_->layers().size());
        const size_t dispatch_cap = std::clamp<size_t>(8000 / layer_count, 4, 16);
        const size_t pixel_cap = std::clamp<size_t>(
            (size_t{512} * 1024) / max_tile_in_pixels, 2, 16);
        const size_t adaptive_cap = std::min({vram_tiles_cap, dispatch_cap, pixel_cap});
        const size_t submit_budget = std::max<size_t>(
            adaptive_cap, std::min<size_t>(states.size(), 16));

        int input_idx = -1;
        int output_idx = -1;
        if (!net_->input_indexes().empty()) {
            input_idx = net_->input_indexes()[0];
        }
        if (!net_->output_indexes().empty()) {
            output_idx = net_->output_indexes()[0];
        }

        std::vector<ncnn::VkMat> blend_bindings(3);
        std::vector<ncnn::vk_constant_type> blend_constants(16);
        auto record_tile_outputs = [&](ncnn::VkCompute& cmd,
                                       QueueTaskState& state,
                                       const TileRegion& region,
                                       const TilePadInfo& pad_info,
                                       ncnn::VkMat& in_gpu_chw,
                                       std::vector<ncnn::VkMat>& batch_output_keepalive,
                                       int tile_in_w,
                                       int tile_in_h) -> expected<void, EngineError> {
            const int channels = state.task->channels;
            const int tile_out_full_w = tile_in_w * scale_factor_;
            const int tile_out_full_h = tile_in_h * scale_factor_;
            const int tile_out_inner_w = static_cast<int>(region.width) * scale_factor_;
            const int tile_out_inner_h = static_cast<int>(region.height) * scale_factor_;
            const int src_offset_x = pad_info.pad_left * scale_factor_;
            const int src_offset_y = pad_info.pad_top * scale_factor_;
            if (tile_out_full_w <= 0 || tile_out_full_h <= 0) {
                return std::unexpected(EngineError{206, "Invalid tile dimensions"});
            }

            ncnn::Extractor ex = net_->create_extractor();
            ex.set_light_mode(true);
            ex.set_blob_vkallocator(blob_vkallocator);
            ex.set_workspace_vkallocator(blob_vkallocator);
            ex.set_staging_vkallocator(staging_vkallocator);

            int ret = 0;
            if (input_idx >= 0) {
                ret = ex.input(input_idx, in_gpu_chw);
            } else {
                ret = ex.input("data", in_gpu_chw);
            }
            if (ret != 0) {
                return std::unexpected(EngineError{207, std::format("Failed to set Vulkan input (error {})", ret)});
            }

            ncnn::VkMat out_gpu;
            if (output_idx >= 0) {
                ret = ex.extract(output_idx, out_gpu, cmd);
            } else {
                ret = ex.extract("output", out_gpu, cmd);
                if (ret != 0) {
                    ret = ex.extract("out", out_gpu, cmd);
                    if (ret != 0) {
                        return std::unexpected(EngineError{208, std::format("Failed to extract Vulkan output (error {})", ret)});
                    }
                }
            }

            if (out_gpu.elempack != 1) {
                ncnn::VkMat out_unpacked;
                vkdev_->convert_packing(out_gpu, out_unpacked, 1, cmd, opt);
                if (out_unpacked.data == nullptr) {
                    // The packing utility shader can fail (allocation refused,
                    // unsupported pack). Without this check the successfully
                    // extracted blob was overwritten by the empty destination,
                    // and the shape check below then reported a bogus "out of
                    // GPU memory" for a failure that is not OOM.
                    return std::unexpected(EngineError{211, "Vulkan output unpacking failed"});
                }
                out_gpu = out_unpacked;
            }

            if (out_gpu.w != tile_out_full_w || out_gpu.h != tile_out_full_h || out_gpu.c != channels) {
                if (auto oom = empty_gpu_output_error(out_gpu.w, out_gpu.h, out_gpu.c)) {
                    return std::unexpected(*oom);
                }
                return std::unexpected(EngineError{209, std::format("Vulkan output shape mismatch (got {}x{}x{}, want {}x{}x{})", out_gpu.w, out_gpu.h, out_gpu.c, tile_out_full_w, tile_out_full_h, channels)});
            }

            // Blend into every band the tile's output rect intersects. The
            // shader's out_x/out_y/out_w/out_h stay absolute (they drive the
            // weight ramps); dst_row0/y_start/clipped_h clip to the band window.
            const int out_y = static_cast<int>(region.y) * scale_factor_;
            const int first_band =
                band_geometry::first_band(region.y, scale_factor_, state.band_rows);
            const int last_band =
                band_geometry::last_band(region.y, region.height, scale_factor_, state.band_rows);
            for (int b = first_band; b <= last_band; ++b) {
                QueueTaskState::BandSlot& slot =
                    state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
                if (slot.band != b) {
                    return std::unexpected(
                        EngineError{206, "u8 queue band slot not claimed before blend"});
                }

                const int clip_y0 = b * state.band_rows;
                const int clip_y1 = std::min((b + 1) * state.band_rows, state.out_height);
                const int y_start = std::max(0, clip_y0 - out_y);
                const int y_end = std::min(tile_out_inner_h, clip_y1 - out_y);
                const int clipped_h = y_end - y_start;
                if (clipped_h <= 0) {
                    continue;
                }

                blend_bindings[0] = out_gpu;
                blend_bindings[1] = slot.acc;
                blend_bindings[2] = slot.weight;

                blend_constants[0].i = tile_out_inner_w;
                blend_constants[1].i = tile_out_inner_h;
                blend_constants[2].i = channels;
                blend_constants[3].i = state.out_width;
                blend_constants[4].i = state.out_height;
                blend_constants[5].i = static_cast<int>(region.x) * scale_factor_;
                blend_constants[6].i = out_y;
                blend_constants[7].i = state.task->config.overlap * scale_factor_;
                blend_constants[8].i = tile_out_full_w;
                blend_constants[9].i = tile_out_full_h;
                blend_constants[10].i = src_offset_x;
                blend_constants[11].i = src_offset_y;
                blend_constants[12].i = static_cast<int>(out_gpu.cstep);
                blend_constants[13].i = clip_y0;
                blend_constants[14].i = y_start;
                blend_constants[15].i = clipped_h;

                ncnn::VkMat blend_dispatcher;
                blend_dispatcher.w = tile_out_inner_w;
                blend_dispatcher.h = clipped_h;
                blend_dispatcher.c = 1;
                cmd.record_pipeline(blend_tile_pipeline_.get(), blend_bindings,
                                    blend_constants, blend_dispatcher);
            }

            batch_output_keepalive.emplace_back(std::move(out_gpu));
            return {};
        };

        size_t rr_cursor = 0;
        bool outputs_downloaded = false;
        std::vector<ncnn::VkMat> clear_bindings(1);
        std::vector<ncnn::vk_constant_type> clear_constants(1);
        std::vector<ncnn::VkMat> pre_bindings(2);
        std::vector<ncnn::vk_constant_type> pre_constants(9);
        std::vector<ncnn::VkMat> normalize_quantize_bindings(3);
        std::vector<ncnn::vk_constant_type> normalize_quantize_constants(2);

        for (auto& cs : chunk_slots) {
            cs.keepalive.reserve(submit_budget);
            cs.submitted_tiles.assign(states.size(), 0);
            cs.last_tile_xy.assign(states.size(), {0u, 0u});
        }

        auto acquire_slot_in_chw = [&](ChunkSlot& cs, int w, int h, int c)
            -> expected<ncnn::VkMat, EngineError> {
            for (size_t i = 0; i < cs.in_chw_pool.size(); ++i) {
                ncnn::VkMat& cand = cs.in_chw_pool[i];
                if (cand.w == w && cand.h == h && cand.c == c &&
                    cand.elemsize == in_elemsize && cand.elempack == 1) {
                    ncnn::VkMat reused = std::move(cand);
                    if (i + 1 < cs.in_chw_pool.size()) {
                        cand = std::move(cs.in_chw_pool.back());
                    }
                    cs.in_chw_pool.pop_back();
                    return reused;
                }
            }
            ncnn::VkMat fresh;
            fresh.create(w, h, c, in_elemsize, 1, blob_vkallocator);
            if (auto oom = detail::check_vkmat_allocated(fresh, "tile net input")) {
                return std::unexpected(*oom);
            }
            return fresh;
        };

        auto publish_band_copies = [](std::vector<BandFlushCopy>& copies)
            -> expected<void, EngineError> {
            for (const auto& copy : copies) {
                if (copy.dst != nullptr) {
                    std::memcpy(copy.dst, copy.scratch.data, copy.bytes);
                } else if (copy.sink_task != nullptr) {
                    try {
                        copy.sink_task->row_band_sink(
                            copy.sink_row0, copy.sink_rows,
                            static_cast<const uint8_t*>(copy.scratch.data));
                    } catch (const std::exception& e) {
                        return std::unexpected(EngineError{1,
                            std::format("output sink failed: {}", e.what())});
                    } catch (...) {
                        return std::unexpected(EngineError{1,
                            "output sink failed (unknown exception)"});
                    }
                }
            }
            return {};
        };

        auto flush_chunk_slot = [&](size_t s) -> expected<void, EngineError> {
            ChunkSlot& cs = chunk_slots[s];
            if (!cs.pending) {
                return {};
            }
            auto perf_t_sub_start = std::chrono::steady_clock::now();
            auto wait_res = watchdog_submitter.wait_inflight(cs.pending_future);
            if (cs_perf) {
                perf_submit_ms += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - perf_t_sub_start).count();
            }
            if (!wait_res.has_value()) {
                leak_queue_resources({}, {});
                return std::unexpected(wait_res.error());
            }
            cs.pending = false;
            const int submit_ret = wait_res.value();
            if (submit_ret != 0) {
                if (cs.all_tiles_scheduled) {
                    // Device-lost aftermath (phenotype A): retryable after a
                    // stack rebuild (see core/gpu_retry.hpp).
                    return std::unexpected(EngineError{214,
                        std::format("Vulkan queue normalize+quantize/download failed (error {})", submit_ret),
                        /*transient_gpu=*/true});
                }
                return std::unexpected(EngineError{210,
                    std::format("Vulkan submit failed (error {})", submit_ret),
                    /*transient_gpu=*/true});
            }
            if (auto published = publish_band_copies(cs.band_flush_copies);
                !published.has_value()) {
                return published;
            }
            cs.band_flush_copies.clear();

            for (size_t i = 0; i < states.size(); ++i) {
                const int completed = cs.submitted_tiles[i];
                if (completed <= 0) {
                    continue;
                }
                auto& state = states[i];
                state.progress.completed_tiles += completed;
                if (state.progress.completed_tiles > state.progress.total_tiles) {
                    state.progress.completed_tiles = state.progress.total_tiles;
                }
                state.progress.current_tile_x = cs.last_tile_xy[i].first;
                state.progress.current_tile_y = cs.last_tile_xy[i].second;
                if (state.task->progress_callback) {
                    state.task->progress_callback(state.progress);
                }
            }

            // Fence signaled: return in_chw_used back to this slot's scratch pool
            // and release out_gpu keepalives before resetting the command buffer.
            for (auto& m : cs.in_chw_used) {
                if (cs.in_chw_pool.size() < submit_budget) {
                    cs.in_chw_pool.push_back(std::move(m));
                }
            }
            cs.in_chw_used.clear();
            cs.keepalive.clear();
            if (cs.cmd) {
                const int reset_ret = cs.cmd->reset();
                if (reset_ret != 0) {
                    return std::unexpected(EngineError{210,
                        std::format("Vulkan command buffer reset failed (error {})", reset_ret),
                        /*transient_gpu=*/true});
                }
            }
            return {};
        };

        size_t chunk_counter = 0;
        while (true) {
            if (cancel_flag) {
                return fail_with_drain(EngineError{3, "Processing cancelled"});
            }

            const size_t slot_idx = chunk_counter & 1;
            chunk_counter++;
            if (auto flushed = flush_chunk_slot(slot_idx); !flushed.has_value()) {
                return fail_with_drain(flushed.error());
            }

            ChunkSlot& cs = chunk_slots[slot_idx];
            if (!cs.cmd) {
                cs.cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
            }
            ncnn::VkCompute& cmd = *cs.cmd;
            cs.keepalive.clear();
            cs.in_chw_used.clear();
            cs.band_flush_copies.clear();
            std::fill(cs.submitted_tiles.begin(), cs.submitted_tiles.end(), 0);
            cs.all_tiles_scheduled = false;

            auto perf_t_rec_start = std::chrono::steady_clock::now();
            size_t scheduled_tiles = 0;
            size_t idle_rounds = 0;

            while (scheduled_tiles < submit_budget && idle_rounds < states.size()) {
                QueueTaskState& state = states[rr_cursor];
                const auto& regions = *state.task->regions;
                bool did_work = false;
                size_t local_budget = (states.size() == 1)
                    ? submit_budget
                    : static_cast<size_t>(std::max(1, state.task->config.batch_size));
                while (local_budget > 0 &&
                       state.region_cursor < regions.size() &&
                       scheduled_tiles < submit_budget) {
                    const auto& region = regions[state.region_cursor];
                    const auto& pad_info = task_pad_infos[state.task_index][state.region_cursor];
                    const int tile_in_w = pad_info.in_w;
                    const int tile_in_h = pad_info.in_h;
                    const size_t tile_in_total =
                        static_cast<size_t>(tile_in_w) * static_cast<size_t>(tile_in_h) *
                        static_cast<size_t>(state.task->channels);
                    if (tile_in_total == 0) {
                        return fail_with_drain(EngineError{206, "Invalid tile dimensions"});
                    }

                    // Check band-slot availability before touching the command
                    // buffer. If a band slot is still held by a band that
                    // became final earlier in this chunk, end this task's slice
                    // here so the chunk-end flush frees it cleanly.
                    const int first_band =
                        band_geometry::first_band(region.y, scale_factor_, state.band_rows);
                    const int last_band = band_geometry::last_band(
                        region.y, region.height, scale_factor_, state.band_rows);
                    bool band_conflict = false;
                    for (int b = first_band; b <= last_band; ++b) {
                        const QueueTaskState::BandSlot& bslot =
                            state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
                        if (bslot.band >= 0 && bslot.band != b) {
                            band_conflict = true;
                            break;
                        }
                    }
                    if (band_conflict) {
                        if (scheduled_tiles == 0) {
                            return fail_with_drain(
                                EngineError{206, "u8 queue band slot reuse before flush"});
                        }
                        break;
                    }

                    // Claim bands and batch any pending recycle clears into this
                    // chunk's command buffer before the tile executes/blends.
                    for (int b = first_band; b <= last_band; ++b) {
                        QueueTaskState::BandSlot& bslot =
                            state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
                        if (bslot.band != b) {
                            if (bslot.needs_clear) {
                                ncnn::VkMat clear_dispatcher{};
                                clear_dispatcher.h = 1;
                                clear_dispatcher.c = 1;
                                clear_bindings[0] = bslot.acc;
                                clear_constants[0].i = state.band_acc_elems;
                                clear_dispatcher.w = state.band_acc_elems;
                                cmd.record_pipeline(clear_output_pipeline_.get(),
                                                    clear_bindings, clear_constants,
                                                    clear_dispatcher);
                                clear_bindings[0] = bslot.weight;
                                clear_constants[0].i = state.band_weight_elems;
                                clear_dispatcher.w = state.band_weight_elems;
                                cmd.record_pipeline(clear_output_pipeline_.get(),
                                                    clear_bindings, clear_constants,
                                                    clear_dispatcher);
                                bslot.needs_clear = false;
                            }
                            bslot.band = b;
                        }
                    }

                    auto in_chw_res = acquire_slot_in_chw(
                        cs, pad_info.net_in_w, pad_info.net_in_h, state.task->channels);
                    if (!in_chw_res.has_value()) {
                        return fail_with_drain(in_chw_res.error());
                    }
                    ncnn::VkMat in_gpu_chw = std::move(in_chw_res.value());

                    pre_bindings[0] = state.in_gpu_full;
                    pre_bindings[1] = in_gpu_chw;

                    pre_constants[0].i = state.task->input_width;
                    pre_constants[1].i = state.task->input_height;
                    pre_constants[2].i = state.task->channels;
                    pre_constants[3].i = pad_info.net_tile_x;
                    pre_constants[4].i = pad_info.net_tile_y;
                    pre_constants[5].i = pad_info.net_in_w;
                    pre_constants[6].i = pad_info.net_in_h;
                    pre_constants[7].i = static_cast<int>(in_gpu_chw.cstep);
                    pre_constants[8].i = (model_prepadding_ > 0) ? 1 : 0;  // border replicate

                    ncnn::VkMat pre_dispatcher;
                    pre_dispatcher.w = (pad_info.net_in_w + 1) / 2;
                    pre_dispatcher.h = pad_info.net_in_h;
                    pre_dispatcher.c = 1;
                    cmd.record_pipeline(preproc_hwc_crop_u8_to_chw_.get(), pre_bindings, pre_constants, pre_dispatcher);

                    auto record_result = record_tile_outputs(cmd, state, region, pad_info, in_gpu_chw,
                                                             cs.keepalive, tile_in_w, tile_in_h);
                    if (!record_result.has_value()) {
                        return fail_with_drain(record_result.error());
                    }
                    cs.in_chw_used.emplace_back(std::move(in_gpu_chw));

                    state.region_cursor++;
                    cs.submitted_tiles[rr_cursor]++;
                    cs.last_tile_xy[rr_cursor] = {region.x, region.y};
                    scheduled_tiles++;
                    local_budget--;
                    did_work = true;
                }

                rr_cursor = (rr_cursor + 1) % states.size();
                idle_rounds = did_work ? 0 : (idle_rounds + 1);
            }

            if (scheduled_tiles == 0) {
                break;
            }

            bool all_tiles_scheduled = true;
            for (const auto& state : states) {
                if (state.region_cursor < state.task->regions->size()) {
                    all_tiles_scheduled = false;
                    break;
                }
            }
            cs.all_tiles_scheduled = all_tiles_scheduled;

            // Flush bands that became final: every tile with index <
            // region_cursor has completed after this chunk's submit, so a band
            // whose last intersecting region is below the cursor is final.
            for (auto& state : states) {
                while (state.next_band_to_flush < state.band_count &&
                       band_geometry::is_final(state.band_last_region,
                                               state.next_band_to_flush,
                                               static_cast<int>(state.region_cursor) - 1)) {
                    const int b = state.next_band_to_flush++;
                    QueueTaskState::BandSlot& slot =
                        state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
                    if (slot.band != b) {
                        return fail_with_drain(
                            EngineError{206, "u8 queue band flush before its last region"});
                    }
                    const int row0 = b * state.band_rows;
                    const int rows = std::min(state.band_rows, state.out_height - row0);
                    const int band_pixels = rows * state.out_width;

                    normalize_quantize_bindings[0] = slot.acc;
                    normalize_quantize_bindings[1] = slot.weight;
                    normalize_quantize_bindings[2] = slot.u8;

                    normalize_quantize_constants[0].i = band_pixels;
                    normalize_quantize_constants[1].i = state.task->channels;

                    ncnn::VkMat normalize_quantize_dispatcher;
                    normalize_quantize_dispatcher.w =
                        (state.task->channels == 3)
                            ? ((band_pixels + 3) / 4)
                            : ((band_pixels * state.task->channels + 3) / 4);
                    normalize_quantize_dispatcher.h = 1;
                    normalize_quantize_dispatcher.c = 1;
                    cmd.record_pipeline(normalize_quantize_output_pipeline_.get(),
                                        normalize_quantize_bindings,
                                        normalize_quantize_constants,
                                        normalize_quantize_dispatcher);

                    ncnn::Mat band_scratch = detail::record_u8_download(cmd, slot.u8, opt);
                    if (band_scratch.data == nullptr) {
                        return fail_with_drain(EngineError{kErrOutOfMemory,
                            "out of host memory for u8 download scratch"});
                    }
                    BandFlushCopy copy;
                    copy.scratch = std::move(band_scratch);
                    if (state.task->row_band_sink) {
                        copy.sink_task = state.task;
                        copy.sink_row0 = row0;
                        copy.sink_rows = rows;
                    } else {
                        copy.dst = state.task->output_data +
                                   static_cast<size_t>(row0) * static_cast<size_t>(state.out_width) *
                                       static_cast<size_t>(state.task->channels);
                    }
                    copy.bytes = static_cast<size_t>(rows) * static_cast<size_t>(state.out_width) *
                                 static_cast<size_t>(state.task->channels);
                    cs.band_flush_copies.push_back(std::move(copy));
                    slot.band = -1;  // released: the ring may reuse it
                    slot.needs_clear = true;
                }
            }

            auto perf_t_rec_end = std::chrono::steady_clock::now();
            if (cs_perf) perf_record_ms += std::chrono::duration<double, std::milli>(perf_t_rec_end - perf_t_rec_start).count();

            cs.pending_future = watchdog_submitter.submit_async(cmd);
            cs.pending = true;
            last_submitted_slot = slot_idx;
            if (cs_perf) {
                perf_submits++;
            }

            if (all_tiles_scheduled) {
                outputs_downloaded = true;
                break;
            }
        }

        // Drain both double-buffered slots, older chunk first.
        if (auto flushed = flush_chunk_slot(chunk_counter & 1); !flushed.has_value()) {
            return fail_with_drain(flushed.error());
        }
        if (auto flushed = flush_chunk_slot((chunk_counter + 1) & 1); !flushed.has_value()) {
            return fail_with_drain(flushed.error());
        }

        if (!outputs_downloaded) {
            // Defensive: a normal run downloads every band in its
            // all_tiles_scheduled round; this covers whatever is left.
            auto cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
            std::vector<BandFlushCopy> tail_copies;
            for (auto& state : states) {
                while (state.next_band_to_flush < state.band_count) {
                    const int b = state.next_band_to_flush++;
                    QueueTaskState::BandSlot& slot =
                        state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
                    if (slot.band != b) {
                        return std::unexpected(
                            EngineError{206, "u8 queue band tail flush before its last region"});
                    }
                    const int row0 = b * state.band_rows;
                    const int rows = std::min(state.band_rows, state.out_height - row0);
                    const int band_pixels = rows * state.out_width;

                    normalize_quantize_bindings[0] = slot.acc;
                    normalize_quantize_bindings[1] = slot.weight;
                    normalize_quantize_bindings[2] = slot.u8;

                    normalize_quantize_constants[0].i = band_pixels;
                    normalize_quantize_constants[1].i = state.task->channels;

                    ncnn::VkMat normalize_quantize_dispatcher;
                    normalize_quantize_dispatcher.w =
                        (state.task->channels == 3)
                            ? ((band_pixels + 3) / 4)
                            : ((band_pixels * state.task->channels + 3) / 4);
                    normalize_quantize_dispatcher.h = 1;
                    normalize_quantize_dispatcher.c = 1;
                    cmd->record_pipeline(normalize_quantize_output_pipeline_.get(),
                                         normalize_quantize_bindings,
                                         normalize_quantize_constants,
                                         normalize_quantize_dispatcher);

                    ncnn::Mat band_scratch = detail::record_u8_download(*cmd, slot.u8, opt);
                    if (band_scratch.data == nullptr) {
                        return std::unexpected(EngineError{kErrOutOfMemory,
                            "out of host memory for u8 download scratch"});
                    }
                    BandFlushCopy copy;
                    copy.scratch = std::move(band_scratch);
                    if (state.task->row_band_sink) {
                        copy.sink_task = state.task;
                        copy.sink_row0 = row0;
                        copy.sink_rows = rows;
                    } else {
                        copy.dst = state.task->output_data +
                                   static_cast<size_t>(row0) * static_cast<size_t>(state.out_width) *
                                       static_cast<size_t>(state.task->channels);
                    }
                    copy.bytes = static_cast<size_t>(rows) * static_cast<size_t>(state.out_width) *
                                 static_cast<size_t>(state.task->channels);
                    tail_copies.push_back(std::move(copy));
                    slot.band = -1;  // released: the ring may reuse it
                    slot.needs_clear = true;
                }
            }

            auto submit_res = watchdog_submitter.submit(*cmd);
            if (!submit_res.has_value()) {
                leak_queue_resources(std::move(cmd), {});
                return std::unexpected(submit_res.error());
            }
            const int submit_ret = submit_res.value();
            if (submit_ret != 0) {
                return std::unexpected(EngineError{214, std::format(
                    "Vulkan queue normalize+quantize/download failed (error {})", submit_ret), /*transient_gpu=*/true});
            }
            if (auto published = publish_band_copies(tail_copies);
                !published.has_value()) {
                return published;
            }
        }

        // ---- TEMP PERF INSTRUMENTATION print ----
        if (cs_perf) {
            double perf_total_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - perf_t0).count();
            LOG_INFO("Engine",
                "[PERF] u8_queue pipeline: tiles={} submits={} total={:.1f}ms record={:.1f}ms submit={:.1f}ms "
                "(submit={:.0f}% of total, {:.3f}ms/submit)",
                perf_tiles_total, perf_submits, perf_total_ms, perf_record_ms, perf_submit_ms,
                perf_total_ms > 0 ? 100.0 * perf_submit_ms / perf_total_ms : 0.0,
                perf_submits > 0 ? perf_submit_ms / static_cast<double>(perf_submits) : 0.0);
        }
        // ---- END TEMP ----

        return {};
#else
        (void)tasks;
        (void)cancel_flag;
        return std::unexpected(EngineError{200, "Vulkan not available"});
#endif
    }

} // namespace upix
