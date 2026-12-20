/**
 * flowboard_diag.test.mjs — F0-C4 诊断条/Toast/详情浮层门禁
 *
 * 只测 tools/flowboard/js/diag.js 纯逻辑（假时钟注入，不碰 DOM）：
 *  1. escape 单源：五字符全转义、属性引号突破被拒、CSV 公式注入
 *  2. 五态→级别/色调映射不串色（stale 琥珀/crit 红/demo 紫/live 不进条）
 *  3. 诊断中心：同类合并计数、关闭留痕+抑制窗、升级重弹、恢复
 *     resolve、清历史不抹活跃、Toast 上限/到期/crit 不自动消失
 *  4. 详情模型：真实字段、无数据不编造、陈旧标注最后已知+年龄、
 *     NPC 只呈现真实字段
 *
 * 跑法：node tests/flowboard_diag.test.mjs
 */

import {
  escapeHtml, escapeAttr, escapeCsvCell, safeClassToken,
  normalizeLevel, toastDurationMs, freshnessDiag, freshnessNote,
  formatDetailValue, nodeDetailModel, npcDetailModel,
  createDiagCenter, formatClock, matchThreadNode,
  sourceLabelZh, humanizeDetail, copyDiagText, formatFixed,
  pillSummaryText, diagDetailSummary,
} from '../tools/flowboard/js/diag.js';
import { readFileSync } from 'node:fs';
import { ok, eq, done } from './test-utils.mjs';

console.log('=== F0-C4 诊断/Toast/详情门禁 ===\n');

// ── 1. escape ──
eq('escape &', escapeHtml('a&b'), 'a&amp;b');
eq('escape < >', escapeHtml('<b>x</b>'), '&lt;b&gt;x&lt;/b&gt;');
eq('escape 双引号', escapeHtml('"q"'), '&quot;q&quot;');
eq('escape 单引号', escapeHtml("'q'"), '&#39;q&#39;');
eq('escape null', escapeHtml(null), '');
eq('escape undefined', escapeHtml(undefined), '');
eq('escape 数字', escapeHtml(42), '42');
eq('img onerror 全转义', escapeHtml('<img src=x onerror=alert(1)>'),
  '&lt;img src=x onerror=alert(1)&gt;');
eq('script 全转义', escapeHtml('<script>alert(1)</script>'),
  '&lt;script&gt;alert(1)&lt;/script&gt;');
eq('属性突破被拒', escapeAttr('x" onmouseover="alert(1)'),
  'x&quot; onmouseover=&quot;alert(1)');
eq('单引号属性突破被拒', escapeAttr("x' onclick='alert(1)"),
  'x&#39; onclick=&#39;alert(1)');
ok('转义后无裸 <', !escapeHtml('<<>>').includes('<'));
eq('safeClassToken 剥离注入', safeClassToken('pub" onclick="x'), 'pubonclickx');
eq('safeClassToken 空回退', safeClassToken('"><'), 'unknown');
eq('csv 普通', escapeCsvCell('sensor/lidar'), 'sensor/lidar');
eq('csv 逗号包裹', escapeCsvCell('a,b'), '"a,b"');
eq('csv 引号双写', escapeCsvCell('a"b'), '"a""b"');
eq('csv 公式注入 =', escapeCsvCell('=2+5'), "'=2+5");
eq('csv 公式注入 @', escapeCsvCell('@SUM(A1)'), "'@SUM(A1)");
eq('csv 公式注入 +', escapeCsvCell('+2+5'), "'+2+5");
eq('csv 换行包裹', escapeCsvCell('a\nb'), '"a\nb"');
eq('csv null', escapeCsvCell(null), '');

// ── 2. 级别 / 五态映射 ──
eq('未知级别回退 error', normalizeLevel('bogus'), 'error');
eq('crit toast 有限时长 12s（超时收、诊断条留痕）', toastDurationMs('crit'), 12000);
ok('error toast 长于 info', toastDurationMs('error') > toastDurationMs('info'));
eq('live 不进诊断条', freshnessDiag('live', 0), null);
var dStale = freshnessDiag('stale', 12);
eq('stale warn', dStale.level, 'warn');
eq('stale 琥珀 tone', dStale.tone, 'stale');
ok('stale 文案含年龄', dStale.message.includes('12秒'));
eq('stale 30s 边界仍 warn', freshnessDiag('stale', 30).level, 'warn');
eq('stale >30s 升 crit', freshnessDiag('stale', 31).level, 'crit');
eq('disconnected crit 红', freshnessDiag('disconnected', 5).tone, 'disconnected');
eq('demo info 紫', freshnessDiag('demo', 0).tone, 'demo');
eq('demo 不报 error', freshnessDiag('demo', 0).level, 'info');
eq('unknown 灰', freshnessDiag('unknown', 0).tone, 'unknown');
eq('live 详情无注记', freshnessNote('live', 0), null);
ok('stale 详情标注最后已知', freshnessNote('stale', 65).text.includes('最后已知值'));
ok('stale 详情含年龄', freshnessNote('stale', 65).text.includes('1分05秒'));
ok('demo 详情标注模拟', freshnessNote('demo', 0).text.includes('模拟'));
ok('disconnected 详情标注最后已知',
  freshnessNote('disconnected', 3).text.includes('最后已知值'));

// ── 3. 诊断中心 ──
var c = createDiagCenter({ suppressMs: 60000 });
var e1 = c.report({ level: 'error', source: 'api', message: '失败', now: 1000 });
eq('首报 count=1', e1.count, 1);
eq('活跃 1 条', c.counts().active, 1);
var e1b = c.report({ level: 'error', source: 'api', message: '失败', now: 2000 });
eq('同类合并同条目', e1b.id, e1.id);
eq('合并 count=2', e1b.count, 2);
eq('合并后活跃仍 1', c.counts().active, 1);
eq('firstAt 保留', e1b.firstAt, 1000);
eq('lastAt 更新', e1b.lastAt, 2000);
ok('error toast 可见', c.visibleToasts(2000).length === 1);
ok('error toast 到期消失', c.visibleToasts(2000 + 9001).length === 0);
eq('toast 到期不等于诊断消失', c.counts().active, 1);

// 关闭留痕 + 抑制窗
c.dismiss(e1.id, 3000);
eq('关闭后活跃 0', c.counts().active, 0);
eq('关闭后历史保留', c.history().length, 1);
eq('关闭计数', c.counts().dismissed, 1);
var e1c = c.report({ level: 'error', source: 'api', message: '失败', now: 4000 });
eq('抑制窗内复发只计数', e1c.count, 3);
eq('抑制窗内不重弹活跃', c.counts().active, 0);
ok('抑制窗内无 toast', c.visibleToasts(4000).length === 0);
var e1d = c.report({ level: 'crit', source: 'api', message: '失败', now: 5000 });
eq('级别升级突破抑制', c.counts().active, 1);
eq('升级后 level crit', e1d.level, 'crit');
ok('crit toast 12s 内可见', c.visibleToasts(5000 + 11999).length === 1);
ok('crit toast 超时收起', c.visibleToasts(5000 + 12001).length === 0);
eq('crit toast 收起后诊断条仍活跃', c.counts().active, 1);

// 抑制窗外复发重弹
var c2 = createDiagCenter({ suppressMs: 1000 });
var a = c2.report({ level: 'warn', source: 'x', message: 'm', now: 0 });
c2.dismiss(a.id, 100);
c2.report({ level: 'warn', source: 'x', message: 'm', now: 500 });
eq('窗内不重弹', c2.counts().active, 0);
c2.report({ level: 'warn', source: 'x', message: 'm', now: 2000 });
eq('窗外复发重弹', c2.counts().active, 1);

// 恢复 resolve + 再报新条目
var c3 = createDiagCenter();
c3.report({ level: 'warn', tone: 'stale', source: 'freshness', key: 'freshness',
  message: '数据陈旧', persistent: true, now: 0 });
var resolved = c3.resolveKey('freshness', '数据恢复实时', 10000);
ok('resolve 返回条目', !!resolved);
eq('resolve 后活跃 0', c3.counts().active, 0);
eq('resolve 留痕', c3.counts().resolved, 1);
eq('resolve 注记', c3.history()[0].resolveNote, '数据恢复实时');
eq('重复 resolve 返回 null', c3.resolveKey('freshness', 'x', 11000), null);
var again = c3.report({ level: 'warn', source: 'freshness', key: 'freshness',
  message: '数据陈旧', now: 20000 });
eq('恢复后再报是新条目', again.count, 1);
eq('历史含旧恢复条目', c3.history().length, 2);

// updateOnly 只刷新文案
var c4 = createDiagCenter();
var u = c4.report({ level: 'warn', source: 'freshness', key: 'freshness',
  message: '数据陈旧 4秒', now: 0 });
c4.dismiss(u.id, 1000);
var u2 = c4.report({ level: 'warn', source: 'freshness', key: 'freshness',
  message: '数据陈旧 9秒', updateOnly: true, toast: false, now: 9000 });
eq('updateOnly 文案刷新', u2.message, '数据陈旧 9秒');
eq('updateOnly 不计数', u2.count, 1);
eq('updateOnly 不解除已读', c4.counts().active, 0);

