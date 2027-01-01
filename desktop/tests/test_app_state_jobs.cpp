#include "app/clipboard_codec.hpp"
#include "app/idle_wait.hpp"
#include "app_state.hpp"
#include "app_state/internal.hpp"
#include "core/distributed/coordinator.hpp"
#include "core/distributed/crypto_session.hpp"
#include "core/distributed/identity.hpp"
#include "core/distributed/protocol.hpp"
#include "core/gpu_deep_idle.hpp"
#include "i18n.hpp"
#include "utils/crypto_sodium.hpp"
#include "utils/network.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <print>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::println(stderr, "CHECK failed ({}:{}): {}", __FILE__, __LINE__,    \
                         #expr);                                                    \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

namespace fs = std::filesystem;

namespace {

void writeDummyFile(const fs::path& p, const std::string& content = "stub") {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

void setEnvVar(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    setenv(name, value, 1);
#endif
}

void unsetEnvVar(const char* name) {
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

double drainAsyncBatchMs(upix::gui::AppState& app,
                         const std::vector<std::string>& paths,
                         std::size_t expectedAdded,
                         std::size_t expectedChunks) {
    const std::size_t startCount = app.snapshot().inputs.size();
    const std::size_t targetCount = startCount + expectedAdded;
    std::atomic<std::size_t> wakeups{0};
    app.setWakeupCallback([&]() {
        wakeups.fetch_add(1, std::memory_order_release);
    });

    app.addPathsAsync(paths);

    const auto waitStart = std::chrono::steady_clock::now();
    while (wakeups.load(std::memory_order_acquire) < expectedChunks) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(std::chrono::steady_clock::now() - waitStart < std::chrono::seconds(60));
    }

    double totalMs = 0.0;
    const auto drainStart = std::chrono::steady_clock::now();
    while (true) {
        const auto t0 = std::chrono::steady_clock::now();
        app.pollEvents();
        const auto t1 = std::chrono::steady_clock::now();
        totalMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (app.snapshot().inputs.size() >= targetCount) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(std::chrono::steady_clock::now() - drainStart < std::chrono::seconds(60));
    }
    app.setWakeupCallback({});
    return totalMs;
}

auto runClientHandshake(upix::TCPSocket& sock,
                        const upix::IdentityKey& serverIdentity,
                        const upix::IdentityKey& clientIdentity)
    -> std::optional<upix::EncryptedSession> {
    auto eph = upix::sodium::x25519_keygen();
    upix::KeyHelloMessage cHello{};
    std::memcpy(cHello.eph_pub, eph.public_key.data(), 32);
    std::memcpy(cHello.id_pub, clientIdentity.public_key().data(), 32);
    {
        upix::MessageHeader hh{};
        hh.type = upix::MessageType::MSG_KEY_HELLO;
        hh.payload_length = sizeof(cHello);
        auto wire = upix::Protocol::serialize(hh, &cHello);
        if (!sock.send_all(wire.data(), wire.size()).has_value()) return std::nullopt;
    }

    upix::KeyHelloMessage sHello{};
    {
        std::vector<uint8_t> hdr(upix::Protocol::HEADER_SIZE);
        if (!sock.receive_all(hdr.data(), hdr.size()).has_value()) return std::nullopt;
        auto parsed = upix::Protocol::parse_header(hdr);
        if (!parsed || parsed->type != upix::MessageType::MSG_KEY_HELLO ||
            parsed->payload_length != sizeof(sHello)) {
            return std::nullopt;
        }
        std::vector<uint8_t> payload(parsed->payload_length);
        if (!sock.receive_all(payload.data(), payload.size()).has_value()) return std::nullopt;
        std::memcpy(&sHello, payload.data(), sizeof(sHello));
    }

    std::array<uint8_t, 128> transcript{};
    std::memcpy(transcript.data() + 0, cHello.eph_pub, 32);
    std::memcpy(transcript.data() + 32, cHello.id_pub, 32);
    std::memcpy(transcript.data() + 64, sHello.eph_pub, 32);
    std::memcpy(transcript.data() + 96, sHello.id_pub, 32);
    std::array<uint8_t, 32> sIdPub{};
    std::memcpy(sIdPub.data(), sHello.id_pub, 32);
    if (sIdPub != serverIdentity.public_key()) return std::nullopt;
    std::array<uint8_t, 64> sSig{};
    std::memcpy(sSig.data(), sHello.sig, 64);
    if (!upix::sodium::ed25519_verify(sIdPub, sSig, transcript.data(), transcript.size())) {
        return std::nullopt;
    }

    upix::EncryptedSession session;
    {
        std::array<uint8_t, 32> sEphPub{};
        std::memcpy(sEphPub.data(), sHello.eph_pub, 32);
        session.activate(upix::sodium::x25519_shared(eph.private_key, sEphPub));
    }
    {
        auto cSig = clientIdentity.sign(transcript.data(), transcript.size());
        upix::AuthProofMessage proof{};
        std::memcpy(proof.sig, cSig.data(), 64);
        upix::MessageHeader ph{};
        ph.type = upix::MessageType::MSG_AUTH_PROOF;
        ph.payload_length = sizeof(proof);
        auto wire = session.seal(ph, &proof);
        if (!sock.send_all(wire.data(), wire.size()).has_value()) return std::nullopt;
    }

    {
        std::vector<uint8_t> hdr(upix::Protocol::HEADER_SIZE);
        if (!sock.receive_all(hdr.data(), hdr.size()).has_value()) return std::nullopt;
        auto parsed = upix::Protocol::parse_header(hdr);
        if (!parsed || parsed->payload_length > upix::MAX_NETWORK_PAYLOAD) return std::nullopt;
        std::vector<uint8_t> wire(upix::Protocol::HEADER_SIZE + parsed->payload_length);
        std::memcpy(wire.data(), hdr.data(), upix::Protocol::HEADER_SIZE);
        if (!sock.receive_all(wire.data() + upix::Protocol::HEADER_SIZE, parsed->payload_length).has_value()) {
            return std::nullopt;
        }
        auto opened = session.open(wire.data(), wire.size());
        if (!opened || opened->first.type != upix::MessageType::MSG_AUTH_RESPONSE) {
            return std::nullopt;
        }
    }
    return session;
}

uint16_t pickFreeLoopbackPort(uint16_t startPort) {
    for (uint16_t p = startPort; p < startPort + 100; ++p) {
        upix::TCPServer probe;
        if (probe.listen(p).has_value()) {
            return p;
        }
    }
    return 0;
}

} // namespace

int main() {
    CHECK(std::string(upix::gui::Snapshot::kDefaultModel) == "Real-ESRGANv3-anime-x2");
    CHECK(upix::gui::Snapshot{}.model == "Real-ESRGANv3-anime-x2");

    // Job bookkeeping is metadata only: completed results are remembered as
    // file paths (strings), never as decoded pixels or encoded bytes. Guard the
    // struct sizes so a future field cannot silently pin a 144 MB result buffer
    // in the GUI's snapshot (or in every post()/snapshot() copy of it).
    CHECK(sizeof(upix::gui::JobState) < 1024);
    CHECK(sizeof(upix::gui::InputItem) < 512);
    CHECK(sizeof(upix::gui::Snapshot) < 65536);

    // Host activity log is retained in the GUI snapshot and laid out every
    // frame: keep it bounded so a long-running host session cannot grow the
    // snapshot (and per-frame flex work) without limit.
    {
        upix::gui::HostState host;
        for (int i = 0; i < 5000; ++i) {
            upix::gui::detail::appendHostLog(host, "line" + std::to_string(i));
        }
        CHECK(host.logs.size() <= upix::gui::kMaxHostLogLines);
        CHECK(host.logs.size() >= upix::gui::kMaxHostLogLines / 2);
        CHECK(host.logs.back() == "line4999");
        // Retained lines stay a contiguous suffix of what was appended.
        CHECK(host.logs.front() == "line" + std::to_string(5000 - host.logs.size()));
    }

    const fs::path tmpRoot = fs::temp_directory_path() / "upix_test_app_state_jobs";
    std::error_code ec;
    fs::remove_all(tmpRoot, ec);
    fs::create_directories(tmpRoot, ec);

    const fs::path prefsFile = tmpRoot / "prefs.json";
    const fs::path inputDir = tmpRoot / "photos";
    writeDummyFile(inputDir / "a.png");
    writeDummyFile(inputDir / "b.jpg");
    writeDummyFile(inputDir / "notes.txt");
    writeDummyFile(inputDir / "sub" / "c.webp");
    // Must be skipped even when recursive=true to prevent re-upscaling output dirs
    writeDummyFile(inputDir / "upix_AnimeSharp-x4" / "already.png");

    // Disable network model refresh interference cleanly using UPIX_FAKE
    setEnvVar("UPIX_FAKE", "1");
    const std::string modelsDir = (tmpRoot / "models").string();
    setEnvVar("UPIX_MODELS_DIR", modelsDir.c_str());

    {
        upix::gui::AppState app(prefsFile.string());

        // 1. Folder scan: non-recursive finds 2 (a.png, b.jpg)
        app.addFolder(inputDir.string(), false);
        auto s1 = app.snapshot();
        CHECK(s1.inputs.size() == 1);
        CHECK(s1.inputs[0].is_dir);
        CHECK(s1.inputs[0].count == 2);

        // Recursive skips upix_* directory, so finds a.png, b.jpg, sub/c.webp = 3
        app.clearInputs();
        app.addFolder(inputDir.string(), true);
        auto s2 = app.snapshot();
        CHECK(s2.inputs.size() == 1);
        CHECK(s2.inputs[0].count == 3);

        // 2. Duplicate path ignored, missing/unsupported rejected
        app.addPaths({(inputDir / "a.png").string(),
                      (inputDir / "a.png").string(),
                      (inputDir / "notes.txt").string(),
                      (inputDir / "missing.png").string()});
        auto s3 = app.snapshot();
        CHECK(s3.inputs.size() == 2);

        // 3. Clipboard text path parsing (file:// + quotes)
        app.clearInputs();
        std::string clip = "  \"file://" + (inputDir / "a.png").string() + "\"  \n" +
                           (inputDir / "b.jpg").string() + "\n";
        CHECK(app.addFromClipboardText(clip));
        CHECK(app.snapshot().inputs.size() == 2);

        // 4. Overwrite-in-place locks format to Follow ("")
        app.setFormat("avif");
        CHECK(app.snapshot().format == "avif");
        app.setOverwriteOriginal(true);
        CHECK(app.snapshot().overwrite_original == true);
        CHECK(app.snapshot().format.empty());
        app.setFormat("webp");
        CHECK(app.snapshot().format.empty());
        app.setOverwriteOriginal(false);
        app.setFormat("webp");
        CHECK(app.snapshot().format == "webp");

        // 5. Validation & clamping
        app.setQuality(150);
        CHECK(app.snapshot().quality == 100);
        app.setQuality(-10);
        CHECK(app.snapshot().quality == 1);
        app.setQuality(85);
        app.setHostPort(99999);
        CHECK(app.snapshot().host.port == 9527);
        app.setHostPort(9600);
        CHECK(app.snapshot().host.port == 9600);
        app.setGpu(false);
        app.setGpuId(-5);
        CHECK(app.snapshot().gpu_id == -1);
        app.setGpuId(2);
        CHECK(app.snapshot().gpu_id == 2);
        app.setTileSize(256);
        app.setDarkMode(false);
        app.setReduceMotion(true);
        app.setDaemonIdleSecs(900);
        app.setModel("UltraSharp-x4");
        app.setBackupOriginal(false);
        app.setLanguage("zh-CN");
        CHECK(app.snapshot().language == "zh-CN");
        CHECK(upix::i18n::current_locale() == upix::i18n::Locale::ZhCn);
        app.setLanguage("en");
        CHECK(app.snapshot().language == "en");
        CHECK(upix::i18n::current_locale() == upix::i18n::Locale::En);
        app.setLanguage("zh-CN");

        // 6. Missing model check on startJob + per-item error population + setModel clears stale error
        app.startJob();
        auto errSnap = app.snapshot();
        CHECK(errSnap.job.phase == upix::gui::JobPhase::Error);
        CHECK(errSnap.job.missing_model == "UltraSharp-x4");
        CHECK(errSnap.inputs.size() == 2);
        for (const auto& inp : errSnap.inputs) {
            CHECK(inp.status_kind == 3);
            CHECK(!inp.error_message.empty());
            CHECK(!inp.error_detail.empty());
        }

        // Switching to another model clears missing_model, JobPhase::Error, and failed item badges
        app.setModel("AnimeSharp-x4");
        auto switchedSnap = app.snapshot();
        CHECK(switchedSnap.model == "AnimeSharp-x4");
        CHECK(switchedSnap.job.phase == upix::gui::JobPhase::Idle);
        CHECK(switchedSnap.job.missing_model.empty());
        CHECK(switchedSnap.inputs.size() == 2);
        for (const auto& inp : switchedSnap.inputs) {
            CHECK(inp.status_kind == 0);
            CHECK(inp.error_message.empty());
            CHECK(inp.error_detail.empty());
        }

        // Restore UltraSharp-x4 so step 8 prefs persistence check still sees it
        app.setModel("UltraSharp-x4");

        // 6b. Non-destructive dismissError on single-image missing-model fixture preserves queue
        app.applyFixture("error-missing-model");
        CHECK(app.snapshot().inputs.size() == 1);
        CHECK(app.snapshot().job.phase == upix::gui::JobPhase::Error);
        CHECK(app.snapshot().job.missing_model == "BSRGAN-x4");
        CHECK(!app.snapshot().inputs[0].error_message.empty());
        app.dismissError();
        auto singleDismissed = app.snapshot();
        CHECK(singleDismissed.inputs.size() == 1);
        CHECK(singleDismissed.job.phase == upix::gui::JobPhase::Idle);
        CHECK(singleDismissed.job.missing_model.empty());
        CHECK(singleDismissed.inputs[0].status_kind == 0);
        CHECK(singleDismissed.inputs[0].error_message.empty());
        CHECK(singleDismissed.inputs[0].error_detail.empty());

        // 6c. Non-destructive dismissError on multi-image error fixture preserves queue & completed outputs
        app.applyFixture("error");
        auto multiErr = app.snapshot();
        CHECK(multiErr.inputs.size() == 5);
        CHECK(multiErr.inputs[0].status_kind == 2);
        CHECK(multiErr.inputs[0].output_path == "shot_01_out.png");
        CHECK(multiErr.inputs[1].status_kind == 2);
        CHECK(multiErr.inputs[1].output_path == "shot_02_out.png");
        CHECK(multiErr.inputs[2].status_kind == 3);
        CHECK(!multiErr.inputs[2].error_message.empty());
        CHECK(multiErr.inputs[2].error_detail == "VK_ERROR_OUT_OF_DEVICE_MEMORY · tile 512px");
        app.dismissError();
        auto multiDismissed = app.snapshot();
        CHECK(multiDismissed.inputs.size() == 5);
        CHECK(multiDismissed.job.phase == upix::gui::JobPhase::Idle);
        CHECK(multiDismissed.inputs[0].status_kind == 2);
        CHECK(multiDismissed.inputs[0].output_path == "shot_01_out.png");
        CHECK(multiDismissed.inputs[1].status_kind == 2);
        CHECK(multiDismissed.inputs[1].output_path == "shot_02_out.png");
        CHECK(multiDismissed.inputs[2].status_kind == 0);
        CHECK(multiDismissed.inputs[2].error_message.empty());
        CHECK(multiDismissed.inputs[2].error_detail.empty());
        CHECK(multiDismissed.inputs[3].status_kind == 0);
        CHECK(multiDismissed.inputs[4].status_kind == 0);

        // 7. Running state blocks queue mutations & transitions Running -> Cancelling
        //    and fires wakeup callbacks for job lifecycle transitions.
        {
            std::atomic<int> jobWakeups{0};
            app.setWakeupCallback([&]() { jobWakeups.fetch_add(1, std::memory_order_release); });

            app.applyFixture("running");
            const int wakeAfterFixture = jobWakeups.load(std::memory_order_acquire);
            CHECK(wakeAfterFixture >= 1);

            const size_t runningCount = app.snapshot().inputs.size();
            const int seqBeforeRunningWarn = app.snapshot().notice_seq;
            app.removeInput("shot_01.png");
            app.clearInputs();
            app.addPaths({(inputDir / "a.png").string()});
            {
                auto warnSnap = app.snapshot();
                CHECK(warnSnap.inputs.size() == runningCount);
                CHECK(!warnSnap.notice.empty());
                CHECK(warnSnap.notice_severity == upix::gui::NoticeSeverity::Warning);
                CHECK(warnSnap.notice_seq == seqBeforeRunningWarn + 1);
            }

            const int wakeBeforeCancel = jobWakeups.load(std::memory_order_acquire);
            app.cancelJob();
            CHECK(app.snapshot().job.phase == upix::gui::JobPhase::Cancelling);
            CHECK(jobWakeups.load(std::memory_order_acquire) > wakeBeforeCancel);

            // Missing-model startJob and dismissError also fire wakeup callbacks.
            app.applyFixture("default");
            app.setModel("NonExistentWakeupModel-x4");
            const int wakeBeforeStartErr = jobWakeups.load(std::memory_order_acquire);
            app.startJob();
            CHECK(app.snapshot().job.phase == upix::gui::JobPhase::Error);
            CHECK(jobWakeups.load(std::memory_order_acquire) > wakeBeforeStartErr);

            const int wakeBeforeDismiss = jobWakeups.load(std::memory_order_acquire);
            app.dismissError();
            CHECK(app.snapshot().job.phase == upix::gui::JobPhase::Idle);
            CHECK(jobWakeups.load(std::memory_order_acquire) > wakeBeforeDismiss);

            app.setWakeupCallback({});
        }

        // 7b. Persistent input_paths_ deduplication across add/remove/clear/fixture/async
        app.applyFixture("empty");
        CHECK(app.snapshot().inputs.empty());

        const std::string pathA = (inputDir / "a.png").string();
        const std::string pathB = (inputDir / "b.jpg").string();
        app.addPaths({pathA, pathB});
        auto dedupSnap1 = app.snapshot();
        CHECK(dedupSnap1.inputs.size() == 2);
        const std::string canonA = dedupSnap1.inputs[0].path;
        const std::string canonB = dedupSnap1.inputs[1].path;
        const std::uint64_t idA1 = dedupSnap1.inputs[0].id;
        const std::uint64_t idB1 = dedupSnap1.inputs[1].id;
        CHECK(idA1 < idB1);

        // Duplicate paths in a subsequent call are ignored
        app.addPaths({pathA, pathB});
        auto dedupSnap2 = app.snapshot();
        CHECK(dedupSnap2.inputs.size() == 2);
        CHECK(dedupSnap2.inputs[0].id == idA1);
        CHECK(dedupSnap2.inputs[1].id == idB1);

        // Removing a path allows re-adding it while keeping remaining paths deduplicated
        app.removeInput(canonA);
        CHECK(app.snapshot().inputs.size() == 1);
        CHECK(app.snapshot().inputs[0].path == canonB);
        app.addPaths({pathA, pathB});
        auto dedupSnap3 = app.snapshot();
        CHECK(dedupSnap3.inputs.size() == 2);
        CHECK(dedupSnap3.inputs[0].path == canonB);
        CHECK(dedupSnap3.inputs[1].path == canonA);
        CHECK(dedupSnap3.inputs[1].id > idB1);

        // Clearing inputs allows re-adding previously seen paths
        app.clearInputs();
        CHECK(app.snapshot().inputs.empty());
        app.addPaths({pathA, pathB});
        CHECK(app.snapshot().inputs.size() == 2);

        // Fixture resets synchronize input_paths_ (stale entries do not block future imports)
        app.applyFixture("default");
        CHECK(app.snapshot().inputs.size() == 3);
        app.addPaths({pathA});
        CHECK(app.snapshot().inputs.size() == 4);
        app.applyFixture("empty");
        CHECK(app.snapshot().inputs.empty());
        app.addPaths({pathA});
        CHECK(app.snapshot().inputs.size() == 1);

        // Async chunk draining through pollEvents(): ordering, notice, dedup, and remove+re-add
        const fs::path asyncDir = tmpRoot / "async_batch";
        std::vector<std::string> asyncBatch;
        asyncBatch.reserve(152);
        for (int i = 0; i < 150; ++i) {
            const fs::path f = asyncDir / ("item_" + std::to_string(i) + ".png");
            writeDummyFile(f, "x");
            asyncBatch.push_back(f.string());
        }
        asyncBatch.push_back((asyncDir / "item_0.png").string()); // duplicate
        asyncBatch.push_back((inputDir / "notes.txt").string());  // unsupported -> notice

        app.clearInputs();
        const int noticeSeqBefore = app.snapshot().notice_seq;
        drainAsyncBatchMs(app, asyncBatch, 150, (150 + 63) / 64);
        auto asyncSnap = app.snapshot();
        CHECK(asyncSnap.inputs.size() == 150);
        CHECK(asyncSnap.inputs.front().name == "item_0.png");
        CHECK(asyncSnap.inputs.back().name == "item_149.png");
        CHECK(asyncSnap.notice_seq > noticeSeqBefore);
        CHECK(!asyncSnap.notice.empty());

        // Re-running the same async batch rejects all 150 duplicates
        drainAsyncBatchMs(app, asyncBatch, 0, (150 + 63) / 64);
        CHECK(app.snapshot().inputs.size() == 150);

        // Removing a middle item allows addPathsAsync to re-add it cleanly
        const std::string removedMid = asyncSnap.inputs[75].path;
        app.removeInput(removedMid);
        CHECK(app.snapshot().inputs.size() == 149);
        drainAsyncBatchMs(app, {removedMid}, 1, 1);
        auto readdSnap = app.snapshot();
        CHECK(readdSnap.inputs.size() == 150);
        CHECK(readdSnap.inputs.back().path == removedMid);

        // 7c. Main-thread pollEvents() drain benchmark & linear-scaling regression check
        const fs::path benchDir = tmpRoot / "bench_paths";
        std::vector<std::string> paths20k;
        paths20k.reserve(20000);
        for (std::size_t i = 0; i < 20000; ++i) {
            const fs::path f = benchDir / ("b_" + std::to_string(i) + ".png");
            writeDummyFile(f, "x");
            paths20k.push_back(f.string());
        }
        std::vector<std::string> paths5k(paths20k.begin(), paths20k.begin() + 5000);

        app.clearInputs();
        double ms5k = drainAsyncBatchMs(app, paths5k, 5000, (5000 + 63) / 64);
        CHECK(app.snapshot().inputs.size() == 5000);
        CHECK(app.snapshot().inputs.front().name == "b_0.png");
        CHECK(app.snapshot().inputs.back().name == "b_4999.png");

        app.clearInputs();
        double ms20k = drainAsyncBatchMs(app, paths20k, 20000, (20000 + 63) / 64);
        CHECK(app.snapshot().inputs.size() == 20000);
        CHECK(app.snapshot().inputs.front().name == "b_0.png");
        CHECK(app.snapshot().inputs.back().name == "b_19999.png");

        // Shared CI runners are noisy (cold caches, stolen CPU): a single
        // 2-5 ms sample can spike the 20k drain past 11x. Keep the fastest of
        // three drains per size so one scheduler stall cannot flip the
        // scaling guard. Measured linear ratios: ~6x on Linux, ~11-14.5x on
        // the macOS arm64 VM (5k fits cache, 20k does not); a quadratic
        // O(N^2) regression lands at >=16x before cache effects, so 20x
        // still separates the two.
        for (int rep = 0; rep < 2; ++rep) {
            app.clearInputs();
            ms5k = std::min(ms5k, drainAsyncBatchMs(app, paths5k, 5000, (5000 + 63) / 64));
            app.clearInputs();
            ms20k = std::min(ms20k, drainAsyncBatchMs(app, paths20k, 20000, (20000 + 63) / 64));
        }

        const double ratio = ms5k > 0.0 ? (ms20k / ms5k) : 0.0;
        std::println("test_app_state_jobs: pollEvents drain 5000={:.2f}ms 20000={:.2f}ms ratio={:.2f}x",
                     ms5k, ms20k, ratio);
        // With O(N) persistent set, 4x input count scales linearly (~4-6x) rather than quadratically (~16x);
        // memory-bound hosts legitimately land near ~14x, so allow 20x.
        CHECK(ms20k < 2000.0);
        if (ms5k >= 1.0) {
            CHECK(ms20k < ms5k * 20.0);
        }

        // 7d. Notice severity, sequence increments & clearNotice
        app.setNotice("info msg");
        {
            auto ns = app.snapshot();
            CHECK(ns.notice == "info msg");
            CHECK(ns.notice_severity == upix::gui::NoticeSeverity::Info);
        }
        const int seqAfterInfo = app.snapshot().notice_seq;
        app.setNotice("warn msg", upix::gui::NoticeSeverity::Warning);
        {
            auto ns = app.snapshot();
            CHECK(ns.notice == "warn msg");
            CHECK(ns.notice_severity == upix::gui::NoticeSeverity::Warning);
            CHECK(ns.notice_seq == seqAfterInfo + 1);
        }
        app.setNotice("err msg", upix::gui::NoticeSeverity::Error);
        {
            auto ns = app.snapshot();
            CHECK(ns.notice == "err msg");
            CHECK(ns.notice_severity == upix::gui::NoticeSeverity::Error);
            CHECK(ns.notice_seq == seqAfterInfo + 2);
        }
        app.clearNotice();
        CHECK(app.snapshot().notice.empty());

        // 7e. Catalog error recovery fixture states
        app.applyFixture("models-error");
        {
            auto ms = app.snapshot();
            CHECK(ms.installed.empty());
            CHECK(ms.remote.empty());
            CHECK(!ms.remote_error.empty());
            CHECK(!ms.notice.empty());
            CHECK(ms.notice_severity == upix::gui::NoticeSeverity::Warning);
        }
        app.applyFixture("models-error-banner");
        {
            auto ms = app.snapshot();
            CHECK(!ms.installed.empty());
            CHECK(ms.remote.empty());
            CHECK(!ms.remote_error.empty());
            CHECK(!ms.notice.empty());
            CHECK(ms.notice_severity == upix::gui::NoticeSeverity::Error);
        }

        // 7f. PartialFailure state, per-item error_detail, failed_count, and retry guards
        app.applyFixture("partial-failure");
        auto pfSnap = app.snapshot();
        CHECK(pfSnap.job.phase == upix::gui::JobPhase::PartialFailure);
        CHECK(pfSnap.done_count == 3);
        CHECK(pfSnap.failed_count == 2);
        CHECK(pfSnap.inputs.size() == 5);
        CHECK(pfSnap.inputs[0].status_kind == 2);
        CHECK(pfSnap.inputs[0].error_detail.empty());
        CHECK(pfSnap.inputs[2].status_kind == 3);
        CHECK(!pfSnap.inputs[2].error_detail.empty());
        CHECK(pfSnap.inputs[4].status_kind == 3);
        CHECK(!pfSnap.inputs[4].error_detail.empty());
        CHECK(pfSnap.inputs[2].error_detail != pfSnap.inputs[4].error_detail);

        // Retrying a succeeded item must be a no-op and preserve PartialFailure & outputs
        const std::string savedOut0 = pfSnap.inputs[0].output_path;
        const auto savedOutputs = pfSnap.job.outputs;
        app.retryItem(pfSnap.inputs[0].id);
        auto afterNoopRetry = app.snapshot();
        CHECK(afterNoopRetry.job.phase == upix::gui::JobPhase::PartialFailure);
        CHECK(afterNoopRetry.inputs[0].status_kind == 2);
        CHECK(afterNoopRetry.inputs[0].output_path == savedOut0);
        CHECK(afterNoopRetry.job.outputs == savedOutputs);

        // Retrying a single failed item when model is missing only updates that failed item
        // and preserves succeeded items and other failed items' error_detail.
        const std::string otherErr = pfSnap.inputs[4].error_detail;
        app.retryItem(pfSnap.inputs[2].id);
        auto afterSingleRetryMissing = app.snapshot();
        CHECK(afterSingleRetryMissing.job.phase == upix::gui::JobPhase::Error);
        CHECK(afterSingleRetryMissing.job.missing_model == "AnimeSharp-x4");
        CHECK(afterSingleRetryMissing.inputs[0].status_kind == 2);
        CHECK(afterSingleRetryMissing.inputs[0].output_path == savedOut0);
        CHECK(afterSingleRetryMissing.inputs[1].status_kind == 2);
        CHECK(afterSingleRetryMissing.inputs[3].status_kind == 2);
        CHECK(afterSingleRetryMissing.inputs[4].status_kind == 3);
        CHECK(afterSingleRetryMissing.inputs[4].error_detail == otherErr);
        CHECK(afterSingleRetryMissing.job.outputs == savedOutputs);

        // Retrying all failed items when model is missing preserves succeeded items & outputs
        app.applyFixture("partial-failure");
        app.retryFailedItems();
        auto afterRetryAllMissing = app.snapshot();
        CHECK(afterRetryAllMissing.job.phase == upix::gui::JobPhase::Error);
        CHECK(afterRetryAllMissing.job.missing_model == "AnimeSharp-x4");
        CHECK(afterRetryAllMissing.done_count == 3);
        CHECK(afterRetryAllMissing.failed_count == 2);
        CHECK(afterRetryAllMissing.inputs[0].status_kind == 2);
        CHECK(afterRetryAllMissing.inputs[0].output_path == "__fixture_after__");
        CHECK(afterRetryAllMissing.job.outputs == savedOutputs);

        // Removing failed items in PartialFailure reconciles failed_count and transitions to Done
        app.applyFixture("partial-failure");
        app.removeInput("shot_03.png");
        auto afterRm1 = app.snapshot();
        CHECK(afterRm1.job.phase == upix::gui::JobPhase::PartialFailure);
        CHECK(afterRm1.failed_count == 1);
        app.removeInput("shot_05.png");
        auto afterRm2 = app.snapshot();
        CHECK(afterRm2.job.phase == upix::gui::JobPhase::Done);
        CHECK(afterRm2.failed_count == 0);
        CHECK(afterRm2.done_count == 3);

        // Retrying failed items when none are failed is a no-op
        app.retryFailedItems();
        CHECK(app.snapshot().job.phase == upix::gui::JobPhase::Done);

        // Seeded reservedOutputs prevents filename collisions for retried items
        {
            std::unordered_set<std::string> reserved = {"/tmp/out/a_x4.png"};
            const std::string p1 = upix::gui::detail::uniqueOutputPath("/tmp/out/a_x4.png", reserved);
            CHECK(p1 == "/tmp/out/a_x4_2.png");
            const std::string p2 = upix::gui::detail::uniqueOutputPath("/tmp/out/a_x4.png", reserved);
            CHECK(p2 == "/tmp/out/a_x4_3.png");
        }

        // One-shot OverwritePolicy override in startJob preserves user's saved overwrite_policy
        {
            app.applyFixture("default");
            app.setOverwritePolicy(upix::OverwritePolicy::Skip);
            app.setModel("MissingModelForOverrideCheck-x4");
            app.startJob(false, upix::OverwritePolicy::Overwrite);
            const auto afterOverride = app.snapshot();
            CHECK(afterOverride.overwrite_policy == upix::OverwritePolicy::Skip);
            CHECK(afterOverride.inputs[0].skip_reason == upix::SkipReason::AlreadySuperResolved);
        }

        // Restore preferences expected by persistence checks below
        app.applyFixture("empty");
        app.setFormat("webp");
        app.setQuality(85);
        app.setHostPort(9600);
        app.setGpu(false);
        app.setGpuId(2);
        app.setTileSize(256);
        app.setDarkMode(false);
        app.setReduceMotion(true);
        app.setDaemonIdleSecs(900);
        app.setModel("UltraSharp-x4");
        app.setBackupOriginal(false);
        app.setLanguage("zh-CN");
    }

    // 8. Prefs persistence across AppState instances
    unsetEnvVar("UPIX_FAKE");
    {
        upix::gui::AppState app2(prefsFile.string());
        auto loaded = app2.snapshot();
        CHECK(loaded.model == "UltraSharp-x4");
        CHECK(loaded.format == "webp");
        CHECK(loaded.quality == 85);
        CHECK(loaded.gpu == false);
        CHECK(loaded.gpu_id == 2);
        CHECK(loaded.tile_size == 256);
        CHECK(loaded.dark_mode == false);
        CHECK(loaded.reduce_motion == true);
        CHECK(loaded.host.port == 9600);
        CHECK(loaded.daemon.idle_secs == 900);
        CHECK(loaded.backup_original == false);
        CHECK(loaded.language == "zh-CN");
        CHECK(upix::i18n::current_locale() == upix::i18n::Locale::ZhCn);
        app2.setLanguage("auto");
        CHECK(app2.snapshot().language == "auto");
    }

    // 9. Reload "auto" preference cleanly
    {
        upix::gui::AppState app3(prefsFile.string());
        CHECK(app3.snapshot().language == "auto");
        CHECK(upix::i18n::preference() == upix::i18n::LangPref::Auto);
    }

    // 10. Partial JSON with unknown keys and out-of-range values clamps cleanly
    {
        writeDummyFile(prefsFile,
                       R"({"unknown_future_key":123,"quality":999,"chroma":999,"avif_speed":99,"png_level":-3,"webp_lossless":true,"webp_method":99,"host_port":70000,"daemon_idle_secs":-5,"model_source":"github"})");
        upix::gui::AppState app4(prefsFile.string());
        auto s4 = app4.snapshot();
        CHECK(s4.model == upix::gui::Snapshot::kDefaultModel);
        CHECK(s4.quality == 100);
        CHECK(s4.jpeg_subsampling == 420);
        CHECK(s4.avif_subsampling == 420);
        CHECK(s4.avif_speed == 10);
        CHECK(s4.png_level == -1);
        CHECK(s4.webp_lossless == true);
        CHECK(s4.webp_method == 6);
        CHECK(s4.host.port == 9527);
        CHECK(s4.daemon.idle_secs == 0);
        CHECK(s4.model_source == "github");
    }

    // 10b. Canonical defaults, -1 PNG level preservation, JPEG 4:2:2, WebP method, and legacy chroma migration
    {
        upix::gui::Snapshot defaults;
        CHECK(defaults.png_level == -1);
        CHECK(defaults.jpeg_subsampling == 420);
        CHECK(defaults.avif_subsampling == 420);
        CHECK(defaults.webp_lossless == false);
        CHECK(defaults.webp_method == -1);

        // Legacy gui-prefs.json with chroma=444 and png_level=-1 migrates both subsampling fields and preserves -1
        writeDummyFile(prefsFile, R"({"chroma":444,"png_level":-1,"webp_method":-1})");
        {
            upix::gui::AppState appMig(prefsFile.string());
            auto sm = appMig.snapshot();
            CHECK(sm.jpeg_subsampling == 444);
            CHECK(sm.avif_subsampling == 444);
            CHECK(sm.png_level == -1);
            CHECK(sm.webp_method == -1);

            // Set explicit values via new setters and persist
            appMig.setPngLevel(7);
            appMig.setJpegSubsampling(422);
            appMig.setAvifSubsampling(444);
            appMig.setWebpLossless(true);
            appMig.setWebpMethod(4);
            auto su = appMig.snapshot();
            CHECK(su.png_level == 7);
            CHECK(su.jpeg_subsampling == 422);
            CHECK(su.avif_subsampling == 444);
            CHECK(su.webp_lossless == true);
            CHECK(su.webp_method == 4);

            // Out-of-range setter values clamp cleanly
            appMig.setPngLevel(-5);
            CHECK(appMig.snapshot().png_level == -1);
            appMig.setWebpMethod(-4);
            CHECK(appMig.snapshot().webp_method == -1);
            appMig.setJpegSubsampling(422);
            appMig.setAvifSubsampling(422); // AVIF only supports 420/444
            CHECK(appMig.snapshot().jpeg_subsampling == 422);
            CHECK(appMig.snapshot().avif_subsampling == 420);
        }

        // Reload persisted values after destructor flush
        {
            upix::gui::AppState appReload(prefsFile.string());
            auto sr = appReload.snapshot();
            CHECK(sr.png_level == -1);
            CHECK(sr.jpeg_subsampling == 422);
            CHECK(sr.avif_subsampling == 420);
            CHECK(sr.webp_lossless == true);
            CHECK(sr.webp_method == -1);
        }
    }

    // 11. Notice toast wait duration & delayed-wakeup dt clamping
    {
        // Full countdown wait without the old 100 ms polling cap
        CHECK(upix::app::computeNoticeToastWaitMs(0.0, 0.0, false) == 4000);
        CHECK(upix::app::computeNoticeToastWaitMs(1.25, 0.25, false) == 2500);
        CHECK(upix::app::computeNoticeToastWaitMs(3.999, 0.0, false) == 1);
        CHECK(upix::app::computeNoticeToastWaitMs(4.0, 0.1, false) == 0);
        // Active fade-out uses 16 ms frame pacing
        CHECK(upix::app::computeNoticeToastWaitMs(2.0, 0.0, true) == 16);
        // Clamped positive dt preserves delayed wakeups (>= 5 s) instead of discarding them
        CHECK(upix::app::clampNoticeToastDt(0.5) == 0.5);
        CHECK(upix::app::clampNoticeToastDt(4.05) == 4.05);
        CHECK(upix::app::clampNoticeToastDt(6.5) ==
              upix::app::kNoticeAutoDismissSec + upix::app::kNoticeFadeOutSec);
        CHECK(upix::app::clampNoticeToastDt(0.0) == 0.0);
        CHECK(upix::app::clampNoticeToastDt(-1.0) == 0.0);
    }

    // 12. Event-driven HostWorker approval & progress delivery
    {
        upix::sodium::init();
        const char* prevHome = std::getenv("HOME");
        const std::optional<std::string> savedHome =
            prevHome ? std::optional<std::string>(prevHome) : std::nullopt;
        const fs::path hostHome = tmpRoot / "host_home";
        fs::create_directories(hostHome, ec);
        setEnvVar("HOME", hostHome.string().c_str());

        // 12a. Coordinator::on_pending_approval fires outside approval_mtx_ (pop inside callback does not deadlock)
        {
            auto serverId = upix::IdentityKey::load_or_create(hostHome / "coord_server_id");
            auto clientId = upix::IdentityKey::load_or_create(hostHome / "coord_client_id");
            upix::Coordinator coord;
            coord.set_trust_store_path(hostHome / "coord_trust");

            std::mutex cbMtx;
            std::condition_variable cbCv;
            bool cbFired = false;
            std::string poppedDev;
            uint64_t poppedId = 0;

            coord.on_pending_approval() = [&]() {
                // Calling pop_pending_approval() here verifies approval_mtx_ is not held.
                if (auto pa = coord.pop_pending_approval()) {
                    {
                        std::lock_guard<std::mutex> lk(cbMtx);
                        cbFired = true;
                        poppedDev = pa->device_name;
                        poppedId = pa->id;
                    }
                    cbCv.notify_all();
                }
            };

            const uint16_t port = pickFreeLoopbackPort(19600);
            CHECK(port != 0);
            CHECK(coord.start(port, serverId).has_value());

            upix::TCPSocket sock;
            CHECK(sock.connect_with_timeout("127.0.0.1", port, 3000));
            sock.set_timeout(5000);
            auto sess = runClientHandshake(sock, serverId, clientId);
            CHECK(sess.has_value());

            upix::ClientConnectRequest creq{};
            std::strncpy(creq.device_name, "CallbackPhone", sizeof(creq.device_name) - 1);
            upix::MessageHeader hdr{};
            hdr.type = upix::MessageType::MSG_CLIENT_CONNECT_REQUEST;
            hdr.payload_length = sizeof(creq);
            auto wire = sess->seal(hdr, &creq);
            CHECK(sock.send_all(wire.data(), wire.size()).has_value());

            {
                std::unique_lock<std::mutex> lk(cbMtx);
                CHECK(cbCv.wait_for(lk, std::chrono::seconds(3), [&] { return cbFired; }));
                CHECK(poppedDev == "CallbackPhone");
                CHECK(poppedId != 0);
            }
            coord.resolve_approval(poppedId, false);
            coord.stop();
        }

        // 12b. AppState::hostStart delivers pairing request via event-driven HostWorker wakeup
        {
            // Pre-create identity on disk before constructing AppState so its
            // startup probe and HostWorker both load the same key.
            auto serverId = upix::IdentityKey::load_or_create(upix::default_identity_path());
            const uint16_t hostPort = pickFreeLoopbackPort(19700);
            CHECK(hostPort != 0);

            upix::gui::AppState hostApp((hostHome / "host_prefs.json").string());
            hostApp.setHostPort(static_cast<int>(hostPort));

            std::mutex wakeMtx;
            std::condition_variable wakeCv;
            std::atomic<int> wakeCount{0};
            hostApp.setWakeupCallback([&]() {
                wakeCount.fetch_add(1, std::memory_order_release);
                wakeCv.notify_all();
            });

            hostApp.hostStart();
            const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (hostApp.snapshot().host.qr_payload.empty()) {
                hostApp.pollEvents();
                if (!hostApp.snapshot().host.qr_payload.empty()) break;
                std::unique_lock<std::mutex> lk(wakeMtx);
                wakeCv.wait_for(lk, std::chrono::milliseconds(20));
                CHECK(std::chrono::steady_clock::now() < startDeadline);
            }

            auto clientId = upix::IdentityKey::load_or_create(hostHome / "app_client_id");
            upix::TCPSocket sock;
            CHECK(sock.connect_with_timeout("127.0.0.1", hostPort, 3000));
            sock.set_timeout(5000);
            auto sess = runClientHandshake(sock, serverId, clientId);
            CHECK(sess.has_value());

            upix::ClientConnectRequest creq{};
            std::strncpy(creq.device_name, "EventDrivenPhone", sizeof(creq.device_name) - 1);
            upix::MessageHeader hdr{};
            hdr.type = upix::MessageType::MSG_CLIENT_CONNECT_REQUEST;
            hdr.payload_length = sizeof(creq);
            auto wire = sess->seal(hdr, &creq);
            CHECK(sock.send_all(wire.data(), wire.size()).has_value());

            const auto pairDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (hostApp.snapshot().host.pending_device != "EventDrivenPhone") {
                hostApp.pollEvents();
                if (hostApp.snapshot().host.pending_device == "EventDrivenPhone") break;
                std::unique_lock<std::mutex> lk(wakeMtx);
                wakeCv.wait_for(lk, std::chrono::milliseconds(10));
                CHECK(std::chrono::steady_clock::now() < pairDeadline);
            }
            CHECK(hostApp.snapshot().host.pending_device == "EventDrivenPhone");

            hostApp.hostDecide(false);
            CHECK(hostApp.snapshot().host.pending_device.empty());
            hostApp.hostStop();
            CHECK(!hostApp.snapshot().host.running);
            hostApp.setWakeupCallback({});
        }

        // 12c. Event-driven progress notification wakes HostWorker wait pattern without lost updates
        {
            upix::Coordinator coord;
            std::mutex pollMtx;
            std::condition_variable_any pollCv;
            bool pollDirty = false;
            std::atomic<int> taskPct{-1};
            std::atomic<int> observedPct{-1};
            std::atomic<int> wakeups{0};

            auto notify = [&]() {
                {
                    std::lock_guard<std::mutex> lk(pollMtx);
                    pollDirty = true;
                }
                pollCv.notify_all();
            };

            coord.on_task_progress() = [&](float prog) {
                taskPct.store(prog < 0 ? -1 : static_cast<int>(prog * 100), std::memory_order_release);
                notify();
            };

            std::jthread consumer([&](std::stop_token st) {
                int lastPct = -1;
                while (!st.stop_requested()) {
                    {
                        std::lock_guard<std::mutex> lk(pollMtx);
                        pollDirty = false;
                    }
                    const int pct = taskPct.load(std::memory_order_acquire);
                    if (pct != lastPct) {
                        lastPct = pct;
                        observedPct.store(pct, std::memory_order_release);
                        wakeups.fetch_add(1, std::memory_order_release);
                    }
                    std::unique_lock<std::mutex> lk(pollMtx);
                    pollCv.wait(lk, st, [&] { return pollDirty; });
                }
            });

            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            CHECK(wakeups.load(std::memory_order_acquire) == 0);

            coord.on_task_progress()(0.42f);
            const auto progDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (observedPct.load(std::memory_order_acquire) != 42) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                CHECK(std::chrono::steady_clock::now() < progDeadline);
            }
            CHECK(wakeups.load(std::memory_order_acquire) == 1);

            coord.on_task_progress()(-1.0f);
            while (observedPct.load(std::memory_order_acquire) != -1) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                CHECK(std::chrono::steady_clock::now() < progDeadline);
            }
            CHECK(wakeups.load(std::memory_order_acquire) == 2);

            const auto stopAt = std::chrono::steady_clock::now();
            consumer.request_stop();
            notify();
            consumer.join();
            CHECK(std::chrono::steady_clock::now() - stopAt < std::chrono::milliseconds(500));
        }

