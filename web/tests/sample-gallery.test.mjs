import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';

import { DEMO_SAMPLES, getDemoSample, loadSampleFile } from '../src/sample.js';
import { createActions } from '../src/actions.js';
import { loadLocale, setActiveLocale } from '../src/i18n/index.js';
import en from '../src/i18n/locales/en.js';
import zhCN from '../src/i18n/locales/zh-CN.js';

const { Blob, File } = globalThis;
const __dirname = path.dirname(fileURLToPath(import.meta.url));
const webRoot = path.resolve(__dirname, '..');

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

test('DEMO_SAMPLES defines four curated scenes with bundled WebP assets', () => {
  assert.equal(DEMO_SAMPLES.length, 4);
  assert.deepEqual(
    DEMO_SAMPLES.map(d => [d.id, d.recommendedModel]),
    [
      ['photo', 'Real-ESRGANv3-general-x4'],
      ['anime', 'Real-ESRGANv3-anime-x2'],
      ['ui', 'UltraSharp-x4'],
      ['restore', 'Archivist-Medium-Compact-x1'],
    ],
  );

  for (const demo of DEMO_SAMPLES) {
    assert.ok(demo.labelKey && demo.metaKey && demo.altKey);
    assert.ok(demo.filename.endsWith('.webp'));
    assert.ok(demo.thumbUrl.startsWith('./demos/') && demo.thumbUrl.endsWith('.webp'));
    assert.ok(demo.assetUrl.startsWith('./demos/') && demo.assetUrl.endsWith('.webp'));

    const thumbPath = path.join(webRoot, 'public', demo.thumbUrl.slice(2));
    const assetPath = path.join(webRoot, 'public', demo.assetUrl.slice(2));
    assert.ok(fs.existsSync(thumbPath), `missing thumbnail: ${thumbPath}`);
    assert.ok(fs.existsSync(assetPath), `missing demo asset: ${assetPath}`);
    assert.ok(fs.statSync(thumbPath).size > 0);
    assert.ok(fs.statSync(assetPath).size > 0);
  }

  assert.equal(getDemoSample().id, 'photo');
  assert.equal(getDemoSample('unknown-id').id, 'photo');
  assert.equal(getDemoSample('restore').id, 'restore');
});

test('loadSampleFile fetches the requested WebP asset and returns a File', async () => {
  const fetchedUrls = [];
  const bytes = new Uint8Array([0x52, 0x49, 0x46, 0x46]);
  const file = await loadSampleFile('anime', {
    fetchImpl: async url => {
      fetchedUrls.push(url);
      return {
        ok: true,
        blob: async () => new Blob([bytes], { type: 'image/webp' }),
      };
    },
  });

  assert.deepEqual(fetchedUrls, ['./demos/anime.webp']);
  assert.ok(file instanceof File);
  assert.equal(file.name, 'demo-anime.webp');
  assert.equal(file.type, 'image/webp');
  assert.equal(file.size, bytes.length);
});

test('loadSampleFile falls back cleanly when fetch fails or returns non-OK', async () => {
  const fallbackFile = new File([new Uint8Array([1, 2, 3])], 'geist-plate-192x128.png', { type: 'image/png' });

  const fromRejection = await loadSampleFile('photo', {
    fetchImpl: async () => { throw new Error('offline'); },
    fallback: async () => fallbackFile,
  });
  assert.equal(fromRejection, fallbackFile);

  const fromHttpError = await loadSampleFile('ui', {
    fetchImpl: async () => ({ ok: false, status: 404 }),
    fallback: async () => fallbackFile,
  });
  assert.equal(fromHttpError, fallbackFile);
});

test('actions.loadSample selects recommended model when present and queues demo image', async () => {
  const downloaded = [];
  const store = createMockStore({
    activeId: null,
    queue: [],
    models: [
      { name: 'Real-ESRGANv3-anime-x2', installed: true },
      { name: 'UltraSharp-x4', installed: false },
    ],
    settings: { modelName: 'Real-ESRGANv3-anime-x2' },
    mirrorBaseUrl: '',
  });

  const webpBytes = new Uint8Array([0x52, 0x49, 0x46, 0x46]);
  await withPatchedGlobals({
    fetch: async () => ({
      ok: true,
      blob: async () => new Blob([webpBytes], { type: 'image/webp' }),
    }),
    URL: {
      createObjectURL: () => 'blob:mock-demo',
      revokeObjectURL: () => {},
    },
  }, async () => {
    const actions = createActions({
      store,
      runtime: {
        probeImage: async () => ({ width: 320, height: 240, format: 'webp' }),
        downloadModel: async name => { downloaded.push(name); },
        listModels: async () => store.get().models,
      },
      toast: () => {},
    });

    await actions.loadSample('ui');

    assert.equal(store.get().settings.modelName, 'UltraSharp-x4');
    assert.deepEqual(downloaded, ['UltraSharp-x4']);
    assert.equal(store.get().queue.length, 1);
    assert.equal(store.get().queue[0].name, 'demo-ui.webp');
  });
});

test('actions.loadSample keeps active model and queues demo when recommended model is missing', async () => {
  const store = createMockStore({
    activeId: null,
    queue: [],
    models: [],
    settings: { modelName: 'Real-ESRGANv3-anime-x2' },
    mirrorBaseUrl: '',
  });

  const webpBytes = new Uint8Array([0x52, 0x49, 0x46, 0x46]);
  await withPatchedGlobals({
    fetch: async () => ({
      ok: true,
      blob: async () => new Blob([webpBytes], { type: 'image/webp' }),
    }),
    URL: {
      createObjectURL: () => 'blob:mock-demo',
      revokeObjectURL: () => {},
    },
  }, async () => {
    const actions = createActions({
      store,
      runtime: {
        probeImage: async () => ({ width: 320, height: 240, format: 'webp' }),
      },
      toast: () => {},
    });

    await actions.loadSample('restore');

    assert.equal(store.get().settings.modelName, 'Real-ESRGANv3-anime-x2');
    assert.equal(store.get().queue.length, 1);
    assert.equal(store.get().queue[0].name, 'demo-restore.webp');
  });
});

test('demo gallery translations exist in both en and zh-CN locales', () => {
  const keys = [
    'demoGalleryLabel',
    'demoTry',
    'demoPhoto',
    'demoPhotoMeta',
    'demoPhotoAlt',
    'demoAnime',
    'demoAnimeMeta',
    'demoAnimeAlt',
    'demoUi',
    'demoUiMeta',
    'demoUiAlt',
    'demoRestore',
    'demoRestoreMeta',
    'demoRestoreAlt',
  ];

  for (const key of keys) {
    assert.ok(typeof en.stage?.[key] === 'string' && en.stage[key].length > 0, `missing en.stage.${key}`);
    assert.ok(typeof zhCN.stage?.[key] === 'string' && zhCN.stage[key].length > 0, `missing zhCN.stage.${key}`);
  }
});

test('vite.config.js precaches webp assets in workbox.globPatterns', () => {
  const viteConfig = fs.readFileSync(path.join(webRoot, 'vite.config.js'), 'utf8');
  assert.match(viteConfig, /globPatterns:\s*\[\s*'\*\*\/\*\.\{[^}]*\bwebp\b[^}]*\}'\s*\]/);
});
