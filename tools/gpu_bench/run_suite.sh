#!/usr/bin/env bash
set -euo pipefail

# High-observability GPU verification & power-efficiency benchmark suite for upix.
# Designed for automated optimization Loops (e.g. Stitch):
#   - optional debounce sleep (cancelled automatically by concurrency group on burst push)
#   - preflight / postflight environment & noise flags
#   - quiet build redirected to $OUT_DIR/build.log (tail printed only on failure; keeps CI logs well under 64 KiB)
#   - correctness gate (GPU unit tests)
#   - multi-probe matrix (gpu-efficiency light+heavy, gpu-concurrency, gpu-reuse)
#   - automatic `main` baseline cache + PR delta comparison
#   - single-execution Linux `perf stat` user-space counters
#   - structured bench-report.json + compact summary.md (with embedded core JSON)

UPIX_DIR="${UPIX_DIR:-$PWD}"
OUT_DIR="${OUT_DIR:-$PWD/results}"
MODELS_DIR="${UPIX_MODELS_DIR:-$HOME/.local/share/upix/models}"
BENCH_PROFILE="${BENCH_PROFILE:-fast}"
TILE_SIZE="${TILE_SIZE:-256}"
if [ "$BENCH_PROFILE" = "full" ]; then
  DURATION="${DURATION:-10s}"
  WARMUP="${WARMUP:-2s}"
  BASELINE_DIR="${BASELINE_DIR:-$HOME/.cache/upix-bench/main-full}"
else
  DURATION="${DURATION:-5s}"
  WARMUP="${WARMUP:-1s}"
  BASELINE_DIR="${BASELINE_DIR:-$HOME/.cache/upix-bench/main}"
fi
SAMPLE_MS="${SAMPLE_MS:-50}"
LIGHT_MODEL="${LIGHT_MODEL:-AnimeJaNai-v2-Compact-x2}"
HEAVY_MODEL="${HEAVY_MODEL:-AnimeSharp-x4}"
SPAN_MODEL="${SPAN_MODEL:-HFA2k-LUDVAE-SPAN-x2}"
PLKSR_MODEL="${PLKSR_MODEL:-DeNoise-RealPLKSR-x1}"
RUN_TESTS="${RUN_TESTS:-true}"
RUN_HEAVY="${RUN_HEAVY:-true}"
RUN_CONCURRENCY="${RUN_CONCURRENCY:-true}"
RUN_REUSE="${RUN_REUSE:-true}"
DEBOUNCE_S="${DEBOUNCE_S:-0}"
UPDATE_BASELINE="${UPDATE_BASELINE:-false}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
mkdir -p "$OUT_DIR"

export PATH="/usr/bin:/usr/local/bin:/opt/cuda/bin:$HOME/.local/share/zvm/bin:$PATH"
export CUDA_VISIBLE_DEVICES="${CUDA_VISIBLE_DEVICES:-0}"
export __NV_PRIME_RENDER_OFFLOAD="${__NV_PRIME_RENDER_OFFLOAD:-1}"
export __GLX_VENDOR_LIBRARY_NAME="${__GLX_VENDOR_LIBRARY_NAME:-nvidia}"

if [ "$DEBOUNCE_S" -gt 0 ]; then
  echo "[suite] debounce sleep ${DEBOUNCE_S}s (newer commit will cancel this run)"
  sleep "$DEBOUNCE_S"
fi

START_TS="$(date +%s)"
COMMIT_SHA="$(git -C "$UPIX_DIR" rev-parse HEAD 2>/dev/null || echo unknown)"
COMMIT_REF="${GITHUB_REF_NAME:-$(git -C "$UPIX_DIR" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)}"
BUILD_LOG="$OUT_DIR/build.log"
LOG_FILE="$OUT_DIR/suite.log"
: > "$BUILD_LOG"
: > "$LOG_FILE"

bash "$SCRIPT_DIR/preflight.sh" "$OUT_DIR/env_pre.json" pre | tee -a "$LOG_FILE"

STATUS="ok"
CORRECTNESS_PASSED="true"
FAILED_STEP=""

