-- CLI target. Models are NOT bundled with the binary: they are distributed
-- via the GitHub "models" release and fetched with `upix model download`
-- (or imported locally with `upix model import`).
target("upix-cli")
    set_kind("binary")
    add_rules("upix.host_isa", "upix.upx")

    -- Single source of truth: root xmake.lua's set_version() feeds the
    -- CLI11 --version output via UPIX_VERSION (cli_app.cpp). The
    -- project module is script-scope only, hence on_load. Optional codec
    -- builds append their capabilities so `upix --version` says whether
    -- AVIF is linked in or dlopen'd at runtime.
    on_load(function (target)
        import("core.project.project")
        local ver = os.getenv("UPIX_VERSION")
        if not ver or ver == "" then
            ver = project.version()
        end
        local caps = ""
        if has_config("avif-encoder") then
            caps = caps .. " +avif-encoder"
        end
        if has_config("avif-decoder") then
            caps = caps .. " +avif-decoder"
        end
        if caps == "" then
            caps = " avif:system-dlopen"
        end
        target:add('defines', 'UPIX_VERSION="v' .. ver .. caps .. '"')
    end)

    add_deps("upix-core")
    add_packages("ncnn~runtime", "libwebp", "qr-code-generator-cpp", "cli11", "libsodium", "libcurl", "libzip")
    if has_config("avif-encoder") or has_config("avif-decoder") then
        add_packages("libavif")
    end
    if has_config("tiff") then
        add_packages("libtiff")
    end

    add_files(
        "src/main.cpp",
        "src/cli_app.cpp",
        "src/cli_app_upscale.cpp",
        "src/cli_app_model.cpp",
        "src/cli_app_host.cpp",
        "src/cli_app_daemon.cpp",
        "src/cli_app_completions.cpp",
        "src/common.cpp",
        "src/cmd_model.cpp",
        "src/cmd_host.cpp",
        "src/cmd_daemon.cpp",
        "src/cmd_completions.cpp",
        "src/cmd_complete.cpp",
        "src/cmd_process.cpp",
        "src/process_batch.cpp"
    )
    -- std + CLI11 + ncnn PCH (see pch.hpp): these pinned external headers
    -- were re-parsed on every TU of this target.
    set_pcxxheader("pch.hpp")

-- ── Host test binaries ───────────────────────────────────────────────────────
-- Single source of truth: one standalone test = one cli/tests/test_*.cpp (own
-- main, plain CHECK/abort, no framework). The target list is discovered on the
-- filesystem here (declaring one target per file, plus its HOST_TEST_SPECS
-- entry) — adding a test file registers it for `xmake tests` / `xmake test`.
local host_test_targets = {}
for _, file in ipairs(os.files(path.join(os.projectdir(), "cli/tests/test_*.cpp"))) do
    table.insert(host_test_targets, path.basename(file))
end
table.sort(host_test_targets)

-- Package sets shared by several test binaries.
local TEST_CODEC_PKGS = {"libwebp", "libpng", "libjpeg", "libdeflate"}
local TEST_ENGINE_PKGS = {"ncnn~runtime", "libsodium", "libwebp", "libpng", "libjpeg", "libdeflate", "yyjson"}
if has_config("tiff") then
    table.insert(TEST_CODEC_PKGS, "libtiff")
    table.insert(TEST_ENGINE_PKGS, "libtiff")
end

