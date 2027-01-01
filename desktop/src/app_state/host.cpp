#include "app_state/internal.hpp"
#include "i18n.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <future>
#include <string>
#include <vector>

namespace upix::gui {

namespace detail {

std::string formatHostLog(const char* tag, const std::string& msg) {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    char ts[16];
    std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d",
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return std::string(ts) + "|" + tag + "|" + msg + "|";
}

void appendHostLog(HostState& host, std::string line) {
    auto& logs = cowMutate(host.logs);
    if (logs.size() >= kMaxHostLogLines) {
        // Drop the oldest quarter in one erase so this stays amortized O(1)
        // instead of shifting the vector on every line past the cap.
        const std::size_t drop = std::max<std::size_t>(1, kMaxHostLogLines / 4);
        logs.erase(logs.begin(), logs.begin() + static_cast<std::ptrdiff_t>(drop));
    }
    logs.push_back(std::move(line));
    host.logs_seq++;
}

std::vector<TrustedDeviceItem> trustedItemsFromInfos(
    const std::vector<upix::TrustedDeviceInfo>& infos, bool online) {
    std::vector<TrustedDeviceItem> out;
    out.reserve(infos.size());
    int idx = 1;
    for (const auto& info : infos) {
        std::string name = info.label.empty()
            ? upix::i18n::fmt(upix::i18n::Key::HostTrustedFallbackName, idx)
            : info.label;
        ++idx;
        out.push_back(TrustedDeviceItem{std::move(name), info.fingerprint, online});
    }
    return out;
}

std::vector<TrustedDeviceItem> loadTrustedDevicesFromDisk() {
    auto ts = upix::TrustStore::load(upix::default_trust_path());
    return trustedItemsFromInfos(ts.trusted_devices(), false);
}

} // namespace detail

void AppState::HostWorker::notify() {
    {
        std::lock_guard<std::mutex> lk(poll_mtx);
        poll_dirty = true;
    }
    poll_cv.notify_all();
}

AppState::HostWorker::~HostWorker() {
    stopping.store(true, std::memory_order_release);
    alive->store(false, std::memory_order_release);
    thread.request_stop();
    notify();
    {
        std::lock_guard<std::mutex> lk(pending_mtx);
        for (const auto& p : pending_queue) {
            coordinator.resolve_approval(p.id, false);
        }
        pending_queue.clear();
    }
    coordinator.stop();
    if (thread.joinable()) thread.join();
}

void AppState::ensureDaemonStatusLoaded() {
    if (daemon_status_probe_started_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (fake_mode_ || daemon_status_probe_started_.load(std::memory_order_relaxed)) {
            return;
        }
        daemon_status_probe_started_.store(true, std::memory_order_release);
    }
    refreshDaemonStatus();
}

void AppState::refreshDaemonStatus() {
    auto prober = test_hooks_.probe_daemon;
    spawnWorker([this, prober = std::move(prober)](std::shared_ptr<std::atomic<bool>> alive) {
        std::string sock = upix::default_serve_socket_path();
        auto st = prober ? prober(sock) : upix::serve_daemon_status(sock);
        const bool ready = st.running && (!st.socket_missing || upix::daemon_endpoint_present(sock));
        if (!alive->load(std::memory_order_acquire)) return;
        post([this, ready, pid = static_cast<int>(st.pid), gpuId = st.gpu_id]() {
            snap_.daemon.running = ready;
            snap_.daemon.loading = false;
            snap_.daemon.pid = pid;
            snap_.daemon.gpu_id = ready ? gpuId : -1;
            snap_.daemon.label = upix::i18n::tr(ready ? upix::i18n::Key::DaemonReady : upix::i18n::Key::DaemonStopped);
        });
    });
}

void AppState::setDaemonIdleSecs(int secs) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.daemon.idle_secs = std::clamp(secs, 0, 86400);
    scheduleSavePrefs();
    publishLocked();
}

