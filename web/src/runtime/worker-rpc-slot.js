// Shared request-response RPC wrapper for dedicated Web Workers.

import { t } from '../i18n/index.js';

export function createAbortError() {
  return new DOMException(t('common.cancelled'), 'AbortError');
}

export class WorkerRpcSlot {
  constructor(worker, onFatalError) {
    this.worker = worker;
    this.pending = new Map();
    this.nextReqId = 1;
    this.terminated = false;

    this.worker.onmessage = (ev) => {
      const data = ev.data || {};
      const entry = this.pending.get(data.reqId);
      if (!entry) return;
      this.pending.delete(data.reqId);
      if (data.type === 'error') {
        entry.reject(new Error(data.message || t('runtime.workerFailed')));
      } else {
        entry.resolve(data);
      }
    };

    const failAll = (msg) => {
      for (const entry of this.pending.values()) {
        entry.reject(new Error(msg));
      }
      this.pending.clear();
      if (typeof onFatalError === 'function') {
        onFatalError(this);
      }
    };

    this.worker.onerror = (err) => {
      failAll(err?.message || t('runtime.workerExited'));
    };

    this.worker.onmessageerror = () => {
      failAll(t('runtime.workerFailed'));
    };
  }

  request(payload, transfer = []) {
    if (this.terminated) {
      return Promise.reject(createAbortError());
    }
    const reqId = this.nextReqId;
    this.nextReqId += 1;
    return new Promise((resolve, reject) => {
      this.pending.set(reqId, { resolve, reject });
      try {
        this.worker.postMessage({ ...payload, reqId }, transfer);
      } catch (err) {
        this.pending.delete(reqId);
        reject(err);
      }
    });
  }

  terminate() {
    if (this.terminated) return;
    this.terminated = true;
    for (const entry of this.pending.values()) {
      entry.reject(createAbortError());
    }
    this.pending.clear();
    this.worker.terminate();
  }
}
