import test from 'node:test';
import assert from 'node:assert/strict';

import { t } from '../src/i18n/index.js';
import { MODEL_LOAD_CHUNK_BYTES, UpixWasmBridge } from '../src/runtime/wasm-bridge.js';

function createMockWasmBridge({
  failAllocCalls = new Set(),
  extraExports = {},
} = {}) {
  const memory = new globalThis.WebAssembly.Memory({ initial: 2 });
  let nextPtr = 64;
  let allocCall = 0;
  const allocs = [];
  const deallocs = [];
  const live = new Map();
  let resultPtr = 0;
  let resultLen = 0;
  let errorPtr = 0;
  let errorLen = 0;

  const align8 = (n) => (n + 7) & ~7;

  const setResult = (bytes) => {
    const ptr = nextPtr;
    nextPtr += align8(Math.max(bytes.byteLength, 8));
    new Uint8Array(memory.buffer, ptr, bytes.byteLength).set(bytes);
    resultPtr = ptr;
    resultLen = bytes.byteLength;
  };

  const setLastError = (msg) => {
    const encoded = new globalThis.TextEncoder().encode(msg);
    const ptr = nextPtr;
    nextPtr += align8(Math.max(encoded.byteLength, 8));
    new Uint8Array(memory.buffer, ptr, encoded.byteLength).set(encoded);
    errorPtr = ptr;
    errorLen = encoded.byteLength;
  };

  const exports = {
    memory,
    upix_alloc(len) {
      allocCall += 1;
      if (failAllocCalls.has(allocCall)) {
        return 0;
      }
      const ptr = nextPtr;
      nextPtr += align8(Math.max(len, 8));
      allocs.push([ptr, len]);
      live.set(ptr, len);
      return ptr;
    },
    upix_dealloc(ptr, len) {
      deallocs.push([ptr, len]);
      assert.ok(live.has(ptr), `double-free or unknown ptr ${ptr} (len=${len})`);
      assert.equal(live.get(ptr), len, `dealloc length mismatch for ptr ${ptr}`);
      live.delete(ptr);
    },
    upix_result_ptr() {
      return resultPtr;
    },
    upix_result_len() {
      return resultLen;
    },
    upix_last_error_ptr() {
      return errorPtr;
    },
    upix_last_error_len() {
      return errorLen;
    },
    ...extraExports,
  };

  const bridge = new UpixWasmBridge({ exports }, { tag: 'mock' });
  return { bridge, memory, allocs, deallocs, live, setResult, setLastError };
}

test('pinImageU8 grows tile scratch, recovers from OOM without double-free, and disposes idempotently', () => {
  const extractCalls = [];
  // Alloc 1: pinned source image
  // Alloc 2: first tile (2x2x3 f32 = 48B)
  // Alloc 3: growth attempt (4x4x3 f32 = 192B) -> fail with OOM
  // Alloc 4: recovery tile (3x3x3 f32 = 108B) -> succeed
  const { bridge, memory, allocs, deallocs, live } = createMockWasmBridge({
    failAllocCalls: new Set([3]),
    extraExports: {
      upix_extract_tile_u8(_srcPtr, _w, _h, _srcC, dstC, x, y, rw, rh, dstPtr) {
        extractCalls.push({ x, y, rw, rh, dstC, dstPtr });
        new Float32Array(memory.buffer, dstPtr, rw * rh * dstC).fill(0.5);
        return 0;
      },
    },
  });

  const pinned = bridge.pinImageU8(new Uint8Array(16 * 3), 4, 4, 3);
  assert.equal(allocs.length, 1);

  // First tile allocates 48B scratch.
  const tile1 = pinned.extractTile({ x: 0, y: 0, width: 2, height: 2 }, 3);
  assert.equal(tile1.length, 12);
  assert.equal(tile1[0], 0.5);
  assert.equal(allocs.length, 2);
  const firstTileAlloc = allocs[1];
  assert.equal(firstTileAlloc[1], 48);

  // Smaller/same tile reuses existing scratch without reallocating.
  const tile2 = pinned.extractTile({ x: 0, y: 0, width: 1, height: 2 }, 3);
  assert.equal(tile2.length, 6);
  assert.equal(allocs.length, 2);
  assert.equal(extractCalls[1].dstPtr, firstTileAlloc[0]);

  // Larger tile frees old scratch, fails OOM on alloc #3, and resets ptr/cap to 0.
  assert.throws(
    () => pinned.extractTile({ x: 0, y: 0, width: 4, height: 4 }, 3),
    (err) => err.message === t('runtime.wasmTileAllocFailed'),
  );
  assert.deepEqual(deallocs, [firstTileAlloc]);

  // Recovery: subsequent tile allocates fresh scratch cleanly without double-freeing old scratch.
  const tile3 = pinned.extractTile({ x: 0, y: 0, width: 3, height: 3 }, 3);
  assert.equal(tile3.length, 27);
  assert.equal(allocs.length, 3);
  assert.equal(allocs[2][1], 108);

  // Idempotent dispose frees active tile scratch and pinned image exactly once.
  pinned.dispose();
  pinned.dispose();
  assert.equal(live.size, 0);
  assert.equal(deallocs.length, 3);
});

