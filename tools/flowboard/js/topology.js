/**
 * topology.js — F1-C1 拓扑图纯逻辑模块（无 DOM 依赖，可 node 测试）
 *
 * 旧实现是 D3 力导向 + 大球 + 全部边标签：21 节点 / 97 条话题链路挤在
 * 宽扁容器（1920 宽时约 1590×216）里必然糊团、标签重叠、边缘裁半。
 * 本模块提供确定性分层布局：列 = 流水线阶段，列内按度降序 + 名字序
 * 稳定排序，节点为圆角矩形 chip，全部坐标落在容器内（含边距）。
 *
 * 口径约束（与 F0-C3 新鲜度五态一致）：
 *  - statusColor 与 app.js _alivePresentation 同色：live 绿 / stale 琥珀 /
 *    disconnected 红 / demo 紫 / unknown 灰；alive=false 恒红。
 *  - aggregateLinks 不编造关系：孤儿节点无假边（旧实现给孤儿连 hub
 *    假边，已删），自环排除。
 */

import { STAGE, STATE } from './vis/theme/tokens.js';

export var STAGES = [
  { key: 'sim',        label: '仿真·传感', short: '仿真', color: STAGE.sim },
  { key: 'perception', label: '感知',      short: '感知', color: STAGE.perception },
  { key: 'fusion',     label: '融合·定位', short: '融合', color: STAGE.fusion },
  { key: 'prediction', label: '预测·导航', short: '预测', color: STAGE.prediction },
  { key: 'decision',   label: '决策·规划', short: '决策', color: STAGE.decision },
  { key: 'control',    label: '控制·安全', short: '控制', color: STAGE.control },
  { key: 'platform',   label: '平台·监控', short: '平台', color: STAGE.platform },
  { key: 'unknown',    label: '未分组',    short: '未分组', color: STAGE.unknown },
];

/* 按节点名模式分层。顺序敏感：先判更具体的模式，避免
 * safety_control 被 control 抢走（同层无妨）、odd_monitor 被 monitor
 * 抢走（同层无妨）、bev_detection 被 detection 类误判等。
 * 返回 STAGES 的 key；未知节点进 'unknown'（未分组列仅在有未知时出现）。 */
export function stageOf(name) {
  // 驼峰先拆词（laneDetection -> lane_detection），再按 _/- 等分隔符切 token。
  // 短 token（sim/bev/lane/route/tor/odd/ota）只认整词：router 不进决策、
  // quota/total 不进平台（ota 子串）、planet 不进感知（lane 子串）、
  // modder 不进平台（odd 子串）。长词干（≥5）允许 token 前缀，
  // 覆盖 controller/monitoring/planning 类派生名。
  var n = String(name == null ? '' : name)
    .replace(/([a-z0-9])([A-Z])/g, '$1_$2').toLowerCase();
  if (!n) return 'unknown';
  var tokens = n.split(/[^a-z0-9]+/).filter(Boolean);
  // 首 token 优先：逐 token 判定，第一个能归层的 token 决定层级
  // （monitor_perception 是监控、perception_monitor 是感知），
  // 不再全名扫一遍让靠后词抢层。短词只认整词（sim/bev/lane/route/
  // tor/odd/ota/vision/guard：visionary/guardian 不误判），长词干
  // 允许 token 前缀覆盖 controller/monitoring/planning 类派生名。
  // null 原型：token 来自外部节点名，普通对象会让 'constructor' 命中
  // 原型链返回 Object 构造函数，layout 按 STAGES key 过滤后静默吞节点
  // （R3 工程席必须改）。同文件 groups/deg 已是 null 原型、聚合用 Map。
  var EXACT = Object.assign(Object.create(null), {
    sim: 'sim', bev: 'perception', lane: 'perception', vision: 'perception',
    slam: 'fusion', gnss: 'fusion', route: 'decision', tor: 'control',
    guard: 'control', odd: 'platform', ota: 'platform',
  });
  var STEMS = [
    ['flowsim', 'sim'], ['simulator', 'sim'], ['sensor', 'sim'],
    ['perception', 'perception'], ['traversab', 'perception'],
    ['inference', 'perception'], ['detect', 'perception'],
    ['lidar', 'perception'],
    ['camera', 'perception'], ['radar', 'perception'],
    ['segmentation', 'perception'],
    ['fusion', 'fusion'], ['tracker', 'fusion'], ['tracking', 'fusion'],
    ['localization', 'fusion'], ['localisation', 'fusion'],
    ['odometry', 'fusion'],
    ['prediction', 'prediction'], ['predict', 'prediction'],
    ['navigation', 'prediction'], ['navigator', 'prediction'],
    ['situation', 'prediction'], ['forecast', 'prediction'],
    ['behavior', 'decision'], ['behaviour', 'decision'],
    ['planning', 'decision'], ['planner', 'decision'],
    ['decision', 'decision'],
    ['control', 'control'], ['safety', 'control'], ['actuat', 'control'],
    ['steering', 'control'], ['brake', 'control'],
    ['monitor', 'platform'], ['recorder', 'platform'],
    ['record', 'platform'], ['learner', 'platform'],
    ['learning', 'platform'], ['logger', 'platform'],
    ['logging', 'platform'], ['diagnostic', 'platform'],
    ['health', 'platform'], ['watchdog', 'platform'],
    ['bridge', 'platform'], ['gateway', 'platform'],
    ['manager', 'platform'], ['platform', 'platform'],
    ['sysmon', 'platform'], ['telemetry', 'platform'],
  ];
  for (var i = 0; i < tokens.length; i++) {
    var tok = tokens[i];
    if (EXACT[tok]) return EXACT[tok];
    for (var j = 0; j < STEMS.length; j++) {
      if (tok.indexOf(STEMS[j][0]) === 0) return STEMS[j][1];
    }
  }
  return 'unknown';
}

