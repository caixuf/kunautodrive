/**
 * WorkerBridge.js — Manager for background Web Worker data parsing
 *
 * Bridges the main 3D visualization thread with TopologyWorker.
 * If Web Worker is not available (Node.js test environments or file:// restrictions),
 * transparently executes synchronous in-thread processing with zero interface difference
 * (同一 processTopologyPayload 纯函数，契约见 TopologyWorker.js 文件头）。
 *
 * 失败口径（V-C7，旧实现三处永久挂起/泄漏）：
 *   - 每请求超时（默认 3000ms）：熔断——terminate 卡死 worker、全部
 *     pending reject（code=WORKER_TIMEOUT）、降级同步路径，冷却
 *     30s 后半开重试 init（旧版只拒超时一条，后续请求继续排进
 *     卡死 worker 逐个超时）。
 *   - worker onerror/onmessageerror：全部 pending reject（code=WORKER_ERROR）
 *     并 terminate 降级同步路径，不再只打 warn 让 Promise 挂死。
 *   - postMessage 抛错（不可克隆载荷等）：全部 pending reject
 *     （code=WORKER_POST_FAILED）+ terminate 复位降级（旧版只拒
 *     当前一条，其余 pending 挂到各自超时）。
 *   - 降级状态经 getWorkerBridgeState() 显式可查，诊断徽标消费；
 *     同步兜底与 worker 同一纯函数，结果契约不变。
 *   - init 幂等：重复 init 不再新建 worker 泄漏旧的。
 *   - terminateWorkerBridge()：reject 全部 pending、terminate、复位状态，
 *     切场景/卸载/单测隔离用；之后可重新 init。
 */

import { processTopologyPayload } from '../worker/TopologyWorker.js';

let _worker = null;
let _msgId = 0;
const _pendingCallbacks = new Map(); // id -> {resolve, reject, timer}
let _workerSupported = null;
let _degradedReason = '';    // 最近一次降级原因（''=未降级）
let _degradedUntil = 0;      // 熔断冷却截止（performance.now ms），过后半开重试
let _failureCount = 0;       // 累计失败次数（诊断面）

export const WORKER_TIMEOUT_MS = 3000;
export const WORKER_CIRCUIT_COOLDOWN_MS = 30000;

function _nowMs() {
  return (typeof performance !== 'undefined' && performance.now)
    ? performance.now() : Date.now();
}

/** Worker 桥状态（诊断/徽标/测试）：mode=worker|sync-degraded|sync-unsupported|uninitialized。 */
export function getWorkerBridgeState() {
  /* 徽标常驻（R3）：降级原因在半开重试真正成功一帧前不消失。
   * 旧版冷却一过 mode 就变 sync-unsupported/uninitialized，徽标
   * 先消失、恢复却未验证；init 成功也立即清原因，同样未验证。
   * 现在 degradedReason 只在 worker 成功响应后清（见 onmessage）。 */
  const cooling = !!_degradedReason && _nowMs() < _degradedUntil;
  return {
    mode: _worker ? 'worker'
      : (_degradedReason ? 'sync-degraded'
        : (_workerSupported === false ? 'sync-unsupported' : 'uninitialized')),
    supported: !!_worker,
    degradedReason: _degradedReason,
    recovering: !!_worker && !!_degradedReason, // 半开已拉起、待成功帧验证
    halfOpenReady: !!_degradedReason && !cooling && !_worker,
    failureCount: _failureCount,
    pending: _pendingCallbacks.size,
  };
}
function _unbindWorker(worker) {
  if (!worker) return;
  try { worker.onmessage = null; } catch { /* 只读宿主忽略 */ }
  try { worker.onerror = null; } catch { /* 同上 */ }
  try { worker.onmessageerror = null; } catch { /* 同上 */ }
}

/* 熔断降级：terminate + 全部 pending reject + 冷却。调用方随后走
 * 同步同契约路径（processTopologyAsync 见无 worker 直接同步）。 */
