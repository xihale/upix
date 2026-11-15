// Precompiled header for upix-core (see set_pcxxheader in share/xmake.lua).
// std-only on purpose: yyjson/ncnn/project headers stay out so every TU keeps
// its own include dependency graph (touching engine headers must not
// invalidate the whole target). List mirrors the headers that most core/
// utils TUs already include (directly or transitively); TUs keep their
// explicit #includes — the PCH just makes them cheap to re-parse.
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
