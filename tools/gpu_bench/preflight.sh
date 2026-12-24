#!/usr/bin/env bash
set -euo pipefail

# Captures host/GPU/Vulkan fingerprint and noise indicators before/after bench runs.
OUT_FILE="${1:-env.json}"
PHASE="${2:-pre}"

export PATH="/usr/bin:/usr/local/bin:/opt/cuda/bin:$HOME/.local/share/zvm/bin:$PATH"

python3 - "$OUT_FILE" "$PHASE" <<'PY'
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

out_file, phase = sys.argv[1], sys.argv[2]

def run(cmd):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
        return p.returncode, p.stdout.strip(), p.stderr.strip()
    except Exception as e:
        return -1, "", str(e)

gpu_info = {}
noise_flags = {
    "noisy": False,
    "reasons": [],
    "other_gpu_procs": [],
}

rc, out, err = run([
    "nvidia-smi",
    "--query-gpu=index,name,driver_version,memory.total,memory.used,memory.free,temperature.gpu,power.draw,power.limit,clocks.gr,clocks.mem,pstate",
    "--format=csv,noheader,nounits",
])
if rc == 0 and out:
    parts = [p.strip() for p in out.splitlines()[0].split(",")]
    keys = [
        "index", "name", "driver_version",
        "memory_total_mib", "memory_used_mib", "memory_free_mib",
        "temp_c", "power_draw_w", "power_limit_w",
        "clock_gr_mhz", "clock_mem_mhz", "pstate",
    ]
    for k, v in zip(keys, parts):
        if v in ("", "[N/A]", "N/A"):
            gpu_info[k] = None
            continue
        if k in ("index", "memory_total_mib", "memory_used_mib", "memory_free_mib", "clock_gr_mhz", "clock_mem_mhz"):
            try:
                gpu_info[k] = int(float(v))
                continue
            except ValueError:
                pass
        if k in ("temp_c", "power_draw_w", "power_limit_w"):
            try:
                gpu_info[k] = float(v)
                continue
            except ValueError:
                pass
        gpu_info[k] = v
else:
    noise_flags["noisy"] = True
    noise_flags["reasons"].append(f"nvidia-smi unavailable: {err or rc}")

rc_p, out_p, _ = run([
    "nvidia-smi",
    "--query-compute-apps=pid,process_name,used_memory",
    "--format=csv,noheader,nounits",
])
if rc_p == 0 and out_p:
    for line in out_p.splitlines():
        line = line.strip()
        if line:
            noise_flags["other_gpu_procs"].append(line)

mem_used = gpu_info.get("memory_used_mib")
if isinstance(mem_used, (int, float)) and mem_used > 1024:
    noise_flags["noisy"] = True
    noise_flags["reasons"].append(f"high pre-existing VRAM usage: {mem_used} MiB")

temp_c = gpu_info.get("temp_c")
if phase == "pre" and isinstance(temp_c, (int, float)) and temp_c >= 75:
    noise_flags["noisy"] = True
    noise_flags["reasons"].append(f"high GPU temp before bench: {temp_c} C")

# AC power status (best effort on laptops)
power_ac = None
for ps in Path("/sys/class/power_supply").glob("*"):
    try:
        t = (ps / "type").read_text().strip()
        if t == "Mains" and (ps / "online").exists():
            power_ac = (ps / "online").read_text().strip() == "1"
            break
    except Exception:
        pass
if power_ac is False:
    noise_flags["noisy"] = True
    noise_flags["reasons"].append("running on battery (not AC)")

# Vulkan devices
vulkan_devices = []
rc_v, out_v, _ = run(["vulkaninfo", "--summary"])
if rc_v == 0 and out_v:
    current = {}
    for line in out_v.splitlines():
        m = re.match(r"\s*(deviceName|deviceType|driverName|driverVersion|apiVersion)\s*=\s*(.+)", line)
        if m:
            k, v = m.group(1), m.group(2).strip()
            if k == "apiVersion" and current:
                vulkan_devices.append(current)
                current = {}
            current[k] = v
    if current:
        vulkan_devices.append(current)

tools = {name: shutil.which(name) for name in ["xmake", "clang++", "g++", "zig", "glslangValidator", "spirv-opt", "nvcc", "python3"]}

data = {
    "timestamp_unix": int(time.time()),
    "phase": phase,
    "hostname": os.uname().nodename,
    "kernel": os.uname().release,
    "power_ac": power_ac,
    "gpu": gpu_info,
    "vulkan_devices": vulkan_devices,
    "noise_flags": noise_flags,
    "tools": tools,
}

Path(out_file).write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n")
print(f"[preflight:{phase}] GPU={gpu_info.get('name')} VRAM={gpu_info.get('memory_used_mib')}/{gpu_info.get('memory_total_mib')}MiB temp={gpu_info.get('temp_c')}C ac={power_ac} noisy={noise_flags['noisy']}")
PY
