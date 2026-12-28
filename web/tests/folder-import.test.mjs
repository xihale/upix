import assert from 'node:assert/strict';
import test from 'node:test';

import {
  buildZipEntryName,
  dedupeArchivePath,
  extractDroppedFiles,
  getRelativeDir,
  isIgnoredMetadataFile,
  sanitizeRelativePath,
} from '../src/ui/folder-import.js';
import { createZipBlob } from '../src/runtime/zip-utils.js';
import { createActions } from '../src/actions.js';
import { loadLocale, setActiveLocale } from '../src/i18n/index.js';
import en from '../src/i18n/locales/en.js';
import zhCN from '../src/i18n/locales/zh-CN.js';

const { Blob, TextDecoder, queueMicrotask, setTimeout } = globalThis;
setActiveLocale('en');
await loadLocale('en');

function makeFile(name, bytes = [0x89, 0x50, 0x4e, 0x47], type = 'image/png', webkitRelativePath = '') {
  const blob = new Blob([new Uint8Array(bytes)], { type });
  Object.defineProperty(blob, 'name', { value: name, configurable: true });
  if (webkitRelativePath) {
    Object.defineProperty(blob, 'webkitRelativePath', { value: webkitRelativePath, configurable: true });
  }
  return blob;
}

function makeFileEntry(name, fullPath, file) {
  return {
    isFile: true,
    isDirectory: false,
    name,
    fullPath,
    file(onSuccess) {
      onSuccess(file);
    },
  };
}

function makeDirectoryEntry(name, fullPath, children, chunkSize = 100) {
  return {
    isFile: false,
    isDirectory: true,
    name,
    fullPath,
    createReader() {
      let offset = 0;
      return {
        readEntries(onSuccess) {
          if (offset >= children.length) {
            onSuccess([]);
            return;
          }
          const slice = children.slice(offset, offset + chunkSize);
          offset += slice.length;
          onSuccess(slice);
        },
      };
    },
  };
}

/** Parse raw entry filenames directly from a ZIP archive's Central Directory. */
async function readZipEntryNames(zipBlob) {
  const bytes = new Uint8Array(await zipBlob.arrayBuffer());
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  let eocdOffset = -1;
  for (let pos = bytes.byteLength - 22; pos >= 0; pos -= 1) {
    if (view.getUint32(pos, true) === 0x06054b50) {
      eocdOffset = pos;
      break;
    }
  }
  assert.ok(eocdOffset >= 0, 'ZIP EOCD header not found');
  const totalEntries = view.getUint16(eocdOffset + 10, true);
  let ptr = view.getUint32(eocdOffset + 16, true);
  const decoder = new TextDecoder('utf-8');
  const names = [];
  for (let i = 0; i < totalEntries; i += 1) {
    assert.equal(view.getUint32(ptr, true), 0x02014b50);
    const nameLen = view.getUint16(ptr + 28, true);
    const extraLen = view.getUint16(ptr + 30, true);
    const commentLen = view.getUint16(ptr + 32, true);
    names.push(decoder.decode(bytes.subarray(ptr + 46, ptr + 46 + nameLen)));
    ptr += 46 + nameLen + extraLen + commentLen;
  }
  return names;
}

function createMockStore(initial) {
  let state = initial;
  return {
    get: () => state,
    set: patch => {
      const next = typeof patch === 'function' ? patch(state) : patch;
      state = { ...state, ...next };
    },
  };
}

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
      if (desc) Object.defineProperty(globalThis, key, desc);
      else delete globalThis[key];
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

test('sanitizeRelativePath normalizes slashes and strips leading slashes and traversal segments', () => {
  assert.equal(sanitizeRelativePath('/sprites/hero/idle.png'), 'sprites/hero/idle.png');
  assert.equal(sanitizeRelativePath('sprites\\hero\\idle.png'), 'sprites/hero/idle.png');
  assert.equal(sanitizeRelativePath('../../evil/../sub/./photo.jpg'), 'evil/sub/photo.jpg');
  assert.equal(sanitizeRelativePath('///..///'), '');
  assert.equal(sanitizeRelativePath(''), '');
  assert.equal(getRelativeDir('sprites/hero/idle.png'), 'sprites/hero');
  assert.equal(getRelativeDir('idle.png'), '');
});

