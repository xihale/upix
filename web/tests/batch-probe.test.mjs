import assert from 'node:assert/strict';
import test from 'node:test';
import { setTimeout as delay } from 'node:timers/promises';

import {
  DEFAULT_PROBE_CONCURRENCY,
  createActions,
  runWithConcurrency,
} from '../src/actions.js';
import { createStore } from '../src/store.js';
import {
  decodeInputImage,
  releaseSharedDecodeSurface,
} from '../src/runtime/image-io.js';
import {
  clearWorkspaceItems,
  deleteWorkspaceItems,
  loadWorkspaceItems,
  putWorkspaceItem,
  putWorkspaceItems,
} from '../src/runtime/workspace-store.js';

const { Blob, TextEncoder, queueMicrotask } = globalThis;
const encoder = new TextEncoder();

function withPatchedGlobals(patches, fn) {
  const saved = [];
  for (const [key, value] of Object.entries(patches)) {
    const desc = Object.getOwnPropertyDescriptor(globalThis, key);
    saved.push([key, desc]);
    Object.defineProperty(globalThis, key, {
      value,
      configurable: true,
      writable: true,
    });
  }
  const restore = () => {
    for (const [key, desc] of saved.reverse()) {
      if (desc) Object.defineProperty(globalThis, key, desc);
      else delete globalThis[key];
    }
  };
  let result;
  try {
    result = fn();
  } catch (err) {
    restore();
    throw err;
  }
  if (result && typeof result.then === 'function') {
    return result.finally(restore);
  }
  restore();
  return result;
}

function makeFile(name, bytes = [0x89, 0x50, 0x4e, 0x47], type = 'image/png') {
  const blob = new Blob([new Uint8Array(bytes)], { type });
  Object.defineProperty(blob, 'name', { value: name, configurable: true });
  return blob;
}

function createTrackedIndexedDb() {
  const records = new Map();
  let openCount = 0;
  let closeCount = 0;
  const transactions = [];
  let currentDb = null;

  const indexedDB = {
    open() {
      openCount += 1;
      const req = {};
      queueMicrotask(() => {
        const db = {
          objectStoreNames: { contains: () => true },
          onclose: null,
          onversionchange: null,
          transaction(_storeName, mode) {
            const txLog = { mode, ops: [] };
            transactions.push(txLog);
            const tx = {
              oncomplete: null,
              onabort: null,
              onerror: null,
              objectStore() {
                return {
                  put(rec) {
                    txLog.ops.push({ type: 'put', id: rec.id, rec });
                    records.set(rec.id, rec);
                  },
                  delete(id) {
                    txLog.ops.push({ type: 'delete', id });
                    records.delete(id);
                  },
                  clear() {
                    txLog.ops.push({ type: 'clear' });
                    records.clear();
                  },
                  openCursor() {
                    txLog.ops.push({ type: 'cursor' });
                    const cursorReq = {};
                    const values = [...records.values()];
                    let idx = 0;
                    const emit = () => {
                      if (idx < values.length) {
                        cursorReq.onsuccess?.({
                          target: {
                            result: {
                              value: values[idx],
                              continue() {
                                idx += 1;
                                queueMicrotask(emit);
                              },
                            },
                          },
                        });
                      } else {
                        cursorReq.onsuccess?.({ target: { result: null } });
                        queueMicrotask(() => tx.oncomplete?.());
                      }
                    };
                    queueMicrotask(emit);
                    return cursorReq;
                  },
                };
              },
            };
            queueMicrotask(() => {
              if (!txLog.ops.some(op => op.type === 'cursor')) {
                tx.oncomplete?.();
              }
            });
            return tx;
          },
          close() {
            closeCount += 1;
          },
        };
        currentDb = db;
        req.result = db;
        req.onsuccess?.();
      });
      return req;
    },
  };

  return {
    indexedDB,
    records,
    transactions,
    get openCount() { return openCount; },
    get closeCount() { return closeCount; },
    get currentDb() { return currentDb; },
  };
}

