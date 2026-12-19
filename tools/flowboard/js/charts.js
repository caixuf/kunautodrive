// charts.js — Chart rendering module for FlowBoard
// Handles: speed chart, latency chart, topic frequency bars, status indicators.
//
// Phase 4.9: data flows via setTopoData() (set by app.js) instead of
// window.topoData. Event handlers onChartTopicChange / onChartRangeChange
// are now ES module exports; HTML calls them through window.flowboard.

import { safeCall, reportDiag } from './utils.js';
import { chartScale, fmtAxis, counterRate, emptyState, latMsValue, fmtMsValue, chartPrevAfterSample, aggregateTopicSamples, pruneWindowPoints, placeMedianLabel } from './analyze.js';

// Live topology data (Phase 4.9: no longer read from window.topoData).
let _topoData = { nodes: [], metrics: {} };
export function setTopoData(d) { _topoData = d || _topoData; }

// ════════════════════════════════════════════════════════════════
// State
// ════════════════════════════════════════════════════════════════

var chartHistory = { rate: [], latency: [], frames: [], maxLen: 60 };
var chartPrevPub = -1, chartPrevDel = -1, chartTopic = '';
var chartLastSampleMs = 0;
var _chartFreshness = 'unknown';
var _lastDraw = null;
var _chartGapPending = false; // stale/断连/话题消失后恢复时先 push 断点断线
var _chartVisible = false; // 首个 updateCharts 按工作区置位
export function setChartFreshness(state, ageMs) {
  var next = state || 'unknown';
  if (next === _chartFreshness) return; // 状态未变不重绘，不绕过 1Hz 节流
  // R8 C4④ 进入 stale/断连或从中恢复：标记间隙，恢复首样前 push 断点，
  // 不 push 复制点造假平台；prev 置未知避免恢复速率尖峰
  if (next === 'stale' || next === 'disconnected' || _chartFreshness === 'stale' || _chartFreshness === 'disconnected') {
    _chartGapPending = true;
    chartPrevPub = -1; chartPrevDel = -1; chartLastSampleMs = 0;
  }
  _chartFreshness = next;
  var badge = document.getElementById('charts-badge');
  if (badge) {
    var map = { live: ['实时', 'ok'], stale: ['数据陈旧', 'warn'], disconnected: ['已断连', 'bad'], demo: ['演示模式', 'demo'] };
    var m = map[_chartFreshness] || ['校验中', 'warn'];
    badge.textContent = m[0];
    badge.className = 'analyze-badge tone-' + m[1];
  }
  if (_lastDraw && _chartVisible) _lastDraw();
}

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
  // 容器尺寸变化（窗口缩放/工作区切换/侧栏折叠）立即按新尺寸重绘，
  // 不等下一采样周期——旧实现 canvas 尺寸与容器脱节，曲线只占左半。
  if (typeof ResizeObserver !== 'undefined') {
    // R8 C4⑤ RO 节流：rAF 合并 + 150ms trailing，隐藏/尺寸未变不重绘
    var roTimer = 0, roRaf = 0, lastSizes = '';
    var ro = new ResizeObserver(function(entries) {
      var sizes = entries.map(function(e) {
        return Math.round(e.contentRect.width) + 'x' + Math.round(e.contentRect.height);
      }).join(',');
      if (sizes === lastSizes) return;
      lastSizes = sizes;
      if (roTimer) clearTimeout(roTimer);
      roTimer = setTimeout(function() {
        roTimer = 0;
        if (roRaf) cancelAnimationFrame(roRaf);
        roRaf = requestAnimationFrame(function() {
          roRaf = 0;
          if (_lastDraw && _chartVisible) _lastDraw();
        });
      }, 150);
    });
    ['ch-rate', 'ch-lat', 'ch-frames'].forEach(function(id) {
      var c = document.getElementById(id);
      if (c && c.parentElement) ro.observe(c.parentElement);
    });
  }
}

// ════════════════════════════════════════════════════════════════
// Update all charts from topology data
// ════════════════════════════════════════════════════════════════

