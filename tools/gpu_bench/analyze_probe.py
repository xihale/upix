#!/usr/bin/env python3
"""Analyze upix-perf JSONL output into Loop-friendly metrics, hotspot hints, and diffs."""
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
        key = event.replace(":", "_").replace("-", "_")
        metrics[key] = round(val, 4) if ("." in val_s) else int(val)
    cycles = metrics.get("cycles_u") or metrics.get("cycles")
    instr = metrics.get("instructions_u") or metrics.get("instructions")
    if isinstance(cycles, (int, float)) and isinstance(instr, (int, float)) and cycles > 0:
        metrics["ipc_u"] = round(instr / cycles, 3)
    return metrics


def analyze_jsonl(jsonl_path: Path, perf_stat_path: Path | None = None) -> dict[str, Any]:
    samples_gpu: list[dict[str, Any]] = []
    samples_cpu: list[dict[str, Any]] = []
    tile_ms: list[float] = []
    meta: list[dict[str, Any]] = []
    summaries: list[dict[str, Any]] = []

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
            if rtype == "meta":
                meta.append(rec)
            elif rtype == "sample":
                if rec.get("device") == "gpu":
                    samples_gpu.append(rec)
                else:
                    samples_cpu.append(rec)
            elif rtype == "tile" and isinstance(rec.get("elapsed_ms"), (int, float)):
                tile_ms.append(float(rec["elapsed_ms"]))
            elif rtype == "summary":
                summaries.append(rec)

    out: dict[str, Any] = {
        "records": {
            "gpu_samples": len(samples_gpu),
            "cpu_samples": len(samples_cpu),
            "tiles": len(tile_ms),
        },
        "bottleneck_hints": [],
    }

    # Tile latency distribution
    if tile_ms:
        s = sorted(tile_ms)
        mean = statistics.fmean(s)
        stdev = statistics.pstdev(s) if len(s) > 1 else 0.0
        total_s = sum(s) / 1000.0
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
        out["tiles_completed"] = len(s)
        out["tiles_per_sec"] = round(len(s) / total_s, 3) if total_s > 0 else 0.0

    # NVML GPU power/util/clock/memory stats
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
            "avg": round(statistics.fmean(ps), 3),
            "min": round(ps[0], 3),
            "p95": round(percentile(ps, 95), 3),
            "max": round(ps[-1], 3),
        }
        out["energy_j_total"] = round(energy_j, 4)

    utils = [float(r["gpu_util"]) for r in samples_gpu if isinstance(r.get("gpu_util"), (int, float))]
    if utils:
        us = sorted(utils)
        out["gpu_util_pct"] = {
            "avg": round(statistics.fmean(us), 2),
            "p95": round(percentile(us, 95), 2),
            "max": round(us[-1], 2),
        }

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

    cpu_utils = [float(r["cpu_util"]) for r in samples_gpu if isinstance(r.get("cpu_util"), (int, float))]
    if cpu_utils:
        out["cpu_util_pct_avg"] = round(statistics.fmean(cpu_utils), 2)

    # Derived power-efficiency metrics
    eff: dict[str, float] = {}
    energy = out.get("energy_j_total", 0.0)
    tiles = out.get("tiles_completed", 0)
    tps = out.get("tiles_per_sec", 0.0)
    p_avg = out.get("power_w", {}).get("avg", 0.0)
    if energy > 0 and tiles > 0:
        eff["energy_j_per_tile"] = round(energy / tiles, 5)
        eff["tiles_per_joule"] = round(tiles / energy, 4)
    if tps > 0 and p_avg > 0:
        eff["tiles_per_sec_per_watt"] = round(tps / p_avg, 4)
    if eff:
        out["efficiency"] = eff

    if perf_stat_path is not None:
        ps_metrics = parse_perf_stat(perf_stat_path)
        if ps_metrics:
            out["perf_stat"] = ps_metrics

    # Automated bottleneck hints for the optimization Loop
    hints: list[str] = []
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

    if meta:
        out["meta"] = meta[0]
    if summaries:
        out["upix_perf_summary"] = summaries[-1]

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
    args = ap.parse_args()

    res = analyze_jsonl(args.jsonl, args.perf_stat)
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
