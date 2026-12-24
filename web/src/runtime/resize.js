// Separable high-quality Lanczos-3 and bicubic resampler plus output-dimension
// resolution for Web post-upscale resizing.

export const MAX_WEB_EDGE = 16384;
export const MAX_WEB_PIXELS = 100_000_000;
export const MAX_OUTPUT_SCALE = 16;

export const RESIZE_ERROR_CODES = Object.freeze({
  INVALID_INPUT: 'INVALID_INPUT',
  INVALID_SCALE: 'INVALID_SCALE',
  INVALID_WIDTH: 'INVALID_WIDTH',
  INVALID_HEIGHT: 'INVALID_HEIGHT',
  CONFLICTING_OPTIONS: 'CONFLICTING_OPTIONS',
  EXCEEDS_MAX_EDGE: 'EXCEEDS_MAX_EDGE',
  EXCEEDS_MAX_PIXELS: 'EXCEEDS_MAX_PIXELS',
});

function createResizeError(code, message, details = {}) {
  const err = new Error(message);
  err.code = code;
  err.details = details;
  return err;
}

/**
 * Resolve post-upscale target dimensions from input size, native model scale,
 * and optional user sizing settings. Throws an Error with structured `code`
 * and `details` on invalid, conflicting, or out-of-bounds sizing parameters.
 */
export function resolveOutputDimensions({
  inW,
  inH,
  nativeScale,
  outputScale = 0,
  outputWidth = 0,
  outputHeight = 0,
} = {}) {
  const w0 = Math.floor(Number(inW));
  const h0 = Math.floor(Number(inH));
  const s0 = Math.floor(Number(nativeScale));
  if (!Number.isFinite(w0) || w0 <= 0 || !Number.isFinite(h0) || h0 <= 0 || !Number.isFinite(s0) || s0 <= 0) {
    throw createResizeError(
      RESIZE_ERROR_CODES.INVALID_INPUT,
      'Invalid input dimensions or native model scale',
      { inW: w0, inH: h0, nativeScale: s0 },
    );
  }

  const reqScale = outputScale == null || outputScale === '' ? 0 : Number(outputScale);
  const reqW = outputWidth == null || outputWidth === '' ? 0 : Number(outputWidth);
  const reqH = outputHeight == null || outputHeight === '' ? 0 : Number(outputHeight);

  if (!Number.isFinite(reqScale) || reqScale < 0 || reqScale > MAX_OUTPUT_SCALE) {
    throw createResizeError(
      RESIZE_ERROR_CODES.INVALID_SCALE,
      `outputScale must be 0 (native) or between (0, ${MAX_OUTPUT_SCALE}]`,
      { scale: reqScale, maxScale: MAX_OUTPUT_SCALE },
    );
  }
  if (!Number.isFinite(reqW) || reqW < 0 || !Number.isInteger(reqW) || reqW > MAX_WEB_EDGE) {
    throw createResizeError(
      RESIZE_ERROR_CODES.INVALID_WIDTH,
      `outputWidth must be an integer between 0 and ${MAX_WEB_EDGE}`,
      { width: reqW, maxEdge: MAX_WEB_EDGE },
    );
  }
  if (!Number.isFinite(reqH) || reqH < 0 || !Number.isInteger(reqH) || reqH > MAX_WEB_EDGE) {
    throw createResizeError(
      RESIZE_ERROR_CODES.INVALID_HEIGHT,
      `outputHeight must be an integer between 0 and ${MAX_WEB_EDGE}`,
      { height: reqH, maxEdge: MAX_WEB_EDGE },
    );
  }
  if (reqScale > 0 && (reqW > 0 || reqH > 0)) {
    throw createResizeError(
      RESIZE_ERROR_CODES.CONFLICTING_OPTIONS,
      'outputScale cannot be combined with outputWidth or outputHeight',
      { outputScale: reqScale, outputWidth: reqW, outputHeight: reqH },
    );
  }

  const nativeW = w0 * s0;
  const nativeH = h0 * s0;
  const hasCustom = reqScale > 0 || reqW > 0 || reqH > 0;
  if (!hasCustom) {
    return {
      width: nativeW,
      height: nativeH,
      effectiveScale: s0,
      needsResize: false,
    };
  }

  let dstW;
  let dstH;
  let effectiveScale;

  if (reqScale > 0) {
    dstW = Math.max(1, Math.round(w0 * reqScale));
    dstH = Math.max(1, Math.round(h0 * reqScale));
    effectiveScale = reqScale;
  } else if (reqW > 0 && reqH > 0) {
    dstW = reqW;
    dstH = reqH;
    effectiveScale = Math.sqrt((dstW * dstH) / (w0 * h0));
  } else if (reqW > 0) {
    dstW = reqW;
    dstH = Math.max(1, Math.round((h0 * reqW) / w0));
    effectiveScale = dstW / w0;
  } else {
    dstH = reqH;
    dstW = Math.max(1, Math.round((w0 * reqH) / h0));
    effectiveScale = dstH / h0;
  }

  if (dstW > MAX_WEB_EDGE || dstH > MAX_WEB_EDGE) {
    throw createResizeError(
      RESIZE_ERROR_CODES.EXCEEDS_MAX_EDGE,
      `Target dimensions ${dstW}×${dstH} exceed maximum edge limit (${MAX_WEB_EDGE} px)`,
      { width: dstW, height: dstH, maxEdge: MAX_WEB_EDGE },
    );
  }
  if (dstW * dstH > MAX_WEB_PIXELS) {
    throw createResizeError(
      RESIZE_ERROR_CODES.EXCEEDS_MAX_PIXELS,
      `Target resolution ${dstW}×${dstH} exceeds maximum pixel limit (100 MP)`,
      {
        width: dstW,
        height: dstH,
        pixels: dstW * dstH,
        maxPixels: MAX_WEB_PIXELS,
        maxMegapixels: MAX_WEB_PIXELS / 1_000_000,
      },
    );
  }

  return {
    width: dstW,
    height: dstH,
    effectiveScale,
    needsResize: dstW !== nativeW || dstH !== nativeH,
  };
}

