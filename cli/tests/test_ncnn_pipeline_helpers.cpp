// Host unit tests for shared Vulkan tile-pipeline helpers in
// share/core/ncnn_gpu_pipeline_internal.hpp (no Vulkan device required):
//   1. detail::compute_tile_pad: border padding, alignment by scale factor,
//      negative overlap clamping, and model_prepadding geometry.
//   2. detail::extract_tile_hwc<T>: interior extraction, border replicate,
//      and border mirror for both float and uint8_t interleaved HWC buffers.
//   3. detail::build_tile_batch & detail::BatchPrefetch: prefetch execution,
//      cancellation, zero-area tile rejection, and exception propagation.
//   4. detail::partition_disjoint_tile_passes & detail::max_tiles_per_submit_for_heap.
//   5. detail::make_blend_tile_params.
//   6. detail::report_tile_progress_{range,indexed} & detail::run_prefetched_tile_batches.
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
#include <expected>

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

    // 4. Strided 4-channel RGBA source -> 3-channel RGB tile (drops alpha per tile).
    {
        std::vector<float> rgba(static_cast<size_t>(W * H * 4));
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const size_t s = static_cast<size_t>((y * W + x) * 3);
                const size_t d = static_cast<size_t>((y * W + x) * 4);
                rgba[d + 0] = img[s + 0];
                rgba[d + 1] = img[s + 1];
                rgba[d + 2] = img[s + 2];
                rgba[d + 3] = 0.75f;
            }
        }
        upix::detail::TilePadInfo pad{};
        pad.net_tile_x = -1;
        pad.net_tile_y = -1;
        pad.net_in_w = 6;
        pad.net_in_h = 5;
        const auto ref_rep = upix::detail::extract_tile_hwc(img.data(), W, H, C, pad, true);
        const auto strided_rep = upix::detail::extract_tile_hwc(rgba.data(), W, H, C, pad, true, /*src_channels=*/4);
        CHECK(strided_rep == ref_rep);
        const auto ref_mir = upix::detail::extract_tile_hwc(img.data(), W, H, C, pad, false);
        const auto strided_mir = upix::detail::extract_tile_hwc(rgba.data(), W, H, C, pad, false, /*src_channels=*/4);
        CHECK(strided_mir == ref_mir);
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

int test_partition_disjoint_tile_passes() {
    // 1. 4x3 grid with overlap > 0 -> 4 disjoint parity passes.
    {
        upix::TileConfig cfg;
        cfg.tile_size = 64;
        cfg.overlap = 8;  // tile_step = 56
        std::vector<upix::TileRegion> regions;
        for (uint32_t gy = 0; gy < 3; ++gy) {
            for (uint32_t gx = 0; gx < 4; ++gx) {
                regions.push_back(upix::TileRegion{gx * 56, gy * 56, 64, 64, 8});
            }
        }
        const auto passes = upix::detail::partition_disjoint_tile_passes(regions, cfg);
        std::vector<bool> seen(regions.size(), false);
        size_t total = 0;
        for (size_t p = 0; p < 4; ++p) {
            for (size_t idx : passes[p]) {
                CHECK(idx < regions.size());
                CHECK(!seen[idx]);
                seen[idx] = true;
                total++;
                const int gx = static_cast<int>(regions[idx].x) / 56;
                const int gy = static_cast<int>(regions[idx].y) / 56;
                const size_t expected_pass = static_cast<size_t>(((gy & 1) << 1) | (gx & 1));
                CHECK(p == expected_pass);
            }
        }
        CHECK(total == regions.size());
        // Pass 0: (0,0),(2,0),(0,2),(2,2) -> 4; Pass 1: (1,0),(3,0),(1,2),(3,2) -> 4;
        // Pass 2: (0,1),(2,1) -> 2; Pass 3: (1,1),(3,1) -> 2.
        CHECK(passes[0].size() == 4);
        CHECK(passes[1].size() == 4);
        CHECK(passes[2].size() == 2);
        CHECK(passes[3].size() == 2);
    }

    // 2. overlap == 0 -> all indices in pass 0 in original order, others empty.
    {
        upix::TileConfig cfg;
        cfg.tile_size = 64;
        cfg.overlap = 0;
        std::vector<upix::TileRegion> regions = {
            {0, 0, 64, 64, 0},
            {64, 0, 64, 64, 0},
            {0, 64, 64, 64, 0},
            {64, 64, 64, 64, 0},
        };
        const auto passes = upix::detail::partition_disjoint_tile_passes(regions, cfg);
        CHECK(passes[0].size() == 4);
        for (size_t i = 0; i < 4; ++i) {
            CHECK(passes[0][i] == i);
        }
        CHECK(passes[1].empty());
        CHECK(passes[2].empty());
        CHECK(passes[3].empty());
    }

    // 3. tile_size <= overlap clamps tile_step to 1 (no div-by-zero); empty regions ok.
    {
        upix::TileConfig cfg;
        cfg.tile_size = 8;
        cfg.overlap = 8;
        std::vector<upix::TileRegion> regions = {
            {0, 0, 8, 8, 8},
            {1, 0, 8, 8, 8},
            {0, 1, 8, 8, 8},
            {1, 1, 8, 8, 8},
        };
        const auto passes = upix::detail::partition_disjoint_tile_passes(regions, cfg);
        CHECK(passes[0].size() == 1 && passes[0][0] == 0);
        CHECK(passes[1].size() == 1 && passes[1][0] == 1);
        CHECK(passes[2].size() == 1 && passes[2][0] == 2);
        CHECK(passes[3].size() == 1 && passes[3][0] == 3);

        const auto empty_passes = upix::detail::partition_disjoint_tile_passes({}, cfg);
        for (const auto& p : empty_passes) {
            CHECK(p.empty());
        }
    }

    return 0;
}

