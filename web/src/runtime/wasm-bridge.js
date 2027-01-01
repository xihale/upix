// Zero-dependency bridge to `crates/upix-wasm` C ABI exports.
// Works identically on the main thread and inside dedicated Web Workers,
// and safely re-reads `memory.buffer` after every WASM call in case linear
// memory grew (`memory.grow`).

import { t } from '../i18n/index.js';
import { resizeImageU8 as resizeImageU8Js } from './resize.js';

function resizeFilterToCode(filter) {
  return filter === 'bicubic' ? 1 : 0;
}

const WASM_SIMD_PROBE = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7b, 0x03,
  0x02, 0x01, 0x00, 0x0a, 0x0a, 0x01, 0x08, 0x00,
  0x41, 0x00, 0xfd, 0x0f, 0xfd, 0x62, 0x0b,
]);

export function supportsWasmSimd128() {
  try {
    return typeof WebAssembly === 'object' && WebAssembly.validate(WASM_SIMD_PROBE);
  } catch {
    return false;
  }
}

function defaultWasmUrl(simd) {
  const base = (typeof import.meta !== 'undefined' && import.meta.env && import.meta.env.BASE_URL)
    ? import.meta.env.BASE_URL
    : './';
  const normalized = base.endsWith('/') ? base : `${base}/`;
  const file = simd ? 'wasm/upix_wasm.wasm' : 'wasm/upix_wasm_scalar.wasm';
  if (typeof document !== 'undefined' && document.baseURI) {
    return new URL(`${normalized}${file}`, document.baseURI).href;
  }
  if (typeof self !== 'undefined' && self.location) {
    return new URL(`${normalized}${file}`, self.location.href).href;
  }
  return `${normalized}${file}`;
}

const WASM_MAGIC = [0x00, 0x61, 0x73, 0x6d];
export const MODEL_LOAD_CHUNK_BYTES = 1024 * 1024;

export class WasmBootError extends Error {
  constructor(code, message, detail = '', options = undefined) {
    super(message, options);
    this.name = 'WasmBootError';
    this.code = code;
    this.detail = detail;
  }
}

function normalizeMime(contentType) {
  return String(contentType || '').split(';')[0].trim().toLowerCase();
}

function isAllowedWasmMime(mime) {
  return !mime || mime === 'application/wasm' || mime === 'application/octet-stream';
}

function hasWasmMagic(bytes) {
  return bytes.byteLength >= 4
    && bytes[0] === WASM_MAGIC[0]
    && bytes[1] === WASM_MAGIC[1]
    && bytes[2] === WASM_MAGIC[2]
    && bytes[3] === WASM_MAGIC[3];
}

function formatHeaderHex(bytes) {
  const head = bytes.subarray(0, Math.min(4, bytes.byteLength));
  if (!head.length) return 'empty payload';
  return [...head].map(b => `0x${b.toString(16).padStart(2, '0')}`).join(' ');
}

function sanitizeErrorDetail(err) {
  const raw = err instanceof Error ? err.message : String(err ?? '');
  return raw.split('\n')[0].trim();
}

let cachedCompiledModulePromise = null;

