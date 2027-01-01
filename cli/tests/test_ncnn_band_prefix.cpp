// Band prefix download contract — the float tile pipeline's band flush.
//
// Each ring slot's accumulator (slot.acc) is created for the LARGEST band
// (max_band_rows rows of out_width*channels elements), but the final band is
// usually shorter, and the flush downloads only the valid prefix into a flat
// host view of the caller's output. record_clone(VkMat -> Mat) decides via
// create_like() whether the caller's destination survives: dims, w, elemsize,
// elempack must match bit-exactly, or the destination is reallocated and the
// download lands in a throwaway buffer — the caller's band silently stays
// whatever it was (the same failure shape d6f6751 introduced on the
// whole-image path, which the cstep fix had to undo).
//
// detail::flat_1d_vkmat_prefix() presents the accumulator as exactly the
// valid prefix — same device buffer, smaller logical w/cstep — so the shapes
// match and the bytes land in the caller's buffer. A VkMat copy shares the
// refcount but owns its geometry fields, so shrinking the view's w/cstep
// leaves the slot untouched and the ring free to reuse it.
//
//   1. (GPU-free) view semantics: shares storage identity, shrinks only the
//      logical shape; the source Mat is untouched.
//   2. (real device, SKIP loudly when absent) ncnn-level behavior on the
//      exact shapes the flush uses:
//      2a. hazard pin — a capacity-sized src plus a shorter flat dst does
//          NOT write the caller's buffer (ncnn replaces the destination);
//      2b. the prefix view DOES write the caller's buffer with the
//          accumulator's leading bytes, and keeps the destination pointer;
//      2c. a full-size view behaves like an aligned direct clone: bytes
//          land, pointer kept.
// Built as `test_ncnn_band_prefix`.

#include "core/ncnn_gpu_pipeline_internal.hpp"

#include <gpu.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <print>
#include <vector>

namespace {

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::println(stderr, "FAIL: {} ({}:{})", #cond,             \
                         __FILE__, __LINE__);                           \
            return 1;                                                   \
        }                                                               \
    } while (0)

int skip(const char* reason) {
    std::println("SKIP: {}", reason);
    return 0;
}

// Parts 2a–2c. Every VkMat/VkCompute here is a local, so they are all
// destructed before this returns; the caller reclaims the allocators and
// destroys the GPU instance only after that, because a VkMat's destructor
// dereferences the device.
int run_clone_checks(ncnn::VulkanDevice* dev, ncnn::VkAllocator* blob,
                     ncnn::VkAllocator* staging) {
    ncnn::Option opt;
    opt.blob_vkallocator = blob;
    opt.staging_vkallocator = staging;

    // A capacity-sized accumulator: 999 fp32 elements (odd count, so ncnn's
    // own GPU cstep pads it — exactly the slot.acc situation).
    const int kMaxElems = 999;
    const int kBandElems = 337;  // 999 = 3 * 337: a short final band
    std::vector<float> known(static_cast<size_t>(kMaxElems));
    std::iota(known.begin(), known.end(), 1.0f);

    ncnn::VkMat acc;
    acc.create(kMaxElems, 4u, blob);
    CHECK(acc.data != nullptr);
    {
        ncnn::Mat known_mat = upix::detail::flat_1d_mat(
            static_cast<size_t>(kMaxElems), known.data());
        ncnn::VkCompute cmd(dev);
        cmd.record_clone(known_mat, acc, opt);
        CHECK(cmd.submit_and_wait() == 0);
    }

    // ── 2a. Hazard pin: capacity-sized src vs shorter flat dst ──────────
    // The flush used to hit exactly this; ncnn reallocates the destination
    // and the caller's band never receives anything.
    {
        std::vector<float> sink(static_cast<size_t>(kBandElems), 0.f);
        ncnn::Mat dst = upix::detail::flat_1d_mat(
            static_cast<size_t>(kBandElems), sink.data());
        ncnn::VkCompute cmd(dev);
        cmd.record_clone(acc, dst, opt);
        CHECK(cmd.submit_and_wait() == 0);
        const bool replaced = dst.data != static_cast<void*>(sink.data());
        const bool zeroed = std::all_of(sink.begin(), sink.end(),
                                        [](float v) { return v == 0.f; });
        CHECK(replaced || zeroed);  // the caller's buffer did not get the band
        if (!replaced) {
            std::println(stderr,
                         "note: this ncnn keeps the dst on shape mismatch; "
                         "re-examine the hazard reasoning");
            return 1;
        }
    }

    // ── 2b. The fix: prefix view lands the band in the caller's buffer ──
    {
        std::vector<float> sink(static_cast<size_t>(kBandElems), 0.f);
        ncnn::Mat dst = upix::detail::flat_1d_mat(
            static_cast<size_t>(kBandElems), sink.data());
        ncnn::VkMat prefix =
            upix::detail::flat_1d_vkmat_prefix(acc, static_cast<size_t>(kBandElems));
        ncnn::VkCompute cmd(dev);
        cmd.record_clone(prefix, dst, opt);
        CHECK(cmd.submit_and_wait() == 0);
        CHECK(dst.data == static_cast<void*>(sink.data()));
        CHECK(std::memcmp(sink.data(), known.data(),
                          static_cast<size_t>(kBandElems) * sizeof(float)) == 0);
    }

    // ── 2c. Full-size view: same bytes, pointer kept ────────────────────
    {
        std::vector<float> sink(static_cast<size_t>(kMaxElems), 0.f);
        ncnn::Mat dst = upix::detail::flat_1d_mat(
            static_cast<size_t>(kMaxElems), sink.data());
        ncnn::VkMat full =
            upix::detail::flat_1d_vkmat_prefix(acc, static_cast<size_t>(kMaxElems));
        ncnn::VkCompute cmd(dev);
        cmd.record_clone(full, dst, opt);
        CHECK(cmd.submit_and_wait() == 0);
        CHECK(dst.data == static_cast<void*>(sink.data()));
        CHECK(std::memcmp(sink.data(), known.data(),
                          static_cast<size_t>(kMaxElems) * sizeof(float)) == 0);
    }

    // ── 2d. Discrete u8 staging clone: full-size + prefix view ──────────
    {
        ncnn::VkCompute cmd(dev);
        auto staged = upix::detail::record_u8_download_staging(cmd, acc, staging, opt, "test full staging",
                                                               "test full map failed");
        CHECK(staged.has_value());
        CHECK(cmd.submit_and_wait() == 0);
        CHECK(staged->data != nullptr && staged->mapped_ptr() != nullptr);
        CHECK(staged->allocator == staging);
        staged->allocator->invalidate(staged->data);
        CHECK(std::memcmp(staged->mapped_ptr(), known.data(), static_cast<size_t>(kMaxElems) * sizeof(float)) == 0);
    }
    {
        ncnn::VkMat prefix = upix::detail::flat_1d_vkmat_prefix(acc, static_cast<size_t>(kBandElems));
        ncnn::VkCompute cmd(dev);
        auto staged = upix::detail::record_u8_download_staging(cmd, prefix, staging, opt, "test prefix staging",
                                                               "test prefix map failed");
        CHECK(staged.has_value());
        CHECK(cmd.submit_and_wait() == 0);
        CHECK(staged->data != nullptr && staged->mapped_ptr() != nullptr);
        CHECK(staged->w == kBandElems);
        CHECK(staged->allocator == staging);
        staged->allocator->invalidate(staged->data);
        CHECK(std::memcmp(staged->mapped_ptr(), known.data(), static_cast<size_t>(kBandElems) * sizeof(float)) == 0);
    }
    {
        ncnn::VkCompute cmd(dev);
        ncnn::VkMat empty_src;
        auto null_alloc =
            upix::detail::record_u8_download_staging(cmd, acc, nullptr, opt, "test null alloc", "test null map");
        CHECK(!null_alloc.has_value());
        CHECK(null_alloc.error().code == upix::kErrOutOfMemory);
        auto empty_res =
            upix::detail::record_u8_download_staging(cmd, empty_src, staging, opt, "test empty src", "test empty map");
        CHECK(!empty_res.has_value());
        CHECK(empty_res.error().code == upix::kErrOutOfMemory);
    }

    std::println("test_ncnn_band_prefix: clone checks OK");
    return 0;
}

} // namespace

