// EXIF orientation: JPEG APP1 parse + pixel bake-in. See exif.hpp.
#include "exif.hpp"
#include "image.hpp"
#include "tiff_ifd.hpp"

#include <cstring>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace upix::exif {
namespace {

auto be16(const uint8_t* p) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

struct OrientationEntry {
    bool little_endian = false;
    size_t value_offset = 0;
    uint16_t value = 1;
};

// Locate the IFD0 Orientation tag (0x0112, SHORT, count >= 1) in a TIFF buffer
// with strict full-table bounds validation.
auto find_orientation_entry(std::span<const uint8_t> tiff) -> std::optional<OrientationEntry> {
    const auto header = detail::parse_tiff_header(tiff);
    if (!header.has_value()) {
        return std::nullopt;
    }
    const auto ifd0 = detail::resolve_tiff_ifd0(tiff, *header, 65535u, /*require_full_table=*/true);
    if (!ifd0.has_value()) {
        return std::nullopt;
    }
    std::optional<OrientationEntry> found;
    detail::for_each_tiff_ifd_entry(ifd0->entries, header->little_endian, [&](const detail::TiffIfdEntry& entry) {
        if (entry.tag != 0x0112u || entry.type != 3u || entry.count < 1u) {
            return true;
        }
        // count == 1: the value sits in the first two bytes of the value
        // field (left-justified, endian-following).
        const size_t value_offset = ifd0->table_offset + entry.value_offset;
        found = OrientationEntry{
            .little_endian = header->little_endian,
            .value_offset = value_offset,
            .value = detail::read_tiff_u16(tiff.data() + value_offset, header->little_endian),
        };
        return false;
    });
    return found;
}

// Orientation out of a TIFF header + IFD0, everything bounds-checked against
// [tiff, tiff + tiff_len). Any malformation returns 1 (no-op semantics).
auto orientation_from_tiff(const uint8_t* tiff, size_t tiff_len) -> int {
    const auto entry = find_orientation_entry(std::span<const uint8_t>{tiff, tiff_len});
    if (!entry.has_value()) {
        return 1;
    }
    return entry->value >= 1u && entry->value <= 8u ? static_cast<int>(entry->value) : 1;
}

// Mirror left-right (orientation 2), in place.
template <typename Sample>
auto mirror_horizontal_t(Sample* p, int w, int h, int c) -> void {
    const auto ch = static_cast<size_t>(c);
    const size_t stride = static_cast<size_t>(w) * ch;
    for (int y = 0; y < h; ++y) {
        Sample* row = p + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w / 2; ++x) {
            Sample* a = row + static_cast<size_t>(x) * ch;
            Sample* b = row + static_cast<size_t>(w - 1 - x) * ch;
            for (int k = 0; k < c; ++k) {
                std::swap(a[k], b[k]);
            }
        }
    }
}

// Mirror top-bottom (orientation 4), in place. Row pairs travel through one
// temporary row as three memcpys — no per-pixel work (matters on 50 MP
// phone shots).
template <typename Sample>
auto mirror_vertical_t(Sample* p, int w, int h, int c) -> void {
    const size_t stride = static_cast<size_t>(w) * static_cast<size_t>(c);
    const size_t stride_bytes = stride * sizeof(Sample);
    std::vector<Sample> tmp(stride);
    for (int y = 0; y < h / 2; ++y) {
        Sample* a = p + static_cast<size_t>(y) * stride;
        Sample* b = p + static_cast<size_t>(h - 1 - y) * stride;
        std::memcpy(tmp.data(), a, stride_bytes);
        std::memcpy(a, b, stride_bytes);
        std::memcpy(b, tmp.data(), stride_bytes);
    }
}

