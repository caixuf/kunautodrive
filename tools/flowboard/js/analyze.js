// analyze.js — F2 分析页纯逻辑层（无 DOM，时钟/数据注入，可单测）
// F2-C1 话题 QoS / F2-C2 帧监控 / F2-C3 进程话题矩阵 / F2-C4 实时图表
// 渲染在 app.js / charts.js，只消费这里的判读与格式化结果。
// 合并波 token 对齐：语义色走 shell 单源 UI（值与原裸色同值）。
import { UI, tokenRgba } from './vis/theme/tokens.js';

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
  // R10 C4 延迟轴/标签不误导取整：112.5 不许显 113（刻度与真实值对不上）
  return n % 1 ? n.toFixed(1) : String(n);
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
    // R10 C1 deadline/drop 按率排序（累计计数大话题不恒压小话题高超时率）
    var dla = num(a.pub) > 0 ? num(a.deadline_violations) / num(a.pub) : 0;
    var dlb = num(b.pub) > 0 ? num(b.deadline_violations) / num(b.pub) : 0;
    if (dla !== dlb) return dlb - dla;
    var dra = num(a.pub) > 0 ? num(a.drop) / num(a.pub) : 0;
    var drb = num(b.pub) > 0 ? num(b.drop) / num(b.pub) : 0;
    if (dra !== drb) return drb - dra;
    if (num(b.freq) !== num(a.freq)) return num(b.freq) - num(a.freq);
    // R10 C1 全序 tiebreak 补 pub/drop/deadline 计数：同名同源不同计数
    // 也有确定序，输入翻转输出不变（不依赖 sort 稳定性兜底）
    if (num(b.pub) !== num(a.pub)) return num(b.pub) - num(a.pub);
    if (num(b.drop) !== num(a.drop)) return num(b.drop) - num(a.drop);
    if (num(b.deadline_violations) !== num(a.deadline_violations)) {
      return num(b.deadline_violations) - num(a.deadline_violations);
    }
    if (num(b.del) !== num(a.del)) return num(b.del) - num(a.del);
    // R11 C1 tiebreak 补 lat/p99/subs：计数全同仍按延迟/订阅数定序，
    // 不留给 sort 稳定性（输入翻转输出不变）。subs 缺失按 -1（未知排后）。
    if (num(b.lat_us) !== num(a.lat_us)) return num(b.lat_us) - num(a.lat_us);
    if (num(b.p99_us) !== num(a.p99_us)) return num(b.p99_us) - num(a.p99_us);
    var subA = a.subs == null ? -1 : num(a.subs), subB = b.subs == null ? -1 : num(b.subs);
    if (subB !== subA) return subB - subA;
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
  var s = { count: 0, nodes: 0, topics: 0, pub: 0, sub: 0, pubsub: 0, unknown: 0, active: 0, inactive: 0, unknownActive: 0, maxFreq: 0 };
  (list || []).forEach(function (e) {
    s.count++;
    if (e.node) nodes[e.node] = true;
    if (e.topic) topics[e.topic] = true;
    var role = e.role || 'unknown';
    if (role === 'pub') s.pub++;
    else if (role === 'sub') s.sub++;
    else if (role === 'pubsub') s.pubsub++;
    else s.unknown++;
    // R10 C3 硬伤：话题总频回填（非同源）不得计 active——多发布端里
    // 死端点借活端点的总频冒充活跃。active 只数自身频率>0；
    // 总频回填单列 unknownActive，freq=0 单列 inactive，三者求和=发布端数。
    var st = endpointState(e);
    if (st === 'active' && (role === 'pub' || role === 'pubsub')) s.active++;
    else if (st === 'unknown-pub') s.unknownActive++;
    else if (st === 'inactive-pub') s.inactive++;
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
  var changed = reset || num(cur.pub) !== num(prev.pub) || num(cur.del) !== num(prev.del) ||
    num(cur.drop) !== num(prev.drop) || cur.mode !== prev.mode; // lat 抖动不构成新帧；计数器字符串/数字同值不误判变化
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
  // R10 C2 字符串计数器先 num() 钳制：旧 d('100','90') 字符串比较
  // '90'>='100' 为真，算出 -10 负增量。逐计数器回退报 0，不编造增量。
  function d(a, b) { var x = num(a), y = num(b); return y >= x ? y - x : 0; }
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
    // R12 C4 硬伤第二道防线：旧实现样本<8 时 maxV 含 peak*1.1 不裁，
    // 单个重启跳变假速率（128,298，中位 769）独占 200k 量程、常态曲线
    // 贴地、▲裁剪标注永不触发。R12 只去一峰，R13 双席探针实证仍漏：
    // n=2 双峰 [769,128298]、n=5 双峰 [700×3,128298×2]、n=12
    // [700×9,128298×3] 的 p90/去峰后 p90 仍取到峰值，量程撑爆且
    // clipped=0 标注不可达。R13 小样本量程基准分位随样本量收紧：
    // n<10 取 p60、n<60 取 p75、满窗 n>=60 取 p90（R7/R8 既有口径）——少数派高位（双峰的峰群）
    // 不许定量程，须裁剪+▲标注；多数派持续高位基准本身即高位，
    // 量程跟随不误裁（半窗高位 n=60 走 p90 同理）。中位改下中位
    // （偶数样本取靠下者），n=2 时中位不再等于峰值本身。
    // 跳变帧本身由 counterRateSample 作 gap 不入图（第一道），
    // 此处保证漏网尖峰也被裁剪+标注（第二道）。
    var q = vals.length < 10 ? 0.6 : vals.length < 60 ? 0.75 : 0.9;
    p90 = vals[Math.floor((vals.length - 1) * q)];
    var median = vals[Math.floor((vals.length - 1) / 2)];
    // 基准分位为主；中位兜底。无 1 地板：ms 延迟常态 <1
    maxV = Math.max(p90 * 1.25, median * 2);
    if (!(maxV > 0)) {
      // 基准/中位全零（零流量期占多数）：以非零值下中位定量程，
      // 零星真实流量不被 1 地板压贴地；双峰 [0,0,700,128298] 非零
      // 下中位=700 量程裁剪峰值（旧上中位=峰值本身，量程含峰不裁）。
      // 只有一个非零值时无常态基线可言，量程含它（不冒充尖峰裁剪；
      // 速率侧首个非零已由 counterRateSample pending 确认把关）。
      var nz = vals.filter(function (v) { return v > 0; });
      maxV = nz[Math.floor((nz.length - 1) / 2)] * 1.25;
    }
  }
  var rawP99 = (p99s || []).map(function (v) { return v == null ? null : num(v); });
  var p99vals = rawP99.filter(function (v) { return v != null && v > 0; }).sort(function (a, b) { return a - b; });
  var p99peak = p99vals.length ? p99vals[p99vals.length - 1] : 0;
  if (p99vals.length) {
    var p99med = p99vals[Math.floor((p99vals.length - 1) / 2)]; // R13 下中位，双峰 p99 不抬量程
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
  // R10 C4 轴刻度不误导取整：112.5 显 112.5 非 113，0.075 显 0.075 非 0.08；
  // 整数刻度仍显整数，不添无意义小数尾巴。
  if (Number.isInteger(n)) return String(n);
  if (n >= 10) return n.toFixed(1);
  if (n >= 1) return String(parseFloat(n.toFixed(2)));
  return String(parseFloat(n.toFixed(3)));
}

// 速率采样：计数器回退（重启）按新计数器计，不产生负速率。
// R10 C4 首点/重启首帧速率未知返回 null（gap/不画），不报假 0：
// prev 未知（-1）或计数器回退时增量无定义，画 0 是编造的假零点。
export function counterRateOrNull(prev, cur, elapsedSec) {
  if (prev == null || num(prev) < 0) return null;
  if (num(cur) < num(prev)) return null;
  // R12 C4 elapsed<=0/非有限：区间无定义，速率未知返回 null；
  // 旧实现 ||1 把增量按 1s 编造成速率，大字裸显假值。
  if (!(num(elapsedSec) > 0)) return null;
  return counterRate(prev, cur, elapsedSec);
}
export function counterRate(prev, cur, elapsedSec) {
  // R11 C4 内部 num() 钳制：字符串计数器 '90'<'100' 字典序为假，
  // 旧实现算出负速率；与 frameDelta 同口径先转数值再比较/相减。
  if (prev == null || num(prev) < 0) return 0;
  if (!(num(elapsedSec) > 0)) return 0; // R12 elapsed=0 不编造速率
  if (num(cur) < num(prev)) return 0; // 重启首帧不编造速率
  return (num(cur) - num(prev)) / num(elapsedSec);
}

// R12 C4 硬伤机制修 + R13 两席探针续修：计数器跳变帧速率作
// gap/null 不入图。口径与帧监控重启语义对齐：
// - 计数器回退（cur<prev）= 重启，帧侧标「⚠ 重启后累计」，图侧 gap；
// - 计数器跳变（cur 暴增）= 累计不连续：重启后后端把整段累计重新
//   上报/合并，单区间增量不是该区间真实流量（实测中位 769 msg/s
//   时单帧增量 128,298），图侧同样 gap + 标注，大字显最后真实值。
// 跳变判据（正常高流量不误杀靠 pending 持续确认）：
// (a) 相对历史：历史非零速率中位 baseline>0 且本帧速率
//     > 8×baseline（常态波动/爬坡 2–3 倍不触发；持续高流量历史
//     中位本身高，不触发）。R13 baseline 改取非零历史中位：旧口径
//     含零中位在零流量占多数时 baseline=0，判据整体失效、跳变假
//     速率裸显大字；非零中位使零流量后跳变仍有基线可判，间歇
//     流量（零与常态交替）常态帧也不误判。
// (b) 计数器连续性互证：单区间增量 > prev 累计本身（计数器在
//     一个采样区间内翻倍以上，prev 只是重启后小累计、cur 已是整段
//     累计）且速率 > 4×baseline。连续性单独不判跳变——开机初期
//     累计小、增量>prev 是常态，须与速率异常互证才算不连续。
// (c) R13 baseline=0（无历史/全零历史）：无基线可判真假，首个
//     非零速率一律走 pending 确认损一帧——下一帧同量级持续才接受
//     并成为基线，一次性累计跳变则 gap 保留、假速率永不裸显。
//     连续性已破（增量>prev 累计）标 jump（跳变计数）；连续性未破
//     只是无基线待确认，标 unconfirmed 不计跳变、不误报重启。
// 误杀保护与 regime 保持（R13 修交替 gap）：跳变帧记 pending，
// 下一帧同量级（0.25–4 倍）= 持续新流量 regime 坐实并接受；
// 坐实后 pending 不清零、转为 regime 基线，持续高位/×3 爬坡每帧
// 都与基线同量级直接接受，只损首帧、跳变计数不累积。
// R14 跨帧记忆（工程席唯一必须改）：R13 只有一个 pending 槽且
// 零帧/常态帧接受即清 pending/regime，确认只认紧邻下一帧——
// 间歇/交替流量永不确认、真实数据永久抑制（探针：零基线
// 700/0 交替 700 永不接受；20000/200000 交替全 gap；9000/5000
// 交替反复 gap 误报跳变，regime 后单帧 dip 即清态）。R14 状态
// 改为量级带记忆 memory=[{rate, age, confirmed}]（交替多量级
// 各占一带不互相覆盖；R15 带上限 4→8，见下）：
// - 可疑帧与未确认带同量级重复出现即确认接受，与已确认带同
//   量级直接接受；无匹配带则 gap 并新增未确认带（只损首现帧）。
// - 零帧/常态帧照常接受但不清记忆，只让各带 age+1；常态帧与
//   已确认带同量级（dip 未跌出量级带）刷新该带 age 不改带速率
//   （R15：dip 刷新只对已确认带，未确认带不许被常态 dip 刷
//   age 续命——候选 12000 后每 7 帧一个 6000 常态帧即可让未
//   确认带永不过期，70 帧后 12000 再现借旧候选直接接受，过期
//   窗被绕过。未确认带只认自身同量级可疑帧重复，余者按窗
//   过期）。regime 单帧 dip 因此迟滞不清，dip 后回升直接
//   接受（9000/5000 迟滞不回退）；持续常态使带 age 超过记忆
//   窗（8 帧）自动过期清除，其后再跳变须重新确认——迟滞有
//   界，不永久豁免。
// - 防假速率借记忆确认：(1) 过期窗 8 帧，一次性累计跳变后
//   隔 >8 帧再现同量级跳变仍 gap 重新确认，旧 pending 不能
//   隔久替新跳变背书；(2) 跨帧（age>=2，即非紧邻重复）确认
//   量级带宽收紧为 0.5–2 倍（紧邻帧保持 0.25–4 倍兼容爬坡），
//   记忆确认要求重复速率真同量级。窗内同量级重复出现意味着
//   计数器在多个区间重复产生同量级增量，与持续/间歇真实流量
//   不可区分，按真实流量接受；一次性跳变（只出现一次）永远
//   gap 不入图，量程第二道防线（chartScale 裁剪+▲标注）不变。
// - regime 阶梯下行（R15 修无界绕过）：R14「低于已确认带即
//   接受并铸已确认带」无比率下限——已确认 200000 后 6200–
//   40000 任一新量级首现即接受铸确认带，pending 确认被整体
//   绕过（下行新量级同样可能是重启累计不连续的假速率）。
//   真下行由 matchBand 同量级带宽覆盖（紧邻 0.25–4 倍、跨帧
//   0.5–2 倍，如 40000→10000、200000→50000 直接接受不回退）；
//   跌出带宽的新低量级与上行新量级同口径：首现 gap 记未确认
//   带，窗内同量级重复才确认铸带，高位已确认带保留待过期/
//   交替回升，两带并存不互相清态。只损新量级首现一帧。
// - 带上限 8（R15 修 5 量级交替永久抑制）：R14 封顶 4 带时
//   5 个量级交替每新量级挤占淘汰最老候选，任一量级重复出现
//   前其带已被挤掉，永不确认全 gap。上限 8 与记忆窗 8 帧
//   对齐（周期 >8 帧的交替带先过期，上限再高也确认不了）；
//   超限仍淘汰最老带（未确认优先）。
// 状态入参兼容旧数值 pending（视为未确认带）与旧对象
// {pending, regime}（合成单带）；返回 pendingJumpRate 兼容旧
// 调用方（常态接受为 0），jumpState={pending, regime, memory}
// 为完整状态，charts 须原样回传。调用方须推进 prev 计数器到
// cur（跳变帧后增量恢复正常）。
var JUMP_MEMORY_WINDOW = 8; // 帧：带未再现超过此帧数过期
var JUMP_MEMORY_MAX_BANDS = 8; // R15：与记忆窗对齐，5 量级交替不互挤
function normalizeJumpState(jumpState) {
  var bands = [];
  if (jumpState && typeof jumpState === 'object' && Array.isArray(jumpState.memory)) {
    bands = jumpState.memory.filter(function (b) { return b && num(b.rate) > 0; })
      .map(function (b) { return { rate: num(b.rate), age: Math.max(0, num(b.age)), confirmed: !!b.confirmed }; })
      .slice(-JUMP_MEMORY_MAX_BANDS);
  } else if (jumpState && typeof jumpState === 'object' && num(jumpState.pending) > 0) {
    bands = [{ rate: num(jumpState.pending), age: 0, confirmed: !!jumpState.regime }];
  } else if (num(jumpState) > 0) {
    bands = [{ rate: num(jumpState), age: 0, confirmed: false }];
  }
  return bands;
}
function packJumpState(bands) {
  var latest = null;
  bands.forEach(function (b) { if (!latest || b.age <= latest.age) latest = b; });
  return {
    pending: latest ? latest.rate : 0,
    regime: bands.some(function (b) { return b.confirmed; }),
    memory: bands,
  };
}
export function counterRateSample(prev, cur, elapsedSec, historyRates, jumpState) {
  var cleared = { pending: 0, regime: false, memory: [] };
  var none = { rate: null, jump: false, unconfirmed: false, pendingJumpRate: 0, jumpState: cleared, rawRate: null, baseline: 0 };
  if (prev == null || num(prev) < 0) return none; // 首点/未知基线
  if (num(cur) < num(prev)) return none; // 回退=重启，gap 且清记忆（新计数器 regime，帧侧同口径）
  var bands = normalizeJumpState(jumpState);
  if (!(num(elapsedSec) > 0)) {
    // elapsed=0 不编造速率；无时间推进，记忆不老化不清（重复调用不丢 pending）
    var kept = packJumpState(bands);
    return { rate: null, jump: false, unconfirmed: false, pendingJumpRate: kept.pending, jumpState: kept, rawRate: null, baseline: 0 };
  }
  var delta = num(cur) - num(prev);
  var rawRate = delta / num(elapsedSec);
  var hist = (historyRates || []).filter(function (v) { return v != null && Number.isFinite(Number(v)) && Number(v) >= 0; })
    .map(Number).slice(-20);
  var nzHist = hist.filter(function (v) { return v > 0; }).sort(function (a, b) { return a - b; });
  var baseline = nzHist.length ? nzHist[Math.floor(nzHist.length / 2)] : 0;
  // 本帧推进：各带先老化一帧，超窗过期清除（age<=窗内仍可确认/迟滞）
  bands.forEach(function (b) { b.age += 1; });
  bands = bands.filter(function (b) { return b.age <= JUMP_MEMORY_WINDOW; });
  var continuityBroken = num(prev) > 0 && delta > num(prev) && num(elapsedSec) <= 2;
  var overHistory = baseline > 0 && rawRate > baseline * 8;
  var breaksContinuity = baseline > 0 && rawRate > baseline * 4 && continuityBroken;
  var noBaseline = baseline === 0 && rawRate > 0;
  // 同量级匹配：紧邻重复（age<=1）0.25–4 倍，跨帧记忆确认收紧 0.5–2 倍；
  // 多带命中取比率最接近者（交替双量级各归其带）
  function matchBand(rate, confirmedOnly) {
    var best = null, bestDist = Infinity;
    bands.forEach(function (b) {
      if (confirmedOnly && !b.confirmed) return;
      var lo = b.age <= 1 ? 0.25 : 0.5, hi = b.age <= 1 ? 4 : 2;
      if (rate >= b.rate * lo && rate <= b.rate * hi) {
        var dist = Math.abs(Math.log(rate / b.rate));
        if (dist < bestDist) { bestDist = dist; best = b; }
      }
    });
    return best;
  }
  if (!overHistory && !breaksContinuity && !noBaseline) {
    // 常态帧（含零帧/dip/历史中位追上）：接受但不清记忆——同量级
    // dip 只刷新已确认带迟滞（R15：未确认带不被常态 dip 刷 age
    // 续命，只认自身重复、按窗过期），远低于各带的常态只让带
    // 老化待过期。confirmedOnly 过滤后取最近已确认带，未确认带
    // 更接近也不挡已确认带刷新。
    var dipBand = rawRate > 0 ? matchBand(rawRate, true) : null;
    if (dipBand) dipBand.age = 0;
    return { rate: rawRate, jump: false, unconfirmed: false, pendingJumpRate: 0, jumpState: packJumpState(bands), rawRate: rawRate, baseline: baseline };
  }
  var band = matchBand(rawRate);
  if (band) {
    // 同量级重复出现：未确认带坐实 / 已确认带保持，接受并更新带速率
    var wasConfirmed = band.confirmed;
    band.rate = rawRate; band.age = 0; band.confirmed = true;
    return { rate: rawRate, jump: false, unconfirmed: false, pendingJumpRate: rawRate, jumpState: packJumpState(bands), rawRate: rawRate, baseline: baseline, regimeAccepted: !wasConfirmed, regimeActive: true };
  }
  // 首现可疑量级（含跌出已确认带带宽的阶梯下行新量级，R15 不再
  // 无界接受铸确认带）：gap 不入图，记未确认带等窗内同量级重复
  // 确认（不覆盖既有带；真下行已由上方 matchBand 接受）
  var jump = !noBaseline || continuityBroken;
  bands.push({ rate: rawRate, age: 0, confirmed: false });
  if (bands.length > JUMP_MEMORY_MAX_BANDS) {
    // 淘汰最老带（未确认优先），新带不淘汰自己
    var evict = null;
    bands.forEach(function (b) {
      if (b.age === 0) return;
      if (!evict || (!b.confirmed && evict.confirmed) || (b.confirmed === evict.confirmed && b.age > evict.age)) evict = b;
    });
    if (evict) bands.splice(bands.indexOf(evict), 1);
  }
  return { rate: null, jump: jump, unconfirmed: !jump, pendingJumpRate: rawRate, jumpState: packJumpState(bands), rawRate: rawRate, baseline: baseline };
}
// 图表跳变标注文案（charts 绘制与单测共用一处）：窗口内跳变帧计数 +
// 最新点是否跳变/待确认（大字须显最后真实值并标注，不裸显假速率）。
// unconfirmed（无基线首帧待确认）不计跳变数，避免开机误报重启。
export function chartJumpNote(points) {
  var pts = (points || []).filter(Boolean);
  var n = pts.filter(function (d) { return d.jump; }).length;
  var last = pts.length ? pts[pts.length - 1] : null;
  return {
    count: n,
    latestJump: !!(last && last.jump),
    latestUnconfirmed: !!(last && last.unconfirmed),
    text: n ? '⚠ ' + n + ' 帧计数器跳变已忽略（重启累计不连续）' : '',
  };
}
// 年龄格式：<60s 报秒，>=60s 报分/时（R14 顺手：140s 不再裸报
// 「140s前」，与徽标「2 分 20 秒」同口径可读）。
export function fmtAgeSec(sec) {
  var s = Math.max(0, Math.round(num(sec)));
  if (s < 60) return s + 's';
  if (s < 3600) { var m = Math.floor(s / 60), rs = s % 60; return rs ? m + '分' + rs + '秒' : m + '分'; }
  var h = Math.floor(s / 3600), rm = Math.floor((s % 3600) / 60);
  return rm ? h + '时' + rm + '分' : h + '时';
}
// R13 C4 大字年龄：最新真实点距右端 >3s 时大字必须标年龄，
// 否则旧值冒充当前值（R12 900 图真实点已滑到左缘、大字 747 无
// 年龄即此病）。R14 stale 年龄改墙钟口径：右端 live/stale 一律
// 取墙钟现在与最后采样较晚者——旧口径 stale 冻结取最后采样，
// 数据陈旧 2 分钟大字仍无年龄、tooltip 报「最后采样前 1s」，
// 年龄被冻结冒充新鲜；窗口映射仍以最后采样为右端（曲线不剪），
// 只有年龄标注报真实墙钟年龄。≤3s 不标，避免常态闪烁噪声。
export function chartLatestAgeLabel(points, endT, nowMs, frozen) {
  var real = (points || []).filter(function (d) { return d && !d.gap && d.v != null && d.t; });
  if (!real.length) return { ageSec: 0, text: '' };
  var lastReal = real[real.length - 1];
  var right = Math.max(num(endT), num(nowMs));
  var ageSec = (right - num(lastReal.t)) / 1000;
  if (!(ageSec > 3)) return { ageSec: Math.max(0, ageSec), text: '' };
  return { ageSec: ageSec, text: '最后真实值·' + fmtAgeSec(ageSec) + '前' };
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
    // R9 C4③/R10 钉死语义：avg 延迟是投递样本上的均值，权重只能是
    // del（样本数），不是 pub——pub 含无订阅/未投递消息，不产生延迟样本，
    // 按 pub 加权会把无样本源的 lat 拉进均值。p99 是分位数不可加权合成，
    // 取各源 max（保守上界）而非平均。del 全零时无样本，lat 取非零 max
    // 明示存在过的延迟，不编造加权均值。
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

// R10 C3 硬伤修 + R11 同节点多发布端：频率口径区分自身/总频回填。
// freqTopicTotal 语义（R11 对齐）：回填值是聚合总频、无法归属到本端点
// 单个发布端时为 true，含两种情形——(a) 非同源回填（source 与进程名
// 不对齐，metrics.topics 话题总频）；(b) 同源回填但同节点同话题有
// 多个发布端（source 只标识到进程，死/活端点共用同一总频，无法区分
// 谁在发）。两种都不能证明本端点活跃：状态 unknown-pub（活跃未知），
// 不计 active、不从失活筛选消失（筛选含 unknown 防漏检死端点）。
// 只有端点自带 freq、或同源回填且同节点同话题仅一个发布端，才是
// 自身频率。freqTopicTotal 由 annotateEndpointFreq 统一置位，
// isTopicTotalBackfill 以字段组合复核（手工构造对象亦同判）。
export function isTopicTotalBackfill(e) {
  if (!e || !e.freqFromTopic || num(e.freq) <= 0) return false;
  return !e.freqSameSource || num(e.freqNodePubCount) > 1 || !!e.freqTopicTotal;
}
export function freqIsOwn(e) {
  return num(e && e.freq) > 0 && !isTopicTotalBackfill(e);
}
// R11 C3 端点频率回填统一入口（app 与单测共用，不再各抄一份逻辑）：
// 输入原始端点 + buildFreqIndex 结果，返回带口径标注的副本（不污染
// 原对象）。freqPubCount=该话题发布端总数，freqNodePubCount=同节点
// 同话题发布端数（同源回填能否归属到单个端点的判据）。
export function annotateEndpointFreq(endpoints, freqIndex) {
  var eps = (endpoints || []).filter(Boolean);
  var pubByTopic = Object.create(null), pubByNodeTopic = Object.create(null);
  eps.forEach(function (e) {
    if (e.role === 'pub' || e.role === 'pubsub') {
      var tk = e.topic || '';
      pubByTopic[tk] = (pubByTopic[tk] || 0) + 1;
      var nk = JSON.stringify([e.node || '', tk]);
      pubByNodeTopic[nk] = (pubByNodeTopic[nk] || 0) + 1;
    }
  });
  return eps.map(function (e) {
    var copy = Object.assign({}, e);
    // R12 C3 幂等：输入可以是 raw 端点，也可以是已标注副本。已标注
    // 副本的 freq 是上轮回填值（freqFromTopic），先清掉再重新回填，
    // 否则二轮标注把回填总频当自身频率、unknown-pub 冒充 active。
    if (copy.freqFromTopic) {
      copy.freq = 0; copy.freqMulti = false; copy.freqSources = [];
    }
    copy.freqPubCount = pubByTopic[copy.topic || ''] || 0;
    copy.freqNodePubCount = pubByNodeTopic[JSON.stringify([copy.node || '', copy.topic || ''])] || 0;
    copy.freqFromTopic = false; copy.freqSameSource = false; copy.freqTopicTotal = false;
    if (!Number(copy.freq) && (copy.role === 'pub' || copy.role === 'pubsub')) {
      var fr = freqForEndpoint(freqIndex, copy.topic || '', copy.node || '');
      copy.freq = fr.freq;
      copy.freqMulti = fr.multi;
      copy.freqSources = fr.sources;
      copy.freqFromTopic = true;
      copy.freqSameSource = fr.sameSource;
      // R11：非同源、或同源但同节点多发布端共用总频，均标 freqTopicTotal
      copy.freqTopicTotal = num(fr.freq) > 0 && (!fr.sameSource || copy.freqNodePubCount > 1);
    }
    return copy;
  });
}
// 端点状态：发布端自身频率>0=活跃；总频回填>0=活跃未知；频率=0=失活
// （总频为 0 时所有发布端确失活）；订阅端无频率是常态标 sub-nofreq。
export function endpointState(e) {
  var role = (e && e.role) || 'unknown';
  var freq = num(e && e.freq);
  if (role === 'pub' || role === 'pubsub') {
    if (freqIsOwn(e)) return 'active';
    if (isTopicTotalBackfill(e)) return 'unknown-pub';
    return 'inactive-pub';
  }
  if (role === 'sub' && freq <= 0) return 'sub-nofreq';
  if (freq > 0) return 'active';
  return 'unknown';
}
// 状态中文标签（矩阵状态列/图例共用一处，不多处拼文案）
export function endpointStateLabel(e) {
  var st = endpointState(e);
  if (st === 'active') return { state: st, text: '自身活跃', color: UI.success };
  // R11 C3 四重同义复读收一处：状态列只报状态「活跃未知」，† 含义
  // 只在工具栏图例解释一处（表头/摘要/筛选不再复读总频推断）。
  if (st === 'unknown-pub') return { state: st, text: '活跃未知', color: UI.warn };
  if (st === 'inactive-pub') return { state: st, text: '失活发布端', color: UI.danger };
  if (st === 'sub-nofreq') return { state: st, text: '订阅·无频率', color: UI.textDim };
  return { state: st, text: '未知角色', color: UI.textDim };
}

export function filterEndpoints(list, mode) {
  var eps = (list || []).filter(Boolean);
  if (!mode || mode === 'all') return eps.slice();
  return eps.filter(function (e) {
    var st = endpointState(e);
    // R10 失活筛选含活跃未知：总频回填的死端点不许从失活筛选消失漏检
    if (mode === 'inactive') return st === 'inactive-pub' || st === 'unknown-pub';
    if (mode === 'unknown') return st === 'unknown-pub';
    // R10 与摘要同口径：活跃只数自身频率>0 的发布端，总频回填不算
    if (mode === 'active') return st === 'active' && (e.role === 'pub' || e.role === 'pubsub');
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
    // 组内序：失活 > 活跃未知（可能已死）> 自身活跃 > 订阅 > 未知
    return st === 'inactive-pub' ? 0 : st === 'unknown-pub' ? 1 :
      st === 'active' ? 2 : st === 'sub-nofreq' ? 3 : 4;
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
      g = byNode[node] = { node: node, endpoints: [], pub: 0, sub: 0, inactive: 0, active: 0, unknownActive: 0 };
      groups.push(g);
    }
    g.endpoints.push(e);
    if (e.role === 'pub' || e.role === 'pubsub') g.pub++;
    if (e.role === 'sub' || e.role === 'pubsub') g.sub++;
    var st = endpointState(e);
    if (st === 'inactive-pub') g.inactive++;
    else if (st === 'unknown-pub') g.unknownActive++;
    // R10 g.active 与摘要/筛选同口径：只数自身频率>0 的发布端，
    // 总频回填计 unknownActive 单列（active+unknown+inactive=发布端数）
    else if (st === 'active' && (e.role === 'pub' || e.role === 'pubsub')) g.active++;
  });
  // R8 C3⑥ 含失活组置顶；R10 其次含活跃未知组（可能已死），再按进程名
  groups.sort(function (a, b) {
    return ((b.inactive > 0) - (a.inactive > 0)) ||
      ((b.unknownActive > 0) - (a.unknownActive > 0)) ||
      a.node.localeCompare(b.node);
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
    segs.push({ text: '静默 ×' + n + ' · ' + sec.toFixed(sec >= 10 ? 0 : 1) + 's（计数器未变化）', cls: 'f-silent', color: UI.textDim });
    return { segs: segs, tone: { level: 'none', decayed: false }, modeChanged: false, silent: true };
  }
  if (fullReset) {
    // R10 C2 同值重复重启合并/标注：连续同值合并 repeatCount（×N），
    // 非连续同值标 restartSameCount（同值×N），不逐行复读同一组累计值
    var repN = Math.max(1, Math.round(num(f.repeatCount) || 1));
    var sameN = Math.max(1, Math.round(num(f.restartSameCount) || 1));
    var resetText = '⚠ 重启后累计' +
      (repN > 1 ? ' ×' + repN + '（同值合并）' : sameN > 1 ? '（同值×' + sameN + '）' : '');
    segs.push({ text: resetText, cls: 'f-reset', color: UI.warn });
    segs.push({ text: '发 ' + fmtCount(f.pub || 0), cls: 'f-delta f-weak', color: UI.textDim });
    segs.push({ text: '收 ' + fmtCount(f.del || 0), cls: 'f-delta f-weak', color: UI.textDim });
    segs.push({ text: '丢 ' + fmtCount(f.drop || 0), cls: 'f-delta f-weak', color: (f.drop || 0) > 0 ? UI.warn : UI.textDim });
  } else {
    // R9 C2② 部分回退逐计数器标注：回退者显累计灰字，其余增量照常可信
    var names = { pub: '发布', del: '投递', drop: '丢弃' };
    if (partial) {
      segs.push({ text: '⚠ 计数器回退:' + rc.map(function (k) { return names[k] || k; }).join('/'),
        cls: 'f-reset', color: UI.warn });
    }
    function counterSeg(key, label, delta, cum, color) {
      if (rc.indexOf(key) >= 0) {
        return { text: label + ' 累计' + fmtCount(cum || 0) + '(回退)', cls: 'f-delta f-weak', color: UI.warn };
      }
      return { text: label + ' +' + fmtCount(delta || 0), cls: 'f-delta', color: color };
    }
    segs.push(counterSeg('pub', '发', f.dPub, f.pub, UI.accent));
    segs.push(counterSeg('del', '收', f.dDel, f.del, UI.success));
    var dropSeg = counterSeg('drop', '丢', f.dDrop, f.drop,
      tone.level === 'bad' ? UI.danger : tone.level === 'warn' ? UI.warn : UI.textFaint);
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
export function fmtGroupHeader(g, filterMode, totals) {
  var filtered = filterMode && filterMode !== 'all';
  // R10 组头进度：筛选时显 已见/总数 端点；失活显 失活/发布端总数，
  // 不只给分子让人猜分母。totals 为该进程筛选前全量计数（app 传入）。
  var seen = g.endpoints.length;
  var total = totals && num(totals.endpoints) > 0 ? num(totals.endpoints) : seen;
  var pubTotal = totals && num(totals.pub) > 0 ? num(totals.pub) : g.pub;
  var inactiveTotal = totals ? num(totals.inactive) : num(g.inactive);
  var unknownTotal = totals ? num(totals.unknownActive) : num(g.unknownActive);
  return (g.expanded ? '▾ ' : '▸ ') + g.node +
    ' · ' + (filtered && total !== seen ? seen + '/' + total : seen) + ' 端点' +
    (filtered ? '（筛选后）' : '') +
    ' · 发布 ' + g.pub + ' · 订阅 ' + g.sub +
    (inactiveTotal ? ' · ⚠ 失活发布 ' + inactiveTotal + '/' + pubTotal : '') +
    (unknownTotal ? ' · 活跃未知 ' + unknownTotal + '/' + pubTotal : '') +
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
        e.freqTopicTotal ? 1 : 0, num(e.freqPubCount), num(e.freqNodePubCount), e.freqSameSource ? 1 : 0,
        e.freqFromTopic ? 1 : 0, endpointState(e)]; // R10 状态入键，口径变化必重绘
    })]);
}

