// TIFF and BMP codec, header probing, metadata passthrough, and malformed-input
// tests. Built as `test_image_tiff_bmp`; aborts on failure.
#include "utils/exif.hpp"
#include "utils/image.hpp"
#include "utils/sr_marker.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#ifdef UPIX_WITH_TIFF
extern "C" {
#include <tiffio.h>
}
#endif

namespace fs = std::filesystem;
using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

auto make_pattern_image(int w, int h, int c) -> Image {
    Image img(w, h, c);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* p = img.data() +
                         (static_cast<size_t>(y) * static_cast<size_t>(w) +
                          static_cast<size_t>(x)) *
                             static_cast<size_t>(c);
            p[0] = static_cast<uint8_t>((x * 13 + y * 7 + 11) & 0xFF);
            if (c >= 2) p[1] = static_cast<uint8_t>((x * 5 + y * 17 + 3) & 0xFF);
            if (c >= 3) p[2] = static_cast<uint8_t>((x * 19 + y * 3 + 29) & 0xFF);
            if (c >= 4) p[3] = static_cast<uint8_t>((x * 23 + y * 11) & 0xFF);
        }
    }
    return img;
}

void push_le16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void push_le32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

auto read_le32(const uint8_t* p) -> uint32_t {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

#ifdef UPIX_WITH_TIFF
auto contains_ascii(const std::vector<uint8_t>& buf, std::string_view needle) -> bool {
    const std::string_view sv(reinterpret_cast<const char*>(buf.data()), buf.size());
    return sv.find(needle) != std::string_view::npos;
}

auto build_test_exif_tiff() -> std::vector<uint8_t> {
    const std::string model = "Canon EOS R5";
    const std::string datetime = "2026:12:22 06:30:00";
    const uint32_t model_off = 50u;
    const uint32_t dt_off = model_off + static_cast<uint32_t>(model.size() + 1u);

    std::vector<uint8_t> tiff;
    tiff.push_back('I');
    tiff.push_back('I');
    push_le16(tiff, 42u);
    push_le32(tiff, 8u);
    push_le16(tiff, 3u);

    // 0x0110 Model
    push_le16(tiff, 0x0110u);
    push_le16(tiff, 2u);
    push_le32(tiff, static_cast<uint32_t>(model.size() + 1u));
    push_le32(tiff, model_off);

    // 0x0112 Orientation = 1
    push_le16(tiff, 0x0112u);
    push_le16(tiff, 3u);
    push_le32(tiff, 1u);
    push_le16(tiff, 1u);
    push_le16(tiff, 0u);

    // 0x0132 DateTime
    push_le16(tiff, 0x0132u);
    push_le16(tiff, 2u);
    push_le32(tiff, static_cast<uint32_t>(datetime.size() + 1u));
    push_le32(tiff, dt_off);

    push_le32(tiff, 0u);
    CHECK(tiff.size() == model_off);
    tiff.insert(tiff.end(), model.begin(), model.end());
    tiff.push_back(0u);
    CHECK(tiff.size() == dt_off);
    tiff.insert(tiff.end(), datetime.begin(), datetime.end());
    tiff.push_back(0u);
    return tiff;
}
#endif  // UPIX_WITH_TIFF

// ── BMP tests ───────────────────────────────────────────────────────────────

void test_bmp_roundtrip() {
    // 24-bit RGB round-trip (odd width to exercise 4-byte row padding)
    {
        const Image src = make_pattern_image(13, 9, 3);
        const std::string xmp = sr_marker::build_xmp("AnimeSharp-x4", 4, 1700000000);
        auto enc = src.save_to_memory("bmp", 90, xmp);
        CHECK(enc.has_value());
        CHECK(enc->size() >= 54u);
        // Guardrail: BMP must not append non-standard trailing XMP bytes.
        CHECK(read_le32(enc->data() + 2) == enc->size());
        CHECK(!sr_marker::probe(enc->data(), enc->size()).has_value());

        auto dec = Image::load_from_memory("bmp", *enc);
        CHECK(dec.has_value());
        CHECK(dec->width() == 13 && dec->height() == 9 && dec->channels() == 3);
        CHECK(std::memcmp(src.data(), dec->data(), src.size()) == 0);
    }

    // 32-bit RGBA round-trip (including alpha=0 pixels via BITMAPV4HEADER)
    {
        Image src = make_pattern_image(11, 7, 4);
        auto enc = src.save_to_memory("bmp", 90);
        CHECK(enc.has_value());
        auto dec = Image::load_from_memory("bmp", *enc);
        CHECK(dec.has_value());
        CHECK(dec->width() == 11 && dec->height() == 7 && dec->channels() == 4);
        CHECK(std::memcmp(src.data(), dec->data(), src.size()) == 0);
    }

    // 32-bit RGBA with all-zero alpha still decodes as 4-channel RGBA (explicit mask)
    {
        Image src(4, 3, 4);
        std::memset(src.data(), 0, src.size());
        src.data()[0] = 100;
        src.data()[1] = 150;
        src.data()[2] = 200;
        src.data()[3] = 0;
        auto enc = src.save_to_memory("bmp", 90);
        CHECK(enc.has_value());
        auto dec = Image::load_from_memory("bmp", *enc);
        CHECK(dec.has_value());
        CHECK(dec->channels() == 4);
        CHECK(dec->data()[0] == 100 && dec->data()[1] == 150 &&
              dec->data()[2] == 200 && dec->data()[3] == 0);
    }

    // 1-channel gray -> 24-bit RGB BMP
    {
        const Image src = make_pattern_image(7, 5, 1);
        auto enc = src.save_to_memory("bmp", 90);
        CHECK(enc.has_value());
        auto dec = Image::load_from_memory("bmp", *enc);
        CHECK(dec.has_value());
        CHECK(dec->width() == 7 && dec->height() == 5 && dec->channels() == 3);
        for (int i = 0; i < 35; ++i) {
            const uint8_t g = src.data()[static_cast<size_t>(i)];
            CHECK(dec->data()[static_cast<size_t>(i) * 3u + 0u] == g);
            CHECK(dec->data()[static_cast<size_t>(i) * 3u + 1u] == g);
            CHECK(dec->data()[static_cast<size_t>(i) * 3u + 2u] == g);
        }
    }
}

void test_bmp_direct_streaming_save(const fs::path& tmp) {
    // 8-bit 1, 2, 3, 4 channels with odd width (13x9) via Image::save
    const std::string xmp = sr_marker::build_xmp("AnimeSharp-x4", 4, 1700000000);
    for (int ch : {1, 2, 3, 4}) {
        const Image src = make_pattern_image(13, 9, ch);
        const fs::path bmp_path = tmp / ("direct_u8_c" + std::to_string(ch) + ".bmp");
        CHECK(src.save(bmp_path, 90, xmp).has_value());

        auto mem_bytes = src.save_to_memory("bmp", 90, xmp);
        auto disk_bytes = Image::load_raw(bmp_path);
        CHECK(mem_bytes.has_value() && disk_bytes.has_value());
        CHECK(*disk_bytes == *mem_bytes);
        CHECK(read_le32(disk_bytes->data() + 2) == disk_bytes->size());
        CHECK(!sr_marker::probe(disk_bytes->data(), disk_bytes->size()).has_value());

        auto dec = Image::load(bmp_path);
        CHECK(dec.has_value());
        CHECK(dec->width() == 13 && dec->height() == 9);
        if (ch == 3 || ch == 4) {
            CHECK(dec->channels() == ch);
            CHECK(std::memcmp(src.data(), dec->data(), src.size()) == 0);
        }
    }

    // 16-bit source saved directly to BMP via Image::save (on-the-fly per-row
    // downconversion without allocating a whole-frame 8-bit Image).
    for (int ch : {1, 2, 3, 4}) {
        Image src16(15, 11, ch, 16);
        for (size_t i = 0; i < src16.sample_count(); ++i) {
            src16.data16()[i] = static_cast<uint16_t>((i * 1031u + 137u) & 0xFFFFu);
        }
        EncoderOptions opts;
        opts.bit_depth = BitDepth::Bit16;  // triggers fallback warning + 8-bit BMP
        const fs::path bmp_path = tmp / ("direct_u16_c" + std::to_string(ch) + ".bmp");
        CHECK(src16.save(bmp_path, 90, xmp, opts).has_value());

        const Image ref8 = src16.to_8bit();
        auto ref_mem = ref8.save_to_memory("bmp", 90);
        auto disk_bytes = Image::load_raw(bmp_path);
        CHECK(ref_mem.has_value() && disk_bytes.has_value());
        CHECK(*disk_bytes == *ref_mem);
    }
}

void test_bmp_indexed_and_bitfields() {
    // 1-bit palette BMP (2x1, top-down)
    {
        std::vector<uint8_t> bmp;
        const uint32_t pal_size = 2u * 4u;
        const uint32_t pix_off = 14u + 40u + pal_size;
        const uint32_t file_size = pix_off + 4u;
        bmp.push_back('B');
        bmp.push_back('M');
        push_le32(bmp, file_size);
        push_le32(bmp, 0u);
        push_le32(bmp, pix_off);
        push_le32(bmp, 40u);
        push_le32(bmp, 2u);
        push_le32(bmp, static_cast<uint32_t>(-1));  // top-down height = 1
        push_le16(bmp, 1u);
        push_le16(bmp, 1u);  // 1 bpp
        push_le32(bmp, 0u);  // BI_RGB
        push_le32(bmp, 4u);
        push_le32(bmp, 0u);
        push_le32(bmp, 0u);
        push_le32(bmp, 2u);
        push_le32(bmp, 0u);
        // Palette: idx 0 = red (BGR 0,0,255), idx 1 = green (BGR 0,255,0)
        bmp.insert(bmp.end(), {0, 0, 255, 0, 0, 255, 0, 0});
        // Row: bit7=0 (red), bit6=1 (green) -> 0x40
        bmp.insert(bmp.end(), {0x40, 0, 0, 0});

        auto dec = Image::load_from_memory("bmp", bmp);
        CHECK(dec.has_value());
        CHECK(dec->width() == 2 && dec->height() == 1 && dec->channels() == 3);
        CHECK(dec->data()[0] == 255 && dec->data()[1] == 0 && dec->data()[2] == 0);
        CHECK(dec->data()[3] == 0 && dec->data()[4] == 255 && dec->data()[5] == 0);
    }

    // 4-bit palette BMP (2x1)
    {
        std::vector<uint8_t> bmp;
        const uint32_t pal_size = 16u * 4u;
        const uint32_t pix_off = 14u + 40u + pal_size;
        bmp.push_back('B');
        bmp.push_back('M');
        push_le32(bmp, pix_off + 4u);
        push_le32(bmp, 0u);
        push_le32(bmp, pix_off);
        push_le32(bmp, 40u);
        push_le32(bmp, 2u);
        push_le32(bmp, 1u);
        push_le16(bmp, 1u);
        push_le16(bmp, 4u);
        push_le32(bmp, 0u);
        push_le32(bmp, 4u);
        push_le32(bmp, 0u);
        push_le32(bmp, 0u);
        push_le32(bmp, 16u);
        push_le32(bmp, 0u);
        for (int i = 0; i < 16; ++i) {
            bmp.insert(bmp.end(), {static_cast<uint8_t>(i * 10),
                                   static_cast<uint8_t>(i * 11),
                                   static_cast<uint8_t>(i * 12), 0});
        }
        // High nibble = 3, low nibble = 7 -> 0x37
        bmp.insert(bmp.end(), {0x37, 0, 0, 0});
        auto dec = Image::load_from_memory("bmp", bmp);
        CHECK(dec.has_value());
        CHECK(dec->data()[0] == 36 && dec->data()[1] == 33 && dec->data()[2] == 30);
        CHECK(dec->data()[3] == 84 && dec->data()[4] == 77 && dec->data()[5] == 70);
    }

    // 8-bit palette BMP (2x1)
    {
        std::vector<uint8_t> bmp;
        const uint32_t pal_size = 256u * 4u;
        const uint32_t pix_off = 14u + 40u + pal_size;
        bmp.push_back('B');
        bmp.push_back('M');
        push_le32(bmp, pix_off + 4u);
        push_le32(bmp, 0u);
        push_le32(bmp, pix_off);
        push_le32(bmp, 40u);
        push_le32(bmp, 2u);
        push_le32(bmp, 1u);
        push_le16(bmp, 1u);
        push_le16(bmp, 8u);
        push_le32(bmp, 0u);
        push_le32(bmp, 4u);
        push_le32(bmp, 0u);
        push_le32(bmp, 0u);
        push_le32(bmp, 256u);
        push_le32(bmp, 0u);
        for (int i = 0; i < 256; ++i) {
            bmp.insert(bmp.end(), {static_cast<uint8_t>(255 - i),
                                   static_cast<uint8_t>(i),
                                   static_cast<uint8_t>((i * 2) & 0xFF), 0});
        }
        bmp.insert(bmp.end(), {10, 20, 0, 0});
        auto dec = Image::load_from_memory("bmp", bmp);
        CHECK(dec.has_value());
        CHECK(dec->data()[0] == 20 && dec->data()[1] == 10 && dec->data()[2] == 245);
        CHECK(dec->data()[3] == 40 && dec->data()[4] == 20 && dec->data()[5] == 235);
    }

    // 16-bit BI_BITFIELDS (RGB565) 2x1
    {
        std::vector<uint8_t> bmp;
        const uint32_t pix_off = 14u + 40u + 12u;
        bmp.push_back('B');
        bmp.push_back('M');
        push_le32(bmp, pix_off + 4u);
        push_le32(bmp, 0u);
        push_le32(bmp, pix_off);
        push_le32(bmp, 40u);
        push_le32(bmp, 2u);
        push_le32(bmp, 1u);
        push_le16(bmp, 1u);
        push_le16(bmp, 16u);
        push_le32(bmp, 3u);  // BI_BITFIELDS
        push_le32(bmp, 4u);
        push_le32(bmp, 0u);
        push_le32(bmp, 0u);
        push_le32(bmp, 0u);
        push_le32(bmp, 0u);
        push_le32(bmp, 0xF800u);  // R
        push_le32(bmp, 0x07E0u);  // G
        push_le32(bmp, 0x001Fu);  // B
        push_le16(bmp, 0xF800u);  // pure red
        push_le16(bmp, 0x001Fu);  // pure blue

        auto dec = Image::load_from_memory("bmp", bmp);
        CHECK(dec.has_value());
        CHECK(dec->channels() == 3);
        CHECK(dec->data()[0] == 255 && dec->data()[1] == 0 && dec->data()[2] == 0);
        CHECK(dec->data()[3] == 0 && dec->data()[4] == 0 && dec->data()[5] == 255);
    }
}

// ── TIFF tests ──────────────────────────────────────────────────────────────

#ifdef UPIX_WITH_TIFF

auto encode_tiff_with_options(const fs::path& path, const Image& img,
                              uint16_t compression, uint16_t bits_per_sample,
                              uint16_t orientation = ORIENTATION_TOPLEFT) -> std::vector<uint8_t> {
    TIFF* tif = TIFFOpen(path.string().c_str(), "w");
    CHECK(tif != nullptr);
    const uint16_t photo = (img.channels() == 1 || img.channels() == 2)
                               ? PHOTOMETRIC_MINISBLACK
                               : PHOTOMETRIC_RGB;
    TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, static_cast<uint32_t>(img.width()));
    TIFFSetField(tif, TIFFTAG_IMAGELENGTH, static_cast<uint32_t>(img.height()));
    TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, static_cast<uint16_t>(img.channels()));
    TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, bits_per_sample);
    TIFFSetField(tif, TIFFTAG_ORIENTATION, orientation);
    TIFFSetField(tif, TIFFTAG_PLANARCONFIG, static_cast<uint16_t>(PLANARCONFIG_CONTIG));
    TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, photo);
    TIFFSetField(tif, TIFFTAG_COMPRESSION, compression);
    if (img.channels() == 2 || img.channels() == 4) {
        uint16_t extra = EXTRASAMPLE_UNASSALPHA;
        TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, static_cast<uint16_t>(1), &extra);
    }

    const size_t row_samples = static_cast<size_t>(img.width()) * static_cast<size_t>(img.channels());
    if (bits_per_sample == 8) {
        std::vector<uint8_t> row(row_samples);
        for (int y = 0; y < img.height(); ++y) {
            std::memcpy(row.data(), img.data() + static_cast<size_t>(y) * row_samples, row_samples);
            CHECK(TIFFWriteScanline(tif, row.data(), static_cast<uint32_t>(y), 0) >= 0);
        }
    } else {
        std::vector<uint16_t> row16(row_samples);
        for (int y = 0; y < img.height(); ++y) {
            const uint8_t* src = img.data() + static_cast<size_t>(y) * row_samples;
            for (size_t i = 0; i < row_samples; ++i) {
                row16[i] = static_cast<uint16_t>(static_cast<uint16_t>(src[i]) * 257u);
            }
            CHECK(TIFFWriteScanline(tif, row16.data(), static_cast<uint32_t>(y), 0) >= 0);
        }
    }
    TIFFClose(tif);

    auto bytes = Image::load_raw(path);
    CHECK(bytes.has_value());
    return std::move(*bytes);
}

