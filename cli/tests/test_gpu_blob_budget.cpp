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
//      0 disables, malformed input falls back to the VRAM-proportional default
//      (50% of heap_budget_mb clamped to [256, 4096] MB, never exceeding
//      heap_budget_mb, with a 1024 MB fallback for unknown heaps);
//   2. on a real Vulkan device (SKIP loudly when absent): the budgeted
//      allocator keeps its bound-block total at or under the budget once the
//      working set drops below it, succeeds on live allocations beyond the
//      budget (soft cap — inference must never fail just because the cache
//      cap is tight), reuses freed blocks (no perf cliff), protects active
//      passes, enforces fair per-queue share + hysteresis across queues, and
//      releases everything on clear().
//
// Built as `test_gpu_blob_budget`.
#include "core/ncnn_engine_impl.hpp"
#include "core/ncnn_gpu_pipeline_internal.hpp"
#include "core/vulkan_shaders.hpp"

#include <gpu.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <print>
#include <thread>
#include <vector>

using upix::detail::begin_budgeted_blob_pass;
using upix::detail::BudgetedVkBlobAllocator;
using upix::detail::coalesce_free_range;
using upix::detail::compute_float_tile_staging_bytes;
using upix::detail::end_budgeted_blob_pass;
using upix::detail::gpu_blob_budget_from;
using upix::detail::gpu_staging_retention_budget_from;
using upix::detail::is_budgeted_blob_allocator;
using upix::detail::is_budgeted_blob_allocator_within_high_watermark;
using upix::detail::register_budgeted_blob_allocator;
using upix::detail::seed_budgeted_blob_allocator;
using upix::detail::trim_budgeted_blob_allocator;
using upix::detail::U8QueueStagingBudget;
using upix::detail::unregister_budgeted_blob_allocator;
using upix::detail::VkAllocGuard;

namespace {

constexpr size_t kMB = 1024ull * 1024ull;

int check_fail(const char* what, const char* file, int line) {
    std::println(stderr, "FAIL: {}:{}: {}", file, line, what);
    return 1;
}

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            return check_fail(#cond, __FILE__, __LINE__);              \
        }                                                              \
    } while (0)

int skip(const char* reason) {
    std::println("SKIP: {}", reason);
    return 0;
}

} // namespace

