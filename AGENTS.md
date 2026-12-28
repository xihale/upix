# AGENTS.md

Authoritative local verification, formatting, and guardrail guide for contributors and coding agents working in `xihale/upix`.
For module layout and platform differences, see [CODEMAP.md](CODEMAP.md). For toolchain installation and build flags, see [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

## 1. Pre-commit Setup

Install the repository hooks once after cloning:

```bash
pre-commit install
```

Run all configured hooks across the repository at any time:

```bash
pre-commit run --all-files
```

Configured hooks enforce file hygiene (`trailing-whitespace`, `end-of-file-fixer`, `check-yaml`, `check-json`, `check-merge-conflict`), GitHub Actions workflow linting (`actionlint`), shell script linting (`shellcheck`), and Python linting (`ruff-check`), plus scoped local checks for `desktop/`, `web/`, and `wasm/` (`zig-fmt-check` fails if `zig` is not on `PATH` when `wasm/*.zig` files are modified).

> **Hygiene CI parity**: `.github/workflows/ci-hygiene.yml` verifies `shellcheck` is on `PATH` (so `actionlint` also lints workflow `run:` blocks) and runs `pre-commit run --all-files --show-diff-on-failure` on every pull request and push to `main` (without path filters) with `SKIP=desktop-ui-lint,web-lint,web-test,zig-fmt-check` so CI enforces the five file hygiene hooks plus `actionlint`, `shellcheck`, and `ruff-check` from `.pre-commit-config.yaml` while subsystem workflows cover the scoped checks below.

## 2. Local Verification Commands (Run for Every Modified Subsystem)

Before committing or opening a pull request, run the checks corresponding to every subsystem you touched:

| Subsystem | Paths | Required Local Commands |
|---|---|---|
| Native C++ (Core / CLI / Desktop) | `share/`, `cli/`, `desktop/`, `xmake.lua` | `xmake tests` (or `xmake tests -m debug`) |
| Performance Probe Tool | `share/perf/`, `tools/upix_perf_main.cpp`, `tools/xmake.lua` | `xmake perf` |
| Desktop UI Contracts | `desktop/` | `bash desktop/tests/lint_ui.sh` |
| Android (JVM Unit Tests & Lint) | `apps/` | `cd apps && ./gradlew testDebugUnitTest -x xmakeNative --no-daemon`<br>`cd apps && ./gradlew :app:lintDebug -x xmakeNative --no-daemon` |
| Android APK Build | `apps/`, `tools/dump_spirv.cpp`, `tools/xmake.lua` | `xmake spirv --force`<br>`cd apps && ./gradlew assembleDebug --no-daemon` |
| Web (ESLint, Unit Tests, WASM + Vite Build, Bundle Budget) | `web/` | `npm --prefix web run lint`<br>`npm --prefix web test`<br>`npm --prefix web run build:wasm && npm --prefix web run build && npm --prefix web run check:bundle` |
| Zig WASM | `wasm/` | `cd wasm && zig fmt --check .`<br>`cd wasm && zig build test` |
| GitHub Workflows & Shell Scripts | `.github/`, `**/*.sh` | `SKIP=desktop-ui-lint,web-lint,web-test,zig-fmt-check pre-commit run --all-files --show-diff-on-failure` |
| Python Scripts | `**/*.py` | `SKIP=desktop-ui-lint,web-lint,web-test,zig-fmt-check pre-commit run --all-files --show-diff-on-failure` |

> **Web & WASM CI parity**: `.github/workflows/ci-web.yml` and `.github/workflows/release-web.yml` run `zig fmt --check .` (in `wasm/`) and `zig build test` alongside the Web lint, unit test, build, and bundle-budget checks with Node.js 22+ (`npm ci` in `web/`) and Zig `0.17.0`.

### Optional E2E, Oracle & Model-Backed GPU Suites (Requires Downloaded Test Models)

```bash
python3 tests/serve/run.py
python3 tests/serve_stress/run.py --quick
python3 tests/model_oracle/run.py
```

To run the model-backed GPU integration tests locally (`test_gpu_band_pipeline`, `test_gpu_batch_parity`, `test_gpu_retry_recovery`, `test_gpu_deep_idle`), build `upix-cli` alongside the test targets and point `UPIX_TEST_MODELS_DIR` at your downloaded models directory (or run `tools/gpu_bench/run_suite.sh`, which builds `upix-cli`, exports `UPIX_TEST_MODELS_DIR`/`UPIX_TEST_CLI_BIN`, and fails on any `^SKIP:` output unless `ALLOW_GPU_TEST_SKIPS=true` is set):

```bash
xmake tests --build -p linux -a x86_64 && xmake build upix-cli
UPIX_TEST_MODELS_DIR="${UPIX_MODELS_DIR:-$HOME/.local/share/upix/models}" \
  UPIX_TEST_CLI_BIN="$PWD/build/linux/x86_64/release/upix-cli" \
  cli/build/test_gpu_retry_recovery

# Full GPU verification & benchmark suite (set ALLOW_GPU_TEST_SKIPS=true if running without models)
UPIX_MODELS_DIR="${UPIX_MODELS_DIR:-$HOME/.local/share/upix/models}" \
  bash tools/gpu_bench/run_suite.sh
```

## 3. Formatting & Style Conventions

- **EditorConfig (`.editorconfig`)**: UTF-8, LF line endings, final trailing newline, no trailing whitespace.
  - **4 spaces**: C/C++ (`.c`, `.cc`, `.cpp`, `.cxx`, `.h`, `.hh`, `.hpp`, `.hxx`), Kotlin (`.kt`, `.kts`), Zig (`.zig`), Lua (`.lua`), Shell (`.sh`, `.bash`).
  - **2 spaces**: JavaScript (`.js`, `.mjs`, `.cjs`), CSS (`.css`), JSON (`.json`), YAML (`.yml`, `.yaml`).
- **C++23 Formatting (`.clang-format`)**: 4-space indentation, left-aligned pointers, attached braces, 120-column limit.
  - Scope formatting strictly to new or modified lines (e.g., `git clang-format`) — do **not** reformat untouched C++ files so `git blame` remains clean.
- **Zig Formatting**: Use `zig fmt` / `zig fmt --check` on modified `.zig` files under `wasm/`.

## 4. Guardrails

- Do **not** weaken, bypass, or disable existing linter or contract rules in:
  - `web/eslint.config.js`
  - `apps/app/lint.xml`
  - `desktop/tests/lint_ui.sh`
- Do **not** silence or ignore non-zero exit codes from test or lint commands.
- Keep cross-platform capability differences in mind (see `CODEMAP.md` section 3) and avoid assuming identical UI exposure across CLI, Desktop, Android, and Web.
- Pin every external `uses:` reference in `.github/workflows/*.yml` and `.github/actions/*/action.yml` to a full 40-character commit SHA with an inline version comment (e.g., `actions/checkout@11d5960a326750d5838078e36cf38b85af677262  # v4 (v4.4.0)`), especially for workflows targeting self-hosted runners.
