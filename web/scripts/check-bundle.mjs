import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const webDir = path.resolve(__dirname, '..');
const assetsDir = path.join(webDir, 'dist', 'assets');
const pkgPath = path.join(webDir, 'package.json');

const MAX_ENTRY_GZIP_BYTES = 56 * 1024; // 56 KiB ceiling (post-split from 62.25 KiB)

function fail(message) {
  console.error(`[check-bundle] FAIL: ${message}`);
  process.exit(1);
}

// 1. Ensure `motion` is not listed in package.json
const pkg = JSON.parse(fs.readFileSync(pkgPath, 'utf8'));
for (const section of ['dependencies', 'devDependencies', 'optionalDependencies']) {
  if (pkg[section]?.motion) {
    fail(`"motion" must not be listed in package.json ${section}`);
  }
}

// 2. Ensure dist/assets exists and inspect emitted JS chunks
if (!fs.existsSync(assetsDir)) {
  fail(`dist/assets directory not found at ${assetsDir}. Run "npm run build" first.`);
}

const jsFiles = fs.readdirSync(assetsDir).filter(f => f.endsWith('.js'));
const entryFiles = jsFiles.filter(f => /^index-.*\.js$/.test(f));
if (entryFiles.length !== 1) {
  fail(`Expected exactly 1 main entry chunk (index-*.js), found ${entryFiles.length}: ${entryFiles.join(', ')}`);
}

const entryFile = entryFiles[0];
const entryBuf = fs.readFileSync(path.join(assetsDir, entryFile));
const entryGzipBytes = zlib.gzipSync(entryBuf, { level: 9 }).length;
const entryCode = entryBuf.toString('utf8');

if (entryGzipBytes > MAX_ENTRY_GZIP_BYTES) {
  fail(
    `Main entry chunk ${entryFile} is ${(entryGzipBytes / 1024).toFixed(2)} KiB gzip-9 `
    + `(raw ${entryBuf.length} B), exceeding limit of ${(MAX_ENTRY_GZIP_BYTES / 1024).toFixed(0)} KiB`,
  );
}

// 3. Ensure required async split chunks exist
const requiredChunks = [
  { label: 'WebGPU backend', pattern: /^webgpu-.*\.js$/ },
  { label: 'WebNN backend', pattern: /^webnn-.*\.js$/ },
  { label: 'WASM CPU backend', pattern: /^wasm-cpu-.*\.js$/ },
  { label: 'Models tab', pattern: /^models-.*\.js$/ },
  { label: 'Runtime Lab tab', pattern: /^runtimeLab-.*\.js$/ },
  { label: 'en locale', pattern: /^en-.*\.js$/ },
  { label: 'zh-CN locale', pattern: /^zh-CN-.*\.js$/ },
  { label: 'ZIP utilities', pattern: /^zip-utils-.*\.js$/ },
  { label: 'Synthetic benchmark model', pattern: /^synth-model-.*\.js$/ },
  { label: 'Image I/O codecs', pattern: /^image-io-.*\.js$/ },
  { label: 'Lanczos-3 / bicubic resampler', pattern: /^resize-.*\.js$/ },
  { label: 'Encode worker manager', pattern: /^encode-worker-.*\.js$/ },
  { label: 'Model picker dialog', pattern: /^modelPicker-.*\.js$/ },
  { label: 'Folder drop walker', pattern: /^folder-import-.*\.js$/ },
  { label: 'Offline demo plate generator', pattern: /^sample-fallback-.*\.js$/ },
];

for (const req of requiredChunks) {
  if (!jsFiles.some(f => req.pattern.test(f))) {
    fail(`Missing expected async chunk for ${req.label} (${req.pattern}) in dist/assets: ${jsFiles.join(', ')}`);
  }
}

// 4. Ensure entry chunk does not re-bundle backends, locales, deferred modules, or motion
const forbiddenInEntry = [
  { label: 'WebGPU WGSL shaders', marker: '@compute @workgroup_size' },
  { label: 'WebNN graph builder code', marker: 'transposeDeconvWeightsOihwToIohw' },
  { label: 'WASM CPU worker pool', marker: 'cpu.worker' },
  { label: 'zh-CN locale catalog', marker: '拖拽图片到此开始放大' },
  { label: 'en locale catalog', marker: 'Drop images here to upscale' },
  { label: 'Image I/O codecs', marker: 'VP8X' },
  { label: 'Lanczos-3 resampler', marker: 'Math.sin(' },
  { label: 'Encode worker manager', marker: 'encode.worker' },
  { label: 'Model picker dialog', marker: 'picker-list' },
  { label: 'Folder drop walker', marker: 'readEntries' },
  { label: 'Offline demo plate generator', marker: 'GEIST TEST PLATE' },
];

for (const { label, marker } of forbiddenInEntry) {
  if (entryCode.includes(marker)) {
    fail(`Main entry chunk ${entryFile} unexpectedly contains ${label} (marker: ${JSON.stringify(marker)})`);
  }
}

// 5. Ensure no asset in dist/assets contains motion-dom / motion-utils / framer-motion
const forbiddenAnywhere = ['motion-dom', 'motion-utils', 'framer-motion'];
for (const file of jsFiles) {
  const text = fs.readFileSync(path.join(assetsDir, file), 'utf8');
  for (const marker of forbiddenAnywhere) {
    if (text.includes(marker)) {
      fail(`Asset ${file} unexpectedly contains ${JSON.stringify(marker)}`);
    }
  }
}

console.log(
  `[check-bundle] PASS: ${entryFile} raw=${entryBuf.length} B, `
  + `gzip-9=${entryGzipBytes} B (${(entryGzipBytes / 1024).toFixed(2)} KiB), `
  + `total JS chunks=${jsFiles.length}`,
);
