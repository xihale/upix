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

function refSinc(x) {
  if (Math.abs(x) < 1e-8) return 1;
  const pix = Math.PI * x;
  return Math.sin(pix) / pix;
}

function refLanczos3(x) {
  const ax = Math.abs(x);
  if (ax >= 3) return 0;
  return refSinc(ax) * refSinc(ax / 3);
}

function refBicubic(x) {
  const ax = Math.abs(x);
  if (ax < 1) return (1.5 * ax - 2.5) * ax * ax + 1;
  if (ax < 2) return ((-0.5 * ax + 2.5) * ax - 4) * ax + 2;
  return 0;
}

function refBuildTapPlan(srcDim, dstDim, filter) {
  const isBicubic = filter === 'bicubic';
  const radius = isBicubic ? 2 : 3;
  const scale = srcDim / dstDim;
  const filterScale = Math.max(1, scale);
  const support = radius * filterScale;
  const starts = new Int32Array(dstDim);
  const counts = new Int32Array(dstDim);
  const offsets = new Int32Array(dstDim);
  const chunks = [];
  let total = 0;
  for (let dst = 0; dst < dstDim; dst += 1) {
    const center = (dst + 0.5) * scale - 0.5;
    let first = Math.floor(center - support);
    let last = Math.ceil(center + support);
    if (first < 0) first = 0;
    if (last >= srcDim) last = srcDim - 1;
    const count = last - first + 1;
    const w = new Float32Array(count);
    let sum = 0;
    for (let k = 0; k < count; k += 1) {
      const dist = (first + k - center) / filterScale;
      const val = isBicubic ? refBicubic(dist) : refLanczos3(dist);
      w[k] = val;
      sum += val;
    }
    offsets[dst] = total;
    if (Math.abs(sum) > 1e-12) {
      const invSum = 1 / sum;
      for (let k = 0; k < count; k += 1) w[k] *= invSum;
      starts[dst] = first;
      counts[dst] = count;
      chunks.push(w);
      total += count;
    } else {
      starts[dst] = Math.max(0, Math.min(srcDim - 1, Math.round(center)));
      counts[dst] = 1;
      chunks.push(new Float32Array([1]));
      total += 1;
    }
  }
  const weights = new Float32Array(total);
  let pos = 0;
  for (const chunk of chunks) {
    weights.set(chunk, pos);
    pos += chunk.length;
  }
  return { starts, counts, offsets, weights };
}

function refClampU8(v) {
  if (v <= 0) return 0;
  if (v >= 255) return 255;
  return Math.floor(v + 0.5);
}

