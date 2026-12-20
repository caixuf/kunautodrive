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

import { headingBetweenPoints, forwardENU } from './vis/math/Coord.js';
import { UI, HUD } from './vis/theme/tokens.js';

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

/**
 * 保存档恢复判读（R2）：恢复保存档不得暂停 PHM（否则回访用户自动
 * 降档永久失效）；软件渲染时保存的高/中档不得越保护线（启动已降
 * low，恢复 high 会顶掉帧率保护）。返回 {tier, source, text}，
 * tier=null 表示保持当前档不恢复。
 */
export function perfTierRestoreDecision(savedTier, opts) {
  var o = isObj(opts) ? opts : {};
  var saved = normalizePerfTier(savedTier);
  var current = normalizePerfTier(o.currentTier) || 'medium';
  if (!saved) return { tier: null, source: 'manual', text: '' };
  if (o.softwareRenderer === true && (saved === 'high' || saved === 'medium')) {
    return {
      tier: null, source: 'software',
      text: '软件渲染帧率保护：已保持' + PERF_TIER_LABELS[current] +
        '，未恢复保存的' + PERF_TIER_LABELS[saved] + '（可手动改档）',
    };
  }
  return {
    tier: saved, source: 'manual',
    text: '画质：' + PERF_TIER_LABELS[saved] + '（已恢复保存档，自动降档保护仍开启）',
  };
}

