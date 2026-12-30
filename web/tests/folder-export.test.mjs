import assert from 'node:assert/strict';
import test from 'node:test';

import {
  canSaveToFolder,
  createActions,
  DEFAULT_FOLDER_EXPORT_CONCURRENCY,
  resolveFolderFilename,
  shouldShowFileConflicts,
} from '../src/actions.js';
import {
  appendFilenameSuffix,
  sanitizeFilename,
} from '../src/runtime/image-io.js';
import { createInitialState, createStore, persist } from '../src/store.js';
import { loadLocale, setActiveLocale } from '../src/i18n/index.js';
import en from '../src/i18n/locales/en.js';
import zhCN from '../src/i18n/locales/zh-CN.js';

const { Blob, DOMException, queueMicrotask } = globalThis;
setActiveLocale('en');
await loadLocale('en');

function withPatchedGlobals(patches, fn) {
  const saved = [];
  for (const [key, value] of Object.entries(patches)) {
    const desc = Object.getOwnPropertyDescriptor(globalThis, key);
    saved.push([key, desc]);
    Object.defineProperty(globalThis, key, {
      value,
      configurable: true,
      writable: true,
    });
  }
  const restore = () => {
    for (const [key, desc] of saved.reverse()) {
      if (desc) {
        Object.defineProperty(globalThis, key, desc);
      } else {
        delete globalThis[key];
      }
    }
  };
  let result;
  try {
    result = fn();
  } catch (err) {
    restore();
    throw err;
  }
  if (result && typeof result.then === 'function') {
    return result.finally(restore);
  }
  restore();
  return result;
}

function createMockStore(initial) {
  let state = initial;
  const history = [];
  return {
    get: () => state,
    set: patch => {
      const next = typeof patch === 'function' ? patch(state) : patch;
      state = { ...state, ...next };
      if ('folderExport' in next) history.push(state.folderExport);
    },
    history,
  };
}

function createMockIndexedDB(initialIds = []) {
  const stored = new Set(initialIds);
  const deletedIds = [];
  const indexedDB = {
    open() {
      const req = {};
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          transaction() {
            const tx = {
              objectStore(storeName) {
                return {
                  delete(id) {
                    if (storeName === 'items_meta') {
                      stored.delete(id);
                      deletedIds.push(id);
                    }
                  },
                  put(record) {
                    if (storeName === 'items_meta') {
                      stored.add(record.id);
                    }
                  },
                  clear() {
                    if (storeName === 'items_meta') {
                      stored.clear();
                    }
                  },
                };
              },
            };
            queueMicrotask(() => tx.oncomplete?.());
            return tx;
          },
          close() {},
        };
        req.onsuccess?.();
      });
      return req;
    },
  };
  return { indexedDB, stored, deletedIds };
}

function createMockDirHandle(
  initialFiles = {},
  { failOnWrite = null, failOnLookup = null, failOnDirLookup = null } = {},
) {
  const files = new Map(Object.entries(initialFiles));
  const writeLog = [];
  const dirLookupLog = [];
  const dirHandles = new Map();

  function makeHandle(prefix = '') {
    if (dirHandles.has(prefix)) return dirHandles.get(prefix);
    const fullPath = name => (prefix ? `${prefix}/${name}` : name);

    const handle = {
      async getDirectoryHandle(name, opts = {}) {
        const path = fullPath(name);
        dirLookupLog.push(path);
        if (failOnDirLookup) {
          const err = failOnDirLookup(path, opts);
          if (err) throw err;
        }
        return makeHandle(path);
      },
      async getFileHandle(name, opts = {}) {
        const path = fullPath(name);
        if (failOnLookup) {
          const err = failOnLookup(path, opts);
          if (err) throw err;
        }
        if (!opts.create) {
          if (!files.has(path)) {
            throw new DOMException(`File not found: ${path}`, 'NotFoundError');
          }
        }
        return {
          name,
          async createWritable() {
            let pending = null;
            let aborted = false;
            return {
              async write(blob) {
                if (failOnWrite) {
                  const err = failOnWrite(path, blob, writeLog.length);
                  if (err) throw err;
                }
                pending = blob;
              },
              async close() {
                if (!aborted) {
                  files.set(path, pending);
                  writeLog.push(path);
                }
              },
              async abort() {
                aborted = true;
              },
            };
          },
        };
      },
    };
    dirHandles.set(prefix, handle);
    return handle;
  }

  const dirHandle = makeHandle('');
  return { dirHandle, files, writeLog, dirLookupLog };
}

async function flushMicrotasks() {
  for (let i = 0; i < 10; i += 1) {
    await new Promise(resolve => queueMicrotask(resolve));
  }
}

test('canSaveToFolder detects window.showDirectoryPicker availability', () => {
  withPatchedGlobals({ window: { showDirectoryPicker: async () => ({}) } }, () => {
    assert.equal(canSaveToFolder(), true);
  });

  withPatchedGlobals({ window: {} }, () => {
    assert.equal(canSaveToFolder(), false);
  });

  withPatchedGlobals({ window: undefined }, () => {
    assert.equal(canSaveToFolder(), false);
  });
});

