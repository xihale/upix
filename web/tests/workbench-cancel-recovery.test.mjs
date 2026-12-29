import assert from 'node:assert/strict';
import test from 'node:test';
import { createActions } from '../src/actions.js';
import { createStore } from '../src/store.js';
import { loadLocale, setActiveLocale } from '../src/i18n/index.js';
import en from '../src/i18n/locales/en.js';
import zhCN from '../src/i18n/locales/zh-CN.js';
import { resolveWebModelSource } from '../src/runtime/model-store.js';

setActiveLocale('en');
await loadLocale('en');

function makeStore(overrides = {}) {
  return createStore({
    tab: 'workbench',
    locale: 'en',
    mirrorBaseUrl: 'hf',
    settings: { modelName: 'Real-ESRGAN-x4plus' },
    models: [{ name: 'Real-ESRGAN-x4plus', sizeBytes: 1000, installed: false }],
    modelsLoading: false,
    downloads: {},
    queue: [],
    activeId: null,
    running: false,
    progress: null,
    bootError: '',
    bootErrorDetail: '',
    bootRetrying: false,
    lab: { webnn: {}, bench: null },
    ...overrides,
  });
}

test('cancel and recovery translations exist in both en and zh-CN locales', () => {
  assert.equal(typeof en.common.dismiss, 'string');
  assert.ok(en.common.dismiss.length > 0);
  assert.equal(typeof zhCN.common.dismiss, 'string');
  assert.ok(zhCN.common.dismiss.length > 0);

  for (const key of ['downloadFailedDetail', 'cancelDownloadAria', 'useSource']) {
    assert.ok(typeof en.inspector?.[key] === 'string' && en.inspector[key].length > 0, `missing en.inspector.${key}`);
    assert.ok(typeof zhCN.inspector?.[key] === 'string' && zhCN.inspector[key].length > 0, `missing zhCN.inspector.${key}`);
  }
});

test('dismissDownloadError removes only the targeted failed download entry', () => {
  const store = makeStore({
    downloads: {
      'Real-ESRGAN-x4plus': { error: 'Hugging Face unreachable' },
      'UltraSharp-x4': { loaded: 50, total: 100, phase: 'download' },
    },
  });
  const actions = createActions({
    store,
    runtime: {
      listModels: async () => ({ models: store.get().models, storageUsedBytes: 0 }),
      dispose: () => {},
    },
    toast: () => {},
  });

  actions.dismissDownloadError('Real-ESRGAN-x4plus');
  assert.equal(store.get().downloads['Real-ESRGAN-x4plus'], undefined);
  assert.deepEqual(store.get().downloads['UltraSharp-x4'], { loaded: 50, total: 100, phase: 'download' });
});

test('switching mirror source and retrying passes the alternate mirror to runtime.downloadModel', async () => {
  const calls = [];
  const store = makeStore({
    mirrorBaseUrl: 'hf',
    downloads: {
      'Real-ESRGAN-x4plus': { error: 'Hugging Face unreachable' },
    },
  });
  const actions = createActions({
    store,
    runtime: {
      downloadModel: async (name, opts) => {
        calls.push({ name, mirrorBaseUrl: opts.mirrorBaseUrl });
      },
      listModels: async () => ({
        models: [{ name: 'Real-ESRGAN-x4plus', sizeBytes: 1000, installed: true }],
        storageUsedBytes: 1000,
      }),
      dispose: () => {},
    },
    toast: () => {},
  });

  const nextSource = resolveWebModelSource(store.get().mirrorBaseUrl) === 'hf-mirror' ? 'hf' : 'hf-mirror';
  assert.equal(nextSource, 'hf-mirror');
  actions.setMirror(nextSource);
  const ok = await actions.downloadModel('Real-ESRGAN-x4plus');
  assert.equal(ok, true);
  assert.deepEqual(calls, [{ name: 'Real-ESRGAN-x4plus', mirrorBaseUrl: 'hf-mirror' }]);
  assert.equal(store.get().downloads['Real-ESRGAN-x4plus'], undefined);
});
