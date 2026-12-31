// Experimental W3C WebNN (`navigator.ml` + `MLGraphBuilder`) backend (`WebNnBackend`).
// Lowers Upix ncnn graphs into native hardware graphs (`gpu` / `npu` / `cpu` MLContext)
// using strictly <=4D intermediate shapes for maximum DirectML / CoreML / XNNPACK / LiteRT compatibility.

import { resolveConvPads, resolveCropBounds, resolveSliceChannels } from './ops-utils.js';
import {
  friendlyWebNnContextError,
  normalizePowerPreference,
  probeWebNn,
  probeWebNnDevice,
  supportsWebNnFp16,
} from './probe.js';
import { t } from '../../i18n/index.js';

const F32_SCRATCH = new Float32Array(1);
const U32_SCRATCH = new Uint32Array(F32_SCRATCH.buffer);
const FP16_MAX_FINITE = 65504;

export function f32ToF16Bits(val) {
  F32_SCRATCH[0] = val;
  const x = U32_SCRATCH[0];
  const sign = (x >>> 16) & 0x8000;
  let exp = ((x >>> 23) & 0xff) - 127 + 15;
  let mant = x & 0x7fffff;
  if (exp <= 0) {
    if (exp < -10) return sign;
    mant = (mant | 0x800000) >>> (1 - exp);
    return sign | ((mant + 0x1000) >>> 13);
  }
  if (exp >= 31) {
    if (exp === 143 && mant !== 0) return sign | 0x7e00;
    return sign | 0x7c00;
  }
  const rounded = mant + 0x1000;
  if (rounded >= 0x800000) {
    exp += 1;
    if (exp >= 31) return sign | 0x7c00;
    return sign | (exp << 10);
  }
  return sign | (exp << 10) | (rounded >>> 13);
}

export function encodeFloat16Buffer(floatSlice) {
  const NativeF16 = globalThis.Float16Array;
  if (typeof NativeF16 === 'function') {
    return new NativeF16(floatSlice);
  }
  const out = new Uint16Array(floatSlice.length);
  for (let i = 0; i < floatSlice.length; i += 1) {
    out[i] = f32ToF16Bits(floatSlice[i]);
  }
  return out;
}

function canRepresentInFp16(weights) {
  if (!weights) return true;
  for (let i = 0; i < weights.length; i += 1) {
    const v = weights[i];
    if (v > 60000 || v < -60000) return false;
  }
  return true;
}

function clampFp16Bound(val) {
  if (!Number.isFinite(val)) {
    return val < 0 ? -FP16_MAX_FINITE : FP16_MAX_FINITE;
  }
  return Math.max(-FP16_MAX_FINITE, Math.min(FP16_MAX_FINITE, val));
}

function tensorDesc(dims, dataType = 'float32') {
  return { dataType, shape: dims };
}

function transposeDeconvWeightsOihwToIohw(src, numOutput, numInput, kh, kw, group) {
  const inG = numInput / group;
  const outG = numOutput / group;
  const maxk = kh * kw;
  const dst = new Float32Array(src.length);
  for (let g = 0; g < group; g += 1) {
    for (let oc = 0; oc < outG; oc += 1) {
      for (let ic = 0; ic < inG; ic += 1) {
        const sBase = ((g * outG + oc) * inG + ic) * maxk;
        const dBase = ((g * inG + ic) * outG + oc) * maxk;
        for (let k = 0; k < maxk; k += 1) {
          dst[dBase + k] = src[sBase + k];
        }
      }
    }
  }
  return dst;
}

function buildKeysHalfScaleKernel(channels) {
  // Exact Keys A=-0.75 cubic weights at u = 0.5 (`fx = 2*dx + 0.5`)
  const k1d = [-3 / 32, 19 / 32, 19 / 32, -3 / 32];
  const kernel = new Float32Array(channels * 16);
  for (let c = 0; c < channels; c += 1) {
    const base = c * 16;
    for (let y = 0; y < 4; y += 1) {
      for (let x = 0; x < 4; x += 1) {
        kernel[base + y * 4 + x] = k1d[y] * k1d[x];
      }
    }
  }
  return kernel;
}

function scalarConst(builder, val, shape = [1, 1, 1, 1], dataType = 'float32') {
  const count = shape.reduce((a, b) => a * b, 1);
  const arr = new Float32Array(count).fill(val);
  const data = dataType === 'float16' ? encodeFloat16Buffer(arr) : arr;
  return builder.constant(tensorDesc(shape, dataType), data);
}

// NCHW edge (replicate) padding built from border `slice` + `concat`.
// `builder.pad(..., { mode: 'edge' })` is not expressible in the TFLite schema,
// so the LiteRT backend (Chrome Linux/Android) rejects the graph at build time;
// slice/concat lower natively everywhere (DirectML / CoreML / XNNPACK / LiteRT).
function edgePadNchw(builder, x, dims, pt, pb, pl, pr) {
  const [n, c, h, w] = dims;
  let y = x;
  if (pt > 0 || pb > 0) {
    const parts = [];
    if (pt > 0) parts.push(builder.slice(y, [0, 0, 0, 0], [n, c, pt, w]));
    parts.push(y);
    if (pb > 0) parts.push(builder.slice(y, [0, 0, h - pb, 0], [n, c, pb, w]));
    y = builder.concat(parts, 2);
  }
  if (pl > 0 || pr > 0) {
    const h2 = h + pt + pb;
    const parts = [];
    if (pl > 0) parts.push(builder.slice(y, [0, 0, 0, 0], [n, c, h2, pl]));
    parts.push(y);
    if (pr > 0) parts.push(builder.slice(y, [0, 0, 0, w - pr], [n, c, h2, pr]));
    y = builder.concat(parts, 3);
  }
  return y;
}

function applyWebNnActivation(builder, x, actType, actParams, useFp16 = false) {
  const computeType = useFp16 ? 'float16' : 'float32';
  switch (actType) {
    case 1:
      return builder.relu(x);
    case 2: {
      const alpha = actParams?.[0] ?? 0.1;
      if (typeof builder.leakyRelu === 'function') {
        return builder.leakyRelu(x, { alpha });
      }
      return builder.max(x, builder.mul(x, scalarConst(builder, alpha, [1, 1, 1, 1], computeType)));
    }
    case 3: {
      const rawMin = actParams?.[0] ?? 0.0;
      const rawMax = actParams?.[1] ?? 1.0;
      const minValue = useFp16 ? clampFp16Bound(rawMin) : rawMin;
      const maxValue = useFp16 ? clampFp16Bound(rawMax) : rawMax;
      return builder.clamp(x, { minValue, maxValue });
    }
    case 4:
      return builder.sigmoid(x);
    case 5: {
      // Mish: x * tanh(softplus(x)). Run exp/softplus in float32 when in FP16
      // because exp(20) overflows binary16 (max finite 65504).
      const x32 = useFp16 ? builder.cast(x, 'float32') : x;
      const clamped = builder.clamp(x32, { minValue: -20.0, maxValue: 20.0 });
      const sp = typeof builder.softplus === 'function'
        ? builder.softplus(clamped)
        : builder.log(builder.add(scalarConst(builder, 1.0, [1, 1, 1, 1], 'float32'), builder.exp(clamped)));
      const hiMask = typeof builder.greater === 'function' && typeof builder.where === 'function'
        ? builder.where(builder.greater(x32, scalarConst(builder, 20.0, [1, 1, 1, 1], 'float32')), x32, sp)
        : sp;
      const mish32 = builder.mul(x32, builder.tanh(hiMask));
      return useFp16 ? builder.cast(mish32, 'float16') : mish32;
    }
    case 6: {
      if (typeof builder.hardSwish === 'function' && (!actParams || actParams.length === 0)) {
        return builder.hardSwish(x);
      }
      const alpha = actParams?.[0] ?? (1 / 6);
      const beta = actParams?.[1] ?? 0.5;
      const gate = builder.clamp(
        builder.add(
          builder.mul(x, scalarConst(builder, alpha, [1, 1, 1, 1], computeType)),
          scalarConst(builder, beta, [1, 1, 1, 1], computeType),
        ),
        { minValue: 0.0, maxValue: 1.0 },
      );
      return builder.mul(x, gate);
    }
    default:
      return x;
  }
}