test('pinImageU8 dispose after tile OOM only frees pinned source image', () => {
  // Alloc 1: pinned image, Alloc 2: tile (48B), Alloc 3: growth OOM
  const { bridge, deallocs, live } = createMockWasmBridge({
    failAllocCalls: new Set([3]),
    extraExports: {
      upix_extract_tile_u8() {
        return 0;
      },
    },
  });

  const pinned = bridge.pinImageU8(new Uint8Array(16), 4, 4, 1);
  pinned.extractTile({ x: 0, y: 0, width: 2, height: 2 }, 3);
  assert.throws(
    () => pinned.extractTile({ x: 0, y: 0, width: 4, height: 4 }, 3),
    (err) => err.message === t('runtime.wasmTileAllocFailed'),
  );

  pinned.dispose();
  pinned.dispose();
  assert.equal(live.size, 0);
  assert.equal(deallocs.length, 2);
});

test('pinImageU8 extractTileView returns a borrowed WASM view while extractTile returns a detached copy', () => {
  const { bridge, memory, allocs, live } = createMockWasmBridge({
    extraExports: {
      upix_extract_tile_u8(_srcPtr, _w, _h, _srcC, dstC, x, y, rw, rh, dstPtr) {
        const out = new Float32Array(memory.buffer, dstPtr, rw * rh * dstC);
        for (let i = 0; i < out.length; i += 1) {
          out[i] = (x + y * 10 + i) / 255;
        }
        return 0;
      },
    },
  });

  const pinned = bridge.pinImageU8(new Uint8Array(16 * 4), 4, 4, 4);
  assert.equal(allocs.length, 1);

  const view1 = pinned.extractTileView({ x: 0, y: 0, width: 2, height: 2 }, 3);
  assert.equal(view1.buffer, memory.buffer, 'extractTileView must return a view backed by WASM memory.buffer');
  assert.equal(view1.length, 12);
  assert.equal(allocs.length, 2);

  const copy1 = pinned.extractTile({ x: 0, y: 0, width: 2, height: 2 }, 3);
  assert.notEqual(copy1.buffer, memory.buffer, 'extractTile must return a detached copy');
  assert.deepEqual(Array.from(copy1), Array.from(view1));
  assert.equal(allocs.length, 2, 'reusing scratch must not allocate extra WASM buffers');

  // Extracting a different tile overwrites the borrowed view in-place without affecting the detached copy.
  const view2 = pinned.extractTileView({ x: 1, y: 2, width: 2, height: 2 }, 3);
  assert.equal(view2.buffer, memory.buffer);
  assert.equal(view2.byteOffset, view1.byteOffset);
  assert.equal(allocs.length, 2);
  assert.notDeepEqual(Array.from(view2), Array.from(copy1));
  assert.deepEqual(Array.from(view1), Array.from(view2), 'borrowed view aliases reused tileScratch');

  pinned.dispose();
  assert.equal(live.size, 0);
});