void test_tiff_roundtrip_and_compressions(const fs::path& tmp) {
    // Default LZW round-trip for 1, 2, 3, and 4 channels via both "tiff" and "tif"
    for (int ch : {1, 2, 3, 4}) {
        const Image src = make_pattern_image(17, 11, ch);
        const std::string fmt = (ch % 2 == 0) ? "tif" : "tiff";
        auto enc = src.save_to_memory(fmt, 90);
        CHECK(enc.has_value());
        auto dec = Image::load_from_memory(fmt, *enc);
        CHECK(dec.has_value());
        CHECK(dec->width() == 17 && dec->height() == 11 && dec->channels() == ch);
        CHECK(std::memcmp(src.data(), dec->data(), src.size()) == 0);
    }

    // Decode uncompressed, LZW, and Deflate TIFFs + 16-bit down-conversion
    const Image src_rgb = make_pattern_image(19, 13, 3);
    for (uint16_t comp : {static_cast<uint16_t>(COMPRESSION_NONE),
                          static_cast<uint16_t>(COMPRESSION_LZW),
                          static_cast<uint16_t>(COMPRESSION_ADOBE_DEFLATE)}) {
        const fs::path p = tmp / ("comp_" + std::to_string(comp) + ".tiff");
        auto bytes = encode_tiff_with_options(p, src_rgb, comp, 8);
        auto dec = Image::load_from_memory("tiff", bytes);
        CHECK(dec.has_value());
        CHECK(dec->width() == 19 && dec->height() == 13 && dec->channels() == 3);
        CHECK(std::memcmp(src_rgb.data(), dec->data(), src_rgb.size()) == 0);
    }

    // 16-bit RGB and 16-bit grayscale TIFF preserve full 16-bit precision
    for (int ch : {1, 3}) {
        const Image src8 = make_pattern_image(12, 8, ch);
        const fs::path p = tmp / ("u16_ch" + std::to_string(ch) + ".tif");
        auto bytes = encode_tiff_with_options(p, src8, COMPRESSION_LZW, 16);
        auto dec = Image::load_from_memory("tif", bytes);
        CHECK(dec.has_value());
        CHECK(dec->width() == 12 && dec->height() == 8 && dec->channels() == ch);
        CHECK(dec->bit_depth() == 16 && dec->is_16bit());
        for (size_t i = 0; i < src8.sample_count(); ++i) {
            CHECK(dec->data16()[i] == Image::upconvert_u8_to_u16(src8.data()[i]));
        }
        const Image down = dec->to_8bit();
        CHECK(std::memcmp(src8.data(), down.data(), src8.size()) == 0);
    }

    // Orientation 6 (90 CW) autorotates 6x4 -> 4x6
    {
        const Image src = make_pattern_image(6, 4, 3);
        const fs::path p = tmp / "orient6.tiff";
        auto bytes = encode_tiff_with_options(p, src, COMPRESSION_LZW, 8, ORIENTATION_RIGHTTOP);
        auto dec = Image::load_from_memory("tiff", bytes);
        CHECK(dec.has_value());
        CHECK(dec->width() == 4 && dec->height() == 6 && dec->channels() == 3);
    }
}

