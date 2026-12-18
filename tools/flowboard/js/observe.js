/**
 * observe.js — F1 观察页四组件的纯判读层（无 DOM 依赖）
 *
 * F1-C2 场景视图工具栏 / F1-C5 图层条与小地图 / F1-C6 事故时间线 /
 * F1-C7 游戏接管与车道诊断 HUD 共用这一处口径，app.js 只把结果同步到
 * DOM（按钮 active / aria-pressed / 文案），不许各处自己再判一遍——
 * 工具栏按钮说 BEV、相机实际在尾随这类「假切换」就是多处判读的产物。
 *
 * 原则（与 freshness.js / topology.js 同口径）：
 *  - 严格数字：null / 布尔 / 空串 / 非数字串一律不是数字，不许
 *    Number(null)===0 把「无数据」洗成「0.0 正常」。
 *  - 未知枚举不猜：非法相机/档位/图层/感知源返回 null，调用方保持
 *    现状并显式反馈，不许先把 UI 标成新状态再发现后端没切。
 *  - 新鲜度限定：非 live 时判读文案必须带「最后已知/演示」限定，
 *    不许陈旧数据继续报「居中正常 / 辅助驾驶仅告警」绿字。
 */

import { headingBetweenPoints } from './vis/math/Coord.js';

// ── 严格数字 ──────────────────────────────────────────────────────
export function strictNum(v) {
  if (typeof v === 'number') return Number.isFinite(v) ? v : null;
  if (typeof v === 'string' && v.trim() !== '') {
    var n = Number(v);
    return Number.isFinite(n) ? n : null;
  }
  return null;
}

function isObj(v) { return !!v && typeof v === 'object' && !Array.isArray(v); }

// ── F1-C2：相机 / 场景视图 ────────────────────────────────────────
export var CAMERA_MODES = ['chase', 'top', 'orbit', 'driver', 'front', 'map', 'bev'];
export var CAMERA_LABELS = Object.assign(Object.create(null), {
  chase: '尾随', top: '俯视', orbit: '自由', driver: '第一人称',
  front: '车头', map: '地图', bev: 'BEV',
});

export var CAMERA_SHORTCUT_ORDER = ['chase', 'top', 'driver', 'front', 'map', 'orbit', 'bev'];

export function normalizeCameraMode(mode) {
  return CAMERA_MODES.indexOf(mode) >= 0 ? mode : null;
}

/** 相机模式 → 场景视图分段（BEV 相机即 BEV 视图，其余皆 3D）。 */
export function sceneViewForCamera(mode) {
  return normalizeCameraMode(mode) === 'bev' ? 'bev' : '3d';
}

/**
 * 场景视图分段 → 应切到的相机。切回 3D 时恢复进 BEV 前的相机
 * （last3dCamera），而不是每次都把用户甩回尾随；记录非法时回尾随。
 */
export function cameraForSceneView(view, last3dCamera) {
  if (view === 'bev') return 'bev';
  if (view !== '3d' && view !== '2d') return null;
  var prev = normalizeCameraMode(last3dCamera);
  return (prev && prev !== 'bev') ? prev : 'chase';
}

// ── F1-C2：画质档 ─────────────────────────────────────────────────
export var PERF_TIERS = ['high', 'medium', 'low', 'ultra'];
export var PERF_TIER_LABELS = Object.assign(Object.create(null), {
  high: '极高画质', medium: '均衡画质', low: '极速模式', ultra: '兜底模式',
});

export function normalizePerfTier(tier) {
  return PERF_TIERS.indexOf(tier) >= 0 ? tier : null;
}

/** 档位状态行文案：自动降档必须说清是帧率保护降的，不是用户选的。 */
export function perfTierStatusText(tier, source) {
  var t = normalizePerfTier(tier);
  if (!t) return '';
  var label = PERF_TIER_LABELS[t];
  if (source === 'phm') return '画质已自动降为' + label + '（帧率保护，可手动改回）';
  if (source === 'software') return '软件渲染，已用' + label + '启动（可手动改档）';
  return '画质：' + label;
}

