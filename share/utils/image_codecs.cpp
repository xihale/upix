#include "image_internal.hpp"
#include "logger.hpp"

#include <algorithm>
#include <array>
#include <atomic>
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
#include <jpeglib.h>
#include <webp/decode.h>
#include <webp/encode.h>
#include <webp/mux.h>
#include <libdeflate.h>
#include <zlib.h>
}

namespace upix::detail {

namespace {

// Wrap the encoded WebP into the extended (VP8X) container and attach
// the XMP payload as its "XMP " chunk. libwebpmux post-pass — the
// Picture/encode API cannot carry metadata. Returns false (encoded
// untouched) on mux errors; callers degrade to an unmarked file.
auto webp_attach_xmp(std::vector<uint8_t>& encoded, const std::string& xmp) -> bool {
    WebPMux* mux = WebPMuxNew();
    if (mux == nullptr) {
        return false;
    }
    const WebPData image{encoded.data(), encoded.size()};
    const WebPData chunk{
        reinterpret_cast<const uint8_t*>(xmp.data()), xmp.size()};
    bool ok = WebPMuxSetImage(mux, &image, 1) == WEBP_MUX_OK &&
              WebPMuxSetChunk(mux, "XMP ", &chunk, 1) == WEBP_MUX_OK;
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
                     int channels,
                     int y_begin,
                     int y_end) noexcept {
    switch (channels) {
        case 1: avg_filter_rows_ch<1>(src, prev_first, filtered, stride, y_begin, y_end); break;
        case 2: avg_filter_rows_ch<2>(src, prev_first, filtered, stride, y_begin, y_end); break;
        case 3: avg_filter_rows_ch<3>(src, prev_first, filtered, stride, y_begin, y_end); break;
        case 4: avg_filter_rows_ch<4>(src, prev_first, filtered, stride, y_begin, y_end); break;
        default: break;
    }
}

// Per-worker reusable zlib raw-DEFLATE state + scratch buffer for striped PNG
// compression: eliminates per-stripe deflateInit2/deflateEnd (~256 KiB alloc).
struct ZlibSlot {
    z_stream zs{};
    int level = -1;
    bool initialized = false;
    std::vector<uint8_t> filtered_scratch;

    ~ZlibSlot() {
        if (initialized) {
            deflateEnd(&zs);
        }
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
class PngWorkerPool {
public:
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
        return workers_.size();
    }

    void submit(void (*fn)(void*, ZlibSlot&) noexcept, void* ctx) noexcept {
        if (workers_.empty()) {
            std::lock_guard<std::mutex> lk(inline_mtx_);
            fn(ctx, inline_slot_);
            return;
        }
        std::lock_guard<std::mutex> lk(mtx_);
        if (stopping_) {
            std::lock_guard<std::mutex> ilk(inline_mtx_);
            fn(ctx, inline_slot_);
            return;
        }
        queue_.push_back(Task{fn, ctx});
        cv_.notify_one();
    }

    void dispatch_parallel_for(int height, void (*fn)(void*, int, int) noexcept, void* ctx) noexcept {
        if (workers_.empty() || height <= 1) {
            fn(ctx, 0, height);
            return;
        }
        const size_t n_workers = workers_.size();
        const int total_threads = static_cast<int>(n_workers) + 1;
        const int chunk_rows = std::max(8, height / (total_threads * 4));
        ParallelForJob job{fn, ctx, height, chunk_rows, {0}, {n_workers}, {}, {}};
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stopping_) {
                fn(ctx, 0, height);
                return;
            }
            for (size_t i = 0; i < n_workers; ++i) {
                queue_.push_back(Task{&ParallelForJob::worker_entry, &job});
            }
            cv_.notify_all();
        }
        job.run_slices();
        std::unique_lock<std::mutex> dlk(job.done_mtx);
        job.done_cv.wait(dlk, [&job] {
            return job.remaining_workers.load(std::memory_order_acquire) == 0;
        });
    }

private:
    PngWorkerPool() {
        const auto hw = std::thread::hardware_concurrency();
        const size_t total = hw > 1 ? std::min<size_t>(hw, 8u) : 1u;
        const size_t num_workers = total > 1 ? total - 1 : 0;
        workers_.reserve(num_workers);
        for (size_t i = 0; i < num_workers; ++i) {
            try {
                workers_.emplace_back([this](std::stop_token st) { worker_loop(st); });
            } catch (const std::system_error&) {
                break;
            }
        }
    }

