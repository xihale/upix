#include "core/tile_optimizer.hpp"
#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/tile_processor.hpp"
#include "utils/benchmark.hpp"
#include "utils/logger.hpp"
#include "utils/platform.hpp"
#include "utils/yyjson_helpers.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace upix {

auto TileSizeOptimizer::calculate_tile_memory(
    int tile_size,
    int channels,
    int scale_factor,
    const ModelConstraints& model,
    bool use_gpu_u8_fp16
) const -> size_t {
    const size_t in_elems = static_cast<size_t>(tile_size) * static_cast<size_t>(tile_size) *
                            static_cast<size_t>(channels);
    const size_t out_size = static_cast<size_t>(tile_size) * static_cast<size_t>(scale_factor);
    const size_t out_elems = out_size * out_size * static_cast<size_t>(channels);

    // GPU u8 queue pipeline stages input/output in u8 (1 B/elem) and runs
    // intermediate activations in fp16 (2 B/elem); CPU and legacy float
    // fallback use fp32 (4 B/elem) for both I/O and activations.
    const size_t io_elem_bytes = use_gpu_u8_fp16 ? sizeof(uint8_t) : sizeof(float);
    const size_t act_elem_bytes = use_gpu_u8_fp16 ? size_t{2} : sizeof(float);

    const size_t input_mem = in_elems * io_elem_bytes;
    const size_t output_mem = out_elems * io_elem_bytes;

    // 中间激活内存（模型相关）
    const double multiplier = std::max(0.0, static_cast<double>(model.memory_multiplier));
    const size_t activation_mem = static_cast<size_t>(
        static_cast<double>((in_elems + out_elems) * act_elem_bytes) * multiplier);

    // 返回 MB
    return (input_mem + output_mem + activation_mem + model.model_size_mb * 1024 * 1024)
           / (1024 * 1024);
}

