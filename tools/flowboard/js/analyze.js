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
    if (num(b.freq) !== num(a.freq)) return num(b.freq) - num(a.freq);
    // R9 C1① 全序 tiebreak：topic+source 字典序，输入序翻转输出不变
    var ta = String(a.topic || a.name || ''), tb = String(b.topic || b.name || '');
    if (ta !== tb) return ta < tb ? -1 : 1;
    var sa = String(a.source || ''), sb = String(b.source || '');
    return sa < sb ? -1 : sa > sb ? 1 : 0;
  });
}

export function summarizeTopics(list) {
  list = (list || []).filter(Boolean);
  var s = { count: 0, pub: 0, del: 0, drop: 0, deadline: 0, bad: 0, warn: 0, nosub: 0, unknownSubs: 0, covered: 0, zeroPub: 0, maxLatUs: 0, reliable: 0, bestEffort: 0, unknownQos: 0 };
  (list || []).forEach(function (t) {
    s.count++;
    s.pub += num(t.pub); s.del += num(t.del);
    s.drop += num(t.drop); s.deadline += num(t.deadline_violations);
    var r = topicRisk(t);
    if (r === 'bad') s.bad++; else if (r === 'warn') s.warn++;
    if (num(t.pub) > 0 && t.subs != null && num(t.subs) <= 0) s.nosub++;
    if (num(t.pub) > 0 && t.subs == null) s.unknownSubs++;
    if (num(t.pub) <= 0) s.zeroPub++; // R9 账目：covered+nosub+unknownSubs+zeroPub=count
    if (num(t.lat_us) > s.maxLatUs) s.maxLatUs = num(t.lat_us);
    var rel = t.qos_reliability || t.reliability;
    if (rel === 'reliable') s.reliable++;
    else if (rel === 'best_effort') s.bestEffort++;
    else s.unknownQos++; // 远程话题未上报不默认尽力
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
  var resetCounters = resetCounterNames(prev, cur);
  var reset = resetCounters.length > 0;
  var changed = reset || cur.pub !== prev.pub || cur.del !== prev.del ||
    cur.drop !== prev.drop || cur.mode !== prev.mode; // lat 抖动不构成新帧
  if (changed) return { record: true, silent: false, reset: reset, resetCounters: resetCounters };
  if (nowMs - (prev.atMs || 0) >= (heartbeatMs || 5000)) {
    return { record: true, silent: true, reset: false };
  }
  return { record: false, silent: true, reset: false };
}

export function resetCounterNames(prev, cur) {
  if (!prev || !cur) return [];
  var names = [];
  if (num(cur.pub) < num(prev.pub)) names.push('pub');
  if (num(cur.del) < num(prev.del)) names.push('del');
  if (num(cur.drop) < num(prev.drop)) names.push('drop');
  return names;
}
export function frameDelta(prev, cur) {
  if (!cur || !prev) return { dPub: 0, dDel: 0, dDrop: 0, reset: false, resetCounters: [], partialReset: false, fullReset: false };
  function d(a, b) { return b >= a ? b - a : 0; } // 逐计数器回退报 0，不编造增量
  var rc = resetCounterNames(prev, cur);
  // 全重启=发布与投递同时回退；单计数器回退是部分回退，其余增量仍可信
  var full = rc.indexOf('pub') >= 0 && rc.indexOf('del') >= 0;
  return {
    dPub: d(prev.pub, cur.pub),
    dDel: d(prev.del, cur.del),
    dDrop: d(prev.drop, cur.drop),
    reset: rc.length > 0, resetCounters: rc,
    partialReset: rc.length > 0 && !full, fullReset: full,
  };
}

// 空态文案：诚实说明为何无数据、如何产生；过滤无结果与真无数据分开。
export function emptyState(kind, freshnessState, hasFilter) {
  if (hasFilter) {
    // R9 C2① 过滤空态不吞 stale/断连：两者同时明示
    var fresh = freshnessState === 'stale' ? '（数据陈旧）'
      : freshnessState === 'disconnected' ? '（已断连）'
      : freshnessState === 'demo' ? '（演示模式）' : '';
    var freshHint = freshnessState === 'stale' ? '当前数据已陈旧，为最后已知状态；'
      : freshnessState === 'disconnected' ? '与 flowmond 的连接已断开，重连后自动恢复；' : '';
    return { title: '过滤无匹配' + fresh, hint: freshHint + '当前话题过滤条件下没有条目，清空侧栏「话题过滤」可看全部。' };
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
  // 0 是真实采样（无流量期）必须入分位，滤掉 0 会让零星尖峰把量程撑满；
  // null/undefined 是断线断点（间隙），不是 0，不入分位。
  var rawVals = (values || []).map(function (v) { return v == null ? null : num(v); });
  var vals = rawVals.filter(function (v) { return v != null && v >= 0; }).sort(function (a, b) { return a - b; });
  var peak = vals.length ? vals[vals.length - 1] : 0;
  var maxV = 0, p90 = 0;
  if (vals.length && peak > 0) {
    // R8 p90 悬崖修：索引 ceil(0.9n)-1。旧 floor(0.9n) 在 n=60、6 个尖峰时
    // 正好取到首个尖峰（索引54），量程跳 20000；新索引53 取常态值。
    p90 = vals[Math.max(0, Math.ceil(vals.length * 0.9) - 1)];
    var median = vals[Math.floor(vals.length / 2)];
    // p90 为主；中位兜底；样本少时含峰值不裁；p90=0（稀疏尖峰）量程含峰
    maxV = Math.max(p90 * 1.25, median * 2); // 无 1 地板：ms 延迟常态 <1
    if (vals.length < 8 || p90 <= 0) maxV = Math.max(maxV, peak * 1.1);
  }
  var rawP99 = (p99s || []).map(function (v) { return v == null ? null : num(v); });
  var p99vals = rawP99.filter(function (v) { return v != null && v > 0; }).sort(function (a, b) { return a - b; });
  var p99peak = p99vals.length ? p99vals[p99vals.length - 1] : 0;
  if (p99vals.length) {
    var p99med = p99vals[Math.floor(p99vals.length / 2)];
    if (maxV <= 0) {
      // R8：avg 全零、只有 p99 小值时量程由 p99 主导，不许 1 地板把 p99 压贴地
      maxV = p99med * 1.25;
    } else {
      // p99 中位可抬量程但封顶 3 倍主量程，p99 尖峰同样裁剪标注不压扁 avg
      maxV = Math.max(maxV, Math.min(p99med * 1.25, maxV * 3));
    }
  }
  if (!(maxV > 0)) maxV = 1;
  var pow = Math.pow(10, Math.floor(Math.log10(maxV)));
  var norm = maxV / pow;
  // R9 C4③ nice 档位细化：旧 1/2/2.5/5/10 在 norm=2.6 时量程近翻倍、顶空近半屏
  var tiers = [1, 1.2, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10];
  var nice = 10;
  for (var ti = 0; ti < tiers.length; ti++) { if (norm <= tiers[ti]) { nice = tiers[ti]; break; } }
  var top = nice * pow;
  var ticks = [];
  for (var i = 0; i <= 4; i++) ticks.push((top * i) / 4);
  // R8 clipped 按采样点去重：同一样本 avg 与 p99 同时超量程只算 1 个采样点
  var clipped = 0;
  var nPts = Math.max(rawVals.length, rawP99.length);
  for (var ci = 0; ci < nPts; ci++) {
    if ((rawVals[ci] != null && rawVals[ci] > top) || (rawP99[ci] != null && rawP99[ci] > top)) clipped++;
  }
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
  // R9 C1③ JSON 编码防分隔符碰撞（话题名含 :/| 不与另一组字段撞签名）
  return JSON.stringify([String(freshnessState || ''), String(filterText || ''),
    (topics || []).filter(Boolean).map(function (t) {
      return [
        t.source || '', t.topic || t.name || '', num(t.pub), num(t.del), num(t.drop),
        num(t.deadline_violations), num(t.lat_us), num(t.p50_us), num(t.p99_us), num(t.freq),
        t.subs == null ? null : num(t.subs),
        t.qos_reliability || t.reliability || '',
      ];
    })]);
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
  // 多源同名取 max（旧实现后写覆盖，取到谁看顺序）；来源明细见 buildFreqIndex
  var map = Object.create(null);
  (topics || []).filter(Boolean).forEach(function (t) {
    var k = t.topic || t.name || '';
    map[k] = Math.max(num(map[k]), num(t.freq));
  });
  return map;
}

// R8 C3⑤ 多源同名频率索引：同源（source===端点 node）优先匹配；无同源时
// 取 max 并标 multi，调用方必须明示「多源max」不许冒充该进程自身频率。
export function buildFreqIndex(topics) {
  var map = Object.create(null);
  (topics || []).filter(Boolean).forEach(function (t) {
    var k = t.topic || t.name || '';
    var e = map[k] || (map[k] = { freq: 0, sources: [], bySource: Object.create(null), multi: false });
    var src = t.source || '';
    if (src && e.sources.indexOf(src) < 0) e.sources.push(src);
    if (src) e.bySource[src] = Math.max(num(e.bySource[src]), num(t.freq));
    e.freq = Math.max(e.freq, num(t.freq));
    e.multi = e.sources.length > 1;
  });
  return map;
}
export function freqForEndpoint(index, topic, node) {
  var e = index && index[topic || ''];
  if (!e) return { freq: 0, multi: false, sources: [], sameSource: false };
  if (node && Object.prototype.hasOwnProperty.call(e.bySource, node)) {
    return { freq: e.bySource[node], multi: false, sources: e.sources.slice(), sameSource: true };
  }
  // 无同源命中（远程 source 与进程名不对齐时同源分支不命中）：这是话题
  // 总频/max，不是该端点自身频率，调用方必须按话题总频标注（R9 C3③）
  return { freq: e.freq, multi: e.multi, sources: e.sources.slice(), sameSource: false };
}

// R8 C3⑤/C4 图表选话题多源同名聚合：计数器求和、avg 按 pub 加权、p99 取 max，
// 不许 ts[0] 只取一源冒充全话题。
export function aggregateTopicSamples(list) {
  var ts = (list || []).filter(Boolean);
  if (!ts.length) return null;
  var pub = 0, del = 0, latW = 0, latSum = 0, p99 = 0, sources = [];
  var maxLat = 0;
  ts.forEach(function (t) {
    pub += num(t.pub); del += num(t.del);
    // R9 C4③ avg 延迟按 del 加权（延迟在投递样本上测得），非累计 pub
    var w = Math.max(0, num(t.del));
    latSum += num(t.lat_us) * w; latW += w;
    maxLat = Math.max(maxLat, num(t.lat_us));
    p99 = Math.max(p99, num(t.p99_us));
    if (t.source && sources.indexOf(t.source) < 0) sources.push(t.source);
  });
  return {
    pub: pub, del: del,
    // latW=0（尚无投递）不吞真实延迟：取各源非零最大值，不取 ts[0] 的 0
    lat_us: latW > 0 ? latSum / latW : maxLat,
    p99_us: p99, multi: sources.length > 1, sources: sources,
  };
}

// 帧丢包分级（C2 报警疲劳）：按本帧丢包率分级而非有丢就整行红底；
// ageIndex 越大（越旧）强调衰减，旧行只留左色条不整行红。
export function frameTone(dDrop, dPub, ageIndex, opts) {
  var drop = num(dDrop);
  if (drop <= 0) return { level: 'none', decayed: false };
  // R9 C2② pub 计数器部分回退时分母未知：不按 max(1,0) 误判 bad，降 warn
  if (opts && opts.denominatorUnknown) {
    return { level: 'warn', decayed: num(ageIndex) >= 3, rate: null };
  }
  // R8 分母 drop/max(1,dPub)：10/1000=1% 判 bad；dPub=0 且有丢弃必然 bad
  var rate = drop / Math.max(1, num(dPub));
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
    // R8 与摘要「发布端活跃」同口径：只数发布端 freq>0，订阅端有 freq 不算
    if (mode === 'active') return (e.role === 'pub' || e.role === 'pubsub') && num(e.freq) > 0;
    if (mode === 'sub') return e.role === 'sub' || e.role === 'pubsub';
    return true;
  });
}

// 进程分组：组头摘要（端点/发布/订阅/失活数）+ 默认展开策略——
// 含失活发布端的组默认展开（问题可找），其余默认折叠，首组展开作锚点；
// 用户手动展开/折叠（overrides: node->bool）优先于默认。
export function groupEndpoints(list, overrides) {
  function stateRank(e) {
    var st = endpointState(e);
    return st === 'inactive-pub' ? 0 : st === 'active' ? 1 : st === 'sub-nofreq' ? 2 : 3;
  }
  var eps = (list || []).filter(Boolean).slice().sort(function (a, b) {
    // R9 C3① 组内失活发布端置顶：展开组首屏先见失活行，不埋在话题序里
    return String(a.node || '').localeCompare(String(b.node || '')) ||
      stateRank(a) - stateRank(b) ||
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
    // R9 C3④ g.active 与摘要/筛选同口径：只数发布端 freq>0（订阅有 freq 不算）
    if ((e.role === 'pub' || e.role === 'pubsub') && num(e.freq) > 0) g.active++;
  });
  // R8 C3⑥ 含失活发布端的组置顶（默认首屏可见失活），组内仍按进程名序
  groups.sort(function (a, b) {
    return ((b.inactive > 0) - (a.inactive > 0)) || a.node.localeCompare(b.node);
  });
  groups.forEach(function (g, i) {
    var def = i === 0 || g.inactive > 0;
    g.expanded = overrides && Object.prototype.hasOwnProperty.call(overrides, g.node)
      ? !!overrides[g.node] : def;
  });
  return groups;
}

// ── R8 纯逻辑：行键/重排、延迟单元格、帧行模型、矩阵组头/签名、图表窗口/标签 ──

// C1① 行键去 idx：纯 source|topic。旧键含全局 idx + needReorder 局部 append，
// 带不动点的置换（如 [A,B,C]->[B,A,C] 中 C 不动）会错序且 orderKey 已推进
// 永久自锁。完全同源同名的重复条目用同键内序号兜底（不随全局位置变）。
export function qosRowKey(t, dupIndex) {
  // R9 C1③ JSON 编码防分隔符碰撞：source='a|b',topic='c' 与 source='a',topic='b|c' 不同键
  return JSON.stringify([String((t && t.source) || ''),
    String((t && (t.topic || t.name)) || '?'), dupIndex || 0]);
}
// DOM 现序与目标序不一致就必须全量 append 校正（参考矩阵），不许局部挪。
export function needsFullAppend(currentKeys, desiredKeys) {
  if (!currentKeys || !desiredKeys || currentKeys.length !== desiredKeys.length) return true;
  for (var i = 0; i < desiredKeys.length; i++) {
    if (currentKeys[i] !== desiredKeys[i]) return true;
  }
  return false;
}

// C1⑤ 延迟单元格名实相符：表头 avg/p99，无 p99 时明示 p99 — 不许只剩 avg。
export function fmtLatCell(latUs, p99Us) {
  return 'avg ' + fmtLatMs(latUs) + ' / p99 ' + (num(p99Us) > 0 ? fmtLatMs(p99Us) : '—');
}

// C2③④ 帧行模型：最旧/首帧无 older 不判 modeChanged（旧实现恒真每组最旧行
// 都标模式）；重启行增量弱化为灰色「重启后累计」前置标注，不以亮绿呈现。
export function frameLineModel(f, older) {
  f = f || {};
  var rc = f.resetCounters || [];
  var fullReset = f.fullReset != null ? !!f.fullReset : (!!f.reset && !rc.length);
  var partial = !fullReset && rc.length > 0;
  var tone = frameTone(f.dDrop || 0, f.dPub || 0, 0,
    { denominatorUnknown: rc.indexOf('pub') >= 0 });
  var segs = [{ text: f.ts || '', cls: 'f-ts' }];
  if (f.silent) {
    // R9 C2③ 静默合并行：只报合并计数与时长，不逐条复读累计/延迟/零增量
    var n = Math.max(1, Math.round(num(f.silentCount) || 1));
    var sec = Math.max(0, num(f.silentSec));
    segs.push({ text: '静默 ×' + n + ' · ' + sec.toFixed(sec >= 10 ? 0 : 1) + 's（计数器未变化）', cls: 'f-silent', color: '#8b949e' });
    return { segs: segs, tone: { level: 'none', decayed: false }, modeChanged: false, silent: true };
  }
  if (fullReset) {
    segs.push({ text: '⚠ 重启后累计', cls: 'f-reset', color: '#d29922' });
    segs.push({ text: '发 ' + fmtCount(f.pub || 0), cls: 'f-delta f-weak', color: '#8b949e' });
    segs.push({ text: '收 ' + fmtCount(f.del || 0), cls: 'f-delta f-weak', color: '#8b949e' });
    segs.push({ text: '丢 ' + fmtCount(f.drop || 0), cls: 'f-delta f-weak', color: (f.drop || 0) > 0 ? '#d29922' : '#8b949e' });
  } else {
    // R9 C2② 部分回退逐计数器标注：回退者显累计灰字，其余增量照常可信
    var names = { pub: '发布', del: '投递', drop: '丢弃' };
    if (partial) {
      segs.push({ text: '⚠ 计数器回退:' + rc.map(function (k) { return names[k] || k; }).join('/'),
        cls: 'f-reset', color: '#d29922' });
    }
    function counterSeg(key, label, delta, cum, color) {
      if (rc.indexOf(key) >= 0) {
        return { text: label + ' 累计' + fmtCount(cum || 0) + '(回退)', cls: 'f-delta f-weak', color: '#d29922' };
      }
      return { text: label + ' +' + fmtCount(delta || 0), cls: 'f-delta', color: color };
    }
    segs.push(counterSeg('pub', '发', f.dPub, f.pub, '#58a6ff'));
    segs.push(counterSeg('del', '收', f.dDel, f.del, '#3fb950'));
    var dropSeg = counterSeg('drop', '丢', f.dDrop, f.drop,
      tone.level === 'bad' ? '#f85149' : tone.level === 'warn' ? '#d29922' : '#484f58');
    segs.push(dropSeg);
  }
  return { segs: segs, tone: tone, modeChanged: !!(older && older.mode !== f.mode),
    partialReset: partial, fullReset: fullReset };
}

// C3① 筛选模式组头点击：强制展开下点击无可见效果且污染 overrides，返回 null 不写。
export function matrixGroupClickOverride(filterMode, currentExpanded) {
  if (filterMode && filterMode !== 'all') return null;
  return !currentExpanded;
}
// C3③ 组头计数口径：筛选模式下标注（筛选后），不与全量摘要混读。
export function fmtGroupHeader(g, filterMode) {
  var filtered = filterMode && filterMode !== 'all';
  return (g.expanded ? '▾ ' : '▸ ') + g.node +
    ' · ' + g.endpoints.length + ' 端点' + (filtered ? '（筛选后）' : '') +
    ' · 发布 ' + g.pub + ' · 订阅 ' + g.sub +
    (g.inactive ? ' · ⚠ 失活发布 ' + g.inactive : '') +
    (filtered ? '（筛选中不可折叠）' : (g.expanded ? '' : '（已折叠，点击展开）'));
}
// C3 空态/重绘签名：端点展示字段+筛选+手动展开覆盖+新鲜度全入键。
export function matrixSignature(endpoints, filterMode, overrides, freshnessState) {
  // R9 C3④ JSON 防分隔符碰撞；freqSources/话题总频标注字段全入键，
  // 来源变化必须重绘（旧签名漏 freqSources，title 会陈旧）
  var ov = Object.keys(overrides || {}).sort().map(function (k) { return [k, overrides[k] ? 1 : 0]; });
  return JSON.stringify([String(freshnessState || ''), String(filterMode || 'all'), ov,
    (endpoints || []).filter(Boolean).map(function (e) {
      return [e.node || '', e.topic || '', e.role || '', e.type_id || '',
        num(e.freq), e.freqMulti ? 1 : 0, (e.freqSources || []).slice(),
        e.freqTopicTotal ? 1 : 0, num(e.freqPubCount), e.freqSameSource ? 1 : 0,
        e.freqFromTopic ? 1 : 0];
    })]);
}

// C4⑥ 时间窗：窗外点剔除（不钳制到左缘造假平台）；断点 gap 点保留在窗内。
export function pruneWindowPoints(points, endMs, windowSec) {
  var start = num(endMs) - num(windowSec) * 1000;
  return (points || []).filter(function (d) { return d && (d.t == null || d.t >= start); });
}
// C4⑦ 中位标签避让：贴顶（大字/裁剪标注区）改线下；与 p99 标签相撞时错开。
export function placeMedianLabel(medianY, p99Y, top, bottom, curveY) {
  var y = medianY - 3;
  if (y < top + 34) y = medianY + 12; // 大字值与裁剪标注占顶部
  if (p99Y != null && Math.abs(y - p99Y) < 12) {
    y = (y <= p99Y) ? p99Y - 12 : p99Y + 12;
    if (y < top + 34) y = p99Y + 12;
  }
  // R9 C4② 避曲线本体：标签在右缘，曲线末端 y 与标签相撞时向远离侧错开
  if (curveY != null && Math.abs(y - curveY) < 13) {
    var above = curveY - 13, below = curveY + 16;
    y = (above >= top + 34) ? above : below;
    if (p99Y != null && Math.abs(y - p99Y) < 12) {
      var alt = (y <= p99Y) ? p99Y - 12 : p99Y + 12;
      if (Math.abs(alt - curveY) >= 13 && alt >= top + 10) y = alt;
    }
  }
  return Math.max(top + 10, Math.min(bottom - 2, y));
}

// ── R9 纯逻辑 ──

// C1 QoS 可靠性标签：缺失=未知（远程话题未上报），不默认 best_effort 冒充尽力
export function qosReliability(t) {
  var rel = (t && (t.qos_reliability || t.reliability)) || '';
  if (rel === 'reliable') return { value: rel, text: '可靠', color: '#3fb950', title: 'reliable（可靠投递）' };
  if (rel === 'best_effort') return { value: rel, text: '尽力', color: '#8b949e', title: 'best_effort（尽力投递）' };
  if (rel) return { value: rel, text: '未知', color: '#d29922', title: '未识别的 QoS 值: ' + rel };
  return { value: '', text: '未知', color: '#b39b63', title: '后端未上报 QoS 可靠性（远程话题），不默认尽力' }; // 降噪琥珀：整列未知时不稀释真告警
}

// C1 延迟阈值着色：整列恒琥珀稀释告警。avg<20ms 中性、20–50 亮字、
// ≥50 琥珀、≥100 红；p99≥250 至少琥珀、≥500 红（avg 缺失时 p99 主导）。
export function latTone(latUs, p99Us) {
  var avgMs = num(latUs) / 1000, p99Ms = num(p99Us) / 1000;
  var level = 0; // 0 中性 1 亮 2 琥珀 3 红
  if (avgMs >= 100) level = 3; else if (avgMs >= 50) level = 2; else if (avgMs >= 20) level = 1;
  if (p99Ms >= 500) level = 3; else if (p99Ms >= 250) level = Math.max(level, 2);
  if (avgMs <= 0 && p99Ms > 0) {
    if (p99Ms >= 100) level = Math.max(level, 2);
    else if (p99Ms >= 50) level = Math.max(level, 1);
  }
  return { level: ['neutral', 'bright', 'warn', 'bad'][level],
    color: ['#8b949e', '#c9d1d9', '#d29922', '#f85149'][level] };
}

// C2② Δ 异常大（暂停后追赶）：增量是整段时长的累计，必须明示不冒充一帧
export function frameIntervalNote(intervalSec) {
  var sec = num(intervalSec);
  if (!(sec > 5)) return '';
  return 'Δ' + sec.toFixed(sec >= 100 ? 0 : 1) + 's 长间隔追赶'; // 短文案防帧行右缘裁切
}

// C2① 稀疏帧占位说明：行数少时解释为何下方空，不留空黑
export function frameSparseNote(rowCount) {
  var n = Math.round(num(rowCount));
  if (n <= 0 || n > 4) return '';
  return '仅 ' + n + ' 帧采样 · 计数器推进后新帧在顶部追加，静默心跳合并计数（静默 ×N）';
}

// C2③ 连续静默帧合并（重建路径）：输入新→旧，连续 silent 折成一行
export function collapseSilentFrames(framesNewFirst) {
  var out = [];
  (framesNewFirst || []).forEach(function (f) {
    if (!f) return;
    var last = out[out.length - 1];
    if (f.silent && last && last.silent) {
      // last 是该静默段最新帧（计数/时长以它为准），旧静默帧不再单独成行
      return;
    }
    out.push(f);
  });
  return out;
}

// C3③ 频率标签：话题总频/多源 max 如实标注，不冒充单端点自身频率
export function freqLabel(e) {
  e = e || {};
  var st = endpointState(e);
  if (st === 'sub-nofreq') return { text: '订阅·无频率', title: '' };
  if (st === 'inactive-pub') return { text: '失活 0 Hz', title: '' };
  var base = fmtHz(e.freq) + ' Hz';
  if (e.freqTopicTotal) {
    return { text: '话题总频 ' + base + (e.freqMulti ? '（多源max）' : ''),
      title: '该话题有 ' + Math.max(2, Math.round(num(e.freqPubCount))) +
        ' 个发布端，频率为话题总频（metrics.topics），非单端点频率' +
        (e.freqSources && e.freqSources.length ? '；来源 ' + e.freqSources.join('/') : '') };
  }
  if (e.freqFromTopic && !e.freqSameSource) {
    return { text: '话题总频 ' + base + (e.freqMulti ? '（多源max）' : ''),
      title: '频率来自 metrics.topics 话题总频（来源 ' +
        ((e.freqSources || []).join('/') || '未知') + ' 与本进程不对齐），非该端点自身频率' };
  }
  if (e.freqMulti) {
    return { text: base + '（多源max）',
      title: '多源同名话题，频率取 max（来源 ' + (e.freqSources || []).join('/') + '），非该进程自身频率' };
  }
  return { text: base, title: '' };
}

// C3① 筛选模式展开/折叠全部禁用（不写 overrides 污染默认态）
export function matrixExpandAllAllowed(filterMode) {
  return !filterMode || filterMode === 'all';
}

// C4① 图表话题选择解析：以 chartTopic 为准；话题消失（且已有话题表）
// 明示回落全部，话题表为空（暂无数据）不回落、保留选择等数据回来
export function resolveChartTopic(chartTopic, topics) {
  var list = (topics || []).filter(Boolean);
  if (!chartTopic) return { topic: '', missing: false, fallback: false };
  if (!list.length) return { topic: chartTopic, missing: false, fallback: false, pending: true };
  if (list.indexOf(chartTopic) >= 0) return { topic: chartTopic, missing: false, fallback: false };
  return { topic: '', missing: true, fallback: true, gone: chartTopic };
}

// C4② 切时间窗保留历史：以最后采样为窗右端 prune（stale 时不按墙钟
// 把最后已知曲线整段剪掉）；扩窗保留已有全部点（已剪掉的不编造回来）
export function pruneHistoryForWindow(points, windowSec) {
  var pts = (points || []).filter(Boolean);
  if (!pts.length) return pts.slice();
  var end = pts[pts.length - 1].t;
  if (!end) return pts.slice();
  return pruneWindowPoints(pts, end, windowSec);
}

// C4① tooltip 年龄口径与时间窗统一：stale/断连以最后采样为基准，
// 不报超出窗口的墙钟年龄；live 报距现在
export function tooltipAgeLabel(pointT, endT, nowMs, frozen) {
  if (!pointT) return '';
  if (frozen) {
    var rel = Math.max(0, Math.round((num(endT) - num(pointT)) / 1000));
    return rel === 0 ? '最后采样点' : '最后采样前 ' + rel + 's';
  }
  var ago = Math.max(0, Math.round((num(nowMs) - num(pointT)) / 1000));
  return ago + 's 前';
}
