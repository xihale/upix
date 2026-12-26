import assert from 'node:assert/strict';
import test from 'node:test';
import { setTimeout as delay } from 'node:timers/promises';

import {
  decodeInputImage,
  releaseSharedDecodeSurface,
} from '../src/runtime/image-io.js';
import { probeWebGpu, probeWebNn } from '../src/runtime/backends/probe.js';
import { WebGpuBackend } from '../src/runtime/backends/webgpu.js';
import {
  DEFAULT_WEBNN_GRAPH_CACHE_LIMIT,
  WebNnBackend,
} from '../src/runtime/backends/webnn.js';
import { WasmCpuBackend } from '../src/runtime/backends/wasm-cpu.js';
import { EncodeWorkerManager } from '../src/runtime/encode-worker.js';
import { WorkerRpcSlot } from '../src/runtime/worker-rpc-slot.js';
import { resizeImageU8 } from '../src/runtime/resize.js';
import {
  DEFAULT_HIDDEN_TIMEOUT_MS,
  DEFAULT_IDLE_TIMEOUT_MS,
  createUpixRuntime,
} from '../src/runtime/index.js';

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
      if (desc) {
        Object.defineProperty(globalThis, key, desc);
      } else {
        delete globalThis[key];
      }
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

function makeFakeParsedWebNnModel(name = 'test-model') {
  return {
    name,
    meta: {
      scale_factor: 1,
      input_channels: 3,
      prepadding: 0,
      input_align: 1,
      blob_count: 2,
      input_blob: 0,
      output_blob: 1,
      layers: [
        {
          bottoms: [0],
          tops: [1],
          op: { op: 'split' },
        },
      ],
    },
    weights: new Float32Array(0),
  };
}

function createMockWebNnEnv({ onReadTensor } = {}) {
  const destroyedTensors = [];
  const createdTensors = [];
  let tensorSeq = 0;

  class MockMLGraphBuilder {
    constructor(context) {
      this.context = context;
    }
    input(name, desc) {
      return { kind: 'input', name, desc };
    }
    constant(desc, data) {
      return { kind: 'constant', desc, data };
    }
    transpose(input, opts) {
      return { kind: 'transpose', input, opts };
    }
    conv2d(input, filter, opts) {
      return { kind: 'conv2d', input, filter, opts };
    }
    async build(outputs) {
      return { kind: 'graph', outputs };
    }
  }

  const createMockContext = () => {
    const ctx = {
      destroyed: false,
      destroy() {
        this.destroyed = true;
      },
      async createTensor(desc) {
        tensorSeq += 1;
        const tensor = {
          id: tensorSeq,
          desc,
          destroyed: false,
          destroy() {
            this.destroyed = true;
            destroyedTensors.push(this);
          },
        };
        createdTensors.push(tensor);
        return tensor;
      },
      writeTensor() {},
      dispatch() {},
      async readTensor(outTensor) {
        if (onReadTensor) {
          return onReadTensor(outTensor);
        }
        const total = (outTensor.desc?.shape || [1]).reduce((a, b) => a * b, 1);
        return new Float32Array(total).buffer;
      },
    };
    return ctx;
  };

  return {
    MockMLGraphBuilder,
    createMockContext,
    createdTensors,
    destroyedTensors,
  };
}

test('releaseSharedDecodeSurface zeroes canvas dimensions and allows lazy recreation', async () => {
  const createdCanvases = [];
  class FakeOffscreenCanvas {
    constructor(w, h) {
      this.width = w;
      this.height = h;
      createdCanvases.push(this);
    }
    getContext() {
      return {
        drawImage() {},
        getImageData: (_x, _y, w, h) => ({
          data: new Uint8ClampedArray(w * h * 4).fill(255),
        }),
      };
    }
  }

  const fakeBlob = new globalThis.Blob([new Uint8Array([0, 1, 2, 3])], { type: 'image/png' });
  const fakeWasm = { probeSrMarker: () => null };

  await withPatchedGlobals(
    {
      OffscreenCanvas: FakeOffscreenCanvas,
      createImageBitmap: async () => ({ width: 32, height: 24, close() {} }),
    },
    async () => {
      releaseSharedDecodeSurface();
      const first = await decodeInputImage(fakeBlob, fakeWasm, { metadataOnly: false });
      assert.equal(first.width, 32);
      assert.equal(first.height, 24);
      assert.equal(createdCanvases.length, 1);
      assert.equal(createdCanvases[0].width, 32);
      assert.equal(createdCanvases[0].height, 24);

      releaseSharedDecodeSurface();
      assert.equal(createdCanvases[0].width, 0);
      assert.equal(createdCanvases[0].height, 0);

      // Re-decoding transparently creates a new shared decode surface.
      const second = await decodeInputImage(fakeBlob, fakeWasm, { metadataOnly: false });
      assert.equal(second.width, 32);
      assert.equal(second.height, 24);
      assert.equal(createdCanvases.length, 2);
      assert.equal(createdCanvases[1].width, 32);
      releaseSharedDecodeSurface();
    },
  );
});

test('probeWebGpu defers high-performance adapter request when eager is false', async () => {
  const requests = [];
  const fakeNavigator = {
    gpu: {
      async requestAdapter(opts) {
        requests.push(opts);
        return {
          info: { vendor: 'nvidia', description: 'Mock RTX' },
          features: new Set(['shader-f16']),
          limits: { maxBufferSize: 1024, maxStorageBufferBindingSize: 512 },
        };
      },
    },
  };

  await withPatchedGlobals({ navigator: fakeNavigator }, async () => {
    const deferred = await probeWebGpu({ eager: false });
    assert.equal(requests.length, 0);
    assert.equal(deferred.available, true);
    assert.equal(deferred.probed, false);

    const eager = await probeWebGpu({ eager: true });
    assert.equal(requests.length, 1);
    assert.deepEqual(requests[0], { powerPreference: 'high-performance' });
    assert.equal(eager.available, true);
    assert.equal(eager.probed, true);
    assert.equal(eager.deviceName, 'Mock RTX');
    assert.equal(eager.features.fp16, true);
  });
});

