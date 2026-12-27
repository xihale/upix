#include "image.hpp"
#include "image_avif.hpp"
#include "logger.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>
#include <expected>

namespace upix {

// ── Channel planar conversion (shared: CLI inputs + coordinator tasks) ──────
auto Image::probe_header_dimensions(const uint8_t* data, size_t size)
    -> std::optional<std::pair<int, int>> {
    if (data == nullptr || size < 10) {
        return std::nullopt;
    }

    const auto be32 = [](const uint8_t* p) -> uint32_t {
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) |
               static_cast<uint32_t>(p[3]);
    };
    const auto le16 = [](const uint8_t* p) -> uint16_t {
        return static_cast<uint16_t>(static_cast<unsigned>(p[0]) |
                                     (static_cast<unsigned>(p[1]) << 8));
    };
    const auto le32 = [](const uint8_t* p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    };
    const auto be16 = [](const uint8_t* p) -> uint16_t {
        return static_cast<uint16_t>((static_cast<unsigned>(p[0]) << 8) |
                                     static_cast<unsigned>(p[1]));
    };

    // GIF87a / GIF89a logical screen descriptor
    if (size >= 10 &&
        (std::memcmp(data, "GIF87a", 6) == 0 || std::memcmp(data, "GIF89a", 6) == 0)) {
        const int w = static_cast<int>(le16(data + 6));
        const int h = static_cast<int>(le16(data + 8));
        if (w > 0 && h > 0) {
            return std::pair<int, int>{w, h};
        }
        return std::nullopt;
    }