/** 请求序号守卫：快速连改时过期响应不许写状态（环境同步竞态）。 */
export function createSeqGuard() {
  var seq = 0;
  return {
    next: function () { seq += 1; return seq; },
    isCurrent: function (n) { return n === seq; },
    current: function () { return seq; },
  };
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

/** 环境后端读回对账（R3）：POST 200 只证明落盘；GET 读回 lighting/
 *  weather 与请求一致才许说「后端已确认生效」，读回缺失/不一致一律
 *  降级「已提交，未确认生效」，不许把提交冒充生效。 */
export var ENV_SUBMIT_TIMEOUT_MS = 3000;
export var ENV_READBACK_TIMEOUT_MS = 3000;

/** 环境 POST 超时判读（R7）：POST 本身挂起不许徽标永停「提交后端
 *  中…」。超时只证明客户端没等到回包，后端可能已落地也可能没收到，
 *  诚实态是「提交超时，未确认生效」，不许报失败也不许报已确认。 */
export function envSubmitTimeoutDecision(env) {
  return {
    confirmed: false,
    text: '环境 ' + (env ? env.label : '') +
      '（本地已生效，提交超时，未确认生效）',
  };
}

/** 带超时的 fetch（R7 机制，R8 扩到 body）：单个 deadline 覆盖
 *  响应头 + body 消费，定时器不许在响应头到达时就清掉放任
 *  r.json() 裸等（R7 工程必须改：头到 body 挂时环境徽标永停
 *  「提交后端中…」、事故轮询静默死亡）。超时以 TimeoutError
 *  拒绝并 abort 在飞请求；外部 signal（新一轮操作取代旧请求）
 *  以 AbortError 拒绝，两者不许混——超时要落诚实未确认态，
 *  取代要静默让位。迟到响应/body（fetch 忽略 abort 信号晚回）
 *  一律丢弃，不许覆盖超时/新态冒充成功。 */
function fetchConsumeWithTimeout(fetchFn, url, options, timeoutMs, consume) {
  var opts = isObj(options) ? Object.assign({}, options) : {};
  var external = opts.signal || null;
  var ctrl = typeof AbortController !== 'undefined'
    ? new AbortController() : null;
  if (ctrl) opts.signal = ctrl.signal;
  var ms = strictNum(timeoutMs);
  return new Promise(function (resolve, reject) {
    var settled = false;
    var timer = null;
    function cleanup() {
      if (timer) clearTimeout(timer);
      if (external && external.removeEventListener) {
        external.removeEventListener('abort', onExternal);
      }
    }
    function fail(err) {
      if (settled) return;
      settled = true; cleanup(); reject(err);
    }
    function abortInner() {
      if (ctrl) { try { ctrl.abort(); } catch (_) {} }
    }
    function onExternal() {
      abortInner();
      var e = new Error('aborted'); e.name = 'AbortError'; fail(e);
    }
    if (external && external.aborted) { onExternal(); return; }
    if (external && external.addEventListener) {
      external.addEventListener('abort', onExternal);
    }
    if (ms !== null && ms > 0) {
      timer = setTimeout(function () {
        abortInner();
        var e = new Error('fetch timeout ' + ms + 'ms');
        e.name = 'TimeoutError'; e.code = 'FETCH_TIMEOUT'; fail(e);
      }, ms);
    }
    var p;
    try { p = fetchFn(url, opts); } catch (e) { fail(e); return; }
    Promise.resolve(p).then(function (r) {
      if (settled) return;
      // 响应头到达不清定时器（R8）：deadline 继续守 body 消费，
      // consume 完成/失败才 settle，迟到 body 被 settled 丢弃。
      var bodyP;
      try { bodyP = consume(r); } catch (e) { fail(e); return; }
      Promise.resolve(bodyP).then(function (v) {
        if (settled) return;
        settled = true; cleanup(); resolve(v);
      }, fail);
    }, fail);
  });
}

/** 不读 body 内容的调用方（救援/换数据源释放/环境 POST）：仍在
 *  同一 deadline 内把 body 排空才算完成，body 挂起同样超时落
 *  未确认，不许只看响应头就报成功。返回 response 本身，调用方
 *  不许再读 body（已排空）；要 JSON 用 fetchJsonWithTimeout。 */
export function fetchWithTimeout(fetchFn, url, options, timeoutMs) {
  return fetchConsumeWithTimeout(fetchFn, url, options, timeoutMs,
    function (r) {
      if (r && typeof r.text === 'function') {
        return r.text().then(function () { return r; });
      }
      return r;
    });
}

/** 读 JSON 的调用方统一入口（R8）：resolve {response, data}，
 *  deadline 覆盖到 json() 读完为止。非 2xx 且 body 非 JSON 时
 *  data=null（错误页无可用数据，调用方按 !response.ok 走原
 *  失败/回退分支）；2xx body 非 JSON 仍按 r.json() 原语义
 *  拒绝，不许把坏 body 洗成成功。 */
export function fetchJsonWithTimeout(fetchFn, url, options, timeoutMs) {
  return fetchConsumeWithTimeout(fetchFn, url, options, timeoutMs,
    function (r) {
      return r.json().then(function (data) {
        return { response: r, data: data };
      }, function (e) {
        if (r && !r.ok) return { response: r, data: null };
        throw e;
      });
    });
}

/** 事故 trace 守卫（R8）：5s 单 deadline 覆盖响应头+body，
 *  body 挂起也超时，finally 必复位 fetching 与 force 按钮。 */
export var INCIDENT_TRACE_TIMEOUT_MS = 5000;

export function envReadbackDecision(env, payload) {
  var body = isObj(payload) ? payload : {};
  var inner = isObj(body.environment) ? body.environment
    : (isObj(body.data) ? body.data : body);
  var ok = !!env && inner.lighting === env.lighting &&
    inner.weather === env.weather;
  return {
    confirmed: ok,
    text: ok
      ? '环境 ' + env.label + '（后端已确认生效，读回一致）'
      : '环境 ' + (env ? env.label : '') + '（已提交，未确认生效）',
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
/** 小地图符号色单一真相源（R3）：canvas 绘制与 DOM 图例共用，
 *  图例颜色与图内符号不许再各写一份对不上。 */
/* 图例与 canvas 共用单源；色值只从 tokens.js 出（shell token 单源，
 * observe.js 零裸色），此处只做语义映射不抄 hex。 */
export var MINIMAP_COLORS = Object.assign(Object.create(null), {
  ego: UI.success, vehicle: HUD.minimapNpcVehicle, pedestrian: UI.violet,
  other: HUD.minimapNpcOther, north: UI.accentEdgeHl,
});

/** 感知源 radio 方向键落点（R3 roving tabindex）：左右/上下循环，
 *  Home/End 首尾；current 非法时从首个起步。 */
export function nextPerceptionMode(current, key) {
  var idx = PERCEPTION_MODES.indexOf(current);
  if (key === 'Home') return PERCEPTION_MODES[0];
  if (key === 'End') return PERCEPTION_MODES[PERCEPTION_MODES.length - 1];
  if (key === 'ArrowRight' || key === 'ArrowDown') {
    return PERCEPTION_MODES[(idx + 1 + PERCEPTION_MODES.length) %
      PERCEPTION_MODES.length];
  }
  if (key === 'ArrowLeft' || key === 'ArrowUp') {
    return PERCEPTION_MODES[(idx - 1 + PERCEPTION_MODES.length) %
      PERCEPTION_MODES.length];
  }
  return null;
}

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
    /** 车头朝上投影下正北（ENU +y）的 canvas 向量：canvas x 沿车体
     *  右向、y 与车头反向。heading=0（朝东）→ (-1,0) 北在左；
     *  heading=π/2（朝北）→ (0,-1) 北在上。旧公式 -heading-π/2 再
     *  当 ENU 角喂 forwardENU 错了 90°（R2 硬伤）。 */
    northCanvas: heading === null ? null
      : (function () {
          var f = forwardENU(heading);
          return { x: -f[0], y: -f[1] };
        })(),
  };
}

/** 实体类别：真实 type 是 car/suv/truck/pedestrian 等，不许只认
 *  'vehicle' 让车辆点全灰（R2 P1）。 */
export function minimapEntityKind(type) {
  var t = typeof type === 'string' ? type.toLowerCase() : '';
  if (t === 'pedestrian' || t === 'person' || t === 'walker') return 'pedestrian';
  if (['car', 'suv', 'truck', 'vehicle', 'bus', 'van', 'ego'].indexOf(t) >= 0) {
    return 'vehicle';
  }
  return 'other';
}

/** 小地图实体过滤：坐标非真数字的实体不画（NaN 点会污染整帧路径）。 */
export function minimapEntities(store) {
  var list = isObj(store) && Array.isArray(store.entities) ? store.entities : [];
  var out = [];
  list.forEach(function (e) {
    if (!isObj(e)) return;
    var x = strictNum(e.x), y = strictNum(e.y);
    if (x === null || y === null) return;
    out.push({ x: x, y: y, type: typeof e.type === 'string' ? e.type : '',
      kind: minimapEntityKind(e.type) });
  });
  return out;
}

/** 小地图标签随新鲜度走：陈旧/断连/演示不许只写「地图」装实时。
 *  base/suffix 分开暴露（R6）：后缀「最后已知」须整体换行不许
 *  孤字断行（最后已/知），渲染层把 suffix 放 nowrap span。 */
export function minimapLabelParts(freshnessState, rangeM) {
  var r = strictNum(rangeM);
  if (r === null || r <= 0) r = 120;
  // canvas 220×160：纵向半幅 = range，横向半幅 = range×220/160
  var base = '小地图 纵±' + Math.round(r) + ' 横±' + Math.round(r * 1.375) + 'm';
  if (freshnessState === 'live') return { base: base, suffix: '' };
  if (freshnessState === 'stale') return { base: base, suffix: '最后已知' };
  if (freshnessState === 'disconnected') return { base: base, suffix: '已断开' };
  if (freshnessState === 'demo') return { base: base, suffix: '演示' };
  // unknown / undefined / 非法一律带「校验中」限定，不许无限定装实时
  return { base: base, suffix: '校验中' };
}
export function minimapLabelText(freshnessState, rangeM) {
  var parts = minimapLabelParts(freshnessState, rangeM);
  return parts.suffix ? parts.base + ' · ' + parts.suffix : parts.base;
}

/** 图层读回判读：getter 缺失/抛错/返回非布尔 = 未知，不许默认开。 */
export function readbackLayerState(visApp, layer) {
  var key = normalizeVisLayer(layer);
  if (!key || !visApp || typeof visApp.getLayerVisibility !== 'function') {
    return { known: false, on: null };
  }
  var v;
  try { v = visApp.getLayerVisibility(key); } catch (_) {
    return { known: false, on: null };
  }
  return typeof v === 'boolean'
    ? { known: true, on: v } : { known: false, on: null };
}

/** 感知源读回判读：getter 缺失/抛错/非法 = 未知，不许默认 Diff。 */
export function readbackPerceptionState(visApp) {
  if (!visApp || typeof visApp.getPerceptionMode !== 'function') {
    return { known: false, mode: null };
  }
  var v;
  try { v = visApp.getPerceptionMode(); } catch (_) {
    return { known: false, mode: null };
  }
  var m = normalizePerceptionMode(v);
  return m ? { known: true, mode: m } : { known: false, mode: null };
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
  // 词界判读：monitor/restore/torque 含 tor 子串不许误判 TOR（R2 P1）
  var tokens = (typeof type === 'string' ? type.toLowerCase() : '')
    .split(/[^a-z0-9]+/).filter(Boolean);
  function has() {
    for (var i = 0; i < arguments.length; i++) {
      if (tokens.indexOf(arguments[i]) >= 0) return true;
    }
    return false;
  }
  if (has('collision', 'crash')) return 'collision';
  if (has('departure', 'offroad')) return 'departure';
  if (has('mrm')) return 'mrm';
  if (has('tor', 'takeover')) return 'tor';
  return 'other';
}

var INCIDENT_SEVERITY = Object.assign(Object.create(null), {
  collision: 4, departure: 3, mrm: 3, tor: 2, other: 1,
});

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
 *
 * 时间口径（R2 逐事件判读，旧版只看 eventMin 被混钟载荷绕过）：
 *  - timing_samples.t 是场景内相对秒，定义相对窗口。
 *  - 事件逐个分类：落在相对窗口 +300s 容差内 = relative；远超 =
 *    absolute（绝对仿真时钟，如 tor t_s=588444.9）。容差 300s：场景
 *    事件晚于最后样本几分钟仍可信为相对，晚几千秒必是另一口径。
 *  - 无样本时逐事件判：>86400s（一天）/<-300s 判 absolute，相对
 *    量级事件后出现 >3600s 断层时断层以上整组判 absolute（R4，
 *    旧版 eventMin 一刀切被相对+绝对同现绕过）；否则 relative
 *    且轴从事件窗口建（不从 0 拉爆）。
 *  - displaySec 是上轴坐标：relative 事件用原秒；absolute 组保间隔
 *    平移到相对窗口之后（mixed）或相对首事件（纯 absolute），标记
 *    永远落轴内且组内间隔真实；跨口径间隔不冒充真实（轴中标明）。
 *  - incident.at_s 不并入轴（口径不明会拉爆），只暴露字段。
 */
export function normalizeIncidentTrace(trace) {
  var empty = {
    hasContent: false, hasIncident: false, status: 'pass',
    events: [], verdicts: [], incidentType: null,
    tMin: 0, tMax: 0, span: 1, timeBase: 'relative', firstEventSec: null,
    firstDisplaySec: null, primaryEvent: null, incidentAtSec: null,
    axisBreak: null, axisBreaks: [], absSegmentCount: 0,
    sampleOutlierCount: 0, absSpanSec: 0, absRightText: '',
    relEndSec: null,
    signature: 'empty',
    primaryVerdict: '', eventCount: 0,
  };
  if (!isObj(trace)) return empty;

  var rawEvents = Array.isArray(trace.events) ? trace.events : [];
  var events = [];
  rawEvents.forEach(function (ev, idx) {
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
      severity: INCIDENT_SEVERITY[cat],
      tSec: t,
      displaySec: null,
      clock: t === null ? 'unknown' : 'relative',
      state: typeof ev.state === 'string' ? ev.state : '',
      reason: typeof ev.reason === 'string' ? ev.reason : '',
      key: type + '@' + (t === null ? '?' : t) + '#' + idx,
    });
  });
  events.sort(function (a, b) {
    if (a.tSec === null && b.tSec === null) return 0;
    if (a.tSec === null) return 1;
    if (b.tSec === null) return -1;
    return a.tSec - b.tSec;
  });

  var incident = isObj(trace.incident) ? trace.incident : null;
  var incidentType = incident && typeof incident.type === 'string' && incident.type
    ? incident.type : null;
  var incidentAtSec = incident ? strictNum(incident.at_s) : null;
  // incident:{} 空对象不算事故（R2）：要有类型/时刻/原因之一
  var incidentValid = !!incident && (!!incidentType || incidentAtSec !== null ||
    (typeof incident.reason === 'string' && !!incident.reason));
  var verdicts = (Array.isArray(trace.verdicts) ? trace.verdicts : [])
    .filter(function (v) { return typeof v === 'string' && v; });
  var summary = isObj(trace.summary) ? trace.summary : {};
  var hasIncident = incidentValid || summary.has_incident === true;
  var status = summary.status === 'fail' ||
    verdicts.some(function (v) { return v.indexOf('❌') >= 0; }) ? 'fail' : 'pass';

  var allSampleTimes = [];
  (Array.isArray(trace.timing_samples) ? trace.timing_samples : []).forEach(function (sm) {
    var t = isObj(sm) ? strictNum(sm.t) : null;
    if (t !== null) allSampleTimes.push(t);
  });
  // 样本窗口聚类（R6 混钟同族）：timing_samples 混入另一口径离群
  // 样本（相对 0–8.15s 里混 588444.9）时，旧版全样本 min/max 定窗
  // 把窗口拉到绝对量级、事件全判 relative、轴照样拉爆。机制：
  // 样本按 >3600s 断层聚类，取样本数最多的簇为相对窗口（并列取
  // 最早簇），离群簇不进窗口也不上轴；同口径单簇行为不变。
  var sampleTimes = [];
  var sampleOutlierCount = 0;
  if (allSampleTimes.length) {
    var sortedSamples = allSampleTimes.slice()
      .sort(function (a, b) { return a - b; });
    var clusters = [[sortedSamples[0]]];
    for (var si = 1; si < sortedSamples.length; si++) {
      if (sortedSamples[si] - sortedSamples[si - 1] > 3600) clusters.push([]);
      clusters[clusters.length - 1].push(sortedSamples[si]);
    }
    sampleTimes = clusters[0];
    clusters.forEach(function (c) {
      if (c.length > sampleTimes.length) sampleTimes = c;
    });
    sampleOutlierCount = allSampleTimes.length - sampleTimes.length;
  }
  var sampleMin = sampleTimes.length ? Math.min.apply(null, sampleTimes) : null;
  var sampleMax = sampleTimes.length ? Math.max.apply(null, sampleTimes) : null;

  var timed = events.filter(function (e) { return e.tSec !== null; });
  var eventMin = timed.length
    ? Math.min.apply(null, timed.map(function (e) { return e.tSec; })) : null;

  // 逐事件口径分类（R4 残洞修复）：旧版无样本时拿 eventMin 一刀切
  // 全组——相对 5s + 绝对 588444.9s 同现时 eventMin=5 不超 86400，
  // 两事件全判 relative，轴被拉爆、相对标记挤死左缘。有样本时旧版
  // 也只查窗上，窗下远离（如 -588444 另一口径）同样拉爆。现逐事件：
  //  - 有样本：落在相对窗口 [sampleMin-300, sampleMax+300] 外判
  //    absolute 段（上下两侧都查）；
  //  - 无样本：逐事件 >86400 或 <-300 判 absolute；且相对量级事件
  //    与其后事件出现 >3600s 断层时，断层以上整组判 absolute
  //    （5s 与 50000s 同现不拉爆；50000s 单独出现仍按相对呈现，
  //    不凭量级猜口径，轴窗按事件窗建）。
  var gapBreakAt = null;
  if (sampleMax === null) {
    for (var gi = 1; gi < timed.length; gi++) {
      // 断层判据只看间隔（R6）：旧版要求断层前事件 ≤3600，
      // 4000+50000 无样本同现时两事件全判 relative、轴宽 5 万秒。
      // 前事件为负绝对量级（<-300）时不设断层，避免把其后相对
      // 事件误判 absolute（负绝对+相对形态由逐事件判读处理）。
      if (timed[gi - 1].tSec >= -300 &&
          timed[gi].tSec - timed[gi - 1].tSec > 3600) {
        gapBreakAt = timed[gi].tSec;
        break;
      }
    }
  }
  timed.forEach(function (e) {
    if (sampleMax !== null) {
      e.clock = (e.tSec > sampleMax + 300 || e.tSec < sampleMin - 300)
        ? 'absolute' : 'relative';
    } else {
      e.clock = (e.tSec > 86400 || e.tSec < -300 ||
        (gapBreakAt !== null && e.tSec >= gapBreakAt))
        ? 'absolute' : 'relative';
    }
  });
  var relEvents = timed.filter(function (e) { return e.clock === 'relative'; });
  var absEvents = timed.filter(function (e) { return e.clock === 'absolute'; });
  var timeBase = absEvents.length && (relEvents.length || sampleTimes.length)
    ? 'mixed' : (absEvents.length ? 'absolute' : 'relative');

  var relMax = sampleMax;
  relEvents.forEach(function (e) {
    relMax = relMax === null ? e.tSec : Math.max(relMax, e.tSec);
  });
  var absMin = absEvents.length
    ? Math.min.apply(null, absEvents.map(function (e) { return e.tSec; })) : null;
  relEvents.forEach(function (e) { e.displaySec = e.tSec; });
  // absolute 分段平移（R6 混钟残洞）：旧版全部 absolute 当同一纪元
  // 整组平移——samples[0,8]+400+588444.9 时 400 与 588444 同组，
  // 轴宽 63 万秒、断轴钉 0%、出路沿标「+0.0s 仿真时钟」改口径；
  // 负绝对+相对+正绝对轴宽 127 万秒同理。机制：absolute 按与段首
  // 距离 >3600s 分段，每段保段内间隔依次平移到前段之后，段间
  // ‖ 断轴明示跨段间隔不代表真实时长。段首为相对量级
  // （-300..3600s）的段不改口径：标签仍标相对秒（如 400.0s），
  // 不因与绝对事件分组就冒充仿真时钟；绝对量级段标签相对段首。
  var absSegments = [];
  absEvents.forEach(function (e) {
    var seg = absSegments[absSegments.length - 1];
    if (!seg || e.tSec - seg.startSec > 3600) {
      seg = { startSec: e.tSec, endSec: e.tSec, events: [] };
      absSegments.push(seg);
    }
    seg.endSec = e.tSec;
    seg.events.push(e);
    e.segmentStartSec = seg.startSec;
    e.segmentIndex = absSegments.length - 1;
    e.segmentClock = (seg.startSec >= -300 && seg.startSec <= 3600)
      ? 'relative-magnitude' : 'absolute';
  });
  var absCursor = timeBase === 'mixed'
    ? (relMax === null ? 0 : relMax) : -1;
  var absBreakSecs = [];
  absSegments.forEach(function (seg, idx) {
    var base = absCursor + 1;
    if (idx > 0 || timeBase === 'mixed') absBreakSecs.push(absCursor + 0.5);
    seg.events.forEach(function (e) {
      e.displaySec = base + (e.tSec - seg.startSec);
    });
    seg.displayStartSec = base;
    seg.displayEndSec = base + (seg.endSec - seg.startSec);
    absCursor = seg.displayEndSec;
  });

  var axisTimes = sampleTimes.concat(
    timed.map(function (e) { return e.displaySec; }));
  var tMin = axisTimes.length ? Math.min.apply(null, axisTimes) : 0;
  var tMax = axisTimes.length ? Math.max.apply(null, axisTimes) : 0;
  if (timeBase === 'absolute') {
    var pad = Math.max(2, (tMax - tMin) * 0.08);
    tMin -= pad; tMax += pad;
  } else if (timeBase === 'mixed') {
    // 左端留白防标记钉死左缘；相对段本身为负秒（无样本相对事件
    // -100s）时不许把左端钳到 0——旧版钳 0 后轴宽压成 1s、两
    // 标记全钳死左缘（R6）。相对段非负时左端不 pad 出负秒。
    var rawMin = tMin;
    tMin -= Math.max(1, (tMax - tMin) * 0.08);
    if (rawMin >= 0 && tMin < 0) tMin = 0;
    tMax += Math.max(2, (tMax - tMin) * 0.08);
  } else if (!sampleTimes.length && timed.length) {
    // 无样本纯相对：事件窗两侧留白，单事件不许钉死左缘冒充起点
    var rpad = Math.max(1, (tMax - tMin) * 0.08);
    tMin -= rpad; tMax += rpad;
  }
  // 轴断裂点（R3 单断点，R6 多段）：相对段与仿真时钟段之间、以及
  // absolute 段与段之间显式断轴；段内间隔真实、跨段不代表真实
  // 间隔。axisBreak 保留首断点兼容旧消费方。
  if (tMax - tMin < 1) { tMax = tMin + 1; }
  var axisBreaks = absBreakSecs.map(function (breakSec) {
    return {
      displaySec: breakSec,
      pct: Math.max(0, Math.min(100,
        ((breakSec - tMin) / Math.max(1e-9, tMax - tMin)) * 100)),
    };
  });
  var axisBreak = axisBreaks.length ? axisBreaks[0] : null;
  // absSpanSec = 最长一段段内跨度；跨段总跨度不冒充可读间隔
  // （旧版右端标 +588044.9s 即整组跨度冒充，R6）。
  var absSpanSec = 0;
  absSegments.forEach(function (seg) {
    absSpanSec = Math.max(absSpanSec, seg.endSec - seg.startSec);
  });
  // 轴右端文案按末段口径（R6）：末段相对量级标其相对秒终点，
  // 不冒充仿真时钟；绝对量级标段内跨度。
  var lastSeg = absSegments[absSegments.length - 1] || null;
  var absRightText = !lastSeg ? ''
    : (lastSeg.startSec >= -300 && lastSeg.startSec <= 3600)
      ? lastSeg.endSec.toFixed(1) + 's'
      : '仿真时钟 +' + (lastSeg.endSec - lastSeg.startSec).toFixed(1) + 's';

  var primary = verdicts.filter(function (v) { return v.indexOf('❌') >= 0; })[0] ||
    verdicts[0] || '';
  var primaryEvent = null;
  events.forEach(function (e) {
    if (!primaryEvent || e.severity > primaryEvent.severity) primaryEvent = e;
  });
  var signature = [incidentType || '', status, events.length, primary]
    .concat(events.map(function (e) {
      return e.type + '@' + (e.tSec === null ? '?' : e.tSec.toFixed(2)) +
        (e.state ? ':' + e.state : '') +
        (e.reason ? ':' + e.reason : '');
    })).join('|');

  return {
    // fail 判词即使无 events 也必须可见，不许被空态吞（R2）
    hasContent: events.length > 0 || hasIncident || status === 'fail',
    hasIncident: hasIncident,
    status: status,
    events: events,
    verdicts: verdicts,
    incidentType: incidentType,
    incidentAtSec: incidentAtSec,
    tMin: tMin, tMax: tMax, span: tMax - tMin,
    timeBase: timeBase,
    firstEventSec: absMin !== null ? absMin : eventMin,
    firstDisplaySec: timed.length
      ? Math.min.apply(null, timed.map(function (e) { return e.displaySec; }))
      : null,
    primaryEvent: primaryEvent,
    axisBreak: axisBreak, axisBreaks: axisBreaks,
    absSegmentCount: absSegments.length,
    sampleOutlierCount: sampleOutlierCount,
    absSpanSec: absSpanSec, absRightText: absRightText,
    relEndSec: relMax,
    signature: signature,
    primaryVerdict: primary,
    eventCount: events.length,
  };
}

