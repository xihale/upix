import assert from 'node:assert/strict';
import test from 'node:test';
import { setActiveLocale } from '../src/i18n/index.js';
import { matchesModelQuery } from '../src/ui/format.js';
import { getModelHint, isCuratedPick } from '../src/ui/modelCatalogMeta.js';

const CURATED_SIX = [
  'Real-ESRGANv3-anime-x2',
  'AnimeSharp-x4',
  'Real-ESRGANv3-general-x4',
  'Real-ESRGAN-x4plus',
  'UltraSharp-x4',
  'Archivist-Medium-Compact-x1',
];

test('isCuratedPick matches exactly the six curated models and ignores model.recommended', () => {
  for (const name of CURATED_SIX) {
    assert.equal(isCuratedPick({ name, recommended: false }), true, `${name} should be a curated pick`);
  }

  const nonCuratedRecommended = [
    { name: 'Real-ESRGAN-x4plus-anime', recommended: true },
    { name: 'AnimeJaNai-v2-Compact-x2', recommended: true },
    { name: 'Remacri-x4', recommended: true },
    { name: 'NomosUni-Compact-x2', recommended: true },
  ];
  for (const model of nonCuratedRecommended) {
    assert.equal(isCuratedPick(model), false, `${model.name} should not be a curated pick`);
  }
});

test('matchesModelQuery matches localized hint descriptions in both en and zh-CN', (t) => {
  t.after(() => setActiveLocale('en'));

  const v3General = {
    name: 'Real-ESRGANv3-general-x4',
    family: 'Real-ESRGAN',
    scene: 'photo',
  };
  const remacri = {
    name: 'Remacri-x4',
    family: 'Standalone',
    scene: 'general',
  };
  const dejpg = {
    name: 'DeJPG-RealPLKSR-x1',
    family: 'Standalone',
    scene: 'restore',
  };

  setActiveLocale('en');
  assert.match(getModelHint(v3General), /JPEG\/WebP/i);
  assert.equal(matchesModelQuery(v3General, 'JPEG'), true);
  assert.equal(matchesModelQuery(dejpg, 'jpeg'), true);
  assert.equal(matchesModelQuery(remacri, 'over-sharpening'), true);
  assert.equal(matchesModelQuery(remacri, 'JPEG'), false);

  setActiveLocale('zh-CN');
  assert.match(getModelHint(remacri), /人像/);
  assert.equal(matchesModelQuery(remacri, '人像'), true);
  assert.equal(matchesModelQuery(v3General, '压缩'), true);
  assert.equal(matchesModelQuery(remacri, '压缩'), false);
});
