/**
 * TopologyAudit.js — Worker 拓扑审计调度（V-C7 R4）
 *
 * R3 接线问题：
 * - 触发键只有路网引用+场景名：实体流变化（重复/无效实体出现
 *   或消失）不复审，droppedEntities 计数与真实实体表脱节且
 *   永久常驻徽标；路网对象每帧新建（内容相同）则每帧克隆整份
 *   载荷送 Worker，无节流无单飞，审计请求可堆积。
 * - Worker 超时走 fallbackToSync 主线程重算整份载荷：超时恰因
 *   载荷大/Worker 卡死，主线程再算一遍是最差时机（见
 *   WorkerBridge syncFallback:'unsupported'）。
 *
 * R4 调度口径：
 * - 内容键：场景名 + 路网内容 hash（roadNetworkHash 缓存命中
 *   廉价）+ 实体签名 hash（type/id/量化坐标，ego 不入表与
 *   processTopologyPayload 去重口径一致）。内容不变不重审，
 *   实体变化必复审。
 * - 单飞合并：在途审计未回时新内容只保留最新一份待审，回来
 *   后若待审内容键不同于刚审完的，立即补审最新（不排队堆积、
 *   不丢最新状态）。
 * - 节流：两次审计发起间隔下限（默认 1s），节流窗内新内容
 *   合并待审、窗到自动补发（定时器注入便于单测）。
 * - 周期复审：内容不变但距上次成功审计超过复审周期（默认
 *   20s < 徽标时效窗 30s）时，下一帧数据到达即复审，计数
 *   时效不断档；数据停流则徽标侧过期清零（WorldDiag）。
 * - 失败不伪造：审计失败回调 onError，旧结果时间戳不刷新，
 *   徽标计数按时效窗自然过期，Worker 降级徽标另行明示。
 * - reset：代次作废在途结果、清待审/内容键/节流态，dispose
 *   后旧审计不许写回新实例。R5：旧 promise 落定只许清自己
 *   代次的 inFlight——reset 后新审计已在途时，旧落定无条件
 *   清 inFlight 会放行第三份并行审计（单飞被击穿）且待审
 *   不被补发（旧落定早退不 schedule）。
 */
import { roadNetworkHash } from '../store/SceneStore.js';

export const AUDIT_MIN_INTERVAL_MS = 1000;
export const AUDIT_REVIEW_INTERVAL_MS = 20000;

/** 实体签名 hash：与审计去重同口径（ego 跳过），type/id/量化
 * 坐标入混——重复/无效实体增减、实体挪位都改变签名。 */
export function entitiesSignature(entities) {
  let h1 = 2166136261 >>> 0, h2 = 4242424242 >>> 0;
  const step = (v) => {
    const x = v >>> 0;
    h1 = Math.imul(h1 ^ x, 16777619) >>> 0;
    h2 = Math.imul(h2 ^ (x + 2654435769), 16777619) >>> 0;
    h2 = (h2 ^ (h2 >>> 13)) >>> 0;
  };
  const list = Array.isArray(entities) ? entities : [];
  step(list.length);
  for (const ent of list) {
    if (!ent || typeof ent !== 'object') { step(2147483646); continue; }
    if (ent.type === 'ego') { step(2147483645); continue; }
    const key = String(ent.type || 'car') + ':' +
      (ent.id === null || ent.id === undefined ? '' : String(ent.id));
    step(key.length);
    for (let i = 0; i < key.length; i++) step(key.charCodeAt(i));
    for (const v of [ent.x, ent.y]) {
      step(typeof v === 'number' && Number.isFinite(v)
        ? Math.round(v * 100) : 2147483647);
    }
  }
  return 'ent_' + h1.toString(16).padStart(8, '0') +
    h2.toString(16).padStart(8, '0');
}

/** 审计内容键：场景 + 路网内容 hash + 实体签名。 */
export function auditContentKey(scenario, roadNetwork, entities) {
  return String(scenario || '') + '|' +
    (roadNetwork ? roadNetworkHash(roadNetwork) : '') + '|' +
    entitiesSignature(entities);
}

