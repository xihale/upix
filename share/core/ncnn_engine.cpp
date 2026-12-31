#include "engine.hpp"
#include "bicubic_rows.hpp"
#include "tile_processor.hpp"
#include "utils/logger.hpp"
#include "utils/benchmark.hpp"
#include <net.h>
#include <cpu.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <pipeline.h>
#endif
#include "ncnn_engine_impl.hpp"
#include "ncnn_gpu_pipeline_internal.hpp"
#include "groupnorm_layer.hpp"
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#include "gpu_precision.hpp"
#include "spirv_pack.hpp"
#endif
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <numeric>
#include <thread>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <expected>

// Platform-specific memory detection
#if defined(__linux__)
#include <sys/sysinfo.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace upix {

#if NCNN_VULKAN
namespace detail {

namespace {

struct VulkanDeviceModelLoadMutexRegistry {
    std::mutex mutex;
    std::unordered_map<const ncnn::VulkanDevice*, std::shared_ptr<std::mutex>> by_device;
};

VulkanDeviceModelLoadMutexRegistry& vulkan_device_model_load_mutex_registry() {
    static VulkanDeviceModelLoadMutexRegistry registry;
    return registry;
}

} // namespace

std::shared_ptr<std::mutex> acquire_vulkan_device_model_load_mutex(const ncnn::VulkanDevice* vkdev) {
    if (vkdev == nullptr) {
        return std::make_shared<std::mutex>();
    }
    auto& registry = vulkan_device_model_load_mutex_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto& entry = registry.by_device[vkdev];
    if (!entry) {
        entry = std::make_shared<std::mutex>();
    }
    return entry;
}

void clear_vulkan_device_model_load_mutexes() {
    auto& registry = vulkan_device_model_load_mutex_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.by_device.clear();
}

namespace {

// ncnn's least_common_multiple (allocator.cpp static) for alignment math.
size_t lcm_size(size_t a, size_t b) {
    if (a == 0 || b == 0) return 0;
    return a / std::gcd(a, b) * b;
}

constexpr size_t kPreferredBlockSize = 16 * 1024 * 1024; // ncnn VkBlobAllocator default
constexpr size_t kDefaultFallbackBudgetMb = 1024;
constexpr size_t kDefaultMinBudgetMb = 256;
constexpr size_t kDefaultMaxBudgetMb = 4096;

std::optional<size_t> parse_env_budget_mb(const char* env_value_or_null) {
    if (env_value_or_null == nullptr || *env_value_or_null == '\0') {
        return std::nullopt;
    }
    try {
        const long value = std::stol(env_value_or_null);
        if (value >= 0) {
            return static_cast<size_t>(value);
        }
    } catch (...) {
        // malformed -> fall back to default
    }
    return std::nullopt;
}

size_t compute_trim_hysteresis_bytes(size_t global_budget) {
    return std::min(kPreferredBlockSize, global_budget / 8);
}

// Per-VulkanDevice registry of budgeted allocators (seed fills it). Pointer
// identity, no RTTI (Android builds run -fno-rtti): lets the guard's trim
// hook tell budgeted allocators from plain ncnn ones without locking
// g_budgeted_registry_mutex on the hot path, while keeping each GPU's bound
// byte accounting and eviction strictly isolated.
struct DeviceBlobBudgetState {
    std::atomic<size_t> bound_bytes{0};
    std::vector<BudgetedVkBlobAllocator*> allocators;
};

std::mutex g_budgeted_registry_mutex;
std::unordered_map<const ncnn::VulkanDevice*, std::unique_ptr<DeviceBlobBudgetState>> g_device_blob_states;

constexpr size_t kFastRegistrySlots = 64;
std::atomic<uintptr_t> g_fast_registry_slots[kFastRegistrySlots]{};
std::atomic<size_t> g_fast_registry_high_water{0};
std::atomic<size_t> g_budgeted_allocator_count{0};
std::atomic<size_t> g_budgeted_overflow_count{0};

std::pair<BudgetedVkBlobAllocator*, DeviceBlobBudgetState*>
find_budgeted_allocator_locked(ncnn::VkAllocator* allocator) {
    if (allocator == nullptr) return {nullptr, nullptr};
    for (auto& [dev, state] : g_device_blob_states) {
        for (auto* candidate : state->allocators) {
            if (candidate == allocator) {
                return {candidate, state.get()};
            }
        }
    }
    return {nullptr, nullptr};
}

// Lock-free pointer-identity check for the hot path. Only compares pointer
// values against atomic slots and never dereferences other allocators, so
// concurrent unregister of unrelated allocators is safe.
BudgetedVkBlobAllocator* lookup_budgeted_allocator_lockfree(ncnn::VkAllocator* allocator) {
    if (allocator == nullptr) return nullptr;
    if (g_budgeted_allocator_count.load(std::memory_order_acquire) == 0) {
        return nullptr;
    }
    const uintptr_t target = reinterpret_cast<uintptr_t>(allocator);
    const size_t limit = std::min(g_fast_registry_high_water.load(std::memory_order_acquire),
                                  kFastRegistrySlots);
    for (size_t i = 0; i < limit; ++i) {
        if (g_fast_registry_slots[i].load(std::memory_order_acquire) == target) {
            return static_cast<BudgetedVkBlobAllocator*>(allocator);
        }
    }
    if (g_budgeted_overflow_count.load(std::memory_order_acquire) == 0) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_budgeted_registry_mutex);
    return find_budgeted_allocator_locked(allocator).first;
}

} // namespace

void register_budgeted_blob_allocator(BudgetedVkBlobAllocator* allocator) {
    if (allocator == nullptr) return;
    std::lock_guard<std::mutex> lock(g_budgeted_registry_mutex);
    const ncnn::VulkanDevice* key = allocator->budget_device();
    auto& state = g_device_blob_states[key];
    if (!state) {
        state = std::make_unique<DeviceBlobBudgetState>();
    }
    if (std::find(state->allocators.begin(), state->allocators.end(), allocator) == state->allocators.end()) {
        state->allocators.push_back(allocator);
        allocator->on_register(&state->bound_bytes);
        const uintptr_t addr = reinterpret_cast<uintptr_t>(allocator);
        bool placed = false;
        for (size_t i = 0; i < kFastRegistrySlots; ++i) {
            if (g_fast_registry_slots[i].load(std::memory_order_relaxed) == 0) {
                g_fast_registry_slots[i].store(addr, std::memory_order_release);
                const size_t prev_hw = g_fast_registry_high_water.load(std::memory_order_relaxed);
                if (i + 1 > prev_hw) {
                    g_fast_registry_high_water.store(i + 1, std::memory_order_release);
                }
                placed = true;
                break;
            }
        }
        if (!placed) {
            g_budgeted_overflow_count.fetch_add(1, std::memory_order_release);
        }
        g_budgeted_allocator_count.fetch_add(1, std::memory_order_release);
    }
}

void unregister_budgeted_blob_allocator(BudgetedVkBlobAllocator* allocator) {
    if (allocator == nullptr) return;
    std::lock_guard<std::mutex> lock(g_budgeted_registry_mutex);
    const ncnn::VulkanDevice* key = allocator->budget_device();
    auto it = g_device_blob_states.find(key);
    if (it != g_device_blob_states.end() && std::erase(it->second->allocators, allocator) > 0) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(allocator);
        bool removed = false;
        for (size_t i = 0; i < kFastRegistrySlots; ++i) {
            if (g_fast_registry_slots[i].load(std::memory_order_relaxed) == addr) {
                g_fast_registry_slots[i].store(0, std::memory_order_release);
                removed = true;
                break;
            }
        }
        if (!removed) {
            size_t ov = g_budgeted_overflow_count.load(std::memory_order_relaxed);
            if (ov > 0) {
                g_budgeted_overflow_count.store(ov - 1, std::memory_order_release);
            }
        }
        allocator->on_unregister();
        g_budgeted_allocator_count.fetch_sub(1, std::memory_order_release);
        if (it->second->allocators.empty()) {
            g_device_blob_states.erase(it);
        }
    }
}

bool is_budgeted_blob_allocator(const ncnn::VkAllocator* allocator) {
    return lookup_budgeted_allocator_lockfree(const_cast<ncnn::VkAllocator*>(allocator)) != nullptr;
}

void begin_budgeted_blob_pass(ncnn::VkAllocator* allocator) {
    if (auto* budgeted = lookup_budgeted_allocator_lockfree(allocator)) {
        budgeted->begin_pass();
    }
}

void end_budgeted_blob_pass(ncnn::VkAllocator* allocator) {
    if (auto* budgeted = lookup_budgeted_allocator_lockfree(allocator)) {
        budgeted->end_pass();
    }
}

BudgetedVkBlobAllocator::~BudgetedVkBlobAllocator() {
    unregister_budgeted_blob_allocator(this);
    clear();
    std::lock_guard<std::mutex> lock(mutex_);
    for (ncnn::VkBufferMemory* ptr : buffer_header_pool_) {
        delete ptr;
    }
    buffer_header_pool_.clear();
}

bool is_budgeted_blob_allocator_within_high_watermark(const ncnn::VkAllocator* allocator) noexcept {
    if (allocator == nullptr) return true;
    BudgetedVkBlobAllocator* fast_budgeted =
        lookup_budgeted_allocator_lockfree(const_cast<ncnn::VkAllocator*>(allocator));
    if (fast_budgeted == nullptr) return true; // plain allocator: stock ncnn behavior

    const size_t fast_budget = fast_budgeted->budget_bytes();
    if (fast_budget == 0) {
        return true; // budget disabled
    }
    const size_t fast_hysteresis = compute_trim_hysteresis_bytes(fast_budget);
    const size_t fast_high_watermark =
        (fast_budget <= std::numeric_limits<size_t>::max() - fast_hysteresis)
            ? fast_budget + fast_hysteresis
            : std::numeric_limits<size_t>::max();
    if (auto* device_counter = fast_budgeted->device_bound_bytes(); device_counter != nullptr) {
        return device_counter->load(std::memory_order_acquire) <= fast_high_watermark;
    }
    return fast_budgeted->total_bound_bytes() <= fast_high_watermark;
}

void trim_budgeted_blob_allocator(ncnn::VkAllocator* allocator) {
    if (allocator == nullptr) return;
    if (is_budgeted_blob_allocator_within_high_watermark(allocator)) {
        return; // plain/unbudgeted or within per-device cap + hysteresis: skip registry mutex
    }

    std::lock_guard<std::mutex> lock(g_budgeted_registry_mutex);
    auto [budgeted, device_state] = find_budgeted_allocator_locked(allocator);
    if (budgeted == nullptr || device_state == nullptr) return; // unregistered concurrently

    auto& device_allocators = device_state->allocators;
    const size_t before_self = budgeted->total_bound_bytes();
    size_t before_total = 0;
    size_t participating_queues = 0;
    bool has_active_sibling = false;
    for (auto* candidate : device_allocators) {
        const size_t candidate_bound = candidate->total_bound_bytes();
        before_total += candidate_bound;
        const bool candidate_active = candidate->active_passes() > 0;
        if (candidate != budgeted && candidate_active) {
            has_active_sibling = true;
        }
        if (candidate == budgeted || candidate_bound > 0 || candidate_active) {
            ++participating_queues;
        }
    }

    const size_t device_budget = budgeted->budget_bytes();
    const size_t queue_count = std::max<size_t>(1, participating_queues);
    const size_t fair_share = device_budget / queue_count;
    const size_t hysteresis_bytes = compute_trim_hysteresis_bytes(device_budget);
    const size_t high_watermark = (device_budget <= std::numeric_limits<size_t>::max() - hysteresis_bytes)
                                      ? device_budget + hysteresis_bytes
                                      : std::numeric_limits<size_t>::max();

    size_t total_bound = before_total;

    // Enforce a per-device cache cap across all seeded queues on this device
    // with hysteresis (skip trimming on minor single-block overshoots) and a
    // fair per-queue floor:
    //   1. Evict fully-free blocks from OTHER idle queues on this device that
    //      exceed their fair share first (largest bound total first),
    //   2. Then evict from other idle queues on this device at/below fair share
    //      if still over the device budget,
    //   3. Trim this finishing queue itself if other idle queues couldn't
    //      absorb the excess, stopping at fair_share while a sibling on this
    //      device has an active pass so concurrent slots keep warm blocks.
    // Active allocators (active_passes > 0) are never evicted.
    if (device_budget > 0 && total_bound > high_watermark) {
        std::vector<bool> exhausted(device_allocators.size(), false);

        auto evict_other_idle = [&](size_t min_bound_exclusive) {
            while (total_bound > device_budget) {
                size_t best_idx = device_allocators.size();
                size_t best_bound = 0;
                for (size_t i = 0; i < device_allocators.size(); ++i) {
                    if (exhausted[i]) continue;
                    auto* candidate = device_allocators[i];
                    if (candidate == budgeted) continue;
                    if (candidate->active_passes() != 0) continue;
                    const size_t candidate_bound = candidate->total_bound_bytes();
                    if (candidate_bound <= min_bound_exclusive) continue;
                    if (candidate_bound > best_bound) {
                        best_bound = candidate_bound;
                        best_idx = i;
                    }
                }
                if (best_idx == device_allocators.size()) break;
                const size_t freed = device_allocators[best_idx]->evict_one_block_if_idle();
                if (freed > 0) {
                    total_bound -= std::min(total_bound, freed);
                } else {
                    exhausted[best_idx] = true;
                }
            }
        };

        // Phase 1: evict other idle queues exceeding their fair per-queue share.
        evict_other_idle(fair_share);
        // Phase 2: evict remaining other idle queues if still over device budget.
        evict_other_idle(0);
        // Phase 3: trim the finishing queue itself if still over device budget,
        // preserving its fair share while a sibling on this device is active.
        const size_t self_floor = has_active_sibling ? fair_share : 0;
        while (total_bound > device_budget && budgeted->total_bound_bytes() > self_floor) {
            const size_t freed = budgeted->evict_one_block_if_idle();
            if (freed == 0) break;
            total_bound -= std::min(total_bound, freed);
        }
    }

    const size_t after_self = budgeted->total_bound_bytes();
    if (before_self != after_self || before_total != total_bound) {
        LOG_INFO("Engine",
                 "GPU blob cache trim: self {} MB -> {} MB, device total {} MB -> {} MB "
                 "(budget {} MB, fair share {} MB)",
                 before_self / (1024 * 1024), after_self / (1024 * 1024), before_total / (1024 * 1024),
                 total_bound / (1024 * 1024), device_budget / (1024 * 1024), fair_share / (1024 * 1024));
    }
}

