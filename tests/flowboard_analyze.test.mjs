// F2 分析页纯逻辑定向测试（analyze.js）
import assert from 'node:assert/strict';
import {
  fmtCount, fmtLatUs, fmtLatMs, latMsValue, fmtMsValue, fmtHz, deliveryRatio, topicRisk, sortTopics,
  summarizeTopics, summarizeEndpoints, frameSampleDecision, frameDelta,
  emptyState, chartScale, fmtAxis, counterRate,
  qosSignature, chartPrevAfterSample, buildFreqByTopic,
  frameTone, endpointState, filterEndpoints, groupEndpoints,
  qosRowKey, needsFullAppend, fmtLatCell, frameLineModel,
  matrixGroupClickOverride, fmtGroupHeader, matrixSignature,
  buildFreqIndex, freqForEndpoint, aggregateTopicSamples,
  pruneWindowPoints, placeMedianLabel,
  qosReliability, latTone, frameIntervalNote, frameSparseNote, collapseSilentFrames,
  freqLabel, matrixExpandAllAllowed, resolveChartTopic, pruneHistoryForWindow, tooltipAgeLabel,
  counterRateOrNull, freqIsOwn, isTopicTotalBackfill, endpointStateLabel,
  collapseRepeatedFrames, isSameRestartFrame, frameIntervalSec,
  annotateEndpointFreq, isFrozenFreshness, frameObservedMsAfter, frameIntervalState, sparseChartNote, chartTooltipPos,
  counterRateSample, chartJumpNote, chartLatestAgeLabel,
} from '../tools/flowboard/js/analyze.js';

let pass = 0;
function t(name, fn) { fn(); pass++; console.log('ok -', name); }

t('fmtCount 万/亿/千分位', () => {
  assert.equal(fmtCount(999), '999');
  assert.equal(fmtCount(12345), '1.2万');
  assert.equal(fmtCount(123456789), '1.23亿');
  assert.equal(fmtCount('x'), '0');
});
t('fmtLatMs 全站统一 ms（R7）', () => {
  assert.equal(fmtLatUs(0), '—');
  assert.equal(fmtLatUs(283), '0.28ms');
  assert.equal(fmtLatMs(381), '0.38ms');
  assert.equal(fmtLatMs(28313), '28.31ms');
  assert.equal(fmtLatMs(250000), '250.0ms');
  assert.equal(latMsValue(35794), 35.794);
  assert.equal(fmtMsValue(35.794), '35.8');
  assert.equal(fmtMsValue(0.381), '0.38');
});
t('fmtHz', () => {
  assert.equal(fmtHz(0), '0');
  assert.equal(fmtHz(9.96), '10.0');
  assert.equal(fmtHz(120.4), '120');
});
t('deliveryRatio pub=0 不编造', () => {
  assert.equal(deliveryRatio({ pub: 0, del: 0 }), null);
  assert.equal(deliveryRatio({ pub: 100, del: 95, subs: 1 }), 0.95);
  assert.equal(deliveryRatio({ pub: 100, del: 200, subs: 1 }), 1);
  assert.equal(deliveryRatio({ pub: 100, del: 0, subs: 0 }), null);
  assert.equal(deliveryRatio({ pub: 100, del: 150, subs: 2 }), 0.75);
  assert.equal(deliveryRatio({ pub: 100, del: 0 }), null); // subs 缺失未知
});
t('topicRisk 分级', () => {
  assert.equal(topicRisk({ pub: 100, del: 100, drop: 0, subs: 1, freq: 10 }), 'ok');
  assert.equal(topicRisk({ pub: 100, del: 95, drop: 0, subs: 1, freq: 10 }), 'warn');
  assert.equal(topicRisk({ pub: 100, del: 100, drop: 5, subs: 1, freq: 10 }), 'bad');
  assert.equal(topicRisk({ pub: 100, del: 100, deadline_violations: 2, freq: 10 }), 'bad');
  assert.equal(topicRisk({ pub: 100, del: 50, drop: 0, subs: 1, freq: 10 }), 'bad');
});
t('sortTopics 风险优先', () => {
  const list = [
    { topic: 'ok', pub: 100, del: 100, subs: 1, freq: 50 },
    { topic: 'bad', pub: 100, del: 100, drop: 5, subs: 1, freq: 1 },
    { topic: 'warn', pub: 100, del: 95, subs: 1, freq: 10 },
  ];
  assert.deepEqual(sortTopics(list).map(x => x.topic), ['bad', 'warn', 'ok']);
  assert.equal(list[0].topic, 'ok'); // 不改原数组
});
t('summarizeTopics 聚合', () => {
  const s = summarizeTopics([
    { pub: 100, del: 90, drop: 10, subs: 1, lat_us: 500, qos_reliability: 'reliable' },
    { pub: 100, del: 100, drop: 0, subs: 1, lat_us: 9000, deadline_violations: 3 },
  ]);
  assert.equal(s.count, 2); assert.equal(s.pub, 200); assert.equal(s.del, 190);
  assert.equal(s.drop, 10); assert.equal(s.deadline, 3); assert.equal(s.bad, 2);
  assert.equal(s.maxLatUs, 9000); assert.equal(s.reliable, 1);
  assert.equal(s.ratio, 0.95);
  assert.equal(summarizeTopics([]).ratio, null);
});
t('summarizeEndpoints 聚合', () => {
  const s = summarizeEndpoints([
    { node: 'a', topic: 't1', role: 'pub', freq: 10 },
    { node: 'a', topic: 't2', role: 'sub', freq: 0 },
    { node: 'b', topic: 't1', role: 'pubsub', freq: 20 },
    { node: 'b', topic: 't3', role: 'weird', freq: 5 },
  ]);
  assert.equal(s.count, 4); assert.equal(s.nodes, 2); assert.equal(s.topics, 3);
  assert.equal(s.pub, 1); assert.equal(s.sub, 1); assert.equal(s.pubsub, 1);
  assert.equal(s.unknown, 1); assert.equal(s.active, 2); assert.equal(s.maxFreq, 20);
});
t('frameSampleDecision 静默去重+心跳', () => {
  const prev = { pub: 10, del: 9, drop: 0, mode: 'READY', lat: 100, atMs: 1000 };
  assert.equal(frameSampleDecision(null, prev, 0).record, true);
  assert.equal(frameSampleDecision(prev, { ...prev }, 2000).record, false);
  const hb = frameSampleDecision(prev, { ...prev }, 7000);
  assert.equal(hb.record, true); assert.equal(hb.silent, true);
  assert.equal(frameSampleDecision(prev, { ...prev, pub: 11 }, 2000).silent, false);
  assert.equal(frameSampleDecision(prev, { ...prev, pub: 1 }, 2000).reset, true);
});
t('frameDelta 增量与重启', () => {
  assert.deepEqual(frameDelta({ pub: 10, del: 9, drop: 1 }, { pub: 25, del: 20, drop: 3 }),
    { dPub: 15, dDel: 11, dDrop: 2, reset: false, resetCounters: [], partialReset: false, fullReset: false });
  assert.deepEqual(frameDelta({ pub: 100, del: 90, drop: 5 }, { pub: 3, del: 2, drop: 0 }),
    { dPub: 0, dDel: 0, dDrop: 0, reset: true, resetCounters: ['pub', 'del', 'drop'], partialReset: false, fullReset: true });
  assert.deepEqual(frameDelta({ pub: 1000, del: 900, drop: 5 }, { pub: 1010, del: 910, drop: 0 }),
    { dPub: 10, dDel: 10, dDrop: 0, reset: true, resetCounters: ['drop'], partialReset: true, fullReset: false });
});
t('emptyState 诚实文案分态', () => {
  assert.match(emptyState('qos', 'live', false).hint, /运行选中路线/);
  assert.match(emptyState('qos', 'live', true).title, /过滤无匹配/);
  assert.match(emptyState('matrix', 'stale', false).title, /数据陈旧/);
  assert.match(emptyState('frames', 'disconnected', false).hint, /断开/);
  assert.match(emptyState('charts', 'demo', false).hint, /演示数据不产生真实/);
});
t('chartScale 稳健量程尖峰裁剪（R7）', () => {
  const s = chartScale([10, 20], [28.313]);
  assert.ok(s.max >= 20);
  assert.equal(s.ticks.length, 5);
  assert.equal(s.ticks[4], s.max);
  assert.equal(chartScale([], []).max, 1);
  assert.ok(chartScale([94], []).max >= 94);
  // 486 常态 + 10000 尖峰：量程不被撑到 10k，尖峰计数裁剪并报峰值
  const spike = chartScale([...Array(59).fill(486), 10000], []);
  assert.ok(spike.max <= 1000, 'max=' + spike.max);
  assert.equal(spike.clipped, 1);
  assert.equal(spike.peak, 10000);
  // 持续高位不误裁
  const sustained = chartScale(Array(60).fill(9000), []);
  assert.ok(sustained.max >= 9000);
  assert.equal(sustained.clipped, 0);
  // 零流量期占多数时 0 入分位，量程不被零星高值撑满
  const zeroHeavy = chartScale([...Array(40).fill(0), ...Array(19).fill(486), 10000], []);
  assert.ok(zeroHeavy.max <= 1000, 'zeroHeavy max=' + zeroHeavy.max);
  // p99 尖峰（ms）不压扁 avg
  assert.ok(chartScale([0.035, 0.04, 0.03], [200]).max < 1);
});
t('fmtAxis', () => {
  assert.equal(fmtAxis(28313), '28.3k');
  assert.equal(fmtAxis(500), '500');
  assert.equal(fmtAxis(2.5), '2.5'); // R10 不添无意义小数尾巴
  assert.equal(fmtAxis(112.5), '112.5'); // R10 不误导取整为 113
  assert.equal(fmtAxis(0.075), '0.075');
  assert.equal(fmtAxis(37.5), '37.5');
});
t('counterRate 回退不负', () => {
  assert.equal(counterRate(-1, 100, 1), 0);
  assert.equal(counterRate(100, 250, 1), 150);
  assert.equal(counterRate(1000, 50, 1), 0);
  assert.ok(counterRate(100, 100, 0) >= 0);
});

console.log(`\nflowboard_analyze: ${pass} pass / 0 fail`);

