#include "image_internal.hpp"
#include "animated_image.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <expected>

namespace upix::detail {

namespace {

inline auto read_le16(const uint8_t* p) -> uint16_t {
    return static_cast<uint16_t>(static_cast<unsigned>(p[0]) |
                                 (static_cast<unsigned>(p[1]) << 8));
}

inline void write_le16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

auto has_gif_signature(std::span<const uint8_t> data) -> bool {
    return data.size() >= 13 &&
           (std::memcmp(data.data(), "GIF87a", 6) == 0 ||
            std::memcmp(data.data(), "GIF89a", 6) == 0);
}

// Skip GIF sub-block chain starting at `pos`. Returns false if truncated.
auto skip_sub_blocks(std::span<const uint8_t> data, size_t& pos) -> bool {
    while (pos < data.size()) {
        const uint8_t len = data[pos++];
        if (len == 0) {
            return true;
        }
        if (static_cast<size_t>(len) > data.size() - pos) {
            return false;
        }
        pos += static_cast<size_t>(len);
    }
    return false;
}

struct GifGce {
    uint8_t disposal = 0;
    bool has_transparency = false;
    uint8_t transparent_index = 0;
    uint16_t delay_cs = 0;
};

// Decompress GIF LZW image sub-blocks starting at `pos` (right after
// min_code_size byte) into `out_indices` of size `expected_pixels`.
auto decode_lzw(std::span<const uint8_t> data, size_t& pos, uint8_t min_code_size, size_t expected_pixels,
                std::vector<uint8_t>& out_indices) -> std::expected<void, ImageError> {
    if (min_code_size < 2 || min_code_size > 11) {
        return std::unexpected(ImageError{7, "Invalid GIF LZW minimum code size"});
    }

    const uint16_t clear_code = static_cast<uint16_t>(1u << min_code_size);
    const uint16_t eoi_code = static_cast<uint16_t>(clear_code + 1u);
    constexpr uint16_t kMaxCodes = 4096u;
    constexpr uint16_t kNoCode = 0xFFFFu;

    std::array<uint16_t, kMaxCodes> prefix{};
    std::array<uint8_t, kMaxCodes> suffix{};
    std::array<uint8_t, kMaxCodes> stack{};

    for (uint16_t i = 0; i < clear_code; ++i) {
        prefix[i] = kNoCode;
        suffix[i] = static_cast<uint8_t>(i);
    }

    uint8_t code_size = static_cast<uint8_t>(min_code_size + 1u);
    uint16_t next_code = static_cast<uint16_t>(eoi_code + 1u);
    uint16_t prev_code = kNoCode;
    uint8_t first_char = 0;

    out_indices.clear();
    out_indices.reserve(expected_pixels);

    uint32_t bit_buf = 0;
    int bit_count = 0;
    size_t block_rem = 0;
    bool sub_blocks_done = false;

    auto read_code = [&](uint16_t& code_out) -> int {
        // Returns 1 on success, 0 on clean end-of-sub-blocks, -1 on truncation.
        while (bit_count < static_cast<int>(code_size)) {
            if (block_rem == 0) {
                if (sub_blocks_done) {
                    return 0;
                }
                if (pos >= data.size()) {
                    return -1;
                }
                const uint8_t len = data[pos++];
                if (len == 0) {
                    sub_blocks_done = true;
                    return 0;
                }
                if (static_cast<size_t>(len) > data.size() - pos) {
                    return -1;
                }
                block_rem = len;
            }
            bit_buf |= static_cast<uint32_t>(data[pos++]) << bit_count;
            bit_count += 8;
            --block_rem;
        }
        const uint32_t mask = (1u << code_size) - 1u;
        code_out = static_cast<uint16_t>(bit_buf & mask);
        bit_buf >>= code_size;
        bit_count -= static_cast<int>(code_size);
        return 1;
    };

    bool saw_eoi = false;
    while (true) {
        uint16_t code = 0;
        const int st = read_code(code);
        if (st < 0) {
            return std::unexpected(ImageError{7, "Truncated GIF LZW stream"});
        }
        if (st == 0) {
            break;
        }
        if (code == clear_code) {
            code_size = static_cast<uint8_t>(min_code_size + 1u);
            next_code = static_cast<uint16_t>(eoi_code + 1u);
            prev_code = kNoCode;
            continue;
        }
        if (code == eoi_code) {
            saw_eoi = true;
            break;
        }

        if (prev_code == kNoCode) {
            if (code >= clear_code) {
                return std::unexpected(ImageError{7, "Corrupt GIF LZW initial code"});
            }
            first_char = static_cast<uint8_t>(code);
            if (out_indices.size() < expected_pixels) {
                out_indices.push_back(first_char);
            }
            prev_code = code;
            continue;
        }

        uint16_t in_code = code;
        size_t stack_len = 0;

        if (code == next_code) {
            stack[stack_len++] = first_char;
            code = prev_code;
        } else if (code > next_code) {
            return std::unexpected(ImageError{7, "Corrupt GIF LZW code out of range"});
        }

        while (code >= clear_code) {
            if (code >= kMaxCodes || stack_len >= kMaxCodes) {
                return std::unexpected(ImageError{7, "Corrupt GIF LZW dictionary cycle"});
            }
            stack[stack_len++] = suffix[code];
            code = prefix[code];
        }
        if (stack_len >= kMaxCodes) {
            return std::unexpected(ImageError{7, "Corrupt GIF LZW stack overflow"});
        }
        first_char = suffix[code];
        stack[stack_len++] = first_char;

        while (stack_len > 0 && out_indices.size() < expected_pixels) {
            out_indices.push_back(stack[--stack_len]);
        }

        if (next_code < kMaxCodes) {
            prefix[next_code] = prev_code;
            suffix[next_code] = first_char;
            ++next_code;
            if (next_code == static_cast<uint16_t>(1u << code_size) && code_size < 12) {
                ++code_size;
            }
        }
        prev_code = in_code;
    }

    // Consume any remaining bytes in the current sub-block and trailing sub-blocks.
    if (!sub_blocks_done) {
        if (block_rem > data.size() - pos) {
            return std::unexpected(ImageError{7, "Truncated GIF LZW sub-block"});
        }
        pos += block_rem;
        if (!skip_sub_blocks(data, pos)) {
            return std::unexpected(ImageError{7, "Truncated GIF LZW block terminator"});
        }
    }

    if (!saw_eoi && out_indices.size() < expected_pixels) {
        return std::unexpected(ImageError{7, "Truncated GIF pixel data"});
    }
    if (out_indices.size() < expected_pixels) {
        out_indices.resize(expected_pixels, 0);
    }
    return {};
}

class GifAnimatedDecoder final : public AnimatedDecoder {
public:
    static auto create(std::span<const uint8_t> data,
                       uint64_t max_total_pixels) -> std::expected<std::unique_ptr<AnimatedDecoder>, ImageError> {
        if (!has_gif_signature(data)) {
            return std::unexpected(ImageError{7, "Invalid GIF header"});
        }

        const int w = static_cast<int>(read_le16(data.data() + 6));
        const int h = static_cast<int>(read_le16(data.data() + 8));
        if (w <= 0 || h <= 0 || w > kMaxImageDimension || h > kMaxImageDimension) {
            return std::unexpected(ImageError{7, "Invalid GIF dimensions"});
        }

        const uint8_t packed = data[10];
        const bool has_gct = (packed & 0x80u) != 0;
        const size_t gct_entries = has_gct ? (size_t{1} << ((packed & 0x07u) + 1u)) : 0u;
        const size_t gct_bytes = gct_entries * 3u;
        if (13u + gct_bytes > data.size()) {
            return std::unexpected(ImageError{7, "Truncated GIF global color table"});
        }

        const AnimationInfo info = probe_gif_animation(data);
        if (info.frame_count <= 0) {
            return std::unexpected(ImageError{7, "GIF contains no image frames"});
        }

        const uint64_t frame_pixels =
            static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        if (frame_pixels == 0 ||
            frame_pixels > std::numeric_limits<uint64_t>::max() /
                               static_cast<uint64_t>(info.frame_count)) {
            return std::unexpected(ImageError{7, "GIF pixel count overflow"});
        }
        const uint64_t total_pixels =
            frame_pixels * static_cast<uint64_t>(info.frame_count);
        const uint64_t budget =
            max_total_pixels > 0 ? max_total_pixels : max_animated_pixels_from_env();
        if (total_pixels > budget) {
            return std::unexpected(ImageError{
                7,
                "Animated GIF exceeds pixel budget (" + std::to_string(total_pixels) +
                    " > " + std::to_string(budget) + " pixels)"});
        }

        auto dec = std::unique_ptr<GifAnimatedDecoder>(new GifAnimatedDecoder());
        dec->bytes_.assign(data.begin(), data.end());
        dec->width_ = w;
        dec->height_ = h;
        dec->frame_count_ = info.frame_count;
        dec->loop_count_ = info.loop_count;
        dec->has_alpha_ = info.has_alpha;
        dec->pos_ = 13u;
        if (has_gct) {
            dec->gct_.assign(dec->bytes_.begin() + 13,
                             dec->bytes_.begin() + static_cast<std::ptrdiff_t>(13u + gct_bytes));
            dec->pos_ += gct_bytes;
        }
        dec->canvas_.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
        return dec;
    }

