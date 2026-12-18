/**
 * DrivingStatus.js — 驾驶态势 HUD 的纯函数层（无 DOM、无 THREE，可单测）
 *
 * 把 monitor 透传的 metrics（scene / behavior / control_debug / planning_debug）
 * 归约成一个 HUD 视图模型：
 *   - 速度 / 目标速度 / 踏板 / 方向盘
 *   - 行为状态（behavior FSM）中文标签 + 色调
 *   - 控制模式（control→safety 的 raw.mode：MRM / SAFE / MANEUVER …）
 *   - 本车道前车 gap / 接近速度 / TTC 与风险等级
 *   - ODD 环境提示（天气 / 能见度 / 时段）
 *
 * 只做"可观测量的陈述"，不做任何控制决策（前端是纯观察者）。
 * 前车判定沿车头方向投影（与 safety_control 的 min_vehicle_ttc 同一套几何，
 * 掉头返程朝 −x 也成立），方向向量只走 Coord.forwardENU。
 */
import { forwardENU } from '../math/Coord.js';
import { formatDataAge } from '../../freshness.js';

/**
 * 新鲜度五态 → HUD/HMI 共用呈现（F0-C3 口径，单处实现）：
 * live 绿 / stale 琥珀 / disconnected 红 / unknown 灰 / demo 紫。
 * 入参可为状态字符串或 freshness 结果对象 {state, dataAgeSec}；
 * 缺失/未知一律按 unknown（证据不足不报绿），不默认 live。
 * label 是冻结值的就近限定语：非 live 时速度等主读数旁必须可见，
 * 不能只靠远处 pill/诊断芯片暗示。prefix 供绿色语义文案加限定。
 */
export function freshnessPresentation(freshness) {
  const state = typeof freshness === 'string' ? freshness
    : (freshness && typeof freshness.state === 'string' ? freshness.state : '');
  const ageSec = freshness && typeof freshness === 'object' ? freshness.dataAgeSec : null;
  const ageText = formatDataAge(ageSec);
  switch (state) {
    case 'live':
      return { state, label: '实时数据', shortLabel: '', tone: TONE.OK, prefix: '', ageText, lastKnown: false };
    case 'stale':
      return { state, label: '最后已知 · 数据陈旧' + (ageText ? ' ' + ageText : ''),
        shortLabel: '最后已知' + (ageText ? ' · ' + ageText : ''),
        tone: TONE.WARN, prefix: '最后已知·', ageText, lastKnown: true };
    case 'disconnected':
      return { state, label: '最后已知 · 连接断开' + (ageText ? ' ' + ageText : ''),
        shortLabel: '最后已知 · 断连',
        tone: 'crit', prefix: '最后已知·', ageText, lastKnown: true };
    case 'demo':
      return { state, label: '演示数据', shortLabel: '演示数据', tone: 'demo', prefix: '演示·', ageText, lastKnown: false };
    default:
      return { state: 'unknown', label: '数据校验中 · 最后已知', shortLabel: '校验中 · 最后已知',
        tone: 'unknown', prefix: '最后已知·', ageText, lastKnown: true };
  }
}

/** 数值字段诚实读取：缺失/null/空串/非有限 → null，不填假默认值。 */
export function numOrNull(v) {
  if (v === null || v === undefined || v === '' || typeof v === 'boolean') return null;
  const n = Number(v);
  return Number.isFinite(n) ? n : null;
}

/** 色调：HUD 用 CSS class `tone-<tone>` 上色 */
export const TONE = Object.freeze({
  OK: 'ok', INFO: 'info', WARN: 'warn', BAD: 'bad', IDLE: 'idle',
});