function sinc(x) {
  if (Math.abs(x) < 1e-8) return 1;
  const pix = Math.PI * x;
  return Math.sin(pix) / pix;
}

function lanczos3Weight(x) {
  const ax = Math.abs(x);
  if (ax >= 3) return 0;
  return sinc(ax) * sinc(ax / 3);
}

function bicubicWeight(x) {
  const ax = Math.abs(x);
  if (ax < 1) return (1.5 * ax - 2.5) * ax * ax + 1;
  if (ax < 2) return ((-0.5 * ax + 2.5) * ax - 4) * ax + 2;
  return 0;
}

function buildTapPlan(srcDim, dstDim, filter) {
  const isBicubic = filter === 'bicubic';
  const radius = isBicubic ? 2 : 3;
  const scale = srcDim / dstDim;
  const filterScale = Math.max(1, scale);
  const support = radius * filterScale;

  const starts = new Int32Array(dstDim);
  const counts = new Int32Array(dstDim);
  const offsets = new Int32Array(dstDim);
  const weightChunks = [];
  let totalWeights = 0;

  for (let dst = 0; dst < dstDim; dst += 1) {
    const center = (dst + 0.5) * scale - 0.5;
    let first = Math.floor(center - support);
    let last = Math.ceil(center + support);
    if (first < 0) first = 0;
    if (last >= srcDim) last = srcDim - 1;

    const count = last - first + 1;
    const w = new Float32Array(count);
    let sum = 0;
    for (let k = 0; k < count; k += 1) {
      const dist = (first + k - center) / filterScale;
      const val = isBicubic ? bicubicWeight(dist) : lanczos3Weight(dist);
      w[k] = val;
      sum += val;
    }

    offsets[dst] = totalWeights;
    if (Math.abs(sum) > 1e-12) {
      const invSum = 1 / sum;
      for (let k = 0; k < count; k += 1) w[k] *= invSum;
      starts[dst] = first;
      counts[dst] = count;
      weightChunks.push(w);
      totalWeights += count;
    } else {
      const nearest = Math.max(0, Math.min(srcDim - 1, Math.round(center)));
      starts[dst] = nearest;
      counts[dst] = 1;
      weightChunks.push(new Float32Array([1]));
      totalWeights += 1;
    }
  }

  const weights = new Float32Array(totalWeights);
  let pos = 0;
  for (const chunk of weightChunks) {
    weights.set(chunk, pos);
    pos += chunk.length;
  }
  return { starts, counts, offsets, weights };
}

