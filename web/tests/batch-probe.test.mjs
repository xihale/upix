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
  putWorkspaceItems,
  putWorkspaceMeta,
  putWorkspaceMetas,
  putWorkspaceOutput,
} from '../src/runtime/workspace-store.js';

const { Blob, TextEncoder, clearTimeout, queueMicrotask, setTimeout } = globalThis;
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

function createTrackedIndexedDb({ version: initialVersion = 0, initialStores = null } = {}) {
  const stores = new Map();
  let dbVersion = initialVersion;
  if (initialStores) {
    for (const [name, entries] of Object.entries(initialStores)) {
      const map = new Map();
      for (const rec of entries) map.set(rec.id, rec);
      stores.set(name, map);
    }
  }
  let openCount = 0;
  let closeCount = 0;
  const transactions = [];
  let currentDb = null;

  function makeObjectStoreHandle(name, txLog, trackCursor) {
    const getStoreMap = () => {
      const map = stores.get(name);
      if (!map) throw new Error(`Object store "${name}" does not exist`);
      return map;
    };
    return {
      get(id) {
        txLog?.ops.push({ store: name, type: 'get', id });
        const getReq = {};
        const doneGet = trackCursor();
        queueMicrotask(() => {
          const val = getStoreMap().get(id);
          getReq.result = val;
          getReq.onsuccess?.({ target: { result: val } });
          doneGet();
        });
        return getReq;
      },
      put(rec) {
        txLog?.ops.push({ store: name, type: 'put', id: rec.id, rec });
        getStoreMap().set(rec.id, rec);
      },
      delete(id) {
        txLog?.ops.push({ store: name, type: 'delete', id });
        getStoreMap().delete(id);
      },
      clear() {
        txLog?.ops.push({ store: name, type: 'clear' });
        getStoreMap().clear();
      },
      openCursor() {
        txLog?.ops.push({ store: name, type: 'cursor' });
        const cursorReq = {};
        const values = [...getStoreMap().values()];
        let idx = 0;
        const doneCursor = trackCursor();
        const emit = () => {
          if (idx < values.length) {
            const cursor = {
              value: values[idx],
              continue() {
                idx += 1;
                queueMicrotask(emit);
              },
            };
            cursorReq.result = cursor;
            cursorReq.onsuccess?.({ target: { result: cursor } });
          } else {
            cursorReq.result = null;
            cursorReq.onsuccess?.({ target: { result: null } });
            doneCursor();
          }
        };
        queueMicrotask(emit);
        return cursorReq;
      },
    };
  }

  const indexedDB = {
    open(_name, requestedVersion = 1) {
      openCount += 1;
      const req = {};
      queueMicrotask(() => {
        const db = {
          get version() { return dbVersion; },
          objectStoreNames: {
            contains: (storeName) => stores.has(storeName),
          },
          createObjectStore(storeName) {
            if (!stores.has(storeName)) stores.set(storeName, new Map());
            return makeObjectStoreHandle(storeName, null, () => () => {});
          },
          deleteObjectStore(storeName) {
            stores.delete(storeName);
          },
          onclose: null,
          onversionchange: null,
          transaction(storeNames, mode) {
            const names = Array.isArray(storeNames) ? [...storeNames] : [storeNames];
            for (const storeName of names) {
              if (!stores.has(storeName)) {
                throw new Error(`Object store "${storeName}" not found`);
              }
            }
            const txLog = { storeNames: names, mode, ops: [] };
            transactions.push(txLog);
            let pendingCursors = 0;
            let bodyDone = false;
            let completed = false;
            const maybeComplete = () => {
              if (completed || !bodyDone || pendingCursors > 0) return;
              completed = true;
              queueMicrotask(() => tx.oncomplete?.());
            };
            const trackCursor = () => {
              pendingCursors += 1;
              return () => {
                pendingCursors -= 1;
                maybeComplete();
              };
            };
            const tx = {
              oncomplete: null,
              onabort: null,
              onerror: null,
              objectStore(storeName) {
                if (!names.includes(storeName)) {
                  throw new Error(`Object store "${storeName}" not in transaction scope`);
                }
                return makeObjectStoreHandle(storeName, txLog, trackCursor);
              },
            };
            queueMicrotask(() => {
              bodyDone = true;
              maybeComplete();
            });
            return tx;
          },
          close() {
            closeCount += 1;
          },
        };
        currentDb = db;
        req.result = db;

        if (requestedVersion > dbVersion) {
          dbVersion = requestedVersion;
          let upgradePendingCursors = 0;
          let upgradeBodyDone = false;
          let upgradeFinished = false;
          const maybeFinishUpgrade = () => {
            if (upgradeFinished || !upgradeBodyDone || upgradePendingCursors > 0) return;
            upgradeFinished = true;
            queueMicrotask(() => req.onsuccess?.());
          };
          const trackUpgradeCursor = () => {
            upgradePendingCursors += 1;
            return () => {
              upgradePendingCursors -= 1;
              maybeFinishUpgrade();
            };
          };
          req.transaction = {
            objectStore(storeName) {
              return makeObjectStoreHandle(storeName, null, trackUpgradeCursor);
            },
          };
          req.onupgradeneeded?.();
          upgradeBodyDone = true;
          maybeFinishUpgrade();
        } else {
          req.onsuccess?.();
        }
      });
      return req;
    },
  };

  return {
    indexedDB,
    stores,
    transactions,
    get version() { return dbVersion; },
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
          persistedCountAtFirstProbe = trackedIdb.stores.get('items_meta')?.size ?? 0;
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
    assert.deepEqual(initialWriteTx.storeNames, ['items_meta', 'items_inputs']);
    assert.equal(initialWriteTx.ops.filter(op => op.store === 'items_meta' && op.type === 'put').length, 24);
    assert.equal(initialWriteTx.ops.filter(op => op.store === 'items_inputs' && op.type === 'put').length, 24);

    // 3. Store subscriber ran in grouped batches, far fewer than 1 (initial) + 1 (add) + 24 (per-item).
    const probeSubscriberUpdates = queueSubCalls - 2; // exclude initial subscribe + initial addFiles store.set
    assert.ok(
      probeSubscriberUpdates > 0 && probeSubscriberUpdates < 15,
      `Expected batched subscriber updates (< 15 for 24 items), got ${probeSubscriberUpdates}`,
    );

    // All 24 items finished probing cleanly.
    assert.equal(store.get().queue.length, 24);
    assert.ok(store.get().queue.every(i => i.status === 'queued' && i.probe?.width === 64));

    // 4. Persisted probe writes also used batched transactions (far fewer than 24 single-item puts)
    // and never touched items_inputs after initial import.
    const writeTxs = trackedIdb.transactions.filter(tx => tx.mode === 'readwrite');
    assert.ok(writeTxs.length < 15, `Expected batched IndexedDB write transactions, got ${writeTxs.length}`);
    const inputPutCount = writeTxs
      .flatMap(tx => tx.ops)
      .filter(op => op.store === 'items_inputs' && op.type === 'put').length;
    assert.equal(inputPutCount, 24, 'Probe batches must not rewrite items_inputs');

    // 5. Simulate reload with 24 unprobed records in IndexedDB: restoreWorkspace caps concurrency too.
    const metaStore = trackedIdb.stores.get('items_meta');
    for (const [id, rec] of metaStore.entries()) {
      metaStore.set(id, { ...rec, probe: null, status: 'queued' });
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

    assert.equal(trackedIdb.stores.get('items_meta').has(1), false, 'Removed item must not be resurrected in items_meta');
    assert.equal(trackedIdb.stores.get('items_inputs').has(1), false, 'Removed item must not be resurrected in items_inputs');
    assert.equal(trackedIdb.stores.get('items_meta').size, 3);
    assert.equal(trackedIdb.stores.get('items_inputs').size, 3);

    actions.clearQueue();
    await delay(20);
    assert.equal(trackedIdb.stores.get('items_meta').size, 0);
    assert.equal(trackedIdb.stores.get('items_inputs').size, 0);
    assert.equal(trackedIdb.stores.get('items_outputs').size, 0);
  });
});