var c45 = createDiagCenter();
c45.report({ level: 'warn', source: 'freshness', key: 'freshness',
  message: '数据陈旧 29秒', persistent: true, now: 0 });
var esc = c45.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '数据陈旧 31秒', persistent: true, now: 2000 });
eq('persistent 升级不冒充复发计数', esc.count, 1);
eq('persistent 升级级别生效', esc.level, 'crit');

// Toast 上限与溢出、info 不进诊断条
var c5 = createDiagCenter();
for (var i = 0; i < 5; i++) {
  c5.report({ level: 'info', source: 'op', message: '成功' + i, diag: false, now: i });
}
eq('toast 上限 3', c5.visibleToasts(10).length, 3);
eq('toast 溢出 2', c5.toastOverflow(10), 2);
eq('info 成功不进诊断条', c5.counts().active, 0);
eq('diagTotal 不含纯 toast', c5.counts().diagTotal, 0);

// 全部已读 / 清历史不抹活跃
var c6 = createDiagCenter();
c6.report({ level: 'error', source: 'a', message: 'e1', now: 0 });
c6.report({ level: 'crit', source: 'b', message: 'e2', now: 1 });
eq('dismissAll 条数', c6.dismissAll(100), 2);
eq('全部已读后活跃 0', c6.counts().active, 0);
c6.report({ level: 'error', source: 'c', message: 'e3', now: 200 });
eq('清历史只清已读', c6.clearHistory(), 2);
eq('活跃条目不被清历史抹掉', c6.counts().active, 1);
eq('worstLevel', c6.counts().worstLevel, 'error');

// 历史上限淘汰已读优先
var c7 = createDiagCenter({ maxHistory: 3 });
for (var j = 0; j < 5; j++) {
  var it = c7.report({ level: 'warn', source: 's', message: 'm' + j, now: j });
  c7.dismiss(it.id, j);
}
ok('历史不超上限', c7.history().length <= 3);

// formatClock
eq('formatClock 形状', /^\d{2}:\d{2}:\d{2}$/.test(formatClock(0)), true);
eq('formatClock 非法', formatClock(NaN), '--:--:--');

// ── 4. 详情模型 ──
eq('缺失字段 —', formatDetailValue(null), '—');
eq('非有限数 —', formatDetailValue(Infinity), '—');
eq('0 是真实值', formatDetailValue(0), '0');

var model = nodeDetailModel(
  { name: 'planning', pid: 123, description: '规划<节点>', topics: [
    { topic: 'planning/trajectory', freq: 10 },
    { topic: 'control/cmd' },
  ] },
  { freshnessState: 'stale', ageSec: 42, aliveLabel: '陈旧（最后已知运行）',
    aliveColor: '#d29922',
    topicStats: [{ topic: 'planning/trajectory', pub: 5, del: 5, lat_us: 80 },
                 { topic: 'other/x', pub: 1 }],
    threads: [{ name: 'planning_main', tid: 7, cpu_pct: 55 },
              { name: 'control_main', tid: 8, cpu_pct: 1 }],
    roleOf: function () { return 'pub'; } });
eq('详情标题真实名', model.title, 'planning');
ok('陈旧注记含年龄+最后已知',
  model.note.text.includes('42秒') && model.note.text.includes('最后已知'));
eq('PID 真实值', model.rows[0].value, '123');
ok('描述原样进模型（渲染层 textContent）',
  model.rows.some(function (r) { return r.value === '规划<节点>'; }));
var topicSec = model.sections[0];
ok('话题 freq 真实呈现', topicSec.rows[0].value.includes('10.0Hz'));
ok('无 freq 不编造 Hz', !topicSec.rows[1].value.includes('Hz'));
eq('统计只匹配本节点话题', model.sections[1].rows.length, 1);
eq('线程只匹配本节点', model.sections[2].rows.length, 1);

var empty = nodeDetailModel({ name: 'x' }, { freshnessState: 'live' });
eq('live 无注记', empty.note, null);
eq('无 PID 显示 —', empty.rows[0].value, '—');
ok('无话题明示空态', empty.sections[0].rows[0].value.includes('无话题'));
eq('无统计不造段', empty.sections.length, 1);

var npc = npcDetailModel(
  { id: 9, type: 'vehicle', x: 10.24, y: -3, heading: Math.PI / 2, speed: 5 },
  { freshnessState: 'disconnected', ageSec: 8, sourceLabel: '仿真真值' });
ok('NPC 标题含 id/type', npc.title.includes('9') && npc.title.includes('vehicle'));
ok('NPC 断连标注最后已知', npc.note.text.includes('最后已知'));
ok('NPC 速度双单位', npc.rows.some(function (r) {
  return r.value.includes('5.0 m/s') && r.value.includes('18 km/h');
}));
ok('NPC 航向度数', npc.rows.some(function (r) { return r.value === '90°'; }));
var npcEmpty = npcDetailModel({}, { freshnessState: 'live' });
ok('NPC 无字段明示', npcEmpty.rows.some(function (r) { return r.value === '无更多字段'; }));
var npcPartial = npcDetailModel({ id: 'a"><img', speed: 'fast' }, {});
ok('NPC 非数速度不编造',
  !npcPartial.rows.some(function (r) { return r.label === '速度'; }));


// ── 5. R2 M4 状态机三边界 ──
// (a) 活跃 crit/error 永不被 prune 淘汰（宁超上限）
var cp = createDiagCenter({ maxHistory: 3 });
cp.report({ level: 'crit', source: 'a', message: 'crit1', key: 'k1', now: 0 });
cp.report({ level: 'error', source: 'a', message: 'err1', key: 'k2', now: 1 });
cp.report({ level: 'crit', source: 'a', message: 'crit2', key: 'k3', now: 2 });
cp.report({ level: 'error', source: 'a', message: 'err2', key: 'k4', now: 3 });
cp.report({ level: 'warn', source: 'a', message: 'warn1', key: 'k5', now: 4 });
eq('活跃 crit/error 不淘汰（4 条全在）',
  cp.activeDiags().filter(function (e) { return e.level === 'crit' || e.level === 'error'; }).length, 4);
ok('prune 先淘汰活跃 warn', !cp.history().some(function (e) { return e.key === 'k5'; }));
// 已恢复优先淘汰，活跃 crit 保留
var cp2 = createDiagCenter({ maxHistory: 2 });
cp2.report({ level: 'crit', source: 'a', message: 'c', key: 'kc', now: 0 });
var old1 = cp2.report({ level: 'warn', source: 'a', message: 'w', key: 'kw', now: 1 });
cp2.resolveKey('kw', '恢复', 2);
cp2.report({ level: 'warn', source: 'a', message: 'w2', key: 'kw2', now: 3 });
ok('prune 淘汰已恢复保活跃 crit',
  cp2.history().some(function (e) { return e.key === 'kc'; }) &&
  !cp2.history().some(function (e) { return e.key === 'kw'; }));

// (b) clearHistory 不绕抑制：已读留墓碑，复发仍静默；升级才重弹
var cc = createDiagCenter({ suppressMs: 60000 });
var ce = cc.report({ level: 'warn', tone: 'stale', source: 'freshness',
  key: 'freshness', message: '数据陈旧', persistent: true, now: 0 });
cc.dismiss(ce.id, 1000);
eq('清历史墓碑化已读', cc.clearHistory(), 1);
eq('清历史后历史列表空', cc.historyEntries().length, 0);
var ce2 = cc.report({ level: 'warn', tone: 'stale', source: 'freshness',
  key: 'freshness', message: '数据陈旧 9秒', persistent: true, now: 2000 });
eq('清历史后同级复发仍静默（不绕抑制）', cc.counts().active, 0);
eq('墓碑不回历史列表', cc.historyEntries().length, 0);
var ce3 = cc.report({ level: 'crit', tone: 'stale', source: 'freshness',
  key: 'freshness', message: '数据陈旧 40秒', persistent: true, now: 3000 });
eq('升级突破墓碑静默重弹', cc.counts().active, 1);
eq('重弹后墓碑解除', ce3.tombstone, false);
// 已恢复可清、活跃不清
var cc2 = createDiagCenter();
cc2.report({ level: 'warn', source: 'a', message: 'm', key: 'km', now: 0 });
cc2.resolveKey('km', '恢复', 10);
cc2.report({ level: 'error', source: 'a', message: 'e', key: 'ke', now: 20 });
eq('清历史只清已恢复', cc2.clearHistory(), 1);
eq('活跃 error 不被清', cc2.counts().active, 1);

// (c) 降级后回升不误判升级（与已读级别比）+ persistent 长时静默
var cd = createDiagCenter({ suppressMs: 1000 });
var de = cd.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '陈旧 40秒', persistent: true, now: 0 });
cd.dismiss(de.id, 100);
cd.report({ level: 'warn', source: 'freshness', key: 'freshness',
  message: '陈旧 10秒', persistent: true, now: 200 });
eq('降级不重弹', cd.counts().active, 0);
cd.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '陈旧 40秒', persistent: true, now: 300 });
eq('回升到已读 crit 不误判升级', cd.counts().active, 0);
cd.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '陈旧 90秒', persistent: true, now: 100000 });
eq('persistent 长时静默（远超抑制窗仍不弹）', cd.counts().active, 0);
eq('长时静默无 toast', cd.visibleToasts(100000).length, 0);
cd.resolveKey('freshness', '恢复', 100100);
cd.report({ level: 'warn', source: 'freshness', key: 'freshness',
  message: '陈旧 5秒', persistent: true, now: 100200 });
