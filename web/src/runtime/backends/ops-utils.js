// Shared operator lowering helpers used by both WebGPU and WebNN backends.

export function resolveConvPads(inW, inH, kextW, kextH, sw, sh, pl, pr, pt, pb) {
  let outPl = Math.max(0, pl);
  let outPr = Math.max(0, pr);
  if (pl === -233 || pl === -234) {
    const wpad = Math.max(0, kextW + Math.floor((inW - 1) / sw) * sw - inW);
    outPl = pl === -233 ? Math.floor(wpad / 2) : wpad - Math.floor(wpad / 2);
    outPr = wpad - outPl;
  }
  let outPt = Math.max(0, pt);
  let outPb = Math.max(0, pb);
  if (pt === -233 || pt === -234) {
    const hpad = Math.max(0, kextH + Math.floor((inH - 1) / sh) * sh - inH);
    outPt = pt === -233 ? Math.floor(hpad / 2) : hpad - Math.floor(hpad / 2);
    outPb = hpad - outPt;
  }
  return [outPl, outPr, outPt, outPb];
}

export function resolveCropBounds(inC, inH, inW, op) {
  const { starts = [], ends = [], axes = [] } = op;
  if (starts.length > 0 && starts.length === ends.length) {
    let cs = 0; let ce = inC;
    let hs = 0; let he = inH;
    let ws = 0; let we = inW;
    const resolve = (val, dim, isEnd) => {
      if (isEnd && (val === -233 || val >= 0x7fffffff)) return dim;
      const r = val < 0 ? dim + val : val;
      return Math.max(0, Math.min(dim, r));
    };
    for (let i = 0; i < starts.length; i += 1) {
      const rawAxis = axes[i] !== undefined ? axes[i] : i;
      const norm = rawAxis < 0 ? 3 + rawAxis : rawAxis;
      if (norm === 0) { cs = resolve(starts[i], inC, false); ce = resolve(ends[i], inC, true); }
      else if (norm === 1) { hs = resolve(starts[i], inH, false); he = resolve(ends[i], inH, true); }
      else if (norm === 2) { ws = resolve(starts[i], inW, false); we = resolve(ends[i], inW, true); }
    }
    return [cs, Math.max(cs, ce), hs, Math.max(hs, he), ws, Math.max(ws, we)];
  }
  const cs = Math.max(0, op.coffset || 0);
  const ce = (op.outc === -233 || op.outc <= 0)
    ? Math.max(cs, inC - Math.max(0, op.coffset2 || 0))
    : Math.min(inC, cs + op.outc);
  const hs = Math.max(0, op.hoffset || 0);
  const he = (op.outh === -233 || op.outh <= 0)
    ? Math.max(hs, inH - Math.max(0, op.hoffset2 || 0))
    : Math.min(inH, hs + op.outh);
  const ws = Math.max(0, op.woffset || 0);
  const we = (op.outw === -233 || op.outw <= 0)
    ? Math.max(ws, inW - Math.max(0, op.woffset2 || 0))
    : Math.min(inW, ws + op.outw);
  return [cs, ce, hs, he, ws, we];
}

export function resolveSliceChannels(inC, nTops, op) {
  const sizes = [];
  if (op.indices && op.indices.length > 0) {
    let prev = 0;
    for (const rawIdx of op.indices) {
      const pos = rawIdx < 0 ? Math.max(0, inC + rawIdx) : Math.min(inC, rawIdx);
      sizes.push(Math.max(0, pos - prev));
      prev = pos;
    }
    sizes.push(Math.max(0, inC - prev));
  } else if (op.slices && op.slices.length > 0) {
    let known = 0; let autoCnt = 0;
    for (const s of op.slices) {
      if (s > 0) known += s; else autoCnt += 1;
    }
    const autoSz = Math.floor(Math.max(0, inC - known) / Math.max(1, autoCnt));
    for (let i = 0; i < nTops; i += 1) {
      sizes.push(op.slices[i] > 0 ? op.slices[i] : autoSz);
    }
  } else {
    const each = Math.floor(inC / Math.max(1, nTops));
    for (let i = 0; i < nTops; i += 1) sizes.push(each);
  }
  return sizes;
}