export function stageMeta(key) {
  for (var i = 0; i < STAGES.length; i++) if (STAGES[i].key === key) return STAGES[i];
  return STAGES[STAGES.length - 1];
}

/* 话题端点角色（唯一实现，app.js 以 endpointRoleFromCaps 别名 import）：
 * role 字段优先；否则 caps 位（1=pub, 2=sub）；再否则 freq>0 视为 pub。 */
export function endpointRole(t) {
  if (!t || typeof t !== 'object') return 'unknown';
  if (t.role === 'pub' || t.role === 'sub' || t.role === 'pubsub') return t.role;
  var c = Number(t.caps || t.capabilities || 0);
  if ((c & 1) && (c & 2)) return 'pubsub';
  if (c & 1) return 'pub';
  if (c & 2) return 'sub';
  if (Number(t.freq || 0) > 0) return 'pub';
  return 'unknown';
}

/**
 * aggregateLinks(nodes) — 由 topics pub/sub 构建话题链路并按节点对聚合。
 * 返回 [{source, target, topics:[...], count}]，source/target 为节点名。
 * 自环排除；孤儿节点（无任何 pub/sub 配对）不产生假边；话题列表与
 * 边顺序确定性排序（同输入同输出）。
 */
export function aggregateLinks(nodes) {
  var list = Array.isArray(nodes) ? nodes : [];
  // Map 而非 {}：话题名/节点名叫 __proto__/constructor 时不崩、不污染原型
  var pubs = new Map(), subs = new Map();
  list.forEach(function (node) {
    var name = node && node.name;
    if (!name) return;
    var topics = Array.isArray(node.topics) ? node.topics : [];
    topics.forEach(function (t) {
      var topic = t && (t.topic || t.name);
      if (!topic) return;
      var role = endpointRole(t);
      if (role === 'pub' || role === 'pubsub') {
        if (!pubs.has(topic)) pubs.set(topic, []);
        if (pubs.get(topic).indexOf(name) < 0) pubs.get(topic).push(name);
      }
      if (role === 'sub' || role === 'pubsub') {
        if (!subs.has(topic)) subs.set(topic, []);
        if (subs.get(topic).indexOf(name) < 0) subs.get(topic).push(name);
      }
    });
  });
  var byPair = new Map();
  Array.from(pubs.keys()).sort().forEach(function (topic) {
    var ps = pubs.get(topic), ss = subs.get(topic) || [];
    ps.forEach(function (p) {
      ss.forEach(function (s) {
        if (p === s) return; // 自环排除
        var k = JSON.stringify([p, s]);
        if (!byPair.has(k)) byPair.set(k, { source: p, target: s, topics: [], count: 0 });
        var e = byPair.get(k);
        if (e.topics.indexOf(topic) < 0) e.topics.push(topic);
      });
    });
  });
  var out = Array.from(byPair.keys()).sort().map(function (k) {
    var e = byPair.get(k);
    e.topics.sort();
    e.count = e.topics.length;
    return e;
  });
  return out;
}

