-- Desktop GUI target (SDL3 + Vulkan + Dear ImGui, direct linkage to share/).
target("upix")
    set_kind("binary")
    add_rules("upix.host_isa", "upix.upx")

    on_load(function (target)
        import("core.project.project")
        local ver = os.getenv("UPIX_VERSION")
        if not ver or ver == "" then
            ver = project.version()
        end
        target:add("defines", 'UPIX_VERSION="' .. ver .. '"')
        local assets = path.join(os.scriptdir(), "assets")
        target:add("defines", 'FIXTURE_DIR="' .. assets:gsub("\\", "/") .. '"')
    end)

    add_deps("upix-core")
    add_packages("libsdl3", "imgui", "ncnn~runtime", "libwebp", "libpng", "libjpeg",
                 "libdeflate", "yyjson", "qr-code-generator-cpp", "libsodium", "libcurl", "libzip")
    if has_config("avif-encoder") or has_config("avif-decoder") then
        add_packages("libavif")
    end
    if has_config("tiff") then
        add_packages("libtiff")
    end

    if is_plat("linux", "bsd") then
        add_syslinks("vulkan", "dl", "pthread")
    elseif is_plat("windows", "mingw") then
        add_syslinks("vulkan-1", "ws2_32", "iphlpapi", "advapi32")
    elseif is_plat("macosx") then
        add_frameworks("CoreFoundation")
        -- SDL3's Cocoa Vulkan loader resolves vkGetInstanceProcAddr via
        -- dlsym(RTLD_DEFAULT, ...) when no dynamic loader dylib is present;
        -- force-pull it from static libMoltenVK.a and preserve it across -dead_strip.
        add_ldflags("-Wl,-u,_vkGetInstanceProcAddr", "-Wl,-export_dynamic", {force = true})
    end

    -- Minimal mingw toolchains (e.g. zig cc) do not ship libvulkan-1.a;
    -- synthesize a PE import library from Vulkan headers so the binary links
    -- cleanly against the runtime vulkan-1.dll on Windows.
    on_config(function (target)
        if not target:is_plat("mingw") then
            return
        end
        if os.is_host("windows") and get_config("toolchain") ~= "zigcc" then
            return
        end
        import("lib.detect.find_library")
        local linkdirs = table.wrap(target:get("linkdirs"))
        for _, pkg in pairs(target:pkgs() or {}) do
            table.join2(linkdirs, table.wrap(pkg:get("linkdirs")))
        end
        if #linkdirs > 0 and find_library("vulkan-1", linkdirs, {plat = "mingw"}) then
            return
        end

        local seen_dirs = {}
        local hdrs = {}
        local function add_include_dir(dir)
            if not dir or seen_dirs[dir] then return end
            seen_dirs[dir] = true
            for _, name in ipairs({"vulkan/vulkan_core.h", "vulkan/vulkan_win32.h"}) do
                local p = path.join(dir, name)
                if os.isfile(p) then
                    table.insert(hdrs, p)
                end
            end
        end
        for _, dir in ipairs(table.wrap(target:get("includedirs"))) do add_include_dir(dir) end
        for _, dir in ipairs(table.wrap(target:get("sysincludedirs"))) do add_include_dir(dir) end
        for _, pkg in pairs(target:pkgs() or {}) do
            for _, dir in ipairs(table.wrap(pkg:get("includedirs"))) do add_include_dir(dir) end
            for _, dir in ipairs(table.wrap(pkg:get("sysincludedirs"))) do add_include_dir(dir) end
            local vh = pkg.dep and pkg:dep("vulkan-headers")
            if vh then
                add_include_dir(vh:installdir("include"))
            end
        end
        assert(#hdrs > 0, "failed to locate vulkan_core.h / vulkan_win32.h to synthesize libvulkan-1.a")

        local shimdir = path.join(target:autogendir(), "vulkan-shim")
        local implib = path.join(shimdir, "libvulkan-1.a")
        if not os.isfile(implib) then
            local arch_map = {
                x86_64 = "i386:x86-64",
                x64 = "i386:x86-64",
                i386 = "i386",
                x86 = "i386",
                arm64 = "arm64",
                aarch64 = "arm64",
            }
            local machine = arch_map[target:arch()]
            assert(machine, "unsupported mingw arch for vulkan-1 import lib: " .. tostring(target:arch()))

            local syms = {}
            local seen_syms = {}
            for _, h in ipairs(hdrs) do
                local text = io.readfile(h) or ""
                for sym in text:gmatch("VKAPI_CALL%s+(vk[%w_]+)%s*%(") do
                    if not seen_syms[sym] then
                        seen_syms[sym] = true
                        table.insert(syms, sym)
                    end
                end
            end
            table.sort(syms)
            assert(#syms > 0, "no vk* prototypes found in vulkan headers")

            os.mkdir(shimdir)
            local def = path.join(shimdir, "vulkan-1.def")
            io.writefile(def, "LIBRARY vulkan-1.dll\nEXPORTS\n" .. table.concat(syms, "\n") .. "\n")

            import("lib.detect.find_tool")
            local zig = find_tool("zig")
            local dlltool = find_tool("llvm-dlltool") or find_tool("dlltool")
            if zig then
                os.runv(zig.program, {"dlltool", "-m", machine, "-d", def, "-l", implib})
            elseif dlltool then
                os.runv(dlltool.program, {"-m", machine, "-d", def, "-l", implib})
            else
                raise("neither zig nor dlltool found to generate libvulkan-1.a")
            end
        end
        target:add("linkdirs", shimdir)
    end)

    add_includedirs("src", "$(projectdir)/share")
    add_files(
        "src/main.cpp",
        "src/app/clipboard.cpp",
        "src/app/vk_backend.cpp",
        "src/app/vk_driver_scope.cpp",
        "src/app/vk_texture.cpp",
        "src/app/vk_texture_decode.cpp",
        "src/app/notice_toast.cpp",
        "src/app/image_scale.cpp",
        "src/app/audit_runner.cpp",
        "src/app/window_assets.cpp",
        "src/app_state.cpp",
        "src/app_state/prefs.cpp",
        "src/app_state/inputs.cpp",
        "src/app_state/jobs.cpp",
        "src/app_state/models.cpp",
        "src/app_state/host.cpp",
        "src/i18n.cpp",
        "src/views/shell.cpp",
        "src/views/workbench.cpp",
        "src/views/workbench/stage_overlays.cpp",
        "src/views/workbench/filmstrip_dock.cpp",
        "src/views/workbench/model_picker_modal.cpp",
        "src/views/workbench/inspector.cpp",
        "src/views/workbench/inspector/presets.cpp",
        "src/views/workbench/inspector/model.cpp",
        "src/views/workbench/inspector/output.cpp",
        "src/views/workbench/inspector/export.cpp",
        "src/views/models.cpp",
        "src/views/host.cpp",
        "src/views/host/widgets.cpp",
        "src/views/host/ip_menu.cpp",
        "src/views/host/pairing_modal.cpp",
        "src/views/host/hero_card.cpp",
        "src/views/host/trusted_devices.cpp",
        "src/views/host/activity_log.cpp",
        "src/views/settings.cpp",
        "src/views/settings/engine.cpp",
        "src/views/settings/encoding.cpp",
        "src/views/settings/appearance.cpp",
        "src/views/settings/diagnostics.cpp",
        "src/views/settings/about.cpp"
    )
    set_targetdir("$(projectdir)/desktop/build")
    -- Vendored nanosvg headers trip GCC's -Wmaybe-uninitialized false positive
    -- (nanosvg.h nsvg__parseTransform t[6]) under global -Werror; weaken it for
    -- this TU only so the vendored header stays pristine. The flag is gcc-only;
    -- clang (xmake f --toolchain=clang) would reject it under -Werror.
    add_files("src/ui/icon_svg.cpp", {force = {cxxflags = "-Wno-maybe-uninitialized"}})
    add_cxflags("-Wno-unknown-warning-option", {tools = {"clang"}, force = true})
    -- std + SDL3 + imgui PCH (see src/pch.hpp): cold-build CPU of this
    -- target measured ~10% lower; per-view TU latency drops with it.
    set_pcxxheader("src/pch.hpp")

-- Headless AppState & job lifecycle test
target("test_app_state_jobs")
    set_kind("binary")
    -- Built via `xmake tests` / `xmake test` (see cli/xmake.lua note).
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_deps("upix-core")
    add_packages("ncnn~runtime", "libwebp", "libpng", "libjpeg", "libdeflate",
                 "yyjson", "libsodium", "libcurl", "libzip")
    if has_config("avif-encoder") or has_config("avif-decoder") then
        add_packages("libavif")
    end
    if has_config("tiff") then
        add_packages("libtiff")
    end
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    add_includedirs("src", "$(projectdir)/share")
    add_files("tests/test_app_state_jobs.cpp",
              "src/app_state.cpp",
              "src/app_state/prefs.cpp",
              "src/app_state/inputs.cpp",
              "src/app_state/jobs.cpp",
              "src/app_state/models.cpp",
              "src/app_state/host.cpp",
              "src/i18n.cpp")
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless Geist math, slider magnet, DPI snap & motion spring test
target("test_gui_math_and_motion")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_packages("imgui")
    add_includedirs("src")
    -- drawIcon (icons.hpp) inline-calls svg::drawSvgIconIfAvailable, so this
    -- TU has to be linked into the test as well.
    add_files("tests/test_gui_math_and_motion.cpp", "src/i18n.cpp", "src/ui/icon_svg.cpp")
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless model view helpers test (catalog source registry & error card slots)
target("test_views_models")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_packages("imgui")
    add_includedirs("src", "$(projectdir)/share")
    add_files("tests/test_views_models.cpp", "src/i18n.cpp", "src/ui/icon_svg.cpp")
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless GUI texture-budget test: CPU-side downscale caps & no full-res
-- RGBA intermediate before a Vulkan upload (no GPU/display needed).
target("test_gui_image_scale")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_includedirs("src")
    add_files("tests/test_gui_image_scale.cpp", "src/app/image_scale.cpp")
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless engine-lifecycle test (core/distributed/engine_lifecycle): the
-- Coordinator's idle-release policy, driven by an injected fake engine factory
-- and a fake clock (no ncnn, no Vulkan, no model files).
target("test_engine_lifecycle")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_deps("upix-core")
    add_packages("ncnn~runtime", "libwebp", "libpng", "libjpeg", "libdeflate")
    if has_config("tiff") then
        add_packages("libtiff")
    end
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    add_includedirs("src", "$(projectdir)/share")
    add_files("tests/test_engine_lifecycle.cpp")
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless scaled-decode test (utils/image): decoding capped at a target
-- longest edge must bound both the dimension and the cost — JPEG via libjpeg
-- DCT scale factors, PNG/WebP via a post-decode box downsample.
target("test_image_scaled_decode")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_deps("upix-core")
    add_packages("ncnn~runtime", "libwebp", "libpng", "libjpeg", "libdeflate")
    if has_config("tiff") then
        add_packages("libtiff")
    end
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    add_includedirs("src", "$(projectdir)/share")
    add_files("tests/test_image_scaled_decode.cpp", "src/app/image_scale.cpp")
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless clipboard codec test (PNG passthrough, JPEG/WebP -> PNG re-encode, RGBA conversion)
target("test_clipboard")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_deps("upix-core")
    add_packages("ncnn~runtime", "libwebp", "libpng", "libjpeg", "libdeflate")
    if has_config("tiff") then
        add_packages("libtiff")
    end
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    add_includedirs("src", "$(projectdir)/share")
    add_files("tests/test_clipboard.cpp")
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Diagnostic probe (NOT a suite test; needs a real GPU + a model file):
-- decomposes the coordinator idle-wake rebuild path and compares full engine
-- recreate against keep-the-object unload/load cycles. Build explicitly:
--   xmake build -y probe_engine_rebuild
--   desktop/build/tests/probe_engine_rebuild <models-dir>/Real-CUGAN-denoise-x2.param
target("probe_engine_rebuild")
    set_kind("binary")
    set_default(false)
    add_deps("upix-core")
    add_packages("ncnn~runtime", "libwebp", "libpng", "libjpeg", "libdeflate")
    if has_config("tiff") then
        add_packages("libtiff")
    end
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    add_includedirs("src", "$(projectdir)/share")
    add_files("tests/probe_engine_rebuild.cpp")
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Deep-idle release of the process-global Vulkan stack (policy + lifecycle):
-- pure part runs everywhere; the GPU part skips loudly without device+models.
target("test_gpu_deep_idle")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_deps("upix-core")
    add_packages("ncnn~runtime", "libsodium", "libwebp", "libpng", "libjpeg", "libdeflate")
    if has_config("tiff") then
        add_packages("libtiff")
    end
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    add_includedirs("src", "$(projectdir)/share")
    add_files("tests/test_gpu_deep_idle.cpp")
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless i18n locale detection, BCP-47 normalization & translation parity test
target("test_i18n")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_includedirs("src")
    add_files("tests/test_i18n.cpp", "src/i18n.cpp")
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless diagnostic logger sink (ring buffer, rotation, SGR strip) & report formatting test
target("test_diagnostics")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_includedirs("src", "$(projectdir)/share")
    add_files("tests/test_diagnostics.cpp")
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless desktop event-loop wait policy & minimized/restore state test
target("test_event_wait_policy")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_includedirs("src")
    add_files("tests/test_event_wait_policy.cpp")
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless texture upload helpers test (staging offset alignment & output path cache)
target("test_texture_upload_helpers")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_includedirs("src")
    add_files("tests/test_texture_upload_helpers.cpp")
    if is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Headless Vulkan driver scoping & fallback policy test (Linux ICD discovery,
-- Windows manifest classification, override preservation, RAII env restore,
-- and unscoped retry orchestration; no GPU/SDL/Vulkan runtime needed).
target("test_vk_driver_scope")
    set_kind("binary")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    add_includedirs("src")
    add_files("tests/test_vk_driver_scope.cpp", "src/app/vk_driver_scope.cpp")
    if is_plat("windows", "mingw") then
        add_syslinks("advapi32")
    elseif is_plat("macosx") then
        add_frameworks("CoreFoundation")
    end
    set_targetdir("$(projectdir)/desktop/build/tests")

-- Architectural conformance lint (spec 2026-11-14 ③): fails the suite when
-- code bypasses the control-library contracts — cursor decisions (R1),
-- Escape handling (R2), hand-rolled outside-click dismissal (R3) — see
-- tests/lint_ui.sh. Script target: nothing to compile, rules are rg scans.
-- R4 (registry completeness) lands after the matrix registry merges.
target("test_ui_lint")
    set_kind("phony")
    set_default(false)
    add_tests("default", {rundir = "$(projectdir)"})
    on_run(function ()
        -- `xmake run` path. The script self-locates the repo root, so any cwd works.
        os.execv("bash", {path.join(os.scriptdir(), "tests", "lint_ui.sh")})
    end)
    -- `xmake test` execs the target binary by default; a script target has no
    -- product, so hook the suite gate here instead (boolean = pass/fail).
    on_test(function (target, opt)
        local script = path.join(os.scriptdir(), "tests", "lint_ui.sh")
        return os.execv("bash", {script}, {try = true}) == 0
    end)