// ── F1-C2：时段 / 天气 ────────────────────────────────────────────
export var ENV_LIGHTING = ['dawn', 'day', 'afternoon', 'dusk', 'night'];
export var ENV_WEATHER = ['clear', 'cloudy', 'overcast', 'rain', 'storm', 'snow', 'fog', 'sandstorm'];
export var ENV_VISIBILITY_M = Object.assign(Object.create(null), {
  clear: 1200, cloudy: 1000, overcast: 600, rain: 220,
  storm: 100, snow: 150, fog: 50, sandstorm: 80,
});
export var ENV_LIGHTING_LABELS = Object.assign(Object.create(null), {
  dawn: '拂晓', day: '正午', afternoon: '午后', dusk: '黄昏', night: '夜晚',
});
export var ENV_WEATHER_LABELS = Object.assign(Object.create(null), {
  clear: '晴朗', cloudy: '多云', overcast: '阴天', rain: '细雨',
  storm: '雷暴', snow: '大雪', fog: '浓雾', sandstorm: '沙尘',
});

/** 校验一对时段/天气选择，非法返回 null（调用方不许假装已生效）。 */
export function normalizeEnvironment(lighting, weather) {
  if (ENV_LIGHTING.indexOf(lighting) < 0) return null;
  if (ENV_WEATHER.indexOf(weather) < 0) return null;
  return {
    lighting: lighting,
    weather: weather,
    visibilityM: ENV_VISIBILITY_M[weather],
    label: ENV_LIGHTING_LABELS[lighting] + ' · ' + ENV_WEATHER_LABELS[weather] +
      ' · 能见度 ' + ENV_VISIBILITY_M[weather] + 'm',
  };
}

// ── F1-C5：图层与感知源 ───────────────────────────────────────────
export var VIS_LAYERS = ['predictions', 'perception', 'corridor', 'buildings'];
export var VIS_LAYER_LABELS = Object.assign(Object.create(null), {
  predictions: '预测流光', perception: '感知点云',
  corridor: '规划走廊', buildings: '城市建筑',
});
export var PERCEPTION_MODES = ['gt', 'perception', 'diff'];
export var PERCEPTION_MODE_LABELS = Object.assign(Object.create(null), {
  gt: 'GT 真值', perception: '感知输出', diff: 'Diff 合并',
});

export function normalizeVisLayer(layer) {
  return VIS_LAYERS.indexOf(layer) >= 0 ? layer : null;
}
export function normalizePerceptionMode(mode) {
  return PERCEPTION_MODES.indexOf(mode) >= 0 ? mode : null;
}

/**
 * 小地图自车状态：位置/朝向必须是真数字才画箭头。缺数据时返回
 * hasEgo=false，调用方画空态文案，不许把车钉在世界原点冒充位置。
 */
export function minimapEgoState(store) {
  var ego = isObj(store) && isObj(store.ego) ? store.ego : null;
  var x = ego ? strictNum(ego.x) : null;
  var y = ego ? strictNum(ego.y) : null;
  var heading = ego ? strictNum(ego.heading) : null;
  return {
    hasEgo: x !== null && y !== null,
    x: x, y: y,
    heading: heading,
    hasHeading: heading !== null,
    /** 车头朝上时正北（ENU +y）在小地图上的方向角（canvas 弧度，
     *  0=向右，顺时针为正）：北向相对车头顺时针转 -heading-90°。 */
    northAngleRad: heading === null ? null : (-heading - Math.PI / 2),
  };
}

/** 小地图实体过滤：坐标非真数字的实体不画（NaN 点会污染整帧路径）。 */
export function minimapEntities(store) {
  var list = isObj(store) && Array.isArray(store.entities) ? store.entities : [];
  var out = [];
  list.forEach(function (e) {
    if (!isObj(e)) return;
    var x = strictNum(e.x), y = strictNum(e.y);
    if (x === null || y === null) return;
    out.push({ x: x, y: y, type: typeof e.type === 'string' ? e.type : '' });
  });
  return out;
}

/** 小地图标签随新鲜度走：陈旧/断连/演示不许只写「地图」装实时。 */
export function minimapLabelText(freshnessState) {
  var base = '小地图 ±120m';
  if (freshnessState === 'stale') return base + ' · 最后已知';
  if (freshnessState === 'disconnected') return base + ' · 已断开';
  if (freshnessState === 'unknown') return base + ' · 校验中';
  if (freshnessState === 'demo') return base + ' · 演示';
  return base;
}

