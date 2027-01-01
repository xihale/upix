// Float GPU tile pipeline unit tests:
//   1. Overlap band-ring parity vs CPU reference (standard and TTA modes),
//      including partial trailing bands (rows < band_rows) and 3-band ring wrap
//      (band_count > ring_slots).
//   2. Multi-layer model overlapping chunks (verifies double-buffered
//      chunk_cmds[0]/[1] and slot_vk_ctx[0]/[1] do not alias intermediate maps).
//   3. Consecutive-call runtime pool reuse and run-to-run determinism.
//   4. Empty regions handling and monotonic progress callback reporting.
//   5. unload_model() teardown and reload recovery.
//   6. WatchdogSubmitter stall detach/leak in an isolated child process
//      (UPIX_TEST_INJECT_FLOAT_TILE_SUBMIT_STALL=1).
//
// Built as `test_gpu_float_tile_pipeline`.
#include "core/engine.hpp"
#include "core/ncnn_gpu_pipeline_internal.hpp"
#include "core/tile_processor.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace upix;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond);                                         \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

namespace {

void set_env_var(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

struct ScopedEnv {
    std::string name;
    bool had_old = false;
    std::string old_val;

    explicit ScopedEnv(const char* n) : name(n) {
        const char* cur = std::getenv(n);
        if (cur != nullptr) {
            had_old = true;
            old_val = cur;
        }
    }

    ~ScopedEnv() { set_env_var(name.c_str(), had_old ? old_val.c_str() : nullptr); }
};

struct SyntheticModelFiles {
    fs::path dir;
    std::string param_path;
    std::string bin_path;

    explicit SyntheticModelFiles(bool multi_layer = false) {
        const auto uniq = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::string tag = multi_layer ? "multilayer_" : "plain_";
        dir = fs::temp_directory_path() / ("upix_test_float_tile_" + tag + std::to_string(uniq));
        fs::create_directories(dir);
        param_path = (dir / "interp2x.param").string();
        bin_path = (dir / "interp2x.bin").string();

        std::ofstream pf(param_path);
        if (multi_layer) {
            pf << "7767517\n"
               << "7 8\n"
               << "Input            data             0 1 data\n"
               << "Interp           up1              1 1 data up1 0=2 1=2.0 2=2.0\n"
               << "Split            split1           1 2 up1 s0 s1\n"
               << "Pooling          pool1            1 1 s0 p1 0=1 1=3 2=1 3=1\n"
               << "UnaryOp          sq1              1 1 s1 u1 0=4\n"
               << "Eltwise          mix1             2 1 p1 u1 m1 0=1 1=2,0.5,0.5\n"
               << "Clip             clip1            1 1 m1 output 0=0.0 1=1.0\n";
        } else {
            pf << "7767517\n"
               << "2 2\n"
               << "Input            data             0 1 data\n"
               << "Interp           up               1 1 data output 0=1 1=2.0 2=2.0\n";
        }
        pf.close();

        std::ofstream bf(bin_path, std::ios::binary);
        bf.close();
    }

    ~SyntheticModelFiles() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

std::vector<float> make_float_image(int w, int h, int c, int seed) {
    std::vector<float> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(c));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx =
                (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * static_cast<size_t>(c);
            for (int ch = 0; ch < c; ++ch) {
                const uint8_t v = static_cast<uint8_t>((x * 13 + y * 29 + ch * 53 + seed * 17) & 0xFF);
                buf[idx + static_cast<size_t>(ch)] = static_cast<float>(v) / 255.0f;
            }
        }
    }
    return buf;
}

float max_abs_diff_f32(const std::vector<float>& a, const std::vector<float>& b) {
    CHECK(a.size() == b.size());
    float worst = 0.0f;
    for (size_t i = 0; i < a.size(); ++i) {
        worst = std::max(worst, std::fabs(a[i] - b[i]));
    }
    return worst;
}

float max_abs_diff_f32_interior(const std::vector<float>& a, const std::vector<float>& b, int w, int h, int c,
                                int border) {
    CHECK(a.size() == b.size());
    float worst = 0.0f;
    for (int y = border; y < h - border; ++y) {
        for (int x = border; x < w - border; ++x) {
            const size_t base =
                (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * static_cast<size_t>(c);
            for (int ch = 0; ch < c; ++ch) {
                worst =
                    std::max(worst, std::fabs(a[base + static_cast<size_t>(ch)] - b[base + static_cast<size_t>(ch)]));
            }
        }
    }
    return worst;
}

#if NCNN_VULKAN && !defined(_WIN32)
int run_stall_child_worker(const char* param_path, const char* bin_path) {
    set_env_var("UPIX_TEST_INJECT_FLOAT_TILE_SUBMIT_STALL", "1");
    set_env_var("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "1");
    auto child_eng = create_ncnn_engine();
    if (!child_eng->initialize(DeviceType::GPU_VULKAN).has_value()) {
        return 10;
    }
    if (!child_eng->load_model(param_path, bin_path).has_value()) {
        return 11;
    }
    const std::atomic<bool> no_cancel{false};
    TileConfig tile_cfg{32, 4, 1};
    auto input = make_float_image(48, 70, 3, 1);
    auto regions = TileProcessor{}.compute_tile_layout(48, 70, tile_cfg);
    std::vector<float> out(static_cast<size_t>(48 * 2) * static_cast<size_t>(70 * 2) * 3, -1.0f);
    auto stall_res =
        child_eng->process_tiles_gpu(input.data(), out.data(), 48, 70, 3, regions, tile_cfg, {}, no_cancel);
    if (stall_res.has_value() || stall_res.error().code != kErrSubmitStalled || !stall_res.error().submit_stalled) {
        return 12;
    }
    // Teardown must not hang even though the stalled context was detached and leaked.
    child_eng->unload_model();
    return 0;
}
#endif

#if NCNN_VULKAN
void test_vulkan_float_tile_band_ring(const char* self_exe) {
    (void)self_exe;
    auto gpu_engine = create_ncnn_engine();
    auto devices = gpu_engine->list_devices();
    bool has_gpu = false;
    for (const auto& d : devices) {
        if (d.type == DeviceType::GPU_VULKAN) {
            has_gpu = true;
            break;
        }
    }
    if (!has_gpu) {
        std::println("SKIP: no Vulkan device available");
        return;
    }

    auto cpu_engine = create_ncnn_engine();
    CHECK(cpu_engine->initialize(DeviceType::CPU).has_value());

    ScopedEnv save_staging("UPIX_GPU_STAGING_BUDGET_MB");
    set_env_var("UPIX_GPU_STAGING_BUDGET_MB", "32");
    detail::reset_gpu_env_budget_caches();

    SyntheticModelFiles plain_model(/*multi_layer=*/false);
    CHECK(gpu_engine->initialize(DeviceType::GPU_VULKAN).has_value());
    CHECK(gpu_engine->load_model(plain_model.param_path, plain_model.bin_path).has_value());
    CHECK(cpu_engine->load_model(plain_model.param_path, plain_model.bin_path).has_value());
    CHECK(gpu_engine->supports_gpu_tile_pipeline());
    CHECK(gpu_engine->get_scale_factor() == 2);

    const std::atomic<bool> no_cancel{false};
    constexpr int kScale = 2;

    // 1. Empty regions contract: zeroes caller output cleanly.
    {
        constexpr int kW = 16;
        constexpr int kH = 16;
        auto in = make_float_image(kW, kH, 3, 1);
        std::vector<float> out(static_cast<size_t>(kW * kScale) * (kH * kScale) * 3u, 0.75f);
        std::vector<TileRegion> empty_regions;
        TileConfig cfg{32, 8, 1};
        CHECK(gpu_engine->process_tiles_gpu(in.data(), out.data(), kW, kH, 3, empty_regions, cfg, {}, no_cancel)
                  .has_value());
        CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 0.0f; }));
    }

