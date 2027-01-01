#include "image_internal.hpp"
#include "codec_threads.hpp"
#include "jpeg_internal.hpp"
#include "exif.hpp"
#include "logger.hpp"
#include "sr_marker.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <print>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

extern "C" {
#include <png.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include <webp/encode.h>
#include <webp/mux.h>
#include <libdeflate.h>
#include <zlib.h>
#include <expected>
}

namespace upix::detail {

namespace {

// Attach ICCP, EXIF, and XMP chunks to an initialized WebPMux, assemble into
// encoded, and release libwebpmux resources. When ok is false, skips chunk
// attachment and assembly, leaves encoded untouched, frees mux, and returns false.
auto webp_mux_attach_and_assemble(WebPMux* mux, bool ok,
                                  std::vector<uint8_t>& encoded,
                                  const std::string& xmp,
                                  const ImageMetadata& metadata) -> bool {
    if (mux == nullptr) {
        return false;
    }
    if (ok && !metadata.icc.empty()) {
        const WebPData icc_chunk{metadata.icc.data(), metadata.icc.size()};
        ok = WebPMuxSetChunk(mux, "ICCP", &icc_chunk, 1) == WEBP_MUX_OK;
    }
    if (ok && !metadata.exif.empty()) {
        const auto tiff = exif::strip_exif_header(metadata.exif);
        if (!tiff.empty()) {
            const WebPData exif_chunk{tiff.data(), tiff.size()};
            ok = WebPMuxSetChunk(mux, "EXIF", &exif_chunk, 1) == WEBP_MUX_OK;
        }
    }
    if (ok && !xmp.empty()) {
        const WebPData xmp_chunk{
            reinterpret_cast<const uint8_t*>(xmp.data()), xmp.size()};
        ok = WebPMuxSetChunk(mux, "XMP ", &xmp_chunk, 1) == WEBP_MUX_OK;
    }
    WebPData assembled{nullptr, 0};
    if (ok && WebPMuxAssemble(mux, &assembled) == WEBP_MUX_OK) {
        encoded.assign(assembled.bytes, assembled.bytes + assembled.size);
    } else {
        ok = false;
    }
    WebPDataClear(&assembled);
    WebPMuxDelete(mux);
    return ok;
}

// Wrap the encoded WebP into the extended (VP8X) container and attach
// ICCP, EXIF, and XMP chunks via libwebpmux post-pass — the Picture/encode API
// cannot carry metadata. Returns false (encoded untouched) on mux errors;
// callers degrade gracefully.
auto webp_attach_metadata(std::vector<uint8_t>& encoded, const std::string& xmp,
                          const ImageMetadata& metadata) -> bool {
    WebPMux* mux = WebPMuxNew();
    if (mux == nullptr) {
        return false;
    }
    const WebPData image{encoded.data(), encoded.size()};
    const bool ok = WebPMuxSetImage(mux, &image, 1) == WEBP_MUX_OK;
    return webp_mux_attach_and_assemble(mux, ok, encoded, xmp, metadata);
}

template <typename ImplT, typename CopyRowsFn>
void write_striped_png_rows(ImplT& impl, int y0, int rows, const void* data,
                            bool require_16bit, CopyRowsFn&& copy_rows) noexcept {
    {
        std::lock_guard<std::mutex> lk(impl.mtx);
        if (impl.poisoned || impl.finished || impl.abort) {
            return;
        }
        if (require_16bit && impl.bit_depth != 16) {
            impl.fail_locked(3, "streaming encoder fed 16-bit rows to an 8-bit writer");
            impl.cv_write.notify_all();
            return;
        }
        if (auto err = validate_streaming_row_band(y0, rows, data, impl.next_y, impl.height)) {
            impl.fail_locked(err->code, err->message);
            impl.cv_write.notify_all();
            return;
        }
        impl.next_y = y0 + rows;
    }

    int offset_rows = 0;
    while (offset_rows < rows) {
        {
            std::lock_guard<std::mutex> lk(impl.mtx);
            if (impl.poisoned || impl.abort) {
                return;
            }
        }
        const int take = std::min(rows - offset_rows, impl.stripe_rows - impl.accum_rows);
        try {
            const size_t needed = static_cast<size_t>(impl.stripe_rows) * impl.stride;
            if (impl.accum_raw.size() < needed) {
                impl.accum_raw.resize(needed);
            }
        } catch (...) {
            std::lock_guard<std::mutex> lk(impl.mtx);
            impl.fail_locked(5, "Out of memory buffering PNG stripe");
            impl.cv_write.notify_all();
            return;
        }
        uint8_t* dst =
            impl.accum_raw.data() + static_cast<size_t>(impl.accum_rows) * impl.stride;
        copy_rows(dst, offset_rows, take);
        impl.accum_rows += take;
        offset_rows += take;
        if (impl.accum_rows == impl.stripe_rows) {
            impl.flush_accum_stripe();
        }
    }
}

auto be16(const uint8_t* p) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

auto be32(const uint8_t* p) -> uint32_t {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

auto contains_upix_sr_marker(std::span<const uint8_t> data) -> bool {
    const std::string_view sv(
        reinterpret_cast<const char*>(data.data()), data.size());
    return sv.contains(sr_marker::kNamespaceUrn);
}

auto is_allowed_png_text_type(const std::array<char, 4>& type) -> bool {
    return std::memcmp(type.data(), "tEXt", 4) == 0 ||
           std::memcmp(type.data(), "zTXt", 4) == 0 ||
           std::memcmp(type.data(), "iTXt", 4) == 0;
}

auto zlib_inflate_bounded(std::span<const uint8_t> src, size_t max_out)
    -> std::vector<uint8_t> {
    if (src.empty() || max_out == 0) {
        return {};
    }
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) {
        return {};
    }
    struct InflateGuard {
        z_stream* p;
        ~InflateGuard() { inflateEnd(p); }
    } guard{&zs};

    std::vector<uint8_t> out;
    size_t in_off = 0;
    uint8_t chunk[16384];
    while (true) {
        if (zs.avail_in == 0 && in_off < src.size()) {
            const size_t feed = std::min<size_t>(
                src.size() - in_off, std::numeric_limits<uInt>::max());
            zs.next_in = const_cast<Bytef*>(src.data() + in_off);
            zs.avail_in = static_cast<uInt>(feed);
            in_off += feed;
        }
        zs.next_out = chunk;
        zs.avail_out = static_cast<uInt>(sizeof(chunk));
        const int rc = inflate(&zs, Z_NO_FLUSH);
        const size_t produced = sizeof(chunk) - zs.avail_out;
        if (produced > 0) {
            if (produced > max_out - out.size()) {
                return {};
            }
            out.insert(out.end(), chunk, chunk + produced);
        }
        if (rc == Z_STREAM_END) {
            return out;
        }
        if (rc != Z_OK) {
            return {};
        }
    }
}

auto build_png_iccp_payload(std::span<const uint8_t> icc) -> std::vector<uint8_t> {
    if (icc.empty() || icc.size() > kMaxIccBytes) {
        return {};
    }
    struct libdeflate_compressor* comp = libdeflate_alloc_compressor(6);
    if (comp == nullptr) {
        return {};
    }
    const size_t bound = libdeflate_zlib_compress_bound(comp, icc.size());
    static constexpr std::string_view kProfileName = "ICC Profile";
    std::vector<uint8_t> payload;
    payload.resize(kProfileName.size() + 2 + bound);
    std::memcpy(payload.data(), kProfileName.data(), kProfileName.size());
    payload[kProfileName.size()] = 0;      // NUL terminator
    payload[kProfileName.size() + 1] = 0;  // compression method: zlib deflate
    const size_t comp_size = libdeflate_zlib_compress(
        comp, icc.data(), icc.size(),
        payload.data() + kProfileName.size() + 2, bound);
    libdeflate_free_compressor(comp);
    if (comp_size == 0) {
        return {};
    }
    payload.resize(kProfileName.size() + 2 + comp_size);
    return payload;
}

auto build_png_phys_payload(const PngPhys& phys) -> std::array<uint8_t, 9> {
    return {
        static_cast<uint8_t>(phys.pixels_per_unit_x >> 24),
        static_cast<uint8_t>(phys.pixels_per_unit_x >> 16),
        static_cast<uint8_t>(phys.pixels_per_unit_x >> 8),
        static_cast<uint8_t>(phys.pixels_per_unit_x),
        static_cast<uint8_t>(phys.pixels_per_unit_y >> 24),
        static_cast<uint8_t>(phys.pixels_per_unit_y >> 16),
        static_cast<uint8_t>(phys.pixels_per_unit_y >> 8),
        static_cast<uint8_t>(phys.pixels_per_unit_y),
        phys.unit_specifier,
    };
}

auto extract_png_metadata(std::span<const uint8_t> buffer) -> ImageMetadata {
    ImageMetadata meta;
    static constexpr uint8_t kPngSig[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    if (buffer.size() < 8 || std::memcmp(buffer.data(), kPngSig, 8) != 0) {
        return meta;
    }
    size_t pos = 8;
    size_t total_text_bytes = 0;
    while (pos + 12 <= buffer.size()) {
        const uint32_t len = be32(buffer.data() + pos);
        const uint8_t* type = buffer.data() + pos + 4;
        if (static_cast<size_t>(len) > buffer.size() - (pos + 12)) {
            break;
        }
        const auto payload = buffer.subspan(pos + 8, len);
        pos += 12 + static_cast<size_t>(len);

        if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        if (std::memcmp(type, "eXIf", 4) == 0) {
            if (meta.exif.empty() && payload.size() <= kMaxExifBytes) {
                const auto tiff = exif::strip_exif_header(payload);
                if (!tiff.empty()) {
                    meta.exif.assign(tiff.begin(), tiff.end());
                }
            }
        } else if (std::memcmp(type, "iCCP", 4) == 0) {
            if (meta.icc.empty() && payload.size() >= 3) {
                const size_t max_name = std::min<size_t>(payload.size(), 80);
                size_t nul = 0;
                while (nul < max_name && payload[nul] != 0) {
                    ++nul;
                }
                if (nul >= 1 && nul + 2 < payload.size() && payload[nul] == 0 &&
                    payload[nul + 1] == 0) {
                    auto inflated = zlib_inflate_bounded(
                        payload.subspan(nul + 2), kMaxIccBytes);
                    if (!inflated.empty()) {
                        meta.icc = std::move(inflated);
                    }
                }
            }
        } else if (std::memcmp(type, "pHYs", 4) == 0) {
            if (!meta.png_phys.has_value() && payload.size() == 9 &&
                payload[8] <= 1) {
                meta.png_phys = PngPhys{
                    be32(payload.data()),
                    be32(payload.data() + 4),
                    payload[8],
                };
            }
        } else if (std::memcmp(type, "tEXt", 4) == 0 ||
                   std::memcmp(type, "zTXt", 4) == 0 ||
                   std::memcmp(type, "iTXt", 4) == 0) {
            if (std::memcmp(type, "iTXt", 4) == 0 &&
                contains_upix_sr_marker(payload)) {
                continue;
            }
            if (payload.size() <= kMaxPngTextChunkBytes &&
                meta.png_text_chunks.size() < kMaxPngTextChunks &&
                payload.size() <= kMaxTotalPngTextBytes - total_text_bytes) {
                PngTextChunk chunk;
                std::memcpy(chunk.type.data(), type, 4);
                chunk.data.assign(payload.begin(), payload.end());
                total_text_bytes += payload.size();
                meta.png_text_chunks.push_back(std::move(chunk));
            }
        }
    }
    return meta;
}

auto extract_jpeg_metadata(std::span<const uint8_t> buffer) -> ImageMetadata {
    ImageMetadata meta;
    const uint8_t* data = buffer.data();
    const size_t len = buffer.size();
    if (data == nullptr || len < 4 || data[0] != 0xFF || data[1] != 0xD8) {
        return meta;
    }

    uint8_t icc_total = 0;
    std::vector<std::vector<uint8_t>> icc_chunks;
    std::vector<bool> icc_seen;
    size_t icc_accum_bytes = 0;
    bool icc_corrupt = false;

    size_t pos = 2;
    while (pos + 4 <= len) {
        if (data[pos] != 0xFF) {
            break;
        }
        size_t m = pos + 1;
        while (m < len && data[m] == 0xFF) {
            ++m;
        }
        if (m >= len) {
            break;
        }
        const uint8_t marker = data[m];
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
            pos = m + 1;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) {
            break;
        }
        if (len - m < 3) {
            break;
        }
        const size_t seg_len = be16(data + m + 1);
        if (seg_len < 2) {
            break;
        }
        const size_t payload_len = seg_len - 2;
        const size_t seg_start = m + 3;
        if (payload_len > len - seg_start) {
            break;
        }
        const auto payload = buffer.subspan(seg_start, payload_len);
        if (marker == 0xE1 && meta.exif.empty() && payload.size() >= 6 &&
            std::memcmp(payload.data(), "Exif\0\0", 6) == 0 &&
            payload.size() - 6 <= kMaxExifBytes) {
            const auto tiff = exif::strip_exif_header(payload.subspan(6));
            if (!tiff.empty()) {
                meta.exif.assign(tiff.begin(), tiff.end());
            }
        } else if (marker == 0xE2 && !icc_corrupt && payload.size() >= 14 &&
                   std::memcmp(payload.data(), "ICC_PROFILE\0", 12) == 0) {
            const uint8_t seq = payload[12];
            const uint8_t total = payload[13];
            if (seq >= 1 && total >= 1 && seq <= total) {
                if (icc_total == 0) {
                    icc_total = total;
                    icc_chunks.resize(total);
                    icc_seen.assign(total, false);
                }
                if (total != icc_total) {
                    icc_corrupt = true;
                } else if (!icc_seen[seq - 1]) {
                    const size_t part_len = payload.size() - 14;
                    if (part_len > kMaxIccBytes - icc_accum_bytes) {
                        icc_corrupt = true;
                    } else {
                        icc_chunks[seq - 1].assign(
                            payload.begin() + 14, payload.end());
                        icc_seen[seq - 1] = true;
                        icc_accum_bytes += part_len;
                    }
                }
            }
        }
        pos = seg_start + payload_len;
    }

    if (!icc_corrupt && icc_total > 0 && icc_accum_bytes > 0) {
        bool complete = true;
        for (bool seen : icc_seen) {
            if (!seen) {
                complete = false;
                break;
            }
        }
        if (complete) {
            meta.icc.reserve(icc_accum_bytes);
            for (const auto& chunk : icc_chunks) {
                meta.icc.insert(meta.icc.end(), chunk.begin(), chunk.end());
            }
        }
    }
    return meta;
}

auto extract_webp_metadata(std::span<const uint8_t> buffer) -> ImageMetadata {
    ImageMetadata meta;
    if (buffer.empty()) {
        return meta;
    }
    const WebPData wp{buffer.data(), buffer.size()};
    WebPMux* mux = WebPMuxCreate(&wp, 0);
    if (mux == nullptr) {
        return meta;
    }
    WebPData chunk{nullptr, 0};
    if (WebPMuxGetChunk(mux, "EXIF", &chunk) == WEBP_MUX_OK &&
        chunk.bytes != nullptr && chunk.size > 0 && chunk.size <= kMaxExifBytes) {
        const auto tiff = exif::strip_exif_header({chunk.bytes, chunk.size});
        if (!tiff.empty()) {
            meta.exif.assign(tiff.begin(), tiff.end());
        }
    }
    chunk = WebPData{nullptr, 0};
    if (WebPMuxGetChunk(mux, "ICCP", &chunk) == WEBP_MUX_OK &&
        chunk.bytes != nullptr && chunk.size > 0 && chunk.size <= kMaxIccBytes) {
        meta.icc.assign(chunk.bytes, chunk.bytes + chunk.size);
    }
    WebPMuxDelete(mux);
    return meta;
}

// WebPPicture writer that appends into a std::vector (WebPEncode calls it
// once per encoded chunk; returning 0 aborts the encode).
auto webp_vector_writer(const uint8_t* data, size_t size,
                        const WebPPicture* picture) -> int {
    auto* out = static_cast<std::vector<uint8_t>*>(picture->custom_ptr);
    out->insert(out->end(), data, data + size);
    return 1;
}

auto png_compression_level_from_quality(int quality) -> int {
    const int clamped = std::clamp(quality, 1, 100);
    int level = ((100 - clamped) * 9 + 50) / 100;
    return std::clamp(level, 0, 9);
}

// PNG color type for the 1-4 channel 8-bit images this codebase produces
// (indexed by channel count; entry 0 unused).
constexpr uint8_t kPngColorTypeByChannels[5] = {0, 0, 4, 2, 6};

// libdeflate level for the PNG fast path: same numeric scale as the old
// zlib mapping. Measured on 4500x4500 RGB super-resolution output, the
// full PNG encode drops 639ms -> 245ms (2.6x) at default quality with
// files ~8% smaller; higher libdeflate levels shrink further but fall
// behind zlib-1 speed by level 6, so the identity mapping keeps the
// quality knob honest. libdeflate has no "stored"/0 level; its minimum
// is 1. An explicit EncoderOptions.png_level (0-9) overrides the
// quality-derived mapping.
auto png_zlib_level(int quality, const EncoderOptions& opts) -> int {
    if (opts.png_level >= 0) {
        return std::clamp(opts.png_level, 0, 9);
    }
    return png_compression_level_from_quality(quality);
}

auto append_png_u32(std::vector<uint8_t>& out, uint32_t value) -> void {
    for (const int shift : {24, 16, 8, 0}) {
        out.push_back(static_cast<uint8_t>(value >> shift));
    }
}

// Big-endian u32 into a fixed byte buffer (PNG IHDR fields).
constexpr auto put_be_u32(std::array<uint8_t, 13>& out, size_t offset,
                          uint32_t value) -> void {
    for (const int i : std::views::iota(0, 4)) {
        out[offset + static_cast<size_t>(i)] = static_cast<uint8_t>(value >> (24 - 8 * i));
    }
}

auto write_png_chunk(std::vector<uint8_t>& out, std::string_view type,
                     std::span<const uint8_t> data) -> void {
    append_png_u32(out, static_cast<uint32_t>(data.size()));
    const size_t crc_start = out.size();
    out.insert(out.end(), type.begin(), type.end());
    out.insert(out.end(), data.begin(), data.end());
    append_png_u32(out, libdeflate_crc32(0, out.data() + crc_start,
                                         4 + data.size()));
}

// iTXt payload carrying an XMP packet: the standard
// "XML:com.adobe.xmp" keyword, uncompressed, empty language tag and
// translated keyword, then the UTF-8 XML. Shared shape with the
// streaming-libpng path so both writers emit identical metadata.
auto build_png_xmp_itxt(std::string_view xmp) -> std::vector<uint8_t> {
    static constexpr std::string_view kXmpKeyword = "XML:com.adobe.xmp";
    std::vector<uint8_t> payload;
    payload.reserve(kXmpKeyword.size() + 4 + xmp.size());
    payload.insert(payload.end(), kXmpKeyword.begin(), kXmpKeyword.end());
    payload.push_back(0);  // keyword terminator
    payload.push_back(0);  // compression flag: uncompressed
    payload.push_back(0);  // compression method: none
    payload.push_back(0);  // language tag: empty
    payload.push_back(0);  // translated keyword: empty
    payload.insert(payload.end(), xmp.begin(), xmp.end());
    return payload;
}

#if defined(__clang__) || defined(__GNUC__) || defined(_MSC_VER)
#define UPIX_RESTRICT __restrict
#else
#define UPIX_RESTRICT
#endif

template <size_t kChannels>
void avg_filter_rows_ch(const uint8_t* UPIX_RESTRICT src,
                        const uint8_t* UPIX_RESTRICT prev_first,
                        uint8_t* UPIX_RESTRICT filtered,
                        size_t stride,
                        int y_begin,
                        int y_end) noexcept {
    for (int y = y_begin; y < y_end; ++y) {
        const uint8_t* UPIX_RESTRICT row = src + static_cast<size_t>(y) * stride;
        uint8_t* UPIX_RESTRICT dst = filtered + static_cast<size_t>(y) * (stride + 1);
        dst[0] = 3;  // PNG filter type Average (0=none 1=sub 2=up 3=avg 4=paeth)
        uint8_t* UPIX_RESTRICT out = dst + 1;
        const uint8_t* UPIX_RESTRICT prev = (y == 0) ? prev_first : (row - stride);
        if (prev == nullptr) {
            for (size_t x = 0; x < kChannels; ++x) {
                out[x] = row[x];
            }
            for (size_t x = kChannels; x < stride; ++x) {
                out[x] = static_cast<uint8_t>(row[x] - (row[x - kChannels] >> 1));
            }
        } else {
            for (size_t x = 0; x < kChannels; ++x) {
                out[x] = static_cast<uint8_t>(row[x] - (prev[x] >> 1));
            }
            for (size_t x = kChannels; x < stride; ++x) {
                out[x] = static_cast<uint8_t>(
                    row[x] - ((static_cast<unsigned>(row[x - kChannels]) +
                               static_cast<unsigned>(prev[x])) >> 1));
            }
        }
    }
}

void avg_filter_rows(const uint8_t* src,
                     const uint8_t* prev_first,
                     uint8_t* filtered,
                     size_t stride,
                     int bpp,
                     int y_begin,
                     int y_end) noexcept {
    switch (bpp) {
        case 1: avg_filter_rows_ch<1>(src, prev_first, filtered, stride, y_begin, y_end); break;
        case 2: avg_filter_rows_ch<2>(src, prev_first, filtered, stride, y_begin, y_end); break;
        case 3: avg_filter_rows_ch<3>(src, prev_first, filtered, stride, y_begin, y_end); break;
        case 4: avg_filter_rows_ch<4>(src, prev_first, filtered, stride, y_begin, y_end); break;
        case 6: avg_filter_rows_ch<6>(src, prev_first, filtered, stride, y_begin, y_end); break;
        case 8: avg_filter_rows_ch<8>(src, prev_first, filtered, stride, y_begin, y_end); break;
        default: break;
    }
}

void copy_u16_to_be_bytes(const uint16_t* UPIX_RESTRICT src,
                          uint8_t* UPIX_RESTRICT dst,
                          size_t sample_count) noexcept {
    for (size_t i = 0; i < sample_count; ++i) {
        const uint16_t v = src[i];
        dst[i * 2] = static_cast<uint8_t>(v >> 8);
        dst[i * 2 + 1] = static_cast<uint8_t>(v & 0xFFu);
    }
}

// Per-worker reusable zlib raw-DEFLATE state + scratch buffer for striped PNG
// compression: eliminates per-stripe deflateInit2/deflateEnd (~256 KiB alloc).
struct ZlibSlot {
    z_stream zs{};
    int level = -1;
    bool initialized = false;
    std::vector<uint8_t> filtered_scratch;