int test_max_tiles_per_submit_for_heap() {
    CHECK(upix::detail::max_tiles_per_submit_for_heap(0) == 16);
    CHECK(upix::detail::max_tiles_per_submit_for_heap(1024) == 16);
    CHECK(upix::detail::max_tiles_per_submit_for_heap(2000) == 16);
    CHECK(upix::detail::max_tiles_per_submit_for_heap(2001) == 64);
    CHECK(upix::detail::max_tiles_per_submit_for_heap(4096) == 64);
    CHECK(upix::detail::max_tiles_per_submit_for_heap(16384) == 64);
    return 0;
}

int test_make_blend_tile_params() {
    // Border tile (top-left) with overlap=8, scale=2, prepadding=0.
    {
        const upix::TileRegion reg{0, 0, 32, 24, 8};
        const auto pad = upix::detail::compute_tile_pad(reg, 100, 80, 8, 2, 0);
        const auto p = upix::detail::make_blend_tile_params(reg, pad, 3, 200, 160, 8, 2);
        CHECK(p.tile_out_inner_w == 64);
        CHECK(p.tile_out_inner_h == 48);
        CHECK(p.channels == 3);
        CHECK(p.out_width == 200);
        CHECK(p.out_height == 160);
        CHECK(p.out_x == 0);
        CHECK(p.out_y == 0);
        CHECK(p.overlap_scaled == 16);
        CHECK(p.tile_out_full_w == pad.in_w * 2);
        CHECK(p.tile_out_full_h == pad.in_h * 2);
        CHECK(p.src_offset_x == pad.pad_left * 2);
        CHECK(p.src_offset_y == pad.pad_top * 2);
        CHECK(p.dst_row0 == 0);
        CHECK(p.clip_y0 == 0);
        CHECK(p.clip_y1 == 0);
    }

    // Interior tile with scale=4 and model_prepadding=18 (blend space ignores prepad).
    {
        const upix::TileRegion reg{24, 16, 31, 29, 6};
        const auto pad = upix::detail::compute_tile_pad(reg, 128, 96, 6, 4, 18);
        const auto p = upix::detail::make_blend_tile_params(reg, pad, 4, 512, 384, 6, 4);
        CHECK(p.tile_out_inner_w == 124);
        CHECK(p.tile_out_inner_h == 116);
        CHECK(p.channels == 4);
        CHECK(p.out_width == 512);
        CHECK(p.out_height == 384);
        CHECK(p.out_x == 96);
        CHECK(p.out_y == 64);
        CHECK(p.overlap_scaled == 24);
        CHECK(p.tile_out_full_w == 32 * 4);
        CHECK(p.tile_out_full_h == 30 * 4);
        CHECK(p.src_offset_x == 0);
        CHECK(p.src_offset_y == 0);
    }

    return 0;
}

