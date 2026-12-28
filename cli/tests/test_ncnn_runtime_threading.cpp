// ncnn OpenMP blocktime and Android CPU powersave / thread-sizing contract.
//
// Android builds link LLVM libomp (simpleomp disabled), whose default 20 ms
// post-barrier spin-wait wastes power on mobile and whose default all-core CPU
// fallback straggles across heterogeneous big.LITTLE cores. These pure helpers
// resolve UPIX_OPENMP_BLOCKTIME, UPIX_CPU_POWERSAVE, and CPU num_threads before
// net_->load_param while leaving desktop EnginePool thread budgets untouched.
//
// Built as `test_ncnn_runtime_threading`.
#include "core/ncnn_engine_impl.hpp"

#include <cstdio>
#include <optional>

using upix::detail::resolve_cpu_num_threads;
using upix::detail::resolve_cpu_powersave;
using upix::detail::resolve_openmp_blocktime;

namespace {

int check_fail(const char* what, const char* file, int line) {
    std::fprintf(stderr, "FAIL: %s:%d: %s\n", file, line, what);
    return 1;
}

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            return check_fail(#cond, __FILE__, __LINE__);              \
        }                                                              \
    } while (0)

} // namespace

int main() {
    // ── 1. openmp_blocktime resolution ──────────────────────────────────────
    // Android defaults to 0 ms (immediate sleep after barrier).
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, nullptr) == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, "") == 0);
    // Desktop CPU also defaults to 0 ms (immediate sleep after barrier).
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, nullptr) == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, nullptr, /*is_gpu=*/false) == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "") == 0);
    // Valid diagnostic overrides win on both Android and desktop.
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, "0") == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, "20") == 20);
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, " 200 ") == 200);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "0") == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "5") == 5);
    // Negative or malformed values fall back to 0 ms on all platforms.
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, "-1") == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, "bogus") == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, "10ms") == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "-5") == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "bogus") == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "10ms") == 0);
    // GPU engines default to 0 ms across all platforms (including non-Android)
    // unless UPIX_OPENMP_BLOCKTIME explicitly overrides it.
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, nullptr, /*is_gpu=*/true) == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "", /*is_gpu=*/true) == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/true, 20, nullptr, /*is_gpu=*/true) == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "15", /*is_gpu=*/true) == 15);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "0", /*is_gpu=*/true) == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "-1", /*is_gpu=*/true) == 0);
    CHECK(resolve_openmp_blocktime(/*is_android=*/false, 20, "bogus", /*is_gpu=*/true) == 0);

    // ── 2. CPU powersave resolution ─────────────────────────────────────────
    // Android defaults to 2 (big cores); desktop leaves powersave unset.
    CHECK(resolve_cpu_powersave(/*is_android=*/true, nullptr) == std::optional<int>{2});
    CHECK(resolve_cpu_powersave(/*is_android=*/true, "") == std::optional<int>{2});
    CHECK(resolve_cpu_powersave(/*is_android=*/false, nullptr) == std::nullopt);
    CHECK(resolve_cpu_powersave(/*is_android=*/false, "") == std::nullopt);
    // Valid diagnostic overrides (0 = all, 1 = little, 2 = big).
    CHECK(resolve_cpu_powersave(/*is_android=*/true, "0") == std::optional<int>{0});
    CHECK(resolve_cpu_powersave(/*is_android=*/true, "1") == std::optional<int>{1});
    CHECK(resolve_cpu_powersave(/*is_android=*/true, "2") == std::optional<int>{2});
    CHECK(resolve_cpu_powersave(/*is_android=*/false, "2") == std::optional<int>{2});
    CHECK(resolve_cpu_powersave(/*is_android=*/false, "0") == std::optional<int>{0});
    // Out-of-range or malformed values fall back to the platform default.
    CHECK(resolve_cpu_powersave(/*is_android=*/true, "-1") == std::optional<int>{2});
    CHECK(resolve_cpu_powersave(/*is_android=*/true, "3") == std::optional<int>{2});
    CHECK(resolve_cpu_powersave(/*is_android=*/true, "bogus") == std::optional<int>{2});
    CHECK(resolve_cpu_powersave(/*is_android=*/true, "2x") == std::optional<int>{2});
    CHECK(resolve_cpu_powersave(/*is_android=*/false, "-1") == std::nullopt);
    CHECK(resolve_cpu_powersave(/*is_android=*/false, "3") == std::nullopt);
    CHECK(resolve_cpu_powersave(/*is_android=*/false, "bogus") == std::nullopt);

    // ── 3. CPU thread count resolution ──────────────────────────────────────
    // Explicit inference_threads (> 0, e.g. EnginePool) always wins.
    CHECK(resolve_cpu_num_threads(/*is_android=*/true, 3, 2, 4, 4, 8) == 3);
    CHECK(resolve_cpu_num_threads(/*is_android=*/false, 4, std::nullopt, 0, 0, 16) == 4);
    CHECK(resolve_cpu_num_threads(/*is_android=*/false, 2, 2, 4, 4, 16) == 2);
    // Android big-core mode (2) sizes to big_cpu_count when > 0.
    CHECK(resolve_cpu_num_threads(/*is_android=*/true, 0, 2, 4, 4, 8) == 4);
    // Falls back to default_threads when big_cpu_count <= 0.
    CHECK(resolve_cpu_num_threads(/*is_android=*/true, 0, 2, 0, 4, 8) == 8);
    // Android little-core override (1) sizes to little_cpu_count when > 0.
    CHECK(resolve_cpu_num_threads(/*is_android=*/true, 0, 1, 4, 4, 8) == 4);
    CHECK(resolve_cpu_num_threads(/*is_android=*/true, 0, 1, 4, 0, 8) == 8);
    // Android all-core override (0) preserves default_threads.
    CHECK(resolve_cpu_num_threads(/*is_android=*/true, 0, 0, 4, 4, 8) == 8);
    // Non-Android preserves default_threads when inference_threads == 0.
    CHECK(resolve_cpu_num_threads(/*is_android=*/false, 0, std::nullopt, 4, 4, 16) == 16);
    CHECK(resolve_cpu_num_threads(/*is_android=*/false, 0, 2, 4, 4, 16) == 16);

    std::puts("PASS: test_ncnn_runtime_threading");
    return 0;
}
