set_project("upix")
-- CLI/desktop release channel: feeds upix-cli --version (on_load in
-- cli/xmake.lua). The Android app versions independently in
-- apps/app/build.gradle.kts. Release tags: cli-v*, android-v*, models.
set_version("0.2.0")
set_languages("c++23")

add_repositories("upix-local " .. os.scriptdir())

add_rules("mode.debug", "mode.release")

-- Compile cache: real ccache instead of xmake's built-in build cache.
-- xmake's internal cache kept whiffing on full rebuilds (its cache key is
-- the preprocessed text, which flips between the PCH-pragma variant and the
-- fully-expanded variant depending on whether the .gch exists yet ->
-- oscillating all-hit / all-miss clean rebuilds). Real ccache is stable,
-- survives `xmake clean -a` / branch switches / mode switches, and handles
-- PCH via -include. Toggle with `xmake f --ccache=n`; auto-off when
-- ccache is not installed.
set_policy("build.ccache", false)
option("compiler_cache")
    set_default(true)
    set_showmenu(true)
    set_description("Wrap C/C++ compilers with ccache")
    on_check(function (option)
        import("lib.detect.find_tool")
        return find_tool("ccache") ~= nil
    end)
option_end()

-- Host linux builds default to clang; it compiles this imgui-heavy
-- codebase ~40% cheaper than gcc (cold full build 11min CPU -> 6.6min).
-- Falls back to gcc when clang++ is missing; --toolchain=... overrides.
option("host_clang")
    set_default(true)
    set_showmenu(true)
    set_description("Use clang for host linux builds (fallback gcc)")
    on_check(function (option)
        import("lib.detect.find_tool")
        return find_tool("clang++") ~= nil
    end)
option_end()

option("linker_lld")
    set_default(true)
    set_showmenu(true)
    set_description("Link host linux binaries with lld")
    on_check(function (option)
        import("lib.detect.find_tool")
        return find_tool("ld.lld") ~= nil
    end)
option_end()

option("thin_lto")
    set_default(true)
    set_showmenu(true)
    set_description("Enable ThinLTO (-flto=thin) for host linux release clang+lld builds")
    on_check(function (option)
        import("lib.detect.find_tool")
        return find_tool("llvm-ar") ~= nil and find_tool("llvm-ranlib") ~= nil
    end)
option_end()

-- Linux host builds only. Cross builds (android ndk / mingw zigcc / macosx)
-- and explicit pins keep whatever they select: --cc/--cxx (the release/CI
-- workflows pin gcc-14) always win, then --toolchain=...; project defaults
-- only apply when neither is set.
local using_host_clang_lld = false
if is_plat("linux") and not is_cross() and not is_config("toolchain", "zigcc") then
    if not get_config("cc") and not get_config("cxx") then
        -- Compiler program: clang by default; gcc when clang++ is missing or
        -- --toolchain=gcc is forced. The default gcc toolchain's flag generation
        -- is used for both: every flag this project sets is clang-compatible,
        -- and clang-only quirk flags in targets are gated on tools={"clang"}.
        local use_clang = not is_config("toolchain", "gcc") and has_config("host_clang")
        local cc, cxx
        if use_clang then
            cc, cxx = "clang", "clang++"
        else
            cc, cxx = "gcc", "g++"
        end
        set_toolset("cc", cc)
        set_toolset("cxx", cxx)
        set_toolset("mm", cc)
        set_toolset("mxx", cxx)
        set_toolset("ld", cxx)
        set_toolset("sh", cxx)
        -- bfd spends ~2x lld on every link of these fat static binaries; lld
        -- halves the 17 test-binary relinks. Off switches: --linker_lld=n or
        -- ld.lld not installed.
        if has_config("linker_lld") then
            add_ldflags("-fuse-ld=lld", {force = true})
            if use_clang then
                using_host_clang_lld = true
            end
        end
    else
        -- Keep ld/sh pointing to the unwrapped C++ compiler when --cxx is
        -- explicitly pinned (e.g. CI passing --cc=gcc-14 --cxx=g++-14).
        local cxx = get_config("cxx")
        if cxx then
            if not get_config("ld") then
                set_toolset("ld", cxx)
            end
            if not get_config("sh") then
                set_toolset("sh", cxx)
            end
        end
    end
