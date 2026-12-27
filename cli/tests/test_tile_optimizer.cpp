// TileSizeOptimizer unit tests.
//
// Verifies:
//   1. Version-2 (stale fp32) auto_tile_cache.json files are ignored on load
//      and rewritten as version 3 with only valid benchmark rows.
//   2. engine.process() errors (such as kErrOutOfMemory) stop benchmarking a
//      tile size on the first failure (both during warmup and mid-benchmark),
//      reject that size, and keep failed rows out of the persisted cache.
//   3. All-OOM candidates return fallback_tile_size() clamped to
//      [min_tile_size, max_tile_size] without writing failed entries to disk.
//   4. GPU devices use get_device_memory_budget_mb() (VRAM) instead of host
//      RAM and skip oversized tiles before probing.
//   5. GPU devices reporting 0 MB budget treat memory as unknown and do not
//      reject all candidate sizes.
//   6. CPU devices continue to use get_memory_info().second (host RAM).
//   7. GPU engines advertising supports_gpu_tile_pipeline_u8_queue() probe via
//      process_tiles_gpu_u8_queue() on multi-tile chunks with early-stop on OOM.
//   8. Real ModelConstraints (model_size_mb, memory_multiplier) and GPU u8/fp16
//      buffer sizes govern memory filtering and persisted mem_mb.
//   9. Tile counting matches TileProcessor::compute_tile_layout (including
//      step < image_dim <= tile_size and image_dim < tile_size).
//  10. +5% tie-breaking selects the smallest tile within tolerance while never
//      selecting slow small tiles outside the tolerance window.
//
// Built as `test_tile_optimizer`.
#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/tile_optimizer.hpp"
#include "utils/yyjson_helpers.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <print>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <expected>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

#ifdef _WIN32
void set_env_var(const char* name, const char* value) {
    _putenv_s(name, value ? value : "");
}
void unset_env_var(const char* name) {
    _putenv_s(name, "");
}
#else
void set_env_var(const char* name, const char* value) {
    setenv(name, value, 1);
}
void unset_env_var(const char* name) {
    unsetenv(name);
}
#endif

struct TempCacheFile {
    std::filesystem::path path;

    TempCacheFile() {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("upix_test_tile_optimizer_" + std::to_string(now) + ".json");
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    ~TempCacheFile() {
        unset_env_var("UPIX_TILE_CACHE");
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path.string() + ".tmp", ec);
    }

    void write_text(const std::string& content) const {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        CHECK(out.is_open());
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    std::string read_text() const {
        std::ifstream in(path, std::ios::binary);
        CHECK(in.is_open());
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }
};

class TileOptStubEngine final : public Engine {
public:
    DeviceType device = DeviceType::GPU_VULKAN;
    std::string hw_id = "stub-hw";
    std::string model = "stub-model";
    int scale = 2;
    size_t vram_budget_mb = 0;
    std::pair<size_t, size_t> host_mem_mb{0, 0};

    // Fail with kErrOutOfMemory for any tile_size >= fail_at_or_above_tile (0 = disabled).
    int fail_at_or_above_tile = 0;
    // Fail on the N-th call (1-based) for a specific tile size (0 = disabled).
    int fail_tile_size_once = 0;
    int fail_on_call_number = 0;

    // Optional GPU u8 queue tier support.
    bool u8_queue_supported = false;
    // Optional per-tile simulated sleep duration in microseconds (default 50us).
    std::map<int, int> sleep_us_by_tile;

    std::map<int, int> calls_by_tile;
    std::map<int, int> queue_calls_by_tile;
    std::map<int, size_t> queue_tiles_by_tile;

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }

    bool supports_gpu_tile_pipeline_u8_queue() const override { return u8_queue_supported; }

