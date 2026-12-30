#include "image_internal.hpp"
#include "exif.hpp"
#include "tiff_ifd.hpp"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <expected>

#ifdef UPIX_WITH_TIFF
extern "C" {
#include <tiffio.h>
}
#endif

namespace upix::detail {

#ifndef UPIX_WITH_TIFF

auto load_tiff(std::span<const uint8_t> /*buffer*/) -> std::expected<Image, ImageError> {
    return std::unexpected(ImageError{8, "TIFF support is disabled in this build"});
}

auto save_tiff_to_memory(const Image& /*image*/, const std::string& /*xmp*/, const ImageMetadata& /*metadata*/,
                         const EncoderOptions& /*opts*/) -> std::expected<std::vector<uint8_t>, ImageError> {
    return std::unexpected(ImageError{22, "TIFF support is disabled in this build"});
}

auto save_tiff_streaming(const Image& /*image*/, const std::filesystem::path& /*path*/, const std::string& /*xmp*/,
                         const ImageMetadata& /*metadata*/,
                         const EncoderOptions& /*opts*/) -> std::expected<void, ImageError> {
    return std::unexpected(ImageError{22, "TIFF support is disabled in this build"});
}

struct StreamingTiffWriter::Impl {};

auto StreamingTiffWriter::open(const std::filesystem::path& /*final_path*/, int /*width*/, int /*height*/,
                               int /*channels*/, const std::string& /*xmp*/, const ImageMetadata& /*metadata*/,
                               int /*bit_depth*/)
    -> std::expected<std::unique_ptr<StreamingTiffWriter>, ImageError> {
    return std::unexpected(ImageError{22, "TIFF support is disabled in this build"});
}

StreamingTiffWriter::~StreamingTiffWriter() = default;

void StreamingTiffWriter::write_rows(int /*y0*/, int /*rows*/, const uint8_t* /*data*/) noexcept {}

void StreamingTiffWriter::write_rows_u16(int /*y0*/, int /*rows*/, const uint16_t* /*data*/) noexcept {}

auto StreamingTiffWriter::finish() -> std::expected<void, ImageError> {
    return std::unexpected(ImageError{22, "TIFF support is disabled in this build"});
}

#else

namespace {

// ── Thread-safe per-handle libtiff error capture ───────────────────────────
struct TiffErrorState {
    std::string last_error;
};

auto tiff_error_handler(TIFF* tif, void* user_data, const char* module,
                        const char* fmt, va_list ap) -> int {
    (void)tif;
    if (user_data != nullptr && fmt != nullptr) {
        auto* state = static_cast<TiffErrorState*>(user_data);
        char buf[512];
        const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
        if (n > 0) {
            if (!state->last_error.empty()) {
                state->last_error += "; ";
            }
            if (module != nullptr && *module != '\0') {
                state->last_error += module;
                state->last_error += ": ";
            }
            state->last_error.append(buf, static_cast<size_t>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1))));
        }
    }
    return 1;  // handled; do not invoke global handler
}

auto tiff_warning_handler(TIFF* /*tif*/, void* /*user_data*/, const char* /*module*/,
                          const char* /*fmt*/, va_list /*ap*/) -> int {
    return 1;  // suppress stderr spam
}

struct TiffOptionsDeleter {
    void operator()(TIFFOpenOptions* opts) const noexcept {
        if (opts != nullptr) {
            TIFFOpenOptionsFree(opts);
        }
    }
};

struct TiffDeleter {
    void operator()(TIFF* tif) const noexcept {
        if (tif != nullptr) {
            TIFFClose(tif);
        }
    }
};

using UniqueTiffOptions = std::unique_ptr<TIFFOpenOptions, TiffOptionsDeleter>;
using UniqueTiff = std::unique_ptr<TIFF, TiffDeleter>;

auto make_tiff_options(TiffErrorState& err_state) -> UniqueTiffOptions {
    UniqueTiffOptions opts(TIFFOpenOptionsAlloc());
    if (opts) {
        TIFFOpenOptionsSetErrorHandlerExtR(opts.get(), tiff_error_handler, &err_state);
        TIFFOpenOptionsSetWarningHandlerExtR(opts.get(), tiff_warning_handler, nullptr);
        TIFFOpenOptionsSetMaxSingleMemAlloc(opts.get(), static_cast<tmsize_t>(kMaxDecodedImageBytes));
    }
    return opts;
}

// ── Read-only memory I/O callbacks ─────────────────────────────────────────
struct TiffMemReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

auto mem_read(thandle_t handle, void* buf, tmsize_t count) -> tmsize_t {
    if (handle == nullptr || count < 0) {
        return -1;
    }
    auto* r = static_cast<TiffMemReader*>(handle);
    if (r->pos >= r->size || count == 0) {
        return 0;
    }
    const size_t avail = r->size - r->pos;
    const size_t to_copy = std::min<size_t>(avail, static_cast<size_t>(count));
    std::memcpy(buf, r->data + r->pos, to_copy);
    r->pos += to_copy;
    return static_cast<tmsize_t>(to_copy);
}

auto mem_read_write_noop(thandle_t /*handle*/, void* /*buf*/, tmsize_t /*count*/) -> tmsize_t {
    return -1;
}

auto mem_read_seek(thandle_t handle, toff_t offset, int whence) -> toff_t {
    if (handle == nullptr) {
        return static_cast<toff_t>(-1);
    }
    auto* r = static_cast<TiffMemReader*>(handle);
    int64_t next = 0;
    switch (whence) {
        case SEEK_SET:
            next = static_cast<int64_t>(offset);
            break;
        case SEEK_CUR:
            next = static_cast<int64_t>(r->pos) + static_cast<int64_t>(offset);
            break;
        case SEEK_END:
            next = static_cast<int64_t>(r->size) + static_cast<int64_t>(offset);
            break;
        default:
            return static_cast<toff_t>(-1);
    }
    if (next < 0 || static_cast<uint64_t>(next) > r->size) {
        return static_cast<toff_t>(-1);
    }
    r->pos = static_cast<size_t>(next);
    return static_cast<toff_t>(r->pos);
}

