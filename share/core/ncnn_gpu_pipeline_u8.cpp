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
#include <ranges>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace upix {

    auto NCNNEngineImpl::process_tiles_gpu_u8(
        const uint8_t* input_data,
        uint8_t* output_data,
        int input_width,
        int input_height,
        int channels,
        const std::vector<TileRegion>& regions,
        const TileConfig& config,
        std::function<void(const ProcessingProgress&)> progress_callback,
        const std::atomic<bool>& cancel_flag
    ) -> expected<void, EngineError> {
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

        ncnn::VkAllocator* blob_vkallocator = vkdev_->acquire_blob_allocator();
        ncnn::VkAllocator* staging_vkallocator = vkdev_->acquire_staging_allocator();
        detail::VkAllocGuard alloc_guard{vkdev_, blob_vkallocator, staging_vkallocator};

        ncnn::Option opt = net_->opt;
        opt.blob_vkallocator = blob_vkallocator;
        opt.workspace_vkallocator = blob_vkallocator;
        opt.staging_vkallocator = staging_vkallocator;

        // OOM preflight (full-output accumulator + weight map + u8 download
        // staging + per-tile working set) — before any big allocation. The
        // u8 staging is created late (last batch) but sized like the output,
        // so it is budgeted up front.
        if (auto oom = detail::check_gpu_memory_budget(
                *this,
                detail::full_output_gpu_bytes(static_cast<size_t>(out_width),
                                              static_cast<size_t>(out_height), channels, true) +
                    detail::tile_working_set_bytes(config, channels, model_prepadding_),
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

        {
            ncnn::VkCompute cmd(vkdev_);
            std::vector<ncnn::vk_constant_type> constants(1);
            ncnn::VkMat dispatcher{};
            constants[0].i = static_cast<int>(out_total);
            dispatcher.w = static_cast<int>(out_total);
            dispatcher.h = 1;
            dispatcher.c = 1;

            std::vector<ncnn::VkMat> output_bindings(1);
            output_bindings[0] = out_gpu_hwc;
            cmd.record_pipeline(clear_output_pipeline_.get(), output_bindings, constants, dispatcher);

            constants[0].i = static_cast<int>(out_total_pixels);
            dispatcher.w = static_cast<int>(out_total_pixels);
            std::vector<ncnn::VkMat> weight_bindings(1);
            weight_bindings[0] = out_gpu_weight;
            cmd.record_pipeline(clear_output_pipeline_.get(), weight_bindings, constants, dispatcher);

            int submit_ret = cmd.submit_and_wait();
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
        const size_t in_total_full =
            static_cast<size_t>(input_width) * static_cast<size_t>(input_height) *
            static_cast<size_t>(channels);
        if (in_total_full > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return std::unexpected(EngineError{205, "Input image too large for Vulkan tile pipeline"});
        }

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

        const int pad = std::max(0, config.overlap);
        const int align = (scale_factor_ == 2 || scale_factor_ == 4) ? 2 : 4;
        auto compute_pad = [&](const TileRegion& region) -> TilePadInfo {
            TilePadInfo info;
            const int rx = static_cast<int>(region.x);
            const int ry = static_cast<int>(region.y);
            const int rw = static_cast<int>(region.width);
            const int rh = static_cast<int>(region.height);

            info.pad_left = (rx == 0) ? pad : 0;
            info.pad_top = (ry == 0) ? pad : 0;
            info.pad_right = (rx + rw >= input_width) ? pad : 0;
            info.pad_bottom = (ry + rh >= input_height) ? pad : 0;

            int tile_in_w = rw + info.pad_left + info.pad_right;
            int tile_in_h = rh + info.pad_top + info.pad_bottom;

            if (align > 1) {
                int aligned_w = (tile_in_w + align - 1) / align * align;
                int aligned_h = (tile_in_h + align - 1) / align * align;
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

        bool use_gpu_crop = gpu_crop_u8_pipeline_ready_;
        ncnn::VkMat in_gpu_full;
        if (use_gpu_crop) {
            ncnn::VkCompute cmd(vkdev_);
            std::vector<ncnn::VkMat> u8_upload_staging;
            if (!detail::stage_u8_input(cmd, staging_vkallocator,
                                input_data, in_total_full,
                                opt, in_gpu_full, u8_upload_staging)) {
                return std::unexpected(EngineError{212, "Vulkan u8 input upload failed (staging)"});
            }
            int submit_ret = cmd.submit_and_wait();
            if (submit_ret != 0) {
                return std::unexpected(EngineError{212, std::format("Vulkan u8 input upload failed (error {})", submit_ret),
                                                   /*transient_gpu=*/true});
            }
        }

        int input_idx = -1;
        int output_idx = -1;
        if (!net_->input_indexes().empty()) {
            input_idx = net_->input_indexes()[0];
        }
        if (!net_->output_indexes().empty()) {
            output_idx = net_->output_indexes()[0];
        }

        const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;
        auto record_tile_outputs = [&](ncnn::VkCompute& cmd,
                                       const TileRegion& region,
                                       const TilePadInfo& pad_info,
                                       ncnn::VkMat& in_gpu_chw,
                                       std::vector<ncnn::VkMat>& batch_keepalive,
                                       int tile_in_w,
                                       int tile_in_h) -> expected<void, EngineError> {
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

            std::vector<ncnn::VkMat> blend_bindings(3);
            blend_bindings[0] = out_gpu;
            blend_bindings[1] = out_gpu_hwc;
            blend_bindings[2] = out_gpu_weight;

            std::vector<ncnn::vk_constant_type> blend_constants(16);
            blend_constants[0].i = tile_out_inner_w;
            blend_constants[1].i = tile_out_inner_h;
            blend_constants[2].i = channels;
            blend_constants[3].i = out_width;
            blend_constants[4].i = out_height;
            blend_constants[5].i = static_cast<int>(region.x) * scale_factor_;
            blend_constants[6].i = static_cast<int>(region.y) * scale_factor_;
            blend_constants[7].i = config.overlap * scale_factor_;
            blend_constants[8].i = tile_out_full_w;
            blend_constants[9].i = tile_out_full_h;
            blend_constants[10].i = src_offset_x;
            blend_constants[11].i = src_offset_y;
            blend_constants[12].i = static_cast<int>(out_gpu.cstep);
            blend_constants[13].i = 0;  // dst_row0 (full image)
            blend_constants[14].i = 0;  // y_start
            blend_constants[15].i = tile_out_inner_h;  // clipped_h

            ncnn::VkMat blend_dispatcher;
            blend_dispatcher.w = tile_out_inner_w;
            blend_dispatcher.h = tile_out_inner_h;
            blend_dispatcher.c = 1;
            cmd.record_pipeline(blend_tile_pipeline_.get(), blend_bindings, blend_constants, blend_dispatcher);
            batch_keepalive.emplace_back(in_gpu_chw);
            batch_keepalive.emplace_back(std::move(out_gpu));

            return {};
        };

        // Records quantize + download into a caller-held scratch; the host
        // copy happens after the caller's submit_and_wait.
        auto record_normalize_quantize_download = [&](ncnn::VkCompute& cmd,
                                                      ncnn::VkMat& out_gpu_u8,
                                                      ncnn::Mat& scratch) {
            std::vector<ncnn::VkMat> normalize_quantize_bindings(3);
            normalize_quantize_bindings[0] = out_gpu_hwc;
            normalize_quantize_bindings[1] = out_gpu_weight;
            normalize_quantize_bindings[2] = out_gpu_u8;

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

            scratch = detail::record_u8_download(cmd, out_gpu_u8, opt);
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
            
            const int tile_step = std::max(1, config.tile_size - config.overlap);
            std::array<std::vector<size_t>, 4> pass_indices;
            if (config.overlap > 0) {
                // views::enumerate is unavailable on NDK29 libc++; index+range
                // pattern keeps the same pairing portably.
                for (auto i : std::views::iota(size_t{0}, regions.size())) {
                    const auto& reg = regions[i];
                    int gx = static_cast<int>(reg.x) / tile_step;
                    int gy = static_cast<int>(reg.y) / tile_step;
                    const size_t pass_id = static_cast<size_t>(((gy & 1) << 1) | (gx & 1));
                    pass_indices[pass_id].push_back(i);
                }
            } else {
                pass_indices[0].reserve(regions.size());
                for (auto i : std::views::iota(size_t{0}, regions.size())) {
                    pass_indices[0].push_back(i);
                }
            }

            const size_t heap_budget_mb = static_cast<size_t>(vkdev_->get_heap_budget());
            const size_t max_tiles_per_submit = (heap_budget_mb > 2000) ? 64 : 16;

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
                std::deque<SubmitJob> jobs;
                std::jthread thread;
            };
            auto submit_state = std::make_unique<SubmitThreadState>();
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
                    job.result.set_value(job.cmd->submit_and_wait());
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
                }
                leaked->mats.push_back(std::move(out_gpu_hwc));
                leaked->mats.push_back(std::move(out_gpu_weight));
                leaked->mats.push_back(std::move(in_gpu_full));
                submit_state->thread.request_stop();
                submit_state->thread.detach();
                alloc_guard.dev = nullptr;  // disarm VkAllocGuard: leak the allocators
                (void)submit_state.release();  // the detached thread's mutex/cv/deque/promise
            };

            auto flush_slot = [&](size_t s) -> expected<void, EngineError> {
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
                    if (slot.pending_scratch.data == nullptr) {
                        return std::unexpected(EngineError{kErrOutOfMemory,
                            "out of host memory for u8 download scratch"});
                    }
                    output_downloaded = true;
                    std::memcpy(output_data, static_cast<const uint8_t*>(slot.pending_scratch.data),
                                out_total);
                }

                for (size_t i = slot.chunk_begin; i < slot.chunk_end; ++i) {
                    size_t r_idx = (*slot.indices)[i];
                    const auto& region = regions[r_idx];
                    progress.completed_tiles++;
                    progress.current_tile_x = region.x;
                    progress.current_tile_y = region.y;
                    if (progress_callback) {
                        progress_callback(progress);
                    }
                }
                total_completed_tiles += slot.chunk_end - slot.chunk_begin;

                // Fence signalled — the chunk's buffers may be recycled now.
                slot.keepalive.clear();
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
                    slot.keepalive.reserve(chunk_size * 2);

                    for (size_t i = pass_cursor; i < chunk_end; ++i) {
                        size_t r_idx = p_indices[i];
                        const auto& region = regions[r_idx];
                        const TilePadInfo pad_info = compute_pad(region);
                        const int tile_in_w = pad_info.in_w;
                        const int tile_in_h = pad_info.in_h;
                        const size_t tile_in_total =
                            static_cast<size_t>(tile_in_w) * static_cast<size_t>(tile_in_h) *
                            static_cast<size_t>(channels);
                        if (tile_in_total == 0) {
                            return std::unexpected(EngineError{206, "Invalid tile dimensions"});
                        }

                        // Net input: blend-space tile grown by model_prepadding_.
                        ncnn::VkMat in_gpu_chw;
                        in_gpu_chw.create(pad_info.net_in_w, pad_info.net_in_h, channels, in_elemsize, 1, blob_vkallocator);
                        if (auto oom = detail::check_vkmat_allocated(in_gpu_chw, "tile net input")) {
                            return std::unexpected(*oom);
                        }

                        std::vector<ncnn::VkMat> pre_bindings(2);
                        pre_bindings[0] = in_gpu_full;
                        pre_bindings[1] = in_gpu_chw;

                        std::vector<ncnn::vk_constant_type> pre_constants(9);
                        pre_constants[0].i = input_width;
                        pre_constants[1].i = input_height;
                        pre_constants[2].i = channels;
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

                        auto record_result = record_tile_outputs(cmd, region, pad_info, in_gpu_chw, slot.keepalive,
                                                                 tile_in_w, tile_in_h);
                        if (!record_result.has_value()) {
                            return std::unexpected(record_result.error());
                        }
                    }

                    const bool is_last_batch = (tiles_recorded + chunk_size == regions.size());
                    if (is_last_batch) {
                        ncnn::VkMat out_gpu_u8;
                        out_gpu_u8.create((static_cast<int>(out_total) + 3) / 4, 4u, blob_vkallocator);
                        if (auto oom = detail::check_vkmat_allocated(out_gpu_u8, "u8 tile download staging")) {
                            return std::unexpected(*oom);
                        }
                        record_normalize_quantize_download(cmd, out_gpu_u8, slot.pending_scratch);
                        // The download staging buffer is referenced by the
                        // in-flight command buffer — keep it alive with the
                        // rest of the chunk's mats until the fence signals.
                        slot.keepalive.emplace_back(std::move(out_gpu_u8));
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
            const size_t tiles_per_cmd = static_cast<size_t>(std::max(1, config.batch_size));
            struct BatchWork {
                size_t begin = 0;
                size_t end = 0;
                std::vector<std::vector<uint8_t>> input_buffers;
            };

            auto build_batch = [&](size_t start_idx) -> std::optional<BatchWork> {
                if (start_idx >= regions.size() || cancel_flag) {
                    return std::nullopt;
                }

                BatchWork batch;
                batch.begin = start_idx;
                batch.end = std::min(regions.size(), start_idx + tiles_per_cmd);
                batch.input_buffers.reserve(batch.end - batch.begin);

                for (size_t i = batch.begin; i < batch.end; ++i) {
                    const auto& region = regions[i];
                    const TilePadInfo pad_info = compute_pad(region);
                    const int tile_in_w = pad_info.in_w;
                    const int tile_in_h = pad_info.in_h;
                    const size_t tile_in_total =
                        static_cast<size_t>(tile_in_w) * static_cast<size_t>(tile_in_h) *
                        static_cast<size_t>(channels);
                    if (tile_in_total == 0) {
                        return std::nullopt;
                    }

                    // Net input: blend-space tile grown by model_prepadding_,
                    // replicate (clamp) at the image border like the GPU
                    // crop shader; mirror everywhere else, as before.
                    const bool replicate = model_prepadding_ > 0;
                    std::vector<uint8_t> tile_input(
                        static_cast<size_t>(pad_info.net_in_w) *
                        static_cast<size_t>(pad_info.net_in_h) * static_cast<size_t>(channels));
                    for (int y = 0; y < pad_info.net_in_h; ++y) {
                        int src_y = pad_info.net_tile_y + y;
                        src_y = replicate ? std::clamp(src_y, 0, input_height - 1)
                                          : (input_height - 1) - std::abs(std::abs(src_y) - (input_height - 1));
                        for (int x = 0; x < pad_info.net_in_w; ++x) {
                            int src_x = pad_info.net_tile_x + x;
                            src_x = replicate ? std::clamp(src_x, 0, input_width - 1)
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
                                static_cast<size_t>(channels) * sizeof(uint8_t)
                            );
                        }
                    }
                    batch.input_buffers.emplace_back(std::move(tile_input));
                }

                return batch;
            };

            struct BatchPrefetch {
                std::optional<BatchWork> result;
                std::exception_ptr exc;
                std::jthread thread;
            };

            auto current_batch = build_batch(0);
            while (current_batch.has_value()) {
                BatchPrefetch next_batch;
                if (current_batch->end < regions.size()) {
                    size_t next_start = current_batch->end;
                    next_batch.thread = std::jthread([&, next_start]() {
                        try {
                            next_batch.result = build_batch(next_start);
                        } catch (...) {
                            next_batch.exc = std::current_exception();
                        }
                    });
                }

                ncnn::VkCompute cmd(vkdev_);
                std::vector<ncnn::VkMat> batch_keepalive;
                batch_keepalive.reserve(current_batch->input_buffers.size() * 3);
                for (size_t idx = 0; idx < current_batch->input_buffers.size(); ++idx) {
                    const size_t region_idx = current_batch->begin + idx;
                    const auto& region = regions[region_idx];
                    const TilePadInfo pad_info = compute_pad(region);
                    const int tile_in_w = pad_info.in_w;
                    const int tile_in_h = pad_info.in_h;
                    const size_t tile_in_total =
                        static_cast<size_t>(tile_in_w) * static_cast<size_t>(tile_in_h) *
                        static_cast<size_t>(channels);
                    if (tile_in_total == 0) {
                        return std::unexpected(EngineError{206, "Invalid tile dimensions"});
                    }

                    // Net input: blend-space tile grown by model_prepadding_.
                    const size_t net_in_total =
                        static_cast<size_t>(pad_info.net_in_w) *
                        static_cast<size_t>(pad_info.net_in_h) * static_cast<size_t>(channels);
                    ncnn::VkMat in_gpu_hwc;
                    if (!detail::stage_u8_input(cmd, staging_vkallocator,
                                        current_batch->input_buffers[idx].data(), net_in_total,
                                        opt, in_gpu_hwc, batch_keepalive)) {
                        return std::unexpected(EngineError{212, "Vulkan u8 input upload failed (staging)"});
                    }

                    ncnn::VkMat in_gpu_chw;
                    in_gpu_chw.create(pad_info.net_in_w, pad_info.net_in_h, channels, in_elemsize, 1, blob_vkallocator);
                    if (auto oom = detail::check_vkmat_allocated(in_gpu_chw, "tile net input")) {
                        return std::unexpected(*oom);
                    }

                    std::vector<ncnn::VkMat> pre_bindings(2);
                    pre_bindings[0] = in_gpu_hwc;
                    pre_bindings[1] = in_gpu_chw;

                    std::vector<ncnn::vk_constant_type> pre_constants(4);
                    pre_constants[0].i = pad_info.net_in_w;
                    pre_constants[1].i = pad_info.net_in_h;
                    pre_constants[2].i = channels;
                    pre_constants[3].i = static_cast<int>(in_gpu_chw.cstep);

                    ncnn::VkMat pre_dispatcher;
                    pre_dispatcher.w = (channels * static_cast<int>(in_gpu_chw.cstep) + 1) / 2;
                    pre_dispatcher.h = 1;
                    pre_dispatcher.c = 1;
                    cmd.record_pipeline(preproc_hwc_u8_to_chw_.get(), pre_bindings, pre_constants, pre_dispatcher);
                    auto record_result = record_tile_outputs(cmd, region, pad_info, in_gpu_chw, batch_keepalive,
                                                             tile_in_w, tile_in_h);
                    if (!record_result.has_value()) {
                        return std::unexpected(record_result.error());                    }
                    batch_keepalive.emplace_back(in_gpu_hwc);
                }

                ncnn::VkMat out_gpu_u8;
                ncnn::Mat u8_scratch;
                const bool is_last_batch = (current_batch->end == regions.size());
                if (is_last_batch) {
                    out_gpu_u8.create((static_cast<int>(out_total) + 3) / 4, 4u, blob_vkallocator);
                    if (auto oom = detail::check_vkmat_allocated(out_gpu_u8, "u8 tile download staging")) {
                        return std::unexpected(*oom);
                    }
                    record_normalize_quantize_download(cmd, out_gpu_u8, u8_scratch);
                }

                int submit_ret = cmd.submit_and_wait();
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
                    if (u8_scratch.data == nullptr) {
                        return std::unexpected(EngineError{kErrOutOfMemory,
                            "out of host memory for u8 download scratch"});
                    }
                    output_downloaded = true;
                    std::memcpy(output_data, static_cast<const uint8_t*>(u8_scratch.data),
                                out_total);
                }

                for (size_t i = current_batch->begin; i < current_batch->end; ++i) {
                    const auto& region = regions[i];
                    progress.completed_tiles++;
                    progress.current_tile_x = region.x;
                    progress.current_tile_y = region.y;
                    if (progress_callback) {
                        progress_callback(progress);
                    }
                }

                if (next_batch.thread.joinable()) {
                    next_batch.thread.join();
                    if (next_batch.exc) {
                        std::rethrow_exception(next_batch.exc);
                    }
                    current_batch = std::move(next_batch.result);
                } else {
                    current_batch = std::nullopt;
                }
            }
        }

        if (!output_downloaded) {
            ncnn::VkCompute cmd(vkdev_);
            ncnn::VkMat out_gpu_u8;
            out_gpu_u8.create((static_cast<int>(out_total) + 3) / 4, 4u, blob_vkallocator);
            if (auto oom = detail::check_vkmat_allocated(out_gpu_u8, "u8 tile download staging")) {
                return std::unexpected(*oom);
            }
            ncnn::Mat u8_scratch;
            record_normalize_quantize_download(cmd, out_gpu_u8, u8_scratch);
            int submit_ret = cmd.submit_and_wait();
            if (submit_ret != 0) {
                return std::unexpected(EngineError{214, std::format("Vulkan normalize+quantize/download failed (error {})", submit_ret),
                                                   /*transient_gpu=*/true});
            }
            if (u8_scratch.data == nullptr) {
                return std::unexpected(EngineError{kErrOutOfMemory,
                    "out of host memory for u8 download scratch"});
            }
            std::memcpy(output_data, static_cast<const uint8_t*>(u8_scratch.data),
                        out_total);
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
