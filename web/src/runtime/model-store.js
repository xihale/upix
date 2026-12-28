// IndexedDB model store + GitHub Release `manifest.json` client + local `.param`/`.bin`/`.zip` importer.
// Verifies SHA-256 digests (`crypto.subtle` with WASM `upix_sha256_hex` fallback for LAN HTTP contexts).

import { t } from '../i18n/index.js';

const DB_NAME = 'upix-models-v1';
const DB_VERSION = 2;
const LEGACY_STORE_MODELS = 'models';
const STORE_MODELS_META = 'models_meta';
const STORE_MODELS_BLOBS = 'models_blobs';
const STORE_META = 'meta';

const HF_MIRROR_BASE = 'https://hf-mirror.com/xihale/upix-models/resolve/main';
const HF_RELEASE_BASE = 'https://huggingface.co/xihale/upix-models/resolve/main';

function isMainlandChinaLocale() {
  try {
    const tz = Intl.DateTimeFormat().resolvedOptions().timeZone || '';
    if (tz === 'Asia/Shanghai' || tz === 'Asia/Chongqing' || tz === 'Asia/Harbin' || tz === 'Asia/Urumqi') {
      return true;
    }
  } catch { /* ignore */ }
  try {
    const langs = navigator.languages?.length ? navigator.languages : [navigator.language];
    return langs.some((l) => typeof l === 'string' && /^zh(?:-(?:cn|hans|hans-cn))?$/i.test(l));
  } catch {
    return false;
  }
}

function getDefaultModelSource() {
  return isMainlandChinaLocale() ? 'hf-mirror' : 'hf';
}

export function resolveWebModelSource(pref) {
  const v = (pref || '').trim().toLowerCase();
  if (v === 'hf-mirror' || v === HF_MIRROR_BASE.toLowerCase()) return 'hf-mirror';
  if (v === 'hf' || v === 'huggingface' || v === HF_RELEASE_BASE.toLowerCase()) return 'hf';
  // GitHub Release lacks CORS headers on S3 redirects and is locked on Web.
  return getDefaultModelSource();
}

function getSourceBaseUrl(sourceId) {
  return resolveWebModelSource(sourceId) === 'hf-mirror' ? HF_MIRROR_BASE : HF_RELEASE_BASE;
}

function openDb() {
  return new Promise((resolve, reject) => {
    if (typeof indexedDB === 'undefined') {
      reject(new Error(t('runtime.idbUnsupported')));
      return;
    }
    const req = indexedDB.open(DB_NAME, DB_VERSION);
    req.onupgradeneeded = () => {
      const db = req.result;
      const tx = req.transaction;
      if (!db.objectStoreNames.contains(STORE_META)) {
        db.createObjectStore(STORE_META, { keyPath: 'key' });
      }
      const metaStore = db.objectStoreNames.contains(STORE_MODELS_META)
        ? tx.objectStore(STORE_MODELS_META)
        : db.createObjectStore(STORE_MODELS_META, { keyPath: 'name' });
      const blobStore = db.objectStoreNames.contains(STORE_MODELS_BLOBS)
        ? tx.objectStore(STORE_MODELS_BLOBS)
        : db.createObjectStore(STORE_MODELS_BLOBS, { keyPath: 'name' });

      if (db.objectStoreNames.contains(LEGACY_STORE_MODELS)) {
        const cursorReq = tx.objectStore(LEGACY_STORE_MODELS).openCursor();
        cursorReq.onsuccess = () => {
          const cursor = cursorReq.result;
          if (!cursor) {
            db.deleteObjectStore(LEGACY_STORE_MODELS);
            return;
          }
          const rec = cursor.value;
          if (rec && rec.name) {
            const sizeBytes = rec.sizeBytes
              ?? (rec.binBytes ? rec.binBytes.byteLength : 0) + (rec.paramText ? rec.paramText.length : 0);
            metaStore.put({
              name: rec.name,
              shortName: rec.shortName,
              family: rec.family,
              scale: rec.scale,
              scene: rec.scene,
              recommended: Boolean(rec.recommended),
              sizeBytes,
              sha256: rec.sha256 || '',
              source: rec.source,
              installedAt: rec.installedAt,
            });
            blobStore.put({
              name: rec.name,
              paramText: rec.paramText,
              binBytes: rec.binBytes,
            });
          }
          cursor.continue();
        };
      }
    };
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error || new Error(t('runtime.idbOpenFailed')));
  });
}

