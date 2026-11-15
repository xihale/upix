// Precompiled header for the upix-perf library (see set_pcxxheader in
// share/perf/xmake.lua). Std + ncnn only: the probes drive ncnn's public
// Vulkan API directly and ncnn is a version-pinned external package, so the
// PCH rebuilds only when the pin moves. Project headers stay out; TUs keep
// their explicit #includes.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <net.h>