void test_tiff_metadata_and_sr_marker() {
    Image src = make_pattern_image(16, 12, 3);
    ImageMetadata meta;
    meta.icc = {0x00, 0x00, 0x00, 0x20, 'a', 'c', 's', 'p', 1, 2, 3, 4, 5, 6, 7, 8};
    meta.exif = build_test_exif_tiff();
    const std::string xmp = sr_marker::build_xmp("NomosUni-SPAN-x2", 2, 1735000000);

    auto enc = src.save_to_memory("tiff", 90, xmp, {}, meta);
    CHECK(enc.has_value());

    // sr_marker::probe detects the XMP packet directly in raw TIFF bytes
    auto marker = sr_marker::probe(enc->data(), enc->size());
    CHECK(marker.has_value());
    CHECK(marker->model == "NomosUni-SPAN-x2");
    CHECK(marker->scale == 2);
    CHECK(marker->ts == 1735000000);

    // Round-trip decode preserves ICC and EXIF metadata
    auto dec = Image::load_from_memory("tiff", *enc);
    CHECK(dec.has_value());
    CHECK(dec->metadata().icc == meta.icc);
    CHECK(!dec->metadata().exif.empty());
    CHECK(contains_ascii(dec->metadata().exif, "Canon EOS R5"));
    CHECK(contains_ascii(dec->metadata().exif, "2026:12:22 06:30:00"));
}