    // 2. Partial trailing bands + consecutive-call pool reuse + progress callbacks.
    {
        struct Case {
            int w;
            int h;
            int tile_size;
            int overlap;
            int seed;
        };
        const std::vector<Case> cases = {
            {48, 70, 32, 4, 1},  // partial trailing band (140 % 56 = 28)
            {57, 43, 32, 8, 2},  // odd dims + partial trailing band (86 % 48 = 38)
            {96, 176, 64, 8, 3}, // 3-band ring wrap on a 2-slot ring (352 / 112 -> 4 bands)
            {128, 96, 16, 4, 4}, // many small tiles spanning multiple chunks sharing row bands
        };

        for (const auto& cs : cases) {
            TileConfig cfg{cs.tile_size, cs.overlap, 1};
            const auto in = make_float_image(cs.w, cs.h, 3, cs.seed);
            const auto regions = TileProcessor{}.compute_tile_layout(cs.w, cs.h, cfg);
            const size_t out_elems = static_cast<size_t>(cs.w * kScale) * static_cast<size_t>(cs.h * kScale) * 3u;

            std::vector<float> cpu_ref(out_elems, 0.0f);
            CHECK(TileProcessor{}
                      .process_image(in.data(), cpu_ref.data(), cs.w, cs.h, 3, *cpu_engine, cfg, {}, no_cancel)
                      .has_value());

            const auto caller_tid = std::this_thread::get_id();
            std::vector<float> first_run;
            for (int round = 0; round < 3; ++round) {
                std::vector<float> gpu_out(out_elems, -1.0f);
                int last_completed = 0;
                int callback_count = 0;
                bool saw_async_publisher_thread = false;
                auto res = gpu_engine->process_tiles_gpu(
                    in.data(), gpu_out.data(), cs.w, cs.h, 3, regions, cfg,
                    [&](const ProcessingProgress& p) {
                        CHECK(p.completed_tiles == last_completed + 1);
                        CHECK(p.total_tiles == static_cast<int>(regions.size()));
                        const auto& expected_region = regions[static_cast<size_t>(p.completed_tiles - 1)];
                        CHECK(p.current_tile_x == static_cast<uint32_t>(expected_region.x));
                        CHECK(p.current_tile_y == static_cast<uint32_t>(expected_region.y));
                        if (std::this_thread::get_id() != caller_tid) {
                            saw_async_publisher_thread = true;
                        }
                        last_completed = p.completed_tiles;
                        callback_count++;
                    },
                    no_cancel);
                CHECK(res.has_value());
                CHECK(last_completed == static_cast<int>(regions.size()));
                CHECK(callback_count == static_cast<int>(regions.size()));
                CHECK(saw_async_publisher_thread);

                const float diff = max_abs_diff_f32(gpu_out, cpu_ref);
                CHECK(diff < 0.005f);
                if (round == 0) {
                    first_run = std::move(gpu_out);
                } else {
                    CHECK(gpu_out == first_run);
                }
            }
        }
        std::println("1. partial trailing bands, ring wrap, async progress, and consecutive pool reuse: OK");
    }

