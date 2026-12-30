import assert from 'node:assert/strict';
import test from 'node:test';

class FakeNode {}

class FakeSvg extends FakeNode {
  cloneNode() {
    return new FakeSvg();
  }
}

async function loadControls() {
  const prevDoc = Object.getOwnPropertyDescriptor(globalThis, 'document');
  Object.defineProperty(globalThis, 'document', {
    value: {
      createElement(tag) {
        if (tag === 'template') {
          return {
            innerHTML: '',
            content: { firstChild: new FakeSvg() },
          };
        }
        return {};
      },
    },
    configurable: true,
    writable: true,
  });
  try {
    return await import('../src/ui/controls.js');
  } finally {
    if (prevDoc) Object.defineProperty(globalThis, 'document', prevDoc);
    else delete globalThis.document;
  }
}

const { bindPopoverListbox, selectControl } = await loadControls();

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
      this.attributes = new Map();
      this.dataset = {};
      this.children = [];
      this.parent = null;
      this.isConnected = true;
      this.disabled = false;
      this.textContent = '';
      this.offsetHeight = 120;
      this._rect = { left: 40, top: 60, right: 160, bottom: 92, width: 120, height: 32 };
      this._popoverOpen = false;
      this._animations = [];
      this._events = createEventTarget();
      this._classes = new Set();

      const styleProps = new Map();
      this.style = {
        setProperty(k, v) { styleProps.set(k, v); },
        getPropertyValue(k) { return styleProps.get(k) ?? ''; },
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

    addEventListener(type, fn, opts) {
      this._events.addEventListener(type, fn, opts);
    }

    removeEventListener(type, fn, opts) {
      this._events.removeEventListener(type, fn, opts);
    }

    dispatchEvent(type, event = {}) {
      this._events.dispatch(type, event, false);
    }

    append(...nodes) {
      for (const node of nodes) {
        if (node instanceof FakeElement) node.parent = this;
        this.children.push(node);
      }
    }

    replaceChildren(...nodes) {
      for (const child of this.children) {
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

    getBoundingClientRect() {
      return this._rect;
    }

    matches(selector) {
      if (selector === ':popover-open') return this._popoverOpen;
      return false;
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

  const document = {
    activeElement: null,
    body: new FakeElement('body'),
    createElement: tag => new FakeElement(tag),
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

  return { document, window, Node: FakeNode, FakeElement };
}

function withFakeDom(options, fn) {
  const env = createFakeDom(options);
  const patches = {
    document: env.document,
    window: env.window,
    Node: env.Node,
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

function makeKeyEvent(key) {
  let prevented = false;
  return {
    key,
    preventDefault() { prevented = true; },
    get defaultPrevented() { return prevented; },
  };
}

function makeListboxFixture(env, {
  align = 'left',
  minWidth = 0,
  selectedValue = 'b',
  options = [
    { value: 'a', label: 'Alpha', disabled: false },
    { value: 'b', label: 'Beta', disabled: false },
    { value: 'c', label: 'Gamma', disabled: false },
  ],
  triggerRect = { left: 40, top: 60, right: 160, bottom: 92, width: 120, height: 32 },
  menuHeight = 120,
} = {}) {
  const trigger = env.document.createElement('button');
  trigger.setAttribute('aria-expanded', 'false');
  trigger._rect = triggerRect;

  const menu = env.document.createElement('div');
  menu.offsetHeight = menuHeight;

  const optionEls = options.map(opt => {
    const btn = env.document.createElement('button');
    btn.dataset.value = opt.value;
    btn.disabled = !!opt.disabled;
    btn.textContent = opt.label;
    return btn;
  });
  menu.replaceChildren(...optionEls);

  let current = selectedValue;
  const controller = bindPopoverListbox({
    trigger,
    menu,
    getOptions: () => optionEls,
    getSelectedValue: () => current,
    align,
    minWidth,
  });

  return {
    trigger,
    menu,
    optionEls,
    controller,
    setSelected(v) { current = v; },
  };
}

test('bindPopoverListbox manages open/close lifecycle, ARIA state, and listener cleanup', () => {
  withFakeDom({}, env => {
    const { trigger, menu, optionEls } = makeListboxFixture(env, { selectedValue: 'b' });

    // Click opens popover, focuses selected option, syncs ARIA/CSS, and attaches global listeners
    trigger.dispatchEvent('click');
    assert.equal(menu.matches(':popover-open'), true);
    assert.equal(trigger.getAttribute('aria-expanded'), 'true');
    assert.equal(trigger.classList.contains('is-open'), true);
    assert.equal(env.document.activeElement, optionEls[1]);
    assert.equal(env.document._listenerCount('pointerdown', true), 1);
    assert.equal(env.document._listenerCount('keydown', true), 1);
    assert.equal(env.window._listenerCount('resize', false), 1);
    assert.equal(env.window._listenerCount('scroll', true), 1);

    // Clicking trigger again closes popover and detaches all global listeners
    trigger.dispatchEvent('click');
    assert.equal(menu.matches(':popover-open'), false);
    assert.equal(trigger.getAttribute('aria-expanded'), 'false');
    assert.equal(trigger.classList.contains('is-open'), false);
    assert.equal(env.document._listenerCount('pointerdown', true), 0);
    assert.equal(env.document._listenerCount('keydown', true), 0);
    assert.equal(env.window._listenerCount('resize', false), 0);
    assert.equal(env.window._listenerCount('scroll', true), 0);

    // Disconnected trigger refuses to open
    trigger.isConnected = false;
    trigger.dispatchEvent('click');
    assert.equal(menu.matches(':popover-open'), false);
  });
});

test('bindPopoverListbox flips vertically above trigger near viewport bottom', () => {
  withFakeDom({ innerWidth: 800, innerHeight: 400 }, env => {
    // Plenty of room below -> bottom placement
    const below = makeListboxFixture(env, {
      triggerRect: { left: 50, top: 80, right: 200, bottom: 112, width: 150, height: 32 },
      menuHeight: 120,
    });
    below.controller.open();
    assert.equal(below.menu.style.left, '50px');
    assert.equal(below.menu.style.width, '150px');
    assert.equal(below.menu.style.top, '116px');
    assert.equal(below.menu.dataset.placement, 'bottom');
    assert.equal(below.menu.style.transformOrigin, 'top left');
    below.controller.close();

    // Near bottom edge -> flips above trigger
    const above = makeListboxFixture(env, {
      triggerRect: { left: 50, top: 320, right: 200, bottom: 352, width: 150, height: 32 },
      menuHeight: 140,
    });
    above.controller.open();
    assert.equal(above.menu.style.top, '176px'); // 320 - 4 - 140
    assert.equal(above.menu.dataset.placement, 'top');
    assert.equal(above.menu.style.transformOrigin, 'bottom left');
    above.controller.close();

    // Tall menu near top/bottom clamps top to 8px
    const clamped = makeListboxFixture(env, {
      triggerRect: { left: 50, top: 100, right: 200, bottom: 132, width: 150, height: 32 },
      menuHeight: 350,
    });
    clamped.controller.open();
    assert.equal(clamped.menu.style.top, '8px');
    assert.equal(clamped.menu.dataset.placement, 'top');
    clamped.controller.close();
  });
});

test('bindPopoverListbox supports right alignment with minWidth and 8px viewport clamping', () => {
  withFakeDom({ innerWidth: 320, innerHeight: 600 }, env => {
    // Normal right-aligned trigger near right edge
    const rightAligned = makeListboxFixture(env, {
      align: 'right',
      minWidth: 168,
      triggerRect: { left: 220, top: 12, right: 300, bottom: 40, width: 80, height: 28 },
      menuHeight: 100,
    });
    rightAligned.controller.open();
    assert.equal(rightAligned.menu.style.width, '168px');
    assert.equal(rightAligned.menu.style.left, '132px'); // 300 - 168
    assert.equal(rightAligned.menu.dataset.placement, 'bottom');
    assert.equal(rightAligned.menu.style.transformOrigin, 'top right');
    rightAligned.controller.close();

    // Trigger close to left edge clamps left to 8px
    const leftClamped = makeListboxFixture(env, {
      align: 'right',
      minWidth: 168,
      triggerRect: { left: 10, top: 12, right: 90, bottom: 40, width: 80, height: 28 },
      menuHeight: 100,
    });
    leftClamped.controller.open();
    assert.equal(leftClamped.menu.style.left, '8px');
    leftClamped.controller.close();

    // Trigger overflowing right edge clamps to innerWidth - width - 8
    const rightClamped = makeListboxFixture(env, {
      align: 'right',
      minWidth: 168,
      triggerRect: { left: 260, top: 520, right: 340, bottom: 548, width: 80, height: 28 },
      menuHeight: 100,
    });
    rightClamped.controller.open();
    assert.equal(rightClamped.menu.style.left, '144px'); // 320 - 168 - 8
    assert.equal(rightClamped.menu.dataset.placement, 'top');
    assert.equal(rightClamped.menu.style.transformOrigin, 'bottom right');
    rightClamped.controller.close();
  });
});

test('bindPopoverListbox dismisses on outside pointerdown, scroll, resize, and Escape', () => {
  withFakeDom({}, env => {
    const { trigger, menu, optionEls, controller } = makeListboxFixture(env);
    const outside = env.document.createElement('div');

    // Pointerdown inside menu or trigger keeps menu open; outside closes without restoring focus
    controller.open();
    env.document._dispatch('pointerdown', { target: optionEls[0] }, true);
    assert.equal(menu.matches(':popover-open'), true);
    env.document._dispatch('pointerdown', { target: trigger }, true);
    assert.equal(menu.matches(':popover-open'), true);
    env.document._dispatch('pointerdown', { target: outside }, true);
    assert.equal(menu.matches(':popover-open'), false);
    assert.notEqual(env.document.activeElement, trigger);

    // Scroll on menu itself keeps menu open; scroll elsewhere closes it
    controller.open();
    env.window._dispatch('scroll', { target: menu }, true);
    assert.equal(menu.matches(':popover-open'), true);
    env.window._dispatch('scroll', { target: env.document.body }, true);
    assert.equal(menu.matches(':popover-open'), false);

    // Window resize closes menu
    controller.open();
    env.window._dispatch('resize', {}, false);
    assert.equal(menu.matches(':popover-open'), false);

    // Escape closes menu, calls preventDefault, and restores focus to trigger
    controller.open();
    const esc = makeKeyEvent('Escape');
    env.document._dispatch('keydown', esc, true);
    assert.equal(esc.defaultPrevented, true);
    assert.equal(menu.matches(':popover-open'), false);
    assert.equal(env.document.activeElement, trigger);
  });
});

test('bindPopoverListbox filters disabled options during initial focus and keyboard navigation', () => {
  withFakeDom({}, env => {
    const { trigger, menu, optionEls } = makeListboxFixture(env, {
      selectedValue: 'disabled-selected',
      options: [
        { value: 'disabled-first', label: 'First', disabled: true },
        { value: 'disabled-selected', label: 'Selected Disabled', disabled: true },
        { value: 'enabled-1', label: 'One', disabled: false },
        { value: 'disabled-mid', label: 'Mid', disabled: true },
        { value: 'enabled-2', label: 'Two', disabled: false },
        { value: 'disabled-last', label: 'Last', disabled: true },
      ],
    });

    // Opening via ArrowDown on trigger skips disabled selected option and focuses first enabled
    const openKey = makeKeyEvent('ArrowDown');
    trigger.dispatchEvent('keydown', openKey);
    assert.equal(openKey.defaultPrevented, true);
    assert.equal(menu.matches(':popover-open'), true);
    assert.equal(env.document.activeElement, optionEls[2]);

    // ArrowDown skips disabled middle option
    const down1 = makeKeyEvent('ArrowDown');
    menu.dispatchEvent('keydown', down1);
    assert.equal(down1.defaultPrevented, true);
    assert.equal(env.document.activeElement, optionEls[4]);

    // ArrowDown wraps to first enabled option
    menu.dispatchEvent('keydown', makeKeyEvent('ArrowDown'));
    assert.equal(env.document.activeElement, optionEls[2]);

    // ArrowUp wraps backwards to last enabled option
    menu.dispatchEvent('keydown', makeKeyEvent('ArrowUp'));
    assert.equal(env.document.activeElement, optionEls[4]);

    // Home / End focus first and last enabled options
    menu.dispatchEvent('keydown', makeKeyEvent('Home'));
    assert.equal(env.document.activeElement, optionEls[2]);
    menu.dispatchEvent('keydown', makeKeyEvent('End'));
    assert.equal(env.document.activeElement, optionEls[4]);

    // Tab closes without restoring focus to trigger
    menu.dispatchEvent('keydown', makeKeyEvent('Tab'));
    assert.equal(menu.matches(':popover-open'), false);
    assert.notEqual(env.document.activeElement, trigger);
  });
});

test('selectControl delegates to shared controller and preserves selection and ARIA contract', () => {
  withFakeDom({}, env => {
    const changes = [];
    const ctrl = selectControl({
      label: 'Compression',
      value: 'auto',
      options: [
        { value: 'auto', label: 'Auto' },
        { value: 'fast', label: 'Fast', disabled: true },
        { value: 'best', label: 'Best' },
      ],
      onChange: v => changes.push(v),
    });

    const [trigger, menu] = ctrl.el.children;
    assert.equal(ctrl.value, 'auto');
    assert.equal(trigger.getAttribute('aria-haspopup'), 'listbox');
    assert.equal(trigger.getAttribute('aria-expanded'), 'false');
    assert.equal(menu.getAttribute('role'), 'listbox');

    // Open menu, click enabled option, verify value update, onChange, close, and focus restore
    trigger.dispatchEvent('click');
    assert.equal(menu.matches(':popover-open'), true);
    assert.equal(env.document.activeElement, menu.children[0]);

    // Clicking disabled option does not change value
    menu.children[1].dispatchEvent('click');
    assert.equal(ctrl.value, 'auto');
    assert.deepEqual(changes, []);

    // Clicking enabled option selects it, closes menu, restores focus to trigger
    menu.children[2].dispatchEvent('click');
    assert.equal(ctrl.value, 'best');
    assert.deepEqual(changes, ['best']);
    assert.equal(menu.matches(':popover-open'), false);
    assert.equal(env.document.activeElement, trigger);

    // setLabel updates both trigger and menu aria-label
    ctrl.setLabel('PNG Compression');
    assert.equal(trigger.getAttribute('aria-label'), 'PNG Compression');
    assert.equal(menu.getAttribute('aria-label'), 'PNG Compression');
  });
});

test('bindPopoverListbox stays open on descendant scroll and re-opens cleanly while data-closing is set', () => {
  withFakeDom({}, env => {
    const { trigger, menu, optionEls, controller } = makeListboxFixture(env, { selectedValue: 'b' });
    const nestedScroller = env.document.createElement('div');
    optionEls[0].append(nestedScroller);

    // Scrolling a descendant inside menu keeps the popover open
    controller.open();
    env.window._dispatch('scroll', { target: nestedScroller }, true);
    assert.equal(menu.matches(':popover-open'), true);

    // Non-Node scroll target (e.g. window) still closes the popover safely
    env.window._dispatch('scroll', { target: env.window }, true);
    assert.equal(menu.matches(':popover-open'), false);

    // Clicking trigger while data-closing is set re-opens cleanly instead of closing
    controller.open();
    menu.setAttribute('data-closing', '');
    trigger.focus();
    trigger.dispatchEvent('click');
    assert.equal(menu.matches(':popover-open'), true);
    assert.equal(menu.hasAttribute('data-closing'), false);
    assert.equal(env.document.activeElement, optionEls[1]);
  });
});