/** behavior_planner FSM 状态 → 中文标签 + 色调 */
const BEHAVIOR_LABELS = {
  CRUISE:         ['巡航', TONE.OK],
  FOLLOW:         ['跟车', TONE.INFO],
  LEFT_CHANGE:    ['左变道', TONE.INFO],
  RIGHT_CHANGE:   ['右变道', TONE.INFO],
  OVERTAKE_LEFT:  ['左侧超车', TONE.INFO],
  OVERTAKE_RIGHT: ['右侧超车', TONE.INFO],
  U_TURN:         ['掉头', TONE.INFO],
  UTURN_TRIGGER:  ['准备掉头', TONE.INFO],
  YIELD:          ['让行', TONE.WARN],
  STOP:           ['停车', TONE.WARN],
  BLOCKED:        ['受阻', TONE.WARN],
  LOST_LEAD:      ['前车丢失', TONE.WARN],
  EMERGENCY:      ['紧急', TONE.BAD],
};

export function behaviorInfo(state) {
  const key = typeof state === 'string' ? state.trim().toUpperCase() : '';
  if (!key || key === 'NA') return { key: '', label: '未决策', tone: TONE.IDLE };
  const hit = BEHAVIOR_LABELS[key];
  return hit ? { key, label: hit[0], tone: hit[1] } : { key, label: key, tone: TONE.INFO };
}

/**
 * 控制模式（control/raw_cmd 的 mode 字符串，safety 会追加 "+SAFE" 等后缀）。
 * 按严重度取最高：MRM / DATA_TIMEOUT > SAFE / ROAD_GUARD / BRAKE > MANEUVER > 常规。
 */
export function controlModeInfo(mode, hazard) {
  const m = typeof mode === 'string' ? mode.toUpperCase() : '';
  if (m.includes('MRM'))          return { label: 'MRM 最小风险', tone: TONE.BAD };
  if (m.includes('DATA_TIMEOUT')) return { label: '数据超时', tone: TONE.BAD };
  if (m.includes('SAFE'))         return { label: '安全介入', tone: TONE.WARN };
  if (m.includes('ROAD_GUARD'))   return { label: '路沿保护', tone: TONE.WARN };
  if (m.includes('BRAKE'))        return { label: '制动', tone: TONE.WARN };
  if (m.includes('MANEUVER'))     return { label: '机动执行', tone: TONE.INFO };
  if (hazard)                     return { label: '危险告警', tone: TONE.WARN };
  if (!m || m === 'NONE')         return { label: '—', tone: TONE.IDLE };
  return { label: '轨迹跟随', tone: TONE.OK };
}

/**
 * L3 TOR 接管态势解析：
 * 解析 tor.state:
 *   - "ACTIVE": label "L3 激活", tone TONE.OK
 *   - "TOR_REQUESTED": label "接管请求 (" + countdown_s.toFixed(1) + "s)", tone TONE.BAD
 *   - "DRIVER_TAKEOVER": label "驾驶员接管", tone TONE.INFO
 *   - "MRM": label "MRM 风险减速", tone TONE.BAD
 *   - "READY": label "L3 就绪", tone TONE.IDLE
 *   - "OFF": label "L3 关闭"; 缺失/未知 state: label "L3 未知"（不编造关闭）
 */
export function torInfo(tor) {
  if (!tor || typeof tor !== 'object') {
    /* 无 tor 字段 ≠ L3 已关闭：没数据就说未知，不编造关闭态。 */
    return { state: '', label: 'L3 未知', tone: TONE.IDLE, countdown_s: 0, reason: '', dms: null };
  }
  const state = typeof tor.state === 'string' ? tor.state.trim().toUpperCase() : '';
  const countdown_s = Math.max(0, num(tor.countdown_s, 0));
  const reason = typeof tor.reason === 'string' ? tor.reason : '';
  const dms = tor.dms && typeof tor.dms === 'object' ? tor.dms : null;

  let label = 'L3 未知';
  let tone = TONE.IDLE;

  if (state === 'ACTIVE') {
    label = 'L3 激活';
    tone = TONE.OK;
  } else if (state === 'TOR_REQUESTED') {
    label = '接管请求 (' + countdown_s.toFixed(1) + 's)';
    tone = TONE.BAD;
  } else if (state === 'DRIVER_TAKEOVER') {
    label = '驾驶员接管';
    tone = TONE.INFO;
  } else if (state === 'MRM') {
    label = 'MRM 风险减速';
    tone = TONE.BAD;
  } else if (state === 'READY') {
    label = 'L3 就绪';
    tone = TONE.IDLE;
  } else if (state === 'OFF') {
    label = 'L3 关闭';
    tone = TONE.IDLE;
  } else {
    label = 'L3 未知';
    tone = TONE.IDLE;
  }

  return { state, label, tone, countdown_s, reason, dms };
}

