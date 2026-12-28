// CPU tile layout conversion parity (pixel-outer vs channel-outer reference)
// and per-engine CPU scratch buffer reuse / unload release contract.
//
// Built as `test_ncnn_cpu_tile_layout_reuse`.
#include "core/ncnn_engine_impl.hpp"

#include <allocator.h>
#include <mat.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using upix::DeviceType;
using upix::NCNNEngineImpl;
using upix::detail::acquire_reusable_cpu_mat;
using upix::detail::pack_hwc_to_planar;
using upix::detail::unpack_planar_to_hwc;

namespace {

int check_fail(const char* what, const char* file, int line) {
    std::fprintf(stderr, "FAIL: %s:%d: %s\n", file, line, what);
    return 1;
}

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            return check_fail(#cond, __FILE__, __LINE__);                                                              \
        }                                                                                                              \
    } while (0)

void reference_pack_hwc_to_planar(const float* input, ncnn::Mat& dst, int width, int height, int channels) {
    const auto width_u = static_cast<size_t>(width);
    const auto channels_u = static_cast<size_t>(channels);
    for (int c = 0; c < channels; ++c) {
        float* dst_ch = dst.channel(c);
        for (int h = 0; h < height; ++h) {
            for (int w = 0; w < width; ++w) {
                const size_t src_idx =
                    (static_cast<size_t>(h) * width_u + static_cast<size_t>(w)) * channels_u + static_cast<size_t>(c);
                const size_t dst_idx = static_cast<size_t>(h) * width_u + static_cast<size_t>(w);
                dst_ch[dst_idx] = input[src_idx];
            }
        }
    }
}

void reference_unpack_planar_to_hwc(const ncnn::Mat& src, float* output, int out_width, int out_height, int channels) {
    const auto out_w_u = static_cast<size_t>(out_width);
    const auto src_w_u = static_cast<size_t>(src.w);
    const auto channels_u = static_cast<size_t>(channels);
    for (int c = 0; c < channels; ++c) {
        const float* src_ch = src.channel(c);
        for (int h = 0; h < out_height; ++h) {
            for (int w = 0; w < out_width; ++w) {
                const size_t dst_idx =
                    (static_cast<size_t>(h) * out_w_u + static_cast<size_t>(w)) * channels_u + static_cast<size_t>(c);
                const size_t src_idx = static_cast<size_t>(h) * src_w_u + static_cast<size_t>(w);
                output[dst_idx] = src_ch[src_idx];
            }
        }
    }
}

int test_layout_parity_case(int width, int height, int channels, int pad_right, int pad_bottom) {
    const size_t in_count = static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
    std::vector<float> input(in_count);
    for (size_t i = 0; i < in_count; ++i) {
        input[i] = static_cast<float>((i * 37 + 11) % 257) / 256.0f;
    }

    ncnn::Mat actual_mat(width, height, channels);
    ncnn::Mat ref_mat(width, height, channels);
    CHECK(!actual_mat.empty() && !ref_mat.empty());

    pack_hwc_to_planar(input.data(), actual_mat, width, height, channels);
    reference_pack_hwc_to_planar(input.data(), ref_mat, width, height, channels);

    const size_t plane_elems = static_cast<size_t>(width) * static_cast<size_t>(height);
    for (int c = 0; c < channels; ++c) {
        const float* a = actual_mat.channel(c);
        const float* r = ref_mat.channel(c);
        for (size_t i = 0; i < plane_elems; ++i) {
            CHECK(a[i] == r[i]);
        }
    }

    // Build a possibly larger planar Mat to exercise cropped unpacking
    // (out.w > expected_out_width or out.h > expected_out_height).
    const int padded_w = width + pad_right;
    const int padded_h = height + pad_bottom;
    ncnn::Mat planar_out(padded_w, padded_h, channels);
    CHECK(!planar_out.empty());
    for (int c = 0; c < channels; ++c) {
        float* plane = planar_out.channel(c);
        for (int h = 0; h < padded_h; ++h) {
            for (int w = 0; w < padded_w; ++w) {
                const size_t idx = static_cast<size_t>(h) * static_cast<size_t>(padded_w) + static_cast<size_t>(w);
                plane[idx] = static_cast<float>(c * 10000 + h * 100 + w) * 0.001f;
            }
        }
    }

    std::vector<float> actual_out(in_count, -1.0f);
    std::vector<float> ref_out(in_count, -2.0f);
    unpack_planar_to_hwc(planar_out, actual_out.data(), width, height, channels);
    reference_unpack_planar_to_hwc(planar_out, ref_out.data(), width, height, channels);

    for (size_t i = 0; i < in_count; ++i) {
        CHECK(actual_out[i] == ref_out[i]);
    }
    return 0;
}