    // PNG IHDR
    static constexpr std::array<uint8_t, 8> kPngSig = {
        0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (size >= 24 && std::memcmp(data, kPngSig.data(), 8) == 0) {
        const uint32_t w = be32(data + 16);
        const uint32_t h = be32(data + 20);
        if (w > 0 && h > 0 &&
            w <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
            h <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
            return std::pair<int, int>{static_cast<int>(w), static_cast<int>(h)};
        }
        return std::nullopt;
    }

    // WebP RIFF (VP8 / VP8L / VP8X)
    if (size >= 25 && std::memcmp(data, "RIFF", 4) == 0 &&
        std::memcmp(data + 8, "WEBP", 4) == 0) {
        if (size >= 30 && std::memcmp(data + 12, "VP8 ", 4) == 0 &&
            data[23] == 0x9D && data[24] == 0x01 && data[25] == 0x2A) {
            const int w = static_cast<int>(le16(data + 26) & 0x3FFFu);
            const int h = static_cast<int>(le16(data + 28) & 0x3FFFu);
            if (w > 0 && h > 0) return std::pair<int, int>{w, h};
        } else if (std::memcmp(data + 12, "VP8L", 4) == 0 && data[20] == 0x2F) {
            const uint32_t bits = static_cast<uint32_t>(data[21]) |
                                  (static_cast<uint32_t>(data[22]) << 8) |
                                  (static_cast<uint32_t>(data[23]) << 16) |
                                  (static_cast<uint32_t>(data[24]) << 24);
            const int w = static_cast<int>((bits & 0x3FFFu) + 1u);
            const int h = static_cast<int>(((bits >> 14) & 0x3FFFu) + 1u);
            return std::pair<int, int>{w, h};
        } else if (size >= 30 && std::memcmp(data + 12, "VP8X", 4) == 0) {
            const int w = static_cast<int>(
                (static_cast<uint32_t>(data[24]) |
                 (static_cast<uint32_t>(data[25]) << 8) |
                 (static_cast<uint32_t>(data[26]) << 16)) + 1u);
            const int h = static_cast<int>(
                (static_cast<uint32_t>(data[27]) |
                 (static_cast<uint32_t>(data[28]) << 8) |
                 (static_cast<uint32_t>(data[29]) << 16)) + 1u);
            if (w > 0 && h > 0) return std::pair<int, int>{w, h};
        }
        return std::nullopt;
    }

    // JPEG SOF0..SOF15 (safe against seg_len < 2, 0xFF fill, standalone markers)
    if (data[0] == 0xFF && data[1] == 0xD8) {
        size_t pos = 2;
        while (pos < size) {
            if (data[pos] != 0xFF) {
                break;
            }
            size_t m = pos + 1;
            while (m < size && data[m] == 0xFF) {
                ++m;
            }
            if (m >= size) {
                break;
            }
            const uint8_t marker = data[m];
            // Byte-stuffed 0x00 and standalone lengthless markers (TEM, RSTn, SOI).
            if (marker == 0x00 || marker == 0x01 ||
                (marker >= 0xD0 && marker <= 0xD8)) {
                pos = m + 1;
                continue;
            }
            if (marker == 0xD9 || marker == 0xDA) {
                break;  // EOI or SOS
            }
            if (size - m < 3) {
                break;  // truncated length field
            }
            const size_t seg_len = be16(data + m + 1);
            if (seg_len < 2) {
                break;  // malformed length — never seek/advance backwards
            }
            const size_t seg_start = m + 3;
            const size_t payload = seg_len - 2;
            if (payload > size - seg_start) {
                break;  // truncated segment
            }
            const bool is_sof = marker >= 0xC0 && marker <= 0xCF &&
                                marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
            if (is_sof) {
                if (payload < 5) {
                    break;
                }
                const int h = static_cast<int>(be16(data + seg_start + 1));
                const int w = static_cast<int>(be16(data + seg_start + 3));
                if (w > 0 && h > 0) {
                    return std::pair<int, int>{w, h};
                }
                break;
            }
            pos = seg_start + payload;
        }
    }

    // BMP ("BM" signature + BITMAPCOREHEADER or BITMAPINFOHEADER+)
    if (size >= 26 && data[0] == 'B' && data[1] == 'M') {
        const uint32_t dib_size = le32(data + 14);
        if (dib_size == 12) {
            const int w = static_cast<int>(le16(data + 18));
            const int h = static_cast<int>(le16(data + 20));
            if (w > 0 && h > 0) {
                return std::pair<int, int>{w, h};
            }
            return std::nullopt;
        }
        if (dib_size >= 40) {
            int32_t w = 0;
            int32_t h_raw = 0;
            const uint32_t wu = le32(data + 18);
            const uint32_t hu = le32(data + 22);
            std::memcpy(&w, &wu, sizeof(w));
            std::memcpy(&h_raw, &hu, sizeof(h_raw));
            if (w > 0 && h_raw != 0 && h_raw != std::numeric_limits<int32_t>::min()) {
                const int h = static_cast<int>(h_raw < 0 ? -h_raw : h_raw);
                return std::pair<int, int>{static_cast<int>(w), h};
            }
            return std::nullopt;
        }
        return std::nullopt;
    }

    // TIFF (II\x2A\x00 little-endian or MM\x00\x2A big-endian IFD0 width/height)
    if (size >= 8 &&
        ((data[0] == 'I' && data[1] == 'I' && le16(data + 2) == 42u) ||
         (data[0] == 'M' && data[1] == 'M' && be16(data + 2) == 42u))) {
        const bool little = (data[0] == 'I');
        const auto u16 = [&](const uint8_t* p) -> uint16_t {
            return little ? le16(p) : be16(p);
        };
        const auto u32 = [&](const uint8_t* p) -> uint32_t {
            return little ? le32(p) : be32(p);
        };
        const uint32_t ifd_off = u32(data + 4);
        if (ifd_off <= size && size - ifd_off >= 2u) {
            const uint16_t num_entries = u16(data + ifd_off);
            const size_t max_entries = std::min<size_t>(num_entries, 4096u);
            uint32_t w = 0;
            uint32_t h = 0;
            size_t pos = static_cast<size_t>(ifd_off) + 2u;
            for (size_t i = 0; i < max_entries; ++i, pos += 12u) {
                if (pos > size || size - pos < 12u) {
                    break;
                }
                const uint16_t tag = u16(data + pos);
                const uint16_t type = u16(data + pos + 2u);
                const uint32_t count = u32(data + pos + 4u);
                if ((tag == 256u || tag == 257u) && count == 1u) {
                    uint32_t val = 0;
                    if (type == 3u) {  // SHORT
                        val = u16(data + pos + 8u);
                    } else if (type == 4u) {  // LONG
                        val = u32(data + pos + 8u);
                    }
                    if (tag == 256u) w = val;
                    if (tag == 257u) h = val;
                    if (w > 0 && h > 0) {
                        if (w <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
                            h <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                            return std::pair<int, int>{static_cast<int>(w), static_cast<int>(h)};
                        }
                        return std::nullopt;
                    }
                }
            }
        }
    }

    return std::nullopt;
}

namespace {

auto probe_jpeg_stream_dimensions(std::ifstream& f)
    -> std::optional<std::pair<int, int>> {
    f.clear();
    f.seekg(2, std::ios::beg);
    if (!f) {
        return std::nullopt;
    }

    constexpr size_t kMaxSteps = 65536;
    for (size_t step = 0; step < kMaxSteps; ++step) {
        const int prefix = f.get();
        if (prefix == std::char_traits<char>::eof() || prefix != 0xFF) {
            break;
        }
        int m = f.get();
        while (m == 0xFF && step < kMaxSteps) {
            ++step;
            m = f.get();
        }
        if (m == std::char_traits<char>::eof() || m == 0xFF) {
            break;
        }
        const auto marker = static_cast<uint8_t>(m);
        // Byte-stuffed 0x00 and standalone lengthless markers (TEM, RSTn, SOI).
        if (marker == 0x00 || marker == 0x01 ||
            (marker >= 0xD0 && marker <= 0xD8)) {
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) {
            break;  // EOI or SOS
        }
        std::array<uint8_t, 2> len_buf{};
        f.read(reinterpret_cast<char*>(len_buf.data()), 2);
        if (f.gcount() != 2) {
            break;
        }
        const size_t seg_len = (static_cast<size_t>(len_buf[0]) << 8) |
                               static_cast<size_t>(len_buf[1]);
        if (seg_len < 2) {
            break;  // malformed length — never seek backwards
        }
        const size_t payload = seg_len - 2;
        const bool is_sof = marker >= 0xC0 && marker <= 0xCF &&
                            marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (is_sof) {
            if (payload < 5) {
                break;
            }
            std::array<uint8_t, 5> sof_buf{};
            f.read(reinterpret_cast<char*>(sof_buf.data()), 5);
            if (f.gcount() != 5) {
                break;
            }
            const int h = static_cast<int>(
                (static_cast<unsigned>(sof_buf[1]) << 8) |
                static_cast<unsigned>(sof_buf[2]));
            const int w = static_cast<int>(
                (static_cast<unsigned>(sof_buf[3]) << 8) |
                static_cast<unsigned>(sof_buf[4]));
            if (w > 0 && h > 0) {
                return std::pair<int, int>{w, h};
            }
            break;
        }
        f.seekg(static_cast<std::streamoff>(payload), std::ios::cur);
        if (!f) {
            break;
        }
    }
    return std::nullopt;
}

auto probe_tiff_stream_dimensions(std::ifstream& f, bool little, uint32_t ifd_off)
    -> std::optional<std::pair<int, int>> {
    const auto u16 = [&](const uint8_t* p) -> uint16_t {
        return little
                   ? static_cast<uint16_t>(static_cast<unsigned>(p[0]) |
                                           (static_cast<unsigned>(p[1]) << 8))
                   : static_cast<uint16_t>((static_cast<unsigned>(p[0]) << 8) |
                                           static_cast<unsigned>(p[1]));
    };
    const auto u32 = [&](const uint8_t* p) -> uint32_t {
        return little
                   ? (static_cast<uint32_t>(p[0]) |
                      (static_cast<uint32_t>(p[1]) << 8) |
                      (static_cast<uint32_t>(p[2]) << 16) |
                      (static_cast<uint32_t>(p[3]) << 24))
                   : ((static_cast<uint32_t>(p[0]) << 24) |
                      (static_cast<uint32_t>(p[1]) << 16) |
                      (static_cast<uint32_t>(p[2]) << 8) |
                      static_cast<uint32_t>(p[3]));
    };

    f.clear();
    f.seekg(static_cast<std::streamoff>(ifd_off), std::ios::beg);
    if (!f) {
        return std::nullopt;
    }
    std::array<uint8_t, 2> count_buf{};
    f.read(reinterpret_cast<char*>(count_buf.data()), 2);
    if (f.gcount() != 2) {
        return std::nullopt;
    }
    const uint16_t num_entries = u16(count_buf.data());
    const size_t max_entries = std::min<size_t>(num_entries, 4096u);
    std::vector<uint8_t> entries(max_entries * 12u);
    f.read(reinterpret_cast<char*>(entries.data()), static_cast<std::streamsize>(entries.size()));
    const size_t got_entries = static_cast<size_t>(f.gcount()) / 12u;

    uint32_t w = 0;
    uint32_t h = 0;
    for (size_t i = 0; i < got_entries; ++i) {
        const uint8_t* e = entries.data() + i * 12u;
        const uint16_t tag = u16(e);
        const uint16_t type = u16(e + 2u);
        const uint32_t count = u32(e + 4u);
        if ((tag == 256u || tag == 257u) && count == 1u) {
            uint32_t val = 0;
            if (type == 3u) {
                val = u16(e + 8u);
            } else if (type == 4u) {
                val = u32(e + 8u);
            }
            if (tag == 256u) w = val;
            if (tag == 257u) h = val;
            if (w > 0 && h > 0) {
                if (w <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
                    h <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                    return std::pair<int, int>{static_cast<int>(w), static_cast<int>(h)};
                }
                return std::nullopt;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

auto Image::probe_dimensions(const std::filesystem::path& path,
                             bool allow_full_decode)
    -> std::optional<std::pair<int, int>> {
    constexpr size_t kProbeHeaderBytes = 64u * 1024u;
    constexpr size_t kAvifHeaderBytes = 256u * 1024u;

    std::ifstream f(path, std::ios::binary);
    if (f.is_open()) {
        std::vector<uint8_t> head(kProbeHeaderBytes);
        f.read(reinterpret_cast<char*>(head.data()),
               static_cast<std::streamsize>(head.size()));
        const auto got = static_cast<size_t>(f.gcount());
        if (auto dims = probe_header_dimensions(head.data(), got)) {
            return dims;
        }
        // JPEGs with >64 KiB of EXIF/ICC/XMP APPn segments before SOF: seek
        // past non-SOF segments on the already-open stream without decoding.
        if (got == kProbeHeaderBytes && head[0] == 0xFF && head[1] == 0xD8) {
            if (auto dims = probe_jpeg_stream_dimensions(f)) {
                return dims;
            }
        }
        // TIFFs commonly write image data first and place IFD0 at the end of
        // the file (>64 KiB): seek directly to IFD0 on the already-open stream.
        if (got >= 8 &&
            ((head[0] == 'I' && head[1] == 'I' && head[2] == 42 && head[3] == 0) ||
             (head[0] == 'M' && head[1] == 'M' && head[2] == 0 && head[3] == 42))) {
            const bool little = (head[0] == 'I');
            const uint32_t ifd_off = little
                                         ? (static_cast<uint32_t>(head[4]) |
                                            (static_cast<uint32_t>(head[5]) << 8) |
                                            (static_cast<uint32_t>(head[6]) << 16) |
                                            (static_cast<uint32_t>(head[7]) << 24))
                                         : ((static_cast<uint32_t>(head[4]) << 24) |
                                            (static_cast<uint32_t>(head[5]) << 16) |
                                            (static_cast<uint32_t>(head[6]) << 8) |
                                            static_cast<uint32_t>(head[7]));
            if (auto dims = probe_tiff_stream_dimensions(f, little, ifd_off)) {
                return dims;
            }
        }
        if (got >= 12 && head[4] == 'f' && head[5] == 't' &&
            head[6] == 'y' && head[7] == 'p') {
            std::vector<uint8_t> avif_head(kAvifHeaderBytes);
            f.clear();
            f.seekg(0);
            f.read(reinterpret_cast<char*>(avif_head.data()),
                   static_cast<std::streamsize>(avif_head.size()));
            const auto n = static_cast<size_t>(f.gcount());
            const auto [w, h] = avif_codec::sniff_dimensions(avif_head.data(), n);
            if (w > 0 && h > 0 &&
                w <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
                h <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                return std::pair<int, int>{static_cast<int>(w), static_cast<int>(h)};
            }
        }
    }

    if (!allow_full_decode) {
        return std::nullopt;
    }

    auto decoded = Image::load(path);
    if (decoded.has_value() && decoded->width() > 0 && decoded->height() > 0) {
        return std::pair<int, int>{decoded->width(), decoded->height()};
    }
    return std::nullopt;
}

auto convert_image_channels(const Image& source, int target_channels) -> std::expected<Image, ImageError> {
    const int src_channels = source.channels();
    if (src_channels < 1 || src_channels > 4 || target_channels < 1 ||
        target_channels > 4) {
        return std::unexpected(ImageError{30, "unsupported channel count"});
    }

    Image converted(source.width(), source.height(), target_channels, source.bit_depth());
    const size_t pixel_count =
        static_cast<size_t>(source.width()) * static_cast<size_t>(source.height());

    if (source.is_16bit()) {
        const uint16_t* src = source.data16();
        uint16_t* dst = converted.data16();
        for (size_t i = 0; i < pixel_count; ++i) {
            const uint16_t* src_px = src + i * static_cast<size_t>(src_channels);
            uint16_t r = 0;
            uint16_t g = 0;
            uint16_t b = 0;
            uint16_t a = 65535;
            switch (src_channels) {
                case 1: r = g = b = src_px[0]; break;
                case 2: r = g = b = src_px[0]; a = src_px[1]; break;
                case 3: r = src_px[0]; g = src_px[1]; b = src_px[2]; break;
                case 4: r = src_px[0]; g = src_px[1]; b = src_px[2]; a = src_px[3]; break;
                default: return std::unexpected(ImageError{31, "bad channel count"});
            }
            const uint16_t gray = static_cast<uint16_t>(
                (77u * static_cast<uint32_t>(r) +
                 150u * static_cast<uint32_t>(g) +
                 29u * static_cast<uint32_t>(b) +
                 128u) >> 8
            );
            uint16_t* dst_px = dst + i * static_cast<size_t>(target_channels);
            switch (target_channels) {
                case 1: dst_px[0] = gray; break;
                case 2: dst_px[0] = gray; dst_px[1] = a; break;
                case 3: dst_px[0] = r; dst_px[1] = g; dst_px[2] = b; break;
                case 4: dst_px[0] = r; dst_px[1] = g; dst_px[2] = b; dst_px[3] = a; break;
            }
        }
        converted.set_metadata(source.metadata());
        return converted;
    }

    const uint8_t* src = source.data();
    uint8_t* dst = converted.data();

    for (size_t i = 0; i < pixel_count; ++i) {
        const uint8_t* src_px = src + i * static_cast<size_t>(src_channels);
        uint8_t r = 0;
        uint8_t g = 0;
        uint8_t b = 0;
        uint8_t a = 255;

        switch (src_channels) {
            case 1:
                r = g = b = src_px[0];
                break;
            case 2:
                r = g = b = src_px[0];
                a = src_px[1];
                break;
            case 3:
                r = src_px[0];
                g = src_px[1];
                b = src_px[2];
                break;
            case 4:
                r = src_px[0];
                g = src_px[1];
                b = src_px[2];
                a = src_px[3];
                break;
            default:
                return std::unexpected(ImageError{31, "bad channel count"});
        }

        const uint8_t gray = static_cast<uint8_t>(
            (77u * static_cast<unsigned int>(r) +
             150u * static_cast<unsigned int>(g) +
             29u * static_cast<unsigned int>(b) +
             128u) >> 8
        );

        uint8_t* dst_px = dst + i * static_cast<size_t>(target_channels);
        switch (target_channels) {
            case 1:
                dst_px[0] = gray;
                break;
            case 2:
                dst_px[0] = gray;
                dst_px[1] = a;
                break;
            case 3:
                // Dropping alpha copies RGB straight through (historical CLI
                // behavior kept byte-identical on re-runs).
                dst_px[0] = r;
                dst_px[1] = g;
                dst_px[2] = b;
                break;
            case 4:
                dst_px[0] = r;
                dst_px[1] = g;
                dst_px[2] = b;
                dst_px[3] = a;
                break;
        }
    }
    converted.set_metadata(source.metadata());
    return converted;
}

auto normalize_image_channels(Image& image, int expected_channels,
                              std::string_view what) -> bool {
    if (expected_channels <= 0 || image.channels() == expected_channels ||
        (image.channels() == 4 && expected_channels == 3)) {
        return true;
    }
    auto converted = convert_image_channels(image, expected_channels);
    if (!converted.has_value()) {
        LOG_ERROR("Engine",
                  "Input channel count {} incompatible with model input "
                  "channels {}: {}",
                  image.channels(), expected_channels, what);
        return false;
    }
    LOG_INFO("Engine",
             "converted input channels {} -> {} for {}",
             image.channels(), expected_channels, what);
    image = std::move(converted.value());
    return image.channels() == expected_channels;
}

} // namespace upix