    ~ZlibSlot() { release(); }

    void release() noexcept {
        if (initialized) {
            deflateEnd(&zs);
            zs = {};
            level = -1;
            initialized = false;
        }
        filtered_scratch.clear();
        filtered_scratch.shrink_to_fit();
    }

    bool prepare(int target_level) noexcept {
        if (initialized && level == target_level) {
            return deflateReset(&zs) == Z_OK;
        }
        if (initialized) {
            deflateEnd(&zs);
            initialized = false;
        }
        zs = {};
        if (deflateInit2(&zs, target_level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            return false;
        }
        level = target_level;
        initialized = true;
        return true;
    }
};

// Shared static worker pool for parallel PNG row filtering (save_png_libdeflate)
// and parallel raw-DEFLATE stripe compression (StripedPngWriter). Multiple
// concurrent callers push independent tasks onto the FIFO queue without
// thread oversubscription or cross-task deadlocks.
//
// Workers are spawned lazily on demand and retire after `idle_timeout_` of
// inactivity (freeing their stack ZlibSlot and returning 0 idle OS threads).
class PngWorkerPool {
public:
    static constexpr std::chrono::milliseconds kDefaultIdleTimeout{30000};

    struct Task {
        void (*fn)(void*, ZlibSlot&) noexcept = nullptr;
        void* ctx = nullptr;
    };

    struct ParallelForJob {
        void (*fn)(void*, int, int) noexcept = nullptr;
        void* ctx = nullptr;
        int height = 0;
        int chunk_rows = 16;
        std::atomic<int> next_y{0};
        std::atomic<size_t> remaining_workers{0};
        std::mutex done_mtx;
        std::condition_variable done_cv;

        void run_slices() noexcept {
            while (true) {
                const int y0 = next_y.fetch_add(chunk_rows, std::memory_order_relaxed);
                if (y0 >= height) {
                    break;
                }
                const int y1 = std::min(y0 + chunk_rows, height);
                fn(ctx, y0, y1);
            }
        }

        static void worker_entry(void* raw, ZlibSlot&) noexcept {
            auto* self = static_cast<ParallelForJob*>(raw);
            self->run_slices();
            if (self->remaining_workers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(self->done_mtx);
                self->done_cv.notify_one();
            }
        }
    };

    static auto instance() -> PngWorkerPool& {
        static PngWorkerPool pool;
        return pool;
    }

    auto worker_count() const noexcept -> size_t {
        std::lock_guard<std::mutex> lk(mtx_);
        return workers_.size();
    }

    void set_idle_timeout(std::chrono::milliseconds timeout) noexcept {
        const auto clamped = std::max(timeout, std::chrono::milliseconds{1});
        {
            std::lock_guard<std::mutex> lk(mtx_);
            idle_timeout_ = clamped;
            ++timeout_generation_;
        }
        cv_.notify_all();
    }

