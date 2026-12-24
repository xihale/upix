import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';
import { encodeOutputImage } from '../src/runtime/image-io.js';
import { UpixWasmBridge } from '../src/runtime/wasm-bridge.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const WASM_PATH = path.resolve(__dirname, '../public/wasm/upix_wasm.wasm');

async function loadBridge() {
  const wasmBytes = fs.readFileSync(WASM_PATH);
  const { instance } = await globalThis.WebAssembly.instantiate(wasmBytes, {});
  return new UpixWasmBridge(instance);
}

function listRiffChunks(bytes) {
  assert.ok(bytes.length >= 12, 'WebP output must be at least 12 bytes');
  assert.equal(String.fromCharCode(...bytes.subarray(0, 4)), 'RIFF');
  assert.equal(String.fromCharCode(...bytes.subarray(8, 12)), 'WEBP');
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const chunks = [];
  let off = 12;
  while (off + 8 <= bytes.length) {
    const fourcc = String.fromCharCode(
      bytes[off],
      bytes[off + 1],
      bytes[off + 2],
      bytes[off + 3],
    );
    const size = view.getUint32(off + 4, true);
    const dataStart = off + 8;
    const dataEnd = dataStart + size;
    assert.ok(dataEnd <= bytes.length, `chunk ${fourcc} exceeds buffer length`);
    chunks.push({ fourcc, size, data: bytes.subarray(dataStart, dataEnd) });
    off = dataEnd + (size & 1);
  }
  return chunks;
}

test('encodeOutputImage outputs a VP8L chunk (not lossy VP8 ) when webpLossless is true', async (t) => {
  if (!fs.existsSync(WASM_PATH)) {
    t.skip('upix_wasm.wasm not built yet');
    return;
  }
  const wasmBridge = await loadBridge();

  const w = 17;
  const h = 13;
  const pixels = new Uint8Array(w * h * 3);
  for (let y = 0; y < h; y += 1) {
    for (let x = 0; x < w; x += 1) {
      const i = (y * w + x) * 3;
      pixels[i] = (x * 15) & 0xff;
      pixels[i + 1] = (y * 19) & 0xff;
      pixels[i + 2] = ((x + y) * 7) & 0xff;
    }
  }

  const out = await encodeOutputImage(
    wasmBridge,
    pixels,
    w,
    h,
    3,
    {
      outputFormat: 'webp',
      webpLossless: true,
      quality: 85,
    },
    '',
  );

  assert.equal(out.mimeType, 'image/webp');
  assert.equal(out.ext, 'webp');

  const bytes = new Uint8Array(await out.blob.arrayBuffer());
  const chunks = listRiffChunks(bytes);
  const fourccs = chunks.map(c => c.fourcc);
  assert.deepEqual(fourccs, ['VP8L']);
  assert.ok(!fourccs.includes('VP8 '), 'lossless WebP must not emit lossy VP8 chunk');
  assert.equal(chunks[0].data[0], 0x2f, 'VP8L payload must start with 0x2f signature');

  const vp8lView = new DataView(chunks[0].data.buffer, chunks[0].data.byteOffset, chunks[0].data.byteLength);
  const bits = vp8lView.getUint32(1, true);
  assert.equal((bits & 0x3fff) + 1, w);
  assert.equal(((bits >>> 14) & 0x3fff) + 1, h);
  assert.equal((bits >>> 28) & 1, 0);
});

