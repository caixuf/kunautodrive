/* run_vis_smoke.mjs — 跨平台 vis 冒烟跑批（替代 bash `for t in tests/vis_*.test.mjs`，
 * 该写法在 Windows npm（cmd.exe）下解析失败，导致作者本地 `npm run vis:check:all`
 * 无法执行）。规则：
 *   - 默认用 three-preload（shim）跑 tests/vis_*.test.mjs（不抛错冒烟）；
 *   - 需要真实几何/真实 three 的测试（REAL_THREE 白名单）改用 three-real-preload；
 *     vis_roadaxis 做精确 CatmullRom 几何断言，shim 的 CatmullRomCurve3 是 Proxy 桩
 *     会采样出全零 spine（假红/假绿），必须走真实 three。
 *   - 任一失败即整体退出码 1，与旧 bash 循环一致。
 * junction_markings.test.mjs 不以 vis_ 开头，由 vis:check:junction 单独跑（真实 three）。
 * R4：日志路径不可写时降级为只透传+警告（不崩）；退出前等 logStream
 * finish 落盘；timeout 上界校验。parseTimeoutMs/createLogSink 导出供单测，
 * 主流程只在直接运行时执行（import 不跑批）。 */
import { readdirSync, createWriteStream } from 'node:fs';
import { spawn } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';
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
  'vis_vehicle_view_r2.test.mjs', // R2 集成: SpotLight/灯锚点/fallback 几何断言需要真实 three（package.json 同口径）
  'vis_vehicle_view_r3.test.mjs', // R3: 冻结无信号/徽标锚定/简化形体几何断言需要真实 three（package.json 同口径）
  'vis_vehicle_view_r4.test.mjs', // R4: 畸形冻结/换组清状态/徽标自愈/车轮轴向几何断言需要真实 three（package.json 同口径）
  'vis_vehicle_view_r5.test.mjs', // R5: 矮容器徽标/雾散射/分段尾灯/环深度/轮拱几何断言需要真实 three（package.json 同口径）
  'vis_vehicle_view_r6.test.mjs', // R6: 冻结环后弧/雾因子/fallback 形体几何断言需要真实 three（package.json 同口径）
]);

/* timeout 校验：非法值显式报错（R3），上界 1 小时（R4）——超大值
 * 如 99999999999 会让 setTimeout 溢出成 1ms 误杀，或把挂死测试
 * 的判红推迟到不可接受；单测超时超过 1 小时没有合法用途。 */
export const VIS_SMOKE_TIMEOUT_MAX_MS = 3600000;
export function parseTimeoutMs(raw) {
  if (raw === undefined || raw === '') return 180000;
  const v = Number(raw);
  if (!Number.isFinite(v) || v <= 0 || v > VIS_SMOKE_TIMEOUT_MAX_MS) {
    throw new RangeError(
      `VIS_SMOKE_TIMEOUT_MS 非法: ${JSON.stringify(raw)}（须 1..${VIS_SMOKE_TIMEOUT_MAX_MS} 毫秒）`);
  }
  return v;
}

/* 日志落盘 sink（R4）：路径不可写（目录不存在/无权限/是目录）时
 * createWriteStream 异步 emit error，旧版无 error 监听直接崩进程，
 * 整批冒烟因日志问题全灭。现降级为只透传 stdout/stderr + 一次警告，
 * 跑批结果不受日志影响。close() 等 stream finish/error 后 resolve，
 * 调用方退出前 await，保证日志完整落盘不截尾。 */
export function createLogSink(logPath, warn = (m) => process.stderr.write(m)) {
  let stream = null;
  let disabled = false;
  try {
    stream = createWriteStream(logPath, { flags: 'w' });
  } catch (err) {
    disabled = true;
    warn(`vis-smoke log 不可写（${logPath}: ${err.message}），降级为只透传不落盘\n`);
  }
  if (stream) {
    stream.on('error', (err) => {
      if (!disabled) {
        disabled = true;
        warn(`vis-smoke log 不可写（${logPath}: ${err.message}），降级为只透传不落盘\n`);
      }
    });
  }
  return {
    get disabled() { return disabled; },
    write(chunk) {
      if (!disabled && stream && stream.writable) {
        try { stream.write(chunk); } catch { disabled = true; }
      }
    },
    close() {
      if (!stream || disabled || stream.destroyed || stream.writableEnded) {
        if (stream && !stream.destroyed) stream.destroy();
        return Promise.resolve();
      }
      return new Promise((resolve) => {
        stream.once('finish', resolve);
        stream.once('error', resolve);
        stream.end();
      });
    },
  };
}

async function main() {
  let perTestTimeoutMs;
  try {
    perTestTimeoutMs = parseTimeoutMs(process.env.VIS_SMOKE_TIMEOUT_MS);
  } catch (err) {
    console.error(err.message);
    process.exit(2);
  }
  const logPath = process.env.VIS_SMOKE_LOG || join(tmpdir(), 'vis-smoke.log');
  const sink = createLogSink(logPath);
  const emit = (chunk, isErr = false) => {
    (isErr ? process.stderr : process.stdout).write(chunk);
    sink.write(chunk);
  };

  /* spawn + detached 进程组，超时对整个进程组 SIGKILL（POSIX；
   * Windows 回退杀子进程），孙进程不留孤儿占 CPU。 */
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
      }, perTestTimeoutMs);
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
          emit(`TIMEOUT ${t} > ${perTestTimeoutMs}ms（进程组已 SIGKILL，判红不挂死）\n`, true);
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
  emit(sink.disabled
    ? 'vis-smoke log: 不可写，已降级透传（见警告）\n'
    : `vis-smoke log: ${logPath}\n`);
  await sink.close(); // 等 finish 落盘再 exit，日志不截尾
  process.exit(failed ? 1 : 0);
}

const isMain = process.argv[1]
  && import.meta.url === pathToFileURL(process.argv[1]).href;
if (isMain) {
  main().catch((err) => {
    console.error('vis-smoke runner 异常:', err);
    process.exit(1);
  });
}
