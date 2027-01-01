import assert from 'node:assert/strict';
import test from 'node:test';
import { setTimeout as delay } from 'node:timers/promises';

import { createActions } from '../src/actions.js';
import { loadLocale, setActiveLocale } from '../src/i18n/index.js';
import {
  THUMBNAIL_MAX_EDGE,
  createThumbnailBlob,
  decodeInputImage,
  encodeOutputImage,
  releaseSharedDecodeSurface,
} from '../src/runtime/image-io.js';
import { createStore } from '../src/store.js';

setActiveLocale('en');
await loadLocale('en');

const { Blob, ImageData: NativeImageData } = globalThis;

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

function createFakeDomHarness() {
  class FakeNode {}

  class FakeTextNode extends FakeNode {
    constructor(text) {
      super();
      this.textContent = text;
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
      this.naturalWidth = 0;
      this.naturalHeight = 0;
      this.textContent = '';
      this._classes = new Set();
      this._listeners = new Map();
      this._styleMap = new Map();
      this.dataset = {};
      this.style = new Proxy({
        setProperty: (k, v) => this._styleMap.set(k, String(v)),
        getPropertyValue: k => this._styleMap.get(k) ?? '',
      }, {
        get: (target, prop) => (prop in target ? target[prop] : (this._styleMap.get(prop) ?? '')),
        set: (_target, prop, value) => {
          this._styleMap.set(prop, String(value));
          return true;
        },
      });
      this.classList = {
        add: (...names) => { for (const n of names) this._classes.add(n); },
        remove: (...names) => { for (const n of names) this._classes.delete(n); },
        toggle: (name, force) => {
          if (force === undefined) {
            if (this._classes.has(name)) { this._classes.delete(name); return false; }
            this._classes.add(name);
            return true;
          }
          if (force) this._classes.add(name);
          else this._classes.delete(name);
          return Boolean(force);
        },
        contains: name => this._classes.has(name),
      };
    }

    get className() {
      return [...this._classes].join(' ');
    }

    set className(val) {
      this._classes = new Set(String(val).split(/\s+/).filter(Boolean));
    }

    get src() {
      return this.attributes.get('src') ?? '';
    }

    set src(val) {
      this.attributes.set('src', String(val));
    }

    get decoding() {
      return this.attributes.get('decoding') ?? '';
    }

    set decoding(val) {
      this.attributes.set('decoding', String(val));
    }

    get loading() {
      return this.attributes.get('loading') ?? '';
    }

    set loading(val) {
      this.attributes.set('loading', String(val));
    }

    get firstChild() {
      return this.children[0] ?? null;
    }

    get childNodes() {
      return this.children;
    }

    get clientWidth() {
      return this._classes.has('viewport') ? 800 : 0;
    }

    get clientHeight() {
      return this._classes.has('viewport') ? 600 : 0;
    }

    get offsetHeight() {
      return this._classes.has('zoom-group') ? 36 : 0;
    }

    getBoundingClientRect() {
      return { left: 0, top: 0, width: 800, height: 600, right: 800, bottom: 600 };
    }

    append(...nodes) {
      for (const n of nodes) {
        if (n instanceof FakeElement) n.parent = this;
        this.children.push(n);
      }
    }

    appendChild(node) {
      if (node instanceof FakeElement) node.parent = this;
      this.children.push(node);
      return node;
    }

    insertBefore(node, ref) {
      const existing = this.children.indexOf(node);
      if (existing !== -1) this.children.splice(existing, 1);
      if (node instanceof FakeElement) node.parent = this;
      if (!ref) {
        this.children.push(node);
      } else {
        const idx = this.children.indexOf(ref);
        if (idx === -1) this.children.push(node);
        else this.children.splice(idx, 0, node);
      }
      return node;
    }

    remove() {
      if (!this.parent) return;
      const idx = this.parent.children.indexOf(this);
      if (idx !== -1) this.parent.children.splice(idx, 1);
      this.parent = null;
    }

    setAttribute(name, value) {
      this.attributes.set(name, String(value));
    }

    getAttribute(name) {
      return this.attributes.has(name) ? this.attributes.get(name) : null;
    }

    hasAttribute(name) {
      return this.attributes.has(name);
    }

    removeAttribute(name) {
      this.attributes.delete(name);
    }

    addEventListener(type, fn) {
      if (!this._listeners.has(type)) this._listeners.set(type, new Set());
      this._listeners.get(type).add(fn);
    }

    removeEventListener(type, fn) {
      this._listeners.get(type)?.delete(fn);
    }

    querySelector(selector) {
      if (selector.startsWith('.')) {
        return this.findByClass(selector.slice(1));
      }
      return null;
    }

    scrollIntoView() {}

    findAllByClass(cls, out = []) {
      if (this._classes.has(cls)) out.push(this);
      for (const ch of this.children) {
        if (ch instanceof FakeElement) ch.findAllByClass(cls, out);
      }
      return out;
    }

    findByClass(cls) {
      return this.findAllByClass(cls)[0] ?? null;
    }
  }

  class FakeResizeObserver {
    observe() {}
    unobserve() {}
    disconnect() {}
  }

  const fakeDocument = {
    createElement(tag) {
      if (tag === 'template') {
        return {
          _html: '',
          content: { firstChild: new FakeSvg() },
          set innerHTML(v) { this._html = v; },
          get innerHTML() { return this._html; },
        };
      }
      return new FakeElement(tag);
    },
    createElementNS(_ns, tag) {
      if (tag === 'svg') return new FakeSvg();
      return new FakeElement(tag);
    },
    createTextNode(text) {
      return new FakeTextNode(text);
    },
    querySelector() {
      return null;
    },
    addEventListener() {},
    removeEventListener() {},
    hidden: false,
    activeElement: null,
  };

  const fakeWindow = {
    devicePixelRatio: 1,
    addEventListener() {},
    removeEventListener() {},
  };

  return {
    FakeElement,
    FakeNode,
    globals: {
      Node: FakeNode,
      document: fakeDocument,
      window: fakeWindow,
      ResizeObserver: FakeResizeObserver,
      matchMedia: () => ({ matches: false }),
      requestAnimationFrame: fn => globalThis.setTimeout(fn, 0),
      cancelAnimationFrame: id => globalThis.clearTimeout(id),
    },
  };
}

