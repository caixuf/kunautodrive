/**
 * VehicleState.js — V-C3 车辆呈现状态（纯函数，零 THREE / 零 DOM 依赖）
 *
 * 单处口径，VehicleView 只消费这里的结果：
 *  1. 模型状态：idle/loading/ready/degraded/failed —— 加载中与失败必须
 *     显式呈现，禁止静默退化成蓝方块还装作正常（盘点 D9）。聚合口径
 *     覆盖全部在场车辆（ego + NPC），非 ego 车型失败同样显式计数披露。
 *  2. 新鲜度五态（F0-C3）：live/demo 才允许车辆动画“活着”；stale /
 *     disconnected / unknown 时位姿同步、车轮/转向/闪烁全部冻结在
 *     最后已知状态，灯光降级为静态低亮度，不假活。demo 是诚实标注的
 *     演示数据，允许动画。
 *  3. 姿态钳制：steer/pitch/roll 只接受有限数并钳到物理合理范围，
 *     脏数据（NaN/Inf/天文数字）不许把车翻成陀螺；无数据不编造动画。
 *     布尔/字符串不强转成数值姿态（true 不等于 1 rad，'0.3' 不是信号）。
 */

export const MODEL_STATUSES = ['idle', 'loading', 'ready', 'degraded', 'failed'];
export const FRESHNESS_STATES = ['live', 'stale', 'disconnected', 'unknown', 'demo'];

/** 前轮转角物理上限（rad）：量产车满舵约 0.58，留余量到 0.65。 */
export const MAX_STEER_RAD = 0.65;
/** 车身俯仰/侧倾上限（rad）：坡道+悬架远小于此，超出即脏数据钳制。 */
export const MAX_PITCH_RAD = 0.45;
export const MAX_ROLL_RAD = 0.45;
/** 冻结态灯光降亮度系数（语义灯/overlay/小蓝灯/后雾灯/氛围灯同口径）。 */
export const FROZEN_DIM_FACTOR = 0.4;

/** 严格有限数：只认 typeof number 的有限值，布尔/字符串/null 一律不强转。 */
export function finiteNumber(value, fallback) {
  return (typeof value === 'number' && Number.isFinite(value)) ? value : fallback;
}

export function clampSteer(steer) {
  const n = finiteNumber(steer, 0);
  return Math.max(-MAX_STEER_RAD, Math.min(MAX_STEER_RAD, n));
}

/** pitch/roll 钳制；非有限数按 0（无数据不编造姿态）。 */
export function clampBodyAttitude(pitch, roll) {
  return {
    pitch: Math.max(-MAX_PITCH_RAD, Math.min(MAX_PITCH_RAD, finiteNumber(pitch, 0))),
    roll: Math.max(-MAX_ROLL_RAD, Math.min(MAX_ROLL_RAD, finiteNumber(roll, 0))),
  };
}

export function normalizeModelStatus(status) {
  return MODEL_STATUSES.includes(status) ? status : 'idle';
}

export function normalizeFreshness(state) {
  return FRESHNESS_STATES.includes(state) ? state : 'unknown';
}

/**
 * 新鲜度来源优先级：body[data-freshness]（F0-C3 app.js 单处写入的
 * DOM 真相）> offlineDemo（展厅页定义上就是演示数据）> store.freshness
 * > unknown。store 默认值是 'live'（SceneStore），若让它盖过展厅
 * demo 声明，离线展厅会被谎报成实时——集成后实测正是如此。
 * 不许默认把无判读当 live。
 */
export function resolveFreshness({ storeState, bodyState, offlineDemo } = {}) {
  if (FRESHNESS_STATES.includes(bodyState)) return bodyState;
  if (offlineDemo) return 'demo';
  if (FRESHNESS_STATES.includes(storeState)) return storeState;
  return 'unknown';
}

/** 新鲜度是否允许位姿/动画推进（live 与诚实标注的 demo）。 */
export function freshnessAnimates(freshness) {
  const fresh = normalizeFreshness(freshness);
  return fresh === 'live' || fresh === 'demo';
}

/**
 * 聚合全部在场车辆的模型状态（H2：非 ego 失败不许静默）。
 * @param {Array<{status:string, usingFallback?:boolean}>} entries
 * @returns {{total:number, idle:number, loading:number, ready:number,
 *   degraded:number, failed:number, fallback:number}}
 *   fallback 只数 ready 却仍在用程序化车模的静默降级（failed/loading
 *   本身已显式披露，不重复计数）。
 */
export function aggregateModelStates(entries) {
  const counts = {
    total: 0, idle: 0, loading: 0, ready: 0, degraded: 0, failed: 0, fallback: 0,
  };
  if (!Array.isArray(entries)) return counts;
  for (const e of entries) {
    if (!e) continue;
    const status = normalizeModelStatus(e.status);
    counts.total++;
    counts[status]++;
    if (status === 'ready' && e.usingFallback === true) counts.fallback++;
  }
  return counts;
}

/**
 * 位姿净化：x/y（或 px/py）只认严格有限数；单轴脏数据保留最后已知
 * 该轴，绝不瞬移原点。两轴都无有效值且无历史时返回 null（调用方
 * 隐藏该车而非摆到原点编造位置）。heading/yaw 同理保留最后已知。
 * @returns {{x:number,y:number,heading:number,z:number,
 *   pitch:number,roll:number,steer:number,parked:boolean}|null}
 */
