// Main stage: Swiss optical reticle empty state, or recessed light-table well
// with precision hairline curtain, synchronized zoom + pan, flush SR-marker
// notice, and deterministic processing telemetry.

import { clamp, h, text } from './dom.js';
import { COMPARE_MODES, computeLensGeometry, nextCompareMode } from './compare.js';
import { icon } from './icons.js';
import { formatDims, formatNum, formatSizeDelta, getBackends } from './format.js';
import { captureDroppedDataTransfer } from './folder-paths.js';
import { progressBar } from './controls.js';
import { formatPercent, t } from '../i18n/index.js';
import { DEMO_SAMPLES } from '../sample.js';

export function pickImages(actions) {
  const input = h('input', {
    type: 'file', multiple: true,
    accept: 'image/png,image/jpeg,image/webp,image/gif,image/avif,.png,.jpg,.jpeg,.webp,.gif,.avif',
    onchange: () => { if (input.files?.length) actions.addFiles(input.files); },
  });
  input.click();
}

export function pickFolder(actions) {
  const input = h('input', {
    type: 'file',
    multiple: true,
    onchange: () => { actions.addFiles(input.files ?? [], { fromDirectory: true }); },
  });
  input.webkitdirectory = true;
  input.setAttribute('webkitdirectory', '');
  input.click();
}

const PHASES = [
  [/decode|解码/, 'stage.phases.decode'],
  [/load|model|加载/, 'stage.phases.loadModel'],
  [/compile|pipeline|编译/, 'stage.phases.compile'],
  [/blend|merge|stitch|fuse|融合/, 'stage.phases.blend'],
  [/encode|write|编码/, 'stage.phases.encode'],
];

function phaseLabel(p) {
  const phase = String(p?.phase ?? '').toLowerCase();
  if (/infer|tile|run|推理/.test(phase)) {
    return p.totalTiles
      ? t('stage.phases.inferProgress', { completed: p.completedTiles, total: p.totalTiles })
      : t('stage.phases.infer');
  }
  const key = PHASES.find(([re]) => re.test(phase))?.[1];
  return key ? t(key) : (p?.phase || t('stage.preparing'));
}

const ZOOMS = [
  { id: 'fit', key: 'stage.zoomFit' },
  { id: 1, label: '1:1' },
  { id: 2, label: '2:1' },
  { id: 4, label: '4:1' },
];

