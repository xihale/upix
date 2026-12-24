// EXIF orientation: JPEG APP1 parse + pixel bake-in. See exif.hpp.
#include "exif.hpp"
#include "image.hpp"

#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace upix::exif {
namespace {

auto be16(const uint8_t* p) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

auto le16(const uint8_t* p) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[1]) << 8) | p[0]);
}

// Orientation out of a TIFF header + IFD0, everything bounds-checked against
// [tiff, tiff + tiff_len). Any malformation returns 1 (no-op semantics).
auto orientation_from_tiff(const uint8_t* tiff, size_t tiff_len) -> int {
    if (tiff_len < 8) {
        return 1;
    }
    bool little = false;
    if (tiff[0] == 'I' && tiff[1] == 'I') {
        little = true;
    } else if (tiff[0] == 'M' && tiff[1] == 'M') {
        little = false;
    } else {
        return 1;
    }
    const auto rd16 = [&](const uint8_t* p) {
        return little ? le16(p) : be16(p);
    };
    const auto rd32 = [&](const uint8_t* p) -> uint32_t {
        if (little) {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
        }
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) |
               static_cast<uint32_t>(p[3]);
    };
    if (rd16(tiff + 2) != 42) {
        return 1;  // TIFF magic
    }
    const uint32_t ifd_off = rd32(tiff + 4);
    if (static_cast<size_t>(ifd_off) + 2 > tiff_len) {
        return 1;
    }
    const uint16_t entries = rd16(tiff + ifd_off);
    // 12 bytes per entry, accumulated in size_t so a hostile entry count
    // can neither overflow nor walk past the segment.
    if (static_cast<size_t>(ifd_off) + 2 + 12ull * entries > tiff_len) {
        return 1;
    }
    for (uint16_t i = 0; i < entries; ++i) {
        const uint8_t* e = tiff + ifd_off + 2 + 12ull * i;
        if (rd16(e) != 0x0112) continue;  // Orientation
        if (rd16(e + 2) != 3) continue;   // type must be SHORT
        if (rd32(e + 4) < 1) continue;    // count
        // count == 1: the value sits in the first two bytes of the value
        // field (left-justified, endian-following).
        const uint16_t value = rd16(e + 8);
        return value >= 1 && value <= 8 ? value : 1;
    }
    return 1;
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
    if (raw.size() < 8) {
        return {};
    }
    const bool is_le = (raw[0] == 'I' && raw[1] == 'I' && le16(raw.data() + 2) == 42);
    const bool is_be = (raw[0] == 'M' && raw[1] == 'M' && be16(raw.data() + 2) == 42);
    if (!is_le && !is_be) {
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
    if (tiff.size() < 8) {
        return false;
    }
    uint8_t* const base = tiff.data();
    const size_t tiff_len = tiff.size();
    bool little = false;
    if (base[0] == 'I' && base[1] == 'I') {
        little = true;
    } else if (base[0] == 'M' && base[1] == 'M') {
        little = false;
    } else {
        return false;
    }
    const auto rd16 = [&](const uint8_t* p) {
        return little ? le16(p) : be16(p);
    };
    const auto rd32 = [&](const uint8_t* p) -> uint32_t {
        if (little) {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
        }
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) |
               static_cast<uint32_t>(p[3]);
    };
    if (rd16(base + 2) != 42) {
        return false;
    }
    const uint32_t ifd_off = rd32(base + 4);
    if (static_cast<size_t>(ifd_off) + 2 > tiff_len) {
        return false;
    }
    const uint16_t entries = rd16(base + ifd_off);
    if (static_cast<size_t>(ifd_off) + 2 + 12ull * entries > tiff_len) {
        return false;
    }
    for (uint16_t i = 0; i < entries; ++i) {
        uint8_t* e = base + ifd_off + 2 + 12ull * i;
        if (rd16(e) != 0x0112) continue;  // Orientation
        if (rd16(e + 2) != 3) continue;   // SHORT
        if (rd32(e + 4) < 1) continue;    // count
        const uint16_t cur = rd16(e + 8);
        if (cur == 1) {
            return false;
        }
        if (little) {
            e[8] = 0x01;
            e[9] = 0x00;
        } else {
            e[8] = 0x00;
            e[9] = 0x01;
        }
        return true;
    }
    return false;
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
