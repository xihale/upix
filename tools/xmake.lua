-- Host-only SPIR-V dumper. Links the glslang-enabled ncnn variant; runtime
-- targets use the overlay with online_spirv=false. The pack is a build
-- artifact (gitignored *.bin): dump it when share/core/spirv_pack.bin is missing.
local spirv_pack = path.join(os.projectdir(), "share/core/spirv_pack.bin")

if not is_cross() then
    target("dump-spirv")
        set_kind("binary")
        set_default(false)
        add_rules("upix.host_isa", "upix.upx")
        add_packages("ncnn~glslang", "libdeflate")
        add_includedirs("$(projectdir)/share")
        add_files("dump_spirv.cpp")
        if is_plat("linux", "bsd") then
            add_syslinks("dl")
        end
    target_end()
end

-- Standalone performance-probe CLI. Kept out of upix-cli so the shipped CLI
-- stays lean; probes are developer/tuning tooling. Target name differs from
-- share/perf's static lib "upix-perf"; set_basename restores the natural
-- binary name, so it lands next to upix-cli as build/<plat>/<arch>/<mode>/upix-perf.
target("upix-perf-tool")
    set_kind("binary")
    set_basename("upix-perf")
    add_rules("upix.host_isa")

    -- Single source of truth: root xmake.lua's set_version() feeds --version,
    -- same mechanism as cli_app.cpp.
    on_load(function (target)
        import("core.project.project")
        target:add('defines', 'UPIX_VERSION="v' .. project.version() .. '"')
    end)

    add_deps("upix-core", "upix-perf")
    add_packages("ncnn~runtime", "cli11")
    add_includedirs("$(projectdir)/share")
    add_files("upix_perf_main.cpp")
    -- Reuse the cli target's PCH (std + CLI11 + ncnn): upix_perf_main pulls
    -- the exact same pinned external header set.
    set_pcxxheader("$(projectdir)/cli/pch.hpp")

    if is_plat("linux", "bsd") then
        add_syslinks("dl")  -- NVML is dlopen'd at runtime by share/perf probes
    end

target("upix-core")
    on_load(function (target)
        local cross = target:plat() ~= os.host() or target:arch() ~= os.arch()
        if not target:is_plat("android") and not cross then
            target:add("deps", "dump-spirv")
        end
    end)
    -- Host counterpart of share/xmake.lua's android-scoped hook: generate the
    -- pack with the freshly built dump-spirv when it is missing, and bump
    -- spirv_pack.S's mtime so .incbin re-reads it. Cross-compiled non-android
    -- targets (e.g. mingw or linux-arm64) spawn an isolated host xmake just
    -- like android because a cross binary cannot run on the build host.
    before_build(function (target)
        if target:is_plat("android") then return end
        local need_regen = not os.isfile(spirv_pack)
        if not need_regen then
            local pack_mtime = os.mtime(spirv_pack)
            local inputs = {
                path.join(os.projectdir(), "share", "core", "gpu_precision.hpp"),
                path.join(os.projectdir(), "share", "core", "vulkan_shaders.hpp"),
                path.join(os.projectdir(), "tools", "dump_spirv.cpp"),
                path.join(os.projectdir(), "packages", "n", "ncnn", "xmake.lua"),
            }
            for _, src in ipairs(inputs) do
                if os.isfile(src) and os.mtime(src) > pack_mtime then
                    need_regen = true
                    break
                end
            end
        end
        if need_regen then
            local cross = target:plat() ~= os.host() or target:arch() ~= os.arch()
            if cross then
                print("generating " .. spirv_pack)
                local cfgdir = path.join(os.projectdir(), ".xmake", "host")
                os.mkdir(cfgdir)
                local envs = {XMAKE_CONFIGDIR = cfgdir}
                os.execv(os.programfile(), {
                    "config", "-P", os.projectdir(), "-p", os.host(), "-a", os.arch(),
                    "-m", "release", "--yes"
                }, {envs = envs})
                os.execv(os.programfile(), {
                    "build", "-P", os.projectdir(), "dump-spirv"
                }, {envs = envs})
                local bin = path.join(os.projectdir(), "build", os.host(), os.arch(), "release", "dump-spirv")
                assert(os.isfile(bin), "dump-spirv missing: " .. bin)
                os.execv(bin, {spirv_pack})
            else
                import("core.project.project")
                local dump = project.target("dump-spirv")
                assert(dump, "dump-spirv target missing")
                local bin = dump:targetfile()
                assert(os.isfile(bin), "dump-spirv missing: " .. tostring(bin) .. " (expected from upix-core dep)")
                print("generating " .. spirv_pack)
                os.execv(bin, {spirv_pack})
            end
        end
        -- The pack reaches the binary through .incbin inside spirv_pack.S,
        -- which xmake's dependency scan cannot see: after regenerating the
        -- pack, every target would keep linking the OLD shaders until the .S
        -- happened to recompile. Rewrite it (same bytes) to bump its mtime so
        -- the assembler reruns whenever the bin is newer.
        local spirv_pack_s = path.join(os.scriptdir(), "..", "share", "core", "spirv_pack.S")
        if os.mtime(spirv_pack) > os.mtime(spirv_pack_s) then
            local source = io.readfile(spirv_pack_s)
            io.writefile(spirv_pack_s, source)
            print("bumping " .. spirv_pack_s .. " for regenerated SPIR-V pack")
        end
    end)