auto mem_read_close(thandle_t /*handle*/) -> int {
    return 0;
}

auto mem_read_size(thandle_t handle) -> toff_t {
    if (handle == nullptr) {
        return 0;
    }
    return static_cast<toff_t>(static_cast<TiffMemReader*>(handle)->size);
}

auto mem_map(thandle_t /*handle*/, void** /*base*/, toff_t* /*size*/) -> int {
    return 0;
}

void mem_unmap(thandle_t /*handle*/, void* /*base*/, toff_t /*size*/) {}

// ── Read-write memory I/O callbacks ────────────────────────────────────────
struct TiffMemWriter {
    std::vector<uint8_t> buf;
    size_t pos = 0;
};

auto mem_writer_read(thandle_t handle, void* dst, tmsize_t count) -> tmsize_t {
    if (handle == nullptr || count < 0) {
        return -1;
    }
    auto* w = static_cast<TiffMemWriter*>(handle);
    if (w->pos >= w->buf.size() || count == 0) {
        return 0;
    }
    const size_t avail = w->buf.size() - w->pos;
    const size_t to_copy = std::min<size_t>(avail, static_cast<size_t>(count));
    std::memcpy(dst, w->buf.data() + w->pos, to_copy);
    w->pos += to_copy;
    return static_cast<tmsize_t>(to_copy);
}

