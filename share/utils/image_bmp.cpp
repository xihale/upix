#include "image_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <vector>
#include <expected>

namespace upix::detail {

namespace {

constexpr uint32_t kBmpCompressionRgb = 0;
constexpr uint32_t kBmpCompressionBitfields = 3;
constexpr uint32_t kBmpCompressionAlphaBitfields = 6;

inline auto read_le16(const uint8_t* p) noexcept -> uint16_t {
    return static_cast<uint16_t>(static_cast<unsigned>(p[0]) |
                                 (static_cast<unsigned>(p[1]) << 8));
}

inline auto read_le32(const uint8_t* p) noexcept -> uint32_t {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline auto read_le32_signed(const uint8_t* p) noexcept -> int32_t {
    const uint32_t u = read_le32(p);
    int32_t s = 0;
    std::memcpy(&s, &u, sizeof(s));
    return s;
}

inline void put_le16(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void put_le32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline auto file_seek64(std::FILE* fp, int64_t offset, int whence) noexcept -> int {
#ifdef _WIN32
    return ::_fseeki64(fp, offset, whence);
#else
    return ::fseeko(fp, static_cast<off_t>(offset), whence);
#endif
}

struct BmpLayout {
    int width = 0;
    int height = 0;
    int channels = 0;
    bool has_alpha = false;
    uint16_t bpp = 24;
    uint64_t row_bytes_unpadded = 0;
    uint64_t row_stride = 0;
    size_t pad_bytes = 0;
    uint64_t pixel_data_size = 0;
    uint32_t dib_size = 40;
    uint32_t pixel_offset = 54;
    uint64_t file_size = 0;
};

auto compute_bmp_layout(int width, int height, int channels) -> std::expected<BmpLayout, ImageError> {
    if (width <= 0 || height <= 0) {
        return std::unexpected(ImageError{20, "Cannot save invalid image as BMP"});
    }
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{21, "Unsupported channel count for BMP export"});
    }

    BmpLayout layout;
    layout.width = width;
    layout.height = height;
    layout.channels = channels;
    layout.has_alpha = (channels == 2 || channels == 4);
    layout.bpp = layout.has_alpha ? 32u : 24u;
    layout.row_bytes_unpadded = static_cast<uint64_t>(width) * (layout.bpp / 8u);
    layout.row_stride = (layout.row_bytes_unpadded + 3u) & ~uint64_t{3u};
    layout.pad_bytes = static_cast<size_t>(layout.row_stride - layout.row_bytes_unpadded);
    layout.pixel_data_size = layout.row_stride * static_cast<uint64_t>(height);

    // 24-bit uses standard 40-byte BITMAPINFOHEADER; 32-bit RGBA uses 108-byte
    // BITMAPV4HEADER + BI_BITFIELDS so viewers reliably preserve alpha.
    layout.dib_size = layout.has_alpha ? 108u : 40u;
    layout.pixel_offset = 14u + layout.dib_size;
    layout.file_size = static_cast<uint64_t>(layout.pixel_offset) + layout.pixel_data_size;
    if (layout.file_size > std::numeric_limits<uint32_t>::max()) {
        return std::unexpected(ImageError{21, "BMP output exceeds 4 GiB file size limit"});
    }
    return layout;
}

void write_bmp_header(uint8_t* dst, const BmpLayout& layout) noexcept {
    std::memset(dst, 0, layout.pixel_offset);
    // BITMAPFILEHEADER (14 bytes)
    dst[0] = 'B';
    dst[1] = 'M';
    put_le32(dst + 2, static_cast<uint32_t>(layout.file_size));
    put_le16(dst + 6, 0u);
    put_le16(dst + 8, 0u);
    put_le32(dst + 10, layout.pixel_offset);

    // DIB header
    put_le32(dst + 14, layout.dib_size);
    put_le32(dst + 18, static_cast<uint32_t>(layout.width));
    put_le32(dst + 22, static_cast<uint32_t>(layout.height));  // positive = bottom-up
    put_le16(dst + 26, 1u);                                    // planes
    put_le16(dst + 28, layout.bpp);
    put_le32(dst + 30, layout.has_alpha ? kBmpCompressionBitfields : kBmpCompressionRgb);
    put_le32(dst + 34, static_cast<uint32_t>(layout.pixel_data_size));
    put_le32(dst + 38, 2835u);  // 72 DPI
    put_le32(dst + 42, 2835u);
    put_le32(dst + 46, 0u);     // biClrUsed
    put_le32(dst + 50, 0u);     // biClrImportant

    if (layout.has_alpha) {
        // BITMAPV4HEADER extension (68 bytes): RGBA masks + sRGB color space.
        // Remaining 48 bytes (CIEXYZTRIPLE endpoints + RGB gamma) stay zeroed.
        put_le32(dst + 54, 0x00FF0000u);  // bV4RedMask
        put_le32(dst + 58, 0x0000FF00u);  // bV4GreenMask
        put_le32(dst + 62, 0x000000FFu);  // bV4BlueMask
        put_le32(dst + 66, 0xFF000000u);  // bV4AlphaMask
        put_le32(dst + 70, 0x73524742u);  // LCS_sRGB ("sRGB")
    }
}

void convert_bmp_row_u8(const uint8_t* src, uint8_t* dst, int width, int channels,
                        size_t pad_bytes) noexcept {
    if (channels == 3) {
        for (int x = 0; x < width; ++x) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            src += 3;
            dst += 3;
        }
    } else if (channels == 4) {
        for (int x = 0; x < width; ++x) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = src[3];
            src += 4;
            dst += 4;
        }
    } else if (channels == 1) {
        for (int x = 0; x < width; ++x) {
            const uint8_t v = src[x];
            dst[0] = v;
            dst[1] = v;
            dst[2] = v;
            dst += 3;
        }
    } else {
        // 2-channel Gray + Alpha -> 32-bit BGRA
        for (int x = 0; x < width; ++x) {
            const uint8_t v = src[0];
            dst[0] = v;
            dst[1] = v;
            dst[2] = v;
            dst[3] = src[1];
            src += 2;
            dst += 4;
        }
    }
    for (size_t p = 0; p < pad_bytes; ++p) {
        dst[p] = 0u;
    }
}

