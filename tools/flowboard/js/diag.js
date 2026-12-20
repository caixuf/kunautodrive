// ═════════════════════════════════════════════════════════════════════
// diag.js — F0-C4 诊断条 / Toast / 详情浮层共享层（R2 机制修）
//
// 单处实现三件事，禁止各文件再造一份：
//  1. escape：后端字符串进 innerHTML 前的统一转义（D10）。R2 起
//     本刀文件（app/charts/utils/vis-main/diag）innerHTML 只许清空
//     或静态文案，插值一律 DOM/textContent（源码门禁在 diag 测试）。
//  2. 诊断中心状态机：
//     - 条件型（persistent/keyed）：同 key 合并、恢复 resolve；
//       轮询失败同集不计数（count=集数，不是轮询次数）；
//       关闭=静默，persistent 同级长时静默、升级（高于已读级别）
//       才重弹；降级后回升到已读级别不误判升级。
//     - 事件型（event，一次性操作结果）：Toast 到期后自动转历史，
//       不永久挂活跃；带 key 的条件错误由成功路径 resolve。
//     - crit Toast 有限时长（转换时弹、超时收），诊断条留痕，
//       不永久压 HMI；活跃 crit/error 永不被 prune 淘汰；
//       清历史只清已恢复、已读留墓碑保抑制，不绕静默。
//     - 高频上报（渲染循环/safeCall/D3 缺失）中心节流：5s 内同
//       签名不计数不重弹，签名/级别变化立即报。
//  3. 详情模型：节点/NPC 纯格式化（真实字段、无数据不编造、
//     数据时刻标注、线程按词段匹配不子串误配）。
//
// DOM 渲染键控增量：行元素按 id 复用、文本原地更新，逐秒年龄
// 刷新不吃焦点/滚动、不重复 aria-live 播报（Toast 内容快照）。
// 纯逻辑无 DOM 依赖、可单测；document 不存在时自动跳过渲染。
// ═════════════════════════════════════════════════════════════════════

import { formatDataAge } from './freshness.js';
// 合并波 token 对齐：颜色/断点走 shell 单源（tokens.js），不裸写。
import { UI, BREAKPOINTS } from './vis/theme/tokens.js';
// 合并波：延迟全站统一 ms（analyze fmtLatUs），详情实时统计同口径。
import { fmtLatUs } from './analyze.js';

// ── 1. escape 单源 ────────────────────────────────────────────────

/**
 * escapeHtml — 文本节点与双引号/单引号属性上下文共用转义。
 * 覆盖 & < > " ' 五字符；不适用于无引号属性、URL、JS 字符串上下文
 * （那些场景禁止拼字符串，改用 DOM 属性赋值 / encodeURIComponent）。
 */