    // 3. unload_model() teardown and reload recovery.
    {
        gpu_engine->unload_model();
        CHECK(gpu_engine->load_model(plain_model.param_path, plain_model.bin_path).has_value());

        constexpr int kW = 48;
        constexpr int kH = 70;
        TileConfig cfg{32, 4, 1};
        const auto in = make_float_image(kW, kH, 3, 9);
        const auto regions = TileProcessor{}.compute_tile_layout(kW, kH, cfg);
        const size_t out_elems = static_cast<size_t>(kW * kScale) * (kH * kScale) * 3u;
        std::vector<float> cpu_ref(out_elems, 0.0f);
        std::vector<float> gpu_out(out_elems, -1.0f);
        CHECK(TileProcessor{}
                  .process_image(in.data(), cpu_ref.data(), kW, kH, 3, *cpu_engine, cfg, {}, no_cancel)
                  .has_value());
        CHECK(gpu_engine->process_tiles_gpu(in.data(), gpu_out.data(), kW, kH, 3, regions, cfg, {}, no_cancel)
                  .has_value());
        CHECK(max_abs_diff_f32(gpu_out, cpu_ref) < 0.005f);
        std::println("2. unload_model() teardown and reload: OK");
    }

    // 4. Multi-layer model overlapping chunks (standard + TTA with overlap > 0):
    //    verifies chunk_cmds[0]/[1] and slot_vk_ctx[0]/[1] do not alias
    //    intermediate feature maps across concurrent double-buffered chunks.
    {
        SyntheticModelFiles multi_model(/*multi_layer=*/true);
        gpu_engine->unload_model();
        cpu_engine->unload_model();
        CHECK(gpu_engine->load_model(multi_model.param_path, multi_model.bin_path).has_value());
        CHECK(cpu_engine->load_model(multi_model.param_path, multi_model.bin_path).has_value());

        constexpr int kW = 80;
        constexpr int kH = 98; // partial trailing band with tile=32, overlap=8
        const auto in = make_float_image(kW, kH, 3, 19);
        const size_t out_elems = static_cast<size_t>(kW * kScale) * (kH * kScale) * 3u;

        for (bool tta_mode : {false, true}) {
            TileConfig cfg{32, 8, 1};
            cfg.tta_mode = tta_mode;
            const auto regions = TileProcessor{}.compute_tile_layout(kW, kH, cfg);

            std::vector<float> cpu_ref(out_elems, 0.0f);
            CHECK(TileProcessor{}
                      .process_image(in.data(), cpu_ref.data(), kW, kH, 3, *cpu_engine, cfg, {}, no_cancel)
                      .has_value());

            std::vector<float> gpu_run1(out_elems, -1.0f);
            std::vector<float> gpu_run2(out_elems, -1.0f);
            CHECK(gpu_engine->process_tiles_gpu(in.data(), gpu_run1.data(), kW, kH, 3, regions, cfg, {}, no_cancel)
                      .has_value());
            CHECK(gpu_engine->process_tiles_gpu(in.data(), gpu_run2.data(), kW, kH, 3, regions, cfg, {}, no_cancel)
                      .has_value());
            CHECK(gpu_run1 == gpu_run2);

            const float diff = max_abs_diff_f32_interior(gpu_run1, cpu_ref, kW * kScale, kH * kScale, 3, 4);
            std::println("  multi-layer tta={} interiorMaxDiff={:.6f}", tta_mode ? "on" : "off", diff);
            CHECK(diff < 0.01f);
        }
        std::println("3. multi-layer overlapping chunks (standard + TTA): OK");
    }

