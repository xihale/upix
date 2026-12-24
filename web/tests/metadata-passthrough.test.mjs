import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import {
  decodeInputImage,
  encodeOutputImage,
  releaseSharedDecodeSurface,
} from '../src/runtime/image-io.js';
import { UpixWasmBridge } from '../src/runtime/wasm-bridge.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));

async function withPatchedGlobals(overrides, fn) {
  const saved = new Map();
  for (const [key, value] of Object.entries(overrides)) {
    saved.set(key, Object.getOwnPropertyDescriptor(globalThis, key));
    Object.defineProperty(globalThis, key, {
      value,
      configurable: true,
      writable: true,
    });
  }
  try {
    return await fn();
  } finally {
    for (const [key, descriptor] of saved.entries()) {
      if (descriptor) {
        Object.defineProperty(globalThis, key, descriptor);
      } else {
        delete globalThis[key];
      }
    }
  }
}

function makeFakeExifTiff(orientation = 6) {
  const model = 'Canon EOS R5\0';
  const dt = '2026:12:22 06:30:00\0';
  const modelOff = 50;
  const dtOff = modelOff + model.length;
  const buf = new ArrayBuffer(dtOff + dt.length);
  const dv = new DataView(buf);
  const u8 = new Uint8Array(buf);

  // Little-endian TIFF header ("II", 42, IFD0 offset = 8)
  u8[0] = 0x49;
  u8[1] = 0x49;
  dv.setUint16(2, 42, true);
  dv.setUint32(4, 8, true);

  // 3 IFD0 entries
  dv.setUint16(8, 3, true);

  // Entry 1: Model (0x0110, ASCII=2)
  dv.setUint16(10, 0x0110, true);
  dv.setUint16(12, 2, true);
  dv.setUint32(14, model.length, true);
  dv.setUint32(18, modelOff, true);

  // Entry 2: Orientation (0x0112, SHORT=3)
  dv.setUint16(22, 0x0112, true);
  dv.setUint16(24, 3, true);
  dv.setUint32(26, 1, true);
  dv.setUint16(30, orientation, true);

  // Entry 3: DateTime (0x0132, ASCII=2)
  dv.setUint16(34, 0x0132, true);
  dv.setUint16(36, 2, true);
  dv.setUint32(38, dt.length, true);
  dv.setUint32(42, dtOff, true);

  // Next IFD = 0
  dv.setUint32(46, 0, true);

  for (let i = 0; i < model.length; i += 1) u8[modelOff + i] = model.charCodeAt(i);
  for (let i = 0; i < dt.length; i += 1) u8[dtOff + i] = dt.charCodeAt(i);
  return u8;
}

test('decodeInputImage extracts metadata and degrades gracefully on extraction errors', async () => {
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

  const fakeBlob = new globalThis.Blob([new Uint8Array([0xff, 0xd8, 0xff, 0xd9])], {
    type: 'image/jpeg',
  });
  const expectedMeta = {
    exif: makeFakeExifTiff(1),
    icc: new Uint8Array([1, 2, 3, 4]),
  };

  await withPatchedGlobals(
    {
      OffscreenCanvas: FakeOffscreenCanvas,
      createImageBitmap: async () => ({ width: 8, height: 6, close() {} }),
    },
    async () => {
      releaseSharedDecodeSurface();
      const decoded = await decodeInputImage(
        fakeBlob,
        {
          probeSrMarker: () => null,
          extractMetadata: () => expectedMeta,
        },
        { metadataOnly: false },
      );
      assert.deepEqual(decoded.metadata, expectedMeta);

      // Corrupt metadata error must not fail decode.
      const degraded = await decodeInputImage(
        fakeBlob,
        {
          probeSrMarker: () => null,
          extractMetadata: () => {
            throw new Error('corrupt metadata');
          },
        },
        { metadataOnly: false },
      );
      assert.equal(degraded.metadata, null);
      releaseSharedDecodeSurface();
    },
  );
});