// ── F1-C6：事故时间线 ─────────────────────────────────────────────
var INCIDENT_CATEGORIES = Object.assign(Object.create(null), {
  collision: { label: '碰撞', icon: '💥', tone: 'bad' },
  departure: { label: '出路沿', icon: '🚨', tone: 'bad' },
  tor: { label: 'TOR 接管', icon: '⚡', tone: 'warn' },
  mrm: { label: 'MRM 减速', icon: '🛑', tone: 'bad' },
  other: { label: '事件', icon: '⚠️', tone: 'warn' },
});

export function incidentCategory(type) {
  var t = typeof type === 'string' ? type.toLowerCase() : '';
  if (t.indexOf('collision') >= 0) return 'collision';
  if (t.indexOf('departure') >= 0) return 'departure';
  if (t.indexOf('mrm') >= 0) return 'mrm';
  if (t.indexOf('tor') >= 0) return 'tor';
  return 'other';
}

function incidentEventTime(ev) {
  var t = strictNum(ev.t_s);
  if (t === null) t = strictNum(ev.t);
  if (t === null) t = strictNum(ev.at_s);
  return t;
}

/**
 * 归一化 /api/incident/trace 载荷。脏数据（events 非数组、条目非对象、
 * type 非字符串、verdicts 混入非字符串、时间 NaN）一律降级为可呈现的
 * 空/未知，不许渲染层抛错把整个 updateAll 带崩。
 * 时间口径：事件 t_s 与 timing_samples.t 同为「仿真秒」；轴范围取
 * 样本与事件的并集并外扩，保证每个标记都落在轴内且位置真实。
 */
export function normalizeIncidentTrace(trace) {
  var empty = {
    hasContent: false, hasIncident: false, status: 'pass',
    events: [], verdicts: [], incidentType: null,
    tMin: 0, tMax: 0, span: 1, timeBase: 'relative', firstEventSec: null,
    signature: 'empty',
    primaryVerdict: '', eventCount: 0,
  };
  if (!isObj(trace)) return empty;

  var rawEvents = Array.isArray(trace.events) ? trace.events : [];
  var events = [];
  rawEvents.forEach(function (ev) {
    if (!isObj(ev)) return;
    var type = typeof ev.type === 'string' && ev.type ? ev.type : 'event';
    var cat = incidentCategory(type);
    var meta = INCIDENT_CATEGORIES[cat];
    var t = incidentEventTime(ev);
    events.push({
      type: type,
      category: cat,
      label: meta.label,
      icon: meta.icon,
      tone: meta.tone,
      tSec: t,
      state: typeof ev.state === 'string' ? ev.state : '',
      reason: typeof ev.reason === 'string' ? ev.reason : '',
    });
  });
  // 有时间的按时间升序；无时间的沉底（不许冒充 t=0 的事件）
  events.sort(function (a, b) {
    if (a.tSec === null && b.tSec === null) return 0;
    if (a.tSec === null) return 1;
    if (b.tSec === null) return -1;
    return a.tSec - b.tSec;
  });

  var incident = isObj(trace.incident) ? trace.incident : null;
  var incidentType = incident && typeof incident.type === 'string' ? incident.type : null;
  var verdicts = (Array.isArray(trace.verdicts) ? trace.verdicts : [])
    .filter(function (v) { return typeof v === 'string' && v; });
  var summary = isObj(trace.summary) ? trace.summary : {};
  var hasIncident = !!incident || summary.has_incident === true;
  var status = summary.status === 'fail' ||
    verdicts.some(function (v) { return v.indexOf('❌') >= 0; }) ? 'fail' : 'pass';

  // 时间轴范围：样本 t 是场景内相对秒，事件 t_s 可能是绝对仿真时钟
  // （tor_manager 实测 588444.9s vs 样本 0–8s）。两口径混算会把轴
  // 拉爆、标记全挤右缘。检测到事件时间远在样本范围之外时，轴只按
  // 事件窗口建，展示时间改为相对首事件的 +Xs（timeBase='absolute'）。
  var sampleTimes = [];
  (Array.isArray(trace.timing_samples) ? trace.timing_samples : []).forEach(function (s) {
    var t = isObj(s) ? strictNum(s.t) : null;
    if (t !== null) sampleTimes.push(t);
  });
  var eventTimes = [];
  events.forEach(function (e) { if (e.tSec !== null) eventTimes.push(e.tSec); });
  if (incident) {
    var at = strictNum(incident.at_s);
    if (at !== null) eventTimes.push(at);
  }
  var sampleMax = sampleTimes.length ? Math.max.apply(null, sampleTimes) : null;
  var eventMin = eventTimes.length ? Math.min.apply(null, eventTimes) : null;
  var absoluteClock = sampleMax !== null && eventMin !== null &&
    eventMin > sampleMax + 3600;
  var times = absoluteClock ? eventTimes : sampleTimes.concat(eventTimes);
  var tMin = times.length ? Math.min.apply(null, times) : 0;
  var tMax = times.length ? Math.max.apply(null, times) : 0;
  if (absoluteClock) {
    var pad = Math.max(5, (tMax - tMin) * 0.1);
    tMin -= pad; tMax += pad;
  }
  if (tMax - tMin < 1) { tMax = tMin + 1; } // 单点事件也要有可读的轴

  var primary = verdicts.filter(function (v) { return v.indexOf('❌') >= 0; })[0] ||
    verdicts[0] || '';
  var signature = [incidentType || '', status, events.length]
    .concat(events.map(function (e) {
      return e.type + '@' + (e.tSec === null ? '?' : e.tSec.toFixed(2)) +
        (e.state ? ':' + e.state : '');
    })).join('|');

  return {
    hasContent: events.length > 0 || hasIncident,
    hasIncident: hasIncident,
    status: status,
    events: events,
    verdicts: verdicts,
    incidentType: incidentType,
    tMin: tMin, tMax: tMax, span: tMax - tMin,
    timeBase: absoluteClock ? 'absolute' : 'relative',
    firstEventSec: eventMin,
    signature: signature,
    primaryVerdict: primary,
    eventCount: events.length,
  };
}

