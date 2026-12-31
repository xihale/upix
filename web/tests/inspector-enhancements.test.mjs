import assert from 'node:assert/strict';
import test from 'node:test';

import en from '../src/i18n/locales/en.js';
import zhCN from '../src/i18n/locales/zh-CN.js';
import { DEFAULT_FILENAME_TEMPLATE, formatOutputFilename } from '../src/runtime/image-io.js';

async function loadInspectorModule() {
  const prevDoc = Object.getOwnPropertyDescriptor(globalThis, 'document');
  Object.defineProperty(globalThis, 'document', {
    value: {
      createElement(tag) {
        if (tag === 'template') {
          return {
            innerHTML: '',
            content: { firstChild: { cloneNode: () => ({}) } },
          };
        }
        return {};
      },
    },
    configurable: true,
    writable: true,
  });
  try {
    return await import('../src/ui/inspector.js');
  } finally {
    if (prevDoc) Object.defineProperty(globalThis, 'document', prevDoc);
    else delete globalThis.document;
  }
}

const {
  FILENAME_TEMPLATE_TOKENS,
  getCopyShortcutText,
  insertTemplateToken,
  shouldShowAvifFallbackNotice,
  shouldShowPreferFp16,
} = await loadInspectorModule();

test('inspector hints, token labels, and AVIF notice exist in both en and zh-CN locales', () => {
  const keys = [
    'avifFallbackNotice',
    'filenameTemplateReset',
    'filenameTemplateResetTitle',
    'filenameTokensLabel',
    'insertTokenTitle',
    'chromaSubsamplingHint',
    'tileSizeHint',
    'overlapHint',
    'preferFp16Hint',
  ];

  for (const key of keys) {
    assert.equal(typeof en.inspector[key], 'string', `en.inspector.${key} should be a string`);
    assert.ok(en.inspector[key].trim().length > 0, `en.inspector.${key} should be non-empty`);
    assert.equal(typeof zhCN.inspector[key], 'string', `zhCN.inspector.${key} should be a string`);
    assert.ok(zhCN.inspector[key].trim().length > 0, `zhCN.inspector.${key} should be non-empty`);
  }

  assert.ok(en.inspector.insertTokenTitle.includes('{token}'));
  assert.ok(zhCN.inspector.insertTokenTitle.includes('{token}'));
});

test('FILENAME_TEMPLATE_TOKENS matches all supported formatOutputFilename tokens', () => {
  assert.deepEqual(FILENAME_TEMPLATE_TOKENS, ['{stem}', '{model}', '{scale}', '{w}', '{h}']);

  const allTokensTemplate = FILENAME_TEMPLATE_TOKENS.join('_');
  const rendered = formatOutputFilename('sunset-coast.avif', 'Real-ESRGAN', 4, 'webp', {
    width: 4800,
    height: 3200,
    template: allTokensTemplate,
  });
  assert.equal(rendered, 'sunset-coast_Real-ESRGAN_4_4800_3200.webp');
});

test('insertTemplateToken inserts at cursor, replaces selection, and appends when untouched', () => {
  // Appends to end when selectionStart is null (input not yet focused)
  assert.deepEqual(
    insertTemplateToken(DEFAULT_FILENAME_TEMPLATE, '{w}', null, null),
    { value: '{stem}_{model}_x{scale}{w}', caret: '{stem}_{model}_x{scale}{w}'.length },
  );

  // Inserts at exact cursor position
  assert.deepEqual(
    insertTemplateToken('{stem}_x{scale}', '_{w}x{h}', 6, 6),
    { value: '{stem}_{w}x{h}_x{scale}', caret: 14 },
  );

  // Replaces selected range
  assert.deepEqual(
    insertTemplateToken('{stem}_{model}_x{scale}', '{w}', 7, 14),
    { value: '{stem}_{w}_x{scale}', caret: 10 },
  );

  // Clamps out-of-range indices safely
  assert.deepEqual(
    insertTemplateToken('{stem}', '{h}', -5, 999),
    { value: '{h}', caret: 3 },
  );
});

test('shouldShowAvifFallbackNotice shows only when outputFormat follows input and active image is AVIF', () => {
  const avifByProbe = { name: 'sunset-coast.avif', probe: { format: 'avif' } };
  const avifByMime = { name: 'photo', file: { type: 'image/avif' } };
  const avifByExt = { name: 'coast.AVIF' };
  const pngItem = { name: 'photo.png', probe: { format: 'png' } };
  const webpItem = { name: 'photo.webp', probe: { format: 'webp' } };

  assert.equal(shouldShowAvifFallbackNotice('follow', avifByProbe), true);
  assert.equal(shouldShowAvifFallbackNotice('auto', avifByMime), true);
  assert.equal(shouldShowAvifFallbackNotice('', avifByExt), true);

  assert.equal(shouldShowAvifFallbackNotice('png', avifByProbe), false);
  assert.equal(shouldShowAvifFallbackNotice('jpeg', avifByProbe), false);
  assert.equal(shouldShowAvifFallbackNotice('webp', avifByProbe), false);

  assert.equal(shouldShowAvifFallbackNotice('follow', pngItem), false);
  assert.equal(shouldShowAvifFallbackNotice('follow', webpItem), false);
  assert.equal(shouldShowAvifFallbackNotice('follow', null), false);
});

