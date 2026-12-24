// Service worker registration with a prompt-for-update lifecycle.
// Never forces skipWaiting automatically so active upscaling queues are undisturbed;
// reloads only after the user confirms via the localized toaster prompt.

async function defaultLoadRegisterSw() {
  const mod = await import('virtual:pwa-register');
  return mod.registerSW;
}

export async function initPwa({ toast, t, loadRegisterSw = defaultLoadRegisterSw } = {}) {
  if (typeof navigator === 'undefined' || !('serviceWorker' in navigator)) {
    return null;
  }

  let registerSW;
  try {
    registerSW = await loadRegisterSw();
  } catch {
    return null;
  }
  if (typeof registerSW !== 'function') {
    return null;
  }

  let dismissUpdateToast = null;

  const updateSW = registerSW({
    immediate: true,
    onNeedRefresh() {
      if (dismissUpdateToast) {
        dismissUpdateToast();
        dismissUpdateToast = null;
      }
      if (typeof toast !== 'function') return;
      dismissUpdateToast = toast(t('pwa.updateAvailable'), 'info', {
        persistent: true,
        actionLabel: t('pwa.reload'),
        dismissLabel: t('common.close'),
        onAction: () => {
          dismissUpdateToast = null;
          updateSW(true);
        },
      });
    },
    onRegisterError() {
      // Ignore registration errors in restricted/non-secure contexts so boot never fails.
    },
  });

  return updateSW;
}
