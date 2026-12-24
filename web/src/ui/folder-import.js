// Pure folder import, recursive DataTransfer traversal, path sanitization,
// and structured ZIP entry naming helpers (no DOM dependencies so unit tests
// can exercise every path directly in Node).

const OS_METADATA_NAMES = new Set([
  '.ds_store',
  'thumbs.db',
  'desktop.ini',
  '.localized',
]);

/**
 * Strip leading slashes, normalize backslashes, drop empty / `.` / `..`
 * traversal segments, and remove ASCII control characters.
 * @param {string} rawPath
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

function defaultYield() {
  return new Promise(resolve => setTimeout(resolve, 0));
}

function readDirectoryBatch(reader) {
  return new Promise((resolve, reject) => {
    reader.readEntries(resolve, reject);
  });
}

function readFileEntry(entry) {
  return new Promise((resolve, reject) => {
    entry.file(resolve, reject);
  });
}

/**
 * Recursively collect files from a `DataTransfer` object.
 *
 * Captures `webkitGetAsEntry()` handles and fallback `files` synchronously
 * before yielding, because browsers clear `DataTransfer` once the `drop`
 * handler returns. Loops `FileSystemDirectoryReader.readEntries()` until it
 * returns an empty array (handling Chromium's 100-entry pagination cap) and
 * yields between batches so large trees never block the main thread.
 *
 * @param {DataTransfer | null | undefined} dataTransfer
 * @param {{ yieldFn?: () => Promise<void>, yieldEvery?: number }} [options]
 * @returns {Promise<{ files: Array<{ file: File, relativePath: string }>, fromDirectory: boolean }>}
 */
export async function extractDroppedFiles(dataTransfer, options = {}) {
  const yieldFn = options.yieldFn ?? defaultYield;
  const yieldEvery = options.yieldEvery ?? 64;

  // Synchronous capture before any `await`.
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

  if (!hasEntryApi) {
    return {
      files: fallbackFiles.map(file => ({
        file,
        relativePath: sanitizeRelativePath(file?.webkitRelativePath || ''),
      })),
      fromDirectory: false,
    };
  }

  const collected = [];
  let fromDirectory = false;
  let processedSinceYield = 0;

  async function maybeYield(force = false) {
    if (force || processedSinceYield >= yieldEvery) {
      processedSinceYield = 0;
      await yieldFn();
    }
  }

  async function walk(entry, parentPath, insideDirectory) {
    if (!entry) return;
    if (entry.isFile) {
      try {
        const file = await readFileEntry(entry);
        const rawRel = insideDirectory
          ? (entry.fullPath || (parentPath ? `${parentPath}/${file.name}` : file.name))
          : '';
        collected.push({
          file,
          relativePath: insideDirectory ? sanitizeRelativePath(rawRel) : '',
        });
      } catch {
        // Skip unreadable entries without aborting the rest of the drop.
      }
      processedSinceYield += 1;
      await maybeYield();
      return;
    }

    if (entry.isDirectory) {
      fromDirectory = true;
      const dirPath = parentPath ? `${parentPath}/${entry.name}` : entry.name;
      const reader = entry.createReader();
      let batchCount = 0;
      while (true) {
        let batch;
        try {
          batch = await readDirectoryBatch(reader);
        } catch {
          break;
        }
        if (!batch || batch.length === 0) break;
        batchCount += 1;
        if (batchCount > 1) {
          await maybeYield(true);
        }
        for (const child of batch) {
          await walk(child, dirPath, true);
        }
      }
    }
  }

  for (const entry of entries) {
    await walk(entry, '', false);
  }

  return { files: collected, fromDirectory };
}