# 1. Build silently into build.log so Stitch's 64 KiB log viewer always sees the final report.
echo "[suite] configuring & building release targets (full log: results/build.log)..."
if ! (
  cd "$UPIX_DIR" &&
  xmake f -p linux -a x86_64 -m release -y &&
  xmake build dump-spirv &&
  { [ "$RUN_TESTS" != "true" ] || xmake tests --build -p linux -a x86_64; } &&
  xmake build upix-perf-tool
) >> "$BUILD_LOG" 2>&1; then
  STATUS="failed"
  FAILED_STEP="build"
  echo "[suite] BUILD FAILED — last 100 lines of results/build.log:"
  tail -n 100 "$BUILD_LOG" || true
else
  echo "[suite] build succeeded ($(wc -l < "$BUILD_LOG") log lines saved to results/build.log)"
fi

# 2. Correctness gate
if [ "$STATUS" = "ok" ] && [ "$RUN_TESTS" = "true" ]; then
  echo "[suite] running GPU unit tests..."
  TEST_LOG="$OUT_DIR/tests.log"
  : > "$TEST_LOG"
  if ! (
    cd "$UPIX_DIR" || exit 1
    shopt -s nullglob
    count=0
    for dir in cli/build desktop/build/tests build/linux/x86_64/release; do
      for t in "$dir"/test_gpu_* "$dir"/test_tile_u8_gpu_route; do
        if [[ -f "$t" && -x "$t" ]]; then
          echo "[suite] test: $t"
          "$t" || exit 1
          count=$((count + 1))
        fi
      done
    done
    if (( count == 0 )); then
      echo "[suite] ERROR: no executable GPU unit test binaries matched in cli/build, desktop/build/tests, or build/linux/x86_64/release" >&2
      exit 1
    fi
    echo "[suite] executed $count GPU unit test(s)"
  ) >> "$TEST_LOG" 2>&1; then
    STATUS="failed"
    CORRECTNESS_PASSED="false"
    FAILED_STEP="gpu-tests"
    echo "[suite] GPU TESTS FAILED — last 80 lines of results/tests.log:"
    tail -n 80 "$TEST_LOG" || true
  else
    TEST_COUNT="$(grep -c '^\[suite\] test: ' "$TEST_LOG" || true)"
    echo "[suite] GPU unit tests passed (${TEST_COUNT} executed)"
  fi
fi

PERF_BIN="$UPIX_DIR/build/linux/x86_64/release/upix-perf"
HAVE_PERF="false"
if command -v perf >/dev/null 2>&1; then
  HAVE_PERF="true"
fi

run_case() {
  local case_id="$1"
  local probe="$2"
  local model="$3"
  local tile="${4:-$TILE_SIZE}"
  local extra_flag="${5:-}"

  if [ ! -f "$MODELS_DIR/${model}.param" ]; then
    echo "[suite] skip $case_id: model '$model' not found in $MODELS_DIR"
    return 0
  fi

  local jsonl="$OUT_DIR/${case_id}.jsonl"
  local stat_csv="$OUT_DIR/${case_id}.perf_stat.csv"
  local case_json="$OUT_DIR/${case_id}.json"
  local -a cmd=(
    "$PERF_BIN" "$probe"
    --model "$model"
    --models-dir "$MODELS_DIR"
    --tile "$tile"
    --duration "$DURATION"
    --warmup "$WARMUP"
    --sample-ms "$SAMPLE_MS"
    --out "$jsonl"
  )
  if [ "$probe" = "gpu-efficiency" ]; then
    cmd+=(--no-cpu-baseline)
  fi
  if [ -n "$extra_flag" ]; then
    # shellcheck disable=SC2206
    cmd+=($extra_flag)
  fi

  echo "[suite] running $case_id ($probe, model=$model, tile=$tile, dur=$DURATION)"
  local rc=0
  set +e
  if [ "$HAVE_PERF" = "true" ]; then
    perf stat -x, -o "$stat_csv" -e task-clock,context-switches,cpu-migrations,page-faults,cycles:u,instructions:u,branches:u,branch-misses:u -- "${cmd[@]}" >> "$LOG_FILE" 2>&1
    rc=$?
  else
    "${cmd[@]}" >> "$LOG_FILE" 2>&1
    rc=$?
  fi
  set -e

  local case_status="ok"
  if [ -f "$jsonl" ]; then
    local -a analyze_args=("$SCRIPT_DIR/analyze_probe.py" "$jsonl" --out "$case_json" --exit-code "$rc")
    if [ -s "$stat_csv" ]; then
      analyze_args+=(--perf-stat "$stat_csv")
    fi
    if [ -n "$BASELINE_DIR" ] && [ -f "$BASELINE_DIR/${case_id}.json" ]; then
      analyze_args+=(--baseline "$BASELINE_DIR/${case_id}.json")
    fi
    python3 "${analyze_args[@]}"
    case_status="$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1])).get("status", "failed"))' "$case_json" 2>/dev/null || echo failed)"
  fi
  if [ "$rc" -ne 0 ]; then
    echo "[suite] error: $case_id exited with code $rc (status=$case_status)"
    return "$rc"
  fi
  if [ "$case_status" != "ok" ]; then
    echo "[suite] error: $case_id reported status=$case_status"
    return 1
  fi
  return 0
}

