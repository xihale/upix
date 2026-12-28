#include "coordinator.hpp"
#include "core/engine_setup.hpp"
#include "utils/logger.hpp"
#include "utils/network.hpp"
#include "utils/wake_signal.hpp"
#include "utils/crypto_sodium.hpp"
#include <cerrno>
#include <exception>
#include <format>
#include <system_error>
#include <utility>

namespace upix {

Coordinator::Coordinator()
    : engine_slot_(
          // Same creation recipe as share/core/serve/daemon.cpp: GPU when it
          // comes up, CPU otherwise. Kept as an injectable factory so the
          // idle-release path is testable without ncnn (see
          // desktop/tests/test_engine_lifecycle.cpp).
          []() { return initialize_engine(SetupDevice::GPU_THEN_CPU); },
          EngineIdlePolicy(EngineIdlePolicy::idle_timeout_from_env())) {}

Coordinator::~Coordinator() {
    stop();
}

auto Coordinator::pop_pending_approval() -> std::optional<PendingApproval> {
    std::lock_guard<std::mutex> lock(approval_mtx_);
    while (!pending_approvals_.empty()) {
        PendingApproval req = std::move(pending_approvals_.front());
        pending_approvals_.pop();
        // Disconnected or already-resolved requests must not re-enter the UI.
        if (approval_futures_.contains(req.id)) {
            return req;
        }
    }
    return std::nullopt;
}

auto Coordinator::wait_pending_approval(std::stop_token st)
    -> std::optional<PendingApproval> {
    std::unique_lock<std::mutex> lock(approval_mtx_);
    for (;;) {
        while (!pending_approvals_.empty()) {
            PendingApproval req = std::move(pending_approvals_.front());
            pending_approvals_.pop();
            // Disconnected or already-resolved requests must not re-enter the UI.
            if (approval_futures_.contains(req.id)) {
                return req;
            }
        }
        if (!running_ || st.stop_requested()) {
            return std::nullopt;
        }
        approval_cv_.wait(lock, st, [this] {
            return !pending_approvals_.empty() || !running_;
        });
    }
}

void Coordinator::resolve_approval(uint64_t id, bool approved) {
    std::shared_ptr<WakeSignal> wake;
    {
        std::lock_guard<std::mutex> lock(approval_mtx_);
        auto it = approval_futures_.find(id);
        if (it == approval_futures_.end()) {
            return; // stale, disconnected, or canceled by stop()
        }
        // Fulfill and erase under the same lock as shutdown and registration.
        it->second.verdict->set_value(approved && running_ ? 1 : 0);
        wake = std::move(it->second.wake);
        approval_futures_.erase(it);
    }
    if (wake) {
        wake->signal();
    }
}

auto Coordinator::start(uint16_t port, IdentityKey& identity) -> std::expected<void, CoordinatorError> {
    std::lock_guard<std::mutex> start_lock(stop_mutex_);

    if (running_) {
        return {};
    }

    identity_ = &identity;
    sodium::init();

    // Load explicitly approved peers. Missing stores leave every identity
    // unapproved until the user accepts a CONNECT_REQUEST.
    if (!trust_store_path_.empty()) {
        std::lock_guard<std::mutex> lock(trust_store_mtx_);
        trust_store_ = TrustStore::load(trust_store_path_);
        LOG_INFO("Coordinator", "TrustStore loaded ({} known peers) from {}",
                 trust_store_->size(), trust_store_path_.string());
    }

    server_ = std::make_unique<TCPServer>();

    auto result = server_->listen(port);
    if (!result.has_value()) {
        return std::unexpected(CoordinatorError{1, std::format("Failed to start server: {}", result.error().message)});
    }

    port_ = port;
    running_ = true;
    // jthread move-assignment stops + joins any previous accept thread.
    accept_thread_ = std::jthread([this](std::stop_token st) { accept_loop(st); });

    // Idle-release reaper: only started when the policy is enabled, so the
    // warm-engine behavior (timeout 0) spawns no thread at all.
    {
        std::lock_guard<std::mutex> lk(engine_reaper_mtx_);
        if (engine_reaper_.joinable()) {
            engine_reaper_.request_stop();
            engine_reaper_.join();
        }
        if (engine_idle_timeout().count() > 0) {
            engine_reaper_ = std::jthread(
                [this](std::stop_token st) { engine_reaper_loop(st); });
        }
    }

    // Process-wide GPU deep-idle reaper: tears down ncnn's global Vulkan stack
    // once the local engine has been unloaded and the deep-idle window expires.
    // Shares a single background thread with the desktop app if embedded.
    gpu_reaper_handle_ = GpuDeepIdleReaper::acquire();

    LOG_INFO("Coordinator", "Server started on port {}", port_);
    return {};
}

void Coordinator::set_trust_store_path(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(trust_store_mtx_);
    trust_store_path_ = path;
    trust_store_.reset();
}

auto Coordinator::trusted_devices() const -> std::vector<TrustedDeviceInfo> {
    std::lock_guard<std::mutex> lock(trust_store_mtx_);
    if (!trust_store_ && !trust_store_path_.empty()) {
        trust_store_ = TrustStore::load(trust_store_path_);
    }
    if (!trust_store_) return {};
    return trust_store_->trusted_devices();
}

auto Coordinator::remove_trusted_device(const std::string& fingerprint) -> bool {
    std::lock_guard<std::mutex> lock(trust_store_mtx_);
    if (!trust_store_ && !trust_store_path_.empty()) {
        trust_store_ = TrustStore::load(trust_store_path_);
    }
    if (!trust_store_) return false;
    if (!trust_store_->remove_by_fingerprint(fingerprint)) {
        return false;
    }
    std::error_code ec;
    if (!trust_store_->save(ec)) {
        LOG_WARNING("Coordinator", "Failed to save TrustStore after remove: {}",
                    ec.message());
    }
    return true;
}

void Coordinator::clear_trusted_devices() {
    std::lock_guard<std::mutex> lock(trust_store_mtx_);
    if (!trust_store_ && !trust_store_path_.empty()) {
        trust_store_ = TrustStore::load(trust_store_path_);
    }
    if (!trust_store_) return;
    trust_store_->clear();
    std::error_code ec;
    if (!trust_store_->save(ec)) {
        LOG_WARNING("Coordinator", "Failed to save TrustStore after clear: {}",
                    ec.message());
    }
}

void Coordinator::stop() {
    // Serialize concurrent callers (see stop_mutex_): the early-out below is
    // only sound once a caller owns the whole teardown.
    std::lock_guard<std::mutex> stop_lock(stop_mutex_);
    if (!running_ && !server_) {
        return;
    }

    LOG_INFO("Coordinator", "Stopping coordinator...");
    std::vector<std::shared_ptr<WakeSignal>> approval_wakes;
    {
        std::lock_guard<std::mutex> lock(approval_mtx_);
        running_ = false;
        // The registry includes requests still queued and those held by the UI.
        // Closing registration before waking waiters prevents orphan promises.
        approval_wakes.reserve(approval_futures_.size());
        for (auto& [id, waiter] : approval_futures_) {
            waiter.verdict->set_value(0);
            if (waiter.wake) {
                approval_wakes.push_back(std::move(waiter.wake));
            }
        }
        approval_futures_.clear();
        pending_approvals_ = {};
    }
    for (const auto& wake : approval_wakes) {
        wake->signal();
    }
    approval_cv_.notify_all();

    // Shutdown ordering matters:
    //   1. Request the accept loop's stop FIRST, before anything touches the
    //      listener. The loop re-checks the token at the top of every
    //      iteration, so the request alone ends it within one 500 ms poll
    //      tick. With the previous order (close the listener, then request)
    //      this thread had to win TCPServer's fd mutex against a loop that
    //      re-acquires it every tick, and a listener closed under that loop
    //      makes accept() return immediately instead of on a poll tick — the
    //      loop then spins without ever sleeping and holds the mutex almost
    //      continuously. On a real host that showed up as one stop() blocked
    //      for 48 s and a second caller (which entered while the first was
    //      still tearing down, so server_ was not null yet) never returning.
    //   2. Then join the accept thread; its loop observes the request token on
    //      every poll-tick wake.
    //   3. Only then destroy the server object: accept_loop still dereferences
    //      it on its final wake (ASAN proved a use-after-free when reset() ran
    //      before the join), and with the join done no thread can be inside
    //      accept() holding its fd mutex, so the close cannot starve anyone.
    //   4. Then stop+join the client handler threads. request_stop() alone is
    //      not enough: a handler parked in recv() on a peer that went silent —
    //      one that connected and never sent its first frame, or an
    //      authenticated one that went quiet between frames — only notices the
    //      token after its receive timeout, up to SESSION_FRAME_TIMEOUT_MS
    //      (the 1-minute session window). shutdown() on the descriptor each
    //      handler registered for exactly this purpose wakes those calls
    //      immediately. Pending pairing waits were already rejected above.
    if (accept_thread_.joinable()) {
        accept_thread_.request_stop();
        if (server_) {
            server_->wake();
        }
        accept_thread_.join();
    }

    server_.reset();

    for (auto& t : client_threads_) {
        t->thread.request_stop();
    }
    // Wake after every token is requested: a handler that has not registered
    // its descriptor yet then sees the token on its post-registration check
    // and drops the connection itself, while one already waiting is woken by
    // the shutdown. Either way no handler is left waiting out a timeout.
    for (auto& t : client_threads_) {
        std::lock_guard<std::mutex> wake_lock(t->wake_mutex);
        if (t->session_socket != nullptr) {
            t->session_socket->shutdown();
        }
    }
    for (auto& t : client_threads_) {
        if (t->thread.joinable()) {
            t->thread.join();
        }
    }
    client_threads_.clear();

    // Stop the idle reaper last: with every client thread joined no task can
    // create an engine behind its back, so it cannot resurrect one after the
    // join.
    {
        std::lock_guard<std::mutex> lk(engine_reaper_mtx_);
        if (engine_reaper_.joinable()) {
            engine_reaper_.request_stop();
            engine_reaper_.join();
        }
    }
    gpu_reaper_handle_.reset();

    LOG_INFO("Coordinator", "Coordinator stopped");
}

bool Coordinator::is_running() const {
    return running_;
}

void Coordinator::accept_loop(std::stop_token st) {
    // The stop token is checked on every iteration; TCPServer::accept() blocks
    // on the listener and its wake primitive until a client connects or stop()
    // calls server_->wake().
    while (!st.stop_requested()) {
        reap_finished_clients();
        auto client = server_->accept();
        if (!client.has_value()) {
            // EAGAIN/ETIMEDOUT is the normal wake-up return: loop back and
            // re-check the stop token. Only log genuinely unexpected errors.
            const int code = client.error().code;
            if (!st.stop_requested() && code != EAGAIN && code != ETIMEDOUT) {
                LOG_ERROR("Coordinator", "Accept failed: {}", client.error().message);
            }
            continue;
        }

        if (client_threads_.size() >= kMaxConcurrentClients) {
            LOG_WARNING("Coordinator",
                        "Refusing connection: {} clients already connected",
                        client_threads_.size());
            continue;  // the refused socket closes with this unique_ptr
        }

        // Record first, thread second: std::jthread's constructor can throw
        // (EAGAIN), and the thread body writes e->done through this pointer —
        // it must never observe a record that was never owned by the vector.
        auto entry = std::make_unique<ClientThread>();
        ClientThread* e = entry.get();
        client_threads_.push_back(std::move(entry));
        try {
            e->thread = std::jthread(
                [this, e, sock = std::move(client.value())](std::stop_token client_st) mutable {
                    // A handler must never take the process down: an exception
                    // escaping a thread body calls std::terminate. Hostile
                    // input can throw before authentication (libsodium rejects
                    // an all-zero X25519 peer key), so the whole session runs
                    // inside this guard.
                    try {
                        handle_client(client_st, std::move(sock), *e);
                    } catch (const std::exception& ex) {
                        LOG_ERROR("Coordinator", "client handler aborted: {}", ex.what());
                    } catch (...) {
                        LOG_ERROR("Coordinator", "client handler aborted (unknown exception)");
                    }
                    e->done.store(true);
                });
        } catch (const std::system_error& ex) {
            LOG_ERROR("Coordinator", "cannot start client thread: {}", ex.what());
            client_threads_.pop_back();
        }
    }
}

void Coordinator::reap_finished_clients() {
    // Runs on the accept thread only, so the vector needs no lock. join() on a
    // finished thread returns immediately and releases its stack; records of
    // still-running sessions are kept for stop().
    for (auto it = client_threads_.begin(); it != client_threads_.end();) {
        if (!(*it)->done.load()) {
            ++it;
            continue;
        }
        if ((*it)->thread.joinable()) {
            (*it)->thread.join();
        }
        it = client_threads_.erase(it);
    }
}

} // namespace upix
