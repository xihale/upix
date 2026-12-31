import assert from 'node:assert/strict';
import test from 'node:test';

import {
  probeWebNn,
  probeWebNnDevice,
  supportsWebNnFp16,
} from '../src/runtime/backends/probe.js';
import {
  WebNnBackend,
  cropHwc,
  encodeFloat16Buffer,
  f32ToF16Bits,
} from '../src/runtime/backends/webnn.js';

async function withPatchedGlobals(overrides, fn) {
  const prev = new Map();
  for (const [key, value] of Object.entries(overrides)) {
    prev.set(key, Object.getOwnPropertyDescriptor(globalThis, key));
    Object.defineProperty(globalThis, key, {
      configurable: true,
      writable: true,
      value,
    });
  }
  try {
    return await fn();
  } finally {
    for (const [key, desc] of prev.entries()) {
      if (desc) {
        Object.defineProperty(globalThis, key, desc);
      } else {
        delete globalThis[key];
      }
    }
  }
}

function makeFp16OpSupportLimits(overrides = {}) {
  return {
    preferredInputLayout: 'nhwc',
    input: { dataTypes: ['float32', 'float16'] },
    constant: { dataTypes: ['float32', 'float16'] },
    cast: {
      input: { dataTypes: ['float32', 'float16'] },
      output: { dataTypes: ['float32', 'float16'] },
    },
    conv2d: {
      input: { dataTypes: ['float32', 'float16'] },
      filter: { dataTypes: ['float32', 'float16'] },
      bias: { dataTypes: ['float32', 'float16'] },
      output: { dataTypes: ['float32', 'float16'] },
    },
    add: {
      a: { dataTypes: ['float32', 'float16'] },
      b: { dataTypes: ['float32', 'float16'] },
      output: { dataTypes: ['float32', 'float16'] },
    },
    mul: {
      a: { dataTypes: ['float32', 'float16'] },
      b: { dataTypes: ['float32', 'float16'] },
      output: { dataTypes: ['float32', 'float16'] },
    },
    transpose: {
      input: { dataTypes: ['float32', 'float16'] },
      output: { dataTypes: ['float32', 'float16'] },
    },
    ...overrides,
  };
}

function makeFp32OnlyOpSupportLimits() {
  return {
    preferredInputLayout: 'nchw',
    input: { dataTypes: ['float32'] },
    constant: { dataTypes: ['float32'] },
    cast: {
      input: { dataTypes: ['float32'] },
      output: { dataTypes: ['float32'] },
    },
    conv2d: {
      input: { dataTypes: ['float32'] },
      filter: { dataTypes: ['float32'] },
      output: { dataTypes: ['float32'] },
    },
    add: { a: { dataTypes: ['float32'] }, b: { dataTypes: ['float32'] } },
    mul: { a: { dataTypes: ['float32'] }, b: { dataTypes: ['float32'] } },
  };
}

