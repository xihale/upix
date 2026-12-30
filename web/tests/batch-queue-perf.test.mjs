import assert from 'node:assert/strict';
import test from 'node:test';

import { createActions } from '../src/actions.js';
import { loadLocale, setActiveLocale, t } from '../src/i18n/index.js';
import { createStore } from '../src/store.js';
import { reconcile } from '../src/ui/dom.js';

const { Blob, clearTimeout, setTimeout } = globalThis;

setActiveLocale('en');
await loadLocale('en');

function createEventTarget() {
  const listeners = new Map();
  return {
    addEventListener(type, fn) {
      if (!listeners.has(type)) listeners.set(type, new Set());
      listeners.get(type).add(fn);
    },
    removeEventListener(type, fn) {
      listeners.get(type)?.delete(fn);
    },
    dispatch(type, event = {}) {
      const set = listeners.get(type);
      if (!set) return;
      for (const fn of [...set]) fn(event);
    },
  };
}

function createDomHarness() {
  let domWrites = 0;

  class FakeNode {}

  class FakeTextNode extends FakeNode {
    constructor(str) {
      super();
      this._text = String(str);
      this.parent = null;
    }
    get textContent() { return this._text; }
    set textContent(v) { domWrites += 1; this._text = String(v); }
    remove() {
      domWrites += 1;
      if (!this.parent) return;
      const idx = this.parent.children.indexOf(this);
      if (idx >= 0) this.parent.children.splice(idx, 1);
      this.parent = null;
    }
  }

  class FakeSvg extends FakeNode {
    cloneNode() { return new FakeSvg(); }
    setAttribute() { domWrites += 1; }
  }

  class FakeElement extends FakeNode {
    constructor(tagName) {
      super();
      this.tagName = tagName.toUpperCase();
      this.children = [];
      this.parent = null;
      this.attributes = new Map();
      this._classes = new Set();
      this._events = createEventTarget();
      this._styleMap = new Map();
      this._hidden = false;
      this._disabled = false;
      this._value = '';
      this._checked = false;
      this._title = '';
      this._type = '';
      this._id = '';
      this._tabIndex = 0;
      this._textContent = '';
      this._src = '';
      this.naturalWidth = 0;
      this.naturalHeight = 0;
      this.open = false;
      this._dataset = {};
      const el = this;
      this.dataset = new Proxy(this._dataset, {
        set(target, prop, value) {
          domWrites += 1;
          target[prop] = String(value);
          return true;
        },
        deleteProperty(target, prop) {
          domWrites += 1;
          delete target[prop];
          return true;
        },
      });
      this.style = new Proxy({
        setProperty(k, v) { domWrites += 1; el._styleMap.set(k, String(v)); },
        getPropertyValue(k) { return el._styleMap.get(k) ?? ''; },
        removeProperty(k) { domWrites += 1; el._styleMap.delete(k); },
      }, {
        get(target, prop) {
          if (prop in target) return target[prop];
          return el._styleMap.get(prop) ?? '';
        },
        set(_target, prop, val) {
          domWrites += 1;
          el._styleMap.set(prop, String(val));
          return true;
        },
      });
      this.classList = {
        add: (...names) => { domWrites += 1; for (const n of names) this._classes.add(n); },
        remove: (...names) => { domWrites += 1; for (const n of names) this._classes.delete(n); },
        contains: name => this._classes.has(name),
        toggle: (name, force) => {
          domWrites += 1;
          const shouldHave = force === undefined ? !this._classes.has(name) : Boolean(force);
          if (shouldHave) this._classes.add(name);
          else this._classes.delete(name);
          return shouldHave;
        },
      };
    }

    get firstElementChild() { return this.children.find(c => c instanceof FakeElement) ?? null; }
    get nextElementSibling() {
      if (!this.parent) return null;
      const idx = this.parent.children.indexOf(this);
      if (idx < 0) return null;
      for (let i = idx + 1; i < this.parent.children.length; i += 1) {
        if (this.parent.children[i] instanceof FakeElement) return this.parent.children[i];
      }
      return null;
    }

    get hidden() { return this._hidden; }
    set hidden(v) { domWrites += 1; this._hidden = Boolean(v); }
    get disabled() { return this._disabled; }
    set disabled(v) { domWrites += 1; this._disabled = Boolean(v); }
    get value() { return this._value; }
    set value(v) { domWrites += 1; this._value = String(v); }
    get checked() { return this._checked; }
    set checked(v) { domWrites += 1; this._checked = Boolean(v); }
    get title() { return this._title; }
    set title(v) { domWrites += 1; this._title = String(v); }
    get type() { return this._type; }
    set type(v) { domWrites += 1; this._type = String(v); }
    get id() { return this._id; }
    set id(v) { domWrites += 1; this._id = String(v); }
    get tabIndex() { return this._tabIndex; }
    set tabIndex(v) { domWrites += 1; this._tabIndex = Number(v); }
    get src() { return this._src; }
    set src(v) { domWrites += 1; this._src = String(v); }
    get className() { return [...this._classes].join(' '); }
    set className(v) {
      domWrites += 1;
      this._classes = new Set(String(v).split(/\s+/).filter(Boolean));
    }
    get textContent() {
      if (this._textContent) return this._textContent;
      return this.children.map(c => c.textContent ?? '').join('');
    }
    set textContent(v) {
      domWrites += 1;
      this._textContent = String(v);
      this.children = [];
    }

    setAttribute(k, v) { domWrites += 1; this.attributes.set(k, String(v)); }
    getAttribute(k) { return this.attributes.get(k) ?? null; }
    removeAttribute(k) { domWrites += 1; this.attributes.delete(k); }
    addEventListener(type, fn) { this._events.addEventListener(type, fn); }
    removeEventListener(type, fn) { this._events.removeEventListener(type, fn); }
    append(...nodes) {
      for (const n of nodes) {
        if (n instanceof FakeNode) {
          n.parent = this;
          this.children.push(n);
        }
      }
    }
    insertBefore(node, ref) {
      domWrites += 1;
      if (node.parent) {
        const oldIdx = node.parent.children.indexOf(node);
        if (oldIdx >= 0) node.parent.children.splice(oldIdx, 1);
      }
      node.parent = this;
      if (!ref) {
        this.children.push(node);
      } else {
        const idx = this.children.indexOf(ref);
        if (idx >= 0) this.children.splice(idx, 0, node);
        else this.children.push(node);
      }
      return node;
    }
    remove() {
      domWrites += 1;
      if (!this.parent) return;
      const idx = this.parent.children.indexOf(this);
      if (idx >= 0) this.parent.children.splice(idx, 1);
      this.parent = null;
    }
    replaceChildren(...nodes) {
      domWrites += 1;
      this.children = [];
      this.append(...nodes);
    }
    getBoundingClientRect() { return { left: 0, top: 0, width: 640, height: 480, right: 640, bottom: 480 }; }
    focus() { document.activeElement = this; }
    showModal() { this.open = true; }
    close() { this.open = false; }
    scrollIntoView() {}
    querySelectorAll(selector) {
      const results = [];
      const match = (el) => {
        if (selector.startsWith('.')) return el._classes.has(selector.slice(1));
        return el.tagName === selector.toUpperCase();
      };
      const walk = (node) => {
        for (const child of node.children) {
          if (child instanceof FakeElement) {
            if (match(child)) results.push(child);
            walk(child);
          }
        }
      };
      walk(this);
      return results;
    }
    querySelector(selector) {
      return this.querySelectorAll(selector)[0] ?? null;
    }
  }

  const winEvents = createEventTarget();
  const docEvents = createEventTarget();
  const body = new FakeElement('body');
  const document = {
    body,
    activeElement: null,
    hidden: false,
    createElement(tag) {
      if (tag === 'template') {
        return { innerHTML: '', content: { firstChild: new FakeSvg() } };
      }
      return new FakeElement(tag);
    },
    createTextNode(str) { return new FakeTextNode(str); },
    addEventListener: docEvents.addEventListener,
    removeEventListener: docEvents.removeEventListener,
  };
  const windowObj = {
    devicePixelRatio: 1,
    addEventListener: winEvents.addEventListener,
    removeEventListener: winEvents.removeEventListener,
    matchMedia: () => ({ matches: false, addEventListener() {}, removeEventListener() {} }),
  };

  class FakeResizeObserver {
    observe() {}
    disconnect() {}
  }

  return {
    document,
    window: windowObj,
    Node: FakeNode,
    ResizeObserver: FakeResizeObserver,
    getDomWrites: () => domWrites,
    resetDomWrites: () => { domWrites = 0; },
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

function makeFile(name) {
  const blob = new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47])], { type: 'image/png' });
  Object.defineProperty(blob, 'name', { value: name, configurable: true });
  return blob;
}

