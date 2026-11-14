// Vendored nanosvg — https://github.com/memononen/nanosvg (public domain / zlib).
//
// Wrapper header: #pragma GCC system_header marks this file (and, transitively,
// the nanosvg headers it includes) as system headers, so third-party code is
// exempt from the project's -Wall -Wextra -Werror policy (nanosvg trips GCC's
// -Wmaybe-uninitialized in nsvg__parseTransform and -Wsign-compare in
// nsvgParseFromFile). The single NANOSVG_IMPLEMENTATION /
// NANOSVGRASTERIZER_IMPLEMENTATION TU is desktop/src/ui/icon_svg.cpp.
#pragma once

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC system_header
#endif

#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION // upstream name (was NANOSVGRASTERIZER_IMPLEMENTATION)
#include "nanosvg.h"
#include "nanosvgrast.h"
