#include "app_state/internal.hpp"
#include "core/gpu_deep_idle.hpp"
#include "i18n.hpp"
#include "utils/sr_marker.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace upix::gui {

namespace fs = std::filesystem;

namespace detail {

std::string formatBytes(std::uint64_t bytes) {
    char buf[64];
    double mb = static_cast<double>(bytes) / 1048576.0;
    if (mb >= 10.0) std::snprintf(buf, sizeof(buf), "%.1f MB", mb);
    else std::snprintf(buf, sizeof(buf), "%.2f MB", mb);
    return buf;
}

std::string uniqueOutputPath(const std::string& candidate, std::unordered_set<std::string>& reserved) {
    if (!reserved.count(candidate)) {
        reserved.insert(candidate);
        return candidate;
    }
    fs::path p(candidate);
    const fs::path dir = p.parent_path();
    const std::string stem = p.stem().string();
    const std::string ext = p.extension().string();
    for (int n = 2; n < 10000; ++n) {
        std::string alt = (dir / (stem + "_" + std::to_string(n) + ext)).string();
        if (!reserved.count(alt)) {
            reserved.insert(alt);
            return alt;
        }
    }
    reserved.insert(candidate);
    return candidate;
}

} // namespace detail

void AppState::startJob(bool forceOverride,
                        std::optional<upix::OverwritePolicy> overwritePolicyOverride) {
    launchJob(JobRunMode::All, 0, forceOverride, overwritePolicyOverride);
}

void AppState::retryFailedItems(bool forceOverride) {
    launchJob(JobRunMode::FailedOnly, 0, forceOverride);
}

void AppState::retryItem(std::uint64_t id, bool forceOverride) {
    launchJob(JobRunMode::SingleItem, id, forceOverride);
}

