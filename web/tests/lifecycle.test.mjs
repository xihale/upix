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
import { UpixModelStore } from '../src/runtime/model-store.js';
import { UpixWasmBridge } from '../src/runtime/wasm-bridge.js';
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

test('probeWebGpu defers adapter request when eager is false and omits powerPreference by default', async () => {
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
    assert.equal(requests[0], undefined);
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
    assert.equal(requests[0], undefined);
    assert.equal(resolved, 'wasm');
    assert.equal(rt.cachedCapabilities.webgpu.available, false);
    assert.equal(rt.cachedCapabilities.webgpu.probed, true);

    rt.dispose();
  });
});

test('probeWebNn defers context creation when eager is false and supports targeted, sequential, and incremental probes', async () => {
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

    // Single-device probe only wakes the requested device and keeps others null.
    const gpuOnly = await probeWebNn({ eager: true, devices: ['gpu'], existing: deferred });
    assert.deepEqual(createCalls.map((c) => c.deviceType), ['gpu']);
    assert.equal(gpuOnly.available, true);
    assert.equal(gpuOnly.probed, false);
    assert.equal(gpuOnly.deviceName, 'WebNN (GPU)');
    assert.deepEqual(gpuOnly.features.webnnDevices, { gpu: true, npu: null, cpu: null });

    // Upgrading an existing partial result only probes unprobed devices.
    const upgraded = await probeWebNn({ eager: true, existing: gpuOnly });
    assert.deepEqual(createCalls.map((c) => c.deviceType), ['gpu', 'npu', 'cpu']);
    assert.equal(upgraded.available, true);
    assert.equal(upgraded.probed, true);
    assert.equal(upgraded.deviceName, 'WebNN (GPU / CPU)');
    assert.deepEqual(upgraded.features.webnnDevices, { gpu: true, npu: false, cpu: true });
    assert.deepEqual(destroyed.sort(), ['cpu', 'gpu']);
  });

  // Sequential first-match probe stops after the first available device in gpu -> npu -> cpu order.
  const seqCalls = [];
  const npuOnlyNavigator = {
    ml: {
      async createContext(opts) {
        seqCalls.push(opts.deviceType);
        if (opts.deviceType !== 'npu') {
          throw new Error(`${opts.deviceType} unavailable`);
        }
        return { destroy() {} };
      },
    },
  };
  await withPatchedGlobals({ navigator: npuOnlyNavigator, MLGraphBuilder: MockMLGraphBuilder }, async () => {
    const firstMatch = await probeWebNn({
      eager: true,
      devices: ['gpu', 'npu', 'cpu'],
      stopOnFirstAvailable: true,
    });
    assert.deepEqual(seqCalls, ['gpu', 'npu']);
    assert.equal(firstMatch.available, true);
    assert.equal(firstMatch.probed, false);
    assert.equal(firstMatch.deviceName, 'WebNN (NPU)');
    assert.deepEqual(firstMatch.features.webnnDevices, { gpu: false, npu: true, cpu: null });
  });
});

test('UpixRuntime.getCapabilities decouples probeWebNn from probeGpu and upgrades unprobed devices incrementally', async () => {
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
    // 1. Default startup defers both; probeGpu: true probes WebGPU only and leaves WebNN unprobed.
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

    const gpuOnlyCaps = await rt.getCapabilities({ probeGpu: true });
    assert.equal(gpuRequests.length, 1);
    assert.equal(mlRequests.length, 0);
    assert.equal(gpuOnlyCaps.webgpu.probed, true);
    assert.equal(gpuOnlyCaps.webnn.probed, false);
    assert.deepEqual(gpuOnlyCaps.webnn.features.webnnDevices, { gpu: null, npu: null, cpu: null });

    // resolveBackend('auto') never wakes WebNN.
    const resolved = await rt.resolveBackend('auto');
    assert.equal(resolved, 'webgpu');
    assert.equal(gpuRequests.length, 1);
    assert.equal(mlRequests.length, 0);

    // Partial WebNN upgrade probes only GPU and preserves null for NPU/CPU.
    const gpuNnCaps = await rt.getCapabilities({ probeWebNn: { devices: ['gpu'] } });
    assert.equal(gpuRequests.length, 1);
    assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu']);
    assert.equal(gpuNnCaps.webnn.probed, false);
    assert.deepEqual(gpuNnCaps.webnn.features.webnnDevices, { gpu: true, npu: null, cpu: null });

    // Re-requesting the already-probed GPU device uses the cache.
    await rt.getCapabilities({ probeWebNn: { devices: ['gpu'] } });
    assert.equal(mlRequests.length, 1);

    // Full diagnostic upgrade only probes remaining unprobed devices (NPU and CPU).
    const fullCaps = await rt.getCapabilities({ probeWebNn: true });
    assert.equal(gpuRequests.length, 1);
    assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu', 'npu', 'cpu']);
    assert.equal(fullCaps.webnn.probed, true);
    assert.deepEqual(fullCaps.webnn.features.webnnDevices, { gpu: true, npu: false, cpu: true });

    // Cached probed entries are reused without re-probing.
    await rt.getCapabilities({ probeGpu: true, probeWebNn: true });
    assert.equal(gpuRequests.length, 1);
    assert.equal(mlRequests.length, 3);
    rt.dispose();

    // 2. Fresh runtime resolveBackend('auto') makes zero navigator.ml.createContext calls.
    const rtResolve = createUpixRuntime();
    rtResolve.wasm = {};
    rtResolve.init = async () => rtResolve;
    const mlBeforeResolve = mlRequests.length;
    assert.equal(await rtResolve.resolveBackend('auto'), 'webgpu');
    assert.equal(mlRequests.length, mlBeforeResolve);
    assert.equal(rtResolve.cachedCapabilities.webnn.probed, false);
    rtResolve.dispose();
  });
});