test('workspace-store reuses cached IDBDatabase connection, resets on close/versionchange, and batches putWorkspaceItems', async () => {
  const trackedIdb = createTrackedIndexedDb();

  await withPatchedGlobals({ indexedDB: trackedIdb.indexedDB }, async () => {
    await putWorkspaceItems([
      { id: 1, name: 'a.png', file: makeFile('a.png') },
      { id: 2, name: 'b.png', file: makeFile('b.png') },
      { id: 3, name: 'c.png', file: makeFile('c.png') },
    ]);
    await putWorkspaceItems([{ id: 4, name: 'd.png', file: makeFile('d.png') }]);
    const loaded = await loadWorkspaceItems();
    assert.deepEqual(loaded.map(r => r.id), [1, 2, 3, 4]);

    // All three operations reused ONE open connection with zero closes.
    assert.equal(trackedIdb.openCount, 1);
    assert.equal(trackedIdb.closeCount, 0);

    // putWorkspaceItems wrote all 3 records in a single readwrite transaction across meta + inputs.
    assert.equal(trackedIdb.transactions[0].mode, 'readwrite');
    assert.deepEqual(trackedIdb.transactions[0].storeNames, ['items_meta', 'items_inputs']);
    assert.equal(trackedIdb.transactions[0].ops.filter(op => op.store === 'items_meta').length, 3);
    assert.equal(trackedIdb.transactions[0].ops.filter(op => op.store === 'items_inputs').length, 3);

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
    assert.equal(trackedIdb.stores.get('items_meta').size, 0);
    assert.equal(trackedIdb.stores.get('items_inputs').size, 0);
    assert.equal(trackedIdb.stores.get('items_outputs').size, 0);
  });
});