void convert_bmp_row_u16(const uint16_t* src, uint8_t* dst, int width, int channels,
                         size_t pad_bytes) noexcept {
    if (channels == 3) {
        for (int x = 0; x < width; ++x) {
            dst[0] = Image::downconvert_u16_to_u8(src[2]);
            dst[1] = Image::downconvert_u16_to_u8(src[1]);
            dst[2] = Image::downconvert_u16_to_u8(src[0]);
            src += 3;
            dst += 3;
        }
    } else if (channels == 4) {
        for (int x = 0; x < width; ++x) {
            dst[0] = Image::downconvert_u16_to_u8(src[2]);
            dst[1] = Image::downconvert_u16_to_u8(src[1]);
            dst[2] = Image::downconvert_u16_to_u8(src[0]);
            dst[3] = Image::downconvert_u16_to_u8(src[3]);
            src += 4;
            dst += 4;
        }
    } else if (channels == 1) {
        for (int x = 0; x < width; ++x) {
            const uint8_t v = Image::downconvert_u16_to_u8(src[x]);
            dst[0] = v;
            dst[1] = v;
            dst[2] = v;
            dst += 3;
        }
    } else {
        // 2-channel Gray + Alpha -> 32-bit BGRA
        for (int x = 0; x < width; ++x) {
            const uint8_t v = Image::downconvert_u16_to_u8(src[0]);
            dst[0] = v;
            dst[1] = v;
            dst[2] = v;
            dst[3] = Image::downconvert_u16_to_u8(src[1]);
            src += 2;
            dst += 4;
        }
    }
    for (size_t p = 0; p < pad_bytes; ++p) {
        dst[p] = 0u;
    }
}