    auto idle_timeout() const noexcept -> std::chrono::milliseconds {
        std::lock_guard<std::mutex> lk(mtx_);
        return idle_timeout_;
    }

    void release_idle_resources() noexcept {
        std::lock_guard<std::mutex> lk(inline_mtx_);
        inline_slot_.release();
    }

    auto stats() const noexcept -> PngWorkerPoolStats {
        PngWorkerPoolStats out{};
        out.max_workers = max_workers_;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            out.live_workers = workers_.size();
            out.running_threads = running_threads_;
        }
        {
            std::lock_guard<std::mutex> lk(inline_mtx_);
            out.inline_slot_initialized = inline_slot_.initialized;
            out.inline_slot_scratch_capacity = inline_slot_.filtered_scratch.capacity();
        }
        return out;
    }

    void touch_inline_slot_for_test(size_t scratch_bytes) noexcept {
        std::lock_guard<std::mutex> lk(inline_mtx_);
        (void)inline_slot_.prepare(1);
        try {
            inline_slot_.filtered_scratch.resize(scratch_bytes, 0x5Au);
        } catch (...) {
        }
    }

    void submit(void (*fn)(void*, ZlibSlot&) noexcept, void* ctx) noexcept {
        if (max_workers_ == 0) {
            std::lock_guard<std::mutex> lk(inline_mtx_);
            fn(ctx, inline_slot_);
            return;
        }
        bool run_inline = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stopping_) {
                run_inline = true;
            } else {
                queue_.push_back(Task{fn, ctx});
                const size_t needed = std::min(max_workers_, busy_workers_ + queue_.size());
                ensure_workers_locked(needed);
                if (workers_.empty()) {
                    queue_.pop_back();
                    run_inline = true;
                } else {
                    cv_.notify_one();
                }
            }
        }
        if (run_inline) {
            std::lock_guard<std::mutex> ilk(inline_mtx_);
            fn(ctx, inline_slot_);
        }
    }

    void dispatch_parallel_for(int height, void (*fn)(void*, int, int) noexcept, void* ctx) noexcept {
        if (max_workers_ == 0 || height <= 1) {
            fn(ctx, 0, height);
            return;
        }
        const size_t desired = std::min(max_workers_, static_cast<size_t>(height - 1));
        ParallelForJob job{fn, ctx, height, 16, {0}, {0}, {}, {}};
        size_t n_workers = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stopping_) {
                n_workers = 0;
            } else {
                ensure_workers_locked(desired);
                n_workers = std::min(desired, workers_.size());
                if (n_workers > 0) {
                    const int total_threads = static_cast<int>(n_workers) + 1;
                    job.chunk_rows = std::max(8, height / (total_threads * 4));
                    job.remaining_workers.store(n_workers, std::memory_order_relaxed);
                    for (size_t i = 0; i < n_workers; ++i) {
                        queue_.push_back(Task{&ParallelForJob::worker_entry, &job});
                    }
                    cv_.notify_all();
                }
            }
        }
        if (n_workers == 0) {
            fn(ctx, 0, height);
            return;
        }
        job.run_slices();
        std::unique_lock<std::mutex> dlk(job.done_mtx);
        job.done_cv.wait(dlk, [&job] {
            return job.remaining_workers.load(std::memory_order_acquire) == 0;
        });
    }

private:
    struct WorkerEntry {
        uint64_t id = 0;
        std::jthread thread;
    };

    PngWorkerPool() {
        const auto hw = std::thread::hardware_concurrency();
        const size_t total = hw > 1 ? std::min<size_t>(hw, 8u) : 1u;
        max_workers_ = total > 1 ? total - 1 : 0;
        workers_.reserve(max_workers_);
    }

    ~PngWorkerPool() {
        std::vector<WorkerEntry> to_join;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stopping_ = true;
            for (auto& w : workers_) {
                w.thread.request_stop();
            }
            to_join = std::move(workers_);
            workers_.clear();
        }
        cv_.notify_all();
        to_join.clear();
        std::unique_lock<std::mutex> lk(mtx_);
        exit_cv_.wait(lk, [this] { return running_threads_ == 0; });
    }

    PngWorkerPool(const PngWorkerPool&) = delete;
    PngWorkerPool& operator=(const PngWorkerPool&) = delete;

    void ensure_workers_locked(size_t target) noexcept {
        while (workers_.size() < target) {
            const uint64_t worker_id = ++next_worker_id_;
            ++running_threads_;
            try {
                workers_.push_back(WorkerEntry{
                    worker_id,
                    std::jthread([this, worker_id](std::stop_token st) { worker_loop(st, worker_id); }),
                });
            } catch (const std::system_error&) {
                --running_threads_;
                break;
            }
        }
    }

    auto detach_worker_locked(uint64_t worker_id) noexcept -> std::jthread {
        for (size_t i = 0; i < workers_.size(); ++i) {
            if (workers_[i].id == worker_id) {
                std::jthread self = std::move(workers_[i].thread);
                if (i + 1 < workers_.size()) {
                    workers_[i] = std::move(workers_.back());
                }
                workers_.pop_back();
                return self;
            }
        }
        return {};
    }

    void worker_loop(std::stop_token st, uint64_t worker_id) noexcept {
        ZlibSlot zslot;
        bool detached_on_idle = false;
        std::jthread self_thread;
        while (true) {
            Task task;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                const uint64_t timeout_gen = timeout_generation_;
                const auto timeout = idle_timeout_;
                const bool woke = cv_.wait_for(lk, st, timeout, [this, timeout_gen] {
                    return !queue_.empty() || stopping_ || timeout_generation_ != timeout_gen;
                });
                if (!queue_.empty()) {
                    task = queue_.front();
                    queue_.pop_front();
                    ++busy_workers_;
                } else if (stopping_ || st.stop_requested()) {
                    break;
                } else if (timeout_generation_ != timeout_gen) {
                    continue;
                } else if (!woke) {
                    self_thread = detach_worker_locked(worker_id);
                    detached_on_idle = true;
                    break;
                } else {
                    continue;
                }
            }
            task.fn(task.ctx, zslot);
            {
                std::lock_guard<std::mutex> lk(mtx_);
                --busy_workers_;
            }
        }
        zslot.release();
        if (detached_on_idle && self_thread.joinable()) {
            self_thread.detach();
        }
        std::lock_guard<std::mutex> lk(mtx_);
        if (--running_threads_ == 0) {
            exit_cv_.notify_all();
        }
    }

    size_t max_workers_ = 0;
    mutable std::mutex mtx_;
    std::condition_variable_any cv_;
    std::condition_variable exit_cv_;
    std::deque<Task> queue_;
    std::chrono::milliseconds idle_timeout_ = kDefaultIdleTimeout;
    uint64_t timeout_generation_ = 0;
    uint64_t next_worker_id_ = 0;
    size_t busy_workers_ = 0;
    size_t running_threads_ = 0;
    bool stopping_ = false;
    mutable std::mutex inline_mtx_;
    ZlibSlot inline_slot_;
    std::vector<WorkerEntry> workers_; // Declared last: stopped & joined first.
};

class PngOutputSink {
public:
    virtual ~PngOutputSink() = default;
    virtual auto write_bytes(const uint8_t* data, size_t size) noexcept -> bool = 0;
    virtual auto finish() noexcept -> bool { return true; }
    virtual void close() noexcept {}
    virtual void discard() noexcept {}
    virtual auto publish() -> std::expected<void, ImageError> { return {}; }
    virtual auto write_error_code() const noexcept -> int = 0;
    virtual auto write_error_message() const -> std::string = 0;
};

class FilePngSink final : public PngOutputSink {
public:
    static auto
    open(const std::filesystem::path& final_path) -> std::expected<std::unique_ptr<PngOutputSink>, ImageError> {
        auto sink = std::make_unique<FilePngSink>();
        sink->final_path_ = final_path;
        sink->tmp_path_ = staging_path_for(final_path);
        sink->file_ = std::fopen(sink->tmp_path_.string().c_str(), "wb");
        if (sink->file_ == nullptr) {
            return std::unexpected(ImageError{3, "Cannot open file for writing: " + sink->tmp_path_.string()});
        }
        std::setvbuf(sink->file_, nullptr, _IOFBF, 256 * 1024);
        return sink;
    }

    ~FilePngSink() override { close(); }

    auto write_bytes(const uint8_t* data, size_t size) noexcept -> bool override {
        return size == 0 || std::fwrite(data, 1, size, file_) == size;
    }

    auto finish() noexcept -> bool override { return detail::close_file_checked(file_); }

    void close() noexcept override {
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    void discard() noexcept override { detail::discard_staged_file(tmp_path_); }

    auto publish() -> std::expected<void, ImageError> override { return publish_staged_file(tmp_path_, final_path_); }

    auto write_error_code() const noexcept -> int override { return 4; }

    auto write_error_message() const -> std::string override { return "Failed to write file: " + final_path_.string(); }

private:
    std::filesystem::path final_path_;
    std::filesystem::path tmp_path_;
    std::FILE* file_ = nullptr;
};

class MemoryPngSink final : public PngOutputSink {
public:
    explicit MemoryPngSink(std::vector<uint8_t>& out) : out_(&out) { out_->clear(); }

    auto write_bytes(const uint8_t* data, size_t size) noexcept -> bool override {
        if (size == 0) {
            return true;
        }
        try {
            out_->insert(out_->end(), data, data + size);
            return true;
        } catch (...) {
            return false;
        }
    }

    void discard() noexcept override { out_->clear(); }

    auto write_error_code() const noexcept -> int override { return 5; }

    auto write_error_message() const -> std::string override { return "Out of memory writing PNG buffer"; }

private:
    std::vector<uint8_t>* out_ = nullptr;
};

auto write_png_chunk_to_sink(PngOutputSink& sink, const char type[4], const uint8_t* p1, size_t n1, const uint8_t* p2,
                             size_t n2) noexcept -> bool {
    const size_t total = n1 + n2;
    const uint32_t len32 = static_cast<uint32_t>(total);
    uint8_t hdr[8] = {
        static_cast<uint8_t>(len32 >> 24),
        static_cast<uint8_t>(len32 >> 16),
        static_cast<uint8_t>(len32 >> 8),
        static_cast<uint8_t>(len32),
        static_cast<uint8_t>(type[0]),
        static_cast<uint8_t>(type[1]),
        static_cast<uint8_t>(type[2]),
        static_cast<uint8_t>(type[3])
    };
    if (!sink.write_bytes(hdr, 8)) {
        return false;
    }
    uint32_t crc = libdeflate_crc32(0, type, 4);
    if (n1 > 0) {
        if (!sink.write_bytes(p1, n1)) {
            return false;
        }
        crc = libdeflate_crc32(crc, p1, n1);
    }
    if (n2 > 0) {
        if (!sink.write_bytes(p2, n2)) {
            return false;
        }
        crc = libdeflate_crc32(crc, p2, n2);
    }
    const uint8_t crc_be[4] = {
        static_cast<uint8_t>(crc >> 24),
        static_cast<uint8_t>(crc >> 16),
        static_cast<uint8_t>(crc >> 8),
        static_cast<uint8_t>(crc)
    };
    return sink.write_bytes(crc_be, 4);
}

auto validate_striped_png_params(int width, int height, int channels, int bit_depth) -> std::optional<ImageError> {
    if (width <= 0 || height <= 0) {
        return ImageError{3, "Invalid PNG dimensions"};
    }
    if (channels < 1 || channels > 4) {
        return ImageError{3, "Unsupported channel count for PNG: " + std::to_string(channels)};
    }
    if (bit_depth != 8 && bit_depth != 16) {
        return ImageError{3, "Unsupported bit depth for PNG: " + std::to_string(bit_depth)};
    }
    return std::nullopt;
}

// Hand-rolled PNG writer for 8-bit or 16-bit, 1-4 channels, non-interlaced.
// Fixed AVG row filter + libdeflate zlib stream + libdeflate CRC32.
// Returns false only on invalid dimensions or compressor allocation/compress
// failure (OOM-class).
auto save_png_libdeflate(const Image& image, std::vector<uint8_t>& out, int level,
                         int target_bit_depth,
                         const std::string& xmp,
                         const ImageMetadata& metadata) -> bool {
    const int width = image.width();
    const int height = image.height();
    const int channels = image.channels();
    if (width <= 0 || height <= 0 || channels < 1 || channels > 4) {
        return false;
    }
    if (target_bit_depth != 8 && target_bit_depth != 16) {
        return false;
    }

    const int bytes_per_sample = target_bit_depth == 16 ? 2 : 1;
    const int bpp = channels * bytes_per_sample;
    const size_t stride = static_cast<size_t>(width) * static_cast<size_t>(bpp);
    const size_t sample_count =
        static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);

