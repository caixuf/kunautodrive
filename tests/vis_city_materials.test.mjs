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
  makePavingTexture, makeWearTexture, treeTint,
} from '../tools/flowboard/js/vis/utils/ProceduralMaterials.js';
import { getStdMaterial, getBox, disposeOwned } from '../tools/flowboard/js/vis/core/AssetFactory.js';
import { createConnectorView } from '../tools/flowboard/js/vis/view/ConnectorView.js';
import { createRoadFacilityView } from '../tools/flowboard/js/vis/view/RoadFacilityView.js';
import { createGarageView } from '../tools/flowboard/js/vis/view/GarageView.js';
import { createETCGateView } from '../tools/flowboard/js/vis/view/ETCGateView.js';
import { createViaductView } from '../tools/flowboard/js/vis/view/ViaductView.js';
import { createTrafficLightView } from '../tools/flowboard/js/vis/view/TrafficLightView.js';
import { createBarrierView } from '../tools/flowboard/js/vis/view/BarrierView.js';
import { createStreetFurnitureView } from '../tools/flowboard/js/vis/view/StreetFurnitureView.js';
import { createWorldPropsView } from '../tools/flowboard/js/vis/view/WorldPropsView.js';
import { createTreeView } from '../tools/flowboard/js/vis/view/TreeView.js';
import { createBuildingView } from '../tools/flowboard/js/vis/view/BuildingView.js';
import { createStreetlightView } from '../tools/flowboard/js/vis/view/StreetlightView.js';
import { createGroundView } from '../tools/flowboard/js/vis/view/GroundView.js';
import { createRoadView } from '../tools/flowboard/js/vis/view/RoadView.js';
import { createConstructionView } from '../tools/flowboard/js/vis/view/ConstructionView.js';
import { groundSegmentCount } from '../tools/flowboard/js/vis/view/GroundView.js';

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
ok('株间色相差图内可见（黄绿株 R-B 与深绿株差 >0.5）',
  (treeTint(1, 2)[0] - treeTint(1, 2)[2]) - (treeTint(0, 2)[0] - treeTint(0, 2)[2]) > 0.5);

const variants = new Set();
for (let i = 0; i < 60; i++) variants.add(facadeVariantForSeed(i / 60));
eq('立面三变体都会出现', variants.size, 3);
let lit = 0;
for (let r = 0; r < 40; r++) for (let c = 0; c < 40; c++) if (facadeWindowLit(c, r, 1)) lit++;
ok('白天亮灯窗近零 ≤6%（实测 ' + (lit / 16).toFixed(1) + '%）', lit / 16 <= 6);
eq('地面 repeat 米制（20000m/26m）', groundRepeatForSize(20000, 26), 769);
// getStdMaterial 位置参数契约：对象传参/非有限数必须抛错（R1 静默失效回归）
for (const bad of [{ roughness: 0.5 }, NaN, Infinity, '0.5']) {
  let threw = false;
  try { getStdMaterial(0x123456, bad, 0.1); } catch { threw = true; }
  ok('getStdMaterial 拒绝非有限 roughness=' + String(bad), threw);
}
{
  const m = getStdMaterial(0x123456, 0.45, 0.25);
  // smoke 假 three 不存 roughness/metalness：真 three 严断言，假桩只断言返回材质
  ok('getStdMaterial 真值落位', !!m
    && (typeof m.roughness !== 'number' || m.roughness === 0.45)
    && (typeof m.metalness !== 'number' || m.metalness === 0.25));
}
// R3 值域收口：color 非 24 位整数 / roughness/metalness 越 [0,1] 抛错
for (const [c, r, mt] of [[-1, 0.5, 0], [0x1000000, 0.5, 0], [1.5, 0.5, 0],
  ['red', 0.5, 0], [0x123456, 1.5, 0], [0x123456, -0.1, 0],
  [0x123456, 0.5, 45], [0x123456, 0.5, -1]]) {
  let threw = false;
  try { getStdMaterial(c, r, mt); } catch { threw = true; }
  ok(`getStdMaterial 拒绝越界 color=${String(c)} r=${r} m=${mt}`, threw);
}
{
  const lo = getStdMaterial(0x000000, 0, 1);
  const hi = getStdMaterial(0xffffff, 1, 0);
  ok('getStdMaterial 边界值 0/1 可用', !!lo && !!hi
    && (typeof lo.roughness !== 'number' || lo.roughness === 0)
    && (typeof hi.metalness !== 'number' || hi.metalness === 0));
}