test('probeWebGpu defaults deviceName to WebGPU GPU when adapter omits info', async () => {
  const fakeNavigator = {
    gpu: {
      async requestAdapter() {
        return {
          features: new Set(),
          limits: {},
        };
      },
    },
  };

  await withPatchedGlobals({ navigator: fakeNavigator }, async () => {
    const result = await probeWebGpu({ eager: true });
    assert.equal(result.available, true);
    assert.equal(result.probed, true);
    assert.equal(result.deviceName, 'WebGPU GPU');
    assert.equal(result.features.fp16, false);
  });
});

test('UpixRuntime defers GPU adapter probe on startup and falls back to wasm when no adapter exists', async () => {
  const requests = [];
  const fakeNavigator = {
    hardwareConcurrency: 4,
    gpu: {
      async requestAdapter(opts) {
        requests.push(opts);
        return null;
      },
    },
  };

  await withPatchedGlobals({ navigator: fakeNavigator }, async () => {
    const rt = createUpixRuntime();
    rt.wasm = {};
    rt.init = async () => rt;

    const startupCaps = await rt.getCapabilities();
    assert.equal(requests.length, 0);
    assert.equal(startupCaps.webgpu.available, true);
    assert.equal(startupCaps.webgpu.probed, false);

    // First job / auto-backend resolution upgrades the deferred probe and falls back cleanly.
    const resolved = await rt.resolveBackend('auto');
    assert.equal(requests.length, 1);
    assert.deepEqual(requests[0], { powerPreference: 'high-performance' });
    assert.equal(resolved, 'wasm');
    assert.equal(rt.cachedCapabilities.webgpu.available, false);
    assert.equal(rt.cachedCapabilities.webgpu.probed, true);

    rt.dispose();
  });
});

test('probeWebNn defers context creation when eager is false and probes devices when eager is true', async () => {
  const createCalls = [];
  const destroyed = [];
  class MockMLGraphBuilder {}

  const fakeNavigator = {
    ml: {
      async createContext(opts) {
        createCalls.push(opts);
        if (opts.deviceType === 'npu') {
          throw new Error('NPU device not available');
        }
        return {
          destroy() {
            destroyed.push(opts.deviceType);
          },
        };
      },
    },
  };

  await withPatchedGlobals({ navigator: {}, MLGraphBuilder: undefined }, async () => {
    const unavailable = await probeWebNn({ eager: false });
    assert.equal(unavailable.available, false);
    assert.equal(unavailable.probed, true);
    assert.deepEqual(unavailable.features.webnnDevices, { gpu: false, npu: false, cpu: false });
  });

  await withPatchedGlobals({ navigator: fakeNavigator, MLGraphBuilder: MockMLGraphBuilder }, async () => {
    const deferred = await probeWebNn({ eager: false });
    assert.equal(createCalls.length, 0);
    assert.equal(deferred.available, true);
    assert.equal(deferred.probed, false);
    assert.equal(deferred.deviceName, 'WebNN');
    assert.deepEqual(deferred.features.webnnDevices, { gpu: null, npu: null, cpu: null });

    const eager = await probeWebNn({ eager: true });
    assert.equal(createCalls.length, 3);
    assert.deepEqual(
      createCalls.map((c) => c.deviceType),
      ['gpu', 'npu', 'cpu'],
    );
    assert.equal(eager.available, true);
    assert.equal(eager.probed, true);
    assert.equal(eager.deviceName, 'WebNN (GPU / CPU)');
    assert.deepEqual(eager.features.webnnDevices, { gpu: true, npu: false, cpu: true });
    assert.deepEqual(destroyed.sort(), ['cpu', 'gpu']);
  });
});

test('UpixRuntime.getCapabilities defers WebGPU and WebNN on startup and upgrades on demand', async () => {
  const gpuRequests = [];
  const mlRequests = [];
  class MockMLGraphBuilder {}

  const fakeNavigator = {
    hardwareConcurrency: 4,
    gpu: {
      async requestAdapter(opts) {
        gpuRequests.push(opts);
        return {
          info: { vendor: 'nvidia', description: 'Mock GPU' },
          features: new Set(['shader-f16']),
          limits: { maxBufferSize: 1024, maxStorageBufferBindingSize: 512 },
        };
      },
    },
    ml: {
      async createContext(opts) {
        mlRequests.push(opts);
        if (opts.deviceType === 'npu') {
          throw new Error('No NPU');
        }
        return { destroy() {} };
      },
    },
  };

  await withPatchedGlobals({ navigator: fakeNavigator, MLGraphBuilder: MockMLGraphBuilder }, async () => {
    // 1. Default startup defers both WebGPU and WebNN; probeGpu: true upgrades both.
    const rt = createUpixRuntime();
    rt.wasm = {};
    rt.init = async () => rt;

    const lazyCaps = await rt.getCapabilities();
    assert.equal(gpuRequests.length, 0);
    assert.equal(mlRequests.length, 0);
    assert.equal(lazyCaps.webgpu.available, true);
    assert.equal(lazyCaps.webgpu.probed, false);
    assert.equal(lazyCaps.webnn.available, true);
    assert.equal(lazyCaps.webnn.probed, false);
    assert.deepEqual(lazyCaps.webnn.features.webnnDevices, { gpu: null, npu: null, cpu: null });

    const upgradedCaps = await rt.getCapabilities({ probeGpu: true });
    assert.equal(gpuRequests.length, 1);
    assert.equal(mlRequests.length, 3);
    assert.equal(upgradedCaps.webgpu.probed, true);
    assert.equal(upgradedCaps.webnn.probed, true);
    assert.deepEqual(upgradedCaps.webnn.features.webnnDevices, { gpu: true, npu: false, cpu: true });

    // Cached probed entries are reused without re-probing.
    await rt.getCapabilities({ probeGpu: true });
    assert.equal(gpuRequests.length, 1);
    assert.equal(mlRequests.length, 3);
    rt.dispose();

    // 2. Selective upgrade: probeGpu without probeWebNn leaves WebNN deferred until requested.
    const rtSelective = createUpixRuntime();
    rtSelective.wasm = {};
    rtSelective.init = async () => rtSelective;

    await rtSelective.getCapabilities();
    const gpuOnly = await rtSelective.getCapabilities({ probeGpu: true, probeWebNn: false });
    assert.equal(gpuRequests.length, 2);
    assert.equal(mlRequests.length, 3);
    assert.equal(gpuOnly.webgpu.probed, true);
    assert.equal(gpuOnly.webnn.probed, false);

    const nnUpgraded = await rtSelective.getCapabilities({ probeGpu: false, probeWebNn: true });
    assert.equal(gpuRequests.length, 2);
    assert.equal(mlRequests.length, 6);
    assert.equal(nnUpgraded.webnn.probed, true);
    rtSelective.dispose();
  });
});

