/**
 * flowboard_topology.test.mjs — F1-C1 拓扑分层布局门禁
 *
 * 只测 tools/flowboard/js/topology.js 纯逻辑（无 DOM）：
 *  1. stageOf：21 个真实节点名 + demo 名正确归层，未知进未分组
 *  2. layoutTopology：空/单/21 节点/窄容器 480px/极扁高度不溢出，
 *     同输入同输出（确定性），列序=流水线序，未分组列仅有未知时出现
 *  3. 标签截断：超长截断加 … 且 fullName 保留
 *  4. aggregateLinks：多话题按节点对聚合、自环排除、孤儿无假边、pubsub
 *  5. statusColor：五态 + 离线，stale 绝不绿
 *  6. edgePath：正向/同列/反向基本几何（起止点在 chip 缘上）
 *  7. topoSignature：alive/话题角色变化改变签名，顺序无关
 *
 * 跑法：node tests/flowboard_topology.test.mjs
 */

import {
  STAGES, stageOf, aggregateLinks, layoutTopology, truncateLabel,
  statusColor, edgePath, topoSignature,
} from '../tools/flowboard/js/topology.js';
import { ok, eq, done } from './test-utils.mjs';

console.log('=== F1-C1 拓扑分层布局门禁 ===\n');

// ── 1. stageOf ──
var REAL = {
  flowsim: 'sim', sensor_model: 'sim',
  perception: 'perception', traversability: 'perception', inference: 'perception',
  bev_detection: 'perception', lane_detection: 'perception',
  object_tracker: 'fusion', fusion: 'fusion',
  prediction: 'prediction', navigation: 'prediction',
  behavior_planner: 'decision', planning: 'decision',
  control: 'control', safety_control: 'control', tor_manager: 'control',
  data_recorder: 'platform', learner: 'platform', model_ota: 'platform',
  monitor: 'platform', odd_monitor: 'platform',
};
Object.keys(REAL).forEach(function (n) {
  eq('真实节点归层 ' + n, stageOf(n), REAL[n]);
});
var DEMO = {
  monitor: 'platform', flowsim: 'sim', sensor_sim: 'sim', perception: 'perception',
  object_tracker: 'fusion', situation: 'prediction', behavior: 'decision',
  planning: 'decision', control: 'control', safety_guard: 'control',
};
Object.keys(DEMO).forEach(function (n) {
  eq('demo 节点归层 ' + n, stageOf(n), DEMO[n]);
});
eq('未知节点进未分组', stageOf('foobar_xyz'), 'unknown');
eq('空名进未分组', stageOf(''), 'unknown');
eq('null 进未分组', stageOf(null), 'unknown');
eq('阶段共 8 列（含未分组）', STAGES.length, 8);

// ── 2. layoutTopology ──
function nodesOf(names) {
  return names.map(function (n) { return { name: n, alive: true, topics: [] }; });
}
var realNames = Object.keys(REAL);

var empty = layoutTopology([], [], 1590, 216);
eq('空数据无列', empty.columns.length, 0);
eq('空数据无 chip', empty.items.length, 0);

var single = layoutTopology(nodesOf(['planning']), [], 1590, 216);
eq('单节点一列', single.columns.length, 1);
eq('单节点一 chip', single.items.length, 1);
ok('单节点在容器内', single.items[0].x >= 0 && single.items[0].y >= 0 &&
  single.items[0].x + single.items[0].w <= 1590 &&
  single.items[0].y + single.items[0].h <= 216);

function assertInside(tag, lay, W, H) {
  var bad = lay.items.filter(function (it) {
    return it.x < 0 || it.y < 0 || it.x + it.w > W + 0.01 || it.y + it.h > H + 0.01;
  });
  eq(tag + ' 全部 chip 在容器内（溢出 ' + bad.length + '）', bad.length, 0);
}

var full = layoutTopology(nodesOf(realNames), [], 1590, 216);
eq('21 节点 7 列（无未分组）', full.columns.length, 7);
eq('列序为流水线序', full.columns.map(function (c) { return c.key; }).join(','),
  'sim,perception,fusion,prediction,decision,control,platform');
eq('21 节点全有 chip', full.items.length, 21);
assertInside('1920 宽 1590×216', full, 1590, 216);
ok('chip 高可读（≥24px）', full.chipH >= 24);

var small = layoutTopology(nodesOf(realNames), [], 874, 176);
assertInside('900×700 容器 874×176', small, 874, 176);
eq('小窗仍 7 列', small.columns.length, 7);

var narrow = layoutTopology(nodesOf(realNames), [], 480, 176);
assertInside('窄容器 480px', narrow, 480, 176);
eq('窄容器仍 7 列不消失', narrow.columns.length, 7);

