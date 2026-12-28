import assert from 'node:assert/strict';
import test from 'node:test';

import {
  canSaveToFolder,
  createActions,
  resolveFolderFilename,
  shouldShowFileConflicts,
} from '../src/actions.js';
import {
  appendFilenameSuffix,
  sanitizeFilename,
} from '../src/runtime/image-io.js';
import { createInitialState, persist } from '../src/store.js';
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