struct BitfieldChannel {
    uint32_t mask = 0;
    unsigned shift = 0;
    uint32_t max_val = 0;

    static auto from_mask(uint32_t m) noexcept -> BitfieldChannel {
        BitfieldChannel ch;
        ch.mask = m;
        if (m == 0) {
            return ch;
        }
        unsigned s = 0;
        while (((m >> s) & 1u) == 0u && s < 32u) {
            ++s;
        }
        ch.shift = s;
        ch.max_val = m >> s;
        return ch;
    }

    auto extract(uint32_t pixel) const noexcept -> uint8_t {
        if (max_val == 0) {
            return 0;
        }
        const uint32_t v = (pixel & mask) >> shift;
        if (max_val == 255u) {
            return static_cast<uint8_t>(v);
        }
        return static_cast<uint8_t>((static_cast<uint64_t>(v) * 255u + (max_val / 2u)) / max_val);
    }
};

auto check_bmp_allocation(int width, int height, int channels) -> std::expected<void, ImageError> {
    if (width <= 0 || height <= 0 || width > kMaxImageDimension || height > kMaxImageDimension) {
        return std::unexpected(ImageError{12, "BMP dimensions out of supported range"});
    }
    const uint64_t total_bytes =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * static_cast<uint64_t>(channels);
    if (total_bytes == 0 || total_bytes > kMaxDecodedImageBytes) {
        return std::unexpected(ImageError{12, "BMP decoded image exceeds memory safety limit"});
    }
    return {};
}

}  // namespace