t('R2 反例：摘要超额不抵消/风险按比率/原型键/lat抖动', () => {
  const s2 = summarizeTopics([{ pub: 100, del: 200, subs: 1 }, { pub: 100, del: 0, subs: 1 }]);
  assert.equal(s2.ratio, 0.5);
  assert.equal(topicRisk({ pub: 1e6, del: 1e6, drop: 1, subs: 1, freq: 10 }), 'warn');
  const sorted = sortTopics([
    { topic: 'tiny', pub: 1e6, del: 1e6, drop: 1, subs: 1, freq: 10 },
    { topic: 'half', pub: 100, del: 50, subs: 1, freq: 10 },
  ]);
  assert.equal(sorted[0].topic, 'half');
  const ep = summarizeEndpoints([
    { node: '__proto__', topic: '__proto__', role: 'pub', freq: 1 },
    { node: 'a', topic: 't', role: 'sub', freq: 0 },
  ]);
  assert.equal(ep.nodes, 2); assert.equal(ep.topics, 2);
  const prev = { pub: 10, del: 9, drop: 0, mode: 'READY', lat: 100, atMs: 1000 };
  assert.equal(frameSampleDecision(prev, { ...prev, lat: 100.4 }, 2000).record, false);
  console.log('flowboard_analyze R2 counterexamples ok');
});
// R5/R6 回归：covered 与 null
{
  const s = summarizeTopics([{topic:'a',pub:10,del:20,subs:2},{topic:'b',pub:10,del:0,subs:0},{topic:'c',pub:0,del:0,subs:2},null]);
  assert.equal(s.covered, 1); assert.equal(s.count, 3);
  assert.deepEqual(frameDelta(null, null), {dPub:0,dDel:0,dDrop:0,reset:false,resetCounters:[],partialReset:false,fullReset:false});
  console.log('ok - R6 covered/null');
}

// ── R7 回归：签名键 / 消失不写假零 / 原型安全 / 帧分级 / 矩阵分组筛选 ──
t('R7 qosSignature 任一展示字段变化都变签名', () => {
  const base = [{ topic: 'a/b', pub: 100, del: 90, drop: 1, deadline_violations: 0, lat_us: 500, p99_us: 900, freq: 10, subs: 1 }];
  const sig = qosSignature(base, 'live', '');
  assert.equal(qosSignature(base.map(x => ({ ...x })), 'live', ''), sig);
  for (const patch of [
    { deadline_violations: 1 }, { lat_us: 501 }, { p99_us: 901 }, { subs: 2 },
    { subs: null }, { drop: 2 }, { freq: 11 }, { source: 's2' },
  ]) {
    assert.notEqual(qosSignature([{ ...base[0], ...patch }], 'live', ''), sig, JSON.stringify(patch));
  }
  assert.notEqual(qosSignature(base, 'stale', ''), sig);
  assert.notEqual(qosSignature(base, 'live', 'a/'), sig);
});
t('R7 话题消失不写假零、回归不造尖峰', () => {
  assert.deepEqual(chartPrevAfterSample(false, 0, 0), { prevPub: -1, prevDel: -1, push: false });
  assert.deepEqual(chartPrevAfterSample(true, 500, 450), { prevPub: 500, prevDel: 450, push: true });
  const gone = chartPrevAfterSample(false, 0, 0);
  assert.equal(counterRate(gone.prevPub, 5000, 1), 0); // 回归首帧速率 0
});
t('R7 buildFreqByTopic 原型键安全', () => {
  const m = buildFreqByTopic([
    { topic: '__proto__', freq: 7 }, { topic: 'constructor', freq: 3 }, { topic: 'a/b', freq: 10 }, null,
  ]);
  assert.equal(m['__proto__'], 7);
  assert.equal(m['constructor'], 3);
  assert.equal(m['a/b'], 10);
  assert.equal({}.polluted, undefined);
});
t('R7 frameTone 分级与衰减', () => {
  assert.equal(frameTone(0, 1000, 0).level, 'none');
  assert.equal(frameTone(11, 1649, 0).level, 'warn'); // 0.66% 不整行红
  assert.equal(frameTone(50, 1000, 0).level, 'bad');
  assert.equal(frameTone(50, 1000, 0).decayed, false);
  assert.equal(frameTone(50, 1000, 3).decayed, true); // 旧行衰减
});
t('R7 endpointState/filterEndpoints 失活可找、订阅空轨区分', () => {
  const eps = [
    { node: 'a', topic: 't1', role: 'pub', freq: 0 },
    { node: 'a', topic: 't2', role: 'sub', freq: 0 },
    { node: 'b', topic: 't3', role: 'pub', freq: 20 },
    { node: 'b', topic: 't4', role: 'pubsub', freq: 0 },
  ];
  assert.equal(endpointState(eps[0]), 'inactive-pub');
  assert.equal(endpointState(eps[1]), 'sub-nofreq');
  assert.equal(endpointState(eps[2]), 'active');
  assert.deepEqual(filterEndpoints(eps, 'inactive').map(e => e.topic), ['t1', 't4']);
  assert.deepEqual(filterEndpoints(eps, 'active').map(e => e.topic), ['t3']);
  assert.equal(filterEndpoints(eps, 'all').length, 4);
  assert.equal(filterEndpoints(null, 'inactive').length, 0);
});
t('R7 groupEndpoints 默认展开策略与手动覆盖', () => {
  const eps = [
    { node: 'zeta', topic: 't1', role: 'pub', freq: 10 },
    { node: 'alpha', topic: 't2', role: 'sub', freq: 0 },
    { node: 'mid', topic: 't3', role: 'pub', freq: 0 },
    { node: 'zeta', topic: 't4', role: 'sub', freq: 0 },
  ];
  const g = groupEndpoints(eps, null);
  assert.deepEqual(g.map(x => x.node), ['mid', 'alpha', 'zeta']); // R8 含失活组置顶
  assert.equal(eps[0].node, 'zeta'); // 不改原数组
  assert.equal(g[0].expanded, true); // 失活组置顶+默认展开，首屏可见
  assert.equal(g[0].inactive, 1);
  assert.equal(g[1].expanded, false); // 健康组默认折叠
  assert.equal(g[2].expanded, false);
  const g2 = groupEndpoints(eps, { zeta: true, mid: false });
  assert.equal(g2[2].expanded, true); // 手动覆盖优先
  assert.equal(g2[0].expanded, false);
  const gp = groupEndpoints([{ node: '__proto__', topic: 't', role: 'pub', freq: 1 }], null);
  assert.equal(gp.length, 1); assert.equal(gp[0].node, '__proto__');
});
console.log(`flowboard_analyze R7: ${pass} pass / 0 fail`);