function clampU8(v) {
  if (v <= 0) return 0;
  if (v >= 255) return 255;
  return Math.floor(v + 0.5);
}

function computeHorizontalRow(
  srcU8,
  srcRowOff,
  ringBuf,
  dstRowOff,
  dstW,
  channels,
  hasAlpha,
  alphaCh,
  planX,
) {
  const { starts, counts, offsets, weights } = planX;
  for (let x = 0; x < dstW; x += 1) {
    const start = starts[x];
    const count = counts[x];
    const wOff = offsets[x];
    let a0 = 0;
    let a1 = 0;
    let a2 = 0;
    let a3 = 0;

    if (hasAlpha) {
      if (channels === 4) {
        for (let k = 0; k < count; k += 1) {
          const w = weights[wOff + k];
          const pxOff = srcRowOff + (start + k) * 4;
          const alpha = srcU8[pxOff + 3];
          const wa = w * (alpha / 255);
          a0 += srcU8[pxOff] * wa;
          a1 += srcU8[pxOff + 1] * wa;
          a2 += srcU8[pxOff + 2] * wa;
          a3 += alpha * w;
        }
      } else {
        for (let k = 0; k < count; k += 1) {
          const w = weights[wOff + k];
          const pxOff = srcRowOff + (start + k) * 2;
          const alpha = srcU8[pxOff + alphaCh];
          const wa = w * (alpha / 255);
          a0 += srcU8[pxOff] * wa;
          a1 += alpha * w;
        }
      }
    } else if (channels === 3) {
      for (let k = 0; k < count; k += 1) {
        const w = weights[wOff + k];
        const pxOff = srcRowOff + (start + k) * 3;
        a0 += srcU8[pxOff] * w;
        a1 += srcU8[pxOff + 1] * w;
        a2 += srcU8[pxOff + 2] * w;
      }
    } else {
      for (let k = 0; k < count; k += 1) {
        const w = weights[wOff + k];
        const pxOff = srcRowOff + (start + k);
        a0 += srcU8[pxOff] * w;
      }
    }

    const dstOff = dstRowOff + x * channels;
    ringBuf[dstOff] = a0;
    if (channels >= 2) ringBuf[dstOff + 1] = a1;
    if (channels >= 3) ringBuf[dstOff + 2] = a2;
    if (channels === 4) ringBuf[dstOff + 3] = a3;
  }
}

/**
 * Separable Lanczos-3 / Catmull-Rom bicubic resampler for interleaved u8 pixel buffers.
 * Supports 1 to 4 channels; uses premultiplied alpha for 2- and 4-channel buffers.
 */