/** Build a minimal binary buffer wrapped in a Blob-like spy that tracks slice() vs arrayBuffer(). */
function createSpyBlob(bytes, { type = 'application/octet-stream', name = 'image.bin' } = {}) {
  let fullReads = 0;
  const sliceReads = [];
  return {
    size: bytes.byteLength,
    type,
    name,
    get fullReads() { return fullReads; },
    get sliceReads() { return sliceReads; },
    async arrayBuffer() {
      fullReads += 1;
      return bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
    },
    slice(start = 0, end = bytes.byteLength) {
      const s = Math.max(0, Math.min(bytes.byteLength, start));
      const e = Math.max(s, Math.min(bytes.byteLength, end));
      const sub = bytes.subarray(s, e);
      return {
        size: sub.byteLength,
        async arrayBuffer() {
          sliceReads.push({ start: s, end: e, length: sub.byteLength });
          return sub.buffer.slice(sub.byteOffset, sub.byteOffset + sub.byteLength);
        },
      };
    },
  };
}

function makeLargePngBytes({
  width = 320,
  height = 240,
  colorType = 2,
  payloadBytes = 140_000,
  prefixXmp = '',
  tailXmp = '',
  preIdatPadding = 0,
} = {}) {
  const chunks = [];
  const pushChunk = (typeStr, data) => {
    const out = new Uint8Array(12 + data.byteLength);
    const dv = new DataView(out.buffer);
    dv.setUint32(0, data.byteLength, false);
    for (let i = 0; i < 4; i += 1) out[4 + i] = typeStr.charCodeAt(i);
    out.set(data, 8);
    chunks.push(out);
  };

  const ihdr = new Uint8Array(13);
  const ihdrView = new DataView(ihdr.buffer);
  ihdrView.setUint32(0, width, false);
  ihdrView.setUint32(4, height, false);
  ihdr[8] = 8;
  ihdr[9] = colorType;
  pushChunk('IHDR', ihdr);

  if (preIdatPadding > 0) {
    pushChunk('iCCP', new Uint8Array(preIdatPadding));
  }
  if (prefixXmp) {
    pushChunk('iTXt', encoder.encode(prefixXmp));
  }
  pushChunk('IDAT', new Uint8Array(payloadBytes));
  if (tailXmp) {
    pushChunk('iTXt', encoder.encode(tailXmp));
  }
  pushChunk('IEND', new Uint8Array(0));

  const sig = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
  const total = sig.byteLength + chunks.reduce((sum, c) => sum + c.byteLength, 0);
  const full = new Uint8Array(total);
  full.set(sig, 0);
  let off = sig.byteLength;
  for (const c of chunks) {
    full.set(c, off);
    off += c.byteLength;
  }
  return full;
}

function makeLargeJpegBytes({
  width = 640,
  height = 480,
  payloadBytes = 140_000,
  prefixXmp = '',
  oversizedApp2 = 0,
} = {}) {
  const parts = [new Uint8Array([0xff, 0xd8])];
  if (oversizedApp2 > 0) {
    // Emit multiple APP2 segments totaling > 64 KiB before SOF0.
    let remaining = oversizedApp2;
    while (remaining > 0) {
      const chunk = Math.min(remaining, 32_000);
      const seg = new Uint8Array(4 + chunk);
      const dv = new DataView(seg.buffer);
      seg[0] = 0xff;
      seg[1] = 0xe2;
      dv.setUint16(2, chunk + 2, false);
      parts.push(seg);
      remaining -= chunk;
    }
  }
  if (prefixXmp) {
    const xmpBytes = encoder.encode(prefixXmp);
    const seg = new Uint8Array(4 + xmpBytes.byteLength);
    const dv = new DataView(seg.buffer);
    seg[0] = 0xff;
    seg[1] = 0xe1;
    dv.setUint16(2, xmpBytes.byteLength + 2, false);
    seg.set(xmpBytes, 4);
    parts.push(seg);
  }
  // SOF0 segment
  const sof = new Uint8Array(11);
  const sofView = new DataView(sof.buffer);
  sof[0] = 0xff;
  sof[1] = 0xc0;
  sofView.setUint16(2, 9, false);
  sof[4] = 8;
  sofView.setUint16(5, height, false);
  sofView.setUint16(7, width, false);
  sof[9] = 3;
  parts.push(sof);
  // SOS + entropy payload + EOI
  parts.push(new Uint8Array([0xff, 0xda, 0x00, 0x02]));
  parts.push(new Uint8Array(payloadBytes));
  parts.push(new Uint8Array([0xff, 0xd9]));

  const total = parts.reduce((sum, p) => sum + p.byteLength, 0);
  const full = new Uint8Array(total);
  let off = 0;
  for (const p of parts) {
    full.set(p, off);
    off += p.byteLength;
  }
  return full;
}

