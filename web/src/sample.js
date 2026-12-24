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

export async function loadSampleFile(demoId, { fetchImpl = globalThis.fetch, fallback = createSampleImage } = {}) {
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
  return fallback();
}

// Offline fallback: generates a 192×128 Geist resolution plate on the fly.
export async function createSampleImage() {
  const w = 192;
  const h = 128;
  const canvas = document.createElement('canvas');
  canvas.width = w;
  canvas.height = h;
  const ctx = canvas.getContext('2d');

  // Near-white canvas background
  ctx.fillStyle = '#fafafa';
  ctx.fillRect(0, 0, w, h);

  // Outer border & 3-column modular grid hairlines
  ctx.strokeStyle = '#d4d4d4';
  ctx.lineWidth = 1;
  for (const x of [64.5, 128.5]) {
    ctx.beginPath();
    ctx.moveTo(x, 8);
    ctx.lineTo(x, h - 8);
    ctx.stroke();
  }
  for (const y of [44.5, 88.5]) {
    ctx.beginPath();
    ctx.moveTo(8, y);
    ctx.lineTo(w - 8, y);
    ctx.stroke();
  }

  // Vercel blue registration disc — the plate's only chromatic element
  ctx.fillStyle = '#0070f3';
  ctx.beginPath();
  ctx.arc(154, 44, 18, 0, Math.PI * 2);
  ctx.fill();

  // Concentric resolution arcs (high-frequency curve test)
  ctx.strokeStyle = '#171717';
  ctx.lineWidth = 1.2;
  for (const r of [10, 17, 24, 31]) {
    ctx.beginPath();
    ctx.arc(128.5, 88.5, r, Math.PI, Math.PI * 1.5);
    ctx.stroke();
  }

  // Diagonal line-pair resolution wedge
  ctx.strokeStyle = '#171717';
  ctx.lineWidth = 1;
  for (let i = 0; i < 5; i++) {
    ctx.beginPath();
    ctx.moveTo(72 + i * 7, 38);
    ctx.lineTo(90 + i * 7, 12);
    ctx.stroke();
  }

  // Typography specimen
  ctx.fillStyle = '#171717';
  ctx.font = '600 22px "Geist", "Helvetica Neue", Arial, sans-serif';
  ctx.textBaseline = 'alphabetic';
  ctx.fillText('Upix', 12, 34);

  ctx.fillStyle = '#8f8f8f';
  ctx.font = '400 8px "Geist Mono", ui-monospace, Menlo, Consolas, monospace';
  ctx.fillText('GEIST TEST PLATE', 12, 58);
  ctx.fillText('192 × 128 PX · 1:1', 12, 70);

  // Contrast step bar at bottom-left
  const greys = ['#171717', '#4d4d4d', '#8f8f8f', '#a1a1a1', '#d4d4d4'];
  greys.forEach((c, i) => {
    ctx.fillStyle = c;
    ctx.fillRect(12 + i * 18, 98, 16, 14);
  });

  const blob = await new Promise(resolve => canvas.toBlob(resolve, 'image/png'));
  return new File([blob], 'geist-plate-192x128.png', { type: 'image/png' });
}
