// charts.js — Chart rendering module for FlowBoard
// Handles: speed chart, latency chart, topic frequency bars, status indicators.
//
// Phase 4.9: data flows via setTopoData() (set by app.js) instead of
// window.topoData. Event handlers onChartTopicChange / onChartRangeChange
// are now ES module exports; HTML calls them through window.flowboard.

import { UI } from './vis/theme/tokens.js';
// R2：tooltip/option 全 DOM 构建，本文件不再需要 escape 拼接
// （HEAD 的 safeCall/reportDiag import 本就未使用，合并时一并去掉）。

// Live topology data (Phase 4.9: no longer read from window.topoData).
let _topoData = { nodes: [], metrics: {} };
export function setTopoData(d) { _topoData = d || _topoData; }

// ════════════════════════════════════════════════════════════════
// State
// ════════════════════════════════════════════════════════════════

var chartHistory = { rate: [], latency: [], frames: [], maxLen: 90 };
var chartPrevPub = -1, chartPrevDel = -1, chartTopic = '';
var chartLastSampleMs = 0;

// ════════════════════════════════════════════════════════════════
// Initialization
// ════════════════════════════════════════════════════════════════

export function initCharts() {
  // Load saved topic from localStorage
  try {
    var saved = JSON.parse(localStorage.getItem('flowboard') || '{}');
    if (saved.topic) chartTopic = saved.topic;
  } catch (e) {}

  // Set up chart range selector
  var sel = document.getElementById('chart-range');
  if (sel) sel.value = String(chartHistory.maxLen);

  // Set up chart topic selector
  var topicSel = document.getElementById('chart-topic');
  if (topicSel && chartTopic) topicSel.value = chartTopic;
}

// ════════════════════════════════════════════════════════════════
// Update all charts from topology data
// ════════════════════════════════════════════════════════════════

export function updateCharts(data) {
  // data param lets the caller pass the topology payload;
  // fallback to module-scoped _topoData (set by app.js via setTopoData()).
  var topoData = data || _topoData;
  if (!topoData) return;

  populateTopicSelector();

  var m = topoData.metrics || {}, b = m.bus || {}, l = m.latency || {};
  var nowPub, nowDel, nowLat, p99Lat;

  if (chartTopic) {
    var ts = (m.topics || []).filter(function(t) {
      return (t.topic || t.name || '') === chartTopic;
    });
    if (ts.length) {
      var t = ts[0];
      nowPub = t.pub || 0;
      nowDel = t.del || 0;
      nowLat = t.lat_us || 0;
      p99Lat = t.p99_us || 0;
    } else {
      nowPub = 0; nowDel = 0; nowLat = 0; p99Lat = 0;
    }
  } else {
    nowPub = b.published || 0;
    nowDel = b.delivered || 0;
    nowLat = l.avg_us || 0;
    p99Lat = l.p99_us || 0;
  }

  var suf = chartTopic ? ' (' + chartTopic.split('/').pop() + ')' : '';

  // 计数器没变化时 delta=0，push 一个 0 速率点让图表持续滚动（显示 0 平线），
  // 而非冻结。之前这里用 early return 跳过 push，导致 history 永远 < 2 条，
  // 图表永久显示 "Waiting for data..."（误把"无流量"当成"无数据"）。
  var nowMs = Date.now();
  var elapsed = (chartLastSampleMs > 0) ? Math.max(0.05, (nowMs - chartLastSampleMs) / 1000) : 1;
  chartLastSampleMs = nowMs;

  var dp = chartPrevPub >= 0 ? Math.max(0, (nowPub - chartPrevPub) / elapsed) : 0;
  var dd = chartPrevDel >= 0 ? Math.max(0, (nowDel - chartPrevDel) / elapsed) : 0;

  // 只在数据变化时 push，前 2 次强制推送保证 ≥2 个点不显示 "Waiting for data"。
  // updateCharts 挂在 requestAnimationFrame（~60fps）下，但 SSE 数据每秒只到 ~10 次。
  // 无条件 push 会让 60fps * 90s = 5400 个点里只有 ~900 个非零点，图表被 0 淹没。
  if (chartHistory.rate.length < 2 || nowPub !== chartPrevPub || nowDel !== chartPrevDel) {
    chartHistory.rate.push({ v: dp, raw: nowPub });
    chartHistory.latency.push({ v: nowLat, p99: p99Lat });
    chartHistory.frames.push({ v: dd, raw: nowDel });

    chartPrevPub = nowPub;
    chartPrevDel = nowDel;

    ['rate', 'latency', 'frames'].forEach(function(a) {
      while (chartHistory[a].length > chartHistory.maxLen) chartHistory[a].shift();
    });
  }

  drawChart('ch-rate', 'tt-rate', chartHistory.rate, UI.accent, '发布速率' + suf, 'msg/s');
  drawChart('ch-lat', 'tt-lat', chartHistory.latency, UI.warn, '延迟' + suf, 'µs');
  drawChart('ch-frames', 'tt-frames', chartHistory.frames, UI.success, '投递速率' + suf, 'msg/s');
}