// ── R8 回归 ──
t('R8 C1① 行键去 idx + DOM 序置换全量校正（含不动点）', () => {
  assert.equal(qosRowKey({ source: 's', topic: 'a/b' }), '["s","a/b",0]'); // R9 JSON 键
  assert.equal(qosRowKey({ topic: 'a/b' }), '["","a/b",0]');
  assert.equal(qosRowKey({ source: 's', topic: 'a/b' }, 1), '["s","a/b",1]'); // 同源同名兜底
  // 模拟 app 的 appendChild 语义：DOM 现序 != 目标序则全量 append 目标序
  function applyOrder(dom, desired) {
    const next = dom.filter(k => desired.includes(k));
    for (const k of desired) if (!next.includes(k)) next.push(k); // 新行先 append 尾
    if (needsFullAppend(next, desired)) return desired.slice(); // 全量 append 校正
    return next;
  }
  // 不动点置换（旧自锁用例）：C 不动，A/B 互换；bad 不许排 warn 下
  assert.deepEqual(applyOrder(['warn', 'bad', 'ok'], ['bad', 'warn', 'ok']), ['bad', 'warn', 'ok']);
  assert.deepEqual(applyOrder(['a', 'b', 'c'], ['b', 'a', 'c']), ['b', 'a', 'c']);
  assert.deepEqual(applyOrder(['a', 'b', 'c', 'd'], ['d', 'c', 'b', 'a']), ['d', 'c', 'b', 'a']);
  assert.deepEqual(applyOrder(['a', 'b', 'c'], ['c', 'a', 'b']), ['c', 'a', 'b']);
  assert.deepEqual(applyOrder(['a', 'b'], ['b', 'c', 'a']), ['b', 'c', 'a']); // 插入+置换
  assert.deepEqual(applyOrder(['a', 'b', 'c'], ['c', 'a']), ['c', 'a']); // 删除+置换
  assert.equal(needsFullAppend(['a', 'b'], ['a', 'b']), false);
  // sortTopics 序即 DOM 序：57.1% bad 必须排 warn 前
  const topics = [
    { topic: 'warn-t', pub: 1000, del: 950, drop: 0, subs: 1, freq: 10 },
    { topic: 'bad-t', pub: 1000, del: 571, drop: 0, subs: 1, freq: 10 },
  ];
  const desired = sortTopics(topics).map(x => qosRowKey(x));
  assert.deepEqual(applyOrder([qosRowKey(topics[0]), qosRowKey(topics[1])], desired), desired);
});
t('R8 C1② qosSignature 逐字段（含 p50）', () => {
  const base = [{ topic: 'a/b', source: 's1', pub: 100, del: 90, drop: 1, deadline_violations: 0, lat_us: 500, p50_us: 400, p99_us: 900, freq: 10, subs: 1, qos_reliability: 'reliable' }];
  const sig = qosSignature(base, 'live', '');
  for (const patch of [
    { topic: 'a/c' }, { source: 's2' }, { pub: 101 }, { del: 91 }, { drop: 2 },
    { deadline_violations: 1 }, { lat_us: 501 }, { p50_us: 401 }, { p99_us: 901 },
    { freq: 11 }, { subs: 2 }, { subs: null }, { qos_reliability: 'best_effort' },
  ]) {
    assert.notEqual(qosSignature([{ ...base[0], ...patch }], 'live', ''), sig, JSON.stringify(patch));
  }
});
t('R8 C1⑤ 延迟单元格无 p99 明示', () => {
  assert.equal(fmtLatCell(381, 0), 'avg 0.38ms / p99 —');
  assert.equal(fmtLatCell(381, 35794), 'avg 0.38ms / p99 35.79ms');
  assert.equal(fmtLatCell(0, 0), 'avg — / p99 —');
});
t('R8 C2① frameTone 分母与边界', () => {
  assert.equal(frameTone(10, 1000, 0).level, 'bad'); // 恰 1%
  assert.equal(frameTone(9, 1000, 0).level, 'warn');
  assert.equal(frameTone(5, 0, 0).level, 'bad'); // dPub=0 有丢弃
  assert.equal(frameTone(1, 0, 0).level, 'bad');
  assert.equal(frameTone(11, 1649, 0).level, 'warn');
});
t('R8 C2③④ 帧行模型：最旧不标模式、重启弱化', () => {
  const oldest = frameLineModel({ ts: 't', dPub: 1, dDel: 1, dDrop: 0, mode: 'READY' }, null);
  assert.equal(oldest.modeChanged, false);
  assert.equal(frameLineModel({ mode: 'RUN' }, { mode: 'READY' }).modeChanged, true);
  assert.equal(frameLineModel({ mode: 'RUN' }, { mode: 'RUN' }).modeChanged, false);
  const reset = frameLineModel({ ts: 't', reset: true, pub: 10, del: 9, drop: 0, mode: 'READY' }, { mode: 'READY' });
  assert.equal(reset.segs[1].text, '⚠ 重启后累计'); // 前置标注
  assert.ok(reset.segs.slice(2).every(sg => sg.color !== '#3fb950' && sg.color !== '#58a6ff')); // 不亮绿/亮蓝
  assert.ok(reset.segs[2].text.startsWith('发 ') && !reset.segs[2].text.includes('+')); // 累计非增量
});
t('R8 C3①③ 筛选组头死键与计数口径', () => {
  assert.equal(matrixGroupClickOverride('inactive', true), null); // 不写 overrides
  assert.equal(matrixGroupClickOverride('active', true), null);
  assert.equal(matrixGroupClickOverride('all', true), false);
  assert.equal(matrixGroupClickOverride('all', false), true);
  const g = { node: 'n1', endpoints: [1, 2], pub: 1, sub: 1, inactive: 1, expanded: true };
  assert.match(fmtGroupHeader(g, 'inactive'), /2 端点（筛选后）/);
  assert.match(fmtGroupHeader(g, 'inactive'), /筛选中不可折叠/);
  assert.doesNotMatch(fmtGroupHeader(g, 'all'), /筛选后/);
});
t('R8 C3④ active 筛选与摘要发布端口径统一', () => {
  const eps = [
    { node: 'a', topic: 't1', role: 'pub', freq: 10 },
    { node: 'a', topic: 't2', role: 'sub', freq: 10 }, // 订阅端有 freq 不算发布活跃
    { node: 'b', topic: 't3', role: 'pubsub', freq: 5 },
    { node: 'b', topic: 't4', role: 'pub', freq: 0 },
    { node: 'b', topic: 't5', role: 'unknown', freq: 9 },
  ];
  assert.deepEqual(filterEndpoints(eps, 'active').map(e => e.topic), ['t1', 't3']);
  assert.equal(summarizeEndpoints(eps).active, 2); // 与筛选数一致
});
t('R8 C3⑤ 多源同名频率同源优先/max 标注、图表聚合', () => {
  const topics = [
    { topic: 'x/y', source: 'nodeA', freq: 10 },
    { topic: 'x/y', source: 'nodeB', freq: 30 },
    { topic: 'z', source: 'nodeA', freq: 5 },
  ];
  const idx = buildFreqIndex(topics);
  assert.deepEqual(freqForEndpoint(idx, 'x/y', 'nodeA'), { freq: 10, multi: false, sources: ['nodeA', 'nodeB'], sameSource: true });
  const other = freqForEndpoint(idx, 'x/y', 'nodeC');
  assert.equal(other.freq, 30); assert.equal(other.multi, true); // max+标注
  assert.equal(buildFreqByTopic(topics)['x/y'], 30); // max 非后写覆盖
  const agg = aggregateTopicSamples([
    { source: 'nodeA', pub: 100, del: 90, lat_us: 1000, p99_us: 2000 },
    { source: 'nodeB', pub: 300, del: 300, lat_us: 2000, p99_us: 5000 },
  ]);
  assert.equal(agg.pub, 400); assert.equal(agg.del, 390);
  assert.ok(Math.abs(agg.lat_us - 690000/390) < 1e-9); // R9 按 del 加权 assert.equal(agg.p99_us, 5000); assert.equal(agg.multi, true);
  assert.equal(aggregateTopicSamples([]), null);
});
t('R8 C3 矩阵签名守卫字段', () => {
  const eps = [{ node: 'a', topic: 't', role: 'pub', type_id: '0x1', freq: 10 }];
  const sig = matrixSignature(eps, 'all', {}, 'live');
  assert.equal(matrixSignature(eps.map(e => ({ ...e })), 'all', {}, 'live'), sig);
  assert.notEqual(matrixSignature([{ ...eps[0], freq: 11 }], 'all', {}, 'live'), sig);
  assert.notEqual(matrixSignature(eps, 'inactive', {}, 'live'), sig);
  assert.notEqual(matrixSignature(eps, 'all', { a: false }, 'live'), sig);
  assert.notEqual(matrixSignature(eps, 'all', {}, 'stale'), sig);
});
t('R8 C4① clipped 按采样点去重', () => {
  const vals = [...Array(59).fill(486), 10000];
  const p99 = [...Array(59).fill(500), 20000]; // 同一样本 avg+p99 都超
  const s = chartScale(vals, p99);
  assert.equal(s.clipped, 1);
  assert.equal(s.peak, 20000);
});
t('R8 C4② p90 悬崖 6/60 尖峰量程不跳 20000、持续高位不误裁', () => {
  const s = chartScale([...Array(54).fill(486), ...Array(6).fill(20000)], []);
  assert.ok(s.max <= 1000, 'max=' + s.max);
  assert.equal(s.clipped, 6);
  const sustained = chartScale(Array(60).fill(9000), []);
  assert.ok(sustained.max >= 9000); assert.equal(sustained.clipped, 0);
  const half = chartScale([...Array(30).fill(486), ...Array(30).fill(9000)], []);
  assert.ok(half.max >= 9000); // 持续半窗高位量程跟随
});
t('R8 C4③ avg 全零 p99 小值量程由 p99 主导', () => {
  const s = chartScale(Array(60).fill(0), Array(60).fill(0.05));
  assert.ok(s.max <= 0.1, 'max=' + s.max); // p99 不贴地（旧 1 地板）
  assert.equal(s.clipped, 0);
  const s2 = chartScale(Array(60).fill(0), Array(60).fill(2));
  assert.ok(s2.max >= 2 && s2.max <= 5);
});
t('R8 C4④⑥ gap 点不入分位、窗外点剔除', () => {
  const s = chartScale([486, null, 486, null, 486, 486, 486, 486, 486, 486], []);
  assert.ok(s.max <= 1000);
  const pts = [{ v: 1, t: 0 }, { v: 2, t: 30000 }, { v: null, gap: true, t: 45000 }, { v: 3, t: 60000 }];
  assert.deepEqual(pruneWindowPoints(pts, 60000, 60).map(d => d.t), [0, 30000, 45000, 60000]);
  assert.deepEqual(pruneWindowPoints(pts, 90000, 60).map(d => d.t), [30000, 45000, 60000]);
});
t('R8 C4⑦ 中位标签避让', () => {
  // 中位贴顶 -> 线下，避开大字区
  assert.ok(placeMedianLabel(40, null, 36, 200) > 40);
  // 与 p99 标签相撞 -> 错开至少 12
  const y = placeMedianLabel(100, 97, 36, 200);
  assert.ok(Math.abs(y - 97) >= 12 || y >= 109);
  // 常规位置不乱动
  assert.equal(placeMedianLabel(120, 60, 36, 200), 117);
});
console.log(`flowboard_analyze R8: ${pass} pass / 0 fail`);

