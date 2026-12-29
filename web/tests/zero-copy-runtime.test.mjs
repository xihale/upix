import test from 'node:test';
import assert from 'node:assert/strict';

import {
  decodeInputImage,
  releaseSharedDecodeSurface,
} from '../src/runtime/image-io.js';
import { WebGpuBackend } from '../src/runtime/backends/webgpu.js';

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

test('decodeInputImage returns original RGBA view with channels=3 and pixelChannels=4 for opaque images without RGB copy', async () => {
  releaseSharedDecodeSurface();
  const rgbaOpaque = new Uint8ClampedArray([
    10, 20, 30, 255,
    40, 50, 60, 255,
    70, 80, 90, 255,
    100, 110, 120, 255,
  ]);
  const rgbaTransparent = new Uint8ClampedArray([
    10, 20, 30, 255,
    40, 50, 60, 128,
    70, 80, 90, 255,
    100, 110, 120, 255,
  ]);
  let currentRgba = rgbaOpaque;

  class FakeOffscreenCanvas {
    constructor(width, height) {
      this.width = width;
      this.height = height;
    }
    getContext() {
      return {
        drawImage() {},
        getImageData: () => ({ data: currentRgba }),
      };
    }
  }

  const fakePng = new globalThis.Blob(
    [new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0])],
    { type: 'image/png' },
  );
  const wasmBridge = { probeSrMarker: () => null };

  await withPatchedGlobals({
    OffscreenCanvas: FakeOffscreenCanvas,
    createImageBitmap: async () => ({ width: 2, height: 2, close() {} }),
  }, async () => {
    try {
      const opaque = await decodeInputImage(fakePng, wasmBridge, { metadataOnly: false });
      assert.equal(opaque.width, 2);
      assert.equal(opaque.height, 2);
      assert.equal(opaque.channels, 3);
      assert.equal(opaque.pixelChannels, 4);
      assert.equal(opaque.pixels.buffer, rgbaOpaque.buffer, 'opaque decode must return a zero-copy view over rgba.buffer');
      assert.equal(opaque.pixels.byteOffset, rgbaOpaque.byteOffset);
      assert.equal(opaque.pixels.byteLength, rgbaOpaque.byteLength);

      currentRgba = rgbaTransparent;
      const transparent = await decodeInputImage(fakePng, wasmBridge, { metadataOnly: false });
      assert.equal(transparent.channels, 4);
      assert.equal(transparent.pixelChannels, 4);
      assert.equal(transparent.pixels.buffer, rgbaTransparent.buffer);
      assert.equal(transparent.pixels.byteLength, rgbaTransparent.byteLength);
    } finally {
      releaseSharedDecodeSurface();
    }
  });
});

