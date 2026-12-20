// charts.js — Chart rendering module for FlowBoard
// Handles: speed chart, latency chart, topic frequency bars, status indicators.
//
// Phase 4.9: data flows via setTopoData() (set by app.js) instead of
// window.topoData. Event handlers onChartTopicChange / onChartRangeChange
// are now ES module exports; HTML calls them through window.flowboard.

import { UI, tokenRgba } from './vis/theme/tokens.js';
// 合并波：颜色走 shell token 单源；tooltip/option 全 DOM 构建，
// safeCall/reportDiag 本文件未使用不导入（diag 上报在 app/utils 侧）。
import { chartScale, fmtAxis, counterRateSample, chartJumpNote, chartLatestAgeLabel, emptyState, latMsValue, fmtMsValue, chartPrevAfterSample, aggregateTopicSamples, pruneWindowPoints, placeMedianLabel, resolveChartTopic, pruneHistoryForWindow, tooltipAgeLabel, sparseChartNote, chartTooltipPos } from './analyze.js';

// Live topology data (Phase 4.9: no longer read from window.topoData).
let _topoData = { nodes: [], metrics: {} };
export function setTopoData(d) { _topoData = d || _topoData; }

// ════════════════════════════════════════════════════════════════
// State
// ════════════════════════════════════════════════════════════════

