#pragma once

#include "image_internal.hpp"

#include <cstddef>
#include <cstdio>
#include <stdexcept>
#include <string>

extern "C" {
#include <jpeglib.h>
}

namespace upix::detail {

// libjpeg's default error_exit calls exit() — on ANY thread that is fatal
// to the whole process (a corrupt remote submit would take the entire
// coordinator down mid-batch). Route hard errors through a C++ exception
// instead; libjpeg frames are plain C (nothing to clean up), so
// table-based unwinding crosses them safely.
struct JpegErrorHook {
    jpeg_error_mgr pub{};
    std::string message;
};

template <typename JpegStruct>
inline void attach_jpeg_error_hook(JpegStruct& cinfo, JpegErrorHook& hook) noexcept {
    cinfo.err = &hook.pub;
    jpeg_std_error(&hook.pub);
    hook.pub.error_exit = [](j_common_ptr jerr_info) {
        auto* self = reinterpret_cast<JpegErrorHook*>(jerr_info->err);
        char buf[JMSG_LENGTH_MAX] = {};
        (*jerr_info->err->format_message)(jerr_info, buf);
        self->message = buf;
        throw std::runtime_error(buf);
    };
}

// Shared by save_jpeg_to_memory and StreamingImageEncoder::Impl::start_jpeg:
// configures dimensions, color space, chroma subsampling (420/422/444),
// clamped quality, starts compression, and emits metadata markers.
void configure_and_start_jpeg_compress(jpeg_compress_struct& cinfo,
                                       int width, int height, int out_channels,
                                       int quality, const std::string& xmp,
                                       const EncoderOptions& opts,
                                       const ImageMetadata& metadata);

} // namespace upix::detail