test('encodeOutputImage threads metadata through worker, main-thread, and WebP paths', async () => {
  const px = new Uint8Array(4 * 4 * 3).fill(128);
  const metadata = {
    exif: makeFakeExifTiff(1),
    icc: new Uint8Array([10, 20, 30, 40]),
  };
  const xmp = '<x:xmpmeta/>';

  // 1) Worker JPEG & PNG paths
  const workerCalls = [];
  const fakeWorker = {
    async encodeJpeg(_px, _w, _h, _c, _q, _s, passedXmp, _sig, passedMeta) {
      workerCalls.push({ kind: 'jpeg', xmp: passedXmp, metadata: passedMeta });
      return new Uint8Array([0xff, 0xd8, 0xff, 0xd9]);
    },
    async encodePng(_px, _w, _h, _c, _q, _lvl, passedXmp, _sig, passedMeta) {
      workerCalls.push({ kind: 'png', xmp: passedXmp, metadata: passedMeta });
      return new Uint8Array([0x89, 0x50, 0x4e, 0x47]);
    },
  };

  await encodeOutputImage(
    {},
    px,
    4,
    4,
    3,
    { outputFormat: 'jpg', encodeWorker: fakeWorker, metadata },
    xmp,
  );
  await encodeOutputImage(
    {},
    px,
    4,
    4,
    3,
    { outputFormat: 'png', encodeWorker: fakeWorker, metadata },
    xmp,
  );
  assert.equal(workerCalls.length, 2);
  assert.deepEqual(workerCalls[0].metadata, metadata);
  assert.deepEqual(workerCalls[1].metadata, metadata);

  // 2) Main-thread JPEG & PNG fallback paths
  const mainCalls = [];
  const fakeWasm = {
    encodeJpeg(_px, _w, _h, _c, _q, _s, passedXmp, passedMeta) {
      mainCalls.push({ kind: 'jpeg', xmp: passedXmp, metadata: passedMeta });
      return new Uint8Array([0xff, 0xd8, 0xff, 0xd9]);
    },
    encodePng(_px, _w, _h, _c, _q, _lvl, passedXmp, passedMeta) {
      mainCalls.push({ kind: 'png', xmp: passedXmp, metadata: passedMeta });
      return new Uint8Array([0x89, 0x50, 0x4e, 0x47]);
    },
    webpAttachMetadata(raw, passedXmp, passedMeta) {
      mainCalls.push({ kind: 'webp', xmp: passedXmp, metadata: passedMeta });
      return raw;
    },
  };

  await encodeOutputImage(fakeWasm, px, 4, 4, 3, { outputFormat: 'jpg', metadata }, xmp);
  await encodeOutputImage(fakeWasm, px, 4, 4, 3, { outputFormat: 'png', metadata }, xmp);

  // 3) WebP canvas path calls webpAttachMetadata with EXIF + ICC + XMP
  class FakeWebpCanvas {
    constructor(w, h) {
      this.width = w;
      this.height = h;
    }
    getContext() {
      return { putImageData() {} };
    }
    async convertToBlob() {
      return new globalThis.Blob([new Uint8Array([0x52, 0x49, 0x46, 0x46])], {
        type: 'image/webp',
      });
    }
  }

  await withPatchedGlobals(
    {
      OffscreenCanvas: FakeWebpCanvas,
      ImageData: class FakeImageData {
        constructor(data, w, h) {
          this.data = data;
          this.width = w;
          this.height = h;
        }
      },
    },
    async () => {
      await encodeOutputImage(fakeWasm, px, 4, 4, 3, { outputFormat: 'webp', metadata }, xmp);
    },
  );

  assert.equal(mainCalls.length, 3);
  assert.deepEqual(mainCalls[0].metadata, metadata);
  assert.deepEqual(mainCalls[1].metadata, metadata);
  assert.deepEqual(mainCalls[2].metadata, metadata);
});

test('UpixWasmBridge round-trips EXIF (Orientation 6 -> 1), ICC, and XMP across JPEG/PNG/WebP', async (t) => {
  const wasmPath = path.resolve(__dirname, '../public/wasm/upix_wasm.wasm');
  if (!fs.existsSync(wasmPath)) {
    t.skip('upix_wasm.wasm not built yet');
    return;
  }
  const wasmBytes = fs.readFileSync(wasmPath);
  const mod = await globalThis.WebAssembly.compile(wasmBytes);
  const bridge = await UpixWasmBridge.create(mod);

  const px = new Uint8Array(4 * 4 * 3).fill(140);
  const xmp = bridge.buildSrXmp('NomosUni-SPAN-x2', 2, 1730000123);
  const exifRot6 = makeFakeExifTiff(6);
  const largeIcc = new Uint8Array(70_000);
  for (let i = 0; i < largeIcc.length; i += 1) {
    largeIcc[i] = (i * 29 + 7) & 0xff;
  }

  // 1) JPEG encode -> extract normalizes Orientation 6 -> 1 and reassembles multi-segment APP2 ICC
  const jpgView = bridge.encodeJpeg(px, 4, 4, 3, 92, 444, xmp, {
    exif: exifRot6,
    icc: largeIcc,
  });
  const jpgCopy = jpgView.slice();
  const jpgMeta = bridge.extractMetadata(jpgCopy);
  assert.ok(jpgMeta.exif && jpgMeta.exif.byteLength > 0);
  assert.equal(new DataView(jpgMeta.exif.buffer, jpgMeta.exif.byteOffset).getUint16(30, true), 1);
  assert.deepEqual(jpgMeta.icc, largeIcc);
  const jpgMarker = bridge.probeSrMarker(jpgCopy);
  assert.equal(jpgMarker?.model, 'NomosUni-SPAN-x2');

  // 2) PNG encode with normalized EXIF + ICC + XMP -> extract round-trip
  const pngView = bridge.encodePng(px, 4, 4, 3, 90, -1, xmp, jpgMeta);
  const pngCopy = pngView.slice();
  const pngMeta = bridge.extractMetadata(pngCopy);
  assert.deepEqual(pngMeta.exif, jpgMeta.exif);
  assert.deepEqual(pngMeta.icc, largeIcc);
  const pngMarker = bridge.probeSrMarker(pngCopy);
  assert.equal(pngMarker?.model, 'NomosUni-SPAN-x2');

  // 3) WebP attach metadata -> extract round-trip
  const simpleWebp = new Uint8Array([
    0x52, 0x49, 0x46, 0x46,
    18, 0, 0, 0,
    0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x4c,
    6, 0, 0, 0,
    0x2f, 0x00, 0x00, 0x00,
    0x00, 0x00,
  ]);
  const webpView = bridge.webpAttachMetadata(simpleWebp, xmp, jpgMeta);
  const webpCopy = webpView.slice();
  const webpMeta = bridge.extractMetadata(webpCopy);
  assert.deepEqual(webpMeta.exif, jpgMeta.exif);
  assert.deepEqual(webpMeta.icc, largeIcc);
  const webpMarker = bridge.probeSrMarker(webpCopy);
  assert.equal(webpMarker?.model, 'NomosUni-SPAN-x2');
});
