/**
 * flowboard_freshness.test.mjs — F0-C3 数据新鲜度判读门禁（D1）
 *
 * 只测 tools/flowboard/js/freshness.js 纯状态机（假时钟注入，不碰 DOM）：
 *  1. 活数据：timestamp/t_us 推进 → live，且只在推进帧重置本地超时
 *  2. 残留数据原绕过路径：后端谎报 stale:false + timestamp/t_us 冻结
 *     → stale，冻结帧不重置超时
 *  3. age_sec 超阈值（后端仍报 stale:false）→ stale
 *  4. 后端 stale:true → stale（取更严者）
 *  5. timestamp 推进但 scene.t_us 冻结（monitor 活、仿真死）→ stale
 *  6. 首帧 timestamp 墙钟已过期 → 当场 stale；时钟偏斜但持续推进 → live
 *  7. 断连/静默超时 tick → disconnected / stale；恢复推进 → 回 live
 *  8. 边界：恰好等于 3.5s 阈值不判陈旧，超过才判（冻结与 age_sec 同口径）
 *  9. demo 态不受影响、不污染 live 基线；无信号载荷 → unknown 不报绿
 *
 * 跑法：node tests/flowboard_freshness.test.mjs
 */

import {
  createFreshnessTracker,
  extractFreshnessSample,
  formatDataAge,
  freshnessReasonText,
  FRESHNESS_STALE_THRESHOLD_MS,
} from '../tools/flowboard/js/freshness.js';
import { ok, eq, done } from './test-utils.mjs';

console.log('=== F0-C3 数据新鲜度判读门禁 ===\n');

var THR = FRESHNESS_STALE_THRESHOLD_MS;
eq('阈值沿用既有 3.5s 超时', THR, 3500);

// 构造一帧载荷：ts 为 epoch 秒，tus 为仿真微秒时钟。
function frame(o) {
  o = o || {};
  return {
    source: o.source !== undefined ? o.source : 'live',
    stale: o.stale !== undefined ? o.stale : false,
    age_sec: o.age_sec !== undefined ? o.age_sec : 0.2,
    timestamp: o.timestamp,
    metrics: { scene: { t_us: o.t_us } },
    nodes: [{ name: 'flowsim', alive: true }],
  };
}
var WALL0 = 1797584000000; // 假墙钟（ms），与下面 timestamp 同量级
var TS0 = WALL0 / 1000;

/* ── 1. 活数据：首帧校验中，推进后 live ── */
{
  var t = createFreshnessTracker();
  var r1 = t.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('首帧无推进对照 → unknown（不抢报绿）', r1.state, 'unknown');
  eq('首帧不重置本地超时', r1.shouldResetTimeout, false);
  var r2 = t.observe(frame({ timestamp: TS0 + 0.5, t_us: 1500000 }), 500, WALL0 + 500);
  eq('timestamp+t_us 推进 → live', r2.state, 'live');
  eq('推进帧重置本地超时', r2.shouldResetTimeout, true);
  // 同一帧重复推送（SSE 重发）但在阈值窗内：仍 live，不重置超时
  var r3 = t.observe(frame({ timestamp: TS0 + 0.5, t_us: 1500000 }), 900, WALL0 + 900);
  eq('阈值窗内重复帧仍 live', r3.state, 'live');
  eq('重复帧不重置本地超时', r3.shouldResetTimeout, false);
}

/* ── 2. 原绕过路径：后端谎报 stale:false，timestamp/t_us 冻结 ── */
{
  var t2 = createFreshnessTracker();
  // 残留数据：timestamp 墙钟还新鲜（刚残留），age_sec 也小——只能靠冻结揭穿
  var a = t2.observe(frame({ timestamp: TS0, t_us: 537809449240, age_sec: 0.5 }), 0, WALL0);
  eq('残留首帧 unknown', a.state, 'unknown');
  var b = t2.observe(frame({ timestamp: TS0, t_us: 537809449240, age_sec: 2.0 }), 2000, WALL0 + 2000);
  eq('冻结 2s（阈值内）仍 unknown 不报绿', b.state, 'unknown');
  var c = t2.observe(frame({ timestamp: TS0, t_us: 537809449240, age_sec: 4.0 }), 4000, WALL0 + 4000);
  eq('后端谎报 stale:false + 冻结超阈值 → stale', c.state, 'stale');
  ok('stale 原因含冻结证据', /frozen/.test(c.reason));
  eq('冻结帧不重置本地超时', c.shouldResetTimeout, false);
  ok('数据年龄有值供 UI 显示', typeof c.dataAgeSec === 'number' && c.dataAgeSec >= 4);
  // 继续推同一份残留数据，永远回不到 live
  var d = t2.observe(frame({ timestamp: TS0, t_us: 537809449240, age_sec: 0.1 }), 9000, WALL0 + 9000);
  eq('age_sec 回绕谎报新鲜也救不回冻结数据', d.state, 'stale');
}

/* ── 3. age_sec 超阈值（stale:false 谎报）→ stale ── */
{
  var t3 = createFreshnessTracker();
  t3.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  var r = t3.observe(frame({ timestamp: TS0 + 1, t_us: 2000000, age_sec: 12 }), 1000, WALL0 + 1000);
  eq('age_sec=12 超阈值 → stale（哪怕信号在推进）', r.state, 'stale');
  ok('原因含 age-sec', r.reason.indexOf('age-sec') >= 0);
  eq('数据年龄取 age_sec', r.dataAgeSec, 12);
}

/* ── 4. 后端 stale:true → stale ── */
{
  var t4 = createFreshnessTracker();
  t4.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  var live = t4.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  eq('先 live', live.state, 'live');
  var r4 = t4.observe(frame({ timestamp: TS0 + 2, t_us: 3000000, stale: true, age_sec: 8 }), 2000, WALL0 + 2000);
  eq('后端 stale:true → stale', r4.state, 'stale');
  eq('后端判陈旧帧不重置超时', r4.shouldResetTimeout, false);
}

/* ── 5. timestamp 推进、scene.t_us 冻结（monitor 活仿真死）→ stale ── */
{
  var t5 = createFreshnessTracker();
  t5.observe(frame({ timestamp: TS0, t_us: 5000000 }), 0, WALL0);
  var okLive = t5.observe(frame({ timestamp: TS0 + 1, t_us: 6000000 }), 1000, WALL0 + 1000);
  eq('双信号推进 live', okLive.state, 'live');
  // 之后 t_us 冻住，timestamp 继续走
  var mid = t5.observe(frame({ timestamp: TS0 + 3, t_us: 6000000 }), 3000, WALL0 + 3000);
  eq('t_us 冻结 2s（阈值内）仍 live', mid.state, 'live');
  var dead = t5.observe(frame({ timestamp: TS0 + 5, t_us: 6000000 }), 5000, WALL0 + 5000);
  eq('t_us 冻结超阈值 → stale', dead.state, 'stale');
  ok('原因含 scene-tus-frozen', dead.reason.indexOf('scene-tus-frozen') >= 0);
}

