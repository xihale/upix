import test from 'node:test';
import assert from 'node:assert/strict';

import {
  normalizePowerPreference,
  probeWebGpu,
  webGpuAdapterOptions,
} from '../src/runtime/backends/probe.js';
import { WebGpuBackend } from '../src/runtime/backends/webgpu.js';
import { WebNnBackend } from '../src/runtime/backends/webnn.js';
import { createUpixRuntime } from '../src/runtime/index.js';
import { createInitialState, createStore } from '../src/store.js';
import { createActions } from '../src/actions.js';
import { loadLocale } from '../src/i18n/index.js';
import enLocale from '../src/i18n/locales/en.js';
import zhCnLocale from '../src/i18n/locales/zh-CN.js';

function withPatchedGlobals(overrides, fn) {
  const prev = new Map();
  for (const [key, value] of Object.entries(overrides)) {
    const desc = Object.getOwnPropertyDescriptor(globalThis, key);
    prev.set(key, desc);
    if (value === undefined) {
      delete globalThis[key];
    } else {
      Object.defineProperty(globalThis, key, {
        value,
        configurable: true,
        writable: true,
      });
    }
  }
  const restore = () => {
    for (const [key, desc] of prev.entries()) {
      if (desc) {
        Object.defineProperty(globalThis, key, desc);
      } else {
        delete globalThis[key];
      }
    }
  };
  try {
    const result = fn();
    if (result && typeof result.then === 'function') {
      return result.finally(restore);
    }
    restore();
    return result;
  } catch (err) {
    restore();
    throw err;
  }
}

