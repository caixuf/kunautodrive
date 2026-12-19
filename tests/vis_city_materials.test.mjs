/**
 * vis_city_materials.test.mjs — V-C2 道路 / V-C5 城市道具 / V-C6 特殊场景
 * 程序化材质层定向测试（2026-12-19）。
 * 跑法：node --import ./tests/support/three-real-preload.mjs tests/vis_city_materials.test.mjs
 */
import { ok, eq, done } from './test-utils.mjs';
import {
  CITY_PERF_BUDGET, applyDualScaleGround, applyWorldDetail, applyWorldFacade,
  canopyClusterCount, canopyClusters, canopyDetail, facadeVariantForSeed,
  facadeWindowLit, groundRepeatForSize, hash01, makeFacadeTexture,
  makePavingTexture, makeWearTexture, markingWearAt, treeTint,
} from '../tools/flowboard/js/vis/utils/ProceduralMaterials.js';
import { createTreeView } from '../tools/flowboard/js/vis/view/TreeView.js';
import { createBuildingView } from '../tools/flowboard/js/vis/view/BuildingView.js';
import { createStreetlightView } from '../tools/flowboard/js/vis/view/StreetlightView.js';
import { createGroundView } from '../tools/flowboard/js/vis/view/GroundView.js';
import { createRoadView } from '../tools/flowboard/js/vis/view/RoadView.js';

console.log('=== V-C2/V-C5/V-C6 程序化材质 ===\n');

// ── 纯函数确定性与值域 ──
ok('hash01 确定性', hash01(3, 4, 5) === hash01(3, 4, 5));
ok('hash01 值域 [0,1)', [0, 1, 99, -7].every((a) => hash01(a, a * 3, 1) >= 0 && hash01(a, a * 3, 1) < 1));
eq('小场景树冠 5 簇', canopyClusterCount(100), CITY_PERF_BUDGET.canopyClustersNear);
eq('大图树冠降 3 簇', canopyClusterCount(5000), CITY_PERF_BUDGET.canopyClustersFar);
eq('小场景簇细节档 1', canopyDetail(100), 1);
eq('大图簇细节档 0', canopyDetail(5000), 0);

const clustersA = canopyClusters(0.37, 5);
const clustersB = canopyClusters(0.37, 5);
eq('树冠簇布局确定性', JSON.stringify(clustersA), JSON.stringify(clustersB));
ok('树冠簇非同心（簇心互异）',
  new Set(clustersA.map((c) => c.dx.toFixed(2) + ',' + c.dz.toFixed(2))).size >= 4);
ok('树冠簇半径/高度在真实行道树比例内',
  clustersA.every((c) => c.r > 0.6 && c.r < 1.9 && c.dy > 0.4 && c.dy < 3.0));
ok('树冠色相乘子值域合理',
  [0, 0.5, 1].every((v) => [0, 2, 4].every((i) =>
    treeTint(v, i).every((ch) => ch > 0.6 && ch < 1.3))));
ok('上层树冠比下层亮', treeTint(0.5, 4)[1] > treeTint(0.5, 0)[1]);

const variants = new Set();
for (let i = 0; i < 60; i++) variants.add(facadeVariantForSeed(i / 60));
eq('立面三变体都会出现', variants.size, 3);
let lit = 0;
for (let r = 0; r < 20; r++) for (let c = 0; c < 20; c++) if (facadeWindowLit(c, r, 1)) lit++;
ok('亮灯窗比例 8%..30%（实测 ' + (lit / 4) + '%）', lit > 32 && lit < 120);
eq('地面 repeat 米制（20000m/26m）', groundRepeatForSize(20000, 26), 769);
ok('标线磨损乘子 0.70..1.0',
  [[0, 0], [10, -3], [500, 220]].every(([x, z]) => {
    const w = markingWearAt(x, z);
    return w >= 0.70 && w <= 1.0;
  }));

// ── 性能预算口径 ──
ok('树 draw call 预算 ≤8', CITY_PERF_BUDGET.treeDrawCalls <= 8);
ok('大图单树三角面封顶 ≤ 3簇×20 + 干枝池',
  CITY_PERF_BUDGET.canopyClustersFar * 20 + 120 <= 200);
ok('建筑 draw call 预算 ≤14', CITY_PERF_BUDGET.buildingDrawCallsMax <= 14);
eq('地面恒 1 draw call', CITY_PERF_BUDGET.groundDrawCalls, 1);

// ── 纹理与 shader 注入（Node 桩 canvas 下不崩）──
const facadeTex = makeFacadeTexture(0);
ok('立面纹理可生成或安全退回 null', facadeTex === null || !!facadeTex.isTexture);
ok('铺装/磨损纹理可生成或安全退回 null',
  [makePavingTexture(), makeWearTexture()].every((t) => t === null || !!t.isTexture));
