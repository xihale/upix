// Precompiled header for upix-core (see set_pcxxheader in share/xmake.lua).
// Std + ncnn: ncnn is a version-pinned external package, so the PCH only
// rebuilds when the pin moves (and a full rebuild is correct then anyway).
// yyjson is a tiny C header (negligible parse cost) and project headers stay
// out so touching them does not invalidate the whole target; TUs keep their
// explicit #includes — the PCH just makes re-parsing free.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <net.h>