test('UpixRuntime.processImage only probes WebNN for webnn and auto backends', async () => {
  const gpuRequests = [];
  const mlRequests = [];
  class MockMLGraphBuilder {}
  class FakeOffscreenCanvas {
    constructor(w, h) {
      this.width = w;
      this.height = h;
    }
    getContext() {
      return {
        drawImage() {},
        getImageData: (_x, _y, w, h) => ({
          data: new Uint8ClampedArray(w * h * 4).fill(255),
        }),
      };
    }
  }

  const fakeNavigator = {
    hardwareConcurrency: 4,
    gpu: {
      async requestAdapter(opts) {
        gpuRequests.push(opts);
        return {
          info: { vendor: 'nvidia', description: 'Mock GPU' },
          features: new Set(),
          limits: { maxBufferSize: 1024, maxStorageBufferBindingSize: 512 },
        };
      },
    },
    ml: {
      async createContext(opts) {
        mlRequests.push(opts);
        return { destroy() {} };
      },
    },
  };

  const fakeBlob = new globalThis.Blob(['urn:upix:sr:1'], { type: 'image/png' });
  const makeRuntime = () => {
    const rt = createUpixRuntime();
    rt.wasm = { probeSrMarker: () => ({ model: 'test-model', scale: 2 }) };
    rt.init = async () => rt;
    return rt;
  };

  await withPatchedGlobals(
    {
      navigator: fakeNavigator,
      MLGraphBuilder: MockMLGraphBuilder,
      OffscreenCanvas: FakeOffscreenCanvas,
      createImageBitmap: async () => ({ width: 8, height: 8, close() {} }),
    },
    async () => {
      // backend: 'wasm' probes neither WebGPU nor WebNN.
      const rtWasm = makeRuntime();
      const wasmRes = await rtWasm.processImage(fakeBlob, { backend: 'wasm', modelName: 'test-model' });
      assert.equal(wasmRes.skipped, true);
      assert.equal(wasmRes.backendUsed, 'wasm');
      assert.equal(gpuRequests.length, 0);
      assert.equal(mlRequests.length, 0);
      rtWasm.dispose();

      // backend: 'webgpu' probes WebGPU only, never WebNN.
      const rtGpu = makeRuntime();
      const gpuRes = await rtGpu.processImage(fakeBlob, { backend: 'webgpu', modelName: 'test-model' });
      assert.equal(gpuRes.skipped, true);
      assert.equal(gpuRes.backendUsed, 'webgpu');
      assert.equal(gpuRequests.length, 1);
      assert.equal(mlRequests.length, 0);
      rtGpu.dispose();

      // backend: 'webnn' probes WebNN only, never WebGPU.
      const rtNn = makeRuntime();
      const nnRes = await rtNn.processImage(fakeBlob, { backend: 'webnn', modelName: 'test-model' });
      assert.equal(nnRes.skipped, true);
      assert.equal(nnRes.backendUsed, 'webnn');
      assert.equal(gpuRequests.length, 1);
      assert.equal(mlRequests.length, 3);
      rtNn.dispose();

      // backend: 'auto' probes both WebGPU and WebNN.
      const rtAuto = makeRuntime();
      const autoRes = await rtAuto.processImage(fakeBlob, { backend: 'auto', modelName: 'test-model' });
      assert.equal(autoRes.skipped, true);
      assert.equal(gpuRequests.length, 2);
      assert.equal(mlRequests.length, 6);
      rtAuto.dispose();

      releaseSharedDecodeSurface();
    },
  );
});

test('UpixRuntime schedules idle and hidden teardown, cancels on activity/visible, and protects in-flight jobs', async () => {
  assert.equal(DEFAULT_IDLE_TIMEOUT_MS, 60_000);
  assert.equal(DEFAULT_HIDDEN_TIMEOUT_MS, 15_000);

  const rt = createUpixRuntime({ idleTimeoutMs: 60, hiddenTimeoutMs: 25 });
  const counts = { encode: 0, cpu: 0, gpu: 0, nn: 0 };
  rt.encodeWorker = { dispose() { counts.encode += 1; } };
  rt.cpuBackend = { dispose() { counts.cpu += 1; } };
  rt.webgpuBackend = { dispose() { counts.gpu += 1; } };
  rt.webnnBackend = { dispose() { counts.nn += 1; } };

  // 1. Back-to-back job within idle window cancels pending timer and keeps resources warm.
  await rt._runTracked(async () => {});
  await delay(25);
  await rt._runTracked(async () => {});
  assert.deepEqual(counts, { encode: 0, cpu: 0, gpu: 0, nn: 0 });

  // 2. Staying idle past idleTimeoutMs triggers releaseIdleResources().
  await delay(90);
  assert.deepEqual(counts, { encode: 1, cpu: 1, gpu: 1, nn: 1 });

  // 3. Hiding tab then becoming visible before hiddenTimeoutMs cancels teardown.
  await rt._runTracked(async () => {});
  rt.handleVisibilityChange(true);
  await delay(10);
  rt.handleVisibilityChange(false);
  await delay(40);
  assert.deepEqual(counts, { encode: 1, cpu: 1, gpu: 1, nn: 1 });

  // 4. Hiding tab and staying hidden triggers teardown after hiddenTimeoutMs.
  rt.handleVisibilityChange(true);
  await delay(50);
  assert.deepEqual(counts, { encode: 2, cpu: 2, gpu: 2, nn: 2 });

  // 5. Hiding tab during an active job does not disrupt the run; teardown runs only after completion.
  rt.handleVisibilityChange(false);
  let finishJob;
  const activeJob = rt._runTracked(() => new Promise((resolve) => { finishJob = resolve; }));
  rt.handleVisibilityChange(true);
  assert.equal(rt.releaseIdleResources(), false);
  await delay(50);
  assert.deepEqual(counts, { encode: 2, cpu: 2, gpu: 2, nn: 2 });

  finishJob();
  await activeJob;
  assert.deepEqual(counts, { encode: 2, cpu: 2, gpu: 2, nn: 2 });
  await delay(50);
  assert.deepEqual(counts, { encode: 3, cpu: 3, gpu: 3, nn: 3 });

  rt.dispose();
});

