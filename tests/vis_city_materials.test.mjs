/**
 * vis_city_materials.test.mjs — V-C2 道路 / V-C5 城市道具 / V-C6 特殊场景
 * 程序化材质层定向测试（2026-12-19）。
 * 跑法：node --import ./tests/support/three-real-preload.mjs tests/vis_city_materials.test.mjs
 */
import { ok, eq, done } from './test-utils.mjs';
import { readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import {
  parseTimeoutMs, createLogSink, VIS_SMOKE_TIMEOUT_MAX_MS,
} from './run_vis_smoke.mjs';
import {
  CITY_PERF_BUDGET, applyDualScaleGround, applyLaneWear, applyWorldDetail, applyWorldFacade,
  canopyClusterCount, canopyClusters, canopyDetail, canopyIsNear, CANOPY_NEAR_MAX,
  facadeVariantForSeed, laneWearModulation, laneWearBucketKey, laneWearBucketSpec,
  laneWearDepthAt, applyCanopyShade, CITY_GRASS_GRAIN_GLSL,
  facadeWindowLit, groundRepeatForSize, hash01, makeFacadeTexture,
  makePavingTexture, makeWearTexture, treeTint, clearProceduralTextureCache,
  STOREFRONT_TILE_M, STOREFRONT_BAYS, STOREFRONT_DOOR_BAY,
  STOREFRONT_TILE_Y_M, STOREFRONT_DOOR_CENTER_M, storefrontDoorPhase,
  STOREFRONT_GLASS_TOP_M, STOREFRONT_FASCIA_TOP_M, STOREFRONT_PODIUM_MIN_M,
  makeStorefrontTexture,
} from '../tools/flowboard/js/vis/utils/ProceduralMaterials.js';
import { getStdMaterial, getBox, getCylinder, getPlane, disposeOwned } from '../tools/flowboard/js/vis/core/AssetFactory.js';
import { createConnectorView, guideDashHitsWaitingBox, filterGuideDashesInWaitingBoxes } from '../tools/flowboard/js/vis/view/ConnectorView.js';
import { createRoadFacilityView } from '../tools/flowboard/js/vis/view/RoadFacilityView.js';
import { createGarageView } from '../tools/flowboard/js/vis/view/GarageView.js';
import { createETCGateView } from '../tools/flowboard/js/vis/view/ETCGateView.js';
import { createViaductView } from '../tools/flowboard/js/vis/view/ViaductView.js';
import { createTrafficLightView } from '../tools/flowboard/js/vis/view/TrafficLightView.js';
import { createBarrierView } from '../tools/flowboard/js/vis/view/BarrierView.js';
import { createStreetFurnitureView } from '../tools/flowboard/js/vis/view/StreetFurnitureView.js';
import { createWorldPropsView } from '../tools/flowboard/js/vis/view/WorldPropsView.js';
import { createTreeView } from '../tools/flowboard/js/vis/view/TreeView.js';
import { createBuildingView, BUILDING_BASE_TIERS, BUILDING_GRASS_PLATE_COLOR } from '../tools/flowboard/js/vis/view/BuildingView.js';
import { createStreetlightView } from '../tools/flowboard/js/vis/view/StreetlightView.js';
import { createGroundView } from '../tools/flowboard/js/vis/view/GroundView.js';
import { createRoadView, strictLaneWidth } from '../tools/flowboard/js/vis/view/RoadView.js';
import { setMapData, mapDataForScenario, resolveMapId } from '../tools/flowboard/js/vis/model/MapData.js';
import { createConstructionView } from '../tools/flowboard/js/vis/view/ConstructionView.js';
import { groundSegmentCount } from '../tools/flowboard/js/vis/view/GroundView.js';
import { signTextLayout, SIGNAL_LENS_PALETTE, SIGNAL_LENS_EMISSIVE_SCALE } from '../tools/flowboard/js/vis/utils/CanvasTextureFactory.js';
import { SCENE } from '../tools/flowboard/js/vis/theme/tokens.js';

console.log('=== V-C2/V-C5/V-C6 程序化材质 ===\n');

// ── 纯函数确定性与值域 ──
ok('hash01 确定性', hash01(3, 4, 5) === hash01(3, 4, 5));
ok('hash01 值域 [0,1)', [0, 1, 99, -7].every((a) => hash01(a, a * 3, 1) >= 0 && hash01(a, a * 3, 1) < 1));
eq('小场景树冠 9 簇（R15 外围小簇破轮廓）', canopyClusterCount(100), 9);
eq('大图树冠降 3 簇', canopyClusterCount(5000), CITY_PERF_BUDGET.canopyClustersFar);
eq('极小近批簇细节档 2（R15 近景 detail）', canopyDetail(40), 2);
eq('近批簇细节档 1（R15 前景树不降 0）', canopyDetail(120), 1);
eq('R16 近批超上限降 detail 0 保险', canopyDetail(CANOPY_NEAR_MAX + 1), 0);

const clustersA = canopyClusters(0.37, 5);
const clustersB = canopyClusters(0.37, 5);
eq('树冠簇布局确定性', JSON.stringify(clustersA), JSON.stringify(clustersB));
ok('树冠簇非同心（簇心互异）',
  new Set(clustersA.map((c) => c.dx.toFixed(2) + ',' + c.dz.toFixed(2))).size >= 4);
ok('树冠簇半径/高度在真实行道树比例内',
  clustersA.every((c) => c.r > 0.3 && c.r < 1.9 && c.dy > 0.1 && c.dy < 3.0)); // R15 外围小簇 r 可至 0.32
ok('树冠色相乘子值域合理',
  [0, 0.5, 1].every((v) => [0, 2, 4].every((i) =>
    treeTint(v, i).every((ch) => ch > 0.6 && ch < 1.3))));
ok('R10 簇间明暗：顶簇最亮、背/底簇最暗', treeTint(0.5, 3)[1] > treeTint(0.5, 0)[1] && treeTint(0.5, 0)[1] > treeTint(0.5, 4)[1]);
ok('株间色相差图内可见（黄绿株 R-B 与深绿株差 >0.5）',
  (treeTint(1, 2)[0] - treeTint(1, 2)[2]) - (treeTint(0, 2)[0] - treeTint(0, 2)[2]) > 0.5);

const variants = new Set();
for (let i = 0; i < 60; i++) variants.add(facadeVariantForSeed(i / 60));
eq('立面三变体都会出现', variants.size, 3);
let lit = 0;
for (let r = 0; r < 40; r++) for (let c = 0; c < 40; c++) if (facadeWindowLit(c, r, 1)) lit++;
ok('R10 白天亮灯窗再降 ≤1.2%（实测 ' + (lit / 16).toFixed(2) + '%）', lit / 16 <= 1.2);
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

// ── R4：getBox/getCylinder/getPlane 值域 ──
for (const [label, fn] of [
  ['getBox 负宽', () => getBox(-1, 1, 1)],
  ['getBox 零高', () => getBox(1, 0, 1)],
  ['getBox NaN', () => getBox(NaN, 1, 1)],
  ['getBox 超大', () => getBox(10001, 1, 1)],
  ['getCylinder 负半径', () => getCylinder(-0.1, 0.2, 1)],
  ['getCylinder 双零半径', () => getCylinder(0, 0, 1)],
  ['getCylinder 零高', () => getCylinder(0.1, 0.2, 0)],
  ['getCylinder seg 非整数', () => getCylinder(0.1, 0.2, 1, 7.5)],
  ['getCylinder seg 过小', () => getCylinder(0.1, 0.2, 1, 2)],
  ['getCylinder seg 过大', () => getCylinder(0.1, 0.2, 1, 129)],
  ['getPlane 负宽', () => getPlane(-2, 1)],
  ['getPlane Infinity', () => getPlane(1, Infinity)],
]) {
  let threw = false;
  try { fn(); } catch { threw = true; }
  ok('AssetFactory 拒绝 ' + label, threw);
}

// ── R4：smoke timeout 上界 + 日志不可写降级 + finish 落盘 ──
eq('smoke timeout 默认 180s', parseTimeoutMs(undefined), 180000);
eq('smoke timeout 上界值可用', parseTimeoutMs(String(VIS_SMOKE_TIMEOUT_MAX_MS)),
  VIS_SMOKE_TIMEOUT_MAX_MS);
for (const bad of ['abc', '0', '-5', String(VIS_SMOKE_TIMEOUT_MAX_MS + 1), '99999999999']) {
  let threw = false;
  try { parseTimeoutMs(bad); } catch { threw = true; }
  ok('smoke timeout 拒绝 ' + bad, threw);
}
{
  const warnings = [];
  const badSink = createLogSink('/nonexistent-dir-vcity-r4/vis-smoke.log',
    (m) => warnings.push(m));
  badSink.write('透传内容不落盘\n');
  await new Promise((r) => setTimeout(r, 80));
  ok('smoke 日志不可写降级不崩（disabled+警告）',
    badSink.disabled && warnings.length >= 1);
  await badSink.close();
  const goodPath = join(tmpdir(), 'vis-smoke-r4-test.log');
  const goodSink = createLogSink(goodPath, (m) => warnings.push(m));
  goodSink.write('line1\n');
  goodSink.write('line2-tail\n');
  await goodSink.close(); // 等 finish 后文件必须完整
  eq('smoke 日志 close 后完整落盘', readFileSync(goodPath, 'utf8'), 'line1\nline2-tail\n');
  ok('smoke 日志可写时不降级', !goodSink.disabled);
}

// ── 性能预算口径 ──
ok('R16 树 draw call 预算 =5（干/枝/池+近/远两批，记账修正）', CITY_PERF_BUDGET.treeDrawCalls === 5);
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
    if (o.name === 'tree-pit') pitCast = o.castShadow; // R7 土坑台座（旧 AO 盘）
    // 树冠簇按命名识别（R14 平滑法线关 flatShading，不再以材质标志识别）
    if (o.name && o.name.startsWith('tree-canopy-')) canopyTris += geoTris(o.geometry) * o.count;
  });
  const perTree = canopyTris / treeView.getStats().trees;
  ok('真实树冠三角面/棵=' + perTree.toFixed(0) + ' ≤ 簇数×80',
    perTree <= treeView.getStats().clustersPerTree * 80 + 1);
  eq('树池土坑台座 castShadow 关', pitCast, false);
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
  // R4 podium 存在性：高层裙楼批次必须真实存在（旧断言只查 bodies/roofs，
  // podium 缺席时 castShadow 全 true 仍空转绿）
  bv.build(roadNetwork, { perfTier: 'high' });
  let podiumMesh = null;
  sc.traverse((o) => {
    if (o.isInstancedMesh && o.name.startsWith('building-podiums-')) podiumMesh = o;
  });
  ok('podium 裙楼批次存在且实例数>0（' + (podiumMesh ? podiumMesh.name + '×' + podiumMesh.count : '无') + '）',
    !!podiumMesh && podiumMesh.count > 0);
  const podiumMatSpy = podiumMesh ? spy(podiumMesh.material) : null;
  const podiumGeoSpy = podiumMesh ? spy(podiumMesh.geometry) : null;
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
  // podium 材质/几何跨批次共享：disposeOwned 去重，只释放一次不误杀重建
  eq('podium 共享材质只 dispose 一次', podiumMatSpy ? podiumMatSpy() : -1, 1);
  eq('podium 共享几何只 dispose 一次', podiumGeoSpy ? podiumGeoSpy() : -1, 1);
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

// ── R4：围裙走廊求交截断（端点距横路 10.5/12/20m）+ 单边闭环自邻接 ──
{
  const bounds = (scene) => {
    let minX = Infinity, maxX = -Infinity, minZ = Infinity, maxZ = -Infinity;
    const verts = [];
    scene.traverse((o) => {
      if (!o.isMesh || !o.geometry.attributes.position) return;
      const pos = o.geometry.attributes.position;
      for (let i = 0; i < pos.count; i++) {
        const x = pos.getX(i), z = pos.getZ(i);
        minX = Math.min(minX, x); maxX = Math.max(maxX, x);
        minZ = Math.min(minZ, z); maxZ = Math.max(maxZ, z);
        verts.push([x, z]);
      }
    });
    return { minX, maxX, minZ, maxZ, verts };
  };
  // 横路 4 车道全走廊半宽 7+6.38=13.38（three 北缘 z=-13.38）；
  // 支路端点在横路南侧 d 米。旧版 d=10.5/12/20 均判孤端外伸 90m 穿路。
  for (const d of [10.5, 12, 20]) {
    const sc = new THREE.Scene();
    createRoadView(sc).build({ edges: [
      { id: 0, type: 'urban', name: 'main', lanes: 4, lane_width: 3.5,
        nodes: [[0, 0, 0], [600, 0, 0]] },
      { id: 1, type: 'urban', name: 'stem', lanes: 2, lane_width: 3.5,
        nodes: [[300, -d, 0], [300, -200, 0]] },
    ] });
    const b = bounds(sc);
    ok(`围裙 d=${d}m 不穿横路走廊（minZ=${b.minZ.toFixed(1)} > -14.5）`, b.minZ > -14.5);
    if (d === 20) {
      // d=20 截断长度约 20-13.38-0.5=6.1m：围裙存在但止于走廊缘外
      const apronVerts = b.verts.filter(([x, z]) => x > 295 && x < 305 && z > 13.5 && z < 19.5);
      ok('围裙 d=20m 截断后仍外伸约 6m（顶点 ' + apronVerts.length + '）',
        apronVerts.length > 0);
    }
  }
  // 单边闭环：一条 edge 自成方形环，首尾重合认自邻接，全环不外伸
  const loopScene = new THREE.Scene();
  createRoadView(loopScene).build({ edges: [
    { id: 0, type: 'urban', name: 'loop', lanes: 2, lane_width: 3.5,
      nodes: [[0, 0, 0], [100, 0, 0], [100, 100, 0], [0, 100, 0], [0, 0, 0]] },
  ] });
  const lb = bounds(loopScene);
  // ENU y 0..100 → three z 0..-100，走廊外扩约 10m
  ok('单边闭环自邻接不外伸（maxX=' + lb.maxX.toFixed(0) + ' < 125, minX='
    + lb.minX.toFixed(0) + ' > -25, minZ=' + lb.minZ.toFixed(0) + ' > -125）',
    lb.maxX < 125 && lb.minX > -25 && lb.minZ > -125 && lb.maxZ < 25);
}

// ── R4：磨损软斑对比度（记录 canvas 渐变停点，算实际调制深度）──
{
  const stops = [];
  const ellipseScales = [];
  const recCtx = new Proxy({}, {
    get: (t, k) => {
      if (k === 'getImageData') return (x, y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h });
      if (k === 'measureText') return () => ({ width: 0 });
      if (k === 'scale') return (sx, sy) => ellipseScales.push([sx, sy]);
      if (k === 'createRadialGradient') {
        return (x0, y0, r0, x1, y1, r1) => ({
          addColorStop: (off, col) => stops.push({ col, r: r1 }),
        });
      }
      if (k === 'createLinearGradient') {
        return () => ({ addColorStop: (off, col) => stops.push({ col, r: 0 }) });
      }
      return () => {};
    },
    set: () => true,
  });
  globalThis.document.createElement = (tag) => (tag === 'canvas'
    ? { width: 0, height: 0, getContext: () => recCtx } : {});
  clearProceduralTextureCache();
  const wearTex = makeWearTexture();
  ok('磨损纹理重生成非空', !!wearTex);
  // 暗斑中心停点 rgba(v,v,v,a)：基底 242 上的有效调制 (242(1-a)+v·a)/242
  let minMod = 1;
  for (const { col } of stops) {
    const m = /^rgba\((\d+),\1,\1,([0-9.]+)\)$/.exec(col);
    if (!m) continue;
    const v = Number(m[1]), a = Number(m[2]);
    if (v < 200 && a > 0.3) minMod = Math.min(minMod, (242 * (1 - a) + v * a) / 242);
  }
  ok('磨损暗斑调制深度 0.70..0.82（R8 降云团对比，实测 ' + minMod.toFixed(2) + '）',
    minMod >= 0.70 && minMod <= 0.82);
  // R5 strong 档（沥青专用）对比再抬：调制深度 ≤0.68，标线档不变
  stops.length = 0;
  ellipseScales.length = 0;
  clearProceduralTextureCache();
  const strongTex = makeWearTexture(true);
  ok('strong 磨损纹理非空且与默认档不同缓存', !!strongTex && strongTex !== wearTex);
  // R16 strong 口径：随机斑极低对比大尺度（低频调制 ≥0.93）
  // + 中频椭圆 wisps 全删（ellipse scale 零记录）；磨损结构
  // 改车道对齐轮迹（laneWearModulation 断言见 R16 段）。
  let lowMod = 1;
  for (const { col, r } of stops) {
    const m = /^rgba\((\d+),\1,\1,([0-9.]+)\)$/.exec(col);
    if (!m) continue;
    const v = Number(m[1]), a = Number(m[2]);
    if (v >= 200) continue;
    const mod = (242 * (1 - a) + v * a) / 242;
    if (r >= 70) lowMod = Math.min(lowMod, mod);
  }
  ok('R16 strong 随机斑极低对比（低频调制 ' + lowMod.toFixed(3) + ' ≥0.93）',
    lowMod >= 0.93 && lowMod < 1);
  ok('R16 strong 中频椭圆 wisps 已删（椭圆绘制 ' + ellipseScales.length + ' 次）',
    ellipseScales.length === 0);
}