/* ── 6. 首帧墙钟过期当场 stale；时钟偏斜但推进 → live ── */
{
  var t6 = createFreshnessTracker();
  // 残留一小时前的数据，age_sec 谎报 0.5
  var old = t6.observe(frame({ timestamp: TS0 - 3600, t_us: 42, age_sec: 0.5 }), 0, WALL0);
  eq('首帧 timestamp 墙钟过期 → 当场 stale', old.state, 'stale');
  ok('原因含 timestamp-old', old.reason.indexOf('timestamp-old') >= 0);
  ok('数据年龄≈3600s', Math.abs(old.dataAgeSec - 3600) < 1);

  var t6b = createFreshnessTracker();
  // 后端时钟慢 60s，但数据持续推进：首帧判 stale，推进后自愈为 live
  t6b.observe(frame({ timestamp: TS0 - 60, t_us: 1000000 }), 0, WALL0);
  var healed = t6b.observe(frame({ timestamp: TS0 - 59, t_us: 2000000 }), 1000, WALL0 + 1000);
  eq('时钟偏斜但持续推进 → live（墙钟证据作废）', healed.state, 'live');
}

/* ── 7. 断连 / 静默超时 / 恢复 ── */
{
  var t7 = createFreshnessTracker();
  t7.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  t7.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  var silent = t7.tick(1000 + THR + 1, true);
  eq('静默超阈值无推进 → stale', silent.state, 'stale');
  eq('静默原因 no-advance', silent.reason, 'no-advance');
  var disc = t7.markDisconnected(6000);
  eq('链路断开 → disconnected（与 stale 区分）', disc.state, 'disconnected');
  // 重连后拿到推进的新数据 → 回 live
  var back = t7.observe(frame({ timestamp: TS0 + 7, t_us: 9000000 }), 7000, WALL0 + 7000);
  eq('恢复推进 → 回 live', back.state, 'live');
  eq('恢复帧重置超时', back.shouldResetTimeout, true);
  // 重连后还是同一份冻结数据 → 立刻 stale，不因重连洗白
  var t7b = createFreshnessTracker();
  t7b.observe(frame({ timestamp: TS0, t_us: 7 }), 0, WALL0);
  t7b.markDisconnected(1000);
  var still = t7b.observe(frame({ timestamp: TS0, t_us: 7, age_sec: 0.1 }), 10000, WALL0 + 10000);
  eq('重连后仍是冻结数据 → stale', still.state, 'stale');
}

/* ── 8. 边界：恰好等于阈值不判陈旧 ── */
{
  var t8 = createFreshnessTracker();
  t8.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  var atEdge = t8.observe(frame({ timestamp: TS0, t_us: 1000000, age_sec: 3.5 }), THR, WALL0 + THR);
  ok('冻结恰好 3.5s + age_sec 恰好 3.5 → 不判 stale', atEdge.state !== 'stale');
  var pastEdge = t8.observe(frame({ timestamp: TS0, t_us: 1000000, age_sec: 3.5 }), THR + 1, WALL0 + THR + 1);
  eq('冻结 3.5s+1ms → stale', pastEdge.state, 'stale');

  var t8b = createFreshnessTracker();
  t8b.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  var ageEdge = t8b.observe(frame({ timestamp: TS0 + 1, t_us: 2000000, age_sec: 3.5 }), 1000, WALL0 + 1000);
  eq('age_sec 恰好 3.5 → live', ageEdge.state, 'live');
  var agePast = t8b.observe(frame({ timestamp: TS0 + 2, t_us: 3000000, age_sec: 3.51 }), 2000, WALL0 + 2000);
  eq('age_sec 3.51 → stale', agePast.state, 'stale');

  var t8c = createFreshnessTracker();
  t8c.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  t8c.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  eq('tick 静默恰好 3.5s 不判 stale', t8c.tick(1000 + THR, true).state, 'live');
  eq('tick 静默 3.5s+1ms 判 stale', t8c.tick(1000 + THR + 1, true).state, 'stale');
}

/* ── 9. demo 不受影响 / 无信号 unknown / 提取与格式 ── */
{
  var t9 = createFreshnessTracker();
  var demo = t9.observe({ source: 'demo', nodes: [] }, 0, WALL0);
  eq('demo 态保持 demo', demo.state, 'demo');
  eq('demo 不重置超时', demo.shouldResetTimeout, false);
  eq('demo 时 tick 不改判', t9.tick(999999, true).state, 'demo');
  eq('demo 时断连 tick 也不改判', t9.tick(999999, false).state, 'demo');
  // demo 后切真链路：基线已清，首帧重新校验
  var after = t9.observe(frame({ timestamp: TS0 + 1000, t_us: 1 }), 1000000, WALL0 + 1000000);
  eq('demo 后首帧真数据重新校验 unknown', after.state, 'unknown');

  var t9b = createFreshnessTracker();
  var noSig = t9b.observe({ source: 'live', stale: false, nodes: [] }, 0, WALL0);
  eq('无 timestamp/t_us/age 信号 → unknown 不报绿', noSig.state, 'unknown');
  var noData = t9b.observe(null, 1000, WALL0);
  eq('空载荷 → unknown', noData.state, 'unknown');

  // t_us 场景重启回退算推进（新一轮运行），不是冻结
  var t9c = createFreshnessTracker();
  t9c.observe(frame({ timestamp: TS0, t_us: 9000000 }), 0, WALL0);
  t9c.observe(frame({ timestamp: TS0 + 1, t_us: 9500000 }), 1000, WALL0 + 1000);
  var restarted = t9c.observe(frame({ timestamp: TS0 + 2, t_us: 1000 }), 2000, WALL0 + 2000);
  eq('t_us 重启回退 unknown（须重新递增，R2）', restarted.state, 'unknown');
  eq('t_us 重启后递增 live', t9c.observe(frame({ timestamp: TS0 + 3, t_us: 500000 }), 3000, WALL0 + 3000).state, 'live');

  // 无信号空帧不许把 stale 洗回 unknown
  var t9d = createFreshnessTracker();
  t9d.observe(frame({ timestamp: TS0 - 3600, t_us: 42 }), 0, WALL0);
  var emptyAfterStale = t9d.observe({ source: 'live', stale: false, nodes: [] }, 5000, WALL0 + 5000);
  eq('空拓扑帧后仍 stale', emptyAfterStale.state, 'stale');
  ok('空帧后年龄继续增长', emptyAfterStale.dataAgeSec > 3600);

  var s = extractFreshnessSample(frame({ timestamp: TS0, t_us: 123 }));
  eq('提取 timestamp 秒', s.timestampSec, TS0);
  eq('提取 scene t_us', s.sceneTus, 123);
  var sMs = extractFreshnessSample({ timestamp: WALL0, metrics: { scene: {} } });
  eq('epoch 毫秒 timestamp 归一化为秒', sMs.timestampSec, TS0);

  eq('年龄格式 秒', formatDataAge(12), '12秒');
  eq('年龄格式 分秒', formatDataAge(125), '2分05秒');
  eq('年龄格式 小时分', formatDataAge(3780), '1小时03分');
  eq('年龄格式 null', formatDataAge(null), '');
  eq('年龄格式 封顶24小时', formatDataAge(90000), '24小时以上');
  eq('年龄格式 23小时不封顶', formatDataAge(82800), '23小时00分');
  ok('原因人话含冻结说明', freshnessReasonText('timestamp-frozen+age-sec').indexOf('未有效推进') >= 0);
}