int test_report_tile_progress() {
    const std::vector<upix::TileRegion> regions = {
        {0, 0, 32, 32, 4},
        {28, 0, 32, 32, 4},
        {0, 28, 32, 32, 4},
        {28, 28, 32, 32, 4},
    };

    // 1. Contiguous range reporting across two batches.
    {
        upix::ProcessingProgress progress;
        progress.total_tiles = 4;
        std::vector<upix::ProcessingProgress> seen;
        auto cb = [&](const upix::ProcessingProgress& p) { seen.push_back(p); };

        upix::detail::report_tile_progress_range(regions, 0, 2, progress, cb);
        upix::detail::report_tile_progress_range(regions, 2, 2, progress, cb);  // empty
        upix::detail::report_tile_progress_range(regions, 2, 4, progress, cb);

        CHECK(seen.size() == 4);
        CHECK(progress.completed_tiles == 4);
        for (size_t i = 0; i < 4; ++i) {
            CHECK(seen[i].completed_tiles == static_cast<int>(i + 1));
            CHECK(seen[i].total_tiles == 4);
            CHECK(seen[i].current_tile_x == regions[i].x);
            CHECK(seen[i].current_tile_y == regions[i].y);
        }
    }

    // 2. Indexed reporting with out-of-order pass indices + null callback safety.
    {
        const std::vector<size_t> indices = {3, 1, 2, 0};
        upix::ProcessingProgress progress;
        progress.total_tiles = 4;
        std::vector<upix::ProcessingProgress> seen;
        auto cb = [&](const upix::ProcessingProgress& p) { seen.push_back(p); };

        upix::detail::report_tile_progress_indexed(regions, indices, 0, 2, progress, cb);
        CHECK(seen.size() == 2);
        CHECK(seen[0].completed_tiles == 1 && seen[0].current_tile_x == 28 && seen[0].current_tile_y == 28);
        CHECK(seen[1].completed_tiles == 2 && seen[1].current_tile_x == 28 && seen[1].current_tile_y == 0);

        // Null callback still advances progress without crashing.
        upix::detail::report_tile_progress_indexed(regions, indices, 2, 4, progress, {});
        CHECK(progress.completed_tiles == 4);
        CHECK(progress.current_tile_x == 0 && progress.current_tile_y == 0);
    }

    return 0;
}

