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
  statusColor, edgePath, topoSignature, endpointRole, exportBannerLayout,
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
// 短 token 词边界（G7）：子串误判名不进层，真实名不回归（上表 21+demo 已断言）
eq('router 不进决策（route 子串）', stageOf('router'), 'unknown');
eq('quota_service 不进平台（ota 子串）', stageOf('quota_service'), 'unknown');
eq('total_station 不进平台（ota 子串）', stageOf('total_station'), 'unknown');
eq('planet 不进感知（lane 子串）', stageOf('planet'), 'unknown');
eq('modder 不进平台（odd 子串）', stageOf('modder'), 'unknown');
eq('route_planner 进决策（route 整词）', stageOf('route_planner'), 'decision');
eq('ota_manager 进平台（ota 整词）', stageOf('ota_manager'), 'platform');
eq('bev_fusion 进感知（bev 整词）', stageOf('bev_fusion'), 'perception');
eq('laneDetection 驼峰拆词进感知', stageOf('laneDetection'), 'perception');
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
// 几何模型（E3 收紧后）：标签 x=17 起、字号 10.5px（字宽取 11.5px
// 实测上界 ×10.5/11.5 缩放，略高于实现估算）；计数 10px mono
// ≤6.0px/位右对齐 w-5。标签与计数间隙须 ≥4px（真机 DOM 实测另行验收）。
var smallNodes = realNames.map(function (n) {
  return { name: n, alive: true,
           topics: Array.from({ length: n === 'behavior_planner' ? 10 : 3 },
                              function (_, i) { return { topic: 't/' + i, role: 'sub' }; }) };
});
var small = layoutTopology(smallNodes, [], 874, 196);
var bp = small.items.filter(function (i) { return i.name === 'behavior_planner'; })[0];
eq('小窗 behavior_planner 显示计数', bp.showCount, true);
eq('小窗 behavior_planner 计数两位数', bp.topicCount, 10);
function labelWidthUpper(label, fontSize) {
  var scale = (fontSize || 11.5) / 11.5;
  return Array.from(label).reduce(function (acc, ch) {
    if (ch === 'W' || ch === 'M') return acc + 11.6 * scale;
    if (ch === 'm' || ch === 'w') return acc + 10.6 * scale;
    if (ch === 'i' || ch === 'l' || ch === 'j') return acc + 3.4 * scale;
    if (ch === 'f' || ch === 't' || ch === 'r') return acc + 4.6 * scale;
    if (ch.codePointAt(0) > 127) return acc + 11.5 * scale;
    return acc + 7.0 * scale;
  }, 0);
}
eq('小窗字号降档 10.5', small.fontSize, 10.5);
var bpGap = (bp.w - 5 - 2 * 6.0) - (17 + labelWidthUpper(bp.label, small.fontSize));
ok('小窗标签与两位数计数间隙≥4px（模型 ' + bpGap.toFixed(1) + 'px，label=' + bp.label + '）', bpGap >= 4);
// E3：小窗截断 ≤2 且保留可辨识后缀（真实话题数口径另行 probe）
var smallTrunc = small.items.filter(function (i) { return i.label.endsWith('…'); });
ok('小窗截断 ≤2（实际 ' + smallTrunc.length + '：' +
   smallTrunc.map(function (i) { return i.label; }).join(',') + '）', smallTrunc.length <= 2);