function createFakeGpuEnv() {
  const requests = [];
  const devices = [];
  const fakeNavigator = {
    hardwareConcurrency: 4,
    gpu: {
      async requestAdapter(opts) {
        requests.push(opts);
        const prefTag = opts?.powerPreference ?? 'default';
        return {
          info: { vendor: 'mock', description: `Mock GPU (${prefTag})` },
          features: new Set(['shader-f16']),
          limits: { maxBufferSize: 1024 * 1024, maxStorageBufferBindingSize: 512 * 1024 },
          async requestDevice() {
            const dev = {
              prefTag,
              destroyed: false,
              destroyedBuffers: 0,
              features: new Set(['shader-f16']),
              limits: { maxBufferSize: 1024 * 1024, maxStorageBufferBindingSize: 512 * 1024 },
              lost: new Promise(() => {}),
              createBuffer() {
                return {
                  destroy() {
                    dev.destroyedBuffers += 1;
                  },
                };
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
  return { requests, devices, fakeNavigator };
}

test('normalizePowerPreference and webGpuAdapterOptions normalize omitted and invalid values to default', () => {
  assert.equal(normalizePowerPreference(undefined), 'default');
  assert.equal(normalizePowerPreference(null), 'default');
  assert.equal(normalizePowerPreference(''), 'default');
  assert.equal(normalizePowerPreference('invalid'), 'default');
  assert.equal(normalizePowerPreference('default'), 'default');
  assert.equal(normalizePowerPreference('low-power'), 'low-power');
  assert.equal(normalizePowerPreference('high-performance'), 'high-performance');
  assert.equal(normalizePowerPreference('  LOW-POWER '), 'low-power');

  assert.equal(webGpuAdapterOptions(undefined), undefined);
  assert.equal(webGpuAdapterOptions('default'), undefined);
  assert.deepEqual(webGpuAdapterOptions('low-power'), { powerPreference: 'low-power' });
  assert.deepEqual(webGpuAdapterOptions('high-performance'), { powerPreference: 'high-performance' });
});

test('probeWebGpu omits powerPreference by default and forwards explicit preferences', async () => {
  const { requests, fakeNavigator } = createFakeGpuEnv();

  await withPatchedGlobals({ navigator: fakeNavigator }, async () => {
    const defRes = await probeWebGpu({ eager: true });
    assert.equal(requests.length, 1);
    assert.equal(requests[0], undefined);
    assert.equal(defRes.powerPreference, 'default');
    assert.equal(defRes.deviceName, 'Mock GPU (default)');

    const lowRes = await probeWebGpu({ eager: true, powerPreference: 'low-power' });
    assert.equal(requests.length, 2);
    assert.deepEqual(requests[1], { powerPreference: 'low-power' });
    assert.equal(lowRes.powerPreference, 'low-power');
    assert.equal(lowRes.deviceName, 'Mock GPU (low-power)');

    const highRes = await probeWebGpu({ eager: true, powerPreference: 'high-performance' });
    assert.equal(requests.length, 3);
    assert.deepEqual(requests[2], { powerPreference: 'high-performance' });
    assert.equal(highRes.powerPreference, 'high-performance');
    assert.equal(highRes.deviceName, 'Mock GPU (high-performance)');
  });
});

test('WebGpuBackend.init omits powerPreference by default and re-initializes when powerPreference changes', async () => {
  const { requests, devices, fakeNavigator } = createFakeGpuEnv();

  await withPatchedGlobals(
    {
      navigator: fakeNavigator,
      GPUBufferUsage: { STORAGE: 1, COPY_DST: 2 },
    },
    async () => {
      const backend = new WebGpuBackend();

      await backend.init();
      assert.equal(requests.length, 1);
      assert.equal(requests[0], undefined);
      assert.equal(backend.powerPreference, 'default');
      assert.equal(devices.length, 1);

      // Same preference reuses the existing device.
      await backend.init({ powerPreference: 'default' });
      assert.equal(requests.length, 1);
      assert.equal(devices[0].destroyed, false);

      // Populate pipelines and loadedModel to confirm disposal on powerPreference switch.
      let ownedDestroyed = 0;
      backend.pipelines.set('conv:1:0', { pipeline: {}, bgl: {} });
      backend.loadedModel = {
        name: 'demo',
        wantFp16: true,
        ownedBuffers: [{ destroy() { ownedDestroyed += 1; } }],
        planCache: new Map(),
      };

      await backend.init({ powerPreference: 'high-performance' });
      assert.equal(devices[0].destroyed, true);
      assert.equal(ownedDestroyed, 1);
      assert.equal(backend.pipelines.size, 0);
      assert.equal(backend.loadedModel, null);
      assert.equal(requests.length, 2);
      assert.deepEqual(requests[1], { powerPreference: 'high-performance' });
      assert.equal(backend.powerPreference, 'high-performance');

      backend.dispose();
      assert.equal(devices[1].destroyed, true);
      assert.equal(backend.powerPreference, null);
    },
  );
});

test('WebGpuBackend.runTiles and benchmarkTile re-initialize device when powerPreference changes', async () => {
  const { requests, devices, fakeNavigator } = createFakeGpuEnv();

  await withPatchedGlobals(
    {
      navigator: fakeNavigator,
      GPUBufferUsage: { STORAGE: 1, COPY_DST: 2 },
    },
    async () => {
      const backend = new WebGpuBackend();
      const fakeWasmBridge = {
        loadModel() {
          return {
            meta: { scale_factor: 2, input_channels: 3, layers: [] },
            getWeightsView() { return new Float32Array(0); },
            dispose() {},
          };
        },
      };
      const modelPayload = { name: 'synth', paramText: '', binBytes: new Uint8Array(0) };

      // Stub prepareModel's heavy shader/graph work while preserving real init() lifecycle.
      const origPrepare = backend.prepareModel.bind(backend);
      backend.prepareModel = async (wasmBridge, payload, preferFp16, powerPreference) => {
        await backend.init({ powerPreference });
        if (!backend.loadedModel) {
          backend.loadedModel = {
            name: payload.name,
            wantFp16: preferFp16,
            ownedBuffers: [],
            planCache: new Map(),
          };
        }
        return backend.loadedModel;
      };
      backend.inferTileGpu = async () => new Float32Array(4);

      assert.equal(typeof origPrepare, 'function');

      await backend.runTiles({
        wasmBridge: fakeWasmBridge,
        modelPayload,
        regions: [],
        extractTile: () => new Float32Array(0),
        channels: 3,
        powerPreference: 'low-power',
      });
      assert.equal(requests.length, 1);
      assert.deepEqual(requests[0], { powerPreference: 'low-power' });
      assert.equal(devices[0].destroyed, false);

      await backend.runTiles({
        wasmBridge: fakeWasmBridge,
        modelPayload,
        regions: [],
        extractTile: () => new Float32Array(0),
        channels: 3,
        powerPreference: 'high-performance',
      });
      assert.equal(devices[0].destroyed, true);
      assert.equal(requests.length, 2);
      assert.deepEqual(requests[1], { powerPreference: 'high-performance' });

      await backend.benchmarkTile({
        wasmBridge: fakeWasmBridge,
        modelPayload,
        tileSize: 16,
        channels: 3,
        powerPreference: 'low-power',
      });
      assert.equal(devices[1].destroyed, true);
      assert.equal(requests.length, 3);
      assert.deepEqual(requests[2], { powerPreference: 'low-power' });

      await backend.benchmarkTile({
        wasmBridge: fakeWasmBridge,
        modelPayload,
        tileSize: 16,
        channels: 3,
        powerPreference: 'high-performance',
      });
      assert.equal(devices[2].destroyed, true);
      assert.equal(requests.length, 4);
      assert.deepEqual(requests[3], { powerPreference: 'high-performance' });

      backend.dispose();
    },
  );
});

test('UpixRuntime.getCapabilities refreshes cached WebGPU metadata when powerPreference changes', async () => {
  const { requests, fakeNavigator } = createFakeGpuEnv();

  await withPatchedGlobals({ navigator: fakeNavigator }, async () => {
    const rt = createUpixRuntime();
    rt.wasm = {};
    rt.init = async () => rt;

    const capsDefault = await rt.getCapabilities({ probeGpu: true });
    assert.equal(requests.length, 1);
    assert.equal(requests[0], undefined);
    assert.equal(capsDefault.webgpu.deviceName, 'Mock GPU (default)');

    // Repeated call with same powerPreference uses cache.
    const capsDefaultAgain = await rt.getCapabilities({ probeGpu: true, powerPreference: 'default' });
    assert.equal(requests.length, 1);
    assert.equal(capsDefaultAgain.webgpu.deviceName, 'Mock GPU (default)');

    // Different powerPreference refreshes cached WebGPU metadata.
    const capsPerf = await rt.getCapabilities({ probeGpu: true, powerPreference: 'high-performance' });
    assert.equal(requests.length, 2);
    assert.deepEqual(requests[1], { powerPreference: 'high-performance' });
    assert.equal(capsPerf.webgpu.deviceName, 'Mock GPU (high-performance)');
    assert.equal(capsPerf.webgpu.powerPreference, 'high-performance');

    rt.dispose();
  });
});

test('WebNnBackend.getContext, runTiles, and benchmarkTile default powerPreference to default', async () => {
  const contextCalls = [];
  class MockMLGraphBuilder {}
  const fakeNavigator = {
    ml: {
      async createContext(opts) {
        contextCalls.push(opts);
        return { destroy() {} };
      },
    },
  };

  await withPatchedGlobals(
    {
      navigator: fakeNavigator,
      MLGraphBuilder: MockMLGraphBuilder,
    },
    async () => {
      const backend = new WebNnBackend();
      await backend.getContext();
      assert.deepEqual(contextCalls[0], { deviceType: 'gpu', powerPreference: 'default' });

      // Stub model parsing and inference to verify runTiles & benchmarkTile defaults.
      backend.ensureModelParsed = () => ({ meta: { scale_factor: 2 } });
      backend.inferTileWebNn = async () => new Float32Array(4);

      await backend.runTiles({
        wasmBridge: {},
        modelPayload: { name: 'demo' },
        regions: [],
        extractTile: () => new Float32Array(0),
        channels: 3,
        deviceType: 'cpu',
      });
      assert.deepEqual(contextCalls[1], { deviceType: 'cpu', powerPreference: 'default' });

      await backend.benchmarkTile({
        wasmBridge: {},
        modelPayload: { name: 'demo' },
        tileSize: 8,
        channels: 3,
        deviceType: 'npu',
      });
      assert.deepEqual(contextCalls[2], { deviceType: 'npu', powerPreference: 'default' });

      backend.dispose();
    },
  );
});

test('UpixRuntime.benchmark defaults powerPreference to default and preserves legacy webnnPower aliases', async () => {
  const gpuCalls = [];
  const nnCalls = [];
  const rt = createUpixRuntime();
  rt.init = async () => rt;
  rt.wasm = {};
  rt.modelStore = {
    async listModels() { return { models: [] }; },
  };
  rt.getModelBriefMeta = () => ({ scale: 2, modelChannels: 3, binLen: 0 });
  rt.getWebGpuBackend = async () => ({
    async benchmarkTile(opts) {
      gpuCalls.push(opts.powerPreference);
      return { avgTileMs: 10, deviceName: 'Mock GPU' };
    },
  });
  rt.getWebNnBackend = async () => ({
    async benchmarkTile(opts) {
      nnCalls.push(opts.powerPreference);
      return { avgTileMs: 10, deviceName: 'WebNN (GPU)' };
    },
  });

  await rt.benchmark({ backend: 'webgpu' });
  await rt.benchmark({ backend: 'webgpu', powerPreference: 'low-power' });
  await rt.benchmark({ backend: 'webgpu', webnnPower: 'high-performance' });
  await rt.benchmark({ backend: 'webnn' });
  await rt.benchmark({ backend: 'webnn', webnnPowerPreference: 'low-power' });

  assert.deepEqual(gpuCalls, ['default', 'low-power', 'high-performance']);
  assert.deepEqual(nnCalls, ['default', 'low-power']);
  rt.dispose();
});

test('UpixRuntime.processImage defaults powerPreference to default and forwards aliases to WebGPU and WebNN', async () => {
  const gpuCalls = [];
  const nnCalls = [];
  const fakeBlob = new globalThis.Blob([new Uint8Array([1, 2, 3, 4])], { type: 'image/png' });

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

  await withPatchedGlobals(
    {
      OffscreenCanvas: FakeOffscreenCanvas,
      createImageBitmap: async () => ({ width: 4, height: 4, close() {} }),
    },
    async () => {
      const rt = createUpixRuntime();
      rt.init = async () => rt;
      rt.wasm = {
        probeSrMarker: () => null,
        pinImageU8: () => ({
          extractTile: () => new Float32Array(4 * 4 * 3),
          dispose() {},
        }),
        computeTileLayout: () => [{ x: 0, y: 0, width: 4, height: 4 }],
        createBlendSession: () => ({
          addTile() {},
          finalizeToU8: () => new Uint8Array(8 * 8 * 3),
          dispose() {},
        }),
        buildSrXmp: () => '',
        encodePng: () => new Uint8Array([137, 80, 78, 71]),
      };
      rt.resolveModelPayload = async () => ({
        name: 'mock-x2',
        paramText: '',
        binBytes: new Uint8Array(0),
      });
      rt.getModelBriefMeta = () => ({ scale: 2, modelChannels: 3, binLen: 0 });
      rt.getCapabilities = async () => ({
        webgpu: { available: true, probed: true, deviceName: 'Mock GPU' },
        wasm: { available: true },
        webnn: {
          available: true,
          probed: true,
          features: { webnnDevices: { gpu: true, npu: false, cpu: true } },
        },
      });
      rt.getWebGpuBackend = async () => ({
        async runTiles(opts) {
          gpuCalls.push(opts.powerPreference);
          return { deviceName: 'Mock GPU' };
        },
      });
      rt.getWebNnBackend = async () => ({
        async runTiles(opts) {
          nnCalls.push(opts.powerPreference);
          return { deviceName: 'WebNN (GPU)' };
        },
      });

      await rt.processImage(fakeBlob, { backend: 'webgpu', modelName: 'mock-x2', outputFormat: 'png' });
      await rt.processImage(fakeBlob, {
        backend: 'webgpu',
        modelName: 'mock-x2',
        outputFormat: 'png',
        powerPreference: 'low-power',
      });
      await rt.processImage(fakeBlob, {
        backend: 'webgpu',
        modelName: 'mock-x2',
        outputFormat: 'png',
        webnnPower: 'high-performance',
      });
      await rt.processImage(fakeBlob, { backend: 'webnn', modelName: 'mock-x2', outputFormat: 'png' });
      await rt.processImage(fakeBlob, {
        backend: 'webnn',
        modelName: 'mock-x2',
        outputFormat: 'png',
        webnnPowerPreference: 'low-power',
      });

      assert.deepEqual(gpuCalls, ['default', 'low-power', 'high-performance']);
      assert.deepEqual(nnCalls, ['default', 'low-power']);
      rt.dispose();
    },
  );
});

test('store persists gpuPower with default and migrates legacy webnnPower from upix.web.settings.v1', () => {
  const makeStorage = (initial = {}) => {
    const map = new Map(Object.entries(initial));
    return {
      getItem: (k) => (map.has(k) ? map.get(k) : null),
      setItem: (k, v) => { map.set(k, String(v)); },
      removeItem: (k) => { map.delete(k); },
    };
  };

  // Fresh storage defaults to 'default'.
  withPatchedGlobals({ localStorage: makeStorage() }, () => {
    const state = createInitialState();
    assert.equal(state.settings.gpuPower, 'default');
  });

  // Legacy webnnPower migrates when gpuPower is absent.
  withPatchedGlobals(
    {
      localStorage: makeStorage({
        'upix.web.settings.v1': JSON.stringify({ backend: 'webgpu', webnnPower: 'high-performance' }),
      }),
    },
    () => {
      const state = createInitialState();
      assert.equal(state.settings.gpuPower, 'high-performance');
    },
  );

  // New gpuPower takes precedence over legacy webnnPower.
  withPatchedGlobals(
    {
      localStorage: makeStorage({
        'upix.web.settings.v1': JSON.stringify({ gpuPower: 'low-power', webnnPower: 'high-performance' }),
      }),
    },
    () => {
      const state = createInitialState();
      assert.equal(state.settings.gpuPower, 'low-power');
    },
  );

  // Invalid legacy value normalizes to 'default'.
  withPatchedGlobals(
    {
      localStorage: makeStorage({
        'upix.web.settings.v1': JSON.stringify({ webnnPower: 'turbo' }),
      }),
    },
    () => {
      const state = createInitialState();
      assert.equal(state.settings.gpuPower, 'default');
    },
  );
});

test('backend sheet shows power control for auto/webgpu/webnn, hides it for wasm, and shows device only for webnn', async () => {
  await loadLocale('en');

  class FakeNode {
    constructor(tag = '') {
      this.tagName = tag.toUpperCase();
      this.parentNode = null;
      this.children = [];
      this.attrs = {};
      this.listeners = new Map();
      this.dataset = {};
      this.style = { setProperty() {} };
      this.className = '';
      this.textContent = '';
      this.hidden = false;
      this.disabled = false;
      this.title = '';
      if (this.tagName === 'TEMPLATE') {
        this.content = { firstChild: new FakeNode('svg') };
      }
      this.classList = {
        _set: new Set(),
        add: (...cls) => cls.forEach((c) => this.classList._set.add(c)),
        contains: (c) => this.classList._set.has(c),
        toggle: (c, force) => {
          if (force) this.classList._set.add(c);
          else this.classList._set.delete(c);
        },
      };
    }
    cloneNode() { return new FakeNode(this.tagName); }
    get firstElementChild() { return this.children[0] ?? null; }
    get nextElementSibling() { return null; }
    append(...nodes) {
      for (const n of nodes) {
        if (n instanceof FakeNode) n.parentNode = this;
        this.children.push(n);
      }
    }
    replaceChildren(...nodes) {
      for (const c of this.children) {
        if (c instanceof FakeNode) c.parentNode = null;
      }
      this.children = [];
      this.append(...nodes);
    }
    insertBefore(node) { this.append(node); }
    remove() {
      if (!this.parentNode) return;
      const idx = this.parentNode.children.indexOf(this);
      if (idx >= 0) this.parentNode.children.splice(idx, 1);
      this.parentNode = null;
    }
    setAttribute(k, v) { this.attrs[k] = String(v); }
    getAttribute(k) { return this.attrs[k] ?? null; }
    removeAttribute(k) { delete this.attrs[k]; }
    addEventListener(type, fn) {
      const list = this.listeners.get(type) ?? [];
      list.push(fn);
      this.listeners.set(type, list);
    }
    querySelector(sel) {
      const all = this.querySelectorAll(sel);
      return all[0] ?? null;
    }
    querySelectorAll(sel) {
      const out = [];
      const match = (n) => {
        if (!(n instanceof FakeNode)) return false;
        if (sel.startsWith('.')) {
          return n.className.split(/\s+/).includes(sel.slice(1));
        }
        return n.tagName === sel.toUpperCase();
      };
      const walk = (node) => {
        for (const child of node.children) {
          if (match(child)) out.push(child);
          if (child instanceof FakeNode) walk(child);
        }
      };
      walk(this);
      return out;
    }
    click() {
      for (const fn of this.listeners.get('click') ?? []) {
        fn({ currentTarget: this, target: this, preventDefault() {} });
      }
    }
  }

  const body = new FakeNode('body');
  const fakeDocument = {
    body,
    documentElement: new FakeNode('html'),
    createElement: (tag) => new FakeNode(tag),
    createElementNS: (_ns, tag) => new FakeNode(tag),
    createTextNode: (str) => {
      const n = new FakeNode('#text');
      n.textContent = str;
      return n;
    },
    getElementById: () => null,
    querySelector: () => null,
  };

  await withPatchedGlobals(
    {
      Node: FakeNode,
      document: fakeDocument,
      window: {
        addEventListener() {},
        matchMedia: () => ({ matches: false }),
      },
      location: { hash: '#workbench' },
      history: { replaceState() {} },
      ResizeObserver: class { observe() {} disconnect() {} },
      requestAnimationFrame: () => 0,
    },
    async () => {
      const { mountShell } = await import('../src/ui/shell.js');
      const store = createStore({
        tab: 'workbench',
        theme: 'system',
        localePref: 'en',
        locale: 'en',
        caps: {
          webgpu: { available: true, deviceName: 'Mock GPU' },
          wasm: { available: true, features: { autoThreads: 4 } },
          webnn: { available: true, features: { webnnDevices: { gpu: true, npu: false, cpu: true } } },
        },
        capsLoading: false,
        bootError: '',
        bootErrorDetail: '',
        bootRetrying: false,
        progress: null,
        settings: { backend: 'auto', gpuPower: 'default', webnnDevice: 'gpu' },
      });
      const patches = [];
      const actions = {
        setSettings: (patch) => {
          patches.push(patch);
          store.set((s) => ({ settings: { ...s.settings, ...patch } }));
        },
        retryInit: () => {},
      };

      mountShell({
        root: new FakeNode('div'),
        store,
        actions,
        toastHost: new FakeNode('div'),
      });

      const dialog = body.children.find((n) => n.tagName === 'DIALOG');
      assert.ok(dialog, 'expected backend sheet dialog');
      const sheetBody = dialog.querySelector('.sheet-body');
      assert.ok(sheetBody, 'expected .sheet-body');

      // sheetBody children: [sheetSeg, sheetNote, webnnRows, powerField]
      const webnnRows = sheetBody.children.find((n) => n.className.includes('sub-group'));
      const powerField = sheetBody.children.find((n) => n.className.includes('field-stack'));
      assert.ok(webnnRows, 'expected webnnRows');
      assert.ok(powerField, 'expected powerField outside webnnRows');

      // Check aria-label on power segmented control does not say WebNN.
      const powerSeg = powerField.querySelector('.seg');
      assert.equal(powerSeg.getAttribute('aria-label'), enLocale.sheet.gpuPowerLabel);
      assert.ok(!powerSeg.getAttribute('aria-label').toLowerCase().includes('webnn'));

      // auto: power visible, webnnRows hidden
      assert.equal(webnnRows.hidden, true);
      assert.equal(powerField.hidden, false);

      // webgpu: power visible, webnnRows hidden
      store.set((s) => ({ settings: { ...s.settings, backend: 'webgpu' } }));
      assert.equal(webnnRows.hidden, true);
      assert.equal(powerField.hidden, false);

      // webnn: both device (webnnRows) and power visible
      store.set((s) => ({ settings: { ...s.settings, backend: 'webnn' } }));
      assert.equal(webnnRows.hidden, false);
      assert.equal(powerField.hidden, false);

      // wasm: both hidden
      store.set((s) => ({ settings: { ...s.settings, backend: 'wasm' } }));
      assert.equal(webnnRows.hidden, true);
      assert.equal(powerField.hidden, true);

      // Selecting 'high-performance' updates settings.gpuPower
      store.set((s) => ({ settings: { ...s.settings, backend: 'webgpu' } }));
      const perfBtn = powerField.querySelectorAll('.seg-btn').find((b) => b.dataset.value === 'high-performance');
      assert.ok(perfBtn, 'expected Perf button in power segmented control');
      perfBtn.click();
      assert.deepEqual(patches[patches.length - 1], { gpuPower: 'high-performance' });
    },
  );
});

test('actions forwards settings.gpuPower to refreshCaps and benchmark', async () => {
  const capCalls = [];
  const benchCalls = [];
  const runtime = {
    getCapabilities: async (opts) => {
      capCalls.push(opts);
      return {
        webgpu: { available: true, probed: true, powerPreference: opts.powerPreference },
        wasm: { available: true },
        webnn: { available: false, probed: true, features: { webnnDevices: { gpu: false, npu: false, cpu: false } } },
      };
    },
    benchmark: async (opts) => {
      benchCalls.push(opts);
      return { avgTileMs: 12, tilesPerSec: 83, mpixPerSec: 1.3, deviceName: 'Mock GPU' };
    },
  };

  const store = createStore({
    tab: 'workbench',
    caps: {
      webgpu: { available: true, probed: true },
      wasm: { available: true },
      webnn: { available: false, probed: true, features: { webnnDevices: { gpu: false, npu: false, cpu: false } } },
    },
    capsLoading: false,
    lab: { webnn: {}, bench: null },
    settings: {
      backend: 'webgpu',
      gpuPower: 'low-power',
      webnnDevice: 'gpu',
      modelName: '',
      preferFp16: true,
      wasmThreads: 'auto',
    },
    locale: 'en',
  });
  const actions = createActions({ runtime, store, toast: () => {} });

  await actions.refreshCaps({ probeGpu: true });
  assert.equal(capCalls[0].powerPreference, 'low-power');

  await actions.runBenchmark(128);
  assert.ok(benchCalls.length >= 1);
  assert.equal(benchCalls[0].powerPreference, 'low-power');
});

test('en.js and zh-CN.js locale keys remain in exact parity', () => {
  const collectKeys = (obj, prefix = '') => {
    const keys = [];
    for (const [k, v] of Object.entries(obj)) {
      const full = prefix ? `${prefix}.${k}` : k;
      if (v && typeof v === 'object' && !Array.isArray(v)) {
        keys.push(...collectKeys(v, full));
      } else {
        keys.push(full);
      }
    }
    return keys.sort();
  };

  assert.deepEqual(collectKeys(enLocale), collectKeys(zhCnLocale));
  assert.equal(typeof enLocale.sheet.gpuPowerLabel, 'string');
  assert.equal(typeof zhCnLocale.sheet.gpuPowerLabel, 'string');
  assert.equal('webnnPowerLabel' in enLocale.sheet, false);
  assert.equal('webnnPowerLabel' in zhCnLocale.sheet, false);
});