auto mem_writer_write(thandle_t handle, void* src, tmsize_t count) -> tmsize_t {
    if (handle == nullptr || count < 0) {
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    auto* w = static_cast<TiffMemWriter*>(handle);
    const size_t n = static_cast<size_t>(count);
    if (n > kMaxDecodedImageBytes || w->pos > kMaxDecodedImageBytes - n) {
        return -1;
    }
    const size_t end_pos = w->pos + n;
    if (end_pos > w->buf.size()) {
        try {
            w->buf.resize(end_pos);
        } catch (const std::bad_alloc&) {
            return -1;
        }
    }
    std::memcpy(w->buf.data() + w->pos, src, n);
    w->pos = end_pos;
    return count;
}

auto mem_writer_seek(thandle_t handle, toff_t offset, int whence) -> toff_t {
    if (handle == nullptr) {
        return static_cast<toff_t>(-1);
    }
    auto* w = static_cast<TiffMemWriter*>(handle);
    int64_t next = 0;
    switch (whence) {
        case SEEK_SET:
            next = static_cast<int64_t>(offset);
            break;
        case SEEK_CUR:
            next = static_cast<int64_t>(w->pos) + static_cast<int64_t>(offset);
            break;
        case SEEK_END:
            next = static_cast<int64_t>(w->buf.size()) + static_cast<int64_t>(offset);
            break;
        default:
            return static_cast<toff_t>(-1);
    }
    if (next < 0 || static_cast<uint64_t>(next) > kMaxDecodedImageBytes) {
        return static_cast<toff_t>(-1);
    }
    w->pos = static_cast<size_t>(next);
    return static_cast<toff_t>(w->pos);
}

auto mem_writer_close(thandle_t /*handle*/) -> int {
    return 0;
}

auto mem_writer_size(thandle_t handle) -> toff_t {
    if (handle == nullptr) {
        return 0;
    }
    return static_cast<toff_t>(static_cast<TiffMemWriter*>(handle)->buf.size());
}

// ── File-backed libtiff I/O callbacks (direct staged-file streaming) ───────
inline auto file_seek64(std::FILE* fp, int64_t offset, int whence) noexcept -> int {
#ifdef _WIN32
    return ::_fseeki64(fp, offset, whence);
#else
    return ::fseeko(fp, static_cast<off_t>(offset), whence);
#endif
}

struct TiffFileWriter {
    std::FILE* file = nullptr;
    uint64_t pos = 0;
    uint64_t size = 0;
};

auto file_writer_read(thandle_t handle, void* dst, tmsize_t count) -> tmsize_t {
    if (handle == nullptr || count < 0) {
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    auto* w = static_cast<TiffFileWriter*>(handle);
    if (w->file == nullptr) {
        return -1;
    }
    const size_t n = std::fread(dst, 1, static_cast<size_t>(count), w->file);
    if (n < static_cast<size_t>(count) && std::ferror(w->file)) {
        return -1;
    }
    w->pos += static_cast<uint64_t>(n);
    return static_cast<tmsize_t>(n);
}

auto file_writer_write(thandle_t handle, void* src, tmsize_t count) -> tmsize_t {
    if (handle == nullptr || count < 0) {
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    auto* w = static_cast<TiffFileWriter*>(handle);
    if (w->file == nullptr) {
        return -1;
    }
    const size_t req = static_cast<size_t>(count);
    const size_t written = std::fwrite(src, 1, req, w->file);
    if (written != req) {
        return -1;
    }
    w->pos += static_cast<uint64_t>(written);
    if (w->pos > w->size) {
        w->size = w->pos;
    }
    return count;
}

auto file_writer_seek(thandle_t handle, toff_t offset, int whence) -> toff_t {
    if (handle == nullptr) {
        return static_cast<toff_t>(-1);
    }
    auto* w = static_cast<TiffFileWriter*>(handle);
    if (w->file == nullptr) {
        return static_cast<toff_t>(-1);
    }
    int64_t next = 0;
    switch (whence) {
        case SEEK_SET:
            next = static_cast<int64_t>(offset);
            break;
        case SEEK_CUR:
            next = static_cast<int64_t>(w->pos) + static_cast<int64_t>(offset);
            break;
        case SEEK_END:
            next = static_cast<int64_t>(w->size) + static_cast<int64_t>(offset);
            break;
        default:
            return static_cast<toff_t>(-1);
    }
    if (next < 0) {
        return static_cast<toff_t>(-1);
    }
    if (file_seek64(w->file, next, SEEK_SET) != 0) {
        return static_cast<toff_t>(-1);
    }
    w->pos = static_cast<uint64_t>(next);
    return static_cast<toff_t>(w->pos);
}

auto file_writer_close(thandle_t /*handle*/) -> int {
    return 0;  // closed explicitly via detail::close_file_checked
}

auto file_writer_size(thandle_t handle) -> toff_t {
    if (handle == nullptr) {
        return 0;
    }
    return static_cast<toff_t>(static_cast<TiffFileWriter*>(handle)->size);
}

// ── EXIF IFD0 tag helpers (TIFF <-> ImageMetadata::exif) ───────────────────
struct ExifTagEntry {
    uint16_t tag = 0;
    std::string value;
};

constexpr std::array<uint16_t, 7> kExifAsciiTags = {
    TIFFTAG_IMAGEDESCRIPTION,  // 0x010E
    TIFFTAG_MAKE,              // 0x010F
    TIFFTAG_MODEL,             // 0x0110
    TIFFTAG_SOFTWARE,          // 0x0131
    TIFFTAG_DATETIME,          // 0x0132
    TIFFTAG_ARTIST,            // 0x013B
    TIFFTAG_COPYRIGHT,         // 0x8298
};

// Build a minimal valid little-endian EXIF TIFF blob from IFD0 ASCII tags
// present on a decoded TIFF file (plus normalized Orientation=1).
auto extract_exif_blob_from_tiff(TIFF* tif) -> std::vector<uint8_t> {
    std::vector<ExifTagEntry> entries;
    size_t total_str_bytes = 0;
    for (uint16_t tag : kExifAsciiTags) {
        const char* val = nullptr;
        if (TIFFGetField(tif, tag, &val) == 1 && val != nullptr && *val != '\0') {
            const size_t len = std::strlen(val);
            if (len > 0 && total_str_bytes + len + 1 <= kMaxExifBytes) {
                entries.push_back({tag, std::string(val, len)});
                total_str_bytes += len + 1;
            }
        }
    }
    if (entries.empty()) {
        return {};
    }

    // Keep IFD0 entries sorted by ascending tag id (TIFF spec requirement).
    std::sort(entries.begin(), entries.end(),
              [](const ExifTagEntry& a, const ExifTagEntry& b) { return a.tag < b.tag; });

    // Include Orientation (0x0112) = 1 so downstream consumers see upright EXIF.
    const uint16_t num_entries = static_cast<uint16_t>(entries.size() + 1u);
    const uint32_t data_start = 8u + 2u + static_cast<uint32_t>(num_entries) * 12u + 4u;

    // Out-of-line ASCII values (count > 4) live after the IFD; shorter values
    // sit inline in their 4-byte value slot.
    size_t out_of_line_bytes = 0;
    for (const auto& entry : entries) {
        if (entry.value.size() + 1u > 4u) {
            out_of_line_bytes += entry.value.size() + 1u;
        }
    }

    // Pre-size the output and write through a cursor instead of
    // reserve()+push_back(): GCC 14/15 emit a false -Wfree-nonheap-object at
    // -O3 for reserve followed by multiple inlined push_back calls.
    std::vector<uint8_t> blob(static_cast<size_t>(data_start) + out_of_line_bytes);
    size_t pos = 0;
    auto put_u8 = [&](uint8_t v) { blob[pos++] = v; };
    auto put_le16 = [&](uint16_t v) {
        put_u8(static_cast<uint8_t>(v & 0xFFu));
        put_u8(static_cast<uint8_t>((v >> 8) & 0xFFu));
    };
    auto put_le32 = [&](uint32_t v) {
        put_u8(static_cast<uint8_t>(v & 0xFFu));
        put_u8(static_cast<uint8_t>((v >> 8) & 0xFFu));
        put_u8(static_cast<uint8_t>((v >> 16) & 0xFFu));
        put_u8(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };

    put_u8(static_cast<uint8_t>('I'));
    put_u8(static_cast<uint8_t>('I'));
    put_le16(42u);
    put_le32(8u);
    put_le16(num_entries);

    size_t payload_pos = data_start;
    bool wrote_orientation = false;

    auto emit_orientation = [&]() {
        put_le16(0x0112u);  // Orientation
        put_le16(3u);       // SHORT
        put_le32(1u);       // count = 1
        put_le16(1u);       // TopLeft
        put_le16(0u);
        wrote_orientation = true;
    };

    for (const auto& entry : entries) {
        if (!wrote_orientation && entry.tag > 0x0112u) {
            emit_orientation();
        }
        const uint32_t count = static_cast<uint32_t>(entry.value.size() + 1u);
        put_le16(entry.tag);
        put_le16(2u);  // ASCII
        put_le32(count);
        if (count <= 4u) {
            std::array<uint8_t, 4> inline_val{};
            std::memcpy(inline_val.data(), entry.value.data(), entry.value.size());
            put_u8(inline_val[0]);
            put_u8(inline_val[1]);
            put_u8(inline_val[2]);
            put_u8(inline_val[3]);
        } else {
            put_le32(static_cast<uint32_t>(payload_pos));
            std::memcpy(blob.data() + payload_pos, entry.value.data(), entry.value.size());
            payload_pos += entry.value.size();
            blob[payload_pos++] = 0u;
        }
    }
    if (!wrote_orientation) {
        emit_orientation();
    }

    put_le32(0u);  // next IFD offset
    return blob;
}

// Parse recognized IFD0 ASCII tags from a raw EXIF TIFF buffer and write them
// onto the output TIFF handle.
void apply_exif_blob_to_tiff(TIFF* tif, const std::vector<uint8_t>& raw_exif) {
    const auto tiff = exif::strip_exif_header(raw_exif);
    if (tiff.empty() || tiff.size() > kMaxExifBytes) {
        return;
    }
    const auto header = parse_tiff_header(tiff);
    if (!header.has_value()) {
        return;
    }
    const auto ifd0 = resolve_tiff_ifd0(tiff, *header, 512u);
    if (!ifd0.has_value()) {
        return;
    }

    for_each_tiff_ifd_entry(ifd0->entries, header->little_endian, [&](const TiffIfdEntry& entry) {
        if (entry.type != 2u || entry.count == 0u || entry.count > kMaxExifBytes) {
            return true;
        }
        if (std::find(kExifAsciiTags.begin(), kExifAsciiTags.end(), entry.tag) == kExifAsciiTags.end()) {
            return true;
        }
        const uint8_t* str_ptr = nullptr;
        if (entry.count <= 4u) {
            str_ptr = ifd0->entries.data() + entry.value_offset;
        } else {
            const uint32_t val_off = read_tiff_u32(ifd0->entries.data() + entry.value_offset, header->little_endian);
            if (val_off > tiff.size() || entry.count > tiff.size() - val_off) {
                return true;
            }
            str_ptr = tiff.data() + val_off;
        }
        size_t str_len = 0;
        while (str_len < entry.count && str_ptr[str_len] != 0) {
            ++str_len;
        }
        if (str_len > 0) {
            std::string val(reinterpret_cast<const char*>(str_ptr), str_len);
            TIFFSetField(tif, entry.tag, val.c_str());
        }
        return true;
    });
}

inline void unpremultiply_pixel(uint8_t* px, int color_channels, uint8_t alpha) noexcept {
    if (alpha == 0u || alpha == 255u) {
        return;
    }
    for (int c = 0; c < color_channels; ++c) {
        const uint32_t v = (static_cast<uint32_t>(px[c]) * 255u + (alpha / 2u)) / alpha;
        px[c] = static_cast<uint8_t>(std::min<uint32_t>(v, 255u));
    }
}

inline void unpremultiply_pixel_u16(uint16_t* px, int color_channels, uint16_t alpha) noexcept {
    if (alpha == 0u || alpha == 65535u) {
        return;
    }
    for (int c = 0; c < color_channels; ++c) {
        const uint64_t v =
            (static_cast<uint64_t>(px[c]) * 65535u + (static_cast<uint64_t>(alpha) / 2u)) / alpha;
        px[c] = static_cast<uint16_t>(std::min<uint64_t>(v, 65535u));
    }
}

void configure_tiff_tags(TIFF* tif, int width, int height, int channels, int bit_depth,
                         const std::string& xmp, const ImageMetadata& metadata) {
    const uint16_t photometric = (channels == 1 || channels == 2)
                                     ? PHOTOMETRIC_MINISBLACK
                                     : PHOTOMETRIC_RGB;

    TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, static_cast<uint32_t>(width));
    TIFFSetField(tif, TIFFTAG_IMAGELENGTH, static_cast<uint32_t>(height));
    TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, static_cast<uint16_t>(channels));
    TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, static_cast<uint16_t>(bit_depth));
    TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, static_cast<uint16_t>(SAMPLEFORMAT_UINT));
    TIFFSetField(tif, TIFFTAG_ORIENTATION, static_cast<uint16_t>(ORIENTATION_TOPLEFT));
    TIFFSetField(tif, TIFFTAG_PLANARCONFIG, static_cast<uint16_t>(PLANARCONFIG_CONTIG));
    TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, photometric);
    TIFFSetField(tif, TIFFTAG_COMPRESSION, static_cast<uint16_t>(COMPRESSION_LZW));
    TIFFSetField(tif, TIFFTAG_PREDICTOR, static_cast<uint16_t>(PREDICTOR_HORIZONTAL));
    TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(tif, 0));

    if (channels == 2 || channels == 4) {
        uint16_t extra = EXTRASAMPLE_UNASSALPHA;
        TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, static_cast<uint16_t>(1), &extra);
    }

    // Preserve ICC profile, EXIF IFD0 tags, and Upix XMP sr_marker payload.
    if (!metadata.icc.empty() && metadata.icc.size() <= kMaxIccBytes) {
        TIFFSetField(tif, TIFFTAG_ICCPROFILE,
                     static_cast<uint32_t>(metadata.icc.size()),
                     metadata.icc.data());
    }
    if (!metadata.exif.empty()) {
        apply_exif_blob_to_tiff(tif, metadata.exif);
    }
    if (!xmp.empty()) {
        TIFFSetField(tif, TIFFTAG_XMLPACKET,
                     static_cast<uint32_t>(xmp.size()),
                     xmp.data());
    }
}

}  // namespace