/** 事件在时间轴上的百分比位置；无时间返回 null（不画假标记）。 */
export function incidentEventPct(model, ev) {
  if (!model || !ev) return null;
  var d = strictNum(ev.displaySec);
  // absolute 事件无 displaySec 时不许拿原始绝对秒上轴钳到右缘假定位
  if (d === null && ev.clock !== 'absolute') d = strictNum(ev.tSec);
  if (d === null) return null;
  var pct = ((d - model.tMin) / model.span) * 100;
  return Math.max(0, Math.min(100, pct));
}

/**
 * 判词人话呈现（R4）：后端判词带 ✅/❌ 前缀是给状态机读的，
 * 表头状态行只呈现人话正文，成败由 chip 色调表达，不许表头
 * 出现「✕ TOR 注入判词」式符号堆叠。title 仍保留全文。
 */
export function incidentVerdictText(verdict) {
  if (typeof verdict !== 'string') return '';
  return verdict.replace(/^[\s✅❌⚠️✕✖]+/u, '').trim();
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
  if (ev.clock === 'absolute' && model) {
    // 相对量级段不改口径（R6）：400s 事件标 400.0s，不标仿真时钟
    if (ev.segmentClock === 'relative-magnitude') {
      return ev.tSec.toFixed(1) + 's';
    }
    var segStart = typeof ev.segmentStartSec === 'number'
      ? ev.segmentStartSec : model.firstEventSec;
    if (typeof segStart === 'number') {
      return '+' + (ev.tSec - segStart).toFixed(1) + 's（仿真时钟）';
    }
  }
  return ev.tSec.toFixed(1) + 's';
}

