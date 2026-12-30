#include "app/clipboard.hpp"
#include "app/clipboard_codec.hpp"
#include "i18n.hpp"
#include "utils/image.hpp"

#include <SDL3/SDL.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace upix::app {
namespace {

struct ClipboardImagePayload {
    std::vector<uint8_t> png;
    std::vector<uint8_t> bmp;
};

const void* SDLCALL clipboardDataCallback(void* userdata, const char* mime_type, size_t* size) {
    if (size) *size = 0;
    const auto* payload = static_cast<const ClipboardImagePayload*>(userdata);
    if (!payload || !mime_type) return nullptr;

    const std::string_view mime(mime_type);
    if (mime == "image/png") {
        if (payload->png.empty()) return nullptr;
        if (size) *size = payload->png.size();
        return payload->png.data();
    }
    if (mime == "image/bmp") {
        if (payload->bmp.empty()) return nullptr;
        if (size) *size = payload->bmp.size();
        return payload->bmp.data();
    }
    return nullptr;
}

void SDLCALL clipboardCleanupCallback(void* userdata) {
    delete static_cast<ClipboardImagePayload*>(userdata);
}

std::optional<upix::Image> decodeBmpWithSdl(std::span<const uint8_t> raw) {
    if (raw.empty()) return std::nullopt;
    SDL_IOStream* io = SDL_IOFromConstMem(raw.data(), raw.size());
    if (!io) return std::nullopt;

    SDL_Surface* loaded = SDL_LoadBMP_IO(io, true);
    if (!loaded) return std::nullopt;

    SDL_Surface* rgbaSurf = (loaded->format == SDL_PIXELFORMAT_RGBA32)
        ? loaded
        : SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
    if (rgbaSurf != loaded) {
        SDL_DestroySurface(loaded);
    }
    if (!rgbaSurf || rgbaSurf->w <= 0 || rgbaSurf->h <= 0 || !rgbaSurf->pixels) {
        if (rgbaSurf) SDL_DestroySurface(rgbaSurf);
        return std::nullopt;
    }

    const int w = rgbaSurf->w;
    const int h = rgbaSurf->h;
    upix::Image img(w, h, 4);
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    const auto* src = static_cast<const uint8_t*>(rgbaSurf->pixels);
    const int pitch = rgbaSurf->pitch;
    for (int y = 0; y < h; ++y) {
        std::memcpy(img.data() + static_cast<size_t>(y) * rowBytes,
                    src + static_cast<size_t>(y) * static_cast<size_t>(pitch), rowBytes);
    }
    SDL_DestroySurface(rgbaSurf);
    return img;
}

} // namespace

bool copyImageFileToClipboard(const std::string& path, upix::gui::AppState& app) {
    const std::uint64_t gen = app.beginClipboardCopyGeneration();
    if (path.empty() || path.starts_with("__fixture")) {
        app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeCopyImageFailed),
                      upix::gui::NoticeSeverity::Warning);
        return false;
    }

    app.spawnWorker([path, &app, gen](std::shared_ptr<std::atomic<bool>> alive) {
        if (!alive->load(std::memory_order_acquire) || app.clipboardCopyGeneration() != gen) {
            return;
        }

        auto encoded = encodeFileForClipboard(std::filesystem::path(path));
        if (!alive->load(std::memory_order_acquire) || app.clipboardCopyGeneration() != gen) {
            return;
        }

        app.post([&app, gen, encoded = std::move(encoded)]() mutable {
            if (app.clipboardCopyGeneration() != gen) {
                return;
            }
            if (!encoded || encoded->png.empty()) {
                app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeCopyImageFailed),
                              upix::gui::NoticeSeverity::Warning);
                return;
            }

            auto payload = std::make_unique<ClipboardImagePayload>();
            payload->png = std::move(encoded->png);
            payload->bmp = std::move(encoded->bmp);

            const char* mimes[2] = {"image/png", "image/bmp"};
            const size_t mimeCount = payload->bmp.empty() ? 1u : 2u;

            if (!SDL_SetClipboardData(clipboardDataCallback, clipboardCleanupCallback, payload.get(), mimes,
                                      mimeCount)) {
                app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeCopyImageFailed),
                              upix::gui::NoticeSeverity::Warning);
                return;
            }

            // Ownership transferred to SDL3; clipboardCleanupCallback deletes payload
            // when clipboard contents change or on SDL_Quit.
            (void)payload.release();
            app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeImageCopied), upix::gui::NoticeSeverity::Info);
        });
    });
    return true;
}

void pasteFromClipboard(upix::gui::AppState& app) {
    // Snapshot text and raw image bytes on the SDL main thread so all SDL
    // clipboard APIs stay main-thread-only while decoding and disk I/O run async.
    std::string text;
    if (SDL_HasClipboardText()) {
        if (char* clip = SDL_GetClipboardText()) {
            text = clip;
            SDL_free(clip);
        }
    }

    struct MimeFormat {
        const char* mime;
        const char* format;
    };
    static constexpr std::array<MimeFormat, 5> kProbes = {{
        {"image/png", "png"},
        {"image/webp", "webp"},
        {"image/jpeg", "jpeg"},
        {"image/avif", "avif"},
        {"image/bmp", "bmp"},
    }};

    std::vector<upix::gui::ClipboardImageBuffer> images;
    for (const auto& probe : kProbes) {
        if (!SDL_HasClipboardData(probe.mime)) continue;
        size_t sz = 0;
        void* raw = SDL_GetClipboardData(probe.mime, &sz);
        if (!raw) continue;
        if (sz > 0) {
            const auto* bytes = static_cast<const uint8_t*>(raw);
            upix::gui::ClipboardImageBuffer buf;
            buf.format = probe.format;
            buf.bytes.assign(bytes, bytes + sz);
            images.push_back(std::move(buf));
        }
        SDL_free(raw);
        if (!images.empty()) break;
    }

    app.pasteFromClipboardAsync(std::move(text), std::move(images), decodeBmpWithSdl);
}

} // namespace upix::app