var chartHistory = { rate: [], latency: [], frames: [], maxLen: 60 };
var chartPrevPub = -1, chartPrevDel = -1, chartTopic = '';
var _jumpStatePub = { pending: 0, regime: false, memory: [] }, _jumpStateDel = { pending: 0, regime: false, memory: [] }; // R14 跳变状态：量级带跨帧记忆 memory（pending/regime 为兼容摘要），原样回传 counterRateSample；冻结/消失/切换全处重置清记忆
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
    chartPrevPub = -1; chartPrevDel = -1; chartLastSampleMs = 0; _jumpStatePub = { pending: 0, regime: false, memory: [] }; _jumpStateDel = { pending: 0, regime: false, memory: [] };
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
  // elapsed 以距上个采样点为准（分子是该区间增量），停滞恢复不虚高。
  // R12 不再 floor 0.05/默认 1 编造区间：elapsed<=0 时速率未知（null）。
  var elapsed = (chartLastSampleMs > 0) ? (nowMs - chartLastSampleMs) / 1000 : 0;

  // R10 C4 首点假零修：无 prev/计数器回退时速率未知 push null（不画、
  // tooltip 不报 0），旧 counterRate 报 0 在曲线左端造假零点下坠。
  // R12 C4 跳变帧同样 push null+jump 标记（gap 不入图、大字显最后
  // 真实值+标注）；历史速率供跳变判据，pending 供持续流量确认。
  var dpS = counterRateSample(chartPrevPub, nowPub, elapsed,
    chartHistory.rate.map(function(d) { return d.gap ? null : d.v; }), _jumpStatePub);
  var ddS = counterRateSample(chartPrevDel, nowDel, elapsed,
    chartHistory.frames.map(function(d) { return d.gap ? null : d.v; }), _jumpStateDel);
  var dp = dpS.rate, dd = ddS.rate;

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
    _jumpStatePub = dpS.jumpState;
    _jumpStateDel = ddS.jumpState;
    chartHistory.rate.push({ v: dp, jump: dpS.jump, unconfirmed: dpS.unconfirmed, raw: nowPub, t: nowMs });
    // 延迟 avg/p99 为 0 = 无样本，push null 不画假零（与速率同口径）
    chartHistory.latency.push({ v: nowLat > 0 ? nowLat : null, p99: p99Lat > 0 ? p99Lat : null, t: nowMs });
    chartHistory.frames.push({ v: dd, jump: ddS.jump, unconfirmed: ddS.unconfirmed, raw: nowDel, t: nowMs });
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
    _jumpStatePub = { pending: 0, regime: false, memory: [] }; _jumpStateDel = { pending: 0, regime: false, memory: [] };
    if (frozen) _chartGapPending = true;
  }

  _lastDraw = function() {
    drawChart('ch-rate', 'tt-rate', chartHistory.rate, UI.accent, '发布速率' + suf, 'msg/s');
    drawChart('ch-lat', 'tt-lat', chartHistory.latency, UI.warn, '延迟' + suf, 'ms'); // R9 tooltip avg 不重复：标题不带 avg/p99，图例+tooltip 标注
    drawChart('ch-frames', 'tt-frames', chartHistory.frames, UI.success, '投递速率' + suf, 'msg/s');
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
  // R8 C4⑥ 绘制前按窗口剔除窗外点（以最后采样为窗右端，stale 冻结窗），
  // 轴标注与映射同为窗口秒数，不钳制窗外点到左缘造假平台
  if (data && data.length && data[data.length - 1].t) {
    data = pruneWindowPoints(data, data[data.length - 1].t, chartHistory.maxLen);
  }
  var realPts = (data || []).filter(function(d) { return d && !d.gap && d.v != null; });
  if (!data || realPts.length < 1 || realPts.every(function(d) { return !(d.v > 0) && !(d.p99 > 0); })) {
    var es = emptyState('charts', _chartFreshness, false);
    /* 空态轴线（shell R2）：网格+坐标轴+刻度，不留黑块；文案走 analyze emptyState */
    ctx.strokeStyle = UI.surface; ctx.lineWidth = 0.5;
    for (var gi = 0; gi <= 4; gi++) {
      var gy = pad.t + (h * gi) / 4;
      ctx.beginPath(); ctx.moveTo(pad.l, gy); ctx.lineTo(W - pad.r, gy); ctx.stroke();
      if (gi === 4) { /* R4 空态只在底轴标一次 0 */
        ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
        ctx.fillText('0', pad.l - 8, gy + 3);
      }
    }
    ctx.strokeStyle = UI.border; ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(pad.l, pad.t); ctx.lineTo(pad.l, pad.t + h);
    ctx.lineTo(W - pad.r, pad.t + h); ctx.stroke();
    ctx.fillStyle = UI.text; ctx.font = 'bold 12px system-ui'; ctx.textAlign = 'center';
    ctx.fillText(es.title, W / 2, H / 2 - 8);
    ctx.fillStyle = UI.textDim; ctx.font = '10px system-ui';
    ctx.fillText('运行仿真产生总线流量后按秒采样', W / 2, H / 2 + 12);
    ctx.fillStyle = UI.text; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
    ctx.fillText(title, pad.l, pad.t - 10);
    ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText(unit, W - pad.r, pad.t - 10);
    // R12 只有跳变帧、无真实速率点时明示原因，不裸显假速率大字
    var emptyJump = chartJumpNote(data);
    if (emptyJump.count || emptyJump.latestUnconfirmed) {
      ctx.fillStyle = UI.warn; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'center';
      ctx.fillText(emptyJump.count ? emptyJump.text : '首帧速率待确认 · 下一帧同量级即接受', W / 2, H / 2 + 28);
    }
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
  ctx.strokeStyle = UI.surface; ctx.lineWidth = 0.5;
  var seenTickLabels = {};
  for (var i = 0; i <= yTicks; i++) {
    var y = pad.t + (h * i) / yTicks;
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(W - pad.r, y); ctx.stroke();
    /* R4 Y 轴刻度去重 + analyze fmtAxis 小数刻度：同值只标一次（网格线保留） */
    var tickLabel = fmtAxis(maxV - (range * i) / yTicks);
    if (!seenTickLabels[tickLabel]) {
      seenTickLabels[tickLabel] = true;
      ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
      ctx.fillText(tickLabel, pad.l - 8, y + 3);
    }
  }
  // R10 C4 稀疏采样态：<5 个真实采样点只画点+明示采样不足，不画中位线
  // 横贯无数据区冒充趋势；中位线即使画也只跨首末真实采样 x 区间。
  var sparse = realPts.length < 5;
  var firstReal = realPts[0], lastReal = realPts[realPts.length - 1];
  var dataX0 = xOf(firstReal, data.indexOf(firstReal));
  var dataX1 = xOf(lastReal, data.indexOf(lastReal));
  var avgY = pad.t + (maxV - Math.min(maxV, median)) * ys;
  if (!sparse) {
    ctx.strokeStyle = color + '44'; ctx.lineWidth = 1; ctx.setLineDash([4, 6]);
    ctx.beginPath(); ctx.moveTo(dataX0, avgY); ctx.lineTo(dataX1, avgY); ctx.stroke();
    ctx.setLineDash([]);
  }
  ctx.fillStyle = color + '88'; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
  var _p99LabelY = null;
  if (realPts.length && realPts[realPts.length - 1].p99 != null) {
    _p99LabelY = pad.t + (maxV - Math.min(maxV, realPts[realPts.length - 1].p99)) * ys + 3;
  }
  // R8 C4⑦/R9 C4② 中位标签避让大字/裁剪区、p99 标签与曲线本体（右缘末点）。
  // R11 标签绘制移到曲线/p99 之后（见下方）：旧顺序垫底在曲线之下，
  // 曲线照样穿字，垫底口径名不副实。
  var curveY = pad.t + (maxV - Math.min(maxV, latest)) * ys;
  var medianLabelY = sparse ? null : placeMedianLabel(avgY, _p99LabelY, pad.t, pad.t + h, curveY);
  // Area/Line：gap 断点处断开分段绘制（间隙不连线、不填假平台）
  function segments(getV) {
    var segs = [], curSeg = [], prevT = 0;
    data.forEach(function(d, i) {
      var v = getV(d);
      if (d.gap || v == null) { if (curSeg.length) segs.push(curSeg); curSeg = []; prevT = 0; return; }
      // R10 时间间隙 >3.5s 断段：无数据区不连线/不填面积冒充连续趋势
      if (prevT && d.t && d.t - prevT > 3500 && curSeg.length) { segs.push(curSeg); curSeg = []; }
      if (d.t) prevT = d.t;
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
  if (sparse) {
    ctx.fillStyle = color;
    realPts.forEach(function(d) {
      var px = xOf(d, data.indexOf(d));
      var py = pad.t + (maxV - Math.min(maxV, d.v)) * ys;
      ctx.beginPath(); ctx.arc(px, py, 3, 0, Math.PI * 2); ctx.fill();
    });
  }
  // P99
  if (realPts[0] && realPts[0].p99 != null) {
    ctx.strokeStyle = UI.danger; ctx.lineWidth = 1.5; ctx.setLineDash([3, 5]);
    segments(function(d) { return d.p99; }).forEach(function(segPts) {
      ctx.beginPath();
      segPts.forEach(function(pt, i) { i === 0 ? ctx.moveTo(pt.x, pt.y) : ctx.lineTo(pt.x, pt.y); });
      ctx.stroke();
    });
    ctx.setLineDash([]);
    var lastP99 = realPts[realPts.length - 1].p99, p99Y = pad.t + (maxV - Math.min(maxV, lastP99)) * ys;
    ctx.fillStyle = UI.danger; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText('p99 ' + fmtChartVal(lastP99, unit), W - pad.r + 4, p99Y + 3);
    // R11 图例避让：旧 avg 图例与左下 '-60s' 轴标签同坐标重叠，
    // 图例右移至轴标签之后；窄图（w<300）窗口中心标签会撞图例，
    // 只留 p99 右端标签+tooltip 说明，不硬挤。
    if (w >= 300) {
      ctx.fillStyle = color; ctx.font = '9px system-ui'; ctx.textAlign = 'left';
      ctx.fillText('─ avg', pad.l + 38, pad.t + h + 12);
      ctx.fillStyle = UI.danger;
      ctx.fillText('── p99', pad.l + 88, pad.t + h + 12);
    }
  }
  // 中位/稀疏标签最后绘制：垫底遮住曲线段，标签不被曲线穿字。
  if (!sparse) {
    var medianText = '中位 ' + fmtChartVal(median, unit);
    ctx.font = '9px system-ui'; ctx.textAlign = 'right';
    var medianW = ctx.measureText(medianText).width;
    ctx.fillStyle = tokenRgba(UI.bgDeep, 0.88);
    ctx.fillRect(W - pad.r - medianW - 4, medianLabelY - 10, medianW + 8, 14);
    ctx.fillStyle = color + '88';
    ctx.fillText(medianText, W - pad.r, medianLabelY);
  } else {
    // R11 C4 稀疏提示：按绘图区宽度选短文案（窄图长文案溢出右缘压
    // p99 标签）+ 垫底 pill，底边留 6px 不压 x 轴标签行。
    var sparseText = sparseChartNote(realPts.length, w);
    ctx.font = 'bold 10px system-ui';
    var sparseW = Math.min(ctx.measureText(sparseText).width + 12, w - 8);
    ctx.fillStyle = tokenRgba(UI.bgDeep, 0.88);
    ctx.fillRect(pad.l + 4, pad.t + h - 22, sparseW, 16);
    ctx.strokeStyle = tokenRgba(UI.warn, 0.45); ctx.lineWidth = 1;
    ctx.strokeRect(pad.l + 4.5, pad.t + h - 21.5, sparseW - 1, 15);
    ctx.fillStyle = UI.warnSoft; ctx.textAlign = 'left';
    ctx.fillText(sparseText, pad.l + 10, pad.t + h - 11);
    ctx.textAlign = 'right';
  }
  // Time hints
  ctx.fillStyle = UI.border; ctx.font = '8px system-ui'; ctx.textAlign = 'right';
  var frozenLbl = _chartFreshness === 'stale' || _chartFreshness === 'disconnected';
  ctx.fillText(frozenLbl ? '最后采样' : '现在', W - pad.r, pad.t + h + 12);
  ctx.textAlign = 'left';
  ctx.fillText('-' + chartHistory.maxLen + 's', pad.l, pad.t + h + 12);
  ctx.textAlign = 'center';
  ctx.fillText('窗口 ' + chartHistory.maxLen + 's · ' + realPts.length + ' 采样', pad.l + w / 2, pad.t + h + 12);
  // Big value：latest 只取真实采样点。R12 最新帧是计数器跳变时该帧
  // v=null 不入 realPts，大字显最后真实值并标注，不裸显假速率。
  var jumpNote = chartJumpNote(data);
  ctx.fillStyle = color; ctx.font = 'bold 22px system-ui'; ctx.textAlign = 'right';
  ctx.fillText(fmtChartVal(latest, unit), W - pad.r, pad.t + 18);
  var bigNoteY = pad.t + 30;
  // R13 最新真实点距右端 >3s 标年龄（旧值不冒充当前值）；与跳变/
  // 待确认说明合并一行，不堆叠遮曲线。
  var ageNote = chartLatestAgeLabel(data, tEnd, Date.now(), frozenLbl);
  var bigParts = [];
  if (jumpNote.latestJump) bigParts.push('跳变帧不计速率');
  else if (jumpNote.latestUnconfirmed) bigParts.push('首帧速率待确认');
  if (ageNote.text) bigParts.push(ageNote.text);
  else if (jumpNote.latestJump) bigParts.push('上为最后真实值');
  if (bigParts.length) {
    ctx.fillStyle = UI.warn; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText(bigParts.join(' · '), W - pad.r, bigNoteY);
    bigNoteY += 12;
  }
  if (latest > maxV) {
    ctx.fillStyle = UI.danger; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText('最新值超量程', W - pad.r, bigNoteY);
  }
  // Title
  ctx.fillStyle = UI.text; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
  ctx.fillText(title, pad.l, pad.t - 10);
  ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
  ctx.fillText(unit, W - pad.r - 52, pad.t - 10);
  // 左上标注纵向堆叠：陈旧/断连、裁剪、跳变三者可同屏不重叠
  var leftNoteY = pad.t + 14;
  if (_chartFreshness === 'stale' || _chartFreshness === 'disconnected') {
    ctx.strokeStyle = _chartFreshness === 'stale' ? UI.warn : UI.danger;
    ctx.lineWidth = 1; ctx.setLineDash([5, 4]);
    ctx.strokeRect(pad.l + .5, pad.t + .5, w - 1, h - 1); ctx.setLineDash([]);
    ctx.fillStyle = _chartFreshness === 'stale' ? UI.warn : UI.danger;
    ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
    ctx.fillText(_chartFreshness === 'stale' ? '数据陈旧 · 最后已知' : '已断连 · 最后已知', pad.l + 6, leftNoteY);
    leftNoteY += 14;
  }
  if (scale.clipped > 0) {
    ctx.fillStyle = UI.danger; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText('▲ ' + scale.clipped + ' 个采样点超量程 · 峰值 ' + fmtChartVal(scale.peak, unit) + ' ' + unit + ' 已裁剪',
      pad.l + 6, leftNoteY);
    leftNoteY += 14;
  }
  if (jumpNote.count && !jumpNote.latestJump) {
    // 最新帧跳变时右上大字旁已标注；历史跳变在左上计数明示
    ctx.fillStyle = UI.warn; ctx.font = 'bold 9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText(jumpNote.text, pad.l + 6, leftNoteY);
  }
  // Hover
  c.onmousemove = function(e) {
    var rect = c.getBoundingClientRect(), mx = e.clientX - rect.left, my = e.clientY - rect.top;
    if (mx < pad.l || mx > W - pad.r) { document.getElementById(tooltipId).style.display = 'none'; return; }
    var idx = 0, best = 1e9;
    data.forEach(function(d, i) { if (d.gap || d.v == null) return; var dd = Math.abs(xOf(d, i) - mx); if (dd < best) { best = dd; idx = i; } });
    if (idx < 0 || idx >= data.length) { document.getElementById(tooltipId).style.display = 'none'; return; }
    var d = data[idx], v = d.v != null ? d.v : d, tt = document.getElementById(tooltipId);
    // R2 M9：tooltip 全 DOM/textContent 构建（标题/单位是后端字符串）
    tt.textContent = '';
    var bEl = document.createElement('b'); bEl.textContent = String(title == null ? '' : title);
    tt.appendChild(bEl);
    tt.appendChild(document.createTextNode(' ' + (d.p99 != null ? 'avg ' : '') + fmtChartVal(v, unit) + ' ' + unit + (v > maxV ? '（超量程）' : '')));
    if (d.p99 != null) {
      tt.appendChild(document.createElement('br'));
      var pEl = document.createElement('span'); pEl.style.color = 'var(--danger)';
      pEl.textContent = 'p99 ' + fmtChartVal(d.p99, unit) + ' ' + unit;
      tt.appendChild(pEl);
    }
    tt.appendChild(document.createElement('br'));
    var agoEl = document.createElement('span'); agoEl.style.color = 'var(--text-dim)'; // R11 年龄小字对比度
    // R14 年龄墙钟口径：stale 亦报距现在真实年龄（窗映射仍冻结于最后采样）
    agoEl.textContent = d.t ? tooltipAgeLabel(d.t, tEnd, Date.now(), frozenLbl)
      : (data.length - idx) + 's 前';
    tt.appendChild(agoEl);
    tt.style.display = 'block';
    // R11 按 tooltip 实际尺寸钳位/翻侧，右缘不被 chart-box 裁掉
    var ttPos = chartTooltipPos(xOf(d, idx), pad.t + (maxV - Math.min(maxV, v)) * ys,
      W, H, tt.offsetWidth || 120, tt.offsetHeight || 48);
    tt.style.left = ttPos.left + 'px';
    tt.style.top = ttPos.top + 'px';
  };
  c.onmouseleave = function() { document.getElementById(tooltipId).style.display = 'none'; };
}

// ════════════════════════════════════════════════════════════════
// Topic selector population
// ════════════════════════════════════════════════════════════════

var _chartTopicNote = '';
var _chartTopicNoteGone = ''; // 回落 note 对应的消失话题，重现时清除 note
var _chartTopicMissingSince = 0;
function _renderChartTopicNote() {
  var note = document.getElementById('chart-topic-note');
  if (!note) return;
  if (note.textContent !== _chartTopicNote) note.textContent = _chartTopicNote;
  note.classList.toggle('u-hidden', !_chartTopicNote);
}
function populateTopicSelector() {
  var sel = document.getElementById('chart-topic');
  if (!sel) return;
  var topics = ((_topoData && _topoData.metrics) || {}).topics || [];
  topics = Array.from(new Set(topics.filter(Boolean).map(function(t) { return t.topic || t.name || ''; }).filter(Boolean))).sort();
  // R9 C4① 以 chartTopic 为准重建（旧实现以 sel.value 为准，保存的话题
  // 不在选项里时 value=''，重建后选择丢失）；话题消失明示回落全部并同步
  // R10 回落 note 重现清除：消失话题回来后 note 不再陈旧挂着
  if (_chartTopicNoteGone && topics.indexOf(_chartTopicNoteGone) >= 0) {
    _chartTopicNote = ''; _chartTopicNoteGone = '';
  }
  var resolved = resolveChartTopic(chartTopic, topics);
  if (!resolved.fallback) _chartTopicMissingSince = 0;
  if (resolved.fallback && !_chartTopicMissingSince) _chartTopicMissingSince = Date.now();
  // 宽限期：话题短暂消失（重启间隙）不立刻回落丢选择，持续缺失 10s 才回落
  var inGrace = resolved.fallback && (Date.now() - _chartTopicMissingSince < 10000);
  if (resolved.fallback && !inGrace) {
    _chartTopicMissingSince = 0;
    _chartTopicNote = '原话题 ' + resolved.gone + ' 已消失，已回落全部话题';
    _chartTopicNoteGone = resolved.gone;
    chartTopic = '';
    chartPrevPub = -1; chartPrevDel = -1; chartLastSampleMs = 0; _jumpStatePub = { pending: 0, regime: false, memory: [] }; _jumpStateDel = { pending: 0, regime: false, memory: [] };
    chartHistory = { rate: [], latency: [], frames: [], maxLen: chartHistory.maxLen };
    _chartGapPending = false;
    _saveChartState();
  }
  _renderChartTopicNote();
  var desired = [{ value: '', text: '全部话题' }];
  // R10 选择器全名区分：同叶名不同命名空间话题靠全名分辨，不只显叶名
  topics.forEach(function(n) { desired.push({ value: n, text: n }); });
  if ((resolved.pending || inGrace) && chartTopic && topics.indexOf(chartTopic) < 0) {
    desired.push({ value: chartTopic, text: chartTopic + '（等待数据）' });
  }
  var current = [];
  for (var i = 0; i < sel.options.length; i++) {
    current.push({ value: sel.options[i].value, text: sel.options[i].textContent });
  }
  if (JSON.stringify(current) === JSON.stringify(desired) && sel.value === chartTopic) return;
  sel.textContent = '';
  desired.forEach(function(o) {
    var opt = document.createElement('option');
    opt.value = o.value;
    opt.textContent = o.text;
    if (o.value === chartTopic) opt.selected = true;
    sel.appendChild(opt);
  });
  sel.value = chartTopic;
}

// ════════════════════════════════════════════════════════════════
// Event handlers (Phase 4.9: ES module exports; app.js publishes them
// under window.flowboard for inline-onclick handlers)
// ════════════════════════════════════════════════════════════════

export function onChartTopicChange() {
  chartTopic = document.getElementById('chart-topic').value;
  _chartTopicNote = ''; _chartTopicNoteGone = ''; _renderChartTopicNote();
  chartPrevPub = -1;
  chartPrevDel = -1;
  _jumpStatePub = { pending: 0, regime: false, memory: [] }; _jumpStateDel = { pending: 0, regime: false, memory: [] };
  chartLastSampleMs = 0;
  chartHistory = { rate: [], latency: [], frames: [], maxLen: chartHistory.maxLen };
  _chartGapPending = false;
  _saveChartState();
}

export function onChartRangeChange() {
  chartHistory.maxLen = parseInt(document.getElementById('chart-range').value) || 60;
  // R9 C4② 切时间窗按新窗 prune 保留历史（旧实现整段清空）；以最后采样
  // 为窗右端，stale 时最后已知曲线不被墙钟剪掉
  ['rate', 'latency', 'frames'].forEach(function(a) {
    chartHistory[a] = pruneHistoryForWindow(chartHistory[a], chartHistory.maxLen);
  });
  if (_lastDraw && _chartVisible) _lastDraw();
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