function createMockBuilderClass({
  failFp16Build = false,
  recordedBuilds = [],
} = {}) {
  return class MockMLGraphBuilder {
    constructor(context) {
      this.context = context;
      this.ops = [];
      this.inputs = [];
      this.constants = [];
      this.casts = [];
      this.hasFp16Nodes = false;
    }

    _node(kind, dataType, extra = {}) {
      const node = { kind, dataType, ...extra };
      this.ops.push(node);
      if (dataType === 'float16') {
        this.hasFp16Nodes = true;
      }
      return node;
    }

    input(name, desc) {
      const node = this._node('input', desc.dataType, { name, shape: desc.shape });
      this.inputs.push(node);
      return node;
    }

    constant(desc, buffer) {
      const node = this._node('constant', desc.dataType, { shape: desc.shape, buffer });
      this.constants.push(node);
      return node;
    }

    cast(x, targetType) {
      const node = this._node('cast', targetType, { from: x.dataType, to: targetType, input: x });
      this.casts.push(node);
      return node;
    }

    transpose(x, opts) {
      return this._node('transpose', x.dataType, { input: x, opts });
    }

    conv2d(x, w, opts) {
      assert.equal(x.dataType, w.dataType, 'conv2d input and filter dataType must match');
      if (opts?.bias) {
        assert.equal(x.dataType, opts.bias.dataType, 'conv2d bias dataType must match');
      }
      return this._node('conv2d', x.dataType, { input: x, weight: w, opts });
    }

    add(a, b) {
      assert.equal(a.dataType, b.dataType, 'add operands must match dataType');
      return this._node('add', a.dataType, { a, b });
    }

    sub(a, b) {
      assert.equal(a.dataType, b.dataType, 'sub operands must match dataType');
      return this._node('sub', a.dataType, { a, b });
    }

    mul(a, b) {
      assert.equal(a.dataType, b.dataType, 'mul operands must match dataType');
      return this._node('mul', a.dataType, { a, b });
    }

    div(a, b) {
      assert.equal(a.dataType, b.dataType, 'div operands must match dataType');
      return this._node('div', a.dataType, { a, b });
    }

    clamp(x, opts) {
      return this._node('clamp', x.dataType, { input: x, opts });
    }

    exp(x) {
      return this._node('exp', x.dataType, { input: x });
    }

    log(x) {
      return this._node('log', x.dataType, { input: x });
    }

    tanh(x) {
      return this._node('tanh', x.dataType, { input: x });
    }

    greater(a, b) {
      assert.equal(a.dataType, b.dataType, 'greater operands must match dataType');
      return this._node('greater', 'uint8', { a, b });
    }

    where(cond, tVal, fVal) {
      assert.equal(tVal.dataType, fVal.dataType, 'where branches must match dataType');
      return this._node('where', tVal.dataType, { cond, tVal, fVal });
    }

    reshape(x, shape) {
      return this._node('reshape', x.dataType, { input: x, shape });
    }

    reduceMean(x, opts) {
      return this._node('reduceMean', x.dataType, { input: x, opts });
    }

    sqrt(x) {
      return this._node('sqrt', x.dataType, { input: x });
    }

    relu(x) {
      return this._node('relu', x.dataType, { input: x });
    }

    resample2d(x, opts) {
      return this._node('resample2d', x.dataType, { input: x, opts });
    }

    async build(outputs) {
      const record = {
        inputs: this.inputs,
        constants: this.constants,
        casts: this.casts,
        ops: this.ops,
        output: outputs.output,
        hasFp16Nodes: this.hasFp16Nodes,
      };
      recordedBuilds.push(record);
      if (failFp16Build && this.hasFp16Nodes) {
        throw new Error('Mock FP16 graph build failed');
      }
      return { mockGraph: true, record };
    }
  };
}

function createMockParsedModel({ withMish = false, withGroupNorm = false } = {}) {
  // Weights layout:
  // [0..26]: 3x3x3x1 conv weights (27 floats)
  // [27..29]: 3 bias floats
  // [30..32]: 3 gamma floats (group_norm)
  // [33..35]: 3 beta floats (group_norm)
  const weights = new Float32Array(36);
  for (let i = 0; i < 27; i += 1) weights[i] = (i % 5) * 0.25 - 0.5;
  weights[27] = 0.1;
  weights[28] = 0.2;
  weights[29] = 0.3;
  weights[30] = 1.0;
  weights[31] = 1.0;
  weights[32] = 1.0;
  weights[33] = 0.0;
  weights[34] = 0.0;
  weights[35] = 0.0;

  const layers = [
    { op: { op: 'input' }, bottoms: [], tops: [0] },
    {
      op: {
        op: 'convolution',
        num_input: 3,
        num_output: 3,
        kernel_w: 3,
        kernel_h: 3,
        stride_w: 1,
        stride_h: 1,
        dilation_w: 1,
        dilation_h: 1,
        pad_left: 1,
        pad_right: 1,
        pad_top: 1,
        pad_bottom: 1,
        group: 1,
        bias_term: 1,
        activation_type: withMish ? 5 : 1,
        activation_params: [],
        weight: { offset: 0, len: 27 },
        bias: { offset: 27, len: 3 },
      },
      bottoms: [0],
      tops: [1],
    },
  ];
  let lastBlob = 1;
  if (withGroupNorm) {
    layers.push({
      op: {
        op: 'group_norm',
        group: 1,
        eps: 1e-5,
        affine: 1,
        gamma: { offset: 30, len: 3 },
        beta: { offset: 33, len: 3 },
      },
      bottoms: [lastBlob],
      tops: [lastBlob + 1],
    });
    lastBlob += 1;
  }
  layers.push({
    op: {
      op: 'binary_op',
      op_type: 0,
      with_scalar: 1,
      scalar: 0.5,
    },
    bottoms: [lastBlob],
    tops: [lastBlob + 1],
  });
  lastBlob += 1;
  layers.push({
    op: {
      op: 'interp',
      resize_type: 1,
      width_scale: 2,
      height_scale: 2,
      output_width: 0,
      output_height: 0,
    },
    bottoms: [lastBlob],
    tops: [lastBlob + 1],
  });
  lastBlob += 1;

  return {
    name: 'mock-sr-x2',
    meta: {
      scale_factor: 2,
      prepadding: 0,
      input_align: 1,
      blob_count: lastBlob + 1,
      input_blob: 0,
      output_blob: lastBlob,
      layers,
    },
    weights,
  };
}

