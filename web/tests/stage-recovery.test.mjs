import assert from 'node:assert/strict';
import test from 'node:test';

import { loadLocale, setActiveLocale, t } from '../src/i18n/index.js';
import enLocale from '../src/i18n/locales/en.js';
import zhLocale from '../src/i18n/locales/zh-CN.js';
import { createStore } from '../src/store.js';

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
  const createdInputs = [];

  class FakeNode {}

  class FakeTextNode extends FakeNode {
    constructor(str) {
      super();
      this.textContent = String(str);
      this.parent = null;
    }
    remove() {
      if (!this.parent) return;
      const idx = this.parent.children.indexOf(this);
      if (idx >= 0) this.parent.children.splice(idx, 1);
      this.parent = null;
    }
  }

  class FakeSvg extends FakeNode {
    cloneNode() {
      return new FakeSvg();
    }
    setAttribute() {}
  }

  class FakeElement extends FakeNode {
    constructor(tagName) {
      super();
      this.tagName = tagName.toUpperCase();
      this.attributes = new Map();
      this.children = [];
      this.parent = null;
      this.hidden = false;
      this.disabled = false;
      this.value = '';
      this.checked = false;
      this.title = '';
      this.type = '';
      this.id = '';
      this.tabIndex = 0;
      this.naturalWidth = 0;
      this.naturalHeight = 0;
      this.clickCount = 0;
      this._textContent = '';
      this._classes = new Set();
      this._events = createEventTarget();
      this._styleMap = new Map();
      this.dataset = {};
      const el = this;
      this.style = new Proxy({
        setProperty(k, v) { el._styleMap.set(k, String(v)); },
        getPropertyValue(k) { return el._styleMap.get(k) ?? ''; },
        removeProperty(k) { el._styleMap.delete(k); },
      }, {
        get(target, prop) {
          if (prop in target) return target[prop];
          return el._styleMap.get(prop) ?? '';
        },
        set(target, prop, val) {
          el._styleMap.set(prop, String(val));
          return true;
        },
      });
      this.classList = {
        add: (...names) => { for (const n of names) this._classes.add(n); },
        remove: (...names) => { for (const n of names) this._classes.delete(n); },
        contains: name => this._classes.has(name),
        toggle: (name, force) => {
          const shouldHave = force === undefined ? !this._classes.has(name) : Boolean(force);
          if (shouldHave) this._classes.add(name);
          else this._classes.delete(name);
          return shouldHave;
        },
      };
      if (this.tagName === 'INPUT') createdInputs.push(this);
    }

    get textContent() {
      if (this._textContent) return this._textContent;
      return this.children.map(c => c.textContent ?? '').join('');
    }
    set textContent(val) {
      this._textContent = String(val);
      this.children = [];
    }

    get className() {
      return [...this._classes].join(' ');
    }
    set className(val) {
      this._classes = new Set(String(val).split(/\s+/).filter(Boolean));
    }

    get firstElementChild() {
      return this.children.find(c => c instanceof FakeElement) ?? null;
    }

    get nextElementSibling() {
      if (!this.parent) return null;
      const idx = this.parent.children.indexOf(this);
      for (let i = idx + 1; i < this.parent.children.length; i++) {
        if (this.parent.children[i] instanceof FakeElement) return this.parent.children[i];
      }
      return null;
    }

    get clientWidth() { return 800; }
    get clientHeight() { return 600; }
    get offsetHeight() { return 36; }

    getBoundingClientRect() {
      return { left: 0, top: 0, width: 800, height: 600, right: 800, bottom: 600 };
    }

    append(...nodes) {
      for (const n of nodes) {
        if (n instanceof FakeNode) n.parent = this;
        this.children.push(n);
      }
    }

    insertBefore(node, ref) {
      if (node.parent) node.remove();
      node.parent = this;
      const idx = ref ? this.children.indexOf(ref) : -1;
      if (idx >= 0) this.children.splice(idx, 0, node);
      else this.children.push(node);
      return node;
    }

    replaceChildren(...nodes) {
      for (const c of this.children) c.parent = null;
      this.children = [];
      this.append(...nodes);
    }

    remove() {
      if (!this.parent) return;
      const idx = this.parent.children.indexOf(this);
      if (idx >= 0) this.parent.children.splice(idx, 1);
      this.parent = null;
    }

    setAttribute(name, val) { this.attributes.set(name, String(val)); }
    getAttribute(name) { return this.attributes.has(name) ? this.attributes.get(name) : null; }
    removeAttribute(name) { this.attributes.delete(name); }

    addEventListener(type, fn, opts) { this._events.addEventListener(type, fn, opts); }
    removeEventListener(type, fn, opts) { this._events.removeEventListener(type, fn, opts); }

    dispatch(type, event = {}) {
      const ev = {
        target: this,
        currentTarget: this,
        preventDefault() { this.defaultPrevented = true; },
        stopPropagation() {},
        defaultPrevented: false,
        ...event,
      };
      this._events.dispatch(type, ev);
      return ev;
    }

    click() {
      this.clickCount++;
      return this.dispatch('click');
    }

    matches(selector) {
      return selector.split(',').some(part => {
        const s = part.trim();
        if (s.startsWith('.')) return this._classes.has(s.slice(1));
        if (s.startsWith('[')) {
          const m = s.match(/^\[([^=\]]+)(?:="([^"]*)")?\]$/);
          if (!m) return false;
          const attr = this.getAttribute(m[1]);
          return m[2] === undefined ? attr !== null : attr === m[2];
        }
        return this.tagName === s.toUpperCase();
      });
    }

    closest(selector) {
      let cur = this;
      while (cur) {
        if (cur.matches(selector)) return cur;
        cur = cur.parent;
      }
      return null;
    }

    querySelector(selector) {
      for (const child of this.children) {
        if (child instanceof FakeElement) {
          if (child.matches(selector)) return child;
          const found = child.querySelector(selector);
          if (found) return found;
        }
      }
      return null;
    }

    querySelectorAll(selector, out = []) {
      for (const child of this.children) {
        if (child instanceof FakeElement) {
          if (child.matches(selector)) out.push(child);
          child.querySelectorAll(selector, out);
        }
      }
      return out;
    }

    showModal() { this.open = true; }
    close() { this.open = false; }
    setPointerCapture() {}
    focus() {}
  }

  const docEvents = createEventTarget();
  const winEvents = createEventTarget();
  const body = new FakeElement('body');

  const fakeDoc = {
    hidden: false,
    activeElement: null,
    body,
    createElement(tag) {
      if (tag === 'template') {
        return { innerHTML: '', content: { firstChild: new FakeSvg() } };
      }
      return new FakeElement(tag);
    },
    createTextNode(str) {
      return new FakeTextNode(str);
    },
    querySelector() {
      return null;
    },
    addEventListener: docEvents.addEventListener,
    removeEventListener: docEvents.removeEventListener,
  };

  const fakeWin = {
    devicePixelRatio: 1,
    isSecureContext: false,
    addEventListener: winEvents.addEventListener,
    removeEventListener: winEvents.removeEventListener,
    dispatch(type, event = {}) {
      const ev = {
        target: body,
        preventDefault() { this.defaultPrevented = true; },
        defaultPrevented: false,
        ...event,
      };
      winEvents.dispatch(type, ev);
      return ev;
    },
  };

  class FakeResizeObserver {
    observe() {}
    disconnect() {}
  }

  const patches = {
    Node: FakeNode,
    document: fakeDoc,
    window: fakeWin,
    matchMedia: () => ({ matches: false }),
    ResizeObserver: FakeResizeObserver,
    requestAnimationFrame: cb => globalThis.setTimeout(() => cb(16), 0),
    cancelAnimationFrame: id => globalThis.clearTimeout(id),
  };

  const saved = [];
  for (const [k, v] of Object.entries(patches)) {
    saved.push([k, Object.getOwnPropertyDescriptor(globalThis, k)]);
    Object.defineProperty(globalThis, k, { value: v, configurable: true, writable: true });
  }

  return {
    FakeElement,
    win: fakeWin,
    doc: fakeDoc,
    createdInputs,
    restore() {
      for (const [k, desc] of saved.reverse()) {
        if (desc) Object.defineProperty(globalThis, k, desc);
        else delete globalThis[k];
      }
    },
  };
}

