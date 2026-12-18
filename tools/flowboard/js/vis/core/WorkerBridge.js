/**
 * WorkerBridge.js — Manager for background Web Worker data parsing
 *
 * Bridges the main 3D visualization thread with TopologyWorker.
 * If Web Worker is not available (Node.js test environments or file:// restrictions),
 * transparently executes synchronous in-thread processing with zero interface difference
 * (同一 processTopologyPayload 纯函数，契约见 TopologyWorker.js 文件头）。
 *
 * 失败口径（V-C7，旧实现三处永久挂起/泄漏）：
 *   - 每请求超时（默认 3000ms）：reject code=WORKER_TIMEOUT，pending 清理，
 *     迟到响应按未知 id 忽略；worker 不杀（可能只是慢），后续请求照常。
 *   - worker onerror/onmessageerror：全部 pending reject（code=WORKER_ERROR）
 *     并降级同步路径，不再只打 warn 让 Promise 挂死。
 *   - postMessage 抛错（不可克隆载荷等）：该请求 reject + 降级。
 *   - init 幂等：重复 init 不再新建 worker 泄漏旧的。
 *   - terminateWorkerBridge()：reject 全部 pending、terminate、复位状态，
 *     切场景/卸载/单测隔离用；之后可重新 init。
 */

import { processTopologyPayload } from '../worker/TopologyWorker.js';

let _worker = null;
let _msgId = 0;
const _pendingCallbacks = new Map(); // id -> {resolve, reject, timer}
let _workerSupported = null;

export const WORKER_TIMEOUT_MS = 3000;

function _rejectAllPending(code, message) {
  for (const [, cb] of _pendingCallbacks) {
    if (cb.timer) clearTimeout(cb.timer);
    const err = new Error(message);
    err.code = code;
    cb.reject(err);
  }
  _pendingCallbacks.clear();
}

export function initWorkerBridge() {
  if (_worker) { _workerSupported = true; return true; }
  const g = typeof globalThis !== 'undefined' ? globalThis : null;
  if (!g || typeof g.Worker === 'undefined' || typeof g.URL === 'undefined') {
    _workerSupported = false;
    return false;
  }

  try {
    const workerUrl = new g.URL('../worker/TopologyWorker.js', import.meta.url);
    const worker = new g.Worker(workerUrl, { type: 'module' });
    worker.onmessage = function(e) {
      const data = (e && e.data) || {};
      const { id, success, result, error, code } = data;
      const cb = _pendingCallbacks.get(id);
      if (!cb) return; // 超时后迟到 / 未知 id：忽略，不误resolve 他人
      _pendingCallbacks.delete(id);
      if (cb.timer) clearTimeout(cb.timer);
      if (success) cb.resolve(result);
      else {
        const err = new Error(error || 'Worker error');
        err.code = code || 'WORKER_ERROR';
        cb.reject(err);
      }
    };
    const onWorkerFailure = function(err) {
      console.warn('[WorkerBridge] Web Worker error, falling back to sync processing:', err);
      _workerSupported = false;
      if (_worker === worker) _worker = null;
      _rejectAllPending('WORKER_ERROR', 'Web Worker failed; pending topology requests rejected');
      try { worker.terminate(); } catch { /* 已死 worker 的 terminate 失败无碍 */ }
    };
    worker.onerror = onWorkerFailure;
    worker.onmessageerror = onWorkerFailure;
    _worker = worker;
    _workerSupported = true;
    return true;
  } catch (e) {
    console.warn('[WorkerBridge] Web Worker unavailable (using sync fallback):', e.message);
    _worker = null;
    _workerSupported = false;
    return false;
  }
}

export function isWorkerSupported() {
  if (_workerSupported === null) {
    initWorkerBridge();
  }
  return !!_workerSupported && !!_worker;
}

/** 终止 worker 并清理全部 pending（reject code=WORKER_TERMINATED）。 */
export function terminateWorkerBridge() {
  const worker = _worker;
  _worker = null;
  _workerSupported = null;
  _rejectAllPending('WORKER_TERMINATED', 'Web Worker terminated');
  if (worker) {
    try { worker.terminate(); } catch { /* 同上 */ }
  }
}

/** 当前挂起请求数（诊断/测试：超时与终止后应回 0，不泄漏）。 */
export function getPendingWorkerCount() {
  return _pendingCallbacks.size;
}

/**
 * 异步处理拓扑载荷。opts.timeoutMs 覆盖默认超时（<=0 表示用默认）；
 * opts.fallbackToSync=true 时 worker 失败/超时改走同步同契约处理，
 * 而不是 reject（调用方明确选择降级，不静默）。
 */
export function processTopologyAsync(payload, opts = {}) {
  if (!isWorkerSupported()) {
    return Promise.resolve(syncProcessTopology(payload));
  }
  const timeoutMs = (opts && Number.isFinite(opts.timeoutMs) && opts.timeoutMs > 0)
    ? opts.timeoutMs : WORKER_TIMEOUT_MS;
  const worker = _worker;
  const request = new Promise((resolve, reject) => {
    const id = ++_msgId;
    const timer = setTimeout(() => {
      if (_pendingCallbacks.delete(id)) {
        const err = new Error(`Worker topology request timed out after ${timeoutMs}ms`);
        err.code = 'WORKER_TIMEOUT';
        reject(err);
      }
    }, timeoutMs);
    _pendingCallbacks.set(id, { resolve, reject, timer });
    try {
      worker.postMessage({ id, type: 'PROCESS_TOPOLOGY', payload });
    } catch (e) {
      _pendingCallbacks.delete(id);
      clearTimeout(timer);
      _workerSupported = false;
      if (_worker === worker) _worker = null;
      const err = new Error('Worker postMessage failed: ' + ((e && e.message) || e));
      err.code = 'WORKER_POST_FAILED';
      reject(err);
    }
  });
  if (opts && opts.fallbackToSync) {
    return request.catch(() => syncProcessTopology(payload));
  }
  return request;
}

/** 同步兜底：与 worker 路径同一纯函数、同一结果契约（含字符串 JSON 载荷）。 */
export function syncProcessTopology(topoData) {
  let data = topoData;
  if (typeof topoData === 'string') {
    try { data = JSON.parse(topoData); }
    catch (err) {
      return { ok: false, code: 'INVALID_JSON',
               reason: 'Topology payload is not valid JSON: ' + err.message, raw: topoData };
    }
  }
  const result = processTopologyPayload(data);
  if (!result.ok && result.raw === undefined) result.raw = topoData;
  return result;
}