function createMockMlContext({
  opSupportLimits = makeFp16OpSupportLimits(),
  oneArgReadOnly = false,
  scale = 2,
  events = [],
} = {}) {
  const NativeFloat32Array = globalThis.Float32Array;
  let nextTensorId = 0;
  const createdTensors = [];
  const tensorData = new Map();
  const readTensorCalls = [];
  const dispatchMap = new Map();

  const context = {
    opSupportLimits: () => opSupportLimits,
    async createTensor(desc) {
      const tensor = { id: `t${nextTensorId}`, desc, destroyed: false, destroy() { this.destroyed = true; } };
      nextTensorId += 1;
      createdTensors.push(tensor);
      return tensor;
    },
    writeTensor(tensor, data) {
      // Snapshot synchronously like real WebNN writeTensor.
      const copy = new NativeFloat32Array(data.buffer, data.byteOffset, data.byteLength / 4).slice();
      tensorData.set(tensor.id, copy);
      events.push(`writeTensor:${tensor.id}:${copy[0]}`);
    },
    dispatch(_graph, inputs, outputs) {
      const inData = tensorData.get(inputs.input.id);
      const outDesc = outputs.output.desc;
      const outH = outDesc.shape[1];
      const outW = outDesc.shape[2];
      const outC = outDesc.shape[3];
      const out = new NativeFloat32Array(outH * outW * outC);
      const inH = inputs.input.desc.shape[1];
      const inW = inputs.input.desc.shape[2];
      // Nearest-neighbor 2x upscale of input HWC so crop tests can verify exact pixel values.
      for (let oy = 0; oy < outH; oy += 1) {
        const iy = Math.min(inH - 1, Math.floor(oy / scale));
        for (let ox = 0; ox < outW; ox += 1) {
          const ix = Math.min(inW - 1, Math.floor(ox / scale));
          for (let c = 0; c < outC; c += 1) {
            out[(oy * outW + ox) * outC + c] = inData[(iy * inW + ix) * outC + c] + 100;
          }
        }
      }
      dispatchMap.set(outputs.output.id, out);
      events.push(`dispatch:${inputs.input.id}->${outputs.output.id}`);
    },
    readTensor(tensor, dstBuf) {
      readTensorCalls.push({ tensorId: tensor.id, argCount: arguments.length, dstBuf });
      events.push(`readTensor:${tensor.id}:args=${arguments.length}`);
      if (oneArgReadOnly && arguments.length >= 2) {
        return Promise.reject(new TypeError('readTensor expects 1 argument'));
      }
      const produced = dispatchMap.get(tensor.id);
      return new Promise((resolve) => {
        globalThis.queueMicrotask(() => {
          if (arguments.length >= 2 && dstBuf) {
            dstBuf.set(produced);
            resolve(undefined);
          } else {
            resolve(produced.slice().buffer);
          }
        });
      });
    },
    destroy() {},
  };

  return { context, createdTensors, readTensorCalls };
}