function num(v, fallback) {
  if (v === null || v === undefined || v === '') return fallback;
  const n = Number(v);
  return Number.isFinite(n) ? n : fallback;
}

/**
 * 本车道前车：沿车头方向投影，取 ahead>0 且 |lat| < 半车道宽 的最近者。
 * gap = 车头到车尾的净距（中心距 − 两半车长）。TTC 只在接近（closing>0）时有限。
 *
 * @returns {null | {id, type, gap, closing, ttc, leadSpeed}}
 */
export function findLeadVehicle(ego, entities, opts = {}) {
  if (!ego || !Array.isArray(entities)) return null;
  const ex = num(ego.x, NaN), ey = num(ego.y, NaN);
  if (!Number.isFinite(ex) || !Number.isFinite(ey)) return null;
  const [fx, fy] = forwardENU(num(ego.heading, 0));
  const halfLane = num(opts.laneWidth, 3.5) / 2;
  const horizon = num(opts.horizon, 150);
  const egoHalfLen = num(ego.length, 4.6) / 2;
  const egoAlong = num(ego.vx, NaN) * fx + num(ego.vy, NaN) * fy;
  const egoSpeed = Number.isFinite(egoAlong) ? egoAlong : num(ego.speed, 0);

  let best = null;
  for (const e of entities) {
    if (!e || e === ego || e.type === 'ego') continue;
    const dx = num(e.x, NaN) - ex, dy = num(e.y, NaN) - ey;
    if (!Number.isFinite(dx) || !Number.isFinite(dy)) continue;
    const ahead = dx * fx + dy * fy;
    const lat = -dx * fy + dy * fx;
    if (ahead <= 0 || ahead > horizon || Math.abs(lat) >= halfLane) continue;
    const gap = Math.max(0, ahead - egoHalfLen - num(e.length, 4.6) / 2);
    if (best && gap >= best.gap) continue;
    let along = num(e.vx, NaN) * fx + num(e.vy, NaN) * fy;
    if (!Number.isFinite(along)) {
      const [ox, oy] = forwardENU(num(e.heading, 0));
      along = num(e.speed, 0) * (ox * fx + oy * fy);
    }
    const closing = egoSpeed - along;
    best = {
      id: e.id, type: e.type || 'obstacle', gap, closing, leadSpeed: along,
      ttc: closing > 0.1 ? gap / closing : Infinity,
    };
  }
  return best;
}

/** TTC 风险分级：<1.5s 危险，<3s 注意；净距 <2m 且仍在接近也算危险 */
export function ttcRisk(lead) {
  if (!lead) return { level: 'none', label: '前方畅通', tone: TONE.OK };
  if (lead.ttc < 1.5 || (lead.gap < 2 && lead.closing > 0)) {
    return { level: 'danger', label: '碰撞风险', tone: TONE.BAD };
  }
  if (lead.ttc < 3.0) return { level: 'caution', label: '注意前车', tone: TONE.WARN };
  return { level: 'safe', label: '安全跟随', tone: TONE.OK };
}

const WEATHER_LABELS = {
  clear: ['晴', TONE.OK], cloudy: ['多云', TONE.OK], overcast: ['阴', TONE.OK],
  rain: ['雨', TONE.WARN], snow: ['雪', TONE.BAD], storm: ['雷暴', TONE.BAD],
  fog: ['雾', TONE.BAD], sandstorm: ['沙尘', TONE.BAD],
};
const LIGHTING_LABELS = {
  dawn: ['拂晓', TONE.OK], day: ['白天', TONE.OK], afternoon: ['午后', TONE.OK],
  dusk: ['黄昏', TONE.WARN], night: ['夜间', TONE.WARN],
};
const TONE_RANK = { ok: 0, idle: 0, info: 0, warn: 1, bad: 2 };