function makeLargeWebpBytes({ width = 512, height = 384, alpha = true, payloadBytes = 140_000, tailXmp = '' } = {}) {
  const xmpBytes = tailXmp ? encoder.encode(tailXmp) : new Uint8Array(0);
  const total = 30 + payloadBytes + xmpBytes.byteLength;
  const full = new Uint8Array(total);
  const dv = new DataView(full.buffer);
  // RIFF .... WEBP VP8X
  full.set(encoder.encode('RIFF'), 0);
  dv.setUint32(4, total - 8, true);
  full.set(encoder.encode('WEBP'), 8);
  full.set(encoder.encode('VP8X'), 12);
  dv.setUint32(16, 10, true);
  full[20] = (alpha ? 0x10 : 0x00) | (tailXmp ? 0x04 : 0x00);
  const wMinus1 = width - 1;
  const hMinus1 = height - 1;
  full[24] = wMinus1 & 0xff;
  full[25] = (wMinus1 >> 8) & 0xff;
  full[26] = (wMinus1 >> 16) & 0xff;
  full[27] = hMinus1 & 0xff;
  full[28] = (hMinus1 >> 8) & 0xff;
  full[29] = (hMinus1 >> 16) & 0xff;
  if (xmpBytes.byteLength) {
    full.set(xmpBytes, total - xmpBytes.byteLength);
  }
  return full;
}

function makeFakeAvifBytes(payloadBytes = 80_000) {
  const full = new Uint8Array(16 + payloadBytes);
  full.set([0x00, 0x00, 0x00, 0x10, 0x66, 0x74, 0x79, 0x70, 0x61, 0x76, 0x69, 0x66], 0);
  return full;
}

function parseMockSrMarker(bytes) {
  const text = new globalThis.TextDecoder().decode(bytes);
  const idx = text.indexOf('urn:upix:sr:1');
  if (idx === -1) return null;
  const window = text.slice(idx, idx + 256);
  const modelMatch = window.match(/model="([^"]+)"/);
  const scaleMatch = window.match(/scale="(\d+)"/);
  if (!modelMatch || !scaleMatch) return null;
  return { model: modelMatch[1], scale: Number(scaleMatch[1]), ts: 123456 };
}

test('runWithConcurrency caps concurrent workers accurately', async () => {
  let inFlight = 0;
  let peak = 0;
  const seen = [];
  const items = Array.from({ length: 24 }, (_, i) => i);

  await runWithConcurrency(items, 5, async (item) => {
    inFlight += 1;
    peak = Math.max(peak, inFlight);
    await delay(2);
    seen.push(item);
    inFlight -= 1;
  });

  assert.equal(peak, 5);
  assert.equal(seen.length, 24);
  assert.deepEqual([...seen].sort((a, b) => a - b), items);
});

