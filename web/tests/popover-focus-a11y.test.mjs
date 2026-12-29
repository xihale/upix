import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import test from 'node:test';

const __dirname = dirname(fileURLToPath(import.meta.url));

class FakeNode {}

class FakeSvg extends FakeNode {
  cloneNode() {
    return new FakeSvg();
  }
}

function createEventTarget() {
  const listeners = new Map();
  const keyFor = (type, capture) => `${type}:${capture ? '1' : '0'}`;

  return {
    _listeners: listeners,
    addEventListener(type, fn, opts) {
      const capture = typeof opts === 'boolean' ? opts : !!opts?.capture;
      const key = keyFor(type, capture);
      if (!listeners.has(key)) listeners.set(key, new Set());
      listeners.get(key).add(fn);
    },
    removeEventListener(type, fn, opts) {
      const capture = typeof opts === 'boolean' ? opts : !!opts?.capture;
      const key = keyFor(type, capture);
      listeners.get(key)?.delete(fn);
    },
    dispatch(type, event = {}, capture = false) {
      const key = keyFor(type, capture);
      const set = listeners.get(key);
      if (!set) return;
      for (const fn of [...set]) fn(event);
    },
    listenerCount(type, capture = false) {
      return listeners.get(keyFor(type, capture))?.size ?? 0;
    },
  };
}