int test_scratch_mat_reuse_helper() {
    ncnn::UnlockedPoolAllocator pool;
    ncnn::Mat scratch;

    // 1. Initial allocation.
    CHECK(acquire_reusable_cpu_mat(scratch, 16, 12, 3, &pool));
    CHECK(scratch.w == 16 && scratch.h == 12 && scratch.c == 3);
    CHECK(scratch.allocator == &pool);
    CHECK(scratch.refcount != nullptr && *scratch.refcount == 1);
    const void* first_ptr = scratch.data;

    // 2. Repeated same-size call with refcount == 1 reuses exact pointer.
    CHECK(acquire_reusable_cpu_mat(scratch, 16, 12, 3, &pool));
    CHECK(scratch.data == first_ptr);

    // 3. Shared ownership (refcount > 1) allocates a fresh Mat without
    //    clobbering the alias.
    scratch.channel(0)[0] = 42.5f;
    ncnn::Mat alias = scratch;
    CHECK(*scratch.refcount == 2);
    CHECK(acquire_reusable_cpu_mat(scratch, 16, 12, 3, &pool));
    CHECK(scratch.data != alias.data);
    CHECK(*scratch.refcount == 1);
    CHECK(*alias.refcount == 1);
    scratch.channel(0)[0] = 99.0f;
    CHECK(alias.channel(0)[0] == 42.5f);
    alias.release();

    // 4. Dimension change (edge tile) updates dimensions cleanly.
    CHECK(acquire_reusable_cpu_mat(scratch, 9, 12, 3, &pool));
    CHECK(scratch.w == 9 && scratch.h == 12 && scratch.c == 3);
    CHECK(*scratch.refcount == 1);

    scratch.release();
    pool.clear();
    return 0;
}

