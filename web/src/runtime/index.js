// Unified browser runtime for Upix Web (`createUpixRuntime`).
// Orchestrates:
// 1. WebGPU compute backend (`WebGpuBackend`)
// 2. WASM SIMD128 multi-Worker CPU backend (`WasmCpuBackend`)
// 3. Experimental W3C WebNN backend (`WebNnBackend` — `gpu` / `npu` / `cpu`)
// Plus `resolveAutoBackend` architecture- & batch-aware WebGPU/WebNN hybrid routing
// (`batchSizeHint`, warm WebNN graph cache, CUGAN/RealPLKSR WebNN-favored families),
// IndexedDB model management, OOM tile-size shrink ladder, quadratic overlap blending,
// RGBA Mitchell-Netravali alpha bypass, `urn:upix:sr:1` XMP metadata, and batch ZIP export.

import { UpixWasmBridge, supportsWasmSimd128 } from './wasm-bridge.js';
import { UpixModelStore } from './model-store.js';
import {
  MAX_WASM_WORKERS,
  defaultThreadCount,
  formatWasmDeviceName,
  normalizePowerPreference,
  probeWebGpu,
  probeWebNn,
  probeWebNnDevice,
  systemThreadMax,
} from './backends/probe.js';
import { formatOutputFilename } from './filename.js';
import { resolveOutputDimensions } from './resize-dimensions.js';
import { isFollowOutputFormat, normalizeOutputFormat } from '../ui/format.js';
import { t } from '../i18n/index.js';

export const SYNTH_BENCHMARK_MODEL_NAME = 'upix-bench-srvgg-x2';
export const DEFAULT_IDLE_TIMEOUT_MS = 60_000;
export const DEFAULT_HIDDEN_TIMEOUT_MS = 15_000;

const TILE_SHRINK_LADDER = [512, 384, 256, 192, 128, 96, 64];

function chooseAutoTileSize(backendId, modelName = '') {
  const lower = modelName.toLowerCase();
  const isHeavy = lower.includes('rrdb')
    || lower.includes('plksr')
    || lower.includes('hat')
    || lower.includes('dat')
    || lower.includes('swin')
    || lower.includes('esrgan-x')
    || lower.includes('bsrgan')
    || lower.includes('animesharp')
    || lower.includes('ultrasharp')
    || lower.includes('remacri')
    || lower.includes('hfa2k')
    || lower.includes('nomos8k');
  const isMedium = lower.includes('cugan')
    || lower.includes('omnisr')
    || lower.includes('esc');

  if (backendId === 'webgpu') {
    if (isHeavy) return 192;
    if (isMedium) return 256;
    return 384;
  }
  if (backendId === 'webnn') {
    if (isHeavy) return 128;
    if (isMedium) return 192;
    return 256;
  }
  // wasm cpu
  if (isHeavy) return 128;
  if (isMedium) return 160;
  return 192;
}

function isOomLikeError(err) {
  if (!err) return false;
  if (err.isOom) return true;
  const msg = (err.message || String(err)).toLowerCase();
  return msg.includes('out of memory')
    || msg.includes('oom')
    || msg.includes('超限')
    || msg.includes('分配失败')
    || msg.includes('buffer size')
    || msg.includes('allocation');
}

function nextSmallerTileSize(current) {
  for (const step of TILE_SHRINK_LADDER) {
    if (step < current) return step;
  }
  return 0;
}

function normalizePngLevel(pngLevel) {
  if (typeof pngLevel === 'number' && Number.isFinite(pngLevel)) {
    return pngLevel;
  }
  const key = String(pngLevel ?? 'auto').toLowerCase();
  if (key === 'fast') return 1;
  if (key === 'best') return 9;
  return -1;
}

function normalizePositiveInt(value) {
  if (value === undefined || value === null || value === 'auto') return 0;
  const n = Number(value);
  return Number.isFinite(n) && n > 0 ? Math.floor(n) : 0;
}

// Model families where WebNN (LiteRT) warm GPU throughput beats WebGPU by 2.5x-4.1x
// (`docs/webnn-benchmark.md`): Real-CUGAN (Deconvolution) and RealPLKSR (17x17 large kernel).
const WEBNN_WARM_MODEL_KEYS = ['cugan', 'plksr'];

/**
 * WebNN GPU graph is "warm" for a model when `WebNnBackend.graphCache` still holds a compiled
 * graph keyed `${modelName}:gpu:<powerPreference>:<W>x<H>x<C>` — i.e. this exact model was
 * already built and dispatched on the GPU context earlier in this session.
 */
function hasWarmWebNnGpuGraph(webnnBackend, modelName) {
  if (!webnnBackend?.graphCache || typeof webnnBackend.graphCache.keys !== 'function' || !modelName) {
    return false;
  }
  const prefix = `${modelName}:gpu:`;
  for (const key of webnnBackend.graphCache.keys()) {
    if (typeof key === 'string' && key.startsWith(prefix)) {
      return true;
    }
  }
  return false;
}

/**
 * Architecture- & batch-aware `backend: 'auto'` routing.
 * Benchmark facts (`docs/webnn-benchmark.md`):
 * - WebGPU compiles pipelines in ~4-50 ms and already wins on 3x3 / 1x1 families
 *   (SPAN, Compact, ESRGANv3), so it stays the default single-image choice;
 * - WebNN beats WebGPU by 2.5x-4.1x warm on Real-CUGAN and RealPLKSR graphs, once its
 *   slower cold compile is amortized (warm graph cache or a >= 2 image batch);
 * - without WebGPU, even WebNN CPU (XNNPACK) beats a 12-worker WASM SIMD pool by ~1.8-2.5x,
 *   so WebNN (gpu/npu/cpu) routes ahead of the WASM fallback. Callers keep the
 *   `webnn -> webgpu -> wasm` failure chain in `processImage` as the safety net.
 * @param {{
 *   caps: object,
 *   modelName?: string,
 *   batchSizeHint?: number,
 *   webnnBackend?: object,
 * }} opts
 * @returns {{ backend: 'webgpu' | 'webnn' | 'wasm', webnnDevice: 'gpu' | 'npu' | 'cpu' }}
 */