// ── R4：路口补丁羽化裙边 + 导流虚线整段不碎 ──
{
  const sc = new THREE.Scene();
  const cv = createConnectorView(sc);
  cv.build({ edges: [
    { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
    { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
    { id: 's', type: 'urban', name: 's', lanes: 4, lane_width: 3.5, nodes: [[0, -160, 0], [0, 0, 0]] },
    { id: 'n', type: 'urban', name: 'n', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [0, 160, 0]] },
  ] });
  let patch = null, guide = null;
  sc.traverse((o) => {
    if (o.name === 'junction-patch') patch = o;
    if (o.name === 'turn-guide-dashes') guide = o;
  });
  ok('路口补丁 mesh 在场', !!patch);
  const colAttr = patch && patch.geometry.attributes.color;
  ok('补丁顶点 alpha 属性 4 分量', !!colAttr && colAttr.itemSize === 4);
  let aMin = 1, aMax = 0;
  if (colAttr) {
    for (let i = 0; i < colAttr.count; i++) {
      aMin = Math.min(aMin, colAttr.getW(i));
      aMax = Math.max(aMax, colAttr.getW(i));
    }
  }
  ok('补丁羽化 alpha 0→1（min=' + aMin + ' max=' + aMax + '）', aMin === 0 && aMax === 1);
  ok('补丁材质 transparent+vertexColors',
    !!patch && patch.material.transparent && patch.material.vertexColors);
  {
    // R5 裁剪至车行道并集：4 车道十字 hw=7，全部补丁顶点须满足
    // |x|≤7.01 或 |z|≤7.01（四角象限人行道/草地零外溢），
    // 羽化 alpha<1 的顶点同样在并集内（羽化只在路面内）
    const posAttr = patch.geometry.attributes.position;
    let spill = 0; let featherSpill = 0; let corner = 0;
    for (let i = 0; i < posAttr.count; i++) {
      const vx = posAttr.getX(i), vz = posAttr.getZ(i);
      const inUnion = Math.abs(vx) <= 7.01 || Math.abs(vz) <= 7.01;
      if (!inUnion) spill++;
      if (colAttr.getW(i) < 1 && !inUnion) featherSpill++;
      if (Math.abs(vx) > 7.01 && Math.abs(vz) > 7.01) corner++;
    }
    ok('路口补丁裁剪至车行道并集（外溢顶点 ' + spill + '/' + posAttr.count + '）',
      posAttr.count > 0 && spill === 0 && corner === 0);
    ok('路口补丁羽化只在路面内（羽化外溢 ' + featherSpill + '）', featherSpill === 0);
  }
  ok('导流虚线 mesh 在场', !!guide && guide.count >= 4);
  const lens = [];
  { // R8 guide 无条件断言（旧 if(guide) 条件跳过=空转假绿）
    const m = new THREE.Matrix4();
    for (let i = 0; i < (guide ? guide.count : 0); i++) {
      guide.getMatrixAt(i, m);
      lens.push(Math.hypot(m.elements[0], m.elements[2]));
    }
  }
  // 整段 dash 弦长约 1.2m（待转区虚线 0.65m/前端线约 3.1m 同批）；
  // 碎片化旧版会出现大量 <0.45m 碎段
  const fullDashes = lens.filter((l) => l >= 0.9 && l <= 1.3).length;
  ok('导流虚线无碎片（最短 ' + Math.min(...lens).toFixed(2)
    + 'm ≥0.45，整段 dash ' + fullDashes + ' 条）',
    lens.length >= 4 && Math.min(...lens) >= 0.45 && fullDashes >= 4);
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
    // R4 包围球恢复裁剪：每批 computeBoundingSphere 覆盖实例且 frustumCulled 开
    let inst = 0; let culledOk = 0; let sphereOk = 0;
    let postMesh = null; let totalTris = 0;
    bsc.traverse((o) => {
      if (!o.isInstancedMesh) return;
      inst++;
      if (o.frustumCulled) culledOk++;
      if (o.boundingSphere && o.boundingSphere.radius > 100) sphereOk++;
      if (o.name === 'barrier-posts') postMesh = o;
      totalTris += geoTris(o.geometry) * o.count;
    });
    ok('Barrier 包围球+视锥裁剪恢复（' + inst + ' 批）',
      inst >= 4 && culledOk === inst && sphereOk === inst);
    ok('Barrier Tri 预算 ≤' + CITY_PERF_BUDGET.barrierTrisPerPost + '/桩（实测 '
      + (totalTris / postMesh.count).toFixed(1) + '）',
      totalTris / postMesh.count <= CITY_PERF_BUDGET.barrierTrisPerPost);
    // 桩距均匀 + 侧向偏移：600m 直道两侧桩 x 间距恒 2m、|z|=半宽7+0.5
    const postPts = [];
    {
      const m = new THREE.Matrix4();
      for (let i = 0; i < postMesh.count; i++) {
        postMesh.getMatrixAt(i, m);
        postPts.push([m.elements[12], m.elements[14]]);
      }
    }
    let spacingOk = true; let offsetOk = true;
    for (const sideSign of [1, -1]) {
      const xs = postPts.filter(([, z]) => Math.sign(z) === sideSign)
        .map(([x]) => x).sort((a, b) => a - b);
      for (let i = 1; i < xs.length; i++) {
        if (Math.abs(xs[i] - xs[i - 1] - 2.0) > 0.02) spacingOk = false;
      }
      if (xs.length < 250) spacingOk = false;
    }
    for (const [, z] of postPts) if (Math.abs(Math.abs(z) - 7.5) > 0.02) offsetOk = false;
    ok('Barrier 桩距均匀 2m（两侧各 >250 桩）', spacingOk);
    ok('Barrier 桩侧向偏移恒 7.5m', offsetOk);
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
  {
    // spans/posts 契约：任一侧单独非空即权威，缺失侧派生
    const countsOf = (scene) => {
      const out = {};
      scene.traverse((o) => { if (o.isInstancedMesh) out[o.name] = o.count; });
      return out;
    };
    const spansScene = new THREE.Scene();
    createBarrierView(spansScene).build(null, { barriers: {
      posts: [],
      spans: [
        { x: 2, y: 0, z: 0, len: 4, heading: 0 },
        { x: 6, y: 0, z: 0, len: 4, heading: 0 },
      ],
    } });
    const sc1 = countsOf(spansScene);
    ok('Barrier spans-only 派生桩（3 桩/2 梁）',
      sc1['barrier-posts'] === 3 && sc1['barrier-beams-upper'] === 2);
    const postsScene = new THREE.Scene();
    createBarrierView(postsScene).build(null, { barriers: {
      posts: [
        { x: 0, y: 0, z: 0, heading: 0 },
        { x: 2, y: 0, z: 0, heading: 0 },
        { x: 4, y: 0, z: 0, heading: 0 },
      ],
      spans: [],
    } });
    const sc2 = countsOf(postsScene);
    ok('Barrier posts-only 派生横梁（3 桩/2 梁）',
      sc2['barrier-posts'] === 3 && sc2['barrier-beams-upper'] === 2);
    const badScene = new THREE.Scene();
    createBarrierView(badScene).build(null, { barriers: {
      posts: [], spans: [{ x: 0, y: 0, z: 0, len: -1, heading: 0 }],
    } });
    eq('Barrier 非法 span 不生成几何', countMeshes(badScene), 0);
    // R5 权威判定后置过滤三回归：全非法不吞 highway 自动护栏
    const allBadScene = new THREE.Scene();
    createBarrierView(allBadScene).build(hwRn, { barriers: {
      posts: [{ x: NaN, y: 0, z: 0, heading: 0 }, { x: 0, y: Infinity, z: 0, heading: 0 }],
      spans: [{ x: 0, y: 0, z: 0, len: NaN, heading: 0 }],
    } });
    ok('Barrier 全非法权威数据回退 highway 自动护栏',
      countMeshes(allBadScene) >= 3
      && (countsOf(allBadScene)['barrier-posts'] || 0) > 100);
    // inf heading 的 post 跳过，其余合法 post 仍权威
    const infScene = new THREE.Scene();
    createBarrierView(infScene).build(null, { barriers: {
      posts: [
        { x: 0, y: 0, z: 0, heading: 0 },
        { x: 2, y: 0, z: 0, heading: Infinity },
        { x: 4, y: 0, z: 0, heading: 0 },
      ],
      spans: [],
    } });
    eq('Barrier inf heading 桩跳过（剩 2 桩）',
      countsOf(infScene)['barrier-posts'], 2);
    // 超大 len span 跳过，合法 span 仍权威；全超大则回退自动
    const bigScene = new THREE.Scene();
    createBarrierView(bigScene).build(null, { barriers: {
      posts: [],
      spans: [
        { x: 2, y: 0, z: 0, len: 4000, heading: 0 },
        { x: 6, y: 0, z: 0, len: 4, heading: 0 },
      ],
    } });
    ok('Barrier 超大 len span 跳过（1 梁）',
      countsOf(bigScene)['barrier-beams-upper'] === 1);
    const allBigScene = new THREE.Scene();
    createBarrierView(allBigScene).build(hwRn, { barriers: {
      posts: [], spans: [{ x: 0, y: 0, z: 0, len: 4000, heading: 0 }],
    } });
    ok('Barrier 全超大 len 回退 highway 自动护栏',
      (countsOf(allBigScene)['barrier-posts'] || 0) > 100);
    // 弯道法线归一化：R=100 圆弧高速，桩到圆心距离恒 100±7.5
    const arcNodes = [];
    for (let a = -30; a <= 30; a += 5) {
      const r = a * Math.PI / 180;
      arcNodes.push([100 * Math.cos(r), 100 * Math.sin(r), 0]);
    }
    const arcScene = new THREE.Scene();
    createBarrierView(arcScene).build({ edges: [{ id: 0, type: 'highway',
      name: 'highway', lanes: 4, lane_width: 3.5, nodes: arcNodes }] });
    let arcPosts = null;
    arcScene.traverse((o) => { if (o.name === 'barrier-posts') arcPosts = o; });
    let maxDev = 0;
    if (arcPosts) {
      const m = new THREE.Matrix4();
      for (let i = 0; i < arcPosts.count; i++) {
        arcPosts.getMatrixAt(i, m);
        const r = Math.hypot(m.elements[12], m.elements[14]);
        maxDev = Math.max(maxDev, Math.abs(Math.abs(r - 100) - 7.5));
      }
    }
    ok('Barrier 弯道桩侧向偏移恒定（法线归一化，最大偏差 '
      + maxDev.toFixed(3) + 'm）', !!arcPosts && arcPosts.count > 20 && maxDev < 0.06);
  }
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
  // 明确产标线的数据（同 vis_road_facility 夹具口径）：信号灯停止线+
  // 斑马线+沿路箭头，marks 必须 >0，旧版 >=0 恒真断言作废
  const rfRoad = { edges: [{ id: 0, type: 'urban', name: 'parking_exam_road',
    lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [500, 0, 0]] }] };
  const store = { roadNetwork: rfRoad,
    entities: [{ type: 'tl', id: 9, x: 250, y: 8.5, stop_x: 248, stop_y: -1.75 }],
    scenarioName: 't', roadHash: 'a' };
  rf.update(store, 16);
  ok('RoadFacility 生成标线 mesh（marks=' + rf.getStats().marks + '）',
    countMeshes(rfScene) > 0 && rf.getStats().marks > 20
    && rf.getStats().stopLines === 1);
  rf.update({ ...store, roadHash: 'b' }, 32);
  ok('RoadFacility 重建后标线仍在', countMeshes(rfScene) > 0 && rf.getStats().marks > 20);
  rf.clear();
  eq('RoadFacility clear 后场景空', countMeshes(rfScene), 0);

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
  {
    // R4 顶面体系：分缝/主梁/三排灯带/吊杆/双侧管线/支管齐全
    const byName = {};
    gScene.traverse((o) => {
      if (!o.name || !o.name.startsWith('garage-')) return;
      byName[o.name] = (byName[o.name] || 0) + (o.isInstancedMesh ? o.count : 1);
    });
    ok('Garage 顶板+分缝成体系（seams=' + (byName['garage-ceiling-seams'] || 0) + '）',
      byName['garage-ceiling-slab'] === 1 && byName['garage-ceiling-seams'] >= 25
      && byName['garage-ceiling-seam-longitudinal'] === 3);
    ok('Garage 主次梁成体系（beams=' + (byName['garage-ceiling-beams'] || 0) + '）',
      byName['garage-ceiling-beams'] >= 10
      && byName['garage-ceiling-secondary-beam'] === 3);
    ok('Garage 三排分段灯带+吊杆（diffusers=' + (byName['garage-led-diffusers'] || 0)
      + ' hangers=' + (byName['garage-led-hangers'] || 0) + '）',
      byName['garage-led-diffusers'] >= 100 && byName['garage-led-housing'] >= 100
      && byName['garage-led-hangers'] >= 30);
    ok('Garage 车位带成排可读（zone=' + (byName['garage-stall-zone'] || 0)
      + ' dividers=' + (byName['garage-stall-dividers'] || 0) + '）',
      byName['garage-stall-zone'] === 2
      && byName['garage-stall-dividers'] >= 80
      && byName['garage-stall-edge-line'] === 4);
    ok('Garage 双侧管线成体系（duct/tray/sprinkler 各 2，支管 '
      + (byName['garage-sprinkler-branches'] || 0) + '）',
      byName['garage-hvac-duct'] === 2 && byName['garage-cable-tray'] === 2
      && byName['garage-sprinkler-main'] === 2
      && byName['garage-sprinkler-branches'] >= 8
      && byName['garage-duct-flanges'] >= 40);
  }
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
  {
    // R5 停车道闸：无中央立柱（车道内零高柱）、实体牌面+识别屏边框在场
    const names = [];
    let centralPole = 0;
    eScene.traverse((o) => {
      if (o.name) names.push(o.name);
      if (o.isMesh && o.geometry && o.geometry.type === 'CylinderGeometry'
        && o.geometry.parameters.height > 2
        && Math.abs(o.position.z) < 1.5) centralPole++;
    });
    ok('ETC 无中央立柱（车道内高柱 ' + centralPole + '）', centralPole === 0);
    ok('ETC 实体牌面+岛侧立柱+识别屏边框在场',
      names.includes('etc-sign-panel') && names.includes('etc-island-sign-post')
      && names.includes('etc-screen-bezel'));
  }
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
  ok('Viaduct 单例材质 spy 目标在场（非空转）', !!singletonSpy);
  vv.build({ length: 200, laneCount: 4 }); // 重建
  ok('Viaduct 重建有 mesh', countMeshes(vScene) > 5);
  eq('Viaduct 单例材质不 dispose', singletonSpy(), 0);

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
    redHalos.filter((v) => v > 0.005).length === 1 && Math.max(...redHalos) === 0.01); // R12 halo 0.01 精确口径
  tl.update(tlEnt('green'));
  const greenHalos = halos();
  ok('信号灯绿相位 halo 换位亮（' + greenHalos.join(',') + '）',
    greenHalos.filter((v) => v > 0.005).length === 1 && Math.max(...greenHalos) === 0.01
    && greenHalos.indexOf(Math.max(...greenHalos)) !== redHalos.indexOf(Math.max(...redHalos)));
  {
    // R4 辉光只朝迎灯面：FrontSide + 半径收至灯箱宽内，背面不漏光
    const haloMeshes = [];
    tScene.traverse((o) => { if (o.name === 'signal-halo') haloMeshes.push(o); });
    ok('信号灯 halo mesh 在场（' + haloMeshes.length + '）', haloMeshes.length >= 3);
    ok('信号灯 halo FrontSide 不从背面漏',
      haloMeshes.every((o) => o.material.side === THREE.FrontSide));
    ok('信号灯 halo 半径 ≤0.24 不超灯箱',
      haloMeshes.every((o) => o.geometry.parameters.radius <= 0.24));
    const lensMeshes = [];
    tScene.traverse((o) => { if (o.name === 'signal-lens') lensMeshes.push(o); });
    ok('信号灯圆形透镜几何（' + lensMeshes.length + ' 枚）',
      lensMeshes.length >= 3
      && lensMeshes.every((o) => o.geometry.type === 'CircleGeometry'
        && o.geometry.parameters.radius <= 0.15));
  }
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
  const rfStore = {
    roadNetwork: { edges: [{ id: 0, type: 'urban', name: 'parking_exam_road',
      lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [500, 0, 0]] }] },
    entities: [{ type: 'tl', id: 9, x: 250, y: 8.5, stop_x: 248, stop_y: -1.75 }],
    scenarioName: 't', roadHash: 'a',
  };
  rf2.update(rfStore, 16);
  ok('RoadFacility 标线 mesh 在场（spy 非空转）',
    countMeshes(rfScene2) > 0 && rf2.getStats().marks > 20);
  let rfMatSpy = null;
  rfScene2.traverse((o) => {
    if (o.isMesh && o.material && !rfMatSpy) rfMatSpy = spy(o.material);
  });
  ok('RoadFacility 自有材质 spy 目标在场', !!rfMatSpy);
  rf2.clear();
  ok('RoadFacility clear 释放自有材质', rfMatSpy() >= 1);
  eq('RoadFacility clear 后场景空', countMeshes(rfScene2), 0);
  rf2.update({ ...rfStore, roadHash: 'b' }, 32);
  ok('RoadFacility clear 后重建标线恢复',
    countMeshes(rfScene2) > 0 && rf2.getStats().marks > 20);
}

