import assert from 'node:assert/strict';
import test from 'node:test';

import { createUpixRuntime } from '../src/runtime/index.js';
import { UpixWasmBridge } from '../src/runtime/wasm-bridge.js';
import { captureDroppedDataTransfer } from '../src/ui/folder-paths.js';
import { walkDroppedSnapshot } from '../src/ui/folder-import.js';
import { loadSampleFile } from '../src/sample.js';

const { Blob, File } = globalThis;

test('UpixRuntime defers EncodeWorkerManager until getEncodeWorker() and guards image-io cleanup', async () => {
  const origCreate = UpixWasmBridge.create;
  UpixWasmBridge.create = async () => ({
    dispose() {},
    getCatalog() { return []; },
  });
  try {
    const rt = createUpixRuntime({ idleTimeoutMs: -1, hiddenTimeoutMs: -1 });
    await rt.init();

    assert.equal(rt.encodeWorker, null, 'init() must not eagerly instantiate EncodeWorkerManager');
    assert.equal(rt._imageIoModule, null, 'init() must not load image-io.js');

    // Idle release and dispose before image-io is ever loaded must succeed without loading it.
    assert.equal(rt.releaseIdleResources(), true);
    assert.equal(rt._imageIoModule, null);
    rt.dispose();
    assert.equal(rt._imageIoModule, null);

    await rt.init();
    const [w1, w2] = await Promise.all([rt.getEncodeWorker(), rt.getEncodeWorker()]);
    assert.ok(w1, 'getEncodeWorker() must resolve to an EncodeWorkerManager instance');
    assert.equal(w1, w2, 'concurrent getEncodeWorker() calls must memoize the same instance');
    rt.dispose();
  } finally {
    UpixWasmBridge.create = origCreate;
  }
});

test('captureDroppedDataTransfer preserves files and entries after DataTransfer is cleared before async walk', async () => {
  const nestedFile = new File([new Uint8Array([1, 2, 3])], 'nested.png', { type: 'image/png' });
  const fileEntry = {
    isFile: true,
    isDirectory: false,
    name: 'nested.png',
    fullPath: '/album/nested.png',
    file(onSuccess) { onSuccess(nestedFile); },
  };
  let readCount = 0;
  const dirEntry = {
    isFile: false,
    isDirectory: true,
    name: 'album',
    fullPath: '/album',
    createReader() {
      return {
        readEntries(onSuccess) {
          readCount += 1;
          onSuccess(readCount === 1 ? [fileEntry] : []);
        },
      };
    },
  };

  // Simulate browser DataTransfer that gets cleared immediately after drop handler yields.
  const dataTransfer = {
    files: [nestedFile],
    items: [{ webkitGetAsEntry: () => dirEntry }],
  };

  const snapshot = captureDroppedDataTransfer(dataTransfer);
  dataTransfer.files = [];
  dataTransfer.items = [];

  await Promise.resolve();
  const result = await walkDroppedSnapshot(snapshot);
  assert.equal(result.fromDirectory, true);
  assert.equal(result.files.length, 1);
  assert.equal(result.files[0].file, nestedFile);
  assert.equal(result.files[0].relativePath, 'album/nested.png');
});

test('loadSampleFile dynamically loads offline canvas generator when fetch fails', async () => {
  const origDocument = globalThis.document;
  const fakeCtx = {
    fillStyle: '',
    strokeStyle: '',
    lineWidth: 0,
    font: '',
    textBaseline: '',
    fillRect() {},
    beginPath() {},
    moveTo() {},
    lineTo() {},
    arc() {},
    stroke() {},
    fill() {},
    fillText() {},
  };
  globalThis.document = {
    createElement(tag) {
      assert.equal(tag, 'canvas');
      return {
        width: 0,
        height: 0,
        getContext: () => fakeCtx,
        toBlob: (cb, type) => cb(new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47])], { type })),
      };
    },
  };
  try {
    const file = await loadSampleFile('photo', {
      fetchImpl: async () => { throw new Error('offline'); },
    });
    assert.equal(file.name, 'geist-plate-192x128.png');
    assert.equal(file.type, 'image/png');
    assert.ok(file.size > 0);
  } finally {
    if (origDocument === undefined) delete globalThis.document;
    else globalThis.document = origDocument;
  }
});
