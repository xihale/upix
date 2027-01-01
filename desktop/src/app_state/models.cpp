#include "app_state/internal.hpp"
#include "i18n.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace upix::gui {

namespace fs = std::filesystem;

namespace detail {

std::vector<ModelFamily> buildGroups(const std::vector<ModelItem>& list, bool remote,
                                     std::unordered_set<std::string>& seen) {
    std::vector<std::string> names;
    std::unordered_map<std::string, ModelItem> byName;
    for (const auto& m : list) {
        if (seen.count(m.name)) continue;
        seen.insert(m.name);
        names.push_back(m.name);
        byName[m.name] = m;
    }
    std::vector<ModelFamily> out;
    std::vector<ModelItem> orphans;
    // Rule 4 (model_families.hpp): recommended-first / fewest-members ordering.
    for (const auto& g : upix::groups(names, [&](const std::string& n) {
             const auto found = byName.find(n);
             return found != byName.end() && found->second.recommended;
         })) {
        std::vector<ModelItem> items;
        for (const auto& it : g.items) {
            auto found = byName.find(it.name);
            if (found == byName.end()) continue;
            ModelItem mi = found->second;
            mi.short_name = it.short_name;
            mi.remote = remote;
            items.push_back(std::move(mi));
        }
        if (items.empty()) continue;
        if (g.label.empty()) {
            orphans.insert(orphans.end(), items.begin(), items.end());
        } else {
            out.push_back(ModelFamily{g.label, std::move(items)});
        }
    }
    if (!orphans.empty()) {
        out.push_back(ModelFamily{upix::i18n::tr(upix::i18n::Key::ModelsStandalone), std::move(orphans)});
    }
    return out;
}

bool applyDownloadProgress(Snapshot& snap, const std::string& name, int pct, bool cancelled) {
    if (cancelled || snap.download_cancelling || snap.downloading != name) return false;
    snap.download_pct = std::clamp(pct, 0, 100);
    snap.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadPctFmt, name, snap.download_pct);
    return true;
}

} // namespace detail

void AppState::rebuildModelGroups() {
    std::unordered_set<std::string> seen;
    detail::cowAssign(snap_.installed_groups, detail::buildGroups(snap_.installed.vec(), false, seen));
    detail::cowAssign(snap_.remote_groups, detail::buildGroups(snap_.remote.vec(), true, seen));
    if (snap_.model.empty() && !snap_.installed.empty()) {
        snap_.model = snap_.installed.front().name;
    }
    snap_.models_seq++;
}

void AppState::clearModelsStatus() {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.models_status.clear();
    publishLocked();
}

void AppState::setModelSource(const std::string& src) {
    auto parsed = upix::parse_model_source(src);
    if (!parsed) return;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        const std::string normalized(upix::model_source_id(*parsed));
        if (snap_.model_source == normalized) return;
        snap_.model_source = normalized;
        auto_dl_default_attempted_ = false;
        remote_models_cache_.clear();
        remote_models_cache_source_.reset();
        remote_models_loaded_ = false;
        remote_models_loading_ = false;
        remote_models_ready_or_loading_.store(false, std::memory_order_release);
        ++remote_fetch_gen_;
        scheduleSavePrefs();
        publishLocked();
    }
    refreshRemoteModels();
}

void AppState::refreshLocalModels() {
    refreshLocalModelsImpl(false);
}