/* 节点度（聚合边入+出），布局排序与 chip 右侧小字共用。 */
export function nodeDegrees(nodes, links) {
  var deg = Object.create(null);
  (Array.isArray(nodes) ? nodes : []).forEach(function (n) { if (n && n.name) deg[n.name] = 0; });
  (Array.isArray(links) ? links : []).forEach(function (l) {
    if (!l) return;
    if (deg[l.source] != null) deg[l.source]++;
    if (deg[l.target] != null) deg[l.target]++;
  });
  return deg;
}

/**
 * statusColor(alive, freshnessState) — 与 app.js _alivePresentation 同口径：
 * alive=false 恒红；stale 琥珀、disconnected 红、demo 紫、unknown/无判读
 * 灰，只有 live 才绿。stale 时绝不绿。
 */
export function statusColor(alive, freshnessState) {
  if (alive === false) return STATE.offline;
  switch (freshnessState) {
    case 'live': return STATE.live;
    case 'stale': return STATE.stale;
    case 'disconnected': return STATE.disconnected;
    case 'demo': return STATE.demo;
    default: return STATE.unknown; // unknown / 尚无判读
  }
}

/* chip 标签几何（渲染层与截断共用一处口径）：
 * 左条 3px + 状态点 cx=10 r=3.5，标签 x=17 起；计数 10px mono
 * 右对齐于 w-5（约 6.0px/位）；标签与计数间隙预留 5px。
 * 窄 chip（<84）计数隐藏（渲染层 showCount 同口径），只预留标签起点
 * + 右内边距。字宽按 11.5px 基准保守估算后按实际 fontSize 缩放：
 * W/M 宽字、m/w 次宽、i/l/j 窄字、CJK 全宽（≈字号）、其余非 ASCII
 * 按 0.85 字号——中文名/WWWWWW 不许压计数。 */
export var TOPO_LABEL_X = 17;
export var TOPO_COUNT_RIGHT = 5;
function estCharWidth(ch) {
  if (ch === 'W' || ch === 'M') return 11.4;
  if (ch === 'm' || ch === 'w') return 10.4;
  if (ch === 'i' || ch === 'l' || ch === 'j' || ch === 'I') return 3.2;
  if (ch === 'f' || ch === 't' || ch === 'r') return 4.4;
  if (ch === '.' || ch === ',' || ch === ':') return 3.6;
  if (ch === '-') return 4.6;
  // 符号宽补表（11.5px 基准保守估）：@/% 等宽符号不许压计数
  var SYM = Object.assign(Object.create(null),
            { '@': 10.6, '%': 10.2, '#': 7.8, '&': 8.6, '=': 7.8, '+': 7.8,
              '*': 5.2, '/': 4.0, '\\': 4.0, '|': 3.4, '<': 7.8, '>': 7.8,
              '^': 6.4, '~': 7.2, '$': 7.0, '?': 6.4, '!': 3.6, ';': 3.6,
              "'": 3.6, '"': 4.4, '(': 4.6, ')': 4.6, '[': 4.2, ']': 4.2,
              '{': 5.0, '}': 5.0, '_': 6.9 });
  if (SYM[ch] != null) return SYM[ch];
  if (ch >= '0' && ch <= '9') return 6.9;
  if (ch >= 'A' && ch <= 'Z') return 8.2;
  var cp = ch.codePointAt(0) || 0;
  if (cp > 127) {
    // CJK / 全角：约一个字号宽；其余非 ASCII（西里尔/带音标等）约 0.85 字号
    var wide = (cp >= 0x1100 && cp <= 0x115f) || (cp >= 0x2e80 && cp <= 0xa4cf) ||
               (cp >= 0xac00 && cp <= 0xd7a3) || (cp >= 0xf900 && cp <= 0xfaff) ||
               (cp >= 0xfe30 && cp <= 0xfe6f) || (cp >= 0xff00 && cp <= 0xff60);
    return wide ? 11.5 : 9.8;
  }
  return 6.9; // 其余小写 / 下划线 / 数字 / …
}
export function truncateLabel(name, chipWidth, topicCount, fontSize) {
  var full = String(name == null ? '' : name);
  var scale = (Number(fontSize) > 0 ? Number(fontSize) : 11.5) / 11.5;
  var showCount = chipWidth >= 84;
  var digits = showCount ? String(Math.max(0, topicCount | 0)).length : 0;
  var reserve = showCount
    ? TOPO_LABEL_X + TOPO_COUNT_RIGHT + 5 + digits * 6.0
    : TOPO_LABEL_X + TOPO_COUNT_RIGHT;
  var avail = Math.max(0, chipWidth - reserve);
  var chars = Array.from(full);
  var w = 0, i;
  for (i = 0; i < chars.length; i++) w += estCharWidth(chars[i]) * scale;
  if (w <= avail) return full;
  // 最小保留服从 budget：窄 chip 下不许为了保 2 字探出 chip 压计数
  var budget = avail - estCharWidth('…') * scale;
  w = 0;
  for (i = 0; i < chars.length; i++) {
    var cw = estCharWidth(chars[i]) * scale;
    if (w + cw > budget) break;
    w += cw;
  }
  return chars.slice(0, i).join('') + '…';
}