namespace {

constexpr size_t kUnsetStagingBudget = std::numeric_limits<size_t>::max();
std::atomic<size_t> g_cached_staging_budget_bytes{kUnsetStagingBudget};

constexpr int64_t kForceBudgetUncached = -2;
constexpr int64_t kForceBudgetNone = -1;
std::atomic<int64_t> g_cached_force_budget_mb{kForceBudgetUncached};

} // namespace

size_t gpu_staging_retention_budget_from(const char* env_value_or_null) {
    constexpr size_t kDefaultStagingBudgetMb = 32;
    if (env_value_or_null != nullptr && *env_value_or_null != '\0') {
        try {
            const long value = std::stol(env_value_or_null);
            if (value == 0) return 0; // explicit disable -> always clear staging
            if (value > 0) return static_cast<size_t>(value) * 1024 * 1024;
        } catch (...) {
            // malformed -> fall through to default
        }
    }
    return kDefaultStagingBudgetMb * 1024 * 1024;
}

size_t gpu_staging_retention_budget_bytes() {
    const size_t cached = g_cached_staging_budget_bytes.load(std::memory_order_acquire);
    if (cached != kUnsetStagingBudget) {
        return cached;
    }
    const size_t resolved = gpu_staging_retention_budget_from(std::getenv("UPIX_GPU_STAGING_BUDGET_MB"));
    g_cached_staging_budget_bytes.store(resolved, std::memory_order_release);
    return resolved;
}

std::optional<size_t> gpu_force_budget_mb_from(const char* env_value_or_null) {
    if (env_value_or_null != nullptr && *env_value_or_null != '\0') {
        try {
            return static_cast<size_t>(std::max(0, std::stoi(env_value_or_null)));
        } catch (...) {
        }
    }
    return std::nullopt;
}

std::optional<size_t> cached_gpu_force_budget_mb() {
    int64_t cached = g_cached_force_budget_mb.load(std::memory_order_acquire);
    if (cached == kForceBudgetUncached) {
        const auto parsed = gpu_force_budget_mb_from(std::getenv("UPIX_GPU_FORCE_BUDGET_MB"));
        cached = parsed.has_value() ? static_cast<int64_t>(*parsed) : kForceBudgetNone;
        g_cached_force_budget_mb.store(cached, std::memory_order_release);
    }
    if (cached >= 0) {
        return static_cast<size_t>(cached);
    }
    return std::nullopt;
}

void reset_gpu_env_budget_caches() {
    g_cached_staging_budget_bytes.store(kUnsetStagingBudget, std::memory_order_release);
    g_cached_force_budget_mb.store(kForceBudgetUncached, std::memory_order_release);
}

// ── Blob allocator budget (UPIX_GPU_BLOB_BUDGET_MB) ─────────────────────────
// ncnn's blob allocator caches every freed buffer for reuse and never returns
// VRAM to the driver until destruction, so the inference working set grows to
// the high-water mark of live + fragmented cache (measured 1.4 GB on a 12MP×4
// run). The budgeted allocator below caps the *cache* portion; live
// allocations always win.

size_t gpu_blob_budget_from(size_t heap_budget_mb, const char* env_value_or_null) {
    if (const auto parsed = parse_env_budget_mb(env_value_or_null); parsed.has_value()) {
        if (*parsed == 0) return 0; // explicit disable -> stock ncnn behavior
        return *parsed * 1024 * 1024;
    }
    const size_t default_mb =
        (heap_budget_mb == 0)
            ? kDefaultFallbackBudgetMb
            : std::min(heap_budget_mb,
                       std::clamp(heap_budget_mb / 2, kDefaultMinBudgetMb, kDefaultMaxBudgetMb));
    return default_mb * 1024 * 1024;
}

BudgetedVkBlobAllocator::BudgetedVkBlobAllocator(const ncnn::VulkanDevice* dev, size_t budget_bytes, bool device_seeded,
                                                 const ncnn::VulkanDevice* budget_device)
    : ncnn::VkAllocator(dev), budget_bytes_(budget_bytes),
      budget_device_(budget_device != nullptr ? budget_device : dev), device_seeded_(device_seeded) {
    buffer_offset_alignment_ = vkdev->info.buffer_offset_alignment();
    bind_memory_offset_alignment_ = vkdev->info.buffer_image_granularity();

    if (vkdev->info.type() == 1) {
        // Integrated GPU: ncnn widens the alignment so host-mapped access and
        // non-coherent flushes stay valid on device-local host-visible memory.
        buffer_offset_alignment_ = lcm_size(buffer_offset_alignment_,
                                            vkdev->info.memory_map_alignment());
        buffer_offset_alignment_ = lcm_size(buffer_offset_alignment_,
                                            vkdev->info.non_coherent_atom_size());
    }
    if (vkdev->info.support_VK_KHR_robustness2() || vkdev->info.support_VK_EXT_robustness2()) {
        buffer_offset_alignment_ = lcm_size(
            buffer_offset_alignment_,
            vkdev->info.queryRobustness2Properties().robustStorageBufferAccessSizeAlignment);
    }

    block_size_ = ncnn::alignSize(kPreferredBlockSize, static_cast<int>(buffer_offset_alignment_));
}

namespace {

size_t recompute_max_free_range(const std::vector<std::pair<size_t, size_t>>& ranges) {
    size_t max_len = 0;
    for (const auto& r : ranges) {
        if (r.second > max_len) {
            max_len = r.second;
        }
    }
    return max_len;
}

} // namespace

size_t coalesce_free_range(std::vector<std::pair<size_t, size_t>>& ranges, size_t offset, size_t capacity) {
    if (capacity == 0) {
        return 0;
    }
    auto it = std::lower_bound(ranges.begin(), ranges.end(), offset,
                               [](const std::pair<size_t, size_t>& r, size_t off) { return r.first < off; });

    const bool merge_left = (it != ranges.begin()) && (std::prev(it)->first + std::prev(it)->second == offset);
    const bool merge_right = (it != ranges.end()) && (offset + capacity == it->first);

    if (merge_left && merge_right) {
        auto prev = std::prev(it);
        prev->second = it->first + it->second - prev->first;
        const size_t merged = prev->second;
        ranges.erase(it);
        return merged;
    }
    if (merge_left) {
        auto prev = std::prev(it);
        prev->second += capacity;
        return prev->second;
    }
    if (merge_right) {
        it->first = offset;
        it->second += capacity;
        return it->second;
    }
    ranges.emplace(it, offset, capacity);
    return capacity;
}

void BudgetedVkBlobAllocator::select_memory_type_index(uint32_t& memory_type_index,
                                                       uint32_t memory_type_bits) {
    // Memory type selection identical to ncnn VkBlobAllocator (integrated GPUs
    // prefer unified memory unless a larger device-local heap exists).
    if (memory_type_index != static_cast<uint32_t>(-1)) {
        return;
    }
    if (vkdev->info.type() == 1) {
        memory_type_index = vkdev->find_memory_index(
            memory_type_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
        const uint32_t device_local_memory_type_index = vkdev->find_memory_index(
            memory_type_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        const auto& memory_properties = vkdev->info.physicalDeviceMemoryProperties();
        const uint32_t selected_heap_index =
            memory_properties.memoryTypes[memory_type_index].heapIndex;
        const uint32_t device_local_heap_index =
            memory_properties.memoryTypes[device_local_memory_type_index].heapIndex;
        if (device_local_heap_index < selected_heap_index &&
            memory_properties.memoryHeaps[device_local_heap_index].size >
                memory_properties.memoryHeaps[selected_heap_index].size) {
            memory_type_index = device_local_memory_type_index;
        }
    } else {
        // Discrete GPU: device local.
        memory_type_index = vkdev->find_memory_index(
            memory_type_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    }
    mappable = vkdev->is_mappable(memory_type_index);
    coherent = vkdev->is_coherent(memory_type_index);
}

ncnn::VkBufferMemory* BudgetedVkBlobAllocator::acquire_buffer_header() {
    if (!buffer_header_pool_.empty()) {
        ncnn::VkBufferMemory* ptr = buffer_header_pool_.back();
        buffer_header_pool_.pop_back();
        *ptr = ncnn::VkBufferMemory{};
        return ptr;
    }
    return new ncnn::VkBufferMemory;
}

void BudgetedVkBlobAllocator::release_buffer_header(ncnn::VkBufferMemory* ptr) {
    if (buffer_header_pool_.size() < kMaxPooledBufferHeaders) {
        buffer_header_pool_.push_back(ptr);
    } else {
        delete ptr;
    }
}

bool BudgetedVkBlobAllocator::evict_fully_free_buffer_block() {
    size_t victim_idx = buffer_blocks_.size();
    uint64_t oldest_gen = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < buffer_blocks_.size(); ++i) {
        if (buffer_blocks_[i].free_bytes != buffer_blocks_[i].capacity) continue; // live buffers carved out
        if (victim_idx == buffer_blocks_.size() || buffer_blocks_[i].last_used_generation < oldest_gen) {
            oldest_gen = buffer_blocks_[i].last_used_generation;
            victim_idx = i;
        }
    }
    if (victim_idx == buffer_blocks_.size()) {
        return false;
    }

    auto& victim = buffer_blocks_[victim_idx];
    const VkBuffer victim_buffer = victim.header->buffer;
    const size_t victim_capacity = victim.capacity;
    if (mappable) ncnn::vkUnmapMemory(vkdev->vkdevice(), victim.header->memory);
    ncnn::vkDestroyBuffer(vkdev->vkdevice(), victim.header->buffer, 0);
    ncnn::vkFreeMemory(vkdev->vkdevice(), victim.header->memory, 0);
    bound_bytes_.fetch_sub(victim_capacity, std::memory_order_release);
    if (auto* device_counter = device_bound_bytes_.load(std::memory_order_relaxed);
        registered_ && device_counter != nullptr) {
        device_counter->fetch_sub(victim_capacity, std::memory_order_acq_rel);
    }
    delete victim.header;
    buffer_block_index_.erase(victim_buffer);
    const size_t last_idx = buffer_blocks_.size() - 1;
    if (victim_idx != last_idx) {
        buffer_blocks_[victim_idx] = std::move(buffer_blocks_[last_idx]);
        buffer_block_index_[buffer_blocks_[victim_idx].header->buffer] = victim_idx;
    }
    buffer_blocks_.pop_back();
    return true;
}

bool BudgetedVkBlobAllocator::evict_fully_free_image_block() {
    size_t victim_idx = image_blocks_.size();
    uint64_t oldest_gen = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < image_blocks_.size(); ++i) {
        if (image_blocks_[i].free_bytes != image_blocks_[i].capacity) continue;
        if (victim_idx == image_blocks_.size() || image_blocks_[i].last_used_generation < oldest_gen) {
            oldest_gen = image_blocks_[i].last_used_generation;
            victim_idx = i;
        }
    }
    if (victim_idx == image_blocks_.size()) {
        return false;
    }

    auto& victim = image_blocks_[victim_idx];
    const VkDeviceMemory victim_memory = victim.memory;
    const size_t victim_capacity = victim.capacity;
    ncnn::vkFreeMemory(vkdev->vkdevice(), victim.memory, 0);
    bound_image_bytes_.fetch_sub(victim_capacity, std::memory_order_release);
    if (auto* device_counter = device_bound_bytes_.load(std::memory_order_relaxed);
        registered_ && device_counter != nullptr) {
        device_counter->fetch_sub(victim_capacity, std::memory_order_acq_rel);
    }
    image_block_index_.erase(victim_memory);
    const size_t last_idx = image_blocks_.size() - 1;
    if (victim_idx != last_idx) {
        image_blocks_[victim_idx] = std::move(image_blocks_[last_idx]);
        image_block_index_[image_blocks_[victim_idx].memory] = victim_idx;
    }
    image_blocks_.pop_back();
    return true;
}

size_t BudgetedVkBlobAllocator::bound_bytes() const {
    return bound_bytes_.load(std::memory_order_acquire);
}

size_t BudgetedVkBlobAllocator::bound_image_bytes() const {
    return bound_image_bytes_.load(std::memory_order_acquire);
}

size_t BudgetedVkBlobAllocator::total_bound_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bound_bytes_.load(std::memory_order_relaxed) +
           bound_image_bytes_.load(std::memory_order_relaxed);
}

size_t BudgetedVkBlobAllocator::active_passes() const {
    return active_passes_.load(std::memory_order_acquire);
}

void BudgetedVkBlobAllocator::begin_pass() {
    active_passes_.fetch_add(1, std::memory_order_acq_rel);
}

void BudgetedVkBlobAllocator::end_pass() {
    size_t cur = active_passes_.load(std::memory_order_relaxed);
    while (cur > 0 && !active_passes_.compare_exchange_weak(
                          cur, cur - 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}

void BudgetedVkBlobAllocator::on_register(std::atomic<size_t>* device_bound_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!registered_) {
        registered_ = true;
        device_bound_bytes_.store(device_bound_bytes, std::memory_order_release);
        const size_t total = bound_bytes_.load(std::memory_order_relaxed) +
                             bound_image_bytes_.load(std::memory_order_relaxed);
        if (total > 0 && device_bound_bytes != nullptr) {
            device_bound_bytes->fetch_add(total, std::memory_order_acq_rel);
        }
    }
}

void BudgetedVkBlobAllocator::on_unregister() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (registered_) {
        registered_ = false;
        std::atomic<size_t>* device_counter = device_bound_bytes_.exchange(nullptr, std::memory_order_acq_rel);
        const size_t total = bound_bytes_.load(std::memory_order_relaxed) +
                             bound_image_bytes_.load(std::memory_order_relaxed);
        if (total > 0 && device_counter != nullptr) {
            device_counter->fetch_sub(total, std::memory_order_acq_rel);
        }
    }
}

void BudgetedVkBlobAllocator::trim_to_budget() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_passes_.load(std::memory_order_acquire) != 0) return;
    while (bound_bytes_.load(std::memory_order_relaxed) > budget_bytes_ &&
           evict_fully_free_buffer_block()) {
    }
    while (bound_image_bytes_.load(std::memory_order_relaxed) > budget_bytes_ &&
           evict_fully_free_image_block()) {
    }
}

size_t BudgetedVkBlobAllocator::evict_one_block_if_idle() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_passes_.load(std::memory_order_acquire) != 0) return 0;
    const size_t before = bound_bytes_.load(std::memory_order_relaxed) +
                          bound_image_bytes_.load(std::memory_order_relaxed);
    if (evict_fully_free_buffer_block() || evict_fully_free_image_block()) {
        const size_t after = bound_bytes_.load(std::memory_order_relaxed) +
                             bound_image_bytes_.load(std::memory_order_relaxed);
        return before - after;
    }
    return 0;
}