function hwcToPaddedChw(inputHwc, w, h, c, feedW, feedH, prepad, scratchBuf = null) {
  const total = c * feedH * feedW;
  const out = scratchBuf && scratchBuf.length === total ? scratchBuf : new Float32Array(total);
  const plane = feedW * feedH;
  if (prepad === 0 && feedW === w && feedH === h && c === 3) {
    const rBase = 0;
    const gBase = plane;
    const bBase = plane * 2;
    for (let i = 0; i < plane; i += 1) {
      const s = i * 3;
      out[rBase + i] = inputHwc[s];
      out[gBase + i] = inputHwc[s + 1];
      out[bBase + i] = inputHwc[s + 2];
    }
    return out;
  }
  for (let ch = 0; ch < c; ch += 1) {
    const chBase = ch * plane;
    for (let fy = 0; fy < feedH; fy += 1) {
      const sy = Math.max(0, Math.min(h - 1, fy - prepad));
      const sRow = sy * w * c;
      const dRow = chBase + fy * feedW;
      for (let fx = 0; fx < feedW; fx += 1) {
        const sx = Math.max(0, Math.min(w - 1, fx - prepad));
        out[dRow + fx] = inputHwc[sRow + sx * c + ch];
      }
    }
  }
  return out;
}

function chwToCroppedHwc(srcChw, srcW, srcH, outW, outH, c, dstBuf = null) {
  const total = outW * outH * c;
  const out = dstBuf && dstBuf.length === total ? dstBuf : new Float32Array(total);
  const srcPlane = srcW * srcH;
  if (c === 3 && srcW === outW && srcH === outH) {
    const gBase = srcPlane;
    const bBase = srcPlane * 2;
    for (let i = 0; i < srcPlane; i += 1) {
      const d = i * 3;
      out[d] = srcChw[i];
      out[d + 1] = srcChw[gBase + i];
      out[d + 2] = srcChw[bBase + i];
    }
    return out;
  }
  for (let ch = 0; ch < c; ch += 1) {
    const cBase = ch * srcPlane;
    for (let oy = 0; oy < outH; oy += 1) {
      const sRow = cBase + oy * srcW;
      const dRow = oy * outW * c;
      for (let ox = 0; ox < outW; ox += 1) {
        out[dRow + ox * c + ch] = srcChw[sRow + ox];
      }
    }
  }
  return out;
}

// HWC replicate padding for the in-graph-transpose (HWC I/O) graph path:
// feed(fx, fy) = tile(clamp(fx - prepad, 0, w - 1), clamp(fy - prepad, 0, h - 1)),
// matching `hwcToPaddedChw`'s source mapping. With prepad = 0 only the
// right/bottom edges are replicate-padded (canonical edge tiles); the exact-fit
// case returns `inputHwc` untouched (zero-copy).
function padHwcReplicate(inputHwc, w, h, c, feedW, feedH, prepad, scratchBuf = null) {
  if (prepad === 0 && feedW === w && feedH === h) {
    return inputHwc;
  }
  const total = c * feedH * feedW;
  const out = scratchBuf && scratchBuf.length === total ? scratchBuf : new Float32Array(total);
  for (let fy = 0; fy < feedH; fy += 1) {
    const sy = Math.max(0, Math.min(h - 1, fy - prepad));
    const sRow = sy * w * c;
    const dRow = fy * feedW * c;
    for (let fx = 0; fx < feedW; fx += 1) {
      const sx = Math.max(0, Math.min(w - 1, fx - prepad));
      const s = sRow + sx * c;
      const d = dRow + fx * c;
      if (c === 3) {
        out[d] = inputHwc[s];
        out[d + 1] = inputHwc[s + 1];
        out[d + 2] = inputHwc[s + 2];
      } else {
        for (let ch = 0; ch < c; ch += 1) {
          out[d + ch] = inputHwc[s + ch];
        }
      }
    }
  }
  return out;
}

// Crop an (outW x outH) HWC sub-rectangle starting at (offX, offY); returns
// `srcHwc` itself when the extents already match (zero-copy fast path), or
// reuses `scratchBuf` when provided to avoid per-tile allocations.
export function cropHwc(srcHwc, srcW, srcH, c, outW, outH, offX = 0, offY = 0, scratchBuf = null) {
  if (offX === 0 && offY === 0 && srcW === outW && srcH === outH) {
    return srcHwc;
  }
  const total = outW * outH * c;
  const out = scratchBuf && scratchBuf.length >= total
    ? (scratchBuf.length === total ? scratchBuf : scratchBuf.subarray(0, total))
    : new Float32Array(total);
  const rowLen = outW * c;
  for (let oy = 0; oy < outH; oy += 1) {
    const sOff = ((offY + oy) * srcW + offX) * c;
    out.set(srcHwc.subarray(sOff, sOff + rowLen), oy * rowLen);
  }
  return out;
}

function destroyMlTensor(tensor) {
  if (tensor && typeof tensor.destroy === 'function') {
    try { tensor.destroy(); } catch { /* ignore */ }
  }
}

function destroyCompiledWebNn(compiled) {
  if (!compiled) return;
  const slots = compiled.slots;
  if (slots) {
    for (const slot of slots) {
      destroyMlTensor(slot.inTensor);
      destroyMlTensor(slot.outTensor);
      slot.inTensor = null;
      slot.outTensor = null;
      slot.outReadBuf = null;
      slot.cropBuf = null;
    }
    compiled.slots = null;
  }
  // Slot-0 aliases (read by external cache eviction); already destroyed above.
  compiled.inTensor = null;
  compiled.outTensor = null;
  compiled.canonPadBuf = null;
}

async function readSlotTensor(context, compiled, slot) {
  if (!compiled.useOneArgReadTensor && slot.outReadBuf) {
    try {
      const res = await context.readTensor(slot.outTensor, slot.outReadBuf);
      if (res === undefined) {
        return slot.outReadBuf;
      }
      if (res instanceof ArrayBuffer) {
        return new Float32Array(res);
      }
      if (ArrayBuffer.isView(res)) {
        return res instanceof Float32Array
          ? res
          : new Float32Array(res.buffer, res.byteOffset, Math.floor(res.byteLength / 4));
      }
      return slot.outReadBuf;
    } catch {
      compiled.useOneArgReadTensor = true;
    }
  }
  const outBuffer = await context.readTensor(slot.outTensor);
  if (outBuffer instanceof Float32Array) {
    return outBuffer;
  }
  if (ArrayBuffer.isView(outBuffer)) {
    return new Float32Array(outBuffer.buffer, outBuffer.byteOffset, Math.floor(outBuffer.byteLength / 4));
  }
  return new Float32Array(outBuffer);
}

export const DEFAULT_WEBNN_GRAPH_CACHE_LIMIT = 8;

export class WebNnBackend {
  constructor({ maxGraphCacheEntries = DEFAULT_WEBNN_GRAPH_CACHE_LIMIT } = {}) {
    this.contexts = new Map(); // `${deviceType}:${powerPreference}` -> MLContext
    this.graphCache = new Map(); // `${modelName}:${ctxKey}:${precision}:${feedW}x${feedH}x${c}` -> { graph, ... }
    this.fp16FallbackKeys = new Set(); // `${modelName}:${ctxKey}` keys that failed FP16 graph build
    this.maxGraphCacheEntries = Math.max(1, Math.floor(Number(maxGraphCacheEntries) || DEFAULT_WEBNN_GRAPH_CACHE_LIMIT));
    this.parsedCache = null; // { name, meta, weights: Float32Array }
  }

