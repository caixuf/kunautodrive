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
  const hit = Object.hasOwn(BEHAVIOR_LABELS, key) ? BEHAVIOR_LABELS[key] : null;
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
 *   - "OFF" 或其他: label "L3 关闭", tone TONE.IDLE
 */
export function torInfo(tor) {
  if (!tor || typeof tor !== 'object') {
    return { state: '', label: 'L3 关闭', tone: TONE.IDLE, countdown_s: 0, reason: '', dms: null };
  }
  const state = typeof tor.state === 'string' ? tor.state.trim().toUpperCase() : '';
  const countdown_s = Math.max(0, num(tor.countdown_s, 0));
  const reason = typeof tor.reason === 'string' ? tor.reason : '';
  const dms = tor.dms && typeof tor.dms === 'object' ? tor.dms : null;

  let label = 'L3 关闭';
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
  } else {
    label = 'L3 关闭';
    tone = TONE.IDLE;
  }

  return { state, label, tone, countdown_s, reason, dms };
}

function num(v, fallback) {
  if (v === null || v === undefined || v === '') return fallback;
  const n = Number(v);
  return Number.isFinite(n) ? n : fallback;
}

/** ego 位姿字段严格数值：字符串坐标不收（数据契约是数值，
 * 字符串说明上游序列化已坏，强转会把坏数据洗成正常位姿）。 */
function strictNum(v) {
  return typeof v === 'number' && Number.isFinite(v) ? v : NaN;
}

/**
 * 本车道前车：沿车头方向投影，取 ahead>0 且 |lat| < 半车道宽 的最近者。
 * gap = 车头到车尾的净距（中心距 − 两半车长）。TTC 只在接近（closing>0）时有限。
 *
 * @returns {null | {id, type, gap, closing, ttc, leadSpeed}}
 */
export function findLeadVehicle(ego, entities, opts = {}) {
  if (!ego || !Array.isArray(entities)) return null;
  const ex = strictNum(ego.x), ey = strictNum(ego.y);
  if (!Number.isFinite(ex) || !Number.isFinite(ey)) return null;
  if (!Number.isFinite(strictNum(ego.heading))) return null;  // 无航向无前方
  const [fx, fy] = forwardENU(ego.heading);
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
  dawn: ['拂晓', TONE.OK], morning: ['清晨', TONE.OK], noon: ['正午', TONE.OK],
  day: ['白天', TONE.OK], afternoon: ['午后', TONE.OK],
  dusk: ['黄昏', TONE.WARN], night: ['夜间', TONE.WARN],
};
/* 查表一律 hasOwn：'constructor' 等原型链键不是标签，旧实现取到
 * Object 构造器后 label=undefined，芯片文案变空/undefined。 */
function _label(table, key) {
  return (typeof key === 'string' && Object.hasOwn(table, key)) ? table[key] : null;
}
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
      items.push({ label: _label(ODD_VIOLATION_LABELS, v) || String(v), tone: TONE.BAD });
    }

    const vis = num(oddMetric.visibility_m !== undefined ? oddMetric.visibility_m : s.visibility_m, NaN);
    if (Number.isFinite(vis)) {
      const tone = vis < 150 ? TONE.BAD : (vis < 400 ? TONE.WARN : TONE.OK);
      const txt = vis >= 1000 ? (vis / 1000).toFixed(1) + 'km' : Math.round(vis) + 'm';
      items.push({ label: '能见度 ' + txt, tone });
    }

    const wStr = String(oddMetric.weather || s.weather || '').toLowerCase();
    const w = _label(WEATHER_LABELS, wStr);
    if (w && !viols.includes('weather')) {
      items.push({ label: w[0], tone: w[1] });
    }
    const l = _label(LIGHTING_LABELS, String(s.lighting || '').toLowerCase());
    if (l) items.push({ label: l[0], tone: l[1] });

    const inOdd = !!oddMetric.in_odd;
    if (inOdd && viols.length === 0) {
      return { items, tone: TONE.OK, label: 'ODD 域内' };
    }
    return { items, tone: TONE.BAD, label: '超出 ODD' };
  }

  // 优雅降级：基于 scene 粗糙推断
  const items = [];
  const w = _label(WEATHER_LABELS, String(s.weather || '').toLowerCase());
  if (w) items.push({ label: w[0], tone: w[1] });
  const l = _label(LIGHTING_LABELS, String(s.lighting || '').toLowerCase());
  if (l) items.push({ label: l[0], tone: l[1] });
  const vis = num(s.visibility_m, NaN);
  if (Number.isFinite(vis)) {
    const tone = vis < 150 ? TONE.BAD : (vis < 400 ? TONE.WARN : TONE.OK);
    const txt = vis >= 1000 ? (vis / 1000).toFixed(1) + 'km' : Math.round(vis) + 'm';
    items.push({ label: '能见度 ' + txt, tone });
  }
  if (items.length === 0) return { items, tone: TONE.IDLE, label: 'ODD 未知' };
  const worst = items.reduce((r, it) => Math.max(r, Object.hasOwn(TONE_RANK, it.tone) ? TONE_RANK[it.tone] : 0), 0);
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
  const ex = strictNum(ego.x), ey = strictNum(ego.y);
  if (!Number.isFinite(ex) || !Number.isFinite(ey)) return null;
  if (!Number.isFinite(strictNum(ego.heading))) return null;  // 无航向无前方
  const [fx, fy] = forwardENU(ego.heading);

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
 * μ 色调纯函数：只收有限数值。未知/非有限/非数值/≤0/>2 一律 idle
 * （不知道附着系数不许报绿；μ>2 物理上不存在，是上游坏数据，
 * 旧实现 μ=999 也报 ok 绿）；<0.7 路面湿滑 warn；其余 ok。
 * app.js 只消费 status.muTone，不再自己用 isSlippery 推 ok 绿。
 */
