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
    { dPub: 15, dDel: 11, dDrop: 2, reset: false });
  assert.deepEqual(frameDelta({ pub: 100, del: 90, drop: 5 }, { pub: 3, del: 2, drop: 0 }),
    { dPub: 0, dDel: 0, dDrop: 0, reset: true });
  assert.deepEqual(frameDelta({ pub: 1000, del: 900, drop: 5 }, { pub: 1010, del: 910, drop: 0 }),
    { dPub: 10, dDel: 10, dDrop: 0, reset: true });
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
  assert.equal(fmtAxis(2.5), '2.50');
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
  assert.deepEqual(frameDelta(null, null), {dPub:0,dDel:0,dDrop:0,reset:false});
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
  assert.equal(qosRowKey({ source: 's', topic: 'a/b' }), 's|a/b');
  assert.equal(qosRowKey({ topic: 'a/b' }), '|a/b');
  assert.equal(qosRowKey({ source: 's', topic: 'a/b' }, 1), 's|a/b#1'); // 同源同名兜底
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
  assert.deepEqual(applyOrder(['|warn-t', '|bad-t'], desired), ['|bad-t', '|warn-t']);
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
  assert.deepEqual(freqForEndpoint(idx, 'x/y', 'nodeA'), { freq: 10, multi: false, sources: ['nodeA', 'nodeB'] });
  const other = freqForEndpoint(idx, 'x/y', 'nodeC');
  assert.equal(other.freq, 30); assert.equal(other.multi, true); // max+标注
  assert.equal(buildFreqByTopic(topics)['x/y'], 30); // max 非后写覆盖
  const agg = aggregateTopicSamples([
    { source: 'nodeA', pub: 100, del: 90, lat_us: 1000, p99_us: 2000 },
    { source: 'nodeB', pub: 300, del: 300, lat_us: 2000, p99_us: 5000 },
  ]);
  assert.equal(agg.pub, 400); assert.equal(agg.del, 390);
  assert.equal(agg.lat_us, 1750); assert.equal(agg.p99_us, 5000); assert.equal(agg.multi, true);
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