test('UpixRuntime re-arms remaining visible idle deadline after brief tab hide and enforces original budget', async () => {
  const rt = createUpixRuntime({ idleTimeoutMs: 80, hiddenTimeoutMs: 30 });
  const counts = { encode: 0, cpu: 0, gpu: 0, nn: 0 };
  rt.encodeWorker = { dispose() { counts.encode += 1; } };
  rt.cpuBackend = { dispose() { counts.cpu += 1; } };
  rt.webgpuBackend = { dispose() { counts.gpu += 1; } };
  rt.webnnBackend = { dispose() { counts.nn += 1; } };

  // Brief 10 ms hide cancels hidden teardown, keeps resources warm before idleTimeoutMs,
  // and still triggers releaseIdleResources() once the remaining visible deadline elapses.
  await rt._runTracked(async () => {});
  rt.handleVisibilityChange(true);
  await delay(10);
  rt.handleVisibilityChange(false);
  await delay(30);
  assert.deepEqual(counts, { encode: 0, cpu: 0, gpu: 0, nn: 0 });
  await delay(70);
  assert.deepEqual(counts, { encode: 1, cpu: 1, gpu: 1, nn: 1 });

  // Multiple short hide-and-show cycles without new jobs do not extend resource lifetime past idleTimeoutMs.
  await rt._runTracked(async () => {});
  for (let i = 0; i < 4; i += 1) {
    rt.handleVisibilityChange(true);
    await delay(10);
    rt.handleVisibilityChange(false);
    await delay(15);
  }
  await delay(25);
  assert.deepEqual(counts, { encode: 2, cpu: 2, gpu: 2, nn: 2 });

  rt.dispose();
});

test('UpixRuntime enforces exact idle deadline with injectable clock and avoids cold/duplicate teardowns', async () => {
  let now = 1_000;
  const rt = createUpixRuntime({
    idleTimeoutMs: 60_000,
    hiddenTimeoutMs: 15_000,
    now: () => now,
  });
  const counts = { encode: 0, cpu: 0, gpu: 0, nn: 0 };
  rt.encodeWorker = { dispose() { counts.encode += 1; } };
  rt.cpuBackend = { dispose() { counts.cpu += 1; } };
  rt.webgpuBackend = { dispose() { counts.gpu += 1; } };
  rt.webnnBackend = { dispose() { counts.nn += 1; } };

  const scheduled = [];
  const origSchedule = rt._scheduleIdleReap.bind(rt);
  rt._scheduleIdleReap = (delayMs) => {
    scheduled.push(delayMs);
    return origSchedule(delayMs);
  };

  // 1. Visibility changes before any job runs schedule no timers and do not dispose.
  rt.handleVisibilityChange(true);
  rt.handleVisibilityChange(false);
  assert.deepEqual(scheduled, []);
  assert.equal(rt._idleTimer, null);
  assert.deepEqual(counts, { encode: 0, cpu: 0, gpu: 0, nn: 0 });

  // 2. After a job finishes, repeated hide/show cycles count down against the original 60,000 ms budget.
  await rt._runTracked(async () => {});
  assert.deepEqual(scheduled, [60_000]);

  now += 10_000;
  rt.handleVisibilityChange(true);
  assert.deepEqual(scheduled, [60_000, 15_000]);

  now += 10_000;
  rt.handleVisibilityChange(false);
  assert.deepEqual(scheduled, [60_000, 15_000, 40_000]);

  now += 20_000;
  rt.handleVisibilityChange(true);
  assert.deepEqual(scheduled, [60_000, 15_000, 40_000, 15_000]);

  now += 15_000;
  rt.handleVisibilityChange(false);
  assert.deepEqual(scheduled, [60_000, 15_000, 40_000, 15_000, 5_000]);

  // 3. Hiding near the end of idleTimeoutMs uses the remaining visible delay (3,000 ms), not hiddenTimeoutMs (15,000 ms).
  now += 2_000;
  rt.handleVisibilityChange(true);
  assert.deepEqual(scheduled, [60_000, 15_000, 40_000, 15_000, 5_000, 3_000]);

  // 4. Returning after the visible deadline has already elapsed clamps remaining delay to 0.
  now += 10_000;
  rt.handleVisibilityChange(false);
  assert.deepEqual(scheduled, [60_000, 15_000, 40_000, 15_000, 5_000, 3_000, 0]);

  // Wait for the 0 ms timer to execute releaseIdleResources().
  await delay(15);
  assert.deepEqual(counts, { encode: 1, cpu: 1, gpu: 1, nn: 1 });
  assert.equal(rt._idleTimer, null);

  // 5. Visibility changes after releaseIdleResources() completes schedule no timers and do not dispose again.
  const scheduledAfterCold = scheduled.length;
  rt.handleVisibilityChange(true);
  rt.handleVisibilityChange(false);
  assert.equal(scheduled.length, scheduledAfterCold);
  assert.equal(rt._idleTimer, null);
  assert.deepEqual(counts, { encode: 1, cpu: 1, gpu: 1, nn: 1 });

  // 6. Active job running across hide -> show finishes undisturbed and arms visible idleTimeoutMs.
  let finishJob;
  const activeJob = rt._runTracked(() => new Promise((resolve) => { finishJob = resolve; }));
  now += 5_000;
  rt.handleVisibilityChange(true);
  now += 5_000;
  rt.handleVisibilityChange(false);
  assert.equal(scheduled.length, scheduledAfterCold);
  assert.equal(rt.releaseIdleResources(), false);
  assert.deepEqual(counts, { encode: 1, cpu: 1, gpu: 1, nn: 1 });

  finishJob();
  await activeJob;
  assert.equal(scheduled[scheduled.length - 1], 60_000);

  rt.dispose();
  assert.equal(rt._idleTimer, null);
  const scheduledAfterDispose = scheduled.length;
  rt.handleVisibilityChange(true);
  rt.handleVisibilityChange(false);
  assert.equal(scheduled.length, scheduledAfterDispose);
  assert.equal(rt._idleTimer, null);
});