int main() {
    // ── 1. View semantics, no device needed ─────────────────────────────
    {
        ncnn::VkMat src;
        src.dims = 1;
        src.w = 999;
        src.cstep = 1000;  // ncnn's GPU cstep padding
        src.h = 0;
        src.d = 0;
        src.c = 1;
        src.elemsize = 4;
        src.elempack = 1;
        src.data = reinterpret_cast<ncnn::VkBufferMemory*>(
            static_cast<std::uintptr_t>(0xABCD));

        ncnn::VkMat view = upix::detail::flat_1d_vkmat_prefix(src, 337);
        CHECK(view.dims == 1);
        CHECK(view.w == 337);
        CHECK(view.cstep == 337);
        CHECK(view.total() == 337);
        CHECK(view.elemsize == 4);
        CHECK(view.elempack == 1);
        // Storage identity: the view points at the slot's device buffer.
        CHECK(view.data == src.data);
        CHECK(view.allocator == src.allocator);

        // The slot itself must stay untouched: the ring reuses it.
        CHECK(src.w == 999);
        CHECK(src.cstep == 1000);
        CHECK(src.total() == 1000);

        // Full-size view: shapes equal the source's logical shape.
        ncnn::VkMat full = upix::detail::flat_1d_vkmat_prefix(src, 999);
        CHECK(full.w == 999);
        CHECK(full.cstep == 999);
        CHECK(full.total() == 999);
    }

    // ── 2. Real device ──────────────────────────────────────────────────
    // macOS hosted runners segfault inside MoltenVK's create_gpu_instance —
    // the same crash NCNNEngineImpl::initialize dodges via UPIX_FORCE_CPU.
    // Honor the escape hatch here so CI hosts skip the real-device section.
    if (const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
        force_cpu != nullptr && force_cpu[0] != '\0' &&
        !(force_cpu[0] == '0' && force_cpu[1] == '\0')) {
        return skip("UPIX_FORCE_CPU set; skipping real-device section");
    }
    ncnn::create_gpu_instance();
    if (ncnn::get_gpu_count() == 0) {
        return skip("no Vulkan device present");
    }
    ncnn::VulkanDevice* dev = ncnn::get_gpu_device(0);
    if (dev == nullptr) {
        return skip("Vulkan device unavailable");
    }
    ncnn::VkAllocator* blob = dev->acquire_blob_allocator();
    ncnn::VkAllocator* staging = dev->acquire_staging_allocator();
    if (blob == nullptr || staging == nullptr) {
        return skip("device refused allocator creation");
    }
    const int rc = run_clone_checks(dev, blob, staging);
    dev->reclaim_blob_allocator(blob);
    dev->reclaim_staging_allocator(staging);
    ncnn::destroy_gpu_instance();
    if (rc != 0) {
        return rc;
    }

    std::println("test_ncnn_band_prefix: all OK");
    return 0;
}