    // 4b. RowBandSinkF32 streaming parity + strict top-to-bottom band ordering (output_data = nullptr).
    {
        constexpr int kW = 80;
        constexpr int kH = 98;
        TileConfig cfg{32, 8, 1};
        const auto in = make_float_image(kW, kH, 3, 23);
        const auto regions = TileProcessor{}.compute_tile_layout(kW, kH, cfg);
        const int out_w = kW * kScale;
        const int out_h = kH * kScale;
        const size_t out_elems = static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 3u;

        std::vector<float> buffered(out_elems, -1.0f);
        CHECK(gpu_engine->process_tiles_gpu(in.data(), buffered.data(), kW, kH, 3, regions, cfg, {}, no_cancel)
                  .has_value());

        std::vector<float> streamed(out_elems, -2.0f);
        int expected_y = 0;
        int bands = 0;
        RowBandSinkF32 sink = [&](int y0, int rows, const float* data) {
            CHECK(y0 == expected_y);
            CHECK(rows > 0 && y0 + rows <= out_h);
            CHECK(data != nullptr);
            const size_t row_elems = static_cast<size_t>(out_w) * 3u;
            std::copy_n(data, static_cast<size_t>(rows) * row_elems,
                        streamed.data() + static_cast<size_t>(y0) * row_elems);
            expected_y += rows;
            ++bands;
        };
        CHECK(gpu_engine
                  ->process_tiles_gpu(in.data(), nullptr, kW, kH, 3, regions, cfg, {}, no_cancel, std::move(sink))
                  .has_value());
        CHECK(expected_y == out_h);
        CHECK(bands > 1);
        CHECK(streamed == buffered);
        std::println("3b. RowBandSinkF32 band ordering and buffered parity: OK");
    }