auto load_tiff(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError> {
    if (buffer.size() < 8u) {
        return std::unexpected(ImageError{10, "Truncated TIFF header"});
    }
    const bool le = (buffer[0] == 'I' && buffer[1] == 'I' && buffer[2] == 42 && buffer[3] == 0);
    const bool be = (buffer[0] == 'M' && buffer[1] == 'M' && buffer[2] == 0 && buffer[3] == 42);
    const bool big_le = (buffer[0] == 'I' && buffer[1] == 'I' && buffer[2] == 43 && buffer[3] == 0);
    const bool big_be = (buffer[0] == 'M' && buffer[1] == 'M' && buffer[2] == 0 && buffer[3] == 43);
    if (!le && !be && !big_le && !big_be) {
        return std::unexpected(ImageError{10, "Invalid TIFF signature"});
    }

    TiffErrorState err_state;
    auto opts = make_tiff_options(err_state);
    TiffMemReader reader{buffer.data(), buffer.size(), 0};
    UniqueTiff tif(TIFFClientOpenExt(
        "memory.tiff", "rm", static_cast<thandle_t>(&reader),
        mem_read, mem_read_write_noop, mem_read_seek,
        mem_read_close, mem_read_size, mem_map, mem_unmap,
        opts.get()));
    if (!tif) {
        std::string msg = "Failed to open TIFF";
        if (!err_state.last_error.empty()) {
            msg += ": " + err_state.last_error;
        }
        return std::unexpected(ImageError{10, std::move(msg)});
    }

    uint32_t width_u32 = 0;
    uint32_t height_u32 = 0;
    if (TIFFGetField(tif.get(), TIFFTAG_IMAGEWIDTH, &width_u32) != 1 ||
        TIFFGetField(tif.get(), TIFFTAG_IMAGELENGTH, &height_u32) != 1 ||
        width_u32 == 0 || height_u32 == 0 ||
        width_u32 > static_cast<uint32_t>(kMaxImageDimension) ||
        height_u32 > static_cast<uint32_t>(kMaxImageDimension)) {
        return std::unexpected(ImageError{12, "Invalid or oversized TIFF dimensions"});
    }

    uint16_t samples_per_pixel = 1;
    uint16_t bits_per_sample = 8;
    uint16_t photometric = PHOTOMETRIC_MINISBLACK;
    uint16_t planar_config = PLANARCONFIG_CONTIG;
    uint16_t sample_format = SAMPLEFORMAT_UINT;
    uint16_t orientation = ORIENTATION_TOPLEFT;
    TIFFGetFieldDefaulted(tif.get(), TIFFTAG_SAMPLESPERPIXEL, &samples_per_pixel);
    TIFFGetFieldDefaulted(tif.get(), TIFFTAG_BITSPERSAMPLE, &bits_per_sample);
    TIFFGetFieldDefaulted(tif.get(), TIFFTAG_PHOTOMETRIC, &photometric);
    TIFFGetFieldDefaulted(tif.get(), TIFFTAG_PLANARCONFIG, &planar_config);
    TIFFGetFieldDefaulted(tif.get(), TIFFTAG_SAMPLEFORMAT, &sample_format);
    TIFFGetFieldDefaulted(tif.get(), TIFFTAG_ORIENTATION, &orientation);

    uint16_t extra_count = 0;
    uint16_t* extra_types = nullptr;
    TIFFGetFieldDefaulted(tif.get(), TIFFTAG_EXTRASAMPLES, &extra_count, &extra_types);
    const bool has_assoc_alpha =
        (extra_count > 0 && extra_types != nullptr && extra_types[0] == EXTRASAMPLE_ASSOCALPHA);

    const int width = static_cast<int>(width_u32);
    const int height = static_cast<int>(height_u32);

    // Extract container metadata (ICC profile + IFD0 EXIF tags) before decode.
    ImageMetadata meta;
    uint32_t icc_len = 0;
    void* icc_ptr = nullptr;
    if (TIFFGetField(tif.get(), TIFFTAG_ICCPROFILE, &icc_len, &icc_ptr) == 1 &&
        icc_ptr != nullptr && icc_len > 0 && icc_len <= kMaxIccBytes) {
        const auto* bytes = static_cast<const uint8_t*>(icc_ptr);
        meta.icc.assign(bytes, bytes + icc_len);
    }
    meta.exif = extract_exif_blob_from_tiff(tif.get());

    // Direct scanline decode for non-tiled contiguous 8-bit/16-bit unsigned
    // grayscale (1/2 ch) and RGB/RGBA (3/4 ch). Preserves native 1-channel
    // grayscale and 16->8 down-conversion accurately without RGBA promotion.
    const bool is_gray_photo =
        (photometric == PHOTOMETRIC_MINISBLACK || photometric == PHOTOMETRIC_MINISWHITE);
    const bool is_rgb_photo = (photometric == PHOTOMETRIC_RGB);
    const bool can_scanline =
        !TIFFIsTiled(tif.get()) &&
        planar_config == PLANARCONFIG_CONTIG &&
        sample_format == SAMPLEFORMAT_UINT &&
        (bits_per_sample == 8 || bits_per_sample == 16) &&
        ((is_gray_photo && (samples_per_pixel == 1 || samples_per_pixel == 2)) ||
         (is_rgb_photo && (samples_per_pixel == 3 || samples_per_pixel == 4)));

    if (can_scanline) {
        const int channels = static_cast<int>(samples_per_pixel);
        const int out_bit_depth = (bits_per_sample == 16) ? 16 : 8;
        const uint64_t bytes_per_sample = out_bit_depth == 16 ? 2u : 1u;
        const uint64_t total_bytes =
            static_cast<uint64_t>(width) * static_cast<uint64_t>(height) *
            static_cast<uint64_t>(channels) * bytes_per_sample;
        if (total_bytes == 0 || total_bytes > kMaxDecodedImageBytes) {
            return std::unexpected(ImageError{12, "TIFF decoded image exceeds memory safety limit"});
        }
        const tmsize_t scanline_bytes = TIFFScanlineSize(tif.get());
        const size_t expected_row =
            static_cast<size_t>(width) * static_cast<size_t>(channels) *
            static_cast<size_t>(bytes_per_sample);
        if (scanline_bytes <= 0 || static_cast<size_t>(scanline_bytes) < expected_row) {
            return std::unexpected(ImageError{10, "Invalid TIFF scanline size"});
        }

        Image img;
        std::vector<uint8_t> row_buf;
        try {
            img = Image(width, height, channels, out_bit_depth);
            row_buf.resize(static_cast<size_t>(scanline_bytes));
        } catch (const std::bad_alloc&) {
            return std::unexpected(ImageError{13, "Out of memory decoding TIFF"});
        }

        const bool invert_gray = (photometric == PHOTOMETRIC_MINISWHITE);
        const bool has_alpha = (channels == 2 || channels == 4);
        const int color_ch = has_alpha ? (channels - 1) : channels;
        const size_t row_samples = static_cast<size_t>(width) * static_cast<size_t>(channels);

        for (uint32_t y = 0; y < height_u32; ++y) {
            if (TIFFReadScanline(tif.get(), row_buf.data(), y, 0) < 0) {
                std::string msg = "Failed to decode TIFF scanline";
                if (!err_state.last_error.empty()) {
                    msg += ": " + err_state.last_error;
                }
                return std::unexpected(ImageError{11, std::move(msg)});
            }
            if (out_bit_depth == 8) {
                uint8_t* dst = img.data() + static_cast<size_t>(y) * row_samples;
                std::memcpy(dst, row_buf.data(), row_samples);
                if (invert_gray) {
                    for (int x = 0; x < width; ++x) {
                        dst[static_cast<size_t>(x) * static_cast<size_t>(channels)] =
                            static_cast<uint8_t>(255u - dst[static_cast<size_t>(x) * static_cast<size_t>(channels)]);
                    }
                }
                if (has_alpha && has_assoc_alpha) {
                    for (int x = 0; x < width; ++x) {
                        uint8_t* px = dst + static_cast<size_t>(x) * static_cast<size_t>(channels);
                        unpremultiply_pixel(px, color_ch, px[color_ch]);
                    }
                }
            } else {
                uint16_t* dst16 = img.data16() + static_cast<size_t>(y) * row_samples;
                std::memcpy(dst16, row_buf.data(), row_samples * sizeof(uint16_t));
                if (invert_gray) {
                    for (int x = 0; x < width; ++x) {
                        dst16[static_cast<size_t>(x) * static_cast<size_t>(channels)] =
                            static_cast<uint16_t>(65535u - dst16[static_cast<size_t>(x) * static_cast<size_t>(channels)]);
                    }
                }
                if (has_alpha && has_assoc_alpha) {
                    for (int x = 0; x < width; ++x) {
                        uint16_t* px = dst16 + static_cast<size_t>(x) * static_cast<size_t>(channels);
                        unpremultiply_pixel_u16(px, color_ch, px[color_ch]);
                    }
                }
            }
        }

        img.set_metadata(std::move(meta));
        if (orientation >= 2 && orientation <= 8) {
            exif::autorotate_image(img, static_cast<int>(orientation));
        }
        return img;
    }

    // General fallback via TIFFReadRGBAImageOriented (handles tiled, planar
    // separate, palette, YCbCr, CMYK, sub-8-bit, etc.).
    const uint64_t rgba_bytes =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4u;
    if (rgba_bytes == 0 || rgba_bytes > kMaxDecodedImageBytes) {
        return std::unexpected(ImageError{12, "TIFF decoded image exceeds memory safety limit"});
    }
    std::vector<uint32_t> raster;
    try {
        raster.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{13, "Out of memory decoding TIFF"});
    }

    if (TIFFReadRGBAImageOriented(tif.get(), width_u32, height_u32, raster.data(),
                                  ORIENTATION_TOPLEFT, 0) == 0) {
        std::string msg = "Unsupported or corrupt TIFF image";
        if (!err_state.last_error.empty()) {
            msg += ": " + err_state.last_error;
        }
        return std::unexpected(ImageError{11, std::move(msg)});
    }

    const bool keep_alpha =
        (extra_count > 0 && extra_types != nullptr &&
         (extra_types[0] == EXTRASAMPLE_ASSOCALPHA || extra_types[0] == EXTRASAMPLE_UNASSALPHA)) ||
        (photometric == PHOTOMETRIC_RGB && samples_per_pixel >= 4);
    const int out_channels = keep_alpha ? 4 : 3;

    Image img;
    try {
        img = Image(width, height, out_channels);
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{13, "Out of memory allocating TIFF output"});
    }

    const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
    uint8_t* dst = img.data();
    for (size_t i = 0; i < pixel_count; ++i) {
        const uint32_t abgr = raster[i];
        uint8_t* p = dst + i * static_cast<size_t>(out_channels);
        p[0] = static_cast<uint8_t>(TIFFGetR(abgr));
        p[1] = static_cast<uint8_t>(TIFFGetG(abgr));
        p[2] = static_cast<uint8_t>(TIFFGetB(abgr));
        if (keep_alpha) {
            p[3] = static_cast<uint8_t>(TIFFGetA(abgr));
        }
    }
    img.set_metadata(std::move(meta));
    return img;
}