        if (savedHome.has_value()) setEnvVar("HOME", savedHome->c_str());
        else unsetEnvVar("HOME");
    }

    // 13. TTA Mode and Double-Upscale persist in gui-prefs.json across AppState reloads
    {
        const fs::path ttaPrefsFile = tmpRoot / "tta_double_prefs.json";
        {
            upix::gui::AppState app(ttaPrefsFile.string());
            CHECK(!app.snapshot().tta_mode);
            CHECK(!app.snapshot().double_upscale);
            app.setTtaMode(true);
            app.setDoubleUpscale(true);
            CHECK(app.snapshot().tta_mode);
            CHECK(app.snapshot().double_upscale);
        }
        {
            upix::gui::AppState reloaded(ttaPrefsFile.string());
            CHECK(reloaded.snapshot().tta_mode);
            CHECK(reloaded.snapshot().double_upscale);
        }
    }

    // 14. Model download cancellation clears downloading state and sets neutral status without error notice
    {
        setEnvVar("UPIX_FAKE", "1");
        const fs::path cancelPrefsFile = tmpRoot / "cancel_dl_prefs.json";
        upix::gui::AppState app(cancelPrefsFile.string());
        app.applyFixture("models");
        {
            auto s = app.snapshot();
            CHECK(s.downloading == "BSRGAN-x4");
            CHECK(s.download_pct == 60);
            CHECK(!s.download_cancelling);
        }
        const int noticeSeqBefore = app.snapshot().notice_seq;
        app.cancelModelDownload();
        {
            auto s = app.snapshot();
            CHECK(s.downloading.empty());
            CHECK(s.download_pct == -1);
            CHECK(!s.download_cancelling);
            CHECK(!s.models_status.empty());
            CHECK(s.notice_seq == noticeSeqBefore);
        }
        app.clearModelsStatus();

        // Active download worker: cancelModelDownload publishes cancelling state immediately
        // and worker exit clears download_cancelling.
        {
            app.downloadModel("Real-ESRGAN-x4plus");
            {
                auto s = app.snapshot();
                CHECK(s.downloading == "Real-ESRGAN-x4plus");
                CHECK(!s.download_cancelling);
            }
            app.cancelModelDownload();
            {
                auto s = app.snapshot();
                if (!s.downloading.empty()) {
                    CHECK(s.download_cancelling);
                    CHECK(!s.models_status.empty());
                } else {
                    CHECK(!s.download_cancelling);
                }
            }
            const auto waitStart = std::chrono::steady_clock::now();
            while (!app.snapshot().downloading.empty()) {
                app.pollEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                CHECK(std::chrono::steady_clock::now() - waitStart < std::chrono::seconds(10));
            }
            auto finalSnap = app.snapshot();
            CHECK(finalSnap.downloading.empty());
            CHECK(finalSnap.download_pct == -1);
            CHECK(!finalSnap.download_cancelling);
            app.clearModelsStatus();
        }
        CHECK(app.snapshot().models_status.empty());
        unsetEnvVar("UPIX_FAKE");
    }

    // 16. Workflow presets & gui-prefs.json v2 (v1 migration, apply, dirty-state, CRUD, persistence, running lock)
    {
        setEnvVar("UPIX_FAKE", "1");
        const fs::path v1PrefsFile = tmpRoot / "v1_legacy_prefs.json";
        writeDummyFile(
            v1PrefsFile,
            "{\n"
            "  \"model\": \"AnimeSharp-x4\",\n"
            "  \"format\": \"webp\",\n"
            "  \"quality\": 82,\n"
            "  \"filename_template\": \"{stem}_v1\",\n"
            "  \"overwrite_policy\": \"rename\",\n"
            "  \"recursive\": true,\n"
            "  \"tta_mode\": true,\n"
            "  \"double_upscale\": true,\n"
            "  \"gpu\": false,\n"
            "  \"gpu_id\": 2,\n"
            "  \"tile_size\": 256,\n"
            "  \"dark_mode\": false,\n"
            "  \"reduce_motion\": true,\n"
            "  \"language\": \"en\",\n"
            "  \"model_source\": \"github\",\n"
            "  \"host_port\": 9601,\n"
            "  \"daemon_idle_secs\": 900\n"
            "}\n");

        std::string savedCustomId;
        unsetEnvVar("UPIX_FAKE");

        {
            upix::gui::AppState app(v1PrefsFile.string());
            auto s = app.snapshot();
            CHECK(s.model == "AnimeSharp-x4");
            CHECK(s.format == "webp");
            CHECK(s.quality == 82);
            CHECK(s.filename_template == "{stem}_v1");
            CHECK(s.overwrite_policy == upix::OverwritePolicy::Rename);
            CHECK(s.recursive);
            CHECK(s.tta_mode);
            CHECK(s.double_upscale);
            CHECK(!s.gpu);
            CHECK(s.gpu_id == 2);
            CHECK(s.tile_size == 256);
            CHECK(!s.dark_mode);
            CHECK(s.reduce_motion);
            CHECK(s.language == "en");
            CHECK(s.model_source == "github");
            CHECK(s.host.port == 9601);
            CHECK(s.daemon.idle_secs == 900);
            CHECK(s.presets.size() >= 3);
            CHECK(s.active_preset_id.empty());
            CHECK(!s.preset_modified);

            // 15b. Apply built-in preset updates workflow fields atomically and preserves machine-local fields.
            CHECK(app.applyPreset("builtin:photo-4x-png"));
            s = app.snapshot();
            CHECK(s.active_preset_id == "builtin:photo-4x-png");
            CHECK(!s.preset_modified);
            CHECK(s.model == "Real-ESRGANv3-general-x4");
            CHECK(s.format == "png");
            CHECK(s.tta_mode);
            CHECK(!s.double_upscale);
            CHECK(!s.recursive);
            // Machine-local fields untouched
            CHECK(!s.gpu);
            CHECK(s.gpu_id == 2);
            CHECK(s.tile_size == 256);
            CHECK(!s.dark_mode);
            CHECK(s.reduce_motion);
            CHECK(s.language == "en");
            CHECK(s.model_source == "github");
            CHECK(s.host.port == 9601);
            CHECK(s.daemon.idle_secs == 900);

            // Editing machine-local fields must NOT mark preset as modified.
            app.setTileSize(512);
            app.setDarkMode(true);
            CHECK(!app.snapshot().preset_modified);
            app.setTileSize(256);
            app.setDarkMode(false);

            // 15c. Editing workflow fields marks active preset as modified without mutating saved preset; Reset reverts.
            app.setQuality(77);
            app.setFilenameTemplate("{stem}_custom");
            app.setTtaMode(false);
            s = app.snapshot();
            CHECK(s.preset_modified);
            CHECK(s.quality == 77);
            CHECK(s.filename_template == "{stem}_custom");
            CHECK(!s.tta_mode);
            // Built-in preset cannot be overwritten or deleted
            CHECK(!app.saveActivePreset());
            CHECK(!app.deletePreset("builtin:photo-4x-png"));

            CHECK(app.resetActivePreset());
            s = app.snapshot();
            CHECK(!s.preset_modified);
            CHECK(s.quality == 95);
            CHECK(s.filename_template.empty());
            CHECK(s.tta_mode);

            // 15d. Validation on savePresetAs (empty, whitespace, built-in collision, duplicate custom).
            std::string err;
            CHECK(!app.savePresetAs("", &err));
            CHECK(!err.empty());
            CHECK(!app.savePresetAs("   \t  ", &err));
            CHECK(!app.savePresetAs("Photo 4x PNG", &err));
            CHECK(!app.savePresetAs("photo 4x png", &err));

            // Save a custom preset from tweaked settings.
            app.setFormat("webp");
            app.setQuality(88);
            app.setFilenameTemplate("{stem}_{scale}");
            app.setRecursive(true);
            CHECK(app.snapshot().preset_modified);

            CHECK(app.savePresetAs("  My Batch Profile  ", &err));
            s = app.snapshot();
            CHECK(!s.preset_modified);
            CHECK(!s.active_preset_id.empty());
            savedCustomId = s.active_preset_id;
            CHECK(savedCustomId.rfind("custom:", 0) == 0);
            CHECK(!app.savePresetAs("my batch profile", &err));

            // Update custom preset via saveActivePreset.
            app.setQuality(93);
            CHECK(app.snapshot().preset_modified);
            CHECK(app.saveActivePreset());
            CHECK(!app.snapshot().preset_modified);
        }

        // 15e. Restart persistence: reload v2 gui-prefs.json and verify custom presets + active selection + schema_version.
        {
            std::ifstream rawIn(v1PrefsFile, std::ios::binary);
            std::ostringstream rawSs;
            rawSs << rawIn.rdbuf();
            const std::string rawJson = rawSs.str();
            CHECK(rawJson.find("\"schema_version\":2") != std::string::npos);
            CHECK(rawJson.find("\"active_preset_id\"") != std::string::npos);
            CHECK(rawJson.find("\"presets\"") != std::string::npos);
            CHECK(rawJson.find("My Batch Profile") != std::string::npos);

            upix::gui::AppState reloaded(v1PrefsFile.string());
            auto s = reloaded.snapshot();
            CHECK(s.active_preset_id == savedCustomId);
            CHECK(!s.preset_modified);
            CHECK(s.format == "webp");
            CHECK(s.quality == 93);
            CHECK(s.filename_template == "{stem}_{scale}");
            CHECK(s.recursive);
            CHECK(s.host.port == 9601);
            CHECK(s.daemon.idle_secs == 900);

            // Switch to another built-in preset, then delete custom preset.
            CHECK(reloaded.applyPreset("builtin:fast-batch-jpg"));
            CHECK(reloaded.snapshot().format == "jpg");
            CHECK(reloaded.snapshot().overwrite_policy == upix::OverwritePolicy::Skip);
            CHECK(reloaded.deletePreset(savedCustomId));
            CHECK(!reloaded.deletePreset(savedCustomId));

            // 15f. Running-job lock guards block preset switching, CRUD, and TTA toggle.
            reloaded.applyFixture("running");
            CHECK(reloaded.snapshot().job.phase == upix::gui::JobPhase::Running);
            CHECK(!reloaded.applyPreset("builtin:anime-2x-webp"));
            CHECK(!reloaded.detachPreset());
            CHECK(!reloaded.saveActivePreset());
            CHECK(!reloaded.savePresetAs("Blocked While Running"));
            CHECK(!reloaded.renamePreset("builtin:anime-2x-webp", "Blocked"));
            CHECK(!reloaded.resetActivePreset());
            CHECK(!reloaded.deletePreset("builtin:anime-2x-webp"));
            const bool ttaBefore = reloaded.snapshot().tta_mode;
            reloaded.setTtaMode(!ttaBefore);
            CHECK(reloaded.snapshot().tta_mode == ttaBefore);
        }

        // 15g. Effective state comparison, too-long validation, built-in localization refresh, detach, and rename.
        {
            const fs::path presetUxPrefs = tmpRoot / "preset_ux_prefs.json";
            std::string renamedId;
            {
                upix::gui::AppState pApp(presetUxPrefs.string());
                pApp.setLanguage("en");

                // Built-in preset localization refresh on language switch
                auto findPresetName = [](const upix::gui::Snapshot& snap, std::string_view id) -> std::string {
                    for (const auto& p : snap.presets) {
                        if (p.id == id) return p.name;
                    }
                    return {};
                };
                CHECK(findPresetName(pApp.snapshot(), "builtin:anime-2x-webp") == "Anime 2x WebP");
                CHECK(findPresetName(pApp.snapshot(), "builtin:photo-4x-png") == "Photo 4x PNG");
                CHECK(findPresetName(pApp.snapshot(), "builtin:fast-batch-jpg") == "Fast Batch JPEG");

                pApp.setLanguage("zh-CN");
                CHECK(findPresetName(pApp.snapshot(), "builtin:anime-2x-webp") == "动漫 2x WebP");
                CHECK(findPresetName(pApp.snapshot(), "builtin:photo-4x-png") == "照片 4x PNG");
                CHECK(findPresetName(pApp.snapshot(), "builtin:fast-batch-jpg") == "快速批处理 JPEG");

                pApp.setLanguage("en");
                CHECK(findPresetName(pApp.snapshot(), "builtin:anime-2x-webp") == "Anime 2x WebP");

                // Selecting Fast Batch JPEG with no edits (or changing hidden recursive) keeps preset_modified false
                CHECK(pApp.applyPreset("builtin:fast-batch-jpg"));
                CHECK(!pApp.snapshot().preset_modified);
                pApp.setRecursive(false);
                CHECK(!pApp.snapshot().preset_modified);

                // Custom -> Native and Scale -> Native output sizing round-trips keep preset_modified false
                pApp.setOutputSizeMode("custom");
                pApp.setOutputWidth(2048);
                pApp.setOutputHeight(1536);
                pApp.setLockAspect(false);
                CHECK(pApp.snapshot().preset_modified);
                pApp.setOutputSizeMode("native");
                CHECK(!pApp.snapshot().preset_modified);

                pApp.setOutputSizeMode("scale");
                pApp.setOutputScale(3.0);
                CHECK(pApp.snapshot().preset_modified);
                pApp.setOutputSizeMode("native");
                CHECK(!pApp.snapshot().preset_modified);

                // Inactive codec parameters do not mark preset modified
                CHECK(pApp.applyPreset("builtin:photo-4x-png"));
                CHECK(!pApp.snapshot().preset_modified);
                pApp.setQuality(50);
                pApp.setJpegSubsampling(444);
                pApp.setAvifSpeed(8);
                pApp.setWebpMethod(6);
                CHECK(!pApp.snapshot().preset_modified);
                pApp.setPngLevel(5);
                CHECK(pApp.snapshot().preset_modified);
                pApp.setPngLevel(-1);
                CHECK(!pApp.snapshot().preset_modified);

                // Lossless WebP ignores quality
                CHECK(pApp.applyPreset("builtin:anime-2x-webp"));
                pApp.setWebpLossless(true);
                std::string err;
                CHECK(pApp.savePresetAs("Lossless WebP", &err));
                CHECK(!pApp.snapshot().preset_modified);
                pApp.setQuality(42);
                CHECK(!pApp.snapshot().preset_modified);

                // Toggling overwrite_original on/off with backup_original mutation keeps Follow preset clean
                pApp.setFormat("");
                pApp.setOverwriteOriginal(false);
                pApp.setBackupOriginal(false);
                CHECK(pApp.savePresetAs("Follow Profile", &err));
                CHECK(!pApp.snapshot().preset_modified);
                pApp.setOverwriteOriginal(true);
                pApp.setBackupOriginal(true);
                CHECK(pApp.snapshot().preset_modified);
                pApp.setOverwriteOriginal(false);
                CHECK(!pApp.snapshot().preset_modified);

                // >64 UTF-8 byte names return InspectorPresetErrTooLong (ASCII and multi-byte Chinese)
                const std::string tooLongAscii(65, 'a');
                CHECK(!pApp.savePresetAs(tooLongAscii, &err));
                CHECK(err == upix::i18n::tr(upix::i18n::Key::InspectorPresetErrTooLong));
                std::string tooLongZh;
                for (int i = 0; i < 22; ++i) tooLongZh += "预"; // 22 * 3 = 66 UTF-8 bytes
                CHECK(!pApp.savePresetAs(tooLongZh, &err));
                CHECK(err == upix::i18n::tr(upix::i18n::Key::InspectorPresetErrTooLong));

                // Rename custom preset: validation, case change, persistence, and built-in rejection
                renamedId = pApp.snapshot().active_preset_id;
                CHECK(!pApp.renamePreset("builtin:anime-2x-webp", "Hacked", &err));
                CHECK(!pApp.renamePreset(renamedId, "", &err));
                CHECK(err == upix::i18n::tr(upix::i18n::Key::InspectorPresetErrEmpty));
                CHECK(!pApp.renamePreset(renamedId, tooLongAscii, &err));
                CHECK(err == upix::i18n::tr(upix::i18n::Key::InspectorPresetErrTooLong));
                CHECK(!pApp.renamePreset(renamedId, "Lossless WebP", &err));
                CHECK(err == upix::i18n::tr(upix::i18n::Key::InspectorPresetErrDuplicate));
                CHECK(pApp.renamePreset(renamedId, "Portrait WebP", &err));
                CHECK(pApp.snapshot().active_preset_id == renamedId);
                CHECK(findPresetName(pApp.snapshot(), renamedId) == "Portrait WebP");
                CHECK(pApp.renamePreset(renamedId, "portrait webp", &err));
                CHECK(findPresetName(pApp.snapshot(), renamedId) == "portrait webp");
                CHECK(pApp.renamePreset(renamedId, "Portrait WebP", &err));

                // Detach preset clears active_preset_id & preset_modified while preserving current settings
                pApp.setQuality(73);
                const std::string modelBeforeDetach = pApp.snapshot().model;
                CHECK(pApp.detachPreset());
                auto detached = pApp.snapshot();
                CHECK(detached.active_preset_id.empty());
                CHECK(!detached.preset_modified);
                CHECK(detached.quality == 73);
                CHECK(detached.model == modelBeforeDetach);
                CHECK(!pApp.detachPreset());
            }

            // Reload and confirm renamed preset persisted
            {
                upix::gui::AppState reloaded(presetUxPrefs.string());
                auto s = reloaded.snapshot();
                CHECK(s.active_preset_id.empty());
                bool foundRenamed = false;
                for (const auto& p : s.presets) {
                    if (p.id == renamedId) {
                        foundRenamed = (p.name == "Portrait WebP");
                        break;
                    }
                }
                CHECK(foundRenamed);
            }
        }
    }

    // 15. Model download progress deduplication, coalescing, mirror fallback reset, and completion guard
    {
        // 15a. Repeated 16 KiB chunks within the same percentage emit at most 101 posts
        {
            upix::gui::detail::DownloadProgressCoalescer coalescer;
            constexpr std::uint64_t kTotal = 16ULL * 1024 * 1024; // 16 MiB (1024 chunks of 16 KiB)
            constexpr std::uint64_t kChunk = 16ULL * 1024;
            int posts = 0;
            int lastObserved = -1;

            // Unknown total size is ignored
            CHECK(!coalescer.submit(kChunk, 0));
            CHECK(!coalescer.posted.load(std::memory_order_acquire));

            for (std::uint64_t done = 0; done <= kTotal; done += kChunk) {
                if (coalescer.submit(done, kTotal)) {
                    ++posts;
                    const int pct = coalescer.consume();
                    CHECK(pct != lastObserved);
                    CHECK(pct >= 0 && pct <= 100);
                    lastObserved = pct;
                }
            }
            CHECK(posts == 101); // exact transitions 0..100
            CHECK(lastObserved == 100);

            // Clamping >100% (including near UINT64_MAX) deduplicates against 100%
            CHECK(!coalescer.submit(kTotal + kChunk, kTotal));
            CHECK(!coalescer.submit(std::numeric_limits<std::uint64_t>::max(), kTotal));
        }

        // 15b. Bursty percentage jumps before UI drain coalesce to a single queued post
        {
            upix::gui::detail::DownloadProgressCoalescer coalescer;
            constexpr std::uint64_t kTotal = 1000;
            CHECK(coalescer.submit(100, kTotal));  // 10% -> posts
            CHECK(!coalescer.submit(105, kTotal)); // still 10% -> deduped
            CHECK(!coalescer.submit(250, kTotal)); // 25% while posted -> coalesced
            CHECK(!coalescer.submit(600, kTotal)); // 60% while posted -> coalesced
            CHECK(coalescer.posted.load(std::memory_order_acquire));

            // Single UI drain observes latest percentage (60%) and re-arms
            CHECK(coalescer.consume() == 60);
            CHECK(!coalescer.posted.load(std::memory_order_acquire));

            // Same percentage after drain stays deduped; next change posts again
            CHECK(!coalescer.submit(605, kTotal));
            CHECK(coalescer.submit(750, kTotal));
            CHECK(coalescer.consume() == 75);
        }

        // 15c. Mirror fallback resets from mid-transfer back to 0% emit an update
        {
            upix::gui::detail::DownloadProgressCoalescer coalescer;
            constexpr std::uint64_t kTotal = 1000;
            CHECK(coalescer.submit(420, kTotal));
            CHECK(coalescer.consume() == 42);

            // Fallback mirror restarts from 0 bytes
            CHECK(coalescer.submit(0, kTotal));
            CHECK(coalescer.consume() == 0);

            // Fallback reset arriving while a closure is already queued updates latest_pct to 0
            CHECK(coalescer.submit(300, kTotal));
            CHECK(!coalescer.submit(0, kTotal));
            CHECK(coalescer.consume() == 0);
        }

        // 15d. Completion, cancellation, and model-mismatch guards prevent stale progress overwrite
        {
            upix::gui::Snapshot snap;
            snap.downloading = "BSRGAN-x4";
            snap.download_pct = 0;

            CHECK(upix::gui::detail::applyDownloadProgress(snap, "BSRGAN-x4", 45, false));
            CHECK(snap.download_pct == 45);
            CHECK(!snap.models_status.empty());

            // Cancelled download ignores stale progress
            const std::string activeStatus = snap.models_status;
            CHECK(!upix::gui::detail::applyDownloadProgress(snap, "BSRGAN-x4", 55, true));
            CHECK(snap.download_pct == 45);
            CHECK(snap.models_status == activeStatus);

            // Cancelling snapshot flag also ignores stale progress
            snap.download_cancelling = true;
            snap.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadCancellingFmt, "BSRGAN-x4");
            const std::string cancellingStatus = snap.models_status;
            CHECK(!upix::gui::detail::applyDownloadProgress(snap, "BSRGAN-x4", 60, false));
            CHECK(snap.download_pct == 45);
            CHECK(snap.models_status == cancellingStatus);
            snap.download_cancelling = false;

            // Completed download (downloading cleared, download_pct = -1, status cleared)
            snap.downloading.clear();
            snap.download_pct = -1;
            snap.models_status.clear();
            CHECK(!upix::gui::detail::applyDownloadProgress(snap, "BSRGAN-x4", 99, false));
            CHECK(snap.downloading.empty());
            CHECK(snap.download_pct == -1);
            CHECK(snap.models_status.empty());

            // Different active download is not clobbered by stale progress from previous model
            snap.downloading = "AnimeSharp-x4";
            snap.download_pct = 12;
            snap.models_status = "downloading AnimeSharp-x4 12%";
            CHECK(!upix::gui::detail::applyDownloadProgress(snap, "BSRGAN-x4", 88, false));
            CHECK(snap.downloading == "AnimeSharp-x4");
            CHECK(snap.download_pct == 12);
            CHECK(snap.models_status == "downloading AnimeSharp-x4 12%");
        }
    }

    // 16. Shared input merge & notice helpers: sync/async paths, folders, recursive updates, and busy guards
    {
        const fs::path helperDir = tmpRoot / "input_helpers";
        const fs::path emptyDir = tmpRoot / "input_helpers_empty";
        const fs::path onlyTxtDir = tmpRoot / "input_helpers_only_txt";
        fs::create_directories(emptyDir, ec);
        writeDummyFile(helperDir / "img1.png");
        writeDummyFile(helperDir / "img2.jpg");
        writeDummyFile(helperDir / "ignore.txt");
        writeDummyFile(helperDir / "nested" / "img3.webp");
        writeDummyFile(onlyTxtDir / "readme.txt");

        const fs::path helperPrefs = tmpRoot / "input_helpers_prefs.json";
        upix::gui::AppState app(helperPrefs.string());

        auto waitUntil = [&](auto&& pred) {
            const auto start = std::chrono::steady_clock::now();
            while (!pred()) {
                app.pollEvents();
                if (pred()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(15));
            }
        };

        // 16a. addPaths: deduplication, skipped-file warning, empty-directory warning
        {
            app.clearNotice();
            app.addPaths({(helperDir / "img1.png").string(), (helperDir / "img1.png").string(),
                          (helperDir / "ignore.txt").string(), (helperDir / "missing.png").string()});
            auto s = app.snapshot();
            CHECK(s.inputs.size() == 1);
            CHECK(s.notice == upix::i18n::fmt(upix::i18n::Key::NoticeIgnoredFilesFmt, 2));
            CHECK(s.notice_severity == upix::gui::NoticeSeverity::Warning);

            const int seqBeforeDedup = s.notice_seq;
            const std::uint64_t firstId = s.inputs[0].id;
            app.addPaths({(helperDir / "img1.png").string(), (helperDir / "img2.jpg").string()});
            s = app.snapshot();
            CHECK(s.inputs.size() == 2);
            CHECK(s.inputs[1].id > firstId);
            CHECK(s.notice_seq == seqBeforeDedup);

            app.addPaths({emptyDir.string()});
            s = app.snapshot();
            CHECK(s.inputs.size() == 2);
            CHECK(s.notice == upix::i18n::tr(upix::i18n::Key::NoticeNoImagesInDir));
            CHECK(s.notice_severity == upix::gui::NoticeSeverity::Warning);
        }

        // 16b. addPathsAsync: deduplication, skipped-file warning, zero-item notices
        {
            app.clearInputs();
            app.clearNotice();
            const int seq0 = app.snapshot().notice_seq;
            app.addPathsAsync({(helperDir / "img1.png").string(), (helperDir / "img1.png").string(),
                               (helperDir / "ignore.txt").string(), (helperDir / "missing.png").string()});
            waitUntil([&]() {
                auto s = app.snapshot();
                return s.inputs.size() == 1 && s.notice_seq > seq0;
            });
            auto s = app.snapshot();
            CHECK(s.inputs.size() == 1);
            CHECK(s.notice == upix::i18n::fmt(upix::i18n::Key::NoticeIgnoredFilesFmt, 2));
            CHECK(s.notice_severity == upix::gui::NoticeSeverity::Warning);

            const std::uint64_t firstId = s.inputs[0].id;
            app.addPathsAsync({(helperDir / "img1.png").string(), (helperDir / "img2.jpg").string()});
            waitUntil([&]() { return app.snapshot().inputs.size() == 2; });
            s = app.snapshot();
            CHECK(s.inputs.size() == 2);
            CHECK(s.inputs[1].id > firstId);

            // Zero-item skipped-file notice
            const int seqBeforeSkipped = s.notice_seq;
            app.addPathsAsync({(helperDir / "ignore.txt").string()});
            waitUntil([&]() { return app.snapshot().notice_seq > seqBeforeSkipped; });
            s = app.snapshot();
            CHECK(s.inputs.size() == 2);
            CHECK(s.notice == upix::i18n::fmt(upix::i18n::Key::NoticeIgnoredFilesFmt, 1));
            CHECK(s.notice_severity == upix::gui::NoticeSeverity::Warning);

            // Zero-item empty-directory notice
            const int seqBeforeEmpty = s.notice_seq;
            app.addPathsAsync({onlyTxtDir.string()});
            waitUntil([&]() { return app.snapshot().notice_seq > seqBeforeEmpty; });
            s = app.snapshot();
            CHECK(s.inputs.size() == 2);
            CHECK(s.notice == upix::i18n::tr(upix::i18n::Key::NoticeNoImagesInDir));
            CHECK(s.notice_severity == upix::gui::NoticeSeverity::Warning);
        }

        // 16c. addFolder and addFolderAsync: recursive flag updates and image counts
        {
            app.clearInputs();
            app.addFolder(helperDir.string(), false);
            auto s = app.snapshot();
            CHECK(!s.recursive);
            CHECK(s.inputs.size() == 1);
            CHECK(s.inputs[0].is_dir);
            CHECK(s.inputs[0].count == 2);

            app.clearInputs();
            app.addFolder(helperDir.string(), true);
            s = app.snapshot();
            CHECK(s.recursive);
            CHECK(s.inputs.size() == 1);
            CHECK(s.inputs[0].is_dir);
            CHECK(s.inputs[0].count == 3);

            app.clearInputs();
            app.addFolderAsync(helperDir.string(), false);
            waitUntil([&]() { return app.snapshot().inputs.size() == 1; });
            s = app.snapshot();
            CHECK(!s.recursive);
            CHECK(s.inputs[0].is_dir);
            CHECK(s.inputs[0].count == 2);

            app.clearInputs();
            app.addFolderAsync(helperDir.string(), true);
            waitUntil([&]() { return app.snapshot().inputs.size() == 1; });
            s = app.snapshot();
            CHECK(s.recursive);
            CHECK(s.inputs[0].is_dir);
            CHECK(s.inputs[0].count == 3);
        }

        // 16d. Busy-job guards (Running and Cancelling)
        {
            auto verifyBusyGuards = [&](upix::gui::JobPhase expectedPhase) {
                auto before = app.snapshot();
                CHECK(before.job.phase == expectedPhase);
                const std::size_t countBefore = before.inputs.size();
                const bool recBefore = before.recursive;
                const int seqBefore = before.notice_seq;

                app.addPaths({(helperDir / "img1.png").string()});
                auto afterSync = app.snapshot();
                CHECK(afterSync.inputs.size() == countBefore);
                CHECK(afterSync.notice == upix::i18n::tr(upix::i18n::Key::NoticeJobRunning));
                CHECK(afterSync.notice_severity == upix::gui::NoticeSeverity::Warning);
                CHECK(afterSync.notice_seq == seqBefore + 1);

                app.addPathsAsync({(helperDir / "img2.jpg").string()});
                auto afterAsync = app.snapshot();
                CHECK(afterAsync.inputs.size() == countBefore);
                CHECK(afterAsync.notice == upix::i18n::tr(upix::i18n::Key::NoticeJobRunning));
                CHECK(afterAsync.notice_severity == upix::gui::NoticeSeverity::Warning);
                CHECK(afterAsync.notice_seq == seqBefore + 2);

                // addFolder and addFolderAsync return silently when busy
                app.addFolder(helperDir.string(), !recBefore);
                auto afterFolder = app.snapshot();
                CHECK(afterFolder.recursive == recBefore);
                CHECK(afterFolder.inputs.size() == countBefore);
                CHECK(afterFolder.notice_seq == seqBefore + 2);

                app.addFolderAsync(helperDir.string(), !recBefore);
                auto afterFolderAsync = app.snapshot();
                CHECK(afterFolderAsync.recursive == recBefore);
                CHECK(afterFolderAsync.inputs.size() == countBefore);
                CHECK(afterFolderAsync.notice_seq == seqBefore + 2);
            };

            app.applyFixture("running");
            verifyBusyGuards(upix::gui::JobPhase::Running);

            app.cancelJob();
            verifyBusyGuards(upix::gui::JobPhase::Cancelling);
        }
    }

    // 17. JobProgressCoalescer throttling, deduplication, boundary bypass, and reset
    {
        using Clock = upix::gui::detail::JobProgressCoalescer::Clock;
        const auto t0 = Clock::now();

        // 17a. Burst of 1,000 tile callbacks produces bounded posts and always delivers final 100%
        {
            upix::gui::detail::JobProgressCoalescer coalescer(std::chrono::milliseconds(100));
            CHECK(!coalescer.submit(1, 0, 5, t0));
            CHECK(!coalescer.submit(1, -4, 5, t0));

            int posts = 0;
            upix::gui::detail::JobProgressValues lastObserved{};
            // 1,000 tiles at 1 ms per tile (~1 s total): first tile + ~10 interval ticks + final tile
            for (int tile = 1; tile <= 1000; ++tile) {
                const auto now = t0 + std::chrono::milliseconds(tile - 1);
                const int eta = (1000 - tile) / 100;
                if (coalescer.submit(tile, 1000, eta, now)) {
                    ++posts;
                    lastObserved = coalescer.consume();
                }
            }
            CHECK(posts >= 10 && posts <= 12);
            CHECK(lastObserved.percent == 100);
            CHECK(lastObserved.tiles_done == 1000);
            CHECK(lastObserved.tiles_total == 1000);
            CHECK(lastObserved.eta_sec == 0);
        }

        // 17b. Identical progress values trigger zero wakeups even past the minimum interval
        {
            upix::gui::detail::JobProgressCoalescer coalescer(std::chrono::milliseconds(100));
            CHECK(coalescer.submit(2, 10, 8, t0));
            const auto first = coalescer.consume();
            CHECK(first == (upix::gui::detail::JobProgressValues{20, 2, 10, 8}));

            CHECK(!coalescer.submit(2, 10, 8, t0 + std::chrono::milliseconds(10)));
            CHECK(!coalescer.submit(2, 10, 8, t0 + std::chrono::milliseconds(250)));
            CHECK(!coalescer.submit(2, 10, 8, t0 + std::chrono::seconds(5)));

            // Changing any visible field after the interval posts once
            CHECK(coalescer.submit(2, 10, 7, t0 + std::chrono::seconds(5)));
            CHECK(coalescer.consume() == (upix::gui::detail::JobProgressValues{20, 2, 10, 7}));
        }

        // 17c. Boundary transitions (total_tiles change, completion) and reset() bypass min_interval
        {
            upix::gui::detail::JobProgressCoalescer coalescer(std::chrono::milliseconds(100));
            CHECK(coalescer.submit(1, 20, 10, t0));
            CHECK(coalescer.consume() == (upix::gui::detail::JobProgressValues{5, 1, 20, 10}));

            // Non-boundary inside interval is throttled
            CHECK(!coalescer.submit(2, 20, 9, t0 + std::chrono::milliseconds(10)));

            // total_tiles change bypasses interval
            CHECK(coalescer.submit(2, 40, 15, t0 + std::chrono::milliseconds(20)));
            CHECK(coalescer.consume() == (upix::gui::detail::JobProgressValues{5, 2, 40, 15}));

            // Completion bypasses interval immediately
            CHECK(coalescer.submit(40, 40, 0, t0 + std::chrono::milliseconds(25)));
            CHECK(coalescer.consume() == (upix::gui::detail::JobProgressValues{100, 40, 40, 0}));

            // Duplicate 100% is still suppressed
            CHECK(!coalescer.submit(40, 40, 0, t0 + std::chrono::milliseconds(30)));

            // reset() on next file allows immediate post even with identical values and 0 ms elapsed
            coalescer.reset();
            CHECK(coalescer.submit(40, 40, 0, t0 + std::chrono::milliseconds(30)));
            CHECK(coalescer.consume() == (upix::gui::detail::JobProgressValues{100, 40, 40, 0}));
        }

        // 17d. Terminal update while a closure is already queued is still delivered on consume()
        {
            upix::gui::detail::JobProgressCoalescer coalescer(std::chrono::milliseconds(100));
            CHECK(coalescer.submit(1, 10, 9, t0));
            // UI has not consumed yet; intermediate and terminal callbacks arrive
            CHECK(!coalescer.submit(5, 10, 4, t0 + std::chrono::milliseconds(20)));
            CHECK(!coalescer.submit(10, 10, 0, t0 + std::chrono::milliseconds(30)));
            const auto drained = coalescer.consume();
            CHECK(drained == (upix::gui::detail::JobProgressValues{100, 10, 10, 0}));
        }
    }

    // 18. Host task progress clamping and wakeup suppression for unchanged integer percentages
    {
        CHECK(upix::gui::detail::clampHostTaskPercent(-1.0f) == -1);
        CHECK(upix::gui::detail::clampHostTaskPercent(-0.001f) == -1);
        CHECK(upix::gui::detail::clampHostTaskPercent(std::numeric_limits<float>::quiet_NaN()) == -1);
        CHECK(upix::gui::detail::clampHostTaskPercent(0.0f) == 0);
        CHECK(upix::gui::detail::clampHostTaskPercent(0.421f) == 42);
        CHECK(upix::gui::detail::clampHostTaskPercent(0.429f) == 42);
        CHECK(upix::gui::detail::clampHostTaskPercent(1.0f) == 100);
        CHECK(upix::gui::detail::clampHostTaskPercent(1.75f) == 100);
        CHECK(upix::gui::detail::clampHostTaskPercent(std::numeric_limits<float>::infinity()) == 100);

        std::mutex pollMtx;
        std::condition_variable_any pollCv;
        bool pollDirty = false;
        std::atomic<int> taskPct{-1};
        std::atomic<int> notifyCalls{0};
        std::atomic<int> consumerWakes{0};
        std::atomic<int> observedPct{-1};

        auto notify = [&]() {
            notifyCalls.fetch_add(1, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(pollMtx);
                pollDirty = true;
            }
            pollCv.notify_all();
        };

        auto onTaskProgress = [&](float prog) {
            if (upix::gui::detail::updateHostTaskPercent(taskPct, prog)) {
                notify();
            }
        };

        std::jthread consumer([&](std::stop_token st) {
            while (!st.stop_requested()) {
                {
                    std::unique_lock<std::mutex> lk(pollMtx);
                    pollCv.wait(lk, st, [&] { return pollDirty; });
                    if (st.stop_requested()) break;
                    pollDirty = false;
                }
                observedPct.store(taskPct.load(std::memory_order_acquire), std::memory_order_release);
                consumerWakes.fetch_add(1, std::memory_order_release);
            }
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        // Repeated negative values while already -1 trigger zero wakeups
        onTaskProgress(-1.0f);
        onTaskProgress(-0.5f);
        CHECK(notifyCalls.load(std::memory_order_acquire) == 0);

        // First transition to 42% triggers exactly one wakeup
        onTaskProgress(0.421f);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (observedPct.load(std::memory_order_acquire) != 42) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            CHECK(std::chrono::steady_clock::now() < deadline);
        }
        CHECK(notifyCalls.load(std::memory_order_acquire) == 1);
        CHECK(consumerWakes.load(std::memory_order_acquire) == 1);

        // Repeated floats mapping to 42% trigger zero additional wakeups
        onTaskProgress(0.422f);
        onTaskProgress(0.425f);
        onTaskProgress(0.429f);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        CHECK(notifyCalls.load(std::memory_order_acquire) == 1);
        CHECK(consumerWakes.load(std::memory_order_acquire) == 1);

        // Out-of-range >1.0 clamps to 100 and deduplicates
        onTaskProgress(1.0f);
        while (observedPct.load(std::memory_order_acquire) != 100) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            CHECK(std::chrono::steady_clock::now() < deadline);
        }
        onTaskProgress(1.5f);
        CHECK(notifyCalls.load(std::memory_order_acquire) == 2);

        consumer.request_stop();
        pollCv.notify_all();
        consumer.join();
    }

    // 19. Local batch GPU activity gating: CPU-only runs do not reset gpu_deep_idle_policy(); GPU runs do
    {
        setEnvVar("UPIX_FAKE", "1");
        setEnvVar("UPIX_GPU_DEEP_IDLE_SECS", "10");
        upix::reload_gpu_deep_idle_policy_from_env();

        const fs::path gateModelsDir = tmpRoot / "gpu_gate_models";
        writeDummyFile(gateModelsDir / "GateModel-x2.param",
                       "7767517\n"
                       "2 2\n"
                       "Input            data             0 1 data\n"
                       "Interp           up               1 1 data output 0=2 1=2.0 2=2.0\n");
        writeDummyFile(gateModelsDir / "GateModel-x2.bin", "");
        setEnvVar("UPIX_MODELS_DIR", gateModelsDir.string().c_str());

        const fs::path gateInputDir = tmpRoot / "gpu_gate_inputs";
        const fs::path gateOutDir = tmpRoot / "gpu_gate_outputs";
        fs::create_directories(gateInputDir, ec);
        fs::create_directories(gateOutDir, ec);
        const fs::path gatePng = gateInputDir / "sample.png";
        {
            upix::Image img(16, 16, 3, 8);
            std::fill_n(img.data(), img.size(), static_cast<uint8_t>(128));
            CHECK(img.save(gatePng.string(), 90).has_value());
        }

        const fs::path gatePrefs = tmpRoot / "gpu_gate_prefs.json";
        upix::gui::AppState gateApp(gatePrefs.string());
        gateApp.setModel("GateModel-x2");
        gateApp.setTileSize(64);
        gateApp.setCustomOutDir(gateOutDir.string());
        gateApp.setForce(true);
        gateApp.addPaths({gatePng.string()});

        auto waitJobFinished = [&](upix::gui::AppState& app) {
            const auto start = std::chrono::steady_clock::now();
            while (true) {
                app.pollEvents();
                const auto phase = app.snapshot().job.phase;
                if (phase != upix::gui::JobPhase::Running && phase != upix::gui::JobPhase::Cancelling) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(15));
            }
        };

        // 19a. CPU-only batch (gpu == false) completes tiles without arming gpu_deep_idle_policy()
        CHECK(!upix::gpu_deep_idle_policy().remaining(std::chrono::steady_clock::now()).has_value());
        gateApp.setGpu(false);
        gateApp.startJob();
        waitJobFinished(gateApp);
        CHECK(gateApp.snapshot().job.phase == upix::gui::JobPhase::Done);
        CHECK(gateApp.snapshot().job.percent == 100);
        CHECK(!upix::gpu_deep_idle_policy().remaining(std::chrono::steady_clock::now()).has_value());

        // 19b. CPU-only batch does not reset an already-expired deep-idle deadline
        const auto expiredAt = std::chrono::steady_clock::now() - std::chrono::seconds(30);
        upix::gpu_deep_idle_policy().note_used(expiredAt);
        CHECK(upix::gpu_deep_idle_policy().expired(std::chrono::steady_clock::now()));
        gateApp.startJob();
        waitJobFinished(gateApp);
        CHECK(gateApp.snapshot().job.phase == upix::gui::JobPhase::Done);
        CHECK(upix::gpu_deep_idle_policy().expired(std::chrono::steady_clock::now()));

        // 19c. GPU batch (gpu == true) arms gpu_deep_idle_policy() from start through completion
        upix::reload_gpu_deep_idle_policy_from_env();
        CHECK(!upix::gpu_deep_idle_policy().remaining(std::chrono::steady_clock::now()).has_value());
        gateApp.setGpu(true);
        gateApp.startJob();
        waitJobFinished(gateApp);
        const auto nowAfterGpu = std::chrono::steady_clock::now();
        CHECK(upix::gpu_deep_idle_policy().remaining(nowAfterGpu).has_value());
        CHECK(!upix::gpu_deep_idle_policy().expired(nowAfterGpu));

        unsetEnvVar("UPIX_GPU_DEEP_IDLE_SECS");
        upix::reload_gpu_deep_idle_policy_from_env();
        unsetEnvVar("UPIX_FAKE");
    }


    // 20. Deferred GPU probing: no startup probe, idempotent lazy load, CPU/fake guards, gpu_id validation
    {
        auto waitUntil = [](upix::gui::AppState& state, auto&& pred, int timeoutMs = 5000) {
            const auto start = std::chrono::steady_clock::now();
            while (true) {
                state.pollEvents();
                if (pred()) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const auto elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                        .count();
                CHECK(elapsed < timeoutMs);
            }
        };

        // 20a. CPU-only prefs: startup does not probe, ensureGpuDevicesLoaded() does not probe,
        // diagnostics report notes CPU mode; switching to GPU triggers a single async probe
        // and resets an out-of-range saved gpu_id to -1.
        {
            const fs::path cpuPrefs = tmpRoot / "lazy_gpu_cpu_prefs.json";
            {
                std::ofstream out(cpuPrefs, std::ios::binary | std::ios::trunc);
                out << R"({"schema_version":2,"gpu":false,"gpu_id":5})";
            }

            upix::gui::AppState app(cpuPrefs.string());
            std::atomic<int> probeCalls{0};
            app.setGpuDeviceProberForTesting([&]() {
                probeCalls.fetch_add(1, std::memory_order_acq_rel);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                std::vector<upix::DeviceCapability> devs;
                upix::DeviceCapability cpu;
                cpu.type = upix::DeviceType::CPU;
                cpu.name = "CPU";
                cpu.device_index = -1;
                devs.push_back(cpu);

                upix::DeviceCapability gpu0;
                gpu0.type = upix::DeviceType::GPU_VULKAN;
                gpu0.name = "Mock Vulkan GPU 0";
                gpu0.device_index = 0;
                gpu0.memory_mb = 8192;
                devs.push_back(gpu0);
                return devs;
            });

            app.pollEvents();
            CHECK(!app.snapshot().gpu);
            CHECK(app.snapshot().gpu_id == 5);
            CHECK(app.snapshot().gpu_devices.empty());

            // Calling ensureGpuDevicesLoaded() while gpu == false must not probe.
            app.ensureGpuDevicesLoaded();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            app.pollEvents();
            CHECK(probeCalls.load(std::memory_order_acquire) == 0);
            CHECK(app.snapshot().gpu_devices.empty());
            const std::string cpuReport = app.buildDiagnosticReport();
            CHECK(cpuReport.find("Compute Device: CPU") != std::string::npos);

            // Switching to GPU triggers the lazy probe; concurrent/repeated calls stay idempotent.
            app.setGpu(true);
            app.ensureGpuDevicesLoaded();
            app.ensureGpuDevicesLoaded();
            waitUntil(app, [&]() { return app.snapshot().gpu_devices.size() == 1; });

            const auto snap = app.snapshot();
            CHECK(probeCalls.load(std::memory_order_acquire) == 1);
            CHECK(snap.gpu_devices.size() == 1);
            CHECK(snap.gpu_devices[0].device_index == 0);
            CHECK(snap.gpu_devices[0].name == "Mock Vulkan GPU 0");
            // Out-of-range saved gpu_id (5) must be reset to -1.
            CHECK(snap.gpu_id == -1);

            const std::string gpuReport = app.buildDiagnosticReport();
            CHECK(gpuReport.find("[0] Mock Vulkan GPU 0 (8192 MB)") != std::string::npos);

            // Subsequent calls remain idempotent and do not re-probe.
            app.ensureGpuDevicesLoaded();
            app.setGpu(false);
            app.setGpu(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            app.pollEvents();
            CHECK(probeCalls.load(std::memory_order_acquire) == 1);
        }

        // 20b. Valid saved gpu_id is preserved when lazy probe runs directly via ensureGpuDevicesLoaded().
        {
            const fs::path gpuPrefs = tmpRoot / "lazy_gpu_valid_id_prefs.json";
            {
                std::ofstream out(gpuPrefs, std::ios::binary | std::ios::trunc);
                out << R"({"schema_version":2,"gpu":true,"gpu_id":1})";
            }

            upix::gui::AppState app(gpuPrefs.string());
            std::atomic<int> probeCalls{0};
            app.setGpuDeviceProberForTesting([&]() {
                probeCalls.fetch_add(1, std::memory_order_acq_rel);
                upix::DeviceCapability gpu0;
                gpu0.type = upix::DeviceType::GPU_VULKAN;
                gpu0.name = "Mock iGPU";
                gpu0.device_index = 0;
                upix::DeviceCapability gpu1;
                gpu1.type = upix::DeviceType::GPU_VULKAN;
                gpu1.name = "Mock dGPU";
                gpu1.device_index = 1;
                return std::vector<upix::DeviceCapability>{gpu0, gpu1};
            });

            app.pollEvents();
            CHECK(app.snapshot().gpu);
            CHECK(app.snapshot().gpu_id == 1);
            CHECK(app.snapshot().gpu_devices.empty());
            CHECK(probeCalls.load(std::memory_order_acquire) == 0);

            app.ensureGpuDevicesLoaded();
            waitUntil(app, [&]() { return app.snapshot().gpu_devices.size() == 2; });
            CHECK(probeCalls.load(std::memory_order_acquire) == 1);
            CHECK(app.snapshot().gpu_id == 1);
        }

        // 20c. Fixture / UPIX_FAKE mode never invokes GPU probing.
        {
            const fs::path fakePrefs = tmpRoot / "lazy_gpu_fake_prefs.json";
            upix::gui::AppState app(fakePrefs.string());
            app.applyFixture("empty");
            std::atomic<int> probeCalls{0};
            app.setGpuDeviceProberForTesting([&]() {
                probeCalls.fetch_add(1, std::memory_order_acq_rel);
                return std::vector<upix::DeviceCapability>{};
            });

            app.ensureGpuDevicesLoaded();
            app.setGpu(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            app.pollEvents();
            CHECK(probeCalls.load(std::memory_order_acquire) == 0);
        }

        // 20d. setGpu(true) and buildDiagnosticReport() do not trigger GPU probing;
        //      diagnostics reports "Not probed yet" until explicit ensureGpuDevicesLoaded().
        {
            const fs::path deferredPrefs = tmpRoot / "lazy_gpu_deferred_prefs.json";
            {
                std::ofstream out(deferredPrefs, std::ios::binary | std::ios::trunc);
                out << R"({"schema_version":2,"gpu":false,"gpu_id":1})";
            }

            upix::gui::AppState app(deferredPrefs.string());
            std::atomic<int> probeCalls{0};
            app.setGpuDeviceProberForTesting([&]() {
                probeCalls.fetch_add(1, std::memory_order_acq_rel);
                upix::DeviceCapability gpu0{};
                gpu0.type = upix::DeviceType::GPU_VULKAN;
                gpu0.name = "Mock Deferred iGPU";
                gpu0.device_index = 0;
                upix::DeviceCapability gpu1{};
                gpu1.type = upix::DeviceType::GPU_VULKAN;
                gpu1.name = "Mock Deferred dGPU";
                gpu1.device_index = 1;
                return std::vector<upix::DeviceCapability>{gpu0, gpu1};
            });

            app.setGpu(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            app.pollEvents();
            CHECK(app.snapshot().gpu);
            CHECK(!app.snapshot().gpu_devices_probed);
            CHECK(!app.snapshot().gpu_devices_loading);
            CHECK(app.snapshot().gpu_devices.empty());
            CHECK(probeCalls.load(std::memory_order_acquire) == 0);

            const std::string preProbeReport = app.buildDiagnosticReport();
            CHECK(preProbeReport.find("Not probed yet") != std::string::npos);
            CHECK(probeCalls.load(std::memory_order_acquire) == 0);

            app.ensureGpuDevicesLoaded();
            waitUntil(app, [&]() { return app.snapshot().gpu_devices_probed; });
            CHECK(probeCalls.load(std::memory_order_acquire) == 1);
            CHECK(!app.snapshot().gpu_devices_loading);
            CHECK(app.snapshot().gpu_devices.size() == 2);
            CHECK(app.snapshot().gpu_id == 1);

            const std::string postProbeReport = app.buildDiagnosticReport();
            CHECK(postProbeReport.find("[1] Mock Deferred dGPU") != std::string::npos);
        }

        // 20e. Empty probe result sets gpu_devices_probed and reports "None detected".
        {
            const fs::path emptyGpuPrefs = tmpRoot / "lazy_gpu_empty_probe_prefs.json";
            {
                std::ofstream out(emptyGpuPrefs, std::ios::binary | std::ios::trunc);
                out << R"({"schema_version":2,"gpu":true,"gpu_id":-1})";
            }

            upix::gui::AppState app(emptyGpuPrefs.string());
            app.setGpuDeviceProberForTesting([]() {
                upix::DeviceCapability cpu{};
                cpu.type = upix::DeviceType::CPU;
                cpu.name = "CPU";
                cpu.device_index = -1;
                return std::vector<upix::DeviceCapability>{cpu};
            });
            CHECK(!app.snapshot().gpu_devices_probed);
            app.ensureGpuDevicesLoaded();
            waitUntil(app, [&]() { return app.snapshot().gpu_devices_probed; });
            CHECK(app.snapshot().gpu_devices.empty());
            const std::string report = app.buildDiagnosticReport();
            CHECK(report.find("None detected") != std::string::npos);
            CHECK(report.find("Not probed yet") == std::string::npos);
        }

        // 20f. Probe-only Vulkan stack is released immediately when absent before probe,
        //      and preserved when already present before probe.
        {
            const char* forceCpu = std::getenv("UPIX_FORCE_CPU");
            const bool skipVulkanProbe = forceCpu != nullptr && std::string(forceCpu) == "1";
            if (!skipVulkanProbe && upix::live_engine_count() == 0) {
                if (upix::is_gpu_stack_present()) {
                    (void)upix::deep_idle_release_probe_gpu_stack();
                }
                CHECK(!upix::is_gpu_stack_present());

                // Case 1: stack absent before probe -> released right after probe.
                const fs::path probeReleasePrefs = tmpRoot / "lazy_gpu_probe_release_prefs.json";
                {
                    upix::gui::AppState app(probeReleasePrefs.string());
                    app.setGpuDeviceProberForTesting([]() {
                        upix::note_gpu_stack_present();
                        upix::DeviceCapability gpu0{};
                        gpu0.type = upix::DeviceType::GPU_VULKAN;
                        gpu0.name = "Mock Probe GPU";
                        gpu0.device_index = 0;
                        return std::vector<upix::DeviceCapability>{gpu0};
                    });
                    app.ensureGpuDevicesLoaded();
                    waitUntil(app, [&]() { return app.snapshot().gpu_devices_probed; });
                    CHECK(!upix::is_gpu_stack_present());
                }

                // Case 2: stack already present before probe -> stays present after probe.
                upix::note_gpu_stack_present();
                CHECK(upix::is_gpu_stack_present());
                const fs::path probeKeepPrefs = tmpRoot / "lazy_gpu_probe_keep_prefs.json";
                {
                    upix::gui::AppState app(probeKeepPrefs.string());
                    app.setGpuDeviceProberForTesting([]() {
                        upix::DeviceCapability gpu0{};
                        gpu0.type = upix::DeviceType::GPU_VULKAN;
                        gpu0.name = "Mock Warm GPU";
                        gpu0.device_index = 0;
                        return std::vector<upix::DeviceCapability>{gpu0};
                    });
                    app.ensureGpuDevicesLoaded();
                    waitUntil(app, [&]() { return app.snapshot().gpu_devices_probed; });
                    CHECK(upix::is_gpu_stack_present());
                }
                (void)upix::deep_idle_release_probe_gpu_stack();
            }
        }

        // 21. Multi-GPU (auto_multi_gpu / gpu_ids) and bit_depth prefs round-trip,
        //     mutual exclusion, legacy gui-prefs.json compatibility, and stale gpu_ids pruning.
        {
            const fs::path legacyPrefs = tmpRoot / "legacy_v2_prefs.json";
            {
                std::ofstream out(legacyPrefs, std::ios::binary | std::ios::trunc);
                out << R"({"schema_version":2,"gpu":true,"gpu_id":-1,"format":"png"})";
            }
            {
                upix::gui::AppState app(legacyPrefs.string());
                const auto s = app.snapshot();
                CHECK(!s.auto_multi_gpu);
                CHECK(s.gpu_ids.empty());
                CHECK(s.bit_depth == upix::BitDepth::Auto);

                // Mutual exclusion between gpu_id, auto_multi_gpu, and gpu_ids.
                app.setGpuId(1);
                CHECK(app.snapshot().gpu_id == 1);
                CHECK(!app.snapshot().auto_multi_gpu);
                CHECK(app.snapshot().gpu_ids.empty());

                app.setAutoMultiGpu(true);
                CHECK(app.snapshot().auto_multi_gpu);
                CHECK(app.snapshot().gpu_id == -1);
                CHECK(app.snapshot().gpu_ids.empty());

                app.setGpuIds({0, 2, 0, -1, 1});
                CHECK(!app.snapshot().auto_multi_gpu);
                CHECK(app.snapshot().gpu_id == -1);
                CHECK((app.snapshot().gpu_ids == std::vector<int>{0, 2, 1}));

                app.setBitDepth(upix::BitDepth::Bit16);
                CHECK(app.snapshot().bit_depth == upix::BitDepth::Bit16);
            }

            // Re-open prefs file and verify round-trip persistence + stale gpu_ids pruning.
            {
                upix::gui::AppState app2(legacyPrefs.string());
                const auto s2 = app2.snapshot();
                CHECK(!s2.auto_multi_gpu);
                CHECK(s2.gpu_id == -1);
                CHECK((s2.gpu_ids == std::vector<int>{0, 2, 1}));
                CHECK(s2.bit_depth == upix::BitDepth::Bit16);

                app2.setGpuDeviceProberForTesting([]() {
                    upix::DeviceCapability gpu0{};
                    gpu0.type = upix::DeviceType::GPU_VULKAN;
                    gpu0.name = "GPU 0";
                    gpu0.device_index = 0;
                    upix::DeviceCapability gpu1{};
                    gpu1.type = upix::DeviceType::GPU_VULKAN;
                    gpu1.name = "GPU 1";
                    gpu1.device_index = 1;
                    return std::vector<upix::DeviceCapability>{gpu0, gpu1};
                });
                app2.ensureGpuDevicesLoaded();
                waitUntil(app2, [&]() { return app2.snapshot().gpu_devices.size() == 2; });
                // Stale index 2 must be pruned while valid indices 0 and 1 remain.
                CHECK((app2.snapshot().gpu_ids == std::vector<int>{0, 1}));

                const std::string diag = app2.buildDiagnosticReport();
                CHECK(diag.find("Multi-GPU [2]: 0: GPU 0, 1: GPU 1") != std::string::npos);
                CHECK(diag.find("Bit Depth: 16-bit") != std::string::npos);
            }
        }

        // 18. Async clipboard paste & copy pipeline regression tests
        {
            const fs::path clipPrefs = tmpRoot / "clip_prefs.json";
            const fs::path clipDir = tmpRoot / "clip_assets";
            const fs::path bigFolder = clipDir / "folder_1000";
            fs::create_directories(bigFolder, ec);
            for (int i = 0; i < 1000; ++i) {
                writeDummyFile(bigFolder / ("img_" + std::to_string(i) + ".png"), "x");
            }

            // Build a valid 64x64 PNG and WebP in memory (and a larger 1024x1024 JPEG for async copy timing)
            upix::Image smallImg(16, 12, 4);
            for (size_t i = 0; i < smallImg.size(); ++i) {
                smallImg.data()[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
            }
            auto smallPng = smallImg.save_to_memory("png");
            CHECK(smallPng.has_value() && !smallPng->empty());
            auto smallWebp = smallImg.save_to_memory("webp", 90);
            CHECK(smallWebp.has_value() && !smallWebp->empty());

            const fs::path largeJpgPath = clipDir / "large_copy.jpg";
            {
                upix::Image largeImg(1024, 1024, 3);
                for (size_t i = 0; i < largeImg.size(); ++i) {
                    largeImg.data()[i] = static_cast<uint8_t>((i * 13u) & 0xFFu);
                }
                CHECK(largeImg.save(largeJpgPath, 88).has_value());
            }

            setEnvVar("UPIX_FAKE", "1");
            upix::gui::AppState clipApp(clipPrefs.string());
            clipApp.clearInputs();

            // 18a. Async folder paste with 1,000 files returns quickly on main thread (< 16 ms)
            {
                const std::string folderClip = "  \"file://" + bigFolder.string() + "\"  \n";
                const auto t0 = std::chrono::steady_clock::now();
                clipApp.pasteFromClipboardAsync(folderClip);
                const double dispatchMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                CHECK(dispatchMs < 16.0);

                waitUntil(clipApp, [&]() { return clipApp.snapshot().inputs.size() == 1; });
                const auto snap = clipApp.snapshot();
                CHECK(snap.inputs[0].is_dir);
                CHECK(snap.inputs[0].count == 1000);
            }

            // 18b. Async raw PNG passthrough skips PNG re-encoding (file bytes == clipboard bytes)
            std::vector<fs::path> cleanupTempClips;
            {
                clipApp.clearInputs();
                std::vector<upix::gui::ClipboardImageBuffer> imgs;
                imgs.push_back({"png", *smallPng});

                const auto t0 = std::chrono::steady_clock::now();
                clipApp.pasteFromClipboardAsync("", std::move(imgs));
                const double dispatchMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                CHECK(dispatchMs < 16.0);

                waitUntil(clipApp, [&]() { return clipApp.snapshot().inputs.size() == 1; });
                const fs::path queuedPath = clipApp.snapshot().inputs[0].path;
                cleanupTempClips.push_back(queuedPath);
                CHECK(queuedPath.extension() == ".png");
                auto onDisk = upix::Image::load_raw(queuedPath);
                CHECK(onDisk.has_value() && *onDisk == *smallPng);
            }

            // 18c. Async raw WebP passthrough preserves .webp bytes verbatim (zero PNG re-encoding)
            {
                clipApp.clearInputs();
                std::vector<upix::gui::ClipboardImageBuffer> imgs;
                imgs.push_back({"webp", *smallWebp});
                clipApp.pasteFromClipboardAsync("not-a-real-path.png", std::move(imgs));

                waitUntil(clipApp, [&]() { return clipApp.snapshot().inputs.size() == 1; });
                const fs::path queuedPath = clipApp.snapshot().inputs[0].path;
                cleanupTempClips.push_back(queuedPath);
                CHECK(queuedPath.extension() == ".webp");
                auto onDisk = upix::Image::load_raw(queuedPath);
                CHECK(onDisk.has_value() && *onDisk == *smallWebp);
            }

            // 18d. Text-to-image fallback order: valid text wins over image bytes
            {
                clipApp.clearInputs();
                const fs::path textImgPath = bigFolder / "img_0.png";
                std::vector<upix::gui::ClipboardImageBuffer> imgs;
                imgs.push_back({"png", *smallPng});
                clipApp.pasteFromClipboardAsync(textImgPath.string(), std::move(imgs));

                waitUntil(clipApp, [&]() { return clipApp.snapshot().inputs.size() == 1; });
                CHECK(fs::path(clipApp.snapshot().inputs[0].path).filename() == "img_0.png");
            }

            // 18e. BMP fallback callback runs off the main thread when load_from_memory("bmp") fails
            {
                clipApp.clearInputs();
                const auto mainTid = std::this_thread::get_id();
                std::atomic<bool> fallbackRanOffMainThread{false};
                std::vector<upix::gui::ClipboardImageBuffer> imgs;
                imgs.push_back({"bmp", {0x42, 0x4D, 0x00, 0x00}}); // intentionally malformed BMP

                clipApp.pasteFromClipboardAsync(
                    "", std::move(imgs),
                    [mainTid, &fallbackRanOffMainThread](std::span<const std::uint8_t>) -> std::optional<upix::Image> {
                        fallbackRanOffMainThread.store(std::this_thread::get_id() != mainTid,
                                                       std::memory_order_release);
                        upix::Image decoded(4, 4, 4);
                        std::fill_n(decoded.data(), decoded.size(), std::uint8_t{200});
                        return decoded;
                    });

                waitUntil(clipApp, [&]() { return clipApp.snapshot().inputs.size() == 1; });
                CHECK(fallbackRanOffMainThread.load(std::memory_order_acquire));
                const fs::path queuedPath = clipApp.snapshot().inputs[0].path;
                cleanupTempClips.push_back(queuedPath);
                CHECK(queuedPath.extension() == ".png");
            }

            // 18f. Empty or invalid clipboard posts NoticeClipboardEmpty; running job posts NoticeJobRunning
            {
                clipApp.clearInputs();
                const int seqBefore = clipApp.snapshot().notice_seq;
                clipApp.pasteFromClipboardAsync("nonexistent-clipboard-text");
                waitUntil(clipApp, [&]() { return clipApp.snapshot().notice_seq > seqBefore; });
                const auto s = clipApp.snapshot();
                CHECK(s.notice == upix::i18n::tr(upix::i18n::Key::NoticeClipboardEmpty));
                CHECK(s.notice_severity == upix::gui::NoticeSeverity::Warning);

                clipApp.applyFixture("running");
                const int seqRunning = clipApp.snapshot().notice_seq;
                clipApp.pasteFromClipboardAsync(bigFolder.string());
                const auto sRun = clipApp.snapshot();
                CHECK(sRun.notice_seq == seqRunning + 1);
                CHECK(sRun.notice == upix::i18n::tr(upix::i18n::Key::NoticeJobRunning));
                CHECK(sRun.notice_severity == upix::gui::NoticeSeverity::Warning);
            }

            // 18g. Copy generation counter drops superseded async copy results & returns < 16 ms
            {
                clipApp.applyFixture("empty");
                std::atomic<int> publishedCount{0};
                std::uint64_t publishedGen = 0;

                const auto t0 = std::chrono::steady_clock::now();
                const std::uint64_t gen1 = clipApp.beginClipboardCopyGeneration();
                clipApp.spawnWorker([&clipApp, gen1, largeJpgPath, &publishedCount,
                                     &publishedGen](std::shared_ptr<std::atomic<bool>> alive) {
                    auto encoded = upix::app::encodeFileForClipboard(largeJpgPath);
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    if (!alive->load(std::memory_order_acquire)) return;
                    clipApp.post(
                        [&clipApp, gen1, encoded = std::move(encoded), &publishedCount, &publishedGen]() mutable {
                            if (clipApp.clipboardCopyGeneration() != gen1) return;
                            if (encoded && !encoded->png.empty() && !encoded->bmp.empty()) {
                                publishedGen = gen1;
                                publishedCount.fetch_add(1, std::memory_order_release);
                            }
                        });
                });
                const double dispatchMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                CHECK(dispatchMs < 16.0);

                // Supersede gen1 immediately with gen2
                const std::uint64_t gen2 = clipApp.beginClipboardCopyGeneration();
                CHECK(gen2 == gen1 + 1);
                clipApp.spawnWorker([&clipApp, gen2, largeJpgPath, &publishedCount,
                                     &publishedGen](std::shared_ptr<std::atomic<bool>> alive) {
                    auto encoded = upix::app::encodeFileForClipboard(largeJpgPath);
                    if (!alive->load(std::memory_order_acquire)) return;
                    clipApp.post(
                        [&clipApp, gen2, encoded = std::move(encoded), &publishedCount, &publishedGen]() mutable {
                            if (clipApp.clipboardCopyGeneration() != gen2) return;
                            if (encoded && !encoded->png.empty() && !encoded->bmp.empty()) {
                                publishedGen = gen2;
                                publishedCount.fetch_add(1, std::memory_order_release);
                            }
                        });
                });

                waitUntil(clipApp, [&]() { return publishedCount.load(std::memory_order_acquire) >= 1; });
                // Drain any late gen1 callback and confirm it was dropped
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                clipApp.pollEvents();
                CHECK(publishedCount.load(std::memory_order_acquire) == 1);
                CHECK(publishedGen == gen2);
            }

            for (const auto& p : cleanupTempClips) {
                fs::remove(p, ec);
            }
            unsetEnvVar("UPIX_FAKE");
        }
    }

    // 22. CoW snapshot slices, O(1) progress-only publishes, incremental counters, and outputs_seq
    {
        static_assert(sizeof(upix::gui::Snapshot) < 65536, "Snapshot must remain compact");
        static_assert(sizeof(upix::gui::JobState) < 1024, "JobState must remain compact");
        static_assert(sizeof(upix::gui::InputItem) < 512, "InputItem must remain compact");

        auto checkCounterParity = [](const upix::gui::Snapshot& s) {
            std::size_t expectedDone = 0;
            std::size_t expectedFailed = 0;
            bool expectedBatchRoot = false;
            for (const auto& item : s.inputs) {
                if (item.status_kind == 2 && !item.skipped) ++expectedDone;
                if (item.status_kind == 3) ++expectedFailed;
                if (!item.batch_root.empty()) expectedBatchRoot = true;
            }
            CHECK(s.done_count == expectedDone);
            CHECK(s.failed_count == expectedFailed);
            CHECK(s.has_batch_root == expectedBatchRoot);
        };

        // 22a. 1,000 queued inputs + 1,000 non-input publishes share identical slice pointers in O(1)
        {
            const fs::path benchDir = tmpRoot / "cow_bench_inputs";
            fs::create_directories(benchDir, ec);
            std::vector<std::string> benchPaths;
            benchPaths.reserve(1000);
            for (int i = 0; i < 1000; ++i) {
                const fs::path p = benchDir / ("img_" + std::to_string(i) + ".png");
                writeDummyFile(p, "png");
                benchPaths.push_back(p.string());
            }

            const fs::path benchPrefs = tmpRoot / "cow_bench_prefs.json";
            upix::gui::AppState app(benchPrefs.string());
            app.addPaths(benchPaths);

            const auto before = app.snapshotPtr();
            CHECK(before != nullptr);
            CHECK(before->inputs.size() == 1000);
            checkCounterParity(*before);

            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 1000; ++i) {
                app.setActiveInput(i % 1000);
            }
            const auto t1 = std::chrono::steady_clock::now();
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

            const auto after = app.snapshotPtr();
            CHECK(after != nullptr);
            CHECK(after.get() != before.get());
            CHECK(app.snapshotPtr().get() == after.get());
            CHECK(before->inputs.shared().get() == after->inputs.shared().get());
            CHECK(before->installed.shared().get() == after->installed.shared().get());
            CHECK(before->remote.shared().get() == after->remote.shared().get());
            CHECK(before->presets.shared().get() == after->presets.shared().get());
            CHECK(before->host.logs.shared().get() == after->host.logs.shared().get());
            CHECK(before->job.outputs.shared().get() == after->job.outputs.shared().get());
            CHECK(elapsedMs < 500);
            std::println("cow_publish_benchmark: 1000 publishes x 1000 inputs in {} ms", elapsedMs);
        }

        // 22b. CoW single-item mutation isolation & monotonic outputs_seq across retry/completion
        {
            setEnvVar("UPIX_FAKE", "1");
            const fs::path cowPrefs = tmpRoot / "cow_isolation_prefs.json";
            upix::gui::AppState app(cowPrefs.string());
            app.applyFixture("partial-failure");

            const auto before = app.snapshotPtr();
            CHECK(before->inputs.size() == 5);
            CHECK(before->done_count == 3);
            CHECK(before->failed_count == 2);
            CHECK(before->job.outputs.size() == 3);
            const std::uint64_t seqBefore = before->job.outputs_seq;
            CHECK(seqBefore > 0);
            checkCounterParity(*before);

            app.retryItem(before->inputs[2].id);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (app.snapshotPtr()->job.phase == upix::gui::JobPhase::Running) {
                app.pollEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                CHECK(std::chrono::steady_clock::now() < deadline);
            }
            app.pollEvents();

            const auto after = app.snapshotPtr();
            // Prior snapshot remains completely immutable
            CHECK(before->inputs[2].status_kind == 3);
            CHECK(before->done_count == 3);
            CHECK(before->failed_count == 2);
            // Modified item was cloned; untouched items share exact pointers
            CHECK(after->inputs.itemPtr(2).get() != before->inputs.itemPtr(2).get());
            CHECK(after->inputs.itemPtr(0).get() == before->inputs.itemPtr(0).get());
            CHECK(after->inputs.itemPtr(1).get() == before->inputs.itemPtr(1).get());
            CHECK(after->inputs.itemPtr(3).get() == before->inputs.itemPtr(3).get());
            CHECK(after->inputs.itemPtr(4).get() == before->inputs.itemPtr(4).get());
            // Failed retry did not add any new output, so outputs_seq is unchanged
            CHECK(after->job.outputs_seq == seqBefore);
            checkCounterParity(*after);

            // Clearing non-empty outputs bumps outputs_seq monotonically
            app.clearInputs();
            const auto cleared = app.snapshotPtr();
            CHECK(cleared->inputs.empty());
            CHECK(cleared->job.outputs.empty());
            CHECK(cleared->job.outputs_seq > seqBefore);
            checkCounterParity(*cleared);

            // No-op clear when outputs are already empty does not spuriously bump outputs_seq
            const std::uint64_t seqAfterClear = cleared->job.outputs_seq;
            app.clearInputs();
            CHECK(app.snapshotPtr()->job.outputs_seq == seqAfterClear);
            unsetEnvVar("UPIX_FAKE");
        }

        // 22c. Incremental counter parity across add (files + folders), remove, error reset, and clear
        {
            const fs::path parityPrefs = tmpRoot / "counter_parity_prefs.json";
            upix::gui::AppState app(parityPrefs.string());
            checkCounterParity(*app.snapshotPtr());

            const fs::path folderA = tmpRoot / "parity_folder_a";
            const fs::path folderB = tmpRoot / "parity_folder_b";
            fs::create_directories(folderA, ec);
            fs::create_directories(folderB, ec);
            writeDummyFile(folderA / "a1.png", "png");
            writeDummyFile(folderB / "b1.png", "png");
            const fs::path singleFile = tmpRoot / "parity_single.png";
            writeDummyFile(singleFile, "png");

            app.addPaths({singleFile.string(), folderA.string(), folderB.string()});
            {
                const auto s = app.snapshotPtr();
                CHECK(s->inputs.size() == 3);
                CHECK(s->has_batch_root);
                checkCounterParity(*s);
            }

            // Removing one of two batch folders keeps has_batch_root == true
            app.removeInput(app.snapshotPtr()->inputs[1].path);
            {
                const auto s = app.snapshotPtr();
                CHECK(s->inputs.size() == 2);
                CHECK(s->has_batch_root);
                checkCounterParity(*s);
            }

            // Removing the last batch folder flips has_batch_root -> false
            app.removeInput(app.snapshotPtr()->inputs[1].path);
            {
                const auto s = app.snapshotPtr();
                CHECK(s->inputs.size() == 1);
                CHECK(!s->has_batch_root);
                checkCounterParity(*s);
            }

            // Transitions through partial-failure, remove done, remove failed, setModel, dismissError, done, clear
            app.applyFixture("partial-failure");
            checkCounterParity(*app.snapshotPtr());
            app.removeInput("shot_01.png");
            checkCounterParity(*app.snapshotPtr());
            app.removeInput("shot_03.png");
            checkCounterParity(*app.snapshotPtr());
            app.setModel("UltraSharp-x4");
            CHECK(app.snapshotPtr()->failed_count == 1);
            checkCounterParity(*app.snapshotPtr());

            app.dismissError();
            CHECK(app.snapshotPtr()->failed_count == 0);
            checkCounterParity(*app.snapshotPtr());

            const std::uint64_t seqBeforeDone = app.snapshotPtr()->job.outputs_seq;
            app.applyFixture("done");
            CHECK(app.snapshotPtr()->job.outputs_seq > seqBeforeDone);
            checkCounterParity(*app.snapshotPtr());

            app.clearInputs();
            checkCounterParity(*app.snapshotPtr());
        }
    }

    // 23. Deferred startup probes, local-only model mutation refreshes, in-memory
    //     remote catalog cache reuse/invalidation, and lazy load idempotency.
    {
        auto waitUntil = [](upix::gui::AppState& app, auto&& pred, int timeoutMs = 5000) {
            const auto start = std::chrono::steady_clock::now();
            while (true) {
                app.pollEvents();
                if (pred()) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const auto elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                        .count();
                CHECK(elapsed < timeoutMs);
            }
        };

        auto writeStubModelPair = [](const fs::path& dir, const std::string& name) {
            writeDummyFile(dir / (name + ".param"), "7767517\n0 0\n");
            writeDummyFile(dir / (name + ".bin"), "bin-data");
        };

        const char* prevModelsDirEnv = std::getenv("UPIX_MODELS_DIR");
        const std::optional<std::string> savedModelsDirEnv =
            prevModelsDirEnv ? std::optional<std::string>(prevModelsDirEnv) : std::nullopt;
        auto restoreModelsDirEnv = [&]() {
            if (savedModelsDirEnv) {
                setEnvVar("UPIX_MODELS_DIR", savedModelsDirEnv->c_str());
            } else {
                unsetEnvVar("UPIX_MODELS_DIR");
            }
        };

        // 23a. Startup isolation: installed default model triggers zero remote fetches,
        //      zero daemon probes, and zero host info loads.
        {
            const fs::path caseModelsDir = tmpRoot / "startup_isolated_models";
            fs::create_directories(caseModelsDir, ec);
            writeStubModelPair(caseModelsDir, upix::gui::Snapshot::kDefaultModel);
            setEnvVar("UPIX_MODELS_DIR", caseModelsDir.string().c_str());

            std::atomic<int> catalogCalls{0};
            std::atomic<int> remoteModelsCalls{0};
            std::atomic<int> daemonCalls{0};
            std::atomic<int> hostInfoCalls{0};

            upix::gui::AppState::TestHooks hooks;
            hooks.fetch_remote_catalog = [&](upix::ModelSource) {
                catalogCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::RemoteCatalogResult{};
            };
            hooks.fetch_remote_models = [&](upix::ModelSource, std::string&) {
                remoteModelsCalls.fetch_add(1, std::memory_order_acq_rel);
                return std::optional<std::vector<upix::RemoteModel>>{};
            };
            hooks.probe_daemon = [&](const std::string&) {
                daemonCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::ServeDaemonStatus{};
            };
            hooks.load_host_info = [&](int) {
                hostInfoCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::gui::AppState::HostInfoResult{};
            };

            const fs::path prefs = tmpRoot / "startup_isolated_prefs.json";
            upix::gui::AppState app(prefs.string(), hooks);

            waitUntil(app, [&]() { return app.snapshot().installed.size() == 1; });
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            app.pollEvents();

            CHECK(app.snapshot().installed[0].name == upix::gui::Snapshot::kDefaultModel);
            CHECK(catalogCalls.load(std::memory_order_acquire) == 0);
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 0);
            CHECK(daemonCalls.load(std::memory_order_acquire) == 0);
            CHECK(hostInfoCalls.load(std::memory_order_acquire) == 0);
        }

        // 23b. First-run startup with no installed models fetches remote catalog once
        //      and auto-downloads Snapshot::kDefaultModel reusing the fetched metadata.
        {
            const fs::path caseModelsDir = tmpRoot / "first_run_models";
            fs::create_directories(caseModelsDir, ec);
            setEnvVar("UPIX_MODELS_DIR", caseModelsDir.string().c_str());

            std::atomic<int> catalogCalls{0};
            std::atomic<int> remoteModelsCalls{0};
            std::atomic<int> downloadCalls{0};
            std::atomic<int> daemonCalls{0};
            std::atomic<int> hostInfoCalls{0};

            upix::gui::AppState::TestHooks hooks;
            hooks.fetch_remote_catalog = [&](upix::ModelSource) {
                catalogCalls.fetch_add(1, std::memory_order_acq_rel);
                upix::RemoteCatalogResult res;
                res.models.push_back(upix::RemoteModel{
                    upix::gui::Snapshot::kDefaultModel, 2, 1024, "abc123sha", "https://example.invalid/default.zip"});
                return res;
            };
            hooks.fetch_remote_models = [&](upix::ModelSource, std::string&) {
                remoteModelsCalls.fetch_add(1, std::memory_order_acq_rel);
                return std::optional<std::vector<upix::RemoteModel>>{};
            };
            hooks.download_model = [&](const upix::RemoteModel& m, const std::string& dir,
                                       const std::function<void(const upix::DownloadProgress&)>&,
                                       upix::ModelSource, const std::function<bool()>&) {
                downloadCalls.fetch_add(1, std::memory_order_acq_rel);
                CHECK(m.name == upix::gui::Snapshot::kDefaultModel);
                CHECK(m.sha256 == "abc123sha");
                writeStubModelPair(dir, m.name);
                return upix::ModelDownloadResult{true, false, "", "", ""};
            };
            hooks.probe_daemon = [&](const std::string&) {
                daemonCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::ServeDaemonStatus{};
            };
            hooks.load_host_info = [&](int) {
                hostInfoCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::gui::AppState::HostInfoResult{};
            };

            const fs::path prefs = tmpRoot / "first_run_prefs.json";
            upix::gui::AppState app(prefs.string(), hooks);

            waitUntil(app, [&]() {
                const auto s = app.snapshot();
                return s.downloading.empty() && s.installed.size() == 1;
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            app.pollEvents();

            CHECK(app.snapshot().installed[0].name == upix::gui::Snapshot::kDefaultModel);
            CHECK(catalogCalls.load(std::memory_order_acquire) == 1);
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 0);
            CHECK(downloadCalls.load(std::memory_order_acquire) == 1);
            CHECK(daemonCalls.load(std::memory_order_acquire) == 0);
            CHECK(hostInfoCalls.load(std::memory_order_acquire) == 0);
        }

        // 23c. Local model mutations (importModels, removeModel) refresh only local models
        //      with zero HTTPS requests.
        {
            const fs::path caseModelsDir = tmpRoot / "local_mutations_models";
            const fs::path importSrcDir = tmpRoot / "import_src";
            fs::create_directories(caseModelsDir, ec);
            fs::create_directories(importSrcDir, ec);
            writeStubModelPair(caseModelsDir, upix::gui::Snapshot::kDefaultModel);
            writeStubModelPair(importSrcDir, "AnimeSharp-x4");
            setEnvVar("UPIX_MODELS_DIR", caseModelsDir.string().c_str());

            std::atomic<int> catalogCalls{0};
            std::atomic<int> remoteModelsCalls{0};

            upix::gui::AppState::TestHooks hooks;
            hooks.fetch_remote_catalog = [&](upix::ModelSource) {
                catalogCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::RemoteCatalogResult{};
            };
            hooks.fetch_remote_models = [&](upix::ModelSource, std::string&) {
                remoteModelsCalls.fetch_add(1, std::memory_order_acq_rel);
                return std::optional<std::vector<upix::RemoteModel>>{};
            };

            const fs::path prefs = tmpRoot / "local_mutations_prefs.json";
            upix::gui::AppState app(prefs.string(), hooks);

            waitUntil(app, [&]() { return app.snapshot().installed.size() == 1; });

            app.importModels({(importSrcDir / "AnimeSharp-x4.param").string(),
                              (importSrcDir / "AnimeSharp-x4.bin").string()});
            waitUntil(app, [&]() { return app.snapshot().installed.size() == 2; });
            CHECK(catalogCalls.load(std::memory_order_acquire) == 0);
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 0);

            app.removeModel("AnimeSharp-x4");
            waitUntil(app, [&]() { return app.snapshot().installed.size() == 1; });
            CHECK(catalogCalls.load(std::memory_order_acquire) == 0);
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 0);

            // Removing the default model must also stay strictly local with zero HTTPS requests.
            app.removeModel(upix::gui::Snapshot::kDefaultModel);
            waitUntil(app, [&]() { return app.snapshot().installed.empty(); });
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            app.pollEvents();
            CHECK(catalogCalls.load(std::memory_order_acquire) == 0);
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 0);
        }

        // 23d. In-memory remote catalog cache reuse on download, fallback on missing sha256 or
        //      cache miss, deduplication of concurrent ensureRemoteModelsLoaded(), explicit
        //      refreshRemoteModels(), and cache invalidation on setModelSource().
        {
            const fs::path caseModelsDir = tmpRoot / "cache_reuse_models";
            fs::create_directories(caseModelsDir, ec);
            writeStubModelPair(caseModelsDir, upix::gui::Snapshot::kDefaultModel);
            setEnvVar("UPIX_MODELS_DIR", caseModelsDir.string().c_str());

            std::atomic<int> catalogCalls{0};
            std::atomic<int> remoteModelsCalls{0};
            std::atomic<int> downloadCalls{0};
            std::mutex dlMtx;
            std::string lastDownloadedSha;
            upix::ModelSource lastCatalogSource = upix::ModelSource::HfMirror;

            upix::gui::AppState::TestHooks hooks;
            hooks.fetch_remote_catalog = [&](upix::ModelSource src) {
                catalogCalls.fetch_add(1, std::memory_order_acq_rel);
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
                {
                    std::lock_guard<std::mutex> lk(dlMtx);
                    lastCatalogSource = src;
                }
                const std::string tag = std::string(upix::model_source_id(src));
                upix::RemoteCatalogResult res;
                res.models.push_back(upix::RemoteModel{
                    "UltraSharp-x4", 4, 2048, "sha-" + tag, "https://example.invalid/" + tag + "/ultra.zip"});
                res.models.push_back(upix::RemoteModel{
                    "MissingSha-x4", 4, 2048, "", "https://example.invalid/" + tag + "/missing-sha.zip"});
                return res;
            };
            hooks.fetch_remote_models = [&](upix::ModelSource src, std::string&) {
                remoteModelsCalls.fetch_add(1, std::memory_order_acq_rel);
                const std::string tag = std::string(upix::model_source_id(src));
                return std::optional<std::vector<upix::RemoteModel>>{std::vector<upix::RemoteModel>{
                    {"MissingSha-x4", 4, 2048, "fallback-sha-" + tag, "https://example.invalid/ms.zip"},
                    {"Uncached-x4", 4, 4096, "uncached-sha-" + tag, "https://example.invalid/uc.zip"},
                }};
            };
            hooks.download_model = [&](const upix::RemoteModel& m, const std::string& dir,
                                       const std::function<void(const upix::DownloadProgress&)>&,
                                       upix::ModelSource, const std::function<bool()>&) {
                downloadCalls.fetch_add(1, std::memory_order_acq_rel);
                {
                    std::lock_guard<std::mutex> lk(dlMtx);
                    lastDownloadedSha = m.sha256;
                }
                writeStubModelPair(dir, m.name);
                return upix::ModelDownloadResult{true, false, "", "", ""};
            };

            const fs::path prefs = tmpRoot / "cache_reuse_prefs.json";
            {
                std::ofstream out(prefs, std::ios::binary | std::ios::trunc);
                out << R"({"schema_version":2,"model_source":"hf"})";
            }
            upix::gui::AppState app(prefs.string(), hooks);

            waitUntil(app, [&]() { return app.snapshot().installed.size() == 1; });
            CHECK(catalogCalls.load(std::memory_order_acquire) == 0);

            // Rapid repeated ensureRemoteModelsLoaded() calls deduplicate into a single fetch.
            app.ensureRemoteModelsLoaded();
            app.ensureRemoteModelsLoaded();
            app.ensureRemoteModelsLoaded();
            waitUntil(app, [&]() { return app.snapshot().remote.size() == 2; });
            CHECK(catalogCalls.load(std::memory_order_acquire) == 1);

            // Subsequent ensureRemoteModelsLoaded() after load completes stays idempotent.
            app.ensureRemoteModelsLoaded();
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            app.pollEvents();
            CHECK(catalogCalls.load(std::memory_order_acquire) == 1);

            // Cache hit with valid sha256 reuses cached RemoteModel without calling fetch_remote_models().
            app.downloadModel("UltraSharp-x4");
            waitUntil(app, [&]() {
                const auto s = app.snapshot();
                return s.downloading.empty() && s.installed.size() == 2;
            });
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 0);
            CHECK(catalogCalls.load(std::memory_order_acquire) == 1);
            {
                std::lock_guard<std::mutex> lk(dlMtx);
                CHECK(lastDownloadedSha == "sha-hf");
            }

            // Cached entry with missing sha256 falls back to fetch_remote_models().
            app.downloadModel("MissingSha-x4");
            waitUntil(app, [&]() {
                const auto s = app.snapshot();
                return s.downloading.empty() && s.installed.size() == 3;
            });
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 1);
            {
                std::lock_guard<std::mutex> lk(dlMtx);
                CHECK(lastDownloadedSha == "fallback-sha-hf");
            }

            // Cache miss falls back to fetch_remote_models().
            app.downloadModel("Uncached-x4");
            waitUntil(app, [&]() {
                const auto s = app.snapshot();
                return s.downloading.empty() && s.installed.size() == 4;
            });
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 2);

            // Switching mirror source invalidates cache and triggers a fresh remote catalog fetch.
            const std::uint64_t seqBeforeSwitch = app.snapshot().models_seq;
            app.setModelSource("github");
            waitUntil(app, [&]() { return app.snapshot().models_seq > seqBeforeSwitch; });
            {
                std::lock_guard<std::mutex> lk(dlMtx);
                CHECK(catalogCalls.load(std::memory_order_acquire) == 2);
                CHECK(lastCatalogSource == upix::ModelSource::GitHub);
            }

            // Verify download reuses the newly cached github entry without calling fetch_remote_models().
            app.downloadModel("UltraSharp-x4");
            waitUntil(app, [&]() {
                return downloadCalls.load(std::memory_order_acquire) == 4 &&
                       app.snapshot().downloading.empty();
            });
            CHECK(remoteModelsCalls.load(std::memory_order_acquire) == 2);
            {
                std::lock_guard<std::mutex> lk(dlMtx);
                CHECK(lastDownloadedSha == "sha-github");
            }

            // Explicit refreshRemoteModels() forces a fresh remote fetch.
            app.refreshRemoteModels();
            waitUntil(app, [&]() { return catalogCalls.load(std::memory_order_acquire) == 3; });
        }

        // 23e. Lazy daemon probe & lazy host info load idempotency, plus UPIX_FAKE preservation.
        {
            const fs::path caseModelsDir = tmpRoot / "lazy_probes_models";
            fs::create_directories(caseModelsDir, ec);
            writeStubModelPair(caseModelsDir, upix::gui::Snapshot::kDefaultModel);
            setEnvVar("UPIX_MODELS_DIR", caseModelsDir.string().c_str());

            std::atomic<int> daemonCalls{0};
            std::atomic<int> hostInfoCalls{0};

            upix::gui::AppState::TestHooks hooks;
            hooks.probe_daemon = [&](const std::string&) {
                daemonCalls.fetch_add(1, std::memory_order_acq_rel);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                upix::ServeDaemonStatus st;
                st.running = true;
                st.pid = 4242;
                st.socket_missing = false;
                st.gpu_id = 0;
                return st;
            };
            hooks.load_host_info = [&](int) {
                hostInfoCalls.fetch_add(1, std::memory_order_acq_rel);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                upix::gui::AppState::HostInfoResult info;
                info.fingerprint = "TESTFP1234";
                info.ips = {"127.0.0.1"};
                info.trusted_devices = {{"Phone", "PHONEFP", false}};
                return info;
            };

            const fs::path prefs = tmpRoot / "lazy_probes_prefs.json";
            upix::gui::AppState app(prefs.string(), hooks);

            waitUntil(app, [&]() { return app.snapshot().installed.size() == 1; });
            CHECK(daemonCalls.load(std::memory_order_acquire) == 0);
            CHECK(hostInfoCalls.load(std::memory_order_acquire) == 0);

            // Repeated ensureDaemonStatusLoaded() probes exactly once.
            app.ensureDaemonStatusLoaded();
            app.ensureDaemonStatusLoaded();
            app.ensureDaemonStatusLoaded();
            waitUntil(app, [&]() { return app.snapshot().daemon.running && app.snapshot().daemon.pid == 4242; });
            CHECK(daemonCalls.load(std::memory_order_acquire) == 1);

            // Repeated ensureHostInfoLoaded() loads exactly once.
            app.ensureHostInfoLoaded();
            app.ensureHostInfoLoaded();
            app.ensureHostInfoLoaded();
            waitUntil(app, [&]() {
                const auto s = app.snapshot();
                return s.host.fingerprint == "TESTFP1234" && s.host.ips.size() == 1 &&
                       s.host.trusted_devices.size() == 1;
            });
            CHECK(hostInfoCalls.load(std::memory_order_acquire) == 1);

            // Fixture / UPIX_FAKE mode never invokes lazy probes or remote fetches.
            std::atomic<int> fakeCatalogCalls{0};
            std::atomic<int> fakeDaemonCalls{0};
            std::atomic<int> fakeHostCalls{0};
            upix::gui::AppState::TestHooks fakeHooks;
            fakeHooks.fetch_remote_catalog = [&](upix::ModelSource) {
                fakeCatalogCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::RemoteCatalogResult{};
            };
            fakeHooks.probe_daemon = [&](const std::string&) {
                fakeDaemonCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::ServeDaemonStatus{};
            };
            fakeHooks.load_host_info = [&](int) {
                fakeHostCalls.fetch_add(1, std::memory_order_acq_rel);
                return upix::gui::AppState::HostInfoResult{};
            };
            setEnvVar("UPIX_FAKE", "1");
            const fs::path fakePrefs = tmpRoot / "lazy_probes_fake_prefs.json";
            upix::gui::AppState fakeApp(fakePrefs.string(), fakeHooks);
            fakeApp.ensureRemoteModelsLoaded();
            fakeApp.refreshRemoteModels();
            fakeApp.ensureDaemonStatusLoaded();
            fakeApp.ensureHostInfoLoaded();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            fakeApp.pollEvents();
            CHECK(fakeCatalogCalls.load(std::memory_order_acquire) == 0);
            CHECK(fakeDaemonCalls.load(std::memory_order_acquire) == 0);
            CHECK(fakeHostCalls.load(std::memory_order_acquire) == 0);
            unsetEnvVar("UPIX_FAKE");
        }

        restoreModelsDirEnv();
    }

    fs::remove_all(tmpRoot, ec);
    std::println("test_app_state_jobs: PASS");
    return 0;
}