eq('恢复后再发是新集正常报', cd.counts().active, 1);
// warn 已读 -> crit 升级重弹（对照）
var cd2 = createDiagCenter();
var de2 = cd2.report({ level: 'warn', source: 'freshness', key: 'freshness',
  message: '陈旧', persistent: true, now: 0 });
cd2.dismiss(de2.id, 100);
cd2.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '陈旧 40秒', persistent: true, now: 200 });
eq('warn 已读升 crit 重弹', cd2.counts().active, 1);

// ── 6. R2 M2 节流 / M5 事件转历史 / M6 轮询计数 ──
var ct = createDiagCenter();
for (var ti = 0; ti < 100; ti++) {
  ct.report({ level: 'error', source: 'vis-render', key: 'vis-render',
    message: '3D 渲染出错', detail: 'boom', throttleMs: 5000, now: ti * 16 });
}
eq('逐帧同签名节流只计数 1', ct.history()[0].count, 1);
ct.report({ level: 'error', source: 'vis-render', key: 'vis-render',
  message: '3D 渲染出错', detail: 'different', throttleMs: 5000, now: 2000 });
eq('签名变化立即放行计数', ct.history()[0].count, 2);
ct.report({ level: 'error', source: 'vis-render', key: 'vis-render',
  message: '3D 渲染出错', detail: 'different', throttleMs: 5000, now: 8000 });
eq('节流窗外复发计数', ct.history()[0].count, 3);
ct.resolveKey('vis-render', '渲染恢复', 9000);
eq('成功 resolve 转历史', ct.counts().active, 0);

var cev = createDiagCenter();
var ev1 = cev.report({ level: 'error', source: 'export',
  message: 'PNG 导出失败', event: true, now: 0 });
eq('事件型先活跃', cev.counts().active, 1);
eq('事件未到期 tick 无变化', cev.tick(30000), 0);
eq('事件到期自动转历史', cev.tick(60001), 1);
eq('事件转历史后不活跃', cev.counts().active, 0);
eq('事件在历史可追溯', cev.historyEntries().length, 1);
ok('事件 resolve 注记', ev1.resolveNote.includes('事件'));

var cpol = createDiagCenter();
for (var pi = 0; pi < 20; pi++) {
  cpol.report({ level: 'warn', source: 'training', key: 'training-status',
    message: '训练状态接口离线', toast: false, persistent: true, now: pi * 1500 });
}
eq('轮询失败同集不计数', cpol.history()[0].count, 1);
cpol.resolveKey('training-status', '恢复', 40000);
cpol.report({ level: 'warn', source: 'training', key: 'training-status',
  message: '训练状态接口离线', toast: false, persistent: true, now: 50000 });
eq('恢复后再离线是新集', cpol.history().filter(function (e) {
  return e.key === 'training-status'; }).length, 2);

// 历史去重（E5）：活跃不进历史列表
var ch = createDiagCenter();
ch.report({ level: 'error', source: 'a', message: '活跃', key: 'ka', now: 0 });
ch.report({ level: 'warn', source: 'a', message: '已恢复', key: 'kb', now: 1 });
ch.resolveKey('kb', '恢复', 2);
eq('历史列表不含活跃', ch.historyEntries().length, 1);
eq('counts.history 与列表对账', ch.counts().history, 1);
eq('diagTotal 含活跃+历史', ch.counts().diagTotal, 2);

// 恢复 historyOnly（E9）：不占活跃、进历史、合并 ×N
var cr = createDiagCenter();
cr.report({ level: 'info', tone: 'live', source: 'freshness',
  key: 'freshness-recovered', message: '数据恢复实时',
  diag: false, historyOnly: true, event: true, now: 0 });
cr.report({ level: 'info', tone: 'live', source: 'freshness',
  key: 'freshness-recovered', message: '数据恢复实时',
  diag: false, historyOnly: true, event: true, toast: false, now: 5000 });
eq('恢复不占活跃', cr.counts().active, 0);
eq('恢复合并 ×2', cr.historyEntries()[0].count, 2);
ok('恢复首末时间可读',
  cr.historyEntries()[0].firstAt === 0 && cr.historyEntries()[0].lastAt === 5000);

// ── 7. R2 M9 细节 ──
eq('csv 前导空格公式', escapeCsvCell('  =2+5'), "'  =2+5");
eq('csv 前导制表公式', escapeCsvCell('\t@SUM(A1)'), "'\t@SUM(A1)");
eq('csv 负数不加引号', escapeCsvCell('-5'), '-5');
eq('csv 负小数不加引号', escapeCsvCell('-5.5'), '-5.5');
eq('csv 正数不加引号', escapeCsvCell('+3.2'), '+3.2');
eq('csv 科学计数不加引号', escapeCsvCell('-1e3'), '-1e3');
eq('csv 减号文本仍防护', escapeCsvCell('-2+5'), "'-2+5");
eq('csv 管道公式防护', escapeCsvCell('|calc'), "'|calc");
eq('freshnessDiag 未知枚举按 unknown', freshnessDiag('bogus-state', 3).tone, 'unknown');
eq('freshnessDiag 未知枚举 warn', freshnessDiag(undefined, 3).level, 'warn');
eq('freshnessNote 未知枚举 unknown', freshnessNote('bogus', 3).tone, 'unknown');
ok('线程词段匹配 planning_main', matchThreadNode('planning_main', 'planning'));
ok('线程子串不误配 plan', !matchThreadNode('planning_main', 'plan'));
ok('线程全等匹配', matchThreadNode('planning', 'planning'));
ok('线程分隔符匹配', matchThreadNode('perception/lidar', 'lidar'));
ok('线程空名不匹配', !matchThreadNode('', 'planning'));
var npcBad = npcDetailModel(
  { id: 1, x: true, y: [], heading: '  ', speed: {}, vx: false }, {});
ok('_finite 不编造 true/[]/空白/{}',
  !npcBad.rows.some(function (r) {
    return ['位置', '航向', '速度', '速度分量'].indexOf(r.label) >= 0;
  }));
var npcRich = npcDetailModel(
  { id: 2, type: 'car', x: 1, y: 2, speed: 3, length: 4.5, width: 1.8,
    lane_id: 2, confidence: 0.87 },
  { freshnessState: 'stale', ageSec: 12, nowMs: 1700000000000,
    sourceLabel: '感知输出' });
ok('NPC 补尺寸字段', npcRich.rows.some(function (r) { return r.label === '尺寸'; }));
ok('NPC 补车道字段', npcRich.rows.some(function (r) { return r.label === '车道'; }));
ok('NPC 置信度百分比', npcRich.rows.some(function (r) { return r.value === '87%'; }));
ok('NPC 数据时刻标注陈旧', npcRich.rows.some(function (r) {
  return r.label === '数据时刻' && r.value.includes('陈旧');
}));
eq('来源中文化 freshness', sourceLabelZh('freshness'), '数据新鲜度');
eq('来源中文化未知代号', sourceLabelZh('some-internal'), '其他来源');
eq('英文报错人话 JSON',
  humanizeDetail('Unexpected token \'u\', "usage: mod"... is not valid JSON'),
  '接口返回了非 JSON 内容（服务可能未就绪）');
eq('英文报错人话 fetch', humanizeDetail('Failed to fetch'),
  '网络请求失败（服务不可达）');
eq('中文详情原样', humanizeDetail('HTTP 500 运维接口'), 'HTTP 500 运维接口');

// ── 8. R2 M9 innerHTML 源码门禁 ──
// 本刀文件 innerHTML 只许清空（=''），插值/静态拼接一律 DOM 构建；
// insertAdjacentHTML/outerHTML/document.write 同禁。
var gateFiles = [
  'tools/flowboard/js/app.js', 'tools/flowboard/js/charts.js',
  'tools/flowboard/js/utils.js', 'tools/flowboard/js/vis/main.js',
  'tools/flowboard/js/diag.js',
];
gateFiles.forEach(function (f) {
  var src = readFileSync(new URL('../' + f, import.meta.url), 'utf8');
  // R3：+= 同样是注入面，门禁正则必须覆盖（旧正则只抓 =）
  var assigns = src.match(/\.innerHTML\s*\+?=[^;]+;/g) || [];
  assigns.forEach(function (a) {
    eq(f + ' innerHTML 只许清空: ' + a.slice(0, 40),
      /^\.innerHTML\s*=\s*'';$/.test(a.trim()), true);
  });
  ok(f + ' 无 insertAdjacentHTML', !src.includes('insertAdjacentHTML'));
  ok(f + ' 无 outerHTML 赋值（含 +=）', !/\.outerHTML\s*\+?=/.test(src));
  ok(f + ' 无 document.write', !src.includes('document.write'));
});
ok('门禁正则能抓 innerHTML +=',
  (/\.innerHTML\s*\+?=[^;]+;/.test("el.innerHTML += x;")));
ok('门禁正则能抓 outerHTML +=',
  (/\.outerHTML\s*\+?=/.test("el.outerHTML += x;")));

