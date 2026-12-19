// F2 分析页纯逻辑定向测试（analyze.js）
import assert from 'node:assert/strict';
import {
  fmtCount, fmtLatUs, fmtLatMs, latMsValue, fmtMsValue, fmtHz, deliveryRatio, topicRisk, sortTopics,
  summarizeTopics, summarizeEndpoints, frameSampleDecision, frameDelta,
  emptyState, chartScale, fmtAxis, counterRate,
  qosSignature, chartPrevAfterSample, buildFreqByTopic,
  frameTone, endpointState, filterEndpoints, groupEndpoints,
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
  assert.deepEqual(g.map(x => x.node), ['alpha', 'mid', 'zeta']); // 排序不改原数组
  assert.equal(eps[0].node, 'zeta');
  assert.equal(g[0].expanded, true); // 首组锚点
  assert.equal(g[1].expanded, true); // 含失活发布默认展开
  assert.equal(g[1].inactive, 1);
  assert.equal(g[2].expanded, false); // 健康组默认折叠
  const g2 = groupEndpoints(eps, { zeta: true, mid: false });
  assert.equal(g2[2].expanded, true); // 手动覆盖优先
  assert.equal(g2[1].expanded, false);
  const gp = groupEndpoints([{ node: '__proto__', topic: 't', role: 'pub', freq: 1 }], null);
  assert.equal(gp.length, 1); assert.equal(gp[0].node, '__proto__');
});
console.log(`flowboard_analyze R7: ${pass} pass / 0 fail`);