test('sanitizeFilename strips path separators, traversal segments, and control chars', () => {
  assert.equal(sanitizeFilename('photo_Real-ESRGAN_x2.png'), 'photo_Real-ESRGAN_x2.png');
  assert.equal(sanitizeFilename('../../evil/photo.png'), 'evilphoto.png');
  assert.equal(sanitizeFilename('sub\\dir\\..\\img:1?.webp'), 'subdirimg1.webp');
  assert.equal(sanitizeFilename('../..///...'), 'image.png');
  assert.equal(sanitizeFilename('日本語_café.jpg'), '日本語_café.jpg');
  assert.equal(appendFilenameSuffix('photo.png', 2), 'photo-2.png');
  assert.equal(appendFilenameSuffix('photo.v1.png', 3), 'photo.v1-3.png');
  assert.equal(appendFilenameSuffix('photo', 2), 'photo-2');
});

test('store persists fileConflictPolicy and falls back to rename for invalid values', () => {
  const storage = new Map();
  const mockStorage = {
    getItem: key => (storage.has(key) ? storage.get(key) : null),
    setItem: (key, val) => storage.set(key, String(val)),
    removeItem: key => storage.delete(key),
  };

  withPatchedGlobals({ localStorage: mockStorage }, () => {
    const initial = createInitialState();
    assert.equal(initial.settings.fileConflictPolicy, 'rename');
    assert.equal(initial.folderExport, null);

    persist({ ...initial, settings: { ...initial.settings, fileConflictPolicy: 'skip' } });
    assert.equal(createInitialState().settings.fileConflictPolicy, 'skip');

    persist({ ...initial, settings: { ...initial.settings, fileConflictPolicy: 'overwrite' } });
    assert.equal(createInitialState().settings.fileConflictPolicy, 'overwrite');

    storage.set('upix.web.settings.v1', JSON.stringify({ fileConflictPolicy: 'invalid-mode' }));
    assert.equal(createInitialState().settings.fileConflictPolicy, 'rename');
  });
});

test('resolveFolderFilename handles rename, skip, overwrite, and directory traversal', async () => {
  const { dirHandle } = createMockDirHandle({
    'photo_x2.png': new Blob(['old1']),
    'photo_x2-2.png': new Blob(['old2']),
  });

  const reserved = new Set();
  const renamed1 = await resolveFolderFilename(dirHandle, 'photo_x2.png', 'rename', reserved);
  assert.deepEqual(renamed1, { action: 'write', filename: 'photo_x2-3.png' });

  const renamed2 = await resolveFolderFilename(dirHandle, 'photo_x2.png', 'rename', reserved);
  assert.deepEqual(renamed2, { action: 'write', filename: 'photo_x2-4.png' });

  const skipped = await resolveFolderFilename(dirHandle, 'photo_x2.png', 'skip', new Set());
  assert.deepEqual(skipped, { action: 'skip', filename: 'photo_x2.png' });

  const overwritten = await resolveFolderFilename(dirHandle, 'photo_x2.png', 'overwrite', new Set());
  assert.deepEqual(overwritten, { action: 'write', filename: 'photo_x2.png' });

  const sanitized = await resolveFolderFilename(dirHandle, '../../escape/pic.png', 'rename', new Set());
  assert.deepEqual(sanitized, { action: 'write', filename: 'escapepic.png' });
});