record_case_failure() {
  local case_id="$1"
  STATUS="failed"
  FAILED_STEP="${FAILED_STEP:+${FAILED_STEP},}${case_id}"
}

# 3. Benchmark matrix
if [ "$STATUS" = "ok" ] && [ -x "$PERF_BIN" ]; then
  PRIMARY_OK="true"
  if ! run_case "eff-light" "gpu-efficiency" "$LIGHT_MODEL" "$TILE_SIZE"; then
    record_case_failure "eff-light"
    PRIMARY_OK="false"
  fi
  if [ "$RUN_HEAVY" = "true" ] && [ "$PRIMARY_OK" = "true" ]; then
    if ! run_case "eff-heavy" "gpu-efficiency" "$HEAVY_MODEL" "$TILE_SIZE"; then
      record_case_failure "eff-heavy"
    fi
  fi
  if [ "$BENCH_PROFILE" = "full" ] && [ "$PRIMARY_OK" = "true" ]; then
    if ! run_case "eff-span-x2" "gpu-efficiency" "$SPAN_MODEL" "$TILE_SIZE"; then
      record_case_failure "eff-span-x2"
    fi
    if ! run_case "eff-plksr-x1" "gpu-efficiency" "$PLKSR_MODEL" "$TILE_SIZE"; then
      record_case_failure "eff-plksr-x1"
    fi
    if ! run_case "eff-light-t512" "gpu-efficiency" "$LIGHT_MODEL" "512"; then
      record_case_failure "eff-light-t512"
    fi
  fi
  if [ "$RUN_CONCURRENCY" = "true" ] && [ "$PRIMARY_OK" = "true" ]; then
    if ! run_case "concurrency-2" "gpu-concurrency" "$LIGHT_MODEL" "$TILE_SIZE"; then
      record_case_failure "concurrency-2"
    fi
  fi
  if [ "$RUN_REUSE" = "true" ] && [ "$PRIMARY_OK" = "true" ]; then
    if ! run_case "reuse-1" "gpu-reuse" "$LIGHT_MODEL" "$TILE_SIZE"; then
      record_case_failure "reuse-1"
    fi
  fi
fi

bash "$SCRIPT_DIR/preflight.sh" "$OUT_DIR/env_post.json" post | tee -a "$LOG_FILE"
END_TS="$(date +%s)"
DURATION_S="$((END_TS - START_TS))"

# 4. Aggregate report + cross-case insights + compact Markdown summary for PR comments & Stitch
python3 - "$OUT_DIR" "$STATUS" "$CORRECTNESS_PASSED" "$FAILED_STEP" "$COMMIT_REF" "$COMMIT_SHA" "$DURATION_S" "$BASELINE_DIR" "$BENCH_PROFILE" <<'PY'
import json
import sys
from pathlib import Path

out_dir = Path(sys.argv[1])
status, corr_passed, failed_step, ref, sha, dur_s, baseline_dir_s, profile = sys.argv[2:]
baseline_dir = Path(baseline_dir_s) if baseline_dir_s else None

pre = json.loads((out_dir / "env_pre.json").read_text()) if (out_dir / "env_pre.json").exists() else {}
post = json.loads((out_dir / "env_post.json").read_text()) if (out_dir / "env_post.json").exists() else {}