async function compileUpixWasmModule(customUrl) {
  if (!customUrl && cachedCompiledModulePromise) {
    return cachedCompiledModulePromise;
  }
  const load = async () => {
    const simd = supportsWasmSimd128();
    let targetUrl = customUrl || defaultWasmUrl(simd);
    let resp;
    try {
      resp = await fetch(targetUrl);
      if (!resp.ok && !simd && !customUrl) {
        targetUrl = defaultWasmUrl(true);
        resp = await fetch(targetUrl);
      }
    } catch (err) {
      throw new WasmBootError(
        'WASM_FETCH_FAILED',
        t('runtime.wasmFetchFailed'),
        `${targetUrl}: ${sanitizeErrorDetail(err)}`,
        { cause: err },
      );
    }

    if (!resp.ok) {
      const statusLine = `HTTP ${resp.status}${resp.statusText ? ` ${resp.statusText}` : ''}`;
      throw new WasmBootError(
        'WASM_HTTP_ERROR',
        t('runtime.wasmHttpError', { status: resp.status }),
        `${statusLine} (${targetUrl})`,
      );
    }

    const contentType = (resp.headers?.get?.('content-type') || '').trim();
    const mime = normalizeMime(contentType);
    if (!isAllowedWasmMime(mime)) {
      throw new WasmBootError(
        'WASM_INVALID_MIME',
        t('runtime.wasmInvalidPayload'),
        `Content-Type: ${contentType} (${targetUrl})`,
      );
    }

    if (mime === 'application/wasm' && typeof WebAssembly.compileStreaming === 'function') {
      try {
        return await WebAssembly.compileStreaming(resp.clone());
      } catch {
        // Fall through to byte validation so invalid payloads produce a typed error.
      }
    }

    const bytes = new Uint8Array(await resp.arrayBuffer());
    if (!hasWasmMagic(bytes)) {
      throw new WasmBootError(
        'WASM_INVALID_MAGIC',
        t('runtime.wasmInvalidPayload'),
        `Unexpected header (${formatHeaderHex(bytes)}, ${bytes.byteLength} B) for ${targetUrl}; expected WASM magic 00 61 73 6d`,
      );
    }

    try {
      return await WebAssembly.compile(bytes);
    } catch (err) {
      throw new WasmBootError(
        'WASM_COMPILE_FAILED',
        t('runtime.wasmCompileFailed'),
        `${sanitizeErrorDetail(err)} (${targetUrl})`,
        { cause: err },
      );
    }
  };

  if (!customUrl) {
    cachedCompiledModulePromise = load().catch((err) => {
      cachedCompiledModulePromise = null;
      throw err;
    });
    return cachedCompiledModulePromise;
  }
  return load();
}

export class UpixWasmBridge {
  constructor(instance, moduleRef) {
    this.instance = instance;
    this.module = moduleRef;
    this.exports = instance.exports;
    this.memory = instance.exports.memory;
    this.encoder = new TextEncoder();
    this.decoder = new TextDecoder('utf-8');
    this.inferInPtr = 0;
    this.inferInCap = 0;
    this.inferOutPtr = 0;
    this.inferOutCap = 0;
  }

  static async create(compiledModuleOrUrl) {
    const mod = compiledModuleOrUrl instanceof WebAssembly.Module
      ? compiledModuleOrUrl
      : await compileUpixWasmModule(compiledModuleOrUrl);
    const instance = await WebAssembly.instantiate(mod, {});
    return new UpixWasmBridge(instance, mod);
  }

  dispose() {
    if (this.exports) {
      if (this.inferInPtr && this.inferInCap > 0) {
        this.free(this.inferInPtr, this.inferInCap);
      }
      if (this.inferOutPtr && this.inferOutCap > 0) {
        this.free(this.inferOutPtr, this.inferOutCap);
      }
    }
    this.inferInPtr = 0;
    this.inferInCap = 0;
    this.inferOutPtr = 0;
    this.inferOutCap = 0;
    this.instance = null;
    this.module = null;
    this.exports = null;
    this.memory = null;
  }

  u8() {
    return new Uint8Array(this.memory.buffer);
  }

  ensureScratch(ptrKey, capKey, byteLen) {
    if (this[capKey] >= byteLen && this[ptrKey]) {
      return this[ptrKey];
    }
    if (this[ptrKey] && this[capKey] > 0) {
      this.exports.upix_dealloc(this[ptrKey] >>> 0, this[capKey] >>> 0);
      this[ptrKey] = 0;
      this[capKey] = 0;
    }
    const ptr = this.exports.upix_alloc(byteLen) >>> 0;
    if (!ptr) {
      throw new Error(t('runtime.wasmBufAllocFailed', { bytes: byteLen }));
    }
    this[ptrKey] = ptr;
    this[capKey] = byteLen;
    return ptr;
  }

  createScratchBuffer(onAllocFailed) {
    let ptr = 0;
    let cap = 0;
    return {
      get ptr() {
        return ptr;
      },
      get cap() {
        return cap;
      },
      ensure: (byteLen) => {
        if (cap >= byteLen && ptr) {
          return ptr;
        }
        if (ptr && cap > 0) {
          this.free(ptr, cap);
          ptr = 0;
          cap = 0;
        }
        const nextPtr = this.exports.upix_alloc(byteLen) >>> 0;
        if (!nextPtr) {
          ptr = 0;
          cap = 0;
          throw onAllocFailed(byteLen);
        }
        ptr = nextPtr;
        cap = byteLen;
        return ptr;
      },
      dispose: () => {
        if (ptr && cap > 0) {
          this.free(ptr, cap);
        }
        ptr = 0;
        cap = 0;
      },
    };
  }