local HOST_TEST_SPECS = {
    test_crypto = {deps = {"upix-core"}, packages = {"libsodium"}},
    test_protocol = {deps = {"upix-core"}},
    test_distributed_session = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}},
    test_coordinator_pump = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}},
    test_serve_daemon_control = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_sr_marker = {deps = {"upix-core"}, packages = TEST_CODEC_PKGS, avif = true, syslinks = {"dl"}},
    test_exif = {deps = {"upix-core"}, packages = TEST_CODEC_PKGS, avif = true, syslinks = {"dl"}},
    test_metadata_passthrough = {deps = {"upix-core"}, packages = TEST_CODEC_PKGS, avif = true, syslinks = {"dl"}},
    test_gpu_precision = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_ncnn_cstep_contract = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_ncnn_band_prefix = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_ncnn_pipeline_helpers = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_model_downloader = {
        -- share/core/model_downloader.cpp compiles in directly; openssl is
        -- the independent sha256 oracle its libsodium implementation is
        -- cross-checked against (see root xmake.lua).
        packages = {"libcurl", "openssl", "libzip", "yyjson", "libsodium"},
        includedirs = {"$(projectdir)/share"},
        extra_files = {"$(projectdir)/share/core/model_downloader.cpp"},
    },
    test_processing_config = {
        deps = {"upix-core"},
        packages = {"ncnn~runtime", "libwebp", "qr-code-generator-cpp", "cli11", "libsodium", "libcurl", "libzip"},
        avif = true,
        includedirs = {"$(projectdir)/cli/src", "$(projectdir)/share"},
        extra_files = {"$(projectdir)/cli/src/common.cpp"},
    },
    test_machine_events = {
        -- Compiles cli/src/common.cpp in (like test_processing_config):
        -- json_escape / build_connection_card / event formatters live there.
        deps = {"upix-core"},
        packages = {"ncnn~runtime", "libwebp", "qr-code-generator-cpp", "cli11", "libsodium", "libcurl", "libzip", "yyjson"},
        avif = true,
        includedirs = {"$(projectdir)/cli/src", "$(projectdir)/share"},
        extra_files = {"$(projectdir)/cli/src/common.cpp"},
    },
    test_cli_complete_and_batch_errors = {
        deps = {"upix-core"},
        packages = {"ncnn~runtime", "libwebp", "qr-code-generator-cpp", "cli11", "libsodium", "libcurl", "libzip", "yyjson"},
        avif = true,
        syslinks = {"dl"},
        includedirs = {"$(projectdir)/cli/src", "$(projectdir)/share"},
        extra_files = {
            "$(projectdir)/cli/src/cli_app.cpp",
            "$(projectdir)/cli/src/cli_app_upscale.cpp",
            "$(projectdir)/cli/src/cli_app_model.cpp",
            "$(projectdir)/cli/src/cli_app_host.cpp",
            "$(projectdir)/cli/src/cli_app_daemon.cpp",
            "$(projectdir)/cli/src/cli_app_completions.cpp",
            "$(projectdir)/cli/src/common.cpp",
            "$(projectdir)/cli/src/cmd_model.cpp",
            "$(projectdir)/cli/src/cmd_host.cpp",
            "$(projectdir)/cli/src/cmd_daemon.cpp",
            "$(projectdir)/cli/src/cmd_completions.cpp",
            "$(projectdir)/cli/src/cmd_complete.cpp",
            "$(projectdir)/cli/src/cmd_process.cpp",
            "$(projectdir)/cli/src/process_batch.cpp",
        },
    },
    test_model_catalog = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_model_scene = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_image_avif = {deps = {"upix-core"}, packages = TEST_CODEC_PKGS, avif = true, syslinks = {"dl"}},
    test_image_tiff_bmp = {deps = {"upix-core"}, packages = TEST_CODEC_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_bit_depth_16 = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share", "$(projectdir)/apps/app/src/main/cpp"}},
    test_image_resize = {deps = {"upix-core"}, packages = TEST_CODEC_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_image_alpha_codecs = {deps = {"upix-core"}, packages = TEST_CODEC_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_animated_codecs = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_batch_paths = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_batch_resize_offload = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_gpu_batch_codec_budgets = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_tile_band_pipeline = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_tta_and_double_upscale = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_worker_pool = {includedirs = {"$(projectdir)/share"}},
    test_gpu_tta_pipeline = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Header-only geometry contract: needs the real tile layout, so it links
    -- upix-core (compute_tile_layout) rather than duplicating the layout loop.
    test_band_geometry = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_tile_u8_gpu_route = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    test_tile_optimizer = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Streaming row-band output: pipeline sink contract + StreamingImageEncoder
    -- (share/utils/streaming_encoder.cpp, compiled into upix-core) band parity
    -- vs the whole-frame writers.
    -- The GPU queue-tier section skips loudly without a Vulkan device + model.
    test_streaming_encode = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Batch-core streaming fusion: run_batch must match the single-image
    -- streaming path byte-for-byte (XMP aside), keep the whole-frame fallback
    -- for WebP/alpha-bypass, honor overwrite+backup ordering, and clean staged
    -- files on failure. Model sections skip loudly without a model.
    test_batch_streaming = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Device test skeleton: needs a real Vulkan device and a model; skips loudly
    -- (exit 0, reason printed) when either is missing.
    test_gpu_band_pipeline = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Batch vs single-tile GPU parity: verifies process_batch matches process
    -- on a real Vulkan device for non-prepadding models (skips loudly when
    -- GPU or model is absent).
    test_gpu_batch_parity = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Async 2-deep Vulkan float stream: env budget caching, 2-worker watchdog
    -- submitter, sync fallback, and Vulkan FIFO/batch/lifecycle/fault tests.
    test_gpu_float_stream = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Per-VulkanDevice submit mutex registry and concurrent shared-device engine tests.
    test_gpu_device_submit_mutex = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Retry classification (pure): the transient/stall decision table + the
    -- UPIX_GPU_RETRY_MAX / UPIX_GPU_SUBMIT_WATCHDOG_SECS parsing. No GPU.
    test_gpu_retry_classifier = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Device end-to-end for the device-loss recovery: real GPU + models + the
    -- CLI binary; skips loudly when any is missing. Drives the test-only
    -- injections (UPIX_TEST_INJECT_VK_LOST / UPIX_TEST_INJECT_SUBMIT_STALL)
    -- through the actual `upix-cli` process.
    test_gpu_retry_recovery = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Blob allocator budget cap: pure budget-resolution checks + allocator
    -- cap/reuse/clear behavior on a real device (skips loudly without one).
    test_gpu_blob_budget = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Multi-GPU batch workers: per-GPU VRAM admission, multi-device recovery
    -- planning, and multi-engine work-stealing pipeline dispatch.
    test_multi_gpu_batch = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- GroupNorm Vulkan layer: CPU vs GPU parity for pack1/pack4/pack8,
    -- affine=0/1, 1D/2D/3D, multi-tile command buffers, and shared pipeline reuse.
    test_gpu_groupnorm = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- ncnn OpenMP blocktime and Android CPU powersave / thread-sizing contract.
    test_ncnn_runtime_threading = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- CPU tile pixel-outer layout parity and per-engine scratch buffer reuse / unload release.
    test_ncnn_cpu_tile_layout_reuse = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- GPU deep-idle forced teardown live-engine guard and process memory trim.
    test_gpu_force_release = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- U8 queue runtime pooling, staging retention, trailing band prefix slicing, and batch coalescing.
    test_u8_queue_pool_coalesce = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, avif = true, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Float GPU tile pipeline: band-ring parity, partial trailing bands, pool reuse, unload, and stall detach.
    test_gpu_float_tile_pipeline = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
    -- Vulkan RGB/general layout shaders (HwcToChw, ChwToHwc, HwcU8ToChw, ChwToHwcU8) across tail and multi-WG shapes.
    test_gpu_layout_shaders = {deps = {"upix-core"}, packages = TEST_ENGINE_PKGS, syslinks = {"dl"}, includedirs = {"$(projectdir)/share"}},
}

for _, name in ipairs(host_test_targets) do
    local spec = HOST_TEST_SPECS[name]
    if spec then
        target(name)
            set_kind("binary")
            -- Test binaries are built via `xmake tests` / `xmake test` (both
            -- build-by-name), not by a plain `xmake`: 14 binaries x (own TU
            -- copies + full static relink) used to dominate and stall default
            -- builds, and relink on every upix-core change.
            set_default(false)
            if spec.deps then
                add_deps(spec.deps)
            end
            if spec.packages then
                add_packages(spec.packages)
            end
            if spec.avif and (has_config("avif-encoder") or has_config("avif-decoder")) then
                add_packages("libavif")
            end
            if spec.deps and table.contains(spec.deps, "upix-core") and has_config("tiff") then
                add_packages("libtiff")
            end
            if spec.syslinks and is_plat("linux", "bsd") then
                add_syslinks(spec.syslinks)
            end
            if spec.includedirs then
                add_includedirs(spec.includedirs)
            end
            add_files("$(projectdir)/cli/tests/" .. name .. ".cpp")
            if spec.extra_files then
                add_files(spec.extra_files)
            end
            set_targetdir("$(projectdir)/cli/build")
            add_tests("default", {rundir = "$(projectdir)"})
        target_end()
    end
end

-- File <-> spec drift check. Runs in after_load because the project main chunk
-- is sandboxed (no assert/raise there, only os.files/path/table/string).
after_load(function ()
    local missing = {}
    if #host_test_targets == 0 then
        table.insert(missing, "no cli/tests/test_*.cpp found")
    end
    for _, name in ipairs(host_test_targets) do
        if not HOST_TEST_SPECS[name] then
            table.insert(missing, "cli/tests/" .. name .. ".cpp has no HOST_TEST_SPECS entry in cli/xmake.lua")
        end
    end
    for name in pairs(HOST_TEST_SPECS) do
        if not table.contains(host_test_targets, name) then
            table.insert(missing, "cli/xmake.lua has a HOST_TEST_SPECS entry for " .. name ..
                                  " but cli/tests/" .. name .. ".cpp does not exist")
        end
    end
    if #missing > 0 then
        raise("host test manifest mismatch:\n  " .. table.concat(missing, "\n  "))
    end
end)
