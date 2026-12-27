#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace upix::detail {

inline constexpr uint16_t kTiffMagic = 42u;
inline constexpr size_t kTiffHeaderBytes = 8u;
inline constexpr size_t kTiffIfdEntryBytes = 12u;

struct TiffHeader {
    bool little_endian = false;
    uint32_t ifd0_offset = 0;
};

struct TiffIfdEntry {
    uint16_t tag = 0;
    uint16_t type = 0;
    uint32_t count = 0;
    // Byte offset of the 4-byte value/offset field within the entry table span.
    size_t value_offset = 0;
};

struct TiffIfdSlice {
    // Raw 12-byte IFD0 entry table bytes (length is entry_count * kTiffIfdEntryBytes).
    std::span<const uint8_t> entries;
    size_t entry_count = 0;
    // Byte offset of entries.data() from the start of the TIFF buffer.
    size_t table_offset = 0;
};

[[nodiscard]] inline constexpr auto read_tiff_u16(const uint8_t* p, bool little_endian) noexcept -> uint16_t {
    if (little_endian) {
        return static_cast<uint16_t>(static_cast<unsigned>(p[0]) | (static_cast<unsigned>(p[1]) << 8));
    }
    return static_cast<uint16_t>((static_cast<unsigned>(p[0]) << 8) | static_cast<unsigned>(p[1]));
}

[[nodiscard]] inline constexpr auto read_tiff_u32(const uint8_t* p, bool little_endian) noexcept -> uint32_t {
    if (little_endian) {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline constexpr void write_tiff_u16(uint8_t* p, bool little_endian, uint16_t value) noexcept {
    if (little_endian) {
        p[0] = static_cast<uint8_t>(value & 0xFFu);
        p[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    } else {
        p[0] = static_cast<uint8_t>((value >> 8) & 0xFFu);
        p[1] = static_cast<uint8_t>(value & 0xFFu);
    }
}

[[nodiscard]] inline auto parse_tiff_header(std::span<const uint8_t> tiff) noexcept -> std::optional<TiffHeader> {
    if (tiff.data() == nullptr || tiff.size() < kTiffHeaderBytes) {
        return std::nullopt;
    }
    bool little_endian = false;
    if (tiff[0] == 'I' && tiff[1] == 'I') {
        little_endian = true;
    } else if (tiff[0] == 'M' && tiff[1] == 'M') {
        little_endian = false;
    } else {
        return std::nullopt;
    }
    if (read_tiff_u16(tiff.data() + 2u, little_endian) != kTiffMagic) {
        return std::nullopt;
    }
    return TiffHeader{
        .little_endian = little_endian,
        .ifd0_offset = read_tiff_u32(tiff.data() + 4u, little_endian),
    };
}

// Resolve the IFD0 entry table slice inside `tiff`.
// - When `require_full_table` is true, rejects any IFD0 whose declared
//   `12 * declared_entries` table exceeds the remaining buffer length.
// - When `require_full_table` is false, caps declared entries at `max_entries`
//   and tolerates truncated entry tables by exposing only the complete 12-byte
//   entries present in `tiff`.
[[nodiscard]] inline auto resolve_tiff_ifd0(std::span<const uint8_t> tiff, const TiffHeader& header,
                                            size_t max_entries = 65535u,
                                            bool require_full_table = false) noexcept -> std::optional<TiffIfdSlice> {
    if (header.ifd0_offset > tiff.size() || tiff.size() - header.ifd0_offset < 2u) {
        return std::nullopt;
    }
    const uint16_t declared_entries = read_tiff_u16(tiff.data() + header.ifd0_offset, header.little_endian);
    const size_t table_offset = static_cast<size_t>(header.ifd0_offset) + 2u;
    const size_t avail_bytes = tiff.size() - table_offset;
    const size_t declared_bytes = static_cast<size_t>(declared_entries) * kTiffIfdEntryBytes;

    if (require_full_table) {
        if (declared_bytes > avail_bytes) {
            return std::nullopt;
        }
        const size_t entry_count = std::min<size_t>(declared_entries, max_entries);
        return TiffIfdSlice{
            .entries = tiff.subspan(table_offset, entry_count * kTiffIfdEntryBytes),
            .entry_count = entry_count,
            .table_offset = table_offset,
        };
    }

    const size_t capped_entries = std::min<size_t>(declared_entries, max_entries);
    const size_t actual_entries = std::min(capped_entries, avail_bytes / kTiffIfdEntryBytes);
    return TiffIfdSlice{
        .entries = tiff.subspan(table_offset, actual_entries * kTiffIfdEntryBytes),
        .entry_count = actual_entries,
        .table_offset = table_offset,
    };
}

// Iterate complete 12-byte IFD entries in `entries`. The callback `fn` takes
// `const TiffIfdEntry&` and returns `true` to continue or `false` to stop.
template <typename Fn>
inline void for_each_tiff_ifd_entry(std::span<const uint8_t> entries, bool little_endian, Fn&& fn) {
    const size_t entry_count = entries.size() / kTiffIfdEntryBytes;
    for (size_t i = 0; i < entry_count; ++i) {
        const size_t offset = i * kTiffIfdEntryBytes;
        const uint8_t* entry_ptr = entries.data() + offset;
        const TiffIfdEntry entry{
            .tag = read_tiff_u16(entry_ptr, little_endian),
            .type = read_tiff_u16(entry_ptr + 2u, little_endian),
            .count = read_tiff_u32(entry_ptr + 4u, little_endian),
            .value_offset = offset + 8u,
        };
        if (!fn(entry)) {
            break;
        }
    }
}

} // namespace upix::detail