void AppState::launchJob(JobRunMode mode, std::uint64_t targetItemId, bool forceOverride,
                         std::optional<upix::OverwritePolicy> overwritePolicyOverride) {
    Snapshot runSnap;
    std::vector<size_t> targetIndices;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
        if (snap_.inputs.empty() || snap_.model.empty()) return;

        if (mode == JobRunMode::All) {
            targetIndices.reserve(snap_.inputs.size());
            for (size_t i = 0; i < snap_.inputs.size(); ++i) {
                targetIndices.push_back(i);
            }
        } else if (mode == JobRunMode::FailedOnly) {
            for (size_t i = 0; i < snap_.inputs.size(); ++i) {
                if (snap_.inputs[i].status_kind == 3) {
                    targetIndices.push_back(i);
                }
            }
        } else {
            for (size_t i = 0; i < snap_.inputs.size(); ++i) {
                if (snap_.inputs[i].id == targetItemId && snap_.inputs[i].status_kind == 3) {
                    targetIndices.push_back(i);
                    break;
                }
            }
        }
        if (targetIndices.empty()) return;

        // Check whether chosen model actually exists before spawning inference.
        const std::string modelsDir = upix::default_models_dir();
        const bool paramExists = fs::exists(fs::path(modelsDir) / (snap_.model + ".param"));
        const bool binExists = fs::exists(fs::path(modelsDir) / (snap_.model + ".bin"));
        if (!paramExists || !binExists) {
            std::vector<std::string> prevOutputs;
            if (mode != JobRunMode::All) {
                prevOutputs = std::move(snap_.job.outputs);
            }
            snap_.job = JobState{};
            if (mode != JobRunMode::All) {
                snap_.job.outputs = std::move(prevOutputs);
            }
            snap_.job.phase = JobPhase::Error;
            snap_.job.missing_model = snap_.model;
            snap_.job.message = upix::i18n::fmt(upix::i18n::Key::JobErrMissingModelFmt, snap_.model);
            snap_.job.diag_detail = upix::i18n::tr(upix::i18n::Key::JobErrMissingModelDetail);
            for (size_t idx : targetIndices) {
                auto& inp = snap_.inputs[idx];
                inp.status_kind = 3;
                inp.status_text = upix::i18n::tr(upix::i18n::Key::StatusMissingModel);
                inp.error_message = snap_.job.message;
                inp.error_detail = snap_.job.diag_detail;
            }
            publishLocked();
            return;
        }

        std::vector<std::string> prevOutputs;
        if (mode != JobRunMode::All) {
            prevOutputs = std::move(snap_.job.outputs);
        }
        snap_.job = JobState{};
        if (mode != JobRunMode::All) {
            snap_.job.outputs = std::move(prevOutputs);
        }
        snap_.job.phase = JobPhase::Running;
        snap_.job.total = static_cast<int>(targetIndices.size());
        snap_.job.index = 1;
        snap_.job.current_file = snap_.inputs[targetIndices.front()].name;
        if (snap_.gpu) {
            upix::ProcessingConfig probeCfg;
            probeCfg.use_gpu = true;
            probeCfg.gpu_id = snap_.gpu_id;
            probeCfg.auto_multi_gpu = snap_.auto_multi_gpu;
            probeCfg.gpu_ids = snap_.gpu_ids;
            if (!snap_.gpu_devices.empty()) {
                if (auto targets = upix::resolve_batch_gpu_targets(probeCfg, snap_.gpu_devices);
                    targets.has_value() && !targets->empty()) {
                    snap_.job.active_gpu_workers = static_cast<int>(targets->size());
                } else {
                    snap_.job.active_gpu_workers = 1;
                }
            } else if (!snap_.gpu_ids.empty()) {
                snap_.job.active_gpu_workers = static_cast<int>(snap_.gpu_ids.size());
            } else {
                snap_.job.active_gpu_workers = 1;
            }
        } else {
            snap_.job.active_gpu_workers = 0;
        }
        for (size_t idx : targetIndices) {
            auto& inp = snap_.inputs[idx];
            inp.status_kind = 0;
            inp.status_text = upix::i18n::tr(upix::i18n::Key::StatusPending);
            inp.output_path.clear();
            inp.skipped = false;
            inp.skip_reason = upix::SkipReason::AlreadySuperResolved;
            inp.sr_model.clear();
            inp.sr_scale = 0;
            inp.error_message.clear();
            inp.error_detail.clear();
        }
        snap_.inputs[targetIndices.front()].status_kind = 1;
        snap_.inputs[targetIndices.front()].status_text = upix::i18n::tr(upix::i18n::Key::StatusInferring);
        runSnap = snap_;
        publishLocked();
    }

    job_cancel_.store(false);
    if (job_thread_.joinable()) job_thread_.join();

    auto aliveFlag = alive_;
    job_thread_ = std::jthread([this, aliveFlag, runSnap, targetIndices, forceOverride,
                                overwritePolicyOverride](std::stop_token stopToken) {
        if (!aliveFlag->load(std::memory_order_acquire)) return;
        const auto t0 = std::chrono::steady_clock::now();
        // Keep the deep-idle release away while this batch runs (engine
        // creation below re-arms the Vulkan stack too).
        if (runSnap.gpu) {
            upix::note_gpu_activity();
        }

        upix::BatchRequest req;
        req.models_dir = upix::default_models_dir();
        req.model_name = runSnap.model;
        req.use_gpu = runSnap.gpu;
        req.force = forceOverride || runSnap.force;
        req.overwrite_original = runSnap.overwrite_original;
        req.backup_original = runSnap.backup_original;
        req.overwrite_policy = runSnap.overwrite_original
            ? upix::OverwritePolicy::Overwrite
            : overwritePolicyOverride.value_or(runSnap.overwrite_policy);
        req.recommend_tile_size = (runSnap.tile_size <= 0);
        req.config.use_gpu = runSnap.gpu;
        req.config.gpu_id = runSnap.gpu ? runSnap.gpu_id : -1;
        req.config.auto_multi_gpu = runSnap.gpu && runSnap.auto_multi_gpu;
        if (runSnap.gpu && !runSnap.auto_multi_gpu) {
            req.config.gpu_ids = runSnap.gpu_ids;
        }
        req.config.auto_tile_size = (runSnap.tile_size <= 0);
        req.config.tile_size = (runSnap.tile_size > 0) ? runSnap.tile_size : 256;
        req.config.tile_overlap = upix::kDefaultTileOverlap;
        req.config.tta_mode = runSnap.tta_mode;
        req.config.double_upscale = runSnap.double_upscale;
        req.config.output_quality = runSnap.quality;
        req.config.bit_depth = runSnap.bit_depth;
        req.config.overwrite_policy = req.overwrite_policy;
        if (!runSnap.overwrite_original) {
            req.config.filename_template = runSnap.filename_template;
        }
        if (!runSnap.overwrite_original && !runSnap.format.empty()) {
            req.config.output_format = upix::normalize_output_format(runSnap.format);
        }
        req.config.encoder.jpeg_subsampling = runSnap.jpeg_subsampling;
        req.config.encoder.avif_subsampling = runSnap.avif_subsampling;
        req.config.encoder.avif_speed = runSnap.avif_speed;
        req.config.encoder.webp_lossless = runSnap.webp_lossless;
        req.config.encoder.webp_method = runSnap.webp_method;
        req.config.encoder.png_level = runSnap.png_level;
        req.config.encoder.bit_depth = runSnap.bit_depth;
        if (runSnap.output_size_mode == "scale" && runSnap.output_scale > 0.0) {
            req.config.output_scale = runSnap.output_scale;
        } else if (runSnap.output_size_mode == "custom") {
            req.config.output_width = std::clamp(runSnap.output_width, 0, upix::kOutputDimMax);
            req.config.output_height = std::clamp(runSnap.output_height, 0, upix::kOutputDimMax);
        }

        std::unordered_map<std::string, size_t> pathToInputIdx;
        std::unordered_map<std::string, size_t> outPathToInputIdx;
        std::unordered_map<std::string, size_t> outStemToInputIdx;

        auto registerTask = [&](std::string inPath, std::string outPath, size_t idx) {
            pathToInputIdx[inPath] = idx;
            outPathToInputIdx[outPath] = idx;
            fs::path op(outPath);
            outStemToInputIdx[(op.parent_path() / op.stem()).string()] = idx;
            req.tasks.emplace_back(std::move(inPath), std::move(outPath));
        };

        int modelScale = 0;
        for (const auto& m : runSnap.installed) {
            if (m.name == req.model_name && m.scale > 0) {
                modelScale = m.scale;
                break;
            }
        }

        bool hadGatherError = false;
        std::string lastGatherErr;
        for (size_t idx : targetIndices) {
            const auto& inp = runSnap.inputs[idx];
            if (inp.is_dir) {
                if (runSnap.overwrite_original) {
                    auto files = detail::gatherSupportedImagesInDir(inp.path, runSnap.recursive);
                    for (auto& f : files) {
                        std::string outCopy = f;
                        registerTask(std::move(f), std::move(outCopy), idx);
                    }
                } else {
                    std::string err;
                    std::string outDir = runSnap.custom_out_dir.empty()
                        ? upix::derive_default_output(inp.path, req.model_name, true)
                        : runSnap.custom_out_dir;
                    auto tasks = upix::gather_directory_tasks(
                        inp.path, outDir, err, runSnap.recursive,
                        req.config.filename_template, req.model_name, req.config.output_scale);
                    if (!tasks) {
                        hadGatherError = true;
                        lastGatherErr = err;
                        post([this, idx, err]() {
                            if (idx < snap_.inputs.size()) {
                                snap_.inputs[idx].status_kind = 3;
                                snap_.inputs[idx].status_text = upix::i18n::tr(upix::i18n::Key::StatusError);
                                snap_.inputs[idx].error_message = upix::i18n::tr(upix::i18n::Key::JobErrReadDir);
                                snap_.inputs[idx].error_detail = err.empty()
                                    ? upix::i18n::tr(upix::i18n::Key::JobErrReadDir)
                                    : err;
                            }
                            if (!err.empty()) snap_.job.diag_detail = err;
                        });
                        continue;
                    }
                    for (auto& pair : *tasks) {
                        registerTask(std::move(pair.first), std::move(pair.second), idx);
                    }
                }
            } else {
                double previewScale = req.config.output_scale;
                int previewW = 0;
                int previewH = 0;
                int inW = inp.width;
                int inH = inp.height;
                if ((inW <= 0 || inH <= 0) && !req.config.filename_template.empty()) {
                    if (auto probed = upix::Image::probe_dimensions(inp.path, /*allow_full_decode=*/false)) {
                        inW = probed->first;
                        inH = probed->second;
                    }
                }
                if (inW > 0 && inH > 0 && modelScale > 0) {
                    if (auto resolved = upix::resolve_output_dimensions(
                            inW, inH, modelScale, req.config)) {
                        previewScale = resolved->effective_scale;
                        previewW = resolved->width;
                        previewH = resolved->height;
                    }
                }
                if (previewScale <= 0.0 && modelScale > 0) {
                    previewScale = static_cast<double>(
                        req.config.double_upscale ? modelScale * modelScale : modelScale);
                }
                std::string outPath = upix::compute_batch_output_path(
                    upix::BatchInput{inp.path, ""}, req.model_name, req.config,
                    runSnap.custom_out_dir, runSnap.overwrite_original,
                    previewScale, previewW, previewH).string();
                registerTask(inp.path, std::move(outPath), idx);
            }
        }

        if (req.tasks.empty()) {
            double totalSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            post([this, targetIndices, hadGatherError, lastGatherErr, totalSec]() {
                for (size_t idx : targetIndices) {
                    if (idx < snap_.inputs.size() &&
                        (snap_.inputs[idx].status_kind == 0 || snap_.inputs[idx].status_kind == 1)) {
                        snap_.inputs[idx].status_kind = 3;
                        snap_.inputs[idx].status_text = upix::i18n::tr(upix::i18n::Key::StatusError);
                        if (snap_.inputs[idx].error_detail.empty()) {
                            snap_.inputs[idx].error_detail = !lastGatherErr.empty()
                                ? lastGatherErr
                                : upix::i18n::tr(hadGatherError ? upix::i18n::Key::JobErrReadDir
                                                                : upix::i18n::Key::JobErrInferFailed);
                        }
                    }
                }
                std::size_t totalSucceeded = 0;
                std::size_t totalFailed = 0;
                for (const auto& inp : snap_.inputs) {
                    if (inp.status_kind == 2) ++totalSucceeded;
                    else if (inp.status_kind == 3) ++totalFailed;
                }
                snap_.job.elapsed_sec = totalSec;
                if (totalSucceeded > 0 && totalFailed > 0) {
                    snap_.job.phase = JobPhase::PartialFailure;
                    snap_.job.percent = 100;
                    snap_.job.message = upix::i18n::fmt(upix::i18n::Key::JobPartialFailureSummaryFmt,
                                                        totalSucceeded, totalFailed);
                } else {
                    snap_.job.phase = JobPhase::Error;
                    snap_.job.message = upix::i18n::tr(hadGatherError ? upix::i18n::Key::JobErrReadDir
                                                                      : upix::i18n::Key::JobErrInferFailed);
                }
                if (!lastGatherErr.empty()) {
                    snap_.job.diag_detail = lastGatherErr;
                }
            });
            return;
        }

        const int totalTasks = static_cast<int>(req.tasks.size());
        post([this, totalTasks]() {
            snap_.job.total = std::max(1, totalTasks);
        });

        std::mutex cbMtx;
        int completedTasks = 0;
        size_t lastActiveIdx = targetIndices.front();
        std::unordered_map<size_t, std::chrono::steady_clock::time_point> startByInput;

        auto progCoalescer = std::make_shared<detail::JobProgressCoalescer>();
        upix::BatchCallbacks cb;
        cb.on_current = [this, &cbMtx, &pathToInputIdx, &completedTasks, &lastActiveIdx, &startByInput,
                         progCoalescer](const std::string& file) {
            size_t idxCopy = 0;
            int curNum = 1;
            {
                std::lock_guard<std::mutex> lk(cbMtx);
                auto it = pathToInputIdx.find(file);
                if (it != pathToInputIdx.end()) lastActiveIdx = it->second;
                idxCopy = lastActiveIdx;
                startByInput.try_emplace(idxCopy, std::chrono::steady_clock::now());
                curNum = completedTasks + 1;
            }
            progCoalescer->reset();
            post([this, file, curNum, idxCopy]() {
                snap_.job.index = curNum;
                snap_.job.current_file = fs::path(file).filename().string();
                snap_.job.percent = 0;
                if (idxCopy < snap_.inputs.size()) {
                    if (!snap_.inputs[idxCopy].is_dir || snap_.inputs[idxCopy].status_kind != 3) {
                        snap_.inputs[idxCopy].status_kind = 1;
                        snap_.inputs[idxCopy].status_text = upix::i18n::tr(upix::i18n::Key::StatusInferring);
                        snap_.inputs[idxCopy].error_message.clear();
                        snap_.inputs[idxCopy].error_detail.clear();
                    }
                }
            });
        };
        cb.on_progress = [this, progCoalescer, useGpu = runSnap.gpu](const upix::ProcessingProgress& prog, int eta) {
            if (prog.total_tiles <= 0) return;
            if (!progCoalescer->submit(static_cast<int>(prog.completed_tiles),
                                       static_cast<int>(prog.total_tiles),
                                       eta)) {
                return;
            }
            if (useGpu) {
                upix::note_gpu_activity();
            }
            post([this, progCoalescer]() {
                const auto values = progCoalescer->consume();
                snap_.job.percent = values.percent;
                snap_.job.tiles_done = values.tiles_done;
                snap_.job.tiles_total = values.tiles_total;
                snap_.job.eta_sec = values.eta_sec;
            });
        };
        cb.on_saved = [this, &cbMtx, &completedTasks, &lastActiveIdx, &pathToInputIdx, &outPathToInputIdx,
                       &outStemToInputIdx, &startByInput,
                       &runSnap](const std::string& finalOut, const upix::SavedTaskInfo& savedInfo) {
            size_t idxCopy = 0;
            double itemSec = 0.0;
            {
                std::lock_guard<std::mutex> lk(cbMtx);
                ++completedTasks;
                if (auto it = pathToInputIdx.find(finalOut); it != pathToInputIdx.end()) {
                    idxCopy = it->second;
                } else if (auto oit = outPathToInputIdx.find(finalOut); oit != outPathToInputIdx.end()) {
                    idxCopy = oit->second;
                } else {
                    fs::path fp(finalOut);
                    std::string stemKey = (fp.parent_path() / fp.stem()).string();
                    if (auto sit = outStemToInputIdx.find(stemKey); sit != outStemToInputIdx.end()) {
                        idxCopy = sit->second;
                    } else {
                        idxCopy = lastActiveIdx;
                    }
                }
                auto now = std::chrono::steady_clock::now();
                if (auto stIt = startByInput.find(idxCopy); stIt != startByInput.end()) {
                    itemSec = std::chrono::duration<double>(now - stIt->second).count();
                }
            }
            std::error_code ec;
            auto fsz = fs::file_size(finalOut, ec);
            std::string szStr = ec ? "" : detail::formatBytes(fsz);
            const auto outDims = upix::Image::probe_dimensions(finalOut);
            std::optional<std::pair<int, int>> inDims;
            if (idxCopy < runSnap.inputs.size() && !runSnap.inputs[idxCopy].is_dir) {
                inDims = upix::Image::probe_dimensions(runSnap.inputs[idxCopy].path);
            }
            post([this, finalOut, szStr, idxCopy, itemSec, outDims, inDims, savedInfo]() {
                if (std::find(snap_.job.outputs.begin(), snap_.job.outputs.end(), finalOut) == snap_.job.outputs.end()) {
                    snap_.job.outputs.push_back(finalOut);
                }
                if (!szStr.empty()) snap_.job.out_size_str = szStr;
                if (outDims) {
                    snap_.job.out_w = outDims->first;
                    snap_.job.out_h = outDims->second;
                }
                if (inDims) {
                    snap_.job.in_w = inDims->first;
                    snap_.job.in_h = inDims->second;
                }
                if (idxCopy < snap_.inputs.size()) {
                    snap_.inputs[idxCopy].output_path = finalOut;
                    snap_.inputs[idxCopy].skipped = false;
                    snap_.inputs[idxCopy].skip_reason = upix::SkipReason::AlreadySuperResolved;
                    snap_.inputs[idxCopy].wrote_static_fallback = savedInfo.wrote_static_fallback;
                    snap_.inputs[idxCopy].output_frame_count = savedInfo.frame_count;
                    snap_.inputs[idxCopy].error_message.clear();
                    snap_.inputs[idxCopy].error_detail.clear();
                    if (inDims) {
                        snap_.inputs[idxCopy].width = inDims->first;
                        snap_.inputs[idxCopy].height = inDims->second;
                    }
                    if (!snap_.inputs[idxCopy].is_dir) {
                        snap_.inputs[idxCopy].status_kind = 2;
                        snap_.inputs[idxCopy].status_text =
                            savedInfo.wrote_static_fallback ? upix::i18n::tr(upix::i18n::Key::StatusStaticFallback)
                                                            : upix::i18n::fmt(upix::i18n::Key::StatusDoneFmt, itemSec);
                    } else if (snap_.inputs[idxCopy].status_kind != 3) {
                        snap_.inputs[idxCopy].status_kind = 2;
                        snap_.inputs[idxCopy].status_text = upix::i18n::tr(upix::i18n::Key::StatusBatchDone);
                    }
                }
                if (savedInfo.wrote_static_fallback) {
                    assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeStaticFallback), NoticeSeverity::Warning);
                }
            });
        };
        cb.on_skipped = [this, &cbMtx, &completedTasks, &pathToInputIdx, &lastActiveIdx, &runSnap](
            const std::string& file, upix::SkipReason reason) {
            size_t idxCopy = 0;
            {
                std::lock_guard<std::mutex> lk(cbMtx);
                ++completedTasks;
                auto it = pathToInputIdx.find(file);
                idxCopy = (it != pathToInputIdx.end()) ? it->second : lastActiveIdx;
            }
            std::string srModel;
            int srScale = 0;
            if (reason == upix::SkipReason::AlreadySuperResolved) {
                srModel = runSnap.model;
                if (auto raw = upix::Image::load_raw(file)) {
                    if (auto marker = upix::sr_marker::probe(raw->data(), raw->size())) {
                        if (!marker->model.empty()) srModel = marker->model;
                        srScale = marker->scale;
                    }
                }
            }
            post([this, idxCopy, reason, srModel = std::move(srModel), srScale]() {
                if (idxCopy < snap_.inputs.size() && !snap_.inputs[idxCopy].is_dir) {
                    snap_.inputs[idxCopy].status_kind = 2;
                    snap_.inputs[idxCopy].skipped = true;
                    snap_.inputs[idxCopy].skip_reason = reason;
                    snap_.inputs[idxCopy].error_message.clear();
                    snap_.inputs[idxCopy].error_detail.clear();
                    snap_.inputs[idxCopy].sr_model = srModel;
                    snap_.inputs[idxCopy].sr_scale = srScale;
                    snap_.inputs[idxCopy].status_text = upix::i18n::tr(upix::i18n::Key::StatusSkipped);
                }
            });
        };
        cb.on_error = [this, &cbMtx, &pathToInputIdx, &lastActiveIdx](const std::string& file, const std::string& reason) {
            size_t idxCopy = 0;
            {
                std::lock_guard<std::mutex> lk(cbMtx);
                auto it = pathToInputIdx.find(file);
                idxCopy = (it != pathToInputIdx.end()) ? it->second : lastActiveIdx;
            }
            post([this, idxCopy, reason]() {
                if (idxCopy < snap_.inputs.size()) {
                    snap_.inputs[idxCopy].status_kind = 3;
                    snap_.inputs[idxCopy].status_text = upix::i18n::tr(upix::i18n::Key::StatusFailed);
                    snap_.inputs[idxCopy].error_message = upix::i18n::tr(upix::i18n::Key::JobErrInferFailed);
                    if (!reason.empty()) {
                        snap_.inputs[idxCopy].error_detail = reason;
                    } else if (snap_.inputs[idxCopy].error_detail.empty()) {
                        snap_.inputs[idxCopy].error_detail = upix::i18n::tr(upix::i18n::Key::JobErrInferDetail);
                    }
                }
                if (!reason.empty()) snap_.job.diag_detail = reason;
            });
        };

        auto stats = upix::run_batch(req, cb, job_cancel_, stopToken);
        // Engines are stack-local to run_batch and die above; hand the heap
        // fragments back and re-arm the deep-idle clock from this job's end.
        upix::trim_process_memory();
        if (runSnap.gpu) {
            upix::note_gpu_activity();
        }
        if (job_cancel_.load(std::memory_order_acquire)) {
            post([this, targetIndices]() {
                snap_.job.phase = JobPhase::Cancelled;
                snap_.job.message = upix::i18n::tr(upix::i18n::Key::StatusCancelled);
                for (size_t idx : targetIndices) {
                    if (idx < snap_.inputs.size() &&
                        (snap_.inputs[idx].status_kind == 1 || snap_.inputs[idx].status_kind == 0)) {
                        snap_.inputs[idx].status_kind = 0;
                        snap_.inputs[idx].status_text = upix::i18n::tr(upix::i18n::Key::StatusCancelled);
                    }
                }
            });
            return;
        }

        const bool batchFailedAll = !stats.has_value() || (stats->succeeded + stats->skipped == 0);
        const bool batchPartialFailure = !batchFailedAll && (stats->succeeded + stats->skipped < stats->total);
        const std::size_t runSucceeded = stats.has_value() ? (stats->succeeded + stats->skipped) : 0;
        const std::size_t runFailed = stats.has_value() ? stats->failed() : targetIndices.size();
        const std::string setupErr = (!stats.has_value() && !stats.error().message.empty())
            ? stats.error().message
            : std::string{};
        size_t failIdx = targetIndices.front();
        {
            std::lock_guard<std::mutex> lk(cbMtx);
            failIdx = lastActiveIdx;
        }
        double totalSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        post([this, targetIndices, failIdx, totalSec, batchFailedAll, batchPartialFailure, runSucceeded, runFailed, setupErr]() {
            if (batchFailedAll) {
                if (snap_.job.diag_detail.empty()) {
                    snap_.job.diag_detail = !setupErr.empty()
                        ? setupErr
                        : upix::i18n::tr(upix::i18n::Key::JobErrInferDetail);
                }
                for (size_t idx : targetIndices) {
                    if (idx < snap_.inputs.size() &&
                        (snap_.inputs[idx].status_kind == 1 || snap_.inputs[idx].status_kind == 0)) {
                        snap_.inputs[idx].status_kind = 3;
                        snap_.inputs[idx].status_text = upix::i18n::tr(upix::i18n::Key::StatusFailed);
                        if (snap_.inputs[idx].error_message.empty()) {
                            snap_.inputs[idx].error_message = upix::i18n::tr(upix::i18n::Key::JobErrInferFailed);
                        }
                        if (snap_.inputs[idx].error_detail.empty()) {
                            snap_.inputs[idx].error_detail = snap_.job.diag_detail;
                        }
                    }
                }
                if (failIdx < snap_.inputs.size() && snap_.inputs[failIdx].status_kind == 0) {
                    snap_.inputs[failIdx].status_kind = 3;
                    snap_.inputs[failIdx].status_text = upix::i18n::tr(upix::i18n::Key::StatusFailed);
                    if (snap_.inputs[failIdx].error_message.empty()) {
                        snap_.inputs[failIdx].error_message = upix::i18n::tr(upix::i18n::Key::JobErrInferFailed);
                    }
                    if (snap_.inputs[failIdx].error_detail.empty()) {
                        snap_.inputs[failIdx].error_detail = snap_.job.diag_detail;
                    }
                }
            } else {
                for (size_t idx : targetIndices) {
                    if (idx >= snap_.inputs.size()) continue;
                    auto& inp = snap_.inputs[idx];
                    if (batchPartialFailure) {
                        if (inp.status_kind == 1 || inp.status_kind == 0) {
                            inp.status_kind = 3;
                            inp.status_text = upix::i18n::tr(upix::i18n::Key::StatusFailed);
                            if (inp.error_message.empty()) {
                                inp.error_message = upix::i18n::tr(upix::i18n::Key::JobErrInferFailed);
                            }
                            if (inp.error_detail.empty()) {
                                inp.error_detail = snap_.job.diag_detail.empty()
                                    ? upix::i18n::tr(upix::i18n::Key::JobErrInferDetail)
                                    : snap_.job.diag_detail;
                            }
                        }
                    } else if (inp.status_kind == 1 || inp.status_kind == 0) {
                        inp.status_kind = 2;
                        inp.error_detail.clear();
                        if (inp.status_text == upix::i18n::tr(upix::i18n::Key::StatusInferring) ||
                            inp.status_text == upix::i18n::tr(upix::i18n::Key::StatusPending)) {
                            inp.status_text = upix::i18n::tr(upix::i18n::Key::StatusDone);
                        }
                    }
                }
            }

            std::size_t totalSucceeded = 0;
            std::size_t totalFailed = 0;
            for (const auto& inp : snap_.inputs) {
                if (inp.status_kind == 2) ++totalSucceeded;
                else if (inp.status_kind == 3) ++totalFailed;
            }
            const bool hasSucceeded = (totalSucceeded > 0) || (runSucceeded > 0);
            const bool hasFailed = (totalFailed > 0) || (batchPartialFailure && runFailed > 0);

            snap_.job.elapsed_sec = totalSec;
            if (!hasFailed) {
                snap_.job.phase = JobPhase::Done;
                snap_.job.percent = 100;
                snap_.job.message = upix::i18n::tr(upix::i18n::Key::StatusDone);
                snap_.job.diag_detail.clear();
            } else if (hasSucceeded) {
                const std::size_t summaryOk = (totalSucceeded > 0) ? totalSucceeded : runSucceeded;
                const std::size_t summaryFail = (totalFailed > 0) ? totalFailed : runFailed;
                snap_.job.phase = JobPhase::PartialFailure;
                snap_.job.percent = 100;
                snap_.job.message = upix::i18n::fmt(upix::i18n::Key::JobPartialFailureSummaryFmt,
                                                    summaryOk, summaryFail);
            } else {
                snap_.job.phase = JobPhase::Error;
                snap_.job.message = upix::i18n::tr(upix::i18n::Key::JobErrInferFailed);
                if (snap_.job.diag_detail.empty()) {
                    snap_.job.diag_detail = upix::i18n::tr(upix::i18n::Key::JobErrInferDetail);
                }
            }
        });
    });
}

void AppState::cancelJob() {
    job_cancel_.store(true, std::memory_order_release);
    job_thread_.request_stop();
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running) {
        snap_.job.phase = JobPhase::Cancelling;
        snap_.job.message = upix::i18n::tr(upix::i18n::Key::WbPhaseCancelling);
        publishLocked();
    }
}

void AppState::dismissError() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    if (snap_.job.phase == JobPhase::Error) {
        snap_.job.phase = JobPhase::Idle;
    }
    snap_.job.message.clear();
    snap_.job.diag_detail.clear();
    snap_.job.missing_model.clear();
    for (auto& inp : snap_.inputs) {
        if (inp.status_kind == 3) {
            inp.status_kind = 0;
            inp.status_text = upix::i18n::tr(upix::i18n::Key::StatusPending);
            inp.error_message.clear();
            inp.error_detail.clear();
        }
    }
    publishLocked();
}

} // namespace upix::gui