// 180° (orientation 3), in place: reverse the whole pixel sequence.
template <typename Sample>
auto rotate_180_t(Sample* p, int w, int h, int c) -> void {
    const auto ch = static_cast<size_t>(c);
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < n / 2; ++i) {
        Sample* a = p + i * ch;
        Sample* b = p + (n - 1 - i) * ch;
        for (int k = 0; k < c; ++k) {
            std::swap(a[k], b[k]);
        }
    }
}

// Transposing orientations (5-8): dst receives the swapped-geometry frame
// (width' = h, height' = w); src and dst must not overlap.
//
//   out(x, y) = in(y, x)               orientation 5 (transpose)
//   out(x, y) = in(y, h-1-x)           orientation 6 (rotate 90° CW)
//   out(x, y) = in(w-1-y, h-1-x)       orientation 7 (transverse)
//   out(x, y) = in(w-1-y, x)           orientation 8 (rotate 90° CCW)
template <typename Sample>
auto transpose_transform_t(const Sample* src, Sample* dst, int w, int h,
                           int c, int orientation) -> void {
    const int ow = h;
    const int oh = w;
    const auto ch = static_cast<size_t>(c);
    const auto w_u = static_cast<size_t>(w);
    const size_t ostride = static_cast<size_t>(ow) * ch;
    for (int y = 0; y < oh; ++y) {
        Sample* row = dst + static_cast<size_t>(y) * ostride;
        for (int x = 0; x < ow; ++x) {
            int sx = 0;
            int sy = 0;
            switch (orientation) {
                case 5:  sx = y;             sy = x;             break;
                case 6:  sx = y;             sy = h - 1 - x;     break;
                case 7:  sx = w - 1 - y;     sy = h - 1 - x;     break;
                default: sx = w - 1 - y;     sy = x;             break;  // 8
            }
            const Sample* s = src + (static_cast<size_t>(sy) * w_u + static_cast<size_t>(sx)) * ch;
            Sample* d = row + static_cast<size_t>(x) * ch;
            for (int k = 0; k < c; ++k) {
                d[k] = s[k];
            }
        }
    }
}

auto mirror_horizontal(uint8_t* p, int w, int h, int c) -> void {
    mirror_horizontal_t(p, w, h, c);
}
auto mirror_vertical(uint8_t* p, int w, int h, int c) -> void {
    mirror_vertical_t(p, w, h, c);
}
auto rotate_180(uint8_t* p, int w, int h, int c) -> void {
    rotate_180_t(p, w, h, c);
}
auto transpose_transform(const uint8_t* src, uint8_t* dst, int w, int h,
                         int c, int orientation) -> void {
    transpose_transform_t(src, dst, w, h, c, orientation);
}

}  // namespace

auto strip_exif_header(std::span<const uint8_t> raw) -> std::span<const uint8_t> {
    if (raw.size() >= 6 && std::memcmp(raw.data(), "Exif\0\0", 6) == 0) {
        raw = raw.subspan(6);
    }
    if (!detail::parse_tiff_header(raw).has_value()) {
        return {};
    }
    return raw;
}

auto parse_tiff_exif_orientation(const uint8_t* tiff, size_t len) -> int {
    if (tiff == nullptr) {
        return 1;
    }
    return orientation_from_tiff(tiff, len);
}

auto normalize_exif_orientation(std::vector<uint8_t>& tiff) -> bool {
    const auto entry = find_orientation_entry(tiff);
    if (!entry.has_value() || entry->value == 1u) {
        return false;
    }
    detail::write_tiff_u16(tiff.data() + entry->value_offset, entry->little_endian, 1u);
    return true;
}

