// Folder batch gathering, output path computation, original backups,
// header-only dimension probing (including malformed JPEG vectors), and
// separable bicubic alpha scaling checks. Built as `test_batch_paths`.
#include "core/batch.hpp"
#include "core/batch_internal.hpp"
#include "core/config.hpp"
#include "core/tile_processor.hpp"
#include "utils/image.hpp"
#include "utils/sr_marker.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

auto write_bytes(const fs::path& p, const std::string& data) -> void {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    CHECK(f.is_open());
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    CHECK(f.good());
}

auto read_bytes(const fs::path& p) -> std::string {
    std::ifstream f(p, std::ios::binary);
    CHECK(f.is_open());
    return {std::istreambuf_iterator<char>(f), {}};
}

auto bicubic_kernel_ref(float t) -> float {
    constexpr float a = -0.5f;
    t = std::abs(t);
    if (t <= 1.0f) {
        return (a + 2.0f) * t * t * t - (a + 3.0f) * t * t + 1.0f;
    }
    if (t < 2.0f) {
        return a * t * t * t - 5.0f * a * t * t + 8.0f * a * t - 4.0f * a;
    }
    return 0.0f;
}

void test_probe_header_vectors() {
    // Hostile JPEG with seg_len == 0 (FF E0 00 00) — must return nullopt without looping.
    const std::vector<uint8_t> zero_len_jpeg = {
        0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x00, 0xFF, 0xC0,
        0x00, 0x0B, 0x08, 0x00, 0x20, 0x00, 0x40, 0x03, 0x01, 0x11, 0x00
    };
    CHECK(!Image::probe_header_dimensions(zero_len_jpeg.data(), zero_len_jpeg.size()).has_value());

    // Hostile JPEG with seg_len == 1.
    const std::vector<uint8_t> one_len_jpeg = {
        0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    CHECK(!Image::probe_header_dimensions(one_len_jpeg.data(), one_len_jpeg.size()).has_value());

    // Valid JPEG with 0xFF fill bytes + standalone RST0 (0xD0) before SOF0 (64x32).
    const std::vector<uint8_t> padded_rst_jpeg = {
        0xFF, 0xD8,
        0xFF, 0xFF, 0xE0, 0x00, 0x04, 0x12, 0x34,
        0xFF, 0xD0,
        0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x20, 0x00, 0x40, 0x03, 0x01, 0x11, 0x00
    };
    auto jpg_dims = Image::probe_header_dimensions(padded_rst_jpeg.data(), padded_rst_jpeg.size());
    CHECK(jpg_dims.has_value());
    CHECK(jpg_dims->first == 64 && jpg_dims->second == 32);

    // WebP VP8L (lossless) 17x9 encoded as (w-1=16, h-1=8).
    const uint32_t vp8l_bits = (16u) | (8u << 14);
    const std::vector<uint8_t> vp8l = {
        'R', 'I', 'F', 'F', 0x20, 0, 0, 0, 'W', 'E', 'B', 'P',
        'V', 'P', '8', 'L', 0x10, 0, 0, 0, 0x2F,
        static_cast<uint8_t>(vp8l_bits & 0xFF),
        static_cast<uint8_t>((vp8l_bits >> 8) & 0xFF),
        static_cast<uint8_t>((vp8l_bits >> 16) & 0xFF),
        static_cast<uint8_t>((vp8l_bits >> 24) & 0xFF),
    };
    auto webp_dims = Image::probe_header_dimensions(vp8l.data(), vp8l.size());
    CHECK(webp_dims.has_value());
    CHECK(webp_dims->first == 17 && webp_dims->second == 9);

    // WebP VP8X 320x240 encoded as (w-1=319, h-1=239).
    const std::vector<uint8_t> vp8x = {
        'R', 'I', 'F', 'F', 0x20, 0, 0, 0, 'W', 'E', 'B', 'P',
        'V', 'P', '8', 'X', 0x0A, 0, 0, 0, 0, 0, 0, 0,
        0x3F, 0x01, 0x00,  // 319 -> 320
        0xEF, 0x00, 0x00,  // 239 -> 240
    };
    auto vp8x_dims = Image::probe_header_dimensions(vp8x.data(), vp8x.size());
    CHECK(vp8x_dims.has_value());
    CHECK(vp8x_dims->first == 320 && vp8x_dims->second == 240);
}

void test_probe_dimensions_on_disk(const fs::path& tmp) {
    Image img(29, 13, 3);
    std::memset(img.data(), 120, img.size());
    const fs::path png = tmp / "probe.png";
    const fs::path jpg = tmp / "probe.jpg";
    const fs::path webp = tmp / "probe.webp";
    CHECK(img.save(png, 90).has_value());
    CHECK(img.save(jpg, 90).has_value());
    CHECK(img.save(webp, 90).has_value());

    for (const auto& p : {png, jpg, webp}) {
        auto d = Image::probe_dimensions(p);
        CHECK(d.has_value());
        CHECK(d->first == 29 && d->second == 13);
        auto d_hdr = Image::probe_dimensions(p, /*allow_full_decode=*/false);
        CHECK(d_hdr.has_value());
        CHECK(d_hdr->first == 29 && d_hdr->second == 13);
    }
    CHECK(!Image::probe_dimensions(tmp / "does_not_exist.png").has_value());
    CHECK(!Image::probe_dimensions(tmp / "does_not_exist.png", false).has_value());
}

auto make_minimal_png_header(uint32_t w, uint32_t h, size_t extra_pad = 0)
    -> std::string {
    std::string out(24 + extra_pad, '\0');
    const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::memcpy(out.data(), sig, 8);
    // IHDR chunk length = 13, type = "IHDR"
    out[11] = 13;
    out[12] = 'I';
    out[13] = 'H';
    out[14] = 'D';
    out[15] = 'R';
    out[16] = static_cast<char>((w >> 24) & 0xFF);
    out[17] = static_cast<char>((w >> 16) & 0xFF);
    out[18] = static_cast<char>((w >> 8) & 0xFF);
    out[19] = static_cast<char>(w & 0xFF);
    out[20] = static_cast<char>((h >> 24) & 0xFF);
    out[21] = static_cast<char>((h >> 16) & 0xFF);
    out[22] = static_cast<char>((h >> 8) & 0xFF);
    out[23] = static_cast<char>(h & 0xFF);
    return out;
}

void test_probe_jpeg_large_exif_header_only(const fs::path& tmp) {
    // Construct a JPEG with 96 KiB of APP1 EXIF segments (two 48 KiB segments)
    // before SOF0 (1920x1080), without valid decodable scan data so Image::load
    // cannot mask a header-probing miss.
    std::string jpeg;
    jpeg.reserve(100u * 1024u);
    jpeg.push_back(static_cast<char>(0xFF));
    jpeg.push_back(static_cast<char>(0xD8));  // SOI

    constexpr uint16_t kApp1SegLen = 49154u;  // 2 length bytes + 49152 payload
    for (int i = 0; i < 2; ++i) {
        jpeg.push_back(static_cast<char>(0xFF));
        jpeg.push_back(static_cast<char>(0xE1));  // APP1
        jpeg.push_back(static_cast<char>((kApp1SegLen >> 8) & 0xFF));
        jpeg.push_back(static_cast<char>(kApp1SegLen & 0xFF));
        jpeg.append(static_cast<size_t>(kApp1SegLen - 2u), 'E');
    }
    // SOF0: length=11, precision=8, height=1080 (0x0438), width=1920 (0x0780)
    const uint8_t sof0[] = {
        0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x04, 0x38, 0x07, 0x80,
        0x03, 0x01, 0x11, 0x00,
        0xFF, 0xDA, 0x00, 0x02,  // minimal SOS
        0xFF, 0xD9               // EOI
    };
    jpeg.append(reinterpret_cast<const char*>(sof0), sizeof(sof0));

    const fs::path big_exif_jpg = tmp / "big_exif_96k.jpg";
    write_bytes(big_exif_jpg, jpeg);

    auto dims = Image::probe_dimensions(big_exif_jpg, /*allow_full_decode=*/false);
    CHECK(dims.has_value());
    CHECK(dims->first == 1920 && dims->second == 1080);

    const auto [sw, sh] = detail::sniff_image_dimensions(big_exif_jpg);
    CHECK(sw == 1920u && sh == 1080u);

    // Corrupt / non-image file must return nullopt when allow_full_decode=false.
    const fs::path corrupt = tmp / "corrupt_header.jpg";
    write_bytes(corrupt, "not a valid image payload");
    CHECK(!Image::probe_dimensions(corrupt, false).has_value());
    const auto [cw, ch] = detail::sniff_image_dimensions(corrupt);
    CHECK(cw == 0u && ch == 0u);

    // Hostile JPEG with >64 KiB APP1 followed by seg_len == 0 must return nullopt cleanly.
    std::string hostile;
    hostile.push_back(static_cast<char>(0xFF));
    hostile.push_back(static_cast<char>(0xD8));
    for (int i = 0; i < 2; ++i) {
        hostile.push_back(static_cast<char>(0xFF));
        hostile.push_back(static_cast<char>(0xE1));
        hostile.push_back(static_cast<char>((kApp1SegLen >> 8) & 0xFF));
        hostile.push_back(static_cast<char>(kApp1SegLen & 0xFF));
        hostile.append(static_cast<size_t>(kApp1SegLen - 2u), 'X');
    }
    const uint8_t bad_seg[] = {0xFF, 0xE0, 0x00, 0x00, 0xFF, 0xC0, 0x00, 0x0B,
                               0x08, 0x00, 0x20, 0x00, 0x40, 0x03, 0x01, 0x11, 0x00};
    hostile.append(reinterpret_cast<const char*>(bad_seg), sizeof(bad_seg));
    const fs::path hostile_jpg = tmp / "hostile_96k.jpg";
    write_bytes(hostile_jpg, hostile);
    CHECK(!Image::probe_dimensions(hostile_jpg, false).has_value());
}

void test_sort_tasks_largest_first(const fs::path& tmp) {
    // Empty and single-element lists.
    std::vector<std::pair<std::string, std::string>> empty_tasks;
    detail::sort_tasks_largest_first(empty_tasks);
    CHECK(empty_tasks.empty());

    const fs::path dir = tmp / "sort_test";
    const fs::path f_small = dir / "small.png";
    const fs::path f_med_a = dir / "med_a.png";
    const fs::path f_med_z = dir / "med_z.png";
    const fs::path f_large = dir / "large.png";
    const fs::path f_missing = dir / "missing.png";

    write_bytes(f_small, std::string(10, 's'));
    write_bytes(f_med_a, std::string(200, 'a'));
    write_bytes(f_med_z, std::string(200, 'z'));
    write_bytes(f_large, std::string(500, 'L'));

    std::vector<std::pair<std::string, std::string>> tasks = {
        {f_small.string(), "out_small"},
        {f_missing.string(), "out_missing"},
        {f_med_a.string(), "out_med_a"},
        {f_large.string(), "out_large"},
        {f_med_z.string(), "out_med_z"},
    };
    detail::sort_tasks_largest_first(tasks);

    CHECK(tasks.size() == 5);
    CHECK(tasks[0].first == f_large.string() && tasks[0].second == "out_large");
    CHECK(tasks[1].first == f_med_z.string() && tasks[1].second == "out_med_z");
    CHECK(tasks[2].first == f_med_a.string() && tasks[2].second == "out_med_a");
    CHECK(tasks[3].first == f_small.string() && tasks[3].second == "out_small");
    CHECK(tasks[4].first == f_missing.string() && tasks[4].second == "out_missing");
}

void test_bounded_gpu_vram_probing() {
    // Top-4 VRAM admission calculation with legacy (non-banded) formula:
    // 1000x1000 @ scale=2 -> 2000x2000 * 21 B = 84,000,000 B -> ceil(80.11 MiB) = 81 MiB.
    // With worker_overhead_mb = 200 and budget_mb = 1000 (ceiling = 700):
    //   w=0: 281 <= 700 (fit=1)
    //   w=1: 562 <= 700 (fit=2)
    //   w=2: 843 > 700  -> stop, fit=2.
    std::vector<std::pair<std::string, std::string>> tasks;
    for (int i = 0; i < 10; ++i) {
        tasks.emplace_back(std::format("img_{:02d}.png", i),
                           std::format("out_{:02d}.png", i));
    }
    detail::GpuVramProbeConfig cfg;
    cfg.budget_mb = 1000;
    cfg.worker_overhead_mb = 200;
    cfg.scale = 2;
    cfg.est_tile_size = 256;
    cfg.est_overlap = 16;
    cfg.banded_queue = false;

    const auto res = detail::probe_gpu_vram_admission(
        tasks, cfg, [](const fs::path&) -> std::pair<uint32_t, uint32_t> {
            return {1000u, 1000u};
        });
    CHECK(res.probed_count == 10);
    CHECK(res.valid_probes == 10);
    CHECK(res.ceiling_mb == 700);
    CHECK(res.largest_task_mb == 81);
    CHECK(res.fit == 2);
    CHECK(res.fit_peak_mb == 562);
    CHECK(res.peak_by_workers[0] == 281);
    CHECK(res.peak_by_workers[1] == 562);
    CHECK(res.peak_by_workers[2] == 843);

    // Corrupt files at the front must not starve the top 4 slots:
    // 10 corrupt + 40 valid -> collects 32 valid probes in 42 attempts (<= 64).
    std::vector<std::pair<std::string, std::string>> mixed_tasks;
    for (int i = 0; i < 50; ++i) {
        mixed_tasks.emplace_back(std::format("mixed_{:03d}.png", i), "out.png");
    }
    size_t mixed_calls = 0;
    const auto mixed_res = detail::probe_gpu_vram_admission(
        mixed_tasks, cfg, [&](const fs::path&) -> std::pair<uint32_t, uint32_t> {
            const size_t idx = mixed_calls++;
            if (idx < 10) return {0u, 0u};
            return {1000u, 1000u};
        });
    CHECK(mixed_calls == 42);
    CHECK(mixed_res.probed_count == 42);
    CHECK(mixed_res.valid_probes == detail::kMaxProbeTasks);
    CHECK(mixed_res.fit == 2);
    CHECK(mixed_res.largest_task_mb == 81);

    // All corrupt files stop at kMaxProbeAttempts (64) and safely default fit=1.
    std::vector<std::pair<std::string, std::string>> corrupt_tasks;
    for (int i = 0; i < 100; ++i) {
        corrupt_tasks.emplace_back(std::format("bad_{:03d}.png", i), "out.png");
    }
    size_t corrupt_calls = 0;
    const auto corrupt_res = detail::probe_gpu_vram_admission(
        corrupt_tasks, cfg, [&](const fs::path&) -> std::pair<uint32_t, uint32_t> {
            ++corrupt_calls;
            return {0u, 0u};
        });
    CHECK(corrupt_calls == detail::kMaxProbeAttempts);
    CHECK(corrupt_res.probed_count == detail::kMaxProbeAttempts);
    CHECK(corrupt_res.valid_probes == 0);
    CHECK(corrupt_res.fit == 1);
    CHECK(corrupt_res.largest_task_mb == 0);
}

void test_bounded_probe_1000_files(const fs::path& tmp) {
    const fs::path in_dir = tmp / "dir_1000";
    const fs::path out_dir = tmp / "dir_1000_out";
    fs::create_directories(in_dir);

    for (size_t i = 0; i < 1000; ++i) {
        const uint32_t w = static_cast<uint32_t>(64 + (i % 64));
        const uint32_t h = static_cast<uint32_t>(64 + (i % 32));
        const fs::path p = in_dir / std::format("img_{:04d}.png", i);
        write_bytes(p, make_minimal_png_header(w, h, i % 128));
    }

    std::string err;
    auto tasks = gather_directory_tasks(in_dir.string(), out_dir.string(), err, true);
    CHECK(tasks.has_value());
    CHECK(tasks->size() == 1000);

    detail::sort_tasks_largest_first(*tasks);

    detail::GpuVramProbeConfig cfg;
    cfg.budget_mb = 8192;
    cfg.worker_overhead_mb = 256;
    cfg.scale = 4;
    cfg.est_tile_size = 256;
    cfg.est_overlap = 16;
    cfg.banded_queue = true;

    size_t probed_files = 0;
    const auto res = detail::probe_gpu_vram_admission(
        *tasks, cfg, [&](const fs::path& path) {
            ++probed_files;
            return detail::sniff_image_dimensions(path);
        });
    CHECK(probed_files <= detail::kMaxProbeTasks);
    CHECK(probed_files == detail::kMaxProbeTasks);
    CHECK(res.probed_count == detail::kMaxProbeTasks);
    CHECK(res.valid_probes == detail::kMaxProbeTasks);
    CHECK(res.largest_task_mb > 0);
    CHECK(res.fit >= 1 && res.fit <= 4);
}

void test_gpu_auto_workers_and_multi_worker_tile_size() {
    // 1. 8 GB discrete GPU (8192 MB) + compact model (< 64 KiB .param) + 720p+ tasks:
    //    probe_gpu_vram_admission reports fit >= 2 and largest_task_mb >= 200 at scale=4.
    //    Auto-worker selection must choose 2 workers (no longer blocked by the old
    //    est_tile_size >= 256 && largest_task_mb >= 200 override) and multi-worker
    //    tile sizing must keep >= 256 (both 256 and 384).
    std::vector<std::pair<std::string, std::string>> hd_tasks;
    for (int i = 0; i < 4; ++i) {
        hd_tasks.emplace_back(std::format("hd_{:02d}.png", i),
                              std::format("hd_out_{:02d}.png", i));
    }
    const detail::GpuVramProbeConfig discrete_8gb_cfg{
        .budget_mb = 8192,
        .worker_overhead_mb = 350,
        .scale = 4,
        .est_tile_size = 256,
        .est_overlap = 16,
        .banded_queue = true,
    };
    const auto discrete_8gb_probe = detail::probe_gpu_vram_admission(
        hd_tasks, discrete_8gb_cfg, [](const fs::path&) -> std::pair<uint32_t, uint32_t> {
            return {1920u, 1080u};
        });
    CHECK(discrete_8gb_probe.ceiling_mb == 5734);
    CHECK(discrete_8gb_probe.largest_task_mb >= 200);
    CHECK(discrete_8gb_probe.fit >= 2);
    CHECK(discrete_8gb_probe.peak_by_workers[1] > 0);
    CHECK(discrete_8gb_probe.peak_by_workers[1] <= discrete_8gb_probe.ceiling_mb);

    const size_t auto_fit_8gb = detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
        .fit = discrete_8gb_probe.fit,
        .budget_mb = discrete_8gb_cfg.budget_mb,
        .worker_overhead_mb = discrete_8gb_cfg.worker_overhead_mb,
        .param_bytes = 16u * 1024u,  // compact model (< 64 KiB)
        .banded_queue = true,
    });
    CHECK(auto_fit_8gb == 2);

    const int tile_256_8gb = detail::select_gpu_multi_worker_tile_size(
        detail::GpuMultiWorkerTileConfig{
            .recommended_tile_size = 256,
            .min_tile_size = kDefaultMinTileSize,
            .max_tile_size = kDefaultMaxTileSize,
            .worker_count = auto_fit_8gb,
            .banded_queue = true,
            .budget_mb = discrete_8gb_cfg.budget_mb,
            .ceiling_mb = discrete_8gb_probe.ceiling_mb,
            .projected_peak_mb = discrete_8gb_probe.peak_by_workers[auto_fit_8gb - 1],
        });
    CHECK(tile_256_8gb == 256);

    const int tile_384_8gb = detail::select_gpu_multi_worker_tile_size(
        detail::GpuMultiWorkerTileConfig{
            .recommended_tile_size = 384,
            .min_tile_size = kDefaultMinTileSize,
            .max_tile_size = kDefaultMaxTileSize,
            .worker_count = auto_fit_8gb,
            .banded_queue = true,
            .budget_mb = discrete_8gb_cfg.budget_mb,
            .ceiling_mb = discrete_8gb_probe.ceiling_mb,
            .projected_peak_mb = discrete_8gb_probe.peak_by_workers[auto_fit_8gb - 1],
        });
    CHECK(tile_384_8gb == 384);

    // 2. Heavy RRDB model (param_bytes >= 64 KiB) keeps auto_fit = 1 on 8 GB GPU.
    CHECK(detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
              .fit = 4,
              .budget_mb = 8192,
              .worker_overhead_mb = 512,
              .param_bytes = detail::kHeavyModelParamBytes,
              .banded_queue = true,
          }) == 1);
    CHECK(detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
              .fit = 4,
              .budget_mb = 8192,
              .worker_overhead_mb = 512,
              .param_bytes = detail::kHeavyModelParamBytes + 4096u,
              .banded_queue = true,
          }) == 1);
    // Just below 64 KiB still allows 2 workers.
    CHECK(detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
              .fit = 4,
              .budget_mb = 8192,
              .worker_overhead_mb = 512,
              .param_bytes = detail::kHeavyModelParamBytes - 1u,
              .banded_queue = true,
          }) == 2);

    // 3. High per-worker overhead (>= budget_mb / 4) keeps auto_fit = 1.
    CHECK(detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
              .fit = 2,
              .budget_mb = 4096,
              .worker_overhead_mb = 1024,  // == 4096 / 4
              .param_bytes = 8u * 1024u,
              .banded_queue = true,
          }) == 1);
    CHECK(detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
              .fit = 2,
              .budget_mb = 4096,
              .worker_overhead_mb = 1023,  // < 4096 / 4
              .param_bytes = 8u * 1024u,
              .banded_queue = true,
          }) == 2);

    // Non-banded queue preserves probe fit; fit=1 always stays 1.
    CHECK(detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
              .fit = 3,
              .budget_mb = 8192,
              .worker_overhead_mb = 4096,
              .param_bytes = 128u * 1024u,
              .banded_queue = false,
          }) == 3);
    CHECK(detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
              .fit = 1,
              .budget_mb = 8192,
              .worker_overhead_mb = 128,
              .param_bytes = 8u * 1024u,
              .banded_queue = true,
          }) == 1);

    // 4. Tight 4 GB budget under explicit -j 2: projected 2-worker peak exceeds
    //    ceiling_mb (2867 MB), so tile size steps down to 128.
    const detail::GpuVramProbeConfig tight_4gb_cfg{
        .budget_mb = 4096,
        .worker_overhead_mb = 1050,
        .scale = 4,
        .est_tile_size = 256,
        .est_overlap = 16,
        .banded_queue = true,
    };
    const auto tight_4gb_probe = detail::probe_gpu_vram_admission(
        hd_tasks, tight_4gb_cfg, [](const fs::path&) -> std::pair<uint32_t, uint32_t> {
            return {1920u, 1080u};
        });
    CHECK(tight_4gb_probe.ceiling_mb == 2867);
    CHECK(tight_4gb_probe.peak_by_workers[1] > tight_4gb_probe.ceiling_mb);
    CHECK(detail::select_gpu_multi_worker_tile_size(detail::GpuMultiWorkerTileConfig{
              .recommended_tile_size = 256,
              .min_tile_size = kDefaultMinTileSize,
              .max_tile_size = kDefaultMaxTileSize,
              .worker_count = 2,
              .banded_queue = true,
              .budget_mb = tight_4gb_cfg.budget_mb,
              .ceiling_mb = tight_4gb_probe.ceiling_mb,
              .projected_peak_mb = tight_4gb_probe.peak_by_workers[1],
          }) == 128);
    // Respects [min_tile_size, max_tile_size] when stepping down.
    CHECK(detail::select_gpu_multi_worker_tile_size(detail::GpuMultiWorkerTileConfig{
              .recommended_tile_size = 384,
              .min_tile_size = 160,
              .max_tile_size = kDefaultMaxTileSize,
              .worker_count = 2,
              .banded_queue = true,
              .budget_mb = tight_4gb_cfg.budget_mb,
              .ceiling_mb = tight_4gb_probe.ceiling_mb,
              .projected_peak_mb = tight_4gb_probe.peak_by_workers[1],
          }) == 160);

    // 5. Unknown budget (budget_mb == 0) or missing probe projection (projected_peak_mb == 0)
    //    under worker_count >= 2 steps tile size down to 128.
    CHECK(detail::select_gpu_auto_workers(detail::GpuAutoWorkerConfig{
              .fit = 2,
              .budget_mb = 0,
              .worker_overhead_mb = 0,
              .param_bytes = 8u * 1024u,
              .banded_queue = true,
          }) == 1);
    CHECK(detail::select_gpu_multi_worker_tile_size(detail::GpuMultiWorkerTileConfig{
              .recommended_tile_size = 256,
              .min_tile_size = kDefaultMinTileSize,
              .max_tile_size = kDefaultMaxTileSize,
              .worker_count = 2,
              .banded_queue = true,
              .budget_mb = 0,
              .ceiling_mb = 0,
              .projected_peak_mb = 0,
          }) == 128);
    CHECK(detail::select_gpu_multi_worker_tile_size(detail::GpuMultiWorkerTileConfig{
              .recommended_tile_size = 384,
              .min_tile_size = kDefaultMinTileSize,
              .max_tile_size = kDefaultMaxTileSize,
              .worker_count = 2,
              .banded_queue = true,
              .budget_mb = 8192,
              .ceiling_mb = 5734,
              .projected_peak_mb = 0,
          }) == 128);

    // 6. Single worker, non-banded queue, or already-small tile (<= 128) keeps recommended tile.
    CHECK(detail::select_gpu_multi_worker_tile_size(detail::GpuMultiWorkerTileConfig{
              .recommended_tile_size = 384,
              .min_tile_size = kDefaultMinTileSize,
              .max_tile_size = kDefaultMaxTileSize,
              .worker_count = 1,
              .banded_queue = true,
              .budget_mb = 0,
              .ceiling_mb = 0,
              .projected_peak_mb = 0,
          }) == 384);
    CHECK(detail::select_gpu_multi_worker_tile_size(detail::GpuMultiWorkerTileConfig{
              .recommended_tile_size = 256,
              .min_tile_size = kDefaultMinTileSize,
              .max_tile_size = kDefaultMaxTileSize,
              .worker_count = 2,
              .banded_queue = false,
              .budget_mb = 0,
              .ceiling_mb = 0,
              .projected_peak_mb = 0,
          }) == 256);
    CHECK(detail::select_gpu_multi_worker_tile_size(detail::GpuMultiWorkerTileConfig{
              .recommended_tile_size = 96,
              .min_tile_size = kDefaultMinTileSize,
              .max_tile_size = kDefaultMaxTileSize,
              .worker_count = 2,
              .banded_queue = true,
              .budget_mb = 0,
              .ceiling_mb = 0,
              .projected_peak_mb = 0,
          }) == 96);
}