void test_tiff_direct_streaming_save(const fs::path& tmp) {
    ImageMetadata meta;
    meta.icc = {0x00, 0x00, 0x00, 0x20, 'a', 'c', 's', 'p', 1, 2, 3, 4, 5, 6, 7, 8};
    meta.exif = build_test_exif_tiff();
    const std::string xmp = sr_marker::build_xmp("NomosUni-SPAN-x2", 2, 1735000001);

    // 8-bit 1..4 channels via Image::save (.tif / .tiff)
    for (int ch : {1, 2, 3, 4}) {
        const Image src = make_pattern_image(19, 13, ch);
        const fs::path p = tmp / ("direct_u8_c" + std::to_string(ch) + ((ch % 2 == 0) ? ".tif" : ".tiff"));
        CHECK(src.save(p, 90, xmp, {}, meta).has_value());

        auto raw = Image::load_raw(p);
        CHECK(raw.has_value());
        auto marker = sr_marker::probe(raw->data(), raw->size());
        CHECK(marker.has_value() && marker->model == "NomosUni-SPAN-x2" && marker->scale == 2);

        auto dec = Image::load(p);
        CHECK(dec.has_value());
        CHECK(dec->width() == 19 && dec->height() == 13 && dec->channels() == ch && dec->bit_depth() == 8);
        CHECK(std::memcmp(src.data(), dec->data(), src.size()) == 0);
        CHECK(dec->metadata().icc == meta.icc);
        CHECK(contains_ascii(dec->metadata().exif, "Canon EOS R5"));
    }

    // 16-bit source saved as 16-bit TIFF and downconverted to 8-bit TIFF
    {
        Image src16(17, 11, 4, 16);
        for (size_t i = 0; i < src16.sample_count(); ++i) {
            src16.data16()[i] = static_cast<uint16_t>((i * 773u + 19u) & 0xFFFFu);
        }
        EncoderOptions opts16;
        opts16.bit_depth = BitDepth::Bit16;
        const fs::path p16 = tmp / "direct_u16.tiff";
        CHECK(src16.save(p16, 90, xmp, opts16, meta).has_value());
        auto dec16 = Image::load(p16);
        CHECK(dec16.has_value() && dec16->is_16bit() && dec16->channels() == 4);
        CHECK(std::memcmp(src16.data16(), dec16->data16(), src16.size()) == 0);

        EncoderOptions opts8;
        opts8.bit_depth = BitDepth::Bit8;
        const fs::path p8 = tmp / "direct_u16_to_u8.tif";
        CHECK(src16.save(p8, 90, xmp, opts8, meta).has_value());
        auto dec8 = Image::load(p8);
        const Image ref8 = src16.to_8bit();
        CHECK(dec8.has_value() && dec8->bit_depth() == 8 && dec8->channels() == 4);
        CHECK(std::memcmp(ref8.data(), dec8->data(), ref8.size()) == 0);
    }
}

