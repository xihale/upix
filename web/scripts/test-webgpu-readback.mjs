// Real-WebGPU regression test and before/after benchmark for double-buffered
// tile readback (`WebGpuBackend.runTiles`).
//
// Usage:
//   node ./scripts/test-webgpu-readback.mjs

import assert from 'node:assert/strict';
import { existsSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import puppeteer from 'puppeteer-core';
import { createServer } from 'vite';

const SCRIPT_DIR = path.dirname(fileURLToPath(import.meta.url));
const WEB_ROOT = path.resolve(SCRIPT_DIR, '..');

function detectChromeBinary() {
  const candidates = [
    process.env.CHROME_BIN,
    '/usr/bin/google-chrome',
    '/usr/bin/google-chrome-stable',
    '/usr/bin/google-chrome-beta',
    '/usr/bin/chromium',
  ].filter(Boolean);
  for (const bin of candidates) {
    if (existsSync(bin)) return bin;
  }
  throw new Error('No Chrome/Chromium binary found (set CHROME_BIN)');
}

async function main() {
  const chromeBin = detectChromeBinary();
  const viteServer = await createServer({
    root: WEB_ROOT,
    logLevel: 'silent',
    server: { host: '127.0.0.1', port: 0, strictPort: false },
  });
  await viteServer.listen();
  const port = viteServer.httpServer.address().port;
  const pageUrl = `http://127.0.0.1:${port}/`;

  const browser = await puppeteer.launch({
    executablePath: chromeBin,
    headless: 'new',
    args: [
      '--no-sandbox',
      '--enable-unsafe-webgpu',
      '--use-vulkan=swiftshader',
      '--enable-features=Vulkan',
    ],
  });

  try {
    const page = await browser.newPage();
    const pageErrors = [];
    page.on('pageerror', (err) => pageErrors.push(err.message || String(err)));

    await page.goto(pageUrl, { waitUntil: 'domcontentloaded' });

    const results = await page.evaluate(async () => {
      const { WebGpuBackend } = await import('/src/runtime/backends/webgpu.js');

      const unhandledRejections = [];
      window.addEventListener('unhandledrejection', (e) => {
        unhandledRejections.push(String(e.reason));
      });

      // Deterministic synthetic 2x upscaler ncnn graph:
      // input -> 3x3 conv (C -> 4C, bias + ReLU) -> pixel_shuffle (r=2) -> output (2x H, 2x W, C)
      function makeSyntheticBridge(channels, scale = 2) {
        const outC = channels * scale * scale;
        const k = 3;
        const weightLen = outC * channels * k * k;
        const biasLen = outC;
        const weights = new Float32Array(weightLen + biasLen);
        for (let i = 0; i < weightLen; i += 1) {
          weights[i] = ((Math.sin(i * 12.9898 + 1.23) * 43758.5453) % 1) * 0.25 + 0.05;
        }
        for (let i = 0; i < biasLen; i += 1) {
          weights[weightLen + i] = 0.02 * (i + 1);
        }
        const meta = {
          scale_factor: scale,
          prepadding: 0,
          input_align: 1,
          blob_count: 3,
          input_blob: 0,
          output_blob: 2,
          blob_consumers: [1, 1, 0],
          layers: [
            { bottoms: [], tops: [0], op: { op: 'input' } },
            {
              bottoms: [0],
              tops: [1],
              op: {
                op: 'convolution',
                num_output: outC,
                kernel_w: k,
                kernel_h: k,
                stride_w: 1,
                stride_h: 1,
                dilation_w: 1,
                dilation_h: 1,
                pad_left: 1,
                pad_right: 1,
                pad_top: 1,
                pad_bottom: 1,
                group: 1,
                bias_term: 1,
                activation_type: 1, // ReLU
                activation_params: [],
                weight: { offset: 0, len: weightLen },
                bias: { offset: weightLen, len: biasLen },
              },
            },
            {
              bottoms: [1],
              tops: [2],
              op: {
                op: 'pixel_shuffle',
                upscale_factor: scale,
                mode: 0,
              },
            },
          ],
        };
        return {
          loadModel() {
            return {
              meta,
              getWeightsView() { return weights; },
              dispose() {},
            };
          },
        };
      }

      function computeRegions(imgW, imgH, tileSize, overlap = 16) {
        const regions = [];
        const step = Math.max(1, tileSize - overlap * 2);
        for (let y = 0; y < imgH; y += step) {
          const h = Math.min(tileSize, imgH - y);
          for (let x = 0; x < imgW; x += step) {
            const w = Math.min(tileSize, imgW - x);
            regions.push({ x, y, width: w, height: h });
            if (x + w >= imgW) break;
          }
          if (y + h >= imgH) break;
        }
        return regions;
      }

      function makeExtractTile(imgW, imgH, channels) {
        const src = new Float32Array(imgW * imgH * channels);
        for (let i = 0; i < src.length; i += 1) {
          src[i] = ((i * 37 + 13) % 256) / 255.0;
        }
        return (region, ch) => {
          const out = new Float32Array(region.width * region.height * ch);
          for (let row = 0; row < region.height; row += 1) {
            const srcOff = ((region.y + row) * imgW + region.x) * ch;
            const dstOff = row * region.width * ch;
            out.set(src.subarray(srcOff, srcOff + region.width * ch), dstOff);
          }
          return out;
        };
      }

      // Baseline serialized runner matching pre-change `runTiles` behavior.
      async function runSerializedBaseline(backend, { wasmBridge, modelPayload, regions, extractTile, channels, onTileDone }) {
        const model = await backend.prepareModel(wasmBridge, modelPayload, false);
        if (regions.length > 0) {
          backend.getOrCreateTilePlan(model, regions[0].width, regions[0].height, channels);
        }
        let nextTileIn = regions.length > 0 ? extractTile(regions[0], channels) : null;
        let pendingDone = null;
        for (let i = 0; i < regions.length; i += 1) {
          const region = regions[i];
          const tileIn = nextTileIn;
          const t0 = performance.now();
          const gpuPromise = backend.inferTileGpu(model, tileIn, region.width, region.height, channels);
          if (pendingDone) {
            onTileDone(pendingDone.idx, pendingDone.region, pendingDone.tileOut, pendingDone.elapsedMs);
          }
          nextTileIn = (i + 1 < regions.length) ? extractTile(regions[i + 1], channels) : null;
          const tileOut = await gpuPromise;
          pendingDone = { idx: i, region, tileOut, elapsedMs: performance.now() - t0 };
        }
        if (pendingDone) {
          onTileDone(pendingDone.idx, pendingDone.region, pendingDone.tileOut, pendingDone.elapsedMs);
        }
      }

      function floatArraysBitEqual(a, b) {
        if (a.length !== b.length) return false;
        const ia = new Int32Array(a.buffer, a.byteOffset, a.length);
        const ib = new Int32Array(b.buffer, b.byteOffset, b.length);
        for (let i = 0; i < ia.length; i += 1) {
          if (ia[i] !== ib[i]) return false;
        }
        return true;
      }

      const backend = new WebGpuBackend();
      await backend.init();
      const gpuErrors = [];
      backend.device.addEventListener('uncapturederror', (e) => {
        gpuErrors.push(e.error ? e.error.message : String(e));
      });

      const report = {};

      // -----------------------------------------------------------------------
      // Test 1: Overlap regression + bit-exactness on multi-tile RGB & RGBA
      // -----------------------------------------------------------------------
      for (const channels of [3, 4]) {
        const imgW = 420;
        const imgH = 310;
        const regions = computeRegions(imgW, imgH, 192, 16);
        const bridge = makeSyntheticBridge(channels, 2);
        const payload = { name: `synth-ch${channels}`, paramText: '', binBytes: new Uint8Array(0) };
        const extract = makeExtractTile(imgW, imgH, channels);

        const baseTiles = [];
        await runSerializedBaseline(backend, {
          wasmBridge: bridge,
          modelPayload: payload,
          regions,
          extractTile: extract,
          channels,
          onTileDone: (idx, _r, out) => {
            baseTiles.push({ idx, out: new Float32Array(out) });
          },
        });

        let maxConcurrentInFlight = 0;
        const origSubmit = backend.submitTileGpu.bind(backend);
        backend.submitTileGpu = (...args) => {
          const sub = origSubmit(...args);
          let totalInFlight = 0;
          for (const p of backend.loadedModel.planCache.values()) {
            totalInFlight += p.inFlightReads || 0;
          }
          if (totalInFlight > maxConcurrentInFlight) maxConcurrentInFlight = totalInFlight;
          return sub;
        };

        const pipeTiles = [];
        try {
          await backend.runTiles({
            wasmBridge: bridge,
            modelPayload: payload,
            regions,
            extractTile: extract,
            channels,
            preferFp16: false,
            onTileDone: (idx, _r, out) => {
              pipeTiles.push({ idx, out: new Float32Array(out) });
            },
          });
        } finally {
          backend.submitTileGpu = origSubmit;
        }

        const orderExact = pipeTiles.length === regions.length
          && pipeTiles.every((t, i) => t.idx === i);
        const bitExact = pipeTiles.length === baseTiles.length
          && pipeTiles.every((t, i) => floatArraysBitEqual(t.out, baseTiles[i].out));
        const allReadbackUnmapped = Array.from(backend.loadedModel.planCache.values()).every(
          (p) => p.inFlightReads === 0
            && p.readbackBuffers.length === 2
            && p.readbackBuffers.every((rb) => rb.mapState === 'unmapped'),
        );

        report[`equivalence_ch${channels}`] = {
          tiles: regions.length,
          distinctShapes: new Set(regions.map((r) => `${r.width}x${r.height}`)).size,
          maxConcurrentInFlight,
          orderExact,
          bitExact,
          allReadbackUnmapped,
        };
      }

      // -----------------------------------------------------------------------
      // Test 2: Edge-tile plan cache eviction safety (> MAX_CACHED_PLANS = 4)
      // -----------------------------------------------------------------------
      {
        const channels = 3;
        const bridge = makeSyntheticBridge(channels, 2);
        const payload = { name: 'synth-eviction', paramText: '', binBytes: new Uint8Array(0) };
        const shapes = [
          { x: 0, y: 0, width: 64, height: 64 },
          { x: 0, y: 0, width: 60, height: 64 },
          { x: 0, y: 0, width: 64, height: 56 },
          { x: 0, y: 0, width: 60, height: 56 },
          { x: 0, y: 0, width: 52, height: 64 },
          { x: 0, y: 0, width: 48, height: 48 },
          { x: 0, y: 0, width: 64, height: 64 },
        ];
        const extract = (region, ch) => new Float32Array(region.width * region.height * ch).fill(0.3);
        const seen = [];
        await backend.runTiles({
          wasmBridge: bridge,
          modelPayload: payload,
          regions: shapes,
          extractTile: extract,
          channels,
          preferFp16: false,
          onTileDone: (idx) => seen.push(idx),
        });
        const allIdle = Array.from(backend.loadedModel.planCache.values()).every((p) => p.inFlightReads === 0);
        report.evictionSafety = {
          completed: seen.length,
          expected: shapes.length,
          cacheSize: backend.loadedModel.planCache.size,
          allIdle,
        };
      }

      // -----------------------------------------------------------------------
      // Test 3: Single-slot OOM fallback
      // -----------------------------------------------------------------------
      {
        const channels = 3;
        const bridge = makeSyntheticBridge(channels, 2);
        const payload = { name: 'synth-oom-fallback', paramText: '', binBytes: new Uint8Array(0) };
        const regions = computeRegions(260, 260, 128, 16);
        const extract = makeExtractTile(260, 260, channels);

        const origCreateBuffer = backend.device.createBuffer.bind(backend.device);
        let mapReadCount = 0;
        backend.device.createBuffer = (desc) => {
          if ((desc.usage & GPUBufferUsage.MAP_READ) !== 0) {
            mapReadCount += 1;
            if (mapReadCount % 2 === 0) {
              throw new Error('Simulated OOM on second readback buffer');
            }
          }
          return origCreateBuffer(desc);
        };

        let maxConcurrentOom = 0;
        const origSubmit = backend.submitTileGpu.bind(backend);
        backend.submitTileGpu = (...args) => {
          const sub = origSubmit(...args);
          let total = 0;
          for (const p of backend.loadedModel.planCache.values()) total += p.inFlightReads || 0;
          if (total > maxConcurrentOom) maxConcurrentOom = total;
          return sub;
        };

        const oomTiles = [];
        try {
          await backend.runTiles({
            wasmBridge: bridge,
            modelPayload: payload,
            regions,
            extractTile: extract,
            channels,
            preferFp16: false,
            onTileDone: (idx, _r, out) => oomTiles.push({ idx, out: new Float32Array(out) }),
          });
        } finally {
          backend.device.createBuffer = origCreateBuffer;
          backend.submitTileGpu = origSubmit;
        }

        const singleSlotOnly = Array.from(backend.loadedModel.planCache.values()).every(
          (p) => p.readbackBuffers.length === 1 && p.inFlightReads === 0,
        );
        report.oomFallback = {
          completed: oomTiles.length,
          expected: regions.length,
          singleSlotOnly,
          maxConcurrentOom,
        };
      }

      // -----------------------------------------------------------------------
      // Test 4: Cancellation mid-run (AbortController) & clean buffer state
      // -----------------------------------------------------------------------
      {
        const channels = 3;
        const bridge = makeSyntheticBridge(channels, 2);
        const payload = { name: 'synth-abort', paramText: '', binBytes: new Uint8Array(0) };
        const regions = computeRegions(512, 512, 128, 16);
        const extract = makeExtractTile(512, 512, channels);

        const controller = new AbortController();
        let caughtName = null;
        let doneBeforeAbort = 0;
        try {
          await backend.runTiles({
            wasmBridge: bridge,
            modelPayload: payload,
            regions,
            extractTile: extract,
            channels,
            preferFp16: false,
            signal: controller.signal,
            onTileDone: () => {
              doneBeforeAbort += 1;
              if (doneBeforeAbort === 2) controller.abort();
            },
          });
        } catch (err) {
          caughtName = err && err.name;
        }

        // Give microtasks a tick to surface any unhandled rejections.
        await new Promise((r) => setTimeout(r, 20));

        const cleanAfterAbort = Array.from(backend.loadedModel.planCache.values()).every(
          (p) => p.inFlightReads === 0 && p.readbackBuffers.every((rb) => rb.mapState === 'unmapped'),
        );

        // Also verify reusing the same backend immediately after abort succeeds!
        let postAbortCompleted = 0;
        await backend.runTiles({
          wasmBridge: bridge,
          modelPayload: payload,
          regions: regions.slice(0, 4),
          extractTile: extract,
          channels,
          preferFp16: false,
          onTileDone: () => { postAbortCompleted += 1; },
        });

        report.cancellation = {
          caughtName,
          doneBeforeAbort,
          cleanAfterAbort,
          postAbortCompleted,
        };
      }

      // -----------------------------------------------------------------------
      // Test 5: Before-and-after benchmark across tile sizes 192, 256, 384
      // -----------------------------------------------------------------------
      report.benchmarks = {};
      {
        const channels = 3;
        const bridge = makeSyntheticBridge(channels, 2);
        const payload = { name: 'synth-bench', paramText: '', binBytes: new Uint8Array(0) };
        // Warm up model
        await backend.prepareModel(bridge, payload, false);

        for (const tileSize of [192, 256, 384]) {
          // 12 tiles per tileSize to measure steady-state multi-tile throughput
          const regions = Array.from({ length: 12 }, (_, idx) => ({
            x: (idx % 4) * 32,
            y: Math.floor(idx / 4) * 32,
            width: tileSize,
            height: tileSize,
          }));
          const tileBuf = new Float32Array(tileSize * tileSize * channels).fill(0.42);
          const extract = () => tileBuf;

          // Warmup plan compilation
          await backend.runTiles({
            wasmBridge: bridge,
            modelPayload: payload,
            regions: regions.slice(0, 2),
            extractTile: extract,
            channels,
            preferFp16: false,
            onTileDone: () => {},
          });

          const tBase0 = performance.now();
          await runSerializedBaseline(backend, {
            wasmBridge: bridge,
            modelPayload: payload,
            regions,
            extractTile: extract,
            channels,
            onTileDone: () => {},
          });
          const baseMs = performance.now() - tBase0;

          const tPipe0 = performance.now();
          await backend.runTiles({
            wasmBridge: bridge,
            modelPayload: payload,
            regions,
            extractTile: extract,
            channels,
            preferFp16: false,
            onTileDone: () => {},
          });
          const pipeMs = performance.now() - tPipe0;

          report.benchmarks[`tile_${tileSize}`] = {
            tiles: regions.length,
            baselineMs: +baseMs.toFixed(2),
            pipelinedMs: +pipeMs.toFixed(2),
            baselineTilesPerSec: +(regions.length * 1000 / baseMs).toFixed(2),
            pipelinedTilesPerSec: +(regions.length * 1000 / pipeMs).toFixed(2),
            speedupPct: +(((baseMs - pipeMs) / baseMs) * 100).toFixed(1),
          };
        }
      }

      backend.dispose();
      // Allow any late validation errors to flush.
      await new Promise((r) => setTimeout(r, 20));

      return {
        report,
        gpuErrors,
        unhandledRejections,
      };
    });

    console.log(JSON.stringify(results, null, 2));

    assert.deepEqual(pageErrors, [], `Page errors: ${pageErrors.join('; ')}`);
    assert.deepEqual(results.gpuErrors, [], `WebGPU errors: ${results.gpuErrors.join('; ')}`);
    assert.deepEqual(results.unhandledRejections, [], `Unhandled rejections: ${results.unhandledRejections.join('; ')}`);

    for (const ch of [3, 4]) {
      const eq = results.report[`equivalence_ch${ch}`];
      assert.equal(eq.maxConcurrentInFlight, 2, `ch${ch}: expected 2 concurrent in-flight tiles`);
      assert.equal(eq.orderExact, true, `ch${ch}: onTileDone order mismatch`);
      assert.equal(eq.bitExact, true, `ch${ch}: output pixels not bit-exact`);
      assert.equal(eq.allReadbackUnmapped, true, `ch${ch}: leaked mapped buffers`);
    }

    assert.equal(results.report.evictionSafety.completed, results.report.evictionSafety.expected);
    assert.equal(results.report.evictionSafety.allIdle, true);

    assert.equal(results.report.oomFallback.completed, results.report.oomFallback.expected);
    assert.equal(results.report.oomFallback.singleSlotOnly, true);
    assert.equal(results.report.oomFallback.maxConcurrentOom, 1);

    assert.equal(results.report.cancellation.caughtName, 'AbortError');
    assert.equal(results.report.cancellation.cleanAfterAbort, true);
    assert.equal(results.report.cancellation.postAbortCompleted, 4);

    console.log('\nALL WEBGPU DOUBLE-BUFFER REGRESSION TESTS PASSED!');
  } finally {
    await browser.close();
    await viteServer.close();
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