function resolveAutoBackend({ caps, modelName = '', batchSizeHint = 1, webnnBackend = null } = {}) {
  const webgpuOk = Boolean(caps?.webgpu?.available);
  const webnnOk = Boolean(caps?.webnn?.available);
  const devices = caps?.webnn?.features?.webnnDevices || {};
  const batch = Math.max(1, Math.floor(Number(batchSizeHint) || 1));
  const lower = String(modelName || '').toLowerCase();

  // No WebGPU at all: WebNN is the only hardware accelerator here.
  if (!webgpuOk && webnnOk) {
    const webnnDevice = devices.gpu ? 'gpu' : (devices.npu ? 'npu' : 'cpu');
    return { backend: 'webnn', webnnDevice };
  }

  if (webgpuOk && webnnOk && devices.gpu) {
    const warmGraph = hasWarmWebNnGpuGraph(webnnBackend, modelName);
    const webnnFavoured = WEBNN_WARM_MODEL_KEYS.some((k) => lower.includes(k));
    if (warmGraph || (batch >= 2 && webnnFavoured)) {
      return { backend: 'webnn', webnnDevice: 'gpu' };
    }
  }

  return { backend: webgpuOk ? 'webgpu' : 'wasm', webnnDevice: 'gpu' };
}

const WEBNN_ALL_DEVICES = ['gpu', 'npu', 'cpu'];

function normalizeWebNnProbeRequest(probeWebNnOpt) {
  if (!probeWebNnOpt) {
    return { eager: false, devices: null, stopOnFirstAvailable: false };
  }
  if (probeWebNnOpt === true) {
    return { eager: true, devices: WEBNN_ALL_DEVICES, stopOnFirstAvailable: false };
  }
  if (typeof probeWebNnOpt === 'object') {
    const rawDevices = probeWebNnOpt.devices;
    const devices = rawDevices == null
      ? WEBNN_ALL_DEVICES
      : (Array.isArray(rawDevices) ? rawDevices : [rawDevices]);
    return {
      eager: true,
      devices,
      stopOnFirstAvailable: Boolean(probeWebNnOpt.stopOnFirstAvailable),
    };
  }
  return { eager: false, devices: null, stopOnFirstAvailable: false };
}

function needsWebNnUpgrade(cachedWebNn, req, powerPref) {
  if (!req.eager) return false;
  if (!cachedWebNn) return true;
  if (cachedWebNn.powerPreference && cachedWebNn.powerPreference !== powerPref) return true;
  const devices = cachedWebNn.features?.webnnDevices;
  if (!devices) return cachedWebNn.probed === false;
  if (req.stopOnFirstAvailable) {
    for (const rawDev of req.devices) {
      const dev = String(rawDev || '').toLowerCase();
      if (!WEBNN_ALL_DEVICES.includes(dev)) continue;
      if (devices[dev] === true) return false;
      if (devices[dev] === null || devices[dev] === undefined) return true;
    }
    return false;
  }
  return req.devices.some((rawDev) => {
    const dev = String(rawDev || '').toLowerCase();
    return WEBNN_ALL_DEVICES.includes(dev) && (devices[dev] === null || devices[dev] === undefined);
  });
}

class UpixRuntime {
  constructor(config = {}) {
    this.config = config;
    this.initPromise = null;
    this.wasm = null;
    this.modelStore = null;
    this.cpuBackend = null;
    this.webgpuBackend = null;
    this.webnnBackend = null;
    this._cpuBackendPromise = null;
    this._webgpuBackendPromise = null;
    this._webnnBackendPromise = null;
    this.encodeWorker = null;
    this._encodeWorkerPromise = null;
    this._imageIoModule = null;
    this._imageIoPromise = null;
    this.webnnAutoDisabled = false; // latched when auto-routed WebNN fails; degrades to WebGPU/WASM
    this.cachedCapabilities = null;
    this.modelMetaCache = new Map(); // modelName -> { scale, modelChannels, binLen }
    this.idleTimeoutMs = config.idleTimeoutMs === undefined ? DEFAULT_IDLE_TIMEOUT_MS : config.idleTimeoutMs;
    this.hiddenTimeoutMs = config.hiddenTimeoutMs === undefined ? DEFAULT_HIDDEN_TIMEOUT_MS : config.hiddenTimeoutMs;
    this._now = typeof config.now === 'function' ? config.now : () => Date.now();
    this._activeJobs = 0;
    this._idleTimer = null;
    this._documentHidden = false;
    this._hasWarmResources = false;
    this._lastActivityAt = null;
  }

  _clearIdleTimer() {
    if (this._idleTimer !== null) {
      clearTimeout(this._idleTimer);
      this._idleTimer = null;
    }
  }

  _remainingIdleDelayMs() {
    if (!Number.isFinite(this.idleTimeoutMs) || this.idleTimeoutMs < 0) {
      return this.idleTimeoutMs;
    }
    if (this._lastActivityAt === null) {
      return this.idleTimeoutMs;
    }
    const elapsedMs = Math.max(0, this._now() - this._lastActivityAt);
    return Math.max(0, this.idleTimeoutMs - elapsedMs);
  }