int test_run_prefetched_tile_batches() {
    constexpr int W = 8;
    constexpr int H = 8;
    constexpr int C = 3;
    std::vector<float> img(static_cast<size_t>(W * H * C), 0.5f);
    std::vector<upix::TileRegion> regions = {
        {0, 0, 4, 4, 0},
        {4, 0, 4, 4, 0},
        {0, 4, 4, 4, 0},
        {4, 4, 4, 4, 0},
    };
    upix::TileConfig cfg;
    cfg.tile_size = 4;
    cfg.overlap = 0;
    cfg.batch_size = 2;
    std::atomic<bool> cancel{false};

    // Full multi-batch run.
    std::vector<std::pair<size_t, size_t>> batches;
    auto res = upix::detail::run_prefetched_tile_batches<float>(
        img.data(), W, H, C, regions, cfg, 2, 0, cancel,
        [&](const upix::detail::BatchWork<float>& batch) -> std::expected<void, upix::EngineError> {
            batches.emplace_back(batch.begin, batch.end);
            return {};
        });
    CHECK(res.has_value());
    CHECK(batches.size() == 2);
    CHECK(batches[0].first == 0 && batches[0].second == 2);
    CHECK(batches[1].first == 2 && batches[1].second == 4);

    // Error propagation stops before subsequent batches.
    size_t calls = 0;
    auto err_res = upix::detail::run_prefetched_tile_batches<float>(
        img.data(), W, H, C, regions, cfg, 2, 0, cancel,
        [&](const upix::detail::BatchWork<float>&) -> std::expected<void, upix::EngineError> {
            calls++;
            return std::unexpected(upix::EngineError{210, "simulated failure"});
        });
    CHECK(!err_res.has_value());
    CHECK(err_res.error().code == 210);
    CHECK(calls == 1);

    // Strided src_channels=4 -> channels=3 extraction via run_prefetched_tile_batches.
    {
        std::vector<float> rgba(static_cast<size_t>(W * H * 4));
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const size_t idx = static_cast<size_t>((y * W + x) * 4);
                rgba[idx + 0] = static_cast<float>(x) / 8.0f;
                rgba[idx + 1] = static_cast<float>(y) / 8.0f;
                rgba[idx + 2] = 0.25f;
                rgba[idx + 3] = 0.99f;
            }
        }
        size_t tiles_checked = 0;
        bool all_pixels_ok = true;
        auto strided_res = upix::detail::run_prefetched_tile_batches<float>(
            rgba.data(), W, H, C, regions, cfg, 2, 0, cancel,
            [&](const upix::detail::BatchWork<float>& batch) -> std::expected<void, upix::EngineError> {
                for (size_t idx = 0; idx < batch.input_buffers.size(); ++idx) {
                    const auto& reg = regions[batch.begin + idx];
                    const auto& buf = batch.input_buffers[idx];
                    if (buf.size() != static_cast<size_t>(reg.width * reg.height * C)) {
                        all_pixels_ok = false;
                        return {};
                    }
                    for (int ty = 0; ty < static_cast<int>(reg.height); ++ty) {
                        for (int tx = 0; tx < static_cast<int>(reg.width); ++tx) {
                            const size_t p = static_cast<size_t>((ty * static_cast<int>(reg.width) + tx) * C);
                            if (buf[p + 0] != static_cast<float>(static_cast<int>(reg.x) + tx) / 8.0f ||
                                buf[p + 1] != static_cast<float>(static_cast<int>(reg.y) + ty) / 8.0f ||
                                buf[p + 2] != 0.25f) {
                                all_pixels_ok = false;
                            }
                        }
                    }
                    tiles_checked++;
                }
                return {};
            },
            /*src_channels=*/4);
        CHECK(strided_res.has_value());
        CHECK(all_pixels_ok);
        CHECK(tiles_checked == regions.size());
    }

    return 0;
}

int test_u8_queue_band_ring_slots() {
    // Single-image and multi-task u8 queue jobs both use 1x base ring_slots
    // because chunks submit through a single FIFO WatchdogSubmitter worker.
    CHECK(upix::detail::u8_queue_band_ring_slots(/*task_count=*/1, /*base_ring_slots=*/3, /*band_count=*/10) == 3u);
    CHECK(upix::detail::u8_queue_band_ring_slots(/*task_count=*/1, /*base_ring_slots=*/3, /*band_count=*/2) == 3u);
    CHECK(upix::detail::u8_queue_band_ring_slots(/*task_count=*/1, /*base_ring_slots=*/2, /*band_count=*/0) == 2u);
    CHECK(upix::detail::u8_queue_band_ring_slots(/*task_count=*/0, /*base_ring_slots=*/3, /*band_count=*/10) == 3u);

    CHECK(upix::detail::u8_queue_band_ring_slots(/*task_count=*/2, /*base_ring_slots=*/3, /*band_count=*/10) == 3u);
    CHECK(upix::detail::u8_queue_band_ring_slots(/*task_count=*/4, /*base_ring_slots=*/3, /*band_count=*/5) == 3u);
    CHECK(upix::detail::u8_queue_band_ring_slots(/*task_count=*/2, /*base_ring_slots=*/3, /*band_count=*/2) == 3u);
    CHECK(upix::detail::u8_queue_band_ring_slots(/*task_count=*/2, /*base_ring_slots=*/3, /*band_count=*/-1) == 3u);

    return 0;
}

