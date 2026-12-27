#include "image_avif.hpp"
#include "image_internal.hpp"
#include "exif.hpp"
#include "logger.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <thread>

#if defined(UPIX_WITH_AVIF_ENCODER) || defined(UPIX_WITH_AVIF_DECODER)
// Compile-time linked libavif (opt-in build: `xmake f --avif-encoder=y` /
// `--avif-decoder=y`, Android: `-Pupix.avifEncoder=true` etc.). The codec
// version is pinned by the package manager at build time, so the ABI-overlay
// machinery of the dlopen path is unnecessary — direct calls into avif/avif.h.
#include <avif/avif.h>
#else
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#endif

namespace upix::avif_codec {
namespace {

auto be32(const uint8_t* p) -> uint32_t {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

auto box_type_eq(const uint8_t* type, const char* want) -> bool {
    return std::memcmp(type, want, 4) == 0;
}

auto find_brand(std::span<const uint8_t> data, const char* brand) -> bool {
    if (data.size() < 12 || !box_type_eq(&data[4], "ftyp")) {
        return false;
    }
    const uint32_t box_size = be32(data.data());
    if (box_size < 16) {
        return false;
    }
    const size_t limit = std::min(data.size(), static_cast<size_t>(box_size));
    for (size_t offset = 8; offset + 4 <= limit; offset += 4) {
        if (box_type_eq(&data[offset], brand)) {
            return true;
        }
    }
    return false;
}

struct IspeWalk {
    uint32_t width = 0;
    uint32_t height = 0;
};

auto walk_boxes(std::span<const uint8_t> data, size_t begin, size_t end,
                IspeWalk& out, int depth) -> void {
    if (depth > 12 || begin >= end || end > data.size()) {
        return;
    }
    const uint8_t* base = data.data();
    size_t offset = begin;
    while (offset + 8 <= end) {
        const uint32_t size32 = be32(base + offset);
        const uint8_t* type = base + offset + 4;
        size_t header = 8;
        uint64_t box_size = size32;
        if (size32 == 1) {
            if (offset + 16 > end) {
                return;
            }
            box_size = (static_cast<uint64_t>(be32(base + offset + 8)) << 32) |
                       be32(base + offset + 12);
            header = 16;
        } else if (size32 == 0) {
            box_size = end - offset;
        }
        // Compare against the remaining length rather than offset+box_size: for
        // a 64-bit largesize near 2^64 that addition wraps, the walk continues
        // with payload_end below payload_begin, and the ispe branch below then
        // reads past the buffer (payload_end - payload_begin underflows).
        if (box_size < header || box_size > static_cast<uint64_t>(end - offset)) {
            return;
        }
        const size_t payload_begin = offset + header;
        const size_t payload_end = offset + static_cast<size_t>(box_size);
        if (box_type_eq(type, "ispe") && payload_end - payload_begin >= 12) {
            out.width = be32(base + payload_begin + 4);
            out.height = be32(base + payload_begin + 8);
            return;
        }
        if (box_type_eq(type, "meta") && payload_end >= payload_begin + 4) {
            walk_boxes(data, payload_begin + 4, payload_end, out, depth + 1);
        } else if (box_type_eq(type, "iprp") || box_type_eq(type, "ipco")) {
            walk_boxes(data, payload_begin, payload_end, out, depth + 1);
        }
        if (out.width > 0 && out.height > 0) {
            return;
        }
        offset = payload_end;
    }
}

// Thread count shared by the encoder (parallel tiles) and RGB conversions.
auto codec_threads() -> int {
    const unsigned hw = std::thread::hardware_concurrency();
    return hw > 0 ? static_cast<int>(hw) : 4;
}

// AVIF chroma subsampling from EncoderOptions, degrading anything outside
// {420, 444} to the 420 default (validate() rejects them at config level).
auto avif_subsampling_or_default(int requested) -> int {
    return requested == 444 ? 444 : 420;
}

}  // namespace

auto looks_like_avif(const uint8_t* data, size_t size) -> bool {
    if (data == nullptr || size < 16) {
        return false;
    }
    const std::span<const uint8_t> bytes{data, size};
    return find_brand(bytes, "avif") || find_brand(bytes, "avis");
}

auto sniff_dimensions(const uint8_t* data, size_t size) -> std::pair<uint32_t, uint32_t> {
    if (data == nullptr || size < 16 || !looks_like_avif(data, size)) {
        return {0, 0};
    }
    IspeWalk found;
    walk_boxes(std::span<const uint8_t>{data, size}, 0, size, found, 0);
    return {found.width, found.height};
}

#if defined(UPIX_WITH_AVIF_ENCODER) || defined(UPIX_WITH_AVIF_DECODER)

// ── Static build ────────────────────────────────────────────────────────────

#if defined(UPIX_WITH_AVIF_DECODER)

auto load(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError> {
    avifDecoder* decoder = avifDecoderCreate();
    avifImage* image = avifImageCreateEmpty();
    if (!decoder || !image) {
        if (image) {
            avifImageDestroy(image);
        }
        if (decoder) {
            avifDecoderDestroy(decoder);
        }
        return std::unexpected(ImageError{25, "AVIF decoder allocation failed"});
    }

    const avifResult read_result =
        avifDecoderReadMemory(decoder, image, buffer.data(), buffer.size());
    avifDecoderDestroy(decoder);
    if (read_result != AVIF_RESULT_OK) {
        avifImageDestroy(image);
        return std::unexpected(
            ImageError{25, std::string("AVIF decode failed: ") + avifResultToString(read_result)});
    }
    if (image->width == 0 || image->height == 0) {
        avifImageDestroy(image);
        return std::unexpected(ImageError{25, "AVIF decode produced empty image"});
    }

    const bool has_alpha = image->alphaPlane != nullptr;
    const int channels = has_alpha ? 4 : 3;

    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, image);
    rgb.format = has_alpha ? AVIF_RGB_FORMAT_RGBA : AVIF_RGB_FORMAT_RGB;
    rgb.ignoreAlpha = AVIF_FALSE;
    rgb.depth = 8;
    rgb.maxThreads = codec_threads();
    if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK || rgb.pixels == nullptr ||
        rgb.width == 0 || rgb.height == 0) {
        avifImageDestroy(image);
        return std::unexpected(ImageError{25, "AVIF RGB allocation failed"});
    }
    if (avifImageYUVToRGB(image, &rgb) != AVIF_RESULT_OK) {
        avifRGBImageFreePixels(&rgb);
        avifImageDestroy(image);
        return std::unexpected(ImageError{25, "AVIF YUV to RGB failed"});
    }

