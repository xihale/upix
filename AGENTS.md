# Upix Agent Guidelines

See [CODEMAP.md](CODEMAP.md) for the repository architecture index and [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for full environment setup details.

## Web & Zig WASM Verification Commands

Run the same checks enforced by `.github/workflows/ci-web.yml` and `.github/workflows/release-web.yml` (requires Node.js 22+ and Zig `0.17.0`):

```bash
# Web lint and Node unit tests (web/)
cd web
npm ci
npm run lint
npm test

# Zig WASM unit and parity tests (wasm/)
cd ../wasm
zig build test

# WASM compilation, Vite production build, and bundle budget check (web/)
cd ../web
npm run build:wasm
npm run build
npm run check:bundle
```

## Native & Android Verification Commands

```bash
# Native C++ unit tests
xmake tests

# Android JVM unit tests (without NDK build)
cd apps && ./gradlew testDebugUnitTest -x xmakeNative --no-daemon
```