    // 4c. 4-channel float input (input_channels = 4, channels = 3) across GPU
    //     crop (standard + TTA) and CPU-crop fallback against CPU reference.
    {
        constexpr int kW = 64;
        constexpr int kH = 50;
        const auto rgba_in = make_float_image(kW, kH, 4, 31);
        std::vector<float> rgb_in(static_cast<size_t>(kW) * static_cast<size_t>(kH) * 3u);
        for (size_t i = 0; i < static_cast<size_t>(kW) * static_cast<size_t>(kH); ++i) {
            rgb_in[i * 3u + 0] = rgba_in[i * 4u + 0];
            rgb_in[i * 3u + 1] = rgba_in[i * 4u + 1];
            rgb_in[i * 3u + 2] = rgba_in[i * 4u + 2];
        }
        const int out_w = kW * kScale;
        const int out_h = kH * kScale;
        const size_t out_rgb_elems = static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 3u;

        // Invalid input_channels < channels must be rejected.
        {
            TileConfig cfg{32, 8, 1};
            const auto regions = TileProcessor{}.compute_tile_layout(kW, kH, cfg);
            std::vector<float> dummy(out_rgb_elems, 0.0f);
            auto bad = gpu_engine->process_tiles_gpu(
                rgba_in.data(), dummy.data(), kW, kH, 3, regions, cfg, {}, no_cancel, {}, /*input_channels=*/2);
            CHECK(!bad.has_value());
            CHECK(bad.error().code == 202);
        }

        for (bool tta_mode : {false, true}) {
            TileConfig cfg{32, 8, 1};
            cfg.tta_mode = tta_mode;
            const auto regions = TileProcessor{}.compute_tile_layout(kW, kH, cfg);

            std::vector<float> cpu_ref(out_rgb_elems, 0.0f);
            CHECK(TileProcessor{}
                      .process_image(rgb_in.data(), cpu_ref.data(), kW, kH, 3, *cpu_engine, cfg, {}, no_cancel)
                      .has_value());

            std::vector<float> gpu_out_rgba_in(out_rgb_elems, -1.0f);
            CHECK(gpu_engine
                      ->process_tiles_gpu(rgba_in.data(), gpu_out_rgba_in.data(), kW, kH, 3, regions, cfg, {},
                                          no_cancel, {}, /*input_channels=*/4)
                      .has_value());

            std::vector<float> gpu_out_rgb_in(out_rgb_elems, -2.0f);
            CHECK(gpu_engine
                      ->process_tiles_gpu(rgb_in.data(), gpu_out_rgb_in.data(), kW, kH, 3, regions, cfg, {}, no_cancel)
                      .has_value());

            const float diff_cpu = max_abs_diff_f32_interior(gpu_out_rgba_in, cpu_ref, out_w, out_h, 3, 4);
            const float diff_gpu = max_abs_diff_f32(gpu_out_rgba_in, gpu_out_rgb_in);
            std::println("  float4->rgb3 GPU crop tta={} interiorCpuDiff={:.6f} gpuRgbDiff={:.6f}",
                         tta_mode ? "on" : "off", diff_cpu, diff_gpu);
            CHECK(diff_cpu < 0.01f);
            CHECK(diff_gpu < 1e-5f);
        }

        // CPU-crop fallback path with input_channels = 4, channels = 3.
        {
            ScopedEnv force_cpu_crop("UPIX_TEST_FORCE_FLOAT_CPU_CROP");
            set_env_var("UPIX_TEST_FORCE_FLOAT_CPU_CROP", "1");

            TileConfig cfg{32, 8, 1};
            const auto regions = TileProcessor{}.compute_tile_layout(kW, kH, cfg);

            std::vector<float> cpu_ref(out_rgb_elems, 0.0f);
            CHECK(TileProcessor{}
                      .process_image(rgb_in.data(), cpu_ref.data(), kW, kH, 3, *cpu_engine, cfg, {}, no_cancel)
                      .has_value());

            std::vector<float> gpu_cpu_crop_out(out_rgb_elems, -1.0f);
            CHECK(gpu_engine
                      ->process_tiles_gpu(rgba_in.data(), gpu_cpu_crop_out.data(), kW, kH, 3, regions, cfg, {},
                                          no_cancel, {}, /*input_channels=*/4)
                      .has_value());

            const float diff_cpu = max_abs_diff_f32_interior(gpu_cpu_crop_out, cpu_ref, out_w, out_h, 3, 4);
            std::println("  float4->rgb3 CPU-crop fallback interiorCpuDiff={:.6f}", diff_cpu);
            CHECK(diff_cpu < 0.01f);
        }

        // End-to-end TileProcessor::process_image with 4-channel float RGBA on
        // 3-channel Vulkan model matches CPU reference.
        {
            TileConfig cfg{32, 8, 1};
            const size_t out_rgba_elems = static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 4u;
            std::vector<float> cpu_rgba_ref(out_rgba_elems, 0.0f);
            std::vector<float> gpu_rgba_out(out_rgba_elems, -1.0f);
            CHECK(TileProcessor{}
                      .process_image(rgba_in.data(), cpu_rgba_ref.data(), kW, kH, 4, *cpu_engine, cfg, {}, no_cancel)
                      .has_value());
            CHECK(TileProcessor{}
                      .process_image(rgba_in.data(), gpu_rgba_out.data(), kW, kH, 4, *gpu_engine, cfg, {}, no_cancel)
                      .has_value());
            const float diff = max_abs_diff_f32_interior(gpu_rgba_out, cpu_rgba_ref, out_w, out_h, 4, 4);
            std::println("  TileProcessor::process_image float4 RGBA interiorCpuDiff={:.6f}", diff);
            CHECK(diff < 0.01f);
        }
        std::println("3c. float4 input_channels=4 (GPU crop standard/TTA, CPU-crop fallback, TileProcessor): OK");
    }