export const MU_MAX_PLAUSIBLE = 2;
export function muTone(mu) {
  if (typeof mu !== 'number' || !Number.isFinite(mu) ||
      mu <= 0 || mu > MU_MAX_PLAUSIBLE) return TONE.IDLE;
  return mu < 0.7 ? TONE.WARN : TONE.OK;
}

/** 有效 ego：坐标与航向都严格有限数值才有「前方」概念（字符串坐标不收）。 */
export function hasValidEgo(ego) {
  return !!ego && Number.isFinite(strictNum(ego.x)) &&
    Number.isFinite(strictNum(ego.y)) && Number.isFinite(strictNum(ego.heading));
}

const FRESHNESS_STATES = Object.freeze(['live', 'stale', 'disconnected', 'unknown', 'demo']);

/** 新鲜度归一：空/非法一律 unknown（不许默认 live 报绿）。 */
export function normalizeFreshness(freshness) {
  return FRESHNESS_STATES.includes(freshness) ? freshness : 'unknown';
}

/**
 * 新鲜度降级（纯函数）：非 live 时绿色语义（tone ok）一律降级并加
 * 限定前缀，与 HmiModel 同口径（stale/disconnected→最后已知·+warn，
 * unknown→最后已知·+idle，demo→演示·+info）。warn/bad 本就是告警
 * 语义，不因陈旧而洗白或加重。app.js 传真实 freshness 消费本层，
 * 不再外层 _dhFreshLabel 双口径；CSS 只负责整面去饱和转色。
 */
export function applyFreshnessToStatus(status, freshness) {
  const fresh = normalizeFreshness(freshness);
  if (!status || typeof status !== 'object') return { freshness: fresh };
  if (fresh === 'live') return { ...status, freshness: fresh };
  const prefix = fresh === 'demo' ? '演示·' : '最后已知·';
  const tone = fresh === 'unknown' ? TONE.IDLE : fresh === 'demo' ? TONE.INFO : TONE.WARN;
  /* ok 降级转色；info 语义（跟车/机动）同样加最后已知前缀限定，
   * 色调保留 info（陈旧的跟车不是告警，但也不许冒充实时状态）；
   * warn/bad 本就是告警，不洗白也不加重。 */
  const degrade = (item) => {
    if (!item || typeof item.label !== 'string') return item;
    if (item.tone === TONE.OK) return { ...item, label: prefix + item.label, tone };
    if (item.tone === TONE.INFO) {
      return { ...item, label: prefix + item.label,
               tone: fresh === 'unknown' ? TONE.IDLE : item.tone };
    }
    return item;
  };
  const out = {
    ...status,
    freshness: fresh,
    behavior: degrade(status.behavior),
    control: degrade(status.control),
    risk: degrade(status.risk),
    odd: status.odd ? { ...degrade(status.odd),
      items: (status.odd.items || []).map(degrade) } : status.odd,
    tor: degrade(status.tor),
    trafficLight: status.trafficLight ? degrade(status.trafficLight) : status.trafficLight,
  };
  if (status.muTone === TONE.OK) {
    out.muTone = tone;
    if (typeof status.muText === 'string') out.muText = prefix + status.muText;
  }
  return out;
}