void BudgetedVkBlobAllocator::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t prev_total = bound_bytes_.load(std::memory_order_relaxed) +
                              bound_image_bytes_.load(std::memory_order_relaxed);
    for (auto& block : buffer_blocks_) {
        if (mappable) ncnn::vkUnmapMemory(vkdev->vkdevice(), block.header->memory);
        ncnn::vkDestroyBuffer(vkdev->vkdevice(), block.header->buffer, 0);
        ncnn::vkFreeMemory(vkdev->vkdevice(), block.header->memory, 0);
        delete block.header;
    }
    buffer_blocks_.clear();
    buffer_block_index_.clear();
    bound_bytes_.store(0, std::memory_order_release);

    for (auto& block : image_blocks_) {
        ncnn::vkFreeMemory(vkdev->vkdevice(), block.memory, 0);
    }
    image_blocks_.clear();
    image_block_index_.clear();
    bound_image_bytes_.store(0, std::memory_order_release);

    if (auto* device_counter = device_bound_bytes_.load(std::memory_order_relaxed);
        registered_ && device_counter != nullptr && prev_total > 0) {
        device_counter->fetch_sub(prev_total, std::memory_order_acq_rel);
    }
}

ncnn::VkBufferMemory* BudgetedVkBlobAllocator::fastMalloc(size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t aligned_size = ncnn::alignSize(size, static_cast<int>(buffer_offset_alignment_));

    // First fit in existing blocks' free ranges (skip undersized blocks in O(1)).
    for (auto& block : buffer_blocks_) {
        if (block.max_free_range < aligned_size) continue;
        for (auto it = block.free_ranges.begin(); it != block.free_ranges.end(); ++it) {
            if (it->second < aligned_size) continue;

            ncnn::VkBufferMemory* ptr = acquire_buffer_header();
            ptr->buffer = block.header->buffer;
            ptr->offset = it->first;
            ptr->memory = block.header->memory;
            ptr->capacity = aligned_size;
            ptr->mapped_ptr = block.header->mapped_ptr;
            ptr->memory_type_index = block.header->memory_type_index;
            ptr->access_flags = 0;
            ptr->stage_flags = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

            const size_t prev_range_size = it->second;
            if (it->second == aligned_size) {
                block.free_ranges.erase(it);
            } else {
                it->first += aligned_size;
                it->second -= aligned_size;
            }
            block.free_bytes -= aligned_size;
            if (prev_range_size == block.max_free_range) {
                block.max_free_range = recompute_max_free_range(block.free_ranges);
            }
            block.last_used_generation = ++generation_;
            return ptr;
        }
    }

    size_t new_block_size = std::max(block_size_, aligned_size);

    // NOTE: no release-on-malloc here. A "fully free" block inside ncnn can
    // still be referenced by recorded-but-pending command buffers (ncnn
    // tracks command lifetime for images only), so freeing bound memory at
    // malloc time is a device-loss hazard mid-pass (observed: vkWaitForFences
    // -4). All releases happen in trim_to_budget(), called only from the
    // VkAllocGuard destructor — after this pass's submits completed.

    ncnn::VkBufferMemory* block_header = new ncnn::VkBufferMemory;

    block_header->buffer = create_buffer(
        new_block_size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    block_header->offset = 0;

    VkMemoryRequirements memoryRequirements;
    ncnn::vkGetBufferMemoryRequirements(vkdev->vkdevice(), block_header->buffer, &memoryRequirements);

    select_memory_type_index(buffer_memory_type_index, memoryRequirements.memoryTypeBits);

    block_header->memory = allocate_memory(memoryRequirements.size, buffer_memory_type_index);
    if (!block_header->memory) {
        // Driver refused: surface OOM to the caller (the engine OOM ladders
        // handle it). No cache release here — pending submits of this pass
        // may still reference fully-free blocks (see NOTE above).
        ncnn::vkDestroyBuffer(vkdev->vkdevice(), block_header->buffer, 0);
        delete block_header;
        return 0;
    }

    // Bind at zero offset (alignment already accounted for by requirements).
    ncnn::vkBindBufferMemory(vkdev->vkdevice(), block_header->buffer, block_header->memory, 0);

    block_header->mapped_ptr = 0;
    if (mappable) {
        ncnn::vkMapMemory(vkdev->vkdevice(), block_header->memory, 0, new_block_size, 0,
                    &block_header->mapped_ptr);
    }
    block_header->memory_type_index = buffer_memory_type_index;

    BufferBlock block;
    block.header = block_header;
    block.capacity = new_block_size;
    block.last_used_generation = ++generation_;
    if (new_block_size > aligned_size) {
        const size_t rem = new_block_size - aligned_size;
        block.free_ranges.emplace_back(aligned_size, rem);
        block.free_bytes = rem;
        block.max_free_range = rem;
    }
    buffer_block_index_[block_header->buffer] = buffer_blocks_.size();
    buffer_blocks_.push_back(std::move(block));
    bound_bytes_.fetch_add(new_block_size, std::memory_order_release);
    if (auto* device_counter = device_bound_bytes_.load(std::memory_order_relaxed);
        registered_ && device_counter != nullptr) {
        device_counter->fetch_add(new_block_size, std::memory_order_acq_rel);
    }

    ncnn::VkBufferMemory* ptr = acquire_buffer_header();
    ptr->buffer = block_header->buffer;
    ptr->offset = 0;
    ptr->memory = block_header->memory;
    ptr->capacity = aligned_size;
    ptr->mapped_ptr = block_header->mapped_ptr;
    ptr->memory_type_index = block_header->memory_type_index;
    ptr->access_flags = 0;
    ptr->stage_flags = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    return ptr;
}

void BudgetedVkBlobAllocator::fastFree(ncnn::VkBufferMemory* ptr) {
    if (ptr == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto idx_it = buffer_block_index_.find(ptr->buffer);
    if (idx_it == buffer_block_index_.end() || buffer_blocks_[idx_it->second].header->memory != ptr->memory) {
        LOG_WARNING("Engine", "budgeted blob allocator: wild buffer free {}", static_cast<void*>(ptr));
        delete ptr;
        return;
    }

    auto& block = buffer_blocks_[idx_it->second];
    const size_t merged_size = coalesce_free_range(block.free_ranges, ptr->offset, ptr->capacity);
    block.free_bytes += ptr->capacity;
    if (merged_size > block.max_free_range) {
        block.max_free_range = merged_size;
    }

    release_buffer_header(ptr);
}

ncnn::VkImageMemory* BudgetedVkBlobAllocator::fastMalloc(int w, int h, int c, size_t elemsize,
                                                         int elempack) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (elempack != 1 && elempack != 4 && elempack != 8) {
        LOG_WARNING("Engine", "budgeted blob allocator: elempack must be 1 4 8");
        return 0;
    }

    // Resolve format (ncnn VkBlobAllocator table).
    VkFormat format = VK_FORMAT_UNDEFINED;
    const auto ep = static_cast<size_t>(elempack);
    if (elemsize / ep == 4) {
        if (elempack == 1) format = VK_FORMAT_R32_SFLOAT;
        if (elempack == 4 || elempack == 8) format = VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    if (elemsize / ep == 2) {
        if (elempack == 1) format = VK_FORMAT_R16_SFLOAT;
        if (elempack == 4 || elempack == 8) format = VK_FORMAT_R16G16B16A16_SFLOAT;
    }
    if (elemsize / ep == 1) {
        if (elempack == 1) format = VK_FORMAT_R8_SINT;
        if (elempack == 4 || elempack == 8) format = VK_FORMAT_R8G8B8A8_SINT;
    }

    int width = w;
    int height = h;
    int depth = c;
    if (elempack == 8) width *= 2; // large elempack spills on image width

    if (width > static_cast<int>(vkdev->info.max_image_dimension_3d()) ||
        height > static_cast<int>(vkdev->info.max_image_dimension_3d()) ||
        depth > static_cast<int>(vkdev->info.max_image_dimension_3d())) {
        LOG_WARNING("Engine", "budgeted blob allocator: image dimension too large {}x{}x{}",
                    width, height, depth);
        return 0;
    }

    ncnn::VkImageMemory* ptr = new ncnn::VkImageMemory;

    ptr->image = create_image(width, height, depth, format, VK_IMAGE_TILING_OPTIMAL,
                              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    ptr->width = width;
    ptr->height = height;
    ptr->depth = depth;
    ptr->format = format;

    VkMemoryRequirements memoryRequirements;
    ncnn::vkGetImageMemoryRequirements(vkdev->vkdevice(), ptr->image, &memoryRequirements);

    const size_t size = memoryRequirements.size;
    const size_t alignment =
        std::max<VkDeviceSize>(memoryRequirements.alignment, bind_memory_offset_alignment_);
    const size_t aligned_size = ncnn::alignSize(size, static_cast<int>(alignment));

    // Bind into spare space of existing image memory blocks.
    for (auto& block : image_blocks_) {
        if (block.max_free_range < aligned_size) continue;
        for (auto it = block.free_ranges.begin(); it != block.free_ranges.end(); ++it) {
            const size_t bind_base_offset = it->first;
            const size_t bind_offset = ncnn::alignSize(bind_base_offset, static_cast<int>(alignment));
            const size_t budget_size = it->second;
            if (budget_size < aligned_size + (bind_offset - bind_base_offset)) continue;

            ptr->memory = block.memory;
            ptr->bind_offset = bind_offset;
            ptr->bind_capacity = aligned_size;
            ncnn::vkBindImageMemory(vkdev->vkdevice(), ptr->image, ptr->memory, ptr->bind_offset);

            ptr->mapped_ptr = 0;
            ptr->memory_type_index = image_memory_type_index;
            ptr->imageview = create_imageview(ptr->image, format);
            ptr->access_flags = 0;
            ptr->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            ptr->stage_flags = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            ptr->command_refcount = 0;

            size_t bound_range = aligned_size;
            if (bind_base_offset != bind_offset) {
                // Keep the management range aligned down to the true base.
                bound_range += (bind_offset - bind_base_offset);
                ptr->bind_offset = bind_base_offset;
                ptr->bind_capacity = bound_range;
            }

            if (budget_size == bound_range) {
                block.free_ranges.erase(it);
            } else {
                it->first += bound_range;
                it->second -= bound_range;
            }
            block.free_bytes -= bound_range;
            if (budget_size == block.max_free_range) {
                block.max_free_range = recompute_max_free_range(block.free_ranges);
            }
            block.last_used_generation = ++generation_;
            return ptr;
        }
    }

    select_memory_type_index(image_memory_type_index, memoryRequirements.memoryTypeBits);

    size_t new_block_size = std::max(block_size_, aligned_size);

    // Same rule as buffers: no release-on-malloc (trim_to_budget() only).
    ptr->memory = allocate_memory(new_block_size, image_memory_type_index);
    if (!ptr->memory) {
        ncnn::vkDestroyImage(vkdev->vkdevice(), ptr->image, 0);
        delete ptr;
        return 0;
    }
    ptr->bind_offset = 0;
    ptr->bind_capacity = aligned_size;

    ncnn::vkBindImageMemory(vkdev->vkdevice(), ptr->image, ptr->memory, ptr->bind_offset);

    ptr->mapped_ptr = 0;
    ptr->memory_type_index = image_memory_type_index;
    ptr->imageview = create_imageview(ptr->image, format);
    ptr->access_flags = 0;
    ptr->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    ptr->stage_flags = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    ptr->command_refcount = 0;

    ImageBlock block;
    block.memory = ptr->memory;
    block.capacity = new_block_size;
    block.last_used_generation = ++generation_;
    if (new_block_size > aligned_size) {
        const size_t rem = new_block_size - aligned_size;
        block.free_ranges.emplace_back(aligned_size, rem);
        block.free_bytes = rem;
        block.max_free_range = rem;
    }
    image_block_index_[block.memory] = image_blocks_.size();
    image_blocks_.push_back(std::move(block));
    bound_image_bytes_.fetch_add(new_block_size, std::memory_order_release);
    if (auto* device_counter = device_bound_bytes_.load(std::memory_order_relaxed);
        registered_ && device_counter != nullptr) {
        device_counter->fetch_add(new_block_size, std::memory_order_acq_rel);
    }

    return ptr;
}

void BudgetedVkBlobAllocator::fastFree(ncnn::VkImageMemory* ptr) {
    if (ptr == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto idx_it = image_block_index_.find(ptr->memory);
    if (idx_it == image_block_index_.end()) {
        LOG_WARNING("Engine", "budgeted blob allocator: wild image free {}", static_cast<void*>(ptr));
        if (!ptr->command_refcount) {
            ncnn::vkDestroyImageView(vkdev->vkdevice(), ptr->imageview, 0);
            ncnn::vkDestroyImage(vkdev->vkdevice(), ptr->image, 0);
            delete ptr;
        }
        return;
    }

    auto& block = image_blocks_[idx_it->second];
    const size_t merged_size = coalesce_free_range(block.free_ranges, ptr->bind_offset, ptr->bind_capacity);
    block.free_bytes += ptr->bind_capacity;
    if (merged_size > block.max_free_range) {
        block.max_free_range = merged_size;
    }

    if (!ptr->command_refcount) {
        ncnn::vkDestroyImageView(vkdev->vkdevice(), ptr->imageview, 0);
        ncnn::vkDestroyImage(vkdev->vkdevice(), ptr->image, 0);
        delete ptr;
    }
    // command_refcount > 0: ncnn's VkCompute dtor destroys the image and the
    // object once the last command reference drops (upstream contract).
}

void seed_budgeted_blob_allocator(const ncnn::VulkanDevice* dev) {
    if (dev == nullptr) return;
    static std::mutex seed_mutex;
    std::lock_guard<std::mutex> seed_lock(seed_mutex);
    {
        std::lock_guard<std::mutex> reg_lock(g_budgeted_registry_mutex);
        if (auto it = g_device_blob_states.find(dev); it != g_device_blob_states.end()) {
            for (const auto* candidate : it->second->allocators) {
                if (candidate->is_device_seeded()) {
                    return;
                }
            }
        }
    }

    const char* env = std::getenv("UPIX_GPU_BLOB_BUDGET_MB");
    const size_t heap_budget_mb = dev->get_heap_budget();
    const bool has_valid_env_override = parse_env_budget_mb(env).has_value();
    const size_t budget_bytes = gpu_blob_budget_from(heap_budget_mb, env);
    if (budget_bytes == 0) {
        static std::once_flag disabled_log_once;
        std::call_once(disabled_log_once, [] {
            LOG_INFO("Engine", "GPU blob allocator budget disabled (UPIX_GPU_BLOB_BUDGET_MB=0)");
        });
        return;
    }

    // ncnn pre-allocates one VkBlobAllocator per compute queue in the
    // device pool. Drain every slot, delete the drained (fresh, idle)
    // plain allocators, then refill all slots with budgeted ones so every
    // acquire_blob_allocator() — from any pipeline path — gets the cap.
    const uint32_t queue_count = std::max(1u, dev->info.compute_queue_count());
    std::vector<ncnn::VkAllocator*> drained;
    drained.reserve(queue_count);
    for (uint32_t i = 0; i < queue_count; ++i) {
        drained.push_back(dev->acquire_blob_allocator());
    }
    for (uint32_t i = 0; i < queue_count; ++i) {
        if (is_budgeted_blob_allocator(drained[i])) {
            dev->reclaim_blob_allocator(drained[i]);
            drained[i] = nullptr;
            continue;
        }
        auto* budgeted = new BudgetedVkBlobAllocator(dev, budget_bytes, /*device_seeded=*/true);
        register_budgeted_blob_allocator(budgeted);
        dev->reclaim_blob_allocator(budgeted);
    }
    for (ncnn::VkAllocator* plain : drained) {
        delete plain; // freshly pre-allocated by the device: nothing bound
    }

    LOG_INFO("Engine", "GPU blob allocator budget: {} MB (heap {} MB, {})",
             budget_bytes / (1024 * 1024), heap_budget_mb,
             has_valid_env_override ? "UPIX_GPU_BLOB_BUDGET_MB override" : "VRAM-scaled default");
}

ncnn::VkAllocator* acquire_budgeted_blob_allocator(ncnn::VulkanDevice* dev) {
    if (dev == nullptr) return nullptr;
    ncnn::VkAllocator* alloc = dev->acquire_blob_allocator();
    if (alloc == nullptr || is_budgeted_blob_allocator(alloc)) {
        return alloc;
    }

    const char* env = std::getenv("UPIX_GPU_BLOB_BUDGET_MB");
    const size_t budget_bytes = gpu_blob_budget_from(dev->get_heap_budget(), env);
    if (budget_bytes == 0) {
        return alloc;
    }

    // Pool was exhausted (e.g., single-compute-queue GPU with multi-slot
    // pipelines) and ncnn allocated a fresh plain VkBlobAllocator with nothing
    // bound. Replace it with a registered BudgetedVkBlobAllocator so total
    // bound VRAM stays under the configured global cap.
    delete alloc;
    auto* budgeted = new BudgetedVkBlobAllocator(dev, budget_bytes, /*device_seeded=*/false);
    register_budgeted_blob_allocator(budgeted);
    return budgeted;
}

} // namespace detail
#endif // NCNN_VULKAN

// Class declaration lives in ncnn_engine_impl.hpp; only out-of-line member
// function definitions below.

// The overwrite applies to every net this engine loads: upstream ncnn (still
// as of 20260526) has no Vulkan GroupNorm, so unpatched GN layers force a
// per-layer queue drain
// (RealPLKSR: 28 per tile, ~30% GPU utilization).
NCNNEngineImpl::NCNNEngineImpl() : net_(std::make_unique<ncnn::Net>()) {
    detail::register_groupnorm_override(*net_);
}
NCNNEngineImpl::~NCNNEngineImpl() { unload_model(); }

namespace {

std::optional<int> parse_non_negative_int(const char* raw) {
    if (raw == nullptr || *raw == '\0') {
        return std::nullopt;
    }
    const char* p = raw;
    while (*p != '\0' && std::isspace(static_cast<unsigned char>(*p))) {
        ++p;
    }
    if (*p == '\0' || *p == '-') {
        return std::nullopt;
    }
    errno = 0;
    char* end = nullptr;
    const long value = std::strtol(p, &end, 10);
    if (end == p || errno == ERANGE) {
        return std::nullopt;
    }
    while (*end != '\0' && std::isspace(static_cast<unsigned char>(*end))) {
        ++end;
    }
    if (*end != '\0' || value < 0 || value > std::numeric_limits<int>::max()) {
        return std::nullopt;
    }
    return static_cast<int>(value);
}

bool is_force_cpu_env() {
    const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
    return force_cpu != nullptr && force_cpu[0] != '\0' &&
           !(force_cpu[0] == '0' && force_cpu[1] == '\0');
}

} // namespace

namespace detail {

struct CpuTileScratchState {
    // Declared before Mat members so pooled buffers return to pool_allocator
    // before pool_allocator is destroyed.
    ncnn::UnlockedPoolAllocator pool_allocator;
    ncnn::Mat input_scratch;
    ncnn::Mat padded_scratch;
};

void CpuTileScratchStateDeleter::operator()(CpuTileScratchState* ptr) const noexcept { delete ptr; }

int resolve_openmp_blocktime(bool /*is_android*/, int /*default_blocktime*/, const char* env_value_or_null,
                             bool /*is_gpu*/) {
    if (const auto parsed = parse_non_negative_int(env_value_or_null)) {
        return *parsed;
    }
    return 0;
}

void pack_hwc_to_planar(const float* input, ncnn::Mat& dst, int width, int height, int channels) {
    const auto width_u = static_cast<size_t>(width);
    const auto channels_u = static_cast<size_t>(channels);
    if (channels == 3) {
        float* r_plane = dst.channel(0);
        float* g_plane = dst.channel(1);
        float* b_plane = dst.channel(2);
        for (int h = 0; h < height; ++h) {
            const size_t row_off = static_cast<size_t>(h) * width_u;
            const float* src_row = input + row_off * 3;
            float* r_row = r_plane + row_off;
            float* g_row = g_plane + row_off;
            float* b_row = b_plane + row_off;
            for (int w = 0; w < width; ++w) {
                const size_t src_px = static_cast<size_t>(w) * 3;
                r_row[w] = src_row[src_px];
                g_row[w] = src_row[src_px + 1];
                b_row[w] = src_row[src_px + 2];
            }
        }
        return;
    }

    std::array<float*, 8> stack_planes{};
    std::vector<float*> heap_planes;
    float** planes = stack_planes.data();
    if (channels > static_cast<int>(stack_planes.size())) {
        heap_planes.resize(channels_u);
        planes = heap_planes.data();
    }
    for (int c = 0; c < channels; ++c) {
        planes[c] = dst.channel(c);
    }
    for (int h = 0; h < height; ++h) {
        const size_t row_off = static_cast<size_t>(h) * width_u;
        const float* src_row = input + row_off * channels_u;
        for (int w = 0; w < width; ++w) {
            const size_t dst_idx = row_off + static_cast<size_t>(w);
            const float* src_px = src_row + static_cast<size_t>(w) * channels_u;
            for (int c = 0; c < channels; ++c) {
                planes[c][dst_idx] = src_px[c];
            }
        }
    }
}

void unpack_planar_to_hwc(const ncnn::Mat& src, float* output, int out_width, int out_height, int channels) {
    const auto out_w_u = static_cast<size_t>(out_width);
    const auto src_w_u = static_cast<size_t>(src.w);
    const auto channels_u = static_cast<size_t>(channels);
    if (channels == 3) {
        const float* r_plane = src.channel(0);
        const float* g_plane = src.channel(1);
        const float* b_plane = src.channel(2);
        for (int h = 0; h < out_height; ++h) {
            const size_t src_row_off = static_cast<size_t>(h) * src_w_u;
            const float* r_row = r_plane + src_row_off;
            const float* g_row = g_plane + src_row_off;
            const float* b_row = b_plane + src_row_off;
            float* dst_row = output + static_cast<size_t>(h) * out_w_u * 3;
            for (int w = 0; w < out_width; ++w) {
                const size_t dst_px = static_cast<size_t>(w) * 3;
                dst_row[dst_px] = r_row[w];
                dst_row[dst_px + 1] = g_row[w];
                dst_row[dst_px + 2] = b_row[w];
            }
        }
        return;
    }

    std::array<const float*, 8> stack_planes{};
    std::vector<const float*> heap_planes;
    const float** planes = stack_planes.data();
    if (channels > static_cast<int>(stack_planes.size())) {
        heap_planes.resize(channels_u);
        planes = heap_planes.data();
    }
    for (int c = 0; c < channels; ++c) {
        planes[c] = src.channel(c);
    }
    for (int h = 0; h < out_height; ++h) {
        const size_t src_row_off = static_cast<size_t>(h) * src_w_u;
        float* dst_row = output + static_cast<size_t>(h) * out_w_u * channels_u;
        for (int w = 0; w < out_width; ++w) {
            const size_t src_idx = src_row_off + static_cast<size_t>(w);
            float* dst_px = dst_row + static_cast<size_t>(w) * channels_u;
            for (int c = 0; c < channels; ++c) {
                dst_px[c] = planes[c][src_idx];
            }
        }
    }
}

bool acquire_reusable_cpu_mat(ncnn::Mat& scratch, int width, int height, int channels, ncnn::Allocator* allocator) {
    const bool can_reuse = !scratch.empty() && scratch.dims == 3 && scratch.w == width && scratch.h == height &&
                           scratch.c == channels && scratch.elemsize == sizeof(float) && scratch.elempack == 1 &&
                           scratch.allocator == allocator && scratch.refcount != nullptr && *scratch.refcount == 1;
    if (!can_reuse) {
        scratch = ncnn::Mat(width, height, channels, sizeof(float), allocator);
    }
    return !scratch.empty();
}

std::optional<int> resolve_cpu_powersave(bool is_android,
                                         const char* env_value_or_null) {
    const std::optional<int> fallback = is_android ? std::optional<int>{2} : std::nullopt;
    if (const auto parsed = parse_non_negative_int(env_value_or_null)) {
        if (*parsed >= 0 && *parsed <= 2) {
            return *parsed;
        }
    }
    return fallback;
}

int resolve_cpu_num_threads(bool is_android, int inference_threads,
                            std::optional<int> powersave, int big_cpu_count,
                            int little_cpu_count, int default_threads) {
    if (inference_threads > 0) {
        return inference_threads;
    }
    if (is_android && powersave.has_value()) {
        if (*powersave == 2 && big_cpu_count > 0) {
            return big_cpu_count;
        }
        if (*powersave == 1 && little_cpu_count > 0) {
            return little_cpu_count;
        }
    }
    return default_threads;
}

} // namespace detail

auto NCNNEngineImpl::initialize(DeviceType preferred, int gpu_id) -> std::expected<void, EngineError> {

    if (gpu_id < -1) {
        return std::unexpected(
            EngineError{10, std::format("Invalid Vulkan GPU index {} (expected -1 for auto or >= 0)", gpu_id)});
    }

    // CI/headless escape hatch: UPIX_FORCE_CPU=1 skips Vulkan probing
    // entirely (macOS hosted runners segfault inside MoltenVK's
    // create_gpu_instance during host tests). Report CPU so GPU-only
    // test sections skip themselves; explicit gpu_id >= 0 still fails
    // rather than silently ignoring the user's device request.
    if (is_force_cpu_env()) {
        if (preferred == DeviceType::GPU_VULKAN && gpu_id >= 0) {
            return std::unexpected(
                EngineError{10, std::format("Vulkan GPU index {} requested, but UPIX_FORCE_CPU is enabled", gpu_id)});
        }
        preferred = DeviceType::CPU;
    }

    if (preferred == DeviceType::GPU_VULKAN) {
        auto vk = try_init_vulkan(gpu_id);
        if (vk.has_value()) {
            current_device_ = DeviceType::GPU_VULKAN;
            initialized_ = true;
            LOG_INFO("Engine", "Initialized with Vulkan GPU support");
            return {};
        }
        if (gpu_id >= 0) {
            return std::unexpected(std::move(vk.error()));
        }
        LOG_WARNING("Engine", "Vulkan not available, falling back to CPU");
    }

    current_device_ = DeviceType::CPU;
    initialized_ = true;
    LOG_INFO("Engine", "Initialized with CPU");
    return {};
}

    auto NCNNEngineImpl::list_devices() -> std::vector<DeviceCapability> {
        std::vector<DeviceCapability> devices;

        DeviceCapability cpu;
        cpu.type = DeviceType::CPU;
        cpu.name = "CPU";
        cpu.compute_units = static_cast<int>(std::thread::hardware_concurrency());
        cpu.memory_mb = 0;
        cpu.benchmark_score = 1.0f;
        cpu.device_index = -1;
        devices.push_back(cpu);

#if NCNN_VULKAN
        if (!is_force_cpu_env()) {
            std::lock_guard<std::mutex> lock(detail::g_vulkan_init_mutex);
            ncnn::create_gpu_instance();
            int gpu_count = ncnn::get_gpu_count();
            if (gpu_count > 0) {
                note_gpu_stack_present();
            }
            for (int i = 0; i < gpu_count; ++i) {
                const auto& info = ncnn::get_gpu_info(i);
                DeviceCapability gpu;
                gpu.type = DeviceType::GPU_VULKAN;
                gpu.device_index = i;
                gpu.vulkan_device_type = static_cast<int>(info.type());
                gpu.name = (info.device_name() != nullptr && info.device_name()[0] != '\0')
                    ? std::string(info.device_name())
                    : std::format("Vulkan GPU-{}", i);
                gpu.compute_units = static_cast<int>(info.compute_queue_count());
                gpu.memory_mb = 0;
                gpu.benchmark_score = 10.0f;
                devices.push_back(std::move(gpu));
            }
        }
#endif

        return devices;
    }

    auto NCNNEngineImpl::load_model(const std::string& param_path,
                                    const std::string& bin_path) -> std::expected<void, EngineError> {

        if (!initialized_) {
            return std::unexpected(EngineError{1, "Engine not initialized"});
        }

        // A reload into the same engine (daemon warm-swap, Android model
        // switch) must drop the previous net first: ncnn's Net::load_param
        // never clears, and it re-resolves bottom-blob indices BY NAME, so
        // overlapping blob names between the old and new net (pnnx params are
        // full of in0/out0/numeric names) entangle the two nets' blob tables
        // and inference walks a corrupt graph — silent wrong output or
        // "Failed to extract Vulkan output (error -1)", depending on the pair.
        unload_model();
#if NCNN_VULKAN
        invalidate_heap_budget_cache();
#endif

        LOG_INFO("Engine", "Loading model: {}", param_path);

        model_loaded_ = false;

#if defined(__ANDROID__)
        constexpr bool kIsAndroid = true;
#else
        constexpr bool kIsAndroid = false;
#endif
        const ncnn::Option default_opt;
        const char* openmp_blocktime_env = std::getenv("UPIX_OPENMP_BLOCKTIME");
        net_->opt.openmp_blocktime = detail::resolve_openmp_blocktime(
            kIsAndroid, default_opt.openmp_blocktime, openmp_blocktime_env,
            /*is_gpu=*/false);

        auto configure_cpu_options = [&]() {
            net_->opt.openmp_blocktime = detail::resolve_openmp_blocktime(
                kIsAndroid, default_opt.openmp_blocktime, openmp_blocktime_env,
                /*is_gpu=*/false);
            if (!cpu_tile_scratch_) {
                cpu_tile_scratch_.reset(new detail::CpuTileScratchState());
            }
            net_->opt.blob_allocator = &cpu_tile_scratch_->pool_allocator;
            net_->opt.workspace_allocator = &cpu_tile_scratch_->pool_allocator;
            const auto powersave = detail::resolve_cpu_powersave(
                kIsAndroid, std::getenv("UPIX_CPU_POWERSAVE"));
            if (powersave.has_value()) {
                const int ps_ret = ncnn::set_cpu_powersave(*powersave);
                if (ps_ret != 0) {
                    LOG_WARNING("Engine", "ncnn::set_cpu_powersave({}) returned {}", *powersave, ps_ret);
                }
            }
            const int default_threads =
                (kIsAndroid && powersave.has_value() && *powersave == 0)
                    ? ncnn::get_cpu_count()
                    : default_opt.num_threads;
            net_->opt.num_threads = detail::resolve_cpu_num_threads(
                kIsAndroid, inference_threads_, powersave,
                ncnn::get_big_cpu_count(), ncnn::get_little_cpu_count(),
                default_threads);
        };

        // Set Vulkan device if using GPU
#if NCNN_VULKAN
        // fp16 is a ~2x throughput win on most mobile/integrated GPUs and the
        // quality impact is negligible for SR. Opt-out via UPIX_GPU_DISABLE_FP16=1.
        static const bool disable_gpu_fp16 = []() {
            const char* env_value = std::getenv("UPIX_GPU_DISABLE_FP16");
            return env_value != nullptr && std::string(env_value) == "1";
        }();
        // int8 storage enables the zero-copy u8 tile queue pipeline (no CPU float
        // conversion, deeper Vulkan submit batching). Disabled previously for some
        // mobile drivers; keep an escape hatch so a misbehaving device can opt out.
        // The neural network still runs in fp32; int8 only affects the image
        // storage/transfer layer. Output differs from the fp32 path only by u8
        // quantization rounding (measured PSNR ~49 dB, mean abs diff 0.55/255 —
        // visually lossless, but not bit-identical).
        static const bool disable_gpu_int8 = []() {
            const char* env_value = std::getenv("UPIX_GPU_DISABLE_INT8");
            return env_value != nullptr && std::string(env_value) == "1";
        }();
        std::shared_ptr<std::mutex> gpu_model_load_mutex;
        std::unique_lock<std::mutex> gpu_model_load_lock;
        if (current_device_ == DeviceType::GPU_VULKAN && vkdev_ != nullptr) {
            gpu_model_load_mutex = detail::acquire_vulkan_device_model_load_mutex(vkdev_);
            gpu_model_load_lock = std::unique_lock<std::mutex>(*gpu_model_load_mutex);
            LOG_INFO("Engine", "Serializing Vulkan model load per device to avoid concurrent queue submits");
            // Cap the blob-allocator VRAM cache (UPIX_GPU_BLOB_BUDGET_MB, 0 =
            // stock ncnn behavior). One-shot per process; must run before any
            // pipeline acquires a blob allocator, so every acquire from every
            // path hands out the capped allocator.
            detail::seed_budgeted_blob_allocator(vkdev_);
            spirv_pack::register_ncnn_lookup();
            net_->set_vulkan_device(vkdev_);
            net_->opt.use_vulkan_compute = true;
            const auto& gpu_info = vkdev_->info;

            static const bool force_fp16_arithmetic = []() {
                const char* v = std::getenv("UPIX_GPU_ENABLE_FP16_ARITH");
                return v != nullptr && std::string(v) == "1";
            }();
            static const bool disable_gpu_coopmat = []() {
                const char* v = std::getenv("UPIX_GPU_DISABLE_COOPMAT");
                return v != nullptr && std::string(v) == "1";
            }();

            auto fallback_cpu = [&](const char* why) {
                LOG_WARNING("Engine", "{}, falling back to CPU", why);
                net_->opt.use_vulkan_compute = false;
                net_->opt.use_fp16_packed = false;
                net_->opt.use_fp16_storage = false;
                net_->opt.use_fp16_arithmetic = false;
                net_->opt.use_fp16_uniform = false;
                net_->opt.use_int8_storage = false;
                net_->opt.use_cooperative_matrix = false;
                net_->opt.use_subgroup_ops = false;
                current_device_ = DeviceType::CPU;
                configure_cpu_options();
            };

            if (disable_gpu_fp16) {
                fallback_cpu("UPIX_GPU_DISABLE_FP16=1: frozen SPIR-V pack requires fp16 storage");
            } else {
                if (disable_gpu_int8) {
                    LOG_WARNING("Engine",
                                "UPIX_GPU_DISABLE_INT8=1 ignored: frozen SPIR-V pack includes int8 storage");
                }
                const auto caps = gpu_feature_caps(gpu_info);
                const auto profile = select_profile(caps, force_fp16_arithmetic, disable_gpu_coopmat);
                if (!profile) {
                    fallback_cpu("GPU lacks frozen SPIR-V pack features");
                } else {
                    apply_profile(net_->opt, *profile, caps.subgroup_ops, caps.discrete, caps.fp16_uniform);
                    net_->opt.openmp_blocktime = detail::resolve_openmp_blocktime(
                        kIsAndroid, default_opt.openmp_blocktime, openmp_blocktime_env,
                        /*is_gpu=*/true);
                    net_->opt.num_threads = 1;
                    LOG_INFO("Engine",
                             "Vulkan precision profile={} key=0x{:x} fp16_packed={:d} "
                             "fp16_storage={:d} fp16_arithmetic={:d} fp16_uniform={:d} int8_storage={:d} "
                             "local_memory={:d} cooperative_matrix={:d} subgroup_ops={:d}",
                             profile_name(*profile), option_key(net_->opt), net_->opt.use_fp16_packed,
                             net_->opt.use_fp16_storage, net_->opt.use_fp16_arithmetic, net_->opt.use_fp16_uniform,
                             net_->opt.use_int8_storage, net_->opt.use_shader_local_memory,
                             net_->opt.use_cooperative_matrix, net_->opt.use_subgroup_ops);
                }
            }
        } else {
            net_->opt.use_vulkan_compute = false;
            net_->opt.use_fp16_packed = false;
            net_->opt.use_fp16_storage = false;
            net_->opt.use_fp16_arithmetic = false;
            net_->opt.use_int8_storage = false;
            // CPU engines created by EnginePool divide the machine's physical
            // cores across sibling engines; standalone engines keep ncnn's
            // default on desktop and target big cores on Android.
            configure_cpu_options();
        }
#else
        net_->opt.use_vulkan_compute = false;
        net_->opt.use_fp16_packed = false;
        net_->opt.use_fp16_storage = false;
        net_->opt.use_fp16_arithmetic = false;
        net_->opt.use_int8_storage = false;
        configure_cpu_options();
#endif

        LOG_INFO("Engine",
                 "Runtime threading: device={} num_threads={} openmp_blocktime={}ms cpu_powersave={}",
                 current_device_ == DeviceType::GPU_VULKAN ? "gpu" : "cpu",
                 net_->opt.num_threads,
                 net_->opt.openmp_blocktime,
                 ncnn::get_cpu_powersave());

#if NCNN_VULKAN
        const uint32_t frozen_key = option_key(net_->opt);
        const bool expect_frozen_key = current_device_ == DeviceType::GPU_VULKAN &&
                                       net_->opt.use_vulkan_compute;
#endif
        // Load param file
        int ret = net_->load_param(param_path.c_str());
        if (ret != 0) {
            return std::unexpected(EngineError{3, std::format("Failed to load param file: {} (error {})", param_path, ret)});
        }
#if NCNN_VULKAN
        if (expect_frozen_key && option_key(net_->opt) != frozen_key) {
            return std::unexpected(EngineError{
                3,
                std::format("GPU Option sanitized away from frozen SPIR-V pack (0x{:x} -> 0x{:x})",
                            frozen_key, option_key(net_->opt))
            });
        }
        if (expect_frozen_key) {
            // Tripwire for silent CPU fallback: a layer without a Vulkan
            // implementation forces a device round-trip plus a full queue
            // drain on every call — 28 GroupNorms once cost RealPLKSR half
            // its GPU utilization before the custom layer landed. The
            // realistic way this reappears is a future model import of a new
            // architecture, so surface the breakdown instead of degrading
            // quietly (running degraded on GPU still beats the CPU engine).
            std::unordered_map<std::string, int> cpu_layers;
            for (const auto& layer : net_->layers()) {
                if (!layer->support_vulkan) ++cpu_layers[layer->type];
            }
            if (!cpu_layers.empty()) {
                std::string breakdown;
                for (const auto& [type, count] : cpu_layers) {
                    breakdown += std::format(" {}x{}", type, count);
                }
                LOG_WARNING("Engine",
                    "Model has layers without Vulkan support — per-call GPU/CPU "
                    "round-trips will degrade GPU utilization (consider a custom "
                    "layer):{}", breakdown);
            }
        }
#endif

        // Load model weights
        ret = net_->load_model(bin_path.c_str());
        if (ret != 0) {
            if (current_device_ == DeviceType::GPU_VULKAN && ret == -4) {
                const std::string detail = format_vulkan_runtime_snapshot("load_model_device_lost");
                LOG_ERROR("Engine", "Vulkan device lost during net_->load_model: {}", detail);
                return std::unexpected(EngineError{
                    4,
                    std::format("Failed to load model weights (VK_ERROR_DEVICE_LOST): {} (error {}); {}",
                                bin_path, ret, detail)
                });
            }
            return std::unexpected(EngineError{4, std::format("Failed to load model weights: {} (error {})", bin_path, ret)});
        }

#if NCNN_VULKAN
        cached_net_io_ = detail::resolve_net_io_indexes(*net_);
        if (current_device_ == DeviceType::GPU_VULKAN && vkdev_ != nullptr) {
            gpu_layout_pipeline_ready_ = init_gpu_layout_pipelines();
            if (!gpu_layout_pipeline_ready_) {
                LOG_WARNING("Engine", "GPU pre/post layout pipeline disabled, fallback to CPU layout conversion");
            }
            gpu_layout_u8_pipeline_ready_ = net_->opt.use_int8_storage &&
                                            preproc_hwc_u8_to_chw_ != nullptr &&
                                            postproc_chw_to_hwc_u8_ != nullptr &&
                                            quantize_hwc_to_u8_ != nullptr;
            if (!gpu_layout_u8_pipeline_ready_) {
                if (net_->opt.use_int8_storage) {
                    LOG_WARNING("Engine", "GPU u8 pre/post layout pipeline disabled, fallback to CPU u8 conversion");
                } else {
                    LOG_INFO("Engine", "GPU u8 pre/post layout pipeline disabled (int8_storage off; unset UPIX_GPU_DISABLE_INT8 to enable the zero-copy u8 queue)");
                }
                LOG_WARNING("Engine", "GPU u8 pipeline readiness details: {}",
                            format_vulkan_runtime_snapshot("load_model_gpu_u8_not_ready"));
            }
            gpu_crop_pipeline_ready_ = init_gpu_crop_pipeline();
            if (!gpu_crop_pipeline_ready_) {
                LOG_WARNING("Engine", "GPU crop pipeline disabled, fallback to CPU tile extraction");
            }
            gpu_crop_u8_pipeline_ready_ = net_->opt.use_int8_storage &&
                                          preproc_hwc_crop_u8_to_chw_ != nullptr;
            if (!gpu_crop_u8_pipeline_ready_) {
                if (net_->opt.use_int8_storage) {
                    LOG_WARNING("Engine", "GPU u8 crop pipeline disabled, fallback to CPU tile extraction");
                } else {
                    LOG_INFO("Engine", "GPU u8 crop pipeline disabled (int8_storage off)");
                }
            }
            gpu_tile_pipeline_ready_ = init_gpu_tile_pipelines();
            if (!gpu_tile_pipeline_ready_) {
                LOG_WARNING("Engine", "GPU tile blend pipeline disabled, fallback to CPU tile blending");
            }
            LOG_INFO("Engine", "GPU pipeline readiness snapshot: {}",
                     format_vulkan_runtime_snapshot("load_model_after_pipeline_init"));
            if (std::getenv("UPIX_KERNEL_SELFTEST") != nullptr) {
                kernel_selftest();
            }
        } else {
            gpu_layout_pipeline_ready_ = false;
            gpu_layout_u8_pipeline_ready_ = false;
            gpu_crop_pipeline_ready_ = false;
            gpu_crop_u8_pipeline_ready_ = false;
            gpu_tile_pipeline_ready_ = false;
        }
#endif

        // Detect model info from param file
        detect_model_info(param_path);

        model_name_ = std::filesystem::path(param_path).stem().string();
        model_loaded_ = true;

        LOG_INFO("Engine", "Model loaded successfully (scale: {})", scale_factor_);
        return {};
    }

    auto NCNNEngineImpl::process(const float* input, float* output, int width, int height, int channels,
                                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {

        if (!initialized_) {
            return std::unexpected(EngineError{1, "Engine not initialized"});
        }
        if (!model_loaded_) {
            return std::unexpected(EngineError{2, "No model loaded"});
        }

        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }

        // Validated before the GPU section: it derives buffer sizes from
        // width*height*channels, so a null buffer or a non-positive dimension
        // must not reach it.
        if (input == nullptr || output == nullptr) {
            return std::unexpected(EngineError{18, "Null input/output buffer"});
        }
        if (width <= 0 || height <= 0 || channels <= 0) {
            return std::unexpected(EngineError{11, "Invalid input dimensions"});
        }

#if NCNN_VULKAN
        if (current_device_ == DeviceType::GPU_VULKAN) {
            if (vkdev_ == nullptr || !gpu_layout_pipeline_ready_) {
                return std::unexpected(EngineError{21, "GPU layout pipeline is not ready"});
            }

            auto vk_result = process_vulkan_with_gpu_layout(input, output, width, height, channels, cancel_flag);
            if (vk_result.has_value()) {
                return {};
            }
            if (!is_oom_error(vk_result.error())) {
                if (vk_result.error().submit_stalled) {
                    return vk_result;
                }
                return std::unexpected(EngineError{
                    22,
                    "Vulkan layout pipeline failed: " + vk_result.error().message,
                    vk_result.error().transient_gpu,
                    vk_result.error().submit_stalled,
                });
            }
            // Device memory refused (preflight or mid-run): fall through to the
            // generic extractor below, which uses ncnn's own staging instead of
            // the custom layout pipelines. This is NOT a CPU fallback — the net
            // keeps use_vulkan_compute, so its layers still execute on the same
            // device (and a device-wide shortfall fails there too). Pre-padding
            // semantics are identical (replicate border), so tile callers keep
            // working.
            LOG_WARNING("Engine", vk_result.error().message +
                ", falling back to the generic extractor path (device unchanged)");
        }
#endif

        const int expected_out_width = width * scale_factor_;
        const int expected_out_height = height * scale_factor_;

        // Create or reuse per-engine input Mat (interleaved RGB -> planar).
        // ncnn expects planar format: RRR...GGG...BBB...
        if (!cpu_tile_scratch_) {
            cpu_tile_scratch_.reset(new detail::CpuTileScratchState());
        }
        ncnn::Allocator* scratch_allocator =
            (current_device_ == DeviceType::CPU) ? &cpu_tile_scratch_->pool_allocator : nullptr;
        ncnn::Mat& in = cpu_tile_scratch_->input_scratch;
        if (!detail::acquire_reusable_cpu_mat(in, width, height, channels, scratch_allocator)) {
            return std::unexpected(EngineError{5, "Failed to create input Mat"});
        }

        // Convert interleaved float RGB to planar format using pixel-outer loops.
        detail::pack_hwc_to_planar(input, in, width, height, channels);

        // Pre-padding models (Real-CUGAN "se"): feed a replicate-border padded
        // frame so the model's internal crops cancel out and output stays
        // exactly width*scale x height*scale. ncnn's CPU layers silently emit
        // garbage (or corrupt the heap) for this family at certain net input
        // WIDTH classes while the GPU path is unaffected everywhere — verified
        // by tile-probe sweeps: x2 needs an even net width, x3 needs
        // net % 4 == 0. Extend the replicate pad on the right into the
        // verified-safe class and crop the extra columns off below.
        ncnn::Mat& in_feed = cpu_tile_scratch_->padded_scratch;
        int pad_right = model_prepadding_;
        if (model_prepadding_ > 0) {
            if (!in_feed.empty() && (in_feed.refcount == nullptr || *in_feed.refcount != 1)) {
                in_feed.release();
            }
            const int net_w = width + 2 * model_prepadding_;
            int extra = 0;
            if (scale_factor_ == 3) {
                extra = (4 - net_w % 4) % 4;
            } else {
                extra = net_w % 2;
            }
            pad_right += extra;
            ncnn::copy_make_border(in, in_feed, model_prepadding_, model_prepadding_, model_prepadding_, pad_right,
                                   ncnn::BORDER_REPLICATE, 0.f, net_->opt);
        }

        // Create extractor
        ncnn::Extractor ex = net_->create_extractor();
        ex.set_light_mode(true);

        // Determine input and output using indices when available (more robust)
        int input_idx = -1;
        int output_idx = -1;
        if (!net_->input_indexes().empty()) {
            input_idx = net_->input_indexes()[0];
        }
        if (!net_->output_indexes().empty()) {
            output_idx = net_->output_indexes()[0];
        }

        // Set input
        int ret;
        const ncnn::Mat& feed = (model_prepadding_ > 0 && !in_feed.empty()) ? in_feed : in;
        if (input_idx >= 0) {
            ret = ex.input(input_idx, feed);
        } else {
            // Fallback to common name
            ret = ex.input("data", feed);
        }
        if (ret != 0) {
            return std::unexpected(EngineError{6, std::format("Failed to set input (error {})", ret)});
        }

        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }

        // Extract output
        ncnn::Mat out;
        if (output_idx >= 0) {
            ret = ex.extract(output_idx, out);
        } else {
            // Fallback to common names
            ret = ex.extract("output", out);
            if (ret != 0) {
                ret = ex.extract("out", out);
                if (ret != 0) {
                    return std::unexpected(EngineError{7, std::format("Failed to extract output (error {})", ret)});
                }
            }
        }

        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }

        // Pre-padding runs may emit up to (align-1)*scale extra columns/rows
        // from the alignment extension; the valid frame is the top-left one.
        if (out.c != channels || out.w < expected_out_width || out.h < expected_out_height) {
            return std::unexpected(EngineError{
                16,
                std::format("Output shape mismatch: expected={}x{}x{}, actual={}x{}x{}",
                            expected_out_width, expected_out_height, channels,
                            out.w, out.h, out.c)
            });
        }

        const int out_width = expected_out_width;
        const int out_height = expected_out_height;

        detail::unpack_planar_to_hwc(out, output, out_width, out_height, channels);

        return {};
    }

namespace {

// TileConfig defaults + UPIX_*_TILE_* env overrides, shared by the u8
// GPU queue pipeline, the float Vulkan fallback, and the CPU path. The three
// call sites differ in defaults, clamp bounds, and which env vars they honor
// (the CPU path reads only the tile size), so those are passed in. A null
// overlap/batch env name means that variable is not honored.
TileConfig tile_config_from_env(
    int default_tile_size,
    int default_overlap,
    int default_batch_size,
    const char* tile_size_env,
    const char* tile_overlap_env,
    const char* tile_batch_env,
    int tile_size_lo,
    int tile_size_hi,
    int batch_size_hi) {
    TileConfig tile_config;
    tile_config.tile_size = default_tile_size;
    tile_config.overlap = default_overlap;
    tile_config.batch_size = default_batch_size;
    if (const char* tile_size_env_value = std::getenv(tile_size_env)) {
        try { tile_config.tile_size = std::clamp(std::stoi(tile_size_env_value), tile_size_lo, tile_size_hi); } catch (...) {}
    }
    if (tile_overlap_env != nullptr) {
        if (const char* tile_overlap_env_value = std::getenv(tile_overlap_env)) {
            try { tile_config.overlap = std::clamp(std::stoi(tile_overlap_env_value), 0, std::max(1, tile_config.tile_size / 2)); } catch (...) {}
        }
    }
    if (tile_batch_env != nullptr) {
        if (const char* tile_batch_env_value = std::getenv(tile_batch_env)) {
            try { tile_config.batch_size = std::clamp(std::stoi(tile_batch_env_value), 1, batch_size_hi); } catch (...) {}
        }
    }
    return tile_config;
}

// Whole-buffer u8 → float ([0,1]) conversion.
std::vector<float> u8_to_float_buffer(const uint8_t* input, size_t count) {
    std::vector<float> output_float(count);
    constexpr float kInv255 = 1.0f / 255.0f;
    for (size_t i = 0; i < count; ++i) {
        output_float[i] = static_cast<float>(input[i]) * kInv255;
    }
    return output_float;
}

// Whole-buffer float ([0,1]) → u8 conversion with non-finite rejection.
auto float_to_u8_checked(const float* input, uint8_t* output, size_t count) -> std::expected<void, EngineError> {
    for (size_t i = 0; i < count; ++i) {
        const float value = input[i];
        if (!std::isfinite(value)) {
            return std::unexpected(EngineError{20, "Non-finite output value detected"});
        }
        const float v = std::clamp(value * 255.0f, 0.0f, 255.0f);
        output[i] = static_cast<uint8_t>(std::lround(v));
    }
    return {};
}

// Host RAM preflight for full-image float buffers; refuses with a clean OOM
// error instead of throwing std::bad_alloc mid-run.
auto check_host_memory(size_t need_bytes, const std::pair<size_t, size_t>& mem_info)
    -> std::optional<EngineError> {
    if (mem_info.second == 0) return std::nullopt;  // unknown → let it throw/succeed
    if (need_bytes <= mem_info.second * 1024 * 1024) return std::nullopt;
    return EngineError{kErrOutOfMemory,
        std::format("out of host memory: need ~{}MB, available {}MB",
                    need_bytes / (1024 * 1024), mem_info.second)};
}

} // namespace

auto NCNNEngineImpl::process_u8(
    const uint8_t* input, uint8_t* output, int width, int height, int channels, const std::atomic<bool>& cancel_flag,
    std::function<void(const ProcessingProgress&)> progress_callback) -> std::expected<void, EngineError> {
    if (!initialized_) {
        return std::unexpected(EngineError{1, "Engine not initialized"});
    }
    if (!model_loaded_) {
        return std::unexpected(EngineError{2, "No model loaded"});
    }
    if (input == nullptr || output == nullptr) {
        return std::unexpected(EngineError{18, "Null input/output buffer"});
    }
    if (width <= 0 || height <= 0 || channels <= 0) {
        return std::unexpected(EngineError{11, "Invalid input dimensions"});
    }
    if (cancel_flag) {
        return std::unexpected(EngineError{3, "Processing cancelled"});
    }

#if NCNN_VULKAN
    if (current_device_ == DeviceType::GPU_VULKAN) {
        if (vkdev_ == nullptr) {
            const std::string detail =
                format_vulkan_runtime_snapshot("process_u8_device_not_ready", width, height, channels);
            return std::unexpected(EngineError{23, "GPU device not ready; " + detail});
        }

        const bool alpha_bypass = (channels == 4 && input_channels_ == 3);

        // Use the most efficient U8 queue pipeline if available
        if (supports_gpu_tile_pipeline_u8_queue() && (!alpha_bypass || scale_factor_ > 0)) {
            LOG_INFO("Engine", "Processing u8 input through optimized Vulkan U8 queue pipeline");

            TileConfig tile_config = tile_config_from_env(get_recommended_tile_size(), 16, 4, "UPIX_GPU_TILE_SIZE",
                                                          "UPIX_GPU_TILE_OVERLAP", "UPIX_GPU_TILE_BATCH", 64, 2048, 32);

            std::vector<TileRegion> regions;
            const int step = std::max(1, tile_config.tile_size - tile_config.overlap);
            for (int y = 0; y < height; y += step) {
                int tile_h = std::min(tile_config.tile_size, height - y);
                for (int x = 0; x < width; x += step) {
                    int tile_w = std::min(tile_config.tile_size, width - x);
                    TileRegion region;
                    region.x = static_cast<uint32_t>(x);
                    region.y = static_cast<uint32_t>(y);
                    region.width = static_cast<uint32_t>(tile_w);
                    region.height = static_cast<uint32_t>(tile_h);
                    region.overlap = static_cast<uint32_t>(tile_config.overlap);
                    regions.push_back(region);
                }
            }

            const int out_width = width * scale_factor_;
            const int out_height = height * scale_factor_;
            std::optional<detail::BicubicRows<uint8_t>> alpha_scaler;
            if (alpha_bypass) {
                alpha_scaler.emplace(input, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                                     static_cast<uint32_t>(out_width), static_cast<uint32_t>(out_height),
                                     /*src_stride=*/4u,
                                     /*src_offset=*/3u);
            }

            GPUTileTaskU8 task;
            task.input_data = input;
            task.output_data = alpha_bypass ? nullptr : output;
            task.input_width = width;
            task.input_height = height;
            task.channels = alpha_bypass ? 3 : channels;
            task.input_channels = channels;
            task.output_channels = channels;
            task.regions = &regions;
            task.config = tile_config;
            task.progress_callback = progress_callback;
            if (alpha_bypass) {
                task.row_band_sink = [&](int row0, int rows, const uint8_t* rgba_band) {
                    if (rows <= 0 || rgba_band == nullptr || row0 < 0 || row0 >= out_height) {
                        return;
                    }
                    const int clamped_rows = std::min(rows, out_height - row0);
                    const size_t band_width = static_cast<size_t>(out_width);
                    const size_t band_bytes = static_cast<size_t>(clamped_rows) * band_width * 4u;
                    uint8_t* dst = output + static_cast<size_t>(row0) * band_width * 4u;
                    std::memcpy(dst, rgba_band, band_bytes);
                    alpha_scaler->scale_rows(dst + 3u, band_width * 4u, 4u, static_cast<uint32_t>(row0),
                                             static_cast<uint32_t>(clamped_rows));
                };
            }

            auto u8_result = process_tiles_gpu_u8_queue({task}, cancel_flag);
            if (!u8_result.has_value()) {
                if (!is_oom_error(u8_result.error())) {
                    return u8_result;
                }
                // OOM in the queue pipeline (full-output buffers): the
                // float pipeline needs slightly less device memory, and
                // the CPU tile path after it needs none at all.
                LOG_WARNING("Engine", u8_result.error().message + ", falling back to float tile pipeline");
            } else {

                // Adreno/Mali drivers with int8_storage + fp16_arithmetic have been
                // observed to submit successfully but produce all-zero output on some
                // shapes. Detect that and fall through to the float tile pipeline
                // rather than handing back a black image.
                const size_t out_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) *
                                         static_cast<size_t>(scale_factor_) * static_cast<size_t>(scale_factor_) *
                                         static_cast<size_t>(channels);
                bool all_zero = true;
                for (size_t i = 0; i < out_bytes; i += 4096) {
                    if (output[i] != 0) {
                        all_zero = false;
                        break;
                    }
                }
                const size_t tail_idx = (alpha_bypass && out_bytes >= 2u) ? (out_bytes - 2u) : (out_bytes - 1u);
                if (all_zero && out_bytes > 0 && output[tail_idx] == 0) {
                    LOG_WARNING(
                        "Engine",
                        "U8 queue pipeline produced all-zero output (bytes={}), falling back to float tile pipeline",
                        out_bytes);
                } else {
                    return u8_result;
                }
            }
        }

        bool fell_back_from_gpu_layout = alpha_bypass;
        // supports_gpu_tile_pipeline() (not just gpu_tile_pipeline_ready_):
        // Crop-layer models without a known prepadding margin must skip
        // both tile pipelines and would fail with error 201 the moment
        // process_tiles_gpu re-checks the same gate.
        if (!alpha_bypass && supports_gpu_tile_pipeline()) {
            LOG_INFO("Engine", "Processing u8 input through Vulkan float tile pipeline (fallback)");

            const size_t in_total =
                static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
            const int out_width = width * scale_factor_;
            const int out_height = height * scale_factor_;
            const size_t out_total =
                static_cast<size_t>(out_width) * static_cast<size_t>(out_height) * static_cast<size_t>(channels);

            if (auto oom = check_host_memory((in_total + out_total) * sizeof(float), get_memory_info())) {
                return std::unexpected(*oom);
            }
            std::vector<float> input_float = u8_to_float_buffer(input, in_total);

            std::vector<float> output_float(out_total, 0.0f);

            TileConfig tile_config = tile_config_from_env(256, 16, 2, "UPIX_GPU_TILE_SIZE", "UPIX_GPU_TILE_OVERLAP",
                                                          "UPIX_GPU_TILE_BATCH", 64, 1024, 8);

            std::vector<TileRegion> regions;
            const int effective_tile_size = std::max(1, tile_config.tile_size);
            const int effective_overlap = std::clamp(tile_config.overlap, 0, effective_tile_size - 1);
            const int step = std::max(1, effective_tile_size - effective_overlap);
            for (int y = 0; y < height; y += step) {
                int tile_y = y;
                if (tile_y + effective_tile_size >= height) {
                    tile_y = std::max(0, height - effective_tile_size);
                }
                bool reached_bottom = false;
                for (int x = 0; x < width; x += step) {
                    int tile_x = x;
                    if (tile_x + effective_tile_size >= width) {
                        tile_x = std::max(0, width - effective_tile_size);
                    }
                    TileRegion region;
                    region.x = static_cast<uint32_t>(tile_x);
                    region.y = static_cast<uint32_t>(tile_y);
                    region.width = static_cast<uint32_t>(std::min(effective_tile_size, width - tile_x));
                    region.height = static_cast<uint32_t>(std::min(effective_tile_size, height - tile_y));
                    region.overlap = static_cast<uint32_t>(effective_overlap);
                    regions.push_back(region);

                    if (tile_x + effective_tile_size >= width) {
                        break;
                    }
                }
                if (tile_y + effective_tile_size >= height) {
                    reached_bottom = true;
                }
                if (reached_bottom) {
                    break;
                }
            }

            auto tile_result = process_tiles_gpu(input_float.data(), output_float.data(), width, height, channels,
                                                 regions, tile_config, progress_callback, cancel_flag);
            if (!tile_result.has_value()) {
                if (!is_oom_error(tile_result.error())) {
                    return std::unexpected(
                        EngineError{24, "Vulkan float tile pipeline failed: " + tile_result.error().message});
                }
                // Device memory still does not fit the full-output buffers
                // — skip the whole-image compatibility path (it needs even
                // more) and continue to the host-side tiled path below. Not
                // a CPU fallback: the engine keeps its device.
                LOG_WARNING("Engine",
                            tile_result.error().message + ", falling back to the tiled path (device unchanged)");
                fell_back_from_gpu_layout = true;
            } else {
                return float_to_u8_checked(output_float.data(), output, out_total);
            }
        }

        const size_t compat_in_total =
            static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
        const int compat_out_width = width * scale_factor_;
        const int compat_out_height = height * scale_factor_;
        const size_t compat_out_total = static_cast<size_t>(compat_out_width) * static_cast<size_t>(compat_out_height) *
                                        static_cast<size_t>(channels);

        if (!fell_back_from_gpu_layout) {
            // Whole-image host staging: the generic path below allocates
            // the same float buffers, so a shortfall here is terminal —
            // refuse cleanly instead of throwing mid-run. Every sibling
            // path preflights this; the compat path never did. The
            // device budget is preflighted at the entry of
            // process_vulkan_with_gpu_layout; the OOM error it returns
            // is handled below.
            if (auto oom = check_host_memory((compat_in_total + compat_out_total) * sizeof(float), get_memory_info())) {
                return std::unexpected(*oom);
            }
        }

        if (!fell_back_from_gpu_layout) {
            LOG_WARNING("Engine",
                        "Vulkan tile pipeline unavailable, switching to non-tile Vulkan float compatibility path");

            std::vector<float> input_float = u8_to_float_buffer(input, compat_in_total);

            std::vector<float> output_float(compat_out_total);
            auto vk_result = process_vulkan_with_gpu_layout(input_float.data(), output_float.data(), width, height,
                                                            channels, cancel_flag);
            if (vk_result.has_value()) {
                return float_to_u8_checked(output_float.data(), output, compat_out_total);
            }
            if (!is_oom_error(vk_result.error())) {
                return std::unexpected(
                    EngineError{24, "Vulkan float compatibility path failed: " + vk_result.error().message});
            }
            // Device memory shortfall in the whole-image Vulkan path: the
            // tiled path below bounds the per-tile working set, and its
            // host staging already passed the preflight above. The device is
            // unchanged — this is not a CPU fallback.
            LOG_WARNING("Engine", vk_result.error().message + ", falling back to the tiled path (device unchanged)");
        }
    }
#endif
        // Host-side tiled path: tile the image to bound the host accumulator and
        // the per-tile working set. The engine keeps its device, so a Vulkan
        // engine still runs these tiles on the GPU.
        const int out_width = width * scale_factor_;
        const int out_height = height * scale_factor_;
        const size_t in_total =
            static_cast<size_t>(width) * static_cast<size_t>(height) *
            static_cast<size_t>(channels);
        const size_t out_total =
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
            static_cast<size_t>(channels);
        if (auto oom = check_host_memory((in_total + out_total) * sizeof(float), get_memory_info())) {
            return std::unexpected(*oom);
        }
        std::vector<float> input_float = u8_to_float_buffer(input, in_total);
        std::vector<float> output_float(out_total);

        TileConfig tile_config = tile_config_from_env(
            get_recommended_tile_size(), 16, 1,
            "UPIX_CPU_TILE_SIZE", nullptr, nullptr,
            32, 1024, 1);

        TileProcessor tp;
        auto tile_result = tp.process_image(
            input_float.data(), output_float.data(),
            width, height, channels,
            *this, tile_config, progress_callback, cancel_flag
        );
        if (!tile_result.has_value()) {
            return std::unexpected(EngineError{25, "CPU tile pipeline failed: " + tile_result.error().message});
        }

        return float_to_u8_checked(output_float.data(), output, out_total);
}

    auto NCNNEngineImpl::debug_blob_scan(const uint8_t* input, int width, int height, int channels)
        -> std::string {
        if (!initialized_ || !model_loaded_) {
            return "blobscan: engine or model not ready";
        }
        if (input == nullptr || width <= 0 || height <= 0 || channels <= 0) {
            return "blobscan: invalid input";
        }

        // Interleaved u8 -> planar float Mat, plus the same replicate-border
        // pre-padding process() applies, so blob shapes match production runs.
        const size_t in_total =
            static_cast<size_t>(width) * static_cast<size_t>(height) *
            static_cast<size_t>(channels);
        const auto input_float = u8_to_float_buffer(input, in_total);
        ncnn::Mat in(width, height, channels);
        const auto width_u = static_cast<size_t>(width);
        const auto channels_u = static_cast<size_t>(channels);
        for (int c = 0; c < channels; ++c) {
            float* in_channel = in.channel(c);
            for (int h = 0; h < height; ++h) {
                for (int w = 0; w < width; ++w) {
                    const size_t src_idx =
                        (static_cast<size_t>(h) * width_u + static_cast<size_t>(w)) * channels_u +
                        static_cast<size_t>(c);
                    in_channel[static_cast<size_t>(h) * width_u + static_cast<size_t>(w)] =
                        input_float[src_idx];
                }
            }
        }
        ncnn::Mat feed = in;
        if (model_prepadding_ > 0) {
            const int net_w = width + 2 * model_prepadding_;
            const int extra = (scale_factor_ == 3) ? (4 - net_w % 4) % 4 : net_w % 2;
            ncnn::Mat bordered;
            ncnn::copy_make_border(in, bordered, model_prepadding_, model_prepadding_,
                                   model_prepadding_, model_prepadding_ + extra,
                                   ncnn::BORDER_REPLICATE, 0.f);
            feed = bordered;
        }

        // One extractor reused across blobs: ncnn caches each blob's result
        // within an extractor, so this is one inference pass, not N.
        ncnn::Extractor ex = net_->create_extractor();
        ex.set_light_mode(true);
        const int input_idx = net_->input_indexes().empty() ? -1 : net_->input_indexes()[0];
        const int set_ret = input_idx >= 0 ? ex.input(input_idx, feed) : ex.input("data", feed);
        if (set_ret != 0) {
            return "blobscan: failed to set input";
        }

        std::string report;
        bool first_bad_logged = false;
        for (const auto& blob : net_->blobs()) {
            ncnn::Mat m;
            const int ret = ex.extract(blob.name.c_str(), m);
            if (ret != 0 || m.empty()) {
                const auto line = std::format("{} extract_failed({})", blob.name, ret);
                LOG_WARNING("Engine", "BLOBSCAN {}", line);
                report += line + "\n";
                continue;
            }
            double mn = std::numeric_limits<double>::infinity();
            double mx = -std::numeric_limits<double>::infinity();
            double sum = 0;
            size_t count = 0;
            size_t nonfinite = 0;
            for (int c = 0; c < m.c; ++c) {
                const float* p = m.channel(c);
                const size_t n = static_cast<size_t>(m.w) * static_cast<size_t>(m.h);
                for (size_t i = 0; i < n; ++i) {
                    const float v = p[i];
                    if (!std::isfinite(v)) {
                        nonfinite++;
                        continue;
                    }
                    mn = std::min<double>(mn, v);
                    mx = std::max<double>(mx, v);
                    sum += v;
                    count++;
                }
            }
            const double mean = count != 0 ? sum / static_cast<double>(count) : 0.0;
            auto line = std::format("{} {}x{}x{} min={:.4f} max={:.4f} mean={:.4f}",
                                    blob.name, m.c, m.w, m.h, mn, mx, mean);
            if (nonfinite != 0) {
                line += std::format(" NONFINITE={}", nonfinite);
                if (!first_bad_logged) {
                    line += " <-- FIRST_BAD";
                    first_bad_logged = true;
                }
            }
            LOG_INFO("Engine", "BLOBSCAN {}", line);
            report += line + "\n";
        }
        report += first_bad_logged ? "RESULT=nonfinite\n" : "RESULT=all_finite\n";

        // Self-test the custom Vulkan stages the production u8/float paths
        // wrap around ncnn: whole-image layout pipeline and the tile pipeline.
        // The blob loop above proves ncnn inference is sane, so any garbage
        // appearing here isolates the bug to these custom stages.
#if NCNN_VULKAN
        const auto stage_stats = [&](const char* stage, const float* data, size_t count) {
            size_t nonfinite = 0;
            double mn = std::numeric_limits<double>::infinity();
            double mx = -std::numeric_limits<double>::infinity();
            double sum = 0;
            for (size_t i = 0; i < count; ++i) {
                const float v = data[i];
                if (!std::isfinite(v)) {
                    nonfinite++;
                    continue;
                }
                mn = std::min<double>(mn, v);
                mx = std::max<double>(mx, v);
                sum += v;
            }
            const auto line = std::format("{} min={:.4f} max={:.4f} mean={:.4f} NONFINITE={}",
                                          stage, mn, mx, sum / static_cast<double>(count), nonfinite);
            LOG_INFO("Engine", "BLOBSCAN {}", line);
            report += line + "\n";
        };

        if (current_device_ == DeviceType::GPU_VULKAN && gpu_layout_pipeline_ready_) {
            const int ow = width * scale_factor_;
            const int oh = height * scale_factor_;
            const size_t out_count =
                static_cast<size_t>(ow) * static_cast<size_t>(oh) * static_cast<size_t>(channels);
            std::vector<float> out(out_count, -777.0f);
            const std::atomic<bool> no_cancel{false};
            auto layout_result = process_vulkan_with_gpu_layout(
                input_float.data(), out.data(), width, height, channels, no_cancel);
            if (!layout_result.has_value()) {
                const auto line = std::format("LAYOUT error: {}", layout_result.error().message);
                LOG_WARNING("Engine", "BLOBSCAN {}", line);
                report += line + "\n";
            } else {
                stage_stats("LAYOUT", out.data(), out_count);
                size_t sentinels = 0;
                for (size_t i = 0; i < out_count; ++i) {
                    if (out[i] == -777.0f) sentinels++;
                }
                const auto line = std::format("LAYOUT sentinels={} / {}", sentinels, out_count);
                LOG_INFO("Engine", "BLOBSCAN {}", line);
                report += line + "\n";
            }
        }
        if (current_device_ == DeviceType::GPU_VULKAN && supports_gpu_tile_pipeline()) {
            const int ow = width * scale_factor_;
            const int oh = height * scale_factor_;
            const size_t out_count =
                static_cast<size_t>(ow) * static_cast<size_t>(oh) * static_cast<size_t>(channels);
            std::vector<float> out(out_count, 0.0f);
            TileRegion region;
            region.x = 0;
            region.y = 0;
            region.width = static_cast<uint32_t>(width);
            region.height = static_cast<uint32_t>(height);
            region.overlap = 0;
            TileConfig config;
            config.tile_size = std::min(width, 1024);
            config.overlap = 0;
            config.batch_size = 1;
            const std::atomic<bool> no_cancel{false};
            auto tile_result = process_tiles_gpu(
                input_float.data(), out.data(), width, height, channels,
                {region}, config, {}, no_cancel);
            if (!tile_result.has_value()) {
                const auto line = std::format("TILE error: {}", tile_result.error().message);
                LOG_WARNING("Engine", "BLOBSCAN {}", line);
                report += line + "\n";
            } else {
                stage_stats("TILE", out.data(), out_count);
            }
        }
#endif
        return report;
    }

    auto NCNNEngineImpl::process_batch(const std::vector<const float*>& inputs, const std::vector<float*>& outputs,
                                       int width, int height, int channels,
                                       const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
#if NCNN_VULKAN
        if (current_device_ == DeviceType::GPU_VULKAN && vkdev_ != nullptr && gpu_layout_pipeline_ready_) {
            if (inputs.size() != outputs.size()) {
                return std::unexpected(EngineError{100, "Batch input/output size mismatch"});
            }
            if (inputs.empty()) {
                return {};
            }
            if (cancel_flag) {
                return std::unexpected(EngineError{3, "Processing cancelled"});
            }

            const size_t depth = float_stream_depth();
            size_t in_flight = 0;
            bool oom_fallback = false;
            for (size_t i = 0; i < inputs.size(); ++i) {
                if (cancel_flag) {
                    auto drain = flush_float_stream();
                    if (!drain.has_value() && drain.error().submit_stalled) {
                        return drain;
                    }
                    return std::unexpected(EngineError{3, "Processing cancelled"});
                }
                if (in_flight == depth) {
                    auto wait_res = await_next_float();
                    --in_flight;
                    if (!wait_res.has_value()) {
                        auto drain = flush_float_stream();
                        if (!drain.has_value() && drain.error().submit_stalled) {
                            return drain;
                        }
                        if (is_oom_error(wait_res.error()) && !wait_res.error().submit_stalled) {
                            LOG_WARNING("Engine", wait_res.error().message +
                                ", falling back to the per-item generic path (device unchanged)");
                            oom_fallback = true;
                            break;
                        }
                        return wait_res;
                    }
                }
                auto sub_res = submit_float_async(
                    inputs[i], outputs[i], width, height, channels, cancel_flag);
                if (!sub_res.has_value()) {
                    auto drain = flush_float_stream();
                    if (!drain.has_value() && drain.error().submit_stalled) {
                        return drain;
                    }
                    if (is_oom_error(sub_res.error()) && !sub_res.error().submit_stalled) {
                        LOG_WARNING("Engine", sub_res.error().message +
                            ", falling back to the per-item generic path (device unchanged)");
                        oom_fallback = true;
                        break;
                    }
                    return sub_res;
                }
                ++in_flight;
            }

            if (!oom_fallback) {
                auto flush_res = flush_float_stream();
                if (!flush_res.has_value()) {
                    if (is_oom_error(flush_res.error()) && !flush_res.error().submit_stalled) {
                        LOG_WARNING("Engine", flush_res.error().message +
                            ", falling back to the per-item generic path (device unchanged)");
                        oom_fallback = true;
                    } else {
                        return flush_res;
                    }
                }
            }

            if (!oom_fallback) {
                return {};
            }
            return Engine::process_batch(inputs, outputs, width, height, channels, cancel_flag);
        }
#endif

        // Serialize CPU batch execution per engine instance so per-engine
        // UnlockedPoolAllocator and scratch Mats are never raced across threads
        // (OpenMP inside each process() call already parallelizes across cores,
        // and EnginePool runs distinct NCNNEngineImpl instances concurrently).
        if (inputs.size() != outputs.size()) {
            return std::unexpected(EngineError{100, "Batch input/output size mismatch"});
        }
        for (size_t i = 0; i < inputs.size(); ++i) {
            if (cancel_flag) {
                return std::unexpected(EngineError{3, "Processing cancelled"});
            }
            auto result = process(inputs[i], outputs[i], width, height, channels, cancel_flag);
            if (!result) return result;
        }
        return {};
    }

    bool NCNNEngineImpl::supports_gpu_tile_pipeline() const {
#if NCNN_VULKAN
        // The tile pipelines grow each tile's crop rect by model_prepadding_
        // (replicate at the image border), so the internal border crops cancel
        // and pre-padding models tile fine. Only Crop-layer models WITHOUT a
        // known margin (model_prepadding_ == 0, unsupported scale) stay
        // excluded — they would lose tile borders to the internal crops.
        return (!model_has_border_crop_ || model_prepadding_ > 0) &&
               current_device_ == DeviceType::GPU_VULKAN &&
               vkdev_ != nullptr &&
               gpu_layout_pipeline_ready_ &&
               gpu_tile_pipeline_ready_;
#else
        return false;
#endif
    }

    bool NCNNEngineImpl::supports_gpu_tile_pipeline_u8() const {
#if NCNN_VULKAN
        return (!model_has_border_crop_ || model_prepadding_ > 0) &&
               current_device_ == DeviceType::GPU_VULKAN &&
               vkdev_ != nullptr &&
               gpu_layout_u8_pipeline_ready_ &&
               gpu_tile_pipeline_ready_;
#else
        return false;
#endif
    }

    bool NCNNEngineImpl::supports_gpu_tile_pipeline_u8_queue() const {
#if NCNN_VULKAN
        return supports_gpu_tile_pipeline_u8() &&
               gpu_crop_u8_pipeline_ready_ &&
               normalize_quantize_output_pipeline_ != nullptr;
#else
        return false;
#endif
    }

    bool NCNNEngineImpl::supports_gpu_tile_pipeline_tta() const {
#if NCNN_VULKAN
        return (!model_has_border_crop_ || model_prepadding_ > 0) && current_device_ == DeviceType::GPU_VULKAN &&
               vkdev_ != nullptr && gpu_tile_pipeline_ready_ && accumulate_tta_tile_pipeline_ != nullptr &&
               gpu_crop_pipeline_ready_ && (!gpu_layout_u8_pipeline_ready_ || gpu_crop_u8_pipeline_ready_);
#else
        return false;
#endif
    }

    auto NCNNEngineImpl::benchmark(int test_tile_size) -> float {
        if (!initialized_ || !model_loaded_) return 0.0f;

        const auto tile_u = static_cast<size_t>(test_tile_size);
        const auto sf_u = static_cast<size_t>(scale_factor_);
        std::vector<float> input(tile_u * tile_u * 3, 0.5f);
        std::vector<float> output(tile_u * tile_u * 3 * sf_u * sf_u);

        auto result = upix::benchmark("tile_process", [&]() {
            std::atomic<bool> cancel = false;
            // fire-and-forget: benchmark measures timing only; a failure here
            // means the model is misconfigured and benchmark() returns 0.0 below.
            (void)process(input.data(), output.data(), test_tile_size, test_tile_size, 3, cancel);
        }, 5, 2);

        return 1000.0f / static_cast<float>(result.avg_time_ms);
    }

    void NCNNEngineImpl::unload_model() {
#if NCNN_VULKAN
        teardown_float_stream_state();
        teardown_float_tile_runtime_state();
        teardown_u8_queue_runtime_state();
        cached_net_io_ = {};
        invalidate_heap_budget_cache();
#endif
        if (cpu_tile_scratch_) {
            cpu_tile_scratch_->input_scratch.release();
            cpu_tile_scratch_->padded_scratch.release();
        }
        if (net_) {
            net_->clear();
            net_->opt.blob_allocator = nullptr;
            net_->opt.workspace_allocator = nullptr;
        }
        if (cpu_tile_scratch_) {
            cpu_tile_scratch_->pool_allocator.clear();
        }
#if NCNN_VULKAN
        clear_retained_staging_allocators();
        preproc_hwc_to_chw_.reset();
        preproc_hwc_u8_to_chw_.reset();
        preproc_hwc_crop_to_chw_.reset();
        preproc_hwc_crop_u8_to_chw_.reset();
        postproc_chw_to_hwc_.reset();
        postproc_chw_to_hwc_u8_.reset();
        quantize_hwc_to_u8_.reset();
        gpu_layout_pipeline_ready_ = false;
        gpu_layout_u8_pipeline_ready_ = false;
        clear_output_pipeline_.reset();
        blend_tile_pipeline_.reset();
        accumulate_tta_tile_pipeline_.reset();
        normalize_output_pipeline_.reset();
        normalize_to_dst_output_pipeline_.reset();
        normalize_quantize_output_pipeline_.reset();
        gpu_crop_pipeline_ready_ = false;
        gpu_crop_u8_pipeline_ready_ = false;
        gpu_tile_pipeline_ready_ = false;
#endif
        model_loaded_ = false;
        model_name_.clear();
    }

    DeviceType NCNNEngineImpl::current_device() const { return current_device_; }
    const void* NCNNEngineImpl::cpu_input_scratch_data() const noexcept {
        return (cpu_tile_scratch_ && !cpu_tile_scratch_->input_scratch.empty()) ? cpu_tile_scratch_->input_scratch.data
                                                                                : nullptr;
    }
    const void* NCNNEngineImpl::cpu_padded_scratch_data() const noexcept {
        return (cpu_tile_scratch_ && !cpu_tile_scratch_->padded_scratch.empty())
                   ? cpu_tile_scratch_->padded_scratch.data
                   : nullptr;
    }
    bool NCNNEngineImpl::is_initialized() const { return initialized_; }
    std::string NCNNEngineImpl::model_name() const { return model_name_; }
    int NCNNEngineImpl::get_scale_factor() const { return scale_factor_; }
    bool NCNNEngineImpl::scale_factor_detected() const { return scale_detected_; }
    // Detected by detect_model_info from the param graph (defaults to 3 when
    // the param carries no input dims); the host-side tile pipeline reads it to
    // decide whether an alpha channel can be split off before inference.
    int NCNNEngineImpl::model_input_channels() const { return input_channels_; }

    void NCNNEngineImpl::set_scale_factor(int scale) {
        if (scale > 0) scale_factor_ = scale;
    }

    void NCNNEngineImpl::set_inference_threads(int threads) {
        if (threads > 0) inference_threads_ = threads;
    }

    auto NCNNEngineImpl::get_memory_info() const -> std::pair<size_t, size_t> {
#if defined(__linux__)
        // Prefer MemAvailable (includes reclaimable cache); sysinfo.freeram
        // understates what a big allocation can actually use.
        std::ifstream meminfo("/proc/meminfo");
        std::string key;
        size_t value_kb = 0;
        std::string unit;
        size_t total_kb = 0;
        size_t avail_kb = 0;
        while (meminfo >> key >> value_kb >> unit) {
            if (key == "MemTotal:") total_kb = value_kb;
            if (key == "MemAvailable:") avail_kb = value_kb;
            meminfo.ignore(1 << 20, '\n');
        }
        if (total_kb > 0 && avail_kb > 0) {
            return {total_kb / 1024, avail_kb / 1024};
        }
        struct sysinfo info;
        if (sysinfo(&info) == 0) {
            size_t total = info.totalram * info.mem_unit / (1024 * 1024);
            size_t avail = info.freeram * info.mem_unit / (1024 * 1024);
            return {total, avail};
        }
#elif defined(__APPLE__)
        mach_port_t host = mach_host_self();
        vm_size_t page_size;
        host_page_size(host, &page_size);
        vm_statistics64_data_t vm_stat;
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        if (host_statistics64(host, HOST_VM_INFO64,
            reinterpret_cast<host_info64_t>(&vm_stat), &count) == KERN_SUCCESS) {
            size_t total = 0;
            size_t avail = vm_stat.free_count * page_size / (1024 * 1024);
            // simplified: total not precise
            total = avail * 2; // approximate
            return {total, avail};
        }
#endif
        return {0, 0};
    }

    auto NCNNEngineImpl::hardware_id() const -> std::string {
        if (!initialized_) {
            return {};
        }
        if (current_device_ == DeviceType::GPU_VULKAN) {
#if NCNN_VULKAN
            if (vkdev_ == nullptr) {
                return {};
            }
            // Device name + driver version: a driver update can shift Vulkan
            // performance as much as a card swap, so both belong in the
            // auto-tile cache key.
            const char* name = vkdev_->info.device_name();
            return std::format("vulkan|{}|driver-{}", name ? name : "unknown",
                               vkdev_->info.driver_version());
#else
            return {};
#endif
        }
        // CPU: physical core count plus the SIMD feature bits ncnn dispatches
        // on (feature functions return 0 on foreign architectures, so the
        // same expression is portable x86/ARM). A same-core-count CPU without
        // AVX2 measures differently anyway; the flags catch that class.
        return std::format("cpu|cores-{}|avx2-{}|fma-{}|avx512-{}|fp16-{}",
                           ncnn::get_physical_cpu_count(),
                           ncnn::cpu_support_x86_avx2(),
                           ncnn::cpu_support_x86_fma(),
                           ncnn::cpu_support_x86_avx512(),
                           ncnn::cpu_support_arm_asimdhp());
    }

    int NCNNEngineImpl::get_recommended_tile_size() const {
        if (current_device_ != DeviceType::GPU_VULKAN) {
            return 128;  // CPU: small tiles to limit memory on mobile
        }

#if NCNN_VULKAN
        if (vkdev_ == nullptr) return 128;

        // Use NCNN's built-in heap budget query (MB)
        const size_t heap_budget_mb = get_device_memory_budget_mb();

        // Cached mobile GPU family flag (populated once in try_init_vulkan)
        const bool is_mobile_gpu = is_mobile_gpu_;

        // VRAM- and model-aware tile size selection. Heavy RRDB graphs
        // (>= 600 layers) stay capped at 128px with 64ch x 16-blob sizing,
        // while compact/SPAN (< 200 layers) and mid-size graphs use tiered
        // working-set multipliers so 2-4 GB GPUs avoid unnecessary halving.
        const int tilesize =
            detail::recommend_tile_size(heap_budget_mb, is_mobile_gpu, model_layer_count(), model_prepadding_);

        LOG_INFO("Engine", "Auto tile size: {} (VRAM {}MB{})",
                 tilesize, heap_budget_mb, is_mobile_gpu ? ", mobile GPU" : "");
        return tilesize;
#else
        return 128;
#endif
    }

    size_t NCNNEngineImpl::model_layer_count() const { return net_ ? net_->layers().size() : 0; }