// 全部 chip 同口径不贴计数（显示计数者；含 sensor_model 这类宽字 m 名字）
ok('小窗全部 chip 标签不贴计数', small.items.every(function (i) {
  if (!i.showCount) return true;
  var d = String(i.topicCount).length;
  return (i.w - 5 - d * 6.0) - (17 + labelWidthUpper(i.label, small.fontSize)) >= 4;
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

// ── 8. R1 返修：溢出指示 / demo 边 / 异常输入 / 宽字截断 ──
// G2：30 未分组 874×176 显式 +N 溢出，不静默裁切、不溢出容器
var unk30 = layoutTopology(
  Array.from({ length: 30 }, function (_, i) { return { name: 'mystery_' + i, alive: true, topics: [] }; }),
  [], 874, 176);
assertInside('30 未分组 874×176', unk30, 874, 176);
var unkOverflow = unk30.items.filter(function (i) { return i.isOverflow; });
eq('30 未分组有 1 个溢出 chip', unkOverflow.length, 1);
eq('30 未分组隐藏数显式', unk30.hiddenCount, 30 - (unk30.items.length - 1));
ok('溢出 chip 带 +N 与隐藏全名', unkOverflow[0].label.indexOf('+' + unk30.hiddenCount) === 0 &&
   unkOverflow[0].hiddenNames.length === unk30.hiddenCount);
// G2：100 节点混合不溢出、隐藏总数对账
var mixed100 = layoutTopology(
  Array.from({ length: 100 }, function (_, i) {
    return { name: realNames[i % realNames.length] + '_' + i, alive: true, topics: [] };
  }), [], 874, 176);
assertInside('100 节点 874×176', mixed100, 874, 176);
eq('100 节点可见+隐藏对账', (mixed100.items.filter(function (i) { return !i.isOverflow; }).length) + mixed100.hiddenCount, 100);
ok('100 节点有溢出指示', mixed100.items.some(function (i) { return i.isOverflow; }));
// G2：320px 8 列 chipW 服从列宽不重叠
var eightCol = layoutTopology(nodesOf(realNames.concat(['mystery_box'])), [], 320, 176);
eq('320px 8 列', eightCol.columns.length, 8);
ok('320px chipW ≤ 列宽', eightCol.items.every(function (i) {
  var col = eightCol.columns.filter(function (c) { return c.key === i.stage; })[0];
  return i.w <= col.w + 0.01;
}));
ok('320px 相邻列 chip 不重叠', eightCol.columns.every(function (c, ci) {
  if (ci === 0) return true;
  var prev = eightCol.columns[ci - 1];
  return c.x >= prev.x + prev.w - 0.01;
}));
assertInside('320px 8 列', eightCol, 320, 176);

// G1：demo 形状（显式 role，订阅端 freq=0）聚合出边，不零边
var demoNodes = [
  { name: 'monitor', topics: [{ topic: 'monitor/sysmon', role: 'pub', freq: 5 }] },
  { name: 'flowsim', topics: [{ topic: 'sim/state', role: 'pub', freq: 100 }] },
  { name: 'sensor_sim', topics: [{ topic: 'sensor/lidar', role: 'pub', freq: 20 }, { topic: 'sensor/camera', role: 'pub', freq: 20 }] },
  { name: 'perception', topics: [{ topic: 'sensor/lidar', role: 'sub', freq: 0 }, { topic: 'sensor/camera', role: 'sub', freq: 0 }, { topic: 'perception/detection', role: 'pub', freq: 20 }] },
  { name: 'object_tracker', topics: [{ topic: 'perception/detection', role: 'sub', freq: 0 }, { topic: 'perception/tracked_objects', role: 'pub', freq: 20 }] },
  { name: 'situation', topics: [{ topic: 'perception/tracked_objects', role: 'sub', freq: 0 }, { topic: 'situation/assessment', role: 'pub', freq: 10 }] },
  { name: 'behavior', topics: [{ topic: 'situation/assessment', role: 'sub', freq: 0 }, { topic: 'behavior/command', role: 'pub', freq: 10 }] },
  { name: 'planning', topics: [{ topic: 'behavior/command', role: 'sub', freq: 0 }, { topic: 'planning/trajectory', role: 'pub', freq: 10 }] },
  { name: 'control', topics: [{ topic: 'planning/trajectory', role: 'sub', freq: 0 }, { topic: 'control/cmd', role: 'pub', freq: 100 }] },
  { name: 'safety_guard', topics: [{ topic: 'control/cmd', role: 'sub', freq: 0 }, { topic: 'safety/alert', role: 'pub', freq: 10 }] },
];
var demoLinks = aggregateLinks(demoNodes);
eq('demo 形状聚合边数 7（非零边）', demoLinks.length, 7);
ok('demo sensor_sim→perception 双话题聚合', demoLinks.some(function (l) {
  return l.source === 'sensor_sim' && l.target === 'perception' && l.count === 2;
}));

// G5：异常输入不崩（__proto__/constructor 话题名、topics 非数组、null 条目）
var evilLinks = aggregateLinks([
  { name: '__proto__', topics: [{ topic: '__proto__', role: 'pub' }, { topic: 'constructor', role: 'pub' }] },
  { name: 'constructor', topics: [{ topic: '__proto__', role: 'sub' }, { topic: 'constructor', role: 'sub' }] },
  { name: 'bad_topics', topics: 'not-an-array' },
  { name: 'null_topics', topics: null },
  null, { topics: [] }, { name: 'x', topics: [null, { topic: 't', role: 'bogus' }] },
]);
eq('__proto__/constructor 话题聚合不崩且出边', evilLinks.length, 1);
eq('异常聚合边端点正确', evilLinks[0].source + '->' + evilLinks[0].target, '__proto__->constructor');
eq('endpointRole 非法 role 回落 unknown', endpointRole({ role: 'bogus', freq: 0 }), 'unknown');
eq('endpointRole null 安全', endpointRole(null), 'unknown');
ok('topoSignature 异常输入不崩', typeof topoSignature([null, { name: 'a', topics: 'x' }, { name: 'b', topics: [null] }]) === 'string');
ok('layoutTopology topics 非数组不崩',
   layoutTopology([{ name: 'planning', topics: 'x' }], [], 800, 200).items.length === 1);

// G8：宽字/CJK 截断服从 budget，窄 chip 不探出
ok('WWWWWW 窄 chip 截断', truncateLabel('WWWWWW', 70, 3, 10.5).endsWith('…'));
ok('MMMMMMMM 窄 chip 截断', truncateLabel('MMMMMMMM', 84, 3, 10.5).endsWith('…'));
ok('中文名窄 chip 截断', truncateLabel('中文节点名称测试', 84, 3, 10.5).endsWith('…'));
eq('chipW=44 mmmmmm 最小保留服从 budget', truncateLabel('mmmmmm', 44, 0, 9.5), 'm…');
ok('宽字截断后模型宽不压计数', [70, 84, 96, 117].every(function (w) {
  var label = truncateLabel('WWWWWWMMMM', w, 10, 10.5);
  return 17 + labelWidthUpper(label, 10.5) <= w - 5 - 12 + 0.01 || w < 84;
}));
ok('CJK 截断后模型宽不压计数', [84, 96, 117].every(function (w) {
  var label = truncateLabel('中文节点名称测试啊', w, 10, 10.5);
  return 17 + labelWidthUpper(label, 10.5) <= w - 5 - 12 + 0.01;
}));

// ── 9. R2 返修：stageOf 首 token/长词干收紧、符号宽、极窄层标题 ──
eq('visionary 不误判感知（vision 整词）', stageOf('visionary'), 'unknown');
eq('guardian 不误判控制（guard 整词）', stageOf('guardian'), 'unknown');
eq('vision_node 进感知', stageOf('vision_node'), 'perception');
eq('safety_guard 进控制（首 token safety）', stageOf('safety_guard'), 'control');
eq('首 token 优先 monitor_perception 进平台', stageOf('monitor_perception'), 'platform');
eq('首 token 优先 perception_monitor 进感知', stageOf('perception_monitor'), 'perception');
eq('首 token 优先 tor_manager 进控制', stageOf('tor_manager'), 'control');
eq('首 token 优先 model_ota 进平台', stageOf('model_ota'), 'platform');
eq('controller 词干进控制', stageOf('controller'), 'control');
eq('monitoring 词干进平台', stageOf('monitoring'), 'platform');
ok('@@@@@@ 窄 chip 截断（符号宽）', truncateLabel('@@@@@@', 84, 3, 10.5).endsWith('…'));
ok('%%%%%% 窄 chip 截断（符号宽）', truncateLabel('%%%%%%', 84, 3, 10.5).endsWith('…'));
ok('a@b%c#d$e 窄 chip 不探出', truncateLabel('a@b%c#d$e@f%g', 84, 10, 10.5).endsWith('…'));
var tiny8 = layoutTopology(nodesOf(realNames.concat(['mystery_box'])), [], 320, 176);
ok('极窄列层标题缩写', tiny8.columns.every(function (c) { return c.label.indexOf('·') < 0; }));
var wide8 = layoutTopology(nodesOf(realNames.concat(['mystery_box'])), [], 1590, 216);
ok('宽列层标题全名', wide8.columns.some(function (c) { return c.label === '融合·定位'; }));

// ── 10. R3 返修：原型链节点名 / detect 词干 / 导出横幅窄图 ──
// EXACT 普通对象时 stageOf('constructor') 命中原型链返回 Object
// 构造函数，layout 静默吞节点（可见+隐藏≠总数）。null 原型后全进未分组。
eq("stageOf('constructor') 进未分组（不命中原型链）", stageOf('constructor'), 'unknown');
eq("stageOf('__proto__') 进未分组", stageOf('__proto__'), 'unknown');
eq("stageOf('toString') 进未分组", stageOf('toString'), 'unknown');
eq("stageOf('hasOwnProperty') 进未分组", stageOf('hasOwnProperty'), 'unknown');
eq("stageOf('valueOf') 进未分组", stageOf('valueOf'), 'unknown');
ok('stageOf 原型链名恒返回字符串', ['constructor', '__proto__', 'toString',
  'hasOwnProperty'].every(function (n) { return typeof stageOf(n) === 'string'; }));
// 含 constructor 名节点 layout 对账：可见+隐藏=总数，不静默吞
var protoLay = layoutTopology(
  nodesOf(['constructor', '__proto__', 'toString', 'hasOwnProperty', 'planning']),
  [], 800, 200);
eq('原型链名节点全有 chip', protoLay.items.length, 5);
eq('原型链名节点可见+隐藏对账',
  protoLay.items.filter(function (i) { return !i.isOverflow; }).length + protoLay.hiddenCount, 5);
ok('constructor 节点在未分组列可见', protoLay.items.some(function (i) {
  return i.name === 'constructor' && i.stage === 'unknown';
}));
eq('未分组列计数含 4 个原型链名',
  protoLay.columns.filter(function (c) { return c.key === 'unknown'; })[0].count, 4);
assertInside('原型链名 800×200', protoLay, 800, 200);
// 溢出场景同样对账：constructor 或可见或在 +N hiddenNames，不消失
var protoOverflow = layoutTopology(
  nodesOf(['constructor'].concat(Array.from({ length: 30 },
    function (_, i) { return 'mystery_' + i; }))), [], 874, 176);
eq('溢出含 constructor 可见+隐藏对账',
  protoOverflow.items.filter(function (i) { return !i.isOverflow; }).length +
    protoOverflow.hiddenCount, 31);
ok('constructor 可见或在溢出名单', protoOverflow.items.some(function (i) {
  return i.name === 'constructor' ||
    (i.isOverflow && i.hiddenNames.indexOf('constructor') >= 0);
}));
// detect 词干恢复：detect_node 进感知，detection/detector/真实/demo 不回归
eq('detect_node 进感知（detect 词干）', stageOf('detect_node'), 'perception');
eq('detection 进感知不回归', stageOf('detection'), 'perception');
eq('detector 进感知不回归', stageOf('detector'), 'perception');
eq('bev_detection 进感知不回归', stageOf('bev_detection'), 'perception');
eq('lane_detection 进感知不回归', stageOf('lane_detection'), 'perception');
// 导出横幅：宽图单行 13px，窄图 w=320 两行缩字号不裁切、状态行优先
var bannerWide = exportBannerLayout('数据陈旧', '2分28秒', '2026-12-19 02:10:32', 21, 70, 1590);
eq('横幅宽图单行', bannerWide.lines.length, 1);
eq('横幅宽图字号 13', bannerWide.fontSize, 13);
eq('横幅宽图高 30', bannerWide.height, 30);
ok('横幅宽图含状态与年龄', bannerWide.lines[0].indexOf('数据陈旧') >= 0 &&
   bannerWide.lines[0].indexOf('数据年龄 2分28秒') >= 0);
var banner320 = exportBannerLayout('数据陈旧', '2分28秒', '2026-12-19 02:10:32', 21, 70, 320);
eq('横幅 320 两行', banner320.lines.length, 2);
ok('横幅 320 字号缩至 ≤12（实际 ' + banner320.fontSize + '）', banner320.fontSize <= 12);
ok('横幅 320 高度容两行（实际 ' + banner320.height + '）', banner320.height > 30);
ok('横幅 320 状态标签第一行优先', banner320.lines[0].indexOf('数据陈旧') >= 0 &&
   banner320.lines[0].indexOf('数据年龄') >= 0);
ok('横幅 320 第二行导出时间/计数', banner320.lines[1].indexOf('2026-12-19 02:10:32') >= 0 &&
   banner320.lines[1].indexOf('节点 21') >= 0 && banner320.lines[1].indexOf('链路 70') >= 0);
ok('横幅 320 两行模型宽不裁切', banner320.lines.every(function (line) {
  return 12 + labelWidthUpper(line, banner320.fontSize) <= 320;
}));
var bannerLive320 = exportBannerLayout('实时', '', '2026-12-19 02:10:32', 21, 70, 320);
ok('横幅 320 live 状态第一行无年龄', bannerLive320.lines[0].indexOf('实时') >= 0 &&
   bannerLive320.lines[0].indexOf('数据年龄') < 0);
ok('横幅 320 live 两行不裁切', bannerLive320.lines.every(function (line) {
  return 12 + labelWidthUpper(line, bannerLive320.fontSize) <= 320;
}));

done();
