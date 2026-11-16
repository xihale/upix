// ncnn 1-D Mat cstep contract — the shape upix must hand ncnn for a host
// buffer.
//
// ncnn rounds a 1-D Mat's cstep up to a 16-byte boundary, and Mat::total()
// returns cstep * c rather than w. VkCompute::record_clone copies total()
// elements in BOTH directions:
//
//     host -> device:  memcpy(dst_staging, src.data, src.total() * elemsize)
//     device -> host:  memcpy(dst.data, src.mapped_ptr(), dst.total() * elemsize)
//
// A host buffer that holds exactly w elements is therefore read and written
// up to 3 elements past its end when w is not a multiple of 4. AddressSanitizer
// caught the read side on a real batch: a 125x83 edge tile (31125 elements)
// was read as 31128, 12 bytes past the allocation.
//
// detail::flat_1d_mat() is the fix: it declares the Mat as what it actually
// is — a flat array of exactly `elems` elements with no row padding — so
// cstep == elems and total() == elems. The copy then stays inside the
// caller's buffer, and record_clone's create_like() keeps the destination
// pointer instead of reallocating it (which would silently drop the output).
//
// This test needs no GPU: it is pure arithmetic over ncnn's headers.
//
// Built as `test_ncnn_cstep_contract`.
#include "core/ncnn_gpu_pipeline_internal.hpp"

#include <mat.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace upix;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::abort();                                                       \
        }                                                                       \
    } while (0)

namespace {

// ncnn's own alignment rule for a 1-D Mat, restated here independently of
// upix so the test compares two independent derivations rather than one
// implementation against itself.
size_t ncnn_cstep(size_t w, size_t elemsize) {
    const size_t bytes = w * elemsize;
    const size_t aligned = (bytes + 15u) / 16u * 16u;
    return aligned / elemsize;
}

// Every w in [0, 64] plus the sizes that actually showed up in production:
// a 97x33 tile at 3x (out_total 86427), a 96x33 tile at 3x (85536, the
// aligned control), the 125x83 edge tile AddressSanitizer caught (31125),
// and that tile's 3x output (280125).
std::vector<size_t> interesting_sizes() {
    std::vector<size_t> sizes;
    for (size_t w = 0; w <= 64; ++w) {
        sizes.push_back(w);
    }
    sizes.push_back(85536);
    sizes.push_back(86427);
    sizes.push_back(86428);
    sizes.push_back(31125);
    sizes.push_back(31128);
    sizes.push_back(280125);
    sizes.push_back(280128);
    return sizes;
}

} // namespace

int main() {
    for (size_t w : interesting_sizes()) {
        if (w == 0) {
            continue;
        }
        std::vector<float> host(w, 0.0f);

        // The contract: the Mat upix hands ncnn must report total() == the
        // number of elements the caller's buffer actually holds, so
        // record_clone's copy stays inside it.
        ncnn::Mat m = detail::flat_1d_mat(w, host.data());
        CHECK(static_cast<size_t>(m.total()) == w);
        CHECK(m.cstep == w);
        CHECK(static_cast<size_t>(m.w) == w);

        // The plain construction ncnn offers — ncnn::Mat(w, ptr, 4u) — is
        // what upix used to do, and it violates the contract. Document the
        // hazard so the helper cannot be swapped out silently.
        ncnn::Mat plain(static_cast<int>(w), host.data(), 4u);
        if (w % 4 != 0) {
            CHECK(static_cast<size_t>(plain.total()) > w);
            CHECK(ncnn_cstep(w, 4u) == plain.cstep);
        } else {
            CHECK(static_cast<size_t>(plain.total()) == w);
        }
    }

    std::printf("test_ncnn_cstep_contract: all OK\n");
    return 0;
}