void AppState::toggleDaemon() {
    const auto snap = snapshotPtr();
    const bool running = snap->daemon.running;
    const int idleSecs = snap->daemon.idle_secs;
    const std::string modelName = snap->model;
    const bool forceCpu = !snap->gpu;
    int pinnedGpuId = -1;
    if (snap->gpu && !snap->auto_multi_gpu) {
        if (snap->gpu_ids.size() == 1) {
            pinnedGpuId = snap->gpu_ids.front();
        } else if (snap->gpu_ids.empty() && snap->gpu_id >= 0) {
            pinnedGpuId = snap->gpu_id;
        }
    }
    std::string sock = upix::default_serve_socket_path();
    if (running) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            snap_.daemon.loading = true;
            snap_.daemon.label = upix::i18n::tr(upix::i18n::Key::DaemonStopping);
            publishLocked();
        }
        spawnWorker([this, sock](std::shared_ptr<std::atomic<bool>> alive) {
            upix::serve_daemon_stop(sock);
            auto st = upix::serve_daemon_status(sock);
            const bool ready = st.running && (!st.socket_missing || upix::daemon_endpoint_present(sock));
            if (!alive->load(std::memory_order_acquire)) return;
            post([this, ready, pid = static_cast<int>(st.pid), gpuId = st.gpu_id]() {
                snap_.daemon.running = ready;
                snap_.daemon.loading = false;
                snap_.daemon.pid = pid;
                snap_.daemon.gpu_id = ready ? gpuId : -1;
                snap_.daemon.label = upix::i18n::tr(ready ? upix::i18n::Key::DaemonReady : upix::i18n::Key::DaemonStopped);
            });
        });
    } else {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            snap_.daemon.loading = true;
            snap_.daemon.label = upix::i18n::tr(upix::i18n::Key::DaemonStarting);
            publishLocked();
        }
        spawnWorker([this, sock, idleSecs, modelName, forceCpu, pinnedGpuId,
                     cancel = shutdown_cancel_](std::shared_ptr<std::atomic<bool>> alive) {
            std::string err;
            bool ok = upix::ensure_serve_daemon_running(
                upix::default_models_dir(), idleSecs, err, sock, modelName, forceCpu,
                cancel.get(), pinnedGpuId);
            if (!alive->load(std::memory_order_acquire)) return;
            auto st = upix::serve_daemon_status(sock);
            const bool ready = st.running && (!st.socket_missing || upix::daemon_endpoint_present(sock));
            if (!alive->load(std::memory_order_acquire)) return;
            post([this, ok, ready, pid = static_cast<int>(st.pid), gpuId = st.gpu_id, err = std::move(err)]() {
                snap_.daemon.running = ready;
                snap_.daemon.loading = false;
                snap_.daemon.pid = pid;
                snap_.daemon.gpu_id = ready ? gpuId : -1;
                snap_.daemon.label = upix::i18n::tr(ready ? upix::i18n::Key::DaemonReady : upix::i18n::Key::DaemonStopped);
                if (!ok && !err.empty()) {
                    assignNotice(upix::i18n::fmt(upix::i18n::Key::DaemonStartFailedFmt, err),
                                 NoticeSeverity::Error);
                }
            });
        });
    }
}

void AppState::ensureHostInfoLoaded() {
    if (host_info_load_started_.load(std::memory_order_acquire)) {
        return;
    }
    int initPort = 9527;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (fake_mode_ || host_info_load_started_.load(std::memory_order_relaxed)) {
            return;
        }
        host_info_load_started_.store(true, std::memory_order_release);
        initPort = snap_.host.port;
    }
    auto loader = test_hooks_.load_host_info;
    spawnWorker([this, initPort, loader = std::move(loader)](std::shared_ptr<std::atomic<bool>> alive) {
        try {
            HostInfoResult info;
            if (loader) {
                info = loader(initPort);
            } else {
                auto id = upix::IdentityKey::load_or_create(upix::default_identity_path());
                auto card = upix::build_connection_card(static_cast<uint16_t>(initPort), id.public_key());
                info.fingerprint = std::move(card.fingerprint);
                info.ips = std::move(card.addresses);
                std::lock_guard<std::mutex> tlk(trust_file_mtx_);
                info.trusted_devices = detail::loadTrustedDevicesFromDisk();
            }
            if (!alive->load(std::memory_order_acquire)) return;
            post([this, fp = std::move(info.fingerprint), ips = std::move(info.ips),
                  trusted = std::move(info.trusted_devices)]() mutable {
                if (snap_.host.fingerprint.empty()) snap_.host.fingerprint = std::move(fp);
                if (snap_.host.ips.empty()) detail::cowAssign(snap_.host.ips, std::move(ips));
                if (snap_.host.trusted_devices.empty() && !snap_.host.running) {
                    detail::cowAssign(snap_.host.trusted_devices, std::move(trusted));
                }
            });
        } catch (...) {}
    });
}

