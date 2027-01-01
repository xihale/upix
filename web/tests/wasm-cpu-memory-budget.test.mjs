import test from 'node:test';
import assert from 'node:assert/strict';

import {
  DEFAULT_WASM_MEMORY_BUDGET_BYTES,
  defaultThreadCount,
  estimateWorkerMemoryBytes,
  memoryBudgetedThreadCount,
  resolveWasmMemoryBudgetBytes,
} from '../src/runtime/backends/probe.js';
import {
  WasmCpuBackend,
  resolveModelLoadConcurrency,
} from '../src/runtime/backends/wasm-cpu.js';

const MB = 1024 * 1024;

function createSizedBinBytes(sizeBytes, onSlice = () => {}) {
  const rawBytes = new Uint8Array(64);
  rawBytes.fill(7);
  return new Proxy(rawBytes, {
    get(target, prop) {
      if (prop === 'byteLength' || prop === 'length') {
        return sizeBytes;
      }
      if (prop === 'slice') {
        return (...args) => {
          onSlice();
          return target.slice(...args);
        };
      }
      const val = Reflect.get(target, prop, target);
      return typeof val === 'function' ? val.bind(target) : val;
    },
  });
}

function withPatchedNavigator(navValue, fn) {
  const origNav = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: navValue,
  });
  return Promise.resolve()
    .then(fn)
    .finally(() => {
      if (origNav) {
        Object.defineProperty(globalThis, 'navigator', origNav);
      } else {
        delete globalThis.navigator;
      }
    });
}

test('memoryBudgetedThreadCount caps 32 MB and 64 MB models within budget on 12-core and 16-core devices', () => {
  for (const hardwareConcurrency of [12, 16]) {
    for (const deviceMemory of [undefined, 8]) {
      const budget = resolveWasmMemoryBudgetBytes(deviceMemory);
      assert.equal(budget, DEFAULT_WASM_MEMORY_BUDGET_BYTES);

      const workers32 = memoryBudgetedThreadCount({
        modelBytes: 32 * MB,
        hardwareConcurrency,
        deviceMemory,
      });
      assert.ok(workers32 >= 1 && workers32 < 12, `expected 32 MB cap < 12, got ${workers32}`);
      assert.ok(
        workers32 * estimateWorkerMemoryBytes(32 * MB) <= budget,
        `32 MB workers (${workers32}) exceeded budget (${budget})`,
      );

      const workers64 = memoryBudgetedThreadCount({
        modelBytes: 64 * MB,
        hardwareConcurrency,
        deviceMemory,
      });
      assert.ok(workers64 >= 1 && workers64 <= workers32, `expected 64 MB cap <= 32 MB cap, got ${workers64}`);
      assert.ok(
        workers64 * estimateWorkerMemoryBytes(64 * MB) <= budget,
        `64 MB workers (${workers64}) exceeded budget (${budget})`,
      );

      // Small models retain high parallelism on high-core machines.
      const workersSmall = memoryBudgetedThreadCount({
        modelBytes: 2 * MB,
        hardwareConcurrency,
        deviceMemory,
      });
      assert.equal(workersSmall, 12);
    }
  }
});

test('memoryBudgetedThreadCount scales down on lower deviceMemory and preserves no-model fallback', () => {
  const workers8Gb = memoryBudgetedThreadCount({
    modelBytes: 32 * MB,
    hardwareConcurrency: 12,
    deviceMemory: 8,
  });
  const workers4Gb = memoryBudgetedThreadCount({
    modelBytes: 32 * MB,
    hardwareConcurrency: 12,
    deviceMemory: 4,
  });
  assert.ok(workers4Gb < workers8Gb, `expected 4 GB (${workers4Gb}) < 8 GB (${workers8Gb})`);
  assert.ok(
    workers4Gb * estimateWorkerMemoryBytes(32 * MB) <= resolveWasmMemoryBudgetBytes(4),
  );

  // Huge models still get at least 1 worker.
  assert.equal(
    memoryBudgetedThreadCount({ modelBytes: 512 * MB, hardwareConcurrency: 16, deviceMemory: 4 }),
    1,
  );

  // Omitting modelBytes falls back to hardware cap (<= 12).
  assert.equal(defaultThreadCount({ hardwareConcurrency: 16 }), 12);
  assert.equal(defaultThreadCount({ hardwareConcurrency: 4 }), 4);
});

