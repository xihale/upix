import assert from 'node:assert/strict';
import test from 'node:test';
import { setTimeout as delay } from 'node:timers/promises';

import { createActions } from '../src/actions.js';
import { loadLocale, setActiveLocale } from '../src/i18n/index.js';
import {
  clearWorkspaceItems,
  deleteWorkspaceItems,
  getWorkspaceBlobs,
  loadWorkspaceBootData,
  loadWorkspaceItems,
  putWorkspaceThumb,
} from '../src/runtime/workspace-store.js';
import { createStore } from '../src/store.js';
import { inferInputFormat } from '../src/ui/format.js';

const { Blob, clearTimeout, queueMicrotask, setTimeout } = globalThis;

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

function makeFile(name, bytes = [0x89, 0x50, 0x4e, 0x47], type = 'image/png') {
  const blob = new Blob([new Uint8Array(bytes)], { type });
  Object.defineProperty(blob, 'name', { value: name, configurable: true });
  return blob;
}

function createFakeUrl() {
  let seq = 0;
  const created = new Map();
  const revoked = [];
  return {
    created,
    revoked,
    URL: {
      createObjectURL(blob) {
        seq += 1;
        const url = `blob:lazy-${seq}`;
        created.set(url, blob);
        return url;
      },
      revokeObjectURL(url) {
        revoked.push(url);
      },
    },
  };
}