export function updateCharts(data, opts) {
  var topoData = data || _topoData;
  if (!topoData) return;
  // R8 C4⑤ 工作区门控：隐藏时只采样（历史不断）不绘制、不刷选择器 DOM
  _chartVisible = !opts || opts.draw !== false;
  if (_chartVisible) populateTopicSelector();

  var m = topoData.metrics || {}, b = m.bus || {}, l = m.latency || {};
  var nowPub, nowDel, nowLat, p99Lat;

  var topicFound = true;
  if (chartTopic) {
    var ts = (m.topics || []).filter(Boolean).filter(function(t) {
      return (t.topic || t.name || '') === chartTopic;
    });
    if (ts.length) {
      var t = aggregateTopicSamples(ts); // 多源同名聚合，不取 ts[0] 一源冒充
      nowPub = t.pub;
      nowDel = t.del;
      nowLat = latMsValue(t.lat_us); // 全站统一 ms
      p99Lat = latMsValue(t.p99_us);
    } else {
      topicFound = false; // 话题暂时消失：不写假零（见 chartPrevAfterSample）
      nowPub = 0; nowDel = 0; nowLat = 0; p99Lat = 0;
    }
  } else {
    nowPub = b.published || 0;
    nowDel = b.delivered || 0;
    nowLat = latMsValue(l.avg_us);
    p99Lat = latMsValue(l.p99_us);
  }

  var suf = chartTopic ? ' (' + chartTopic.split('/').pop() + ')' : '';

  // 计数器没变化时 delta=0，push 一个 0 速率点让图表持续滚动（显示 0 平线），
  // 而非冻结。之前这里用 early return 跳过 push，导致 history 永远 < 2 条，
  // 图表永久显示 "Waiting for data..."（误把"无流量"当成"无数据"）。
  var nowMs = Date.now();
  // elapsed 以距上个采样点为准（分子是该区间增量），停滞恢复不虚高
  var elapsed = (chartLastSampleMs > 0) ? Math.max(0.05, (nowMs - chartLastSampleMs) / 1000) : 1;

  var dp = counterRate(chartPrevPub, nowPub, elapsed);
  var dd = counterRate(chartPrevDel, nowDel, elapsed);

  // 只在数据变化时 push，前 2 次强制推送保证 ≥2 个点不显示 "Waiting for data"。
  // updateCharts 挂在 requestAnimationFrame（~60fps）下，但 SSE 数据每秒只到 ~10 次。
  // 无条件 push 会让 60fps * 90s = 5400 个点里只有 ~900 个非零点，图表被 0 淹没。
  var frozen = _chartFreshness === 'stale' || _chartFreshness === 'disconnected';
  if (!topicFound) _chartGapPending = true; // 话题消失间隙，回归时断线
  var prevNext = chartPrevAfterSample(topicFound && !frozen, nowPub, nowDel);
  if (prevNext.push) { // 1Hz采样；话题消失/stale/断连不 push 复制点
    if (_chartGapPending && chartHistory.rate.length) {
      var gapT = Math.max(nowMs - 1, (chartHistory.rate[chartHistory.rate.length - 1].t || nowMs) + 1);
      chartHistory.rate.push({ v: null, gap: true, t: gapT });
      chartHistory.latency.push({ v: null, p99: null, gap: true, t: gapT });
      chartHistory.frames.push({ v: null, gap: true, t: gapT });
    }
    _chartGapPending = false;
    chartHistory.rate.push({ v: dp, raw: nowPub, t: nowMs });
    chartHistory.latency.push({ v: nowLat, p99: p99Lat, t: nowMs });
    chartHistory.frames.push({ v: dd, raw: nowDel, t: nowMs });
    chartPrevPub = prevNext.prevPub;
    chartPrevDel = prevNext.prevDel;
    chartLastSampleMs = nowMs;
    // R8 C4⑥ 按时间窗剔除窗外点（点数上限兜底），不钳制造假平台
    ['rate', 'latency', 'frames'].forEach(function(a) {
      chartHistory[a] = pruneWindowPoints(chartHistory[a], nowMs, chartHistory.maxLen);
      while (chartHistory[a].length > chartHistory.maxLen + 10) chartHistory[a].shift();
    });
  } else {
    // 消失/冻结期间 prev 置未知，回归首帧速率 0 不造尖峰
    chartPrevPub = prevNext.prevPub;
    chartPrevDel = prevNext.prevDel;
    chartLastSampleMs = 0;
    if (frozen) _chartGapPending = true;
  }

  _lastDraw = function() {
    drawChart('ch-rate', 'tt-rate', chartHistory.rate, '#58a6ff', '发布速率' + suf, 'msg/s');
    drawChart('ch-lat', 'tt-lat', chartHistory.latency, '#d29922', '延迟 avg/p99' + suf, 'ms');
    drawChart('ch-frames', 'tt-frames', chartHistory.frames, '#3fb950', '投递速率' + suf, 'msg/s');
  };
  if (_chartVisible) _lastDraw();
}