test('createThumbnailBlob downscales to max edge 96px, avoids upscaling, and resets canvas to 0x0 on success and failure', async () => {
  const createdCanvases = [];

  class SpyOffscreenCanvas {
    constructor(width, height) {
      this.width = width;
      this.height = height;
      this.initialWidth = width;
      this.initialHeight = height;
      this.drawCalls = [];
      createdCanvases.push(this);
    }

    getContext(type) {
      assert.equal(type, '2d');
      return {
        imageSmoothingEnabled: false,
        imageSmoothingQuality: 'low',
        drawImage: (bmp, dx, dy, dw, dh) => {
          this.drawCalls.push({ bmp, dx, dy, dw, dh });
        },
      };
    }

    async convertToBlob({ type }) {
      if (this.shouldFail) throw new Error('encode failed');
      return new Blob([new Uint8Array([1, 2, 3, 4])], { type });
    }
  }

  let closedCount = 0;
  let nextDims = { width: 1920, height: 1080 };

  await withPatchedGlobals({
    OffscreenCanvas: SpyOffscreenCanvas,
    createImageBitmap: async () => ({
      width: nextDims.width,
      height: nextDims.height,
      close() { closedCount += 1; },
    }),
  }, async () => {
    // 1. Landscape > 96px -> 96x54
    const blob1 = await createThumbnailBlob(makeFile('wide.png'));
    assert.equal(blob1.type, 'image/webp');
    assert.equal(createdCanvases.length, 1);
    assert.equal(createdCanvases[0].initialWidth, THUMBNAIL_MAX_EDGE);
    assert.equal(createdCanvases[0].initialHeight, 54);
    assert.equal(createdCanvases[0].width, 0);
    assert.equal(createdCanvases[0].height, 0);
    assert.equal(closedCount, 1);

    // 2. Portrait > 96px -> 48x96
    nextDims = { width: 400, height: 800 };
    await createThumbnailBlob(makeFile('tall.png'));
    assert.equal(createdCanvases[1].initialWidth, 48);
    assert.equal(createdCanvases[1].initialHeight, THUMBNAIL_MAX_EDGE);
    assert.equal(createdCanvases[1].width, 0);
    assert.equal(createdCanvases[1].height, 0);
    assert.equal(closedCount, 2);

    // 3. Small image <= 96px -> stays 64x48 (no upscaling)
    nextDims = { width: 64, height: 48 };
    await createThumbnailBlob(makeFile('small.png'));
    assert.equal(createdCanvases[2].initialWidth, 64);
    assert.equal(createdCanvases[2].initialHeight, 48);
    assert.equal(createdCanvases[2].width, 0);
    assert.equal(createdCanvases[2].height, 0);
    assert.equal(closedCount, 3);

    // 4. Failure during canvas encode still resets canvas to 0x0 and closes bitmap
    class FailingCanvas extends SpyOffscreenCanvas {
      constructor(w, h) {
        super(w, h);
        this.shouldFail = true;
      }
    }
    await withPatchedGlobals({ OffscreenCanvas: FailingCanvas }, async () => {
      await assert.rejects(() => createThumbnailBlob(makeFile('fail.png')), /encode failed/);
      const failedCanvas = createdCanvases.at(-1);
      assert.equal(failedCanvas.width, 0);
      assert.equal(failedCanvas.height, 0);
      assert.equal(closedCount, 4);
    });
  });
});