test('pinImageU8 with srcChannels=4 and dstChannels=3 produces identical normalized RGB floats to srcChannels=3', () => {
  const calls = [];
  const { bridge, memory, live } = createMockWasmBridge({
    extraExports: {
      upix_extract_tile_u8(srcPtr, imgW, _imgH, srcC, dstC, rx, ry, rw, rh, dstPtr) {
        calls.push({ srcC, dstC, rx, ry, rw, rh });
        const src = new Uint8Array(memory.buffer, srcPtr);
        const dst = new Float32Array(memory.buffer, dstPtr, rw * rh * dstC);
        const inv255 = Math.fround(1 / 255);
        const copyC = Math.min(srcC, dstC);
        for (let y = 0; y < rh; y += 1) {
          const srcRow = ((ry + y) * imgW + rx) * srcC;
          const dstRow = y * rw * dstC;
          for (let x = 0; x < rw; x += 1) {
            const s = srcRow + x * srcC;
            const d = dstRow + x * dstC;
            for (let c = 0; c < copyC; c += 1) {
              dst[d + c] = Math.fround(src[s + c] * inv255);
            }
          }
        }
        return 0;
      },
    },
  });

  const width = 4;
  const height = 3;
  const pxCount = width * height;
  const rgba = new Uint8Array(pxCount * 4);
  const rgb = new Uint8Array(pxCount * 3);
  for (let p = 0; p < pxCount; p += 1) {
    const r = (p * 19 + 7) & 0xff;
    const g = (p * 37 + 13) & 0xff;
    const b = (p * 53 + 29) & 0xff;
    rgba[p * 4] = r;
    rgba[p * 4 + 1] = g;
    rgba[p * 4 + 2] = b;
    rgba[p * 4 + 3] = 255;
    rgb[p * 3] = r;
    rgb[p * 3 + 1] = g;
    rgb[p * 3 + 2] = b;
  }

  const pinnedRgba = bridge.pinImageU8(rgba, width, height, 4);
  const pinnedRgb = bridge.pinImageU8(rgb, width, height, 3);
  const region = { x: 1, y: 1, width: 2, height: 2 };

  const fromRgba = pinnedRgba.extractTileView(region, 3).slice();
  const fromRgb = pinnedRgb.extractTileView(region, 3).slice();

  assert.equal(calls[0].srcC, 4);
  assert.equal(calls[0].dstC, 3);
  assert.equal(calls[1].srcC, 3);
  assert.equal(calls[1].dstC, 3);
  assert.deepEqual(Array.from(fromRgba), Array.from(fromRgb));

  pinnedRgba.dispose();
  pinnedRgb.dispose();
  assert.equal(live.size, 0);
});

