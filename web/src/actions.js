// Controller: every state transition and every runtime call lives here, so the
// views stay declarative (read store, call an action).

import { downloadBlob, isAbort } from './ui/dom.js';
import {
  benchRows, errorMessage, getBackends, hasAnyBackend, isImageFile, isModelFile, stripExt,
} from './ui/format.js';
import {
  buildZipEntryName, dedupeArchivePath, getRelativeDir, isIgnoredMetadataFile, sanitizeRelativePath,
} from './ui/folder-paths.js';
import { getDemoSample, loadSampleFile } from './sample.js';
import {
  clearWorkspaceItems, deleteWorkspaceItems, getWorkspaceBlobs, getWorkspaceInput, getWorkspaceOutput,
  loadWorkspaceBootData, putWorkspaceItems, putWorkspaceMeta, putWorkspaceMetas, putWorkspaceOutput,
  putWorkspaceThumb,
} from './runtime/workspace-store.js';
import { WasmBootError } from './runtime/wasm-bridge.js';
import { normalizePowerPreference } from './runtime/backends/probe.js';
import {
  appendFilenameSuffix, formatBatchZipFilename, sanitizeFilename,
} from './runtime/filename.js';
import {
  MAX_OUTPUT_SCALE, MAX_WEB_EDGE, MAX_WEB_PIXELS, RESIZE_ERROR_CODES, resolveOutputDimensions,
} from './runtime/resize-dimensions.js';
import { formatNumber, t } from './i18n/index.js';

export function formatOutputSizingError(err) {
  if (!err) return '';
  const d = err.details ?? {};
  switch (err.code) {
    case RESIZE_ERROR_CODES.INVALID_INPUT:
      return t('inspector.sizeErrInvalidInput');
    case RESIZE_ERROR_CODES.INVALID_SCALE:
      return t('inspector.sizeErrInvalidScale', { max: String(d.maxScale ?? MAX_OUTPUT_SCALE) });
    case RESIZE_ERROR_CODES.INVALID_WIDTH:
      return t('inspector.sizeErrInvalidWidth', { max: String(d.maxEdge ?? MAX_WEB_EDGE) });
    case RESIZE_ERROR_CODES.INVALID_HEIGHT:
      return t('inspector.sizeErrInvalidHeight', { max: String(d.maxEdge ?? MAX_WEB_EDGE) });
    case RESIZE_ERROR_CODES.CONFLICTING_OPTIONS:
      return t('inspector.sizeErrConflict');
    case RESIZE_ERROR_CODES.EXCEEDS_MAX_EDGE:
      return t('inspector.sizeErrMaxEdge', {
        max: String(d.maxEdge ?? MAX_WEB_EDGE),
        width: String(d.width ?? ''),
        height: String(d.height ?? ''),
      });
    case RESIZE_ERROR_CODES.EXCEEDS_MAX_PIXELS:
      return t('inspector.sizeErrMaxPixels', {
        max: String(d.maxMegapixels ?? Math.round(MAX_WEB_PIXELS / 1_000_000)),
        width: String(d.width ?? ''),
        height: String(d.height ?? ''),
      });
    default:
      return errorMessage(err);
  }
}

export function findOutputSizingError(items, settings, nativeScale = 2) {
  if (!items?.length || !settings) return null;
  const outputScale = settings.outputSizeMode === 'scale' ? settings.outputScale : 0;
  const outputWidth = settings.outputSizeMode === 'custom' ? settings.outputWidth : 0;
  const outputHeight = settings.outputSizeMode === 'custom' ? settings.outputHeight : 0;
  for (const item of items) {
    const w = item?.probe?.width;
    const h = item?.probe?.height;
    if (!(w > 0 && h > 0)) continue;
    try {
      resolveOutputDimensions({
        inW: w,
        inH: h,
        nativeScale,
        outputScale,
        outputWidth,
        outputHeight,
      });
    } catch (err) {
      return err;
    }
  }
  return null;
}

export function canCopyImageToClipboard() {
  return typeof navigator !== 'undefined'
    && typeof navigator.clipboard?.write === 'function'
    && typeof globalThis.ClipboardItem === 'function';
}

export function canSaveToFolder() {
  return typeof globalThis.window !== 'undefined'
    && typeof globalThis.window.showDirectoryPicker === 'function';
}

export function shouldShowFileConflicts({ canExportFolder, queueLength, exportingFolder }) {
  return Boolean(exportingFolder || (canExportFolder && queueLength >= 2));
}

async function entryExistsInDir(dirHandle, filename) {
  try {
    await dirHandle.getFileHandle(filename, { create: false });
    return true;
  } catch (error) {
    if (error?.name === 'NotFoundError') return false;
    if (error?.name === 'TypeMismatchError') return true;
    throw error;
  }
}

async function snapshotDirEntries(dirHandle) {
  if (typeof dirHandle?.keys !== 'function') return null;
  const names = new Set();
  for await (const name of dirHandle.keys()) {
    names.add(name);
  }
  return names;
}

function isFatalFolderExportError(error) {
  return isAbort(error)
    || error?.name === 'QuotaExceededError'
    || error?.name === 'NotAllowedError'
    || error?.name === 'SecurityError';
}

export async function resolveFolderFilename(
  dirHandle,
  rawFilename,
  policy = 'rename',
  reserved = new Set(),
  existingEntries = null,
) {
  const baseName = sanitizeFilename(rawFilename, 'image.png');
  if (policy === 'overwrite') {
    reserved.add(baseName);
    return { action: 'write', filename: baseName };
  }
  const hasEntry = existingEntries
    ? name => existingEntries.has(name)
    : name => entryExistsInDir(dirHandle, name);
  if (policy === 'skip') {
    if (reserved.has(baseName) || await hasEntry(baseName)) {
      return { action: 'skip', filename: baseName };
    }
    reserved.add(baseName);
    return { action: 'write', filename: baseName };
  }
  let candidate = baseName;
  for (let n = 2; reserved.has(candidate) || await hasEntry(candidate); n += 1) {
    candidate = appendFilenameSuffix(baseName, n);
  }
  reserved.add(candidate);
  return { action: 'write', filename: candidate };
}

async function resolveSubdirHandle(rootHandle, relDir, cache) {
  if (!relDir) return rootHandle;
  const cached = cache.get(relDir);
  if (cached) return cached;

  const segments = relDir.split('/');
  let current = rootHandle;
  let currentPath = '';
  for (const segment of segments) {
    if (!segment) continue;
    currentPath = currentPath ? `${currentPath}/${segment}` : segment;
    let nextHandle = cache.get(currentPath);
    if (!nextHandle) {
      nextHandle = await current.getDirectoryHandle(segment, { create: true });
      cache.set(currentPath, nextHandle);
    }
    current = nextHandle;
  }
  return current;
}

async function blobToPng(blob) {
  if (blob.type === 'image/png') return blob;
  if (typeof globalThis.createImageBitmap !== 'function') {
    throw new Error(t('runtime.createImageBitmapUnsupported'));
  }
  const bitmap = await globalThis.createImageBitmap(blob);
  try {
    if (typeof globalThis.OffscreenCanvas === 'function') {
      const canvas = new globalThis.OffscreenCanvas(bitmap.width, bitmap.height);
      const ctx = canvas.getContext('2d');
      if (!ctx) throw new Error(t('runtime.canvas2dUnsupported'));
      ctx.drawImage(bitmap, 0, 0);
      return await canvas.convertToBlob({ type: 'image/png' });
    }
    if (typeof document !== 'undefined') {
      const canvas = document.createElement('canvas');
      canvas.width = bitmap.width;
      canvas.height = bitmap.height;
      const ctx = canvas.getContext('2d');
      if (!ctx) throw new Error(t('runtime.canvas2dUnsupported'));
      ctx.drawImage(bitmap, 0, 0);
      return await new Promise((resolve, reject) => {
        if (typeof canvas.toBlob !== 'function') {
          reject(new Error(t('runtime.canvasBlobUnsupported')));
          return;
        }
        canvas.toBlob(out => {
          if (out) resolve(out);
          else reject(new Error(t('runtime.canvasBlobUnsupported')));
        }, 'image/png');
      });
    }
    throw new Error(t('runtime.canvas2dUnsupported'));
  } finally {
    bitmap.close?.();
  }
}