function createMockWebGpuEnv({ scale = 2, channels = 3, tileWidth = 2, tileHeight = 2 } = {}) {
  const events = [];
  const createdReadbackBuffers = [];
  let pendingWrite = null;

  class MockGpuBuffer {
    constructor(desc, id) {
      this.id = id;
      this.size = desc.size;
      this.usage = desc.usage;
      this.mapState = 'unmapped';
      this.destroyed = false;
      this.backing = new ArrayBuffer(desc.size);
      this._pendingReject = null;
      this.unmapCount = 0;
    }

    mapAsync() {
      this.mapState = 'pending';
      events.push(`mapAsync:${this.id}`);
      return new Promise((resolve, reject) => {
        this._pendingReject = reject;
        globalThis.queueMicrotask(() => {
          if (this.mapState !== 'pending') return;
          this.mapState = 'mapped';
          this._pendingReject = null;
          events.push(`mapped:${this.id}`);
          resolve();
        });
      });
    }

    getMappedRange(offset = 0, size = this.size - offset) {
      assert.equal(this.mapState, 'mapped', `getMappedRange called while ${this.mapState}`);
      if (offset === 0 && size === this.backing.byteLength) {
        return this.backing;
      }
      return this.backing.slice(offset, offset + size);
    }

    unmap() {
      events.push(`unmap:${this.id}`);
      this.unmapCount += 1;
      const reject = this._pendingReject;
      this._pendingReject = null;
      this.mapState = 'unmapped';
      if (reject) {
        reject(new globalThis.DOMException('Buffer unmapped', 'AbortError'));
      }
    }

    destroy() {
      this.destroyed = true;
    }
  }

  let nextBufId = 0;
  const rawInData = new WeakMap();

  const device = {
    queue: {
      writeBuffer(buf, _offset, data) {
        // Copy synchronously just like WebGPU queue.writeBuffer so borrowed views can be reused immediately.
        const copy = new Float32Array(data.buffer, data.byteOffset, data.byteLength / 4).slice();
        rawInData.set(buf, copy);
        pendingWrite = copy;
        events.push(`writeBuffer:${buf.id}`);
      },
      submit() {
        events.push('submit');
      },
    },
    createBuffer(desc) {
      const buf = new MockGpuBuffer(desc, `buf${nextBufId}`);
      nextBufId += 1;
      if ((desc.usage & globalThis.GPUBufferUsage.MAP_READ) !== 0) {
        createdReadbackBuffers.push(buf);
      }
      return buf;
    },
    createCommandEncoder() {
      return {
        copyBufferToBuffer(_src, _srcOff, dst, _dstOff, byteSize) {
          if (pendingWrite && dst.backing) {
            const out = new Float32Array(dst.backing, 0, byteSize / 4);
            // Deterministic transform from input tile so we verify exact per-tile data.
            const base = pendingWrite[0] || 0;
            for (let i = 0; i < out.length; i += 1) {
              out[i] = base + i * 0.01;
            }
          }
        },
        beginComputePass() {
          return {
            setPipeline() {},
            setBindGroup() {},
            dispatchWorkgroups() {},
            end() {},
          };
        },
        finish() {
          return {};
        },
      };
    },
  };

  const backend = new WebGpuBackend();
  backend.device = device;
  backend.deviceName = 'Mock WebGPU';

  const outTotalFloats = (tileWidth * scale) * (tileHeight * scale) * channels;
  const outByteLen = outTotalFloats * 4;
  const rawInBuf = new MockGpuBuffer({ size: tileWidth * tileHeight * channels * 4, usage: 0 }, 'rawIn');
  const rawOutBuf = new MockGpuBuffer({ size: outByteLen, usage: 0 }, 'rawOut');

  const rb0 = new MockGpuBuffer({ size: outByteLen, usage: globalThis.GPUBufferUsage.MAP_READ }, 'rb0');
  const rb1 = new MockGpuBuffer({ size: outByteLen, usage: globalThis.GPUBufferUsage.MAP_READ }, 'rb1');
  createdReadbackBuffers.push(rb0, rb1);

  const plan = {
    planKey: `${tileWidth}x${tileHeight}x${channels}`,
    inByteLen: tileWidth * tileHeight * channels * 4,
    outTotalFloats,
    outByteLen,
    rawInBuf,
    rawOutBuf,
    readbackBuf: rb0,
    readbackBuffers: [rb0, rb1],
    readbackToggle: 0,
    inFlightReads: 0,
    chunks: [{ segments: [], isLast: true }],
    ownedBuffers: [rawInBuf, rawOutBuf, rb0, rb1],
  };

  const model = {
    planCache: new Map([[plan.planKey, plan]]),
  };

  backend.prepareModel = async () => model;
  backend.getOrCreateTilePlan = () => plan;

  return { backend, model, plan, rb0, rb1, events };
}

test('WebGpuBackend.runTiles streams mapped readback directly to onTileDone before unmapping and allocates no plan.outBuffers', async () => {
  await withPatchedGlobals({
    GPUBufferUsage: { COPY_DST: 1, MAP_READ: 2, STORAGE: 4, COPY_SRC: 8, UNIFORM: 16 },
    GPUMapMode: { READ: 1 },
  }, async () => {
    const { backend, plan, rb0, rb1, events } = createMockWebGpuEnv();
    assert.equal('outBuffers' in plan, false, 'plan.outBuffers must not be allocated');
    assert.equal('bufToggle' in plan, false, 'plan.bufToggle must not be present');

    const regions = [
      { x: 0, y: 0, width: 2, height: 2 },
      { x: 2, y: 0, width: 2, height: 2 },
      { x: 0, y: 2, width: 2, height: 2 },
    ];
    // Simulate a single borrowed WASM scratch buffer overwritten on every extractTile call.
    const sharedScratch = new Float32Array(2 * 2 * 3);
    let extractIdx = 0;
    const extractTile = () => {
      extractIdx += 1;
      sharedScratch.fill(extractIdx * 10);
      return sharedScratch;
    };

    const observed = [];
    await backend.runTiles({
      wasmBridge: {},
      modelPayload: { name: 'mock' },
      regions,
      extractTile,
      channels: 3,
      onTileDone: (idx, _region, tileOut) => {
        const expectedBuf = idx % 2 === 0 ? rb0 : rb1;
        events.push(`onTileDone:${idx}:${expectedBuf.id}:${expectedBuf.mapState}`);
        assert.equal(expectedBuf.mapState, 'mapped', 'readbackBuf must still be mapped during onTileDone');
        assert.equal(tileOut.buffer, expectedBuf.backing, 'onTileDone must receive mapped range directly without intermediate copy');
        observed.push({ idx, first: tileOut[0], second: tileOut[1] });
      },
    });

    assert.equal(observed.length, 3);
    assert.equal(observed[0].first, 10);
    assert.equal(observed[1].first, 20);
    assert.equal(observed[2].first, 30);
    assert.equal(plan.inFlightReads, 0);
    assert.equal(rb0.mapState, 'unmapped');
    assert.equal(rb1.mapState, 'unmapped');

    // Verify unmap happens strictly after onTileDone for each tile.
    assert.ok(events.indexOf('onTileDone:0:rb0:mapped') < events.indexOf('unmap:rb0'));
    assert.ok(events.indexOf('onTileDone:1:rb1:mapped') < events.indexOf('unmap:rb1'));
    // Verify ping-pong overlap: tile 1's mapAsync was armed before tile 0 finished onTileDone.
    assert.ok(events.indexOf('mapAsync:rb1') < events.indexOf('onTileDone:0:rb0:mapped'));
  });
});

