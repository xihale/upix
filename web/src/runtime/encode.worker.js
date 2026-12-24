// Dedicated Web Worker executing WASM PNG and JPEG encoding (`wasm/src/codec.zig`).

import { UpixWasmBridge } from './wasm-bridge.js';
import { setActiveLocale } from '../i18n/index.js';

let bridge = null;

self.onmessage = async (event) => {
  const msg = event.data;
  if (!msg || typeof msg !== 'object') return;

  try {
    if (msg.locale) {
      setActiveLocale(msg.locale);
    }

    if (msg.type === 'init') {
      bridge = await UpixWasmBridge.create(msg.wasmModule);
      self.postMessage({ type: 'ready', reqId: msg.reqId });
      return;
    }

    if (msg.type === 'encode_png') {
      if (!bridge) {
        bridge = await UpixWasmBridge.create();
      }
      const pixelsU8 = new Uint8Array(msg.pixelsBuffer);
      const metadata = (msg.exifBytes || msg.iccBytes)
        ? { exif: msg.exifBytes || null, icc: msg.iccBytes || null }
        : null;
      bridge.encodePng(
        pixelsU8,
        msg.width,
        msg.height,
        msg.channels,
        msg.quality,
        msg.pngLevel,
        msg.xmp,
        metadata,
      );
      const outBytes = bridge.readResultBytesCopy();
      self.postMessage(
        {
          type: 'encoded',
          reqId: msg.reqId,
          outBuffer: outBytes.buffer,
        },
        [outBytes.buffer],
      );
      return;
    }

    if (msg.type === 'encode_jpeg') {
      if (!bridge) {
        bridge = await UpixWasmBridge.create();
      }
      const pixelsU8 = new Uint8Array(msg.pixelsBuffer);
      const metadata = (msg.exifBytes || msg.iccBytes)
        ? { exif: msg.exifBytes || null, icc: msg.iccBytes || null }
        : null;
      bridge.encodeJpeg(
        pixelsU8,
        msg.width,
        msg.height,
        msg.channels,
        msg.quality,
        msg.jpegSubsampling,
        msg.xmp,
        metadata,
      );
      const outBytes = bridge.readResultBytesCopy();
      self.postMessage(
        {
          type: 'encoded',
          reqId: msg.reqId,
          outBuffer: outBytes.buffer,
        },
        [outBytes.buffer],
      );
      return;
    }

    if (msg.type === 'encode_webp_lossless') {
      if (!bridge) {
        bridge = await UpixWasmBridge.create();
      }
      const pixelsU8 = new Uint8Array(msg.pixelsBuffer);
      bridge.encodeWebpLossless(
        pixelsU8,
        msg.width,
        msg.height,
        msg.channels,
        msg.xmp,
      );
      const outBytes = bridge.readResultBytesCopy();
      self.postMessage(
        {
          type: 'encoded',
          reqId: msg.reqId,
          outBuffer: outBytes.buffer,
        },
        [outBytes.buffer],
      );
    }
  } catch (err) {
    self.postMessage({
      type: 'error',
      reqId: msg.reqId,
      message: err instanceof Error ? err.message : String(err),
    });
  }
};