test('WebGpuBackend disposes cleanly and re-initializes without stale device.lost clobbering', async () => {
  const devices = [];
  const fakeNavigator = {
    gpu: {
      async requestAdapter() {
        return {
          info: { vendor: 'amd', description: 'Mock GPU' },
          features: new Set(['shader-f16']),
          limits: { maxBufferSize: 1024, maxStorageBufferBindingSize: 512 },
          async requestDevice() {
            let resolveLost;
            const lost = new Promise((resolve) => { resolveLost = resolve; });
            const dev = {
              destroyed: false,
              features: new Set(['shader-f16']),
              limits: { maxBufferSize: 1024, maxStorageBufferBindingSize: 512 },
              lost,
              resolveLost,
              buffers: [],
              createBuffer() {
                const buf = { destroyed: false, destroy() { this.destroyed = true; } };
                dev.buffers.push(buf);
                return buf;
              },
              destroy() {
                this.destroyed = true;
              },
            };
            devices.push(dev);
            return dev;
          },
        };
      },
    },
  };

  await withPatchedGlobals(
    {
      navigator: fakeNavigator,
      GPUBufferUsage: { STORAGE: 1, COPY_DST: 2 },
    },
    async () => {
      const backend = new WebGpuBackend();
      await backend.init();
      backend.pipelines.set('dummy', { pipeline: {}, bgl: {} });
      assert.equal(devices.length, 1);

      backend.dispose();
      assert.equal(devices[0].destroyed, true);
      assert.equal(devices[0].buffers[0].destroyed, true);
      assert.equal(backend.device, null);
      assert.equal(backend.adapter, null);
      assert.equal(backend.pipelines.size, 0);

      // Re-initialize after idle teardown, then fire old device.lost: new device must remain intact.
      await backend.init();
      assert.equal(devices.length, 2);
      devices[0].resolveLost({ reason: 'destroyed' });
      await delay(5);
      assert.equal(backend.device, devices[1]);

      backend.dispose();
    },
  );
});

test('WasmCpuBackend disposes and lazily re-initializes fallback session', async () => {
  let loadCount = 0;
  let disposeCount = 0;
  const fakeHostBridge = {
    loadModel(name) {
      loadCount += 1;
      return {
        handle: loadCount,
        name,
        dispose() {
          disposeCount += 1;
        },
      };
    },
  };

  await withPatchedGlobals({ Worker: undefined }, async () => {
    const backend = new WasmCpuBackend(fakeHostBridge);
    const payload = { name: 'm1', paramText: '', binBytes: new Uint8Array(4) };
    await backend.prepareModel(payload, 1);
    assert.equal(loadCount, 1);
    assert.equal(backend.fallbackSession.name, 'm1');

    backend.dispose();
    assert.equal(disposeCount, 1);
    assert.equal(backend.fallbackSession, null);

    await backend.prepareModel(payload, 1);
    assert.equal(loadCount, 2);
    assert.equal(backend.fallbackSession.name, 'm1');
    backend.dispose();
  });
});

test('WasmCpuBackend.ensurePool initializes workers concurrently with Promise.all', async () => {
  const createdWorkers = [];
  const initDispatches = [];
  let completedInits = 0;
  const perWorkerDelayMs = 25;

  class MockWorker {
    constructor() {
      this.id = createdWorkers.length;
      this.terminated = 0;
      this.messages = [];
      createdWorkers.push(this);
    }
    postMessage(msg) {
      this.messages.push(msg);
      if (msg.type === 'init') {
        initDispatches.push({ workerId: this.id, completedBeforeDispatch: completedInits });
        globalThis.setTimeout(() => {
          if (this.terminated > 0) return;
          completedInits += 1;
          this.onmessage?.({ data: { type: 'ready', reqId: msg.reqId } });
        }, perWorkerDelayMs);
      }
    }
    terminate() {
      this.terminated += 1;
    }
  }

  await withPatchedGlobals({ Worker: MockWorker }, async () => {
    const backend = new WasmCpuBackend({ module: {} });
    const t0 = globalThis.performance.now();
    await backend.ensurePool(12);
    const elapsedMs = globalThis.performance.now() - t0;

    assert.equal(createdWorkers.length, 12);
    assert.equal(backend.slots.length, 12);
    assert.equal(backend.pendingSlots.size, 0);
    assert.equal(backend.workersSupported, true);
    // All 12 init requests must be dispatched before any worker finishes initializing.
    assert.equal(initDispatches.length, 12);
    assert.ok(initDispatches.every((d) => d.completedBeforeDispatch === 0));
    // Parallel wall-clock time (~25ms) should be far below sequential time (12 * 25ms = 300ms).
    assert.ok(elapsedMs < perWorkerDelayMs * 6, `expected parallel init < ${perWorkerDelayMs * 6}ms, got ${elapsedMs.toFixed(1)}ms`);

    // Calling ensurePool again at the same size is a no-op.
    await backend.ensurePool(12);
    assert.equal(createdWorkers.length, 12);

    backend.dispose();
    assert.equal(backend.slots.length, 0);
    assert.ok(createdWorkers.every((w) => w.terminated === 1));
  });
});

test('WasmCpuBackend.ensurePool grows an existing pool without recreating active slots', async () => {
  const createdWorkers = [];

  class MockWorker {
    constructor() {
      this.id = createdWorkers.length;
      this.terminated = 0;
      this.initCount = 0;
      createdWorkers.push(this);
    }
    postMessage(msg) {
      if (msg.type === 'init') {
        this.initCount += 1;
        globalThis.queueMicrotask(() => {
          if (this.terminated > 0) return;
          this.onmessage?.({ data: { type: 'ready', reqId: msg.reqId } });
        });
      }
    }
    terminate() {
      this.terminated += 1;
    }
  }

  await withPatchedGlobals({ Worker: MockWorker }, async () => {
    const backend = new WasmCpuBackend({ module: {} });
    await backend.ensurePool(1);
    assert.equal(backend.slots.length, 1);
    const firstSlot = backend.slots[0];
    firstSlot.loadedModelName = 'm1';

    await backend.ensurePool(4);
    assert.equal(createdWorkers.length, 4);
    assert.equal(backend.slots.length, 4);
    assert.equal(backend.slots[0], firstSlot);
    assert.equal(backend.slots[0].loadedModelName, 'm1');
    assert.equal(createdWorkers[0].initCount, 1);
    assert.ok(createdWorkers.slice(1).every((w) => w.initCount === 1));

    backend.dispose();
    assert.ok(createdWorkers.every((w) => w.terminated === 1));
  });
});