auto load_bmp(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError> {
    // 14-byte BITMAPFILEHEADER + at least 12-byte BITMAPCOREHEADER.
    if (buffer.size() < 26 || buffer[0] != 'B' || buffer[1] != 'M') {
        return std::unexpected(ImageError{10, "Invalid BMP signature or truncated header"});
    }

    const uint32_t pixel_offset = read_le32(buffer.data() + 10);
    const uint32_t dib_size = read_le32(buffer.data() + 14);
    if (dib_size < 12 || static_cast<uint64_t>(14u) + dib_size > buffer.size()) {
        return std::unexpected(ImageError{10, "Unsupported or truncated BMP DIB header"});
    }

    int32_t width = 0;
    int32_t height = 0;
    bool top_down = false;
    uint16_t planes = 0;
    uint16_t bit_count = 0;
    uint32_t compression = kBmpCompressionRgb;
    uint32_t clr_used = 0;
    uint32_t mask_r = 0;
    uint32_t mask_g = 0;
    uint32_t mask_b = 0;
    uint32_t mask_a = 0;
    bool has_masks = false;

    if (dib_size == 12) {
        // BITMAPCOREHEADER
        width = static_cast<int32_t>(read_le16(buffer.data() + 18));
        height = static_cast<int32_t>(read_le16(buffer.data() + 20));
        planes = read_le16(buffer.data() + 22);
        bit_count = read_le16(buffer.data() + 24);
    } else if (dib_size >= 40) {
        // BITMAPINFOHEADER / V2 / V3 / V4 / V5
        width = read_le32_signed(buffer.data() + 18);
        const int32_t raw_height = read_le32_signed(buffer.data() + 22);
        if (raw_height == std::numeric_limits<int32_t>::min()) {
            return std::unexpected(ImageError{12, "Invalid BMP height"});
        }
        top_down = (raw_height < 0);
        height = top_down ? -raw_height : raw_height;
        planes = read_le16(buffer.data() + 26);
        bit_count = read_le16(buffer.data() + 28);
        compression = read_le32(buffer.data() + 30);
        clr_used = read_le32(buffer.data() + 46);

        if (compression == kBmpCompressionBitfields ||
            compression == kBmpCompressionAlphaBitfields) {
            const size_t mask_off = 14u + 40u;
            const size_t need_bytes = (compression == kBmpCompressionAlphaBitfields || dib_size >= 56)
                                          ? 16u
                                          : 12u;
            if (mask_off + need_bytes > buffer.size()) {
                return std::unexpected(ImageError{10, "Truncated BMP bitfield masks"});
            }
            mask_r = read_le32(buffer.data() + mask_off + 0);
            mask_g = read_le32(buffer.data() + mask_off + 4);
            mask_b = read_le32(buffer.data() + mask_off + 8);
            if (need_bytes == 16u) {
                mask_a = read_le32(buffer.data() + mask_off + 12);
            }
            has_masks = true;
        } else if (dib_size >= 108 && compression == kBmpCompressionRgb) {
            // BITMAPV4HEADER/V5HEADER may carry RGBA masks alongside BI_RGB.
            mask_r = read_le32(buffer.data() + 54);
            mask_g = read_le32(buffer.data() + 58);
            mask_b = read_le32(buffer.data() + 62);
            mask_a = read_le32(buffer.data() + 66);
        }
    } else {
        return std::unexpected(ImageError{10, "Unsupported BMP DIB header size"});
    }

    if (planes != 1) {
        return std::unexpected(ImageError{10, "Unsupported BMP plane count"});
    }
    if (width <= 0 || height <= 0) {
        return std::unexpected(ImageError{12, "Invalid BMP dimensions"});
    }

    const bool valid_compression =
        (compression == kBmpCompressionRgb) ||
        ((compression == kBmpCompressionBitfields ||
          compression == kBmpCompressionAlphaBitfields) &&
         (bit_count == 16 || bit_count == 32));
    if (!valid_compression) {
        return std::unexpected(ImageError{11, "Unsupported BMP compression method"});
    }

    if (bit_count != 1 && bit_count != 4 && bit_count != 8 &&
        bit_count != 16 && bit_count != 24 && bit_count != 32) {
        return std::unexpected(ImageError{11, "Unsupported BMP bit depth"});
    }

    const int out_channels =
        (bit_count == 32 && (compression == kBmpCompressionRgb || mask_a != 0)) ||
                (bit_count == 16 && mask_a != 0)
            ? 4
            : 3;
    if (auto ok = check_bmp_allocation(width, height, out_channels); !ok.has_value()) {
        return std::unexpected(ok.error());
    }

    // Validate row stride and pixel array bounds using 64-bit arithmetic.
    const uint64_t bits_per_row = static_cast<uint64_t>(width) * static_cast<uint64_t>(bit_count);
    const uint64_t row_stride = ((bits_per_row + 31u) / 32u) * 4u;
    const uint64_t pixel_bytes = row_stride * static_cast<uint64_t>(height);
    if (pixel_offset < 14u + dib_size ||
        static_cast<uint64_t>(pixel_offset) > buffer.size() ||
        pixel_bytes > buffer.size() - static_cast<uint64_t>(pixel_offset)) {
        return std::unexpected(ImageError{10, "Truncated BMP pixel data"});
    }

    // Parse color palette for indexed formats (1, 4, 8 bpp).
    std::vector<std::array<uint8_t, 3>> palette;
    if (bit_count <= 8) {
        const size_t entry_size = (dib_size == 12) ? 3u : 4u;
        const size_t pal_offset = 14u + static_cast<size_t>(dib_size);
        const uint32_t max_entries = 1u << bit_count;
        const uint32_t desired = (clr_used > 0 && clr_used <= max_entries) ? clr_used : max_entries;
        const size_t avail_bytes = (pixel_offset > pal_offset) ? (pixel_offset - pal_offset) : 0u;
        const size_t avail_entries = avail_bytes / entry_size;
        const size_t count = std::min<size_t>(desired, avail_entries);
        if (count == 0) {
            return std::unexpected(ImageError{10, "Missing BMP color palette"});
        }
        palette.resize(max_entries, {0, 0, 0});
        for (size_t i = 0; i < count; ++i) {
            const uint8_t* e = buffer.data() + pal_offset + i * entry_size;
            palette[i] = {e[2], e[1], e[0]};  // BGR -> RGB
        }
    }

    // Prepare bitfield extractors for 16-bit and BI_BITFIELDS 32-bit.
    BitfieldChannel ch_r;
    BitfieldChannel ch_g;
    BitfieldChannel ch_b;
    BitfieldChannel ch_a;
    if (has_masks) {
        ch_r = BitfieldChannel::from_mask(mask_r);
        ch_g = BitfieldChannel::from_mask(mask_g);
        ch_b = BitfieldChannel::from_mask(mask_b);
        ch_a = BitfieldChannel::from_mask(mask_a);
        if (ch_r.max_val == 0 && ch_g.max_val == 0 && ch_b.max_val == 0) {
            return std::unexpected(ImageError{10, "Invalid zero BMP bitfield masks"});
        }
    } else if (bit_count == 16) {
        // Default BI_RGB 16-bit is 5-5-5.
        ch_r = BitfieldChannel::from_mask(0x7C00u);
        ch_g = BitfieldChannel::from_mask(0x03E0u);
        ch_b = BitfieldChannel::from_mask(0x001Fu);
    }

    Image img;
    try {
        img = Image(width, height, out_channels);
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{13, "Out of memory decoding BMP"});
    }

    const uint8_t* src_base = buffer.data() + pixel_offset;
    uint8_t* dst_base = img.data();
    const size_t dst_row_bytes = static_cast<size_t>(width) * static_cast<size_t>(out_channels);
    bool any_nonzero_alpha = false;

    for (int y = 0; y < height; ++y) {
        const int src_y = top_down ? y : (height - 1 - y);
        const uint8_t* src_row = src_base + static_cast<size_t>(src_y) * static_cast<size_t>(row_stride);
        uint8_t* dst_row = dst_base + static_cast<size_t>(y) * dst_row_bytes;

        switch (bit_count) {
            case 1:
                for (int x = 0; x < width; ++x) {
                    const uint8_t byte = src_row[static_cast<size_t>(x) >> 3];
                    const uint8_t idx = static_cast<uint8_t>((byte >> (7 - (x & 7))) & 1u);
                    const auto& rgb = palette[idx];
                    uint8_t* d = dst_row + static_cast<size_t>(x) * 3u;
                    d[0] = rgb[0];
                    d[1] = rgb[1];
                    d[2] = rgb[2];
                }
                break;

            case 4:
                for (int x = 0; x < width; ++x) {
                    const uint8_t byte = src_row[static_cast<size_t>(x) >> 1];
                    const uint8_t idx = (x & 1) ? static_cast<uint8_t>(byte & 0x0Fu)
                                                : static_cast<uint8_t>((byte >> 4) & 0x0Fu);
                    const auto& rgb = palette[idx];
                    uint8_t* d = dst_row + static_cast<size_t>(x) * 3u;
                    d[0] = rgb[0];
                    d[1] = rgb[1];
                    d[2] = rgb[2];
                }
                break;

            case 8:
                for (int x = 0; x < width; ++x) {
                    const auto& rgb = palette[src_row[static_cast<size_t>(x)]];
                    uint8_t* d = dst_row + static_cast<size_t>(x) * 3u;
                    d[0] = rgb[0];
                    d[1] = rgb[1];
                    d[2] = rgb[2];
                }
                break;

            case 16:
                for (int x = 0; x < width; ++x) {
                    const uint32_t px = read_le16(src_row + static_cast<size_t>(x) * 2u);
                    uint8_t* d = dst_row + static_cast<size_t>(x) * static_cast<size_t>(out_channels);
                    d[0] = ch_r.extract(px);
                    d[1] = ch_g.extract(px);
                    d[2] = ch_b.extract(px);
                    if (out_channels == 4) {
                        d[3] = ch_a.extract(px);
                    }
                }
                break;

            case 24:
                for (int x = 0; x < width; ++x) {
                    const uint8_t* s = src_row + static_cast<size_t>(x) * 3u;
                    uint8_t* d = dst_row + static_cast<size_t>(x) * 3u;
                    d[0] = s[2];
                    d[1] = s[1];
                    d[2] = s[0];
                }
                break;

            case 32:
                if (has_masks) {
                    for (int x = 0; x < width; ++x) {
                        const uint32_t px = read_le32(src_row + static_cast<size_t>(x) * 4u);
                        uint8_t* d = dst_row + static_cast<size_t>(x) * static_cast<size_t>(out_channels);
                        d[0] = ch_r.extract(px);
                        d[1] = ch_g.extract(px);
                        d[2] = ch_b.extract(px);
                        if (out_channels == 4) {
                            d[3] = ch_a.extract(px);
                        }
                    }
                } else {
                    for (int x = 0; x < width; ++x) {
                        const uint8_t* s = src_row + static_cast<size_t>(x) * 4u;
                        uint8_t* d = dst_row + static_cast<size_t>(x) * 4u;
                        d[0] = s[2];
                        d[1] = s[1];
                        d[2] = s[0];
                        d[3] = s[3];
                        if (s[3] != 0) {
                            any_nonzero_alpha = true;
                        }
                    }
                }
                break;
        }
    }

    // Classic 32-bit BI_RGB BMPs without explicit alpha masks often store 0 in
    // the unused 4th byte (XRGB). Compact to opaque 3-channel RGB when every
    // alpha byte is zero and no explicit alpha mask was declared.
    if (bit_count == 32 && !has_masks && mask_a == 0 && !any_nonzero_alpha) {
        Image rgb(width, height, 3);
        const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
        const uint8_t* s = img.data();
        uint8_t* d = rgb.data();
        for (size_t i = 0; i < pixels; ++i) {
            d[i * 3u + 0u] = s[i * 4u + 0u];
            d[i * 3u + 1u] = s[i * 4u + 1u];
            d[i * 3u + 2u] = s[i * 4u + 2u];
        }
        return rgb;
    }

    return img;
}