var flat = layoutTopology(nodesOf(realNames), [], 1590, 80);
assertInside('极扁高度 80px', flat, 1590, 80);

var tiny = layoutTopology(nodesOf(realNames), [], 320, 60);
assertInside('极小容器 320×60', tiny, 320, 60);

// 确定性：同输入同输出
var again = layoutTopology(nodesOf(realNames), [], 1590, 216);
eq('确定性布局同输入同输出', JSON.stringify(again.items), JSON.stringify(full.items));

// 未分组列仅有未知时出现，且在最后
var withUnknown = layoutTopology(nodesOf(realNames.concat(['mystery_box'])), [], 1590, 216);
eq('有未知时 8 列', withUnknown.columns.length, 8);
eq('未分组在最后', withUnknown.columns[7].key, 'unknown');
assertInside('含未知 1590×216', withUnknown, 1590, 216);

// 列内按度降序：hub 排第一
var hubNodes = nodesOf(['perception', 'bev_detection', 'lane_detection']);
var hubLinks = [
  { source: 'bev_detection', target: 'perception', topics: ['a'], count: 1 },
  { source: 'lane_detection', target: 'perception', topics: ['b'], count: 1 },
];
var hubLay = layoutTopology(hubNodes, hubLinks, 900, 200);
var percItems = hubLay.items.filter(function (i) { return i.stage === 'perception'; })
  .sort(function (a, b) { return a.y - b.y; });
eq('列内度高者靠前', percItems[0].name, 'perception');

// ── 3. 标签截断 ──
eq('短名不截断', truncateLabel('fusion', 196), 'fusion');
var trunc = truncateLabel('behavior_planner', 70);
ok('超长截断加省略号', trunc.endsWith('…') && trunc.length < 'behavior_planner'.length);
var narrowItem = narrow.items.filter(function (i) { return i.name === 'behavior_planner'; })[0];
eq('窄容器 fullName 保留', narrowItem.fullName, 'behavior_planner');
ok('窄容器 label 已截断', narrowItem.label.endsWith('…'));
// 小窗（900×700，拓扑容器约 874 宽）两位数话题数：标签与计数不贴死。
// 几何模型（字宽取 11.5px 实测上界，略高于实现估算）：标签 x=22 起，
// m/w 10.6、i/l/j 3.4、f/t/r 4.6、余 7.0px；计数 10px mono ≤6.2px/位
// 右对齐 w-8。标签与计数间隙须 ≥6px（真机 DOM 实测另行验收）。
var smallNodes = realNames.map(function (n) {
  return { name: n, alive: true,
           topics: Array.from({ length: n === 'behavior_planner' ? 10 : 3 },
                              function (_, i) { return { topic: 't/' + i, role: 'sub' }; }) };
});
var small = layoutTopology(smallNodes, [], 874, 196);
var bp = small.items.filter(function (i) { return i.name === 'behavior_planner'; })[0];
eq('小窗 behavior_planner 显示计数', bp.showCount, true);
eq('小窗 behavior_planner 计数两位数', bp.topicCount, 10);
function labelWidthUpper(label) {
  return label.split('').reduce(function (acc, ch) {
    if (ch === 'm' || ch === 'w') return acc + 10.6;
    if (ch === 'i' || ch === 'l' || ch === 'j') return acc + 3.4;
    if (ch === 'f' || ch === 't' || ch === 'r') return acc + 4.6;
    return acc + 7.0;
  }, 0);
}
var bpGap = (bp.w - 8 - 2 * 6.2) - (22 + labelWidthUpper(bp.label));
ok('小窗标签与两位数计数间隙≥6px（模型 ' + bpGap.toFixed(1) + 'px，label=' + bp.label + '）', bpGap >= 6);
// 全部 chip 同口径不贴计数（显示计数者；含 sensor_model 这类宽字 m 名字）
ok('小窗全部 chip 标签不贴计数', small.items.every(function (i) {
  if (!i.showCount) return true;
  var d = String(i.topicCount).length;
  return (i.w - 8 - d * 6.2) - (22 + labelWidthUpper(i.label)) >= 6;
}));
// 两位数比一位数多预留：同宽下截断更短
ok('两位数计数截断更短于一位数',
   truncateLabel('behavior_planner', 117, 10).length <
   truncateLabel('behavior_planner', 117, 9).length);
eq('宽 chip 两位数计数不误截全名', truncateLabel('behavior_planner', 180, 10), 'behavior_planner');