test('addFiles and restoreWorkspace cap probeImage concurrency, persist initial batch, and batch store updates', async () => {
  const trackedIdb = createTrackedIndexedDb();

  await withPatchedGlobals({ indexedDB: trackedIdb.indexedDB }, async () => {
    const store = createStore({
      queue: [],
      activeId: null,
      models: [],
      settings: { backend: 'auto' },
    });

    let queueSubCalls = 0;
    store.subscribe(['queue'], () => {
      queueSubCalls += 1;
    });
    // Initial subscribe callback fires once.
    assert.equal(queueSubCalls, 1);

    let inFlight = 0;
    let peak = 0;
    let firstProbeStarted = false;
    let persistedCountAtFirstProbe = 0;
    const files = Array.from({ length: 24 }, (_, i) => makeFile(`img_${i}.png`));

    const runtime = {
      init: async () => {},
      getCapabilities: async () => ({ wasm: { available: true } }),
      listModels: async () => ({ models: [] }),
      probeImage: async (file) => {
        if (!firstProbeStarted) {
          firstProbeStarted = true;
          // Allow the initial batched putWorkspaceItems transaction to commit.
          await delay(5);
          persistedCountAtFirstProbe = trackedIdb.records.size;
        }
        inFlight += 1;
        peak = Math.max(peak, inFlight);
        await delay(4);
        inFlight -= 1;
        return { width: 64, height: 64, channels: 3, format: 'PNG', srMarker: null, name: file.name };
      },
    };

    const actions = createActions({ runtime, store, toast: () => {} });
    await actions.addFiles(files);
    await delay(20);

    // 1. Concurrency never exceeded DEFAULT_PROBE_CONCURRENCY (4).
    assert.ok(peak <= DEFAULT_PROBE_CONCURRENCY, `Expected peak <= ${DEFAULT_PROBE_CONCURRENCY}, got ${peak}`);
    assert.equal(peak, DEFAULT_PROBE_CONCURRENCY);

    // 2. Initial import persisted all 24 items in ONE batched readwrite transaction before probes finished.
    assert.equal(persistedCountAtFirstProbe, 24);
    const initialWriteTx = trackedIdb.transactions.find(tx => tx.mode === 'readwrite');
    assert.ok(initialWriteTx);
    assert.equal(initialWriteTx.ops.length, 24);

    // 3. Store subscriber ran in grouped batches, far fewer than 1 (initial) + 1 (add) + 24 (per-item).
    const probeSubscriberUpdates = queueSubCalls - 2; // exclude initial subscribe + initial addFiles store.set
    assert.ok(
      probeSubscriberUpdates > 0 && probeSubscriberUpdates < 15,
      `Expected batched subscriber updates (< 15 for 24 items), got ${probeSubscriberUpdates}`,
    );

    // All 24 items finished probing cleanly.
    assert.equal(store.get().queue.length, 24);
    assert.ok(store.get().queue.every(i => i.status === 'queued' && i.probe?.width === 64));

    // 4. Persisted probe writes also used batched transactions (far fewer than 24 single-item puts).
    const writeTxCount = trackedIdb.transactions.filter(tx => tx.mode === 'readwrite').length;
    assert.ok(writeTxCount < 15, `Expected batched IndexedDB write transactions, got ${writeTxCount}`);

    // 5. Simulate reload with 24 unprobed records in IndexedDB: restoreWorkspace caps concurrency too.
    for (const [id, rec] of trackedIdb.records.entries()) {
      trackedIdb.records.set(id, { ...rec, probe: null, status: 'queued' });
    }
    let restoreInFlight = 0;
    let restorePeak = 0;
    let restoreQueueSubCalls = 0;
    const store2 = createStore({
      queue: [],
      activeId: null,
      models: [],
      settings: { backend: 'auto' },
    });
    store2.subscribe(['queue'], () => { restoreQueueSubCalls += 1; });

    const actions2 = createActions({
      runtime: {
        ...runtime,
        probeImage: async () => {
          restoreInFlight += 1;
          restorePeak = Math.max(restorePeak, restoreInFlight);
          await delay(4);
          restoreInFlight -= 1;
          return { width: 128, height: 128, channels: 3, format: 'PNG', srMarker: null };
        },
      },
      store: store2,
      toast: () => {},
      probeConcurrency: 5,
    });
    await actions2.init();
    await delay(20);

    assert.equal(restorePeak, 5);
    assert.equal(store2.get().queue.length, 24);
    assert.ok(store2.get().queue.every(i => i.status === 'queued' && i.probe?.width === 128));
    const restoreProbeUpdates = restoreQueueSubCalls - 2;
    assert.ok(
      restoreProbeUpdates > 0 && restoreProbeUpdates < 15,
      `Expected batched restore subscriber updates, got ${restoreProbeUpdates}`,
    );
  });
});

test('wsChain preserves write ordering so removeItem and clearQueue are never resurrected by pending probe flushes', async () => {
  const trackedIdb = createTrackedIndexedDb();

  await withPatchedGlobals({ indexedDB: trackedIdb.indexedDB }, async () => {
    const store = createStore({ queue: [], activeId: null, models: [], settings: {} });
    const releases = [];
    const runtime = {
      probeImage: () => new Promise((resolve) => {
        releases.push(() => resolve({ width: 32, height: 32, channels: 3, format: 'PNG', srMarker: null }));
      }),
    };

    const actions = createActions({ runtime, store, toast: () => {}, probeConcurrency: 4 });
    const files = Array.from({ length: 4 }, (_, i) => makeFile(`item_${i}.png`));
    const addPromise = actions.addFiles(files);
    await delay(5);

    // Resolve item 0, then immediately remove it before the batched flush fires.
    releases[0]();
    await Promise.resolve();
    actions.removeItem(1);

    // Resolve remaining probes.
    releases[1]();
    releases[2]();
    releases[3]();
    await addPromise;
    await delay(20);

    assert.equal(trackedIdb.records.has(1), false, 'Removed item must not be resurrected in IndexedDB');
    assert.equal(trackedIdb.records.size, 3);

    actions.clearQueue();
    await delay(20);
    assert.equal(trackedIdb.records.size, 0);
  });
});

