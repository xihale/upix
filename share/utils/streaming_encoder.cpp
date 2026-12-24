#include "streaming_encoder.hpp"

#include <jpeglib.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "utils/image_internal.hpp"  // detail::StripedPngWriter / staging_path_for / publish_staged_file

namespace upix {

namespace {

// libjpeg's default error_exit calls exit() — route hard errors through an
// exception instead (same shape as the decode/encode hooks in image_codecs).
struct JpegErrorHook {
    jpeg_error_mgr pub{};
    std::string message;
};

} // namespace

struct StreamingImageEncoder::Impl {
    enum class Format { Png, Jpeg };
    static constexpr size_t kMaxQueuedBands = 2;

    struct QueuedBand {
        int rows = 0;
        std::vector<uint8_t> pixels;
    };

    std::filesystem::path final_path;
    std::filesystem::path tmp_path;
    Format format = Format::Png;
    int width = 0;
    int height = 0;
    int channels = 0;

    // Parallel striped PNG backend.
    std::unique_ptr<detail::StripedPngWriter> png_writer;

    std::mutex mutex;
    std::condition_variable cv_data;
    std::condition_variable cv_space;
    std::deque<QueuedBand> pending;
    std::vector<std::vector<uint8_t>> free_pool;
    size_t copying_count = 0;
    int next_y = 0;
    bool poisoned = false;
    bool finished = false;
    bool abort = false;
    bool published = false;
    ImageError error{0, ""};

    std::FILE* file = nullptr;

    // JPEG state (started == compressor created; finished == destroyed)
    jpeg_compress_struct cinfo{};
    JpegErrorHook hook{};
    bool jpeg_created = false;
    std::array<uint8_t, 3> jpeg_matte_rgb = {255, 255, 255};
    std::vector<uint8_t> jpeg_rgb_scratch;
    std::vector<JSAMPROW> jpeg_row_ptrs;

    // Declared last so it joins before mutexes/condvars are destroyed if
    // Impl is ever torn down directly.
    std::jthread writer;

    void fail_locked(int code, const std::string& message) {
        if (!poisoned) {
            poisoned = true;
            error = ImageError{code, message};
        }
    }

    void record_writer_error(int code, const std::string& message) {
        std::lock_guard<std::mutex> lk(mutex);
        fail_locked(code, message);
        cv_space.notify_all();
    }

    void cleanup_jpeg() {
        if (jpeg_created) {
            jpeg_destroy_compress(&cinfo);
            jpeg_created = false;
        }
    }

    bool close_file_checked() {
        if (file == nullptr) {
            return true;
        }
        bool ok = !std::ferror(file);
        if (std::fclose(file) != 0) {
            ok = false;
        }
        file = nullptr;
        return ok;
    }

    void cleanup() {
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
            fail_locked(3, "Cannot open staged file for writing: " + tmp_path.string());
            return false;
        }
        // Larger stdio buffer reduces small fwrite() syscalls from libjpeg.
        std::setvbuf(file, nullptr, _IOFBF, 256 * 1024);
        return true;
    }

