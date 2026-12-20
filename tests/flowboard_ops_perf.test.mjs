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
  validateModelName, confirmSpec, jobStatus, nextFocusIndex,
  decodeJsonResponse, assertTrainingStatus, assertOpsStatus, humanizeApiError,
  createInFlightGuard, pollDelayMs, shouldStopPolling, sortPerfByCpu,
  perfListSignature, sameNameCounts, loadTone, dropRatePct, fmtMemMB,
  memChartScale, axisMaxWithHeadroom, assertExecResponse, validateJobShape,
  isUnknownOutcome, sysmonIssues, numOrNull, lastSegmentValues,
  bagInfoSummaryLines, bagInfoFullText,
} from '../tools/flowboard/js/opsPerf.js';
import { readFileSync } from 'node:fs';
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
eq('同名唯一退回匹配', findThreadOwner(1234, 'flowsim', [{ pid: 1, name: 'flowsim', threads: [] }]).via, 'name');
var amb = findThreadOwner(1234, 'flowmond', [{ pid: 1, name: 'flowmond', threads: [] }, { pid: 2, name: 'flowmond', threads: [] }]);
ok('同名多条判未知不断言归属', amb.via === 'ambiguous' && amb.proc === null && amb.count === 2);
eq('找不到归属 null', findThreadOwner(1, 'x', []), null);