auto save_tiff_to_memory(const Image& image, const std::string& xmp, const ImageMetadata& metadata,
                         const EncoderOptions& encoder_opts) -> std::expected<std::vector<uint8_t>, ImageError> {
    if (!image.valid()) {
        return std::unexpected(ImageError{20, "Cannot save invalid image as TIFF"});
    }
    const int width = image.width();
    const int height = image.height();
    const int channels = image.channels();
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{21, "Unsupported channel count for TIFF export"});
    }
    const int target_bit_depth =
        resolve_output_bit_depth(image.bit_depth(), encoder_opts.bit_depth, "tiff");

    TiffErrorState err_state;
    auto opts = make_tiff_options(err_state);
    TiffMemWriter writer;
    const uint64_t raw_bytes =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) *
        static_cast<uint64_t>(channels) * (target_bit_depth == 16 ? 2u : 1u);
    const uint64_t meta_bytes =
        static_cast<uint64_t>(metadata.icc.size()) +
        static_cast<uint64_t>(metadata.exif.size()) +
        static_cast<uint64_t>(xmp.size()) + 4096u;
    const uint64_t reserve_bytes =
        std::min<uint64_t>(kMaxDecodedImageBytes,
                           raw_bytes > kMaxDecodedImageBytes - meta_bytes
                               ? kMaxDecodedImageBytes
                               : raw_bytes + meta_bytes);
    try {
        writer.buf.reserve(static_cast<size_t>(reserve_bytes));
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{21, "Out of memory encoding TIFF"});
    }

    {
        UniqueTiff tif(TIFFClientOpenExt(
            "memory.tiff", "wm", static_cast<thandle_t>(&writer),
            mem_writer_read, mem_writer_write, mem_writer_seek,
            mem_writer_close, mem_writer_size, mem_map, mem_unmap,
            opts.get()));
        if (!tif) {
            std::string msg = "Failed to create TIFF encoder";
            if (!err_state.last_error.empty()) {
                msg += ": " + err_state.last_error;
            }
            return std::unexpected(ImageError{21, std::move(msg)});
        }

        configure_tiff_tags(tif.get(), width, height, channels, target_bit_depth, xmp, metadata);

        const size_t row_samples = static_cast<size_t>(width) * static_cast<size_t>(channels);
        if (target_bit_depth == 16) {
            std::vector<uint16_t> scratch_row(row_samples);
            for (int y = 0; y < height; ++y) {
                // libtiff horizontal predictor mutates its input buffer in place,
                // so pass a scratch copy instead of const image pixels.
                if (image.is_16bit()) {
                    std::memcpy(scratch_row.data(),
                                image.data16() + static_cast<size_t>(y) * row_samples,
                                row_samples * sizeof(uint16_t));
                } else {
                    const uint8_t* src8 = image.data() + static_cast<size_t>(y) * row_samples;
                    for (size_t i = 0; i < row_samples; ++i) {
                        scratch_row[i] = Image::upconvert_u8_to_u16(src8[i]);
                    }
                }
                if (TIFFWriteScanline(tif.get(), scratch_row.data(),
                                      static_cast<uint32_t>(y), 0) < 0) {
                    std::string msg = "Failed to write TIFF scanline";
                    if (!err_state.last_error.empty()) {
                        msg += ": " + err_state.last_error;
                    }
                    return std::unexpected(ImageError{21, std::move(msg)});
                }
            }
        } else {
            std::vector<uint8_t> scratch_row(row_samples);
            for (int y = 0; y < height; ++y) {
                // libtiff horizontal predictor mutates its input buffer in place,
                // so pass a scratch copy instead of const image pixels.
                if (!image.is_16bit()) {
                    std::memcpy(scratch_row.data(),
                                image.data() + static_cast<size_t>(y) * row_samples,
                                row_samples);
                } else {
                    const uint16_t* src16 = image.data16() + static_cast<size_t>(y) * row_samples;
                    for (size_t i = 0; i < row_samples; ++i) {
                        scratch_row[i] = Image::downconvert_u16_to_u8(src16[i]);
                    }
                }
                if (TIFFWriteScanline(tif.get(), scratch_row.data(),
                                      static_cast<uint32_t>(y), 0) < 0) {
                    std::string msg = "Failed to write TIFF scanline";
                    if (!err_state.last_error.empty()) {
                        msg += ": " + err_state.last_error;
                    }
                    return std::unexpected(ImageError{21, std::move(msg)});
                }
            }
        }

        if (TIFFWriteDirectory(tif.get()) == 0) {
            std::string msg = "Failed to finalize TIFF directory";
            if (!err_state.last_error.empty()) {
                msg += ": " + err_state.last_error;
            }
            return std::unexpected(ImageError{21, std::move(msg)});
        }
    }

    return std::move(writer.buf);
}

