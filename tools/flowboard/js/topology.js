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

export var STAGES = [
  { key: 'sim',        label: '仿真·传感', color: '#58a6ff' },
  { key: 'perception', label: '感知',      color: '#39c5cf' },
  { key: 'fusion',     label: '融合·定位', color: '#2fbf9b' },
  { key: 'prediction', label: '预测·导航', color: '#bc8cff' },
  { key: 'decision',   label: '决策·规划', color: '#d29922' },
  { key: 'control',    label: '控制·安全', color: '#f778ba' },
  { key: 'platform',   label: '平台·监控', color: '#8b949e' },
  { key: 'unknown',    label: '未分组',    color: '#6e7681' },
];

/* 按节点名模式分层。顺序敏感：先判更具体的模式，避免
 * safety_control 被 control 抢走（同层无妨）、odd_monitor 被 monitor
 * 抢走（同层无妨）、bev_detection 被 detection 类误判等。
 * 返回 STAGES 的 key；未知节点进 'unknown'（未分组列仅在有未知时出现）。 */
export function stageOf(name) {
  var n = String(name == null ? '' : name).toLowerCase();
  if (!n) return 'unknown';
  // 仿真·传感
  if (/(^|_)(flowsim|simulator|sim)(_|$)/.test(n) || n.indexOf('sensor') === 0 ||
      n.indexOf('_sensor') >= 0 || n === 'flowsim') return 'sim';
  // 感知：bev / lane / traversability / inference / detection 类
  if (/perception|bev|lane|traversab|inference|detection|detect|vision|lidar|camera|radar|segmentation/.test(n)) return 'perception';
  // 融合·定位
  if (/fusion|object_tracker|tracker|localization|localisation|slam|gnss|odometry/.test(n)) return 'fusion';
  // 预测·导航
  if (/prediction|predict|navigation|navigator|situation|forecast/.test(n)) return 'prediction';
  // 决策·规划（behavior / behaviour / planning / planner）
  if (/behavior|behaviour|planning|planner|decision|route/.test(n)) return 'decision';
  // 控制·安全（control / safety / tor / guard）
  if (/control|safety|guard|(^|_)tor(_|$)|actuat|steering|brake/.test(n)) return 'control';
  // 平台·监控（monitor / odd / recorder / learner / ota 等已知平台类）
  if (/monitor|odd|recorder|record|learner|learning|ota|logger|logging|diagnostic|health|watchdog|bridge|gateway|manager|platform|sysmon|telemetry/.test(n)) return 'platform';
  return 'unknown';
}

export function stageMeta(key) {
  for (var i = 0; i < STAGES.length; i++) if (STAGES[i].key === key) return STAGES[i];
  return STAGES[STAGES.length - 1];
}

/* 话题端点角色：与 app.js endpointRoleFromCaps 同口径的纯函数版。
 * role 字段优先；否则 caps 位（1=pub, 2=sub）；再否则 freq>0 视为 pub。 */
export function endpointRole(t) {
  if (!t) return 'unknown';
  if (t.role) return t.role;
  var c = Number(t.caps != null ? t.caps : (t.capabilities || 0));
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
  var pubs = {}, subs = {};
  list.forEach(function (node) {
    var name = node && node.name;
    if (!name) return;
    (node.topics || []).forEach(function (t) {
      var topic = t && (t.topic || t.name);
      if (!topic) return;
      var role = endpointRole(t);
      if (role === 'pub' || role === 'pubsub') (pubs[topic] || (pubs[topic] = [])).push(name);
      if (role === 'sub' || role === 'pubsub') (subs[topic] || (subs[topic] = [])).push(name);
    });
  });
  var byPair = {};
  Object.keys(pubs).sort().forEach(function (topic) {
    var ps = pubs[topic], ss = subs[topic] || [];
    ps.forEach(function (p) {
      ss.forEach(function (s) {
        if (p === s) return; // 自环排除
        var k = p + '' + s;
        var e = byPair[k] || (byPair[k] = { source: p, target: s, topics: [], count: 0 });
        if (e.topics.indexOf(topic) < 0) e.topics.push(topic);
      });
    });
  });
  var out = Object.keys(byPair).sort().map(function (k) {
    var e = byPair[k];
    e.topics.sort();
    e.count = e.topics.length;
    return e;
  });
  return out;
}