/**
 * 顶层归约：metrics → HUD 视图模型。缺字段一律降级为 null / '—'，不抛错。
 * @param {object} [metrics]
 * @param {string} [freshness] live/stale/disconnected/unknown/demo（可选）
 */
export function computeDrivingStatus(metrics, freshness) {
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

  /* M5: 6-DOF 姿态角、路面附着系数、规划场景/阶段与 BEV 感知目标数 */
  const pitch = num(ego && ego.pitch, 0);
  const roll = num(ego && ego.roll, 0);
  const pitchDeg = pitch * 180 / Math.PI;
  const rollDeg = roll * 180 / Math.PI;
  const pitchStr = (pitchDeg >= 0 ? '+' : '') + pitchDeg.toFixed(1) + '°';
  const rollStr = (rollDeg >= 0 ? '+' : '') + rollDeg.toFixed(1) + '°';
  const attitudeText = `P ${pitchStr} · R ${rollStr}`;

  /* μ 只收有限数值：字符串/NaN/缺失一律未知，不许编造 1.00
   * （旧默认把「不知道」显示成「路面良好」并报绿）。 */
  const muRaw = ego && typeof ego.mu_scale === 'number' ? ego.mu_scale
    : (scene && typeof scene.mu_scale === 'number' ? scene.mu_scale : null);
  const muScale = (muRaw !== null && Number.isFinite(muRaw) &&
    muRaw > 0 && muRaw <= MU_MAX_PLAUSIBLE) ? muRaw : null;
  const muText = muScale === null ? 'μ=—' : `μ=${muScale.toFixed(2)}`;
  const muToneValue = muTone(muScale);
  const isSlippery = muToneValue === TONE.WARN;

  const activeScenario = (pd && pd.active_scenario) || 'LANE_FOLLOW';
  const activeStage = (pd && pd.active_stage) || 'CRUISE';
  const scenarioStageText = `${activeScenario} · ${activeStage}`;

  const bevCount = num(m.bev && m.bev.count, null);
  const bevText = bevCount !== null ? `BEV: ${bevCount}` : '';
  const p2p = deriveP2PStatus(m);

  const status = {
    hasData: !!(ego || m.control_debug || m.behavior || m.tor || m.odd || m.l3_events || m.planning_debug),
    speed,
    speedKmh: speed === null ? null : speed * 3.6,
    cruiseSpeed: num(beh.target_speed, num(pd.command_speed, null)),
    commandSpeed: num(cd.target_speed, null),
    throttle: Math.max(0, Math.min(1, num(cd.throttle, num(ego && ego.throttle, 0)))),
    brake: Math.max(0, Math.min(1, num(cd.brake, num(ego && ego.brake, 0)))),
    steerDeg: num(cd.steer, num(ego && ego.steer, 0)) * 180 / Math.PI,
    pitchDeg,
    rollDeg,
    attitudeText,
    muScale,
    muText,
    muTone: muToneValue,
    isSlippery,
    activeScenario,
    activeStage,
    scenarioStageText,
    bevCount,
    bevText,
    behavior: behaviorInfo(beh.state),
    control: controlModeInfo(cd.mode, !!cd.hazard),
    driverMode,
    lane: laneCount > 0 && committed >= 0 ? { index: committed, count: laneCount } : null,
    lead,
    /* 无有效 ego（坐标/航向非有限）时「前方畅通」是编造：没有
     * 自车位姿就没有前方概念，降 idle 未知，不报畅通绿。 */
    risk: hasValidEgo(ego) ? ttcRisk(lead)
      : { level: 'unknown', label: '前方未知', tone: TONE.IDLE },
    perceptionSource: perceived ? '感知' : '真值',
    trafficLight: trafficLightInfo(scene),
    odd: oddInfo(scene, m.odd),
    tor: torInfo(m.tor),
    l3Events: l3EventsInfo(m.l3_events),
    p2p,
  };
  /* freshness 显式传入（含空/非法）按 normalizeFreshness 归一，
   * 空/非法→unknown；完全省略才按 live（HmiModel 等旧调用方，
   * 其自身另做降级）。app.js 已传真实 freshness，不走省略分支。 */
  return arguments.length >= 2
    ? applyFreshnessToStatus(status, freshness)
    : { ...status, freshness: 'live' };
}
