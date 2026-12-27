#include "image_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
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

inline void write_le16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

inline void write_le32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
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
    const int width = image.width();
    const int height = image.height();
    const int channels = image.channels();
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{21, "Unsupported channel count for BMP export"});
    }

    const bool has_alpha = (channels == 2 || channels == 4);
    const uint16_t bpp = has_alpha ? 32u : 24u;
    const uint64_t row_bytes_unpadded = static_cast<uint64_t>(width) * (bpp / 8u);
    const uint64_t row_stride = (row_bytes_unpadded + 3u) & ~uint64_t{3u};
    const uint64_t pixel_data_size = row_stride * static_cast<uint64_t>(height);

    // 24-bit uses standard 40-byte BITMAPINFOHEADER; 32-bit RGBA uses 108-byte
    // BITMAPV4HEADER + BI_BITFIELDS so viewers reliably preserve alpha.
    const uint32_t dib_size = has_alpha ? 108u : 40u;
    const uint32_t pixel_offset = 14u + dib_size;
    const uint64_t file_size = static_cast<uint64_t>(pixel_offset) + pixel_data_size;
    if (file_size > std::numeric_limits<uint32_t>::max()) {
        return std::unexpected(ImageError{21, "BMP output exceeds 4 GiB file size limit"});
    }

    std::vector<uint8_t> out;
    try {
        out.reserve(static_cast<size_t>(file_size));
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{21, "Out of memory encoding BMP"});
    }

    // BITMAPFILEHEADER (14 bytes)
    out.push_back('B');
    out.push_back('M');
    write_le32(out, static_cast<uint32_t>(file_size));
    write_le16(out, 0);
    write_le16(out, 0);
    write_le32(out, pixel_offset);

    // DIB header
    write_le32(out, dib_size);
    write_le32(out, static_cast<uint32_t>(width));
    write_le32(out, static_cast<uint32_t>(height));  // positive = bottom-up
    write_le16(out, 1);                              // planes
    write_le16(out, bpp);
    write_le32(out, has_alpha ? kBmpCompressionBitfields : kBmpCompressionRgb);
    write_le32(out, static_cast<uint32_t>(pixel_data_size));
    write_le32(out, 2835u);  // 72 DPI
    write_le32(out, 2835u);
    write_le32(out, 0);      // biClrUsed
    write_le32(out, 0);      // biClrImportant

    if (has_alpha) {
        // BITMAPV4HEADER extension (68 bytes): RGBA masks + sRGB color space.
        write_le32(out, 0x00FF0000u);  // bV4RedMask
        write_le32(out, 0x0000FF00u);  // bV4GreenMask
        write_le32(out, 0x000000FFu);  // bV4BlueMask
        write_le32(out, 0xFF000000u);  // bV4AlphaMask
        write_le32(out, 0x73524742u);  // LCS_sRGB ("sRGB")
        // CIEXYZTRIPLE endpoints (36 bytes) + RGB gamma (12 bytes) = 48 zero bytes.
        out.insert(out.end(), 48u, 0u);
    }

    // Pixel data (bottom-up rows, 4-byte aligned). No trailing XMP bytes:
    // strict BMP viewers reject extra data past pixel_offset + pixel_data_size.
    const size_t pad_bytes = static_cast<size_t>(row_stride - row_bytes_unpadded);
    const size_t src_row_bytes = static_cast<size_t>(width) * static_cast<size_t>(channels);
    const uint8_t* src_base = image.data();

    for (int y = height - 1; y >= 0; --y) {
        const uint8_t* row = src_base + static_cast<size_t>(y) * src_row_bytes;
        if (channels == 3) {
            for (int x = 0; x < width; ++x) {
                const uint8_t* p = row + static_cast<size_t>(x) * 3u;
                out.push_back(p[2]);
                out.push_back(p[1]);
                out.push_back(p[0]);
            }
        } else if (channels == 4) {
            for (int x = 0; x < width; ++x) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4u;
                out.push_back(p[2]);
                out.push_back(p[1]);
                out.push_back(p[0]);
                out.push_back(p[3]);
            }
        } else if (channels == 1) {
            for (int x = 0; x < width; ++x) {
                const uint8_t v = row[static_cast<size_t>(x)];
                out.push_back(v);
                out.push_back(v);
                out.push_back(v);
            }
        } else {
            // 2-channel Gray + Alpha -> 32-bit BGRA
            for (int x = 0; x < width; ++x) {
                const uint8_t* p = row + static_cast<size_t>(x) * 2u;
                out.push_back(p[0]);
                out.push_back(p[0]);
                out.push_back(p[0]);
                out.push_back(p[1]);
            }
        }
        for (size_t p = 0; p < pad_bytes; ++p) {
            out.push_back(0u);
        }
    }

    return out;
}

}  // namespace upix::detail
