// Lightweight capability probe helpers for WebGPU, WebNN, and WASM CPU.
// Kept separate from full backend implementations so startup capability checks
// do not pull WGSL shaders, WebNN graph lowering, or Worker pools into the entry chunk.

import { supportsWasmSimd128 } from '../wasm-bridge.js';
import { t } from '../../i18n/index.js';

export const MAX_WASM_WORKERS = 16;
export const DEFAULT_WASM_MEMORY_BUDGET_BYTES = 512 * 1024 * 1024;
const MIN_WASM_MEMORY_BUDGET_BYTES = 192 * 1024 * 1024;
const MAX_WASM_MEMORY_BUDGET_BYTES = 512 * 1024 * 1024;
const WASM_WORKER_OVERHEAD_BYTES = 32 * 1024 * 1024;
const WASM_WEIGHT_EXPANSION_FACTOR = 2;

export function normalizePowerPreference(value) {
  const key = typeof value === 'string' ? value.trim().toLowerCase() : '';
  if (key === 'low-power' || key === 'high-performance') {
    return key;
  }
  return 'default';
}

export function webGpuAdapterOptions(powerPreference) {
  const pref = normalizePowerPreference(powerPreference);
  return pref === 'default' ? undefined : { powerPreference: pref };
}

export function resolveWasmMemoryBudgetBytes(
  deviceMemory = (typeof navigator !== 'undefined' ? navigator.deviceMemory : undefined),
) {
  const memGiB = Number(deviceMemory);
  if (Number.isFinite(memGiB) && memGiB > 0) {
    const scaled = Math.floor(memGiB * 64 * 1024 * 1024);
    return Math.max(MIN_WASM_MEMORY_BUDGET_BYTES, Math.min(scaled, MAX_WASM_MEMORY_BUDGET_BYTES));
  }
  return DEFAULT_WASM_MEMORY_BUDGET_BYTES;
}

export function estimateWorkerMemoryBytes(modelBytes = 0) {
  const rawBytes = Number(modelBytes);
  const safeBytes = Number.isFinite(rawBytes) && rawBytes > 0 ? rawBytes : 0;
  return Math.ceil(safeBytes * WASM_WEIGHT_EXPANSION_FACTOR) + WASM_WORKER_OVERHEAD_BYTES;
}

export function memoryBudgetedThreadCount({
  modelBytes = 0,
  hardwareConcurrency = (typeof navigator !== 'undefined' ? navigator.hardwareConcurrency : undefined),
  deviceMemory = (typeof navigator !== 'undefined' ? navigator.deviceMemory : undefined),
  memoryBudgetBytes = undefined,
} = {}) {
  const parsedHw = Number(hardwareConcurrency);
  const hw = Number.isFinite(parsedHw) && parsedHw >= 1 ? Math.floor(parsedHw) : 4;
  const hwCap = Math.max(1, Math.min(hw, 12));

  const parsedModelBytes = Number(modelBytes);
  if (!Number.isFinite(parsedModelBytes) || parsedModelBytes <= 0) {
    return hwCap;
  }

  const parsedBudget = Number(memoryBudgetBytes);
  const budget = Number.isFinite(parsedBudget) && parsedBudget > 0
    ? parsedBudget
    : resolveWasmMemoryBudgetBytes(deviceMemory);
  const perWorker = estimateWorkerMemoryBytes(parsedModelBytes);
  const memCap = Math.max(1, Math.floor(budget / perWorker));
  return Math.max(1, Math.min(hwCap, memCap));
}

export function defaultThreadCount(modelBytesOrOptions = 0) {
  if (modelBytesOrOptions && typeof modelBytesOrOptions === 'object') {
    return memoryBudgetedThreadCount(modelBytesOrOptions);
  }
  return memoryBudgetedThreadCount({ modelBytes: modelBytesOrOptions });
}

/** Hard ceiling for worker count on this device: cores, never above 16. */
export function systemThreadMax() {
  const hw = (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) || 4;
  return Math.max(1, Math.min(hw, MAX_WASM_WORKERS));
}

