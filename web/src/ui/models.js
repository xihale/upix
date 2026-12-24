// Models view: clean Geist tabular catalog with tucked maintenance popover,
// restrained background download progress, and inline download/delete actions.

import { h, reconcile, text } from './dom.js';
import { icon } from './icons.js';
import {
  downloadProgress, formatBytes, groupModelsByFamily, matchesModelQuery, matchesSceneFilter,
} from './format.js';
import { getModelHint, isCuratedPick } from './modelCatalogMeta.js';
import { confirmButton, scaleBadge, sceneBadges, segmented } from './controls.js';
import { closeTopLayer } from './motion.js';
import { resolveWebModelSource } from '../runtime/model-store.js';
import { getLocale, t } from '../i18n/index.js';

function getFilters() {
  return [
    { value: 'all', label: t('models.filterAll') },
    { value: 'rec', label: t('models.filterRec') },
    { value: 'anime', label: t('scenes.anime') },
    { value: 'photo', label: t('scenes.photo') },
    { value: 'general', label: t('scenes.general') },
    { value: 'restore', label: t('scenes.restore') },
  ];
}

function getSourceOptions() {
  return [
    { value: 'hf-mirror', label: 'HF-Mirror' },
    { value: 'hf', label: 'Hugging Face' },
    {
      value: 'github',
      label: 'GitHub',
      disabled: true,
      title: t('models.githubLockedTitle'),
    },
  ];
}

function sourceShortLabel(sourceId) {
  return resolveWebModelSource(sourceId) === 'hf' ? 'Hugging Face' : 'HF-Mirror';
}

