#include "streaming_encoder.hpp"

#include <png.h>
#include <jpeglib.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "utils/image_internal.hpp"  // detail::staging_path_for / publish_staged_file

namespace upix {

namespace {

// PNG color type for 1-4 channel 8-bit images (same table as the whole-frame
// writers; entry 0 unused).
constexpr uint8_t kPngColorTypeByChannels[5] = {0, 0, 4, 2, 6};

// libpng write callbacks onto a std::FILE* (byte stream identical to the
// whole-frame streaming writer's std::ofstream callbacks).
void png_write_to_file(png_structp png, png_bytep data, png_size_t length) {
    auto* file = static_cast<std::FILE*>(png_get_io_ptr(png));
    if (std::fwrite(data, 1, length, file) != length) {
        png_error(png, "PNG write failed");
    }
}

void png_flush_file(png_structp png) {
    auto* file = static_cast<std::FILE*>(png_get_io_ptr(png));
    std::fflush(file);
}

// libjpeg's default error_exit calls exit() — route hard errors through an
// exception instead (same shape as the decode/encode hooks in image_codecs).
struct JpegErrorHook {
    jpeg_error_mgr pub{};
    std::string message;
};

} // namespace

struct StreamingImageEncoder::Impl {
    enum class Format { Png, Jpeg };

    std::filesystem::path final_path;
    std::filesystem::path tmp_path;
    Format format = Format::Png;
    int width = 0;
    int height = 0;
    int channels = 0;
    int next_y = 0;
    bool poisoned = false;
    bool finished = false;
    bool published = false;
    ImageError error{0, ""};

    std::FILE* file = nullptr;

    // PNG state
    png_structp png = nullptr;
    png_infop info = nullptr;

    // JPEG state (started == compressor created; finished == destroyed)
    jpeg_compress_struct cinfo{};
    JpegErrorHook hook{};
    bool jpeg_created = false;

    void fail(int code, const std::string& message) {
        if (!poisoned) {
            poisoned = true;
            error = ImageError{code, message};
        }
    }

    void cleanup_png() {
        if (png != nullptr) {
            png_infop info_ptr = info;
            png_destroy_write_struct(&png, info_ptr ? &info_ptr : nullptr);
            png = nullptr;
            info = nullptr;
        }
    }

    void cleanup_jpeg() {
        if (jpeg_created) {
            jpeg_destroy_compress(&cinfo);
            jpeg_created = false;
        }
    }

    void cleanup() {
        cleanup_png();
        cleanup_jpeg();
        if (file != nullptr) {
            std::fclose(file);
            file = nullptr;
        }
    }

    // Discard the staged file (destructor path and failed finish()).
    void discard_staged_file() {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
    }

    bool open_staged_file() {
        tmp_path = detail::staging_path_for(final_path);
        file = std::fopen(tmp_path.string().c_str(), "wb");
        if (file == nullptr) {
            fail(3, "Cannot open staged file for writing: " + tmp_path.string());
            return false;
        }
        return true;
    }

    bool start_png(int quality, const std::string& xmp, const EncoderOptions& opts) {
        if (channels < 1 || channels > 4) {
            fail(3, "Unsupported channel count for PNG: " + std::to_string(channels));
            return false;
        }
        // Same level derivation as the whole-frame writers (png_zlib_level,
        // floored at 1 like save_png_streaming).
        int level;
        if (opts.png_level >= 0) {
            level = std::clamp(opts.png_level, 0, 9);
        } else {
            const int q = std::clamp(quality, 1, 100);
            level = std::clamp(((100 - q) * 9 + 50) / 100, 0, 9);
        }
        if (level < 1) level = 1;

        png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
        if (png == nullptr) {
            fail(5, "Failed to create PNG write struct");
            return false;
        }
        info = png_create_info_struct(png);
        if (info == nullptr) {
            cleanup_png();
            fail(5, "Failed to create PNG info struct");
            return false;
        }

        // setjmp target for every libpng call below and in write_rows/finish.
        if (setjmp(png_jmpbuf(png))) {
            fail(4, "Failed to write PNG stream: " + final_path.string());
            return false;
        }

        png_set_write_fn(png, file, png_write_to_file, png_flush_file);
        png_set_compression_level(png, level);
        png_set_filter(png, 0, PNG_FILTER_AVG);
        png_set_IHDR(png, info,
                     static_cast<png_uint_32>(width),
                     static_cast<png_uint_32>(height),
                     8, kPngColorTypeByChannels[channels],
                     PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                     PNG_FILTER_TYPE_DEFAULT);
        if (!xmp.empty()) {
            png_text text{};
            text.compression = PNG_ITXT_COMPRESSION_NONE;
            text.key = const_cast<png_charp>("XML:com.adobe.xmp");
            text.text = const_cast<png_charp>(xmp.c_str());
            text.itxt_length = xmp.size();
            png_set_text(png, info, &text, 1);
        }
        png_write_info(png, info);
        return true;
    }