export function sanitizePose(data, lastPose) {
  if (!data || typeof data !== 'object') return lastPose || null;
  const last = (lastPose && typeof lastPose === 'object') ? lastPose : null;
  const x = finiteNumber(data.x, finiteNumber(data.px, last ? last.x : undefined));
  const y = finiteNumber(data.y, finiteNumber(data.py, last ? last.y : undefined));
  if (x === undefined || y === undefined) return null;
  const heading = finiteNumber(data.heading,
    finiteNumber(data.yaw, last ? last.heading : 0));
  const att = clampBodyAttitude(
    finiteNumber(data.pitch, last ? last.pitch : 0),
    finiteNumber(data.roll, last ? last.roll : 0));
  return {
    x, y, heading,
    z: finiteNumber(data.z, last ? last.z : 0),
    pitch: att.pitch, roll: att.roll,
    steer: finiteNumber(data.steer,
      finiteNumber(data.steerAngle, last ? last.steer : 0)),
    parked: data.parked_fixed === true || data.is_parked === true,
  };
}

const _TONE_RANK = { ok: 0, muted: 1, demo: 1, warn: 2, crit: 3 };

/**
 * 车辆呈现口径。模型面与新鲜度面双异常时双披露（label/detail 合并
 * 全部问题，不互相遮盖）；聚合计数覆盖全部在场车辆。
 * @param {object} input
 * @param {string} [input.modelStatus]  单车模型状态（兼容旧调用）
 * @param {boolean} [input.usingFallback] 单车是否在用程序化 fallback
 * @param {Array} [input.modelStates]   全部在场车辆状态（优先于单车）
 * @param {string} input.freshness      新鲜度五态
 * @returns {{tone:string,label:string,detail:string,showBadge:boolean,
 *   animate:boolean,blink:boolean,dimLights:boolean,poseFrozen:boolean,
 *   counts:object,issues:Array}}
 *   animate/poseFrozen：stale/disconnected/unknown 时位姿同步与
 *   车轮/转向/闪烁全部冻结在最后已知状态；
 *   dimLights=true：灯光只保留静态低亮度最后已知，不闪、不铺光毯假活。
 */
export function vehiclePresentation({ modelStatus, freshness, usingFallback, modelStates } = {}) {
  const fresh = normalizeFreshness(freshness);
  const liveLike = fresh === 'live' || fresh === 'demo';
  const counts = Array.isArray(modelStates)
    ? aggregateModelStates(modelStates)
    : aggregateModelStates([{ status: modelStatus, usingFallback }]);

  const issues = [];
  if (counts.failed > 0) {
    issues.push({
      tone: 'crit',
      label: '车模加载失败 ×' + counts.failed + ' · 程序化降级',
      detail: counts.failed + ' 辆车 glTF 车模不可用，当前为程序化车模（非真实模型）',
    });
  }
  if (counts.loading > 0) {
    issues.push({
      tone: 'warn',
      label: '车模加载中 ×' + counts.loading + ' · 临时降级',
      detail: counts.loading + ' 辆车 glTF 车模尚未就绪，当前为程序化车模，加载完成后自动切换',
    });
  }
  if (counts.idle > 0) {
    issues.push({
      tone: 'warn',
      label: '车模未开始加载 ×' + counts.idle + ' · 临时降级',
      detail: counts.idle + ' 辆车 glTF 车模尚未开始加载，当前为程序化车模',
    });
  }
  if (counts.degraded > 0) {
    issues.push({
      tone: 'warn',
      label: '车模降级资产 ×' + counts.degraded,
      detail: counts.degraded + ' 辆车主车模资产不可用，当前使用备用车模资产',
    });
  }
  if (counts.fallback > 0) {
    issues.push({
      tone: 'warn',
      label: '程序化车模降级 ×' + counts.fallback,
      detail: counts.fallback + ' 辆车未使用 glTF 车模，为程序化车模',
    });
  }
  if (fresh === 'stale') {
    issues.push({
      tone: 'warn',
      label: '车辆数据陈旧 · 已冻结',
      detail: '画面为最后已知状态，位姿/车轮/转向/灯光动画已冻结，不代表实时',
    });
  } else if (fresh === 'disconnected') {
    issues.push({
      tone: 'crit',
      label: '车辆数据断连 · 已冻结',
      detail: '与后端断连，画面为最后已知状态，不代表实时',
    });
  } else if (fresh === 'unknown') {
    issues.push({
      tone: 'muted',
      label: '车辆数据校验中',
      detail: '尚未确认数据新鲜度，车辆位姿与动画冻结等待判读',
    });
  } else if (fresh === 'demo') {
    issues.push({
      tone: 'demo',
      label: '演示数据 · 非实时车辆',
      detail: '离线/演示场景数据，车辆动画不代表真实仿真状态',
    });
  }

  const tone = issues.reduce(
    (worst, i) => (_TONE_RANK[i.tone] > _TONE_RANK[worst] ? i.tone : worst), 'ok');
  return {
    tone,
    showBadge: issues.length > 0,
    label: issues.map((i) => i.label).join(' · '),
    detail: issues.map((i) => i.detail).join('；'),
    issues,
    counts,
    freshness: fresh,
    animate: liveLike,
    blink: liveLike,
    dimLights: !liveLike,
    poseFrozen: !liveLike,
  };
}