test('WasmCpuBackend.ensurePool terminates all workers and falls back on constructor or init failure', async () => {
  const payload = { name: 'm1', paramText: '', binBytes: new Uint8Array(4) };

  // Case 1: synchronous Worker constructor throw while growing from 1 to 4 workers.
  {
    const createdWorkers = [];
    let workerAttempts = 0;
    let fallbackLoads = 0;

    class ThrowOnThirdWorker {
      constructor() {
        workerAttempts += 1;
        if (workerAttempts === 3) {
          throw new Error('worker quota exceeded');
        }
        this.terminated = 0;
        createdWorkers.push(this);
      }
      postMessage(msg) {
        if (msg.type === 'init') {
          globalThis.queueMicrotask(() => {
            if (this.terminated > 0) return;
            this.onmessage?.({ data: { type: 'ready', reqId: msg.reqId } });
          });
        }
      }
      terminate() {
        this.terminated += 1;
      }
    }

    const fakeHostBridge = {
      module: {},
      loadModel(name) {
        fallbackLoads += 1;
        return { handle: fallbackLoads, name, dispose() {} };
      },
    };

    await withPatchedGlobals({ Worker: ThrowOnThirdWorker }, async () => {
      const backend = new WasmCpuBackend(fakeHostBridge);
      await backend.ensurePool(1);
      assert.equal(backend.slots.length, 1);

      const activeSlots = await backend.prepareModel(payload, 4);
      assert.deepEqual(activeSlots, []);
      assert.equal(backend.workersSupported, false);
      assert.equal(backend.slots.length, 0);
      assert.equal(backend.pendingSlots.size, 0);
      // Both the pre-existing slot and the 1 newly created pending slot must be terminated.
      assert.equal(createdWorkers.length, 2);
      assert.ok(createdWorkers.every((w) => w.terminated === 1));
      assert.equal(fallbackLoads, 1);
      assert.equal(backend.fallbackSession.name, 'm1');
      backend.dispose();
    });
  }

  // Case 2: async init error on one worker terminates all pending workers and falls back.
  {
    const createdWorkers = [];
    let fallbackLoads = 0;

    class FailInitWorker {
      constructor() {
        this.id = createdWorkers.length;
        this.terminated = 0;
        createdWorkers.push(this);
      }
      postMessage(msg) {
        if (msg.type === 'init') {
          globalThis.setTimeout(() => {
            if (this.terminated > 0) return;
            if (this.id === 2) {
              this.onmessage?.({ data: { type: 'error', reqId: msg.reqId, message: 'init failed' } });
            } else {
              this.onmessage?.({ data: { type: 'ready', reqId: msg.reqId } });
            }
          }, this.id === 2 ? 5 : 20);
        }
      }
      terminate() {
        this.terminated += 1;
      }
    }

    const fakeHostBridge = {
      module: {},
      loadModel(name) {
        fallbackLoads += 1;
        return { handle: fallbackLoads, name, dispose() {} };
      },
    };

    await withPatchedGlobals({ Worker: FailInitWorker }, async () => {
      const backend = new WasmCpuBackend(fakeHostBridge);
      const activeSlots = await backend.prepareModel(payload, 4);
      assert.deepEqual(activeSlots, []);
      assert.equal(backend.workersSupported, false);
      assert.equal(backend.slots.length, 0);
      assert.equal(backend.pendingSlots.size, 0);
      assert.equal(createdWorkers.length, 4);
      assert.ok(createdWorkers.every((w) => w.terminated === 1));
      assert.equal(fallbackLoads, 1);
      assert.equal(backend.fallbackSession.name, 'm1');
      backend.dispose();
    });
  }
});

test('WasmCpuBackend.dispose cancels in-flight ensurePool without disabling workersSupported', async () => {
  const createdWorkers = [];
  let autoReply = false;

  class DeferredWorker {
    constructor() {
      this.terminated = 0;
      createdWorkers.push(this);
    }
    postMessage(msg) {
      if (msg.type === 'init' && autoReply) {
        globalThis.queueMicrotask(() => {
          if (this.terminated > 0) return;
          this.onmessage?.({ data: { type: 'ready', reqId: msg.reqId } });
        });
      }
    }
    terminate() {
      this.terminated += 1;
    }
  }

  await withPatchedGlobals({ Worker: DeferredWorker }, async () => {
    const backend = new WasmCpuBackend({ module: {} });
    const inFlight = backend.ensurePool(4);

    assert.equal(createdWorkers.length, 4);
    assert.equal(backend.pendingSlots.size, 4);

    backend.dispose();
    assert.equal(backend.pendingSlots.size, 0);
    assert.ok(createdWorkers.every((w) => w.terminated === 1));

    await inFlight;
    assert.equal(backend.slots.length, 0);
    assert.equal(backend.workersSupported, true);

    // Subsequent initialization must succeed after in-flight disposal.
    autoReply = true;
    await backend.ensurePool(2);
    assert.equal(backend.slots.length, 2);
    assert.equal(backend.workersSupported, true);

    backend.dispose();
    assert.ok(createdWorkers.every((w) => w.terminated === 1));
  });
});

