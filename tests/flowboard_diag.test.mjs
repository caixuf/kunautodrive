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
  createDiagCenter, formatClock,
} from '../tools/flowboard/js/diag.js';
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
eq('crit toast 不自动消失', toastDurationMs('crit'), Infinity);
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
ok('crit toast 不自动消失', c.visibleToasts(5000 + 10 * 60 * 1000).length === 1);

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
eq('NPC 无字段明示', npcEmpty.rows[0].value, '无更多字段');
var npcPartial = npcDetailModel({ id: 'a"><img', speed: 'fast' }, {});
ok('NPC 非数速度不编造',
  !npcPartial.rows.some(function (r) { return r.label === '速度'; }));

done();