// ── R9 回归 ──
t('R9 C1① sortTopics tiebreak 输入序翻转输出不变', () => {
  const mk = (topic, source) => ({ topic, source, pub: 100, del: 100, drop: 0, subs: 1, freq: 10 });
  const list = [mk('b/t', 's2'), mk('a/t', 's2'), mk('a/t', 's1'), mk('c/t', '')];
  const fwd = sortTopics(list).map(x => x.topic + '@' + x.source);
  const rev = sortTopics(list.slice().reverse()).map(x => x.topic + '@' + x.source);
  assert.deepEqual(fwd, ['a/t@s1', 'a/t@s2', 'b/t@s2', 'c/t@']);
  assert.deepEqual(rev, fwd);
});
t('R9 C1 摘要账目四类齐全求和=总数、QoS未知不默认尽力、延迟阈值色', () => {
  const topics = [
    ...Array(33).fill(0).map((_, i) => ({ topic: 'cov' + i, pub: 100, del: 100, subs: 1, qos_reliability: 'best_effort' })),
    ...Array(9).fill(0).map((_, i) => ({ topic: 'nosub' + i, pub: 100, del: 0, subs: 0 })),
    ...Array(4).fill(0).map((_, i) => ({ topic: 'zero' + i, pub: 0, del: 0, subs: 1 })),
  ];
  const s = summarizeTopics(topics);
  assert.equal(s.count, 46);
  assert.equal(s.covered + s.nosub + s.unknownSubs + s.zeroPub, 46); // 46=33+9+0+4
  assert.equal(s.unknownQos, 13); assert.equal(s.bestEffort, 33);
  assert.equal(qosReliability({}).text, '未知'); // 远程缺失不默认 best_effort
  assert.equal(qosReliability({ qos_reliability: 'best_effort' }).text, '尽力');
  assert.equal(qosReliability({ reliability: 'reliable' }).text, '可靠');
  assert.equal(latTone(5000, 8000).level, 'neutral'); // 整列不恒琥珀
  assert.equal(latTone(30000, 0).level, 'bright');
  assert.equal(latTone(60000, 0).level, 'warn');
  assert.equal(latTone(120000, 0).level, 'bad');
  assert.equal(latTone(5000, 300000).level, 'warn'); // p99 抬升
});
t('R9 C1③/C3④ 签名与行键分隔符碰撞', () => {
  assert.notEqual(qosRowKey({ source: 'a|b', topic: 'c' }), qosRowKey({ source: 'a', topic: 'b|c' }));
  assert.notEqual(qosRowKey({ source: 'a', topic: 'b",0]' }), qosRowKey({ source: 'a', topic: 'b' }));
  const t1 = [{ source: 'a:b', topic: 'c', pub: 1, del: 1, subs: 1 }];
  const t2 = [{ source: 'a', topic: 'b:c', pub: 1, del: 1, subs: 1 }];
  assert.notEqual(qosSignature(t1, 'live', ''), qosSignature(t2, 'live', ''));
  const e1 = [{ node: 'a:b', topic: 'c', role: 'pub', freq: 1, freqSources: ['x/y'] }];
  const e2 = [{ node: 'a', topic: 'b:c', role: 'pub', freq: 1, freqSources: ['x/y'] }];
  assert.notEqual(matrixSignature(e1, 'all', {}, 'live'), matrixSignature(e2, 'all', {}, 'live'));
  // freqSources 入键：仅来源变化也变签名
  assert.notEqual(matrixSignature(e1, 'all', {}, 'live'),
    matrixSignature([{ ...e1[0], freqSources: ['z'] }], 'all', {}, 'live'));
  assert.notEqual(matrixSignature(e1, 'all', {}, 'live'),
    matrixSignature([{ ...e1[0], freqTopicTotal: true, freqPubCount: 3 }], 'all', {}, 'live'));
});
t('R9 C2① 帧空态不误归因过滤、过滤不吞 stale', () => {
  assert.match(emptyState('frames', 'stale', false).title, /数据陈旧/);
  const both = emptyState('qos', 'stale', true);
  assert.match(both.title, /过滤无匹配/); assert.match(both.title, /数据陈旧/);
  assert.match(both.hint, /最后已知/);
  assert.match(emptyState('matrix', 'disconnected', true).title, /已断连/);
});
t('R9 C2② 部分计数器回退逐个标注/分级、cum 不重复', () => {
  // 仅 drop 回退：pub/del 增量可信，drop 显累计回退，不判 bad
  const d1 = frameDelta({ pub: 1000, del: 900, drop: 50 }, { pub: 1100, del: 990, drop: 2 });
  assert.deepEqual(d1.resetCounters, ['drop']);
  assert.equal(d1.partialReset, true); assert.equal(d1.fullReset, false);
  const m1 = frameLineModel({ ts: 't', ...d1, pub: 1100, del: 990, drop: 2, mode: 'R' }, { mode: 'R' });
  assert.ok(m1.segs.some(sg => sg.text.includes('计数器回退:丢弃')));
  assert.ok(m1.segs.some(sg => sg.text === '发 +100'));
  assert.ok(m1.segs.some(sg => sg.text.includes('丢 累计2(回退)')));
  assert.equal(m1.tone.level, 'none');
  // pub 回退但 drop 继续涨：分母未知不误 bad，降 warn
  const d2 = frameDelta({ pub: 1000, del: 900, drop: 0 }, { pub: 10, del: 950, drop: 30 });
  assert.deepEqual(d2.resetCounters, ['pub']);
  const m2 = frameLineModel({ ts: 't', ...d2, pub: 10, del: 950, drop: 30, mode: 'R' }, { mode: 'R' });
  assert.equal(m2.tone.level, 'warn');
  assert.equal(frameTone(30, 0, 0).level, 'bad'); // 对照：分母确为 0 才 bad
  assert.equal(frameTone(30, 0, 0, { denominatorUnknown: true }).level, 'warn');
  // 全重启 cum 去重：模型段里只有一个累计口径，无「累计 pub/del」重复段
  const d3 = frameDelta({ pub: 1000, del: 900, drop: 5 }, { pub: 10, del: 9, drop: 0 });
  assert.equal(d3.fullReset, true);
  const m3 = frameLineModel({ ts: 't', ...d3, pub: 10, del: 9, drop: 0, mode: 'R' }, { mode: 'R' });
  assert.equal(m3.segs.filter(sg => sg.text.includes('累计')).length, 1);
  assert.ok(!m3.segs.some(sg => /^累计 \d+\/\d+$/.test(sg.text)));
});
t('R9 C2③ 静默合并计数不复读累计/延迟、稀疏占位、Δ追赶', () => {
  const m = frameLineModel({ ts: 't', silent: true, silentCount: 7, silentSec: 35, pub: 100, del: 90, lat: 5000 }, null);
  assert.equal(m.segs.length, 2);
  assert.match(m.segs[1].text, /静默 ×7 · 35s/);
  assert.ok(!m.segs.some(sg => sg.text.includes('累计') || sg.text.includes('延')));
  const collapsed = collapseSilentFrames([
    { silent: true, silentCount: 3 }, { silent: true, silentCount: 2 },
    { silent: false }, { silent: true, silentCount: 1 },
  ]);
  assert.equal(collapsed.length, 3);
  assert.equal(collapsed[0].silentCount, 3);
  assert.match(frameSparseNote(2), /目前只有 2 条记录/); // R11 去黑话文案
  assert.match(frameSparseNote(9), /目前只有 9 条记录/); // R10 阈值放宽到 12
  assert.doesNotMatch(frameSparseNote(2), /心跳|计数器|合并计数/);
  assert.equal(frameSparseNote(13), '');
  assert.equal(frameIntervalNote(3), '');
  assert.match(frameIntervalNote(42), /长间隔追赶/);
  assert.match(frameIntervalNote(9.8), /长间隔追赶/); // 实拍 Δ9.8s 增量异常大须标注
});
t('R9 C3①③④ 筛选禁用展开全部、话题总频标注、g.active 口径、组内失活置顶', () => {
  assert.equal(matrixExpandAllAllowed('all'), true);
  assert.equal(matrixExpandAllAllowed('inactive'), false);
  const total = freqLabel({ role: 'pub', freq: 20, freqFromTopic: true, freqTopicTotal: true, freqPubCount: 3, freqSources: ['n1'] });
  assert.match(total.text, /^† 20\.0 Hz/); // R10 † 标记行内，口径上表头/图例/title
  assert.equal(total.kind, 'total');
  assert.match(total.title, /3 个发布端/);
  const remote = freqLabel({ role: 'pub', freq: 20, freqFromTopic: true, freqSameSource: false, freqSources: ['remote'] });
  assert.match(remote.text, /^†/); // 同源不命中如实标总频
  assert.equal(freqLabel({ role: 'pub', freq: 20, freqFromTopic: true, freqSameSource: true }).text, '20.0 Hz');
  const g = groupEndpoints([
    { node: 'n1', topic: 'a/active', role: 'pub', freq: 10 },
    { node: 'n1', topic: 'z/dead', role: 'pub', freq: 0 },
    { node: 'n1', topic: 'm/sub', role: 'sub', freq: 10 }, // 订阅有 freq 不算 active
  ], null);
  assert.equal(g[0].endpoints[0].topic, 'z/dead'); // 组内失活置顶
  assert.equal(g[0].active, 1); assert.equal(g[0].inactive, 1);
});
t('R9 C4①②③ 选择器解析/切窗保留/tooltip 口径/avg 按 del 加权', () => {
  assert.deepEqual(resolveChartTopic('a/b', ['a/b', 'c']), { topic: 'a/b', missing: false, fallback: false });
  const gone = resolveChartTopic('a/b', ['c']);
  assert.equal(gone.fallback, true); assert.equal(gone.topic, ''); assert.equal(gone.gone, 'a/b');
  assert.equal(resolveChartTopic('a/b', []).pending, true); // 无数据不回落
  const pts = [{ v: 1, t: 0 }, { v: 2, t: 30000 }, { v: 3, t: 60000 }];
  assert.deepEqual(pruneHistoryForWindow(pts, 30).map(d => d.t), [30000, 60000]); // 缩窗 prune 保留
  assert.deepEqual(pruneHistoryForWindow(pts, 300).map(d => d.t), [0, 30000, 60000]); // 扩窗全保留
  // R14 stale 年龄墙钟口径：最后采样 60000、墙钟已过 10 分钟，
  // 年龄报距现在真实值（分/时格式），末点明示最后采样点不冻结成 1s
  assert.equal(tooltipAgeLabel(30000, 60000, 660000, true), '最后采样前 10分30秒');
  assert.equal(tooltipAgeLabel(60000, 60000, 660000, true), '最后采样点 · 10分前');
  assert.equal(tooltipAgeLabel(60000, 60000, 60000, true), '最后采样点');
  assert.equal(tooltipAgeLabel(57000, 60000, 60000, false), '3s 前');
  // avg 按 del 加权非 pub：pub 权重会得 (1000*900+3000*100)/1000=1200
  const agg = aggregateTopicSamples([
    { source: 'a', pub: 900, del: 100, lat_us: 1000, p99_us: 2000 },
    { source: 'b', pub: 100, del: 300, lat_us: 3000, p99_us: 4000 },
  ]);
  assert.equal(agg.lat_us, 2500);
  // latW=0 不吞真实值：ts[0] lat=0、另一源有真实延迟
  const agg0 = aggregateTopicSamples([
    { source: 'a', pub: 100, del: 0, lat_us: 0, p99_us: 0 },
    { source: 'b', pub: 100, del: 0, lat_us: 5000, p99_us: 9000 },
  ]);
  assert.equal(agg0.lat_us, 5000);
});
t('R9 C4②③ 中位标签避曲线、量程 nice 细档顶空收窄', () => {
  const y = placeMedianLabel(100, null, 36, 200, 98); // 曲线末端撞标签
  assert.ok(Math.abs(y - 98) >= 13, 'y=' + y);
  assert.equal(placeMedianLabel(120, 60, 36, 200, 180), 117); // 不撞不乱动
  // norm=2.6 旧档跳 5（顶空近半），细档取 3
  const s = chartScale([...Array(40).fill(80), ...Array(20).fill(208)], []); // p90*1.25=260
  assert.equal(s.max, 300);
  const s2 = chartScale([...Array(40).fill(300), ...Array(20).fill(486)], []); // 607.5 -> 800（旧 1000）
  assert.equal(s2.max, 800);
  assert.equal(s2.clipped, 0);
});
console.log(`flowboard_analyze R9: ${pass} pass / 0 fail`);