/* ── R2-10. 「变化≠推进」：抖动/慢爬/toggling 不许假自愈 ── */
{
  // 旧 3600s 判 stale 后 +1ms/秒抖动：速率 0.001，永远回不到 live
  var tj = createFreshnessTracker();
  eq('抖动前 stale', tj.observe(frame({ timestamp: TS0 - 3600, t_us: 42 }), 0, WALL0).state, 'stale');
  var jitterStates = [];
  for (var i = 1; i <= 5; i++) {
    jitterStates.push(tj.observe(
      frame({ timestamp: TS0 - 3600 + i * 0.001, t_us: 42 }),
      i * 1000, WALL0 + i * 1000).state);
  }
  ok('+1ms/秒抖动 5 轮全 stale', jitterStates.every(function (x) { return x === 'stale'; }));

  // +1ms/1ms 瞬时假速率不报绿；持续真实速率满一段才 live
  var tf = createFreshnessTracker();
  tf.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('+1ms/1ms 不报绿', tf.observe(frame({ timestamp: TS0 + 0.001, t_us: 1001000 }), 1, WALL0 + 1).state, 'unknown');
  eq('持续推进 100ms 仍校验中', tf.observe(frame({ timestamp: TS0 + 0.1, t_us: 1100000 }), 100, WALL0 + 100).state, 'unknown');
  eq('持续推进满一段 → live', tf.observe(frame({ timestamp: TS0 + 0.5, t_us: 1500000 }), 500, WALL0 + 500).state, 'live');

  // 慢爬：timestamp 以 0.1 秒/秒推进（t_us 正常），不报绿且超阈值 stale
  var tsl = createFreshnessTracker();
  tsl.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('慢爬 1s unknown', tsl.observe(frame({ timestamp: TS0 + 0.1, t_us: 2000000 }), 1000, WALL0 + 1000).state, 'unknown');
  eq('慢爬 2s unknown', tsl.observe(frame({ timestamp: TS0 + 0.2, t_us: 3000000 }), 2000, WALL0 + 2000).state, 'unknown');
  eq('慢爬超阈值 stale', tsl.observe(frame({ timestamp: TS0 + 0.4, t_us: 5000000 }), 4000, WALL0 + 4000).state, 'stale');

  // 跳变追赶：旧 timestamp 一步跳 100s（仍旧 3500s）不算自愈，
  // 再持续真实速率推进一段才 live（时钟偏斜自愈不误伤）
  var tcatch = createFreshnessTracker();
  tcatch.observe(frame({ timestamp: TS0 - 3600, t_us: 1000000 }), 0, WALL0);
  eq('跳变追赶仍 stale', tcatch.observe(frame({ timestamp: TS0 - 3500, t_us: 2000000 }), 1000, WALL0 + 1000).state, 'stale');
  eq('跳变后持续推进 → live', tcatch.observe(frame({ timestamp: TS0 - 3499, t_us: 3000000 }), 2000, WALL0 + 2000).state, 'live');

  // t_us 小幅 toggling（6000↔5000）：回到旧高水位不算推进，超阈值 stale
  var ttog = createFreshnessTracker();
  ttog.observe(frame({ timestamp: TS0, t_us: 5000000 }), 0, WALL0);
  eq('toggling 前 live', ttog.observe(frame({ timestamp: TS0 + 1, t_us: 6000000 }), 1000, WALL0 + 1000).state, 'live');
  var togVals = [5000000, 6000000, 5000000, 6000000];
  var togLast = null;
  for (var k = 0; k < togVals.length; k++) {
    togLast = ttog.observe(frame({ timestamp: TS0 + 2 + k, t_us: togVals[k] }),
      2000 + k * 1000, WALL0 + 2000 + k * 1000);
  }
  eq('t_us 小幅 toggling 超阈值 stale', togLast.state, 'stale');

  // t_us 大幅 toggling（10M↔0）：重启额度只许一次，周期 toggling
  // 攒不够持续单调额度，最终 stale 而非永久 live
  var tbig = createFreshnessTracker();
  tbig.observe(frame({ timestamp: TS0, t_us: 9000000 }), 0, WALL0);
  eq('大幅 toggling 前 live', tbig.observe(frame({ timestamp: TS0 + 1, t_us: 10000000 }), 1000, WALL0 + 1000).state, 'live');
  eq('首次回退 unknown（须重新递增）', tbig.observe(frame({ timestamp: TS0 + 2, t_us: 0 }), 2000, WALL0 + 2000).state, 'unknown');
  eq('回退后递增 live', tbig.observe(frame({ timestamp: TS0 + 3, t_us: 10000000 }), 3000, WALL0 + 3000).state, 'live');
  var bigVals = [0, 10000000, 0, 10000000];
  var bigLast = null;
  for (var m = 0; m < bigVals.length; m++) {
    bigLast = tbig.observe(frame({ timestamp: TS0 + 4 + m, t_us: bigVals[m] }),
      4000 + m * 1000, WALL0 + 4000 + m * 1000);
  }
  eq('t_us 大幅 toggling 最终 stale', bigLast.state, 'stale');

  // 合法二次重启：持续单调推进超阈值后额度恢复
  var trestart = createFreshnessTracker();
  trestart.observe(frame({ timestamp: TS0, t_us: 9000000 }), 0, WALL0);
  trestart.observe(frame({ timestamp: TS0 + 1, t_us: 9500000 }), 1000, WALL0 + 1000);
  eq('一次重启 unknown', trestart.observe(frame({ timestamp: TS0 + 2, t_us: 1000 }), 2000, WALL0 + 2000).state, 'unknown');
  eq('重启后递增 live', trestart.observe(frame({ timestamp: TS0 + 3, t_us: 500000 }), 3000, WALL0 + 3000).state, 'live');
  trestart.observe(frame({ timestamp: TS0 + 4, t_us: 1000000 }), 4000, WALL0 + 4000);
  trestart.observe(frame({ timestamp: TS0 + 5, t_us: 1500000 }), 5000, WALL0 + 5000);
  trestart.observe(frame({ timestamp: TS0 + 6, t_us: 2000000 }), 6000, WALL0 + 6000);
  eq('持续单调后二次重启 unknown', trestart.observe(frame({ timestamp: TS0 + 7, t_us: 1000 }), 7000, WALL0 + 7000).state, 'unknown');
  eq('二次重启递增 live', trestart.observe(frame({ timestamp: TS0 + 8, t_us: 500000 }), 8000, WALL0 + 8000).state, 'live');

  // timestamp toggling（ dip -1s 再跳回）：额度外回退 + 回旧高水位
  // 不算推进，最终 stale
  var tts = createFreshnessTracker();
  tts.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('ts toggling 前 live', tts.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000).state, 'live');
  eq('ts 回退 unknown', tts.observe(frame({ timestamp: TS0, t_us: 3000000 }), 2000, WALL0 + 2000).state, 'unknown');
  eq('ts 回退后推进 live', tts.observe(frame({ timestamp: TS0 + 1, t_us: 4000000 }), 3000, WALL0 + 3000).state, 'live');
  var tsVals = [TS0, TS0 + 1, TS0, TS0 + 1];
  var tsLast = null;
  for (var n = 0; n < tsVals.length; n++) {
    tsLast = tts.observe(frame({ timestamp: tsVals[n], t_us: 5000000 + n * 1000000 }),
      4000 + n * 1000, WALL0 + 4000 + n * 1000);
  }
  eq('timestamp toggling 最终 stale', tsLast.state, 'stale');
}