  _hiddenIdleDelayMs() {
    const remainingVisibleMs = this._remainingIdleDelayMs();
    const hasHidden = Number.isFinite(this.hiddenTimeoutMs) && this.hiddenTimeoutMs >= 0;
    const hasVisible = Number.isFinite(remainingVisibleMs) && remainingVisibleMs >= 0;
    if (hasHidden && hasVisible) {
      return Math.min(this.hiddenTimeoutMs, remainingVisibleMs);
    }
    if (hasHidden) return this.hiddenTimeoutMs;
    return remainingVisibleMs;
  }

  _scheduleIdleReap(delayMs) {
    this._clearIdleTimer();
    if (this._activeJobs > 0) return;
    if (!Number.isFinite(delayMs) || delayMs < 0) return;
    this._idleTimer = setTimeout(() => {
      this._idleTimer = null;
      this.releaseIdleResources();
    }, delayMs);
    if (this._idleTimer && typeof this._idleTimer.unref === 'function') {
      this._idleTimer.unref();
    }
  }

  _beginActivity() {
    this._activeJobs += 1;
    this._hasWarmResources = true;
    this._lastActivityAt = null;
    this._clearIdleTimer();
  }

  _endActivity() {
    this._activeJobs = Math.max(0, this._activeJobs - 1);
    if (this._activeJobs === 0) {
      this._lastActivityAt = this._now();
      if (!this._hasWarmResources) {
        this._clearIdleTimer();
        return;
      }
      this._scheduleIdleReap(this._documentHidden ? this._hiddenIdleDelayMs() : this.idleTimeoutMs);
    }
  }

  async _runTracked(fn) {
    this._beginActivity();
    try {
      return await fn();
    } finally {
      this._endActivity();
    }
  }

  handleVisibilityChange(hidden = typeof document !== 'undefined' ? document.hidden : false) {
    this._documentHidden = Boolean(hidden);
    if (this._activeJobs > 0) {
      return;
    }
    if (!this._hasWarmResources) {
      this._clearIdleTimer();
      return;
    }
    if (this._documentHidden) {
      this._scheduleIdleReap(this._hiddenIdleDelayMs());
    } else {
      this._scheduleIdleReap(this._remainingIdleDelayMs());
    }
  }

  async getWebGpuBackend() {
    if (this.webgpuBackend) return this.webgpuBackend;
    if (!this._webgpuBackendPromise) {
      this._webgpuBackendPromise = import('./backends/webgpu.js')
        .then(({ WebGpuBackend }) => {
          this.webgpuBackend = new WebGpuBackend();
          return this.webgpuBackend;
        })
        .catch((err) => {
          this._webgpuBackendPromise = null;
          throw err;
        });
    }
    return this._webgpuBackendPromise;
  }

  async getWebNnBackend() {
    if (this.webnnBackend) return this.webnnBackend;
    if (!this._webnnBackendPromise) {
      this._webnnBackendPromise = import('./backends/webnn.js')
        .then(({ WebNnBackend }) => {
          this.webnnBackend = new WebNnBackend();
          return this.webnnBackend;
        })
        .catch((err) => {
          this._webnnBackendPromise = null;
          throw err;
        });
    }
    return this._webnnBackendPromise;
  }

  async getCpuBackend() {
    await this.init();
    if (this.cpuBackend) return this.cpuBackend;
    if (!this._cpuBackendPromise) {
      this._cpuBackendPromise = import('./backends/wasm-cpu.js')
        .then(({ WasmCpuBackend }) => {
          this.cpuBackend = new WasmCpuBackend(() => this.wasm);
          return this.cpuBackend;
        })
        .catch((err) => {
          this._cpuBackendPromise = null;
          throw err;
        });
    }
    return this._cpuBackendPromise;
  }

  async getEncodeWorker() {
    if (this.encodeWorker) return this.encodeWorker;
    if (!this._encodeWorkerPromise) {
      this._encodeWorkerPromise = import('./encode-worker.js')
        .then(({ EncodeWorkerManager }) => {
          this.encodeWorker = new EncodeWorkerManager(() => this.wasm);
          return this.encodeWorker;
        })
        .catch((err) => {
          this._encodeWorkerPromise = null;
          throw err;
        });
    }
    return this._encodeWorkerPromise;
  }

  async _loadImageIo() {
    if (this._imageIoModule) return this._imageIoModule;
    if (!this._imageIoPromise) {
      this._imageIoPromise = import('./image-io.js')
        .then((mod) => {
          this._imageIoModule = mod;
          return mod;
        })
        .catch((err) => {
          this._imageIoPromise = null;
          throw err;
        });
    }
    return this._imageIoPromise;
  }

  async init() {
    if (this.wasm) return this;
    if (!this.initPromise) {
      const pending = (async () => {
        const bridge = await UpixWasmBridge.create(this.config.wasmUrl);
        if (this.initPromise !== pending) {
          if (typeof bridge?.dispose === 'function') {
            bridge.dispose();
          }
          return this;
        }
        this.wasm = bridge;
        if (!this.modelStore) {
          this.modelStore = new UpixModelStore(() => this.wasm);
        }
        if (this.cachedCapabilities && !this.cachedCapabilities.wasm?.available) {
          this.cachedCapabilities = null;
        }
        return this;
      })().catch((err) => {
        if (this.initPromise === pending) {
          this.initPromise = null;
        }
        throw err;
      });
      this.initPromise = pending;
    }
    return this.initPromise;
  }