  withPayloadAndMetadata(payloadBytes, xmp, metadata, fn) {
    let payload = { ptr: 0, len: 0 };
    let xmpBuf = { ptr: 0, len: 0 };
    let exif = { ptr: 0, len: 0 };
    let icc = { ptr: 0, len: 0 };
    try {
      payload = this.allocBytes(payloadBytes);
      xmpBuf = this.allocString(xmp);
      exif = this.allocBytes(metadata?.exif);
      icc = this.allocBytes(metadata?.icc);
      return fn(payload, xmpBuf, exif, icc);
    } finally {
      this.free(payload.ptr, payload.len);
      this.free(xmpBuf.ptr, xmpBuf.len);
      this.free(exif.ptr, exif.len);
      this.free(icc.ptr, icc.len);
    }
  }

  withEncodedPixelsAndMetadata(pixelsU8, width, height, channels, xmp, metadata, resize, fn) {
    const needsResize = Boolean(
      resize
      && resize.srcW > 0
      && resize.srcH > 0
      && resize.dstW > 0
      && resize.dstH > 0
      && (resize.srcW !== resize.dstW || resize.srcH !== resize.dstH),
    );
    if (!needsResize) {
      return this.withPayloadAndMetadata(pixelsU8, xmp, metadata, (px, x, exif, icc) => (
        fn(px, width, height, x, exif, icc)
      ));
    }

    const { srcW, srcH, dstW, dstH, filter = 'lanczos3' } = resize;
    if (typeof this.exports?.upix_resize_image_u8 !== 'function') {
      const resized = resizeImageU8Js(pixelsU8, srcW, srcH, dstW, dstH, channels, filter);
      return this.withPayloadAndMetadata(resized, xmp, metadata, (px, x, exif, icc) => (
        fn(px, dstW, dstH, x, exif, icc)
      ));
    }

    const srcBytes = srcW * srcH * channels;
    const dstBytes = dstW * dstH * channels;
    if (!(pixelsU8 instanceof Uint8Array) || pixelsU8.byteLength < srcBytes) {
      throw new Error('resizeImageU8 source buffer is smaller than srcW * srcH * channels');
    }

    let srcAlloc = { ptr: 0, len: 0 };
    let dstPtr = 0;
    let xmpBuf = { ptr: 0, len: 0 };
    let exif = { ptr: 0, len: 0 };
    let icc = { ptr: 0, len: 0 };
    try {
      const srcView = pixelsU8.byteLength === srcBytes ? pixelsU8 : pixelsU8.subarray(0, srcBytes);
      srcAlloc = this.allocBytes(srcView);
      dstPtr = this.exports.upix_alloc(dstBytes) >>> 0;
      if (!dstPtr) {
        throw new Error(t('runtime.wasmMemAllocFailed', { bytes: dstBytes }));
      }
      const rc = this.exports.upix_resize_image_u8(
        srcAlloc.ptr,
        srcAlloc.len,
        srcW,
        srcH,
        dstPtr,
        dstBytes,
        dstW,
        dstH,
        channels,
        resizeFilterToCode(filter),
      );
      if (rc !== 0) {
        throw new Error(this.readLastError());
      }
      // Free source pixels immediately so source and encoded output never coexist in WASM memory.
      this.free(srcAlloc.ptr, srcAlloc.len);
      srcAlloc = { ptr: 0, len: 0 };

      xmpBuf = this.allocString(xmp);
      exif = this.allocBytes(metadata?.exif);
      icc = this.allocBytes(metadata?.icc);
      return fn({ ptr: dstPtr, len: dstBytes }, dstW, dstH, xmpBuf, exif, icc);
    } finally {
      this.free(srcAlloc.ptr, srcAlloc.len);
      this.free(dstPtr, dstBytes);
      this.free(xmpBuf.ptr, xmpBuf.len);
      this.free(exif.ptr, exif.len);
      this.free(icc.ptr, icc.len);
    }
  }

  allocBytes(bytes) {
    if (!bytes || bytes.byteLength === 0) {
      return { ptr: 0, len: 0 };
    }
    const view = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const ptr = this.exports.upix_alloc(view.byteLength) >>> 0;
    if (!ptr) {
      throw new Error(t('runtime.wasmMemAllocFailed', { bytes: view.byteLength }));
    }
    this.u8().set(view, ptr);
    return { ptr, len: view.byteLength };
  }