/* ── R2-11. 单信号假绿窗：在场信号各自须有推进证据 ── */
{
  var t11 = createFreshnessTracker();
  t11.observe(frame({ timestamp: TS0, t_us: 777 }), 0, WALL0);
  eq('ts 推进 t_us 自始冻结 1s unknown 不报绿', t11.observe(frame({ timestamp: TS0 + 1, t_us: 777 }), 1000, WALL0 + 1000).state, 'unknown');
  eq('ts 推进 t_us 自始冻结 3s unknown', t11.observe(frame({ timestamp: TS0 + 3, t_us: 777 }), 3000, WALL0 + 3000).state, 'unknown');
  eq('t_us 冻结超阈值 stale', t11.observe(frame({ timestamp: TS0 + 4, t_us: 777 }), 4000, WALL0 + 4000).state, 'stale');

  var t11b = createFreshnessTracker();
  t11b.observe(frame({ timestamp: TS0 }), 0, WALL0);
  eq('只有 timestamp 且推进 → live', t11b.observe(frame({ timestamp: TS0 + 1 }), 1000, WALL0 + 1000).state, 'live');
  var t11c = createFreshnessTracker();
  t11c.observe(frame({ t_us: 1000000 }), 0, WALL0);
  eq('只有 t_us 且推进 → live', t11c.observe(frame({ t_us: 2000000 }), 1000, WALL0 + 1000).state, 'live');
}

/* ── R2-12. reset/连接后静默无首帧：超时判 stale，不永久 unknown ── */
{
  var t12 = createFreshnessTracker();
  t12.reset(0);
  eq('reset 后阈值内 unknown', t12.tick(THR, true).state, 'unknown');
  eq('reset 后静默超阈值 stale', t12.tick(THR + 1, true).state, 'stale');
  eq('静默原因 no-data', t12.tick(THR + 2000, true).reason, 'no-data');

  var t12b = createFreshnessTracker();
  t12b.markConnecting(0);
  eq('连接后静默 60s stale', t12b.tick(60000, true).state, 'stale');

  var t12c = createFreshnessTracker();
  t12c.reset();
  eq('reset 无时刻以首次 tick 计时', t12c.tick(1000, true).state, 'unknown');
  eq('首次 tick 后超阈值 stale', t12c.tick(1000 + THR + 1, true).state, 'stale');
}

/* ── R2-9. null/非对象载荷不洗白 stale ── */
{
  var t9e = createFreshnessTracker();
  t9e.observe(frame({ timestamp: TS0 - 3600, t_us: 42 }), 0, WALL0);
  eq('stale 后 observe(null) 仍 stale', t9e.observe(null, 5000, WALL0 + 5000).state, 'stale');
  ok('null 帧后年龄继续增长', t9e.observe(null, 6000, WALL0 + 6000).dataAgeSec > 3600);
  eq('stale 后 observe(string) 仍 stale', t9e.observe('garbage', 7000, WALL0 + 7000).state, 'stale');
  eq('stale 后 observe(number) 仍 stale', t9e.observe(42, 8000, WALL0 + 8000).state, 'stale');
  eq('stale 后 observe(array) 仍 stale', t9e.observe([], 9000, WALL0 + 9000).state, 'stale');

  var t9f = createFreshnessTracker();
  t9f.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  t9f.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  t9f.markDisconnected(2000);
  eq('disconnected 后 observe(null) 仍 disconnected', t9f.observe(null, 3000, WALL0 + 3000).state, 'disconnected');
}

/* ── R2-14. 数值强转拒绝 + 信号消失口径 ── */
{
  eq('_num(null) 拒绝', extractFreshnessSample({ timestamp: null }).timestampRaw, null);
  eq('_num(true) 拒绝', extractFreshnessSample({ timestamp: true }).timestampRaw, null);
  eq('_num("") 拒绝', extractFreshnessSample({ timestamp: '' }).timestampRaw, null);
  eq('_num("  ") 拒绝', extractFreshnessSample({ timestamp: '  ' }).timestampRaw, null);
  eq('age_sec null 拒绝', extractFreshnessSample({ age_sec: null }).ageSec, null);
  eq('t_us "" 拒绝', extractFreshnessSample({ metrics: { scene: { t_us: '' } } }).sceneTus, null);
  eq('数字串仍接受', extractFreshnessSample({ metrics: { scene: { t_us: '123' } } }).sceneTus, 123);

  // t_us 冻结判 stale 后信号消失：缺席宽限内墓碑仍阻挡，ts 单独
  // 推进不许报 live；缺席超过宽限（数据源改版）后 ts 可独立 live
  // （不永久 stale）；同值重现续算冻结直接 stale，推进后自愈。
  var t14 = createFreshnessTracker();
  t14.observe(frame({ timestamp: TS0, t_us: 5000000 }), 0, WALL0);
  t14.observe(frame({ timestamp: TS0 + 1, t_us: 6000000 }), 1000, WALL0 + 1000);
  eq('t_us 冻结 stale', t14.observe(frame({ timestamp: TS0 + 5, t_us: 6000000 }), 5000, WALL0 + 5000).state, 'stale');
  eq('t_us 消失宽限内仍 stale 不洗白', t14.observe(frame({ timestamp: TS0 + 6 }), 6000, WALL0 + 6000).state, 'stale');
  eq('t_us 缺席超宽限后 ts 独立 live', t14.observe(frame({ timestamp: TS0 + 10 }), 10000, WALL0 + 10000).state, 'live');
  eq('t_us 同值重现续算冻结 stale', t14.observe(frame({ timestamp: TS0 + 11, t_us: 6000000 }), 11000, WALL0 + 11000).state, 'stale');
  eq('t_us 重现后真推进 live', t14.observe(frame({ timestamp: TS0 + 12, t_us: 7000000 }), 12000, WALL0 + 12000).state, 'live');
}

/* ── R2-10b. 真仿真正常推进与暂停恢复不误伤 ── */
{
  // 10Hz 正常帧：100ms 一帧，timestamp/t_us 同步推进
  var tnorm = createFreshnessTracker();
  var normStates = [];
  for (var q = 0; q <= 10; q++) {
    normStates.push(tnorm.observe(
      frame({ timestamp: TS0 + q * 0.1, t_us: 1000000 + q * 100000 }),
      q * 100, WALL0 + q * 100).state);
  }
  eq('正常 10Hz 推进 1s 后 live', normStates[10], 'live');
  ok('正常推进中途已 live', normStates.indexOf('live') >= 0 && normStates.indexOf('live') <= 5);

  // 整秒 timestamp（量化更新）+ 500ms 帧间隔
  var tint = createFreshnessTracker();
  tint.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  tint.observe(frame({ timestamp: TS0, t_us: 1500000 }), 500, WALL0 + 500);
  eq('整秒 timestamp 推进 live', tint.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000).state, 'live');

  // 暂停（t_us 冻结、timestamp 走）判 stale，恢复递增立即回 live
  var tpause = createFreshnessTracker();
  tpause.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  tpause.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  eq('暂停冻结 stale', tpause.observe(frame({ timestamp: TS0 + 6, t_us: 2000000 }), 6000, WALL0 + 6000).state, 'stale');
  eq('暂停恢复递增 live', tpause.observe(frame({ timestamp: TS0 + 7, t_us: 3000000 }), 7000, WALL0 + 7000).state, 'live');

  // app 侧暂停恢复走 reset(now)：清基线后重新校验、推进后 live
  var treset = createFreshnessTracker();
  treset.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  treset.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  treset.reset(60000);
  eq('reset 后首帧 unknown', treset.observe(frame({ timestamp: TS0 + 60, t_us: 2000000 }), 60000, WALL0 + 60000).state, 'unknown');
  eq('reset 后推进 live', treset.observe(frame({ timestamp: TS0 + 61, t_us: 3000000 }), 61000, WALL0 + 61000).state, 'live');
}