// ── 性能预算口径 ──
ok('树 draw call 预算 ≤8', CITY_PERF_BUDGET.treeDrawCalls <= 8);
ok('程序化盒体楼群 draw call 预算 ≤14（城市 glTF 模型不在此口径，总账见证据包）',
  CITY_PERF_BUDGET.buildingDrawCallsMax <= 14);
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
ok('细节 shader 替换体内含 diffuse 赋值',
  fs2.fragmentShader.includes('diffuseColor.rgb *= mix(vec3(1.0), cityDetail'));
ok('立面 shader 替换体内含 diffuse 赋值',
  fs1.fragmentShader.includes('diffuseColor.rgb *= texture2D(map, cityUv).rgb'));
{
  const a = new THREE.MeshStandardMaterial({});
  const b = new THREE.MeshStandardMaterial({});
  applyWorldDetail(a, makeWearTexture(), { tileM: 2.5, strength: 0.8 });
  applyWorldDetail(b, makeWearTexture(), { tileM: 7, strength: 0.45 });
  eq('细节 shader 不同 tile/strength 同程序缓存键',
    a.customProgramCacheKey(), b.customProgramCacheKey());
  const c1 = new THREE.MeshStandardMaterial({ map: facadeTex });
  const c2 = new THREE.MeshStandardMaterial({ map: facadeTex });
  applyWorldFacade(c1, { tileM: 12, roofTexture: null });
  applyWorldFacade(c2, { tileM: 6, roofTexture: facadeTex });
  eq('立面 shader 不同 tile/roof 同程序缓存键',
    c1.customProgramCacheKey(), c2.customProgramCacheKey());
  let threw = false;
  try {
    a.onBeforeCompile({ uniforms: {}, vertexShader: 'void main(){}', fragmentShader: 'void main(){}' });
  } catch { threw = true; }
  ok('shader 注入替换未命中抛错', threw);
}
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
ok('程序化盒体楼群 mesh ≤ 预算 ' + CITY_PERF_BUDGET.buildingDrawCallsMax
  + '（glTF 城市模型另计）',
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

// ── R2：真实几何三角面预算（去自证，数真实 BufferGeometry）──
function geoTris(geo) {
  if (!geo) return 0;
  if (geo.index) return geo.index.count / 3;
  return (geo.attributes.position ? geo.attributes.position.count : 0) / 3;
}
{
  let canopyTris = 0;
  let pitCast = null;
  treeScene.traverse((o) => {
    if (!o.isInstancedMesh) return;
    if (o.material && o.material.transparent) pitCast = o.castShadow;
    // 树冠簇 = flatShading 材质的 instanced mesh
    if (o.material && o.material.flatShading) canopyTris += geoTris(o.geometry) * o.count;
  });
  const perTree = canopyTris / treeView.getStats().trees;
  ok('真实树冠三角面/棵=' + perTree.toFixed(0) + ' ≤ 簇数×80',
    perTree <= treeView.getStats().clustersPerTree * 80 + 1);
  eq('树池 AO 盘 castShadow 关', pitCast, false);
}

function spy(obj) {
  let n = 0;
  const orig = obj.dispose.bind(obj);
  obj.dispose = () => { n++; orig(); };
  return () => n;
}
// 找场景内真实共享资产并先断言在场（R3：spy 目标不在场景=空转假绿）
function sharedAssetInScene(scene) {
  let found = null;
  scene.traverse((o) => {
    if (found || !o.isMesh) return;
    if (o.geometry && o.geometry.userData.sharedAsset) found = o.geometry;
    else if (o.material && o.material.userData && o.material.userData.sharedAsset) found = o.material;
  });
  return found;
}

// ── R3：Building castShadow 按近/远批次分别断言（bodies/roofs/podiums 同口径）──
{
  const sc = new THREE.Scene();
  const bv = createBuildingView(sc);
  const batchShadows = () => {
    const out = { near: [], far: [] };
    sc.traverse((o) => {
      if (!o.isInstancedMesh || !o.name.startsWith('building-')) return;
      if (o.name.endsWith('-near')) out.near.push([o.name, o.castShadow]);
      if (o.name.endsWith('-far')) out.far.push([o.name, o.castShadow]);
    });
    return out;
  };
  bv.build(roadNetwork, { perfTier: 'high' });
  const hi = batchShadows();
  ok('high 近批次存在 bodies+roofs（' + hi.near.map((x) => x[0]).join(',') + '）',
    hi.near.some((x) => x[0] === 'building-bodies-near')
    && hi.near.some((x) => x[0] === 'building-roofs-near'));
  ok('high 近批次 castShadow 全 true（含 roofs/podiums）',
    hi.near.length > 0 && hi.near.every((x) => x[1] === true));
  ok('high 远批次存在且 castShadow 全 false',
    hi.far.length > 0 && hi.far.every((x) => x[1] === false));
  bv.build(roadNetwork, { perfTier: 'low' });
  const lo = batchShadows();
  ok('low 档近/远批次 castShadow 全关',
    [...lo.near, ...lo.far].length > 0
    && [...lo.near, ...lo.far].every((x) => x[1] === false));
  // Building clear 所有权：自有材质释放、重建不崩
  let ownSpy = null;
  sc.traverse((o) => {
    if (o.isInstancedMesh && o.material && !o.material.userData.sharedAsset && !ownSpy) {
      ownSpy = spy(o.material);
    }
  });
  ok('Building 自有材质在场（spy 目标真实）', !!ownSpy);
  bv.clear();
  ok('Building clear 释放自有材质', ownSpy && ownSpy() >= 1);
  bv.build(roadNetwork, { perfTier: 'low' });
  ok('Building clear 后重建有 mesh', countMeshes(sc) > 0);
}

// ── R3：Ground 模式切换 repeat/color（map 非空必跑，禁止条件跳过）──
{
  // preload 的 canvas 桩 getImageData 无 data，地面纹理生成返回 null，
  // 旧测试只能条件跳过 repeat 断言。装真像素桩（getImageData 返回
  // 真实 Uint8ClampedArray）后 map 必须非空、断言必跑。
  const realCtx = new Proxy({}, {
    get: (t, k) => {
      if (k === 'getImageData') return (x, y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h });
      if (k === 'measureText') return () => ({ width: 0 });
      return () => ({ addColorStop() {} });
    },
    set: () => true,
  });
  globalThis.document.createElement = (tag) => (tag === 'canvas'
    ? { width: 0, height: 0, getContext: () => realCtx } : {});
  const sc = new THREE.Scene();
  const gv = createGroundView(sc);
  gv.build(20000, roadNetwork); // 合成（2 边）
  const mesh = gv.getMesh();
  ok('地面 map 非空（real preload canvas 必须生成纹理）', !!mesh.material.map);
  eq('合成地面 repeat=20000/160', mesh.material.map.repeat.x, 125);
  gv.setAuthoritativeMode(true);
  ok('切自然后 map 非空', !!mesh.material.map);
  eq('切自然地面 repeat=20000/26', mesh.material.map.repeat.x, 769);
  eq('模式切换 color 恢复白', mesh.material.color.getHex(), 0xffffff);
  gv.setAuthoritativeMode(false);
  eq('切回合成 repeat=125', mesh.material.map.repeat.x, 125);
}
// ── R3：Ground cutout 同样分段 + size 自适应 ──
{
  eq('地面分段 20000m→96', groundSegmentCount(20000), 96);
  eq('地面分段 2000m→10', groundSegmentCount(2000), 10);
  eq('地面分段小尺寸下限 4', groundSegmentCount(100), 4);
  const garageRn = { edges: [
    { id: 0, type: 'garage_hall', name: 'b1', lanes: 2, lane_width: 3.5,
      nodes: [[0, -10.5, -4.5], [130, -10.5, -4.5]] },
    { id: 1, type: 'urban', name: 'u', lanes: 2, lane_width: 3.5,
      nodes: [[0, 0, 0], [300, 0, 0]] },
  ] };
  const sc = new THREE.Scene();
  const gv = createGroundView(sc);
  gv.build(20000, garageRn);
  const geo = gv.getMesh().geometry;
  const tris = geoTris(geo);
  ok('cutout 地面三角面分段量级（实测 ' + tris + '，旧 ShapeGeometry 8）', tris > 10000);
  // 最大三角边长 ≤ ~300m（格边 208m 对角 294m），无巨三角
  const pos = geo.attributes.position;
  const idx = geo.index;
  let maxEdge = 0;
  let holeTris = 0;
  for (let t = 0; t < idx.count; t += 3) {
    const pts = [0, 1, 2].map((k) => [pos.getX(idx.getX(t + k)), pos.getY(idx.getX(t + k))]);
    for (let k = 0; k < 3; k++) {
      const a2 = pts[k], b2 = pts[(k + 1) % 3];
      maxEdge = Math.max(maxEdge, Math.hypot(a2[0] - b2[0], a2[1] - b2[1]));
    }
    const cx = (pts[0][0] + pts[1][0] + pts[2][0]) / 3;
    const cy = (pts[0][1] + pts[1][1] + pts[2][1]) / 3;
    // cutout 本地 XY：x∈[-12,142] 量级、y=-z，车库在原点附近
    if (cx > -10 && cx < 140 && Math.abs(cy) < 20) holeTris++;
  }
  ok('cutout 地面最大三角边 ≤300m（实测 ' + maxEdge.toFixed(0) + '）', maxEdge <= 300);
  eq('cutout 挖空区内无地面三角（前景不被地面盖）', holeTris, 0);
}

