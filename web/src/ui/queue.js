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
    class: 'q-list', role: 'listbox',
    'aria-label': t('queue.label'), 'aria-orientation': 'horizontal',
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
  host.append(
    h('div', { class: 'q-scroll' }, list, addTile, addFolderTile),
    h('div', { class: 'q-actions' }, summary, navHint, clearBtn));

  const cache = new Map();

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
      type: 'button', class: 'q-select', role: 'option', onclick: () => actions.selectItem(item.id),
    }, thumb, dot);
    const el = h('li', { class: 'q-item' }, select, retry, rm, bar.el);
    return {
      el,
      bar,
      update(next) {
        const { activeId, running } = store.get();
        const st = STATUS[next.status] ?? STATUS.queued;
        const stLabel = t(st.key);
        const thumbSrc = next.thumbUrl || (next.thumbFailed || next.thumbUrl === undefined ? next.url : '');
        if (thumbSrc) {
          if (thumb.dataset.src !== thumbSrc) { thumb.dataset.src = thumbSrc; thumb.src = thumbSrc; }
        } else if (thumb.dataset.src) {
          delete thumb.dataset.src;
          thumb.removeAttribute('src');
        }
        dot.className = `status-dot is-${st.kind}`;
        el.dataset.status = next.status;
        select.setAttribute('aria-selected', String(next.id === activeId));
        select.setAttribute('aria-label', t('queue.itemAria', { name: next.name, status: stLabel }));
        el.classList.toggle('is-active', next.id === activeId);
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
  store.subscribe(['queue', 'activeId', 'running', 'locale'], ({ queue, activeId }) => {
    host.hidden = queue.length === 0;
    reconcile(list, queue, i => i.id, createRow, cache);
    const done = queue.filter(i => i.status === 'done').length;
    text(summary, `${done}/${queue.length}`);
    navHint.hidden = queue.length <= 1;
    if (activeId !== lastActive) {
      lastActive = activeId;
      list.querySelector('.is-active')?.scrollIntoView({ block: 'nearest', inline: 'nearest' });
    }
  });

  store.subscribe(['progress'], ({ progress }) => {
    if (!progress) return;
    cache.get(progress.itemId)?.bar.set(progress.percentage);
  });
}
