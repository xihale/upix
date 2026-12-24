import assert from 'node:assert/strict';
import test from 'node:test';
import {
  MAX_OUTPUT_SCALE,
  MAX_WEB_EDGE,
  MAX_WEB_PIXELS,
  RESIZE_ERROR_CODES,
  resolveOutputDimensions,
  resizeImageU8,
} from '../src/runtime/resize.js';
import {
  createActions,
  findOutputSizingError,
  formatOutputSizingError,
} from '../src/actions.js';
import { createStore } from '../src/store.js';
import { loadLocale, setActiveLocale, t } from '../src/i18n/index.js';

test('resolveOutputDimensions handles native, scale, width, height, and exact dimensions', () => {
  const nativeRes = resolveOutputDimensions({ inW: 1000, inH: 500, nativeScale: 4 });
  assert.deepEqual(nativeRes, {
    width: 4000,
    height: 2000,
    effectiveScale: 4,
    needsResize: false,
  });

  const scale2 = resolveOutputDimensions({ inW: 1000, inH: 500, nativeScale: 4, outputScale: 2 });
  assert.deepEqual(scale2, {
    width: 2000,
    height: 1000,
    effectiveScale: 2,
    needsResize: true,
  });

  // Custom scale equal to native scale bypasses resize stage.
  const sameScale = resolveOutputDimensions({ inW: 1000, inH: 500, nativeScale: 4, outputScale: 4 });
  assert.equal(sameScale.needsResize, false);

  // Exact 4K width preserves 16:9 aspect ratio.
  const w4k = resolveOutputDimensions({ inW: 1920, inH: 1080, nativeScale: 4, outputWidth: 3840 });
  assert.equal(w4k.width, 3840);
  assert.equal(w4k.height, 2160);
  assert.equal(w4k.effectiveScale, 2);
  assert.equal(w4k.needsResize, true);

  // Exact height preserves aspect ratio.
  const h720 = resolveOutputDimensions({ inW: 1920, inH: 1080, nativeScale: 2, outputHeight: 720 });
  assert.equal(h720.width, 1280);
  assert.equal(h720.height, 720);
  assert.equal(h720.needsResize, true);

  // Exact width + height (unlocked aspect ratio).
  const customBoth = resolveOutputDimensions({
    inW: 400, inH: 300, nativeScale: 2, outputWidth: 1000, outputHeight: 500,
  });
  assert.equal(customBoth.width, 1000);
  assert.equal(customBoth.height, 500);
  assert.equal(customBoth.needsResize, true);
});