  evictGraphCacheIfNeeded(protectKey = null) {
    const maxEntries = this.maxGraphCacheEntries;
    if (!(maxEntries > 0) || this.graphCache.size <= maxEntries) return;
    for (const [key, compiled] of this.graphCache) {
      if (this.graphCache.size <= maxEntries) break;
      if (key === protectKey) continue;
      if (compiled && compiled.inFlightCount > 0) continue;
      this.graphCache.delete(key);
      destroyCompiledWebNn(compiled);
    }
  }

  static async probeDevice(deviceType = 'gpu', powerPreference = 'default') {
    return probeWebNnDevice(deviceType, normalizePowerPreference(powerPreference));
  }

  static async probe(options) {
    return probeWebNn(options);
  }

  async getContext(deviceType = 'gpu', powerPreference = 'default') {
    if (typeof navigator === 'undefined' || !navigator.ml || typeof MLGraphBuilder === 'undefined') {
      throw new Error(`${t('runtime.webnnNotEnabled')} · ${t('runtime.webnnFlagHint')}`);
    }
    const normalizedPower = normalizePowerPreference(powerPreference);
    const key = `${deviceType}:${normalizedPower}`;
    if (this.contexts.has(key)) {
      return { context: this.contexts.get(key), key };
    }
    let ctx;
    try {
      ctx = await navigator.ml.createContext({ deviceType, powerPreference: normalizedPower });
    } catch (err) {
      throw new Error(`${friendlyWebNnContextError(err, deviceType)} · ${t('runtime.webnnFlagHint')}`, { cause: err });
    }
    this.contexts.set(key, ctx);
    return { context: ctx, key };
  }

  ensureModelParsed(wasmBridge, modelPayload) {
    if (this.parsedCache && this.parsedCache.name === modelPayload.name) {
      return this.parsedCache;
    }
    const loaded = wasmBridge.loadModel(
      modelPayload.name,
      modelPayload.paramText,
      modelPayload.binBytes,
    );
    try {
      for (const compiled of this.graphCache.values()) {
        destroyCompiledWebNn(compiled);
      }
      this.graphCache.clear();
      this.fp16FallbackKeys.clear();
      this.parsedCache = {
        name: modelPayload.name,
        meta: loaded.meta,
        weights: loaded.getWeightsView().slice(),
      };
      return this.parsedCache;
    } finally {
      loaded.dispose();
    }
  }

  resolveGraphPrecision(context, ctxKey, parsedModel, preferFp16 = true) {
    const fallbackKey = `${parsedModel.name}:${ctxKey}`;
    const useFp16 = Boolean(
      preferFp16 !== false
      && !this.fp16FallbackKeys.has(fallbackKey)
      && supportsWebNnFp16(context)
      && canRepresentInFp16(parsedModel.weights),
    );
    return useFp16 ? 'fp16' : 'fp32';
  }

  getCachedGraph(modelName, ctxKey, feedW, feedH, channels, precision) {
    const cacheKey = `${modelName}:${ctxKey}:${precision}:${feedW}x${feedH}x${channels}`;
    if (!this.graphCache.has(cacheKey)) {
      return null;
    }
    const hit = this.graphCache.get(cacheKey);
    // Refresh LRU order on cache hit.
    this.graphCache.delete(cacheKey);
    this.graphCache.set(cacheKey, hit);
    return hit;
  }

