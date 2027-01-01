// IndexedDB-backed workspace persistence (`upix-workspace-v1`).
// Queue items — input File/Blob + processing result Blob — survive page
// refreshes. A record is deleted the moment its output is downloaded, so the
// next refresh destroys exactly the images the user already saved.

import { t } from '../i18n/index.js';

const DB_NAME = 'upix-workspace-v1';
const DB_VERSION = 3;
const LEGACY_STORE_ITEMS = 'items';
const STORE_META = 'items_meta';
const STORE_INPUTS = 'items_inputs';
const STORE_OUTPUTS = 'items_outputs';
const STORE_THUMBS = 'items_thumbs';
const DATA_STORES = [STORE_META, STORE_INPUTS, STORE_OUTPUTS];
const ALL_STORES = [STORE_META, STORE_INPUTS, STORE_OUTPUTS, STORE_THUMBS];

let cachedIndexedDb = null;
let dbPromise = null;
let cachedDb = null;

function invalidateDbCache(expectedPromise = null, expectedDb = null) {
  if (expectedPromise && dbPromise !== expectedPromise) return;
  if (expectedDb && cachedDb !== expectedDb) return;
  dbPromise = null;
  cachedDb = null;
}

function splitRecord(record) {
  const { file, result, ...rest } = record;
  let resultMeta = result;
  let outputBlob = null;
  if (result && typeof result === 'object') {
    const { blob, ...resultRest } = result;
    resultMeta = resultRest;
    if (blob != null) outputBlob = blob;
  }
  const meta = result !== undefined ? { ...rest, result: resultMeta } : { ...rest };
  return {
    meta,
    input: file != null ? { id: record.id, file } : null,
    output: outputBlob != null ? { id: record.id, blob: outputBlob } : null,
  };
}

function openDb() {
  if (typeof indexedDB === 'undefined') {
    return Promise.reject(new Error(t('runtime.idbUnsupported')));
  }
  if (cachedIndexedDb !== indexedDB) {
    cachedIndexedDb = indexedDB;
    dbPromise = null;
    cachedDb = null;
  }
  if (dbPromise) return dbPromise;

  const promise = new Promise((resolve, reject) => {
    const req = indexedDB.open(DB_NAME, DB_VERSION);
    req.onupgradeneeded = () => {
      const db = req.result;
      const tx = req.transaction;
      const metaStore = db.objectStoreNames.contains(STORE_META)
        ? tx.objectStore(STORE_META)
        : db.createObjectStore(STORE_META, { keyPath: 'id' });
      const inputStore = db.objectStoreNames.contains(STORE_INPUTS)
        ? tx.objectStore(STORE_INPUTS)
        : db.createObjectStore(STORE_INPUTS, { keyPath: 'id' });
      const outputStore = db.objectStoreNames.contains(STORE_OUTPUTS)
        ? tx.objectStore(STORE_OUTPUTS)
        : db.createObjectStore(STORE_OUTPUTS, { keyPath: 'id' });
      if (!db.objectStoreNames.contains(STORE_THUMBS)) {
        db.createObjectStore(STORE_THUMBS, { keyPath: 'id' });
      }

      if (db.objectStoreNames.contains(LEGACY_STORE_ITEMS)) {
        const cursorReq = tx.objectStore(LEGACY_STORE_ITEMS).openCursor();
        cursorReq.onsuccess = (event) => {
          const cursor = event?.target?.result ?? cursorReq.result;
          if (!cursor) {
            db.deleteObjectStore(LEGACY_STORE_ITEMS);
            return;
          }
          const rec = cursor.value;
          if (rec && rec.id != null) {
            const { meta, input, output } = splitRecord(rec);
            metaStore.put(meta);
            if (input) inputStore.put(input);
            if (output) outputStore.put(output);
          }
          cursor.continue();
        };
      }
    };
    req.onsuccess = () => {
      const db = req.result;
      cachedDb = db;
      const onInvalidate = () => invalidateDbCache(promise, db);
      db.onclose = onInvalidate;
      db.onversionchange = () => {
        onInvalidate();
        try {
          db.close?.();
        } catch { /* ignore */ }
      };
      resolve(db);
    };
    req.onerror = () => {
      invalidateDbCache(promise);
      reject(req.error || new Error(t('runtime.idbOpenFailed')));
    };
  });

  dbPromise = promise;
  return promise;
}

