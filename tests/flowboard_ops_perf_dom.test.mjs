/**
 * flowboard_ops_perf_dom.test.mjs — F3/F4 真 DOM 集成门禁
 * 无头 Chromium 真执行 app.js（tests/flowboard_ops_perf_probe.py，
 * route 拦截 mock，非真数据验收）。
 * R4：无 playwright 时默认非绿（fail），只有显式豁免清单
 * FLOWBOARD_DOM_WAIVER=1 才 SKIP 且打印豁免项，不假装通过。
 * R5：豁免不计 pass（不调用 ok），门禁计数里不冒充通过。
 * 探针用例增至 ~90，gate timeout 240s→420s（高 load 下防误杀，断言不降）。
 */
import { spawnSync } from 'node:child_process';
import { ok, done } from './test-utils.mjs';

console.log('=== F3/F4 真 DOM 集成门禁（无头 Chromium）===\n');
var probe = spawnSync('python3', ['-c', 'import playwright'], { encoding: 'utf8' });
if (probe.status !== 0) {
  if (process.env.FLOWBOARD_DOM_WAIVER === '1') {
    console.log('WAIVER: FLOWBOARD_DOM_WAIVER=1 显式豁免真 DOM 探针（未跑，非通过）');
    console.log('豁免清单: flowboard_ops_perf_probe.py 全部用例');
    console.log('SKIP: 真 DOM 探针未跑，豁免不计 pass');
  } else {
    console.log('FAIL: 本机无 python playwright，真 DOM 探针未跑；' +
      '如需豁免请显式 FLOWBOARD_DOM_WAIVER=1 并在证据包记录');
    ok('真 DOM 探针已运行（无 playwright 非绿）', false);
  }
} else {
  var r = spawnSync('python3', ['tests/flowboard_ops_perf_probe.py'],
    { encoding: 'utf8', timeout: 420000 });
  process.stdout.write(r.stdout || '');
  process.stderr.write(r.stderr || '');
  ok('真 DOM 探针全过（含 pageerror 计 fail）', r.status === 0);
}
done();