test('workspace-store migrates DB_VERSION 1 legacy items store to DB_VERSION 2 split stores and ignores orphaned metadata', async () => {
  const file1 = makeFile('queued.png', [1, 2, 3]);
  const file2 = makeFile('done.png', [4, 5, 6]);
  const file3 = makeFile('skipped.png', [7, 8, 9]);
  const file4 = makeFile('failed.png', [10, 11, 12]);
  const outBlob2 = new Blob([new Uint8Array([99, 98, 97])], { type: 'image/png' });

  const legacyRecords = [
    {
      id: 1,
      name: 'queued.png',
      relativePath: '',
      file: file1,
      probe: { width: 64, height: 64, channels: 3, format: 'PNG' },
      marker: null,
      force: false,
      status: 'queued',
      error: '',
      result: null,
    },
    {
      id: 2,
      name: 'done.png',
      relativePath: 'sub/done.png',
      file: file2,
      probe: { width: 128, height: 128, channels: 4, format: 'PNG' },
      marker: null,
      force: true,
      status: 'done',
      error: '',
      result: { width: 256, height: 256, mimeType: 'image/png', filename: 'done-upix.png', blob: outBlob2 },
    },
    {
      id: 3,
      name: 'skipped.png',
      relativePath: '',
      file: file3,
      probe: { width: 64, height: 64, channels: 3, format: 'PNG' },
      marker: { model: 'x2', scale: 2 },
      force: false,
      status: 'skipped',
      error: '',
      result: { skipped: true, existingMarker: { model: 'x2', scale: 2 } },
    },
    {
      id: 4,
      name: 'failed.png',
      relativePath: '',
      file: file4,
      probe: null,
      marker: null,
      force: false,
      status: 'failed',
      error: 'decode failed',
      result: null,
    },
  ];

  const trackedIdb = createTrackedIndexedDb({
    version: 1,
    initialStores: { items: legacyRecords },
  });

  await withPatchedGlobals({ indexedDB: trackedIdb.indexedDB }, async () => {
    const loaded = await loadWorkspaceItems();

    assert.equal(trackedIdb.version, 3);
    assert.equal(trackedIdb.stores.has('items'), false, 'Legacy items store must be deleted after migration');
    assert.equal(trackedIdb.stores.get('items_meta').size, 4);
    assert.equal(trackedIdb.stores.get('items_inputs').size, 4);
    assert.equal(trackedIdb.stores.get('items_outputs').size, 1);
    assert.equal(trackedIdb.stores.has('items_thumbs'), true, 'items_thumbs store must exist after migration');

    // Metadata records must not embed file or result.blob.
    for (const meta of trackedIdb.stores.get('items_meta').values()) {
      assert.equal('file' in meta, false);
      if (meta.result) assert.equal('blob' in meta.result, false);
    }
    assert.equal(trackedIdb.stores.get('items_inputs').get(2).file, file2);
    assert.equal(trackedIdb.stores.get('items_outputs').get(2).blob, outBlob2);

    // Reconstructed items match the original legacy records.
    assert.deepEqual(loaded, legacyRecords);

    // Orphan resilience: items_meta without a matching items_inputs blob is ignored.
    await putWorkspaceMeta({ id: 99, name: 'orphan.png', status: 'queued', error: '', result: null });
    trackedIdb.stores.get('items_outputs').set(99, { id: 99, blob: outBlob2 });
    const afterOrphan = await loadWorkspaceItems();
    assert.deepEqual(afterOrphan.map(r => r.id), [1, 2, 3, 4]);

    // Direct targeted helpers: putWorkspaceMetas & putWorkspaceOutput (delete and write).
    await putWorkspaceMetas([{ ...trackedIdb.stores.get('items_meta').get(1), force: true }]);
    assert.equal(trackedIdb.stores.get('items_meta').get(1).force, true);
    await putWorkspaceOutput({ ...trackedIdb.stores.get('items_meta').get(2), status: 'queued', result: null }, null);
    assert.equal(trackedIdb.stores.get('items_outputs').has(2), false);
    await putWorkspaceOutput({ ...trackedIdb.stores.get('items_meta').get(2), status: 'done' }, outBlob2);
    assert.equal(trackedIdb.stores.get('items_outputs').get(2).blob, outBlob2);
  });
});