test('WasmCpuBackend.prepareModel stages large model (32 MB, 64 MB) .bin clones sequentially (max 1 in flight)', async () => {
  await withPatchedNavigator({ hardwareConcurrency: 12, deviceMemory: 8 }, async () => {
    for (const modelSizeBytes of [32 * MB, 64 * MB]) {
      const backend = new WasmCpuBackend({ module: {} });
      backend.workersSupported = true;

      let inFlight = 0;
      let maxInFlight = 0;
      let clonesCreated = 0;
      let loadsCompleted = 0;
      const loadOrder = [];

      const createMockSlot = (id) => ({
        loadedModelName: '',
        terminate() {},
        request(msg, transfer = []) {
          assert.equal(msg.type, 'load_model');
          assert.equal(transfer.length, 1);
          assert.equal(transfer[0], msg.binBuffer);
          inFlight += 1;
          maxInFlight = Math.max(maxInFlight, inFlight);
          // At most 1 clone may be created ahead of completed loads.
          assert.ok(
            clonesCreated <= loadsCompleted + 1,
            `expected staged cloning: clonesCreated=${clonesCreated}, loadsCompleted=${loadsCompleted}`,
          );
          loadOrder.push(`start:${id}`);
          return new Promise((resolve) => {
            globalThis.setTimeout(() => {
              inFlight -= 1;
              loadsCompleted += 1;
              loadOrder.push(`done:${id}`);
              resolve({ type: 'model_loaded', scale: 2 });
            }, 5);
          });
        },
      });

      backend.slots = [createMockSlot(0), createMockSlot(1), createMockSlot(2), createMockSlot(3)];
      backend.ensurePool = async () => {};

      const trackedBinBytes = createSizedBinBytes(modelSizeBytes, () => {
        clonesCreated += 1;
      });

      const payload = {
        name: `LargeModel-${modelSizeBytes}`,
        paramText: '7767517\n1 1\nInput data 0 1 data\n',
        binBytes: trackedBinBytes,
      };

      const activeSlots = await backend.prepareModel(payload, 4);
      assert.equal(activeSlots.length, 4);
      assert.equal(maxInFlight, 1);
      assert.equal(clonesCreated, 4);
      assert.deepEqual(loadOrder, [
        'start:0', 'done:0',
        'start:1', 'done:1',
        'start:2', 'done:2',
        'start:3', 'done:3',
      ]);

      // Second prepareModel with same model skips cloning completely.
      await backend.prepareModel(payload, 4);
      assert.equal(clonesCreated, 4);
    }
  });
});

test('WasmCpuBackend.prepareModel loads small models concurrently within staging memory budget', async () => {
  await withPatchedNavigator({ hardwareConcurrency: 12, deviceMemory: 8 }, async () => {
    assert.equal(resolveModelLoadConcurrency(32 * MB, { deviceMemory: 8 }), 1);
    assert.equal(resolveModelLoadConcurrency(64 * MB, { deviceMemory: 8 }), 1);
    assert.ok(resolveModelLoadConcurrency(2 * MB, { deviceMemory: 8 }) > 1);
    assert.equal(resolveModelLoadConcurrency(4 * MB, { deviceMemory: 8 }), 8);
    assert.ok(
      resolveModelLoadConcurrency(2 * MB, { deviceMemory: 4 })
      < resolveModelLoadConcurrency(2 * MB, { deviceMemory: 8 }),
    );

    const budget = resolveWasmMemoryBudgetBytes(8);
    const stagingCap = Math.floor(budget / 16);

    for (const modelSizeBytes of [2 * MB, 4 * MB]) {
      const backend = new WasmCpuBackend({ module: {} });
      backend.workersSupported = true;

      let inFlight = 0;
      let maxInFlight = 0;
      let clonesCreated = 0;

      const createMockSlot = () => ({
        loadedModelName: '',
        terminate() {},
        request(msg, transfer = []) {
          assert.equal(msg.type, 'load_model');
          assert.equal(transfer.length, 1);
          assert.equal(transfer[0], msg.binBuffer);
          inFlight += 1;
          maxInFlight = Math.max(maxInFlight, inFlight);
          return new Promise((resolve) => {
            globalThis.setTimeout(() => {
              inFlight -= 1;
              resolve({ type: 'model_loaded', scale: 2 });
            }, 15);
          });
        },
      });

      backend.slots = Array.from({ length: 12 }, createMockSlot);
      backend.ensurePool = async () => {};

      const payload = {
        name: `SmallModel-${modelSizeBytes}`,
        paramText: '7767517\n1 1\nInput data 0 1 data\n',
        binBytes: createSizedBinBytes(modelSizeBytes, () => {
          clonesCreated += 1;
        }),
      };

      const expectedConcurrency = Math.min(12, resolveModelLoadConcurrency(modelSizeBytes));
      const activeSlots = await backend.prepareModel(payload, 12);
      assert.equal(activeSlots.length, 12);
      assert.equal(clonesCreated, 12);
      assert.ok(maxInFlight > 1, `expected parallel loads for ${modelSizeBytes} B, got maxInFlight=${maxInFlight}`);
      assert.ok(
        maxInFlight <= expectedConcurrency,
        `expected maxInFlight (${maxInFlight}) <= concurrency cap (${expectedConcurrency})`,
      );
      assert.ok(
        maxInFlight * modelSizeBytes <= stagingCap,
        `staging memory ${maxInFlight * modelSizeBytes} exceeded staging cap ${stagingCap}`,
      );

      // Repeat prepareModel with same model skips cloning.
      await backend.prepareModel(payload, 12);
      assert.equal(clonesCreated, 12);
    }
  });
});

