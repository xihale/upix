# 开发与构建指南

## 1. 环境依赖

### Native（CLI / Desktop / Android）
- **构建工具**：`xmake >= 3.0`（统一调度 Host / Android 构建与测试）
- **C++ 编译器**：GCC 14+ / Clang 18+ / MSVC 2022+（支持 C++23）。Linux 宿主机构建默认 clang + ccache + lld（clang 缺失时回退 gcc；`--toolchain=gcc`、`--cc/--cxx`、`--linker_lld=n` 可覆盖），CI 发布产物仍钉 gcc-14
- **Linux 桌面额外系统依赖**：`libvulkan-dev`、`libdeflate-dev` 以及 X11/Wayland 开发头文件（`libx11-dev`、`libxcb1-dev`、`libxext-dev`、`libxcursor-dev`、`libxfixes-dev`、`libxi-dev`、`libxrandr-dev`、`libxrender-dev`、`libxss-dev`、`libwayland-dev`）；`libsdl3`、`imgui`、`ncnn` 等由 xmake 自动拉取
- **Android 额外依赖**：JDK 21+、Android SDK & NDK（版本定义见 [apps/app/build.gradle.kts](../apps/app/build.gradle.kts)）

### Web & Zig WASM
- **Zig**：`0.17.0`（用于编译 `wasm/` 下的 SIMD128 / scalar WASM 与单元测试）
- **Node.js**：`22+`（或兼容包管理器 `npm` / `bun`）

## 2. Native 构建命令

`xmake` 自定义任务会自动将 Host 与 Android 配置隔离在 `.xmake/host` 与 `.xmake/android` 中，交叉编译则隔离在 `.xmake/cross-<plat>-<arch>`，切换目标无需重新配置。

增量编译性能：裸 `xmake` 只构建核心产物（upix / upix-cli / upix-core / perf），26 个测试二进制由 `xmake tests` / `xmake test` 按需构建。`ccache` 包装覆盖 Linux 宿主机（含默认 clang 与显式 `--cc`/`--cxx` 如 `gcc-14`/`g++-14`）、macOS 原生构建与 Android NDK 构建（`xmake native` / `xmake apk`），仅包装编译步骤不包装链接，`zigcc` 交叉编译保持使用 Zig 自带缓存。Linux 宿主机构建默认 clang + ccache + lld：`xmake clean -a`、切分支、切 debug/release 后的全量重建约 6s，改任一源文件到出新二进制约 0.3s。各 C++ 目标均用版本钉死的纯外部头（std / CLI11 / ncnn / SDL3 / imgui）预编译头削减前端解析；ncnn 的 simplevk 头与真实 vulkan.h 不可共存于同一 TU，故 desktop 的 PCH 不含 ncnn。开关：`--ccache=n`（或 `--compiler_cache=n`）关缓存、`--linker_lld=n` 关 lld、`--toolchain=gcc` 回 gcc。

### Desktop GUI
```bash
xmake gui                     # Release 编译并运行 (desktop/build/upix)
xmake gui -m debug            # Debug + ASan 编译并运行
xmake gui --build --avif      # 仅编译，内置静态 libavif 编解码
```

### PC CLI
```bash
xmake cli                     # 默认 Release 构建 (build/<plat>/<arch>/release/upix-cli)
xmake cli -m debug            # Debug + ASan 构建
xmake cli --avif              # 内置静态 libavif 编解码
xmake cli --native-isa=n      # 禁用宿主机 AVX2 调优（用于可分发产物）
xmake cli --upx               # 使用 UPX 压缩 Linux Release 二进制
xmake cli -p windows          # 在非 Windows 宿主机通过 zigcc 交叉编译 MinGW 产物
```

### Android App / JNI
```bash
xmake apk                     # 编译 debug APK（Gradle 自动触发 xmake native）
xmake apk -m release          # 编译 release APK（需配置签名环境变量或 -Pupix.allowDebugSignedRelease）
xmake native                  # 仅交叉编译 libupix-native.so 到 apps/app/src/main/jniLibs/
```

### 预编译 SPIR-V 着色器包
```bash
xmake spirv                   # 若 share/core/spirv_pack.bin 缺失则生成（--force 强制重生成）
```

## 3. Web 与 WASM 构建

```bash
cd web
npm install                   # 首次安装开发依赖（Vite / ESLint）；CI 中使用 npm ci
npm run lint                  # ESLint 检查
npm test                      # Node 单元测试（web/tests/*.test.mjs）
npm run build:wasm            # 编译 wasm/ 输出 upix_wasm.wasm 与 upix_wasm_scalar.wasm 到 web/public/wasm/
npm run dev                   # 启动 Vite 开发服务器（带 COOP/COEP 头以启用 SharedArrayBuffer）
npm run build                 # 构建静态发布包到 web/dist/
npm run check:bundle          # 校验主入口 gzip 体积上限、异步分包与禁用依赖标记（需先执行 npm run build）
```

## 4. 提交前检查与测试

克隆仓库后建议安装 `pre-commit` 本地钩子，在 `git commit` 时自动执行文件规范与分模块检查：

```bash
pre-commit install            # 安装 git pre-commit 钩子
pre-commit run --all-files    # 手动对全仓库运行一次钩子检查
```

各子系统本地验证命令：

```bash
# Native C++ 单元测试（share / cli / desktop，自动编译并运行）
xmake tests
xmake tests -m debug

# Desktop UI 控件契约检查（规则 R1-R4）
bash desktop/tests/lint_ui.sh

# Zig WASM 单元测试、算子一致性测试与格式检查
cd wasm && zig build test
zig fmt --check wasm/

# Android JVM 单元测试（不触发 NDK 编译）
cd apps && ./gradlew testDebugUnitTest -x xmakeNative --no-daemon

# Web 静态检查、单元测试、WASM + Vite 构建与产物分包校验
npm --prefix web run lint
npm --prefix web test
npm --prefix web run build:wasm && npm --prefix web run build && npm --prefix web run check:bundle

# 常驻热引擎 E2E、高压测试与模型效果回归（需先下载对应测试模型）
python3 tests/serve/run.py
python3 tests/serve_stress/run.py --quick
python3 tests/model_oracle/run.py
```
