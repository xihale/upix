// Curated picks and concise hover descriptions for the Web Models catalog.

import { getLocale } from '../i18n/index.js';

// Curated primary picks: strictly 1–2 per core scenario instead of marking every
// lightweight variant as "recommended".
const CURATED_PICK_MODELS = new Set([
  'Real-ESRGANv3-anime-x2',
  'AnimeSharp-x4',
  'Real-ESRGANv3-general-x4',
  'Real-ESRGAN-x4plus',
  'UltraSharp-x4',
  'Archivist-Medium-Compact-x1',
]);

export function isCuratedPick(modelOrName) {
  const name = typeof modelOrName === 'string' ? modelOrName : modelOrName?.name ?? '';
  return CURATED_PICK_MODELS.has(name);
}

function isZh() {
  return String(getLocale() || '').toLowerCase().startsWith('zh');
}

const HINTS = [
  [/^real-esrganv3-anime/i, '轻量动漫默认首选：线条利落且清噪极快', 'Lightweight anime default: crisp lines & fast denoising'],
  [/^real-esrganv3-general/i, '轻量照片 4× 默认首选：抗 JPEG/WebP 压缩稳健', 'Lightweight 4× photo default: robust against JPEG/WebP compression'],
  [/^real-esrgan-x4plus-anime/i, '动漫/插画 4× 参考画质，保留复杂纹理与渐变', 'Reference 4× anime quality for dense artwork & gradients'],
  [/^real-esrgan-x4plus$/i, '照片 4× 重建旗舰（31 MB，建议 WebGPU）', 'Heavyweight 4× photo reference (31 MB, WebGPU recommended)'],
  [/^real-esrgan-x2plus$/i, '照片 2× 参考画质（31 MB，建议 WebGPU）', 'Heavyweight 2× photo reference (31 MB, WebGPU recommended)'],
  [/^real-cugan.*no-denoise/i, '动漫无降噪：保留原始颗粒，适合干净片源', 'Anime with zero smoothing: preserves grain on clean sources'],
  [/^real-cugan.*conservative/i, '动漫温和修复：尽量少改动原图结构', 'Conservative anime restoration with minimal alteration'],
  [/^real-cugan/i, '动漫强力去噪：适合重压缩番剧与低码率截图', 'Strong anime denoising for heavily compressed captures'],
  [/^animesharp/i, '动漫 4× 线条锐化经典（CC-BY-NC-SA）', 'Classic 4× anime line sharpener (CC-BY-NC-SA)'],
  [/^animejanai/i, '源自 mpv 实时播放生态的 2× 轻量动漫网', 'Fast 2× compact anime model from mpv playback'],
  [/^modernspanimation/i, '现代动画 2× SPAN 网络，兼顾清晰度与自然观感', 'Modern 2× anime SPAN balancing crispness & natural shading'],
  [/^hfa2k-ludvae/i, '极轻量粗糙动漫源 2× 修复网（0.8 MB）', 'Ultra-light 0.8 MB 2× cleaner for rough anime sources'],
  [/^hfa2k-x4$/i, '粗糙动漫源 4× 重型重建网', 'Heavyweight 4× RRDB restoration for degraded anime'],
  [/^ultrasharp/i, '综合写实 4× 首选：高锐度保纹理（适合干净源）', 'All-rounder 4× pick: crisp textures on clean inputs'],
  [/^remacri/i, '综合写实 4× 经典：观感自然温和，适合人像', 'Natural 4× classic avoiding over-sharpening'],
  [/^nmkd-siax/i, '专注纹理保留的 4× 写实/材质模型', 'Detail-preserving 4× model for clean photos & textures'],
  [/^bsrgan/i, 'ICCV 2021 多劣化实用模型（Apache-2.0）', 'ICCV 2021 practical blind degradation model (Apache-2.0)'],
  [/^lsdir-compact/i, '照片 4× 轻量网，同速下画面比 v3-general 更干净', 'Fast 4× photo net, cleaner than v3-general at similar speed'],
  [/^nomoswebphoto/i, '网络照片 4× RealPLKSR：画质与体积均衡', 'Web photo 4× RealPLKSR: balanced quality & size'],
  [/^nomos2-otf/i, '现代相机与网络劣化 4× 照片大模型', 'Modern 4× RRDB photo model for real camera/web degradations'],
  [/^nomos8ksc/i, '强去模糊与去压缩 4× 照片大模型', 'Heavyweight 4× photo model with strong deblur & cleanup'],
  [/^nomosuni-span/i, '极轻量照片系列（0.8 MB），适合快速批处理', 'Ultra-light photo model (0.8 MB) for instant batching'],
  [/^nomosuni-compact/i, '轻量照片 2× 模型，适配社交软件压缩图', 'Fast 2× photo model for social-media JPEG compression'],
  [/^parimg-compact/i, '轻量照片 2× 模型，清理与降噪力度更强', 'Fast 2× photo compact with stronger artifact cleanup'],
  [/^archivist-medium/i, '1× 原尺寸修复首选：均衡清胶片颗粒与压缩污损', 'Top 1× restoration pick: cleans film grain & compression in place'],
  [/^archivist-rough/i, '激进 1× 修复网，仅建议重度损毁片源使用', 'Aggressive 1× cleaner for severely damaged video/anime frames'],
  [/^dejpg-realplksr/i, '1× 原尺寸去除严重 JPEG 8×8 块效应', '1× specialist for removing heavy JPEG blocking'],
  [/^denoise-realplksr/i, '1× 原尺寸照片降噪（高 ISO 夜景与彩噪）', '1× high-ISO photo denoiser preserving structural edges'],
  [/^deh264-realplksr/i, '1× 原尺寸去除 H.264 视频压缩块与振铃', '1× cleaner for H.264 video macroblocking & ringing'],
  [/^nes-composite/i, '1× 复古 NES/FC 复合视频采集画面还原 RGB', '1× NES composite capture cleanup removing dot crawl'],
  [/^genesis-cleanup/i, '1× Mega Drive / Genesis 采集画面去模糊与载波噪点', '1× Genesis/MD composite capture cleanup'],
];

export function getModelHint(model) {
  if (!model) return '';
  const hit = HINTS.find(([re]) => re.test(model.name));
  if (!hit) return model.name;
  return isZh() ? hit[1] : hit[2];
}