/* 节点度（聚合边入+出），布局排序与 chip 右侧小字共用。 */
export function nodeDegrees(nodes, links) {
  var deg = {};
  (nodes || []).forEach(function (n) { if (n && n.name) deg[n.name] = 0; });
  (links || []).forEach(function (l) {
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
  if (alive === false) return '#f85149';
  switch (freshnessState) {
    case 'live': return '#3fb950';
    case 'stale': return '#d29922';
    case 'disconnected': return '#f85149';
    case 'demo': return '#bc8cff';
    default: return '#8b949e'; // unknown / 尚无判读
  }
}

/* chip 标签截断：标签 11.5px、x=22 起（边条+状态点之后），右侧话题数
 * 10px mono 右对齐于 w-8（约 6.2px/位）。可用宽 = chipW - 标签起点 22
 * - 右内边距 8 - 标签与计数间隙 8（目标 ≥6，多预留 2px 字体余量）
 * - 计数宽度（按位数，两位数多预留一位），保证标签与计数不贴死。字宽按 11.5px 保守估算
 * （DejaVu 实测上界：m/w 宽字单独计，i/l/j 窄字，余 6.9px），逐字累加
 * 而非按字符数——sensor_model 这类 m 多的名字按字符数会贴死计数。
 * 超长截断加 …，fullName 保留。窄 chip（<96）计数隐藏（渲染层 showCount
 * 同口径），只预留边条+状态点+内边距。 */
function estCharWidth(ch) {
  if (ch === 'm' || ch === 'w') return 10.4;
  if (ch === 'i' || ch === 'l' || ch === 'j' || ch === 'I') return 3.2;
  if (ch === 'f' || ch === 't' || ch === 'r') return 4.4;
  if (ch >= 'A' && ch <= 'Z') return 8.0;
  return 6.9; // 其余小写 / 下划线 / 数字 / …
}
export function truncateLabel(name, chipWidth, topicCount) {
  var full = String(name == null ? '' : name);
  var digits = chipWidth >= 96 ? String(Math.max(0, topicCount | 0)).length : 0;
  var reserve = chipWidth < 96 ? 26 : 22 + 8 + 8 + digits * 6.2;
  var avail = Math.max(0, chipWidth - reserve);
  var w = 0, i;
  for (i = 0; i < full.length; i++) w += estCharWidth(full[i]);
  if (w <= avail) return full;
  var budget = avail - estCharWidth('…');
  w = 0;
  for (i = 0; i < full.length; i++) {
    var cw = estCharWidth(full[i]);
    if (w + cw > budget && i >= 2) break;
    w += cw;
  }
  return full.slice(0, Math.max(2, i)) + '…';
}

/**
 * layoutTopology(nodes, links, width, height)
 * 确定性分层布局：列 = 阶段（仅出现有节点的列，未分组列仅有未知时出现），
 * 列内按度降序 + 名字序。返回 {
 *   columns: [{key,label,color,x,w,count}],
 *   items: [{name, fullName, label, stage, x,y,w,h,cx,cy, degree, topicCount}],
 *   headerH, chipH, fontSize
 * }
 * 全部 chip 落在 [pad, width-pad] × [headerH, height-pad] 内：
 * 空 / 单节点 / 21 节点 / 窄容器（480px）/ 极扁高度都不溢出。
 */
export function layoutTopology(nodes, links, width, height) {
  var list = (Array.isArray(nodes) ? nodes : []).filter(function (n) { return n && n.name; });
  var W = Math.max(120, Number(width) || 800);
  var H = Math.max(60, Number(height) || 220);
  var pad = 8;
  var headerH = H < 120 ? 16 : 20;
  var deg = nodeDegrees(list, links || []);

  // 分组（保持 STAGES 顺序，未分组在最后且仅有未知时出现）
  var groups = {};
  list.forEach(function (n) {
    var s = stageOf(n.name);
    (groups[s] || (groups[s] = [])).push(n);
  });
  var keys = STAGES.map(function (s) { return s.key; }).filter(function (k) { return groups[k] && groups[k].length; });
  if (!keys.length) return { columns: [], items: [], headerH: headerH, chipH: 0, fontSize: 11.5 };

  var maxRows = 1;
  keys.forEach(function (k) { maxRows = Math.max(maxRows, groups[k].length); });

  var colGap = W < 1100 ? 6 : 10;
  var innerW = W - pad * 2;
  var colW = (innerW - colGap * (keys.length - 1)) / keys.length;
  // chip 宽不超过列宽；宽容器下封顶，避免 chip 拉得过长
  var chipW = Math.max(44, Math.min(colW, 180));

  var availH = H - headerH - pad;
  var rowGap = 5;
  var chipH = Math.floor((availH - rowGap * (maxRows - 1)) / maxRows);
  chipH = Math.max(14, Math.min(30, chipH));
  // 极扁容器：chipH 已压到下限仍放不下时缩小行距，保证不溢出
  if (headerH + chipH * maxRows + rowGap * (maxRows - 1) + pad > H) {
    rowGap = Math.max(1, Math.floor((availH - chipH * maxRows) / Math.max(1, maxRows - 1)));
    if (headerH + chipH * maxRows + rowGap * (maxRows - 1) + pad > H) {
      chipH = Math.max(8, Math.floor((availH - rowGap * (maxRows - 1)) / maxRows));
    }
  }
  var fontSize = chipH >= 24 ? 11.5 : (chipH >= 18 ? 11 : 10);

  var columns = [], items = [];
  keys.forEach(function (key, ci) {
    var meta = stageMeta(key);
    var colX = pad + ci * (colW + colGap);
    var sorted = groups[key].slice().sort(function (a, b) {
      var dd = (deg[b.name] || 0) - (deg[a.name] || 0);
      if (dd) return dd;
      return a.name < b.name ? -1 : (a.name > b.name ? 1 : 0);
    });
    columns.push({ key: key, label: meta.label, color: meta.color, x: colX, w: colW, count: sorted.length });
    // 列内垂直居中（行数少的列不贴顶，视觉重心对齐）
    var blockH = chipH * sorted.length + rowGap * (sorted.length - 1);
    var startY = headerH + Math.max(0, (availH - blockH) / 2);
    sorted.forEach(function (n, ri) {
      var x = colX + (colW - chipW) / 2;
      var y = startY + ri * (chipH + rowGap);
      var topicCount = (n.topics || []).length;
      items.push({
        name: n.name, fullName: n.name,
        label: truncateLabel(n.name, chipW, topicCount),
        stage: key, color: meta.color,
        x: x, y: y, w: chipW, h: chipH,
        cx: x + chipW / 2, cy: y + chipH / 2,
        degree: deg[n.name] || 0,
        topicCount: topicCount,
        showCount: chipW >= 96,
      });
    });
  });
  return { columns: columns, items: items, headerH: headerH, chipH: chipH, fontSize: fontSize };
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
    var topics = (n.topics || []).map(function (t) {
      return (t.topic || t.name || '') + ':' + endpointRole(t);
    }).sort().join(';');
    return (n.name || '') + '|' + (n.alive === false ? '0' : '1') + '|' + topics;
  }).sort().join('\n');
}