function runTransaction(db, storeNames, mode, fn) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeNames, mode);
    let settled = false;
    const finish = (cb, value) => {
      if (settled) return;
      settled = true;
      cb(value);
    };
    let result;
    tx.oncomplete = () => finish(resolve, result);
    tx.onabort = () => finish(reject, tx.error || new Error(t('runtime.wsAborted')));
    tx.onerror = () => finish(reject, tx.error || new Error(t('runtime.wsFailed')));
    try {
      result = fn(tx);
    } catch (err) {
      try {
        tx.abort?.();
      } catch { /* ignore */ }
      finish(reject, err);
    }
  });
}

async function withStores(storeNames, mode, fn) {
  let db = await openDb();
  try {
    return await runTransaction(db, storeNames, mode, fn);
  } catch (err) {
    if (cachedDb === db) {
      invalidateDbCache(null, db);
      db = await openDb();
      return runTransaction(db, storeNames, mode, fn);
    }
    throw err;
  }
}

function readAllFromStore(store, onValue) {
  const cursorReq = store.openCursor();
  cursorReq.onsuccess = (event) => {
    const cursor = event?.target?.result ?? cursorReq.result;
    if (cursor) {
      onValue(cursor.value);
      cursor.continue();
    }
  };
}

function readOneFromStore(store, id, onValue) {
  if (typeof store.get === 'function') {
    const req = store.get(id);
    req.onsuccess = (event) => {
      onValue(event?.target?.result ?? req.result ?? null);
    };
    return;
  }
  readAllFromStore(store, (rec) => {
    if (rec && rec.id === id) onValue(rec);
  });
}

/** Boot-time metadata and cached thumbnails only (never scans full input/output blobs). */
export async function loadWorkspaceBootData() {
  const { metas, thumbsById } = await withStores([STORE_META, STORE_THUMBS], 'readonly', (tx) => {
    const state = { metas: [], thumbsById: new Map() };
    readAllFromStore(tx.objectStore(STORE_META), (rec) => {
      if (rec && rec.id != null) state.metas.push(rec);
    });
    readAllFromStore(tx.objectStore(STORE_THUMBS), (rec) => {
      if (rec && rec.id != null && rec.blob != null) state.thumbsById.set(rec.id, rec.blob);
    });
    return state;
  });

  return metas
    .map(meta => ({ ...meta, thumbBlob: thumbsById.get(meta.id) ?? null }))
    .sort((a, b) => a.id - b.id);
}

/** Targeted point-read of an item's input File/Blob. */
export async function getWorkspaceInput(id) {
  const state = await withStores(STORE_INPUTS, 'readonly', (tx) => {
    const out = { file: null };
    readOneFromStore(tx.objectStore(STORE_INPUTS), id, (rec) => {
      if (rec?.file != null) out.file = rec.file;
    });
    return out;
  });
  return state.file;
}

/** Targeted point-read of an item's output Blob. */
export async function getWorkspaceOutput(id) {
  const state = await withStores(STORE_OUTPUTS, 'readonly', (tx) => {
    const out = { blob: null };
    readOneFromStore(tx.objectStore(STORE_OUTPUTS), id, (rec) => {
      if (rec?.blob != null) out.blob = rec.blob;
    });
    return out;
  });
  return state.blob;
}

/** Targeted point-read of an item's input and/or output blobs in one transaction. */
export async function getWorkspaceBlobs(id, { input = true, output = true } = {}) {
  const stores = [];
  if (input) stores.push(STORE_INPUTS);
  if (output) stores.push(STORE_OUTPUTS);
  if (!stores.length) return { file: null, outputBlob: null };
  return withStores(stores, 'readonly', (tx) => {
    const out = { file: null, outputBlob: null };
    if (input) {
      readOneFromStore(tx.objectStore(STORE_INPUTS), id, (rec) => {
        if (rec?.file != null) out.file = rec.file;
      });
    }
    if (output) {
      readOneFromStore(tx.objectStore(STORE_OUTPUTS), id, (rec) => {
        if (rec?.blob != null) out.outputBlob = rec.blob;
      });
    }
    return out;
  });
}

export function putWorkspaceThumb(id, blob) {
  return withStores(STORE_THUMBS, 'readwrite', (tx) => {
    const thumbStore = tx.objectStore(STORE_THUMBS);
    if (blob != null) thumbStore.put({ id, blob });
    else thumbStore.delete(id);
  });
}