// ── R10 回归 ──
t('R10 C3 硬伤探针：死端点+话题总频回填不计 active、不从失活筛选消失', () => {
  // 同话题两发布端：alive 自带频率、dead 无频率；metrics.topics 总频 60
  // 来源与进程名不对齐（远程 source），回填走非同源总频路径。
  // R11 改走 annotateEndpointFreq 统一入口（与 app 同一份逻辑，不抄副本）。
  const idx = buildFreqIndex([{ topic: 'x/y', source: 'remote-bus', freq: 60 }]);
  const eps = annotateEndpointFreq([
    { node: 'dead-node', topic: 'x/y', role: 'pub', freq: 0 },
    { node: 'alive-node', topic: 'x/y', role: 'pub', freq: 60 },
    { node: 'zero-node', topic: 'gone', role: 'pub', freq: 0 },
  ], idx);
  const [dead, alive, zero] = eps;
  assert.equal(dead.freq, 60); // 回填值在
  assert.equal(dead.freqTopicTotal, true);
  assert.equal(endpointState(dead), 'unknown-pub'); // 不冒充活跃
  assert.equal(endpointState(alive), 'active');
  assert.equal(endpointState(zero), 'inactive-pub');
  assert.equal(freqIsOwn(dead), false); assert.equal(isTopicTotalBackfill(dead), true);
  assert.equal(endpointStateLabel(dead).text, '活跃未知'); // R11 状态列不复读图例
  const sum = summarizeEndpoints(eps);
  assert.equal(sum.active, 1); assert.equal(sum.unknownActive, 1); assert.equal(sum.inactive, 1);
  assert.equal(sum.active + sum.unknownActive + sum.inactive, sum.pub + sum.pubsub); // 账目闭合
  // 失活筛选含活跃未知（死端点不消失）；unknown 单列；active 只自身
  assert.deepEqual(filterEndpoints(eps, 'inactive').map(e => e.node), ['dead-node', 'zero-node']);
  assert.deepEqual(filterEndpoints(eps, 'unknown').map(e => e.node), ['dead-node']);
  assert.deepEqual(filterEndpoints(eps, 'active').map(e => e.node), ['alive-node']);
  const g = groupEndpoints(eps, null);
  const gd = g.find(x => x.node === 'dead-node');
  assert.equal(gd.active, 0); assert.equal(gd.unknownActive, 1); assert.equal(gd.inactive, 0);
  assert.match(fmtGroupHeader(gd, 'all'), /活跃未知 1\/1/);
  assert.match(fmtGroupHeader(gd, 'inactive', { endpoints: 3, pub: 1, inactive: 0, unknownActive: 1 }), /1\/3 端点（筛选后）/);
  const fl = freqLabel(dead);
  assert.equal(fl.kind, 'total'); assert.match(fl.text, /^† 60.0 Hz/);
  // 同源回填且同节点单发布端=自身频率：freqTopicTotal 不置位、计 active
  const idx2 = buildFreqIndex([{ topic: 'x/y', source: 'solo-node', freq: 60 }]);
  const [own] = annotateEndpointFreq([{ node: 'solo-node', topic: 'x/y', role: 'pub', freq: 0 }], idx2);
  assert.equal(own.freqSameSource, true); assert.equal(own.freqNodePubCount, 1);
  assert.equal(own.freqTopicTotal, false);
  assert.equal(endpointState(own), 'active');
  assert.equal(freqLabel(own).text, '60.0 Hz'); assert.equal(freqLabel(own).kind, 'own');
});
t('R10 C2 字符串计数器 num 钳制不负增量、Δ 观测间隔、同值重启合并', () => {
  const d = frameDelta({ pub: '100', del: '90', drop: '5' }, { pub: '90', del: '120', drop: '5' });
  assert.equal(d.dPub, 0); // 旧字符串比较算出 -10
  assert.equal(d.dDel, 30); assert.deepEqual(d.resetCounters, ['pub']);
  assert.ok(frameDelta({ pub: '9', del: 0, drop: 0 }, { pub: '100', del: 0, drop: 0 }).dPub === 91);
  // 静默观测每秒刷新：心跳后 0.2s 首帧 Δ=0.2 不误标长间隔
  assert.equal(frameIntervalSec(10000, 10200), 0.2);
  assert.equal(frameIntervalNote(frameIntervalSec(10000, 10200)), '');
  assert.equal(frameIntervalSec(0, 10000), 0);
  const r1 = { fullReset: true, pub: 27000, del: 168000, drop: 15 };
  const r2 = { fullReset: true, pub: 27000, del: 168000, drop: 15 };
  assert.equal(isSameRestartFrame(r1, r2), true);
  assert.equal(isSameRestartFrame(r1, { ...r2, pub: 27001 }), false);
  const collapsed = collapseRepeatedFrames([
    { ...r1, ts: 'c' }, { ...r2, ts: 'b' }, { silent: true, silentCount: 2 },
    { ...r1, ts: 'a' }, { silent: false, ts: 'n' },
  ]);
  assert.equal(collapsed.length, 4); // 连续同值重启折一、非连续保留
  assert.equal(collapsed[0].repeatCount, 2);
  assert.match(frameLineModel({ ts: 't', ...r1, repeatCount: 3, mode: 'R' }, null).segs[1].text, /×3（同值合并）/);
  assert.match(frameLineModel({ ts: 't', ...r1, restartSameCount: 2, mode: 'R' }, null).segs[1].text, /同值×2/);
  // 重复重建不重复累计（克隆计数）
  const frames = [{ ...r1 }, { ...r2 }];
  assert.equal(collapseRepeatedFrames(frames)[0].repeatCount, 2);
  assert.equal(collapseRepeatedFrames(frames)[0].repeatCount, 2);
});
t('R10 C4 首点假零 null、轴刻度、prune 边角', () => {
  assert.equal(counterRateOrNull(-1, 1000, 1), null); // 首点不报 0
  assert.equal(counterRateOrNull(1000, 50, 1), null); // 重启首帧未知
  assert.equal(counterRateOrNull(100, 250, 1), 150);
  assert.equal(counterRateOrNull(100, 100, 1), 0); // 真零流量报 0
  assert.equal(fmtMsValue(112.5), '112.5');
  const pts = [{ v: 1, t: 0 }, { v: 2 }, { v: 3, t: 60000 }, { v: 4, t: 999999 }];
  assert.deepEqual(pruneWindowPoints(pts, 60000, 60).map(d => d.t), [0, 60000]); // 无t/未来点剪、左缘保留
  assert.equal(pruneWindowPoints(pts, 0, 60).length, 4); // end 无效不误杀
  assert.deepEqual(pruneHistoryForWindow([{ v: 1, t: 0 }, { v: 2, t: 60000 }, { v: null, gap: true }], 30).map(d => d.t), [60000]);
});
t('R10 C1 sortTopics deadline 按率 + pub/drop 全序 tiebreak', () => {
  const big = { topic: 'big', pub: 100000, del: 100000, subs: 1, freq: 10, deadline_violations: 100, drop: 0 };
  const small = { topic: 'small', pub: 100, del: 100, subs: 1, freq: 10, deadline_violations: 5, drop: 0 };
  // 两者皆 bad（deadline 率 >1%）；按率 small 5% 在 big 0.1% 前，旧按计数 big 在前
  assert.deepEqual(sortTopics([big, small]).map(x => x.topic), ['small', 'big']);
  const a = { topic: 'same', source: 's', pub: 200, del: 200, subs: 1, freq: 10, drop: 0 };
  const b = { topic: 'same', source: 's', pub: 100, del: 100, subs: 1, freq: 10, drop: 0 };
  assert.deepEqual(sortTopics([b, a]).map(x => x.pub), [200, 100]);
  assert.deepEqual(sortTopics([a, b]).map(x => x.pub), [200, 100]); // 翻转不变
});
console.log(`flowboard_analyze R10: ${pass} pass / 0 fail`);

// ── R11 回归 ──
t('R11 C3 同节点同话题多发布端同源回填降 unknown-pub（死/活不可区分）', () => {
  // 同一进程两个发布端发同一话题（一死一活，端点表均无频率），
  // metrics 同源总频 60 只标识到进程：两端点共用总频，谁在发不可知，
  // 必须双双降活跃未知、不计 active（旧实现同源即自身，双双冒充活跃）。
  const idx = buildFreqIndex([
    { topic: 'x/y', source: 'dual-node', freq: 60 },
    { topic: 'x/z', source: 'dual-node', freq: 20 },
    { topic: 'x/w', source: 'other-node', freq: 30 },
  ]);
  const eps = annotateEndpointFreq([
    { node: 'dual-node', topic: 'x/y', role: 'pub', freq: 0 },   // 死（不可知）
    { node: 'dual-node', topic: 'x/y', role: 'pub', freq: 0 },   // 活（不可知）
    { node: 'dual-node', topic: 'x/z', role: 'pub', freq: 0 },   // 同节点单发布端对照
    { node: 'other-node', topic: 'x/w', role: 'pub', freq: 0 },  // 异节点同源对照
    { node: 'dual-node', topic: 'x/y', role: 'sub', freq: 0 },   // 订阅端不回填
  ], idx);
  const [dead, alive, solo, other, sub] = eps;
  for (const e of [dead, alive]) {
    assert.equal(e.freq, 60); assert.equal(e.freqSameSource, true);
    assert.equal(e.freqNodePubCount, 2); assert.equal(e.freqTopicTotal, true);
    assert.equal(endpointState(e), 'unknown-pub');
    assert.equal(freqIsOwn(e), false); assert.equal(isTopicTotalBackfill(e), true);
    assert.equal(freqLabel(e).kind, 'total');
    assert.match(freqLabel(e).title, /同节点 2 个发布端共用同源总频/);
  }
  assert.equal(endpointState(solo), 'active'); assert.equal(solo.freqTopicTotal, false);
  assert.equal(endpointState(other), 'active');
  assert.equal(endpointState(sub), 'sub-nofreq'); assert.equal(sub.freq, 0);
  const sum = summarizeEndpoints(eps);
  assert.equal(sum.active, 2); assert.equal(sum.unknownActive, 2); assert.equal(sum.inactive, 0);
  assert.equal(sum.active + sum.unknownActive + sum.inactive, sum.pub + sum.pubsub);
  // 失活筛选含同节点未知端点（死端点不消失）；active 筛选不含它们
  assert.equal(filterEndpoints(eps, 'inactive').length, 2);
  assert.deepEqual(filterEndpoints(eps, 'active').map(e => e.topic), ['x/z', 'x/w']);
  const g = groupEndpoints(eps, null).find(x => x.node === 'dual-node');
  assert.equal(g.active, 1); assert.equal(g.unknownActive, 2);
  // 原对象不被污染（副本标注）
  const raw = [{ node: 'dual-node', topic: 'x/y', role: 'pub', freq: 0 }];
  annotateEndpointFreq(raw, idx);
  assert.equal(raw[0].freq, 0); assert.equal(raw[0].freqTopicTotal, undefined);
  // 签名含 freqNodePubCount：同节点发布端数变化必重绘
  assert.notEqual(matrixSignature([dead], 'all', {}, 'live'),
    matrixSignature([{ ...dead, freqNodePubCount: 1 }], 'all', {}, 'live'));
});
t('R11 C2 stale/断连冻结帧不刷新观测时刻，恢复帧标长间隔/Δ未知', () => {
  assert.equal(isFrozenFreshness('stale'), true);
  assert.equal(isFrozenFreshness('disconnected'), true);
  assert.equal(isFrozenFreshness('live'), false);
  assert.equal(isFrozenFreshness('demo'), false);
  // 序列：live t=0 观测 → stale 冻结 t=1s..60s 每秒观测 → live 恢复 t=61s
  let observed = frameObservedMsAfter(0, 0, 'live'); // 首观测 t=0 以 1ms 代表
  observed = frameObservedMsAfter(observed, 1000, 'live');
  assert.equal(observed, 1000);
  let wasFrozen = false;
  for (let t = 2000; t <= 61000; t += 1000) {
    observed = frameObservedMsAfter(observed, t, 'stale'); // 冻结帧不刷新
    wasFrozen = true;
  }
  assert.equal(observed, 1000); // 停在冻结前最后 live 观测
  const rec = frameIntervalState(observed, 62000, wasFrozen);
  assert.equal(rec.sec, 61); assert.equal(rec.unknown, false);
  assert.match(frameIntervalNote(rec.sec, rec.unknown), /Δ61\.0s 长间隔追赶/);
  // 断连同口径
  assert.equal(frameObservedMsAfter(5000, 99000, 'disconnected'), 5000);
  // 页面在冻结态打开（无 live 基线）恢复：Δ 未知明示中断期间累计
  let obs2 = 0;
  for (let t = 1000; t <= 30000; t += 1000) obs2 = frameObservedMsAfter(obs2, t, 'stale');
  assert.equal(obs2, 0);
  const rec2 = frameIntervalState(obs2, 31000, true);
  assert.equal(rec2.unknown, true);
  assert.match(frameIntervalNote(rec2.sec, rec2.unknown), /Δ未知 · 中断期间累计/);
  // live 静默观测仍刷新（R10 不回退）：心跳后 0.2s 首帧不误标
  const obs3 = frameObservedMsAfter(10000, 15000, 'live');
  assert.equal(frameIntervalState(obs3, 15200, false).sec, 0.2);
  assert.equal(frameIntervalNote(0.2, false), '');
});
t('R11 顺手：C1 tiebreak lat/p99/subs、C4 counterRate 字符串钳制、C4 稀疏文案宽度', () => {
  const base = { topic: 'same', source: 's', pub: 100, del: 100, subs: 1, freq: 10, drop: 0, deadline_violations: 0 };
  const hiLat = { ...base, lat_us: 5000, p99_us: 9000 };
  const loLat = { ...base, lat_us: 1000, p99_us: 9000 };
  assert.deepEqual(sortTopics([loLat, hiLat]).map(x => x.lat_us), [5000, 1000]);
  assert.deepEqual(sortTopics([hiLat, loLat]).map(x => x.lat_us), [5000, 1000]); // 翻转不变
  const hiP99 = { ...base, lat_us: 1000, p99_us: 20000 };
  assert.deepEqual(sortTopics([loLat, hiP99]).map(x => x.p99_us), [20000, 9000]);
  // subs tiebreak 隔离构造：pub=0 时投递率同为 null、风险同级、计数/
  // lat/p99 全同，只剩 subs 定序（多订阅在前，缺失按 -1 排后）
  const manySubs = { ...base, pub: 0, del: 0, lat_us: 1000, p99_us: 9000, subs: 5 };
  const fewSubs = { ...base, pub: 0, del: 0, lat_us: 1000, p99_us: 9000, subs: 1 };
  assert.equal(sortTopics([fewSubs, manySubs])[0].subs, 5);
  assert.equal(sortTopics([manySubs, fewSubs])[0].subs, 5); // 翻转不变
  const noSubs = { ...base, pub: 0, del: 0, lat_us: 1000, p99_us: 9000, subs: undefined };
  assert.equal(sortTopics([noSubs, fewSubs])[0].subs, 1);
  // counterRate 字符串计数器：旧 '90'<'100' 字典序假、算出负速率
  assert.equal(counterRate('100', '90', 1), 0);
  assert.equal(counterRate('100', '250', 1), 150);
  assert.equal(counterRate('9', '100', 1), 91);
  assert.equal(counterRateOrNull('100', '90', 1), null);
  assert.ok(counterRate('x', 'y', 1) >= 0);
  // 稀疏文案按绘图区宽度收短，窄图不溢出
  assert.match(sparseChartNote(3, 400), /继续采样后显示趋势/);
  assert.equal(sparseChartNote(3, 220), '采样不足 · 3 个采样点');
  assert.equal(sparseChartNote(1, 120), '采样不足 · 1 点');
});
console.log(`flowboard_analyze R11: ${pass} pass / 0 fail`);