test('UpixRuntime.processImage stages WebGPU probing and targets only needed WebNN devices', async () => {
  const gpuRequests = [];
  const mlRequests = [];
  let webgpuAvailable = true;
  let availableWebNnDevices = new Set(['gpu', 'npu', 'cpu']);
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
        if (!webgpuAvailable) return null;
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
        if (!availableWebNnDevices.has(opts.deviceType)) {
          throw new Error(`${opts.deviceType} unavailable`);
        }
        return { destroy() {} };
      },
    },
  };

  const fakeBlob = new globalThis.Blob(['urn:upix:sr:1'], { type: 'image/png' });
  const makeRuntime = (model = 'test-model') => {
    const rt = createUpixRuntime();
    rt.wasm = { probeSrMarker: () => ({ model, scale: 2 }) };
    rt.init = async () => rt;
    return rt;
  };
  const resetCounters = () => {
    gpuRequests.length = 0;
    mlRequests.length = 0;
  };

  await withPatchedGlobals(
    {
      navigator: fakeNavigator,
      MLGraphBuilder: MockMLGraphBuilder,
      OffscreenCanvas: FakeOffscreenCanvas,
      createImageBitmap: async () => ({ width: 8, height: 8, close() {} }),
    },
    async () => {
      // 1. backend: 'wasm' probes neither WebGPU nor WebNN.
      resetCounters();
      const rtWasm = makeRuntime();
      const wasmRes = await rtWasm.processImage(fakeBlob, { backend: 'wasm', modelName: 'test-model' });
      assert.equal(wasmRes.skipped, true);
      assert.equal(wasmRes.backendUsed, 'wasm');
      assert.equal(gpuRequests.length, 0);
      assert.equal(mlRequests.length, 0);
      rtWasm.dispose();

      // 2. backend: 'webgpu' probes WebGPU only, never WebNN.
      resetCounters();
      const rtGpu = makeRuntime();
      const gpuRes = await rtGpu.processImage(fakeBlob, { backend: 'webgpu', modelName: 'test-model' });
      assert.equal(gpuRes.skipped, true);
      assert.equal(gpuRes.backendUsed, 'webgpu');
      assert.equal(gpuRequests.length, 1);
      assert.equal(mlRequests.length, 0);
      rtGpu.dispose();

      // 3. Explicit backend: 'webnn' probes only the requested webnnDevice.
      resetCounters();
      const rtNnDefault = makeRuntime();
      const nnDefaultRes = await rtNnDefault.processImage(fakeBlob, { backend: 'webnn', modelName: 'test-model' });
      assert.equal(nnDefaultRes.skipped, true);
      assert.equal(nnDefaultRes.backendUsed, 'webnn');
      assert.equal(gpuRequests.length, 0);
      assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu']);
      rtNnDefault.dispose();

      resetCounters();
      const rtNnNpu = makeRuntime();
      const nnNpuRes = await rtNnNpu.processImage(fakeBlob, {
        backend: 'webnn',
        webnnDevice: 'npu',
        modelName: 'test-model',
      });
      assert.equal(nnNpuRes.skipped, true);
      assert.equal(nnNpuRes.backendUsed, 'webnn');
      assert.equal(gpuRequests.length, 0);
      assert.deepEqual(mlRequests.map((c) => c.deviceType), ['npu']);
      rtNnNpu.dispose();

      // 4. auto with WebGPU available and batchSizeHint: 1 makes zero WebNN calls.
      resetCounters();
      const rtAutoSingle = makeRuntime('Real-CUGAN-no-denoise-x2');
      const autoSingleRes = await rtAutoSingle.processImage(fakeBlob, {
        backend: 'auto',
        modelName: 'Real-CUGAN-no-denoise-x2',
        batchSizeHint: 1,
      });
      assert.equal(autoSingleRes.skipped, true);
      assert.equal(autoSingleRes.backendUsed, 'webgpu');
      assert.equal(gpuRequests.length, 1);
      assert.equal(mlRequests.length, 0);
      rtAutoSingle.dispose();

      // 5. auto with WebGPU available and batchSizeHint: 2 on non-WebNN-favored model makes zero WebNN calls.
      resetCounters();
      const rtAutoBatchOther = makeRuntime('Real-ESRGANv3-anime-x2');
      const autoBatchOtherRes = await rtAutoBatchOther.processImage(fakeBlob, {
        backend: 'auto',
        modelName: 'Real-ESRGANv3-anime-x2',
        batchSizeHint: 2,
      });
      assert.equal(autoBatchOtherRes.skipped, true);
      assert.equal(autoBatchOtherRes.backendUsed, 'webgpu');
      assert.equal(gpuRequests.length, 1);
      assert.equal(mlRequests.length, 0);
      rtAutoBatchOther.dispose();

      // 6. auto with WebGPU available, batchSizeHint: 2, and cugan/plksr probes only WebNN gpu.
      for (const favoredModel of ['Real-CUGAN-no-denoise-x2', 'NomosWebPhoto-RealPLKSR-x4']) {
        resetCounters();
        const rtFavored = makeRuntime(favoredModel);
        const favoredRes = await rtFavored.processImage(fakeBlob, {
          backend: 'auto',
          modelName: favoredModel,
          batchSizeHint: 2,
        });
        assert.equal(favoredRes.skipped, true);
        assert.equal(favoredRes.backendUsed, 'webnn');
        assert.equal(gpuRequests.length, 1);
        assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu']);
        assert.deepEqual(rtFavored.cachedCapabilities.webnn.features.webnnDevices, {
          gpu: true,
          npu: null,
          cpu: null,
        });
        rtFavored.dispose();
      }

      // 6b. auto with WebGPU available, batchSizeHint: 2, cugan model, and WebNN gpu failing probes only gpu and routes to webgpu.
      resetCounters();
      availableWebNnDevices = new Set(['npu', 'cpu']);
      const rtFavoredGpuFail = makeRuntime('Real-CUGAN-no-denoise-x2');
      const favoredGpuFailRes = await rtFavoredGpuFail.processImage(fakeBlob, {
        backend: 'auto',
        modelName: 'Real-CUGAN-no-denoise-x2',
        batchSizeHint: 2,
      });
      assert.equal(favoredGpuFailRes.skipped, true);
      assert.equal(favoredGpuFailRes.backendUsed, 'webgpu');
      assert.equal(gpuRequests.length, 1);
      assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu']);
      assert.deepEqual(rtFavoredGpuFail.cachedCapabilities.webnn.features.webnnDevices, {
        gpu: false,
        npu: null,
        cpu: null,
      });
      rtFavoredGpuFail.dispose();
      availableWebNnDevices = new Set(['gpu', 'npu', 'cpu']);

      // 7. auto with WebGPU available and warm WebNN GPU graph probes only WebNN gpu even for batchSizeHint: 1.
      resetCounters();
      const rtWarm = makeRuntime('test-model');
      rtWarm.webnnBackend = {
        graphCache: new Map([['test-model:gpu:high-performance:64x64x3', {}]]),
        dispose() {},
      };
      const warmRes = await rtWarm.processImage(fakeBlob, {
        backend: 'auto',
        modelName: 'test-model',
        batchSizeHint: 1,
      });
      assert.equal(warmRes.skipped, true);
      assert.equal(warmRes.backendUsed, 'webnn');
      assert.equal(gpuRequests.length, 1);
      assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu']);
      rtWarm.dispose();

      // 8. auto with WebGPU available and webnnAutoDisabled skips WebNN probing completely.
      resetCounters();
      const rtDisabled = makeRuntime('Real-CUGAN-no-denoise-x2');
      rtDisabled.webnnAutoDisabled = true;
      const disabledRes = await rtDisabled.processImage(fakeBlob, {
        backend: 'auto',
        modelName: 'Real-CUGAN-no-denoise-x2',
        batchSizeHint: 2,
      });
      assert.equal(disabledRes.skipped, true);
      assert.equal(disabledRes.backendUsed, 'webgpu');
      assert.equal(gpuRequests.length, 1);
      assert.equal(mlRequests.length, 0);
      rtDisabled.dispose();

      // 9. auto without WebGPU probes gpu -> npu -> cpu sequentially and stops at the first available device.
      webgpuAvailable = false;

      resetCounters();
      availableWebNnDevices = new Set(['gpu', 'npu', 'cpu']);
      const rtNoGpuHitGpu = makeRuntime();
      const noGpuHitGpuRes = await rtNoGpuHitGpu.processImage(fakeBlob, { backend: 'auto', modelName: 'test-model' });
      assert.equal(noGpuHitGpuRes.backendUsed, 'webnn');
      assert.equal(gpuRequests.length, 1);
      assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu']);
      assert.deepEqual(rtNoGpuHitGpu.cachedCapabilities.webnn.features.webnnDevices, {
        gpu: true,
        npu: null,
        cpu: null,
      });
      rtNoGpuHitGpu.dispose();

      resetCounters();
      availableWebNnDevices = new Set(['npu', 'cpu']);
      const rtNoGpuHitNpu = makeRuntime();
      const noGpuHitNpuRes = await rtNoGpuHitNpu.processImage(fakeBlob, { backend: 'auto', modelName: 'test-model' });
      assert.equal(noGpuHitNpuRes.backendUsed, 'webnn');
      assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu', 'npu']);
      assert.deepEqual(rtNoGpuHitNpu.cachedCapabilities.webnn.features.webnnDevices, {
        gpu: false,
        npu: true,
        cpu: null,
      });
      rtNoGpuHitNpu.dispose();

      resetCounters();
      availableWebNnDevices = new Set(['cpu']);
      const rtNoGpuHitCpu = makeRuntime();
      const noGpuHitCpuRes = await rtNoGpuHitCpu.processImage(fakeBlob, { backend: 'auto', modelName: 'test-model' });
      assert.equal(noGpuHitCpuRes.backendUsed, 'webnn');
      assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu', 'npu', 'cpu']);
      assert.deepEqual(rtNoGpuHitCpu.cachedCapabilities.webnn.features.webnnDevices, {
        gpu: false,
        npu: false,
        cpu: true,
      });
      rtNoGpuHitCpu.dispose();

      resetCounters();
      availableWebNnDevices = new Set();
      const rtNoGpuAllFail = makeRuntime();
      const noGpuAllFailRes = await rtNoGpuAllFail.processImage(fakeBlob, { backend: 'auto', modelName: 'test-model' });
      assert.equal(noGpuAllFailRes.backendUsed, 'wasm');
      assert.deepEqual(mlRequests.map((c) => c.deviceType), ['gpu', 'npu', 'cpu']);
      assert.equal(rtNoGpuAllFail.cachedCapabilities.webnn.available, false);
      assert.equal(rtNoGpuAllFail.cachedCapabilities.webnn.probed, true);
      rtNoGpuAllFail.dispose();

      resetCounters();
      availableWebNnDevices = new Set(['gpu', 'npu', 'cpu']);
      const rtNoGpuDisabled = makeRuntime();
      rtNoGpuDisabled.webnnAutoDisabled = true;
      const noGpuDisabledRes = await rtNoGpuDisabled.processImage(fakeBlob, { backend: 'auto', modelName: 'test-model' });
      assert.equal(noGpuDisabledRes.backendUsed, 'wasm');
      assert.equal(mlRequests.length, 0);
      rtNoGpuDisabled.dispose();

      releaseSharedDecodeSurface();
    },
  );
});