test('WasmCpuBackend trims surplus workers before loading new weights when thread budget drops', async () => {
  await withPatchedNavigator({ hardwareConcurrency: 12, deviceMemory: 8 }, async () => {
    const backend = new WasmCpuBackend({ module: {} });
    backend.workersSupported = true;

    const events = [];
    const makeSlot = (id) => ({
      id,
      loadedModelName: 'SmallModel-2MB',
      terminated: 0,
      terminate() {
        this.terminated += 1;
        events.push(`terminate:${id}`);
      },
      async request(msg) {
        if (msg.type === 'load_model') {
          events.push(`load:${id}:${msg.modelName}`);
          return { type: 'model_loaded', scale: 2 };
        }
        return { type: 'ready' };
      },
    });

    const initialSlots = Array.from({ length: 12 }, (_, i) => makeSlot(i));
    backend.slots = [...initialSlots];

    // Switch from 2 MiB model (12 workers) to 64 MiB model (3 auto workers).
    const payload64 = {
      name: 'LargeModel-64MB',
      paramText: '',
      binBytes: createSizedBinBytes(64 * MB),
    };
    const expected64 = defaultThreadCount(64 * MB);
    assert.equal(expected64, 3);

    const activeSlots = await backend.prepareModel(payload64);
    assert.equal(activeSlots.length, 3);
    assert.equal(backend.slots.length, 3);
    assert.ok(
      backend.slots.length * estimateWorkerMemoryBytes(64 * MB) <= resolveWasmMemoryBudgetBytes(8),
      'retained WASM worker memory exceeded budget after switching to 64 MB model',
    );

    // Slots 0..2 stayed alive; surplus slots 3..11 terminated immediately.
    assert.ok(initialSlots.slice(0, 3).every((s) => s.terminated === 0));
    assert.ok(initialSlots.slice(3).every((s) => s.terminated === 1));

    // All 9 surplus terminations must occur BEFORE any new weight load starts.
    const firstLoadIdx = events.findIndex((e) => e.startsWith('load:'));
    const lastTerminateIdx = events.findLastIndex((e) => e.startsWith('terminate:'));
    assert.equal(firstLoadIdx, 9);
    assert.equal(lastTerminateIdx, 8);

    // Direct ensurePool call with smaller target also trims surplus workers.
    await backend.ensurePool(1);
    assert.equal(backend.slots.length, 1);
    assert.equal(initialSlots[0].terminated, 0);
    assert.equal(initialSlots[1].terminated, 1);
    assert.equal(initialSlots[2].terminated, 1);
  });
});

