#pragma once

#include <cstdint>
#include <functional>

namespace upix {

// Streaming row-band output sink: consumes finalized output bands
// [y0, y0 + rows) of an upscale as interleaved 8-bit rows (stride
// out_width * channels; `data` holds rows * stride bytes and is only valid
// for the duration of the call). Bands arrive strictly in top-to-bottom
// order, non-overlapping, covering [0, out_height) exactly once. Must not
// throw; a consumer that cannot keep writing should swallow the failure and
// report it through its own channel (the encoder writes a staged file that
// finish() refuses to publish). With a sink set, the pipeline's whole-frame
// output buffer may be null: bands stream straight to the consumer instead
// (PNG/JPEG-style line encoders), removing the O(out W × out H × channels)
// host allocation.
using RowBandSink = std::function<void(int y0, int rows, const uint8_t* data)>;

// Float32 streaming row-band output sink: same ordering and lifetime contract
// as RowBandSink, delivering interleaved float32 [0, 1] rows (stride
// out_width * channels).
using RowBandSinkF32 = std::function<void(int y0, int rows, const float* data)>;

// 16-bit streaming row-band output sink: same ordering and lifetime contract
// as RowBandSink, delivering host-endian interleaved uint16_t rows (stride
// out_width * channels).
using RowBandSinkU16 = std::function<void(int y0, int rows, const uint16_t* data)>;

struct TileRegion {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t overlap;
};

struct TileConfig {
    int tile_size = 256;
    int overlap = 16;
    int batch_size = 1;
    bool tta_mode = false;
};

struct ProcessingProgress {
    int total_tiles = 0;
    int completed_tiles = 0;
    uint32_t current_tile_x = 0;
    uint32_t current_tile_y = 0;

    float percentage() const {
        if (total_tiles == 0) return 0.0f;
        return static_cast<float>(completed_tiles) / static_cast<float>(total_tiles) * 100.0f;
    }
};

} // namespace upix
