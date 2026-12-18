/**
 * flowboard_ops_perf.test.mjs — F3 运维 / F4 性能纯逻辑门禁
 * 只测 tools/flowboard/js/opsPerf.js（无 DOM）：
 *  escape / 五态徽标 / 采样口径 / 去重（同 pid 合并、同名不同 pid
 *  保留、疑似残留标注）/ 默认选中 / 线程归属 / 表单校验 /
 *  确认门文案 / 任务状态映射 / 焦点陷阱下标。
 * 跑法：node tests/flowboard_ops_perf.test.mjs
 */
import {
  escapeHtml, freshnessBadge, perfShouldSample, dedupePerfItems,
  pickDefaultPerf, findThreadOwner, validateTrainingForm, validateOpsForm,
  confirmSpec, jobStatus, nextFocusIndex,
} from '../tools/flowboard/js/opsPerf.js';
import { ok, eq, done } from './test-utils.mjs';

console.log('=== F3/F4 运维与性能纯逻辑门禁 ===\n');

// escape
eq('escape 标签', escapeHtml('<img src=x onerror="a">'), '&lt;img src=x onerror=&quot;a&quot;&gt;');
eq('escape 引号', escapeHtml("a'b\"c&d"), 'a&#39;b&quot;c&amp;d');
eq('escape null', escapeHtml(null), '');
eq('escape 数字', escapeHtml(42), '42');

// 五态徽标不借色
eq('live 徽标', freshnessBadge('live').cls, 'freshness-live');
ok('stale 徽标含年龄与最后已知', freshnessBadge('stale', '9秒').text.includes('9秒') &&
  freshnessBadge('stale', '9秒').text.includes('最后已知'));
eq('disconnected 徽标', freshnessBadge('disconnected').cls, 'freshness-disconnected');
eq('unknown 徽标', freshnessBadge('unknown').cls, 'freshness-unknown');
eq('demo 徽标', freshnessBadge('demo').cls, 'freshness-demo');
ok('未知状态按 unknown', freshnessBadge('bogus').cls === 'freshness-unknown');

// 采样口径：非 live/demo 不追加冻结值
ok('live 采样', perfShouldSample('live'));
ok('demo 采样', perfShouldSample('demo'));
ok('stale 不采样', !perfShouldSample('stale'));
ok('disconnected 不采样', !perfShouldSample('disconnected'));
ok('unknown 不采样', !perfShouldSample('unknown'));

// 去重：基线场景同名 flowmond 两 pid 保留，0MB/0线程标疑似残留
var base = dedupePerfItems('proc', [
  { pid: 1883083, name: 'flowmond', cpu_pct: 0, rss_kb: 9216, thread_count: 18 },
  { pid: 1890040, name: 'flowmond', cpu_pct: 0, rss_kb: 0, thread_count: 0 },
  { pid: 1890215, name: 'monitor_node', cpu_pct: 84.6, rss_kb: 53248, thread_count: 30 },
]);
eq('同名不同 pid 全保留', base.items.length, 3);
ok('正常行不标残留', !base.items[0]._suspect);
ok('0MB/0线程标疑似残留', base.items[1]._suspect);
var dup = dedupePerfItems('proc', [
  { pid: 10, name: 'a', cpu_pct: 5, rss_kb: 100, thread_count: 1 },
  { pid: 10, name: 'a', cpu_pct: 9, rss_kb: 200, thread_count: 2 },
  { pid: 0, name: 'bad', cpu_pct: 1 },
  { name: 'nopid', cpu_pct: 1 },
  null,
]);
eq('同 pid 合并为一行', dup.items.length, 1);
eq('合并保留 CPU 最高', dup.items[0].cpu_pct, 9);
eq('合并计数', dup.items[0]._dupCount, 2);
eq('无效条目丢弃计数', dup.dropped, 3);
var thr = dedupePerfItems('thread', [
  { tid: 7, name: 't', cpu_pct: 1 }, { tid: 7, name: 't', cpu_pct: 3 }, { tid: 8, name: 't', cpu_pct: 2 },
]);
eq('线程同 tid 合并、同名不同 tid 保留', thr.items.length, 2);

// 默认选中
eq('默认选 CPU 最高进程', pickDefaultPerf('proc', base.items), 1890215);
eq('默认选 CPU 最高线程', pickDefaultPerf('thread', thr.items), 7);
eq('空列表默认 null', pickDefaultPerf('proc', []), null);

// 线程归属：tid 精确优先于同名
var owner = findThreadOwner(99, 'flowsim', [
  { pid: 1, name: 'flowsim', rss_kb: 100, threads: [{ tid: 50 }] },
  { pid: 2, name: 'other', rss_kb: 200, threads: [{ tid: 99 }] },
]);
eq('tid 精确匹配所属进程', owner.proc.pid, 2);
eq('tid 匹配方式', owner.via, 'tid');
eq('同名退回匹配', findThreadOwner(1234, 'flowsim', [{ pid: 1, name: 'flowsim', threads: [] }]).via, 'name');
eq('找不到归属 null', findThreadOwner(1, 'x', []), null);