const ODD_VIOLATION_LABELS = {
  visibility: '能见度超限',
  loc_diverged: '定位发散',
  loc_untrustworthy: '定位不可信',
  loc_stale: '定位超时',
  route_stale: '路线超时',
  degraded: '系统降级',
  weather: '天气超限',
};

/**
 * ODD 环境提示：
 * 优先消费权威 oddMetric（monitor 透传 metrics.odd）；
 * 若不存在或为空，优雅降级为既有的基于 scene 的推断逻辑。
 */
export function oddInfo(scene, oddMetric) {
  const s = scene || {};
  // 权威 oddMetric 优先
  if (oddMetric && typeof oddMetric === 'object' && Object.keys(oddMetric).length > 0) {
    const items = [];
    const viols = Array.isArray(oddMetric.violations) ? oddMetric.violations : [];
    for (const v of viols) {
      items.push({ label: ODD_VIOLATION_LABELS[v] || String(v), tone: TONE.BAD });
    }

    const vis = num(oddMetric.visibility_m !== undefined ? oddMetric.visibility_m : s.visibility_m, NaN);
    if (Number.isFinite(vis)) {
      const tone = vis < 150 ? TONE.BAD : (vis < 400 ? TONE.WARN : TONE.OK);
      const txt = vis >= 1000 ? (vis / 1000).toFixed(1) + 'km' : Math.round(vis) + 'm';
      items.push({ label: '能见度 ' + txt, tone });
    }

    const wStr = String(oddMetric.weather || s.weather || '').toLowerCase();
    const w = WEATHER_LABELS[wStr];
    if (w && !viols.includes('weather')) {
      items.push({ label: w[0], tone: w[1] });
    }
    const l = LIGHTING_LABELS[String(s.lighting || '').toLowerCase()];
    if (l) items.push({ label: l[0], tone: l[1] });

    /* in_odd 缺失 ≠ 超出：只有显式 false / 有 violations 才判超出，
     * 显式 true 且无 violations 才判域内，其余证据不足报未知。 */
    if (viols.length > 0 || oddMetric.in_odd === false) {
      return { items, tone: TONE.BAD, label: '超出 ODD' };
    }
    if (oddMetric.in_odd === true) {
      return { items, tone: TONE.OK, label: 'ODD 域内' };
    }
    return { items, tone: TONE.IDLE, label: 'ODD 未知' };
  }

  // 优雅降级：基于 scene 粗糙推断
  const items = [];
  const w = WEATHER_LABELS[String(s.weather || '').toLowerCase()];
  if (w) items.push({ label: w[0], tone: w[1] });
  const l = LIGHTING_LABELS[String(s.lighting || '').toLowerCase()];
  if (l) items.push({ label: l[0], tone: l[1] });
  const vis = num(s.visibility_m, NaN);
  if (Number.isFinite(vis)) {
    const tone = vis < 150 ? TONE.BAD : (vis < 400 ? TONE.WARN : TONE.OK);
    const txt = vis >= 1000 ? (vis / 1000).toFixed(1) + 'km' : Math.round(vis) + 'm';
    items.push({ label: '能见度 ' + txt, tone });
  }
  if (items.length === 0) return { items, tone: TONE.IDLE, label: 'ODD 未知' };
  const worst = items.reduce((r, it) => Math.max(r, TONE_RANK[it.tone] || 0), 0);
  if (worst >= 2) return { items, tone: TONE.BAD, label: '超出 ODD' };
  if (worst === 1) return { items, tone: TONE.WARN, label: 'ODD 边缘' };
  return { items, tone: TONE.OK, label: 'ODD 内' };
}