#endif  // UPIX_WITH_TIFF

// ── Header probing & malformed input tests ──────────────────────────────────

void test_header_probing(const fs::path& tmp) {
    // BMP header probing (memory & disk)
    {
        const Image src = make_pattern_image(37, 23, 3);
        const fs::path bmp_path = tmp / "probe.bmp";
        CHECK(src.save(bmp_path).has_value());
        auto d = Image::probe_dimensions(bmp_path, /*allow_full_decode=*/false);
        CHECK(d.has_value());
        CHECK(d->first == 37 && d->second == 23);

        // BITMAPCOREHEADER (12-byte DIB) 120x80
        std::vector<uint8_t> core_bmp(26, 0);
        core_bmp[0] = 'B';
        core_bmp[1] = 'M';
        core_bmp[14] = 12;
        core_bmp[18] = 120;
        core_bmp[20] = 80;
        auto cd = Image::probe_header_dimensions(core_bmp.data(), core_bmp.size());
        CHECK(cd.has_value());
        CHECK(cd->first == 120 && cd->second == 80);
    }

    // TIFF header probing: synthetic big-endian TIFF (IFD at offset 8)
    {
        std::vector<uint8_t> be_tiff = {
            'M', 'M', 0x00, 0x2A, 0x00, 0x00, 0x00, 0x08,
            0x00, 0x02,  // 2 entries
            // Tag 256 (ImageWidth) LONG = 640
            0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x80,
            // Tag 257 (ImageLength) SHORT = 480
            0x01, 0x01, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x01, 0xE0, 0x00, 0x00,
        };
        auto td = Image::probe_header_dimensions(be_tiff.data(), be_tiff.size());
        CHECK(td.has_value());
        CHECK(td->first == 640 && td->second == 480);
    }

#ifdef UPIX_WITH_TIFF
    // Large TIFF (> 64 KiB) whose IFD0 sits past 64 KiB: probe_dimensions(false)
    // must still answer via stream-seeking without full decode.
    {
        const Image big = make_pattern_image(256, 160, 3);
        const fs::path tiff_path = tmp / "probe_large.tiff";
        auto bytes = encode_tiff_with_options(tiff_path, big, COMPRESSION_NONE, 8);
        CHECK(bytes.size() > 65536u);
        auto d = Image::probe_dimensions(tiff_path, /*allow_full_decode=*/false);
        CHECK(d.has_value());
        CHECK(d->first == 256 && d->second == 160);
    }
#endif
}