// ── 9. R3 体验八条 + 工程残留（纯逻辑面） ──
// E5 人话全覆盖：SSE 混排中文尾巴不放行、常见英文形态全摘要
eq('人话 SSE Unexpected non-whitespace',
  humanizeDetail('Unexpected non-whitespace character after JSON at position 123900 (line 1 column 123901) · 126393 字节'),
  '接口返回了非 JSON 内容（服务可能未就绪）');
eq('人话 Unexpected end of JSON',
  humanizeDetail('Unexpected end of JSON input'),
  '接口返回了非 JSON 内容（服务可能未就绪）');
eq('人话 Cannot read properties',
  humanizeDetail("Cannot read properties of undefined (reading 'x')"),
  '前端运行错误（详情见悬浮/复制）');
eq('人话 is not a function',
  humanizeDetail('foo.bar is not a function'),
  '前端运行错误（详情见悬浮/复制）');
eq('人话 connection refused',
  humanizeDetail('connect ECONNREFUSED 127.0.0.1:8897'),
  '连接被拒绝或重置（服务未就绪）');
eq('人话 timeout', humanizeDetail('Request timeout after 5000ms'),
  '请求已取消或超时');
eq('人话 HTTP 长串', humanizeDetail('HTTP 503 Service Unavailable'),
  '接口返回 HTTP 503');
eq('中文为主 timestamp 人话（R4）',
  humanizeDetail('数据年龄超阈值 · timestamp 已过期'),
  '数据年龄超阈值 · 数据时刻已过期（后端数据停滞）');
eq('中文 SSE 注记原样', humanizeDetail('SSE 断开，2秒后重连'),
  'SSE 断开，2秒后重连');
ok('长英文通用摘要不糊脸',
  !/[A-Za-z]{4,}/.test(humanizeDetail(
    'Something went terribly wrong in the rendering pipeline today')));

// E4 NPC 真字段上屏：ai_state 中文、0 值控制量、灯光掩码、姿态
var npcFull = npcDetailModel(
  { id: 1, type: 'car', x: 768.3, y: -5.25, z: 0, heading: 0,
    speed: 12, yaw_rate: 0, length: 4.6, width: 2, height: 1.5,
    ai_state: 'cruise', vx: 12, vy: 0, steer: 0, brake: 0,
    throttle: 0, lights: 0, pitch: 0, roll: 0, mu_scale: 1,
    road_grade: 0 },
  { freshnessState: 'live', ageSec: 0, nowMs: 1700000000000,
    sourceLabel: '仿真真值' });
ok('NPC 行为状态中文上屏', npcFull.rows.some(function (r) {
  return r.label === '行为状态' && r.value.includes('巡航');
}));
ok('NPC 转向/制动/油门 0 值上屏', npcFull.rows.some(function (r) {
  return r.label === '转向/制动/油门' && r.value === '0.00 / 0.00 / 0.00';
}));
ok('NPC 灯光无上屏', npcFull.rows.some(function (r) {
  return r.label === '灯光' && r.value === '无';
}));
ok('NPC 姿态上屏', npcFull.rows.some(function (r) {
  return r.label.includes('姿态');
}));
ok('NPC 附着/坡度上屏', npcFull.rows.some(function (r) {
  return r.label.includes('附着') && r.value.includes('μ 1.00');
}));
var npcLights = npcDetailModel(
  { id: 2, type: 'car', ai_state: 'cutin', steer: 0.2, brake: 0.5,
    throttle: 0, lights: 1 | 16 }, {});
ok('NPC 灯光掩码解码左转+近光+刹车灯', npcLights.rows.some(function (r) {
  return r.label === '灯光' && r.value.includes('左转') &&
    r.value.includes('近光') && r.value.includes('刹车灯');
}));
ok('NPC cutin 中文', npcLights.rows.some(function (r) {
  return r.value.includes('切入');
}));

// E2 forceToast：stale crit 已读 → disconnected crit 同级真补弹
var cf = createDiagCenter();
var fe = cf.report({ level: 'crit', tone: 'stale', source: 'freshness',
  key: 'freshness', message: '数据陈旧 2分46秒，画面为最后已知状态',
  persistent: true, now: 0 });
cf.dismiss(fe.id, 1000);
eq('已读后无 toast', cf.visibleToasts(1000).length, 0);
var fe2 = cf.report({ level: 'crit', tone: 'disconnected',
  source: 'freshness', key: 'freshness',
  message: '连接断开，画面为最后已知状态', persistent: true,
  forceToast: true, now: 2000 });
eq('同级恶化突破已读静默', cf.counts().active, 1);
eq('补弹 toast 文案为断连口径',
  cf.visibleToasts(2000)[0].toastMessage, '连接断开，画面为最后已知状态');
// 对照：无 forceToast 同级复发仍静默
var cf2 = createDiagCenter();
var g1 = cf2.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '数据陈旧', persistent: true, now: 0 });
cf2.dismiss(g1.id, 100);
cf2.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '连接断开', persistent: true, now: 200 });
eq('无 forceToast 同级仍静默', cf2.counts().active, 0);
// toastSync：updateOnly 同步可见 Toast；默认快照不随年龄变
var cs = createDiagCenter();
cs.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '连接断开，画面为最后已知状态', detail: '原因A',
  persistent: true, now: 0 });
cs.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '连接断开，画面为最后已知状态', detail: 'SSE 断开，2秒后重连',
  updateOnly: true, toastSync: true, now: 100 });
eq('toastSync 同步 toast 详情',
  cs.visibleToasts(100)[0].toastDetail, 'SSE 断开，2秒后重连');
cs.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '数据陈旧 9秒', updateOnly: true, now: 200 });
eq('无 toastSync 快照不随 updateOnly 变',
  cs.visibleToasts(200)[0].toastMessage, '连接断开，画面为最后已知状态');

// 工程残留：已读 crit 墓碑淘汰序（低级别先走，crit 静默保全）
var cpr = createDiagCenter({ maxHistory: 3 });
var critE = cpr.report({ level: 'crit', source: 'freshness',
  key: 'freshness', message: '断连', persistent: true, now: 0 });
cpr.dismiss(critE.id, 10);
cpr.clearHistory(); // crit 已读 → 墓碑
var w1 = cpr.report({ level: 'warn', source: 'a', message: 'w1',
  key: 'kw1', now: 20 });
cpr.dismiss(w1.id, 21);
cpr.report({ level: 'warn', source: 'a', message: 'w2', key: 'kw2', now: 22 });
cpr.report({ level: 'info', source: 'a', message: 'i1', key: 'ki1', now: 23 });
cpr.report({ level: 'warn', source: 'a', message: 'w3', key: 'kw3', now: 24 });
// 超上限淘汰后 crit 墓碑仍在：同级复发仍静默（静默未被挤掉）
cpr.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '断连', persistent: true, now: 30 });
eq('crit 墓碑未被低级别条目挤掉（仍静默）',
  cpr.activeDiags().filter(function (e) {
    return e.key === 'freshness';
  }).length, 0);

// 工程残留源码门禁：固定 throttleSignature + _perfInt 守卫
var appSrc = readFileSync(
  new URL('../tools/flowboard/js/app.js', import.meta.url), 'utf8');
var visSrc = readFileSync(
  new URL('../tools/flowboard/js/vis/main.js', import.meta.url), 'utf8');
ok('SSE 固定 throttleSignature',
  appSrc.includes("throttleSignature: 'sse-parse'"));
ok('vis 固定 throttleSignature',
  visSrc.includes("throttleSignature: 'vis-render'"));
ok('_perfInt 拒 bool/null/对象守卫在位',
  /function _perfInt\(v\) \{[^}]*typeof v === 'boolean'/.test(appSrc));
ok('_perfInt 拒空串守卫在位',
  /function _perfInt\(v\) \{[\s\S]{0,300}v\.trim\(\) === ''/.test(appSrc));


// ── R4 必须改 ──
// 1 同来源同文案不同 key 合并，计数/行数对账，别名 resolve
var cm = createDiagCenter();
cm.report({ level: 'warn', source: 'training', key: 'training-status',
  message: '训练状态接口离线', detail: 'Failed to fetch',
  toast: false, persistent: true, now: 0 });
cm.report({ level: 'warn', source: 'training', key: 'training-other',
  message: '训练状态接口离线', detail: 'Failed to fetch',
  toast: false, persistent: true, now: 1000 });
eq('同来源同文案不同key只一行', cm.activeDiags().length, 1);
eq('合并后计数与行数对账', cm.counts().active, cm.activeDiags().length);
ok('别名 key 记录', cm.activeDiags()[0].keys.includes('training-other'));
cm.resolveKey('training-other', '恢复', 2000);
eq('任一别名 key 可 resolve', cm.counts().active, 0);
// 不同来源同文案不合并
var cm2 = createDiagCenter();
cm2.report({ level: 'warn', source: 'training', key: 'a',
  message: '接口离线', now: 0 });
cm2.report({ level: 'warn', source: 'ops', key: 'b',
  message: '接口离线', now: 0 });
eq('不同来源不合并', cm2.activeDiags().length, 2);
// freshness 双 crit 不并存：stale crit 后 disconnected crit 取代
var cfr = createDiagCenter();
cfr.report({ level: 'crit', tone: 'crit', source: 'freshness',
  key: 'freshness-stale', message: '数据陈旧 2分，画面为最后已知状态',
  persistent: true, now: 0 });
cfr.report({ level: 'crit', tone: 'disconnected', source: 'freshness',
  key: 'freshness', message: '连接断开，画面为最后已知状态',
  persistent: true, forceToast: true, now: 1000 });
eq('双crit不并存只剩断连', cfr.activeDiags().length, 1);
eq('只补弹一条Toast', cfr.visibleToasts(1000).length, 1);
eq('补弹为断连文案', cfr.visibleToasts(1000)[0].toastMessage,
  '连接断开，画面为最后已知状态');
// forceToast + toast:false 语义收紧：不补弹不解静默
var cft = createDiagCenter();
var fte = cft.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '数据陈旧', persistent: true, now: 0 });
cft.dismiss(fte.id, 100);
cft.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '连接断开', persistent: true, forceToast: true,
  toast: false, now: 200 });
