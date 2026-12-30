// Pure output-filename template expansion, sanitization, and batch ZIP naming helpers.

export const DEFAULT_FILENAME_TEMPLATE = '{stem}_{model}_x{scale}';

// Strip OS-forbidden characters (< > : " / \ | ? *), ASCII control chars,
// and '..' traversal segments while preserving valid Unicode characters.
function sanitizeFilenamePart(raw) {
  let out = '';
  for (const ch of String(raw ?? '')) {
    const code = ch.charCodeAt(0);
    if (code < 0x20 || code === 0x7f) continue;
    if ('<>:"/\\|?*'.includes(ch)) continue;
    out += ch;
  }
  while (out.includes('..')) {
    out = out.replaceAll('..', '');
  }
  return out.replace(/^[.\s]+|[.\s]+$/g, '');
}

function formatScaleToken(scale) {
  const num = Number(scale);
  if (!Number.isFinite(num) || num <= 0) return '';
  const rounded = Math.round(num);
  if (Math.abs(num - rounded) < 1e-6) return String(rounded);
  return num.toFixed(2).replace(/\.?0+$/, '');
}

export function formatOutputFilename(originalName, modelName, scale, ext, options = {}) {
  const rawStem = String(originalName || 'image').replace(/\.[^.]+$/, '');
  const safeStem = sanitizeFilenamePart(rawStem) || 'image';
  const safeModel = sanitizeFilenamePart(
    String(modelName || 'upix').replace(/[/\\\s]+/g, '_'),
  ) || 'upix';
  const scaleStr = formatScaleToken(scale);
  const wNum = Number(options?.width || 0);
  const hNum = Number(options?.height || 0);
  const wStr = Number.isFinite(wNum) && wNum > 0 ? String(Math.round(wNum)) : '';
  const hStr = Number.isFinite(hNum) && hNum > 0 ? String(Math.round(hNum)) : '';

  const rawTemplate = typeof options?.template === 'string' && options.template.trim()
    ? options.template
    : DEFAULT_FILENAME_TEMPLATE;

  const tokens = {
    stem: safeStem,
    model: safeModel,
    scale: scaleStr,
    w: wStr,
    h: hStr,
  };

  const expanded = rawTemplate.replace(/\{([^{}]+)\}/g, (match, key) => (
    Object.prototype.hasOwnProperty.call(tokens, key) ? tokens[key] : match
  ));
  const finalStem = sanitizeFilenamePart(expanded) || safeStem;
  const cleanExt = String(ext || 'png').replace(/^\.+/, '') || 'png';
  return `${finalStem}.${cleanExt}`;
}

export function sanitizeFilename(filename, fallback = 'image.png') {
  const splitParts = (raw) => {
    const str = String(raw ?? '').trim();
    const match = str.match(/^(.*?)(\.[^./\\]+)$/);
    return {
      stem: sanitizeFilenamePart(match ? match[1] : str),
      ext: sanitizeFilenamePart(match ? match[2].slice(1) : ''),
    };
  };
  const primary = splitParts(filename);
  const fb = splitParts(fallback);
  const stem = primary.stem || fb.stem || 'image';
  const ext = primary.ext || fb.ext;
  return ext ? `${stem}.${ext}` : stem;
}

export function appendFilenameSuffix(filename, n) {
  return String(filename).replace(/(\.[^.]+)?$/, `-${n}$1`);
}

export function formatBatchZipFilename(date = new Date()) {
  const d = date instanceof Date ? date : new Date(date);
  const pad2 = n => String(n).padStart(2, '0');
  const y = d.getFullYear();
  const mo = pad2(d.getMonth() + 1);
  const da = pad2(d.getDate());
  const h = pad2(d.getHours());
  const mi = pad2(d.getMinutes());
  const s = pad2(d.getSeconds());
  return `upix-batch-${y}${mo}${da}-${h}${mi}${s}.zip`;
}