test('resolveOutputDimensions rejects invalid, conflicting, and over-bound inputs with structured codes', () => {
  assert.throws(
    () => resolveOutputDimensions({ inW: 0, inH: 100, nativeScale: 4 }),
    err => err.code === RESIZE_ERROR_CODES.INVALID_INPUT
      && err.details.inW === 0
      && err.details.inH === 100
      && err.details.nativeScale === 4,
  );
  assert.throws(
    () => resolveOutputDimensions({ inW: 100, inH: 100, nativeScale: 0 }),
    err => err.code === RESIZE_ERROR_CODES.INVALID_INPUT && err.details.nativeScale === 0,
  );
  assert.throws(
    () => resolveOutputDimensions({ inW: 100, inH: 100, nativeScale: 4, outputScale: -1 }),
    err => err.code === RESIZE_ERROR_CODES.INVALID_SCALE
      && err.details.scale === -1
      && err.details.maxScale === MAX_OUTPUT_SCALE,
  );
  assert.throws(
    () => resolveOutputDimensions({ inW: 100, inH: 100, nativeScale: 4, outputScale: 20 }),
    err => err.code === RESIZE_ERROR_CODES.INVALID_SCALE
      && err.details.scale === 20
      && err.details.maxScale === MAX_OUTPUT_SCALE,
  );
  assert.throws(
    () => resolveOutputDimensions({ inW: 100, inH: 100, nativeScale: 4, outputWidth: MAX_WEB_EDGE + 1 }),
    err => err.code === RESIZE_ERROR_CODES.INVALID_WIDTH
      && err.details.width === MAX_WEB_EDGE + 1
      && err.details.maxEdge === MAX_WEB_EDGE,
  );
  assert.throws(
    () => resolveOutputDimensions({ inW: 100, inH: 100, nativeScale: 4, outputWidth: 12.5 }),
    err => err.code === RESIZE_ERROR_CODES.INVALID_WIDTH && err.details.width === 12.5,
  );
  assert.throws(
    () => resolveOutputDimensions({ inW: 100, inH: 100, nativeScale: 4, outputHeight: MAX_WEB_EDGE + 1 }),
    err => err.code === RESIZE_ERROR_CODES.INVALID_HEIGHT
      && err.details.height === MAX_WEB_EDGE + 1
      && err.details.maxEdge === MAX_WEB_EDGE,
  );
  assert.throws(
    () => resolveOutputDimensions({ inW: 100, inH: 100, nativeScale: 4, outputScale: 2, outputWidth: 200 }),
    err => err.code === RESIZE_ERROR_CODES.CONFLICTING_OPTIONS
      && err.details.outputScale === 2
      && err.details.outputWidth === 200
      && err.details.outputHeight === 0,
  );
  // Derived edge exceeds 16384 px via aspect-preserving scale or width.
  assert.throws(
    () => resolveOutputDimensions({ inW: 6000, inH: 2000, nativeScale: 4, outputScale: 3 }),
    err => err.code === RESIZE_ERROR_CODES.EXCEEDS_MAX_EDGE
      && err.details.width === 18000
      && err.details.height === 6000
      && err.details.maxEdge === MAX_WEB_EDGE,
  );
  // 12000 x 12000 = 144 MP > 100 MP Web cap.
  assert.throws(
    () => resolveOutputDimensions({
      inW: 1000, inH: 1000, nativeScale: 4, outputWidth: 12000, outputHeight: 12000,
    }),
    err => err.code === RESIZE_ERROR_CODES.EXCEEDS_MAX_PIXELS
      && err.details.width === 12000
      && err.details.height === 12000
      && err.details.pixels === 144_000_000
      && err.details.maxPixels === MAX_WEB_PIXELS
      && err.details.maxMegapixels === 100,
  );
});

test('formatOutputSizingError localizes all resize error codes in en and zh-CN', async () => {
  await loadLocale('en');
  await loadLocale('zh-CN');

  const cases = [
    { inW: 0, inH: 100, nativeScale: 4 },
    { inW: 100, inH: 100, nativeScale: 4, outputScale: 20 },
    { inW: 100, inH: 100, nativeScale: 4, outputWidth: MAX_WEB_EDGE + 1 },
    { inW: 100, inH: 100, nativeScale: 4, outputHeight: MAX_WEB_EDGE + 1 },
    { inW: 100, inH: 100, nativeScale: 4, outputScale: 2, outputWidth: 200 },
    { inW: 6000, inH: 2000, nativeScale: 4, outputScale: 3 },
    { inW: 1000, inH: 1000, nativeScale: 4, outputWidth: 12000, outputHeight: 12000 },
  ];

  const errors = cases.map(opts => {
    try {
      resolveOutputDimensions(opts);
      assert.fail('expected resolveOutputDimensions to throw');
    } catch (err) {
      return err;
    }
  });

  setActiveLocale('en');
  assert.equal(formatOutputSizingError(errors[6]), 'Exceeds 100 MP limit (12000×12000)');
  assert.equal(formatOutputSizingError(errors[5]), 'Exceeds 16384 px limit (18000×6000)');
  assert.equal(t('inspector.hintInvalidOutputSize'), 'Adjust output dimensions to continue');
  for (const err of errors) {
    const msg = formatOutputSizingError(err);
    assert.ok(msg && !msg.startsWith('inspector.'), `unexpected en key fallback: ${msg}`);
  }

  setActiveLocale('zh-CN');
  assert.equal(formatOutputSizingError(errors[6]), '超出 100 MP 像素上限 (12000×12000)');
  assert.equal(formatOutputSizingError(errors[5]), '超出 16384 px 边长上限 (18000×6000)');
  assert.equal(t('inspector.hintInvalidOutputSize'), '请调整输出尺寸后继续');
  for (const err of errors) {
    const msg = formatOutputSizingError(err);
    assert.ok(msg && !msg.startsWith('inspector.'), `unexpected zh-CN key fallback: ${msg}`);
  }
});