eq('forceToast+toast:false不解静默', cft.counts().active, 0);
eq('forceToast+toast:false不弹', cft.visibleToasts(200).length, 0);
// humanize 404 词界 / 中文先放行 / timestamp 人话
eq('中文含404原样放行', humanizeDetail('训练接口返回 404，请稍后重试'),
  '训练接口返回 404，请稍后重试');
ok('4040不误判', !humanizeDetail('error code 4040 happened here')
  .includes('资源加载失败'));
eq('英文404资源失败', humanizeDetail('GET /api/x 404'),
  '资源加载失败（接口或文件不存在）');
ok('timestamp人话', humanizeDetail('timestamp 已过期').includes('数据时刻已过期'));
ok('timestamp未推进人话',
  humanizeDetail('数据年龄超阈值 · timestamp 未有效推进').includes('数据时刻未推进'));
ok('timestamp英文词不残留',
  !humanizeDetail('timestamp 已过期').includes('timestamp'));
// -0.0 归零 + car 中文化
eq('formatFixed -0.0归零', formatFixed(-0.0001, 1), '0.0');
eq('formatFixed负值保留', formatFixed(-1.25, 1), '-1.3');
var npcNeg = npcDetailModel({ id: 1, type: 'car', pitch: -0.00001,
  roll: 0.00001, steer: -0.0001, brake: 0, throttle: 0 }, {});
ok('NPC姿态无-0.0', npcNeg.rows.every(function (r) {
  return !r.value.includes('-0.0');
}));
ok('NPC car中文化', npcNeg.title.includes('车辆（car）'));
ok('NPC类型行中文化', npcNeg.rows.some(function (r) {
  return r.label === '类型' && r.value === '车辆（car）';
}));
// 复制真成功判定：clipboard 失败→textarea 回退查返回值
function fakeDoc(execResult) {
  var ta = { value: '', style: {}, setAttribute: function () {},
    select: function () {}, setSelectionRange: function () {},
    remove: function () { this.removed = true; } };
  return { createElement: function () { return ta; },
    body: { appendChild: function () {} },
    execCommand: function () { return execResult; }, _ta: ta };
}
var copyResults = [];
copyResults.push(await copyDiagText('x', {
  clipboard: { writeText: function () { return Promise.resolve(); } },
  document: fakeDoc(false) }));
copyResults.push(await copyDiagText('x', {
  clipboard: { writeText: function () { return Promise.reject(new Error('denied')); } },
  document: fakeDoc(true) }));
copyResults.push(await copyDiagText('x', {
  clipboard: { writeText: function () { return Promise.reject(new Error('denied')); } },
  document: fakeDoc(false) }));
copyResults.push(await copyDiagText('x', {
  clipboard: null, document: fakeDoc(true) })); // 非安全上下文
copyResults.push(await copyDiagText('x', {
  clipboard: null, document: fakeDoc(false) }));
eq('复制clipboard成功', copyResults[0], true);
eq('复制clipboard失败回退成功', copyResults[1], true);
eq('复制两路失败报false', copyResults[2], false);
eq('非安全上下文textarea成功', copyResults[3], true);
eq('非安全上下文execCommand false报失败', copyResults[4], false);
// 源码门禁：复制失败文案 + pill 焦点守护在位
var diagSrc = readFileSync(
  new URL('../tools/flowboard/js/diag.js', import.meta.url), 'utf8');
ok('复制失败文案在位', diagSrc.includes("'复制失败'"));
ok('无假成功 then(done,done)', !diagSrc.includes('then(done, done)'));
ok('pill焦点守护在位', diagSrc.includes('_pillFocusUntil'));
ok('pill停靠类在位', diagSrc.includes('diag-pill-docked'));


// ── R5 必须改 ──
// 工程5-例1 合并取最可见：historyOnly/diag:false 不吞 crit 活跃
var cv1 = createDiagCenter();
cv1.report({ level: 'info', source: 'training', key: 'k-hist',
  message: '训练状态接口离线', diag: false, historyOnly: true,
  event: true, toast: false, now: 0 });
cv1.report({ level: 'crit', source: 'training', key: 'k-crit',
  message: '训练状态接口离线', persistent: true, toast: false, now: 1000 });
eq('historyOnly先到不吞crit活跃', cv1.activeDiags().length, 1);
eq('合并级别取最可见crit', cv1.activeDiags()[0].level, 'crit');
eq('合并后diag可见', cv1.activeDiags()[0].diag, true);
eq('合并后非historyOnly', cv1.activeDiags()[0].historyOnly, false);
// 反序：crit 活跃先到，historyOnly 后到不许把行吞进历史
var cv2 = createDiagCenter();
cv2.report({ level: 'crit', source: 'training', key: 'k-crit',
  message: '训练状态接口离线', persistent: true, toast: false, now: 0 });
cv2.report({ level: 'info', source: 'training', key: 'k-hist',
  message: '训练状态接口离线', diag: false, historyOnly: true,
  event: true, toast: false, now: 1000 });
eq('historyOnly后到不吞crit活跃', cv2.activeDiags().length, 1);
eq('反序合并级别仍crit', cv2.activeDiags()[0].level, 'crit');
// 工程5-例2 persistent 合并清 event/autoResolveAt
var cv3 = createDiagCenter();
var evE = cv3.report({ level: 'warn', source: 'ops', key: 'k-ev',
  message: '运维状态接口离线', event: true, autoResolveMs: 5000,
  toast: false, now: 0 });
ok('事件型带autoResolveAt', evE.autoResolveAt > 0);
cv3.report({ level: 'warn', source: 'ops', key: 'k-persist',
  message: '运维状态接口离线', persistent: true, toast: false, now: 1000 });
eq('persistent合并清event', cv3.activeDiags()[0].event, false);
eq('persistent合并清autoResolveAt', cv3.activeDiags()[0].autoResolveAt, 0);
eq('persistent合并后tick不转历史', cv3.tick(999999), 0);
eq('persistent合并后仍活跃', cv3.activeDiags().length, 1);
// 工程5-例3 通用人话桶不作合并键 + detail 不同拼接保留首条
var cv4 = createDiagCenter();
cv4.report({ level: 'error', source: 'training', key: 'k1',
  message: 'Failed to fetch /api/training/status', detail: 'detail-A',
  toast: false, now: 0 });
cv4.report({ level: 'error', source: 'training', key: 'k2',
  message: 'Failed to fetch /api/training/jobs', detail: 'detail-B',
  toast: false, now: 1000 });
eq('通用桶同摘要不同原文不合并', cv4.activeDiags().length, 2);
var cv5 = createDiagCenter();
cv5.report({ level: 'warn', source: 'training', key: 'k1',
  message: '训练状态接口离线', detail: 'detail-A', toast: false, now: 0 });
cv5.report({ level: 'warn', source: 'training', key: 'k2',
  message: '训练状态接口离线', detail: 'detail-B', toast: false, now: 1000 });
eq('同文案合并只一行', cv5.activeDiags().length, 1);
eq('detail不同保留首条并拼接', cv5.activeDiags()[0].detail,
  'detail-A；detail-B');
// 别名 keys 封顶 8，主 key 保留
var cv6 = createDiagCenter();
for (var ki = 0; ki < 12; ki++) {
  cv6.report({ level: 'warn', source: 'training', key: 'alias-' + ki,
    message: '训练状态接口离线', toast: false, now: ki });
}
ok('别名keys封顶8', cv6.activeDiags()[0].keys.length <= 8);
ok('主key保留', cv6.activeDiags()[0].keys.includes('alias-0'));
// updateOnly 不存在口径：不新建不弹返回 null
var cuo = createDiagCenter();
eq('updateOnly不存在返回null', cuo.report({ level: 'crit',
  source: 'freshness', key: 'freshness', message: '连接断开',
  updateOnly: true, toastSync: true, now: 0 }), null);
eq('updateOnly不存在不新建', cuo.counts().total, 0);
eq('updateOnly不存在不弹Toast', cuo.visibleToasts(0).length, 0);
// Toast 快照不带秒级年龄，行文案保留年龄
var cta = createDiagCenter();
cta.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '数据陈旧 2分05秒，画面为最后已知状态', persistent: true, now: 0 });
eq('Toast不带秒级年龄', cta.visibleToasts(0)[0].toastMessage,
  '数据陈旧，画面为最后已知状态');