// ════════════════════════════════════════════════════════════════
// Canvas chart renderer (shared by all three chart panes)
// ════════════════════════════════════════════════════════════════

function fmtChartVal(v, unit) {
  return unit === 'ms' ? fmtMsValue(v) : Math.round(v).toLocaleString();
}

function drawChart(canvasId, tooltipId, data, color, title, unit) {
  var c = document.getElementById(canvasId);
  if (!c) return;
  var box = c.parentElement, rect = box.getBoundingClientRect();
  var W = Math.round(rect.width), H = Math.round(rect.height);
  // Fallback to CSS dimensions if client rect is zero (e.g. element hidden)
  if (W < 10) W = parseInt(box.style.width) || 280;
  if (H < 10) H = parseInt(box.style.height) || 240;
  if (W < 10 || H < 10) return;
  c.width = W * 2; c.height = H * 2; c.style.width = W + 'px'; c.style.height = H + 'px';
  var ctx = c.getContext('2d'); ctx.scale(2, 2);
  var pad = { t: 36, r: 66, b: 34, l: 48 }, w = W - pad.l - pad.r, h = H - pad.t - pad.b;
  ctx.clearRect(0, 0, W, H);
  var bg = ctx.createLinearGradient(0, 0, 0, H);
  bg.addColorStop(0, '#0d1117'); bg.addColorStop(1, '#090c10');
  ctx.fillStyle = bg; ctx.fillRect(0, 0, W, H);
  // R8 C4⑥ 绘制前按窗口剔除窗外点（以最后采样为窗右端，stale 冻结窗），
  // 轴标注与映射同为窗口秒数，不钳制窗外点到左缘造假平台
  if (data && data.length && data[data.length - 1].t) {
    data = pruneWindowPoints(data, data[data.length - 1].t, chartHistory.maxLen);
  }
  var realPts = (data || []).filter(function(d) { return d && !d.gap && d.v != null; });
  if (!data || realPts.length < 2 || realPts.every(function(d) { return !(d.v > 0) && !(d.p99 > 0); })) {
    var es = emptyState('charts', _chartFreshness, false);
    ctx.fillStyle = '#c9d1d9'; ctx.font = 'bold 12px system-ui'; ctx.textAlign = 'center';
    ctx.fillText(es.title, W / 2, H / 2 - 8);
    ctx.fillStyle = '#8b949e'; ctx.font = '10px system-ui';
    ctx.fillText('运行仿真产生总线流量后按秒采样', W / 2, H / 2 + 12);
    ctx.fillStyle = '#8b949e'; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
    ctx.fillText(title, pad.l, pad.t - 10);
    return;
  }
  var vals = data.map(function(d) { return d.gap ? null : d.v; });
  var scale = chartScale(vals, data.map(function(d) { return d.gap ? null : d.p99; }));
  var latest = realPts[realPts.length - 1].v;
  // R7：最新值是尖峰也不撑满量程（旧 latest*1.1 让 486 曲线贴地 10k 量程）；
  // 超量程钳制绘制 + 明示裁剪标注，大字仍显示真实最新值。
  var maxV = scale.max, minV = 0, range = maxV || 1;
  var sortedVals = realPts.map(function(d) { return d.v; }).sort(function(a, b) { return a - b; });
  var median = sortedVals[Math.floor(sortedVals.length / 2)] || 0;
  var ys = h / range;
  var tEnd = data[data.length - 1].t || Date.now();
  var tStart = tEnd - chartHistory.maxLen * 1000;
  function xOf(d, i) {
    if (!d.t) return pad.l + i * (w / Math.max(data.length - 1, 1));
    return pad.l + ((d.t - tStart) / (chartHistory.maxLen * 1000)) * w; // 窗外已剔除不钳制
  }
  var xs = w / Math.max(data.length - 1, 1);
  // Grid
  var yTicks = 4;
  ctx.strokeStyle = '#161b22'; ctx.lineWidth = 0.5;
  for (var i = 0; i <= yTicks; i++) {
    var y = pad.t + (h * i) / yTicks;
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(W - pad.r, y); ctx.stroke();
    ctx.fillStyle = '#484f58'; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText(fmtAxis(maxV - (range * i) / yTicks), pad.l - 8, y + 3);
  }
  // Avg line
  var avgY = pad.t + (maxV - Math.min(maxV, median)) * ys;
  ctx.strokeStyle = color + '44'; ctx.lineWidth = 1; ctx.setLineDash([4, 6]);
  ctx.beginPath(); ctx.moveTo(pad.l, avgY); ctx.lineTo(W - pad.r, avgY); ctx.stroke();
  ctx.setLineDash([]);
  ctx.fillStyle = color + '88'; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
  var _p99LabelY = null;
  if (realPts.length && realPts[realPts.length - 1].p99 != null) {
    _p99LabelY = pad.t + (maxV - Math.min(maxV, realPts[realPts.length - 1].p99)) * ys + 3;
  }
  // R8 C4⑦ 中位标签避让大字/裁剪标注区与 p99 标签
  ctx.fillText('中位 ' + fmtChartVal(median, unit), W - pad.r,
    placeMedianLabel(avgY, _p99LabelY, pad.t, pad.t + h));
  // Area/Line：gap 断点处断开分段绘制（间隙不连线、不填假平台）
  function segments(getV) {
    var segs = [], curSeg = [];
    data.forEach(function(d, i) {
      var v = getV(d);
      if (d.gap || v == null) { if (curSeg.length) segs.push(curSeg); curSeg = []; return; }
      curSeg.push({ x: xOf(d, i), y: pad.t + (maxV - Math.min(maxV, v)) * ys });
    });
    if (curSeg.length) segs.push(curSeg);
    return segs;
  }
  ctx.fillStyle = color + '15';
  segments(function(d) { return d.v; }).forEach(function(segPts) {
    ctx.beginPath();
    segPts.forEach(function(pt, i) { i === 0 ? ctx.moveTo(pt.x, pt.y) : ctx.lineTo(pt.x, pt.y); });
    ctx.lineTo(segPts[segPts.length - 1].x, pad.t + h);
    ctx.lineTo(segPts[0].x, pad.t + h); ctx.closePath(); ctx.fill();
  });
  ctx.strokeStyle = color; ctx.lineWidth = 2; ctx.lineJoin = 'round';
  segments(function(d) { return d.v; }).forEach(function(segPts) {
    ctx.beginPath();
    segPts.forEach(function(pt, i) { i === 0 ? ctx.moveTo(pt.x, pt.y) : ctx.lineTo(pt.x, pt.y); });
    ctx.stroke();
  });
  // P99
  if (realPts[0] && realPts[0].p99 != null) {
    ctx.strokeStyle = '#f85149'; ctx.lineWidth = 1.5; ctx.setLineDash([3, 5]);
    segments(function(d) { return d.p99; }).forEach(function(segPts) {
      ctx.beginPath();
      segPts.forEach(function(pt, i) { i === 0 ? ctx.moveTo(pt.x, pt.y) : ctx.lineTo(pt.x, pt.y); });
      ctx.stroke();
    });
    ctx.setLineDash([]);
    var lastP99 = realPts[realPts.length - 1].p99, p99Y = pad.t + (maxV - Math.min(maxV, lastP99)) * ys;
    ctx.fillStyle = '#f85149'; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText('p99 ' + fmtChartVal(lastP99, unit), W - pad.r + 4, p99Y + 3);
    ctx.fillStyle = color; ctx.font = '9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText('─ avg', pad.l, pad.t + h + 12);
    ctx.fillStyle = '#f85149';
    ctx.fillText('── p99', pad.l + 50, pad.t + h + 12);
  }
  // Time hints
  ctx.fillStyle = '#30363d'; ctx.font = '8px system-ui'; ctx.textAlign = 'right';
  var frozenLbl = _chartFreshness === 'stale' || _chartFreshness === 'disconnected';
  ctx.fillText(frozenLbl ? '最后采样' : '现在', W - pad.r, pad.t + h + 12);
  ctx.textAlign = 'left';
  ctx.fillText('-' + chartHistory.maxLen + 's', pad.l, pad.t + h + 12);
  ctx.textAlign = 'center';
  ctx.fillText('窗口 ' + chartHistory.maxLen + 's · ' + realPts.length + ' 采样', pad.l + w / 2, pad.t + h + 12);
  // Big value
  ctx.fillStyle = color; ctx.font = 'bold 22px system-ui'; ctx.textAlign = 'right';
  ctx.fillText(fmtChartVal(latest, unit), W - pad.r, pad.t + 18);
  if (latest > maxV) {
    ctx.fillStyle = '#f85149'; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText('最新值超量程', W - pad.r, pad.t + 30);
  }
  // Title
  ctx.fillStyle = '#c9d1d9'; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
  ctx.fillText(title, pad.l, pad.t - 10);
  ctx.fillStyle = '#484f58'; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
  ctx.fillText(unit, W - pad.r - 52, pad.t - 10);
  if (scale.clipped > 0) {
    ctx.fillStyle = '#f85149'; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText('▲ ' + scale.clipped + ' 个采样点超量程 · 峰值 ' + fmtChartVal(scale.peak, unit) + ' ' + unit + ' 已裁剪',
      pad.l + 6, pad.t + 28);
    ctx.textAlign = 'right';
  }
  if (_chartFreshness === 'stale' || _chartFreshness === 'disconnected') {
    ctx.strokeStyle = _chartFreshness === 'stale' ? '#d29922' : '#f85149';
    ctx.lineWidth = 1; ctx.setLineDash([5, 4]);
    ctx.strokeRect(pad.l + .5, pad.t + .5, w - 1, h - 1); ctx.setLineDash([]);
    ctx.fillStyle = _chartFreshness === 'stale' ? '#d29922' : '#f85149';
    ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
    ctx.fillText(_chartFreshness === 'stale' ? '数据陈旧 · 最后已知' : '已断连 · 最后已知', pad.l + 6, pad.t + 14);
  }
  // Hover
  c.onmousemove = function(e) {
    var rect = c.getBoundingClientRect(), mx = e.clientX - rect.left, my = e.clientY - rect.top;
    if (mx < pad.l || mx > W - pad.r) { document.getElementById(tooltipId).style.display = 'none'; return; }
    var idx = 0, best = 1e9;
    data.forEach(function(d, i) { if (d.gap || d.v == null) return; var dd = Math.abs(xOf(d, i) - mx); if (dd < best) { best = dd; idx = i; } });
    if (idx < 0 || idx >= data.length) { document.getElementById(tooltipId).style.display = 'none'; return; }
    var d = data[idx], v = d.v != null ? d.v : d, tt = document.getElementById(tooltipId);
    tt.textContent = '';
    var bEl = document.createElement('b'); bEl.textContent = title;
    tt.appendChild(bEl);
    tt.appendChild(document.createTextNode(' ' + (d.p99 != null ? 'avg ' : '') + fmtChartVal(v, unit) + ' ' + unit + (v > maxV ? '（超量程）' : '')));
    if (d.p99 != null) {
      tt.appendChild(document.createElement('br'));
      var pEl = document.createElement('span'); pEl.style.color = '#f85149';
      pEl.textContent = 'p99 ' + fmtChartVal(d.p99, unit) + ' ' + unit;
      tt.appendChild(pEl);
    }
    tt.appendChild(document.createElement('br'));
    var agoEl = document.createElement('span'); agoEl.style.color = '#484f58';
    var agoSec = d.t ? Math.max(0, Math.round((Date.now() - d.t) / 1000)) : (data.length - idx);
    agoEl.textContent = agoSec + 's 前';
    tt.appendChild(agoEl);
    tt.style.display = 'block';
    tt.style.left = Math.min(xOf(d, idx) + 10, W - 120) + 'px';
    tt.style.top = Math.max(pad.t + (maxV - Math.min(maxV, v)) * ys - 30, 4) + 'px';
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
  topics = Array.from(new Set(topics.filter(Boolean).map(function(t) { return t.topic || t.name || ''; }).filter(Boolean))).sort();
  var exist = [];
  for (var i = 1; i < sel.options.length; i++) exist.push(sel.options[i].value);
  if (exist.join(',') === topics.join(',')) return;
  sel.textContent = '';
  var allOpt = document.createElement('option');
  allOpt.value = ''; allOpt.textContent = '全部话题';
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
  _chartGapPending = false;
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