void AppState::hostStart() {
    if (host_worker_) return;
    ensureHostInfoLoaded();
    int port = snapshotPtr()->host.port;
    host_worker_ = std::make_unique<HostWorker>();
    HostWorker* w = host_worker_.get();

    {
        std::lock_guard<std::mutex> lk(mtx_);
        snap_.host.running = true;
        detail::appendHostLog(snap_.host, detail::formatHostLog("HOST", upix::i18n::fmt(upix::i18n::Key::HostLogStartingFmt, port)));
        publishLocked();
    }

    auto aliveFlag = alive_;
    auto hostAlive = w->alive;
    auto prevStop = host_stop_future_;
    w->thread = std::jthread([this, aliveFlag, hostAlive, w, port, prevStop](std::stop_token st) {
        while (prevStop.valid() &&
               prevStop.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
            if (st.stop_requested() || w->stopping.load(std::memory_order_acquire) ||
                !aliveFlag->load(std::memory_order_acquire)) {
                return;
            }
        }
        if (st.stop_requested() || !aliveFlag->load(std::memory_order_acquire) ||
            w->stopping.load(std::memory_order_acquire)) return;
        try {
            auto id = upix::IdentityKey::load_or_create(upix::default_identity_path());
            w->coordinator.set_models_directory(upix::default_models_dir());
            w->coordinator.set_trust_store_path(upix::default_trust_path());
            w->coordinator.on_task_progress() = [w](float prog) {
                if (detail::updateHostTaskPercent(w->task_pct, prog)) {
                    w->notify();
                }
            };
            w->coordinator.on_pending_approval() = [w]() {
                w->notify();
            };
            if (w->stopping.load(std::memory_order_acquire) ||
                !aliveFlag->load(std::memory_order_acquire)) return;
            auto started = w->coordinator.start(static_cast<uint16_t>(port), id);
            if (!started) {
                post([this, hostAlive, msg = started.error().message]() {
                    if (!hostAlive->load(std::memory_order_acquire)) return;
                    snap_.host.running = false;
                    snap_.host.qr_payload.clear();
                    assignNotice(upix::i18n::fmt(upix::i18n::Key::HostStartFailedFmt, msg),
                                 NoticeSeverity::Error);
                    detail::appendHostLog(snap_.host, detail::formatHostLog("ERR", msg));
                    host_worker_.reset();
                });
                return;
            }
            auto card = upix::build_connection_card(static_cast<uint16_t>(port), id.public_key());
            auto trusted = detail::trustedItemsFromInfos(w->coordinator.trusted_devices(), false);
            post([this, hostAlive, port, card, trusted = std::move(trusted)]() mutable {
                if (!hostAlive->load(std::memory_order_acquire)) return;
                snap_.host.running = true;
                snap_.host.fingerprint = card.fingerprint;
                detail::cowAssign(snap_.host.ips, card.addresses);
                if (snap_.host.selected_ip_idx >= static_cast<int>(snap_.host.ips.size())) {
                    snap_.host.selected_ip_idx = 0;
                }
                snap_.host.qr_payload = card.qr_payload;
                detail::cowAssign(snap_.host.trusted_devices, std::move(trusted));
                detail::appendHostLog(snap_.host, detail::formatHostLog("HOST", upix::i18n::fmt(upix::i18n::Key::HostLogListeningFmt, port)));
            });

            int lastPct = -1;
            while (!st.stop_requested() &&
                   !w->stopping.load(std::memory_order_acquire) &&
                   aliveFlag->load(std::memory_order_acquire) &&
                   w->coordinator.is_running()) {
                {
                    std::lock_guard<std::mutex> pollLk(w->poll_mtx);
                    w->poll_dirty = false;
                }
                while (auto pend = w->coordinator.pop_pending_approval()) {
                    bool showNow = false;
                    {
                        std::lock_guard<std::mutex> lk(w->pending_mtx);
                        showNow = w->pending_queue.empty();
                        w->pending_queue.push_back(*pend);
                    }
                    post([this, hostAlive, dev = pend->device_name, fp = pend->fingerprint, showNow]() {
                        if (!hostAlive->load(std::memory_order_acquire)) return;
                        detail::appendHostLog(snap_.host, detail::formatHostLog("PAIR", upix::i18n::fmt(upix::i18n::Key::HostLogPairReqFmt, dev)));
                        if (showNow || snap_.host.pending_device.empty()) {
                            snap_.host.pending_device = dev;
                            snap_.host.pending_fp = fp;
                        }
                    });
                }
                int pct = w->task_pct.load(std::memory_order_acquire);
                if (pct != lastPct) {
                    lastPct = pct;
                    post([this, hostAlive, pct]() {
                        if (!hostAlive->load(std::memory_order_acquire)) return;
                        snap_.host.task_percent = pct;
                    });
                }
                std::unique_lock<std::mutex> pollLk(w->poll_mtx);
                w->poll_cv.wait(pollLk, st, [w, &aliveFlag] {
                    return w->poll_dirty ||
                           w->stopping.load(std::memory_order_acquire) ||
                           !aliveFlag->load(std::memory_order_acquire) ||
                           !w->coordinator.is_running();
                });
            }
            post([this, hostAlive]() {
                if (!hostAlive->load(std::memory_order_acquire)) return;
                snap_.host.running = false;
                snap_.host.qr_payload.clear();
            });
        } catch (const std::exception& e) {
            post([this, hostAlive, msg = std::string(e.what())]() {
                if (!hostAlive->load(std::memory_order_acquire)) return;
                snap_.host.running = false;
                snap_.host.qr_payload.clear();
                assignNotice(upix::i18n::fmt(upix::i18n::Key::HostErrRuntimeFmt, msg),
                             NoticeSeverity::Error);
                detail::appendHostLog(snap_.host, detail::formatHostLog("ERR", msg));
                host_worker_.reset();
            });
        } catch (...) {
            post([this, hostAlive]() {
                if (!hostAlive->load(std::memory_order_acquire)) return;
                snap_.host.running = false;
                snap_.host.qr_payload.clear();
                assignNotice(upix::i18n::tr(upix::i18n::Key::HostErrStartException),
                             NoticeSeverity::Error);
                host_worker_.reset();
            });
        }
    });
}