/** 事件在时间轴上的百分比位置；无时间返回 null（不画假标记）。 */
export function incidentEventPct(model, ev) {
  if (!model || !ev || ev.tSec === null || ev.tSec === undefined) return null;
  var pct = ((ev.tSec - model.tMin) / model.span) * 100;
  return Math.max(0, Math.min(100, pct));
}

export var INCIDENT_FILTERS = ['all', 'collision', 'departure', 'tor', 'mrm', 'other'];
export function filterIncidentEvents(events, filter) {
  var list = Array.isArray(events) ? events : [];
  if (INCIDENT_FILTERS.indexOf(filter) < 0 || filter === 'all') return list.slice();
  return list.filter(function (e) { return e && e.category === filter; });
}

/** 时间轴刻度文案：仿真秒，明确口径不冒充墙钟。 */
export function incidentAxisLabel(tSec) {
  var t = strictNum(tSec);
  return t === null ? '--' : t.toFixed(1) + 's';
}

/**
 * 事件时间展示：相对口径直接 Xs；绝对仿真时钟口径显示相对首事件
 * 的 +Xs（588444.9s 这种绝对值对判读无意义，间隔才有）。
 */
export function incidentEventTimeLabel(model, ev) {
  if (!ev || ev.tSec === null || ev.tSec === undefined) return '时间未知';
  if (model && model.timeBase === 'absolute' &&
      typeof model.firstEventSec === 'number') {
    return '+' + (ev.tSec - model.firstEventSec).toFixed(1) + 's';
  }
  return ev.tSec.toFixed(1) + 's';
}

// ── F1-C7：车道诊断判读 ───────────────────────────────────────────
var FRESH_PREFIX = Object.assign(Object.create(null), {
  stale: '最后已知 · ', disconnected: '已断开 · 最后已知 · ',
  unknown: '校验中 · ', demo: '演示 · ',
});

export function freshnessPrefix(state) {
  return FRESH_PREFIX[state] || '';
}

function fmtSigned(v, digits) {
  return (v >= 0 ? '+' : '') + v.toFixed(digits === undefined ? 2 : digits);
}