    const uint8_t* src_bytes = nullptr;
    std::unique_ptr<uint8_t[]> converted_buf;
    if (target_bit_depth == 8) {
        if (!image.is_16bit()) {
            src_bytes = image.data();
        } else {
            converted_buf = std::make_unique_for_overwrite<uint8_t[]>(sample_count);
            const uint16_t* src16 = image.data16();
            for (size_t i = 0; i < sample_count; ++i) {
                converted_buf[i] = Image::downconvert_u16_to_u8(src16[i]);
            }
            src_bytes = converted_buf.get();
        }
    } else {
        converted_buf = std::make_unique_for_overwrite<uint8_t[]>(sample_count * 2u);
        if (image.is_16bit()) {
            copy_u16_to_be_bytes(image.data16(), converted_buf.get(), sample_count);
        } else {
            const uint8_t* src8 = image.data();
            for (size_t i = 0; i < sample_count; ++i) {
                const uint8_t v = src8[i];
                converted_buf[i * 2] = v;
                converted_buf[i * 2 + 1] = v;
            }
        }
        src_bytes = converted_buf.get();
    }

    // AVG-filter every row: dst = raw - floor((left + up) / 2), modulo 256.
    // Filter choice affects only encoded size, never decoded pixels.
    // Rows are independent (each reads two *raw* source rows), so large
    // images filter in parallel; the buffers are written in full below,
    // so they are allocated uninitialized to skip a ~600 MB memset each.
    const auto filter_start = std::chrono::steady_clock::now();
    const auto filtered_bytes = (stride + 1) * static_cast<size_t>(height);
    auto filtered = std::make_unique_for_overwrite<uint8_t[]>(filtered_bytes);
    struct FilterCtx {
        const uint8_t* src;
        uint8_t* filtered;
        size_t stride;
        int bpp;
    } ctx{src_bytes, filtered.get(), stride, bpp};

    constexpr size_t parallel_threshold = 16u << 20;  // filter cost ~bandwidth-bound
    if (filtered_bytes >= parallel_threshold && height > 1) {
        PngWorkerPool::instance().dispatch_parallel_for(
            height,
            [](void* raw_ctx, int y_begin, int y_end) noexcept {
                const auto* c = static_cast<const FilterCtx*>(raw_ctx);
                avg_filter_rows(c->src, nullptr, c->filtered, c->stride, c->bpp, y_begin, y_end);
            },
            &ctx);
    } else {
        avg_filter_rows(ctx.src, nullptr, ctx.filtered, ctx.stride, ctx.bpp, 0, height);
    }

    struct libdeflate_compressor* compressor = libdeflate_alloc_compressor(level);
    if (compressor == nullptr) {
        return false;
    }
    const auto filter_done = std::chrono::steady_clock::now();
    const auto bound = libdeflate_zlib_compress_bound(compressor, filtered_bytes);
    auto compressed = std::make_unique_for_overwrite<uint8_t[]>(bound);
    const size_t compressed_size = libdeflate_zlib_compress(
        compressor, filtered.get(), filtered_bytes, compressed.get(), bound);
    libdeflate_free_compressor(compressor);
    const auto compress_done = std::chrono::steady_clock::now();
    if (std::getenv("UPIX_PIPELINE_TIMER") != nullptr) {
        std::print(stderr, "[PERF] png save {}x{}: filter={}ms compress={}ms\n",
                   width, height,
                   static_cast<size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                       filter_done - filter_start).count()),
                   static_cast<size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                       compress_done - filter_done).count()));
    }
    if (compressed_size == 0) {
        return false;
    }

    size_t meta_reserve = 256 + xmp.size() + metadata.exif.size() + metadata.icc.size();
    for (const auto& tc : metadata.png_text_chunks) {
        meta_reserve += tc.data.size() + 12;
    }
    out.clear();
    out.reserve(compressed_size + meta_reserve);
    static constexpr uint8_t signature[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    out.insert(out.end(), signature, signature + 8);

    std::array<uint8_t, 13> ihdr{};
    put_be_u32(ihdr, 0, static_cast<uint32_t>(width));
    put_be_u32(ihdr, 4, static_cast<uint32_t>(height));
    ihdr[8] = static_cast<uint8_t>(target_bit_depth);  // bit depth (8 or 16)
    ihdr[9] = kPngColorTypeByChannels[channels];
    ihdr[10] = 0;  // compression: deflate
    ihdr[11] = 0;  // filter: adaptive (per-row bytes carry the actual type)
    ihdr[12] = 0;  // interlace: none
    write_png_chunk(out, "IHDR", ihdr);
    if (!metadata.icc.empty()) {
        const auto iccp = build_png_iccp_payload(metadata.icc);
        if (!iccp.empty()) {
            write_png_chunk(out, "iCCP", iccp);
        }
    }
    if (metadata.png_phys.has_value()) {
        const auto phys = build_png_phys_payload(*metadata.png_phys);
        write_png_chunk(out, "pHYs", phys);
    }
    if (!metadata.exif.empty()) {
        const auto tiff = exif::strip_exif_header(metadata.exif);
        if (!tiff.empty()) {
            write_png_chunk(out, "eXIf", tiff);
        }
    }
    if (!xmp.empty()) {
        const auto itxt = build_png_xmp_itxt(xmp);
        write_png_chunk(out, "iTXt", itxt);
    }
    for (const auto& tc : metadata.png_text_chunks) {
        if (!is_allowed_png_text_type(tc.type)) {
            continue;
        }
        if (std::memcmp(tc.type.data(), "iTXt", 4) == 0 &&
            contains_upix_sr_marker(tc.data)) {
            continue;
        }
        write_png_chunk(out, std::string_view(tc.type.data(), 4), tc.data);
    }
    write_png_chunk(out, "IDAT", {compressed.get(), compressed_size});
    write_png_chunk(out, "IEND", {});
    return true;
}

struct DecompressGuard {
    jpeg_decompress_struct* p;
    ~DecompressGuard() { jpeg_destroy_decompress(p); }
};
struct CompressGuard {
    jpeg_compress_struct* p;
    ~CompressGuard() { jpeg_destroy_compress(p); }
};

} // namespace

void release_png_worker_pool_idle_resources() noexcept { PngWorkerPool::instance().release_idle_resources(); }

void set_png_worker_pool_idle_timeout(std::chrono::milliseconds timeout) noexcept {
    PngWorkerPool::instance().set_idle_timeout(timeout);
}

auto png_worker_pool_idle_timeout() noexcept -> std::chrono::milliseconds {
    return PngWorkerPool::instance().idle_timeout();
}

auto png_worker_pool_stats() noexcept -> PngWorkerPoolStats { return PngWorkerPool::instance().stats(); }

void png_worker_pool_touch_inline_slot_for_test(size_t scratch_bytes) noexcept {
    PngWorkerPool::instance().touch_inline_slot_for_test(scratch_bytes);
}

struct StripedPngWriter::Impl {
    static constexpr size_t kMaxInFlightStripes = 24;

    struct StripeTask {
        Impl* impl = nullptr;
        size_t stripe_id = 0;
        int rows = 0;
        std::vector<uint8_t> raw;
        std::vector<uint8_t> prev;
    };

    struct CompletedSlot {
        bool ready = false;
        size_t filtered_len = 0;
        uint32_t adler = 1;
        std::vector<uint8_t> comp;
    };

    std::unique_ptr<PngOutputSink> sink;
    int width = 0;
    int height = 0;
    int channels = 0;
    int bit_depth = 8;
    int bpp = 0;
    int level = 1;
    size_t stride = 0;
    int stripe_rows = 16;

    // Producer-only stripe accumulator.
    std::vector<uint8_t> accum_raw;
    std::vector<uint8_t> prev_row;
    int accum_rows = 0;
    int next_y = 0;

    std::mutex mtx;
    std::condition_variable cv_space;
    std::condition_variable cv_write;
    std::condition_variable cv_tasks_done;

    std::array<StripeTask, kMaxInFlightStripes> tasks{};
    std::array<CompletedSlot, kMaxInFlightStripes> completed{};
    std::vector<std::vector<uint8_t>> free_raw_pool;
    std::vector<std::vector<uint8_t>> free_prev_pool;
    std::vector<std::vector<uint8_t>> free_comp_pool;

    size_t next_submit_id = 0;
    size_t next_write_id = 0;
    size_t in_flight = 0;
    size_t active_worker_tasks = 0;

    bool poisoned = false;
    bool finished = false;
    bool abort = false;
    bool published = false;
    ImageError error{0, ""};

    std::jthread writer_thread;

    void fail_locked(int code, const std::string& msg) {
        record_first_error(poisoned, error, code, msg);
    }