function _tripCircuit(worker, code, message) {
  /* D1 身份校验（R3，R4 补 _worker=null）：旧 worker 的迟到
   * onerror/超时不许误杀新 worker 的 pending/状态，也包括
   * terminate 后 _worker 已为 null 的窗口——旧版守卫要求
   * _worker 非空才校验，null 窗口旧 onerror 仍会熔断记失败、
   * 写降级原因、拒绝（可能已属新一轮的）pending。严格身份：
   * 不是当前实例整件事忽略（terminate 解绑为双保险）。 */
  if (!worker || worker !== _worker) return false;
  _failureCount++;
  _degradedReason = code + ': ' + message;
  _degradedUntil = _nowMs() + WORKER_CIRCUIT_COOLDOWN_MS;
  _workerSupported = false;
  if (_worker === worker) _worker = null;
  _rejectAllPending(code, message);
  if (worker) {
    _unbindWorker(worker);
    try { worker.terminate(); } catch { /* 已死 worker 的 terminate 失败无碍 */ }
  }
  return true;
}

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
  /* 熔断冷却期内不重建（processTopologyAsync 半开逻辑在冷却后调
   * 本函数）；显式调用方（main init/测试）同样受冷却约束，避免
   * 卡死 worker 被反复拉起。terminateWorkerBridge 复位冷却。 */
  if (_degradedReason && _nowMs() < _degradedUntil) return false;
  const g = typeof globalThis !== 'undefined' ? globalThis : null;
  if (!g || typeof g.Worker === 'undefined' || typeof g.URL === 'undefined') {
    _workerSupported = false;
    return false;
  }

  try {
    const workerUrl = new g.URL('../worker/TopologyWorker.js', import.meta.url);
    const worker = new g.Worker(workerUrl, { type: 'module' });
    worker.onmessage = function(e) {
      if (_worker !== worker) return; // 旧 worker 迟到消息不误 resolve
      const data = (e && e.data) || {};
      const { id, success, result, error, code } = data;
      const cb = _pendingCallbacks.get(id);
      if (!cb) return; // 超时后迟到 / 未知 id：忽略，不误resolve 他人
      _pendingCallbacks.delete(id);
      if (cb.timer) clearTimeout(cb.timer);
      if (success) {
        /* 半开恢复验证通过：成功帧到达才清降级原因（徽标消失）。 */
        _degradedReason = '';
        _degradedUntil = 0;
        cb.resolve(result);
      }
      else {
        const err = new Error(error || 'Worker error');
        err.code = code || 'WORKER_ERROR';
        cb.reject(err);
      }
    };
    const onWorkerFailure = function(err) {
      console.warn('[WorkerBridge] Web Worker error, falling back to sync processing:', err);
      _tripCircuit(worker, 'WORKER_ERROR',
        'Web Worker failed; pending topology requests rejected, degraded to sync');
    };
    worker.onerror = onWorkerFailure;
    worker.onmessageerror = onWorkerFailure;
    _worker = worker;
    _workerSupported = true;
    /* 不在此清 _degradedReason：半开拉起 ≠ 恢复，首个成功响应
     * 前徽标常驻「恢复验证中」（getWorkerBridgeState.recovering）。 */
    return true;
  } catch (e) {
    console.warn('[WorkerBridge] Web Worker unavailable (using sync fallback):', e.message);
    _worker = null;
    _workerSupported = false;
    /* init 失败也进冷却：否则半开重试每帧拉起构造抛错的 worker。 */
    if (!_degradedReason) _degradedReason = 'WORKER_INIT_FAILED: ' + e.message;
    _degradedUntil = _nowMs() + WORKER_CIRCUIT_COOLDOWN_MS;
    return false;
  }
}

export function isWorkerSupported() {
  if (!_worker && (_workerSupported === null ||
      (_degradedReason && _nowMs() >= _degradedUntil))) {
    initWorkerBridge(); // 首次或熔断冷却后半开重试
  }
  return !!_workerSupported && !!_worker;
}

/** 终止 worker 并清理全部 pending（reject code=WORKER_TERMINATED）。 */
export function terminateWorkerBridge() {
  const worker = _worker;
  _worker = null;
  _workerSupported = null;
  _degradedReason = '';
  _degradedUntil = 0;
  _rejectAllPending('WORKER_TERMINATED', 'Web Worker terminated');
  if (worker) {
    _unbindWorker(worker); // 解绑：旧 worker 迟到 onerror 不再进桥
    try { worker.terminate(); } catch { /* 同上 */ }
  }
}

/** 当前挂起请求数（诊断/测试：超时与终止后应回 0，不泄漏）。 */
export function getPendingWorkerCount() {
  return _pendingCallbacks.size;
}

/**
 * 异步处理拓扑载荷。opts.timeoutMs 覆盖默认超时（<=0 表示用默认）。
 * 同步兜底口径 opts.syncFallback：
 * - 'always'（或旧 opts.fallbackToSync=true）：worker 失败/超时
 *   改走同步同契约处理而非 reject；
 * - 'unsupported'：仅环境根本不支持 Worker 时同步处理；worker
 *   已拉起但超时/出错则 reject，不在主线程重算整份载荷——超时
 *   恰因载荷大或 Worker 卡死，主线程重算是最差时机（审计路径
 *   用此档，降级由徽标明示、旧审计按时效窗过期）；
 * - 'never'（缺省）：失败一律 reject。
 */
export function processTopologyAsync(payload, opts = {}) {
  const syncFallback = (opts && opts.syncFallback) ||
    (opts && opts.fallbackToSync ? 'always' : 'never');
  if (!isWorkerSupported()) {
    /* 熔断冷却中（worker 曾拉起后超时/出错）：除 'always' 档外
     * 不在主线程重算，reject 明示降级。环境根本不支持或 worker
     * 拉起失败（WORKER_INIT_FAILED，从未运行）才走同步路径。 */
    const degradedCode = _degradedReason.split(':')[0];
    if (syncFallback !== 'always' && degradedCode &&
        degradedCode !== 'WORKER_INIT_FAILED') {
      const err = new Error('Worker degraded: ' + _degradedReason);
      err.code = 'WORKER_DEGRADED';
      return Promise.reject(err);
    }
    return Promise.resolve(syncProcessTopology(payload));
  }
  const timeoutMs = (opts && Number.isFinite(opts.timeoutMs) && opts.timeoutMs > 0)
    ? opts.timeoutMs : WORKER_TIMEOUT_MS;
  const worker = _worker;
  const request = new Promise((resolve, reject) => {
    const id = ++_msgId;
    const timer = setTimeout(() => {
      if (_pendingCallbacks.has(id)) {
        /* 熔断：worker 已卡死（或慢到不可用），terminate 并拒绝
         * 全部 pending，后续请求直接同步降级，不逐个排队超时。 */
        _tripCircuit(worker, 'WORKER_TIMEOUT',
          `Worker topology request timed out after ${timeoutMs}ms; circuit open, degraded to sync`);
      }
    }, timeoutMs);
    _pendingCallbacks.set(id, { resolve, reject, timer });
    try {
      worker.postMessage({ id, type: 'PROCESS_TOPOLOGY', payload });
    } catch (e) {
      _tripCircuit(worker, 'WORKER_POST_FAILED',
        'Worker postMessage failed: ' + ((e && e.message) || e) +
        '; all pending rejected, degraded to sync');
    }
  });
  if (syncFallback === 'always') {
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
