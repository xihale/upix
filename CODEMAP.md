# Upix Codemap

> **Token Guard**: Discovery first (`csearch` MCP `search_code` or `rg -n`), then targeted `read_file` slices (`<= 120-180` lines around hit lines). UI/i18n copy: two-step `rg -l "<text>"` -> `rg -n "<key>"` (do not query localized text in `csearch`). `DESIGN.md` is excluded from `.csearch` (use `rg` or read on demand).

## 1. Architecture & Directory Index

Native targets (**CLI**, **Desktop**, **Android**) share one C++23 core (`share/`). **Web** runs independently in browser via **WebGPU / WebNN / Zig WASM** (`web/` + `wasm/`).

| Module | Paths | Responsibility |
|---|---|---|
| `share/core` | `share/core/{ncnn_engine,tile_processor,batch,config,engine_pool,model_catalog,model_metadata,model_downloader}.*` | ncnn/Vulkan inference, Auto-Tile, model catalog & downloaders, SPIR-V pack (`spirv_pack.*`) |
| `share/core/serve` | `share/core/serve/{daemon,daemon_control}.*` | Warm local-socket daemon (`AF_UNIX` / named pipe) |
| `share/core/distributed` | `share/core/distributed/{coordinator*,crypto_session,protocol,connection_card,identity}.*` | LAN encrypted offload (X25519 + Ed25519 + XSalsa20-Poly1305) |
| `share/utils` | `share/utils/{image*,image_codecs,encoder_options,sr_marker,exif,crypto*,local_socket*,stream_socket}.*` | PNG/JPEG/WebP/AVIF codecs, XMP SR marker, sockets, crypto |
| `cli` | `cli/src/{main,cli_app*,cmd_process,cmd_model,cmd_host,cmd_daemon,process_batch,common}.*` | `upix-cli` command line frontend |
| `desktop` | `desktop/src/{main,app_state*,i18n}.*` · `desktop/src/app/*` · `desktop/src/ui/*` · `desktop/src/views/*` | SDL3 + Vulkan + Dear ImGui desktop app |
| `apps` (Android) | `apps/app/src/main/cpp/jni_*.cpp` · `apps/app/src/main/java/io/upix/*` | Jetpack Compose + JNI bridge to `share/` |
| `web` & `wasm` | `web/src/{main,store,actions}.js` · `web/src/runtime/**` · `web/src/ui/**` · `wasm/src/*.zig` | Vite vanilla JS frontend + Zig SIMD128/scalar WASM (`catalog.zig` mirrors `model_catalog`) |
| `tools` & `tests` | `tools/{dump_spirv,upix_perf_main}.cpp` · `cli/tests/` · `desktop/tests/` · `tests/{serve,serve_stress,model_oracle}/` | SPIR-V packer, perf tool, C++ unit tests, Python E2E/oracle suites |

## 2. Key UI & App Entry Points

| Platform | Entry Point | Navigation / Views |
|---|---|---|
| CLI | `cli/src/main.cpp` -> `cli/src/cli_app.cpp` | Subcommands in `cli_app_{upscale,model,host,daemon,completions}.cpp` |
| Desktop | `desktop/src/main.cpp` -> `desktop/src/views/shell.cpp` (`renderTopBar`) | 4 tabs: `views/workbench.cpp` (`workbench/*.cpp`), `views/models.cpp`, `views/host.cpp` (`host/*.cpp`), `views/settings.cpp` |
| Android | `apps/app/src/main/java/io/upix/MainActivity.kt` -> `UpixApp.kt` -> `ui/navigation/Navigation.kt` (`UpixNavigation`) | Screens: `HomeScreen.kt` (`home/*.kt`), `ModelsScreen.kt`, `ConnectionScreen.kt`, `SettingsScreen.kt`, `LogsScreen.kt`, `HelpScreen.kt`, `scanner/QRScannerScreen.kt` |
| Web | `web/src/main.js` -> `web/src/ui/shell.js` (`mountShell`) | 3 tabs (`workbench`, `models`, `runtime`): `ui/{workbench,inspector,stage,queue,models,runtimeLab}.js` |

## 3. Platform & Capability Differences (Avoid Cross-Platform Assumptions)

- **Encoder UI exposure**:
  - `share/utils/encoder_options.hpp` & CLI (`cli_app_upscale.cpp`) support `png_level`, `jpeg_subsampling`, `webp_method`, `webp_lossless`, `avif_speed`.
  - **Web** (`web/src/ui/inspector.js`): exposes `webpLossless`, `jpegSubsampling`, `pngLevel` (no `webp_method` / `avif_speed` UI).
  - **Android** (`SettingsScreen.kt` `EncoderSettingsPane`): exposes `pngLevel`, `jpegSubsampling`, `webpMethod`, `webpLossless`, `avifSpeed`.
  - **Desktop** (`views/workbench/inspector.cpp` & `views/settings.cpp`): exposes format, quality, `chroma` (`444`/`420`), `avif_speed`; `webp_lossless` exists in `app_state.hpp` / `prefs.cpp` / `jobs.cpp` & `inspector.cpp` lossy check, but has **no UI toggle** in Desktop views.
- **Model sources & inference**:
  - Native (`share/core/model_downloader.cpp`) supports `hf-mirror`, `hf`, and GitHub Release (`models` tag); **Web** disables GitHub Release due to missing CORS headers and caches weights in IndexedDB.
  - **Web** runs `webgpu.js` / `webnn.js` / `wasm-cpu.js` (`cpu.worker.js`); **Native** runs ncnn/Vulkan + warm daemon + LAN distributed offload (`Host` tab on Desktop, `ConnectionScreen` on Android).
- **Large files (>1000 lines / >45KB — never read whole)**: `wasm/src/cpu_engine.zig`, `web/src/runtime/backends/{webgpu,webnn}.js`, `share/core/{ncnn_engine,tile_processor,ncnn_gpu_pipeline_u8,ncnn_gpu_pipeline_float}.cpp`, `share/core/distributed/coordinator_session.cpp`, `apps/app/src/main/java/io/upix/{viewmodel/ProcessingRunEngine,data/repository/BatchOutputRepository}.kt`, `desktop/src/ui/flex.hpp`.

## 4. Build, Lint & Test Commands (1-Line Cheatsheet)

- **Pre-commit hooks**: `pre-commit install` · `pre-commit run --all-files`.
- **Native build**: `xmake cli` · `xmake gui --build` · `xmake native` · `xmake apk` (from repo root; isolated in `.xmake/{host,android}`).
- **Native tests & UI lint**: `xmake tests` (C++ unit tests) · `bash desktop/tests/lint_ui.sh` (Desktop `ctl::` contract lint).
- **Android JVM unit tests & lint**: `cd apps && ./gradlew testDebugUnitTest -x xmakeNative --no-daemon` · `cd apps && ./gradlew :app:lintDebug -x xmakeNative --no-daemon`.
- **Web & WASM**: `cd web && npm run lint && npm test && npm run build && npm run check:bundle` (`npm run build:wasm` rebuilds `wasm/` via Zig; `cd wasm && zig build test` runs Zig tests).
- **E2E / Oracle**: `python3 tests/serve/run.py` · `python3 tests/serve_stress/run.py --quick` · `python3 tests/model_oracle/run.py`.
