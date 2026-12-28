// IndexedDB-backed workspace persistence (`upix-workspace-v1`).
// Queue items — input File/Blob + processing result Blob — survive page
// refreshes. A record is deleted the moment its output is downloaded, so the
// next refresh destroys exactly the images the user already saved.

import { t } from '../i18n/index.js';

const DB_NAME = 'upix-workspace-v1';
const DB_VERSION = 1;
const STORE_ITEMS = 'items';

let cachedIndexedDb = null;
let dbPromise = null;
let cachedDb = null;

function invalidateDbCache(expectedPromise = null, expectedDb = null) {
  if (expectedPromise && dbPromise !== expectedPromise) return;
  if (expectedDb && cachedDb !== expectedDb) return;
  dbPromise = null;
  cachedDb = null;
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
      if (!db.objectStoreNames.contains(STORE_ITEMS)) {
        db.createObjectStore(STORE_ITEMS, { keyPath: 'id' });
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

function runTransaction(db, mode, fn) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE_ITEMS, mode);
    const result = fn(tx.objectStore(STORE_ITEMS));
    tx.oncomplete = () => resolve(result);
    tx.onabort = () => reject(tx.error || new Error(t('runtime.wsAborted')));
    tx.onerror = () => reject(tx.error || new Error(t('runtime.wsFailed')));
  });
}

async function withStore(mode, fn) {
  let db = await openDb();
  try {
    return await runTransaction(db, mode, fn);
  } catch (err) {
    if (cachedDb === db) {
      invalidateDbCache(null, db);
      db = await openDb();
      return runTransaction(db, mode, fn);
    }
    throw err;
  }
}

/** All persisted queue records, oldest first. */
export async function loadWorkspaceItems() {
  const records = await withStore('readonly', (store) => {
    const all = [];
    store.openCursor().onsuccess = (event) => {
      const cursor = event.target.result;
      if (cursor) {
        all.push(cursor.value);
        cursor.continue();
      }
    };
    return all;
  });
  return records.sort((a, b) => a.id - b.id);
}

export function putWorkspaceItem(record) {
  return withStore('readwrite', (store) => store.put(record));
}

export function putWorkspaceItems(records) {
  const list = [...(records ?? [])];
  if (!list.length) return Promise.resolve();
  return withStore('readwrite', (store) => {
    for (const record of list) store.put(record);
  });
}

export function deleteWorkspaceItems(ids) {
  if (!ids.length) return Promise.resolve();
  return withStore('readwrite', (store) => {
    for (const id of ids) store.delete(id);
  });
}

export function clearWorkspaceItems() {
  return withStore('readwrite', (store) => store.clear());
}
