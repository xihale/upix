#pragma once

#include "app_state.hpp"

#include <string>

namespace upix::app {

// Copy an upscaled output image file to the OS clipboard as image/png (with
// image/bmp fallback) and post a localized success or failure notice.
bool copyImageFileToClipboard(const std::string& path, upix::gui::AppState& app);

// Probe the OS clipboard for image/png, image/webp, image/jpeg, image/avif,
// and image/bmp in order, decode the first valid payload to RGBA32, and add
// it to the Desktop queue via app.addFromClipboardRgba.
bool pasteImageFromClipboard(upix::gui::AppState& app);

} // namespace upix::app