    Image out(static_cast<int>(rgb.width), static_cast<int>(rgb.height), channels);
    const size_t row_bytes = static_cast<size_t>(rgb.width) * static_cast<size_t>(channels);
    const size_t src_stride = rgb.rowBytes != 0 ? rgb.rowBytes : row_bytes;
    for (uint32_t y = 0; y < rgb.height; ++y) {
        std::memcpy(
            out.data() + static_cast<size_t>(y) * row_bytes,
            rgb.pixels + static_cast<size_t>(y) * src_stride,
            row_bytes);
    }

    ImageMetadata meta;
    if (image->exif.data != nullptr && image->exif.size > 0 &&
        image->exif.size <= detail::kMaxExifBytes) {
        const auto tiff = exif::strip_exif_header({image->exif.data, image->exif.size});
        if (!tiff.empty()) {
            meta.exif.assign(tiff.begin(), tiff.end());
        }
    }
    if (image->icc.data != nullptr && image->icc.size > 0 &&
        image->icc.size <= detail::kMaxIccBytes) {
        meta.icc.assign(image->icc.data, image->icc.data + image->icc.size);
    }
    out.set_metadata(std::move(meta));

    avifRGBImageFreePixels(&rgb);
    avifImageDestroy(image);
    return out;
}

#else  // !UPIX_WITH_AVIF_DECODER

auto load(std::span<const uint8_t>) -> std::expected<Image, ImageError> {
    return std::unexpected(
        ImageError{24, "AVIF decode not built in (rebuild with --avif-decoder=y)"});
}

#endif  // UPIX_WITH_AVIF_DECODER

#if defined(UPIX_WITH_AVIF_ENCODER)

auto save(const Image& image, int quality, const std::string& xmp, const EncoderOptions& opts,
          const ImageMetadata& metadata) -> std::expected<std::vector<uint8_t>, ImageError> {
    if (image.channels() != 3 && image.channels() != 4) {
        return std::unexpected(ImageError{18, "AVIF save requires 3 or 4 channels"});
    }
    if (image.width() <= 0 || image.height() <= 0) {
        return std::unexpected(ImageError{26, "AVIF encode failed: empty image"});
    }

    avifImage* avif_image = avifImageCreate(
        static_cast<uint32_t>(image.width()),
        static_cast<uint32_t>(image.height()),
        8,
        avif_subsampling_or_default(opts.avif_subsampling) == 444
            ? AVIF_PIXEL_FORMAT_YUV444
            : AVIF_PIXEL_FORMAT_YUV420);
    if (!avif_image) {
        return std::unexpected(ImageError{26, "AVIF image allocation failed"});
    }
    if (!xmp.empty()) {
        // Strict here (the dlopen path is best-effort): silently dropping the
        // SR marker would break the skip-on-refeed contract.
        if (avifImageSetMetadataXMP(
                avif_image, reinterpret_cast<const uint8_t*>(xmp.data()),
                xmp.size()) != AVIF_RESULT_OK) {
            avifImageDestroy(avif_image);
            return std::unexpected(ImageError{26, "AVIF XMP metadata attach failed"});
        }
    }
    if (!metadata.exif.empty()) {
        const auto tiff = exif::strip_exif_header(metadata.exif);
        if (!tiff.empty() &&
            avifImageSetMetadataExif(avif_image, tiff.data(), tiff.size()) != AVIF_RESULT_OK) {
            LOG_WARNING("Image", "AVIF EXIF metadata attach failed; writing without EXIF");
        }
    }
    if (!metadata.icc.empty()) {
        if (avifImageSetProfileICC(
                avif_image, metadata.icc.data(), metadata.icc.size()) != AVIF_RESULT_OK) {
            LOG_WARNING("Image", "AVIF ICC profile attach failed; writing without ICC");
        }
    }

    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, avif_image);
    rgb.format = image.channels() == 4 ? AVIF_RGB_FORMAT_RGBA : AVIF_RGB_FORMAT_RGB;
    rgb.depth = 8;
    rgb.maxThreads = codec_threads();
    rgb.pixels = const_cast<uint8_t*>(image.data());
    rgb.rowBytes = static_cast<uint32_t>(image.width() * image.channels());
    if (avifImageRGBToYUV(avif_image, &rgb) != AVIF_RESULT_OK) {
        avifImageDestroy(avif_image);
        return std::unexpected(ImageError{26, "AVIF RGB to YUV failed"});
    }