    // 4d. UPIX_GPU_DIRECT_STAGING=0 (in-place normalize + record_clone) vs
    //     UPIX_GPU_DIRECT_STAGING=1 (direct staging via kNormalizeByWeightToDstComp)
    //     parity for RGB and RGBA inputs, including partial trailing bands
    //     where band_elems < band_acc_elems and RowBandSinkF32 streaming.
    {
        ScopedEnv save_direct_staging("UPIX_GPU_DIRECT_STAGING");
        constexpr int kW = 57;
        constexpr int kH = 70; // 140 output rows; with tile=32, overlap=4, band_rows=56 -> partial final band (28 rows)
        TileConfig cfg{32, 4, 1};
        const auto regions = TileProcessor{}.compute_tile_layout(kW, kH, cfg);
        const int out_w = kW * kScale;
        const int out_h = kH * kScale;

        for (int ch : {3, 4}) {
            const auto in = make_float_image(kW, kH, ch, 31 + ch);
            const size_t out_elems = static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * static_cast<size_t>(ch);

            std::vector<float> cpu_ref(out_elems, 0.0f);
            CHECK(TileProcessor{}
                      .process_image(in.data(), cpu_ref.data(), kW, kH, ch, *cpu_engine, cfg, {}, no_cancel)
                      .has_value());

            set_env_var("UPIX_GPU_DIRECT_STAGING", "0");
            std::vector<float> discrete_buf(out_elems, -1.0f);
            CHECK(gpu_engine->process_tiles_gpu(in.data(), discrete_buf.data(), kW, kH, ch, regions, cfg, {}, no_cancel)
                      .has_value());

            std::vector<float> discrete_stream(out_elems, -2.0f);
            int discrete_y = 0;
            RowBandSinkF32 discrete_sink = [&](int y0, int rows, const float* data) {
                CHECK(y0 == discrete_y);
                CHECK(rows > 0 && y0 + rows <= out_h);
                CHECK(data != nullptr);
                const size_t row_elems = static_cast<size_t>(out_w) * static_cast<size_t>(ch);
                std::copy_n(data, static_cast<size_t>(rows) * row_elems,
                            discrete_stream.data() + static_cast<size_t>(y0) * row_elems);
                discrete_y += rows;
            };
            CHECK(gpu_engine
                      ->process_tiles_gpu(in.data(), nullptr, kW, kH, ch, regions, cfg, {}, no_cancel,
                                          std::move(discrete_sink))
                      .has_value());
            CHECK(discrete_y == out_h);
            CHECK(discrete_stream == discrete_buf);

            set_env_var("UPIX_GPU_DIRECT_STAGING", "1");
            std::vector<float> direct_buf(out_elems, -1.0f);
            CHECK(gpu_engine->process_tiles_gpu(in.data(), direct_buf.data(), kW, kH, ch, regions, cfg, {}, no_cancel)
                      .has_value());

            std::vector<float> direct_stream(out_elems, -2.0f);
            int direct_y = 0;
            RowBandSinkF32 direct_sink = [&](int y0, int rows, const float* data) {
                CHECK(y0 == direct_y);
                CHECK(rows > 0 && y0 + rows <= out_h);
                CHECK(data != nullptr);
                const size_t row_elems = static_cast<size_t>(out_w) * static_cast<size_t>(ch);
                std::copy_n(data, static_cast<size_t>(rows) * row_elems,
                            direct_stream.data() + static_cast<size_t>(y0) * row_elems);
                direct_y += rows;
            };
            CHECK(gpu_engine
                      ->process_tiles_gpu(in.data(), nullptr, kW, kH, ch, regions, cfg, {}, no_cancel,
                                          std::move(direct_sink))
                      .has_value());
            CHECK(direct_y == out_h);
            CHECK(direct_stream == direct_buf);

            CHECK(max_abs_diff_f32(discrete_buf, direct_buf) <= 1e-6f);
            if (ch == 3) {
                CHECK(max_abs_diff_f32_interior(discrete_buf, cpu_ref, out_w, out_h, ch, 4) < 0.01f);
                CHECK(max_abs_diff_f32_interior(direct_buf, cpu_ref, out_w, out_h, ch, 4) < 0.01f);
            } else {
                // TileProcessor::process_image bypasses the neural net for alpha (ch == 4),
                // so verify RGB channels against cpu_ref and exact discrete==direct parity across all 4 channels.
                float worst_rgb = 0.0f;
                for (int y = 4; y < out_h - 4; ++y) {
                    for (int x = 4; x < out_w - 4; ++x) {
                        const size_t base =
                            (static_cast<size_t>(y) * static_cast<size_t>(out_w) + static_cast<size_t>(x)) * 4u;
                        for (int c = 0; c < 3; ++c) {
                            worst_rgb = std::max(worst_rgb, std::fabs(discrete_buf[base + static_cast<size_t>(c)] -
                                                                      cpu_ref[base + static_cast<size_t>(c)]));
                        }
                    }
                }
                CHECK(worst_rgb < 0.01f);
            }
        }
        std::println("3d. UPIX_GPU_DIRECT_STAGING=0 vs 1 RGB/RGBA partial-band parity: OK");
    }

    gpu_engine->unload_model();

#if !defined(_WIN32)
    // 5. Watchdog stall detach/leak in isolated child process (fresh Vulkan
    //    instance via execl).
    {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            execl(self_exe, self_exe, "--stall-child", plain_model.param_path.c_str(), plain_model.bin_path.c_str(),
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        std::println("4. watchdog stall detach/leak: OK");
    }
#endif
}
#endif

} // namespace

int main(int argc, char** argv) {
#if NCNN_VULKAN && !defined(_WIN32)
    if (argc == 4 && std::string(argv[1]) == "--stall-child") {
        return run_stall_child_worker(argv[2], argv[3]);
    }
#else
    (void)argc;
#endif
#if NCNN_VULKAN
    test_vulkan_float_tile_band_ring(argv[0]);
#else
    (void)argv;
    std::println("SKIP: built without NCNN_VULKAN");
#endif
    std::println("test_gpu_float_tile_pipeline: all OK");
    return 0;
}
