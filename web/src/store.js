// Minimal observable store. State is replaced immutably, so subscribers can
// compare by reference and re-render only the slice they care about.

import {
  readStoredLocalePref, resolveLocale, setActiveLocale, t, writeStoredLocalePref,
} from './i18n/index.js';
import { normalizePowerPreference } from './runtime/backends/probe.js';

export function createStore(initial) {
  let state = initial;
  const subs = new Set();
  return {
    get: () => state,
    set(patch) {
      const prev = state;
      state = { ...prev, ...(typeof patch === 'function' ? patch(prev) : patch) };
      for (const sub of [...subs]) sub(state, prev);
    },
    /** Calls fn immediately, then whenever one of `keys` changes by reference. */
    subscribe(keys, fn) {
      const sub = (next, prev) => {
        if (keys.some(k => next[k] !== prev[k])) fn(next, prev);
      };
      subs.add(sub);
      fn(state, state);
      return () => subs.delete(sub);
    },
  };
}

const STORAGE_KEY = 'upix.web.settings.v1';
const THEME_KEY = 'upix.web.theme';
const MIRROR_KEY = 'upix.web.mirror';

const COMPARE_MODES = ['split', 'side-by-side', 'lens'];
const FILE_CONFLICT_POLICIES = ['rename', 'overwrite', 'skip'];

const DEFAULT_SETTINGS = {
  modelName: '',
  backend: 'auto',
  gpuPower: 'default',
  webnnDevice: 'gpu',
  outputFormat: 'follow',
  quality: 90,
  jpegSubsampling: '420',
  pngLevel: 'auto',
  webpLossless: false,
  outputSizeMode: 'native', // 'native' | 'scale' | 'custom'
  outputScale: 2,
  outputWidth: 0,
  outputHeight: 0,
  lockAspect: true,
  filenameTemplate: '{stem}_{model}_x{scale}',
  fileConflictPolicy: 'rename', // 'rename' | 'overwrite' | 'skip'
  tileSize: 'auto',
  tileOverlap: 16,
  wasmThreads: 'auto',
  preferFp16: true,
  force: false,
  pixelated: false,
  compareMode: 'split', // 'split' | 'side-by-side' | 'lens'
};

function read(key) {
  try { return localStorage.getItem(key); } catch { return null; }
}
function write(key, value) {
  try { localStorage.setItem(key, value); } catch { /* storage blocked: session-only */ }
}
function remove(key) {
  try { localStorage.removeItem(key); } catch { /* ignore */ }
}

export function applyTheme(theme) {
  const root = document.documentElement;
  const meta = document.querySelector('meta[name="color-scheme"]');
  if (theme === 'light' || theme === 'dark') {
    root.dataset.theme = theme;
    if (meta) meta.setAttribute('content', theme);
  } else {
    delete root.dataset.theme;
    if (meta) meta.setAttribute('content', 'light dark');
  }
}

export function applyLocale(locale) {
  const resolved = setActiveLocale(locale);
  if (typeof document !== 'undefined') {
    document.documentElement.lang = resolved;
    document.title = t('meta.title');
    const desc = document.querySelector('meta[name="description"]');
    if (desc) desc.setAttribute('content', t('meta.description'));
    const skip = document.querySelector('.skip-link');
    if (skip) skip.textContent = t('meta.skipToContent');
  }
  return resolved;
}

function loadPersisted() {
  let settings = { ...DEFAULT_SETTINGS };
  try {
    const saved = JSON.parse(read(STORAGE_KEY) ?? '{}');
    for (const key of Object.keys(DEFAULT_SETTINGS)) {
      if (key in saved && typeof saved[key] === typeof DEFAULT_SETTINGS[key]) settings[key] = saved[key];
    }
    if (typeof saved.gpuPower !== 'string' && typeof saved.webnnPower === 'string') {
      settings.gpuPower = saved.webnnPower;
    }
    settings.gpuPower = normalizePowerPreference(settings.gpuPower);
    if (!COMPARE_MODES.includes(settings.compareMode)) settings.compareMode = DEFAULT_SETTINGS.compareMode;
    if (!FILE_CONFLICT_POLICIES.includes(settings.fileConflictPolicy)) {
      settings.fileConflictPolicy = DEFAULT_SETTINGS.fileConflictPolicy;
    }
  } catch { settings = { ...DEFAULT_SETTINGS }; }
  const savedTheme = read(THEME_KEY);
  const theme = savedTheme === 'light' || savedTheme === 'dark' ? savedTheme : 'system';
  const localePref = readStoredLocalePref();
  const locale = resolveLocale(localePref);
  return {
    theme,
    localePref,
    locale,
    settings,
    mirrorBaseUrl: read(MIRROR_KEY) ?? '',
  };
}

export function persist(state) {
  write(STORAGE_KEY, JSON.stringify(state.settings));
  write(MIRROR_KEY, state.mirrorBaseUrl);
  if (state.theme === 'light' || state.theme === 'dark') write(THEME_KEY, state.theme);
  else remove(THEME_KEY);
  writeStoredLocalePref(state.localePref);
}

export function createInitialState() {
  const persisted = loadPersisted();
  return {
    tab: 'workbench',
    ...persisted,
    caps: null,
    capsLoading: true,
    bootError: '',
    bootErrorDetail: '',
    bootRetrying: false,

    models: [],
    modelsLoading: true,
    remoteError: '',
    remoteErrorKind: '',
    storageUsed: 0,
    downloads: {}, // name -> { loaded, total, phase } | { error }

    queue: [],
    activeId: null,
    running: false,
    progress: null,
    folderExport: null, // { active: true, current, total } | null

    lab: { webnn: {}, bench: null },
  };
}