export function l3EventsInfo(eventsRaw) {
  if (!Array.isArray(eventsRaw) || !eventsRaw.length) return [];
  return eventsRaw.map((ev) => {
    if (!ev || typeof ev !== 'object') return null;
    const type = typeof ev.type === 'string' ? ev.type : (ev.event || 'event');
    let label = type;
    let tone = TONE.INFO;
    if (type === 'l3_tor' || type.includes('tor')) {
      label = ev.state ? ('TOR: ' + ev.state) : 'TOR 请求';
      tone = TONE.WARN;
    } else if (type === 'l3_mrm' || type.includes('mrm')) {
      label = 'MRM 减速';
      tone = TONE.BAD;
    } else if (type === 'l3_collision' || type.includes('collision')) {
      label = '碰撞风险';
      tone = TONE.BAD;
    } else if (type === 'road_departure') {
      label = '出路沿';
      tone = TONE.BAD;
    }
    return {
      type,
      label,
      tone,
      t_s: num(ev.t_s, num(ev.t, 0)),
      details: ev,
    };
  }).filter(Boolean);
}

export function deriveP2PStatus(metrics) {
  const m = metrics || {};
  const scene = m.scene || {};
  const ego = scene.ego || {};
  const pd = m.planning_debug || {};
  const fl = m.fusion_localization || {};
  const locMode = typeof fl.loc_mode === 'string' ? fl.loc_mode : '';
  let locLabel = '';
  let locTone = TONE.IDLE;
  if (locMode === 'SLAM_INDOOR') {
    locLabel = 'SLAM 室内定位';
    locTone = TONE.WARN;
  } else if (locMode === 'GNSS_FUSION') {
    locLabel = 'GNSS 融合定位';
    locTone = TONE.OK;
  }

  const parkOut = scene.park_out || {};
  const slots = Array.isArray(scene.parking_slots) ? scene.parking_slots : [];
  const activeScenario = String(pd.active_scenario || pd.scenario || 'LANE_FOLLOW');
  const isP2P = Boolean(parkOut.enabled || slots.length > 0 || activeScenario === 'PARK_OUT');

  let stageIndex = 2;
  let stageLabel = '城市高架';
  if (isP2P) {
    const egoZ = num(ego.z, 0);
    const egoX = num(ego.x, 0);
    const exitX = num(parkOut.exit_x, 38);
    if (activeScenario === 'PARK_OUT' || egoZ < -3.8) {
      stageIndex = 0;
      stageLabel = 'B1 泊出';
    } else if (egoZ < -0.15 || (parkOut.enabled && egoX < exitX + 225)) {
      stageIndex = 1;
      stageLabel = '坡道出库';
    } else if (activeScenario === 'VALET_PARKING' || (slots.length > 0 && egoX > Number(slots[0].x || 0) - 65)) {
      stageIndex = 3;
      stageLabel = '地面寻位泊入';
    } else {
      stageIndex = 2;
      stageLabel = '城市高架';
    }
  }

  const selIdx = num(pd.selected_slot_index, -1);
  let slotText = '';
  if (slots.length > 0) {
    slotText = (selIdx >= 0 && selIdx < slots.length)
      ? `车位 P${selIdx + 1}/${slots.length}`
      : `寻位 ${slots.length} 席`;
  }

  return {
    locMode,
    locLabel,
    locTone,
    isP2P,
    stageIndex,
    stageLabel,
    slotText,
  };
}

/**
 * 前方信号灯状态归约：按 ego 航向挑选前方最近同向信号灯（[-4, 120]m），
 * 带左转箭头相位时同时输出直行↑与左转←的独立倒计时与状态。
 */
