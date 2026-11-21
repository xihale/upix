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
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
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

// A 1-D ncnn::Mat over a host buffer that holds exactly `elems` elements.
//
// ncnn rounds a 1-D Mat's cstep up to a 16-byte boundary and Mat::total()
// returns cstep * c, so the plain `ncnn::Mat(w, ptr, elemsize)` reports
// total() == cstep and record_clone copies cstep elements -- up to 3 past
// the end of a buffer that holds exactly w. AddressSanitizer caught that
// read on a real batch: a 125x83 edge tile (31125 elements) was read as
// 31128, 12 bytes past the allocation.
//
// The host buffer really is a flat array of exactly `elems` elements, so
// declare it as one: cstep == elems, total() == elems. record_clone then
// copies exactly as many elements as the buffer holds.
//
// This also keeps record_clone's destination pointer. Its
// record_clone(VkMat, Mat) calls dst.create_like(src), which reallocates
// the destination unless w and the allocator match bit-exactly. Sizing the
// Mat's w to the padded cstep instead made that guard fail, so the result
// was written to a throwaway buffer and the caller's output buffer was
// silently left untouched -- a corrupted tile with no error anywhere.
//
// `data` must point to at least `elems` elements of `elemsize` bytes.
inline ncnn::Mat flat_1d_mat(size_t elems, void* data, size_t elemsize = 4u) {
    ncnn::Mat m(static_cast<int>(elems), data, elemsize);
    // Flat array: no row padding, so total() == elems.
    m.cstep = elems;
    return m;
}

// A 1-D VkMat view over the first `elems` elements of a capacity-sized band
// accumulator, for downloading a band whose row count is smaller than the
// accumulator's maximum.
//
// record_clone(VkMat, Mat) keeps the caller's destination only when the two
// Mats' shapes match bit-exactly (dims/w/elemsize/elempack via
// create_like()); otherwise it reallocates the destination and the download
// lands in a throwaway buffer -- the caller's band silently stays untouched.
// A slot accumulator is sized for max_band_rows rows, so a short final band
// downloaded straight from it never reaches the caller's buffer.
//
// The view shares the slot's device buffer: a VkMat copy shares the refcount
// but owns its geometry fields, so shrinking the view's logical shape leaves
// the slot untouched and the ring free to reuse it. total() for a 1-D Mat is
// cstep, so cstep must shrink with w for the copy length to be exactly
// `elems`.
inline ncnn::VkMat flat_1d_vkmat_prefix(const ncnn::VkMat& src, size_t elems) {
    ncnn::VkMat view = src;
    view.dims = 1;
    view.w = static_cast<int>(elems);
    view.cstep = elems;
    return view;
}

// Bounded-wait wrapper around ncnn::VkCompute::submit_and_wait() honoring
// gpu_submit_watchdog_from_env(). On timeout the worker thread is detached and
// leaked, and the caller must likewise leak any VkCompute / VkMat / allocators
// still referenced by the hung command before returning submit_stalled=true.
class WatchdogSubmitter {
public:
    WatchdogSubmitter();
    ~WatchdogSubmitter();
    WatchdogSubmitter(const WatchdogSubmitter&) = delete;
    WatchdogSubmitter& operator=(const WatchdogSubmitter&) = delete;

    auto submit(ncnn::VkCompute& cmd) -> expected<int, EngineError>;
    auto submit_async(ncnn::VkCompute& cmd) -> std::future<int>;
    auto wait_inflight(std::future<int>& future) -> expected<int, EngineError>;

private:
    void ensure_thread_started();
    struct State;
    std::chrono::seconds timeout_;
    std::unique_ptr<State> state_;
};

} // namespace detail
#endif

} // namespace upix