t('R11 C4 tooltip 位置钳制不被 chart-box 裁右缘', () => {
  // 采样点贴右缘、tooltip 宽 150：翻到点左侧，右缘在盒内
  const p1 = chartTooltipPos(440, 100, 510, 260, 150, 54);
  assert.ok(p1.left + 150 <= 510 - 4, JSON.stringify(p1));
  assert.equal(p1.left, 440 - 150 - 10);
  const p2 = chartTooltipPos(100, 100, 510, 260, 150, 54);
  assert.equal(p2.left, 110); // 左侧放得下不翻
  const p3 = chartTooltipPos(10, 250, 300, 200, 280, 60);
  assert.ok(p3.left >= 4 && p3.left + 280 <= 300 - 4 + 280 - 280 + 16); // 超宽钳左缘
  assert.ok(p3.top + 60 <= 200 - 4);
});
console.log(`flowboard_analyze R11b: ${pass} pass / 0 fail`);

// ── R12 回归 ──
t('R12 C4 重启累计跳变帧作 gap 不入图，大字口径标注', () => {
  // 实测复现口径：常态中位 769 msg/s，重启后累计整段重报单帧增量 128,298
  const hist = [750, 769, 800, 760, 780, 790];
  const jump = counterRateSample(1000, 1000 + 128298, 1, hist, 0);
  assert.equal(jump.rate, null); // gap/null 不入图，不撑爆量程
  assert.equal(jump.jump, true);
  assert.equal(jump.rawRate, 128298);
  assert.equal(jump.pendingJumpRate, 128298);
  // 下一帧增量回到常态：一次性跳变坐实，常态速率正常入图
  const next = counterRateSample(129298, 129298 + 769, 1, hist, jump.pendingJumpRate);
  assert.equal(next.rate, 769); assert.equal(next.jump, false);
  assert.equal(next.pendingJumpRate, 0);
  // 投递侧同口径：中位 5130，跳变增量 ~85 万
  const delJump = counterRateSample(5000, 5000 + 855000, 1, [5000, 5130, 5200, 5100], 0);
  assert.equal(delJump.rate, null); assert.equal(delJump.jump, true);
  // 连续性互证：速率 5 倍中位（未到 8 倍）但增量 > prev 累计本身
  const cont = counterRateSample(100, 100 + 769 * 5, 1, hist, 0);
  assert.equal(cont.jump, true); assert.equal(cont.rate, null);
  // 大字标注口径：最新点跳变时显最后真实值+标注，历史跳变计数明示
  const note = chartJumpNote([{ v: 769 }, { v: null, jump: true }]);
  assert.equal(note.count, 1); assert.equal(note.latestJump, true);
  assert.match(note.text, /计数器跳变已忽略/);
  assert.equal(chartJumpNote([{ v: 769 }]).text, '');
  assert.equal(chartJumpNote([{ v: null, jump: true }, { v: 770 }]).latestJump, false);
});
t('R12 C4 正常高流量不误杀（持续高位/爬坡/新 regime 持续确认）', () => {
  // 持续高流量：历史中位本身 12 万，128,298 是常态不跳变
  const hi = counterRateSample(1000000, 1000000 + 128298, 1,
    [120000, 125000, 128000, 122000, 126000], 0);
  assert.equal(hi.rate, 128298); assert.equal(hi.jump, false);
  // 爬坡 3 倍中位不触发；增量<prev 累计时 5 倍亦不触发（须 8 倍）
  const hist = [750, 769, 800, 760, 780, 790];
  assert.equal(counterRateSample(100000, 100000 + 769 * 3, 1, hist, 0).jump, false);
  assert.equal(counterRateSample(100000, 100000 + 769 * 5, 1, hist, 0).jump, false);
  // 开机初期增量>prev 累计但速率常态：连续性单独不判跳变
  assert.equal(counterRateSample(100, 100 + 769, 1, hist, 0).rate, 769);
  // 突发新 regime：首帧超 8 倍作 gap 待确认，次帧同量级持续则接受
  const first = counterRateSample(100000, 100000 + 20000, 1, hist, 0);
  assert.equal(first.jump, true); assert.equal(first.rate, null);
  const second = counterRateSample(120000, 120000 + 21000, 1, hist, first.pendingJumpRate);
  assert.equal(second.rate, 21000); assert.equal(second.jump, false);
  assert.equal(second.regimeAccepted, true);
  // 回退=重启与帧监控同口径 gap；elapsed=0 不编造速率
  assert.equal(counterRateSample(1000, 50, 1, hist, 0).rate, null);
  assert.equal(counterRateSample(1000, 2000, 0, hist, 0).rate, null);
  assert.equal(counterRateOrNull(100, 250, 0), null);
  assert.equal(counterRate(100, 250, 0), 0);
  assert.equal(counterRate(100, 250, -1), 0);
});
t('R12 C4 小样本单峰不独占量程，▲裁剪标注可达', () => {
  // R11 硬伤复现：7 采样中位 769 + 单峰 128,298，旧量程 200k 曲线贴地
  const s = chartScale([750, 769, 800, 760, 780, 790, 128298], []);
  assert.ok(s.max <= 2000, 'max=' + s.max);
  assert.equal(s.clipped, 1); // 裁剪标注真实触发路径可达
  assert.equal(s.peak, 128298);
  const sd = chartScale([5000, 5130, 5200, 5100, 5150, 5050, 855000], []);
  assert.ok(sd.max <= 20000, 'del max=' + sd.max);
  assert.equal(sd.clipped, 1);
  // 小样本持续高位不误裁：去峰后仍高位
  const sustained = chartScale([9000, 9100, 8900, 9050, 8950], []);
  assert.ok(sustained.max >= 9100); assert.equal(sustained.clipped, 0);
  // 小样本常态不裁剪；单点/两点旧口径不回退
  assert.equal(chartScale([769, 780, 760], []).clipped, 0);
  assert.ok(chartScale([94], []).max >= 94);
  assert.ok(chartScale([10, 20], [28.313]).max >= 20);
  // 零流量占多数小样本：非零中位定量程不贴地
  assert.ok(chartScale([0, 0, 0, 486], []).max >= 486);
});
t('R12 顺手：annotate 幂等 / unknown 冻结观测', () => {
  const idx = buildFreqIndex([{ topic: 'x/y', source: 'other', freq: 60 }]);
  const raw = [
    { node: 'dead-node', topic: 'x/y', role: 'pub', freq: 0 },
    { node: 'own-node', topic: 'x/z', role: 'pub', freq: 25 },
  ];
  const once = annotateEndpointFreq(raw, idx);
  assert.equal(endpointState(once[0]), 'unknown-pub');
  // 已标注副本再标注：回填总频先清再回填，不冒充自身活跃
  const twice = annotateEndpointFreq(once, idx);
  assert.equal(twice[0].freq, 60);
  assert.equal(twice[0].freqFromTopic, true);
  assert.equal(endpointState(twice[0]), 'unknown-pub');
  assert.equal(freqIsOwn(twice[0]), false);
  // 自身频率二轮标注不被清
  assert.equal(twice[1].freq, 25);
  assert.equal(endpointState(twice[1]), 'active');
  // unknown 冻结观测时刻，与 stale/断连同口径
  assert.equal(isFrozenFreshness('unknown'), true);
  assert.equal(frameObservedMsAfter(5000, 99000, 'unknown'), 5000);
  let obs = 0;
  for (let t = 1000; t <= 30000; t += 1000) obs = frameObservedMsAfter(obs, t, 'unknown');
  assert.equal(obs, 0); // unknown 态打开无基线，恢复 Δ 未知不冒充一帧
  assert.equal(frameIntervalState(obs, 31000, true).unknown, true);
});
console.log(`flowboard_analyze R12: ${pass} pass / 0 fail`);