test('queue thumbnails bind to 96px thumbUrl with decoding=async, ignore full-res result.url, fall back on failure, and revoke on remove/clear', async () => {
  const dom = createFakeDomHarness();
  let urlSeq = 0;
  const createdUrls = new Map();
  const revokedUrls = [];
  const fakeUrl = {
    createObjectURL(blob) {
      urlSeq += 1;
      const u = `blob:test-${urlSeq}`;
      createdUrls.set(u, blob);
      return u;
    },
    revokeObjectURL(u) {
      revokedUrls.push(u);
    },
  };

  let failThumbFor = null;
  let holdThumbResolve = null;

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
      return new Blob([new Uint8Array([9, 8, 7])], { type });
    }
  }

  await withPatchedGlobals({
    ...dom.globals,
    URL: fakeUrl,
    OffscreenCanvas: StubOffscreenCanvas,
    createImageBitmap: async (file) => {
      if (file.name === failThumbFor) {
        throw new Error('corrupt image');
      }
      if (file.name === 'slow.png') {
        await new Promise(resolve => { holdThumbResolve = resolve; });
      }
      return { width: 2048, height: 1024, close() {} };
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
      probeImage: async () => ({ width: 2048, height: 1024, channels: 3, format: 'PNG', srMarker: null }),
      dispose: () => {},
    };

    const actions = createActions({ runtime, store, toast: () => {} });
    const host = new dom.FakeElement('aside');
    mountQueue({ host, store, actions });

    // 1. Add image -> thumbUrl generated and bound to img.q-thumb with decoding="async"
    await actions.addFiles([makeFile('photo.png')]);
    await delay(20);

    const item1 = store.get().queue[0];
    assert.ok(item1.url.startsWith('blob:test-'));
    assert.ok(item1.thumbUrl && item1.thumbUrl !== item1.url, 'Expected separate downscaled thumbUrl');
    assert.equal(item1.thumbFailed, false);

    const thumbs1 = host.findAllByClass('q-thumb');
    assert.equal(thumbs1.length, 1);
    assert.equal(thumbs1[0].getAttribute('decoding'), 'async');
    assert.equal(thumbs1[0].getAttribute('src'), item1.thumbUrl);

    // 2. Completing processing with full-res result.url must NOT replace thumb.src with result.url
    const resultUrl = fakeUrl.createObjectURL(new Blob([new Uint8Array([1, 2, 3])], { type: 'image/png' }));
    store.set(s => ({
      queue: s.queue.map(i => (i.id === item1.id
        ? { ...i, status: 'done', result: { url: resultUrl, outputWidth: 4096, outputHeight: 2048 } }
        : i)),
    }));
    assert.equal(thumbs1[0].getAttribute('src'), item1.thumbUrl);
    assert.notEqual(thumbs1[0].getAttribute('src'), resultUrl);

    // 3. Failed thumbnail generation falls back to item.url without blocking queuing
    failThumbFor = 'broken-thumb.png';
    await actions.addFiles([makeFile('broken-thumb.png')]);
    await delay(20);

    const item2 = store.get().queue.find(i => i.name === 'broken-thumb.png');
    assert.equal(item2.status, 'queued');
    assert.equal(item2.thumbUrl, null);
    assert.equal(item2.thumbFailed, true);

    const thumbs2 = host.findAllByClass('q-thumb');
    assert.equal(thumbs2[1].getAttribute('src'), item2.url);

    // 4. removeItem revokes both url, thumbUrl, and result.url
    actions.removeItem(item1.id);
    assert.ok(revokedUrls.includes(item1.url));
    assert.ok(revokedUrls.includes(item1.thumbUrl));
    assert.ok(revokedUrls.includes(resultUrl));

    // 5. Removing an item while its thumbnail is still in-flight revokes the late thumbnail URL immediately
    failThumbFor = null;
    await actions.addFiles([makeFile('slow.png')]);
    const slowItem = store.get().queue.find(i => i.name === 'slow.png');
    assert.ok(slowItem);
    assert.equal(slowItem.thumbUrl, null);
    // While pending, img.q-thumb must NOT eagerly bind to full-resolution slowItem.url
    const slowThumb = host.findAllByClass('q-thumb').at(-1);
    assert.equal(slowThumb.getAttribute('src'), null);

    const revokedBeforeRemove = revokedUrls.length;
    actions.removeItem(slowItem.id);
    assert.ok(revokedUrls.slice(revokedBeforeRemove).includes(slowItem.url));

    // Now let the in-flight thumbnail finish -> its newly created Blob URL must be immediately revoked
    const urlCountBeforeResolve = urlSeq;
    holdThumbResolve();
    await delay(20);
    if (urlSeq > urlCountBeforeResolve) {
      const lateUrl = `blob:test-${urlSeq}`;
      assert.ok(revokedUrls.includes(lateUrl), `Late thumbnail URL ${lateUrl} must be revoked`);
    }

    // 6. clearQueue revokes remaining items' URLs and thumbUrls
    await actions.addFiles([makeFile('c1.png'), makeFile('c2.png')]);
    await delay(20);
    const remaining = [...store.get().queue];
    assert.ok(remaining.length >= 2);
    actions.clearQueue();
    for (const item of remaining) {
      if (item.url) assert.ok(revokedUrls.includes(item.url));
      if (item.thumbUrl) assert.ok(revokedUrls.includes(item.thumbUrl));
    }
    assert.equal(store.get().queue.length, 0);
  });
});

