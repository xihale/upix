// Host unit tests for shared Vulkan tile-pipeline helpers in
// share/core/ncnn_gpu_pipeline_internal.hpp (no Vulkan device required):
//   1. detail::compute_tile_pad: border padding, alignment by scale factor,
//      negative overlap clamping, and model_prepadding geometry.
//   2. detail::extract_tile_hwc<T>: interior extraction, border replicate,
//      and border mirror for both float and uint8_t interleaved HWC buffers.
//   3. detail::build_tile_batch & detail::BatchPrefetch: prefetch execution,
//      cancellation, zero-area tile rejection, and exception propagation.
//
// Built as `test_ncnn_pipeline_helpers`.

#include "core/ncnn_gpu_pipeline_internal.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <print>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::println(stderr, "FAIL: {} ({}:{})", #cond,             \
                         __FILE__, __LINE__);                           \
            return 1;                                                   \
        }                                                               \
    } while (0)

int test_compute_tile_pad() {
    // 1. Top-left tile on a 100x80 image, overlap=8, scale=2 (align=2), prepad=0.
    {
        const upix::TileRegion reg{0, 0, 32, 32, 8};
        const auto info = upix::detail::compute_tile_pad(reg, 100, 80, 8, 2, 0);
        CHECK(info.pad_left == 8);
        CHECK(info.pad_top == 8);
        CHECK(info.pad_right == 0);
        CHECK(info.pad_bottom == 0);
        CHECK(info.in_w == 40);
        CHECK(info.in_h == 40);
        CHECK(info.tile_x == -8);
        CHECK(info.tile_y == -8);
        CHECK(info.net_in_w == 40);
        CHECK(info.net_in_h == 40);
        CHECK(info.net_tile_x == -8);
        CHECK(info.net_tile_y == -8);
    }

    // 2. Interior tile (no border touches), odd size -> aligned to 2 for scale=4.
    {
        const upix::TileRegion reg{20, 15, 31, 29, 8};
        const auto info = upix::detail::compute_tile_pad(reg, 100, 80, 8, 4, 0);
        CHECK(info.pad_left == 0);
        CHECK(info.pad_top == 0);
        CHECK(info.pad_right == 1);   // 31 -> 32
        CHECK(info.pad_bottom == 1);  // 29 -> 30
        CHECK(info.in_w == 32);
        CHECK(info.in_h == 30);
        CHECK(info.tile_x == 20);
        CHECK(info.tile_y == 15);
    }

    // 3. Bottom-right tile, scale=3 (align=4), with model_prepadding=18.
    {
        const upix::TileRegion reg{70, 50, 30, 30, 5};
        const auto info = upix::detail::compute_tile_pad(reg, 100, 80, 5, 3, 18);
        // rw=30, pad_right=5 -> 35, aligned up to multiple of 4 -> 36 (+1).
        CHECK(info.pad_left == 0);
        CHECK(info.pad_top == 0);
        CHECK(info.pad_right == 6);
        CHECK(info.pad_bottom == 6);
        CHECK(info.in_w == 36);
        CHECK(info.in_h == 36);
        CHECK(info.tile_x == 70);
        CHECK(info.tile_y == 50);
        CHECK(info.net_in_w == 36 + 36);
        CHECK(info.net_in_h == 36 + 36);
        CHECK(info.net_tile_x == 70 - 18);
        CHECK(info.net_tile_y == 50 - 18);
    }

    // 4. Single-tile full image, negative overlap clamped to 0, scale=1 (align=4).
    {
        const upix::TileRegion reg{0, 0, 13, 14, 0};
        const auto info = upix::detail::compute_tile_pad(reg, 13, 14, -4, 1, 2);
        CHECK(info.pad_left == 0);
        CHECK(info.pad_top == 0);
        CHECK(info.pad_right == 3);   // 13 -> 16
        CHECK(info.pad_bottom == 2);  // 14 -> 16
        CHECK(info.in_w == 16);
        CHECK(info.in_h == 16);
        CHECK(info.tile_x == 0);
        CHECK(info.tile_y == 0);
        CHECK(info.net_in_w == 20);
        CHECK(info.net_in_h == 20);
        CHECK(info.net_tile_x == -2);
        CHECK(info.net_tile_y == -2);
    }

    return 0;
}

