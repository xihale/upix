// GPU u8 tile-processing pipeline (4-pass double-buffered submit + CPU fallback).
// Split out of ncnn_gpu_pipeline.cpp for readability.

#include "engine.hpp"
#include "gpu_retry.hpp"
#include "ncnn_engine_impl.hpp"
#include "ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#endif
#include "tile_types.hpp"
#include "tta.hpp"
#include "utils/logger.hpp"
#include <net.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <pipeline.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>
#include <expected>

namespace upix {

auto NCNNEngineImpl::process_tiles_gpu_u8(const uint8_t* input_data, uint8_t* output_data, int input_width,
                                          int input_height, int channels, const std::vector<TileRegion>& regions,
                                          const TileConfig& config,
                                          std::function<void(const ProcessingProgress&)> progress_callback,
                                          const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
#if NCNN_VULKAN
        if (!supports_gpu_tile_pipeline_u8()) {
            return std::unexpected(EngineError{201, "GPU u8 tile pipeline not available"});
        }
        if (channels <= 0 || input_width <= 0 || input_height <= 0) {
            return std::unexpected(EngineError{202, "Invalid input dimensions"});
        }
        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }

        const int out_width = input_width * scale_factor_;
        const int out_height = input_height * scale_factor_;
        const size_t out_total =
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
            static_cast<size_t>(channels);
        const size_t out_total_pixels =
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height);
        if (out_total > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return std::unexpected(EngineError{203, "Output image too large for Vulkan tile pipeline"});
        }

        const size_t in_total_full =
            static_cast<size_t>(input_width) * static_cast<size_t>(input_height) *
            static_cast<size_t>(channels);
        if (in_total_full > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return std::unexpected(EngineError{205, "Input image too large for Vulkan tile pipeline"});
        }
        const size_t staging_pass_bytes =
            ((in_total_full + 3u) & ~size_t(3u)) + ((out_total + 3u) & ~size_t(3u));
        detail::VkPipelineContext vk_ctx{vkdev_, net_->opt, staging_pass_bytes};
        struct StagingErrorGuard {
            detail::VkAllocGuard& guard;
            bool committed = false;
            ~StagingErrorGuard() {
                if (!committed) {
                    guard.force_clear_staging = true;
                }
            }
        } staging_error_guard{vk_ctx.alloc_guard};
        ncnn::VkAllocator* blob_vkallocator = vk_ctx.blob;
        ncnn::VkAllocator* staging_vkallocator = vk_ctx.staging;
        ncnn::Option& opt = vk_ctx.opt;

        // OOM preflight (full-output accumulator + weight map + u8 download
        // staging + per-tile working set) — before any big allocation. The
        // u8 staging is created late (last batch) but sized like the output,
        // so it is budgeted up front.
        if (auto oom = detail::check_gpu_memory_budget(
                *this,
                detail::full_output_gpu_bytes(static_cast<size_t>(out_width), static_cast<size_t>(out_height), channels,
                                              true) +
                    detail::tile_working_set_bytes(config, channels, model_prepadding_, model_layer_count()),
                "u8 tile pipeline")) {
            return std::unexpected(*oom);
        }

        // Fallback tier (legacy whole-image accumulator): this path holds a
        // float accumulator + weight map for the ENTIRE output image
        // (out_gpu_hwc / out_gpu_weight). The banded implementation lives in
        // process_tiles_gpu_u8_queue above and TileProcessor::process_image_u8
        // prefers it; this function only runs when the engine has no queue tier
        // (older/limited devices: the crop-u8 or normalize-quantize shaders are
        // missing) or when the queue tier fails at dispatch. Keep it working as
        // the fallback rather than deleting it — but keep the two u8 tiers'
        // shaders, weights and normalize/quantize math identical.
        // Routing between the tiers is pinned by cli/tests/test_tile_u8_gpu_route.cpp;
        // pixel-level equivalence of the two tiers needs a real Vulkan device and
        // is not covered by the host tests.
        ncnn::VkMat out_gpu_hwc;
        out_gpu_hwc.create(static_cast<int>(out_total), 4u, blob_vkallocator);
        ncnn::VkMat out_gpu_weight;
        out_gpu_weight.create(static_cast<int>(out_total_pixels), 4u, blob_vkallocator);
        if (auto oom = detail::check_vkmat_allocated(out_gpu_hwc, "u8 tile output accumulator")) {
            return std::unexpected(*oom);
        }
        if (auto oom = detail::check_vkmat_allocated(out_gpu_weight, "u8 tile weight map")) {
            return std::unexpected(*oom);
        }

        const auto device_submit_mutex = detail::acquire_vulkan_device_submit_mutex(vkdev_);

        {
            ncnn::VkCompute cmd(vkdev_);
            detail::record_clear_acc_weight(
                cmd, clear_output_pipeline_.get(),
                out_gpu_hwc, static_cast<int>(out_total),
                out_gpu_weight, static_cast<int>(out_total_pixels));

            int submit_ret = detail::submit_and_wait_locked(cmd, device_submit_mutex);
            if (submit_ret != 0) {
                return std::unexpected(EngineError{204, std::format("Vulkan clear failed (error {})", submit_ret),
                                                   /*transient_gpu=*/true});
            }
        }

        ProcessingProgress progress;
        progress.total_tiles = static_cast<int>(regions.size());
        progress.completed_tiles = 0;

        // 4-Pass Disjoint Tile Batching:
        // Tiles with grid coordinates of the same parity (gx % 2, gy % 2) have strictly non-overlapping
        // inner and output blending areas. All tiles within the same pass can be safely recorded and
        // executed in the SAME VkCompute command buffer without memory hazards.
        bool use_gpu_crop = gpu_crop_u8_pipeline_ready_;
        if (config.tta_mode && !use_gpu_crop) {
            return std::unexpected(EngineError{201, "GPU u8 TTA requires GPU crop pipeline"});
        }
        ncnn::VkMat in_gpu_full;
        if (use_gpu_crop) {
            ncnn::VkCompute cmd(vkdev_);
            std::vector<ncnn::VkMat> u8_upload_staging;
            if (!detail::stage_u8_input(cmd, staging_vkallocator,
                                input_data, in_total_full,
                                opt, in_gpu_full, u8_upload_staging)) {
                return std::unexpected(EngineError{212, "Vulkan u8 input upload failed (staging)"});
            }
            int submit_ret = detail::submit_and_wait_locked(cmd, device_submit_mutex);
            if (submit_ret != 0) {
                return std::unexpected(EngineError{212, std::format("Vulkan u8 input upload failed (error {})", submit_ret),
                                                   /*transient_gpu=*/true});
            }
        }

        const detail::NetIoIndexes net_io = detail::resolve_net_io_indexes(*net_);

        const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;
        auto record_tile_outputs = [&](ncnn::VkCompute& cmd, const TileRegion& region,
                                       const detail::TilePadInfo& pad_info, ncnn::VkMat& in_gpu_chw,
                                       std::vector<ncnn::VkMat>& batch_keepalive, int transform_id = 0,
                                       float weight_scale = 1.0f) -> std::expected<void, EngineError> {
            auto extracted = detail::extract_tile_for_blend(
                *net_, vkdev_, cmd, vk_ctx, net_io, in_gpu_chw, region, pad_info, channels, out_width, out_height,
                config.overlap, scale_factor_, transform_id, weight_scale, &batch_keepalive);
            if (!extracted.has_value()) {
                return std::unexpected(extracted.error());
            }
            ncnn::VkMat out_gpu = std::move(extracted->out_gpu);
            detail::BlendTileParams& blend_params = extracted->blend_params;
            blend_params.dst_row0 = 0;  // full image
            blend_params.clip_y0 = 0;
            blend_params.clip_y1 = out_height;
            detail::record_blend_tile(cmd, blend_tile_pipeline_.get(), out_gpu,
                                      out_gpu_hwc, out_gpu_weight, blend_params);
            batch_keepalive.emplace_back(std::move(out_gpu));

            return {};
        };

        const bool use_direct_staging = detail::should_use_direct_staging_shaders(vkdev_->info);

        // Records normalize+quantize into a word-packed destination buffer
        // (direct-staging VkMat on unified GPUs or device-local VkMat on
        // discrete GPUs).
        auto record_normalize_quantize = [&](ncnn::VkCompute& cmd, ncnn::VkMat& out_u8_target) {
            std::vector<ncnn::VkMat> normalize_quantize_bindings(3);
            normalize_quantize_bindings[0] = out_gpu_hwc;
            normalize_quantize_bindings[1] = out_gpu_weight;
            normalize_quantize_bindings[2] = out_u8_target;

            std::vector<ncnn::vk_constant_type> normalize_quantize_constants(2);
            normalize_quantize_constants[0].i = static_cast<int>(out_total_pixels);
            normalize_quantize_constants[1].i = channels;

            ncnn::VkMat normalize_quantize_dispatcher;
            normalize_quantize_dispatcher.w =
                (channels == 3) ? ((static_cast<int>(out_total_pixels) + 3) / 4)
                                : ((static_cast<int>(out_total_pixels) * channels + 3) / 4);
            normalize_quantize_dispatcher.h = 1;
            normalize_quantize_dispatcher.c = 1;
            cmd.record_pipeline(normalize_quantize_output_pipeline_.get(), normalize_quantize_bindings,
                                normalize_quantize_constants, normalize_quantize_dispatcher);
        };

        bool output_downloaded = false;

        if (use_gpu_crop && preproc_hwc_crop_u8_to_chw_ == nullptr) {
            return std::unexpected(EngineError{213, "GPU u8 crop pipeline unavailable"});
        }

        // ---- TEMP PERF INSTRUMENTATION (crop-u8 hot path) ----
        const bool cs_perf2 = std::getenv("UPIX_PIPELINE_TIMER") != nullptr;
        double p2_record_ms = 0.0, p2_submit_ms = 0.0;
        long p2_submits = 0, p2_tiles = static_cast<long>(regions.size());
        auto p2_t0 = std::chrono::steady_clock::now();
        // ---- END TEMP ----

        if (use_gpu_crop) {
            LOG_INFO("Engine", "Using GPU tile pipeline with 4-pass disjoint tile batching");

            const auto pass_indices = detail::partition_disjoint_tile_passes(regions, config);
            const size_t base_max_tiles = detail::max_tiles_per_submit_for_heap(
                static_cast<size_t>(vkdev_->get_heap_budget()));
            // Under TTA, each tile retains only one per-tile scratch accumulator
            // instead of 8 out_gpu outputs; divide by 4 to bound per-chunk inference
            // dispatches while restoring multi-tile chunking.
            const size_t max_tiles_per_submit =
                config.tta_mode ? std::max<size_t>(2, base_max_tiles / size_t{4}) : base_max_tiles;

            // ---- Chunk submit/execute overlap --------------------------------
            // submit_and_wait() blocks the recording thread until the GPU has
            // finished the whole chunk, so the GPU idles whenever the CPU
            // records the next chunk (4-5% of the pipeline wall time, see the
            // UPIX_PIPELINE_TIMER p2_record_ms/p2_submit_ms split). ncnn
            // 20260526's VkCompute still offers no fence-based submit (public
            // API: submit_and_wait()/reset() only; the command buffer and
            // fence are private), so instead the blocking half of
            // submit_and_wait
            // moves to a dedicated submit thread and two alternating
            // VkCompute objects double-buffer the chunks: the CPU records
            // chunk N+1 while chunk N executes on the GPU.
            //
            // Safety rules this structure must preserve:
            //  * ncnn does not reference-track VkBufferMemory — every VkMat a
            //    recorded command buffer touches (tile inputs, tile outputs,
            //    download staging) stays alive in the slot's keepalive until
            //    the chunk's fence has signalled, and is only recycled /
            //    reset afterwards (never while in flight).
            //  * Only the main thread mutates the blob/staging allocators
            //    (record, reset, keepalive recycle); the submit thread runs
            //    submit_and_wait() only, which touches neither. Vulkan-wise
            //    each VkCompute owns its private command pool/buffer/fence,
            //    and the queue is handed out by ncnn's mutex-guarded
            //    acquire_queue/reclaim_queue.
            //  * Submits stay strictly ordered (single submit thread, FIFO
            //    queue), so cross-chunk WAR hazards on the shared full-image
            //    buffers keep the submission-order dependency they rely on.
            //  * Double buffering holds one extra chunk of tile in/out
            //    buffers (~77MB at 64 x 200px tiles, fp16) on top of the
            //    existing budget; intermediates keep being recycled within
            //    a chunk's recording as before.
            struct ChunkSlot {
                std::unique_ptr<ncnn::VkCompute> cmd;
                std::vector<ncnn::VkMat> keepalive;
                const std::vector<size_t>* indices = nullptr;  // pass_indices[p], stable
                size_t chunk_begin = 0;
                size_t chunk_end = 0;
                bool pending = false;
                bool pending_is_last = false;
                ncnn::VkMat pending_out_u8_staging;
                ncnn::Mat pending_scratch;
                std::future<int> pending_future;
            };
            ChunkSlot slots[2];

            // Watchdog window for phenotype B (a fence that never signals;
            // the observed hangs never recover). Parsed once per process —
            // the env is fixed at startup. 0 = disabled, restoring the old
            // unbounded wait.
            static const std::chrono::seconds submit_watchdog =
                gpu_submit_watchdog_from_env();

            struct SubmitJob {
                ncnn::VkCompute* cmd;
                std::promise<int> result;
            };
            // The whole submit-thread apparatus lives on the heap: when the
            // watchdog abandons the thread, the state is release()d (leaked)
            // because the detached thread still references the mutex/cv/deque
            // and the popped job's promise — destroying any of them under the
            // thread would be use-after-free. On normal or early exit,
            // ~SubmitThreadState() destroys `thread` first: std::jthread calls
            // request_stop() (waking condition_variable_any) and joins before
            // the queue, cv, and mutex are torn down.
            struct SubmitThreadState {
                std::mutex mutex;
                std::condition_variable_any cv;
                std::shared_ptr<std::mutex> submit_mutex;
                std::deque<SubmitJob> jobs;
                std::jthread thread;
            };
            auto submit_state = std::make_unique<SubmitThreadState>();
            submit_state->submit_mutex = device_submit_mutex;
            submit_state->thread = std::jthread([&st = *submit_state](std::stop_token stop_tok) {
                // TEST-ONLY (UPIX_TEST_INJECT_SUBMIT_STALL=1, default off):
                // never complete the FIRST submit, simulating a hung fence —
                // the flush_slot watchdog must convert the hang into a clean
                // stall error instead of wedging the process.
                const bool inject_stall = [] {
                    const char* v = std::getenv("UPIX_TEST_INJECT_SUBMIT_STALL");
                    return v != nullptr && v[0] == '1';
                }();
                static std::atomic<bool> stall_injected{false};
                while (true) {
                    SubmitJob job{nullptr, {}};
                    {
                        std::unique_lock<std::mutex> lock(st.mutex);
                        st.cv.wait(lock, stop_tok, [&] { return !st.jobs.empty(); });
                        if (st.jobs.empty()) {
                            return;  // stop requested and queue drained
                        }
                        job = std::move(st.jobs.front());
                        st.jobs.pop_front();
                    }
                    if (inject_stall && !stall_injected.exchange(true)) {
                        // TEST-ONLY: park forever with the promise
                        // unsatisfied; the popped job is unreachable.
                        for (;;) {
                            std::this_thread::sleep_for(std::chrono::seconds(1));
                        }
                    }
                    job.result.set_value(detail::submit_and_wait_locked(*job.cmd, st.submit_mutex));
                }
            });

            // Completion-ordered tile count (progress bookkeeping); the
            // record-side count below drives the is_last_batch decision.
            size_t total_completed_tiles = 0;
            size_t tiles_recorded = 0;
            size_t chunk_counter = 0;

            // Wait for the chunk recorded into slot `s` two iterations ago,
            // then do its post-completion work (output copy, progress,
            // keepalive recycle, command reset) on the main thread.
            //
            // Watchdog (phenotype B containment): when the bounded wait
            // times out, the submit thread is declared abandoned. Everything
            // the thread or the wedged submission still references is LEAKED
            // on purpose — the VkComputes (their fences are what the thread
            // waits on), the keepalive/accumulator VkMats (their buffers
            // would be recycled into the blob allocator and re-handed to the
            // next job while the wedged submission still writes them), the
            // allocators (VkAllocGuard cleanup would clear/reclaim device
            // memory under the wedged submission), and the submit-thread
            // state (the detached thread still touches it). The engine owner
            // leaks the engine in response to the stall marker
            // (is_stalled_gpu_failure); the leaked engine keeps
            // g_engines_alive > 0, which refuses every later teardown for
            // this process — the accepted cost of exiting cleanly.
            auto abandon_after_stall = [&]() {
                struct StalledContext {
                    std::vector<std::unique_ptr<ncnn::VkCompute>> cmds;
                    std::vector<ncnn::VkMat> mats;
                };
                auto* leaked = new StalledContext();
                for (auto& s : slots) {
                    if (s.cmd) {
                        leaked->cmds.push_back(std::move(s.cmd));
                    }
                    for (auto& m : s.keepalive) {
                        leaked->mats.push_back(std::move(m));
                    }
                    s.keepalive.clear();
                    if (!s.pending_out_u8_staging.empty()) {
                        leaked->mats.push_back(std::move(s.pending_out_u8_staging));
                    }
                    s.pending_out_u8_staging = ncnn::VkMat();
                }
                leaked->mats.push_back(std::move(out_gpu_hwc));
                leaked->mats.push_back(std::move(out_gpu_weight));
                leaked->mats.push_back(std::move(in_gpu_full));
                submit_state->thread.request_stop();
                submit_state->thread.detach();
                vk_ctx.disarm();  // disarm VkAllocGuard: leak the allocators
                (void)submit_state.release();  // the detached thread's mutex/cv/deque/promise
            };

            auto flush_slot = [&](size_t s) -> std::expected<void, EngineError> {
                ChunkSlot& slot = slots[s];
                if (!slot.pending) {
                    return {};
                }
                const auto p2_wait_start = std::chrono::steady_clock::now();
                int submit_ret = 0;
                bool stalled = false;
                if (submit_watchdog.count() > 0) {
                    if (slot.pending_future.wait_for(submit_watchdog) ==
                        std::future_status::ready) {
                        submit_ret = slot.pending_future.get();
                    } else {
                        // The fence will (per every observation of this
                        // phenotype) never signal. Abandon the thread and
                        // fail the call with the structured stall marker.
                        abandon_after_stall();
                        stalled = true;
                    }
                } else {
                    submit_ret = slot.pending_future.get();
                }
                if (stalled) {
                    LOG_ERROR("Engine",
                              "Vulkan submit stalled for {}s (watchdog) — the "
                              "submit thread is abandoned and the GPU stack "
                              "must be rebuilt by restarting the process",
                              submit_watchdog.count());
                    return std::unexpected(EngineError{kErrSubmitStalled,
                        "Vulkan submit stalled (watchdog) — GPU restart required",
                        /*transient_gpu=*/false, /*submit_stalled=*/true});
                }
                if (cs_perf2) {
                    p2_submit_ms += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - p2_wait_start).count();
                    p2_submits++;
                }
                slot.pending = false;
                if (submit_ret != 0) {
                    if (slot.pending_is_last) {
                        // Device-lost aftermath (phenotype A): the fence wait
                        // returned an error — retryable after a stack rebuild.
                        return std::unexpected(EngineError{214, std::format("Vulkan normalize+quantize/download failed (error {})", submit_ret),
                                                           /*transient_gpu=*/true});
                    }
                    return std::unexpected(EngineError{210, std::format("Vulkan submit failed (error {})", submit_ret),
                                                       /*transient_gpu=*/true});
                }
                if (slot.pending_is_last) {
                    if (use_direct_staging) {
                        if (slot.pending_out_u8_staging.data == nullptr ||
                            slot.pending_out_u8_staging.mapped_ptr() == nullptr) {
                            return std::unexpected(
                                EngineError{kErrOutOfMemory, "out of GPU memory mapping u8 download staging"});
                        }
                        slot.pending_out_u8_staging.allocator->invalidate(slot.pending_out_u8_staging.data);
                        std::memcpy(output_data, slot.pending_out_u8_staging.mapped_ptr(), out_total);
                        slot.pending_out_u8_staging.data->access_flags = VK_ACCESS_HOST_READ_BIT;
                        slot.pending_out_u8_staging.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
                    } else {
                        if (slot.pending_scratch.data == nullptr) {
                            return std::unexpected(
                                EngineError{kErrOutOfMemory, "out of host memory for u8 download scratch"});
                        }
                        std::memcpy(output_data, static_cast<const uint8_t*>(slot.pending_scratch.data), out_total);
                    }
                    output_downloaded = true;
                }

                detail::report_tile_progress_indexed(
                    regions, *slot.indices, slot.chunk_begin, slot.chunk_end,
                    progress, progress_callback);
                total_completed_tiles += slot.chunk_end - slot.chunk_begin;

                // Fence signalled — the chunk's buffers may be recycled now.
                slot.keepalive.clear();
                slot.pending_out_u8_staging = ncnn::VkMat();
                slot.pending_scratch = ncnn::Mat();
                if (slot.cmd) {
                    int reset_ret = slot.cmd->reset();
                    if (reset_ret != 0) {
                        return std::unexpected(EngineError{210, std::format("Vulkan command buffer reset failed (error {})", reset_ret),
                                                           /*transient_gpu=*/true});
                    }
                }
                return {};
            };

            for (size_t pass_id = 0; pass_id < 4; ++pass_id) {
                const auto& p_indices = pass_indices[pass_id];
                if (p_indices.empty()) continue;

                size_t pass_cursor = 0;
                while (pass_cursor < p_indices.size()) {
                    if (cancel_flag) {
                        return std::unexpected(EngineError{3, "Processing cancelled"});
                    }

                    // Reusing this slot means its previous chunk (recorded
                    // two chunks ago) must be complete first.
                    const size_t slot_idx = chunk_counter & 1;
                    chunk_counter++;
                    if (auto flushed = flush_slot(slot_idx); !flushed.has_value()) {
                        return std::unexpected(flushed.error());
                    }
                    ChunkSlot& slot = slots[slot_idx];
                    if (!slot.cmd) {
                        slot.cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
                    }
                    ncnn::VkCompute& cmd = *slot.cmd;

                    auto perf_t_rec_start2 = std::chrono::steady_clock::now();
                    size_t chunk_end = std::min(p_indices.size(), pass_cursor + max_tiles_per_submit);
                    size_t chunk_size = chunk_end - pass_cursor;

                    slot.indices = &p_indices;
                    slot.chunk_begin = pass_cursor;
                    slot.chunk_end = chunk_end;
                    slot.keepalive.clear();
                    slot.keepalive.reserve(chunk_size * (config.tta_mode ? size_t{3} : size_t{2}));

                    for (size_t i = pass_cursor; i < chunk_end; ++i) {
                        size_t r_idx = p_indices[i];
                        const auto& region = regions[r_idx];
                        if (!config.tta_mode) {
                            auto prep = detail::prepare_gpu_crop_tile(
                                cmd, preproc_hwc_crop_u8_to_chw_.get(), in_gpu_full, region,
                                input_width, input_height, channels, config.overlap,
                                scale_factor_, model_prepadding_, in_elemsize, blob_vkallocator);
                            if (!prep.has_value()) {
                                return std::unexpected(prep.error());
                            }
                            auto record_result = record_tile_outputs(
                                cmd, region, prep->pad_info, prep->in_gpu_chw, slot.keepalive);
                            if (!record_result.has_value()) {
                                return std::unexpected(record_result.error());
                            }
                            slot.keepalive.emplace_back(std::move(prep->in_gpu_chw));
                        } else {
                            const detail::TilePadInfo pad_info = detail::compute_tile_pad(
                                region, input_width, input_height, config.overlap,
                                scale_factor_, model_prepadding_);
                            if (static_cast<size_t>(pad_info.in_w) * static_cast<size_t>(pad_info.in_h) *
                                    static_cast<size_t>(channels) == 0) {
                                return std::unexpected(EngineError{206, "Invalid tile dimensions"});
                            }
                            constexpr std::array<int, tta::kNumTransforms> kTtaOrder{
                                0, 2, 4, 6, 1, 3, 5, 7};
                            constexpr float kTtaWeightScale =
                                1.0f / static_cast<float>(tta::kNumTransforms);
                            const detail::BlendTileParams base_blend_params = detail::make_blend_tile_params(
                                region, pad_info, channels, out_width, out_height, config.overlap, scale_factor_);
                            auto acc_res = detail::allocate_tta_tile_acc(base_blend_params.tile_out_inner_w,
                                                                         base_blend_params.tile_out_inner_h, channels,
                                                                         blob_vkallocator);
                            if (!acc_res.has_value()) {
                                return std::unexpected(acc_res.error());
                            }
                            ncnn::VkMat tta_tile_acc = std::move(acc_res.value());

                            const bool is_square = (pad_info.net_in_w == pad_info.net_in_h);
                            ncnn::VkMat in_gpu_chw_even;
                            ncnn::VkMat in_gpu_chw_odd;
                            for (size_t pass = 0; pass < kTtaOrder.size(); ++pass) {
                                const int t = kTtaOrder[pass];
                                const bool use_odd = tta::swaps_dimensions(t) && !is_square;
                                ncnn::VkMat& in_chw = use_odd ? in_gpu_chw_odd : in_gpu_chw_even;
                                if (in_chw.empty()) {
                                    const auto [net_w, net_h] =
                                        tta::transformed_dims(t, pad_info.net_in_w, pad_info.net_in_h);
                                    in_chw.create(net_w, net_h, channels, in_elemsize, 1, blob_vkallocator);
                                    if (auto oom = detail::check_vkmat_allocated(in_chw, "tile net input")) {
                                        return std::unexpected(*oom);
                                    }
                                }
                                detail::record_crop_to_chw(
                                    cmd, preproc_hwc_crop_u8_to_chw_.get(),
                                    in_gpu_full, in_chw,
                                    input_width, input_height, channels,
                                    pad_info, model_prepadding_ > 0, t);
                                auto extracted = detail::extract_tile_for_blend(
                                    *net_, vkdev_, cmd, vk_ctx, net_io, in_chw, region, pad_info, channels, out_width,
                                    out_height, config.overlap, scale_factor_, t, kTtaWeightScale);
                                if (!extracted.has_value()) {
                                    return std::unexpected(extracted.error());
                                }
                                detail::record_accumulate_tta_tile(
                                    cmd, accumulate_tta_tile_pipeline_.get(), extracted->out_gpu, tta_tile_acc,
                                    extracted->blend_params, t, pass > 0, kTtaWeightScale);
                            }
                            detail::BlendTileParams tta_blend =
                                detail::make_tta_blend_params(base_blend_params, tta_tile_acc.w, tta_tile_acc.h);
                            tta_blend.dst_row0 = 0; // full image
                            tta_blend.clip_y0 = 0;
                            tta_blend.clip_y1 = out_height;
                            detail::record_blend_tile(cmd, blend_tile_pipeline_.get(), tta_tile_acc, out_gpu_hwc,
                                                      out_gpu_weight, tta_blend);
                            slot.keepalive.emplace_back(std::move(tta_tile_acc));
                            if (!in_gpu_chw_even.empty()) {
                                slot.keepalive.emplace_back(std::move(in_gpu_chw_even));
                            }
                            if (!in_gpu_chw_odd.empty()) {
                                slot.keepalive.emplace_back(std::move(in_gpu_chw_odd));
                            }
                        }
                    }

                    const bool is_last_batch = (tiles_recorded + chunk_size == regions.size());
                    if (is_last_batch) {
                        if (use_direct_staging) {
                            ncnn::VkMat out_u8_staging;
                            out_u8_staging.create((static_cast<int>(out_total) + 3) / 4, 4u, 1, staging_vkallocator);
                            if (auto oom = detail::check_vkmat_allocated(out_u8_staging, "u8 tile download staging")) {
                                return std::unexpected(*oom);
                            }
                            if (out_u8_staging.mapped_ptr() == nullptr) {
                                return std::unexpected(
                                    EngineError{kErrOutOfMemory, "out of GPU memory mapping u8 tile download staging"});
                            }
                            record_normalize_quantize(cmd, out_u8_staging);
                            // Keep the direct-staging output buffer alive until the
                            // fence signals and flush_slot completes the host copy.
                            slot.pending_out_u8_staging = std::move(out_u8_staging);
                        } else {
                            ncnn::VkMat out_gpu_u8;
                            out_gpu_u8.create((static_cast<int>(out_total) + 3) / 4, 4u, blob_vkallocator);
                            if (auto oom = detail::check_vkmat_allocated(out_gpu_u8, "u8 tile download staging")) {
                                return std::unexpected(*oom);
                            }
                            record_normalize_quantize(cmd, out_gpu_u8);
                            slot.pending_scratch = detail::record_u8_download(cmd, out_gpu_u8, opt);
                            // Keep the device-local u8 buffer alive until the fence signals.
                            slot.keepalive.emplace_back(std::move(out_gpu_u8));
                        }
                    }
                    tiles_recorded += chunk_size;

                    if (cs_perf2) p2_record_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - perf_t_rec_start2).count();
                    // Hand the finished recording to the submit thread; the
                    // GPU starts it while the CPU records the next chunk.
                    {
                        std::promise<int> result;
                        slot.pending_future = result.get_future();
                        SubmitJob job{&cmd, std::move(result)};
                        {
                            std::lock_guard<std::mutex> lock(submit_state->mutex);
                            submit_state->jobs.push_back(std::move(job));
                        }
                        submit_state->cv.notify_one();
                        slot.pending = true;
                        slot.pending_is_last = is_last_batch;
                    }

                    pass_cursor = chunk_end;
                }
            }

            // Drain both slots, older chunk first.
            if (auto flushed = flush_slot(chunk_counter & 1); !flushed.has_value()) {
                return std::unexpected(flushed.error());
            }
            if (auto flushed = flush_slot((chunk_counter + 1) & 1); !flushed.has_value()) {
                return std::unexpected(flushed.error());
            }
        } else {
            auto batch_res = detail::run_prefetched_tile_batches<uint8_t>(
                input_data, input_width, input_height, channels, regions, config, scale_factor_, model_prepadding_,
                cancel_flag, [&](const detail::BatchWork<uint8_t>& current_batch) -> std::expected<void, EngineError> {
                    ncnn::VkCompute cmd(vkdev_);
                    std::vector<ncnn::VkMat> batch_keepalive;
                    batch_keepalive.reserve(current_batch.input_buffers.size() * 4);
                    for (size_t idx = 0; idx < current_batch.input_buffers.size(); ++idx) {
                        const size_t region_idx = current_batch.begin + idx;
                        const auto& region = regions[region_idx];
                        auto prep = detail::prepare_cpu_crop_tile<uint8_t>(
                            cmd, preproc_hwc_u8_to_chw_.get(), current_batch.input_buffers[idx].data(), region,
                            input_width, input_height, channels, config.overlap, scale_factor_, model_prepadding_,
                            in_elemsize, vk_ctx, batch_keepalive, use_direct_staging);
                        if (!prep.has_value()) {
                            return std::unexpected(prep.error());
                        }
                        auto record_result = record_tile_outputs(
                            cmd, region, prep->pad_info, prep->in_gpu_chw, batch_keepalive);
                        if (!record_result.has_value()) {
                            return std::unexpected(record_result.error());
                        }
                    }

                    ncnn::VkMat out_u8_staging;
                    ncnn::VkMat out_gpu_u8;
                    ncnn::Mat u8_scratch;
                    const bool is_last_batch = (current_batch.end == regions.size());
                    if (is_last_batch) {
                        if (use_direct_staging) {
                            out_u8_staging.create((static_cast<int>(out_total) + 3) / 4, 4u, 1, staging_vkallocator);
                            if (auto oom = detail::check_vkmat_allocated(out_u8_staging, "u8 tile download staging")) {
                                return std::unexpected(*oom);
                            }
                            if (out_u8_staging.mapped_ptr() == nullptr) {
                                return std::unexpected(
                                    EngineError{kErrOutOfMemory, "out of GPU memory mapping u8 tile download staging"});
                            }
                            record_normalize_quantize(cmd, out_u8_staging);
                        } else {
                            out_gpu_u8.create((static_cast<int>(out_total) + 3) / 4, 4u, blob_vkallocator);
                            if (auto oom = detail::check_vkmat_allocated(out_gpu_u8, "u8 tile download staging")) {
                                return std::unexpected(*oom);
                            }
                            record_normalize_quantize(cmd, out_gpu_u8);
                            u8_scratch = detail::record_u8_download(cmd, out_gpu_u8, opt);
                        }
                    }

                    int submit_ret = detail::submit_and_wait_locked(cmd, device_submit_mutex);
                    if (submit_ret != 0) {
                        if (is_last_batch) {
                            // Device-lost aftermath (phenotype A): retryable after
                            // a stack rebuild (see core/gpu_retry.hpp).
                            return std::unexpected(EngineError{214, std::format("Vulkan normalize+quantize/download failed (error {})", submit_ret),
                                                               /*transient_gpu=*/true});
                        }
                        return std::unexpected(EngineError{210, std::format("Vulkan submit failed (error {})", submit_ret),
                                                           /*transient_gpu=*/true});
                    }
                    if (is_last_batch) {
                        if (use_direct_staging) {
                            out_u8_staging.allocator->invalidate(out_u8_staging.data);
                            std::memcpy(output_data, out_u8_staging.mapped_ptr(), out_total);
                            out_u8_staging.data->access_flags = VK_ACCESS_HOST_READ_BIT;
                            out_u8_staging.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
                        } else {
                            if (u8_scratch.data == nullptr) {
                                return std::unexpected(
                                    EngineError{kErrOutOfMemory, "out of host memory for u8 download scratch"});
                            }
                            std::memcpy(output_data, static_cast<const uint8_t*>(u8_scratch.data), out_total);
                        }
                        output_downloaded = true;
                    }

                    detail::report_tile_progress_range(
                        regions, current_batch.begin, current_batch.end, progress, progress_callback);
                    return {};
                });
            if (!batch_res.has_value()) {
                return std::unexpected(batch_res.error());
            }
        }

        if (!output_downloaded) {
            ncnn::VkCompute cmd(vkdev_);
            ncnn::VkMat out_u8_staging;
            ncnn::VkMat out_gpu_u8;
            ncnn::Mat u8_scratch;
            if (use_direct_staging) {
                out_u8_staging.create((static_cast<int>(out_total) + 3) / 4, 4u, 1, staging_vkallocator);
                if (auto oom = detail::check_vkmat_allocated(out_u8_staging, "u8 tile download staging")) {
                    return std::unexpected(*oom);
                }
                if (out_u8_staging.mapped_ptr() == nullptr) {
                    return std::unexpected(
                        EngineError{kErrOutOfMemory, "out of GPU memory mapping u8 tile download staging"});
                }
                record_normalize_quantize(cmd, out_u8_staging);
            } else {
                out_gpu_u8.create((static_cast<int>(out_total) + 3) / 4, 4u, blob_vkallocator);
                if (auto oom = detail::check_vkmat_allocated(out_gpu_u8, "u8 tile download staging")) {
                    return std::unexpected(*oom);
                }
                record_normalize_quantize(cmd, out_gpu_u8);
                u8_scratch = detail::record_u8_download(cmd, out_gpu_u8, opt);
            }
            int submit_ret = detail::submit_and_wait_locked(cmd, device_submit_mutex);
            if (submit_ret != 0) {
                return std::unexpected(EngineError{214, std::format("Vulkan normalize+quantize/download failed (error {})", submit_ret),
                                                   /*transient_gpu=*/true});
            }
            if (use_direct_staging) {
                out_u8_staging.allocator->invalidate(out_u8_staging.data);
                std::memcpy(output_data, out_u8_staging.mapped_ptr(), out_total);
                out_u8_staging.data->access_flags = VK_ACCESS_HOST_READ_BIT;
                out_u8_staging.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
            } else {
                if (u8_scratch.data == nullptr) {
                    return std::unexpected(EngineError{kErrOutOfMemory, "out of host memory for u8 download scratch"});
                }
                std::memcpy(output_data, static_cast<const uint8_t*>(u8_scratch.data), out_total);
            }
        }

        // ---- TEMP PERF INSTRUMENTATION print (crop-u8 hot path) ----
        if (cs_perf2) {
            double p2_total_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - p2_t0).count();
            LOG_INFO("Engine",
                "[PERF] u8 crop pipeline: tiles={} submits={} total={:.1f}ms record={:.1f}ms submit={:.1f}ms "
                "(submit={:.0f}% of total, {:.3f}ms/submit, record={:.0f}%)",
                p2_tiles, p2_submits, p2_total_ms, p2_record_ms, p2_submit_ms,
                p2_total_ms > 0 ? 100.0 * p2_submit_ms / p2_total_ms : 0.0,
                p2_submits > 0 ? p2_submit_ms / static_cast<double>(p2_submits) : 0.0,
                p2_total_ms > 0 ? 100.0 * p2_record_ms / p2_total_ms : 0.0);
        }
        // ---- END TEMP ----

        staging_error_guard.committed = true;
        if (vk_ctx.alloc_guard.will_retain_staging()) {
            staging_cache_dirty_ = true;
        }
        return {};
#else
        (void)input_data;
        (void)output_data;
        (void)input_width;
        (void)input_height;
        (void)channels;
        (void)regions;
        (void)config;
        (void)progress_callback;
        (void)cancel_flag;
        return std::unexpected(EngineError{200, "Vulkan not available"});
#endif
}

} // namespace upix