  getModelBriefMeta(modelPayload) {
    const binLen = modelPayload.binBytes ? modelPayload.binBytes.byteLength : 0;
    const cached = this.modelMetaCache.get(modelPayload.name);
    if (cached && cached.binLen === binLen) {
      return cached;
    }
    const probeLoaded = this.wasm.loadModel(
      modelPayload.name,
      modelPayload.paramText,
      modelPayload.binBytes,
    );
    try {
      const entry = {
        scale: Math.max(1, probeLoaded.meta.scale_factor || 2),
        modelChannels: probeLoaded.meta.input_channels === 1 ? 1 : 3,
        binLen,
      };
      this.modelMetaCache.set(modelPayload.name, entry);
      return entry;
    } finally {
      probeLoaded.dispose();
    }
  }

  async getCapabilities({
    refresh = false,
    probeGpu = false,
    probeWebNn: shouldProbeWebNn = false,
    powerPreference,
    gpuPower,
    webnnPower,
    webnnPowerPreference,
  } = {}) {
    const webnnReq = normalizeWebNnProbeRequest(shouldProbeWebNn);
    const powerPref = normalizePowerPreference(
      powerPreference || gpuPower || webnnPower || webnnPowerPreference,
    );
    if (this.cachedCapabilities && !refresh) {
      const cachedGpuPower = normalizePowerPreference(this.cachedCapabilities.webgpu?.powerPreference);
      const upgradeGpu = probeGpu && (
        this.cachedCapabilities.webgpu?.probed === false
        || cachedGpuPower !== powerPref
      );
      const upgradeWebNn = needsWebNnUpgrade(this.cachedCapabilities.webnn, webnnReq, powerPref);
      if (upgradeGpu || upgradeWebNn) {
        const [webgpu, webnn] = await Promise.all([
          upgradeGpu
            ? probeWebGpu({ eager: true, powerPreference: powerPref })
            : this.cachedCapabilities.webgpu,
          upgradeWebNn
            ? probeWebNn({
              eager: true,
              devices: webnnReq.devices,
              stopOnFirstAvailable: webnnReq.stopOnFirstAvailable,
              existing: this.cachedCapabilities.webnn,
              powerPreference: powerPref,
            })
            : this.cachedCapabilities.webnn,
        ]);
        this.cachedCapabilities = { ...this.cachedCapabilities, webgpu, webnn };
      }
      return this.cachedCapabilities;
    }

    let wasmAvailable = false;
    let wasmReason;
    try {
      await this.init();
      wasmAvailable = true;
    } catch (err) {
      wasmReason = err instanceof Error ? err.message : String(err);
    }

    const [webgpu, webnn] = await Promise.all([
      probeWebGpu({ eager: probeGpu, powerPreference: powerPref }),
      probeWebNn({
        eager: webnnReq.eager,
        devices: webnnReq.devices,
        stopOnFirstAvailable: webnnReq.stopOnFirstAvailable,
        powerPreference: powerPref,
      }),
    ]);

    const hwThreads = (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) || 4;
    const threads = Math.max(1, Math.min(hwThreads, MAX_WASM_WORKERS));
    const simd128 = supportsWasmSimd128();
    const isolated = globalThis.crossOriginIsolated === true;
    const autoThreads = defaultThreadCount();
    const wasm = {
      id: 'wasm',
      available: wasmAvailable,
      label: 'WASM (CPU)',
      deviceName: wasmAvailable
        ? (this.cpuBackend
          ? this.cpuBackend.getDeviceName(autoThreads)
          : formatWasmDeviceName({ simd128, threads: autoThreads }))
        : t('common.unavailable'),
      reason: wasmReason,
      features: {
        simd128,
        threads,
        // What '自动' resolves to for the next run — surfaced in the UI.
        autoThreads,
        crossOriginIsolated: isolated,
      },
    };

    this.cachedCapabilities = { webgpu, wasm, webnn };
    return this.cachedCapabilities;
  }

  async probeWebNnDevice(deviceType = 'gpu', powerPreference = 'default') {
    return probeWebNnDevice(deviceType, normalizePowerPreference(powerPreference));
  }

  async listModels(options = {}) {
    return this._runTracked(async () => {
      await this.init();
      return this.modelStore.listModels(options);
    });
  }

  async downloadModel(name, options = {}) {
    return this._runTracked(async () => {
      await this.init();
      this.modelMetaCache.delete(name);
      return this.modelStore.downloadModel(name, options);
    });
  }

  async importModelFiles(fileListOrArray) {
    return this._runTracked(async () => {
      await this.init();
      this.modelMetaCache.clear();
      return this.modelStore.importModelFiles(fileListOrArray);
    });
  }

  async deleteModel(name) {
    return this._runTracked(async () => {
      await this.init();
      this.modelMetaCache.delete(name);
      return this.modelStore.deleteModel(name);
    });
  }

  async clearModelCache() {
    return this._runTracked(async () => {
      await this.init();
      this.modelMetaCache.clear();
      return this.modelStore.clearCache();
    });
  }

  async probeImage(fileOrBlob) {
    return this._runTracked(async () => {
      await this.init();
      const { decodeInputImage } = await this._loadImageIo();
      return decodeInputImage(fileOrBlob, this.wasm, { metadataOnly: true });
    });
  }

  async resolveModelPayload(modelName) {
    if (!modelName || modelName === SYNTH_BENCHMARK_MODEL_NAME) {
      const { getSyntheticBenchmarkModel } = await import('./synth-model.js');
      return getSyntheticBenchmarkModel();
    }
    return this._runTracked(async () => {
      await this.init();
      try {
        return await this.modelStore.getModelPayload(modelName);
      } catch (err) {
        const catalog = this.wasm.getCatalog();
        const aliasMatch = catalog.find(
          (c) => c.short_name === modelName || c.name.toLowerCase() === modelName.toLowerCase(),
        );
        if (aliasMatch && aliasMatch.name !== modelName) {
          return this.modelStore.getModelPayload(aliasMatch.name);
        }
        throw err;
      }
    });
  }

