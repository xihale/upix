import test from 'node:test';
import assert from 'node:assert/strict';

import { COMPARE_MODES, computeLensGeometry, nextCompareMode } from '../src/ui/compare.js';
import { createInitialState, persist } from '../src/store.js';

function withMockLocalStorage(initial = {}) {
  const map = new Map(Object.entries(initial));
  const prev = globalThis.localStorage;
  globalThis.localStorage = {
    getItem: k => (map.has(k) ? map.get(k) : null),
    setItem: (k, v) => map.set(k, String(v)),
    removeItem: k => map.delete(k),
  };
  return () => {
    if (prev === undefined) delete globalThis.localStorage;
    else globalThis.localStorage = prev;
  };
}

test('nextCompareMode cycles Split -> Side-by-Side -> Lens -> Split', () => {
  assert.deepEqual(COMPARE_MODES.map(m => m.id), ['split', 'side-by-side', 'lens']);
  assert.equal(nextCompareMode('split'), 'side-by-side');
  assert.equal(nextCompareMode('side-by-side'), 'lens');
  assert.equal(nextCompareMode('lens'), 'split');
  assert.equal(nextCompareMode('unknown'), 'split');
});

test('computeLensGeometry clamps loupe bounds inside viewport and aligns crops at 100% and 200% DPR', () => {
  const g1 = computeLensGeometry({
    ptrX: 10,
    ptrY: 5,
    imgX: 100,
    imgY: 50,
    imgW: 400,
    imgH: 400,
    viewW: 800,
    viewH: 600,
    loupeW: 200,
    loupeH: 180,
    dpr: 1,
    mag: 2,
    pad: 8,
  });
  assert.equal(g1.left, 8);
  assert.equal(g1.top, 8);

  const gEdge = computeLensGeometry({
    ptrX: 795,
    ptrY: 590,
    imgX: 100,
    imgY: 50,
    imgW: 400,
    imgH: 400,
    viewW: 800,
    viewH: 600,
    loupeW: 200,
    loupeH: 180,
    dpr: 1,
    mag: 2,
    pad: 8,
  });
  assert.equal(gEdge.left, 592);
  assert.equal(gEdge.top, 412);

  // Center of image at 100% and 200% display scaling maps exact focal center to center of each loupe half
  for (const dpr of [1, 2]) {
    const gCenter = computeLensGeometry({
      ptrX: 300,
      ptrY: 250,
      imgX: 100,
      imgY: 50,
      imgW: 400,
      imgH: 400,
      viewW: 800,
      viewH: 600,
      loupeW: 200,
      loupeH: 180,
      dpr,
      mag: 2,
      pad: 8,
    });
    assert.equal(gCenter.u, 0.5);
    assert.equal(gCenter.v, 0.5);
    assert.equal(gCenter.cropW, 800);
    assert.equal(gCenter.cropH, 800);
    // halfW = 100, so center of half-loupe is 50; 0.5 * 800 = 400 -> imgLeft = 50 - 400 = -350
    assert.equal(gCenter.imgLeft, -350);
    // loupeH = 180, so center is 90; 0.5 * 800 = 400 -> imgTop = 90 - 400 = -310
    assert.equal(gCenter.imgTop, -310);
  }
});

test('store persists compareMode and falls back to split for invalid stored values', () => {
  const restore1 = withMockLocalStorage();
  try {
    const state = createInitialState();
    assert.equal(state.settings.compareMode, 'split');
    state.settings.compareMode = 'lens';
    persist(state);
    const reloaded = createInitialState();
    assert.equal(reloaded.settings.compareMode, 'lens');
  } finally {
    restore1();
  }

  const restore2 = withMockLocalStorage({
    'upix.web.settings.v1': JSON.stringify({ compareMode: 'invalid-mode' }),
  });
  try {
    const reloaded = createInitialState();
    assert.equal(reloaded.settings.compareMode, 'split');
  } finally {
    restore2();
  }
});
