// Raw metadata container pass-through across PNG, JPEG, WebP, and AVIF
// (whole-frame and streaming encoders):
//
// (a) Same-format and cross-format round-trips preserve EXIF (capture date,
//     camera model) and ICC profiles across PNG, JPEG, WebP, and AVIF;
// (b) StreamingImageEncoder (PNG and JPEG) preserves EXIF, ICC, pHYs, PNG
//     text chunks, and SR XMP marker;
// (c) Portrait JPEGs with orientation 2-8 (little-endian and big-endian TIFF)
//     export upright pixels with IFD0 orientation normalized to 1;
// (d) Multi-chunk JPEG APP2 ICC_PROFILE (> 64 KiB, split into 65519-byte
//     segments) survives round-trip without corruption;
// (e) PNG pHYs and tEXt/zTXt/iTXt prompt chunks survive export while old
//     urn:upix:sr:1 iTXt chunks are skipped (no duplication);
// (f) sr_marker::probe detects the fresh urn:upix:sr:1 marker alongside EXIF,
//     ICC, and PNG text metadata in every output format;
// (g) Malformed or truncated EXIF, ICC, and PNG metadata chunks never fail
//     image decode or cause out-of-bounds memory access.
//
// Built as `test_metadata_passthrough`; aborts on failure.
#include "utils/exif.hpp"
#include "utils/image.hpp"
#include "utils/image_avif.hpp"
#include "utils/sr_marker.hpp"
#include "utils/streaming_encoder.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <print>
#include <string>
#include <string_view>
#include <vector>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

auto make_pattern_image(int w, int h, int c = 3) -> Image {
    Image img(w, h, c);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* p = img.data() +
                         (static_cast<size_t>(y) * static_cast<size_t>(w) +
                          static_cast<size_t>(x)) *
                             static_cast<size_t>(c);
            p[0] = static_cast<uint8_t>((x * 7 + y * 3) & 0xFF);
            if (c >= 2) p[1] = static_cast<uint8_t>((x * 5 + y * 11) & 0xFF);
            if (c >= 3) p[2] = static_cast<uint8_t>((x * 13 + y * 2) & 0xFF);
            if (c >= 4) p[3] = 255;
        }
    }
    return img;
}