test('supportsWebNnFp16, probeWebNnDevice, and probeWebNn report fp16 capability from opSupportLimits', async () => {
  assert.equal(supportsWebNnFp16(null), false);
  assert.equal(supportsWebNnFp16({}), false);
  assert.equal(supportsWebNnFp16({ opSupportLimits: () => makeFp32OnlyOpSupportLimits() }), false);
  assert.equal(supportsWebNnFp16({ opSupportLimits: () => makeFp16OpSupportLimits() }), true);
  assert.equal(
    supportsWebNnFp16({
      opSupportLimits: () => makeFp16OpSupportLimits({
        cast: { input: { dataTypes: ['float32'] }, output: { dataTypes: ['float32'] } },
      }),
    }),
    false,
  );

  class MockMLGraphBuilder {}
  const fakeNav = {
    ml: {
      async createContext({ deviceType }) {
        if (deviceType === 'gpu') {
          return { opSupportLimits: () => makeFp16OpSupportLimits(), destroy() {} };
        }
        if (deviceType === 'cpu') {
          return { opSupportLimits: () => makeFp32OnlyOpSupportLimits(), destroy() {} };
        }
        throw new Error('NPU not supported');
      },
    },
  };

  await withPatchedGlobals({ navigator: fakeNav, MLGraphBuilder: MockMLGraphBuilder }, async () => {
    const gpuRes = await probeWebNnDevice('gpu');
    assert.deepEqual(gpuRes, { available: true, fp16: true });

    const cpuRes = await probeWebNnDevice('cpu');
    assert.deepEqual(cpuRes, { available: true, fp16: false });

    const npuRes = await probeWebNnDevice('npu');
    assert.equal(npuRes.available, false);
    assert.equal(npuRes.fp16, false);

    // Incremental probe: CPU first (no fp16), then GPU (has fp16).
    const cpuOnly = await probeWebNn({ eager: true, devices: ['cpu'] });
    assert.equal(cpuOnly.features.fp16, false);
    assert.deepEqual(cpuOnly.features.webnnDeviceFp16, { gpu: null, npu: null, cpu: false });

    const full = await probeWebNn({ eager: true, existing: cpuOnly });
    assert.equal(full.features.fp16, true);
    assert.deepEqual(full.features.webnnDeviceFp16, { gpu: true, npu: false, cpu: false });
  });
});

test('encodeFloat16Buffer encodes IEEE 754 binary16 with and without native Float16Array', async () => {
  const src = new Float32Array([0.0, -0.0, 1.0, -2.0, 0.5, 65504.0]);
  // Verify exact scalar IEEE 754 half bit patterns
  assert.equal(f32ToF16Bits(0.0), 0x0000);
  assert.equal(f32ToF16Bits(-0.0), 0x8000);
  assert.equal(f32ToF16Bits(1.0), 0x3c00);
  assert.equal(f32ToF16Bits(-2.0), 0xc000);
  assert.equal(f32ToF16Bits(0.5), 0x3800);
  assert.equal(f32ToF16Bits(65504.0), 0x7bff);

  await withPatchedGlobals({ Float16Array: undefined }, async () => {
    const encoded = encodeFloat16Buffer(src);
    assert.ok(encoded instanceof Uint16Array);
    assert.deepEqual(Array.from(encoded), [0x0000, 0x8000, 0x3c00, 0xc000, 0x3800, 0x7bff]);
  });
});