  async compileGraphForShape(
    context,
    ctxKey,
    parsedModel,
    feedW,
    feedH,
    channels,
    preferFp16 = true,
  ) {
    const fallbackKey = `${parsedModel.name}:${ctxKey}`;
    let resolvedPrecision = this.resolveGraphPrecision(context, ctxKey, parsedModel, preferFp16);
    const cached = this.getCachedGraph(
      parsedModel.name,
      ctxKey,
      feedW,
      feedH,
      channels,
      resolvedPrecision,
    );
    if (cached) {
      return cached;
    }

    const { meta, weights } = parsedModel;
    const sliceWeights = (span) => weights.subarray(span.offset, span.offset + span.len).slice();

    const buildGraph = async (useFp16) => {
      const builder = new MLGraphBuilder(context);
      if (useFp16 && typeof builder.cast !== 'function') {
        throw new Error('WebNN builder.cast is required for float16 lowering');
      }
      const computeType = useFp16 ? 'float16' : 'float32';
      const makeConst = (dims, floatSlice, dataType = computeType) => (
        builder.constant(
          tensorDesc(dims, dataType),
          dataType === 'float16' ? encodeFloat16Buffer(floatSlice) : floatSlice,
        )
      );
      const makeScalar = (val, shape = [1, 1, 1, 1], dataType = computeType) => (
        scalarConst(builder, val, shape, dataType)
      );

      const blobs = new Array(meta.blob_count).fill(null);

      // In-graph HWC I/O (`useHwcIo`): the graph consumes [1, feedH, feedW, C] and
      // produces [1, rawOutH, rawOutW, C] directly. LiteRT's compiler
      // (`preferredInputLayout === 'nhwc'`) folds the [0,3,1,2] input transpose
      // with its own internal NCHW->NHWC conversion into an identity no-op, which
      // removes both JS-side re-layout loops (`hwcToPaddedChw` / `chwToCroppedHwc`)
      // for full-size tiles. Kept as a flag: backends without `builder.transpose`
      // fall back to the original NCHW pipeline below.
      const useHwcIo = typeof builder.transpose === 'function';
      const inputOp = useHwcIo
        ? builder.input('input', tensorDesc([1, feedH, feedW, channels], 'float32'))
        : builder.input('input', tensorDesc([1, channels, feedH, feedW], 'float32'));
      const entryOp = useFp16 ? builder.cast(inputOp, 'float16') : inputOp;
      blobs[meta.input_blob] = {
        op: useHwcIo
          ? builder.transpose(entryOp, { permutation: [0, 3, 1, 2] })
          : entryOp,
        c: channels,
        h: feedH,
        w: feedW,
      };

      for (let lIdx = 0; lIdx < meta.layers.length; lIdx += 1) {
        const layer = meta.layers[lIdx];
        const op = layer.op;

        if (op.op === 'input') {
          // Already bound
        } else if (op.op === 'memory_data') {
          let tw = 1; let th = 1; let tc = Math.max(1, op.w || 1);
          if (op.d > 0) { tw = Math.max(1, op.w); th = Math.max(1, op.h) * op.d; tc = Math.max(1, op.c); }
          else if (op.c > 0) { tw = Math.max(1, op.w); th = Math.max(1, op.h); tc = op.c; }
          else if (op.h > 0) { tw = Math.max(1, op.w); th = op.h; tc = 1; }
          const cOp = makeConst([1, tc, th, tw], sliceWeights(op.data));
          blobs[layer.tops[0]] = { op: cOp, c: tc, h: th, w: tw };
        } else if (op.op === 'split') {
          const src = blobs[layer.bottoms[0]];
          for (const top of layer.tops) {
            blobs[top] = src;
          }
        } else if (op.op === 'convolution') {
          const inp = blobs[layer.bottoms[0]];
          const kextW = op.dilation_w * (op.kernel_w - 1) + 1;
          const kextH = op.dilation_h * (op.kernel_h - 1) + 1;
          const [pl, pr, pt, pb] = resolveConvPads(
            inp.w, inp.h, kextW, kextH, op.stride_w, op.stride_h,
            op.pad_left, op.pad_right, op.pad_top, op.pad_bottom,
          );
          const outW = Math.floor((inp.w + pl + pr - kextW) / op.stride_w) + 1;
          const outH = Math.floor((inp.h + pt + pb - kextH) / op.stride_h) + 1;

          let x = inp.op;
          let convPads = [pt, pb, pl, pr];
          if ((op.pad_value || 0) !== 0 && (pt > 0 || pb > 0 || pl > 0 || pr > 0)) {
            x = builder.pad(x, [0, 0, pt, pl], [0, 0, pb, pr], {
              mode: 'constant',
              value: op.pad_value,
            });
            convPads = [0, 0, 0, 0];
          }

          const inG = op.num_input / op.group;
          const wConst = makeConst(
            [op.num_output, inG, op.kernel_h, op.kernel_w],
            sliceWeights(op.weight),
          );
          const convOpts = {
            padding: convPads,
            strides: [op.stride_h, op.stride_w],
            dilations: [op.dilation_h, op.dilation_w],
            groups: op.group,
            filterLayout: 'oihw',
          };
          if (op.bias_term) {
            convOpts.bias = makeConst([op.num_output], sliceWeights(op.bias));
          }
          let y = builder.conv2d(x, wConst, convOpts);
          y = applyWebNnActivation(builder, y, op.activation_type, op.activation_params, useFp16);
          blobs[layer.tops[0]] = { op: y, c: op.num_output, h: outH, w: outW };
        } else if (op.op === 'deconvolution') {
          const inp = blobs[layer.bottoms[0]];
          const kextW = op.dilation_w * (op.kernel_w - 1) + 1;
          const kextH = op.dilation_h * (op.kernel_h - 1) + 1;
          const opr = Math.max(0, op.output_pad_right || 0);
          const opb = Math.max(0, op.output_pad_bottom || 0);
          const fullW = (inp.w - 1) * op.stride_w + kextW + opr;
          const fullH = (inp.h - 1) * op.stride_h + kextH + opb;
          const pl = Math.max(0, op.pad_left || 0);
          const pr = Math.max(0, op.pad_right || 0);
          const pt = Math.max(0, op.pad_top || 0);
          const pb = Math.max(0, op.pad_bottom || 0);
          const outW = op.output_w > 0 ? op.output_w : fullW - pl - pr;
          const outH = op.output_h > 0 ? op.output_h : fullH - pt - pb;

          const outG = op.num_output / op.group;
          const iohwWeights = transposeDeconvWeightsOihwToIohw(
            sliceWeights(op.weight),
            op.num_output,
            op.num_input,
            op.kernel_h,
            op.kernel_w,
            op.group,
          );
          const wConst = makeConst(
            [op.num_input, outG, op.kernel_h, op.kernel_w],
            iohwWeights,
          );
          const deconvOpts = {
            padding: [0, 0, 0, 0],
            strides: [op.stride_h, op.stride_w],
            dilations: [op.dilation_h, op.dilation_w],
            outputPadding: [opb, opr],
            groups: op.group,
            filterLayout: 'iohw',
          };
          if (op.bias_term) {
            deconvOpts.bias = makeConst([op.num_output], sliceWeights(op.bias));
          }
          let y = builder.convTranspose2d(inp.op, wConst, deconvOpts);
          if (pl > 0 || pt > 0 || outW !== fullW || outH !== fullH) {
            y = builder.slice(y, [0, 0, pt, pl], [1, op.num_output, outH, outW]);
          }
          y = applyWebNnActivation(builder, y, op.activation_type, op.activation_params, useFp16);
          blobs[layer.tops[0]] = { op: y, c: op.num_output, h: outH, w: outW };
        } else if (op.op === 'inner_product') {
          const inp = blobs[layer.bottoms[0]];
          let x = inp.op;
          if (inp.h !== 1 || inp.w !== 1 || inp.c !== op.num_input) {
            x = builder.reshape(x, [1, op.num_input, 1, 1]);
          }
          const wConst = makeConst(
            [op.num_output, op.num_input, 1, 1],
            sliceWeights(op.weight),
          );
          const convOpts = { filterLayout: 'oihw' };
          if (op.bias_term) {
            convOpts.bias = makeConst([op.num_output], sliceWeights(op.bias));
          }
          let y = builder.conv2d(x, wConst, convOpts);
          y = applyWebNnActivation(builder, y, op.activation_type, op.activation_params, useFp16);
          blobs[layer.tops[0]] = { op: y, c: op.num_output, h: 1, w: 1 };
        } else if (op.op === 'pooling') {
          const inp = blobs[layer.bottoms[0]];
          if (op.global_pooling) {
            const y = op.pooling_type === 0
              ? builder.reduceMax(inp.op, { axes: [2, 3], keepDimensions: true })
              : builder.reduceMean(inp.op, { axes: [2, 3], keepDimensions: true });
            blobs[layer.tops[0]] = { op: y, c: inp.c, h: 1, w: 1 };
          } else {
            const pl = Math.max(0, op.pad_left || 0);
            const pr = Math.max(0, op.pad_right || 0);
            const pt = Math.max(0, op.pad_top || 0);
            const pb = Math.max(0, op.pad_bottom || 0);
            const outW = Math.floor((inp.w + pl + pr - op.kernel_w) / op.stride_w) + 1;
            const outH = Math.floor((inp.h + pt + pb - op.kernel_h) / op.stride_h) + 1;
            const poolOpts = {
              windowDimensions: [op.kernel_h, op.kernel_w],
              strides: [op.stride_h, op.stride_w],
              padding: [pt, pb, pl, pr],
            };
            const y = op.pooling_type === 0
              ? builder.maxPool2d(inp.op, poolOpts)
              : builder.averagePool2d(inp.op, poolOpts);
            blobs[layer.tops[0]] = { op: y, c: inp.c, h: outH, w: outW };
          }
        } else if (op.op === 'p_re_lu') {
          const inp = blobs[layer.bottoms[0]];
          const slopeShape = op.num_slope > 1 ? [1, op.num_slope, 1, 1] : [1, 1, 1, 1];
          const sConst = makeConst(slopeShape, sliceWeights(op.slope));
          const isTfliteGpu = ctxKey.startsWith('gpu:')
            && typeof context.opSupportLimits === 'function'
            && context.opSupportLimits()?.preferredInputLayout === 'nhwc';
          const y = typeof builder.prelu === 'function' && !isTfliteGpu
            ? builder.prelu(inp.op, sConst)
            : builder.add(
                builder.relu(inp.op),
                builder.mul(sConst, builder.min(inp.op, makeScalar(0.0))),
              );
          blobs[layer.tops[0]] = { op: y, c: inp.c, h: inp.h, w: inp.w };
        } else if (op.op === 're_lu') {
          const inp = blobs[layer.bottoms[0]];
          const y = op.slope
            ? applyWebNnActivation(builder, inp.op, 2, [op.slope], useFp16)
            : builder.relu(inp.op);
          blobs[layer.tops[0]] = { op: y, c: inp.c, h: inp.h, w: inp.w };
        } else if (op.op === 'clip') {
          const inp = blobs[layer.bottoms[0]];
          const minValue = useFp16 ? clampFp16Bound(op.min) : op.min;
          const maxValue = useFp16 ? clampFp16Bound(op.max) : op.max;
          const y = builder.clamp(inp.op, { minValue, maxValue });
          blobs[layer.tops[0]] = { op: y, c: inp.c, h: inp.h, w: inp.w };
        } else if (op.op === 'swish') {
          const inp = blobs[layer.bottoms[0]];
          const y = builder.mul(inp.op, builder.sigmoid(inp.op));
          blobs[layer.tops[0]] = { op: y, c: inp.c, h: inp.h, w: inp.w };
        } else if (op.op === 'sigmoid') {
          const inp = blobs[layer.bottoms[0]];
          const y = builder.sigmoid(inp.op);
          blobs[layer.tops[0]] = { op: y, c: inp.c, h: inp.h, w: inp.w };
        } else if (op.op === 'binary_op') {
          const a = blobs[layer.bottoms[0]];
          const bTensor = op.with_scalar
            ? { op: makeScalar(op.scalar), c: 1, h: 1, w: 1 }
            : blobs[layer.bottoms[1]];

          const evalBin = (lhs, rhs) => {
            switch (op.op_type) {
              case 0: return builder.add(lhs, rhs);
              case 1: return builder.sub(lhs, rhs);
              case 2: return builder.mul(lhs, rhs);
              case 3: return builder.div(lhs, rhs);
              case 4: return builder.max(lhs, rhs);
              case 5: return builder.min(lhs, rhs);
              case 6: return builder.pow(lhs, rhs);
              case 7: return builder.sub(rhs, lhs);
              case 8: return builder.div(rhs, lhs);
              case 9: return builder.pow(rhs, lhs);
              default: return builder.add(lhs, rhs);
            }
          };

          const y = evalBin(a.op, bTensor.op);
          blobs[layer.tops[0]] = {
            op: y,
            c: Math.max(a.c, bTensor.c),
            h: Math.max(a.h, bTensor.h),
            w: Math.max(a.w, bTensor.w),
          };
        } else if (op.op === 'concat') {
          const inputs = layer.bottoms.map((bi) => blobs[bi]);
          const webnnAxis = (op.axis || 0) + 1; // NCHW shifts ncnn CHW axis by +1
          const y = builder.concat(inputs.map((t) => t.op), webnnAxis);
          blobs[layer.tops[0]] = {
            op: y,
            c: webnnAxis === 1 ? inputs.reduce((s, t) => s + t.c, 0) : inputs[0].c,
            h: webnnAxis === 2 ? inputs.reduce((s, t) => s + t.h, 0) : inputs[0].h,
            w: webnnAxis === 3 ? inputs.reduce((s, t) => s + t.w, 0) : inputs[0].w,
          };
        } else if (op.op === 'slice') {
          const inp = blobs[layer.bottoms[0]];
          const nTops = layer.tops.length;
          const sizes = resolveSliceChannels(inp.c, nTops, op);

          if (typeof builder.split === 'function') {
            const parts = builder.split(inp.op, sizes, { axis: 1 });
            for (let i = 0; i < nTops; i += 1) {
              blobs[layer.tops[i]] = { op: parts[i], c: sizes[i], h: inp.h, w: inp.w };
            }
          } else {
            let chOff = 0;
            for (let i = 0; i < nTops; i += 1) {
              const part = builder.slice(inp.op, [0, chOff, 0, 0], [1, sizes[i], inp.h, inp.w]);
              blobs[layer.tops[i]] = { op: part, c: sizes[i], h: inp.h, w: inp.w };
              chOff += sizes[i];
            }
          }
        } else if (op.op === 'group_norm') {
          const inp = blobs[layer.bottoms[0]];
          const G = Math.max(1, op.group);
          const C = inp.c;
          const groupSpan = Math.floor(C / G) * inp.h * inp.w;

          // Keep mean/variance accumulation and small eps in float32 for numerical safety.
          const gnIn = useFp16 ? builder.cast(inp.op, 'float32') : inp.op;
          const flat = builder.reshape(gnIn, [1, G, groupSpan]);
          const mean = builder.reduceMean(flat, { axes: [2], keepDimensions: true });
          const centered = builder.sub(flat, mean);
          const variance = builder.reduceMean(builder.mul(centered, centered), {
            axes: [2],
            keepDimensions: true,
          });
          const denom = builder.sqrt(
            builder.add(variance, makeScalar(op.eps, [1, 1, 1], 'float32')),
          );
          let norm = builder.reshape(builder.div(centered, denom), [1, C, inp.h, inp.w]);
          if (op.affine) {
            const gamma = makeConst([1, C, 1, 1], sliceWeights(op.gamma), 'float32');
            const beta = makeConst([1, C, 1, 1], sliceWeights(op.beta), 'float32');
            norm = builder.add(builder.mul(norm, gamma), beta);
          }
          if (useFp16) {
            norm = builder.cast(norm, 'float16');
          }
          blobs[layer.tops[0]] = { op: norm, c: C, h: inp.h, w: inp.w };
        } else if (op.op === 'interp') {
          const inp = blobs[layer.bottoms[0]];
          const outW = op.output_width > 0
            ? op.output_width
            : Math.max(1, Math.floor(inp.w * op.width_scale));
          const outH = op.output_height > 0
            ? op.output_height
            : Math.max(1, Math.floor(inp.h * op.height_scale));

          let y;
          if (outW === inp.w && outH === inp.h) {
            y = inp.op;
          } else if (
            op.resize_type === 3
            && !op.align_corner
            && inp.w === outW * 2
            && inp.h === outH * 2
          ) {
            // Exact Keys A=-0.75 bicubic 2x downsample via edge-pad + 4x4 depthwise conv2d!
            const padded = edgePadNchw(builder, inp.op, [1, inp.c, inp.h, inp.w], 1, 1, 1, 1);
            const kConst = makeConst(
              [inp.c, 1, 4, 4],
              buildKeysHalfScaleKernel(inp.c),
            );
            y = builder.conv2d(padded, kConst, {
              strides: [2, 2],
              padding: [0, 0, 0, 0],
              groups: inp.c,
              filterLayout: 'oihw',
            });
          } else {
            const mode = op.resize_type === 1 ? 'nearest-neighbor' : 'linear';
            y = builder.resample2d(inp.op, { mode, sizes: [outH, outW], axes: [2, 3] });
          }
          blobs[layer.tops[0]] = { op: y, c: inp.c, h: outH, w: outW };
        } else if (op.op === 'pixel_shuffle') {
          const inp = blobs[layer.bottoms[0]];
          const r = op.upscale_factor;
          if (r <= 1) {
            blobs[layer.tops[0]] = inp;
          } else {
            const outC = Math.floor(inp.c / (r * r));
            const outH = inp.h * r;
            const outW = inp.w * r;
            let x = inp.op;
            if ((op.mode || 0) !== 0) {
              // CRD `[1, r*r, outC, H*W]` -> DCR `[1, outC, r*r, H*W]`
              x = builder.reshape(x, [1, r * r, outC, inp.h * inp.w]);
              x = builder.transpose(x, { permutation: [0, 2, 1, 3] });
            }
            // Strictly 4D two-step depth-to-space (compatible with DirectML / CoreML / XNNPACK):
            x = builder.reshape(x, [outC * r, r, inp.h, inp.w]);
            x = builder.transpose(x, { permutation: [0, 2, 3, 1] });
            x = builder.reshape(x, [outC, r, inp.h, outW]);
            x = builder.transpose(x, { permutation: [0, 2, 1, 3] });
            x = builder.reshape(x, [1, outC, outH, outW]);
            blobs[layer.tops[0]] = { op: x, c: outC, h: outH, w: outW };
          }
        } else if (op.op === 'reorg') {
          const inp = blobs[layer.bottoms[0]];
          const s = op.stride;
          const outH = Math.floor(inp.h / s);
          const outW = Math.floor(inp.w / s);
          const outC = inp.c * s * s;
          // Strictly 4D two-step space-to-depth:
          let x = builder.reshape(inp.op, [inp.c, outH, s, inp.w]);
          x = builder.transpose(x, { permutation: [0, 2, 1, 3] });
          x = builder.reshape(x, [inp.c * s, outH, outW, s]);
          x = builder.transpose(x, { permutation: [0, 3, 1, 2] });
          if ((op.mode || 0) !== 0) {
            x = builder.reshape(x, [1, inp.c, s * s, outH * outW]);
            x = builder.transpose(x, { permutation: [0, 2, 1, 3] });
          }
          x = builder.reshape(x, [1, outC, outH, outW]);
          blobs[layer.tops[0]] = { op: x, c: outC, h: outH, w: outW };
        } else if (op.op === 'crop') {
          const inp = blobs[layer.bottoms[0]];
          const [cs, ce, hs, he, ws, we] = resolveCropBounds(inp.c, inp.h, inp.w, op);
          const oc = ce - cs;
          const oh = he - hs;
          const ow = we - ws;
          const y = builder.slice(inp.op, [0, cs, hs, ws], [1, oc, oh, ow]);
          blobs[layer.tops[0]] = { op: y, c: oc, h: oh, w: ow };
        } else if (op.op === 'eltwise') {
          const inputs = layer.bottoms.map((bi) => blobs[bi]);
          const coeffs = op.coeffs || [];
          let acc = inputs[0].op;
          if ((op.op_type ?? 1) === 1 && coeffs[0] !== undefined && coeffs[0] !== 1.0) {
            acc = builder.mul(acc, makeScalar(coeffs[0]));
          }
          for (let i = 1; i < inputs.length; i += 1) {
            let rhs = inputs[i].op;
            if ((op.op_type ?? 1) === 0) {
              acc = builder.mul(acc, rhs);
            } else if (op.op_type === 2) {
              acc = builder.max(acc, rhs);
            } else {
              const c = coeffs[i] ?? 1.0;
              if (c !== 1.0) {
                rhs = builder.mul(rhs, makeScalar(c));
              }
              acc = builder.add(acc, rhs);
            }
          }
          blobs[layer.tops[0]] = { op: acc, c: inputs[0].c, h: inputs[0].h, w: inputs[0].w };
        } else if (op.op === 'padding') {
          const inp = blobs[layer.bottoms[0]];
          let y;
          if (op.pad_type === 1) {
            y = edgePadNchw(
              builder,
              inp.op,
              [1, inp.c, inp.h, inp.w],
              op.top,
              op.bottom,
              op.left,
              op.right,
            );
          } else {
            const mode = op.pad_type === 2 ? 'reflection' : 'constant';
            y = builder.pad(
              inp.op,
              [0, 0, op.top, op.left],
              [0, 0, op.bottom, op.right],
              { mode, value: op.value || 0 },
            );
          }
          blobs[layer.tops[0]] = {
            op: y,
            c: inp.c,
            h: inp.h + op.top + op.bottom,
            w: inp.w + op.left + op.right,
          };
        } else {
          throw new Error(t('runtime.webnnUnsupportedOp', { op: op.op }));
        }
      }

      const finalOut = blobs[meta.output_blob];
      if (!finalOut) {
        throw new Error(t('runtime.webnnMissingOutput'));
      }

      // Graph output transposed back to HWC [1, rawOutH, rawOutW, outC]; on
      // LiteRT this is its native NHWC output layout (identity fold on GPU).
      let outOp = useHwcIo
        ? builder.transpose(finalOut.op, { permutation: [0, 2, 3, 1] })
        : finalOut.op;
      if (useFp16) {
        outOp = builder.cast(outOp, 'float32');
      }
      const graph = await builder.build({ output: outOp });
      return { graph, useHwcIo, finalOut };
    };

    let built;
    if (resolvedPrecision === 'fp16') {
      try {
        built = await buildGraph(true);
      } catch {
        this.fp16FallbackKeys.add(fallbackKey);
        resolvedPrecision = 'fp32';
        const fp32Cached = this.getCachedGraph(
          parsedModel.name,
          ctxKey,
          feedW,
          feedH,
          channels,
          'fp32',
        );
        if (fp32Cached) {
          return fp32Cached;
        }
        built = await buildGraph(false);
      }
    } else {
      built = await buildGraph(false);
    }

    const { graph, useHwcIo, finalOut } = built;
    const cacheKey = `${parsedModel.name}:${ctxKey}:${resolvedPrecision}:${feedW}x${feedH}x${channels}`;
    // Logical NCHW dims drive tile crop math; physical dims shape the tensors.
    const inDims = [1, channels, feedH, feedW];
    const outDims = [1, finalOut.c, finalOut.h, finalOut.w];
    const inTensorDims = useHwcIo ? [1, feedH, feedW, channels] : inDims;
    const outTensorDims = useHwcIo ? [1, finalOut.h, finalOut.w, finalOut.c] : outDims;
    const outElemCount = finalOut.c * finalOut.h * finalOut.w;
    if (typeof context.createTensor !== 'function' || typeof context.dispatch !== 'function') {
      throw new Error(t('runtime.webnnDispatchUnsupported'));
    }
    const makeOpts = (dims, writable, readable) => ({
      dataType: 'float32',
      shape: dims,
      writable,
      readable,
    });
    const allocSlot = async () => {
      const slot = {
        inTensor: null,
        outTensor: null,
        outReadBuf: new Float32Array(outElemCount),
        cropBuf: new Float32Array(outElemCount),
      };
      try {
        slot.inTensor = await context.createTensor(makeOpts(inTensorDims, true, false));
        slot.outTensor = await context.createTensor(makeOpts(outTensorDims, false, true));
        return slot;
      } catch (err) {
        destroyMlTensor(slot.inTensor);
        destroyMlTensor(slot.outTensor);
        throw err;
      }
    };
    let slots = [];
    try {
      // Ping-pong pair: tile i+1 is written + dispatched on slot (i+1)&1
      // while tile i still executes on slot i&1, so runTiles can overlap
      // Chromium GPU IPC + kernel execution with the next tile's prep.
      slots.push(await allocSlot());
      slots.push(await allocSlot());
    } catch {
      for (const slot of slots) {
        destroyMlTensor(slot.inTensor);
        destroyMlTensor(slot.outTensor);
      }
      // Degrade to a single serialized slot pair before giving up.
      slots = [await allocSlot()];
    }

    const compiled = {
      graph,
      precision: resolvedPrecision,
      useHwcIo,
      inDims,
      outDims,
      inTensorDims,
      outTensorDims,
      slots,
      // Slot-0 aliases kept for external cache eviction (`bench-webnn.mjs`).
      inTensor: slots[0].inTensor,
      outTensor: slots[0].outTensor,
      inChwBuf: useHwcIo ? null : new Float32Array(channels * feedH * feedW),
      inHwcBuf: useHwcIo ? new Float32Array(channels * feedH * feedW) : null,
      canonPadBuf: null,
      outHwcBuffers: [null, null],
      useOneArgReadTensor: false,
      inFlightCount: 0,
    };
    this.graphCache.set(cacheKey, compiled);
    this.evictGraphCacheIfNeeded(cacheKey);
    return compiled;
  }