auto save_bmp_to_memory(const Image& image) -> std::expected<std::vector<uint8_t>, ImageError> {
    if (!image.valid()) {
        return std::unexpected(ImageError{20, "Cannot save invalid image as BMP"});
    }
    auto layout_res = compute_bmp_layout(image.width(), image.height(), image.channels());
    if (!layout_res.has_value()) {
        return std::unexpected(layout_res.error());
    }
    const BmpLayout& layout = *layout_res;

    std::vector<uint8_t> out;
    try {
        out.resize(static_cast<size_t>(layout.file_size));
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{21, "Out of memory encoding BMP"});
    }

    write_bmp_header(out.data(), layout);

    // Pixel data (bottom-up rows, 4-byte aligned). No trailing XMP bytes:
    // strict BMP viewers reject extra data past pixel_offset + pixel_data_size.
    const size_t src_row_samples =
        static_cast<size_t>(layout.width) * static_cast<size_t>(layout.channels);
    const size_t dst_row_stride = static_cast<size_t>(layout.row_stride);
    uint8_t* dst_base = out.data() + layout.pixel_offset;

    if (image.is_16bit()) {
        const uint16_t* src_base = image.data16();
        for (int y = layout.height - 1; y >= 0; --y) {
            const uint16_t* src_row = src_base + static_cast<size_t>(y) * src_row_samples;
            uint8_t* dst_row = dst_base + static_cast<size_t>(layout.height - 1 - y) * dst_row_stride;
            convert_bmp_row_u16(src_row, dst_row, layout.width, layout.channels, layout.pad_bytes);
        }
    } else {
        const uint8_t* src_base = image.data();
        for (int y = layout.height - 1; y >= 0; --y) {
            const uint8_t* src_row = src_base + static_cast<size_t>(y) * src_row_samples;
            uint8_t* dst_row = dst_base + static_cast<size_t>(layout.height - 1 - y) * dst_row_stride;
            convert_bmp_row_u8(src_row, dst_row, layout.width, layout.channels, layout.pad_bytes);
        }
    }

    return out;
}