test('compileGraphForShape lowers weights and constants to float16 with boundary casts and FP32-safe mish/group_norm', async () => {
  const recordedBuilds = [];
  const MockMLGraphBuilder = createMockBuilderClass({ recordedBuilds });
  const { context, createdTensors } = createMockMlContext({
    opSupportLimits: makeFp16OpSupportLimits(),
  });
  const parsed = createMockParsedModel({ withMish: true, withGroupNorm: true });

  await withPatchedGlobals({ MLGraphBuilder: MockMLGraphBuilder, Float16Array: undefined }, async () => {
    const backend = new WebNnBackend();
    const compiled = await backend.compileGraphForShape(context, 'gpu:default', parsed, 4, 4, 3, true);

    assert.equal(compiled.precision, 'fp16');
    assert.equal(recordedBuilds.length, 1);
    const build = recordedBuilds[0];

    // Boundary input/output tensors and graph input/output remain float32.
    assert.equal(build.inputs[0].dataType, 'float32');
    assert.equal(build.output.dataType, 'float32');
    for (const t of createdTensors) {
      assert.equal(t.desc.dataType, 'float32', 'MLTensor boundary descriptors must stay float32');
    }

    // Entry cast float32 -> float16 and exit cast float16 -> float32 are present.
    assert.equal(build.casts[0].from, 'float32');
    assert.equal(build.casts[0].to, 'float16');
    const lastCast = build.casts[build.casts.length - 1];
    assert.equal(lastCast.from, 'float16');
    assert.equal(lastCast.to, 'float32');

    // Conv weight, conv bias, and binary_op scalar lowered to float16 (encoded as Uint16Array without Float16Array).
    const fp16Consts = build.constants.filter((c) => c.dataType === 'float16');
    assert.ok(fp16Consts.length >= 3, 'conv weight, conv bias, and binary scalar must be float16');
    for (const c of fp16Consts) {
      assert.ok(c.buffer instanceof Uint16Array, 'float16 constants should encode without requiring Float16Array');
    }

    // Mish exp and GroupNorm reduceMean run in float32 for numerical safety.
    const expOps = build.ops.filter((o) => o.kind === 'exp');
    assert.equal(expOps.length, 1);
    assert.equal(expOps[0].dataType, 'float32', 'mish exp must execute in float32');

    const reduceMeanOps = build.ops.filter((o) => o.kind === 'reduceMean');
    assert.equal(reduceMeanOps.length, 2);
    for (const rm of reduceMeanOps) {
      assert.equal(rm.dataType, 'float32', 'group_norm mean/variance reductions must execute in float32');
    }

    // Cache key includes resolved precision: compiling with preferFp16=false produces a separate fp32 entry.
    const compiledFp32 = await backend.compileGraphForShape(context, 'gpu:default', parsed, 4, 4, 3, false);
    assert.equal(compiledFp32.precision, 'fp32');
    assert.notEqual(compiled, compiledFp32);
    assert.ok(backend.graphCache.has('mock-sr-x2:gpu:default:fp16:4x4x3'));
    assert.ok(backend.graphCache.has('mock-sr-x2:gpu:default:fp32:4x4x3'));
    assert.equal(recordedBuilds[1].casts.length, 0);
    assert.equal(recordedBuilds[1].hasFp16Nodes, false);
  });
});

test('compileGraphForShape falls back cleanly to float32 when unsupported or when FP16 build throws', async () => {
  // 1. opSupportLimits lacks float16
  {
    const recordedBuilds = [];
    const MockMLGraphBuilder = createMockBuilderClass({ recordedBuilds });
    const { context } = createMockMlContext({
      opSupportLimits: makeFp32OnlyOpSupportLimits(),
    });
    const parsed = createMockParsedModel();

    await withPatchedGlobals({ MLGraphBuilder: MockMLGraphBuilder }, async () => {
      const backend = new WebNnBackend();
      const compiled = await backend.compileGraphForShape(context, 'cpu:default', parsed, 4, 4, 3, true);
      assert.equal(compiled.precision, 'fp32');
      assert.equal(recordedBuilds.length, 1);
      assert.equal(recordedBuilds[0].hasFp16Nodes, false);
    });
  }

  // 2. FP16 build throws -> retries in float32 and caches fallback without retrying FP16 on next call
  {
    const recordedBuilds = [];
    const MockMLGraphBuilder = createMockBuilderClass({ failFp16Build: true, recordedBuilds });
    const { context } = createMockMlContext({
      opSupportLimits: makeFp16OpSupportLimits(),
    });
    const parsed = createMockParsedModel();

    await withPatchedGlobals({ MLGraphBuilder: MockMLGraphBuilder }, async () => {
      const backend = new WebNnBackend();
      const compiled1 = await backend.compileGraphForShape(context, 'gpu:default', parsed, 4, 4, 3, true);
      assert.equal(compiled1.precision, 'fp32');
      assert.equal(recordedBuilds.length, 2, 'should attempt fp16 build once and fall back to fp32');
      assert.equal(recordedBuilds[0].hasFp16Nodes, true);
      assert.equal(recordedBuilds[1].hasFp16Nodes, false);

      // Next call with preferFp16=true hits the cached fp32 graph directly.
      const compiled2 = await backend.compileGraphForShape(context, 'gpu:default', parsed, 4, 4, 3, true);
      assert.equal(compiled2, compiled1);
      assert.equal(recordedBuilds.length, 2, 'should not retry failed fp16 build on subsequent calls');
    });
  }
});

