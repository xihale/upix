#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "utils/exif.hpp"
#include "utils/image.hpp"

namespace upix::jni {

// Decodes an encoded image buffer into an upright 8-bit 3-channel RGB Image
// for Android local inference. `on_encoded_consumed` is invoked immediately
// after the encoded input bytes are no longer needed (allowing JNI callers to
// release pinned jbyteArray elements before rotation and channel conversion).
template <typename OnConsumed>
inline auto decode_to_rgb8(std::string_view format_name, std::span<const uint8_t> encoded_span, int exif_orientation,
                           OnConsumed&& on_encoded_consumed,
                           int* failed_orientation = nullptr) -> std::expected<upix::Image, std::string> {
    auto image_result = upix::Image::load_from_memory(std::string(format_name), encoded_span);
    if (!image_result) {
        return std::unexpected(image_result.error().message);
    }
    upix::Image image = std::move(image_result.value());
    image.ensure_8bit();

    // Portrait inputs: bake the EXIF transform into the decoded grid so the
    // upscale runs on the upright frame (same helper as the CLI/remote
    // path). JPEG orientation is parsed here from the encoded bytes; PNG and
    // WebP EXIF are only readable by the Kotlin ExifInterface, so their code
    // arrives as a parameter. AVIF keeps its libavif irot/imir semantics.
    int orientation = 1;
    if (format_name == "jpg" || format_name == "jpeg") {
        orientation = upix::exif::parse_jpeg_exif_orientation(encoded_span.data(), encoded_span.size());
    } else if (exif_orientation >= 2 && exif_orientation <= 8) {
        orientation = exif_orientation;
    }
    on_encoded_consumed();
    if (orientation != 1 && !upix::exif::autorotate_image(image, orientation)) {
        if (failed_orientation != nullptr) {
            *failed_orientation = orientation;
        }
    }

    if (image.channels() != 3) {
        auto converted = upix::convert_image_channels(image, 3);
        if (!converted) {
            return std::unexpected(converted.error().message);
        }
        image = std::move(converted.value());
    }
    if (!image.valid() || image.data() == nullptr) {
        return std::unexpected("decoded image buffer is empty");
    }
    return image;
}

inline auto decode_to_rgb8(std::string_view format_name, std::span<const uint8_t> encoded_span,
                           int exif_orientation = 1,
                           int* failed_orientation = nullptr) -> std::expected<upix::Image, std::string> {
    return decode_to_rgb8(format_name, encoded_span, exif_orientation, [] {}, failed_orientation);
}

} // namespace upix::jni
