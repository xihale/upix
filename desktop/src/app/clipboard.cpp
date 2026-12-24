#include "app/clipboard.hpp"
#include "app/clipboard_codec.hpp"
#include "i18n.hpp"
#include "utils/image.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

namespace upix::app {
namespace {

struct ClipboardImagePayload {
    std::vector<uint8_t> png;
    std::vector<uint8_t> bmp;
    bool bmpAttempted = false;
};

bool ensureBmpFallback(ClipboardImagePayload& payload) {
    if (payload.bmpAttempted) return !payload.bmp.empty();
    payload.bmpAttempted = true;

    auto img = upix::Image::load_from_memory("png", payload.png);
    if (!img || !img->valid()) return false;
    std::vector<uint8_t> rgba = imageToRgba(*img);
    if (rgba.empty()) return false;

    const int w = img->width();
    const int h = img->height();
    SDL_Surface* surf = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32, rgba.data(), w * 4);
    if (!surf) return false;

    SDL_IOStream* io = SDL_IOFromDynamicMem();
    if (!io) {
        SDL_DestroySurface(surf);
        return false;
    }

    bool ok = SDL_SaveBMP_IO(surf, io, false);
    if (ok) {
        const Sint64 sz = SDL_TellIO(io);
        void* mem = SDL_GetPointerProperty(SDL_GetIOProperties(io),
                                           SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER,
                                           nullptr);
        if (mem && sz > 0) {
            const auto* bytes = static_cast<const uint8_t*>(mem);
            payload.bmp.assign(bytes, bytes + static_cast<size_t>(sz));
        } else {
            ok = false;
        }
    }

    SDL_CloseIO(io);
    SDL_DestroySurface(surf);
    return ok && !payload.bmp.empty();
}

const void* SDLCALL clipboardDataCallback(void* userdata, const char* mime_type, size_t* size) {
    if (size) *size = 0;
    auto* payload = static_cast<ClipboardImagePayload*>(userdata);
    if (!payload || !mime_type) return nullptr;

    const std::string_view mime(mime_type);
    if (mime == "image/png") {
        if (payload->png.empty()) return nullptr;
        if (size) *size = payload->png.size();
        return payload->png.data();
    }
    if (mime == "image/bmp") {
        if (!ensureBmpFallback(*payload)) return nullptr;
        if (size) *size = payload->bmp.size();
        return payload->bmp.data();
    }
    return nullptr;
}

void SDLCALL clipboardCleanupCallback(void* userdata) {
    delete static_cast<ClipboardImagePayload*>(userdata);
}

bool decodeBmpToQueue(const void* raw, size_t sz, upix::gui::AppState& app) {
    if (!raw || sz == 0) return false;
    SDL_IOStream* io = SDL_IOFromConstMem(raw, sz);
    if (!io) return false;

    SDL_Surface* loaded = SDL_LoadBMP_IO(io, true);
    if (!loaded) return false;

    SDL_Surface* rgbaSurf = (loaded->format == SDL_PIXELFORMAT_RGBA32)
        ? loaded
        : SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
    if (rgbaSurf != loaded) {
        SDL_DestroySurface(loaded);
    }
    if (!rgbaSurf || rgbaSurf->w <= 0 || rgbaSurf->h <= 0 || !rgbaSurf->pixels) {
        if (rgbaSurf) SDL_DestroySurface(rgbaSurf);
        return false;
    }

    const int w = rgbaSurf->w;
    const int h = rgbaSurf->h;
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> rgba(rowBytes * static_cast<size_t>(h));
    const auto* src = static_cast<const uint8_t*>(rgbaSurf->pixels);
    const int pitch = rgbaSurf->pitch;
    for (int y = 0; y < h; ++y) {
        std::memcpy(rgba.data() + static_cast<size_t>(y) * rowBytes,
                    src + static_cast<size_t>(y) * static_cast<size_t>(pitch),
                    rowBytes);
    }
    SDL_DestroySurface(rgbaSurf);

    return app.addFromClipboardRgba(w, h, rgba.data(), rgba.size());
}

} // namespace

bool copyImageFileToClipboard(const std::string& path, upix::gui::AppState& app) {
    if (path.empty() || path.rfind("__fixture", 0) == 0) {
        app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeCopyImageFailed),
                      upix::gui::NoticeSeverity::Warning);
        return false;
    }

    auto pngBytes = encodeFileAsPngBytes(std::filesystem::path(path));
    if (!pngBytes || pngBytes->empty()) {
        app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeCopyImageFailed),
                      upix::gui::NoticeSeverity::Warning);
        return false;
    }

    auto payload = std::make_unique<ClipboardImagePayload>();
    payload->png = std::move(*pngBytes);

    static constexpr const char* kMimeTypes[] = {"image/png", "image/bmp"};
    if (!SDL_SetClipboardData(clipboardDataCallback,
                              clipboardCleanupCallback,
                              payload.get(),
                              kMimeTypes,
                              std::size(kMimeTypes))) {
        app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeCopyImageFailed),
                      upix::gui::NoticeSeverity::Warning);
        return false;
    }

    // Ownership transferred to SDL3; clipboardCleanupCallback deletes payload
    // when clipboard contents change or on SDL_Quit.
    (void)payload.release();
    app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeImageCopied),
                  upix::gui::NoticeSeverity::Info);
    return true;
}

bool pasteImageFromClipboard(upix::gui::AppState& app) {
    struct MimeFormat {
        const char* mime;
        const char* format; // nullptr means BMP via SDL_LoadBMP_IO
    };
    static constexpr std::array<MimeFormat, 5> kProbes = {{
        {"image/png", "png"},
        {"image/webp", "webp"},
        {"image/jpeg", "jpeg"},
        {"image/avif", "avif"},
        {"image/bmp", nullptr},
    }};

    for (const auto& probe : kProbes) {
        if (!SDL_HasClipboardData(probe.mime)) continue;
        size_t sz = 0;
        void* raw = SDL_GetClipboardData(probe.mime, &sz);
        if (!raw) continue;

        bool pasted = false;
        if (sz > 0) {
            if (probe.format != nullptr) {
                const std::span<const uint8_t> bytes(static_cast<const uint8_t*>(raw), sz);
                if (auto img = upix::Image::load_from_memory(probe.format, bytes); img && img->valid()) {
                    const std::vector<uint8_t> rgba = imageToRgba(*img);
                    if (!rgba.empty()) {
                        pasted = app.addFromClipboardRgba(img->width(), img->height(), rgba.data(), rgba.size());
                    }
                }
            } else {
                pasted = decodeBmpToQueue(raw, sz, app);
            }
        }

        SDL_free(raw);
        if (pasted) return true;
    }

    return false;
}

} // namespace upix::app
