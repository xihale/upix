"""Scoped unit tests for tools/gpu_bench/analyze_probe.py."""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

from analyze_probe import analyze_jsonl

PERF_HINT_PREFIXES = (
    "low_gpu_util:",
    "high_latency_jitter:",
    "clock_variance:",
    "host_cpu_bound:",
)


def _write_jsonl(path: Path, records: list[dict]) -> None:
    path.write_text("\n".join(json.dumps(r) for r in records) + "\n")


def _assert_no_perf_hints(hints: list[str]) -> None:
    for hint in hints:
        for prefix in PERF_HINT_PREFIXES:
            assert not hint.startswith(prefix), f"Unexpected perf hint on failed run: {hint}"


def test_zero_tile_run_marks_failed_and_suppresses_hints(tmp_path: Path) -> None:
    jsonl = tmp_path / "concurrency-2.jsonl"
    _write_jsonl(
        jsonl,
        [
            {"type": "meta", "test": "gpu-concurrency", "concurrency": 2},
            {"type": "sample", "t_ms": 0.0, "device": "gpu", "gpu_util": 15, "power_w": 12, "graphics_clock": 300, "cpu_util": 90},
            {"type": "sample", "t_ms": 100.0, "device": "gpu", "gpu_util": 15, "power_w": 12, "graphics_clock": 1500, "cpu_util": 90},
            {
                "type": "summary",
                "device": "gpu",
                "concurrency": 2,
                "iterations": 0,
                "tiles_per_s": 0.0,
                "gpu_util_avg": 15.3,
                "power_avg_w": 12.0,
                "power_peak_w": 12.0,
            },
        ],
    )

    res = analyze_jsonl(jsonl)
    assert res["status"] == "failed"
    assert res["tiles_completed"] == 0
    assert res["tiles_per_sec"] == 0.0
    assert any(h.startswith("benchmark_failed:") for h in res["bottleneck_hints"])
    _assert_no_perf_hints(res["bottleneck_hints"])


def test_nonzero_exit_code_marks_failed_and_suppresses_hints(tmp_path: Path) -> None:
    jsonl = tmp_path / "eff-heavy.jsonl"
    _write_jsonl(
        jsonl,
        [
            {"type": "meta", "test": "gpu-efficiency", "concurrency": 1},
            {"type": "tile", "i": 0, "elapsed_ms": 10.0},
            {"type": "tile", "i": 1, "elapsed_ms": 40.0},
            {"type": "sample", "t_ms": 0.0, "device": "gpu", "gpu_util": 20, "power_w": 30, "graphics_clock": 600, "cpu_util": 85},
            {"type": "sample", "t_ms": 100.0, "device": "gpu", "gpu_util": 20, "power_w": 30, "graphics_clock": 1800, "cpu_util": 85},
            {
                "type": "summary",
                "device": "gpu",
                "iterations": 2,
                "tiles_per_s": 25.0,
                "gpu_util_avg": 20.0,
                "power_avg_w": 30.0,
                "power_peak_w": 30.0,
                "failed": False,
            },
        ],
    )

    res = analyze_jsonl(jsonl, exit_code=1)
    assert res["status"] == "failed"
    assert res["exit_code"] == 1
    assert any("exit_code=1" in h for h in res["bottleneck_hints"])
    _assert_no_perf_hints(res["bottleneck_hints"])


def test_summary_failed_flag_marks_failed(tmp_path: Path) -> None:
    jsonl = tmp_path / "eff-light.jsonl"
    _write_jsonl(
        jsonl,
        [
            {"type": "meta", "test": "gpu-efficiency", "concurrency": 1},
            {"type": "tile", "i": 0, "elapsed_ms": 10.0},
            {"type": "sample", "t_ms": 0.0, "device": "gpu", "gpu_util": 30, "power_w": 40},
            {
                "type": "summary",
                "device": "gpu",
                "iterations": 1,
                "tiles_per_s": 100.0,
                "gpu_util_avg": 30.0,
                "power_avg_w": 40.0,
                "power_peak_w": 40.0,
                "failed": True,
            },
        ],
    )

    res = analyze_jsonl(jsonl, exit_code=0)
    assert res["status"] == "failed"
    assert any("summary_failed" in h for h in res["bottleneck_hints"])
    _assert_no_perf_hints(res["bottleneck_hints"])