  executeGraph(context, compiled, inputData, slotIndex = 0) {
    // Modern W3C WebNN dispatch + persistent ping-pong MLTensor slots (Chromium 128+).
    // `inputData` must already match the graph's physical input layout: HWC
    // [1, feedH, feedW, C] when `useHwcIo`, else NCHW [1, C, feedH, feedW].
    // `writeTensor` and `dispatch` execute synchronously before returning a Promise
    // so borrowed WASM tile views and shared scratch buffers never alias across slots.
    const slots = compiled.slots;
    if (!slots || slots.length === 0) {
      return Promise.reject(new Error(t('runtime.webnnDispatchUnsupported')));
    }
    const slot = slots[((slotIndex % slots.length) + slots.length) % slots.length];
    compiled.inFlightCount = (compiled.inFlightCount || 0) + 1;
    let readPromise;
    try {
      context.writeTensor(slot.inTensor, inputData);
      context.dispatch(compiled.graph, { input: slot.inTensor }, { output: slot.outTensor });
      readPromise = readSlotTensor(context, compiled, slot);
    } catch (err) {
      compiled.inFlightCount = Math.max(0, (compiled.inFlightCount || 1) - 1);
      if (compiled.inFlightCount === 0 && this.graphCache.size > this.maxGraphCacheEntries) {
        this.evictGraphCacheIfNeeded();
      }
      return Promise.reject(err);
    }
    return readPromise.finally(() => {
      compiled.inFlightCount = Math.max(0, (compiled.inFlightCount || 1) - 1);
      if (compiled.inFlightCount === 0 && this.graphCache.size > this.maxGraphCacheEntries) {
        this.evictGraphCacheIfNeeded();
      }
    });
  }

