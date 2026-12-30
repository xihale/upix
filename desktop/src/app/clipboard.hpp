#pragma once

#include "app_state.hpp"

#include <string>

namespace upix::app {

// Validate path on the main thread and offload PNG + BMP clipboard encoding to
// an AppState background worker, publishing via SDL_SetClipboardData on completion.
bool copyImageFileToClipboard(const std::string& path, upix::gui::AppState& app);

// Snapshot clipboard text and raw image bytes on the SDL main thread and hand
// both buffers to a single async AppState worker preserving text-to-image order.
void pasteFromClipboard(upix::gui::AppState& app);

} // namespace upix::app
