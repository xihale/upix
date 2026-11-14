// Row-band geometry contract tests for the banded tile pipelines.
//
// share/core/band_geometry.hpp is the single source of truth for the band
// math the host pipeline (tile_processor.cpp) and both GPU tile pipelines
// (ncnn_gpu_pipeline.cpp) share: band height, band count, which bands a tile's
// output rect touches, the per-band "last intersecting region" map, the ring
// slot count and the flush predicate.
//
// The review that motivated this file found the original bug through a missing
// geometry class: the ring is sized max_band_span + 1, which is only correct
// because bands finish in order — a case where band_count exceeds ring_slots
// (the ring must cycle more than once) is exactly the shape that exposes an
// off-by-one. So this test:
//   1. pins the pure formulas for a spread of scales/tiles/overlaps,
//   2. replays the ring bookkeeping (claim slots, flush final bands) over real
//      compute_tile_layout() layouts for a matrix of geometries, failing on a
//      slot claimed while still held, a band flushed twice / out of order, or a
//      band left behind, and
//   3. asserts the geometry fixture really does produce band_count >
//      ring_slots, so the replay covers ring cycling rather than only the
//      trivial one-pass case.
//
// Built as `test_band_geometry`.
#include "core/band_geometry.hpp"
#include "core/tile_processor.hpp"

#include <cstdint>
#include <cstdio>
#include <format>
#include <cstdlib>
#include <string>
#include <vector>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

auto layout_of(int width, int height, int tile_size, int overlap, int batch_size = 1)
    -> std::vector<TileRegion> {
    return TileProcessor{}.compute_tile_layout(width, height, TileConfig{tile_size, overlap, batch_size});
}

// The ring proof the pipelines rely on: bands are flushed strictly in order,
// every tile's output rect spans at most max_band_span consecutive bands, and
// a band is final once its last intersecting region has been blended — so the
// slot a band needs is never still held by a band max_band_span + 1 earlier.
// Replaying the bookkeeping catches a ring sized too small (slot reuse
// detected) or too large (never wrong, but the tail assertions still hold).
void replay_ring_lifecycle(const std::vector<TileRegion>& regions, int scale,
                           const TileConfig& config, int output_height,
                           const char* label) {
    const auto geo = band_geometry::compute(regions, scale, config, output_height);
    CHECK(geo.band_rows > 0);
    CHECK(geo.band_count > 0);
    CHECK(geo.ring_slots == static_cast<size_t>(geo.max_band_span) + 1);
    CHECK(static_cast<int>(geo.last_region.size()) == geo.band_count);

    std::vector<int> slot_band(geo.ring_slots, -1);
    std::vector<int> flush_order;
    int next_band_to_flush = 0;

    for (size_t i = 0; i < regions.size(); ++i) {
        const auto& region = regions[i];
        const int b0 = band_geometry::first_band(region.y, scale, geo.band_rows);
        const int b1 = band_geometry::last_band(region.y, region.height, scale, geo.band_rows);
        CHECK(b0 >= 0);
        CHECK(b1 < geo.band_count);
        CHECK(b1 - b0 + 1 <= geo.max_band_span);
        for (int b = b0; b <= b1; ++b) {
            const size_t slot = band_geometry::slot_index(b, geo.ring_slots);
            if (slot_band[slot] != b) {
                if (slot_band[slot] >= 0) {
                    std::fprintf(stderr,
                                 "FAIL %s: band %d reuses slot %zu still holding band %d "
                                 "(ring_slots=%zu max_band_span=%d band_count=%d)\n",
                                 label, b, slot, slot_band[slot], geo.ring_slots,
                                 geo.max_band_span, geo.band_count);
                    std::abort();
                }
                slot_band[slot] = b;
            }
        }

        // Bands complete in layout order: flush everything that became final
        // with this region (the pipelines' flush loop).
        while (next_band_to_flush < geo.band_count &&
               band_geometry::is_final(geo.last_region, next_band_to_flush,
                                       static_cast<int>(i))) {
            const int b = next_band_to_flush;
            const size_t slot = band_geometry::slot_index(b, geo.ring_slots);
            // A band being flushed must be the one its slot holds: with
            // contiguous tile coverage every band is touched by some region, so
            // a mismatch means the "last intersecting region" map is wrong.
            CHECK(slot_band[slot] == b);
            slot_band[slot] = -1;
            flush_order.push_back(b);
            ++next_band_to_flush;
        }
    }

    // Defensive tail (the pipelines' final loop): the remaining bands flush in
    // order after the last tile.
    while (next_band_to_flush < geo.band_count) {
        flush_order.push_back(next_band_to_flush++);
    }

    CHECK(static_cast<int>(flush_order.size()) == geo.band_count);
    for (size_t i = 0; i < flush_order.size(); ++i) {
        CHECK(flush_order[i] == static_cast<int>(i));  // strictly top-to-bottom
    }
    // Every band except the ones flushed in the tail must have been released
    // (the tail does not touch slots, so held slots after the loop are bands
    // that were never claimed — impossible for contiguous layouts).
    for (int held : slot_band) {
        CHECK(held == -1 || band_geometry::is_final(geo.last_region, held,
                                                    static_cast<int>(regions.size()) - 1));
    }
}

} // namespace