    avifEncoder* encoder = avifEncoderCreate();
    if (!encoder) {
        avifImageDestroy(avif_image);
        return std::unexpected(ImageError{26, "AVIF encoder allocation failed"});
    }
    encoder->quality = std::clamp(quality, 1, 100);
    encoder->qualityAlpha = encoder->quality;
    encoder->speed = std::clamp(opts.avif_speed, 0, 10);
    // Without threads the encoder is single-threaded: a 4500² still takes ~13 s
    // where parallel tiles take ~2.4 s on the same machine.
    encoder->maxThreads =
        opts.avif_threads > 0 ? opts.avif_threads : codec_threads();

    avifRWData output = AVIF_DATA_EMPTY;
    const avifResult write_result = avifEncoderWrite(encoder, avif_image, &output);
    avifEncoderDestroy(encoder);
    avifImageDestroy(avif_image);

    if (write_result != AVIF_RESULT_OK || output.data == nullptr || output.size == 0) {
        if (output.data) {
            avifRWDataFree(&output);
        }
        if (write_result == AVIF_RESULT_NO_CODEC_AVAILABLE) {
            return std::unexpected(ImageError{27, "libavif built without an AV1 encoder"});
        }
        return std::unexpected(
            ImageError{26, std::string("AVIF encode failed: ") + avifResultToString(write_result)});
    }

    std::vector<uint8_t> encoded(output.data, output.data + output.size);
    avifRWDataFree(&output);
    return encoded;
}

#else  // !UPIX_WITH_AVIF_ENCODER

auto save(const Image&, int, const std::string&, const EncoderOptions&,
          const ImageMetadata&) -> std::expected<std::vector<uint8_t>, ImageError> {
    return std::unexpected(
        ImageError{27, "AVIF encode not built in (rebuild with --avif-encoder=y)"});
}

#endif  // UPIX_WITH_AVIF_ENCODER

auto avif_decode_available() -> bool {
#if defined(UPIX_WITH_AVIF_DECODER)
    return true;
#else
    return false;
#endif
}

auto avif_encode_available() -> bool {
#if defined(UPIX_WITH_AVIF_ENCODER)
    return true;
#else
    return false;
#endif
}

#else  // dlopen build (default)