/**
 * 车道诊断四行 + 结论。输入为原始 metrics 切片（planning_debug /
 * lane_match / perceived_lanes / road_network）与新鲜度状态。
 * 结论只陈述可观测事实；关键输入缺失时结论是「数据不足」，绝不
 * 在无定位/无规划时报「居中正常」。
 */
export function evaluateLaneDiag(input) {
  var inp = isObj(input) ? input : {};
  var pd = isObj(inp.planningDebug) ? inp.planningDebug : null;
  var lm = isObj(inp.laneMatch) ? inp.laneMatch : null;
  var pl = isObj(inp.perceivedLanes) ? inp.perceivedLanes : null;
  var rn = isObj(inp.roadNetwork) ? inp.roadNetwork : {};
  var freshness = typeof inp.freshness === 'string' ? inp.freshness : 'unknown';
  var carHalfW = strictNum(inp.carHalfWidthM);
  if (carHalfW === null || carHalfW <= 0) carHalfW = 0.9;

  var tgt = pd ? strictNum(pd.target_lane_offset) : null;
  var egoD = pd ? strictNum(pd.ego_d) : null;
  var laneW = pd ? strictNum(pd.lane_width) : null;
  if (laneW === null || laneW <= 0) laneW = 3.5;
  var residual = (tgt !== null && egoD !== null) ? egoD - tgt : null;

  var hasLaneData = !!(isObj(rn.lane_data) && Object.keys(rn.lane_data).length);
  var edge0 = Array.isArray(rn.edges) && isObj(rn.edges[0]) ? rn.edges[0] : null;
  var nLanes = pd ? strictNum(pd.n_lanes) : null;
  if (nLanes === null && edge0) nLanes = strictNum(edge0.lanes);

  var lmX = lm ? strictNum(lm.x) : null;
  var lmOk = !!(lm && lm.ok !== false && lmX !== null);
  var lmOffset = lmOk ? strictNum(lm.offset) : null;
  var lmRoad = lmOk ? strictNum(lm.road_id) : null;
  var lmLane = lmOk ? strictNum(lm.lane_id) : null;

  var nB = (pl && Array.isArray(pl.boundaries)) ? pl.boundaries.length : 0;

  var rows = {
    ref: tgt !== null ? fmtSigned(tgt) + ' m' : '--',
    lat: residual !== null ? fmtSigned(residual) + ' m' : '--',
    lattice: (hasLaneData ? 'map.json' : '启发式') + ' · ' +
      (nLanes !== null && nLanes > 0 ? Math.round(nLanes) : '?') + ' 车道',
    match: lmOk ? ('road ' + (lmRoad !== null ? Math.round(lmRoad) : '?')) : '无解',
    match2: lmOk
      ? ('lane ' + (lmLane !== null ? Math.round(lmLane) : '?') + ' / ' +
        (lmOffset !== null ? fmtSigned(lmOffset) + ' m' : '--'))
      : '--',
    det: nB > 0 ? (nB + ' 条 · synthetic') : '无数据',
  };

  var verdict, tone;
  var pressLine = lmOffset !== null &&
    Math.abs(lmOffset) > (laneW / 2) - carHalfW;
  if (!pd && !lm && nB === 0) {
    verdict = '等待数据…'; tone = 'idle';
  } else if (pressLine) {
    verdict = '自车压车道线（定位 offset ' + fmtSigned(lmOffset) + ' m）';
    tone = 'bad';
  } else if (residual !== null && Math.abs(residual) > 0.5) {
    verdict = '规划横向未收敛（差 ' + fmtSigned(residual) + ' m）';
    tone = 'warn';
  } else if (!lmOk || residual === null) {
    // 缺权威定位或规划残差：没有证据说居中，只能说数据不足
    var missing = [];
    if (!lmOk) missing.push('权威定位无解');
    if (residual === null) missing.push('规划参考缺失');
    verdict = '数据不足，无法判读居中（' + missing.join(' · ') + '）';
    tone = 'warn';
  } else if (nB === 0) {
    verdict = '车道居中正常 · 感知支路无数据';
    tone = 'ok';
  } else {
    verdict = '居中正常';
    tone = 'ok';
  }
  if (freshness !== 'live' && tone === 'ok') tone = 'warn';
  verdict = freshnessPrefix(freshness) + verdict;

  return { rows: rows, verdict: verdict, tone: tone, laneWidthM: laneW };
}