    auto width() const -> int override { return width_; }
    auto height() const -> int override { return height_; }
    auto frame_count() const -> int override { return frame_count_; }
    auto loop_count() const -> int override { return loop_count_; }
    auto has_alpha() const -> bool override { return has_alpha_; }
    auto metadata() const -> const ImageMetadata& override { return metadata_; }
    auto has_more_frames() const -> bool override { return decoded_frames_ < frame_count_; }

    auto next_frame() -> std::expected<AnimationFrame, ImageError> override {
        if (decoded_frames_ >= frame_count_) {
            return std::unexpected(ImageError{7, "No more GIF frames"});
        }

        GifGce gce{};
        const std::span<const uint8_t> data(bytes_);

        while (pos_ < data.size()) {
            const uint8_t block = data[pos_++];
            if (block == 0x3Bu) {
                break;  // Trailer
            }
            if (block == 0x21u) {
                // Extension block
                if (pos_ >= data.size()) {
                    return std::unexpected(ImageError{7, "Truncated GIF extension"});
                }
                const uint8_t label = data[pos_++];
                if (label == 0xF9u) {
                    // Graphic Control Extension
                    if (pos_ >= data.size()) {
                        return std::unexpected(ImageError{7, "Truncated GIF GCE"});
                    }
                    const uint8_t sub_len = data[pos_++];
                    if (sub_len == 4u && pos_ + 4u <= data.size()) {
                        const uint8_t gce_packed = data[pos_];
                        gce.disposal = static_cast<uint8_t>((gce_packed >> 2) & 0x07u);
                        gce.has_transparency = (gce_packed & 0x01u) != 0;
                        gce.delay_cs = read_le16(data.data() + pos_ + 1u);
                        gce.transparent_index = data[pos_ + 3u];
                        pos_ += 4u;
                    } else if (static_cast<size_t>(sub_len) <= data.size() - pos_) {
                        pos_ += sub_len;
                    } else {
                        return std::unexpected(ImageError{7, "Truncated GIF GCE payload"});
                    }
                    if (!skip_sub_blocks(data, pos_)) {
                        return std::unexpected(ImageError{7, "Truncated GIF GCE terminator"});
                    }
                } else {
                    if (!skip_sub_blocks(data, pos_)) {
                        return std::unexpected(ImageError{7, "Truncated GIF extension sub-blocks"});
                    }
                }
                continue;
            }
            if (block == 0x2Cu) {
                // Image Descriptor
                if (data.size() - pos_ < 9u) {
                    return std::unexpected(ImageError{7, "Truncated GIF image descriptor"});
                }
                const int left = static_cast<int>(read_le16(data.data() + pos_));
                const int top = static_cast<int>(read_le16(data.data() + pos_ + 2u));
                const int fw = static_cast<int>(read_le16(data.data() + pos_ + 4u));
                const int fh = static_cast<int>(read_le16(data.data() + pos_ + 6u));
                const uint8_t img_packed = data[pos_ + 8u];
                pos_ += 9u;

                if (fw <= 0 || fh <= 0) {
                    return std::unexpected(ImageError{7, "Invalid GIF frame dimensions"});
                }

                const bool has_lct = (img_packed & 0x80u) != 0;
                const bool interlaced = (img_packed & 0x40u) != 0;
                const uint8_t* palette = gct_.data();
                size_t palette_entries = gct_.size() / 3u;

                if (has_lct) {
                    const size_t lct_entries = size_t{1} << ((img_packed & 0x07u) + 1u);
                    const size_t lct_bytes = lct_entries * 3u;
                    if (lct_bytes > data.size() - pos_) {
                        return std::unexpected(ImageError{7, "Truncated GIF local color table"});
                    }
                    palette = data.data() + pos_;
                    palette_entries = lct_entries;
                    pos_ += lct_bytes;
                }

                if (palette == nullptr || palette_entries == 0) {
                    return std::unexpected(ImageError{7, "GIF frame missing color table"});
                }

                if (pos_ >= data.size()) {
                    return std::unexpected(ImageError{7, "Truncated GIF LZW minimum code size"});
                }
                const uint8_t min_code_size = data[pos_++];

                const size_t frame_pixels =
                    static_cast<size_t>(fw) * static_cast<size_t>(fh);
                auto lzw_res = decode_lzw(data, pos_, min_code_size, frame_pixels, indices_buf_);
                if (!lzw_res.has_value()) {
                    return std::unexpected(lzw_res.error());
                }

                if (gce.disposal == 3u) {
                    prev_canvas_ = canvas_;
                }

                // Composite sub-frame onto RGBA canvas.
                auto draw_row = [&](int src_y, int dst_y_rel) {
                    const int dst_y = top + dst_y_rel;
                    if (dst_y < 0 || dst_y >= height_) {
                        return;
                    }
                    const uint8_t* src_row =
                        indices_buf_.data() + static_cast<size_t>(src_y) * static_cast<size_t>(fw);
                    uint8_t* dst_row =
                        canvas_.data() + static_cast<size_t>(dst_y) * static_cast<size_t>(width_) * 4u;
                    for (int x = 0; x < fw; ++x) {
                        const int dst_x = left + x;
                        if (dst_x < 0 || dst_x >= width_) {
                            continue;
                        }
                        const uint8_t idx = src_row[x];
                        if (gce.has_transparency && idx == gce.transparent_index) {
                            continue;
                        }
                        uint8_t* px = dst_row + static_cast<size_t>(dst_x) * 4u;
                        if (static_cast<size_t>(idx) < palette_entries) {
                            const uint8_t* c = palette + static_cast<size_t>(idx) * 3u;
                            px[0] = c[0];
                            px[1] = c[1];
                            px[2] = c[2];
                            px[3] = 255u;
                        } else {
                            px[0] = 0u;
                            px[1] = 0u;
                            px[2] = 0u;
                            px[3] = 255u;
                        }
                    }
                };

                if (!interlaced) {
                    for (int y = 0; y < fh; ++y) {
                        draw_row(y, y);
                    }
                } else {
                    static constexpr std::array<int, 4> kPassStart = {0, 4, 2, 1};
                    static constexpr std::array<int, 4> kPassStep = {8, 8, 4, 2};
                    int src_y = 0;
                    for (size_t pass = 0; pass < 4; ++pass) {
                        for (int y = kPassStart[pass]; y < fh && src_y < fh;
                             y += kPassStep[pass], ++src_y) {
                            draw_row(src_y, y);
                        }
                    }
                }

                // Snapshot composited canvas into output Image.
                const int out_ch = has_alpha_ ? 4 : 3;
                Image out_img(width_, height_, out_ch);
                if (out_ch == 4) {
                    std::memcpy(out_img.data(), canvas_.data(), canvas_.size());
                } else {
                    const size_t n =
                        static_cast<size_t>(width_) * static_cast<size_t>(height_);
                    uint8_t* dst = out_img.data();
                    for (size_t i = 0; i < n; ++i) {
                        dst[i * 3u + 0u] = canvas_[i * 4u + 0u];
                        dst[i * 3u + 1u] = canvas_[i * 4u + 1u];
                        dst[i * 3u + 2u] = canvas_[i * 4u + 2u];
                    }
                }

                // Apply post-frame disposal for next frame.
                if (gce.disposal == 2u) {
                    const int x0 = std::max(0, left);
                    const int y0 = std::max(0, top);
                    const int x1 = std::min(width_, left + fw);
                    const int y1 = std::min(height_, top + fh);
                    for (int y = y0; y < y1; ++y) {
                        uint8_t* row =
                            canvas_.data() +
                            (static_cast<size_t>(y) * static_cast<size_t>(width_) +
                             static_cast<size_t>(x0)) * 4u;
                        if (x1 > x0) {
                            std::memset(row, 0, static_cast<size_t>(x1 - x0) * 4u);
                        }
                    }
                } else if (gce.disposal == 3u) {
                    canvas_ = prev_canvas_;
                }

                ++decoded_frames_;
                return AnimationFrame{std::move(out_img),
                                      static_cast<int>(gce.delay_cs) * 10};
            }
            if (block == 0x00u) {
                continue;  // Padding byte tolerated by common decoders
            }
            return std::unexpected(ImageError{7, "Unexpected GIF block introducer"});
        }

        return std::unexpected(ImageError{7, "Unexpected end of GIF stream"});
    }

private:
    GifAnimatedDecoder() = default;