end

-- Wrap the active C/C++ compiler with ccache on native Linux (default and
-- explicit --cc/--cxx), native macOS, and Android NDK builds. Disabled via
-- --ccache=n or --compiler_cache=n, when ccache is missing from PATH, or when
-- cross-compiling with zigcc (which maintains its own cache).
-- CCACHE_SLOPPINESS is ccache's documented requirement for caching PCH
-- compiles; the "env" prefix keeps it project-scoped for local developer runs.
-- Only compile toolsets are wrapped: ld/sh/as/ar/ranlib remain unwrapped.
rule("upix.ccache")
    on_config(function (target)
        if not has_config("compiler_cache") or get_config("ccache") == false then
            return
        end
        if is_config("toolchain", "zigcc") or target:kind() == "phony" then
            return
        end
        local is_native_linux = target:is_plat("linux") and os.host() == "linux" and target:arch() == os.arch()
        local is_native_macos = target:is_plat("macosx") and os.host() == "macosx" and target:arch() == os.arch()
        local is_android = target:is_plat("android")
        if not (is_native_linux or is_native_macos or is_android) then
            return
        end
        local kinds = is_native_macos and {"cc", "cxx", "mm", "mxx"} or {"cc", "cxx"}
        local prefix = "env CCACHE_SLOPPINESS=pch_defines,time_macros ccache "
        for _, kind in ipairs(kinds) do
            local prog, toolname = target:tool(kind)
            if prog and not prog:find("ccache", 1, true) then
                local wrapped = prefix .. prog
                if toolname then
                    wrapped = toolname .. "@" .. wrapped
                end
                target:set("toolset", kind, wrapped)
            end
        end
    end)
rule_end()
add_rules("upix.ccache")

if is_mode("debug") and is_plat("linux", "macosx") and not is_config("toolchain", "zigcc") and not is_cross() then
    add_cxflags("-fsanitize=address")
    add_ldflags("-fsanitize=address")
end

if is_mode("tsan") and is_plat("linux", "macosx") and not is_config("toolchain", "zigcc") and not is_cross() then
    set_symbols("debug")
    set_optimize("faster")
    add_cxflags("-fsanitize=thread")
    add_ldflags("-fsanitize=thread")
end

if is_mode("release") then
    set_optimize("fastest")
    set_strip("all")
    if not is_plat("windows") then
        add_cxflags("-ffunction-sections", "-fdata-sections")
    end
    if is_plat("linux", "android") then
        add_cxflags("-fvisibility=hidden")
        add_ldflags("-Wl,--gc-sections", "-Wl,--exclude-libs,ALL")
    elseif is_plat("mingw") then
        add_ldflags("-Wl,--gc-sections")
    elseif is_plat("macosx") then
        add_ldflags("-Wl,-dead_strip")
    end
    if using_host_clang_lld and has_config("thin_lto") then
        set_toolset("ar", "llvm-ar")
        set_toolset("ranlib", "llvm-ranlib")
        add_cxflags("-flto=thin")
        add_ldflags("-flto=thin")
        add_shflags("-flto=thin")
    elseif is_plat("android") and is_arch("arm64-v8a") and get_config("thin_lto") ~= false then
        add_cxflags("-flto=thin")
        add_ldflags("-flto=thin", "-fuse-ld=lld")
        add_shflags("-flto=thin", "-fuse-ld=lld")
    end
end

if is_plat("android") then
    -- NDK r28+ ships libc++ with incomplete features (stop_token/jthread)
    -- disabled by default; opt in explicitly (see __config:450).
    add_defines("_LIBCPP_ENABLE_EXPERIMENTAL")
    add_cxflags("-fPIC", "-fvisibility=hidden", "-ffunction-sections", "-fdata-sections")
    add_ldflags("-Wl,--gc-sections", "-Wl,--exclude-libs,ALL", "-Wl,--as-needed")