  allocString(str) {
    if (!str) return { ptr: 0, len: 0 };
    return this.allocBytes(this.encoder.encode(str));
  }

  free(ptr, len) {
    if (ptr && len > 0 && this.exports) {
      this.exports.upix_dealloc(ptr >>> 0, len >>> 0);
    }
  }

  readLastError() {
    const ptr = this.exports.upix_last_error_ptr() >>> 0;
    const len = this.exports.upix_last_error_len() >>> 0;
    if (!ptr || !len) return t('runtime.wasmUnknownError');
    return this.decoder.decode(new Uint8Array(this.memory.buffer, ptr, len));
  }

  readResultBytesCopy() {
    const ptr = this.exports.upix_result_ptr() >>> 0;
    const len = this.exports.upix_result_len() >>> 0;
    if (!ptr || !len) return new Uint8Array(0);
    return new Uint8Array(this.memory.buffer, ptr, len).slice();
  }

  /**
   * Zero-copy view over the last WASM result buffer. The view is only valid
   * until the next WASM call (the slot is freed/replaced) and detached if
   * linear memory grows — hand it to `new Blob([...])` synchronously so the
   * bytes move into blob storage without an intermediate JS-heap copy.
   */
  readResultBytesView() {
    const ptr = this.exports.upix_result_ptr() >>> 0;
    const len = this.exports.upix_result_len() >>> 0;
    if (!ptr || !len) return new Uint8Array(0);
    return new Uint8Array(this.memory.buffer, ptr, len);
  }

  readResultText() {
    const ptr = this.exports.upix_result_ptr() >>> 0;
    const len = this.exports.upix_result_len() >>> 0;
    if (!ptr || !len) return '';
    return this.decoder.decode(new Uint8Array(this.memory.buffer, ptr, len));
  }

  readResultJson() {
    const text = this.readResultText();
    return text ? JSON.parse(text) : null;
  }

  getCatalog() {
    const rc = this.exports.upix_catalog_json();
    if (rc !== 0) throw new Error(this.readLastError());
    return this.readResultJson() || [];
  }

  classifyModel(name) {
    const n = this.allocString(name);
    try {
      const rc = this.exports.upix_classify_model_json(n.ptr, n.len);
      if (rc !== 0) throw new Error(this.readLastError());
      return this.readResultJson();
    } finally {
      this.free(n.ptr, n.len);
    }
  }

  sha256Hex(bytes) {
    const b = this.allocBytes(bytes);
    try {
      const rc = this.exports.upix_sha256_hex(b.ptr, b.len);
      if (rc !== 0) throw new Error(this.readLastError());
      return this.readResultText();
    } finally {
      this.free(b.ptr, b.len);
    }
  }

