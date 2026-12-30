// Pure folder import, recursive DataTransfer traversal, path sanitization,
// and structured ZIP entry naming helpers (no DOM dependencies so unit tests
// can exercise every path directly in Node).

import {
  captureDroppedDataTransfer,
  sanitizeRelativePath,
} from './folder-paths.js';

export {
  buildZipEntryName,
  captureDroppedDataTransfer,
  dedupeArchivePath,
  getRelativeDir,
  isIgnoredMetadataFile,
  sanitizeRelativePath,
} from './folder-paths.js';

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
 * Recursively walk a synchronously captured `DataTransfer` snapshot.
 *
 * Loops `FileSystemDirectoryReader.readEntries()` until it returns an empty
 * array (handling Chromium's 100-entry pagination cap) and yields between
 * batches so large trees never block the main thread.
 *
 * @param {{ fallbackFiles?: File[], entries?: any[], hasEntryApi?: boolean }} snapshot
 * @param {{ yieldFn?: () => Promise<void>, yieldEvery?: number }} [options]
 * @returns {Promise<{ files: Array<{ file: File, relativePath: string }>, fromDirectory: boolean }>}
 */
export async function walkDroppedSnapshot(snapshot, options = {}) {
  const yieldFn = options.yieldFn ?? defaultYield;
  const yieldEvery = options.yieldEvery ?? 64;
  const fallbackFiles = snapshot?.fallbackFiles ?? [];
  const entries = snapshot?.entries ?? [];
  const hasEntryApi = Boolean(snapshot?.hasEntryApi);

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

/**
 * Recursively collect files from a `DataTransfer` object.
 *
 * Captures `webkitGetAsEntry()` handles and fallback `files` synchronously
 * before yielding, because browsers clear `DataTransfer` once the `drop`
 * handler returns.
 *
 * @param {DataTransfer | null | undefined} dataTransfer
 * @param {{ yieldFn?: () => Promise<void>, yieldEvery?: number }} [options]
 * @returns {Promise<{ files: Array<{ file: File, relativePath: string }>, fromDirectory: boolean }>}
 */
export async function extractDroppedFiles(dataTransfer, options = {}) {
  const snapshot = captureDroppedDataTransfer(dataTransfer);
  return walkDroppedSnapshot(snapshot, options);
}
