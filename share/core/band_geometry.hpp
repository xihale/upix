#pragma once

// Row-band geometry: the single source of truth for how the tiled pipelines
// group output rows into bands and recycle their accumulator slots.
//
// The full-output float accumulator (plus weight map) that the tile pipelines
// used to hold is the dominant working set on large upscales: O(out W × out H ×
// channels) floats per job. Instead, output rows are grouped into bands and
// each tile is blended into the 1..2 bands its output rect intersects. Tiles
// are blended strictly in layout order, so once the last region intersecting a
// band has been blended that band is final and its buffers can be normalized,
// written out and reused.
//
// Three call sites share this exact math — the host pipeline in
// tile_processor.cpp and the two GPU pipelines (float and u8 queue) in
// ncnn_gpu_pipeline.cpp — and each of them used to spell the formulas out
// inline. Keeping them here makes the ring arithmetic testable on the host,
// independent of any device.
//
// Ring invariant (why `max_band_span + 1` slots are enough):
//   * a tile's output rect is scale*tile_size rows tall and the layout steps by
//     scale*(tile_size - overlap) rows, so its span is at most max_band_span
//     consecutive bands;
//   * bands flush in order, so the band at `next_band_to_flush` is never final
//     (a band no region touches never claims a slot and flushes as soon as it
//     reaches the front);
//   * a slot is only re-claimed by band b' where a still-held band b satisfies
//     b' ≡ b (mod ring_slots), i.e. b' ≥ b + ring_slots. Since b is touched by a
//     *later* region and b' by the current one, and layout order move bands
//     monotonically down the image, b' - b ≤ max_band_span < ring_slots.
// See cli/tests/test_band_geometry.cpp for a replay of this bookkeeping over a
// matrix of real layouts (including band_count > ring_slots, where the ring
// cycles more than once).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "core/tile_types.hpp"

namespace upix::band_geometry {

// Output rows per band: one layout step of output rows, floored at a single
// output row so a pathological overlap (>= tile_size) still yields a valid
// band.
inline auto band_rows(int scale_factor, const TileConfig& config) -> int {
    return std::max(scale_factor, scale_factor * std::max(1, config.tile_size - config.overlap));
}

inline auto band_count(int output_height, int rows_per_band) -> int {
    if (rows_per_band <= 0) return 0;
    return (output_height + rows_per_band - 1) / rows_per_band;
}

// First band a tile whose top output row is `region_y * scale_factor` touches.
inline auto first_band(uint32_t region_y, int scale_factor, int rows_per_band) -> int {
    return static_cast<int>(static_cast<int64_t>(region_y) * scale_factor / rows_per_band);
}

// Last band a tile's output rect touches (the rect's bottom row is inclusive).
inline auto last_band(uint32_t region_y, uint32_t region_height, int scale_factor,
                      int rows_per_band) -> int {
    const int64_t bottom = static_cast<int64_t>(region_y + region_height) * scale_factor - 1;
    return static_cast<int>(bottom / rows_per_band);
}

struct Geometry {
    int band_rows = 1;
    int band_count = 0;
    // Widest band span of any single region: what sizes the slot ring.
    int max_band_span = 1;
    // Accumulator slots in the ring.
    size_t ring_slots = 1;
    // Per band: index of the last region whose output rect intersects it, or
    // -1 when no region touches the band.
    std::vector<int> last_region;
};

// Compute the whole band layout for a region list. `output_height` is the
// output image height (input height × scale).
inline auto compute(const std::vector<TileRegion>& regions, int scale_factor,
                    const TileConfig& config, int output_height) -> Geometry {
    Geometry geo;
    geo.band_rows = band_rows(scale_factor, config);
    geo.band_count = band_count(output_height, geo.band_rows);
    if (geo.band_count <= 0) {
        geo.band_rows = std::max(1, geo.band_rows);
        geo.band_count = 0;
        geo.ring_slots = 1;
        return geo;
    }
    geo.last_region.assign(static_cast<size_t>(geo.band_count), -1);
    for (size_t i = 0; i < regions.size(); ++i) {
        const int b0 = std::clamp(first_band(regions[i].y, scale_factor, geo.band_rows),
                                  0, geo.band_count - 1);
        const int b1 = std::clamp(last_band(regions[i].y, regions[i].height, scale_factor,
                                            geo.band_rows),
                                  0, geo.band_count - 1);
        for (int b = b0; b <= b1; ++b) {
            geo.last_region[static_cast<size_t>(b)] = static_cast<int>(i);
        }
        geo.max_band_span = std::max(geo.max_band_span, b1 - b0 + 1);
    }
    geo.ring_slots = static_cast<size_t>(geo.max_band_span) + 1;
    return geo;
}

// A band is final once every region intersecting it has been blended, i.e. its
// last intersecting region index is at or below the highest blended index.
// -1 (no region touches the band) is final from the start: its accumulator is
// already zero, which is exactly what the all-zero accumulator would produce.
inline auto is_final(const std::vector<int>& last_region, int band, int blended_through) -> bool {
    return last_region[static_cast<size_t>(band)] <= blended_through;
}

// Ring slot holding `band`.
inline auto slot_index(int band, size_t ring_slots) -> size_t {
    return static_cast<size_t>(band) % ring_slots;
}

} // namespace upix::band_geometry