function idbGet(db, storeName, key) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeName, 'readonly');
    const req = tx.objectStore(storeName).get(key);
    req.onsuccess = () => resolve(req.result || null);
    req.onerror = () => reject(req.error);
  });
}

// Visit each stored record once via a cursor.
function idbVisitAll(db, storeName, visit) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeName, 'readonly');
    const req = tx.objectStore(storeName).openCursor();
    req.onsuccess = () => {
      const cursor = req.result;
      if (cursor) {
        visit(cursor.value);
        cursor.continue();
      }
    };
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });
}

function idbPut(db, storeName, value) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeName, 'readwrite');
    tx.objectStore(storeName).put(value);
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });
}

function idbRunReadWrite(db, storeNames, fn) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeNames, 'readwrite');
    let settled = false;
    const fail = (err) => {
      if (settled) return;
      settled = true;
      reject(err || new Error('IndexedDB transaction failed'));
    };
    tx.oncomplete = () => {
      if (settled) return;
      settled = true;
      resolve();
    };
    tx.onerror = () => fail(tx.error);
    tx.onabort = () => fail(tx.error || new Error('IndexedDB transaction aborted'));
    try {
      fn(tx);
    } catch (err) {
      try {
        tx.abort();
      } catch { /* ignore */ }
      fail(err);
    }
  });
}

async function computeSha256Hex(bytes, wasmBridge) {
  if (typeof crypto !== 'undefined' && crypto.subtle && typeof crypto.subtle.digest === 'function') {
    const buf = bytes.byteOffset === 0 && bytes.byteLength === bytes.buffer.byteLength
      ? bytes.buffer
      : bytes.slice().buffer;
    const digest = await crypto.subtle.digest('SHA-256', buf);
    const arr = new Uint8Array(digest);
    let hex = '';
    for (let i = 0; i < arr.length; i += 1) {
      hex += arr[i].toString(16).padStart(2, '0');
    }
    return hex;
  }
  return wasmBridge.sha256Hex(bytes);
}

function buildCandidateUrls(filename, mirrorPref) {
  const candidates = [];
  const trimmed = (mirrorPref || '').trim().replace(/\/+$/, '');
  const primaryId = resolveWebModelSource(trimmed);
  // Allow optional non-GitHub custom base URL for legacy/power users, otherwise use chosen route.
  if (/^https?:\/\//i.test(trimmed) && !/github\.com|hf-mirror\.com|huggingface\.co/i.test(trimmed)) {
    candidates.push(`${trimmed}/${filename}`);
  }
  if (import.meta.env?.DEV && !trimmed) {
    candidates.push(`/api/upix-models/${filename}`);
  }
  if (primaryId === 'hf-mirror') {
    candidates.push(`${HF_MIRROR_BASE}/${filename}`);
    candidates.push(`${HF_RELEASE_BASE}/${filename}`);
  } else {
    candidates.push(`${HF_RELEASE_BASE}/${filename}`);
  }
  return [...new Set(candidates)];
}

async function fetchStreamWithProgress(url, { signal, onProgress, expectedTotal = 0 } = {}) {
  const resp = await fetch(url, { signal, credentials: 'omit' });
  if (!resp.ok) {
    const friendly = resp.status === 404 ? t('runtime.http404')
      : resp.status === 403 ? t('runtime.http403')
        : resp.status >= 500 ? t('runtime.http5xx')
          : t('runtime.httpError', { status: resp.status });
    throw new Error(friendly);
  }
  const contentType = resp.headers.get('content-type') || '';
  if (contentType.includes('text/html')) {
    throw new Error(t('runtime.invalidHtmlPayload'));
  }
  const totalHeader = Number(resp.headers.get('content-length') || 0);
  const total = totalHeader > 0 ? totalHeader : expectedTotal;

  if (!resp.body || typeof resp.body.getReader !== 'function') {
    const ab = await resp.arrayBuffer();
    const out = new Uint8Array(ab);
    if (onProgress) onProgress({ loaded: out.byteLength, total: out.byteLength, phase: 'download' });
    return out;
  }

  const reader = resp.body.getReader();
  const chunks = [];
  let loaded = 0;
  while (true) {
    const { value, done } = await reader.read();
    if (done) break;
    chunks.push(value);
    loaded += value.byteLength;
    if (onProgress) {
      onProgress({ loaded, total, phase: 'download' });
    }
  }

  const merged = new Uint8Array(loaded);
  let offset = 0;
  for (const ch of chunks) {
    merged.set(ch, offset);
    offset += ch.byteLength;
  }
  return merged;
}