// ── dlopen build ────────────────────────────────────────────────────────────

namespace {

using avifResult = int;

constexpr avifResult kAvifOk = 0;
constexpr avifResult kAvifNoCodecAvailable = 15;
constexpr int kAvifPixelFormatYuv444 = 1;
constexpr int kAvifPixelFormatYuv420 = 3;
constexpr int kAvifRgbFormatRgb = 0;
constexpr int kAvifRgbFormatRgba = 1;

struct AvifImage;
struct AvifDecoder;
struct AvifEncoder;

struct AvifRWData {
    uint8_t* data;
    size_t size;
};

// libavif 1.x public layout (SONAME .so.16). Trailing tail absorbs fields
// added after 1.0 so a newer SetDefaults cannot write past this struct.
struct AvifRGBImage {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    int format;
    int chroma_upsampling;
    int chroma_downsampling;
    int avoid_libyuv;
    int ignore_alpha;
    int alpha_premultiplied;
    int is_float;
    int max_threads;
    uint8_t* pixels;
    uint32_t row_bytes;
    uint8_t tail[128];
};

// Frozen 1.0 prefix of avifEncoder. We never allocate this; avifEncoderCreate
// returns the library-sized object and we only write quality/speed through it.
struct AvifEncoderOverlay {
    int codec_choice;
    int max_threads;
    int speed;
    int keyframe_interval;
    uint64_t timescale;
    int repetition_count;
    uint32_t extra_layer_count;
    int quality;
    int quality_alpha;
};

static_assert(offsetof(AvifEncoderOverlay, timescale) == 16);
static_assert(offsetof(AvifEncoderOverlay, quality) == 32);

// Frozen libavif 1.0.0 layout of avifImage (up to the "Version 1.0.0 ends
// here" ABI boundary in avif/avif.h). We never allocate this; libavif owns the
// struct and we only read width/height/icc/exif through it after decode.
struct AvifImageOverlay {
    uint32_t width;
    uint32_t height;
    uint32_t depth;

    int yuv_format;
    int yuv_range;
    int yuv_chroma_sample_position;
    uint8_t* yuv_planes[3];
    uint32_t yuv_row_bytes[3];
    int image_owns_yuv_planes;

    uint8_t* alpha_plane;
    uint32_t alpha_row_bytes;
    int image_owns_alpha_plane;
    int alpha_premultiplied;

    AvifRWData icc;

    uint16_t color_primaries;
    uint16_t transfer_characteristics;
    uint16_t matrix_coefficients;

    uint16_t clli_max_cll;
    uint16_t clli_max_pall;

    uint32_t transform_flags;
    uint32_t pasp_h_spacing;
    uint32_t pasp_v_spacing;
    uint32_t clap[8];
    uint8_t irot_angle;
    uint8_t imir_axis;

    AvifRWData exif;
    AvifRWData xmp;
};

using FnVersion = const char* (*)();
using FnResultToString = const char* (*)(avifResult);
using FnDecoderCreate = AvifDecoder* (*)();
using FnDecoderDestroy = void (*)(AvifDecoder*);
using FnDecoderReadMemory = avifResult (*)(AvifDecoder*, AvifImage*, const uint8_t*, size_t);
using FnImageCreate = AvifImage* (*)(uint32_t, uint32_t, uint32_t, int);
using FnImageCreateEmpty = AvifImage* (*)();
using FnImageDestroy = void (*)(AvifImage*);
using FnRgbSetDefaults = void (*)(AvifRGBImage*, const AvifImage*);
using FnRgbAllocatePixels = avifResult (*)(AvifRGBImage*);
using FnRgbFreePixels = void (*)(AvifRGBImage*);
using FnYuvToRgb = avifResult (*)(const AvifImage*, AvifRGBImage*);
using FnRgbToYuv = avifResult (*)(AvifImage*, const AvifRGBImage*);
using FnEncoderCreate = AvifEncoder* (*)();
using FnEncoderDestroy = void (*)(AvifEncoder*);
using FnEncoderWrite = avifResult (*)(AvifEncoder*, const AvifImage*, AvifRWData*);
using FnRwDataFree = void (*)(AvifRWData*);
// Optional since 1.0: absent only on pre-release/patched builds; metadata
// attachment degrades safely when any symbol is missing.
using FnImageSetMetadataXmp = avifResult (*)(AvifImage*, const uint8_t*, size_t);
using FnImageSetMetadataExif = avifResult (*)(AvifImage*, const uint8_t*, size_t);
using FnImageSetProfileIcc = avifResult (*)(AvifImage*, const uint8_t*, size_t);

struct AvifApi {
    void* lib = nullptr;
    FnVersion version = nullptr;
    FnResultToString result_to_string = nullptr;
    FnDecoderCreate decoder_create = nullptr;
    FnDecoderDestroy decoder_destroy = nullptr;
    FnDecoderReadMemory decoder_read_memory = nullptr;
    FnImageCreate image_create = nullptr;
    FnImageCreateEmpty image_create_empty = nullptr;
    FnImageDestroy image_destroy = nullptr;
    FnRgbSetDefaults rgb_set_defaults = nullptr;
    FnRgbAllocatePixels rgb_allocate_pixels = nullptr;
    FnRgbFreePixels rgb_free_pixels = nullptr;
    FnYuvToRgb yuv_to_rgb = nullptr;
    FnRgbToYuv rgb_to_yuv = nullptr;
    FnEncoderCreate encoder_create = nullptr;
    FnEncoderDestroy encoder_destroy = nullptr;
    FnEncoderWrite encoder_write = nullptr;
    FnRwDataFree rw_data_free = nullptr;
    FnImageSetMetadataXmp image_set_metadata_xmp = nullptr;
    FnImageSetMetadataExif image_set_metadata_exif = nullptr;
    FnImageSetProfileIcc image_set_profile_icc = nullptr;