void test_gather_and_paths(const fs::path& tmp) {
    const fs::path empty_in = tmp / "empty_in";
    const fs::path empty_out = tmp / "empty_out_should_not_exist";
    fs::create_directories(empty_in);
    std::string err;
    auto empty_tasks = gather_directory_tasks(empty_in.string(), empty_out.string(), err);
    CHECK(empty_tasks.has_value());
    CHECK(empty_tasks->empty());
    CHECK(!fs::exists(empty_out));

    const fs::path batch_root = tmp / "album";
    write_bytes(batch_root / "top.png", "p");
    write_bytes(batch_root / "sub" / "nested.jpg", "j");
    write_bytes(batch_root / "upix_AnimeSharp-x4" / "already.png", "skip");
    write_bytes(batch_root / "upix_orig" / "orig.png", "skip");
    write_bytes(batch_root / "sub" / "upix_orig" / "orig2.jpg", "skip");
    write_bytes(batch_root / "readme.txt", "ignore");

    const fs::path out_dir = tmp / "album_out";
    auto rec_tasks = gather_directory_tasks(batch_root.string(), out_dir.string(), err, true);
    CHECK(rec_tasks.has_value());
    CHECK(rec_tasks->size() == 2);
    CHECK(fs::exists(out_dir));

    const fs::path flat_out = tmp / "album_flat";
    auto flat_tasks = gather_directory_tasks(batch_root.string(), flat_out.string(), err, false);
    CHECK(flat_tasks.has_value());
    CHECK(flat_tasks->size() == 1);
    CHECK(fs::path(flat_tasks->front().first).filename() == "top.png");

    // compute_batch_output_path priority: overwrite > batch_root > custom_out_dir > sibling
    ProcessingConfig cfg;
    cfg.output_format = "png";
    const BatchInput folder_item{(batch_root / "sub" / "nested.jpg").string(), batch_root.string()};
    const BatchInput single_item{(tmp / "solo.jpg").string(), ""};

    CHECK(compute_batch_output_path(folder_item, "AnimeSharp-x4", cfg, "", true) ==
          batch_root / "sub" / "nested.jpg");
    CHECK(compute_batch_output_path(folder_item, "AnimeSharp-x4", cfg, "", false) ==
          batch_root / "upix_AnimeSharp-x4" / "sub" / "nested.png");
    CHECK(compute_batch_output_path(folder_item, "AnimeSharp-x4", cfg, (tmp / "exp").string(), false) ==
          tmp / "exp" / "sub" / "nested.png");
    CHECK(compute_batch_output_path(single_item, "AnimeSharp-x4", cfg, (tmp / "exp").string(), false) ==
          tmp / "exp" / "solo_AnimeSharp-x4.png");

    cfg.output_format.clear();  // Follow input
    CHECK(compute_batch_output_path(single_item, "AnimeSharp-x4", cfg, "", false) ==
          tmp / "solo_AnimeSharp-x4.jpg");

    // TIFF and BMP directory discovery + Follow/explicit output paths
    const fs::path tiff_bmp_dir = tmp / "tiff_bmp_album";
    write_bytes(tiff_bmp_dir / "scan1.tif", "t1");
    write_bytes(tiff_bmp_dir / "scan2.TIFF", "t2");
    write_bytes(tiff_bmp_dir / "tex.bmp", "b1");
    write_bytes(tiff_bmp_dir / "notes.md", "ignore");
    const fs::path tb_out = tmp / "tiff_bmp_out";
    auto tb_tasks = gather_directory_tasks(tiff_bmp_dir.string(), tb_out.string(), err, true);
    CHECK(tb_tasks.has_value());
    CHECK(tb_tasks->size() == 3);

    const BatchInput tif_item{(tiff_bmp_dir / "scan1.tif").string(), ""};
    const BatchInput tiff_item{(tiff_bmp_dir / "scan2.TIFF").string(), ""};
    const BatchInput bmp_item{(tiff_bmp_dir / "tex.bmp").string(), ""};
    CHECK(compute_batch_output_path(tif_item, "AnimeSharp-x4", cfg, "", false) ==
          tiff_bmp_dir / "scan1_AnimeSharp-x4.tif");
    CHECK(compute_batch_output_path(tiff_item, "AnimeSharp-x4", cfg, "", false) ==
          tiff_bmp_dir / "scan2_AnimeSharp-x4.tiff");
    CHECK(compute_batch_output_path(bmp_item, "AnimeSharp-x4", cfg, "", false) ==
          tiff_bmp_dir / "tex_AnimeSharp-x4.bmp");

    cfg.output_format = "tif";
    CHECK(compute_batch_output_path(bmp_item, "AnimeSharp-x4", cfg, "", false) ==
          tiff_bmp_dir / "tex_AnimeSharp-x4.tiff");
    cfg.output_format = "bmp";
    CHECK(compute_batch_output_path(tif_item, "AnimeSharp-x4", cfg, "", false) ==
          tiff_bmp_dir / "scan1_AnimeSharp-x4.bmp");

    // GIF directory discovery + Follow/explicit output paths
    const fs::path gif_dir = tmp / "gif_album";
    write_bytes(gif_dir / "sticker.gif", "GIF89a");
    write_bytes(gif_dir / "anim.GIF", "GIF89a");
    const fs::path gif_out = tmp / "gif_out";
    auto gif_tasks = gather_directory_tasks(gif_dir.string(), gif_out.string(), err, true);
    CHECK(gif_tasks.has_value());
    CHECK(gif_tasks->size() == 2);

    cfg.output_format.clear();
    const BatchInput gif_item{(gif_dir / "sticker.gif").string(), ""};
    CHECK(compute_batch_output_path(gif_item, "AnimeSharp-x4", cfg, "", false) ==
          gif_dir / "sticker_AnimeSharp-x4.gif");
    cfg.output_format = "gif";
    CHECK(compute_batch_output_path(bmp_item, "AnimeSharp-x4", cfg, "", false) ==
          tiff_bmp_dir / "tex_AnimeSharp-x4.gif");
}