// ── R13 回归（C4 两席探针：持续 regime 交替 gap / baseline=0 假速率 / 大字年龄）──
// 模拟真实 charts 喂法：prev 计数器逐帧推进、history 为已入图点速率
// （gap 点 v=null）、jumpState 原样回传，elapsed=1s。
function simulateRates(initialHist, rates, startCounter) {
  let prev = startCounter == null ? 100000 : startCounter;
  let hist = (initialHist || []).slice();
  let state = { pending: 0, regime: false };
  const out = [];
  for (const r of rates) {
    const cur = prev + r;
    const res = counterRateSample(prev, cur, 1, hist, state);
    out.push(res);
    hist.push(res.rate); // gap=null 入图，与 charts push {v:null} 同口径
    state = res.jumpState;
    prev = cur;
  }
  return { out, hist, state };
}
t('R13 C4 持续新 regime 30 帧只损首帧、无交替 gap、跳变计数不累积', () => {
  const hist = [750, 769, 800, 760, 780, 790];
  const { out, state } = simulateRates(hist, Array(30).fill(20000));
  const gaps = out.filter(r => r.rate == null);
  assert.equal(gaps.length, 1, 'gaps=' + gaps.length); // 只损首帧
  assert.equal(out[0].jump, true);
  assert.ok(out.slice(1).every(r => r.rate === 20000 && !r.jump));
  assert.equal(out.filter(r => r.jump).length, 1); // 跳变计数不累积误报
  assert.equal(out[1].regimeAccepted, true);
  assert.ok(out[2].regimeActive); // 坐实后保持接受态（旧实现此帧交替 gap）
  // R14：历史中位追上后 20000 成常态，记忆带随同量级常态帧刷新
  // 保留（接受不依赖它）；持续回落常态超记忆窗后带过期自动清除
  assert.equal(state.regime, true);
  const cleared = simulateRates(hist, [...Array(30).fill(20000), ...Array(9).fill(769)]);
  assert.equal(cleared.state.pending, 0); assert.equal(cleared.state.regime, false);
  assert.deepEqual(cleared.state.memory, []);
  // R14 dip 迟滞：regime 中途单帧回落 769 不清态，回升直接接受
  // （R13 口径此帧 gap 重新确认，即工程席必须改的单帧 dip 清 regime）
  const seq = simulateRates(hist, [20000, 20000, 20000, 769, 20000, 20000]);
  assert.deepEqual(seq.out.map(r => r.rate), [null, 20000, 20000, 769, 20000, 20000]);
  // regime 阶梯下行（仍超历史阈值）接受不 gap，基线下移
  const down = simulateRates(hist, [40000, 40000, 10000, 10000, 10000]);
  assert.deepEqual(down.out.map(r => r.rate), [null, 40000, 10000, 10000, 10000]);
});
t('R13 C4 爬坡 ×3/帧无隔帧 gap', () => {
  const hist = [750, 769, 800, 760, 780, 790];
  // 常态起爬：2307(3×) 接受，6921 超 8×中位首帧 gap 待确认，
  // 其后每帧 ×3 都在 regime 基线 4 倍带内接受，不隔帧 gap
  const ramp = simulateRates(hist, [2307, 6921, 20763, 62289, 186867, 560601]);
  assert.equal(ramp.out.filter(r => r.rate == null).length, 1);
  assert.deepEqual(ramp.out.map(r => r.rate), [2307, null, 20763, 62289, 186867, 560601]);
  // 高位起爬同理只损首帧
  const ramp2 = simulateRates(hist, [20000, 60000, 180000, 540000]);
  assert.deepEqual(ramp2.out.map(r => r.rate), [null, 60000, 180000, 540000]);
});
t('R13 C4 baseline=0/无历史假速率不裸显（零流量→跳变/头两帧/零占多数）', () => {
  // 零流量后累计跳变：prev 累计大、连续性未破也走 pending，大字不裸显
  const zj = simulateRates([0, 0, 0, 0], [128298, 769, 769], 500000);
  assert.equal(zj.out[0].rate, null); assert.equal(zj.out[0].unconfirmed, true);
  assert.equal(zj.out[1].rate, null); // 回落常态首帧待确认（非同量级）
  assert.equal(zj.out[2].rate, 769); // 确认后常态入图，假速率永不入图
  assert.ok(!zj.hist.includes(128298));
  // 零流量后持续高位：首帧损、次帧 regime 接受
  const zh = simulateRates([0, 0, 0], [20000, 20000, 20000], 500000);
  assert.deepEqual(zh.out.map(r => r.rate), [null, 20000, 20000]);
  // 零流量后常态恢复：待确认损一帧且不计跳变（不误报重启）
  const zn = simulateRates([0, 0, 0, 0], [769, 769, 769], 500000);
  assert.deepEqual(zn.out.map(r => r.rate), [null, 769, 769]);
  assert.equal(zn.out[0].jump, false); assert.equal(zn.out[0].unconfirmed, true);
  assert.equal(chartJumpNote([{ v: 0 }, { v: null, unconfirmed: true }]).count, 0);
  assert.equal(chartJumpNote([{ v: 0 }, { v: null, unconfirmed: true }]).latestUnconfirmed, true);
  // 头两帧跳变：无历史，增量>prev 累计连续性破标 jump
  const head = simulateRates([], [128298, 769, 769], 50000);
  assert.equal(head.out[0].rate, null); assert.equal(head.out[0].jump, true);
  assert.ok(!head.hist.includes(128298));
  // 头帧常态：待确认损一帧，次帧接受成为基线
  const headOk = simulateRates([], [769, 769, 769], 50000);
  assert.deepEqual(headOk.out.map(r => r.rate), [null, 769, 769]);
  // 零占多数但有非零基线：baseline 取非零中位 769，跳变照判、常态照收
  const mixed = simulateRates([0, 0, 0, 769, 769], [128298], 500000);
  assert.equal(mixed.out[0].baseline, 769); assert.equal(mixed.out[0].jump, true);
  assert.equal(simulateRates([0, 0, 0, 769, 769], [769], 500000).out[0].rate, 769);
  // 间歇流量零/常态交替不误判
  const inter = simulateRates([0, 769, 0, 769, 0], [769, 0, 769], 500000);
  assert.deepEqual(inter.out.map(r => r.rate), [769, 0, 769]);
});
t('R13 C4 chartScale 双峰小样本第二道防线（n<3/双峰/零占多数）', () => {
  const two = chartScale([769, 128298], []); // n=2 单峰不独占
  assert.ok(two.max <= 2000, 'max=' + two.max); assert.equal(two.clipped, 1);
  const bimodal = chartScale([700, 700, 700, 128298, 128298], []);
  assert.ok(bimodal.max <= 2000, 'max=' + bimodal.max); assert.equal(bimodal.clipped, 2);
  const bimodal12 = chartScale([...Array(9).fill(700), ...Array(3).fill(128298)], []);
  assert.ok(bimodal12.max <= 2000, 'max=' + bimodal12.max); assert.equal(bimodal12.clipped, 3);
  const bimodal30 = chartScale([...Array(22).fill(700), ...Array(8).fill(128298)], []);
  assert.ok(bimodal30.max <= 2000, 'max=' + bimodal30.max); assert.equal(bimodal30.clipped, 8);
  const zeroBimodal = chartScale([0, 0, 700, 128298], []);
  assert.ok(zeroBimodal.max <= 2000, 'max=' + zeroBimodal.max); assert.equal(zeroBimodal.clipped, 1);
  // 多数派持续高位不误裁；单点/零后首个真实流量旧口径不回退
  const sustained = chartScale([128298, 128000, 129000], []);
  assert.ok(sustained.max >= 129000); assert.equal(sustained.clipped, 0);
  assert.ok(chartScale([94], []).max >= 94);
  assert.ok(chartScale([0, 0, 0, 486], []).max >= 486);
  assert.ok(chartScale([10, 20], [28.313]).max >= 20);
});
t('R13 C4 大字年龄：真实点距右端 >3s 标「最后真实值·Xs前」', () => {
  const pts = [{ v: 747, t: 1000 }, { v: null, jump: true, t: 13000 }];
  assert.equal(chartLatestAgeLabel(pts, 13000, 13000, false).text, '最后真实值·12s前');
  assert.equal(chartLatestAgeLabel([{ v: 747, t: 10000 }], 13000, 13000, false).text, ''); // 恰 3s 不标
  assert.equal(chartLatestAgeLabel([{ v: 747, t: 9000 }], 13000, 13000, false).text, '最后真实值·4s前');
  // live 右端取墙钟：采样停滞无新点也标年龄
  assert.equal(chartLatestAgeLabel([{ v: 747, t: 1000 }], 1000, 21000, false).text, '最后真实值·20s前');
  // R14 stale 年龄墙钟口径：陈旧大字报真实年龄分/时格式，不冻结冒充新鲜
  assert.equal(chartLatestAgeLabel([{ v: 747, t: 1000 }], 1000, 999000, true).text, '最后真实值·16分38秒前');
  assert.equal(chartLatestAgeLabel([{ v: 747, t: 1000 }], 1000, 141000, true).text, '最后真实值·2分20秒前');
  assert.equal(chartLatestAgeLabel([{ v: 747, t: 1000 }], 1000, 3661000, true).text, '最后真实值·1时1分前');
  assert.equal(chartLatestAgeLabel([], 1000, 2000, false).text, '');
  assert.equal(chartLatestAgeLabel([{ v: null, gap: true, t: 1000 }], 5000, 5000, false).text, '');
});
console.log(`flowboard_analyze R13: ${pass} pass / 0 fail`);

