// GPU blob allocator budget cap — engine working-set test.
//
// ncnn's VkBlobAllocator (device pool) never returns freed VRAM to the driver:
// blocks accumulate for the lifetime of the allocator, so a 12MP×4 run's
// inference working set grows to ~1.4GB of cache + live buffers. The engine
// caps that cache with a budgeted allocator (see share/core/ncnn_engine.cpp:
// detail::BudgetedVkBlobAllocator + seed_budgeted_blob_allocator), controlled
// by UPIX_GPU_BLOB_BUDGET_MB (0 = disable the cap, stock ncnn behavior).
//
// What this test checks:
//   1. budget resolution logic (pure): UPIX_GPU_BLOB_BUDGET_MB override wins,
//      0 disables, malformed input falls back to the default
//      min(heap_budget, 1024) MB with a 1024 MB floor for unknown heaps;
//   2. on a real Vulkan device (SKIP loudly when absent): the budgeted
//      allocator keeps its bound-block total at or under the budget once the
//      working set drops below it, succeeds on live allocations beyond the
//      budget (soft cap — inference must never fail just because the cache
//      cap is tight), reuses freed blocks (no perf cliff), and releases
//      everything on clear().
//
// Built as `test_gpu_blob_budget`.
#include "core/ncnn_engine_impl.hpp"

#include <gpu.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using upix::detail::BudgetedVkBlobAllocator;
using upix::detail::gpu_blob_budget_from;

namespace {

constexpr size_t kMB = 1024ull * 1024ull;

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

int skip(const char* reason) {
    std::printf("SKIP: %s\n", reason);
    return 0;
}

} // namespace

int main() {
    // ── 1. Budget resolution (pure logic, no GPU required) ──────────────────
    // Default: min(heap_budget, 1024) MB.
    CHECK(gpu_blob_budget_from(4604, nullptr) == 1024 * kMB);
    CHECK(gpu_blob_budget_from(8192, nullptr) == 1024 * kMB);
    CHECK(gpu_blob_budget_from(700, nullptr) == 700 * kMB);
    CHECK(gpu_blob_budget_from(1600, nullptr) == 1024 * kMB);
    // Unknown heap (query failed, e.g. no VK_EXT_memory_budget): 1024 MB floor.
    CHECK(gpu_blob_budget_from(0, nullptr) == 1024 * kMB);
    // Environment override wins, including budgets above the heap.
    CHECK(gpu_blob_budget_from(4604, "256") == 256 * kMB);
    CHECK(gpu_blob_budget_from(700, "2048") == 2048 * kMB);
    CHECK(gpu_blob_budget_from(4604, "0") == 0); // 0 = disable the cap
    // Malformed / negative values fall back to the default.
    CHECK(gpu_blob_budget_from(4604, "") == 1024 * kMB);
    CHECK(gpu_blob_budget_from(4604, "bogus") == 1024 * kMB);
    CHECK(gpu_blob_budget_from(4604, "-7") == 1024 * kMB);

    // ── 2. Allocator cap on a real device ───────────────────────────────────
    ncnn::create_gpu_instance();
    if (ncnn::get_gpu_count() == 0) {
        return skip("no Vulkan device present");
    }
    ncnn::VulkanDevice* dev = ncnn::get_gpu_device(0);
    if (dev == nullptr) {
        return skip("Vulkan device unavailable");
    }

    const size_t budget = 64 * kMB;
    const size_t tile16 = 16 * kMB;
    BudgetedVkBlobAllocator alloc(dev, budget);
    CHECK(alloc.budget_bytes() == budget);
    CHECK(alloc.bound_bytes() == 0);

    // Phase A — live working set beyond the budget: the cap must never fail
    // or refuse an allocation (it only limits the *cache*, at safe points).
    std::vector<ncnn::VkBufferMemory*> live;
    for (int i = 0; i < 8; ++i) {
        ncnn::VkBufferMemory* p = alloc.fastMalloc(tile16);
        if (p == nullptr) {
            return check_fail("live allocation beyond budget failed", __FILE__, __LINE__);
        }
        live.push_back(p);
    }
    CHECK(alloc.bound_bytes() == 8 * tile16);

    // Phase B — mid-pass frees: ranges return to the cache but the memory
    // MUST stay bound (ncnn has no command-lifetime tracking for buffers, so
    // freeing here could pull memory out from under pending submits).
    for (ncnn::VkBufferMemory* p : live) alloc.fastFree(p);
    live.clear();
    CHECK(alloc.bound_bytes() == 8 * tile16);

    // Phase C — the cap, at the quiescent point (what VkAllocGuard's dtor
    // calls): trim_to_budget() releases fully-free blocks until the bound
    // total is at or under the budget. A stock VkBlobAllocator would hold
    // all 128 MB forever.
    alloc.trim_to_budget();
    if (alloc.bound_bytes() > budget) {
        std::fprintf(stderr,
                     "FAIL: bound bytes %zu exceed budget %zu after quiescent trim\n",
                     alloc.bound_bytes(), budget);
        return 1;
    }

    // Phase D — allocation after a trim succeeds; anything newly bound is a
    // live request, not cache growth.
    ncnn::VkBufferMemory* big = alloc.fastMalloc(20 * kMB);
    if (big == nullptr) {
        return check_fail("post-trim allocation failed", __FILE__, __LINE__);
    }
    if (alloc.bound_bytes() > budget + 20 * kMB) {
        std::fprintf(stderr,
                     "FAIL: bound bytes %zu exceed budget %zu + live 20 MB\n",
                     alloc.bound_bytes(), budget);
        return 1;
    }
    alloc.fastFree(big);
    alloc.trim_to_budget();
    CHECK(alloc.bound_bytes() <= budget);

    // Phase E — freed blocks are reused (no perf cliff from the cap).
    ncnn::VkBufferMemory* r1 = alloc.fastMalloc(tile16);
    if (r1 == nullptr) {
        return check_fail("reuse allocation failed", __FILE__, __LINE__);
    }
    const VkBuffer reused_buffer = r1->buffer;
    alloc.fastFree(r1);
    ncnn::VkBufferMemory* r2 = alloc.fastMalloc(tile16);
    if (r2 == nullptr) {
        return check_fail("reuse allocation (2) failed", __FILE__, __LINE__);
    }
    CHECK(r2->buffer == reused_buffer);
    alloc.fastFree(r2);

    // Phase F — image path stays functional and participates in the cap.
    ncnn::VkImageMemory* img = alloc.fastMalloc(64, 64, 4, 4, 4);
    if (img == nullptr) {
        return skip("device refuses storage-image allocation (fine; image path unused)");
    }
    CHECK(alloc.bound_image_bytes() > 0);
    const size_t image_bound = alloc.bound_image_bytes();
    alloc.fastFree(img);
    img = alloc.fastMalloc(64, 64, 4, 4, 4);
    CHECK(img != nullptr);
    CHECK(alloc.bound_image_bytes() == image_bound); // reused, not re-bound
    alloc.fastFree(img);

    // Phase G — clear() releases every block back to the driver.
    alloc.clear();
    CHECK(alloc.bound_bytes() == 0);
    CHECK(alloc.bound_image_bytes() == 0);

    std::printf("test_gpu_blob_budget: all OK (budget=%zuMB, final bound=%zu+%zu bytes)\n",
                budget / kMB, alloc.bound_bytes(), alloc.bound_image_bytes());
    return 0;
}