test('actions.refreshCaps decouples probeWebNn and Engine Lab first-visit/Recheck request full WebNN probe', async () => {
  const { createActions } = await import('../src/actions.js');
  const { createStore } = await import('../src/store.js');

  const capCalls = [];
  const runtime = {
    getCapabilities: async (opts) => {
      capCalls.push(opts);
      return {
        webgpu: { available: true, probed: Boolean(opts?.probeGpu) },
        wasm: { available: true },
        webnn: {
          available: true,
          probed: Boolean(opts?.probeWebNn),
          features: {
            webnnDevices: opts?.probeWebNn
              ? { gpu: true, npu: false, cpu: true }
              : { gpu: null, npu: null, cpu: null },
          },
        },
      };
    },
  };

  class FakeNode {
    constructor(tag = '') {
      this.tagName = tag.toUpperCase();
      this.children = [];
      this.attrs = {};
      this.listeners = new Map();
      this.dataset = {};
      this.style = { setProperty() {} };
      this.className = '';
      this.textContent = '';
      this.hidden = false;
      this.disabled = false;
      if (this.tagName === 'TEMPLATE') {
        this.content = { firstChild: new FakeNode('svg') };
      }
      this.classList = {
        _set: new Set(),
        add: (...cls) => cls.forEach((c) => this.classList._set.add(c)),
        toggle: (c, force) => {
          if (force) this.classList._set.add(c);
          else this.classList._set.delete(c);
        },
      };
    }
    cloneNode() { return new FakeNode(this.tagName); }
    get firstElementChild() { return this.children[0] ?? null; }
    get nextElementSibling() { return null; }
    append(...nodes) { this.children.push(...nodes); }
    replaceChildren(...nodes) { this.children = [...nodes]; }
    insertBefore(node) { this.children.push(node); }
    remove() {}
    setAttribute(k, v) { this.attrs[k] = v; }
    removeAttribute(k) { delete this.attrs[k]; }
    addEventListener(type, fn) {
      const list = this.listeners.get(type) ?? [];
      list.push(fn);
      this.listeners.set(type, list);
    }
    click() {
      for (const fn of this.listeners.get('click') ?? []) {
        fn({ currentTarget: this, target: this, preventDefault() {} });
      }
    }
  }

  const fakeDocument = {
    createElement: (tag) => new FakeNode(tag),
    createElementNS: (_ns, tag) => new FakeNode(tag),
    createTextNode: (str) => {
      const n = new FakeNode('#text');
      n.textContent = str;
      return n;
    },
  };

  await withPatchedGlobals(
    {
      Node: FakeNode,
      document: fakeDocument,
      navigator: { hardwareConcurrency: 4, ml: {} },
      ResizeObserver: class { observe() {} disconnect() {} },
      requestAnimationFrame: () => 0,
    },
    async () => {
      const store = createStore({
        tab: 'workbench',
        caps: null,
        capsLoading: false,
        lab: { webnn: {}, bench: null },
        settings: { backend: 'auto', modelName: '' },
        locale: 'en',
      });
      const actions = createActions({ runtime, store, toast: () => {} });

      // actions.refreshCaps({ probeGpu: true }) defaults probeWebNn to false and forwards powerPreference.
      await actions.refreshCaps({ probeGpu: true });
      assert.deepEqual(capCalls, [{
        refresh: false,
        probeGpu: true,
        probeWebNn: false,
        powerPreference: 'default',
      }]);

      const { mountRuntimeLab } = await import('../src/ui/runtimeLab.js');
      const refreshCalls = [];
      const labActions = {
        refreshCaps: (opts) => {
          refreshCalls.push(opts);
          return actions.refreshCaps(opts);
        },
        runBenchmark: () => {},
      };

      const root = new FakeNode('div');
      mountRuntimeLab({ root, store, actions: labActions });

      // First visit to Engine Lab triggers full hardware probe with probeWebNn: true.
      store.set({ tab: 'runtime' });
      assert.deepEqual(refreshCalls, [{ refresh: true, probeGpu: true, probeWebNn: true }]);
      await Promise.resolve();
      assert.deepEqual(store.get().caps.webnn.features.webnnDevices, { gpu: true, npu: false, cpu: true });

      // Find Recheck button and click it: also passes probeWebNn: true.
      const findButtons = (node, out = []) => {
        if (node instanceof FakeNode) {
          if (node.tagName === 'BUTTON') out.push(node);
          for (const child of node.children) findButtons(child, out);
        }
        return out;
      };
      const buttons = findButtons(root);
      const recheckBtn = buttons.find((b) => b.className.includes('btn-secondary'));
      assert.ok(recheckBtn, 'expected Recheck button in Engine Lab');
      recheckBtn.click();
      assert.deepEqual(refreshCalls, [
        { refresh: true, probeGpu: true, probeWebNn: true },
        { refresh: true, probeGpu: true, probeWebNn: true },
      ]);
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

test('WebGpuBackend builds shared WGSL headers for f32/f16 and dispatches all convolution kernels consistently', async () => {
  const compiledShaders = [];
  const writtenUniforms = [];
  const createdPipelines = new Map();
  const fakeDevice = {
    features: new Set(['shader-f16']),
    limits: { maxBufferSize: 64 * 1024 * 1024, maxStorageBufferBindingSize: 64 * 1024 * 1024 },
    queue: {
      writeBuffer(_buf, _offset, data) {
        writtenUniforms.push(new Uint32Array(data.buffer, data.byteOffset, data.byteLength / 4).slice());
      },
    },
    createBuffer(desc) {
      return { size: desc.size, destroy() {} };
    },
    createBindGroupLayout(desc) {
      return desc;
    },
    createPipelineLayout(desc) {
      return desc;
    },
    createShaderModule({ code }) {
      const idx = compiledShaders.length;
      compiledShaders.push(code);
      return { idx, code };
    },
    createComputePipeline({ compute }) {
      const key = compute.module.idx;
      const pipeline = { shaderIndex: key };
      createdPipelines.set(key, pipeline);
      return pipeline;
    },
    createBindGroup(desc) {
      return desc;
    },
  };

  await withPatchedGlobals(
    {
      GPUShaderStage: { COMPUTE: 4 },
      GPUBufferUsage: { STORAGE: 1, COPY_DST: 2, COPY_SRC: 4, UNIFORM: 8, MAP_READ: 16 },
    },
    async () => {
      const backend = new WebGpuBackend();
      backend.device = fakeDevice;
      backend.features = {
        maxBufferSize: fakeDevice.limits.maxBufferSize,
        maxStorageBufferBindingSize: fakeDevice.limits.maxStorageBufferBindingSize,
        shaderF16: true,
      };

      const shaders1D = [
        ['preprocess', 1],
        ['postprocess', 1],
        ['conv_depthwise', 3],
        ['deconv_gather', 3],
        ['unary_op', 2],
        ['binary_op', 2],
        ['interp', 1],
        ['space_depth', 1],
        ['sub_box', 1],
        ['concat_elems', 1],
        ['eltwise_pair', 2],
        ['pad_2d', 1],
      ];
      for (const [key, numReads] of shaders1D) {
        for (const useFp16 of [false, true]) {
          const prevLen = compiledShaders.length;
          backend.getPipeline(key, numReads, useFp16);
          const code = compiledShaders[prevLen];
          assert.match(code, useFp16 ? /^enable f16;\nalias Elem = f16;\n/ : /^alias Elem = f32;\n/);
          assert.equal((code.match(/struct Params \{ u: array<u32, 16> \};/g) || []).length, 1, key);
          assert.equal((code.match(/@group\(0\) @binding\(0\) var<uniform> params: Params;/g) || []).length, 1, key);
          assert.ok(code.includes('@compute @workgroup_size(256)'), key);
          assert.ok(code.includes('let idx = (wid.y * nwg.x + wid.x) * 256u + lid;'), key);
        }
      }

      for (const [key, numReads] of [['pooling_global', 1], ['groupnorm', 3]]) {
        const prevLen = compiledShaders.length;
        backend.getPipeline(key, numReads, false);
        const code = compiledShaders[prevLen];
        assert.equal((code.match(/struct Params \{ u: array<u32, 16> \};/g) || []).length, 1, key);
        assert.ok(code.includes('@compute @workgroup_size(256)'), key);
        assert.ok(!code.includes('let idx = (wid.y * nwg.x + wid.x) * 256u + lid;'), key);
      }

      const convCases = [
        {
          name: 'conv_depthwise',
          op: {
            op: 'convolution', group: 8, num_input: 8, num_output: 8,
            kernel_w: 3, kernel_h: 3, stride_w: 1, stride_h: 1, dilation_w: 1, dilation_h: 1,
            pad_left: 1, pad_right: 1, pad_top: 1, pad_bottom: 1, pad_value: 0,
            bias_term: 1, activation_type: 1,
          },
          expectedInG: 1,
          expectedOutG: 8,
          expectedFlags: 1 | (1 << 8),
          expectedGrid: [Math.ceil((16 * 16 * 8) / 256), 1, 1],
        },
        {
          name: 'conv_large_halo',
          op: {
            op: 'convolution', group: 1, num_input: 8, num_output: 8,
            kernel_w: 7, kernel_h: 7, stride_w: 1, stride_h: 1, dilation_w: 1, dilation_h: 1,
            pad_left: 3, pad_right: 3, pad_top: 3, pad_bottom: 3, pad_value: 0,
            bias_term: 0, activation_type: 0,
          },
          expectedInG: 8,
          expectedOutG: 8,
          expectedFlags: Math.ceil(8 / 4) << 16,
          expectedGrid: [1, Math.ceil(8 / 4), 1],
        },
        {
          name: 'conv_small',
          op: {
            op: 'convolution', group: 1, num_input: 3, num_output: 12,
            kernel_w: 3, kernel_h: 3, stride_w: 1, stride_h: 1, dilation_w: 1, dilation_h: 1,
            pad_left: 1, pad_right: 1, pad_top: 1, pad_bottom: 1, pad_value: 0,
            bias_term: 1, activation_type: 0,
          },
          expectedInG: 3,
          expectedOutG: 12,
          expectedFlags: 1 | (Math.ceil(12 / 16) << 16),
          expectedGrid: [Math.ceil((16 * 16) / 16), Math.ceil(12 / 16), 1],
        },
        {
          name: 'conv_1x1',
          op: {
            op: 'convolution', group: 1, num_input: 16, num_output: 64,
            kernel_w: 1, kernel_h: 1, stride_w: 1, stride_h: 1, dilation_w: 1, dilation_h: 1,
            pad_left: 0, pad_right: 0, pad_top: 0, pad_bottom: 0, pad_value: 0,
            bias_term: 1, activation_type: 3,
          },
          expectedInG: 16,
          expectedOutG: 64,
          expectedFlags: 1 | (3 << 8) | (Math.ceil(64 / 64) << 16),
          expectedGrid: [Math.ceil((16 * 16) / 64), Math.ceil(64 / 64), 1],
        },
        {
          name: 'conv_tiled',
          op: {
            op: 'convolution', group: 1, num_input: 16, num_output: 64,
            kernel_w: 3, kernel_h: 3, stride_w: 1, stride_h: 1, dilation_w: 1, dilation_h: 1,
            pad_left: 1, pad_right: 1, pad_top: 1, pad_bottom: 1, pad_value: 0,
            bias_term: 0, activation_type: 2,
          },
          expectedInG: 16,
          expectedOutG: 64,
          expectedFlags: (2 << 8) | (Math.ceil(64 / 64) << 16),
          expectedGrid: [Math.ceil((16 * 16) / 64), Math.ceil(64 / 64), 1],
        },
      ];

      for (const tc of convCases) {
        const prevWrites = writtenUniforms.length;
        const model = {
          meta: {
            scale_factor: 1,
            prepadding: 0,
            input_align: 1,
            blob_count: 2,
            blob_consumers: [1, 1],
            input_blob: 0,
            output_blob: 1,
            layers: [{ op: tc.op, bottoms: [0], tops: [1] }],
          },
          layerWeights: new Map([[0, { weight: { size: 256 }, bias: { size: 256 } }]]),
          useFp16: false,
          planCache: new Map(),
        };
        const plan = backend.getOrCreateTilePlan(model, 16, 16, tc.op.num_input);
        const steps = plan.chunks.flatMap((chunk) => chunk.segments.flatMap((seg) => (seg.type === 'compute_pass' ? seg.steps : [])));
        const convDispatch = steps[1];
        assert.deepEqual(convDispatch.workgroups, tc.expectedGrid, tc.name);

        const staged = writtenUniforms[prevWrites];
        const wordBase = convDispatch.dynamicOffset / 4;
        const u = Array.from(staged.subarray(wordBase, wordBase + 16));
        assert.equal(u[0], 16, tc.name);
        assert.equal(u[1], 16, tc.name);
        assert.equal(u[2], 16, tc.name);
        assert.equal(u[3], 16, tc.name);
        assert.equal(u[4], tc.expectedInG, tc.name);
        assert.equal(u[5], tc.expectedOutG, tc.name);
        assert.equal(u[6], tc.op.kernel_w, tc.name);
        assert.equal(u[7], tc.op.kernel_h, tc.name);
        assert.equal(u[13], tc.expectedFlags, tc.name);
      }
    },
  );
});

test('WebGpuBackend conv_large_halo bounds staging loops dynamically to active kernel dimensions', async () => {
  const compiledShaders = [];
  const fakeDevice = {
    features: new Set(['shader-f16']),
    limits: { maxBufferSize: 64 * 1024 * 1024, maxStorageBufferBindingSize: 64 * 1024 * 1024 },
    createBindGroupLayout(desc) {
      return desc;
    },
    createPipelineLayout(desc) {
      return desc;
    },
    createShaderModule({ code }) {
      const idx = compiledShaders.length;
      compiledShaders.push(code);
      return { idx, code };
    },
    createComputePipeline({ compute }) {
      return { shaderIndex: compute.module.idx };
    },
  };

  await withPatchedGlobals(
    {
      GPUShaderStage: { COMPUTE: 4 },
      GPUBufferUsage: { STORAGE: 1, COPY_DST: 2, COPY_SRC: 4, UNIFORM: 8, MAP_READ: 16 },
    },
    async () => {
      const backend = new WebGpuBackend();
      backend.device = fakeDevice;
      backend.features = {
        maxBufferSize: fakeDevice.limits.maxBufferSize,
        maxStorageBufferBindingSize: fakeDevice.limits.maxStorageBufferBindingSize,
        shaderF16: true,
      };

      for (const useFp16 of [false, true]) {
        const prevLen = compiledShaders.length;
        backend.getPipeline('conv_large_halo', 3, useFp16);
        const code = compiledShaders[prevLen];

        // Compile-time workgroup arrays keep their fixed worst-case capacities.
        assert.ok(code.includes('var<workgroup> inHalo: array<f32, 1156>;'));
        assert.ok(code.includes('var<workgroup> wCache: array<f32, 1444>;'));

        // Active halo and weight counts are derived from kw/kh and used as loop bounds.
        assert.ok(code.includes('let halo_w = 15u + kw;'));
        assert.ok(code.includes('let halo_h = 15u + kh;'));
        assert.ok(code.includes('let halo_elems = halo_w * halo_h;'));
        assert.ok(code.includes('let w_elems = 4u * maxk;'));
        assert.ok(code.includes('for (var i = tid; i < halo_elems; i = i + 256u)'));
        assert.ok(code.includes('let hy = i / halo_w;'));
        assert.ok(code.includes('let hx = i - hy * halo_w;'));
        assert.ok(code.includes('inHalo[hy * 34u + hx] = v;'));
        assert.ok(code.includes('for (var i = tid; i < w_elems; i = i + 256u)'));

        // Hardcoded worst-case 19x19 loop bounds must not remain.
        assert.ok(!code.includes('i < 1156u'));
        assert.ok(!code.includes('i < 1444u'));
      }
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
          'cpu-lru-model:cpu:default:fp32:24x24x3',
          'cpu-lru-model:cpu:default:fp32:28x28x3',
          'cpu-lru-model:cpu:default:fp32:32x32x3',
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
      assert.equal(backend.graphCache.has('cpu-lru-model:cpu:default:fp32:24x24x3'), true);
      assert.equal(backend.graphCache.has('cpu-lru-model:cpu:default:fp32:28x28x3'), false);
      assert.equal(compiledBySize.get(28).slots, null);

      // Protect an in-flight compiled graph (32x32 is currently oldest in cache).
      const oldestCompiled = backend.graphCache.get('cpu-lru-model:cpu:default:fp32:32x32x3');
      assert.ok(oldestCompiled.slots && oldestCompiled.slots.length > 0);
      holdRead = new Promise((resolve) => { releaseRead = resolve; });
      const execPromise = backend.executeGraph(ctx, oldestCompiled, new Float32Array(32 * 32 * 3), 0);

      // Compile 40x40 while 32x32 is executing: 32x32 must NOT be evicted; 24x24 is evicted instead.
      await backend.compileGraphForShape(ctx, 'cpu:default', parsed, 40, 40, 3);
      assert.equal(backend.graphCache.has('cpu-lru-model:cpu:default:fp32:32x32x3'), true);
      assert.ok(oldestCompiled.slots !== null);
      assert.equal(backend.graphCache.has('cpu-lru-model:cpu:default:fp32:24x24x3'), false);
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

// Minimal valid WebAssembly module exporting a 1-page memory:
// (module (memory (export "memory") 1))
const MINIMAL_WASM_BYTES = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d,
  0x01, 0x00, 0x00, 0x00,
  0x05, 0x03, 0x01, 0x00, 0x01,
  0x07, 0x0a, 0x01, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00,
]);

function createFakeIdb({ initialStores = null, initialVersion = 2, failOn = null } = {}) {
  const stores = initialStores
    ? Object.fromEntries(Object.entries(initialStores).map(([k, v]) => [k, new Map(v)]))
    : {
      models_meta: new Map(),
      models_blobs: new Map(),
      meta: new Map(),
    };
  const keyPaths = {
    models: 'name',
    models_meta: 'name',
    models_blobs: 'name',
    meta: 'key',
  };
  const txLog = [];
  const openCalls = [];
  const getAllCalls = [];
  let currentVersion = initialVersion;

  const createTx = (storeNames, mode = 'readonly', { allowDynamic = false } = {}) => {
    const snapshots = mode === 'readwrite' || mode === 'versionchange'
      ? new Map(storeNames.filter((n) => stores[n]).map((n) => [n, new Map(stores[n])]))
      : null;
    let pendingOps = 0;
    let aborted = false;
    let completed = false;
    let checkScheduled = false;

    const tx = {
      mode,
      oncomplete: null,
      onerror: null,
      onabort: null,
      error: null,
      abort() {
        if (aborted || completed) return;
        aborted = true;
        if (snapshots) {
          for (const [name, snap] of snapshots.entries()) {
            stores[name] = new Map(snap);
          }
        }
        tx.onabort?.();
      },
      objectStore(name) {
        if (!allowDynamic && !storeNames.includes(name)) {
          throw new Error(`Store "${name}" not in transaction scope [${storeNames.join(', ')}]`);
        }
        if (!stores[name]) {
          throw new Error(`Store "${name}" does not exist`);
        }
        const map = stores[name];
        const keyPath = keyPaths[name] || 'name';
        return {
          get(key) {
            pendingOps += 1;
            const req = { result: null, onsuccess: null, onerror: null };
            globalThis.queueMicrotask(() => {
              if (aborted) return;
              req.result = map.has(key) ? map.get(key) : undefined;
              req.onsuccess?.();
              pendingOps -= 1;
              finishIfIdle();
            });
            return req;
          },
          getAll() {
            getAllCalls.push(name);
            pendingOps += 1;
            const req = { result: null, onsuccess: null, onerror: null };
            globalThis.queueMicrotask(() => {
              if (aborted) return;
              req.result = [...map.values()];
              req.onsuccess?.();
              pendingOps -= 1;
              finishIfIdle();
            });
            return req;
          },
          put(value) {
            if (aborted) return;
            const err = failOn?.('put', name, value);
            if (err) {
              tx.error = err;
              aborted = true;
              if (snapshots) {
                for (const [sName, snap] of snapshots.entries()) {
                  stores[sName] = new Map(snap);
                }
              }
              globalThis.queueMicrotask(() => {
                tx.onerror?.();
                tx.onabort?.();
              });
              return;
            }
            const key = value[keyPath];
            map.set(key, value);
            scheduleCheck();
          },
          delete(key) {
            if (aborted) return;
            map.delete(key);
            scheduleCheck();
          },
          clear() {
            if (aborted) return;
            map.clear();
            scheduleCheck();
          },
          openCursor() {
            const entries = [...map.values()];
            let idx = 0;
            pendingOps += 1;
            const req = { result: null, onsuccess: null, onerror: null };
            const step = () => {
              globalThis.queueMicrotask(() => {
                if (aborted) return;
                if (idx < entries.length) {
                  const value = entries[idx];
                  idx += 1;
                  req.result = { value, continue: step };
                  req.onsuccess?.();
                } else {
                  req.result = null;
                  req.onsuccess?.();
                  pendingOps -= 1;
                  finishIfIdle();
                }
              });
            };
            step();
            return req;
          },
        };
      },
    };

    const finishIfIdle = () => {
      if (aborted || completed || pendingOps > 0) return;
      completed = true;
      tx.oncomplete?.();
    };

    const scheduleCheck = () => {
      if (checkScheduled) return;
      checkScheduled = true;
      globalThis.queueMicrotask(() => {
        checkScheduled = false;
        finishIfIdle();
      });
    };

    return { tx, scheduleCheck };
  };

  let activeUpgradeTx = null;
  const db = {
    objectStoreNames: {
      contains(name) {
        return Object.prototype.hasOwnProperty.call(stores, name);
      },
    },
    createObjectStore(name, opts = {}) {
      stores[name] = new Map();
      keyPaths[name] = opts.keyPath || 'name';
      return activeUpgradeTx ? activeUpgradeTx.objectStore(name) : null;
    },
    deleteObjectStore(name) {
      delete stores[name];
    },
    transaction(storeNamesArg, mode = 'readonly') {
      const storeNames = Array.isArray(storeNamesArg) ? [...storeNamesArg] : [storeNamesArg];
      txLog.push({ storeNames, mode });
      const { tx } = createTx(storeNames, mode);
      return tx;
    },
  };

  const indexedDB = {
    open(name, version) {
      openCalls.push({ name, version });
      const req = { result: null, transaction: null, error: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      globalThis.queueMicrotask(() => {
        req.result = db;
        if (version > currentVersion) {
          const { tx: upgradeTx, scheduleCheck } = createTx(Object.keys(stores), 'versionchange', { allowDynamic: true });
          activeUpgradeTx = upgradeTx;
          req.transaction = upgradeTx;
          upgradeTx.oncomplete = () => {
            currentVersion = version;
            activeUpgradeTx = null;
            req.transaction = null;
            req.onsuccess?.();
          };
          upgradeTx.onerror = () => {
            activeUpgradeTx = null;
            req.transaction = null;
            req.error = upgradeTx.error;
            req.onerror?.();
          };
          req.onupgradeneeded?.({ oldVersion: currentVersion, newVersion: version });
          scheduleCheck();
        } else {
          req.onsuccess?.();
        }
      });
      return req;
    },
  };

  return { db, stores, txLog, openCalls, getAllCalls, indexedDB };
}

test('UpixWasmBridge.dispose frees scratch buffers, clears references, is idempotent, and preserves compiled module cache', async () => {
  const deallocs = [];
  const fakeInstance = {
    exports: {
      memory: new globalThis.WebAssembly.Memory({ initial: 1 }),
      upix_dealloc(ptr, len) {
        deallocs.push([ptr, len]);
      },
      upix_model_free() {},
    },
  };
  const fakeModule = { tag: 'mod' };
  const bridge = new UpixWasmBridge(fakeInstance, fakeModule);
  bridge.inferInPtr = 128;
  bridge.inferInCap = 256;
  bridge.inferOutPtr = 512;
  bridge.inferOutCap = 1024;

  bridge.dispose();
  assert.deepEqual(deallocs, [[128, 256], [512, 1024]]);
  assert.equal(bridge.inferInPtr, 0);
  assert.equal(bridge.inferInCap, 0);
  assert.equal(bridge.inferOutPtr, 0);
  assert.equal(bridge.inferOutCap, 0);
  assert.equal(bridge.instance, null);
  assert.equal(bridge.module, null);
  assert.equal(bridge.exports, null);
  assert.equal(bridge.memory, null);

  // Idempotent second dispose and safe free/freeModel after dispose.
  bridge.dispose();
  bridge.free(64, 64);
  bridge.freeModel(1);
  assert.deepEqual(deallocs, [[128, 256], [512, 1024]]);

  // Verify UpixWasmBridge.create() reuses cachedCompiledModulePromise without re-fetching.
  let fetchCount = 0;
  const fakeFetch = async () => {
    fetchCount += 1;
    return new globalThis.Response(MINIMAL_WASM_BYTES, {
      status: 200,
      headers: { 'content-type': 'application/wasm' },
    });
  };
  await withPatchedGlobals({ fetch: fakeFetch }, async () => {
    const first = await UpixWasmBridge.create();
    assert.equal(fetchCount, 1);
    assert.ok(first.instance instanceof globalThis.WebAssembly.Instance);
    assert.ok(first.module instanceof globalThis.WebAssembly.Module);
    assert.ok(first.memory instanceof globalThis.WebAssembly.Memory);

    const firstModule = first.module;
    const firstMemory = first.memory;
    first.dispose();
    assert.equal(first.memory, null);

    const second = await UpixWasmBridge.create();
    assert.equal(fetchCount, 1);
    assert.notEqual(second, first);
    assert.equal(second.module, firstModule);
    assert.notEqual(second.memory, firstMemory);
    second.dispose();
  });
});

test('UpixModelStore.evictPayloadCache clears in-memory weights while preserving IndexedDB records', async () => {
  const { db, stores } = createFakeIdb();
  let currentWasm = {
    loadModel() {
      return { meta: { scale_factor: 2 }, dispose() {} };
    },
    classifyModel(name) {
      return { short_name: name, family: 'imported', scale: 2, scene: 'custom', recommended: false };
    },
  };
  const store = new UpixModelStore(() => currentWasm);
  store.dbPromise = Promise.resolve(db);

  const weights = new Uint8Array([10, 20, 30, 40]);
  await store.saveVerifiedPair('demo-model', '7767517\n1 1\n', weights, { source: 'imported', sha256: 'abc' });
  assert.equal(store.payloadCache.size, 1);
  assert.equal(stores.models_meta.has('demo-model'), true);
  assert.equal(stores.models_blobs.has('demo-model'), true);

  // Evict memory cache only: IndexedDB retains the metadata and blob records.
  store.evictPayloadCache();
  assert.equal(store.payloadCache.size, 0);
  assert.equal(stores.models_meta.has('demo-model'), true);
  assert.equal(stores.models_blobs.has('demo-model'), true);

  // Subsequent getModelPayload reloads cleanly from IndexedDB models_blobs.
  const reloaded = await store.getModelPayload('demo-model');
  assert.equal(reloaded.name, 'demo-model');
  assert.deepEqual(reloaded.binBytes, weights);
  assert.equal(store.payloadCache.size, 1);

  // Bridge getter observes updates without retaining old bridge references.
  const nextWasm = { tag: 'fresh' };
  currentWasm = nextWasm;
  assert.equal(store.wasm, nextWasm);
});

test('UpixModelStore migrates v1 models store to split models_meta and models_blobs via cursor', async () => {
  const binA = new Uint8Array([1, 2, 3, 4, 5, 6]).buffer;
  const paramA = '7767517\n1 1\n';
  const binB = new Uint8Array([9, 8, 7, 6]).buffer;
  const paramB = '7767517\n2 2\n';

  const fake = createFakeIdb({
    initialVersion: 1,
    initialStores: {
      meta: [
        ['remote_manifest', {
          key: 'remote_manifest',
          models: [{ name: 'model-a', scale: 2, size_bytes: 18, sha256: 'sha-a' }],
          fetchedAt: Date.now(),
        }],
      ],
      models: [
        ['model-a', {
          name: 'model-a',
          shortName: 'Model A',
          family: 'compact',
          scale: 2,
          scene: 'anime',
          recommended: true,
          paramText: paramA,
          binBytes: binA,
          sizeBytes: binA.byteLength + paramA.length,
          sha256: 'sha-a',
          source: 'remote',
          installedAt: 1000,
        }],
        ['custom-b', {
          name: 'custom-b',
          shortName: 'Custom B',
          family: 'imported',
          scale: 4,
          scene: 'custom',
          recommended: false,
          paramText: paramB,
          binBytes: binB,
          sha256: 'sha-b',
          source: 'imported',
          installedAt: 2000,
        }],
      ],
    },
  });

  const mockWasm = {
    getCatalog() {
      return [{ name: 'model-a', short_name: 'Model A', family: 'compact', scale: 2, scene: 'anime', recommended: true }];
    },
    classifyModel(name) {
      return { short_name: name, family: 'imported', scale: 4, scene: 'custom', recommended: false };
    },
  };

  await withPatchedGlobals({ indexedDB: fake.indexedDB }, async () => {
    const store = new UpixModelStore(() => mockWasm);
    store.localDevModels = new Map();

    const listed = await store.listModels();

    // Opened upix-models-v1 at version 2 and migrated using cursor (never getAll).
    assert.deepEqual(fake.openCalls, [{ name: 'upix-models-v1', version: 2 }]);
    assert.deepEqual(fake.getAllCalls, []);

    // Legacy `models` store removed; `meta` preserved; split stores populated.
    assert.equal(fake.db.objectStoreNames.contains('models'), false);
    assert.equal(fake.db.objectStoreNames.contains('meta'), true);
    assert.equal(fake.stores.meta.has('remote_manifest'), true);
    assert.equal(fake.stores.models_meta.size, 2);
    assert.equal(fake.stores.models_blobs.size, 2);

    // Metadata records preserve sizeBytes/sha256/source and contain no payload fields.
    const metaA = fake.stores.models_meta.get('model-a');
    assert.equal(metaA.sizeBytes, binA.byteLength + paramA.length);
    assert.equal(metaA.sha256, 'sha-a');
    assert.equal(metaA.source, 'remote');
    assert.equal('binBytes' in metaA, false);
    assert.equal('paramText' in metaA, false);

    const metaB = fake.stores.models_meta.get('custom-b');
    assert.equal(metaB.sizeBytes, binB.byteLength + paramB.length);
    assert.equal(metaB.sha256, 'sha-b');
    assert.equal(metaB.source, 'imported');
    assert.equal('binBytes' in metaB, false);
    assert.equal('paramText' in metaB, false);

    // listModels reports accurate storageUsedBytes and cachedInIdb without touching models_blobs.
    const expectedTotal = (binA.byteLength + paramA.length) + (binB.byteLength + paramB.length);
    assert.equal(listed.storageUsedBytes, expectedTotal);
    assert.equal(listed.models.length, 2);
    assert.equal(listed.models.every((m) => m.installed && m.cachedInIdb), true);
    assert.equal(fake.txLog.some((entry) => entry.storeNames.includes('models_blobs')), false);

    // Payloads load on demand from models_blobs.
    const payloadB = await store.getModelPayload('custom-b');
    assert.equal(payloadB.name, 'custom-b');
    assert.equal(payloadB.paramText, paramB);
    assert.deepEqual(payloadB.binBytes, new Uint8Array(binB));
  });
});

test('UpixModelStore.listModels scans only models_meta and mutations update both stores atomically', async () => {
  let failBlobPut = false;
  const fake = createFakeIdb({
    failOn(op, storeName) {
      if (failBlobPut && op === 'put' && storeName === 'models_blobs') {
        return new Error('QuotaExceededError');
      }
      return null;
    },
  });
  fake.stores.meta.set('remote_manifest', {
    key: 'remote_manifest',
    models: [],
    fetchedAt: Date.now(),
  });

  const mockWasm = {
    getCatalog() {
      return [];
    },
    loadModel() {
      return { meta: { scale_factor: 2 }, dispose() {} };
    },
    classifyModel(name) {
      return { short_name: name, family: 'imported', scale: 2, scene: 'custom', recommended: false };
    },
  };

  const store = new UpixModelStore(() => mockWasm);
  store.dbPromise = Promise.resolve(fake.db);
  store.localDevModels = new Map();

  // 1. saveVerifiedPair writes both stores in a single readwrite transaction.
  const savedA = await store.saveVerifiedPair('m-a', '7767517\n1 1\n', new Uint8Array([1, 2, 3, 4]), { source: 'imported', sha256: 'aaa' });
  assert.equal(savedA.cachedInIdb, true);
  assert.deepEqual(fake.txLog.at(-1), { storeNames: ['models_meta', 'models_blobs'], mode: 'readwrite' });

  await store.saveVerifiedPair('m-b', '7767517\n2 2\n', new Uint8Array([5, 6, 7, 8, 9, 10]), { source: 'imported', sha256: 'bbb' });

  // 2. listModels only opens models_meta (and meta) and never opens models_blobs.
  fake.txLog.length = 0;
  const listed = await store.listModels();
  assert.equal(listed.models.length, 2);
  assert.equal(listed.storageUsedBytes, (4 + '7767517\n1 1\n'.length) + (6 + '7767517\n2 2\n'.length));
  assert.equal(fake.txLog.some((entry) => entry.storeNames.includes('models_blobs')), false);
  assert.equal(fake.txLog.some((entry) => entry.storeNames.includes('models_meta')), true);

  // 3. Quota/I/O error aborts transaction atomically without leaving orphaned metadata.
  failBlobPut = true;
  await assert.rejects(
    store.saveVerifiedPair('m-fail', '7767517\n3 3\n', new Uint8Array([1, 1]), { source: 'imported', sha256: 'fff' }),
    { message: 'QuotaExceededError' },
  );
  failBlobPut = false;
  assert.equal(fake.stores.models_meta.has('m-fail'), false);
  assert.equal(fake.stores.models_blobs.has('m-fail'), false);
  assert.equal(store.payloadCache.has('m-fail'), false);

  // 4. deleteModel removes from both stores in one readwrite transaction.
  fake.txLog.length = 0;
  await store.deleteModel('m-a');
  assert.deepEqual(fake.txLog, [{ storeNames: ['models_meta', 'models_blobs'], mode: 'readwrite' }]);
  assert.equal(fake.stores.models_meta.has('m-a'), false);
  assert.equal(fake.stores.models_blobs.has('m-a'), false);
  assert.equal(fake.stores.models_meta.has('m-b'), true);
  assert.equal(fake.stores.models_blobs.has('m-b'), true);

  // 5. clearCache clears both stores in one readwrite transaction while keeping meta intact.
  fake.txLog.length = 0;
  await store.clearCache();
  assert.deepEqual(fake.txLog, [{ storeNames: ['models_meta', 'models_blobs'], mode: 'readwrite' }]);
  assert.equal(fake.stores.models_meta.size, 0);
  assert.equal(fake.stores.models_blobs.size, 0);
  assert.equal(fake.stores.meta.has('remote_manifest'), true);
});

test('UpixRuntime recycles WASM and payloadCache on releaseIdleResources and dispose, and lazily resumes all entry points', async () => {
  const createdBridges = [];
  const disposedBridges = [];
  const origCreate = UpixWasmBridge.create;
  const cachedModule = await globalThis.WebAssembly.compile(MINIMAL_WASM_BYTES);

  const makeMockBridge = (id) => {
    const bridge = {
      id,
      module: cachedModule,
      disposed: false,
      dispose() {
        this.disposed = true;
        this.module = null;
        disposedBridges.push(id);
      },
      getCatalog() {
        return [{ name: 'test-model', short_name: 'test', family: 'compact', scale: 2, scene: 'anime', recommended: true }];
      },
      classifyModel(name) {
        return { short_name: name, family: 'imported', scale: 2, scene: 'custom', recommended: false };
      },
      sha256Hex() {
        return 'deadbeef';
      },
      loadModel() {
        return {
          handle: id,
          meta: { scale_factor: 2, input_channels: 3 },
          dispose() {},
        };
      },
      probeSrMarker() {
        return { model: 'test-model', scale: 2 };
      },
      inferTileCpu(_h, input, w, h, ch, scale) {
        return new Float32Array((w * scale) * (h * scale) * ch);
      },
    };
    createdBridges.push(bridge);
    return bridge;
  };

  let bridgeSeq = 0;
  UpixWasmBridge.create = async () => {
    bridgeSeq += 1;
    return makeMockBridge(bridgeSeq);
  };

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

  const { db, stores } = createFakeIdb();
  const fakeBlob = new globalThis.Blob(['urn:upix:sr:1'], { type: 'image/png' });

  try {
    await withPatchedGlobals(
      {
        Worker: undefined,
        OffscreenCanvas: FakeOffscreenCanvas,
        createImageBitmap: async () => ({ width: 8, height: 8, close() {} }),
        navigator: { hardwareConcurrency: 2 },
        fetch: async () => new globalThis.Response(JSON.stringify({ version: 1, models: [] }), {
          status: 200,
          headers: { 'content-type': 'application/json' },
        }),
      },
      async () => {
        const rt = createUpixRuntime({ idleTimeoutMs: 60_000, hiddenTimeoutMs: 15_000 });
        await rt.init();
        rt.modelStore.dbPromise = Promise.resolve(db);
        rt.modelStore.localDevModels = new Map();
        const cpuBackend = await rt.getCpuBackend();
        const encodeWorker = await rt.getEncodeWorker();

        assert.equal(createdBridges.length, 1);
        assert.equal(rt.wasm.id, 1);
        assert.equal(rt.modelStore.wasm.id, 1);
        assert.equal(encodeWorker.hostBridge.id, 1);
        assert.equal(cpuBackend.hostBridge.id, 1);

        // Seed a model in IndexedDB + payloadCache.
        await rt.modelStore.saveVerifiedPair('test-model', '7767517\n1 1\n', new Uint8Array([1, 2, 3, 4]), { source: 'imported' });
        assert.equal(rt.modelStore.payloadCache.size, 1);
        assert.equal(stores.models_meta.has('test-model'), true);
        assert.equal(stores.models_blobs.has('test-model'), true);

        // Idle teardown disposes WASM, clears initPromise, evicts payloadCache, keeps IDB intact.
        assert.equal(rt.releaseIdleResources(), true);
        assert.equal(rt.wasm, null);
        assert.equal(rt.initPromise, null);
        assert.equal(rt.modelStore.payloadCache.size, 0);
        assert.equal(rt.modelStore.wasm, null);
        assert.equal(rt.encodeWorker.hostBridge, null);
        assert.equal(cpuBackend.hostBridge, null);
        assert.deepEqual(disposedBridges, [1]);
        assert.equal(stores.models_meta.has('test-model'), true);
        assert.equal(stores.models_blobs.has('test-model'), true);

        // 1. probeImage lazily re-instantiates WASM.
        const probed = await rt.probeImage(fakeBlob);
        assert.equal(probed.width, 8);
        assert.equal(rt.wasm.id, 2);
        assert.equal(rt.modelStore.wasm.id, 2);
        assert.equal(rt.encodeWorker.hostBridge.id, 2);
        assert.equal(cpuBackend.hostBridge.id, 2);

        // 2. processImage lazily re-instantiates WASM after idle teardown.
        assert.equal(rt.releaseIdleResources(), true);
        assert.equal(rt.wasm, null);
        const procRes = await rt.processImage(fakeBlob, { backend: 'wasm', modelName: 'test-model' });
        assert.equal(procRes.skipped, true);
        assert.equal(rt.wasm.id, 3);

        // 3. benchmark lazily re-instantiates WASM after idle teardown.
        assert.equal(rt.releaseIdleResources(), true);
        assert.equal(rt.wasm, null);
        const benchRes = await rt.benchmark({ backend: 'wasm', modelName: 'test-model', tileSize: 8, wasmThreads: 1 });
        assert.equal(benchRes.backend, 'wasm');
        assert.equal(benchRes.modelName, 'test-model');
        assert.equal(rt.wasm.id, 4);

        // 4. listModels lazily re-instantiates WASM after idle teardown.
        assert.equal(rt.releaseIdleResources(), true);
        assert.equal(rt.wasm, null);
        const listed = await rt.listModels();
        assert.equal(listed.models.length, 1);
        assert.equal(listed.models[0].installed, true);
        assert.equal(rt.wasm.id, 5);

        // 5. importModelFiles lazily re-instantiates WASM after idle teardown.
        assert.equal(rt.releaseIdleResources(), true);
        assert.equal(rt.wasm, null);
        const imported = await rt.importModelFiles([
          { name: 'custom-x2.param', async text() { return '7767517\n1 1\n'; } },
          { name: 'custom-x2.bin', async arrayBuffer() { return new Uint8Array([5, 6, 7, 8]).buffer; } },
        ]);
        assert.equal(imported.length, 1);
        assert.equal(imported[0].name, 'custom-x2');
        assert.equal(rt.wasm.id, 6);

        // 6. downloadModel lazily re-instantiates WASM after idle teardown.
        assert.equal(rt.releaseIdleResources(), true);
        assert.equal(rt.wasm, null);
        rt.modelStore.localDevModels = new Map([['test-model', { sizeBytes: 4 }]]);
        const downloaded = await rt.downloadModel('test-model');
        assert.equal(downloaded.name, 'test-model');
        assert.equal(rt.wasm.id, 7);

        // 7. dispose() performs the same WASM and payloadCache cleanup (pagehide path).
        assert.equal(rt.modelStore.payloadCache.size, 1);
        rt.dispose();
        assert.equal(rt.wasm, null);
        assert.equal(rt.initPromise, null);
        assert.equal(rt.modelStore.payloadCache.size, 0);
        assert.equal(createdBridges[6].disposed, true);
        assert.equal(stores.models_meta.has('test-model'), true);
        assert.equal(stores.models_blobs.has('test-model'), true);
      },
    );
  } finally {
    UpixWasmBridge.create = origCreate;
    releaseSharedDecodeSurface();
  }
});

test('UpixRuntime protects active model operations from premature idle disposal and discards orphaned init on dispose', async () => {
  const origCreate = UpixWasmBridge.create;
  let releaseInit;
  const bridges = [];

  try {
    // 1. Active listModels/downloadModel prevents releaseIdleResources() from disposing WASM mid-operation.
    let releaseList;
    const rt = createUpixRuntime({ idleTimeoutMs: 60_000, hiddenTimeoutMs: 15_000 });
    const fakeBridge = {
      disposed: false,
      dispose() {
        this.disposed = true;
      },
    };
    rt.wasm = fakeBridge;
    rt.modelStore = {
      payloadCache: new Map([['m1', { name: 'm1' }]]),
      evictPayloadCache() {
        this.payloadCache.clear();
      },
      async listModels() {
        await new Promise((resolve) => { releaseList = resolve; });
        return { models: [], storageUsedBytes: 0 };
      },
    };

    const listPromise = rt.listModels();
    await delay(5);
    assert.equal(rt.releaseIdleResources(), false);
    assert.equal(fakeBridge.disposed, false);
    assert.equal(rt.wasm, fakeBridge);
    assert.equal(rt.modelStore.payloadCache.size, 1);

    releaseList();
    await listPromise;
    assert.equal(rt.releaseIdleResources(), true);
    assert.equal(fakeBridge.disposed, true);
    assert.equal(rt.wasm, null);
    assert.equal(rt.modelStore.payloadCache.size, 0);

    // 2. dispose() during in-flight init() disposes the late-arriving bridge instead of leaking it.
    UpixWasmBridge.create = () => new Promise((resolve) => {
      releaseInit = () => {
        const b = {
          disposed: false,
          dispose() {
            this.disposed = true;
          },
        };
        bridges.push(b);
        resolve(b);
      };
    });

    const rtRace = createUpixRuntime();
    const pendingInit = rtRace.init();
    rtRace.dispose();
    releaseInit();
    await pendingInit;

    assert.equal(bridges.length, 1);
    assert.equal(bridges[0].disposed, true);
    assert.equal(rtRace.wasm, null);
    assert.equal(rtRace.initPromise, null);
  } finally {
    UpixWasmBridge.create = origCreate;
  }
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
