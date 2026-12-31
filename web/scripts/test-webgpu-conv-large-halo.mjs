// Real-WebGPU numerical parity regression test for `conv_large_halo`.
//
// Verifies that bounding the shared-memory staging loops to active `kw`/`kh`
// dimensions preserves exact numerical parity against a CPU reference across
// square, non-square, non-multiple-of-4 `out_g`, and partial spatial tile cases.
//
// Usage:
//   node ./scripts/test-webgpu-conv-large-halo.mjs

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

      function makeDeterministicArray(len, seedOffset) {
        const arr = new Float32Array(len);
        for (let i = 0; i < len; i += 1) {
          const x = Math.sin((i + 1 + seedOffset) * 12.9898 + 1.23) * 43758.5453;
          arr[i] = ((x - Math.floor(x)) - 0.5) * 0.4;
        }
        return arr;
      }

      function cpuConv2dHwc({
        inputHwc,
        width,
        height,
        channels,
        group,
        kw,
        kh,
        padLeft,
        padRight,
        padTop,
        padBottom,
        padValue,
        weights,
        bias,
        activationType,
      }) {
        const outW = width + padLeft + padRight - kw + 1;
        const outH = height + padTop + padBottom - kh + 1;
        const inG = channels / group;
        const outG = channels / group;
        const maxk = kw * kh;
        const outHwc = new Float32Array(outW * outH * channels);

        for (let g = 0; g < group; g += 1) {
          for (let ocLocal = 0; ocLocal < outG; ocLocal += 1) {
            const oc = g * outG + ocLocal;
            const b = bias ? bias[oc] : 0;
            for (let oy = 0; oy < outH; oy += 1) {
              for (let ox = 0; ox < outW; ox += 1) {
                let acc = 0;
                for (let icLocal = 0; icLocal < inG; icLocal += 1) {
                  const ic = g * inG + icLocal;
                  const wBase = (oc * inG + icLocal) * maxk;
                  for (let ky = 0; ky < kh; ky += 1) {
                    const sy = oy - padTop + ky;
                    for (let kx = 0; kx < kw; kx += 1) {
                      const sx = ox - padLeft + kx;
                      let iv = padValue;
                      if (sx >= 0 && sx < width && sy >= 0 && sy < height) {
                        iv = inputHwc[(sy * width + sx) * channels + ic];
                      }
                      acc += weights[wBase + ky * kw + kx] * iv;
                    }
                  }
                }
                let val = acc + b;
                if (activationType === 1 && val < 0) {
                  val = 0;
                }
                outHwc[(oy * outW + ox) * channels + oc] = val;
              }
            }
          }
        }
        return outHwc;
      }

      const backend = new WebGpuBackend();
      await backend.init();
      const gpuErrors = [];
      backend.device.addEventListener('uncapturederror', (e) => {
        gpuErrors.push(e.error ? e.error.message : String(e));
      });

      const requestedKernels = new Set();
      const origGetPipeline = backend.getPipeline.bind(backend);
      backend.getPipeline = (key, ...rest) => {
        requestedKernels.add(key);
        return origGetPipeline(key, ...rest);
      };

      const cases = [
        { name: '7x7 square', width: 32, height: 32, channels: 4, group: 1, kw: 7, kh: 7, padValue: 0, biasTerm: 1, activationType: 0 },
        { name: '13x13 square', width: 32, height: 32, channels: 4, group: 1, kw: 13, kh: 13, padValue: 0, biasTerm: 1, activationType: 0 },
        { name: '17x17 square', width: 32, height: 32, channels: 4, group: 1, kw: 17, kh: 17, padValue: 0, biasTerm: 1, activationType: 0 },
        { name: '19x19 square', width: 32, height: 32, channels: 4, group: 1, kw: 19, kh: 19, padValue: 0, biasTerm: 1, activationType: 0 },
        { name: '7x13 non-square', width: 32, height: 32, channels: 4, group: 1, kw: 7, kh: 13, padValue: 0, biasTerm: 1, activationType: 0 },
        { name: '13x7 non-square', width: 32, height: 32, channels: 4, group: 1, kw: 13, kh: 7, padValue: 0, biasTerm: 1, activationType: 0 },
        { name: 'non-mult4 out_g=3', width: 32, height: 32, channels: 3, group: 1, kw: 9, kh: 9, padValue: 0, biasTerm: 1, activationType: 0 },
        { name: 'non-mult4 out_g=5', width: 32, height: 32, channels: 5, group: 1, kw: 11, kh: 11, padValue: 0, biasTerm: 1, activationType: 0 },
        { name: 'partial tile 23x19 + 7x13 + out_g=5 + pad_value + relu', width: 23, height: 19, channels: 5, group: 1, kw: 7, kh: 13, padValue: 0.25, biasTerm: 1, activationType: 1 },
        { name: 'sub-tile 11x13 + 13x7 + out_g=3 + neg pad_value', width: 11, height: 13, channels: 3, group: 1, kw: 13, kh: 7, padValue: -0.5, biasTerm: 0, activationType: 0 },
        { name: 'grouped out_g=3 + partial tile 19x21', width: 19, height: 21, channels: 6, group: 2, kw: 7, kh: 7, padValue: 0.1, biasTerm: 1, activationType: 0 },
      ];

      const caseReports = [];
      for (let idx = 0; idx < cases.length; idx += 1) {
        const tc = cases[idx];
        const padLeft = Math.floor(tc.kw / 2);
        const padRight = tc.kw - 1 - padLeft;
        const padTop = Math.floor(tc.kh / 2);
        const padBottom = tc.kh - 1 - padTop;
        const inG = tc.channels / tc.group;
        const weightLen = tc.channels * inG * tc.kw * tc.kh;
        const biasLen = tc.biasTerm ? tc.channels : 0;

        const weightsOnly = makeDeterministicArray(weightLen, idx * 1000 + 7);
        const biasOnly = tc.biasTerm ? makeDeterministicArray(biasLen, idx * 1000 + 503) : null;
        const packedWeights = new Float32Array(weightLen + biasLen);
        packedWeights.set(weightsOnly, 0);
        if (biasOnly) packedWeights.set(biasOnly, weightLen);

        const inputHwc = makeDeterministicArray(tc.width * tc.height * tc.channels, idx * 1000 + 911);

        const meta = {
          scale_factor: 1,
          prepadding: 0,
          input_align: 1,
          blob_count: 2,
          input_blob: 0,
          output_blob: 1,
          blob_consumers: [1, 0],
          layers: [
            { bottoms: [], tops: [0], op: { op: 'input' } },
            {
              bottoms: [0],
              tops: [1],
              op: {
                op: 'convolution',
                num_input: tc.channels,
                num_output: tc.channels,
                kernel_w: tc.kw,
                kernel_h: tc.kh,
                stride_w: 1,
                stride_h: 1,
                dilation_w: 1,
                dilation_h: 1,
                pad_left: padLeft,
                pad_right: padRight,
                pad_top: padTop,
                pad_bottom: padBottom,
                pad_value: tc.padValue,
                group: tc.group,
                bias_term: tc.biasTerm,
                activation_type: tc.activationType,
                activation_params: [],
                weight: { offset: 0, len: weightLen },
                ...(tc.biasTerm ? { bias: { offset: weightLen, len: biasLen } } : {}),
              },
            },
          ],
        };

        const bridge = {
          loadModel() {
            return {
              meta,
              getWeightsView() { return packedWeights; },
              dispose() {},
            };
          },
        };

        requestedKernels.clear();
        const model = await backend.prepareModel(
          bridge,
          { name: `conv-large-halo-${idx}`, paramText: '', binBytes: new Uint8Array(0) },
          false,
        );
        const gpuOut = await backend.inferTileGpu(model, inputHwc, tc.width, tc.height, tc.channels);
        const cpuOut = cpuConv2dHwc({
          inputHwc,
          width: tc.width,
          height: tc.height,
          channels: tc.channels,
          group: tc.group,
          kw: tc.kw,
          kh: tc.kh,
          padLeft,
          padRight,
          padTop,
          padBottom,
          padValue: tc.padValue,
          weights: weightsOnly,
          bias: biasOnly,
          activationType: tc.activationType,
        });

        let maxAbsDiff = 0;
        let nanCount = 0;
        for (let i = 0; i < cpuOut.length; i += 1) {
          const gVal = gpuOut[i];
          if (!Number.isFinite(gVal)) {
            nanCount += 1;
            continue;
          }
          const d = Math.abs(gVal - cpuOut[i]);
          if (d > maxAbsDiff) maxAbsDiff = d;
        }

        caseReports.push({
          name: tc.name,
          usedConvLargeHalo: requestedKernels.has('conv_large_halo'),
          outputLenMatch: gpuOut.length === cpuOut.length,
          nanCount,
          maxAbsDiff,
        });

        backend.disposeLoadedModel();
      }

      backend.dispose();
      return {
        caseReports,
        gpuErrors,
        unhandledRejections,
      };
    });

    assert.deepEqual(pageErrors, [], `Unexpected page errors: ${pageErrors.join('; ')}`);
    assert.deepEqual(results.gpuErrors, [], `Unexpected WebGPU errors: ${results.gpuErrors.join('; ')}`);
    assert.deepEqual(results.unhandledRejections, [], `Unexpected rejections: ${results.unhandledRejections.join('; ')}`);

    for (const r of results.caseReports) {
      assert.equal(r.usedConvLargeHalo, true, `${r.name}: expected conv_large_halo dispatch`);
      assert.equal(r.outputLenMatch, true, `${r.name}: output length mismatch`);
      assert.equal(r.nanCount, 0, `${r.name}: found ${r.nanCount} non-finite outputs`);
      assert.ok(r.maxAbsDiff < 1e-4, `${r.name}: maxAbsDiff=${r.maxAbsDiff} exceeded 1e-4`);
      console.log(`PASS  ${r.name} (maxAbsDiff=${r.maxAbsDiff.toExponential(3)})`);
    }

    console.log(`\nAll ${results.caseReports.length} conv_large_halo real-WebGPU parity cases passed.`);
  } finally {
    await browser.close();
    await viteServer.close();
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