auto TileSizeOptimizer::benchmark_tile_size(
    Engine& engine,
    const ModelConstraints& model,
    int tile_size,
    int iterations,
    int warmup
) -> DevicePerformanceProfile::TileBenchmark {

    DevicePerformanceProfile::TileBenchmark result;
    result.tile_size = tile_size;
    result.success = false;

    if (tile_size <= 0) {
        return result;
    }

    const int scale = std::max(1, engine.get_scale_factor());
    const bool use_gpu_u8_queue = engine.supports_gpu_tile_pipeline_u8_queue();

    try {
        std::atomic<bool> cancel = false;
        double total_ms = 0.0;
        size_t total_timed_tiles = 0;

        if (use_gpu_u8_queue) {
            constexpr int kBenchGridCols = 2;
            constexpr int kBenchGridRows = 2;
            const int bench_width = tile_size * kBenchGridCols;
            const int bench_height = tile_size * kBenchGridRows;

            TileConfig tile_cfg;
            tile_cfg.tile_size = tile_size;
            tile_cfg.overlap = 0;
            tile_cfg.batch_size = 1;
            tile_cfg.tta_mode = false;

            TileProcessor tile_processor;
            const std::vector<TileRegion> regions =
                tile_processor.compute_tile_layout(bench_width, bench_height, tile_cfg);
            const size_t chunk_tiles = regions.size();
            if (chunk_tiles == 0) {
                return result;
            }

            const size_t bench_w_u = static_cast<size_t>(bench_width);
            const size_t bench_h_u = static_cast<size_t>(bench_height);
            const size_t scale_u = static_cast<size_t>(scale);
            std::vector<uint8_t> input_u8(bench_w_u * bench_h_u * 3, 128);
            std::vector<uint8_t> output_u8(bench_w_u * scale_u * bench_h_u * scale_u * 3);

            GPUTileTaskU8 task;
            task.input_data = input_u8.data();
            task.output_data = output_u8.data();
            task.input_width = bench_width;
            task.input_height = bench_height;
            task.channels = 3;
            task.regions = &regions;
            task.config = tile_cfg;

            const int chunk_tiles_i = static_cast<int>(chunk_tiles);
            const int queue_warmup = warmup > 0
                ? std::max(1, (warmup + chunk_tiles_i - 1) / chunk_tiles_i)
                : 0;
            const int queue_iters = iterations > 0
                ? std::max(1, (iterations + chunk_tiles_i - 1) / chunk_tiles_i)
                : 0;

            for (int i = 0; i < queue_warmup; ++i) {
                auto r = engine.process_tiles_gpu_u8_queue({task}, cancel);
                if (!r) {
                    LOG_WARNING("TileOptimizer",
                                "GPU u8 queue benchmark warmup failed for tile_size={}: {} (code={})",
                                tile_size, r.error().message, r.error().code);
                    result.success = false;
                    return result;
                }
            }

            for (int i = 0; i < queue_iters; ++i) {
                Timer timer;
                auto r = engine.process_tiles_gpu_u8_queue({task}, cancel);
                if (!r) {
                    LOG_WARNING("TileOptimizer",
                                "GPU u8 queue benchmark failed for tile_size={}: {} (code={})",
                                tile_size, r.error().message, r.error().code);
                    result.success = false;
                    return result;
                }
                total_ms += timer.elapsed_ms();
                total_timed_tiles += chunk_tiles;
            }
        } else {
            const auto tile_u = static_cast<size_t>(tile_size);
            const auto scale_u = static_cast<size_t>(scale);
            std::vector<float> input(tile_u * tile_u * 3, 0.5f);
            std::vector<float> output(tile_u * tile_u * 3 * scale_u * scale_u);

            for (int i = 0; i < warmup; ++i) {
                auto r = engine.process(input.data(), output.data(),
                                        tile_size, tile_size, 3, cancel);
                if (!r) {
                    LOG_WARNING("TileOptimizer",
                                "Benchmark warmup failed for tile_size={}: {} (code={})",
                                tile_size, r.error().message, r.error().code);
                    result.success = false;
                    return result;
                }
            }

            for (int i = 0; i < iterations; ++i) {
                Timer timer;
                auto r = engine.process(input.data(), output.data(),
                                        tile_size, tile_size, 3, cancel);
                if (!r) {
                    LOG_WARNING("TileOptimizer",
                                "Benchmark failed for tile_size={}: {} (code={})",
                                tile_size, r.error().message, r.error().code);
                    result.success = false;
                    return result;
                }
                total_ms += timer.elapsed_ms();
                ++total_timed_tiles;
            }
        }

        const double avg_time_ms = total_timed_tiles > 0
            ? total_ms / static_cast<double>(total_timed_tiles)
            : 0.0;
        if (!std::isfinite(avg_time_ms) || avg_time_ms <= 0.0) {
            LOG_WARNING("TileOptimizer",
                        "Benchmark produced non-positive avg_time_ms={} for tile_size={}",
                        avg_time_ms, tile_size);
            result.success = false;
            return result;
        }

        const float tps = 1000.0f / static_cast<float>(avg_time_ms);
        if (!std::isfinite(tps) || tps <= 0.0f) {
            LOG_WARNING("TileOptimizer",
                        "Benchmark produced invalid tiles_per_second={} for tile_size={}",
                        tps, tile_size);
            result.success = false;
            return result;
        }

        result.tiles_per_second = tps;
        result.success = true;

        // 估算内存使用（使用真实模型约束与实际管线缓冲精度）
        result.memory_usage_mb = calculate_tile_memory(tile_size, 3, scale, model, use_gpu_u8_queue);

    } catch (const std::exception& e) {
        LOG_WARNING("TileOptimizer", "Benchmark failed for tile_size={}: {}",
                    tile_size, e.what());
        result.success = false;
    }

    return result;
}

auto TileSizeOptimizer::profile_device(Engine& engine) -> DevicePerformanceProfile {
    DevicePerformanceProfile profile;
    if (engine.current_device() == DeviceType::GPU_VULKAN) {
        profile.available_memory_mb = engine.get_device_memory_budget_mb();
    } else {
        profile.available_memory_mb = engine.get_memory_info().second;
    }

    return profile;
}