    bool start_jpeg(int quality, const std::string& xmp, const EncoderOptions& opts,
                    const ImageMetadata& metadata) {
        if (channels != 1 && channels != 3 && channels != 4) {
            fail_locked(15, "JPEG only supports 1, 3, or 4 channels");
            return false;
        }
        const int out_channels = channels == 1 ? 1 : 3;
        jpeg_matte_rgb = opts.jpeg_matte_rgb;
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
            cinfo.input_components = out_channels;
            cinfo.in_color_space = out_channels == 1 ? JCS_GRAYSCALE : JCS_RGB;
            jpeg_set_defaults(&cinfo);
            // Same chroma subsampling factors as save_jpeg_to_memory
            // (420 default, 422/444 widen chroma).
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

            detail::write_jpeg_metadata_markers(&cinfo, xmp, metadata);
            return true;
        } catch (const std::exception& e) {
            fail_locked(21, std::string("JPEG encode failed: ") + e.what());
            return false;
        }
    }

    bool write_jpeg_rows_unlocked(int rows, const uint8_t* data) noexcept {
        try {
            jpeg_row_ptrs.resize(static_cast<size_t>(rows));
            if (channels == 4) {
                const size_t src_stride = static_cast<size_t>(width) * 4;
                const size_t dst_stride = static_cast<size_t>(width) * 3;
                jpeg_rgb_scratch.resize(static_cast<size_t>(rows) * dst_stride);
                for (int i = 0; i < rows; ++i) {
                    uint8_t* dst_row =
                        jpeg_rgb_scratch.data() + static_cast<size_t>(i) * dst_stride;
                    detail::composite_rgba_to_rgb_row(
                        data + static_cast<size_t>(i) * src_stride,
                        dst_row, width, jpeg_matte_rgb);
                    jpeg_row_ptrs[static_cast<size_t>(i)] = dst_row;
                }
            } else {
                const size_t stride =
                    static_cast<size_t>(width) * static_cast<size_t>(channels);
                for (int i = 0; i < rows; ++i) {
                    jpeg_row_ptrs[static_cast<size_t>(i)] =
                        const_cast<JSAMPROW>(data + static_cast<size_t>(i) * stride);
                }
            }
            JDIMENSION remaining = static_cast<JDIMENSION>(rows);
            while (remaining > 0) {
                remaining -= jpeg_write_scanlines(
                    &cinfo, jpeg_row_ptrs.data() + (static_cast<size_t>(rows) - remaining),
                    remaining);
            }
            return true;
        } catch (const std::exception& e) {
            record_writer_error(21, std::string("JPEG encode failed: ") + e.what());
            return false;
        } catch (...) {
            record_writer_error(21, "JPEG encode failed (unknown exception)");
            return false;
        }
    }

    bool finish_jpeg_unlocked() noexcept {
        try {
            jpeg_finish_compress(&cinfo);
            return true;
        } catch (const std::exception& e) {
            record_writer_error(21, std::string("JPEG encode failed: ") + e.what());
            return false;
        } catch (...) {
            record_writer_error(21, "JPEG encode failed (unknown exception)");
            return false;
        }
    }

    void writer_loop() noexcept {
        std::vector<uint8_t> recycle_buf;
        bool do_finish_stream = false;
        while (true) {
            QueuedBand band;
            {
                std::unique_lock<std::mutex> lk(mutex);
                if (!recycle_buf.empty()) {
                    if (free_pool.size() < kMaxQueuedBands + 1) {
                        free_pool.push_back(std::move(recycle_buf));
                    }
                    recycle_buf.clear();
                }
                if (pending.empty() && !poisoned && !abort &&
                    !(finished && copying_count == 0)) {
                    cv_space.notify_all();
                    cv_data.wait(lk, [this] {
                        return !pending.empty() || poisoned || abort ||
                               (finished && copying_count == 0);
                    });
                }
                if (poisoned || abort) {
                    cv_space.notify_all();
                    return;
                }
                if (!pending.empty()) {
                    band = std::move(pending.front());
                    pending.pop_front();
                    cv_space.notify_all();
                } else if (finished && copying_count == 0) {
                    do_finish_stream = (next_y == height);
                    break;
                } else {
                    continue;
                }
            }

            const bool ok = write_jpeg_rows_unlocked(band.rows, band.pixels.data());
            recycle_buf = std::move(band.pixels);
            if (!ok) {
                std::lock_guard<std::mutex> lk(mutex);
                cv_space.notify_all();
                return;
            }
        }

        if (do_finish_stream) {
            const bool ok = finish_jpeg_unlocked();
            cleanup_jpeg();
            const bool file_ok = close_file_checked();
            if (ok && !file_ok) {
                record_writer_error(4, "Failed to write file: " + final_path.string());
            }
        }
    }

    bool start_writer() {
        try {
            writer = std::jthread([this] { writer_loop(); });
            return true;
        } catch (const std::exception& e) {
            fail_locked(5, std::string("Failed to start streaming encoder thread: ") + e.what());
            return false;
        }
    }
};