eq('诊断行保留年龄', cta.activeDiags()[0].message,
  '数据陈旧 2分05秒，画面为最后已知状态');
// NPC/节点全字段 _fmtFixed 消 -0.0 残留
var npcAllNeg = npcDetailModel({ id: 1, type: 'car', x: -0.01, y: -0.001,
  z: -0.04, speed: -0.01, vx: -0.01, vy: -0.01, length: -0.01,
  width: 1.8, height: 1.5, s: -0.01, d: -0.001, pitch: -0.00001,
  roll: -0.00001, mu_scale: -0.001, road_grade: -0.00001,
  target_vx: -0.01, lateral_offset: -0.001, confidence: 1.001 }, {});
ok('NPC全字段无-0残留', npcAllNeg.rows.every(function (r) {
  return !/-0(\.0+)?(?![\d])/.test(r.value.replace('-0.', '-0.'));
}));
ok('NPC位置-0归零', npcAllNeg.rows.some(function (r) {
  return r.label === '位置' && r.value.includes('x 0.0');
}));
var nodeNeg = nodeDetailModel({ name: 'n1', pid: 1,
  topics: [{ topic: '/a', freq: -0.01 }] },
  { threads: [{ name: 'n1_main', tid: 2, cpu_pct: -0.01 }] });
ok('节点freq/cpu无-0.0', JSON.stringify(nodeNeg).indexOf('-0.0') < 0);
ok('diag.js toFixed只剩_fmtFixed一处',
  (diagSrc.match(/\.toFixed\(/g) || []).length === 1);
// 工程6 复制三路：同步抛错 / 非Promise / appendChild抛错恒resolve boolean
var copyR5 = [];
copyR5.push(await copyDiagText('x', {
  clipboard: { writeText: function () { throw new Error('sync'); } },
  document: fakeDoc(true) })); // 同步抛错→回退成功
copyR5.push(await copyDiagText('x', {
  clipboard: { writeText: function () { throw new Error('sync'); } },
  document: fakeDoc(false) })); // 同步抛错→回退失败
copyR5.push(await copyDiagText('x', {
  clipboard: { writeText: function () { return undefined; } },
  document: fakeDoc(true) })); // 非Promise不算成功→回退判定
copyR5.push(await copyDiagText('x', {
  clipboard: { writeText: function () { return true; } },
  document: fakeDoc(false) })); // 非Promise true也不假成功
var throwDoc = fakeDoc(true);
throwDoc.body = { appendChild: function () { throw new Error('no body'); } };
copyR5.push(await copyDiagText('x', {
  clipboard: null, document: throwDoc })); // appendChild抛错
copyR5.push(await copyDiagText('x', {
  clipboard: { writeText: function () {
    return Promise.reject(new Error('denied')); } },
  document: throwDoc })); // clipboard reject + appendChild抛错
eq('复制同步抛错回退成功', copyR5[0], true);
eq('复制同步抛错回退失败resolve false', copyR5[1], false);
eq('复制非Promise回退判定', copyR5[2], true);
eq('复制非Promise true不假成功', copyR5[3], false);
eq('复制appendChild抛错resolve false', copyR5[4], false);
eq('复制reject+appendChild抛错resolve false', copyR5[5], false);
ok('按钮catch复制失败在位',
  diagSrc.includes('copyDiagText(text).then(show, function () { show(false); })'));
ok('pill实际矩形判定在位', diagSrc.includes('best.topoOverlap > 0'));
ok('summary每渲染同步在位', diagSrc.includes('_syncSummaryPill();\n  if (sig'));

// ── R6 必须改 ──
// 体验1 pill 缩略文案适配 168px 完整显示不硬截 + 避让集含拓扑提示条
eq('pill缩略文案完整', pillSummaryText(2, 'crit',
  '数据陈旧 37秒，画面为最后已知状态', true), '⚠ 诊断 2条·严重');
ok('pill缩略不带长文案硬截',
  pillSummaryText(12, 'warn', '训练状态接口离线', true).indexOf('…') < 0);
eq('pill非缩略保留文案', pillSummaryText(1, 'warn', '训练状态接口离线', false),
  '⚠ 诊断 1条·警告：训练状态接口离线');
ok('pill避让集含拓扑提示footer strip',
  diagSrc.includes("'.card-header, .topo-legend, #workspace-nav, #vis-layer-bar, #drive-hud'"));
ok('pill收窄同帧换缩略文案', diagSrc.includes('_applyPillText(summary);'));
// 工程4 别名合并 persistent 取或：双序 tick 61s 仍活跃
var cp1 = createDiagCenter();
cp1.report({ level: 'crit', source: 'training', key: 'p1',
  message: '训练状态接口离线', persistent: true, toast: false, now: 0 });
cp1.report({ level: 'warn', source: 'training', key: 'e1',
  message: '训练状态接口离线', persistent: false, event: true,
  autoResolveMs: 5000, toast: false, now: 1000 });
eq('别名persistent先到取或', cp1.activeDiags()[0].persistent, true);
eq('别名persistent先到清event', cp1.activeDiags()[0].event, false);
eq('别名persistent先到清autoResolve', cp1.activeDiags()[0].autoResolveAt, 0);
eq('别名persistent先到tick61s不转历史', cp1.tick(61000), 0);
eq('别名persistent先到tick61s仍活跃', cp1.activeDiags().length, 1);
var cp2 = createDiagCenter();
cp2.report({ level: 'warn', source: 'training', key: 'e1',
  message: '训练状态接口离线', event: true, autoResolveMs: 5000,
  toast: false, now: 0 });
cp2.report({ level: 'crit', source: 'training', key: 'p1',
  message: '训练状态接口离线', persistent: true, toast: false, now: 1000 });
eq('别名persistent后到取或', cp2.activeDiags()[0].persistent, true);
eq('别名persistent后到清event', cp2.activeDiags()[0].event, false);
eq('别名persistent后到tick61s不转历史', cp2.tick(61000), 0);
eq('别名persistent后到tick61s仍活跃', cp2.activeDiags().length, 1);
// toast() 未指定（persistent undefined + event true）不洗 persistent
var cp3 = createDiagCenter();
cp3.report({ level: 'warn', source: 'ops', key: 'p1',
  message: '运维状态接口离线', persistent: true, toast: false, now: 0 });
cp3.report({ level: 'warn', source: 'ops',
  message: '运维状态接口离线', persistent: undefined, event: true,
  toast: false, now: 1000 });
eq('未指定persistent别名不洗条件型', cp3.activeDiags()[0].persistent, true);
eq('未指定persistent tick61s仍活跃', cp3.tick(61000) + cp3.activeDiags().length, 1);
var appSrc = readFileSync(
  new URL('../tools/flowboard/js/app.js', import.meta.url), 'utf8');
ok('toast未指定persistent传undefined',
  appSrc.includes('persistent: opts.persistent != null ? !!opts.persistent : undefined'));
ok('toast带key未指定event传undefined',
  appSrc.includes('(opts.key ? undefined : true)'));
// 同 key 显式转换定版 + 未指定保持
var cp4 = createDiagCenter();
cp4.report({ level: 'warn', source: 'ops', key: 'k',
  message: '运维状态接口离线', persistent: true, toast: false, now: 0 });
cp4.report({ level: 'warn', source: 'ops', key: 'k',
  message: '运维状态接口离线', toast: false, now: 1000 });
eq('同key未指定保持persistent', cp4.activeDiags()[0].persistent, true);
cp4.report({ level: 'warn', source: 'ops', key: 'k',
  message: '运维状态接口离线', persistent: false, event: true,
  autoResolveMs: 5000, toast: false, now: 2000 });
eq('同key显式false转出persistent', cp4.activeDiags()[0].persistent, false);
eq('同key显式转换后tick61s转历史', cp4.tick(61000), 1);
var cp5 = createDiagCenter();
cp5.report({ level: 'warn', source: 'ops', key: 'k',
  message: '运维状态接口离线', event: true, autoResolveMs: 5000,
  toast: false, now: 0 });
cp5.report({ level: 'warn', source: 'ops', key: 'k',
  message: '运维状态接口离线', persistent: true, toast: false, now: 1000 });
eq('同key显式true转persistent清event', cp5.activeDiags()[0].event, false);
eq('同key显式true tick61s仍活跃', cp5.tick(61000) + cp5.activeDiags().length, 1);
// 工程5 updateOnly 只认 key/别名、不降级不覆盖
var cu1 = createDiagCenter();
cu1.report({ level: 'crit', source: 'training', key: 'k1',
  message: '训练状态接口离线', detail: 'detail-A', persistent: true,
  toast: false, now: 0 });
eq('updateOnly异key同文案不合并返回null', cu1.report({
  level: 'warn', source: 'training', key: 'k2',
  message: '训练状态接口离线', detail: 'detail-X',
  updateOnly: true, toast: false, now: 1000 }), null);
eq('updateOnly异key不新建', cu1.counts().total, 1);
eq('updateOnly异key不覆盖detail', cu1.activeDiags()[0].detail, 'detail-A');
cu1.report({ level: 'crit', source: 'training', key: 'k2',
  message: '训练状态接口离线', persistent: true, toast: false, now: 2000 });
var cuLow = cu1.report({ level: 'warn', source: 'training', key: 'k2',
  message: '低级别文案', detail: 'detail-X', updateOnly: true,
  toast: false, now: 3000 });
eq('updateOnly别名低级别不降级', cuLow.level, 'crit');
eq('updateOnly别名低级别不覆盖文案', cuLow.message, '训练状态接口离线');
eq('updateOnly别名低级别不覆盖detail', cuLow.detail, 'detail-A');
var cuSame = cu1.report({ level: 'crit', source: 'training', key: 'k1',
  message: '训练状态接口离线（刷新）', detail: '', updateOnly: true,
  toast: false, now: 4000 });
eq('updateOnly同级刷新文案', cuSame.message, '训练状态接口离线（刷新）');
eq('updateOnly空detail不清证据', cuSame.detail, 'detail-A');
// 工程6 具体桶逐字不同 message 拼 detail：HTTP 500 双路径
var ch1 = createDiagCenter();
ch1.report({ level: 'error', source: 'training', key: 'h1',
  message: 'HTTP 500 /api/training/status', detail: 'detail-A',
  toast: false, now: 0 });
ch1.report({ level: 'error', source: 'training', key: 'h2',
  message: 'HTTP 500 /api/training/jobs', detail: 'detail-B',
  toast: false, now: 1000 });
eq('HTTP500双路径合并只一行', ch1.activeDiags().length, 1);
ok('HTTP500首路径保留', ch1.activeDiags()[0].message.includes('/api/training/status'));
ok('HTTP500次路径拼detail', ch1.activeDiags()[0].detail.includes('/api/training/jobs'));
ok('HTTP500 detail-B拼入', ch1.activeDiags()[0].detail.includes('detail-B'));
ok('HTTP500行摘要detail-B可见',
  diagDetailSummary(ch1.activeDiags()[0].detail).includes('detail-B'));
ok('HTTP500行摘要次路径可见',
  diagDetailSummary(ch1.activeDiags()[0].detail).includes('/api/training/jobs'));
// 体验3 detail 拼接分段摘要：首段通用桶不吞 detail-B
ok('detail分段摘要detail-B可见',
  diagDetailSummary('Failed to fetch /api/training/status；detail-B')
    .includes('detail-B'));
eq('detail分段摘要去重',
  diagDetailSummary('detail-A；detail-A；detail-B'), 'detail-A；detail-B');
// 顺手 detail 拼接封顶
var cc1 = createDiagCenter();
for (var ci = 0; ci < 12; ci++) {
  cc1.report({ level: 'warn', source: 'training', key: 'cap-' + ci,
    message: '训练状态接口离线', detail: 'detail-' + ci,
    toast: false, now: ci });
}
ok('detail拼接段数封顶',
  cc1.activeDiags()[0].detail.split('；').length <= 8);
ok('detail拼接首段保留', cc1.activeDiags()[0].detail.startsWith('detail-0'));
ok('detail拼接省略标记', cc1.activeDiags()[0].detail.includes('更多详情已省略'));
var cc2 = createDiagCenter();
cc2.report({ level: 'warn', source: 'training', key: 'big-0',
  message: '训练状态接口离线', detail: 'x'.repeat(500),
  toast: false, now: 0 });
cc2.report({ level: 'warn', source: 'training', key: 'big-1',
  message: '训练状态接口离线', detail: 'y'.repeat(500),
  toast: false, now: 1000 });
ok('detail拼接总长封顶', cc2.activeDiags()[0].detail.length <= 820);
// 顺手 copy thenable getter 抛错回退
var thenGetter = {};
Object.defineProperty(thenGetter, 'then', {
  get: function () { throw new Error('then getter'); } });
eq('copy thenable getter抛错回退成功', await copyDiagText('x', {
  clipboard: { writeText: function () { return thenGetter; } },
  document: fakeDoc(true) }), true);
eq('copy thenable getter抛错回退失败resolve false',
  await copyDiagText('x', {
    clipboard: { writeText: function () { return thenGetter; } },
    document: fakeDoc(false) }), false);
var writeGetter = {};
Object.defineProperty(writeGetter, 'writeText', {
  get: function () { throw new Error('writeText getter'); } });
eq('copy writeText getter抛错回退成功', await copyDiagText('x', {
  clipboard: writeGetter, document: fakeDoc(true) }), true);

// ── R7 必须改：detail 入口统一封顶（首条/同 key 替换/updateOnly）──
// 首条 5000 字：首段截断+省略标记，总长 ≤800、段数 ≤8
var cd1 = createDiagCenter();
var cd1e = cd1.report({ level: 'warn', source: 'training', key: 'long-0',
  message: '训练状态接口离线', detail: 'x'.repeat(5000),
  toast: false, now: 0 });
ok('首条长detail总长封顶800', cd1e.detail.length <= 800);
ok('首条长detail段数封顶8', cd1e.detail.split('；').length <= 8);
ok('首条长detail首段截断保留', cd1e.detail.startsWith('x'.repeat(200)));
ok('首条长detail省略标记', cd1e.detail.includes('更多详情已省略'));
// 首条 5000 字 + 别名 detail-B：先截首段保后段证据，detail-B 不被挤掉
cd1.report({ level: 'warn', source: 'training', key: 'long-1',
  message: '训练状态接口离线', detail: 'detail-B',
  toast: false, now: 1000 });
eq('长首条别名合并只一行', cd1.activeDiags().length, 1);
ok('长首条别名detail-B保留', cd1.activeDiags()[0].detail.includes('detail-B'));
ok('长首条别名总长仍封顶800', cd1.activeDiags()[0].detail.length <= 800);
ok('长首条别名段数仍封顶8',
  cd1.activeDiags()[0].detail.split('；').length <= 8);
ok('长首条别名首段仍保留', cd1.activeDiags()[0].detail.startsWith('xxx'));
ok('长首条别名省略标记仍在',
  cd1.activeDiags()[0].detail.includes('更多详情已省略'));
ok('长首条别名行摘要detail-B可见',
  diagDetailSummary(cd1.activeDiags()[0].detail).includes('detail-B'));
// 首条单串 5000 字+后段：后段保全、首段截断
var cd2 = createDiagCenter();
var cd2e = cd2.report({ level: 'warn', source: 'training', key: 'long-2',
  message: '训练状态接口离线',
  detail: 'x'.repeat(5000) + '；detail-B', toast: false, now: 0 });
ok('首条单串后段detail-B保留', cd2e.detail.includes('detail-B'));
ok('首条单串总长封顶800', cd2e.detail.length <= 800);
// 同 key 替换长 detail：不许绕过封顶直入
var cd3 = createDiagCenter();
cd3.report({ level: 'warn', source: 'training', key: 'same',
  message: '训练状态接口离线', detail: 'detail-A',
  toast: false, now: 0 });
var cd3e = cd3.report({ level: 'warn', source: 'training', key: 'same',
  message: '训练状态接口离线', detail: 'y'.repeat(5000),
  toast: false, now: 1000 });
ok('同key替换长detail总长封顶800', cd3e.detail.length <= 800);
ok('同key替换长detail段数封顶8', cd3e.detail.split('；').length <= 8);
ok('同key替换长detail首段保留', cd3e.detail.startsWith('yyy'));
ok('同key替换长detail省略标记', cd3e.detail.includes('更多详情已省略'));
// updateOnly 长 detail：同封顶，toastSync 同步的 Toast 详情亦封顶
var cd4 = createDiagCenter();
cd4.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '连接断开，画面为最后已知状态', detail: 'SSE 断开',
  persistent: true, now: 0 });