test('stage gates lensImgBefore/lensImgAfter src to lens mode only and clears all four stage images on empty queue', async () => {
  const dom = createFakeDomHarness();

  await withPatchedGlobals(dom.globals, async () => {
    const { mountStage } = await import('../src/ui/stage.js');

    const item1 = {
      id: 1,
      name: 'a.png',
      url: 'blob:before-1',
      status: 'done',
      probe: { width: 800, height: 600 },
      result: {
        url: 'blob:after-1',
        inputWidth: 800,
        inputHeight: 600,
        outputWidth: 1600,
        outputHeight: 1200,
        scale: 2,
      },
    };
    const item2 = {
      id: 2,
      name: 'b.png',
      url: 'blob:before-2',
      status: 'done',
      probe: { width: 1000, height: 800 },
      result: {
        url: 'blob:after-2',
        inputWidth: 1000,
        inputHeight: 800,
        outputWidth: 2000,
        outputHeight: 1600,
        scale: 2,
      },
    };

    const store = createStore({
      tab: 'workbench',
      locale: 'en',
      running: false,
      progress: null,
      caps: { wasm: { available: true } },
      settings: {
        compareMode: 'split',
        pixelated: false,
        modelName: 'Real-ESRGANv3-general-x4',
        backend: 'webgpu',
        force: false,
      },
      queue: [item1, item2],
      activeId: item1.id,
    });

    const actions = {
      setSettings: patch => store.set(s => ({ settings: { ...s.settings, ...patch } })),
      selectItem: id => store.set({ activeId: id }),
      startProcessing: () => {},
      retryOnWasm: () => {},
      removeItem: () => {},
      setItemForce: () => {},
      addFiles: () => {},
      loadSample: () => {},
    };

    const host = new dom.FakeElement('section');
    const dropTarget = new dom.FakeElement('div');
    mountStage({ host, dropTarget, store, actions });

    const stageImgs = host.findAllByClass('img');
    const lensImgs = host.findAllByClass('lens-img');
    assert.equal(stageImgs.length, 2);
    assert.equal(lensImgs.length, 2);
    const [imgAfter, imgBefore] = stageImgs;
    const [lensImgBefore, lensImgAfter] = lensImgs;

    // 1. In split mode, main images are bound, lens images have NO src attribute
    assert.equal(imgBefore.getAttribute('src'), 'blob:before-1');
    assert.equal(imgAfter.getAttribute('src'), 'blob:after-1');
    assert.equal(lensImgBefore.getAttribute('src'), null);
    assert.equal(lensImgAfter.getAttribute('src'), null);

    // 2. Switching active item in split mode updates main images and keeps lens images without src
    store.set({ activeId: item2.id });
    assert.equal(imgBefore.getAttribute('src'), 'blob:before-2');
    assert.equal(imgAfter.getAttribute('src'), 'blob:after-2');
    assert.equal(lensImgBefore.getAttribute('src'), null);
    assert.equal(lensImgAfter.getAttribute('src'), null);

    // 3. Toggling into lens mode attaches both lens image src attributes
    store.set(s => ({ settings: { ...s.settings, compareMode: 'lens' } }));
    assert.equal(lensImgBefore.getAttribute('src'), 'blob:before-2');
    assert.equal(lensImgAfter.getAttribute('src'), 'blob:after-2');

    // 4. Switching active item while in lens mode updates both lens image src attributes
    store.set({ activeId: item1.id });
    assert.equal(lensImgBefore.getAttribute('src'), 'blob:before-1');
    assert.equal(lensImgAfter.getAttribute('src'), 'blob:after-1');

    // 5. Toggling out of lens mode detaches both lens image src attributes
    store.set(s => ({ settings: { ...s.settings, compareMode: 'split' } }));
    assert.equal(lensImgBefore.getAttribute('src'), null);
    assert.equal(lensImgAfter.getAttribute('src'), null);

    // 6. Clearing the queue (even from lens mode) removes src from all 4 stage image elements
    store.set(s => ({ settings: { ...s.settings, compareMode: 'lens' } }));
    assert.equal(lensImgBefore.getAttribute('src'), 'blob:before-1');
    assert.equal(lensImgAfter.getAttribute('src'), 'blob:after-1');

    store.set({ queue: [], activeId: null });
    assert.equal(imgBefore.getAttribute('src'), null);
    assert.equal(imgAfter.getAttribute('src'), null);
    assert.equal(lensImgBefore.getAttribute('src'), null);
    assert.equal(lensImgAfter.getAttribute('src'), null);
  });
});

