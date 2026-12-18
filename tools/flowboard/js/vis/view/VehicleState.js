/**
 * VehicleState.js — V-C3 车辆呈现状态（纯函数，零 THREE / 零 DOM 依赖）
 *
 * 单处口径，VehicleView 只消费这里的结果：
 *  1. 模型状态：idle/loading/ready/degraded/failed —— 加载中与失败必须
 *     显式呈现，禁止静默退化成蓝方块还装作正常（盘点 D9）。
 *  2. 新鲜度五态（F0-C3）：live/demo 才允许车辆动画“活着”；stale /
 *     disconnected / unknown 时冻结闪烁与车轮动画、灯光降级为最后已知
 *     状态的静态呈现，不假活。demo 是诚实标注的演示数据，允许动画。
 *  3. 姿态钳制：steer/pitch/roll 只接受有限数并钳到物理合理范围，
 *     脏数据（NaN/Inf/天文数字）不许把车翻成陀螺；无数据不编造动画。
 */

export const MODEL_STATUSES = ['idle', 'loading', 'ready', 'degraded', 'failed'];
export const FRESHNESS_STATES = ['live', 'stale', 'disconnected', 'unknown', 'demo'];

/** 前轮转角物理上限（rad）：量产车满舵约 0.58，留余量到 0.65。 */
export const MAX_STEER_RAD = 0.65;
/** 车身俯仰/侧倾上限（rad）：坡道+悬架远小于此，超出即脏数据钳制。 */
export const MAX_PITCH_RAD = 0.45;
export const MAX_ROLL_RAD = 0.45;

function _finiteOr(value, fallback) {
  const n = Number(value);
  return Number.isFinite(n) ? n : fallback;
}

export function clampSteer(steer) {
  const n = _finiteOr(steer, 0);
  return Math.max(-MAX_STEER_RAD, Math.min(MAX_STEER_RAD, n));
}

/** pitch/roll 钳制；非有限数按 0（无数据不编造姿态）。 */
export function clampBodyAttitude(pitch, roll) {
  return {
    pitch: Math.max(-MAX_PITCH_RAD, Math.min(MAX_PITCH_RAD, _finiteOr(pitch, 0))),
    roll: Math.max(-MAX_ROLL_RAD, Math.min(MAX_ROLL_RAD, _finiteOr(roll, 0))),
  };
}

export function normalizeModelStatus(status) {
  return MODEL_STATUSES.includes(status) ? status : 'idle';
}

export function normalizeFreshness(state) {
  return FRESHNESS_STATES.includes(state) ? state : 'unknown';
}

/**
 * 新鲜度来源优先级：store.freshness（显式注入）> body[data-freshness]
 * （F0-C3 app.js 单处写入）> unknown。展厅等无新鲜度判读的页面不传
 * 且 body 无属性时返回 'demo' 需由调用方显式声明 offlineDemo，
 * 不许默认把无判读当 live。
 */
export function resolveFreshness({ storeState, bodyState, offlineDemo } = {}) {
  if (FRESHNESS_STATES.includes(storeState)) return storeState;
  if (FRESHNESS_STATES.includes(bodyState)) return bodyState;
  return offlineDemo ? 'demo' : 'unknown';
}

/**
 * 车辆呈现口径。
 * @param {object} input
 * @param {string} input.modelStatus  ego 模型状态
 * @param {string} input.freshness    新鲜度五态
 * @param {boolean} input.usingFallback 当前是否在用程序化 fallback 车模
 * @returns {{tone:string,label:string,detail:string,showBadge:boolean,
 *   animate:boolean,blink:boolean,dimLights:boolean}}
 *   animate=false：车轮/转向/闪烁全部冻结在最后已知状态；
 *   dimLights=true：灯光只保留静态低亮度最后已知，不闪、不铺光毯假活。
 */
export function vehiclePresentation({ modelStatus, freshness, usingFallback } = {}) {
  const model = normalizeModelStatus(modelStatus);
  const fresh = normalizeFreshness(freshness);
  const liveLike = fresh === 'live' || fresh === 'demo';

  const base = {
    animate: liveLike,
    blink: liveLike,
    dimLights: !liveLike,
  };

  // 模型面问题优先于新鲜度面展示（两者都异常时 detail 合并说明）。
  if (model === 'failed') {
    return {
      ...base, tone: 'crit', showBadge: true,
      label: '车模加载失败 · 程序化降级',
      detail: liveLike
        ? 'glTF 车模不可用，当前为程序化车模（非真实模型）'
        : 'glTF 车模不可用且数据非实时，画面为最后已知状态',
    };
  }
  if (model === 'loading' || model === 'idle') {
    return {
      ...base, tone: 'warn', showBadge: true,
      label: '车模加载中 · 临时降级',
      detail: 'glTF 车模尚未就绪，当前为程序化车模，加载完成后自动切换',
    };
  }
  if (model === 'degraded') {
    return {
      ...base, tone: 'warn', showBadge: true,
      label: '车模降级资产',
      detail: '主车模资产不可用，当前使用备用车模资产',
    };
  }
  if (usingFallback) {
    // 模型 ready 却仍在 fallback（类型无对应资产等）：同样不许静默。
    return {
      ...base, tone: 'warn', showBadge: true,
      label: '程序化车模降级',
      detail: '当前车辆未使用 glTF 车模，为程序化车模',
    };
  }
  if (fresh === 'stale') {
    return {
      ...base, tone: 'warn', showBadge: true,
      label: '车辆数据陈旧 · 已冻结',
      detail: '画面为最后已知状态，车轮/转向/灯光动画已冻结，不代表实时',
    };
  }
  if (fresh === 'disconnected') {
    return {
      ...base, tone: 'crit', showBadge: true,
      label: '车辆数据断连 · 已冻结',
      detail: '与后端断连，画面为最后已知状态，不代表实时',
    };
  }
  if (fresh === 'unknown') {
    return {
      ...base, tone: 'muted', showBadge: true,
      label: '车辆数据校验中',
      detail: '尚未确认数据新鲜度，车辆动画冻结等待判读',
    };
  }
  if (fresh === 'demo') {
    return {
      ...base, tone: 'demo', showBadge: true,
      label: '演示数据 · 非实时车辆',
      detail: '离线/演示场景数据，车辆动画不代表真实仿真状态',
    };
  }
  return {
    ...base, tone: 'ok', showBadge: false,
    label: '', detail: '',
  };
}