var cd4e = cd4.report({ level: 'crit', source: 'freshness',
  key: 'freshness', message: '连接断开，画面为最后已知状态',
  detail: 'z'.repeat(5000), updateOnly: true, toastSync: true,
  toast: false, now: 1000 });
ok('updateOnly长detail总长封顶800', cd4e.detail.length <= 800);
ok('updateOnly长detail段数封顶8', cd4e.detail.split('；').length <= 8);
ok('updateOnly长detail首段保留', cd4e.detail.startsWith('zzz'));
ok('updateOnly长detail省略标记', cd4e.detail.includes('更多详情已省略'));
ok('updateOnly长detail Toast详情封顶800', cd4e.toastDetail.length <= 800);
// 首条多段超限：段数封顶、首段保留、省略标记
var cd5 = createDiagCenter();
var cd5e = cd5.report({ level: 'warn', source: 'training', key: 'segs',
  message: '训练状态接口离线',
  detail: Array.from({ length: 20 }, function (_, i) {
    return 'detail-' + i;
  }).join('；'),
  toast: false, now: 0 });
ok('首条多段段数封顶8', cd5e.detail.split('；').length <= 8);
ok('首条多段首段保留', cd5e.detail.startsWith('detail-0'));
ok('首条多段省略标记', cd5e.detail.includes('更多详情已省略'));
// 别名拼接 500+500：先截首段、后段保全，总长收紧到 800
var cd6 = createDiagCenter();
cd6.report({ level: 'warn', source: 'training', key: 'half-0',
  message: '训练状态接口离线', detail: 'x'.repeat(500),
  toast: false, now: 0 });