test('workspace-store reuses cached IDBDatabase connection, resets on close/versionchange, and batches putWorkspaceItems', async () => {
  const trackedIdb = createTrackedIndexedDb();

  await withPatchedGlobals({ indexedDB: trackedIdb.indexedDB }, async () => {
    await putWorkspaceItems([
      { id: 1, name: 'a.png' },
      { id: 2, name: 'b.png' },
      { id: 3, name: 'c.png' },
    ]);
    await putWorkspaceItem({ id: 4, name: 'd.png' });
    const loaded = await loadWorkspaceItems();
    assert.deepEqual(loaded.map(r => r.id), [1, 2, 3, 4]);

    // All three operations reused ONE open connection with zero closes.
    assert.equal(trackedIdb.openCount, 1);
    assert.equal(trackedIdb.closeCount, 0);

    // putWorkspaceItems wrote all 3 records in a single readwrite transaction.
    assert.equal(trackedIdb.transactions[0].mode, 'readwrite');
    assert.equal(trackedIdb.transactions[0].ops.length, 3);

    // onclose invalidates the cached handle so the next operation reopens.
    trackedIdb.currentDb.onclose();
    await deleteWorkspaceItems([1]);
    assert.equal(trackedIdb.openCount, 2);

    // onversionchange invalidates and closes the stale handle so the next operation reopens.
    const prevCloses = trackedIdb.closeCount;
    trackedIdb.currentDb.onversionchange();
    assert.equal(trackedIdb.closeCount, prevCloses + 1);
    await clearWorkspaceItems();
    assert.equal(trackedIdb.openCount, 3);
    assert.equal(trackedIdb.records.size, 0);
  });
});