struct StreamingTiffWriter::Impl {
    std::filesystem::path final_path;
    std::filesystem::path tmp_path;
    std::FILE* file = nullptr;
    TiffErrorState err_state;
    UniqueTiffOptions tiff_opts;
    TiffFileWriter io;
    // Declared after file/io/err_state/tiff_opts so TIFFClose runs while they are alive.
    UniqueTiff tif;
    int width = 0;
    int height = 0;
    int channels = 0;
    int bit_depth = 8;
    int next_y = 0;
    bool poisoned = false;
    bool finished = false;
    bool published = false;
    ImageError error{0, ""};
    std::vector<uint8_t> scratch_row_u8;
    std::vector<uint16_t> scratch_row_u16;

    void cleanup_handles() noexcept {
        tif.reset();
        if (file != nullptr) {
            std::fclose(file);
            file = nullptr;
            io.file = nullptr;
        }
    }
};

auto StreamingTiffWriter::open(const std::filesystem::path& final_path, int width, int height, int channels,
                               const std::string& xmp, const ImageMetadata& metadata, int bit_depth)
    -> std::expected<std::unique_ptr<StreamingTiffWriter>, ImageError> {
    if (width <= 0 || height <= 0 || (bit_depth != 8 && bit_depth != 16)) {
        return std::unexpected(ImageError{20, "Invalid TIFF streaming dimensions or bit depth"});
    }
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{21, "Unsupported channel count for TIFF export"});
    }

    std::unique_ptr<StreamingTiffWriter> writer(new StreamingTiffWriter());
    writer->impl_ = std::make_unique<Impl>();
    Impl& impl = *writer->impl_;
    impl.final_path = final_path;
    impl.tmp_path = detail::staging_path_for(final_path);
    impl.width = width;
    impl.height = height;
    impl.channels = channels;
    impl.bit_depth = bit_depth;

    const size_t row_samples = static_cast<size_t>(width) * static_cast<size_t>(channels);
    try {
        if (bit_depth == 16) {
            impl.scratch_row_u16.resize(row_samples);
        } else {
            impl.scratch_row_u8.resize(row_samples);
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{21, "Out of memory initializing TIFF encoder"});
    }

    impl.file = std::fopen(impl.tmp_path.string().c_str(), "w+b");
    if (impl.file == nullptr) {
        return std::unexpected(ImageError{3, "Cannot open staged file for writing: " + impl.tmp_path.string()});
    }
    std::setvbuf(impl.file, nullptr, _IOFBF, 256 * 1024);
    impl.io.file = impl.file;

    impl.tiff_opts = make_tiff_options(impl.err_state);
    impl.tif.reset(TIFFClientOpenExt(
        impl.tmp_path.string().c_str(), "wm", static_cast<thandle_t>(&impl.io),
        file_writer_read, file_writer_write, file_writer_seek,
        file_writer_close, file_writer_size, mem_map, mem_unmap,
        impl.tiff_opts.get()));
    if (!impl.tif) {
        std::string msg = "Failed to create TIFF encoder";
        if (!impl.err_state.last_error.empty()) {
            msg += ": " + impl.err_state.last_error;
        }
        impl.cleanup_handles();
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(ImageError{21, std::move(msg)});
    }

    configure_tiff_tags(impl.tif.get(), width, height, channels, bit_depth, xmp, metadata);
    return writer;
}