export function formatWasmDeviceName({
  simd128 = supportsWasmSimd128(),
  workersSupported = typeof Worker !== 'undefined',
  threads = defaultThreadCount(),
} = {}) {
  const simdTag = simd128 ? 'SIMD128' : 'Scalar';
  const workerTag = workersSupported && threads > 1 ? `${threads} Workers` : '1 Worker';
  return `WASM ${simdTag} · ${workerTag}`;
}

export function formatGpuDeviceName(info = {}) {
  const desc = (info.description || info.device || '').trim();
  if (desc && !/^0x[0-9a-f]+$/i.test(desc)) {
    return desc;
  }
  const rawVendor = (info.vendor || '').trim();
  const rawArch = (info.architecture || '').trim();
  const vendorMap = {
    nvidia: 'NVIDIA',
    amd: 'AMD',
    intel: 'Intel',
    apple: 'Apple',
    qualcomm: 'Qualcomm',
    arm: 'ARM',
    google: 'Google',
    mesa: 'Mesa',
  };
  const vendor = vendorMap[rawVendor.toLowerCase()]
    || (rawVendor ? rawVendor.charAt(0).toUpperCase() + rawVendor.slice(1) : '');
  if (vendor && rawArch) return `${vendor} (${rawArch})`;
  return vendor || rawArch || 'WebGPU GPU';
}

export async function probeWebGpu({ eager = true, powerPreference = 'default' } = {}) {
  const normalizedPower = normalizePowerPreference(powerPreference);
  if (typeof navigator === 'undefined' || !navigator.gpu) {
    return {
      id: 'webgpu',
      available: false,
      probed: true,
      powerPreference: normalizedPower,
      label: 'WebGPU',
      deviceName: t('common.unavailable'),
      reason: t('runtime.webgpuUnsupportedProbe'),
    };
  }
  if (!eager) {
    return {
      id: 'webgpu',
      available: true,
      probed: false,
      powerPreference: normalizedPower,
      label: 'WebGPU',
      deviceName: 'WebGPU',
      features: {
        fp16: false,
        maxBufferSize: 0,
        maxStorageBufferBindingSize: 0,
      },
    };
  }
  try {
    const adapterOpts = webGpuAdapterOptions(normalizedPower);
    const adapter = adapterOpts
      ? await navigator.gpu.requestAdapter(adapterOpts)
      : await navigator.gpu.requestAdapter();
    if (!adapter) {
      return {
        id: 'webgpu',
        available: false,
        probed: true,
        powerPreference: normalizedPower,
        label: 'WebGPU',
        deviceName: t('runtime.noGpuAdapter'),
        reason: t('runtime.noGpuAdapterReason'),
      };
    }
    const info = adapter.info || {};
    const deviceName = formatGpuDeviceName(info);
    const fp16 = adapter.features ? adapter.features.has('shader-f16') : false;
    const limits = adapter.limits || {};
    return {
      id: 'webgpu',
      available: true,
      probed: true,
      powerPreference: normalizedPower,
      label: 'WebGPU',
      deviceName,
      features: {
        fp16,
        maxBufferSize: limits.maxBufferSize || 268435456,
        maxStorageBufferBindingSize: limits.maxStorageBufferBindingSize || 134217728,
      },
    };
  } catch (err) {
    return {
      id: 'webgpu',
      available: false,
      probed: true,
      powerPreference: normalizedPower,
      label: 'WebGPU',
      deviceName: t('runtime.initFailed'),
      reason: err instanceof Error ? err.message : String(err),
    };
  }
}

const WEBNN_DEVICES = ['gpu', 'npu', 'cpu'];
const WEBNN_DEVICE_LABELS = { gpu: 'GPU', npu: 'NPU', cpu: 'CPU' };