    auto init_and_start(std::unique_ptr<PngOutputSink> out_sink, int w, int h, int ch, int lv, const std::string& xmp,
                        const ImageMetadata& metadata, int depth) -> std::expected<void, ImageError> {
        sink = std::move(out_sink);
        width = w;
        height = h;
        channels = ch;
        bit_depth = depth;
        bpp = channels * (bit_depth / 8);
        level = lv < 1 ? 1 : std::clamp(lv, 1, 9);
        stride = static_cast<size_t>(width) * static_cast<size_t>(bpp);
        stripe_rows = std::clamp(static_cast<int>((1024u * 1024u) / (stride + 1u)), 16, 256);

        static constexpr uint8_t signature[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
        bool header_ok = sink->write_bytes(signature, 8);
        if (header_ok) {
            std::array<uint8_t, 13> ihdr{};
            put_be_u32(ihdr, 0, static_cast<uint32_t>(width));
            put_be_u32(ihdr, 4, static_cast<uint32_t>(height));
            ihdr[8] = static_cast<uint8_t>(bit_depth);
            ihdr[9] = kPngColorTypeByChannels[channels];
            ihdr[10] = 0;
            ihdr[11] = 0;
            ihdr[12] = 0;
            header_ok = write_png_chunk_to_sink(*sink, "IHDR", ihdr.data(), ihdr.size(), nullptr, 0);
        }
        if (header_ok && !metadata.icc.empty()) {
            const auto iccp = build_png_iccp_payload(metadata.icc);
            if (!iccp.empty()) {
                header_ok = write_png_chunk_to_sink(*sink, "iCCP", iccp.data(), iccp.size(), nullptr, 0);
            }
        }
        if (header_ok && metadata.png_phys.has_value()) {
            const auto phys = build_png_phys_payload(*metadata.png_phys);
            header_ok = write_png_chunk_to_sink(*sink, "pHYs", phys.data(), phys.size(), nullptr, 0);
        }
        if (header_ok && !metadata.exif.empty()) {
            const auto tiff = exif::strip_exif_header(metadata.exif);
            if (!tiff.empty()) {
                header_ok = write_png_chunk_to_sink(*sink, "eXIf", tiff.data(), tiff.size(), nullptr, 0);
            }
        }
        if (header_ok && !xmp.empty()) {
            const auto itxt = build_png_xmp_itxt(xmp);
            header_ok = write_png_chunk_to_sink(*sink, "iTXt", itxt.data(), itxt.size(), nullptr, 0);
        }
        if (header_ok) {
            for (const auto& tc : metadata.png_text_chunks) {
                if (!is_allowed_png_text_type(tc.type)) {
                    continue;
                }
                if (std::memcmp(tc.type.data(), "iTXt", 4) == 0 && contains_upix_sr_marker(tc.data)) {
                    continue;
                }
                if (!write_png_chunk_to_sink(*sink, tc.type.data(), tc.data.data(), tc.data.size(), nullptr, 0)) {
                    header_ok = false;
                    break;
                }
            }
        }
        if (!header_ok) {
            const ImageError err{sink->write_error_code(), sink->write_error_message()};
            sink->close();
            sink->discard();
            return std::unexpected(err);
        }

        try {
            writer_thread = std::jthread([this] { writer_loop(); });
        } catch (const std::exception& e) {
            sink->close();
            sink->discard();
            return std::unexpected(ImageError{5, std::string("Failed to start PNG writer thread: ") + e.what()});
        }
        return {};
    }

    static void stripe_worker_fn(void* raw_ctx, ZlibSlot& zslot) noexcept {
        auto* task = static_cast<StripeTask*>(raw_ctx);
        Impl* impl = task->impl;
        const size_t stripe_id = task->stripe_id;
        const int rows = task->rows;

        std::vector<uint8_t> comp_buf;
        {
            std::lock_guard<std::mutex> lk(impl->mtx);
            if (impl->poisoned || impl->abort) {
                if (impl->free_raw_pool.size() < kMaxInFlightStripes && !task->raw.empty()) {
                    impl->free_raw_pool.push_back(std::move(task->raw));
                }
                if (impl->free_prev_pool.size() < kMaxInFlightStripes && !task->prev.empty()) {
                    impl->free_prev_pool.push_back(std::move(task->prev));
                }
                if (--impl->active_worker_tasks == 0) {
                    impl->cv_tasks_done.notify_all();
                }
                return;
            }
            if (!impl->free_comp_pool.empty()) {
                comp_buf = std::move(impl->free_comp_pool.back());
                impl->free_comp_pool.pop_back();
            }
        }

        const size_t filtered_len = static_cast<size_t>(rows) * (impl->stride + 1u);
        uint32_t adler = 1;
        bool ok = true;
        std::string err_msg;

        try {
            zslot.filtered_scratch.resize(filtered_len);
            avg_filter_rows(
                task->raw.data(),
                task->prev.empty() ? nullptr : task->prev.data(),
                zslot.filtered_scratch.data(),
                impl->stride,
                impl->bpp,
                0,
                rows);
            adler = libdeflate_adler32(1u, zslot.filtered_scratch.data(), filtered_len);

            if (!zslot.prepare(impl->level)) {
                ok = false;
                err_msg = "PNG zlib deflateInit2/Reset failed";
            } else {
                const uLong bound =
                    deflateBound(&zslot.zs, static_cast<uLong>(filtered_len)) + 16u;
                comp_buf.resize(bound);
                zslot.zs.next_in = zslot.filtered_scratch.data();
                zslot.zs.avail_in = static_cast<uInt>(filtered_len);
                zslot.zs.next_out = comp_buf.data();
                zslot.zs.avail_out = static_cast<uInt>(comp_buf.size());

                while (true) {
                    const int rc = deflate(&zslot.zs, Z_SYNC_FLUSH);
                    if (rc != Z_OK && rc != Z_BUF_ERROR) {
                        ok = false;
                        err_msg = "PNG zlib deflate failed";
                        break;
                    }
                    if (zslot.zs.avail_in == 0 && zslot.zs.avail_out > 0) {
                        break;
                    }
                    const size_t used = zslot.zs.total_out;
                    comp_buf.resize(comp_buf.size() * 2u + 1024u);
                    zslot.zs.next_out = comp_buf.data() + used;
                    zslot.zs.avail_out = static_cast<uInt>(comp_buf.size() - used);
                }
                if (ok) {
                    comp_buf.resize(static_cast<size_t>(zslot.zs.total_out));
                }
            }
        } catch (const std::exception& e) {
            ok = false;
            err_msg = std::string("PNG stripe encode failed: ") + e.what();
        } catch (...) {
            ok = false;
            err_msg = "PNG stripe encode failed";
        }

        std::lock_guard<std::mutex> lk(impl->mtx);
        if (impl->free_raw_pool.size() < kMaxInFlightStripes && !task->raw.empty()) {
            impl->free_raw_pool.push_back(std::move(task->raw));
        }
        if (impl->free_prev_pool.size() < kMaxInFlightStripes && !task->prev.empty()) {
            impl->free_prev_pool.push_back(std::move(task->prev));
        }
        if (!ok) {
            impl->fail_locked(20, err_msg);
            impl->cv_write.notify_all();
            impl->cv_space.notify_all();
        } else if (!impl->poisoned && !impl->abort) {
            const size_t slot = stripe_id % kMaxInFlightStripes;
            impl->completed[slot] = CompletedSlot{true, filtered_len, adler, std::move(comp_buf)};
            if (stripe_id == impl->next_write_id) {
                impl->cv_write.notify_one();
            }
        }
        if (--impl->active_worker_tasks == 0) {
            impl->cv_tasks_done.notify_all();
        }
    }

    void writer_loop() noexcept {
        uint32_t total_adler = 1;
        while (true) {
            CompletedSlot slot_data;
            size_t cur_id = 0;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv_write.wait(lk, [this] {
                    return poisoned || abort ||
                           completed[next_write_id % kMaxInFlightStripes].ready ||
                           (finished && next_write_id == next_submit_id);
                });
                if (poisoned || abort) {
                    cv_space.notify_all();
                    return;
                }
                const size_t idx = next_write_id % kMaxInFlightStripes;
                if (completed[idx].ready) {
                    cur_id = next_write_id;
                    slot_data = std::move(completed[idx]);
                    completed[idx].ready = false;
                } else if (finished && next_write_id == next_submit_id) {
                    break;
                } else {
                    continue;
                }
            }

            const uint8_t* p1 = nullptr;
            size_t n1 = 0;
            uint8_t zlib_hdr[2] = {};
            if (cur_id == 0) {
                const unsigned flevel =
                    level <= 1 ? 0u : (level <= 5 ? 1u : (level == 6 ? 2u : 3u));
                const unsigned hdr16 = (0x78u << 8) | (flevel << 6);
                const unsigned check = (31u - (hdr16 % 31u)) % 31u;
                zlib_hdr[0] = 0x78;
                zlib_hdr[1] = static_cast<uint8_t>((flevel << 6) | check);
                p1 = zlib_hdr;
                n1 = 2;
            }
            const bool ok =
                write_png_chunk_to_sink(*sink, "IDAT", p1, n1, slot_data.comp.data(), slot_data.comp.size());
            if (ok) {
                total_adler = static_cast<uint32_t>(adler32_combine(
                    total_adler, slot_data.adler, static_cast<z_off_t>(slot_data.filtered_len)));
            }

            {
                std::lock_guard<std::mutex> lk(mtx);
                if (free_comp_pool.size() < kMaxInFlightStripes && !slot_data.comp.empty()) {
                    free_comp_pool.push_back(std::move(slot_data.comp));
                }
                ++next_write_id;
                --in_flight;
                if (!ok) {
                    fail_locked(sink->write_error_code(), sink->write_error_message());
                }
                cv_space.notify_all();
            }
            if (!ok) {
                return;
            }
        }

        bool ok = true;
        bool complete_feed = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            complete_feed = (next_y == height);
        }
        if (complete_feed) {
            const uint8_t trailer[6] = {
                0x03, 0x00,
                static_cast<uint8_t>(total_adler >> 24),
                static_cast<uint8_t>(total_adler >> 16),
                static_cast<uint8_t>(total_adler >> 8),
                static_cast<uint8_t>(total_adler)
            };
            ok = write_png_chunk_to_sink(*sink, "IDAT", trailer, sizeof(trailer), nullptr, 0) &&
                 write_png_chunk_to_sink(*sink, "IEND", nullptr, 0, nullptr, 0);
            if (!sink->finish()) {
                ok = false;
            }
        }
        if (!ok) {
            std::lock_guard<std::mutex> lk(mtx);
            fail_locked(sink->write_error_code(), sink->write_error_message());
            cv_space.notify_all();
        }
    }

    void flush_accum_stripe() noexcept {
        if (accum_rows <= 0) {
            return;
        }
        std::vector<uint8_t> next_prev;
        try {
            std::lock_guard<std::mutex> lk(mtx);
            if (!free_prev_pool.empty()) {
                next_prev = std::move(free_prev_pool.back());
                free_prev_pool.pop_back();
            }
        } catch (...) {}
        try {
            next_prev.resize(stride);
            std::memcpy(
                next_prev.data(),
                accum_raw.data() + static_cast<size_t>(accum_rows - 1) * stride,
                stride);
        } catch (...) {
            std::lock_guard<std::mutex> lk(mtx);
            fail_locked(5, "Out of memory buffering PNG row");
            cv_write.notify_all();
            return;
        }

        StripeTask* submitted_task = nullptr;
        {
            std::unique_lock<std::mutex> lk(mtx);
            cv_space.wait(lk, [this] {
                return poisoned || abort || in_flight < kMaxInFlightStripes;
            });
            if (poisoned || abort) {
                return;
            }
            const size_t stripe_id = next_submit_id++;
            const size_t slot = stripe_id % kMaxInFlightStripes;
            tasks[slot] = StripeTask{
                this,
                stripe_id,
                accum_rows,
                std::move(accum_raw),
                std::move(prev_row)
            };
            completed[slot].ready = false;
            ++in_flight;
            ++active_worker_tasks;
            submitted_task = &tasks[slot];

            if (!free_raw_pool.empty()) {
                accum_raw = std::move(free_raw_pool.back());
                free_raw_pool.pop_back();
            }
        }
        prev_row = std::move(next_prev);
        accum_rows = 0;

        PngWorkerPool::instance().submit(&stripe_worker_fn, submitted_task);
    }
};

auto StripedPngWriter::open(const std::filesystem::path& final_path, int width, int height, int channels, int level,
                            const std::string& xmp, const ImageMetadata& metadata,
                            int bit_depth) -> std::expected<std::unique_ptr<StripedPngWriter>, ImageError> {
    if (auto err = validate_striped_png_params(width, height, channels, bit_depth)) {
        return std::unexpected(*err);
    }
    auto sink = FilePngSink::open(final_path);
    if (!sink.has_value()) {
        return std::unexpected(sink.error());
    }
    std::unique_ptr<StripedPngWriter> writer(new StripedPngWriter());
    writer->impl_ = std::make_unique<Impl>();
    if (auto init =
            writer->impl_->init_and_start(std::move(*sink), width, height, channels, level, xmp, metadata, bit_depth);
        !init.has_value()) {
        return std::unexpected(init.error());
    }
    return writer;
}

auto StripedPngWriter::open_memory(std::vector<uint8_t>& out, int width, int height, int channels, int level,
                                   const std::string& xmp, const ImageMetadata& metadata,
                                   int bit_depth) -> std::expected<std::unique_ptr<StripedPngWriter>, ImageError> {
    if (auto err = validate_striped_png_params(width, height, channels, bit_depth)) {
        return std::unexpected(*err);
    }
    auto sink = std::make_unique<MemoryPngSink>(out);
    std::unique_ptr<StripedPngWriter> writer(new StripedPngWriter());
    writer->impl_ = std::make_unique<Impl>();
    if (auto init =
            writer->impl_->init_and_start(std::move(sink), width, height, channels, level, xmp, metadata, bit_depth);
        !init.has_value()) {
        return std::unexpected(init.error());
    }
    return writer;
}

StripedPngWriter::~StripedPngWriter() {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        impl_->abort = true;
        impl_->cv_space.notify_all();
        impl_->cv_write.notify_all();
    }
    {
        std::unique_lock<std::mutex> lk(impl_->mtx);
        impl_->cv_tasks_done.wait(lk, [this] {
            return impl_->active_worker_tasks == 0;
        });
    }
    if (impl_->writer_thread.joinable()) {
        impl_->writer_thread.join();
    }
    if (impl_->sink) {
        impl_->sink->close();
        if (!impl_->published) {
            impl_->sink->discard();
        }
    }
}

void StripedPngWriter::write_rows(int y0, int rows, const uint8_t* data) noexcept {
    if (!impl_ || rows <= 0) {
        return;
    }
    Impl& impl = *impl_;
    write_striped_png_rows(
        impl, y0, rows, data, /*require_16bit=*/false,
        [data, stride = impl.stride](uint8_t* dst, int offset_rows, int take) {
            std::memcpy(
                dst,
                data + static_cast<size_t>(offset_rows) * stride,
                static_cast<size_t>(take) * stride);
        });
}

void StripedPngWriter::write_rows_u16(int y0, int rows, const uint16_t* data) noexcept {
    if (!impl_ || rows <= 0) {
        return;
    }
    Impl& impl = *impl_;
    const size_t row_samples =
        static_cast<size_t>(impl.width) * static_cast<size_t>(impl.channels);
    write_striped_png_rows(
        impl, y0, rows, data, /*require_16bit=*/true,
        [data, row_samples](uint8_t* dst, int offset_rows, int take) {
            copy_u16_to_be_bytes(
                data + static_cast<size_t>(offset_rows) * row_samples,
                dst,
                static_cast<size_t>(take) * row_samples);
        });
}

auto StripedPngWriter::finish() -> std::expected<void, ImageError> {
    if (!impl_) {
        return std::unexpected(ImageError{4, "streaming encoder not initialized"});
    }
    Impl& impl = *impl_;
    bool already_finished = false;
    bool complete_and_ok = false;
    {
        std::lock_guard<std::mutex> lk(impl.mtx);
        if (impl.finished) {
            already_finished = true;
        } else {
            complete_and_ok = (!impl.poisoned && !impl.abort && impl.next_y == impl.height);
        }
    }
    if (already_finished) {
        return std::unexpected(ImageError{4, "streaming encoder finished twice"});
    }

    if (complete_and_ok && impl.accum_rows > 0) {
        impl.flush_accum_stripe();
    }

    {
        std::lock_guard<std::mutex> lk(impl.mtx);
        impl.finished = true;
        impl.cv_write.notify_all();
    }
    {
        std::unique_lock<std::mutex> lk(impl.mtx);
        impl.cv_tasks_done.wait(lk, [&impl] {
            return impl.active_worker_tasks == 0;
        });
    }
    if (impl.writer_thread.joinable()) {
        impl.writer_thread.join();
    }
    impl.sink->close();
    if (impl.poisoned) {
        impl.sink->discard();
        return std::unexpected(impl.error);
    }
    if (impl.next_y != impl.height) {
        impl.sink->discard();
        return std::unexpected(ImageError{3,
            "streaming encoder feed incomplete: covered " +
            std::to_string(impl.next_y) + " of " + std::to_string(impl.height) + " rows"});
    }

    auto published = impl.sink->publish();
    if (!published.has_value()) {
        impl.sink->discard();
        return std::unexpected(published.error());
    }
    impl.published = true;
    return {};
}