end

-- Security hardening flags. -pie / -z relro are ELF; Mach-O PIE is the
-- default and clang errors on unused -pie with -Werror.
if is_plat("linux") then
    add_cxflags("-fstack-protector-strong")
    if is_mode("release") then
        add_cxflags("-D_FORTIFY_SOURCE=2")
    end
    add_cxflags("-fPIE")
    add_ldflags("-pie", "-Wl,-z,relro,-z,now")
elseif is_plat("macosx") then
    -- Xcode 16 / MacOSX15.5 SDK gates libc++ stop_token/jthread behind
    -- _LIBCPP_ENABLE_EXPERIMENTAL (enabled by default in Xcode 26+).
    add_defines("_LIBCPP_ENABLE_EXPERIMENTAL")
    add_cxflags("-fstack-protector-strong")
    if is_mode("release") then
        add_cxflags("-D_FORTIFY_SOURCE=2")
    end
end

-- Compiler warnings
if is_plat("windows") then
    set_encodings("utf-8")
    add_defines("_CRT_SECURE_NO_WARNINGS")
    add_cxflags("/W4")
    if is_mode("release") then
        add_cxflags("/WX")
    end
else
    add_cxflags("-Wall", "-Wextra", "-Wpedantic", "-Wconversion", "-Wshadow", "-Werror=return-type")
    if is_mode("release") and not is_plat("android") then
        add_cxflags("-Werror")
    end
end

-- Clang embeds the header mtime in precompiled headers; when ccache serves a
-- PCH built from an earlier checkout (android CI, local host clang), clang
-- aborts with "file ... has been modified since the precompiled header was
-- built". Drop the timestamp so cached PCHs stay valid across checkouts.
add_cxflags("-Xclang", "-fno-pch-timestamp", {tools = {"clang"}, force = true})

-- Native-ISA tuning (linux desktop only): detect the build host's SIMD
-- support so we can drop ncnn x86 kernel dispatch variants this CPU could
-- never execute (shrinks every host binary by several MB), and raise our own
-- code baseline to match. Resulting binaries assume an AVX2-class CPU
-- (Haswell 2013+); build redistributable binaries with: xmake f --native_isa=n
option("native_isa")
    set_default(true)
    set_showmenu(true)
    set_description("Tune desktop builds for the build host's SIMD support")
option_end()

-- The description scope cannot run processes or read files, so host probing
-- happens in this rule's on_load, which runs with full API access.
rule("upix.host_isa")
    on_load(function (target)
        if target:plat() == "macosx" and os.host() ~= "macosx" then
            raise("cross-compiling macosx from %s is unsupported: ncnn requires moltenvk/xcodebuild and macOS SDK frameworks not shipped with zig cc", os.host())
        end
        if not has_config("native_isa") then return end
        if os.host() ~= "linux" or os.arch() ~= "x86_64" or target:plat() ~= "linux" or target:arch() ~= "x86_64" then return end
        -- try's return protocol differs between scopes; assign via closure instead.
        local flags
        try {
            function ()
                flags = os.iorun("grep -m1 '^flags' /proc/cpuinfo")
            end,
            catch {
                function () flags = nil end
            }
        }
        if type(flags) ~= "string" then return end
        local padded = " " .. flags:gsub("%s+", " ") .. " "
        local function has(flag)
            return padded:find(" " .. flag .. " ", 1, true) ~= nil
        end
        if has("avx2") and has("fma") then
            -- x86-64-v3 = AVX2+FMA+F16C+BMI baseline; portable across modern
            -- CPUs while letting the compiler emit FMA/F16C without pinning.
            target:add("cxflags", "-march=x86-64-v3")
        end
    end)
rule_end()

