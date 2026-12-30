// Lazily initialized, reusable dedicated Web Worker manager for WASM PNG/JPEG encoding
// and post-upscale image resizing.

import { getLocale } from '../i18n/index.js';
import { WorkerRpcSlot, createAbortError } from './worker-rpc-slot.js';

function toTransferableBuffer(pixelsU8) {
  if (
    pixelsU8.byteOffset === 0
    && pixelsU8.byteLength === pixelsU8.buffer.byteLength
  ) {
    return pixelsU8.buffer;
  }
  return pixelsU8.slice().buffer;
}

export class EncodeWorkerManager {
  constructor(hostBridgeOrGetter) {
    this._getHostBridge = typeof hostBridgeOrGetter === 'function'
      ? hostBridgeOrGetter
      : () => hostBridgeOrGetter;
    this.slot = null;
    this.initPromise = null;
    this.workersSupported = typeof Worker !== 'undefined';
  }

  get hostBridge() {
    return this._getHostBridge();
  }

  set hostBridge(hostBridgeOrGetter) {
    this._getHostBridge = typeof hostBridgeOrGetter === 'function'
      ? hostBridgeOrGetter
      : () => hostBridgeOrGetter;
  }

  async ensureWorker() {
    if (!this.workersSupported || typeof Worker === 'undefined') {
      return null;
    }
    if (this.slot && !this.slot.terminated && !this.initPromise) {
      return this.slot;
    }
    if (!this.initPromise) {
      let createdSlot = null;
      this.initPromise = (async () => {
        try {
          const worker = new Worker(new URL('./encode.worker.js', import.meta.url), {
            type: 'module',
          });
          createdSlot = new WorkerRpcSlot(worker, (failedSlot) => {
            if (this.slot === failedSlot) {
              this.slot = null;
              this.initPromise = null;
            }
            failedSlot.terminate();
          });
          this.slot = createdSlot;
          await createdSlot.request({
            type: 'init',
            wasmModule: this.hostBridge?.module,
            locale: getLocale(),
          });
          if (this.slot !== createdSlot || createdSlot.terminated) {
            return null;
          }
          return createdSlot;
        } catch (err) {
          if (createdSlot) {
            if (this.slot === createdSlot) {
              this.slot = null;
            }
            createdSlot.terminate();
          }
          if (err && err.name === 'AbortError') {
            throw err;
          }
          this.workersSupported = false;
          return null;
        } finally {
          this.initPromise = null;
        }
      })();
    }
    return this.initPromise;
  }

  async runEncode(payload, pixelsU8, signal) {
    if (signal && signal.aborted) {
      throw createAbortError();
    }

    let aborted = false;
    const onAbort = () => {
      aborted = true;
      this.terminate();
    };
    if (signal) {
      signal.addEventListener('abort', onAbort, { once: true });
    }

    try {
      const slot = await this.ensureWorker();
      if (aborted || (signal && signal.aborted)) {
        throw createAbortError();
      }
      if (!slot) {
        return null;
      }

      const pixelsBuffer = toTransferableBuffer(pixelsU8);
      const res = await slot.request(
        {
          ...payload,
          locale: getLocale(),
          pixelsBuffer,
        },
        [pixelsBuffer],
      );
      if (aborted || (signal && signal.aborted)) {
        throw createAbortError();
      }
      return new Uint8Array(res.outBuffer);
    } finally {
      if (signal) {
        signal.removeEventListener('abort', onAbort);
      }
    }
  }

  async encodePng(pixelsU8, width, height, channels, quality = 90, pngLevel = -1, xmp = '', signal, metadata = null, resize = null) {
    return this.runEncode(
      {
        type: 'encode_png',
        width,
        height,
        channels,
        quality,
        pngLevel,
        xmp,
        exifBytes: metadata?.exif || null,
        iccBytes: metadata?.icc || null,
        ...(resize ? { resize } : {}),
      },
      pixelsU8,
      signal,
    );
  }

  async encodeJpeg(pixelsU8, width, height, channels, quality = 92, jpegSubsampling = 420, xmp = '', signal, metadata = null, resize = null) {
    return this.runEncode(
      {
        type: 'encode_jpeg',
        width,
        height,
        channels,
        quality,
        jpegSubsampling,
        xmp,
        exifBytes: metadata?.exif || null,
        iccBytes: metadata?.icc || null,
        ...(resize ? { resize } : {}),
      },
      pixelsU8,
      signal,
    );
  }

  async encodeWebpLossless(pixelsU8, width, height, channels, xmp = '', signal, resize = null) {
    return this.runEncode(
      {
        type: 'encode_webp_lossless',
        width,
        height,
        channels,
        xmp,
        ...(resize ? { resize } : {}),
      },
      pixelsU8,
      signal,
    );
  }

  async resizeImage(pixelsU8, srcW, srcH, dstW, dstH, channels, filter = 'lanczos3', signal) {
    return this.runEncode(
      {
        type: 'resize',
        srcW,
        srcH,
        dstW,
        dstH,
        channels,
        filter,
      },
      pixelsU8,
      signal,
    );
  }

  terminate() {
    this.initPromise = null;
    if (this.slot) {
      const slot = this.slot;
      this.slot = null;
      slot.terminate();
    }
  }

  dispose() {
    this.terminate();
  }
}