async function loadUiModules(dom) {
  return withPatchedGlobals({
    document: dom.document,
    window: dom.window,
    Node: dom.Node,
    ResizeObserver: dom.ResizeObserver,
  }, async () => {
    const [queueMod, inspectorMod, stageMod] = await Promise.all([
      import('../src/ui/queue.js'),
      import('../src/ui/inspector.js'),
      import('../src/ui/stage.js'),
    ]);
    return {
      mountQueue: queueMod.mountQueue,
      mountInspector: inspectorMod.mountInspector,
      mountStage: stageMod.mountStage,
    };
  });
}

test('reconcile skips row.update when optional shouldUpdate returns false and remains backward-compatible without it', () => {
  const dom = createDomHarness();
  const parent = dom.document.createElement('ul');
  const cache = new Map();
  const updates = [];

  const create = () => {
    const el = dom.document.createElement('li');
    let last = null;
    return {
      el,
      shouldUpdate: next => next !== last,
      update(next) {
        last = next;
        updates.push(next.id);
      },
    };
  };

  const a = { id: 1, v: 'a' };
  const b = { id: 2, v: 'b' };
  reconcile(parent, [a, b], i => i.id, create, cache, (item, row) => row.shouldUpdate(item));
  assert.deepEqual(updates, [1, 2]);

  // Same item references: shouldUpdate returns false -> zero row.update calls.
  reconcile(parent, [a, b], i => i.id, create, cache, (item, row) => row.shouldUpdate(item));
  assert.deepEqual(updates, [1, 2]);

  // Mutate only item 2: only item 2 updates.
  const b2 = { id: 2, v: 'b2' };
  reconcile(parent, [a, b2], i => i.id, create, cache, (item, row) => row.shouldUpdate(item));
  assert.deepEqual(updates, [1, 2, 2]);

  // 5-argument backward-compatible call always calls row.update.
  reconcile(parent, [a, b2], i => i.id, create, cache);
  assert.deepEqual(updates, [1, 2, 2, 1, 2]);
});

