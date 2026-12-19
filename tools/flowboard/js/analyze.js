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

// 延迟全站统一 ms（R7：QoS/帧/图表/摘要同单位，不再 µs/ms 混排）。
// 入参仍是后端 µs；<1ms 保留 2 位小数不丢精度（如 0.38ms）。
export function fmtLatMs(v) {
  var us = num(v);
  if (us <= 0) return '—';
  var ms = us / 1000;
  if (ms < 1) return ms.toFixed(2) + 'ms';
  if (ms < 100) return ms.toFixed(2) + 'ms';
  return ms.toFixed(1) + 'ms';
}
export function fmtLatUs(v) { return fmtLatMs(v); }
// 图表延迟轴数值（ms，小数）：轴刻度/大字/tooltip 共用，避免整数 µs 量程。
export function latMsValue(vUs) { return num(vUs) / 1000; }
export function fmtMsValue(ms) {
  var n = num(ms);
  if (n <= 0) return '0';
  if (n < 1) return n.toFixed(2);
  if (n < 100) return n.toFixed(1);
  return String(Math.round(n));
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

// 图表量程（R7 稳健量程）：以 p90 为主量程，尖峰不撑满量程把常态曲线压贴地。
// 例：常态 ~486、单点尖峰 10000 时量程 ~1000，尖峰钳制到顶并由调用方标注
// 「▲ N 点超量程 · 峰值 X 已裁剪」；持续高位（p90 本身高）量程随之抬高不误裁。
// 返回 clipped/peak 供标注，最新值是否为尖峰由调用方明示，不许静默藏峰。
export function chartScale(values, p99s) {
  // 0 是真实采样（无流量期）必须入分位，滤掉 0 会让零星尖峰把量程撑满
  var vals = (values || []).map(num).filter(function (v) { return v >= 0; }).sort(function (a, b) { return a - b; });
  var peak = vals.length ? vals[vals.length - 1] : 0;
  var maxV = 1, p90 = 0;
  if (vals.length && peak > 0) {
    p90 = vals[Math.min(vals.length - 1, Math.floor(vals.length * 0.9))];
    var median = vals[Math.floor(vals.length / 2)];
    // p90 为主；中位兜底；样本少时含峰值不裁；p90=0（稀疏尖峰）量程含峰
    maxV = Math.max(p90 * 1.25, median * 2); // 无 1 地板：ms 延迟常态 <1
    if (vals.length < 8 || p90 <= 0) maxV = Math.max(maxV, peak * 1.1);
  }
  var p99vals = (p99s || []).map(num).filter(function (v) { return v > 0; }).sort(function (a, b) { return a - b; });
  var p99peak = p99vals.length ? p99vals[p99vals.length - 1] : 0;
  if (p99vals.length) {
    var p99med = p99vals[Math.floor(p99vals.length / 2)];
    // p99 中位可抬量程但封顶 3 倍主量程，p99 尖峰同样裁剪标注不压扁 avg
    maxV = Math.max(maxV, Math.min(p99med * 1.25, maxV * 3));
  }
  var pow = Math.pow(10, Math.floor(Math.log10(maxV)));
  var norm = maxV / pow;
  var nice = norm <= 1 ? 1 : norm <= 2 ? 2 : norm <= 2.5 ? 2.5 : norm <= 5 ? 5 : 10;
  var top = nice * pow;
  var ticks = [];
  for (var i = 0; i <= 4; i++) ticks.push((top * i) / 4);
  var clipped = vals.filter(function (v) { return v > top; }).length +
    p99vals.filter(function (v) { return v > top; }).length;
  return { max: top, ticks: ticks, clipped: clipped, peak: Math.max(peak, p99peak), p90: p90 };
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

// ── R7 纯逻辑：QoS 签名 / 话题消失 / 原型安全频率表 / 帧分级 / 矩阵分组筛选 ──

// QoS 渲染签名：任一展示字段变化都必须变签名（deadline/lat/subs/covered 口径
// 全入键），签名不变才许跳过重绘；过滤词与新鲜度同入键。
export function qosSignature(topics, freshnessState, filterText) {
  var parts = [String(freshnessState || ''), String(filterText || '')];
  (topics || []).filter(Boolean).forEach(function (t) {
    parts.push([
      t.source || '', t.topic || t.name || '', num(t.pub), num(t.del), num(t.drop),
      num(t.deadline_violations), num(t.lat_us), num(t.p99_us), num(t.freq),
      t.subs == null ? '?' : num(t.subs),
      t.qos_reliability || t.reliability || '',
    ].join(':'));
  });
  return parts.join('|');
}

// 图表话题消失：prev 计数器置 -1（未知）而非写 0 假零；话题回归首帧
// counterRate(-1, x)=0 不造尖峰，消失期间不 push 假零点。
export function chartPrevAfterSample(found, nowPub, nowDel) {
  if (!found) return { prevPub: -1, prevDel: -1, push: false };
  return { prevPub: num(nowPub), prevDel: num(nowDel), push: true };
}

// 话题频率表：Object.create(null) 原型键安全（话题名 __proto__/constructor
// 不污染原型、不被吞）。
export function buildFreqByTopic(topics) {
  var map = Object.create(null);
  (topics || []).filter(Boolean).forEach(function (t) {
    map[t.topic || t.name || ''] = num(t.freq);
  });
  return map;
}

// 帧丢包分级（C2 报警疲劳）：按本帧丢包率分级而非有丢就整行红底；
// ageIndex 越大（越旧）强调衰减，旧行只留左色条不整行红。
export function frameTone(dDrop, dPub, ageIndex) {
  var drop = num(dDrop);
  if (drop <= 0) return { level: 'none', decayed: false };
  var rate = drop / Math.max(1, num(dPub) + drop);
  var level = rate >= 0.01 ? 'bad' : 'warn';
  return { level: level, decayed: num(ageIndex) >= 3, rate: rate };
}

// 端点状态：发布端无频率=失活（可找）；订阅端无频率数据是常态，
// 明确标 sub-nofreq 与失活区分，不冒充活跃也不误报失活。
export function endpointState(e) {
  var role = (e && e.role) || 'unknown';
  var freq = num(e && e.freq);
  if ((role === 'pub' || role === 'pubsub') && freq <= 0) return 'inactive-pub';
  if (role === 'sub' && freq <= 0) return 'sub-nofreq';
  if (freq > 0) return 'active';
  return 'unknown';
}

export function filterEndpoints(list, mode) {
  var eps = (list || []).filter(Boolean);
  if (!mode || mode === 'all') return eps.slice();
  return eps.filter(function (e) {
    var st = endpointState(e);
    if (mode === 'inactive') return st === 'inactive-pub';
    if (mode === 'active') return st === 'active';
    if (mode === 'sub') return e.role === 'sub' || e.role === 'pubsub';
    return true;
  });
}

// 进程分组：组头摘要（端点/发布/订阅/失活数）+ 默认展开策略——
// 含失活发布端的组默认展开（问题可找），其余默认折叠，首组展开作锚点；
// 用户手动展开/折叠（overrides: node->bool）优先于默认。
export function groupEndpoints(list, overrides) {
  var eps = (list || []).filter(Boolean).slice().sort(function (a, b) {
    return String(a.node || '').localeCompare(String(b.node || '')) ||
      String(a.topic || '').localeCompare(String(b.topic || '')) ||
      String(a.role || '').localeCompare(String(b.role || ''));
  });
  var groups = [], byNode = Object.create(null);
  eps.forEach(function (e) {
    var node = e.node || '?';
    var g = byNode[node];
    if (!g) {
      g = byNode[node] = { node: node, endpoints: [], pub: 0, sub: 0, inactive: 0, active: 0 };
      groups.push(g);
    }
    g.endpoints.push(e);
    if (e.role === 'pub' || e.role === 'pubsub') g.pub++;
    if (e.role === 'sub' || e.role === 'pubsub') g.sub++;
    var st = endpointState(e);
    if (st === 'inactive-pub') g.inactive++;
    if (st === 'active') g.active++;
  });
  groups.forEach(function (g, i) {
    var def = i === 0 || g.inactive > 0;
    g.expanded = overrides && Object.prototype.hasOwnProperty.call(overrides, g.node)
      ? !!overrides[g.node] : def;
  });
  return groups;
}
