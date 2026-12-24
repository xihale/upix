#!/usr/bin/env bash
set -euo pipefail

# High-observability GPU verification & power-efficiency benchmark suite for upix.
# Designed for automated optimization Loops:
#   - preflight / postflight environment & noise flags
#   - correctness gate (GPU unit tests)
#   - multi-probe matrix (gpu-efficiency light+heavy, gpu-concurrency, gpu-reuse)
#   - optional Linux `perf stat` user-space counters
#   - structured bench-report.json + concise Markdown summary

UPIX_DIR="${UPIX_DIR:-$PWD}"
OUT_DIR="${OUT_DIR:-$PWD/results}"
MODELS_DIR="${UPIX_MODELS_DIR:-$HOME/.local/share/upix/models}"
TILE_SIZE="${TILE_SIZE:-256}"
DURATION="${DURATION:-5s}"
WARMUP="${WARMUP:-1s}"
SAMPLE_MS="${SAMPLE_MS:-50}"
LIGHT_MODEL="${LIGHT_MODEL:-AnimeJaNai-v2-Compact-x2}"
HEAVY_MODEL="${HEAVY_MODEL:-AnimeSharp-x4}"
RUN_TESTS="${RUN_TESTS:-true}"
RUN_HEAVY="${RUN_HEAVY:-true}"
RUN_CONCURRENCY="${RUN_CONCURRENCY:-true}"
RUN_REUSE="${RUN_REUSE:-true}"
DEBOUNCE_S="${DEBOUNCE_S:-0}"
BASELINE_DIR="${BASELINE_DIR:-}"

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
LOG_FILE="$OUT_DIR/suite.log"
: > "$LOG_FILE"

bash "$SCRIPT_DIR/preflight.sh" "$OUT_DIR/env_pre.json" pre | tee -a "$LOG_FILE"

STATUS="ok"
CORRECTNESS_PASSED="true"
FAILED_STEP=""

# 1. Build
echo "[suite] configuring & building release targets..." | tee -a "$LOG_FILE"
if ! (
  cd "$UPIX_DIR"
  xmake f -p linux -a x86_64 -m release -y
  xmake build dump-spirv
  if [ "$RUN_TESTS" = "true" ]; then
    xmake tests --build -p linux -a x86_64
  fi
  xmake build upix-perf-tool
) 2>&1 | tee -a "$LOG_FILE"; then
  STATUS="failed"
  FAILED_STEP="build"
fi

# 2. Correctness gate
if [ "$STATUS" = "ok" ] && [ "$RUN_TESTS" = "true" ]; then
  echo "[suite] running GPU unit tests..." | tee -a "$LOG_FILE"
  if ! (
    cd "$UPIX_DIR"
    for t in build/linux/x86_64/release/test_gpu_* build/linux/x86_64/release/test_tile_u8_gpu_route; do
      if [ -x "$t" ]; then
        echo "[suite] test: $t"
        "$t"
      fi
    done
  ) 2>&1 | tee -a "$LOG_FILE"; then
    STATUS="failed"
    CORRECTNESS_PASSED="false"
    FAILED_STEP="gpu-tests"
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
  local extra_flag="${4:-}"

  if [ ! -f "$MODELS_DIR/${model}.param" ]; then
    echo "[suite] skip $case_id: model '$model' not found in $MODELS_DIR" | tee -a "$LOG_FILE"
    return 0
  fi

  local jsonl="$OUT_DIR/${case_id}.jsonl"
  local stat_csv="$OUT_DIR/${case_id}.perf_stat.csv"
  local case_json="$OUT_DIR/${case_id}.json"
  local -a cmd=(
    "$PERF_BIN" "$probe"
    --model "$model"
    --models-dir "$MODELS_DIR"
    --tile "$TILE_SIZE"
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

  echo "[suite] running $case_id ($probe, model=$model, tile=$TILE_SIZE, dur=$DURATION)" | tee -a "$LOG_FILE"
  if [ "$HAVE_PERF" = "true" ]; then
    perf stat -x, -o "$stat_csv" -e task-clock,context-switches,cpu-migrations,page-faults,cycles:u,instructions:u,branches:u,branch-misses:u -- "${cmd[@]}" >> "$LOG_FILE" 2>&1 || "${cmd[@]}" >> "$LOG_FILE" 2>&1
  else
    "${cmd[@]}" >> "$LOG_FILE" 2>&1
  fi

  local -a analyze_args=("$SCRIPT_DIR/analyze_probe.py" "$jsonl" --out "$case_json")
  if [ -s "$stat_csv" ]; then
    analyze_args+=(--perf-stat "$stat_csv")
  fi
  if [ -n "$BASELINE_DIR" ] && [ -f "$BASELINE_DIR/${case_id}.json" ]; then
    analyze_args+=(--baseline "$BASELINE_DIR/${case_id}.json")
  fi
  python3 "${analyze_args[@]}"
}