    std::vector<uint8_t> bytes_;
    std::vector<uint8_t> gct_;
    std::vector<uint8_t> canvas_;
    std::vector<uint8_t> prev_canvas_;
    std::vector<uint8_t> indices_buf_;
    ImageMetadata metadata_;
    size_t pos_ = 0;
    int width_ = 0;
    int height_ = 0;
    int frame_count_ = 0;
    int loop_count_ = 0;
    int decoded_frames_ = 0;
    bool has_alpha_ = false;
};

// ── Median-cut palette quantizer + Floyd-Steinberg dithering + LZW encoder ───

struct HistEntry {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint32_t count;
};

struct ColorBox {
    size_t begin = 0;
    size_t end = 0;
    uint8_t r_min = 255, r_max = 0;
    uint8_t g_min = 255, g_max = 0;
    uint8_t b_min = 255, b_max = 0;
    uint64_t total_count = 0;

    void recompute(const std::vector<HistEntry>& entries) {
        r_min = g_min = b_min = 255;
        r_max = g_max = b_max = 0;
        total_count = 0;
        for (size_t i = begin; i < end; ++i) {
            const auto& e = entries[i];
            r_min = std::min(r_min, e.r);
            r_max = std::max(r_max, e.r);
            g_min = std::min(g_min, e.g);
            g_max = std::max(g_max, e.g);
            b_min = std::min(b_min, e.b);
            b_max = std::max(b_max, e.b);
            total_count += e.count;
        }
    }