int main() {
    // ── 1. Budget resolution (pure logic, no GPU required) ──────────────────
    CHECK(is_budgeted_blob_allocator_within_high_watermark(nullptr));
    // Default: 50% of heap_budget_mb clamped to [256, 4096] MB, never
    // exceeding heap_budget_mb.
    CHECK(gpu_blob_budget_from(128, nullptr) == 128 * kMB);
    CHECK(gpu_blob_budget_from(256, nullptr) == 256 * kMB);
    CHECK(gpu_blob_budget_from(400, nullptr) == 256 * kMB);
    CHECK(gpu_blob_budget_from(512, nullptr) == 256 * kMB);
    CHECK(gpu_blob_budget_from(700, nullptr) == 350 * kMB);
    CHECK(gpu_blob_budget_from(1024, nullptr) == 512 * kMB);
    CHECK(gpu_blob_budget_from(1600, nullptr) == 800 * kMB);
    CHECK(gpu_blob_budget_from(2048, nullptr) == 1024 * kMB);
    CHECK(gpu_blob_budget_from(4604, nullptr) == 2302 * kMB);
    CHECK(gpu_blob_budget_from(8192, nullptr) == 4096 * kMB);
    CHECK(gpu_blob_budget_from(16384, nullptr) == 4096 * kMB);
    // Unknown heap (query failed, e.g. no VK_EXT_memory_budget): 1024 MB fallback.
    CHECK(gpu_blob_budget_from(0, nullptr) == 1024 * kMB);
    // Environment override wins, including budgets above the heap.
    CHECK(gpu_blob_budget_from(4604, "256") == 256 * kMB);
    CHECK(gpu_blob_budget_from(700, "2048") == 2048 * kMB);
    CHECK(gpu_blob_budget_from(4604, "0") == 0); // 0 = disable the cap
    // Malformed / negative values fall back to the VRAM-proportional default.
    CHECK(gpu_blob_budget_from(4604, "") == 2302 * kMB);
    CHECK(gpu_blob_budget_from(4604, "bogus") == 2302 * kMB);
    CHECK(gpu_blob_budget_from(4604, "-7") == 2302 * kMB);
    CHECK(gpu_blob_budget_from(8192, "bogus") == 4096 * kMB);
    CHECK(gpu_blob_budget_from(0, "-1") == 1024 * kMB);

    // ── 1b. Free-range coalescing (pure logic, no GPU required) ─────────────
    {
        using RangeVec = std::vector<std::pair<size_t, size_t>>;

        // Zero-capacity insert is a no-op.
        RangeVec empty_ranges;
        CHECK(coalesce_free_range(empty_ranges, 64, 0) == 0);
        CHECK(empty_ranges.empty());

        // Tail-insert when offset > existing ranges and non-adjacent.
        RangeVec ranges = {{64, 32}};
        CHECK(coalesce_free_range(ranges, 256, 64) == 64);
        CHECK((ranges == RangeVec{{64, 32}, {256, 64}}));

        // Head-insert when offset == 0 and non-adjacent.
        CHECK(coalesce_free_range(ranges, 0, 32) == 32);
        CHECK((ranges == RangeVec{{0, 32}, {64, 32}, {256, 64}}));

        // Middle-insert keeps ranges sorted by offset.
        CHECK(coalesce_free_range(ranges, 144, 16) == 16);
        CHECK((ranges == RangeVec{{0, 32}, {64, 32}, {144, 16}, {256, 64}}));

        // Left-merge extends the adjacent left range in place.
        CHECK(coalesce_free_range(ranges, 96, 32) == 64);
        CHECK((ranges == RangeVec{{0, 32}, {64, 64}, {144, 16}, {256, 64}}));

        // Right-merge shifts and extends the adjacent right range in place.
        CHECK(coalesce_free_range(ranges, 192, 64) == 128);
        CHECK((ranges == RangeVec{{0, 32}, {64, 64}, {144, 16}, {192, 128}}));

        // Both-side merge bridges left and right into left and erases right.
        CHECK(coalesce_free_range(ranges, 32, 32) == 128);
        CHECK((ranges == RangeVec{{0, 128}, {144, 16}, {192, 128}}));

        // Bridge remaining gaps into a single contiguous range.
        CHECK(coalesce_free_range(ranges, 128, 16) == 160);
        CHECK(coalesce_free_range(ranges, 160, 32) == 320);
        CHECK((ranges == RangeVec{{0, 320}}));
    }
    // Staging retention budget resolution (pure logic, no GPU required).
    CHECK(gpu_staging_retention_budget_from(nullptr) == 32 * kMB);
    CHECK(gpu_staging_retention_budget_from("64") == 64 * kMB);
    CHECK(gpu_staging_retention_budget_from("0") == 0);
    CHECK(gpu_staging_retention_budget_from("") == 32 * kMB);
    CHECK(gpu_staging_retention_budget_from("bogus") == 32 * kMB);
    CHECK(gpu_staging_retention_budget_from("-4") == 32 * kMB);

    // Separate input-upload vs per-band slot staging byte accounting (pure logic).
    {
        // U8 queue: whole-image input > 32 MB (e.g. 4000x3000x3 + 1 byte for alignment check)
        // while per-band output is small (e.g. 6 MB).
        U8QueueStagingBudget u8_budget;
        u8_budget.add_task(36 * kMB + 1, (6 * kMB) / 4);
        CHECK(u8_budget.input_staging_bytes == 36 * kMB + 4);
        CHECK(u8_budget.slot_staging_bytes == 6 * kMB);
        u8_budget.add_task(10 * kMB + 2, (4 * kMB) / 4);
        CHECK(u8_budget.input_staging_bytes == 46 * kMB + 8);
        CHECK(u8_budget.slot_staging_bytes == 10 * kMB);

        // Float tile pipeline with GPU crop: vk_ctx accounts for whole-image float input,
        // slot_vk_ctx[0..1] account only for per-band float output.
        const auto float_gpu_crop = compute_float_tile_staging_bytes(
            /*use_gpu_crop=*/true, /*in_total_full=*/12 * kMB, /*band_acc_elems=*/2 * kMB);
        CHECK(float_gpu_crop.main_ctx_bytes == 48 * kMB);
        CHECK(float_gpu_crop.slot_ctx_bytes == 8 * kMB);

        // Float tile pipeline without GPU crop: slot_vk_ctx is unused, vk_ctx tracks band output.
        const auto float_cpu_crop = compute_float_tile_staging_bytes(
            /*use_gpu_crop=*/false, /*in_total_full=*/12 * kMB, /*band_acc_elems=*/2 * kMB);
        CHECK(float_cpu_crop.main_ctx_bytes == 8 * kMB);
        CHECK(float_cpu_crop.slot_ctx_bytes == 0);
    }

    // ── 2. Allocator cap on a real device ───────────────────────────────────
    // macOS hosted runners segfault inside MoltenVK's create_gpu_instance —
    // the same crash NCNNEngineImpl::initialize dodges via UPIX_FORCE_CPU.
    // Honor the escape hatch here so CI hosts skip the real-device section.
    if (const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
        force_cpu != nullptr && force_cpu[0] != '\0' &&
        !(force_cpu[0] == '0' && force_cpu[1] == '\0')) {
        return skip("UPIX_FORCE_CPU set; skipping real-device sections");
    }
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
    size_t final_bound_bytes = 0;
    size_t final_bound_image_bytes = 0;
    {
        BudgetedVkBlobAllocator alloc(dev, budget);
        CHECK(alloc.budget_bytes() == budget);
        CHECK(alloc.bound_bytes() == 0);

        // Phase A — live working set beyond the budget: the cap must never fail
        // or refuse an allocation (it only limits the *cache*, at safe points).
        register_budgeted_blob_allocator(&alloc);
        CHECK(is_budgeted_blob_allocator_within_high_watermark(&alloc));
        std::vector<ncnn::VkBufferMemory*> live;
        for (int i = 0; i < 8; ++i) {
            ncnn::VkBufferMemory* p = alloc.fastMalloc(tile16);
            if (p == nullptr) {
                return check_fail("live allocation beyond budget failed", __FILE__, __LINE__);
            }
            live.push_back(p);
        }
        CHECK(alloc.bound_bytes() == 8 * tile16);
        // 128 MB > 64 MB budget + 8 MB hysteresis -> above high watermark.
        CHECK(!is_budgeted_blob_allocator_within_high_watermark(&alloc));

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
            std::println(stderr,
                         "FAIL: bound bytes {} exceed budget {} after quiescent trim",
                         alloc.bound_bytes(), budget);
            return 1;
        }
        CHECK(is_budgeted_blob_allocator_within_high_watermark(&alloc));
        unregister_budgeted_blob_allocator(&alloc);

        // Phase D — allocation after a trim succeeds; anything newly bound is a
        // live request, not cache growth.
        ncnn::VkBufferMemory* big = alloc.fastMalloc(20 * kMB);
        if (big == nullptr) {
            return check_fail("post-trim allocation failed", __FILE__, __LINE__);
        }
        if (alloc.bound_bytes() > budget + 20 * kMB) {
            std::println(stderr,
                         "FAIL: bound bytes {} exceed budget {} + live 20 MB",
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
        final_bound_bytes = alloc.bound_bytes();
        final_bound_image_bytes = alloc.bound_image_bytes();
    }

    // ── 2b. max_free_range, header reuse, wild frees, and LRU eviction ───────
    {
        // max_free_range skipping and coalescing restoration: carve a 16 MB
        // block into four 4 MB slices, free the 1st and 3rd slices (leaving
        // max_free_range == 4 MB). An 8 MB request must skip the fragmented
        // block and bind a second block; freeing the 2nd slice coalesces a
        // 12 MB range so a subsequent 8 MB request fits in the first block.
        BudgetedVkBlobAllocator alloc(dev, 32 * kMB);
        const size_t slice4 = 4 * kMB;
        ncnn::VkBufferMemory* s0 = alloc.fastMalloc(slice4);
        ncnn::VkBufferMemory* s1 = alloc.fastMalloc(slice4);
        ncnn::VkBufferMemory* s2 = alloc.fastMalloc(slice4);
        ncnn::VkBufferMemory* s3 = alloc.fastMalloc(slice4);
        CHECK(s0 != nullptr && s1 != nullptr && s2 != nullptr && s3 != nullptr);
        const VkBuffer first_block_buf = s0->buffer;
        CHECK(s1->buffer == first_block_buf && s2->buffer == first_block_buf && s3->buffer == first_block_buf);
        CHECK(alloc.bound_bytes() == tile16);

        alloc.fastFree(s0);
        alloc.fastFree(s2);

        // Header pooling: the next fastMalloc reuses the most recently freed
        // VkBufferMemory header from the bounded freelist.
        ncnn::VkBufferMemory* reused_hdr = alloc.fastMalloc(slice4);
        CHECK(reused_hdr != nullptr);
        CHECK(reused_hdr == s2);
        CHECK(reused_hdr->buffer == first_block_buf);
        alloc.fastFree(reused_hdr);

        // Fragmented first block has 8 MB total free across two 4 MB holes
        // (max_free_range == 4 MB), so an 8 MB request must bind a new block.
        ncnn::VkBufferMemory* big8 = alloc.fastMalloc(8 * kMB);
        CHECK(big8 != nullptr);
        CHECK(big8->buffer != first_block_buf);
        CHECK(alloc.bound_bytes() == 2 * tile16);
        alloc.fastFree(big8);

        // Free s1 so [0, 12 MB) coalesces in the first block, updating
        // max_free_range to 12 MB; a new 8 MB request now fits in block 0.
        alloc.fastFree(s1);
        ncnn::VkBufferMemory* big8_reused = alloc.fastMalloc(8 * kMB);
        CHECK(big8_reused != nullptr);
        CHECK(big8_reused->buffer == first_block_buf);
        alloc.fastFree(big8_reused);
        alloc.fastFree(s3);
        alloc.clear();
    }

    {
        // Wild buffer frees: unknown VkBuffer and mismatched VkDeviceMemory
        // must be deleted directly without corrupting block state or entering
        // the header pool.
        BudgetedVkBlobAllocator alloc(dev, 32 * kMB);
        ncnn::VkBufferMemory* live = alloc.fastMalloc(tile16);
        CHECK(live != nullptr);

        auto* foreign_unknown = new ncnn::VkBufferMemory{};
        foreign_unknown->buffer = VK_NULL_HANDLE;
        foreign_unknown->memory = VK_NULL_HANDLE;
        foreign_unknown->capacity = tile16;
        alloc.fastFree(foreign_unknown);

        auto* foreign_mismatch = new ncnn::VkBufferMemory{};
        foreign_mismatch->buffer = live->buffer;
        foreign_mismatch->memory = VK_NULL_HANDLE; // wrong memory handle
        foreign_mismatch->capacity = tile16;
        alloc.fastFree(foreign_mismatch);

        // Pool must still be empty (neither wild pointer was pooled), and
        // live's block must still be marked occupied so a new 16 MB request
        // binds a second block.
        ncnn::VkBufferMemory* second = alloc.fastMalloc(tile16);
        CHECK(second != nullptr);
        CHECK(second->buffer != live->buffer);
        CHECK(alloc.bound_bytes() == 2 * tile16);

        alloc.fastFree(second);
        alloc.fastFree(live);
        alloc.clear();
    }

    {
        // LRU eviction & swap-and-pop handle-index consistency:
        // Bind 3 x 16 MB blocks (A, B, C) under a 32 MB budget. Free all 3,
        // then re-touch A so generation order is B < C < A. trim_to_budget()
        // must evict B (the LRU block) and keep A and C.
        BudgetedVkBlobAllocator alloc(dev, 32 * kMB);
        ncnn::VkBufferMemory* a = alloc.fastMalloc(tile16);
        ncnn::VkBufferMemory* b = alloc.fastMalloc(tile16);
        ncnn::VkBufferMemory* c = alloc.fastMalloc(tile16);
        CHECK(a != nullptr && b != nullptr && c != nullptr);
        const VkBuffer buf_a = a->buffer;
        const VkBuffer buf_b = b->buffer;
        const VkBuffer buf_c = c->buffer;
        CHECK(buf_a != buf_b && buf_b != buf_c && buf_a != buf_c);
        CHECK(alloc.bound_bytes() == 3 * tile16);

        alloc.fastFree(a);
        alloc.fastFree(b);
        alloc.fastFree(c);

        // Re-touch A (first block in buffer_blocks_) to bump its generation
        // above B and C.
        ncnn::VkBufferMemory* touch_a = alloc.fastMalloc(tile16);
        CHECK(touch_a != nullptr);
        CHECK(touch_a->buffer == buf_a);
        alloc.fastFree(touch_a);

        // Evict one block to reach the 32 MB budget: B (index 1) must be
        // evicted and C (index 2) swapped into slot 1.
        alloc.trim_to_budget();
        CHECK(alloc.bound_bytes() == 2 * tile16);

        // Re-allocate both surviving blocks to verify A and C survived (not B)
        // and that swap-and-pop kept buffer_block_index_ valid for C on free.
        ncnn::VkBufferMemory* s1 = alloc.fastMalloc(tile16);
        ncnn::VkBufferMemory* s2 = alloc.fastMalloc(tile16);
        CHECK(s1 != nullptr && s2 != nullptr);
        CHECK(alloc.bound_bytes() == 2 * tile16);
        const bool kept_a_and_c =
            (s1->buffer == buf_a && s2->buffer == buf_c) || (s1->buffer == buf_c && s2->buffer == buf_a);
        CHECK(kept_a_and_c);
        CHECK(s1->buffer != buf_b && s2->buffer != buf_b);

        // Free both surviving blocks and re-allocate once more: if C's index
        // map entry had gone stale during swap-and-pop, fastFree(C) would have
        // logged a wild free and leaked C's capacity, forcing a 3rd block.
        alloc.fastFree(s1);
        alloc.fastFree(s2);
        ncnn::VkBufferMemory* v1 = alloc.fastMalloc(tile16);
        ncnn::VkBufferMemory* v2 = alloc.fastMalloc(tile16);
        CHECK(v1 != nullptr && v2 != nullptr);
        CHECK(alloc.bound_bytes() == 2 * tile16);
        alloc.fastFree(v1);
        alloc.fastFree(v2);
        alloc.clear();
    }

    // ── 3. Shared global cache cap + active-pass guard across queues ─────────
    {
        struct ScopedReg {
            BudgetedVkBlobAllocator* a;
            explicit ScopedReg(BudgetedVkBlobAllocator* ptr) : a(ptr) {
                register_budgeted_blob_allocator(a);
            }
            ~ScopedReg() { unregister_budgeted_blob_allocator(a); }
        };

        auto alloc_and_free_blocks = [&](BudgetedVkBlobAllocator& a, int count) {
            std::vector<ncnn::VkBufferMemory*> ptrs;
            ptrs.reserve(static_cast<size_t>(count));
            for (int i = 0; i < count; ++i) {
                ncnn::VkBufferMemory* p = a.fastMalloc(tile16);
                if (p == nullptr) return false;
                ptrs.push_back(p);
            }
            for (ncnn::VkBufferMemory* p : ptrs) {
                a.fastFree(p);
            }
            return true;
        };

        BudgetedVkBlobAllocator q0(dev, budget);
        BudgetedVkBlobAllocator q1(dev, budget);
        BudgetedVkBlobAllocator q2(dev, budget);
        ScopedReg reg0(&q0);
        ScopedReg reg1(&q1);
        ScopedReg reg2(&q2);

        // 3a. Other idle queue evicted BEFORE trimming the finishing queue
        // below its own cap.
        CHECK(alloc_and_free_blocks(q0, 3)); // 48 MB <= 64 MB
        CHECK(alloc_and_free_blocks(q1, 3)); // 48 MB <= 64 MB; total = 96 MB > 64 MB
        begin_budgeted_blob_pass(&q1);
        CHECK(q1.active_passes() == 1);
        end_budgeted_blob_pass(&q1);
        CHECK(q1.active_passes() == 0);
        trim_budgeted_blob_allocator(&q1);

        CHECK(q0.bound_bytes() + q1.bound_bytes() <= budget);
        CHECK(q1.bound_bytes() == 3 * tile16); // q1 kept warm; q0 took the eviction
        CHECK(q0.bound_bytes() <= 1 * tile16);

        q0.clear();
        q1.clear();

        // 3b. Active-pass protection + fair-share floor: q0 holds an active pass
        // with fully-free blocks mid-pass; q1 finishes and trims. q0 MUST NOT be
        // evicted, and q1 stops Phase 3 self-eviction at its fair share (32 MB)
        // instead of draining below fair_share. Once q0 finishes and trims,
        // combined idle bytes converge to <= budget.
        begin_budgeted_blob_pass(&q0);
        CHECK(alloc_and_free_blocks(q0, 3)); // 48 MB, still in active pass!
        begin_budgeted_blob_pass(&q1);
        CHECK(alloc_and_free_blocks(q1, 3)); // 48 MB; combined = 96 MB > 64 + 8 MB
        end_budgeted_blob_pass(&q1);
        trim_budgeted_blob_allocator(&q1);

        CHECK(q0.bound_bytes() == 3 * tile16); // untouched while active
        CHECK(q1.bound_bytes() == 2 * tile16); // trimmed to fair_share (32 MB), not drained

        end_budgeted_blob_pass(&q0);
        trim_budgeted_blob_allocator(&q0);
        CHECK(q0.bound_bytes() + q1.bound_bytes() <= budget);

        q0.clear();
        q1.clear();

        // 3b-2. Active sibling holds > budget while finishing sibling is already
        // at fair_share: finishing sibling suffers zero evictions while sibling
        // is active, then idle bytes converge once the sibling completes.
        begin_budgeted_blob_pass(&q0);
        CHECK(alloc_and_free_blocks(q0, 4)); // 64 MB active
        begin_budgeted_blob_pass(&q1);
        CHECK(alloc_and_free_blocks(q1, 2)); // 32 MB == fair_share; combined = 96 MB
        end_budgeted_blob_pass(&q1);
        trim_budgeted_blob_allocator(&q1);

        CHECK(q0.bound_bytes() == 4 * tile16); // untouched while active
        CHECK(q1.bound_bytes() == 2 * tile16); // fair_share retained with zero evictions

        end_budgeted_blob_pass(&q0);
        trim_budgeted_blob_allocator(&q0);
        CHECK(q0.bound_bytes() + q1.bound_bytes() <= budget);

        q0.clear();
        q1.clear();

        // 3c. Mix of active queue (q0), idle other queue (q1), and finishing
        // queue (q2): q0 protected, q1 evicted first, then q2 trimmed for the rest.
        begin_budgeted_blob_pass(&q0);
        CHECK(alloc_and_free_blocks(q0, 3)); // 48 MB active
        CHECK(alloc_and_free_blocks(q1, 2)); // 32 MB idle other
        begin_budgeted_blob_pass(&q2);
        CHECK(alloc_and_free_blocks(q2, 2)); // 32 MB finishing; total = 112 MB
        end_budgeted_blob_pass(&q2);
        trim_budgeted_blob_allocator(&q2);

        CHECK(q0.bound_bytes() == 3 * tile16);
        CHECK(q1.bound_bytes() == 0);
        CHECK(q2.bound_bytes() <= 1 * tile16);
        CHECK(q0.bound_bytes() + q1.bound_bytes() + q2.bound_bytes() <= budget);

        end_budgeted_blob_pass(&q0);
        q0.clear();
        q1.clear();
        q2.clear();

        // 3d. Concurrent pass/malloc/free/trim stress across 3 queues.
        auto worker_fn = [&](BudgetedVkBlobAllocator* q) {
            for (int iter = 0; iter < 6; ++iter) {
                begin_budgeted_blob_pass(q);
                std::vector<ncnn::VkBufferMemory*> live_ptrs;
                for (int b = 0; b < 3; ++b) {
                    if (auto* p = q->fastMalloc(tile16)) {
                        live_ptrs.push_back(p);
                    }
                }
                for (auto* p : live_ptrs) {
                    q->fastFree(p);
                }
                end_budgeted_blob_pass(q);
                trim_budgeted_blob_allocator(q);
            }
        };
        std::thread t0(worker_fn, &q0);
        std::thread t1(worker_fn, &q1);
        std::thread t2(worker_fn, &q2);
        t0.join();
        t1.join();
        t2.join();

        CHECK(q0.active_passes() == 0);
        CHECK(q1.active_passes() == 0);
        CHECK(q2.active_passes() == 0);
        CHECK(q0.total_bound_bytes() + q1.total_bound_bytes() + q2.total_bound_bytes() <= budget);

        q0.clear();
        q1.clear();
        q2.clear();

        // 3e. Direct trim_to_budget() quiescence: never evict while active_passes > 0.
        begin_budgeted_blob_pass(&q0);
        CHECK(alloc_and_free_blocks(q0, 6)); // 96 MB > 64 MB budget, active pass
        q0.trim_to_budget();
        CHECK(q0.bound_bytes() == 6 * tile16); // strictly untouched while active
        end_budgeted_blob_pass(&q0);
        q0.trim_to_budget();
        CHECK(q0.bound_bytes() <= budget);
        q0.clear();
    }

    // ── 3f. Fair per-queue share, multi-worker retention, and hysteresis ────
    {
        struct ScopedReg {
            BudgetedVkBlobAllocator* a;
            explicit ScopedReg(BudgetedVkBlobAllocator* ptr) : a(ptr) {
                register_budgeted_blob_allocator(a);
            }
            ~ScopedReg() { unregister_budgeted_blob_allocator(a); }
        };

        auto alloc_and_free_blocks = [&](BudgetedVkBlobAllocator& a, int count) {
            std::vector<ncnn::VkBufferMemory*> ptrs;
            ptrs.reserve(static_cast<size_t>(count));
            for (int i = 0; i < count; ++i) {
                ncnn::VkBufferMemory* p = a.fastMalloc(tile16);
                if (p == nullptr) return false;
                ptrs.push_back(p);
            }
            for (ncnn::VkBufferMemory* p : ptrs) {
                a.fastFree(p);
            }
            return true;
        };

        // 3f-1. Multi-worker retention within scaled budget: two workers whose
        // combined warm blocks fit within global_budget experience zero evictions.
        const size_t scaled_budget = 128 * kMB; // 8 x 16 MB blocks; hysteresis = 16 MB
        BudgetedVkBlobAllocator w0(dev, scaled_budget);
        BudgetedVkBlobAllocator w1(dev, scaled_budget);
        BudgetedVkBlobAllocator w2(dev, scaled_budget);
        ScopedReg rw0(&w0);
        ScopedReg rw1(&w1);
        ScopedReg rw2(&w2);

        begin_budgeted_blob_pass(&w0);
        CHECK(alloc_and_free_blocks(w0, 4)); // 64 MB active
        begin_budgeted_blob_pass(&w1);
        CHECK(alloc_and_free_blocks(w1, 4)); // 64 MB finishing; total = 128 MB <= budget
        end_budgeted_blob_pass(&w1);
        trim_budgeted_blob_allocator(&w1);

        CHECK(w0.bound_bytes() == 4 * tile16); // active worker untouched
        CHECK(w1.bound_bytes() == 4 * tile16); // finishing worker keeps all warm blocks
        end_budgeted_blob_pass(&w0);
        trim_budgeted_blob_allocator(&w0);
        CHECK(w0.bound_bytes() == 4 * tile16);
        CHECK(w1.bound_bytes() == 4 * tile16);

        // 3f-2. Hysteresis: minor single-block overshoot (144 MB = 128 + 16 MB)
        // does not trigger eviction; 2-block overshoot (160 MB) trims back to <= 128 MB.
        w0.clear();
        w1.clear();
        begin_budgeted_blob_pass(&w0);
        CHECK(alloc_and_free_blocks(w0, 9)); // 144 MB = budget + 1 block (hysteresis)
        end_budgeted_blob_pass(&w0);
        trim_budgeted_blob_allocator(&w0);
        CHECK(w0.bound_bytes() == 9 * tile16); // no thrash on single-block overshoot

        begin_budgeted_blob_pass(&w0);
        CHECK(alloc_and_free_blocks(w0, 10)); // 160 MB > budget + hysteresis
        end_budgeted_blob_pass(&w0);
        trim_budgeted_blob_allocator(&w0);
        CHECK(w0.bound_bytes() <= scaled_budget);
        w0.clear();

        // 3f-3. Fair per-queue share: over-share idle queue (w0 = 96 MB) is
        // evicted first while at/below-share idle queue (w1 = 32 MB) and
        // finishing queue (w2 = 32 MB) keep their warm blocks.
        // Total = 160 MB > 128 MB + 16 MB hysteresis; fair_share = 128 / 3 = 42 MB.
        CHECK(alloc_and_free_blocks(w0, 6)); // 96 MB idle, over fair share
        CHECK(alloc_and_free_blocks(w1, 2)); // 32 MB idle, at/below fair share
        begin_budgeted_blob_pass(&w2);
        CHECK(alloc_and_free_blocks(w2, 2)); // 32 MB finishing, at/below fair share
        end_budgeted_blob_pass(&w2);
        trim_budgeted_blob_allocator(&w2);

        CHECK(w0.bound_bytes() + w1.bound_bytes() + w2.bound_bytes() <= scaled_budget);
        CHECK(w1.bound_bytes() == 2 * tile16); // at-share idle queue preserved
        CHECK(w2.bound_bytes() == 2 * tile16); // finishing queue preserved
        CHECK(w0.bound_bytes() == 4 * tile16); // only over-share queue evicted (96 -> 64 MB)
    }

    // ── 3g. Per-VulkanDevice budget isolation (zero cross-device evictions) ──
    {
        struct ScopedReg {
            BudgetedVkBlobAllocator* a;
            explicit ScopedReg(BudgetedVkBlobAllocator* ptr) : a(ptr) { register_budgeted_blob_allocator(a); }
            ~ScopedReg() { unregister_budgeted_blob_allocator(a); }
        };

        auto alloc_and_free_blocks = [&](BudgetedVkBlobAllocator& a, int count) {
            std::vector<ncnn::VkBufferMemory*> ptrs;
            ptrs.reserve(static_cast<size_t>(count));
            for (int i = 0; i < count; ++i) {
                ncnn::VkBufferMemory* p = a.fastMalloc(tile16);
                if (p == nullptr) return false;
                ptrs.push_back(p);
            }
            for (ncnn::VkBufferMemory* p : ptrs) {
                a.fastFree(p);
            }
            return true;
        };

        // Use a real second VulkanDevice when available, or a distinct opaque
        // budget_device key on single-GPU hosts (key is never dereferenced).
        ncnn::VulkanDevice* dev1_real = (ncnn::get_gpu_count() >= 2) ? ncnn::get_gpu_device(1) : nullptr;
        const ncnn::VulkanDevice* dev1_key =
            (dev1_real != nullptr) ? dev1_real
                                   : reinterpret_cast<const ncnn::VulkanDevice*>(reinterpret_cast<uintptr_t>(dev) + 1);
        ncnn::VulkanDevice* dev1_vk = (dev1_real != nullptr) ? dev1_real : dev;

        BudgetedVkBlobAllocator d0_q0(dev, budget);
        BudgetedVkBlobAllocator d1_q0(dev1_vk, budget, /*device_seeded=*/false, dev1_key);
        ScopedReg reg_d0(&d0_q0);
        ScopedReg reg_d1(&d1_q0);

        // Each device holds 48 MB <= 64 MB cap; combined across devices is 96 MB
        // (> 64 MB + 8 MB hysteresis). Trimming on either device must NOT evict
        // anything on the other device or on itself.
        CHECK(alloc_and_free_blocks(d0_q0, 3)); // 48 MB on dev 0
        CHECK(alloc_and_free_blocks(d1_q0, 3)); // 48 MB on dev 1
        begin_budgeted_blob_pass(&d0_q0);
        end_budgeted_blob_pass(&d0_q0);
        trim_budgeted_blob_allocator(&d0_q0);
        CHECK(d0_q0.bound_bytes() == 3 * tile16);
        CHECK(d1_q0.bound_bytes() == 3 * tile16);

        // Exceeding budget on dev 0 (80 MB > 64 MB + 8 MB) trims ONLY dev 0
        // down to <= 64 MB while leaving dev 1's 48 MB completely untouched.
        CHECK(alloc_and_free_blocks(d0_q0, 5)); // 80 MB on dev 0
        begin_budgeted_blob_pass(&d0_q0);
        end_budgeted_blob_pass(&d0_q0);
        trim_budgeted_blob_allocator(&d0_q0);
        CHECK(d0_q0.bound_bytes() <= budget);
        CHECK(d1_q0.bound_bytes() == 3 * tile16);

        d0_q0.clear();
        d1_q0.clear();
    }

    // ── 4. VkAllocGuard active-pass tracking on seeded device allocators ────
    seed_budgeted_blob_allocator(dev);
    const bool budget_enabled =
        gpu_blob_budget_from(dev->get_heap_budget(), std::getenv("UPIX_GPU_BLOB_BUDGET_MB")) > 0;
    if (budget_enabled) {
        ncnn::VkAllocator* blob = dev->acquire_blob_allocator();
        ncnn::VkAllocator* staging = dev->acquire_staging_allocator();
        CHECK(is_budgeted_blob_allocator(blob));
        auto* seeded = static_cast<BudgetedVkBlobAllocator*>(blob);
        CHECK(seeded->active_passes() == 0);
        {
            VkAllocGuard guard{dev, blob, staging};
            CHECK(seeded->active_passes() == 1);
        }
        CHECK(seeded->active_passes() == 0);

        // 4b. Bounded staging retention in VkAllocGuard: small pass keeps
        // staging buffer warm for reuse; oversized pass or force_clear_staging
        // clears it immediately.
        {
            ncnn::VkAllocator* b1 = dev->acquire_blob_allocator();
            ncnn::VkAllocator* s1 = dev->acquire_staging_allocator();
            VkBuffer warm_buf = VK_NULL_HANDLE;
            {
                VkAllocGuard guard{dev, b1, s1, 4 * kMB};
                CHECK(guard.will_retain_staging());
                ncnn::VkBufferMemory* m = s1->fastMalloc(4 * kMB);
                CHECK(m != nullptr);
                warm_buf = m->buffer;
                s1->fastFree(m);
            }
            // Re-acquire staging allocator and confirm the warm buffer is reused.
            ncnn::VkAllocator* b2 = dev->acquire_blob_allocator();
            ncnn::VkAllocator* s2 = dev->acquire_staging_allocator();
            {
                VkAllocGuard guard{dev, b2, s2, 4 * kMB};
                ncnn::VkBufferMemory* m = s2->fastMalloc(4 * kMB);
                CHECK(m != nullptr);
                if (s2 == s1) {
                    CHECK(m->buffer == warm_buf);
                }
                s2->fastFree(m);
                // Force clear on exit (simulates error/oversized pass).
                guard.force_clear_staging = true;
                CHECK(!guard.will_retain_staging());
            }
            // Oversized pass (> 32 MB default cap) must not retain staging.
            ncnn::VkAllocator* b3 = dev->acquire_blob_allocator();
            ncnn::VkAllocator* s3 = dev->acquire_staging_allocator();
            {
                VkAllocGuard guard{dev, b3, s3, 128 * kMB};
                CHECK(!guard.will_retain_staging());
            }

            // Separated upload vs per-band slot staging retention: even when
            // whole-image input exceeds the 32 MB retention cap, slot guards
            // receiving per-band staging bytes retain their warm staging buffers.
            {
                U8QueueStagingBudget u8_budget;
                u8_budget.add_task(48 * kMB, (8 * kMB) / 4);
                const auto float_budget = compute_float_tile_staging_bytes(
                    /*use_gpu_crop=*/true, /*in_total_full=*/12 * kMB, /*band_acc_elems=*/2 * kMB);

                ncnn::VkAllocator* b_in = dev->acquire_blob_allocator();
                ncnn::VkAllocator* s_in = dev->acquire_staging_allocator();
                ncnn::VkAllocator* b_slot0 = dev->acquire_blob_allocator();
                ncnn::VkAllocator* s_slot0 = dev->acquire_staging_allocator();
                ncnn::VkAllocator* b_slot1 = dev->acquire_blob_allocator();
                ncnn::VkAllocator* s_slot1 = dev->acquire_staging_allocator();
                {
                    VkAllocGuard main_u8_guard{dev, b_in, s_in, u8_budget.input_staging_bytes};
                    VkAllocGuard slot0_u8_guard{dev, b_slot0, s_slot0, u8_budget.slot_staging_bytes};
                    VkAllocGuard slot1_u8_guard{dev, b_slot1, s_slot1, u8_budget.slot_staging_bytes};
                    CHECK(!main_u8_guard.will_retain_staging());
                    CHECK(slot0_u8_guard.will_retain_staging());
                    CHECK(slot1_u8_guard.will_retain_staging());
                }

                ncnn::VkAllocator* fb_in = dev->acquire_blob_allocator();
                ncnn::VkAllocator* fs_in = dev->acquire_staging_allocator();
                ncnn::VkAllocator* fb_slot0 = dev->acquire_blob_allocator();
                ncnn::VkAllocator* fs_slot0 = dev->acquire_staging_allocator();
                ncnn::VkAllocator* fb_slot1 = dev->acquire_blob_allocator();
                ncnn::VkAllocator* fs_slot1 = dev->acquire_staging_allocator();
                {
                    VkAllocGuard main_float_guard{dev, fb_in, fs_in, float_budget.main_ctx_bytes};
                    VkAllocGuard slot0_float_guard{dev, fb_slot0, fs_slot0, float_budget.slot_ctx_bytes};
                    VkAllocGuard slot1_float_guard{dev, fb_slot1, fs_slot1, float_budget.slot_ctx_bytes};
                    CHECK(!main_float_guard.will_retain_staging());
                    CHECK(slot0_float_guard.will_retain_staging());
                    CHECK(slot1_float_guard.will_retain_staging());
                }
            }
        }

        // 4c. acquire_budgeted_blob_allocator() must return distinct registered
        // BudgetedVkBlobAllocator instances even when acquiring more slots than
        // dev->info.compute_queue_count() (e.g., 2-slot float stream or 3-context
        // u8 queue on a 1-compute-queue GPU).
        {
            ncnn::VkAllocator* slot_b0 = upix::detail::acquire_budgeted_blob_allocator(dev);
            ncnn::VkAllocator* slot_b1 = upix::detail::acquire_budgeted_blob_allocator(dev);
            ncnn::VkAllocator* slot_b2 = upix::detail::acquire_budgeted_blob_allocator(dev);
            CHECK(slot_b0 != nullptr && slot_b1 != nullptr && slot_b2 != nullptr);
            CHECK(slot_b0 != slot_b1 && slot_b1 != slot_b2 && slot_b0 != slot_b2);
            CHECK(is_budgeted_blob_allocator(slot_b0));
            CHECK(is_budgeted_blob_allocator(slot_b1));
            CHECK(is_budgeted_blob_allocator(slot_b2));
            dev->reclaim_blob_allocator(slot_b2);
            dev->reclaim_blob_allocator(slot_b1);
            dev->reclaim_blob_allocator(slot_b0);
        }
    }

    // ── 5. Re-seeding after Vulkan teardown + rebuild (deep-idle/recovery) ───
    ncnn::destroy_gpu_instance();
    ncnn::create_gpu_instance();
    if (ncnn::get_gpu_count() > 0) {
        ncnn::VulkanDevice* rebuilt_dev = ncnn::get_gpu_device(0);
        CHECK(rebuilt_dev != nullptr);
        seed_budgeted_blob_allocator(rebuilt_dev);
        // Calling seed_budgeted_blob_allocator again on the same device must be idempotent.
        seed_budgeted_blob_allocator(rebuilt_dev);
        if (budget_enabled) {
            ncnn::VkAllocator* blob2 = rebuilt_dev->acquire_blob_allocator();
            ncnn::VkAllocator* staging2 = rebuilt_dev->acquire_staging_allocator();
            CHECK(is_budgeted_blob_allocator(blob2));
            auto* seeded2 = static_cast<BudgetedVkBlobAllocator*>(blob2);
            CHECK(seeded2->active_passes() == 0);
            {
                VkAllocGuard guard{rebuilt_dev, blob2, staging2};
                CHECK(seeded2->active_passes() == 1);
            }
            CHECK(seeded2->active_passes() == 0);
        }
    }
    ncnn::destroy_gpu_instance();

    std::println("test_gpu_blob_budget: all OK (budget={}MB, final bound={}+{} bytes)",
                 budget / kMB, final_bound_bytes, final_bound_image_bytes);
    return 0;
}