// 训练表单校验
var good = validateTrainingForm({ backend: 'torch', name: 'e2e_v1', init_from: 'm0', run_demo_seconds: '', epochs: '10', hidden: '' });
ok('合法训练表单', good.ok);
eq('可选字段留空 null', good.values.run_demo_seconds, null);
eq('epochs 规范化', good.values.epochs, 10);
ok('空模型名拒绝', !validateTrainingForm({ backend: 'torch', name: ' ' }).ok);
ok('模型名注入字符拒绝', !validateTrainingForm({ backend: 'torch', name: 'a;rm -rf' }).ok);
ok('epochs 非数字拒绝（旧版 NaN 直发）', !validateTrainingForm({ backend: 'torch', name: 'm', epochs: 'abc' }).ok);
ok('epochs 越界拒绝', !validateTrainingForm({ backend: 'torch', name: 'm', epochs: '0' }).ok);
ok('hidden 过小拒绝', !validateTrainingForm({ backend: 'tiny', name: 'm', hidden: '2' }).ok);
eq('tiny 忽略 init_from', validateTrainingForm({ backend: 'tiny', name: 'm', init_from: 'x' }).values.init_from, '');
ok('未知后端拒绝', !validateTrainingForm({ backend: 'cuda', name: 'm' }).ok);

// 运维表单校验
ok('bag 路径必填', !validateOpsForm('bag_replay_start', { path: '' }).ok);
ok('bag 路径合法', validateOpsForm('bag_replay_start', { path: '/tmp/demo.bag' }).ok);
ok('bag 路径换行拒绝', !validateOpsForm('bag_info', { path: '/tmp/a\nb' }).ok);
ok('评估模型必填', !validateOpsForm('learning_eval_start', { model: '', duration: '45' }).ok);
ok('评估时长越界拒绝', !validateOpsForm('learning_eval_start', { model: 'm', duration: '99999' }).ok);
var loop = validateOpsForm('learning_full_start', { backend: 'tiny', collect: '60', name: '', promote: true });
ok('闭环合法且 promote 透传', loop.ok && loop.values.promote === true && loop.values.collect === 60);
ok('闭环模型名非法拒绝', !validateOpsForm('learning_full_start', { backend: 'tiny', collect: '60', name: 'a b' }).ok);

// 确认门：每个危险操作都有文案含参数与副作用，未知操作 null
['training_start', 'training_promote', 'bag_replay_start', 'bag_replay_stop',
 'learning_eval_start', 'learning_full_start', 'learning_stop'].forEach(function (a) {
  var spec = confirmSpec(a, { name: 'm1', path: '/tmp/x.bag', model: 'm1', duration: 45, collect: 60, backend: 'tiny' });
  ok('确认门 ' + a, !!spec && spec.lines.length >= 1 && spec.confirmText.length > 0);
  ok('确认门 ' + a + ' 写副作用', spec.lines.join(' ').includes('副作用'));
});
ok('训练确认含参数摘要', confirmSpec('training_start', { backend: 'torch', name: 'm1', epochs: 3 }).lines.join(' ').includes('m1'));
ok('未知操作无确认门（不得绕过）', confirmSpec('rm_rf', {}) === null);

// 任务状态映射
eq('无 job 是无任务', jobStatus(null).key, 'none');
eq('空 job 是无任务', jobStatus({}).key, 'none');
eq('running 优先', jobStatus({ running: true, pid: 5, error: 'x' }).key, 'running');
ok('running 带 pid', jobStatus({ running: true, pid: 5 }).label.includes('5'));
eq('error 失败', jobStatus({ running: false, error: 'boom' }).key, 'failed');
eq('rc0 完成', jobStatus({ running: false, returncode: 0 }).key, 'done');
eq('rc 非零失败', jobStatus({ running: false, returncode: 2 }).key, 'failed');
eq('仅 running:false 是空闲', jobStatus({ running: false }).key, 'idle');

// 焦点陷阱
eq('Tab 前进', nextFocusIndex(3, 0, false), 1);
eq('Tab 末尾回绕', nextFocusIndex(3, 2, false), 0);
eq('Shift+Tab 后退', nextFocusIndex(3, 1, true), 0);
eq('Shift+Tab 首个回绕', nextFocusIndex(3, 0, true), 2);
eq('焦点不在列表 Tab 去首个', nextFocusIndex(3, -1, false), 0);
eq('焦点不在列表 Shift+Tab 去末个', nextFocusIndex(3, -1, true), 2);
eq('空列表 -1', nextFocusIndex(0, -1, false), -1);

done();