  computeFeedShape(meta, width, height) {
    const scale = Math.max(1, meta.scale_factor || 2);
    const outW = width * scale;
    const outH = height * scale;
    const prepad = Math.max(0, meta.prepadding || 0);
    const align = Math.max(1, meta.input_align || 1);
    const baseW = width + 2 * prepad;
    const baseH = height + 2 * prepad;
    const feedW = baseW + ((align - (baseW % align)) % align);
    const feedH = baseH + ((align - (baseH % align)) % align);
    return { outW, outH, prepad, feedW, feedH };
  }

  inferCompiledTile(
    context,
    compiled,
    inputF32,
    width,
    height,
    channels,
    feedInfo,
    cropInfo = null,
    slotIndex = 0,
  ) {
    const { outW, outH, prepad, feedW, feedH } = feedInfo;
    const targetOutW = cropInfo ? cropInfo.outW : outW;
    const targetOutH = cropInfo ? cropInfo.outH : outH;
    const offX = cropInfo ? (cropInfo.offX || 0) : 0;
    const offY = cropInfo ? (cropInfo.offY || 0) : 0;
    const slots = compiled.slots;
    const normalizedSlotIdx = slots && slots.length > 0
      ? (((slotIndex % slots.length) + slots.length) % slots.length)
      : 0;
    const slot = slots && slots.length > 0 ? slots[normalizedSlotIdx] : null;

    if (compiled.useHwcIo) {
      // HWC graph: pad (if needed), writeTensor, and dispatch run synchronously
      // before yielding so borrowed WASM views and `inHwcBuf` are never aliased.
      let feedData = inputF32;
      if (prepad !== 0 || width !== feedW || height !== feedH) {
        feedData = padHwcReplicate(inputF32, width, height, channels, feedW, feedH, prepad, compiled.inHwcBuf);
      }
      return this.executeGraph(context, compiled, feedData, normalizedSlotIdx).then((rawHwc) => (
        cropHwc(
          rawHwc,
          compiled.outDims[3],
          compiled.outDims[2],
          channels,
          targetOutW,
          targetOutH,
          offX,
          offY,
          slot?.cropBuf ?? null,
        )
      ));
    }

    // NCHW fallback graph (no `builder.transpose`): synchronous CPU re-layout + dispatch.
    const inChw = hwcToPaddedChw(
      inputF32,
      width,
      height,
      channels,
      feedW,
      feedH,
      prepad,
      compiled.inChwBuf,
    );
    return this.executeGraph(context, compiled, inChw, normalizedSlotIdx).then((outChw) => {
      const outTotal = outW * outH * channels;
      const bufIdx = normalizedSlotIdx & 1;
      if (!compiled.outHwcBuffers[bufIdx] || compiled.outHwcBuffers[bufIdx].length !== outTotal) {
        compiled.outHwcBuffers[bufIdx] = new Float32Array(outTotal);
      }
      const hwcOut = chwToCroppedHwc(
        outChw,
        compiled.outDims[3],
        compiled.outDims[2],
        outW,
        outH,
        channels,
        compiled.outHwcBuffers[bufIdx],
      );
      return cropHwc(
        hwcOut,
        outW,
        outH,
        channels,
        targetOutW,
        targetOutH,
        offX,
        offY,
        slot?.cropBuf ?? null,
      );
    });
  }

