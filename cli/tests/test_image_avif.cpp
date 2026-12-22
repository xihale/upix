// AVIF container sniff + optional system-libavif round-trip.
// Built as `test_image_avif`. The round-trip is skipped when libavif is absent.
#include "utils/image.hpp"
#include "utils/image_avif.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <print>
#include <vector>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

static auto make_ispe_stub(uint32_t width, uint32_t height) -> std::vector<uint8_t> {
    auto be = [](uint32_t value) -> std::vector<uint8_t> {
        return {
            static_cast<uint8_t>(value >> 24),
            static_cast<uint8_t>(value >> 16),
            static_cast<uint8_t>(value >> 8),
            static_cast<uint8_t>(value)
        };
    };
    std::vector<uint8_t> out;
    auto append = [&](const void* data, size_t n) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        out.insert(out.end(), bytes, bytes + n);
    };
    auto append_be = [&](uint32_t value) {
        const auto encoded = be(value);
        out.insert(out.end(), encoded.begin(), encoded.end());
    };

    append_be(20);
    append("ftyp", 4);
    append("avif", 4);
    append_be(0);
    append("avif", 4);

    append_be(48);
    append("meta", 4);
    append_be(0);
    append_be(36);
    append("iprp", 4);
    append_be(28);
    append("ipco", 4);
    append_be(20);
    append("ispe", 4);
    append_be(0);
    append_be(width);
    append_be(height);
    return out;
}

int main() {
    CHECK(!avif_codec::looks_like_avif(nullptr, 0));

    const uint8_t png_sig[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    CHECK(!avif_codec::looks_like_avif(png_sig, sizeof(png_sig)));

    const auto stub = make_ispe_stub(320, 240);
    CHECK(avif_codec::looks_like_avif(stub.data(), stub.size()));
    const auto sniffed = avif_codec::sniff_dimensions(stub.data(), stub.size());
    CHECK(sniffed.first == 320);
    CHECK(sniffed.second == 240);

    Image src(16, 16, 3);
    for (int i = 0; i < 16 * 16; ++i) {
        src.data()[i * 3 + 0] = static_cast<uint8_t>(i);
        src.data()[i * 3 + 1] = static_cast<uint8_t>(255 - i);
        src.data()[i * 3 + 2] = 128;
    }
    auto encoded = src.save_to_memory("avif", 80);
    if (!encoded) {
        std::println(stderr, "SKIP avif round-trip: {}", encoded.error().message);
        return 0;
    }
    CHECK(avif_codec::looks_like_avif(encoded->data(), encoded->size()));
    auto loaded = avif_codec::load(*encoded);
    CHECK(loaded.has_value());
    CHECK(loaded->width() == 16);
    CHECK(loaded->height() == 16);
    CHECK(loaded->channels() == 3);

    int max_delta = 0;
    for (int i = 0; i < 16 * 16 * 3; ++i) {
        max_delta = std::max(max_delta, std::abs(src.data()[i] - loaded->data()[i]));
    }
    CHECK(max_delta < 40);

    // EncoderOptions knobs: fast preset + 4:4:4 keeps chroma intact even after
    // a lossy round-trip (each channel pair survives within the tolerance).
    EncoderOptions opts;
    opts.avif_speed = 10;
    opts.avif_subsampling = 444;
    auto encoded444 = src.save_to_memory("avif", 90, {}, opts);
    if (encoded444) {
        auto loaded444 = avif_codec::load(*encoded444);
        CHECK(loaded444.has_value());
        CHECK(loaded444->width() == 16);
        CHECK(loaded444->height() == 16);
        int max_delta444 = 0;
        for (int i = 0; i < 16 * 16 * 3; ++i) {
            max_delta444 =
                std::max(max_delta444, std::abs(src.data()[i] - loaded444->data()[i]));
        }
        CHECK(max_delta444 < 40);
        std::println(stderr, "OK avif round-trip (420 max delta {}, 444 max delta {})",
                     max_delta, max_delta444);
    } else {
        std::println(stderr, "SKIP avif 444 round-trip: {}",
                     encoded444.error().message);
    }

    // Transparent 4-channel RGBA AVIF round-trip: alpha must be preserved
    // (returned as 4-channel Image) in both static and dynamic libavif builds.
    Image rgba(16, 16, 4);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            const size_t idx = (static_cast<size_t>(y) * 16 + static_cast<size_t>(x)) * 4;
            rgba.data()[idx + 0] = 200;
            rgba.data()[idx + 1] = 80;
            rgba.data()[idx + 2] = 40;
            rgba.data()[idx + 3] = x < 8 ? 0 : (y < 8 ? 128 : 255);
        }
    }
    auto encoded_rgba = rgba.save_to_memory("avif", 95, {}, opts);
    if (encoded_rgba) {
        auto loaded_rgba = avif_codec::load(*encoded_rgba);
        CHECK(loaded_rgba.has_value());
        CHECK(loaded_rgba->width() == 16);
        CHECK(loaded_rgba->height() == 16);
        CHECK(loaded_rgba->channels() == 4);
        int max_alpha_delta = 0;
        for (int i = 0; i < 16 * 16; ++i) {
            const int d = std::abs(static_cast<int>(rgba.data()[i * 4 + 3]) -
                                   static_cast<int>(loaded_rgba->data()[i * 4 + 3]));
            max_alpha_delta = std::max(max_alpha_delta, d);
        }
        CHECK(max_alpha_delta < 20);
        std::println(stderr, "OK avif RGBA round-trip (max alpha delta {})", max_alpha_delta);
    } else {
        std::println(stderr, "SKIP avif RGBA round-trip: {}", encoded_rgba.error().message);
    }
    return 0;
}