/**
 * @param {object} deps
 * @param {(payload:object)=>Promise<object>} deps.process 审计执行
 *   （main 传 processTopologyAsync + syncFallback:'unsupported'）
 * @param {(result:object, meta:object)=>void} deps.onResult
 * @param {(err:Error, meta:object)=>void} [deps.onError]
 * @param {()=>number} [deps.now]
 * @param {(fn:Function, ms:number)=>any} [deps.setTimer]
 * @param {(id:any)=>void} [deps.clearTimer]
 * @param {number} [deps.minIntervalMs]
 * @param {number} [deps.reviewIntervalMs]
 */
export function createTopologyAuditScheduler(deps = {}) {
  const processFn = deps.process;
  const onResult = deps.onResult || (() => {});
  const onError = deps.onError || (() => {});
  const now = deps.now || (() => Date.now());
  const setTimer = deps.setTimer || ((fn, ms) => setTimeout(fn, ms));
  const clearTimer = deps.clearTimer || ((id) => clearTimeout(id));
  const minIntervalMs = Number.isFinite(deps.minIntervalMs)
    ? deps.minIntervalMs : AUDIT_MIN_INTERVAL_MS;
  const reviewIntervalMs = Number.isFinite(deps.reviewIntervalMs)
    ? deps.reviewIntervalMs : AUDIT_REVIEW_INTERVAL_MS;

  let generation = 0;
  let inFlight = false;
  let flightGen = -1; // 当前在途审计所属代次
  let pending = null;      // {key, payload, meta} 合并待审（只留最新）
  let lastKey = '';        // 最近成功审计内容键
  let lastStartedAt = -Infinity;
  let lastSuccessAt = -Infinity;
  let timer = null;

  function schedulePending() {
    if (timer !== null || !pending || inFlight) return;
    const wait = Math.max(0, lastStartedAt + minIntervalMs - now());
    if (wait <= 0) { launch(); return; }
    const gen = generation;
    timer = setTimer(() => {
      timer = null;
      if (gen !== generation) return; // reset 后旧定时器不许发新代次待审
      launch();
    }, wait);
  }

  function launch() {
    if (inFlight || !pending) return;
    const job = pending;
    pending = null;
    inFlight = true;
    lastStartedAt = now();
    const gen = generation;
    flightGen = gen;
    /* 只清自己代次的 inFlight：reset 后新审计在途时旧落定
     * 不许误清（单飞击穿），且仍要 schedulePending 补发待审。 */
    const settleFlight = () => {
      if (flightGen === gen) { inFlight = false; flightGen = -1; }
    };
    let result;
    try {
      result = processFn(job.payload);
    } catch (err) {
      settleFlight();
      if (gen === generation) onError(err, job.meta);
      schedulePending();
      return;
    }
    Promise.resolve(result).then((res) => {
      settleFlight();
      if (gen !== generation) { schedulePending(); return; } // 旧结果作废
      lastKey = job.key;
      lastSuccessAt = now();
      onResult(res, job.meta);
      /* 待审内容与刚审完不同才补审；相同则丢弃（已覆盖）。 */
      if (pending && pending.key === lastKey &&
          now() - lastSuccessAt < reviewIntervalMs) pending = null;
      schedulePending();
    }, (err) => {
      settleFlight();
      if (gen !== generation) { schedulePending(); return; }
      onError(err, job.meta);
      /* 失败不刷新 lastKey/lastSuccessAt：同内容下帧可重试，
       * 但受节流下限约束不刷屏；待审保留最新。 */
      schedulePending();
    });
  }

  /**
   * 提交一帧审计候选。force=true（半开恢复验证）绕过内容键与
   * 复审周期，但仍单飞+节流合并。
   * @returns {boolean} 是否受理（内容未变且未到复审期返回 false）
   */
  function submit(key, payload, meta = {}, force = false) {
    if (!force && key === lastKey && !pending &&
        now() - lastSuccessAt < reviewIntervalMs) return false;
    if (!force && pending && pending.key === key) return true; // 已合并
    pending = { key, payload, meta };
    schedulePending();
    return true;
  }

  function reset() {
    generation++;
    inFlight = false;
    flightGen = -1;
    pending = null;
    lastKey = '';
    lastStartedAt = -Infinity;
    lastSuccessAt = -Infinity;
    if (timer !== null) { clearTimer(timer); timer = null; }
  }

  return {
    submit,
    reset,
    get inFlight() { return inFlight; },
    get hasPending() { return !!pending; },
    get lastSuccessAt() { return lastSuccessAt; },
  };
}
