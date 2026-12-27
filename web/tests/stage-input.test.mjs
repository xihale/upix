import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';

import { loadLocale, setActiveLocale } from '../src/i18n/index.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const webRoot = path.resolve(__dirname, '..');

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

function createStageHarness({
  viewportRect = { left: 100, top: 50, width: 800, height: 600 },
  capsuleHeight = 36,
  dpr = 1,
} = {}) {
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

  const metrics = {
    layoutReads: {
      clientWidth: 0,
      clientHeight: 0,
      offsetHeight: 0,
      getBoundingClientRect: 0,
    },
    writes: {
      canvasSize: 0,
      canvasTransform: 0,
      lensLoupeSize: 0,
      lensLoupeTransform: 0,
      lensImgSize: 0,
      lensImgTransform: 0,
      splitProp: 0,
      handleAria: 0,
      zoomReadout: 0,
      zoomBtnAria: 0,
      zoomedDataset: 0,
    },
    ops: [],
    reset() {
      for (const k of Object.keys(this.layoutReads)) this.layoutReads[k] = 0;
      for (const k of Object.keys(this.writes)) this.writes[k] = 0;
      this.ops.length = 0;
    },
  };

  let curRect = { ...viewportRect };
  let curCapsuleH = capsuleHeight;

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
      this._textContent = '';
      this._classes = new Set();
      this._events = createEventTarget();
      this._styleMap = new Map();
      this._rawDataset = {};

      const el = this;
      this.dataset = new Proxy(this._rawDataset, {
        set(target, prop, value) {
          target[prop] = String(value);
          if (prop === 'zoomed' && el._classes.has('viewport')) {
            metrics.writes.zoomedDataset++;
            metrics.ops.push('write:dataset.zoomed');
          }
          return true;
        },
        deleteProperty(target, prop) {
          delete target[prop];
          return true;
        },
      });

      this.style = new Proxy({
        setProperty(k, v) {
          el._styleMap.set(k, String(v));
          if (k === '--split' && el._classes.has('viewport')) {
            metrics.writes.splitProp++;
            metrics.ops.push('write:--split');
          }
        },
        getPropertyValue(k) {
          return el._styleMap.get(k) ?? '';
        },
      }, {
        get(target, prop) {
          if (prop in target) return target[prop];
          return el._styleMap.get(prop) ?? '';
        },
        set(target, prop, value) {
          el._styleMap.set(prop, String(value));
          if (el._classes.has('canvas')) {
            if (prop === 'width' || prop === 'height') {
              metrics.writes.canvasSize++;
              metrics.ops.push(`write:canvas.${prop}`);
            } else if (prop === 'transform') {
              metrics.writes.canvasTransform++;
              metrics.ops.push('write:canvas.transform');
            }
          } else if (el._classes.has('lens-loupe')) {
            if (prop === 'width' || prop === 'height') {
              metrics.writes.lensLoupeSize++;
              metrics.ops.push(`write:lensLoupe.${prop}`);
            } else if (prop === 'transform') {
              metrics.writes.lensLoupeTransform++;
              metrics.ops.push('write:lensLoupe.transform');
            }
          } else if (el._classes.has('lens-img')) {
            if (prop === 'width' || prop === 'height') {
              metrics.writes.lensImgSize++;
              metrics.ops.push(`write:lensImg.${prop}`);
            } else if (prop === 'transform') {
              metrics.writes.lensImgTransform++;
              metrics.ops.push('write:lensImg.transform');
            }
          }
          return true;
        },
      });

      this.classList = {
        add: (...names) => { for (const n of names) this._classes.add(n); },
        remove: (...names) => { for (const n of names) this._classes.delete(n); },
        contains: name => this._classes.has(name),
      };
    }

    get textContent() {
      return this._textContent;
    }

    set textContent(v) {
      this._textContent = String(v);
      if (this._classes.has('zoom-readout')) {
        metrics.writes.zoomReadout++;
        metrics.ops.push('write:zoomReadout');
      }
    }

    get className() {
      return [...this._classes].join(' ');
    }

    set className(val) {
      this._classes = new Set(String(val).split(/\s+/).filter(Boolean));
    }

    get clientWidth() {
      if (this._classes.has('viewport')) {
        metrics.layoutReads.clientWidth++;
        metrics.ops.push('read:clientWidth');
        return curRect.width;
      }
      return 0;
    }

    get clientHeight() {
      if (this._classes.has('viewport')) {
        metrics.layoutReads.clientHeight++;
        metrics.ops.push('read:clientHeight');
        return curRect.height;
      }
      return 0;
    }

    get offsetHeight() {
      if (this._classes.has('zoom-group')) {
        metrics.layoutReads.offsetHeight++;
        metrics.ops.push('read:offsetHeight');
        return curCapsuleH;
      }
      return 0;
    }

    getBoundingClientRect() {
      if (this._classes.has('viewport')) {
        metrics.layoutReads.getBoundingClientRect++;
        metrics.ops.push('read:getBoundingClientRect');
        return {
          left: curRect.left,
          top: curRect.top,
          width: curRect.width,
          height: curRect.height,
          right: curRect.left + curRect.width,
          bottom: curRect.top + curRect.height,
        };
      }
      return { left: 0, top: 0, width: 0, height: 0, right: 0, bottom: 0 };
    }

    append(...nodes) {
      for (const n of nodes) {
        if (n instanceof FakeElement) n.parent = this;
        this.children.push(n);
      }
    }

    setAttribute(name, value) {
      this.attributes.set(name, String(value));
      if (this._classes.has('curtain-handle') && (name === 'aria-valuenow' || name === 'aria-valuetext')) {
        metrics.writes.handleAria++;
        metrics.ops.push(`write:handle.${name}`);
      }
      if (this._classes.has('zoom-btn') && this._rawDataset.zoom !== undefined && name === 'aria-pressed') {
        metrics.writes.zoomBtnAria++;
        metrics.ops.push('write:zoomBtn.aria-pressed');
      }
    }

    getAttribute(name) {
      return this.attributes.has(name) ? this.attributes.get(name) : null;
    }

    removeAttribute(name) {
      this.attributes.delete(name);
    }

    addEventListener(type, fn, opts) {
      this._events.addEventListener(type, fn, opts);
    }

    removeEventListener(type, fn, opts) {
      this._events.removeEventListener(type, fn, opts);
    }

    dispatch(type, event = {}) {
      const ev = {
        target: this,
        preventDefault() { this.defaultPrevented = true; },
        defaultPrevented: false,
        ...event,
      };
      this._events.dispatch(type, ev);
      return ev;
    }

    matches(selector) {
      return selector.split(',').some(part => {
        const s = part.trim();
        if (s.startsWith('.')) return this._classes.has(s.slice(1));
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

    setPointerCapture() {}
    focus() {}

    findByClass(cls) {
      if (this._classes.has(cls)) return this;
      for (const child of this.children) {
        if (child instanceof FakeElement) {
          const found = child.findByClass(cls);
          if (found) return found;
        }
      }
      return null;
    }

    findAllByClass(cls, out = []) {
      if (this._classes.has(cls)) out.push(this);
      for (const child of this.children) {
        if (child instanceof FakeElement) child.findAllByClass(cls, out);
      }
      return out;
    }
  }

  const docEvents = createEventTarget();
  const winEvents = createEventTarget();

  const rafQueue = new Map();
  let nextRafId = 1;
  let canceledRafIds = [];

  const requestAnimationFrame = cb => {
    const id = nextRafId++;
    rafQueue.set(id, cb);
    return id;
  };

  const cancelAnimationFrame = id => {
    if (rafQueue.delete(id)) canceledRafIds.push(id);
  };

  const flushRaf = () => {
    const entries = [...rafQueue.entries()];
    rafQueue.clear();
    for (const [, cb] of entries) cb(16);
    return entries.length;
  };

  const resizeObservers = [];
  class FakeResizeObserver {
    constructor(cb) {
      this.cb = cb;
      this.targets = [];
      resizeObservers.push(this);
    }
    observe(target) {
      this.targets.push(target);
    }
    disconnect() {
      this.targets.length = 0;
    }
  }

  const fakeDoc = {
    hidden: false,
    activeElement: null,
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
    devicePixelRatio: dpr,
    addEventListener: winEvents.addEventListener,
    removeEventListener: winEvents.removeEventListener,
  };

  const patches = {
    Node: FakeNode,
    document: fakeDoc,
    window: fakeWin,
    matchMedia: () => ({ matches: false }),
    ResizeObserver: FakeResizeObserver,
    requestAnimationFrame,
    cancelAnimationFrame,
  };

  const saved = [];
  for (const [k, v] of Object.entries(patches)) {
    saved.push([k, Object.getOwnPropertyDescriptor(globalThis, k)]);
    Object.defineProperty(globalThis, k, { value: v, configurable: true, writable: true });
  }

  const restore = () => {
    for (const [k, desc] of saved.reverse()) {
      if (desc) Object.defineProperty(globalThis, k, desc);
      else delete globalThis[k];
    }
  };

  const host = new FakeElement('section');
  const dropTarget = new FakeElement('div');

  return {
    host,
    dropTarget,
    metrics,
    rafQueue,
    canceledRafIds,
    resizeObservers,
    flushRaf,
    setViewportRect(next) {
      curRect = { ...curRect, ...next };
    },
    setCapsuleHeight(h) {
      curCapsuleH = h;
    },
    triggerResize() {
      for (const ro of resizeObservers) ro.cb();
    },
    restore,
  };
}

function createMockStore(initialState) {
  let state = initialState;
  const subs = [];
  return {
    get: () => state,
    set(patch) {
      const prev = state;
      const next = typeof patch === 'function' ? patch(state) : patch;
      state = { ...state, ...next };
      const changed = Object.keys(state).filter(k => state[k] !== prev[k]);
      for (const { keys, fn } of subs) {
        if (keys.some(k => changed.includes(k))) fn(state);
      }
    },
    subscribe(keys, fn) {
      subs.push({ keys, fn });
    },
  };
}

function makeItem(id, { w = 1600, h = 1200, withResult = true } = {}) {
  return {
    id,
    name: `img-${id}.png`,
    url: `blob:before-${id}`,
    status: withResult ? 'done' : 'queued',
    probe: { width: w, height: h },
    result: withResult ? {
      url: `blob:after-${id}`,
      inputWidth: w / 2,
      inputHeight: h / 2,
      outputWidth: w,
      outputHeight: h,
      scale: 2,
    } : null,
  };
}

async function mountTestStage(opts = {}) {
  const harness = createStageHarness(opts);
  const { mountStage } = await import('../src/ui/stage.js');
  const item1 = makeItem(1);
  const store = createMockStore({
    tab: 'workbench',
    locale: 'en',
    running: false,
    progress: null,
    caps: { wasm: { available: true } },
    settings: {
      compareMode: opts.compareMode ?? 'split',
      pixelated: false,
      modelName: 'Real-ESRGANv3-general-x4',
      backend: 'webgpu',
      force: false,
    },
    queue: [item1],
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

  mountStage({ host: harness.host, dropTarget: harness.dropTarget, store, actions });
  // Trigger initial render via store update
  store.set({ activeId: item1.id, queue: [item1] });

  const viewport = harness.host.findByClass('viewport');
  const zoomGroup = harness.host.findByClass('zoom-group');
  const handle = harness.host.findByClass('curtain-handle');
  const lensLoupe = harness.host.findByClass('lens-loupe');
  const canvases = harness.host.findAllByClass('canvas');
  const lensImgs = harness.host.findAllByClass('lens-img');

  return { harness, store, actions, viewport, zoomGroup, handle, lensLoupe, canvases, lensImgs };
}

test('ResizeObserver observes both viewport and zoomGroup', async () => {
  const { harness, viewport, zoomGroup } = await mountTestStage();
  try {
    assert.equal(harness.resizeObservers.length, 1);
    assert.ok(harness.resizeObservers[0].targets.includes(viewport));
    assert.ok(harness.resizeObservers[0].targets.includes(zoomGroup));
  } finally {
    harness.restore();
  }
});

test('batched pan pointermove events coalesce into one rAF with zero layout reads and skip redundant writes', async () => {
  const { harness, viewport, canvases } = await mountTestStage({ compareMode: 'side-by-side' });
  try {
    // Zoom to 2:1 so the image is pannable
    viewport.dispatch('wheel', { deltaY: -800, clientX: 500, clientY: 350, ctrlKey: false });
    harness.flushRaf();
    assert.equal(viewport.dataset.zoomed, 'true');

    // Start pan drag
    viewport.dispatch('pointerdown', { pointerType: 'mouse', button: 0, pointerId: 1, clientX: 500, clientY: 350 });
    harness.metrics.reset();

    // Fire 5 pointermove events before the next animation frame
    for (let i = 1; i <= 5; i++) {
      viewport.dispatch('pointermove', { pointerType: 'mouse', clientX: 500 - i * 10, clientY: 350 - i * 5 });
    }

    // Nothing written yet, only 1 rAF scheduled
    assert.equal(harness.rafQueue.size, 1);
    assert.equal(harness.metrics.writes.canvasTransform, 0);

    // Flush the single animation frame
    harness.flushRaf();

    // Exactly one DOM write pass (2 canvases updated once each)
    assert.equal(harness.metrics.writes.canvasTransform, 2);
    // Zero layout reads inside apply()/clampPan()/isZoomed()
    assert.equal(harness.metrics.layoutReads.clientWidth, 0);
    assert.equal(harness.metrics.layoutReads.clientHeight, 0);
    assert.equal(harness.metrics.layoutReads.offsetHeight, 0);
    assert.equal(harness.metrics.layoutReads.getBoundingClientRect, 0);
    // Redundant writes skipped during pure pan
    assert.equal(harness.metrics.writes.canvasSize, 0);
    assert.equal(harness.metrics.writes.zoomReadout, 0);
    assert.equal(harness.metrics.writes.zoomBtnAria, 0);
    assert.equal(harness.metrics.writes.zoomedDataset, 0);
    // Final transform reflects the last pointermove (-50, -25)
    assert.ok(canvases[0].style.transform.includes('translate('));
  } finally {
    harness.restore();
  }
});

test('batched Lens mouse hover events coalesce into one rAF, read rect once before writes, and write only transform', async () => {
  const { harness, viewport, lensLoupe, lensImgs } = await mountTestStage({ compareMode: 'lens' });
  try {
    assert.equal(lensLoupe.hidden, false);
    harness.metrics.reset();

    // Burst of 6 hover events
    for (let i = 1; i <= 6; i++) {
      viewport.dispatch('pointermove', { pointerType: 'mouse', clientX: 200 + i * 30, clientY: 150 + i * 20 });
    }

    assert.equal(harness.rafQueue.size, 1);
    assert.equal(harness.metrics.writes.lensLoupeTransform, 0);
    assert.equal(harness.metrics.layoutReads.getBoundingClientRect, 0);

    harness.flushRaf();

    // Single getBoundingClientRect read strictly before any DOM writes
    assert.equal(harness.metrics.layoutReads.getBoundingClientRect, 1);
    assert.equal(harness.metrics.layoutReads.clientWidth, 0);
    assert.equal(harness.metrics.layoutReads.clientHeight, 0);
    assert.equal(harness.metrics.layoutReads.offsetHeight, 0);
    assert.equal(harness.metrics.ops[0], 'read:getBoundingClientRect');

    // Only transform written once per element; size styles skipped
    assert.equal(harness.metrics.writes.lensLoupeTransform, 1);
    assert.equal(harness.metrics.writes.lensImgTransform, 2);
    assert.equal(harness.metrics.writes.lensLoupeSize, 0);
    assert.equal(harness.metrics.writes.lensImgSize, 0);
    assert.ok(lensLoupe.style.transform.startsWith('translate('));
    assert.ok(lensImgs[0].style.transform.startsWith('translate('));
  } finally {
    harness.restore();
  }
});

test('batched wheel events preventDefault synchronously, accumulate deltas, and read rect once before writes', async () => {
  const { harness, viewport, canvases } = await mountTestStage({ compareMode: 'split' });
  try {
    harness.metrics.reset();
    const ev1 = viewport.dispatch('wheel', { deltaY: -100, clientX: 400, clientY: 300, ctrlKey: false });
    const ev2 = viewport.dispatch('wheel', { deltaY: -150, clientX: 420, clientY: 310, ctrlKey: false });
    const ev3 = viewport.dispatch('wheel', { deltaY: -50, clientX: 450, clientY: 320, ctrlKey: false });

    assert.equal(ev1.defaultPrevented, true);
    assert.equal(ev2.defaultPrevented, true);
    assert.equal(ev3.defaultPrevented, true);
    assert.equal(harness.rafQueue.size, 1);
    assert.equal(harness.metrics.writes.canvasTransform, 0);
    assert.equal(harness.metrics.layoutReads.getBoundingClientRect, 0);

    harness.flushRaf();

    assert.equal(harness.metrics.layoutReads.getBoundingClientRect, 1);
    assert.equal(harness.metrics.layoutReads.clientWidth, 0);
    assert.equal(harness.metrics.layoutReads.clientHeight, 0);
    assert.equal(harness.metrics.ops[0], 'read:getBoundingClientRect');
    assert.equal(harness.metrics.writes.canvasTransform, 2);
    assert.equal(harness.metrics.writes.canvasSize, 0);
    assert.ok(canvases[0].style.transform.includes('scale('));
  } finally {
    harness.restore();
  }
});

test('endDrag flushes final pending curtain coordinates synchronously and skips redundant ARIA writes', async () => {
  const { harness, viewport, handle } = await mountTestStage({ compareMode: 'split' });
  try {
    // pointerdown on curtain captures rect once
    harness.metrics.reset();
    viewport.dispatch('pointerdown', {
      target: handle,
      pointerType: 'mouse',
      button: 0,
      pointerId: 1,
      clientX: 500, // (500 - 100) / 800 = 0.5 -> 50%
      clientY: 300,
    });
    assert.equal(harness.metrics.layoutReads.getBoundingClientRect, 1);
    assert.equal(harness.metrics.layoutReads.clientWidth, 0);

    // Move by a tiny sub-percent delta (still rounds to 50%) then flush
    harness.metrics.reset();
    viewport.dispatch('pointermove', { pointerType: 'mouse', clientX: 501, clientY: 300 });
    harness.flushRaf();
    assert.equal(harness.metrics.writes.splitProp, 1);
    assert.equal(harness.metrics.writes.handleAria, 0);
    assert.equal(harness.metrics.layoutReads.getBoundingClientRect, 0);
    assert.equal(harness.metrics.layoutReads.clientWidth, 0);

    // Move to 75% (clientX = 700) and end drag BEFORE rAF fires
    harness.metrics.reset();
    viewport.dispatch('pointermove', { pointerType: 'mouse', clientX: 700, clientY: 300 });
    assert.equal(harness.rafQueue.size, 1);
    viewport.dispatch('pointerup', { pointerId: 1 });

    // Final coordinate was flushed synchronously and empty rAF canceled
    assert.equal(viewport.style.getPropertyValue('--split'), '0.75');
    assert.equal(handle.getAttribute('aria-valuenow'), '75');
    assert.equal(harness.rafQueue.size, 0);
    assert.equal(harness.metrics.layoutReads.getBoundingClientRect, 0);
  } finally {
    harness.restore();
  }
});

test('viewport resize during active curtain drag refreshes cached drag rect inside layout()', async () => {
  const { harness, viewport, handle } = await mountTestStage({ compareMode: 'split' });
  try {
    viewport.dispatch('pointerdown', {
      target: handle,
      pointerType: 'mouse',
      button: 0,
      pointerId: 1,
      clientX: 500,
      clientY: 300,
    });

    // Resize viewport mid-drag: left=0, width=400
    harness.setViewportRect({ left: 0, top: 0, width: 400, height: 300 });
    harness.triggerResize();

    viewport.dispatch('pointermove', { pointerType: 'mouse', clientX: 100, clientY: 150 });
    harness.flushRaf();

    // 100 / 400 = 0.25 using refreshed rect
    assert.equal(viewport.style.getPropertyValue('--split'), '0.25');
  } finally {
    harness.restore();
  }
});

test('switching items or clearing stage cancels pending animation frames so stale transforms never apply', async () => {
  const { harness, store, viewport } = await mountTestStage({ compareMode: 'split' });
  try {
    // Queue a wheel zoom frame
    viewport.dispatch('wheel', { deltaY: -400, clientX: 500, clientY: 300, ctrlKey: false });
    assert.equal(harness.rafQueue.size, 1);

    // Switch to a different item before the frame runs
    const item2 = makeItem(2, { w: 800, h: 600 });
    store.set({ queue: [...store.get().queue, item2], activeId: item2.id });
    assert.equal(harness.rafQueue.size, 0);
    assert.equal(harness.canceledRafIds.length, 1);

    // Queue another wheel zoom frame, then clear the stage
    viewport.dispatch('wheel', { deltaY: -400, clientX: 500, clientY: 300, ctrlKey: false });
    assert.equal(harness.rafQueue.size, 1);
    store.set({ queue: [], activeId: null });
    assert.equal(harness.rafQueue.size, 0);
    assert.equal(harness.canceledRafIds.length, 2);
  } finally {
    harness.restore();
  }
});

test('exiting Lens or Split mode cancels pending animation frames and clears stale input state', async () => {
  const { harness, actions, viewport, handle } = await mountTestStage({ compareMode: 'lens' });
  try {
    // Queue Lens hover
    viewport.dispatch('pointermove', { pointerType: 'mouse', clientX: 400, clientY: 300 });
    assert.equal(harness.rafQueue.size, 1);

    // Switch out of Lens mode into Split mode
    actions.setSettings({ compareMode: 'split' });
    assert.equal(harness.rafQueue.size, 0);
    assert.equal(harness.canceledRafIds.length, 1);

    // Start curtain drag and queue a move
    viewport.dispatch('pointerdown', {
      target: handle,
      pointerType: 'mouse',
      button: 0,
      pointerId: 1,
      clientX: 500,
      clientY: 300,
    });
    viewport.dispatch('pointermove', { pointerType: 'mouse', clientX: 700, clientY: 300 });
    assert.equal(harness.rafQueue.size, 1);

    // Exit Split mode into Side-by-Side
    actions.setSettings({ compareMode: 'side-by-side' });
    assert.equal(harness.rafQueue.size, 0);
    assert.equal(harness.canceledRafIds.length, 2);
    assert.equal(viewport.dataset.dragging, undefined);
  } finally {
    harness.restore();
  }
});

test('.curtain uses compositor translate3d transform instead of layout-triggering left', () => {
  const css = fs.readFileSync(path.join(webRoot, 'src/styles/components.css'), 'utf8');
  const match = css.match(/\.curtain\s*\{([^}]*)\}/);
  assert.ok(match, 'expected .curtain rule in components.css');
  const block = match[1];
  assert.match(block, /left:\s*0\b/);
  assert.match(block, /width:\s*100%/);
  assert.match(block, /transform:\s*translate3d\(calc\(var\(--split\)\s*\*\s*100%\),\s*0,\s*0\)/);
  assert.match(block, /will-change:\s*transform/);
  assert.doesNotMatch(block, /left:\s*calc\(var\(--split\)/);
});
