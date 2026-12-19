/* run_vis_smoke.mjs — 跨平台 vis 冒烟跑批（替代 bash `for t in tests/vis_*.test.mjs`，
 * 该写法在 Windows npm（cmd.exe）下解析失败，导致作者本地 `npm run vis:check:all`
 * 无法执行）。规则：
 *   - 默认用 three-preload（shim）跑 tests/vis_*.test.mjs（不抛错冒烟）；
 *   - 需要真实几何/真实 three 的测试（REAL_THREE 白名单）改用 three-real-preload；
 *     vis_roadaxis 做精确 CatmullRom 几何断言，shim 的 CatmullRomCurve3 是 Proxy 桩
 *     会采样出全零 spine（假红/假绿），必须走真实 three。
 *   - 任一失败即整体退出码 1，与旧 bash 循环一致。
 * junction_markings.test.mjs 不以 vis_ 开头，由 vis:check:junction 单独跑（真实 three）。 */
import { readdirSync, createWriteStream } from 'node:fs';
import { spawn } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';
import { tmpdir } from 'node:os';

const ROOT = join(dirname(fileURLToPath(import.meta.url)), '..');
const TESTS = join(ROOT, 'tests');

const REAL_THREE = new Set([
  'vis_roadaxis.test.mjs',  // 精确 CatmullRom 几何断言
  'vis_connector_clip.test.mjs',  // 路口 mesh/instanced 断言需要真实 scene 树
  'vis_lane_taper.test.mjs',    // 锥形 mesh 拓扑邻接断言
  'vis_viaduct_pier.test.mjs',  // 桥墩 position/scale/color 断言
  'vis_audit_route.test.mjs',   // A* 路线与路灯碰撞真实 Three 几何漫游
  'vis_marking_types.test.mjs', // 标线 type→mesh 颜色/位置 golden
  'vis_trajectory_anchor.test.mjs', // TrajectoryView 真实 CatmullRom 样条与顶点前向锚定守卫
  'vis_scene_invariants.test.mjs', // 3D 场景几何不变量（Raycaster + 俯仰 + 标线贴地）
  'vis_road_facility.test.mjs',    // 路口设施 + 独立左转箭头信号头真实 Three 材质校验
  'vis_perception_wireframe.test.mjs', // 感知 12 边线框/分类色/建筑排除（需要真实 BufferAttribute）
]);

/* R3：timeout 非法值不再静默回退默认（旧 Number(x)||180000 把
 * 'abc'/0/-5 全吞成默认，排查时无从知道自己设错了）——显式报错退出。 */
function parseTimeoutMs(raw) {
  if (raw === undefined || raw === '') return 180000;
  const v = Number(raw);
  if (!Number.isFinite(v) || v <= 0) {
    console.error(`VIS_SMOKE_TIMEOUT_MS 非法: ${JSON.stringify(raw)}（须正数毫秒）`);
    process.exit(2);
  }
  return v;
}
const PER_TEST_TIMEOUT_MS = parseTimeoutMs(process.env.VIS_SMOKE_TIMEOUT_MS);

/* R3：日志落盘可复核（VIS_SMOKE_LOG 覆盖，默认 tmpdir/vis-smoke.log），
 * stdout 同步透传，跑完打印日志路径。 */
const LOG_PATH = process.env.VIS_SMOKE_LOG || join(tmpdir(), 'vis-smoke.log');
const logStream = createWriteStream(LOG_PATH, { flags: 'w' });
function emit(chunk, isErr = false) {
  (isErr ? process.stderr : process.stdout).write(chunk);
  logStream.write(chunk);
}

/* R3：spawnSync timeout 只杀直接子进程，测试再 spawn 的孙进程
 * （如 npx/eslint/浏览器）会成孤儿继续占 CPU。改 spawn + detached
 * 进程组，超时对整个进程组 SIGKILL（POSIX；Windows 回退杀子进程）。 */
function runOne(t) {
  return new Promise((resolve) => {
    const pre = REAL_THREE.has(t) ? 'three-real-preload' : 'three-preload';
    emit(`--- ${t} ---\n`);
    const child = spawn(process.execPath,
      ['--import', `./tests/support/${pre}.mjs`, join('tests', t)],
      { cwd: ROOT, detached: process.platform !== 'win32' });
    let timedOut = false;
    const timer = setTimeout(() => {
      timedOut = true;
      try {
        if (process.platform !== 'win32' && child.pid) process.kill(-child.pid, 'SIGKILL');
        else child.kill('SIGKILL');
      } catch { try { child.kill('SIGKILL'); } catch { /* 已退出 */ } }
    }, PER_TEST_TIMEOUT_MS);
    child.stdout.on('data', (d) => emit(d));
    child.stderr.on('data', (d) => emit(d, true));
    child.on('error', (err) => {
      clearTimeout(timer);
      emit(`SPAWN-ERROR ${t}: ${err.message}\n`, true);
      resolve(false);
    });
    child.on('close', (status) => {
      clearTimeout(timer);
      if (timedOut) {
        emit(`TIMEOUT ${t} > ${PER_TEST_TIMEOUT_MS}ms（进程组已 SIGKILL，判红不挂死）\n`, true);
        resolve(false);
      } else {
        if (status !== 0) emit(`EXIT ${t} status=${status}\n`, true);
        resolve(status === 0);
      }
    });
  });
}

const tests = readdirSync(TESTS)
  .filter((f) => f.startsWith('vis_') && f.endsWith('.test.mjs'))
  .sort();

let failed = false;
for (const t of tests) {
  if (!(await runOne(t))) failed = true;
}
emit(`vis-smoke log: ${LOG_PATH}\n`);
logStream.end();
process.exit(failed ? 1 : 0);
