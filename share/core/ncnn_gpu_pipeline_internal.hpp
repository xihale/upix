#pragma once

// Internal declarations for the Vulkan helper functions shared across the
// split GPU pipeline translation units (ncnn_gpu_pipeline*.cpp).

#include "engine.hpp"
#include "tile_types.hpp"
#include <platform.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <mat.h>
#include <option.h>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>
#endif

namespace upix {

class NCNNEngineImpl;

#if NCNN_VULKAN
namespace detail {

bool stage_raw_input(ncnn::VkCompute& cmd,
                     ncnn::VkAllocator* staging_vkallocator,
                     const void* bytes,
                     size_t total_bytes,
                     size_t elemsize,
                     ncnn::Option& opt,
                     ncnn::VkMat& dst,
                     std::vector<ncnn::VkMat>& keepalive);

bool stage_u8_input(ncnn::VkCompute& cmd,
                    ncnn::VkAllocator* staging_vkallocator,
                    const uint8_t* bytes,
                    size_t total,
                    ncnn::Option& opt,
                    ncnn::VkMat& dst,
                    std::vector<ncnn::VkMat>& keepalive);

ncnn::Mat record_u8_download(ncnn::VkCompute& cmd, const ncnn::VkMat& gpu_u8,
                             ncnn::Option& opt);

size_t full_output_gpu_bytes(size_t out_width, size_t out_height, int channels,
                             bool with_u8_staging);

size_t tile_working_set_bytes(const TileConfig& config, int channels, int prepadding);

auto check_gpu_memory_budget(const NCNNEngineImpl& engine, size_t need_bytes,
                             std::string_view what) -> std::optional<EngineError>;

auto check_vkmat_allocated(const ncnn::VkMat& mat, std::string_view what)
    -> std::optional<EngineError>;

// Element count a 1-D VkMat of `elems` fp32 elements needs so that ncnn's
// cstep (which it rounds up to a 16-byte boundary) does not exceed it.
//
// ncnn's VkMat::create(w, elemsize) rounds the 1-D cstep up to 16 bytes, so
// cstep can be up to 3 elements larger than w. record_clone copies cstep
// elements, not w, so a staging buffer sized exactly `w` gets the extra
// elements written past its end. That corrupts the heap: the symptom is a
// `double free or corruption` abort later, in an unrelated free, whenever
// the element count is not already a multiple of 4 (e.g. 86427 elements ->
// cstep 86428 -> one float written past the end).
inline size_t hwc_staging_elems(size_t elems) {
    return (elems * 4u + 15u) / 16u * 16u / 4u;
}

} // namespace detail
#endif

} // namespace upix