StreamingTiffWriter::~StreamingTiffWriter() {
    if (!impl_) {
        return;
    }
    impl_->cleanup_handles();
    if (!impl_->published) {
        detail::discard_staged_file(impl_->tmp_path);
    }
}

void StreamingTiffWriter::write_rows(int y0, int rows, const uint8_t* data) noexcept {
    if (!impl_ || rows <= 0) {
        return;
    }
    Impl& impl = *impl_;
    if (impl.poisoned || impl.finished) {
        return;
    }
    if (impl.bit_depth != 8) {
        detail::record_first_error(impl.poisoned, impl.error, 3,
                                   "streaming encoder fed 8-bit rows to a 16-bit writer");
        return;
    }
    if (auto err = detail::validate_streaming_row_band(y0, rows, data, impl.next_y, impl.height)) {
        detail::record_first_error(impl.poisoned, impl.error, err->code, err->message);
        return;
    }

    const size_t row_samples = static_cast<size_t>(impl.width) * static_cast<size_t>(impl.channels);
    for (int r = 0; r < rows; ++r) {
        // libtiff horizontal predictor mutates its input buffer in place.
        std::memcpy(impl.scratch_row_u8.data(),
                    data + static_cast<size_t>(r) * row_samples,
                    row_samples);
        if (TIFFWriteScanline(impl.tif.get(), impl.scratch_row_u8.data(),
                              static_cast<uint32_t>(y0 + r), 0) < 0) {
            std::string msg = "Failed to write TIFF scanline";
            if (!impl.err_state.last_error.empty()) {
                msg += ": " + impl.err_state.last_error;
            }
            detail::record_first_error(impl.poisoned, impl.error, 21, msg);
            return;
        }
    }
    impl.next_y = y0 + rows;
}