test('pinImageU8 scaleChannel scales RGBA alpha directly in WASM without extra source copy, handles OOM, and falls back to legacy export', () => {
  // 1. Direct upix_bicubic_scale_channel_u8 path
  const channelCalls = [];
  const { bridge, memory, allocs, live } = createMockWasmBridge({
    extraExports: {
      upix_bicubic_scale_channel_u8(srcPtr, srcW, srcH, srcStride, chOff, dstPtr, dstW, dstH) {
        channelCalls.push({ srcPtr, srcW, srcH, srcStride, chOff, dstPtr, dstW, dstH });
        const src = new Uint8Array(memory.buffer, srcPtr, srcW * srcH * srcStride);
        const dst = new Uint8Array(memory.buffer, dstPtr, dstW * dstH);
        for (let i = 0; i < dst.length; i += 1) {
          dst[i] = src[(i % (srcW * srcH)) * srcStride + chOff];
        }
      },
    },
  });

  const rgba = new Uint8Array([
    10, 20, 30, 111,
    40, 50, 60, 222,
    70, 80, 90, 55,
    100, 110, 120, 99,
  ]);
  const pinned = bridge.pinImageU8(rgba, 2, 2, 4);
  assert.equal(allocs.length, 1);

  const scaled = pinned.scaleChannel(3, 4, 2);
  assert.equal(channelCalls.length, 1);
  assert.equal(channelCalls[0].srcPtr, allocs[0][0]);
  assert.equal(channelCalls[0].srcStride, 4);
  assert.equal(channelCalls[0].chOff, 3);
  assert.equal(channelCalls[0].dstW, 4);
  assert.equal(channelCalls[0].dstH, 2);
  assert.equal(scaled.length, 8);
  assert.deepEqual(Array.from(scaled.subarray(0, 4)), [111, 222, 55, 99]);
  assert.equal(allocs.length, 2, 'only destination alpha buffer should be allocated');
  assert.equal(live.size, 1, 'destination alpha buffer must be freed after copy');

  pinned.dispose();
  assert.equal(live.size, 0);

  // 2. OOM on dst allocation frees cleanly and throws wasmAlphaScaleAllocFailed
  const oomMock = createMockWasmBridge({
    failAllocCalls: new Set([2]),
    extraExports: {
      upix_bicubic_scale_channel_u8() {
        assert.fail('must not invoke WASM when dst alloc fails');
      },
    },
  });
  const oomPinned = oomMock.bridge.pinImageU8(rgba, 2, 2, 4);
  assert.throws(
    () => oomPinned.scaleChannel(3, 4, 4),
    (err) => err.message === t('runtime.wasmAlphaScaleAllocFailed'),
  );
  oomPinned.dispose();
  assert.equal(oomMock.live.size, 0);

  // 3. Legacy fallback when upix_bicubic_scale_channel_u8 is absent
  let legacyCalls = 0;
  const legacyMock = createMockWasmBridge({
    extraExports: {
      upix_bicubic_scale_u8(srcPtr, srcW, srcH, dstPtr, dstW, dstH) {
        legacyCalls += 1;
        const src = new Uint8Array(legacyMock.memory.buffer, srcPtr, srcW * srcH);
        const dst = new Uint8Array(legacyMock.memory.buffer, dstPtr, dstW * dstH);
        dst.fill(src[0]);
      },
    },
  });
  const legacyPinned = legacyMock.bridge.pinImageU8(rgba, 2, 2, 4);
  const legacyOut = legacyPinned.scaleChannel(3, 4, 4);
  assert.equal(legacyCalls, 1);
  assert.equal(legacyOut.length, 16);
  assert.equal(legacyOut[0], 111);
  legacyPinned.dispose();
  assert.equal(legacyMock.live.size, 0);
});

test('createBlendSession grows tile scratch, recovers from OOM without double-free, and disposes idempotently', () => {
  const blendCalls = [];
  // Alloc 1: accum, Alloc 2: weight, Alloc 3: first tile (16B), Alloc 4: growth OOM (64B), Alloc 5: recovery (32B)
  const { bridge, allocs, deallocs, live } = createMockWasmBridge({
    failAllocCalls: new Set([4]),
    extraExports: {
      upix_blend_tile(tilePtr, _accumPtr, _weightPtr, _ow, _oh, _mc, rx, ry, rw, rh) {
        blendCalls.push({ tilePtr, rx, ry, rw, rh });
      },
    },
  });

  const session = bridge.createBlendSession(4, 4, 3, 3);
  assert.equal(allocs.length, 2);

  // First tile allocates 16B scratch.
  session.blendTile(new Float32Array(4), { x: 0, y: 0, width: 2, height: 2 }, 2, 0);
  assert.equal(allocs.length, 3);
  const firstTileAlloc = allocs[2];
  assert.equal(firstTileAlloc[1], 16);

  // Equal/smaller tile reuses scratch.
  session.blendTile(new Float32Array(2), { x: 0, y: 0, width: 1, height: 2 }, 2, 0);
  assert.equal(allocs.length, 3);
  assert.equal(blendCalls[1].tilePtr, firstTileAlloc[0]);

  // Larger tile frees old scratch and throws blend tile alloc error on OOM.
  assert.throws(
    () => session.blendTile(new Float32Array(16), { x: 0, y: 0, width: 4, height: 4 }, 2, 0),
    (err) => err.message === t('runtime.wasmBlendTileAllocFailed'),
  );
  assert.deepEqual(deallocs, [firstTileAlloc]);

  // Recovery works cleanly.
  session.blendTile(new Float32Array(8), { x: 0, y: 0, width: 2, height: 4 }, 2, 0);
  assert.equal(allocs.length, 4);
  assert.equal(allocs[3][1], 32);

  // Idempotent dispose frees active tile scratch, accum, and weight once.
  session.dispose();
  session.dispose();
  assert.equal(live.size, 0);
  assert.equal(deallocs.length, 4);
});