export class UpixModelStore {
  constructor(wasmBridgeOrGetter) {
    this._getWasm = typeof wasmBridgeOrGetter === 'function'
      ? wasmBridgeOrGetter
      : () => wasmBridgeOrGetter;
    this.dbPromise = null;
    this.localDevModels = null; // Map<name, { sizeBytes }> when Vite dev middleware is present
    this.payloadCache = new Map(); // LRU Map<name, { name, paramText, binBytes }> (max 1)
  }

  get wasm() {
    return this._getWasm();
  }

  set wasm(wasmBridgeOrGetter) {
    this._getWasm = typeof wasmBridgeOrGetter === 'function'
      ? wasmBridgeOrGetter
      : () => wasmBridgeOrGetter;
  }

  evictPayloadCache() {
    this.payloadCache.clear();
  }

  rememberPayload(payload) {
    if (this.payloadCache.has(payload.name)) {
      this.payloadCache.delete(payload.name);
    } else if (this.payloadCache.size >= 1) {
      const oldestKey = this.payloadCache.keys().next().value;
      this.payloadCache.delete(oldestKey);
    }
    this.payloadCache.set(payload.name, payload);
    return payload;
  }

  async db() {
    if (!this.dbPromise) {
      this.dbPromise = openDb().catch(() => null);
    }
    return this.dbPromise;
  }

  async probeLocalDevModels() {
    if (this.localDevModels !== null) return this.localDevModels;
    if (!import.meta.env?.DEV) {
      this.localDevModels = new Map();
      return this.localDevModels;
    }
    try {
      const resp = await fetch('/api/local-models/index.json', { credentials: 'omit' });
      if (resp.ok && (resp.headers.get('content-type') || '').includes('application/json')) {
        const list = await resp.json();
        const map = new Map();
        if (Array.isArray(list)) {
          for (const item of list) {
            if (item && item.name) map.set(item.name, item);
          }
        }
        this.localDevModels = map;
        return map;
      }
    } catch {
      // Production static hosting has no `/api/local-models` endpoint.
    }
    this.localDevModels = new Map();
    return this.localDevModels;
  }

  async fetchRemoteManifest({ refresh = false, mirrorBaseUrl = '' } = {}) {
    const db = await this.db();
    if (!refresh && db) {
      const cached = await idbGet(db, STORE_META, 'remote_manifest');
      if (cached && Array.isArray(cached.models) && Date.now() - cached.fetchedAt < 30 * 60 * 1000) {
        return { models: cached.models, error: null, errorKind: null };
      }
    }

    const primaryId = resolveWebModelSource(mirrorBaseUrl);
    const urls = buildCandidateUrls('manifest.json', mirrorBaseUrl);
    let lastErr = primaryId === 'hf' ? t('runtime.hfUnreachable') : t('runtime.sourceUnreachable');
    for (const url of urls) {
      try {
        const resp = await fetch(url, { credentials: 'omit' });
        if (!resp.ok) {
          lastErr = `HTTP ${resp.status}`;
          continue;
        }
        const ct = resp.headers.get('content-type') || '';
        if (ct.includes('text/html')) {
          continue;
        }
        const json = await resp.json();
        if (json && json.version === 1 && Array.isArray(json.models)) {
          if (db) {
            await idbPut(db, STORE_META, {
              key: 'remote_manifest',
              models: json.models,
              fetchedAt: Date.now(),
            }).catch(() => {});
          }
          return { models: json.models, error: null, errorKind: null };
        }
      } catch (err) {
        lastErr = err instanceof Error ? err.message : String(err);
      }
    }

    const errorKind = primaryId === 'hf' ? 'hf' : 'remote';
    const finalErr = primaryId === 'hf' ? t('runtime.hfUnreachableDetail', { detail: lastErr }) : lastErr;
    // Fallback to stale cached manifest if available.
    if (db) {
      const stale = await idbGet(db, STORE_META, 'remote_manifest').catch(() => null);
      if (stale && Array.isArray(stale.models)) {
        return { models: stale.models, error: finalErr, errorKind };
      }
    }
    return { models: [], error: finalErr, errorKind };
  }