namespace {

void feed_image_to_striped_png_writer(const Image& image, StripedPngWriter& writer, int target_bit_depth) {
    const size_t row_samples =
        static_cast<size_t>(image.width()) * static_cast<size_t>(image.channels());
    const size_t stride = row_samples * static_cast<size_t>(target_bit_depth / 8);
    const int band_rows = std::clamp(
        static_cast<int>((1024u * 1024u) / (stride + 1u)), 16, 256);

    if (target_bit_depth == 16) {
        if (image.is_16bit()) {
            for (int y0 = 0; y0 < image.height(); y0 += band_rows) {
                const int rows = std::min(band_rows, image.height() - y0);
                writer.write_rows_u16(y0, rows, image.data16() + static_cast<size_t>(y0) * row_samples);
            }
        } else {
            std::vector<uint16_t> band_u16(static_cast<size_t>(band_rows) * row_samples);
            for (int y0 = 0; y0 < image.height(); y0 += band_rows) {
                const int rows = std::min(band_rows, image.height() - y0);
                const size_t count = static_cast<size_t>(rows) * row_samples;
                const uint8_t* src = image.data() + static_cast<size_t>(y0) * row_samples;
                for (size_t i = 0; i < count; ++i) {
                    band_u16[i] = Image::upconvert_u8_to_u16(src[i]);
                }
                writer.write_rows_u16(y0, rows, band_u16.data());
            }
        }
    } else if (!image.is_16bit()) {
        for (int y0 = 0; y0 < image.height(); y0 += band_rows) {
            const int rows = std::min(band_rows, image.height() - y0);
            writer.write_rows(y0, rows, image.data() + static_cast<size_t>(y0) * row_samples);
        }
    } else {
        std::vector<uint8_t> band_u8(static_cast<size_t>(band_rows) * row_samples);
        for (int y0 = 0; y0 < image.height(); y0 += band_rows) {
            const int rows = std::min(band_rows, image.height() - y0);
            const size_t count = static_cast<size_t>(rows) * row_samples;
            const uint16_t* src = image.data16() + static_cast<size_t>(y0) * row_samples;
            for (size_t i = 0; i < count; ++i) {
                band_u8[i] = Image::downconvert_u16_to_u8(src[i]);
            }
            writer.write_rows(y0, rows, band_u8.data());
        }
    }
}

} // namespace

auto png_libdeflate_level(int quality, const EncoderOptions& opts) -> int {
    const int zlib_level = png_zlib_level(quality, opts);
    return zlib_level == 0 ? 1 : std::clamp(zlib_level, 1, 9);
}

auto save_png_to_memory(const Image& image, int quality, const std::string& xmp, const EncoderOptions& opts,
                        const ImageMetadata& metadata) -> std::expected<std::vector<uint8_t>, ImageError> {
    const int target_bit_depth = resolve_output_bit_depth(image.bit_depth(), opts.bit_depth, "png");
    const int level = png_libdeflate_level(quality, opts);
    const size_t target_raw_bytes = image.sample_count() * (target_bit_depth == 16 ? 2u : 1u);
    if (image.valid() && target_raw_bytes >= kPngParallelMemoryThresholdBytes) {
        std::vector<uint8_t> encoded;
        auto writer = StripedPngWriter::open_memory(encoded, image.width(), image.height(), image.channels(), level,
                                                    xmp, metadata, target_bit_depth);
        if (!writer.has_value()) {
            return std::unexpected(writer.error());
        }
        feed_image_to_striped_png_writer(image, **writer, target_bit_depth);
        if (auto fin = (*writer)->finish(); !fin.has_value()) {
            return std::unexpected(fin.error());
        }
        return encoded;
    }

    // Small-image fast path: single-threaded libdeflate avoids worker pool +
    // writer thread coordination overhead when raw bytes are below threshold.
    std::vector<uint8_t> encoded;
    if (!save_png_libdeflate(image, encoded, level, target_bit_depth, xmp, metadata)) {
        return std::unexpected(ImageError{20, "PNG encode failed (libdeflate)"});
    }
    return encoded;
}

// Streaming PNG writer for very large images (see
// kPngStreamingThresholdBytes): delegates to the same parallel striped
// writer as StreamingImageEncoder so both paths produce identical output
// with bounded O(stripes) RAM.
auto save_png_streaming(const Image& image, const std::filesystem::path& path, int level, const std::string& xmp,
                        const ImageMetadata& metadata, const EncoderOptions& opts) -> std::expected<void, ImageError> {
    const int target_bit_depth = resolve_output_bit_depth(image.bit_depth(), opts.bit_depth, "png");
    auto writer = StripedPngWriter::open(path, image.width(), image.height(), image.channels(), level, xmp, metadata,
                                         target_bit_depth);
    if (!writer.has_value()) {
        return std::unexpected(writer.error());
    }
    feed_image_to_striped_png_writer(image, **writer, target_bit_depth);
    return (*writer)->finish();
}

auto load_png(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError> {
    struct PngReadContext {
        const uint8_t* data;
        size_t size;
        size_t offset;
    };

    // libpng reports errors by longjmp'ing to the jmp_buf installed below.
    // A longjmp skips the destructors of automatic objects created after
    // the setjmp (the standard calls that undefined), which used to leak the
    // destination Image and its row table on every corrupt or truncated
    // file. Everything that has to outlive a longjmp therefore lives in
    // this heap state, allocated *before* the setjmp: the frame locals
    // created under it are plain ints/pointers only, and the state's
    // destructor releases both the libpng structs and the buffers on every
    // exit path, including the exception path.
    struct PngDecodeState {
        png_structp png = nullptr;
        png_infop info = nullptr;
        Image image;
        std::vector<png_bytep> rows;
        PngDecodeState() = default;
        ~PngDecodeState() {
            if (png != nullptr) {
                png_destroy_read_struct(&png, &info, nullptr);
            }
        }
        PngDecodeState(const PngDecodeState&) = delete;
        PngDecodeState& operator=(const PngDecodeState&) = delete;
    };

    auto state = std::make_unique<PngDecodeState>();
    state->png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!state->png) return std::unexpected(ImageError{5, "Failed to create PNG read struct"});

    state->info = png_create_info_struct(state->png);
    if (!state->info) {
        return std::unexpected(ImageError{5, "Failed to create PNG info struct"});
    }

    png_structp const png = state->png;
    png_infop const info = state->info;

    if (setjmp(png_jmpbuf(png))) {
        return std::unexpected(ImageError{5, "Error during PNG reading"});
    }

    PngReadContext ctx{buffer.data(), buffer.size(), 0};
    png_set_read_fn(png, &ctx,
                    [](png_structp png_ptr, png_bytep outBytes, png_size_t byteCountToRead) {
                        auto* rctx = static_cast<PngReadContext*>(png_get_io_ptr(png_ptr));
                        if (rctx->offset + byteCountToRead > rctx->size) {
                            png_error(png_ptr, "Read beyond buffer");
                        }
                        std::memcpy(outBytes, rctx->data + rctx->offset, byteCountToRead);
                        rctx->offset += byteCountToRead;
                    });

    png_read_info(png, info);
    const int width = static_cast<int>(png_get_image_width(png, info));
    const int height = static_cast<int>(png_get_image_height(png, info));
    const png_byte color_type = png_get_color_type(png, info);
    const png_byte bit_depth = png_get_bit_depth(png, info);

    const bool is_16bit = (bit_depth == 16);
    if (is_16bit) {
        if constexpr (std::endian::native == std::endian::little) {
            png_set_swap(png);
        }
    } else if (bit_depth < 8) {
        png_set_packing(png);
    }

    if (color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(png);
    }

    if (png_get_valid(png, info, PNG_INFO_tRNS)) {
        png_set_tRNS_to_alpha(png);
    }

    if (!is_16bit &&
        (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)) {
        png_set_gray_to_rgb(png);
    }

    png_read_update_info(png, info);

    const int channels = png_get_channels(png, info);
    const int out_bit_depth = png_get_bit_depth(png, info) == 16 ? 16 : 8;
    if (width <= 0 || height <= 0 ||
        width > kMaxImageDimension || height > kMaxImageDimension) {
        return std::unexpected(ImageError{5, "Invalid PNG dimensions"});
    }
    if (channels <= 0 || channels > 4) {
        return std::unexpected(ImageError{5, "Invalid channel count from PNG"});
    }

    const uint64_t bytes_per_sample = out_bit_depth == 16 ? 2u : 1u;
    const uint64_t total_bytes =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) *
        static_cast<uint64_t>(channels) * bytes_per_sample;
    if (total_bytes == 0 || total_bytes > kMaxDecodedImageBytes) {
        return std::unexpected(ImageError{12, "PNG decoded image exceeds memory safety limit"});
    }

    // Assigning into the state constructs and destroys the temporary before
    // any longjmp can happen; the members themselves were constructed above
    // the setjmp, so a later longjmp cannot skip their release.
    try {
        state->image = Image(width, height, channels, out_bit_depth);
        state->rows.resize(static_cast<size_t>(height));
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{5, "Out of memory decoding PNG"});
    }
    if (!state->image.valid()) {
        return std::unexpected(ImageError{5, "Out of memory decoding PNG"});
    }

    const size_t row_samples = static_cast<size_t>(width) * static_cast<size_t>(channels);
    if (out_bit_depth == 16) {
        std::ranges::transform(std::views::iota(0, height), state->rows.begin(),
            [&](int y) {
                return reinterpret_cast<png_bytep>(
                    state->image.data16() + static_cast<size_t>(y) * row_samples);
            });
    } else {
        std::ranges::transform(std::views::iota(0, height), state->rows.begin(),
            [&](int y) {
                return state->image.data() + static_cast<size_t>(y) * row_samples;
            });
    }

    png_read_image(png, state->rows.data());
    png_read_end(png, nullptr);

    state->image.set_metadata(extract_png_metadata(buffer));
    return std::move(state->image);
}

void write_jpeg_metadata_markers(jpeg_compress_struct* cinfo,
                                 const std::string& xmp,
                                 const ImageMetadata& metadata) {
    if (!metadata.exif.empty()) {
        const auto tiff = exif::strip_exif_header(metadata.exif);
        // JPEG APP1 payload max is 65533 bytes (65535 - 2-byte length field).
        if (!tiff.empty() && tiff.size() <= 65533u - 6u) {
            std::vector<uint8_t> app1;
            app1.reserve(6 + tiff.size());
            static constexpr uint8_t kExifPrefix[6] = {'E', 'x', 'i', 'f', 0, 0};
            app1.insert(app1.end(), kExifPrefix, kExifPrefix + 6);
            app1.insert(app1.end(), tiff.begin(), tiff.end());
            jpeg_write_marker(cinfo, JPEG_APP0 + 1, app1.data(),
                              static_cast<unsigned int>(app1.size()));
        } else if (!tiff.empty()) {
            LOG_WARNING("Image", "EXIF payload ({} bytes) exceeds JPEG APP1 limit; skipping",
                        tiff.size());
        }
    }
    if (!xmp.empty()) {
        // APP1 with the standard XMP namespace URI prefix.
        static constexpr std::string_view kJpegXmpNamespace =
            "http://ns.adobe.com/xap/1.0/\0";
        if (kJpegXmpNamespace.size() + xmp.size() <= 65533u) {
            std::vector<uint8_t> app1;
            app1.reserve(kJpegXmpNamespace.size() + xmp.size());
            app1.insert(app1.end(), kJpegXmpNamespace.begin(),
                        kJpegXmpNamespace.end());  // includes the NUL
            app1.insert(app1.end(), xmp.begin(), xmp.end());
            jpeg_write_marker(cinfo, JPEG_APP0 + 1, app1.data(),
                              static_cast<unsigned int>(app1.size()));
        }
    }
    if (!metadata.icc.empty()) {
        // Standard ICC-in-JPEG APP2 chunking: 12-byte "ICC_PROFILE\0" +
        // 1-byte sequence number (1..N) + 1-byte total count (1..255),
        // leaving 65533 - 14 = 65519 bytes per segment.
        static constexpr size_t kIccHeaderLen = 14;
        static constexpr size_t kMaxIccChunk = 65519;
        const size_t total_chunks = (metadata.icc.size() + kMaxIccChunk - 1) / kMaxIccChunk;
        if (total_chunks <= 255) {
            std::vector<uint8_t> app2;
            for (size_t i = 0; i < total_chunks; ++i) {
                const size_t offset = i * kMaxIccChunk;
                const size_t chunk_len = std::min(kMaxIccChunk, metadata.icc.size() - offset);
                app2.clear();
                app2.reserve(kIccHeaderLen + chunk_len);
                static constexpr char kIccPrefix[12] = {
                    'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', '\0'};
                app2.insert(app2.end(), kIccPrefix, kIccPrefix + 12);
                app2.push_back(static_cast<uint8_t>(i + 1));
                app2.push_back(static_cast<uint8_t>(total_chunks));
                app2.insert(app2.end(),
                            metadata.icc.data() + offset,
                            metadata.icc.data() + offset + chunk_len);
                jpeg_write_marker(cinfo, JPEG_APP0 + 2, app2.data(),
                                  static_cast<unsigned int>(app2.size()));
            }
        } else {
            LOG_WARNING("Image", "ICC profile ({} bytes) exceeds JPEG 255-chunk limit; skipping",
                        metadata.icc.size());
        }
    }
}