    auto decode_ready() const -> bool {
        return lib && decoder_create && decoder_destroy && decoder_read_memory &&
               image_create_empty && image_destroy && rgb_set_defaults &&
               rgb_allocate_pixels && rgb_free_pixels && yuv_to_rgb;
    }

    auto encode_ready() const -> bool {
        return decode_ready() && image_create && rgb_to_yuv && encoder_create &&
               encoder_destroy && encoder_write && rw_data_free;
    }
};

#if defined(_WIN32)
using LibHandle = HMODULE;

auto open_lib(const char* name) -> LibHandle {
    return LoadLibraryA(name);
}

auto close_lib(LibHandle handle) -> void {
    if (handle) {
        FreeLibrary(handle);
    }
}

auto load_sym(LibHandle handle, const char* name) -> void* {
    return reinterpret_cast<void*>(GetProcAddress(handle, name));
}
#else
using LibHandle = void*;

auto open_lib(const char* name) -> LibHandle {
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
}

auto close_lib(LibHandle handle) -> void {
    if (handle) {
        dlclose(handle);
    }
}

auto load_sym(LibHandle handle, const char* name) -> void* {
    return dlsym(handle, name);
}
#endif

auto try_open_avif() -> LibHandle {
#if defined(_WIN32)
    const char* names[] = {"libavif-16.dll", "avif-16.dll", "libavif.dll", "avif.dll"};
#elif defined(__APPLE__)
    const char* names[] = {
        "libavif.16.dylib",
        "libavif.dylib",
        "/opt/homebrew/lib/libavif.16.dylib",
        "/opt/homebrew/lib/libavif.dylib",
        "/usr/local/lib/libavif.16.dylib",
        "/usr/local/lib/libavif.dylib",
    };
#else
    const char* names[] = {"libavif.so.16", "libavif.so"};
#endif
    for (const char* name : names) {
        if (LibHandle handle = open_lib(name)) {
            return handle;
        }
    }
    return nullptr;
}

auto result_text(const AvifApi& api, avifResult result) -> std::string {
    if (api.result_to_string) {
        if (const char* text = api.result_to_string(result)) {
            if (text[0] != '\0') {
                return text;
            }
        }
    }
    return std::to_string(result);
}

auto missing_library_message() -> std::string {
    return "AVIF needs libavif. Install: pacman -S libavif | apt install libavif16 | brew install libavif";
}

auto missing_encoder_message() -> std::string {
    return "libavif cannot encode AVIF (no aom/svt-av1). Reinstall libavif with an encoder";
}

// Shared by load_api() (logged, for real decode/encode work) and the quiet
// completion probes below.
auto bind_symbols(LibHandle handle) -> AvifApi {
    AvifApi api;
    api.lib = handle;
    auto bind = [&](const char* name) { return load_sym(handle, name); };
    api.version = reinterpret_cast<FnVersion>(bind("avifVersion"));
    api.result_to_string = reinterpret_cast<FnResultToString>(bind("avifResultToString"));
    api.decoder_create = reinterpret_cast<FnDecoderCreate>(bind("avifDecoderCreate"));
    api.decoder_destroy = reinterpret_cast<FnDecoderDestroy>(bind("avifDecoderDestroy"));
    api.decoder_read_memory =
        reinterpret_cast<FnDecoderReadMemory>(bind("avifDecoderReadMemory"));
    api.image_create = reinterpret_cast<FnImageCreate>(bind("avifImageCreate"));
    api.image_create_empty = reinterpret_cast<FnImageCreateEmpty>(bind("avifImageCreateEmpty"));
    api.image_destroy = reinterpret_cast<FnImageDestroy>(bind("avifImageDestroy"));
    api.rgb_set_defaults = reinterpret_cast<FnRgbSetDefaults>(bind("avifRGBImageSetDefaults"));
    api.rgb_allocate_pixels =
        reinterpret_cast<FnRgbAllocatePixels>(bind("avifRGBImageAllocatePixels"));
    api.rgb_free_pixels = reinterpret_cast<FnRgbFreePixels>(bind("avifRGBImageFreePixels"));
    api.yuv_to_rgb = reinterpret_cast<FnYuvToRgb>(bind("avifImageYUVToRGB"));
    api.rgb_to_yuv = reinterpret_cast<FnRgbToYuv>(bind("avifImageRGBToYUV"));
    api.encoder_create = reinterpret_cast<FnEncoderCreate>(bind("avifEncoderCreate"));
    api.encoder_destroy = reinterpret_cast<FnEncoderDestroy>(bind("avifEncoderDestroy"));
    api.encoder_write = reinterpret_cast<FnEncoderWrite>(bind("avifEncoderWrite"));
    api.rw_data_free = reinterpret_cast<FnRwDataFree>(bind("avifRWDataFree"));
    api.image_set_metadata_xmp =
        reinterpret_cast<FnImageSetMetadataXmp>(bind("avifImageSetMetadataXMP"));
    api.image_set_metadata_exif =
        reinterpret_cast<FnImageSetMetadataExif>(bind("avifImageSetMetadataExif"));
    api.image_set_profile_icc =
        reinterpret_cast<FnImageSetProfileIcc>(bind("avifImageSetProfileICC"));
    return api;
}

// libavif 1.x is the only accepted ABI; anything else is treated as absent.
auto version_is_1x(const AvifApi& api) -> bool {
    const char* version = api.version ? api.version() : "";
    return version != nullptr && version[0] == '1' && version[1] == '.';
}

auto load_api() -> const AvifApi& {
    static std::once_flag once;
    static AvifApi api;
    std::call_once(once, [] {
        LibHandle handle = try_open_avif();
        if (!handle) {
            return;
        }
        api = bind_symbols(handle);

        if (!api.decode_ready()) {
            LOG_WARNING("Image", "libavif loaded but required decode symbols are missing");
            close_lib(handle);
            api = AvifApi{};
            return;
        }
        if (!version_is_1x(api)) {
            LOG_WARNING(
                "Image",
                "libavif version is not 1.x (got {}), refusing to use it",
                api.version ? api.version() : "unknown");
            close_lib(handle);
            api = AvifApi{};
            return;
        }
        LOG_INFO("Image", "Using system libavif {}", api.version());
    });
    return api;
}

}  // namespace

