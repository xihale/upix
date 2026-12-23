import assert from 'node:assert/strict';
import test from 'node:test';
import { createActions } from '../src/actions.js';
import { createStore } from '../src/store.js';

function createDeferred() {
  let resolve;
  let reject;
  const promise = new Promise((res, rej) => {
    resolve = res;
    reject = rej;
  });
  return { promise, resolve, reject };
}

function installFakeRaf(t) {
  const origRaf = globalThis.requestAnimationFrame;
  const origCancel = globalThis.cancelAnimationFrame;
  let nextId = 1;
  const queue = new Map();
  const cancelledIds = [];

  globalThis.requestAnimationFrame = (cb) => {
    const id = nextId++;
    queue.set(id, cb);
    return id;
  };
  globalThis.cancelAnimationFrame = (id) => {
    cancelledIds.push(id);
    queue.delete(id);
  };

  t.after(() => {
    globalThis.requestAnimationFrame = origRaf;
    globalThis.cancelAnimationFrame = origCancel;
  });

  return {
    pendingCount: () => queue.size,
    cancelledIds: () => [...cancelledIds],
    flushFrame() {
      const entries = [...queue.entries()];
      queue.clear();
      for (const [, cb] of entries) cb(0);
    },
  };
}

function makeHarness(downloadImpl, models = [{ name: 'test-model', sizeBytes: 1000, installed: false }]) {
  const store = createStore({
    tab: 'workbench',
    locale: 'en',
    mirrorBaseUrl: '',
    settings: { modelName: models[0]?.name ?? '' },
    models,
    modelsLoading: false,
    downloads: {},
    queue: [],
    activeId: null,
    running: false,
    progress: null,
    bootError: '',
    bootErrorDetail: '',
    bootRetrying: false,
    lab: { webnn: {}, bench: null },
  });
  const toasts = [];
  let disposed = false;
  const runtime = {
    downloadModel: downloadImpl,
    listModels: async () => ({ models, storageUsedBytes: 0 }),
    dispose: () => { disposed = true; },
  };
  const actions = createActions({
    runtime,
    store,
    toast: (msg, kind) => toasts.push({ msg, kind }),
  });
  return { store, actions, toasts, isDisposed: () => disposed };
}

test('downloadModel coalesces burst onProgress callbacks to one store write per animation frame', async (t) => {
  const raf = installFakeRaf(t);
  const gate1 = createDeferred();
  const gate2 = createDeferred();
  let emit = null;

  const { store, actions } = makeHarness(async (_name, { onProgress }) => {
    emit = onProgress;
    for (let i = 1; i <= 50; i += 1) {
      onProgress({ loaded: i * 10, total: 1000, phase: 'download' });
    }
    await gate1.promise;
    for (let i = 51; i <= 80; i += 1) {
      onProgress({ loaded: i * 10, total: 1000, phase: 'download' });
    }
    await gate2.promise;
  });

  const writes = [];
  store.subscribe(['downloads'], (next, prev) => {
    if (next !== prev) writes.push(next.downloads['test-model']);
  });

  const dlPromise = actions.downloadModel('test-model');
  assert.equal(typeof emit, 'function');
  // Only the initial { loaded: 0, total: 1000, phase: 'download' } write should have occurred.
  assert.equal(writes.length, 1);
  assert.deepEqual(writes[0], { loaded: 0, total: 1000, phase: 'download' });
  assert.equal(raf.pendingCount(), 1);

  raf.flushFrame();
  assert.equal(writes.length, 2);
  assert.deepEqual(writes[1], { loaded: 500, total: 1000, phase: 'download' });
  assert.equal(raf.pendingCount(), 0);

  gate1.resolve();
  await Promise.resolve();
  assert.equal(writes.length, 2);
  assert.equal(raf.pendingCount(), 1);

  raf.flushFrame();
  assert.equal(writes.length, 3);
  assert.deepEqual(writes[2], { loaded: 800, total: 1000, phase: 'download' });

  gate2.resolve();
  const ok = await dlPromise;
  assert.equal(ok, true);
  assert.equal(store.get().downloads['test-model'], undefined);
});

test('downloadModel flushes immediately on phase change and cancels queued frame', async (t) => {
  const raf = installFakeRaf(t);
  const gate = createDeferred();
  let emit = null;

  const { store, actions } = makeHarness(async (_name, { onProgress }) => {
    emit = onProgress;
    onProgress({ loaded: 250, total: 1000, phase: 'download' });
    onProgress({ loaded: 500, total: 1000, phase: 'download' });
    await gate.promise;
  });

  const writes = [];
  store.subscribe(['downloads'], (next, prev) => {
    if (next !== prev) writes.push(next.downloads['test-model']);
  });

  const dlPromise = actions.downloadModel('test-model');
  assert.equal(writes.length, 1);
  assert.equal(raf.pendingCount(), 1);

  // Transition from download -> verify before the queued frame fires.
  emit({ loaded: 1000, total: 1000, phase: 'verify' });
  assert.equal(raf.pendingCount(), 0);
  assert.equal(raf.cancelledIds().length, 1);
  assert.equal(writes.length, 2);
  assert.deepEqual(writes[1], { loaded: 1000, total: 1000, phase: 'verify' });

  // Subsequent ticks in the same 'verify' phase coalesce again.
  emit({ loaded: 1000, total: 1000, phase: 'verify' });
  assert.equal(raf.pendingCount(), 1);
  assert.equal(writes.length, 2);

  gate.resolve();
  const ok = await dlPromise;
  assert.equal(ok, true);
  assert.equal(raf.pendingCount(), 0);
  assert.equal(store.get().downloads['test-model'], undefined);
});