  /**
   * Parse `.param` + `.bin` inside WASM, returning `{ handle, meta, getWeightsView() }`.
   * Streams `.bin` in fixed chunks when streaming ABI exports are available so the full
   * raw `.bin` buffer never coexists with expanded FP32 weights in WASM linear memory.
   */
  loadModel(name, paramText, binBytes) {
    const view = !binBytes
      ? new Uint8Array(0)
      : (binBytes instanceof Uint8Array ? binBytes : new Uint8Array(binBytes));
    const hasStreamingAbi = typeof this.exports.upix_model_load_begin === 'function'
      && typeof this.exports.upix_model_load_chunk === 'function'
      && typeof this.exports.upix_model_load_finish === 'function';

    let handle = 0;
    if (hasStreamingAbi) {
      let streamHandle;
      let n = { ptr: 0, len: 0 };
      let p = { ptr: 0, len: 0 };
      try {
        n = this.allocString(name);
        p = this.allocString(paramText);
        streamHandle = this.exports.upix_model_load_begin(
          n.ptr,
          n.len,
          p.ptr,
          p.len,
          view.byteLength,
        ) >>> 0;
        if (!streamHandle) {
          throw new Error(this.readLastError());
        }
      } finally {
        this.free(n.ptr, n.len);
        this.free(p.ptr, p.len);
      }

      let finished = false;
      try {
        if (view.byteLength > 0) {
          const chunkCap = Math.min(view.byteLength, MODEL_LOAD_CHUNK_BYTES);
          const chunkPtr = this.exports.upix_alloc(chunkCap) >>> 0;
          if (!chunkPtr) {
            throw new Error(t('runtime.wasmMemAllocFailed', { bytes: chunkCap }));
          }
          try {
            for (let offset = 0; offset < view.byteLength; offset += chunkCap) {
              const chunkLen = Math.min(chunkCap, view.byteLength - offset);
              this.u8().set(view.subarray(offset, offset + chunkLen), chunkPtr);
              const rc = this.exports.upix_model_load_chunk(streamHandle, chunkPtr, chunkLen);
              if (rc !== 0) {
                throw new Error(this.readLastError());
              }
            }
          } finally {
            this.free(chunkPtr, chunkCap);
          }
        }
        finished = true;
        handle = this.exports.upix_model_load_finish(streamHandle) >>> 0;
        if (!handle) {
          throw new Error(this.readLastError());
        }
      } catch (err) {
        if (!finished && typeof this.exports.upix_model_load_abort === 'function') {
          this.exports.upix_model_load_abort(streamHandle);
        }
        throw err;
      }
    } else {
      let n = { ptr: 0, len: 0 };
      let p = { ptr: 0, len: 0 };
      let b = { ptr: 0, len: 0 };
      try {
        n = this.allocString(name);
        p = this.allocString(paramText);
        b = this.allocBytes(view);
        handle = this.exports.upix_model_load(n.ptr, n.len, p.ptr, p.len, b.ptr, b.len) >>> 0;
        if (!handle) {
          throw new Error(this.readLastError());
        }
      } finally {
        this.free(n.ptr, n.len);
        this.free(p.ptr, p.len);
        this.free(b.ptr, b.len);
      }
    }

    const metaRc = this.exports.upix_model_meta_json(handle);
    if (metaRc !== 0) {
      this.exports.upix_model_free(handle);
      throw new Error(this.readLastError());
    }
    const meta = this.readResultJson();

    return {
      handle,
      meta,
      getWeightsView: () => {
        const wPtr = this.exports.upix_model_weights_ptr(handle) >>> 0;
        const wLen = this.exports.upix_model_weights_len(handle) >>> 0;
        if (!wPtr || !wLen) return new Float32Array(0);
        return new Float32Array(this.memory.buffer, wPtr, wLen);
      },
      dispose: () => {
        this.freeModel(handle);
      },
    };
  }

  freeModel(handle) {
    if (handle && this.exports) {
      this.exports.upix_model_free(handle >>> 0);
    }
  }

  /**
   * Run one HWC `Float32Array` tile through the Rust SIMD128 CPU engine.
   */
  inferTileCpu(handle, inputF32, width, height, channels, scale) {
    const inByteLen = inputF32.byteLength;
    const outFloats = (width * scale) * (height * scale) * channels;
    const outByteLen = outFloats * 4;
    const inPtr = this.ensureScratch('inferInPtr', 'inferInCap', inByteLen);
    const outPtr = this.ensureScratch('inferOutPtr', 'inferOutCap', outByteLen);

    new Float32Array(this.memory.buffer, inPtr, inputF32.length).set(inputF32);
    const rc = this.exports.upix_model_infer_f32(
      handle >>> 0,
      inPtr,
      outPtr,
      width,
      height,
      channels,
    );
    if (rc !== 0) {
      throw new Error(this.readLastError());
    }
    return new Float32Array(this.memory.buffer, outPtr, outFloats).slice();
  }

  computeTileLayout(width, height, tileSize, overlap) {
    const rc = this.exports.upix_compute_tile_layout_json(width, height, tileSize, overlap);
    if (rc !== 0) throw new Error(this.readLastError());
    return this.readResultJson() || [];
  }

