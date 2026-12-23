"""Concurrency suite: mixed-format parallel clients (pixel-identical outputs),
same-path collision (atomic publish regression), model hot-switching (blob
discipline), and inline+daemon sharing one GPU."""

import os
import socket
import struct
import threading
import time

import numpy as np

from lib import (
    Checks,
    HEADER,
    MAGIC,
    MSG_SERVE_PROGRESS,
    MSG_SERVE_REQUEST,
    MSG_SERVE_RESPONSE,
    _recv_exact,
    frame,
    parse_response,
    pixels,
    send_request,
    serve_request,
)

MODEL_A = b"NomosUni-SPAN-x2"


def _send_request_with_progress(sock_path, payload, timeout=180.0):
    """Send one ServeRequest and return (response_dict, [(completed, total, stage), ...])."""
    progress = []
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(timeout)
        s.connect(sock_path)
        s.sendall(frame(MSG_SERVE_REQUEST, payload))
        while True:
            magic, mtype, plen = HEADER.unpack(_recv_exact(s, 14)[:10])
            if magic != MAGIC:
                raise ValueError("daemon sent bad magic")
            data = _recv_exact(s, plen) if plen else b""
            if mtype == MSG_SERVE_PROGRESS:
                if len(data) != 12:
                    raise ValueError(f"bad progress payload length: {len(data)}")
                progress.append(struct.unpack("<III", data))
            elif mtype == MSG_SERVE_RESPONSE:
                return parse_response(data), progress


