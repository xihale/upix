// WASM (CPU) SIMD128 multi-Worker tile backend (`WasmCpuBackend`).

import { supportsWasmSimd128 } from '../wasm-bridge.js';
import { WorkerRpcSlot, createAbortError } from '../worker-rpc-slot.js';
import { getLocale, t } from '../../i18n/index.js';
import {
  MAX_WASM_WORKERS,
  defaultThreadCount,
  formatWasmDeviceName,
  memoryBudgetedThreadCount,
  resolveWasmMemoryBudgetBytes,
  systemThreadMax,
} from './probe.js';

export { MAX_WASM_WORKERS, defaultThreadCount, memoryBudgetedThreadCount, systemThreadMax };

const MODEL_LOAD_STAGING_BUDGET_DIVISOR = 16;

export function resolveModelLoadConcurrency(
  modelBytes = 0,
  {
    deviceMemory = (typeof navigator !== 'undefined' ? navigator.deviceMemory : undefined),
    memoryBudgetBytes = undefined,
    maxConcurrency = MAX_WASM_WORKERS,
  } = {},
) {
  const cap = Math.max(1, Math.min(Math.floor(Number(maxConcurrency) || 1), MAX_WASM_WORKERS));
  const parsedModelBytes = Number(modelBytes);
  if (!Number.isFinite(parsedModelBytes) || parsedModelBytes <= 0) {
    return cap;
  }
  const parsedBudget = Number(memoryBudgetBytes);
  const budget = Number.isFinite(parsedBudget) && parsedBudget > 0
    ? parsedBudget
    : resolveWasmMemoryBudgetBytes(deviceMemory);
  const stagingBudgetBytes = Math.floor(budget / MODEL_LOAD_STAGING_BUDGET_DIVISOR);
  if (parsedModelBytes >= stagingBudgetBytes) {
    return 1;
  }
  return Math.max(1, Math.min(cap, Math.floor(stagingBudgetBytes / parsedModelBytes)));
}

function resolveRequestedThreads(threads, modelBytes = 0) {
  if (threads === 'auto' || threads === 0 || threads == null) {
    return defaultThreadCount(modelBytes);
  }
  return Math.max(1, Math.min(Number(threads) || 1, systemThreadMax()));
}