// ── R2：路面围裙几何（孤端外伸，前景不再断层）──
{
  const sc = new THREE.Scene();
  const rv = createRoadView(sc);
  rv.build({ edges: [{ id: 0, type: 'urban', name: 'u', lanes: 4, lane_width: 3.5,
    nodes: [[0, 0, 0], [600, 0, 0]] }] });
  let minX = Infinity;
  sc.traverse((o) => {
    if (!o.isMesh || !o.geometry.attributes.position) return;
    const pos = o.geometry.attributes.position;
    for (let i = 0; i < pos.count; i++) minX = Math.min(minX, pos.getX(i));
  });
  ok('孤端围裙外伸至 x≤-80（实测 ' + minX.toFixed(0) + '）', minX <= -80);
}
// ── R3：T 型路口围裙不穿横路 + 权威地图不外伸 + 端点格界误判 ──
{
  const bounds = (scene) => {
    let minX = Infinity, maxX = -Infinity, minZ = Infinity, maxZ = -Infinity;
    scene.traverse((o) => {
      if (!o.isMesh || !o.geometry.attributes.position) return;
      const pos = o.geometry.attributes.position;
      for (let i = 0; i < pos.count; i++) {
        minX = Math.min(minX, pos.getX(i)); maxX = Math.max(maxX, pos.getX(i));
        minZ = Math.min(minZ, pos.getZ(i)); maxZ = Math.max(maxZ, pos.getZ(i));
      }
    });
    return { minX, maxX, minZ, maxZ };
  };
  // T 型：支路 (300,0)->(300,-200) 端点落在横路 (0,0)-(600,0) 边段中部。
  // 旧判定支路起点孤端外伸穿横路向北 90m（three z=-y，北为 -z 方向越界）。
  const tScene = new THREE.Scene();
  createRoadView(tScene).build({ edges: [
    { id: 0, type: 'urban', name: 'main', lanes: 4, lane_width: 3.5,
      nodes: [[0, 0, 0], [600, 0, 0]] },
    { id: 1, type: 'urban', name: 'stem', lanes: 2, lane_width: 3.5,
      nodes: [[300, -8, 0], [300, -200, 0]] },
  ] });
  const tb = bounds(tScene);
  // 横路半宽 7m+人行道等侧向带 ~14m；支路外伸穿横路会到 z≈-90 量级
  ok('T 型路口围裙不越横路（minZ=' + tb.minZ.toFixed(0) + ' > -30）', tb.minZ > -30);
  // 支路远端孤端仍外伸（南端 z=200 方向外伸到 ~290）
  ok('T 型支路孤端仍外伸（maxZ=' + tb.maxZ.toFixed(0) + ' > 260）', tb.maxZ > 260);
  // 权威地图（>12 边）孤端不外伸
  const authEdges = [];
  for (let i = 0; i < 14; i++) {
    authEdges.push({ id: i, type: 'urban', name: 'u' + i, lanes: 2, lane_width: 3.5,
      nodes: [[i * 100, 500, 0], [i * 100 + 60, 500, 0]] });
  }
  const aScene = new THREE.Scene();
  createRoadView(aScene).build({ edges: authEdges });
  const ab = bounds(aScene);
  ok('权威地图不外伸（minX=' + ab.minX.toFixed(0) + ' > -30）', ab.minX > -30);
  // 端点格界：矩形环路在角点留 100.24/100.26 跨 0.5m 网格界的缝，
  // 旧键误判 a 端孤端向东外伸到 x≈190；新距离判定认邻接、全环不外伸
  const gScene = new THREE.Scene();
  createRoadView(gScene).build({ edges: [
    { id: 0, type: 'urban', name: 'a', lanes: 2, lane_width: 3.5,
      nodes: [[0, 0, 0], [100.24, 0, 0]] },
    { id: 1, type: 'urban', name: 'b', lanes: 2, lane_width: 3.5,
      nodes: [[100.26, 0, 0], [100.26, 100, 0]] },
    { id: 2, type: 'urban', name: 'c', lanes: 2, lane_width: 3.5,
      nodes: [[100.26, 100, 0], [0, 100, 0]] },
    { id: 3, type: 'urban', name: 'd', lanes: 2, lane_width: 3.5,
      nodes: [[0, 100, 0], [0, 0, 0]] },
  ] });
  const gb = bounds(gScene);
  ok('端点格界邻接不外伸（maxX=' + gb.maxX.toFixed(0) + ' < 130）', gb.maxX < 130);
}