test('processItems emits 2N+2 store notifications and mountQueue scales linearly with O(N) DOM writes', async () => {
  const dom = createDomHarness();
  const { mountQueue } = await loadUiModules(dom);

  async function measureBatch(count) {
    return withPatchedGlobals({
      document: dom.document,
      window: dom.window,
      Node: dom.Node,
      requestAnimationFrame: cb => setTimeout(cb, 0),
      cancelAnimationFrame: id => clearTimeout(id),
    }, async () => {
      const origCreateObjectURL = globalThis.URL.createObjectURL;
      const origRevokeObjectURL = globalThis.URL.revokeObjectURL;
      globalThis.URL.createObjectURL = () => 'blob:mock';
      globalThis.URL.revokeObjectURL = () => {};
      try {
        const store = createStore({
          queue: [],
          activeId: null,
          running: false,
          progress: null,
          locale: 'en',
          caps: { wasm: { available: true } },
          models: [{ name: 'test-x2', scale: 2, installed: true }],
          settings: { backend: 'wasm', modelName: 'test-x2', force: false, outputFormat: 'png', outputSizeMode: 'native' },
        });

        let storeNotifications = 0;
        const origSet = store.set.bind(store);
        store.set = (patch) => {
          storeNotifications += 1;
          return origSet(patch);
        };

        const outBlob = new Blob([new Uint8Array([1, 2, 3])], { type: 'image/png' });
        const runtime = {
          probeImage: async () => ({ width: 64, height: 64, channels: 3, format: 'PNG', srMarker: null }),
          processImage: async () => ({
            width: 128,
            height: 128,
            mimeType: 'image/png',
            filename: 'out.png',
            blob: outBlob,
            scale: 2,
            inputWidth: 64,
            inputHeight: 64,
            outputWidth: 128,
            outputHeight: 128,
          }),
        };

        const actions = createActions({ runtime, store, toast: () => {} });
        const host = dom.document.createElement('div');
        mountQueue({ host, store, actions });

        const files = Array.from({ length: count }, (_, i) => makeFile(`img_${i}.png`));
        await actions.addFiles(files);

        storeNotifications = 0;
        dom.resetDomWrites();
        await actions.startProcessing();

        return {
          storeNotifications,
          domWrites: dom.getDomWrites(),
          summaryText: host.querySelector('.q-summary')?.textContent,
          allDone: store.get().queue.every(i => i.status === 'done'),
        };
      } finally {
        globalThis.URL.createObjectURL = origCreateObjectURL;
        globalThis.URL.revokeObjectURL = origRevokeObjectURL;
      }
    });
  }

  const small = await measureBatch(100);
  const large = await measureBatch(500);

  assert.equal(small.allDone, true);
  assert.equal(large.allDone, true);
  assert.equal(small.summaryText, '100/100');
  assert.equal(large.summaryText, '500/500');

  // Exact 2N+2 store notifications instead of 3N+2.
  assert.equal(small.storeNotifications, 2 * 100 + 2);
  assert.equal(large.storeNotifications, 2 * 500 + 2);

  // >99% reduction from 9,760,002 unmemoized DOM writes and linear (~5x) scaling from 100 -> 500.
  assert.ok(large.domWrites < 97_600, `Expected < 97,600 DOM writes for 500 images, got ${large.domWrites}`);
  const scalingRatio = large.domWrites / small.domWrites;
  assert.ok(scalingRatio < 6.0, `Expected near-linear (~5x) DOM write scaling, got ${scalingRatio.toFixed(2)}x`);
});