void StreamingTiffWriter::write_rows_u16(int y0, int rows, const uint16_t* data) noexcept {
    if (!impl_ || rows <= 0) {
        return;
    }
    Impl& impl = *impl_;
    if (impl.poisoned || impl.finished) {
        return;
    }
    if (impl.bit_depth != 16) {
        detail::record_first_error(impl.poisoned, impl.error, 3,
                                   "streaming encoder fed 16-bit rows to an 8-bit writer");
        return;
    }
    if (auto err = detail::validate_streaming_row_band(y0, rows, data, impl.next_y, impl.height)) {
        detail::record_first_error(impl.poisoned, impl.error, err->code, err->message);
        return;
    }

    const size_t row_samples = static_cast<size_t>(impl.width) * static_cast<size_t>(impl.channels);
    for (int r = 0; r < rows; ++r) {
        // libtiff horizontal predictor mutates its input buffer in place.
        std::memcpy(impl.scratch_row_u16.data(),
                    data + static_cast<size_t>(r) * row_samples,
                    row_samples * sizeof(uint16_t));
        if (TIFFWriteScanline(impl.tif.get(), impl.scratch_row_u16.data(),
                              static_cast<uint32_t>(y0 + r), 0) < 0) {
            std::string msg = "Failed to write TIFF scanline";
            if (!impl.err_state.last_error.empty()) {
                msg += ": " + impl.err_state.last_error;
            }
            detail::record_first_error(impl.poisoned, impl.error, 21, msg);
            return;
        }
    }
    impl.next_y = y0 + rows;
}

auto StreamingTiffWriter::finish() -> std::expected<void, ImageError> {
    if (!impl_) {
        return std::unexpected(ImageError{4, "streaming encoder not initialized"});
    }
    Impl& impl = *impl_;
    if (impl.finished) {
        return std::unexpected(ImageError{4, "streaming encoder finished twice"});
    }
    impl.finished = true;

    if (impl.poisoned) {
        impl.cleanup_handles();
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(impl.error);
    }
    if (impl.next_y != impl.height) {
        impl.cleanup_handles();
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(ImageError{3,
            "streaming encoder feed incomplete: covered " +
            std::to_string(impl.next_y) + " of " + std::to_string(impl.height) + " rows"});
    }
    if (TIFFWriteDirectory(impl.tif.get()) == 0) {
        std::string msg = "Failed to finalize TIFF directory";
        if (!impl.err_state.last_error.empty()) {
            msg += ": " + impl.err_state.last_error;
        }
        impl.cleanup_handles();
        detail::discard_staged_file(impl.tmp_path);
        return std::unexpected(ImageError{21, std::move(msg)});
    }

    impl.tif.reset();
    impl.io.file = nullptr;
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

auto save_tiff_streaming(const Image& image, const std::filesystem::path& path, const std::string& xmp,
                         const ImageMetadata& metadata,
                         const EncoderOptions& encoder_opts) -> std::expected<void, ImageError> {
    if (!image.valid()) {
        return std::unexpected(ImageError{20, "Cannot save invalid image as TIFF"});
    }
    const int width = image.width();
    const int height = image.height();
    const int channels = image.channels();
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{21, "Unsupported channel count for TIFF export"});
    }
    const int target_bit_depth =
        resolve_output_bit_depth(image.bit_depth(), encoder_opts.bit_depth, "tiff");

    auto writer_res = StreamingTiffWriter::open(path, width, height, channels, xmp, metadata, target_bit_depth);
    if (!writer_res.has_value()) {
        return std::unexpected(writer_res.error());
    }
    auto& writer = *writer_res;
    const size_t row_samples = static_cast<size_t>(width) * static_cast<size_t>(channels);

    if (target_bit_depth == 16) {
        if (image.is_16bit()) {
            writer->write_rows_u16(0, height, image.data16());
        } else {
            std::vector<uint16_t> row16;
            try {
                row16.resize(row_samples);
            } catch (const std::bad_alloc&) {
                return std::unexpected(ImageError{21, "Out of memory encoding TIFF"});
            }
            for (int y = 0; y < height; ++y) {
                const uint8_t* src8 = image.data() + static_cast<size_t>(y) * row_samples;
                for (size_t i = 0; i < row_samples; ++i) {
                    row16[i] = Image::upconvert_u8_to_u16(src8[i]);
                }
                writer->write_rows_u16(y, 1, row16.data());
            }
        }
    } else {
        if (!image.is_16bit()) {
            writer->write_rows(0, height, image.data());
        } else {
            std::vector<uint8_t> row8;
            try {
                row8.resize(row_samples);
            } catch (const std::bad_alloc&) {
                return std::unexpected(ImageError{21, "Out of memory encoding TIFF"});
            }
            for (int y = 0; y < height; ++y) {
                const uint16_t* src16 = image.data16() + static_cast<size_t>(y) * row_samples;
                for (size_t i = 0; i < row_samples; ++i) {
                    row8[i] = Image::downconvert_u16_to_u8(src16[i]);
                }
                writer->write_rows(y, 1, row8.data());
            }
        }
    }

    return writer->finish();
}

#endif  // UPIX_WITH_TIFF

}  // namespace upix::detail