  /**
   * Pin a source `u8` image inside WASM memory so repeated `extractTileU8` calls
   * across dozens of tiles avoid re-copying the full image!
   */
  pinImageU8(pixelsU8, width, height, srcChannels) {
    const alloc = this.allocBytes(pixelsU8);
    const tileScratch = this.createScratchBuffer(() => new Error(t('runtime.wasmTileAllocFailed')));
    let disposed = false;
    const extractTileView = (region, dstChannels) => {
      const outLen = region.width * region.height * dstChannels;
      const outBytes = outLen * 4;
      const tilePtr = tileScratch.ensure(outBytes);
      const rc = this.exports.upix_extract_tile_u8(
        alloc.ptr,
        width,
        height,
        srcChannels,
        dstChannels,
        region.x,
        region.y,
        region.width,
        region.height,
        tilePtr,
      );
      if (rc !== 0) throw new Error(this.readLastError());
      return new Float32Array(this.memory.buffer, tilePtr, outLen);
    };
    const scaleChannel = (channelOffset, dstW, dstH) => {
      if (disposed) {
        throw new Error('Cannot scale channel on a disposed pinned image');
      }
      if (channelOffset < 0 || channelOffset >= srcChannels) {
        throw new Error(`Invalid channel offset ${channelOffset} for srcChannels=${srcChannels}`);
      }
      if (typeof this.exports.upix_bicubic_scale_channel_u8 === 'function') {
        const dstBytes = dstW * dstH;
        const dstPtr = this.exports.upix_alloc(dstBytes) >>> 0;
        if (!dstPtr) {
          throw new Error(t('runtime.wasmAlphaScaleAllocFailed'));
        }
        try {
          this.exports.upix_bicubic_scale_channel_u8(
            alloc.ptr,
            width,
            height,
            srcChannels,
            channelOffset,
            dstPtr,
            dstW,
            dstH,
          );
          return new Uint8Array(this.memory.buffer, dstPtr, dstBytes).slice();
        } finally {
          this.free(dstPtr, dstBytes);
        }
      }
      const srcPx = width * height;
      const channelIn = new Uint8Array(srcPx);
      const srcView = new Uint8Array(this.memory.buffer, alloc.ptr, srcPx * srcChannels);
      for (let i = 0; i < srcPx; i += 1) {
        channelIn[i] = srcView[i * srcChannels + channelOffset];
      }
      return this.bicubicScaleU8(channelIn, width, height, dstW, dstH);
    };
    return {
      extractTileView,
      extractTile: (region, dstChannels) => extractTileView(region, dstChannels).slice(),
      scaleChannel,
      dispose: () => {
        if (!disposed) {
          disposed = true;
          tileScratch.dispose();
          this.free(alloc.ptr, alloc.len);
        }
      },
    };
  }

  /**
   * Create a persistent WASM float blend accumulator using `upix_core::TileProcessor::blend_tile`
   * (`w * w` quadratic edge fade) + `finalize_accum_to_u8`.
   */
  createBlendSession(outWidth, outHeight, modelChannels, outChannels) {
    const px = outWidth * outHeight;
    const accumBytes = px * modelChannels * 4;
    const weightBytes = px * 4;
    const accumPtr = this.exports.upix_alloc(accumBytes) >>> 0;
    const weightPtr = this.exports.upix_alloc(weightBytes) >>> 0;
    if (!accumPtr || !weightPtr) {
      if (accumPtr) this.free(accumPtr, accumBytes);
      if (weightPtr) this.free(weightPtr, weightBytes);
      throw new Error(t('runtime.wasmBlendOom'));
    }
    this.u8().fill(0, accumPtr, accumPtr + accumBytes);
    this.u8().fill(0, weightPtr, weightPtr + weightBytes);

    const tileScratch = this.createScratchBuffer(() => new Error(t('runtime.wasmBlendTileAllocFailed')));
    let disposed = false;
    return {
      blendTile: (tileF32, region, scale, overlap) => {
        const tilePtr = tileScratch.ensure(tileF32.byteLength);
        new Float32Array(this.memory.buffer, tilePtr, tileF32.length).set(tileF32);
        this.exports.upix_blend_tile(
          tilePtr,
          accumPtr,
          weightPtr,
          outWidth,
          outHeight,
          modelChannels,
          region.x,
          region.y,
          region.width,
          region.height,
          scale,
          overlap,
        );
      },
      finalizeToU8: (alphaPlaneU8 = null) => {
        const outBytes = px * outChannels;
        const outPtr = this.exports.upix_alloc(outBytes) >>> 0;
        if (!outPtr) throw new Error(t('runtime.wasmFinalBufAllocFailed'));
        let alphaAlloc = { ptr: 0, len: 0 };
        try {
          if (alphaPlaneU8 && alphaPlaneU8.byteLength > 0) {
            alphaAlloc = this.allocBytes(alphaPlaneU8);
          }
          this.exports.upix_finalize_blend_u8(
            accumPtr,
            weightPtr,
            alphaAlloc.ptr,
            outPtr,
            outWidth,
            outHeight,
            modelChannels,
            outChannels,
          );
          return new Uint8Array(this.memory.buffer, outPtr, outBytes).slice();
        } finally {
          this.free(alphaAlloc.ptr, alphaAlloc.len);
          this.free(outPtr, outBytes);
        }
      },
      dispose: () => {
        if (!disposed) {
          disposed = true;
          tileScratch.dispose();
          this.free(accumPtr, accumBytes);
          this.free(weightPtr, weightBytes);
        }
      },
    };
  }