export function mountStage({ host, dropTarget, store, actions }) {
  host.classList.add('stage');
  host.dataset.state = 'empty';

  // ── empty state: explicit rounded dropzone + curated demo gallery ────────
  const dzTitle = h('h2', { class: 'dz-title' }, t('stage.dropTitle'));
  const chooseBtn = h('button', {
    type: 'button',
    class: 'btn btn-primary',
    onclick: () => { if (!store.get().bootError) pickImages(actions); },
  }, t('stage.chooseImages'));
  const selectFolderLabel = h('span', {}, t('stage.selectFolder'));
  const selectFolderBtn = h('button', {
    type: 'button',
    class: 'btn btn-secondary',
    onclick: () => { if (!store.get().bootError) pickFolder(actions); },
  }, icon('folder', 15), selectFolderLabel);
  const dzHint = h('p', { class: 'dz-hint' }, t('stage.formatsHint'));

  const demoGalleryLabel = h('p', { class: 'demo-gallery-label' }, t('stage.demoTry'));
  let loadingDemoId = null;
  const syncDemoLoadingState = () => {
    for (const card of demoCards) {
      const isLoading = loadingDemoId === card.demo.id;
      const isLocked = loadingDemoId !== null && !isLoading;
      card.btn.disabled = loadingDemoId !== null;
      if (isLoading) card.btn.dataset.loading = 'true';
      else delete card.btn.dataset.loading;
      if (isLocked) card.btn.dataset.locked = 'true';
      else delete card.btn.dataset.locked;
      card.btn.setAttribute('aria-busy', String(isLoading));
      card.spinner.hidden = !isLoading;
    }
  };
  const demoCards = DEMO_SAMPLES.map(demo => {
    const thumb = h('img', {
      class: 'demo-thumb',
      src: demo.thumbUrl,
      alt: t(demo.altKey),
      loading: 'lazy',
      decoding: 'async',
      draggable: false,
    });
    const spinner = h('span', { class: 'demo-spinner', 'aria-hidden': 'true', hidden: true });
    const nameEl = h('span', { class: 'demo-name' }, t(demo.labelKey));
    const subEl = h('span', { class: 'demo-sub' }, t(demo.metaKey));
    const btn = h('button', {
      type: 'button',
      class: 'demo-card',
      dataset: { demoId: demo.id },
      onclick: async () => {
        if (loadingDemoId !== null) return;
        if (store.get().bootError) return;
        loadingDemoId = demo.id;
        syncDemoLoadingState();
        try {
          await actions.loadSample(demo.id);
        } catch {
          // Sample loading errors are handled by actions/runtime; always release the card lock.
        } finally {
          loadingDemoId = null;
          syncDemoLoadingState();
        }
      },
    }, thumb, h('span', { class: 'demo-meta' }, h('span', { class: 'demo-name-row' }, spinner, nameEl), subEl));
    return { demo, btn, thumb, spinner, nameEl, subEl };
  });
  const demoGallery = h('section', {
    class: 'demo-gallery',
    'aria-label': t('stage.demoGalleryLabel'),
  }, demoGalleryLabel, h('div', { class: 'demo-grid' }, ...demoCards.map(c => c.btn)));

  const empty = h('div', { class: 'stage-empty' },
    h('div', { class: 'stage-empty-inner' },
      h('div', {
        class: 'dropzone',
        onclick: e => {
          if (store.get().bootError) return;
          if (!e.target.closest('button')) pickImages(actions);
        },
      },
      h('div', { class: 'dz-icon', 'aria-hidden': 'true' }, icon('upload', 20)),
      dzTitle,
      h('div', { class: 'dz-actions' }, chooseBtn, selectFolderBtn),
      dzHint),
      demoGallery));

  // ── boot-error recovery card (replaces dropzone + demo gallery when offline)
  const bootRecoveryTitle = h('h2', { class: 'boot-recovery-title' }, t('stage.bootOfflineTitle'));
  const bootRecoveryDesc = h('p', { class: 'boot-recovery-desc' }, t('stage.bootOfflineDesc'));
  const bootReloadBtn = h('button', {
    type: 'button',
    class: 'btn btn-primary boot-recovery-reload',
    onclick: () => actions.retryInit(),
  }, t('stage.bootReload'));
  const bootDiagBtn = h('button', {
    type: 'button',
    class: 'btn btn-secondary boot-recovery-diag',
    onclick: () => store.set({ tab: 'runtime' }),
  }, t('stage.bootDiagnostics'));
  const bootRecovery = h('div', { class: 'stage-boot-error', hidden: true },
    h('div', { class: 'boot-recovery-card' },
      h('div', { class: 'boot-recovery-icon', 'aria-hidden': 'true' }, icon('alert', 20)),
      bootRecoveryTitle,
      bootRecoveryDesc,
      h('div', { class: 'boot-recovery-actions' }, bootReloadBtn, bootDiagBtn)));

  // ── image well ───────────────────────────────────────────────────────────
  const imgBefore = h('img', { class: 'img', alt: t('stage.imgBeforeAlt'), draggable: false, decoding: 'async' });
  const imgAfter = h('img', { class: 'img', alt: t('stage.imgAfterAlt'), draggable: false, decoding: 'async' });
  const canvasBefore = h('div', { class: 'canvas' }, imgBefore);
  const canvasAfter = h('div', { class: 'canvas' }, imgAfter);
  const layerAfter = h('div', { class: 'layer layer-after' }, canvasAfter);
  const layerBefore = h('div', { class: 'layer layer-before' }, canvasBefore);

  const lensImgBefore = h('img', { class: 'lens-img', alt: '', draggable: false, decoding: 'async' });
  const lensImgAfter = h('img', { class: 'lens-img', alt: '', draggable: false, decoding: 'async' });
  const lensBadgeBefore = h('span', { class: 'lens-badge lens-badge-before mono' }, t('stage.lensOriginal'));
  const lensBadgeAfter = h('span', { class: 'lens-badge lens-badge-after mono' }, t('stage.lensUpscaled'));
  const lensLoupe = h('div', { class: 'lens-loupe', hidden: true, 'aria-hidden': 'true' },
    h('div', { class: 'lens-half lens-before' }, lensImgBefore, lensBadgeBefore),
    h('div', { class: 'lens-half lens-after' }, lensImgAfter, lensBadgeAfter));

  const handle = h('div', {
    class: 'curtain-handle', role: 'slider', tabindex: '0',
    'aria-label': t('stage.curtainLabel'),
    'aria-valuemin': '0', 'aria-valuemax': '100', 'aria-valuenow': '50',
    'aria-description': t('stage.curtainDescription'),
  }, h('i', { class: 'curtain-index', 'aria-hidden': 'true' }));
  const curtain = h('div', { class: 'curtain' },
    h('i', { class: 'curtain-line' }), h('i', { class: 'curtain-hit' }), handle);
  const tagBefore = h('span', { class: 'stage-tag tag-before mono' });
  const tagAfter = h('span', { class: 'stage-tag tag-after mono' });
  const viewport = h('div', { class: 'viewport' }, layerAfter, layerBefore, curtain, lensLoupe, tagBefore, tagAfter);

  const compareButtons = COMPARE_MODES.map(m => h('button', {
    type: 'button',
    class: 'zoom-btn compare-mode-btn',
    dataset: { compareMode: m.id },
    'aria-pressed': 'false',
    title: t('stage.compareModeTitle'),
    onclick: () => actions.setSettings({ compareMode: m.id }),
  }, t(m.key)));
  const compareModeGroup = h('div', {
    class: 'compare-mode-group',
    role: 'group',
    'aria-label': t('stage.compareGroupLabel'),
  }, ...compareButtons);
  const holdOrigLabel = h('span', {}, t('stage.holdOriginal'));
  const holdOrigBtn = h('button', {
    type: 'button',
    class: 'zoom-btn hold-orig-btn',
    'aria-pressed': 'false',
    title: t('stage.holdOriginalTitle'),
  }, holdOrigLabel, h('kbd', { class: 'capsule-kbd mono', 'aria-hidden': 'true' }, 'B'));
  const compareControls = h('div', { class: 'compare-controls', hidden: true },
    compareModeGroup,
    h('i', { class: 'capsule-sep', 'aria-hidden': 'true' }),
    holdOrigBtn,
    h('i', { class: 'capsule-sep', 'aria-hidden': 'true' }));

  const zoomReadout = h('span', { class: 'zoom-readout mono', 'aria-live': 'off' }, formatPercent(100));
  const zoomButtons = ZOOMS.map(z => h('button', {
    type: 'button', class: 'zoom-btn', dataset: { zoom: String(z.id) }, 'aria-pressed': 'false',
    onclick: () => (z.id === 'fit' ? zoomFit() : zoomTo(z.id / dpr())),
  }, z.key ? t(z.key) : z.label));
  const fitBtn = zoomButtons[0];
  const pixelBtn = h('button', {
    type: 'button', class: 'zoom-btn', 'aria-pressed': 'false', title: t('stage.pixelTitle'),
    onclick: () => actions.setSettings({ pixelated: !store.get().settings.pixelated }),
  }, t('stage.pixel'));
  // Unified comparison + zoom capsule floating at the bottom edge of the well.
  const zoomGroup = h('div', { class: 'zoom-group zoom-capsule', role: 'group', 'aria-label': t('stage.zoomGroupLabel') },
    compareControls, ...zoomButtons, pixelBtn, zoomReadout);

  // Flush SR marker strip & animated flattening warning strip (never obscures image)
  const noticeText = h('span', { class: 'notice-text' });
  const noticeBtn = h('button', { type: 'button', class: 'link-btn' });
  const notice = h('div', { class: 'notice-strip', role: 'status', hidden: true }, noticeText, noticeBtn);
  const animNoticeText = h('span', { class: 'notice-text' });
  const animNotice = h('div', { class: 'notice-strip notice-strip-warn', role: 'alert', hidden: true }, animNoticeText);

  // Telemetry docked cleanly at bottom of well
  const teleBar = progressBar(t('common.processingProgress'));
  const telePhase = h('span', { class: 'tele-phase' });
  const telePct = h('span', { class: 'tele-pct mono' });
  const teleStats = h('p', { class: 'tele-stats mono' });
  const teleQueue = h('span', { class: 'tele-queue mono', hidden: true });
  const telemetry = h('div', { class: 'telemetry', hidden: true },
    h('div', { class: 'tele-head' },
      h('span', { class: 'tele-title' }, teleQueue, telePhase),
      telePct),
    teleBar.el,
    teleStats);

  const failTitle = h('p', { class: 'fail-title' }, t('stage.failTitle'));
  const failText = h('p', { class: 'fail-text mono' });
  const retryWasmBtn = h('button', {
    type: 'button', class: 'btn btn-primary btn-sm', hidden: true,
    onclick: () => {
      const { activeId, bootError } = store.get();
      if (bootError || activeId == null) return;
      actions.retryOnWasm(activeId);
    },
  }, t('stage.retryOnWasm'));
  const retryBtn = h('button', {
    type: 'button', class: 'btn btn-secondary btn-sm',
    onclick: () => {
      const { activeId, bootError } = store.get();
      if (bootError || activeId == null) return;
      actions.retryItem(activeId);
    },
  }, t('common.retry'));
  const removeBtn = h('button', {
    type: 'button', class: 'btn btn-quiet btn-sm',
    onclick: () => store.get().activeId != null && actions.removeItem(store.get().activeId),
  }, t('common.remove'));
  const failure = h('div', { class: 'failure', role: 'alert', hidden: true },
    failTitle,
    failText,
    h('div', { class: 'fail-actions' }, retryWasmBtn, retryBtn, removeBtn));

  const well = h('div', { class: 'well' }, viewport, zoomGroup, telemetry, failure);
  const view = h('div', { class: 'stage-view' }, animNotice, notice, well);
  const veilLabel = h('span', {}, t('stage.dropToAdd'));
  const veil = h('div', { class: 'drop-veil', 'aria-hidden': 'true' }, veilLabel);
  host.append(empty, bootRecovery, view, veil);

  // ── view state (zoom / pan / curtain / compare mode / lens) ──────────────
  let shown = { id: null, before: '', after: '' };
  let lensShown = { before: '', after: '' };
  let base = null;
  let mode = 'fit';
  let scale = 1;
  let tx = 0;
  let ty = 0;
  let fit = 1;
  let split = 0.5;
  let hasResult = false;
  let drag = null;
  let holdKeyActive = false;
  let holdBtnActive = false;
  let lensPtr = null; // normalized { nx, ny } in viewport [0, 1]
  let lastPaneWidth = 0;
  let viewportW = 0;
  let viewportH = 0;
  let capsuleH = 0;
  let lastAppliedScale = NaN;
  let lastAppliedMode = '';
  let lastAppliedDpr = NaN;
  let lastAppliedZoomed = null;
  let lastSplitPct = -1;
  let wasLensMode = false;
  let wasSplitMode = false;
  let inputRafId = 0;
  let pendingDrag = null;
  let pendingLensHover = null;
  let pendingWheel = null;
  const sizeCache = new WeakMap();
  const dpr = () => window.devicePixelRatio || 1;

  function setBoxSize(el, w, h) {
    const prev = sizeCache.get(el);
    if (prev && prev[0] === w && prev[1] === h) return;
    el.style.width = `${w}px`;
    el.style.height = `${h}px`;
    sizeCache.set(el, [w, h]);
  }

  function activeItem() {
    const { queue, activeId } = store.get();
    return queue.find(i => i.id === activeId) ?? null;
  }

  function isBusy() {
    const item = activeItem();
    return store.get().running || item?.status === 'processing';
  }

  function currentCompareMode() {
    const cm = store.get().settings.compareMode;
    return COMPARE_MODES.some(m => m.id === cm) ? cm : 'split';
  }

  const isHoldingOriginal = () => hasResult && !isBusy() && (holdKeyActive || holdBtnActive);
  const isSideBySide = () => hasResult && !isBusy() && !isHoldingOriginal() && currentCompareMode() === 'side-by-side';
  const isLensMode = () => hasResult && !isBusy() && !isHoldingOriginal() && currentCompareMode() === 'lens';
  const isSplitMode = () => hasResult && !isBusy() && !isHoldingOriginal() && currentCompareMode() === 'split';
  const paneWidth = () => (isSideBySide() ? viewportW / 2 : viewportW);

  function baseSize(item) {
    const r = item?.result;
    if (r && !r.skipped && r.url) return { w: r.outputWidth, h: r.outputHeight };
    if (item?.probe) return { w: item.probe.width, h: item.probe.height };
    if (imgBefore.naturalWidth) return { w: imgBefore.naturalWidth, h: imgBefore.naturalHeight };
    return null;
  }

  const isZoomed = () => !!base && (base.w * scale > paneWidth() + 1 || base.h * scale > viewportH + 1);

  function clampPan() {
    const vw = paneWidth();
    const vh = viewportH;
    const w = base.w * scale;
    const hh = base.h * scale;
    tx = w <= vw ? (vw - w) / 2 : clamp(tx, vw - w, 0);
    ty = hh <= vh ? (vh - hh) / 2 : clamp(ty, vh - hh, 0);
  }

  function updateLens() {
    const active = isLensMode() && !!base;
    if (lensLoupe.hidden !== !active) lensLoupe.hidden = !active;
    if (!active) return;
    const vw = viewportW;
    const vh = viewportH;
    if (!vw || !vh) return;
    const d = dpr();
    const imgX = Math.round(tx * d) / d;
    const imgY = Math.round(ty * d) / d;
    const imgW = base.w * scale;
    const imgH = base.h * scale;
    const ptrX = lensPtr ? lensPtr.nx * vw : imgX + imgW / 2;
    const ptrY = lensPtr ? lensPtr.ny * vh : imgY + imgH / 2;
    const capsuleReserve = capsuleH ? capsuleH + 20 : 54;
    const availH = Math.max(96, vh - capsuleReserve);
    const loupeW = Math.min(200, Math.max(120, vw - 24));
    const loupeH = Math.min(180, Math.max(104, availH - 16));
    const geom = computeLensGeometry({
      ptrX,
      ptrY,
      imgX,
      imgY,
      imgW,
      imgH,
      viewW: vw,
      viewH: Math.max(loupeH + 16, vh - capsuleReserve),
      loupeW,
      loupeH,
      dpr: d,
      mag: 2,
      pad: 8,
    });
    setBoxSize(lensLoupe, geom.width, geom.height);
    lensLoupe.style.transform = `translate(${geom.left}px, ${geom.top}px)`;
    const imgTransform = `translate(${geom.imgLeft}px, ${geom.imgTop}px)`;
    for (const img of [lensImgBefore, lensImgAfter]) {
      setBoxSize(img, geom.cropW, geom.cropH);
      img.style.transform = imgTransform;
    }
  }

  function apply() {
    if (!base) return;
    const d = dpr();
    const x = Math.round(tx * d) / d;
    const y = Math.round(ty * d) / d;
    const transform = `translate(${x}px, ${y}px) scale(${scale})`;
    for (const c of [canvasBefore, canvasAfter]) {
      setBoxSize(c, base.w, base.h);
      c.style.transform = transform;
    }
    if (scale !== lastAppliedScale || mode !== lastAppliedMode || d !== lastAppliedDpr) {
      const pct = scale * d * 100;
      text(zoomReadout, formatPercent(pct, { maximumFractionDigits: pct >= 100 ? 0 : 1 }));
      for (const b of zoomButtons) {
        const z = b.dataset.zoom;
        const on = z === 'fit' ? mode === 'fit' : mode === 'free' && Math.abs(scale * d - Number(z)) < 0.004;
        const val = String(on);
        if (b.getAttribute('aria-pressed') !== val) b.setAttribute('aria-pressed', val);
      }
      lastAppliedScale = scale;
      lastAppliedMode = mode;
      lastAppliedDpr = d;
    }
    const zoomed = isZoomed();
    if (zoomed !== lastAppliedZoomed) {
      viewport.dataset.zoomed = String(zoomed);
      lastAppliedZoomed = zoomed;
    }
    updateLens();
  }

  function clearDrag() {
    drag = null;
    delete viewport.dataset.dragging;
  }

  function cancelRaf() {
    if (inputRafId) {
      cancelAnimationFrame(inputRafId);
      inputRafId = 0;
    }
  }

  function cancelPendingInput() {
    cancelRaf();
    pendingDrag = pendingLensHover = pendingWheel = null;
  }

  function layout() {
    viewportW = viewport.clientWidth;
    viewportH = viewport.clientHeight;
    capsuleH = zoomGroup.offsetHeight;
    if (drag && (drag.kind === 'curtain' || drag.kind === 'lens')) {
      drag.rect = viewport.getBoundingClientRect();
    }
    if (!base) return;
    const vw = paneWidth();
    const vh = viewportH;
    if (!vw || !vh) return;
    if (mode === 'free' && lastPaneWidth > 0 && lastPaneWidth !== vw) {
      tx += (vw - lastPaneWidth) / 2;
    }
    lastPaneWidth = vw;
    const pad = 24;
    fit = Math.min((vw - pad * 2) / base.w, (vh - pad * 2) / base.h);
    if (!(fit > 0)) fit = Math.min(vw / base.w, vh / base.h);
    if (mode === 'fit') scale = fit;
    else scale = clamp(scale, Math.min(fit, 1 / dpr()), 32);
    if (mode === 'fit') { tx = (vw - base.w * scale) / 2; ty = (vh - base.h * scale) / 2; } else clampPan();
    apply();
  }

  function syncLensSources() {
    if (isLensMode() && shown.before && shown.after) {
      if (lensShown.before !== shown.before) {
        lensImgBefore.src = shown.before;
        lensShown.before = shown.before;
      }
      if (lensShown.after !== shown.after) {
        lensImgAfter.src = shown.after;
        lensShown.after = shown.after;
      }
      return;
    }
    if (lensShown.before) {
      lensImgBefore.removeAttribute('src');
      lensShown.before = '';
    }
    if (lensShown.after) {
      lensImgAfter.removeAttribute('src');
      lensShown.after = '';
    }
  }

  function syncCompareVisuals() {
    const cm = currentCompareMode();
    const holding = isHoldingOriginal();
    const showCompare = hasResult && !isBusy();
    const nowLens = isLensMode();
    const nowSplit = isSplitMode();
    if ((wasLensMode && !nowLens) || (wasSplitMode && !nowSplit)) {
      cancelPendingInput();
      if ((drag?.kind === 'lens' && !nowLens) || (drag?.kind === 'curtain' && !nowSplit)) clearDrag();
    }
    wasLensMode = nowLens;
    wasSplitMode = nowSplit;
    compareControls.hidden = !showCompare;
    viewport.dataset.compareMode = showCompare ? cm : 'split';
    viewport.dataset.holdOriginal = String(holding);
    holdOrigBtn.setAttribute('aria-pressed', String(holding));
    for (const b of compareButtons) {
      b.setAttribute('aria-pressed', String(b.dataset.compareMode === cm));
    }
    curtain.hidden = !nowSplit;
    layerAfter.hidden = !hasResult || holding;
    layerBefore.hidden = nowLens;
    tagBefore.hidden = !hasResult;
    tagAfter.hidden = !hasResult || holding;
    syncLensSources();
    layout();
  }

  function zoomFit() { mode = 'fit'; layout(); }

  function zoomTo(target, cx = paneWidth() / 2, cy = viewportH / 2) {
    if (!base) return;
    const next = clamp(target, Math.min(fit, 1 / dpr()), 32);
    tx = cx - (cx - tx) * (next / scale);
    ty = cy - (cy - ty) * (next / scale);
    scale = next;
    mode = 'free';
    clampPan();
    apply();
  }

  function updateSplitAria() {
    handle.setAttribute('aria-valuetext', t('stage.curtainValueText', {
      before: Math.round(split * 100),
      after: Math.round((1 - split) * 100),
    }));
  }

  function setSplit(p) {
    split = clamp(p, 0, 1);
    viewport.style.setProperty('--split', String(split));
    const pct = Math.round(split * 100);
    if (pct !== lastSplitPct) {
      lastSplitPct = pct;
      handle.setAttribute('aria-valuenow', String(pct));
      updateSplitAria();
    }
  }

  function updateLensPtr(clientX, clientY, rect) {
    if (!rect || !rect.width || !rect.height) return false;
    lensPtr = {
      nx: clamp((clientX - rect.left) / rect.width, 0, 1),
      ny: clamp((clientY - rect.top) / rect.height, 0, 1),
    };
    return true;
  }

  function setLensFromCoords(clientX, clientY, rect) {
    if (updateLensPtr(clientX, clientY, rect)) updateLens();
  }

  function applyDragMove(clientX, clientY) {
    if (!drag || !base) return;
    if (drag.kind === 'curtain') {
      const { left, width } = drag.rect;
      if (width > 0) setSplit((clientX - left) / width);
    } else if (drag.kind === 'lens') {
      setLensFromCoords(clientX, clientY, drag.rect);
    } else {
      tx = drag.tx + (clientX - drag.x);
      ty = drag.ty + (clientY - drag.y);
      mode = 'free';
      clampPan();
      apply();
    }
  }

  function flushInputFrame() {
    inputRafId = 0;
    const wheel = pendingWheel;
    const dragMove = pendingDrag;
    const lensHover = pendingLensHover;
    pendingWheel = null;
    pendingDrag = null;
    pendingLensHover = null;

    if (!base) return;

    const activeLensHover = !!lensHover && !drag && isLensMode();
    const rect = (wheel || activeLensHover) ? viewport.getBoundingClientRect() : null;

    if (activeLensHover && rect) {
      updateLensPtr(lensHover.clientX, lensHover.clientY, rect);
    }

    let applied = false;
    if (wheel && rect && rect.width && rect.height) {
      let cx = wheel.clientX - rect.left;
      if (isSideBySide() && cx >= rect.width / 2) cx -= rect.width / 2;
      zoomTo(scale * Math.exp(wheel.expDelta), cx, wheel.clientY - rect.top);
      applied = true;
    }

    if (dragMove && drag) {
      applyDragMove(dragMove.clientX, dragMove.clientY);
    } else if (activeLensHover && !applied && rect && rect.width && rect.height) {
      updateLens();
    }
  }

  function scheduleInputFrame() {
    if (inputRafId) return;
    inputRafId = requestAnimationFrame(flushInputFrame);
  }

  const resizeObserver = new ResizeObserver(layout);
  resizeObserver.observe(viewport);
  resizeObserver.observe(zoomGroup);
  imgBefore.addEventListener('load', () => { base = baseSize(activeItem()); layout(); });

  const endHoldBtn = () => {
    if (!holdBtnActive) return;
    holdBtnActive = false;
    syncCompareVisuals();
  };
  holdOrigBtn.addEventListener('pointerdown', event => {
    if (event.pointerType === 'mouse' && event.button !== 0) return;
    if (!hasResult || isBusy()) return;
    holdBtnActive = true;
    try { holdOrigBtn.setPointerCapture(event.pointerId); } catch { /* synthetic event */ }
    syncCompareVisuals();
    event.preventDefault();
  });
  holdOrigBtn.addEventListener('pointerup', endHoldBtn);
  holdOrigBtn.addEventListener('pointercancel', endHoldBtn);
  holdOrigBtn.addEventListener('lostpointercapture', endHoldBtn);

  viewport.addEventListener('pointerdown', event => {
    if (!base || (event.pointerType === 'mouse' && event.button !== 0)) return;
    pendingDrag = pendingLensHover = null;
    if (isLensMode() && (event.pointerType === 'touch' || !isZoomed())) {
      drag = { kind: 'lens', rect: viewport.getBoundingClientRect() };
    } else if (isSplitMode() && (event.target.closest('.curtain-hit, .curtain-handle') || !isZoomed())) {
      drag = { kind: 'curtain', rect: viewport.getBoundingClientRect() };
    } else if (isZoomed()) {
      drag = { kind: 'pan', x: event.clientX, y: event.clientY, tx, ty };
    } else {
      return;
    }
    viewport.setPointerCapture(event.pointerId);
    viewport.dataset.dragging = drag.kind;
    if (drag.kind === 'lens') {
      setLensFromCoords(event.clientX, event.clientY, drag.rect);
    } else if (drag.kind === 'curtain') {
      handle.focus({ preventScroll: true });
      if (drag.rect.width > 0) setSplit((event.clientX - drag.rect.left) / drag.rect.width);
    }
    event.preventDefault();
  });
  viewport.addEventListener('pointermove', event => {
    if (drag) {
      pendingDrag = { clientX: event.clientX, clientY: event.clientY };
      scheduleInputFrame();
      return;
    }
    if (isLensMode() && event.pointerType === 'mouse') {
      pendingLensHover = { clientX: event.clientX, clientY: event.clientY };
      scheduleInputFrame();
    }
  });
  const endDrag = () => {
    if (drag && pendingDrag) {
      const { clientX, clientY } = pendingDrag;
      pendingDrag = null;
      applyDragMove(clientX, clientY);
    }
    clearDrag();
    if (!pendingWheel && !pendingLensHover && !pendingDrag) cancelRaf();
  };
  viewport.addEventListener('pointerup', endDrag);
  viewport.addEventListener('pointercancel', endDrag);
  viewport.addEventListener('lostpointercapture', endDrag);

  viewport.addEventListener('wheel', event => {
    if (!base) return;
    event.preventDefault();
    const k = event.ctrlKey ? 0.012 : 0.0016;
    const expDelta = -event.deltaY * k;
    if (pendingWheel) {
      pendingWheel.expDelta += expDelta;
      pendingWheel.clientX = event.clientX;
      pendingWheel.clientY = event.clientY;
    } else {
      pendingWheel = { expDelta, clientX: event.clientX, clientY: event.clientY };
    }
    scheduleInputFrame();
  }, { passive: false });

  handle.addEventListener('keydown', event => {
    if (!isSplitMode()) return;
    const step = event.shiftKey ? 0.1 : 0.02;
    const next = {
      ArrowLeft: split - step, ArrowRight: split + step, ArrowDown: split - step, ArrowUp: split + step, Home: 0, End: 1,
    }[event.key];
    if (next == null) return;
    event.preventDefault();
    setSplit(next);
  });

  function isEditableTarget(el) {
    return !!el?.closest?.('input, textarea, select, [contenteditable="true"], [contenteditable=""]');
  }

  function isShortcutBlocked(event) {
    if (store.get().tab !== 'workbench') return true;
    if (document.querySelector('dialog[open]')) return true;
    if (isEditableTarget(event.target) || isEditableTarget(document.activeElement)) return true;
    return false;
  }

  function clearHoldCompare() {
    if (!holdKeyActive && !holdBtnActive) return;
    holdKeyActive = false;
    holdBtnActive = false;
    syncCompareVisuals();
  }

  window.addEventListener('keydown', event => {
    if (isShortcutBlocked(event)) return;

    if ((event.ctrlKey || event.metaKey) && !event.altKey && event.key === 'Enter') {
      const { queue, running, bootError } = store.get();
      if (queue.length > 0 && !running && !bootError) {
        event.preventDefault();
        actions.startProcessing();
      }
      return;
    }

    if (event.ctrlKey || event.metaKey || event.altKey) return;
    const key = event.key;
    const lower = key.toLowerCase();

    if (key === '[' || key === ']') {
      const { queue, activeId } = store.get();
      if (queue.length <= 1) return;
      const curIdx = Math.max(0, queue.findIndex(i => i.id === activeId));
      const nextIdx = clamp(curIdx + (key === '[' ? -1 : 1), 0, queue.length - 1);
      if (nextIdx !== curIdx) {
        event.preventDefault();
        actions.selectItem(queue[nextIdx].id);
      }
      return;
    }

    if (lower === 'm') {
      if (!hasResult || isBusy()) return;
      event.preventDefault();
      actions.setSettings({ compareMode: nextCompareMode(currentCompareMode()) });
      return;
    }

    if (lower === 'b' || key === '\\') {
      if (!hasResult || isBusy()) return;
      event.preventDefault();
      if (!holdKeyActive) {
        holdKeyActive = true;
        syncCompareVisuals();
      }
      return;
    }

    if (!base) return;
    if (key === '+' || key === '=') zoomTo(scale * 1.25);
    else if (key === '-' || key === '_') zoomTo(scale / 1.25);
    else if (key === '0') zoomFit();
    else if (key === '1') zoomTo(1 / dpr());
    else if (key === '2') zoomTo(2 / dpr());
    else if (key === '4') zoomTo(4 / dpr());
    else return;
    event.preventDefault();
  });

  window.addEventListener('keyup', event => {
    const key = event.key;
    if (key.toLowerCase() === 'b' || key === '\\') {
      if (holdKeyActive) {
        holdKeyActive = false;
        syncCompareVisuals();
      }
    }
  });
  window.addEventListener('blur', clearHoldCompare);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) clearHoldCompare();
  });

  // ── render from store ────────────────────────────────────────────────────
  let dragDepth = 0;

  let lastRender = null;
  function render() {
    const { queue, activeId, settings, caps, running, bootError, bootRetrying, locale } = store.get();
    const item = queue.find(i => i.id === activeId) ?? null;
    if (
      lastRender
      && lastRender.item === item
      && lastRender.activeId === activeId
      && lastRender.settings === settings
      && lastRender.caps === caps
      && lastRender.running === running
      && lastRender.bootError === bootError
      && lastRender.bootRetrying === bootRetrying
      && lastRender.locale === locale
    ) {
      return;
    }
    lastRender = { item, activeId, settings, caps, running, bootError, bootRetrying, locale };
    const offline = Boolean(bootError);
    const nextState = item ? 'image' : (offline ? 'boot-error' : 'empty');
    host.dataset.state = nextState;
    empty.hidden = nextState !== 'empty';
    bootRecovery.hidden = nextState !== 'boot-error';
    chooseBtn.disabled = offline;
    selectFolderBtn.disabled = offline;
    for (const { btn } of demoCards) btn.disabled = offline;
    bootReloadBtn.disabled = Boolean(bootRetrying);
    bootReloadBtn.setAttribute('aria-busy', String(Boolean(bootRetrying)));
    text(bootReloadBtn, bootRetrying ? t('boot.retrying') : t('stage.bootReload'));
    if (offline) {
      dragDepth = 0;
      delete host.dataset.drag;
    }
    pixelBtn.setAttribute('aria-pressed', String(settings.pixelated));
    viewport.dataset.pixelated = String(settings.pixelated);
    if (!item) {
      cancelPendingInput();
      clearDrag();
      for (const { demo, btn } of demoCards) {
        btn.dataset.active = String(settings.modelName === demo.recommendedModel);
      }
      shown = { id: null, before: '', after: '' };
      lensShown = { before: '', after: '' };
      imgBefore.removeAttribute('src');
      imgAfter.removeAttribute('src');
      lensImgBefore.removeAttribute('src');
      lensImgAfter.removeAttribute('src');
      base = null;
      hasResult = false;
      holdKeyActive = false;
      holdBtnActive = false;
      wasLensMode = false;
      wasSplitMode = false;
      compareControls.hidden = true;
      lensLoupe.hidden = true;
      return;
    }

    const result = item.result && !item.result.skipped && item.result.url ? item.result : null;
    const afterUrl = result?.url ?? '';
    const sameItem = shown.id === item.id;
    const prevAfter = shown.after;
    if (shown.id !== item.id) {
      cancelPendingInput();
      clearDrag();
      mode = 'fit';
      setSplit(0.5);
      lensPtr = null;
      holdKeyActive = false;
      holdBtnActive = false;
    } else if (shown.after !== afterUrl) {
      cancelPendingInput();
      mode = 'fit';
    }
    const beforeUrl = item.url ?? '';
    if (shown.before !== beforeUrl) {
      if (beforeUrl) {
        imgBefore.src = beforeUrl;
      } else {
        imgBefore.removeAttribute('src');
      }
    }
    if (shown.after !== afterUrl) {
      if (afterUrl) {
        imgAfter.src = afterUrl;
      } else {
        imgAfter.removeAttribute('src');
      }
    }
    shown = { id: item.id, before: beforeUrl, after: afterUrl };

    hasResult = !!result;
    if (!hasResult) {
      holdKeyActive = false;
      holdBtnActive = false;
    }
    well.dataset.result = String(hasResult);
    viewport.dataset.result = String(hasResult);
    if (hasResult) {
      text(tagBefore, t('stage.tagBefore', { dims: formatDims(result.inputWidth, result.inputHeight) }));
      const outputBytes = result.blob?.size ?? result.bytes?.byteLength ?? result.outputSize;
      const inputBytes = item.file?.size ?? item.fileSize;
      const sizeDelta = formatSizeDelta(outputBytes, inputBytes);
      const afterDims = formatDims(result.outputWidth, result.outputHeight);
      text(tagAfter, sizeDelta
        ? t('stage.tagAfterWithSize', { scale: result.scale, dims: afterDims, size: sizeDelta })
        : t('stage.tagAfter', { scale: result.scale, dims: afterDims }));
      text(lensBadgeBefore, t('stage.lensOriginal'));
      text(lensBadgeAfter, `${result.scale}×`);
    }

    base = baseSize(item);
    // Collapse dead letterbox space before layout() reads container metrics.
    if (base) well.style.setProperty('--stage-ar', `${base.w} / ${base.h}`);
    syncCompareVisuals();

    // The SR payoff is detail, not composition: on phones a fresh result snaps
    // to 1:1 so the improvement is actually visible.
    if (hasResult && sameItem && prevAfter !== afterUrl && afterUrl && matchMedia('(max-width: 860px)').matches) {
      zoomTo(1 / dpr());
    }

    // Animated input flattening warning (Web encodes static first frame only)
    const isAnimatedInput = Boolean(item.probe?.isAnimated);
    animNotice.hidden = !isAnimatedInput;
    if (isAnimatedInput) {
      const fmt = String(item.probe?.format || 'GIF').toUpperCase();
      text(animNoticeText, t('stage.animatedFlattenWarn', { format: fmt }));
    }

    // SR marker notice
    const marker = item.marker;
    const sameMarkerModel = !marker?.model || !settings.modelName || marker.model === settings.modelName;
    const showNotice = !!marker && sameMarkerModel && item.status !== 'done' && item.status !== 'processing';
    notice.hidden = !showNotice;
    if (showNotice) {
      const forced = item.force || settings.force;
      const model = marker.model ? `${marker.model}${marker.scale ? ` ${marker.scale}×` : ''}` : `${marker.scale}×`;
      const statusText = forced
        ? t('stage.srWillReupscale')
        : item.status === 'skipped'
          ? t('stage.srSkipped')
          : t('stage.srDefaultSkip');
      text(noticeText, t('stage.srNotice', { model, status: statusText }));
      noticeBtn.hidden = settings.force && !item.force;
      noticeBtn.textContent = item.force ? t('stage.undo') : t('stage.reUpscale');
      noticeBtn.onclick = () => actions.setItemForce(item.id, !item.force);
    }

    // failure
    const isFailed = item.status === 'failed';
    failure.hidden = !isFailed;
    if (isFailed) {
      text(failText, item.error || t('common.unknownError'));
      retryWasmBtn.hidden = offline || settings.backend === 'wasm' || !caps?.wasm?.available;
      retryBtn.disabled = offline;
    }

    well.dataset.busy = String(item.status === 'processing');
  }

  let lastTelemetry = null;
  function renderTelemetry() {
    const { queue, activeId, progress, settings, locale } = store.get();
    const item = queue.find(i => i.id === activeId) ?? null;
    const busy = item?.status === 'processing';
    const p = busy && progress?.itemId === item.id ? progress : null;
    if (
      lastTelemetry
      && lastTelemetry.item === item
      && lastTelemetry.activeId === activeId
      && lastTelemetry.progress === p
      && lastTelemetry.settings === settings
      && lastTelemetry.locale === locale
    ) {
      return;
    }
    lastTelemetry = { item, activeId, progress: p, settings, locale };
    telemetry.hidden = !busy;
    if (!busy) return;
    teleBar.set(p?.percentage ?? 0);
    text(telePhase, p ? phaseLabel(p) : t('stage.preparing'));
    text(telePct, formatPercent(p?.percentage ?? 0));
    const showQueue = (p?.queueTotal ?? 0) > 1;
    teleQueue.hidden = !showQueue;
    if (showQueue) text(teleQueue, `${p.queueIndex + 1}/${p.queueTotal}`);
    const backends = getBackends();
    const backend = backends[p?.backendUsed ?? store.get().settings.backend] ?? backends.auto;
    const parts = [];
    if (p?.totalTiles) parts.push(t('stage.tilesCount', { completed: p.completedTiles, total: p.totalTiles }));
    if (p?.tileMs) parts.push(`${formatNum(p.tileMs)} ${t('stage.tileMsUnit')}`, `${formatNum(p.tilesPerSec)} ${t('stage.tilesPerSecUnit')}`);
    if (backend?.short) parts.push(backend.short);
    if (p?.tileSizeUsed) parts.push(`${p.tileSizeUsed}px`);
    text(teleStats, parts.join(' · '));
  }

  store.subscribe(['locale'], () => {
    text(dzTitle, t('stage.dropTitle'));
    text(chooseBtn, t('stage.chooseImages'));
    text(selectFolderLabel, t('stage.selectFolder'));
    text(dzHint, t('stage.formatsHint'));
    demoGallery.setAttribute('aria-label', t('stage.demoGalleryLabel'));
    text(demoGalleryLabel, t('stage.demoTry'));
    for (const { demo, thumb, nameEl, subEl } of demoCards) {
      thumb.alt = t(demo.altKey);
      text(nameEl, t(demo.labelKey));
      text(subEl, t(demo.metaKey));
    }
    imgBefore.alt = t('stage.imgBeforeAlt');
    imgAfter.alt = t('stage.imgAfterAlt');
    handle.setAttribute('aria-label', t('stage.curtainLabel'));
    handle.setAttribute('aria-description', t('stage.curtainDescription'));
    updateSplitAria();
    lastAppliedScale = NaN;
    compareModeGroup.setAttribute('aria-label', t('stage.compareGroupLabel'));
    for (let i = 0; i < COMPARE_MODES.length; i++) {
      text(compareButtons[i], t(COMPARE_MODES[i].key));
      compareButtons[i].title = t('stage.compareModeTitle');
    }
    text(holdOrigLabel, t('stage.holdOriginal'));
    holdOrigBtn.title = t('stage.holdOriginalTitle');
    text(lensBadgeBefore, t('stage.lensOriginal'));
    text(fitBtn, t('stage.zoomFit'));
    text(pixelBtn, t('stage.pixel'));
    pixelBtn.title = t('stage.pixelTitle');
    zoomGroup.setAttribute('aria-label', t('stage.zoomGroupLabel'));
    teleBar.setLabel(t('common.processingProgress'));
    text(failTitle, t('stage.failTitle'));
    text(retryWasmBtn, t('stage.retryOnWasm'));
    text(retryBtn, t('common.retry'));
    text(removeBtn, t('common.remove'));
    text(bootRecoveryTitle, t('stage.bootOfflineTitle'));
    text(bootRecoveryDesc, t('stage.bootOfflineDesc'));
    text(bootReloadBtn, store.get().bootRetrying ? t('boot.retrying') : t('stage.bootReload'));
    text(bootDiagBtn, t('stage.bootDiagnostics'));
    text(veilLabel, t('stage.dropToAdd'));
  });

  store.subscribe(['queue', 'activeId', 'settings', 'caps', 'running', 'bootError', 'bootRetrying', 'locale'], render);
  store.subscribe(['queue', 'activeId', 'progress', 'settings', 'locale'], renderTelemetry);
  setSplit(0.5);

  // ── drag & drop (whole workbench is the target) ──────────────────────────
  const hasFiles = e => [...(e.dataTransfer?.types ?? [])].includes('Files');
  dropTarget.addEventListener('dragenter', e => {
    if (store.get().bootError) { dragDepth = 0; delete host.dataset.drag; return; }
    if (hasFiles(e)) { dragDepth++; host.dataset.drag = 'true'; }
  });
  dropTarget.addEventListener('dragover', e => {
    if (store.get().bootError) return;
    if (hasFiles(e)) { e.preventDefault(); e.dataTransfer.dropEffect = 'copy'; }
  });
  dropTarget.addEventListener('dragleave', e => {
    if (store.get().bootError) { dragDepth = 0; delete host.dataset.drag; return; }
    if (hasFiles(e) && --dragDepth <= 0) { dragDepth = 0; delete host.dataset.drag; }
  });
  dropTarget.addEventListener('drop', async e => {
    if (store.get().bootError) { dragDepth = 0; delete host.dataset.drag; return; }
    if (!hasFiles(e)) return;
    e.preventDefault();
    dragDepth = 0;
    delete host.dataset.drag;
    const snapshot = captureDroppedDataTransfer(e.dataTransfer);
    const { walkDroppedSnapshot } = await import('./folder-import.js');
    const { files, fromDirectory } = await walkDroppedSnapshot(snapshot);
    actions.addFiles(files, { fromDirectory });
  });
}