  async resolveBackend(requestedBackend = 'auto', {
    powerPreference,
    gpuPower,
    webnnPower,
    webnnPowerPreference,
  } = {}) {
    const req = (requestedBackend || 'auto').toLowerCase();
    if (req === 'webgpu' || req === 'wasm' || req === 'webnn') {
      return req;
    }
    const powerPref = normalizePowerPreference(
      powerPreference || gpuPower || webnnPower || webnnPowerPreference,
    );
    const caps = await this.getCapabilities({
      probeGpu: true,
      probeWebNn: false,
      powerPreference: powerPref,
    });
    if (caps.webgpu.available) return 'webgpu';
    return 'wasm';
  }

  async processImage(fileOrBlob, options = {}) {
    return this._runTracked(() => this._processImageImpl(fileOrBlob, options));
  }

  async _processImageImpl(fileOrBlob, options = {}) {
    await this.init();
    const tStart = performance.now();

    const {
      modelName = 'AnimeJaNai-v2-Compact-x2',
      backend = 'auto',
      powerPreference,
      gpuPower,
      webnnDevice: rawWebnnDevice = 'gpu',
      webnnPower,
      webnnPowerPreference,
      tileSize: rawTileSize,
      tileOverlap = 16,
      preferFp16 = true,
      wasmThreads: rawWasmThreads,
      batchSizeHint = 1,
      outputFormat = 'follow',
      quality = 92,
      jpegSubsampling: rawJpegSubsampling = 420,
      pngLevel: rawPngLevel = 'auto',
      webpLossless = false,
      outputScale = 0,
      outputWidth = 0,
      outputHeight = 0,
      resizeFilter = 'lanczos3',
      filenameTemplate,
      force = false,
      signal,
      onProgress,
      onFallback,
    } = options;

    const powerPref = normalizePowerPreference(
      powerPreference || gpuPower || webnnPower || webnnPowerPreference,
    );
    // Batch callers (e.g. `upscaleBatch`) pass `batchSizeHint = files.length` so the auto
    // router can amortize WebNN's cold compile across the batch; default is a single image.
    const hintBatchSize = Math.max(1, Math.floor(Number(batchSizeHint) || 1));
    let webnnDevice = rawWebnnDevice;
    const tileSize = normalizePositiveInt(rawTileSize);
    const wasmThreads = normalizePositiveInt(rawWasmThreads);
    const jpegSubsampling = Number(rawJpegSubsampling) || 420;
    const pngLevel = normalizePngLevel(rawPngLevel);

    const emitProgress = (patch) => {
      if (typeof onProgress === 'function') {
        onProgress(patch);
      }
    };

    const emitFallback = (from, to, err) => {
      if (typeof onFallback === 'function') {
        onFallback({
          from,
          to,
          reason: err instanceof Error ? err.message : String(err || ''),
        });
      }
    };

    if (signal && signal.aborted) {
      throw new DOMException(t('common.cancelled'), 'AbortError');
    }

    const reqBackend = (backend || 'auto').toLowerCase();
    const explicitBackend = reqBackend === 'webgpu' || reqBackend === 'webnn' || reqBackend === 'wasm';
    let caps;
    let backendUsed;
    if (explicitBackend) {
      caps = await this.getCapabilities({
        probeGpu: reqBackend === 'webgpu',
        probeWebNn: reqBackend === 'webnn' ? { devices: [webnnDevice] } : false,
        powerPreference: powerPref,
      });
      // Explicit `backend: 'webgpu' | 'webnn' | 'wasm'` (e.g. bench-webnn.mjs): never rerouted.
      backendUsed = reqBackend;
    } else {
      caps = await this.getCapabilities({
        probeGpu: true,
        probeWebNn: false,
        powerPreference: powerPref,
      });
      if (!this.webnnAutoDisabled) {
        if (caps.webgpu?.available) {
          const lowerModel = String(modelName || '').toLowerCase();
          const warmGraph = hasWarmWebNnGpuGraph(this.webnnBackend, modelName);
          const webnnFavoured = WEBNN_WARM_MODEL_KEYS.some((k) => lowerModel.includes(k));
          if (warmGraph || (hintBatchSize >= 2 && webnnFavoured)) {
            caps = await this.getCapabilities({
              probeGpu: false,
              probeWebNn: { devices: ['gpu'] },
              powerPreference: powerPref,
            });
          }
        } else {
          caps = await this.getCapabilities({
            probeGpu: false,
            probeWebNn: { devices: WEBNN_ALL_DEVICES, stopOnFirstAvailable: true },
            powerPreference: powerPref,
          });
        }
      }
      const auto = resolveAutoBackend({
        caps,
        modelName,
        batchSizeHint: hintBatchSize,
        webnnBackend: this.webnnBackend,
      });
      if (auto.backend === 'webnn' && this.webnnAutoDisabled) {
        backendUsed = caps.webgpu?.available ? 'webgpu' : 'wasm';
      } else {
        backendUsed = auto.backend;
        if (auto.backend === 'webnn' && options.webnnDevice == null && auto.webnnDevice) {
          webnnDevice = auto.webnnDevice;
        }
      }
    }

    emitProgress({
      phase: 'decode',
      completedTiles: 0,
      totalTiles: 0,
      percentage: 2,
      tileMs: 0,
      tilesPerSec: 0,
      etaMs: 0,
      backendUsed,
      tileSizeUsed: tileSize || 0,
    });

    const { decodeInputImage, encodeOutputImage } = await this._loadImageIo();
    const decoded = await decodeInputImage(fileOrBlob, this.wasm, { metadataOnly: false });
    const {
      width: inW,
      height: inH,
      channels: srcChannels,
      srMarker,
      format: inputFormat,
      metadata: inputMetadata = null,
    } = decoded;

    const sameMarkerModel = !srMarker?.model || !modelName || srMarker.model === modelName;
    if (!force && srMarker && sameMarkerModel) {
      return {
        skipped: true,
        skipReason: t('runtime.skipSrMarker', {
          model: srMarker.model || 'unknown',
          scale: srMarker.scale || '?',
        }),
        existingMarker: srMarker,
        inputWidth: inW,
        inputHeight: inH,
        outputWidth: inW,
        outputHeight: inH,
        scale: srMarker.scale || 1,
        backendUsed,
        deviceName: caps[backendUsed]?.deviceName || '',
        elapsedMs: performance.now() - tStart,
        tilesTotal: 0,
        tileSizeUsed: 0,
      };
    }

    emitProgress({
      phase: 'load-model',
      completedTiles: 0,
      totalTiles: 0,
      percentage: 4,
      tileMs: 0,
      tilesPerSec: 0,
      etaMs: 0,
      backendUsed,
      tileSizeUsed: tileSize || 0,
    });

    const modelPayload = await this.resolveModelPayload(modelName);
    const { scale, modelChannels } = this.getModelBriefMeta(modelPayload);

    const outW = inW * scale;
    const outH = inH * scale;
    const resolvedSize = resolveOutputDimensions({
      inW,
      inH,
      nativeScale: scale,
      outputScale,
      outputWidth,
      outputHeight,
    });
    const targetW = resolvedSize.width;
    const targetH = resolvedSize.height;
    const effectiveScale = resolvedSize.effectiveScale;
    const effectiveMarkerScale = Math.max(1, Math.round(effectiveScale));
    const resolvedFormat = isFollowOutputFormat(outputFormat)
      ? normalizeOutputFormat(inputFormat)
      : normalizeOutputFormat(outputFormat);
    const supportsAlphaOut = resolvedFormat !== 'jpeg';
    const outChannels = srcChannels === 4 && supportsAlphaOut ? 4 : modelChannels;

    let alphaScaled = null;
    if (srcChannels === 4 && outChannels === 4) {
      const pxCount = inW * inH;
      const alphaIn = new Uint8Array(pxCount);
      for (let i = 0; i < pxCount; i += 1) {
        alphaIn[i] = decoded.pixels[i * 4 + 3];
      }
      alphaScaled = this.wasm.bicubicScaleU8(alphaIn, inW, inH, outW, outH);
    }

    const pinnedInput = this.wasm.pinImageU8(decoded.pixels, inW, inH, decoded.pixelChannels ?? srcChannels);

    // `pinnedInput` now owns the only needed copy (inside WASM linear memory).
    // Drop the JS-side decoded pixels: they would otherwise stay reachable for
    // the entire tiled run (e.g. 48MB for a 12MP RGBA source).
    decoded.pixels = null;
    let currentTileSize = tileSize > 0 ? tileSize : chooseAutoTileSize(backendUsed, modelPayload.name);
    let finalPixelsU8;
    let deviceName;
    let tilesTotal = 0;
    let fallbackFrom = '';

    try {
      while (true) {
        if (signal && signal.aborted) {
          throw new DOMException(t('common.cancelled'), 'AbortError');
        }

        const effectiveOverlap = Math.max(0, Math.min(tileOverlap, Math.floor(currentTileSize / 4)));
        const regions = this.wasm.computeTileLayout(inW, inH, currentTileSize, effectiveOverlap);
        tilesTotal = regions.length;

        const blendSession = this.wasm.createBlendSession(outW, outH, modelChannels, outChannels);
        let completedCount = 0;
        let sumTileMs = 0;

        emitProgress({
          phase: backendUsed === 'wasm' ? 'infer' : 'compile',
          completedTiles: 0,
          totalTiles: tilesTotal,
          percentage: 6,
          tileMs: 0,
          tilesPerSec: 0,
          etaMs: 0,
          backendUsed,
          tileSizeUsed: currentTileSize,
        });

        const handleTileDone = (_idx, region, tileOutF32, tileMs) => {
          blendSession.blendTile(tileOutF32, region, scale, effectiveOverlap);
          completedCount += 1;
          sumTileMs += tileMs;
          const avgMs = sumTileMs / completedCount;
          const remaining = Math.max(0, tilesTotal - completedCount);
          const concurrency = backendUsed === 'wasm'
            ? Math.max(
              1,
              Math.min(
                wasmThreads || defaultThreadCount(modelPayload?.binBytes?.byteLength),
                tilesTotal,
                systemThreadMax(),
              ),
            )
            : 1;
          const effectiveTileMs = avgMs / concurrency;
          const etaMs = remaining * effectiveTileMs;
          const percentage = Math.min(94, Math.round(6 + (completedCount / Math.max(1, tilesTotal)) * 88));

          emitProgress({
            phase: 'infer',
            completedTiles: completedCount,
            totalTiles: tilesTotal,
            percentage,
            tileMs: effectiveTileMs,
            tilesPerSec: effectiveTileMs > 0 ? 1000 / effectiveTileMs : 0,
            etaMs,
            backendUsed,
            tileSizeUsed: currentTileSize,
          });
        };

        try {
          if (backendUsed === 'webgpu') {
            const webgpuBackend = await this.getWebGpuBackend();
            const res = await webgpuBackend.runTiles({
              wasmBridge: this.wasm,
              modelPayload,
              regions,
              extractTile: (r, ch) => pinnedInput.extractTileView(r, ch),
              channels: modelChannels,
              preferFp16,
              powerPreference: powerPref,
              signal,
              onCompiled: () => emitProgress({
                phase: 'infer',
                completedTiles: 0,
                totalTiles: tilesTotal,
                percentage: 6,
                tileMs: 0,
                tilesPerSec: 0,
                etaMs: 0,
                backendUsed,
                tileSizeUsed: currentTileSize,
              }),
              onTileDone: handleTileDone,
            });
            deviceName = res.deviceName;
          } else if (backendUsed === 'webnn') {
            const webnnBackend = await this.getWebNnBackend();
            const res = await webnnBackend.runTiles({
              wasmBridge: this.wasm,
              modelPayload,
              regions,
              extractTile: (r, ch) => pinnedInput.extractTile(r, ch),
              channels: modelChannels,
              deviceType: webnnDevice,
              powerPreference: powerPref,
              signal,
              onPhase: () => emitProgress({
                phase: 'compile',
                completedTiles: completedCount,
                totalTiles: tilesTotal,
                percentage: 6,
                tileMs: 0,
                tilesPerSec: 0,
                etaMs: 0,
                backendUsed,
                tileSizeUsed: currentTileSize,
              }),
              onTileDone: handleTileDone,
            });
            deviceName = res.deviceName;
          } else {
            const cpuBackend = await this.getCpuBackend();
            const res = await cpuBackend.runTiles({
              modelPayload,
              regions,
              extractTile: (r, ch) => pinnedInput.extractTile(r, ch),
              channels: modelChannels,
              scale,
              threads: wasmThreads,
              signal,
              onTileDone: handleTileDone,
            });
            deviceName = res.deviceName;
          }

          emitProgress({
            phase: 'blend',
            completedTiles: tilesTotal,
            totalTiles: tilesTotal,
            percentage: 95,
            tileMs: completedCount > 0 ? sumTileMs / completedCount : 0,
            tilesPerSec: 0,
            etaMs: 0,
            backendUsed,
            tileSizeUsed: currentTileSize,
          });

          finalPixelsU8 = blendSession.finalizeToU8(alphaScaled);
          blendSession.dispose();
          break;
        } catch (err) {
          blendSession.dispose();
          if (err && err.name === 'AbortError') {
            throw err;
          }
          if (isOomLikeError(err)) {
            const smaller = nextSmallerTileSize(currentTileSize);
            if (smaller > 0) {
              currentTileSize = smaller;
              continue;
            }
          }
          if (reqBackend === 'auto' && backendUsed === 'webnn') {
            // Auto only: cleanly degrade `webnn -> webgpu -> wasm` when WebNN fails.
            this.webnnAutoDisabled = true;
            const prevBackend = backendUsed;
            backendUsed = caps.webgpu?.available ? 'webgpu' : 'wasm';
            currentTileSize = tileSize > 0 ? tileSize : chooseAutoTileSize(backendUsed, modelPayload.name);
            if (backendUsed === 'wasm') {
              fallbackFrom = prevBackend;
              emitFallback(prevBackend, 'wasm', err);
            }
            continue;
          }
          if (reqBackend === 'auto' && backendUsed === 'webgpu') {
            const prevBackend = backendUsed;
            backendUsed = 'wasm';
            currentTileSize = tileSize > 0 ? tileSize : chooseAutoTileSize('wasm', modelPayload.name);
            fallbackFrom = prevBackend;
            emitFallback(prevBackend, 'wasm', err);
            continue;
          }
          throw err;
        }
      }
    } finally {
      pinnedInput.dispose();
    }

    const resolvedFmt = (resolvedFormat || 'png').toLowerCase().replace(/^\./, '');
    const isLossyWebp = resolvedFmt === 'webp' && !webpLossless;
    let resizeDescriptor = null;

    if (resolvedSize.needsResize) {
      if (signal && signal.aborted) {
        throw new DOMException(t('common.cancelled'), 'AbortError');
      }
      if (!isLossyWebp) {
        resizeDescriptor = {
          srcW: outW,
          srcH: outH,
          dstW: targetW,
          dstH: targetH,
          filter: resizeFilter,
        };
      } else {
        const encodeWorker = await this.getEncodeWorker();
        const workerResized = encodeWorker
          ? await encodeWorker.resizeImage(
            finalPixelsU8,
            outW,
            outH,
            targetW,
            targetH,
            outChannels,
            resizeFilter,
            signal,
          )
          : null;
        if (workerResized) {
          finalPixelsU8 = workerResized;
        } else {
          if (signal && signal.aborted) {
            throw new DOMException(t('common.cancelled'), 'AbortError');
          }
          if (
            typeof this.wasm?.resizeImageU8 === 'function'
            && typeof this.wasm?.exports?.upix_resize_image_u8 === 'function'
          ) {
            finalPixelsU8 = this.wasm.resizeImageU8(
              finalPixelsU8,
              outW,
              outH,
              targetW,
              targetH,
              outChannels,
              resizeFilter,
            );
          } else {
            const { resizeImageU8 } = await import('./resize.js');
            finalPixelsU8 = resizeImageU8(
              finalPixelsU8,
              outW,
              outH,
              targetW,
              targetH,
              outChannels,
              resizeFilter,
            );
          }
        }
      }
    }

    emitProgress({
      phase: 'encode',
      completedTiles: tilesTotal,
      totalTiles: tilesTotal,
      percentage: 98,
      tileMs: 0,
      tilesPerSec: 0,
      etaMs: 0,
      backendUsed,
      tileSizeUsed: currentTileSize,
    });

    const xmp = this.wasm.buildSrXmp(modelPayload.name, effectiveMarkerScale);
    const encodeWorker = await this.getEncodeWorker();
    const encoded = await encodeOutputImage(
      this.wasm,
      finalPixelsU8,
      targetW,
      targetH,
      outChannels,
      {
        outputFormat: resolvedFormat,
        quality,
        jpegSubsampling,
        pngLevel,
        webpLossless,
        signal,
        encodeWorker,
        metadata: inputMetadata,
        resize: resizeDescriptor,
      },
      xmp,
    );

    const filename = formatOutputFilename(
      fileOrBlob.name || 'image',
      modelPayload.name,
      effectiveScale,
      encoded.ext,
      {
        width: targetW,
        height: targetH,
        template: filenameTemplate,
      },
    );
    const elapsedMs = performance.now() - tStart;

    emitProgress({
      phase: 'encode',
      completedTiles: tilesTotal,
      totalTiles: tilesTotal,
      percentage: 100,
      tileMs: 0,
      tilesPerSec: 0,
      etaMs: 0,
      backendUsed,
      tileSizeUsed: currentTileSize,
    });

    return {
      skipped: false,
      blob: encoded.blob,
      mimeType: encoded.mimeType,
      filename,
      inputWidth: inW,
      inputHeight: inH,
      outputWidth: targetW,
      outputHeight: targetH,
      scale: effectiveScale,
      backendUsed,
      ...(fallbackFrom ? { fallbackFrom } : {}),
      deviceName,
      elapsedMs,
      tilesTotal,
      tileSizeUsed: currentTileSize,
    };
  }