// ── R6 必须改回归 ──
{
  const countsOf = (scene) => {
    const out = {};
    scene.traverse((o) => { if (o.isInstancedMesh) out[o.name] = o.count; });
    return out;
  };
  const hw = { edges: [{ id: 0, type: 'highway', name: 'highway', lanes: 4,
    lane_width: 3.5, nodes: [[0, 0, 0], [600, 0, 0]] }] };
  // 工程1：全空串权威数据回退自动护栏（旧 Number('')=0 原点假护栏）
  const emptyScene = new THREE.Scene();
  createBarrierView(emptyScene).build(hw, { barriers: {
    posts: [{ x: '', y: '', z: '', heading: '' }, { x: '', y: 0 }],
    spans: [{ x: '', y: '', len: '', heading: '' }],
  } });
  ok('R6 Barrier 全空串回退 highway 自动护栏',
    (countsOf(emptyScene)['barrier-posts'] || 0) > 100);
  // 数字串 spans 不抛错且不生成权威几何（回退自动）
  let threw = false;
  const strScene = new THREE.Scene();
  try {
    createBarrierView(strScene).build(hw, { barriers: {
      posts: [{ x: '10', y: '0', heading: '0' }],
      spans: [{ x: '12', y: '0', len: '4', heading: '0' }],
    } });
  } catch { threw = true; }
  ok('R6 Barrier 数字串 spans 不抛且回退自动', !threw
    && (countsOf(strScene)['barrier-posts'] || 0) > 100);
  // 布尔/数组/对象/超量级坐标一律拒绝
  const junkScene = new THREE.Scene();
  createBarrierView(junkScene).build(null, { barriers: {
    posts: [
      { x: true, y: 0 }, { x: [1], y: 0 }, { x: { v: 1 }, y: 0 },
      { x: 1e9, y: 0 }, { x: 0, y: -1e9 }, { x: 0, y: 0, z: 5000 },
      { x: 0, y: 0, heading: 100 },
    ],
    spans: [{ x: 0, y: 0, len: true }, { x: 0, y: 0, len: [4] }],
  } });
  eq('R6 Barrier 布尔/数组/对象/超量级全拒绝零几何', countMeshes(junkScene), 0);
  // 合法 number 仍权威（严格化不误伤）
  const okScene = new THREE.Scene();
  createBarrierView(okScene).build(null, { barriers: {
    posts: [{ x: 0, y: 0 }, { x: 2, y: 0, z: 0, heading: 0 }],
    spans: [],
  } });
  eq('R6 Barrier 合法 number 桩仍权威', countsOf(okScene)['barrier-posts'], 2);

  // 工程2：牌面 measureText 适配（CJK 按 1em/字、ASCII 0.55em 估宽）
  const measure = (line, fs) => [...line].reduce(
    (w, ch) => w + fs * (ch.charCodeAt(0) > 127 ? 1 : 0.55), 0);
  const lay1 = signTextLayout('ETC 停车场', 400, 169, 88, measure, 14, 10);
  ok('R6 牌面 ETC 停车场装进面宽（fs=' + lay1.fontSize + '）',
    measure('ETC 停车场', lay1.fontSize) <= 400 - 28 && lay1.fontSize < 88);
  const lay2 = signTextLayout('沪A·88888\nETC 通行', 512, 273, 142, measure, 14, 10);
  ok('R6 识别屏两行装进面宽面高（fs=' + lay2.fontSize + '）',
    lay2.lines.length === 2
    && lay2.lines.every((l) => measure(l, lay2.fontSize) <= 512 - 28)
    && lay2.lineHeight * 2 <= 273 - 20);

  // 体验4 ETC：立柱牌背/牌背筋/栏杆抵机/识别屏横版两行
  const eScene = new THREE.Scene();
  const etc = createETCGateView(eScene);
  etc.update({ entities: [{ type: 'etc_gate', id: 21, x: 100, y: 0, heading: 0, state: 'closed' }] });
  let post = null, panel = null, pivot = null, screen = null, backRibs = 0, backs = 0;
  eScene.traverse((o) => {
    if (o.name === 'etc-island-sign-post') post = o;
    if (o.name === 'etc-parking-sign') panel = o;
    if (o.name === 'etc-boom-pivot') pivot = o;
    if (o.name === 'etc-screen-face') screen = o;
    if (o.name === 'etc-sign-back-rib') backRibs++;
    if (o.name === 'etc-sign-back') backs++;
  });
  ok('R6 ETC 立柱移牌背（post.x=' + (post && post.position.x)
    + ' > panel.x=' + (panel && panel.position.x) + '）',
    !!post && !!panel && post.position.x > panel.position.x + 0.1);
  ok('R6 ETC 牌背边框面+加强筋在场（back=' + backs + ' rib=' + backRibs + '）',
    backs >= 1 && backRibs >= 2);
  ok('R6 ETC 栏杆端抵机箱（pivot.z=' + (pivot && pivot.position.z) + '）',
    !!pivot && pivot.position.z >= 1.8);
  ok('R6 ETC 识别屏横版两行',
    !!screen && screen.userData.signW > screen.userData.signH
    && screen.userData.signText.includes('\n'));
  etc.clear();

  // 体验4 信号灯背面结构 + 遮阳罩 + 光学半径
  const tScene = new THREE.Scene();
  const tl = createTrafficLightView(tScene);
  tl.update({ entities: [{ type: 'tl', id: 22, x: 50, y: 6, heading: 0, state: 'red' }] });
  const tNames = {};
  tScene.traverse((o) => { if (o.name) tNames[o.name] = (tNames[o.name] || 0) + 1; });
  ok('R6 信号灯背面筋/门/散热在场',
    tNames['signal-back-rib'] >= 3 && tNames['signal-back-door'] >= 1
    && tNames['signal-back-vent'] >= 4 && tNames['signal-back-hinge'] >= 2);
  ok('R6 信号灯遮阳罩顶/侧翼在场',
    tNames['signal-visor-top'] >= 3 && tNames['signal-visor-side'] >= 6);
  tl.clear();

  // 体验3 路口四角橄榄板消除：合成城市路不再生成 verge 色带
  const rScene = new THREE.Scene();
  createRoadView(rScene).build({ edges: [
    { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
    { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
    { id: 's', type: 'urban', name: 's', lanes: 4, lane_width: 3.5, nodes: [[0, -160, 0], [0, 0, 0]] },
    { id: 'n', type: 'urban', name: 'n', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [0, 160, 0]] },
  ] });
  let vergeMeshes = 0;
  rScene.traverse((o) => {
    if (o.isMesh && o.material && o.material.color
      && o.material.color.getHex && o.material.color.getHex() === SCENE.verge) vergeMeshes++;
  });
  eq('R6/R8 路口四角橄榄 verge 锁定色板消除', vergeMeshes, 0);
  let soilMeshes = 0;
  rScene.traverse((o) => {
    if (o.isMesh && o.material && o.material.color
      && o.material.color.getHex && o.material.color.getHex() === SCENE.vergeSoil) soilMeshes++;
  });
  ok('R8 verge 路肩土带在场（mesh=' + soilMeshes + '）', soilMeshes >= 1);

  // 体验4 车库交替明度车位垫
  const gScene = new THREE.Scene();
  const gv = createGarageView(gScene);
  gv.build({ edges: [{ id: 0, type: 'garage_hall', name: 'garage_hall',
    lanes: 2, lane_width: 3.5, nodes: [[0, -10.5, -4.5], [130, -10.5, -4.5]] }] }, {});
  const gCounts = countsOf(gScene);
  ok('R6 车库交替明度车位垫两批在场（pad=' + (gCounts['garage-stall-pad'] || 0)
    + ' alt=' + (gCounts['garage-stall-pad-alt'] || 0) + '）',
    (gCounts['garage-stall-pad'] || 0) > 10
    && (gCounts['garage-stall-pad-alt'] || 0) > 10);
  gv.clear();
}

// ── R7 必须改 ──
{
  // 工程 signTextLayout 闭环：长文本换行/截断省略/非有限回退/NaN 测量
  const m7 = (line, fs) => [...line].reduce(
    (w, ch) => w + fs * (ch.charCodeAt(0) > 127 ? 1 : 0.55), 0);
  const long = signTextLayout('这是一块非常非常长的中文指示牌文字需要换行或者截断处理啊啊啊',
    200, 80, 54, m7, 14, 10);
  ok('R7 signText 长文本换行装进面宽面高（fs=' + long.fontSize
    + ' lines=' + long.lines.length + '）',
    long.lines.length >= 2
    && long.lines.every((l) => m7(l, long.fontSize) <= 200 - 28)
    && long.lineHeight * long.lines.length <= 80 - 20);
  const trunc = signTextLayout('一二三四五六七八九十'.repeat(20), 180, 60, 48, m7, 14, 10);
  ok('R7 signText 超长截断省略号闭环',
    trunc.lines[trunc.lines.length - 1].endsWith('…')
    && trunc.lines.every((l) => m7(l, trunc.fontSize) <= 180 - 28)
    && trunc.lineHeight * trunc.lines.length <= 60 - 20);
  for (const [w, h, fs] of [[NaN, 100, 40], [200, Infinity, 40], [200, 100, NaN], ['x', null, undefined]]) {
    const lay = signTextLayout('abc长文本', w, h, fs, () => NaN);
    ok('R7 signText 非有限回退有限字号（' + lay.fontSize + '）',
      Number.isFinite(lay.fontSize) && lay.fontSize >= 6
      && lay.lines.every((l) => typeof l === 'string'));
  }
  const nanLay = signTextLayout('hello world hello world', 120, 60, 36, () => Infinity);
  ok('R7 signText NaN/Infinity 测量不产 NaN', Number.isFinite(nanLay.fontSize));

  // V-C2 四角铺装扇面+圆角路缘（真源：人行道净空截断露地面，非 verge）
  const cScene = new THREE.Scene();
  createConnectorView(cScene).build({ edges: [
    { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
    { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
    { id: 's', type: 'urban', name: 's', lanes: 4, lane_width: 3.5, nodes: [[0, -160, 0], [0, 0, 0]] },
    { id: 'n', type: 'urban', name: 'n', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [0, 160, 0]] },
  ] });
  let apron = null, cornerCurb = null, guide7 = null;
  cScene.traverse((o) => {
    if (o.name === 'junction-corner-apron') apron = o;
    if (o.name === 'junction-corner-curb') cornerCurb = o;
    if (o.name === 'turn-guide-dashes') guide7 = o;
  });
  ok('R7 路口四角铺装扇面在场', !!apron && apron.geometry.attributes.position.count >= 36);
  ok('R7 路口四角圆角路缘在场', !!cornerCurb && cornerCurb.geometry.attributes.position.count >= 36);
  { // R8 apron/guide 无条件（旧 if 条件跳过空转）
    const pos = apron ? apron.geometry.attributes.position : { count: 0, getX: () => 0, getZ: () => 0 };
    let quadrants = new Set();
    for (let i = 0; i < pos.count; i++) {
      const x = pos.getX(i), z = pos.getZ(i);
      if (Math.abs(x) > 7 && Math.abs(z) > 7) quadrants.add(Math.sign(x) + ',' + Math.sign(z));
    }
    eq('R7/R8 扇面覆盖四象限角部', quadrants.size, 4);
    const m = new THREE.Matrix4(), v = new THREE.Vector3();
    let minCore = Infinity;
    for (let i = 0; i < (guide7 ? guide7.count : 0); i++) {
      guide7.getMatrixAt(i, m); v.setFromMatrixPosition(m);
      minCore = Math.min(minCore, Math.hypot(v.x, v.z));
    }
    ok('R7/R8 导流弧中央断开不织网（最近 dash 距中心 ' + minCore.toFixed(1) + 'm）',
      !!guide7 && guide7.count >= 4 && minCore >= 4.8);
  }
  // 沥青蓝灰非近黑
  const asp = SCENE.asphalt;
  ok('R7 沥青蓝灰提亮（0x' + asp.toString(16) + '）',
    ((asp >> 16) & 255) >= 0x60 && (asp & 255) > ((asp >> 16) & 255));

  // V-C5 楼基础台座并入 roofs 批（实例数 > 楼体数）+ 裙楼
  const bScene = new THREE.Scene();
  createBuildingView(bScene).build(roadNetwork, { perfTier: 'high' });
  let bodiesN = 0, roofsN = 0;
  bScene.traverse((o) => {
    if (!o.isInstancedMesh) return;
    if (o.name.startsWith('building-bodies-')) bodiesN += o.count;
    if (o.name.startsWith('building-roofs-')) roofsN += o.count;
  });
  ok('R7 楼基础/铺装实例在场（roofs ' + roofsN + ' > bodies ' + bodiesN + '）',
    bodiesN > 0 && roofsN >= bodiesN * 2);

  // V-C6 ETC 相机支架/立柱贴牌背；TL 背面面板/倒计时真实或不显
  const e7 = new THREE.Scene();
  const etc7 = createETCGateView(e7);
  etc7.update({ entities: [{ type: 'etc_gate', id: 31, x: 100, y: 0, heading: 0, state: 'closed' }] });
  const eNames = {};
  let post7 = null, panel7 = null;
  e7.traverse((o) => {
    if (o.name) eNames[o.name] = (eNames[o.name] || 0) + 1;
    if (o.name === 'etc-island-sign-post') post7 = o;
    if (o.name === 'etc-parking-sign') panel7 = o;
  });
  ok('R7 ETC 相机盒支架在场', (eNames['etc-cam-bracket'] || 0) >= 2);
  ok('R8 ETC 左柱真移牌背（柱在牌背之后且 z 出牌面投影）',
    !!post7 && !!panel7 && post7.position.x > panel7.position.x
    && Math.abs(post7.position.z - panel7.position.z) > 0.80);
  etc7.clear();

  const t7 = new THREE.Scene();
  const tl7 = createTrafficLightView(t7);
  tl7.update({ entities: [{ type: 'tl', id: 32, x: 50, y: 6, heading: 0, state: 'green', remain_s: 0 }] });
  const tNames7 = {};
  let cd7 = null;
  t7.traverse((o) => {
    if (o.name) tNames7[o.name] = (tNames7[o.name] || 0) + 1;
    if (o.name === 'signal-countdown') cd7 = o;
  });
  ok('R7 TL 背面面板/检修门框在场',
    (tNames7['signal-back-panel'] || 0) >= 1 && (tNames7['signal-back-door-frame'] || 0) >= 1);
  // R8 cd 无条件：countdown mesh 必须在场（旧 if(cd7) 条件跳过空转）
  ok('R8 TL 倒计时 mesh 在场', !!cd7);
  eq('R7/R8 TL 倒计时 remain=0 不显 00', cd7 && cd7.visible, false);
  tl7.update({ entities: [{ type: 'tl', id: 32, x: 50, y: 6, heading: 0, state: 'green', remain_s: 12 }] });
  eq('R7/R8 TL 倒计时 remain>0 显示', cd7 && cd7.visible, true);
  tl7.clear();

  // 车库车位垫环氧细节 shader 在场
  const g7 = new THREE.Scene();
  const gv7 = createGarageView(g7);
  gv7.build({ edges: [{ id: 0, type: 'garage_hall', name: 'garage_hall',
    lanes: 2, lane_width: 3.5, nodes: [[0, -10.5, -4.5], [130, -10.5, -4.5]] }] }, {});
  let padDetail = false;
  g7.traverse((o) => {
    if (o.name === 'garage-stall-pad' && o.material
      && o.material.customProgramCacheKey
      && o.material.customProgramCacheKey() === 'city-detail') padDetail = true;
  });
  ok('R7 车库车位垫环氧细节在场', padDetail);
  gv7.clear();
}

// ── R8 必须改 ──
{
  const cross = (typeW, typeE, typeS, typeN, extra = {}) => ({ edges: [
    { id: 'w', type: typeW, name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
    { id: 'e', type: typeE, name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
    { id: 's', type: typeS, name: 's', lanes: 4, lane_width: 3.5, nodes: [[0, -160, 0], [0, 0, 0]] },
    { id: 'n', type: typeN, name: 'n', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [0, 160, 0]] },
  ], ...extra });
  const apronOf = (rn) => {
    const sc = new THREE.Scene();
    createConnectorView(sc).build(rn);
    let apron = null, guide = null;
    sc.traverse((o) => {
      if (o.name === 'junction-corner-apron') apron = o;
      if (o.name === 'turn-guide-dashes') guide = o;
    });
    return { apron, guide };
  };
  // 扇面变体门控：urban 全臂有扇面；garage/motorway 臂参与角部零扇面
  const urbanApron = apronOf(cross('urban', 'urban', 'urban', 'urban')).apron;
  ok('R8 urban 十字扇面在场', !!urbanApron && urbanApron.geometry.attributes.position.count >= 36);
  eq('R8 garage 臂十字零扇面', apronOf(cross('garage_hall', 'garage_hall', 'garage_hall', 'garage_hall')).apron, null);
  eq('R8 motorway 臂十字零扇面', apronOf(cross('motorway', 'motorway', 'motorway', 'motorway')).apron, null);
  eq('R8 highway 臂十字零扇面', apronOf(cross('highway', 'highway', 'urban', 'urban')).apron, null);
  // OSM urban：有 lane_data 的 primary/residential 生成；无 lane_data 不生成
  const osmLane = { lane_data: { w: [{}], e: [{}], s: [{}], n: [{}] } };
  ok('R8 OSM urban（lane_data）扇面在场',
    !!apronOf(cross('primary', 'primary', 'residential', 'residential', osmLane)).apron);
  eq('R8 OSM 等级无 lane_data 零扇面',
    apronOf(cross('primary', 'primary', 'residential', 'residential')).apron, null);
  eq('R8 motorway_link 零扇面',
    apronOf(cross('motorway_link', 'motorway_link', 'primary', 'primary', osmLane)).apron, null);

  // 连通性校验消孤岛 + 内侧小楔清零：点采样扇面三角覆盖
  {
    const pos = urbanApron.geometry.attributes.position;
    const tris = [];
    for (let i = 0; i + 2 < pos.count; i += 3) {
      tris.push([0, 1, 2].map((k) => [pos.getX(i + k), pos.getZ(i + k)]));
    }
    const inTri = (px, pz, [a, b, c]) => {
      const d = (b[1] - c[1]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[1] - c[1]);
      if (Math.abs(d) < 1e-9) return false;
      const l1 = ((b[1] - c[1]) * (px - c[0]) + (c[0] - b[0]) * (pz - c[1])) / d;
      const l2 = ((c[1] - a[1]) * (px - c[0]) + (a[0] - c[0]) * (pz - c[1])) / d;
      return l1 >= -1e-6 && l2 >= -1e-6 && l1 + l2 <= 1 + 1e-6;
    };
    const covered = (px, pz) => tris.some((tri) => inTri(px, pz, tri));
    // hw=7：内侧楔区（7.05..7.4 带）四象限全覆盖=绿楔清零
    let wedgeCovered = 0;
    for (const sx of [-1, 1]) for (const sz of [-1, 1]) {
      if (covered(sx * 7.15, sz * 9.5) && covered(sx * 9.5, sz * 7.15)
        && covered(sx * 7.15, sz * 7.15)) wedgeCovered++;
    }
    eq('R8 四角内侧小楔区扇面全覆盖', wedgeCovered, 4);
    // 连通：两臂 sidewalk 带（横向 hw+2）与 verge 带（hw+4）近角点被扇面覆盖，
    // 与人行道截断端重叠相接（非孤岛）
    let linked = 0;
    for (const sx of [-1, 1]) for (const sz of [-1, 1]) {
      if (covered(sx * 10.5, sz * 9.0) && covered(sx * 9.0, sz * 10.5)
        && covered(sx * 11.2, sz * 10.8)) linked++;
    }
    eq('R8 扇面与两臂人行道/verge 连通（四象限）', linked, 4);
  }

  // 锐角角部：30° 汇流扇面有界不扎刺（顶点距中心 ≤16m）
  {
    const sc = new THREE.Scene();
    const a30 = Math.PI / 6;
    createConnectorView(sc).build({ edges: [
      { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
      { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
      { id: 'd', type: 'urban', name: 'd', lanes: 2, lane_width: 3.5,
        nodes: [[0, 0, 0], [160 * Math.cos(a30), 160 * Math.sin(a30), 0]] },
    ] });
    let apron = null;
    sc.traverse((o) => { if (o.name === 'junction-corner-apron') apron = o; });
    let maxR = 0;
    if (apron) {
      const pos = apron.geometry.attributes.position;
      for (let i = 0; i < pos.count; i++) {
        maxR = Math.max(maxR, Math.hypot(pos.getX(i), pos.getZ(i)));
      }
    }
    ok('R8 锐角扇面有界（maxR=' + maxR.toFixed(1) + 'm ≤17）', !!apron && maxR <= 17);
  }

  // 待转框完整闭合：guide 中存在整段侧边（len≥3.5）与前后横线
  {
    const { guide } = apronOf(cross('urban', 'urban', 'urban', 'urban'));
    const lens = [];
    const m = new THREE.Matrix4();
    for (let i = 0; i < (guide ? guide.count : 0); i++) {
      guide.getMatrixAt(i, m);
      lens.push(Math.hypot(m.elements[0], m.elements[2]));
    }
    ok('R8 待转框侧边整段闭合（长边 ' + lens.filter((l) => l >= 3.5).length + ' 条）',
      !!guide && lens.filter((l) => l >= 3.5).length >= 8);
  }

  // V-C5 台座三级收边实例 + 树池土色 + 树冠 7 簇 draw 不增
  {
    const bScene = new THREE.Scene();
    createBuildingView(bScene).build(roadNetwork, { perfTier: 'high' });
    let bodiesN = 0, roofsN = 0, grassPlate = null;
    bScene.traverse((o) => {
      if (!o.isInstancedMesh) return;
      if (o.name.startsWith('building-bodies-')) bodiesN += o.count;
      if (o.name.startsWith('building-roofs-')) roofsN += o.count;
      if (o.name === 'building-grass-plate') grassPlate = o;
    });
    ok('R15 台座两级+草板独立批（roofs ' + roofsN + ' ≥ bodies×2=' + bodiesN * 2
      + '，草板实例 ' + (grassPlate ? grassPlate.count : 0) + '）',
      bodiesN > 0 && roofsN >= bodiesN * 2
      && !!grassPlate && grassPlate.count >= bodiesN
      && grassPlate.material.transparent && !grassPlate.material.depthWrite);
  }
  {
    const tScene = new THREE.Scene();
    const tv = createTreeView(tScene);
    tv.build(roadNetwork);
    let pitMat = null, drawN = 0;
    tScene.traverse((o) => {
      if (o.isInstancedMesh) drawN++;
      if (o.name === 'tree-pit') pitMat = o.material;
    });
    ok('R8 树池土色非黑盘（0x' + (pitMat ? pitMat.color.getHex().toString(16) : '?') + '）',
      !!pitMat && ((pitMat.color.getHex() >> 16) & 255) >= 0x80);
    ok('R15 树冠 9 簇 draw≤8（实测 ' + drawN + '，簇/棵=' + tv.getStats().clustersPerTree + '）',
      drawN <= CITY_PERF_BUDGET.treeDrawCalls && tv.getStats().clustersPerTree === 9);
    tv.clear();
  }

  // V-C6 ETC 安全岛承托 + 相机支架；TL 遮阳罩深度；车库哑光
  {
    const eScene = new THREE.Scene();
    const etc = createETCGateView(eScene);
    etc.update({ entities: [{ type: 'etc_gate', id: 41, x: 100, y: 0, heading: 0, state: 'closed' }] });
    const names = {};
    eScene.traverse((o) => { if (o.name) names[o.name] = (names[o.name] || 0) + 1; });
    ok('R8 ETC 安全岛+设备承托垫在场',
      names['etc-safety-island'] === 1 && names['etc-device-plinth'] === 3);
    ok('R8 ETC 相机支架成体系（bracket=' + (names['etc-cam-bracket'] || 0) + '）',
      (names['etc-cam-bracket'] || 0) >= 4 && names['etc-cam-housing'] === 1);
    etc.clear();
  }
  {
    const tScene = new THREE.Scene();
    const tl = createTrafficLightView(tScene);
    tl.update({ entities: [{ type: 'tl', id: 42, x: 50, y: 6, heading: 0, state: 'green', remain_s: 9 }] });
    let visorDepth = 0, cd = null;
    tScene.traverse((o) => {
      if (o.name === 'signal-visor-top' && o.geometry && o.geometry.parameters) {
        visorDepth = Math.max(visorDepth, o.geometry.parameters.width || 0);
      }
      if (o.name === 'signal-countdown') cd = o;
    });
    ok('R8 TL 遮阳罩深度 ≥0.22m（实测 ' + visorDepth.toFixed(2) + '）', visorDepth >= 0.22);
    ok('R8 TL 倒计时 remain>0 机位 mesh 可见', !!cd && cd.visible === true);
    tl.clear();
  }
  {
    const gScene = new THREE.Scene();
    const gv = createGarageView(gScene);
    gv.build({ edges: [{ id: 0, type: 'garage_hall', name: 'garage_hall',
      lanes: 2, lane_width: 3.5, nodes: [[0, -10.5, -4.5], [130, -10.5, -4.5]] }] }, {});
    let padRough = 0;
    gScene.traverse((o) => {
      if (o.name === 'garage-stall-pad' && o.material) padRough = o.material.roughness;
    });
    ok('R8 车库车位垫哑光压镜面（roughness=' + padRough + ' ≥0.55）', padRough >= 0.55);
    gv.clear();
  }
}


// ── R9 必须改 ──
{
  // 工程 V-C2 锐角扇面真实面积覆盖 + 0.7 边界连续 + 0.35–0.39 口径
  const acuteScene = (ang) => {
    const sc = new THREE.Scene();
    createConnectorView(sc).build({ edges: [
      { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
      { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
      { id: 'd', type: 'urban', name: 'd', lanes: 2, lane_width: 3.5,
        nodes: [[0, 0, 0], [160 * Math.cos(ang), 160 * Math.sin(ang), 0]] },
    ] });
    let apron = null;
    sc.traverse((o) => { if (o.name === 'junction-corner-apron') apron = o; });
    if (!apron) return null;
    const pos = apron.geometry.attributes.position;
    const tris = [];
    let maxR = 0, area = 0;
    for (let i = 0; i + 2 < pos.count; i += 3) {
      const tri = [0, 1, 2].map((k) => [pos.getX(i + k), pos.getZ(i + k)]);
      tris.push(tri);
      area += Math.abs((tri[1][0] - tri[0][0]) * (tri[2][1] - tri[0][1])
        - (tri[2][0] - tri[0][0]) * (tri[1][1] - tri[0][1])) / 2;
      for (const [x, z] of tri) maxR = Math.max(maxR, Math.hypot(x, z));
    }
    const inTri = (px, pz, [a, b, c]) => {
      const d = (b[1] - c[1]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[1] - c[1]);
      if (Math.abs(d) < 1e-9) return false;
      const l1 = ((b[1] - c[1]) * (px - c[0]) + (c[0] - b[0]) * (pz - c[1])) / d;
      const l2 = ((c[1] - a[1]) * (px - c[0]) + (a[0] - c[0]) * (pz - c[1])) / d;
      return l1 >= -1e-6 && l2 >= -1e-6 && l1 + l2 <= 1 + 1e-6;
    };
    // 楔区采样：扇区内（东臂与斜臂之间）网格点被扇面覆盖的面积估计
    let coveredCells = 0;
    const step = 0.5;
    for (let x = 0; x <= 18; x += step) {
      for (let z = -14; z <= 0; z += step) {
        const a = Math.atan2(-z, x); // THREE z=-y，斜臂扇区在 z≤0 侧
        if (a < 0 || a > ang) continue;
        if (tris.some((tri) => inTri(x, z, tri))) coveredCells++;
      }
    }
    return { maxR, area, wedgeArea: coveredCells * step * step };
  };
  for (const ang of [0.35, 0.37, 0.39, 0.5]) {
    const r = acuteScene(ang);
    ok('R9 锐角扇面真实覆盖（ang=' + ang + ' 楔区采样 ' + (r ? r.wedgeArea.toFixed(1) : '无')
      + 'm² ≥5，maxR=' + (r ? r.maxR.toFixed(1) : '-') + '）',
      !!r && r.wedgeArea >= 5 && r.maxR <= 17.2);
  }
  {
    const lo = acuteScene(0.69), hi = acuteScene(0.71);
    ok('R9 0.7 边界连续钳制（0.69 maxR/面积 ' + lo.maxR.toFixed(1) + '/' + lo.area.toFixed(1)
      + '，0.71 ' + hi.maxR.toFixed(1) + '/' + hi.area.toFixed(1) + '）',
      Math.abs(lo.maxR - hi.maxR) <= 0.6 && Math.abs(lo.area - hi.area) / hi.area <= 0.25);
  }
  eq('R9 <0.35rad 汇流喉道零扇面（口径明示）', acuteScene(0.34), null);

  // 工程 ETC plinth 全落岛内包含断言
  {
    const eScene = new THREE.Scene();
    const etc = createETCGateView(eScene);
    etc.update({ entities: [{ type: 'etc_gate', id: 51, x: 100, y: 0, heading: 0, state: 'closed' }] });
    let island = null; const plinths = [];
    eScene.traverse((o) => {
      if (o.name === 'etc-safety-island') island = o;
      if (o.name === 'etc-device-plinth') plinths.push(o);
    });
    const ip = island.geometry.parameters;
    const ix0 = island.position.x - ip.width / 2, ix1 = island.position.x + ip.width / 2;
    const iz0 = island.position.z - ip.depth / 2, iz1 = island.position.z + ip.depth / 2;
    const allIn = plinths.length === 3 && plinths.every((pl) => {
      const pp = pl.geometry.parameters;
      return pl.position.x - pp.width / 2 >= ix0 - 1e-9
        && pl.position.x + pp.width / 2 <= ix1 + 1e-9
        && pl.position.z - pp.depth / 2 >= iz0 - 1e-9
        && pl.position.z + pp.depth / 2 <= iz1 + 1e-9;
    });
    ok('R9 ETC 承托垫全落岛内（' + plinths.length + ' 垫，岛 x[' + ix0 + ',' + ix1
      + '] z[' + iz0.toFixed(2) + ',' + iz1.toFixed(2) + ']）', allIn);
    etc.clear();
  }

  // 工程 树 draw 全 mesh 计数对账（stats 与场景 traverse 全 mesh 一致）
  {
    const tScene = new THREE.Scene();
    const tv = createTreeView(tScene);
    tv.build(roadNetwork);
    let meshN = 0; const names = [];
    tScene.traverse((o) => { if (o.isMesh) { meshN++; names.push(o.name); } });
    ok('R9 树 draw 全 mesh 计数（traverse ' + meshN + ' = stats ' + tv.getStats().drawCalls
      + ' ≤' + CITY_PERF_BUDGET.treeDrawCalls + '，全命名 ' + names.every((n) => n.startsWith('tree-')) + '）',
      meshN === tv.getStats().drawCalls && meshN <= CITY_PERF_BUDGET.treeDrawCalls
      && names.every((n) => n.startsWith('tree-')));
    tv.clear();
  }
}



// ── R10 必须改 ──
{
  // 记账：锐角路缘零口径——<0.35rad 扇面与圆角路缘双零（同门控）
  const acuteBoth = (ang) => {
    const sc = new THREE.Scene();
    createConnectorView(sc).build({ edges: [
      { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
      { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
      { id: 'd', type: 'urban', name: 'd', lanes: 2, lane_width: 3.5,
        nodes: [[0, 0, 0], [160 * Math.cos(ang), 160 * Math.sin(ang), 0]] },
    ] });
    let apron = null, curb = null;
    sc.traverse((o) => {
      if (o.name === 'junction-corner-apron') apron = o;
      if (o.name === 'junction-corner-curb') curb = o;
    });
    return { apron, curb };
  };
  const zero34 = acuteBoth(0.34);
  // 注：0.34 场景另有 w/e 共线对（ang≈π>2.4 同零）与 d/w 钝角对，
  // 全部角部对均在零口径内，故双零为全场断言
  ok('R10 锐角零口径：0.34rad 扇面+路缘双零',
    zero34.apron === null && zero34.curb === null);
  const has50 = acuteBoth(0.5);
  ok('R10 锐角 0.5rad 扇面+圆弧路缘同在场',
    !!has50.apron && !!has50.curb
    && has50.curb.geometry.attributes.position.count >= 27);

  // 记账：etc_plaza 亭体/底座垫全落岛内包含断言
  {
    const eScene = new THREE.Scene();
    const etc = createETCGateView(eScene);
    etc.update({ entities: [{ type: 'etc_gate', id: 61, x: 100, y: 0,
      heading: 0, state: 'closed', gate_style: 'etc_plaza' }] });
    const islands = [], booths = [], plinths = [];
    eScene.traverse((o) => {
      if (o.name === 'etc-plaza-island') islands.push(o);
      if (o.name === 'etc-plaza-booth') booths.push(o);
      if (o.name === 'etc-plaza-booth-plinth') plinths.push(o);
    });
    const contained = (inner, outer) => {
      const ip = inner.geometry.parameters, op = outer.geometry.parameters;
      return Math.abs(inner.position.x - outer.position.x) + ip.width / 2 <= op.width / 2 + 1e-9
        && Math.abs(inner.position.z - outer.position.z) + ip.depth / 2 <= op.depth / 2 + 1e-9;
    };
    ok('R10 etc_plaza 亭体+底座垫全落岛内（岛/亭/垫 '
      + islands.length + '/' + booths.length + '/' + plinths.length + '）',
      islands.length === 4 && booths.length === 4 && plinths.length === 4
      && booths.every((b, i) => contained(b, islands[i]) && contained(plinths[i], islands[i])));
    etc.clear();
  }

  // V-C5 60 牌背圆形收进牌径 + 树池方形土坑
  {
    const wScene = new THREE.Scene();
    const wp = createWorldPropsView(wScene);
    wp.build({ edges: [] }, { signs: [
      { kind: 'speed_limit', speed_kph: 60, x: 10, y: 20, heading: 0 },
    ], furniture: [], props: [] });
    let back = null;
    wScene.traverse((o) => { if (o.name === 'world-sign-back') back = o; });
    const bp = back && back.geometry.parameters;
    ok('R10 限速牌背圆形收进牌径（r=' + (bp ? bp.radiusTop : '?') + ' ≤0.42）',
      !!bp && bp.radiusTop <= 0.42 && bp.radialSegments >= 16);
    wp.clear();
  }
  {
    const tScene = new THREE.Scene();
    const tv = createTreeView(tScene);
    tv.build(roadNetwork);
    let pit = null;
    tScene.traverse((o) => { if (o.name === 'tree-pit') pit = o; });
    const pp = pit && pit.geometry.parameters;
    ok('R11 树池零厚度平面土面（' + (pp ? pp.width + '×' + pp.height : '?') + '，无板边）',
      !!pp && pp.width >= 1.1 && pp.height >= 1.1 && pp.depth === undefined);
    tv.clear();
  }

  // V-C6 TL 遮阳上檐/侧翼 + 绿芯 token；车库顶灯/红管哑光
  ok('R12 TL 深信号绿 token（0x' + SCENE.tlGreen.toString(16) + '）',
    SCENE.tlGreen === 0x067a16);
  {
    const tScene = new THREE.Scene();
    const tl = createTrafficLightView(tScene);
    tl.update({ entities: [{ type: 'tl', id: 62, x: 50, y: 6, heading: 0, state: 'green', remain_s: 9 }] });
    let topD = 0, sideH = 0, sides = 0;
    tScene.traverse((o) => {
      if (o.name === 'signal-visor-top' && o.geometry.parameters) {
        topD = Math.max(topD, o.geometry.parameters.width || 0);
      }
      if (o.name === 'signal-visor-side' && o.geometry.parameters) {
        sides++; sideH = Math.max(sideH, o.geometry.parameters.height || 0);
      }
    });
    ok('R10 TL 遮阳上檐深 ' + topD.toFixed(2) + '≥0.28 + 侧翼高 '
      + sideH.toFixed(2) + '≥0.38（' + sides + ' 翼）',
      topD >= 0.28 && sideH >= 0.38 && sides >= 6);
    tl.clear();
  }
  {
    const gScene = new THREE.Scene();
    const gv = createGarageView(gScene);
    gv.build({ edges: [{ id: 0, type: 'garage_hall', name: 'garage_hall',
      lanes: 2, lane_width: 3.5, nodes: [[0, -10.5, -4.5], [130, -10.5, -4.5]] }] }, {});
    let padRough = 0, pipeRough = 1, ledEmissive = 1;
    gScene.traverse((o) => {
      if (o.name === 'garage-stall-pad' && o.material) padRough = o.material.roughness;
      if (o.name === 'garage-sprinkler-main' && o.material) pipeRough = o.material.roughness;
      if (o.name === 'garage-led-diffusers' && o.material) ledEmissive = o.material.emissiveIntensity;
    });
    ok('R10 车库镜面消：垫粗糙 ' + padRough + '≥0.7 / 红管 ' + pipeRough
      + '≥0.6 / 顶灯 emissive ' + ledEmissive + '≤0.55',
      padRough >= 0.7 && pipeRough >= 0.6 && ledEmissive <= 0.55);
    gv.clear();
  }
}


// ── R11 必须改 ──
{
  // V-C2 四角 fillet 消月牙 + 路缘贴弧 + 斑马非纯白
  const sc = new THREE.Scene();
  createConnectorView(sc).build({ edges: [
    { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
    { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
    { id: 's', type: 'urban', name: 's', lanes: 4, lane_width: 3.5, nodes: [[0, -160, 0], [0, 0, 0]] },
    { id: 'n', type: 'urban', name: 'n', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [0, 160, 0]] },
  ] });
  let fillet = null, curb = null, cross = null;
  sc.traverse((o) => {
    if (o.name === 'junction-corner-fillet') fillet = o;
    if (o.name === 'junction-corner-curb') curb = o;
    if (o.name === 'crosswalk-stripes') cross = o;
  });
  const inTri = (px, pz, a, b, c) => {
    const d = (b[1] - c[1]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[1] - c[1]);
    if (Math.abs(d) < 1e-9) return false;
    const l1 = ((b[1] - c[1]) * (px - c[0]) + (c[0] - b[0]) * (pz - c[1])) / d;
    const l2 = ((c[1] - a[1]) * (px - c[0]) + (a[0] - c[0]) * (pz - c[1])) / d;
    return l1 >= -1e-6 && l2 >= -1e-6 && l1 + l2 <= 1 + 1e-6;
  };
  const trisOf = (mesh) => {
    const pos = mesh.geometry.attributes.position; const tris = [];
    for (let i = 0; i + 2 < pos.count; i += 3) {
      tris.push([0, 1, 2].map((k) => [pos.getX(i + k), pos.getZ(i + k)]));
    }
    return tris;
  };
  // 月牙区采样点（方角 7.62 与弧之间对角点）四象限全被沥青 fillet 覆盖
  const fTris = fillet ? trisOf(fillet) : [];
  let moonCovered = 0;
  for (const sx of [-1, 1]) for (const sz of [-1, 1]) {
    if (fTris.some((t) => inTri(sx * 8.2, sz * 8.2, t[0], t[1], t[2]))) moonCovered++;
  }
  eq('R11 四角月牙区沥青 fillet 全覆盖（四象限）', moonCovered, 4);
  // 路缘贴弧：NE 象限路缘顶点距弧心 (11.82,11.82) 在 R..R+0.35 带内有弧段顶点
  let arcVerts = 0;
  if (curb) {
    const pos = curb.geometry.attributes.position;
    for (let i = 0; i < pos.count; i++) {
      const x = pos.getX(i), z = pos.getZ(i);
      if (x > 7 && z > 7) {
        const d = Math.hypot(x - 11.82, z - 11.82);
        if (d >= 4.15 && d <= 4.60) arcVerts++;
      }
    }
  }
  ok('R11 圆弧路缘贴路面边缘（弧带顶点 ' + arcVerts + ' ≥12）', arcVerts >= 12);
  // 斑马非纯白：材质明度压 + 逐条 instanceColor 差
  let tintSpread = 0;
  if (cross && cross.instanceColor) {
    let mn = 1, mx = 0;
    for (let i = 0; i < cross.count; i++) {
      mn = Math.min(mn, cross.instanceColor.getX(i));
      mx = Math.max(mx, cross.instanceColor.getX(i));
    }
    tintSpread = mx - mn;
  }
  let crossTone = 1;
  if (cross && cross.material.onBeforeCompile) {
    const fake = { vertexShader: '#include <begin_vertex>',
      fragmentShader: '#include <map_fragment>', uniforms: {} };
    cross.material.onBeforeCompile(fake);
    crossTone = fake.uniforms.cityDetailTone ? fake.uniforms.cityDetailTone.value : 1;
  }
  ok('R11 斑马前景非纯白（tone=' + crossTone + ' ≤0.75，token 色值不变，逐条明度差 '
    + tintSpread.toFixed(2) + '）',
    !!cross && crossTone <= 0.75 && cross.material.color.getHex() === SCENE.crosswalk
    && tintSpread >= 0.08);

  // V-C5 裙楼大 tile 门距 + 台座梯度 + 树冠无平切底
  ok('R11 裙楼沿街 30m 至多一门（tile ' + STOREFRONT_TILE_M + 'm，'
    + STOREFRONT_BAYS + ' 开间仅 col=' + STOREFRONT_DOOR_BAY + ' 一门）',
    STOREFRONT_TILE_M >= 30 && STOREFRONT_DOOR_BAY >= 0
    && STOREFRONT_DOOR_BAY < STOREFRONT_BAYS);
  {
    const tiers = BUILDING_BASE_TIERS;
    const lum = tiers.map((t) => t.rgb[0] * 0.299 + t.rgb[1] * 0.587 + t.rgb[2] * 0.114);
    ok('R11 台座梯度可分（外扩 ' + tiers.map((t) => t.expand).join('/')
      + '，顶高 ' + tiers.map((t) => t.topY).join('/')
      + '，明度 ' + lum.map((v) => v.toFixed(2)).join('/') + '）',
      tiers[2].expand - tiers[0].expand >= 3.2 // R14 外层羽化收外扩 5.2→4.6，梯度差仍可分
      && tiers[0].topY - tiers[2].topY >= 0.4
      && lum[0] - lum[1] >= 0.6 && lum[1] - lum[2] >= 0.25);
  }
  {
    // 冠底高低错落：多株底簇底缘 (dy-r*sy) 极差 + tilt 非零
    let mn = Infinity, mx = -Infinity, tiltOk = true;
    for (const v of [0, 0.25, 0.5, 0.75, 1]) {
      for (const cl of canopyClusters(v, 7)) {
        const bottom = cl.dy - cl.r * cl.sy;
        mn = Math.min(mn, bottom); mx = Math.max(mx, bottom);
        if (!(Math.abs(cl.tiltX) > 0.01 || Math.abs(cl.tiltZ) > 0.01)) tiltOk = false;
      }
    }
    ok('R11 树冠无平切底（簇底极差 ' + (mx - mn).toFixed(2) + 'm，tilt 全非零）',
      mx - mn >= 0.9 && tiltOk);
  }

  // V-C6 TL 上檐投影 + ETC 岛余量 + 车库饱和
  {
    const tScene = new THREE.Scene();
    const tl = createTrafficLightView(tScene);
    tl.update({ entities: [{ type: 'tl', id: 71, x: 50, y: 6, heading: 0, state: 'green', remain_s: 9 }] });
    let topD = 0, topW = 0, lipH = 0, lipW = 0;
    tScene.traverse((o) => {
      if (o.name === 'signal-visor-top' && o.geometry.parameters) {
        topD = Math.max(topD, o.geometry.parameters.width || 0);
        topW = Math.max(topW, o.geometry.parameters.depth || 0);
      }
      if (o.name === 'signal-visor-lip' && o.geometry.parameters) {
        lipH = Math.max(lipH, o.geometry.parameters.height || 0);
        lipW = Math.max(lipW, o.geometry.parameters.depth || 0);
      }
    });
    ok('R12 TL 深色薄檐（深 ' + topD.toFixed(2) + '≥0.40 宽 '
      + topW.toFixed(2) + '≤0.50 唇高 ' + lipH.toFixed(2) + '≤0.08 唇宽 ' + lipW.toFixed(2) + '）',
      topD >= 0.40 && topW <= 0.50 && topW >= 0.46 && lipH <= 0.08 && lipW <= 0.50);
    tl.clear();
  }
  {
    // ETC 停车岛：承托垫四周余量 ≥0.25
    const eScene = new THREE.Scene();
    const etc = createETCGateView(eScene);
    etc.update({ entities: [{ type: 'etc_gate', id: 72, x: 100, y: 0, heading: 0, state: 'closed' }] });
    let island = null; const plinths = [];
    eScene.traverse((o) => {
      if (o.name === 'etc-safety-island') island = o;
      if (o.name === 'etc-device-plinth') plinths.push(o);
    });
    const ip = island.geometry.parameters;
    let minMargin = Infinity;
    for (const pl of plinths) {
      const pp = pl.geometry.parameters;
      minMargin = Math.min(minMargin,
        (pl.position.x - pp.width / 2) - (island.position.x - ip.width / 2),
        (island.position.x + ip.width / 2) - (pl.position.x + pp.width / 2),
        (pl.position.z - pp.depth / 2) - (island.position.z - ip.depth / 2),
        (island.position.z + ip.depth / 2) - (pl.position.z + pp.depth / 2));
    }
    ok('R11 ETC 底座四周岛面余量（最小 ' + minMargin.toFixed(2) + 'm ≥0.25，'
      + plinths.length + ' 垫）', plinths.length === 3 && minMargin >= 0.25);
    etc.clear();
    // etc_plaza 岛余量
    const pScene = new THREE.Scene();
    const plaza = createETCGateView(pScene);
    plaza.update({ entities: [{ type: 'etc_gate', id: 73, x: 100, y: 0,
      heading: 0, state: 'closed', gate_style: 'etc_plaza' }] });
    const islands = [], pads = [];
    pScene.traverse((o) => {
      if (o.name === 'etc-plaza-island') islands.push(o);
      if (o.name === 'etc-plaza-booth-plinth') pads.push(o);
    });
    let plazaMargin = Infinity;
    islands.forEach((isl, i) => {
      const a = isl.geometry.parameters, b = pads[i].geometry.parameters;
      plazaMargin = Math.min(plazaMargin,
        (a.width - b.width) / 2, (a.depth - b.depth) / 2);
    });
    ok('R11 etc_plaza 岛面余量（最小 ' + plazaMargin.toFixed(2) + 'm ≥0.25）',
      islands.length === 4 && plazaMargin >= 0.25);
    plaza.clear();
  }
  {
    const sat = (hex) => {
      const r = ((hex >> 16) & 255) / 255, g = ((hex >> 8) & 255) / 255, b = (hex & 255) / 255;
      const mx = Math.max(r, g, b), mn = Math.min(r, g, b);
      return mx === 0 ? 0 : (mx - mn) / mx;
    };
    const garageTokens = ['garageWallBand', 'garageSprinkler', 'garageHazardBand',
      'garageStopperStripe', 'garageCenterLine', 'garageEvZone', 'signBlueBg', 'exitSignBg'];
    const worst = Math.max(...garageTokens.map((k) => sat(SCENE[k])));
    ok('R11 车库饱和压（8 token 最大饱和 ' + worst.toFixed(2) + ' ≤0.45）',
      worst <= 0.45);
    // TL 深绿：绿通道主导且蓝通道低（去青）
    const g = (SCENE.tlGreen >> 8) & 255, b = SCENE.tlGreen & 255;
    ok('R11 TL 深信号绿去青（G=' + g + ' B=' + b + '，B/G≤0.45）',
      g >= 100 && b / g <= 0.45);
  }
}

// ── R12 必须改 ──
{
  // V-C2 删穿转角直带：fillet 扩盖 hw..hw+0.62 直带 + 世界 UV 同色
  const sc = new THREE.Scene();
  createConnectorView(sc).build({ edges: [
    { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
    { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
    { id: 's', type: 'urban', name: 's', lanes: 4, lane_width: 3.5, nodes: [[0, -160, 0], [0, 0, 0]] },
    { id: 'n', type: 'urban', name: 'n', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [0, 160, 0]] },
  ] });
  let fillet = null;
  sc.traverse((o) => { if (o.name === 'junction-corner-fillet') fillet = o; });
  const inTri = (px, pz, a, b, c) => {
    const d = (b[1] - c[1]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[1] - c[1]);
    if (Math.abs(d) < 1e-9) return false;
    const l1 = ((b[1] - c[1]) * (px - c[0]) + (c[0] - b[0]) * (pz - c[1])) / d;
    const l2 = ((c[1] - a[1]) * (px - c[0]) + (a[0] - c[0]) * (pz - c[1])) / d;
    return l1 >= -1e-6 && l2 >= -1e-6 && l1 + l2 <= 1 + 1e-6;
  };
  const fPos = fillet ? fillet.geometry.attributes.position : null;
  const fTris = [];
  if (fPos) for (let i = 0; i + 2 < fPos.count; i += 3) {
    fTris.push([0, 1, 2].map((k) => [fPos.getX(i + k), fPos.getZ(i + k)]));
  }
  let bandCovered = 0;
  for (const sx of [-1, 1]) for (const sz of [-1, 1]) {
    if (fTris.some((t) => inTri(sx * 10.5, sz * 7.3, t[0], t[1], t[2]))
      && fTris.some((t) => inTri(sx * 7.3, sz * 10.5, t[0], t[1], t[2]))) bandCovered++;
  }
  eq('R12 转角浅灰直带被 fillet 全盖（四象限）', bandCovered, 4);
  const fUv = fillet ? fillet.geometry.attributes.uv : null;
  let uvOk = !!fUv && fUv.count === fPos.count;
  if (uvOk) for (let i = 0; i < fPos.count; i++) {
    if (Math.abs(fUv.getX(i) - fPos.getX(i) / 8) > 1e-6
      || Math.abs(fUv.getY(i) - fPos.getZ(i) / 8) > 1e-6) uvOk = false;
  }
  ok('R12 fillet 世界 UV 与主路同相位 + 同色同法线（无三角轮廓）',
    uvOk && fillet.material.color.getHex() === SCENE.asphalt
    && Math.abs(fillet.material.normalScale.x - 0.22) < 1e-9);

  // V-C5 裙楼连续玻璃：纹理门扇计数=2、无黑柱、uniform 门距
  {
    const rects = [];
    let curStyle = '';
    const recCtx = new Proxy({}, {
      get: (t, k) => {
        if (k === 'createLinearGradient' || k === 'createRadialGradient') {
          return () => ({ addColorStop() {} });
        }
        if (k === 'fillRect') return (x, y, w, h) => rects.push({ style: curStyle, x, y, w, h });
        if (k === 'getImageData') return (x, y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h });
        if (k === 'measureText') return () => ({ width: 0 });
        return () => {};
      },
      set: (t, k, v) => { if (k === 'fillStyle') curStyle = String(v); return true; },
    });
    const prevCreate = globalThis.document.createElement;
    globalThis.document.createElement = (tag) => (tag === 'canvas'
      ? { width: 0, height: 0, getContext: () => recCtx } : {});
    clearProceduralTextureCache();
    const tex = makeStorefrontTexture();
    globalThis.document.createElement = prevCreate;
    const doorLeaves = rects.filter((r) => r.style === '#2f4353').length;
    const blackPillars = rects.filter((r) => r.w <= 3 && r.h >= 90
      && /#141c26|rgba\(20,28,38/.test(r.style)).length;
    ok('R12 裙楼纹理门计数（门扇 ' + doorLeaves + '=2 即一门，黑柱 ' + blackPillars + '=0）',
      !!tex && doorLeaves === 2 && blackPillars === 0);
    const bScene = new THREE.Scene();
    const bv = createBuildingView(bScene);
    bv.build(roadNetwork, { perfTier: 'high' });
    let podium = null;
    bScene.traverse((o) => {
      if (o.isInstancedMesh && o.name === 'building-podiums-near') podium = o; // 近批裙楼才是 storefront 材质（远批 facade）
    });
    const fake = { vertexShader: '#include <begin_vertex>',
      fragmentShader: '#include <map_fragment>', uniforms: {} };
    if (podium && podium.material.onBeforeCompile) podium.material.onBeforeCompile(fake);
    ok('R12 裙楼门距 uniform（cityTileM='
      + (fake.uniforms.cityTileM ? fake.uniforms.cityTileM.value : '?')
      + ' cityTileMY=' + (fake.uniforms.cityTileMY ? fake.uniforms.cityTileMY.value : '?') + '）',
      !!podium && fake.uniforms.cityTileM.value === STOREFRONT_TILE_M
      && fake.uniforms.cityTileMY.value === STOREFRONT_TILE_Y_M
      && STOREFRONT_TILE_M >= 30);
    bv.clear();
    ok('R12 转角双门相位口径（门心 ' + STOREFRONT_DOOR_CENTER_M + 'm，'
      + 'phase(16.5)=' + storefrontDoorPhase(16.5)
      + ' phase(52.5)=' + storefrontDoorPhase(52.5)
      + ' phase(0)=' + storefrontDoorPhase(0).toFixed(1) + '，两面独立相位）',
      storefrontDoorPhase(STOREFRONT_DOOR_CENTER_M) === 0
      && storefrontDoorPhase(STOREFRONT_DOOR_CENTER_M + 36) === 0
      && Math.abs(storefrontDoorPhase(0) - 16.5) < 1e-9);
  }

  // V-C6 TL 像素口径 + 未亮箭头不可辨 + 深色薄檐阴影
  {
    const rgb = (css) => [1, 3, 5].map((i) => parseInt(css.slice(i, i + 2), 16));
    const [cr, cg, cb] = rgb(SIGNAL_LENS_PALETTE.green.core);
    const [, gg, gb] = rgb(SIGNAL_LENS_PALETTE.green.glow);
    ok('R12 TL 绿源 B/G 留像素余量（core B/G=' + (cb / cg).toFixed(2)
      + ' glow B/G=' + (gb / gg).toFixed(2) + ' ≤0.25，G=' + cg + ' 明度下沉）',
      cb / cg <= 0.25 && gb / gg <= 0.25 && cg <= 125 && cr <= 16);
    const lum = (css) => { const [r, g, b] = rgb(css); return (0.299 * r + 0.587 * g + 0.114 * b) / 255; };
    const discLum = lum('#11161f');
    const dimDiff = Math.max(...['red', 'yellow', 'green'].map(
      (k) => Math.abs(lum(SIGNAL_LENS_PALETTE[k].dim) - discLum)));
    ok('R12 未亮箭头不可辨（dim 与面罩底明度差 ' + dimDiff.toFixed(3) + ' ≤0.03）',
      dimDiff <= 0.03);
    const tScene = new THREE.Scene();
    const tl = createTrafficLightView(tScene);
    tl.update({ entities: [{ type: 'tl', id: 81, x: 50, y: 6, heading: 0, state: 'green', has_left_arrow: true, left_state: 'green' }] });
    let visorDark = false, visorShadow = false, visorCount = 0;
    tScene.traverse((o) => {
      if (o.name && o.name.startsWith('signal-visor-')) {
        visorCount++;
        if (o.material.color.getHex() === SCENE.tlVisor) visorDark = true;
        if (o.name === 'signal-visor-shadow') visorShadow = true; // 贴面檐影带（castShadow 压黑透镜已撤）
      }
    });
    const vl = ((SCENE.tlVisor >> 16) & 255) * 0.299
      + ((SCENE.tlVisor >> 8) & 255) * 0.587 + (SCENE.tlVisor & 255) * 0.114;
    ok('R12 深色薄檐阴影（檐件 ' + visorCount + '，tlVisor 明度 ' + vl.toFixed(0)
      + ' 深色，castShadow=' + visorShadow + '）',
      visorCount >= 18 && visorDark && visorShadow && vl <= 70
      && SCENE.tlCountdownFace === 0xffffff); // 亮灯 diffuse token 在场（注释吞 token 回归）
    tl.clear();
  }

  // V-C6 ETC 岛余量放大 + 立柱落岛面
  {
    const eScene = new THREE.Scene();
    const etc = createETCGateView(eScene);
    etc.update({ entities: [{ type: 'etc_gate', id: 82, x: 100, y: 0, heading: 0, state: 'closed' }] });
    let island = null, post = null; const plinths = [];
    eScene.traverse((o) => {
      if (o.name === 'etc-safety-island') island = o;
      if (o.name === 'etc-island-sign-post') post = o;
      if (o.name === 'etc-device-plinth') plinths.push(o);
    });
    const ip = island.geometry.parameters;
    let minMargin = Infinity;
    for (const pl of plinths) {
      const pp = pl.geometry.parameters;
      minMargin = Math.min(minMargin,
        (pl.position.x - pp.width / 2) - (island.position.x - ip.width / 2),
        (island.position.x + ip.width / 2) - (pl.position.x + pp.width / 2),
        (pl.position.z - pp.depth / 2) - (island.position.z - ip.depth / 2),
        (island.position.z + ip.depth / 2) - (pl.position.z + pp.depth / 2));
    }
    const postBottom = post.position.y - post.geometry.parameters.height / 2;
    ok('R12 ETC 岛余量入图（岛 ' + ip.width + '×' + ip.depth
      + '，最小余量 ' + minMargin.toFixed(2) + 'm ≥0.35，牌柱底 y='
      + postBottom.toFixed(2) + ' 落垫顶不穿台阶）',
      ip.width >= 5.2 && ip.depth >= 1.7 && minMargin >= 0.35
      && Math.abs(postBottom - 0.23) < 1e-9);
    etc.clear();
    const pScene = new THREE.Scene();
    const plaza = createETCGateView(pScene);
    plaza.update({ entities: [{ type: 'etc_gate', id: 83, x: 100, y: 0,
      heading: 0, state: 'closed', gate_style: 'etc_plaza' }] });
    const islands = [], pads = [], poles = [], booths = [];
    pScene.traverse((o) => {
      if (o.name === 'etc-plaza-island') islands.push(o);
      if (o.name === 'etc-plaza-booth-plinth') pads.push(o);
      if (o.name === 'etc-plaza-pole') poles.push(o);
      if (o.name === 'etc-plaza-booth') booths.push(o);
    });
    let plazaMargin = Infinity;
    islands.forEach((isl, i) => {
      const a = isl.geometry.parameters, b = pads[i].geometry.parameters;
      plazaMargin = Math.min(plazaMargin, (a.width - b.width) / 2, (a.depth - b.depth) / 2);
    });
    const poleInBooth = poles.some((p) => booths.some((b) => {
      const bp = b.geometry.parameters;
      return Math.abs(p.position.x - b.position.x) < bp.width / 2
        && Math.abs(p.position.z - b.position.z) < bp.depth / 2;
    }));
    const poleBottoms = poles.map((p) => p.position.y - p.geometry.parameters.height / 2);
    ok('R12 etc_plaza 余量真实放大（岛 '
      + islands[0].geometry.parameters.width + '×' + islands[0].geometry.parameters.depth
      + '，最小余量 ' + plazaMargin.toFixed(2) + 'm ≥0.45，门架柱 '
      + poles.length + ' 根不穿亭体，柱底 min ' + Math.min(...poleBottoms).toFixed(2) + '）',
      islands.length === 4 && plazaMargin >= 0.45 && poles.length === 8
      && !poleInBooth && Math.min(...poleBottoms) >= 0);
    plaza.clear();
  }
}


// ── R13 TL 绿芯明度塌陷定点修复（emissive/透镜材质链）──
{
  // 真源回归：旧链 emissive=灯色×0.10×emissiveMap 同色 texel，
  // 线性贡献 ≈0.019，亮灯靠 diffuse 日光撑，灯面不受光盘心
  // G≈19 近黑（r12 图）。现 emissive 中性乘子+亮灯 diffuse 近黑，
  // 渲染明度只由 emissive 兑现（r13 图盘心 G≈116、B/G≈0.32）。
  const tScene = new THREE.Scene();
  const tl = createTrafficLightView(tScene);
  tl.update({ entities: [{ type: 'tl', id: 91, x: 50, y: 6, heading: 0,
    state: 'green', has_left_arrow: true, left_state: 'green' }] });
  const mats = [];
  tScene.traverse((o) => {
    const m = o.material;
    if (m && m.userData && m.userData.lensKind && !mats.includes(m)) mats.push(m);
  });
  ok('R13 TL 透镜材质齐（' + mats.length + ' 枚，圆盘+箭头各三色）', mats.length === 6);
  ok('R13 emissive 中性乘子（r=g=b=' + SIGNAL_LENS_EMISSIVE_SCALE
    + '，色相由 emissiveMap 承载不再同色双乘）',
    mats.every((m) => Math.abs(m.emissive.r - SIGNAL_LENS_EMISSIVE_SCALE) < 1e-9
      && Math.abs(m.emissive.g - SIGNAL_LENS_EMISSIVE_SCALE) < 1e-9
      && Math.abs(m.emissive.b - SIGNAL_LENS_EMISSIVE_SCALE) < 1e-9));
  const rgb = (css) => [1, 3, 5].map((i) => parseInt(css.slice(i, i + 2), 16));
  const [, cg, cb] = rgb(SIGNAL_LENS_PALETTE.green.core);
  const emissiveLinG = SIGNAL_LENS_EMISSIVE_SCALE * (cg / 255) * 2.0;
  ok('R13 绿芯 emissive 线性贡献 ' + emissiveLinG.toFixed(3)
    + ' ∈[0.12,0.20]（旧链 ≈0.019 塌陷，防回退）且源 B/G='
    + (cb / cg).toFixed(2) + '≤0.25',
    emissiveLinG >= 0.12 && emissiveLinG <= 0.20 && cb / cg <= 0.25);
  const worstLin = Math.max(...['red', 'yellow', 'green'].map((k) =>
    SIGNAL_LENS_EMISSIVE_SCALE * (Math.max(...rgb(SIGNAL_LENS_PALETTE[k].core)) / 255) * 2.0));
  ok('R13 三色 emissive 不冲白（最大线性 ' + worstLin.toFixed(3) + ' ≤0.32）',
    worstLin <= 0.32);
  const lit = mats.filter((m) => m.emissiveIntensity === 2.0);
  const dim = mats.filter((m) => m.emissiveIntensity === 0.05);
  ok('R13 亮灯 diffuse 近黑/未亮压灰（亮 ' + lit.length + ' 枚圆盘+箭头、未亮 '
    + dim.length + ' 枚）',
    lit.length === 2 && dim.length === 4
    && lit.every((m) => m.color.getHex() === SCENE.tlLitDiffuse)
    && dim.every((m) => m.color.getHex() === SCENE.tlDimDiffuse));
  const lumHex = (hex) => ((hex >> 16) & 255) * 0.299
    + ((hex >> 8) & 255) * 0.587 + (hex & 255) * 0.114;
  ok('R13 tlLitDiffuse 明度 ' + lumHex(SCENE.tlLitDiffuse).toFixed(0)
    + ' ≤32（日光/天光不再撑明度抬 B/G）',
    lumHex(SCENE.tlLitDiffuse) <= 32
    && lumHex(SCENE.tlLitDiffuse) < lumHex(SCENE.tlDimDiffuse) / 2);
  const [, dimG] = rgb(SIGNAL_LENS_PALETTE.green.dim);
  const dimLin = SIGNAL_LENS_EMISSIVE_SCALE * (dimG / 255) * 0.05;
  ok('R13 未亮盘 emissive 余辉 ' + dimLin.toFixed(4) + ' ≤0.002（不可辨不回退）',
    dimLin <= 0.002);
  let shadeCount = 0;
  tScene.traverse((o) => { if (o.name === 'signal-visor-shadow') shadeCount++; });
  ok('R13 遮阳投影带保留（' + shadeCount + ' 条，圆盘+箭头各三灯）', shadeCount === 6);
  tl.clear();
}


// ── R14 V-C5 裙楼玻璃化/fascia/内景 + 树冠破刻面 + 草地羽化 ──
{
  ok('R14 fascia 整带入画（带顶 ' + STOREFRONT_FASCIA_TOP_M + 'm ≤ 最低裙楼 '
    + STOREFRONT_PODIUM_MIN_M + 'm，玻璃顶 ' + STOREFRONT_GLASS_TOP_M + 'm）',
    STOREFRONT_FASCIA_TOP_M <= STOREFRONT_PODIUM_MIN_M
    && STOREFRONT_GLASS_TOP_M < STOREFRONT_FASCIA_TOP_M);
  const rects = [];
  const texts = [];
  let curStyle = '';
  let curFont = '';
  const recCtx = new Proxy({}, {
    get: (t, k) => {
      if (k === 'createLinearGradient' || k === 'createRadialGradient') {
        return () => ({ addColorStop() {} });
      }
      if (k === 'fillText') return (txt, x, y) => texts.push({ txt, x, y, style: curStyle, font: curFont });
      if (k === 'fillRect') return (x, y, w, h) => rects.push({ style: curStyle, x, y, w, h });
      if (k === 'getImageData') return (x, y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h });
      if (k === 'measureText') return () => ({ width: 0 });
      return () => {};
    },
    set: (t, k, v) => {
      if (k === 'fillStyle') curStyle = String(v);
      if (k === 'font') curFont = String(v);
      return true;
    },
  });
  const prevCreate = globalThis.document.createElement;
  globalThis.document.createElement = (tag) => (tag === 'canvas'
    ? { width: 0, height: 0, getContext: () => recCtx } : {});
  clearProceduralTextureCache();
  makeStorefrontTexture();
  globalThis.document.createElement = prevCreate;
  const fasciaBand = rects.filter((r) => r.w >= 768 && r.h >= 18 && r.h <= 36
    && r.y > 340 && r.y < 420);
  const pendants = rects.filter((r) => r.style === 'rgba(255,238,204,0.78)');
  const shelves = rects.filter((r) => r.style === 'rgba(22,30,38,0.36)' && r.w >= 30 && r.w <= 42);
  const mullions = rects.filter((r) => r.style === 'rgba(30,40,50,0.26)' && r.w === 2 && r.h > 60);
  ok('R14 裙楼连续 fascia 店招带（整幅带 ' + fasciaBand.length + ' 条）',
    fasciaBand.length >= 1);
  ok('R15 裙楼内景吊灯/货架降对比缩小（吊灯 ' + pendants.length + ' 盏、货架层板 '
    + shelves.length + ' 层，层板宽 ≤42px）', pendants.length >= 11 && shelves.length >= 22);
  {
    // R16 fascia 真字形笔画：fillText 真店名逐字 + 降亮度
    const mainTexts = texts.filter((t) => /rgba\(2\d\d,2\d\d,\d+,0\.7[0-9]\)/.test(t.style));
    const joined = mainTexts.map((t) => t.txt).join('');
    ok('R16 fascia 真字形店名（"' + joined + '"，逐字 ' + mainTexts.length + ' 枚）',
      joined.includes('城市咖啡') && joined.includes('便利商店') && joined.includes('书店文创'));
    ok('R16 fascia 字形降亮度（alpha≤0.75 且字号≥18px：'
      + (mainTexts[0] ? mainTexts[0].style + ' / ' + mainTexts[0].font : '无') + '）',
      mainTexts.length >= 12
      && mainTexts.every((t) => Number(/0\.(\d+)\)/.exec(t.style)[1]) <= 75)
      && mainTexts.every((t) => parseInt(/([0-9]+)px/.exec(t.font)[1], 10) >= 18));
  }
  ok('R14 灰板拼缝弱化（竖框 alpha=0.26 共 ' + mullions.length + ' 条，旧 0.55）',
    mullions.length >= 20);
}
{
  // 树冠焊接平滑：索引几何 + 平滑法线 + 径向扰动幅度
  const tScene = new THREE.Scene();
  const tv = createTreeView(tScene);
  tv.build(roadNetwork);
  let canopy = null;
  tScene.traverse((o) => {
    if (o.isInstancedMesh && o.name.startsWith('tree-canopy-') && !canopy) canopy = o;
  });
  let radialMin = Infinity, radialMax = 0, smoothOk = false;
  if (canopy) {
    const pos = canopy.geometry.attributes.position;
    const nor = canopy.geometry.attributes.normal;
    for (let i = 0; i < pos.count; i++) {
      const r = Math.hypot(pos.getX(i), pos.getY(i), pos.getZ(i));
      radialMin = Math.min(radialMin, r);
      radialMax = Math.max(radialMax, r);
    }
    // 平滑法线：存在顶点法线偏离其位置径向（面法线焊接后混合）
    smoothOk = !!canopy.geometry.index && canopy.material.flatShading === false
      && !!nor && pos.count < 200;
  }
  ok('R14 树冠破刻面（焊接索引+平滑法线=' + smoothOk + '，径向扰动 '
    + radialMin.toFixed(2) + '..' + radialMax.toFixed(2) + '）',
    smoothOk && radialMax - radialMin >= 0.35);
  tv.clear();
  const tier2 = BUILDING_BASE_TIERS[2];
  ok('R15 草地平板色对齐（expand=' + tier2.expand + ' topY=' + tier2.topY
    + ' rgb=' + tier2.rgb.join('/') + ' 对齐地面橄榄）',
    tier2.expand <= 4.6 && tier2.topY <= 0.03 && tier2.rgb[0] >= 0.32);
}
// ── R14 V-C2 导流虚线不穿待转框 ──
{
  const box = { bx: 0, bz: 0, ux: 1, uz: 0, rx: 0, rz: 1, boxLen: 4.6, halfBoxW: 1.55 };
  const inside = { kind: 'guide', x: 2.3, z: 0, rotY: 0, len: 1.15, w: 0.15 };
  const crossing = { kind: 'guide', x: 4.9, z: 0, rotY: 0, len: 1.15, w: 0.15 };
  const outside = { kind: 'guide', x: 8, z: 3, rotY: 0.6, len: 1.15, w: 0.15 };
  const boxLine = { kind: 'waitbox', x: 2.3, z: 1.55, rotY: 0, len: 4.74, w: 0.13 };
  ok('R14 导流穿框判定（框内孤段=' + guideDashHitsWaitingBox(inside, box)
    + ' 穿框段=' + guideDashHitsWaitingBox(crossing, box)
    + ' 框外=' + guideDashHitsWaitingBox(outside, box) + '）',
    guideDashHitsWaitingBox(inside, box)
    && guideDashHitsWaitingBox(crossing, box)
    && !guideDashHitsWaitingBox(outside, box));
  const kept = filterGuideDashesInWaitingBoxes(
    [inside, crossing, outside, boxLine], [box]);
  ok('R14 导流过滤清孤段保框线（保留 ' + kept.length + '/4）',
    kept.length === 2 && kept.includes(outside) && kept.includes(boxLine));
}

// ── R15 导流过滤扩斑马带 + 树冠小簇/叶纹 + 草板羽化 shader ──
{
  // 斑马带 OBB：基点 (10,-7) 外向 +x、带长 2.5、半宽 7
  const zebra = { bx: 10, bz: 0, ux: 1, uz: 0, rx: 0, rz: 1, boxLen: 2.5, halfBoxW: 7 };
  const onZebra = { kind: 'guide', x: 11.2, z: -2, rotY: 0.4, len: 1.15, w: 0.15 };
  const crossZebra = { kind: 'guide', x: 9.6, z: 1, rotY: 0, len: 1.15, w: 0.15 };
  const beforeZebra = { kind: 'guide', x: 7.5, z: 0, rotY: 0.3, len: 1.15, w: 0.15 };
  const keptZ = filterGuideDashesInWaitingBoxes(
    [onZebra, crossZebra, beforeZebra], [zebra]);
  ok('R15 导流不压斑马带（带内/穿带清、带前保留，保留 ' + keptZ.length + '/3）',
    keptZ.length === 1 && keptZ.includes(beforeZebra));
  // 真实十字路口：导流 dash 中心不得落在任一斑马带半径环内
  // （exitR 未知，用斑马条纹实例反推带心距：dash 与最近条纹
  // 中心距 > 1.6m，旧版弧端点压带时距 < 1m）
  const sc = new THREE.Scene();
  createConnectorView(sc).build({ edges: [
    { id: 'w', type: 'urban', name: 'w', lanes: 4, lane_width: 3.5, nodes: [[-160, 0, 0], [0, 0, 0]] },
    { id: 'e', type: 'urban', name: 'e', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [160, 0, 0]] },
    { id: 's', type: 'urban', name: 's', lanes: 4, lane_width: 3.5, nodes: [[0, -160, 0], [0, 0, 0]] },
    { id: 'n', type: 'urban', name: 'n', lanes: 4, lane_width: 3.5, nodes: [[0, 0, 0], [0, 160, 0]] },
  ] });
  let guide = null, cross = null;
  sc.traverse((o) => {
    if (o.name === 'turn-guide-dashes') guide = o;
    if (o.name === 'crosswalk-stripes') cross = o;
  });
  const m4 = new THREE.Matrix4(); const v3 = new THREE.Vector3();
  const stripePts = [];
  if (cross) for (let i = 0; i < cross.count; i++) {
    cross.getMatrixAt(i, m4); v3.setFromMatrixPosition(m4);
    stripePts.push([v3.x, v3.z]);
  }
  let minGuideStripe = Infinity, guideN = 0;
  if (guide) for (let i = 0; i < guide.count; i++) {
    guide.getMatrixAt(i, m4); v3.setFromMatrixPosition(m4);
    // 只看导流短段（len<2），待转框长边不计
    const len = Math.hypot(m4.elements[0], m4.elements[2]);
    if (len >= 2) continue;
    guideN++;
    for (const [sx, sz] of stripePts) {
      minGuideStripe = Math.min(minGuideStripe, Math.hypot(v3.x - sx, v3.z - sz));
    }
  }
  ok('R15 真实路口导流段离斑马条纹 ≥1.4m（实测 min='
    + minGuideStripe.toFixed(2) + 'm，导流段 ' + guideN + '，条纹 ' + stripePts.length + '）',
    guideN >= 4 && stripePts.length >= 8 && minGuideStripe >= 1.4);
}
{
  // 树冠外围小簇破轮廓：9 簇中 ≥2 枚小半径且探出主冠包络
  const cls = canopyClusters(0.5, 9);
  const small = cls.filter((c) => c.r < 0.65 && Math.abs(c.dx) > 1.1);
  ok('R15 树冠外围小簇破轮廓（小簇 ' + small.length + ' 枚，簇总数 ' + cls.length + '）',
    cls.length === 9 && small.length >= 2);
  ok('R15 树冠近/远 LOD 分批（原点近=近批、远=远批、小场景全近批）',
    canopyIsNear(10, 0, 500) && !canopyIsNear(300, 0, 500) && canopyIsNear(300, 0, 100));
  // 草板羽化 shader 注入：alpha smoothstep + 世界草纹采样
  const bScene = new THREE.Scene();
  createBuildingView(bScene).build(roadNetwork, { perfTier: 'high' });
  let plate = null;
  bScene.traverse((o) => { if (o.name === 'building-grass-plate') plate = o; });
  let frag = '';
  if (plate && plate.material.onBeforeCompile) {
    const fake = { vertexShader: '#include <begin_vertex>',
      fragmentShader: '#include <map_fragment>', uniforms: {} };
    plate.material.onBeforeCompile(fake);
    frag = fake.fragmentShader;
  }
  ok('R15 草板边缘 alpha 羽化 shader（smoothstep 羽化 + 世界草纹）',
    !!plate && frag.includes('cityFeather') && frag.includes('smoothstep')
    && frag.includes('diffuseColor.a'));
}


// ── R16 车道轮迹 / LOD 真构建+近批上限 / 草面颗粒 ──
{
  // 车道对齐调制：轮迹（中心±0.8m）暗、中心亮、边界微亮，
  // 且以车道宽为周期（相邻车道同相位，非随机云团）
  const wheel = laneWearModulation(1.75 + 0.8);
  const center = laneWearModulation(1.75);
  const boundary = laneWearModulation(0);
  ok('R16 轮迹暗化/中心提亮（轮迹 ' + wheel.toFixed(3) + ' <1< 中心 '
    + center.toFixed(3) + '，边界 ' + boundary.toFixed(3) + '）',
    wheel < 0.95 && center > 1.02 && boundary > 1.0 && boundary < center);
  ok('R16 轮迹车道周期对齐（lat 与 lat+3.5/−3.5 同调制）',
    Math.abs(laneWearModulation(2.55) - laneWearModulation(2.55 + 3.5)) < 1e-9
    && Math.abs(laneWearModulation(-2.55) - laneWearModulation(2.55)) < 1e-9);
  const laneMat = new THREE.MeshStandardMaterial({ map: makeWearTexture(true) });
  applyLaneWear(laneMat, makeWearTexture(true), { laneWidthM: 3.5, uvTileM: 8 });
  const lfs = shaderStub();
  laneMat.onBeforeCompile(lfs);
  ok('R16 车道磨损 shader 注入（轮迹/中心/纵向慢变）',
    lfs.fragmentShader.includes('cityWheel') && lfs.fragmentShader.includes('cityCenter')
    && lfs.fragmentShader.includes('cityLaneMod') && lfs.fragmentShader.includes('vMapUv.x'));
  // 地面前景草颗粒 shader
  const gMat = new THREE.MeshStandardMaterial({ map: makeWearTexture() });
  applyDualScaleGround(gMat);
  const gfs = shaderStub();
  gMat.onBeforeCompile(gfs);
  ok('R16 地面前景草颗粒 shader（世界噪声+近距淡出）',
    gfs.fragmentShader.includes('cityGrain') && gfs.fragmentShader.includes('cityNearFade'));
}
{
  // LOD 真构建：权威树表 60 近 + 140 远（总数 >160 才分批）
  const trees = [];
  for (let i = 0; i < 60; i++) trees.push({ x: (i % 10) * 9, y: Math.floor(i / 10) * 9, z: 0 });
  for (let i = 0; i < 140; i++) trees.push({ x: 300 + (i % 14) * 12, y: Math.floor(i / 14) * 12, z: 0 });
  const tScene = new THREE.Scene();
  const tv = createTreeView(tScene);
  tv.build(null, { trees });
  let near = null, far = null;
  tScene.traverse((o) => {
    if (o.name === 'tree-canopy-near') near = o;
    if (o.name === 'tree-canopy-far') far = o;
  });
  const triOf = (m) => (m && m.geometry.index ? m.geometry.index.count / 3 : 0);
  ok('R16 LOD 真构建近/远分批（near ' + (near ? near.count : 0) + ' 实例/'
    + triOf(near) + ' 面簇，far ' + (far ? far.count : 0) + ' 实例/'
    + triOf(far) + ' 面簇，stats near=' + tv.getStats().nearTrees + '）',
    !!near && !!far && near.count === 60 * 9 && far.count === 140 * 9
    && triOf(near) === 80 && triOf(far) === 20
    && tv.getStats().nearTrees === 60 && tv.getStats().farTrees === 140
    && tv.getStats().nearDetail === 1);
  tv.clear();
  // 近批数量上限：300 棵全在近半径内 → 近批截断至上限
  const dense = [];
  for (let i = 0; i < 300; i++) dense.push({ x: (i % 20) * 5 - 50, y: Math.floor(i / 20) * 5 - 35, z: 0 });
  const dScene = new THREE.Scene();
  const dv = createTreeView(dScene);
  dv.build(null, { trees: dense });
  ok('R16 近批数量上限保险（300 棵密植 near=' + dv.getStats().nearTrees
    + ' ≤' + CANOPY_NEAR_MAX + '，far=' + dv.getStats().farTrees + '）',
    dv.getStats().nearTrees === CANOPY_NEAR_MAX
    && dv.getStats().farTrees === 300 - CANOPY_NEAR_MAX
    && dv.getStats().drawCalls <= CITY_PERF_BUDGET.treeDrawCalls);
  dv.clear();
}
{
  // 草板羽化边缘噪声扰动 shader（消平板直边）
  const bScene = new THREE.Scene();
  createBuildingView(bScene).build(roadNetwork, { perfTier: 'high' });
  let plate = null;
  bScene.traverse((o) => { if (o.name === 'building-grass-plate') plate = o; });
  let frag = '';
  if (plate && plate.material.onBeforeCompile) {
    const fake = { vertexShader: '#include <begin_vertex>',
      fragmentShader: '#include <map_fragment>', uniforms: {} };
    plate.material.onBeforeCompile(fake);
    frag = fake.fragmentShader;
  }
  ok('R16 草板羽化边缘噪声扰动（cityWobble）',
    !!plate && frag.includes('cityWobble') && frag.includes('cityFeather'));
}


// ── R17 lane_width 分桶轮迹 / 纵向连续 / 草面分区 / 冠底 ──
{
  // lw × 车道数矩阵：每车道中心提亮、中心±0.8m 轮迹暗化、
  // 边界微亮——轮迹周期恒等于真实 lane_width（2.75/3.2/
  // 3.5 × 2/4/6 车道，含奇数车道相位偏移校验）
  let matrixOk = true; let worst = '';
  for (const lw of [2.75, 3.2, 3.5]) {
    for (const lanes of [2, 3, 4, 6]) {
      const hw = lanes * lw / 2;
      const phase = ((hw % lw) + lw) % lw;
      for (let k = 0; k < lanes; k++) {
        const c = -hw + (k + 0.5) * lw;
        const center = laneWearModulation(c, lw, phase);
        const wheelL = laneWearModulation(c - 0.8, lw, phase);
        const wheelR = laneWearModulation(c + 0.8, lw, phase);
        const bound = laneWearModulation(-hw + k * lw, lw, phase);
        if (!(center > 1.02 && wheelL < 0.96 && wheelR < 0.96
          && bound > 1.0 && bound < center)) {
          matrixOk = false;
          worst = `lw=${lw} lanes=${lanes} k=${k} c=${center.toFixed(3)}`
            + ` w=${wheelL.toFixed(3)}/${wheelR.toFixed(3)} b=${bound.toFixed(3)}`;
        }
      }
    }
  }
  ok('R17 轮迹车道中心对齐矩阵（lw 2.75/3.2/3.5×2/3/4/6车道 ' + worst + '）', matrixOk);
  ok('R17 分桶键（异宽异桶/同宽同桶/非法回退）',
    laneWearBucketKey(3.2, 0) !== laneWearBucketKey(3.5, 0)
    && laneWearBucketKey(3.2, 0) === laneWearBucketKey(3.20, 3.2)
    && laneWearBucketKey(2.75, 1.375) !== laneWearBucketKey(2.75, 0)
    && laneWearBucketKey(NaN) === laneWearBucketKey(3.5, 0)
    && laneWearBucketKey(99) === laneWearBucketKey(3.5, 0));
  // 纵向连续性：22m 格界两侧差分 + 全程步进差分上界
  let maxStep = 0;
  for (let lane = 0; lane < 4; lane++) {
    for (let sM = 0; sM < 220; sM += 0.05) {
      maxStep = Math.max(maxStep,
        Math.abs(laneWearDepthAt(sM + 0.05, lane) - laneWearDepthAt(sM, lane)));
    }
  }
  const cross22 = Math.abs(laneWearDepthAt(22.001, 1) - laneWearDepthAt(21.999, 1));
  ok('R17 纵向值噪声插值连续（maxStep/0.05m=' + maxStep.toFixed(4)
    + '，22m跨界差=' + cross22.toFixed(5) + '，无阶跃接缝）',
    maxStep < 0.01 && cross22 < 0.001);
  const laneMat2 = new THREE.MeshStandardMaterial({ map: makeWearTexture(true) });
  applyLaneWear(laneMat2, makeWearTexture(true),
    { laneWidthM: 3.2, phaseOffsetM: 1.6, uvTileM: 8 });
  const lfs2 = shaderStub();
  laneMat2.onBeforeCompile(lfs2);
  ok('R17 轮迹 shader 相位+纵向插值（cityLanePhase/mix双哈希）',
    lfs2.fragmentShader.includes('cityLanePhase')
    && lfs2.fragmentShader.includes('cityHash0')
    && lfs2.fragmentShader.includes('mix(cityHash0, cityHash1')
    && lfs2.uniforms.cityLaneWidth.value === 3.2
    && lfs2.uniforms.cityLanePhase.value === 1.6);
}
{
  // 真构建分桶：主路 2.75/3.2/3.5 + 匝道 3.2/2.75 各成桶
  const mixed = { edges: [
    { id: 0, type: 'urban', name: 'a', lanes: 2, lane_width: 2.75, nodes: [[0, 0, 0], [200, 0, 0]] },
    { id: 1, type: 'urban', name: 'b', lanes: 4, lane_width: 3.2, nodes: [[0, 60, 0], [200, 60, 0]] },
    { id: 2, type: 'urban', name: 'c', lanes: 6, lane_width: 3.5, nodes: [[0, 120, 0], [200, 120, 0]] },
    { id: 3, type: 'ramp_curve', name: 'ramp_d', lanes: 1, lane_width: 3.2, nodes: [[0, 180, 0], [200, 180, 0]] },
    { id: 4, type: 'ramp_curve', name: 'ramp_e', lanes: 2, lane_width: 2.75, nodes: [[0, 240, 0], [200, 240, 0]] },
  ] };
  const mScene = new THREE.Scene();
  const mv = createRoadView(mScene);
  mv.build(mixed);
  const buckets = mv.getStats().laneWearBuckets || [];
  const has = (kind, lw) => buckets.some((b) => b.kind === kind
    && Math.abs(b.laneWidthM - lw) < 1e-9 && b.geos > 0);
  const matNames = new Set();
  mScene.traverse((o) => { if (o.material && o.material.name) matNames.add(o.material.name); });
  ok('R17 真构建分桶（buckets=' + JSON.stringify(buckets.map((b) => b.kind + b.laneWidthM))
    + ' mats=' + [...matNames].join(',') + '）',
    has('road', 2.75) && has('road', 3.2) && has('road', 3.5)
    && has('ramp', 3.2) && has('ramp', 2.75)
    && matNames.has('asphalt-lw3.20') && [...matNames].some((n) => n.startsWith('ramp-lw3.20')) // R18 材质名带 phase 后缀
    && matNames.has('asphalt-lw2.75'));
  mv.build(mixed); // 分桶重建不崩（多材质 disposeOwned）
  ok('R17 分桶重建不崩', (mv.getStats().laneWearBuckets || []).length >= 5);
}
{
  // 草面分区：扭曲+宽羽化+色拉近+远景中尺度
  const bScene = new THREE.Scene();
  createBuildingView(bScene).build(roadNetwork, { perfTier: 'high' });
  let plate = null;
  bScene.traverse((o) => { if (o.name === 'building-grass-plate') plate = o; });
  let frag = ''; let feather = null;
  if (plate && plate.material.onBeforeCompile) {
    const fake = { vertexShader: '#include <begin_vertex>',
      fragmentShader: '#include <map_fragment>', uniforms: {} };
    plate.material.onBeforeCompile(fake);
    frag = fake.fragmentShader;
    feather = fake.uniforms.cityPlateFeather && fake.uniforms.cityPlateFeather.value;
  }
  const pc = BUILDING_GRASS_PLATE_COLOR;
  const rgb = [((pc >> 16) & 255) / 255, ((pc >> 8) & 255) / 255, (pc & 255) / 255];
  const mod = [rgb[0] * 0.73, rgb[1] * 0.78, rgb[2] * 0.72];
  const ground = [0.42, 0.45, 0.34];
  const maxDiff = Math.max(...mod.map((v, i) => Math.abs(v - ground[i])));
  ok('R17 草板噪声扭曲宽羽化色拉近（feather=' + feather
    + ' 色差max=' + maxDiff.toFixed(3) + '）',
    frag.includes('cityWarp') && frag.includes('cityEdgeDist')
    && frag.includes('cityMid') && feather >= 0.34 && maxDiff <= 0.035);
  const gMat2 = new THREE.MeshStandardMaterial({ map: makeWearTexture() });
  applyDualScaleGround(gMat2);
  const gfs2 = shaderStub();
  gMat2.onBeforeCompile(gfs2);
  ok('R17 地面分区扭曲+色拉近+远景中尺度（cityWarp/cityMidFar）',
    gfs2.fragmentShader.includes('cityWarp')
    && gfs2.fragmentShader.includes('cityMidFar')
    && gfs2.fragmentShader.includes('cityGroundLuma'));
}
{
  // 冠底 droop 方差 + 下半球提亮
  const bottomDy = []; const droops = [];
  for (let vi = 0; vi < 20; vi++) {
    const cls = canopyClusters(vi / 19, 9);
    for (const i of [1, 2, 4, 7]) { bottomDy.push(cls[i].dy); droops.push(cls[i].droop); }
  }
  const mean = bottomDy.reduce((a, b) => a + b, 0) / bottomDy.length;
  const sd = Math.sqrt(bottomDy.reduce((a, b) => a + (b - mean) ** 2, 0) / bottomDy.length);
  ok('R17 底簇 droop 方差（dy sd=' + sd.toFixed(3)
    + ' droop ' + Math.min(...droops).toFixed(2) + '..' + Math.max(...droops).toFixed(2) + '）',
    sd > 0.22 && Math.max(...droops) - Math.min(...droops) > 0.4);
  ok('R17 下半球提亮（底簇 tint 抬升且仍低于顶簇）',
    treeTint(0.5, 4)[1] > 0.82 && treeTint(0.5, 1)[1] > 0.86
    && treeTint(0.5, 3)[1] > treeTint(0.5, 4)[1]);
  const cMat = new THREE.MeshStandardMaterial({ map: makeWearTexture() });
  applyCanopyShade(cMat);
  const cfs = shaderStub();
  cMat.onBeforeCompile(cfs);
  ok('R17 冠底提亮shader（cityLower/cityLeafJag）',
    cfs.fragmentShader.includes('cityLower')
    && cfs.fragmentShader.includes('cityLeafJag')
    && cfs.vertexShader.includes('vCityCanopyY'));
  // 几何 droop 方差：底顶点 y 分布拉开（非水平切面）
  const tScene2 = new THREE.Scene();
  const tv2 = createTreeView(tScene2);
  tv2.build(roadNetwork);
  let canopy2 = null;
  tScene2.traverse((o) => {
    if (o.isInstancedMesh && o.name.startsWith('tree-canopy-') && !canopy2) canopy2 = o;
  });
  let minY = 0; const bottomYs = [];
  if (canopy2) {
    const pos = canopy2.geometry.attributes.position;
    for (let i = 0; i < pos.count; i++) {
      minY = Math.min(minY, pos.getY(i));
      if (pos.getY(i) < -0.6) bottomYs.push(pos.getY(i));
    }
  }
  const bMean = bottomYs.reduce((a, b) => a + b, 0) / Math.max(1, bottomYs.length);
  const bSd = Math.sqrt(bottomYs.reduce((a, b) => a + (b - bMean) ** 2, 0)
    / Math.max(1, bottomYs.length));
  ok('R17 冠底几何锯齿（minY=' + minY.toFixed(2) + ' 底顶点sd=' + bSd.toFixed(3)
    + ' n=' + bottomYs.length + '）',
    !!canopy2 && minY < -1.15 && bSd > 0.12 && bottomYs.length >= 8);
  tv2.clear();
}

// ── R18 phase 吸附/离群粗量化/严格 typeof/真图预算/草颗粒同档/冠底错层 ──
{
  // phase 吸附 {0,lw/2} + wrap 归一
  const snapCases = [
    [3.2, 0.4, 0], [3.2, 1.2, 1.6], [3.2, 2.9, 0], [3.2, -0.4, 0],
    [3.2, 3.2 + 1.6, 1.6], [3.2, 3.19, 0], [2.75, 1.375, 1.38], [3.5, 0.87, 0],
  ];
  ok('R18 phase 吸附{0,lw/2}+wrap归一',
    snapCases.every(([lw, ph, want]) =>
      Math.abs(laneWearBucketSpec(lw, ph).phaseOffsetM - want) < 1e-9));
  // 离群粗量化 + 常见宽 0.05 量化
  ok('R18 离群宽粗量化0.5/常见宽0.05（5.0→5,4.3→4.5,2.3→2.5,9.9→8,3.23→3.25）',
    laneWearBucketSpec(5.0).laneWidthM === 5
    && laneWearBucketSpec(4.3).laneWidthM === 4.5
    && laneWearBucketSpec(2.3).laneWidthM === 2.5
    && laneWearBucketSpec(9.9).laneWidthM === 8
    && laneWearBucketSpec(3.23).laneWidthM === 3.25
    && laneWearBucketSpec(3.22).laneWidthM === 3.2);
  // lane_width 严格 typeof：字符串/布尔/数组/对象不蒙混
  ok('R18 lane_width严格typeof（字符串/布尔/数组/对象/NaN回退3.5）',
    ['3.2', true, [3.2], { valueOf: () => 3.2 }, NaN, null, undefined]
      .every((bad) => laneWearBucketSpec(bad).laneWidthM === 3.5
        && laneWearBucketKey(bad) === '3.50:0.00')
    && laneWearBucketSpec(3.2, '1.6').phaseOffsetM === 0);
  // uniform 量化值（原始漂移值不进 shader）
  const qMat = new THREE.MeshStandardMaterial({ map: makeWearTexture(true) });
  applyLaneWear(qMat, makeWearTexture(true), { laneWidthM: 3.23, phaseOffsetM: 0.4 });
  const qfs = shaderStub(); qMat.onBeforeCompile(qfs);
  const sMat = new THREE.MeshStandardMaterial({ map: makeWearTexture(true) });
  applyLaneWear(sMat, makeWearTexture(true), { laneWidthM: '3.2', phaseOffsetM: 1.6 });
  const sfs = shaderStub(); sMat.onBeforeCompile(sfs);
  ok('R18 uniform量化值（3.23/0.4→3.25/0，字符串宽→3.5/0回退）',
    qfs.uniforms.cityLaneWidth.value === 3.25 && qfs.uniforms.cityLanePhase.value === 0
    && sfs.uniforms.cityLaneWidth.value === 3.5 && sfs.uniforms.cityLanePhase.value === 0);
  // 桶数硬上限：12 种宽主路 → ≤8 桶；字符串宽 edge 回退 3.5 桶
  const manyEdges = [];
  [2.6, 2.75, 2.9, 3.0, 3.1, 3.2, 3.25, 3.4, 3.5, 3.75, 4.3, 5.0].forEach((lw, i) => {
    manyEdges.push({ id: i, type: 'urban', name: 'm' + i, lanes: 2, lane_width: lw,
      nodes: [[0, i * 60, 0], [200, i * 60, 0]] });
  });
  manyEdges.push({ id: 99, type: 'urban', name: 'str', lanes: 2, lane_width: '2.75',
    nodes: [[0, 900, 0], [200, 900, 0]] });
  const capScene = new THREE.Scene();
  const capView = createRoadView(capScene);
  capView.build({ edges: manyEdges });
  const capBuckets = capView.getStats().laneWearBuckets || [];
  const roadCap = capBuckets.filter((b) => b.kind === 'road');
  ok('R18 桶数硬上限（12宽+字符串宽→road桶' + roadCap.length
    + '≤' + CITY_PERF_BUDGET.laneWearBucketsMaxPerKind
    + '，沥青mesh=' + capView.getStats().asphaltMeshes + '）',
    roadCap.length <= CITY_PERF_BUDGET.laneWearBucketsMaxPerKind
    && capView.getStats().asphaltMeshes <= CITY_PERF_BUDGET.laneWearAsphaltMeshesMax
    && capBuckets.every((b) => b.phaseOffsetM === 0
      || Math.abs(b.phaseOffsetM - b.laneWidthM / 2) < 0.01));
  // 三真图实测入测：桶数/沥青 mesh 上限（R18 实测 3/45、4/26、2/40）
  // 合并适配：showcase 已分片（index.json + maps/<id>.json），旧 scenes.json 已删
  const showcaseIndex = JSON.parse(readFileSync(
    new URL('../tools/flowboard/showcase/index.json', import.meta.url), 'utf8'));
  const measured = { osm_lujiazui_v2: [3, 45], osm_munich: [4, 26], beijing_guomao: [2, 40] };
  for (const [name, [wantBuckets, wantMeshes]] of Object.entries(measured)) {
    const entry = showcaseIndex.scenarios.find((x) => x.name === name);
    const mapData = JSON.parse(readFileSync(
      new URL('../tools/flowboard/showcase/' + entry.map_ref, import.meta.url), 'utf8'));
    setMapData(resolveMapId(name), mapData);
    const idx = mapDataForScenario(name);
    const mScene2 = new THREE.Scene();
    const rv = createRoadView(mScene2);
    rv.build({ edges: idx.edges, lane_data: idx.laneData, buildings: idx.buildings });
    const st = rv.getStats();
    // R19 记账：真图桶/mesh 改等值断言（3/45、4/26、2/40），
    // 漂移即红，不再只锁上限
    ok('R18/R19 真图' + name + '桶/mesh等值（桶' + st.laneWearBucketCount
      + '=' + wantBuckets + '，沥青mesh' + st.asphaltMeshes + '=' + wantMeshes
      + '≤预算' + CITY_PERF_BUDGET.laneWearAsphaltMeshesMax + '）',
      st.laneWearBucketCount === wantBuckets && st.asphaltMeshes === wantMeshes
      && st.asphaltMeshes <= CITY_PERF_BUDGET.laneWearAsphaltMeshesMax);
  }
  // 草颗粒同档：地面/草板/土草带共享同一 GLSL 片段 + 草板 alpha 破碎
  const gMat3 = new THREE.MeshStandardMaterial({ map: makeWearTexture() });
  applyDualScaleGround(gMat3);
  const gfs3 = shaderStub(); gMat3.onBeforeCompile(gfs3);
  const soilMat = new THREE.MeshStandardMaterial({});
  applyWorldDetail(soilMat, makeWearTexture(), { tileM: 3.5, grassGrain: true });
  const soilFs = shaderStub(); soilMat.onBeforeCompile(soilFs);
  const bScene3 = new THREE.Scene();
  createBuildingView(bScene3).build(roadNetwork, { perfTier: 'high' });
  let plate3 = null;
  bScene3.traverse((o) => { if (o.name === 'building-grass-plate') plate3 = o; });
  let plateFrag = '';
  if (plate3 && plate3.material.onBeforeCompile) {
    const fake = { vertexShader: '#include <begin_vertex>',
      fragmentShader: '#include <map_fragment>', uniforms: {} };
    plate3.material.onBeforeCompile(fake);
    plateFrag = fake.fragmentShader;
  }
  const grainMark = 'cityHashA = cityValueNoise(vCityWorldPos.xz / 0.55)';
  ok('R18 草板/地面/土草带同档世界草颗粒+alpha噪声破碎（cityBreak）',
    CITY_GRASS_GRAIN_GLSL.includes(grainMark)
    && gfs3.fragmentShader.includes(grainMark)
    && plateFrag.includes(grainMark) && plateFrag.includes('cityBreak')
    && soilFs.fragmentShader.includes(grainMark));
  // 冠底错层：底簇底缘高差逐株拉开（四档错层非水平弧面）
  let minRange = Infinity; let sumRange = 0; const NV = 20;
  for (let vi = 0; vi < NV; vi++) {
    const cls = canopyClusters(vi / (NV - 1), 9);
    const bottoms = [1, 2, 4, 6, 7].map((i) => cls[i].dy
      - cls[i].r * cls[i].sy * (1 + cls[i].droop * 0.22) - cls[i].droop * 0.30);
    const range = Math.max(...bottoms) - Math.min(...bottoms);
    minRange = Math.min(minRange, range); sumRange += range;
  }
  ok('R18 冠底底簇错层（底缘高差 min=' + minRange.toFixed(2)
    + ' mean=' + (sumRange / NV).toFixed(2) + 'm）',
    minRange > 0.55 && sumRange / NV > 0.9);
}


// ── R19 草缝同档/绿楔 underlay/冠底细噪声/world-sign 实例化/lane_width 严格几何 ──
{
  // 草缝：地面同档草纹细节 + 土草带边缘羽化 + UV 归一
  const gMat4 = new THREE.MeshStandardMaterial({ map: makeWearTexture() });
  applyDualScaleGround(gMat4);
  const gfs4 = shaderStub(); gMat4.onBeforeCompile(gfs4);
  ok('R19 地面同档草纹细节（cityGrassDetail 3.5m/0.55 与土草带同档）',
    gfs4.fragmentShader.includes('cityGrassDetail')
    && gfs4.fragmentShader.includes('cityGroundGrassMap')
    && gfs4.fragmentShader.includes('cityGrassFade'));
  const soilScene = new THREE.Scene();
  createRoadView(soilScene).build(roadNetwork);
  let soilMesh = null;
  soilScene.traverse((o) => {
    if (o.isMesh && o.material && o.material.color
      && o.material.color.getHex && o.material.color.getHex() === SCENE.vergeSoil) soilMesh = o;
  });
  let soilFrag = ''; let soilMaxU = 0;
  if (soilMesh) {
    const fake = { vertexShader: '#include <begin_vertex>',
      fragmentShader: '#include <map_fragment>', uniforms: {} };
    soilMesh.material.onBeforeCompile(fake);
    soilFrag = fake.fragmentShader;
    const uv = soilMesh.geometry.attributes.uv;
    for (let i = 0; i < uv.count; i++) soilMaxU = Math.max(soilMaxU, Math.abs(uv.getX(i)));
  }
  ok('R19 土草带边缘 alpha 羽化+UV归一（transparent=' + !!(soilMesh && soilMesh.material.transparent)
    + ' max|u|=' + soilMaxU.toFixed(2) + '）',
    !!soilMesh && soilMesh.material.transparent === true
    && soilMesh.material.depthWrite === false
    && soilFrag.includes('vCityRibbonU') && soilFrag.includes('cityRibbonBreak')
    && Math.abs(soilMaxU - 1) < 0.01);

  // 绿楔 underlay + 补丁 depthWrite 关（三角接缝线）
  const connScene = new THREE.Scene();
  // 四臂端点相交夹具（roadNetwork 为中段交叉、拓扑无路口中心）
  createConnectorView(connScene).build({ edges: [
    { id: 0, type: 'urban', name: 'e', lanes: 2, lane_width: 3.5, nodes: [[0, 0, 0], [120, 0, 0]] },
    { id: 1, type: 'urban', name: 'w', lanes: 2, lane_width: 3.5, nodes: [[0, 0, 0], [-120, 0, 0]] },
    { id: 2, type: 'urban', name: 'n', lanes: 2, lane_width: 3.5, nodes: [[0, 0, 0], [0, 120, 0]] },
    { id: 3, type: 'urban', name: 's', lanes: 2, lane_width: 3.5, nodes: [[0, 0, 0], [0, -120, 0]] },
  ] });
  let underlay = null; let patch = null;
  connScene.traverse((o) => {
    if (o.name === 'junction-underlay') underlay = o;
    if (o.name === 'junction-patch') patch = o;
  });
  let uY = null; let uAlpha = [];
  if (underlay) {
    const pos = underlay.geometry.attributes.position;
    const col = underlay.geometry.attributes.color;
    uY = pos.getY(0);
    for (let i = 0; i < col.count; i++) uAlpha.push(col.getW(i));
  }
  ok('R19 路口 underlay 覆盖缺口（y=' + (uY == null ? '?' : uY.toFixed(3))
    + ' alpha中心1/缘0，补丁depthWrite关）',
    !!underlay && Math.abs(uY - 0.055) < 0.01
    && uAlpha.some((a) => a === 1) && uAlpha.some((a) => Math.abs(a - 0.95) < 0.01) && uAlpha.some((a) => a === 0)
    && !!patch && patch.material.depthWrite === false
    && underlay.material.transparent === true);

  // 冠底细噪声 + 尖角封顶（错层 minY 不回退）
  const cMat2 = new THREE.MeshStandardMaterial({ map: makeWearTexture() });
  applyCanopyShade(cMat2);
  const cfs2 = shaderStub(); cMat2.onBeforeCompile(cfs2);
  const tScene3 = new THREE.Scene();
  createTreeView(tScene3).build(roadNetwork);
  let canopy3 = null;
  tScene3.traverse((o) => {
    if (o.isInstancedMesh && o.name.startsWith('tree-canopy-') && !canopy3) canopy3 = o;
  });
  let minY3 = 0;
  if (canopy3) {
    const pos = canopy3.geometry.attributes.position;
    for (let i = 0; i < pos.count; i++) minY3 = Math.min(minY3, pos.getY(i));
  }
  ok('R19 冠底双档叶团噪声+尖角封顶（cityLeafFine，minY=' + minY3.toFixed(2) + '）',
    cfs2.fragmentShader.includes('cityLeafFine')
    && !!canopy3 && minY3 < -1.15 && minY3 > -1.85);

  // world-sign 实例化：419 牌混合 kind/限速 → 个位数批
  const manySigns = [];
  for (let i = 0; i < 419; i++) {
    const kinds = ['speed_limit', 'stop', 'warning', 'exit_sign', 'city_sign'];
    manySigns.push({
      kind: kinds[i % kinds.length], speed_kph: [30, 40, 50, 60][i % 4],
      label: i % 5 === 3 ? 'EXIT' : (i % 5 === 4 ? 'CITY' : undefined),
      x: i * 10, y: (i % 7) * 30, heading: (i % 4) * Math.PI / 2,
    });
  }
  const signScene = new THREE.Scene();
  const wpSign = createWorldPropsView(signScene);
  wpSign.build(null, { signs: manySigns, furniture: [], props: [] });
  const signStats = wpSign.getSignStats();
  let faceInstances = 0; let signMeshCount = 0; let allInstanced = true;
  signScene.traverse((o) => {
    if (o.isMesh && (o.name.startsWith('world-sign') || o.name === 'world_signs_posts')) {
      signMeshCount++;
      if (!o.isInstancedMesh) allInstanced = false;
      if (o.name === 'world-sign-face') faceInstances += o.count;
    }
  });
  ok('R19 world-sign 实例化（419牌→' + signStats.signMeshes + '批≤预算'
    + CITY_PERF_BUDGET.worldSignMeshesMax + '，牌面实例' + faceInstances + '）',
    signStats.signs === 419 && signStats.signMeshes <= CITY_PERF_BUDGET.worldSignMeshesMax
    && signMeshCount === signStats.signMeshes && allInstanced
    && faceInstances === 419);
  // 释放口径：共享背板材质不释放、自有牌面材质释放、重建不崩
  let sharedSpy = null; let faceSpy = null;
  signScene.traverse((o) => {
    if (o.name === 'world-sign-back' && !sharedSpy) sharedSpy = spy(o.material);
    if (o.name === 'world-sign-face' && !faceSpy) faceSpy = spy(o.material);
  });
  wpSign.clear();
  ok('R19 world-sign 释放（共享不误杀/自有必释放）',
    !!sharedSpy && !!faceSpy && sharedSpy() === 0 && faceSpy() >= 1);
  wpSign.build(null, { signs: manySigns.slice(0, 10), furniture: [], props: [] });
  ok('R19 world-sign clear 后重建', wpSign.getSignStats().signs === 10
    && countMeshes(signScene) > 0);
  wpSign.clear();

  // 陆家嘴真图标志牌批数（compileWorld 真数据真构建）
  const index19 = JSON.parse(readFileSync(
    new URL('../tools/flowboard/showcase/index.json', import.meta.url), 'utf8'));
  const entry19 = index19.scenarios.find((x) => x.name === 'osm_lujiazui_v2');
  const map19 = JSON.parse(readFileSync(
    new URL('../tools/flowboard/showcase/' + entry19.map_ref, import.meta.url), 'utf8'));
  setMapData(resolveMapId('osm_lujiazui_v2'), map19);
  const idx19 = mapDataForScenario('osm_lujiazui_v2');
  const authSignScene = new THREE.Scene();
  const wpAuth = createWorldPropsView(authSignScene);
  wpAuth.build({ edges: idx19.edges, lane_data: idx19.laneData, buildings: idx19.buildings });
  const authStats = wpAuth.getSignStats();
  ok('R19 陆家嘴真图标志牌个位数批（牌' + authStats.signs + '→批'
    + authStats.signMeshes + '≤9≤预算' + CITY_PERF_BUDGET.worldSignMeshesMax + '）',
    authStats.signs > 300 && authStats.signMeshes <= 9
    && authStats.signMeshes <= CITY_PERF_BUDGET.worldSignMeshesMax);
  wpAuth.clear();

  // lane_width 严格口径收口几何层
  ok('R19 strictLaneWidth 严格 typeof（字符串/布尔/数组回退、真值直通）',
    strictLaneWidth({ lane_width: '2.75' }) === 3.5
    && strictLaneWidth({ lane_width: true }) === 3.5
    && strictLaneWidth({ lane_width: [2.75] }) === 3.5
    && strictLaneWidth({ lane_width: 2.75 }) === 2.75
    && strictLaneWidth({ lane_width: '2.75' }, 3.0) === 3.0
    && strictLaneWidth(null) === 3.5);
  const strScene = new THREE.Scene();
  const strView = createRoadView(strScene);
  strView.build({ edges: [{ id: 0, type: 'urban', name: 'strw', lanes: 2,
    lane_width: '2.75', nodes: [[0, 0, 0], [200, 0, 0]] }] });
  let roadWidthZ = 0;
  strScene.traverse((o) => {
    if (o.isMesh && o.name === 'asphalt-lw3.50') {
      o.geometry.computeBoundingBox();
      const bb = o.geometry.boundingBox;
      roadWidthZ = Math.max(roadWidthZ, bb.max.z - bb.min.z);
    }
  });
  const strBuckets = strView.getStats().laneWearBuckets || [];
  ok('R19 字符串 lane_width 几何/桶同落 3.5（路面宽' + roadWidthZ.toFixed(2)
    + 'm≈7，桶' + JSON.stringify(strBuckets.map((b) => b.laneWidthM)) + '）',
    Math.abs(roadWidthZ - 7) < 0.05
    && strBuckets.length === 1 && strBuckets[0].laneWidthM === 3.5);
  ok('R19 记账 laneWearBucketsTypical 已删（口径误导）',
    !('laneWearBucketsTypical' in CITY_PERF_BUDGET));
}

done();
}