-- Optional UPX packing of desktop executables, opt in with: xmake f --upx=y
-- Intended for distribution builds: shrinks upix-cli ~15.9M -> ~7.9M
-- (+46 ms per launch). Never packs debug binaries, shared libs, or android.
option("upx")
    set_default(false)
    set_showmenu(true)
    set_description("Pack linux release executables with UPX after build")
option_end()

rule("upix.upx")
    after_build(function (target)
        if not has_config("upx") then return end
        if os.host() ~= "linux" or os.arch() ~= "x86_64" or target:plat() ~= "linux" or target:arch() ~= "x86_64" then return end
        if get_config("mode") ~= "release" or target:kind() ~= "binary" then return end
        import("lib.detect.find_tool")
        local upx = find_tool("upx")
        if not upx then
            raise("xmake f --upx=y but upx was not found in PATH")
        end
        local bin = target:targetfile()
        -- Rebuilds rerun after_build; upx refuses to pack an already-packed
        -- file, so probe first (-l fails on a plain ELF).
        local listed
        try {
            function () listed = os.iorunv(upx.program, {"-l", bin}) end,
            catch { function () listed = nil end }
        }
        if type(listed) == "string" and #listed > 0 then return end
        os.execv(upx.program, {"-q", bin})
    end)
rule_end()

-- Optional AVIF codecs, opt in with: xmake f --avif-encoder=y --avif-decoder=y
-- (Android: ./gradlew -Pupix.avifEncoder=true -Pupix.avifDecoder=true, or
-- `xmake apk --avif` / `xmake native --avif`).
-- Encoder (libavif+aom) enables standalone/on-device AVIF output
-- (+~4.9 MB arm64 .so / +~2.4 MB compressed APK, measured 2026-08-26);
-- decoder (libavif+dav1d) enables native AVIF input decode — e.g. AVIF
-- inputs below Android 12 (+~0.9 MB / +~0.4 MB). The default build stays
-- lean: the host dlopens the system libavif at runtime, Android reports
-- AVIF encode unavailable and input decode keeps the platform BitmapFactory.
option("avif-encoder")
    set_default(false)
    set_showmenu(true)
    set_description("Link libavif+aom for AVIF encoding (default: dlopen system libavif)")
option_end()

option("avif-decoder")
    set_default(false)
    set_showmenu(true)
    set_description("Link libavif+dav1d for AVIF decoding (default: dlopen/system decode)")
option_end()

-- TIFF codec: enabled on host builds, opt-in on Android to keep APK size bounded.
if is_plat("android") then
    option("tiff")
        set_default(false)
        set_showmenu(true)
        set_description("Link libtiff for TIFF decode/encode on Android (opt-in to bound APK size)")
    option_end()
else
    option("tiff")
        set_default(true)
        set_showmenu(true)
        set_description("Link libtiff for TIFF decode/encode")
    option_end()
end

option("gui")
    set_default(true)
    set_showmenu(true)
    set_description("Enable Desktop GUI targets and SDL3/ImGui dependencies")
option_end()

-- ncnn package: "auto" lets its install script probe the host CPU and skip
-- compiling kernel variants it could never dispatch to ("all" = upstream).
local ncnn_x86_isa = (has_config("native_isa") and is_plat("linux") and is_arch("x86_64") and not is_cross()) and "auto" or "all"