test('buildZipEntryName and dedupeArchivePath preserve subfolders and ignore dots in folder names', () => {
  assert.equal(buildZipEntryName('sprites/hero/idle.png', 'idle_model_x2.png'), 'sprites/hero/idle_model_x2.png');
  assert.equal(buildZipEntryName('', 'photo_model_x2.png'), 'photo_model_x2.png');
  assert.equal(buildZipEntryName('/../../a\\b/cat.png', '../cat_x2.png'), 'a/b/cat_x2.png');

  const used = new Set();
  assert.equal(dedupeArchivePath('v1.0/sprite', used, '-'), 'v1.0/sprite');
  assert.equal(dedupeArchivePath('v1.0/sprite', used, '-'), 'v1.0/sprite-2');
  assert.equal(dedupeArchivePath('v1.0/sprite', used, '-'), 'v1.0/sprite-3');
  assert.equal(dedupeArchivePath('a/photo.png', used, '-'), 'a/photo.png');
  assert.equal(dedupeArchivePath('b/photo.png', used, '-'), 'b/photo.png');
  assert.equal(dedupeArchivePath('a/photo.png', used, '-'), 'a/photo-2.png');
});

test('isIgnoredMetadataFile filters hidden OS metadata files without hiding normal images', () => {
  assert.equal(isIgnoredMetadataFile({ name: '.DS_Store' }), true);
  assert.equal(isIgnoredMetadataFile({ name: 'Thumbs.db' }), true);
  assert.equal(isIgnoredMetadataFile({ name: 'desktop.ini' }), true);
  assert.equal(isIgnoredMetadataFile({ name: '._hero.png' }), true);
  assert.equal(isIgnoredMetadataFile({ name: 'hero.png' }), false);
  assert.equal(isIgnoredMetadataFile({ name: 'notes.txt' }), false);
});

test('extractDroppedFiles paginates readEntries past 100 entries across nested folders and yields', async () => {
  const leafEntries = [];
  for (let i = 0; i < 120; i += 1) {
    const name = `img_${String(i).padStart(3, '0')}.png`;
    leafEntries.push(makeFileEntry(name, `/root/sub/deep/${name}`, makeFile(name)));
  }
  const deepDir = makeDirectoryEntry('deep', '/root/sub/deep', leafEntries, 100);

  const subEntries = [deepDir];
  for (let i = 0; i < 110; i += 1) {
    const name = `mid_${String(i).padStart(3, '0')}.jpg`;
    subEntries.push(makeFileEntry(name, `/root/sub/${name}`, makeFile(name, [0xff, 0xd8], 'image/jpeg')));
  }
  const subDir = makeDirectoryEntry('sub', '/root/sub', subEntries, 100);

  const rootEntries = [
    subDir,
    makeFileEntry('top.webp', '/root/top.webp', makeFile('top.webp', [0x52, 0x49], 'image/webp')),
  ];
  const rootDir = makeDirectoryEntry('root', '/root', rootEntries, 100);

  let yields = 0;
  const dataTransfer = {
    items: [{ webkitGetAsEntry: () => rootDir }],
    files: [],
  };

  const result = await extractDroppedFiles(dataTransfer, {
    yieldFn: async () => { yields += 1; },
    yieldEvery: 50,
  });

  assert.equal(result.fromDirectory, true);
  assert.equal(result.files.length, 231);
  assert.ok(yields > 0, 'Expected main-thread yields during large directory traversal');
  assert.equal(result.files[0].relativePath, 'root/sub/deep/img_000.png');
  assert.equal(result.files[119].relativePath, 'root/sub/deep/img_119.png');
  assert.equal(result.files[230].relativePath, 'root/top.webp');
});

test('extractDroppedFiles falls back to dataTransfer.files when webkitGetAsEntry is unavailable', async () => {
  const f1 = makeFile('cat.png');
  const f2 = makeFile('dog.png', [0x89, 0x50], 'image/png', 'pets/dog.png');
  const result = await extractDroppedFiles({ files: [f1, f2] });
  assert.equal(result.fromDirectory, false);
  assert.equal(result.files.length, 2);
  assert.equal(result.files[0].relativePath, '');
  assert.equal(result.files[1].relativePath, 'pets/dog.png');
});