// ── F1-C7：游戏接管 HUD 判读 ──────────────────────────────────────
function wrapAngle(rad) {
  var a = rad;
  while (a > Math.PI) a -= Math.PI * 2;
  while (a < -Math.PI) a += Math.PI * 2;
  return a;
}

/**
 * 接管 HUD 数值与告警。ego 缺失/非数字时显示 '--' 且告警降级为
 * 「无自车遥测」，不许 0.0 m/s + 绿「仅告警」冒充一切正常。
 */
export function evaluateGameHud(input) {
  var inp = isObj(input) ? input : {};
  var scene = isObj(inp.scene) ? inp.scene : {};
  var ego = isObj(scene.ego) ? scene.ego : null;
  var freshness = typeof inp.freshness === 'string' ? inp.freshness : 'unknown';
  var speed = ego ? strictNum(ego.speed) : null;
  var heading = ego ? strictNum(ego.heading) : null;
  var vx = ego ? strictNum(ego.vx) : null;
  var vy = ego ? strictNum(ego.vy) : null;
  var hasEgo = speed !== null && heading !== null;

  var moving = vx !== null && vy !== null && Math.hypot(vx, vy) > 0.3;
  var motion = moving ? headingBetweenPoints(0, 0, vx, vy) : heading;
  var slipDeg = (hasEgo && motion !== null)
    ? Math.abs(wrapAngle(motion - heading) * 180 / Math.PI) : null;

  var road = isObj(scene.road_network) ? scene.road_network : {};
  var edge = Array.isArray(road.edges) && isObj(road.edges[0]) ? road.edges[0] : null;
  var laneWidth = edge ? strictNum(edge.lane_width) : null;
  if (laneWidth === null || laneWidth <= 0) laneWidth = 3.5;
  var laneOffset = ego ? strictNum(ego.lateral_offset) : null;
  var laneDeparture = false;
  if (laneOffset !== null && speed !== null) {
    var laneIndex = Math.round((Math.abs(laneOffset) - laneWidth * 0.5) / laneWidth);
    var nearestCenter = Math.sign(laneOffset || 1) *
      (Math.max(0, laneIndex) + 0.5) * laneWidth;
    laneDeparture = Math.abs(laneOffset - nearestCenter) >
      laneWidth * 0.5 - 0.25 && speed > 1;
  }

  var traj = Array.isArray(scene.trajectory_path) ? scene.trajectory_path : [];
  var fwd = 0, rev = 0, stop = 0, maxGap = 0, prev = null, valid = 0;
  traj.forEach(function (p) {
    if (!Array.isArray(p)) return;
    var px = strictNum(p[0]), py = strictNum(p[1]), ps = strictNum(p[2]);
    if (px === null || py === null) return;
    valid++;
    if (ps !== null && ps > 0.05) fwd++;
    else if (ps !== null && ps < -0.05) rev++;
    else stop++;
    if (prev) maxGap = Math.max(maxGap, Math.hypot(px - prev[0], py - prev[1]));
    prev = [px, py];
  });

  var alert, alertTone;
  if (!hasEgo) {
    alert = '无自车遥测，接管状态不可判读';
    alertTone = 'warn';
  } else if (laneDeparture) {
    alert = '⚠ 车道偏离预警';
    alertTone = 'warn';
  } else if (moving && slipDeg !== null && slipDeg > 8) {
    alert = '⚠ 车身/移动方向不一致';
    alertTone = 'warn';
  } else if (freshness !== 'live') {
    alert = freshnessPrefix(freshness) + '辅助驾驶仅告警';
    alertTone = 'warn';
  } else {
    alert = '✓ 辅助驾驶仅告警';
    alertTone = 'ok';
  }

  function deg(v) { return v === null ? '--' : (v * 180 / Math.PI).toFixed(1) + '°'; }
  return {
    hasEgo: hasEgo,
    speedText: speed !== null ? speed.toFixed(1) + ' m/s' : '--',
    headingText: deg(heading),
    motionText: deg(motion),
    slipText: slipDeg !== null ? slipDeg.toFixed(1) + '°' : '--',
    trajPointsText: valid + ' / ' + (strictNum(inp.activeTrajCount) || 0),
    trajGearsText: fwd + ' / ' + rev + ' / ' + stop,
    trajGapText: maxGap.toFixed(1) + ' m',
    alert: alert,
    alertTone: alertTone,
    laneDeparture: laneDeparture,
  };
}