auto StreamingImageEncoder::open(const std::filesystem::path& path,
                                 const std::string& format,
                                 int width, int height, int channels,
                                 int quality,
                                 const std::string& xmp,
                                 const EncoderOptions& opts,
                                 const ImageMetadata& metadata,
                                 int bit_depth)
    -> std::unique_ptr<StreamingImageEncoder> {
    if (width <= 0 || height <= 0 || (bit_depth != 8 && bit_depth != 16)) {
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
        if (bit_depth != 8 || (channels != 1 && channels != 3 && channels != 4)) {
            return nullptr;  // 16-bit or 2-channel GA falls back to whole-frame path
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
    if (fmt == Impl::Format::Png) {
        const int level = detail::png_libdeflate_level(quality, opts);
        auto writer = detail::StripedPngWriter::open(
            path, width, height, channels, level, xmp, metadata, bit_depth);
        if (!writer.has_value()) {
            return nullptr;
        }
        impl.png_writer = std::move(*writer);
        return encoder;
    }
    if (!impl.open_staged_file()) {
        return nullptr;
    }
    if (!impl.start_jpeg(quality, xmp, opts, metadata) || !impl.start_writer()) {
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
    if (impl_->format == Impl::Format::Png) {
        impl_->png_writer.reset();
        return;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        impl_->abort = true;
        impl_->cv_data.notify_all();
        impl_->cv_space.notify_all();
    }
    if (impl_->writer.joinable()) {
        impl_->writer.join();
    }
    impl_->cleanup();
    if (!impl_->published) {
        impl_->discard_staged_file();
    }
}

void StreamingImageEncoder::write_rows(int y0, int rows, const uint8_t* data) noexcept {
    if (!impl_ || rows <= 0) {
        return;
    }
    Impl& impl = *impl_;
    if (impl.format == Impl::Format::Png) {
        impl.png_writer->write_rows(y0, rows, data);
        return;
    }
    std::vector<uint8_t> buf;
    size_t byte_count = 0;
    {
        std::unique_lock<std::mutex> lk(impl.mutex);
        if (impl.poisoned || impl.finished || impl.abort) {
            return;
        }
        if (data == nullptr) {
            impl.fail_locked(3, "streaming encoder fed a null band");
            impl.cv_data.notify_all();
            return;
        }
        if (y0 != impl.next_y) {
            impl.fail_locked(3, std::string("streaming encoder fed out of order: expected y0=") +
                                    std::to_string(impl.next_y) + ", got " + std::to_string(y0));
            impl.cv_data.notify_all();
            return;
        }
        if (y0 + rows > impl.height) {
            impl.fail_locked(3, "streaming encoder fed rows beyond the image height");
            impl.cv_data.notify_all();
            return;
        }
        byte_count = static_cast<size_t>(rows) *
                     static_cast<size_t>(impl.width) *
                     static_cast<size_t>(impl.channels);
        impl.next_y = y0 + rows;

        impl.cv_space.wait(lk, [&impl] {
            return impl.poisoned || impl.abort || impl.finished ||
                   (impl.pending.size() + impl.copying_count < Impl::kMaxQueuedBands);
        });
        if (impl.poisoned || impl.abort || impl.finished) {
            return;
        }
        ++impl.copying_count;
        if (!impl.free_pool.empty()) {
            buf = std::move(impl.free_pool.back());
            impl.free_pool.pop_back();
        }
    }

    bool copy_ok = true;
    try {
        buf.resize(byte_count);
        std::memcpy(buf.data(), data, byte_count);
    } catch (...) {
        copy_ok = false;
    }

    {
        std::lock_guard<std::mutex> lk(impl.mutex);
        --impl.copying_count;
        if (!copy_ok) {
            impl.fail_locked(5, "Out of memory buffering streaming band");
        } else if (!impl.poisoned && !impl.abort && !impl.finished) {
            impl.pending.push_back(Impl::QueuedBand{rows, std::move(buf)});
        }
        impl.cv_data.notify_all();
    }
}

void StreamingImageEncoder::write_rows_u16(int y0, int rows, const uint16_t* data) noexcept {
    if (!impl_ || rows <= 0) {
        return;
    }
    Impl& impl = *impl_;
    if (impl.format == Impl::Format::Png && impl.png_writer) {
        impl.png_writer->write_rows_u16(y0, rows, data);
        return;
    }
    std::lock_guard<std::mutex> lk(impl.mutex);
    impl.fail_locked(3, "16-bit streaming output is only supported for PNG");
    impl.cv_data.notify_all();
}

auto StreamingImageEncoder::finish() -> expected<void, ImageError> {
    if (!impl_) {
        return std::unexpected(ImageError{4, "streaming encoder not initialized"});
    }
    Impl& impl = *impl_;
    if (impl.format == Impl::Format::Png) {
        return impl.png_writer->finish();
    }
    {
        std::lock_guard<std::mutex> lk(impl.mutex);
        if (impl.finished) {
            return std::unexpected(ImageError{4, "streaming encoder finished twice"});
        }
        impl.finished = true;
        impl.cv_data.notify_all();
    }
    if (impl.writer.joinable()) {
        impl.writer.join();
    }
    impl.cleanup();
    if (impl.poisoned) {
        impl.discard_staged_file();
        return std::unexpected(impl.error);
    }
    if (impl.next_y != impl.height) {
        impl.discard_staged_file();
        return std::unexpected(ImageError{3,
            "streaming encoder feed incomplete: covered " +
            std::to_string(impl.next_y) + " of " + std::to_string(impl.height) + " rows"});
    }

    auto published = detail::publish_staged_file(impl.tmp_path, impl.final_path);
    if (!published.has_value()) {
        impl.discard_staged_file();
        return std::unexpected(published.error());
    }
    impl.published = true;
    return {};
}

} // namespace upix
