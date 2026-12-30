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

    // 3. 16-bit images: imageToRgba (1..4 channels) + 16-bit PNG passthrough / BMP fallback & paste
    {
        for (int ch : {1, 2, 3, 4}) {
            upix::Image img16(2, 1, ch, 16);
            const uint16_t p0[4] = {0x0000u, 0x8000u, 0xFFFFu, 0x4000u};
            const uint16_t p1[4] = {0xC000u, 0x2000u, 0x1000u, 0xE000u};
            for (int c = 0; c < ch; ++c) {
                img16.data16()[static_cast<size_t>(c)] = p0[c];
                img16.data16()[static_cast<size_t>(ch + c)] = p1[c];
            }
            CHECK(img16.is_16bit() && img16.data() == nullptr);
            auto rgba = upix::app::imageToRgba(img16);
            CHECK(rgba.size() == 8);

            const auto checkPx = [&](size_t idx, const uint16_t p[4]) {
                const uint8_t r = upix::Image::downconvert_u16_to_u8(p[0]);
                const uint8_t g = upix::Image::downconvert_u16_to_u8(ch >= 3 ? p[1] : p[0]);
                const uint8_t b = upix::Image::downconvert_u16_to_u8(ch >= 3 ? p[2] : p[0]);
                const uint8_t a = (ch == 4) ? upix::Image::downconvert_u16_to_u8(p[3])
                                            : (ch == 2 ? upix::Image::downconvert_u16_to_u8(p[1]) : 255);
                CHECK(rgba[idx * 4 + 0] == r);
                CHECK(rgba[idx * 4 + 1] == g);
                CHECK(rgba[idx * 4 + 2] == b);
                CHECK(rgba[idx * 4 + 3] == a);
            };
            checkPx(0, p0);
            checkPx(1, p1);
        }

        // 16-bit PNG file: encodeFileAsPngBytes preserves raw 16-bit PNG bytes verbatim,
        // and decoding + imageToRgba (ensureBmpFallback / pasteImageFromClipboard) succeeds.
        upix::Image png16(4, 3, 4, 16);
        for (size_t i = 0; i < png16.sample_count(); ++i) {
            png16.data16()[i] = static_cast<uint16_t>((i * 1361u + 257u) & 0xFFFFu);
        }
        const fs::path png16Path = tmpDir / "sample16.png";
        const fs::path tiff16Path = tmpDir / "sample16.tiff";
        CHECK(png16.save(png16Path).has_value());
        CHECK(png16.save(tiff16Path).has_value());

        auto rawPng16 = upix::Image::load_raw(png16Path);
        CHECK(rawPng16.has_value());
        auto clipPng16 = upix::app::encodeFileAsPngBytes(png16Path);
        CHECK(clipPng16.has_value());
        CHECK(*clipPng16 == *rawPng16);
        CHECK((*clipPng16)[24] == 16); // IHDR bit depth preserved

        auto decPng16 = upix::Image::load_from_memory("png", *clipPng16);
        CHECK(decPng16.has_value() && decPng16->valid() && decPng16->is_16bit());
        auto rgbaFromPng16 = upix::app::imageToRgba(*decPng16);
        CHECK(rgbaFromPng16.size() == 4u * 3u * 4u);
        for (size_t i = 0; i < png16.sample_count(); ++i) {
            CHECK(rgbaFromPng16[i] == upix::Image::downconvert_u16_to_u8(png16.data16()[i]));
        }

        // 16-bit TIFF file: encodeFileAsPngBytes produces valid PNG bytes, and imageToRgba succeeds.
        auto clipFromTiff16 = upix::app::encodeFileAsPngBytes(tiff16Path);
        CHECK(clipFromTiff16.has_value() && upix::app::hasPngSignature(*clipFromTiff16));
        auto decTiff16 = upix::Image::load_from_memory("png", *clipFromTiff16);
        CHECK(decTiff16.has_value() && decTiff16->valid());
        auto rgbaFromTiff16 = upix::app::imageToRgba(*decTiff16);
        CHECK(rgbaFromTiff16.size() == 4u * 3u * 4u);

        // 4. encodeFileForClipboard: pre-encodes both PNG and BMP buffers off the event thread
        auto copyPng = upix::app::encodeFileForClipboard(pngPath);
        CHECK(copyPng.has_value());
        CHECK(copyPng->png == *rawPng);
        CHECK(!copyPng->bmp.empty() && copyPng->bmp.size() >= 2 && copyPng->bmp[0] == 'B' && copyPng->bmp[1] == 'M');
        auto decCopyPngBmp = upix::Image::load_from_memory("bmp", copyPng->bmp);
        CHECK(decCopyPngBmp.has_value() && decCopyPngBmp->width() == 4 && decCopyPngBmp->height() == 3);

        auto copyJpg = upix::app::encodeFileForClipboard(jpgPath);
        CHECK(copyJpg.has_value());
        CHECK(upix::app::hasPngSignature(copyJpg->png));
        CHECK(!copyJpg->bmp.empty() && copyJpg->bmp[0] == 'B' && copyJpg->bmp[1] == 'M');
        auto decCopyJpgBmp = upix::Image::load_from_memory("bmp", copyJpg->bmp);
        CHECK(decCopyJpgBmp.has_value() && decCopyJpgBmp->width() == 4 && decCopyJpgBmp->height() == 3);

        auto copyPng16 = upix::app::encodeFileForClipboard(png16Path);
        CHECK(copyPng16.has_value());
        CHECK(copyPng16->png == *rawPng16);
        CHECK(!copyPng16->bmp.empty() && copyPng16->bmp[0] == 'B' && copyPng16->bmp[1] == 'M');
        auto decCopyPng16Bmp = upix::Image::load_from_memory("bmp", copyPng16->bmp);
        CHECK(decCopyPng16Bmp.has_value() && decCopyPng16Bmp->width() == 4 && decCopyPng16Bmp->height() == 3);

        CHECK(!upix::app::encodeFileForClipboard(tmpDir / "does-not-exist.png").has_value());
    }

    // 5. writeRawClipboardImage: raw passthrough (zero PNG re-encoding) & collision-free filenames
    {
        const fs::path pasteDir = tmpDir / "paste-out";
        // Raw PNG passthrough preserves exact bytes verbatim (skips Image::save re-encoding)
        auto outPng = upix::app::writeRawClipboardImage(pasteDir, "png", *rawPng);
        CHECK(outPng.has_value());
        CHECK(outPng->extension() == ".png");
        auto diskPng = upix::Image::load_raw(*outPng);
        CHECK(diskPng.has_value() && *diskPng == *rawPng);

        // Raw WebP passthrough preserves exact bytes verbatim
        auto outWebp = upix::app::writeRawClipboardImage(pasteDir, "webp", *rawWebp);
        CHECK(outWebp.has_value());
        CHECK(outWebp->extension() == ".webp");
        auto diskWebp = upix::Image::load_raw(*outWebp);
        CHECK(diskWebp.has_value() && *diskWebp == *rawWebp);

        // Raw JPEG passthrough preserves exact bytes verbatim
        auto outJpg = upix::app::writeRawClipboardImage(pasteDir, "jpeg", *rawJpg);
        CHECK(outJpg.has_value());
        CHECK(outJpg->extension() == ".jpg");
        auto diskJpg = upix::Image::load_raw(*outJpg);
        CHECK(diskJpg.has_value() && *diskJpg == *rawJpg);

        // Raw BMP passthrough preserves exact bytes verbatim
        auto rawBmp = sample.save_to_memory("bmp");
        CHECK(rawBmp.has_value() && !rawBmp->empty());
        auto outBmp = upix::app::writeRawClipboardImage(pasteDir, "bmp", *rawBmp);
        CHECK(outBmp.has_value());
        CHECK(outBmp->extension() == ".bmp");
        auto diskBmp = upix::Image::load_raw(*outBmp);
        CHECK(diskBmp.has_value() && *diskBmp == *rawBmp);

        // Rapid consecutive calls produce distinct filenames (no same-millisecond collisions)
        auto outPng2 = upix::app::writeRawClipboardImage(pasteDir, "png", *rawPng);
        CHECK(outPng2.has_value() && *outPng2 != *outPng);

        // Corrupt bytes are rejected without writing a file
        const std::vector<uint8_t> corrupt = {0x00, 0x01, 0x02, 0x03, 0x04};
        CHECK(!upix::app::writeRawClipboardImage(pasteDir, "png", corrupt).has_value());
        CHECK(!upix::app::writeRawClipboardImage(pasteDir, "bmp", corrupt).has_value());
        CHECK(!upix::app::writeRawClipboardImage(pasteDir, "unknown", *rawPng).has_value());
    }

    fs::remove_all(tmpDir, ec);
    std::println("test_clipboard: PASS");
    return 0;
}