/** 轴三段文案（左/中/右）：左端不许出现 +-5.0s（R2 必现 bug）。 */
export function incidentAxisLabels(model) {
  if (!model) return { left: '--', mid: '仿真时间', right: '--' };
  if (model.timeBase === 'absolute') {
    if (model.absSegmentCount > 1) {
      return {
        left: '+0.0s',
        mid: '仿真时钟 · 分段相对段首（‖ 跨段间隔不代表真实时长）',
        right: model.absRightText || ('仿真时钟 +' +
          (typeof model.absSpanSec === 'number' ? model.absSpanSec : 0)
            .toFixed(1) + 's'),
      };
    }
    var span = Math.max(0, model.tMax - (model.firstDisplaySec || 0));
    return {
      left: '+0.0s', mid: '仿真时钟 · 相对首事件',
      right: '+' + span.toFixed(1) + 's',
    };
  }
  if (model.timeBase === 'mixed') {
    return {
      left: incidentAxisLabel(model.tMin),
      mid: '相对秒 ‖ 仿真时钟事件（右段，跨段间隔不代表真实时长）',
      right: model.absRightText || ('仿真时钟 +' +
        (typeof model.absSpanSec === 'number' ? model.absSpanSec : 0)
          .toFixed(1) + 's'),
    };
  }
  return {
    left: incidentAxisLabel(model.tMin), mid: '仿真时间',
    right: incidentAxisLabel(model.tMax),
  };
}

