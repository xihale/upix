import assert from 'node:assert/strict';
import test from 'node:test';

import { initPwa } from '../src/pwa.js';
import en from '../src/i18n/locales/en.js';
import zhCN from '../src/i18n/locales/zh-CN.js';

function withPatchedNavigator(value, fn) {
  const desc = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  Object.defineProperty(globalThis, 'navigator', {
    value,
    configurable: true,
    writable: true,
  });
  const restore = () => {
    if (desc) {
      Object.defineProperty(globalThis, 'navigator', desc);
    } else {
      delete globalThis.navigator;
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

test('initPwa skips registration cleanly when serviceWorker is unavailable', async () => {
  let loaderCalled = false;
  await withPatchedNavigator({}, async () => {
    const res = await initPwa({
      toast: () => {},
      t: (k) => k,
      loadRegisterSw: async () => {
        loaderCalled = true;
        return () => {};
      },
    });
    assert.equal(res, null);
    assert.equal(loaderCalled, false);
  });
});

test('initPwa prompts with a persistent localized toast and reloads only on user confirmation', async () => {
  const toasts = [];
  const dismissCalls = [];
  const updateCalls = [];
  let capturedOpts = null;

  const fakeToast = (message, kind, options) => {
    const idx = toasts.length;
    toasts.push({ message, kind, options });
    return () => {
      dismissCalls.push(idx);
    };
  };

  const fakeRegisterSw = (opts) => {
    capturedOpts = opts;
    return (reloadPage) => {
      updateCalls.push(reloadPage);
    };
  };

  await withPatchedNavigator({ serviceWorker: {} }, async () => {
    const updateSW = await initPwa({
      toast: fakeToast,
      t: (key) => ({
        'pwa.updateAvailable': en.pwa.updateAvailable,
        'pwa.reload': en.pwa.reload,
        'common.close': en.common.close,
      }[key] ?? key),
      loadRegisterSw: async () => fakeRegisterSw,
    });

    assert.equal(typeof updateSW, 'function');
    assert.equal(capturedOpts.immediate, true);
    assert.equal(toasts.length, 0);
    assert.equal(updateCalls.length, 0);

    // Trigger background update ready: should show persistent toast without reloading.
    capturedOpts.onNeedRefresh();
    assert.equal(toasts.length, 1);
    assert.equal(toasts[0].message, en.pwa.updateAvailable);
    assert.equal(toasts[0].kind, 'info');
    assert.equal(toasts[0].options.persistent, true);
    assert.equal(toasts[0].options.actionLabel, en.pwa.reload);
    assert.equal(updateCalls.length, 0);

    // Repeated onNeedRefresh dismisses previous update toast before showing a new one.
    capturedOpts.onNeedRefresh();
    assert.deepEqual(dismissCalls, [0]);
    assert.equal(toasts.length, 2);
    assert.equal(updateCalls.length, 0);

    // Confirming reload invokes updateSW(true).
    toasts[1].options.onAction();
    assert.deepEqual(updateCalls, [true]);
  });
});

test('PWA update prompt translations exist in both en and zh-CN locales', () => {
  assert.ok(typeof en.pwa?.updateAvailable === 'string' && en.pwa.updateAvailable.length > 0);
  assert.ok(typeof en.pwa?.reload === 'string' && en.pwa.reload.length > 0);
  assert.ok(typeof zhCN.pwa?.updateAvailable === 'string' && zhCN.pwa.updateAvailable.length > 0);
  assert.ok(typeof zhCN.pwa?.reload === 'string' && zhCN.pwa.reload.length > 0);
});