test('addFiles preserves relativePath, skips OS metadata without warning, and warns on empty folders', async () => {
  const toasts = [];
  const store = createMockStore({
    queue: [],
    activeId: null,
    models: [],
    settings: {},
  });
  const runtime = {
    probeImage: async () => ({ width: 32, height: 32, format: 'png', srMarker: null }),
  };

  const actions = createActions({
    runtime,
    store,
    toast: (msg, kind) => toasts.push({ msg, kind }),
  });

  // Folder with images + OS metadata produces zero unsupported-file warnings.
  await actions.addFiles([
    makeFile('a.png', [0x89, 0x50], 'image/png', 'album/sub/a.png'),
    makeFile('.DS_Store', [0x00], '', 'album/.DS_Store'),
    makeFile('Thumbs.db', [0x00], '', 'album/sub/Thumbs.db'),
  ], { fromDirectory: true });

  assert.equal(store.get().queue.length, 1);
  assert.equal(store.get().queue[0].relativePath, 'album/sub/a.png');
  assert.equal(toasts.length, 0);

  // Empty folder shows empty-folder info toast.
  await actions.addFiles([
    makeFile('.DS_Store', [0x00], '', 'empty/.DS_Store'),
  ], { fromDirectory: true });

  assert.equal(toasts.length, 1);
  assert.equal(toasts[0].kind, 'info');
  assert.equal(toasts[0].msg, en.actions.emptyFolder);

  // Actual unsupported non-image file triggers ignoredFiles warning toast.
  await actions.addFiles([
    makeFile('readme.txt', [0x48, 0x69], 'text/plain', 'album/readme.txt'),
  ], { fromDirectory: true });

  assert.equal(toasts.length, 2);
  assert.equal(toasts[1].kind, 'warn');
});

test('downloadZip and createZipBlob preserve sanitized subfolder paths and deduplicate collisions', async () => {
  const capturedDownloads = [];
  const store = createMockStore({
    queue: [
      {
        id: 1,
        name: 'hero.png',
        relativePath: 'sprites/setA/hero.png',
        status: 'done',
        result: {
          filename: 'hero_upix_x2.png',
          blob: new Blob([new Uint8Array([1, 2, 3])], { type: 'image/png' }),
        },
      },
      {
        id: 2,
        name: 'hero.png',
        relativePath: 'sprites/setB/hero.png',
        status: 'done',
        result: {
          filename: 'hero_upix_x2.png',
          blob: new Blob([new Uint8Array([4, 5, 6])], { type: 'image/png' }),
        },
      },
      {
        id: 3,
        name: 'hero.jpg',
        relativePath: 'sprites/setA/hero.jpg',
        status: 'done',
        result: {
          filename: 'hero_upix_x2.png',
          blob: new Blob([new Uint8Array([7, 8, 9])], { type: 'image/png' }),
        },
      },
      {
        id: 4,
        name: 'flat.png',
        relativePath: '',
        status: 'done',
        result: {
          filename: 'flat_upix_x2.png',
          blob: new Blob([new Uint8Array([10, 11])], { type: 'image/png' }),
        },
      },
      {
        id: 5,
        name: 'flat.png',
        relativePath: '',
        status: 'done',
        result: {
          filename: 'flat_upix_x2.png',
          blob: new Blob([new Uint8Array([12, 13])], { type: 'image/png' }),
        },
      },
    ],
    activeId: 1,
    models: [],
    settings: {},
  });

  const actions = createActions({
    runtime: {
      buildZipArchive: entries => createZipBlob(entries),
    },
    store,
    toast: () => {},
  });

  // Intercept downloadBlob via document.createElement('a') + URL.createObjectURL.
  let savedBlob = null;
  await withPatchedGlobals({
    document: {
      body: { append() {} },
      createElement: () => ({
        setAttribute(k, v) { this[k] = v; },
        click() { capturedDownloads.push(this.download); },
        remove() {},
      }),
    },
    URL: {
      createObjectURL: blob => { savedBlob = blob; return 'blob:mock-zip'; },
      revokeObjectURL: () => {},
    },
    setTimeout: () => 0,
  }, async () => {
    await actions.downloadZip();
  });

  assert.equal(capturedDownloads.length, 1);
  assert.ok(savedBlob, 'Expected ZIP Blob to be generated');
  const entryNames = await readZipEntryNames(savedBlob);
  assert.deepEqual(entryNames, [
    'sprites/setA/hero_upix_x2.png',
    'sprites/setB/hero_upix_x2.png',
    'sprites/setA/hero_upix_x2-2.png',
    'flat_upix_x2.png',
    'flat_upix_x2-2.png',
  ]);
});