  inferTileWebNn(
    context,
    ctxKey,
    parsedModel,
    inputF32,
    width,
    height,
    channels,
    slotIndex = 0,
    preferFp16 = true,
  ) {
    const feedInfo = this.computeFeedShape(parsedModel.meta, width, height);
    const precision = this.resolveGraphPrecision(context, ctxKey, parsedModel, preferFp16);
    const cached = this.getCachedGraph(
      parsedModel.name,
      ctxKey,
      feedInfo.feedW,
      feedInfo.feedH,
      channels,
      precision,
    );
    if (cached) {
      return this.inferCompiledTile(
        context,
        cached,
        inputF32,
        width,
        height,
        channels,
        feedInfo,
        null,
        slotIndex,
      );
    }
    return this.compileGraphForShape(
      context,
      ctxKey,
      parsedModel,
      feedInfo.feedW,
      feedInfo.feedH,
      channels,
      preferFp16,
    ).then((compiled) => this.inferCompiledTile(
      context,
      compiled,
      inputF32,
      width,
      height,
      channels,
      feedInfo,
      null,
      slotIndex,
    ));
  }

  async runTiles({
    wasmBridge,
    modelPayload,
    regions,
    extractTile,
    channels,
    preferFp16 = true,
    deviceType = 'gpu',
    powerPreference = 'default',
    signal,
    onPhase,
    onTileDone,
  }) {
    const parsed = this.ensureModelParsed(wasmBridge, modelPayload);
    const { context, key: ctxKey } = await this.getContext(deviceType, powerPreference);
    if (onPhase) onPhase('compiling');

    // ---- Single-compilation canonical tile shape --------------------------------
    // Edge/corner tiles would otherwise each trigger their own
    // MLGraphBuilder.build() (a 1024x768 @256px image yields 4 distinct feed
    // shapes => 4 cold compiles). Instead compile ONE canonical
    // (canonFeedW, canonFeedH) graph per image and replicate-pad smaller
    // tiles' right/bottom edges up to (canonW, canonH) before inference.
    //
    // Border-correctness (also covers Real-CUGAN with prepad > 0): let
    // P(x, y) = tile(clamp(x - prepad, 0, w - 1), clamp(y - prepad, 0, h - 1))
    // be the per-shape feed and Q(x, y) the canonical feed built from the
    // top-left-aligned canon-padded tile T(x, y) = tile(min(x, w - 1), min(y, h - 1)):
    //   Q(x, y) = T(clamp(x - prepad, 0, canonW - 1), clamp(y - prepad, 0, canonH - 1)).
    // Because min(clamp(x - prepad, 0, canonW - 1), w - 1) === clamp(x - prepad, 0, w - 1)
    // for every x (same for y), Q === P over P's whole extent and extends it
    // with replicate border exactly like P's own alignment padding. All Upix
    // operators are spatially local, and Real-CUGAN "se" nets carry internal
    // Crop layers pinning output (0,0) to tile (0,0), so cropping
    // (region.width * scale, region.height * scale) returns identical pixels;
    // interior tiles feed a bit-identical tensor and skip all padding work.
    let canonW = 0;
    let canonH = 0;
    for (const region of regions) {
      if (region.width > canonW) canonW = region.width;
      if (region.height > canonH) canonH = region.height;
    }
    const scale = Math.max(1, parsed.meta.scale_factor || 2);
    // Canonical single-shape compilation targets GPU/NPU (where building 3 extra
    // static edge shapes costs 600–2100ms while extra tile pixels cost <2ms).
    // On CPU (XNNPACK), graph build is ~20–40ms while expanding edge tiles adds
    // ~35% redundant FLOPs, so CPU runs exact per-region shapes serialized.
    const useCanonicalTile = deviceType !== 'cpu' && regions.length > 0;

    let canonCompiled = null;
    let canonFeed = null;
    if (regions.length > 0) {
      const initW = useCanonicalTile ? canonW : regions[0].width;
      const initH = useCanonicalTile ? canonH : regions[0].height;
      canonFeed = this.computeFeedShape(parsed.meta, initW, initH);
      canonCompiled = await this.compileGraphForShape(
        context,
        ctxKey,
        parsed,
        canonFeed.feedW,
        canonFeed.feedH,
        channels,
        preferFp16,
      );
    }

    // Ping-pong double buffering overlaps GPU IPC + kernel execution across two
    // independent MLTensor pairs; keep CPU serialized to avoid thread contention.
    const doubleBuffered = !!(
      deviceType !== 'cpu'
      && canonCompiled
      && canonCompiled.slots
      && canonCompiled.slots.length >= 2
    );

    const canReuseInHwcForCanonPad = Boolean(
      canonCompiled
      && canonCompiled.useHwcIo
      && canonCompiled.inHwcBuf
      && canonFeed
      && canonFeed.prepad === 0
      && canonFeed.feedW === canonW
      && canonFeed.feedH === canonH,
    );
    const padToCanon = (w, h, tileIn) => {
      if (w === canonW && h === canonH) {
        return tileIn;
      }
      if (canReuseInHwcForCanonPad) {
        return padHwcReplicate(tileIn, w, h, channels, canonW, canonH, 0, canonCompiled.inHwcBuf);
      }
      const total = canonW * canonH * channels;
      if (!canonCompiled.canonPadBuf || canonCompiled.canonPadBuf.length !== total) {
        canonCompiled.canonPadBuf = new Float32Array(total);
      }
      return padHwcReplicate(tileIn, w, h, channels, canonW, canonH, 0, canonCompiled.canonPadBuf);
    };

    // Prep + submit one tile synchronously before yielding, and resolve to the
    // cropped (region.width * scale, region.height * scale) HWC tile output.
    // On GPU/NPU edge/corner tiles, when the image covers at least (canonW, canonH),
    // shift the extraction window inward (`shiftX = region.x + region.width - canonW`)
    // instead of synthetic replicate padding: this feeds 100% real image pixels,
    // keeps the true outer image boundary aligned for 3x3 zero-padding, and avoids
    // skewing SE global-pooling / GroupNorm statistics on narrow edge slivers.
    const launch = (idx) => {
      const region = regions[idx];
      const t0 = performance.now();
      if (!useCanonicalTile) {
        const tileIn = extractTile(region, channels);
        const promise = this.inferTileWebNn(
          context,
          ctxKey,
          parsed,
          tileIn,
          region.width,
          region.height,
          channels,
          0,
          preferFp16,
        );
        return { idx, region, t0, promise };
      }

      const slotIndex = idx & 1;
      if (region.width === canonW && region.height === canonH) {
        const tileIn = extractTile(region, channels);
        const promise = this.inferCompiledTile(
          context,
          canonCompiled,
          tileIn,
          canonW,
          canonH,
          channels,
          canonFeed,
          null,
          slotIndex,
        );
        return { idx, region, t0, promise };
      }

      const canShiftX = region.x + region.width >= canonW;
      const canShiftY = region.y + region.height >= canonH;
      if (canShiftX && canShiftY) {
        const shiftX = region.x + region.width - canonW;
        const shiftY = region.y + region.height - canonH;
        const shiftedRegion = {
          x: shiftX,
          y: shiftY,
          width: canonW,
          height: canonH,
          overlap: region.overlap,
        };
        const offX = (region.x - shiftX) * scale;
        const offY = (region.y - shiftY) * scale;
        const tileIn = extractTile(shiftedRegion, channels);
        const promise = this.inferCompiledTile(
          context,
          canonCompiled,
          tileIn,
          canonW,
          canonH,
          channels,
          canonFeed,
          {
            outW: region.width * scale,
            outH: region.height * scale,
            offX,
            offY,
          },
          slotIndex,
        );
        return { idx, region, t0, promise };
      }

      const tileIn = padToCanon(region.width, region.height, extractTile(region, channels));
      const promise = this.inferCompiledTile(
        context,
        canonCompiled,
        tileIn,
        canonW,
        canonH,
        channels,
        canonFeed,
        {
          outW: region.width * scale,
          outH: region.height * scale,
          offX: 0,
          offY: 0,
        },
        slotIndex,
      );
      return { idx, region, t0, promise };
    };

    let inFlight = null;
    let pendingDone = null;
    if (regions.length > 0 && !(signal && signal.aborted)) {
      inFlight = launch(0);
    }

    for (let i = 0; i < regions.length; i += 1) {
      if (signal && signal.aborted) {
        if (inFlight) inFlight.promise.catch(() => {});
        throw new DOMException(t('common.cancelled'), 'AbortError');
      }
      if (pendingDone) {
        onTileDone(pendingDone.idx, pendingDone.region, pendingDone.tileOut, pendingDone.elapsedMs);
      }
      let launched = null;
      // Submit tile i+1 (extractTile + pad + writeTensor + dispatch) BEFORE
      // awaiting tile i's readTensor — the whole point of ping-pong slots.
      if (doubleBuffered && i + 1 < regions.length) {
        launched = launch(i + 1);
      }
      const tileOut = await inFlight.promise;
      pendingDone = {
        idx: inFlight.idx,
        region: inFlight.region,
        tileOut,
        elapsedMs: performance.now() - inFlight.t0,
      };
      if (!doubleBuffered && i + 1 < regions.length) {
        // Serialized slot path: only start tile i+1 after tile i completed.
        launched = launch(i + 1);
      }
      inFlight = launched;
    }

    if (pendingDone) {
      onTileDone(pendingDone.idx, pendingDone.region, pendingDone.tileOut, pendingDone.elapsedMs);
    }

    return {
      deviceName: `WebNN (${deviceType.toUpperCase()})`,
    };
  }