/* 导出 PNG 新鲜度标注条排版（纯函数可单测）：宽图单行 13px；窄图
 * （w≈320 单行必裁切）拆两行并按估宽缩字号——第一行恒为状态标签
 * （+数据年龄）优先完整，第二行导出时间/节点/链路数。估宽沿用
 * estCharWidth 保守口径（空格/· 均高估），真实渲染只会更窄。 */
function estTextWidth(text, fontSize) {
  var scale = fontSize / 11.5, w = 0;
  Array.from(String(text)).forEach(function (ch) { w += estCharWidth(ch) * scale; });
  return w;
}
export function exportBannerLayout(stateLabel, ageText, stamp, nodeCount, linkCount, width) {
  var W = Math.max(160, Number(width) || 800);
  var avail = W - 24; // 左右各 12px 内边距
  var line1 = '拓扑图 · ' + stateLabel +
    (ageText ? '（数据年龄 ' + ageText + '）' : '');
  var line2 = '导出 ' + stamp + ' · 节点 ' + nodeCount + ' · 链路 ' + linkCount;
  var single = line1 + ' · ' + line2;
  // 8% 安全系数：覆盖字体间字宽差异（·/空格/数字口径），宁可早拆行
  if (estTextWidth(single, 13) * 1.08 <= avail) {
    return { lines: [single], fontSize: 13, height: 30 };
  }
  var base = Math.max(estTextWidth(line1, 11.5), estTextWidth(line2, 11.5)) * 1.08;
  var fontSize = Math.floor(Math.min(12, avail / (base / 11.5)) * 10) / 10;
  fontSize = Math.max(8, fontSize);
  return { lines: [line1, line2], fontSize: fontSize,
           height: Math.ceil(fontSize * 2 + 18) };
}

/**
 * layoutTopology(nodes, links, width, height)
 * 确定性分层布局：列 = 阶段（仅出现有节点的列，未分组列仅有未知时出现），
 * 列内按度降序 + 名字序。返回 {
 *   columns: [{key,label,color,x,w,count,visibleCount,hiddenCount}],
 *   items: [{name, fullName, label, stage, x,y,w,h,cx,cy, degree,
 *            topicCount, showCount, isOverflow?, hiddenCount?, hiddenNames?}],
 *   headerH, chipH, fontSize, hiddenCount
 * }
 * 不溢出保证：chipW 服从列宽（无 44px 下限顶破列宽）；行数超过
 * 可读行数上限（chipH≥18，极扁容器≥14）时，列尾显式放 +N 溢出
 * chip（hiddenNames 带全名），不静默裁切、不把 chip 压成不可读薄片。
 * 全部 chip 落在 [pad, width-pad] × [headerH, height-pad] 内。
 */