function createFakeDom({ innerWidth = 1024, innerHeight = 768, reducedMotion = true } = {}) {
  const docTarget = createEventTarget();
  const winTarget = createEventTarget();

  class FakeElement extends FakeNode {
    constructor(tagName) {
      super();
      this.tagName = tagName.toUpperCase();
      this.id = '';
      this.attributes = new Map();
      this.dataset = {};
      this.children = [];
      this.parent = null;
      this.isConnected = true;
      this.disabled = false;
      this.hidden = false;
      this.tabIndex = ['BUTTON', 'INPUT', 'SELECT', 'TEXTAREA', 'A'].includes(this.tagName) ? 0 : -1;
      this.textContent = '';
      this.title = '';
      this.offsetWidth = 280;
      this.offsetHeight = 140;
      this.offsetLeft = 0;
      this._rect = { left: 680, top: 60, right: 800, bottom: 92, width: 120, height: 32 };
      this._popoverOpen = false;
      this._animations = [];
      this._events = createEventTarget();
      this._classes = new Set();

      const styleProps = new Map();
      this.style = {
        setProperty(k, v) { styleProps.set(k, v); },
        getPropertyValue(k) { return styleProps.get(k) ?? ''; },
        removeProperty(k) { styleProps.delete(k); },
      };
      this.classList = {
        add: (...names) => { for (const n of names) this._classes.add(n); },
        remove: (...names) => { for (const n of names) this._classes.delete(n); },
        toggle: (name, force) => {
          const next = force === undefined ? !this._classes.has(name) : !!force;
          if (next) this._classes.add(name);
          else this._classes.delete(name);
          return next;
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

    get firstElementChild() {
      return this.children.find(c => c instanceof FakeElement) ?? null;
    }

    get lastChild() {
      return this.children[this.children.length - 1] ?? null;
    }

    get nextElementSibling() {
      if (!this.parent) return null;
      const idx = this.parent.children.indexOf(this);
      if (idx < 0) return null;
      for (let i = idx + 1; i < this.parent.children.length; i++) {
        if (this.parent.children[i] instanceof FakeElement) return this.parent.children[i];
      }
      return null;
    }

    setAttribute(name, value) {
      const str = String(value);
      this.attributes.set(name, str);
      if (name === 'id') this.id = str;
      if (name === 'tabindex') this.tabIndex = Number(str);
    }

    getAttribute(name) {
      if (name === 'id' && this.id) return this.id;
      return this.attributes.has(name) ? this.attributes.get(name) : null;
    }

    hasAttribute(name) {
      return this.attributes.has(name) || (name === 'id' && !!this.id);
    }

    removeAttribute(name) {
      this.attributes.delete(name);
      if (name === 'id') this.id = '';
    }

    addEventListener(type, fn, opts) {
      this._events.addEventListener(type, fn, opts);
    }

    removeEventListener(type, fn, opts) {
      this._events.removeEventListener(type, fn, opts);
    }

    dispatchEvent(type, event = {}, capture = false) {
      this._events.dispatch(type, event, capture);
    }

    dispatchKeydown(event) {
      const path = [];
      let cur = this;
      while (cur) {
        path.push(cur);
        cur = cur.parent;
      }
      for (let i = path.length - 1; i >= 0; i--) {
        path[i].dispatchEvent('keydown', event, true);
        if (event.propagationStopped) return;
      }
      for (let i = 0; i < path.length; i++) {
        path[i].dispatchEvent('keydown', event, false);
        if (event.propagationStopped) return;
      }
    }

    append(...nodes) {
      for (const node of nodes) {
        if (node instanceof FakeElement) {
          node.remove();
          node.parent = this;
        }
        this.children.push(node);
      }
    }

    insertBefore(node, ref) {
      if (node instanceof FakeElement) {
        node.remove();
        node.parent = this;
      }
      const idx = ref ? this.children.indexOf(ref) : -1;
      if (idx < 0) this.children.push(node);
      else this.children.splice(idx, 0, node);
    }

    remove() {
      if (!this.parent) return;
      const idx = this.parent.children.indexOf(this);
      if (idx >= 0) this.parent.children.splice(idx, 1);
      this.parent = null;
    }

    replaceChildren(...nodes) {
      for (const child of [...this.children]) {
        if (child instanceof FakeElement) child.parent = null;
      }
      this.children = [];
      this.append(...nodes);
    }

    contains(target) {
      if (target === this) return true;
      let cur = target;
      while (cur) {
        if (cur === this) return true;
        cur = cur.parent;
      }
      return false;
    }

    focus() {
      document.activeElement = this;
    }

    scrollIntoView() {}

    getBoundingClientRect() {
      return this._rect;
    }

    matches(selector) {
      if (selector === ':popover-open') return this._popoverOpen;
      if (selector.startsWith('.')) return this._classes.has(selector.slice(1));
      return false;
    }

    querySelectorAll(selector) {
      const out = [];
      const visit = node => {
        for (const child of node.children) {
          if (child instanceof FakeElement) {
            if (selector.startsWith('.') && child.classList.contains(selector.slice(1))) {
              out.push(child);
            } else if (/^[a-z]+$/i.test(selector) && child.tagName === selector.toUpperCase()) {
              out.push(child);
            } else if (selector === 'button, [href], input, select, textarea, [tabindex]') {
              if (['BUTTON', 'INPUT', 'SELECT', 'TEXTAREA'].includes(child.tagName)
                || child.hasAttribute('href')
                || child.hasAttribute('tabindex')) {
                out.push(child);
              }
            }
            visit(child);
          }
        }
      };
      visit(this);
      return out;
    }

    querySelector(selector) {
      return this.querySelectorAll(selector)[0] ?? null;
    }

    showPopover() {
      if (this._popoverOpen) throw new Error('Already open');
      this._popoverOpen = true;
      this.dispatchEvent('toggle', { newState: 'open', oldState: 'closed' });
    }

    hidePopover() {
      if (!this._popoverOpen) throw new Error('Already closed');
      this._popoverOpen = false;
      this.dispatchEvent('toggle', { newState: 'closed', oldState: 'open' });
    }

    getAnimations() {
      return this._animations;
    }
  }

  class FakeResizeObserver {
    observe() {}
    disconnect() {}
  }

  const document = {
    activeElement: null,
    documentElement: new FakeElement('html'),
    body: new FakeElement('body'),
    fonts: { ready: Promise.resolve() },
    createElement: tag => {
      if (tag === 'template') {
        return { innerHTML: '', content: { firstChild: new FakeSvg() } };
      }
      return new FakeElement(tag);
    },
    createElementNS: (_ns, tag) => new FakeElement(tag),
    createTextNode: str => {
      const node = new FakeNode();
      node.textContent = str;
      return node;
    },
    addEventListener: docTarget.addEventListener,
    removeEventListener: docTarget.removeEventListener,
    _dispatch: docTarget.dispatch,
    _listenerCount: docTarget.listenerCount,
  };

  const window = {
    innerWidth,
    innerHeight,
    CSS: { supports: () => false },
    matchMedia: () => ({ matches: reducedMotion }),
    addEventListener: winTarget.addEventListener,
    removeEventListener: winTarget.removeEventListener,
    _dispatch: winTarget.dispatch,
    _listenerCount: winTarget.listenerCount,
  };

  return {
    document,
    window,
    Node: FakeNode,
    ResizeObserver: FakeResizeObserver,
    requestAnimationFrame: () => 0,
    performance: { now: () => 0 },
    FakeElement,
  };
}

function withFakeDom(options, fn) {
  const env = createFakeDom(options);
  const patches = {
    document: env.document,
    window: env.window,
    Node: env.Node,
    ResizeObserver: env.ResizeObserver,
    requestAnimationFrame: env.requestAnimationFrame,
    location: { hash: '' },
    history: { replaceState() {} },
  };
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
    result = fn(env);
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

function makeKeyEvent(key, { shiftKey = false } = {}) {
  let prevented = false;
  let stopped = false;
  return {
    key,
    shiftKey,
    preventDefault() { prevented = true; },
    stopPropagation() { stopped = true; },
    get defaultPrevented() { return prevented; },
    get propagationStopped() { return stopped; },
  };
}

function createMockStore(initial) {
  let state = { ...initial };
  const subs = [];
  return {
    get: () => state,
    set(patch) {
      const next = typeof patch === 'function' ? patch(state) : patch;
      const changed = new Set(Object.keys(next));
      state = { ...state, ...next };
      for (const { keys, fn } of subs) {
        if (keys.some(k => changed.has(k))) fn(state);
      }
    },
    subscribe(keys, fn) {
      subs.push({ keys, fn });
      fn(state);
      return () => {};
    },
  };
}

async function loadModules() {
  return withFakeDom({}, async () => {
    const [controls, models, queue, shell] = await Promise.all([
      import('../src/ui/controls.js'),
      import('../src/ui/models.js'),
      import('../src/ui/queue.js'),
      import('../src/ui/shell.js'),
    ]);
    return {
      bindPopoverMenu: controls.bindPopoverMenu,
      mountModels: models.mountModels,
      mountQueue: queue.mountQueue,
      mountShell: shell.mountShell,
    };
  });
}

const { bindPopoverMenu, mountModels, mountQueue, mountShell } = await loadModules();

test('bindPopoverMenu manages aria-controls, initial focus, keyboard nav, Tab/focusout, and non-focus-stealing scroll/resize', () => {
  withFakeDom({}, env => {
    const trigger = env.document.createElement('button');
    const menu = env.document.createElement('div');
    menu.id = 'custom-menu';
    const disabledItem = env.document.createElement('button');
    disabledItem.disabled = true;
    const item1 = env.document.createElement('button');
    const item2 = env.document.createElement('button');
    const item3 = env.document.createElement('button');
    const outside = env.document.createElement('button');
    menu.append(disabledItem, item1, item2, item3);

    const ctrl = bindPopoverMenu({ trigger, menu });

    assert.equal(trigger.getAttribute('aria-controls'), 'custom-menu');
    assert.equal(trigger.getAttribute('aria-expanded'), 'false');

    // Open moves focus to first enabled item
    trigger.dispatchEvent('click');
    assert.equal(menu.matches(':popover-open'), true);
    assert.equal(trigger.getAttribute('aria-expanded'), 'true');
    assert.equal(env.document.activeElement, item1);

    // ArrowDown, ArrowUp, Home, End wrap over enabled items
    item1.dispatchKeydown(makeKeyEvent('ArrowDown'));
    assert.equal(env.document.activeElement, item2);
    item2.dispatchKeydown(makeKeyEvent('End'));
    assert.equal(env.document.activeElement, item3);
    item3.dispatchKeydown(makeKeyEvent('ArrowDown'));
    assert.equal(env.document.activeElement, item1);
    item1.dispatchKeydown(makeKeyEvent('ArrowUp'));
    assert.equal(env.document.activeElement, item3);
    item3.dispatchKeydown(makeKeyEvent('Home'));
    assert.equal(env.document.activeElement, item1);

    // Escape closes and restores focus to trigger
    const esc = makeKeyEvent('Escape');
    env.document._dispatch('keydown', esc, true);
    assert.equal(esc.defaultPrevented, true);
    assert.equal(menu.matches(':popover-open'), false);
    assert.equal(env.document.activeElement, trigger);

    // Scroll outside menu (including non-Node window target) closes WITHOUT stealing focus back to trigger
    ctrl.open();
    assert.equal(env.document.activeElement, item1);
    env.window._dispatch('scroll', { target: env.window }, true);
    assert.equal(menu.matches(':popover-open'), false);
    assert.notEqual(env.document.activeElement, trigger);

    ctrl.open();
    env.window._dispatch('scroll', { target: env.document.body }, true);
    assert.equal(menu.matches(':popover-open'), false);
    assert.notEqual(env.document.activeElement, trigger);

    // Resize closes WITHOUT stealing focus back to trigger
    ctrl.open();
    env.window._dispatch('resize', {}, false);
    assert.equal(menu.matches(':popover-open'), false);
    assert.notEqual(env.document.activeElement, trigger);

    // Tab at last item closes without restoring focus to trigger
    ctrl.open();
    item3.focus();
    item3.dispatchKeydown(makeKeyEvent('Tab'));
    assert.equal(menu.matches(':popover-open'), false);
    assert.notEqual(env.document.activeElement, trigger);

    // focusout to outside element closes without restoring focus to trigger
    ctrl.open();
    menu.dispatchEvent('focusout', { relatedTarget: outside });
    assert.equal(menu.matches(':popover-open'), false);
    assert.notEqual(env.document.activeElement, trigger);

    // All global listeners cleaned up
    assert.equal(env.document._listenerCount('pointerdown', true), 0);
    assert.equal(env.document._listenerCount('keydown', true), 0);
    assert.equal(env.window._listenerCount('resize', false), 0);
    assert.equal(env.window._listenerCount('scroll', true), 0);
  });
});

test('mountModels links libMenu with aria-controls, navigates actions, ignores scroll focus hijack, and restores focus on actions', () => {
  withFakeDom({}, env => {
    const root = env.document.createElement('section');
    const store = createMockStore({
      models: [],
      downloads: {},
      settings: { modelName: '' },
      mirrorBaseUrl: 'hf-mirror',
      remoteCatalogError: '',
      locale: 'en',
    });
    const calls = { refresh: 0, clear: 0, mirror: [] };
    const actions = {
      setMirror: v => calls.mirror.push(v),
      refreshModels: () => { calls.refresh += 1; },
      clearCache: () => { calls.clear += 1; },
      importModels: () => {},
      selectModel: () => {},
      downloadModel: () => {},
      cancelDownload: () => {},
      deleteModel: () => {},
    };

    mountModels({ root, store, actions });

    const moreBtn = root.querySelector('.lib-more-btn');
    const libMenu = root.querySelector('.lib-menu');
    assert.ok(moreBtn, 'moreBtn should exist');
    assert.ok(libMenu, 'libMenu should exist');
    assert.equal(libMenu.id, 'lib-menu');
    assert.equal(moreBtn.getAttribute('aria-controls'), 'lib-menu');

    const sourceBtns = libMenu.querySelectorAll('.seg-btn');
    const actionBtns = libMenu.querySelector('.lib-menu-actions').children;
    const [refreshBtn, clearBtn] = actionBtns;

    // Opening moreBtn moves focus to the active source option
    moreBtn.dispatchEvent('click');
    assert.equal(libMenu.matches(':popover-open'), true);
    assert.equal(env.document.activeElement, sourceBtns[0]);

    // ArrowDown moves from source -> refreshBtn -> clearBtn -> source
    sourceBtns[0].dispatchKeydown(makeKeyEvent('ArrowDown'));
    assert.equal(env.document.activeElement, refreshBtn);
    refreshBtn.dispatchKeydown(makeKeyEvent('ArrowDown'));
    assert.equal(env.document.activeElement, clearBtn);
    clearBtn.dispatchKeydown(makeKeyEvent('ArrowDown'));
    assert.equal(env.document.activeElement, sourceBtns[0]);

    // ArrowRight on source still switches mirror via segmented radiogroup
    sourceBtns[0].dispatchKeydown(makeKeyEvent('ArrowRight'));
    assert.equal(env.document.activeElement, sourceBtns[1]);
    assert.deepEqual(calls.mirror, ['hf']);

    // Scroll closes libMenu without pulling focus back to moreBtn
    env.window._dispatch('scroll', { target: env.document.body }, true);
    assert.equal(libMenu.matches(':popover-open'), false);
    assert.notEqual(env.document.activeElement, moreBtn);

    // Refresh catalog closes libMenu and restores focus to moreBtn
    moreBtn.dispatchEvent('click');
    refreshBtn.dispatchEvent('click');
    assert.equal(calls.refresh, 2); // 1 from mirror switch + 1 from refreshBtn
    assert.equal(libMenu.matches(':popover-open'), false);
    assert.equal(env.document.activeElement, moreBtn);

    // Confirming Clear cache closes libMenu and restores focus to moreBtn
    moreBtn.dispatchEvent('click');
    clearBtn.dispatchEvent('click'); // arm
    assert.equal(libMenu.matches(':popover-open'), true);
    assert.equal(calls.clear, 0);
    clearBtn.dispatchEvent('click'); // confirm
    assert.equal(calls.clear, 1);
    assert.equal(libMenu.matches(':popover-open'), false);
    assert.equal(env.document.activeElement, moreBtn);
  });
});

test('mountQueue uses valid list ARIA roles and supports roving ArrowLeft/ArrowRight/Home/End navigation', () => {
  withFakeDom({}, env => {
    const host = env.document.createElement('div');
    const store = createMockStore({
      queue: [
        { id: '1', name: 'a.png', status: 'done', url: 'blob:1' },
        { id: '2', name: 'b.png', status: 'failed', error: 'boom', url: 'blob:2' },
        { id: '3', name: 'c.png', status: 'queued', url: 'blob:3' },
      ],
      activeId: '2',
      running: false,
      locale: 'en',
      progress: null,
    });
    const actions = {
      selectItem: id => store.set({ activeId: id }),
      retryItem: () => {},
      removeItem: () => {},
      clearQueue: () => {},
    };

    mountQueue({ host, store, actions });

    const list = host.querySelector('.q-list');
    assert.equal(list.tagName, 'UL');
    assert.equal(list.getAttribute('role'), null, 'ul.q-list should not use role="listbox" with sibling buttons');
    assert.equal(list.getAttribute('aria-orientation'), null);

    const selects = list.querySelectorAll('.q-select');
    const retries = list.querySelectorAll('.q-retry');
    const removes = list.querySelectorAll('.q-rm');
    assert.equal(selects.length, 3);

    // Valid ARIA roles & roving tabindex
    for (const btn of selects) {
      assert.equal(btn.getAttribute('role'), null);
      assert.equal(btn.getAttribute('aria-selected'), null);
    }
    assert.equal(selects[0].getAttribute('aria-pressed'), 'false');
    assert.equal(selects[1].getAttribute('aria-pressed'), 'true');
    assert.equal(selects[2].getAttribute('aria-pressed'), 'false');
    assert.equal(selects[0].tabIndex, -1);
    assert.equal(selects[1].tabIndex, 0);
    assert.equal(selects[2].tabIndex, -1);

    // Retry and remove buttons remain keyboard-reachable
    assert.equal(retries[1].hidden, false);
    assert.equal(retries[1].tabIndex, 0);
    assert.equal(removes[1].tabIndex, 0);

    // Focus active thumbnail and navigate with ArrowRight, ArrowLeft, Home, End
    selects[1].focus();
    const rightEv = makeKeyEvent('ArrowRight');
    selects[1].dispatchKeydown(rightEv);
    assert.equal(rightEv.defaultPrevented, true);
    assert.equal(env.document.activeElement, selects[2]);
    assert.equal(selects[2].tabIndex, 0);
    assert.equal(selects[1].tabIndex, -1);

    selects[2].dispatchKeydown(makeKeyEvent('ArrowRight'));
    assert.equal(env.document.activeElement, selects[0]);
    assert.equal(selects[0].tabIndex, 0);

    selects[0].dispatchKeydown(makeKeyEvent('ArrowLeft'));
    assert.equal(env.document.activeElement, selects[2]);

    selects[2].dispatchKeydown(makeKeyEvent('Home'));
    assert.equal(env.document.activeElement, selects[0]);

    selects[0].dispatchKeydown(makeKeyEvent('End'));
    assert.equal(env.document.activeElement, selects[2]);
  });
});

test('mountShell declares aria-haspopup="dialog" on backend statusBtn', () => {
  withFakeDom({}, env => {
    const root = env.document.createElement('div');
    const toastHost = env.document.createElement('div');
    const store = createMockStore({
      tab: 'workbench',
      theme: 'system',
      localePref: 'auto',
      locale: 'en',
      settings: { backend: 'auto', webnnDevice: 'gpu', webnnPower: 'default' },
      caps: { webgpu: { available: true }, webnn: { available: false }, wasm: { available: true } },
      bootError: null,
      bootRetrying: false,
    });
    const actions = {
      setSettings: () => {},
      retryBoot: () => {},
    };

    mountShell({ root, store, actions, toastHost });

    const statusBtn = root.querySelector('.top-meta-btn');
    assert.ok(statusBtn, 'statusBtn should exist');
    assert.equal(statusBtn.getAttribute('aria-haspopup'), 'dialog');
  });
});

test('views.css and components.css restore focus-visible rings on .search-wrap and .picker-bar', () => {
  const viewsCss = readFileSync(resolve(__dirname, '../src/styles/views.css'), 'utf8');
  const componentsCss = readFileSync(resolve(__dirname, '../src/styles/components.css'), 'utf8');

  assert.match(viewsCss, /\.search-wrap:has\(\.search-line:focus-visible\)\s*\{[^}]*outline:\s*var\(--focus-ring\)/);
  assert.match(componentsCss, /\.picker-bar:has\(\.picker-input:focus-visible\)\s*\{[^}]*outline:\s*var\(--focus-ring\)/);
});