  async listModels({ refreshRemote = false, mirrorBaseUrl = '' } = {}) {
    const catalog = this.wasm.getCatalog();
    const [{ models: remoteModels, error: remoteError, errorKind: remoteErrorKind }, localDevMap, db] = await Promise.all([
      this.fetchRemoteManifest({ refresh: refreshRemote, mirrorBaseUrl }),
      this.probeLocalDevModels(),
      this.db(),
    ]);

    const installedByName = new Map();
    let storageUsedBytes = 0;
    if (db) {
      // Metadata-only scan: never opens `models_blobs` or deserializes weights.
      await idbVisitAll(db, STORE_MODELS_META, (rec) => {
        const byteSize = rec.sizeBytes || 0;
        storageUsedBytes += byteSize;
        installedByName.set(rec.name, {
          name: rec.name,
          shortName: rec.shortName,
          family: rec.family,
          scale: rec.scale,
          scene: rec.scene,
          sha256: rec.sha256,
          source: rec.source,
          byteSize,
        });
      }).catch(() => {});
    }

    const remoteByName = new Map();
    for (const rm of remoteModels) {
      remoteByName.set(rm.name, rm);
    }

    const seen = new Set();
    const out = [];

    for (const c of catalog) {
      seen.add(c.name);
      const rm = remoteByName.get(c.name);
      const inst = installedByName.get(c.name);
      const localDev = localDevMap.get(c.name);
      out.push({
        name: c.name,
        shortName: c.short_name || c.name,
        family: c.family || 'standalone',
        scale: (inst && inst.scale) || (rm && rm.scale) || c.scale || 2,
        scene: c.scene || '',
        recommended: Boolean(c.recommended),
        sizeBytes: (inst && inst.byteSize)
          || (rm && rm.size_bytes)
          || (localDev && localDev.sizeBytes)
          || 0,
        sha256: (rm && rm.sha256) || (inst && inst.sha256) || '',
        url: `${getSourceBaseUrl(mirrorBaseUrl)}/${c.name}.zip`,
        installed: Boolean(inst || localDev),
        cachedInIdb: Boolean(inst),
        source: inst ? (inst.source || 'remote') : (localDev ? 'builtin' : 'remote'),
      });
    }

    // Include any custom user-imported models not in the published catalog.
    for (const rec of installedByName.values()) {
      if (seen.has(rec.name)) continue;
      const classified = this.wasm.classifyModel(rec.name) || {};
      out.push({
        name: rec.name,
        shortName: rec.shortName || classified.short_name || rec.name,
        family: rec.family || 'imported',
        scale: rec.scale || classified.scale || 2,
        scene: rec.scene || classified.scene || 'custom',
        recommended: false,
        sizeBytes: rec.byteSize,
        sha256: rec.sha256 || '',
        url: '',
        installed: true,
        cachedInIdb: true,
        source: 'imported',
      });
    }

    return {
      models: out,
      remoteError: remoteError || undefined,
      remoteErrorKind: remoteErrorKind || undefined,
      storageUsedBytes,
    };
  }

  /**
   * Retrieve `{ name, paramText, binBytes: Uint8Array }` from memory LRU, IndexedDB, or dev local-models.
   */
  async getModelPayload(name) {
    if (this.payloadCache.has(name)) {
      return this.rememberPayload(this.payloadCache.get(name));
    }

    const db = await this.db();
    if (db) {
      const rec = await idbGet(db, STORE_MODELS_BLOBS, name);
      if (rec && rec.paramText && rec.binBytes) {
        return this.rememberPayload({
          name: rec.name,
          paramText: rec.paramText,
          binBytes: rec.binBytes instanceof Uint8Array ? rec.binBytes : new Uint8Array(rec.binBytes),
        });
      }
    }

    const localDevMap = await this.probeLocalDevModels();
    if (localDevMap.has(name)) {
      const [pResp, bResp] = await Promise.all([
        fetch(`/api/local-models/${encodeURIComponent(name)}.param`),
        fetch(`/api/local-models/${encodeURIComponent(name)}.bin`),
      ]);
      if (pResp.ok && bResp.ok) {
        const [paramText, binAb] = await Promise.all([pResp.text(), bResp.arrayBuffer()]);
        return this.rememberPayload({
          name,
          paramText,
          binBytes: new Uint8Array(binAb),
        });
      }
    }

    throw new Error(t('runtime.modelNotDownloaded', { name }));
  }