auto save_bmp_streaming(const Image& image, const std::filesystem::path& path) -> std::expected<void, ImageError> {
    if (!image.valid()) {
        return std::unexpected(ImageError{20, "Cannot save invalid image as BMP"});
    }
    auto layout_res = compute_bmp_layout(image.width(), image.height(), image.channels());
    if (!layout_res.has_value()) {
        return std::unexpected(layout_res.error());
    }
    const BmpLayout& layout = *layout_res;

    std::vector<uint8_t> row_buf;
    try {
        row_buf.resize(static_cast<size_t>(layout.row_stride));
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{21, "Out of memory encoding BMP"});
    }

    const std::filesystem::path tmp_path = detail::staging_path_for(path);
    std::FILE* file = std::fopen(tmp_path.string().c_str(), "wb");
    if (file == nullptr) {
        return std::unexpected(ImageError{3, "Cannot open staged file for writing: " + tmp_path.string()});
    }
    std::setvbuf(file, nullptr, _IOFBF, 256 * 1024);

    std::array<uint8_t, 122> header{};
    write_bmp_header(header.data(), layout);
    if (std::fwrite(header.data(), 1, layout.pixel_offset, file) != layout.pixel_offset) {
        std::fclose(file);
        detail::discard_staged_file(tmp_path);
        return std::unexpected(ImageError{4, "Failed to write BMP header: " + path.string()});
    }

    const size_t src_row_samples =
        static_cast<size_t>(layout.width) * static_cast<size_t>(layout.channels);
    const size_t dst_row_stride = static_cast<size_t>(layout.row_stride);

    for (int y = layout.height - 1; y >= 0; --y) {
        if (image.is_16bit()) {
            const uint16_t* src_row = image.data16() + static_cast<size_t>(y) * src_row_samples;
            convert_bmp_row_u16(src_row, row_buf.data(), layout.width, layout.channels, layout.pad_bytes);
        } else {
            const uint8_t* src_row = image.data() + static_cast<size_t>(y) * src_row_samples;
            convert_bmp_row_u8(src_row, row_buf.data(), layout.width, layout.channels, layout.pad_bytes);
        }
        if (std::fwrite(row_buf.data(), 1, dst_row_stride, file) != dst_row_stride) {
            std::fclose(file);
            detail::discard_staged_file(tmp_path);
            return std::unexpected(ImageError{4, "Failed to write file: " + path.string()});
        }
    }

    if (!detail::close_file_checked(file)) {
        detail::discard_staged_file(tmp_path);
        return std::unexpected(ImageError{4, "Failed to write file: " + path.string()});
    }

    auto published = detail::publish_staged_file(tmp_path, path);
    if (!published.has_value()) {
        detail::discard_staged_file(tmp_path);
        return std::unexpected(published.error());
    }
    return {};
}

