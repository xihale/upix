// GPU device-loss retry classification — pure decision functions.
//
// The in-process retry (batch_gpu.cpp / cmd_process.cpp) rebuilds the whole
// Vulkan stack and re-runs a failed file only when the failure carries the
// structured "transient GPU" marker set at the error's creation site (submit /
// fence-level failures and the empty-GPU-output device-lost signature), and
// never when the submit watchdog declared the submit thread abandoned
// (a stalled context pins the stack — retrying is pointless and unsafe, the
// engine must be leaked instead).
//
// These tests pin the decision table and the env parsing, so the retry layer
// never grows message-string sniffing:
//   - retryable  = transient_gpu && !submit_stalled
//   - leak        = submit_stalled (regardless of transient_gpu)
//   - plain codes (preflight OOM 230, decode 100, cancel 3, unmarked 210)
//     are NOT retryable — a genuine allocation OOM that survived the tile
//     ladder or an input/prepare problem will fail again after a rebuild.
//
// Env parsing mirrors GpuDeepIdlePolicy::idle_timeout_from_env style:
// unset/blank → default; garbage/negative → default with a warning;
// numeric values clamped; 0 = disabled where documented.
//
// Built as `test_gpu_retry_classifier`.
#include "core/engine.hpp"
#include "core/gpu_retry.hpp"
#include "core/tile_processor.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

void test_aggregate_init_compat() {
    // Existing two-argument aggregate construction must keep working with the
    // new classification bits defaulted off — every pipeline error site uses
    // this form.
    EngineError plain{210, "Vulkan submit failed (error -4)"};
    CHECK(plain.code == 210);
    CHECK(!plain.transient_gpu);
    CHECK(!plain.submit_stalled);

    TileProcessorError tplain{1, "GPU u8 tile processing failed: x"};
    CHECK(tplain.code == 1);
    CHECK(!tplain.transient_gpu);
    CHECK(!tplain.submit_stalled);

    // Four-field form sets the bits positionally.
    EngineError marked{214, "download failed", true, false};
    CHECK(marked.transient_gpu);
    CHECK(!marked.submit_stalled);
}

void test_empty_output_is_oom_and_transient() {
    // The empty (0x0x0) output blob is classified as OOM for the shrink
    // ladder AND marked transient for the retry layer: on NVIDIA, Xid-13
    // device loss surfaces as mid-run allocation refusals, so an empty output
    // that survives the whole tile ladder is the device-lost aftermath
    // signature — while a genuine OOM is normally healed by the ladder and
    // never escapes (and a preflight refusal carries no transient bit).
    auto empty = empty_gpu_output_error(0, 0, 0);
    CHECK(empty.has_value());
    CHECK(is_oom_error(*empty));
    CHECK(empty->transient_gpu);
    CHECK(is_retryable_gpu_failure(*empty));

    CHECK(!empty_gpu_output_error(64, 64, 3).has_value());
}

void test_retry_decision_table() {
    // Retryable: the observed device-lost aftermath signatures.
    CHECK(is_retryable_gpu_failure(EngineError{210, "Vulkan submit failed (error -4)", true, false}));
    CHECK(is_retryable_gpu_failure(EngineError{214, "Vulkan normalize+quantize/download failed (error -4)", true, false}));
    CHECK(is_retryable_gpu_failure(EngineError{204, "Vulkan clear failed (error -4)", true, false}));
    CHECK(is_retryable_gpu_failure(EngineError{212, "Vulkan u8 input upload failed (error -4)", true, false}));

    // NOT retryable: anything without the creation-site marker, even when the
    // code matches a transient site's code (the marker is structured on
    // purpose — no string or code-range sniffing).
    CHECK(!is_retryable_gpu_failure(EngineError{210, "Vulkan submit failed (error -4)"}));
    CHECK(!is_retryable_gpu_failure(EngineError{230, "insufficient GPU heap budget"}));
    CHECK(!is_retryable_gpu_failure(EngineError{100, "Batch input/output size mismatch"}));
    CHECK(!is_retryable_gpu_failure(EngineError{3, "Processing cancelled"}));
    CHECK(!is_retryable_gpu_failure(EngineError{kErrOutOfMemory, "out of host memory: need ~4096MB"}));

    // Stall wins over everything: a wedged submit thread pins the stack.
    CHECK(!is_retryable_gpu_failure(EngineError{215, "Vulkan submit stalled (watchdog)", false, true}));
    CHECK(!is_retryable_gpu_failure(EngineError{210, "Vulkan submit failed", true, true}));

    // TileProcessorError mirrors the same decision.
    CHECK(is_retryable_gpu_failure(TileProcessorError{1, "GPU u8 tile processing failed: x", true, false}));
    CHECK(!is_retryable_gpu_failure(TileProcessorError{1, "GPU u8 tile processing failed: x"}));
    CHECK(!is_retryable_gpu_failure(TileProcessorError{1, "Batch processing failed: out of host memory", false, false}));
    CHECK(!is_retryable_gpu_failure(TileProcessorError{1, "stalled", false, true}));
}

