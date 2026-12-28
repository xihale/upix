// Headless unit test for texture upload helpers:
//   1. Staging buffer sub-allocation offset alignment (optimalBufferCopyOffsetAlignment + 4-byte RGBA8).
//   2. OutputPathExistsCache steady-state cache hits, invalidation on job output changes,
//      active output path changes, and TTL expiry for external file removal/creation.
#include "app/texture_upload_helpers.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <vector>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::println(stderr, "CHECK failed ({}:{}): {}", __FILE__, __LINE__,    \
                         #expr);                                                    \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

int main() {
    using namespace upix::app;
    using namespace std::chrono_literals;

    // ---- 1. Staging offset alignment: must satisfy both optimalBufferCopyOffsetAlignment and 4-byte RGBA8.
    {
        CHECK(alignStagingOffset(0, 1) == 0);
        CHECK(alignStagingOffset(0, 256) == 0);
        // Zero / sub-4 device alignments still enforce 4-byte RGBA8 alignment.
        CHECK(alignStagingOffset(1, 0) == 4);
        CHECK(alignStagingOffset(1, 1) == 4);
        CHECK(alignStagingOffset(1, 2) == 4);
        CHECK(alignStagingOffset(4, 1) == 4);
        CHECK(alignStagingOffset(5, 2) == 8);
        // Standard power-of-two alignments (4, 16, 64, 256, 512).
        CHECK(alignStagingOffset(1, 16) == 16);
        CHECK(alignStagingOffset(16, 16) == 16);
        CHECK(alignStagingOffset(17, 16) == 32);
        CHECK(alignStagingOffset(65536, 256) == 65536);
        CHECK(alignStagingOffset(65537, 256) == 65792);
        CHECK(alignStagingOffset(100, 512) == 512);
        // Non-power-of-two device alignment (e.g. 6 or 12) must satisfy lcm(4, align).
        CHECK(alignStagingOffset(1, 6) == 12);
        CHECK(alignStagingOffset(12, 6) == 12);
        CHECK(alignStagingOffset(13, 6) == 24);
        CHECK(alignStagingOffset(1, 12) == 12);
        CHECK(alignStagingOffset(13, 12) == 24);
    }

    // ---- 2. OutputPathExistsCache: steady-state hit with zero extra probes.
    {
        OutputPathExistsCache cache;
        const auto t0 = std::chrono::steady_clock::time_point{1000ms};
        int probes = 0;
        bool diskState = true;
        auto probe = [&](const std::string&) {
            ++probes;
            return diskState;
        };

        std::vector<std::string> outputs = {"/tmp/out_1.png"};
        cache.syncOutputs(outputs, "/tmp/out_1.png");

        CHECK(cache.exists("/tmp/out_1.png", t0, probe, 500ms) == true);
        CHECK(probes == 1);

        // Repeated steady-state frames before TTL must hit cache without probing.
        for (int f = 1; f <= 30; ++f) {
            cache.syncOutputs(outputs, "/tmp/out_1.png");
            CHECK(cache.exists("/tmp/out_1.png", t0 + std::chrono::milliseconds(f * 10), probe, 500ms) == true);
        }
        CHECK(probes == 1);

        // Empty path never probes and returns false.
        CHECK(cache.exists("", t0 + 100ms, probe, 500ms) == false);
        CHECK(probes == 1);

        // ---- 3. TTL expiry detects external removal of output file.
        diskState = false;
        CHECK(cache.exists("/tmp/out_1.png", t0 + 499ms, probe, 500ms) == true);
        CHECK(probes == 1);
        CHECK(cache.exists("/tmp/out_1.png", t0 + 500ms, probe, 500ms) == false);
        CHECK(probes == 2);

        // ---- 4. Invalidation on snap.job.outputs change immediately detects new output.
        diskState = true;
        outputs.push_back("/tmp/out_2.png");
        cache.syncOutputs(outputs, "/tmp/out_1.png");
        CHECK(cache.exists("/tmp/out_1.png", t0 + 510ms, probe, 500ms) == true);
        CHECK(probes == 3);
        CHECK(cache.exists("/tmp/out_2.png", t0 + 510ms, probe, 500ms) == true);
        CHECK(probes == 4);

        // Replacing outputs.back() with same vector size also invalidates.
        outputs.back() = "/tmp/out_3.png";
        cache.syncOutputs(outputs, "/tmp/out_1.png");
        CHECK(cache.exists("/tmp/out_3.png", t0 + 520ms, probe, 500ms) == true);
        CHECK(probes == 5);

        // ---- 5. Changing active input output_path refreshes that path even if outputs unchanged.
        diskState = false;
        cache.syncOutputs(outputs, "/tmp/out_3.png");
        CHECK(cache.exists("/tmp/out_3.png", t0 + 530ms, probe, 500ms) == false);
        CHECK(probes == 6);

        // clear() drops all cached entries.
        cache.clear();
        diskState = true;
        CHECK(cache.exists("/tmp/out_3.png", t0 + 530ms, probe, 500ms) == true);
        CHECK(probes == 7);
    }

    // ---- 6. Real filesystem smoke test via default exists() overload.
    {
        namespace fs = std::filesystem;
        const fs::path tmpPath = fs::temp_directory_path() / "upix_test_output_cache_probe.tmp";
        std::error_code ec;
        fs::remove(tmpPath, ec);

        OutputPathExistsCache cache;
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(!cache.exists(tmpPath.string(), t0, 500ms));

        {
            std::ofstream ofs(tmpPath);
            ofs << "ok";
        }
        // Still cached false before expiry when outputs haven't changed.
        CHECK(!cache.exists(tmpPath.string(), t0 + 100ms, 500ms));
        // Updating outputs invalidates immediately and sees the new file.
        cache.syncOutputs({tmpPath.string()}, tmpPath.string());
        CHECK(cache.exists(tmpPath.string(), t0 + 100ms, 500ms));

        fs::remove(tmpPath, ec);
        // Expiry sees the removal.
        CHECK(!cache.exists(tmpPath.string(), t0 + 700ms, 500ms));
    }

    // ---- 7. shouldReleaseStagingSlot: small retained, oversized aged, pending uploads, and force-release.
    {
        static_assert(kStagingSlotRetainCapBytes == 1024ull * 1024ull);
        static_assert(kStagingIdleTrimDelay == 5000ms);

        // Zero-capacity slot never releases, even when forced.
        CHECK(!shouldReleaseStagingSlot(0, 0, 100, 4, false, false));
        CHECK(!shouldReleaseStagingSlot(0, 0, 100, 4, false, true));

        // Small retained slots (<= 1 MiB) stay warm unless forceRelease is true.
        CHECK(!shouldReleaseStagingSlot(256u * 1024u, 10, 100, 4, false, false));
        CHECK(!shouldReleaseStagingSlot(kStagingSlotRetainCapBytes, 10, 100, 4, false, false));
        CHECK(shouldReleaseStagingSlot(kStagingSlotRetainCapBytes, 10, 10, 4, false, true));

        // Oversized slots (> 1 MiB) wait until currentFrame >= lastUsedFrame + retireLagFrames.
        const uint64_t oversized = kStagingSlotRetainCapBytes + 1u;
        CHECK(!shouldReleaseStagingSlot(oversized, 10, 10, 4, false, false));
        CHECK(!shouldReleaseStagingSlot(oversized, 10, 13, 4, false, false));
        CHECK(shouldReleaseStagingSlot(oversized, 10, 14, 4, false, false));
        CHECK(shouldReleaseStagingSlot(oversized, 10, 50, 4, false, false));
        // Zero retire lag (after vkDeviceWaitIdle) releases oversized slots immediately.
        CHECK(shouldReleaseStagingSlot(oversized, 10, 10, 0, false, false));
        // Sentinel UINT64_MAX (never stamped) releases oversized slot safely without overflow.
        CHECK(shouldReleaseStagingSlot(oversized, UINT64_MAX, 5, 4, false, false));
        // Near-UINT64_MAX lastUsedFrame must not wrap around.
        CHECK(!shouldReleaseStagingSlot(oversized, UINT64_MAX - 1, UINT64_MAX, 4, false, false));
        // Out-of-order currentFrame < lastUsedFrame must not underflow.
        CHECK(!shouldReleaseStagingSlot(oversized, 20, 10, 4, false, false));

        // Pending uploads always block release, even when oversized, aged, or forced.
        CHECK(!shouldReleaseStagingSlot(oversized, 10, 100, 4, true, false));
        CHECK(!shouldReleaseStagingSlot(oversized, 10, 100, 0, true, true));
        CHECK(!shouldReleaseStagingSlot(256u * 1024u, 10, 100, 0, true, true));
    }

    // ---- 8. computeStagingTrimWaitMs: inactive, active, and elapsed states.
    {
        const auto t0 = std::chrono::steady_clock::time_point{10000ms};

        // Inactive when no oversized buffers or no upload timestamp recorded.
        CHECK(!computeStagingTrimWaitMs(false, t0, t0 + 1000ms).has_value());
        CHECK(!computeStagingTrimWaitMs(true, std::chrono::steady_clock::time_point{}, t0).has_value());

        // Active before delay elapses: returns remaining ms (rounded up to at least 1 ms).
        const auto fullWait = computeStagingTrimWaitMs(true, t0, t0);
        CHECK(fullWait.has_value() && *fullWait == 5000);

        const auto midWait = computeStagingTrimWaitMs(true, t0, t0 + 1500ms);
        CHECK(midWait.has_value() && *midWait == 3500);

        // Sub-millisecond remainder rounds up to 1 ms so the one-shot wait doesn't wake early.
        const auto subMsWait = computeStagingTrimWaitMs(true, t0, t0 + 4999ms + 500us);
        CHECK(subMsWait.has_value() && *subMsWait == 1);

        // Clock behind lastUploadAt clamps elapsed to 0 and waits full delay.
        const auto behindWait = computeStagingTrimWaitMs(true, t0, t0 - 250ms);
        CHECK(behindWait.has_value() && *behindWait == 5000);

        // Elapsed at or past delay returns 0.
        const auto exactWait = computeStagingTrimWaitMs(true, t0, t0 + 5000ms);
        CHECK(exactWait.has_value() && *exactWait == 0);

        const auto pastWait = computeStagingTrimWaitMs(true, t0, t0 + 9000ms);
        CHECK(pastWait.has_value() && *pastWait == 0);

        // Non-positive delay is immediately elapsed.
        const auto zeroDelay = computeStagingTrimWaitMs(true, t0, t0, 0ms);
        CHECK(zeroDelay.has_value() && *zeroDelay == 0);
    }

    std::println("test_texture_upload_helpers: PASS");
    return 0;
}