void AppState::refreshLocalModelsImpl(bool checkAutoDownload) {
    spawnWorker([this, checkAutoDownload](std::shared_ptr<std::atomic<bool>> alive) {
        const std::string dir = upix::default_models_dir();
        std::vector<ModelItem> inst;
        {
            upix::ModelManager mgr(dir);
            auto models = mgr.scan_models();
            if (models) {
                for (const auto& m : *models) {
                    auto meta = upix::classify_model_scene(m.name);
                    inst.push_back(ModelItem{
                        m.name, m.name, m.scale_factor,
                        detail::formatBytes(m.total_size),
                        std::string(meta.scene), meta.recommended, false
                    });
                }
            }
        }
        if (!alive->load(std::memory_order_acquire)) return;
        post([this, dir, inst = std::move(inst), checkAutoDownload]() mutable {
            snap_.models_dir = dir;
            detail::cowAssign(snap_.installed, std::move(inst));
            rebuildModelGroups();
            if (checkAutoDownload && !fake_mode_ && !auto_dl_default_attempted_ &&
                snap_.model == Snapshot::kDefaultModel && snap_.downloading.empty()) {
                const bool installed = std::any_of(
                    snap_.installed.begin(), snap_.installed.end(),
                    [](const ModelItem& m) { return m.name == Snapshot::kDefaultModel; });
                if (!installed) {
                    ensureRemoteModelsLoaded();
                }
            }
        });
    });
}

void AppState::ensureRemoteModelsLoaded() {
    if (remote_models_ready_or_loading_.load(std::memory_order_acquire)) {
        return;
    }
    upix::ModelSource src = upix::default_model_source();
    std::uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (fake_mode_ || remote_models_loading_ || remote_models_loaded_) {
            return;
        }
        if (auto parsed = upix::parse_model_source(snap_.model_source)) {
            src = *parsed;
        }
        remote_models_loading_ = true;
        remote_models_ready_or_loading_.store(true, std::memory_order_release);
        gen = ++remote_fetch_gen_;
    }
    startRemoteModelsFetch(src, gen);
}

void AppState::refreshRemoteModels() {
    upix::ModelSource src = upix::default_model_source();
    std::uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (fake_mode_) {
            return;
        }
        if (auto parsed = upix::parse_model_source(snap_.model_source)) {
            src = *parsed;
        }
        remote_models_loading_ = true;
        remote_models_ready_or_loading_.store(true, std::memory_order_release);
        gen = ++remote_fetch_gen_;
    }
    startRemoteModelsFetch(src, gen);
}

void AppState::startRemoteModelsFetch(upix::ModelSource src, std::uint64_t gen) {
    auto fetcher = test_hooks_.fetch_remote_catalog;
    spawnWorker([this, src, gen, fetcher = std::move(fetcher)](std::shared_ptr<std::atomic<bool>> alive) {
        auto cat = fetcher ? fetcher(src) : upix::fetch_remote_models_or_catalog("", src);
        std::string err = cat.fallback_error.value_or("");
        const bool liveCatalog = !cat.fallback_error.has_value();
        std::optional<upix::RemoteModel> autoTarget;
        if (liveCatalog) {
            for (const auto& m : cat.models) {
                if (m.name == Snapshot::kDefaultModel && !m.sha256.empty()) {
                    autoTarget = m;
                    break;
                }
            }
        }
        std::vector<ModelItem> rem;
        rem.reserve(cat.models.size());
        for (const auto& m : cat.models) {
            auto meta = upix::classify_model_scene(m.name);
            rem.push_back(ModelItem{
                m.name, m.name, m.scale,
                m.size_bytes > 0 ? detail::formatBytes(m.size_bytes)
                                 : std::string(upix::i18n::tr(upix::i18n::Key::CommonDirectory)),
                std::string(meta.scene), meta.recommended, true
            });
        }
        if (!alive->load(std::memory_order_acquire)) return;
        post([this, src, gen, liveCatalog, cachedModels = std::move(cat.models),
              rem = std::move(rem), err = std::move(err),
              autoTarget = std::move(autoTarget)]() mutable {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (fake_mode_ || gen != remote_fetch_gen_) {
                    return;
                }
                remote_models_loading_ = false;
                remote_models_loaded_ = true;
                if (liveCatalog) {
                    remote_models_cache_ = std::move(cachedModels);
                    remote_models_cache_source_ = src;
                } else {
                    remote_models_cache_.clear();
                    remote_models_cache_source_.reset();
                }
            }
            snap_.remote_error = std::move(err);
            detail::cowAssign(snap_.remote, std::move(rem));
            rebuildModelGroups();
            if (autoTarget && !auto_dl_default_attempted_ &&
                snap_.model == Snapshot::kDefaultModel && snap_.downloading.empty()) {
                const bool installed = std::any_of(
                    snap_.installed.begin(), snap_.installed.end(),
                    [](const ModelItem& m) { return m.name == Snapshot::kDefaultModel; });
                if (!installed) {
                    auto_dl_default_attempted_ = true;
                    startModelDownload(Snapshot::kDefaultModel, std::move(autoTarget));
                }
            }
        });
    });
}