void test_leak_decision() {
    // The engine owner must leak (not destroy) engines on a stall: the
    // detached submit thread is pinned inside submit_and_wait on the old
    // context, so freeing any of its Vulkan objects is use-after-free.
    CHECK(is_stalled_gpu_failure(EngineError{215, "Vulkan submit stalled (watchdog) — GPU restart required", false, true}));
    CHECK(!is_stalled_gpu_failure(EngineError{210, "Vulkan submit failed (error -4)", true, false}));
    CHECK(!is_stalled_gpu_failure(EngineError{230, "out of GPU memory"}));

    CHECK(is_stalled_gpu_failure(TileProcessorError{1, "GPU u8 tile processing failed: stalled", false, true}));
    CHECK(!is_stalled_gpu_failure(TileProcessorError{1, "GPU u8 tile processing failed: x"}));
}

void reset_env() {
    unsetenv("UPIX_GPU_RETRY_MAX");
    unsetenv("UPIX_GPU_SUBMIT_WATCHDOG_SECS");
}

void test_retry_budget_env() {
    reset_env();
    CHECK(gpu_retry_budget_from_env() == 2);          // default

    setenv("UPIX_GPU_RETRY_MAX", "", 1);
    CHECK(gpu_retry_budget_from_env() == 2);          // blank → default

    setenv("UPIX_GPU_RETRY_MAX", "0", 1);
    CHECK(gpu_retry_budget_from_env() == 0);          // disabled (tests)

    setenv("UPIX_GPU_RETRY_MAX", "5", 1);
    CHECK(gpu_retry_budget_from_env() == 5);

    setenv("UPIX_GPU_RETRY_MAX", "99", 1);
    CHECK(gpu_retry_budget_from_env() == 5);          // clamped high

    setenv("UPIX_GPU_RETRY_MAX", "-1", 1);
    CHECK(gpu_retry_budget_from_env() == 2);          // negative → default

    setenv("UPIX_GPU_RETRY_MAX", "abc", 1);
    CHECK(gpu_retry_budget_from_env() == 2);          // garbage → default

    reset_env();
}

void test_watchdog_env() {
    reset_env();
    CHECK(gpu_submit_watchdog_from_env() == std::chrono::seconds{120});  // default

    setenv("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "", 1);
    CHECK(gpu_submit_watchdog_from_env() == std::chrono::seconds{120});  // blank → default

    setenv("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "0", 1);
    CHECK(gpu_submit_watchdog_from_env() == std::chrono::seconds{0});    // disabled (old behavior)

    setenv("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "1", 1);
    CHECK(gpu_submit_watchdog_from_env() == std::chrono::seconds{5});    // clamped to floor

    setenv("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "1s-wait", 1);
    CHECK(gpu_submit_watchdog_from_env() == std::chrono::seconds{120});  // garbage → default

    setenv("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "-7", 1);
    CHECK(gpu_submit_watchdog_from_env() == std::chrono::seconds{120});  // negative → default

    setenv("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "999999", 1);
    CHECK(gpu_submit_watchdog_from_env() == std::chrono::seconds{3600}); // clamped to ceiling

    reset_env();
}

} // namespace

int main() {
    test_aggregate_init_compat();
    test_empty_output_is_oom_and_transient();
    test_retry_decision_table();
    test_leak_decision();
    test_retry_budget_env();
    test_watchdog_env();
    std::printf("test_gpu_retry_classifier: all OK\n");
    return 0;
}