// ── 4. aggregateLinks ──
var aggNodes = [
  { name: 'a', topics: [{ topic: 't/1', role: 'pub' }, { topic: 't/2', role: 'pub' }, { topic: 't/self', role: 'pubsub' }] },
  { name: 'b', topics: [{ topic: 't/1', role: 'sub' }, { topic: 't/2', role: 'sub' }] },
  { name: 'c', topics: [{ topic: 't/1', role: 'sub' }] },
  { name: 'orphan', topics: [{ topic: 't/nobody', role: 'pub' }] },
  { name: 'lonely', topics: [] },
];
var agg = aggregateLinks(aggNodes);
eq('聚合边数（a→b、a→c）', agg.length, 2);
var ab = agg.filter(function (l) { return l.source === 'a' && l.target === 'b'; })[0];
eq('多话题聚合 count', ab.count, 2);
eq('多话题列表', ab.topics.join(','), 't/1,t/2');
ok('自环排除', !agg.some(function (l) { return l.source === l.target; }));
ok('孤儿无假边', !agg.some(function (l) {
  return l.source === 'orphan' || l.target === 'orphan' ||
         l.source === 'lonely' || l.target === 'lonely';
}));
// pubsub 双向
var ps = aggregateLinks([
  { name: 'x', topics: [{ topic: 't/bus', role: 'pubsub' }] },
  { name: 'y', topics: [{ topic: 't/bus', role: 'pubsub' }] },
]);
eq('pubsub 双向两条边', ps.length, 2);
// caps 推导角色（无 role 字段）
var caps = aggregateLinks([
  { name: 'p', topics: [{ topic: 't/c', caps: 1 }] },
  { name: 'q', topics: [{ topic: 't/c', caps: 2 }] },
]);
eq('caps 推导 pub/sub', caps.length === 1 && caps[0].source === 'p' && caps[0].target === 'q', true);
eq('空节点无边', aggregateLinks([]).length, 0);

// ── 5. statusColor ──
eq('live 绿', statusColor(true, 'live'), '#3fb950');
eq('stale 琥珀不绿', statusColor(true, 'stale'), '#d29922');
eq('disconnected 红', statusColor(true, 'disconnected'), '#f85149');
eq('demo 紫', statusColor(true, 'demo'), '#bc8cff');
eq('unknown 灰', statusColor(true, 'unknown'), '#8b949e');
eq('无判读灰', statusColor(true, null), '#8b949e');
eq('离线恒红（live 也不绿）', statusColor(false, 'live'), '#f85149');
eq('离线恒红（stale）', statusColor(false, 'stale'), '#f85149');

// ── 6. edgePath ──
var A = { x: 0, y: 40, w: 100, h: 28, cx: 50, cy: 54 };
var B = { x: 300, y: 90, w: 100, h: 28, cx: 350, cy: 104 };
var fwd = edgePath(A, B);
eq('正向边起点在 a 右缘', fwd.sx, 100);
eq('正向边终点在 b 左缘', fwd.tx, 300);
ok('正向边路径为三次贝塞尔', /^M[\d.,-]+ C/.test(fwd.d));
var sameCol = edgePath(A, { x: 0, y: 120, w: 100, h: 28, cx: 50, cy: 134 });
eq('同列边起点在右缘', sameCol.sx, 100);
eq('同列边终点在右缘（绕行不穿中心）', sameCol.tx, 100);
ok('同列边中点在 chip 右侧', sameCol.mx > 100);
var back = edgePath(B, A);
eq('反向边起点在 a 左缘', back.sx, 300);
eq('反向边终点在 b 右缘', back.tx, 100);
ok('反向边向下绕行（中点低于两端）', back.my > Math.max(back.sy, back.ty));

// ── 7. topoSignature ──
var sigBase = [
  { name: 'a', alive: true, topics: [{ topic: 't/1', role: 'pub' }] },
  { name: 'b', alive: true, topics: [{ topic: 't/1', role: 'sub' }] },
];
eq('签名顺序无关', topoSignature(sigBase), topoSignature([sigBase[1], sigBase[0]]));
ok('alive 变化改变签名', topoSignature(sigBase) !== topoSignature([
  { name: 'a', alive: false, topics: [{ topic: 't/1', role: 'pub' }] }, sigBase[1],
]));
ok('话题角色变化改变签名', topoSignature(sigBase) !== topoSignature([
  { name: 'a', alive: true, topics: [{ topic: 't/1', role: 'sub' }] }, sigBase[1],
]));
eq('freq 抖动不改变签名', topoSignature(sigBase), topoSignature([
  { name: 'a', alive: true, topics: [{ topic: 't/1', role: 'pub', freq: 99 }] }, sigBase[1],
]));

done();