function makeBaseState(overrides = {}) {
  return {
    tab: 'workbench',
    locale: 'en',
    running: false,
    progress: null,
    bootError: '',
    bootErrorDetail: '',
    bootRetrying: false,
    folderExport: null,
    downloads: {},
    modelsLoading: false,
    models: [
      { name: 'Real-ESRGANv3-general-x4', scale: 4, installed: true, scene: 'general', recommended: true },
    ],
    caps: {
      webgpu: { available: true },
      wasm: { available: true, threads: 4 },
      webnn: { available: false },
    },
    settings: {
      compareMode: 'split',
      pixelated: false,
      modelName: 'Real-ESRGANv3-general-x4',
      backend: 'auto',
      webnnDevice: 'gpu',
      webnnPower: 'default',
      outputFormat: 'follow',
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
    queue: [],
    activeId: null,
    ...overrides,
  };
}

function makeItem(id, { status = 'queued', error = '' } = {}) {
  return {
    id,
    name: `img-${id}.png`,
    url: `blob:before-${id}`,
    status,
    error,
    probe: { width: 512, height: 512 },
    result: null,
  };
}

test('stage failure overlay Retry calls retryItem(activeId) without starting other queued items', async () => {
  const dom = createDomHarness();
  try {
    const { mountStage } = await import('../src/ui/stage.js');
    const item1 = makeItem(1, { status: 'failed', error: 'ERR_OOM' });
    const item2 = makeItem(2, { status: 'queued' });
    const store = createStore(makeBaseState({
      queue: [item1, item2],
      activeId: 1,
    }));

    const calls = { startProcessing: 0, retryItem: [], retryOnWasm: [] };
    const actions = {
      setSettings: patch => store.set(s => ({ settings: { ...s.settings, ...patch } })),
      selectItem: id => store.set({ activeId: id }),
      startProcessing: () => { calls.startProcessing++; },
      retryItem: id => { calls.retryItem.push(id); },
      retryOnWasm: id => { calls.retryOnWasm.push(id); },
      removeItem: () => {},
      setItemForce: () => {},
      addFiles: () => {},
      loadSample: () => {},
      retryInit: () => {},
    };

    const host = new dom.FakeElement('section');
    const dropTarget = new dom.FakeElement('div');
    mountStage({ host, dropTarget, store, actions });

    const failure = host.querySelector('.failure');
    assert.equal(failure.hidden, false);

    const failButtons = failure.querySelectorAll('button');
    const retryBtn = failButtons.find(b => b.textContent === t('common.retry'));
    assert.ok(retryBtn, 'expected Retry button in failure overlay');
    assert.equal(retryBtn.disabled, false);

    retryBtn.click();
    assert.deepEqual(calls.retryItem, [1]);
    assert.equal(calls.startProcessing, 0);

    // During bootError, Retry on a persisted failed item is disabled and guarded
    store.set({ bootError: 'WASM failed to load' });
    assert.equal(retryBtn.disabled, true);
    retryBtn.click();
    assert.deepEqual(calls.retryItem, [1], 'retryItem must not fire while bootError is active');
  } finally {
    dom.restore();
  }
});

test('bootError isolates stage inputs, renders recovery card actions, and restores on recovery', async () => {
  const dom = createDomHarness();
  try {
    const { mountStage } = await import('../src/ui/stage.js');
    const store = createStore(makeBaseState({
      bootError: 'WebAssembly runtime initialization failed',
      bootRetrying: false,
      queue: [],
      activeId: null,
    }));

    const calls = { addFiles: 0, loadSample: 0, retryInit: 0 };
    const actions = {
      setSettings: patch => store.set(s => ({ settings: { ...s.settings, ...patch } })),
      selectItem: id => store.set({ activeId: id }),
      startProcessing: () => {},
      retryItem: () => {},
      retryOnWasm: () => {},
      removeItem: () => {},
      setItemForce: () => {},
      addFiles: () => { calls.addFiles++; },
      loadSample: () => { calls.loadSample++; },
      retryInit: () => { calls.retryInit++; },
    };

    const host = new dom.FakeElement('section');
    const dropTarget = new dom.FakeElement('div');
    mountStage({ host, dropTarget, store, actions });

    // Recovery card shown, empty dropzone hidden
    assert.equal(host.dataset.state, 'boot-error');
    const emptyEl = host.querySelector('.stage-empty');
    const recoveryEl = host.querySelector('.stage-boot-error');
    assert.equal(emptyEl.hidden, true);
    assert.equal(recoveryEl.hidden, false);

    // Reload engine + Diagnostics buttons work and respect bootRetrying
    const reloadBtn = recoveryEl.querySelector('.boot-recovery-reload');
    const diagBtn = recoveryEl.querySelector('.boot-recovery-diag');
    assert.equal(reloadBtn.textContent, t('stage.bootReload'));
    assert.equal(reloadBtn.disabled, false);
    assert.equal(diagBtn.textContent, t('stage.bootDiagnostics'));

    reloadBtn.click();
    assert.equal(calls.retryInit, 1);

    store.set({ bootRetrying: true });
    assert.equal(reloadBtn.disabled, true);
    assert.equal(reloadBtn.textContent, t('boot.retrying'));

    diagBtn.click();
    assert.equal(store.get().tab, 'runtime');
    store.set({ tab: 'workbench', bootRetrying: false });

    // Dropzone click, Choose images, Select folder, and Demo cards are blocked during bootError
    const inputsBefore = dom.createdInputs.length;
    const dropzone = host.querySelector('.dropzone');
    const dzButtons = dropzone.querySelectorAll('button');
    dropzone.click();
    for (const btn of dzButtons) {
      assert.equal(btn.disabled, true);
      btn.click();
    }
    assert.equal(dom.createdInputs.length, inputsBefore, 'no file picker input opened during bootError');

    const demoBtn = host.querySelector('.demo-card');
    assert.equal(demoBtn.disabled, true);
    demoBtn.click();
    assert.equal(calls.loadSample, 0);

    // Drag-and-drop listeners return early during bootError
    const fileDataTransfer = { types: ['Files'], files: [{ name: 'a.png', type: 'image/png' }], dropEffect: '' };
    dropTarget.dispatch('dragenter', { dataTransfer: fileDataTransfer });
    assert.equal(host.dataset.drag, undefined);
    const overEv = dropTarget.dispatch('dragover', { dataTransfer: fileDataTransfer });
    assert.equal(overEv.defaultPrevented, false);
    dropTarget.dispatch('dragleave', { dataTransfer: fileDataTransfer });
    const dropEv = dropTarget.dispatch('drop', { dataTransfer: fileDataTransfer });
    await Promise.resolve();
    assert.equal(dropEv.defaultPrevented, false);
    assert.equal(calls.addFiles, 0);

    // Once retryInit clears bootError, dropzone, demo gallery, and drag-and-drop restore cleanly
    store.set({ bootError: '', bootRetrying: false });
    assert.equal(host.dataset.state, 'empty');
    assert.equal(emptyEl.hidden, false);
    assert.equal(recoveryEl.hidden, true);
    assert.equal(demoBtn.disabled, false);
    demoBtn.click();
    assert.equal(calls.loadSample, 1);

    dropTarget.dispatch('dragenter', { dataTransfer: fileDataTransfer });
    assert.equal(host.dataset.drag, 'true');
    const overAfter = dropTarget.dispatch('dragover', { dataTransfer: fileDataTransfer });
    assert.equal(overAfter.defaultPrevented, true);
  } finally {
    dom.restore();
  }
});

test('workbench paste handler ignores files during bootError and accepts them after recovery', async () => {
  const dom = createDomHarness();
  try {
    const { mountWorkbench } = await import('../src/ui/workbench.js');
    const store = createStore(makeBaseState({
      bootError: 'WASM boot failed',
    }));

    const added = [];
    const actions = {
      setSettings: patch => store.set(s => ({ settings: { ...s.settings, ...patch } })),
      selectItem: id => store.set({ activeId: id }),
      startProcessing: () => {},
      retryItem: () => {},
      retryOnWasm: () => {},
      removeItem: () => {},
      clearQueue: () => {},
      setItemForce: () => {},
      addFiles: files => { added.push(files); },
      loadSample: () => {},
      retryInit: () => {},
      copyItem: () => {},
      downloadItem: () => {},
      saveToFolder: () => {},
      downloadZip: () => {},
      cancelRun: () => {},
      downloadModel: () => {},
      cancelDownload: () => {},
    };

    const root = new dom.FakeElement('div');
    mountWorkbench({ root, store, actions });

    const fakeFile = { name: 'clip.png', type: 'image/png' };
    const blockedEv = dom.win.dispatch('paste', {
      clipboardData: { files: [fakeFile] },
    });
    assert.equal(blockedEv.defaultPrevented, false);
    assert.equal(added.length, 0);

    // Clear bootError -> paste works immediately without reload
    store.set({ bootError: '' });
    const okEv = dom.win.dispatch('paste', {
      clipboardData: { files: [fakeFile] },
    });
    assert.equal(okEv.defaultPrevented, true);
    assert.equal(added.length, 1);
    assert.deepEqual(added[0], [fakeFile]);
  } finally {
    dom.restore();
  }
});

test('inspector CTA shows locked Engine offline state during bootError instead of Backend unavailable', async () => {
  const dom = createDomHarness();
  try {
    const { mountInspector } = await import('../src/ui/inspector.js');
    const item1 = makeItem(1, { status: 'queued' });
    const store = createStore(makeBaseState({
      bootError: 'WebAssembly runtime initialization failed',
      caps: {
        webgpu: { available: false },
        wasm: { available: false },
        webnn: { available: false },
      },
      queue: [item1],
      activeId: 1,
    }));

    let started = 0;
    const actions = {
      setSettings: patch => store.set(s => ({ settings: { ...s.settings, ...patch } })),
      startProcessing: () => { started++; },
      cancelRun: () => {},
      downloadItem: () => {},
      copyItem: () => {},
      saveToFolder: () => {},
      downloadZip: () => {},
      downloadModel: () => {},
      cancelDownload: () => {},
    };

    const host = new dom.FakeElement('aside');
    mountInspector({ host, store, actions });

    const cta = host.querySelector('.btn-cta');
    const ctaLabel = host.querySelector('.cta-label');
    const ctaHint = host.querySelector('.cta-hint');

    assert.equal(cta.getAttribute('aria-disabled'), 'true');
    assert.equal(cta.classList.contains('is-disabled'), true);
    assert.equal(ctaLabel.textContent, t('inspector.ctaEngineOffline'));
    assert.equal(ctaHint.hidden, false);
    assert.equal(ctaHint.textContent, t('inspector.hintEngineOffline'));
    assert.notEqual(ctaLabel.textContent, t('inspector.ctaBackendUnavailable'));
    assert.notEqual(ctaHint.textContent, t('inspector.hintSwitchBackend'));

    // Clicking locked CTA does not start processing
    cta.click();
    assert.equal(started, 0);

    // Even if queue is empty while bootError is active, CTA still shows Engine offline
    store.set({ queue: [], activeId: null });
    assert.equal(ctaLabel.textContent, t('inspector.ctaEngineOffline'));
    assert.equal(ctaHint.textContent, t('inspector.hintEngineOffline'));

    // When bootError clears and backends become available, normal CTA restores without reload
    store.set({
      bootError: '',
      caps: { webgpu: { available: true }, wasm: { available: true, threads: 4 }, webnn: { available: false } },
      queue: [item1],
      activeId: 1,
    });
    assert.equal(cta.getAttribute('aria-disabled'), null);
    assert.equal(cta.classList.contains('is-disabled'), false);
    assert.equal(ctaLabel.textContent, t('inspector.ctaStart'));
    assert.equal(ctaHint.hidden, true);
  } finally {
    dom.restore();
  }
});

test('boot recovery and engine offline locale keys exist in en and zh-CN', () => {
  const requiredStageKeys = ['bootOfflineTitle', 'bootOfflineDesc', 'bootReload', 'bootDiagnostics'];
  const requiredInspectorKeys = ['ctaEngineOffline', 'hintEngineOffline'];

  for (const key of requiredStageKeys) {
    assert.equal(typeof enLocale.stage[key], 'string', `en stage.${key} missing`);
    assert.ok(enLocale.stage[key].length > 0, `en stage.${key} empty`);
    assert.equal(typeof zhLocale.stage[key], 'string', `zh-CN stage.${key} missing`);
    assert.ok(zhLocale.stage[key].length > 0, `zh-CN stage.${key} empty`);
  }
  for (const key of requiredInspectorKeys) {
    assert.equal(typeof enLocale.inspector[key], 'string', `en inspector.${key} missing`);
    assert.ok(enLocale.inspector[key].length > 0, `en inspector.${key} empty`);
    assert.equal(typeof zhLocale.inspector[key], 'string', `zh-CN inspector.${key} missing`);
    assert.ok(zhLocale.inspector[key].length > 0, `zh-CN inspector.${key} empty`);
  }
});