test('WasmCpuBackend.runTiles preserves warm worker pool on single-tile runs and trims on model budget drops', async () => {
  await withPatchedNavigator({ hardwareConcurrency: 12, deviceMemory: 8 }, async () => {
    const backend = new WasmCpuBackend({ module: {} });
    backend.workersSupported = true;

    let totalLoadCalls = 0;
    const makeSlot = (id) => ({
      id,
      loadedModelName: '',
      terminated: 0,
      inferCalls: 0,
      terminate() {
        this.terminated += 1;
      },
      async request(msg) {
        if (msg.type === 'load_model') {
          totalLoadCalls += 1;
          return { type: 'model_loaded', scale: 2 };
        }
        if (msg.type === 'infer_tile') {
          this.inferCalls += 1;
          const out = new Float32Array(msg.width * msg.scale * msg.height * msg.scale * msg.channels);
          return { type: 'tile_done', outBuffer: out.buffer, elapsedMs: 1 };
        }
        return { type: 'ready' };
      },
    });

    // Pre-warm 12 slots (as if ensurePool(12) ran for a 12-tile image).
    const warmSlots = Array.from({ length: 12 }, (_, i) => makeSlot(i));
    backend.slots = [...warmSlots];

    const smallPayload = {
      name: 'SmallModel-2MB',
      paramText: '',
      binBytes: createSizedBinBytes(2 * MB),
    };
    const twelveRegions = Array.from({ length: 12 }, (_, i) => ({ x: i, y: 0, width: 2, height: 2 }));
    const singleRegion = [{ x: 0, y: 0, width: 2, height: 2 }];

    // 1) 12-tile image with 2 MiB model uses all 12 warm workers.
    const multiRes = await backend.runTiles({
      modelPayload: smallPayload,
      regions: twelveRegions,
      extractTile: () => new Float32Array(2 * 2 * 3),
      channels: 3,
      scale: 2,
      threads: 'auto',
      onTileDone: () => {},
    });
    assert.equal(backend.slots.length, 12);
    assert.equal(totalLoadCalls, 12);
    assert.ok(multiRes.deviceName.includes('12 Workers'));

    // 2) Subsequent 1-tile image with same 2 MiB model runs on 1 worker without destroying the 12-worker pool.
    for (const s of warmSlots) s.inferCalls = 0;
    const singleRes = await backend.runTiles({
      modelPayload: smallPayload,
      regions: singleRegion,
      extractTile: () => new Float32Array(2 * 2 * 3),
      channels: 3,
      scale: 2,
      threads: 'auto',
      onTileDone: () => {},
    });
    assert.equal(backend.slots.length, 12);
    assert.ok(warmSlots.every((s) => s.terminated === 0));
    assert.equal(warmSlots[0].inferCalls, 1);
    assert.ok(warmSlots.slice(1).every((s) => s.inferCalls === 0));
    assert.equal(totalLoadCalls, 12);
    assert.ok(singleRes.deviceName.includes('1 Worker'));

    // 3) Next 12-tile image reuses all 12 warm workers with zero respawns or reloads.
    await backend.runTiles({
      modelPayload: smallPayload,
      regions: twelveRegions,
      extractTile: () => new Float32Array(2 * 2 * 3),
      channels: 3,
      scale: 2,
      threads: 'auto',
      onTileDone: () => {},
    });
    assert.equal(backend.slots.length, 12);
    assert.equal(totalLoadCalls, 12);
    assert.ok(warmSlots.every((s) => s.terminated === 0));

    // 4) Switching to a 64 MiB model trims the pool from 12 to 3 even on a 1-tile image.
    const bigPayload = {
      name: 'BigModel-64MB',
      paramText: '',
      binBytes: createSizedBinBytes(64 * MB),
    };
    await backend.runTiles({
      modelPayload: bigPayload,
      regions: singleRegion,
      extractTile: () => new Float32Array(2 * 2 * 3),
      channels: 3,
      scale: 2,
      threads: 'auto',
      onTileDone: () => {},
    });
    assert.equal(backend.slots.length, 3);
    assert.ok(warmSlots.slice(0, 3).every((s) => s.terminated === 0));
    assert.ok(warmSlots.slice(3).every((s) => s.terminated === 1));
  });
});