test('downloadModel cancels pending frame on completion so stale ticks cannot overwrite final state', async (t) => {
  const raf = installFakeRaf(t);
  const gate = createDeferred();

  const { store, actions } = makeHarness(async (_name, { onProgress }) => {
    onProgress({ loaded: 900, total: 1000, phase: 'download' });
    await gate.promise;
  });

  const dlPromise = actions.downloadModel('test-model');
  assert.equal(raf.pendingCount(), 1);

  gate.resolve();
  const ok = await dlPromise;
  assert.equal(ok, true);
  assert.equal(raf.pendingCount(), 0);
  assert.equal(raf.cancelledIds().length, 1);
  assert.equal(store.get().downloads['test-model'], undefined);

  raf.flushFrame();
  assert.equal(store.get().downloads['test-model'], undefined);
});

test('downloadModel cancels pending frame on abort and clears download entry', async (t) => {
  const raf = installFakeRaf(t);
  const gate = createDeferred();

  const { store, actions } = makeHarness(async (_name, { signal, onProgress }) => {
    onProgress({ loaded: 300, total: 1000, phase: 'download' });
    signal.addEventListener('abort', () => {
      const err = new Error('Aborted');
      err.name = 'AbortError';
      gate.reject(err);
    });
    await gate.promise;
  });

  const dlPromise = actions.downloadModel('test-model');
  assert.equal(raf.pendingCount(), 1);

  actions.cancelDownload('test-model');
  const ok = await dlPromise;
  assert.equal(ok, false);
  assert.equal(raf.pendingCount(), 0);
  assert.equal(raf.cancelledIds().length, 1);
  assert.equal(store.get().downloads['test-model'], undefined);
});

test('downloadModel cancels pending frame on error and preserves error state', async (t) => {
  const raf = installFakeRaf(t);
  const gate = createDeferred();

  const { store, actions, toasts } = makeHarness(async (_name, { onProgress }) => {
    onProgress({ loaded: 400, total: 1000, phase: 'download' });
    await gate.promise;
  });

  const dlPromise = actions.downloadModel('test-model');
  assert.equal(raf.pendingCount(), 1);

  gate.reject(new Error('network reset'));
  const ok = await dlPromise;
  assert.equal(ok, false);
  assert.equal(raf.pendingCount(), 0);
  assert.equal(raf.cancelledIds().length, 1);
  assert.deepEqual(store.get().downloads['test-model'], { error: 'network reset' });
  assert.equal(toasts.length, 1);
});

test('dispose cancels all pending download progress frames', async (t) => {
  const raf = installFakeRaf(t);
  const gates = new Map();

  const { actions, isDisposed } = makeHarness(
    async (name, { signal, onProgress }) => {
      const gate = createDeferred();
      gates.set(name, gate);
      onProgress({ loaded: 120, total: 1000, phase: 'download' });
      signal.addEventListener('abort', () => {
        const err = new Error('Aborted');
        err.name = 'AbortError';
        gate.reject(err);
      });
      await gate.promise;
    },
    [
      { name: 'model-a', sizeBytes: 1000, installed: false },
      { name: 'model-b', sizeBytes: 2000, installed: false },
    ],
  );

  const p1 = actions.downloadModel('model-a');
  const p2 = actions.downloadModel('model-b');
  assert.equal(raf.pendingCount(), 2);

  actions.dispose();
  assert.equal(isDisposed(), true);
  assert.equal(raf.pendingCount(), 0);
  assert.equal(raf.cancelledIds().length, 2);

  const [r1, r2] = await Promise.all([p1, p2]);
  assert.equal(r1, false);
  assert.equal(r2, false);
});

test('downloadModel falls back to immediate writes when requestAnimationFrame is unavailable', async (t) => {
  const origRaf = globalThis.requestAnimationFrame;
  const origCancel = globalThis.cancelAnimationFrame;
  globalThis.requestAnimationFrame = undefined;
  globalThis.cancelAnimationFrame = undefined;
  t.after(() => {
    globalThis.requestAnimationFrame = origRaf;
    globalThis.cancelAnimationFrame = origCancel;
  });

  const { store, actions } = makeHarness(async (_name, { onProgress }) => {
    onProgress({ loaded: 250, total: 1000, phase: 'download' });
    onProgress({ loaded: 1000, total: 1000, phase: 'verify' });
  });

  const writes = [];
  store.subscribe(['downloads'], (next, prev) => {
    if (next !== prev) writes.push(next.downloads['test-model']);
  });

  const ok = await actions.downloadModel('test-model');
  assert.equal(ok, true);
  assert.deepEqual(writes[0], { loaded: 0, total: 1000, phase: 'download' });
  assert.deepEqual(writes[1], { loaded: 250, total: 1000, phase: 'download' });
  assert.deepEqual(writes[2], { loaded: 1000, total: 1000, phase: 'verify' });
  assert.equal(store.get().downloads['test-model'], undefined);
});