    auto process(const float*, float*, int width, int height, int,
                 const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        CHECK(width == height);
        const int call_idx = ++calls_by_tile[width];

        if (fail_at_or_above_tile > 0 && width >= fail_at_or_above_tile) {
            return std::unexpected(EngineError{kErrOutOfMemory, "stub: GPU out of memory"});
        }
        if (fail_tile_size_once > 0 && width == fail_tile_size_once &&
            call_idx == fail_on_call_number) {
            return std::unexpected(EngineError{kErrOutOfMemory, "stub: mid-bench OOM"});
        }

        // Tiny deterministic pause so elapsed_ms() is strictly positive even on
        // coarse clocks.
        const auto it = sleep_us_by_tile.find(width);
        const int sleep_us = it != sleep_us_by_tile.end() ? it->second : 50;
        std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
        return {};
    }

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                    const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        CHECK(u8_queue_supported);
        CHECK(!tasks.empty());
        const auto& task = tasks[0];
        CHECK(task.input_data != nullptr);
        CHECK(task.output_data != nullptr);
        CHECK(task.regions != nullptr);
        CHECK(task.regions->size() >= 2);
        CHECK(task.channels == 3);

        const int tile_size = task.config.tile_size;
        CHECK(tile_size > 0);
        CHECK(task.input_width == tile_size * 2);
        CHECK(task.input_height == tile_size * 2);

        const int call_idx = ++queue_calls_by_tile[tile_size];
        queue_tiles_by_tile[tile_size] += task.regions->size();

        if (fail_at_or_above_tile > 0 && tile_size >= fail_at_or_above_tile) {
            return std::unexpected(EngineError{kErrOutOfMemory, "stub: GPU u8 queue OOM"});
        }
        if (fail_tile_size_once > 0 && tile_size == fail_tile_size_once &&
            call_idx == fail_on_call_number) {
            return std::unexpected(EngineError{kErrOutOfMemory, "stub: GPU u8 queue mid-bench OOM"});
        }

        const auto it = sleep_us_by_tile.find(tile_size);
        const int per_tile_us = it != sleep_us_by_tile.end() ? it->second : 50;
        std::this_thread::sleep_for(
            std::chrono::microseconds(per_tile_us * static_cast<int>(task.regions->size())));
        return {};
    }

    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return device; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return model; }
    int get_scale_factor() const override { return scale; }
    size_t get_device_memory_budget_mb() const override { return vram_budget_mb; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return host_mem_mb; }
    auto hardware_id() const -> std::string override { return hw_id; }
};

struct ParsedCache {
    int version = 0;
    struct Row {
        std::string hw;
        std::string model;
        int device = 0;
        int tile = 0;
        double tps = 0.0;
        uint64_t mem_mb = 0;
    };
    std::vector<Row> rows;
};

ParsedCache parse_cache_json(const std::string& json) {
    std::string err;
    auto doc = detail::parse_json_object(json, err);
    CHECK(doc != nullptr);
    yyjson_val* root = yyjson_doc_get_root(doc.get());
    CHECK(root != nullptr);

    ParsedCache out;
    CHECK(detail::read_json_field(root, "version", out.version, err));
    yyjson_val* entries = yyjson_obj_get(root, "entries");
    CHECK(entries != nullptr && yyjson_is_arr(entries));

    size_t idx = 0;
    size_t max = 0;
    yyjson_val* val = nullptr;
    yyjson_arr_foreach(entries, idx, max, val) {
        CHECK(yyjson_is_obj(val));
        ParsedCache::Row row;
        yyjson_val* v_hw = yyjson_obj_get(val, "hw");
        yyjson_val* v_model = yyjson_obj_get(val, "model");
        yyjson_val* v_device = yyjson_obj_get(val, "device");
        yyjson_val* v_tile = yyjson_obj_get(val, "tile");
        yyjson_val* v_tps = yyjson_obj_get(val, "tps");
        yyjson_val* v_mem_mb = yyjson_obj_get(val, "mem_mb");
        CHECK(v_hw && yyjson_is_str(v_hw));
        CHECK(v_model && yyjson_is_str(v_model));
        CHECK(v_device && yyjson_is_int(v_device));
        CHECK(v_tile && yyjson_is_int(v_tile));
        CHECK(v_tps && yyjson_is_num(v_tps));
        CHECK(v_mem_mb && yyjson_is_uint(v_mem_mb));
        row.hw = yyjson_get_str(v_hw);
        row.model = yyjson_get_str(v_model);
        row.device = static_cast<int>(yyjson_get_sint(v_device));
        row.tile = static_cast<int>(yyjson_get_sint(v_tile));
        row.tps = yyjson_get_num(v_tps);
        row.mem_mb = yyjson_get_uint(v_mem_mb);
        out.rows.push_back(std::move(row));
    }
    return out;
}

} // namespace