export class WasmCpuBackend {
  constructor(hostBridgeOrGetter) {
    this._getHostBridge = typeof hostBridgeOrGetter === 'function'
      ? hostBridgeOrGetter
      : () => hostBridgeOrGetter;
    this.simd128 = supportsWasmSimd128();
    this.slots = [];
    this.pendingSlots = new Set();
    this.poolGeneration = 0;
    this.fallbackSession = null;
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

  getDeviceName(threads = defaultThreadCount()) {
    return formatWasmDeviceName({
      simd128: this.simd128,
      workersSupported: this.workersSupported,
      threads,
    });
  }

  trimPool(target) {
    const clampedTarget = Math.max(0, Math.floor(Number(target) || 0));
    if (clampedTarget >= this.slots.length) return 0;
    const surplus = this.slots.splice(clampedTarget);
    for (const slot of surplus) {
      slot.terminate();
    }
    return surplus.length;
  }

  async ensurePool(desiredThreads, maxPoolThreads = desiredThreads) {
    if (!this.workersSupported) return;
    const minTarget = Math.max(1, Math.min(desiredThreads || defaultThreadCount(), MAX_WASM_WORKERS));
    const maxTarget = Math.max(
      minTarget,
      Math.min(maxPoolThreads || minTarget, MAX_WASM_WORKERS),
    );
    if (this.slots.length > maxTarget) {
      this.trimPool(maxTarget);
    }
    const needed = minTarget - this.slots.length;
    if (needed <= 0) return;

    const generation = this.poolGeneration;
    const pendingSlots = [];
    try {
      for (let i = 0; i < needed; i += 1) {
        const w = new Worker(new URL('../cpu.worker.js', import.meta.url), { type: 'module' });
        const slot = new WorkerRpcSlot(w);
        slot.loadedModelName = '';
        pendingSlots.push(slot);
        this.pendingSlots.add(slot);
      }
      const wasmModule = this.hostBridge.module;
      const locale = getLocale();
      await Promise.all(
        pendingSlots.map((slot) => slot.request({ type: 'init', wasmModule, locale })),
      );
      for (const slot of pendingSlots) {
        this.pendingSlots.delete(slot);
      }
      if (this.poolGeneration !== generation) {
        for (const slot of pendingSlots) {
          slot.terminate();
        }
        return;
      }
      this.slots.push(...pendingSlots);
    } catch {
      for (const slot of pendingSlots) {
        this.pendingSlots.delete(slot);
        slot.terminate();
      }
      if (this.poolGeneration !== generation) {
        return;
      }
      this.workersSupported = false;
      this.terminateAll();
    }
  }

  terminateAll() {
    this.poolGeneration += 1;
    for (const s of this.slots) {
      s.terminate();
    }
    this.slots = [];
    for (const s of this.pendingSlots) {
      s.terminate();
    }
    this.pendingSlots.clear();
  }

  async prepareModel(modelPayload, desiredThreads, activeThreads = desiredThreads, signal = null) {
    if (signal?.aborted) {
      throw createAbortError();
    }

    const onAbort = signal ? () => { this.terminateAll(); } : null;
    if (signal) {
      signal.addEventListener('abort', onAbort, { once: true });
    }

    try {
      const modelBytes = modelPayload?.binBytes?.byteLength || 0;
      const poolThreads = Math.max(
        1,
        Math.min(desiredThreads || defaultThreadCount(modelBytes), MAX_WASM_WORKERS),
      );
      const targetActive = Math.max(
        1,
        Math.min(activeThreads || poolThreads, poolThreads),
      );

      const initialGeneration = this.poolGeneration;
      await this.ensurePool(targetActive, poolThreads);
      if (signal?.aborted || (this.workersSupported && this.poolGeneration !== initialGeneration)) {
        throw createAbortError();
      }

      const activeCount = Math.min(this.slots.length, targetActive);

      if (activeCount > 0) {
        const generation = this.poolGeneration;
        const activeSlots = this.slots.slice(0, activeCount);
        const slotsToLoad = activeSlots.filter((slot) => slot.loadedModelName !== modelPayload.name);
        if (slotsToLoad.length > 0) {
          const locale = getLocale();
          const concurrency = Math.min(
            slotsToLoad.length,
            resolveModelLoadConcurrency(modelBytes),
          );
          let nextSlotIndex = 0;
          let loadFailed = false;
          const loadWorker = async () => {
            while (!loadFailed) {
              if (signal?.aborted || this.poolGeneration !== generation) {
                loadFailed = true;
                throw createAbortError();
              }
              const idx = nextSlotIndex;
              if (idx >= slotsToLoad.length) break;
              nextSlotIndex += 1;
              const slot = slotsToLoad[idx];
              if (slot.loadedModelName === modelPayload.name) continue;
              const binCopy = modelPayload.binBytes.slice().buffer;
              try {
                await slot.request(
                  {
                    type: 'load_model',
                    locale,
                    modelName: modelPayload.name,
                    paramText: modelPayload.paramText,
                    binBuffer: binCopy,
                  },
                  [binCopy],
                );
              } catch (err) {
                loadFailed = true;
                throw err;
              }
              if (signal?.aborted || this.poolGeneration !== generation) {
                loadFailed = true;
                throw createAbortError();
              }
              slot.loadedModelName = modelPayload.name;
            }
          };

          await Promise.all(Array.from({ length: concurrency }, () => loadWorker()));
        }
        if (signal?.aborted || this.poolGeneration !== generation) {
          throw createAbortError();
        }
        return activeSlots;
      }

      // Fallback when Workers are unavailable
      if (!this.fallbackSession || this.fallbackSession.name !== modelPayload.name) {
        if (this.fallbackSession) this.fallbackSession.loaded.dispose();
        const loaded = this.hostBridge.loadModel(
          modelPayload.name,
          modelPayload.paramText,
          modelPayload.binBytes,
        );
        this.fallbackSession = { name: modelPayload.name, loaded };
      }
      return [];
    } finally {
      if (signal) {
        signal.removeEventListener('abort', onAbort);
      }
    }
  }

  /**
   * Execute tiled inference across the Worker pool, streaming completed tiles into `onTileDone`.
   */
  async runTiles({
    modelPayload,
    regions,
    extractTile,
    channels,
    scale,
    threads,
    signal,
    onTileDone,
  }) {
    let aborted = false;
    const onAbort = () => {
      aborted = true;
      this.terminateAll();
    };
    if (signal) {
      if (signal.aborted) throw createAbortError();
      signal.addEventListener('abort', onAbort, { once: true });
    }

    try {
      const modelBytes = modelPayload?.binBytes?.byteLength || 0;
      const poolThreads = resolveRequestedThreads(threads, modelBytes);
      const activeThreads = Math.max(1, Math.min(poolThreads, regions.length));
      const activeSlots = await this.prepareModel(modelPayload, poolThreads, activeThreads, signal);

      if (activeSlots.length === 0) {
        // Single-thread cooperative fallback
        for (let i = 0; i < regions.length; i += 1) {
          if (signal && signal.aborted) {
            throw new DOMException(t('common.cancelled'), 'AbortError');
          }
          const region = regions[i];
          const tileIn = extractTile(region, channels);
          const t0 = performance.now();
          const tileOut = this.hostBridge.inferTileCpu(
            this.fallbackSession.loaded.handle,
            tileIn,
            region.width,
            region.height,
            channels,
            scale,
          );
          const elapsedMs = performance.now() - t0;
          onTileDone(i, region, tileOut, elapsedMs);
          // Yield so UI can paint progress bar
          await new Promise((r) => setTimeout(r, 0));
        }
        return { deviceName: this.getDeviceName(1) };
      }

      let nextIndex = 0;
      const workerLoop = async (slot) => {
        while (!aborted) {
          const idx = nextIndex;
          if (idx >= regions.length) break;
          nextIndex += 1;
          const region = regions[idx];
          const tileIn = extractTile(region, channels);
          const res = await slot.request(
            {
              type: 'infer_tile',
              tileIndex: idx,
              tileBuffer: tileIn.buffer,
              width: region.width,
              height: region.height,
              channels,
              scale,
            },
            [tileIn.buffer],
          );
          const outF32 = new Float32Array(res.outBuffer);
          onTileDone(idx, region, outF32, res.elapsedMs);
        }
      };

      await Promise.all(activeSlots.map((slot) => workerLoop(slot)));
      return { deviceName: this.getDeviceName(activeSlots.length) };
    } finally {
      if (signal) {
        signal.removeEventListener('abort', onAbort);
      }
    }
  }

  async benchmarkTile({ modelPayload, tileSize = 128, channels = 3, scale = 2, threads = 1 }) {
    const modelBytes = modelPayload?.binBytes?.byteLength || 0;
    const requested = resolveRequestedThreads(threads, modelBytes);
    const activeSlots = await this.prepareModel(modelPayload, requested);
    const dummy = new Float32Array(tileSize * tileSize * channels).fill(0.5);

    if (activeSlots.length > 1) {
      await Promise.all(
        activeSlots.map((slot, idx) => {
          const wBuf = dummy.slice().buffer;
          return slot.request(
            { type: 'infer_tile', tileIndex: idx, tileBuffer: wBuf, width: tileSize, height: tileSize, channels, scale },
            [wBuf],
          );
        }),
      );
      const totalTiles = activeSlots.length * 2;
      let nextTile = 0;
      const t0 = performance.now();
      await Promise.all(
        activeSlots.map(async (slot) => {
          while (true) {
            const idx = nextTile;
            if (idx >= totalTiles) break;
            nextTile += 1;
            const buf = dummy.slice().buffer;
            await slot.request(
              { type: 'infer_tile', tileIndex: idx, tileBuffer: buf, width: tileSize, height: tileSize, channels, scale },
              [buf],
            );
          }
        }),
      );
      const wallMs = performance.now() - t0;
      return {
        avgTileMs: wallMs / totalTiles,
        deviceName: this.getDeviceName(activeSlots.length),
      };
    }

    // Warmup 1 pass + measure 2 passes on single worker
    if (activeSlots.length === 1) {
      const slot = activeSlots[0];
      const wBuf = dummy.slice().buffer;
      await slot.request(
        { type: 'infer_tile', tileIndex: 0, tileBuffer: wBuf, width: tileSize, height: tileSize, channels, scale },
        [wBuf],
      );
      let totalMs = 0;
      const runs = 2;
      for (let i = 0; i < runs; i += 1) {
        const buf = dummy.slice().buffer;
        const res = await slot.request(
          { type: 'infer_tile', tileIndex: i, tileBuffer: buf, width: tileSize, height: tileSize, channels, scale },
          [buf],
        );
        totalMs += res.elapsedMs;
      }
      return {
        avgTileMs: totalMs / runs,
        deviceName: this.getDeviceName(1),
      };
    }

    const h = this.fallbackSession.loaded.handle;
    this.hostBridge.inferTileCpu(h, dummy, tileSize, tileSize, channels, scale);
    const t0 = performance.now();
    this.hostBridge.inferTileCpu(h, dummy, tileSize, tileSize, channels, scale);
    const elapsed = performance.now() - t0;
    return {
      avgTileMs: elapsed,
      deviceName: this.getDeviceName(1),
    };
  }

  dispose() {
    this.terminateAll();
    if (this.fallbackSession) {
      this.fallbackSession.loaded.dispose();
      this.fallbackSession = null;
    }
  }
}