auto load(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError> {
    const AvifApi& api = load_api();
    if (!api.decode_ready()) {
        return std::unexpected(ImageError{24, missing_library_message()});
    }

    AvifDecoder* decoder = api.decoder_create();
    AvifImage* image = api.image_create_empty();
    if (!decoder || !image) {
        if (image) {
            api.image_destroy(image);
        }
        if (decoder) {
            api.decoder_destroy(decoder);
        }
        return std::unexpected(ImageError{25, "AVIF decoder allocation failed"});
    }

    const avifResult read_result =
        api.decoder_read_memory(decoder, image, buffer.data(), buffer.size());
    api.decoder_destroy(decoder);
    if (read_result != kAvifOk) {
        api.image_destroy(image);
        return std::unexpected(
            ImageError{25, "AVIF decode failed: " + result_text(api, read_result)}
        );
    }

    const auto* head = reinterpret_cast<const AvifImageOverlay*>(image);
    if (head->width == 0 || head->height == 0) {
        api.image_destroy(image);
        return std::unexpected(ImageError{25, "AVIF decode produced empty image"});
    }

    // Decode to RGBA without inspecting unverified avifImage offsets (ABI-safe
    // across libavif 1.x). Opaque images are compacted to 3-channel RGB below.
    AvifRGBImage rgb{};
    api.rgb_set_defaults(&rgb, image);
    rgb.format = kAvifRgbFormatRgba;
    rgb.ignore_alpha = 0;
    rgb.depth = 8;
    rgb.max_threads = codec_threads();  // parallel YUV→RGB when libyuv steps aside
    const avifResult alloc_result = api.rgb_allocate_pixels(&rgb);
    if (alloc_result != kAvifOk || rgb.pixels == nullptr || rgb.width == 0 || rgb.height == 0) {
        api.image_destroy(image);
        return std::unexpected(ImageError{25, "AVIF RGB allocation failed"});
    }

    const avifResult convert_result = api.yuv_to_rgb(image, &rgb);
    if (convert_result != kAvifOk) {
        api.rgb_free_pixels(&rgb);
        api.image_destroy(image);
        return std::unexpected(
            ImageError{25, "AVIF YUV to RGB failed: " + result_text(api, convert_result)}
        );
    }

    const size_t rgba_row_bytes = static_cast<size_t>(rgb.width) * 4;
    const size_t src_stride =
        rgb.row_bytes != 0 ? static_cast<size_t>(rgb.row_bytes) : rgba_row_bytes;

    bool has_transparency = false;
    for (uint32_t y = 0; y < rgb.height && !has_transparency; ++y) {
        const uint8_t* src_row = rgb.pixels + static_cast<size_t>(y) * src_stride;
        for (uint32_t x = 0; x < rgb.width; ++x) {
            if (src_row[static_cast<size_t>(x) * 4 + 3] < 255) {
                has_transparency = true;
                break;
            }
        }
    }

    Image out(static_cast<int>(rgb.width), static_cast<int>(rgb.height),
              has_transparency ? 4 : 3);
    if (has_transparency) {
        for (uint32_t y = 0; y < rgb.height; ++y) {
            std::memcpy(
                out.data() + static_cast<size_t>(y) * rgba_row_bytes,
                rgb.pixels + static_cast<size_t>(y) * src_stride,
                rgba_row_bytes
            );
        }
    } else {
        const size_t rgb_row_bytes = static_cast<size_t>(rgb.width) * 3;
        for (uint32_t y = 0; y < rgb.height; ++y) {
            const uint8_t* src_row = rgb.pixels + static_cast<size_t>(y) * src_stride;
            uint8_t* dst_row = out.data() + static_cast<size_t>(y) * rgb_row_bytes;
            for (uint32_t x = 0; x < rgb.width; ++x) {
                const size_t s = static_cast<size_t>(x) * 4;
                const size_t d = static_cast<size_t>(x) * 3;
                dst_row[d + 0] = src_row[s + 0];
                dst_row[d + 1] = src_row[s + 1];
                dst_row[d + 2] = src_row[s + 2];
            }
        }
    }

    ImageMetadata meta;
    if (head->exif.data != nullptr && head->exif.size > 0 &&
        head->exif.size <= detail::kMaxExifBytes) {
        const auto tiff = exif::strip_exif_header({head->exif.data, head->exif.size});
        if (!tiff.empty()) {
            meta.exif.assign(tiff.begin(), tiff.end());
        }
    }
    if (head->icc.data != nullptr && head->icc.size > 0 &&
        head->icc.size <= detail::kMaxIccBytes) {
        meta.icc.assign(head->icc.data, head->icc.data + head->icc.size);
    }
    out.set_metadata(std::move(meta));

    api.rgb_free_pixels(&rgb);
    api.image_destroy(image);
    return out;
}

auto save(const Image& image, int quality, const std::string& xmp, const EncoderOptions& opts,
          const ImageMetadata& metadata) -> std::expected<std::vector<uint8_t>, ImageError> {
    if (image.channels() != 3 && image.channels() != 4) {
        return std::unexpected(ImageError{18, "AVIF save requires 3 or 4 channels"});
    }
    if (image.width() <= 0 || image.height() <= 0) {
        return std::unexpected(ImageError{26, "AVIF encode failed: empty image"});
    }

    const AvifApi& api = load_api();
    if (!api.decode_ready()) {
        return std::unexpected(ImageError{24, missing_library_message()});
    }
    if (!api.encode_ready()) {
        return std::unexpected(ImageError{27, missing_encoder_message()});
    }

    AvifImage* avif_image = api.image_create(
        static_cast<uint32_t>(image.width()),
        static_cast<uint32_t>(image.height()),
        8,
        avif_subsampling_or_default(opts.avif_subsampling) == 444
            ? kAvifPixelFormatYuv444
            : kAvifPixelFormatYuv420
    );
    if (!avif_image) {
        return std::unexpected(ImageError{26, "AVIF image allocation failed"});
    }

    // The XMP, EXIF, and ICC payloads ride along as AVIF items (encoder_write
    // picks them up from the image). Best-effort: an older libavif without any
    // optional symbol degrades safely.
    if (!xmp.empty() && api.image_set_metadata_xmp) {
        api.image_set_metadata_xmp(
            avif_image, reinterpret_cast<const uint8_t*>(xmp.data()), xmp.size());
    }
    if (!metadata.exif.empty() && api.image_set_metadata_exif) {
        const auto tiff = exif::strip_exif_header(metadata.exif);
        if (!tiff.empty()) {
            api.image_set_metadata_exif(avif_image, tiff.data(), tiff.size());
        }
    }
    if (!metadata.icc.empty() && api.image_set_profile_icc) {
        api.image_set_profile_icc(
            avif_image, metadata.icc.data(), metadata.icc.size());
    }

    AvifRGBImage rgb{};
    api.rgb_set_defaults(&rgb, avif_image);
    rgb.format = image.channels() == 4 ? kAvifRgbFormatRgba : kAvifRgbFormatRgb;
    rgb.depth = 8;
    rgb.max_threads = codec_threads();
    rgb.pixels = const_cast<uint8_t*>(image.data());
    rgb.row_bytes = static_cast<uint32_t>(image.width() * image.channels());

    const avifResult convert_result = api.rgb_to_yuv(avif_image, &rgb);
    if (convert_result != kAvifOk) {
        api.image_destroy(avif_image);
        return std::unexpected(
            ImageError{26, "AVIF RGB to YUV failed: " + result_text(api, convert_result)}
        );
    }

    AvifEncoder* encoder = api.encoder_create();
    if (!encoder) {
        api.image_destroy(avif_image);
        return std::unexpected(ImageError{26, "AVIF encoder allocation failed"});
    }
    auto* overlay = reinterpret_cast<AvifEncoderOverlay*>(encoder);
    overlay->quality = quality;
    overlay->quality_alpha = quality;
    overlay->speed = std::clamp(opts.avif_speed, 0, 10);
    // Without threads the encoder is single-threaded: a 4500² still takes ~13 s
    // where `avifenc -j N` (parallel tiles) takes ~2.4 s on the same machine.
    overlay->max_threads =
        opts.avif_threads > 0 ? opts.avif_threads : codec_threads();

    AvifRWData output{nullptr, 0};
    const avifResult write_result = api.encoder_write(encoder, avif_image, &output);
    api.encoder_destroy(encoder);
    api.image_destroy(avif_image);

    if (write_result != kAvifOk || output.data == nullptr || output.size == 0) {
        if (output.data) {
            api.rw_data_free(&output);
        }
        if (write_result == kAvifNoCodecAvailable) {
            return std::unexpected(ImageError{27, missing_encoder_message()});
        }
        return std::unexpected(
            ImageError{26, "AVIF encode failed: " + result_text(api, write_result)}
        );
    }

    std::vector<uint8_t> encoded(output.data, output.data + output.size);
    api.rw_data_free(&output);
    return encoded;
}

namespace {

// Same acceptance rules as load_api(), minus the logging: completion queries
// run on every TAB press and their stdout must stay pure candidate lines.
// The handle deliberately stays open for the process lifetime, like load_api().
auto probe_api_quietly() -> const AvifApi& {
    static const AvifApi api = [] {
        LibHandle handle = try_open_avif();
        if (handle == nullptr) {
            return AvifApi{};
        }
        AvifApi bound = bind_symbols(handle);
        if (!bound.decode_ready() || !version_is_1x(bound)) {
            close_lib(handle);
            return AvifApi{};
        }
        return bound;
    }();
    return api;
}

}  // namespace

auto avif_decode_available() -> bool { return probe_api_quietly().decode_ready(); }
auto avif_encode_available() -> bool { return probe_api_quietly().encode_ready(); }

#endif  // static vs dlopen

}  // namespace upix::avif_codec