ok('立面纹理缓存共享', makeFacadeTexture(0) === facadeTex);

function shaderStub() {
  return {
    uniforms: {},
    vertexShader: 'void main(){\n#include <begin_vertex>\n}',
    fragmentShader: 'void main(){\n#include <map_fragment>\n}',
  };
}
const facadeMat = new THREE.MeshStandardMaterial({ map: facadeTex });
applyWorldFacade(facadeMat, { tileM: 12, roofTexture: null });
const fs1 = shaderStub();
facadeMat.onBeforeCompile(fs1);
ok('立面 shader 世界坐标采样注入',
  fs1.fragmentShader.includes('vCityWorldPos') && fs1.vertexShader.includes('instanceMatrix'));
ok('立面 shader 顶面切屋面', fs1.fragmentShader.includes('cityRoofMap'));
const detailMat = new THREE.MeshStandardMaterial({});
applyWorldDetail(detailMat, makeWearTexture(), { tileM: 2.5, strength: 0.8 });
const fs2 = shaderStub();
detailMat.onBeforeCompile(fs2);
ok('细节 shader 世界 XZ 采样注入', fs2.fragmentShader.includes('cityDetailMap'));
const groundMat = new THREE.MeshStandardMaterial({ map: facadeTex });
applyDualScaleGround(groundMat);
const fs3 = shaderStub();
groundMat.onBeforeCompile(fs3);
ok('地面双尺度 shader 注入', fs3.fragmentShader.includes('cityMacro'));

// ── 场景构建不崩 + draw call 计数 ──
function countMeshes(group) {
  let n = 0;
  group.traverse((o) => { if (o.isMesh) n++; });
  return n;
}
const roadNetwork = {
  edges: [{
    id: 0, type: 'urban', name: 'city_road', lanes: 4, lane_width: 3.5,
    nodes: [[0, 0, 0], [600, 0, 0]],
  }, {
    id: 1, type: 'urban', name: 'cross_road', lanes: 2, lane_width: 3.5,
    nodes: [[300, -200, 0], [300, 200, 0]],
  }],
};

const treeScene = new THREE.Scene();
const treeView = createTreeView(treeScene);
treeView.build(roadNetwork);
const treeStats = treeView.getStats();
ok('行道树已生成（' + treeStats.trees + ' 棵）', treeStats.trees > 10);
ok('树 draw call ≤ 预算 ' + CITY_PERF_BUDGET.treeDrawCalls
  + '（实测 ' + treeStats.drawCalls + '）',
  treeStats.drawCalls <= CITY_PERF_BUDGET.treeDrawCalls);
treeView.build(roadNetwork); // 重建不崩（共享材质不被 dispose 毒化）
ok('树重建后仍有实例', treeView.getStats().trees > 10);

// vis_module_load 用 stub THREE 自动跑本文件：无 Icosahedron 时只验纯函数+树退回路径，
 // 楼/灯/地面/道路构建断言在 three-real-preload 下跑（vis:check:all 已挂）。
if (!THREE.IcosahedronGeometry) {
  ok('stub THREE 下跳过构建断言（real preload 覆盖）', true);
  done();
} else {
const buildingScene = new THREE.Scene();
const buildingView = createBuildingView(buildingScene);
buildingView.build(roadNetwork, { perfTier: 'low' });
const buildingMeshes = countMeshes(buildingScene);
ok('程序化楼群已生成（' + buildingMeshes + ' mesh）', buildingMeshes > 0);
ok('楼群 mesh ≤ 预算 ' + CITY_PERF_BUDGET.buildingDrawCallsMax,
  buildingMeshes <= CITY_PERF_BUDGET.buildingDrawCallsMax);
buildingView.build(roadNetwork, { perfTier: 'low' });
ok('楼群重建不崩', countMeshes(buildingScene) > 0);

const lampScene = new THREE.Scene();
const lampView = createStreetlightView(lampScene);
lampView.build(roadNetwork);
eq('路灯 6 draw call（杆/底座/臂/头/透镜/辉光）', countMeshes(lampScene), 6);
lampView.build(roadNetwork);
eq('路灯重建仍 6 draw call', countMeshes(lampScene), 6);

const groundScene = new THREE.Scene();
const groundView = createGroundView(groundScene);
groundView.build(20000, roadNetwork);
eq('地面 1 mesh', countMeshes(groundScene), 1);

const roadScene = new THREE.Scene();
const roadView = createRoadView(roadScene);
roadView.build(roadNetwork);
ok('道路 ribbon 已生成（' + countMeshes(roadScene) + ' mesh）', countMeshes(roadScene) >= 4);
roadView.build(roadNetwork);
ok('道路重建不崩', countMeshes(roadScene) >= 4);

done();
}