function referenceTwoPassResize(srcU8, srcW, srcH, dstW, dstH, channels, filter) {
  const hasAlpha = channels === 2 || channels === 4;
  const alphaCh = channels - 1;
  const planX = refBuildTapPlan(srcW, dstW, filter);
  const planY = refBuildTapPlan(srcH, dstH, filter);

  const tmp = new Float32Array(dstW * srcH * channels);
  const srcRowStride = srcW * channels;
  const tmpRowStride = dstW * channels;

  for (let y = 0; y < srcH; y += 1) {
    const srcRowOff = y * srcRowStride;
    const tmpRowOff = y * tmpRowStride;
    for (let x = 0; x < dstW; x += 1) {
      const start = planX.starts[x];
      const count = planX.counts[x];
      const wOff = planX.offsets[x];
      let a0 = 0;
      let a1 = 0;
      let a2 = 0;
      let a3 = 0;
      if (hasAlpha) {
        for (let k = 0; k < count; k += 1) {
          const w = planX.weights[wOff + k];
          const pxOff = srcRowOff + (start + k) * channels;
          const alpha = srcU8[pxOff + alphaCh];
          const wa = w * (alpha / 255);
          if (channels === 4) {
            a0 += srcU8[pxOff] * wa;
            a1 += srcU8[pxOff + 1] * wa;
            a2 += srcU8[pxOff + 2] * wa;
            a3 += alpha * w;
          } else {
            a0 += srcU8[pxOff] * wa;
            a1 += alpha * w;
          }
        }
      } else {
        for (let k = 0; k < count; k += 1) {
          const w = planX.weights[wOff + k];
          const pxOff = srcRowOff + (start + k) * channels;
          a0 += srcU8[pxOff] * w;
          if (channels === 3) {
            a1 += srcU8[pxOff + 1] * w;
            a2 += srcU8[pxOff + 2] * w;
          }
        }
      }
      const dstOff = tmpRowOff + x * channels;
      tmp[dstOff] = a0;
      if (channels >= 2) tmp[dstOff + 1] = a1;
      if (channels >= 3) tmp[dstOff + 2] = a2;
      if (channels === 4) tmp[dstOff + 3] = a3;
    }
  }

  const out = new Uint8Array(dstW * dstH * channels);
  for (let y = 0; y < dstH; y += 1) {
    const start = planY.starts[y];
    const count = planY.counts[y];
    const wOff = planY.offsets[y];
    const outRowOff = y * tmpRowStride;
    for (let x = 0; x < dstW; x += 1) {
      const xOff = x * channels;
      let a0 = 0;
      let a1 = 0;
      let a2 = 0;
      let a3 = 0;
      for (let k = 0; k < count; k += 1) {
        const w = planY.weights[wOff + k];
        const pxOff = (start + k) * tmpRowStride + xOff;
        a0 += tmp[pxOff] * w;
        if (channels >= 2) a1 += tmp[pxOff + 1] * w;
        if (channels >= 3) a2 += tmp[pxOff + 2] * w;
        if (channels === 4) a3 += tmp[pxOff + 3] * w;
      }
      const dstOff = outRowOff + xOff;
      if (hasAlpha) {
        const rawAlpha = channels === 4 ? a3 : a1;
        const alphaClamped = Math.max(0, Math.min(255, rawAlpha));
        const alphaU8 = refClampU8(alphaClamped);
        if (alphaClamped > 1e-3) {
          const invA = 255 / alphaClamped;
          out[dstOff] = refClampU8(a0 * invA);
          if (channels === 4) {
            out[dstOff + 1] = refClampU8(a1 * invA);
            out[dstOff + 2] = refClampU8(a2 * invA);
          }
        } else {
          out[dstOff] = 0;
          if (channels === 4) {
            out[dstOff + 1] = 0;
            out[dstOff + 2] = 0;
          }
        }
        out[dstOff + alphaCh] = alphaU8;
      } else {
        out[dstOff] = refClampU8(a0);
        if (channels === 3) {
          out[dstOff + 1] = refClampU8(a1);
          out[dstOff + 2] = refClampU8(a2);
        }
      }
    }
  }
  return out;
}

function makePatternImage(w, h, channels) {
  const buf = new Uint8Array(w * h * channels);
  const hasAlpha = channels === 2 || channels === 4;
  for (let y = 0; y < h; y += 1) {
    for (let x = 0; x < w; x += 1) {
      const off = (y * w + x) * channels;
      for (let c = 0; c < channels; c += 1) {
        buf[off + c] = (x * 17 + y * 31 + c * 73 + ((x * y) & 0x3f)) & 0xff;
      }
      if (hasAlpha) {
        // Include fully transparent, semi-transparent, and opaque regions.
        const region = (x + y * 3) % 7;
        buf[off + channels - 1] = region === 0 ? 0 : region === 1 ? 1 : region === 2 ? 128 : 255;
      }
    }
  }
  return buf;
}

test('streaming resizeImageU8 matches reference two-pass math across 1, 2, 3, and 4 channels', () => {
  const shapes = [
    [37, 29, 17, 13], // downscale
    [13, 11, 29, 23], // upscale
    [64, 64, 5, 5],   // high downscale ratio (large planY.counts)
    [31, 19, 11, 27], // mixed aspect ratio (downscale X, upscale Y)
  ];

  for (const filter of ['lanczos3', 'bicubic']) {
    for (const channels of [1, 2, 3, 4]) {
      for (const [srcW, srcH, dstW, dstH] of shapes) {
        const src = makePatternImage(srcW, srcH, channels);
        const actual = resizeImageU8(src, srcW, srcH, dstW, dstH, channels, filter);
        const expected = referenceTwoPassResize(src, srcW, srcH, dstW, dstH, channels, filter);
        assert.deepEqual(
          actual,
          expected,
          `mismatch for ${filter} ch=${channels} ${srcW}x${srcH}->${dstW}x${dstH}`,
        );
      }
    }
  }
});