test('createBlendSession dispose after tile OOM never double-frees tile scratch', () => {
  // Alloc 1: accum, Alloc 2: weight, Alloc 3: tile (16B), Alloc 4: growth OOM
  const { bridge, deallocs, live } = createMockWasmBridge({
    failAllocCalls: new Set([4]),
    extraExports: {
      upix_blend_tile() {},
    },
  });

  const session = bridge.createBlendSession(2, 2, 3, 3);
  session.blendTile(new Float32Array(4), { x: 0, y: 0, width: 2, height: 2 }, 1, 0);
  assert.throws(
    () => session.blendTile(new Float32Array(16), { x: 0, y: 0, width: 4, height: 4 }, 1, 0),
    (err) => err.message === t('runtime.wasmBlendTileAllocFailed'),
  );

  session.dispose();
  session.dispose();
  assert.equal(live.size, 0);
  assert.equal(deallocs.length, 3);
});

for (const failAt of [1, 2, 3, 4]) {
  test(`encodePng frees all earlier allocations when alloc #${failAt} fails`, () => {
    let encodeCalled = false;
    const { bridge, allocs, deallocs, live } = createMockWasmBridge({
      failAllocCalls: new Set([failAt]),
      extraExports: {
        upix_encode_png() {
          encodeCalled = true;
          return 0;
        },
      },
    });

    const pixels = new Uint8Array([1, 2, 3, 4]);
    const metadata = {
      exif: new Uint8Array([0x49, 0x49, 0x2a, 0x00]),
      icc: new Uint8Array([10, 20, 30]),
    };

    assert.throws(() => {
      bridge.encodePng(pixels, 1, 1, 4, 90, -1, '<x:xmpmeta/>', metadata);
    });
    assert.equal(encodeCalled, false);
    assert.equal(allocs.length, failAt - 1);
    assert.equal(deallocs.length, failAt - 1);
    assert.equal(live.size, 0);
  });

  test(`encodeJpeg frees all earlier allocations when alloc #${failAt} fails`, () => {
    let encodeCalled = false;
    const { bridge, allocs, deallocs, live } = createMockWasmBridge({
      failAllocCalls: new Set([failAt]),
      extraExports: {
        upix_encode_jpeg() {
          encodeCalled = true;
          return 0;
        },
      },
    });

    const pixels = new Uint8Array([1, 2, 3]);
    const metadata = {
      exif: new Uint8Array([0x49, 0x49, 0x2a, 0x00]),
      icc: new Uint8Array([10, 20, 30]),
    };

    assert.throws(() => {
      bridge.encodeJpeg(pixels, 1, 1, 3, 92, 420, '<x:xmpmeta/>', metadata);
    });
    assert.equal(encodeCalled, false);
    assert.equal(allocs.length, failAt - 1);
    assert.equal(deallocs.length, failAt - 1);
    assert.equal(live.size, 0);
  });

  test(`webpAttachMetadata frees all earlier allocations when alloc #${failAt} fails`, () => {
    let attachCalled = false;
    const { bridge, allocs, deallocs, live } = createMockWasmBridge({
      failAllocCalls: new Set([failAt]),
      extraExports: {
        upix_webp_attach_metadata() {
          attachCalled = true;
          return 0;
        },
      },
    });

    const webp = new Uint8Array([0x52, 0x49, 0x46, 0x46]);
    const metadata = {
      exif: new Uint8Array([0x49, 0x49, 0x2a, 0x00]),
      icc: new Uint8Array([10, 20, 30]),
    };

    assert.throws(() => {
      bridge.webpAttachMetadata(webp, '<x:xmpmeta/>', metadata);
    });
    assert.equal(attachCalled, false);
    assert.equal(allocs.length, failAt - 1);
    assert.equal(deallocs.length, failAt - 1);
    assert.equal(live.size, 0);
  });
}