export function mountModels({ root, store, actions }) {
  root.classList.add('page', 'page-models');
  let filter = 'all';
  let query = '';

  // ── Header & tucked utility menu ─────────────────────────────────────────
  const pageTitle = h('h1', {}, t('models.title'));
  const cacheSummary = h('p', { class: 'page-sub mono' });
  const importInput = h('input', {
    type: 'file', multiple: true, accept: '.param,.bin,.zip', class: 'sr-only', tabindex: '-1',
    onchange: () => { if (importInput.files?.length) actions.importModels(importInput.files); importInput.value = ''; },
  });
  const importBtn = h('button', {
    type: 'button', class: 'btn btn-secondary btn-sm', onclick: () => importInput.click(),
  }, icon('plus', 14), h('span', {}, t('models.importBtn')));

  const moreSourceText = h('span', { class: 'lib-source-tag mono' });
  const moreBtn = h('button', {
    type: 'button',
    class: 'btn btn-quiet btn-sm lib-more-btn',
    'aria-haspopup': 'true',
    'aria-expanded': 'false',
    title: t('models.moreActions'),
  }, icon('sliders', 14), moreSourceText, icon('chevron-down', 13));

  const sourceLabel = h('span', { class: 'field-label' }, t('models.sourceLabel'));
  const sourceSeg = segmented({
    label: t('models.downloadSourceLabel'),
    size: 'sm',
    fill: true,
    value: resolveWebModelSource(store.get().mirrorBaseUrl),
    options: getSourceOptions(),
    onChange: (v) => {
      actions.setMirror(v);
      actions.refreshModels({ remote: true });
    },
  });
  const refreshBtn = h('button', {
    type: 'button', class: 'btn btn-secondary btn-sm btn-block',
    onclick: () => { closeMenu(); actions.refreshModels({ remote: true }); },
  }, icon('refresh', 14), h('span', {}, t('models.refreshCatalog')));
  const clearBtn = confirmButton({
    label: t('models.clearCache'),
    confirmLabel: t('models.confirmClear'),
    className: 'btn btn-danger-quiet btn-sm btn-block',
    iconName: null,
    onConfirm: () => { closeMenu(); actions.clearCache(); },
  });

  const libMenu = h('div', {
    class: 'lib-menu',
    popover: 'manual',
    role: 'region',
    'aria-label': t('models.moreActions'),
  },
  h('div', { class: 'lib-menu-sec' }, sourceLabel, sourceSeg.el),
  h('div', { class: 'lib-menu-actions' }, refreshBtn, clearBtn));

  const detachMenuListeners = () => {
    document.removeEventListener('pointerdown', onOutsideMenuPointer, true);
    document.removeEventListener('keydown', onMenuEscape, true);
    window.removeEventListener('resize', closeMenu);
    window.removeEventListener('scroll', closeMenu, true);
  };
  function closeMenu(restoreFocus = false) {
    if (!libMenu.matches(':popover-open')) return;
    detachMenuListeners();
    moreBtn.setAttribute('aria-expanded', 'false');
    if (restoreFocus) moreBtn.focus();
    closeTopLayer(libMenu, () => {
      if (libMenu.matches(':popover-open')) {
        try { libMenu.hidePopover(); } catch { /* ignore */ }
      }
    });
  }
  const onOutsideMenuPointer = (e) => {
    if (!moreBtn.contains(e.target) && !libMenu.contains(e.target)) closeMenu(false);
  };
  const onMenuEscape = (e) => {
    if (e.key === 'Escape') { e.preventDefault(); closeMenu(true); }
  };
  moreBtn.addEventListener('click', () => {
    if (libMenu.matches(':popover-open') && !libMenu.hasAttribute('data-closing')) {
      closeMenu(false);
      return;
    }
    libMenu.removeAttribute('data-closing');
    const r = moreBtn.getBoundingClientRect();
    libMenu.style.top = `${r.bottom + 6}px`;
    libMenu.style.right = `${Math.max(12, window.innerWidth - r.right)}px`;
    libMenu.style.left = 'auto';
    try { libMenu.showPopover(); } catch { /* ignore */ }
    moreBtn.setAttribute('aria-expanded', 'true');
    document.addEventListener('pointerdown', onOutsideMenuPointer, true);
    document.addEventListener('keydown', onMenuEscape, true);
    window.addEventListener('resize', closeMenu);
    window.addEventListener('scroll', closeMenu, true);
  });

  // ── Filters + Search on one shared rule ──────────────────────────────────
  const filterSeg = segmented({
    label: t('models.sceneFilter'), kind: 'tabs', value: filter, options: getFilters(), className: 'filter-tabs',
    onChange: v => { filter = v; render(); },
  });
  const search = h('input', {
    type: 'search', class: 'search-line', placeholder: t('models.searchPlaceholder'), 'aria-label': t('models.searchLabel'),
    oninput: () => { query = search.value.trim().toLowerCase(); render(); },
  });
  const toolbar = h('div', { class: 'models-toolbar' },
    h('div', { class: 'filter-scroll' }, filterSeg.el),
    h('div', { class: 'search-wrap' }, icon('search', 14), search));

  const remoteNote = h('p', { class: 'inline-note', role: 'status', hidden: true });
  const list = h('div', { class: 'model-list' });
  const empty = h('p', { class: 'empty-row muted', hidden: true }, t('models.empty'));
  const veilText = h('span', {}, t('models.dropToImport'));
  const veil = h('div', { class: 'drop-veil', 'aria-hidden': 'true' }, veilText);

  root.append(
    h('header', { class: 'page-head' },
      h('div', { class: 'page-head-row' },
        h('div', { class: 'page-titles' }, pageTitle, cacheSummary),
        h('div', { class: 'page-actions' }, importBtn, moreBtn)),
      importInput),
    libMenu,
    toolbar,
    remoteNote,
    list,
    empty,
    veil);

  // ── Clean tabular rows (one row per model) ───────────────────────────────
  const cache = new Map();

  function createItem(node) {
    if (node.kind === 'group') {
      const title = h('span', { class: 'group-title' });
      const count = h('span', { class: 'group-count mono' });
      return {
        el: h('h2', { class: 'group-head' }, title, count),
        update(n) { text(title, n.family); text(count, `${n.count}`); },
      };
    }

    let model = null;
    const name = h('span', { class: 'row-name mono' });
    const extraTags = h('span', { class: 'row-tags' });
    const source = h('span', { class: 'tag-meta' });
    const pickPill = h('span', { class: 'pick-pill' }, t('models.pickBadge'));
    const desc = h('span', { class: 'row-desc' });
    const select = h('button', {
      type: 'button', class: 'row-select',
      onclick: () => model && actions.selectModel(model.name),
    },
    h('div', { class: 'row-main' },
      h('span', { class: 'row-head' }, name, extraTags),
      desc));

    const specCol = h('div', { class: 'row-spec' });
    const size = h('span', { class: 'row-size mono' });

    const pctEl = h('span', { class: 'row-progress mono', hidden: true });
    const cancelBtn = h('button', {
      type: 'button', class: 'icon-btn icon-btn-sm', title: t('common.cancel'), hidden: true,
      onclick: () => model && actions.cancelDownload(model.name),
    }, icon('x', 14));
    const errEl = h('span', { class: 'row-error', hidden: true }, t('models.failed'));
    const downloadBtn = h('button', {
      type: 'button', class: 'icon-btn icon-btn-accent', hidden: true,
      onclick: () => model && actions.downloadModel(model.name),
    }, icon('download', 14));
    const action = h('div', { class: 'row-action' }, pctEl, cancelBtn, errEl, downloadBtn);
    let deleteBtn = null;
    const el = h('div', { class: 'model-row' }, select, specCol, size, action);

    let lastSig = '';
    return {
      el,
      update(n) {
        model = n.model;
        const s = store.get();
        const dlState = downloadProgress(s.downloads[model.name]);
        const current = s.settings.modelName === model.name;
        const pick = isCuratedPick(model);

        el.classList.toggle('is-downloading', dlState.busy);
        if (dlState.busy) {
          const p = Math.max(0, Math.min(1, (dlState.pct ?? 0) / 100));
          el.style.setProperty('--dl-p', String(p));
          el.setAttribute('aria-busy', 'true');
          text(pctEl, dlState.label);
        } else {
          el.style.removeProperty('--dl-p');
          el.removeAttribute('aria-busy');
        }

        const sig = [
          getLocale(),
          model.name,
          model.installed,
          model.source,
          model.scale,
          pick,
          current,
          dlState.busy,
          dlState.error,
        ].join('|');
        if (sig === lastSig) return;
        lastSig = sig;

        text(name, model.shortName || model.name);
        const hint = getModelHint(model);
        text(desc, hint);
        select.title = `${model.name} — ${hint}`;
        select.setAttribute('aria-pressed', String(current));
        select.setAttribute('aria-label', t('models.selectModelAria', { name: model.name }));

        text(pickPill, t('models.pickBadge'));
        extraTags.replaceChildren(
          ...(pick ? [pickPill] : []),
          ...(model.installed && model.source === 'imported' ? [(text(source, t('models.importedBadge')), source)] : []));

        specCol.replaceChildren(scaleBadge(model.scale), ...sceneBadges(model.scene));
        text(size, model.sizeBytes ? formatBytes(model.sizeBytes) : '—');
        el.classList.toggle('is-current', current);
        el.classList.toggle('is-remote', !model.installed);

        pctEl.hidden = !dlState.busy;
        cancelBtn.hidden = !dlState.busy;
        cancelBtn.title = t('common.cancel');
        cancelBtn.setAttribute('aria-label', t('models.cancelDownloadAria', { name: model.name }));

        if (model.installed && !dlState.busy) {
          const deleteTitle = current ? t('models.deleteCurrentTip') : t('models.deleteModelAria', { name: model.name });
          if (!deleteBtn) {
            deleteBtn = confirmButton({
              label: t('models.deleteModelAria', { name: model.name }),
              title: deleteTitle,
              confirmLabel: t('common.delete'),
              iconName: 'trash',
              className: 'icon-btn icon-btn-danger',
              onConfirm: () => model && actions.deleteModel(model.name),
            });
            action.append(deleteBtn);
          } else {
            deleteBtn.setLabels({
              label: t('models.deleteModelAria', { name: model.name }),
              title: deleteTitle,
              confirmLabel: t('common.delete'),
            });
          }
          if (current) deleteBtn.disarm?.();
          deleteBtn.disabled = current;
          deleteBtn.hidden = false;
        } else if (deleteBtn) {
          deleteBtn.disarm?.();
          deleteBtn.hidden = true;
        }

        errEl.hidden = dlState.busy || model.installed || !dlState.error;
        text(errEl, t('models.failed'));
        if (dlState.error) errEl.title = dlState.error;

        downloadBtn.hidden = dlState.busy || model.installed;
        downloadBtn.title = dlState.error ? t('common.retry') : t('common.download');
        downloadBtn.setAttribute('aria-label', dlState.error
          ? t('models.retryDownloadAria', { name: model.name })
          : t('models.downloadAria', { name: model.name }));
      },
    };
  }

  function render() {
    const { models, bootError } = store.get();
    const match = m => {
      if (filter === 'rec' && !isCuratedPick(m)) return false;
      if (['anime', 'photo', 'general', 'restore'].includes(filter) && !matchesSceneFilter(m.scene, filter)) return false;
      return matchesModelQuery(m, query);
    };
    const nodes = groupModelsByFamily(models.filter(match));
    empty.hidden = nodes.length > 0;
    text(empty, bootError && models.length === 0 ? t('models.runtimeUnavailable') : t('models.empty'));
    reconcile(list, nodes, n => n.key, createItem, cache);
  }

  function paintStorage() {
    const s = store.get();
    const cachedCount = s.models.filter(m => m.installed).length;
    const totalCount = s.models.length;
    const sizeText = s.storageUsed > 0 ? ` · ${formatBytes(s.storageUsed)}` : '';
    text(cacheSummary, `${t('models.cachedSummary', { installed: cachedCount, total: totalCount })}${sizeText}`);
    text(moreSourceText, sourceShortLabel(s.mirrorBaseUrl));
    clearBtn.disabled = s.models.filter(m => m.cachedInIdb).length === 0;
  }

  store.subscribe(['locale'], () => {
    text(pageTitle, t('models.title'));
    text(importBtn.lastChild, t('models.importBtn'));
    moreBtn.title = t('models.moreActions');
    libMenu.setAttribute('aria-label', t('models.moreActions'));
    text(sourceLabel, t('models.sourceLabel'));
    sourceSeg.setLabel(t('models.downloadSourceLabel'));
    sourceSeg.setOptions(getSourceOptions());
    text(refreshBtn.lastChild, t('models.refreshCatalog'));
    clearBtn.setLabels({ label: t('models.clearCache'), confirmLabel: t('models.confirmClear') });
    filterSeg.setLabel(t('models.sceneFilter'));
    filterSeg.setOptions(getFilters());
    search.placeholder = t('models.searchPlaceholder');
    search.setAttribute('aria-label', t('models.searchLabel'));
    text(empty, t('models.empty'));
    text(veilText, t('models.dropToImport'));
    if (store.get().tab === 'models') {
      paintStorage();
      render();
    }
  });

  store.subscribe(['models', 'downloads', 'settings', 'storageUsed', 'bootError', 'tab'], (s) => {
    if (s.tab !== 'models') return;
    paintStorage();
    render();
  });
  store.subscribe(['remoteError', 'remoteErrorKind', 'mirrorBaseUrl', 'models', 'bootError', 'locale'], ({ remoteError, remoteErrorKind, mirrorBaseUrl, models, bootError }) => {
    sourceSeg.set(resolveWebModelSource(mirrorBaseUrl));
    text(moreSourceText, sourceShortLabel(mirrorBaseUrl));
    if (!bootError && models.length > 0 && remoteError && remoteErrorKind !== 'hf') {
      remoteNote.hidden = false;
      text(remoteNote, t('models.remoteErrorLocalOnly', { error: remoteError }));
    } else {
      remoteNote.hidden = true;
    }
  });

  root.addEventListener('dragover', e => {
    if ([...(e.dataTransfer?.items ?? [])].some(i => i.kind === 'file')) {
      e.preventDefault(); root.dataset.drag = 'true';
    }
  });
  root.addEventListener('dragleave', e => { if (!root.contains(e.relatedTarget)) delete root.dataset.drag; });
  root.addEventListener('drop', e => {
    e.preventDefault(); delete root.dataset.drag;
    const files = [...(e.dataTransfer?.files ?? [])];
    if (files.length) actions.importModels(files);
  });

  if (store.get().tab === 'models') {
    paintStorage();
    render();
  }
}