    bool start_jpeg(int quality, const std::string& xmp, const EncoderOptions& opts) {
        if (channels != 1 && channels != 3) {
            fail(15, "JPEG only supports 1 or 3 channels");
            return false;
        }
        try {
            cinfo.err = &hook.pub;
            jpeg_std_error(&hook.pub);
            hook.pub.error_exit = [](j_common_ptr jerr_info) {
                auto* self = reinterpret_cast<JpegErrorHook*>(jerr_info->err);
                char buf[JMSG_LENGTH_MAX] = {};
                (*jerr_info->err->format_message)(jerr_info, buf);
                self->message = buf;
                throw std::runtime_error(buf);
            };
            jpeg_create_compress(&cinfo);
            jpeg_created = true;
            jpeg_stdio_dest(&cinfo, file);

            cinfo.image_width = static_cast<JDIMENSION>(width);
            cinfo.image_height = static_cast<JDIMENSION>(height);
            cinfo.input_components = channels;
            cinfo.in_color_space = channels == 1 ? JCS_GRAYSCALE : JCS_RGB;
            jpeg_set_defaults(&cinfo);
            // Same chroma subsampling factors as save_jpeg_to_memory
            // (420 default, 422/444 widen chroma).
            if (channels == 3) {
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

            if (!xmp.empty()) {
                static constexpr std::string_view kJpegXmpNamespace =
                    "http://ns.adobe.com/xap/1.0/\0";
                std::vector<uint8_t> app1;
                app1.reserve(kJpegXmpNamespace.size() + xmp.size());
                app1.insert(app1.end(), kJpegXmpNamespace.begin(),
                            kJpegXmpNamespace.end());  // includes the NUL
                app1.insert(app1.end(), xmp.begin(), xmp.end());
                jpeg_write_marker(&cinfo, JPEG_APP0 + 1, app1.data(),
                                  static_cast<unsigned int>(app1.size()));
            }
            return true;
        } catch (const std::exception& e) {
            fail(21, std::string("JPEG encode failed: ") + e.what());
            return false;
        }
    }

    void write_png_rows(int rows, const uint8_t* data) noexcept {
        if (setjmp(png_jmpbuf(png))) {
            fail(4, "Failed to write PNG stream: " + final_path.string());
            return;
        }
        const size_t stride = static_cast<size_t>(width) * static_cast<size_t>(channels);
        const uint8_t* row = data;
        for (int i = 0; i < rows; ++i, row += stride) {
            png_write_row(png, const_cast<png_bytep>(row));
        }
    }

    void write_jpeg_rows(int rows, const uint8_t* data) noexcept {
        try {
            std::vector<JSAMPROW> row_pointers(static_cast<size_t>(rows));
            const size_t stride = static_cast<size_t>(width) * static_cast<size_t>(channels);
            for (int i = 0; i < rows; ++i) {
                row_pointers[static_cast<size_t>(i)] =
                    const_cast<JSAMPROW>(data + static_cast<size_t>(i) * stride);
            }
            JDIMENSION remaining = static_cast<JDIMENSION>(rows);
            while (remaining > 0) {
                remaining -= jpeg_write_scanlines(
                    &cinfo, row_pointers.data() + (static_cast<size_t>(rows) - remaining),
                    remaining);
            }
        } catch (const std::exception& e) {
            fail(21, std::string("JPEG encode failed: ") + e.what());
        } catch (...) {
            fail(21, "JPEG encode failed (unknown exception)");
        }
    }
};

auto StreamingImageEncoder::open(const std::filesystem::path& path,
                                 const std::string& format,
                                 int width, int height, int channels,
                                 int quality,
                                 const std::string& xmp,
                                 const EncoderOptions& opts)
    -> std::unique_ptr<StreamingImageEncoder> {
    if (width <= 0 || height <= 0) {
        return nullptr;
    }
    // Same normalization as Image::save: strip dots/space, lowercase.
    std::string normalized;
    normalized.reserve(format.size());
    for (char raw : format) {
        const unsigned char ch = static_cast<unsigned char>(raw);
        if (raw == '.' || raw == ' ' || raw == '\t' || raw == '\n' || raw == '\r' ||
            raw == '\v' || raw == '\f') {
            continue;
        }
        normalized += static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
    }
    Impl::Format fmt;
    if (normalized == "png") {
        fmt = Impl::Format::Png;
    } else if (normalized == "jpg" || normalized == "jpeg") {
        fmt = Impl::Format::Jpeg;
        if (channels != 1 && channels != 3) {
            return nullptr;  // same restriction as save_jpeg_to_memory
        }
    } else {
        return nullptr;  // WebP/AVIF/unknown: whole-frame path stays in charge
    }

    std::unique_ptr<StreamingImageEncoder> encoder(new StreamingImageEncoder());
    encoder->impl_ = std::make_unique<Impl>();
    Impl& impl = *encoder->impl_;
    impl.final_path = path;
    impl.format = fmt;
    impl.width = width;
    impl.height = height;
    impl.channels = channels;
    if (!impl.open_staged_file()) {
        return nullptr;
    }
    const bool started = fmt == Impl::Format::Png
        ? impl.start_png(quality, xmp, opts)
        : impl.start_jpeg(quality, xmp, opts);
    if (!started) {
        impl.cleanup();
        impl.discard_staged_file();
        return nullptr;
    }
    return encoder;
}

StreamingImageEncoder::~StreamingImageEncoder() {
    if (impl_ == nullptr) {
        return;
    }
    impl_->cleanup();
    if (!impl_->published) {
        impl_->discard_staged_file();
    }
}

void StreamingImageEncoder::write_rows(int y0, int rows, const uint8_t* data) noexcept {
    Impl& impl = *impl_;
    if (impl.poisoned || impl.finished || rows <= 0) {
        return;
    }
    if (data == nullptr) {
        impl.fail(3, "streaming encoder fed a null band");
        return;
    }
    if (y0 != impl.next_y) {
        impl.fail(3, std::string("streaming encoder fed out of order: expected y0=") +
                         std::to_string(impl.next_y) + ", got " + std::to_string(y0));
        return;
    }
    if (y0 + rows > impl.height) {
        impl.fail(3, "streaming encoder fed rows beyond the image height");
        return;
    }

    if (impl.format == Impl::Format::Png) {
        impl.write_png_rows(rows, data);
    } else {
        impl.write_jpeg_rows(rows, data);
    }
    if (!impl.poisoned) {
        impl.next_y = y0 + rows;
    }
}

auto StreamingImageEncoder::finish() -> expected<void, ImageError> {
    Impl* volatile impl = impl_.get();
    if (impl->finished) {
        return std::unexpected(ImageError{4, "streaming encoder finished twice"});
    }
    impl->finished = true;
    if (impl->poisoned) {
        impl->cleanup();
        impl->discard_staged_file();
        return std::unexpected(impl->error);
    }
    if (impl->next_y != impl->height) {
        impl->cleanup();
        impl->discard_staged_file();
        return std::unexpected(ImageError{3,
            "streaming encoder feed incomplete: covered " +
            std::to_string(impl->next_y) + " of " + std::to_string(impl->height) + " rows"});
    }

    if (impl->format == Impl::Format::Png) {
        if (setjmp(png_jmpbuf(impl->png))) {
            impl->cleanup();
            impl->discard_staged_file();
            return std::unexpected(ImageError{4, "Failed to finish PNG stream"});
        }
        png_write_end(impl->png, impl->info);
        impl->cleanup_png();
    } else {
        try {
            jpeg_finish_compress(&impl->cinfo);
        } catch (const std::exception& e) {
            impl->cleanup();
            impl->discard_staged_file();
            return std::unexpected(ImageError{21,
                std::string("JPEG encode failed: ") + e.what()});
        }
        impl->cleanup_jpeg();
    }

    const bool write_ok = impl->file != nullptr && !std::ferror(impl->file);
    if (impl->file != nullptr) {
        std::fclose(impl->file);
        impl->file = nullptr;
    }
    if (!write_ok) {
        impl->discard_staged_file();
        return std::unexpected(ImageError{4,
            "Failed to write file: " + impl->final_path.string()});
    }

    auto published = detail::publish_staged_file(impl->tmp_path, impl->final_path);
    if (!published.has_value()) {
        impl->discard_staged_file();
        return std::unexpected(published.error());
    }
    impl->published = true;
    return {};
}

} // namespace upix