void push_u16(std::vector<uint8_t>& out, uint16_t v, bool little) {
    if (little) {
        out.push_back(static_cast<uint8_t>(v & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    } else {
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(v & 0xFF));
    }
}

void push_u32(std::vector<uint8_t>& out, uint32_t v, bool little) {
    if (little) {
        out.push_back(static_cast<uint8_t>(v & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    } else {
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(v & 0xFF));
    }
}

// Build a valid TIFF EXIF payload with 3 IFD0 entries:
//   0x0110 Model       (ASCII) = "Canon EOS R5\0"
//   0x0112 Orientation (SHORT) = orientation
//   0x0132 DateTime    (ASCII) = "2026:12:22 06:30:00\0"
auto build_rich_exif_tiff(uint16_t orientation, bool little_endian)
    -> std::vector<uint8_t> {
    const std::string model = "Canon EOS R5";
    const std::string datetime = "2026:12:22 06:30:00";

    // Header (8) + IFD0 count (2) + 3 entries (36) + next IFD (4) = 50 bytes.
    const uint32_t model_off = 50;
    const uint32_t dt_off = model_off + static_cast<uint32_t>(model.size() + 1);

    std::vector<uint8_t> tiff;
    if (little_endian) {
        tiff.push_back('I');
        tiff.push_back('I');
    } else {
        tiff.push_back('M');
        tiff.push_back('M');
    }
    push_u16(tiff, 42, little_endian);
    push_u32(tiff, 8, little_endian);  // IFD0 offset

    push_u16(tiff, 3, little_endian);  // 3 entries

    // Entry 1: Model (0x0110, ASCII=2)
    push_u16(tiff, 0x0110, little_endian);
    push_u16(tiff, 2, little_endian);
    push_u32(tiff, static_cast<uint32_t>(model.size() + 1), little_endian);
    push_u32(tiff, model_off, little_endian);

    // Entry 2: Orientation (0x0112, SHORT=3, count=1)
    push_u16(tiff, 0x0112, little_endian);
    push_u16(tiff, 3, little_endian);
    push_u32(tiff, 1, little_endian);
    push_u16(tiff, orientation, little_endian);
    push_u16(tiff, 0, little_endian);

    // Entry 3: DateTime (0x0132, ASCII=2)
    push_u16(tiff, 0x0132, little_endian);
    push_u16(tiff, 2, little_endian);
    push_u32(tiff, static_cast<uint32_t>(datetime.size() + 1), little_endian);
    push_u32(tiff, dt_off, little_endian);

    // Next IFD offset = 0
    push_u32(tiff, 0, little_endian);
    CHECK(tiff.size() == model_off);

    tiff.insert(tiff.end(), model.begin(), model.end());
    tiff.push_back(0);
    CHECK(tiff.size() == dt_off);
    tiff.insert(tiff.end(), datetime.begin(), datetime.end());
    tiff.push_back(0);
    return tiff;
}

auto contains_bytes(const std::vector<uint8_t>& haystack, std::string_view needle)
    -> bool {
    const std::string_view sv(
        reinterpret_cast<const char*>(haystack.data()), haystack.size());
    return sv.find(needle) != std::string_view::npos;
}

auto count_occurrences(const std::vector<uint8_t>& haystack, std::string_view needle)
    -> size_t {
    const std::string_view sv(
        reinterpret_cast<const char*>(haystack.data()), haystack.size());
    size_t count = 0;
    size_t pos = 0;
    while ((pos = sv.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

auto make_synthetic_icc(size_t size) -> std::vector<uint8_t> {
    std::vector<uint8_t> icc(size);
    // Minimal ICC header magic ("acsp" at bytes 36..39) + deterministic pattern.
    for (size_t i = 0; i < size; ++i) {
        icc[i] = static_cast<uint8_t>((i * 37 + 19) & 0xFF);
    }
    if (size >= 40) {
        const uint32_t s = static_cast<uint32_t>(size);
        icc[0] = static_cast<uint8_t>(s >> 24);
        icc[1] = static_cast<uint8_t>(s >> 16);
        icc[2] = static_cast<uint8_t>(s >> 8);
        icc[3] = static_cast<uint8_t>(s);
        icc[36] = 'a';
        icc[37] = 'c';
        icc[38] = 's';
        icc[39] = 'p';
    }
    return icc;
}

auto splice_jpeg_segment_after_soi(const std::vector<uint8_t>& jpeg,
                                   uint8_t marker,
                                   const std::vector<uint8_t>& payload)
    -> std::vector<uint8_t> {
    CHECK(jpeg.size() >= 2 && jpeg[0] == 0xFF && jpeg[1] == 0xD8);
    std::vector<uint8_t> out;
    out.reserve(jpeg.size() + 4 + payload.size());
    out.push_back(jpeg[0]);
    out.push_back(jpeg[1]);
    out.push_back(0xFF);
    out.push_back(marker);
    const uint16_t seg_len = static_cast<uint16_t>(payload.size() + 2);
    out.push_back(static_cast<uint8_t>(seg_len >> 8));
    out.push_back(static_cast<uint8_t>(seg_len & 0xFF));
    out.insert(out.end(), payload.begin(), payload.end());
    out.insert(out.end(), jpeg.begin() + 2, jpeg.end());
    return out;
}

// Inject a raw PNG chunk right after IHDR (offset 33 in a standard PNG).
auto inject_png_chunk_after_ihdr(const std::vector<uint8_t>& png,
                                 const char type[4],
                                 const std::vector<uint8_t>& payload)
    -> std::vector<uint8_t> {
    CHECK(png.size() >= 33);
    std::vector<uint8_t> out;
    out.reserve(png.size() + 12 + payload.size());
    out.insert(out.end(), png.begin(), png.begin() + 33);
    const uint32_t len = static_cast<uint32_t>(payload.size());
    out.push_back(static_cast<uint8_t>(len >> 24));
    out.push_back(static_cast<uint8_t>(len >> 16));
    out.push_back(static_cast<uint8_t>(len >> 8));
    out.push_back(static_cast<uint8_t>(len));
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    // Dummy CRC (libpng ignores CRC on ancillary chunks or we only use valid
    // chunks when libpng parses; for hostile tests, ancillary chunks may still
    // be skipped by libpng without failing decode).
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.insert(out.end(), png.begin() + 33, png.end());
    return out;
}

void test_all_formats_roundtrip() {
    const Image src = make_pattern_image(24, 16, 3);
    ImageMetadata meta;
    meta.exif = build_rich_exif_tiff(1, /*little_endian=*/true);
    meta.icc = make_synthetic_icc(548);
    meta.png_phys = PngPhys{11811, 11811, 1};

    const std::string xmp = sr_marker::build_xmp("NomosUni-SPAN-x2", 2, 1734849000);
    const bool has_avif = avif_codec::avif_encode_available() && avif_codec::avif_decode_available();

    std::vector<std::string> formats = {"png", "jpg", "webp"};
    if (has_avif) {
        formats.push_back("avif");
    }

    // Encode source in each format, decode back, then cross-encode into every format.
    for (const auto& src_fmt : formats) {
        auto src_bytes = src.save_to_memory(src_fmt, 90, xmp, {}, meta);
        CHECK(src_bytes.has_value());

        const auto src_marker = sr_marker::probe(src_bytes->data(), src_bytes->size());
        CHECK(src_marker.has_value());
        CHECK(src_marker->model == "NomosUni-SPAN-x2");
        CHECK(src_marker->scale == 2);
        CHECK(src_marker->ts == 1734849000);

        auto decoded = Image::load_from_memory(src_fmt, *src_bytes);
        CHECK(decoded.has_value());
        CHECK(decoded->metadata().exif == meta.exif);
        CHECK(decoded->metadata().icc == meta.icc);
        CHECK(contains_bytes(decoded->metadata().exif, "Canon EOS R5"));
        CHECK(contains_bytes(decoded->metadata().exif, "2026:12:22 06:30:00"));
        if (src_fmt == "png") {
            CHECK(decoded->metadata().png_phys.has_value());
            CHECK(decoded->metadata().png_phys->pixels_per_unit_x == 11811);
            CHECK(decoded->metadata().png_phys->pixels_per_unit_y == 11811);
            CHECK(decoded->metadata().png_phys->unit_specifier == 1);
        }

        // Cross-format export into every target format.
        for (const auto& dst_fmt : formats) {
            const std::string xmp2 = sr_marker::build_xmp("Real-ESRGAN-x4", 4, 1734849999);
            auto dst_bytes = decoded->save_to_memory(dst_fmt, 90, xmp2, {}, decoded->metadata());
            CHECK(dst_bytes.has_value());

            const auto dst_marker = sr_marker::probe(dst_bytes->data(), dst_bytes->size());
            CHECK(dst_marker.has_value());
            CHECK(dst_marker->model == "Real-ESRGAN-x4");
            CHECK(dst_marker->scale == 4);

            auto reloaded = Image::load_from_memory(dst_fmt, *dst_bytes);
            CHECK(reloaded.has_value());
            CHECK(reloaded->metadata().exif == meta.exif);
            CHECK(reloaded->metadata().icc == meta.icc);
        }
    }
    std::println(stderr, "OK all-format & cross-format EXIF/ICC/XMP round-trips (avif={})",
                 has_avif ? "yes" : "no");
}

void test_portrait_orientation_normalization() {
    const Image raw_img = make_pattern_image(16, 10, 3);
    const std::string xmp = sr_marker::build_xmp("TestModel", 2, 1700000001);
    const auto icc = make_synthetic_icc(600);
    const bool has_avif = avif_codec::avif_encode_available() && avif_codec::avif_decode_available();

    std::vector<std::string> out_formats = {"jpg", "png", "webp"};
    if (has_avif) {
        out_formats.push_back("avif");
    }

    for (bool little_endian : {true, false}) {
        for (uint16_t orient = 2; orient <= 8; ++orient) {
            ImageMetadata in_meta;
            in_meta.exif = build_rich_exif_tiff(orient, little_endian);
            in_meta.icc = icc;

            auto jpeg_bytes = raw_img.save_to_memory("jpg", 95, {}, {}, in_meta);
            CHECK(jpeg_bytes.has_value());
            CHECK(exif::parse_jpeg_exif_orientation(jpeg_bytes->data(), jpeg_bytes->size()) == orient);

            auto decoded = Image::load_from_memory("jpg", *jpeg_bytes);
            CHECK(decoded.has_value());
            CHECK(decoded->width() == 16 && decoded->height() == 10);
            CHECK(exif::parse_tiff_exif_orientation(
                      decoded->metadata().exif.data(), decoded->metadata().exif.size()) == orient);

            CHECK(exif::autorotate_image(*decoded, orient));
            if (orient >= 5) {
                CHECK(decoded->width() == 10 && decoded->height() == 16);
            } else {
                CHECK(decoded->width() == 16 && decoded->height() == 10);
            }
            CHECK(exif::parse_tiff_exif_orientation(
                      decoded->metadata().exif.data(), decoded->metadata().exif.size()) == 1);
            CHECK(contains_bytes(decoded->metadata().exif, "Canon EOS R5"));
            CHECK(contains_bytes(decoded->metadata().exif, "2026:12:22 06:30:00"));
            CHECK(decoded->metadata().icc == icc);

            for (const auto& fmt : out_formats) {
                auto out_bytes = decoded->save_to_memory(fmt, 92, xmp, {}, decoded->metadata());
                CHECK(out_bytes.has_value());
                if (fmt == "jpg") {
                    CHECK(exif::parse_jpeg_exif_orientation(out_bytes->data(), out_bytes->size()) == 1);
                }
                auto reloaded = Image::load_from_memory(fmt, *out_bytes);
                CHECK(reloaded.has_value());
                CHECK(reloaded->width() == decoded->width());
                CHECK(reloaded->height() == decoded->height());
                CHECK(exif::parse_tiff_exif_orientation(
                          reloaded->metadata().exif.data(), reloaded->metadata().exif.size()) == 1);
                CHECK(contains_bytes(reloaded->metadata().exif, "Canon EOS R5"));
                CHECK(reloaded->metadata().icc == icc);
                CHECK(sr_marker::probe(out_bytes->data(), out_bytes->size()).has_value());
            }
        }
    }
    std::println(stderr, "OK portrait orientations 2-8 (LE & BE) upright + normalized to 1");
}

void test_multichunk_jpeg_icc_and_streaming() {
    const Image src = make_pattern_image(32, 24, 3);
    // 150,000 bytes -> 3 APP2 segments: 65519 + 65519 + 18962.
    ImageMetadata meta;
    meta.exif = build_rich_exif_tiff(1, true);
    meta.icc = make_synthetic_icc(150000);
    meta.png_phys = PngPhys{2835, 2835, 1};
    {
        PngTextChunk t;
        t.type = {'t', 'E', 'X', 't'};
        const std::string body = std::string("parameters") + '\0' + "masterpiece, 8k, prompt text";
        t.data.assign(body.begin(), body.end());
        meta.png_text_chunks.push_back(std::move(t));
    }

    const std::string xmp = sr_marker::build_xmp("StreamModel-x2", 2, 1734850000);

    // 1) Whole-frame JPEG with >64 KiB ICC profile.
    auto jpg_bytes = src.save_to_memory("jpg", 90, xmp, {}, meta);
    CHECK(jpg_bytes.has_value());

    // Verify APP2 chunking in raw JPEG bytes.
    size_t app2_icc_count = 0;
    for (size_t pos = 2; pos + 4 <= jpg_bytes->size();) {
        if ((*jpg_bytes)[pos] != 0xFF) break;
        size_t m = pos + 1;
        while (m < jpg_bytes->size() && (*jpg_bytes)[m] == 0xFF) ++m;
        if (m >= jpg_bytes->size()) break;
        const uint8_t marker = (*jpg_bytes)[m];
        if (marker == 0xDA || marker == 0xD9) break;
        const size_t seg_len = (static_cast<size_t>((*jpg_bytes)[m + 1]) << 8) | (*jpg_bytes)[m + 2];
        const size_t payload_len = seg_len - 2;
        const size_t seg_start = m + 3;
        if (marker == 0xE2 && payload_len >= 14 &&
            std::memcmp(jpg_bytes->data() + seg_start, "ICC_PROFILE\0", 12) == 0) {
            ++app2_icc_count;
            CHECK((*jpg_bytes)[seg_start + 12] == app2_icc_count);
            CHECK((*jpg_bytes)[seg_start + 13] == 3);
            CHECK(payload_len - 14 <= 65519);
        }
        pos = seg_start + payload_len;
    }
    CHECK(app2_icc_count == 3);

    auto jpg_reloaded = Image::load_from_memory("jpg", *jpg_bytes);
    CHECK(jpg_reloaded.has_value());
    CHECK(jpg_reloaded->metadata().icc == meta.icc);
    CHECK(jpg_reloaded->metadata().exif == meta.exif);
    CHECK(sr_marker::probe(jpg_bytes->data(), jpg_bytes->size()).has_value());

    // 2) StreamingImageEncoder for JPEG and PNG.
    const auto tmp_dir = std::filesystem::temp_directory_path() / "upix_test_meta_stream";
    std::filesystem::create_directories(tmp_dir);
    for (const std::string fmt : {"jpg", "png"}) {
        const auto out_path = tmp_dir / ("stream_out." + fmt);
        auto enc = StreamingImageEncoder::open(
            out_path, fmt, src.width(), src.height(), src.channels(),
            90, xmp, {}, meta);
        CHECK(enc != nullptr);
        const size_t stride = static_cast<size_t>(src.width()) * static_cast<size_t>(src.channels());
        for (int y = 0; y < src.height(); y += 8) {
            const int rows = std::min(8, src.height() - y);
            enc->write_rows(y, rows, src.data() + static_cast<size_t>(y) * stride);
        }
        CHECK(enc->finish().has_value());

        auto raw = Image::load_raw(out_path);
        CHECK(raw.has_value());
        const auto marker = sr_marker::probe(raw->data(), raw->size());
        CHECK(marker.has_value());
        CHECK(marker->model == "StreamModel-x2");

        auto loaded = Image::load_from_memory(fmt, *raw);
        CHECK(loaded.has_value());
        CHECK(loaded->metadata().exif == meta.exif);
        CHECK(loaded->metadata().icc == meta.icc);
        if (fmt == "png") {
            CHECK(loaded->metadata().png_phys.has_value());
            CHECK(loaded->metadata().png_phys->pixels_per_unit_x == 2835);
            CHECK(loaded->metadata().png_text_chunks.size() == 1);
            CHECK(loaded->metadata().png_text_chunks[0].data == meta.png_text_chunks[0].data);
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::println(stderr, "OK multi-chunk JPEG ICC (>64 KiB) and streaming PNG/JPEG metadata");
}

void test_png_text_chunks_and_sr_dedup() {
    const Image src = make_pattern_image(12, 12, 3);
    ImageMetadata meta;
    meta.png_phys = PngPhys{7200, 7200, 1};

    // tEXt prompt chunk
    {
        PngTextChunk c;
        c.type = {'t', 'E', 'X', 't'};
        const std::string s = std::string("parameters") + '\0' + "Steps: 30, CFG: 7.5";
        c.data.assign(s.begin(), s.end());
        meta.png_text_chunks.push_back(std::move(c));
    }
    // zTXt compressed chunk (opaque raw payload preserved verbatim)
    {
        PngTextChunk c;
        c.type = {'z', 'T', 'X', 't'};
        const std::string s = std::string("Comment") + '\0' + '\0' + "raw-ztxt-payload";
        c.data.assign(s.begin(), s.end());
        meta.png_text_chunks.push_back(std::move(c));
    }
    // Non-Upix iTXt workflow chunk
    {
        PngTextChunk c;
        c.type = {'i', 'T', 'X', 't'};
        const std::string s = std::string("workflow") + '\0' + '\0' + '\0' + '\0' + '\0' +
                              R"({"prompt":"sunlit forest"})";
        c.data.assign(s.begin(), s.end());
        meta.png_text_chunks.push_back(std::move(c));
    }

    const std::string old_xmp = sr_marker::build_xmp("OldModel-x2", 2, 1700000100);
    auto png1 = src.save_to_memory("png", 90, old_xmp, {}, meta);
    CHECK(png1.has_value());
    CHECK(count_occurrences(*png1, sr_marker::kNamespaceUrn) == 1);

    auto dec1 = Image::load_from_memory("png", *png1);
    CHECK(dec1.has_value());
    // Old Upix SR iTXt must be excluded; the 3 non-Upix text chunks remain.
    CHECK(dec1->metadata().png_text_chunks.size() == 3);
    CHECK(dec1->metadata().png_text_chunks[0].data == meta.png_text_chunks[0].data);
    CHECK(dec1->metadata().png_text_chunks[1].data == meta.png_text_chunks[1].data);
    CHECK(dec1->metadata().png_text_chunks[2].data == meta.png_text_chunks[2].data);

    // Re-export with a fresh SR marker: must have exactly 1 urn:upix:sr:1.
    const std::string new_xmp = sr_marker::build_xmp("NewModel-x4", 4, 1734851111);
    auto png2 = dec1->save_to_memory("png", 90, new_xmp, {}, dec1->metadata());
    CHECK(png2.has_value());
    CHECK(count_occurrences(*png2, sr_marker::kNamespaceUrn) == 1);

    const auto probed = sr_marker::probe(png2->data(), png2->size());
    CHECK(probed.has_value());
    CHECK(probed->model == "NewModel-x4");
    CHECK(probed->scale == 4);
    CHECK(probed->ts == 1734851111);

    auto dec2 = Image::load_from_memory("png", *png2);
    CHECK(dec2.has_value());
    CHECK(dec2->metadata().png_phys.has_value());
    CHECK(dec2->metadata().png_phys->pixels_per_unit_x == 7200);
    CHECK(dec2->metadata().png_text_chunks.size() == 3);
    std::println(stderr, "OK PNG pHYs + tEXt/zTXt/iTXt preservation and SR marker deduplication");
}

void test_malformed_metadata_resilience() {
    const Image src = make_pattern_image(8, 8, 3);
    auto clean_jpg = src.save_to_memory("jpg", 90);
    auto clean_png = src.save_to_memory("png", 90);
    CHECK(clean_jpg.has_value() && clean_png.has_value());

    // 1) Truncated EXIF APP1 in JPEG: decode still succeeds, metadata.exif empty.
    {
        const std::vector<uint8_t> bad_exif = {'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 0x2A};
        auto jpg = splice_jpeg_segment_after_soi(*clean_jpg, 0xE1, bad_exif);
        auto dec = Image::load_from_memory("jpg", jpg);
        CHECK(dec.has_value());
        CHECK(dec->metadata().exif.empty());
    }
    // 2) Incomplete multi-chunk ICC_PROFILE (chunk 1 of 3 only): decode succeeds, icc empty.
    {
        std::vector<uint8_t> bad_icc = {
            'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, 1, 3, 0xAA, 0xBB};
        auto jpg = splice_jpeg_segment_after_soi(*clean_jpg, 0xE2, bad_icc);
        auto dec = Image::load_from_memory("jpg", jpg);
        CHECK(dec.has_value());
        CHECK(dec->metadata().icc.empty());
    }
    // 3) Invalid ICC seq/total (seq=0 or seq>total): decode succeeds, icc empty.
    {
        std::vector<uint8_t> bad_icc = {
            'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, 5, 2, 0xCC};
        auto jpg = splice_jpeg_segment_after_soi(*clean_jpg, 0xE2, bad_icc);
        auto dec = Image::load_from_memory("jpg", jpg);
        CHECK(dec.has_value());
        CHECK(dec->metadata().icc.empty());
    }
    // 4) Corrupt PNG eXIf / iCCP / pHYs chunks: libpng ignores ancillary chunks
    //    with bad CRC or our parser drops malformed payloads without failing decode.
    {
        std::vector<uint8_t> bad_iccp = {'p', 0, 0, 0xFF, 0xFF, 0xFF};
        auto png = inject_png_chunk_after_ihdr(*clean_png, "iCCP", bad_iccp);
        auto dec = Image::load_from_memory("png", png);
        // libpng may warn on bad CRC of ancillary iCCP and still decode.
        if (dec.has_value()) {
            CHECK(dec->metadata().icc.empty());
        }
    }
    // 5) normalize_exif_orientation on hostile/truncated TIFF buffers.
    for (size_t n = 0; n < 32; ++n) {
        auto tiff = build_rich_exif_tiff(6, true);
        if (n < tiff.size()) {
            tiff.resize(n);
            (void)exif::normalize_exif_orientation(tiff);
        }
    }
    {
        // Huge entry count in IFD0
        std::vector<uint8_t> hostile = {
            'I', 'I', 0x2A, 0x00, 0x08, 0x00, 0x00, 0x00, 0xFF, 0xFF};
        CHECK(!exif::normalize_exif_orientation(hostile));
    }
    std::println(stderr, "OK malformed/truncated metadata resilience");
}

void test_metadata_extract_and_wire_serialization() {
    auto img = make_pattern_image(12, 8, 3);
    ImageMetadata src_meta;
    src_meta.exif = build_rich_exif_tiff(6, true);
    src_meta.icc = make_synthetic_icc(1024);
    src_meta.png_phys = PngPhys{2835, 2835, 1};
    PngTextChunk tc;
    tc.type = {'t', 'E', 'X', 't'};
    const std::string kv = std::string("Comment\0hello", 13);
    tc.data.assign(kv.begin(), kv.end());
    src_meta.png_text_chunks.push_back(tc);

    // 1) Wire serialization round-trip preserves every field
    const auto wire = serialize_image_metadata(src_meta);
    CHECK(!wire.empty());
    const auto decoded_meta = deserialize_image_metadata(wire);
    CHECK(decoded_meta.has_value());
    CHECK(decoded_meta->exif == src_meta.exif);
    CHECK(decoded_meta->icc == src_meta.icc);
    CHECK(decoded_meta->png_phys.has_value());
    CHECK(decoded_meta->png_phys->pixels_per_unit_x == 2835);
    CHECK(decoded_meta->png_phys->pixels_per_unit_y == 2835);
    CHECK(decoded_meta->png_phys->unit_specifier == 1);
    CHECK(decoded_meta->png_text_chunks.size() == 1);
    CHECK(decoded_meta->png_text_chunks[0].type == tc.type);
    CHECK(decoded_meta->png_text_chunks[0].data == tc.data);

    // Empty metadata serializes to empty bytes
    CHECK(serialize_image_metadata(ImageMetadata{}).empty());

    // 2) Truncated / bad-magic / trailing-byte wire payloads return nullopt safely
    CHECK(!deserialize_image_metadata({}).has_value());
    for (size_t trunc = 0; trunc < wire.size(); ++trunc) {
        CHECK(!deserialize_image_metadata(
                   std::span<const uint8_t>(wire.data(), trunc))
                   .has_value());
    }
    auto bad_magic = wire;
    bad_magic[0] = 'X';
    CHECK(!deserialize_image_metadata(bad_magic).has_value());
    auto with_trailing = wire;
    with_trailing.push_back(0);
    CHECK(!deserialize_image_metadata(with_trailing).has_value());

    // 3) Lightweight container extractor (used by Android BitmapFactory fallback)
    //    reads EXIF + ICC + PNG chunks and resets EXIF Orientation 6 -> 1.
    const auto png = img.save_to_memory("png", 90, {}, {}, src_meta);
    CHECK(png.has_value());
    const auto png_extracted = extract_image_metadata(*png, true);
    CHECK(!png_extracted.exif.empty());
    CHECK(exif::parse_tiff_exif_orientation(
              png_extracted.exif.data(), png_extracted.exif.size()) == 1);
    CHECK(png_extracted.icc == src_meta.icc);
    CHECK(png_extracted.png_phys.has_value());
    CHECK(png_extracted.png_text_chunks.size() == 1);

    const auto jpg = img.save_to_memory("jpg", 92, {}, {}, src_meta);
    CHECK(jpg.has_value());
    const auto jpg_extracted = extract_image_metadata(*jpg, true);
    CHECK(!jpg_extracted.exif.empty());
    CHECK(exif::parse_tiff_exif_orientation(
              jpg_extracted.exif.data(), jpg_extracted.exif.size()) == 1);
    CHECK(jpg_extracted.icc == src_meta.icc);

    const auto webp = img.save_to_memory("webp", 90, {}, {}, src_meta);
    CHECK(webp.has_value());
    const auto webp_extracted = extract_image_metadata(*webp, true);
    CHECK(!webp_extracted.exif.empty());
    CHECK(exif::parse_tiff_exif_orientation(
              webp_extracted.exif.data(), webp_extracted.exif.size()) == 1);
    CHECK(webp_extracted.icc == src_meta.icc);

    // Unsupported container degrades gracefully to empty metadata
    const std::array<uint8_t, 12> garbage = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    CHECK(extract_image_metadata(garbage, true).empty());

    // 4) JNI decode sequence parity: load -> autorotate -> convert_image_channels
    auto loaded_jpg = Image::load_from_memory("jpg", *jpg);
    CHECK(loaded_jpg.has_value());
    CHECK(exif::autorotate_image(*loaded_jpg, 6));
    auto converted = convert_image_channels(*loaded_jpg, 3);
    CHECK(converted.has_value());
    CHECK(!converted->metadata().exif.empty());
    CHECK(exif::parse_tiff_exif_orientation(
              converted->metadata().exif.data(), converted->metadata().exif.size()) == 1);
    CHECK(converted->metadata().icc == src_meta.icc);

    std::println(stderr, "OK metadata extract and wire serialization");
}

}  // namespace

int main() {
    test_all_formats_roundtrip();
    test_portrait_orientation_normalization();
    test_multichunk_jpeg_icc_and_streaming();
    test_png_text_chunks_and_sr_dedup();
    test_malformed_metadata_resilience();
    test_metadata_extract_and_wire_serialization();
    std::println("ALL METADATA PASSTHROUGH TESTS PASSED");
    return 0;
}
