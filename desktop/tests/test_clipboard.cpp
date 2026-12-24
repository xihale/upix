#include "app/clipboard_codec.hpp"
#include "utils/image.hpp"

#include <cstdlib>
#include <filesystem>
#include <print>
#include <vector>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::println(stderr, "CHECK failed ({}:{}): {}", __FILE__, __LINE__,    \
                         #expr);                                                    \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

namespace fs = std::filesystem;

int main() {
    // 1. imageToRgba for 1, 2, 3, and 4 channel images
    {
        upix::Image g1(2, 1, 1);
        g1.data()[0] = 42;
        g1.data()[1] = 200;
        auto rgba = upix::app::imageToRgba(g1);
        CHECK(rgba.size() == 8);
        CHECK(rgba[0] == 42 && rgba[1] == 42 && rgba[2] == 42 && rgba[3] == 255);
        CHECK(rgba[4] == 200 && rgba[5] == 200 && rgba[6] == 200 && rgba[7] == 255);
    }
    {
        upix::Image g2(1, 1, 2);
        g2.data()[0] = 77;
        g2.data()[1] = 128;
        auto rgba = upix::app::imageToRgba(g2);
        CHECK(rgba.size() == 4);
        CHECK(rgba[0] == 77 && rgba[1] == 77 && rgba[2] == 77 && rgba[3] == 128);
    }
    {
        upix::Image rgb(1, 1, 3);
        rgb.data()[0] = 10;
        rgb.data()[1] = 20;
        rgb.data()[2] = 30;
        auto rgba = upix::app::imageToRgba(rgb);
        CHECK(rgba.size() == 4);
        CHECK(rgba[0] == 10 && rgba[1] == 20 && rgba[2] == 30 && rgba[3] == 255);
    }
    {
        upix::Image rgbaImg(1, 1, 4);
        rgbaImg.data()[0] = 1;
        rgbaImg.data()[1] = 2;
        rgbaImg.data()[2] = 3;
        rgbaImg.data()[3] = 4;
        auto rgba = upix::app::imageToRgba(rgbaImg);
        CHECK(rgba.size() == 4);
        CHECK(rgba[0] == 1 && rgba[1] == 2 && rgba[2] == 3 && rgba[3] == 4);
    }

    // 2. encodeFileAsPngBytes: PNG passthrough and JPEG/WebP conversion to PNG
    const fs::path tmpDir = fs::temp_directory_path() / "upix-test-clipboard";
    std::error_code ec;
    fs::create_directories(tmpDir, ec);

    upix::Image sample(4, 3, 4);
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 4; ++x) {
            const size_t idx = (static_cast<size_t>(y) * 4 + static_cast<size_t>(x)) * 4;
            sample.data()[idx + 0] = static_cast<uint8_t>(x * 60);
            sample.data()[idx + 1] = static_cast<uint8_t>(y * 80);
            sample.data()[idx + 2] = 180;
            sample.data()[idx + 3] = 255;
        }
    }

    const fs::path pngPath = tmpDir / "sample.png";
    const fs::path jpgPath = tmpDir / "sample.jpg";
    const fs::path webpPath = tmpDir / "sample.webp";

    CHECK(sample.save(pngPath).has_value());
    CHECK(sample.save(jpgPath, 92).has_value());
    CHECK(sample.save(webpPath, 90).has_value());

    // Raw PNG bytes should be reused verbatim
    auto rawPng = upix::Image::load_raw(pngPath);
    CHECK(rawPng.has_value());
    auto clipPng = upix::app::encodeFileAsPngBytes(pngPath);
    CHECK(clipPng.has_value());
    CHECK(*clipPng == *rawPng);
    CHECK(upix::app::hasPngSignature(*clipPng));

    // JPEG file should be decoded and re-encoded as valid PNG
    auto clipFromJpg = upix::app::encodeFileAsPngBytes(jpgPath);
    CHECK(clipFromJpg.has_value());
    CHECK(upix::app::hasPngSignature(*clipFromJpg));
    auto decodedFromJpg = upix::Image::load_from_memory("png", *clipFromJpg);
    CHECK(decodedFromJpg.has_value() && decodedFromJpg->width() == 4 && decodedFromJpg->height() == 3);

    // WebP file should be decoded and re-encoded as valid PNG
    auto clipFromWebp = upix::app::encodeFileAsPngBytes(webpPath);
    CHECK(clipFromWebp.has_value());
    CHECK(upix::app::hasPngSignature(*clipFromWebp));
    auto decodedFromWebp = upix::Image::load_from_memory("png", *clipFromWebp);
    CHECK(decodedFromWebp.has_value() && decodedFromWebp->width() == 4 && decodedFromWebp->height() == 3);

    // Multi-format load_from_memory round-trips (matching clipboard paste formats)
    auto rawJpg = upix::Image::load_raw(jpgPath);
    CHECK(rawJpg.has_value());
    auto pastedJpg = upix::Image::load_from_memory("jpeg", *rawJpg);
    CHECK(pastedJpg.has_value() && pastedJpg->width() == 4 && pastedJpg->height() == 3);

    auto rawWebp = upix::Image::load_raw(webpPath);
    CHECK(rawWebp.has_value());
    auto pastedWebp = upix::Image::load_from_memory("webp", *rawWebp);
    CHECK(pastedWebp.has_value() && pastedWebp->width() == 4 && pastedWebp->height() == 3);

    // Missing file returns nullopt
    CHECK(!upix::app::encodeFileAsPngBytes(tmpDir / "does-not-exist.png").has_value());

    fs::remove_all(tmpDir, ec);
    std::println("test_clipboard: PASS");
    return 0;
}