void configure_and_start_jpeg_compress(jpeg_compress_struct& cinfo,
                                       int width, int height, int out_channels,
                                       int quality, const std::string& xmp,
                                       const EncoderOptions& opts,
                                       const ImageMetadata& metadata) {
    cinfo.image_width = static_cast<JDIMENSION>(width);
    cinfo.image_height = static_cast<JDIMENSION>(height);
    cinfo.input_components = out_channels;
    cinfo.in_color_space = out_channels == 1 ? JCS_GRAYSCALE : JCS_RGB;

    jpeg_set_defaults(&cinfo);
    // Chroma subsampling via sampling factors (libjpeg default is
    // Y=2x2, Cb/Cr=1x1 = 4:2:0). 422/444 widen the chroma resolution
    // at the cost of file size; values outside {420,422,444} degrade
    // to the 4:2:0 default (validate() rejects them at config level).
    if (out_channels == 3) {
        int subsampling = opts.jpeg_subsampling;
        if (subsampling != 422 && subsampling != 444) {
            subsampling = 420;
        }
        cinfo.comp_info[0].h_samp_factor = subsampling == 444 ? 1 : 2;
        cinfo.comp_info[0].v_samp_factor = subsampling == 420 ? 2 : 1;
        for (int c = 1; c < 3; ++c) {
            cinfo.comp_info[c].h_samp_factor = 1;
            cinfo.comp_info[c].v_samp_factor = 1;
        }
    }
    jpeg_set_quality(&cinfo, std::clamp(quality, 1, 100), TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    write_jpeg_metadata_markers(&cinfo, xmp, metadata);
}

auto save_jpeg_to_memory(const Image& image, int quality, const std::string& xmp, const EncoderOptions& opts,
                         const ImageMetadata& metadata) -> std::expected<std::vector<uint8_t>, ImageError> {
    const int channels = image.channels();
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{15, "JPEG only supports 1 to 4 channels"});
    }

    const int out_channels = (channels == 1 || channels == 2) ? 1 : 3;
    const int width = image.width();
    const int height = image.height();

    jpeg_compress_struct cinfo{};
    JpegErrorHook hook{};
    unsigned char* out_buffer = nullptr;
    size_t out_size = 0;

    // Same exit()-default landmine as the decode side: an encoder
    // error must come back as ImageError, not kill the process.
    attach_jpeg_error_hook(cinfo, hook);
    jpeg_create_compress(&cinfo);
    CompressGuard guard{&cinfo};
    jpeg_mem_dest(&cinfo, &out_buffer, &out_size);

    const size_t src_row_stride =
        static_cast<size_t>(width) * static_cast<size_t>(channels);
    const uint8_t* data = image.data();

    try {
        configure_and_start_jpeg_compress(
            cinfo, width, height, out_channels, quality, xmp, opts, metadata);
        if (channels == 1 || channels == 3) {
            std::vector<JSAMPROW> row_pointers(static_cast<size_t>(height));
            for (const int y : std::views::iota(0, height)) {
                row_pointers[static_cast<size_t>(y)] =
                    const_cast<JSAMPROW>(&data[static_cast<size_t>(y) * src_row_stride]);
            }
            while (cinfo.next_scanline < cinfo.image_height) {
                JDIMENSION num_lines = cinfo.image_height - cinfo.next_scanline;
                jpeg_write_scanlines(&cinfo, &row_pointers[cinfo.next_scanline], num_lines);
            }
        } else {
            // Composite alpha over the configured matte color row-by-row using
            // a single reusable scanline scratch buffer (O(width) extra RAM).
            std::vector<uint8_t> row_buf(
                static_cast<size_t>(width) * static_cast<size_t>(out_channels));
            while (cinfo.next_scanline < cinfo.image_height) {
                const uint8_t* src_row =
                    data + static_cast<size_t>(cinfo.next_scanline) * src_row_stride;
                if (channels == 4) {
                    composite_rgba_to_rgb_row(src_row, row_buf.data(), width,
                                              opts.jpeg_matte_rgb);
                } else {
                    composite_ga_to_gray_row(src_row, row_buf.data(), width,
                                             opts.jpeg_matte_rgb);
                }
                JSAMPROW row_ptr = row_buf.data();
                jpeg_write_scanlines(&cinfo, &row_ptr, 1);
            }
        }

        jpeg_finish_compress(&cinfo);
    } catch (const std::exception&) {
        std::free(out_buffer);
        return std::unexpected(ImageError{
            21, "JPEG encode failed: " + hook.message});
    }
    // Guard released the compressor; only the destination buffer
    // remains caller-owned.
    if (!out_buffer || out_size == 0) {
        std::free(out_buffer);
        return std::unexpected(ImageError{21, "JPEG memory encode failed"});
    }

    std::vector<uint8_t> encoded;
    try {
        encoded.assign(out_buffer, out_buffer + out_size);
    } catch (const std::bad_alloc&) {
        std::free(out_buffer);
        return std::unexpected(ImageError{21, "JPEG output too large to copy"});
    }
    std::free(out_buffer);
    return encoded;
}

namespace {

// libjpeg's DCT-domain downscale factor for a `max_dim` cap: 1 = full
// resolution. Only 1/2, 1/4 and 1/8 are used — the factors every libjpeg
// build supports (arbitrary num/denom is an IJG extension), and going
// coarser than 1/8 for a texture nobody sees at full size is not worth the
// quality loss. The result may still exceed `max_dim` (1/8 of a 50 MP
// photo is ~1 MP); the caller's box downsample finishes the job.
auto jpeg_scale_denom(int width, int height, int max_dim) -> int {
    if (max_dim <= 0) {
        return 1;
    }
    const int longest = std::max(width, height);
    int denom = 1;
    while (denom < 8 && longest / (denom * 2) >= max_dim) {
        denom *= 2;
    }
    return denom;
}

} // namespace

auto load_jpeg(std::span<const uint8_t> buffer, int max_dim) -> std::expected<Image, ImageError> {
    jpeg_decompress_struct cinfo{};
    JpegErrorHook hook{};

    attach_jpeg_error_hook(cinfo, hook);
    jpeg_create_decompress(&cinfo);
    DecompressGuard guard{&cinfo};

    try {
        jpeg_mem_src(&cinfo, const_cast<unsigned char*>(buffer.data()),
                     buffer.size());

        if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
            return std::unexpected(ImageError{6, "Invalid JPEG header"});
        }

        cinfo.out_color_space = JCS_RGB;
        // Ask the decoder for the reduced-size image directly (1/2, 1/4 or
        // 1/8 of the DCT coefficients): output_width/height below are then
        // the SCALED dimensions, so the Image never allocates the full
        // frame. scale_num/scale_denom is the documented libjpeg knob;
        // the default 1/1 means "full size".
        const int denom = jpeg_scale_denom(static_cast<int>(cinfo.image_width),
                                           static_cast<int>(cinfo.image_height), max_dim);
        if (denom > 1) {
            cinfo.scale_num = 1;
            cinfo.scale_denom = static_cast<unsigned int>(denom);
        }
        jpeg_start_decompress(&cinfo);

        int width = static_cast<int>(cinfo.output_width);
        int height = static_cast<int>(cinfo.output_height);
        int channels = cinfo.output_components;

        Image img(width, height, channels);

        while (cinfo.output_scanline < cinfo.output_height) {
            // jpeg_read_scanlines increments output_scanline, so capture the
            // row index before the call and decode straight into the image
            // buffer — no per-row temporary.
            const JDIMENSION row_index = cinfo.output_scanline;
            JSAMPROW row = img.data() +
                           static_cast<size_t>(row_index) * static_cast<size_t>(width) *
                               static_cast<size_t>(channels);
            JSAMPARRAY scanlines = &row;
            jpeg_read_scanlines(&cinfo, scanlines, 1);
        }

        jpeg_finish_decompress(&cinfo);

        img.set_metadata(extract_jpeg_metadata(buffer));
        return img;
    } catch (const std::exception& e) {
        const std::string detail =
            !hook.message.empty() ? hook.message : e.what();
        return std::unexpected(
            ImageError{6, "JPEG decode failed: " + detail});
    }
}

auto save_webp_to_memory(const Image& image, int quality, const std::string& xmp, const EncoderOptions& opts,
                         const ImageMetadata& metadata) -> std::expected<std::vector<uint8_t>, ImageError> {
    const int width = image.width();
    const int height = image.height();
    const int channels = image.channels();
    if (channels != 3 && channels != 4) {
        return std::unexpected(ImageError{18, "WebP save requires 3 or 4 channels"});
    }

    const int clamped_quality = std::clamp(quality, 1, 100);

    // Picture API instead of the one-shot WebPEncodeRGB*: the simple
    // API is single-threaded; use_threads parallelizes entropy coding
    // across tiles like `cwebp -threads`.
    WebPConfig cfg;
    if (!WebPConfigInit(&cfg)) {
        return std::unexpected(ImageError{19, "WebP encoder init failed"});
    }
    cfg.quality = static_cast<float>(clamped_quality);
    cfg.lossless = opts.webp_lossless ? 1 : 0;
    cfg.thread_level = webp_decode_use_threads();
    if (opts.webp_method >= 0) {
        // Trade encode time for file size (libwebp default is 4).
        cfg.method = std::clamp(opts.webp_method, 0, 6);
    }

    const int stride = width * channels;
    WebPPicture pic;
    if (!WebPPictureInit(&pic)) {
        return std::unexpected(ImageError{19, "WebP picture init failed"});
    }
    // The writer callback appends into `encoded` and can raise
    // bad_alloc from inside WebPEncode; the picture's ARGB buffer (a
    // full image) used to leak on that path because the explicit
    // WebPPictureFree below was skipped. `pic` is declared first, so
    // this guard is destroyed (and frees) before it goes out of scope.
    struct PictureGuard {
        WebPPicture* picture;
        explicit PictureGuard(WebPPicture* value) : picture(value) {}
        ~PictureGuard() { WebPPictureFree(picture); }
        PictureGuard(const PictureGuard&) = delete;
        PictureGuard& operator=(const PictureGuard&) = delete;
    };
    const PictureGuard picture_guard{&pic};
    pic.width = width;
    pic.height = height;
    pic.writer = webp_vector_writer;

    std::vector<uint8_t> encoded;
    bool ok = false;
    if (channels == 3) {
        ok = WebPPictureImportRGB(&pic, image.data(), stride) != 0;
    } else {
        ok = WebPPictureImportRGBA(&pic, image.data(), stride) != 0;
    }
    if (ok) {
        pic.custom_ptr = &encoded;
        ok = WebPEncode(&cfg, &pic) != 0 && !encoded.empty();
    }

    if (!ok) {
        return std::unexpected(ImageError{19, "WebP encode failed"});
    }
    const bool has_webp_meta =
        !xmp.empty() || !metadata.exif.empty() || !metadata.icc.empty();
    if (has_webp_meta && !webp_attach_metadata(encoded, xmp, metadata)) {
        LOG_WARNING("Image", "WebP metadata mux failed; writing without metadata");
    }
    return encoded;
}

