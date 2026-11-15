// Precompiled header for the desktop GUI target (see set_pcxxheader in
// desktop/xmake.lua). SDL3 + Dear ImGui + the common std headers: these
// dominate front-end time on every view TU. All are version-pinned
// externals, so the PCH rebuilds only when a pin moves. Project headers stay
// out so editing them does not invalidate the whole target; TUs keep their
// own explicit #includes — the PCH only makes re-parsing cheap.
//
// ncnn stays out on purpose: ncnn 20260526 headers ship simplevk fallback
// Vulkan typedefs (platform.h forces NCNN_SIMPLEVK), which collide with the
// real <vulkan/vulkan.h> that several view TUs include — the two can never
// share a TU, so ncnn cannot sit in a PCH applied to all of them.
#pragma once

#include <SDL3/SDL.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