export function layoutTopology(nodes, links, width, height) {
  var list = (Array.isArray(nodes) ? nodes : []).filter(function (n) { return n && n.name; });
  var W = Math.max(120, Number(width) || 800);
  var H = Math.max(60, Number(height) || 220);
  var pad = 8;
  var headerH = H < 120 ? 16 : 20;
  var deg = nodeDegrees(list, links || []);

  // 分组（保持 STAGES 顺序，未分组在最后且仅有未知时出现）
  var groups = Object.create(null);
  list.forEach(function (n) {
    var s = stageOf(n.name);
    (groups[s] || (groups[s] = [])).push(n);
  });
  var keys = STAGES.map(function (s) { return s.key; }).filter(function (k) { return groups[k] && groups[k].length; });
  if (!keys.length) return { columns: [], items: [], headerH: headerH, chipH: 0, fontSize: 11.5, hiddenCount: 0 };

  var colGap = W < 1100 ? 6 : 10;
  var innerW = W - pad * 2;
  var colW = (innerW - colGap * (keys.length - 1)) / keys.length;
  // chip 宽服从列宽（窄容器 8 列时列宽可 <44，下限不许顶破重叠）；
  // 宽容器封顶 168 减空药丸感。
  var chipW = Math.min(colW, 168);

  var availH = H - headerH - pad;
  var rowGap = H < 100 ? 2 : 4;
  var minChipH = H < 100 ? 14 : 18;
  var fitRows = Math.max(1, Math.floor((availH + rowGap) / (minChipH + rowGap)));
  // 每列可见行数：超限时最后一行让给 +N 溢出 chip
  var maxVisibleRows = 1;
  keys.forEach(function (k) {
    maxVisibleRows = Math.max(maxVisibleRows, Math.min(groups[k].length, fitRows));
  });
  var chipH = Math.floor((availH - rowGap * (maxVisibleRows - 1)) / maxVisibleRows);
  chipH = Math.max(minChipH, Math.min(30, chipH));
  // 字号随 chip 宽降档：小窗（chip≈117）10.5px 保全名可辨识
  var fontSize = chipW < 70 ? 9.5 : chipW < 100 ? 10 : chipW < 140 ? 10.5
    : (chipH >= 24 ? 11.5 : 11);

  var columns = [], items = [], totalHidden = 0;
  keys.forEach(function (key, ci) {
    var meta = stageMeta(key);
    var colX = pad + ci * (colW + colGap);
    var sorted = groups[key].slice().sort(function (a, b) {
      var dd = (deg[b.name] || 0) - (deg[a.name] || 0);
      if (dd) return dd;
      return a.name < b.name ? -1 : (a.name > b.name ? 1 : 0);
    });
    var overflow = sorted.length > fitRows;
    var visible = overflow ? sorted.slice(0, Math.max(0, fitRows - 1)) : sorted;
    var hidden = overflow ? sorted.slice(visible.length) : [];
    totalHidden += hidden.length;
    // 极窄列层标题缩写（320px/8 列时「融合·定位」必溢出相邻列）
    columns.push({ key: key, label: colW < 70 ? meta.short : meta.label,
                   color: meta.color, x: colX, w: colW,
                   count: sorted.length, visibleCount: visible.length,
                   hiddenCount: hidden.length });
    var rowCount = visible.length + (overflow ? 1 : 0);
    var blockH = chipH * rowCount + rowGap * (rowCount - 1);
    var startY = headerH + Math.max(0, (availH - blockH) / 2);
    visible.forEach(function (n, ri) {
      var x = colX + (colW - chipW) / 2;
      var y = startY + ri * (chipH + rowGap);
      var topicCount = Array.isArray(n.topics) ? n.topics.length : 0;
      items.push({
        name: n.name, fullName: n.name,
        label: truncateLabel(n.name, chipW, topicCount, fontSize),
        stage: key, color: meta.color,
        x: x, y: y, w: chipW, h: chipH,
        cx: x + chipW / 2, cy: y + chipH / 2,
        degree: deg[n.name] || 0,
        topicCount: topicCount,
        showCount: chipW >= 84,
      });
    });
    if (overflow) {
      var ox = colX + (colW - chipW) / 2;
      var oy = startY + visible.length * (chipH + rowGap);
      items.push({
        name: null, fullName: '+' + hidden.length + ' 个节点未显示',
        label: truncateLabel('+' + hidden.length + ' 更多', chipW, 0, fontSize),
        stage: key, color: meta.color,
        x: ox, y: oy, w: chipW, h: chipH,
        cx: ox + chipW / 2, cy: oy + chipH / 2,
        degree: 0, topicCount: 0, showCount: false,
        isOverflow: true, hiddenCount: hidden.length,
        hiddenNames: hidden.map(function (n) { return n.name; }),
      });
    }
  });
  return { columns: columns, items: items, headerH: headerH, chipH: chipH,
           fontSize: fontSize, hiddenCount: totalHidden };
}