export const DEFAULT_PROBE_CONCURRENCY = 4;
export const DEFAULT_FOLDER_EXPORT_CONCURRENCY = 4;

export async function runWithConcurrency(items, limit, worker) {
  const list = [...(items ?? [])];
  if (!list.length) return;
  const cap = Math.max(1, Math.min(list.length, Math.floor(Number(limit) || DEFAULT_PROBE_CONCURRENCY)));
  let nextIndex = 0;
  const workers = Array.from({ length: cap }, async () => {
    while (nextIndex < list.length) {
      const current = nextIndex;
      nextIndex += 1;
      await worker(list[current], current);
    }
  });
  await Promise.all(workers);
}

export function createActions({
  runtime,
  store,
  toast,
  probeConcurrency = DEFAULT_PROBE_CONCURRENCY,
  folderExportConcurrency = DEFAULT_FOLDER_EXPORT_CONCURRENCY,
}) {
  const downloadAborts = new Map();
  const downloadProgress = new Map();
  let runAbort = null;
  let disposed = false;
  let folderExportActive = false;
  let nextId = 1;
  let progressFrame = 0;
  let pendingProgress = null;
  const pendingProbePatches = new Map();
  const pendingProbePersistIds = new Set();
  let probeFlushHandle = 0;
  let probeFlushUsesRaf = false;
  const MAX_HYDRATED_ITEMS = 3;
  const persistedInputs = new Set();
  const persistedOutputs = new Set();
  const hydratedOrder = [];
  const itemGens = new Map();
  const inflightHydrations = new Map();
  const thumbQueue = [];
  const queuedOrActiveThumbs = new Set();
  let activeThumbWorkers = 0;

  const getItemGen = id => itemGens.get(id) ?? 0;
  const bumpItemGen = (id) => {
    const next = (itemGens.get(id) ?? 0) + 1;
    itemGens.set(id, next);
    return next;
  };

  const get = () => store.get();
  const setSettings = patch => store.set(s => ({ settings: { ...s.settings, ...patch } }));
  const patchItem = (id, patch) => store.set(s => ({
    queue: s.queue.map(item => (item.id === id ? { ...item, ...patch } : item)),
  }));
  const patchItems = (patchesById) => {
    const entries = patchesById instanceof Map ? patchesById : new Map(patchesById);
    if (!entries.size) return;
    if (!get().queue.some(item => entries.has(item.id))) return;
    store.set(s => ({
      queue: s.queue.map(item => {
        const patch = entries.get(item.id);
        return patch ? { ...item, ...patch } : item;
      }),
    }));
  };
  const findItem = id => get().queue.find(item => item.id === id);
  const findModel = name => get().models.find(m => m.name === name);

  // ── workspace persistence (IndexedDB) ────────────────────────────────
  // Queue items survive refreshes; a record is dropped the moment its output is
  // downloaded, so the next refresh destroys exactly the already-saved images.
  // All writes run through one serialized chain to keep put/delete ordering.
  let wsChain = Promise.resolve();
  const wsEnqueue = (op) => { wsChain = wsChain.then(op).catch(() => { /* storage blocked */ }); };

  // Strips objectURL/bytes/blob duplicates; keeps result metadata only.
  function snapshotResultMeta(result) {
    const rest = { ...result };
    rest.hasBlob = Boolean(result.blob || result.hasBlob);
    const outputSize = result.blob?.size ?? result.bytes?.byteLength ?? result.outputSize;
    if (outputSize != null) rest.outputSize = outputSize;
    delete rest.url;
    delete rest.bytes;
    delete rest.blob;
    return rest;
  }

  function snapshotItemMeta(item) {
    const fileSize = item.file?.size ?? item.fileSize;
    const fileType = item.file?.type || item.fileType || '';
    return {
      id: item.id,
      name: item.name,
      relativePath: item.relativePath || '',
      ...(fileSize != null ? { fileSize } : {}),
      ...(fileType ? { fileType } : {}),
      probe: item.probe ?? null,
      marker: item.marker ?? null,
      force: !!item.force,
      // An interrupted run or probe restores as queued.
      status: (item.status === 'processing' || item.status === 'probing') ? 'queued' : item.status,
      error: item.error ?? '',
      result: item.result ? snapshotResultMeta(item.result) : null,
    };
  }

  const persistNewItems = (ids) => {
    const records = [];
    for (const id of ids) {
      const item = findItem(id);
      if (item) records.push({ ...snapshotItemMeta(item), file: item.file });
    }
    if (records.length) {
      wsEnqueue(async () => {
        await putWorkspaceItems(records);
        for (const rec of records) persistedInputs.add(rec.id);
      });
    }
  };
  const persistItemMeta = (id) => {
    const item = findItem(id);
    if (item) wsEnqueue(() => putWorkspaceMeta(snapshotItemMeta(item)));
  };
  const persistItemsMeta = (ids) => {
    const metas = [];
    for (const id of ids) {
      const item = findItem(id);
      if (item) metas.push(snapshotItemMeta(item));
    }
    if (metas.length) wsEnqueue(() => putWorkspaceMetas(metas));
  };
  const persistItemOutput = (id, outputBlob) => {
    const item = findItem(id);
    if (!item) return;
    const meta = snapshotItemMeta(item);
    wsEnqueue(async () => {
      await putWorkspaceOutput(meta, outputBlob);
      if (outputBlob != null) persistedOutputs.add(id);
      else persistedOutputs.delete(id);
    });
  };
  const forgetItems = (ids) => {
    for (const id of ids) {
      persistedInputs.delete(id);
      persistedOutputs.delete(id);
    }
    wsEnqueue(() => deleteWorkspaceItems(ids));
  };

  function cancelProbeFlush() {
    if (!probeFlushHandle) return;
    if (probeFlushUsesRaf && typeof globalThis.cancelAnimationFrame === 'function') {
      globalThis.cancelAnimationFrame(probeFlushHandle);
    } else {
      clearTimeout(probeFlushHandle);
    }
    probeFlushHandle = 0;
    probeFlushUsesRaf = false;
  }

  function discardPendingPatch(id) {
    const pending = pendingProbePatches.get(id);
    if (pending?.thumbUrl) URL.revokeObjectURL(pending.thumbUrl);
    pendingProbePatches.delete(id);
    pendingProbePersistIds.delete(id);
  }

  function discardAllPendingPatches() {
    for (const pending of pendingProbePatches.values()) {
      if (pending?.thumbUrl) URL.revokeObjectURL(pending.thumbUrl);
    }
    pendingProbePatches.clear();
    pendingProbePersistIds.clear();
  }

  function flushProbeBatch() {
    cancelProbeFlush();
    if (!pendingProbePatches.size && !pendingProbePersistIds.size) return;
    const patches = new Map(pendingProbePatches);
    const persistIds = [...pendingProbePersistIds];
    pendingProbePatches.clear();
    pendingProbePersistIds.clear();
    if (patches.size) {
      const liveIds = new Set(get().queue.map(item => item.id));
      for (const [id, patch] of patches.entries()) {
        if (!liveIds.has(id)) {
          if (patch?.thumbUrl) URL.revokeObjectURL(patch.thumbUrl);
          patches.delete(id);
        }
      }
      if (patches.size) patchItems(patches);
    }
    if (persistIds.length) persistItemsMeta(persistIds);
  }

  function enqueueProbePatch(id, patch, { persist = true } = {}) {
    const prev = pendingProbePatches.get(id);
    if (prev?.thumbUrl && patch?.thumbUrl && prev.thumbUrl !== patch.thumbUrl) {
      URL.revokeObjectURL(prev.thumbUrl);
    }
    pendingProbePatches.set(id, prev ? { ...prev, ...patch } : patch);
    if (persist) pendingProbePersistIds.add(id);
    if (probeFlushHandle) return;
    if (typeof globalThis.requestAnimationFrame === 'function') {
      probeFlushUsesRaf = true;
      probeFlushHandle = globalThis.requestAnimationFrame(flushProbeBatch);
    } else {
      probeFlushUsesRaf = false;
      probeFlushHandle = setTimeout(flushProbeBatch, 0);
    }
  }

  function removeFromHydrated(id) {
    const idx = hydratedOrder.indexOf(id);
    if (idx >= 0) hydratedOrder.splice(idx, 1);
  }

  function collectEvictionPatches(activeId = get().activeId) {
    const patches = new Map();
    for (let i = 0; hydratedOrder.length > MAX_HYDRATED_ITEMS && i < hydratedOrder.length;) {
      const id = hydratedOrder[i];
      const item = findItem(id);
      if (!item) {
        hydratedOrder.splice(i, 1);
        continue;
      }
      if (id === activeId || item.status === 'processing') {
        i += 1;
        continue;
      }
      hydratedOrder.splice(i, 1);
      const patch = {};
      let changed = false;
      if (item.url) {
        URL.revokeObjectURL(item.url);
        patch.url = '';
        changed = true;
      }
      if (item.file && persistedInputs.has(id)) {
        patch.file = null;
        changed = true;
      }
      if (item.result && (item.result.url || (item.result.blob && persistedOutputs.has(id)))) {
        const nextResult = { ...item.result };
        if (nextResult.url) {
          URL.revokeObjectURL(nextResult.url);
          delete nextResult.url;
        }
        if (nextResult.blob && persistedOutputs.has(id)) {
          nextResult.hasBlob = true;
          if (nextResult.outputSize == null) nextResult.outputSize = nextResult.blob.size;
          delete nextResult.blob;
        }
        patch.result = nextResult;
        changed = true;
      }
      if (changed) patches.set(id, patch);
    }
    return patches;
  }

  function touchHydrated(id, { evict = true, activeId } = {}) {
    const idx = hydratedOrder.indexOf(id);
    if (idx >= 0) hydratedOrder.splice(idx, 1);
    hydratedOrder.push(id);
    if (!evict) return collectEvictionPatches(activeId);
    const patches = collectEvictionPatches(activeId);
    if (patches.size) patchItems(patches);
    return patches;
  }

  async function hydrateItem(id, { needInput = true, needOutput = true, createUrls = true } = {}) {
    if (disposed || id == null) return null;
    const existing = inflightHydrations.get(id);
    if (existing) {
      await existing;
      if (disposed) return null;
    }
    const item = findItem(id);
    if (!item) return null;

    const hasOutputMeta = Boolean(item.result && !item.result.skipped && (item.result.blob || item.result.hasBlob));
    const wantInput = needInput && !item.file;
    const wantOutput = needOutput && hasOutputMeta && !item.result.blob;

    if (!wantInput && !wantOutput) {
      const patch = {};
      let changed = false;
      if (createUrls && !item.url && item.file) {
        patch.url = URL.createObjectURL(item.file);
        changed = true;
      }
      if (createUrls && hasOutputMeta && item.result.blob && !item.result.url) {
        patch.result = { ...item.result, url: URL.createObjectURL(item.result.blob) };
        changed = true;
      }
      if (changed) patchItem(id, patch);
      if (createUrls) touchHydrated(id);
      return findItem(id) ?? null;
    }

    const gen = getItemGen(id);
    const run = (async () => {
      let fetched;
      try {
        fetched = await getWorkspaceBlobs(id, { input: wantInput, output: wantOutput });
      } catch {
        return null;
      }
      if (disposed || getItemGen(id) !== gen) return null;
      const live = findItem(id);
      if (!live) return null;

      const patch = {};
      let changed = false;
      const createdUrls = [];
      const file = live.file ?? fetched.file ?? null;
      if (!live.file && fetched.file) {
        patch.file = fetched.file;
        if (live.fileSize == null && fetched.file.size != null) patch.fileSize = fetched.file.size;
        if (!live.fileType && fetched.file.type) patch.fileType = fetched.file.type;
        changed = true;
      }
      if (createUrls && !live.url && file) {
        const u = URL.createObjectURL(file);
        createdUrls.push(u);
        patch.url = u;
        changed = true;
      }
      if (live.result && !live.result.skipped) {
        const blob = live.result.blob ?? (wantOutput ? fetched.outputBlob : null) ?? null;
        const needResBlob = !live.result.blob && blob != null;
        const needResUrl = createUrls && !live.result.url && blob != null;
        if (needResBlob || needResUrl) {
          const nextResult = { ...live.result };
          if (needResBlob) {
            nextResult.blob = blob;
            nextResult.hasBlob = true;
            if (nextResult.outputSize == null && blob.size != null) nextResult.outputSize = blob.size;
          }
          if (needResUrl) {
            const u = URL.createObjectURL(blob);
            createdUrls.push(u);
            nextResult.url = u;
          }
          patch.result = nextResult;
          changed = true;
        }
      }

      if (disposed || getItemGen(id) !== gen || !findItem(id)) {
        for (const u of createdUrls) URL.revokeObjectURL(u);
        return null;
      }
      if (changed) patchItem(id, patch);
      if (createUrls) touchHydrated(id);
      return findItem(id) ?? null;
    })();

    inflightHydrations.set(id, run);
    try {
      return await run;
    } finally {
      if (inflightHydrations.get(id) === run) inflightHydrations.delete(id);
    }
  }

  let cachedCreateThumbnailBlob = null;
  function pumpThumbQueue() {
    const cap = Math.max(1, Math.floor(Number(probeConcurrency) || DEFAULT_PROBE_CONCURRENCY));
    while (activeThumbWorkers < cap && thumbQueue.length > 0 && !disposed) {
      const id = thumbQueue.shift();
      activeThumbWorkers += 1;
      (async () => {
        const gen = getItemGen(id);
        try {
          const item = findItem(id);
          if (disposed || !item || item.thumbUrl || item.thumbFailed) return;
          const file = item.file ?? await getWorkspaceInput(id);
          if (disposed || getItemGen(id) !== gen || !findItem(id) || !file) return;
          if (!cachedCreateThumbnailBlob) {
            ({ createThumbnailBlob: cachedCreateThumbnailBlob } = await import('./runtime/image-io.js'));
          }
          const blob = await cachedCreateThumbnailBlob(file);
          const thumbUrl = URL.createObjectURL(blob);
          const live = findItem(id);
          if (disposed || getItemGen(id) !== gen || !live) {
            URL.revokeObjectURL(thumbUrl);
            return;
          }
          if (live.thumbUrl && live.thumbUrl !== thumbUrl) {
            URL.revokeObjectURL(live.thumbUrl);
          }
          enqueueProbePatch(id, { thumbUrl, thumbFailed: false }, { persist: false });
          wsEnqueue(() => {
            if (disposed || getItemGen(id) !== gen || !findItem(id)) return;
            return putWorkspaceThumb(id, blob);
          });
        } catch {
          if (!disposed && getItemGen(id) === gen && findItem(id)) {
            enqueueProbePatch(id, { thumbFailed: true }, { persist: false });
          }
        } finally {
          queuedOrActiveThumbs.delete(id);
          activeThumbWorkers -= 1;
          pumpThumbQueue();
        }
      })();
    }
  }

  function requestThumbnails(ids) {
    if (disposed) return;
    for (const id of ids ?? []) {
      if (queuedOrActiveThumbs.has(id)) continue;
      const item = findItem(id);
      if (!item || item.thumbUrl || item.thumbFailed) continue;
      queuedOrActiveThumbs.add(id);
      thumbQueue.push(id);
    }
    pumpThumbQueue();
  }

  async function restoreWorkspace() {
    let records;
    try {
      records = await loadWorkspaceBootData();
    } catch {
      return; // persistence unavailable: start with a fresh workspace
    }
    if (disposed || !records.length) return;
    const items = records.map(rec => {
      const { thumbBlob, ...meta } = rec;
      const status = (meta.status === 'processing' || meta.status === 'probing') ? 'queued' : meta.status;
      const thumbUrl = thumbBlob ? URL.createObjectURL(thumbBlob) : null;
      const result = meta.result
        ? {
          ...meta.result,
          hasBlob: meta.result.hasBlob ?? (status === 'done' && !meta.result.skipped),
        }
        : null;
      persistedInputs.add(meta.id);
      if (result?.hasBlob) persistedOutputs.add(meta.id);
      return {
        ...meta,
        file: null,
        fileSize: meta.fileSize ?? null,
        fileType: meta.fileType ?? '',
        relativePath: sanitizeRelativePath(meta.relativePath || ''),
        status,
        url: '',
        thumbUrl,
        thumbFailed: false,
        result,
      };
    });
    nextId = Math.max(1, ...records.map(r => Number(r.id) + 1));
    let targetActiveId = null;
    store.set(s => {
      targetActiveId = s.activeId ?? items[0]?.id ?? null;
      return {
        queue: [...items, ...s.queue],
        activeId: targetActiveId,
      };
    });
    if (targetActiveId != null) {
      await hydrateItem(targetActiveId, { needInput: true, needOutput: true, createUrls: true });
    }
    // Records persisted before their probe finished: re-probe now via targeted input reads.
    const unprobed = items.filter(i => !i.probe && i.status === 'queued');
    if (!unprobed.length) return;
    try {
      await runWithConcurrency(unprobed, probeConcurrency, async (item) => {
        const live = findItem(item.id);
        if (disposed || !live) return;
        try {
          const file = live.file ?? await getWorkspaceInput(item.id);
          if (disposed || !findItem(item.id) || !file) return;
          const probe = await runtime.probeImage(file);
          enqueueProbePatch(
            item.id,
            {
              probe,
              marker: probe.srMarker ?? null,
              status: 'queued',
              fileSize: file.size ?? live.fileSize ?? null,
              fileType: file.type || live.fileType || '',
            },
            { persist: true },
          );
        } catch (error) {
          // Transient boot failure: patch the UI but keep the record queued on disk.
          enqueueProbePatch(item.id, { status: 'failed', error: errorMessage(error) }, { persist: false });
        }
      });
    } finally {
      flushProbeBatch();
    }
  }

  function reconcileBackend() {
    const { caps, settings } = get();
    if (!caps) return;
    if (settings.backend === 'auto') return;
    const current = caps[settings.backend];
    // Unavailable backend (e.g. persisted WebNN on a machine without it): fall back.
    if (current?.available) return;
    const fallback = ['webgpu', 'wasm'].find(id => caps[id]?.available);
    if (fallback) setSettings({ backend: fallback });
  }

  function reconcileModel() {
    const { models, settings } = get();
    if (!models.length || models.some(m => m.name === settings.modelName)) return;
    const fastDefaults = ['Real-ESRGANv3-anime-x2', 'Real-ESRGANv3-general-x4', 'AnimeJaNai-v2-Compact-x2'];
    const pick = fastDefaults.map(n => models.find(m => m.name === n && m.installed)).find(Boolean)
      ?? models.find(m => m.installed && m.recommended)
      ?? models.find(m => m.installed)
      ?? fastDefaults.map(n => models.find(m => m.name === n)).find(Boolean)
      ?? models.find(m => m.recommended)
      ?? models[0];
    setSettings({ modelName: pick.name });
  }

  const isBootFailure = error => error instanceof WasmBootError || error?.name === 'WasmBootError';
  const bootErrorPatch = error => ({
    bootError: errorMessage(error),
    bootErrorDetail: typeof error?.detail === 'string' ? error.detail : '',
    bootRetrying: false,
  });

  const currentPowerPreference = () => {
    const s = get().settings;
    return normalizePowerPreference(s?.gpuPower ?? s?.webnnPower);
  };

  async function refreshCaps({
    silent = false,
    refresh = false,
    probeGpu = false,
    probeWebNn = false,
    powerPreference,
  } = {}) {
    if (!silent) store.set({ capsLoading: true });
    try {
      const caps = await runtime.getCapabilities({
        refresh,
        probeGpu,
        probeWebNn,
        powerPreference: normalizePowerPreference(powerPreference ?? currentPowerPreference()),
      });
      store.set(s => ({
        caps,
        capsLoading: false,
        ...(caps.wasm?.available && s.bootError ? { bootError: '', bootErrorDetail: '', bootRetrying: false } : {}),
      }));
      reconcileBackend();
    } catch (error) {
      store.set({ capsLoading: false, ...bootErrorPatch(error) });
    }
  }

  async function refreshModels({ remote = false } = {}) {
    store.set({ modelsLoading: true });
    try {
      const mirrorBaseUrl = get().mirrorBaseUrl || undefined;
      const result = await runtime.listModels({ refreshRemote: remote, mirrorBaseUrl });
      store.set({
        models: result.models,
        storageUsed: result.storageUsedBytes ?? 0,
        remoteError: result.remoteError ?? '',
        remoteErrorKind: result.remoteErrorKind ?? '',
        modelsLoading: false,
      });
      reconcileModel();
    } catch (error) {
      if (isBootFailure(error) || get().bootError) {
        const patch = bootErrorPatch(error);
        store.set(s => ({
          models: [],
          modelsLoading: false,
          remoteError: '',
          remoteErrorKind: '',
          bootError: s.bootError || patch.bootError,
          bootErrorDetail: s.bootErrorDetail || patch.bootErrorDetail,
        }));
      } else {
        store.set({ modelsLoading: false, remoteError: errorMessage(error), remoteErrorKind: 'remote' });
      }
    }
  }

  async function init() {
    try {
      await runtime.init();
      store.set({ bootError: '', bootErrorDetail: '', bootRetrying: false });
    } catch (error) {
      store.set(bootErrorPatch(error));
    }
    await restoreWorkspace();
    await Promise.all([refreshCaps(), refreshModels()]);
  }

  async function retryInit() {
    if (get().bootRetrying) return false;
    store.set({ bootRetrying: true });
    try {
      await runtime.init();
      store.set({ bootError: '', bootErrorDetail: '', bootRetrying: false });
      await Promise.all([refreshCaps({ refresh: true }), refreshModels()]);
      return true;
    } catch (error) {
      store.set(bootErrorPatch(error));
      await Promise.all([refreshCaps({ silent: true, refresh: true }), refreshModels()]);
      return false;
    }
  }

  // ── queue ────────────────────────────────────────────────────────────────
  async function addFiles(fileList, { fromDirectory = false } = {}) {
    const entries = [...(fileList ?? [])]
      .filter(entry => entry && !entry.isDirectory)
      .map(entry => {
        if (entry.file) {
          return {
            file: entry.file,
            relativePath: sanitizeRelativePath(entry.relativePath || entry.file.webkitRelativePath || ''),
          };
        }
        return {
          file: entry,
          relativePath: sanitizeRelativePath(entry.webkitRelativePath || ''),
        };
      })
      .filter(({ file }) => file && !file.isDirectory && !isIgnoredMetadataFile(file));

    const images = entries.filter(({ file }) => isImageFile(file));
    const models = entries.filter(({ file }) => !isImageFile(file) && isModelFile(file)).map(({ file }) => file);
    const ignored = entries.length - images.length - models.length;
    if (ignored > 0) toast(t('actions.ignoredFiles', { count: ignored }), 'warn');
    if (models.length) await importModels(models);
    if (!images.length) {
      if (fromDirectory && !models.length && ignored === 0) {
        toast(t('actions.emptyFolder'), 'info');
      }
      return;
    }

    const items = images.map(({ file, relativePath }, index) => ({
      id: nextId++,
      file,
      fileSize: file.size ?? null,
      fileType: file.type || '',
      name: file.name,
      relativePath,
      url: index === 0 ? URL.createObjectURL(file) : '',
      thumbUrl: null,
      thumbFailed: false,
      probe: null,
      marker: null,
      force: false,
      status: 'probing',
      error: '',
      result: null,
    }));
    store.set(s => ({ queue: [...s.queue, ...items], activeId: items[0].id }));
    touchHydrated(items[0].id);
    persistNewItems(items.map(item => item.id));

    try {
      await runWithConcurrency(items, probeConcurrency, async (item) => {
        try {
          const probe = await runtime.probeImage(item.file);
          enqueueProbePatch(item.id, { probe, marker: probe.srMarker ?? null, status: 'queued' }, { persist: true });
        } catch (error) {
          enqueueProbePatch(item.id, { status: 'failed', error: errorMessage(error) }, { persist: true });
        }
      });
    } finally {
      flushProbeBatch();
    }
  }

  function revoke(item) {
    if (item.url) URL.revokeObjectURL(item.url);
    if (item.thumbUrl) URL.revokeObjectURL(item.thumbUrl);
    if (item.result?.url) URL.revokeObjectURL(item.result.url);
  }

  function removeItem(id) {
    const item = findItem(id);
    if (!item) return;
    if (item.status === 'processing') cancelRun();
    bumpItemGen(id);
    removeFromHydrated(id);
    const thumbIdx = thumbQueue.indexOf(id);
    if (thumbIdx >= 0) thumbQueue.splice(thumbIdx, 1);
    queuedOrActiveThumbs.delete(id);
    discardPendingPatch(id);
    revoke(item);
    forgetItems([id]);
    let nextActiveId = null;
    store.set(s => {
      const queue = s.queue.filter(i => i.id !== id);
      const activeId = s.activeId === id ? (queue[0]?.id ?? null) : s.activeId;
      nextActiveId = activeId;
      return { queue, activeId };
    });
    if (nextActiveId != null) {
      void hydrateItem(nextActiveId, { needInput: true, needOutput: true, createUrls: true });
    }
  }

  function clearQueue() {
    if (get().running) cancelRun();
    cancelProbeFlush();
    discardAllPendingPatches();
    for (const item of get().queue) {
      bumpItemGen(item.id);
      revoke(item);
    }
    hydratedOrder.length = 0;
    thumbQueue.length = 0;
    queuedOrActiveThumbs.clear();
    persistedInputs.clear();
    persistedOutputs.clear();
    wsEnqueue(() => clearWorkspaceItems());
    store.set({ queue: [], activeId: null, progress: null });
  }

  function selectItem(id) {
    store.set({ activeId: id });
    if (id != null) {
      void hydrateItem(id, { needInput: true, needOutput: true, createUrls: true });
    }
  }

  function setItemForce(id, force) {
    const item = findItem(id);
    if (!item) return;
    patchItem(id, { force, ...(force && item.status === 'skipped' ? { status: 'queued', result: null } : {}) });
    persistItemMeta(id);
  }

  // ── processing ───────────────────────────────────────────────────────────
  function pushProgress(p) {
    pendingProgress = p;
    if (progressFrame) return;
    progressFrame = requestAnimationFrame(() => {
      progressFrame = 0;
      store.set(s => ({ progress: { ...s.progress, ...pendingProgress } }));
    });
  }

  function buildOptions(item, signal) {
    const s = get().settings;
    const powerPreference = normalizePowerPreference(s.gpuPower ?? s.webnnPower);
    const options = {
      modelName: s.modelName,
      backend: s.backend,
      powerPreference,
      webnnDevice: s.webnnDevice,
      webnnPower: powerPreference,
      tileOverlap: s.tileOverlap,
      preferFp16: s.preferFp16,
      outputFormat: s.outputFormat,
      quality: s.quality,
      jpegSubsampling: s.jpegSubsampling,
      pngLevel: s.pngLevel,
      webpLossless: s.webpLossless,
      filenameTemplate: s.filenameTemplate,
      force: s.force || item.force,
      signal,
    };
    if (s.outputSizeMode === 'scale' && s.outputScale > 0) {
      options.outputScale = Number(s.outputScale);
    } else if (s.outputSizeMode === 'custom') {
      if (s.outputWidth > 0) options.outputWidth = Math.floor(Number(s.outputWidth));
      if (s.outputHeight > 0) options.outputHeight = Math.floor(Number(s.outputHeight));
    }
    if (s.tileSize !== 'auto') options.tileSize = Number(s.tileSize);
    if (s.wasmThreads !== 'auto') options.wasmThreads = Number(s.wasmThreads);
    return options;
  }

  async function ensureModel() {
    const { settings } = get();
    const model = findModel(settings.modelName);
    if (!model) { toast(t('actions.noModelSelected'), 'warn'); return false; }
    if (model.installed) return true;
    return downloadModel(model.name);
  }

  async function processItems(items) {
    const controller = new AbortController();
    runAbort = controller;
    store.set({ running: true, progress: null });
    let done = 0;
    let skipped = 0;
    let failed = 0;
    let notifiedFallback = false;
    const started = performance.now();
    try {
      for (const [index, item] of items.entries()) {
        if (controller.signal.aborted) break;
        const live = findItem(item.id);
        if (!live) continue;
        const alreadyPersistedQueued = live.status === 'queued' && !live.error && !live.result;
        if (live.result?.url) URL.revokeObjectURL(live.result.url);
        bumpItemGen(item.id);
        persistedOutputs.delete(item.id);
        const startUrl = live.url || (live.file ? URL.createObjectURL(live.file) : '');
        const startEvictions = live.file ? touchHydrated(item.id, { evict: false, activeId: item.id }) : new Map();
        store.set(s => ({
          queue: s.queue.map(q => {
            if (q.id === item.id) {
              return { ...q, url: startUrl, status: 'processing', error: '', result: null };
            }
            const evictPatch = startEvictions.get(q.id);
            return evictPatch ? { ...q, ...evictPatch } : q;
          }),
          activeId: item.id,
          progress: {
            itemId: item.id, phase: 'decode', completedTiles: 0, totalTiles: 0, percentage: 0,
            queueIndex: index, queueTotal: items.length,
          },
        }));
        if (!alreadyPersistedQueued) {
          persistItemOutput(item.id, null);
        }
        try {
          const hydrated = live.file
            ? findItem(item.id)
            : await hydrateItem(item.id, { needInput: true, needOutput: false, createUrls: true });
          if (controller.signal.aborted) {
            if (findItem(item.id)) {
              patchItem(item.id, { status: 'queued', error: '' });
              persistItemMeta(item.id);
            }
            break;
          }
          if (!hydrated?.file) {
            if (findItem(item.id)) {
              failed++;
              patchItem(item.id, { status: 'failed', error: t('common.unknownError') });
              persistItemMeta(item.id);
            }
            continue;
          }
          const res = await runtime.processImage(hydrated.file, {
            ...buildOptions(hydrated, controller.signal),
            batchSizeHint: items.length,
            onProgress: p => pushProgress({ ...p, itemId: item.id, queueIndex: index, queueTotal: items.length }),
            onFallback: ({ from, to }) => {
              if (to === 'wasm' && !notifiedFallback) {
                notifiedFallback = true;
                const fromLabel = getBackends()[from]?.label ?? from;
                toast(t('actions.fallbackToWasm', { from: fromLabel }), 'warn');
              }
            },
          });
          if (!findItem(item.id)) continue;
          if (res.skipped) {
            skipped++;
            patchItem(item.id, { status: 'skipped', result: { ...res }, marker: res.existingMarker ?? hydrated.marker });
            persistItemMeta(item.id);
          } else {
            done++;
            const blob = res.blob ?? new Blob([res.bytes], { type: res.mimeType });
            const doneEvictions = touchHydrated(item.id, { evict: false, activeId: item.id });
            doneEvictions.set(item.id, {
              status: 'done',
              result: {
                ...res,
                blob,
                hasBlob: true,
                outputSize: blob.size ?? res.bytes?.byteLength ?? null,
                url: URL.createObjectURL(blob),
              },
            });
            patchItems(doneEvictions);
            persistItemOutput(item.id, blob);
          }
        } catch (error) {
          if (isAbort(error) || controller.signal.aborted) {
            patchItem(item.id, { status: 'queued', error: '' });
            persistItemMeta(item.id);
            break;
          }
          failed++;
          patchItem(item.id, { status: 'failed', error: formatOutputSizingError(error) });
          persistItemMeta(item.id);
        }
      }
    } finally {
      cancelAnimationFrame(progressFrame);
      progressFrame = 0;
      runAbort = null;
      store.set({ running: false, progress: null });
    }
    if (controller.signal.aborted) { toast(t('common.cancelled'), 'info'); return; }
    const seconds = formatNumber((performance.now() - started) / 1000, {
      minimumFractionDigits: 1,
      maximumFractionDigits: 1,
    });
    const parts = [t('actions.batchDone', { count: done })];
    if (skipped) parts.push(t('actions.batchSkipped', { count: skipped }));
    if (failed) parts.push(t('actions.batchFailed', { count: failed }));
    toast(t('actions.batchSummary', { parts: parts.join(' · '), seconds }), failed ? 'warn' : 'success');
  }

  function ensureBackend() {
    const { caps, settings } = get();
    if (settings.backend === 'auto') {
      if (!hasAnyBackend(caps)) {
        toast(t('actions.noBackendAvailable'), 'error');
        return false;
      }
      return true;
    }
    const backend = caps?.[settings.backend];
    if (!backend?.available) {
      const label = getBackends()[settings.backend]?.label ?? settings.backend;
      toast(t('actions.backendUnavailable', { label }), 'error');
      return false;
    }
    return true;
  }

  function ensureOutputSizing(targets) {
    const { settings } = get();
    const model = findModel(settings.modelName);
    const err = findOutputSizingError(targets, settings, model?.scale || 2);
    if (!err) return true;
    toast(formatOutputSizingError(err), 'error');
    return false;
  }

  async function startProcessing() {
    const { queue, running } = get();
    if (running || !queue.length) return;
    if (!ensureBackend()) return;
    const initialReady = queue.filter(i => i.status !== 'probing');
    const initialPending = initialReady.filter(i => i.status !== 'done');
    const initialTargets = initialPending.length ? initialPending : initialReady;
    if (!ensureOutputSizing(initialTargets)) return;
    if (!(await ensureModel())) return;
    const ready = get().queue.filter(i => i.status !== 'probing');
    let targets = ready.filter(i => i.status !== 'done');
    if (!targets.length) targets = ready; // everything is done: re-run with current settings
    if (!targets.length) return;
    if (!ensureOutputSizing(targets)) return;
    await processItems(targets);
  }

  async function retryItem(id) {
    if (get().running) return;
    const item = findItem(id);
    if (!item || item.status !== 'failed') return;
    if (!ensureBackend()) return;
    if (!ensureOutputSizing([item])) return;
    if (!(await ensureModel())) return;
    const live = findItem(id);
    if (!live || live.status !== 'failed' || get().running) return;
    if (!ensureOutputSizing([live])) return;
    await processItems([live]);
  }

  async function retryOnWasm(id = get().activeId) {
    const { running, caps } = get();
    if (running) return;
    if (!caps?.wasm?.available) {
      const label = getBackends().wasm?.label ?? 'WASM';
      toast(t('actions.backendUnavailable', { label }), 'error');
      return;
    }
    setSettings({ backend: 'wasm' });
    if (!(await ensureModel())) return;
    const item = id != null ? findItem(id) : null;
    if (item && item.status !== 'probing') {
      await processItems([item]);
      return;
    }
    const failed = get().queue.filter(i => i.status === 'failed');
    if (failed.length) await processItems(failed);
  }

  function cancelRun() {
    runAbort?.abort();
  }

  // ── models ───────────────────────────────────────────────────────────────
  function cancelDownloadFrame(entry) {
    if (!entry.frame) return;
    if (typeof globalThis.cancelAnimationFrame === 'function') {
      globalThis.cancelAnimationFrame(entry.frame);
    }
    entry.frame = 0;
  }

  function cancelDownloadProgress(name) {
    const entry = downloadProgress.get(name);
    if (!entry) return;
    cancelDownloadFrame(entry);
    entry.pending = null;
    entry.cancelled = true;
    downloadProgress.delete(name);
  }

  async function downloadModel(name) {
    if (downloadAborts.has(name)) return false;
    const controller = new AbortController();
    downloadAborts.set(name, controller);
    const total = findModel(name)?.sizeBytes ?? 0;
    const setDownload = value => store.set(s => ({ downloads: { ...s.downloads, [name]: value } }));
    const progressEntry = { frame: 0, pending: null, phase: 'download', cancelled: false };
    downloadProgress.set(name, progressEntry);
    setDownload({ loaded: 0, total, phase: 'download' });
    const pushDownloadProgress = (p) => {
      if (progressEntry.cancelled || downloadProgress.get(name) !== progressEntry) return;
      const next = { loaded: p.loaded, total: p.total || total, phase: p.phase };
      const raf = typeof globalThis.requestAnimationFrame === 'function' ? globalThis.requestAnimationFrame : null;
      if (next.phase !== progressEntry.phase || !raf) {
        cancelDownloadFrame(progressEntry);
        progressEntry.pending = null;
        progressEntry.phase = next.phase;
        setDownload(next);
        return;
      }
      progressEntry.pending = next;
      if (progressEntry.frame) return;
      progressEntry.frame = raf(() => {
        progressEntry.frame = 0;
        if (progressEntry.cancelled || downloadProgress.get(name) !== progressEntry || !progressEntry.pending) return;
        const payload = progressEntry.pending;
        progressEntry.pending = null;
        progressEntry.phase = payload.phase;
        setDownload(payload);
      });
    };
    try {
      await runtime.downloadModel(name, {
        mirrorBaseUrl: get().mirrorBaseUrl || undefined,
        signal: controller.signal,
        onProgress: pushDownloadProgress,
      });
      cancelDownloadProgress(name);
      store.set(s => {
        const downloads = { ...s.downloads };
        delete downloads[name];
        return { downloads };
      });
      await refreshModels();
      return true;
    } catch (error) {
      cancelDownloadProgress(name);
      if (isAbort(error)) {
        store.set(s => {
          const downloads = { ...s.downloads };
          delete downloads[name];
          return { downloads };
        });
      } else {
        setDownload({ error: errorMessage(error) });
        toast(t('actions.downloadFailed', { error: errorMessage(error) }), 'error');
      }
      return false;
    } finally {
      cancelDownloadProgress(name);
      downloadAborts.delete(name);
    }
  }

  function cancelDownload(name) {
    cancelDownloadProgress(name);
    downloadAborts.get(name)?.abort();
  }

  function dismissDownloadError(name) {
    store.set(s => {
      const downloads = { ...s.downloads };
      delete downloads[name];
      return { downloads };
    });
  }

  async function deleteModel(name) {
    try {
      await runtime.deleteModel(name);
      await refreshModels();
    } catch (error) { toast(t('actions.deleteFailed', { error: errorMessage(error) }), 'error'); }
  }

  async function clearCache() {
    try {
      await runtime.clearModelCache();
      await refreshModels();
      toast(t('actions.cacheCleared'), 'info');
    } catch (error) { toast(t('actions.clearFailed', { error: errorMessage(error) }), 'error'); }
  }

  async function importModels(files) {
    const list = [...files].filter(isModelFile);
    if (!list.length) { toast(t('actions.needModelFiles'), 'warn'); return; }
    try {
      const items = await runtime.importModelFiles(list);
      await refreshModels();
      toast(t('actions.importedModels', { count: items.length }), 'success');
      if (items[0]) setSettings({ modelName: items[0].name });
    } catch (error) { toast(t('actions.importFailed', { error: errorMessage(error) }), 'error'); }
  }

  function selectModel(name) {
    setSettings({ modelName: name });
    // Auto-download: selecting an uninstalled model starts fetching it right
    // away instead of requiring a separate download click.
    const model = findModel(name);
    if (model && !model.installed) downloadModel(name);
  }

  function setMirror(value) {
    store.set({ mirrorBaseUrl: value.trim() });
  }

  // ── exports ──────────────────────────────────────────────────────────────
  const hasExportableOutput = item => Boolean(
    item?.result && !item.result.skipped && (item.result.blob || item.result.hasBlob),
  );

  async function resolveOutputBlob(item) {
    if (item?.result?.blob) return item.result.blob;
    if (!hasExportableOutput(item)) return null;
    try {
      return await getWorkspaceOutput(item.id);
    } catch {
      return null;
    }
  }

  async function downloadItem(id) {
    const item = findItem(id);
    if (!hasExportableOutput(item)) return;
    const blob = item.result.blob ?? await resolveOutputBlob(item);
    if (!blob || disposed || !findItem(id)) return;
    downloadBlob(blob, item.result.filename || `${stripExt(item.name)}-upix.png`);
    // Saved: the persisted record is dropped, so a refresh destroys this image.
    forgetItems([id]);
  }

  async function copyItem(id) {
    const item = findItem(id);
    if (!hasExportableOutput(item)) return false;
    if (!canCopyImageToClipboard()) {
      toast(t('actions.copyUnsupported'), 'warn');
      return false;
    }
    try {
      const blob = item.result.blob ?? await resolveOutputBlob(item);
      if (!blob || disposed || !findItem(id)) return false;
      const pngBlob = await blobToPng(blob);
      await navigator.clipboard.write([new globalThis.ClipboardItem({ 'image/png': pngBlob })]);
      // Keep the persisted IndexedDB record intact: copying does not save to disk.
      toast(t('actions.copiedImage'), 'success');
      return true;
    } catch (error) {
      toast(t('actions.copyFailed', { error: errorMessage(error) }), 'error');
      return false;
    }
  }

  async function downloadZip() {
    if (folderExportActive) return;
    const done = get().queue.filter(i => i.status === 'done' && hasExportableOutput(i));
    if (!done.length) return;
    const used = new Set();
    const entries = [];
    const exportedIds = [];
    for (const item of done) {
      const blob = await resolveOutputBlob(item);
      if (!blob) continue;
      const leafName = item.result.filename || `${stripExt(item.name)}-upix.png`;
      const baseName = buildZipEntryName(item.relativePath, leafName);
      const name = dedupeArchivePath(baseName, used, '-');
      entries.push({ name, bytes: blob });
      exportedIds.push(item.id);
    }
    if (!entries.length) return;
    try {
      const zip = await runtime.buildZipArchive(entries);
      downloadBlob(zip, formatBatchZipFilename());
      forgetItems(exportedIds);
    } catch (error) { toast(t('actions.zipFailed', { error: errorMessage(error) }), 'error'); }
  }

  async function saveToFolder() {
    if (folderExportActive || !canSaveToFolder()) return false;
    const done = get().queue.filter(i => i.status === 'done' && hasExportableOutput(i));
    if (!done.length) return false;

    folderExportActive = true;
    let dirHandle;
    try {
      dirHandle = await globalThis.window.showDirectoryPicker({ mode: 'readwrite' });
    } catch (error) {
      folderExportActive = false;
      if (isAbort(error)) return false;
      toast(t('actions.folderExportFailed', { error: errorMessage(error) }), 'error');
      return false;
    }

    const policy = get().settings?.fileConflictPolicy || 'rename';
    const needsSnapshot = policy === 'rename' || policy === 'skip';
    const dirHandleCache = new Map([['', dirHandle]]);
    const snapshotByDir = new Map();
    const reservedByDir = new Map();
    const touchedDirs = new Set();
    const writtenIds = [];
    let written = 0;
    let renamed = 0;
    let skipped = 0;
    let failed = 0;
    let firstError = '';
    let fatalError = null;
    let completed = 0;
    let lastReported = 1;

    const advanceProgress = () => {
      completed += 1;
      if (completed > lastReported) {
        lastReported = completed;
        store.set({ folderExport: { active: true, current: completed, total: done.length } });
      }
    };

    try {
      store.set({ folderExport: { active: true, current: 1, total: done.length } });

      // Phase 1: pre-resolve target directories, snapshots, and filenames in queue order.
      const writeTasks = [];
      for (const [index, item] of done.entries()) {
        const rawName = item.result.filename || `${stripExt(item.name)}-upix.png`;
        const baseName = sanitizeFilename(rawName, 'image.png');
        const relDir = getRelativeDir(item.relativePath);
        try {
          const targetDirHandle = await resolveSubdirHandle(dirHandle, relDir, dirHandleCache);
          let existingEntries = null;
          if (needsSnapshot) {
            if (!snapshotByDir.has(relDir)) {
              snapshotByDir.set(relDir, await snapshotDirEntries(targetDirHandle));
            }
            existingEntries = snapshotByDir.get(relDir);
          }
          let reserved = reservedByDir.get(relDir);
          if (!reserved) {
            reserved = new Set();
            reservedByDir.set(relDir, reserved);
          }
          const resolved = await resolveFolderFilename(
            targetDirHandle,
            rawName,
            policy,
            reserved,
            existingEntries,
          );
          if (resolved.action === 'skip') {
            skipped += 1;
            advanceProgress();
            continue;
          }
          writeTasks.push({
            item,
            targetDirHandle,
            relDir,
            filename: resolved.filename,
            wasRenamed: policy === 'rename' && resolved.filename !== baseName,
          });
        } catch (error) {
          failed += 1;
          if (!firstError) firstError = errorMessage(error);
          if (isFatalFolderExportError(error)) {
            fatalError = error;
            failed += (done.length - index - 1) + writeTasks.length;
            writeTasks.length = 0;
            break;
          }
        }
      }

      // Phase 2: write resolved files concurrently with bounded worker pool.
      if (!fatalError && writeTasks.length > 0) {
        const concurrency = Math.max(
          1,
          Math.min(writeTasks.length, Math.floor(Number(folderExportConcurrency) || DEFAULT_FOLDER_EXPORT_CONCURRENCY)),
        );
        const pathLocks = new Map();
        let nextIndex = 0;

        const writeOneTask = async (task) => {
          if (fatalError) {
            failed += 1;
            return;
          }
          try {
            const blob = await resolveOutputBlob(task.item);
            if (!blob) throw new Error(t('common.unknownError'));
            if (fatalError) {
              failed += 1;
              return;
            }
            const fileHandle = await task.targetDirHandle.getFileHandle(task.filename, { create: true });
            if (fatalError) {
              failed += 1;
              return;
            }
            const writable = await fileHandle.createWritable();
            if (fatalError) {
              await writable.abort?.().catch(() => {});
              failed += 1;
              return;
            }
            try {
              await writable.write(blob);
              if (fatalError) {
                await writable.abort?.().catch(() => {});
                failed += 1;
                return;
              }
              await writable.close();
            } catch (writeError) {
              if (!firstError) firstError = errorMessage(writeError);
              if (isFatalFolderExportError(writeError) && !fatalError) {
                fatalError = writeError;
              }
              await writable.abort?.().catch(() => {});
              throw writeError;
            }
            written += 1;
            writtenIds.push(task.item.id);
            touchedDirs.add(task.relDir);
            if (task.wasRenamed) {
              renamed += 1;
            }
            advanceProgress();
          } catch (error) {
            failed += 1;
            if (!firstError) firstError = errorMessage(error);
            if (isFatalFolderExportError(error) && !fatalError) {
              fatalError = error;
            }
          }
        };

        const workers = Array.from({ length: concurrency }, async () => {
          while (!fatalError && nextIndex < writeTasks.length) {
            const task = writeTasks[nextIndex];
            nextIndex += 1;
            const pathKey = task.relDir ? `${task.relDir}/${task.filename}` : task.filename;
            const prevLock = pathLocks.get(pathKey);
            const run = prevLock ? prevLock.then(() => writeOneTask(task)) : writeOneTask(task);
            pathLocks.set(pathKey, run);
            try {
              await run;
            } finally {
              if (pathLocks.get(pathKey) === run) pathLocks.delete(pathKey);
            }
          }
        });
        await Promise.all(workers);

        if (nextIndex < writeTasks.length) {
          failed += writeTasks.length - nextIndex;
        }
      }
    } finally {
      if (writtenIds.length) {
        forgetItems(writtenIds);
      }
      folderExportActive = false;
      store.set({ folderExport: null });
    }

    if (failed > 0 && written === 0) {
      toast(t('actions.folderExportFailed', { error: firstError || t('common.unknownError') }), 'error');
      return false;
    }
    if (failed > 0) {
      toast(t('actions.folderExportPartial', {
        written,
        failed,
        error: firstError || t('common.unknownError'),
      }), 'warn');
      return false;
    }
    if (skipped > 0 && written === 0) {
      toast(t('actions.folderExportAllSkipped', { skipped }), 'info');
      return true;
    }
    const folderCount = touchedDirs.size;
    if (folderCount > 1 || renamed > 0) {
      const foldersPart = folderCount > 1 ? t('actions.folderExportFoldersPart', { folders: folderCount }) : '';
      const renamedPart = renamed > 0 ? t('actions.folderExportRenamedPart', { renamed }) : '';
      const skippedPart = skipped > 0 ? t('actions.folderExportSkippedPart', { skipped }) : '';
      toast(t('actions.folderExportSavedDetail', {
        written,
        foldersPart,
        renamedPart,
        skippedPart,
      }), 'success');
      return true;
    }
    if (skipped > 0) {
      toast(t('actions.folderExportSavedSkipped', { written, skipped }), 'success');
      return true;
    }
    toast(t('actions.folderExportSaved', { count: written }), 'success');
    return true;
  }

  async function loadSample(demoId) {
    const demo = getDemoSample(demoId);
    if (demo.recommendedModel && findModel(demo.recommendedModel)) {
      selectModel(demo.recommendedModel);
    }
    const file = await loadSampleFile(demo.id);
    return addFiles([file]);
  }

  // ── lab ──────────────────────────────────────────────────────────────────
  async function probeWebNn(device) {
    const setProbe = value => store.set(s => ({ lab: { ...s.lab, webnn: { ...s.lab.webnn, [device]: value } } }));
    setProbe({ status: 'probing' });
    try {
      const res = await runtime.probeWebNnDevice(device, currentPowerPreference());
      setProbe({ status: res.available ? 'ok' : 'fail', reason: res.reason });
    } catch (error) {
      setProbe({ status: 'fail', reason: errorMessage(error) });
    }
  }

  const probeAllWebNn = () => Promise.all(['gpu', 'npu', 'cpu'].map(probeWebNn));

  async function runBenchmark(tileSize) {
    const { caps, settings, lab } = get();
    if (lab.bench?.running || !caps) return;
    const defs = benchRows(caps, lab);
    const runnable = r => r.available || r.probing;
    const rows = Object.fromEntries(defs.map(r => [
      r.id,
      runnable(r) ? { status: 'pending' } : { status: 'off', reason: r.reason },
    ]));
    const setBench = patch => store.set(s => ({ lab: { ...s.lab, bench: { ...s.lab.bench, ...patch } } }));
    store.set(s => ({ lab: { ...s.lab, bench: { running: true, tileSize, rows } } }));
    for (const def of defs.filter(runnable)) {
      const setRow = row => setBench({ rows: { ...get().lab.bench.rows, [def.id]: row } });
      setRow({ status: 'running' });
      try {
        const isNn = def.id.startsWith('webnn:');
        const powerPreference = currentPowerPreference();
        const res = await runtime.benchmark({
          backend: isNn ? 'webnn' : def.id,
          webnnDevice: isNn ? def.id.slice('webnn:'.length) : settings.webnnDevice,
          modelName: settings.modelName || undefined,
          tileSize,
          powerPreference,
          webnnPower: powerPreference,
          preferFp16: settings.preferFp16,
          wasmThreads: settings.wasmThreads === 'auto' ? 0 : Number(settings.wasmThreads),
        });
        setRow({ status: 'done', ...res });
      } catch (error) {
        setRow({ status: 'error', reason: errorMessage(error) });
      }
    }
    setBench({ running: false });
  }

  function handleVisibilityChange(hidden) {
    runtime.handleVisibilityChange(hidden);
  }

  function dispose() {
    disposed = true;
    runAbort?.abort();
    cancelProbeFlush();
    discardAllPendingPatches();
    hydratedOrder.length = 0;
    thumbQueue.length = 0;
    queuedOrActiveThumbs.clear();
    inflightHydrations.clear();
    if (progressFrame && typeof globalThis.cancelAnimationFrame === 'function') {
      globalThis.cancelAnimationFrame(progressFrame);
    }
    progressFrame = 0;
    for (const name of [...downloadProgress.keys()]) cancelDownloadProgress(name);
    downloadAborts.forEach(c => c.abort());
    get().queue.forEach(revoke);
    runtime.dispose();
  }

  return {
    init, retryInit, refreshCaps, refreshModels, setSettings, addFiles, removeItem, clearQueue, selectItem, setItemForce,
    requestThumbnails, startProcessing, retryItem, retryOnWasm, cancelRun, downloadModel, cancelDownload, dismissDownloadError,
    deleteModel, clearCache, importModels, selectModel, setMirror, downloadItem, copyItem, downloadZip, saveToFolder,
    loadSample, probeWebNn, probeAllWebNn, runBenchmark, handleVisibilityChange, dispose,
  };
}