auto load_webp(std::span<const uint8_t> buffer, int max_dim) -> std::expected<Image, ImageError> {
    WebPBitstreamFeatures features{};
    if (WebPGetFeatures(buffer.data(), buffer.size(), &features) != VP8_STATUS_OK ||
        features.width <= 0 || features.height <= 0) {
        return std::unexpected(ImageError{7, "Invalid WebP header"});
    }

    const int width = features.width;
    const int height = features.height;
    const int channels = features.has_alpha ? 4 : 3;

    // Animated WebP containers (VP8X + ANIM/ANMF) cannot be decoded by the
    // single-frame WebPDecode API (it returns VP8_STATUS_UNSUPPORTED_FEATURE).
    // Decode frame 0 via WebPAnimDecoder so single-frame callers (Image::load,
    // thumbnails, static GIF/WebP fallback) succeed cleanly. Static WebP stays
    // on the zero-copy WebPDecode fast path below.
    if (features.has_animation != 0) {
        WebPAnimDecoderOptions dec_opts;
        if (!WebPAnimDecoderOptionsInit(&dec_opts)) {
            return std::unexpected(ImageError{7, "WebP anim decoder init failed"});
        }
        dec_opts.color_mode = MODE_RGBA;
        dec_opts.use_threads = webp_decode_use_threads();

        const WebPData webp_data{buffer.data(), buffer.size()};
        WebPAnimDecoder* dec = WebPAnimDecoderNew(&webp_data, &dec_opts);
        if (dec == nullptr) {
            return std::unexpected(ImageError{7, "WebP animated decode failed"});
        }
        struct AnimDecGuard {
            WebPAnimDecoder* d;
            ~AnimDecGuard() { WebPAnimDecoderDelete(d); }
        } guard{dec};

        WebPAnimInfo anim_info{};
        if (WebPAnimDecoderGetInfo(dec, &anim_info) == 0 ||
            anim_info.canvas_width == 0 || anim_info.canvas_height == 0 ||
            anim_info.frame_count == 0) {
            return std::unexpected(ImageError{7, "Invalid animated WebP info"});
        }
        if (anim_info.canvas_width > static_cast<uint32_t>(kMaxImageDimension) ||
            anim_info.canvas_height > static_cast<uint32_t>(kMaxImageDimension)) {
            return std::unexpected(ImageError{7, "Animated WebP dimensions out of range"});
        }

        uint8_t* rgba_buf = nullptr;
        int timestamp_ms = 0;
        if (WebPAnimDecoderGetNext(dec, &rgba_buf, &timestamp_ms) == 0 ||
            rgba_buf == nullptr) {
            return std::unexpected(ImageError{7, "WebP animated frame decode failed"});
        }

        const int cw = static_cast<int>(anim_info.canvas_width);
        const int ch = static_cast<int>(anim_info.canvas_height);
        const size_t n = static_cast<size_t>(cw) * static_cast<size_t>(ch);
        int out_channels = channels;
        if (out_channels != 4) {
            for (size_t i = 0; i < n; ++i) {
                if (rgba_buf[i * 4u + 3u] != 255u) {
                    out_channels = 4;
                    break;
                }
            }
        }
        Image img(cw, ch, out_channels);
        if (out_channels == 4) {
            std::memcpy(img.data(), rgba_buf, n * 4u);
        } else {
            uint8_t* dst = img.data();
            for (size_t i = 0; i < n; ++i) {
                dst[i * 3u + 0u] = rgba_buf[i * 4u + 0u];
                dst[i * 3u + 1u] = rgba_buf[i * 4u + 1u];
                dst[i * 3u + 2u] = rgba_buf[i * 4u + 2u];
            }
        }
        img.set_metadata(extract_webp_metadata(buffer));
        return img;
    }

    // Decoder config instead of the one-shot WebPDecodeRGB*: enables
    // multithreaded decode and decodes straight into the Image buffer
    // (the simple API forces an extra full-size copy).
    WebPDecoderConfig cfg;
    if (!WebPInitDecoderConfig(&cfg)) {
        return std::unexpected(ImageError{7, "WebP decoder init failed"});
    }
    cfg.options.use_threads = webp_decode_use_threads();

    int out_width = width;
    int out_height = height;
    if (max_dim > 0 && (width > max_dim || height > max_dim)) {
        const auto [sw, sh] = fit_within(width, height, max_dim);
        if (sw > 0 && sh > 0 && (sw != width || sh != height)) {
            cfg.options.use_scaling = 1;
            cfg.options.scaled_width = sw;
            cfg.options.scaled_height = sh;
            out_width = sw;
            out_height = sh;
        }
    }

    Image img(out_width, out_height, channels);
    cfg.output.colorspace = channels == 4 ? MODE_RGBA : MODE_RGB;
    cfg.output.is_external_memory = 1;
    cfg.output.u.RGBA.rgba = img.data();
    cfg.output.u.RGBA.stride = out_width * channels;
    cfg.output.u.RGBA.size =
        static_cast<size_t>(out_width) * static_cast<size_t>(out_height) * static_cast<size_t>(channels);

    if (WebPDecode(buffer.data(), buffer.size(), &cfg) != VP8_STATUS_OK) {
        return std::unexpected(ImageError{7, "WebP decode failed"});
    }
    img.set_metadata(extract_webp_metadata(buffer));
    return img;
}

auto extract_webp_metadata_chunks(std::span<const uint8_t> buffer) -> ImageMetadata {
    return extract_webp_metadata(buffer);
}

auto webp_attach_metadata_to_anim(std::vector<uint8_t>& encoded,
                                  const std::string& xmp,
                                  const ImageMetadata& metadata) -> bool {
    const WebPData image{encoded.data(), encoded.size()};
    WebPMux* mux = WebPMuxCreate(&image, 1);
    if (mux == nullptr) {
        return false;
    }
    return webp_mux_attach_and_assemble(mux, true, encoded, xmp, metadata);
}

} // namespace upix::detail

namespace upix {

namespace {

inline constexpr std::array<uint8_t, 4> kMetadataWireMagic = {'U', 'M', 'D', '1'};
inline constexpr uint8_t kMetadataFlagHasPngPhys = 0x01u;

void append_le32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

auto read_le32(std::span<const uint8_t> data, size_t& pos, uint32_t& out) -> bool {
    if (data.size() - pos < 4) {
        return false;
    }
    out = static_cast<uint32_t>(data[pos]) |
          (static_cast<uint32_t>(data[pos + 1]) << 8) |
          (static_cast<uint32_t>(data[pos + 2]) << 16) |
          (static_cast<uint32_t>(data[pos + 3]) << 24);
    pos += 4;
    return true;
}

} // namespace

auto extract_image_metadata(std::span<const uint8_t> data,
                            bool normalize_orientation) -> ImageMetadata {
    ImageMetadata meta;
    if (data.size() < 4) {
        return meta;
    }
    static constexpr uint8_t kPngSig[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    if (data.size() >= 8 && std::memcmp(data.data(), kPngSig, 8) == 0) {
        meta = detail::extract_png_metadata(data);
    } else if (data[0] == 0xFF && data[1] == 0xD8) {
        meta = detail::extract_jpeg_metadata(data);
    } else if (data.size() >= 12 &&
               std::memcmp(data.data(), "RIFF", 4) == 0 &&
               std::memcmp(data.data() + 8, "WEBP", 4) == 0) {
        meta = detail::extract_webp_metadata(data);
    }
    if (normalize_orientation && !meta.exif.empty()) {
        exif::normalize_exif_orientation(meta.exif);
    }
    return meta;
}

auto serialize_image_metadata(const ImageMetadata& metadata)
    -> std::vector<uint8_t> {
    if (metadata.empty()) {
        return {};
    }

    const std::span<const uint8_t> exif_span =
        metadata.exif.size() <= detail::kMaxExifBytes
            ? std::span<const uint8_t>(metadata.exif)
            : std::span<const uint8_t>{};
    const std::span<const uint8_t> icc_span =
        metadata.icc.size() <= detail::kMaxIccBytes
            ? std::span<const uint8_t>(metadata.icc)
            : std::span<const uint8_t>{};
    const bool has_phys =
        metadata.png_phys.has_value() && metadata.png_phys->unit_specifier <= 1;

    std::vector<const PngTextChunk*> valid_texts;
    size_t total_text_bytes = 0;
    for (const auto& chunk : metadata.png_text_chunks) {
        if (valid_texts.size() >= detail::kMaxPngTextChunks) {
            break;
        }
        if (!detail::is_allowed_png_text_type(chunk.type)) {
            continue;
        }
        if (chunk.data.size() > detail::kMaxPngTextChunkBytes ||
            chunk.data.size() > detail::kMaxTotalPngTextBytes - total_text_bytes) {
            continue;
        }
        total_text_bytes += chunk.data.size();
        valid_texts.push_back(&chunk);
    }

    if (exif_span.empty() && icc_span.empty() && !has_phys && valid_texts.empty()) {
        return {};
    }

    std::vector<uint8_t> out;
    out.reserve(32 + exif_span.size() + icc_span.size() +
                total_text_bytes + valid_texts.size() * 8);
    out.insert(out.end(), kMetadataWireMagic.begin(), kMetadataWireMagic.end());
    out.push_back(has_phys ? kMetadataFlagHasPngPhys : 0u);

    append_le32(out, static_cast<uint32_t>(exif_span.size()));
    out.insert(out.end(), exif_span.begin(), exif_span.end());

    append_le32(out, static_cast<uint32_t>(icc_span.size()));
    out.insert(out.end(), icc_span.begin(), icc_span.end());

    if (has_phys) {
        append_le32(out, metadata.png_phys->pixels_per_unit_x);
        append_le32(out, metadata.png_phys->pixels_per_unit_y);
        out.push_back(metadata.png_phys->unit_specifier);
    }

    append_le32(out, static_cast<uint32_t>(valid_texts.size()));
    for (const PngTextChunk* chunk : valid_texts) {
        out.insert(out.end(), chunk->type.begin(), chunk->type.end());
        append_le32(out, static_cast<uint32_t>(chunk->data.size()));
        out.insert(out.end(), chunk->data.begin(), chunk->data.end());
    }

    return out;
}

auto deserialize_image_metadata(std::span<const uint8_t> data)
    -> std::optional<ImageMetadata> {
    if (data.size() < 4 + 1 + 4 + 4 + 4) {
        return std::nullopt;
    }
    if (std::memcmp(data.data(), kMetadataWireMagic.data(), 4) != 0) {
        return std::nullopt;
    }
    size_t pos = 4;
    const uint8_t flags = data[pos++];
    if ((flags & ~kMetadataFlagHasPngPhys) != 0u) {
        return std::nullopt;
    }

    ImageMetadata meta;

    uint32_t exif_len = 0;
    if (!read_le32(data, pos, exif_len) ||
        exif_len > detail::kMaxExifBytes ||
        exif_len > data.size() - pos) {
        return std::nullopt;
    }
    if (exif_len > 0) {
        const auto tiff = exif::strip_exif_header(data.subspan(pos, exif_len));
        if (!tiff.empty()) {
            meta.exif.assign(tiff.begin(), tiff.end());
        }
        pos += exif_len;
    }

    uint32_t icc_len = 0;
    if (!read_le32(data, pos, icc_len) ||
        icc_len > detail::kMaxIccBytes ||
        icc_len > data.size() - pos) {
        return std::nullopt;
    }
    if (icc_len > 0) {
        meta.icc.assign(data.begin() + static_cast<std::ptrdiff_t>(pos),
                        data.begin() + static_cast<std::ptrdiff_t>(pos + icc_len));
        pos += icc_len;
    }

    if ((flags & kMetadataFlagHasPngPhys) != 0u) {
        uint32_t px_x = 0;
        uint32_t px_y = 0;
        if (!read_le32(data, pos, px_x) || !read_le32(data, pos, px_y) ||
            pos >= data.size()) {
            return std::nullopt;
        }
        const uint8_t unit = data[pos++];
        if (unit > 1) {
            return std::nullopt;
        }
        meta.png_phys = PngPhys{px_x, px_y, unit};
    }

    uint32_t text_count = 0;
    if (!read_le32(data, pos, text_count) ||
        text_count > detail::kMaxPngTextChunks) {
        return std::nullopt;
    }

    size_t total_text_bytes = 0;
    meta.png_text_chunks.reserve(text_count);
    for (uint32_t i = 0; i < text_count; ++i) {
        if (data.size() - pos < 8) {
            return std::nullopt;
        }
        std::array<char, 4> type{};
        std::memcpy(type.data(), data.data() + pos, 4);
        pos += 4;
        uint32_t chunk_len = 0;
        if (!read_le32(data, pos, chunk_len) ||
            chunk_len > detail::kMaxPngTextChunkBytes ||
            chunk_len > detail::kMaxTotalPngTextBytes - total_text_bytes ||
            chunk_len > data.size() - pos) {
            return std::nullopt;
        }
        if (detail::is_allowed_png_text_type(type)) {
            PngTextChunk chunk;
            chunk.type = type;
            chunk.data.assign(
                data.begin() + static_cast<std::ptrdiff_t>(pos),
                data.begin() + static_cast<std::ptrdiff_t>(pos + chunk_len));
            total_text_bytes += chunk_len;
            meta.png_text_chunks.push_back(std::move(chunk));
        }
        pos += chunk_len;
    }

    if (pos != data.size()) {
        return std::nullopt;
    }
    return meta;
}

} // namespace upix
