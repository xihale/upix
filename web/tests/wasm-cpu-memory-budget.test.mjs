import test from 'node:test';
import assert from 'node:assert/strict';

import {
  DEFAULT_WASM_MEMORY_BUDGET_BYTES,
  defaultThreadCount,
  estimateWorkerMemoryBytes,
  memoryBudgetedThreadCount,
  resolveWasmMemoryBudgetBytes,
} from '../src/runtime/backends/probe.js';
import { WasmCpuBackend } from '../src/runtime/backends/wasm-cpu.js';

const MB = 1024 * 1024;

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

test('WasmCpuBackend.prepareModel stages worker .bin clones sequentially (max 1 in flight)', async () => {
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

  const rawBytes = new Uint8Array(64);
  rawBytes.fill(7);
  const trackedBinBytes = new Proxy(rawBytes, {
    get(target, prop) {
      if (prop === 'slice') {
        return (...args) => {
          clonesCreated += 1;
          return target.slice(...args);
        };
      }
      const val = Reflect.get(target, prop, target);
      return typeof val === 'function' ? val.bind(target) : val;
    },
  });

  const payload = {
    name: 'TestModel-x2',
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