test('decodeInputImage metadataOnly slices PNG, JPEG, and WebP headers & XMP markers without reading full buffer', async () => {
  const wasmBridge = { probeSrMarker: parseMockSrMarker };
  const xmp = '<x:xmpmeta><rdf:Description xmlns:cs="urn:upix:sr:1" cs:model="AnimeSharp-x4" cs:scale="4"/></x:xmpmeta>';

  // 1. Large PNG with XMP in tail slice
  const pngSpy = createSpyBlob(
    makeLargePngBytes({ width: 1024, height: 768, colorType: 6, payloadBytes: 180_000, tailXmp: xmp }),
    { type: 'image/png', name: 'large.png' },
  );
  const pngMeta = await decodeInputImage(pngSpy, wasmBridge, { metadataOnly: true });
  assert.equal(pngMeta.width, 1024);
  assert.equal(pngMeta.height, 768);
  assert.equal(pngMeta.channels, 4);
  assert.equal(pngMeta.format, 'PNG');
  assert.equal(pngMeta.srMarker?.model, 'AnimeSharp-x4');
  assert.equal(pngSpy.fullReads, 0);
  assert.equal(pngSpy.sliceReads.length, 2); // head + tail

  // 2. Large JPEG with XMP in prefix slice
  const jpgSpy = createSpyBlob(
    makeLargeJpegBytes({ width: 1920, height: 1080, payloadBytes: 180_000, prefixXmp: xmp }),
    { type: 'image/jpeg', name: 'large.jpg' },
  );
  const jpgMeta = await decodeInputImage(jpgSpy, wasmBridge, { metadataOnly: true });
  assert.equal(jpgMeta.width, 1920);
  assert.equal(jpgMeta.height, 1080);
  assert.equal(jpgMeta.channels, 3);
  assert.equal(jpgMeta.format, 'JPEG');
  assert.equal(jpgMeta.srMarker?.scale, 4);
  assert.equal(jpgSpy.fullReads, 0);
  assert.equal(jpgSpy.sliceReads.length, 1); // found in head slice, no tail read needed

  // 3. Large WebP with XMP in tail slice
  const webpSpy = createSpyBlob(
    makeLargeWebpBytes({ width: 800, height: 600, alpha: true, payloadBytes: 180_000, tailXmp: xmp }),
    { type: 'image/webp', name: 'large.webp' },
  );
  const webpMeta = await decodeInputImage(webpSpy, wasmBridge, { metadataOnly: true });
  assert.equal(webpMeta.width, 800);
  assert.equal(webpMeta.height, 600);
  assert.equal(webpMeta.channels, 4);
  assert.equal(webpMeta.format, 'WEBP');
  assert.equal(webpMeta.srMarker?.model, 'AnimeSharp-x4');
  assert.equal(webpSpy.fullReads, 0);
  assert.equal(webpSpy.sliceReads.length, 2);

  // 4. Oversized JPEG header (> 64 KiB APP2 before SOF0) falls back to full buffer cleanly
  const bigHeaderJpg = createSpyBlob(
    makeLargeJpegBytes({ width: 640, height: 480, oversizedApp2: 72_000, payloadBytes: 10_000 }),
    { type: 'image/jpeg', name: 'big-icc.jpg' },
  );
  const bigHeaderMeta = await decodeInputImage(bigHeaderJpg, wasmBridge, { metadataOnly: true });
  assert.equal(bigHeaderMeta.width, 640);
  assert.equal(bigHeaderMeta.height, 480);
  assert.equal(bigHeaderJpg.fullReads, 1);

  // 5. Minimal Blob mock without .slice falls back cleanly to arrayBuffer()
  const pngBytes = makeLargePngBytes({ width: 48, height: 32, payloadBytes: 64 });
  const minimalMock = {
    type: 'image/png',
    name: 'minimal.png',
    async arrayBuffer() {
      return pngBytes.buffer.slice(pngBytes.byteOffset, pngBytes.byteOffset + pngBytes.byteLength);
    },
  };
  const minimalMeta = await decodeInputImage(minimalMock, wasmBridge, { metadataOnly: true });
  assert.equal(minimalMeta.width, 48);
  assert.equal(minimalMeta.height, 32);
  assert.equal(minimalMeta.channels, 3);

  // 6. AVIF falls back to bitmap decode and concurrent fallback probes serialize sharedDecodeSurface
  let activeSurfaceUsers = 0;
  let maxSurfaceUsers = 0;
  class TrackingOffscreenCanvas {
    constructor(w, h) {
      this.width = w;
      this.height = h;
    }
    getContext() {
      return {
        drawImage: (bmp) => {
          // Verify the canvas dimensions match the bitmap being drawn (no concurrent overwrite).
          assert.equal(this.width, bmp.width);
          assert.equal(this.height, bmp.height);
        },
        getImageData: (_x, _y, w, h) => ({
          data: new Uint8ClampedArray(w * h * 4).fill(255),
        }),
      };
    }
  }

  let bitmapSeq = 0;
  await withPatchedGlobals(
    {
      OffscreenCanvas: TrackingOffscreenCanvas,
      createImageBitmap: async () => {
        activeSurfaceUsers += 1;
        maxSurfaceUsers = Math.max(maxSurfaceUsers, activeSurfaceUsers);
        const idx = bitmapSeq;
        bitmapSeq += 1;
        await delay(5);
        return {
          width: 32 + idx * 16,
          height: 24 + idx * 8,
          close() {
            activeSurfaceUsers -= 1;
          },
        };
      },
    },
    async () => {
      releaseSharedDecodeSurface();
      const avif1 = createSpyBlob(makeFakeAvifBytes(), { type: 'image/avif', name: 'a.avif' });
      const avif2 = createSpyBlob(makeFakeAvifBytes(), { type: 'image/avif', name: 'b.avif' });
      const [m1, m2] = await Promise.all([
        decodeInputImage(avif1, wasmBridge, { metadataOnly: true }),
        decodeInputImage(avif2, wasmBridge, { metadataOnly: true }),
      ]);
      assert.equal(maxSurfaceUsers, 1, 'Concurrent fallback probes must serialize sharedDecodeSurface');
      assert.equal(m1.format, 'AVIF');
      assert.equal(m2.format, 'AVIF');
      assert.notEqual(m1.width, m2.width);
      releaseSharedDecodeSurface();
    },
  );
});