// ── F1-C7：车道诊断判读 ───────────────────────────────────────────
var FRESH_PREFIX = Object.assign(Object.create(null), {
  stale: '最后已知 · ', disconnected: '已断开 · 最后已知 · ',
  unknown: '校验中 · ', demo: '演示 · ',
});

export function freshnessPrefix(state) {
  if (state === 'live') return '';
  return FRESH_PREFIX[state] || FRESH_PREFIX.unknown;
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
  var carHalfKnown = carHalfW !== null && carHalfW > 0;
  if (!carHalfKnown) carHalfW = 0.9;

  var tgt = pd ? strictNum(pd.target_lane_offset) : null;
  var egoD = pd ? strictNum(pd.ego_d) : null;
  var laneW = pd ? strictNum(pd.lane_width) : null;
  var laneWidthKnown = laneW !== null && laneW > 0;
  if (!laneWidthKnown) laneW = 3.5;
  var residual = (tgt !== null && egoD !== null) ? egoD - tgt : null;

  var hasLaneData = !!(isObj(rn.lane_data) && Object.keys(rn.lane_data).length);
  var edge0 = Array.isArray(rn.edges) && isObj(rn.edges[0]) ? rn.edges[0] : null;
  var nLanes = pd ? strictNum(pd.n_lanes) : null;
  if (nLanes === null && edge0) nLanes = strictNum(edge0.lanes);

  var lmX = lm ? strictNum(lm.x) : null;
  // lm.ok 必须是布尔 true（或缺失）；字符串 "false"/0 不许算 ok（R2）
  var lmOkFlag = !!lm && (lm.ok === true || lm.ok === undefined);
  var lmOk = !!(lmOkFlag && lmX !== null);
  var lmOffset = lmOk ? strictNum(lm.offset) : null;
  var lmRoad = lmOk ? strictNum(lm.road_id) : null;
  var lmLane = lmOk ? strictNum(lm.lane_id) : null;

  var nB = (pl && Array.isArray(pl.boundaries)) ? pl.boundaries.length : 0;

  var rows = {
    ref: tgt !== null ? '参考偏移 ' + fmtSigned(tgt) + ' m' : '--',
    lat: residual !== null ? '横向偏差 ' + fmtSigned(residual) + ' m' : '--',
    lattice: (hasLaneData ? '地图车道线' : '启发式估算') + ' · ' +
      (nLanes !== null && nLanes > 0 ? Math.round(nLanes) : '?') + ' 车道' +
      (laneWidthKnown ? '' : ' · 车道宽按默认 3.5m 估算'),
    match: lmOk ? ('道路 #' + (lmRoad !== null ? Math.round(lmRoad) : '?')) : '无解',
    match2: lmOk
      ? ('车道 #' + (lmLane !== null ? Math.round(lmLane) : '?') + ' / 偏移 ' +
        (lmOffset !== null ? fmtSigned(lmOffset) + ' m' : '未知'))
      : '--',
    det: nB > 0 ? (nB + ' 条 · 合成感知') : '无数据',
  };

  var verdict, tone;
  var pressLine = lmOffset !== null &&
    Math.abs(lmOffset) > (laneW / 2) - carHalfW;
  if (!pd && !lm && nB === 0) {
    verdict = '等待数据…'; tone = 'idle';
  } else if (pressLine) {
    verdict = '自车压车道线（横向偏移 ' + fmtSigned(lmOffset) + ' m）';
    tone = 'bad';
  } else if (residual !== null && Math.abs(residual) > 0.5) {
    verdict = '规划横向未收敛（差 ' + fmtSigned(residual) + ' m）';
    tone = 'warn';
  } else if (!lmOk || residual === null || lmOffset === null) {
    // 缺权威定位/偏移/规划残差：没有证据说居中，只能说数据不足
    var missing = [];
    if (!lmOk) missing.push('权威定位无解');
    if (lmOk && lmOffset === null) missing.push('定位偏移缺失');
    if (residual === null) missing.push('规划参考缺失');
    verdict = '数据不足，无法判读居中（' + missing.join(' · ') + '）';
    tone = 'warn';
  } else if (!laneWidthKnown || !carHalfKnown) {
    verdict = '大致居中（车道宽/车宽为默认估算，证据不足）';
    tone = 'warn';
  } else if (nB === 0) {
    verdict = '车道居中 · 感知支路无数据';
    tone = 'warn';
  } else {
    verdict = '居中正常';
    tone = 'ok';
  }
  if (freshness !== 'live' && tone === 'ok') tone = 'warn';
  verdict = freshnessPrefix(freshness) + verdict;

  return {
    rows: rows, verdict: verdict, tone: tone, laneWidthM: laneW,
    laneWidthKnown: laneWidthKnown,
    offsetM: lmOffset,
    // 偏移相对半车道宽的比例（可视标尺用），无偏移为 null
    offsetRatio: lmOffset !== null ? lmOffset / (laneW / 2) : null,
  };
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

  // 两 HUD 判读统一（R2）：传入车道诊断判读时以它为准（权威定位），
  // 几何估算只在无诊断判读时兜底且明示口径，不许同刻一绿一警。
  var laneDiag = isObj(inp.laneDiag) ? inp.laneDiag : null;
  var alert, alertTone;
  if (!hasEgo) {
    alert = '无自车遥测，接管状态不可判读';
    alertTone = 'warn';
  } else if (laneDiag && laneDiag.tone === 'bad') {
    alert = '⚠ ' + laneDiag.verdict;
    alertTone = 'bad';
  } else if (laneDiag && laneDiag.tone === 'warn' &&
      typeof laneDiag.verdict === 'string' &&
      laneDiag.verdict.indexOf('压车道线') < 0 &&
      laneDiag.verdict.indexOf('未收敛') < 0 &&
      laneDiag.verdict.indexOf('数据不足') < 0 &&
      laneDiag.verdict.indexOf('感知支路无数据') < 0 &&
      laneDiag.verdict.indexOf('证据不足') < 0) {
    alert = '⚠ ' + laneDiag.verdict;
    alertTone = 'warn';
  } else if (!laneDiag && laneDeparture) {
    alert = '⚠ 车道偏离预警（几何估算）';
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
    speedText: speed !== null
      ? Math.round(speed * 3.6) + ' km/h · ' + speed.toFixed(1) + ' m/s' : '--',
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

/** 控制包频率与失败阈值秒数上限（R3 论证）：
 *  发送循环 16ms 一 tick（名义 62.5Hz），但串行在飞+合并排队，
 *  实际包率 = min(62.5, 1000/RTTms)；enabled=true 包带 800ms
 *  超时，单包失败判定 ≤800ms。旧口径纯计数 ≥5 告警/≥50 释放：
 *  快失败（拒连 ~ms）时 5 包 <0.1s 误报、慢失败（挂死）时
 *  50 包无上限。改时间+计数双门：告警 = 连续失败 ≥5 且持续
 *  ≥1s，或持续 ≥3s；自动释放 = 持续 ≥10s 且 ≥5 包，或 ≥50 包。
 *  秒数上限：告警 ≤3s+单包超时(0.8s)，释放 ≤10s+0.8s。 */
export var GAME_CONTROL_INTERVAL_MS = 16;
export var GAME_CONTROL_TIMEOUT_MS = 800;
export function gameLinkDecision(failStreak, elapsedMs) {
  var n = strictNum(failStreak) || 0;
  var ms = strictNum(elapsedMs) || 0;
  if (n >= 50 || (n >= 5 && ms >= 10000)) return 'release';
  if ((n >= 5 && ms >= 1000) || (n >= 2 && ms >= 3000)) return 'warn';
  return 'ok';
}

/** 释放失败自动重试退避（R3）：disable 失败后 brake=1 兜底包按
 *  1/2/4/8/15s 重试共 5 次，仍失败保持持续告警等手动重试，
 *  不许静默放弃也不许无限打后端。attempt 从 0 起。 */
export function releaseRetryDelayMs(attempt) {
  var delays = [1000, 2000, 4000, 8000, 15000];
  var i = strictNum(attempt);
  return (i !== null && i >= 0 && i < delays.length) ? delays[i] : null;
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
  var rawKey = typeof inp.key === 'string' ? inp.key : '';
  if (!rawKey) return null;
  // select 聚焦时 Esc 仍可退独占整页/接管（R2 P1），其余输入区放行
  if (tag === 'SELECT' && rawKey === 'Escape') return 'escape';
  if (tag === 'INPUT' || tag === 'SELECT' || tag === 'TEXTAREA' ||
      inp.isContentEditable === true) return null;
  var key = rawKey.length === 1 ? rawKey.toLowerCase() : rawKey;
  var game = inp.gameMode === true;
  var targetId = typeof inp.targetId === 'string' ? inp.targetId : '';
  // 感知源 radio 方向键（R3）：焦点在 radio 上时方向键/Home/End
  // 移动并选中（roving tabindex），不落全局动作。接管中方向键
  // 是驾驶键，radio 不抢（下方 game-drive 优先）。
  if (!game && targetId.indexOf('perc-mode-') === 0 &&
      ['ArrowRight', 'ArrowLeft', 'ArrowDown', 'ArrowUp', 'Home', 'End']
        .indexOf(key) >= 0) {
    return 'perc-radio:' + key;
  }
  // 接管键盘域补 Enter（R3）：聚焦按钮按 Enter 等于点击，相机/
  // 图层等按钮不许绕过 game-blocked；退出/救援/灯光钮放行。
  if (game && key === 'Enter' && tag === 'BUTTON' &&
      ['game-toggle', 'game-rescue', 'game-light-low', 'game-light-left',
        'game-light-right', 'game-light-hazard'].indexOf(targetId) < 0) {
    return 'game-blocked';
  }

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
    // 接管期键盘域（R2）：相机/图层/整页等全局键限制并提示，
    // Esc 退出接管由 app 层最高优先处理。
    if ((key >= '1' && key <= '7') ||
        ['t', 'f', 'm', 'k', 'i', 'p', 'g'].indexOf(key) >= 0) {
      return 'game-blocked';
    }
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

/* ── DOM 同步行为层（fake document 可测，app.js 只调用）──
 * doc 只需 getElementById/querySelectorAll，元素需 classList.toggle、
 * setAttribute/removeAttribute、dataset。 */
export function applyCameraButtons(doc, cameraMode) {
  var view = cameraMode ? sceneViewForCamera(cameraMode) : null;
  doc.querySelectorAll('#scene-view-btns [data-view]').forEach(function (b) {
    var on = !!view && b.dataset.view === view;
    b.classList.toggle('active', on);
    b.setAttribute('aria-pressed', on ? 'true' : 'false');
  });
  doc.querySelectorAll('#cam-mode-btns [data-cam]').forEach(function (b) {
    var on = !!cameraMode && b.dataset.cam === cameraMode;
    b.classList.toggle('active', on);
    b.setAttribute('aria-pressed', on ? 'true' : 'false');
  });
}

export function applyLayerButtons(doc, visApp) {
  VIS_LAYERS.forEach(function (layer) {
    var btn = doc.getElementById('layer-btn-' + layer);
    if (!btn) return;
    var st = readbackLayerState(visApp, layer);
    btn.classList.toggle('active', st.known && st.on);
    btn.classList.toggle('unknown', !st.known);
    btn.setAttribute('aria-pressed', st.known && st.on ? 'true' : 'false');
    btn.setAttribute('aria-disabled', st.known ? 'false' : 'true');
    btn.title = st.known
      ? VIS_LAYER_LABELS[layer] + '图层：' + (st.on ? '开' : '关') + '（点击切换）'
      : VIS_LAYER_LABELS[layer] + '图层：未知（3D 未就绪）';
  });
  var perc = readbackPerceptionState(visApp);
  // roving tabindex（R3）：组内只有一个 Tab 落点（选中项，未知
  // 时首个保证可达），其余靠方向键移动，符合 radiogroup 惯例。
  var tabbable = perc.known ? perc.mode : PERCEPTION_MODES[0];
  PERCEPTION_MODES.forEach(function (m) {
    var b = doc.getElementById('perc-mode-' + m);
    if (!b) return;
    var on = perc.known && perc.mode === m;
    b.classList.toggle('active', on);
    b.classList.toggle('unknown', !perc.known);
    b.setAttribute('role', 'radio');
    b.setAttribute('aria-checked', on ? 'true' : 'false');
    if (b.removeAttribute) b.removeAttribute('aria-pressed');
    b.setAttribute('aria-disabled', perc.known ? 'false' : 'true');
    b.tabIndex = m === tabbable ? 0 : -1;
    if (!perc.known) b.title = '感知源：未知（3D 未就绪）';
  });
  return perc;
}

/** 画质事件同步下拉：返回常驻徽标文案/色调，非法档返回 null 不动 DOM。 */
export function syncPerfSelect(doc, tier, source, badgeText) {
  var t = normalizePerfTier(tier);
  if (!t) return null;
  var sel = doc.getElementById('perf-tier-select');
  if (sel) sel.value = t;
  return {
    text: badgeText || perfTierStatusText(t, source),
    tone: (source === 'phm' || source === 'software') ? 'warn' : 'ok',
  };
}