test('WebNnBackend.runTiles submits borrowed extractTileView synchronously, reuses pooled readTensor and cropHwc buffers with zero steady-state allocations', async () => {
  const recordedBuilds = [];
  const MockMLGraphBuilder = createMockBuilderClass({ recordedBuilds });
  const events = [];
  const { context, readTensorCalls } = createMockMlContext({
    opSupportLimits: makeFp16OpSupportLimits(),
    events,
  });
  const parsed = createMockParsedModel();

  await withPatchedGlobals({ MLGraphBuilder: MockMLGraphBuilder, navigator: { ml: {} } }, async () => {
    const backend = new WebNnBackend();
    backend.parsedCache = parsed;
    backend.contexts.set('gpu:default', context);

    // 4 tiles: interior (4x4), shifted right-edge (2x4), shifted bottom-edge (4x2), shifted corner (2x2)
    // plus a 5th tile that requires replicate padding (image width < canonW simulated via x=0, width=2).
    const regions = [
      { x: 0, y: 0, width: 4, height: 4, overlap: 0 },
      { x: 4, y: 0, width: 2, height: 4, overlap: 0 },
      { x: 0, y: 4, width: 4, height: 2, overlap: 0 },
      { x: 4, y: 4, width: 2, height: 2, overlap: 0 },
      { x: 0, y: 0, width: 4, height: 4, overlap: 0 },
    ];

    // Single borrowed WASM scratch view overwritten on every extractTile call.
    const borrowedView = new Float32Array(4 * 4 * 3);
    let extractCount = 0;
    const extractTile = (r, ch) => {
      extractCount += 1;
      const val = extractCount * 10;
      const len = r.width * r.height * ch;
      const view = borrowedView.subarray(0, len);
      view.fill(val);
      events.push(`extractTile:${extractCount}:${val}`);
      return view;
    };

    // Pre-warm canonical graph so we can measure steady-state allocations cleanly.
    const compiled = await backend.compileGraphForShape(context, 'gpu:default', parsed, 4, 4, 3, true);
    const slot0ReadBuf = compiled.slots[0].outReadBuf;
    const slot1ReadBuf = compiled.slots[1].outReadBuf;
    const slot0CropBuf = compiled.slots[0].cropBuf;
    const slot1CropBuf = compiled.slots[1].cropBuf;

    // Wrap Float32Array / ArrayBuffer constructors to detect steady-state allocations inside runTiles.
    const OrigFloat32Array = globalThis.Float32Array;
    const OrigArrayBuffer = globalThis.ArrayBuffer;
    let steadyStateF32Allocs = 0;
    let steadyStateAbAllocs = 0;
    const TrackingFloat32Array = new Proxy(OrigFloat32Array, {
      construct(target, args, newTarget) {
        steadyStateF32Allocs += 1;
        return Reflect.construct(target, args, newTarget);
      },
    });
    const TrackingArrayBuffer = new Proxy(OrigArrayBuffer, {
      construct(target, args, newTarget) {
        steadyStateAbAllocs += 1;
        return Reflect.construct(target, args, newTarget);
      },
    });

    const observed = [];
    await withPatchedGlobals(
      { Float32Array: TrackingFloat32Array, ArrayBuffer: TrackingArrayBuffer },
      async () => {
        await backend.runTiles({
          wasmBridge: {},
          modelPayload: { name: 'mock-sr-x2' },
          regions,
          extractTile,
          channels: 3,
          preferFp16: true,
          deviceType: 'gpu',
          onTileDone: (idx, region, tileOut) => {
            observed.push({
              idx,
              len: tileOut.length,
              expectedLen: (region.width * 2) * (region.height * 2) * 3,
              first: tileOut[0],
              buffer: tileOut.buffer,
            });
          },
        });
      },
    );

    // Zero steady-state Float32Array or ArrayBuffer allocations during the tiled loop!
    assert.equal(steadyStateF32Allocs, 0, 'steady-state WebNN tile loop must allocate zero Float32Arrays');
    assert.equal(steadyStateAbAllocs, 0, 'steady-state WebNN tile loop must allocate zero ArrayBuffers');

    // Every tile got its exact uncorrupted value (input val + 100 from mock dispatch)
    assert.equal(observed.length, 5);
    for (let i = 0; i < observed.length; i += 1) {
      assert.equal(observed[i].len, observed[i].expectedLen);
      assert.equal(observed[i].first, (i + 1) * 10 + 100, `tile ${i} must not alias borrowed scratch view`);
    }

    // Interior tiles (idx 0, 4) returned slot.outReadBuf directly; edge/corner tiles (idx 1, 2, 3) reused slot.cropBuf!
    assert.equal(observed[0].buffer, slot0ReadBuf.buffer);
    assert.equal(observed[1].buffer, slot1CropBuf.buffer);
    assert.equal(observed[2].buffer, slot0CropBuf.buffer);
    assert.equal(observed[3].buffer, slot1CropBuf.buffer);
    assert.equal(observed[4].buffer, slot0ReadBuf.buffer);

    // Two-arg readTensor was called with per-slot outReadBuf on every tile.
    assert.equal(readTensorCalls.length, 5);
    for (let i = 0; i < readTensorCalls.length; i += 1) {
      assert.equal(readTensorCalls[i].argCount, 2);
      assert.equal(readTensorCalls[i].dstBuf, i % 2 === 0 ? slot0ReadBuf : slot1ReadBuf);
    }

    // Verify synchronous writeTensor + dispatch before next extractTile:
    // extractTile:1 -> writeTensor:t0:10 -> dispatch:t0->t1 -> readTensor:t1 -> extractTile:2 -> writeTensor:t2:20
    const idxExtract1 = events.indexOf('extractTile:1:10');
    const idxWrite1 = events.indexOf('writeTensor:t0:10');
    const idxDispatch1 = events.indexOf('dispatch:t0->t1');
    const idxExtract2 = events.indexOf('extractTile:2:20');
    assert.ok(idxExtract1 >= 0 && idxWrite1 > idxExtract1 && idxDispatch1 > idxWrite1 && idxExtract2 > idxDispatch1);
  });
});