void AppState::refreshModels() {
    refreshLocalModels();
    refreshRemoteModels();
}

void AppState::importModels(const std::vector<std::string>& paths) {
    if (paths.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        snap_.models_status = upix::i18n::tr(upix::i18n::Key::ModelsImporting);
        publishLocked();
    }
    spawnWorker([this, paths](std::shared_ptr<std::atomic<bool>>) {
        auto res = upix::import_model_files(paths, upix::default_models_dir());
        post([this, res]() {
            if (res.ok) {
                snap_.models_status.clear();
                refreshLocalModels();
            } else {
                snap_.models_status = res.error.empty()
                    ? upix::i18n::tr(upix::i18n::Key::ModelsImportFailed)
                    : res.error;
                assignNotice(snap_.models_status, NoticeSeverity::Error);
            }
        });
    });
}

void AppState::downloadModel(const std::string& name) {
    std::optional<upix::RemoteModel> cached;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        upix::ModelSource src = upix::default_model_source();
        if (auto parsed = upix::parse_model_source(snap_.model_source)) {
            src = *parsed;
        }
        if (remote_models_cache_source_ == src) {
            for (const auto& m : remote_models_cache_) {
                if (m.name == name) {
                    if (!m.sha256.empty()) {
                        cached = m;
                    }
                    break;
                }
            }
        }
    }
    startModelDownload(name, std::move(cached));
}

void AppState::cancelModelDownload() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.downloading == Snapshot::kDefaultModel) {
        auto_dl_default_attempted_ = true;
    }
    if (download_cancel_) {
        download_cancel_->store(true, std::memory_order_release);
        if (!snap_.downloading.empty() && !snap_.download_cancelling) {
            snap_.download_cancelling = true;
            snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadCancellingFmt, snap_.downloading);
            publishLocked();
        }
        return;
    }
    if (!snap_.downloading.empty()) {
        const std::string cancelledName = snap_.downloading;
        snap_.downloading.clear();
        snap_.download_pct = -1;
        snap_.download_cancelling = false;
        snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadCancelledFmt, cancelledName);
        publishLocked();
    }
}