    auto max_range() const -> int {
        return std::max({static_cast<int>(r_max) - static_cast<int>(r_min),
                         static_cast<int>(g_max) - static_cast<int>(g_min),
                         static_cast<int>(b_max) - static_cast<int>(b_min)});
    }
};

inline auto rgb555_key(uint8_t r, uint8_t g, uint8_t b) -> size_t {
    return (static_cast<size_t>(r >> 3) << 10) |
           (static_cast<size_t>(g >> 3) << 5) |
           static_cast<size_t>(b >> 3);
}

void build_median_cut_palette(const Image& frame,
                              std::array<uint8_t, 256 * 3>& palette,
                              int& palette_size,
                              bool& has_transparency) {
    palette.fill(0);
    has_transparency = false;

    const int w = frame.width();
    const int h = frame.height();
    const int ch = frame.channels();
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    const uint8_t* src = frame.data();

    // 5-5-5 histogram accumulating exact RGB sums per bucket for accurate centroids.
    std::vector<uint32_t> counts(32768u, 0u);
    std::vector<uint64_t> sum_r(32768u, 0u);
    std::vector<uint64_t> sum_g(32768u, 0u);
    std::vector<uint64_t> sum_b(32768u, 0u);

    for (size_t i = 0; i < n; ++i) {
        uint8_t r = 0, g = 0, b = 0, a = 255;
        const uint8_t* p = src + i * static_cast<size_t>(ch);
        if (ch == 4) {
            r = p[0]; g = p[1]; b = p[2]; a = p[3];
        } else if (ch == 3) {
            r = p[0]; g = p[1]; b = p[2];
        } else if (ch == 2) {
            r = g = b = p[0]; a = p[1];
        } else {
            r = g = b = p[0];
        }
        if (a < 128u) {
            has_transparency = true;
            continue;
        }
        const size_t k = rgb555_key(r, g, b);
        counts[k] += 1u;
        sum_r[k] += r;
        sum_g[k] += g;
        sum_b[k] += b;
    }

    std::vector<HistEntry> entries;
    entries.reserve(4096);
    for (size_t k = 0; k < 32768u; ++k) {
        if (counts[k] > 0) {
            const uint32_t c = counts[k];
            entries.push_back(HistEntry{
                static_cast<uint8_t>((sum_r[k] + c / 2u) / c),
                static_cast<uint8_t>((sum_g[k] + c / 2u) / c),
                static_cast<uint8_t>((sum_b[k] + c / 2u) / c),
                c,
            });
        }
    }

    const int max_colors = has_transparency ? 255 : 256;
    if (entries.empty()) {
        palette_size = 1;
        return;
    }

    if (entries.size() <= static_cast<size_t>(max_colors)) {
        palette_size = static_cast<int>(entries.size());
        for (size_t i = 0; i < entries.size(); ++i) {
            palette[i * 3u + 0u] = entries[i].r;
            palette[i * 3u + 1u] = entries[i].g;
            palette[i * 3u + 2u] = entries[i].b;
        }
        return;
    }

    std::vector<ColorBox> boxes;
    boxes.reserve(static_cast<size_t>(max_colors));
    ColorBox root;
    root.begin = 0;
    root.end = entries.size();
    root.recompute(entries);
    boxes.push_back(root);

    while (boxes.size() < static_cast<size_t>(max_colors)) {
        size_t best_idx = boxes.size();
        uint64_t best_score = 0;
        for (size_t i = 0; i < boxes.size(); ++i) {
            if (boxes[i].end - boxes[i].begin < 2u) {
                continue;
            }
            const int range = boxes[i].max_range();
            if (range <= 0) {
                continue;
            }
            const uint64_t score = static_cast<uint64_t>(range) * boxes[i].total_count;
            if (score > best_score) {
                best_score = score;
                best_idx = i;
            }
        }
        if (best_idx == boxes.size()) {
            break;
        }

        ColorBox box = boxes[best_idx];
        const int r_span = static_cast<int>(box.r_max) - static_cast<int>(box.r_min);
        const int g_span = static_cast<int>(box.g_max) - static_cast<int>(box.g_min);
        const int b_span = static_cast<int>(box.b_max) - static_cast<int>(box.b_min);

        auto begin_it = entries.begin() + static_cast<std::ptrdiff_t>(box.begin);
        auto end_it = entries.begin() + static_cast<std::ptrdiff_t>(box.end);
        if (g_span >= r_span && g_span >= b_span) {
            std::sort(begin_it, end_it, [](const HistEntry& a, const HistEntry& b) {
                return a.g < b.g;
            });
        } else if (r_span >= b_span) {
            std::sort(begin_it, end_it, [](const HistEntry& a, const HistEntry& b) {
                return a.r < b.r;
            });
        } else {
            std::sort(begin_it, end_it, [](const HistEntry& a, const HistEntry& b) {
                return a.b < b.b;
            });
        }

        const uint64_t half = box.total_count / 2u;
        uint64_t acc = 0;
        size_t mid = box.begin + 1u;
        for (size_t i = box.begin; i + 1u < box.end; ++i) {
            acc += entries[i].count;
            if (acc >= half) {
                mid = i + 1u;
                break;
            }
        }

        ColorBox left;
        left.begin = box.begin;
        left.end = mid;
        left.recompute(entries);

        ColorBox right;
        right.begin = mid;
        right.end = box.end;
        right.recompute(entries);

        boxes[best_idx] = left;
        boxes.push_back(right);
    }

    palette_size = static_cast<int>(boxes.size());
    for (size_t i = 0; i < boxes.size(); ++i) {
        uint64_t wr = 0, wg = 0, wb = 0, wsum = 0;
        for (size_t j = boxes[i].begin; j < boxes[i].end; ++j) {
            wr += static_cast<uint64_t>(entries[j].r) * entries[j].count;
            wg += static_cast<uint64_t>(entries[j].g) * entries[j].count;
            wb += static_cast<uint64_t>(entries[j].b) * entries[j].count;
            wsum += entries[j].count;
        }
        if (wsum > 0) {
            palette[i * 3u + 0u] = static_cast<uint8_t>((wr + wsum / 2u) / wsum);
            palette[i * 3u + 1u] = static_cast<uint8_t>((wg + wsum / 2u) / wsum);
            palette[i * 3u + 2u] = static_cast<uint8_t>((wb + wsum / 2u) / wsum);
        }
    }
}

void map_pixels_dithered(const Image& frame,
                         const std::array<uint8_t, 256 * 3>& palette,
                         int palette_size,
                         bool has_transparency,
                         std::vector<uint8_t>& indices) {
    const int w = frame.width();
    const int h = frame.height();
    const int ch = frame.channels();
    const uint8_t* src = frame.data();
    indices.resize(static_cast<size_t>(w) * static_cast<size_t>(h));

    // Lazy RGB555 -> palette index cache.
    std::vector<int16_t> lut(32768u, -1);
    auto nearest_index = [&](uint8_t r, uint8_t g, uint8_t b) -> uint8_t {
        const size_t key = rgb555_key(r, g, b);
        if (lut[key] >= 0) {
            return static_cast<uint8_t>(lut[key]);
        }
        int best = 0;
        int best_dist = std::numeric_limits<int>::max();
        for (int i = 0; i < palette_size; ++i) {
            const int dr = static_cast<int>(r) - static_cast<int>(palette[static_cast<size_t>(i) * 3u + 0u]);
            const int dg = static_cast<int>(g) - static_cast<int>(palette[static_cast<size_t>(i) * 3u + 1u]);
            const int db = static_cast<int>(b) - static_cast<int>(palette[static_cast<size_t>(i) * 3u + 2u]);
            const int dist = dr * dr * 2 + dg * dg * 4 + db * db;
            if (dist < best_dist) {
                best_dist = dist;
                best = i;
                if (dist == 0) {
                    break;
                }
            }
        }
        lut[key] = static_cast<int16_t>(best);
        return static_cast<uint8_t>(best);
    };

    // Two-row signed error buffers (scaled by 16 for exact Floyd-Steinberg integer math).
    std::vector<int> err_cur(static_cast<size_t>(w + 2) * 3u, 0);
    std::vector<int> err_nxt(static_cast<size_t>(w + 2) * 3u, 0);

    for (int y = 0; y < h; ++y) {
        std::fill(err_nxt.begin(), err_nxt.end(), 0);
        for (int x = 0; x < w; ++x) {
            const size_t px_idx = static_cast<size_t>(y) * static_cast<size_t>(w) +
                                  static_cast<size_t>(x);
            const uint8_t* p = src + px_idx * static_cast<size_t>(ch);
            uint8_t r = 0, g = 0, b = 0, a = 255;
            if (ch == 4) {
                r = p[0]; g = p[1]; b = p[2]; a = p[3];
            } else if (ch == 3) {
                r = p[0]; g = p[1]; b = p[2];
            } else if (ch == 2) {
                r = g = b = p[0]; a = p[1];
            } else {
                r = g = b = p[0];
            }

            if (has_transparency && a < 128u) {
                indices[px_idx] = 255u;
                continue;
            }

            const size_t ex = static_cast<size_t>(x + 1) * 3u;
            const int tr = std::clamp(static_cast<int>(r) + (err_cur[ex + 0u] >> 4), 0, 255);
            const int tg = std::clamp(static_cast<int>(g) + (err_cur[ex + 1u] >> 4), 0, 255);
            const int tb = std::clamp(static_cast<int>(b) + (err_cur[ex + 2u] >> 4), 0, 255);

            const uint8_t pal_idx = nearest_index(static_cast<uint8_t>(tr),
                                                  static_cast<uint8_t>(tg),
                                                  static_cast<uint8_t>(tb));
            indices[px_idx] = pal_idx;

            const int er = tr - static_cast<int>(palette[static_cast<size_t>(pal_idx) * 3u + 0u]);
            const int eg = tg - static_cast<int>(palette[static_cast<size_t>(pal_idx) * 3u + 1u]);
            const int eb = tb - static_cast<int>(palette[static_cast<size_t>(pal_idx) * 3u + 2u]);

            // Floyd-Steinberg weights: right=7/16, bottom-left=3/16, bottom=5/16, bottom-right=1/16.
            err_cur[ex + 3u] += er * 7;
            err_cur[ex + 4u] += eg * 7;
            err_cur[ex + 5u] += eb * 7;

            err_nxt[ex - 3u] += er * 3;
            err_nxt[ex - 2u] += eg * 3;
            err_nxt[ex - 1u] += eb * 3;

            err_nxt[ex + 0u] += er * 5;
            err_nxt[ex + 1u] += eg * 5;
            err_nxt[ex + 2u] += eb * 5;

            err_nxt[ex + 3u] += er;
            err_nxt[ex + 4u] += eg;
            err_nxt[ex + 5u] += eb;
        }
        std::swap(err_cur, err_nxt);
    }
}

void write_lzw_image_data(std::vector<uint8_t>& out,
                          const std::vector<uint8_t>& indices) {
    constexpr uint8_t kMinCodeSize = 8u;
    constexpr uint16_t kClearCode = 256u;
    constexpr uint16_t kEoiCode = 257u;
    constexpr uint16_t kMaxCode = 4096u;
    constexpr size_t kHashSize = 8192u;  // Power of two, load factor <= 0.5
    constexpr size_t kHashMask = kHashSize - 1u;

    out.push_back(kMinCodeSize);

    std::array<uint8_t, 255> sub_block{};
    size_t sub_len = 0;
    uint32_t bit_buf = 0;
    int bit_count = 0;

    auto flush_sub_block = [&]() {
        if (sub_len > 0) {
            out.push_back(static_cast<uint8_t>(sub_len));
            out.insert(out.end(), sub_block.begin(),
                       sub_block.begin() + static_cast<std::ptrdiff_t>(sub_len));
            sub_len = 0;
        }
    };

    auto emit_code = [&](uint16_t code, int code_size) {
        bit_buf |= static_cast<uint32_t>(code) << bit_count;
        bit_count += code_size;
        while (bit_count >= 8) {
            sub_block[sub_len++] = static_cast<uint8_t>(bit_buf & 0xFFu);
            bit_buf >>= 8;
            bit_count -= 8;
            if (sub_len == 255u) {
                flush_sub_block();
            }
        }
    };

    std::vector<uint32_t> table_keys(kHashSize, 0u);
    std::vector<uint16_t> table_vals(kHashSize, 0u);
    std::vector<uint32_t> table_gen(kHashSize, 0u);
    uint32_t gen = 1u;

    auto reset_table = [&]() {
        ++gen;
        if (gen == 0u) {
            std::fill(table_gen.begin(), table_gen.end(), 0u);
            gen = 1u;
        }
    };

    int code_size = 9;
    uint16_t next_code = kEoiCode + 1u;
    emit_code(kClearCode, code_size);

    if (!indices.empty()) {
        uint16_t prefix = indices[0];
        for (size_t i = 1; i < indices.size(); ++i) {
            const uint8_t k = indices[i];
            const uint32_t key = (static_cast<uint32_t>(prefix) << 8) | static_cast<uint32_t>(k);
            size_t slot = ((key * 2654435761u) >> 19) & kHashMask;
            bool found = false;
            while (table_gen[slot] == gen) {
                if (table_keys[slot] == key) {
                    prefix = table_vals[slot];
                    found = true;
                    break;
                }
                slot = (slot + 1u) & kHashMask;
            }
            if (found) {
                continue;
            }

            emit_code(prefix, code_size);

            if (next_code < kMaxCode) {
                table_gen[slot] = gen;
                table_keys[slot] = key;
                table_vals[slot] = next_code;
                if (next_code == static_cast<uint16_t>(1u << code_size) && code_size < 12) {
                    ++code_size;
                }
                ++next_code;
            } else {
                emit_code(kClearCode, code_size);
                reset_table();
                code_size = 9;
                next_code = kEoiCode + 1u;
            }
            prefix = k;
        }
        emit_code(prefix, code_size);
    }

    emit_code(kEoiCode, code_size);
    if (bit_count > 0) {
        sub_block[sub_len++] = static_cast<uint8_t>(bit_buf & 0xFFu);
    }
    flush_sub_block();
    out.push_back(0x00u);  // Block terminator
}

class GifAnimatedEncoder final : public AnimatedEncoder {
public:
    static auto create(int width, int height, int loop_count, const std::string& xmp,
                       bool write_netscape_loop) -> std::expected<std::unique_ptr<AnimatedEncoder>, ImageError> {
        if (width <= 0 || height <= 0 || width > 65535 || height > 65535) {
            return std::unexpected(ImageError{
                18, "GIF dimensions must be within 1..65535"});
        }
        auto enc = std::unique_ptr<GifAnimatedEncoder>(new GifAnimatedEncoder());
        enc->width_ = width;
        enc->height_ = height;

        // GIF89a header + Logical Screen Descriptor (no GCT; per-frame LCT used).
        const char sig[] = "GIF89a";
        enc->out_.insert(enc->out_.end(), sig, sig + 6);
        write_le16(enc->out_, static_cast<uint16_t>(width));
        write_le16(enc->out_, static_cast<uint16_t>(height));
        enc->out_.push_back(0x70u);  // No GCT, 8-bit color resolution
        enc->out_.push_back(0x00u);  // Background color index
        enc->out_.push_back(0x00u);  // Pixel aspect ratio

        if (write_netscape_loop) {
            const uint16_t clamped_loops =
                static_cast<uint16_t>(std::clamp(loop_count, 0, 65535));
            const uint8_t netscape_ext[] = {
                0x21u, 0xFFu, 0x0Bu,
                'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0',
                0x03u, 0x01u,
                static_cast<uint8_t>(clamped_loops & 0xFFu),
                static_cast<uint8_t>((clamped_loops >> 8) & 0xFFu),
                0x00u
            };
            enc->out_.insert(enc->out_.end(), std::begin(netscape_ext), std::end(netscape_ext));
        }

        if (!xmp.empty()) {
            enc->out_.push_back(0x21u);  // Extension introducer
            enc->out_.push_back(0xFEu);  // Comment Extension
            size_t offset = 0;
            while (offset < xmp.size()) {
                const size_t chunk = std::min<size_t>(255u, xmp.size() - offset);
                enc->out_.push_back(static_cast<uint8_t>(chunk));
                enc->out_.insert(enc->out_.end(),
                                 xmp.begin() + static_cast<std::ptrdiff_t>(offset),
                                 xmp.begin() + static_cast<std::ptrdiff_t>(offset + chunk));
                offset += chunk;
            }
            enc->out_.push_back(0x00u);
        }

        return enc;
    }