// ---------------------------------------------------------------------------
// Auto-tile probe cache (in-memory + disk)
//
// The probe benchmarks up to 8 tile sizes with (2 warmup + 10 timed) full
// forward passes each — a large fixed cost (~28s on CPU). What it measures is
// a property of (hardware, model, tile size) alone: the synthetic benchmark
// input never varies with the image being processed. The only image-dependent
// term in the size choice is the tile count, which is O(1) to recompute per
// image. So the per-size benchmark results are cached under
// (hardware_id, model, device, tile_size) and reused across every image —
// portrait vs landscape, or any resolution change, never re-measures hardware
// performance a sibling image just measured.
//
// The cache persists to $XDG_CACHE_HOME (or ~/.cache)/upix/auto_tile_cache.json
// so a warm entry survives process restarts. hardware_id() (GPU name + driver,
// CPU cores + SIMD flags) is part of the key: swapping the card or the driver
// invalidates the affected rows automatically instead of feeding timings from
// different silicon.
//
// Load policy: external contention can only depress a measurement, never
// inflate it, so re-measures keep the faster value (max-merge); a re-measure
// landing far below the cached rate is treated as a busy/throttled device —
// warn and keep the cached timing rather than persisting the polluted one.
// Entries carry a timestamp and revalidate after kProbeTtlSec so even a
// first-ever probe measured under load self-heals within the TTL window.
// Failed benchmarks stay process-local (a failure can be a transient OOM
// under external memory pressure, which must not freeze the size out across
// runs). The mutex also serializes benchmarking, because concurrent probes
// would contend for the device and pollute each other's timings.
// ---------------------------------------------------------------------------
namespace {

// Probe results older than this are re-measured (and max-merged) once, so a
// measurement polluted by load, or a machine that genuinely changed under the
// same fingerprint, cannot persist forever.
constexpr int64_t kProbeTtlSec = 14 * 24 * 3600;
constexpr int kTileCacheVersion = 3;

struct TileBenchKey {
    std::string hw;          // Engine::hardware_id(); empty = unknown device
    std::string model_name;
    int device = 0;          // DeviceType as int
    int tile_size = 0;

    bool operator==(const TileBenchKey& o) const {
        return tile_size == o.tile_size
            && device == o.device
            && model_name == o.model_name
            && hw == o.hw;
    }
};

struct TileBenchKeyHash {
    size_t operator()(const TileBenchKey& k) const {
        size_t h = std::hash<int>{}(k.device * 31 + k.tile_size);
        h ^= std::hash<std::string>{}(k.model_name) << 1;
        return h ^ (std::hash<std::string>{}(k.hw) << 2);
    }
};

using TileBenchCache = std::unordered_map<TileBenchKey, DevicePerformanceProfile::TileBenchmark, TileBenchKeyHash>;

auto tile_bench_cache() -> TileBenchCache& {
    static TileBenchCache cache;
    return cache;
}

auto tile_bench_mutex() -> std::mutex& {
    static std::mutex mutex;
    return mutex;
}

// $UPIX_TILE_CACHE overrides (tests), else $XDG_CACHE_HOME/upix/, else
// $HOME/.cache/upix/. An empty return disables persistence silently.
auto tile_cache_path() -> std::filesystem::path {
    if (const char* env = std::getenv("UPIX_TILE_CACHE"); env && *env) {
        return {env};
    }
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    std::filesystem::path base = (xdg && *xdg) ? std::filesystem::path(xdg)
                                               : std::filesystem::path();
    if (base.empty()) {
        const char* home = upix::user_home();
        if (!home || !*home) {
            return {};
        }
        base = std::filesystem::path(home) / ".cache";
    }
    return base / "upix" / "auto_tile_cache.json";
}

auto unix_now_sec() -> int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

struct TileBenchRow {
    std::string hw;
    std::string model;
    int device = 0;
    int tile = 0;
    float tps = 0.0f;
    uint64_t mem_mb = 0;
    int64_t t = 0;
};

} // namespace

namespace detail {

template <>
struct JsonMeta<TileBenchRow> {
    static constexpr std::tuple fields{
        JsonField{"hw", &TileBenchRow::hw},
        JsonField{"model", &TileBenchRow::model},
        JsonField{"device", &TileBenchRow::device},
        JsonField{"tile", &TileBenchRow::tile},
        JsonField{"tps", &TileBenchRow::tps},
        JsonField{"mem_mb", &TileBenchRow::mem_mb},
        JsonField{"t", &TileBenchRow::t},
    };
};

} // namespace detail

