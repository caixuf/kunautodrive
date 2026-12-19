// analyze.js — F2 分析页纯逻辑层（无 DOM，时钟/数据注入，可单测）
// F2-C1 话题 QoS / F2-C2 帧监控 / F2-C3 进程话题矩阵 / F2-C4 实时图表
// 渲染在 app.js / charts.js，只消费这里的判读与格式化结果。

export function num(v) {
  var n = Number(v);
  return Number.isFinite(n) ? n : 0;
}

export function fmtCount(v) {
  var n = Math.round(num(v));
  if (Math.abs(n) >= 1e8) return (n / 1e8).toFixed(2) + '亿';
  if (Math.abs(n) >= 1e4) return (n / 1e4).toFixed(1) + '万';
  return n.toLocaleString('en-US');
}

export function fmtLatUs(v) {
  var us = num(v);
  if (us <= 0) return '—';
  if (us < 1000) return Math.round(us) + 'µs';
  if (us < 100000) return (us / 1000).toFixed(2) + 'ms';
  return (us / 1000).toFixed(1) + 'ms';
}

export function fmtHz(v) {
  var hz = num(v);
  if (hz <= 0) return '0';
  return hz >= 100 ? String(Math.round(hz)) : hz.toFixed(1);
}

// 投递率：del 是全部订阅者的投递总数，期望投递 = pub × subs。
// pub=0 或 subs=0（无订阅者）时无定义返回 null，不许编 0%/100%。
export function deliveryRatio(t) {
  var pub = num(t && t.pub), del = num(t && t.del);
  if (!t || t.subs == null) return null; // subs 缺失=未知，不编造
  var subs = num(t.subs);
  if (pub <= 0 || subs <= 0) return null;
  return Math.min(1, Math.max(0, del / (pub * subs)));
}

export function topicRisk(t) {
  var dlRate = num(t && t.pub) > 0 ? num(t && t.deadline_violations) / num(t.pub) : 0;
  var ratio = deliveryRatio(t);
  var dropRate = num(t && t.pub) > 0 ? num(t && t.drop) / num(t.pub) : 0;
  if (dropRate > 0.01 || dlRate > 0.01 || (ratio !== null && ratio < 0.9)) return 'bad';
  if (dropRate > 0 || dlRate > 0 || (ratio !== null && ratio < 0.99)) return 'warn';
  if (num(t && t.pub) > 0 && t && t.subs == null) return 'warn'; // 未知不冒充健康
  if (num(t && t.pub) > 0 && t && t.subs != null && num(t.subs) <= 0) return 'warn';
  if (num(t && t.freq) <= 0 && num(t && t.pub) > 0) return 'warn';
  return 'ok';
}

// 风险优先排序：丢包/超时多的在前，其次投递率低，其次频率高。
export function sortTopics(list) {
  list = (list || []).filter(Boolean);
  var rank = { bad: 0, warn: 1, ok: 2 };
  return (list || []).slice().sort(function (a, b) {
    var ra = rank[topicRisk(a)], rb = rank[topicRisk(b)];
    if (ra !== rb) return ra - rb;
    var pa = deliveryRatio(a), pb = deliveryRatio(b);
    pa = pa === null ? 1 : pa; pb = pb === null ? 1 : pb;
    if (pa !== pb) return pa - pb;
    var da = num(a.deadline_violations), db = num(b.deadline_violations);
    if (da !== db) return db - da;
    return num(b.freq) - num(a.freq);
  });
}

export function summarizeTopics(list) {
  list = (list || []).filter(Boolean);
  var s = { count: 0, pub: 0, del: 0, drop: 0, deadline: 0, bad: 0, warn: 0, nosub: 0, unknownSubs: 0, covered: 0, maxLatUs: 0, reliable: 0 };
  (list || []).forEach(function (t) {
    s.count++;
    s.pub += num(t.pub); s.del += num(t.del);
    s.drop += num(t.drop); s.deadline += num(t.deadline_violations);
    var r = topicRisk(t);
    if (r === 'bad') s.bad++; else if (r === 'warn') s.warn++;
    if (num(t.pub) > 0 && t.subs != null && num(t.subs) <= 0) s.nosub++;
    if (num(t.pub) > 0 && t.subs == null) s.unknownSubs++;
    if (num(t.lat_us) > s.maxLatUs) s.maxLatUs = num(t.lat_us);
    if ((t.qos_reliability || t.reliability) === 'reliable') s.reliable++;
  });
  var expected = 0, delivered = 0;
  (list || []).forEach(function (t) {
    if (t.subs == null) return;
    var subs = num(t.subs);
    if (num(t.pub) > 0 && subs > 0) {
      var exp = num(t.pub) * subs;
      s.covered++; expected += exp; delivered += Math.max(0, Math.min(num(t.del), exp)); // 逐话题钳制，超额不抵消
    }
  });
  s.ratio = expected > 0 ? Math.min(1, delivered / expected) : null;
  return s;
}

export function summarizeEndpoints(list) {
  list = (list || []).filter(Boolean);
  var nodes = Object.create(null), topics = Object.create(null);
  var s = { count: 0, nodes: 0, topics: 0, pub: 0, sub: 0, pubsub: 0, unknown: 0, active: 0, maxFreq: 0 };
  (list || []).forEach(function (e) {
    s.count++;
    if (e.node) nodes[e.node] = true;
    if (e.topic) topics[e.topic] = true;
    var role = e.role || 'unknown';
    if (role === 'pub') s.pub++;
    else if (role === 'sub') s.sub++;
    else if (role === 'pubsub') s.pubsub++;
    else s.unknown++;
    if (num(e.freq) > 0 && (role === 'pub' || role === 'pubsub')) s.active++;
    if (num(e.freq) > s.maxFreq) s.maxFreq = num(e.freq);
  });
  s.nodes = Object.keys(nodes).length;
  s.topics = Object.keys(topics).length;
  return s;
}