    auto add_frame(const Image& frame, int delay_ms) -> std::expected<void, ImageError> override {
        if (finished_) {
            return std::unexpected(ImageError{19, "GIF encoder already finished"});
        }
        if (!frame.valid() || frame.width() != width_ || frame.height() != height_) {
            return std::unexpected(ImageError{18, "GIF frame dimensions mismatch"});
        }
        if (frame.channels() < 1 || frame.channels() > 4) {
            return std::unexpected(ImageError{18, "GIF frame unsupported channel count"});
        }

        std::array<uint8_t, 256 * 3> palette{};
        int palette_size = 0;
        bool has_transparency = false;
        build_median_cut_palette(frame, palette, palette_size, has_transparency);

        map_pixels_dithered(frame, palette, palette_size, has_transparency, indices_buf_);

        // Graphic Control Extension
        const uint8_t disposal = has_transparency ? 2u : 1u;
        const uint8_t gce_packed = static_cast<uint8_t>(
            (static_cast<unsigned>(disposal) << 2u) | (has_transparency ? 1u : 0u));
        const uint16_t delay_cs = static_cast<uint16_t>(
            std::clamp((delay_ms + 5) / 10, 0, 65535));
        out_.push_back(0x21u);
        out_.push_back(0xF9u);
        out_.push_back(0x04u);
        out_.push_back(gce_packed);
        write_le16(out_, delay_cs);
        out_.push_back(255u);  // Transparent color index (ignored if flag == 0)
        out_.push_back(0x00u);

        // Image Descriptor (full canvas, 256-entry LCT)
        out_.push_back(0x2Cu);
        write_le16(out_, 0u);
        write_le16(out_, 0u);
        write_le16(out_, static_cast<uint16_t>(width_));
        write_le16(out_, static_cast<uint16_t>(height_));
        out_.push_back(0x87u);  // LCT flag=1, interlace=0, size=7 (256 entries)

        // Local Color Table (256 * 3 bytes)
        out_.insert(out_.end(), palette.begin(), palette.end());

        // LZW compressed image data
        write_lzw_image_data(out_, indices_buf_);
        ++frame_count_;
        return {};
    }