  bicubicScaleU8(srcU8, srcW, srcH, dstW, dstH) {
    if (srcW === dstW && srcH === dstH) {
      return srcU8.slice();
    }
    const srcAlloc = this.allocBytes(srcU8);
    const dstBytes = dstW * dstH;
    const dstPtr = this.exports.upix_alloc(dstBytes) >>> 0;
    if (!dstPtr) {
      this.free(srcAlloc.ptr, srcAlloc.len);
      throw new Error(t('runtime.wasmAlphaScaleAllocFailed'));
    }
    try {
      this.exports.upix_bicubic_scale_u8(srcAlloc.ptr, srcW, srcH, dstPtr, dstW, dstH);
      return new Uint8Array(this.memory.buffer, dstPtr, dstBytes).slice();
    } finally {
      this.free(srcAlloc.ptr, srcAlloc.len);
      this.free(dstPtr, dstBytes);
    }
  }

  resizeImageU8(srcU8, srcW, srcH, dstW, dstH, channels, filter = 'lanczos3') {
    if (!(srcU8 instanceof Uint8Array)) {
      throw new Error('resizeImageU8 expects a Uint8Array source buffer');
    }
    if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
      throw new Error('resizeImageU8 dimensions must be positive');
    }
    if (channels < 1 || channels > 4) {
      throw new Error(`resizeImageU8 unsupported channel count: ${channels}`);
    }
    const srcBytes = srcW * srcH * channels;
    if (srcU8.byteLength < srcBytes) {
      throw new Error('resizeImageU8 source buffer is smaller than srcW * srcH * channels');
    }
    if (srcW === dstW && srcH === dstH) {
      return srcU8.slice(0, srcBytes);
    }
    if (typeof this.exports?.upix_resize_image_u8 !== 'function') {
      return resizeImageU8Js(srcU8, srcW, srcH, dstW, dstH, channels, filter);
    }