/**
 * 接管准入：场景没就绪或数据不是 live（陈旧/断连/演示/校验中）
 * 一律不许进入——对着冻结画面发控制指令是假接管。退出永远允许。
 */
export function gameEntryGate(input) {
  var inp = isObj(input) ? input : {};
  if (inp.sceneReady !== true) {
    return { ok: false, reason: '3D 场景尚未就绪，不能接管' };
  }
  if (inp.freshness !== 'live') {
    var names = Object.assign(Object.create(null), {
      stale: '数据陈旧', disconnected: '连接断开',
      unknown: '数据校验中', demo: '演示模式',
    });
    return {
      ok: false,
      reason: (names[inp.freshness] || '数据状态未知') + '，不能接管（等实时数据）',
    };
  }
  return { ok: true, reason: '' };
}

/** 失焦/切页/关页时必须释放接管（不只是清按键）：控制权交回 ADAS。 */
export function shouldReleaseGameOn(eventType) {
  return eventType === 'blur' || eventType === 'visibilityhidden' ||
    eventType === 'pagehide';
}

// ── 键盘路由（单键单动作，冲突清零的判据表）─────────────────────
/**
 * 全局快捷键路由：一个按键事件最多映射一个动作。
 * 历史冲突（本表即修复口径）：
 *  - T 曾同时折叠 HMI 卡 + 切红绿灯层 → T=红绿灯（侧栏帮助口径），
 *    Shift+T=折叠 HMI。
 *  - L 曾同时切近光灯 + 标签层（标签支路实际不可达）→ 接管中
 *    L=近光灯，非接管 L=标签层。
 *  - R 接管中=挡位、非接管=拓扑复位；F=独占整页、Shift+F=浏览器全屏。
 * 输入区（input/select/textarea/contentEditable）与 Ctrl/Cmd/Alt
 * 组合一律放行（返回 null），不吞浏览器快捷键与打字。
 */
export function resolveShortcut(input) {
  var inp = isObj(input) ? input : {};
  if (inp.ctrlKey || inp.metaKey || inp.altKey) return null;
  var tag = typeof inp.targetTag === 'string' ? inp.targetTag.toUpperCase() : '';
  if (tag === 'INPUT' || tag === 'SELECT' || tag === 'TEXTAREA' ||
      inp.isContentEditable === true) return null;
  var rawKey = typeof inp.key === 'string' ? inp.key : '';
  if (!rawKey) return null;
  var key = rawKey.length === 1 ? rawKey.toLowerCase() : rawKey;
  var game = inp.gameMode === true;

  if (key === 'Escape') return 'escape';
  if (game) {
    if (key === 'r') return 'game-gear';
    if (key === 'w' || key === 'a' || key === 's' || key === 'd' ||
        key === 'ArrowUp' || key === 'ArrowDown' ||
        key === 'ArrowLeft' || key === 'ArrowRight' || key === ' ') {
      return 'game-drive';
    }
    if (key === 'l') return 'game-light-low';
    if (key === 'q') return 'game-light-left';
    if (key === 'e') return 'game-light-right';
    if (key === 'h') return 'game-light-hazard';
  } else if (key === 'r') {
    return 'topo-reset';
  }
  if (key >= '1' && key <= '7') {
    // 1-6 沿用既有映射（3=第一人称 6=自由），7=BEV 为新增
    return 'camera:' + CAMERA_SHORTCUT_ORDER[Number(key) - 1];
  }
  switch (key) {
    case 't': return inp.shiftKey ? 'toggle-hmi' : 'toggle-traffic';
    case 'l': return 'toggle-labels';
    case 'g': return 'toggle-road';
    case 'k': return 'toggle-lane-diag';
    case 'i': return 'toggle-drive-hud';
    case 'p': return 'toggle-perf';
    case 'm': return 'toggle-minimap';
    case 'f': return inp.shiftKey ? 'browser-fullscreen' : 'toggle-fullpage';
    default: return null;
  }
}