function createTrackedIdb({
  version: initialVersion = 0,
  initialStores = null,
  failThumbPut = false,
  delayGet = null,
} = {}) {
  const stores = new Map();
  let dbVersion = initialVersion;
  if (initialStores) {
    for (const [name, entries] of Object.entries(initialStores)) {
      const map = new Map();
      for (const rec of entries) map.set(rec.id, rec);
      stores.set(name, map);
    }
  }
  const transactions = [];

  function makeStoreHandle(name, txLog, trackPending, tx) {
    const getMap = () => {
      const map = stores.get(name);
      if (!map) throw new Error(`Object store "${name}" does not exist`);
      return map;
    };
    return {
      get(id) {
        txLog?.ops.push({ store: name, type: 'get', id });
        const getReq = {};
        const done = trackPending();
        const finish = () => {
          const val = getMap().get(id);
          getReq.result = val;
          getReq.onsuccess?.({ target: { result: val } });
          done();
        };
        if (delayGet) {
          delayGet(name, id).then(finish, finish);
        } else {
          queueMicrotask(finish);
        }
        return getReq;
      },
      put(rec) {
        txLog?.ops.push({ store: name, type: 'put', id: rec.id, rec });
        if (name === 'items_thumbs' && failThumbPut) {
          const err = new Error('QuotaExceededError');
          err.name = 'QuotaExceededError';
          tx.error = err;
          throw err;
        }
        getMap().set(rec.id, rec);
      },
      delete(id) {
        txLog?.ops.push({ store: name, type: 'delete', id });
        getMap().delete(id);
      },
      clear() {
        txLog?.ops.push({ store: name, type: 'clear' });
        getMap().clear();
      },
      openCursor() {
        txLog?.ops.push({ store: name, type: 'cursor' });
        const cursorReq = {};
        const values = [...getMap().values()];
        let idx = 0;
        const done = trackPending();
        const emit = () => {
          if (idx < values.length) {
            const cursor = {
              value: values[idx],
              continue() {
                idx += 1;
                queueMicrotask(emit);
              },
            };
            cursorReq.result = cursor;
            cursorReq.onsuccess?.({ target: { result: cursor } });
          } else {
            cursorReq.result = null;
            cursorReq.onsuccess?.({ target: { result: null } });
            done();
          }
        };
        queueMicrotask(emit);
        return cursorReq;
      },
    };
  }

  const indexedDB = {
    open(_name, requestedVersion = 1) {
      const req = {};
      queueMicrotask(() => {
        const db = {
          get version() { return dbVersion; },
          objectStoreNames: { contains: storeName => stores.has(storeName) },
          createObjectStore(storeName) {
            if (!stores.has(storeName)) stores.set(storeName, new Map());
            return makeStoreHandle(storeName, null, () => () => {}, {});
          },
          deleteObjectStore(storeName) {
            stores.delete(storeName);
          },
          onclose: null,
          onversionchange: null,
          transaction(storeNames, mode) {
            const names = Array.isArray(storeNames) ? [...storeNames] : [storeNames];
            for (const storeName of names) {
              if (!stores.has(storeName)) throw new Error(`Object store "${storeName}" not found`);
            }
            const txLog = { storeNames: names, mode, ops: [] };
            transactions.push(txLog);
            let pending = 0;
            let bodyDone = false;
            let completed = false;
            const maybeComplete = () => {
              if (completed || !bodyDone || pending > 0) return;
              completed = true;
              queueMicrotask(() => tx.oncomplete?.());
            };
            const trackPending = () => {
              pending += 1;
              return () => {
                pending -= 1;
                maybeComplete();
              };
            };
            const tx = {
              oncomplete: null,
              onabort: null,
              onerror: null,
              error: null,
              abort() {
                completed = true;
                queueMicrotask(() => tx.onabort?.());
              },
              objectStore(storeName) {
                if (!names.includes(storeName)) {
                  throw new Error(`Object store "${storeName}" not in transaction scope`);
                }
                return makeStoreHandle(storeName, txLog, trackPending, tx);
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
        if (requestedVersion > dbVersion) {
          dbVersion = requestedVersion;
          req.transaction = {
            objectStore: storeName => makeStoreHandle(storeName, null, () => () => {}, {}),
          };
          req.onupgradeneeded?.();
          queueMicrotask(() => req.onsuccess?.());
        } else {
          req.onsuccess?.();
        }
      });
      return req;
    },
  };

  return {
    indexedDB,
    stores,
    transactions,
    get version() { return dbVersion; },
  };
}

function createFakeDomHarness() {
  class FakeNode {}

  class FakeElement extends FakeNode {
    constructor(tag) {
      super();
      this.tagName = String(tag).toUpperCase();
      this.children = [];
      this.parentNode = null;
      this.attributes = new Map();
      this.dataset = {};
      this._classes = new Set();
      this._listeners = new Map();
      this.hidden = false;
      this.disabled = false;
      this.tabIndex = 0;
      this.title = '';
      this.textContent = '';
      this.style = {
        _props: new Map(),
        setProperty(k, v) { this._props.set(k, String(v)); },
        getPropertyValue(k) { return this._props.get(k) ?? ''; },
      };
      this.classList = {
        add: (...names) => names.forEach(n => this._classes.add(n)),
        remove: (...names) => names.forEach(n => this._classes.delete(n)),
        toggle: (n, force) => {
          const on = force === undefined ? !this._classes.has(n) : Boolean(force);
          if (on) this._classes.add(n);
          else this._classes.delete(n);
          return on;
        },
        contains: n => this._classes.has(n),
      };
    }
    get className() { return [...this._classes].join(' '); }
    set className(v) { this._classes = new Set(String(v).split(/\s+/).filter(Boolean)); }
    get src() { return this.attributes.get('src') ?? ''; }
    set src(v) { this.attributes.set('src', String(v)); }
    get firstElementChild() { return this.children.find(c => c instanceof FakeElement) ?? null; }
    get nextElementSibling() {
      if (!this.parentNode) return null;
      const idx = this.parentNode.children.indexOf(this);
      return this.parentNode.children.slice(idx + 1).find(c => c instanceof FakeElement) ?? null;
    }
    setAttribute(k, v) { this.attributes.set(k, String(v)); }
    getAttribute(k) { return this.attributes.get(k) ?? null; }
    removeAttribute(k) { this.attributes.delete(k); }
    addEventListener(type, fn) {
      if (!this._listeners.has(type)) this._listeners.set(type, new Set());
      this._listeners.get(type).add(fn);
    }
    removeEventListener(type, fn) { this._listeners.get(type)?.delete(fn); }
    append(...nodes) {
      for (const n of nodes) {
        if (!n) continue;
        if (typeof n === 'string') {
          this.textContent += n;
        } else {
          n.parentNode = this;
          this.children.push(n);
        }
      }
    }
    insertBefore(node, ref) {
      if (node.parentNode) {
        const idx = node.parentNode.children.indexOf(node);
        if (idx >= 0) node.parentNode.children.splice(idx, 1);
      }
      node.parentNode = this;
      const refIdx = ref ? this.children.indexOf(ref) : -1;
      if (refIdx >= 0) this.children.splice(refIdx, 0, node);
      else this.children.push(node);
      return node;
    }
    remove() {
      if (!this.parentNode) return;
      const idx = this.parentNode.children.indexOf(this);
      if (idx >= 0) this.parentNode.children.splice(idx, 1);
      this.parentNode = null;
    }
    replaceChildren(...nodes) {
      this.children = [];
      this.append(...nodes);
    }
    scrollIntoView() {}
    getBoundingClientRect() { return { left: 0, top: 0, width: 640, height: 480, right: 640, bottom: 480 }; }
    findAllByClass(cls) {
      const out = [];
      const walk = (node) => {
        if (node._classes?.has(cls)) out.push(node);
        for (const c of node.children ?? []) walk(c);
      };
      walk(this);
      return out;
    }
  }

  class FakeText extends FakeNode {
    constructor(text) {
      super();
      this.textContent = String(text);
      this.parentNode = null;
    }
    remove() {}
  }

  class FakeTemplate {
    constructor() { this.innerHTML = ''; }
    get content() {
      return {
        firstChild: {
          cloneNode: () => new FakeElement('svg'),
        },
      };
    }
  }

  const document = {
    activeElement: null,
    body: new FakeElement('body'),
    createElement: tag => (tag === 'template' ? new FakeTemplate() : new FakeElement(tag)),
    createTextNode: text => new FakeText(text),
    addEventListener() {},
    removeEventListener() {},
  };

  const window = {
    devicePixelRatio: 1,
    addEventListener() {},
    removeEventListener() {},
    matchMedia: () => ({ matches: false, addEventListener() {} }),
  };

  return {
    FakeElement,
    globals: {
      Node: FakeNode,
      document,
      window,
      matchMedia: window.matchMedia,
      ResizeObserver: class { observe() {} disconnect() {} },
      requestAnimationFrame: cb => setTimeout(cb, 0),
      cancelAnimationFrame: id => clearTimeout(id),
    },
  };
}

function createFakeIntersectionObserver() {
  const instances = [];
  class FakeIntersectionObserver {
    constructor(callback, options) {
      this.callback = callback;
      this.options = options;
      this.observed = new Set();
      instances.push(this);
    }
    observe(target) {
      this.observed.add(target);
    }
    unobserve(target) {
      this.observed.delete(target);
    }
    disconnect() {
      this.observed.clear();
    }
    trigger(targets, isIntersecting = true) {
      const entries = targets
        .filter(t => this.observed.has(t))
        .map(target => ({ target, isIntersecting }));
      if (entries.length) this.callback(entries, this);
    }
  }
  return { FakeIntersectionObserver, instances };
}

class StubOffscreenCanvas {
  constructor(w, h) {
    this.width = w;
    this.height = h;
  }
  getContext() {
    return {
      imageSmoothingEnabled: true,
      drawImage() {},
    };
  }
  async convertToBlob({ type }) {
    return new Blob([new Uint8Array([1, 2, 3, 4])], { type });
  }
}

test('v2 to v3 IndexedDB upgrade preserves items_meta, items_inputs, and items_outputs and creates items_thumbs', async () => {
  const file1 = makeFile('a.png', [1, 2, 3, 4]);
  const file2 = makeFile('b.png', [5, 6, 7, 8]);
  const out2 = new Blob([new Uint8Array([9, 9, 9])], { type: 'image/png' });

  const idb = createTrackedIdb({
    version: 2,
    initialStores: {
      items_meta: [
        { id: 1, name: 'a.png', status: 'queued', probe: { width: 64, height: 64, format: 'PNG' }, result: null },
        { id: 2, name: 'b.png', status: 'done', probe: { width: 64, height: 64, format: 'PNG' }, result: { width: 128, height: 128, filename: 'b-upix.png' } },
      ],
      items_inputs: [
        { id: 1, file: file1 },
        { id: 2, file: file2 },
      ],
      items_outputs: [
        { id: 2, blob: out2 },
      ],
    },
  });

  await withPatchedGlobals({ indexedDB: idb.indexedDB }, async () => {
    const boot = await loadWorkspaceBootData();
    assert.equal(idb.version, 3);
    assert.equal(idb.stores.has('items_thumbs'), true);
    assert.equal(boot.length, 2);
    assert.equal(boot[0].thumbBlob, null);
    assert.equal(boot[1].thumbBlob, null);

    // Boot load must NOT touch items_inputs or items_outputs.
    const bootStores = idb.transactions.flatMap(tx => tx.storeNames);
    assert.equal(bootStores.includes('items_inputs'), false);
    assert.equal(bootStores.includes('items_outputs'), false);

    // Existing v2 records remain intact.
    const full = await loadWorkspaceItems();
    assert.equal(full.length, 2);
    assert.equal(full[0].file, file1);
    assert.equal(full[1].file, file2);
    assert.equal(full[1].result.blob, out2);

    // Point-reads and thumb cleanup work across all 4 stores.
    const thumb1 = new Blob([new Uint8Array([7, 7])], { type: 'image/webp' });
    const thumb2 = new Blob([new Uint8Array([8, 8])], { type: 'image/webp' });
    await putWorkspaceThumb(1, thumb1);
    await putWorkspaceThumb(2, thumb2);
    assert.equal(idb.stores.get('items_thumbs').size, 2);

    const blobs2 = await getWorkspaceBlobs(2, { input: true, output: true });
    assert.equal(blobs2.file, file2);
    assert.equal(blobs2.outputBlob, out2);

    await deleteWorkspaceItems([1]);
    assert.equal(idb.stores.get('items_thumbs').has(1), false);
    assert.equal(idb.stores.get('items_thumbs').has(2), true);

    await clearWorkspaceItems();
    assert.equal(idb.stores.get('items_thumbs').size, 0);
    assert.equal(idb.stores.get('items_meta').size, 0);
    assert.equal(idb.stores.get('items_inputs').size, 0);
    assert.equal(idb.stores.get('items_outputs').size, 0);
  });
});

test('restoreWorkspace loads zero inactive blobs and decodes zero cached thumbnails on boot', async () => {
  const thumb1 = new Blob([new Uint8Array([11])], { type: 'image/webp' });
  const thumb2 = new Blob([new Uint8Array([22])], { type: 'image/webp' });
  const thumb3 = new Blob([new Uint8Array([33])], { type: 'image/webp' });
  const file1 = makeFile('one.png', [1, 2, 3]);
  const file2 = makeFile('two.jpg', [4, 5, 6, 7], 'image/jpeg');
  const file3 = makeFile('three.webp', [8, 9], 'image/webp');
  const out1 = new Blob([new Uint8Array([10, 11, 12, 13, 14])], { type: 'image/png' });
  const out2 = new Blob([new Uint8Array([20, 21, 22, 23, 24, 25])], { type: 'image/png' });

  const idb = createTrackedIdb({
    version: 3,
    initialStores: {
      items_meta: [
        {
          id: 1, name: 'one.png', fileSize: file1.size, fileType: 'image/png',
          probe: { width: 64, height: 64, format: 'PNG' }, status: 'done', error: '',
          result: { inputWidth: 64, inputHeight: 64, outputWidth: 128, outputHeight: 128, scale: 2, hasBlob: true, outputSize: out1.size, filename: 'one-upix.png' },
        },
        {
          id: 2, name: 'two.jpg', fileSize: file2.size, fileType: 'image/jpeg',
          probe: { width: 80, height: 60, format: 'JPEG' }, status: 'done', error: '',
          result: { inputWidth: 80, inputHeight: 60, outputWidth: 160, outputHeight: 120, scale: 2, hasBlob: true, outputSize: out2.size, filename: 'two-upix.png' },
        },
        {
          id: 3, name: 'three.webp', fileSize: file3.size, fileType: 'image/webp',
          probe: { width: 32, height: 32, format: 'WEBP' }, status: 'queued', error: '',
          result: null,
        },
      ],
      items_inputs: [
        { id: 1, file: file1 },
        { id: 2, file: file2 },
        { id: 3, file: file3 },
      ],
      items_outputs: [
        { id: 1, blob: out1 },
        { id: 2, blob: out2 },
      ],
      items_thumbs: [
        { id: 1, blob: thumb1 },
        { id: 2, blob: thumb2 },
        { id: 3, blob: thumb3 },
      ],
    },
  });

  const fakeUrl = createFakeUrl();
  let bitmapDecodeCalls = 0;

  await withPatchedGlobals({
    indexedDB: idb.indexedDB,
    URL: fakeUrl.URL,
    OffscreenCanvas: StubOffscreenCanvas,
    createImageBitmap: async () => {
      bitmapDecodeCalls += 1;
      return { width: 64, height: 64, close() {} };
    },
  }, async () => {
    const store = createStore({
      queue: [],
      activeId: null,
      models: [],
      settings: { backend: 'auto' },
    });
    const runtime = {
      init: async () => {},
      getCapabilities: async () => ({ wasm: { available: true } }),
      listModels: async () => ({ models: [] }),
      probeImage: async () => ({ width: 64, height: 64, format: 'PNG', srMarker: null }),
    };
    const actions = createActions({ runtime, store, toast: () => {} });
    await actions.init();
    await delay(10);

    const queue = store.get().queue;
    assert.equal(queue.length, 3);
    assert.equal(store.get().activeId, 1);

    // Active item 1 hydrated input + output + object URLs.
    assert.equal(queue[0].file, file1);
    assert.ok(queue[0].url.startsWith('blob:lazy-'));
    assert.equal(queue[0].result.blob, out1);
    assert.ok(queue[0].result.url.startsWith('blob:lazy-'));
    assert.ok(queue[0].thumbUrl.startsWith('blob:lazy-'));

    // Inactive items 2 and 3 stayed unhydrated (zero blobs, zero stage URLs) but have cached thumbnails!
    assert.equal(queue[1].file, null);
    assert.equal(queue[1].url, '');
    assert.equal(queue[1].result.blob, undefined);
    assert.equal(queue[1].result.hasBlob, true);
    assert.equal(queue[1].result.outputSize, out2.size);
    assert.ok(queue[1].thumbUrl.startsWith('blob:lazy-'));

    assert.equal(queue[2].file, null);
    assert.equal(queue[2].url, '');
    assert.ok(queue[2].thumbUrl.startsWith('blob:lazy-'));

    // Metadata-only format inference works before file hydrates.
    assert.equal(inferInputFormat({ file: null, fileType: 'image/jpeg', name: 'x' }), 'jpeg');

    // Zero cursor scans on items_inputs or items_outputs, and zero gets for inactive IDs 2 & 3!
    const allOps = idb.transactions.flatMap(tx => tx.ops);
    assert.equal(allOps.filter(op => op.store === 'items_inputs' && op.type === 'cursor').length, 0);
    assert.equal(allOps.filter(op => op.store === 'items_outputs' && op.type === 'cursor').length, 0);
    assert.deepEqual(
      allOps.filter(op => op.store === 'items_inputs' && op.type === 'get').map(op => op.id),
      [1],
    );
    assert.deepEqual(
      allOps.filter(op => op.store === 'items_outputs' && op.type === 'get').map(op => op.id),
      [1],
    );

    // Zero thumbnail decodes for items that already had persisted thumbnails!
    assert.equal(bitmapDecodeCalls, 0);
  });
});

test('addFiles defers inactive URLs and IntersectionObserver lazily generates & persists thumbnails for visible rows only', async () => {
  const idb = createTrackedIdb();
  const dom = createFakeDomHarness();
  const io = createFakeIntersectionObserver();
  const fakeUrl = createFakeUrl();
  const decodedFiles = [];

  await withPatchedGlobals({
    ...dom.globals,
    indexedDB: idb.indexedDB,
    URL: fakeUrl.URL,
    IntersectionObserver: io.FakeIntersectionObserver,
    OffscreenCanvas: StubOffscreenCanvas,
    createImageBitmap: async (file) => {
      decodedFiles.push(file.name);
      return { width: 512, height: 512, close() {} };
    },
  }, async () => {
    const { mountQueue } = await import('../src/ui/queue.js');
    const store = createStore({
      locale: 'en',
      queue: [],
      activeId: null,
      running: false,
      progress: null,
      models: [],
      settings: { backend: 'auto' },
    });
    const runtime = {
      init: async () => {},
      getCapabilities: async () => ({ wasm: { available: true } }),
      listModels: async () => ({ models: [] }),
      probeImage: async () => ({ width: 512, height: 512, format: 'PNG', srMarker: null }),
    };

    const actions = createActions({ runtime, store, toast: () => {} });
    const host = new dom.FakeElement('div');
    mountQueue({ host, store, actions });

    const files = Array.from({ length: 6 }, (_, i) => makeFile(`batch_${i}.png`, [1, 2, i]));
    await actions.addFiles(files);
    await delay(20);

    const queue = store.get().queue;
    assert.equal(queue.length, 6);
    // Only the active item (index 0) eagerly gets an object URL.
    assert.ok(queue[0].url.startsWith('blob:lazy-'));
    for (let i = 1; i < queue.length; i++) {
      assert.equal(queue[i].url, '', `Inactive item ${i} should not eagerly create an object URL`);
    }

    // No off-screen thumbnails decoded before IntersectionObserver fires.
    assert.equal(decodedFiles.length, 0);
    assert.equal(io.instances.length, 1);
    const observer = io.instances[0];
    assert.equal(observer.options.root.className, 'q-scroll');

    // Scroll first 2 rows into view -> only those 2 decode and persist to items_thumbs.
    const rows = host.findAllByClass('q-item');
    observer.trigger([rows[0], rows[1]], true);
    await delay(30);

    assert.deepEqual([...decodedFiles].sort(), ['batch_0.png', 'batch_1.png']);
    assert.equal(idb.stores.get('items_thumbs').size, 2);
    assert.equal(idb.stores.get('items_thumbs').has(1), true);
    assert.equal(idb.stores.get('items_thumbs').has(2), true);
    assert.equal(idb.stores.get('items_thumbs').has(3), false);

    // Reloading now displays cached thumbnails for items 1 & 2 with zero re-decoding!
    decodedFiles.length = 0;
    const store2 = createStore({
      locale: 'en',
      queue: [],
      activeId: null,
      running: false,
      progress: null,
      models: [],
      settings: { backend: 'auto' },
    });
    const actions2 = createActions({ runtime, store: store2, toast: () => {} });
    const host2 = new dom.FakeElement('div');
    mountQueue({ host: host2, store: store2, actions: actions2 });
    await actions2.init();
    await delay(20);

    assert.ok(store2.get().queue[0].thumbUrl);
    assert.ok(store2.get().queue[1].thumbUrl);
    assert.equal(store2.get().queue[2].thumbUrl, null);
    assert.equal(decodedFiles.length, 0);

    // Scrolling row 3 into view on the reloaded workspace point-reads input 3 and persists its thumbnail.
    const rows2 = host2.findAllByClass('q-item');
    const observer2 = io.instances[1];
    observer2.trigger([rows2[2]], true);
    await delay(30);
    assert.deepEqual(decodedFiles, ['batch_2.png']);
    assert.equal(idb.stores.get('items_thumbs').has(3), true);
  });
});

test('thumbnail persistence quota errors are non-fatal and keep in-memory thumbnails working', async () => {
  const idb = createTrackedIdb({ failThumbPut: true });
  const fakeUrl = createFakeUrl();

  await withPatchedGlobals({
    indexedDB: idb.indexedDB,
    URL: fakeUrl.URL,
    OffscreenCanvas: StubOffscreenCanvas,
    createImageBitmap: async () => ({ width: 256, height: 256, close() {} }),
  }, async () => {
    const store = createStore({ queue: [], activeId: null, models: [], settings: {} });
    const runtime = { probeImage: async () => ({ width: 256, height: 256, format: 'PNG', srMarker: null }) };
    const actions = createActions({ runtime, store, toast: () => {} });
    await actions.addFiles([makeFile('quota.png')]);
    actions.requestThumbnails([1]);
    await delay(30);

    assert.ok(store.get().queue[0].thumbUrl?.startsWith('blob:lazy-'));
    assert.equal(store.get().queue[0].thumbFailed, false);
    assert.equal(idb.stores.get('items_thumbs').size, 0);
  });
});

test('selectItem hydrates on demand, evicts past hydration window, and ignores stale loads after removeItem', async () => {
  const files = [1, 2, 3, 4, 5].map(n => makeFile(`img_${n}.png`, [n, n + 1]));
  const outs = [1, 2, 3, 4, 5].map(n => new Blob([new Uint8Array([100 + n, 101 + n, 102 + n])], { type: 'image/png' }));
  let releaseDelayedGet = null;
  let holdId = null;

  const idb = createTrackedIdb({
    version: 3,
    delayGet: (storeName, id) => {
      if (storeName === 'items_inputs' && id === holdId) {
        return new Promise(resolve => { releaseDelayedGet = resolve; });
      }
      return Promise.resolve();
    },
    initialStores: {
      items_meta: files.map((f, i) => ({
        id: i + 1,
        name: f.name,
        fileSize: f.size,
        fileType: 'image/png',
        probe: { width: 64, height: 64, format: 'PNG' },
        status: 'done',
        error: '',
        result: {
          inputWidth: 64, inputHeight: 64, outputWidth: 128, outputHeight: 128, scale: 2,
          hasBlob: true, outputSize: outs[i].size, filename: `out_${i + 1}.png`,
        },
      })),
      items_inputs: files.map((file, i) => ({ id: i + 1, file })),
      items_outputs: outs.map((blob, i) => ({ id: i + 1, blob })),
      items_thumbs: files.map((_f, i) => ({ id: i + 1, blob: new Blob([new Uint8Array([i + 1])], { type: 'image/webp' }) })),
    },
  });

  const fakeUrl = createFakeUrl();
  const dom = createFakeDomHarness();

  await withPatchedGlobals({
    ...dom.globals,
    indexedDB: idb.indexedDB,
    URL: fakeUrl.URL,
  }, async () => {
    const { mountStage } = await import('../src/ui/stage.js');
    const store = createStore({
      locale: 'en',
      queue: [],
      activeId: null,
      running: false,
      progress: null,
      models: [],
      settings: { backend: 'auto', pixelated: false, modelName: '' },
    });
    const runtime = {
      init: async () => {},
      getCapabilities: async () => ({ wasm: { available: true } }),
      listModels: async () => ({ models: [] }),
    };
    const actions = createActions({ runtime, store, toast: () => {} });
    const stageHost = new dom.FakeElement('div');
    mountStage({ host: stageHost, dropTarget: stageHost, store, actions });

    await actions.init();
    await delay(10);

    // Select items 2, 3, 4 -> hydration window of 3 evicts item 1 (revoking url & result.url, preserving thumbUrl).
    const item1Before = store.get().queue[0];
    const item1Url = item1Before.url;
    const item1OutUrl = item1Before.result.url;
    const item1ThumbUrl = item1Before.thumbUrl;

    actions.selectItem(2);
    await delay(10);
    assert.equal(store.get().queue[1].file, files[1]);
    assert.equal(store.get().queue[1].result.blob, outs[1]);
    assert.ok(store.get().queue[1].result.url.startsWith('blob:lazy-'));

    actions.selectItem(3);
    await delay(10);
    actions.selectItem(4);
    await delay(10);

    const item1After = store.get().queue[0];
    assert.equal(item1After.url, '');
    assert.equal(item1After.file, null);
    assert.equal(item1After.result.url, undefined);
    assert.equal(item1After.result.blob, undefined);
    assert.equal(item1After.result.hasBlob, true);
    assert.equal(item1After.thumbUrl, item1ThumbUrl);
    assert.ok(fakeUrl.revoked.includes(item1Url));
    assert.ok(fakeUrl.revoked.includes(item1OutUrl));
    assert.equal(fakeUrl.revoked.includes(item1ThumbUrl), false);

    // Stale async hydration: hold IDB get for item 5, remove item 5 mid-load, then release get.
    holdId = 5;
    actions.selectItem(5);
    await delay(5);
    const item5Thumb = store.get().queue.find(i => i.id === 5).thumbUrl;
    actions.removeItem(5);
    assert.ok(fakeUrl.revoked.includes(item5Thumb));
    await delay(10); // let new active item (item 1) finish re-hydrating

    const createdBeforeRelease = fakeUrl.created.size;
    releaseDelayedGet();
    await delay(20);
    assert.equal(store.get().queue.some(i => i.id === 5), false);
    assert.equal(fakeUrl.created.size, createdBeforeRelease, 'Stale hydration must not create leaked URLs');
    assert.equal(idb.stores.get('items_thumbs').has(5), false);
  });
});

test('processItems, downloadItem, copyItem, downloadZip, and saveToFolder hydrate blobs on demand for restored items', async () => {
  const file1 = makeFile('a.png', [1, 2, 3]);
  const file2 = makeFile('b.png', [4, 5, 6]);
  const file3 = makeFile('c.png', [7, 8, 9]);
  const out2 = new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47, 2])], { type: 'image/png' });
  const out3 = new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47, 3])], { type: 'image/png' });

  const idb = createTrackedIdb({
    version: 3,
    initialStores: {
      items_meta: [
        { id: 1, name: 'a.png', fileSize: file1.size, fileType: 'image/png', probe: { width: 32, height: 32, format: 'PNG' }, status: 'queued', error: '', result: null },
        { id: 2, name: 'b.png', fileSize: file2.size, fileType: 'image/png', probe: { width: 32, height: 32, format: 'PNG' }, status: 'done', error: '', result: { hasBlob: true, outputSize: out2.size, filename: 'b-upix.png' } },
        { id: 3, name: 'c.png', fileSize: file3.size, fileType: 'image/png', probe: { width: 32, height: 32, format: 'PNG' }, status: 'done', error: '', result: { hasBlob: true, outputSize: out3.size, filename: 'c-upix.png' } },
      ],
      items_inputs: [
        { id: 1, file: file1 },
        { id: 2, file: file2 },
        { id: 3, file: file3 },
      ],
      items_outputs: [
        { id: 2, blob: out2 },
        { id: 3, blob: out3 },
      ],
      items_thumbs: [
        { id: 1, blob: new Blob([new Uint8Array([1])], { type: 'image/webp' }) },
        { id: 2, blob: new Blob([new Uint8Array([2])], { type: 'image/webp' }) },
        { id: 3, blob: new Blob([new Uint8Array([3])], { type: 'image/webp' }) },
      ],
    },
  });

  const fakeUrl = createFakeUrl();
  const clipboardWrites = [];
  const writtenFiles = new Map();
  let zipEntries = null;
  let downloadedBlobs = 0;

  class MockClipboardItem {
    constructor(data) { this.data = data; }
  }

  const makeMockDirHandle = () => ({
    async getFileHandle(name) {
      return {
        async createWritable() {
          return {
            async write(blob) { writtenFiles.set(name, blob); },
            async close() {},
          };
        },
      };
    },
    async getDirectoryHandle() { return makeMockDirHandle(); },
  });

  await withPatchedGlobals({
    indexedDB: idb.indexedDB,
    requestAnimationFrame: cb => setTimeout(cb, 0),
    cancelAnimationFrame: id => clearTimeout(id),
    URL: {
      createObjectURL(blob) {
        downloadedBlobs += 1;
        return fakeUrl.URL.createObjectURL(blob);
      },
      revokeObjectURL: fakeUrl.URL.revokeObjectURL,
    },
    navigator: { clipboard: { write: async items => clipboardWrites.push(items) } },
    ClipboardItem: MockClipboardItem,
    document: {
      createElement: () => ({ click() {}, remove() {}, setAttribute() {} }),
      body: { append() {}, appendChild() {}, removeChild() {} },
    },
    window: {
      showDirectoryPicker: async () => makeMockDirHandle(),
    },
  }, async () => {
    const store = createStore({
      queue: [],
      activeId: null,
      running: false,
      progress: null,
      caps: { wasm: { available: true } },
      models: [{ name: 'test-x2', scale: 2, installed: true }],
      settings: { backend: 'wasm', modelName: 'test-x2', force: false, fileConflictPolicy: 'overwrite' },
    });

    const out1 = new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1])], { type: 'image/png' });
    const runtime = {
      init: async () => {},
      getCapabilities: async () => ({ wasm: { available: true } }),
      listModels: async () => ({ models: [{ name: 'test-x2', scale: 2, installed: true }] }),
      processImage: async (file) => {
        assert.ok(file, 'processImage must receive hydrated input file');
        return { width: 64, height: 64, mimeType: 'image/png', filename: 'a-upix.png', blob: out1 };
      },
      buildZipArchive: async (entries) => {
        zipEntries = entries;
        return new Blob([new Uint8Array([80, 75])], { type: 'application/zip' });
      },
    };

    const actions = createActions({ runtime, store, toast: () => {} });
    await actions.init();
    await delay(10);

    // Item 2 and 3 are unhydrated at boot.
    assert.equal(store.get().queue[1].result.blob, undefined);
    assert.equal(store.get().queue[2].result.blob, undefined);

    // 1. copyItem on unhydrated item 2 fetches out2 on demand and keeps IDB record intact.
    const copied = await actions.copyItem(2);
    assert.equal(copied, true);
    assert.equal(clipboardWrites.length, 1);
    assert.equal(clipboardWrites[0][0].data['image/png'], out2);

    // 2. startProcessing processes queued item 1 (and hydrates on demand even if inactive).
    store.set({ queue: store.get().queue.map(i => (i.id === 1 ? { ...i, file: null, url: '' } : i)) });
    await actions.startProcessing();
    await delay(20);
    assert.equal(store.get().queue[0].status, 'done');

    // 3. saveToFolder fetches unhydrated output blobs for items 2 & 3 on demand.
    const saved = await actions.saveToFolder();
    assert.equal(saved, true);
    assert.equal(writtenFiles.get('a-upix.png'), out1);
    assert.equal(writtenFiles.get('b-upix.png'), out2);
    assert.equal(writtenFiles.get('c-upix.png'), out3);
    await delay(10); // let saveToFolder's forgetItems flush before re-seeding

    // Re-seed outputs for downloadItem and downloadZip tests on unhydrated items.
    idb.stores.get('items_outputs').set(2, { id: 2, blob: out2 });
    idb.stores.get('items_outputs').set(3, { id: 3, blob: out3 });
    idb.stores.get('items_thumbs').set(2, { id: 2, blob: new Blob([new Uint8Array([2])]) });
    idb.stores.get('items_thumbs').set(3, { id: 3, blob: new Blob([new Uint8Array([3])]) });

    // 4. downloadItem on unhydrated item 2 fetches blob and deletes items_thumbs[2].
    const dlBefore = downloadedBlobs;
    await actions.downloadItem(2);
    await delay(10);
    assert.ok(downloadedBlobs > dlBefore);
    assert.equal(idb.stores.get('items_thumbs').has(2), false);

    // 5. downloadZip on unhydrated item 3 fetches out3 on demand and cleans items_thumbs[3].
    await actions.downloadZip();
    await delay(10);
    assert.ok(zipEntries.some(e => e.name === 'c-upix.png' && e.bytes === out3));
    assert.equal(idb.stores.get('items_thumbs').has(3), false);
  });
});