int test_extract_tile_hwc_float() {
    // 4x3 RGB float image where pixel (x, y) has channels (y*10 + x, y, x).
    constexpr int W = 4;
    constexpr int H = 3;
    constexpr int C = 3;
    std::vector<float> img(static_cast<size_t>(W * H * C));
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t idx = static_cast<size_t>((y * W + x) * C);
            img[idx + 0] = static_cast<float>(y * 10 + x);
            img[idx + 1] = static_cast<float>(y);
            img[idx + 2] = static_cast<float>(x);
        }
    }

    // 1. Interior crop: (1, 1) size 2x2.
    {
        upix::detail::TilePadInfo pad{};
        pad.net_tile_x = 1;
        pad.net_tile_y = 1;
        pad.net_in_w = 2;
        pad.net_in_h = 2;
        const auto out = upix::detail::extract_tile_hwc(img.data(), W, H, C, pad, false);
        CHECK(out.size() == 2 * 2 * C);
        // (0,0) -> src(1,1) = (11, 1, 1)
        CHECK(out[0] == 11.0f && out[1] == 1.0f && out[2] == 1.0f);
        // (1,0) -> src(2,1) = (12, 1, 2)
        CHECK(out[3] == 12.0f && out[4] == 1.0f && out[5] == 2.0f);
        // (0,1) -> src(1,2) = (21, 2, 1)
        CHECK(out[6] == 21.0f && out[7] == 2.0f && out[8] == 1.0f);
        // (1,1) -> src(2,2) = (22, 2, 2)
        CHECK(out[9] == 22.0f && out[10] == 2.0f && out[11] == 2.0f);
    }

    // 2. Replicate border: net rect (-1, -1) size 6x5 covers [-1..4] x [-1..3].
    {
        upix::detail::TilePadInfo pad{};
        pad.net_tile_x = -1;
        pad.net_tile_y = -1;
        pad.net_in_w = 6;
        pad.net_in_h = 5;
        const auto out = upix::detail::extract_tile_hwc(img.data(), W, H, C, pad, true);
        CHECK(out.size() == 6 * 5 * C);
        // Top-left (-1,-1) clamps to (0,0)
        CHECK(out[0] == 0.0f && out[1] == 0.0f && out[2] == 0.0f);
        // Bottom-right (4,3) clamps to (3,2) = (23, 2, 3)
        const size_t br = static_cast<size_t>((4 * 6 + 5) * C);
        CHECK(out[br + 0] == 23.0f && out[br + 1] == 2.0f && out[br + 2] == 3.0f);
    }

    // 3. Mirror border: net rect (-2, -1) size 7x5 covers [-2..4] x [-1..3].
    {
        upix::detail::TilePadInfo pad{};
        pad.net_tile_x = -2;
        pad.net_tile_y = -1;
        pad.net_in_w = 7;
        pad.net_in_h = 5;
        const auto out = upix::detail::extract_tile_hwc(img.data(), W, H, C, pad, false);
        CHECK(out.size() == 7 * 5 * C);
        // (x=0, y=0) -> src_x=-2 mirrors to 2, src_y=-1 mirrors to 1 -> (12, 1, 2)
        CHECK(out[0] == 12.0f && out[1] == 1.0f && out[2] == 2.0f);
        // (x=6, y=4) -> src_x=4 mirrors to 2, src_y=3 mirrors to 1 -> (12, 1, 2)
        const size_t br = static_cast<size_t>((4 * 7 + 6) * C);
        CHECK(out[br + 0] == 12.0f && out[br + 1] == 1.0f && out[br + 2] == 2.0f);
    }

    return 0;
}

int test_extract_tile_hwc_u8() {
    // 5x4 RGBA u8 image.
    constexpr int W = 5;
    constexpr int H = 4;
    constexpr int C = 4;
    std::vector<uint8_t> img(static_cast<size_t>(W * H * C));
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t idx = static_cast<size_t>((y * W + x) * C);
            img[idx + 0] = static_cast<uint8_t>(x);
            img[idx + 1] = static_cast<uint8_t>(y);
            img[idx + 2] = static_cast<uint8_t>(y * W + x);
            img[idx + 3] = 255;
        }
    }

    upix::detail::TilePadInfo pad{};
    pad.net_tile_x = -1;
    pad.net_tile_y = -1;
    pad.net_in_w = 3;
    pad.net_in_h = 3;

    const auto rep = upix::detail::extract_tile_hwc(img.data(), W, H, C, pad, true);
    CHECK(rep.size() == 3 * 3 * C);
    // (-1, -1) -> (0, 0)
    CHECK(rep[0] == 0 && rep[1] == 0 && rep[2] == 0 && rep[3] == 255);

    const auto mir = upix::detail::extract_tile_hwc(img.data(), W, H, C, pad, false);
    CHECK(mir.size() == 3 * 3 * C);
    // (-1, -1) -> (1, 1) -> idx 6
    CHECK(mir[0] == 1 && mir[1] == 1 && mir[2] == 6 && mir[3] == 255);

    return 0;
}