test('WebNnBackend enforces LRU graphCache cap, refreshes hit order, and protects in-flight graphs', async () => {
  assert.equal(DEFAULT_WEBNN_GRAPH_CACHE_LIMIT, 8);

  let holdRead = null;
  let releaseRead = null;
  const env = createMockWebNnEnv({
    onReadTensor: async (outTensor) => {
      if (holdRead) {
        await holdRead;
      }
      const total = (outTensor.desc?.shape || [1]).reduce((a, b) => a * b, 1);
      return new Float32Array(total).buffer;
    },
  });

  const ctx = env.createMockContext();
  const parsed = makeFakeParsedWebNnModel('cpu-lru-model');

  await withPatchedGlobals(
    {
      MLGraphBuilder: env.MockMLGraphBuilder,
      navigator: {
        ml: {
          async createContext() {
            return ctx;
          },
        },
      },
    },
    async () => {
      const backend = new WebNnBackend({ maxGraphCacheEntries: 3 });

      // Compile 5 distinct shapes (simulating CPU WebNN non-canonical tile shapes).
      const shapes = [16, 20, 24, 28, 32];
      const compiledBySize = new Map();
      for (const s of shapes) {
        const compiled = await backend.compileGraphForShape(ctx, 'cpu:default', parsed, s, s, 3);
        compiledBySize.set(s, compiled);
      }

      assert.equal(backend.graphCache.size, 3);
      assert.deepEqual(
        [...backend.graphCache.keys()],
        [
          'cpu-lru-model:cpu:default:24x24x3',
          'cpu-lru-model:cpu:default:28x28x3',
          'cpu-lru-model:cpu:default:32x32x3',
        ],
      );
      // Evicted shapes (16 and 20) had their MLTensor slots destroyed.
      assert.equal(compiledBySize.get(16).slots, null);
      assert.equal(compiledBySize.get(20).slots, null);
      assert.equal(env.destroyedTensors.length, 8); // 2 graphs * 2 slots * (inTensor + outTensor)

      // Cache hit on 24x24 refreshes LRU order; compiling 36x36 evicts 28x28 instead of 24x24.
      await backend.compileGraphForShape(ctx, 'cpu:default', parsed, 24, 24, 3);
      await backend.compileGraphForShape(ctx, 'cpu:default', parsed, 36, 36, 3);
      assert.equal(backend.graphCache.size, 3);
      assert.equal(backend.graphCache.has('cpu-lru-model:cpu:default:24x24x3'), true);
      assert.equal(backend.graphCache.has('cpu-lru-model:cpu:default:28x28x3'), false);
      assert.equal(compiledBySize.get(28).slots, null);

      // Protect an in-flight compiled graph (32x32 is currently oldest in cache).
      const oldestCompiled = backend.graphCache.get('cpu-lru-model:cpu:default:32x32x3');
      assert.ok(oldestCompiled.slots && oldestCompiled.slots.length > 0);
      holdRead = new Promise((resolve) => { releaseRead = resolve; });
      const execPromise = backend.executeGraph(ctx, oldestCompiled, new Float32Array(32 * 32 * 3), 0);

      // Compile 40x40 while 32x32 is executing: 32x32 must NOT be evicted; 24x24 is evicted instead.
      await backend.compileGraphForShape(ctx, 'cpu:default', parsed, 40, 40, 3);
      assert.equal(backend.graphCache.has('cpu-lru-model:cpu:default:32x32x3'), true);
      assert.ok(oldestCompiled.slots !== null);
      assert.equal(backend.graphCache.has('cpu-lru-model:cpu:default:24x24x3'), false);
      assert.equal(backend.graphCache.size, 3);

      releaseRead();
      holdRead = null;
      const out = await execPromise;
      assert.ok(out instanceof Float32Array);

      // Full dispose destroys contexts and cached graphs, and getContext lazily recreates.
      backend.contexts.set('cpu:default', ctx);
      backend.dispose();
      assert.equal(ctx.destroyed, true);
      assert.equal(backend.graphCache.size, 0);
      assert.equal(backend.contexts.size, 0);
    },
  );
});

test('EncodeWorkerManager.resizeImage offloads to worker, handles AbortSignal cancellation, and falls back when Worker is unavailable', async () => {
  const src = new Uint8Array(16 * 12 * 4);
  for (let i = 0; i < src.length; i += 1) {
    src[i] = (i * 29 + 11) & 0xff;
  }
  const expected = resizeImageU8(src, 16, 12, 8, 6, 4, 'lanczos3');

  // 1. Main-thread fallback when Worker is unavailable: returns null without detaching buffer.
  await withPatchedGlobals({ Worker: undefined }, async () => {
    const manager = new EncodeWorkerManager({ module: null });
    const res = await manager.resizeImage(src, 16, 12, 8, 6, 4, 'lanczos3');
    assert.equal(res, null);
    assert.equal(src.byteLength, 16 * 12 * 4);
    manager.dispose();
  });

  // 2. Worker offload + mid-resize AbortSignal cancellation + clean respawn on next job.
  const workers = [];
  let holdResize = false;

  class MockEncodeWorker {
    constructor() {
      this.terminated = false;
      this.messages = [];
      this.onmessage = null;
      this.onerror = null;
      this.onmessageerror = null;
      workers.push(this);
    }
    postMessage(msg, transfer = []) {
      this.messages.push({ msg, transfer });
      if (msg.type === 'init') {
        globalThis.queueMicrotask(() => {
          if (!this.terminated && this.onmessage) {
            this.onmessage({ data: { type: 'ready', reqId: msg.reqId } });
          }
        });
        return;
      }
      if (msg.type === 'resize') {
        if (holdResize) return;
        const out = resizeImageU8(
          new Uint8Array(msg.pixelsBuffer),
          msg.srcW,
          msg.srcH,
          msg.dstW,
          msg.dstH,
          msg.channels,
          msg.filter,
        );
        globalThis.queueMicrotask(() => {
          if (!this.terminated && this.onmessage) {
            this.onmessage({ data: { type: 'resized', reqId: msg.reqId, outBuffer: out.buffer } });
          }
        });
      }
    }
    terminate() {
      this.terminated = true;
    }
  }

  await withPatchedGlobals({ Worker: MockEncodeWorker }, async () => {
    const manager = new EncodeWorkerManager({ module: { fake: true } });

    // Pre-aborted signal rejects immediately without spawning a worker.
    const preAborted = new globalThis.AbortController();
    preAborted.abort();
    await assert.rejects(
      manager.resizeImage(src.slice(), 16, 12, 8, 6, 4, 'lanczos3', preAborted.signal),
      { name: 'AbortError' },
    );
    assert.equal(workers.length, 0);

    // Normal worker offload transfers the buffer and returns exact resized bytes.
    const inputCopy = src.slice();
    const out = await manager.resizeImage(inputCopy, 16, 12, 8, 6, 4, 'lanczos3');
    assert.equal(workers.length, 1);
    const resizeCall = workers[0].messages.find((m) => m.msg.type === 'resize');
    assert.ok(resizeCall);
    assert.equal(resizeCall.msg.srcW, 16);
    assert.equal(resizeCall.msg.srcH, 12);
    assert.equal(resizeCall.msg.dstW, 8);
    assert.equal(resizeCall.msg.dstH, 6);
    assert.equal(resizeCall.msg.channels, 4);
    assert.equal(resizeCall.msg.filter, 'lanczos3');
    assert.equal(resizeCall.transfer.length, 1);
    assert.equal(resizeCall.transfer[0], inputCopy.buffer);
    assert.deepEqual(out, expected);

    // Mid-resize abort terminates the active worker and rejects with AbortError.
    holdResize = true;
    const ac = new globalThis.AbortController();
    const pending = manager.resizeImage(src.slice(), 16, 12, 8, 6, 4, 'lanczos3', ac.signal);
    await delay(10);
    ac.abort();
    await assert.rejects(pending, { name: 'AbortError' });
    assert.equal(workers[0].terminated, true);

    // Next resize respawns a fresh worker and completes cleanly.
    holdResize = false;
    const recovered = await manager.resizeImage(src.slice(), 16, 12, 8, 6, 4, 'lanczos3');
    assert.equal(workers.length, 2);
    assert.equal(workers[1].terminated, false);
    assert.deepEqual(recovered, expected);

    manager.dispose();
    assert.equal(workers[1].terminated, true);
  });
});