export function trafficLightInfo(scene) {
  const s = scene || {};
  const ego = s.ego;
  const rawLights = Array.isArray(s.traffic_lights) && s.traffic_lights.length
    ? s.traffic_lights
    : (Array.isArray(s.entities) ? s.entities.filter((e) => e && (e.type === 'tl' || e.type === 'traffic_light')) : []);
  if (!ego || !rawLights.length) return null;
  const ex = num(ego.x, NaN), ey = num(ego.y, NaN);
  if (!Number.isFinite(ex) || !Number.isFinite(ey)) return null;
  const [fx, fy] = forwardENU(num(ego.heading, 0));

  let best = null;
  for (const tl of rawLights) {
    if (!tl) continue;
    const lx = num(tl.stop_x, num(tl.x, NaN));
    const ly = num(tl.stop_y, num(tl.y, NaN));
    if (!Number.isFinite(lx) || !Number.isFinite(ly)) continue;
    if (Number.isFinite(Number(tl.approach_heading))) {
      const [ax, ay] = forwardENU(Number(tl.approach_heading));
      if (ax * fx + ay * fy < 0.45) continue;
    }
    const dx = lx - ex, dy = ly - ey;
    const ahead = dx * fx + dy * fy;
    const lat = Math.abs(-dx * fy + dy * fx);
    if (ahead < -4.0 || ahead > 120.0 || lat > 14.0) continue;
    if (!best || ahead < best.ahead) best = { tl, ahead };
  }
  if (!best) return null;

  const tl = best.tl;
  const phaseLabel = (st) => (st === 'green' ? '绿' : st === 'yellow' ? '黄' : '红');
  const remStr = (v) => (Number.isFinite(Number(v)) ? `${Math.ceil(Math.max(0, Number(v)))}s` : '');
  const mainSt = String(tl.state || 'red').toLowerCase();
  const mainRem = remStr(tl.remain_s);
  if (tl.has_left_arrow || tl.left_state != null) {
    const leftSt = String(tl.left_state || 'red').toLowerCase();
    const leftRem = remStr(tl.left_remain_s);
    const label = `↑${phaseLabel(mainSt)}${mainRem ? ` ${mainRem}` : ''} · ←${phaseLabel(leftSt)}${leftRem ? ` ${leftRem}` : ''}`;
    let tone = TONE.BAD;
    if (leftSt === 'green' || mainSt === 'green') tone = TONE.OK;
    else if (leftSt === 'yellow' || mainSt === 'yellow') tone = TONE.WARN;
    return {
      visible: true,
      label,
      tone,
      state: mainSt,
      left_state: leftSt,
      ahead_m: best.ahead,
      has_left_arrow: true,
    };
  }
  const label = `信号 ${phaseLabel(mainSt)}${mainRem ? ` ${mainRem}` : ''}`;
  const tone = mainSt === 'green' ? TONE.OK : (mainSt === 'yellow' ? TONE.WARN : TONE.BAD);
  return {
    visible: true,
    label,
    tone,
    state: mainSt,
    left_state: null,
    ahead_m: best.ahead,
    has_left_arrow: false,
  };
}

/**
 * 顶层归约：metrics → HUD 视图模型。缺字段一律降级为 null / '—'，不抛错。
 */
