// Precompiled header for the desktop GUI target (see set_pcxxheader in
// desktop/xmake.lua). SDL3 + Dear ImGui + the common std headers: SDL.h and
// imgui.h dominate front-end time on every view TU. Project headers stay out
// so editing them does not invalidate the whole target; TUs keep their own
// explicit #includes — the PCH only makes re-parsing cheap.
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
