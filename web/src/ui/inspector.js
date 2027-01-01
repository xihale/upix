// Inspector: flush Swiss parameter sections (model, compute backend, output,
// collapsible advanced controls) and the docked primary action bar.

import { h, text } from './dom.js';
import { icon } from './icons.js';
import {
  getOutputFormats, hasAnyBackend, inferInputFormat, isFollowOutputFormat, normalizeOutputFormat,
} from './format.js';
import {
  accordion, pickBadge, progressBar, rangeRow, scaleBadge, sceneBadges, section, segmented, selectControl, stackField, switchRow,
} from './controls.js';
import { getModelHint, isCuratedPick } from './modelCatalogMeta.js';
import { resolveWebModelSource } from '../runtime/model-store.js';
import { t } from '../i18n/index.js';
import { DEFAULT_FILENAME_TEMPLATE, formatOutputFilename } from '../runtime/filename.js';
import {
  canCopyImageToClipboard, canSaveToFolder, findOutputSizingError, formatOutputSizingError,
  shouldShowFileConflicts,
} from '../actions.js';
import {
  MAX_WEB_EDGE, RESIZE_ERROR_CODES, resolveOutputDimensions,
} from '../runtime/resize-dimensions.js';

export const FILENAME_TEMPLATE_TOKENS = ['{stem}', '{model}', '{scale}', '{w}', '{h}'];

export function insertTemplateToken(currentValue, token, selectionStart = null, selectionEnd = null) {
  const value = String(currentValue ?? '');
  const len = value.length;
  const start = typeof selectionStart === 'number' && Number.isFinite(selectionStart)
    ? Math.max(0, Math.min(len, selectionStart))
    : len;
  const end = typeof selectionEnd === 'number' && Number.isFinite(selectionEnd)
    ? Math.max(start, Math.min(len, selectionEnd))
    : start;
  const nextValue = `${value.slice(0, start)}${token}${value.slice(end)}`;
  return { value: nextValue, caret: start + token.length };
}

export function shouldShowAvifFallbackNotice(outputFormat, activeItem) {
  return isFollowOutputFormat(outputFormat) && inferInputFormat(activeItem) === 'avif';
}

export function getCopyShortcutText(nav) {
  const target = arguments.length > 0 ? nav : (typeof navigator !== 'undefined' ? navigator : undefined);
  const isMac = Boolean(target && /Mac|iPhone|iPad|iPod/i.test(target.userAgentData?.platform || target.userAgent || ''));
  return isMac ? '⌘C' : 'Ctrl+C';
}

export function shouldShowPreferFp16(caps, settings = {}) {
  const backend = settings?.backend;
  const webgpuFp16 = Boolean(caps?.webgpu?.features?.fp16);
  const webnnFp16 = Boolean(caps?.webnn?.features?.fp16);
  if (backend === 'webgpu') {
    return webgpuFp16;
  }
  if (backend === 'webnn') {
    const dev = settings?.webnnDevice;
    const perDev = caps?.webnn?.features?.webnnDeviceFp16;
    if (dev && perDev && typeof perDev[dev] === 'boolean') {
      return perDev[dev];
    }
    return webnnFp16;
  }
  if (backend === 'auto') {
    if (caps?.webgpu?.available) return webgpuFp16;
    if (caps?.webnn?.available) return webnnFp16;
  }
  return false;
}

