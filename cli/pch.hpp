// Precompiled header for the upix-cli target (see set_pcxxheader in
// cli/xmake.lua). Only stable external headers: std + CLI11 + ncnn, all
// version-pinned packages, so the PCH rebuilds only when a pin moves (and a
// full rebuild is correct then anyway). Project headers stay out — touching
// them must keep incrementals cheap; TUs keep their explicit #includes, the
// PCH just makes re-parsing free. tools/upix_perf_main.cpp reuses this file:
// it pulls the exact same header set through its own includes.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <print>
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

#include <CLI/CLI.hpp>
#include <net.h>