  async saveVerifiedPair(name, paramText, binBytes, { source = 'remote', sha256 = '' } = {}) {
    // Validate via Rust ncnn parser before persisting!
    const probe = this.wasm.loadModel(name, paramText, binBytes);
    const scale = probe.meta.scale_factor || 2;
    probe.dispose();

    const classified = this.wasm.classifyModel(name) || {};
    const binBuffer = binBytes.byteOffset === 0 && binBytes.byteLength === binBytes.buffer.byteLength
      ? binBytes.buffer
      : binBytes.slice().buffer;

    const metaRecord = {
      name,
      shortName: classified.short_name || name,
      family: source === 'imported' && !classified.scene ? 'imported' : (classified.family || ''),
      scale,
      scene: classified.scene || (source === 'imported' ? 'custom' : ''),
      recommended: Boolean(classified.recommended),
      sizeBytes: binBuffer.byteLength + paramText.length,
      sha256,
      source,
      installedAt: Date.now(),
    };
    const blobRecord = {
      name,
      paramText,
      binBytes: binBuffer,
    };

    const db = await this.db();
    if (!db) {
      throw new Error(t('runtime.idbSaveUnavailable'));
    }
    await idbRunReadWrite(db, [STORE_MODELS_META, STORE_MODELS_BLOBS], (tx) => {
      tx.objectStore(STORE_MODELS_META).put(metaRecord);
      tx.objectStore(STORE_MODELS_BLOBS).put(blobRecord);
    });

    this.rememberPayload({
      name,
      paramText,
      binBytes: new Uint8Array(binBuffer),
    });

    return {
      name: metaRecord.name,
      shortName: metaRecord.shortName,
      family: metaRecord.family,
      scale: metaRecord.scale,
      scene: metaRecord.scene,
      recommended: metaRecord.recommended,
      sizeBytes: metaRecord.sizeBytes,
      sha256: metaRecord.sha256,
      url: `${HF_RELEASE_BASE}/${name}.zip`,
      installed: true,
      cachedInIdb: true,
      source: metaRecord.source,
    };
  }

  async downloadModel(name, { mirrorBaseUrl = '', signal, onProgress } = {}) {
    if (!name || /[/\\]/.test(name)) {
      throw new Error(t('runtime.invalidModelName'));
    }

    // Fast path in local dev if `~/.local/share/upix/models` already has the model!
    const localDevMap = await this.probeLocalDevModels();
    if (localDevMap.has(name) && !mirrorBaseUrl) {
      if (onProgress) onProgress({ loaded: 0, total: localDevMap.get(name).sizeBytes || 0, phase: 'download' });
      const payload = await this.getModelPayload(name);
      if (onProgress) onProgress({ loaded: payload.binBytes.byteLength, total: payload.binBytes.byteLength, phase: 'verify' });
      return this.saveVerifiedPair(name, payload.paramText, payload.binBytes, { source: 'remote' });
    }

    const { models: remoteModels } = await this.fetchRemoteManifest({ mirrorBaseUrl });
    const rm = remoteModels.find((m) => m.name === name);
    const expectedSha = rm && rm.sha256 ? rm.sha256.toLowerCase() : '';
    const expectedSize = (rm && rm.size_bytes) || 0;
    const urls = buildCandidateUrls(`${name}.zip`, mirrorBaseUrl);
    let zipBytes = null;
    let lastError = t('models.failed');

    for (const url of urls) {
      if (signal && signal.aborted) {
        throw new DOMException(t('common.cancelled'), 'AbortError');
      }
      try {
        zipBytes = await fetchStreamWithProgress(url, {
          signal,
          onProgress,
          expectedTotal: expectedSize,
        });
        break;
      } catch (err) {
        if (err && err.name === 'AbortError') throw err;
        lastError = err instanceof Error ? err.message : String(err);
      }
    }

    if (!zipBytes) {
      const sourcePrefix = resolveWebModelSource(mirrorBaseUrl) === 'hf' ? t('runtime.hfPrefix') : '';
      throw new Error(t('runtime.modelDownloadFailed', { name, prefix: sourcePrefix, error: lastError }));
    }

    if (onProgress) {
      onProgress({ loaded: zipBytes.byteLength, total: zipBytes.byteLength, phase: 'verify' });
    }

    const actualSha = await computeSha256Hex(zipBytes, this.wasm);
    if (expectedSha && actualSha.toLowerCase() !== expectedSha) {
      throw new Error(t('runtime.sha256Mismatch', {
        expected: expectedSha.slice(0, 12),
        actual: actualSha.slice(0, 12),
      }));
    }

    if (onProgress) {
      onProgress({ loaded: zipBytes.byteLength, total: zipBytes.byteLength, phase: 'verify' });
    }

    const { extractZipEntries } = await import('./zip-utils.js');
    const entries = await extractZipEntries(zipBytes);
    const paramBytes = entries.get(`${name}.param`)
      || [...entries.entries()].find(([k]) => k.endsWith('.param'))?.[1];
    const binBytes = entries.get(`${name}.bin`)
      || [...entries.entries()].find(([k]) => k.endsWith('.bin'))?.[1];

    if (!paramBytes || !binBytes) {
      throw new Error(t('runtime.zipMissingFiles', { name }));
    }

    // The extracted entries own the payload now; release the archive copy so
    // `saveVerifiedPair` (WASM probe + IndexedDB write) runs without the
    // extra model-sized buffer on the heap.
    // eslint-disable-next-line no-useless-assignment -- the point is to drop the last reference so the archive buffer is collectable during the await-heavy persist path
    zipBytes = null;

    const paramText = new TextDecoder('utf-8').decode(paramBytes);
    return this.saveVerifiedPair(name, paramText, binBytes, {
      source: 'remote',
      sha256: actualSha,
    });
  }