int test_u8_queue_vram_budget() {
    // Empty batch needs 0 bytes.
    {
        upix::detail::U8QueueVramBudget empty;
        CHECK(empty.resident_bytes == 0u);
        CHECK(empty.max_working_set_bytes == 0u);
        CHECK(empty.total_bytes() == 0u);
    }

    // Single-task batch: resident + working set.
    {
        upix::detail::U8QueueVramBudget single;
        single.add_task(/*task_resident_bytes=*/20'119'552u, /*task_working_set_bytes=*/340'733'952u);
        CHECK(single.resident_bytes == 20'119'552u);
        CHECK(single.max_working_set_bytes == 340'733'952u);
        CHECK(single.total_bytes() == 20'119'552u + 340'733'952u);
    }

    // Homogeneous multi-task batch: resident bytes sum, shared working set counted once.
    {
        constexpr size_t kResident = 80'478'208u;      // 512px @ 4x RGB resident
        constexpr size_t kWorkingSet = 1'215'705'088u; // 512px tile + 16 overlap, batch=2
        upix::detail::U8QueueVramBudget homo;
        for (size_t i = 0; i < 4; ++i) {
            homo.add_task(kResident, kWorkingSet);
        }
        CHECK(homo.resident_bytes == 4u * kResident);
        CHECK(homo.max_working_set_bytes == kWorkingSet);
        CHECK(homo.total_bytes() == 4u * kResident + kWorkingSet);
    }

    // Mixed-size / heterogeneous batches: max working set taken regardless of task order.
    {
        upix::detail::U8QueueVramBudget increasing;
        increasing.add_task(100u, 300u);
        increasing.add_task(250u, 900u);
        increasing.add_task(400u, 1500u);
        CHECK(increasing.resident_bytes == 750u);
        CHECK(increasing.max_working_set_bytes == 1500u);
        CHECK(increasing.total_bytes() == 2250u);

        upix::detail::U8QueueVramBudget decreasing;
        decreasing.add_task(400u, 1500u);
        decreasing.add_task(250u, 900u);
        decreasing.add_task(100u, 300u);
        CHECK(decreasing.resident_bytes == 750u);
        CHECK(decreasing.max_working_set_bytes == 1500u);
        CHECK(decreasing.total_bytes() == 2250u);

        upix::detail::U8QueueVramBudget middle_peak;
        middle_peak.add_task(100u, 300u);
        middle_peak.add_task(400u, 1500u);
        middle_peak.add_task(250u, 900u);
        CHECK(middle_peak.resident_bytes == 750u);
        CHECK(middle_peak.max_working_set_bytes == 1500u);
        CHECK(middle_peak.total_bytes() == 2250u);
    }

    return 0;
}

int test_u8_queue_task_resident_bytes() {
    // 256px @ 4x RGB: band_rows=960, out_w=1024, out_h=1024, ring_slots=3, band_count=2.
    // Exact resident bytes = 3 * (960*1024*3 + 960*1024) * 4 + 256*256*3 = 47,382,528.
    const size_t res_256_4x_single = upix::detail::u8_queue_task_resident_bytes(
        256, 256, 1024, 1024, 3, 960, /*base_ring_slots=*/3, /*band_count=*/2, /*task_count=*/1);
    const size_t res_256_4x_multi = upix::detail::u8_queue_task_resident_bytes(
        256, 256, 1024, 1024, 3, 960, /*base_ring_slots=*/3, /*band_count=*/2, /*task_count=*/4);
    CHECK(res_256_4x_single == 47'382'528u);
    CHECK(res_256_4x_multi == res_256_4x_single);

    // When direct-staging layout shaders are disabled (discrete GPU), device-local
    // band_u8_words are included in resident VRAM.
    const size_t res_256_4x_discrete = upix::detail::u8_queue_task_resident_bytes(
        256, 256, 1024, 1024, 3, 960, /*base_ring_slots=*/3, /*band_count=*/2, /*task_count=*/1,
        /*use_direct_staging=*/false);
    const size_t expected_band_u8_bytes = 3u * ((960u * 1024u * 3u + 3u) / 4u) * 4u;
    CHECK(res_256_4x_discrete == res_256_4x_single + expected_band_u8_bytes);

    // Multi-band image (512x1536 @ 4x RGB, tile=256, overlap=16 -> band_rows=960,
    // out_w=2048, out_h=6144, band_count=7, ring_slots=3):
    // Uses 1x ring_slots (3, not 6) and excludes band_u8_words.
    const size_t expected_multiband = 3u * (960u * 2048u * 3u + 960u * 2048u) * 4u + 512u * 1536u * 3u;
    const size_t actual_multiband = upix::detail::u8_queue_task_resident_bytes(
        512, 1536, 2048, 6144, 3, 960, /*base_ring_slots=*/3, /*band_count=*/7, /*task_count=*/4);
    CHECK(actual_multiband == expected_multiband);

    // Single-band clamp: band_rows > out_height clamps max_band_rows to out_height.
    const size_t single_band = upix::detail::u8_queue_task_resident_bytes(
        64, 64, 128, 128, 3, /*band_rows=*/256, /*base_ring_slots=*/2, /*band_count=*/1, /*task_count=*/1);
    const size_t expected_single_band = 2u * (128u * 128u * 3u + 128u * 128u) * 4u + 64u * 64u * 3u;
    CHECK(single_band == expected_single_band);

    return 0;
}