export function computeDrivingStatus(metrics) {
  const m = metrics || {};
  const scene = m.scene || {};
  const ego = scene.ego || null;
  const beh = m.behavior || {};
  const cd = m.control_debug || {};
  const pd = m.planning_debug || {};
  const lane = scene.lane || {};

  const perceived = Array.isArray(scene.perception_entities) && scene.perception_entities.length
    ? scene.perception_entities : null;
  const entities = perceived || (Array.isArray(scene.entities) ? scene.entities : []);
  const laneWidth = num(lane.width, num(beh.lane_width, 3.5));
  const lead = findLeadVehicle(ego, entities, { laneWidth });

  const speed = num(ego && ego.speed, num(cd.speed, null));
  const laneCount = num(beh.lane_count, num(lane.count, 0));
  const committed = num(beh.committed_lane, -1);
  let driverMode = '';
  if (typeof pd.driver_mode === 'string' && pd.driver_mode) driverMode = pd.driver_mode;
  else if (typeof m.driver_mode === 'string') driverMode = m.driver_mode;

  /* M5: 6-DOF 姿态角、路面附着系数、规划场景/阶段与 BEV 感知目标数。
   * 诚实口径：字段缺失一律 null / '--'，不填 μ=1.00、姿态 0°、
   * LANE_FOLLOW·CRUISE 这类假默认值（无数据装有数据是假成功）。 */
  const pitch = numOrNull(ego && ego.pitch);
  const roll = numOrNull(ego && ego.roll);
  const pitchDeg = pitch === null ? null : pitch * 180 / Math.PI;
  const rollDeg = roll === null ? null : roll * 180 / Math.PI;
  const degText = (d) => (d === null ? '--' : (Math.abs(d) < 0.05 ? '+0.0°' : (d > 0 ? '+' : '') + d.toFixed(1) + '°'));
  const attitudeText = `P ${degText(pitchDeg)} · R ${degText(rollDeg)}`;

  const muScale = numOrNull(ego && ego.mu_scale) !== null
    ? numOrNull(ego && ego.mu_scale) : numOrNull(scene && scene.mu_scale);
  const muText = muScale === null ? 'μ=--' : `μ=${muScale.toFixed(2)}`;
  const isSlippery = muScale !== null && muScale < 0.7;

  const activeScenario = (pd && typeof pd.active_scenario === 'string' && pd.active_scenario) || null;
  const activeStage = (pd && typeof pd.active_stage === 'string' && pd.active_stage) || null;
  const scenarioStageText = (activeScenario || activeStage)
    ? `${activeScenario || '--'} · ${activeStage || '--'}` : '--';

  const bevRaw = numOrNull(m.bev && m.bev.count);
  const bevCount = bevRaw !== null && bevRaw >= 0 ? Math.round(bevRaw) : null;
  const bevText = bevCount !== null ? `BEV: ${bevCount}` : '';
  const p2p = deriveP2PStatus(m);

  /* 踏板/方向：缺失为 null（显示层显 -- / 空条），不冒充 0。 */
  const throttleRaw = numOrNull(cd.throttle) !== null ? numOrNull(cd.throttle) : numOrNull(ego && ego.throttle);
  const brakeRaw = numOrNull(cd.brake) !== null ? numOrNull(cd.brake) : numOrNull(ego && ego.brake);
  const steerRaw = numOrNull(cd.steer) !== null ? numOrNull(cd.steer) : numOrNull(ego && ego.steer);

  /* 前车风险诚实分级：没有 ego / 没有任何实体列表时是「未知」，
   * 不是「前方畅通」；有实体面且本车道无前车才报畅通。 */
  const hasEntitySurface = Array.isArray(scene.perception_entities) || Array.isArray(scene.entities);
  const risk = (!ego || !hasEntitySurface)
    ? { level: 'unknown', label: '前车未知', tone: TONE.IDLE }
    : ttcRisk(lead);
  const perceptionSource = perceived ? '感知'
    : (Array.isArray(scene.entities) && scene.entities.length ? '真值' : '未知');

  const hasData = !!(
    (ego && (numOrNull(ego.speed) !== null || numOrNull(ego.x) !== null))
    || (m.behavior && typeof m.behavior.state === 'string' && m.behavior.state)
    || (m.control_debug && (typeof m.control_debug.mode === 'string' && m.control_debug.mode
        || numOrNull(m.control_debug.speed) !== null))
    || (m.tor && typeof m.tor.state === 'string' && m.tor.state)
    || (m.odd && Object.keys(m.odd).length > 0)
    || activeScenario || activeStage
    || (Array.isArray(m.l3_events) && m.l3_events.length > 0));

  return {
    hasData,
    speed,
    speedKmh: speed === null ? null : speed * 3.6,
    cruiseSpeed: num(beh.target_speed, num(pd.command_speed, null)),
    commandSpeed: num(cd.target_speed, null),
    throttle: throttleRaw === null ? null : Math.max(0, Math.min(1, throttleRaw)),
    brake: brakeRaw === null ? null : Math.max(0, Math.min(1, brakeRaw)),
    steerDeg: steerRaw === null ? null : steerRaw * 180 / Math.PI,
    pitchDeg,
    rollDeg,
    attitudeText,
    muScale,
    muText,
    isSlippery,
    activeScenario,
    activeStage,
    scenarioStageText,
    bevCount,
    bevText,
    behavior: behaviorInfo(beh.state),
    control: controlModeInfo(cd.mode, !!cd.hazard),
    driverMode,
    lane: laneCount > 0 && committed >= 0 && committed < laneCount
      ? { index: committed, count: laneCount } : null,
    lead,
    risk,
    perceptionSource,
    trafficLight: trafficLightInfo(scene),
    odd: oddInfo(scene, m.odd),
    tor: torInfo(m.tor),
    l3Events: l3EventsInfo(m.l3_events),
    l3EventsKnown: Array.isArray(m.l3_events),
    p2p,
  };
}