// ════════════════════════════════════════════════════════════════
// Canvas chart renderer (shared by all three chart panes)
// ════════════════════════════════════════════════════════════════

function drawChart(canvasId, tooltipId, data, color, title, unit) {
  var c = document.getElementById(canvasId);
  if (!c) return;
  var box = c.parentElement, W = box.clientWidth, H = box.clientHeight;
  /* R3: 隐藏时不以 fallback 小尺寸锁死画布（旧 280px 内联宽造成右侧黑空 void）；
   * 切到分析页时 switchWorkspace 立即重绘，CSS width/height:100% 保证容器全宽。 */
  if (W < 10 || H < 10) return;
  c.width = W * 2; c.height = H * 2; c.style.width = ''; c.style.height = '';
  var ctx = c.getContext('2d'); ctx.scale(2, 2);
  var pad = { t: 36, r: 18, b: 34, l: 48 }, w = W - pad.l - pad.r, h = H - pad.t - pad.b;
  ctx.clearRect(0, 0, W, H);
  var bg = ctx.createLinearGradient(0, 0, 0, H);
  bg.addColorStop(0, UI.bg); bg.addColorStop(1, UI.bgDeep);
  ctx.fillStyle = bg; ctx.fillRect(0, 0, W, H);
  if (!data || data.length < 2) {
    /* 空态轴线（R2）：网格+坐标轴+刻度+标题，诚实等待文案，不留黑块 */
    ctx.strokeStyle = UI.surface; ctx.lineWidth = 0.5;
    for (var gi = 0; gi <= 4; gi++) {
      var gy = pad.t + (h * gi) / 4;
      ctx.beginPath(); ctx.moveTo(pad.l, gy); ctx.lineTo(W - pad.r, gy); ctx.stroke();
      /* R4 Y 轴刻度去重：空态只在底轴标一次 0，不五格重复 */
      if (gi === 4) {
        ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
        ctx.fillText('0', pad.l - 8, gy + 3);
      }
    }
    ctx.strokeStyle = UI.border; ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(pad.l, pad.t); ctx.lineTo(pad.l, pad.t + h);
    ctx.lineTo(W - pad.r, pad.t + h); ctx.stroke();
    ctx.fillStyle = UI.textDim; ctx.font = '11px system-ui'; ctx.textAlign = 'center';
    ctx.fillText('等待数据…连接仿真后自动填充', pad.l + w / 2, pad.t + h / 2);
    ctx.fillStyle = UI.text; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
    ctx.fillText(title, pad.l, pad.t - 10);
    ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText(unit, W - pad.r, pad.t - 10);
    return;
  }
  var vals = data.map(function(d) { return d.v != null ? d.v : d; });
  var maxV = Math.max.apply(null, vals.concat([1])), minV = Math.min.apply(null, vals.concat([0])), range = (maxV - minV) || 1;
  var latest = vals[vals.length - 1], avg = vals.reduce(function(a, b) { return a + b; }, 0) / vals.length;
  var xs = w / Math.max(data.length - 1, 1), ys = h / range;
  // Grid
  var yTicks = 4;
  ctx.strokeStyle = UI.surface; ctx.lineWidth = 0.5;
  var seenTickLabels = {};
  for (var i = 0; i <= yTicks; i++) {
    var y = pad.t + (h * i) / yTicks;
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(W - pad.r, y); ctx.stroke();
    /* R4 Y 轴刻度去重：小量程取整后相邻刻度同值只标一次（网格线保留） */
    var tickLabel = Math.round(maxV - (range * i) / yTicks).toLocaleString();
    if (seenTickLabels[tickLabel]) continue;
    seenTickLabels[tickLabel] = true;
    ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText(tickLabel, pad.l - 8, y + 3);
  }
  // Avg line
  var avgY = pad.t + (maxV - avg) * ys;
  ctx.strokeStyle = color + '44'; ctx.lineWidth = 1; ctx.setLineDash([4, 6]);
  ctx.beginPath(); ctx.moveTo(pad.l, avgY); ctx.lineTo(W - pad.r, avgY); ctx.stroke();
  ctx.setLineDash([]);
  ctx.fillStyle = color + '88'; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
  ctx.fillText('avg ' + Math.round(avg).toLocaleString(), W - pad.r, avgY - 3);
  // Area
  ctx.fillStyle = color + '15'; ctx.beginPath();
  data.forEach(function(d, i) {
    var x = pad.l + i * xs, y = pad.t + (maxV - (d.v != null ? d.v : d)) * ys;
    i === 0 ? ctx.moveTo(x, y) : ctx.lineTo(x, y);
  });
  ctx.lineTo(pad.l + (data.length - 1) * xs, pad.t + h);
  ctx.lineTo(pad.l, pad.t + h); ctx.closePath(); ctx.fill();
  // Line
  ctx.strokeStyle = color; ctx.lineWidth = 2; ctx.lineJoin = 'round'; ctx.beginPath();
  data.forEach(function(d, i) {
    var x = pad.l + i * xs, y = pad.t + (maxV - (d.v != null ? d.v : d)) * ys;
    i === 0 ? ctx.moveTo(x, y) : ctx.lineTo(x, y);
  });
  ctx.stroke();
  // P99
  if (data[0] && data[0].p99 != null) {
    ctx.strokeStyle = UI.danger; ctx.lineWidth = 1.5; ctx.setLineDash([3, 5]);
    ctx.beginPath();
    data.forEach(function(d, i) {
      var x = pad.l + i * xs, y = pad.t + (maxV - d.p99) * ys;
      i === 0 ? ctx.moveTo(x, y) : ctx.lineTo(x, y);
    });
    ctx.stroke(); ctx.setLineDash([]);
    var lastP99 = data[data.length - 1].p99, p99Y = pad.t + (maxV - lastP99) * ys;
    ctx.fillStyle = UI.danger; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText('p99 ' + Math.round(lastP99), W - pad.r, pad.t + h - 6);
    ctx.fillStyle = color; ctx.font = '9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText('─ avg', pad.l, pad.t + h + 12);
    ctx.fillStyle = UI.danger;
    ctx.fillText('── p99', pad.l + 50, pad.t + h + 12);
  }
  // Time hints
  ctx.fillStyle = UI.border; ctx.font = '8px system-ui'; ctx.textAlign = 'right';
  ctx.fillText('now', W - pad.r, pad.t + h + 12);
  ctx.textAlign = 'left';
  ctx.fillText(data.length + 's ago', pad.l, pad.t + h + 12);
  // Big value
  ctx.fillStyle = color; ctx.font = 'bold 22px system-ui'; ctx.textAlign = 'right';
  ctx.fillText(Math.round(latest).toLocaleString(), W - pad.r, pad.t + 18);
  // Title
  ctx.fillStyle = UI.text; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
  ctx.fillText(title, pad.l, pad.t - 10);
  ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
  ctx.fillText(unit, W - pad.r - 64, pad.t - 10);
  // Hover
  c.onmousemove = function(e) {
    var rect = c.getBoundingClientRect(), mx = e.clientX - rect.left, my = e.clientY - rect.top;
    if (mx < pad.l || mx > W - pad.r) { document.getElementById(tooltipId).style.display = 'none'; return; }
    var idx = Math.round((mx - pad.l) / xs);
    if (idx < 0 || idx >= data.length) { document.getElementById(tooltipId).style.display = 'none'; return; }
    var d = data[idx], v = d.v != null ? d.v : d, tt = document.getElementById(tooltipId);
    // R2 M9：tooltip 全 DOM/textContent 构建（标题/单位是后端
    // 字符串），本文件 innerHTML 只许静态文案（源码门禁）。
    tt.textContent = '';
    var ttHead = document.createElement('b');
    ttHead.textContent = String(title == null ? '' : title);
    tt.appendChild(ttHead);
    tt.appendChild(document.createTextNode(
      ' ' + Math.round(Number(v) || 0).toLocaleString() + ' ' +
      String(unit == null ? '' : unit)));
    if (d.p99 != null) {
      tt.appendChild(document.createElement('br'));
      var ttP99 = document.createElement('span');
      ttP99.style.color = 'var(--danger)';
      ttP99.textContent = 'p99 ' + Math.round(Number(d.p99) || 0) + ' µs';
      tt.appendChild(ttP99);
    }
    tt.appendChild(document.createElement('br'));
    var ttAge = document.createElement('span');
    ttAge.style.color = 'var(--text-faint)';
    ttAge.textContent = (data.length - idx) + 's ago';
    tt.appendChild(ttAge);
    tt.style.display = 'block';
    tt.style.left = Math.min(pad.l + idx * xs + 10, W - 120) + 'px';
    tt.style.top = Math.max(pad.t + (maxV - v) * ys - 30, 4) + 'px';
  };
  c.onmouseleave = function() { document.getElementById(tooltipId).style.display = 'none'; };
}