export function mountInspector({ host, store, actions }) {
  host.classList.add('inspector');
  let picker = null;
  let pickerPromise = null;
  let pendingPickerAnchor = null;
  let pickerOpening = false;
  const openModelPicker = (anchor) => {
    if (picker) {
      picker.open(anchor);
      return;
    }
    pendingPickerAnchor = anchor;
    if (pickerOpening) return;
    pickerOpening = true;
    if (!pickerPromise) {
      pickerPromise = import('./modelPicker.js')
        .then(({ mountModelPicker }) => {
          picker = mountModelPicker({ store, actions });
          return picker;
        })
        .catch((err) => {
          pickerPromise = null;
          throw err;
        });
    }
    pickerPromise
      .then((instance) => {
        const targetAnchor = pendingPickerAnchor;
        pendingPickerAnchor = null;
        pickerOpening = false;
        instance.open(targetAnchor);
      })
      .catch(() => {
        pendingPickerAnchor = null;
        pickerOpening = false;
      });
  };
  const set = actions.setSettings;

  // ── 1. Model ─────────────────────────────────────────────────────────────
  const modelState = h('span', { class: 'sec-meta mono' });
  const modelCancelBtn = h('button', {
    type: 'button',
    class: 'icon-btn icon-btn-sm icon-btn-danger model-cancel-btn',
    title: t('common.cancel'),
    hidden: true,
    onclick: () => {
      const m = modelOf(store.get());
      if (m) actions.cancelDownload(m.name);
    },
  }, icon('x', 14));
  const modelHeadEnd = h('span', { class: 'sec-end' }, modelState, modelCancelBtn);

  const modelName = h('span', { class: 'model-name mono truncate' });
  const modelDesc = h('span', { class: 'model-desc', hidden: true });
  const modelTags = h('span', { class: 'model-tags' });
  const modelTrigger = h('button', {
    type: 'button', class: 'model-trigger', 'aria-haspopup': 'dialog',
    title: t('inspector.selectModelTitle'),
    onclick: () => openModelPicker(modelTrigger),
  },
  h('span', { class: 'model-main' }, modelName, modelDesc, modelTags),
  icon('chevron-down', 14, 'model-chevron'));
  const modelBar = progressBar(t('common.downloadProgress'));

  const modelErrText = h('span', { class: 'model-recovery-msg' });
  const modelRetryBtn = h('button', {
    type: 'button',
    class: 'btn btn-primary btn-xs model-recovery-retry',
    onclick: () => {
      const m = modelOf(store.get());
      if (m) actions.downloadModel(m.name);
    },
  }, t('common.retry'));
  const modelSwitchSourceBtn = h('button', {
    type: 'button',
    class: 'btn btn-secondary btn-xs model-recovery-source',
    onclick: () => {
      const s = store.get();
      const m = modelOf(s);
      if (!m) return;
      const nextSource = resolveWebModelSource(s.mirrorBaseUrl) === 'hf-mirror' ? 'hf' : 'hf-mirror';
      actions.setMirror(nextSource);
      actions.downloadModel(m.name);
    },
  });
  const modelDismissBtn = h('button', {
    type: 'button',
    class: 'btn btn-quiet btn-xs model-recovery-dismiss',
    onclick: () => {
      const m = modelOf(store.get());
      if (m) actions.dismissDownloadError(m.name);
    },
  }, t('common.dismiss'));
  const modelRecovery = h('div', {
    class: 'model-recovery',
    role: 'alert',
    hidden: true,
  },
  h('div', { class: 'model-recovery-head' },
    icon('alert', 14, 'model-recovery-icon'),
    modelErrText),
  h('div', { class: 'model-recovery-actions' },
    modelRetryBtn,
    modelSwitchSourceBtn,
    modelDismissBtn));

  // ── 2. Output ────────────────────────────────────────────────────────────
  // Backend switching lives in the topbar capsule sheet; the workbench keeps
  // only per-run parameters.
  const format = segmented({
    label: t('inspector.outputFormat'), fill: true, size: 'md', value: store.get().settings.outputFormat,
    options: getOutputFormats(),
    onChange: v => set({ outputFormat: v }),
  });
  const avifNoticeText = h('span', {}, t('inspector.avifFallbackNotice'));
  const avifNotice = h('div', {
    class: 'format-notice',
    role: 'note',
    'aria-live': 'polite',
    hidden: true,
  }, icon('info', 14, 'format-notice-icon'), avifNoticeText);
  const formatGroup = h('div', { class: 'field-stack format-group' }, format.el, avifNotice);

  // Output sizing controls: Native / Scale / Custom + live target resolution readout.
  const sizeReadout = h('span', { class: 'field-meta mono', hidden: true });
  const sizeModeSeg = segmented({
    label: t('inspector.outputSize'),
    fill: true,
    size: 'sm',
    value: store.get().settings.outputSizeMode,
    options: [
      { value: 'native', label: t('inspector.sizeNative') },
      { value: 'scale', label: t('inspector.sizeScale') },
      { value: 'custom', label: t('inspector.sizeCustom') },
    ],
    onChange: v => {
      const patch = { outputSizeMode: v };
      if (v === 'custom') {
        const s = store.get();
        const active = s.queue.find(i => i.id === s.activeId);
        const m = s.models.find(mod => mod.name === s.settings.modelName);
        if (active?.probe && !s.settings.outputWidth && !s.settings.outputHeight) {
          const natScale = m?.scale || 2;
          patch.outputWidth = Math.min(MAX_WEB_EDGE, active.probe.width * natScale);
          patch.outputHeight = Math.min(MAX_WEB_EDGE, active.probe.height * natScale);
        }
      }
      set(patch);
    },
  });
  const sizeScaleSeg = segmented({
    label: t('inspector.sizeScale'),
    fill: true,
    size: 'sm',
    value: String(store.get().settings.outputScale),
    options: [1, 1.5, 2, 3, 4].map(v => ({ value: String(v), label: `${v}×` })),
    onChange: v => set({ outputScale: Number(v) }),
  });

  const makeDimInput = (labelText, onVal) => {
    const labelEl = h('span', { class: 'dim-label' }, labelText);
    const input = h('input', {
      type: 'number',
      class: 'dim-input mono',
      min: 1,
      max: MAX_WEB_EDGE,
      step: 1,
      placeholder: t('inspector.sizeAutoPlaceholder'),
      'aria-label': labelText,
    });
    const parseValue = () => {
      const raw = input.value.trim();
      if (!raw) return 0;
      const n = Math.floor(Number(raw));
      if (Number.isFinite(n) && n > 0) return Math.min(MAX_WEB_EDGE, n);
      return 0;
    };
    input.addEventListener('input', () => {
      onVal(parseValue());
    });
    input.addEventListener('change', () => {
      const next = parseValue();
      input.value = next > 0 ? String(next) : '';
      onVal(next);
    });
    return {
      el: h('label', { class: 'dim-field' }, labelEl, input),
      input,
      labelEl,
      set(v) {
        const next = v > 0 ? String(v) : '';
        if (document.activeElement !== input && input.value !== next) input.value = next;
      },
      setInvalid(invalid) {
        const isInvalid = Boolean(invalid);
        input.classList.toggle('is-invalid', isInvalid);
        if (isInvalid) input.setAttribute('aria-invalid', 'true');
        else input.removeAttribute('aria-invalid');
      },
      setLabel(nextLabel) {
        text(labelEl, nextLabel);
        input.setAttribute('aria-label', nextLabel);
        input.placeholder = t('inspector.sizeAutoPlaceholder');
      },
    };
  };

  const widthInput = makeDimInput(t('inspector.sizeWidth'), w => {
    const s = store.get();
    const active = s.queue.find(i => i.id === s.activeId);
    if (s.settings.lockAspect && active?.probe?.width > 0 && w > 0) {
      const linkedH = Math.min(
        MAX_WEB_EDGE,
        Math.max(1, Math.round((active.probe.height * w) / active.probe.width)),
      );
      set({ outputWidth: w, outputHeight: linkedH });
    } else {
      set({ outputWidth: w });
    }
  });
  const heightInput = makeDimInput(t('inspector.sizeHeight'), hVal => {
    const s = store.get();
    const active = s.queue.find(i => i.id === s.activeId);
    if (s.settings.lockAspect && active?.probe?.height > 0 && hVal > 0) {
      const linkedW = Math.min(
        MAX_WEB_EDGE,
        Math.max(1, Math.round((active.probe.width * hVal) / active.probe.height)),
      );
      set({ outputWidth: linkedW, outputHeight: hVal });
    } else {
      set({ outputHeight: hVal });
    }
  });
  const lockAspect = switchRow({
    label: t('inspector.lockAspect'),
    checked: store.get().settings.lockAspect,
    onChange: v => {
      const patch = { lockAspect: v };
      if (v) {
        const s = store.get();
        const active = s.queue.find(i => i.id === s.activeId);
        if (s.settings.outputSizeMode === 'custom' && active?.probe?.width > 0 && active?.probe?.height > 0) {
          if (s.settings.outputWidth > 0) {
            patch.outputHeight = Math.min(
              MAX_WEB_EDGE,
              Math.max(1, Math.round((active.probe.height * s.settings.outputWidth) / active.probe.width)),
            );
          } else if (s.settings.outputHeight > 0) {
            patch.outputWidth = Math.min(
              MAX_WEB_EDGE,
              Math.max(1, Math.round((active.probe.width * s.settings.outputHeight) / active.probe.height)),
            );
          }
        }
      }
      set(patch);
    },
  });
  const customDimsWrap = h('div', { class: 'size-custom-wrap' },
    h('div', { class: 'dim-row' }, widthInput.el, heightInput.el),
    lockAspect.el);

  const sizeLabelEl = h('span', { class: 'field-label' }, t('inspector.outputSize'));
  const sizeField = h('div', { class: 'field-stack size-group' },
    h('div', { class: 'field-head' }, sizeLabelEl, sizeReadout),
    sizeModeSeg.el,
    sizeScaleSeg.el,
    customDimsWrap);
  const quality = rangeRow({
    label: t('inspector.quality'), min: 1, max: 100, value: store.get().settings.quality,
    onChange: v => set({ quality: v }),
  });
  const lossless = switchRow({
    label: t('inspector.lossless'), checked: store.get().settings.webpLossless,
    onChange: v => set({ webpLossless: v }),
  });
  const subsamplingSeg = segmented({
    label: t('inspector.jpegChromaLabel'), fill: true, size: 'sm', value: store.get().settings.jpegSubsampling,
    options: [{ value: '420', label: '4:2:0' }, { value: '422', label: '4:2:2' }, { value: '444', label: '4:4:4' }],
    onChange: v => set({ jpegSubsampling: v }),
  });
  const subsampling = stackField(
    t('inspector.chromaSubsampling'),
    subsamplingSeg.el,
    t('inspector.chromaSubsamplingHint'),
  );

  const pngSelect = selectControl({
    label: t('inspector.pngLevelLabel'),
    value: store.get().settings.pngLevel,
    options: [
      { value: 'auto', label: t('inspector.pngAuto') },
      { value: 'fast', label: t('inspector.pngFast') },
      { value: 'best', label: t('inspector.pngBest') },
    ],
    onChange: v => set({ pngLevel: v }),
  });
  const pngLevel = stackField(t('inspector.compressionLevel'), pngSelect.el, null, t('inspector.lossless'));

  const skipUpscaled = switchRow({
    label: t('inspector.skipUpscaled'), hint: t('inspector.skipUpscaledHint'),
    checked: !store.get().settings.force, onChange: v => set({ force: !v }),
  });

  const templateLabelEl = h('span', { class: 'field-label' }, t('inspector.filenameTemplate'));
  let templateHasSelection = false;
  const templateInput = h('input', {
    type: 'text',
    class: 'dim-input template-input mono',
    value: store.get().settings.filenameTemplate ?? DEFAULT_FILENAME_TEMPLATE,
    placeholder: DEFAULT_FILENAME_TEMPLATE,
    'aria-label': t('inspector.filenameTemplate'),
  });
  const markTemplateSelection = () => { templateHasSelection = true; };
  templateInput.addEventListener('focus', markTemplateSelection);
  templateInput.addEventListener('mouseup', markTemplateSelection);
  templateInput.addEventListener('keyup', markTemplateSelection);
  templateInput.addEventListener('select', markTemplateSelection);
  templateInput.addEventListener('input', () => {
    templateHasSelection = true;
    set({ filenameTemplate: templateInput.value });
  });
  const templateResetBtn = h('button', {
    type: 'button',
    class: 'template-reset',
    title: t('inspector.filenameTemplateResetTitle'),
    hidden: true,
    onclick: () => {
      templateInput.value = DEFAULT_FILENAME_TEMPLATE;
      templateHasSelection = true;
      templateInput.focus();
      if (typeof templateInput.setSelectionRange === 'function') {
        templateInput.setSelectionRange(DEFAULT_FILENAME_TEMPLATE.length, DEFAULT_FILENAME_TEMPLATE.length);
      }
      set({ filenameTemplate: DEFAULT_FILENAME_TEMPLATE });
    },
  }, t('inspector.filenameTemplateReset'));
  const templateChipButtons = FILENAME_TEMPLATE_TOKENS.map(token => h('button', {
    type: 'button',
    class: 'template-chip mono',
    title: t('inspector.insertTokenTitle', { token }),
    dataset: { token },
    onmousedown: event => { event.preventDefault(); },
    onclick: () => {
      const start = templateHasSelection ? templateInput.selectionStart : null;
      const end = templateHasSelection ? templateInput.selectionEnd : null;
      const { value: nextValue, caret } = insertTemplateToken(templateInput.value, token, start, end);
      templateInput.value = nextValue;
      templateHasSelection = true;
      templateInput.focus();
      if (typeof templateInput.setSelectionRange === 'function') {
        templateInput.setSelectionRange(caret, caret);
      }
      set({ filenameTemplate: nextValue });
    },
  }, token));
  const templateChips = h('div', {
    class: 'template-chips',
    role: 'group',
    'aria-label': t('inspector.filenameTokensLabel'),
  }, ...templateChipButtons);
  const templatePreview = h('span', { class: 'field-hint mono truncate template-preview' });
  const templateField = h('div', { class: 'field-stack template-group' },
    h('div', { class: 'field-head' }, templateLabelEl, templateResetBtn),
    templateInput,
    templateChips,
    templatePreview);

  const conflictSeg = segmented({
    label: t('inspector.fileConflicts'),
    fill: true,
    size: 'sm',
    value: store.get().settings.fileConflictPolicy,
    options: [
      { value: 'rename', label: t('inspector.conflictRename') },
      { value: 'overwrite', label: t('inspector.conflictOverwrite') },
      { value: 'skip', label: t('inspector.conflictSkip') },
    ],
    onChange: v => set({ fileConflictPolicy: v }),
  });
  const conflictField = stackField(t('inspector.fileConflicts'), conflictSeg.el, t('inspector.fileConflictsHint'));

  // ── 3. Advanced (collapsed by default) ──────────────────────────────────
  const tileSelect = selectControl({
    label: t('inspector.tileSize'),
    value: String(store.get().settings.tileSize),
    options: [
      { value: 'auto', label: t('common.auto') },
      ...[128, 256, 384, 512].map(v => ({ value: String(v), label: `${v} px` })),
    ],
    onChange: v => set({ tileSize: v }),
  });
  const overlapSeg = segmented({
    label: t('inspector.overlap'), fill: true, size: 'sm', value: String(store.get().settings.tileOverlap),
    options: [8, 16, 32].map(v => ({ value: String(v), label: `${v}px` })),
    onChange: v => set({ tileOverlap: Number(v) }),
  });
  const threadsSelect = selectControl({
    label: t('inspector.cpuThreads'), value: String(store.get().settings.wasmThreads), options: [],
    onChange: v => set({ wasmThreads: v }),
  });
  const tileField = stackField(t('inspector.tileSize'), tileSelect.el, t('inspector.tileSizeHint'));
  const overlapField = stackField(t('inspector.overlap'), overlapSeg.el, t('inspector.overlapHint'));
  const threadsField = stackField(t('inspector.cpuThreads'), threadsSelect.el);
  const fp16 = switchRow({
    label: t('inspector.preferFp16'), hint: t('inspector.preferFp16Hint'),
    checked: store.get().settings.preferFp16,
    onChange: v => set({ preferFp16: v }),
  });
  const advSection = accordion(t('inspector.secAdvanced'),
    tileField,
    overlapField,
    threadsField,
    fp16.el);

  // ── CTA Dock ─────────────────────────────────────────────────────────────
  const ctaLabel = h('span', { class: 'cta-label' });
  // Blocker / download status line under the button, wired via aria-describedby.
  const ctaHint = h('span', { class: 'cta-hint', id: 'cta-hint', hidden: true });
  let ctaMode = 'run'; // 'run' | 'cancel' | 'save'
  const cta = h('button', {
    type: 'button', class: 'btn btn-cta', 'aria-describedby': 'cta-hint',
    onclick: () => {
      if (ctaMode === 'cancel') { actions.cancelRun(); return; }
      if (cta.getAttribute('aria-disabled') === 'true') return;
      if (ctaMode === 'save') { actions.downloadItem(store.get().activeId); return; }
      actions.startProcessing();
    },
  }, ctaLabel);
  const copyShortcutText = getCopyShortcutText();
  const copyLabel = h('span', {}, t('inspector.copyImage'));
  const copyKbd = h('span', { class: 'btn-kbd mono', 'aria-hidden': 'true' }, copyShortcutText);
  const copyBtn = h('button', {
    type: 'button', class: 'btn btn-secondary btn-copy', hidden: true,
    onclick: () => actions.copyItem(store.get().activeId),
  }, icon('copy', 15), copyLabel, copyKbd);
  const saveBtn = h('button', {
    type: 'button', class: 'btn btn-secondary', hidden: true,
    onclick: () => actions.downloadItem(store.get().activeId),
  }, t('inspector.saveImage'));
  const folderLabel = h('span', { class: 'truncate' }, t('inspector.saveToFolder'));
  const folderBtn = h('button', {
    type: 'button', class: 'btn btn-secondary btn-folder', hidden: true,
    onclick: () => actions.saveToFolder(),
  }, icon('folder', 15), folderLabel);
  const zipLabel = h('span', { class: 'truncate' }, t('inspector.zipAll'));
  const zipBtn = h('button', {
    type: 'button', class: 'btn btn-secondary btn-zip', hidden: true,
    onclick: () => actions.downloadZip(),
  }, zipLabel);
  const batchExportRow = h('div', { class: 'cta-batch-row', hidden: true }, folderBtn, zipBtn);
  const reupscaleBtn = h('button', {
    type: 'button', class: 'btn btn-secondary btn-reupscale', hidden: true,
    title: t('inspector.reUpscaleTitle'),
    onclick: () => actions.startProcessing(),
  }, t('inspector.reUpscale'));
  const dock = h('div', { class: 'cta-dock' }, cta, copyBtn, saveBtn, batchExportRow, reupscaleBtn, ctaHint);

  // No section titles in the workbench inspector: the model trigger and the
  // labelled format control identify themselves. The model head keeps only the
  // download state; selecting an uninstalled model auto-downloads it.
  const modelSec = section(null, modelHeadEnd, modelTrigger, modelBar.el, modelRecovery);
  // Keep lossless above quality so toggling it hides quality below without shifting the switch.
  const outputSec = section(null, null, formatGroup, sizeField, lossless.el, quality.el, subsampling, pngLevel, templateField, conflictField, skipUpscaled.el);
  const scroll = h('div', { class: 'inspector-scroll' }, modelSec, outputSec, advSection.el);
  host.append(scroll, dock);

  // Global Ctrl/⌘ + K opens model picker when in workbench
  window.addEventListener('keydown', event => {
    if ((event.ctrlKey || event.metaKey) && !event.altKey && !event.shiftKey && event.key.toLowerCase() === 'k') {
      if (store.get().tab === 'workbench') {
        event.preventDefault();
        openModelPicker(modelTrigger);
      }
    }
  });

  // ── subscriptions ────────────────────────────────────────────────────────
  const modelOf = s => s.models.find(m => m.name === s.settings.modelName);

  store.subscribe(['locale'], () => {
    modelTrigger.title = t('inspector.selectModelTitle');
    modelBar.setLabel(t('common.downloadProgress'));
    format.setLabel(t('inspector.outputFormat'));
    format.setOptions(getOutputFormats());
    text(avifNoticeText, t('inspector.avifFallbackNotice'));
    text(sizeLabelEl, t('inspector.outputSize'));
    sizeModeSeg.setLabel(t('inspector.outputSize'));
    sizeModeSeg.setOptions([
      { value: 'native', label: t('inspector.sizeNative') },
      { value: 'scale', label: t('inspector.sizeScale') },
      { value: 'custom', label: t('inspector.sizeCustom') },
    ]);
    sizeScaleSeg.setLabel(t('inspector.sizeScale'));
    widthInput.setLabel(t('inspector.sizeWidth'));
    heightInput.setLabel(t('inspector.sizeHeight'));
    lockAspect.setText({ label: t('inspector.lockAspect') });
    quality.setLabel(t('inspector.quality'));
    lossless.setText({ label: t('inspector.lossless') });
    subsamplingSeg.setLabel(t('inspector.jpegChromaLabel'));
    text(subsampling.querySelector('.field-label'), t('inspector.chromaSubsampling'));
    text(subsampling.querySelector('.field-hint'), t('inspector.chromaSubsamplingHint'));
    pngSelect.setLabel(t('inspector.pngLevelLabel'));
    pngSelect.setOptions([
      { value: 'auto', label: t('inspector.pngAuto') },
      { value: 'fast', label: t('inspector.pngFast') },
      { value: 'best', label: t('inspector.pngBest') },
    ]);
    text(pngLevel.querySelector('.field-label'), t('inspector.compressionLevel'));
    text(pngLevel.querySelector('.field-meta'), t('inspector.lossless'));
    tileSelect.setLabel(t('inspector.tileSize'));
    tileSelect.setOptions([
      { value: 'auto', label: t('common.auto') },
      ...[128, 256, 384, 512].map(v => ({ value: String(v), label: `${v} px` })),
    ]);
    text(tileField.querySelector('.field-label'), t('inspector.tileSize'));
    text(tileField.querySelector('.field-hint'), t('inspector.tileSizeHint'));
    overlapSeg.setLabel(t('inspector.overlap'));
    text(overlapField.querySelector('.field-label'), t('inspector.overlap'));
    text(overlapField.querySelector('.field-hint'), t('inspector.overlapHint'));
    threadsSelect.setLabel(t('inspector.cpuThreads'));
    text(threadsField.querySelector('.field-label'), t('inspector.cpuThreads'));
    fp16.setText({ label: t('inspector.preferFp16'), hint: t('inspector.preferFp16Hint') });
    skipUpscaled.setText({ label: t('inspector.skipUpscaled'), hint: t('inspector.skipUpscaledHint') });
    text(templateLabelEl, t('inspector.filenameTemplate'));
    templateInput.setAttribute('aria-label', t('inspector.filenameTemplate'));
    text(templateResetBtn, t('inspector.filenameTemplateReset'));
    templateResetBtn.title = t('inspector.filenameTemplateResetTitle');
    templateChips.setAttribute('aria-label', t('inspector.filenameTokensLabel'));
    for (const btn of templateChipButtons) {
      btn.title = t('inspector.insertTokenTitle', { token: btn.dataset.token });
    }
    text(conflictField.querySelector('.field-label'), t('inspector.fileConflicts'));
    text(conflictField.querySelector('.field-hint'), t('inspector.fileConflictsHint'));
    conflictSeg.setLabel(t('inspector.fileConflicts'));
    conflictSeg.setOptions([
      { value: 'rename', label: t('inspector.conflictRename') },
      { value: 'overwrite', label: t('inspector.conflictOverwrite') },
      { value: 'skip', label: t('inspector.conflictSkip') },
    ]);
    advSection.setTitle(t('inspector.secAdvanced'));
    text(saveBtn, t('inspector.saveImage'));
    text(copyLabel, t('inspector.copyImage'));
    copyBtn.title = canCopyImageToClipboard() ? t('inspector.copyImageTitle') : t('inspector.copyImageUnsupported');
    text(reupscaleBtn, t('inspector.reUpscale'));
    reupscaleBtn.title = t('inspector.reUpscaleTitle');
  });

  let lastBadgeKey = null;
  store.subscribe(['models', 'settings', 'downloads', 'modelsLoading', 'mirrorBaseUrl', 'locale'], s => {
    const m = modelOf(s);
    const dl = m && s.downloads[m.name];
    const hint = m ? getModelHint(m) : '';
    const pick = m ? isCuratedPick(m) : false;
    text(modelName, m ? (m.shortName || m.name) : s.modelsLoading ? t('common.loading') : t('inspector.selectModel'));
    modelName.title = m ? (hint ? `${m.name} — ${hint}` : m.name) : '';
    text(modelDesc, hint);
    modelDesc.hidden = !hint;
    modelDesc.title = hint;
    const badgeKey = m
      ? `${s.locale}|${m.name}|${m.scale}|${Array.isArray(m.scene) ? m.scene.join(',') : (m.scene ?? '')}|${pick ? 1 : 0}`
      : '';
    if (badgeKey !== lastBadgeKey) {
      lastBadgeKey = badgeKey;
      modelTags.replaceChildren(...(m ? [scaleBadge(m.scale), ...sceneBadges(m.scene), ...(pick ? [pickBadge()] : [])] : []));
    }
    const activeDl = Boolean(m && dl && !dl.error);
    const failedDl = Boolean(m && !m.installed && dl?.error);
    modelBar.el.hidden = !activeDl;
    modelCancelBtn.hidden = !activeDl;
    modelRecovery.hidden = !failedDl;
    if (!m) {
      text(modelState, '');
      return;
    }
    if (activeDl) {
      const pct = dl.total ? (dl.loaded / dl.total) * 100 : 0;
      modelBar.set(pct);
      text(modelState, dl.phase === 'verify' ? t('inspector.verifying') : `${Math.round(pct)}%`);
      modelCancelBtn.title = t('common.cancel');
      modelCancelBtn.setAttribute('aria-label', t('inspector.cancelDownloadAria', { name: m.name }));
    } else if (failedDl) {
      text(modelState, '');
      text(modelErrText, dl.error
        ? t('inspector.downloadFailedDetail', { error: dl.error })
        : t('inspector.downloadFailed'));
      text(modelRetryBtn, t('common.retry'));
      const altSource = resolveWebModelSource(s.mirrorBaseUrl) === 'hf-mirror' ? 'Hugging Face' : 'HF-Mirror';
      text(modelSwitchSourceBtn, t('inspector.useSource', { source: altSource }));
      text(modelDismissBtn, t('common.dismiss'));
    } else {
      text(modelState, '');
    }
  });

  store.subscribe(['caps', 'capsLoading', 'settings', 'locale'], ({ caps, settings }) => {
    const hc = navigator.hardwareConcurrency ?? 4;
    const maxThreads = Math.max(1, caps?.wasm?.features?.threads ?? hc);
    const autoThreads = caps?.wasm?.features?.autoThreads;
    const showThreads = settings.backend === 'wasm'
      || (settings.backend === 'auto' && Boolean(caps?.wasm?.available));
    threadsField.hidden = !showThreads;
    threadsSelect.setOptions([
      { value: 'auto', label: autoThreads ? t('inspector.threadsAuto', { threads: autoThreads }) : t('common.auto') },
      ...[1, 2, 4, 8, 12, 16].filter(n => n <= maxThreads).map(n => ({
        value: String(n),
        label: t('inspector.threadsCount', { threads: n }),
      })),
    ]);
    threadsSelect.set(String(settings.wasmThreads));
    // A manual count saved on a stronger device can exceed this one's system
    // max; snap it back to auto instead of showing an unselectable value.
    if (showThreads && settings.wasmThreads !== 'auto'
      && Number(settings.wasmThreads) > maxThreads) set({ wasmThreads: 'auto' });
    const showFp16 = shouldShowPreferFp16(caps, settings);
    fp16.el.hidden = !showFp16;

    const tileText = settings.tileSize === 'auto'
      ? t('inspector.summaryTileAuto')
      : t('inspector.summaryTilePx', { size: settings.tileSize });
    const overlapText = t('inspector.summaryOverlapPx', { overlap: settings.tileOverlap });
    const summaryParts = [tileText, overlapText];
    const autoFallsBackToWasm = settings.backend === 'auto'
      && !caps?.webgpu?.available
      && !caps?.webnn?.available
      && Boolean(caps?.wasm?.available);
    if (settings.backend === 'wasm' || autoFallsBackToWasm) {
      const n = settings.wasmThreads === 'auto' ? (autoThreads ?? maxThreads) : settings.wasmThreads;
      summaryParts.push(t('inspector.threadsCount', { threads: Number(n) }));
    } else if (showFp16) {
      summaryParts.push(settings.preferFp16 ? 'FP16' : 'FP32');
    }
    advSection.setSummary(summaryParts.join(' · '));
  });

  let lastSyncedActiveKey = null;
  let lastOutputPanel = null;
  store.subscribe(['settings', 'queue', 'activeId', 'models', 'folderExport', 'locale'], (state, prev) => {
    const onlyFolderExportChanged = state !== prev
      && state.folderExport !== prev.folderExport
      && state.settings === prev.settings
      && state.queue === prev.queue
      && state.activeId === prev.activeId
      && state.models === prev.models
      && state.locale === prev.locale;
    if (onlyFolderExportChanged && Boolean(state.folderExport?.active) === Boolean(prev.folderExport?.active)) {
      return;
    }
    const { settings: s, queue, activeId, models, folderExport, locale } = state;
    const active = queue.find(i => i.id === activeId) ?? null;
    const exportingFolder = Boolean(folderExport?.active);
    const showFileConflicts = shouldShowFileConflicts({
      canExportFolder: canSaveToFolder(),
      queueLength: queue.length,
      exportingFolder,
    });
    const hasQueue = queue.length > 0;
    if (
      lastOutputPanel
      && lastOutputPanel.settings === s
      && lastOutputPanel.active === active
      && lastOutputPanel.activeId === activeId
      && lastOutputPanel.models === models
      && lastOutputPanel.exportingFolder === exportingFolder
      && lastOutputPanel.locale === locale
      && lastOutputPanel.showFileConflicts === showFileConflicts
      && lastOutputPanel.hasQueue === hasQueue
    ) {
      return;
    }
    lastOutputPanel = {
      settings: s,
      active,
      activeId,
      models,
      exportingFolder,
      locale,
      showFileConflicts,
      hasQueue,
    };
    format.set(s.outputFormat);
    const follow = isFollowOutputFormat(s.outputFormat);
    const activeModel = models.find(m => m.name === s.modelName) ?? null;
    const srcFmt = follow ? inferInputFormat(active) : '';
    const effectiveFmt = follow
      ? (srcFmt ? normalizeOutputFormat(srcFmt) : '')
      : normalizeOutputFormat(s.outputFormat);
    avifNotice.hidden = !shouldShowAvifFallbackNotice(s.outputFormat, active);

    // Resync linked custom dimension when switching active images with lockAspect enabled.
    if (s.outputSizeMode === 'custom' && s.lockAspect && active?.probe?.width > 0 && active?.probe?.height > 0) {
      const activeKey = `${activeId}:${active.probe.width}x${active.probe.height}`;
      if (activeKey !== lastSyncedActiveKey) {
        lastSyncedActiveKey = activeKey;
        if (s.outputWidth > 0) {
          const linkedH = Math.min(
            MAX_WEB_EDGE,
            Math.max(1, Math.round((active.probe.height * s.outputWidth) / active.probe.width)),
          );
          if (linkedH !== s.outputHeight) {
            set({ outputHeight: linkedH });
            return;
          }
        } else if (s.outputHeight > 0) {
          const linkedW = Math.min(
            MAX_WEB_EDGE,
            Math.max(1, Math.round((active.probe.width * s.outputHeight) / active.probe.height)),
          );
          if (linkedW !== s.outputWidth) {
            set({ outputWidth: linkedW });
            return;
          }
        }
      }
    } else if (!active?.probe || s.outputSizeMode !== 'custom') {
      lastSyncedActiveKey = null;
    }

    // Output sizing state + live target resolution readout.
    sizeModeSeg.set(s.outputSizeMode);
    sizeScaleSeg.el.hidden = s.outputSizeMode !== 'scale';
    sizeScaleSeg.set(String(s.outputScale));
    customDimsWrap.hidden = s.outputSizeMode !== 'custom';
    widthInput.set(s.outputWidth);
    heightInput.set(s.outputHeight);
    lockAspect.set(s.lockAspect);

    if (active?.probe?.width > 0 && active?.probe?.height > 0) {
      const nativeScale = activeModel?.scale || 2;
      try {
        const res = resolveOutputDimensions({
          inW: active.probe.width,
          inH: active.probe.height,
          nativeScale,
          outputScale: s.outputSizeMode === 'scale' ? s.outputScale : 0,
          outputWidth: s.outputSizeMode === 'custom' ? s.outputWidth : 0,
          outputHeight: s.outputSizeMode === 'custom' ? s.outputHeight : 0,
        });
        text(sizeReadout, `${active.probe.width}×${active.probe.height} → ${res.width}×${res.height}`);
        sizeReadout.classList.remove('is-error');
        sizeReadout.hidden = false;
        widthInput.setInvalid(false);
        heightInput.setInvalid(false);
      } catch (err) {
        text(sizeReadout, formatOutputSizingError(err));
        sizeReadout.classList.add('is-error');
        sizeReadout.hidden = false;
        const customMode = s.outputSizeMode === 'custom';
        widthInput.setInvalid(customMode && err?.code !== RESIZE_ERROR_CODES.INVALID_HEIGHT);
        heightInput.setInvalid(customMode && err?.code !== RESIZE_ERROR_CODES.INVALID_WIDTH);
      }
    } else {
      sizeReadout.hidden = true;
      widthInput.setInvalid(false);
      heightInput.setInvalid(false);
    }


    const lossy = effectiveFmt === 'jpeg' || (effectiveFmt === 'webp' && !s.webpLossless);
    quality.el.hidden = !lossy;
    quality.set(s.quality);
    lossless.el.hidden = effectiveFmt !== 'webp';
    lossless.set(s.webpLossless);
    subsampling.hidden = effectiveFmt !== 'jpeg';
    subsamplingSeg.set(s.jpegSubsampling);
    pngLevel.hidden = effectiveFmt !== 'png';
    pngSelect.set(s.pngLevel);
    tileSelect.set(String(s.tileSize));
    overlapSeg.set(String(s.tileOverlap));
    fp16.set(s.preferFp16);
    skipUpscaled.set(!s.force);
    conflictSeg.set(s.fileConflictPolicy);
    conflictField.hidden = !showFileConflicts;

    const tmplVal = s.filenameTemplate ?? DEFAULT_FILENAME_TEMPLATE;
    if (document.activeElement !== templateInput && templateInput.value !== tmplVal) {
      templateInput.value = tmplVal;
    }
    templateResetBtn.hidden = tmplVal === DEFAULT_FILENAME_TEMPLATE;
    const previewExt = effectiveFmt === 'jpeg' ? 'jpg' : (effectiveFmt || 'png');
    const previewNativeScale = activeModel?.scale || 2;
    let previewScale = previewNativeScale;
    let previewW = (active?.probe?.width || 1024) * previewNativeScale;
    let previewH = (active?.probe?.height || 768) * previewNativeScale;
    if (active?.probe?.width > 0 && active?.probe?.height > 0) {
      try {
        const res = resolveOutputDimensions({
          inW: active.probe.width,
          inH: active.probe.height,
          nativeScale: previewNativeScale,
          outputScale: s.outputSizeMode === 'scale' ? s.outputScale : 0,
          outputWidth: s.outputSizeMode === 'custom' ? s.outputWidth : 0,
          outputHeight: s.outputSizeMode === 'custom' ? s.outputHeight : 0,
        });
        previewScale = res.effectiveScale;
        previewW = res.width;
        previewH = res.height;
      } catch {
        // Keep fallback dimensions on invalid custom bounds.
      }
    } else if (s.outputSizeMode === 'scale' && s.outputScale > 0) {
      previewScale = s.outputScale;
      previewW = Math.round(1024 * s.outputScale);
      previewH = Math.round(768 * s.outputScale);
    }
    const previewName = formatOutputFilename(
      active?.name || 'photo.png',
      activeModel?.name || s.modelName || 'upix',
      previewScale,
      previewExt,
      { width: previewW, height: previewH, template: tmplVal },
    );
    text(templatePreview, previewName);
    templatePreview.title = previewName;
  });

  let lastCtaDlKey = null;
  let lastCancelLocale = null;
  store.subscribe(['queue', 'models', 'settings', 'caps', 'running', 'folderExport', 'downloads', 'activeId', 'bootError', 'locale'], (s, prev) => {
    // While a run is active the dock is the cancel control.
    if (s.running) {
      if (ctaMode === 'cancel' && lastCancelLocale === s.locale) return;
      ctaMode = 'cancel';
      lastCancelLocale = s.locale;
      lastCtaDlKey = null;
      cta.classList.add('is-cancel');
      cta.classList.remove('is-disabled');
      cta.removeAttribute('aria-disabled');
      cta.removeAttribute('aria-label');
      cta.title = t('inspector.cancelTitle');
      text(ctaLabel, t('common.cancel'));
      ctaHint.hidden = true;
      copyBtn.hidden = true;
      saveBtn.hidden = true;
      folderBtn.hidden = true;
      zipBtn.hidden = true;
      batchExportRow.hidden = true;
      reupscaleBtn.hidden = true;
      return;
    }
    lastCancelLocale = null;

    const onlyFolderExportTick = s !== prev
      && s.folderExport !== prev.folderExport
      && Boolean(s.folderExport?.active)
      && Boolean(prev.folderExport?.active)
      && s.queue === prev.queue
      && s.models === prev.models
      && s.settings === prev.settings
      && s.caps === prev.caps
      && s.running === prev.running
      && s.downloads === prev.downloads
      && s.activeId === prev.activeId
      && s.bootError === prev.bootError
      && s.locale === prev.locale;
    if (onlyFolderExportTick) {
      const { current, total } = s.folderExport;
      const progressLabel = t('inspector.saveToFolderProgress', { current, total });
      folderBtn.title = progressLabel;
      text(folderLabel, progressLabel);
      return;
    }
    const m = modelOf(s);
    const dl = m && s.downloads[m.name];
    const downloading = !!dl && !dl.error;
    const ctaDlKey = downloading ? `1:${dl.phase ?? ''}` : '0';
    const onlyDownloadsChanged = s !== prev
      && s.downloads !== prev.downloads
      && s.queue === prev.queue
      && s.models === prev.models
      && s.settings === prev.settings
      && s.caps === prev.caps
      && s.running === prev.running
      && s.folderExport === prev.folderExport
      && s.activeId === prev.activeId
      && s.bootError === prev.bootError
      && s.locale === prev.locale;
    if (onlyDownloadsChanged && ctaDlKey === lastCtaDlKey) return;
    lastCtaDlKey = ctaDlKey;
    const doneCount = s.queue.filter(i => i.status === 'done').length;
    const ready = s.queue.filter(i => i.status !== 'probing');
    const pending = ready.filter(i => i.status !== 'done');
    const allDone = s.queue.length > 0 && pending.length === 0;
    const exportingFolder = Boolean(s.folderExport?.active);
    const offline = Boolean(s.bootError);
    const nativeScale = m?.scale || 2;
    const blocked = s.caps
      ? (s.settings.backend === 'auto'
        ? !hasAnyBackend(s.caps)
        : !s.caps[s.settings.backend]?.available)
      : false;

    cta.classList.remove('is-cancel');

    const active = s.queue.find(i => i.id === s.activeId);
    const hasActiveOutput = Boolean(
      active && active.status === 'done' && (active.result?.blob || active.result?.hasBlob) && !active.result?.skipped,
    );
    const clipboardWritable = canCopyImageToClipboard();
    const syncCopyBtn = (visible) => {
      copyBtn.hidden = !visible;
      if (!visible) return;
      copyBtn.disabled = !clipboardWritable || exportingFolder;
      copyBtn.title = clipboardWritable ? t('inspector.copyImageTitle') : t('inspector.copyImageUnsupported');
      text(copyLabel, t('inspector.copyImage'));
    };

    // Partial or full batch export whenever idle, not downloading, and ≥2 done.
    const showBatchExport = (!downloading && doneCount >= 2) || exportingFolder;
    const showFolderExport = showBatchExport && (canSaveToFolder() || exportingFolder);
    batchExportRow.hidden = !showBatchExport;
    folderBtn.hidden = !showFolderExport;
    zipBtn.hidden = !showBatchExport;
    if (showFolderExport) {
      folderBtn.disabled = exportingFolder;
      if (exportingFolder) {
        const current = s.folderExport.current;
        const total = s.folderExport.total;
        const progressLabel = t('inspector.saveToFolderProgress', { current, total });
        folderBtn.title = progressLabel;
        text(folderLabel, progressLabel);
      } else {
        folderBtn.title = t('inspector.saveToFolderTitle', { count: doneCount });
        text(folderLabel, t('inspector.saveToFolderCount', { count: doneCount }));
      }
    }
    if (showBatchExport) {
      zipBtn.disabled = exportingFolder;
      zipBtn.title = t('inspector.zipTitle', { count: doneCount });
      text(zipLabel, t('inspector.zipAllCount', { count: doneCount }));
    }

    // Batch complete: keep Save image primary and offer Copy image + Re-upscale as secondary.
    if (allDone) {
      const sizingError = findOutputSizingError(ready, s.settings, nativeScale);
      const reupscaleHint = !downloading && m && !blocked && sizingError
        ? t('inspector.hintInvalidOutputSize')
        : '';
      ctaMode = 'save';
      cta.classList.toggle('is-disabled', exportingFolder);
      if (exportingFolder) cta.setAttribute('aria-disabled', 'true');
      else cta.removeAttribute('aria-disabled');
      cta.removeAttribute('aria-label');
      cta.title = t('inspector.saveTitle', { name: active?.name ?? '' });
      text(ctaLabel, t('inspector.saveImage'));
      text(ctaHint, reupscaleHint);
      ctaHint.hidden = !reupscaleHint;
      saveBtn.hidden = true;
      syncCopyBtn(hasActiveOutput);
      reupscaleBtn.hidden = false;
      reupscaleBtn.disabled = !m || downloading || offline || blocked || exportingFolder || Boolean(sizingError);
      reupscaleBtn.title = t('inspector.reUpscaleTitle');
      text(reupscaleBtn, t('inspector.reUpscale'));
      return;
    }

    // Otherwise the dock is the run control.
    ctaMode = 'run';
    reupscaleBtn.hidden = true;
    const sizingError = findOutputSizingError(pending, s.settings, nativeScale);
    const resuming = doneCount > 0 && pending.length > 0;
    const action = resuming ? t('inspector.ctaResume') : t('inspector.ctaStart');
    const buttonText = offline ? t('inspector.ctaEngineOffline')
      : downloading ? (dl.phase === 'verify' ? t('inspector.ctaVerifyingModel') : t('inspector.ctaDownloadingModel'))
        : !s.queue.length ? t('inspector.ctaAddImages')
          : !m ? t('inspector.ctaSelectModel')
            : blocked ? t('inspector.ctaBackendUnavailable') : action;
    const hint = offline ? t('inspector.hintEngineOffline')
      : !downloading && s.queue.length && m
        ? (blocked ? t('inspector.hintSwitchBackend')
          : sizingError ? t('inspector.hintInvalidOutputSize')
            : !m.installed ? t('inspector.hintDownloadModel') : '')
        : '';
    const locked = offline || downloading || !s.queue.length || !m || blocked || exportingFolder || Boolean(sizingError);
    cta.classList.toggle('is-disabled', locked);
    if (locked) cta.setAttribute('aria-disabled', 'true');
    else cta.removeAttribute('aria-disabled');
    cta.title = '';
    text(ctaHint, hint);
    ctaHint.hidden = !hint;
    if (!locked && pending.length > 1) cta.setAttribute('aria-label', t('inspector.ctaPendingAria', { action, count: pending.length }));
    else cta.removeAttribute('aria-label');
    text(ctaLabel, buttonText);
    // Mid-batch export: a finished active image can be saved or copied at any time.
    const canExportActive = doneCount > 0 && hasActiveOutput && !downloading;
    saveBtn.hidden = !canExportActive;
    saveBtn.disabled = exportingFolder;
    syncCopyBtn(canExportActive);
  });
}