int test_tiered_tile_working_set_and_recommend_tile_size() {
    // 1. Tier mapping by layer_count.
    {
        const auto unknown_tier = upix::detail::tile_working_set_tier_for_layers(0);
        CHECK(unknown_tier.feature_channels == 64u && unknown_tier.live_blobs == 16u);

        const auto compact_tier = upix::detail::tile_working_set_tier_for_layers(48);
        CHECK(compact_tier.feature_channels == 48u && compact_tier.live_blobs == 6u);

        const auto span_tier = upix::detail::tile_working_set_tier_for_layers(199);
        CHECK(span_tier.feature_channels == 48u && span_tier.live_blobs == 6u);

        const auto mid_lo = upix::detail::tile_working_set_tier_for_layers(200);
        CHECK(mid_lo.feature_channels == 64u && mid_lo.live_blobs == 8u);

        const auto mid_hi = upix::detail::tile_working_set_tier_for_layers(599);
        CHECK(mid_hi.feature_channels == 64u && mid_hi.live_blobs == 8u);

        const auto rrdb_lo = upix::detail::tile_working_set_tier_for_layers(600);
        CHECK(rrdb_lo.feature_channels == 64u && rrdb_lo.live_blobs == 16u);

        const auto rrdb_hi = upix::detail::tile_working_set_tier_for_layers(1050);
        CHECK(rrdb_hi.feature_channels == 64u && rrdb_hi.live_blobs == 16u);
    }

    // 2. Working-set byte ordering: compact/SPAN < mid-size < RRDB == unknown.
    {
        const size_t ws_unknown = upix::detail::tile_working_set_bytes_for_layers(256, 16, 2, 3, 0, 0);
        const size_t ws_rrdb = upix::detail::tile_working_set_bytes_for_layers(256, 16, 2, 3, 0, 600);
        const size_t ws_mid = upix::detail::tile_working_set_bytes_for_layers(256, 16, 2, 3, 0, 320);
        const size_t ws_compact = upix::detail::tile_working_set_bytes_for_layers(256, 16, 2, 3, 0, 64);
        CHECK(ws_unknown == 340'733'952u);
        CHECK(ws_rrdb == ws_unknown);
        CHECK(ws_compact < ws_mid);
        CHECK(ws_mid < ws_rrdb);
    }

    // 3. Simulated 2 GB and 4 GB VRAM budgets: compact/SPAN keep larger tiles
    // while heavy RRDB (layer_count >= 600) keeps its 128px cap and exact sizing.
    {
        // 2 GB desktop GPU (2048 MB), prepad=0:
        CHECK(upix::detail::recommend_tile_size(2048, false, /*compact*/ 64, 0) == 192);
        CHECK(upix::detail::recommend_tile_size(2048, false, /*mid*/ 300, 0) == 192);
        CHECK(upix::detail::recommend_tile_size(2048, false, /*RRDB*/ 600, 0) == 128);
        CHECK(upix::detail::recommend_tile_size(2048, false, /*RRDB*/ 1000, 0) == 128);

        // 2 GB desktop GPU with OS/driver reserve (1800 MB) and prepad=16:
        // RRDB formula shrinks 192 -> 96 (256^2 * 4096 / 1MiB = 256MB > 225MB),
        // while compact/SPAN stays at 192 (72MB <= 225MB) and mid stays at 192 (128MB <= 225MB).
        CHECK(upix::detail::recommend_tile_size(1800, false, /*compact*/ 64, 16) == 192);
        CHECK(upix::detail::recommend_tile_size(1800, false, /*mid*/ 300, 16) == 192);
        CHECK(upix::detail::recommend_tile_size(1800, false, /*RRDB*/ 600, 16) == 128);

        // 4 GB desktop GPU (4096 MB):
        CHECK(upix::detail::recommend_tile_size(4096, false, /*compact*/ 64, 0) == 256);
        CHECK(upix::detail::recommend_tile_size(4096, false, /*mid*/ 300, 0) == 256);
        CHECK(upix::detail::recommend_tile_size(4096, false, /*RRDB*/ 600, 0) == 128);
        CHECK(upix::detail::recommend_tile_size(4096, false, /*RRDB*/ 1000, 0) == 128);

        // 4 GB desktop GPU with prepad=48 (or 3 GB GPU with prepad=16):
        // RRDB working set would halve 256 -> 128, while compact/SPAN preserves 256.
        CHECK(upix::detail::recommend_tile_size(4096, false, /*compact*/ 64, 48) == 256);
        CHECK(upix::detail::recommend_tile_size(3072, false, /*compact*/ 64, 16) == 256);
        CHECK(upix::detail::recommend_tile_size(3072, false, /*mid*/ 300, 16) == 256);
        CHECK(upix::detail::recommend_tile_size(3072, false, /*RRDB*/ 600, 16) == 128);

        // 8 GB desktop GPU: compact/SPAN get 384, RRDB still capped at 128.
        CHECK(upix::detail::recommend_tile_size(8192, false, /*compact*/ 64, 0) == 384);
        CHECK(upix::detail::recommend_tile_size(8192, false, /*RRDB*/ 600, 0) == 128);
    }

    return 0;
}

