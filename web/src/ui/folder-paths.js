// Lightweight relative-path sanitization, structured ZIP entry naming,
// OS metadata filtering, and synchronous DataTransfer handle capture.

const OS_METADATA_NAMES = new Set([
  '.ds_store',
  'thumbs.db',
  'desktop.ini',
  '.localized',
]);

/**
 * Strip ASCII control characters from a path string.
 * @param {string} str
 * @returns {string}
 */
function stripControlChars(str) {
  let out = '';
  for (let i = 0; i < str.length; i += 1) {
    const code = str.charCodeAt(i);
    if (code >= 0x20 && code !== 0x7f) out += str[i];
  }
  return out;
}

/**
 * Strip leading slashes, normalize backslashes, drop empty / `.` / `..`
 * traversal segments, and remove ASCII control characters.
 * @param {string} rawPath
 * @returns {string}
 */
export function sanitizeRelativePath(rawPath) {
  if (typeof rawPath !== 'string' || !rawPath) return '';
  const cleaned = stripControlChars(rawPath.replace(/\\/g, '/'));
  const segments = [];
  for (const part of cleaned.split('/')) {
    const trimmed = part.trim();
    if (!trimmed || trimmed === '.' || trimmed === '..') continue;
    segments.push(trimmed);
  }
  return segments.join('/');
}

/**
 * Return the sanitized parent directory prefix of a relative path, or `''`
 * if the path is flat (has no folder component).
 * @param {string} relativePath
 * @returns {string}
 */
export function getRelativeDir(relativePath) {
  const safe = sanitizeRelativePath(relativePath);
  const slash = safe.lastIndexOf('/');
  return slash > 0 ? safe.slice(0, slash) : '';
}

/**
 * Combine a sanitized relative folder path (from `item.relativePath`) with a
 * leaf output filename (from the filename template) for batch ZIP export.
 * @param {string} relativePath
 * @param {string} outputFilename
 * @returns {string}
 */
export function buildZipEntryName(relativePath, outputFilename) {
  const dir = getRelativeDir(relativePath);
  const safeLeaf = sanitizeRelativePath(outputFilename).split('/').pop() || 'image.png';
  return dir ? `${dir}/${safeLeaf}` : safeLeaf;
}

/**
 * Deduplicate an archive path against `usedSet` by appending `${sep}${n}` to
 * the leaf filename stem (ignoring dots in parent directory names).
 * Mutates `usedSet` to record the returned unique name.
 * @param {string} rawPath
 * @param {Set<string>} usedSet
 * @param {string} [sep='-']
 * @returns {string}
 */
export function dedupeArchivePath(rawPath, usedSet, sep = '-') {
  const safePath = sanitizeRelativePath(rawPath) || 'image.png';
  if (!usedSet.has(safePath)) {
    usedSet.add(safePath);
    return safePath;
  }
  const slash = safePath.lastIndexOf('/');
  const dir = slash >= 0 ? safePath.slice(0, slash + 1) : '';
  const leaf = slash >= 0 ? safePath.slice(slash + 1) : safePath;
  const dot = leaf.lastIndexOf('.');
  const stem = dot > 0 ? leaf.slice(0, dot) : leaf;
  const ext = dot > 0 ? leaf.slice(dot) : '';
  let n = 2;
  let candidate = `${dir}${stem}${sep}${n}${ext}`;
  while (usedSet.has(candidate)) {
    n += 1;
    candidate = `${dir}${stem}${sep}${n}${ext}`;
  }
  usedSet.add(candidate);
  return candidate;
}

/**
 * Detect hidden OS metadata files (`.DS_Store`, `Thumbs.db`, `desktop.ini`,
 * AppleDouble `._*`, etc.) so they are silently skipped during folder imports
 * instead of inflating the unsupported-files warning toast.
 * @param {File | { name?: string }} file
 * @returns {boolean}
 */
export function isIgnoredMetadataFile(file) {
  const name = String(file?.name ?? '').trim();
  if (!name) return false;
  const lower = name.toLowerCase();
  if (OS_METADATA_NAMES.has(lower)) return true;
  if (lower.startsWith('._')) return true;
  if (name === 'Icon\r') return true;
  return false;
}

/**
 * Synchronously capture `DataTransfer.files` and `webkitGetAsEntry()` handles
 * inside the `drop` event handler before any `await`, because browsers clear
 * `DataTransfer` once the drop handler yields.
 * @param {DataTransfer | null | undefined} dataTransfer
 * @returns {{ fallbackFiles: File[], entries: any[], hasEntryApi: boolean }}
 */
export function captureDroppedDataTransfer(dataTransfer) {
  const fallbackFiles = [...(dataTransfer?.files ?? [])];
  const rawItems = [...(dataTransfer?.items ?? [])];
  const entries = [];
  let hasEntryApi = false;

  for (const item of rawItems) {
    if (typeof item?.webkitGetAsEntry === 'function') {
      const entry = item.webkitGetAsEntry();
      if (entry) {
        hasEntryApi = true;
        entries.push(entry);
      }
    }
  }

  return { fallbackFiles, entries, hasEntryApi };
}