    auto finish() -> std::expected<std::vector<uint8_t>, ImageError> override {
        if (finished_) {
            return std::unexpected(ImageError{19, "GIF encoder already finished"});
        }
        if (frame_count_ <= 0) {
            return std::unexpected(ImageError{19, "GIF encoder received no frames"});
        }
        finished_ = true;
        out_.push_back(0x3Bu);  // GIF trailer
        return std::move(out_);
    }

private:
    GifAnimatedEncoder() = default;

    std::vector<uint8_t> out_;
    std::vector<uint8_t> indices_buf_;
    int width_ = 0;
    int height_ = 0;
    int frame_count_ = 0;
    bool finished_ = false;
};

} // namespace

auto probe_gif_animation(std::span<const uint8_t> data) -> AnimationInfo {
    AnimationInfo info;
    if (!has_gif_signature(data)) {
        return info;
    }

    const int w = static_cast<int>(read_le16(data.data() + 6));
    const int h = static_cast<int>(read_le16(data.data() + 8));
    if (w <= 0 || h <= 0) {
        return info;
    }

    size_t pos = 13u;
    const uint8_t packed = data[10];
    if ((packed & 0x80u) != 0) {
        const size_t gct_bytes = (size_t{1} << ((packed & 0x07u) + 1u)) * 3u;
        if (gct_bytes > data.size() - pos) {
            return info;
        }
        pos += gct_bytes;
    }

    int frames = 0;
    bool has_alpha = false;
    bool has_netscape_loop = false;
    int netscape_loops = 0;

    while (pos < data.size()) {
        const uint8_t block = data[pos++];
        if (block == 0x3Bu) {
            break;
        }
        if (block == 0x21u) {
            if (pos >= data.size()) {
                break;
            }
            const uint8_t label = data[pos++];
            if (label == 0xF9u) {
                if (pos < data.size() && data[pos] == 4u && pos + 5u <= data.size()) {
                    if ((data[pos + 1u] & 0x01u) != 0) {
                        has_alpha = true;
                    }
                }
                if (!skip_sub_blocks(data, pos)) {
                    break;
                }
            } else if (label == 0xFFu) {
                if (pos < data.size()) {
                    const uint8_t app_len = data[pos++];
                    if (static_cast<size_t>(app_len) > data.size() - pos) {
                        break;
                    }
                    const bool is_netscape =
                        app_len == 11u &&
                        (std::memcmp(data.data() + pos, "NETSCAPE2.0", 11) == 0 ||
                         std::memcmp(data.data() + pos, "ANIMEXTS1.0", 11) == 0);
                    pos += app_len;
                    if (is_netscape && pos < data.size()) {
                        const uint8_t sub_len = data[pos++];
                        if (static_cast<size_t>(sub_len) > data.size() - pos) {
                            break;
                        }
                        if (sub_len >= 3u && data[pos] == 0x01u) {
                            netscape_loops = static_cast<int>(read_le16(data.data() + pos + 1u));
                            has_netscape_loop = true;
                        }
                        pos += sub_len;
                    }
                    if (!skip_sub_blocks(data, pos)) {
                        break;
                    }
                }
            } else {
                if (!skip_sub_blocks(data, pos)) {
                    break;
                }
            }
        } else if (block == 0x2Cu) {
            if (data.size() - pos < 9u) {
                break;
            }
            const uint8_t img_packed = data[pos + 8u];
            pos += 9u;
            if ((img_packed & 0x80u) != 0) {
                const size_t lct_bytes = (size_t{1} << ((img_packed & 0x07u) + 1u)) * 3u;
                if (lct_bytes > data.size() - pos) {
                    break;
                }
                pos += lct_bytes;
            }
            if (pos >= data.size()) {
                break;
            }
            ++pos;  // LZW minimum code size
            if (!skip_sub_blocks(data, pos)) {
                break;
            }
            ++frames;
        } else if (block == 0x00u) {
            continue;
        } else {
            break;
        }
    }

    info.width = w;
    info.height = h;
    info.frame_count = frames;
    info.is_animated = frames > 1;
    info.has_alpha = has_alpha;
    info.loop_count = has_netscape_loop ? netscape_loops : (frames > 1 ? 1 : 0);
    return info;
}

auto open_gif_decoder(std::span<const uint8_t> data,
                      uint64_t max_total_pixels) -> std::expected<std::unique_ptr<AnimatedDecoder>, ImageError> {
    return GifAnimatedDecoder::create(data, max_total_pixels);
}

auto open_gif_encoder(int width, int height, int loop_count, const std::string& xmp,
                      bool write_netscape_loop) -> std::expected<std::unique_ptr<AnimatedEncoder>, ImageError> {
    return GifAnimatedEncoder::create(width, height, loop_count, xmp, write_netscape_loop);
}

auto load_gif(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError> {
    auto dec = GifAnimatedDecoder::create(buffer, 0);
    if (!dec.has_value()) {
        return std::unexpected(dec.error());
    }
    auto frame = (*dec)->next_frame();
    if (!frame.has_value()) {
        return std::unexpected(frame.error());
    }
    return std::move(frame->image);
}

auto save_gif_to_memory(const Image& image, const std::string& xmp) -> std::expected<std::vector<uint8_t>, ImageError> {
    auto enc = GifAnimatedEncoder::create(image.width(), image.height(), 0, xmp,
                                          /*write_netscape_loop=*/false);
    if (!enc.has_value()) {
        return std::unexpected(enc.error());
    }
    auto add_res = (*enc)->add_frame(image, 0);
    if (!add_res.has_value()) {
        return std::unexpected(add_res.error());
    }
    return (*enc)->finish();
}

} // namespace upix::detail