auto parse_jpeg_exif_orientation(const uint8_t* data, size_t len) -> int {
    if (data == nullptr || len < 4) {
        return 1;
    }
    if (data[0] != 0xFF || data[1] != 0xD8) {
        return 1;  // not a JPEG (SOI)
    }
    size_t pos = 2;
    while (pos + 4 <= len) {
        if (data[pos] != 0xFF) {
            return 1;  // desynced from the marker stream
        }
        size_t m = pos + 1;
        while (m < len && data[m] == 0xFF) {
            ++m;  // fill bytes before the marker code
        }
        if (m >= len) {
            return 1;
        }
        const uint8_t marker = data[m];
        // Standalone markers (TEM, RSTn) carry no length; SOI mid-stream is
        // malformed — all bail or skip without payload.
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
            pos = m + 1;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) {
            return 1;  // SOS/EOI: EXIF must precede the entropy-coded data
        }
        if (len - m < 3) {
            return 1;  // truncated length field
        }
        const size_t seg_len = be16(data + m + 1);  // includes its own 2 bytes
        if (seg_len < 2) {
            return 1;
        }
        const size_t payload = seg_len - 2;
        // Layout: FF(at pos) marker(at m) len_hi len_lo payload... — the
        // payload starts three bytes past the marker code.
        const size_t seg_start = m + 3;
        if (payload > len - seg_start) {
            return 1;  // truncated segment
        }
        if (marker == 0xE1 && payload >= 6 &&
            std::memcmp(data + seg_start, "Exif\0\0", 6) == 0) {
            return orientation_from_tiff(data + seg_start + 6, payload - 6);
        }
        pos = seg_start + payload;
    }
    return 1;
}

auto apply_exif_orientation_u8(std::vector<uint8_t>& pixels, int& w, int& h,
                               int channels, int orientation) -> bool {
    if (orientation < 2 || orientation > 8) {
        return false;
    }
    if (w <= 0 || h <= 0 || channels <= 0) {
        return false;
    }
    const size_t needed =
        static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(channels);
    if (pixels.size() < needed) {
        return false;
    }
    uint8_t* p = pixels.data();
    switch (orientation) {
        case 2:
            mirror_horizontal(p, w, h, channels);
            return true;
        case 3:
            rotate_180(p, w, h, channels);
            return true;
        case 4:
            mirror_vertical(p, w, h, channels);
            return true;
        default:
            break;
    }
    // 5-8 swap the geometry; transform through a scratch frame and copy
    // back so any tail slack beyond w*h*c (e.g. Image's +16 upload slack)
    // survives untouched.
    auto dst = std::make_unique_for_overwrite<uint8_t[]>(needed);
    transpose_transform(p, dst.get(), w, h, channels, orientation);
    std::memcpy(p, dst.get(), needed);
    std::swap(w, h);
    return true;
}

auto autorotate_image(Image& image, int orientation) -> bool {
    if (orientation < 2 || orientation > 8) {
        return false;
    }
    const int w = image.width();
    const int h = image.height();
    const int c = image.channels();
    if (w <= 0 || h <= 0 || c <= 0) {
        return false;
    }
    if (orientation <= 4) {
        if (image.is_16bit()) {
            switch (orientation) {
                case 2: mirror_horizontal_t(image.data16(), w, h, c); break;
                case 3: rotate_180_t(image.data16(), w, h, c); break;
                default: mirror_vertical_t(image.data16(), w, h, c); break;
            }
        } else {
            switch (orientation) {
                case 2: mirror_horizontal(image.data(), w, h, c); break;
                case 3: rotate_180(image.data(), w, h, c); break;
                default: mirror_vertical(image.data(), w, h, c); break;
            }
        }
        normalize_exif_orientation(image.metadata().exif);
        return true;
    }
    // 5-8 transpose: build a fresh frame (Image's constructor adds the +16
    // upload slack the Vulkan path reads for 8-bit) and move it in — one pixel copy.
    Image rotated(h, w, c, image.bit_depth());
    if (image.is_16bit()) {
        transpose_transform_t(image.data16(), rotated.data16(), w, h, c, orientation);
    } else {
        transpose_transform(image.data(), rotated.data(), w, h, c, orientation);
    }
    rotated.set_metadata(std::move(image.metadata()));
    normalize_exif_orientation(rotated.metadata().exif);
    image = std::move(rotated);
    return true;
}

}  // namespace upix::exif