// ── R2/R3：clear() 所有权 dispose-spy（目标必须真实在场）──
{
  // Connector：共享几何不释放、自有补丁材质释放、InstancedMesh 释放
  const sc = new THREE.Scene();
  const cv = createConnectorView(sc);
  const connRn = { edges: [...roadNetwork.edges,
    { id: 2, type: 'viaduct_highway', name: 'v', bridge: true, lanes: 4, lane_width: 3.5,
      nodes: [[0, 120, 9], [600, 120, 9]] }] };
  cv.build(connRn);
  cv.build(connRn); // 重建不崩
  const sharedInScene = sharedAssetInScene(sc);
  ok('Connector 共享资产在场（spy 目标真实）', !!sharedInScene);
  const sharedSpy = spy(sharedInScene);
  let ownMatSpy = null;
  let instSpy = null;
  sc.traverse((o) => {
    if (o.isMesh && o.material && !o.material.userData.sharedAsset && !ownMatSpy) {
      ownMatSpy = spy(o.material);
    }
    if (o.isInstancedMesh && !instSpy) instSpy = spy(o);
  });
  cv.clear();
  eq('Connector 共享几何不释放', sharedSpy(), 0);
  ok('Connector 自有材质释放', ownMatSpy && ownMatSpy() >= 1);
  ok('Connector InstancedMesh 释放', instSpy && instSpy() >= 1);
}
{
  // Tree/Barrier/Furniture：自有材质释放、共享材质不释放
  const sc = new THREE.Scene();
  const tv = createTreeView(sc);
  tv.build(roadNetwork);
  let trunkSpy = null;
  sc.traverse((o) => {
    if (o.isInstancedMesh && o.material && o.material.map && !o.material.flatShading && !trunkSpy) {
      trunkSpy = spy(o.material);
    }
  });
  tv.clear();
  ok('Tree 自有树干材质释放', trunkSpy && trunkSpy() >= 1);

  const bsc = new THREE.Scene();
  const bv2 = createBarrierView(bsc);
  const hwRn = { edges: [{ id: 0, type: 'highway', name: 'highway', lanes: 4,
    lane_width: 3.5, nodes: [[0, 0, 0], [600, 0, 0]] }] };
  bv2.build(hwRn);
  bv2.build(hwRn);
  // R3：空 barriers 布局不吞 highway 自动护栏
  bv2.build(hwRn, { barriers: { posts: [], spans: [] } });
  ok('空 barriers 布局仍生成 highway 护栏', countMeshes(bsc) >= 3);
  {
    let culled = 0; let inst = 0;
    bsc.traverse((o) => { if (o.isInstancedMesh) { inst++; if (o.frustumCulled) culled++; } });
    ok('Barrier InstancedMesh 关视锥裁剪（' + inst + ' 批）', inst >= 3 && culled === 0);
    // R3 桩位沿弧长插值：长直道桩位互异、横梁段数与桩数同量级
    const longScene = new THREE.Scene();
    createBarrierView(longScene).build({ edges: [{ id: 0, type: 'highway', name: 'highway',
      lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [4000, 0, 0]] }] },
      { barriers: { posts: [], spans: [] } });
    const counts = [];
    let postXs = null;
    longScene.traverse((o) => {
      if (!o.isInstancedMesh) return;
      counts.push(o.count);
      if (!postXs && o.count > 1000) {
        postXs = new Set();
        const m = new THREE.Matrix4();
        for (let i = 0; i < Math.min(o.count, 200); i++) {
          o.getMatrixAt(i, m);
          postXs.add(m.elements[12].toFixed(1) + ',' + m.elements[14].toFixed(1));
        }
      }
    });
    ok('Barrier 长直道桩位互异（前200桩 ' + (postXs ? postXs.size : 0) + ' 个位置）',
      postXs && postXs.size > 150);
    ok('Barrier 横梁段数与桩数同量级（counts=' + counts.join(',') + '）',
      counts.some((c) => c > 3000));
  }
  ok('Barrier 构建+重建有 mesh', countMeshes(bsc) >= 3);
  let reflSpy = null;
  bsc.traverse((o) => {
    if (o.isMesh && o.material && o.material.emissiveIntensity === 0.35) reflSpy = spy(o.material);
  });
  bv2.clear();
  ok('Barrier reflector 自有材质释放', reflSpy && reflSpy() >= 1);

  const fsc = new THREE.Scene();
  const fv = createStreetFurnitureView(fsc);
  fv.build(roadNetwork);
  fv.build(roadNetwork);
  ok('Furniture 构建+重建有 mesh', countMeshes(fsc) > 0);
  const sharedInScene = sharedAssetInScene(fsc);
  ok('Furniture 共享资产在场（spy 目标真实）', !!sharedInScene);
  const geoSpy = spy(sharedInScene);
  let signSpy = null;
  fsc.traverse((o) => {
    if (o.isMesh && o.material && o.material.map && !signSpy) signSpy = spy(o.material);
  });
  fv.clear();
  eq('Furniture 共享几何不释放', geoSpy(), 0);
  ok('Furniture 自有牌面材质释放', signSpy && signSpy() >= 1);
}
{
  // RoadFacility / Garage / ETC / Viaduct / TrafficLight 构建+重建
  const rfScene = new THREE.Scene();
  const rf = createRoadFacilityView(rfScene);
  const store = { roadNetwork, entities: [{ type: 'tl', id: 1, x: 300, y: 8, heading: 0 }],
    scenarioName: 't', roadHash: 'a' };
  rf.update(store, 16);
  rf.update({ ...store, roadHash: 'b' }, 32);
  ok('RoadFacility 构建+重建不崩', countMeshes(rfScene) >= 0);
  rf.clear();

  const gScene = new THREE.Scene();
  const gv2 = createGarageView(gScene);
  const garageRn = { edges: [
    { id: 0, type: 'garage_hall', name: 'b1', lanes: 2, lane_width: 3.5,
      nodes: [[0, -10.5, -4.5], [130, -10.5, -4.5]] },
    { id: 1, type: 'urban', name: 'u', lanes: 2, lane_width: 3.5,
      nodes: [[0, 0, 0], [300, 0, 0]] },
  ] };
  gv2.build(garageRn, { parkingSlots: [{ x: 3200, y: -6.5, z: 0, heading: 1.57 },
    { x: 3204, y: -6.5, z: 0, heading: 1.57 }] });
  ok('Garage 构建有 mesh（' + countMeshes(gScene) + '）', countMeshes(gScene) > 5);
  const sharedInScene = sharedAssetInScene(gScene);
  ok('Garage 共享资产在场（spy 目标真实）', !!sharedInScene);
  const curbSpy = spy(sharedInScene);
  gv2.clear();
  gv2.build(garageRn, {});
  ok('Garage 重建不崩', countMeshes(gScene) > 0);
  gv2.clear();
  eq('Garage 不释放共享资产', curbSpy(), 0);

  const eScene = new THREE.Scene();
  const etc = createETCGateView(eScene);
  etc.update({ entities: [{ type: 'etc_gate', id: 7, x: 100, y: 0, heading: 0, state: 'closed' }] });
  ok('ETC 构建有 mesh', countMeshes(eScene) > 5);
  let etcMatSpy = null;
  eScene.traverse((o) => {
    if (o.isMesh && o.material && !o.material.userData.sharedAsset && !etcMatSpy) etcMatSpy = spy(o.material);
  });
  etc.update({ entities: [] }); // 池淘汰
  ok('ETC 池淘汰释放自有材质', etcMatSpy && etcMatSpy() >= 1);
  etc.update({ entities: [{ type: 'etc_gate', id: 8, x: 100, y: 0, heading: 0, state: 'open' }] });
  etc.clear();
  eq('ETC clear 后场景空', countMeshes(eScene), 0);

  const vScene = new THREE.Scene();
  const vv = createViaductView(vScene);
  vv.build({ length: 200, laneCount: 4 });
  ok('Viaduct 构建有 mesh', countMeshes(vScene) > 5);
  let singletonSpy = null;
  vScene.traverse((o) => {
    if (o.isMesh && o.material && o.material.userData.sharedAsset && !singletonSpy) {
      singletonSpy = spy(o.material);
    }
  });
  vv.build({ length: 200, laneCount: 4 }); // 重建
  ok('Viaduct 重建有 mesh', countMeshes(vScene) > 5);
  eq('Viaduct 单例材质不 dispose', singletonSpy ? singletonSpy() : 0, 0);

  const tScene = new THREE.Scene();
  const tl = createTrafficLightView(tScene);
  const tlEnt = (state) => ({ entities: [{ type: 'tl', id: 3, x: 50, y: 6, heading: 0, state }] });
  tl.update(tlEnt('red'));
  const halos = () => {
    const out = [];
    tScene.traverse((o) => {
      const m = o.material;
      if (m && m.userData && m.userData.haloMat) out.push(m.userData.haloMat.opacity);
    });
    return out;
  };
  const redHalos = halos();
  ok('信号灯红相位 halo 恰一亮（' + redHalos.join(',') + '）',
    redHalos.filter((v) => v > 0.3).length === 1);
  tl.update(tlEnt('green'));
  const greenHalos = halos();
  ok('信号灯绿相位 halo 换位亮（' + greenHalos.join(',') + '）',
    greenHalos.filter((v) => v > 0.3).length === 1
    && greenHalos.indexOf(Math.max(...greenHalos)) !== redHalos.indexOf(Math.max(...redHalos)));
  let haloSpy = null;
  tScene.traverse((o) => {
    const m = o.material;
    if (m && m.userData && m.userData.haloMat && !haloSpy) haloSpy = spy(m.userData.haloMat);
  });
  tl.update({ entities: [] }); // 池淘汰含 halo
  ok('TrafficLight 池淘汰释放 halo 材质', haloSpy && haloSpy() >= 1);
  tl.update(tlEnt('red'));
  tl.clear();
  eq('TrafficLight clear 后场景空', countMeshes(tScene), 0);
}
{
  // WorldProps 材质真值（getStdMaterial 位置参数修复的落位断言）
  const sc = new THREE.Scene();
  const wp = createWorldPropsView(sc);
  wp.build(null, { signs: [], furniture: [
    { kind: 'hydrant', x: 0, y: 0 }, { kind: 'bench', x: 5, y: 0 },
    { kind: 'ev_charger', x: 10, y: 0 },
  ], props: [] });
  const roughs = new Set();
  sc.traverse((o) => { if (o.isMesh && o.material) roughs.add(o.material.roughness); });
  ok('WorldProps 消火栓 roughness=0.45 真值', roughs.has(0.45));
  ok('WorldProps 长椅 roughness=0.72 真值', roughs.has(0.72));
  wp.build(null, { signs: [], furniture: [{ kind: 'hydrant', x: 0, y: 0 }], props: [] });
  ok('WorldProps 重建不崩', countMeshes(sc) > 0);
  wp.clear();
}