// C4⑥ 时间窗：窗外点剔除（不钳制到左缘造假平台）；断点 gap 点保留在窗内。
export function pruneWindowPoints(points, endMs, windowSec) {
  // R10 prune 边角：endMs/window 无效不剪（不误杀全部）；无 t 的旧点
  // 无法定位时间轴，剪掉不许永久钉在图上；窗右端之后的未来点（时钟
  // 回拨/串窗）剪掉；恰在窗左缘的点保留。
  var end = num(endMs), win = num(windowSec);
  var pts = (points || []).filter(Boolean);
  if (!(end > 0) || !(win > 0)) return pts.slice();
  var start = end - win * 1000;
  return pts.filter(function (d) { return d.t != null && d.t >= start && d.t <= end; });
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
  if (rel === 'reliable') return { value: rel, text: '可靠', color: UI.success, title: 'reliable（可靠投递）' };
  if (rel === 'best_effort') return { value: rel, text: '尽力', color: UI.textDim, title: 'best_effort（尽力投递）' };
  if (rel) return { value: rel, text: '未知', color: UI.warn, title: '未识别的 QoS 值: ' + rel };
  return { value: '', text: '未知', color: tokenRgba(UI.warn, 0.72), title: '后端未上报 QoS 可靠性（远程话题），不默认尽力' }; // 降噪琥珀：整列未知时不稀释真告警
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
    color: [UI.textDim, UI.text, UI.warn, UI.danger][level] };
}

