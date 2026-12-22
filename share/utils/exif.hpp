#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace upix {

class Image;

// EXIF orientation (TIFF IFD0 tag 0x0112): parse, bake-in, and in-place
// normalization helpers.
//
// The PC decoders (libjpeg/libpng/libwebp/libavif) hand back the *stored*
// pixel grid; for portrait shots with orientation 5-8 that grid is rotated
// relative to what the camera saw. We bake the transform into the decoded
// pixels (equivalent to PIL exif_transpose / libvips autorotate) and reset
// the IFD0 Orientation tag to 1 in place inside the preserved raw EXIF TIFF
// buffer so viewers do not double-rotate the exported image.
namespace exif {

// Strip an optional 6-byte "Exif\0\0" prefix and validate the TIFF header
// ("II\x2A\x00" or "MM\x00\x2A", at least 8 bytes). Returns an empty span if
// the input is not a valid TIFF header.
auto strip_exif_header(std::span<const uint8_t> raw) -> std::span<const uint8_t>;

// Parse the IFD0 Orientation tag (0x0112) from a raw TIFF buffer. Returns 1-8;
// returns 1 (no-op semantics) on missing/malformed input.
int parse_tiff_exif_orientation(const uint8_t* tiff, size_t len);

// Reset the IFD0 Orientation tag (0x0112) to value 1 in place inside a raw
// EXIF TIFF buffer (preserving the TIFF's endianness). Returns true when a
// tag with value != 1 was updated; false if absent, already 1, or malformed.
bool normalize_exif_orientation(std::vector<uint8_t>& tiff);

// Scan a JPEG byte stream for the APP1 "Exif\0\0" segment and read the
// IFD0 Orientation tag. Returns 1-8; returns 1 (no-op semantics) for
// non-JPEG input, missing/unreadable EXIF, or any parse error — callers
// treat 1 as "nothing to do". Only the header region (up to SOS) is read;
// hand-rolled with strict bounds checks, safe on truncated/hostile input.
int parse_jpeg_exif_orientation(const uint8_t* data, size_t len);

// Apply the orientation transform in place to 8-bit interleaved pixels
// (1/3/4 channels). `pixels` must hold at least w*h*channels bytes; extra
// tail bytes (e.g. Image's +16 upload slack) are preserved. Orientations
// 2-4 are geometry-preserving flips; 5-8 transpose and swap w/h (both are
// updated on success). Returns true when a transform was applied; false
// (pixels untouched) for orientation 1 or invalid arguments.
bool apply_exif_orientation_u8(std::vector<uint8_t>& pixels, int& w, int& h,
                               int channels, int orientation);

// Same transform for a decoded upix::Image: flips run in place, the
// transposing orientations rebuild the frame (one pixel copy) so the +16
// upload slack invariant survives. Preserves `image.metadata()` and resets
// its EXIF IFD0 Orientation tag to 1 in place. Returns true when the image
// changed.
bool autorotate_image(Image& image, int orientation);

}  // namespace exif
}  // namespace upix