void AppState::hostStop() {
    if (!host_worker_) return;
    std::shared_ptr<HostWorker> doomed = std::move(host_worker_);
    doomed->stopping.store(true, std::memory_order_release);
    doomed->alive->store(false, std::memory_order_release);
    doomed->thread.request_stop();
    doomed->notify();
    {
        std::lock_guard<std::mutex> lk(doomed->pending_mtx);
        for (const auto& p : doomed->pending_queue) {
            doomed->coordinator.resolve_approval(p.id, false);
        }
        doomed->pending_queue.clear();
    }
    {
        std::lock_guard<std::mutex> lk(mtx_);
        snap_.host.running = false;
        snap_.host.task_percent = -1;
        snap_.host.qr_payload.clear();
        snap_.host.pending_device.clear();
        snap_.host.pending_fp.clear();
        detail::appendHostLog(snap_.host, detail::formatHostLog("HOST", upix::i18n::tr(upix::i18n::Key::HostLogStopped)));
        publishLocked();
    }
    auto prevStop = host_stop_future_;
    auto stopDone = std::make_shared<std::promise<void>>();
    host_stop_future_ = stopDone->get_future().share();
    // Tear down Coordinator + accept thread on a tracked background worker so
    // stopping the host service never blocks the UI render loop.
    spawnWorker([doomed = std::move(doomed), prevStop, stopDone](std::shared_ptr<std::atomic<bool>>) mutable {
        if (prevStop.valid()) prevStop.wait();
        doomed.reset();
        stopDone->set_value();
    });
}