    const dstBytes = dstW * dstH * channels;
    const srcView = srcU8.byteLength === srcBytes ? srcU8 : srcU8.subarray(0, srcBytes);
    const srcAlloc = this.allocBytes(srcView);
    const dstPtr = this.exports.upix_alloc(dstBytes) >>> 0;
    if (!dstPtr) {
      this.free(srcAlloc.ptr, srcAlloc.len);
      throw new Error(t('runtime.wasmMemAllocFailed', { bytes: dstBytes }));
    }
    try {
      const rc = this.exports.upix_resize_image_u8(
        srcAlloc.ptr,
        srcAlloc.len,
        srcW,
        srcH,
        dstPtr,
        dstBytes,
        dstW,
        dstH,
        channels,
        resizeFilterToCode(filter),
      );
      if (rc !== 0) {
        throw new Error(this.readLastError());
      }
      return new Uint8Array(this.memory.buffer, dstPtr, dstBytes).slice();
    } finally {
      this.free(srcAlloc.ptr, srcAlloc.len);
      this.free(dstPtr, dstBytes);
    }
  }

  probeSrMarker(fileBytes) {
    const b = this.allocBytes(fileBytes);
    try {
      const rc = this.exports.upix_probe_sr_marker_json(b.ptr, b.len);
      if (rc !== 0) return null;
      return this.readResultJson();
    } finally {
      this.free(b.ptr, b.len);
    }
  }

  buildSrXmp(modelName, scale, tsSec = Math.floor(Date.now() / 1000)) {
    const m = this.allocString(modelName);
    try {
      const rc = this.exports.upix_build_sr_xmp(m.ptr, m.len, scale, BigInt(tsSec));
      if (rc !== 0) throw new Error(this.readLastError());
      return this.readResultText();
    } finally {
      this.free(m.ptr, m.len);
    }
  }

  extractMetadata(fileBytes) {
    if (!fileBytes || fileBytes.byteLength === 0 || typeof this.exports.upix_extract_metadata !== 'function') {
      return { exif: null, icc: null };
    }
    const b = this.allocBytes(fileBytes);
    try {
      const rc = this.exports.upix_extract_metadata(b.ptr, b.len);
      if (rc !== 0) {
        console.warn('[Upix] extractMetadata failed:', this.readLastError());
        return { exif: null, icc: null };
      }
      const view = this.readResultBytesView();
      if (view.byteLength < 8) {
        return { exif: null, icc: null };
      }
      const dv = new DataView(view.buffer, view.byteOffset, view.byteLength);
      const exifLen = dv.getUint32(0, true);
      const iccLen = dv.getUint32(4, true);
      if (8 + exifLen + iccLen > view.byteLength) {
        return { exif: null, icc: null };
      }
      const exif = exifLen > 0 ? view.slice(8, 8 + exifLen) : null;
      const icc = iccLen > 0 ? view.slice(8 + exifLen, 8 + exifLen + iccLen) : null;
      return { exif, icc };
    } catch (err) {
      console.warn('[Upix] extractMetadata error:', err);
      return { exif: null, icc: null };
    } finally {
      this.free(b.ptr, b.len);
    }
  }

  encodePng(pixelsU8, width, height, channels, quality = 90, pngLevel = -1, xmp = '', metadata = null, resize = null) {
    return this.withEncodedPixelsAndMetadata(
      pixelsU8,
      width,
      height,
      channels,
      xmp,
      metadata,
      resize,
      (px, outW, outH, x, exif, icc) => {
        const rc = this.exports.upix_encode_png(
          px.ptr,
          px.len,
          outW,
          outH,
          channels,
          quality,
          pngLevel,
          x.ptr,
          x.len,
          exif.ptr,
          exif.len,
          icc.ptr,
          icc.len,
        );
        if (rc !== 0) throw new Error(this.readLastError());
        return this.readResultBytesView();
      },
    );
  }

  encodeJpeg(pixelsU8, width, height, channels, quality = 92, subsampling = 420, xmp = '', metadata = null, resize = null) {
    return this.withEncodedPixelsAndMetadata(
      pixelsU8,
      width,
      height,
      channels,
      xmp,
      metadata,
      resize,
      (px, outW, outH, x, exif, icc) => {
        const rc = this.exports.upix_encode_jpeg(
          px.ptr,
          px.len,
          outW,
          outH,
          channels,
          quality,
          subsampling,
          x.ptr,
          x.len,
          exif.ptr,
          exif.len,
          icc.ptr,
          icc.len,
        );
        if (rc !== 0) throw new Error(this.readLastError());
        return this.readResultBytesView();
      },
    );
  }

  encodeWebpLossless(pixelsU8, width, height, channels, xmp = '', resize = null) {
    return this.withEncodedPixelsAndMetadata(
      pixelsU8,
      width,
      height,
      channels,
      xmp,
      null,
      resize,
      (px, outW, outH, x) => {
        const rc = this.exports.upix_encode_webp_lossless(
          px.ptr,
          px.len,
          outW,
          outH,
          channels,
          x.ptr,
          x.len,
        );
        if (rc !== 0) throw new Error(this.readLastError());
        return this.readResultBytesView();
      },
    );
  }

  webpAttachMetadata(webpBytes, xmp = '', metadata = null) {
    const hasExif = Boolean(metadata?.exif?.byteLength);
    const hasIcc = Boolean(metadata?.icc?.byteLength);
    if (!xmp && !hasExif && !hasIcc) {
      return webpBytes instanceof Uint8Array ? webpBytes : new Uint8Array(webpBytes);
    }
    return this.withPayloadAndMetadata(webpBytes, xmp, metadata, (w, x, exif, icc) => {
      const fn = this.exports.upix_webp_attach_metadata;
      const rc = typeof fn === 'function'
        ? fn(w.ptr, w.len, x.ptr, x.len, exif.ptr, exif.len, icc.ptr, icc.len)
        : this.exports.upix_webp_attach_xmp(w.ptr, w.len, x.ptr, x.len);
      if (rc !== 0) {
        console.warn('[Upix] webpAttachMetadata failed:', this.readLastError());
        return webpBytes instanceof Uint8Array ? webpBytes : new Uint8Array(webpBytes);
      }
      return this.readResultBytesView();
    });
  }

  webpAttachXmp(webpBytes, xmp) {
    return this.webpAttachMetadata(webpBytes, xmp, null);
  }
}