test('createZipBlob directly sanitizes unsafe paths and deduplicates colliding paths', async () => {
  const zip = await createZipBlob([
    { name: '/../../evil\\sub/a.png', bytes: new Uint8Array([1]) },
    { name: 'evil/sub/a.png', bytes: new Uint8Array([2]) },
    { name: 'v1.0/sprite', bytes: new Uint8Array([3]) },
    { name: 'v1.0/sprite', bytes: new Uint8Array([4]) },
  ]);
  const names = await readZipEntryNames(zip);
  assert.deepEqual(names, [
    'evil/sub/a.png',
    'evil/sub/a_2.png',
    'v1.0/sprite',
    'v1.0/sprite_2',
  ]);
});

test('workspace persistence round-trips relativePath through IndexedDB', async () => {
  const stores = new Map([
    ['items_meta', new Map()],
    ['items_inputs', new Map()],
    ['items_outputs', new Map()],
  ]);
  const dbRecords = stores.get('items_meta');
  const mockIndexedDb = {
    open() {
      const req = {};
      queueMicrotask(() => {
        const db = {
          objectStoreNames: { contains: name => stores.has(name) },
          transaction() {
            let pendingCursors = 0;
            let bodyDone = false;
            let completed = false;
            const maybeComplete = () => {
              if (completed || !bodyDone || pendingCursors > 0) return;
              completed = true;
              queueMicrotask(() => tx.oncomplete?.());
            };
            const tx = {
              objectStore(storeName) {
                const storeMap = stores.get(storeName) ?? new Map();
                return {
                  put(rec) { storeMap.set(rec.id, rec); },
                  delete(id) { storeMap.delete(id); },
                  clear() { storeMap.clear(); },
                  openCursor() {
                    const cursorReq = {};
                    const values = [...storeMap.values()];
                    let idx = 0;
                    pendingCursors += 1;
                    const emit = () => {
                      if (idx < values.length) {
                        cursorReq.onsuccess?.({
                          target: {
                            result: {
                              value: values[idx],
                              continue() {
                                idx += 1;
                                queueMicrotask(emit);
                              },
                            },
                          },
                        });
                      } else {
                        cursorReq.onsuccess?.({ target: { result: null } });
                        pendingCursors -= 1;
                        maybeComplete();
                      }
                    };
                    queueMicrotask(emit);
                    return cursorReq;
                  },
                };
              },
            };
            queueMicrotask(() => {
              bodyDone = true;
              maybeComplete();
            });
            return tx;
          },
          close() {},
        };
        req.result = db;
        req.onsuccess?.();
      });
      return req;
    },
  };

  await withPatchedGlobals({ indexedDB: mockIndexedDb }, async () => {
    const store1 = createMockStore({ queue: [], activeId: null, models: [], settings: {} });
    const runtime = {
      init: async () => {},
      probeImage: async () => ({ width: 16, height: 16, format: 'png', srMarker: null }),
      getCapabilities: async () => ({ wasm: { available: true } }),
      listModels: async () => ({ models: [] }),
    };
    const actions1 = createActions({ runtime, store: store1, toast: () => {} });
    await actions1.addFiles([
      makeFile('tile.png', [0x89, 0x50], 'image/png', 'maps/level1/tile.png'),
    ], { fromDirectory: true });

    // Wait a tick for the serialized IndexedDB write queue to flush.
    await new Promise(resolve => setTimeout(resolve, 20));
    assert.equal(dbRecords.size, 1);
    assert.equal([...dbRecords.values()][0].relativePath, 'maps/level1/tile.png');

    // Simulate page reload with a fresh store + actions instance.
    const store2 = createMockStore({ queue: [], activeId: null, models: [], settings: { backend: 'auto' } });
    const actions2 = createActions({ runtime, store: store2, toast: () => {} });
    await actions2.init();

    assert.equal(store2.get().queue.length, 1);
    assert.equal(store2.get().queue[0].relativePath, 'maps/level1/tile.png');
  });
});

test('en and zh-CN locales include all folder import strings', () => {
  for (const table of [en, zhCN]) {
    assert.ok(table.stage.dropTitle);
    assert.ok(table.stage.selectFolder);
    assert.ok(table.stage.formatsHint);
    assert.ok(table.queue.addFolder);
    assert.ok(table.actions.emptyFolder);
  }
});