{
  // R3：Construction/WorldProps/RoadFacility clear 统一 disposeOwned 所有权
  const cScene = new THREE.Scene();
  const cons = createConstructionView(cScene);
  cons.build({ edges: [{ id: 0, type: 'urban', name: 'u', lanes: 4, lane_width: 3.5,
    length: 600, nodes: [[0, 0, 0], [600, 0, 0]] }] });
  ok('Construction 构建有 mesh', countMeshes(cScene) > 0);
  let consMatSpy = null; let consInstSpy = null;
  cScene.traverse((o) => {
    if (o.isMesh && o.material && !consMatSpy) consMatSpy = spy(o.material);
    if (o.isInstancedMesh && !consInstSpy) consInstSpy = spy(o);
  });
  ok('Construction spy 目标在场', !!consMatSpy && !!consInstSpy);
  cons.clear();
  ok('Construction clear 释放自有材质', consMatSpy() >= 1);
  ok('Construction clear 释放 InstancedMesh', consInstSpy() >= 1);
  eq('Construction clear 后场景空', countMeshes(cScene), 0);
  cons.build({ edges: [{ id: 0, type: 'urban', name: 'u', lanes: 4, lane_width: 3.5,
    length: 600, nodes: [[0, 0, 0], [600, 0, 0]] }] });
  ok('Construction 重建有 mesh', countMeshes(cScene) > 0);

  const wScene = new THREE.Scene();
  const wp2 = createWorldPropsView(wScene);
  wp2.build(null, { signs: [], furniture: [
    { kind: 'hydrant', x: 0, y: 0 }, { kind: 'ev_charger', x: 10, y: 0 },
  ], props: [] });
  const wpShared = sharedAssetInScene(wScene);
  ok('WorldProps 共享资产在场', !!wpShared);
  const wpSharedSpy = spy(wpShared);
  let wpOwnSpy = null;
  wScene.traverse((o) => {
    if (o.isMesh && o.material && !o.material.userData.sharedAsset && !wpOwnSpy) {
      wpOwnSpy = spy(o.material);
    }
  });
  ok('WorldProps 自有材质在场', !!wpOwnSpy);
  wp2.clear();
  eq('WorldProps 不释放共享资产', wpSharedSpy(), 0);
  ok('WorldProps 释放自有材质', wpOwnSpy() >= 1);
  wp2.build(null, { signs: [], furniture: [{ kind: 'hydrant', x: 0, y: 0 }], props: [] });
  ok('WorldProps clear 后重建有 mesh', countMeshes(wScene) > 0);

  const rfScene2 = new THREE.Scene();
  const rf2 = createRoadFacilityView(rfScene2);
  const rfStore = { roadNetwork, entities: [{ type: 'tl', id: 1, x: 300, y: 8, heading: 0 }],
    scenarioName: 't', roadHash: 'a' };
  rf2.update(rfStore, 16);
  let rfMatSpy = null;
  rfScene2.traverse((o) => {
    if (o.isMesh && o.material && !rfMatSpy) rfMatSpy = spy(o.material);
  });
  if (rfMatSpy) {
    rf2.clear();
    ok('RoadFacility clear 释放自有材质', rfMatSpy() >= 1);
  } else {
    ok('RoadFacility 本数据无 mesh（clear 空转可接受）', countMeshes(rfScene2) === 0);
    rf2.clear();
  }
  rf2.update({ ...rfStore, roadHash: 'b' }, 32);
  ok('RoadFacility clear 后重建不崩', countMeshes(rfScene2) >= 0);
}

done();
}
