// Pure output-dimension validation and target resolution helpers for Web post-upscale resizing.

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