test('actions write input blobs once, skip no-op pre-processing writes, and write output blobs only on done', async () => {
  const trackedIdb = createTrackedIndexedDb();

  await withPatchedGlobals({
    indexedDB: trackedIdb.indexedDB,
    requestAnimationFrame: (cb) => setTimeout(cb, 0),
    cancelAnimationFrame: (id) => clearTimeout(id),
  }, async () => {
    const store = createStore({
      queue: [],
      activeId: null,
      running: false,
      progress: null,
      caps: { wasm: { available: true } },
      models: [{ name: 'test-x2', scale: 2, installed: true }],
      settings: { backend: 'wasm', modelName: 'test-x2', force: false },
    });

    const outBlob1 = new Blob([new Uint8Array([1, 1, 1])], { type: 'image/png' });
    const outBlob2 = new Blob([new Uint8Array([2, 2, 2])], { type: 'image/png' });
    const outBlob1Retry = new Blob([new Uint8Array([3, 3, 3])], { type: 'image/png' });

    let processCall = 0;
    const txCountAtProcessStart = [];
    const runtime = {
      probeImage: async (file) => ({ width: 64, height: 64, channels: 3, format: 'PNG', srMarker: null, name: file.name }),
      processImage: async (_file, options) => {
        // Wait a tick so any pre-processing wsEnqueue write would have executed.
        await delay(5);
        txCountAtProcessStart.push(trackedIdb.transactions.length);
        processCall += 1;
        if (processCall === 1) {
          return { width: 128, height: 128, mimeType: 'image/png', filename: 'a-upix.png', blob: outBlob1 };
        }
        if (processCall === 2 && !options.force) {
          return { skipped: true, existingMarker: { model: 'test-x2', scale: 2 } };
        }
        if (processCall === 3) {
          return { width: 128, height: 128, mimeType: 'image/png', filename: 'b-upix.png', blob: outBlob2 };
        }
        if (processCall === 4) {
          throw new Error('simulated failure');
        }
        if (processCall === 5) {
          return { width: 128, height: 128, mimeType: 'image/png', filename: 'b-upix-2.png', blob: outBlob2 };
        }
        return { width: 128, height: 128, mimeType: 'image/png', filename: 'a-retry.png', blob: outBlob1Retry };
      },
    };

    const actions = createActions({ runtime, store, toast: () => {} });
    const fileA = makeFile('a.png', [10, 20]);
    const fileB = makeFile('b.png', [30, 40]);

    // 1. Import & probe
    await actions.addFiles([fileA, fileB]);
    await delay(20);

    // 2. Toggle force on item 1 before first run (metadata-only)
    actions.setItemForce(1, true);
    await delay(10);

    const txCountBeforeFirstRun = trackedIdb.transactions.length;
    // 3. First run on freshly queued items: item 1 -> done, item 2 -> skipped
    await actions.startProcessing();
    await delay(20);

    // Starting upscaling on freshly queued item 1 triggered ZERO IDB writes before inference!
    assert.equal(txCountAtProcessStart[0], txCountBeforeFirstRun);
    assert.equal(trackedIdb.stores.get('items_outputs').get(1)?.blob, outBlob1);
    assert.equal(trackedIdb.stores.get('items_outputs').has(2), false);

    // 4. Toggle force on skipped item 2 -> becomes queued (metadata-only), then process -> done
    actions.setItemForce(2, true);
    await delay(10);
    const txCountBeforeSecondRun = trackedIdb.transactions.length;
    await actions.startProcessing();
    await delay(20);
    // Item 2 was already persisted as queued with empty error & null result -> 0 pre-processing writes!
    assert.equal(txCountAtProcessStart[2], txCountBeforeSecondRun);
    assert.equal(trackedIdb.stores.get('items_outputs').get(2)?.blob, outBlob2);

    // 5. Re-run when all items are done: item 1 fails, item 2 succeeds.
    // Re-running item 1 must update metadata and delete its stale items_outputs entry in one transaction before inference.
    const txCountBeforeRerun = trackedIdb.transactions.length;
    await actions.startProcessing();
    await delay(20);
    const rerunPreTx = trackedIdb.transactions[txCountBeforeRerun];
    assert.deepEqual(rerunPreTx.storeNames, ['items_meta', 'items_outputs']);
    assert.ok(rerunPreTx.ops.some(op => op.store === 'items_meta' && op.type === 'put' && op.id === 1));
    assert.ok(rerunPreTx.ops.some(op => op.store === 'items_outputs' && op.type === 'delete' && op.id === 1));
    assert.equal(trackedIdb.stores.get('items_outputs').has(1), false, 'Failed re-run must leave no stale output blob');

    // 6. Retry failed item 1 -> done
    await actions.retryItem(1);
    await delay(20);
    assert.equal(trackedIdb.stores.get('items_outputs').get(1)?.blob, outBlob1Retry);

    // 7. Subsequent metadata-only update on done item must not rewrite items_inputs or items_outputs.
    const outputPutsBeforeToggle = trackedIdb.transactions
      .flatMap(tx => tx.ops)
      .filter(op => op.store === 'items_outputs' && op.type === 'put').length;
    actions.setItemForce(1, false);
    await delay(10);
    const outputPutsAfterToggle = trackedIdb.transactions
      .flatMap(tx => tx.ops)
      .filter(op => op.store === 'items_outputs' && op.type === 'put').length;
    assert.equal(outputPutsAfterToggle, outputPutsBeforeToggle);

    // Final invariant: items_inputs was written EXACTLY ONCE per item across the entire lifecycle!
    const inputPutsById = new Map();
    for (const tx of trackedIdb.transactions) {
      for (const op of tx.ops) {
        if (op.store === 'items_inputs' && op.type === 'put') {
          inputPutsById.set(op.id, (inputPutsById.get(op.id) ?? 0) + 1);
        }
      }
    }
    assert.equal(inputPutsById.get(1), 1, 'Item 1 input blob must be written exactly once');
    assert.equal(inputPutsById.get(2), 1, 'Item 2 input blob must be written exactly once');
  });
});

