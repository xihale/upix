// Dedicated Web Worker executing WASM PNG/JPEG encoding (`wasm/src/codec.zig`)
// and post-upscale image resizing (`resizeImageU8`).

import { UpixWasmBridge } from './wasm-bridge.js';
import { resizeImageU8 } from './resize.js';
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

    if (msg.type === 'resize') {
      if (!bridge) {
        try {
          bridge = await UpixWasmBridge.create();
        } catch {
          bridge = null;
        }
      }
      const srcU8 = new Uint8Array(msg.pixelsBuffer);
      const out = typeof bridge?.resizeImageU8 === 'function'
        ? bridge.resizeImageU8(
          srcU8,
          msg.srcW,
          msg.srcH,
          msg.dstW,
          msg.dstH,
          msg.channels,
          msg.filter,
          resizeImageU8,
        )
        : resizeImageU8(
          srcU8,
          msg.srcW,
          msg.srcH,
          msg.dstW,
          msg.dstH,
          msg.channels,
          msg.filter,
        );
      self.postMessage(
        {
          type: 'resized',
          reqId: msg.reqId,
          outBuffer: out.buffer,
        },
        [out.buffer],
      );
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
      const resizeOpt = msg.resize ? { ...msg.resize, fallback: resizeImageU8 } : null;
      bridge.encodePng(
        pixelsU8,
        msg.width,
        msg.height,
        msg.channels,
        msg.quality,
        msg.pngLevel,
        msg.xmp,
        metadata,
        resizeOpt,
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
      const resizeOpt = msg.resize ? { ...msg.resize, fallback: resizeImageU8 } : null;
      bridge.encodeJpeg(
        pixelsU8,
        msg.width,
        msg.height,
        msg.channels,
        msg.quality,
        msg.jpegSubsampling,
        msg.xmp,
        metadata,
        resizeOpt,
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
      const resizeOpt = msg.resize ? { ...msg.resize, fallback: resizeImageU8 } : null;
      bridge.encodeWebpLossless(
        pixelsU8,
        msg.width,
        msg.height,
        msg.channels,
        msg.xmp,
        resizeOpt,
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