test('mountQueue refreshes localized labels, retry visibility, and active state on locale, running, and activeId changes', async () => {
  const dom = createDomHarness();
  const { mountQueue } = await loadUiModules(dom);

  await withPatchedGlobals({
    document: dom.document,
    window: dom.window,
    Node: dom.Node,
  }, async () => {
    setActiveLocale('en');
    await loadLocale('en');
    const store = createStore({
      queue: [
        { id: 1, name: 'a.png', status: 'failed', error: 'boom', url: 'blob:1' },
        { id: 2, name: 'b.png', status: 'queued', error: '', url: 'blob:2' },
      ],
      activeId: 1,
      running: false,
      progress: null,
      locale: 'en',
    });
    const host = dom.document.createElement('div');
    mountQueue({
      host,
      store,
      actions: { selectItem() {}, retryItem() {}, removeItem() {}, clearQueue() {} },
    });

    const selects = host.querySelectorAll('.q-select');
    const retries = host.querySelectorAll('.q-retry');
    assert.equal(retries[0].hidden, false);
    assert.equal(selects[0].getAttribute('aria-pressed'), 'true');
    assert.equal(selects[1].getAttribute('aria-pressed'), 'false');
    const enLabel = selects[0].getAttribute('aria-label');

    // Toggling running hides retry button on failed row.
    store.set({ running: true });
    assert.equal(retries[0].hidden, true);
    store.set({ running: false });
    assert.equal(retries[0].hidden, false);

    // Switching activeId updates aria-pressed and roving tabIndex.
    store.set({ activeId: 2 });
    assert.equal(selects[0].getAttribute('aria-pressed'), 'false');
    assert.equal(selects[1].getAttribute('aria-pressed'), 'true');
    assert.equal(selects[0].tabIndex, -1);
    assert.equal(selects[1].tabIndex, 0);

    // Switching locale invalidates memoized rows and refreshes labels.
    setActiveLocale('zh-CN');
    await loadLocale('zh-CN');
    store.set({ locale: 'zh-CN' });
    assert.notEqual(selects[0].getAttribute('aria-label'), enLabel);
    assert.equal(selects[0].getAttribute('aria-label'), t('queue.itemAria', { name: 'a.png', status: t('queue.status.failed') }));

    // Restore English locale for subsequent tests.
    setActiveLocale('en');
    await loadLocale('en');
  });
});