void AppState::setHostPort(int port) {
    if (port <= 0 || port > 65535) return;
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.host.port = port;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::selectHostIp(int idx) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (idx < 0 || idx >= static_cast<int>(snap_.host.ips.size())) return;
    snap_.host.selected_ip_idx = idx;
    publishLocked();
}

void AppState::hostDecide(bool allow) {
    std::string nextDev;
    std::string nextFp;
    std::string resolvedDev;
    std::string resolvedFp;
    if (host_worker_) {
        std::lock_guard<std::mutex> lk(host_worker_->pending_mtx);
        if (!host_worker_->pending_queue.empty()) {
            const auto head = host_worker_->pending_queue.front();
            resolvedDev = head.device_name;
            resolvedFp = head.fingerprint;
            host_worker_->coordinator.resolve_approval(head.id, allow);
            host_worker_->pending_queue.pop_front();
            if (!host_worker_->pending_queue.empty()) {
                nextDev = host_worker_->pending_queue.front().device_name;
                nextFp = host_worker_->pending_queue.front().fingerprint;
            }
        }
    }
    std::lock_guard<std::mutex> lk(mtx_);
    if (!resolvedDev.empty()) {
        detail::appendHostLog(snap_.host, detail::formatHostLog(
            "PAIR",
            upix::i18n::fmt(allow ? upix::i18n::Key::HostLogPairAllowedFmt : upix::i18n::Key::HostLogPairDeniedFmt,
                            resolvedDev)));
        if (allow) {
            bool exists = false;
            for (const auto& td : snap_.host.trusted_devices) {
                if (td.fingerprint == resolvedFp) { exists = true; break; }
            }
            if (!exists) {
                detail::cowMutate(snap_.host.trusted_devices)
                    .push_back(TrustedDeviceItem{resolvedDev, resolvedFp, true});
            }
        }
    }
    snap_.host.pending_device = nextDev;
    snap_.host.pending_fp = nextFp;
    publishLocked();
}

void AppState::removeTrustedDevice(const std::string& fingerprint) {
    if (host_worker_) {
        host_worker_->coordinator.remove_trusted_device(fingerprint);
    } else {
        spawnWorker([this, fingerprint](std::shared_ptr<std::atomic<bool>>) {
            std::lock_guard<std::mutex> tlk(trust_file_mtx_);
            auto ts = upix::TrustStore::load(upix::default_trust_path());
            if (ts.remove_by_fingerprint(fingerprint)) {
                std::error_code ec;
                ts.save(ec);
            }
        });
    }
    std::lock_guard<std::mutex> lk(mtx_);
    if (std::any_of(snap_.host.trusted_devices.begin(), snap_.host.trusted_devices.end(),
                    [&](const TrustedDeviceItem& td) { return td.fingerprint == fingerprint; })) {
        auto& devices = detail::cowMutate(snap_.host.trusted_devices);
        devices.erase(std::remove_if(devices.begin(), devices.end(),
                                     [&](const TrustedDeviceItem& td) { return td.fingerprint == fingerprint; }),
                      devices.end());
    }
    publishLocked();
}

void AppState::clearTrustedDevices() {
    if (host_worker_) {
        host_worker_->coordinator.clear_trusted_devices();
    } else {
        spawnWorker([this](std::shared_ptr<std::atomic<bool>>) {
            std::lock_guard<std::mutex> tlk(trust_file_mtx_);
            auto ts = upix::TrustStore::load(upix::default_trust_path());
            ts.clear();
            std::error_code ec;
            ts.save(ec);
        });
    }
    std::lock_guard<std::mutex> lk(mtx_);
    detail::cowClear(snap_.host.trusted_devices);
    publishLocked();
}

} // namespace upix::gui