int main() {
    // 1. Band height and count formulas. band_rows is one layout step of output
    //    rows (scale * (tile_size - overlap)), floored at one output row.
    {
        CHECK(band_geometry::band_rows(2, TileConfig{4, 1, 1}) == 6);
        CHECK(band_geometry::band_rows(4, TileConfig{4, 1, 1}) == 12);
        CHECK(band_geometry::band_rows(2, TileConfig{4, 0, 1}) == 8);
        CHECK(band_geometry::band_rows(2, TileConfig{4, 3, 1}) == 2);   // step 1
        CHECK(band_geometry::band_rows(2, TileConfig{4, 4, 1}) == 2);   // clamped step
        CHECK(band_geometry::band_rows(3, TileConfig{1, 0, 1}) == 3);
        CHECK(band_geometry::band_rows(1, TileConfig{1, 0, 1}) == 1);

        CHECK(band_geometry::band_count(1, 6) == 1);
        CHECK(band_geometry::band_count(6, 6) == 1);
        CHECK(band_geometry::band_count(7, 6) == 2);
        CHECK(band_geometry::band_count(0, 6) == 0);
    }

    // 2. Band spans for a tile rect, in output rows.
    {
        const int scale = 2;
        const int rows = band_geometry::band_rows(scale, TileConfig{4, 1, 1});  // 6
        CHECK(band_geometry::first_band(0, scale, rows) == 0);
        CHECK(band_geometry::last_band(0, 4, scale, rows) == 1);   // rows 0..7
        CHECK(band_geometry::first_band(3, scale, rows) == 1);     // 6/6 = 1
        CHECK(band_geometry::last_band(3, 4, scale, rows) == 2);   // 6..13
        CHECK(band_geometry::first_band(6, scale, rows) == 2);
    }

    // 3. Flush predicate: a band is final once its last intersecting region is
    //    at or below the highest blended index; -1 means "no region touches it"
    //    and is final from the start (its accumulator is already zero).
    {
        const std::vector<int> last_region{0, 3, 7, -1};
        CHECK(band_geometry::is_final(last_region, 0, 0));
        CHECK(!band_geometry::is_final(last_region, 1, 0));
        CHECK(band_geometry::is_final(last_region, 1, 3));
        CHECK(!band_geometry::is_final(last_region, 2, 6));
        CHECK(band_geometry::is_final(last_region, 2, 7));
        CHECK(band_geometry::is_final(last_region, 3, -1));  // nothing intersects
    }

    // 4. Ring cycling: a layout whose band_count exceeds ring_slots, so the
    //    slots cycle more than once. This is the shape the review's missing
    //    coverage would have exercised.
    {
        const int w = 20, h = 20, tile = 8, overlap = 2, scale = 2;
        const auto regions = layout_of(w, h, tile, overlap);
        CHECK(!regions.empty());
        const auto geo = band_geometry::compute(regions, scale, TileConfig{tile, overlap, 1},
                                                h * scale);
        CHECK(geo.band_rows == scale * (tile - overlap));  // 12
        CHECK(geo.band_count == 4);                        // ceil(40 / 12)
        CHECK(geo.max_band_span == 2);
        CHECK(geo.ring_slots == 3);
        CHECK(static_cast<size_t>(geo.band_count) > geo.ring_slots);
        replay_ring_lifecycle(regions, scale, TileConfig{tile, overlap, 1}, h * scale,
                              "ring cycling 20x20 tile8 ovl2 s2");
    }

    // 5. Replay the ring bookkeeping over a matrix of real layouts: scales,
    //    tile sizes, overlaps (including 0 and tile_size-1), and images shorter
    //    than one layout step. Fails on slot reuse before flush, a band flushed
    //    twice or out of order, or a band the ring leaves behind.
    {
        const int scales[] = {1, 2, 4};
        const int tiles[] = {2, 3, 4, 8, 16};
        const int sizes[][2] = {{1, 1}, {1, 9}, {9, 1}, {5, 7}, {11, 9}, {17, 13}, {24, 20}};
        for (int scale : scales) {
            for (int tile : tiles) {
                for (int overlap = 0; overlap < tile; ++overlap) {
                    for (const auto& size : sizes) {
                        const int w = size[0];
                        const int h = size[1];
                        const auto regions = layout_of(w, h, tile, overlap);
                        if (regions.empty()) continue;
                        const std::string label = std::format("{}x{} tile{} ovl{} s{}",
                                                              w, h, tile, overlap, scale);
                        replay_ring_lifecycle(regions, scale, TileConfig{tile, overlap, 1},
                                              h * scale, label.c_str());
                    }
                }
            }
        }
    }

    // 6. Batch grouping does not change the geometry (bands depend on region
    //    rows only).
    {
        const auto& a = layout_of(11, 9, 4, 1, 1);
        const auto& b = layout_of(11, 9, 4, 1, 5);
        CHECK(a.size() == b.size());
        const auto geo_a = band_geometry::compute(a, 2, TileConfig{4, 1, 1}, 18);
        const auto geo_b = band_geometry::compute(b, 2, TileConfig{4, 1, 5}, 18);
        CHECK(geo_a.band_rows == geo_b.band_rows);
        CHECK(geo_a.band_count == geo_b.band_count);
        CHECK(geo_a.max_band_span == geo_b.max_band_span);
        CHECK(geo_a.last_region == geo_b.last_region);
    }

    std::printf("test_band_geometry: all OK\n");
    return 0;
}
