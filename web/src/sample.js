// Curated WebP demo catalog for the empty stage, with on-demand asset loading
// and an offline canvas plate fallback when a fetch cannot complete.

export const DEMO_SAMPLES = [
  {
    id: 'photo',
    labelKey: 'stage.demoPhoto',
    metaKey: 'stage.demoPhotoMeta',
    altKey: 'stage.demoPhotoAlt',
    filename: 'demo-photo.webp',
    thumbUrl: './demos/photo-thumb.webp',
    assetUrl: './demos/photo.webp',
    recommendedModel: 'Real-ESRGANv3-general-x4',
  },
  {
    id: 'anime',
    labelKey: 'stage.demoAnime',
    metaKey: 'stage.demoAnimeMeta',
    altKey: 'stage.demoAnimeAlt',
    filename: 'demo-anime.webp',
    thumbUrl: './demos/anime-thumb.webp',
    assetUrl: './demos/anime.webp',
    recommendedModel: 'Real-ESRGANv3-anime-x2',
  },
  {
    id: 'ui',
    labelKey: 'stage.demoUi',
    metaKey: 'stage.demoUiMeta',
    altKey: 'stage.demoUiAlt',
    filename: 'demo-ui.webp',
    thumbUrl: './demos/ui-thumb.webp',
    assetUrl: './demos/ui.webp',
    recommendedModel: 'UltraSharp-x4',
  },
  {
    id: 'restore',
    labelKey: 'stage.demoRestore',
    metaKey: 'stage.demoRestoreMeta',
    altKey: 'stage.demoRestoreAlt',
    filename: 'demo-restore.webp',
    thumbUrl: './demos/restore-thumb.webp',
    assetUrl: './demos/restore.webp',
    recommendedModel: 'Archivist-Medium-Compact-x1',
  },
];

export function getDemoSample(demoId) {
  if (!demoId) return DEMO_SAMPLES[0];
  return DEMO_SAMPLES.find(d => d.id === demoId) ?? DEMO_SAMPLES[0];
}

export async function loadSampleFile(demoId, { fetchImpl = globalThis.fetch, fallback } = {}) {
  const demo = getDemoSample(demoId);
  if (typeof fetchImpl === 'function') {
    try {
      const res = await fetchImpl(demo.assetUrl);
      if (res?.ok) {
        const blob = await res.blob();
        return new File([blob], demo.filename, { type: blob.type || 'image/webp' });
      }
    } catch {
      // Offline or uncached asset: fall back to the synthetic canvas plate.
    }
  }
  if (typeof fallback === 'function') {
    return fallback();
  }
  const { createSampleImage } = await import('./sample-fallback.js');
  return createSampleImage();
}
