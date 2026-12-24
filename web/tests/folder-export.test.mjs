import assert from 'node:assert/strict';
import test from 'node:test';

import {
  canSaveToFolder,
  createActions,
  resolveFolderFilename,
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
              objectStore() {
                return {
                  delete(id) {
                    stored.delete(id);
                    deletedIds.push(id);
                  },
                  put(record) {
                    stored.add(record.id);
                  },
                  clear() {
                    stored.clear();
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

function createMockDirHandle(initialFiles = {}, { failOnWrite = null, failOnLookup = null } = {}) {
  const files = new Map(Object.entries(initialFiles));
  const writeLog = [];

  const dirHandle = {
    async getFileHandle(name, opts = {}) {
      if (failOnLookup) {
        const err = failOnLookup(name, opts);
        if (err) throw err;
      }
      if (!opts.create) {
        if (!files.has(name)) {
          throw new DOMException(`File not found: ${name}`, 'NotFoundError');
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
                const err = failOnWrite(name, blob, writeLog.length);
                if (err) throw err;
              }
              pending = blob;
            },
            async close() {
              if (!aborted) {
                files.set(name, pending);
                writeLog.push(name);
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

  return { dirHandle, files, writeLog };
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

test('en and zh-CN locale tables include all folder export and file conflict keys', () => {
  const required = [
    ['inspector', 'fileConflicts'],
    ['inspector', 'conflictRename'],
    ['inspector', 'conflictOverwrite'],
    ['inspector', 'conflictSkip'],
    ['inspector', 'saveToFolder'],
    ['inspector', 'saveToFolderCount'],
    ['inspector', 'saveToFolderTitle'],
    ['inspector', 'saveToFolderProgress'],
    ['actions', 'folderExportSaved'],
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