// 帧采样去重判读：计数器全同且模式/延迟未变 = 静默重复帧。
// 静默帧最多每 heartbeatMs 记一条（标注静默），不许刷屏冒充活动。
export function frameSampleDecision(prev, cur, nowMs, heartbeatMs) {
  if (!cur) return { record: false, silent: true, reset: false };
  if (!prev) return { record: true, silent: false, reset: false };
  var reset = cur.pub < prev.pub || cur.del < prev.del || cur.drop < prev.drop;
  var changed = reset || cur.pub !== prev.pub || cur.del !== prev.del ||
    cur.drop !== prev.drop || cur.mode !== prev.mode; // lat 抖动不构成新帧
  if (changed) return { record: true, silent: false, reset: reset };
  if (nowMs - (prev.atMs || 0) >= (heartbeatMs || 5000)) {
    return { record: true, silent: true, reset: false };
  }
  return { record: false, silent: true, reset: false };
}

export function frameDelta(prev, cur) {
  if (!cur) return { dPub: 0, dDel: 0, dDrop: 0, reset: false };
  if (!prev) return { dPub: 0, dDel: 0, dDrop: 0, reset: false };
  function d(a, b) { return b >= a ? b - a : 0; } // 逐计数器回退报 0，不编造增量
  return {
    dPub: d(prev.pub, cur.pub),
    dDel: d(prev.del, cur.del),
    dDrop: d(prev.drop, cur.drop),
    reset: cur.pub < prev.pub || cur.del < prev.del || cur.drop < prev.drop,
  };
}

// 空态文案：诚实说明为何无数据、如何产生；过滤无结果与真无数据分开。
export function emptyState(kind, freshnessState, hasFilter) {
  if (hasFilter) {
    return { title: '过滤无匹配', hint: '当前话题过滤条件下没有条目，清空侧栏「话题过滤」可看全部。' };
  }
  var base = {
    qos: { title: '暂无话题 QoS 数据', hint: 'metrics.topics 为空：仿真未运行或总线尚未产生话题流量。运行选中路线后这里按风险排序显示每话题发布/接收/丢包/延迟。' },
    frames: { title: '暂无帧采样', hint: '总线计数器尚无样本。运行仿真产生消息流量后，这里记录每帧发布/投递/丢弃增量。' },
    matrix: { title: '暂无进程 / 话题注册', hint: 'endpoints 与节点话题表均为空：节点未启动或未注册。运行仿真后显示进程×话题×角色矩阵。' },
    charts: { title: '等待首个样本', hint: '计数器尚无变化。运行仿真后按秒采样发布/投递速率与延迟。' },
  }[kind] || { title: '暂无数据', hint: '' };
  if (freshnessState === 'stale') {
    return { title: base.title + '（数据陈旧）', hint: '当前数据已陈旧，下方为最后已知状态；恢复仿真推进后自动更新。' + base.hint };
  }
  if (freshnessState === 'disconnected') {
    return { title: base.title + '（已断连）', hint: '与 flowmond 的连接已断开，重连后自动恢复。' + base.hint };
  }
  if (freshnessState === 'demo') {
    return { title: base.title + '（演示模式）', hint: '演示数据不产生真实总线指标；连接后端并运行仿真后显示真实值。' };
  }
  return base;
}

// 图表量程：包含 p99 在内取 nice 上限，p99 不许画出图外。
export function chartScale(values, p99s) {
  var vals = (values || []).map(num).filter(function (v) { return v > 0; }).sort(function (a, b) { return a - b; });
  var maxV = 1;
  if (vals.length) {
    // 窗口自适应：以 p95 为主量程，单点尖峰不压扁曲线（超量程点绘制时钳制+标注）
    var p95 = vals[Math.max(0, Math.min(vals.length - 2, Math.floor(vals.length * 0.95)))];
    maxV = Math.max(p95 * 1.25, vals[vals.length - 1] * 0.35, 1);
  }
  var p99vals = (p99s || []).map(num).filter(function (v) { return v > 0; }).sort(function (a, b) { return a - b; });
  if (p99vals.length) {
    var p99med = p99vals[Math.floor(p99vals.length / 2)];
    maxV = Math.max(maxV, Math.min(p99med * 1.25, maxV * 3));
  }
  var pow = Math.pow(10, Math.floor(Math.log10(maxV)));
  var norm = maxV / pow;
  var nice = norm <= 1 ? 1 : norm <= 2 ? 2 : norm <= 2.5 ? 2.5 : norm <= 5 ? 5 : 10;
  var top = nice * pow;
  var ticks = [];
  for (var i = 0; i <= 4; i++) ticks.push((top * i) / 4);
  return { max: top, ticks: ticks };
}

export function fmtAxis(v) {
  var n = num(v);
  if (n >= 10000) return (n / 1000).toFixed(n >= 100000 ? 0 : 1) + 'k';
  if (n >= 100) return String(Math.round(n));
  if (n >= 10) return n.toFixed(n % 1 ? 1 : 0);
  return n.toFixed(n % 1 ? 2 : 0);
}

// 速率采样：计数器回退（重启）按新计数器计，不产生负速率。
export function counterRate(prev, cur, elapsedSec) {
  if (prev == null || prev < 0) return 0;
  var e = Math.max(0.05, num(elapsedSec) || 1);
  if (cur < prev) return 0; // 重启首帧不编造速率
  return (cur - prev) / e;
}
