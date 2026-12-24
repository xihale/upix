import { defineConfig } from 'vite';
import { VitePWA } from 'vite-plugin-pwa';
import { upixDevPlugin } from './scripts/vite-upix-plugin.mjs';

// Cross-origin isolation unlocks SharedArrayBuffer & high-res timers while
// 'credentialless' allows cross-origin model downloads without CORP headers.
const isolation = {
  'Cross-Origin-Opener-Policy': 'same-origin',
  'Cross-Origin-Embedder-Policy': 'credentialless',
};

export default defineConfig({
  // Relative base: dist/ serves from any sub-path or a local static server.
  base: './',
  plugins: [
    upixDevPlugin(),
    VitePWA({
      registerType: 'prompt',
      injectRegister: false,
      manifestFilename: 'manifest.webmanifest',
      manifest: {
        name: 'Upix Web',
        short_name: 'Upix',
        description: 'Local image super-resolution in the browser with WebGPU, WASM, and WebNN.',
        display: 'standalone',
        start_url: './',
        scope: './',
        theme_color: '#fafafa',
        background_color: '#fafafa',
        icons: [
          {
            src: './pwa-192x192.png',
            sizes: '192x192',
            type: 'image/png',
            purpose: 'any',
          },
          {
            src: './pwa-512x512.png',
            sizes: '512x512',
            type: 'image/png',
            purpose: 'any',
          },
          {
            src: './pwa-maskable-512x512.png',
            sizes: '512x512',
            type: 'image/png',
            purpose: 'maskable',
          },
          {
            src: './favicon.svg',
            sizes: 'any',
            type: 'image/svg+xml',
            purpose: 'any',
          },
        ],
      },
      workbox: {
        globPatterns: ['**/*.{js,css,html,svg,png,webp,wasm,woff2}'],
        globIgnores: ['**/*.param', '**/*.bin', '**/*.zip', '**/*.onnx'],
        maximumFileSizeToCacheInBytes: 5 * 1024 * 1024,
        cleanupOutdatedCaches: true,
        navigateFallback: 'index.html',
        navigateFallbackDenylist: [
          /^\/api\/local-models\//,
          /^\/api\/upix-models\//,
        ],
        runtimeCaching: [
          {
            urlPattern: ({ url }) => (
              url.pathname.startsWith('/api/local-models/')
              || url.pathname.startsWith('/api/upix-models/')
              || url.hostname === 'huggingface.co'
              || url.hostname.endsWith('.huggingface.co')
              || url.hostname === 'hf-mirror.com'
              || url.hostname.endsWith('.hf-mirror.com')
            ),
            handler: 'NetworkOnly',
          },
        ],
      },
    }),
  ],
  server: { headers: isolation },
  preview: { headers: isolation },
  worker: { format: 'es' },
  build: { target: 'es2022', sourcemap: false },
});