test('encodePng, encodeJpeg, and webpAttachMetadata pass all four buffers and free them on success', () => {
  const calls = [];
  const expected = new Uint8Array([0xde, 0xad, 0xbe, 0xef]);
  const { bridge, live, setResult } = createMockWasmBridge({
    extraExports: {
      upix_encode_png(pxPtr, pxLen, w, h, c, q, lvl, xPtr, xLen, exifPtr, exifLen, iccPtr, iccLen) {
        calls.push({ kind: 'png', pxPtr, pxLen, w, h, c, q, lvl, xPtr, xLen, exifPtr, exifLen, iccPtr, iccLen });
        setResult(expected);
        return 0;
      },
      upix_encode_jpeg(pxPtr, pxLen, w, h, c, q, sub, xPtr, xLen, exifPtr, exifLen, iccPtr, iccLen) {
        calls.push({ kind: 'jpeg', pxPtr, pxLen, w, h, c, q, sub, xPtr, xLen, exifPtr, exifLen, iccPtr, iccLen });
        setResult(expected);
        return 0;
      },
      upix_webp_attach_metadata(wPtr, wLen, xPtr, xLen, exifPtr, exifLen, iccPtr, iccLen) {
        calls.push({ kind: 'webp', wPtr, wLen, xPtr, xLen, exifPtr, exifLen, iccPtr, iccLen });
        setResult(expected);
        return 0;
      },
    },
  });

  const pixels = new Uint8Array([1, 2, 3]);
  const metadata = {
    exif: new Uint8Array([4, 5, 6, 7]),
    icc: new Uint8Array([8, 9]),
  };

  assert.deepEqual(bridge.encodePng(pixels, 1, 1, 3, 85, 6, '<x/>', metadata), expected);
  assert.equal(live.size, 0);

  assert.deepEqual(bridge.encodeJpeg(pixels, 1, 1, 3, 90, 444, '<x/>', metadata), expected);
  assert.equal(live.size, 0);

  assert.deepEqual(bridge.webpAttachMetadata(pixels, '<x/>', metadata), expected);
  assert.equal(live.size, 0);

  assert.equal(calls.length, 3);
  assert.equal(calls[0].pxLen, 3);
  assert.equal(calls[0].xLen, 4);
  assert.equal(calls[0].exifLen, 4);
  assert.equal(calls[0].iccLen, 2);
  assert.equal(calls[1].sub, 444);
  assert.equal(calls[2].wLen, 3);
});

test('webpAttachMetadata preserves early return, warning fallback on error, and legacy xmp export fallback', () => {
  const warnings = [];
  const origWarn = globalThis.console.warn;
  globalThis.console.warn = (...args) => warnings.push(args);
  try {
    // 1) Early return without allocations when no metadata/xmp is present.
    const raw = new Uint8Array([0x52, 0x49, 0x46, 0x46]);
    const mock1 = createMockWasmBridge();
    const out1 = mock1.bridge.webpAttachMetadata(raw, '', null);
    assert.equal(out1, raw);
    assert.equal(mock1.allocs.length, 0);

    // 2) rc !== 0 logs warning, returns original bytes, and frees allocated buffers.
    const mock2 = createMockWasmBridge({
      extraExports: {
        upix_webp_attach_metadata() {
          return -1;
        },
      },
    });
    mock2.setLastError('webp attach boom');
    const out2 = mock2.bridge.webpAttachMetadata(raw, '<x/>', { exif: new Uint8Array([1, 2]) });
    assert.deepEqual(out2, raw);
    assert.equal(mock2.live.size, 0);
    assert.equal(warnings.length, 1);
    assert.match(String(warnings[0][0]), /webpAttachMetadata failed/);
    assert.equal(warnings[0][1], 'webp attach boom');

    // 3) Legacy upix_webp_attach_xmp fallback when upix_webp_attach_metadata is absent.
    const expected = new Uint8Array([1, 2, 3, 4]);
    let legacyCalled = false;
    const mock3 = createMockWasmBridge({
      extraExports: {
        upix_webp_attach_xmp(_wPtr, wLen, _xPtr, xLen) {
          legacyCalled = true;
          assert.equal(wLen, 4);
          assert.equal(xLen, 4);
          mock3.setResult(expected);
          return 0;
        },
      },
    });
    const out3 = mock3.bridge.webpAttachMetadata(raw, '<x/>', null);
    assert.equal(legacyCalled, true);
    assert.deepEqual(out3, expected);
    assert.equal(mock3.live.size, 0);
  } finally {
    globalThis.console.warn = origWarn;
  }
});