test('WebGpuBackend.runTiles cleans up mapped buffers without leaks on abort and onTileDone exceptions', async () => {
  await withPatchedGlobals({
    GPUBufferUsage: { COPY_DST: 1, MAP_READ: 2, STORAGE: 4, COPY_SRC: 8, UNIFORM: 16 },
    GPUMapMode: { READ: 1 },
  }, async () => {
    // 1. Abort triggered inside onTileDone unmaps both active and next in-flight buffers cleanly.
    {
      const { backend, plan, rb0, rb1 } = createMockWebGpuEnv();
      const regions = [
        { x: 0, y: 0, width: 2, height: 2 },
        { x: 2, y: 0, width: 2, height: 2 },
        { x: 0, y: 2, width: 2, height: 2 },
      ];
      const controller = new globalThis.AbortController();
      let doneCount = 0;

      await assert.rejects(
        () => backend.runTiles({
          wasmBridge: {},
          modelPayload: { name: 'mock' },
          regions,
          extractTile: () => new Float32Array(12).fill(1),
          channels: 3,
          signal: controller.signal,
          onTileDone: () => {
            doneCount += 1;
            if (doneCount === 1) controller.abort();
          },
        }),
        (err) => err && err.name === 'AbortError',
      );

      assert.equal(doneCount, 1);
      assert.equal(plan.inFlightReads, 0);
      assert.equal(rb0.mapState, 'unmapped');
      assert.equal(rb1.mapState, 'unmapped');
      assert.equal(rb0.unmapCount, 1, 'rb0 must be unmapped exactly once');
      assert.equal(rb1.unmapCount, 1, 'rb1 must be unmapped exactly once');
    }

    // 2. Exception thrown inside onTileDone still unmaps both buffers in finally.
    {
      const { backend, plan, rb0, rb1 } = createMockWebGpuEnv();
      const regions = [
        { x: 0, y: 0, width: 2, height: 2 },
        { x: 2, y: 0, width: 2, height: 2 },
      ];

      await assert.rejects(
        () => backend.runTiles({
          wasmBridge: {},
          modelPayload: { name: 'mock' },
          regions,
          extractTile: () => new Float32Array(12).fill(2),
          channels: 3,
          onTileDone: () => {
            throw new Error('blend boom');
          },
        }),
        /blend boom/,
      );

      assert.equal(plan.inFlightReads, 0);
      assert.equal(rb0.mapState, 'unmapped');
      assert.equal(rb1.mapState, 'unmapped');
    }

    // 3. Standalone inferTileGpu returns a detached Float32Array copy after unmapping.
    {
      const { backend, model, plan, rb0 } = createMockWebGpuEnv();
      const out = await backend.inferTileGpu(model, new Float32Array(12).fill(5), 2, 2, 3);
      assert.equal(plan.inFlightReads, 0);
      assert.equal(rb0.mapState, 'unmapped');
      assert.notEqual(out.buffer, rb0.backing, 'standalone inferTileGpu must return a detached copy');
      assert.equal(out[0], 5);
    }
  });
});

test('WebGpuBackend.getOrCreateTilePlan does not allocate plan.outBuffers or bufToggle', async () => {
  await withPatchedGlobals({
    GPUBufferUsage: { COPY_DST: 1, MAP_READ: 2, STORAGE: 4, COPY_SRC: 8, UNIFORM: 16 },
    GPUMapMode: { READ: 1 },
  }, async () => {
    const backend = new WebGpuBackend();
    backend.device = {
      limits: { maxStorageBufferBindingSize: 1024 * 1024, maxBufferSize: 1024 * 1024 },
      queue: { writeBuffer() {} },
      createBuffer(desc) {
        return { size: desc.size, usage: desc.usage, mapState: 'unmapped', destroy() {} };
      },
      createBindGroup() {
        return {};
      },
    };
    backend.getPipeline = () => ({
      pipeline: {},
      bgl: {},
    });

    const model = {
      meta: {
        scale_factor: 2,
        prepadding: 0,
        input_align: 1,
        blob_count: 1,
        input_blob: 0,
        output_blob: 0,
        blob_consumers: [0],
        layers: [{ bottoms: [], tops: [0], op: { op: 'input' } }],
      },
      useFp16: false,
      layerWeights: new Map(),
      planCache: new Map(),
    };

    const plan = backend.getOrCreateTilePlan(model, 4, 4, 3);
    assert.equal(plan.outBuffers, undefined, 'getOrCreateTilePlan must not allocate plan.outBuffers');
    assert.equal(plan.bufToggle, undefined, 'getOrCreateTilePlan must not include plan.bufToggle');
    assert.equal(plan.readbackBuffers.length, 2);
  });
});