function normalizeWebNnDevices(devices) {
  if (devices == null) {
    return [...WEBNN_DEVICES];
  }
  const list = Array.isArray(devices) ? devices : [devices];
  const seen = new Set();
  const normalized = [];
  for (const item of list) {
    const key = String(item || '').toLowerCase();
    if (WEBNN_DEVICES.includes(key) && !seen.has(key)) {
      seen.add(key);
      normalized.push(key);
    }
  }
  return normalized;
}

/**
 * Maps raw `navigator.ml.createContext` failures (browser DOMException text such as
 * "Failed to execute 'createContext' on 'ML': WebNN is not supported on this platform.")
 * to localized user-facing hints. The raw browser text never reaches the UI directly.
 */
export function friendlyWebNnContextError(err, deviceType = 'gpu') {
  const raw = err instanceof Error ? err.message : String(err ?? '');
  const lower = raw.toLowerCase();
  if (lower.includes('not supported') || lower.includes('unsupported') || lower.includes('not available')) {
    return t('runtime.webnnErrNotSupported');
  }
  if (lower.includes('permission') || lower.includes('denied') || lower.includes('blocked')) {
    return t('runtime.webnnErrBlocked');
  }
  if (lower.includes('out of memory') || lower.includes('allocation') || lower.includes('resource')) {
    return t('runtime.webnnErrOom');
  }
  const label = WEBNN_DEVICE_LABELS[deviceType] ?? String(deviceType).toUpperCase();
  if (lower.includes('device') || lower.includes('adapter')) {
    return t('runtime.webnnErrDevice', { device: label });
  }
  return raw ? t('runtime.webnnErrInitDetail', { detail: raw }) : t('runtime.webnnErrInit');
}

const hasF16 = (dt) => Boolean(dt && typeof dt[Symbol.iterator] === 'function' && Array.from(dt).includes('float16'));
const makeDevMap = (v) => ({ gpu: v, npu: v, cpu: v });

export function supportsWebNnFp16(context) {
  if (!context || typeof context.opSupportLimits !== 'function') return false;
  let lim;
  try {
    lim = context.opSupportLimits();
  } catch {
    return false;
  }
  if (!lim || typeof lim !== 'object') return false;
  const check = (op, req, opt = []) => Boolean(
    op
    && req.every((k) => hasF16(op[k]?.dataTypes))
    && opt.every((k) => !op[k]?.dataTypes || hasF16(op[k].dataTypes)),
  );
  const checkBin = (op) => Boolean(
    op
    && hasF16(op.a?.dataTypes ?? op.input?.dataTypes)
    && (!op.b?.dataTypes || hasF16(op.b.dataTypes))
    && (!op.output?.dataTypes || hasF16(op.output.dataTypes)),
  );
  return hasF16(lim.constant?.dataTypes)
    && check(lim.cast, ['input', 'output'])
    && check(lim.conv2d, ['input'], ['filter', 'bias', 'output'])
    && checkBin(lim.add)
    && checkBin(lim.mul)
    && (!lim.transpose?.input?.dataTypes || hasF16(lim.transpose.input.dataTypes));
}

export async function probeWebNnDevice(deviceType = 'gpu', powerPreference = 'default') {
  const normalizedPower = normalizePowerPreference(powerPreference);
  if (typeof navigator === 'undefined' || !navigator.ml || typeof MLGraphBuilder === 'undefined') {
    return {
      available: false,
      fp16: false,
      reason: t('runtime.webnnNotEnabled'),
    };
  }
  try {
    const ctx = await navigator.ml.createContext({ deviceType, powerPreference: normalizedPower });
    const fp16 = supportsWebNnFp16(ctx);
    if (ctx && typeof ctx.destroy === 'function') {
      ctx.destroy();
    }
    return { available: true, fp16 };
  } catch (err) {
    return {
      available: false,
      fp16: false,
      reason: friendlyWebNnContextError(err, deviceType),
    };
  }
}