  async benchmark(options = {}) {
    return this._runTracked(() => this._benchmarkImpl(options));
  }

  async _benchmarkImpl({
    backend = 'webgpu',
    modelName = '',
    tileSize = 128,
    preferFp16 = true,
    powerPreference,
    gpuPower,
    webnnDevice = 'gpu',
    webnnPower,
    webnnPowerPreference,
    wasmThreads = 1,
  } = {}) {
    await this.init();
    const powerPref = normalizePowerPreference(
      powerPreference || gpuPower || webnnPower || webnnPowerPreference,
    );
    const resolvedBackend = await this.resolveBackend(backend, { powerPreference: powerPref });

    let modelPayload = null;
    if (modelName && modelName !== SYNTH_BENCHMARK_MODEL_NAME) {
      try {
        modelPayload = await this.resolveModelPayload(modelName);
      } catch {
        modelPayload = null;
      }
    }
    if (!modelPayload) {
      const { models } = await this.modelStore.listModels().catch(() => ({ models: [] }));
      const firstInstalled = models.find((m) => m.installed);
      if (firstInstalled) {
        modelPayload = await this.modelStore.getModelPayload(firstInstalled.name).catch(() => null);
      }
    }
    if (!modelPayload) {
      const { getSyntheticBenchmarkModel } = await import('./synth-model.js');
      modelPayload = getSyntheticBenchmarkModel();
    }

    const { scale, modelChannels: channels } = this.getModelBriefMeta(modelPayload);

    let res;
    if (resolvedBackend === 'webgpu') {
      const webgpuBackend = await this.getWebGpuBackend();
      res = await webgpuBackend.benchmarkTile({
        wasmBridge: this.wasm,
        modelPayload,
        tileSize,
        channels,
        preferFp16,
        powerPreference: powerPref,
      });
    } else if (resolvedBackend === 'webnn') {
      const webnnBackend = await this.getWebNnBackend();
      res = await webnnBackend.benchmarkTile({
        wasmBridge: this.wasm,
        modelPayload,
        tileSize,
        channels,
        deviceType: webnnDevice,
        powerPreference: powerPref,
      });
    } else {
      const threads = wasmThreads === 'auto' || wasmThreads === 0
        ? 0
        : Math.min(normalizePositiveInt(wasmThreads) || 1, systemThreadMax());
      const cpuBackend = await this.getCpuBackend();
      res = await cpuBackend.benchmarkTile({
        modelPayload,
        tileSize,
        channels,
        scale,
        threads,
      });
    }

    const avgTileMs = Math.max(0.05, res.avgTileMs);
    const tilesPerSec = 1000 / avgTileMs;
    const mpixPerSec = ((tileSize * tileSize) / 1_000_000) * tilesPerSec;

    return {
      backend: resolvedBackend,
      deviceName: res.deviceName,
      modelName: modelPayload.name,
      tileSize,
      avgTileMs,
      tilesPerSec,
      mpixPerSec,
    };
  }

  async buildZipArchive(entries) {
    const { createZipBlob } = await import('./zip-utils.js');
    return createZipBlob(entries);
  }

  _releaseResources() {
    this._clearIdleTimer();
    if (this.encodeWorker) this.encodeWorker.dispose();
    if (this.cpuBackend) this.cpuBackend.dispose();
    if (this.webgpuBackend) this.webgpuBackend.dispose();
    if (this.webnnBackend) this.webnnBackend.dispose();
    if (this.modelStore && typeof this.modelStore.evictPayloadCache === 'function') {
      this.modelStore.evictPayloadCache();
    }
    if (this.wasm) {
      if (typeof this.wasm.dispose === 'function') {
        this.wasm.dispose();
      }
      this.wasm = null;
    }
    this.initPromise = null;
    if (this._imageIoModule) {
      this._imageIoModule.releaseSharedDecodeSurface();
    }
    this._hasWarmResources = false;
    this._lastActivityAt = null;
  }

  releaseIdleResources() {
    if (this._activeJobs > 0) return false;
    this._releaseResources();
    return true;
  }

  dispose() {
    this._releaseResources();
  }
}

export function createUpixRuntime(config = {}) {
  return new UpixRuntime(config);
}