test('executeGraph falls back to one-argument readTensor when two-argument overload is unsupported', async () => {
  const MockMLGraphBuilder = createMockBuilderClass();
  const { context, readTensorCalls } = createMockMlContext({
    opSupportLimits: makeFp16OpSupportLimits(),
    oneArgReadOnly: true,
  });
  const parsed = createMockParsedModel();

  await withPatchedGlobals({ MLGraphBuilder: MockMLGraphBuilder }, async () => {
    const backend = new WebNnBackend();
    const compiled = await backend.compileGraphForShape(context, 'gpu:default', parsed, 2, 2, 3, true);
    const input = new Float32Array(2 * 2 * 3).fill(7);

    const out1 = await backend.executeGraph(context, compiled, input, 0);
    assert.equal(out1[0], 107);
    assert.equal(compiled.useOneArgReadTensor, true);
    // First call tried 2-arg then fell back to 1-arg.
    assert.equal(readTensorCalls.length, 2);
    assert.equal(readTensorCalls[0].argCount, 2);
    assert.equal(readTensorCalls[1].argCount, 1);

    // Second call skips 2-arg directly.
    const out2 = await backend.executeGraph(context, compiled, input, 1);
    assert.equal(out2[0], 107);
    assert.equal(readTensorCalls.length, 3);
    assert.equal(readTensorCalls[2].argCount, 1);
  });
});

test('cropHwc reuses scratchBuf without allocating when cropping sub-rectangles', () => {
  // 4x4 RGB image where pixel (x, y) has values [y*10 + x, 0, 0]
  const src = new Float32Array(4 * 4 * 3);
  for (let y = 0; y < 4; y += 1) {
    for (let x = 0; x < 4; x += 1) {
      src[(y * 4 + x) * 3] = y * 10 + x;
    }
  }
  const scratch = new Float32Array(4 * 4 * 3);
  const cropped = cropHwc(src, 4, 4, 3, 2, 2, 1, 2, scratch);

  assert.equal(cropped.buffer, scratch.buffer, 'cropHwc must reuse scratchBuf backing store');
  assert.equal(cropped.length, 2 * 2 * 3);
  assert.equal(cropped[0], 21); // (1, 2)
  assert.equal(cropped[3], 22); // (2, 2)
  assert.equal(cropped[6], 31); // (1, 3)
  assert.equal(cropped[9], 32); // (2, 3)

  // Fast path returns src untouched when dimensions match
  assert.equal(cropHwc(src, 4, 4, 3, 4, 4, 0, 0, scratch), src);
});