test('decodeInputImage resets sharedDecodeSurface canvas to 0x0 on return and throw', async () => {
  releaseSharedDecodeSurface();
  const createdCanvases = [];
  let shouldThrowReadback = false;

  class SpyDecodeCanvas {
    constructor(width, height) {
      this.width = width;
      this.height = height;
      createdCanvases.push(this);
    }

    getContext() {
      return {
        drawImage() {},
        getImageData: (_x, _y, w, h) => {
          if (shouldThrowReadback) throw new Error('readback failed');
          return { data: new Uint8ClampedArray(w * h * 4).fill(255) };
        },
      };
    }
  }

  const fakePng = makeFile('sample.png', [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0]);
  const wasmBridge = { probeSrMarker: () => null };

  await withPatchedGlobals({
    OffscreenCanvas: SpyDecodeCanvas,
    createImageBitmap: async () => ({ width: 32, height: 24, close() {} }),
  }, async () => {
    try {
      // 1. Normal decode resets sharedDecodeSurface.canvas to 0x0 immediately
      const decoded = await decodeInputImage(fakePng, wasmBridge);
      assert.equal(decoded.width, 32);
      assert.equal(decoded.height, 24);
      assert.equal(createdCanvases.length, 1);
      assert.equal(createdCanvases[0].width, 0);
      assert.equal(createdCanvases[0].height, 0);

      // 2. Throwing during getImageData still resets sharedDecodeSurface.canvas to 0x0
      shouldThrowReadback = true;
      await assert.rejects(() => decodeInputImage(fakePng, wasmBridge), /readback failed/);
      assert.equal(createdCanvases.length, 1, 'sharedDecodeSurface should be reused before idle release');
      assert.equal(createdCanvases[0].width, 0);
      assert.equal(createdCanvases[0].height, 0);
    } finally {
      releaseSharedDecodeSurface();
    }
  });
});