// ── R14 回归（C4 工程席唯一必须改：pending/regime 跨帧记忆）──
// R13 探针三场景：单 pending 槽 + 零/常态帧清态使间歇/交替流量
// 永不确认、真实数据永久抑制、跳变计数误报累积。
t('R14 C4 探针①零基线 700/0 交替：跨零帧记忆确认，700 不再永久抑制', () => {
  const rates = Array.from({ length: 60 }, (_, i) => (i % 2 === 0 ? 700 : 0)); // 30 对
  const { out, hist } = simulateRates([0, 0, 0], rates, 500000);
  assert.equal(out.filter(r => r.rate == null).length, 1); // 只损首个 700（R13 gaps=30）
  assert.equal(out[0].rate, null); assert.equal(out[0].unconfirmed, true);
  assert.equal(out.filter(r => r.rate === 700).length, 29); // 其后 700 全接受
  assert.equal(out.filter(r => r.jump).length, 0); // 无基线待确认不误报跳变
  assert.ok(hist.includes(700));
  // 零先行同口径
  const zfirst = simulateRates([0, 0, 0], [0, 700, 0, 700, 0, 700], 500000);
  assert.deepEqual(zfirst.out.map(r => r.rate), [0, null, 0, 700, 0, 700]);
});
t('R14 C4 探针②20000/200000 交替：双量级带并存，各损首现后全接受', () => {
  const hist = [750, 769, 800, 760, 780, 790];
  const rates = Array.from({ length: 60 }, (_, i) => (i % 2 === 0 ? 20000 : 200000)); // 30 对
  const { out } = simulateRates(hist, rates);
  assert.equal(out.filter(r => r.rate == null).length, 2); // 两量级各损首现（R13 全 gap）
  assert.deepEqual(out.slice(0, 4).map(r => r.rate), [null, null, 20000, 200000]);
  assert.ok(out.slice(2).every(r => r.rate != null && !r.jump));
  assert.equal(out.filter(r => r.jump).length, 2); // 跳变计数不累积误报（R13 为 60）
});
t('R14 C4 探针③9000/5000 交替 + regime 单帧 dip 迟滞不清态', () => {
  const hist = [750, 769, 800, 760, 780, 790];
  const rates = Array.from({ length: 20 }, (_, i) => (i % 2 === 0 ? 9000 : 5000));
  const { out } = simulateRates(hist, rates);
  assert.equal(out.filter(r => r.rate == null).length, 1); // 只损首个 9000（R13 反复 gap 误报）
  assert.equal(out.filter(r => r.jump).length, 1);
  assert.deepEqual(out.slice(0, 4).map(r => r.rate), [null, 5000, 9000, 5000]);
  // regime 坐实后单帧 dip 回落常态不清态，回升直接接受（R13 此帧 gap）
  const dip = simulateRates(hist, [9000, 9000, 5000, 9000, 769, 9000]);
  assert.deepEqual(dip.out.map(r => r.rate), [null, 9000, 5000, 9000, 769, 9000]);
  // dip 迟滞有界：持续常态超记忆窗（8 帧）后带过期，回升须重新确认
  const expired = simulateRates(hist, [9000, 9000, ...Array(9).fill(769), 9000, 9000]);
  assert.deepEqual(expired.out.slice(-2).map(r => r.rate), [null, 9000]);
});
t('R14 C4 假速率不借记忆确认：过期窗 + 跨帧量级带宽收紧', () => {
  const hist = [750, 769, 800, 760, 780, 790];
  // 一次性累计跳变永不入图（记忆只等重复，不替单次跳变背书）
  const once = simulateRates(hist, [128298, ...Array(12).fill(769)]);
  assert.equal(once.out.filter(r => r.rate == null).length, 1);
  assert.ok(!once.hist.includes(128298));
  // 过期：跳变后 8 帧常态，再现同量级跳变仍 gap 重新确认（旧 pending 不隔久背书）
  const stale = simulateRates(hist, [128298, ...Array(8).fill(769), 128298, 769, 769]);
  assert.equal(stale.out[9].rate, null); assert.equal(stale.out[9].jump, true);
  assert.ok(!stale.hist.includes(128298));
  // 窗内边界：7 帧常态后同量级重复确认（间歇真实流量周期 <=8 帧可达）
  const inWindow = simulateRates(hist, [20000, ...Array(7).fill(769), 20000]);
  assert.equal(inWindow.out[inWindow.out.length - 1].rate, 20000);
  // 跨帧带宽收紧 0.5–2 倍：128298 候选隔常态帧后 40000（0.31 倍）
  // 不借记忆确认，作新候选 gap；其后 40000 重复才确认
  const wide = simulateRates(hist, [128298, 769, 40000, 40000]);
  assert.deepEqual(wide.out.map(r => r.rate), [null, 769, null, 40000]);
  assert.ok(!wide.hist.includes(128298));
  // 紧邻帧量级带宽保持 0.25–4 倍（爬坡兼容不回退）
  const adjacent = simulateRates(hist, [20000, 60000]);
  assert.deepEqual(adjacent.out.map(r => r.rate), [null, 60000]);
});
console.log(`flowboard_analyze R14: ${pass} pass / 0 fail`);

// ── R15 回归（C4 工程席 3 条必须改：下行无界绕过 / dip 刷未确认带 / 5 量级挤占）──
t('R15 C4 阶梯下行新量级走 pending 确认，不首现铸确认带（真下行 matchBand 不回退）', () => {
  const hist = [750, 769, 800, 760, 780, 790]; // baseline 780，阈值 6240
  // 已确认 200000 后跌出带宽（紧邻 <0.25 倍）的新量级首现一律 gap
  // 记未确认带（R14 无界接受并铸已确认带），同量级重复才确认
  for (const x of [6300, 10000, 20000, 40000]) {
    const first = simulateRates(hist, [200000, 200000, x]);
    assert.deepEqual(first.out.map(r => r.rate), [null, 200000, null], 'x=' + x);
    assert.equal(first.out[2].jump, true, 'x=' + x);
    const bandX = first.state.memory.find(b => b.rate === x);
    assert.ok(bandX && !bandX.confirmed, 'x=' + x + ' 不许首现铸确认带');
    assert.ok(first.state.memory.some(b => b.rate === 200000 && b.confirmed), '高位带保留');
    const rep = simulateRates(hist, [200000, 200000, x, x]);
    assert.deepEqual(rep.out.map(r => r.rate), [null, 200000, null, x], 'x=' + x + ' 重复确认');
  }
  // 下行新量级确认后高低交替双带并存，不再 gap
  const alt = simulateRates(hist, [200000, 200000, 20000, 20000, 200000, 20000, 200000, 20000]);
  assert.deepEqual(alt.out.map(r => r.rate), [null, 200000, null, 20000, 200000, 20000, 200000, 20000]);
  // 真下行在 matchBand 带宽内直接接受不回退（紧邻 0.25 倍边界/带内）
  assert.deepEqual(simulateRates(hist, [200000, 200000, 50000]).out.map(r => r.rate),
    [null, 200000, 50000]);
  assert.deepEqual(simulateRates(hist, [40000, 40000, 10000, 10000]).out.map(r => r.rate),
    [null, 40000, 10000, 10000]);
});
t('R15 C4 dip 刷新只对已确认带：未确认带不被常态帧续命，按窗过期', () => {
  const hist = [750, 769, 800, 760, 780, 790];
  // 候选 12000 后每 7 帧一个 6000 常态帧（0.5 倍 dip）刷 age，
  // 70 帧后 12000 再现：R14 借未过期旧候选直接接受，R15 须 gap
  // 重新确认（6000/769 常态帧本身照常接受不误杀）
  const rates = [12000];
  for (let i = 0; i < 10; i++) rates.push(769, 769, 769, 769, 769, 769, 6000);
  rates.push(12000, 12000);
  const s = simulateRates(hist, rates);
  assert.ok(s.out.slice(1, 71).every(r => r.rate === 769 || r.rate === 6000));
  assert.equal(s.out[71].rate, null); assert.equal(s.out[71].jump, true);
  assert.equal(s.out[72].rate, 12000); // 新候选重复确认
  // 短窗同理：候选后 9 帧常态（含一个 6000 dip）带已过期清除
  const expired = simulateRates(hist, [12000, 769, 769, 769, 769, 769, 769, 6000, 769, 769]);
  assert.deepEqual(expired.state.memory, []);
  // 未确认带只认自身重复：窗内隔常态 dip 帧自身再现仍确认
  assert.deepEqual(simulateRates(hist, [12000, 6000, 12000]).out.map(r => r.rate),
    [null, 6000, 12000]);
  // 已确认带 dip 迟滞不回退：9000 确认后周期 dip（5000）跨多窗
  // 刷新，回升 9000 直接接受（9000/5000 迟滞口径不变）
  const hyst = [9000, 9000];
  for (let i = 0; i < 3; i++) hyst.push(769, 769, 769, 769, 769, 769, 5000);
  hyst.push(9000);
  const hs = simulateRates(hist, hyst);
  assert.equal(hs.out[hs.out.length - 1].rate, 9000);
  assert.equal(hs.out.filter(r => r.rate == null).length, 1); // 只损首个 9000
});
t('R15 C4 带上限 8：5 量级（及 8 量级）交替不互挤永久抑制', () => {
  // 5 量级 ×5 间隔交替（R14 封顶 4 带互相挤占，15 帧全 gap 永不确认）
  const mags5 = [100, 500, 2500, 12500, 62500];
  const s5 = simulateRates([10, 10, 10, 10], [...mags5, ...mags5, ...mags5]);
  assert.deepEqual(s5.out.slice(0, 5).map(r => r.rate), [null, null, null, null, null]);
  assert.deepEqual(s5.out.slice(5).map(r => r.rate), [...mags5, ...mags5]); // 次轮确认后全接受
  assert.equal(s5.out.filter(r => r.jump).length, 5); // 跳变计数不累积误报
  // 8 量级交替（周期=记忆窗 8 帧）同理：各损首现，次轮全确认
  const mags8 = mags5.concat([312500, 1562500, 7812500]);
  const s8 = simulateRates([10, 10, 10, 10], [...mags8, ...mags8]);
  assert.equal(s8.out.filter(r => r.rate == null).length, 8);
  assert.deepEqual(s8.out.slice(8).map(r => r.rate), mags8);
});
console.log(`flowboard_analyze R15: ${pass} pass / 0 fail`);
