/**
 * flowboard_ops_perf_dom.test.mjs — F3/F4 R2 集成门禁（无浏览器）
 * 用 mock 响应形状验证假成功被拒（绕过验证，非真数据验收）、
 * 防重入不双发、关框停轮询/焦点逃逸的源码契约 + 纯逻辑组合。
 * 真机探针记录见证据包 R2 章节。
 */
import {
  decodeJsonResponse, assertTrainingStatus, assertOpsStatus,
  createInFlightGuard, nextFocusIndex, pollDelayMs, shouldStopPolling,
} from '../tools/flowboard/js/opsPerf.js';
import { readFileSync } from 'node:fs';
import { ok, eq, done } from './test-utils.mjs';

console.log('=== F3/F4 R2 集成门禁（mock 形状负例）===\n');

// JSON 错误不假空闲：模拟 refresh 的判定链 decode -> shape -> jobStatus 前置
function trainingVerdict(status, httpOk, text) {
  var d = decodeJsonResponse(status, httpOk, text);
  if (!d.ok) return 'query-failed';
  return assertTrainingStatus(d.data).ok ? 'known' : 'query-failed';
}
eq('HTTP500 ok:false 不假空闲', trainingVerdict(500, false, '{"ok":false}'), 'query-failed');
eq('null 不假空闲', trainingVerdict(200, true, 'null'), 'query-failed');
eq('空对象不假空闲', trainingVerdict(200, true, '{}'), 'query-failed');
eq('非JSON 不假空闲', trainingVerdict(200, true, 'usage: modelctl.py'), 'query-failed');
eq('合法空闲才 known', trainingVerdict(200, true, '{"job":{"running":false},"models":[]}'), 'known');
function opsVerdict(status, httpOk, text) {
  var d = decodeJsonResponse(status, httpOk, text);
  if (!d.ok) return 'query-failed';
  return assertOpsStatus(d.data).ok ? 'known' : 'query-failed';
}
eq('ops 空 jobs 不假空闲', opsVerdict(200, true, '{"ok":true,"jobs":{}}'), 'query-failed');
eq('ops 合法空闲 known', opsVerdict(200, true, '{"ok":true,"jobs":{"bag_replay":{"running":false}}}'), 'known');

// 重复确认不双发：守卫组合模拟 acceptConfirm 双击
var guard = createInFlightGuard();
var sends = 0;
function acceptOnce() {
  if (!guard.tryAcquire('ops')) return;
  sends += 1;
  // 模拟 fetch 在途（不释放）
}
acceptOnce(); acceptOnce(); acceptOnce();
eq('重复确认只发一次', sends, 1);
guard.release('ops');
acceptOnce();
eq('释放后可再次执行', sends, 2);

// 焦点逃逸：焦点在框外（-1）Tab 回首个、Shift+Tab 回末个
eq('焦点逃逸 Tab 拉回', nextFocusIndex(5, -1, false), 0);
eq('焦点逃逸 Shift+Tab 拉回', nextFocusIndex(5, -1, true), 4);

// 轮询退避/上限组合
ok('退避递增且封顶', pollDelayMs(1) < pollDelayMs(3) && pollDelayMs(99) <= 30000);
ok('上限停轮询', shouldStopPolling(8));

// 源码契约：关框停轮询、document 捕获、AbortController 超时、序号守卫
var app = readFileSync(new URL('../tools/flowboard/js/app.js', import.meta.url), 'utf8');
ok('训练关框停轮询', /closeTrainingModal\(\) \{[^}]*clearTimeout\(trainingPollTimer\)/.test(app));
ok('运维关框停轮询', /closeOpsModal\(\) \{[^}]*clearTimeout\(opsPollTimer\)/.test(app));
ok('document 捕获焦点陷阱', app.includes("document.addEventListener('keydown'") && app.includes('}, true);'));
ok('背景 inert', app.includes('_setBackgroundInert(true)'));
ok('fetch 超时 AbortController', app.includes('AbortController') && app.includes('timeoutMs || 8000'));
ok('同接口 GET 在途去重', app.includes('_fetchInFlight[key]'));
ok('状态序号守卫', app.includes('_statusSeq.train') && app.includes('_statusSeq.ops'));
ok('执行防重入禁用按钮组', app.includes('_setModalBusy(kind, true)'));
ok('状态未知禁用开始训练', app.includes('训练状态未知，已禁用开始训练'));
ok('离开运维页停低频轮询', app.includes('_stopOperatePolling()'));

done();