int test_batch_prefetch() {
    constexpr int W = 8;
    constexpr int H = 8;
    constexpr int C = 3;
    std::vector<uint8_t> img(static_cast<size_t>(W * H * C), 42);
    std::vector<upix::TileRegion> regions = {
        {0, 0, 4, 4, 2},
        {4, 0, 4, 4, 2},
        {0, 4, 4, 4, 2},
        {4, 4, 4, 4, 2},
    };
    std::atomic<bool> cancel{false};

    // Normal 2-tile batching via BatchPrefetch.
    auto build = [&](size_t start) {
        return upix::detail::build_tile_batch(
            img.data(), W, H, C, regions, start, /*tiles_per_cmd=*/2,
            /*overlap=*/2, /*scale_factor=*/2, /*model_prepadding=*/0, cancel);
    };

    auto batch0 = build(0);
    CHECK(batch0.has_value());
    CHECK(batch0->begin == 0 && batch0->end == 2);
    CHECK(batch0->input_buffers.size() == 2);

    upix::detail::BatchPrefetch<uint8_t> prefetch;
    prefetch.start([&]() { return build(batch0->end); });
    auto batch1 = prefetch.finish();
    CHECK(batch1.has_value());
    CHECK(batch1->begin == 2 && batch1->end == 4);
    CHECK(batch1->input_buffers.size() == 2);

    // Past end returns nullopt.
    CHECK(!build(4).has_value());

    // Cancelled returns nullopt.
    cancel.store(true);
    CHECK(!build(0).has_value());
    cancel.store(false);

    // Zero-dimension region returns nullopt.
    std::vector<upix::TileRegion> bad_regions = {{0, 0, 0, 4, 0}};
    CHECK(!upix::detail::build_tile_batch(
               img.data(), W, H, C, bad_regions, 0, 1, 0, 2, 0, cancel)
               .has_value());

    // Exception propagation through BatchPrefetch::finish().
    upix::detail::BatchPrefetch<float> err_prefetch;
    err_prefetch.start([]() -> std::optional<upix::detail::BatchWork<float>> {
        throw std::runtime_error("prefetch boom");
    });
    bool caught = false;
    try {
        (void)err_prefetch.finish();
    } catch (const std::runtime_error&) {
        caught = true;
    }
    CHECK(caught);

    // Persistent worker reuse: multiple start()/finish() cycles run on the
    // exact same std::thread::id, and finish() without start() returns nullopt.
    {
        upix::detail::BatchPrefetch<uint8_t> persistent;
        CHECK(!persistent.finish().has_value());

        std::thread::id first_tid{};
        for (int iter = 0; iter < 5; ++iter) {
            std::thread::id iter_tid{};
            persistent.start([&, iter]() {
                iter_tid = std::this_thread::get_id();
                return build((static_cast<size_t>(iter) & 1u) * 2u);
            });
            auto b = persistent.finish();
            CHECK(b.has_value());
            if (iter == 0) {
                first_tid = iter_tid;
                CHECK(first_tid != std::this_thread::get_id());
            } else {
                CHECK(iter_tid == first_tid);
            }
        }
        CHECK(!persistent.finish().has_value());
    }

    // Ping-pong buffer reuse via build_tile_batch(..., BatchWork<T>&&) preserves
    // inner vector data() addresses across batches.
    {
        upix::detail::BatchWork<uint8_t> spare;
        upix::detail::BatchPrefetch<uint8_t> ping_pong_prefetch;
        auto cur = upix::detail::build_tile_batch(
            img.data(), W, H, C, regions, 0, 2, 2, 2, 0, cancel,
            upix::detail::BatchWork<uint8_t>{});
        CHECK(cur.has_value());
        CHECK(cur->input_buffers.size() == 2);
        const uint8_t* ptr0_a = cur->input_buffers[0].data();
        const uint8_t* ptr0_b = cur->input_buffers[1].data();

        // Prefetch batch 1 into spare (first allocation for slot B).
        ping_pong_prefetch.start([&]() {
            return upix::detail::build_tile_batch(
                img.data(), W, H, C, regions, 2, 2, 2, 2, 0, cancel, std::move(spare));
        });
        auto next = ping_pong_prefetch.finish();
        CHECK(next.has_value());
        spare = std::move(*cur);
        cur = std::move(next);

        // Prefetch batch 0 again into spare (which now holds batch 0's buffers):
        // exact same data() pointers must be reused without reallocation.
        ping_pong_prefetch.start([&]() {
            return upix::detail::build_tile_batch(
                img.data(), W, H, C, regions, 0, 2, 2, 2, 0, cancel, std::move(spare));
        });
        auto reused = ping_pong_prefetch.finish();
        CHECK(reused.has_value());
        CHECK(reused->input_buffers.size() == 2);
        CHECK(reused->input_buffers[0].data() == ptr0_a);
        CHECK(reused->input_buffers[1].data() == ptr0_b);
    }

    // Destruction while a prefetch task is in flight joins cleanly.
    {
        std::atomic<bool> ran{false};
        {
            upix::detail::BatchPrefetch<uint8_t> early_exit;
            early_exit.start([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                ran.store(true, std::memory_order_relaxed);
                return build(0);
            });
        }
        // Destructor joined the worker cleanly without crashing or leaking.
        (void)ran.load(std::memory_order_relaxed);
    }

    return 0;
}

} // namespace

int main() {
    if (test_compute_tile_pad() != 0) return 1;
    if (test_extract_tile_hwc_float() != 0) return 1;
    if (test_extract_tile_hwc_u8() != 0) return 1;
    if (test_batch_prefetch() != 0) return 1;
    std::println("test_ncnn_pipeline_helpers: all OK");
    return 0;
}
