/* run_vis_smoke.mjs — 跨平台 vis 冒烟跑批（替代 bash `for t in tests/vis_*.test.mjs`，
 * 该写法在 Windows npm（cmd.exe）下解析失败，导致作者本地 `npm run vis:check:all`
 * 无法执行）。规则：
 *   - 默认用 three-preload（shim）跑 tests/vis_*.test.mjs（不抛错冒烟）；
 *   - 需要真实几何/真实 three 的测试（REAL_THREE 白名单）改用 three-real-preload；
 *     vis_roadaxis 做精确 CatmullRom 几何断言，shim 的 CatmullRomCurve3 是 Proxy 桩
 *     会采样出全零 spine（假红/假绿），必须走真实 three。
 *   - 任一失败即整体退出码 1，与旧 bash 循环一致。
 * junction_markings.test.mjs 不以 vis_ 开头，由 vis:check:junction 单独跑（真实 three）。 */
import { readdirSync } from 'node:fs';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';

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

const tests = readdirSync(TESTS)
  .filter((f) => f.startsWith('vis_') && f.endsWith('.test.mjs'))
  .sort();

let failed = false;
for (const t of tests) {
  const pre = REAL_THREE.has(t) ? 'three-real-preload' : 'three-preload';
  console.log(`--- ${t} ---`);
  const r = spawnSync(process.execPath,
    ['--import', `./tests/support/${pre}.mjs`, join('tests', t)],
    { stdio: 'inherit', cwd: ROOT });
  if (r.status !== 0) failed = true;
}
process.exit(failed ? 1 : 0);
