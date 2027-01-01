// Workbench: stage + filmstrip on the left, inspector on the right.

import { h } from './dom.js';
import { mountStage } from './stage.js';
import { mountQueue } from './queue.js';
import { mountInspector } from './inspector.js';
import { t } from '../i18n/index.js';

export function mountWorkbench({ root, store, actions }) {
  const stageHost = h('div');
  const queueHost = h('div', { hidden: true });
  const inspectorHost = h('aside', { 'aria-label': t('inspector.asideLabel') });
  root.classList.add('workbench');
  root.append(h('div', { class: 'stage-col' }, stageHost, queueHost), inspectorHost);

  store.subscribe(['locale'], () => {
    inspectorHost.setAttribute('aria-label', t('inspector.asideLabel'));
  });

  mountStage({ host: stageHost, dropTarget: root, store, actions });
  mountQueue({ host: queueHost, store, actions });
  mountInspector({ host: inspectorHost, store, actions });

  // Paste images straight onto the workbench from anywhere on the page.
  window.addEventListener('paste', event => {
    const { tab, bootError } = store.get();
    if (tab !== 'workbench' || bootError) return;
    if (event.target.closest?.('input, textarea, select, [contenteditable]')) return;
    const files = [...(event.clipboardData?.files ?? [])];
    if (!files.length) return;
    event.preventDefault();
    actions.addFiles(files);
  });

  // Copy active upscaled output via Ctrl/⌘ + C when not editing or selecting text.
  window.addEventListener('keydown', event => {
    if (!(event.ctrlKey || event.metaKey) || event.altKey || event.shiftKey) return;
    if (event.key.toLowerCase() !== 'c') return;
    const s = store.get();
    if (s.tab !== 'workbench' || s.running) return;
    if (event.target?.closest?.('input, textarea, select, [contenteditable]')) return;
    const sel = window.getSelection?.();
    if (sel && !sel.isCollapsed && sel.toString().length > 0) return;
    const active = s.queue.find(i => i.id === s.activeId);
    if (!active || active.status !== 'done' || !(active.result?.blob || active.result?.hasBlob) || active.result?.skipped) return;
    event.preventDefault();
    actions.copyItem(active.id);
  });
}