    ~PngWorkerPool() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stopping_ = true;
            for (auto& w : workers_) {
                w.request_stop();
            }
            cv_.notify_all();
        }
        workers_.clear();
    }

    PngWorkerPool(const PngWorkerPool&) = delete;
    PngWorkerPool& operator=(const PngWorkerPool&) = delete;

    void worker_loop(std::stop_token st) noexcept {
        ZlibSlot zslot;
        while (true) {
            Task task;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, st, [this] { return !queue_.empty() || stopping_; });
                if (queue_.empty() && (stopping_ || st.stop_requested())) {
                    return;
                }
                if (queue_.empty()) {
                    continue;
                }
                task = queue_.front();
                queue_.pop_front();
            }
            task.fn(task.ctx, zslot);
        }
    }

    std::mutex mtx_;
    std::condition_variable_any cv_;
    std::deque<Task> queue_;
    bool stopping_ = false;
    std::mutex inline_mtx_;
    ZlibSlot inline_slot_;
    std::vector<std::jthread> workers_;  // Declared last: stopped & joined first.
};

auto write_png_chunk_to_file(std::FILE* f, const char type[4],
                             const uint8_t* p1, size_t n1,
                             const uint8_t* p2, size_t n2) noexcept -> bool {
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
    if (std::fwrite(hdr, 1, 8, f) != 8) {
        return false;
    }
    uint32_t crc = libdeflate_crc32(0, type, 4);
    if (n1 > 0) {
        if (std::fwrite(p1, 1, n1, f) != n1) {
            return false;
        }
        crc = libdeflate_crc32(crc, p1, n1);
    }
    if (n2 > 0) {
        if (std::fwrite(p2, 1, n2, f) != n2) {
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
    return std::fwrite(crc_be, 1, 4, f) == 4;
}

// Hand-rolled PNG writer for the images this codebase produces: 8-bit,
// 1-4 channels, non-interlaced (load strips 16-bit and expands palettes,
// so every in-memory Image qualifies). Fixed AVG row filter (matches the
// previous libpng configuration) + libdeflate zlib stream + libdeflate
// CRC32. Returns false only on invalid dimensions or compressor
// allocation/compress failure (OOM-class).
auto save_png_libdeflate(const Image& image, std::vector<uint8_t>& out, int level,
                         const std::string& xmp) -> bool {
    const int width = image.width();
    const int height = image.height();
    const int channels = image.channels();
    if (width <= 0 || height <= 0 || channels < 1 || channels > 4) {
        return false;
    }

    const size_t stride = static_cast<size_t>(width) * static_cast<size_t>(channels);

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
        int channels;
    } ctx{image.data(), filtered.get(), stride, channels};

    constexpr size_t parallel_threshold = 16u << 20;  // filter cost ~bandwidth-bound
    if (filtered_bytes >= parallel_threshold && height > 1) {
        PngWorkerPool::instance().dispatch_parallel_for(
            height,
            [](void* raw_ctx, int y_begin, int y_end) noexcept {
                const auto* c = static_cast<const FilterCtx*>(raw_ctx);
                avg_filter_rows(c->src, nullptr, c->filtered, c->stride, c->channels, y_begin, y_end);
            },
            &ctx);
    } else {
        avg_filter_rows(ctx.src, nullptr, ctx.filtered, ctx.stride, ctx.channels, 0, height);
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

    out.clear();
    out.reserve(compressed_size + 128);
    static constexpr uint8_t signature[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    out.insert(out.end(), signature, signature + 8);

    std::array<uint8_t, 13> ihdr{};
    put_be_u32(ihdr, 0, static_cast<uint32_t>(width));
    put_be_u32(ihdr, 4, static_cast<uint32_t>(height));
    ihdr[8] = 8;  // bit depth
    ihdr[9] = kPngColorTypeByChannels[channels];
    ihdr[10] = 0;  // compression: deflate
    ihdr[11] = 0;  // filter: adaptive (per-row bytes carry the actual type)
    ihdr[12] = 0;  // interlace: none
    write_png_chunk(out, "IHDR", ihdr);
    if (!xmp.empty()) {
        const auto itxt = build_png_xmp_itxt(xmp);
        write_png_chunk(out, "iTXt", itxt);
    }
    write_png_chunk(out, "IDAT", {compressed.get(), compressed_size});
    write_png_chunk(out, "IEND", {});
    return true;
}

// libjpeg's default error_exit calls exit() — on ANY thread that is fatal
// to the whole process (a corrupt remote submit would take the entire
// coordinator down mid-batch). Route hard errors through a C++ exception
// instead; unwinding stops at the try in load_jpeg below, whose guard
// releases the decompress state. libjpeg frames are plain C (nothing to
// clean up), so table-based unwinding crosses them safely.
struct JpegErrorHook {
    jpeg_error_mgr pub{};
    std::string message;
};
struct DecompressGuard {
    jpeg_decompress_struct* p;
    ~DecompressGuard() { jpeg_destroy_decompress(p); }
};
struct CompressGuard {
    jpeg_compress_struct* p;
    ~CompressGuard() { jpeg_destroy_compress(p); }
};

} // namespace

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

    std::filesystem::path final_path;
    std::filesystem::path tmp_path;
    int width = 0;
    int height = 0;
    int channels = 0;
    int level = 1;
    size_t stride = 0;
    int stripe_rows = 16;

    std::FILE* file = nullptr;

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
        if (!poisoned) {
            poisoned = true;
            error = ImageError{code, msg};
        }
    }

    void close_file() noexcept {
        if (file != nullptr) {
            std::fclose(file);
            file = nullptr;
        }
    }

    bool close_file_checked() noexcept {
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

    void discard_staged_file() noexcept {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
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
                impl->channels,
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
            const bool ok = write_png_chunk_to_file(
                file, "IDAT", p1, n1, slot_data.comp.data(), slot_data.comp.size());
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
                    fail_locked(4, "Failed to write file: " + final_path.string());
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
            ok = write_png_chunk_to_file(file, "IDAT", trailer, sizeof(trailer), nullptr, 0) &&
                 write_png_chunk_to_file(file, "IEND", nullptr, 0, nullptr, 0);
            if (!close_file_checked()) {
                ok = false;
            }
        }
        if (!ok) {
            std::lock_guard<std::mutex> lk(mtx);
            fail_locked(4, "Failed to write file: " + final_path.string());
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

auto StripedPngWriter::open(const std::filesystem::path& final_path,
                            int width, int height, int channels,
                            int level, const std::string& xmp)
    -> expected<std::unique_ptr<StripedPngWriter>, ImageError> {
    if (width <= 0 || height <= 0) {
        return std::unexpected(ImageError{3, "Invalid PNG dimensions"});
    }
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{3, "Unsupported channel count for PNG: " +
                                          std::to_string(channels)});
    }

    std::unique_ptr<StripedPngWriter> writer(new StripedPngWriter());
    writer->impl_ = std::make_unique<Impl>();
    Impl& impl = *writer->impl_;
    impl.final_path = final_path;
    impl.tmp_path = staging_path_for(final_path);
    impl.width = width;
    impl.height = height;
    impl.channels = channels;
    impl.level = level < 1 ? 1 : std::clamp(level, 1, 9);
    impl.stride = static_cast<size_t>(width) * static_cast<size_t>(channels);
    impl.stripe_rows = std::clamp(
        static_cast<int>((1024u * 1024u) / (impl.stride + 1u)), 16, 256);

    impl.file = std::fopen(impl.tmp_path.string().c_str(), "wb");
    if (impl.file == nullptr) {
        return std::unexpected(ImageError{3, "Cannot open file for writing: " +
                                          impl.tmp_path.string()});
    }
    std::setvbuf(impl.file, nullptr, _IOFBF, 256 * 1024);

    static constexpr uint8_t signature[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    bool header_ok = std::fwrite(signature, 1, 8, impl.file) == 8;
    if (header_ok) {
        std::array<uint8_t, 13> ihdr{};
        put_be_u32(ihdr, 0, static_cast<uint32_t>(width));
        put_be_u32(ihdr, 4, static_cast<uint32_t>(height));
        ihdr[8] = 8;
        ihdr[9] = kPngColorTypeByChannels[channels];
        ihdr[10] = 0;
        ihdr[11] = 0;
        ihdr[12] = 0;
        header_ok = write_png_chunk_to_file(
            impl.file, "IHDR", ihdr.data(), ihdr.size(), nullptr, 0);
    }
    if (header_ok && !xmp.empty()) {
        const auto itxt = build_png_xmp_itxt(xmp);
        header_ok = write_png_chunk_to_file(
            impl.file, "iTXt", itxt.data(), itxt.size(), nullptr, 0);
    }
    if (!header_ok) {
        impl.close_file();
        impl.discard_staged_file();
        return std::unexpected(ImageError{4, "Failed to write file: " + final_path.string()});
    }

    try {
        impl.writer_thread = std::jthread([&impl] { impl.writer_loop(); });
    } catch (const std::exception& e) {
        impl.close_file();
        impl.discard_staged_file();
        return std::unexpected(ImageError{5, std::string("Failed to start PNG writer thread: ") +
                                          e.what()});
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
    impl_->close_file();
    if (!impl_->published) {
        impl_->discard_staged_file();
    }
}

void StripedPngWriter::write_rows(int y0, int rows, const uint8_t* data) noexcept {
    if (!impl_ || rows <= 0) {
        return;
    }
    Impl& impl = *impl_;
    {
        std::lock_guard<std::mutex> lk(impl.mtx);
        if (impl.poisoned || impl.finished || impl.abort) {
            return;
        }
        if (data == nullptr) {
            impl.fail_locked(3, "streaming encoder fed a null band");
            impl.cv_write.notify_all();
            return;
        }
        if (y0 != impl.next_y) {
            impl.fail_locked(3, std::string("streaming encoder fed out of order: expected y0=") +
                                    std::to_string(impl.next_y) + ", got " + std::to_string(y0));
            impl.cv_write.notify_all();
            return;
        }
        if (y0 + rows > impl.height) {
            impl.fail_locked(3, "streaming encoder fed rows beyond the image height");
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
        std::memcpy(
            impl.accum_raw.data() + static_cast<size_t>(impl.accum_rows) * impl.stride,
            data + static_cast<size_t>(offset_rows) * impl.stride,
            static_cast<size_t>(take) * impl.stride);
        impl.accum_rows += take;
        offset_rows += take;
        if (impl.accum_rows == impl.stripe_rows) {
            impl.flush_accum_stripe();
        }
    }
}

auto StripedPngWriter::finish() -> expected<void, ImageError> {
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
    impl.close_file();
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

    auto published = publish_staged_file(impl.tmp_path, impl.final_path);
    if (!published.has_value()) {
        impl.discard_staged_file();
        return std::unexpected(published.error());
    }
    impl.published = true;
    return {};
}

auto png_libdeflate_level(int quality, const EncoderOptions& opts) -> int {
    const int zlib_level = png_zlib_level(quality, opts);
    return zlib_level == 0 ? 1 : std::clamp(zlib_level, 1, 9);
}

auto save_png_to_memory(const Image& image, int quality, const std::string& xmp,
                        const EncoderOptions& opts)
    -> expected<std::vector<uint8_t>, ImageError> {
    // libdeflate-backed writer for the 8-bit 1-4 channel images this
    // codebase produces (2.6x faster than libpng+zlib, ~8% smaller
    // files). Failures are compressor-alloc/zero-size-compress cases
    // (OOM-class); return the error instead of falling back.
    std::vector<uint8_t> encoded;
    if (!save_png_libdeflate(
            image, encoded, png_libdeflate_level(quality, opts), xmp)) {
        return std::unexpected(ImageError{20, "PNG encode failed (libdeflate)"});
    }
    return encoded;
}

// Streaming PNG writer for very large images (see
// kPngStreamingThresholdBytes): delegates to the same parallel striped
// writer as StreamingImageEncoder so both paths produce identical output
// with bounded O(stripes) RAM.
auto save_png_streaming(const Image& image, const std::filesystem::path& path, int level,
                        const std::string& xmp) -> expected<void, ImageError> {
    auto writer = StripedPngWriter::open(
        path, image.width(), image.height(), image.channels(), level, xmp);
    if (!writer.has_value()) {
        return std::unexpected(writer.error());
    }
    const size_t stride =
        static_cast<size_t>(image.width()) * static_cast<size_t>(image.channels());
    const int band_rows = std::clamp(
        static_cast<int>((1024u * 1024u) / (stride + 1u)), 16, 256);
    for (int y0 = 0; y0 < image.height(); y0 += band_rows) {
        const int rows = std::min(band_rows, image.height() - y0);
        (*writer)->write_rows(
            y0, rows, image.data() + static_cast<size_t>(y0) * stride);
    }
    return (*writer)->finish();
}

auto load_png(std::span<const uint8_t> buffer) -> expected<Image, ImageError> {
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

    if (bit_depth == 16) {
        png_set_strip_16(png);
    } else if (bit_depth < 8) {
        png_set_packing(png);
    }

    if (color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(png);
    }

    if (png_get_valid(png, info, PNG_INFO_tRNS)) {
        png_set_tRNS_to_alpha(png);
    }

    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }

    png_read_update_info(png, info);

    const int channels = png_get_channels(png, info);
    if (width <= 0 || height <= 0) {
        return std::unexpected(ImageError{5, "Invalid PNG dimensions"});
    }
    if (channels <= 0 || channels > 4) {
        return std::unexpected(ImageError{5, "Invalid channel count from PNG"});
    }

    // Assigning into the state constructs and destroys the temporary before
    // any longjmp can happen; the members themselves were constructed above
    // the setjmp, so a later longjmp cannot skip their release.
    try {
        state->image = Image(width, height, channels);
        state->rows.resize(static_cast<size_t>(height));
    } catch (const std::bad_alloc&) {
        return std::unexpected(ImageError{5, "Out of memory decoding PNG"});
    }
    if (!state->image.valid()) {
        return std::unexpected(ImageError{5, "Out of memory decoding PNG"});
    }

    const size_t stride = static_cast<size_t>(width) * static_cast<size_t>(channels);
    std::ranges::transform(std::views::iota(0, height), state->rows.begin(),
        [&](int y) { return state->image.data() + static_cast<size_t>(y) * stride; });
    
    png_read_image(png, state->rows.data());
    png_read_end(png, nullptr);
    
    return std::move(state->image);
}

auto save_jpeg_to_memory(const Image& image, int quality, const std::string& xmp,
                         const EncoderOptions& opts)
    -> expected<std::vector<uint8_t>, ImageError> {
    const int channels = image.channels();
    if (channels < 1 || channels > 4) {
        return std::unexpected(ImageError{15, "JPEG only supports 1 to 4 channels"});
    }

    const int out_channels = (channels == 1 || channels == 2) ? 1 : 3;
    const int width = image.width();
    const int height = image.height();
    const int clamped_quality = std::clamp(quality, 1, 100);

    jpeg_compress_struct cinfo{};
    JpegErrorHook hook{};
    unsigned char* out_buffer = nullptr;
    size_t out_size = 0;

    // Same exit()-default landmine as the decode side: an encoder
    // error must come back as ImageError, not kill the process.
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
    CompressGuard guard{&cinfo};
    jpeg_mem_dest(&cinfo, &out_buffer, &out_size);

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
    jpeg_set_quality(&cinfo, clamped_quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    if (!xmp.empty()) {
        // APP1 with the standard XMP namespace URI prefix.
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

    const size_t src_row_stride =
        static_cast<size_t>(width) * static_cast<size_t>(channels);
    const uint8_t* data = image.data();

    try {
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

auto load_jpeg(std::span<const uint8_t> buffer, int max_dim) -> expected<Image, ImageError> {
    jpeg_decompress_struct cinfo{};
    JpegErrorHook hook{};

    cinfo.err = &hook.pub;
    jpeg_std_error(&hook.pub);
    hook.pub.error_exit = [](j_common_ptr jerr_info) {
        auto* self = reinterpret_cast<JpegErrorHook*>(jerr_info->err);
        char buf[JMSG_LENGTH_MAX] = {};
        (*jerr_info->err->format_message)(jerr_info, buf);
        self->message = buf;
        throw std::runtime_error(buf);
    };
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

        return img;
    } catch (const std::exception& e) {
        const std::string detail =
            !hook.message.empty() ? hook.message : e.what();
        return std::unexpected(
            ImageError{6, "JPEG decode failed: " + detail});
    }
}

auto save_webp_to_memory(const Image& image, int quality, const std::string& xmp,
                         const EncoderOptions& opts)
    -> expected<std::vector<uint8_t>, ImageError> {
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
    cfg.thread_level = 1;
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
    if (!xmp.empty() && !webp_attach_xmp(encoded, xmp)) {
        LOG_WARNING("Image", "WebP XMP mux failed; writing without marker");
    }
    return encoded;
}

auto load_webp(std::span<const uint8_t> buffer) -> expected<Image, ImageError> {
    WebPBitstreamFeatures features{};
    if (WebPGetFeatures(buffer.data(), buffer.size(), &features) != VP8_STATUS_OK ||
        features.width <= 0 || features.height <= 0) {
        return std::unexpected(ImageError{7, "Invalid WebP header"});
    }

    const int width = features.width;
    const int height = features.height;
    const int channels = features.has_alpha ? 4 : 3;

    // Decoder config instead of the one-shot WebPDecodeRGB*: enables
    // multithreaded decode and decodes straight into the Image buffer
    // (the simple API forces an extra full-size copy).
    WebPDecoderConfig cfg;
    if (!WebPInitDecoderConfig(&cfg)) {
        return std::unexpected(ImageError{7, "WebP decoder init failed"});
    }
    cfg.options.use_threads = static_cast<int>(std::thread::hardware_concurrency());

    Image img(width, height, channels);
    cfg.output.colorspace = channels == 4 ? MODE_RGBA : MODE_RGB;
    cfg.output.is_external_memory = 1;
    cfg.output.u.RGBA.rgba = img.data();
    cfg.output.u.RGBA.stride = width * channels;
    cfg.output.u.RGBA.size =
        static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);

    if (WebPDecode(buffer.data(), buffer.size(), &cfg) != VP8_STATUS_OK) {
        return std::unexpected(ImageError{7, "WebP decode failed"});
    }
    return img;
}

} // namespace upix::detail