int main() {
    TempCacheFile cache_file;
    set_env_var("UPIX_TILE_CACHE", cache_file.path.string().c_str());

    // 1. Version-2 cache invalidation: MUST run first so tile_bench_load_once()
    //    reads the pre-seeded version-2 file, ignores its poisoned 512 entry,
    //    probes fresh, and rewrites the cache file with version 3.
    {
        const int64_t now_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const int gpu_dev = static_cast<int>(DeviceType::GPU_VULKAN);
        const std::string poisoned_v2 =
            "{\"version\":2,\"entries\":["
            "{\"hw\":\"gpu-v2-test\",\"model\":\"m-v2\",\"device\":" + std::to_string(gpu_dev) +
            ",\"tile\":512,\"tps\":999999.0,\"mem_mb\":165,\"t\":" + std::to_string(now_sec) + "},"
            "{\"hw\":\"gpu-v2-test\",\"model\":\"m-v2\",\"device\":" + std::to_string(gpu_dev) +
            ",\"tile\":128,\"tps\":50.0,\"mem_mb\":10,\"t\":" + std::to_string(now_sec) + "}"
            "]}";
        cache_file.write_text(poisoned_v2);

        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-v2-test";
        engine.model = "m-v2";
        engine.vram_budget_mb = 0; // unknown VRAM -> probe all sizes
        engine.fail_at_or_above_tile = 256;

        ModelConstraints mc;
        mc.model_name = "m-v2";
        ProcessingConfig cfg;

        TileSizeOptimizer opt;
        const int chosen = opt.find_optimal_tile_size(engine, mc, cfg, 1024, 1024);

        // Poisoned 512 must not be chosen; valid sizes are 64, 128, 192.
        CHECK(chosen >= 64 && chosen <= 192);
        // Version-2 entries must have been ignored, so probing actually ran.
        CHECK(engine.calls_by_tile[128] == 12);
        CHECK(engine.calls_by_tile[512] == 1); // stopped on first OOM

        // Cache on disk must be rewritten as version 3 without any failed sizes.
        const ParsedCache parsed = parse_cache_json(cache_file.read_text());
        CHECK(parsed.version == 3);
        bool saw_192 = false;
        for (const auto& row : parsed.rows) {
            if (row.hw == "gpu-v2-test" && row.model == "m-v2") {
                CHECK(row.tile < 256);
                CHECK(row.tps > 0.0);
                if (row.tile == 192) {
                    saw_192 = true;
                }
            }
        }
        CHECK(saw_192);
    }

    // 2. OOM rejection and early stop (both on warmup and mid-benchmark).
    {
        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-oom-stop";
        engine.model = "m-oom";
        engine.vram_budget_mb = 0;
        engine.fail_at_or_above_tile = 256;
        // Also fail tile 192 mid-benchmark (on call #4, i.e., after 2 warmups + 1 timed).
        engine.fail_tile_size_once = 192;
        engine.fail_on_call_number = 4;

        ModelConstraints mc;
        mc.model_name = "m-oom";
        ProcessingConfig cfg;

        TileSizeOptimizer opt;
        const int chosen = opt.find_optimal_tile_size(engine, mc, cfg, 1024, 1024);

        // Only 64 and 128 succeeded.
        CHECK(chosen == 64 || chosen == 128);
        CHECK(engine.calls_by_tile[64] == 12);
        CHECK(engine.calls_by_tile[128] == 12);
        // 192 stopped on call #4 instead of running all 12 calls.
        CHECK(engine.calls_by_tile[192] == 4);
        // >= 256 stopped on call #1 (first warmup error).
        CHECK(engine.calls_by_tile[256] == 1);
        CHECK(engine.calls_by_tile[320] == 1);
        CHECK(engine.calls_by_tile[384] == 1);
        CHECK(engine.calls_by_tile[448] == 1);
        CHECK(engine.calls_by_tile[512] == 1);

        // Verify neither 192 nor >= 256 were written to disk.
        const ParsedCache parsed = parse_cache_json(cache_file.read_text());
        CHECK(parsed.version == 3);
        for (const auto& row : parsed.rows) {
            if (row.hw == "gpu-oom-stop" && row.model == "m-oom") {
                CHECK(row.tile == 64 || row.tile == 128);
            }
        }
    }

    // 3. All candidates fail with OOM -> returns fallback_tile_size() clamped
    //    to [min_tile_size, max_tile_size], and writes no failed rows to disk.
    {
        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-all-oom";
        engine.model = "m-all-oom";
        engine.vram_budget_mb = 0;
        engine.fail_at_or_above_tile = 64;

        ModelConstraints mc;
        mc.model_name = "m-all-oom";
        mc.min_tile_size = 64;
        mc.max_tile_size = 128;

        ProcessingConfig cfg;
        cfg.min_tile_size = 64;
        cfg.max_tile_size = 128;

        TileSizeOptimizer opt;
        const int chosen = opt.find_optimal_tile_size(engine, mc, cfg, 1024, 1024);

        // kDefaultTileSize (256) clamped to [64, 128] -> 128.
        CHECK(chosen == 128);
        CHECK(engine.calls_by_tile[64] == 1);
        CHECK(engine.calls_by_tile[128] == 1);

        const ParsedCache parsed = parse_cache_json(cache_file.read_text());
        for (const auto& row : parsed.rows) {
            CHECK(!(row.hw == "gpu-all-oom" && row.model == "m-all-oom"));
        }
    }

    // 4. GPU VRAM filtering: profile_device uses get_device_memory_budget_mb()
    //    instead of host RAM, and oversized tiles are skipped before probing.
    {
        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-vram-filter";
        engine.model = "m-vram";
        engine.scale = 2;
        // 100 MB VRAM -> usable = 80 MB.
        // At scale=2, multiplier=10, model_size_mb=0:
        //   320 -> 64 MB (<= 80 MB, probed)
        //   384 -> 92 MB (> 80 MB, skipped pre-probe)
        //   448 -> 126 MB (> 80 MB, skipped pre-probe)
        //   512 -> 165 MB (> 80 MB, skipped pre-probe)
        engine.vram_budget_mb = 100;
        engine.host_mem_mb = {65536, 32768}; // huge host RAM must be ignored on GPU

        TileSizeOptimizer opt;
        const auto profile = opt.profile_device(engine);
        CHECK(profile.available_memory_mb == 100);

        ModelConstraints mc;
        mc.model_name = "m-vram";
        ProcessingConfig cfg;

        const int chosen = opt.find_optimal_tile_size(engine, mc, cfg, 2048, 2048);
        CHECK(chosen >= 64 && chosen <= 320);
        CHECK(engine.calls_by_tile[320] == 12);
        CHECK(engine.calls_by_tile.find(384) == engine.calls_by_tile.end());
        CHECK(engine.calls_by_tile.find(448) == engine.calls_by_tile.end());
        CHECK(engine.calls_by_tile.find(512) == engine.calls_by_tile.end());
    }

    // 5. GPU with unknown VRAM budget (0 MB) skips memory filter instead of
    //    rejecting all candidate sizes.
    {
        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-vram-unknown";
        engine.model = "m-unknown";
        engine.vram_budget_mb = 0;
        engine.host_mem_mb = {65536, 32768};

        TileSizeOptimizer opt;
        const auto profile = opt.profile_device(engine);
        CHECK(profile.available_memory_mb == 0);

        ModelConstraints mc;
        mc.model_name = "m-unknown";
        ProcessingConfig cfg;

        const int chosen = opt.find_optimal_tile_size(engine, mc, cfg, 2048, 2048);
        CHECK(chosen >= 64 && chosen <= 512);
        CHECK(engine.calls_by_tile[512] == 12);
    }

    // 6. CPU RAM fallback: profile_device uses get_memory_info().second and
    //    ignores get_device_memory_budget_mb().
    {
        TileOptStubEngine engine;
        engine.device = DeviceType::CPU;
        engine.hw_id = "cpu-ram-filter";
        engine.model = "m-cpu";
        engine.scale = 2;
        engine.vram_budget_mb = 8192; // ignored on CPU
        engine.host_mem_mb = {16384, 100}; // 100 MB available -> usable = 80 MB

        TileSizeOptimizer opt;
        const auto profile = opt.profile_device(engine);
        CHECK(profile.available_memory_mb == 100);

        ModelConstraints mc;
        mc.model_name = "m-cpu";
        ProcessingConfig cfg;

        const int chosen = opt.find_optimal_tile_size(engine, mc, cfg, 2048, 2048);
        CHECK(chosen >= 64 && chosen <= 320);
        CHECK(engine.calls_by_tile[320] == 12);
        CHECK(engine.calls_by_tile.find(384) == engine.calls_by_tile.end());
        CHECK(engine.calls_by_tile.find(448) == engine.calls_by_tile.end());
        CHECK(engine.calls_by_tile.find(512) == engine.calls_by_tile.end());
    }

    // 7. GPU u8-queue probing: when supports_gpu_tile_pipeline_u8_queue() is
    //    true, benchmark_tile_size calls process_tiles_gpu_u8_queue() on a
    //    multi-tile chunk (never synchronous fp32 process()), stops on first
    //    OOM, and persists version-3 rows.
    {
        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-u8-queue";
        engine.model = "m-u8-queue";
        engine.u8_queue_supported = true;
        engine.vram_budget_mb = 0;
        engine.fail_at_or_above_tile = 256;
        engine.fail_tile_size_once = 192;
        engine.fail_on_call_number = 2; // fail on first timed chunk after 1 warmup chunk

        ModelConstraints mc;
        mc.model_name = "m-u8-queue";
        ProcessingConfig cfg;

        TileSizeOptimizer opt;
        const int chosen = opt.find_optimal_tile_size(engine, mc, cfg, 1024, 1024);

        CHECK(chosen == 64 || chosen == 128);
        // Synchronous fp32 process() must not be called when u8 queue is supported.
        CHECK(engine.calls_by_tile.empty());
        // With 2x2 chunk (4 tiles), warmup=2 -> 1 warmup call, iterations=10 -> 3 timed calls = 4 calls total.
        CHECK(engine.queue_calls_by_tile[64] == 4);
        CHECK(engine.queue_calls_by_tile[128] == 4);
        CHECK(engine.queue_tiles_by_tile[128] == 16);
        // 192 stopped on call #2 (first timed failure).
        CHECK(engine.queue_calls_by_tile[192] == 2);
        // >= 256 stopped on call #1 (warmup OOM).
        CHECK(engine.queue_calls_by_tile[256] == 1);
        CHECK(engine.queue_calls_by_tile[512] == 1);

        const ParsedCache parsed = parse_cache_json(cache_file.read_text());
        CHECK(parsed.version == 3);
        bool saw_128 = false;
        for (const auto& row : parsed.rows) {
            if (row.hw == "gpu-u8-queue" && row.model == "m-u8-queue") {
                CHECK(row.tile == 64 || row.tile == 128);
                CHECK(row.tps > 0.0);
                if (row.tile == 128) {
                    saw_128 = true;
                }
            }
        }
        CHECK(saw_128);
    }

    // 8. Real ModelConstraints limits & GPU u8/fp16 memory accounting:
    //    calculate_tile_memory accounts for u8 I/O + fp16 activations, and
    //    benchmark_tile_size records real model_size_mb + memory_multiplier
    //    instead of dummy_model.
    {
        TileSizeOptimizer opt;
        ModelConstraints heavy;
        heavy.model_name = "m-heavy";
        heavy.model_size_mb = 200;
        heavy.memory_multiplier = 20.0f;

        const size_t fp32_mem_256 = opt.calculate_tile_memory(256, 3, 2, heavy, false);
        const size_t gpu_u8_mem_256 = opt.calculate_tile_memory(256, 3, 2, heavy, true);
        const size_t gpu_u8_mem_384 = opt.calculate_tile_memory(384, 3, 2, heavy, true);
        // GPU u8/fp16 memory must be strictly less than fp32 for the same model.
        CHECK(gpu_u8_mem_256 < fp32_mem_256);
        // Both must include the 200 MB base model footprint.
        CHECK(gpu_u8_mem_256 > 200);
        CHECK(gpu_u8_mem_384 > gpu_u8_mem_256);

        // Set VRAM budget so usable (80%) allows 256 but rejects >= 384 under
        // real ModelConstraints + GPU u8/fp16 sizing.
        const size_t target_usable = gpu_u8_mem_256 + 5;
        CHECK(gpu_u8_mem_384 > target_usable);

        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-real-model";
        engine.model = "m-heavy";
        engine.scale = 2;
        engine.u8_queue_supported = true;
        engine.vram_budget_mb = (target_usable * 100 + 79) / 80; // usable_memory_mb >= target_usable

        ProcessingConfig cfg;
        cfg.min_tile_size = 128;
        cfg.max_tile_size = 384;

        const int chosen = opt.find_optimal_tile_size(engine, heavy, cfg, 1024, 1024);
        CHECK(chosen >= 128 && chosen <= 256);
        CHECK(engine.queue_calls_by_tile[256] == 4);
        CHECK(engine.queue_calls_by_tile.find(384) == engine.queue_calls_by_tile.end());

        // Persisted mem_mb must match real ModelConstraints (not dummy_model).
        const ParsedCache parsed = parse_cache_json(cache_file.read_text());
        bool checked_256 = false;
        for (const auto& row : parsed.rows) {
            if (row.hw == "gpu-real-model" && row.model == "m-heavy" && row.tile == 256) {
                CHECK(row.mem_mb == gpu_u8_mem_256);
                checked_256 = true;
            }
        }
        CHECK(checked_256);
    }

    // 9. Exact tile counts via TileProcessor::compute_tile_layout:
    //    when step < image_dim <= tile_size (or image_dim < tile_size),
    //    compute_tile_layout places exactly 1 tile per axis (not 2).
    {
        // Case A: image 256x256, overlap 16.
        //   tile 192 (step 176) -> 2x2 = 4 tiles @ 1.5 ms = 6.0 ms
        //   tile 256 (step 240) -> 1x1 = 1 tile  @ 3.0 ms = 3.0 ms (old formula counted 4 tiles = 12 ms!)
        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-exact-layout-eq";
        engine.model = "m-layout-eq";
        engine.u8_queue_supported = true;
        engine.vram_budget_mb = 0;
        engine.sleep_us_by_tile[192] = 1500;
        engine.sleep_us_by_tile[256] = 3000;

        ModelConstraints mc;
        mc.model_name = "m-layout-eq";
        ProcessingConfig cfg;
        cfg.min_tile_size = 192;
        cfg.max_tile_size = 256;
        cfg.tile_overlap = 16;

        TileSizeOptimizer opt;
        const int chosen_eq = opt.find_optimal_tile_size(engine, mc, cfg, 256, 256);
        CHECK(chosen_eq == 256);

        // Case B: image 100x100 (< tile_size 128), overlap 16.
        //   tile 64  (step 48)  -> 2x2 = 4 tiles @ 1.5 ms = 6.0 ms
        //   tile 128 (step 112) -> 1x1 = 1 tile  @ 2.5 ms = 2.5 ms
        TileOptStubEngine engine_small;
        engine_small.device = DeviceType::GPU_VULKAN;
        engine_small.hw_id = "gpu-exact-layout-lt";
        engine_small.model = "m-layout-lt";
        engine_small.u8_queue_supported = true;
        engine_small.vram_budget_mb = 0;
        engine_small.sleep_us_by_tile[64] = 1500;
        engine_small.sleep_us_by_tile[128] = 2500;

        ModelConstraints mc_small;
        mc_small.model_name = "m-layout-lt";
        ProcessingConfig cfg_small;
        cfg_small.min_tile_size = 64;
        cfg_small.max_tile_size = 128;
        cfg_small.tile_overlap = 16;

        const int chosen_lt = opt.find_optimal_tile_size(engine_small, mc_small, cfg_small, 100, 100);
        CHECK(chosen_lt == 128);
    }

    // 10. Smaller-tile +5% tie-breaking:
    //     Part A: within +5% of min_time, choose the smallest qualifying tile
    //             (128 over 256) while ignoring slow smaller tiles (64).
    //     Part B: when smaller tiles are slower by >5%, choose the fastest
    //             larger tile (256), proving best_tile starts at the fastest
    //             candidate rather than candidates[0].
    {
        // Part A: 256x256 image, overlap 0:
        //   64  -> 16 tiles @ 4.0 ms = 64.0 ms (slow, outside +5%)
        //   128 ->  4 tiles @ 4.02 ms = 16.08 ms (~+1%, inside +5% -> chosen!)
        //   192 ->  4 tiles @ 6.0 ms = 24.0 ms (outside +5%)
        //   256 ->  1 tile  @ 16.0 ms = 16.0 ms (min_time)
        TileOptStubEngine engine_tie;
        engine_tie.device = DeviceType::GPU_VULKAN;
        engine_tie.hw_id = "gpu-tie-smaller";
        engine_tie.model = "m-tie-smaller";
        engine_tie.u8_queue_supported = true;
        engine_tie.vram_budget_mb = 0;
        engine_tie.sleep_us_by_tile[64] = 4000;
        engine_tie.sleep_us_by_tile[128] = 4020;
        engine_tie.sleep_us_by_tile[192] = 6000;
        engine_tie.sleep_us_by_tile[256] = 16000;

        ModelConstraints mc_tie;
        mc_tie.model_name = "m-tie-smaller";
        ProcessingConfig cfg_tie;
        cfg_tie.min_tile_size = 64;
        cfg_tie.max_tile_size = 256;
        cfg_tie.tile_overlap = 0;

        TileSizeOptimizer opt;
        const int chosen_tie = opt.find_optimal_tile_size(engine_tie, mc_tie, cfg_tie, 256, 256);
        CHECK(chosen_tie == 128);

        // Part B: 256x256 image, overlap 0:
        //   64  -> 16 tiles @ 4.0 ms = 64.0 ms (slow)
        //   128 ->  4 tiles @ 6.0 ms = 24.0 ms (+50%, outside +5%)
        //   192 ->  4 tiles @ 6.0 ms = 24.0 ms (+50%, outside +5%)
        //   256 ->  1 tile  @ 16.0 ms = 16.0 ms (fastest -> chosen!)
        TileOptStubEngine engine_fast_large;
        engine_fast_large.device = DeviceType::GPU_VULKAN;
        engine_fast_large.hw_id = "gpu-fast-large";
        engine_fast_large.model = "m-fast-large";
        engine_fast_large.u8_queue_supported = true;
        engine_fast_large.vram_budget_mb = 0;
        engine_fast_large.sleep_us_by_tile[64] = 4000;
        engine_fast_large.sleep_us_by_tile[128] = 6000;
        engine_fast_large.sleep_us_by_tile[192] = 6000;
        engine_fast_large.sleep_us_by_tile[256] = 16000;

        ModelConstraints mc_fast;
        mc_fast.model_name = "m-fast-large";
        const int chosen_fast = opt.find_optimal_tile_size(
            engine_fast_large, mc_fast, cfg_tie, 256, 256);
        CHECK(chosen_fast == 256);
    }

    std::println("test_tile_optimizer: all OK");
    return 0;
}
