// Motion utilities: backed by `motion` (Framer Motion's vanilla JS engine)
// for snappy physical springs, non-blocking top-layer close morphs, and
// native Web Platform helpers for top-layer exits.

import { animate, stagger } from 'motion';
import { clamp } from './dom.js';

let supportsDisplayTransition;
const activeControls = new WeakMap();
const activeGhostCleanups = new WeakMap();

export function prefersReducedMotion() {
  return window.matchMedia?.('(prefers-reduced-motion: reduce)').matches === true;
}

function stopActive(el) {
  const prev = activeControls.get(el);
  if (prev) {
    try { prev.cancel(); } catch { /* ignore */ }
    activeControls.delete(el);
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

function trackControl(el, ctrl) {
  if (!el || !ctrl) return ctrl;
  activeControls.set(el, ctrl);
  return ctrl;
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
 * Open a modal `<dialog>` with a fast physics-spring shared-element morph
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

    trackControl(dialog, animate(
      dialog,
      {
        x: [dx, 0],
        y: [dy, 0],
        scaleX: [sx, 1],
        scaleY: [sy, 1],
        opacity: [0.8, 1],
      },
      {
        type: 'spring',
        stiffness: 900,
        damping: 44,
        mass: 0.58,
        opacity: { duration: 0.12, ease: 'easeOut' },
      },
    ));
  } else {
    trackControl(dialog, animate(
      dialog,
      {
        scale: [0.94, 1],
        y: [8, 0],
        opacity: [0, 1],
      },
      {
        type: 'spring',
        stiffness: 920,
        damping: 44,
        mass: 0.55,
        opacity: { duration: 0.11, ease: 'easeOut' },
      },
    ));
  }

  for (const el of contentEls) {
    if (!el) continue;
    trackControl(el, animate(
      el,
      { opacity: [0, 1], y: [-3, 0] },
      {
        duration: 0.14,
        delay: from ? 0.035 : 0.01,
        ease: [0.22, 1, 0.36, 1],
      },
    ));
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

  const scrimAnim = animate(
    scrim,
    { opacity: [1, 0] },
    { duration: 0.14, ease: 'easeOut' },
  );

  for (const child of ghost.children) {
    animate(child, { opacity: 0, y: -3 }, { duration: 0.08, ease: 'easeIn' });
  }

  let ghostAnim;
  if (from) {
    const dx = (from.left + from.width / 2) - (to.left + to.width / 2);
    const dy = (from.top + from.height / 2) - (to.top + to.height / 2);
    const sx = clamp(from.width / to.width, 0.14, 1.5);
    const sy = clamp(from.height / to.height, 0.08, 1.5);

    ghostAnim = animate(
      ghost,
      {
        x: [0, dx],
        y: [0, dy],
        scaleX: [1, sx],
        scaleY: [1, sy],
        opacity: [1, 0],
      },
      {
        duration: 0.16,
        ease: [0.22, 1, 0.36, 1],
        opacity: { duration: 0.16, ease: [0.4, 0, 1, 1] },
      },
    );
  } else {
    ghostAnim = animate(
      ghost,
      { scale: [1, 0.94], y: [0, 6], opacity: [1, 0] },
      { duration: 0.14, ease: [0.32, 0, 0.2, 1] },
    );
  }

  Promise.race([
    Promise.allSettled([Promise.resolve(scrimAnim), Promise.resolve(ghostAnim)]),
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
  trackControl(el, animate(
    el,
    { x: [direction * 12, 0], opacity: [0, 1] },
    {
      type: 'spring',
      stiffness: 920,
      damping: 46,
      mass: 0.55,
      opacity: { duration: 0.12, ease: 'easeOut' },
    },
  ));
}

/**
 * Subtle staggered spring cascade for filtered list rows.
 */
export function animateStaggerRows(container, selector) {
  if (!container || prefersReducedMotion()) return;
  const items = [...container.querySelectorAll(selector)].slice(0, 8);
  if (!items.length) return;
  animate(
    items,
    { opacity: [0, 1], y: [4, 0] },
    {
      delay: stagger(0.01),
      type: 'spring',
      stiffness: 900,
      damping: 44,
      mass: 0.55,
      opacity: { duration: 0.12, ease: 'easeOut' },
    },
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
  const ctrl = animate(
    item,
    { opacity: 0, y: 6, scale: 0.96 },
    { duration: 0.12, ease: 'easeIn' },
  );
  Promise.resolve(ctrl).finally(() => onDone?.());
}
