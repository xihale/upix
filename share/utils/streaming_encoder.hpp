// Streaming row-band encoders for the line-encodable output formats.
//
// PNG (libpng) and JPEG (libjpeg) compress row by row, so the upscale
// pipeline can hand them each finalized band directly: with the
// TileProcessor row-band sink set, no whole-frame output buffer ever exists
// (a 192MP x4 job saves the ~576 MB frame buffer that used to dominate host
// RSS). WebP/AVIF need a whole-frame plane and keep the old
// encode-from-Image path.
//
// The wire format mirrors the whole-frame writers exactly:
//   PNG  — same zlib level derivation, fixed AVG filter, XMP iTXt and
//          staging+rename semantics as save_png_streaming, so a streaming
//          run is byte-identical to the whole-frame libpng writer;
//   JPEG — same quality/subsampling/XMP APP1 setup as save_jpeg_to_memory.
//
// Feeding contract (RowBandSink in core/tile_types.hpp): bands must arrive
// in order and cover [0, height) exactly once. Violations, encoder errors
// and I/O failures poison the encoder instead of throwing (the sink is
// invoked inside the tile pipeline, which must not be unwound through);
// finish() refuses to publish and the staged file is removed.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <expected>

#include "utils/encoder_options.hpp"
#include "utils/image.hpp"

namespace upix {

class StreamingImageEncoder {
public:
    // Opens the staged temp file next to `path` (same-directory rename on
    // finish, like Image::save). Returns null for formats/channel counts it
    // does not support (or when the staged file cannot be opened) — callers
    // fall back to the whole-frame path, which reports the same restrictions.
    static auto open(const std::filesystem::path& path,
                     const std::string& format,
                     int width, int height, int channels,
                     int quality,
                     const std::string& xmp,
                     const EncoderOptions& opts,
                     const ImageMetadata& metadata = {},
                     int bit_depth = 8)
        -> std::unique_ptr<StreamingImageEncoder>;

    // Removes the staged file unless finish() already published it.
    ~StreamingImageEncoder();

    StreamingImageEncoder(const StreamingImageEncoder&) = delete;
    StreamingImageEncoder& operator=(const StreamingImageEncoder&) = delete;

    // Feed one finalized band [y0, y0 + rows): `data` holds
    // rows * width * channels bytes, rows-major. Never throws; a bad feed or
    // write error poisons the encoder and is reported by finish().
    void write_rows(int y0, int rows, const uint8_t* data) noexcept;

    // Feed one finalized 16-bit band [y0, y0 + rows): `data` holds
    // rows * width * channels host-endian uint16_t samples, rows-major.
    void write_rows_u16(int y0, int rows, const uint16_t* data) noexcept;

    // Flush and publish (rename the staged file onto `path`). Call exactly
    // once; fails when the encoder was poisoned or the feed was incomplete.
    auto finish() -> std::expected<void, ImageError>;

private:
    StreamingImageEncoder() = default;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace upix
