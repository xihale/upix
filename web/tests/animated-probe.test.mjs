import test from 'node:test';
import assert from 'node:assert/strict';

import { decodeInputImage, probeAnimationInfo } from '../src/runtime/image-io.js';

function makeAnimatedGifBytes() {
  // Minimal valid 2-frame 2x2 GIF89a with two Image Descriptors (0x2C)
  return new Uint8Array([
    0x47, 0x49, 0x46, 0x38, 0x39, 0x61, // GIF89a
    0x02, 0x00, 0x02, 0x00,             // 2x2
    0x80, 0x00, 0x00,                   // GCT flag (2 entries = 6 bytes)
    0x00, 0x00, 0x00, 0xff, 0xff, 0xff, // GCT
    // Frame 1
    0x2c, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
    0x02, 0x02, 0x4c, 0x01, 0x00,
    // Frame 2
    0x2c, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
    0x02, 0x02, 0x4c, 0x01, 0x00,
    0x3b, // Trailer
  ]);
}

function makeStaticGifBytes() {
  return new Uint8Array([
    0x47, 0x49, 0x46, 0x38, 0x39, 0x61,
    0x02, 0x00, 0x02, 0x00,
    0x80, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xff, 0xff, 0xff,
    0x2c, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
    0x02, 0x02, 0x4c, 0x01, 0x00,
    0x3b,
  ]);
}

function makeAnimatedWebpBytes() {
  // RIFF....WEBPVP8X (flags=0x02 anim, 4x4) + 2 dummy ANMF chunks
  const buf = new Uint8Array(30 + 2 * 16);
  const v = new DataView(buf.buffer);
  buf.set([0x52, 0x49, 0x46, 0x46], 0); // RIFF
  v.setUint32(4, buf.byteLength - 8, true);
  buf.set([0x57, 0x45, 0x42, 0x50], 8); // WEBP
  buf.set([0x56, 0x50, 0x38, 0x58], 12); // VP8X
  v.setUint32(16, 10, true);
  buf[20] = 0x02; // animation flag
  buf[24] = 3; // width - 1 = 3 -> 4
  buf[27] = 3; // height - 1 = 3 -> 4
  // ANMF chunk 1
  buf.set([0x41, 0x4e, 0x4d, 0x46], 30);
  v.setUint32(34, 8, true);
  // ANMF chunk 2
  buf.set([0x41, 0x4e, 0x4d, 0x46], 46);
  v.setUint32(50, 8, true);
  return buf;
}

test('probeAnimationInfo detects animated vs static GIF and animated WebP', () => {
  const animGif = probeAnimationInfo(makeAnimatedGifBytes(), 'gif');
  assert.equal(animGif.isAnimated, true);
  assert.equal(animGif.frameCount, 2);

  const staticGif = probeAnimationInfo(makeStaticGifBytes(), 'gif');
  assert.equal(staticGif.isAnimated, false);
  assert.equal(staticGif.frameCount, 1);

  const animWebp = probeAnimationInfo(makeAnimatedWebpBytes(), 'webp');
  assert.equal(animWebp.isAnimated, true);
  assert.equal(animWebp.frameCount, 2);
});

test('decodeInputImage metadataOnly returns isAnimated and frameCount for animated GIF and WebP', async () => {
  const dummyWasm = { probeSrMarker: () => null };

  const gifBlob = new globalThis.Blob([makeAnimatedGifBytes()], { type: 'image/gif' });
  const gifMeta = await decodeInputImage(gifBlob, dummyWasm, { metadataOnly: true });
  assert.equal(gifMeta.format, 'GIF');
  assert.equal(gifMeta.width, 2);
  assert.equal(gifMeta.height, 2);
  assert.equal(gifMeta.isAnimated, true);
  assert.equal(gifMeta.frameCount, 2);

  const webpBlob = new globalThis.Blob([makeAnimatedWebpBytes()], { type: 'image/webp' });
  const webpMeta = await decodeInputImage(webpBlob, dummyWasm, { metadataOnly: true });
  assert.equal(webpMeta.format, 'WEBP');
  assert.equal(webpMeta.width, 4);
  assert.equal(webpMeta.height, 4);
  assert.equal(webpMeta.isAnimated, true);
  assert.equal(webpMeta.frameCount, 2);
});