cases = {}
for name in ("eff-light", "eff-heavy", "eff-span-x2", "eff-plksr-x1", "eff-light-t512", "concurrency-2", "reuse-1"):
    p = out_dir / f"{name}.json"
    if p.exists():
        cases[name] = json.loads(p.read_text())

pre_t = pre.get("gpu", {}).get("temp_c")
post_t = post.get("gpu", {}).get("temp_c")
temp_delta = round(post_t - pre_t, 2) if isinstance(pre_t, (int, float)) and isinstance(post_t, (int, float)) else None

insights = {}
el = cases.get("eff-light", {})
c2 = cases.get("concurrency-2", {})
if el.get("status", "ok") == "ok" and c2.get("status", "ok") == "ok":
    if el.get("tiles_per_sec") and c2.get("tiles_per_sec"):
        insights["concurrency_2_vs_1_speedup"] = round(c2["tiles_per_sec"] / el["tiles_per_sec"], 3)
    el_tpj = el.get("efficiency", {}).get("tiles_per_joule")
    c2_tpj = c2.get("efficiency", {}).get("tiles_per_joule")
    if el_tpj and c2_tpj:
        insights["concurrency_2_vs_1_efficiency_gain_pct"] = round((c2_tpj - el_tpj) / el_tpj * 100.0, 2)

baseline_sha = None
if baseline_dir and (baseline_dir / "bench-report.json").exists():
    try:
        baseline_sha = json.loads((baseline_dir / "bench-report.json").read_text()).get("target_sha")
    except Exception:
        pass

report = {
    "schema_version": 5,
    "profile": profile,
    "status": status,
    "failed_step": failed_step or None,
    "target_ref": ref,
    "target_sha": sha,
    "baseline_sha": baseline_sha,
    "duration_s": int(dur_s),
    "correctness": {"passed": corr_passed == "true"},
    "runner": {
        "hostname": pre.get("hostname"),
        "kernel": pre.get("kernel"),
        "gpu": pre.get("gpu", {}).get("name"),
        "driver": pre.get("gpu", {}).get("driver_version"),
        "power_ac": pre.get("power_ac"),
    },
    "noise_flags": {
        "noisy": pre.get("noise_flags", {}).get("noisy", False),
        "reasons": pre.get("noise_flags", {}).get("reasons", []),
        "pre_gpu_mem_used_mib": pre.get("gpu", {}).get("memory_used_mib"),
        "pre_temp_c": pre_t,
        "post_temp_c": post_t,
        "temp_delta_c": temp_delta,
        "other_gpu_procs": pre.get("noise_flags", {}).get("other_gpu_procs", []),
    },
    "insights": insights,
    "cases": cases,
}

(out_dir / "bench-report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")

def fmt_delta(d, key):
    v = d.get(key)
    return f"{v:+.1f}%" if isinstance(v, (int, float)) else "-"

lines = [
    "<!-- upix-gpu-bench -->",
    f"## GPU Bench Report [`{profile}`] (`{status}` in {dur_s}s)",
    "",
    f"- **Commit**: `{ref}` (`{sha[:12]}`)" + (f" vs baseline `{baseline_sha[:12]}`" if baseline_sha else ""),
    f"- **GPU**: `{report['runner']['gpu']}` (driver `{report['runner']['driver']}`, AC=`{report['runner']['power_ac']}`)",
    f"- **Temp**: `{pre_t}C` -> `{post_t}C` (delta `{temp_delta}C`) | **Noisy**: `{report['noise_flags']['noisy']}`",
    f"- **Correctness**: `{report['correctness']['passed']}`" + (f" (failed at `{failed_step}`)" if failed_step else ""),
]
if insights:
    sp = insights.get("concurrency_2_vs_1_speedup")
    eg = insights.get("concurrency_2_vs_1_efficiency_gain_pct")
    lines.append(f"- **Insights**: concurrency 2x speedup=`{sp}x` | efficiency gain=`{eg:+}%` (tiles/J)" if eg is not None else f"- **Insights**: concurrency 2x speedup=`{sp}x`")
lines.append("")