test('saveToFolder writes all completed blobs, tracks progress, and drops written IDs from IndexedDB', async () => {
  const toasts = [];
  const { dirHandle, files, writeLog } = createMockDirHandle();
  const { indexedDB, stored, deletedIds } = createMockIndexedDB([1, 2]);
  const blob1 = new Blob(['img1'], { type: 'image/png' });
  const blob2 = new Blob(['img2'], { type: 'image/png' });

  const store = createMockStore({
    queue: [
      { id: 1, name: 'a.png', status: 'done', result: { blob: blob1, filename: 'a_model_x2.png' } },
      { id: 2, name: 'b.png', status: 'done', result: { blob: blob2, filename: 'b_model_x2.png' } },
    ],
    models: [],
    settings: { fileConflictPolicy: 'rename' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: {
      showDirectoryPicker: async opts => {
        assert.deepEqual(opts, { mode: 'readwrite' });
        return dirHandle;
      },
    },
    indexedDB,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    const ok = await actions.saveToFolder();
    await flushMicrotasks();

    assert.equal(ok, true);
    assert.deepEqual(writeLog, ['a_model_x2.png', 'b_model_x2.png']);
    assert.equal(files.get('a_model_x2.png'), blob1);
    assert.equal(files.get('b_model_x2.png'), blob2);
    assert.deepEqual(deletedIds, [1, 2]);
    assert.equal(stored.size, 0);
    assert.deepEqual(store.history, [
      { active: true, current: 1, total: 2 },
      { active: true, current: 2, total: 2 },
      null,
    ]);
    assert.equal(toasts.length, 1);
    assert.equal(toasts[0].kind, 'success');
    assert.match(toasts[0].msg, /Saved 2 images to folder/);
  });
});

test('saveToFolder with rename creates -2 suffixes when exporting twice into the same folder', async () => {
  const toasts = [];
  const { dirHandle, files } = createMockDirHandle();
  const { indexedDB } = createMockIndexedDB([1, 2]);
  const blob1 = new Blob(['v1'], { type: 'image/png' });
  const blob2 = new Blob(['v2'], { type: 'image/png' });

  const store = createMockStore({
    queue: [
      { id: 1, name: 'a.png', status: 'done', result: { blob: blob1, filename: 'a_x2.png' } },
      { id: 2, name: 'b.png', status: 'done', result: { blob: blob2, filename: 'b_x2.png' } },
    ],
    models: [],
    settings: { fileConflictPolicy: 'rename' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: { showDirectoryPicker: async () => dirHandle },
    indexedDB,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    assert.equal(await actions.saveToFolder(), true);
    assert.equal(await actions.saveToFolder(), true);
    assert.deepEqual([...files.keys()].sort(), [
      'a_x2-2.png',
      'a_x2.png',
      'b_x2-2.png',
      'b_x2.png',
    ]);
  });
});

test('saveToFolder with skip preserves existing files and reports written + skipped counts', async () => {
  const toasts = [];
  const existingBlob = new Blob(['original'], { type: 'image/png' });
  const newBlob1 = new Blob(['new1'], { type: 'image/png' });
  const newBlob2 = new Blob(['new2'], { type: 'image/png' });
  const { dirHandle, files } = createMockDirHandle({ 'a_x2.png': existingBlob });
  const { indexedDB, stored, deletedIds } = createMockIndexedDB([1, 2]);

  const store = createMockStore({
    queue: [
      { id: 1, name: 'a.png', status: 'done', result: { blob: newBlob1, filename: 'a_x2.png' } },
      { id: 2, name: 'b.png', status: 'done', result: { blob: newBlob2, filename: 'b_x2.png' } },
    ],
    models: [],
    settings: { fileConflictPolicy: 'skip' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: { showDirectoryPicker: async () => dirHandle },
    indexedDB,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    const ok = await actions.saveToFolder();
    await flushMicrotasks();

    assert.equal(ok, true);
    assert.equal(files.get('a_x2.png'), existingBlob);
    assert.equal(files.get('b_x2.png'), newBlob2);
    assert.deepEqual(deletedIds, [2]);
    assert.equal(stored.has(1), true);
    assert.equal(stored.has(2), false);
    assert.equal(toasts.length, 1);
    assert.equal(toasts[0].kind, 'success');
    assert.match(toasts[0].msg, /Saved 1 image, skipped 1 existing/);
  });
});

test('saveToFolder with overwrite replaces existing files', async () => {
  const toasts = [];
  const existingBlob = new Blob(['old'], { type: 'image/png' });
  const replacementBlob = new Blob(['new'], { type: 'image/png' });
  const { dirHandle, files } = createMockDirHandle({ 'a_x2.png': existingBlob });
  const { indexedDB } = createMockIndexedDB([1]);

  const store = createMockStore({
    queue: [
      { id: 1, name: 'a.png', status: 'done', result: { blob: replacementBlob, filename: 'a_x2.png' } },
    ],
    models: [],
    settings: { fileConflictPolicy: 'overwrite' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: { showDirectoryPicker: async () => dirHandle },
    indexedDB,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    assert.equal(await actions.saveToFolder(), true);
    assert.equal(files.get('a_x2.png'), replacementBlob);
  });
});

test('saveToFolder treats AbortError from picker as silent cancellation and keeps IndexedDB intact', async () => {
  const toasts = [];
  const { indexedDB, stored, deletedIds } = createMockIndexedDB([1, 2]);
  const store = createMockStore({
    queue: [
      { id: 1, name: 'a.png', status: 'done', result: { blob: new Blob(['1']), filename: 'a.png' } },
      { id: 2, name: 'b.png', status: 'done', result: { blob: new Blob(['2']), filename: 'b.png' } },
    ],
    models: [],
    settings: { fileConflictPolicy: 'rename' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: {
      showDirectoryPicker: async () => {
        throw new DOMException('The user aborted a request.', 'AbortError');
      },
    },
    indexedDB,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    const ok = await actions.saveToFolder();
    await flushMicrotasks();

    assert.equal(ok, false);
    assert.equal(toasts.length, 0);
    assert.deepEqual(deletedIds, []);
    assert.deepEqual([...stored], [1, 2]);
    assert.equal(store.get().folderExport, null);
  });
});

test('saveToFolder retains unwritten items in IndexedDB on partial QuotaExceededError failure', async () => {
  const toasts = [];
  const { dirHandle } = createMockDirHandle({}, {
    failOnWrite: (name) => (
      name === 'b_x2.png' ? new DOMException('Disk quota exceeded', 'QuotaExceededError') : null
    ),
  });
  const { indexedDB, stored, deletedIds } = createMockIndexedDB([1, 2, 3]);

  const store = createMockStore({
    queue: [
      { id: 1, name: 'a.png', status: 'done', result: { blob: new Blob(['1']), filename: 'a_x2.png' } },
      { id: 2, name: 'b.png', status: 'done', result: { blob: new Blob(['2']), filename: 'b_x2.png' } },
      { id: 3, name: 'c.png', status: 'done', result: { blob: new Blob(['3']), filename: 'c_x2.png' } },
    ],
    models: [],
    settings: { fileConflictPolicy: 'rename' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: { showDirectoryPicker: async () => dirHandle },
    indexedDB,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    const ok = await actions.saveToFolder();
    await flushMicrotasks();

    assert.equal(ok, false);
    assert.deepEqual(deletedIds, [1]);
    assert.deepEqual([...stored].sort(), [2, 3]);
    assert.equal(toasts.length, 1);
    assert.equal(toasts[0].kind, 'warn');
    assert.match(toasts[0].msg, /Saved 1 image, 2 failed/);
    assert.equal(store.get().folderExport, null);
  });
});

test('saveToFolder prevents duplicate concurrent exports', async () => {
  let pickerCalls = 0;
  let releasePicker;
  const pickerPromise = new Promise(resolve => { releasePicker = resolve; });
  const { dirHandle } = createMockDirHandle();
  const { indexedDB } = createMockIndexedDB([1, 2]);
  const store = createMockStore({
    queue: [
      { id: 1, name: 'a.png', status: 'done', result: { blob: new Blob(['1']), filename: 'a.png' } },
      { id: 2, name: 'b.png', status: 'done', result: { blob: new Blob(['2']), filename: 'b.png' } },
    ],
    models: [],
    settings: { fileConflictPolicy: 'rename' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: {
      showDirectoryPicker: async () => {
        pickerCalls += 1;
        return pickerPromise;
      },
    },
    indexedDB,
  }, async () => {
    const actions = createActions({ runtime: {}, store, toast: () => {} });
    const first = actions.saveToFolder();
    const second = await actions.saveToFolder();
    assert.equal(second, false);
    assert.equal(pickerCalls, 1);
    releasePicker(dirHandle);
    assert.equal(await first, true);
  });
});

test('saveToFolder preserves nested subfolders, caches handles, and scopes conflicts per directory', async () => {
  for (const policy of ['rename', 'overwrite', 'skip']) {
    const toasts = [];
    const { dirHandle, files, writeLog, dirLookupLog } = createMockDirHandle();
    const { indexedDB } = createMockIndexedDB([1, 2, 3]);
    const blobA = new Blob(['a'], { type: 'image/png' });
    const blobB = new Blob(['b'], { type: 'image/png' });
    const blobC = new Blob(['c'], { type: 'image/png' });

    const store = createMockStore({
      queue: [
        { id: 1, name: 'photo.png', relativePath: '2025/a/photo.png', status: 'done', result: { blob: blobA, filename: 'photo_x2.png' } },
        { id: 2, name: 'photo.png', relativePath: '2025/b/photo.png', status: 'done', result: { blob: blobB, filename: 'photo_x2.png' } },
        { id: 3, name: 'banner.png', relativePath: '2025/a/banner.png', status: 'done', result: { blob: blobC, filename: 'banner_x2.png' } },
      ],
      models: [],
      settings: { fileConflictPolicy: policy },
      folderExport: null,
    });

    await withPatchedGlobals({
      window: { showDirectoryPicker: async () => dirHandle },
      indexedDB,
    }, async () => {
      const actions = createActions({
        runtime: {},
        store,
        toast: (msg, kind) => toasts.push({ msg, kind }),
      });
      const ok = await actions.saveToFolder();
      await flushMicrotasks();

      assert.equal(ok, true, `policy=${policy}`);
      assert.deepEqual(writeLog, [
        '2025/a/photo_x2.png',
        '2025/b/photo_x2.png',
        '2025/a/banner_x2.png',
      ]);
      // Shared parent '2025' and repeated '2025/a' are looked up only once.
      assert.deepEqual(dirLookupLog, ['2025', '2025/a', '2025/b']);
      assert.equal(files.get('2025/a/photo_x2.png'), blobA);
      assert.equal(files.get('2025/b/photo_x2.png'), blobB);
      assert.equal(files.get('2025/a/banner_x2.png'), blobC);
      assert.equal(toasts.length, 1);
      assert.equal(toasts[0].kind, 'success');
      assert.match(toasts[0].msg, /Saved 3 images across 2 folders/);
    });
  }
});

test('saveToFolder enforces rename, overwrite, and skip independently inside each subdirectory', async () => {
  const existingA = new Blob(['existing-a'], { type: 'image/png' });
  const existingB = new Blob(['existing-b'], { type: 'image/png' });
  const newA1 = new Blob(['new-a1'], { type: 'image/png' });
  const newA2 = new Blob(['new-a2'], { type: 'image/png' });
  const newB = new Blob(['new-b'], { type: 'image/png' });

  // rename: collision in a/ gets -2 while b/ writes cleanly with no cross-folder suffix
  {
    const toasts = [];
    const { dirHandle, files } = createMockDirHandle({ 'a/photo_x2.png': existingA });
    const { indexedDB } = createMockIndexedDB([1, 2, 3]);
    const store = createMockStore({
      queue: [
        { id: 1, name: 'photo.png', relativePath: 'a/photo.png', status: 'done', result: { blob: newA1, filename: 'photo_x2.png' } },
        { id: 2, name: 'photo.png', relativePath: 'a/photo.png', status: 'done', result: { blob: newA2, filename: 'photo_x2.png' } },
        { id: 3, name: 'photo.png', relativePath: 'b/photo.png', status: 'done', result: { blob: newB, filename: 'photo_x2.png' } },
      ],
      models: [],
      settings: { fileConflictPolicy: 'rename' },
      folderExport: null,
    });
    await withPatchedGlobals({
      window: { showDirectoryPicker: async () => dirHandle },
      indexedDB,
    }, async () => {
      const actions = createActions({ runtime: {}, store, toast: (msg, kind) => toasts.push({ msg, kind }) });
      assert.equal(await actions.saveToFolder(), true);
      assert.equal(files.get('a/photo_x2.png'), existingA);
      assert.equal(files.get('a/photo_x2-2.png'), newA1);
      assert.equal(files.get('a/photo_x2-3.png'), newA2);
      assert.equal(files.get('b/photo_x2.png'), newB);
      assert.match(toasts[0].msg, /Saved 3 images across 2 folders, 2 renamed/);
    });
  }

  // overwrite: replaces existing file in a/ without affecting b/
  {
    const toasts = [];
    const { dirHandle, files } = createMockDirHandle({
      'a/photo_x2.png': existingA,
      'b/photo_x2.png': existingB,
    });
    const { indexedDB } = createMockIndexedDB([1]);
    const store = createMockStore({
      queue: [
        { id: 1, name: 'photo.png', relativePath: 'a/photo.png', status: 'done', result: { blob: newA1, filename: 'photo_x2.png' } },
      ],
      models: [],
      settings: { fileConflictPolicy: 'overwrite' },
      folderExport: null,
    });
    await withPatchedGlobals({
      window: { showDirectoryPicker: async () => dirHandle },
      indexedDB,
    }, async () => {
      const actions = createActions({ runtime: {}, store, toast: (msg, kind) => toasts.push({ msg, kind }) });
      assert.equal(await actions.saveToFolder(), true);
      assert.equal(files.get('a/photo_x2.png'), newA1);
      assert.equal(files.get('b/photo_x2.png'), existingB);
    });
  }

  // skip: skips existing file in a/ while writing b/ and reports accurate counts
  {
    const toasts = [];
    const { dirHandle, files } = createMockDirHandle({ 'a/photo_x2.png': existingA });
    const { indexedDB } = createMockIndexedDB([1, 2]);
    const store = createMockStore({
      queue: [
        { id: 1, name: 'photo.png', relativePath: 'a/photo.png', status: 'done', result: { blob: newA1, filename: 'photo_x2.png' } },
        { id: 2, name: 'photo.png', relativePath: 'b/photo.png', status: 'done', result: { blob: newB, filename: 'photo_x2.png' } },
      ],
      models: [],
      settings: { fileConflictPolicy: 'skip' },
      folderExport: null,
    });
    await withPatchedGlobals({
      window: { showDirectoryPicker: async () => dirHandle },
      indexedDB,
    }, async () => {
      const actions = createActions({ runtime: {}, store, toast: (msg, kind) => toasts.push({ msg, kind }) });
      assert.equal(await actions.saveToFolder(), true);
      assert.equal(files.get('a/photo_x2.png'), existingA);
      assert.equal(files.get('b/photo_x2.png'), newB);
      assert.match(toasts[0].msg, /Saved 1 image, skipped 1 existing/);
    });
  }
});

test('saveToFolder sanitizes relativePath traversal and handles TypeMismatchError per item', async () => {
  const toasts = [];
  const { dirHandle, files } = createMockDirHandle({}, {
    failOnDirLookup: (path) => (
      path === 'blocked' ? new DOMException('File exists with same name as directory', 'TypeMismatchError') : null
    ),
  });
  const { indexedDB, deletedIds } = createMockIndexedDB([1, 2]);
  const blob1 = new Blob(['ok'], { type: 'image/png' });
  const blob2 = new Blob(['blocked'], { type: 'image/png' });

  const store = createMockStore({
    queue: [
      { id: 1, name: 'pic.png', relativePath: '../.././safe/../dir/pic.png', status: 'done', result: { blob: blob1, filename: 'pic_x2.png' } },
      { id: 2, name: 'x.png', relativePath: 'blocked/x.png', status: 'done', result: { blob: blob2, filename: 'x_x2.png' } },
    ],
    models: [],
    settings: { fileConflictPolicy: 'rename' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: { showDirectoryPicker: async () => dirHandle },
    indexedDB,
  }, async () => {
    const actions = createActions({ runtime: {}, store, toast: (msg, kind) => toasts.push({ msg, kind }) });
    const ok = await actions.saveToFolder();
    await flushMicrotasks();

    assert.equal(ok, false);
    assert.equal(files.get('safe/dir/pic_x2.png'), blob1);
    assert.deepEqual(deletedIds, [1]);
    assert.equal(toasts.length, 1);
    assert.equal(toasts[0].kind, 'warn');
    assert.match(toasts[0].msg, /Saved 1 image, 1 failed/);
  });
});

test('saveToFolder reports folder, renamed, and skipped counts in zh-CN locale', async () => {
  setActiveLocale('zh-CN');
  await loadLocale('zh-CN');
  try {
    const toasts = [];
    const { dirHandle } = createMockDirHandle({ 'a/photo_x2.png': new Blob(['old']) });
    const { indexedDB } = createMockIndexedDB([1, 2]);
    const store = createMockStore({
      queue: [
        { id: 1, name: 'photo.png', relativePath: 'a/photo.png', status: 'done', result: { blob: new Blob(['1']), filename: 'photo_x2.png' } },
        { id: 2, name: 'photo.png', relativePath: 'b/photo.png', status: 'done', result: { blob: new Blob(['2']), filename: 'photo_x2.png' } },
      ],
      models: [],
      settings: { fileConflictPolicy: 'rename' },
      folderExport: null,
    });

    await withPatchedGlobals({
      window: { showDirectoryPicker: async () => dirHandle },
      indexedDB,
    }, async () => {
      const actions = createActions({ runtime: {}, store, toast: (msg, kind) => toasts.push({ msg, kind }) });
      assert.equal(await actions.saveToFolder(), true);
      assert.equal(toasts.length, 1);
      assert.equal(toasts[0].msg, '已保存 2 张图像到 2 个文件夹，重命名 1 个');
    });
  } finally {
    setActiveLocale('en');
    await loadLocale('en');
  }
});

test('shouldShowFileConflicts gates visibility on folder export support and queue length', () => {
  assert.equal(shouldShowFileConflicts({ canExportFolder: false, queueLength: 0, exportingFolder: false }), false);
  assert.equal(shouldShowFileConflicts({ canExportFolder: false, queueLength: 4, exportingFolder: false }), false);
  assert.equal(shouldShowFileConflicts({ canExportFolder: true, queueLength: 0, exportingFolder: false }), false);
  assert.equal(shouldShowFileConflicts({ canExportFolder: true, queueLength: 1, exportingFolder: false }), false);
  assert.equal(shouldShowFileConflicts({ canExportFolder: true, queueLength: 2, exportingFolder: false }), true);
  assert.equal(shouldShowFileConflicts({ canExportFolder: false, queueLength: 1, exportingFolder: true }), true);
});

test('en and zh-CN locale tables include all folder export and file conflict keys', () => {
  const required = [
    ['stage', 'formatsHint'],
    ['inspector', 'fileConflicts'],
    ['inspector', 'fileConflictsHint'],
    ['inspector', 'conflictRename'],
    ['inspector', 'conflictOverwrite'],
    ['inspector', 'conflictSkip'],
    ['inspector', 'saveToFolder'],
    ['inspector', 'saveToFolderCount'],
    ['inspector', 'saveToFolderTitle'],
    ['inspector', 'saveToFolderProgress'],
    ['actions', 'folderExportSaved'],
    ['actions', 'folderExportSavedDetail'],
    ['actions', 'folderExportFoldersPart'],
    ['actions', 'folderExportRenamedPart'],
    ['actions', 'folderExportSkippedPart'],
    ['actions', 'folderExportSavedSkipped'],
    ['actions', 'folderExportAllSkipped'],
    ['actions', 'folderExportPartial'],
    ['actions', 'folderExportFailed'],
  ];
  for (const [section, key] of required) {
    assert.equal(typeof en[section]?.[key], 'string', `missing en.${section}.${key}`);
    assert.equal(typeof zhCN[section]?.[key], 'string', `missing zh-CN.${section}.${key}`);
    assert.ok(en[section][key].length > 0);
    assert.ok(zhCN[section][key].length > 0);
  }
});

test('saveToFolder snapshots dirHandle.keys() once per directory with zero conflict probes', async () => {
  for (const policy of ['rename', 'skip', 'overwrite']) {
    const files = new Map([
      ['photo_x2.png', new Blob(['old1'])],
      ['photo_x2-2.png', new Blob(['old2'])],
      ['sub/item_x2.png', new Blob(['old-sub'])],
    ]);
    let keysCalls = 0;
    let probeCalls = 0;

    function makeSnapshotHandle(prefix = '') {
      const fullPath = name => (prefix ? `${prefix}/${name}` : name);
      return {
        async *keys() {
          keysCalls += 1;
          const seen = new Set();
          for (const key of files.keys()) {
            const rel = prefix ? (key.startsWith(`${prefix}/`) ? key.slice(prefix.length + 1) : null) : key;
            if (!rel || rel.includes('/')) continue;
            if (!seen.has(rel)) {
              seen.add(rel);
              yield rel;
            }
          }
        },
        async getDirectoryHandle(name) {
          return makeSnapshotHandle(fullPath(name));
        },
        async getFileHandle(name, opts = {}) {
          const path = fullPath(name);
          if (!opts.create) {
            probeCalls += 1;
            if (!files.has(path)) throw new DOMException('NotFound', 'NotFoundError');
          }
          return {
            async createWritable() {
              let pending = null;
              return {
                async write(blob) { pending = blob; },
                async close() { files.set(path, pending); },
                async abort() {},
              };
            },
          };
        },
      };
    }

    const dirHandle = makeSnapshotHandle('');
    const { indexedDB } = createMockIndexedDB([1, 2, 3]);
    const store = createMockStore({
      queue: [
        { id: 1, name: 'photo.png', status: 'done', result: { blob: new Blob(['n1']), filename: 'photo_x2.png' } },
        { id: 2, name: 'photo.png', status: 'done', result: { blob: new Blob(['n2']), filename: 'photo_x2.png' } },
        { id: 3, name: 'item.png', relativePath: 'sub/item.png', status: 'done', result: { blob: new Blob(['n3']), filename: 'item_x2.png' } },
      ],
      models: [],
      settings: { fileConflictPolicy: policy },
      folderExport: null,
    });

    await withPatchedGlobals({
      window: { showDirectoryPicker: async () => dirHandle },
      indexedDB,
    }, async () => {
      const actions = createActions({ runtime: {}, store, toast: () => {} });
      const ok = await actions.saveToFolder();
      await flushMicrotasks();

      assert.equal(ok, true, `policy=${policy}`);
      assert.equal(probeCalls, 0, `policy=${policy} must issue zero create:false probes`);
      if (policy === 'overwrite') {
        assert.equal(keysCalls, 0, 'overwrite should not enumerate directory keys');
      } else {
        // Root dir + sub dir = 2 unique directories, enumerated once each.
        assert.equal(keysCalls, 2, `policy=${policy} should enumerate keys once per directory`);
      }
      if (policy === 'rename') {
        assert.equal(files.has('photo_x2-3.png'), true);
        assert.equal(files.has('photo_x2-4.png'), true);
        assert.equal(files.has('sub/item_x2-2.png'), true);
      } else if (policy === 'skip') {
        assert.equal(files.has('photo_x2-3.png'), false);
        assert.equal(files.has('sub/item_x2-2.png'), false);
      }
    });
  }
});

test('saveToFolder runs bounded parallel writes and deletes written IDs in a single IndexedDB open and transaction', async () => {
  const N = 10;
  let inFlight = 0;
  let maxInFlight = 0;
  let idbOpenCalls = 0;
  let idbTxCalls = 0;
  const deletedIds = [];
  const stored = new Set(Array.from({ length: N }, (_, i) => i + 1));

  const dirHandle = {
    async *keys() {},
    async getFileHandle() {
      return {
        async createWritable() {
          return {
            async write() {
              inFlight += 1;
              if (inFlight > maxInFlight) maxInFlight = inFlight;
              await new Promise(resolve => globalThis.setTimeout(resolve, 15));
              inFlight -= 1;
            },
            async close() {},
            async abort() {},
          };
        },
      };
    },
  };

  const indexedDB = {
    open() {
      idbOpenCalls += 1;
      const req = {};
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          transaction() {
            idbTxCalls += 1;
            const tx = {
              objectStore(storeName) {
                return {
                  delete(id) {
                    if (storeName === 'items_meta') {
                      stored.delete(id);
                      deletedIds.push(id);
                    }
                  },
                };
              },
            };
            queueMicrotask(() => tx.oncomplete?.());
            return tx;
          },
          close() {},
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  const store = createMockStore({
    queue: Array.from({ length: N }, (_, i) => ({
      id: i + 1,
      name: `img_${i + 1}.png`,
      status: 'done',
      result: { blob: new Blob([`data-${i + 1}`]), filename: `img_${i + 1}.png` },
    })),
    models: [],
    settings: { fileConflictPolicy: 'rename' },
    folderExport: null,
  });

  await withPatchedGlobals({
    window: { showDirectoryPicker: async () => dirHandle },
    indexedDB,
  }, async () => {
    const actions = createActions({ runtime: {}, store, toast: () => {} });
    const ok = await actions.saveToFolder();
    await flushMicrotasks();

    assert.equal(ok, true);
    assert.ok(maxInFlight > 1, `expected parallel writes (maxInFlight=${maxInFlight})`);
    assert.ok(
      maxInFlight <= DEFAULT_FOLDER_EXPORT_CONCURRENCY,
      `expected bounded concurrency <= ${DEFAULT_FOLDER_EXPORT_CONCURRENCY}, got ${maxInFlight}`,
    );
    assert.equal(idbOpenCalls, 1, 'IndexedDB should be opened once');
    assert.equal(idbTxCalls, 1, 'deleteWorkspaceItems should run a single transaction');
    assert.equal(deletedIds.length, N);
    assert.equal(stored.size, 0);

    // Progress must be strictly monotonic from 1..N and end with null.
    assert.equal(store.history[store.history.length - 1], null);
    const activeTicks = store.history.slice(0, -1);
    assert.equal(activeTicks.length, N);
    for (let i = 0; i < activeTicks.length; i += 1) {
      assert.deepEqual(activeTicks[i], { active: true, current: i + 1, total: N });
    }
  });
});

test('saveToFolder stops scheduling new writes on fatal errors, aborts failed streams, and retains unwritten IDs', async () => {
  for (const errorName of ['QuotaExceededError', 'NotAllowedError', 'SecurityError', 'AbortError']) {
    const toasts = [];
    const startedFiles = [];
    const abortedFiles = [];
    const { indexedDB, stored, deletedIds } = createMockIndexedDB([1, 2, 3, 4, 5, 6]);

    const dirHandle = {
      async *keys() {},
      async getFileHandle(name) {
        startedFiles.push(name);
        return {
          async createWritable() {
            return {
              async write() {
                if (name === 'img_2.png') {
                  await new Promise(resolve => globalThis.setTimeout(resolve, 10));
                  throw new DOMException(`Fatal ${errorName}`, errorName);
                }
                if (name === 'img_1.png') {
                  await new Promise(resolve => globalThis.setTimeout(resolve, 2));
                  return;
                }
                await new Promise(resolve => globalThis.setTimeout(resolve, 25));
              },
              async close() {},
              async abort() {
                abortedFiles.push(name);
              },
            };
          },
        };
      },
    };

    const store = createMockStore({
      queue: Array.from({ length: 6 }, (_, i) => ({
        id: i + 1,
        name: `img_${i + 1}.png`,
        status: 'done',
        result: { blob: new Blob([`${i + 1}`]), filename: `img_${i + 1}.png` },
      })),
      models: [],
      settings: { fileConflictPolicy: 'rename' },
      folderExport: null,
    });

    await withPatchedGlobals({
      window: { showDirectoryPicker: async () => dirHandle },
      indexedDB,
    }, async () => {
      const actions = createActions({
        runtime: {},
        store,
        toast: (msg, kind) => toasts.push({ msg, kind }),
        folderExportConcurrency: 2,
      });
      const ok = await actions.saveToFolder();
      await flushMicrotasks();

      assert.equal(ok, false, `errorName=${errorName}`);
      assert.equal(abortedFiles.includes('img_2.png'), true, `failed stream must abort (${errorName})`);
      // Items 4, 5, 6 must never have started once item 2 threw a fatal error.
      assert.equal(startedFiles.includes('img_4.png'), false, `img_4 should not start (${errorName})`);
      assert.equal(startedFiles.includes('img_5.png'), false, `img_5 should not start (${errorName})`);
      assert.equal(startedFiles.includes('img_6.png'), false, `img_6 should not start (${errorName})`);
      // img_1 succeeded and was forgotten; all unwritten IDs remain persisted.
      assert.deepEqual(deletedIds, [1], `only written id should be deleted (${errorName})`);
      assert.deepEqual([...stored].sort((a, b) => a - b), [2, 3, 4, 5, 6]);
      assert.equal(toasts.length, 1);
      assert.equal(toasts[0].kind, 'warn');
      assert.match(toasts[0].msg, /Saved 1 image, 5 failed/);
    });
  }
});

test('inspector updates folderExport progress in O(1) without scanning queue while folderExport.active stays true', async () => {
  class FakeNode {}
  class FakeTextNode extends FakeNode {
    constructor(value) {
      super();
      this.textContent = value;
    }
  }
  class FakeClassList {
    constructor() { this.set = new Set(); }
    add(...cls) { for (const c of cls) this.set.add(c); }
    remove(...cls) { for (const c of cls) this.set.delete(c); }
    toggle(c, force) {
      const next = force === undefined ? !this.set.has(c) : Boolean(force);
      if (next) this.set.add(c);
      else this.set.delete(c);
      return next;
    }
    contains(c) { return this.set.has(c); }
  }
  class FakeElement extends FakeNode {
    constructor(tag = 'div') {
      super();
      this.tagName = tag.toUpperCase();
      this.children = [];
      this.attributes = new Map();
      this.dataset = {};
      this.style = { setProperty() {} };
      this.classList = new FakeClassList();
      this.hidden = false;
      this.disabled = false;
      this.title = '';
      this.className = '';
      this.value = '';
      this.textContent = '';
    }
    append(...nodes) { this.children.push(...nodes); }
    replaceChildren(...nodes) { this.children = [...nodes]; }
    addEventListener() {}
    removeEventListener() {}
    setAttribute(k, v) { this.attributes.set(k, String(v)); }
    getAttribute(k) { return this.attributes.get(k) ?? null; }
    removeAttribute(k) { this.attributes.delete(k); }
    cloneNode() { return new FakeElement(this.tagName); }
    querySelector(sel) {
      if (sel.startsWith('.')) return findByClass(this, sel.slice(1));
      return null;
    }
    querySelectorAll() { return []; }
    focus() {}
    remove() {}
  }

  function findByClass(root, cls) {
    if (root.className && root.className.split(/\s+/).includes(cls)) return root;
    for (const child of root.children ?? []) {
      const found = findByClass(child, cls);
      if (found) return found;
    }
    return null;
  }

  const fakeDoc = {
    activeElement: null,
    body: new FakeElement('body'),
    createElement(tag) {
      if (tag === 'template') {
        return { innerHTML: '', content: { firstChild: new FakeElement('svg') } };
      }
      return new FakeElement(tag);
    },
    createTextNode(value) { return new FakeTextNode(value); },
    addEventListener() {},
    removeEventListener() {},
  };

  await withPatchedGlobals({
    Node: FakeNode,
    ResizeObserver: class { observe() {} disconnect() {} },
    requestAnimationFrame: () => 0,
    cancelAnimationFrame: () => {},
    document: fakeDoc,
    window: {
      showDirectoryPicker: async () => ({}),
      addEventListener() {},
      removeEventListener() {},
      matchMedia: () => ({ matches: false, addEventListener() {}, removeEventListener() {} }),
    },
  }, async () => {
    const { mountInspector } = await import('../src/ui/inspector.js');

    let queueScanCount = 0;
    const rawQueue = Array.from({ length: 5 }, (_, i) => ({
      id: i + 1,
      name: `img_${i + 1}.png`,
      status: 'done',
      probe: { width: 512, height: 512, format: 'png' },
      result: { blob: new Blob(['ok']), filename: `img_${i + 1}_x2.png` },
    }));
    const trackedQueue = new Proxy(rawQueue, {
      get(target, prop, receiver) {
        if (prop === 'filter' || prop === 'find') {
          queueScanCount += 1;
        }
        const val = Reflect.get(target, prop, receiver);
        return typeof val === 'function' ? val.bind(target) : val;
      },
    });

    const store = createStore({
      ...createInitialState(),
      locale: 'en',
      capsLoading: false,
      caps: { webgpu: { available: true, features: {} }, wasm: { available: true, features: { threads: 4 } } },
      models: [{ name: 'Real-ESRGAN', scale: 2, installed: true }],
      modelsLoading: false,
      queue: trackedQueue,
      activeId: 1,
      running: false,
      folderExport: null,
    });

    const host = new FakeElement('aside');
    mountInspector({
      host,
      store,
      actions: {
        setSettings: () => {},
        saveToFolder: () => {},
        downloadZip: () => {},
        downloadItem: () => {},
        copyItem: () => {},
        run: () => {},
        cancel: () => {},
        selectModel: () => {},
        downloadModel: () => {},
        cancelDownload: () => {},
        dismissDownloadError: () => {},
        setMirror: () => {},
      },
    });

    const folderBtn = findByClass(host, 'btn-folder');
    const folderLabel = findByClass(folderBtn, 'truncate');
    assert.ok(folderBtn, 'folderBtn should be rendered');
    assert.ok(folderLabel, 'folderLabel should be rendered');

    // Initial transition into active folder export runs full render.
    store.set({ folderExport: { active: true, current: 1, total: 5 } });
    assert.equal(folderBtn.disabled, true);
    assert.equal(folderLabel.textContent, 'Saving 1/5…');
    assert.equal(folderBtn.title, 'Saving 1/5…');

    // Subsequent progress ticks while active stays true must take the O(1) fast path.
    queueScanCount = 0;
    for (let current = 2; current <= 5; current += 1) {
      store.set({ folderExport: { active: true, current, total: 5 } });
      assert.equal(folderLabel.textContent, `Saving ${current}/5…`);
      assert.equal(folderBtn.title, `Saving ${current}/5…`);
    }
    assert.equal(queueScanCount, 0, 'progress ticks must not run queue.filter or queue.find');

    // Ending folder export re-enables the button and restores the idle label.
    store.set({ folderExport: null });
    assert.equal(folderBtn.disabled, false);
    assert.equal(folderLabel.textContent, 'Save to Folder (5)');
  });
});