void test_filename_templates_and_overwrite_policy(const fs::path& tmp) {
    // Token expansion ({stem}, {model}, {scale}, {w}, {h}).
    CHECK(format_output_filename(
              "{stem}_{model}_x{scale}_{w}x{h}",
              FilenameTemplateContext{
                  .stem = "sunset",
                  .model = "Real-ESRGAN-x4",
                  .scale = 4.0,
                  .width = 3840,
                  .height = 2160,
              }) == "sunset_Real-ESRGAN-x4_x4_3840x2160");

    // Fractional scale formatting.
    CHECK(format_output_filename(
              "{stem}_x{scale}",
              FilenameTemplateContext{.stem = "pic", .model = "m", .scale = 1.5}) ==
          "pic_x1.5");

    // Unknown tokens preserved verbatim.
    CHECK(format_output_filename(
              "{stem}_{unknown}_{model}",
              FilenameTemplateContext{.stem = "cat", .model = "Span-x2", .scale = 2.0}) ==
          "cat_{unknown}_Span-x2");

    // Path traversal & separator stripping while keeping Unicode intact.
    CHECK(format_output_filename(
              "../../evil/{stem}\\..\\sub",
              FilenameTemplateContext{.stem = "日本語_한국어_café_Кириллица", .model = "m"}) ==
          "evil日本語_한국어_café_Кириллицаsub");

    // Empty / dot-only expansion falls back to sanitized stem.
    CHECK(format_output_filename(
              "../..///...",
              FilenameTemplateContext{.stem = "photo", .model = "m"}) == "photo");

    // template_uses_dimensions detection.
    CHECK(!template_uses_dimensions("{stem}_{model}_x{scale}"));
    CHECK(template_uses_dimensions("{stem}_{w}x{h}"));
    CHECK(template_uses_dimensions("{stem}_{h}"));

    // derive_default_output with filename template.
    CHECK(derive_default_output(
              (tmp / "hero.png").string(), "AnimeSharp-x4", false,
              "{stem}_{model}_{w}x{h}", 4.0, 2000, 1000) ==
          (tmp / "hero_AnimeSharp-x4_2000x1000.png").string());

    // gather_directory_tasks & compute_batch_output_path with template.
    const fs::path tmpl_in = tmp / "tmpl_in";
    const fs::path tmpl_out = tmp / "tmpl_out";
    write_bytes(tmpl_in / "sub" / "花_café.png", make_minimal_png_header(100, 50));
    std::string err;
    auto tmpl_tasks = gather_directory_tasks(
        tmpl_in.string(), tmpl_out.string(), err, true, "{stem}_{model}_x{scale}", "Span-x2", 2.0);
    CHECK(tmpl_tasks.has_value());
    CHECK(tmpl_tasks->size() == 1);
    CHECK(fs::path(tmpl_tasks->front().second) == tmpl_out / "sub" / "花_café_Span-x2_x2.png");

    ProcessingConfig tmpl_cfg;
    tmpl_cfg.filename_template = "{stem}_{model}_x{scale}";
    const BatchInput item{(tmpl_in / "sub" / "花_café.png").string(), tmpl_in.string()};
    CHECK(compute_batch_output_path(item, "Span-x2", tmpl_cfg, "", false, 2.0) ==
          tmpl_in / "upix_Span-x2" / "sub" / "花_café_Span-x2_x2.png");
    // overwrite_original ignores filename_template.
    CHECK(compute_batch_output_path(item, "Span-x2", tmpl_cfg, "", true, 2.0) ==
          tmpl_in / "sub" / "花_café.png");

    // resolve_unique_output_path appends _2, _3, ...
    const fs::path col_dir = tmp / "rename_test";
    const fs::path base = col_dir / "out.png";
    CHECK(resolve_unique_output_path(base) == base);
    write_bytes(base, "1");
    CHECK(resolve_unique_output_path(base) == col_dir / "out_2.png");
    write_bytes(col_dir / "out_2.png", "2");
    CHECK(resolve_unique_output_path(base) == col_dir / "out_3.png");

    // BatchRunner::prepare_task Skip policy skips before decoding (even if input is header-only/undecodable).
    const fs::path policy_dir = tmp / "policy_test";
    const fs::path header_only_in = policy_dir / "in.png";
    write_bytes(header_only_in, make_minimal_png_header(32, 16));
    const fs::path expected_dim_out = policy_dir / "out" / "in_64x32.png";
    write_bytes(expected_dim_out, "ALREADY_DONE");

    ProcessingConfig skip_cfg;
    skip_cfg.filename_template = "{stem}_{w}x{h}";
    skip_cfg.overwrite_policy = OverwritePolicy::Skip;
    BatchCallbacks cbs;
    std::string skipped_path;
    std::optional<SkipReason> skipped_reason;
    cbs.on_skipped = [&](const std::string& p, SkipReason r) {
        skipped_path = p;
        skipped_reason = r;
    };
    std::atomic<bool> cancel{false};
    std::string model_name = "Span-x2";
    detail::BatchRunner skip_runner{
        .config = skip_cfg,
        .callbacks = cbs,
        .cancel = cancel,
        .model_name_used = model_name,
        .model_scale_factor = 2,
        .overwrite_policy = OverwritePolicy::Skip,
    };
    auto skip_outcome = skip_runner.prepare_task(
        header_only_in.string(), (policy_dir / "out" / "in.png").string());
    CHECK(skip_outcome.status == detail::PrepareStatus::Skipped);
    CHECK(skip_runner.skip_count.load() == 1);
    CHECK(skip_runner.skip_output_exists_count.load() == 1);
    CHECK(skip_runner.skip_sr_marker_count.load() == 0);
    CHECK(skipped_path == header_only_in.string());
    CHECK(skipped_reason.has_value() && *skipped_reason == SkipReason::OutputExists);

    // BatchRunner::prepare_task Rename policy disambiguates existing output with _2.
    Image real_img(8, 6, 3);
    std::memset(real_img.data(), 200, real_img.size());
    const fs::path real_in = policy_dir / "real.png";
    CHECK(real_img.save(real_in, 90).has_value());
    const fs::path real_out = policy_dir / "out" / "real_16x12.png";
    write_bytes(real_out, "EXISTING");

    ProcessingConfig rename_cfg;
    rename_cfg.filename_template = "{stem}_{w}x{h}";
    rename_cfg.overwrite_policy = OverwritePolicy::Rename;
    detail::BatchRunner rename_runner{
        .config = rename_cfg,
        .callbacks = BatchCallbacks{},
        .cancel = cancel,
        .model_name_used = model_name,
        .model_scale_factor = 2,
        .overwrite_policy = OverwritePolicy::Rename,
    };
    auto rename_outcome = rename_runner.prepare_task(
        real_in.string(), (policy_dir / "out" / "real.png").string());
    CHECK(rename_outcome.status == detail::PrepareStatus::Ok);
    CHECK(rename_outcome.task.has_value());
    CHECK(fs::path(rename_outcome.task->out_path) == policy_dir / "out" / "real_16x12_2.png");

    // BatchRunner::prepare_task Overwrite policy keeps existing target path (no _2 suffix).
    ProcessingConfig overwrite_cfg;
    overwrite_cfg.filename_template = "{stem}_{w}x{h}";
    overwrite_cfg.overwrite_policy = OverwritePolicy::Overwrite;
    detail::BatchRunner overwrite_runner{
        .config = overwrite_cfg,
        .callbacks = BatchCallbacks{},
        .cancel = cancel,
        .model_name_used = model_name,
        .model_scale_factor = 2,
        .overwrite_policy = OverwritePolicy::Overwrite,
    };
    auto overwrite_outcome = overwrite_runner.prepare_task(
        real_in.string(), (policy_dir / "out" / "real.png").string());
    CHECK(overwrite_outcome.status == detail::PrepareStatus::Ok);
    CHECK(overwrite_outcome.task.has_value());
    CHECK(fs::path(overwrite_outcome.task->out_path) == real_out);

    // BatchRunner::prepare_task SR-marker skip reports SkipReason::AlreadySuperResolved.
    const fs::path sr_marked_in = policy_dir / "sr_marked.png";
    const auto sr_xmp = sr_marker::build_xmp(model_name, 2, 1700000000);
    CHECK(real_img.save(sr_marked_in, 90, sr_xmp).has_value());
    std::string sr_skipped_path;
    std::optional<SkipReason> sr_skipped_reason;
    BatchCallbacks sr_cbs;
    sr_cbs.on_skipped = [&](const std::string& p, SkipReason r) {
        sr_skipped_path = p;
        sr_skipped_reason = r;
    };
    ProcessingConfig sr_cfg;
    detail::BatchRunner sr_runner{
        .config = sr_cfg,
        .callbacks = sr_cbs,
        .cancel = cancel,
        .model_name_used = model_name,
        .model_scale_factor = 2,
        .force = false,
        .overwrite_policy = OverwritePolicy::Overwrite,
    };
    auto sr_outcome = sr_runner.prepare_task(
        sr_marked_in.string(), (policy_dir / "out" / "sr_marked_out.png").string());
    CHECK(sr_outcome.status == detail::PrepareStatus::Skipped);
    CHECK(sr_runner.skip_count.load() == 1);
    CHECK(sr_runner.skip_output_exists_count.load() == 0);
    CHECK(sr_runner.skip_sr_marker_count.load() == 1);
    CHECK(sr_skipped_path == sr_marked_in.string());
    CHECK(sr_skipped_reason.has_value() && *sr_skipped_reason == SkipReason::AlreadySuperResolved);

    // Template resolution resolves {scale} via resolve_output_dimensions even without {w}/{h}.
    {
        // double_upscale: 4x model -> 16x effective scale.
        ProcessingConfig dbl_cfg;
        dbl_cfg.filename_template = "{stem}_{scale}x";
        dbl_cfg.double_upscale = true;
        detail::BatchRunner dbl_runner{
            .config = dbl_cfg,
            .callbacks = BatchCallbacks{},
            .cancel = cancel,
            .model_name_used = model_name,
            .model_scale_factor = 4,
            .overwrite_policy = OverwritePolicy::Overwrite,
        };
        auto res = dbl_runner.prepare_task(
            real_in.string(), (policy_dir / "out" / "real.png").string());
        CHECK(res.status == detail::PrepareStatus::Ok && res.task.has_value());
        CHECK(fs::path(res.task->out_path) == policy_dir / "out" / "real_16x.png");
    }
    {
        // double_upscale with {scale}, {w}, {h}: 8x6 at 4x double_upscale -> 16x, 128x96.
        ProcessingConfig dbl_dims_cfg;
        dbl_dims_cfg.filename_template = "{stem}_{scale}x_{w}x{h}";
        dbl_dims_cfg.double_upscale = true;
        detail::BatchRunner dbl_dims_runner{
            .config = dbl_dims_cfg,
            .callbacks = BatchCallbacks{},
            .cancel = cancel,
            .model_name_used = model_name,
            .model_scale_factor = 4,
            .overwrite_policy = OverwritePolicy::Overwrite,
        };
        auto res = dbl_dims_runner.prepare_task(
            real_in.string(), (policy_dir / "out" / "real.png").string());
        CHECK(res.status == detail::PrepareStatus::Ok && res.task.has_value());
        CHECK(fs::path(res.task->out_path) == policy_dir / "out" / "real_16x_128x96.png");
    }
    {
        // Single-axis custom width (8x6 -> 16x12 => 2x) with {scale}-only template.
        ProcessingConfig custom_w_cfg;
        custom_w_cfg.filename_template = "{stem}_{scale}x";
        custom_w_cfg.output_width = 16;
        detail::BatchRunner custom_w_runner{
            .config = custom_w_cfg,
            .callbacks = BatchCallbacks{},
            .cancel = cancel,
            .model_name_used = model_name,
            .model_scale_factor = 4,
            .overwrite_policy = OverwritePolicy::Overwrite,
        };
        auto res = custom_w_runner.prepare_task(
            real_in.string(), (policy_dir / "out" / "real.png").string());
        CHECK(res.status == detail::PrepareStatus::Ok && res.task.has_value());
        CHECK(fs::path(res.task->out_path) == policy_dir / "out" / "real_2x.png");
    }
    {
        // Single-axis custom height (8x6 -> 24x18 => 3x) with {scale}_{w}x{h} template.
        ProcessingConfig custom_h_cfg;
        custom_h_cfg.filename_template = "{stem}_{scale}x_{w}x{h}";
        custom_h_cfg.output_height = 18;
        detail::BatchRunner custom_h_runner{
            .config = custom_h_cfg,
            .callbacks = BatchCallbacks{},
            .cancel = cancel,
            .model_name_used = model_name,
            .model_scale_factor = 4,
            .overwrite_policy = OverwritePolicy::Overwrite,
        };
        auto res = custom_h_runner.prepare_task(
            real_in.string(), (policy_dir / "out" / "real.png").string());
        CHECK(res.status == detail::PrepareStatus::Ok && res.task.has_value());
        CHECK(fs::path(res.task->out_path) == policy_dir / "out" / "real_3x_24x18.png");
    }
}

