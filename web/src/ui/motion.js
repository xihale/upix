// Motion utilities: native Web Animations API (WAAPI) with spring-approximating
// CSS `linear()` easing (falling back to snappy cubic-bezier), non-blocking
// top-layer close morphs, and native Web Platform helpers for top-layer exits.

import { clamp } from './dom.js';

let supportsDisplayTransition;
let supportsLinearEasing;
const activeAnimations = new WeakMap();
const activeGhostCleanups = new WeakMap();

// Precomputed critically-damped spring curve (~stiffness 900, damping 44, mass 0.58).
const SPRING_LINEAR_EASING = 'linear(0, 0.129, 0.341, 0.547, 0.713, 0.832, 0.909, 0.955, 0.98, 0.994, 0.999, 1)';
const SPRING_FALLBACK_EASING = 'cubic-bezier(0.22, 1, 0.36, 1)';

function springEasing() {
  if (supportsLinearEasing === undefined) {
    supportsLinearEasing = window.CSS?.supports?.('animation-timing-function', 'linear(0, 1)') === true;
  }
  return supportsLinearEasing ? SPRING_LINEAR_EASING : SPRING_FALLBACK_EASING;
}

export function prefersReducedMotion() {
  return window.matchMedia?.('(prefers-reduced-motion: reduce)').matches === true;
}

function stopActive(el) {
  const prev = activeAnimations.get(el);
  if (prev) {
    for (const anim of prev) {
      try { anim.cancel(); } catch { /* ignore */ }
    }
    activeAnimations.delete(el);
  }
  if (el?.getAnimations) {
    for (const anim of el.getAnimations()) anim.cancel();
  }
}

function cleanupGhost(dialog) {
  const fn = activeGhostCleanups.get(dialog);
  if (fn) {
    activeGhostCleanups.delete(dialog);
    fn();
  }
}

function trackAnim(el, anim) {
  if (!el || !anim) return anim;
  let list = activeAnimations.get(el);
  if (!list) {
    list = new Set();
    activeAnimations.set(el, list);
  }
  list.add(anim);
  anim.finished?.catch(() => {}).finally(() => {
    list.delete(anim);
    if (list.size === 0 && activeAnimations.get(el) === list) {
      activeAnimations.delete(el);
    }
  });
  return anim;
}

function runWaapi(el, keyframes, options) {
  if (typeof el?.animate !== 'function') return null;
  try {
    return trackAnim(el, el.animate(keyframes, options));
  } catch {
    return null;
  }
}

function clearTransformStyles(el) {
  if (!el) return;
  el.style.transform = '';
  el.style.opacity = '';
  el.style.translate = '';
  el.style.scale = '';
}

function canTransitionDisplay() {
  if (supportsDisplayTransition !== undefined) return supportsDisplayTransition;
  if (!window.CSS?.supports?.('transition-behavior', 'allow-discrete') || !document.body) {
    return false;
  }
  const probe = document.createElement('div');
  probe.style.cssText = 'transition: display 1s allow-discrete !important; display: block;';
  document.body.appendChild(probe);
  getComputedStyle(probe).display;
  probe.style.display = 'none';
  supportsDisplayTransition = getComputedStyle(probe).display === 'block';
  probe.remove();
  return supportsDisplayTransition;
}

export function supportsTopLayerExit() {
  return window.CSS?.supports?.('overlay', 'auto') && canTransitionDisplay();
}

/**
 * Dismiss a top-layer element (popover / dialog) respecting CSS exit animations
 * on browsers that lack native `overlay` or discrete `display` transitions.
 */
export async function closeTopLayer(element, onAfterClose) {
  if (!element) return;
  if (!supportsTopLayerExit() && !prefersReducedMotion()) {
    element.setAttribute('data-closing', '');
    const animations = element.getAnimations({ subtree: true });
    if (animations.length > 0) {
      await Promise.race([
        Promise.allSettled(animations.map(a => a.finished)),
        new Promise(r => setTimeout(r, 260)),
      ]);
    }
    if (!element.hasAttribute('data-closing')) return;
    element.removeAttribute('data-closing');
  }
  onAfterClose?.();
}

function liveRect(el) {
  if (!el?.isConnected) return null;
  const r = el.getBoundingClientRect();
  return (r.width > 1 && r.height > 1) ? r : null;
}