// ════════════════════════════════════════════════════════════════
// Topic selector population
// ════════════════════════════════════════════════════════════════

function populateTopicSelector() {
  var sel = document.getElementById('chart-topic');
  if (!sel) return;
  var cur = sel.value;
  var topics = ((_topoData && _topoData.metrics) || {}).topics || [];
  topics = topics.map(function(t) { return t.topic || t.name || ''; }).filter(Boolean).sort();
  var exist = [];
  for (var i = 1; i < sel.options.length; i++) exist.push(sel.options[i].value);
  if (exist.join(',') === topics.join(',')) return;
  sel.textContent = '';
  var allOpt = document.createElement('option');
  allOpt.value = '';
  allOpt.textContent = '全部话题';
  sel.appendChild(allOpt);
  topics.forEach(function(n) {
    var o = document.createElement('option');
    o.value = n;
    o.textContent = n.split('/').pop();
    if (n === cur) o.selected = true;
    sel.appendChild(o);
  });
}

// ════════════════════════════════════════════════════════════════
// Event handlers (Phase 4.9: ES module exports; app.js publishes them
// under window.flowboard for inline-onclick handlers)
// ════════════════════════════════════════════════════════════════

export function onChartTopicChange() {
  chartTopic = document.getElementById('chart-topic').value;
  chartPrevPub = -1;
  chartPrevDel = -1;
  chartLastSampleMs = 0;
  chartHistory = { rate: [], latency: [], frames: [], maxLen: chartHistory.maxLen };
  _saveChartState();
}

export function onChartRangeChange() {
  chartHistory.maxLen = parseInt(document.getElementById('chart-range').value) || 60;
  chartHistory = { rate: [], latency: [], frames: [], maxLen: chartHistory.maxLen };
}

function _saveChartState() {
  try {
    var existing = JSON.parse(localStorage.getItem('flowboard') || '{}');
    existing.topic = chartTopic;
    localStorage.setItem('flowboard', JSON.stringify(existing));
  } catch (e) {}
}

// ════════════════════════════════════════════════════════════════
// Phase 4.9: removed all `window.X = X` assignments here.
// All entry points are reached via ES module exports. app.js re-publishes
// the names used by inline-onclick handlers under the `window.flowboard`
// namespace object.
// ════════════════════════════════════════════════════════════════