# 3. Benchmark matrix
if [ "$STATUS" = "ok" ] && [ -x "$PERF_BIN" ]; then
  if ! run_case "eff-light" "gpu-efficiency" "$LIGHT_MODEL"; then
    STATUS="failed"; FAILED_STEP="eff-light"
  fi
  if [ "$RUN_HEAVY" = "true" ] && [ "$STATUS" = "ok" ]; then
    run_case "eff-heavy" "gpu-efficiency" "$HEAVY_MODEL" || echo "[suite] warn: eff-heavy failed" | tee -a "$LOG_FILE"
  fi
  if [ "$RUN_CONCURRENCY" = "true" ] && [ "$STATUS" = "ok" ]; then
    run_case "concurrency-2" "gpu-concurrency" "$LIGHT_MODEL" || echo "[suite] warn: concurrency-2 failed" | tee -a "$LOG_FILE"
  fi
  if [ "$RUN_REUSE" = "true" ] && [ "$STATUS" = "ok" ]; then
    run_case "reuse-1" "gpu-reuse" "$LIGHT_MODEL" || echo "[suite] warn: reuse-1 failed" | tee -a "$LOG_FILE"
  fi
fi

bash "$SCRIPT_DIR/preflight.sh" "$OUT_DIR/env_post.json" post | tee -a "$LOG_FILE"
END_TS="$(date +%s)"
DURATION_S="$((END_TS - START_TS))"

# 4. Aggregate report + Markdown summary
python3 - "$OUT_DIR" "$STATUS" "$CORRECTNESS_PASSED" "$FAILED_STEP" "$COMMIT_REF" "$COMMIT_SHA" "$DURATION_S" <<'PY'
import json
import sys
from pathlib import Path

out_dir = Path(sys.argv[1])
status, corr_passed, failed_step, ref, sha, dur_s = sys.argv[2:]

pre = json.loads((out_dir / "env_pre.json").read_text()) if (out_dir / "env_pre.json").exists() else {}
post = json.loads((out_dir / "env_post.json").read_text()) if (out_dir / "env_post.json").exists() else {}

cases = {}
for name in ("eff-light", "eff-heavy", "concurrency-2", "reuse-1"):
    p = out_dir / f"{name}.json"
    if p.exists():
        cases[name] = json.loads(p.read_text())

pre_t = pre.get("gpu", {}).get("temp_c")
post_t = post.get("gpu", {}).get("temp_c")
temp_delta = round(post_t - pre_t, 2) if isinstance(pre_t, (int, float)) and isinstance(post_t, (int, float)) else None

report = {
    "schema_version": 2,
    "status": status,
    "failed_step": failed_step or None,
    "target_ref": ref,
    "target_sha": sha,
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
    "cases": cases,
}

(out_dir / "bench-report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")

lines = [
    f"## GPU Bench Report (`{status}` in {dur_s}s)",
    "",
    f"- **Commit**: `{ref}` (`{sha[:12]}`)",
    f"- **GPU**: `{report['runner']['gpu']}` (driver `{report['runner']['driver']}`, AC=`{report['runner']['power_ac']}`)",
    f"- **Temp**: `{pre_t}C` -> `{post_t}C` (delta `{temp_delta}C`) | **Noisy**: `{report['noise_flags']['noisy']}`",
    f"- **Correctness**: `{report['correctness']['passed']}`" + (f" (failed at `{failed_step}`)" if failed_step else ""),
    "",
]

if cases:
    lines += [
        "| Case | Tiles/s | Med ms | p95 ms | CV% | Avg W | GPU% | J/tile | Tiles/J | Hints |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |",
    ]
    for name, c in cases.items():
        lat = c.get("latency_ms", {})
        pwr = c.get("power_w", {})
        util = c.get("gpu_util_pct", {})
        eff = c.get("efficiency", {})
        hints = ", ".join(h.split(":")[0] for h in c.get("bottleneck_hints", [])) or "-"
        lines.append(
            f"| `{name}` | {c.get('tiles_per_sec', '-')} | {lat.get('median', '-')} | {lat.get('p95', '-')} "
            f"| {lat.get('cv_pct', '-')} | {pwr.get('avg', '-')} | {util.get('avg', '-')} "
            f"| {eff.get('energy_j_per_tile', '-')} | {eff.get('tiles_per_joule', '-')} | {hints} |"
        )
    lines.append("")

(out_dir / "summary.md").write_text("\n".join(lines) + "\n")
print("\n".join(lines))
PY

if [ -n "${GITHUB_STEP_SUMMARY:-}" ] && [ -f "$OUT_DIR/summary.md" ]; then
  cat "$OUT_DIR/summary.md" >> "$GITHUB_STEP_SUMMARY"
fi

if [ "$STATUS" != "ok" ]; then
  exit 1
fi