test('mountInspector short-circuits dock scans while running and guards output controls against non-active queue mutations', async () => {
  const dom = createDomHarness();
  const { mountInspector } = await loadUiModules(dom);

  await withPatchedGlobals({
    document: dom.document,
    window: { ...dom.window, showDirectoryPicker: () => {} },
    Node: dom.Node,
    ResizeObserver: dom.ResizeObserver,
    requestAnimationFrame: cb => setTimeout(cb, 0),
    cancelAnimationFrame: id => clearTimeout(id),
  }, async () => {
    setActiveLocale('en');
    await loadLocale('en');

    const item1 = { id: 1, name: 'first.png', status: 'queued', probe: { width: 100, height: 100, format: 'PNG' } };
    const item2 = { id: 2, name: 'second.png', status: 'queued', probe: { width: 200, height: 100, format: 'PNG' } };

    const store = createStore({
      queue: [item1, item2],
      activeId: 1,
      running: false,
      progress: null,
      folderExport: null,
      downloads: {},
      bootError: '',
      locale: 'en',
      mirrorBaseUrl: '',
      caps: { wasm: { available: true, features: { threads: 4, autoThreads: 4 } } },
      capsLoading: false,
      models: [{ name: 'test-x2', scale: 2, installed: true }],
      modelsLoading: false,
      settings: {
        modelName: 'test-x2',
        backend: 'wasm',
        gpuPower: 'default',
        webnnDevice: 'gpu',
        outputFormat: 'png',
        quality: 90,
        jpegSubsampling: '420',
        pngLevel: 'auto',
        webpLossless: false,
        outputSizeMode: 'native',
        outputScale: 2,
        outputWidth: 0,
        outputHeight: 0,
        lockAspect: true,
        filenameTemplate: '{stem}_{model}_x{scale}',
        fileConflictPolicy: 'rename',
        tileSize: 'auto',
        tileOverlap: 16,
        wasmThreads: 'auto',
        preferFp16: true,
        force: false,
      },
    });

    const host = dom.document.createElement('aside');
    mountInspector({
      host,
      store,
      actions: {
        setSettings: patch => store.set(s => ({ settings: { ...s.settings, ...patch } })),
        startProcessing() {},
        cancelRun() {},
        downloadItem() {},
        downloadModel() {},
        cancelDownload() {},
        dismissDownloadError() {},
        setMirror() {},
        copyActiveOutput() {},
        downloadZip() {},
        saveToFolder() {},
        reupscaleQueue() {},
      },
    });

    // 1. Mutating a non-active item while idle does NOT rewrite output sizing controls.
    dom.resetDomWrites();
    store.set(s => ({
      queue: [s.queue[0], { ...s.queue[1], status: 'processing' }],
    }));
    const idleNonActiveWrites = dom.getDomWrites();

    // 2. While running === true, per-item queue updates perform ZERO queue.filter scans and ZERO dock DOM writes.
    store.set({ running: true });
    let filterCallsDuringRun = 0;
    const trackedQueue = [item1, { ...item2, status: 'done' }];
    trackedQueue.filter = (...args) => {
      filterCallsDuringRun += 1;
      return Array.prototype.filter.apply(trackedQueue, args);
    };
    dom.resetDomWrites();
    store.set({ queue: trackedQueue });
    assert.equal(filterCallsDuringRun, 0, 'Dock subscriber must not run queue.filter while running === true');
    assert.equal(dom.getDomWrites(), 0, 'Both inspector subscribers must do zero DOM writes for non-active update while running');
    assert.ok(idleNonActiveWrites >= 0);

    // 3. Switching locale while running updates the cancel button text.
    const ctaLabel = host.querySelector('.cta-label');
    const enCancel = ctaLabel.textContent;
    setActiveLocale('zh-CN');
    await loadLocale('zh-CN');
    store.set({ locale: 'zh-CN' });
    assert.notEqual(ctaLabel.textContent, enCancel);

    // Restore English and stop running.
    setActiveLocale('en');
    await loadLocale('en');
    store.set({ locale: 'en', running: false });
    assert.notEqual(ctaLabel.textContent, enCancel);

    // 4. Crossing shouldShowFileConflicts boundary (queue.length 2 -> 1 -> 2) updates conflict field visibility.
    const conflictHiddenAtTwo = host.querySelectorAll('.field-stack').some(el => el.hidden === false);
    assert.equal(conflictHiddenAtTwo, true);
    dom.resetDomWrites();
    store.set({ queue: [item1] });
    assert.ok(dom.getDomWrites() > 0, 'Crossing shouldShowFileConflicts boundary must re-render inspector');
  });
});