void AppState::startModelDownload(const std::string& name, std::optional<upix::RemoteModel> prefetched) {
    upix::ModelSource src = upix::default_model_source();
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    auto shutdownCancel = shutdown_cancel_;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!snap_.downloading.empty()) return;
        if (auto parsed = upix::parse_model_source(snap_.model_source)) {
            src = *parsed;
        }
        download_cancel_ = cancelFlag;
        snap_.downloading = name;
        snap_.download_pct = 0;
        snap_.download_cancelling = false;
        snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadingFmt, name);
        publishLocked();
    }
    auto fetchRemoteModels = test_hooks_.fetch_remote_models;
    auto downloadModelFn = test_hooks_.download_model;
    spawnWorker([this, name, src, cancelFlag, shutdownCancel,
                 prefetched = std::move(prefetched),
                 fetchRemoteModels = std::move(fetchRemoteModels),
                 downloadModelFn = std::move(downloadModelFn)](std::shared_ptr<std::atomic<bool>>) {
        auto isCancelled = [cancelFlag, shutdownCancel]() {
            return cancelFlag->load(std::memory_order_acquire) ||
                   shutdownCancel->load(std::memory_order_acquire);
        };
        if (isCancelled()) {
            post([this, name, cancelFlag]() {
                if (download_cancel_ == cancelFlag) {
                    download_cancel_.reset();
                }
                snap_.downloading.clear();
                snap_.download_pct = -1;
                snap_.download_cancelling = false;
                snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadCancelledFmt, name);
            });
            return;
        }
        std::optional<upix::RemoteModel> resolved = prefetched;
        if (!resolved || resolved->sha256.empty()) {
            resolved.reset();
            std::string err;
            auto remote = fetchRemoteModels ? fetchRemoteModels(src, err)
                                            : upix::fetch_remote_models("", src, err);
            if (remote) {
                for (const auto& m : *remote) {
                    if (m.name == name) { resolved = m; break; }
                }
            }
        }
        if (isCancelled()) {
            post([this, name, cancelFlag]() {
                if (download_cancel_ == cancelFlag) {
                    download_cancel_.reset();
                }
                snap_.downloading.clear();
                snap_.download_pct = -1;
                snap_.download_cancelling = false;
                snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadCancelledFmt, name);
            });
            return;
        }
        if (!resolved) {
            post([this, name, cancelFlag]() {
                if (download_cancel_ == cancelFlag) {
                    download_cancel_.reset();
                }
                snap_.downloading.clear();
                snap_.download_pct = -1;
                snap_.download_cancelling = false;
                snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsNotFoundRemoteFmt, name);
                assignNotice(snap_.models_status, NoticeSeverity::Error);
            });
            return;
        }
        auto progressCoalescer = std::make_shared<detail::DownloadProgressCoalescer>();
        auto onProgress = [this, name, cancelFlag, progressCoalescer](const upix::DownloadProgress& p) {
            if (cancelFlag->load(std::memory_order_acquire)) return;
            if (!progressCoalescer->submit(p.downloaded, p.total)) return;
            post([this, name, cancelFlag, progressCoalescer]() {
                const int pct = progressCoalescer->consume();
                detail::applyDownloadProgress(
                    snap_, name, pct, cancelFlag->load(std::memory_order_acquire));
            });
        };
        auto res = downloadModelFn
            ? downloadModelFn(*resolved, upix::default_models_dir(), onProgress, src, isCancelled)
            : upix::download_model(*resolved, upix::default_models_dir(), onProgress,
                                   src, upix::UrlPolicy::HttpsOnly, isCancelled);
        post([this, name, res, cancelFlag]() {
            if (download_cancel_ == cancelFlag) {
                download_cancel_.reset();
            }
            snap_.downloading.clear();
            snap_.download_pct = -1;
            snap_.download_cancelling = false;
            if (res.ok) {
                snap_.models_status.clear();
                if (snap_.job.phase == JobPhase::Error && snap_.job.missing_model == name) {
                    resetJobState(false);
                    resetFailedInputsLocked();
                }
                refreshLocalModels();
            } else if (res.cancelled || cancelFlag->load(std::memory_order_acquire)) {
                snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadCancelledFmt, name);
            } else {
                snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadFailedFmt, name);
                assignNotice(snap_.models_status, NoticeSeverity::Error);
            }
        });
    });
}

void AppState::removeModel(const std::string& name) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (name == Snapshot::kDefaultModel) {
            auto_dl_default_attempted_ = true;
        }
        snap_.models_status.clear();
        publishLocked();
    }
    spawnWorker([this, name](std::shared_ptr<std::atomic<bool>> alive) {
        std::string dir = upix::default_models_dir();
        std::error_code ec;
        fs::remove(fs::path(dir) / (name + ".param"), ec);
        fs::remove(fs::path(dir) / (name + ".bin"), ec);
        if (!alive->load(std::memory_order_acquire)) return;
        post([this]() {
            refreshLocalModels();
        });
    });
}

} // namespace upix::gui