/* ── R3-M1. t_us 速率下限：慢爬不许永久 live，慢放/高负载不误伤 ── */
{
  // P1 探针：仅 t_us +1µs/秒（timestamp 同步慢爬无关，单信号口径
  // 用 ts 正常推进陪跑）30s 全程不许 live，超阈值 stale
  var tcrawl = createFreshnessTracker();
  tcrawl.observe(frame({ timestamp: TS0, t_us: 500000000 }), 0, WALL0);
  var crawlStates = [];
  for (var ci = 1; ci <= 30; ci++) {
    crawlStates.push(tcrawl.observe(
      frame({ timestamp: TS0 + ci, t_us: 500000000 + ci }),
      ci * 1000, WALL0 + ci * 1000).state);
  }
  ok('t_us +1µs/秒慢爬 30s 永不 live', crawlStates.indexOf('live') < 0);
  eq('t_us 慢爬最终 stale', crawlStates[29], 'stale');

  // P1 探针：timestamp 真推进 + t_us +1µs/3秒，永久不许 live
  var tcrawl3 = createFreshnessTracker();
  tcrawl3.observe(frame({ timestamp: TS0, t_us: 500000000 }), 0, WALL0);
  var crawl3States = [];
  for (var cj = 1; cj <= 10; cj++) {
    crawl3States.push(tcrawl3.observe(
      frame({ timestamp: TS0 + cj * 3, t_us: 500000000 + cj }),
      cj * 3000, WALL0 + cj * 3000).state);
  }
  ok('ts 推进 + t_us +1µs/3秒永不 live', crawl3States.indexOf('live') < 0);
  eq('ts 推进 + t_us 慢爬 stale', crawl3States[9], 'stale');

  // 先 live 后转慢爬：冻结计时不被慢爬重置，超阈值 stale
  var tdecay = createFreshnessTracker();
  tdecay.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('慢爬前 live', tdecay.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000).state, 'live');
  var decayStates = [];
  for (var ck = 1; ck <= 6; ck++) {
    decayStates.push(tdecay.observe(
      frame({ timestamp: TS0 + 1 + ck, t_us: 2000000 + ck }),
      1000 + ck * 1000, WALL0 + 1000 + ck * 1000).state);
  }
  eq('live 后转 +1µs/秒慢爬超阈值 stale', decayStates[5], 'stale');

  // 慢放合法：0.1× 与 0.02× 实时都应 live（下限 0.01×）
  var tslomo = createFreshnessTracker();
  tslomo.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('0.1× 慢放 live', tslomo.observe(frame({ timestamp: TS0 + 1, t_us: 1100000 }), 1000, WALL0 + 1000).state, 'live');
  eq('0.1× 慢放持续 live', tslomo.observe(frame({ timestamp: TS0 + 2, t_us: 1200000 }), 2000, WALL0 + 2000).state, 'live');
  var tslomo2 = createFreshnessTracker();
  tslomo2.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('0.02× 慢放 live', tslomo2.observe(frame({ timestamp: TS0 + 1, t_us: 1020000 }), 1000, WALL0 + 1000).state, 'live');

  // 0.005× 低于下限：不报绿，超阈值 stale
  var ttooslow = createFreshnessTracker();
  ttooslow.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('0.005× 低于下限 unknown', ttooslow.observe(frame({ timestamp: TS0 + 1, t_us: 1005000 }), 1000, WALL0 + 1000).state, 'unknown');
  eq('0.005× 超阈值 stale', ttooslow.observe(frame({ timestamp: TS0 + 4, t_us: 1020000 }), 4000, WALL0 + 4000).state, 'stale');

  // 高负载成簇推进：t_us 每 2s 跳 0.5s 仿真量、簇间冻结帧，
  // 段速率 0.25× 达标，冻结间隔 < 阈值，全程 live 不误伤
  var tburst = createFreshnessTracker();
  tburst.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('成簇推进首簇 live', tburst.observe(frame({ timestamp: TS0 + 0.5, t_us: 1500000 }), 500, WALL0 + 500).state, 'live');
  eq('簇间冻结 1.5s 仍 live', tburst.observe(frame({ timestamp: TS0 + 2, t_us: 1500000 }), 2000, WALL0 + 2000).state, 'live');
  eq('第二簇推进 live', tburst.observe(frame({ timestamp: TS0 + 2.5, t_us: 2000000 }), 2500, WALL0 + 2500).state, 'live');
  eq('簇间冻结再 1.5s 仍 live', tburst.observe(frame({ timestamp: TS0 + 4, t_us: 2000000 }), 4000, WALL0 + 4000).state, 'live');

  // 步长抖动：增量忽大忽小（0 / 300ms / 50ms 仿真量），段摊平达标
  var tjitter = createFreshnessTracker();
  tjitter.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  tjitter.observe(frame({ timestamp: TS0 + 0.1, t_us: 1000000 }), 100, WALL0 + 100);
  eq('抖动步长段达标 live', tjitter.observe(frame({ timestamp: TS0 + 0.3, t_us: 1300000 }), 300, WALL0 + 300).state, 'live');
  eq('抖动小步后仍 live', tjitter.observe(frame({ timestamp: TS0 + 1, t_us: 1350000 }), 1000, WALL0 + 1000).state, 'live');

  // 暂停后小步恢复：首步段速率被冻结期稀释不达标，下一段自愈
  var tresume = createFreshnessTracker();
  tresume.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  tresume.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  eq('暂停冻结 stale', tresume.observe(frame({ timestamp: TS0 + 6, t_us: 2000000 }), 6000, WALL0 + 6000).state, 'stale');
  tresume.observe(frame({ timestamp: TS0 + 7, t_us: 2010000 }), 7000, WALL0 + 7000);
  eq('小步恢复下一段自愈 live', tresume.observe(frame({ timestamp: TS0 + 8, t_us: 3010000 }), 8000, WALL0 + 8000).state, 'live');
}

