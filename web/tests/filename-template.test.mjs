import test from 'node:test';
import assert from 'node:assert/strict';

import {
  DEFAULT_FILENAME_TEMPLATE,
  formatBatchZipFilename,
  formatOutputFilename,
} from '../src/runtime/image-io.js';

test('formatOutputFilename expands default and custom templates with all tokens', () => {
  assert.equal(
    formatOutputFilename('sunset.jpg', 'Real-ESRGAN-x4', 4, 'png'),
    'sunset_Real-ESRGAN-x4_x4.png',
  );

  assert.equal(
    formatOutputFilename('sunset.jpg', 'Real-ESRGAN-x4', 4, 'webp', {
      width: 3840,
      height: 2160,
      template: '{stem}_{model}_x{scale}_{w}x{h}',
    }),
    'sunset_Real-ESRGAN-x4_x4_3840x2160.webp',
  );

  assert.equal(
    formatOutputFilename('photo.png', 'Span-x2', 1.5, 'jpg', {
      width: 1500,
      height: 1000,
      template: '{stem}_x{scale}_{w}x{h}',
    }),
    'photo_x1.5_1500x1000.jpg',
  );
});

test('formatOutputFilename preserves unknown tokens verbatim', () => {
  assert.equal(
    formatOutputFilename('cat.png', 'Span-x2', 2, 'png', {
      template: '{stem}_{unknown}_{model}',
    }),
    'cat_{unknown}_Span-x2.png',
  );
});

test('formatOutputFilename preserves Unicode stems while stripping OS-forbidden chars and traversal', () => {
  assert.equal(
    formatOutputFilename('日本語_한국어_café_Кириллица.png', 'AnimeSharp-x4', 4, 'png'),
    '日本語_한국어_café_Кириллица_AnimeSharp-x4_x4.png',
  );

  assert.equal(
    formatOutputFilename('photo.png', 'Model/Name:v1', 2, 'png', {
      template: '../../evil/{stem}\\..\\<>:"|?*',
    }),
    'evilphoto.png',
  );

  // Empty or dot-only expansion falls back safely to the sanitized stem.
  assert.equal(
    formatOutputFilename('portrait.jpg', 'Span-x2', 2, 'png', {
      template: '../..///...',
    }),
    'portrait.png',
  );

  // Empty template falls back to DEFAULT_FILENAME_TEMPLATE.
  assert.equal(DEFAULT_FILENAME_TEMPLATE, '{stem}_{model}_x{scale}');
  assert.equal(
    formatOutputFilename('portrait.jpg', 'Span-x2', 2, 'png', { template: '   ' }),
    'portrait_Span-x2_x2.png',
  );
});

test('formatBatchZipFilename produces upix-batch-YYYYMMDD-HHMMSS.zip', () => {
  const dt = new Date(2026, 11, 23, 9, 5, 7); // 2026-12-23 09:05:07 local
  assert.equal(formatBatchZipFilename(dt), 'upix-batch-20261223-090507.zip');
  assert.match(formatBatchZipFilename(), /^upix-batch-\d{8}-\d{6}\.zip$/);
});