test('UpixRuntime forwards preferFp16 and borrowed extractTileView to WebNnBackend.runTiles and benchmarkTile', async () => {
  const { createUpixRuntime } = await import('../src/runtime/index.js');
  const rt = createUpixRuntime({ idleTimeoutMs: 0 });

  const runTilesCalls = [];
  const benchCalls = [];
  let extractTileViewCount = 0;
  let extractTileCopyCount = 0;

  rt.init = async () => rt;
  rt.resolveModelPayload = async () => ({
    name: 'mock-sr-x2',
    paramText: '7767517\n0 0\n',
    binBytes: new Uint8Array(16),
  });
  rt.getModelBriefMeta = () => ({ scale: 2, modelChannels: 3, binLen: 16 });
  rt.getCapabilities = async () => ({
    webgpu: { available: false, probed: true, features: { fp16: false } },
    webnn: {
      available: true,
      probed: true,
      features: { fp16: true, webnnDevices: { gpu: true, npu: false, cpu: false } },
    },
    wasm: { available: true, probed: true },
  });
  rt._imageIoModule = {
    decodeInputImage: async () => ({
      width: 4,
      height: 4,
      channels: 3,
      pixelChannels: 3,
      pixels: new Uint8Array(4 * 4 * 3),
      alpha: null,
      srMarker: null,
      metadata: null,
    }),
    encodeOutputImage: async () => ({
      blob: new globalThis.Blob([new Uint8Array([1, 2, 3])], { type: 'image/png' }),
      mimeType: 'image/png',
      ext: 'png',
    }),
    releaseSharedDecodeSurface() {},
  };
  rt.getEncodeWorker = async () => null;
  rt.wasm = {
    computeTileLayout: () => [{ x: 0, y: 0, width: 4, height: 4, overlap: 0 }],
    planTiles: () => [{ x: 0, y: 0, width: 4, height: 4, overlap: 0 }],
    pinImageU8: () => ({
      extractTileView: () => {
        extractTileViewCount += 1;
        return new Float32Array(4 * 4 * 3);
      },
      extractTile: () => {
        extractTileCopyCount += 1;
        return new Float32Array(4 * 4 * 3);
      },
      dispose() {},
    }),
    createBlendSession: () => ({
      blendTile() {},
      finalizeToU8: () => new Uint8Array(8 * 8 * 3),
      dispose() {},
    }),
    buildSrXmp: () => '',
    dispose() {},
  };
  rt.getWebNnBackend = async () => ({
    runTiles: async (opts) => {
      runTilesCalls.push(opts);
      const tile = opts.extractTile(opts.regions[0], opts.channels);
      opts.onTileDone(0, opts.regions[0], new Float32Array(tile.length * 4), 1);
      return { deviceName: 'WebNN (GPU)' };
    },
    benchmarkTile: async (opts) => {
      benchCalls.push(opts);
      return { avgTileMs: 2.5, deviceName: 'WebNN (GPU)' };
    },
    dispose() {},
  });

  await rt.processImage(new globalThis.Blob([new Uint8Array(4)], { type: 'image/png' }), {
    backend: 'webnn',
    webnnDevice: 'gpu',
    preferFp16: false,
    modelName: 'mock-sr-x2',
    tileSize: 128,
  });

  assert.equal(runTilesCalls.length, 1);
  assert.equal(runTilesCalls[0].preferFp16, false);
  assert.equal(extractTileViewCount, 1, 'WebNN must use borrowed extractTileView');
  assert.equal(extractTileCopyCount, 0, 'WebNN must not use copying extractTile');

  await rt.benchmark({
    backend: 'webnn',
    webnnDevice: 'gpu',
    preferFp16: false,
    modelName: 'mock-sr-x2',
    tileSize: 128,
  });
  assert.equal(benchCalls.length, 1);
  assert.equal(benchCalls[0].preferFp16, false);
  rt.dispose();
});