  async benchmarkTile({
    wasmBridge,
    modelPayload,
    tileSize = 128,
    channels = 3,
    preferFp16 = true,
    deviceType = 'gpu',
    powerPreference = 'default',
  }) {
    const parsed = this.ensureModelParsed(wasmBridge, modelPayload);
    const { context, key: ctxKey } = await this.getContext(deviceType, powerPreference);
    const dummy = new Float32Array(tileSize * tileSize * channels).fill(0.5);

    // Warmup compiles the MLGraph + persistent MLTensors and boosts GPU out of idle P8 state.
    const wStart = performance.now();
    for (let w = 0; w < 6; w += 1) {
      await this.inferTileWebNn(context, ctxKey, parsed, dummy, tileSize, tileSize, channels, 0, preferFp16);
      if (performance.now() - wStart >= 75) break;
    }

    let totalMs = 0;
    const runs = 3;
    for (let i = 0; i < runs; i += 1) {
      const t0 = performance.now();
      await this.inferTileWebNn(context, ctxKey, parsed, dummy, tileSize, tileSize, channels, 0, preferFp16);
      totalMs += performance.now() - t0;
    }
    return {
      avgTileMs: totalMs / runs,
      deviceName: `WebNN (${deviceType.toUpperCase()})`,
    };
  }

  dispose() {
    for (const compiled of this.graphCache.values()) {
      destroyCompiledWebNn(compiled);
    }
    this.graphCache.clear();
    this.fp16FallbackKeys.clear();
    for (const ctx of this.contexts.values()) {
      if (ctx && typeof ctx.destroy === 'function') {
        try { ctx.destroy(); } catch { /* ignore */ }
      }
    }
    this.contexts.clear();
    this.parsedCache = null;
  }
}
