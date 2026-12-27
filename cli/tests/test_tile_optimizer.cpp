// TileSizeOptimizer unit tests.
//
// Verifies:
//   1. Version-1 auto_tile_cache.json files are ignored on load and rewritten
//      as version 2 with only valid benchmark rows.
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

    std::map<int, int> calls_by_tile;

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }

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
        std::this_thread::sleep_for(std::chrono::microseconds(50));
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
        CHECK(v_hw && yyjson_is_str(v_hw));
        CHECK(v_model && yyjson_is_str(v_model));
        CHECK(v_device && yyjson_is_int(v_device));
        CHECK(v_tile && yyjson_is_int(v_tile));
        CHECK(v_tps && yyjson_is_num(v_tps));
        row.hw = yyjson_get_str(v_hw);
        row.model = yyjson_get_str(v_model);
        row.device = static_cast<int>(yyjson_get_sint(v_device));
        row.tile = static_cast<int>(yyjson_get_sint(v_tile));
        row.tps = yyjson_get_num(v_tps);
        out.rows.push_back(std::move(row));
    }
    return out;
}

} // namespace

int main() {
    TempCacheFile cache_file;
    set_env_var("UPIX_TILE_CACHE", cache_file.path.string().c_str());

    // 1. Version-1 cache invalidation: MUST run first so tile_bench_load_once()
    //    reads the pre-seeded version-1 file, ignores its poisoned 512 entry,
    //    probes fresh, and rewrites the cache file with version 2.
    {
        const int64_t now_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const int gpu_dev = static_cast<int>(DeviceType::GPU_VULKAN);
        const std::string poisoned_v1 =
            "{\"version\":1,\"entries\":["
            "{\"hw\":\"gpu-v1-test\",\"model\":\"m-v1\",\"device\":" + std::to_string(gpu_dev) +
            ",\"tile\":512,\"tps\":999999.0,\"mem_mb\":165,\"t\":" + std::to_string(now_sec) + "},"
            "{\"hw\":\"gpu-v1-test\",\"model\":\"m-v1\",\"device\":" + std::to_string(gpu_dev) +
            ",\"tile\":128,\"tps\":50.0,\"mem_mb\":10,\"t\":" + std::to_string(now_sec) + "}"
            "]}";
        cache_file.write_text(poisoned_v1);

        TileOptStubEngine engine;
        engine.device = DeviceType::GPU_VULKAN;
        engine.hw_id = "gpu-v1-test";
        engine.model = "m-v1";
        engine.vram_budget_mb = 0; // unknown VRAM -> probe all sizes
        engine.fail_at_or_above_tile = 256;

        ModelConstraints mc;
        mc.model_name = "m-v1";
        ProcessingConfig cfg;

        TileSizeOptimizer opt;
        const int chosen = opt.find_optimal_tile_size(engine, mc, cfg, 1024, 1024);

        // Poisoned 512 must not be chosen; valid sizes are 64, 128, 192.
        CHECK(chosen >= 64 && chosen <= 192);
        // Version-1 entries must have been ignored, so probing actually ran.
        CHECK(engine.calls_by_tile[128] == 12);
        CHECK(engine.calls_by_tile[512] == 1); // stopped on first OOM

        // Cache on disk must be rewritten as version 2 without any failed sizes.
        const ParsedCache parsed = parse_cache_json(cache_file.read_text());
        CHECK(parsed.version == 2);
        bool saw_192 = false;
        for (const auto& row : parsed.rows) {
            if (row.hw == "gpu-v1-test" && row.model == "m-v1") {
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
        CHECK(parsed.version == 2);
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

    std::println("test_tile_optimizer: all OK");
    return 0;
}