#if NCNN_VULKAN
    void NCNNEngineImpl::invalidate_heap_budget_cache() const {
        cached_heap_budget_ts_ns_.store(0, std::memory_order_relaxed);
    }

    void NCNNEngineImpl::clear_retained_staging_allocators() {
        if (vkdev_ == nullptr || !staging_cache_dirty_) {
            return;
        }
        staging_cache_dirty_ = false;
        const size_t queue_count = std::max<size_t>(1u, vkdev_->info.compute_queue_count());
        const size_t drain_count = std::max(queue_count, retained_staging_high_water_);
        retained_staging_high_water_ = 0;
        std::vector<ncnn::VkAllocator*> drained;
        drained.reserve(drain_count);
        for (size_t i = 0; i < drain_count; ++i) {
            if (auto* s = vkdev_->acquire_staging_allocator()) {
                drained.push_back(s);
            }
        }
        for (ncnn::VkAllocator* s : drained) {
            s->clear();
            vkdev_->reclaim_staging_allocator(s);
        }
    }
#endif

    size_t NCNNEngineImpl::get_device_memory_budget_mb() const {
#if NCNN_VULKAN
        // Testing hook: pretend the device has less VRAM than it does, so the
        // OOM preflight / fallback ladder can be exercised on a big machine.
        if (const auto forced = detail::cached_gpu_force_budget_mb(); forced.has_value()) {
            invalidate_heap_budget_cache();
            return *forced;
        }
        if (current_device_ == DeviceType::GPU_VULKAN && vkdev_ != nullptr) {
            constexpr int64_t kHeapBudgetCacheTtlNs = 250'000'000; // 250 ms
            const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const int64_t cached_ts = cached_heap_budget_ts_ns_.load(std::memory_order_acquire);
            if (cached_ts > 0 && now_ns >= cached_ts &&
                (now_ns - cached_ts) < kHeapBudgetCacheTtlNs) {
                return cached_heap_budget_mb_.load(std::memory_order_relaxed);
            }
            const size_t budget_mb = static_cast<size_t>(vkdev_->get_heap_budget());
            cached_heap_budget_mb_.store(budget_mb, std::memory_order_relaxed);
            cached_heap_budget_ts_ns_.store(now_ns > 0 ? now_ns : 1, std::memory_order_release);
            return budget_mb;
        }
#endif
        return 0;
    }

std::unique_ptr<Engine> create_ncnn_engine() {
    return std::make_unique<NCNNEngineImpl>();
}

} // namespace upix