int test_engine_cpu_scratch_reuse_and_unload() {
    // Write a minimal weightless 2x bilinear Interp model in /tmp so we can
    // exercise NCNNEngineImpl::load_model, process, process_batch, and
    // unload_model on CPU without external model weights.
    const auto tmp_dir = std::filesystem::temp_directory_path();
    const auto param_path = tmp_dir / "upix_test_cpu_tile_interp2x.param";
    const auto bin_path = tmp_dir / "upix_test_cpu_tile_interp2x.bin";
    {
        std::ofstream pf(param_path);
        pf << "7767517\n"
           << "2 2\n"
           << "Input            data             0 1 data\n"
           << "Interp           up               1 1 data output 0=2 1=2.0 2=2.0\n";
    }
    { std::ofstream bf(bin_path, std::ios::binary); }

    auto cleanup = [&]() {
        std::error_code ec;
        std::filesystem::remove(param_path, ec);
        std::filesystem::remove(bin_path, ec);
    };

    NCNNEngineImpl engine;
    auto init_res = engine.initialize(DeviceType::CPU);
    if (!init_res.has_value()) {
        cleanup();
        return check_fail("engine.initialize(CPU) failed", __FILE__, __LINE__);
    }
    auto load_res = engine.load_model(param_path.string(), bin_path.string());
    if (!load_res.has_value()) {
        cleanup();
        return check_fail("engine.load_model failed", __FILE__, __LINE__);
    }
    if (engine.get_scale_factor() != 2) {
        cleanup();
        return check_fail("expected scale_factor == 2", __FILE__, __LINE__);
    }

    const std::atomic<bool> cancel{false};
    const int w = 16;
    const int h = 12;
    const int c = 3;
    std::vector<float> in1(static_cast<size_t>(w * h * c), 0.25f);
    std::vector<float> in2(static_cast<size_t>(w * h * c), 0.75f);
    std::vector<float> out1(static_cast<size_t>(w * 2 * h * 2 * c), 0.0f);
    std::vector<float> out2(static_cast<size_t>(w * 2 * h * 2 * c), 0.0f);

    // First same-size tile populates cpu_input_scratch_.
    auto p1 = engine.process(in1.data(), out1.data(), w, h, c, cancel);
    if (!p1.has_value()) {
        cleanup();
        return check_fail("first process() failed", __FILE__, __LINE__);
    }
    const void* ptr1 = engine.cpu_input_scratch_data();
    CHECK(ptr1 != nullptr);
    for (float v : out1) {
        CHECK(std::fabs(v - 0.25f) < 1e-5f);
    }

    // Second same-size tile must reuse the exact same scratch input buffer.
    auto p2 = engine.process(in2.data(), out2.data(), w, h, c, cancel);
    if (!p2.has_value()) {
        cleanup();
        return check_fail("second process() failed", __FILE__, __LINE__);
    }
    const void* ptr2 = engine.cpu_input_scratch_data();
    CHECK(ptr2 == ptr1);
    for (float v : out2) {
        CHECK(std::fabs(v - 0.75f) < 1e-5f);
    }

    // Different-size edge tile succeeds and updates scratch dimensions.
    const int edge_w = 10;
    const int edge_h = 12;
    std::vector<float> edge_in(static_cast<size_t>(edge_w * edge_h * c), 0.5f);
    std::vector<float> edge_out(static_cast<size_t>(edge_w * 2 * edge_h * 2 * c), 0.0f);
    auto p_edge = engine.process(edge_in.data(), edge_out.data(), edge_w, edge_h, c, cancel);
    if (!p_edge.has_value()) {
        cleanup();
        return check_fail("edge tile process() failed", __FILE__, __LINE__);
    }
    for (float v : edge_out) {
        CHECK(std::fabs(v - 0.5f) < 1e-5f);
    }

    // Batch processing on CPU must match single-tile outputs cleanly.
    std::vector<float> batch_out1(out1.size(), 0.0f);
    std::vector<float> batch_out2(out2.size(), 0.0f);
    auto p_batch =
        engine.process_batch({in1.data(), in2.data()}, {batch_out1.data(), batch_out2.data()}, w, h, c, cancel);
    if (!p_batch.has_value()) {
        cleanup();
        return check_fail("CPU process_batch() failed", __FILE__, __LINE__);
    }
    for (size_t i = 0; i < out1.size(); ++i) {
        CHECK(batch_out1[i] == out1[i]);
        CHECK(batch_out2[i] == out2[i]);
    }

    // unload_model() must release cached CPU scratch memory.
    engine.unload_model();
    CHECK(engine.cpu_input_scratch_data() == nullptr);
    CHECK(engine.cpu_padded_scratch_data() == nullptr);

    cleanup();
    return 0;
}

} // namespace

int main() {
    // 1. Pixel-outer layout parity vs channel-outer reference.
    if (int rc = test_layout_parity_case(16, 12, 3, 0, 0); rc != 0) return rc;
    if (int rc = test_layout_parity_case(13, 7, 3, 5, 3); rc != 0) return rc;
    if (int rc = test_layout_parity_case(17, 9, 4, 0, 0); rc != 0) return rc;
    if (int rc = test_layout_parity_case(11, 5, 4, 4, 2); rc != 0) return rc;
    if (int rc = test_layout_parity_case(9, 6, 1, 3, 1); rc != 0) return rc;

    // 2. Reusable CPU Mat helper contract.
    if (int rc = test_scratch_mat_reuse_helper(); rc != 0) return rc;

    // 3. End-to-end NCNNEngineImpl CPU scratch reuse & unload release.
    if (int rc = test_engine_cpu_scratch_reuse_and_unload(); rc != 0) return rc;

    std::puts("PASS: test_ncnn_cpu_tile_layout_reuse");
    return 0;
}
