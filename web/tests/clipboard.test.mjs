import assert from 'node:assert/strict';
import test from 'node:test';

import { canCopyImageToClipboard, createActions } from '../src/actions.js';
import { formatSizeDelta } from '../src/ui/format.js';
import { loadLocale, setActiveLocale } from '../src/i18n/index.js';
import en from '../src/i18n/locales/en.js';
import zhCN from '../src/i18n/locales/zh-CN.js';

const { Blob } = globalThis;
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
  return {
    get: () => state,
    set: patch => {
      const next = typeof patch === 'function' ? patch(state) : patch;
      state = { ...state, ...next };
    },
  };
}

test('formatSizeDelta formats positive, negative, zero, and missing-input deltas', () => {
  assert.equal(formatSizeDelta(3100, 1000), '3 KB (+210%)');
  assert.equal(formatSizeDelta(750, 1000), '750 B (-25%)');
  assert.equal(formatSizeDelta(2048, 2048), '2 KB (0%)');
  assert.equal(formatSizeDelta(2048, 0), '2 KB');
  assert.equal(formatSizeDelta(2048, undefined), '2 KB');
  assert.equal(formatSizeDelta(-1, 100), '');
  assert.equal(formatSizeDelta(undefined, 100), '');
});

test('canCopyImageToClipboard checks navigator.clipboard.write and ClipboardItem', () => {
  class MockClipboardItem {
    constructor(data) { this.data = data; }
  }

  withPatchedGlobals({
    navigator: { clipboard: { write: async () => {} } },
    ClipboardItem: MockClipboardItem,
  }, () => {
    assert.equal(canCopyImageToClipboard(), true);
  });

  withPatchedGlobals({
    navigator: { clipboard: {} },
    ClipboardItem: MockClipboardItem,
  }, () => {
    assert.equal(canCopyImageToClipboard(), false);
  });

  withPatchedGlobals({
    navigator: { clipboard: { write: async () => {} } },
    ClipboardItem: undefined,
  }, () => {
    assert.equal(canCopyImageToClipboard(), false);
  });
});

test('copyItem writes PNG blob directly and preserves workspace state', async () => {
  const writes = [];
  const toasts = [];
  class MockClipboardItem {
    constructor(data) { this.data = data; }
  }

  const pngBlob = new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47])], { type: 'image/png' });
  const store = createMockStore({
    activeId: 1,
    queue: [{
      id: 1,
      name: 'photo.png',
      status: 'done',
      result: { blob: pngBlob, skipped: false },
    }],
    models: [],
    settings: {},
  });

  await withPatchedGlobals({
    navigator: { clipboard: { write: async items => { writes.push(items); } } },
    ClipboardItem: MockClipboardItem,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    const ok = await actions.copyItem(1);
    assert.equal(ok, true);
    assert.equal(writes.length, 1);
    assert.equal(writes[0].length, 1);
    assert.equal(writes[0][0].data['image/png'], pngBlob);
    assert.equal(toasts.length, 1);
    assert.equal(toasts[0].kind, 'success');
    assert.equal(store.get().queue.length, 1);
  });
});

test('copyItem converts non-PNG blobs via OffscreenCanvas and closes bitmap', async () => {
  const writes = [];
  const toasts = [];
  let bitmapClosed = false;
  let drawCalls = 0;

  class MockClipboardItem {
    constructor(data) { this.data = data; }
  }
  class MockOffscreenCanvas {
    constructor(w, h) { this.width = w; this.height = h; }
    getContext(type) {
      assert.equal(type, '2d');
      return {
        drawImage: () => { drawCalls += 1; },
      };
    }
    async convertToBlob(opts) {
      assert.equal(opts.type, 'image/png');
      return new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47])], { type: 'image/png' });
    }
  }

  const jpegBlob = new Blob([new Uint8Array([0xff, 0xd8, 0xff])], { type: 'image/jpeg' });
  const store = createMockStore({
    activeId: 2,
    queue: [{
      id: 2,
      name: 'photo.jpg',
      status: 'done',
      result: { blob: jpegBlob, skipped: false },
    }],
    models: [],
    settings: {},
  });

  await withPatchedGlobals({
    navigator: { clipboard: { write: async items => { writes.push(items); } } },
    ClipboardItem: MockClipboardItem,
    createImageBitmap: async () => ({
      width: 64,
      height: 48,
      close() { bitmapClosed = true; },
    }),
    OffscreenCanvas: MockOffscreenCanvas,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    const ok = await actions.copyItem(2);
    assert.equal(ok, true);
    assert.equal(drawCalls, 1);
    assert.equal(bitmapClosed, true);
    assert.equal(writes.length, 1);
    assert.equal(writes[0][0].data['image/png'].type, 'image/png');
    assert.equal(toasts[0].kind, 'success');
  });
});

test('copyItem warns gracefully when clipboard write API is unavailable', async () => {
  const toasts = [];
  const pngBlob = new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47])], { type: 'image/png' });
  const store = createMockStore({
    activeId: 1,
    queue: [{
      id: 1,
      name: 'photo.png',
      status: 'done',
      result: { blob: pngBlob, skipped: false },
    }],
    models: [],
    settings: {},
  });

  await withPatchedGlobals({
    navigator: {},
    ClipboardItem: undefined,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    const ok = await actions.copyItem(1);
    assert.equal(ok, false);
    assert.equal(toasts.length, 1);
    assert.equal(toasts[0].kind, 'warn');
  });
});

test('copyItem reports error toast when navigator.clipboard.write rejects', async () => {
  const toasts = [];
  class MockClipboardItem {
    constructor(data) { this.data = data; }
  }
  const pngBlob = new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47])], { type: 'image/png' });
  const store = createMockStore({
    activeId: 1,
    queue: [{
      id: 1,
      name: 'photo.png',
      status: 'done',
      result: { blob: pngBlob, skipped: false },
    }],
    models: [],
    settings: {},
  });

  await withPatchedGlobals({
    navigator: {
      clipboard: {
        write: async () => { throw new Error('NotAllowedError'); },
      },
    },
    ClipboardItem: MockClipboardItem,
  }, async () => {
    const actions = createActions({
      runtime: {},
      store,
      toast: (msg, kind) => toasts.push({ msg, kind }),
    });
    const ok = await actions.copyItem(1);
    assert.equal(ok, false);
    assert.equal(toasts.length, 1);
    assert.equal(toasts[0].kind, 'error');
    assert.match(toasts[0].msg, /NotAllowedError/);
  });
});

test('en and zh-CN locale tables include all clipboard and stage size keys', () => {
  const required = [
    ['stage', 'tagAfterWithSize'],
    ['inspector', 'copyImage'],
    ['inspector', 'copyImageTitle'],
    ['inspector', 'copyImageUnsupported'],
    ['actions', 'copiedImage'],
    ['actions', 'copyUnsupported'],
    ['actions', 'copyFailed'],
  ];
  for (const [section, key] of required) {
    assert.equal(typeof en[section]?.[key], 'string', `missing en.${section}.${key}`);
    assert.equal(typeof zhCN[section]?.[key], 'string', `missing zh-CN.${section}.${key}`);
    assert.ok(en[section][key].length > 0);
    assert.ok(zhCN[section][key].length > 0);
  }
});