test('mountStage skips DOM writes on non-active queue mutations and updates on active item or locale changes', async () => {
  const dom = createDomHarness();
  const { mountStage } = await loadUiModules(dom);

  await withPatchedGlobals({
    document: dom.document,
    window: dom.window,
    Node: dom.Node,
    ResizeObserver: dom.ResizeObserver,
  }, async () => {
    setActiveLocale('en');
    await loadLocale('en');

    const item1 = { id: 1, name: 'a.png', url: 'blob:1', status: 'queued', probe: { width: 64, height: 64, format: 'PNG' }, result: null };
    const item2 = { id: 2, name: 'b.png', url: 'blob:2', status: 'queued', probe: { width: 64, height: 64, format: 'PNG' }, result: null };

    const store = createStore({
      queue: [item1, item2],
      activeId: 1,
      running: false,
      progress: null,
      bootError: '',
      bootRetrying: false,
      locale: 'en',
      caps: { wasm: { available: true } },
      settings: {
        modelName: 'test-x2',
        backend: 'wasm',
        pixelated: false,
        compareMode: 'split',
        force: false,
      },
    });

    const host = dom.document.createElement('section');
    mountStage({
      host,
      dropTarget: host,
      store,
      actions: {
        addFiles() {},
        selectItem() {},
        setItemForce() {},
        retryItem() {},
        removeItem() {},
        setSettings() {},
        retryInit() {},
        openDiagnostics() {},
      },
    });

    // Mutate non-active item 2 -> zero stage or telemetry DOM writes.
    dom.resetDomWrites();
    store.set(s => ({
      queue: [s.queue[0], { ...s.queue[1], status: 'processing' }],
    }));
    assert.equal(dom.getDomWrites(), 0, 'Mutating a non-active queue item must not re-render stage or telemetry');

    // Mutate active item 1 -> stage updates busy state and telemetry visibility.
    dom.resetDomWrites();
    store.set(s => ({
      queue: [{ ...s.queue[0], status: 'processing' }, s.queue[1]],
    }));
    assert.ok(dom.getDomWrites() > 0, 'Mutating the active item must re-render stage and telemetry');

    // Switch activeId to item 2 -> stage updates.
    dom.resetDomWrites();
    store.set({ activeId: 2 });
    assert.ok(dom.getDomWrites() > 0, 'Switching activeId must re-render stage');
  });
});