/**
 * Open a modal `<dialog>` with a fast spring-approximated shared-element morph
 * expanding smoothly from `anchor` into its centered top-layer box.
 */
export function openDialogMorph({ dialog, anchor, contentEls = [], onOpened }) {
  cleanupGhost(dialog);
  stopActive(dialog);
  clearTransformStyles(dialog);
  for (const el of contentEls) {
    stopActive(el);
    clearTransformStyles(el);
  }
  dialog.removeAttribute('data-closing');

  const from = liveRect(anchor);
  if (!dialog.open) dialog.showModal();

  if (prefersReducedMotion()) {
    anchor?.classList.remove('is-expanded');
    onOpened?.();
    return;
  }

  const to = liveRect(dialog);
  anchor?.classList.toggle('is-expanded', !!from);

  if (from && to) {
    const dx = (from.left + from.width / 2) - (to.left + to.width / 2);
    const dy = (from.top + from.height / 2) - (to.top + to.height / 2);
    const sx = clamp(from.width / to.width, 0.14, 1.5);
    const sy = clamp(from.height / to.height, 0.08, 1.5);

    runWaapi(
      dialog,
      [
        { transform: `translate(${dx}px, ${dy}px) scale(${sx}, ${sy})` },
        { transform: 'translate(0px, 0px) scale(1, 1)' },
      ],
      { duration: 220, easing: springEasing() },
    );
    runWaapi(
      dialog,
      [{ opacity: 0.8 }, { opacity: 1 }],
      { duration: 120, easing: 'ease-out' },
    );
  } else {
    runWaapi(
      dialog,
      [
        { transform: 'translateY(8px) scale(0.94)' },
        { transform: 'translateY(0px) scale(1)' },
      ],
      { duration: 200, easing: springEasing() },
    );
    runWaapi(
      dialog,
      [{ opacity: 0 }, { opacity: 1 }],
      { duration: 110, easing: 'ease-out' },
    );
  }

  for (const el of contentEls) {
    if (!el) continue;
    runWaapi(
      el,
      [
        { opacity: 0, transform: 'translateY(-3px)' },
        { opacity: 1, transform: 'translateY(0px)' },
      ],
      {
        duration: 140,
        delay: from ? 35 : 10,
        easing: 'cubic-bezier(0.22, 1, 0.36, 1)',
        fill: 'backwards',
      },
    );
  }

  onOpened?.();
}

/**
 * Close an open `<dialog>` IMMEDIATELY (zero click-lock on the page behind it)
 * while playing a non-interactive top-layer ghost shrink back into `anchor`.
 */