test('removeItem, downloadItem, downloadZip, saveToFolder, and clearQueue atomically clean all three stores', async () => {
  const trackedIdb = createTrackedIndexedDb();

  const makeMockDirHandle = () => ({
    async getFileHandle() {
      return {
        async createWritable() {
          return {
            async write() {},
            async close() {},
          };
        },
      };
    },
    async getDirectoryHandle() {
      return makeMockDirHandle();
    },
  });

  await withPatchedGlobals({
    indexedDB: trackedIdb.indexedDB,
    requestAnimationFrame: (cb) => setTimeout(cb, 0),
    cancelAnimationFrame: (id) => clearTimeout(id),
    document: {
      createElement: () => ({ click() {}, remove() {}, setAttribute() {} }),
      body: { append() {}, appendChild() {}, removeChild() {} },
    },
    window: {
      showDirectoryPicker: async () => makeMockDirHandle(),
    },
  }, async () => {
    const store = createStore({
      queue: [],
      activeId: null,
      running: false,
      progress: null,
      caps: { wasm: { available: true } },
      models: [{ name: 'test-x2', scale: 2, installed: true }],
      settings: { backend: 'wasm', modelName: 'test-x2', force: false, fileConflictPolicy: 'overwrite' },
    });

    const runtime = {
      probeImage: async () => ({ width: 32, height: 32, channels: 3, format: 'PNG', srMarker: null }),
      processImage: async () => ({
        width: 64,
        height: 64,
        mimeType: 'image/png',
        filename: 'out.png',
        blob: new Blob([new Uint8Array([1, 2, 3])], { type: 'image/png' }),
      }),
      buildZipArchive: async () => new Blob([new Uint8Array([80, 75])], { type: 'application/zip' }),
    };

    const actions = createActions({ runtime, store, toast: () => {} });
    await actions.addFiles([
      makeFile('1.png'),
      makeFile('2.png'),
      makeFile('3.png'),
      makeFile('4.png'),
      makeFile('5.png'),
    ]);
    await delay(20);
    await actions.startProcessing();
    await delay(20);

    assert.equal(trackedIdb.stores.get('items_meta').size, 5);
    assert.equal(trackedIdb.stores.get('items_inputs').size, 5);
    assert.equal(trackedIdb.stores.get('items_outputs').size, 5);

    const assertRemovedFromAllStores = (id) => {
      assert.equal(trackedIdb.stores.get('items_meta').has(id), false);
      assert.equal(trackedIdb.stores.get('items_inputs').has(id), false);
      assert.equal(trackedIdb.stores.get('items_outputs').has(id), false);
    };

    // 1. removeItem(1)
    actions.removeItem(1);
    await delay(10);
    assertRemovedFromAllStores(1);

    // 2. downloadItem(2)
    actions.downloadItem(2);
    await delay(10);
    assertRemovedFromAllStores(2);

    // 3. downloadZip() removes remaining done items (3, 4, 5) from all stores
    await actions.downloadZip();
    await delay(10);
    assertRemovedFromAllStores(3);
    assertRemovedFromAllStores(4);
    assertRemovedFromAllStores(5);

    // Re-add and process two items to test saveToFolder and clearQueue
    await actions.addFiles([makeFile('6.png'), makeFile('7.png')]);
    await delay(20);
    await actions.startProcessing();
    await delay(20);
    assert.equal(trackedIdb.stores.get('items_meta').size, 2);
    assert.equal(trackedIdb.stores.get('items_inputs').size, 2);
    assert.equal(trackedIdb.stores.get('items_outputs').size, 2);

    // 4. saveToFolder()
    const saved = await actions.saveToFolder();
    assert.equal(saved, true);
    await delay(10);
    assert.equal(trackedIdb.stores.get('items_meta').size, 0);
    assert.equal(trackedIdb.stores.get('items_inputs').size, 0);
    assert.equal(trackedIdb.stores.get('items_outputs').size, 0);

    // 5. clearQueue()
    await actions.addFiles([makeFile('8.png')]);
    await delay(20);
    await actions.startProcessing();
    await delay(20);
    assert.equal(trackedIdb.stores.get('items_outputs').size, 1);

    actions.clearQueue();
    await delay(10);
    assert.equal(trackedIdb.stores.get('items_meta').size, 0);
    assert.equal(trackedIdb.stores.get('items_inputs').size, 0);
    assert.equal(trackedIdb.stores.get('items_outputs').size, 0);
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