  /**
   * Import user-selected `.zip` archives or `.param` + `.bin` file pairs.
   * @param {FileList | File[]} fileListOrArray
   */
  async importModelFiles(fileListOrArray) {
    const files = Array.from(fileListOrArray || []);
    if (files.length === 0) return [];

    const imported = [];
    const paramByStem = new Map();
    const binByStem = new Map();

    for (const file of files) {
      const fname = file.name || '';
      const lower = fname.toLowerCase();
      if (lower.endsWith('.zip')) {
        const ab = await file.arrayBuffer();
        const zipBytes = new Uint8Array(ab);
        const sha = await computeSha256Hex(zipBytes, this.wasm);
        const { extractZipEntries } = await import('./zip-utils.js');
        const entries = await extractZipEntries(zipBytes);
        const zipParams = new Map();
        const zipBins = new Map();
        for (const [entryName, data] of entries.entries()) {
          if (entryName.toLowerCase().endsWith('.param')) {
            zipParams.set(entryName.slice(0, -6), data);
          } else if (entryName.toLowerCase().endsWith('.bin')) {
            zipBins.set(entryName.slice(0, -4), data);
          }
        }
        for (const [stem, pBytes] of zipParams.entries()) {
          const bBytes = zipBins.get(stem);
          if (bBytes) {
            const pText = new TextDecoder('utf-8').decode(pBytes);
            const item = await this.saveVerifiedPair(stem, pText, bBytes, {
              source: 'imported',
              sha256: sha,
            });
            imported.push(item);
          }
        }
      } else if (lower.endsWith('.param')) {
        const stem = fname.slice(0, -6);
        paramByStem.set(stem, await file.text());
      } else if (lower.endsWith('.bin')) {
        const stem = fname.slice(0, -4);
        binByStem.set(stem, new Uint8Array(await file.arrayBuffer()));
      }
    }

    for (const [stem, paramText] of paramByStem.entries()) {
      const binBytes = binByStem.get(stem);
      if (!binBytes) {
        throw new Error(t('runtime.missingBinFile', { stem }));
      }
      const sha = await computeSha256Hex(binBytes, this.wasm);
      const item = await this.saveVerifiedPair(stem, paramText, binBytes, {
        source: 'imported',
        sha256: sha,
      });
      imported.push(item);
    }

    if (imported.length === 0) {
      throw new Error(t('runtime.unrecognizedModelFiles'));
    }
    return imported;
  }

  async deleteModel(name) {
    this.payloadCache.delete(name);
    const db = await this.db();
    if (db) {
      await idbRunReadWrite(db, [STORE_MODELS_META, STORE_MODELS_BLOBS], (tx) => {
        tx.objectStore(STORE_MODELS_META).delete(name);
        tx.objectStore(STORE_MODELS_BLOBS).delete(name);
      });
    }
  }

  async clearCache() {
    this.payloadCache.clear();
    const db = await this.db();
    if (db) {
      await idbRunReadWrite(db, [STORE_MODELS_META, STORE_MODELS_BLOBS], (tx) => {
        tx.objectStore(STORE_MODELS_META).clear();
        tx.objectStore(STORE_MODELS_BLOBS).clear();
      });
    }
  }
}