// 训练表单校验
var good = validateTrainingForm({ backend: 'torch', name: 'e2e_v1', init_from: 'm0', known_models: ['m0'], run_demo_seconds: '', epochs: '10', hidden: '' });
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
 'learning_eval_start', 'learning_full_start', 'learning_stop', 'bag_info'].forEach(function (a) {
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

// ── R2 假成功负例：HTTP500+ok:false / null / 空对象 / 非JSON 不得空闲 ──
ok('HTTP500+{ok:false} 查询失败', !decodeJsonResponse(500, false, '{"ok":false,"error":"boom"}').ok);
ok('HTTP200+{ok:false} 查询失败', !decodeJsonResponse(200, true, '{"ok":false,"error":"boom"}').ok);
ok('null 查询失败', !decodeJsonResponse(200, true, 'null').ok);
ok('空对象查询失败', !decodeJsonResponse(200, true, '{}').ok);
ok('非JSON查询失败', !decodeJsonResponse(200, true, 'usage: modelctl.py --json').ok);
ok('数组查询失败', !decodeJsonResponse(200, true, '[]').ok);
ok('合法 ops 形状通过', decodeJsonResponse(200, true, '{"ok":true,"jobs":{}}').ok);
ok('训练空形状拒绝', !assertTrainingStatus({}).ok);
ok('训练 null 拒绝', !assertTrainingStatus(null).ok);
ok('训练 job 形状通过', assertTrainingStatus({ job: { running: false }, models: [] }).ok);
ok('R3 部分形状 {models:[]} 拒绝', !assertTrainingStatus({ models: [] }).ok);
ok('R3 部分形状 {job:{}} 拒绝', !assertTrainingStatus({ job: {}, models: [] }).ok);
ok('R3 {job:"running"} 拒绝', !assertTrainingStatus({ job: 'running', models: [] }).ok);
ok('R3 job.running 非 boolean 拒绝', !assertTrainingStatus({ job: { running: 'false' }, models: [] }).ok);
ok('R3 models 缺失拒绝', !assertTrainingStatus({ job: { running: false } }).ok);
ok('R3 models 元素非对象拒绝', !assertTrainingStatus({ job: { running: false }, models: ['m0'] }).ok);
ok('R3 models 元素 name 非字符串拒绝', !assertTrainingStatus({ job: { running: false }, models: [{ name: 3 }] }).ok);
ok('R3 log_tail 非字符串数组拒绝', !assertTrainingStatus({ job: { running: false, log_tail: [1] }, models: [] }).ok);
ok('R3 log_tail 合法通过', assertTrainingStatus({ job: { running: true, log_tail: ['a'] }, models: [{ name: 'm0' }] }).ok);
ok('运维缺 jobs 拒绝', !assertOpsStatus({ ok: true }).ok);
ok('运维 jobs 无已知任务拒绝', !assertOpsStatus({ jobs: { other: {} } }).ok);
ok('R3 运维只有 bag 合法不再通过（缺 learning_loop）', !assertOpsStatus({ jobs: { bag_replay: { running: false } } }).ok);
ok('R3 运维任务 null 拒绝', !assertOpsStatus({ jobs: { bag_replay: null, learning_loop: { running: false } } }).ok);
ok('R3 运维 running 非 boolean 拒绝', !assertOpsStatus({ jobs: { bag_replay: { running: 0 }, learning_loop: { running: false } } }).ok);
ok('运维双任务齐全合法通过', assertOpsStatus({ jobs: { bag_replay: { running: false }, learning_loop: { running: false } } }).ok);
ok('原始报错改人话', humanizeApiError('usage: modelctl.py error: unrecognized arguments: --json').includes('无法识别'));
ok('HTTP500 人话', humanizeApiError('HTTP 500').includes('后端服务出错'));

// R2 校验补强
ok('未知 ops action 报错', !validateOpsForm('rm_rf', {}).ok);
ok('停止类 action 合法', validateOpsForm('bag_replay_stop', {}).ok);
ok('Bag 路径控制字符拒绝', !validateOpsForm('bag_info', { path: '/tmp/a\u0001b' }).ok);
ok('init_from 非法名拒绝', !validateTrainingForm({ backend: 'torch', name: 'm', init_from: 'a;b' }).ok);
ok('init_from 不在模型列表拒绝', !validateTrainingForm({ backend: 'torch', name: 'm', init_from: 'ghost', known_models: ['m0'] }).ok);
ok('init_from 在模型列表通过', validateTrainingForm({ backend: 'torch', name: 'm', init_from: 'm0', known_models: ['m0'] }).ok);
ok('R3 init_from known 为空拒绝 ghost', !validateTrainingForm({ backend: 'torch', name: 'm', init_from: 'ghost', known_models: [] }).ok);
ok('R3 init_from known 未知拒绝', !validateTrainingForm({ backend: 'torch', name: 'm', init_from: 'ghost' }).ok);
ok('R3 init_from 空值不依赖 known', validateTrainingForm({ backend: 'torch', name: 'm', init_from: '', known_models: [] }).ok);
ok('上线模型名校验', validateModelName('m1') && !validateModelName('a b') && !validateModelName(''));

// R2 防重入 / 轮询退避
var guard = createInFlightGuard();
ok('防重入首次获取', guard.tryAcquire('ops'));
ok('防重入重复拒绝', !guard.tryAcquire('ops'));
guard.release('ops');
ok('防重入释放后可再获取', guard.tryAcquire('ops'));
eq('轮询无失败基础间隔', pollDelayMs(0, 2000), 2000);
ok('轮询失败退避递增', pollDelayMs(2, 2000) > pollDelayMs(1, 2000));
ok('轮询退避封顶', pollDelayMs(99, 2000) <= 30000);
ok('轮询连续失败上限停', shouldStopPolling(8) && !shouldStopPolling(7));

// R2 性能排序/签名/同名/阈值/单位
eq('列表按 CPU 降序', sortPerfByCpu([{pid:1,cpu_pct:5},{pid:2,cpu_pct:50}])[0].pid, 2);
ok('签名纳入 name', perfListSignature('proc', [{pid:1,name:'a'}]) !== perfListSignature('proc', [{pid:1,name:'b'}]));
ok('签名纳入 suspect', perfListSignature('proc', [{pid:1,name:'a',_suspect:true}]) !== perfListSignature('proc', [{pid:1,name:'a'}]));
ok('签名纳入 dupCount', perfListSignature('proc', [{pid:1,name:'a',_dupCount:2}]) !== perfListSignature('proc', [{pid:1,name:'a',_dupCount:1}]));
eq('同名计数', sameNameCounts([{name:'flowmond'},{name:'flowmond'},{name:'x'}]).flowmond, 2);
eq('负载按核数过载', loadTone(24, 10), 'crit');
eq('负载按核数正常', loadTone(3, 10), 'ok');
ok('丢包率计算', Math.abs(dropRatePct(1, 99) - 1) < 1e-9);
eq('无数据丢包率 null', dropRatePct(0, 0), null);
eq('内存 GB 统一', fmtMemMB(2048), '2.00GB');
eq('内存图 GB 缩放', memChartScale(2048).unit, 'GB');
ok('轴留余量', axisMaxWithHeadroom(100, null) >= 115);
eq('固定轴不缩', axisMaxWithHeadroom(50, 100), 100);

// R2 五态样式齐全（读 CSS 断言，防 live 借色回归）
var css = readFileSync(new URL('../tools/flowboard/css/style.css', import.meta.url), 'utf8');
['live', 'stale', 'disconnected', 'unknown', 'demo'].forEach(function(st) {
  ok('徽标样式 freshness-' + st, css.includes('.freshness-badge.freshness-' + st));
});
ok('live 徽标绿', /\.freshness-badge\.freshness-live\{[^}]*var\(--success\)/.test(css));
ok('live 卡片圆点绿', css.includes('body[data-freshness="live"] .ws-operate'));
ok('stale 离线 chip 保留红', css.includes('.ops-node-chip.is-off'));

// ── R3 执行响应校验 / 签名顺序无关 / 数值校验 ──
ok('R3 exec {error} 拒绝', !assertExecResponse({ error: 'boom' }).ok);
ok('R3 exec ok:"false" 拒绝', !assertExecResponse({ ok: 'false' }).ok);
ok('R3 exec ok:"true" 拒绝', !assertExecResponse({ ok: 'true' }).ok);
ok('R3 exec 无显式字段拒绝', !assertExecResponse({ foo: 1 }).ok);
ok('R4 exec 启动 ok:true 通过', assertExecResponse({ ok: true }, 'training_start').ok);
ok('R4 exec 启动 job.running 通过', assertExecResponse({ job: { running: true } }, 'training_start').ok);
ok('R4 exec 非法 job 拒绝', !assertExecResponse({ job: {} }, 'training_start').ok);
ok('R4 exec message 不能单独作成功', !assertExecResponse({ message: 'done' }, 'training_start').ok);
ok('R4 exec {message:failed} 启动拒绝', !assertExecResponse({ message: 'failed to start' }, 'bag_replay_start').ok);
ok('R4 exec {output:ERROR} 启动拒绝', !assertExecResponse({ output: 'ERROR' }, 'learning_full_start').ok);
ok('R4 exec {model:m0} 启动拒绝', !assertExecResponse({ model: 'm0' }, 'training_start').ok);
ok('R4 exec {promoted:m0} 上线拒绝', !assertExecResponse({ promoted: 'm0' }, 'training_promote').ok);
ok('R4 exec {job:running:false} 启动拒绝', !assertExecResponse({ job: { running: false } }, 'training_start').ok);
ok('R4 exec jobs 对应任务未跑启动拒绝', !assertExecResponse({ jobs: { bag_replay: { running: false }, learning_loop: { running: true } } }, 'bag_replay_start').ok);
ok('R4 exec jobs 对应任务在跑启动通过', assertExecResponse({ jobs: { bag_replay: { running: true }, learning_loop: { running: false } } }, 'bag_replay_start').ok);
ok('R4 exec 停止 running:false 通过', assertExecResponse({ jobs: { bag_replay: { running: false }, learning_loop: { running: false } } }, 'bag_replay_stop').ok);
ok('R4 exec 停止仍在跑拒绝', !assertExecResponse({ jobs: { bag_replay: { running: true }, learning_loop: { running: false } } }, 'bag_replay_stop').ok);
ok('R4 exec 上线 ok:true 通过', assertExecResponse({ ok: true, promoted: 'm0' }, 'training_promote').ok);
ok('R4 exec bag_info output 单独拒绝', !assertExecResponse({ output: 'topics: 3' }, 'bag_info').ok);
ok('R4 exec bag_info ok:true 通过', assertExecResponse({ ok: true, output: 'topics: 3' }, 'bag_info').ok);
ok('R4 exec 未知 action 拒绝', !assertExecResponse({ ok: true }, 'rm_rf').ok);
ok('R4 exec 无 action 拒绝', !assertExecResponse({ ok: true }).ok);
ok('R4 exec ok:true 带坏 job 拒绝', !assertExecResponse({ ok: true, job: { running: 'yes' } }, 'training_start').ok);
ok('R4 exec ok:true 带坏 models 拒绝', !assertExecResponse({ ok: true, job: { running: true }, models: [{ name: 3 }] }, 'training_start').ok);
ok('R4 exec ok:true 带坏 log_tail 拒绝', !assertExecResponse({ ok: true, job: { running: true, log_tail: [1] } }, 'training_start').ok);
ok('R4 exec job.error 拒绝', !assertExecResponse({ job: { running: false, error: 'boom' } }, 'bag_replay_stop').ok);
ok('R3 decode {error} 拒绝', !decodeJsonResponse(200, true, '{"error":"boom"}').ok);
ok('R3 decode ok:"false" 拒绝', !decodeJsonResponse(200, true, '{"ok":"false","jobs":{}}').ok);
eq('R3 签名与顺序无关',
  perfListSignature('proc', [{pid:1,name:'a'},{pid:2,name:'b'}]),
  perfListSignature('proc', [{pid:2,name:'b'},{pid:1,name:'a'}]));
ok('R3 签名含 _thisChain',
  perfListSignature('proc', [{pid:1,name:'a',_thisChain:true}]) !==
  perfListSignature('proc', [{pid:1,name:'a'}]));
var badNums = dedupePerfItems('proc', [
  { pid: 1, name: 'a', cpu_pct: 'high', rss_kb: 1, thread_count: 1 },
  { pid: 2, name: 'b', cpu_pct: -1, rss_kb: 1, thread_count: 1 },
  { pid: 3, name: 'c', cpu_pct: 1, rss_kb: NaN, thread_count: 1 },
  { pid: 4, name: 'd', cpu_pct: 1, rss_kb: 10, thread_count: 1 },
]);
eq('R3 数值字段异常条目丢弃', badNums.dropped, 3);
eq('R3 数值合法条目保留', badNums.items.length, 1);
ok('R3 jobStatus running 非 boolean 未知', jobStatus({ running: 'yes' }).key === 'unknown');
ok('R3 validateJobShape 空对象报错', !!validateJobShape({}));

// ── R4 未知结果判定 / sysmon 守卫 / 原型污染 / 签名碰撞 / 跨段平均 ──
ok('R4 POST 502 未知', isUnknownOutcome('POST', { status: 502 }));
ok('R4 POST 503 未知', isUnknownOutcome('POST', { status: 503 }));
ok('R4 POST 504 未知', isUnknownOutcome('POST', { status: 504 }));
ok('R4 POST 500 未知', isUnknownOutcome('POST', { status: 500, kind: 'http' }));
ok('R4 POST 非JSON 未知', isUnknownOutcome('POST', { status: 200, kind: 'non-json' }));
ok('R4 POST 400 明确拒绝不未知', !isUnknownOutcome('POST', { status: 400, kind: 'http' }));
ok('R4 GET 500 不未知', !isUnknownOutcome('GET', { status: 500 }));
ok('R4 POST 超时未知', isUnknownOutcome('POST', { timeout: true }));
eq('R4 sysmon 合法无异常', sysmonIssues({ cpu_total_pct: 1, cpu_count: 8, procs: [] }).length, 0);
ok('R4 sysmon 字符串数值异常', sysmonIssues({ cpu_total_pct: 'high' }).includes('cpu_total_pct'));
ok('R4 sysmon 负数异常', sysmonIssues({ load1: -1 }).includes('load1'));
ok('R4 sysmon procs 非数组异常', sysmonIssues({ procs: {} }).includes('procs'));
eq('R4 numOrNull null', numOrNull(null), null);
eq('R4 numOrNull 字符串', numOrNull('3'), null);
eq('R4 numOrNull 合法', numOrNull(3), 3);
var protoCounts = sameNameCounts([{ name: '__proto__' }, { name: '__proto__' }, { name: 'constructor' }]);
eq('R4 sameNameCounts __proto__ 计数', protoCounts['__proto__'], 2);
eq('R4 sameNameCounts constructor 计数', protoCounts['constructor'], 1);
ok('R4 原型未污染', ({}).polluted === undefined && Object.prototype.polluted === undefined);
ok('R4 签名防碰撞斜杠名',
  perfListSignature('proc', [{ pid: 1, name: 'a/0/1//0/1' }]) !==
  perfListSignature('proc', [{ pid: 1, name: 'a', _dupCount: 1 }]));
eq('R4 平均不跨段', lastSegmentValues([{v:100},{v:null},{v:10},{v:20}]).join(','), '10,20');
eq('R4 末段断点后为空', lastSegmentValues([{v:100},{v:null}]).length, 0);
var nullNums = dedupePerfItems('proc', [
  { pid: 1, name: 'a', cpu_pct: null, rss_kb: 1, thread_count: 1 },
  { pid: 2, name: 'b', cpu_pct: 1, rss_kb: null, thread_count: 1 },
  { pid: 3, name: 'c', cpu_pct: 1 },
  { pid: 4, name: 'd', cpu_pct: 1, rss_kb: 10, thread_count: 1 },
]);
eq('R4 数值 null/缺失丢弃不明示画0', nullNums.dropped, 3);
eq('R4 数值齐全保留', nullNums.items.length, 1);
var ambTid = findThreadOwner(7, 't', [
  { pid: 1, name: 'a', threads: [{ tid: 7 }] },
  { pid: 2, name: 'b', threads: [{ tid: 7 }] },
]);
ok('R4 owner tid 多条 ambiguous', ambTid.via === 'ambiguous' && ambTid.proc === null && ambTid.count === 2);
ok('R4 metrics mse 字符串拒绝',
  !assertTrainingStatus({ job: { running: false }, models: [{ name: 'm', metrics: { mse: 'x' } }] }).ok);


// ── R5 POST 200 含糊形状标未知 / 明确拒绝不标 / 矛盾响应 ──
['{}', 'null', '[]', '"ok"', '{"ok":123}', '123', 'true'].forEach(function (body) {
  var d = decodeJsonResponse(200, true, body);
  ok('R5 decode 含糊形状 ' + body + ' kind=shape+status', !d.ok && d.kind === 'shape' && d.status === 200);
  ok('R5 POST 含糊形状 ' + body + ' 标结果未知', isUnknownOutcome('POST', d));
  ok('R5 GET 含糊形状 ' + body + ' 不标未知', !isUnknownOutcome('GET', d));
});
var rej1 = decodeJsonResponse(200, true, '{"ok":false,"error":"bad name"}');
ok('R5 ok:false 明确拒绝 kind=rejected', !rej1.ok && rej1.kind === 'rejected' && rej1.status === 200);
ok('R5 ok:false 不标未知可重试', !isUnknownOutcome('POST', rej1));
var rej2 = decodeJsonResponse(200, true, '{"error":"bad name"}');
ok('R5 error 明确拒绝不标未知', rej2.kind === 'rejected' && !isUnknownOutcome('POST', rej2));
var contra1 = decodeJsonResponse(200, true, '{"ok":true,"error":"boom"}');
ok('R5 ok:true+error 矛盾 shape 标未知', contra1.kind === 'shape' && isUnknownOutcome('POST', contra1));
var contra2 = decodeJsonResponse(200, true, '{"ok":false,"job":{"running":true}}');
ok('R5 ok:false+job在跑 矛盾 shape 标未知', contra2.kind === 'shape' && isUnknownOutcome('POST', contra2));
ok('R5 POST shape 直判未知', isUnknownOutcome('POST', { status: 200, kind: 'shape' }));
ok('R5 POST rejected 直判不未知', !isUnknownOutcome('POST', { status: 200, kind: 'rejected' }));
// 执行证据契约：无 job 时 ok:true=受理；带 job 只认 job，矛盾 shape
ok('R5 启动 ok:true 无 job 受理通过', assertExecResponse({ ok: true }, 'training_start').ok);
var cStart = assertExecResponse({ ok: true, job: { running: false } }, 'training_start');
ok('R5 启动 ok:true+job未跑 矛盾 shape', !cStart.ok && cStart.kind === 'shape');
var cStop = assertExecResponse({ ok: true, jobs: { bag_replay: { running: true }, learning_loop: { running: false } } }, 'bag_replay_stop');
ok('R5 停止 ok:true+job仍跑 矛盾 shape', !cStop.ok && cStop.kind === 'shape');
ok('R5 停止 ok:true 无 job 受理通过', assertExecResponse({ ok: true }, 'bag_replay_stop').ok);
var cProm = assertExecResponse({ ok: true, promoted: false }, 'training_promote');
ok('R5 上线 ok:true+promoted:false 矛盾 shape', !cProm.ok && cProm.kind === 'shape');
var cRej = assertExecResponse({ ok: false, error: 'no' }, 'training_start');
ok('R5 exec 明确拒绝 kind=rejected', !cRej.ok && cRej.kind === 'rejected');
var cAmb = assertExecResponse({ message: 'done' }, 'training_start');
ok('R5 exec 含糊 message kind=shape', !cAmb.ok && cAmb.kind === 'shape');
var cJobErr = assertExecResponse({ job: { running: false, error: 'boom' } }, 'bag_replay_stop');
ok('R5 exec job.error 明确拒绝 rejected', !cJobErr.ok && cJobErr.kind === 'rejected');
// R5 CSS 口径：断连存活灰/离线红、面板不等高、footer 非 sticky、本段平均文案在 app
ok('R5 CSS 断连存活 chip 灰', css.includes('body[data-freshness="disconnected"] .ops-node-chip.is-alive'));
ok('R5 CSS 离线 chip 红底', /\.ops-node-chip\.is-off,[\s\S]*?color-mix\(in srgb,var\(--danger\) 14%/.test(css));
ok('R6 CSS 三列等高对齐底边（取代 R5 不等高口径）', css.includes('.ws-operate .ops-cols{align-items:stretch}'));
ok('R5 CSS modal-footer 滚动流外', css.includes('.modal-footer{flex-shrink:0'));
ok('R5 CSS 暗示条非 sticky', css.includes('.scroll-hint{position:static'));
ok('R5 CSS pill 单行省略', css.includes('.perf-chip{white-space:nowrap'));
var appSrc = readFileSync(new URL('../tools/flowboard/js/app.js', import.meta.url), 'utf8');
ok('R5 平均口径标本段平均', appSrc.includes("'本段平均 '") && appSrc.includes("var avgText = '本段平均 '"));
ok('R5 sysmon 消失断点钩子', appSrc.includes('_perfNoteSysmon') && appSrc.includes('_perfHadSysmon === true && !has'));
ok('R5 列表签名建行后推进', appSrc.indexOf('_perfListSig = sig; // 建行成功后才推进签名') >
  appSrc.indexOf('try {', appSrc.indexOf('function _renderPerfList')));
ok('R5 确认执行前复检 ops', appSrc.includes('确认执行前复检 running/idle'));
ok('R5 标题任务模型口径', appSrc.includes('任务模型：'));
var idxSrc = readFileSync(new URL('../tools/flowboard/index.html', import.meta.url), 'utf8');
ok('R5 训练动作条在 footer', idxSrc.indexOf('modal-footer') < idxSrc.indexOf('id="train-start-btn"') &&
  idxSrc.indexOf('id="train-start-btn"') < idxSrc.indexOf('id="train-confirm"'));


// ── R6 job.error 矛盾响应：与 running/ok 证据并存判 shape 未知
// 禁重提；仅 running:false 且无 ok:true 才 rejected；jobs[x] 同口径 ──
var je1 = assertExecResponse({ ok: true, job: { running: true, error: 'boom' } }, 'training_start');
ok('R6 {ok:true,job:{running:true,error}} shape 未知', !je1.ok && je1.kind === 'shape' && isUnknownOutcome('POST', je1));
var je2 = assertExecResponse({ job: { running: true, error: 'boom' } }, 'training_start');
ok('R6 {job:{running:true,error}} shape 未知', !je2.ok && je2.kind === 'shape' && isUnknownOutcome('POST', je2));
var je3 = assertExecResponse({ ok: true, job: { running: false, error: 'boom' } }, 'training_start');
ok('R6 {ok:true,job:{running:false,error}} shape 未知', !je3.ok && je3.kind === 'shape' && isUnknownOutcome('POST', je3));
var je4 = assertExecResponse({ job: { running: false, error: 'boom' } }, 'training_start');
ok('R6 {job:{running:false,error}} 无 ok 明确拒绝不未知', !je4.ok && je4.kind === 'rejected' && !isUnknownOutcome('POST', je4));
var je5 = assertExecResponse({ ok: true, jobs: { bag_replay: { running: true, error: 'boom' }, learning_loop: { running: false } } }, 'bag_replay_start');
ok('R6 ops {ok:true,jobs.bag:{running:true,error}} shape 未知', !je5.ok && je5.kind === 'shape' && isUnknownOutcome('POST', je5));
var je6 = assertExecResponse({ jobs: { bag_replay: { running: true, error: 'boom' }, learning_loop: { running: false } } }, 'bag_replay_start');
ok('R6 ops {jobs.bag:{running:true,error}} shape 不报成功', !je6.ok && je6.kind === 'shape');
var je7 = assertExecResponse({ ok: true, jobs: { bag_replay: { running: false, error: 'boom' }, learning_loop: { running: false } } }, 'bag_replay_stop');
ok('R6 ops 停止 {ok:true,jobs.bag:{running:false,error}} shape 未知', !je7.ok && je7.kind === 'shape' && isUnknownOutcome('POST', je7));
var je8 = assertExecResponse({ jobs: { bag_replay: { running: false, error: 'boom' }, learning_loop: { running: false } } }, 'bag_replay_stop');
ok('R6 ops 停止 {jobs.bag:{running:false,error}} 无 ok 明确拒绝', !je8.ok && je8.kind === 'rejected' && !isUnknownOutcome('POST', je8));
var je9 = assertExecResponse({ jobs: { bag_replay: { running: false }, learning_loop: { running: true, error: 'boom' } } }, 'learning_full_start');
ok('R6 ops learning error+在跑 shape 不忽略报成功', !je9.ok && je9.kind === 'shape');
var je10 = assertExecResponse({ jobs: { bag_replay: { running: false, error: 'a' }, learning_loop: { running: true, error: 'b' } } }, 'bag_replay_stop');
ok('R6 ops 多条 error shape 优先于 rejected', !je10.ok && je10.kind === 'shape');
var je11 = assertExecResponse({ ok: true, job: { running: false, error: 'boom' } }, 'training_promote');
ok('R6 promote {ok:true,job.error} shape 未知', !je11.ok && je11.kind === 'shape');
var je12 = assertExecResponse({ jobs: { bag_replay: { running: true, error: 'boom' }, learning_loop: { running: false } } }, 'bag_info');
ok('R6 bag_info jobs error+在跑 shape 不报成功', !je12.ok && je12.kind === 'shape');
// R6 CSS/结构口径：最近输出左列栈、侧栏禁用去饱和、toast 避 footer、
// C3 截断线+组 snap、Top5 名称列放宽
ok('R6 CSS 最近输出左列栈贴任务面板', css.includes('.ops-col-stack{display:flex;flex-direction:column;gap:12px'));
ok('R6 CSS 侧栏禁用去饱和', css.includes('#ops-entry button.primary-soft[disabled]'));
ok('R6 CSS toast 模态框打开上移避 footer', css.includes('body:has(#training-modal.show,#ops-modal.show) #toast-stack'));
ok('R6 CSS C3 截断线渐隐+footer 提亮（无 snap 吸附）', css.includes('calc(100% - 34px)') && css.includes('.modal-footer{border-top:1px solid color-mix(in srgb,var(--accent-strong) 55%,var(--border-ops))') && !css.includes('scroll-snap-type'));
ok('R6 CSS Top5 名称列放宽不截 PID', css.includes('.perf-top-row .nm{flex:0 1 168px}'));
ok('R6 侧栏按钮同步钩子', appSrc.includes("setBtn('sidebar-train-btn'"));
ok('R6 C2 失败态标题带任务模型未知', appSrc.includes("'训练：状态查询失败 · 任务模型：未知'"));
ok('R6 最近输出在左列栈内（节点面板之前）',
  idxSrc.indexOf('ops-col-stack') < idxSrc.indexOf('ops-recent-output') &&
  idxSrc.indexOf('ops-recent-output') < idxSrc.indexOf('ops-node-summary'));
ok('R6 侧栏按钮初始禁用不亮蓝', /id="sidebar-train-btn"[^>]*disabled/.test(idxSrc));


// ── R7 跨任务旧 error 互毒：任一 job running + 任一 error 一律
// shape 未知禁重提；rejected 只认目标任务 error 且无在跑证据 ──
var cx1 = assertExecResponse({ jobs: { bag_replay: { running: true }, learning_loop: { running: false, error: 'old' } } }, 'bag_replay_start');
ok('R7 bag在跑+learning旧error shape 未知禁重提', !cx1.ok && cx1.kind === 'shape' && isUnknownOutcome('POST', cx1));
var cx2 = assertExecResponse({ jobs: { bag_replay: { running: false, error: 'old' }, learning_loop: { running: true } } }, 'learning_full_start');
ok('R7 learning在跑+bag旧error shape 未知禁重提', !cx2.ok && cx2.kind === 'shape' && isUnknownOutcome('POST', cx2));
var cx3 = assertExecResponse({ jobs: { bag_replay: { running: false, error: 'old' }, learning_loop: { running: true } } }, 'learning_eval_start');
ok('R7 eval在跑+bag旧error shape 未知', !cx3.ok && cx3.kind === 'shape');
var cx4 = assertExecResponse({ jobs: { bag_replay: { running: false, error: 'boom' }, learning_loop: { running: true } } }, 'bag_replay_stop');
ok('R7 停止目标error+另一任务在跑 shape 不 rejected', !cx4.ok && cx4.kind === 'shape' && isUnknownOutcome('POST', cx4));
var cx5 = assertExecResponse({ jobs: { bag_replay: { running: true }, learning_loop: { running: false, error: 'old' } } }, 'learning_stop');
ok('R7 learning停止+bag在跑+learning error shape', !cx5.ok && cx5.kind === 'shape');
var cx6 = assertExecResponse({ jobs: { bag_replay: { running: false }, learning_loop: { running: false, error: 'old' } } }, 'bag_replay_start');
ok('R7 非目标error单独出现 shape 不归因不放行', !cx6.ok && cx6.kind === 'shape' && isUnknownOutcome('POST', cx6));
var cx7 = assertExecResponse({ jobs: { bag_replay: { running: false, error: 'a' }, learning_loop: { running: false, error: 'old' } } }, 'bag_replay_start');
ok('R7 目标+非目标双error无在跑 shape 不 rejected', !cx7.ok && cx7.kind === 'shape');
var cx8 = assertExecResponse({ jobs: { bag_replay: { running: false }, learning_loop: { running: false, error: 'boom' } } }, 'learning_full_start');
ok('R7 learning目标error无在跑 rejected 可重试', !cx8.ok && cx8.kind === 'rejected' && !isUnknownOutcome('POST', cx8));
var cx9 = assertExecResponse({ ok: true, jobs: { bag_replay: { running: true }, learning_loop: { running: false, error: 'old' } } }, 'bag_replay_start');
ok('R7 ok:true+bag在跑+learning旧error shape', !cx9.ok && cx9.kind === 'shape');
// R7 bag_info info.error：不报成功，data 回带供 info 内容渲染
var bi1 = assertExecResponse({ info: { error: 'bag broken', topics: 3 } }, 'bag_info');
ok('R7 bag_info {info:{error}} rejected 不报成功+data回带', !bi1.ok && bi1.kind === 'rejected' && bi1.data.info.topics === 3 && !isUnknownOutcome('POST', bi1));
var bi2 = assertExecResponse({ ok: true, info: { error: 'bag broken', topics: 3 } }, 'bag_info');
ok('R7 bag_info ok:true+info.error shape 未知+data回带', !bi2.ok && bi2.kind === 'shape' && bi2.data.info.error === 'bag broken');
var bi3 = assertExecResponse({ info: { path: '/tmp/demo.bag', topics: 7 } }, 'bag_info');
ok('R7 bag_info info无error 成功', bi3.ok);
var bi4 = assertExecResponse({ bag: { error: 'nope' } }, 'bag_info');
ok('R7 bag_info {bag:{error}} rejected 不报成功', !bi4.ok && bi4.kind === 'rejected');
var bi5 = assertExecResponse({ info: { error: 42 } }, 'bag_info');
ok('R7 bag_info info.error 非字符串 shape', !bi5.ok && bi5.kind === 'shape');
var bi6 = assertExecResponse({ info: 'topics: 3' }, 'bag_info');
ok('R7 bag_info info 非对象 shape 不报成功', !bi6.ok && bi6.kind === 'shape');
var bi7 = decodeJsonResponse(200, true, '{"ok":false,"info":{"error":"bag broken","topics":3}}');
ok('R7 decode ok:false+info.error rejected+data回带渲染', !bi7.ok && bi7.kind === 'rejected' && bi7.data.info.topics === 3);
// R7 app 口径：rejected 强制刷新防旧快照 + info 内容渲染呈现
ok('R7 app rejected 强制刷新 ops/train', appSrc.includes('await refreshOpsStatus(true)') &&
  appSrc.includes('await refreshTrainingStatus(true)'));
ok('R7 app bag info 内容渲染（R8 摘要+展开全文口径）',
  appSrc.includes('function setOpsOutputBag') &&
  appSrc.includes('bagInfoSummaryLines') && appSrc.includes('bagInfoFullText'));

// ── R8 bag_info 双字段并存都校验：任一非对象/带 error 不报
// 成功、不只挑一份；HTTP 非 2xx 带 info.error 回带；空对象
// 明示为空；人话摘要+展开全文长字段截断；互毒文案注明
// 另一任务旧错误原因 ──
var bd1 = assertExecResponse({ info: { path: '/tmp/a.bag', topics: 3 }, bag: { error: 'bag bad' } }, 'bag_info');
ok('R8 info合法+bag.error rejected 不报成功+data双份回带',
  !bd1.ok && bd1.kind === 'rejected' && bd1.data.info.topics === 3 && bd1.data.bag.error === 'bag bad');
var bd2 = assertExecResponse({ info: { error: 'info bad' }, bag: { path: '/tmp/a.bag', topics: 3 } }, 'bag_info');
ok('R8 info.error+bag合法 rejected 不只挑bag报成功',
  !bd2.ok && bd2.kind === 'rejected' && bd2.data.bag.topics === 3);
var bd3 = assertExecResponse({ info: { error: 'e1' }, bag: { error: 'e2' } }, 'bag_info');
ok('R8 双error rejected 详情含两份', !bd3.ok && bd3.kind === 'rejected' &&
  bd3.detail.includes('info.error=e1') && bd3.detail.includes('bag.error=e2'));
var bd4 = assertExecResponse({ ok: true, info: { path: '/tmp/a.bag' }, bag: { error: 'bag bad' } }, 'bag_info');
ok('R8 ok:true+info合法+bag.error shape 未知', !bd4.ok && bd4.kind === 'shape' && isUnknownOutcome('POST', bd4));
var bd5 = assertExecResponse({ info: { path: '/tmp/a.bag', topics: 3 }, bag: 'oops' }, 'bag_info');
ok('R8 info合法+bag非对象 shape 不报成功+data回带',
  !bd5.ok && bd5.kind === 'shape' && bd5.data.info.topics === 3 && bd5.data.bag === 'oops');
var bd6 = assertExecResponse({ info: 42, bag: { path: '/tmp/a.bag' } }, 'bag_info');
ok('R8 info非对象+bag合法 shape 不只挑bag', !bd6.ok && bd6.kind === 'shape');
var bd7 = assertExecResponse({ info: { path: '/tmp/a.bag' }, bag: { error: 42 } }, 'bag_info');
ok('R8 bag.error 非字符串 shape', !bd7.ok && bd7.kind === 'shape');
var bd8 = assertExecResponse({ info: { path: '/tmp/a.bag', topics: 3 }, bag: { path: '/tmp/b.bag', topics: 5 } }, 'bag_info');
ok('R8 双字段都合法成功', bd8.ok);
var bd9 = decodeJsonResponse(500, false, '{"info":{"error":"disk gone","path":"/tmp/a.bag"}}');
ok('R8 HTTP500+info.error 回带data+详情含info.error',
  !bd9.ok && bd9.status === 500 && bd9.data.info.error === 'disk gone' &&
  bd9.detail.includes('info.error=disk gone') && isUnknownOutcome('POST', bd9));
var bd10 = decodeJsonResponse(400, false, '{"info":{"path":"/tmp/a.bag"},"bag":{"error":"bad bag"}}');
ok('R8 HTTP400+bag.error 回带data双份+详情含bag.error',
  !bd10.ok && bd10.data.info.path === '/tmp/a.bag' && bd10.data.bag.error === 'bad bag' &&
  bd10.detail.includes('bag.error=bad bag') && !isUnknownOutcome('POST', bd10));
var bd11 = bagInfoSummaryLines({ info: {} });
ok('R8 info空对象明示为空', bd11.length === 1 && bd11[0].includes('为空') && bd11[0].includes('空对象'));
var bd12 = bagInfoSummaryLines({ info: {}, bag: {} });
ok('R8 双空对象两份都明示为空', bd12.length === 2 && bd12.every(function (l) { return l.includes('为空'); }));
var bd13 = bagInfoSummaryLines({ info: { path: '/tmp/demo.bag', duration_sec: 125,
  topics: ['/camera', '/lidar', '/imu'], message_count: 900, size_bytes: 3 * 1024 * 1024 },
  bag: { error: 'bag bad', topics: 5 } });
ok('R8 摘要人话路径/时长/话题数/消息数/大小',
  bd13[0].includes('路径 /tmp/demo.bag') && bd13[0].includes('时长 2 分 5 秒') &&
  bd13[0].includes('话题数 3') && bd13[0].includes('/camera') &&
  bd13[0].includes('消息数 900') && bd13[0].includes('大小 3.0 MB'));
ok('R8 摘要双份都呈现含bag错误', bd13.length === 2 &&
  bd13[1].includes('bag 字段') && bd13[1].includes('错误：bag bad') && bd13[1].includes('话题数 5'));
var bd14 = bagInfoSummaryLines({ info: { weird: 1, other: 2 } });
ok('R8 摘要无可识别字段明示字段数见全文', bd14[0].includes('共 2 个字段') && bd14[0].includes('展开全文'));
var bd15 = bagInfoSummaryLines({ info: { path: '/tmp/a.bag' }, bag: 'oops' });
ok('R8 摘要非对象份明示异常不吞', bd15.length === 2 && bd15[1].includes('内容异常'));
var longNote = 'x'.repeat(500);
var bd16 = bagInfoFullText({ info: { path: '/tmp/a.bag', note: longNote }, bag: { topics: 5 } });
ok('R8 全文双份+长字段截断标注原长', bd16.includes('"info"') && bd16.includes('"bag"') &&
  bd16.includes('已截断，原长 500 字') && !bd16.includes(longNote));
var bd17 = bagInfoFullText({ info: { topics: Array.from({ length: 80 }, function (_, i) { return '/t' + i; }) } });
ok('R8 全文长数组截断标注项数', bd17.includes('已截断，共 80 项') && !bd17.includes('/t79'));
ok('R8 互毒文案注明另一任务旧错误原因',
  cx1.detail.includes('另一任务的旧错误') && cx1.detail.includes('上一轮') &&
  cx1.detail.includes('学习闭环任务') && cx2.detail.includes('另一任务的旧错误') &&
  cx6.detail.includes('另一任务的旧错误'));
ok('R8 app 未知态呈现原始报错+bag双份渲染入口',
  appSrc.includes('setOpsOutputBag') && appSrc.includes('展开 Bag 信息全文'));
ok('R8 CSS log-box details 展开样式+展开时输出框放高', css.includes('.log-box summary{cursor:pointer') && css.includes('.log-output:has(details[open]){max-height:280px}'));

done();
