/**
 * flowboard_ops_perf_dom.test.mjs — F3/F4 真 DOM 集成门禁
 * 无头 Chromium 真执行 app.js（tests/flowboard_ops_perf_probe.py，
 * route 拦截 mock，非真数据验收）：refresh 判定链、acceptConfirm
 * 防双发/回焦、焦点陷阱、关框停轮询。替代旧源码正则契约。
 * 环境无 playwright 时明示 SKIP（不假装通过真 DOM）。
 */
import { spawnSync } from 'node:child_process';
import { ok, done } from './test-utils.mjs';

console.log('=== F3/F4 真 DOM 集成门禁（无头 Chromium）===\n');
var probe = spawnSync('python3', ['-c', 'import playwright'], { encoding: 'utf8' });
if (probe.status !== 0) {
  console.log('SKIP: 本机无 python playwright，真 DOM 探针未跑（非通过）');
  ok('playwright 缺失明示 SKIP', true);
} else {
  var r = spawnSync('python3', ['tests/flowboard_ops_perf_probe.py'],
    { encoding: 'utf8', timeout: 120000 });
  process.stdout.write(r.stdout || '');
  process.stderr.write(r.stderr || '');
  ok('真 DOM 探针全过', r.status === 0);
}
done();