/* ── R3-M2. presence toggling：消失保留墓碑，同值重现续算冻结 ── */
{
  // P2 探针：t_us 冻结在场 3s → 缺席 1 帧 → 同值重现，循环不许
  // 周期报 live，最终 stale
  var ttog2 = createFreshnessTracker();
  ttog2.observe(frame({ timestamp: TS0, t_us: 5000000 }), 0, WALL0);
  eq('toggling 前 live', ttog2.observe(frame({ timestamp: TS0 + 1, t_us: 6000000 }), 1000, WALL0 + 1000).state, 'live');
  eq('t_us 冻结 3s 阈值内 live', ttog2.observe(frame({ timestamp: TS0 + 4, t_us: 6000000 }), 4000, WALL0 + 4000).state, 'live');
  eq('冻结后缺席 1 帧不许 ts 单独 live', ttog2.observe(frame({ timestamp: TS0 + 4.1 }), 4100, WALL0 + 4100).state, 'unknown');
  eq('同值重现续算冻结超阈值 stale', ttog2.observe(frame({ timestamp: TS0 + 5, t_us: 6000000 }), 5000, WALL0 + 5000).state, 'stale');
  eq('再缺席仍 stale', ttog2.observe(frame({ timestamp: TS0 + 5.1 }), 5100, WALL0 + 5100).state, 'stale');
  eq('再同值重现仍 stale', ttog2.observe(frame({ timestamp: TS0 + 6, t_us: 6000000 }), 6000, WALL0 + 6000).state, 'stale');

  // 从未推进的 t_us 消失：不许 ts 单独 live，重现同值续算
  var tnever = createFreshnessTracker();
  tnever.observe(frame({ timestamp: TS0, t_us: 777000 }), 0, WALL0);
  eq('t_us 未推进 unknown', tnever.observe(frame({ timestamp: TS0 + 1, t_us: 777000 }), 1000, WALL0 + 1000).state, 'unknown');
  eq('未推进 t_us 消失不许 ts 单独 live', tnever.observe(frame({ timestamp: TS0 + 2 }), 2000, WALL0 + 2000).state, 'unknown');
  eq('未推进 t_us 同值重现续算 stale', tnever.observe(frame({ timestamp: TS0 + 4, t_us: 777000 }), 4000, WALL0 + 4000).state, 'stale');

  // 长缺席 toggling：缺席超宽限 ts 可 live，但同值重现仍续算 stale
  var tlong = createFreshnessTracker();
  tlong.observe(frame({ timestamp: TS0, t_us: 5000000 }), 0, WALL0);
  tlong.observe(frame({ timestamp: TS0 + 1, t_us: 6000000 }), 1000, WALL0 + 1000);
  tlong.observe(frame({ timestamp: TS0 + 4, t_us: 6000000 }), 4000, WALL0 + 4000);
  eq('冻结后缺席宽限内 stale', tlong.observe(frame({ timestamp: TS0 + 5 }), 5000, WALL0 + 5000).state, 'stale');
  eq('缺席超宽限 ts 独立 live', tlong.observe(frame({ timestamp: TS0 + 9 }), 9000, WALL0 + 9000).state, 'live');
  eq('长缺席后同值重现仍 stale', tlong.observe(frame({ timestamp: TS0 + 10, t_us: 6000000 }), 10000, WALL0 + 10000).state, 'stale');

  // 缺席期仿真真在跑：重现值按缺席时长推进，段速率达标自愈 live
  var trun = createFreshnessTracker();
  trun.observe(frame({ timestamp: TS0, t_us: 5000000 }), 0, WALL0);
  trun.observe(frame({ timestamp: TS0 + 1, t_us: 6000000 }), 1000, WALL0 + 1000);
  trun.observe(frame({ timestamp: TS0 + 2 }), 2000, WALL0 + 2000);
  eq('缺席期推进后重现 live', trun.observe(frame({ timestamp: TS0 + 6, t_us: 11000000 }), 6000, WALL0 + 6000).state, 'live');

  // 刚推进过的 t_us 短暂缺席（字段抖动）不打断 live
  var tdrop = createFreshnessTracker();
  tdrop.observe(frame({ timestamp: TS0, t_us: 5000000 }), 0, WALL0);
  tdrop.observe(frame({ timestamp: TS0 + 1, t_us: 6000000 }), 1000, WALL0 + 1000);
  eq('推进后短暂缺席仍 live', tdrop.observe(frame({ timestamp: TS0 + 1.5 }), 1500, WALL0 + 1500).state, 'live');
  eq('缺席后推进重现 live', tdrop.observe(frame({ timestamp: TS0 + 2, t_us: 7000000 }), 2000, WALL0 + 2000).state, 'live');
}

/* ── R3-M3. 回退额度「持续单调」真 enforced：冻结清 monotonicSince ── */
{
  // P3 探针：回退 → 微增 → 冻结 4s → 再回退，额度不许恢复
  var tm3 = createFreshnessTracker();
  tm3.observe(frame({ timestamp: TS0, t_us: 9000000 }), 0, WALL0);
  tm3.observe(frame({ timestamp: TS0 + 1, t_us: 10000000 }), 1000, WALL0 + 1000);
  eq('首次回退 unknown', tm3.observe(frame({ timestamp: TS0 + 2, t_us: 1000 }), 2000, WALL0 + 2000).state, 'unknown');
  tm3.observe(frame({ timestamp: TS0 + 3, t_us: 2000 }), 3000, WALL0 + 3000);
  var m3Frozen = null;
  for (var mi = 4; mi <= 7; mi++) {
    m3Frozen = tm3.observe(frame({ timestamp: TS0 + mi, t_us: 2000 }), mi * 1000, WALL0 + mi * 1000);
  }
  eq('微增后冻结 4s stale', m3Frozen.state, 'stale');
  var m3Again = tm3.observe(frame({ timestamp: TS0 + 8, t_us: 500 }), 8000, WALL0 + 8000);
  ok('冻结后再次回退不许按重启放行（非 unknown 校验窗）', m3Again.state === 'stale');
  eq('额度外回退后微增仍 stale', tm3.observe(frame({ timestamp: TS0 + 9, t_us: 1500 }), 9000, WALL0 + 9000).state, 'stale');

  // 静默版：回退 → 真推进 → 静默无帧 6s → 再回退，额度同样不恢复
  var tm3b = createFreshnessTracker();
  tm3b.observe(frame({ timestamp: TS0, t_us: 9000000 }), 0, WALL0);
  tm3b.observe(frame({ timestamp: TS0 + 1, t_us: 10000000 }), 1000, WALL0 + 1000);
  tm3b.observe(frame({ timestamp: TS0 + 2, t_us: 1000 }), 2000, WALL0 + 2000);
  eq('回退后真推进 live', tm3b.observe(frame({ timestamp: TS0 + 3, t_us: 1001000 }), 3000, WALL0 + 3000).state, 'live');
  var m3bAgain = tm3b.observe(frame({ timestamp: TS0 + 9, t_us: 500 }), 9000, WALL0 + 9000);
  ok('静默后再次回退不许按重启放行', m3bAgain.state !== 'unknown');

  // 合法持续单调（重复帧间隔 < 1.5s 不打断）后二次重启仍放行
  var tm3c = createFreshnessTracker();
  tm3c.observe(frame({ timestamp: TS0, t_us: 9000000 }), 0, WALL0);
  tm3c.observe(frame({ timestamp: TS0 + 1, t_us: 9500000 }), 1000, WALL0 + 1000);
  tm3c.observe(frame({ timestamp: TS0 + 2, t_us: 1000 }), 2000, WALL0 + 2000);
  tm3c.observe(frame({ timestamp: TS0 + 3, t_us: 500000 }), 3000, WALL0 + 3000);
  tm3c.observe(frame({ timestamp: TS0 + 3.5, t_us: 500000 }), 3500, WALL0 + 3500);
  tm3c.observe(frame({ timestamp: TS0 + 4, t_us: 1000000 }), 4000, WALL0 + 4000);
  tm3c.observe(frame({ timestamp: TS0 + 5, t_us: 1500000 }), 5000, WALL0 + 5000);
  tm3c.observe(frame({ timestamp: TS0 + 6, t_us: 2000000 }), 6000, WALL0 + 6000);
  eq('持续单调后二次重启 unknown', tm3c.observe(frame({ timestamp: TS0 + 7, t_us: 1000 }), 7000, WALL0 + 7000).state, 'unknown');
  eq('二次重启递增 live', tm3c.observe(frame({ timestamp: TS0 + 8, t_us: 500000 }), 8000, WALL0 + 8000).state, 'live');
}


