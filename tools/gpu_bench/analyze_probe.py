#!/usr/bin/env python3
"""Analyze upix-perf JSONL output into accurate, Loop-friendly metrics and hotspot hints."""
from __future__ import annotations

import argparse
import json
import math
import statistics
import sys
from pathlib import Path
from typing import Any


def percentile(sorted_vals: list[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    k = (len(sorted_vals) - 1) * (pct / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return sorted_vals[int(k)]
    return sorted_vals[f] * (c - k) + sorted_vals[c] * (k - f)


def parse_perf_stat(path: Path) -> dict[str, Any]:
    if not path.exists():
        return {}
    metrics: dict[str, Any] = {}
    for line in path.read_text(errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(",")
        if len(parts) < 3:
            continue
        val_s, _unit, event = parts[0].strip(), parts[1].strip(), parts[2].strip()
        if not val_s or val_s in ("<not supported>", "<not counted>"):
            continue
        try:
            val = float(val_s)
        except ValueError:
            continue
        key = event.replace(":", "_").replace("-", "_").replace("/", "_")
        metrics[key] = round(val, 4) if ("." in val_s) else int(val)

    def add_ratio(num_keys: tuple[str, ...], den_keys: tuple[str, ...], out_key: str, scale: float = 1.0) -> None:
        num = next((metrics[k] for k in num_keys if isinstance(metrics.get(k), (int, float))), None)
        den = next((metrics[k] for k in den_keys if isinstance(metrics.get(k), (int, float))), None)
        if num is not None and den is not None and den > 0:
            metrics[out_key] = round((num / den) * scale, 3)

    add_ratio(("instructions_u", "instructions"), ("cycles_u", "cycles"), "ipc_u")
    add_ratio(("cpu_core_instructions_u",), ("cpu_core_cycles_u",), "ipc_core_u")
    add_ratio(("cpu_atom_instructions_u",), ("cpu_atom_cycles_u",), "ipc_atom_u")
    add_ratio(("cpu_core_branch_misses_u",), ("cpu_core_branches_u",), "branch_miss_pct_core", 100.0)
    add_ratio(("cpu_atom_branch_misses_u",), ("cpu_atom_branches_u",), "branch_miss_pct_atom", 100.0)
    add_ratio(("branch_misses_u", "branch_misses"), ("branches_u", "branches"), "branch_miss_pct", 100.0)
    return metrics


def _compute_metrics(
    tile_ms: list[float],
    samples_gpu: list[dict[str, Any]],
    summary: dict[str, Any],
    concurrency: int,
) -> dict[str, Any]:
    out: dict[str, Any] = {}

    # Tile latency distribution (from individual tile events)
    if tile_ms:
        s = sorted(tile_ms)
        mean = statistics.fmean(s)
        stdev = statistics.pstdev(s) if len(s) > 1 else 0.0
        out["latency_ms"] = {
            "min": round(s[0], 4),
            "median": round(statistics.median(s), 4),
            "mean": round(mean, 4),
            "p95": round(percentile(s, 95), 4),
            "p99": round(percentile(s, 99), 4),
            "max": round(s[-1], 4),
            "stddev": round(stdev, 4),
            "cv_pct": round((stdev / mean * 100.0) if mean > 0 else 0.0, 2),
        }
        if isinstance(summary.get("iterations"), (int, float)):
            out["tiles_completed"] = int(summary["iterations"])
        else:
            out["tiles_completed"] = len(s)
        # Prefer upix-perf's wall-clock throughput so multi-engine concurrency is accurate.
        if isinstance(summary.get("tiles_per_s"), (int, float)):
            out["tiles_per_sec"] = round(float(summary["tiles_per_s"]), 3)
        else:
            total_s = sum(s) / 1000.0
            out["tiles_per_sec"] = round((len(s) / total_s) * concurrency, 3) if total_s > 0 else 0.0
    elif isinstance(summary.get("tiles_per_s"), (int, float)):
        out["tiles_per_sec"] = round(float(summary["tiles_per_s"]), 3)
        if isinstance(summary.get("iterations"), (int, float)):
            out["tiles_completed"] = int(summary["iterations"])

    # NVML GPU power / utilization / clock / memory stats
    power_pts = [
        (float(r["t_ms"]), float(r["power_w"]))
        for r in samples_gpu
        if isinstance(r.get("t_ms"), (int, float)) and isinstance(r.get("power_w"), (int, float))
    ]
    if power_pts:
        power_pts.sort(key=lambda x: x[0])
        ps = sorted(p for _, p in power_pts)
        energy_j = 0.0
        for (t0, p0), (t1, p1) in zip(power_pts, power_pts[1:]):
            dt_s = max(0.0, (t1 - t0) / 1000.0)
            energy_j += 0.5 * (p0 + p1) * dt_s
        out["power_w"] = {
            "avg": round(float(summary.get("power_avg_w", statistics.fmean(ps))), 3),
            "min": round(ps[0], 3),
            "p95": round(percentile(ps, 95), 3),
            "max": round(float(summary.get("power_peak_w", ps[-1])), 3),
        }
        out["energy_j_window_total"] = round(energy_j, 4)
    elif isinstance(summary.get("power_avg_w"), (int, float)):
        out["power_w"] = {
            "avg": round(float(summary["power_avg_w"]), 3),
            "max": round(float(summary.get("power_peak_w", summary["power_avg_w"])), 3),
        }

    utils = [float(r["gpu_util"]) for r in samples_gpu if isinstance(r.get("gpu_util"), (int, float))]
    if utils:
        us = sorted(utils)
        out["gpu_util_pct"] = {
            "avg": round(float(summary.get("gpu_util_avg", statistics.fmean(us))), 2),
            "p50": round(float(summary.get("gpu_util_p50", statistics.median(us))), 2),
            "p95": round(percentile(us, 95), 2),
            "max": round(float(summary.get("gpu_util_peak", us[-1])), 2),
        }
        if isinstance(summary.get("active_ratio"), (int, float)):
            out["gpu_util_pct"]["active_ratio"] = round(float(summary["active_ratio"]), 2)

    clocks = [float(r["graphics_clock"]) for r in samples_gpu if isinstance(r.get("graphics_clock"), (int, float))]
    if clocks:
        cs = sorted(clocks)
        drop_pct = ((cs[-1] - cs[0]) / cs[-1] * 100.0) if cs[-1] > 0 else 0.0
        out["gpu_clock_mhz"] = {
            "avg": round(statistics.fmean(cs), 1),
            "min": round(cs[0], 1),
            "max": round(cs[-1], 1),
            "spread_pct": round(drop_pct, 2),
        }

    mems = [float(r["mem_used_mb"]) for r in samples_gpu if isinstance(r.get("mem_used_mb"), (int, float))]
    if mems:
        out["gpu_mem_used_mb_max"] = round(max(mems), 1)
    if isinstance(summary.get("mem_avg_mb"), (int, float)):
        out["gpu_mem_used_mb_avg"] = round(float(summary["mem_avg_mb"]), 1)

    cpu_utils = [float(r["cpu_util"]) for r in samples_gpu if isinstance(r.get("cpu_util"), (int, float))]
    if cpu_utils:
        out["cpu_util_pct_avg"] = round(statistics.fmean(cpu_utils), 2)

    # Steady-state power efficiency using wall-clock throughput and avg power (avoids warmup energy skew)
    eff: dict[str, float] = {}
    tps = out.get("tiles_per_sec", 0.0)
    p_avg = out.get("power_w", {}).get("avg", 0.0)
    if tps > 0 and p_avg > 0:
        eff["energy_j_per_tile"] = round(p_avg / tps, 5)
        eff["tiles_per_joule"] = round(tps / p_avg, 4)
        eff["tiles_per_sec_per_watt"] = round(tps / p_avg, 4)
    if eff:
        out["efficiency"] = eff

    return out


def analyze_jsonl(
    jsonl_path: Path,
    perf_stat_path: Path | None = None,
    exit_code: int | None = None,
) -> dict[str, Any]:
    samples_gpu: list[dict[str, Any]] = []
    samples_cpu: list[dict[str, Any]] = []
    tile_ms: list[float] = []
    meta: list[dict[str, Any]] = []
    summaries: list[dict[str, Any]] = []
    correctness_events: list[dict[str, Any]] = []
    phase_tiles: dict[str, list[float]] = {}
    phase_samples_gpu: dict[str, list[dict[str, Any]]] = {}
    phase_summaries: dict[str, dict[str, Any]] = {}
    phase_order: list[str] = []

    def note_phase(name: str) -> None:
        if name not in phase_order:
            phase_order.append(name)

    if jsonl_path.exists():
        for raw in jsonl_path.read_text(errors="replace").splitlines():
            raw = raw.strip()
            if not raw or not raw.startswith("{"):
                continue
            try:
                rec = json.loads(raw)
            except json.JSONDecodeError:
                continue
            rtype = rec.get("type")
            phase = rec.get("phase") if isinstance(rec.get("phase"), str) and rec.get("phase") else None
            if rtype == "meta":
                meta.append(rec)
            elif rtype == "sample":
                if rec.get("device") == "gpu":
                    samples_gpu.append(rec)
                    if phase is not None:
                        note_phase(phase)
                        phase_samples_gpu.setdefault(phase, []).append(rec)
                else:
                    samples_cpu.append(rec)
            elif rtype == "tile" and isinstance(rec.get("elapsed_ms"), (int, float)):
                val = float(rec["elapsed_ms"])
                tile_ms.append(val)
                if phase is not None:
                    note_phase(phase)
                    phase_tiles.setdefault(phase, []).append(val)
            elif rtype == "summary":
                if rec.get("event") == "correctness":
                    correctness_events.append(rec)
                else:
                    summaries.append(rec)
                    mode = rec.get("mode")
                    if isinstance(mode, str) and mode:
                        phase_summaries[mode] = rec

    summary = summaries[-1] if summaries else {}
    meta0 = meta[0] if meta else {}
    concurrency = int(summary.get("concurrency") or meta0.get("concurrency") or 1)

    out: dict[str, Any] = {
        "status": "ok",
        "concurrency": concurrency,
        "records": {
            "gpu_samples": len(samples_gpu),
            "cpu_samples": len(samples_cpu),
            "tiles": len(tile_ms),
        },
        "bottleneck_hints": [],
    }
    if exit_code is not None:
        out["exit_code"] = exit_code

    if correctness_events:
        ce = correctness_events[-1]
        out["correctness_gate"] = ce
        ab = ce.get("mode_a_vs_b_max_abs")
        bb = ce.get("mode_b_b_max_abs")
        if isinstance(ab, (int, float)) and ab > 1e-3 and not summaries:
            out["status"] = "gate_failed"
            out["bottleneck_hints"].append(
                f"reuse_correctness_failed: mode_a_vs_b_max_abs={ab:.3e}, mode_b_b_max_abs={bb:.3e}"
            )

    has_phase_events = bool(phase_tiles or phase_samples_gpu)
    if has_phase_events:
        for mode_name in phase_summaries:
            note_phase(mode_name)
        phases: dict[str, dict[str, Any]] = {}
        for pname in phase_order:
            p_tiles = phase_tiles.get(pname, [])
            p_samples = phase_samples_gpu.get(pname, [])
            p_summary = phase_summaries.get(pname, {})
            p_metrics = _compute_metrics(p_tiles, p_samples, p_summary, concurrency)
            p_metrics["records"] = {
                "gpu_samples": len(p_samples),
                "tiles": len(p_tiles),
            }
            phases[pname] = p_metrics
        out["phases"] = phases

        anchor_phase = "B_reuse" if "B_reuse" in phases else phase_order[0]
        out["primary_phase"] = anchor_phase
        for key, value in phases[anchor_phase].items():
            if key != "records":
                out[key] = value
    else:
        out.update(_compute_metrics(tile_ms, samples_gpu, summary, concurrency))

    if perf_stat_path is not None:
        ps_metrics = parse_perf_stat(perf_stat_path)
        if ps_metrics:
            out["perf_stat"] = ps_metrics

    # Strict failure status checks (preserve gate_failed for correctness gate aborts).
    if out["status"] != "gate_failed":
        failure_reasons: list[str] = []
        if exit_code is not None and exit_code != 0:
            failure_reasons.append(f"exit_code={exit_code}")
        if any(rec.get("failed") is True or rec.get("status") == "failed" for rec in summaries):
            failure_reasons.append("summary_failed")
        tiles_completed = out.get("tiles_completed", 0)
        tiles_per_sec = out.get("tiles_per_sec", 0.0)
        if not isinstance(tiles_completed, (int, float)) or tiles_completed <= 0:
            failure_reasons.append("zero_tiles_completed")
        if not isinstance(tiles_per_sec, (int, float)) or tiles_per_sec <= 0.0:
            failure_reasons.append("zero_throughput")
        if has_phase_events:
            for pname, pdata in out["phases"].items():
                p_tiles_completed = pdata.get("tiles_completed", 0)
                p_tps = pdata.get("tiles_per_sec", 0.0)
                if (
                    not isinstance(p_tiles_completed, (int, float))
                    or p_tiles_completed <= 0
                    or not isinstance(p_tps, (int, float))
                    or p_tps <= 0.0
                ):
                    failure_reasons.append(f"phase_{pname}_failed")
        if failure_reasons:
            out["status"] = "failed"
            out["bottleneck_hints"].append(f"benchmark_failed: {', '.join(failure_reasons)}")

    # Automated bottleneck hints for the optimization Loop
    hints: list[str] = list(out["bottleneck_hints"])
    if out["status"] == "ok":
        if out.get("gpu_util_pct", {}).get("avg", 100.0) < 65.0:
            hints.append(
                "low_gpu_util: avg gpu_util < 65% — likely host/CPU overhead, sync/fence stalls, or small tile launch bottleneck"
            )
        if out.get("latency_ms", {}).get("cv_pct", 0.0) > 15.0:
            hints.append(
                "high_latency_jitter: tile latency CV > 15% — check buffer allocation, VkCompute reuse, or background GPU contention"
            )
        if out.get("gpu_clock_mhz", {}).get("spread_pct", 0.0) > 20.0:
            hints.append(
                "clock_variance: GPU clock spread > 20% — possible ramp-up, power cap, or thermal throttling"
            )
        if out.get("cpu_util_pct_avg", 0.0) > 70.0 and out.get("gpu_util_pct", {}).get("avg", 100.0) < 80.0:
            hints.append(
                "host_cpu_bound: high CPU util with headroom on GPU — inspect pre/post-processing, copies, or command submission"
            )
    out["bottleneck_hints"] = hints

    if meta0:
        out["meta"] = meta0
    if summary:
        out["upix_perf_summary"] = summary

    return out


def compute_delta(cur: dict[str, Any], base: dict[str, Any]) -> dict[str, Any]:
    deltas: dict[str, Any] = {}
    pairs = [
        ("tiles_per_sec", cur.get("tiles_per_sec"), base.get("tiles_per_sec")),
        ("latency_ms_median", cur.get("latency_ms", {}).get("median"), base.get("latency_ms", {}).get("median")),
        ("power_w_avg", cur.get("power_w", {}).get("avg"), base.get("power_w", {}).get("avg")),
        ("energy_j_per_tile", cur.get("efficiency", {}).get("energy_j_per_tile"), base.get("efficiency", {}).get("energy_j_per_tile")),
        ("tiles_per_joule", cur.get("efficiency", {}).get("tiles_per_joule"), base.get("efficiency", {}).get("tiles_per_joule")),
    ]
    for name, c, b in pairs:
        if isinstance(c, (int, float)) and isinstance(b, (int, float)) and b != 0:
            deltas[f"{name}_pct"] = round((c - b) / b * 100.0, 2)
    return deltas


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("jsonl", type=Path)
    ap.add_argument("--perf-stat", type=Path, default=None)
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--baseline", type=Path, default=None)
    ap.add_argument("--exit-code", type=int, default=None)
    args = ap.parse_args()

    res = analyze_jsonl(args.jsonl, args.perf_stat, exit_code=args.exit_code)
    if args.baseline and args.baseline.exists():
        try:
            base = json.loads(args.baseline.read_text())
            d = compute_delta(res, base)
            if d:
                res["delta_vs_baseline"] = d
        except Exception:
            pass

    text = json.dumps(res, indent=2, ensure_ascii=False) + "\n"
    if args.out:
        args.out.write_text(text)
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