test('WorkerRpcSlot resolves responses, rejects worker errors, and handles onerror/onmessageerror/postMessage/terminate', async () => {
  function createFakeWorker(postMessageImpl) {
    return {
      onmessage: null,
      onerror: null,
      onmessageerror: null,
      posted: [],
      terminateCalls: 0,
      postMessage(msg, transfer) {
        this.posted.push({ msg, transfer });
        if (postMessageImpl) {
          postMessageImpl.call(this, msg, transfer);
        }
      },
      terminate() {
        this.terminateCalls += 1;
      },
    };
  }

  // 1. Normal request resolution, transfer forwarding, and ignoring unknown reqIds.
  {
    const worker = createFakeWorker();
    const slot = new WorkerRpcSlot(worker);
    const buf = new ArrayBuffer(4);
    const pending = slot.request({ type: 'ping', payload: 42 }, [buf]);

    assert.equal(worker.posted.length, 1);
    assert.equal(worker.posted[0].msg.reqId, 1);
    assert.equal(worker.posted[0].msg.type, 'ping');
    assert.deepEqual(worker.posted[0].transfer, [buf]);
    assert.equal(slot.pending.size, 1);

    // Unknown reqId or empty payload is ignored without settling the active request.
    worker.onmessage({ data: { reqId: 999, type: 'pong' } });
    worker.onmessage({});
    assert.equal(slot.pending.size, 1);

    worker.onmessage({ data: { reqId: 1, type: 'pong', value: 'ok' } });
    const res = await pending;
    assert.deepEqual(res, { reqId: 1, type: 'pong', value: 'ok' });
    assert.equal(slot.pending.size, 0);
  }

  // 2. Worker error payload rejects with Error(data.message || fallback).
  {
    const worker = createFakeWorker();
    const slot = new WorkerRpcSlot(worker);

    const p1 = slot.request({ type: 'job' });
    worker.onmessage({ data: { reqId: 1, type: 'error', message: 'boom from worker' } });
    await assert.rejects(p1, { name: 'Error', message: 'boom from worker' });
    assert.equal(slot.pending.size, 0);

    const p2 = slot.request({ type: 'job' });
    worker.onmessage({ data: { reqId: 2, type: 'error' } });
    await assert.rejects(p2, (err) => err instanceof Error && err.message.length > 0);
    assert.equal(slot.pending.size, 0);
  }

  // 3. onerror rejects all pending requests, clears pending, and invokes optional onFatalError.
  {
    const workerWithHook = createFakeWorker();
    const fatalSlots = [];
    const slotWithHook = new WorkerRpcSlot(workerWithHook, (failed) => {
      fatalSlots.push(failed);
    });
    const p1 = slotWithHook.request({ type: 'a' });
    const p2 = slotWithHook.request({ type: 'b' });

    workerWithHook.onerror({ message: 'worker crashed' });
    await assert.rejects(p1, { name: 'Error', message: 'worker crashed' });
    await assert.rejects(p2, { name: 'Error', message: 'worker crashed' });
    assert.equal(slotWithHook.pending.size, 0);
    assert.deepEqual(fatalSlots, [slotWithHook]);

    // Omitting onFatalError does not throw on onerror.
    const workerNoHook = createFakeWorker();
    const slotNoHook = new WorkerRpcSlot(workerNoHook);
    const p3 = slotNoHook.request({ type: 'c' });
    workerNoHook.onerror({});
    await assert.rejects(p3, (err) => err instanceof Error && err.message.length > 0);
    assert.equal(slotNoHook.pending.size, 0);
  }

  // 4. onmessageerror rejects all pending requests, clears pending, and invokes optional onFatalError.
  {
    const workerWithHook = createFakeWorker();
    const fatalSlots = [];
    const slotWithHook = new WorkerRpcSlot(workerWithHook, (failed) => {
      fatalSlots.push(failed);
    });
    const p1 = slotWithHook.request({ type: 'a' });
    const p2 = slotWithHook.request({ type: 'b' });

    workerWithHook.onmessageerror();
    await assert.rejects(p1, (err) => err instanceof Error && err.message.length > 0);
    await assert.rejects(p2, (err) => err instanceof Error && err.message.length > 0);
    assert.equal(slotWithHook.pending.size, 0);
    assert.deepEqual(fatalSlots, [slotWithHook]);

    // Omitting onFatalError does not throw on onmessageerror.
    const workerNoHook = createFakeWorker();
    const slotNoHook = new WorkerRpcSlot(workerNoHook);
    const p3 = slotNoHook.request({ type: 'c' });
    workerNoHook.onmessageerror();
    await assert.rejects(p3, (err) => err instanceof Error && err.message.length > 0);
    assert.equal(slotNoHook.pending.size, 0);
  }

  // 5. Synchronous postMessage throw rejects cleanly and removes pending entry.
  {
    const worker = createFakeWorker(() => {
      throw new TypeError('detached buffer');
    });
    const slot = new WorkerRpcSlot(worker);
    await assert.rejects(slot.request({ type: 'bad' }), {
      name: 'TypeError',
      message: 'detached buffer',
    });
    assert.equal(slot.pending.size, 0);
  }

  // 6. terminate() rejects pending with AbortError, is idempotent, and blocks subsequent request().
  {
    const worker = createFakeWorker();
    const slot = new WorkerRpcSlot(worker);
    const inflight = slot.request({ type: 'work' });

    slot.terminate();
    slot.terminate();
    assert.equal(slot.terminated, true);
    assert.equal(slot.pending.size, 0);
    assert.equal(worker.terminateCalls, 1);
    await assert.rejects(inflight, { name: 'AbortError' });

    await assert.rejects(slot.request({ type: 'after-terminate' }), { name: 'AbortError' });
    assert.equal(slot.pending.size, 0);
    assert.equal(worker.posted.length, 1);
  }
});