export function escapeHtml(v) {
  return String(v == null ? '' : v)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

/** 属性上下文别名：语义同 escapeHtml，调用点自明。 */
export const escapeAttr = escapeHtml;

/** class token 白名单：后端字符串进 class 前只留 [a-zA-Z0-9_-]。 */
export function safeClassToken(v, fallback) {
  var s = String(v == null ? '' : v).replace(/[^a-zA-Z0-9_-]/g, '');
  return s || (fallback || 'unknown');
}

/**
 * escapeCsvCell — CSV 单元格：含逗号/引号/换行时引号包裹并双写引号；
 * 公式注入防护：忽略前导空白后以 = + - @ | % 开头且不是纯数字的
 * 单元格前置单引号（'  =2+5' 同样防，Excel 会先 trim 再当公式）；
 * 负数/正数（-5、+3.2、-1e3）是数据不加引号，不污染数值列。
 */
export function escapeCsvCell(v) {
  var s = String(v == null ? '' : v);
  var trimmed = s.replace(/^\s+/, '');
  var isNumber = /^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?$/.test(trimmed);
  if (!isNumber && (/^[=+\-@|%]/.test(trimmed) || /^[\t\r]/.test(s))) {
    s = "'" + s;
  }
  if (/[",\n\r]/.test(s)) s = '"' + s.replace(/"/g, '""') + '"';
  return s;
}

// ── 2. 级别 / 五态映射 / 来源与人话 ───────────────────────────────

export const DIAG_LEVELS = ['info', 'warn', 'error', 'crit'];
const LEVEL_RANK = Object.assign(Object.create(null),
  { info: 0, warn: 1, error: 2, crit: 3 });
const LEVEL_LABEL = Object.assign(Object.create(null),
  { info: '信息', warn: '警告', error: '错误', crit: '严重' });

export function normalizeLevel(level) {
  return LEVEL_RANK[level] !== undefined ? level : 'error';
}
export function levelRank(level) { return LEVEL_RANK[normalizeLevel(level)]; }
export function levelLabel(level) { return LEVEL_LABEL[normalizeLevel(level)]; }

/**
 * Toast 存续时长：全部有限。crit 转换时弹、12s 后收起，诊断条
 * 常驻留痕（活跃 crit 不消失），不再永久压住 HMI/工具栏。
 */
export function toastDurationMs(level) {
  var l = normalizeLevel(level);
  if (l === 'crit') return 12000;
  if (l === 'error') return 9000;
  if (l === 'warn') return 6000;
  return 3500;
}

/**
 * freshnessDiag — F0-C3 五态 → 诊断级别/色调，与 pill/徽标/芯片
 * 同口径不串色：stale 琥珀（>30s 升 crit 红）、disconnected 红、
 * demo 紫、unknown 灰；live 返回 null（真活才许绿）。
 * 未知枚举按 unknown 处理（证据不足不报绿、不静默吞），
 * 不许未知值穿透成「无诊断」。
 */
export function freshnessDiag(state, ageSec) {
  var age = formatDataAge(ageSec);
  if (state === 'live') return null;
  if (state === 'stale') {
    var crit = typeof ageSec === 'number' && ageSec > 30;
    return {
      level: crit ? 'crit' : 'warn', tone: crit ? 'crit' : 'stale',
      message: '数据陈旧' + (age ? ' ' + age : '') + '，画面为最后已知状态',
    };
  }
  if (state === 'disconnected') {
    return { level: 'crit', tone: 'disconnected',
      message: '连接断开，画面为最后已知状态' };
  }
  if (state === 'demo') {
    return { level: 'info', tone: 'demo', message: '演示数据，非实时链路' };
  }
  // unknown + 未知枚举：一律灰色校验中
  return { level: 'warn', tone: 'unknown',
    message: '数据新鲜度校验中，暂不报实时' };
}

/** 详情浮层顶部新鲜度注记：非 live 一律标注最后已知 + 年龄。 */
export function freshnessNote(state, ageSec) {
  var age = formatDataAge(ageSec);
  if (state === 'live') return null;
  if (state === 'stale') return { tone: 'stale',
    text: '数据陈旧' + (age ? ' ' + age : '') + ' · 以下为最后已知值' };
  if (state === 'disconnected') return { tone: 'disconnected',
    text: '连接断开' + (age ? ' · 数据年龄 ' + age : '') + ' · 以下为最后已知值' };
  if (state === 'demo') return { tone: 'demo', text: '演示数据 · 以下为模拟值' };
  return { tone: 'unknown', text: '新鲜度校验中 · 以下为最后已知值' };
}

/** 来源标签中文化：内部 source 代号不直接糊给用户。 */
const SOURCE_LABEL = Object.assign(Object.create(null), {
  app: '应用', freshness: '数据新鲜度', connect: '连接', sse: '数据流',
  topology: '拓扑图', detail: '详情', export: '导出', training: '训练',
  ops: '运维', incident: '诊断追溯', environment: '环境',
  'map-routes': '地图路线', 'independent-map': '独立地图',
  'map-preview': '地图预览', 'sim-run': '仿真启动',
  vis: '3D 渲染', 'vis-render': '3D 渲染', 'vis-init': '3D 初始化',
  'vis-health': '健康上报', 'vis-phm': '帧率监控',
  game: '车辆接管', 'game-control': '车辆接管', 'game-rescue': '车辆救援',
  'game-release': '车辆接管', hmi: '驾驶界面',
  metrics: '指标', frames: '帧统计', charts: '图表', scene3d: '3D 场景',
  deadreckon: '位置推算', topicStats: '话题统计',
  processTopics: '进程话题', counters: '计数器',
});
export function sourceLabelZh(source) {
  var s = String(source == null ? '' : source);
  if (SOURCE_LABEL[s]) return SOURCE_LABEL[s];
  if (/[\u4e00-\u9fff]/.test(s)) return s;
  return '其他来源';
}

/**
 * humanizeDetail — 原始英文报错 → 人话摘要；原文保留在 title
 * hover 与复制按钮里，不丢证据（R3 E5 全覆盖）。
 * 判定顺序：已知英文错误形态先命中（即使混排中文尾巴，如 SSE
 * "Unexpected non-whitespace character after JSON … · 126393 字节"
 * 不许因含「字节」被当中文放行）；纯中文/中文为主原样返回；
 * 短英文原样（标识类短文案）；其余长英文给通用人话摘要。
 * 同函数也用于诊断行/Toast 主文案（reportDiag/safeCall 把
 * err.message 当 message 时不许英文糊脸）。
 */
export function humanizeDetail(detail) {
  var raw = String(detail == null ? '' : detail).trim();
  if (!raw) return '';
  if (/is not valid JSON|Unexpected (token|non-whitespace|end of)|JSON at position|Unexpected.*JSON/i.test(raw)) {
    return '接口返回了非 JSON 内容（服务可能未就绪）';
  }
  if (/Failed to fetch|NetworkError|Load failed|network request failed|ERR_[A-Z_]+|net::/i.test(raw)) {
    return '网络请求失败（服务不可达）';
  }
  if (/ECONNREFUSED|connection refused|connection reset|socket hang up/i.test(raw)) {
    return '连接被拒绝或重置（服务未就绪）';
  }
  if (/AbortError|aborted|timed? ?out|timeout/i.test(raw)) {
    return '请求已取消或超时';
  }
  var http = raw.match(/\bHTTP\s*(\d{3})\b/) ||
    raw.match(/\bstatus(?: code)?[: ]+(\d{3})\b/i);
  if (http && !/[\u4e00-\u9fff]/.test(raw.replace(/HTTP\s*\d{3}/i, ''))) {
    return '接口返回 HTTP ' + http[1];
  }
  if (/Cannot read propert|Cannot set propert|is not a function|is not defined|is not iterable|Maximum call stack|out of memory|RangeError|ReferenceError|TypeError|SyntaxError/i.test(raw)) {
    return '前端运行错误（详情见悬浮/复制）';
  }
  if (/WebGL|context lost|shader compile|GPU (error|crash|lost)/i.test(raw)) return '图形上下文异常';
  if (/SecurityError|QuotaExceeded|InvalidStateError|DOMException|NotAllowedError/i.test(raw)) {
    return '浏览器限制了该操作（详情见悬浮/复制）';
  }
  // timestamp 技术词人话（R4）：混排中文也须翻译，不许英文糊脸；
  // 原文仍在 title/复制里。
  if (/timestamp/i.test(raw)) {
    return raw.replace(/timestamp/gi, '数据时刻')
      .replace(/数据时刻\s*已过期/, '数据时刻已过期（后端数据停滞）')
      .replace(/数据时刻\s*未有效推进/, '数据时刻未推进（后端数据停滞）');
  }
  // 中文先放行（R4）：中文文案含 404/数字不许被英文规则吞掉；
  // 已知英文形态已在上方命中，混排尾巴不误放行。
  if (/[\u4e00-\u9fff]/.test(raw)) return raw;
  // 404 词界（R4）：4040/14040 等数字不误判资源不存在。
  if (/Failed to load resource|\b404\b|\bnot found\b/i.test(raw)) {
    return '资源加载失败（接口或文件不存在）';
  }
  if (raw.length <= 40 && !/\s{2,}/.test(raw)) return raw;
  return '接口/运行异常（详情见悬浮/复制）';
}

// ── 3. 详情字段格式化（纯） ───────────────────────────────────────

/** 真实字段格式化：缺失/非有限数/复合值一律 '—'，不编造。 */
export function formatDetailValue(v) {
  if (v == null || v === '') return '—';
  if (typeof v === 'number') return Number.isFinite(v) ? String(v) : '—';
  if (typeof v === 'boolean') return v ? '是' : '否';
  if (typeof v === 'object') return '—';
  return String(v);
}

/**
 * _finite — 只认真数值：true/[]/'  '/{} 不许被 Number() 编造成
 * 1/0/0 冒充真实字段（R1 M9）。数字字符串仍接受（后端偶发）。
 */
/** _fmtFixed — 定点格式化归零负零：-0.0°/-0.00 不上屏（R4）。 */
function _fmtFixed(v, digits) {
  var t = v.toFixed(digits);
  return /^-0(\.0+)?$/.test(t) ? t.slice(1) : t;
}
export function formatFixed(v, digits) {
  var n = _finite(v);
  return n === null ? '—' : _fmtFixed(n, digits == null ? 1 : digits);
}

function _finite(v) {
  if (v == null || typeof v === 'boolean' || typeof v === 'object') return null;
  if (typeof v === 'string' && v.trim() === '') return null;
  var n = Number(v);
  return Number.isFinite(n) ? n : null;
}

/**
 * matchThreadNode — 线程归属按词段匹配：线程名等于节点名，或以
 * 节点名 + 分隔符（_ - . / :）开头，或节点名是线程名的完整词段。
 * 'plan' 不再子串误配 'planning_main'（R1 M9）。
 */
export function matchThreadNode(threadName, nodeName) {
  var th = String(threadName == null ? '' : threadName);
  var n = String(nodeName == null ? '' : nodeName);
  if (!th || !n) return false;
  if (th === n) return true;
  if (th.indexOf(n) === 0 && /[_\-.\/:]/.test(th.charAt(n.length))) return true;
  return th.split(/[_\-.\/:]+/).indexOf(n) >= 0;
}

/** 数据时刻行：now - 数据年龄 = 数据本身的时刻，不冒充当前时间。 */
function _dataTimeRow(opts) {
  var state = opts.freshnessState;
  var age = _finite(opts.ageSec);
  var nowMs = _finite(opts.nowMs);
  if (state === 'demo') return { label: '数据时刻', value: '演示数据（模拟）' };
  if (nowMs !== null && age !== null) {
    var label = state === 'live' ? '实时' :
      (state === 'stale' ? '陈旧 ' + (formatDataAge(age) || '') :
       (state === 'disconnected' ? '断连前' : '校验中'));
    return { label: '数据时刻',
      value: formatClock(nowMs - age * 1000) + '（' + label + '）' };
  }
  if (state === 'live' && nowMs !== null) {
    return { label: '数据时刻', value: formatClock(nowMs) + '（实时）' };
  }
  return { label: '数据时刻', value: '校验中' };
}

/**
 * nodeDetailModel — 节点详情模型（inspector 渲染用）。
 * opts: { freshnessState, ageSec, nowMs, aliveLabel, aliveColor,
 *         topicStats:[], threads:[], roleOf(topic)->role }
 * 只呈现载荷里真实存在的字段；无数据明示空态或省略整段。
 */
export function nodeDetailModel(node, opts) {
  opts = opts || {};
  var n = node || {};
  var roleOf = typeof opts.roleOf === 'function' ? opts.roleOf : function () { return 'unknown'; };
  var roleLabel = Object.assign(Object.create(null),
    { pub: '发布', sub: '订阅', pubsub: '发/订', unknown: '—' });
  var rows = [
    { label: 'PID', value: formatDetailValue(n.pid) },
    { label: '状态', value: opts.aliveLabel || '—', color: opts.aliveColor || '' },
    _dataTimeRow(opts),
  ];
  if (n.description) rows.push({ label: '描述', value: String(n.description), wide: true });
  if (n.plugin) rows.push({ label: '插件', value: String(n.plugin), mono: true, wide: true });
  if (n.version) rows.push({ label: '版本', value: String(n.version), mono: true });

  var topics = (Array.isArray(n.topics) ? n.topics : []).filter(Boolean);
  var topicRows = topics.map(function (t) {
    var role = roleOf(t);
    var freq = _finite(t.freq);
    return {
      label: String(t.topic || t.name || '—'), labelClass: 'diag-det-topic',
      value: (roleLabel[role] || String(role)) +
        (freq !== null ? ' · ' + _fmtFixed(freq, 1) + 'Hz' : ''),
      role: safeClassToken(role),
    };
  });
  var sections = [{
    title: '话题列表',
    rows: topicRows.length ? topicRows : [{ label: '话题', value: '无话题数据' }],
  }];

  var names = topics.map(function (t) { return t.topic || t.name; });
  var stats = (Array.isArray(opts.topicStats) ? opts.topicStats : [])
    .filter(function (t) { return t && names.indexOf(t.topic || t.name) >= 0; });
  if (stats.length) {
    sections.push({ title: '实时统计', rows: stats.map(function (t) {
      return {
        label: String(t.topic || t.name || '').split('/').pop() || '—',
        value: '发:' + formatDetailValue(t.pub) + ' 收:' + formatDetailValue(t.del) +
          ' 延:' + fmtLatUs(t.lat_us),
      };
    }) });
  }

  var threads = (Array.isArray(opts.threads) ? opts.threads : [])
    .filter(function (th) { return th && matchThreadNode(th.name, n.name); });
  if (threads.length) {
    sections.push({ title: '线程资源', rows: threads.map(function (th) {
      var cpu = _finite(th.cpu_pct);
      return {
        label: String(th.name) + ' (TID ' + formatDetailValue(th.tid) + ')',
        value: cpu === null ? '—' : _fmtFixed(cpu, 1) + '%',
        color: cpu === null ? '' : (cpu > 50 ? UI.danger : (cpu > 20 ? UI.warn : UI.success)),
      };
    }) });
  }

  return {
    kind: 'node', title: String(n.name || '—'),
    note: freshnessNote(opts.freshnessState, opts.ageSec),
    rows: rows, sections: sections,
  };
}

/**
 * npcDetailModel — NPC/实体详情模型，与节点共用同一 inspector。
 * 白名单字段只呈现载荷真实存在的（位置/航向/速度/尺寸/车道/
 * 置信度等），缺失整行省略；数据时刻标注真值年龄，位置随
 * 刷新更新（app 侧 1Hz 原地刷新，不抢焦点）。
 */
export function npcDetailModel(entity, opts) {
  opts = opts || {};
  var e = entity || {};
  var rows = [];
  if (e.id != null && e.id !== '' && typeof e.id !== 'object') {
    rows.push({ label: 'ID', value: String(e.id), mono: true });
  }
  var type = e.type || e.class || e.category;
  var typeLabel = null;
  if (type && typeof type !== 'object') {
    var typeZh = Object.assign(Object.create(null), {
      car: '车辆', truck: '卡车', bus: '公交车', van: '厢式车',
      pedestrian: '行人', cyclist: '骑行者', bicycle: '自行车',
      motorcycle: '摩托车', obstacle: '障碍物', cone: '锥桶',
      unknown: '未知类型',
    })[String(type).toLowerCase()];
    typeLabel = typeZh ? typeZh + '（' + String(type) + '）' : String(type);
    rows.push({ label: '类型', value: typeLabel });
  }
  if (opts.sourceLabel) rows.push({ label: '数据来源', value: String(opts.sourceLabel) });
  rows.push(_dataTimeRow(opts));
  var x = _finite(e.x), y = _finite(e.y), z = _finite(e.z);
  if (x !== null || y !== null) {
    rows.push({ label: '位置', value: 'x ' + (x === null ? '—' : _fmtFixed(x, 1)) +
      ' · y ' + (y === null ? '—' : _fmtFixed(y, 1)) +
      (z !== null ? ' · z ' + _fmtFixed(z, 1) : '') + ' m' });
  }
  var heading = _finite(e.heading != null ? e.heading : e.yaw);
  if (heading !== null) {
    var deg = ((heading * 180 / Math.PI) % 360 + 360) % 360;
    rows.push({ label: '航向', value: _fmtFixed(deg, 0) + '°' });
  }
  var speed = _finite(e.speed != null ? e.speed : e.spd);
  if (speed !== null) {
    rows.push({ label: '速度', value: _fmtFixed(speed, 1) + ' m/s · ' +
      _fmtFixed(speed * 3.6, 0) + ' km/h' });
  }
  var vx = _finite(e.vx), vy = _finite(e.vy);
  if (vx !== null || vy !== null) {
    rows.push({ label: '速度分量', value: 'vx ' + (vx === null ? '—' : _fmtFixed(vx, 1)) +
      ' · vy ' + (vy === null ? '—' : _fmtFixed(vy, 1)) + ' m/s' });
  }
  var accel = _finite(e.accel != null ? e.accel : e.acceleration);
  if (accel !== null) rows.push({ label: '加速度', value: _fmtFixed(accel, 2) + ' m/s²' });
  var yawRate = _finite(e.yaw_rate);
  if (yawRate !== null) {
    rows.push({ label: '横摆角速度', value: _fmtFixed(yawRate * 180 / Math.PI, 1) + '°/s' });
  }
  var len = _finite(e.length), wid = _finite(e.width), hei = _finite(e.height);
  if (len !== null || wid !== null || hei !== null) {
    rows.push({ label: '尺寸', value: [len, wid, hei].map(function (v) {
      return v === null ? '—' : _fmtFixed(v, 1);
    }).join(' × ') + ' m（长×宽×高）' });
  }
  var lane = e.lane_id != null ? e.lane_id : e.lane;
  if (lane != null && lane !== '' && typeof lane !== 'object') {
    rows.push({ label: '车道', value: String(lane) });
  }
  if (e.road_id != null && e.road_id !== '' && typeof e.road_id !== 'object') {
    rows.push({ label: '道路', value: String(e.road_id) });
  }
  var s = _finite(e.s), d = _finite(e.d);
  if (s !== null || d !== null) {
    rows.push({ label: '纵/横向位置', value: 's ' + (s === null ? '—' : _fmtFixed(s, 1)) +
      ' · d ' + (d === null ? '—' : _fmtFixed(d, 1)) + ' m' });
  }
  // 行为状态/控制量/灯光/姿态：后端真字段（scene_pub NPC JSON），
  // 0 是真实值照常上屏，不许因 falsy 被吞（R3 E4）。
  if (e.ai_state && typeof e.ai_state !== 'object') {
    var aiLabel = Object.assign(Object.create(null), {
      cruise: '巡航', follow: '跟车', stop_for_tl: '红灯停车',
      lane_change: '变道', cutin: '切入', stopped: '停止', yield: '让行',
    })[String(e.ai_state)];
    rows.push({ label: '行为状态',
      value: aiLabel ? aiLabel + '（' + String(e.ai_state) + '）'
                     : String(e.ai_state) });
  }
  var steer = _finite(e.steer), brake = _finite(e.brake),
      throttle = _finite(e.throttle);
  if (steer !== null || brake !== null || throttle !== null) {
    rows.push({ label: '转向/制动/油门', value:
      (steer === null ? '—' : _fmtFixed(steer, 2)) + ' / ' +
      (brake === null ? '—' : _fmtFixed(brake, 2)) + ' / ' +
      (throttle === null ? '—' : _fmtFixed(throttle, 2)) });
  }
  var lights = _finite(e.lights);
  if (lights !== null) {
    // 位掩码语义与后端 vehicle_lights.h 一致（scene_pub 注释）：
    // bit0 左转 bit1 右转 bit2 双闪 bit3 远光 bit4 近光
    // bit6 倒车 bit7 雾灯；刹车灯由 brake>0 驱动。
    var mask = Math.floor(lights);
    var lampNames = [[1, '左转'], [2, '右转'], [4, '双闪'], [8, '远光'],
      [16, '近光'], [64, '倒车灯'], [128, '雾灯']]
      .filter(function (b) { return (mask & b[0]) !== 0; })
      .map(function (b) { return b[1]; });
    if (brake !== null && brake > 0) lampNames.push('刹车灯');
    rows.push({ label: '灯光',
      value: lampNames.length ? lampNames.join(' · ') : '无' });
  }
  var pitch = _finite(e.pitch), roll = _finite(e.roll);
  if (pitch !== null || roll !== null) {
    var degOf = function (v) {
      return v === null ? '—' : _fmtFixed(v * 180 / Math.PI, 1) + '°';
    };
    rows.push({ label: '姿态（俯仰/侧倾）',
      value: degOf(pitch) + ' / ' + degOf(roll) });
  }
  var mu = _finite(e.mu_scale), grade = _finite(e.road_grade);
  if (mu !== null || grade !== null) {
    rows.push({ label: '路面附着/坡度', value:
      'μ ' + (mu === null ? '—' : _fmtFixed(mu, 2)) + ' · ' +
      (grade === null ? '—' : _fmtFixed(grade * 100, 1) + '%') });
  }
  var targetVx = _finite(e.target_vx), latOff = _finite(e.lateral_offset);
  if (targetVx !== null) {
    rows.push({ label: '目标速度', value: _fmtFixed(targetVx, 1) + ' m/s' });
  }
  if (latOff !== null) {
    rows.push({ label: '横向偏移', value: _fmtFixed(latOff, 2) + ' m' });
  }
  var conf = _finite(e.confidence != null ? e.confidence : e.score);
  if (conf !== null) {
    rows.push({ label: '置信度',
      value: conf <= 1 ? Math.round(conf * 100) + '%' : _fmtFixed(conf, 2) });
  }
  if (rows.length <= 1) rows.push({ label: '实体', value: '无更多字段' });
  return {
    kind: 'npc',
    title: 'NPC ' + (e.id != null && e.id !== '' && typeof e.id !== 'object'
        ? String(e.id) : '') +
      (typeLabel ? ' · ' + typeLabel : ''),
    note: freshnessNote(opts.freshnessState, opts.ageSec),
    rows: rows, sections: [],
  };
}

/**
 * 通用人话桶（R5 工程）：多个不同原文映射到同一通用摘要时，
 * 该摘要不作合并键——不同问题不许因同桶被吞成一行；原文逐字
 * 相同才合并。具体摘要（如「接口返回 HTTP 500」）仍可作合并键。
 */
const GENERIC_HUMAN_BUCKETS = new Set([
  '接口返回了非 JSON 内容（服务可能未就绪）',
  '网络请求失败（服务不可达）',
  '连接被拒绝或重置（服务未就绪）',
  '请求已取消或超时',
  '前端运行错误（详情见悬浮/复制）',
  '图形上下文异常',
  '浏览器限制了该操作（详情见悬浮/复制）',
  '资源加载失败（接口或文件不存在）',
  '接口/运行异常（详情见悬浮/复制）',
]);
function _mergeNorm(message) {
  return humanizeDetail(message) || message;
}
function _sameMergeMessage(a, b) {
  if (!a || !b) return false;
  if (String(a).trim() === String(b).trim()) return true;
  var norm = _mergeNorm(b);
  return !GENERIC_HUMAN_BUCKETS.has(norm) && _mergeNorm(a) === norm;
}
function _toastDedupeKey(e) {
  var msg = e.toastMessage || e.message || '';
  var norm = _mergeNorm(msg);
  // 通用桶不作去重键：同桶不同原文各弹一条（R5 工程）
  return e.source + '|' + (GENERIC_HUMAN_BUCKETS.has(norm)
    ? 'raw:' + msg : norm);
}
/**
 * _toastSnapshotMessage — Toast 快照不带秒级年龄（R5 体验）：
 * 陈旧年龄逐秒推进只进诊断行/pill，Toast 快照剥掉年龄段，
 * 不出现 Toast 年龄与行不一致、也不逐秒改文本重复播报。
 */
function _toastSnapshotMessage(message) {
  return String(message == null ? '' : message).replace(
    /数据陈旧\s*(?:\d+小时\d+分|\d+分\d+秒|\d+秒)/, '数据陈旧');
}

/**
 * diagDetailSummary — 拼接 detail 的行内摘要（R6 体验）：按
 * 「；」分段逐段人话、去重再拼接。整串人话会把首段英文错误
 * 映射成通用桶、吞掉后段 detail-B，行内对账看不见拼接证据；
 * 分段后每段证据都上屏（原文仍在 title/复制）。
 */
export function diagDetailSummary(detail) {
  var seen = Object.create(null);
  var parts = [];
  String(detail == null ? '' : detail).split('；').forEach(function (seg) {
    var t = seg.trim();
    if (!t) return;
    var h = humanizeDetail(t) || t;
    if (seen[h]) return;
    seen[h] = true;
    parts.push(h);
  });
  return parts.join('；');
}

var DETAIL_MAX_SEGMENTS = 8;
var DETAIL_MAX_CHARS = 800;
var DETAIL_OMITTED = '…（更多详情已省略）';
var DETAIL_FIRST_MIN_CHARS = 200;
/** _isTrimSpace — 与 String.trim 同口径的空白判定（有界分段用）。 */
function _isTrimSpace(code) {
  return code === 0x20 || (code >= 0x09 && code <= 0x0D) ||
    code === 0xA0 || code === 0x1680 ||
    (code >= 0x2000 && code <= 0x200A) || code === 0x2028 ||
    code === 0x2029 || code === 0x202F || code === 0x205F ||
    code === 0x3000 || code === 0xFEFF;
}
/**
 * _extractDetailParts — detail 有界分段提取（R8 顺手）：2MB 级
 * 原文不整串 split（百万段数组），逐段扫描只留首 8 个非空段
 * （wantLast 时另记末段，别名新证据），每段至多存 801 字——
 * 封顶预算 ≤800，存更多不改变分配结果。段被截存/段数超 8
 * 置 truncated，强制落省略标记明示丢失；空段不计数。
 * count 只需区分 0/1/>8，首条入口数到 9 即停扫。
 */
function _extractDetailParts(raw, wantLast) {
  var parts = [];
  var count = 0;
  var truncated = false;
  var lastStart = 0;
  var lastEnd = 0;
  var pos = 0;
  while (pos <= raw.length) {
    var end = raw.indexOf('；', pos);
    if (end < 0) end = raw.length;
    var s = pos;
    var e = end;
    while (s < e && _isTrimSpace(raw.charCodeAt(s))) s += 1;
    while (e > s && _isTrimSpace(raw.charCodeAt(e - 1))) e -= 1;
    if (s < e) {
      count += 1;
      if (parts.length < DETAIL_MAX_SEGMENTS) {
        if (e - s > DETAIL_MAX_CHARS + 1) truncated = true;
        parts.push(_sliceDetailPart(
          raw.slice(s, Math.min(e, s + DETAIL_MAX_CHARS + 1)),
          DETAIL_MAX_CHARS + 1));
      }
      if (wantLast) {
        lastStart = s;
        lastEnd = e;
      } else if (count > DETAIL_MAX_SEGMENTS) {
        truncated = true;
        break;
      }
    }
    if (end === raw.length) break;
    pos = end + 1;
  }
  if (count > DETAIL_MAX_SEGMENTS) truncated = true;
  var last = '';
  if (wantLast && count > DETAIL_MAX_SEGMENTS) {
    if (lastEnd - lastStart > DETAIL_MAX_CHARS + 1) truncated = true;
    last = _sliceDetailPart(
      raw.slice(lastStart,
        Math.min(lastEnd, lastStart + DETAIL_MAX_CHARS + 1)),
      DETAIL_MAX_CHARS + 1);
  }
  return { parts: parts, count: count, last: last,
    truncated: truncated };
}
/**
 * _sliceDetailPart — 段截断不留孤代理（R8 顺手）：emoji 等
 * 代理对被预算切半时丢掉残半，不许 detail 尾巴挂孤高代理
 * 进渲染/复制。
 */
function _sliceDetailPart(part, chars) {
  var out = part.slice(0, chars);
  if (out.length) {
    var code = out.charCodeAt(out.length - 1);
    if (code >= 0xD800 && code <= 0xDBFF) out = out.slice(0, -1);
  }
  return out;
}
/**
 * _capDetailParts — detail 封顶单源（R7 工程）：总长 ≤800、
 * 段数 ≤8（省略标记占一段），超限只留一枚省略标记，不许任一
 * 入口把 detail 撑成无界字符串（行渲染/复制/签名都吃它）。
 * 首段截断保留头部证据、永不整段丢弃；后段证据优先保全——
 * 先截首段给后段让位（首段保底 200 字头部），后段仍超限时
 * 后段之间均分剩余预算、各留头部，不许长首段把 detail-B
 * 这类后段证据整段挤掉。preserveLast 时段数超限保留首段+
 * 中段+末段（别名新证据），被挤掉的中段由省略标记明示。
 */
function _capDetailParts(parts, forceOmitted, preserveLast) {
  // 段数封顶单源（R8 必须改）：入参每段先按「；」再拆，
  // 任一入口塞进带分隔符的整串也按子段计数，不许整串冒充
  // 一段绕过段数封顶；空段不计数，字面省略标记摘除后由
  // forceOmitted 在末尾重落一枚，不叠双标记。
  var flat = [];
  parts.forEach(function (part) {
    String(part == null ? '' : part).split('；')
      .forEach(function (x) {
        var t = x.trim();
        if (!t) return;
        if (t === DETAIL_OMITTED) {
          forceOmitted = true;
          return;
        }
        flat.push(t);
      });
  });
  parts = flat;
  if (!parts.length) return forceOmitted ? DETAIL_OMITTED : '';
  var joined = parts.join('；');
  if (!forceOmitted && parts.length <= DETAIL_MAX_SEGMENTS &&
      joined.length <= DETAIL_MAX_CHARS) {
    return joined;
  }
  var kept = parts;
  if (parts.length > DETAIL_MAX_SEGMENTS - 1) {
    kept = preserveLast
      ? parts.slice(0, DETAIL_MAX_SEGMENTS - 2)
          .concat([parts[parts.length - 1]])
      : parts.slice(0, DETAIL_MAX_SEGMENTS - 1);
  }
  var budget = DETAIL_MAX_CHARS - DETAIL_OMITTED.length - kept.length;
  var total = kept.reduce(function (n, p) { return n + p.length; }, 0);
  if (total <= budget) {
    return kept.concat([DETAIL_OMITTED]).join('；');
  }
  var later = kept.slice(1);
  var laterTotal = later.reduce(function (n, p) {
    return n + p.length;
  }, 0);
  var firstMin = Math.min(kept[0].length, DETAIL_FIRST_MIN_CHARS);
  var allocs;
  if (laterTotal <= budget - firstMin) {
    // 先截首段、后段保全：首段拿剩余预算
    allocs = [budget - laterTotal].concat(later.map(function (p) {
      return p.length;
    }));
  } else {
    // 后段本身超限：首段保底头部，后段均分（短段让出份额）
    allocs = [firstMin];
    var rest = budget - firstMin;
    var pending = later.map(function (p, i) {
      return { i: i, len: p.length };
    });
    var laterAlloc = later.map(function () { return 0; });
    while (pending.length) {
      var share = Math.floor(rest / pending.length);
      var small = pending.filter(function (x) { return x.len <= share; });
      if (!small.length) {
        pending.forEach(function (x, j) {
          laterAlloc[x.i] = share + (j < rest - share * pending.length
            ? 1 : 0);
        });
        break;
      }
      small.forEach(function (x) {
        laterAlloc[x.i] = x.len;
        rest -= x.len;
      });
      pending = pending.filter(function (x) { return x.len > share; });
    }
    allocs = allocs.concat(laterAlloc);
  }
  return kept.map(function (p, i) {
    return _sliceDetailPart(p, allocs[i]);
  }).concat([DETAIL_OMITTED]).join('；');
}
/**
 * _capDetail — detail 入口统一封顶（R7 工程）：首条新建、同 key
 * 替换、updateOnly 刷新三入口全走这里，不许只在别名拼接时
 * 封顶、长 detail 从首条/替换直入。未超限原文逐字保留
 * （含段间空格），超限按「；」分段截首段+省略标记。
 */
function _capDetail(detail) {
  var raw = String(detail == null ? '' : detail);
  if (raw.length <= DETAIL_MAX_CHARS &&
      raw.split('；').length <= DETAIL_MAX_SEGMENTS) {
    return raw;
  }
  var extracted = _extractDetailParts(raw, false);
  // 空段洪水（R8 必须改）：全是分隔符/空白时无证据段，只落
  // 省略标记，不许 slice 回 800 个「；」冒充 801 段 detail。
  if (!extracted.parts.length) return DETAIL_OMITTED;
  return _capDetailParts(
    extracted.parts, extracted.truncated, false);
}
/**
 * _appendDetailSegment — 别名合并 detail 拼接（R6/R7/R8）：
 * 新段先按「；」拆子段再拼入统一封顶——别名 detail 自带
 * 20 子段时按子段计数，不许整串当一段绕过段数封顶
 * （a；×2500、；×5000 空段洪水同理，全空子段不拼、不动
 * 原文）。已有省略标记先摘除再重封顶——首条长 detail 已
 * 截断带标记时，后到 detail-B 不许因标记在位被整段吞掉；
 * 重封顶先截首段保后段，标记按需重新落位。
 */
function _appendDetailSegment(entry, segment) {
  var seg = String(segment == null ? '' : segment).trim();
  if (!seg) return;
  var parts = entry.detail
    ? entry.detail.split('；').map(function (x) { return x.trim(); })
        .filter(Boolean)
    : [];
  var hadOmitted = parts.indexOf(DETAIL_OMITTED) >= 0;
  parts = parts.filter(function (x) { return x !== DETAIL_OMITTED; });
  var extracted = _extractDetailParts(seg, true);
  if (!extracted.count) return; // 全空子段无新证据，原文不动
  var subParts = extracted.count > DETAIL_MAX_SEGMENTS
    ? extracted.parts.concat([extracted.last])
    : extracted.parts;
  if (extracted.count === 1 &&
      parts.indexOf(subParts[0]) >= 0) {
    return;
  }
  entry.detail = _capDetailParts(parts.concat(subParts),
    hadOmitted || extracted.truncated, true);
}

// ── 4. 诊断中心（纯状态机，时钟注入） ─────────────────────────────

export function createDiagCenter(opts) {
  opts = opts || {};
  var maxHistory = opts.maxHistory || 60;
  var suppressMs = opts.suppressMs != null ? opts.suppressMs : 60000;
  var maxToasts = opts.maxToasts || 3;
  var entries = [];
  var nextId = 1;

  function isActive(e) {
    return !e.resolvedAt && !e.dismissedAt && !e.tombstone;
  }
  // prune 淘汰序（低价值先走）：已恢复墓碑 → 已恢复 →
  // 已读/历史墓碑(info/warn) → 已读(info/warn) → 活跃 info →
  // 活跃 warn → 已读墓碑 error → 已读 error → 已读墓碑 crit →
  // 已读 crit。已读 crit 墓碑承载 crit 长时静默，不许比低级别
  // 已读条目先被挤掉导致 crit 无故重弹（R3 工程残留）。
  // 活跃 error/crit 永不淘汰（宁超上限，R1 M4）。
  function prune() {
    while (entries.length > maxHistory) {
      var low = function (e) {
        return e.level === 'info' || e.level === 'warn';
      };
      var tiers = [
        function (e) { return e.tombstone && e.resolvedAt; },
        function (e) { return !!e.resolvedAt; },
        function (e) { return e.tombstone && !e.resolvedAt && low(e); },
        function (e) { return !!e.dismissedAt && low(e); },
        function (e) { return isActive(e) && e.level === 'info'; },
        function (e) { return isActive(e) && e.level === 'warn'; },
        function (e) {
          return e.tombstone && !e.resolvedAt && e.level === 'error';
        },
        function (e) { return !!e.dismissedAt && e.level === 'error'; },
        function (e) {
          return e.tombstone && !e.resolvedAt && e.level === 'crit';
        },
        function (e) { return !!e.dismissedAt && e.level === 'crit'; },
      ];
      var idx = -1;
      for (var t = 0; t < tiers.length && idx < 0; t++) {
        idx = entries.findIndex(tiers[t]);
      }
      if (idx < 0) break; // 全是活跃 error/crit：超上限保留
      entries.splice(idx, 1);
    }
  }

  /**
   * report — 登记一条诊断/通知。同 key 未恢复条目合并。
   * input: {level, source, message, detail, key, tone,
   *   diag(进诊断条,默认 true), historyOnly(只进历史不占活跃),
   *   toast(弹 Toast,默认 true), persistent(条件型:同集不计数、
   *     关闭长时静默), event(一次性:到期自动转历史),
   *   autoResolveMs, throttleMs(高频节流), throttleSignature,
   *   updateOnly(只刷新文案), toastSync(updateOnly 时同步可见
   *   Toast 文案), forceToast(同级状态恶化如 stale→disconnected
   *   突破已读静默真补弹), now}
   */
  function report(input) {
    input = input || {};
    var now = input.now != null ? input.now : Date.now();
    var level = normalizeLevel(input.level);
    var source = String(input.source || 'app');
    var message = String(input.message == null ? '' : input.message);
    var key = String(input.key || (source + '|' + level + '|' + message));
    var hasKey = function (e) {
      return e.key === key || (e.keys && e.keys.indexOf(key) >= 0);
    };
    var entry = entries.find(function (e) {
      return hasKey(e) && !e.resolvedAt;
    });
    // 同来源同文案合并（R4/R5）：不同 key 上报同一问题（如训练
    // 接口两条路径）只留一行，展开无重复、计数与行数对账；新 key
    // 记为别名，任一 key resolve/updateOnly 都命中同一条目。
    // 通用人话桶不作合并键（R5）：不同原文同桶不合并，原文逐字
    // 相同或具体摘要相同才合并。别名封顶 8（主 key 永保留）。
    var mergedAlias = false;
    // updateOnly 只认 key/别名（R6 工程）：不走文案合并，不许
    // 凭同文案劫持另一条目改文案/降级；无 key 命中返回 null。
    if (!entry && message && !input.updateOnly) {
      entry = entries.find(function (e) {
        return !e.resolvedAt && e.source === source &&
          _sameMergeMessage(e.message, message);
      });
      if (entry) {
        mergedAlias = true;
        entry.keys = entry.keys || [entry.key];
        if (entry.keys.indexOf(key) < 0) {
          if (entry.keys.length >= 8) entry.keys.splice(1, 1);
          entry.keys.push(key);
        }
      }
    }
    // updateOnly 不存在口径（R5）：无未恢复条目时不新建、不计数、
    // 不弹 Toast，返回 null（断连注记/年龄刷新只刷已有条目）。
    if (!entry && input.updateOnly) return null;
    var isNew = !entry;
    if (isNew) {
      entry = {
        id: nextId++, key: key, keys: [key],
        level: level, tone: input.tone || level,
        source: source, message: message,
        detail: _capDetail(input.detail || ''),
        count: 0, firstAt: now, lastAt: now, lastReportAt: 0,
        diag: input.diag !== false, historyOnly: !!input.historyOnly,
        persistent: !!input.persistent,
        event: !input.persistent && !!input.event,
        autoResolveAt: 0, dismissedAt: 0, dismissedLevel: null,
        resolvedAt: 0, resolveNote: '', toastExpiresAt: 0,
        toastMessage: '', toastDetail: '', toastCount: 0,
        tombstone: false,
      };
      entries.push(entry);
    }
    if (input.updateOnly && entry.count > 0) {
      // 只刷新文案/级别（如陈旧年龄、断连注记）：不计数、不重弹、
      // 不解除已读静默。toastSync 时可见 Toast 文案同步更新
      // （断连详情补记不许 Toast 与诊断行口径不一致，R3 E2）；
      // 默认不 sync，陈旧年龄逐秒刷新不改 Toast 快照防重复播报。
      // 不降级不覆盖（R6 工程）：低级别 updateOnly 整单不生效，
      // 不许把 crit 行改成 warn 文案/详情；空 detail 不清已有
      // 证据（toast() 未指定 detail 时传空串同理）。
      if (levelRank(level) < levelRank(entry.level)) return entry;
      if (message) entry.message = message;
      if (typeof input.detail === 'string' && input.detail.trim()) {
        entry.detail = _capDetail(input.detail);
      }
      entry.level = level;
      if (input.tone) entry.tone = input.tone;
      if (input.toastSync && entry.toastExpiresAt > now &&
          !entry.dismissedAt && !entry.resolvedAt) {
        entry.toastMessage = _toastSnapshotMessage(entry.message);
        entry.toastDetail = entry.detail;
      }
      return entry;
    }
    // freshness 单活（R4）：stale crit 与 disconnected crit 不并存
    // ——状态迁移取代旧条目（转历史留痕、旧 Toast 立即收），
    // 只补弹新状态一条。updateOnly 只刷新文案不触发取代。
    if (source === 'freshness' && input.persistent) {
      entries.forEach(function (e) {
        if (e.id !== entry.id && e.source === 'freshness' &&
            e.persistent && !e.resolvedAt) {
          e.resolvedAt = now;
          e.resolveNote = '状态已迁移';
          e.toastExpiresAt = 0;
          e.autoResolveAt = 0;
        }
      });
    }
    // 高频节流（M2）：5s 内同签名同级别不计数不重弹；签名变化
    // （新错误文案/详情）或级别升级立即放行。
    var sig = input.throttleSignature != null
      ? String(input.throttleSignature)
      : level + '|' + message + '|' +
        _capDetail(String(input.detail || ''));
    if (!isNew && input.throttleMs && entry.count > 0 &&
        now - entry.lastReportAt < input.throttleMs &&
        entry._throttleSig === sig &&
        levelRank(level) <= levelRank(entry.level)) {
      return entry;
    }
    entry._throttleSig = sig;
    entry.lastReportAt = now;

    // 升级判定与已读级别比（M4）：crit 已读→降 warn→回 crit
    // 不是升级（用户读过 crit）；warn 已读→crit 才是。
    var escalatedVsDismissed = !!entry.dismissedAt &&
      levelRank(level) > levelRank(entry.dismissedLevel || entry.level);
    // persistent 同集不计数（M6：轮询失败 count 是集数不是次数，
    // 状态迁移只更新级别/文案）；普通复发才计数。
    var sameEpisode = !isNew && entry.persistent && input.persistent;
    if (!sameEpisode) entry.count += 1;
    if (isNew) entry.count = 1;
    entry.lastAt = now;
    if (mergedAlias) {
      // 合并取最可见（R5 工程）：级别取高、文案随高级别一方；
      // detail 不同保留首条并拼接，不许后到一方覆盖丢证据。
      // 具体桶逐字不同 message（R6 工程，如 HTTP 500 双路径）
      // 拼进 detail 保留区分证据，不许只剩首条路径；高级别
      // 一方换文案时旧文案同样拼入。拼接封顶见
      // _appendDetailSegment。
      var prevMessage = entry.message;
      if (input.detail) _appendDetailSegment(entry, input.detail);
      if (message && prevMessage &&
          message.trim() !== prevMessage.trim()) {
        _appendDetailSegment(entry,
          levelRank(level) > levelRank(entry.level)
            ? '另报：' + prevMessage : '另报：' + message);
      }
      if (levelRank(level) > levelRank(entry.level)) {
        entry.level = level;
        if (input.tone) entry.tone = input.tone;
        if (message) entry.message = message;
      }
    } else {
      entry.level = level;
      if (input.tone) entry.tone = input.tone;
      if (message) entry.message = message;
      if (input.detail != null) {
        entry.detail = _capDetail(String(input.detail));
      }
    }
    if (!isNew) {
      // 可见性取最可见（R5）：historyOnly/diag:false 的一方不许
      // 吞掉活跃 crit——diag 取或、historyOnly 取与（双方都只进
      // 历史才只进历史）。
      entry.diag = entry.diag || input.diag !== false;
      entry.historyOnly = entry.historyOnly && !!input.historyOnly;
      if (mergedAlias) {
        // 别名合并 persistent 取或（R6 工程）：任一 persistent
        // 即条件型，清 event/autoResolveAt；另一方显式
        // persistent:false/event:true 也不许把条件型洗成事件型
        // 到期转历史。双序 tick 61s 仍活跃（单测）。
        entry.persistent = entry.persistent ||
          input.persistent === true;
        if (entry.persistent) {
          entry.event = false;
          entry.autoResolveAt = 0;
        } else if (input.event === false) {
          // 非 persistent 时条件型（非事件）一方同样取最可见：
          // 不许事件型一方带上自动转历史。
          entry.event = false;
          entry.autoResolveAt = 0;
        }
      } else if (input.persistent === true) {
        // 同 key 显式转换定版（R6 工程）：显式 persistent:true
        // 转条件型清 event/autoResolveAt；显式 false 转出
        // persistent（event 按显式值，未指定保持原 event）；
        // 未指定（undefined）保持原 persistent/event 不动——
        // toast() 未指定传 undefined，不冒充显式 false。
        entry.persistent = true;
        entry.event = false;
        entry.autoResolveAt = 0;
      } else if (input.persistent === false) {
        entry.persistent = false;
        if (input.event != null) entry.event = !!input.event;
        if (!entry.event) entry.autoResolveAt = 0;
      } else if (input.event != null && !entry.persistent) {
        entry.event = !!input.event;
        if (!entry.event) entry.autoResolveAt = 0;
      }
    }

    var suppressed = false;
    // forceToast：同级恶化（stale crit → disconnected crit）是新
    // 状态不是复发，已读静默不许吞掉补弹（R3 E2）；解除已读让
    // 诊断行与 Toast 同步回到活跃口径。
    // forceToast 语义收紧（R4）：toast:false 时 forceToast 无效
    // ——不补弹也不解除已读静默；updateOnly 永不弹（上方已返回）。
    var forceToast = !!input.forceToast && input.toast !== false;
    if (entry.dismissedAt && !escalatedVsDismissed && !forceToast) {
      // persistent 长时静默（E8）：同级/降级不再弹，升级才重弹；
      // 非 persistent 抑制窗内不重弹，窗外复发重弹。
      suppressed = entry.persistent
        ? true
        : (now - entry.dismissedAt < suppressMs);
    }
    if (!suppressed) {
      entry.dismissedAt = 0;
      entry.dismissedLevel = null;
      entry.tombstone = false;
      if (input.toast !== false) {
        entry.toastExpiresAt = now + toastDurationMs(level);
        entry.toastMessage = _toastSnapshotMessage(entry.message);
        entry.toastDetail = entry.detail;
        entry.toastCount = entry.count;
      } else if (entry.toastExpiresAt > now) {
        entry.toastCount = entry.count; // 可见 Toast 只更新 ×N
      }
    }
    if (entry.event) {
      var autoMs = input.autoResolveMs != null ? input.autoResolveMs
        : Math.max(toastDurationMs(level), level === 'info' ? 10000 : 60000);
      entry.autoResolveAt = now + autoMs;
    }
    prune();
    return entry;
  }

  function dismiss(id, now) {
    var e = entries.find(function (x) { return x.id === id; });
    if (!e || e.resolvedAt) return null;
    e.dismissedAt = now != null ? now : Date.now();
    e.dismissedLevel = e.level;
    e.toastExpiresAt = 0;
    return e;
  }

  function dismissAll(now) {
    var t = now != null ? now : Date.now();
    var n = 0;
    entries.forEach(function (e) {
      if (!e.resolvedAt && !e.dismissedAt && e.diag && !e.historyOnly) {
        e.dismissedAt = t; e.dismissedLevel = e.level;
        e.toastExpiresAt = 0; n++;
      }
    });
    return n;
  }

  /** resolveKey — 条件恢复（如数据回 live、上报成功）：转历史。 */
  function resolveKey(key, note, now) {
    var e = entries.find(function (x) {
      return !x.resolvedAt &&
        (x.key === key || (x.keys && x.keys.indexOf(key) >= 0));
    });
    if (!e) return null;
    e.resolvedAt = now != null ? now : Date.now();
    e.resolveNote = note || '';
    e.toastExpiresAt = 0;
    e.autoResolveAt = 0;
    return e;
  }

  /**
   * clearHistory — 只清已恢复；已读条目留墓碑（历史列表不再显示，
   * 但抑制/静默状态保留，清历史不许绕过静默让常驻警告立刻重弹）。
   * 活跃条目不许一键抹掉。返回清掉+墓碑化条数。
   */
  function clearHistory() {
    var n = 0;
    entries = entries.filter(function (e) {
      if (e.resolvedAt && !e.tombstone) { n++; return false; }
      return true;
    });
    entries.forEach(function (e) {
      if (!e.resolvedAt && (e.dismissedAt || e.historyOnly) && !e.tombstone) {
        e.tombstone = true; n++;
      }
    });
    return n;
  }

  /** tick — 事件型条目到期自动转历史（M5）；返回变化条数。 */
  function tick(now) {
    var t = now != null ? now : Date.now();
    var n = 0;
    entries.forEach(function (e) {
      if (e.event && !e.resolvedAt && e.autoResolveAt &&
          e.autoResolveAt <= t) {
        e.resolvedAt = t;
        e.resolveNote = e.resolveNote || '事件结束';
        e.toastExpiresAt = 0;
        e.autoResolveAt = 0;
        n++;
      }
    });
    if (n) prune();
    return n;
  }

  function activeDiags() {
    return entries
      .filter(function (e) {
        return e.diag && !e.historyOnly && isActive(e);
      })
      .sort(function (a, b) {
        return levelRank(b.level) - levelRank(a.level) || b.lastAt - a.lastAt;
      });
  }

  function visibleToasts(now) {
    var t = now != null ? now : Date.now();
    var sorted = entries
      .filter(function (e) {
        return !e.dismissedAt && !e.resolvedAt && !e.tombstone &&
          e.toastExpiresAt > t;
      })
      .sort(function (a, b) {
        return levelRank(b.level) - levelRank(a.level) || b.lastAt - a.lastAt;
      });
    // 同来源同文案 Toast 只弹一条（R4，与诊断行合并同口径）
    var seen = Object.create(null);
    return sorted.filter(function (e) {
      var k = _toastDedupeKey(e);
      if (seen[k]) return false;
      seen[k] = true;
      return true;
    }).slice(0, maxToasts);
  }

  function toastOverflow(now) {
    var t = now != null ? now : Date.now();
    var seen = Object.create(null);
    var total = entries.filter(function (e) {
      if (e.dismissedAt || e.resolvedAt || e.tombstone ||
          e.toastExpiresAt <= t) return false;
      var k = _toastDedupeKey(e);
      if (seen[k]) return false;
      seen[k] = true;
      return true;
    }).length;
    return Math.max(0, total - maxToasts);
  }

  /** history — 全部非墓碑条目（对账用，含活跃）。 */
  function history() {
    return entries.filter(function (e) { return !e.tombstone; })
      .slice().sort(function (a, b) { return b.lastAt - a.lastAt; });
  }

  /**
   * historyEntries — 历史列表口径（E5 去重）：只含已恢复/已读/
   * 只进历史条目，活跃条目已在活跃列表展示、不在历史重复出现。
   */
  function historyEntries() {
    return entries.filter(function (e) {
      return !e.tombstone && (e.diag || e.historyOnly) &&
        (e.resolvedAt || e.dismissedAt || e.historyOnly);
    }).slice().sort(function (a, b) { return b.lastAt - a.lastAt; });
  }

  function counts() {
    var active = activeDiags();
    return {
      active: active.length,
      dismissed: entries.filter(function (e) {
        return e.dismissedAt && !e.resolvedAt && !e.tombstone;
      }).length,
      resolved: entries.filter(function (e) {
        return !!e.resolvedAt && !e.tombstone;
      }).length,
      total: entries.length,
      diagTotal: entries.filter(function (e) {
        return (e.diag || e.historyOnly) && !e.tombstone;
      }).length,
      history: historyEntries().length,
      worstLevel: active.length ? active[0].level : null,
    };
  }

  /** 下一个需要重渲染的时刻（Toast 到期/事件转历史），无则 Infinity。 */
  function nextWakeAt(now) {
    var t = now != null ? now : Date.now();
    var next = Infinity;
    entries.forEach(function (e) {
      if (e.resolvedAt || e.tombstone) return;
      if (!e.dismissedAt && e.toastExpiresAt > t && e.toastExpiresAt < next) {
        next = e.toastExpiresAt;
      }
      if (e.event && e.autoResolveAt > t && e.autoResolveAt < next) {
        next = e.autoResolveAt;
      }
    });
    return next;
  }

  return {
    report: report, dismiss: dismiss, dismissAll: dismissAll,
    resolveKey: resolveKey, clearHistory: clearHistory, tick: tick,
    activeDiags: activeDiags, visibleToasts: visibleToasts,
    toastOverflow: toastOverflow, history: history,
    historyEntries: historyEntries, counts: counts, nextWakeAt: nextWakeAt,
  };
}

/** HH:MM:SS 本地时钟（诊断条/历史追溯时间）。 */
export function formatClock(ts) {
  var d = new Date(ts);
  if (!Number.isFinite(d.getTime())) return '--:--:--';
  var p = function (v) { return String(v).padStart(2, '0'); };
  return p(d.getHours()) + ':' + p(d.getMinutes()) + ':' + p(d.getSeconds());
}

// ── 5. 单例 + DOM 渲染（键控增量，textContent 构建） ──────────────
// M3：行/Toast 元素按条目 id 复用，逐秒年龄刷新只原地改文本——
// 焦点停在关闭钮上不丢、历史滚动位置保全、Toast 不重复播报
// （内容快照，aria-live 只在新 Toast 插入时触发）。

export const diagCenter = createDiagCenter();
var _historyOpen = false;
var _activeExpanded = false; // 活跃列表展开全部（R3 E1）
var _toastTimer = null;
var _domBound = false;
var _lastRenderSig = '';
var _activeRowCache = Object.create(null);
var _historyRowCache = Object.create(null);
var _toastCache = Object.create(null);

function _el(tag, cls, text) {
  var el = document.createElement(tag);
  if (cls) el.className = cls;
  if (text != null) el.textContent = text;
  return el;
}

function _setText(el, text) {
  if (el && el.textContent !== text) el.textContent = text;
}

function _diagMeta(e, inHistory) {
  var detailSummary = diagDetailSummary(e.detail);
  // 时刻口径（R5）：单集显示最近上报时刻 lastAt，与 Toast/pill
  // 同口径——persistent 状态迁移（stale→disconnected）不许行内
  // 还挂旧状态的 firstAt；多集才显示首–末区间。
  var meta = (e.count > 1
    ? formatClock(e.firstAt) + '–' + formatClock(e.lastAt)
    : formatClock(e.lastAt)) +
    ' · ' + sourceLabelZh(e.source) +
    (detailSummary ? ' · ' + detailSummary : '');
  if (inHistory) {
    meta += e.resolvedAt
      ? ' · 已恢复 ' + formatClock(e.resolvedAt) +
        (e.resolveNote ? '（' + e.resolveNote + '）' : '')
      : (e.dismissedAt
        ? (e.persistent ? ' · 已静默（升级再报）' : ' · 已读 ') +
          formatClock(e.dismissedAt)
        : ' · 历史');
  }
  return meta;
}

/**
 * copyDiagText — 复制真成功判定（R4 工程）：clipboard API 优先，
 * 失败/不可用（非安全上下文无 navigator.clipboard）回退 textarea
 * + execCommand 并查返回值；两路都失败返回 false，UI 显示
 * 「复制失败」不许假成功。deps 可注入供单测（clipboard/document）。
 */
export function copyDiagText(text, deps) {
  deps = deps || {};
  var clip = null;
  var doc = null;
  try {
    clip = deps.clipboard !== undefined ? deps.clipboard
      : (typeof navigator !== 'undefined' ? navigator.clipboard : null);
  } catch (_) { clip = null; }
  try {
    doc = deps.document !== undefined ? deps.document
      : (typeof document !== 'undefined' ? document : null);
  } catch (_) { doc = null; }
  function fallback() {
    // 恒返回 boolean、永不抛（R5 工程）：appendChild/createElement/
    // select/execCommand 任一抛错都判失败，不许冒泡成未捕获异常
    // 或让按钮停在假成功文案。textarea 抢焦后归还原焦点。
    var ta = null;
    var prevFocus = null;
    try {
      if (!doc || !doc.createElement || !doc.body) return false;
      prevFocus = doc.activeElement || null;
      ta = doc.createElement('textarea');
      ta.value = text;
      ta.setAttribute('readonly', '');
      ta.style.position = 'fixed';
      ta.style.opacity = '0';
      doc.body.appendChild(ta);
      ta.select();
      if (ta.setSelectionRange) ta.setSelectionRange(0, text.length);
      return !!(doc.execCommand && doc.execCommand('copy'));
    } catch (_) {
      return false;
    } finally {
      try { if (ta) ta.remove(); } catch (_) { /* 移除失败不改判定 */ }
      try {
        if (prevFocus && prevFocus.focus &&
            (!doc.contains || doc.contains(prevFocus))) {
          prevFocus.focus({ preventScroll: true });
        }
      } catch (_) { /* 回焦失败不改判定 */ }
    }
  }
  var result;
  try {
    var writeText = clip && clip.writeText;
    if (writeText) {
      var r = null;
      var syncFailed = false;
      try {
        r = writeText.call(clip, text);
      } catch (_) {
        syncFailed = true; // 同步抛错 → 走 textarea 回退
      }
      var thenFn = null;
      if (!syncFailed) {
        try {
          // thenable 的 then getter 可能抛错（R6 顺手）：取不到
          // then 不算成功证据，走 textarea 回退真判定，
          // 不许冒泡成假失败/未捕获异常。
          thenFn = r && r.then;
        } catch (_) {
          syncFailed = true;
        }
      }
      if (!syncFailed && typeof thenFn === 'function') {
        result = Promise.resolve(r).then(
          function () { return true; },
          function () { return fallback(); });
      } else {
        // 非 Promise 返回不算成功证据（R5）：回退 textarea 真判定
        result = Promise.resolve(fallback());
      }
    } else {
      result = Promise.resolve(fallback());
    }
  } catch (_) {
    // clip.writeText 本身是抛错 getter 等同步异常同样回退，
    // 不许直接判失败丢掉 textarea 路径（R6 顺手）。
    result = Promise.resolve(fallback());
  }
  // 恒 resolve boolean，永不 reject（R5）
  return result.then(function (v) { return !!v; },
    function () { return false; });
}

function _wireCopyButton(copy, getText) {
  copy.addEventListener('click', function () {
    var text;
    try { text = getText(); } catch (_) { text = null; }
    if (text == null) return;
    function show(okCopy) {
      copy.textContent = okCopy ? '已复制' : '复制失败';
      copy.title = okCopy ? '复制详情（原文）'
        : '复制失败：浏览器拒绝剪贴板，请悬浮查看原文';
      copy.setAttribute('aria-live', 'polite');
      setTimeout(function () { copy.textContent = '复制'; }, 1800);
    }
    // 按钮层再 catch 一道（R5）：任何意外 reject 都显「复制失败」
    copyDiagText(text).then(show, function () { show(false); });
  });
}

function _buildDiagRow(inHistory) {
  var row = _el('div', 'diag-row');
  var chip = _el('span', 'diag-chip');
  var main = _el('div', 'diag-row-main');
  var head = _el('div', 'diag-row-head');
  var msg = _el('span', 'diag-row-msg');
  var count = _el('span', 'diag-count');
  head.appendChild(msg);
  head.appendChild(count);
  var meta = _el('div', 'diag-row-meta');
  main.appendChild(head);
  main.appendChild(meta);
  row.appendChild(chip);
  row.appendChild(main);
  // 复制详情常显（R3 E5）：不藏在 hover/条件里，键盘 Tab 可达；
  // 原文（未人话摘要的 message/detail）全量进剪贴板。
  var copy = _el('button', 'diag-copy', '复制');
  copy.type = 'button';
  copy.title = '复制详情（原文）';
  _wireCopyButton(copy, function () {
    var e = row._entry;
    if (!e) return null;
    return (e.message || '') +
      (e.detail ? '\n' + e.detail : '') +
      '\n来源 ' + e.source + ' · ' + formatClock(e.lastAt);
  });
  row.appendChild(copy);
  var close = null;
  if (!inHistory) {
    close = _el('button', 'diag-close', '×');
    close.type = 'button';
    close.addEventListener('click', function () {
      if (row._entry) dismissDiag(row._entry.id);
    });
    row.appendChild(close);
  }
  row._refs = { chip: chip, msg: msg, count: count, meta: meta,
    copy: copy, close: close };
  return row;
}

function _updateDiagRow(row, e, inHistory) {
  row._entry = e;
  var stateCls = e.resolvedAt ? ' is-resolved'
    : (e.dismissedAt ? ' is-dismissed' : '');
  row.className = 'diag-row diag-tone-' + safeClassToken(e.tone) +
    ' diag-level-' + e.level + stateCls;
  var r = row._refs;
  _setText(r.chip, levelLabel(e.level));
  // 主文案人话摘要（英文 err.message 不糊脸），原文在 title/复制
  _setText(r.msg, humanizeDetail(e.message) || e.message);
  _setText(r.count, e.count > 1 ? '×' + e.count : '');
  r.count.style.display = e.count > 1 ? '' : 'none';
  _setText(r.meta, _diagMeta(e, inHistory));
  // 原始报错全文 hover；复制按钮常显（R3 E5）
  row.title = '来源 ' + e.source + ' · ' + e.message +
    (e.detail ? ' · ' + e.detail : '');
  r.copy.setAttribute('aria-label', '复制诊断详情：' + e.message);
  if (r.close) {
    r.close.setAttribute('aria-label', '关闭诊断：' + e.message);
    r.close.title = e.persistent
      ? '关闭并长时静默（级别升级会再报）' : '关闭（历史可追溯）';
  }
}

/**
 * _syncRows — 键控同步容器子行：复用/原地更新/增删；顺序未变
 * 不动 DOM 位置（焦点/滚动保全），顺序变化时保全焦点元素。
 */
function _syncRows(container, entries, cache, inHistory, emptyText) {
  var seen = Object.create(null);
  var orderSig = entries.map(function (e) { return e.id; }).join(',');
  var orderChanged = container._orderSig !== orderSig;
  var activeEl = document.activeElement;
  var focusInContainer = activeEl && container.contains(activeEl);
  entries.forEach(function (e) {
    seen[e.id] = true;
    var row = cache[e.id];
    if (!row) {
      row = _buildDiagRow(inHistory);
      cache[e.id] = row;
    }
    _updateDiagRow(row, e, inHistory);
    if (orderChanged || row.parentNode !== container) {
      container.appendChild(row);
    }
  });
  Object.keys(cache).forEach(function (id) {
    if (!seen[id]) {
      if (cache[id].parentNode === container) cache[id].remove();
      delete cache[id];
    }
  });
  // 空态/更多提示行（单例复用，不进 cache）。emptyText 可为
  // 字符串，或 {text, buttonLabel, expanded, onClick}——活跃
  // 「还有 N 条」必须是可展开按钮，不许指向不含活跃的历史
  // （R3 E1）。
  var note = container._noteEl;
  if (emptyText) {
    if (!note) {
      note = _el('div', 'diag-empty');
      note._text = _el('span', 'diag-empty-text');
      note._btn = _el('button', 'diag-more-btn');
      note._btn.type = 'button';
      note.appendChild(note._text);
      note.appendChild(note._btn);
      container._noteEl = note;
    }
    if (typeof emptyText === 'object') {
      _setText(note._text, emptyText.text || '');
      _setText(note._btn, emptyText.buttonLabel || '');
      note._btn.style.display = emptyText.buttonLabel ? '' : 'none';
      note._btn.setAttribute('aria-expanded',
        emptyText.expanded ? 'true' : 'false');
      note._btn.onclick = emptyText.onClick || null;
    } else {
      _setText(note._text, emptyText);
      note._btn.style.display = 'none';
      note._btn.onclick = null;
    }
    if (note.parentNode !== container || orderChanged) {
      container.appendChild(note);
    }
  } else if (note && note.parentNode === container) {
    note.remove();
  }
  container._orderSig = orderSig;
  if (focusInContainer && document.activeElement !== activeEl) {
    if (document.contains(activeEl)) {
      activeEl.focus();
    } else {
      /* 聚焦行被删（条目解决/消失）：焦点同步落回容器内首个
       * 可聚焦元素，不许掉到 body 出界（抽屉 Tab 陷阱靠此）。 */
      var next = container.querySelector(
        'button:not([disabled]),a[href],[tabindex]:not([tabindex="-1"])');
      if (next) next.focus();
    }
  }
}

/**
 * pillSummaryText — pill 文案适配（R6 体验）：压图面收窄到
 * 168px 时主动缩略为「⚠ 诊断 N条·级别」完整显示，不许长文案
 * 被 ellipsis 硬截成半句；完整文案进 title/aria-label。
 * 非收窄时保留最严重一条文案。
 */
export function pillSummaryText(count, worstLevel, message, compact) {
  if (!count) return '';
  var head = '⚠ 诊断 ' + count + '条·' + levelLabel(worstLevel);
  if (compact) return head;
  return head + (message ? '：' + message : '');
}
function _applyPillText(summary) {
  var info = summary._pillInfo;
  if (!info) return;
  var compact = summary.classList.contains('is-over-graph');
  _setText(summary, pillSummaryText(info.count, info.worstLevel,
    info.message, compact));
  summary.title = info.count
    ? pillSummaryText(info.count, info.worstLevel, info.message, false)
    : '诊断';
  summary.setAttribute('aria-label', info.count
    ? '查看诊断，' + info.count + ' 条活跃，最严重' +
      levelLabel(info.worstLevel) +
      (info.message ? '：' + info.message : '')
    : '诊断');
}

/**
 * _positionSummaryPill — 小窗摘要 pill 避让（R3 E3 / R5 真避让）：
 * 候选停靠位（贴底 / 工具栏上方 / 拓扑下方 / 拓扑上方，封顶
 * 半屏）逐个按「实际抬升后矩形」评估：优先与工具栏/图层条/HUD
 * 零重叠、与拓扑图面零重叠（overlapTopo=0）；无全避让位时取
 * 遮节点 chip 最少者并加 is-over-graph 真收窄（CSS 限宽）。
 * is-over-graph 按实际矩形判定，不再按未抬升的贴底矩形误判
 * （R4 抬升后压图面 8282px² 却无收窄类）。bottom 只在目标
 * 变化时写入，避免逐秒 transition 抖动。
 */
function _positionSummaryPill() {
  var summary = document.getElementById('diag-summary');
  if (!summary || !summary.classList.contains('has-active')) return;
  if (window.innerWidth > BREAKPOINTS.compact) {
    summary.style.bottom = '';
    summary.classList.remove('is-over-graph');
    _applyPillText(summary);
    return;
  }
  var curBottom = parseFloat(summary.style.bottom) || 12;
  var cur = summary.getBoundingClientRect();
  if (!cur.width || !cur.height) return;
  // 贴底基准矩形（bottom=12 时的位置），候选位由此平移评估
  var base = { left: cur.left, right: cur.right, width: cur.width,
    height: cur.height, top: cur.top + (curBottom - 12),
    bottom: cur.bottom + (curBottom - 12) };
  var bars = [];
  // 全部卡头都避让：拓扑卡头不在集内时 pill 会停到卡头上盖
  // 标题/新鲜度徽标（R5 探针抓修）；拓扑提示 footer strip
  // （.topo-legend，图面底部提示/复位按钮）同样进避让集
  // （R6 体验），不许 pill 停在提示条上盖字；工作区导航
  // 同理不许盖住观察/分析入口。
  document.querySelectorAll(
    '.card-header, .topo-legend, #workspace-nav, #vis-layer-bar, #drive-hud')
    .forEach(function (bar) {
      var r = bar.getBoundingClientRect();
      if (r.width && r.height) bars.push(r);
    });
  var topoEl = document.getElementById('topo');
  var topo = topoEl ? topoEl.getBoundingClientRect() : null;
  if (topo && (!topo.width || !topo.height)) topo = null;
  var chips = [];
  if (topo) {
    document.querySelectorAll('#topo .topo-chip').forEach(function (c) {
      var r = c.getBoundingClientRect();
      if (r.width && r.height) chips.push(r);
    });
  }
  var vh = window.innerHeight;
  var cap = Math.floor(vh * 0.5);
  var candidates = [12];
  bars.forEach(function (r) {
    candidates.push(Math.round(vh - r.top + 8));
  });
  if (topo) {
    // 拓扑下方停靠：pill 顶边落在拓扑底边下 8px
    candidates.push(Math.round(vh - (topo.bottom + 8) - base.height));
    // 拓扑上方停靠：pill 底边落在拓扑顶边上 8px
    candidates.push(Math.round(vh - topo.top + 8));
  }
  function overlapArea(a, b) {
    var w = Math.min(a.right, b.right) - Math.max(a.left, b.left);
    var h = Math.min(a.bottom, b.bottom) - Math.max(a.top, b.top);
    return (w > 0 && h > 0) ? w * h : 0;
  }
  function rectAt(lift, width) {
    var dy = lift - 12;
    return { left: base.left, right: base.left + width,
      top: base.top - dy, bottom: base.bottom - dy };
  }
  var seenLift = Object.create(null);
  var best = null;
  candidates.forEach(function (lift) {
    if (lift < 12 || lift > cap || seenLift[lift]) return;
    seenLift[lift] = true;
    var full = rectAt(lift, base.width);
    var barOverlap = bars.reduce(function (sum, r) {
      return sum + overlapArea(full, r);
    }, 0);
    var topoOverlap = topo ? overlapArea(full, topo) : 0;
    // 压图面时按收窄后宽度评估遮节点面积：CSS is-over-graph
    // 限宽 168，缩略文案实际约 144 内（R6），按 144 评估
    // 不高估遮挡、也不低估到盖节点。
    var effWidth = topoOverlap > 0
      ? Math.min(base.width, 144) : base.width;
    var eff = rectAt(lift, effWidth);
    var chipOverlap = chips.reduce(function (sum, r) {
      return sum + overlapArea(eff, r);
    }, 0);
    var score = [barOverlap > 0 ? 1 : 0,
      topoOverlap > 0 ? 1 : 0,
      chipOverlap, topoOverlap, Math.abs(lift - 12)];
    if (!best) { best = { lift: lift, score: score,
      topoOverlap: topoOverlap }; return; }
    for (var i = 0; i < score.length; i++) {
      if (score[i] < best.score[i]) {
        best = { lift: lift, score: score, topoOverlap: topoOverlap };
        break;
      }
      if (score[i] > best.score[i]) break;
    }
  });
  if (!best) best = { lift: 12, topoOverlap: 0 };
  // is-over-graph 按实际抬升矩形判定（R5），与收窄同进退；
  // 收窄同帧换缩略文案完整显示（R6），不硬截长文案。
  summary.classList.toggle('is-over-graph', best.topoOverlap > 0);
  _applyPillText(summary);
  if (Math.abs(best.lift - curBottom) > 1) {
    summary.style.bottom = best.lift + 'px';
  }
}
var _pillRaf = 0;
var _pillFocusUntil = 0; // pill 点击后焦点守护窗（防重渲染吞焦点）
function _schedulePillPosition() {
  if (_pillRaf) return;
  _pillRaf = requestAnimationFrame(function () {
    _pillRaf = 0;
    _positionSummaryPill();
  });
}

/**
 * _syncSummaryPill — pill 可见性/文案单处同步（R5）：每次
 * renderDiag 都同步，不依赖渲染签名变化——活跃条目存在时
 * pill 必须可见，不许因签名未变/类被覆盖而长期不可见
 * （R4 探针等 summary 可见 30s 超时）。
 */
function _syncSummaryPill() {
  var summary = document.getElementById('diag-summary');
  if (!summary) return;
  var c = diagCenter.counts();
  var active = diagCenter.activeDiags();
  var showSummary = c.active > 0;
  summary.className = 'diag-summary' + (showSummary ? ' has-active' : '') +
    (c.worstLevel ? ' diag-worst-' + c.worstLevel : '') +
    (summary.classList.contains('is-over-graph')
      ? ' is-over-graph' : '');
  document.body.classList.toggle('diag-pill-docked', showSummary);
  summary._pillInfo = {
    count: showSummary ? c.active : 0,
    worstLevel: c.worstLevel,
    message: active[0] ? active[0].message : '',
  };
  _applyPillText(summary);
  if (showSummary) _schedulePillPosition();
}

function _renderDiagBar() {
  var bar = document.getElementById('diag-bar');
  var c = diagCenter.counts();
  var active = diagCenter.activeDiags();
  _syncSummaryPill();
  if (!bar) return;
  bar.style.display = c.diagTotal ? '' : 'none';
  bar.className = 'diag-bar' + (c.worstLevel ? ' diag-worst-' + c.worstLevel : '');
  var title = document.getElementById('diag-title');
  if (title) {
    _setText(title, c.active ? '诊断 ' + c.active + '条' : '诊断 · 无活跃');
    title.title = c.active ? '诊断 · ' + c.active + ' 条活跃' : '诊断 · 无活跃问题';
  }
  var list = document.getElementById('diag-list');
  if (list) {
    // 活跃默认 3 条 + 可展开全部（R3 E1）：第 4 条起必须可达，
    // 不许再指向只含已恢复/已读的历史列表。
    if (active.length <= 3) _activeExpanded = false;
    var shown = _activeExpanded ? active : active.slice(0, 3);
    var note = '';
    if (active.length > 3) {
      note = {
        text: _activeExpanded
          ? '活跃 ' + active.length + ' 条已全部显示 '
          : '还有 ' + (active.length - 3) + ' 条活跃未显示 ',
        buttonLabel: _activeExpanded ? '收起活跃列表' : '展开全部活跃',
        expanded: _activeExpanded,
        onClick: function () {
          _activeExpanded = !_activeExpanded;
          _lastRenderSig = '';
          renderDiag();
        },
      };
    } else if (!active.length && c.diagTotal) {
      note = '活跃问题已清，历史可追溯';
    }
    _syncRows(list, shown, _activeRowCache, false, note);
  }
  var hist = document.getElementById('diag-history');
  if (hist) {
    hist.style.display = _historyOpen ? '' : 'none';
    if (_historyOpen) {
      var scrollTop = hist.scrollTop;
      var histEntries = diagCenter.historyEntries();
      _syncRows(hist, histEntries, _historyRowCache, true,
        histEntries.length ? '' : '暂无历史（活跃问题见上方）');
      if (hist.scrollTop !== scrollTop) hist.scrollTop = scrollTop;
    }
  }
  var toggle = document.getElementById('diag-history-toggle');
  if (toggle) {
    _setText(toggle, _historyOpen ? '收起历史' : '历史（' + c.history + '）');
    toggle.setAttribute('aria-expanded', _historyOpen ? 'true' : 'false');
  }
}

function _buildToast() {
  var t = _el('div', 'diag-toast');
  var main = _el('div', 'diag-toast-main');
  var head = _el('div', 'diag-toast-head');
  var chip = _el('span', 'diag-chip');
  var msg = _el('span', 'diag-toast-msg');
  var count = _el('span', 'diag-count');
  head.appendChild(chip);
  head.appendChild(msg);
  head.appendChild(count);
  var meta = _el('div', 'diag-row-meta');
  main.appendChild(head);
  main.appendChild(meta);
  t.appendChild(main);
  var copy = _el('button', 'diag-copy', '复制');
  copy.type = 'button';
  copy.title = '复制详情（原文）';
  _wireCopyButton(copy, function () {
    var e = t._entry;
    if (!e) return null;
    return (e.toastMessage || e.message || '') +
      ((e.toastDetail || e.detail) ? '\n' + (e.toastDetail || e.detail) : '') +
      '\n来源 ' + e.source + ' · ' + formatClock(e.lastAt);
  });
  t.appendChild(copy);
  var close = _el('button', 'diag-close', '×');
  close.type = 'button';
  close.addEventListener('click', function () {
    if (t._entry) dismissDiag(t._entry.id);
  });
  t.appendChild(close);
  t._refs = { chip: chip, msg: msg, count: count, meta: meta,
    copy: copy, close: close };
  return t;
}

function _renderToasts(now) {
  var stack = document.getElementById('toast-stack');
  if (!stack) return;
  var toasts = diagCenter.visibleToasts(now);
  var seen = Object.create(null);
  var orderSig = toasts.map(function (e) { return e.id; }).join(',');
  var orderChanged = stack._orderSig !== orderSig;
  toasts.forEach(function (e) {
    seen[e.id] = true;
    var t = _toastCache[e.id];
    if (!t) {
      t = _buildToast();
      _toastCache[e.id] = t;
    }
    t._entry = e;
    t.className = 'diag-toast diag-tone-' + safeClassToken(e.tone) +
      ' diag-level-' + e.level;
    t.setAttribute('role',
      (e.level === 'error' || e.level === 'crit') ? 'alert' : 'status');
    var r = t._refs;
    _setText(r.chip, levelLabel(e.level));
    // Toast 内容快照：年龄逐秒变化不改 Toast 文本、不重复播报；
    // 状态恶化补弹/toastSync 时快照更新，文案与诊断行一致。
    // 主文案人话摘要，原文 hover/复制（R3 E2/E5）。
    _setText(r.msg, humanizeDetail(e.toastMessage || e.message) ||
      e.toastMessage || e.message);
    var tc = e.toastCount || e.count;
    _setText(r.count, tc > 1 ? '×' + tc : '');
    r.count.style.display = tc > 1 ? '' : 'none';
    var detailSummary = diagDetailSummary(e.toastDetail || e.detail);
    _setText(r.meta, formatClock(e.lastAt) + ' · ' + sourceLabelZh(e.source) +
      (detailSummary ? ' · ' + detailSummary : '') +
      (e.persistent ? ' · 详情见诊断条' : ''));
    t.title = '来源 ' + e.source + ' · ' + (e.toastMessage || e.message) +
      (e.detail ? ' · ' + e.detail : '');
    r.copy.setAttribute('aria-label',
      '复制通知详情：' + (e.toastMessage || e.message));
    r.close.setAttribute('aria-label', '关闭通知：' + (e.toastMessage || e.message));
    r.close.title = e.persistent
      ? '关闭并长时静默（升级再报，诊断条留痕）' : '关闭（历史可追溯）';
    if (orderChanged || t.parentNode !== stack) stack.appendChild(t);
  });
  Object.keys(_toastCache).forEach(function (id) {
    if (!seen[id]) {
      if (_toastCache[id].parentNode === stack) _toastCache[id].remove();
      delete _toastCache[id];
    }
  });
  var overflow = diagCenter.toastOverflow(now);
  var ov = stack._overflowEl;
  if (overflow > 0) {
    if (!ov) {
      ov = _el('div', 'diag-toast-overflow');
      stack._overflowEl = ov;
    }
    _setText(ov, '还有 ' + overflow + ' 条通知，见诊断条');
    if (ov.parentNode !== stack || orderChanged) stack.appendChild(ov);
  } else if (ov && ov.parentNode === stack) {
    ov.remove();
  }
  stack._orderSig = orderSig;
}

function _bindDiagDom() {
  if (_domBound || typeof document === 'undefined') return;
  var toggle = document.getElementById('diag-history-toggle');
  var readAll = document.getElementById('diag-read-all');
  var clearHist = document.getElementById('diag-clear-history');
  var summary = document.getElementById('diag-summary');
  if (!toggle && !readAll && !clearHist && !summary) return;
  _domBound = true;
  if (toggle) toggle.addEventListener('click', function () {
    _historyOpen = !_historyOpen;
    _lastRenderSig = '';
    renderDiag();
  });
  if (readAll) readAll.addEventListener('click', function () {
    diagCenter.dismissAll();
    _lastRenderSig = '';
    renderDiag();
  });
  if (clearHist) clearHist.addEventListener('click', function () {
    diagCenter.clearHistory();
    _lastRenderSig = '';
    renderDiag();
  });
  // pill 避让随滚动/缩放重算（capture 抓内层滚动容器）
  window.addEventListener('scroll', _schedulePillPosition, true);
  window.addEventListener('resize', _schedulePillPosition);
  if (summary) {
    // mousedown 不让焦点先落 pill，click 后焦点真落诊断条（R4）；
    // 键盘 Enter/Space click 不经 mousedown，同样走下方聚焦。
    summary.addEventListener('mousedown', function (ev) {
      ev.preventDefault();
    });
    summary.addEventListener('click', function () {
      var bar = document.getElementById('diag-bar');
      if (!bar) return;
      bar.setAttribute('tabindex', '-1');
      bar.scrollIntoView({ block: 'nearest', behavior: 'smooth' });
      _pillFocusUntil = Date.now() + 1600;
      var focusBar = function () {
        if (Date.now() > _pillFocusUntil) return;
        var ae = document.activeElement;
        // 只在焦点被重渲染吞回 pill/body 时补聚焦，用户已 Tab
        // 到别处不抢。
        if (ae === summary || ae === document.body || !ae) {
          bar.focus({ preventScroll: true });
        }
      };
      bar.focus({ preventScroll: true });
      requestAnimationFrame(focusBar);
      setTimeout(focusBar, 120);
      setTimeout(focusBar, 450);
    });
  }
}

function _renderSignature(now) {
  var c = diagCenter.counts();
  var parts = [c.active, c.history, c.diagTotal, c.worstLevel || '',
    _historyOpen ? 1 : 0, _activeExpanded ? 1 : 0];
  diagCenter.activeDiags()
    .slice(0, _activeExpanded ? undefined : 3).forEach(function (e) {
    parts.push(e.id, e.level, e.tone, e.message, e.count, e.detail);
  });
  if (_historyOpen) {
    diagCenter.historyEntries().forEach(function (e) {
      parts.push('h' + e.id, e.level, e.message, e.count,
        e.resolvedAt ? 1 : 0, e.dismissedAt ? 1 : 0);
    });
  }
  diagCenter.visibleToasts(now).forEach(function (e) {
    // toastMessage/detail 进签名：同 id 同级文案更新（stale→
    // disconnected）必须重渲染，不许旧文案赖在屏上（R3 E2）
    parts.push('t' + e.id, e.toastCount || e.count, e.level,
      e.toastMessage || '', e.toastDetail || '');
  });
  parts.push('ov' + diagCenter.toastOverflow(now));
  return parts.join('|');
}

export function renderDiag() {
  if (typeof document === 'undefined') return;
  _bindDiagDom();
  var now = Date.now();
  diagCenter.tick(now);
  var sig = _renderSignature(now);
  _syncSummaryPill();
  if (sig !== _lastRenderSig) {
    _lastRenderSig = sig;
    _renderDiagBar();
    _renderToasts(now);
    // pill 焦点守护：重渲染后焦点若被吞回 pill/body，补落诊断条
    if (Date.now() < _pillFocusUntil) {
      var ae = document.activeElement;
      var summaryEl = document.getElementById('diag-summary');
      var barEl = document.getElementById('diag-bar');
      if (barEl && (ae === summaryEl || ae === document.body || !ae)) {
        barEl.setAttribute('tabindex', '-1');
        barEl.focus({ preventScroll: true });
      }
    }
  }
  // 到期重渲染：Toast 收起 / 事件转历史，取最近唤醒时刻。
  if (_toastTimer) { clearTimeout(_toastTimer); _toastTimer = null; }
  var next = diagCenter.nextWakeAt(now);
  if (next !== Infinity) {
    _toastTimer = setTimeout(function () {
      _lastRenderSig = '';
      renderDiag();
    }, Math.max(50, next - now + 20));
  }
}

/** reportDiagEvent — 全站统一上报入口（app/utils/vis 共用）。 */
export function reportDiagEvent(input) {
  var e = diagCenter.report(input);
  renderDiag();
  return e;
}

export function resolveDiag(key, note) {
  var e = diagCenter.resolveKey(key, note);
  if (e) {
    _lastRenderSig = '';
    renderDiag();
  }
  return e;
}

export function dismissDiag(id) {
  var e = diagCenter.dismiss(id);
  if (e) {
    _lastRenderSig = '';
    renderDiag();
  }
  return e;
}