test('lossy WebP encodeOutputImage resets temporary 2D canvas to 0x0 on return and throw', async () => {
  const createdCanvases = [];
  let shouldThrowEncode = false;

  class SpyEncodeCanvas {
    constructor(width, height) {
      this.width = width;
      this.height = height;
      createdCanvases.push(this);
    }

    getContext() {
      return {
        putImageData() {},
      };
    }

    async convertToBlob({ type }) {
      if (shouldThrowEncode) throw new Error('webp encode failed');
      return new Blob([new Uint8Array([0x52, 0x49, 0x46, 0x46])], { type });
    }
  }

  const FakeImageData = NativeImageData || class FakeImageData {
    constructor(data, width, height) {
      this.data = data;
      this.width = width;
      this.height = height;
    }
  };

  const pixels = new Uint8Array(16 * 12 * 3).fill(128);
  const wasmBridge = {};

  await withPatchedGlobals({
    OffscreenCanvas: SpyEncodeCanvas,
    ImageData: FakeImageData,
  }, async () => {
    // 1. Normal lossy WebP encode resets canvas to 0x0
    const out = await encodeOutputImage(wasmBridge, pixels, 16, 12, 3, {
      outputFormat: 'webp',
      webpLossless: false,
      quality: 85,
    });
    assert.equal(out.mimeType, 'image/webp');
    assert.equal(createdCanvases.length, 1);
    assert.equal(createdCanvases[0].width, 0);
    assert.equal(createdCanvases[0].height, 0);

    // 2. Throwing during canvasEncodeBlob still resets canvas to 0x0
    shouldThrowEncode = true;
    await assert.rejects(() => encodeOutputImage(wasmBridge, pixels, 16, 12, 3, {
      outputFormat: 'webp',
      webpLossless: false,
      quality: 85,
    }), /webp encode failed/);
    assert.equal(createdCanvases.length, 2);
    assert.equal(createdCanvases[1].width, 0);
    assert.equal(createdCanvases[1].height, 0);
  });
});