/* ── R4-N1. 下探-回收净慢爬：非额度下探不许下移段锚点 ── */
{
  // 大下探：每 500ms 下探 100ms 仿真量、回收到高水位+1µs，
  // 净增 2µs/秒。旧实现段增量含下探幅度虚增速率全程 live；
  // 修复后回收增量只剩 1µs，冻结超阈值 stale 且不再回 live。
  var tdip = createFreshnessTracker();
  tdip.observe(frame({ timestamp: TS0, t_us: 10000000 }), 0, WALL0);
  eq('下探-回收前 live', tdip.observe(frame({ timestamp: TS0 + 1, t_us: 11000000 }), 1000, WALL0 + 1000).state, 'live');
  var dipPeak = 11000000, dipStates = [];
  for (var di = 1; di <= 24; di++) {
    var dnow = 1000 + di * 500;
    var dtus = di % 2 === 1 ? dipPeak - 100000 : dipPeak + di / 2;
    if (di % 2 === 0) dipPeak = dtus;
    dipStates.push(tdip.observe(frame({ timestamp: TS0 + dnow / 1000, t_us: dtus }), dnow, WALL0 + dnow).state);
  }
  ok('大下探-回收冻结超阈值后全 stale', dipStates.slice(7).every(function (x) { return x === 'stale'; }));

  // 小下探：每 250ms 下探 3ms 仿真量、回收到高水位+1µs，
  // 旧实现段速率 3001µs/250ms 恰过下限；修复后同样 stale。
  var tdip3 = createFreshnessTracker();
  tdip3.observe(frame({ timestamp: TS0, t_us: 10000000 }), 0, WALL0);
  tdip3.observe(frame({ timestamp: TS0 + 1, t_us: 11000000 }), 1000, WALL0 + 1000);
  var dip3Peak = 11000000, dip3States = [];
  for (var dj = 1; dj <= 32; dj++) {
    var dnow3 = 1000 + dj * 250;
    var dtus3 = dj % 2 === 1 ? dip3Peak - 3000 : dip3Peak + 1;
    if (dj % 2 === 0) dip3Peak = dtus3;
    dip3States.push(tdip3.observe(frame({ timestamp: TS0 + dnow3 / 1000, t_us: dtus3 }), dnow3, WALL0 + dnow3).state);
  }
  ok('小下探-回收冻结超阈值后全 stale', dip3States.slice(15).every(function (x) { return x === 'stale'; }));

  // 从未 live 过的下探-回收：永不报绿，最终 stale
  var tdip0 = createFreshnessTracker();
  var dip0Peak = 11000000, dip0States = [];
  dip0States.push(tdip0.observe(frame({ timestamp: TS0, t_us: dip0Peak }), 0, WALL0).state);
  for (var dk = 1; dk <= 16; dk++) {
    var dnow0 = dk * 500;
    var dtus0 = dk % 2 === 1 ? dip0Peak - 100000 : dip0Peak + 1;
    if (dk % 2 === 0) dip0Peak = dtus0;
    dip0States.push(tdip0.observe(frame({ timestamp: TS0 + dnow0 / 1000, t_us: dtus0 }), dnow0, WALL0 + dnow0).state);
  }
  ok('下探-回收从未 live', dip0States.indexOf('live') < 0);
  eq('下探-回收最终 stale', dip0States[dip0States.length - 1], 'stale');

  // timestamp 同构：每 500ms 下探 0.4s、回收到高水位+1ms，
  // t_us 真推进陪跑。首次下探走额度（新基线），之后额度外
  // 下探不下移锚点，净慢爬冻结超阈值 stale。
  var ttsdip = createFreshnessTracker();
  ttsdip.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('ts 下探-回收前 live', ttsdip.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000).state, 'live');
  var tsPeak = TS0 + 1, tsDipStates = [];
  for (var dm = 1; dm <= 24; dm++) {
    var dnowm = 1000 + dm * 500;
    var dts = dm % 2 === 1 ? tsPeak - 0.4 : tsPeak + 0.001;
    if (dm % 2 === 0) tsPeak = dts;
    tsDipStates.push(ttsdip.observe(frame({ timestamp: dts, t_us: 2000000 + dnowm * 1000 }), dnowm, WALL0 + dnowm).state);
  }
  ok('ts 下探-回收冻结超阈值后全 stale', tsDipStates.slice(9).every(function (x) { return x === 'stale'; }));

  // 段失败 burst 变体：闲置 1s 触发换段、250ms 内 burst 2500µs
  // （段速率恰达下限），净 2501µs/1.25s。净速率不变量拦截，
  // 冻结超阈值 stale，掐阈值重新获取也被净增量门槛拦截。
  var tburst2 = createFreshnessTracker();
  tburst2.observe(frame({ timestamp: TS0, t_us: 10000000 }), 0, WALL0);
  tburst2.observe(frame({ timestamp: TS0 + 1, t_us: 11000000 }), 1000, WALL0 + 1000);
  var bPeak = 11000000, bNow = 1000, bStates = [];
  for (var bc = 0; bc < 10; bc++) {
    bNow += 1000; bPeak += 1;
    bStates.push(tburst2.observe(frame({ timestamp: TS0 + bNow / 1000, t_us: bPeak }), bNow, WALL0 + bNow).state);
    bNow += 250; bPeak += 2500;
    bStates.push(tburst2.observe(frame({ timestamp: TS0 + bNow / 1000, t_us: bPeak }), bNow, WALL0 + bNow).state);
  }
  ok('闲置-burst 净慢爬冻结超阈值后全 stale', bStates.slice(7).every(function (x) { return x === 'stale'; }));

  // 合法小幅时钟修正不误伤：下探后真推进越过高水位自愈 live
  var tcorr = createFreshnessTracker();
  tcorr.observe(frame({ timestamp: TS0, t_us: 10000000 }), 0, WALL0);
  tcorr.observe(frame({ timestamp: TS0 + 1, t_us: 11000000 }), 1000, WALL0 + 1000);
  tcorr.observe(frame({ timestamp: TS0 + 1.5, t_us: 10900000 }), 1500, WALL0 + 1500);
  tcorr.observe(frame({ timestamp: TS0 + 2, t_us: 10950000 }), 2000, WALL0 + 2000);
  eq('下探后真推进越过高水位 live', tcorr.observe(frame({ timestamp: TS0 + 2.5, t_us: 11050000 }), 2500, WALL0 + 2500).state, 'live');

  // 慢放持续推进不误伤：0.02× 连续验证净速率达标，全程 live
  var tslomo3 = createFreshnessTracker();
  tslomo3.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  var slomoStates = [];
  for (var si = 1; si <= 4; si++) {
    slomoStates.push(tslomo3.observe(
      frame({ timestamp: TS0 + si, t_us: 1000000 + si * 20000 }),
      si * 1000, WALL0 + si * 1000).state);
  }
  ok('0.02× 慢放持续 live', slomoStates.every(function (x) { return x === 'live'; }));
}