int test_should_use_direct_staging_shaders_from() {
    // Discrete GPU (type == 0): disabled even if a ReBAR / host-visible
    // device-local memory type is exposed.
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(0, false, nullptr));
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(0, true, nullptr));

    // Integrated GPU (type == 1): enabled only when unified memory is present.
    CHECK(upix::detail::should_use_direct_staging_shaders_from(1, true, nullptr));
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(1, false, nullptr));

    // Virtual GPU (type == 2) and CPU / llvmpipe (type == 3): disabled by default.
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(2, true, nullptr));
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(3, true, nullptr));

    // Diagnostic environment overrides UPIX_GPU_DIRECT_STAGING=0 / 1.
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(1, true, "0"));
    CHECK(upix::detail::should_use_direct_staging_shaders_from(0, false, "1"));
    CHECK(upix::detail::should_use_direct_staging_shaders_from(3, false, "1"));
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(0, true, "0"));

    // Empty or malformed override strings fall back to the device policy.
    CHECK(upix::detail::should_use_direct_staging_shaders_from(1, true, ""));
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(0, true, ""));
    CHECK(upix::detail::should_use_direct_staging_shaders_from(1, true, "2"));
    CHECK(!upix::detail::should_use_direct_staging_shaders_from(0, true, "true"));
    CHECK(upix::detail::should_use_direct_staging_shaders_from(1, true, "01"));

    return 0;
}

} // namespace

int main() {
    if (test_compute_tile_pad() != 0) return 1;
    if (test_extract_tile_hwc_float() != 0) return 1;
    if (test_extract_tile_hwc_u8() != 0) return 1;
    if (test_batch_prefetch() != 0) return 1;
    if (test_partition_disjoint_tile_passes() != 0) return 1;
    if (test_max_tiles_per_submit_for_heap() != 0) return 1;
    if (test_make_blend_tile_params() != 0) return 1;
    if (test_report_tile_progress() != 0) return 1;
    if (test_run_prefetched_tile_batches() != 0) return 1;
    if (test_u8_queue_band_ring_slots() != 0) return 1;
    if (test_u8_queue_vram_budget() != 0) return 1;
    if (test_u8_queue_task_resident_bytes() != 0) return 1;
    if (test_tiered_tile_working_set_and_recommend_tile_size() != 0) return 1;
    if (test_should_use_direct_staging_shaders_from() != 0) return 1;
    std::println("test_ncnn_pipeline_helpers: all OK");
    return 0;
}