namespace {

// Merge disk rows into the cache. Once per process, under the probe mutex.
// Unparsable or foreign-version files are ignored and rewritten on save.
auto tile_bench_load_once() -> void {
    static bool loaded = false;
    if (loaded) {
        return;
    }
    loaded = true;

    const auto path = tile_cache_path();
    if (path.empty()) {
        return;
    }

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    const std::string json = buffer.str();

    std::string parse_err;
    auto doc = detail::parse_json_object(json, parse_err);
    if (!doc) {
        LOG_DEBUG("TileOptimizer", "Auto-tile cache unreadable ({}), starting fresh",
                  parse_err);
        return;
    }
    yyjson_val* root = yyjson_doc_get_root(doc.get());

    int version = 0;
    if (!detail::read_json_field(root, "version", version, parse_err) || version != kTileCacheVersion) {
        if (!parse_err.empty()) {
            LOG_DEBUG("TileOptimizer", "Auto-tile cache unreadable ({}), starting fresh",
                      parse_err);
        }
        return;
    }

    std::vector<TileBenchRow> rows;
    if (!detail::read_json_array<TileBenchRow>(root, "entries", rows, parse_err)) {
        LOG_DEBUG("TileOptimizer", "Auto-tile cache unreadable ({}), starting fresh",
                  parse_err);
        return;
    }

    size_t merged = 0;
    auto& cache = tile_bench_cache();
    for (auto& row : rows) {
        TileBenchKey key{std::move(row.hw), std::move(row.model), row.device, row.tile};
        if (cache.contains(key)) {
            continue;  // a measurement taken this process is fresher
        }
        cache.emplace(std::move(key), DevicePerformanceProfile::TileBenchmark{
            row.tile, row.tps, static_cast<size_t>(row.mem_mb), true, row.t});
        ++merged;
    }
    if (merged > 0) {
        LOG_DEBUG("TileOptimizer", "Auto-tile cache: {} entries loaded from {}",
                  merged, path.string());
    }
}

// Rewrite the whole file from the in-memory map (atomic tmp+rename). Any
// failure is debug-logged only — the cache is a pure optimization and must
// never fail a job. Called under the probe mutex.
auto tile_bench_save() -> void {
    const auto path = tile_cache_path();
    if (path.empty()) {
        return;
    }

    detail::YyjsonMutDocPtr doc{yyjson_mut_doc_new(nullptr)};
    if (!doc) {
        return;
    }
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_doc_set_root(doc.get(), root);
    yyjson_mut_obj_add_int(doc.get(), root, "version", kTileCacheVersion);
    yyjson_mut_val* entries = yyjson_mut_arr(doc.get());
    yyjson_mut_obj_add_val(doc.get(), root, "entries", entries);

    for (const auto& [key, bench] : tile_bench_cache()) {
        if (!bench.success || key.hw.empty()) {
            continue;  // failures / fingerprint-less devices stay process-local
        }
        yyjson_mut_val* row_val = yyjson_mut_obj(doc.get());
        const TileBenchRow row{
            key.hw,
            key.model_name,
            key.device,
            key.tile_size,
            bench.tiles_per_second,
            static_cast<uint64_t>(bench.memory_usage_mb),
            bench.measured_at_sec,
        };
        if (!detail::write_json_object(doc.get(), row_val, row)) {
            return;
        }
        yyjson_mut_arr_append(entries, row_val);
    }

    size_t json_len = 0;
    detail::YyjsonStrPtr json{
        yyjson_mut_write_opts(doc.get(), YYJSON_WRITE_NOFLAG, nullptr, &json_len, nullptr)};
    if (!json) {
        return;
    }

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    const std::string tmp = path.string() + ".tmp";
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            LOG_DEBUG("TileOptimizer", "Auto-tile cache: cannot open {} for writing", tmp);
            return;
        }
        file.write(json.get(), static_cast<std::streamsize>(json_len));
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        // rename-over-existing is not portable everywhere; fall back once.
        std::error_code rm_ec;
        std::filesystem::remove(path, rm_ec);
        std::filesystem::rename(tmp, path, ec);
    }
    if (ec) {
        LOG_DEBUG("TileOptimizer", "Auto-tile cache: failed to store {}: {}",
                  path.string(), ec.message());
    }
}

} // namespace