export async function probeWebNn({
  eager = true,
  devices = null,
  stopOnFirstAvailable = false,
  existing = null,
  powerPreference = 'default',
} = {}) {
  const normalizedPower = normalizePowerPreference(powerPreference);
  if (typeof navigator === 'undefined' || !navigator.ml || typeof MLGraphBuilder === 'undefined') {
    return {
      id: 'webnn',
      available: false,
      probed: true,
      powerPreference: normalizedPower,
      experimental: true,
      label: 'WebNN',
      deviceName: t('common.disabled'),
      reason: t('runtime.webnnNotEnabled'),
      features: { fp16: false, webnnDevices: makeDevMap(false), webnnDeviceFp16: makeDevMap(false) },
    };
  }
  if (!eager) {
    return {
      id: 'webnn',
      available: true,
      probed: false,
      powerPreference: normalizedPower,
      experimental: true,
      label: 'WebNN',
      deviceName: 'WebNN',
      features: { fp16: false, webnnDevices: makeDevMap(null), webnnDeviceFp16: makeDevMap(null) },
    };
  }

  const samePower = !existing?.powerPreference || existing.powerPreference === normalizedPower;
  const copyBoolMap = (src) => Object.fromEntries(
    WEBNN_DEVICES.map((d) => [d, typeof src?.[d] === 'boolean' ? src[d] : null]),
  );
  const webnnDevices = copyBoolMap(samePower ? existing?.features?.webnnDevices : null);
  const webnnDeviceFp16 = copyBoolMap(samePower ? existing?.features?.webnnDeviceFp16 : null);
  const targetDevices = normalizeWebNnDevices(devices);
  const reasons = {};

  if (stopOnFirstAvailable) {
    for (const dev of targetDevices) {
      if (webnnDevices[dev] === true) {
        break;
      }
      if (webnnDevices[dev] === false) {
        continue;
      }
      const res = await probeWebNnDevice(dev, normalizedPower);
      webnnDevices[dev] = res.available;
      webnnDeviceFp16[dev] = res.available ? Boolean(res.fp16) : false;
      if (!res.available && res.reason) {
        reasons[dev] = res.reason;
      }
      if (res.available) {
        break;
      }
    }
  } else {
    const toProbe = targetDevices.filter((dev) => webnnDevices[dev] === null);
    if (toProbe.length > 0) {
      const results = await Promise.all(toProbe.map((dev) => probeWebNnDevice(dev, normalizedPower)));
      for (let i = 0; i < toProbe.length; i += 1) {
        const dev = toProbe[i];
        const res = results[i];
        webnnDevices[dev] = res.available;
        webnnDeviceFp16[dev] = res.available ? Boolean(res.fp16) : false;
        if (!res.available && res.reason) {
          reasons[dev] = res.reason;
        }
      }
    }
  }

  const allProbed = WEBNN_DEVICES.every((d) => typeof webnnDevices[d] === 'boolean');
  const anyAvailable = WEBNN_DEVICES.some((d) => webnnDevices[d] === true);
  const anyFp16 = WEBNN_DEVICES.some((d) => webnnDevices[d] === true && webnnDeviceFp16[d] === true);
  const supportedList = WEBNN_DEVICES
    .filter((d) => webnnDevices[d] === true)
    .map((d) => WEBNN_DEVICE_LABELS[d]);
  const fallbackReason = reasons.gpu || reasons.cpu || reasons.npu || (samePower ? existing?.reason : undefined);

  return {
    id: 'webnn',
    available: anyAvailable || !allProbed,
    probed: allProbed,
    powerPreference: normalizedPower,
    experimental: true,
    label: 'WebNN',
    deviceName: anyAvailable
      ? `WebNN (${supportedList.join(' / ')})`
      : (allProbed ? t('runtime.webnnNoDevices') : 'WebNN'),
    reason: anyAvailable
      ? undefined
      : (allProbed ? (fallbackReason || t('runtime.webnnNoDevicesReason')) : fallbackReason),
    features: {
      fp16: anyFp16,
      webnnDevices,
      webnnDeviceFp16,
    },
  };
}