test('loadModel streams .bin in bounded chunks, frees chunk buffer before finish, and supports abort on error', () => {
  const totalBytes = MODEL_LOAD_CHUNK_BYTES * 2 + 123;
  const bin = new Uint8Array(totalBytes);
  for (let i = 0; i < totalBytes; i += 1) {
    bin[i] = i & 0xff;
  }

  // Need > 1 MiB mock memory for the 1 MiB chunk buffer.
  const memory = new globalThis.WebAssembly.Memory({ initial: 24 });
  let nextPtr = 64;
  const live = new Map();
  const allocLens = [];
  const receivedChunks = [];
  let finishCalledWithZeroLive = false;
  let resultPtr = 0;
  let resultLen = 0;
  const align8 = (n) => (n + 7) & ~7;
  const setResult = (bytes) => {
    const ptr = nextPtr;
    nextPtr += align8(Math.max(bytes.byteLength, 8));
    new Uint8Array(memory.buffer, ptr, bytes.byteLength).set(bytes);
    resultPtr = ptr;
    resultLen = bytes.byteLength;
  };

  const exports = {
    memory,
    upix_alloc(len) {
      const ptr = nextPtr;
      nextPtr += align8(Math.max(len, 8));
      allocLens.push(len);
      live.set(ptr, len);
      return ptr;
    },
    upix_dealloc(ptr, len) {
      assert.equal(live.get(ptr), len);
      live.delete(ptr);
    },
    upix_result_ptr() { return resultPtr; },
    upix_result_len() { return resultLen; },
    upix_last_error_ptr() { return 0; },
    upix_last_error_len() { return 0; },
    upix_model_load_begin(_nPtr, _nLen, _pPtr, _pLen, expectedLen) {
      assert.equal(expectedLen, totalBytes);
      return 7;
    },
    upix_model_load_chunk(streamHandle, ptr, len) {
      assert.equal(streamHandle, 7);
      assert.ok(len <= MODEL_LOAD_CHUNK_BYTES);
      receivedChunks.push(new Uint8Array(memory.buffer, ptr, len).slice());
      return 0;
    },
    upix_model_load_finish(streamHandle) {
      assert.equal(streamHandle, 7);
      finishCalledWithZeroLive = live.size === 0;
      return 42;
    },
    upix_model_load_abort() {
      assert.fail('abort should not be called on success');
    },
    upix_model_meta_json(handle) {
      assert.equal(handle, 42);
      setResult(new globalThis.TextEncoder().encode('{"scale_factor":2}'));
      return 0;
    },
    upix_model_free() {},
  };

  const bridge = new UpixWasmBridge({ exports }, { tag: 'mock-stream' });
  const loaded = bridge.loadModel('StreamModel-x2', '7767517\n1 1\n', bin);
  assert.equal(loaded.handle, 42);
  assert.deepEqual(loaded.meta, { scale_factor: 2 });
  assert.equal(finishCalledWithZeroLive, true);
  assert.equal(live.size, 0);
  // No single WASM allocation ever matched full bin size.
  assert.ok(Math.max(...allocLens) <= MODEL_LOAD_CHUNK_BYTES);
  assert.equal(receivedChunks.length, 3);
  assert.equal(receivedChunks[0].byteLength, MODEL_LOAD_CHUNK_BYTES);
  assert.equal(receivedChunks[1].byteLength, MODEL_LOAD_CHUNK_BYTES);
  assert.equal(receivedChunks[2].byteLength, 123);
  // Reassembled stream matches original bytes.
  let offset = 0;
  for (const ch of receivedChunks) {
    assert.deepEqual(ch, bin.subarray(offset, offset + ch.byteLength));
    offset += ch.byteLength;
  }
});

