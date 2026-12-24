// Pure comparison-mode cycling and DPR-aligned lens geometry helpers.

import { clamp } from './dom.js';

export const COMPARE_MODES = [
  { id: 'split', key: 'stage.compareSplit' },
  { id: 'side-by-side', key: 'stage.compareSideBySide' },
  { id: 'lens', key: 'stage.compareLens' },
];

export function nextCompareMode(current) {
  const idx = COMPARE_MODES.findIndex(m => m.id === current);
  return COMPARE_MODES[(idx + 1) % COMPARE_MODES.length].id;
}

export function computeLensGeometry({
  ptrX, ptrY, imgX, imgY, imgW, imgH, viewW, viewH, loupeW, loupeH, dpr = 1, mag = 2, pad = 8,
}) {
  const safeW = Math.max(1, imgW);
  const safeH = Math.max(1, imgH);
  const u = (ptrX - imgX) / safeW;
  const v = (ptrY - imgY) / safeH;
  const snap = n => Math.round(n * dpr) / dpr;
  const maxX = Math.max(pad, viewW - pad - loupeW);
  const maxY = Math.max(pad, viewH - pad - loupeH);
  const left = snap(clamp(ptrX - loupeW / 2, pad, maxX));
  const top = snap(clamp(ptrY - loupeH / 2, pad, maxY));
  const halfW = loupeW / 2;
  const cropW = safeW * mag;
  const cropH = safeH * mag;
  const imgLeft = snap(halfW / 2 - u * cropW);
  const imgTop = snap(loupeH / 2 - v * cropH);
  return { left, top, width: loupeW, height: loupeH, cropW, cropH, imgLeft, imgTop, u, v };
}