/**
 * edgePath(a, b) — chip a → chip b 的贝塞尔路径。
 * a/b 为 {x,y,w,h,cx,cy}。正向跨列：右缘出、左缘入，水平控制点；
 * 同列：右缘绕出再回右缘（不穿 chip 中心）；反向边（b 在 a 左侧）：
 * 从 a 左缘出、b 右缘入并向下绕行，避免横穿中间列 chip 中心。
 * 返回 {d, sx, sy, tx, ty, mx, my}（mx/my 为曲线中点，tooltip 锚点）。
 */
export function edgePath(a, b) {
  var sx, sy, tx, ty, c1x, c1y, c2x, c2y;
  var sameCol = Math.abs(a.cx - b.cx) < 4;
  if (sameCol) {
    // 同列：右侧绕行
    sx = a.x + a.w; sy = a.cy;
    tx = b.x + b.w; ty = b.cy;
    var bulge = 26 + Math.abs(b.cy - a.cy) * 0.18;
    c1x = sx + bulge; c1y = sy;
    c2x = tx + bulge; c2y = ty;
  } else if (b.cx > a.cx) {
    // 正向：右出左入
    sx = a.x + a.w; sy = a.cy;
    tx = b.x; ty = b.cy;
    var dx = Math.max(24, (tx - sx) * 0.45);
    c1x = sx + dx; c1y = sy;
    c2x = tx - dx; c2y = ty;
  } else {
    // 反向：左出右入，向下绕（控制点下沉，避开中间 chip 行）
    sx = a.x; sy = a.cy;
    tx = b.x + b.w; ty = b.cy;
    var rdx = Math.max(28, (sx - tx) * 0.3);
    var dip = 26 + Math.abs(b.cy - a.cy) * 0.4;
    c1x = sx - rdx; c1y = sy + dip;
    c2x = tx + rdx; c2y = ty + dip;
  }
  var d = 'M' + r2(sx) + ',' + r2(sy) +
          ' C' + r2(c1x) + ',' + r2(c1y) + ' ' + r2(c2x) + ',' + r2(c2y) +
          ' ' + r2(tx) + ',' + r2(ty);
  // 三次贝塞尔中点 t=0.5
  var mx = 0.125 * sx + 0.375 * c1x + 0.375 * c2x + 0.125 * tx;
  var my = 0.125 * sy + 0.375 * c1y + 0.375 * c2y + 0.125 * ty;
  return { d: d, sx: sx, sy: sy, tx: tx, ty: ty, mx: mx, my: my };
}
function r2(v) { return Math.round(v * 100) / 100; }

/* 拓扑重绘签名：名 + alive + 话题角色。小更新（freq 抖动等）不触发
 * 全图重建，alive / 话题角色变化能刷新。确定性排序。 */
export function topoSignature(nodes) {
  return (Array.isArray(nodes) ? nodes : []).map(function (n) {
    if (!n || typeof n !== 'object') return '';
    var topics = (Array.isArray(n.topics) ? n.topics : []).map(function (t) {
      if (!t || typeof t !== 'object') return ':unknown';
      return (t.topic || t.name || '') + ':' + endpointRole(t);
    }).sort().join(';');
    return (n.name || '') + '|' + (n.alive === false ? '0' : '1') + '|' + topics;
  }).sort().join('\n');
}