cd6.report({ level: 'warn', source: 'training', key: 'half-1',
  message: '训练状态接口离线', detail: 'y'.repeat(500),
  toast: false, now: 1000 });
ok('别名拼接总长封顶800', cd6.activeDiags()[0].detail.length <= 800);
ok('别名拼接后段保全', cd6.activeDiags()[0].detail.includes('y'.repeat(500)));
ok('别名拼接首段截断保留', cd6.activeDiags()[0].detail.startsWith('xxx'));
// 别名段数超限：新证据段保留、首段保留、段数封顶
ok('别名段数超限新段保留',
  cc1.activeDiags()[0].detail.includes('detail-11'));
// 未超限 detail 原文逐字保留（不改体验面）
var cd7 = createDiagCenter();
eq('未超限detail原文保留', cd7.report({
  level: 'warn', source: 'training', key: 'short',
  message: '训练状态接口离线', detail: 'detail-A； detail-B',
  toast: false, now: 0 }).detail, 'detail-A； detail-B');
// 顺手 demo 分支 SSE onerror 跳过 updateOnly crit（源码门禁）
var onerrorSrc = appSrc.slice(appSrc.indexOf('eventSource.onerror'),
  appSrc.indexOf('eventSource.onopen'));
var demoBranch = onerrorSrc.slice(0, onerrorSrc.indexOf('} else {'));
ok('demo onerror分支不报crit', !demoBranch.includes('reportDiagEvent'));
ok('非demo onerror仍报断连crit',
  onerrorSrc.includes("level: 'crit'") &&
  onerrorSrc.includes('updateOnly: true'));

// ── R8 必须改：别名子段段数封顶/空段洪水/emoji/2MB 有界提取 ──
var segCount = function (d) { return d.split('；').length; };
var hasLoneSurrogate = function (d) {
  for (var i = 0; i < d.length; i++) {
    var c = d.charCodeAt(i);
    if (c >= 0xD800 && c <= 0xDBFF &&
        !(d.charCodeAt(i + 1) >= 0xDC00 &&
          d.charCodeAt(i + 1) <= 0xDFFF)) return true;
    if (c >= 0xDC00 && c <= 0xDFFF &&
        !(d.charCodeAt(i - 1) >= 0xD800 &&
          d.charCodeAt(i - 1) <= 0xDBFF)) return true;
  }
  return false;
};
var aliasCenter = function (detailB) {
  var c = createDiagCenter();
  c.report({ level: 'warn', source: 'training', key: 'alias-0',
    message: '训练状态接口离线', detail: 'detail-A',
    toast: false, now: 0 });
  c.report({ level: 'warn', source: 'training', key: 'alias-1',
    message: '训练状态接口离线', detail: detailB,
    toast: false, now: 1000 });
  return c;
};
// 别名 detail 自带 20 子段：按子段计数封顶，末子段保留
var ce1 = aliasCenter(Array.from({ length: 20 }, function (_, i) {
  return 'sub-' + i;
}).join('；'));
var ce1d = ce1.activeDiags()[0].detail;
eq('别名20子段只一行', ce1.activeDiags().length, 1);
ok('别名20子段段数封顶8', segCount(ce1d) <= 8);
ok('别名20子段总长封顶800', ce1d.length <= 800);
ok('别名20子段首段保留', ce1d.startsWith('detail-A'));
ok('别名20子段末子段保留', ce1d.includes('sub-19'));
ok('别名20子段中段省略明示', !ce1d.includes('sub-10') &&
  ce1d.includes('更多详情已省略'));
// 别名 a；×2500：子段洪水同封顶
var ce2d = aliasCenter('a；'.repeat(2500)).activeDiags()[0].detail;
ok('别名a子段洪水段数封顶8', segCount(ce2d) <= 8);
ok('别名a子段洪水总长封顶800', ce2d.length <= 800);
ok('别名a子段洪水首段保留', ce2d.startsWith('detail-A'));
ok('别名a子段洪水省略标记', ce2d.includes('更多详情已省略'));
// 别名 ；×5000 空段洪水：无新证据，原文不动
eq('别名空段洪水原文不动',
  aliasCenter('；'.repeat(5000)).activeDiags()[0].detail,
  'detail-A');
// 首条 ；×5000 空段洪水：只落省略标记，不回 801 段分隔符
var ce3 = createDiagCenter();
var ce3e = ce3.report({ level: 'warn', source: 'training',
  key: 'empty-flood', message: '训练状态接口离线',
  detail: '；'.repeat(5000), toast: false, now: 0 });
ok('首条空段洪水段数封顶8', segCount(ce3e.detail) <= 8);
ok('首条空段洪水总长封顶800', ce3e.detail.length <= 800);
ok('首条空段洪水省略标记', ce3e.detail.includes('更多详情已省略'));
ok('首条空段洪水无分隔符串', !ce3e.detail.includes('；；'));
// 同 key 替换/ updateOnly 空段洪水同口径（全入口段数 ≤8）
var ce4 = createDiagCenter();
ce4.report({ level: 'warn', source: 'training', key: 'same-empty',
  message: '训练状态接口离线', detail: 'detail-A',
  toast: false, now: 0 });
var ce4e = ce4.report({ level: 'warn', source: 'training',
  key: 'same-empty', message: '训练状态接口离线',
  detail: '；'.repeat(5000), toast: false, now: 1000 });
ok('同key空段洪水段数封顶8', segCount(ce4e.detail) <= 8);
ok('同key空段洪水省略标记', ce4e.detail.includes('更多详情已省略'));
var ce5 = createDiagCenter();
ce5.report({ level: 'crit', source: 'freshness', key: 'freshness',
  message: '连接断开，画面为最后已知状态', detail: 'SSE 断开',
  persistent: true, now: 0 });
var ce5e = ce5.report({ level: 'crit', source: 'freshness',
  key: 'freshness', message: '连接断开，画面为最后已知状态',
  detail: '；'.repeat(5000), updateOnly: true, toastSync: true,
  toast: false, now: 1000 });
ok('updateOnly空段洪水段数封顶8', segCount(ce5e.detail) <= 8);
ok('updateOnly空段洪水Toast段数封顶8',
  segCount(ce5e.toastDetail) <= 8);
// 空段夹证据不丢：分隔符洪水后的 detail-B 仍上屏
var ce6 = createDiagCenter();
eq('空段夹证据保留', ce6.report({
  level: 'warn', source: 'training', key: 'empty-evidence',
  message: '训练状态接口离线',
  detail: '；'.repeat(100) + 'detail-B',
  toast: false, now: 0 }).detail, 'detail-B');
// emoji 截断不孤代理（首条/别名，奇偶偏移都覆盖）
var ce7 = createDiagCenter();
var ce7e = ce7.report({ level: 'warn', source: 'training',
  key: 'emoji-first', message: '训练状态接口离线',
  detail: 'xx' + '😀'.repeat(1000), toast: false, now: 0 });
ok('首条emoji总长封顶800', ce7e.detail.length <= 800);
ok('首条emoji无孤代理', !hasLoneSurrogate(ce7e.detail));
ok('首条emoji省略标记', ce7e.detail.includes('更多详情已省略'));
var ce8d = aliasCenter('x' + '😀'.repeat(1000))
  .activeDiags()[0].detail;
ok('别名emoji总长封顶800', ce8d.length <= 800);
ok('别名emoji无孤代理', !hasLoneSurrogate(ce8d));
ok('别名emoji首段保留', ce8d.startsWith('detail-A'));
// 2MB 有界提取：子段洪水/别名洪水封顶，长首段尾部证据保留
var ce9 = createDiagCenter();
var ce9e = ce9.report({ level: 'warn', source: 'training',
  key: 'huge-first', message: '训练状态接口离线',
  detail: 'a；'.repeat(1000000), toast: false, now: 0 });
ok('首条2MB子段洪水段数封顶8', segCount(ce9e.detail) <= 8);
ok('首条2MB子段洪水总长封顶800', ce9e.detail.length <= 800);
ok('首条2MB子段洪水省略标记', ce9e.detail.includes('更多详情已省略'));
var ce10d = aliasCenter('b；'.repeat(1000000))
  .activeDiags()[0].detail;
ok('别名2MB子段洪水段数封顶8', segCount(ce10d) <= 8);
ok('别名2MB子段洪水总长封顶800', ce10d.length <= 800);
ok('别名2MB子段洪水首段保留', ce10d.startsWith('detail-A'));
var ce11 = createDiagCenter();
var ce11e = ce11.report({ level: 'warn', source: 'training',
  key: 'huge-tail', message: '训练状态接口离线',
  detail: 'x'.repeat(2000000) + '；detail-B',
  toast: false, now: 0 });
ok('首条2MB长段总长封顶800', ce11e.detail.length <= 800);
ok('首条2MB长段尾部detail-B保留', ce11e.detail.includes('detail-B'));
ok('首条2MB长段省略标记', ce11e.detail.includes('更多详情已省略'));
// 防体验回退：未超限别名子段逐字拼接、重复单段去重不变
eq('未超限别名子段拼接保留',
  aliasCenter('detail-B；detail-C').activeDiags()[0].detail,
  'detail-A；detail-B；detail-C');
eq('别名重复单段去重不变',
  aliasCenter('detail-A').activeDiags()[0].detail, 'detail-A');

done();
