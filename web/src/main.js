import './styles/index.css';
import { createUpixRuntime } from './runtime/index.js';
import { applyLocale, applyTheme, createInitialState, createStore, persist } from './store.js';
import { loadLocale, resolveLocale, t } from './i18n/index.js';
import { initPwa } from './pwa.js';
import { createActions } from './actions.js';
import { h } from './ui/dom.js';
import { createToaster } from './ui/controls.js';
import { mountShell, VIEWS } from './ui/shell.js';
import { mountWorkbench } from './ui/workbench.js';

const LAZY_TAB_LOADERS = {
  models: () => import('./ui/models.js').then(mod => mod.mountModels),
  runtime: () => import('./ui/runtimeLab.js').then(mod => mod.mountRuntimeLab),
};

async function boot() {
  const store = createStore(createInitialState());
  applyTheme(store.get().theme);
  await loadLocale(store.get().locale);
  applyLocale(store.get().locale);

  const initialTab = location.hash.slice(1);
  if (VIEWS.includes(initialTab)) {
    store.set({ tab: initialTab });
  }

  // Update active i18n locale, <html lang>, and <title> BEFORE mounted views react.
  store.subscribe(['locale'], ({ locale }) => {
    applyLocale(locale);
  });

  const runtime = createUpixRuntime();

  const root = document.getElementById('app');
  const toastHost = h('div');
  const toast = createToaster(toastHost);
  const actions = createActions({ runtime, store, toast });
  const shell = mountShell({ root, store, actions, toastHost });

  const mountedTabs = new Set(['workbench']);
  const loadingTabs = new Map();
  mountWorkbench({ root: shell.views.workbench, store, actions });

  function ensureTabMounted(tab) {
    if (mountedTabs.has(tab) || !LAZY_TAB_LOADERS[tab]) return Promise.resolve();
    let pending = loadingTabs.get(tab);
    if (!pending) {
      pending = LAZY_TAB_LOADERS[tab]()
        .then(mount => {
          if (!mountedTabs.has(tab)) {
            mountedTabs.add(tab);
            mount({ root: shell.views[tab], store, actions });
          }
        })
        .finally(() => {
          loadingTabs.delete(tab);
        });
      loadingTabs.set(tab, pending);
    }
    return pending;
  }

  store.subscribe(['tab'], ({ tab }) => {
    ensureTabMounted(tab);
  });

  store.subscribe(['settings', 'mirrorBaseUrl', 'theme', 'localePref'], state => {
    applyTheme(state.theme);
    persist(state);
  });

  let lastAppliedLocale = store.get().locale;
  store.subscribe(['locale'], ({ locale, capsLoading, modelsLoading }) => {
    if (locale !== lastAppliedLocale) {
      lastAppliedLocale = locale;
      // Re-probe capabilities and re-read model list so backend/runtime messages reflect the new locale.
      if (!capsLoading) actions.refreshCaps({ silent: true });
      if (!modelsLoading) actions.refreshModels({ remote: false });
    }
  });

  window.addEventListener('languagechange', async () => {
    const state = store.get();
    if (state.localePref !== 'auto') return;
    const nextLocale = resolveLocale('auto');
    if (nextLocale === state.locale) return;
    await loadLocale(nextLocale);
    if (store.get().localePref === 'auto' && resolveLocale('auto') === nextLocale) {
      store.set({ locale: nextLocale });
    }
  });

  // A file dropped outside a drop target must never navigate away from the app.
  for (const type of ['dragover', 'drop']) window.addEventListener(type, e => e.preventDefault());

  document.addEventListener('visibilitychange', () => {
    actions.handleVisibilityChange(document.hidden);
  });
  window.addEventListener('pagehide', () => actions.dispose());
  initPwa({ toast, t });
  actions.init();
}

boot();
