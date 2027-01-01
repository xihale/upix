// Image strip: flush horizontal strip docked below the stage whenever ≥1 image.

import { h, reconcile, text } from './dom.js';
import { icon } from './icons.js';
import { confirmButton, progressBar } from './controls.js';
import { pickFolder, pickImages } from './stage.js';
import { t } from '../i18n/index.js';

const STATUS = {
  probing: { key: 'queue.status.probing', kind: 'wait' },
  queued: { key: 'queue.status.queued', kind: 'wait' },
  processing: { key: 'queue.status.processing', kind: 'active' },
  done: { key: 'queue.status.done', kind: 'ok' },
  skipped: { key: 'queue.status.skipped', kind: 'off' },
  failed: { key: 'queue.status.failed', kind: 'error' },
};

export function mountQueue({ host, store, actions }) {
  host.classList.add('queue');
  const list = h('ul', {
    class: 'q-list',
    'aria-label': t('queue.label'),
  });
  const addTile = h('button', {
    type: 'button', class: 'q-add',
    title: t('queue.addImages'), 'aria-label': t('queue.addImages'),
    onclick: () => pickImages(actions),
  }, icon('plus', 16));
  const addFolderTile = h('button', {
    type: 'button', class: 'q-add',
    title: t('queue.addFolder'), 'aria-label': t('queue.addFolder'),
    onclick: () => pickFolder(actions),
  }, icon('folder', 16));
  const clearBtn = confirmButton({
    label: t('queue.clear'), confirmLabel: t('queue.confirmClear'), className: 'btn btn-quiet btn-sm',
    onConfirm: () => actions.clearQueue(),
  });
  const summary = h('span', { class: 'q-summary mono' });
  const navHint = h('kbd', {
    class: 'q-kbd mono',
    hidden: true,
    title: t('queue.navHintTitle'),
    'aria-hidden': 'true',
  }, '[ ]');
  const scrollEl = h('div', { class: 'q-scroll' }, list, addTile, addFolderTile);
  host.append(
    scrollEl,
    h('div', { class: 'q-actions' }, summary, navHint, clearBtn));

  const UNSET = Symbol('unset');
  const cache = new Map();
  const selectButtons = new Set();
  const observedIds = new WeakMap();
  let currentTabTarget = null;
  const thumbObserver = typeof globalThis.IntersectionObserver === 'function'
    ? new globalThis.IntersectionObserver(
      (entries) => {
        const visibleIds = [];
        for (const entry of entries) {
          if (!entry.isIntersecting) continue;
          const id = observedIds.get(entry.target);
          if (id != null) {
            visibleIds.push(id);
            thumbObserver.unobserve(entry.target);
          }
        }
        if (visibleIds.length) actions.requestThumbnails?.(visibleIds);
      },
      { root: scrollEl, rootMargin: '0px 240px 0px 240px', threshold: 0.01 },
    )
    : null;

  function orderedSelectButtons() {
    return store.get().queue.map(item => cache.get(item.id)?.select).filter(Boolean);
  }

  function syncRovingTabIndex(queue, activeId) {
    if (!queue.length) {
      currentTabTarget = null;
      return;
    }
    const activeEl = typeof document !== 'undefined' ? document.activeElement : null;
    const focused = activeEl && selectButtons.has(activeEl) ? activeEl : null;
    const active = activeId != null ? (cache.get(activeId)?.select ?? null) : null;
    const first = cache.get(queue[0].id)?.select ?? null;
    const tabTarget = focused ?? active ?? first;
    if (currentTabTarget !== tabTarget) {
      if (currentTabTarget && selectButtons.has(currentTabTarget)) {
        currentTabTarget.tabIndex = -1;
      }
      if (tabTarget && tabTarget.tabIndex !== 0) {
        tabTarget.tabIndex = 0;
      }
      currentTabTarget = tabTarget;
    } else if (tabTarget && tabTarget.tabIndex !== 0) {
      tabTarget.tabIndex = 0;
    }
  }

  list.addEventListener('keydown', e => {
    const keys = { ArrowRight: 1, ArrowLeft: -1 };
    if (e.key !== 'Home' && e.key !== 'End' && !(e.key in keys)) return;
    const selects = orderedSelectButtons();
    if (!selects.length) return;
    const at = selects.indexOf(document.activeElement);
    if (at < 0) return;
    let next;
    if (e.key === 'Home') next = selects[0];
    else if (e.key === 'End') next = selects[selects.length - 1];
    else next = selects[(at + keys[e.key] + selects.length) % selects.length];
    e.preventDefault();
    if (currentTabTarget && currentTabTarget !== next) currentTabTarget.tabIndex = -1;
    next.tabIndex = 0;
    currentTabTarget = next;
    next.focus();
    next.scrollIntoView?.({ block: 'nearest', inline: 'nearest' });
  });

  function createRow(item) {
    const thumb = h('img', { class: 'q-thumb', alt: '', draggable: false, loading: 'lazy', decoding: 'async' });
    const dot = h('i', { class: 'status-dot' });
    const bar = progressBar(t('common.processingProgress'));
    const retry = h('button', {
      type: 'button', class: 'icon-btn icon-btn-sm q-retry', hidden: true,
      'aria-label': t('queue.retryImageAria', { name: item.name }), title: t('queue.retryImage'),
      onclick: () => actions.retryItem(item.id),
    }, icon('refresh', 13));
    const rm = h('button', {
      type: 'button', class: 'icon-btn icon-btn-sm q-rm',
      'aria-label': t('queue.removeImage'), title: t('queue.removeImage'),
      onclick: () => actions.removeItem(item.id),
    }, icon('x', 13));
    const select = h('button', {
      type: 'button', class: 'q-select', onclick: () => actions.selectItem(item.id),
    }, thumb, dot);
    select.tabIndex = -1;
    selectButtons.add(select);
    const el = h('li', { class: 'q-item' }, select, retry, rm, bar.el);
    if (!item.thumbUrl && !item.thumbFailed) {
      if (thumbObserver) {
        observedIds.set(el, item.id);
        thumbObserver.observe(el);
      } else {
        actions.requestThumbnails?.([item.id]);
      }
    }
    let lastItem = UNSET;
    let lastIsActive = UNSET;
    let lastRunning = UNSET;
    let lastLocale = UNSET;
    return {
      el,
      bar,
      select,
      shouldUpdate(next, state = store.get()) {
        return next !== lastItem
          || (next.id === state.activeId) !== lastIsActive
          || state.running !== lastRunning
          || state.locale !== lastLocale;
      },
      dispose() {
        thumbObserver?.unobserve(el);
        observedIds.delete(el);
        selectButtons.delete(select);
        if (currentTabTarget === select) currentTabTarget = null;
      },
      update(next, state = store.get()) {
        const { activeId, running, locale } = state;
        const isActive = next.id === activeId;
        if (
          next === lastItem
          && isActive === lastIsActive
          && running === lastRunning
          && locale === lastLocale
        ) {
          return;
        }
        lastItem = next;
        lastIsActive = isActive;
        lastRunning = running;
        lastLocale = locale;
        const st = STATUS[next.status] ?? STATUS.queued;
        const stLabel = t(st.key);
        if (next.thumbUrl || next.thumbFailed) thumbObserver?.unobserve(el);
        const thumbSrc = next.thumbUrl || (next.thumbFailed || next.thumbUrl === undefined ? next.url : '');
        if (thumbSrc) {
          if (thumb.dataset.src !== thumbSrc) { thumb.dataset.src = thumbSrc; thumb.src = thumbSrc; }
        } else if (thumb.dataset.src) {
          delete thumb.dataset.src;
          thumb.removeAttribute('src');
        }
        dot.className = `status-dot is-${st.kind}`;
        el.dataset.status = next.status;
        select.setAttribute('aria-pressed', String(isActive));
        select.setAttribute('aria-label', t('queue.itemAria', { name: next.name, status: stLabel }));
        el.classList.toggle('is-active', isActive);
        bar.el.hidden = next.status !== 'processing';
        bar.setLabel(t('common.processingProgress'));
        retry.hidden = next.status !== 'failed' || running;
        retry.title = t('queue.retryImage');
        retry.setAttribute('aria-label', t('queue.retryImageAria', { name: next.name }));
        rm.title = t('queue.removeImage');
        rm.setAttribute('aria-label', t('queue.removeImage'));
        const displayName = next.relativePath || next.name;
        select.title = next.status === 'failed'
          ? t('queue.itemTitleFailed', { status: stLabel, error: next.error })
          : t('queue.itemTitle', { name: displayName, status: stLabel });
      },
    };
  }

  store.subscribe(['locale'], () => {
    list.setAttribute('aria-label', t('queue.label'));
    addTile.title = t('queue.addImages');
    addTile.setAttribute('aria-label', t('queue.addImages'));
    addFolderTile.title = t('queue.addFolder');
    addFolderTile.setAttribute('aria-label', t('queue.addFolder'));
    navHint.title = t('queue.navHintTitle');
    clearBtn.setLabels({ label: t('queue.clear'), confirmLabel: t('queue.confirmClear') });
  });

  let lastActive = null;
  store.subscribe(['queue', 'activeId', 'running', 'locale'], (state) => {
    const { queue, activeId } = state;
    const isEmpty = queue.length === 0;
    if (host.hidden !== isEmpty) host.hidden = isEmpty;
    reconcile(list, queue, i => i.id, createRow, cache, (item, row) => row.shouldUpdate(item, state));
    syncRovingTabIndex(queue, activeId);
    let done = 0;
    for (let i = 0; i < queue.length; i++) {
      if (queue[i].status === 'done') done++;
    }
    text(summary, `${done}/${queue.length}`);
    const hideNavHint = queue.length <= 1;
    if (navHint.hidden !== hideNavHint) navHint.hidden = hideNavHint;
    if (activeId !== lastActive) {
      lastActive = activeId;
      cache.get(activeId)?.el?.scrollIntoView?.({ block: 'nearest', inline: 'nearest' });
    }
  });

  store.subscribe(['progress'], ({ progress }) => {
    if (!progress) return;
    cache.get(progress.itemId)?.bar.set(progress.percentage);
  });
}