/* ── R4-N2. 回退额度增量门槛：微增攒时长不攒额度 ── */
{
  // 回退 → 每 1.4s 微增 1µs（攒够时长与最近递增）→ 再回退：
  // 增量差四个数量级，额度不恢复，不许洗回 unknown，循环同理
  var tmicro = createFreshnessTracker();
  tmicro.observe(frame({ timestamp: TS0, t_us: 9000000 }), 0, WALL0);
  tmicro.observe(frame({ timestamp: TS0 + 1, t_us: 10000000 }), 1000, WALL0 + 1000);
  eq('首次回退 unknown', tmicro.observe(frame({ timestamp: TS0 + 2, t_us: 1000 }), 2000, WALL0 + 2000).state, 'unknown');
  var mv = 1000;
  [3400, 4800, 6200].forEach(function (now) {
    mv++;
    tmicro.observe(frame({ timestamp: TS0 + now / 1000, t_us: mv }), now, WALL0 + now);
  });
  eq('微增攒额度再回退 stale 不洗 unknown', tmicro.observe(frame({ timestamp: TS0 + 6.3, t_us: 100 }), 6300, WALL0 + 6300).state, 'stale');
  mv = 100;
  [7700, 9100, 10500].forEach(function (now) {
    mv++;
    tmicro.observe(frame({ timestamp: TS0 + now / 1000, t_us: mv }), now, WALL0 + now);
  });
  eq('微增循环再回退仍 stale', tmicro.observe(frame({ timestamp: TS0 + 10.6, t_us: 10 }), 10600, WALL0 + 10600).state, 'stale');

  // timestamp 同构：回退后每 1.4s 微增 1ms，再回退不洗 unknown
  var ttsmicro = createFreshnessTracker();
  ttsmicro.observe(frame({ timestamp: TS0 + 100, t_us: 1000000 }), 0, WALL0);
  ttsmicro.observe(frame({ timestamp: TS0 + 101, t_us: 2000000 }), 1000, WALL0 + 1000);
  eq('ts 首次回退 unknown', ttsmicro.observe(frame({ timestamp: TS0 + 99, t_us: 3000000 }), 2000, WALL0 + 2000).state, 'unknown');
  [3400, 4800, 6200].forEach(function (now, idx) {
    ttsmicro.observe(frame({ timestamp: TS0 + 99.001 + idx * 0.001, t_us: 1000000 + now * 1000 }), now, WALL0 + now);
  });
  eq('ts 微增攒额度再回退 stale 不洗 unknown', ttsmicro.observe(frame({ timestamp: TS0 + 98, t_us: 8000000 }), 6300, WALL0 + 6300).state, 'stale');

  // 合法慢放重启不误伤：回退后 0.02× 推进超阈值，增量达标，
  // 二次重启额度照常恢复
  var tslrestart = createFreshnessTracker();
  tslrestart.observe(frame({ timestamp: TS0, t_us: 9000000 }), 0, WALL0);
  tslrestart.observe(frame({ timestamp: TS0 + 1, t_us: 10000000 }), 1000, WALL0 + 1000);
  tslrestart.observe(frame({ timestamp: TS0 + 2, t_us: 1000 }), 2000, WALL0 + 2000);
  for (var ri = 1; ri <= 4; ri++) {
    tslrestart.observe(frame({ timestamp: TS0 + 2 + ri, t_us: 1000 + ri * 20000 }),
      2000 + ri * 1000, WALL0 + 2000 + ri * 1000);
  }
  eq('慢放推进后二次重启 unknown（额度恢复）', tslrestart.observe(frame({ timestamp: TS0 + 6.1, t_us: 1000 }), 6100, WALL0 + 6100).state, 'unknown');
  eq('二次重启递增 live', tslrestart.observe(frame({ timestamp: TS0 + 7.1, t_us: 21000 }), 7100, WALL0 + 7100).state, 'live');
}

/* ── R4-N4. 墓碑放宽：推进中消失不闪烁，冻结后消失仍阻挡 ── */
{
  // 合法移除 t_us（消失时正在推进）：ts 单独推进全程 live，
  // 不再 unknown 2s + stale 闪烁
  var trem = createFreshnessTracker();
  trem.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  eq('移除前 live', trem.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000).state, 'live');
  var remStates = [];
  for (var rs = 2; rs <= 8; rs++) {
    remStates.push(trem.observe(frame({ timestamp: TS0 + rs }), rs * 1000, WALL0 + rs * 1000).state);
  }
  ok('合法移除 t_us 后 ts 单独全程 live 无闪烁', remStates.every(function (x) { return x === 'live'; }));

  // 对称：合法移除 timestamp，t_us 单独推进全程 live
  var trem2 = createFreshnessTracker();
  trem2.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  trem2.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  var rem2States = [];
  for (var rs2 = 2; rs2 <= 8; rs2++) {
    rem2States.push(trem2.observe(frame({ t_us: 1000000 + rs2 * 1000000 }), rs2 * 1000, WALL0 + rs2 * 1000).state);
  }
  ok('合法移除 timestamp 后 t_us 单独全程 live 无闪烁', rem2States.every(function (x) { return x === 'live'; }));

  // 低频在场：t_us 每 3s 在场且带推进证据，缺席帧 ts 推进陪跑，
  // 全程 live 不周期 unknown 闪烁
  var tlow = createFreshnessTracker();
  tlow.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  tlow.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  var lowStates = [];
  for (var lnow = 1500; lnow <= 10000; lnow += 500) {
    var lo = { timestamp: TS0 + lnow / 1000 };
    if (lnow % 3000 === 1000) lo.t_us = 1000000 + lnow * 1000;
    lowStates.push(tlow.observe(frame(lo), lnow, WALL0 + lnow).state);
  }
  ok('低频在场 t_us 全程 live 无 unknown 闪烁', lowStates.every(function (x) { return x === 'live'; }));

  // 放宽不洗证据：推进中消失、长缺席后同值重现，冻结续算 stale；
  // 真推进后自愈 live（冻结后消失仍阻挡见 R3-M2 用例）
  var treapp = createFreshnessTracker();
  treapp.observe(frame({ timestamp: TS0, t_us: 1000000 }), 0, WALL0);
  treapp.observe(frame({ timestamp: TS0 + 1, t_us: 2000000 }), 1000, WALL0 + 1000);
  eq('推进中消失缺席期 live', treapp.observe(frame({ timestamp: TS0 + 1.5 }), 1500, WALL0 + 1500).state, 'live');
  eq('长缺席期仍 live', treapp.observe(frame({ timestamp: TS0 + 5 }), 5000, WALL0 + 5000).state, 'live');
  eq('长缺席同值重现续算冻结 stale', treapp.observe(frame({ timestamp: TS0 + 6, t_us: 2000000 }), 6000, WALL0 + 6000).state, 'stale');
  eq('重现后真推进 live', treapp.observe(frame({ timestamp: TS0 + 7, t_us: 3000000 }), 7000, WALL0 + 7000).state, 'live');
}

done();