struct StreamingBmpWriter::Impl {
    std::filesystem::path final_path;
    std::filesystem::path tmp_path;
    std::FILE* file = nullptr;
    BmpLayout layout;
    int next_y = 0;
    bool poisoned = false;
    bool finished = false;
    bool published = false;
    ImageError error{0, ""};
    std::vector<uint8_t> band_buf;

    void close_unconditional() noexcept {
        if (file != nullptr) {
            std::fclose(file);
            file = nullptr;
        }
    }
};

auto StreamingBmpWriter::open(const std::filesystem::path& final_path, int width, int height, int channels)
    -> std::expected<std::unique_ptr<StreamingBmpWriter>, ImageError> {
    auto layout_res = compute_bmp_layout(width, height, channels);
    if (!layout_res.has_value()) {
        return std::unexpected(layout_res.error());
    }

    std::unique_ptr<StreamingBmpWriter> writer(new StreamingBmpWriter());
    writer->impl_ = std::make_unique<Impl>();
    Impl& impl = *writer->impl_;
    impl.final_path = final_path;
    impl.tmp_path = detail::staging_path_for(final_path);
    impl.layout = *layout_res;

    impl.file = std::fopen(impl.tmp_path.string().c_str(), "wb");
    if (impl.file == nullptr) {
        return std::unexpected(ImageError{3, "Cannot open staged file for writing: " + impl.tmp_path.string()});
    }
    std::setvbuf(impl.file, nullptr, _IOFBF, 256 * 1024);

    std::array<uint8_t, 122> header{};
    write_bmp_header(header.data(), impl.layout);
    if (std::fwrite(header.data(), 1, impl.layout.pixel_offset, impl.file) != impl.layout.pixel_offset) {
        impl.close_unconditional();
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(ImageError{4, "Failed to write BMP header: " + final_path.string()});
    }

    return writer;
}