test('WasmCpuBackend.prepareModel stops pending clones and rejects cleanly on terminateAll() or AbortSignal', async () => {
  await withPatchedNavigator({ hardwareConcurrency: 12, deviceMemory: 8 }, async () => {
    // Case 1: terminateAll() called mid-load on a serialized 64 MiB model.
    {
      const backend = new WasmCpuBackend({ module: {} });
      backend.workersSupported = true;
      let clonesCreated = 0;

      const createSlot = () => {
        let rejectPending = null;
        return {
          loadedModelName: '',
          terminate() {
            if (rejectPending) {
              const fn = rejectPending;
              rejectPending = null;
              fn(new globalThis.DOMException('Cancelled', 'AbortError'));
            }
          },
          request() {
            return new Promise((_resolve, reject) => {
              rejectPending = reject;
              if (clonesCreated === 1) {
                globalThis.queueMicrotask(() => backend.terminateAll());
              }
            });
          },
        };
      };

      backend.slots = [createSlot(), createSlot(), createSlot()];
      backend.ensurePool = async () => {};

      const payload = {
        name: 'AbortModel-64MB',
        paramText: '',
        binBytes: createSizedBinBytes(64 * MB, () => {
          clonesCreated += 1;
        }),
      };

      await assert.rejects(
        () => backend.prepareModel(payload, 3),
        (err) => err?.name === 'AbortError',
      );
      assert.equal(clonesCreated, 1);
      assert.equal(backend.slots.length, 0);
    }

    // Case 2: AbortSignal aborts during runTiles -> prepareModel.
    {
      const backend = new WasmCpuBackend({ module: {} });
      backend.workersSupported = true;
      const controller = new globalThis.AbortController();
      let clonesCreated = 0;

      const createSlot = () => {
        let rejectPending = null;
        return {
          loadedModelName: '',
          terminated: 0,
          terminate() {
            this.terminated += 1;
            if (rejectPending) {
              const fn = rejectPending;
              rejectPending = null;
              fn(new globalThis.DOMException('Cancelled', 'AbortError'));
            }
          },
          request() {
            return new Promise((_resolve, reject) => {
              rejectPending = reject;
              if (clonesCreated === 1) {
                globalThis.queueMicrotask(() => controller.abort());
              }
            });
          },
        };
      };

      const slots = [createSlot(), createSlot(), createSlot(), createSlot()];
      backend.slots = [...slots];
      backend.ensurePool = async () => {};

      const payload = {
        name: 'AbortSignalModel-64MB',
        paramText: '',
        binBytes: createSizedBinBytes(64 * MB, () => {
          clonesCreated += 1;
        }),
      };
      const regions = Array.from({ length: 4 }, (_, i) => ({ x: i, y: 0, width: 2, height: 2 }));

      await assert.rejects(
        () => backend.runTiles({
          modelPayload: payload,
          regions,
          extractTile: () => new Float32Array(2 * 2 * 3),
          channels: 3,
          scale: 2,
          threads: 4,
          signal: controller.signal,
          onTileDone: () => {},
        }),
        (err) => err?.name === 'AbortError',
      );
      assert.equal(clonesCreated, 1);
      assert.equal(backend.slots.length, 0);
      assert.ok(slots.every((s) => s.terminated === 1));
    }
  });
});

test('WasmCpuBackend runTiles and benchmarkTile use memory-budgeted auto threads and preserve explicit overrides', async () => {
  const origNav = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: { hardwareConcurrency: 16, deviceMemory: 8 },
  });

  try {
    const backend = new WasmCpuBackend({ module: {} });
    backend.workersSupported = true;

    const preparedCounts = [];
    const makeIdleSlot = () => ({
      loadedModelName: 'BigModel-x2',
      terminate() {},
      async request(msg) {
        if (msg.type === 'infer_tile') {
          const out = new Float32Array(msg.width * msg.scale * msg.height * msg.scale * msg.channels);
          return { type: 'tile_done', outBuffer: out.buffer, elapsedMs: 1 };
        }
        return { type: 'model_loaded', scale: 2 };
      },
    });
    backend.prepareModel = async (_payload, desiredThreads) => {
      preparedCounts.push(desiredThreads);
      return Array.from({ length: desiredThreads }, makeIdleSlot);
    };

    const bigPayload = {
      name: 'BigModel-x2',
      paramText: '',
      binBytes: { byteLength: 64 * MB },
    };
    const regions = Array.from({ length: 16 }, (_, i) => ({ x: i, y: 0, width: 2, height: 2 }));
    const expectedAuto64 = defaultThreadCount(64 * MB);
    assert.equal(expectedAuto64, 3);

    // 1) runTiles with auto threads (0 / undefined) uses memory-budgeted count.
    await backend.runTiles({
      modelPayload: bigPayload,
      regions,
      extractTile: () => new Float32Array(2 * 2 * 3),
      channels: 3,
      scale: 2,
      threads: 0,
      onTileDone: () => {},
    });
    assert.equal(preparedCounts.at(-1), expectedAuto64);

    // 2) runTiles with explicit user override (10) preserves override up to systemThreadMax (16).
    await backend.runTiles({
      modelPayload: bigPayload,
      regions,
      extractTile: () => new Float32Array(2 * 2 * 3),
      channels: 3,
      scale: 2,
      threads: 10,
      onTileDone: () => {},
    });
    assert.equal(preparedCounts.at(-1), 10);

    // 3) benchmarkTile with 'auto' uses memory-budgeted count.
    await backend.benchmarkTile({
      modelPayload: bigPayload,
      tileSize: 2,
      channels: 3,
      scale: 2,
      threads: 'auto',
    });
    assert.equal(preparedCounts.at(-1), expectedAuto64);

    // 4) benchmarkTile with explicit override (14) preserves override up to systemThreadMax (16).
    await backend.benchmarkTile({
      modelPayload: bigPayload,
      tileSize: 2,
      channels: 3,
      scale: 2,
      threads: 14,
    });
    assert.equal(preparedCounts.at(-1), 14);
  } finally {
    if (origNav) {
      Object.defineProperty(globalThis, 'navigator', origNav);
    } else {
      delete globalThis.navigator;
    }
  }
});