test('loadModel aborts stream and frees chunk buffer when chunk feed fails', () => {
  const abortedHandles = [];
  const { bridge, live, setLastError } = createMockWasmBridge({
    extraExports: {
      upix_model_load_begin() {
        return 9;
      },
      upix_model_load_chunk() {
        setLastError('ncnn parse failed: UnsupportedWeightTag');
        return -1;
      },
      upix_model_load_finish() {
        assert.fail('finish must not be called after chunk failure');
      },
      upix_model_load_abort(h) {
        abortedHandles.push(h);
      },
    },
  });

  assert.throws(
    () => bridge.loadModel('BadModel', '7767517\n', new Uint8Array([1, 2, 3, 4])),
    /ncnn parse failed: UnsupportedWeightTag/,
  );
  assert.deepEqual(abortedHandles, [9]);
  assert.equal(live.size, 0);
});

test('loadModel falls back to upix_model_load when streaming ABI exports are absent', () => {
  let legacyCalled = false;
  const { bridge, live, setResult } = createMockWasmBridge({
    extraExports: {
      upix_model_load(_nPtr, _nLen, _pPtr, _pLen, _bPtr, bLen) {
        legacyCalled = true;
        assert.equal(bLen, 4);
        return 5;
      },
      upix_model_meta_json(handle) {
        assert.equal(handle, 5);
        setResult(new globalThis.TextEncoder().encode('{"scale_factor":4}'));
        return 0;
      },
    },
  });

  const loaded = bridge.loadModel('LegacyModel-x4', '7767517\n', new Uint8Array([1, 2, 3, 4]));
  assert.equal(legacyCalled, true);
  assert.equal(loaded.handle, 5);
  assert.deepEqual(loaded.meta, { scale_factor: 4 });
  assert.equal(live.size, 0);
});

test('encodePng with resize fuses resize+encode inside WASM memory, frees src before encode, and cleans up on error', () => {
  const expected = new Uint8Array([0x89, 0x50, 0x4e, 0x47]);
  let srcPtrSeen = 0;
  let dstPtrSeen = 0;
  let srcFreedBeforeEncode = false;
  const { bridge, live, setResult, setLastError } = createMockWasmBridge({
    extraExports: {
      upix_resize_image_u8(srcPtr, srcLen, sW, sH, dstPtr, dstLen, dW, dH, ch, filter) {
        srcPtrSeen = srcPtr;
        dstPtrSeen = dstPtr;
        assert.equal(srcLen, 4 * 4 * 3);
        assert.equal(dstLen, 2 * 2 * 3);
        assert.equal(sW, 4);
        assert.equal(sH, 4);
        assert.equal(dW, 2);
        assert.equal(dH, 2);
        assert.equal(ch, 3);
        assert.equal(filter, 1);
        return 0;
      },
      upix_encode_png(pxPtr, pxLen, w, h, c) {
        assert.equal(pxPtr, dstPtrSeen);
        assert.equal(pxLen, 2 * 2 * 3);
        assert.equal(w, 2);
        assert.equal(h, 2);
        assert.equal(c, 3);
        srcFreedBeforeEncode = !live.has(srcPtrSeen);
        setResult(expected);
        return 0;
      },
    },
  });

  const out = bridge.encodePng(
    new Uint8Array(4 * 4 * 3),
    2,
    2,
    3,
    90,
    -1,
    '<x/>',
    { exif: new Uint8Array([1, 2]), icc: new Uint8Array([3, 4]) },
    { srcW: 4, srcH: 4, dstW: 2, dstH: 2, filter: 'bicubic' },
  );
  assert.deepEqual(out, expected);
  assert.equal(srcFreedBeforeEncode, true, 'source pixel buffer must be freed before encoding starts');
  assert.equal(live.size, 0, 'all WASM allocations must be freed after fused encode');

  // Verify cleanup when upix_resize_image_u8 returns an error.
  const errMock = createMockWasmBridge({
    extraExports: {
      upix_resize_image_u8() {
        errMock.setLastError('resize error: InvalidDimensions');
        return -1;
      },
      upix_encode_png() {
        assert.fail('encode must not run when resize fails');
      },
    },
  });
  setLastError('unused');
  assert.throws(
    () => errMock.bridge.encodePng(
      new Uint8Array(4 * 4 * 3),
      2,
      2,
      3,
      90,
      -1,
      '<x/>',
      null,
      { srcW: 4, srcH: 4, dstW: 2, dstH: 2, filter: 'lanczos3' },
    ),
    /resize error: InvalidDimensions/,
  );
  assert.equal(errMock.live.size, 0);
});