test('findOutputSizingError validates every pending probed image and startProcessing blocks invalid runs', async () => {
  await loadLocale('en');
  setActiveLocale('en');

  const mixedQueue = [
    { id: 1, name: 'small.png', status: 'queued', probe: { width: 1000, height: 1000 } },
    { id: 2, name: 'wide.png', status: 'queued', probe: { width: 6000, height: 2000 } },
  ];
  const scaleErr = findOutputSizingError(mixedQueue, { outputSizeMode: 'scale', outputScale: 3 }, 4);
  assert.equal(scaleErr?.code, RESIZE_ERROR_CODES.EXCEEDS_MAX_EDGE);

  let processCalls = 0;
  const toasts = [];
  const store = createStore({
    caps: { wasm: { available: true } },
    models: [{ name: 'test-x4', scale: 4, installed: true }],
    settings: {
      modelName: 'test-x4',
      backend: 'wasm',
      outputSizeMode: 'custom',
      outputScale: 2,
      outputWidth: 12000,
      outputHeight: 12000,
      lockAspect: false,
    },
    queue: [
      { id: 1, name: 'plate.png', status: 'queued', probe: { width: 192, height: 128 }, file: {} },
    ],
    activeId: 1,
    running: false,
    downloads: {},
  });
  const actions = createActions({
    runtime: {
      processImage: async () => {
        processCalls += 1;
        return {};
      },
    },
    store,
    toast: (msg, kind) => toasts.push({ msg, kind }),
  });

  await actions.startProcessing();
  assert.equal(processCalls, 0);
  assert.equal(toasts.length, 1);
  assert.equal(toasts[0].kind, 'error');
  assert.equal(toasts[0].msg, 'Exceeds 100 MP limit (12000×12000)');
});

function makeSolid(w, h, channels, color) {
  const buf = new Uint8Array(w * h * channels);
  for (let i = 0; i < w * h; i += 1) {
    for (let c = 0; c < channels; c += 1) {
      buf[i * channels + c] = color[c];
    }
  }
  return buf;
}

test('resizeImageU8 preserves solid colors across 1, 3, and 4 channels for lanczos3 and bicubic', () => {
  const color = [123, 45, 200, 180];
  for (const filter of ['lanczos3', 'bicubic']) {
    for (const ch of [1, 3, 4]) {
      const src = makeSolid(32, 24, ch, color);
      const down = resizeImageU8(src, 32, 24, 16, 12, ch, filter);
      assert.equal(down.length, 16 * 12 * ch);
      for (let i = 0; i < 16 * 12; i += 1) {
        for (let c = 0; c < ch; c += 1) {
          assert.ok(Math.abs(down[i * ch + c] - color[c]) <= 1);
        }
      }

      const up = resizeImageU8(src, 32, 24, 48, 36, ch, filter);
      assert.equal(up.length, 48 * 36 * ch);
      for (let i = 0; i < 48 * 36; i += 1) {
        for (let c = 0; c < ch; c += 1) {
          assert.ok(Math.abs(up[i * ch + c] - color[c]) <= 1);
        }
      }
    }
  }
});

test('resizeImageU8 avoids dark fringe halos along transparent RGBA edges', () => {
  const src = new Uint8Array(32 * 16 * 4);
  for (let y = 0; y < 16; y += 1) {
    for (let x = 0; x < 32; x += 1) {
      const off = (y * 32 + x) * 4;
      if (x < 16) {
        src[off] = 255; src[off + 1] = 0; src[off + 2] = 0; src[off + 3] = 255;
      }
    }
  }
  for (const filter of ['lanczos3', 'bicubic']) {
    const dst = resizeImageU8(src, 32, 16, 16, 8, 4, filter);
    for (let x = 0; x < 16; x += 1) {
      const off = (4 * 16 + x) * 4;
      if (dst[off + 3] >= 32) {
        assert.ok(dst[off] >= 240, `expected red >= 240 at x=${x} (${filter}), got ${dst[off]}`);
      }
    }
  }
});

test('resizeImageU8 identity copy and error validation', () => {
  const src = new Uint8Array(8 * 6 * 3);
  for (let i = 0; i < src.length; i += 1) src[i] = (i * 37) & 0xff;
  const copy = resizeImageU8(src, 8, 6, 8, 6, 3, 'lanczos3');
  assert.deepEqual(copy, src);
  assert.throws(() => resizeImageU8(src, 8, 6, 0, 6, 3));
  assert.throws(() => resizeImageU8(src, 8, 6, 8, 6, 5));
});