/** All persisted queue records, oldest first. */
export async function loadWorkspaceItems() {
  const { metas, inputsById, outputsById } = await withStores(DATA_STORES, 'readonly', (tx) => {
    const state = {
      metas: [],
      inputsById: new Map(),
      outputsById: new Map(),
    };
    readAllFromStore(tx.objectStore(STORE_META), (rec) => {
      if (rec && rec.id != null) state.metas.push(rec);
    });
    readAllFromStore(tx.objectStore(STORE_INPUTS), (rec) => {
      if (rec && rec.id != null && rec.file != null) state.inputsById.set(rec.id, rec.file);
    });
    readAllFromStore(tx.objectStore(STORE_OUTPUTS), (rec) => {
      if (rec && rec.id != null && rec.blob != null) state.outputsById.set(rec.id, rec.blob);
    });
    return state;
  });

  const records = [];
  for (const meta of metas) {
    const file = inputsById.get(meta.id);
    if (file == null) continue;
    const outputBlob = outputsById.get(meta.id);
    const item = { ...meta, file };
    if (meta.result) {
      item.result = outputBlob !== undefined ? { ...meta.result, blob: outputBlob } : { ...meta.result };
    }
    records.push(item);
  }
  return records.sort((a, b) => a.id - b.id);
}

export function putWorkspaceItems(records) {
  const list = [...(records ?? [])];
  if (!list.length) return Promise.resolve();
  const split = list.map(splitRecord);
  const hasOutputs = split.some(entry => entry.output !== null);
  const stores = hasOutputs ? DATA_STORES : [STORE_META, STORE_INPUTS];
  return withStores(stores, 'readwrite', (tx) => {
    const metaStore = tx.objectStore(STORE_META);
    const inputStore = tx.objectStore(STORE_INPUTS);
    const outputStore = hasOutputs ? tx.objectStore(STORE_OUTPUTS) : null;
    for (const { meta, input, output } of split) {
      metaStore.put(meta);
      if (input) inputStore.put(input);
      if (output && outputStore) outputStore.put(output);
    }
  });
}

export function putWorkspaceMeta(metaRecord) {
  const { meta } = splitRecord(metaRecord);
  return withStores(STORE_META, 'readwrite', (tx) => {
    tx.objectStore(STORE_META).put(meta);
  });
}

export function putWorkspaceMetas(metaRecords) {
  const list = [...(metaRecords ?? [])];
  if (!list.length) return Promise.resolve();
  return withStores(STORE_META, 'readwrite', (tx) => {
    const metaStore = tx.objectStore(STORE_META);
    for (const record of list) {
      const { meta } = splitRecord(record);
      metaStore.put(meta);
    }
  });
}

export function putWorkspaceOutput(metaRecord, outputBlob) {
  const { meta } = splitRecord(metaRecord);
  return withStores([STORE_META, STORE_OUTPUTS], 'readwrite', (tx) => {
    tx.objectStore(STORE_META).put(meta);
    const outputStore = tx.objectStore(STORE_OUTPUTS);
    if (outputBlob != null) {
      outputStore.put({ id: meta.id, blob: outputBlob });
    } else {
      outputStore.delete(meta.id);
    }
  });
}

export function deleteWorkspaceItems(ids) {
  const list = [...(ids ?? [])];
  if (!list.length) return Promise.resolve();
  return withStores(ALL_STORES, 'readwrite', (tx) => {
    const metaStore = tx.objectStore(STORE_META);
    const inputStore = tx.objectStore(STORE_INPUTS);
    const outputStore = tx.objectStore(STORE_OUTPUTS);
    const thumbStore = tx.objectStore(STORE_THUMBS);
    for (const id of list) {
      metaStore.delete(id);
      inputStore.delete(id);
      outputStore.delete(id);
      thumbStore.delete(id);
    }
  });
}

export function clearWorkspaceItems() {
  return withStores(ALL_STORES, 'readwrite', (tx) => {
    tx.objectStore(STORE_META).clear();
    tx.objectStore(STORE_INPUTS).clear();
    tx.objectStore(STORE_OUTPUTS).clear();
    tx.objectStore(STORE_THUMBS).clear();
  });
}