void test_malformed_inputs() {
    // Empty & truncated BMP
    CHECK(!Image::load_from_memory("bmp", std::vector<uint8_t>{}).has_value());
    CHECK(!Image::load_from_memory("bmp", std::vector<uint8_t>{'B', 'M', 0, 0}).has_value());

    // BMP with INT32_MIN height
    {
        std::vector<uint8_t> bad(60, 0);
        bad[0] = 'B';
        bad[1] = 'M';
        bad[10] = 54;
        bad[14] = 40;
        bad[18] = 4;            // width = 4
        bad[25] = 0x80;         // height = INT32_MIN
        bad[26] = 1;            // planes = 1
        bad[28] = 24;           // bpp = 24
        CHECK(!Image::load_from_memory("bmp", bad).has_value());
        CHECK(!Image::probe_header_dimensions(bad.data(), bad.size()).has_value());
    }

    // BMP with unsupported RLE8 compression
    {
        std::vector<uint8_t> rle(64, 0);
        rle[0] = 'B';
        rle[1] = 'M';
        rle[10] = 54;
        rle[14] = 40;
        rle[18] = 2;
        rle[22] = 2;
        rle[26] = 1;
        rle[28] = 8;
        rle[30] = 1;  // BI_RLE8
        CHECK(!Image::load_from_memory("bmp", rle).has_value());
    }

    // BMP with huge dimensions exceeding memory cap
    {
        std::vector<uint8_t> huge(64, 0);
        huge[0] = 'B';
        huge[1] = 'M';
        huge[10] = 54;
        huge[14] = 40;
        huge[18] = 0x00;
        huge[19] = 0x00;
        huge[20] = 0x01;  // width = 65536
        huge[22] = 0x00;
        huge[23] = 0x00;
        huge[24] = 0x01;  // height = 65536
        huge[26] = 1;
        huge[28] = 24;
        CHECK(!Image::load_from_memory("bmp", huge).has_value());
    }

    // Truncated / garbage TIFF
    CHECK(!Image::load_from_memory("tiff", std::vector<uint8_t>{}).has_value());
    CHECK(!Image::load_from_memory("tiff", std::vector<uint8_t>{'I', 'I', 42, 0}).has_value());
    CHECK(!Image::load_from_memory("tiff", std::vector<uint8_t>{'I', 'I', 42, 0, 99, 0, 0, 0}).has_value());
    CHECK(!Image::load_from_memory("tif", std::vector<uint8_t>{'X', 'Y', 'Z', 0, 0, 0, 0, 0}).has_value());
}

}  // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() /
                         ("upix-tiff-bmp-test-" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmp);

    test_bmp_roundtrip();
    test_bmp_direct_streaming_save(tmp);
    test_bmp_indexed_and_bitfields();
#ifdef UPIX_WITH_TIFF
    test_tiff_roundtrip_and_compressions(tmp);
    test_tiff_metadata_and_sr_marker();
    test_tiff_direct_streaming_save(tmp);
#endif
    test_header_probing(tmp);
    test_malformed_inputs();

    std::error_code ec;
    fs::remove_all(tmp, ec);
    std::println("test_image_tiff_bmp: PASS");
    return 0;
}