if cases:
    lines += [
        "| Case | Status | Tiles/s | Δ tps | Med ms | p95 ms | CV% | Avg W | GPU% | J/tile | Tiles/J | Δ tiles/J | IPC (P/E) | Hints |",
        "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |",
    ]
    for name, c in cases.items():
        st = c.get("status", "ok")
        lat = c.get("latency_ms", {})
        pwr = c.get("power_w", {})
        util = c.get("gpu_util_pct", {})
        eff = c.get("efficiency", {})
        ps = c.get("perf_stat", {})
        delta = c.get("delta_vs_baseline", {})
        ipc = f"{ps['ipc_core_u']}/{ps['ipc_atom_u']}" if ("ipc_core_u" in ps and "ipc_atom_u" in ps) else str(ps.get("ipc_u", "-"))
        hints = ", ".join(h.split(":")[0] for h in c.get("bottleneck_hints", [])) or "-"
        lines.append(
            f"| `{name}` | `{st}` | {c.get('tiles_per_sec', '-')} | {fmt_delta(delta, 'tiles_per_sec_pct')} "
            f"| {lat.get('median', '-')} | {lat.get('p95', '-')} | {lat.get('cv_pct', '-')} "
            f"| {pwr.get('avg', '-')} | {util.get('avg', '-')} "
            f"| {eff.get('energy_j_per_tile', '-')} | {eff.get('tiles_per_joule', '-')} | {fmt_delta(delta, 'tiles_per_joule_pct')} "
            f"| {ipc} | {hints} |"
        )
    lines.append("")

# Compact JSON block for machine consumers (Stitch reading PR comments)
compact = {
    "profile": profile,
    "status": status,
    "sha": sha[:12],
    "baseline_sha": baseline_sha[:12] if baseline_sha else None,
    "noisy": report["noise_flags"]["noisy"],
    "temp_c": [pre_t, post_t],
    "insights": insights,
    "cases": {
        name: {
            "status": c.get("status", "ok"),
            "tps": c.get("tiles_per_sec"),
            "p50_ms": c.get("latency_ms", {}).get("median"),
            "p95_ms": c.get("latency_ms", {}).get("p95"),
            "cv_pct": c.get("latency_ms", {}).get("cv_pct"),
            "avg_w": c.get("power_w", {}).get("avg"),
            "gpu_pct": c.get("gpu_util_pct", {}).get("avg"),
            "j_per_tile": c.get("efficiency", {}).get("energy_j_per_tile"),
            "tiles_per_j": c.get("efficiency", {}).get("tiles_per_joule"),
            "delta": c.get("delta_vs_baseline", {}),
            "hints": [h.split(":")[0] for h in c.get("bottleneck_hints", [])],
        }
        for name, c in cases.items()
    },
}
lines += [
    "<details><summary>Compact JSON</summary>",
    "",
    "```json",
    json.dumps(compact, indent=2, ensure_ascii=False),
    "```",
    "</details>",
]

summary_text = "\n".join(lines) + "\n"
(out_dir / "summary.md").write_text(summary_text)
print(summary_text)
PY

# 5. Update cached `main` baseline only when explicitly enabled and run succeeded
if [ "$UPDATE_BASELINE" = "true" ] && [ "$STATUS" = "ok" ] && [ -n "$BASELINE_DIR" ]; then
  mkdir -p "$BASELINE_DIR"
  for f in bench-report.json eff-light.json eff-heavy.json eff-span-x2.json eff-plksr-x1.json eff-light-t512.json concurrency-2.json reuse-1.json; do
    if [ -f "$OUT_DIR/$f" ]; then
      cp "$OUT_DIR/$f" "$BASELINE_DIR/$f"
    fi
  done
  echo "[suite] updated main baseline cache at $BASELINE_DIR"
elif [ "$UPDATE_BASELINE" = "true" ] && [ "$STATUS" != "ok" ]; then
  echo "[suite] skipping baseline cache update because STATUS=$STATUS"
fi

if [ -n "${GITHUB_STEP_SUMMARY:-}" ] && [ -f "$OUT_DIR/summary.md" ]; then
  cat "$OUT_DIR/summary.md" >> "$GITHUB_STEP_SUMMARY"
fi

if [ "$STATUS" != "ok" ]; then
  exit 1
fi