auto TileSizeOptimizer::find_optimal_tile_size(
    Engine& engine,
    const ModelConstraints& model,
    const ProcessingConfig& config,
    int image_width,
    int image_height
) -> int {

    // 测试的 tile 大小列表
    std::vector<int> test_sizes = {64, 128, 192, 256, 320, 384, 448, 512};

    // Fallback used whenever no candidate survives: stay inside the window the
    // caller gave, because a size outside [min_tile_size, max_tile_size] would
    // silently violate a config the caller already validated (the CLI rejects
    // such configs, and the probe is the only place that can honor it here).
    const auto fallback_tile_size = [&]() -> int {
        const int lo = std::max({config.min_tile_size, model.min_tile_size, kTileSizeMin});
        const int hi = std::min(config.max_tile_size, model.max_tile_size);
        if (hi < lo) {
            return kDefaultTileSize;  // contradictory window: validate() owns it
        }
        return std::clamp(kDefaultTileSize, lo, hi);
    };

    // 根据配置过滤
    test_sizes.erase(
        std::remove_if(test_sizes.begin(), test_sizes.end(),
            [&](int s) { return s < config.min_tile_size || s > config.max_tile_size; }),
        test_sizes.end()
    );

    // 根据模型约束过滤
    if (model.min_tile_size > 0) {
        test_sizes.erase(
            std::remove_if(test_sizes.begin(), test_sizes.end(),
                [&](int s) { return s < model.min_tile_size; }),
            test_sizes.end()
        );
    }
    test_sizes.erase(
        std::remove_if(test_sizes.begin(), test_sizes.end(),
            [&](int s) { return s > model.max_tile_size; }),
        test_sizes.end()
    );

    if (test_sizes.empty()) {
        const int fallback = fallback_tile_size();
        LOG_WARNING("TileOptimizer",
                    "No valid tile sizes after filtering, using {} (clamped to the configured window)",
                    fallback);
        return fallback;
    }

    // Probe + selection run under one lock: benchmarking must be serialized
    // process-wide (concurrent probes would contend for the device and
    // pollute each other's timings), and a worker that loses that race
    // re-finds the cache filled here and measures nothing.
    const int device = static_cast<int>(engine.current_device());
    const std::string hw = engine.hardware_id();

    // 获取设备信息
    auto profile = profile_device(engine);

    // 计算可用内存上限 (MB). An unknown total (0 on platforms without a
    // memory probe, see Engine::get_memory_info) must not reject every
    // candidate: the memory filter is skipped, exactly like the host-memory
    // preflight does for an unknown amount.
    const bool memory_known = profile.available_memory_mb > 0;
    const size_t usable_memory_mb = memory_known
        ? static_cast<size_t>(static_cast<double>(profile.available_memory_mb) * 0.8)
        : 0;

    // 第一阶段：基准测试，收集所有通过内存约束的候选尺寸及其估算时间
    struct Candidate {
        int size;
        float est_time;
        float tiles_per_second;
        size_t memory_mb;
    };
    std::vector<Candidate> candidates;
    bool probed = false;
    bool dirty = false;

    {
        std::lock_guard<std::mutex> lock(tile_bench_mutex());
        tile_bench_load_once();
        auto& cache = tile_bench_cache();
        const int64_t now_sec = unix_now_sec();

        const int scale = std::max(1, engine.get_scale_factor());
        const bool use_gpu_u8_queue = engine.supports_gpu_tile_pipeline_u8_queue();
        TileProcessor tile_processor;

        for (int size : test_sizes) {
            const size_t estimated_mem_mb = calculate_tile_memory(size, 3, scale, model, use_gpu_u8_queue);
            if (memory_known && estimated_mem_mb > usable_memory_mb) {
                LOG_WARNING("TileOptimizer",
                            "  Skipping tile_size={}: estimated memory {}MB exceeds usable {}MB",
                            size, estimated_mem_mb, usable_memory_mb);
                continue;
            }

            auto key = TileBenchKey{hw, model.model_name, device, size};
            auto it = cache.find(key);
            const bool revalidate = it != cache.end() && it->second.success
                && now_sec - it->second.measured_at_sec > kProbeTtlSec;

            if (it == cache.end() || revalidate) {
                if (!probed) {
                    LOG_INFO("TileOptimizer", "Finding optimal tile size (model={})...",
                             model.model_name);
                    probed = true;
                }
                LOG_INFO("TileOptimizer", "Benchmarking tile_size={}{}", size,
                         revalidate ? " (cached timing stale, revalidating)" : "");

                auto bench = benchmark_tile_size(engine, model, size);
                bench.measured_at_sec = now_sec;

                if (!bench.success) {
                    if (revalidate) {
                        // Keep the previously measured rate (still the best
                        // data we have); just re-arm the TTL.
                        it->second.measured_at_sec = now_sec;
                        dirty = true;
                    } else {
                        LOG_WARNING("TileOptimizer", "Tile size {} failed", size);
                        // Failures are process-local: never written to disk
                        // (a benchmark OOM under external memory pressure
                        // must not freeze the size out across runs).
                        it = cache.emplace(std::move(key), std::move(bench)).first;
                    }
                } else if (revalidate) {
                    const float cached_tps = it->second.tiles_per_second;
                    if (bench.tiles_per_second < cached_tps * 0.7f) {
                        LOG_WARNING("TileOptimizer",
                                    "Tile size {} re-measured at {:.0f}% of the cached rate — "
                                    "device busy or throttled, keeping the cached timing",
                                    size, 100.0f * bench.tiles_per_second / cached_tps);
                        it->second.measured_at_sec = now_sec;
                    } else {
                        // Contention can only depress a measurement, never
                        // inflate it, so keep the faster of the two.
                        bench.tiles_per_second = std::max(bench.tiles_per_second, cached_tps);
                        it->second = std::move(bench);
                    }
                    dirty = true;
                } else {
                    it = cache.emplace(std::move(key), std::move(bench)).first;
                    dirty = true;
                }
            }

            const auto& bench = it->second;
            if (!bench.success) {
                // Measured-failed earlier in this process; retried never.
                continue;
            }

            // 内存约束检查：必须不超过可用内存的 80%
            if (memory_known && bench.memory_usage_mb > usable_memory_mb) {
                LOG_WARNING("TileOptimizer", "  Skipping tile_size={}: memory usage {}MB exceeds usable {}MB",
                            size, bench.memory_usage_mb, usable_memory_mb);
                continue;
            }

            // 计算该尺寸下的 tile 数量（与 TileProcessor::compute_tile_layout 保持一致）
            if (size <= config.tile_overlap) {
                LOG_WARNING("TileOptimizer", "  Skipping tile_size={}: invalid step (tile_size <= overlap)",
                            size);
                continue;
            }

            TileConfig layout_cfg;
            layout_cfg.tile_size = size;
            layout_cfg.overlap = config.tile_overlap;
            const auto regions = tile_processor.compute_tile_layout(
                image_width, image_height, layout_cfg);
            const size_t total_tiles = regions.size();

            // 估算总处理时间（秒）
            const float estimated_time_sec = bench.tiles_per_second > 0.0f
                ? static_cast<float>(total_tiles) / bench.tiles_per_second
                : std::numeric_limits<float>::max();

            LOG_DEBUG("TileOptimizer", "  tile_size={} tiles/sec={} memory={}MB total_tiles={} est_time={}s",
                      size, bench.tiles_per_second, bench.memory_usage_mb, total_tiles,
                      estimated_time_sec);

            candidates.push_back({size, estimated_time_sec, bench.tiles_per_second, bench.memory_usage_mb});
        }

        if (dirty) {
            tile_bench_save();
        }
    }

    if (candidates.empty()) {
        const int fallback = fallback_tile_size();
        LOG_WARNING("TileOptimizer",
                    "No valid tile size candidates, using {} (clamped to the configured window)",
                    fallback);
        return fallback;
    }

    // 找出最小估算时间及其对应的候选尺寸
    float min_time = candidates[0].est_time;
    int best_tile = candidates[0].size;
    for (const auto& c : candidates) {
        if (c.est_time < min_time) {
            min_time = c.est_time;
            best_tile = c.size;
        }
    }

    // 容忍阈值：在最小时间的 +5% 范围内，选择最小的 tile size（降低显存占用与功耗）
    const float TOLERANCE = 1.05f;
    for (const auto& c : candidates) {
        if (c.est_time <= min_time * TOLERANCE && c.size < best_tile) {
            best_tile = c.size;
        }
    }

    // 记录选择原因
    float actual_penalty = 0.0f;
    for (const auto& c : candidates) {
        if (c.size == best_tile) {
            actual_penalty = (c.est_time - min_time) / min_time * 100.0f;
            break;
        }
    }
    // Callers log the chosen size per image already; this stays INFO only on
    // the run that actually benchmarked.
    if (probed) {
        LOG_INFO("TileOptimizer", "Optimal tile size: {} (min_time={}s, penalty={}%)",
                 best_tile, min_time, actual_penalty);
    } else {
        LOG_DEBUG("TileOptimizer", "Optimal tile size: {} (min_time={}s, penalty={}%)",
                  best_tile, min_time, actual_penalty);
    }

    return best_tile;
}

} // namespace upix