def test_reuse_phase_tagged_separates_phases_and_excludes_teardown_idle(tmp_path: Path) -> None:
    jsonl = tmp_path / "reuse-1.jsonl"
    _write_jsonl(
        jsonl,
        [
            {"type": "meta", "test": "gpu-reuse", "concurrency": 1},
            {
                "type": "summary",
                "event": "correctness",
                "mode_a_vs_b_max_abs": 1e-5,
                "mode_b_b_max_abs": 0.0,
                "elements": 1024,
            },
            # Phase A: ~20 ms tiles, 80% GPU util, 60 W over 1.0 s (t_ms 0 -> 1000 => 60 J)
            {"type": "tile", "i": 0, "elapsed_ms": 20.0, "phase": "A_baseline"},
            {"type": "tile", "i": 1, "elapsed_ms": 20.0, "phase": "A_baseline"},
            {"type": "sample", "t_ms": 0.0, "device": "gpu", "phase": "A_baseline", "gpu_util": 80, "power_w": 60},
            {"type": "sample", "t_ms": 1000.0, "device": "gpu", "phase": "A_baseline", "gpu_util": 80, "power_w": 60},
            {
                "type": "summary",
                "device": "gpu",
                "mode": "A_baseline",
                "concurrency": 1,
                "iterations": 50,
                "tiles_per_s": 50.0,
                "gpu_util_avg": 80.0,
                "gpu_util_p50": 80.0,
                "gpu_util_peak": 82.0,
                "power_avg_w": 60.0,
                "power_peak_w": 65.0,
                "failed": False,
                "wall_ms": 1000.0,
            },
            # Simulated teardown idle gap (5 seconds at 10 W, 0% util, untagged)
            {"type": "sample", "t_ms": 3500.0, "device": "gpu", "gpu_util": 0, "power_w": 10},
            # Phase B: ~10 ms tiles, 95% GPU util, 80 W over 1.0 s (t_ms 6000 -> 7000 => 80 J)
            {"type": "tile", "i": 0, "elapsed_ms": 10.0, "phase": "B_reuse"},
            {"type": "tile", "i": 1, "elapsed_ms": 10.0, "phase": "B_reuse"},
            {"type": "sample", "t_ms": 6000.0, "device": "gpu", "phase": "B_reuse", "gpu_util": 95, "power_w": 80},
            {"type": "sample", "t_ms": 7000.0, "device": "gpu", "phase": "B_reuse", "gpu_util": 95, "power_w": 80},
            {
                "type": "summary",
                "device": "gpu",
                "mode": "B_reuse",
                "concurrency": 1,
                "iterations": 100,
                "tiles_per_s": 100.0,
                "gpu_util_avg": 95.0,
                "gpu_util_p50": 95.0,
                "gpu_util_peak": 98.0,
                "power_avg_w": 80.0,
                "power_peak_w": 85.0,
                "failed": False,
                "wall_ms": 1000.0,
            },
            {
                "type": "summary",
                "event": "verdict",
                "a_tiles_per_s": 50.0,
                "b_tiles_per_s": 100.0,
                "delta_pct": 100.0,
            },
        ],
    )

    res = analyze_jsonl(jsonl, exit_code=0)
    assert res["status"] == "ok"
    assert "phases" in res
    assert set(res["phases"].keys()) == {"A_baseline", "B_reuse"}

    phase_a = res["phases"]["A_baseline"]
    phase_b = res["phases"]["B_reuse"]

    assert phase_a["latency_ms"]["median"] == 20.0
    assert phase_a["tiles_per_sec"] == 50.0
    assert phase_a["gpu_util_pct"]["avg"] == 80.0
    assert phase_a["power_w"]["avg"] == 60.0
    assert phase_a["energy_j_window_total"] == 60.0

    assert phase_b["latency_ms"]["median"] == 10.0
    assert phase_b["tiles_per_sec"] == 100.0
    assert phase_b["gpu_util_pct"]["avg"] == 95.0
    assert phase_b["power_w"]["avg"] == 80.0
    assert phase_b["energy_j_window_total"] == 80.0

    # Top-level metrics stay anchored to B_reuse (not blended with A_baseline or teardown idle)
    assert res["primary_phase"] == "B_reuse"
    assert res["tiles_per_sec"] == 100.0
    assert res["latency_ms"]["median"] == 10.0
    assert res["gpu_util_pct"]["avg"] == 95.0
    assert res["energy_j_window_total"] == 80.0
    assert res["bottleneck_hints"] == []