export function closeDialogMorph({
  dialog, anchor, restoreFocus = true, instant = false, onClosed,
}) {
  if (!dialog.open) return;

  cleanupGhost(dialog);
  stopActive(dialog);
  clearTransformStyles(dialog);

  const shouldAnimate = !instant && !prefersReducedMotion();
  const to = shouldAnimate ? liveRect(dialog) : null;
  const from = shouldAnimate ? liveRect(anchor) : null;

  let ghost = null;
  let scrim = null;
  let cleaned = false;

  if (shouldAnimate && to) {
    scrim = document.createElement('div');
    scrim.className = 'morph-scrim';
    scrim.setAttribute('popover', 'manual');
    scrim.setAttribute('aria-hidden', 'true');

    ghost = document.createElement('div');
    ghost.className = `${dialog.className} morph-ghost`;
    ghost.setAttribute('popover', 'manual');
    ghost.setAttribute('aria-hidden', 'true');
    ghost.inert = true;
    ghost.style.left = `${to.left}px`;
    ghost.style.top = `${to.top}px`;
    ghost.style.width = `${to.width}px`;
    ghost.style.height = `${to.height}px`;
    ghost.style.display = 'flex';
    ghost.style.flexDirection = 'column';
    for (const child of dialog.children) {
      const clone = child.cloneNode(true);
      if (clone.removeAttribute) clone.removeAttribute('id');
      clone.querySelectorAll?.('[id]').forEach(n => n.removeAttribute('id'));
      ghost.appendChild(clone);
    }

    document.body.append(scrim, ghost);
    try { scrim.showPopover?.(); } catch { /* ignore */ }
    try { ghost.showPopover?.(); } catch { /* ignore */ }
  }

  // Release the modal top layer immediately so triggers and controls stay clickable.
  dialog.removeAttribute('data-closing');
  anchor?.classList.remove('is-expanded');
  dialog.close();
  if (restoreFocus) anchor?.focus?.({ preventScroll: true });
  onClosed?.();

  if (!ghost || !scrim) return;

  const cleanup = () => {
    if (cleaned) return;
    cleaned = true;
    activeGhostCleanups.delete(dialog);
    stopActive(scrim);
    stopActive(ghost);
    scrim.remove();
    ghost.remove();
  };
  activeGhostCleanups.set(dialog, cleanup);

  const tracked = [];
  const scrimAnim = runWaapi(
    scrim,
    [{ opacity: 1 }, { opacity: 0 }],
    { duration: 140, easing: 'ease-out', fill: 'forwards' },
  );
  if (scrimAnim?.finished) tracked.push(scrimAnim.finished);

  for (const child of ghost.children) {
    runWaapi(
      child,
      [
        { opacity: 1, transform: 'translateY(0px)' },
        { opacity: 0, transform: 'translateY(-3px)' },
      ],
      { duration: 80, easing: 'ease-in', fill: 'forwards' },
    );
  }

  if (from) {
    const dx = (from.left + from.width / 2) - (to.left + to.width / 2);
    const dy = (from.top + from.height / 2) - (to.top + to.height / 2);
    const sx = clamp(from.width / to.width, 0.14, 1.5);
    const sy = clamp(from.height / to.height, 0.08, 1.5);

    const ghostMove = runWaapi(
      ghost,
      [
        { transform: 'translate(0px, 0px) scale(1, 1)' },
        { transform: `translate(${dx}px, ${dy}px) scale(${sx}, ${sy})` },
      ],
      { duration: 160, easing: 'cubic-bezier(0.22, 1, 0.36, 1)', fill: 'forwards' },
    );
    const ghostFade = runWaapi(
      ghost,
      [{ opacity: 1 }, { opacity: 0 }],
      { duration: 160, easing: 'cubic-bezier(0.4, 0, 1, 1)', fill: 'forwards' },
    );
    if (ghostMove?.finished) tracked.push(ghostMove.finished);
    if (ghostFade?.finished) tracked.push(ghostFade.finished);
  } else {
    const ghostAnim = runWaapi(
      ghost,
      [
        { transform: 'translateY(0px) scale(1)', opacity: 1 },
        { transform: 'translateY(6px) scale(0.94)', opacity: 0 },
      ],
      { duration: 140, easing: 'cubic-bezier(0.32, 0, 0.2, 1)', fill: 'forwards' },
    );
    if (ghostAnim?.finished) tracked.push(ghostAnim.finished);
  }

  if (tracked.length === 0) {
    cleanup();
    return;
  }

  Promise.race([
    Promise.allSettled(tracked),
    new Promise(r => setTimeout(r, 240)),
  ]).finally(cleanup);
}

/**
 * Fast directional spring slide-fade when switching main workspace tabs.
 */
export function animateTabEnter(el, direction) {
  if (!el || prefersReducedMotion() || !direction) return;
  stopActive(el);
  clearTransformStyles(el);
  runWaapi(
    el,
    [
      { transform: `translateX(${direction * 12}px)` },
      { transform: 'translateX(0px)' },
    ],
    { duration: 200, easing: springEasing() },
  );
  runWaapi(
    el,
    [{ opacity: 0 }, { opacity: 1 }],
    { duration: 120, easing: 'ease-out' },
  );
}

/**
 * Exit animation for toast banners before DOM removal.
 */
export function animateToastExit(item, onDone) {
  if (!item?.isConnected) return;
  if (prefersReducedMotion()) {
    onDone?.();
    return;
  }
  const anim = runWaapi(
    item,
    [
      { opacity: 1, transform: 'translateY(0px) scale(1)' },
      { opacity: 0, transform: 'translateY(6px) scale(0.96)' },
    ],
    { duration: 120, easing: 'ease-in', fill: 'forwards' },
  );
  if (!anim?.finished) {
    onDone?.();
    return;
  }
  Promise.race([
    anim.finished.catch(() => {}),
    new Promise(r => setTimeout(r, 200)),
  ]).finally(() => onDone?.());
}