export function resizeImageU8(srcU8, srcW, srcH, dstW, dstH, channels, filter = 'lanczos3') {
  if (!(srcU8 instanceof Uint8Array)) {
    throw new Error('resizeImageU8 expects a Uint8Array source buffer');
  }
  if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
    throw new Error('resizeImageU8 dimensions must be positive');
  }
  if (channels < 1 || channels > 4) {
    throw new Error(`resizeImageU8 unsupported channel count: ${channels}`);
  }
  if (srcU8.length < srcW * srcH * channels) {
    throw new Error('resizeImageU8 source buffer is smaller than srcW * srcH * channels');
  }
  if (srcW === dstW && srcH === dstH) {
    return srcU8.slice(0, srcW * srcH * channels);
  }

  const hasAlpha = channels === 2 || channels === 4;
  const alphaCh = channels - 1;
  const planX = buildTapPlan(srcW, dstW, filter);
  const planY = buildTapPlan(srcH, dstH, filter);

  const srcRowStride = srcW * channels;
  const rowStride = dstW * channels;

  let maxTapCount = 1;
  for (let y = 0; y < dstH; y += 1) {
    if (planY.counts[y] > maxTapCount) {
      maxTapCount = planY.counts[y];
    }
  }

  // Streaming horizontal row ring buffer + row-major vertical scratch accumulator.
  const ringBuf = new Float32Array(maxTapCount * rowStride);
  const cachedRowIndex = new Int32Array(maxTapCount);
  cachedRowIndex.fill(-1);
  const accRow = new Float64Array(rowStride);

  const out = new Uint8Array(dstW * dstH * channels);
  const {
    starts: yStarts,
    counts: yCounts,
    offsets: yOffsets,
    weights: yWeights,
  } = planY;

  for (let y = 0; y < dstH; y += 1) {
    const start = yStarts[y];
    const count = yCounts[y];
    const wOff = yOffsets[y];

    for (let k = 0; k < count; k += 1) {
      const sy = start + k;
      const slot = sy % maxTapCount;
      if (cachedRowIndex[slot] !== sy) {
        computeHorizontalRow(
          srcU8,
          sy * srcRowStride,
          ringBuf,
          slot * rowStride,
          dstW,
          channels,
          hasAlpha,
          alphaCh,
          planX,
        );
        cachedRowIndex[slot] = sy;
      }
    }

    for (let k = 0; k < count; k += 1) {
      const w = yWeights[wOff + k];
      const ringOff = ((start + k) % maxTapCount) * rowStride;
      if (k === 0) {
        for (let i = 0; i < rowStride; i += 1) {
          accRow[i] = ringBuf[ringOff + i] * w;
        }
      } else {
        for (let i = 0; i < rowStride; i += 1) {
          accRow[i] += ringBuf[ringOff + i] * w;
        }
      }
    }

    const outRowOff = y * rowStride;
    if (hasAlpha) {
      if (channels === 4) {
        for (let xOff = 0; xOff < rowStride; xOff += 4) {
          const alphaClamped = Math.max(0, Math.min(255, accRow[xOff + 3]));
          const alphaU8 = clampU8(alphaClamped);
          const dstOff = outRowOff + xOff;
          if (alphaClamped > 1e-3) {
            const invA = 255 / alphaClamped;
            out[dstOff] = clampU8(accRow[xOff] * invA);
            out[dstOff + 1] = clampU8(accRow[xOff + 1] * invA);
            out[dstOff + 2] = clampU8(accRow[xOff + 2] * invA);
          } else {
            out[dstOff] = 0;
            out[dstOff + 1] = 0;
            out[dstOff + 2] = 0;
          }
          out[dstOff + 3] = alphaU8;
        }
      } else {
        for (let xOff = 0; xOff < rowStride; xOff += 2) {
          const alphaClamped = Math.max(0, Math.min(255, accRow[xOff + 1]));
          const alphaU8 = clampU8(alphaClamped);
          const dstOff = outRowOff + xOff;
          if (alphaClamped > 1e-3) {
            const invA = 255 / alphaClamped;
            out[dstOff] = clampU8(accRow[xOff] * invA);
          } else {
            out[dstOff] = 0;
          }
          out[dstOff + 1] = alphaU8;
        }
      }
    } else {
      for (let i = 0; i < rowStride; i += 1) {
        out[outRowOff + i] = clampU8(accRow[i]);
      }
    }
  }

  return out;
}