def test_legacy_untagged_jsonl_backward_compatible(tmp_path: Path) -> None:
    jsonl = tmp_path / "legacy.jsonl"
    _write_jsonl(
        jsonl,
        [
            {"type": "meta", "test": "gpu-efficiency", "concurrency": 1},
            {"type": "tile", "i": 0, "elapsed_ms": 12.0},
            {"type": "tile", "i": 1, "elapsed_ms": 12.0},
            {"type": "sample", "t_ms": 0.0, "device": "gpu", "gpu_util": 50, "power_w": 50},
            {"type": "sample", "t_ms": 1000.0, "device": "gpu", "gpu_util": 50, "power_w": 50},
            {
                "type": "summary",
                "device": "gpu",
                "iterations": 2,
                "tiles_per_s": 83.333,
                "gpu_util_avg": 50.0,
                "power_avg_w": 50.0,
                "power_peak_w": 55.0,
            },
        ],
    )

    res = analyze_jsonl(jsonl)
    assert res["status"] == "ok"
    assert "phases" not in res
    assert res["tiles_completed"] == 2
    assert res["tiles_per_sec"] == 83.333
    assert any(h.startswith("low_gpu_util:") for h in res["bottleneck_hints"])


def test_correctness_gate_failure_preserves_gate_failed_status(tmp_path: Path) -> None:
    jsonl = tmp_path / "reuse-gate.jsonl"
    _write_jsonl(
        jsonl,
        [
            {"type": "meta", "test": "gpu-reuse", "concurrency": 1},
            {
                "type": "summary",
                "event": "correctness",
                "mode_a_vs_b_max_abs": 2.5e-2,
                "mode_b_b_max_abs": 0.0,
                "elements": 1024,
            },
        ],
    )

    res = analyze_jsonl(jsonl, exit_code=6)
    assert res["status"] == "gate_failed"
    assert any(h.startswith("reuse_correctness_failed:") for h in res["bottleneck_hints"])
    _assert_no_perf_hints(res["bottleneck_hints"])


def test_cli_exit_code_flag(tmp_path: Path) -> None:
    jsonl = tmp_path / "cli.jsonl"
    out_json = tmp_path / "cli.json"
    _write_jsonl(
        jsonl,
        [
            {"type": "meta", "test": "gpu-concurrency", "concurrency": 2},
            {"type": "tile", "i": 0, "elapsed_ms": 5.0},
            {"type": "summary", "device": "gpu", "concurrency": 2, "iterations": 1, "tiles_per_s": 200.0},
        ],
    )

    script = Path(__file__).resolve().parent / "analyze_probe.py"
    proc = subprocess.run(
        [sys.executable, str(script), str(jsonl), "--out", str(out_json), "--exit-code", "1"],
        check=True,
        capture_output=True,
        text=True,
    )
    assert proc.returncode == 0
    data = json.loads(out_json.read_text())
    assert data["status"] == "failed"
    assert data["exit_code"] == 1