def run(daemon, corpus, work_dir, checks: Checks, model_b=MODEL_A):
    sock = daemon.sock
    out = os.path.join(work_dir, "out")
    os.makedirs(out, exist_ok=True)
    inp = corpus["std256.png"]
    failures = []

    def req(model, fmt, outp, timeout=300):
        return send_request(sock, serve_request(
            model, fmt.encode(), 0, 16, 90, str(inp).encode(),
            str(outp).encode()), timeout=timeout)

    # serial references (same daemon, same device) for pixel comparisons
    ref = {}
    for fmt in ("png", "jpg", "webp"):
        r = req(MODEL_A, fmt, os.path.join(out, f"ref_{fmt}"))
        if not (r["ok"] == 1 and r["w"] == 512):
            checks.check(f"reference {fmt}", False, str(r))
            return
        ref[fmt] = pixels(r["path"])
    ref_px = ref

    # ── C1: 16 clients x 3 formats, unique outputs ──────────────────────────
    errors, paths, lock = [], {}, threading.Lock()

    def worker(wid):
        for i, fmt in enumerate(("png", "jpg", "webp")):
            outp = os.path.join(out, f"c1_{wid}_{i}")
            try:
                r = req(MODEL_A, fmt, outp)
                if r["ok"] != 1:
                    errors.append(f"w{wid}#{fmt}: {r['error']}")
                else:
                    with lock:
                        paths[(fmt, wid)] = r["path"]
            except Exception as e:  # noqa: BLE001 — reported as failure
                errors.append(f"w{wid}#{fmt}: EXC {e}")

    threads = [threading.Thread(target=worker, args=(w,)) for w in range(16)]
    [t.start() for t in threads]
    [t.join() for t in threads]
    checks.check("C1 48 parallel requests all ok", not errors,
                 "; ".join(errors[:3]))
    checks.check("C1 all 48 outputs exist", len(paths) == 48,
                 f"{len(paths)}/48")
    mism = [p for (fmt, _), p in sorted(paths.items())
            if fmt == "png" and not (pixels(p) == ref_px["png"]).all()]
    checks.check("C1 png pixel-identical to reference", not mism, str(mism[:2]))
    mism = [p for (fmt, _), p in sorted(paths.items())
            if fmt == "jpg" and not (pixels(p) == ref_px["jpg"]).all()]
    checks.check("C1 jpg pixel-identical to reference", not mism, str(mism[:2]))
    maxd = max(abs(pixels(p).astype(int) - ref_px["webp"].astype(int)).max()
               for (fmt, _), p in paths.items() if fmt == "webp")
    checks.check("C1 webp within lossy tolerance", maxd <= 3, f"maxdiff={maxd}")

    # ── C2: 8 clients racing on ONE output path (atomic publish) ────────────
    coll = os.path.join(out, "collision.png")
    if os.path.exists(coll):
        os.unlink(coll)
    cerrs = []

    def collide(_):
        try:
            r = req(MODEL_A, "png", coll)
            if r["ok"] != 1:
                cerrs.append(r["error"])
        except Exception as e:  # noqa: BLE001
            cerrs.append(str(e))

    threads = [threading.Thread(target=collide, args=(w,)) for w in range(8)]
    [t.start() for t in threads]
    [t.join() for t in threads]
    checks.check("C2 all 8 racers report ok", not cerrs, "; ".join(cerrs[:3]))
    try:
        checks.check("C2 final file pixel-identical",
                     (pixels(coll) == ref_px["png"]).all())
    except Exception as e:  # noqa: BLE001
        checks.check("C2 final file valid", False, str(e))
    leftovers = [f for f in os.listdir(out) if ".upix-tmp-" in f]
    checks.check("C2 no staging leftovers", not leftovers, str(leftovers))

    # ── C3: model hot-switching (load/unload discipline under the lock) ─────
    if model_b and model_b != MODEL_A:
        errs = []

        def switch(model, wid):
            for i in range(5):
                try:
                    r = req(model, "png",
                            os.path.join(out, f"c3_{wid}_{i}.png"))
                    if r["ok"] != 1:
                        errs.append(f"w{wid}#{i}: {r['error']}")
                except Exception as e:  # noqa: BLE001
                    errs.append(f"w{wid}#{i}: EXC {e}")

        th = [threading.Thread(target=switch, args=(MODEL_A, 0)),
              threading.Thread(target=switch, args=(model_b, 1))]
        [t.start() for t in th]
        [t.join() for t in th]
        checks.check("C3 10 hot-switch requests ok", not errs,
                     "; ".join(errs[:3]))
        if not errs:
            a = pixels(os.path.join(out, "c3_0_0.png"))
            b = pixels(os.path.join(out, "c3_1_0.png"))
            checks.check("C3 models produce distinct outputs",
                         not (a == b).all(),
                         f"maxdiff={abs(a.astype(int)-b.astype(int)).max()}")
            checks.check("C3 same-model outputs stable",
                         (a == pixels(os.path.join(out, "c3_0_4.png"))).all())
    else:
        checks.info("C3 skipped: only one model available")

    # ── C4: inline CLI (--no-daemon) racing the daemon on the same GPU ──────
    # Tile size is pinned on both sides: auto-tile is environment-dependent
    # (free VRAM, tps cache), so only a pinned grid makes the two paths
    # pixel-comparable.
    ierrs = []
    C4_TILE = 256

    def inline():
        for i in range(2):
            # Pin the model and models dir: without --model the inline CLI
            # picks "first available" in models_dir, which is not MODEL_A
            # when several models are installed (CI downloads 7, including
            # scale-1 Archivist-Medium-Compact-x1 → wrong output size).
            r = subprocess_run(daemon, ["--no-daemon", str(inp),
                                        os.path.join(out, f"c4_{i}.png"),
                                        "--model", daemon.model,
                                        "--models", daemon.models_dir,
                                        "--tile-size", str(C4_TILE)])
            if r.returncode != 0:
                ierrs.append(f"#{i} rc={r.returncode}")

    def served():
        for i in range(4):
            try:
                r = send_request(sock, serve_request(
                    MODEL_A, b"png", C4_TILE, 16, 90, str(inp).encode(),
                    os.path.join(out, f"c4d_{i}.png").encode()), timeout=300)
                if r["ok"] != 1:
                    ierrs.append(f"daemon #{i}: {r['error']}")
            except Exception as e:  # noqa: BLE001
                ierrs.append(f"daemon #{i}: {e}")

    th = [threading.Thread(target=inline), threading.Thread(target=served)]
    [t.start() for t in th]
    [t.join() for t in th]
    checks.check("C4 inline+daemon concurrent ok", not ierrs,
                 "; ".join(ierrs[:2]))
    if not ierrs:
        from PIL import Image
        shape_ok = all(
            Image.open(os.path.join(out, f"c4_{i}.png")).size == (512, 512)
            for i in range(2))
        checks.check("C4 concurrent inline outputs correct shape", shape_ok)
        # Cross-path pixel check. The daemon's engine and the CLI's engine
        # initialize differently (free VRAM / thread topology at spawn time),
        # which shifts fp16/fp32 reduction scheduling: outputs agree within a
        # small global luminance offset (observed PSNR 26.8-27.2dB,
        # maxdiff 43-64, on both GPU and CPU; bit-identical when only one
        # engine exists). The thresholds catch real corruption — tearing,
        # black bands, the wrong model — which lands far below them.
        r = send_request(sock, serve_request(
            MODEL_A, b"png", C4_TILE, 16, 90, str(inp).encode(),
            os.path.join(out, "c4d_serial.png").encode()), timeout=300)
        checks.check("C4 serial daemon rc ok", r["ok"] == 1, str(r))
        r2 = subprocess_run(daemon, ["--no-daemon", str(inp),
                                     os.path.join(out, "c4_serial.png"),
                                     "--model", daemon.model,
                                     "--models", daemon.models_dir,
                                     "--tile-size", str(C4_TILE)])
        checks.check("C4 serial inline rc=0", r2.returncode == 0,
                     f"rc={r2.returncode}")
        a = pixels(os.path.join(out, "c4_serial.png")).astype(float)
        b = pixels(os.path.join(out, "c4d_serial.png")).astype(float)
        mse = ((a - b) ** 2).mean()
        psnr = 10 * np.log10(255 ** 2 / mse) if mse else float("inf")
        checks.check("C4 cross-path pixels sane (PSNR>=24, maxdiff<=96)",
                     psnr >= 24.0 and abs(a - b).max() <= 96,
                     f"PSNR={psnr:.1f}dB maxdiff={abs(a - b).max():.0f}")

    # ── C5: stalled reader does not block a concurrent healthy client ───────
    # A slow reader submits a many-tile request (tile=24, overlap=0 on 256x256
    # -> 121 tiles -> 101 whole-percent MSG_SERVE_PROGRESS frames, exceeding
    # the ~70-frame AF_UNIX kernel send buffer) and never drains its socket.
    # Because progress writes are decoupled from engine_mutex_, the healthy
    # client must complete in normal inference time instead of stalling behind
    # the slow reader's 30-second socket write timeout.
    c5_base_out = os.path.join(out, "c5_baseline.png")
    t_base0 = time.monotonic()
    base_resp, base_prog = _send_request_with_progress(
        sock,
        serve_request(MODEL_A, b"png", 64, 16, 90, str(inp).encode(),
                      c5_base_out.encode()),
        timeout=120,
    )
    baseline_s = time.monotonic() - t_base0
    checks.check("C5 baseline healthy request ok", base_resp["ok"] == 1,
                 str(base_resp))
    base_stage0 = [p for p in base_prog if p[2] == 0]
    base_stage1 = [p for p in base_prog if p[2] == 1]
    checks.check("C5 baseline received live progress frames",
                 len(base_stage0) >= 2 and len(base_stage1) == 1,
                 f"stage0={len(base_stage0)} stage1={len(base_stage1)}")

    stalled = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    stalled.settimeout(10)
    stalled.connect(sock)
    stalled_out = os.path.join(out, "c5_stalled.png")
    stalled.sendall(frame(MSG_SERVE_REQUEST, serve_request(
        MODEL_A, b"png", 24, 0, 90, str(inp).encode(), stalled_out.encode())))
    # Let the stalled request acquire engine_mutex_ and begin emitting progress.
    time.sleep(0.05)

    c5_healthy_out = os.path.join(out, "c5_healthy.png")
    t_h0 = time.monotonic()
    healthy_err = ""
    healthy_resp = None
    healthy_prog = []
    try:
        # 20s timeout is well below the 30s kServeIoTimeoutMs stall on an
        # unfixed daemon, while giving plenty of headroom for two CPU images.
        healthy_resp, healthy_prog = _send_request_with_progress(
            sock,
            serve_request(MODEL_A, b"png", 64, 16, 90, str(inp).encode(),
                          c5_healthy_out.encode()),
            timeout=20.0,
        )
    except Exception as e:  # noqa: BLE001 — timeout/failure reported as check
        healthy_err = f"{type(e).__name__}: {e}"
    healthy_s = time.monotonic() - t_h0
    stalled.close()

    checks.info(
        f"C5 latency: baseline={baseline_s:.2f}s, "
        f"healthy_under_stalled={healthy_s:.2f}s"
    )
    checks.check("C5 healthy client ok under stalled reader",
                 healthy_resp is not None and healthy_resp["ok"] == 1,
                 healthy_err or str(healthy_resp))
    # Threshold must be strictly below the 30s kServeIoTimeoutMs write stall.
    max_allowed_s = min(15.0, max(8.0, baseline_s * 8.0))
    checks.check(
        f"C5 healthy client not stalled (<{max_allowed_s:.1f}s vs 30s timeout)",
        not healthy_err and healthy_s < max_allowed_s,
        f"healthy={healthy_s:.2f}s baseline={baseline_s:.2f}s err={healthy_err}",
    )
    if healthy_resp and healthy_resp["ok"] == 1:
        h_stage0 = [p for p in healthy_prog if p[2] == 0]
        h_stage1 = [p for p in healthy_prog if p[2] == 1]
        checks.check("C5 healthy client received live progress frames",
                     len(h_stage0) >= 2 and len(h_stage1) == 1,
                     f"stage0={len(h_stage0)} stage1={len(h_stage1)}")
        checks.check("C5 healthy output pixel-identical to baseline",
                     (pixels(c5_healthy_out) == pixels(c5_base_out)).all())


def subprocess_run(daemon, args):
    import subprocess
    return subprocess.run([daemon.binary, *args], env=daemon.env(),
                          capture_output=True, timeout=600)