void test_backup_original_once(const fs::path& tmp) {
    const fs::path src = tmp / "photos" / "pic.png";
    write_bytes(src, "ORIGINAL_DATA");

    std::string err;
    CHECK(backup_original_once(src, err));
    const fs::path bak = tmp / "photos" / "upix_orig" / "pic.png";
    CHECK(fs::exists(bak));
    CHECK(read_bytes(bak) == "ORIGINAL_DATA");

    // Simulate second overwrite — existing backup must NEVER be overwritten.
    write_bytes(src, "UPSCALED_DATA");
    CHECK(backup_original_once(src, err));
    CHECK(read_bytes(bak) == "ORIGINAL_DATA");
}

void test_bicubic_separable() {
    // Constant stays constant.
    {
        std::vector<uint8_t> src(16 * 16, 137);
        std::vector<uint8_t> dst(32 * 32, 0);
        TileProcessor::bicubic_scale_u8(src.data(), 16, 16, dst.data(), 32, 32);
        for (uint8_t v : dst) CHECK(v == 137);
    }

    // Separable matches naive 2D Catmull-Rom within 1 ULP on non-integer ratio.
    const uint32_t sw = 23, sh = 19, dw = 61, dh = 47;
    std::vector<uint8_t> src(sw * sh);
    for (size_t i = 0; i < src.size(); ++i) {
        src[i] = static_cast<uint8_t>((i * 73 + 19) % 256);
    }
    std::vector<uint8_t> dst(dw * dh, 0);
    TileProcessor::bicubic_scale_u8(src.data(), sw, sh, dst.data(), dw, dh);

    const float sx_ratio = static_cast<float>(sw) / static_cast<float>(dw);
    const float sy_ratio = static_cast<float>(sh) / static_cast<float>(dh);
    for (uint32_t dy = 0; dy < dh; ++dy) {
        const float sy = (static_cast<float>(dy) + 0.5f) * sy_ratio - 0.5f;
        const int sy0 = static_cast<int>(std::floor(sy));
        for (uint32_t dx = 0; dx < dw; ++dx) {
            const float sx = (static_cast<float>(dx) + 0.5f) * sx_ratio - 0.5f;
            const int sx0 = static_cast<int>(std::floor(sx));
            float sum = 0.0f, wsum = 0.0f;
            for (int m = -1; m <= 2; ++m) {
                const int cy = std::clamp(sy0 + m, 0, static_cast<int>(sh) - 1);
                const float wy = bicubic_kernel_ref(sy - static_cast<float>(sy0 + m));
                for (int n = -1; n <= 2; ++n) {
                    const int cx = std::clamp(sx0 + n, 0, static_cast<int>(sw) - 1);
                    const float wx = bicubic_kernel_ref(sx - static_cast<float>(sx0 + n));
                    const float w = wx * wy;
                    sum += static_cast<float>(src[static_cast<size_t>(cy) * sw + static_cast<size_t>(cx)]) * w;
                    wsum += w;
                }
            }
            const uint8_t ref = static_cast<uint8_t>(
                std::clamp(std::abs(wsum) > 1e-6f ? sum / wsum : 0.0f, 0.0f, 255.0f));
            const uint8_t got = dst[static_cast<size_t>(dy) * static_cast<size_t>(dw) +
                                    static_cast<size_t>(dx)];
            CHECK(std::abs(static_cast<int>(got) - static_cast<int>(ref)) <= 1);
        }
    }

    // Float32: constant stays constant.
    {
        std::vector<float> fsrc(16 * 16, 0.537f);
        std::vector<float> fdst(32 * 32, -1.0f);
        TileProcessor::bicubic_scale_f32(fsrc.data(), 16, 16, fdst.data(), 32, 32);
        for (float v : fdst) {
            CHECK(std::isfinite(v));
            CHECK(std::abs(v - 0.537f) <= 1e-5f);
        }
    }

    // Float32: sharp step edge clamps Catmull-Rom negative-lobe overshoot/undershoot to [0, 1].
    {
        constexpr uint32_t step_sw = 16, step_sh = 16, step_dw = 64, step_dh = 64;
        std::vector<float> fsrc(step_sw * step_sh, 0.0f);
        for (uint32_t y = 0; y < step_sh; ++y) {
            for (uint32_t x = step_sw / 2; x < step_sw; ++x) {
                fsrc[static_cast<size_t>(y) * step_sw + x] = 1.0f;
            }
        }
        std::vector<float> fdst(step_dw * step_dh, -1.0f);
        TileProcessor::bicubic_scale_f32(fsrc.data(), step_sw, step_sh,
                                         fdst.data(), step_dw, step_dh);
        bool saw_zero = false;
        bool saw_one = false;
        for (float v : fdst) {
            CHECK(std::isfinite(v));
            CHECK(v >= 0.0f && v <= 1.0f);
            if (v == 0.0f) saw_zero = true;
            if (v == 1.0f) saw_one = true;
        }
        CHECK(saw_zero && saw_one);
    }

    // Float32: separable matches naive 2D Catmull-Rom on non-integer ratio.
    {
        std::vector<float> fsrc(sw * sh);
        for (size_t i = 0; i < fsrc.size(); ++i) {
            fsrc[i] = static_cast<float>((i * 73 + 19) % 256) / 255.0f;
        }
        std::vector<float> fdst(dw * dh, -1.0f);
        TileProcessor::bicubic_scale_f32(fsrc.data(), sw, sh, fdst.data(), dw, dh);

        for (uint32_t dy = 0; dy < dh; ++dy) {
            const float sy = (static_cast<float>(dy) + 0.5f) * sy_ratio - 0.5f;
            const int sy0 = static_cast<int>(std::floor(sy));
            for (uint32_t dx = 0; dx < dw; ++dx) {
                const float sx = (static_cast<float>(dx) + 0.5f) * sx_ratio - 0.5f;
                const int sx0 = static_cast<int>(std::floor(sx));
                float sum = 0.0f, wsum = 0.0f;
                for (int m = -1; m <= 2; ++m) {
                    const int cy = std::clamp(sy0 + m, 0, static_cast<int>(sh) - 1);
                    const float wy = bicubic_kernel_ref(sy - static_cast<float>(sy0 + m));
                    for (int n = -1; n <= 2; ++n) {
                        const int cx = std::clamp(sx0 + n, 0, static_cast<int>(sw) - 1);
                        const float wx = bicubic_kernel_ref(sx - static_cast<float>(sx0 + n));
                        const float w = wx * wy;
                        sum += fsrc[static_cast<size_t>(cy) * sw + static_cast<size_t>(cx)] * w;
                        wsum += w;
                    }
                }
                const float ref = std::clamp(std::abs(wsum) > 1e-6f ? sum / wsum : 0.0f,
                                             0.0f, 1.0f);
                const float got = fdst[static_cast<size_t>(dy) * static_cast<size_t>(dw) +
                                       static_cast<size_t>(dx)];
                CHECK(std::isfinite(got));
                CHECK(std::abs(got - ref) <= 1e-5f);
            }
        }
    }

    // Null buffers and zero dimensions are safe no-ops for both u8 and f32.
    {
        uint8_t u8_dummy = 42;
        float f32_dummy = 0.25f;
        TileProcessor::bicubic_scale_u8(nullptr, 4, 4, &u8_dummy, 4, 4);
        TileProcessor::bicubic_scale_u8(&u8_dummy, 0, 4, &u8_dummy, 4, 4);
        TileProcessor::bicubic_scale_f32(nullptr, 4, 4, &f32_dummy, 4, 4);
        TileProcessor::bicubic_scale_f32(&f32_dummy, 4, 0, &f32_dummy, 4, 4);
        CHECK(u8_dummy == 42);
        CHECK(f32_dummy == 0.25f);
    }
}

}  // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / "upix-batch-paths-test";
    fs::remove_all(tmp);
    fs::create_directories(tmp);

    test_probe_header_vectors();
    test_probe_dimensions_on_disk(tmp);
    test_probe_jpeg_large_exif_header_only(tmp);
    test_sort_tasks_largest_first(tmp);
    test_bounded_gpu_vram_probing();
    test_bounded_probe_1000_files(tmp);
    test_gpu_auto_workers_and_multi_worker_tile_size();
    test_gather_and_paths(tmp);
    test_filename_templates_and_overwrite_policy(tmp);
    test_backup_original_once(tmp);
    test_bicubic_separable();

    BatchRequest req;
    CHECK(!req.overwrite_original);
    CHECK(req.backup_original);
    BatchStats stats;
    CHECK(!stats.cancelled);
    CHECK(stats.failed() == 0);

    fs::remove_all(tmp);
    std::println("test_batch_paths: all OK");
    return 0;
}