StreamingBmpWriter::~StreamingBmpWriter() {
    if (!impl_) {
        return;
    }
    impl_->close_unconditional();
    if (!impl_->published) {
        detail::discard_staged_file(impl_->tmp_path);
    }
}

void StreamingBmpWriter::fail(int code, const std::string& message) noexcept {
    if (!impl_) {
        return;
    }
    detail::record_first_error(impl_->poisoned, impl_->error, code, message);
}

void StreamingBmpWriter::write_rows(int y0, int rows, const uint8_t* data) noexcept {
    if (!impl_ || rows <= 0) {
        return;
    }
    Impl& impl = *impl_;
    if (impl.poisoned || impl.finished) {
        return;
    }
    if (auto err = detail::validate_streaming_row_band(y0, rows, data, impl.next_y, impl.layout.height)) {
        detail::record_first_error(impl.poisoned, impl.error, err->code, err->message);
        return;
    }

    const size_t dst_row_stride = static_cast<size_t>(impl.layout.row_stride);
    const size_t band_bytes = static_cast<size_t>(rows) * dst_row_stride;
    try {
        impl.band_buf.resize(band_bytes);
    } catch (...) {
        detail::record_first_error(impl.poisoned, impl.error, 5, "Out of memory buffering streaming BMP band");
        return;
    }

    const size_t src_row_bytes =
        static_cast<size_t>(impl.layout.width) * static_cast<size_t>(impl.layout.channels);
    for (int i = 0; i < rows; ++i) {
        const uint8_t* src_row = data + static_cast<size_t>(rows - 1 - i) * src_row_bytes;
        uint8_t* dst_row = impl.band_buf.data() + static_cast<size_t>(i) * dst_row_stride;
        convert_bmp_row_u8(src_row, dst_row, impl.layout.width, impl.layout.channels, impl.layout.pad_bytes);
    }

    const uint64_t file_offset =
        static_cast<uint64_t>(impl.layout.pixel_offset) +
        static_cast<uint64_t>(impl.layout.height - y0 - rows) * impl.layout.row_stride;
    if (file_seek64(impl.file, static_cast<int64_t>(file_offset), SEEK_SET) != 0 ||
        std::fwrite(impl.band_buf.data(), 1, band_bytes, impl.file) != band_bytes) {
        detail::record_first_error(impl.poisoned, impl.error, 4,
                                   "Failed to write file: " + impl.final_path.string());
        return;
    }

    impl.next_y = y0 + rows;
}

auto StreamingBmpWriter::finish() -> std::expected<void, ImageError> {
    if (!impl_) {
        return std::unexpected(ImageError{4, "streaming encoder not initialized"});
    }
    Impl& impl = *impl_;
    if (impl.finished) {
        return std::unexpected(ImageError{4, "streaming encoder finished twice"});
    }
    impl.finished = true;

    if (impl.poisoned) {
        impl.close_unconditional();
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(impl.error);
    }
    if (impl.next_y != impl.layout.height) {
        impl.close_unconditional();
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(ImageError{3,
            "streaming encoder feed incomplete: covered " +
            std::to_string(impl.next_y) + " of " + std::to_string(impl.layout.height) + " rows"});
    }
    if (!detail::close_file_checked(impl.file)) {
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(ImageError{4, "Failed to write file: " + impl.final_path.string()});
    }

    auto published = detail::publish_staged_file(impl.tmp_path, impl.final_path);
    if (!published.has_value()) {
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(published.error());
    }
    impl.published = true;
    return {};
}

}  // namespace upix::detail