test('getCopyShortcutText uses userAgentData.platform, falls back to userAgent, and handles undefined navigator', () => {
  // User-Agent Client Hints platform values
  assert.equal(getCopyShortcutText({ userAgentData: { platform: 'macOS' }, userAgent: 'Mozilla/5.0 (Windows NT 10.0)' }), '⌘C');
  assert.equal(getCopyShortcutText({ userAgentData: { platform: 'Windows' }, userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)' }), 'Ctrl+C');
  assert.equal(getCopyShortcutText({ userAgentData: { platform: 'Linux' }, userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)' }), 'Ctrl+C');

  // Empty userAgentData.platform falls back to userAgent
  assert.equal(
    getCopyShortcutText({ userAgentData: { platform: '' }, userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)' }),
    '⌘C',
  );
  assert.equal(
    getCopyShortcutText({ userAgentData: { platform: '' }, userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64)' }),
    'Ctrl+C',
  );

  // Missing userAgentData falls back to userAgent
  assert.equal(getCopyShortcutText({ userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)' }), '⌘C');
  assert.equal(getCopyShortcutText({ userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 17_0 like Mac OS X)' }), '⌘C');
  assert.equal(getCopyShortcutText({ userAgent: 'Mozilla/5.0 (iPad; CPU OS 17_0 like Mac OS X)' }), '⌘C');
  assert.equal(getCopyShortcutText({ userAgent: 'Mozilla/5.0 (iPod touch; CPU iPhone OS 15_0 like Mac OS X)' }), '⌘C');
  assert.equal(getCopyShortcutText({ userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64)' }), 'Ctrl+C');
  assert.equal(getCopyShortcutText({}), 'Ctrl+C');

  // Undefined navigator resolves to Ctrl+C
  assert.equal(getCopyShortcutText(undefined), 'Ctrl+C');

  const prevNav = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  try {
    Object.defineProperty(globalThis, 'navigator', {
      value: undefined,
      configurable: true,
      writable: true,
    });
    assert.equal(getCopyShortcutText(), 'Ctrl+C');

    Object.defineProperty(globalThis, 'navigator', {
      value: { userAgentData: { platform: 'macOS' } },
      configurable: true,
      writable: true,
    });
    assert.equal(getCopyShortcutText(), '⌘C');
  } finally {
    if (prevNav) Object.defineProperty(globalThis, 'navigator', prevNav);
    else delete globalThis.navigator;
  }
});

test('shouldShowPreferFp16 shows preferFp16 toggle for WebNN when caps.webnn.features.fp16 is true and hides it when false', () => {
  const webnnFp16Caps = {
    webgpu: { available: false, features: { fp16: false } },
    webnn: { available: true, features: { fp16: true } },
    wasm: { available: true },
  };
  const webnnNoFp16Caps = {
    webgpu: { available: false, features: { fp16: false } },
    webnn: { available: true, features: { fp16: false } },
    wasm: { available: true },
  };
  const mixedDeviceCaps = {
    webgpu: { available: true, features: { fp16: false } },
    webnn: {
      available: true,
      features: {
        fp16: true,
        webnnDeviceFp16: { gpu: true, npu: true, cpu: false },
      },
    },
    wasm: { available: true },
  };

  // Explicit WebNN backend
  assert.equal(shouldShowPreferFp16(webnnFp16Caps, { backend: 'webnn' }), true);
  assert.equal(shouldShowPreferFp16(webnnNoFp16Caps, { backend: 'webnn' }), false);

  // Per-device WebNN FP16 capability when available
  assert.equal(shouldShowPreferFp16(mixedDeviceCaps, { backend: 'webnn', webnnDevice: 'gpu' }), true);
  assert.equal(shouldShowPreferFp16(mixedDeviceCaps, { backend: 'webnn', webnnDevice: 'npu' }), true);
  assert.equal(shouldShowPreferFp16(mixedDeviceCaps, { backend: 'webnn', webnnDevice: 'cpu' }), false);

  // Auto mode uses WebNN FP16 when WebGPU is unavailable, and WebGPU FP16 when WebGPU is available
  assert.equal(shouldShowPreferFp16(webnnFp16Caps, { backend: 'auto' }), true);
  assert.equal(shouldShowPreferFp16(webnnNoFp16Caps, { backend: 'auto' }), false);
  assert.equal(shouldShowPreferFp16(mixedDeviceCaps, { backend: 'auto' }), false);

  // WASM never shows FP16 toggle
  assert.equal(shouldShowPreferFp16(webnnFp16Caps, { backend: 'wasm' }), false);
});