-- Pin to 20260526 (upstream's newest release). Upstream ncnn vendors glslang
-- as a submodule; glslang-nihui (the xrepo package of that fork) has no
-- 20260526 release, so the vendored ncnn package maps 20260526 onto
-- glslang-nihui 20260113 — ncnn 20260526's submodule is the exact commit
-- (fe88f421) that glslang-nihui 20260113 pins, so the pairing is identical
-- to a native release. Runtime ncnn looks up a frozen SPIR-V pack and does
-- not link glslang.
-- dump-spirv (glslang-linked ncnn) generates share/core/spirv_pack.bin if missing.
-- Desktop builds use ncnn's built-in minimal omp runtime (simpleomp): host
-- binaries (release tarballs, dump-spirv) run directly with no rpath into
-- xmake package dirs, so the real libomp shared runtime must not be a
-- dependency. Android keeps real libomp (packaged inside the APK).
add_requires("ncnn~runtime 20260526", {configs = {vulkan = true, online_spirv = false, overlay_rev = "2", x86_isa = ncnn_x86_isa, simpleomp = not is_plat("android")}})
-- Version policy (component audit 2026-09-15): anything statically embedded
-- in the Android APK must not resolve to a silently ancient version — xrepo
-- ships libwebp 1.3.0 to this day (missing the CVE-2023-4863 fix), which the
-- APK embedded for months. Security-relevant embeds get a floor pin that
-- turns an unresolvable floor into a loud failure; the libwebp manifest is
-- vendored into the upix-local repo (packages/l/libwebp) because xrepo
-- upstream stopped at 1.3.0. yyjson gets an exact pin: statically embedded
-- on both platforms for manifest/config/prefs JSON parsing. libpng/libjpeg/
-- libsodium/libdeflate stay unpinned — host builds link rolling system libs
-- (libjpeg's IJG 9f vs turbo 3.x version lines are not even comparable), and
-- none of them is currently behind a security fix.
-- libwebpmux: XMP marker chunks for WebP outputs (image.cpp post-mux).
add_requires("libwebp >=1.6.0", {configs = {libwebpmux = true}})
add_requires("libpng", "libjpeg", "libsodium")
add_requires("yyjson 0.13.0")
add_requires("libdeflate", {system = is_plat("linux") and not is_cross()})
-- libtiff: security floor >=4.5.1 (CVE fixes + thread-safe TIFFOpenOptions);
-- zlib enables Deflate-compressed TIFFs while unused codecs (JBIG/LZMA/LERC/
-- ZSTD/WebP-in-TIFF) remain disabled.
if has_config("tiff") then
    add_requires("libtiff >=4.5.1", {configs = {zlib = true, jpeg = false, zstd = false, webp = false}})
end
-- One libavif require with the merged codec set (aom/dav1d) so both options
-- share a single package install. Must stay in table-config form: variadic
-- configs get swallowed (see libwebp note above / memory of the SR work).
if has_config("avif-encoder") or has_config("avif-decoder") then
    local avif_codec_configs = {}
    if has_config("avif-encoder") then
        avif_codec_configs.aom = true
    end
    if has_config("avif-decoder") then
        avif_codec_configs.dav1d = true
    end
    add_requires("libavif", {configs = avif_codec_configs})
end
if is_plat("android") then
    add_requires("libomp")
end

if not is_plat("android") then
    if not is_cross() then
        add_requires("ncnn~glslang 20260526", {configs = {vulkan = true, online_spirv = true, skip_device_defines = true, portable_coopmat_define = true, portable_subgroup_define = true, overlay_rev = "2", x86_isa = ncnn_x86_isa, simpleomp = true}})
    end
    add_requires("qr-code-generator-cpp")
    add_requires("cli11")
    add_requires("libcurl")
    -- Test-only oracle: cli/tests/test_model_downloader.cpp hashes with
    -- OpenSSL EVP on purpose, so the libsodium sha256 in model_downloader is
    -- cross-validated against an independent implementation. Production code
    -- must not add new OpenSSL includes.
    add_requires("openssl")
    add_requires("libzip")
    if has_config("gui") then
        add_requires("libsdl3")
        add_requires("imgui v1.92.9+b-docking", {configs = {sdl3 = true, vulkan = true, freetype = true, wchar32 = true}})
    end
end

-- share/ declares upix-core (and its android-side SPIR-V pack hook); tools/
-- declares dump-spirv and the host-side hook on upix-core. Each hook is scoped
-- to its own platform, so this order is not load-bearing — but keep share/
-- first: upix-core must exist before anything depends on it.
add_moduledirs("xmake")
includes("xmake/tasks.lua")
includes("share")
if is_plat("android") then
    includes("apps")
else
    includes("share/perf", "cli", "tools")
    if has_config("gui") then
        includes("desktop")
    end
end
