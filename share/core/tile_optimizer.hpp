#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace upix {

class Engine;
struct ProcessingConfig;

// 设备性能档案（auto-tile 探测用，仅保留实际消费的字段）
struct DevicePerformanceProfile {
    size_t available_memory_mb = 0;

    struct TileBenchmark {
        int tile_size = 0;
        float tiles_per_second = 0.0f;
        size_t memory_usage_mb = 0;
        bool success = false;
        // Unix seconds of the measurement; 0 = unknown, treated as stale so
        // the size gets revalidated on the next probe instead of a legacy
        // entry living forever.
        int64_t measured_at_sec = 0;
    };
};

// 模型约束
struct ModelConstraints {
    std::string model_name;
    size_t model_size_mb = 0;
    float memory_multiplier = 10.0f;
    int min_tile_size = 0;
    int max_tile_size = 1024;
};

// 瓦片大小优化器
class TileSizeOptimizer {
public:
    auto find_optimal_tile_size(
        Engine& engine,
        const ModelConstraints& model,
        const ProcessingConfig& config,
        int image_width,
        int image_height
    ) -> int;

    auto profile_device(Engine& engine) -> DevicePerformanceProfile;

    auto calculate_tile_memory(
        int tile_size,
        int channels,
        int scale_factor,
        const ModelConstraints& model,
        bool use_gpu_u8_fp16 = false
    ) const -> size_t;

private:
    auto benchmark_tile_size(
        Engine& engine,
        const ModelConstraints& model,
        int tile_size,
        int iterations = 10,
        int warmup = 2
    ) -> DevicePerformanceProfile::TileBenchmark;
};

} // namespace upix