// C2② Δ 异常大（暂停后追赶）：增量是整段时长的累计，必须明示不冒充一帧。
// R11：中断前无观测基线时 Δ 未知，明示「中断期间累计」不冒充一帧增量。
export function frameIntervalNote(intervalSec, intervalUnknown) {
  if (intervalUnknown) return 'Δ未知 · 中断期间累计';
  var sec = num(intervalSec);
  if (!(sec > 5)) return '';
  return 'Δ' + sec.toFixed(sec >= 100 ? 0 : 1) + 's 长间隔追赶'; // 短文案防帧行右缘裁切
}

// C2① 稀疏帧占位说明：行数少时解释为何下方空，不留空黑
export function frameSparseNote(rowCount) {
  var n = Math.round(num(rowCount));
  // R10 稀疏阈值放宽到 12 行（滚动区约 14 行高）：占位说明填充剩余
  // 高度解释空区，不留卡内/卡外空黑；行数足够时自动消失。
  if (n <= 0 || n > 12) return '';
  // R11 C2 占位文案去黑话：不说心跳/计数器/合并计数，说人话讲清
  // 为什么只有几条、接下来会怎样。
  return '目前只有 ' + n + ' 条记录 · 仿真继续运行后新记录会出现在顶部；长时间没有变化时只保留一条「静默」说明，不会刷屏';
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

// R10 C2 重启同值判定键：累计三计数器全同才算同值重复（mode/lat 差异
// 不掩盖计数器同值；计数器不同即标差异的新行，不合并）
export function restartValueKey(f) {
  if (!f) return '';
  return JSON.stringify([num(f.pub), num(f.del), num(f.drop)]);
}
export function isSameRestartFrame(a, b) {
  return !!(a && b && a.fullReset && b.fullReset &&
    restartValueKey(a) === restartValueKey(b));
}
// 重建路径合并：连续静默折一行（同 collapseSilentFrames）+ 连续同值
// 重启折一行计 repeatCount；非连续同值不折（时间线保留，靠同值×N 标注）
export function collapseRepeatedFrames(framesNewFirst) {
  var out = [];
  (framesNewFirst || []).forEach(function (f) {
    if (!f) return;
    var last = out[out.length - 1];
    if (f.silent && last && last.silent) return;
    if (last && isSameRestartFrame(last, f)) {
      // 克隆后再计数：不污染 frames 原对象，重复重建不重复累计
      if (!last._collapsedClone) { last = Object.assign({}, last, { _collapsedClone: true }); out[out.length - 1] = last; }
      last.repeatCount = Math.max(1, Math.round(num(last.repeatCount) || 1)) +
        Math.max(1, Math.round(num(f.repeatCount) || 1));
      return;
    }
    out.push(f);
  });
  return out;
}
// R10 C2 Δ 间隔以距上个观测样本计：静默期每次观测都刷新观测时刻，
// 静默心跳后首帧的增量只发生在最近一次观测之后，不误标长间隔追赶。
export function frameIntervalSec(prevObservedMs, curMs) {
  if (!prevObservedMs || !curMs || curMs <= prevObservedMs) return 0;
  return (curMs - prevObservedMs) / 1000;
}
// R11 C2 工程：stale/断连冻结帧不刷新观测时刻。旧实现每次 updateFrames
// 都刷新 _lastObservedMs，冻结 60s 后恢复帧 Δ 只剩距上次冻结观测的
// ~1s，长间隔追赶不标注、整段增量冒充一帧。冻结期间观测时刻停在
// 最后一次 live 观测，恢复帧 Δ=冻结时长+，正确标长间隔；页面在
// 冻结态打开（无 live 基线）恢复帧 Δ 未知，明示中断期间累计。
export function isFrozenFreshness(state) {
  // R12 C2 unknown（校验中，证据不足）一并冻结观测时刻：unknown 期间
  // 数据是否在推进未证实，刷观测时刻会让恢复帧 Δ 缩成 ~1s 冒充一帧，
  // 与 stale/断连同理。live/demo 是已证实推进/演示推进，照常刷新。
  return state === 'stale' || state === 'disconnected' || state === 'unknown';
}
export function frameObservedMsAfter(prevObservedMs, curMs, freshnessState) {
  return isFrozenFreshness(freshnessState) ? num(prevObservedMs) : num(curMs);
}
export function frameIntervalState(prevObservedMs, curMs, wasFrozen) {
  var sec = frameIntervalSec(prevObservedMs, curMs);
  return { sec: sec, unknown: !!wasFrozen && !(num(prevObservedMs) > 0) };
}
// R11 C4 稀疏采样提示按绘图区宽度选文案：窄图长文案会溢出右缘压
// p99 标签/轴标签，短文案只报点数（趋势/中位线缺席由点态本身可见）。
export function sparseChartNote(count, plotW) {
  var n = Math.max(0, Math.round(num(count)));
  if (num(plotW) >= 300) return '采样不足 · ' + n + ' 个采样点，继续采样后显示趋势';
  if (num(plotW) >= 190) return '采样不足 · ' + n + ' 个采样点';
  return '采样不足 · ' + n + ' 点';
}

// C3③/R10 频率标签：话题总频标注上表头/图例（†），行内不再逐行绿字
// 复读「话题总频 X Hz」；行内只留 † 标记+数值，颜色由 kind 区分
// （own 绿 / total 琥珀 / inactive 红 / sub 灰），title 保留完整口径。
export function freqLabel(e) {
  e = e || {};
  var st = endpointState(e);
  if (st === 'sub-nofreq') return { text: '订阅·无频率', title: '', kind: 'sub' };
  if (st === 'inactive-pub') return { text: '失活 0 Hz', title: '自身频率为 0（话题总频亦为 0 或无回填），判定失活', kind: 'inactive' };
  var base = fmtHz(e.freq) + ' Hz';
  if (st === 'unknown-pub' || isTopicTotalBackfill(e)) {
    // R11 同节点多发布端：同源总频无法区分死/活端点，title 明示原因
    var sameNodeMulti = e.freqSameSource && num(e.freqNodePubCount) > 1;
    return { text: '† ' + base, kind: 'total',
      title: sameNodeMulti
        ? '† 同节点 ' + Math.round(num(e.freqNodePubCount)) + ' 个发布端共用同源总频，无法区分本端点是否在发，活跃未知'
        : '† 话题总频回填（metrics.topics' +
          (num(e.freqPubCount) > 1 ? '，该话题 ' + Math.round(num(e.freqPubCount)) + ' 个发布端' : '') +
          '），非该端点自身频率，活跃未知' +
          (e.freqSources && e.freqSources.length ? '；来源 ' + e.freqSources.join('/') : '') };
  }
  if (e.freqMulti && !e.freqSameSource) {
    return { text: '† ' + base, kind: 'total',
      title: '† 多源同名话题总频取 max（来源 ' + (e.freqSources || []).join('/') + '），非该进程自身频率，活跃未知' };
  }
  return { text: base, title: e.freqSameSource ? '自身频率（同源回填 source=进程名）' : '自身频率', kind: 'own' };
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
  // R10 边角：末点是 gap/无 t 时向前找最后真实采样时刻作窗右端，
  // 不因末点无 t 整段不剪或误剪
  var end = 0;
  for (var i = pts.length - 1; i >= 0; i--) { if (pts[i].t) { end = pts[i].t; break; } }
  if (!end) return pts.slice();
  return pruneWindowPoints(pts, end, windowSec);
}

// C4① tooltip 年龄：R14 stale 改墙钟口径（与大字年龄一致）——
// 年龄一律距墙钟现在，stale 末点明示「最后采样点 · X前」不把
// 陈旧年龄冻结成 1s；时间窗映射仍冻结于最后采样，不受影响。
export function tooltipAgeLabel(pointT, endT, nowMs, frozen) {
  if (!pointT) return '';
  var right = Math.max(num(endT), num(nowMs));
  var ago = Math.max(0, Math.round((right - num(pointT)) / 1000));
  if (frozen) {
    if (num(pointT) >= num(endT)) return ago === 0 ? '最后采样点' : '最后采样点 · ' + fmtAgeSec(ago) + '前';
    return '最后采样前 ' + fmtAgeSec(ago);
  }
  return fmtAgeSec(ago) + ' 前';
}

// R11 C4 tooltip 位置钳制：旧 left=min(x+10,W-120) 在 tooltip 实际
// 宽度 >120 时右缘被 chart-box overflow:hidden 裁掉（stale 实拍）。
// 放不下右侧时翻到采样点左侧，上下钳在盒内。
export function chartTooltipPos(pointX, pointY, boxW, boxH, ttW, ttH) {
  var left = pointX + 10;
  if (left + ttW > boxW - 4) left = pointX - ttW - 10;
  left = Math.max(4, Math.min(left, Math.max(4, boxW - ttW - 4)));
  var top = Math.max(4, Math.min(pointY - 30, Math.max(4, boxH - ttH - 4)));
  return { left: left, top: top };
}