test('encodeOutputImage muxes VP8X + VP8L + XMP and prefers encodeWorker when provided', async (t) => {
  if (!fs.existsSync(WASM_PATH)) {
    t.skip('upix_wasm.wasm not built yet');
    return;
  }
  const wasmBridge = await loadBridge();

  const w = 16;
  const h = 8;
  const pixels = new Uint8Array(w * h * 4);
  for (let i = 0; i < w * h; i += 1) {
    pixels[i * 4] = (i * 5) & 0xff;
    pixels[i * 4 + 1] = (i * 9) & 0xff;
    pixels[i * 4 + 2] = (i * 13) & 0xff;
    pixels[i * 4 + 3] = i % 2 === 0 ? 255 : 128;
  }

  const xmp = '<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:sr="urn:upix:sr:1"/></x:xmpmeta>';
  let workerCalled = false;
  const mockWorker = {
    async encodeWebpLossless(px, width, height, channels, xmpStr) {
      workerCalled = true;
      return wasmBridge.encodeWebpLossless(px, width, height, channels, xmpStr);
    },
  };

  const out = await encodeOutputImage(
    wasmBridge,
    pixels,
    w,
    h,
    4,
    {
      outputFormat: 'webp',
      webpLossless: true,
      encodeWorker: mockWorker,
    },
    xmp,
  );

  assert.equal(workerCalled, true);
  assert.equal(out.mimeType, 'image/webp');
  assert.equal(out.ext, 'webp');

  const bytes = new Uint8Array(await out.blob.arrayBuffer());
  const chunks = listRiffChunks(bytes);
  const fourccs = chunks.map(c => c.fourcc);
  assert.deepEqual(fourccs, ['VP8X', 'VP8L', 'XMP ']);
  assert.ok(!fourccs.includes('VP8 '));

  const xmpChunk = chunks.find(c => c.fourcc === 'XMP ');
  const decodedXmp = new globalThis.TextDecoder().decode(xmpChunk.data);
  assert.ok(decodedXmp.includes('urn:upix:sr:1'));

  const vp8lChunk = chunks.find(c => c.fourcc === 'VP8L');
  assert.equal(vp8lChunk.data[0], 0x2f);
  const vp8lView = new DataView(vp8lChunk.data.buffer, vp8lChunk.data.byteOffset, vp8lChunk.data.byteLength);
  const bits = vp8lView.getUint32(1, true);
  assert.equal((bits & 0x3fff) + 1, w);
  assert.equal(((bits >>> 14) & 0x3fff) + 1, h);
  assert.equal((bits >>> 28) & 1, 1);
});

test('encodeOutputImage dispatches webpLossless to encodeWorker and falls back to wasmBridge', async () => {
  const fakeVp8l = new Uint8Array([
    0x52, 0x49, 0x46, 0x46, 0x16, 0x00, 0x00, 0x00,
    0x57, 0x45, 0x42, 0x50, 0x56, 0x50, 0x38, 0x4c,
    0x0a, 0x00, 0x00, 0x00, 0x2f, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  ]);
  const calls = [];
  const mockWorker = {
    async encodeWebpLossless(px, w, h, ch, xmp) {
      calls.push({ via: 'worker', w, h, ch, xmp });
      return fakeVp8l;
    },
  };
  const mockBridge = {
    encodeWebpLossless(px, w, h, ch, xmp) {
      calls.push({ via: 'bridge', w, h, ch, xmp });
      return fakeVp8l;
    },
  };

  const r1 = await encodeOutputImage(
    mockBridge,
    new Uint8Array(12),
    2,
    2,
    3,
    {
      outputFormat: 'webp',
      webpLossless: true,
      encodeWorker: mockWorker,
    },
    'xmp1',
  );
  assert.equal(r1.mimeType, 'image/webp');
  assert.equal(r1.ext, 'webp');
  const b1 = new Uint8Array(await r1.blob.arrayBuffer());
  assert.deepEqual(listRiffChunks(b1).map(c => c.fourcc), ['VP8L']);

  const r2 = await encodeOutputImage(
    mockBridge,
    new Uint8Array(12),
    2,
    2,
    3,
    {
      outputFormat: 'webp',
      webpLossless: true,
      encodeWorker: { async encodeWebpLossless() { return null; } },
    },
    'xmp2',
  );
  assert.equal(r2.mimeType, 'image/webp');
  assert.deepEqual(calls, [
    { via: 'worker', w: 2, h: 2, ch: 3, xmp: 'xmp1' },
    { via: 'bridge', w: 2, h: 2, ch: 3, xmp: 'xmp2' },
  ]);
});

test('encodeOutputImage keeps lossy WebP off the WASM VP8L path', async () => {
  let vp8lCalled = false;
  const stubBridge = {
    encodeWebpLossless() {
      vp8lCalled = true;
      throw new Error('should not be called for lossy WebP');
    },
  };
  const stubWorker = {
    async encodeWebpLossless() {
      vp8lCalled = true;
      throw new Error('should not be called for lossy WebP');
    },
  };

  // In Node (no OffscreenCanvas/document), lossy WebP attempts Canvas 2D and throws
  // rather than invoking the WASM VP8L lossless encoder.
  await assert.rejects(
    encodeOutputImage(
      stubBridge,
      new Uint8Array(4 * 4 * 3),
      4,
      4,
      3,
      {
        outputFormat: 'webp',
        webpLossless: false,
        quality: 85,
        encodeWorker: stubWorker,
      },
      '',
    ),
  );
  assert.equal(vp8lCalled, false);
});
