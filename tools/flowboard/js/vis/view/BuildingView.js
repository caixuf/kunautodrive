/**
 * BuildingView.js — 道路两侧城市楼群
 *
 * 远景使用 InstancedMesh 合批，近景按预算复用真实 Downtown City 建筑；
 * 模型缺失时回退程序化楼体。2026-12-19 V-C5：立面改世界米制采样
 * （层高/开间恒 3m，窗不再随楼高拉伸成条纹）+ 三变体混排 + 裙楼店面层
 * + 屋面卷材纹理，全部程序化零外部资产。
 */

import { sampleEdgeNodes } from '../math/Curve.js';
import { directionToRotationY, tangentToNormal, worldToThree, headingToRotationY } from '../math/Coord.js';
import { EDGE_TYPE, LANE_WIDTH, isGarageOrRampEdge } from '../core/Constants.js';
import { getCityModel, initCityModelCache } from '../../models.js';
import { mergeGeometries } from '../math/GeometryMerge.js';
import {
  applyFeatheredGrassPlate, applyWorldFacade, facadeVariantForSeed, makeFacadeTexture,
  makeGrassTexture, makeRoofTexture, makeStorefrontTexture,
  STOREFRONT_TILE_M, STOREFRONT_TILE_Y_M,
} from '../utils/ProceduralMaterials.js';

/* R11 台座三级梯度单一真相源（单测锁）：旧三级外扩仅
 * +0.5/+1.5/+2.8（单侧 0.25/0.75/1.4m）且 instanceColor
 * 乘屋面纹理后明度差被压缩，图上读作一整块托盘。现单侧
 * 台阶 0.6/1.5/2.6m、高差顶面 0.55/0.22/0.06、明度
 * 暖白 1.45 → 中灰 0.60 → 深绿 0.20，梯度图上可分。 */
export const BUILDING_BASE_TIERS = Object.freeze([
  { expand: 1.2, topY: 0.55, rgb: [1.45, 1.38, 1.22] },  // 勒脚暖白
  { expand: 3.0, topY: 0.22, rgb: [0.74, 0.78, 0.82] },  // 步道板中灰
  // R15 草地平板：外层绿化板拆出 roofs 合批，改独立平面批
  // （世界草纹 + 边缘 alpha 羽化，见 applyFeatheredGrassPlate）；
  // rgb 为板面色对齐地面橄榄 groundBase 0x6b7257 的归一值
  // （草纹调制后与周边地面同色系），expand/topY 沿 R14 口径。
  { expand: 4.6, topY: 0.03, rgb: [0.49, 0.54, 0.41] },  // 绿化板橄榄（对齐地面）
]);
/* R17 草板色拉近：0x8a9774 经草纹调制（strength 0.8，混合
 * 因子约 0.73/0.78/0.72）后约 (0.39,0.46,0.33)，与地面
 * 基底 groundBase (0.42,0.45,0.34) 逐通道差 ≤0.03，分区
 * 边界靠宽羽化过渡而非色差读出（R16 色 0x7d8a68 在
 * strength 0.8 下偏暗约 0.06）。 */
export const BUILDING_GRASS_PLATE_COLOR = 0x8a9774;
import { disposeOwned, tagSharedAsset } from '../core/AssetFactory.js';

const SPACING = { high: 55, medium: 80, low: 120 };
// 楼体完整落在路肩外的草地上，并给行道树/人行空间留出视觉缓冲。
const SETBACK = 32;
// 楼体及裙楼到路面边线的最短净距（含路肩、人行道、绿化带安全余量）。
// 任何建筑四角或中心若落进该范围内一律丢弃，防止楼直接盖在路面上。
const MIN_ROAD_SIDEWALK_CLEARANCE_M = 3.2;
// 道路占用空间哈希的格子尺寸：比路宽大，保证只查附近格子。
const OCCUPANCY_CELL_M = 80;
// 建筑间去重的格子尺寸：建筑间距 ~55m、足迹 ~15m，用 15m 细格区分。
const PLACE_CELL_M = 15;

/* ── 三排纵深天际线 ─────────────────────────────────────────────
 * 真实城市天际线的"剪影感"来自多层纵深：近排沿路楼 + 中排 + 远排高层。
 * 用三排 InstancedMesh（合并进同一批），每排 offset 递增、高度递增、
 * 饱和度递减（远景被雾冲淡、强调剪影），一处生成、一处组成 draw call，
 * 不增加渲染层复杂度。 */
const LAYERS = [
  { offsetMul: 1.0, hMin: 18, hMax: 60, spacingMul: 1.0, sat: 1.0 },  // 近排
  { offsetMul: 2.6, hMin: 40, hMax: 110, spacingMul: 0.8, sat: 0.72 }, // 中排高层
  { offsetMul: 5.0, hMin: 70, hMax: 180, spacingMul: 0.6, sat: 0.5 }, // 远景摩天楼剪影
];

/* 城市建筑 glTF 资产（Quaternius Downtown City MegaKit, CC0）。
 * 模型缺失时回退到程序化 Box 楼体（原实现），保证无外网资产行为不变。
 * glTF 建筑尺寸/朝向各异，摆放前按目标高度归一化缩放。 */
const CITY_BUILDING_NAMES = ['city_a', 'city_b', 'city_c'];
export const CITY_MODEL_BUDGET = Object.freeze({
  high: 18,
  medium: 8,
  low: 0,
});

/** Place each building on the sampled road elevation with its facade facing
 * the road centerline. Exported as a pure geometry contract for regression
 * tests; callers add their own height and footprint dimensions. */
export function cityBuildingPose(px, py, pz, nx, nz, offset, side) {
  return {
    x: px + nx * offset * side,
    y: py,
    z: pz + nz * offset * side,
    rotation: directionToRotationY(-nx * side, -nz * side),
  };
}

/**
 * 程序化立面纹理（委托 ProceduralMaterials 三变体，世界米制采样）。
 * 保留旧导出名供既有调用/测试；variant 0 玻璃幕墙 / 1 混凝土框架 / 2 暖砖。
 */
export function _makeFacadeTexture(variant = 0) {
  return makeFacadeTexture(variant);
}

function facadeMaterial(variant, tint = 0xffffff) {
  const mat = new THREE.MeshStandardMaterial({
    color: tint, roughness: variant === 0 ? 0.42 : 0.78,
    metalness: variant === 0 ? 0.18 : 0.04, map: makeFacadeTexture(variant),
  });
  return applyWorldFacade(mat, { tileM: 12, roofTexture: makeRoofTexture() });
}

function roofMaterial() {
  const mat = new THREE.MeshStandardMaterial({
    color: 0xffffff, roughness: 0.92, metalness: 0.02, map: makeRoofTexture(),
  });
  return applyWorldFacade(mat, { tileM: 12, roofTexture: makeRoofTexture() });
}

function storefrontMaterial() {
  const mat = new THREE.MeshStandardMaterial({
    color: 0xffffff, roughness: 0.5, metalness: 0.1, map: makeStorefrontTexture(),
  });
  // R11 裙楼大 tile：横向 36m 门距恒定（见 ProceduralMaterials）
  return applyWorldFacade(mat, {
    tileM: STOREFRONT_TILE_M, tileMY: STOREFRONT_TILE_Y_M,
    roofTexture: makeRoofTexture(),
  });
}

/** 轮廓的世界 AABB（THREE 坐标：x=ENU 东，y=上，z=-ENU 北）。 */
function footprintBox(fp, h) {
  let minX = Infinity, maxX = -Infinity, minZ = Infinity, maxZ = -Infinity;
  for (const p of fp) {
    const x = p[0], z = -p[1];
    if (x < minX) minX = x;
    if (x > maxX) maxX = x;
    if (z < minZ) minZ = z;
    if (z > maxZ) maxZ = z;
  }
  return { minX, maxX, minY: 0, maxY: h, minZ, maxZ };
}

/** 几何体的局部包围盒（纯数值计算，避免依赖不同 three 版本的包围盒 API）。 */
function geometryLocalBounds(geo) {
  const pos = geo && geo.attributes && geo.attributes.position;
  if (!pos || typeof pos.getX !== 'function') return null;
  const count = Number(pos.count);
  if (!Number.isFinite(count) || count <= 0) return null;
  let minX = Infinity, minY = Infinity, minZ = Infinity;
  let maxX = -Infinity, maxY = -Infinity, maxZ = -Infinity;
  for (let i = 0; i < count; i++) {
    const x = pos.getX(i), y = pos.getY(i), z = pos.getZ(i);
    if (!Number.isFinite(x) || !Number.isFinite(y) || !Number.isFinite(z)) continue;
    if (x < minX) minX = x;
    if (x > maxX) maxX = x;
    if (y < minY) minY = y;
    if (y > maxY) maxY = y;
    if (z < minZ) minZ = z;
    if (z > maxZ) maxZ = z;
  }
  if (minX === Infinity) return null;
  return { minX, minY, minZ, maxX, maxY, maxZ };
}

/** 用 4×4 矩阵（three 的列主序 elements）变换局部包围盒 → 世界 AABB。 */
function transformBounds(local, elements) {
  if (!local || !elements) return null;
  let minX = Infinity, minY = Infinity, minZ = Infinity;
  let maxX = -Infinity, maxY = -Infinity, maxZ = -Infinity;
  for (let c = 0; c < 8; c++) {
    const lx = (c & 1) ? local.maxX : local.minX;
    const ly = (c & 2) ? local.maxY : local.minY;
    const lz = (c & 4) ? local.maxZ : local.minZ;
    const wx = elements[0] * lx + elements[4] * ly + elements[8] * lz + elements[12];
    const wy = elements[1] * lx + elements[5] * ly + elements[9] * lz + elements[13];
    const wz = elements[2] * lx + elements[6] * ly + elements[10] * lz + elements[14];
    if (!Number.isFinite(wx) || !Number.isFinite(wy) || !Number.isFinite(wz)) continue;
    if (wx < minX) minX = wx;
    if (wx > maxX) maxX = wx;
    if (wy < minY) minY = wy;
    if (wy > maxY) maxY = wy;
    if (wz < minZ) minZ = wz;
    if (wz > maxZ) maxZ = wz;
  }
  if (minX === Infinity) return null;
  return { minX, maxX, minY, maxY, minZ, maxZ };
}

export function createBuildingView(scene) {
  const group = new THREE.Group();
  scene.add(group);

  /* ── 相机避障用的建筑包围盒 ────────────────────────────────────────────
   * orbit 相机落进楼体内部时要能自动外推，所以要暴露"实际渲染出来的建筑部件"
   * 的世界 AABB（裙楼比塔楼 footprint 大，不能只给塔楼）。
   *  - 程序化楼体：InstancedMesh 逐实例取矩阵 + 几何包围盒 → 真实世界 AABB；
   *  - OSM 真实建筑：几何已合并成 3 个 mesh（合并包围盒对避障没有意义），
   *    逐栋按实际渲染的轮廓 + 高度计算。
   * 没建出任何建筑时返回空数组。 */
  const obstacleBoxes = [];

  /** 采集一个 InstancedMesh 的逐实例世界 AABB。 */
  function collectInstancedBoxes(mesh) {
    if (!mesh || !mesh.geometry || !mesh.isInstancedMesh) return;
    const local = geometryLocalBounds(mesh.geometry);
    if (!local) return;
    const m = new THREE.Matrix4();
    for (let i = 0; i < mesh.count; i++) {
      let box = null;
      try {
        mesh.getMatrixAt(i, m);
        box = transformBounds(local, m.elements);
      } catch (err) {
        return;
      }
      if (box) obstacleBoxes.push(box);
    }
  }

  /** 遍历已渲染的实体部件，收集世界 AABB（基座是地面薄板，不算障碍）。 */
  function collectSceneBoxes() {
    if (typeof group.traverse !== 'function') return;
    group.traverse((obj) => {
      if (!obj || !obj.isMesh) return;
      const ud = obj.userData || {};
      if (ud.groundPad || ud.skipObstacle) return;
      if (obj.isInstancedMesh) { collectInstancedBoxes(obj); return; }
      const local = geometryLocalBounds(obj.geometry);
      if (!local) return;
      if (typeof obj.updateMatrixWorld === 'function') obj.updateMatrixWorld();
      const mw = obj.matrixWorld;
      if (!mw || !mw.elements) return;
      const box = transformBounds(local, mw.elements);
      if (box) obstacleBoxes.push(box);
    });
  }

  function clear() {
    obstacleBoxes.length = 0;
    // R3 统一 disposeOwned：城市 glTF 克隆几何为缓存共享资产，先打
    // sharedAsset 标记再统一释放（自有立面/裙楼/屋面材质与 InstancedMesh
    // 必释放，共享几何/纹理不释放），不再手写一套所有权逻辑。
    group.traverse((node) => {
      if (node.userData && node.userData.cityAsset) {
        node.traverse((n) => { if (n.geometry) tagSharedAsset(n.geometry); });
      }
    });
    disposeOwned(group);
    while (group.children.length) group.remove(group.children[0]);
  }

  /** 把一个城市建筑 glTF 克隆按目标高度与用地包络居中归一化后放到指定位置。
   *  返回 true 表示已用真实模型，false 表示该资产缺失（调用方回退 Box）。 */
  function placeCityModel(name, slot, tier) {
    const model = getCityModel(name);
    if (!model) return false;
    model.position.set(0, 0, 0);
    model.rotation.set(0, 0, 0);
    model.scale.set(1, 1, 1);
    model.updateMatrixWorld(true);
    // 归一化：先在局部空间按目标尺寸缩放并把 XZ 包围盒中心对齐原点、底部贴地，
    // 再通过 pivot 旋转落位，彻底消除离线 glTF 原点偏心导致的“楼探上路面”。
    const box = new THREE.Box3().setFromObject(model);
    const srcX = Math.max(box.max.x - box.min.x, 1e-3);
    const srcH = Math.max(box.max.y - box.min.y, 1e-6);
    const srcZ = Math.max(box.max.z - box.min.z, 1e-3);
    const targetH = Number(slot.height) > 0 ? Number(slot.height) : 20;
    const maxDepth = Math.max(Number(slot.depth) || 12, 4);
    const maxWidth = Math.max(Number(slot.width) || 14, 4);
    const scaleY = targetH / srcH;
    const scaleXZ = Math.min(scaleY, maxDepth / srcX, maxWidth / srcZ);
    model.scale.set(scaleXZ, Math.min(scaleY, scaleXZ * 2.4), scaleXZ);
    model.updateMatrixWorld(true);
    const scaledBox = new THREE.Box3().setFromObject(model);
    const centerX = (scaledBox.min.x + scaledBox.max.x) * 0.5;
    const centerZ = (scaledBox.min.z + scaledBox.max.z) * 0.5;
    model.position.set(-centerX, -scaledBox.min.y, -centerZ);

    const pivot = new THREE.Group();
    pivot.position.set(slot.x, slot.y, slot.z);
    pivot.rotation.y = slot.rotation;
    pivot.add(model);
    pivot.traverse((child) => {
      if (!child.isMesh) return;
      child.castShadow = tier === 'high';
      child.receiveShadow = false;
      child.frustumCulled = true;
    });
    pivot.updateMatrixWorld(true);
    pivot.matrixAutoUpdate = false;
    pivot.userData.cityAsset = true;
    group.add(pivot);
    return true;
  }

  let cityLoadStarted = false;
  let lastRoadNetwork = null;
  let lastStore = null;

  function build(roadNetwork, store = {}) {
    const tier = store.perfTier || 'low';
    const cityBudget = CITY_MODEL_BUDGET[tier] || 0;
    /* 首次 build 时启动城市模型加载（fire-and-forget）。加载完成后若
     * 路网未变则重建一次以切换到 glTF 建筑；低档位不下载真实模型。 */
    if (!cityLoadStarted && cityBudget > 0) {
      cityLoadStarted = true;
      lastRoadNetwork = roadNetwork;
      lastStore = store;
      initCityModelCache().then(function() {
        if (lastRoadNetwork) build(lastRoadNetwork, lastStore || {});
      });
    } else {
      lastRoadNetwork = roadNetwork;
      lastStore = store;
    }
    clear();
    if (!roadNetwork || !Array.isArray(roadNetwork.edges)) return;

    /* ── OSM 真实建筑（单源真相）──
     * roadNetwork.buildings[] = {id, footprint:[[x,y]...], x, y, rotation, height, mesh?}
     * footprint/xy 为 ENU 米。THREE 坐标约定：x=ENU.x, z=-ENU.y（见 cityBuildingPose）。
     * 用 THREE.Shape + ExtrudeGeometry 按轮廓挤出到 height；footprint 已是绝对世界
     * 坐标，挤出后绕 X 轴 -90° 使挤出方向（原 +Z）变为 +Y（向上）。mesh 字段若由
     * osm2world 生成则优先用真实贴图模型，否则用程序化窗格材质盒体。 */
    const realBuildings = Array.isArray(roadNetwork.buildings) ? roadNetwork.buildings : [];
    if (realBuildings.length) {
      const facade = facadeMaterial(0);
      const buildingGeos = [];
      for (const b of realBuildings) {
        const fp = Array.isArray(b.footprint) ? b.footprint : null;
        if (!fp || fp.length < 3) continue;
        const h = Number(b.height) > 0 ? Number(b.height) : 12;
        const shape = new THREE.Shape();
        for (let i = 0; i < fp.length; i++) {
          const wx = fp[i][0], wy = fp[i][1];
          if (i === 0) shape.moveTo(wx, wy); else shape.lineTo(wx, wy);
        }
        shape.closePath();
        const geo = new THREE.ExtrudeGeometry(shape, { depth: h, bevelEnabled: false });
        geo.rotateX(-Math.PI / 2);  // 挤出方向 +Z → +Y（向上），footprint 已是世界坐标
        buildingGeos.push(geo);
        /* 相机避障用：逐栋世界 AABB（合并 mesh 的包围盒对避障没有意义）。 */
        obstacleBoxes.push(footprintBox(fp, h));
      }
      if (buildingGeos.length > 0) {
        const merged = mergeGeometries(buildingGeos);
        const mesh = new THREE.Mesh(merged, facade);
        mesh.castShadow = tier === 'high';
        mesh.receiveShadow = tier === 'high';
        mesh.frustumCulled = true;
        mesh.userData.skipObstacle = true;   // 已按栋记入 obstacleBoxes
        group.add(mesh);
        for (const g of buildingGeos) g.dispose();
        collectSceneBoxes();
        console.log('[vis] rendered ' + buildingGeos.length + ' OSM buildings (merged into 1 draw call)');
        return;  // 真实建筑已合并渲染，跳过程序化天际线
      }
    }

    /* 若 WorldEngine 提供程序化天际线且当前路网无 OSM 建筑 → 消费权威编译槽位 */
    const wl = store && store.worldLayout;
    const slots = [];
    if (wl && wl.buildings_source === 'world_engine' && Array.isArray(wl.buildings)) {
      for (const b of wl.buildings) {
        const [tx, ty, tz] = worldToThree(b.x || 0, b.y || 0, b.z || 0);
        slots.push({
          x: tx,
          y: ty,
          z: tz,
          // 下方盒体与裙楼约定局部 X 为垂直道路的 depth、局部 Z 为顺路 width；
          // 旋转 (heading + π/2) 使顺路方向对齐局部 Z，避免横宽竖窄反插侵占路面。
          rotation: headingToRotationY((Number(b.heading) || 0) + Math.PI * 0.5),
          height: Number(b.height) || 20,
          width: Number(b.width) || 14,
          depth: Number(b.depth) || 12,
          seed: Number(b.seed) || 0.5,
          layer: Number(b.layer) || 0,
        });
      }
    } else {
    /* 无 OSM 建筑数据（旧地图/非 OSM 场景）→ 程序化道路两侧天际线（原实现）。 */
    const spacing = SPACING[tier] || SPACING.high;

    // ── 道路占用空间哈希（线段粒度）：把每条路的中心线折线切成小段，
    //  每段按所在格子索引。建筑候选点到最近路段的垂距 < ROAD_OCCUPANCY_M
    //  即视为"落在路上"，丢弃。这样对任意网格间距都通用，且不会误伤
    //  正常路侧建筑（只挡真正盖在路面/路侧设施上的 slot）。
    const occGrid = new Map();   // "col,row" -> [{x0,y0,x1,y1}, ...]
    function occCell(x, y) {
      const col = Math.floor(x / OCCUPANCY_CELL_M);
      const row = Math.floor(y / OCCUPANCY_CELL_M);
      return col + ',' + row;
    }
    function occAddSegment(x0, y0, x1, y1, hw, z0 = 0, z1 = 0, bridge = false) {
      const seg = { x0, y0, x1, y1, hw, z0, z1, bridge };
      const key0 = occCell(x0, y0);
      const key1 = occCell(x1, y1);
      if (!occGrid.has(key0)) occGrid.set(key0, []);
      occGrid.get(key0).push(seg);
      if (key1 !== key0) {
        if (!occGrid.has(key1)) occGrid.set(key1, []);
        occGrid.get(key1).push(seg);
      }
    }
    for (const edge of roadNetwork.edges) {
      const raw = Array.isArray(edge.nodes) ? edge.nodes : [];
      if (raw.length < 2) continue;
      const edgeHw = ((edge.lanes || 2) * (edge.lane_width || LANE_WIDTH)) * 0.5;
      /* 桥面走廊必须进占用表：旧实现把 bridge/viaduct 高架段整段跳过，
       * 地面高楼生成时对上方桥面完全无感，主线拉长后楼体直接穿桥面。
       * 是否避让由 footprintClearsRoad 按楼体竖向区间判定（够得着桥面
       * 才让，真正桥下低楼放行），这里只负责把走廊登记全。 */
      // ENU 坐标下切分中心线折线
      const pts = raw.map(n => Array.isArray(n)
        ? [n[0] || 0, n[1] || 0, n[2] || 0]
        : [n.x || 0, n.y || 0, n.z || 0]);
      for (let i = 1; i < pts.length; i++) {
        const a = pts[i - 1], b = pts[i];
        // 长段按 OCCUPANCY_CELL_M 分段，保证落在所有经过的格子
        const len = Math.hypot(b[0] - a[0], b[1] - a[1]);
        const steps = Math.max(1, Math.ceil(len / OCCUPANCY_CELL_M));
        for (let s = 0; s < steps; s++) {
          const t0 = s / steps, t1 = (s + 1) / steps;
          const x0 = a[0] + (b[0] - a[0]) * t0, y0 = a[1] + (b[1] - a[1]) * t0;
          const x1 = a[0] + (b[0] - a[0]) * t1, y1 = a[1] + (b[1] - a[1]) * t1;
          occAddSegment(x0, y0, x1, y1, edgeHw,
            a[2] + (b[2] - a[2]) * t0, a[2] + (b[2] - a[2]) * t1,
            edge.bridge === true);
          if (edge.type === EDGE_TYPE.GARAGE_HALL) {
            const [nx, nz] = tangentToNormal(b[0] - a[0], -(b[1] - a[1]));
            const nyEnu = -nz;
            occAddSegment(x0 + nx * 12.0, y0 + nyEnu * 12.0, x1 + nx * 12.0, y1 + nyEnu * 12.0, edgeHw);
            occAddSegment(x0 - nx * 12.0, y0 - nyEnu * 12.0, x1 - nx * 12.0, y1 - nyEnu * 12.0, edgeHw);
          }
        }
      }
    }
    /** 点到最近路面边线净距（<0 表示侵入车道/路侧净空）。
     *  baseY/topY 为楼体竖向区间：非桥面路段水平走廊一律计入；桥面
     *  路段仅当楼顶够得着桥面（楼顶 > 桥面高程-2.5，梁高 2.0+净空）
     *  且楼基不高于桥面+3 时计入，真正从桥下穿过的低楼不误杀。 */
    function roadEdgeClearance(px, py, baseY = 0, topY = Infinity) {
      const key = occCell(px, py);
      const [c0, r0] = key.split(',').map(Number);
      let best = Infinity;
      for (let dc = -1; dc <= 1; dc++) {
        for (let dr = -1; dr <= 1; dr++) {
          const segs = occGrid.get((c0 + dc) + ',' + (r0 + dr));
          if (!segs) continue;
          for (const s of segs) {
            const dx = s.x1 - s.x0, dy = s.y1 - s.y0;
            const len2 = dx * dx + dy * dy || 1e-9;
            const t = Math.max(0, Math.min(1, ((px - s.x0) * dx + (py - s.y0) * dy) / len2));
            if (s.bridge) {
              const segZ = (s.z0 || 0) + ((s.z1 || 0) - (s.z0 || 0)) * t;
              if (!(topY > segZ - 2.5 && baseY <= segZ + 3.0)) continue;
            }
            const cx = s.x0 + dx * t, cy = s.y0 + dy * t;
            const d = Math.hypot(px - cx, py - cy) - (s.hw || 3.5);
            if (d < best) best = d;
          }
        }
      }
      return best;
    }
    function footprintClearsRoad(enuX, enuY, nx, nz, w, d, h, baseY = 0) {
      const podiumMul = h > 28 ? 1.35 : 1.0;
      const hwAcross = 0.5 * d * podiumMul;
      const hwAlong = 0.5 * w * podiumMul;
      // Three normal (nx, nz) -> ENU across (nx, -nz), ENU along (nz, nx)
      const ax = nx, ay = -nz;
      const tx = nz, ty = nx;
      const samples = [
        [0, 0],
        [hwAcross, hwAlong], [hwAcross, -hwAlong],
        [-hwAcross, hwAlong], [-hwAcross, -hwAlong],
        [hwAcross, 0], [-hwAcross, 0],
        [0, hwAlong], [0, -hwAlong],
      ];
      for (const [da, dt] of samples) {
        const sx = enuX + ax * da + tx * dt;
        const sy = enuY + ay * da + ty * dt;
        if (roadEdgeClearance(sx, sy, baseY, baseY + h) < MIN_ROAD_SIDEWALK_CLEARANCE_M) return false;
      }
      return true;
    }

    // ── 建筑间去重：同一格内已有建筑则跳过，防止相邻道路的纵深排
    //  在街区中间互相重叠（如 A 路 mid 层 x=101 与 B 路 mid 层 x=99）。──
    const placedGrid = new Map();   // "col,row" -> count
    function tryPlace(enuX, enuY, halfDiag) {
      const c0 = Math.floor((enuX - halfDiag) / PLACE_CELL_M);
      const c1 = Math.ceil((enuX + halfDiag) / PLACE_CELL_M);
      const r0 = Math.floor((enuY - halfDiag) / PLACE_CELL_M);
      const r1 = Math.ceil((enuY + halfDiag) / PLACE_CELL_M);
      for (let c = c0; c <= c1; c++) {
        for (let r = r0; r <= r1; r++) {
          if (placedGrid.has(c + ',' + r)) return false;
        }
      }
      for (let c = c0; c <= c1; c++) {
        for (let r = r0; r <= r1; r++) {
          placedGrid.set(c + ',' + r, true);
        }
      }
      return true;
    }

    for (const edge of roadNetwork.edges) {
      if (edge.type === EDGE_TYPE.VIADUCT_HIGHWAY ||
          edge.name === EDGE_TYPE.VIADUCT_HIGHWAY ||
          isGarageOrRampEdge(edge)) continue;
      const raw = Array.isArray(edge.nodes) ? edge.nodes : [];
      if (raw.length < 2) continue;
      const nodes = raw.map((n) => Array.isArray(n) ? n : [n.x || 0, n.y || 0, n.z || 0]);
      const points = sampleEdgeNodes(nodes, 18);
      const lanes = edge.lanes || 2;
      const laneWidth = edge.lane_width || LANE_WIDTH;
      const baseOffset = lanes * laneWidth / 2 + SETBACK;

      for (let li = 0; li < LAYERS.length; li++) {
        const layer = LAYERS[li];
        const offset = baseOffset * layer.offsetMul;
        const layerSpacing = spacing * layer.spacingMul;

        let distance = 0;
        for (let i = 3; i < points.length; i += 3) {
          const px = points[i], py = points[i + 1], pz = points[i + 2];
          const prevX = points[i - 3], prevZ = points[i - 1];
          const segment = Math.hypot(px - prevX, pz - prevZ);
          distance += segment;
          if (distance < layerSpacing) continue;
          distance = 0;
          const [nx, nz] = tangentToNormal(px - prevX, pz - prevZ);
          const hash = Math.abs(Math.trunc(px * 17 + pz * 31 + li * 997)) % 997;
          const seed = hash / 997;
          const height = layer.hMin + seed * (layer.hMax - layer.hMin);
          const width = (12 + seed * 8) * (li === 0 ? 1 : 0.8);
          const depth = (10 + (1 - seed) * 8) * (li === 0 ? 1 : 0.8);
          for (const side of [-1, 1]) {
            const pose = cityBuildingPose(px, py, pz, nx, nz, offset, side);
            // 建筑落点（THREE 坐标）→ ENU 坐标，按旋转角检查 1.35x 裙楼四角与路面边线净距，
            // 防止楼体或裙楼角探出盖在路面上。
            const enuX = pose.x;                 // THREE.x = ENU.x
            const enuY = -pose.z;                // THREE.z = -ENU.y(north)
            if (!footprintClearsRoad(enuX, enuY, nx, nz, width, depth, height, pose.y)) continue;
            // 与已放建筑去重（按足迹半对角占一格），避免街区中间叠楼
            if (!tryPlace(enuX, enuY, Math.hypot(width, depth) * 0.5)) continue;
            slots.push({
              ...pose,
              height, width, depth, seed,
              layer: li,
            });
          }
        }
      }
    }
    }
    if (!slots.length) return;

    /* 真实建筑只放在近景且受性能档预算限制。每栋 Downtown 建筑有
     * 12~13 个材质 primitive，不能像盒体一样为每个 slot 克隆；剩余
     * 位置统一进入下方 InstancedMesh，保持中远景的低 draw call。 */
    const useCity = CITY_BUILDING_NAMES.some((n) => getCityModel(n) !== null);
    const realModelBudget = useCity ? cityBudget : 0;
    let cityPlaced = 0;
    const boxSlots = [];
    for (const slot of slots) {
      const useRealModel = slot.layer === 0 && cityPlaced < realModelBudget;
      if (useRealModel) {
        const name = CITY_BUILDING_NAMES[Math.floor(slot.seed * CITY_BUILDING_NAMES.length) % CITY_BUILDING_NAMES.length];
        if (placeCityModel(name, slot, tier)) {
          cityPlaced++;
          continue;
        }
      }
      boxSlots.push(slot);
    }

    const facadeMats = [facadeMaterial(0), facadeMaterial(1), facadeMaterial(2)];
    const podiumMat = storefrontMaterial();
    const roof = roofMaterial();
    // 远景排：低饱和立面（仍有真实窗格尺度，不再是纯色剪影块）
    const farFacade = facadeMaterial(1, 0xaeb8c2);
    const farRoof = roof;

    const nearMid = boxSlots.filter((s) => s.layer < 2);
    const far = boxSlots.filter((s) => s.layer >= 2);

    const bodyGeo = new THREE.BoxGeometry(1, 1, 1);
    const roofGeo = new THREE.BoxGeometry(1, 1, 1);
    const dummy = new THREE.Object3D();
    const buildBatch = function(slotList, facadeMat, roofMat, podiumFacadeMat = null, isNear = false) {
      if (!slotList.length) return;
      /* R7 落地基础：旧版仅 >28m 有裙楼，中低层楼体窗格直达地面、
       * 无基础/铺装/接触层，读作浮空楼板（tl-front 棕楼、etc 裙楼
       * 底带悬空感）。现近/中排全部裙楼（>14m），且每栋基础台座+
       * 外铺装板并入 roofs 批（同几何同材质，不增 draw call）。 */
      const tallSlots = slotList.filter(s => s.height > (isNear ? 14 : 28));

      const bodies = new THREE.InstancedMesh(bodyGeo, facadeMat, slotList.length);
      // 屋顶女儿墙 + 机房 + 基础台座 + 铺装板同批（索引：女儿墙/机房/台座/铺装）
      // R15 绿化板拆出独立羽化批（全场 1 draw，见 buildGrassPlates），
      // roofs 只剩勒脚 + 步道板两级（实例布局 N + tall + 2N）
      const roofs = new THREE.InstancedMesh(roofGeo, roofMat,
        slotList.length + tallSlots.length + slotList.length * 2);

      let podiums = null;
      if (tallSlots.length > 0) {
        podiums = new THREE.InstancedMesh(bodyGeo, podiumFacadeMat || facadeMat, tallSlots.length);
      }

      let tallIdx = 0;
      const tintColor = new THREE.Color();

      slotList.forEach((slot, i) => {
        /* R8 台座托盘过渡：旧版铺装板四边悬挑 +3.2m、高 0.12 浮在
         * 草地上读作托盘。改三级台阶收边：绿化收边板（+2.0m、
         * 贴地 0.05、instanceColor 染绿融草地）→ 铺装步道板
         * （+1.1m、顶面与人行道同高 0.09，步道连接感）→ 勒脚
         * （+0.5m），悬挑逐级收小。 */
        const baseMul = slot.height > 14 ? 1.16 : 1.0;
        const roofBase = slotList.length + tallSlots.length;
        dummy.rotation.set(0, slot.rotation, 0);
        /* R10 台座梯度图上可分：三级高差与明度差同时拉开——
         * 勒脚暖白高 0.9（顶 +0.55）→ 步道板中灰顶 +0.16 →
         * 绿化收边深绿顶 +0.05 且外扩更宽；R9 三级明度接近、
         * 步道/绿化同高，图上读作一整块灰托盘。 */
        /* R11 台座梯度可分：外扩/顶高/明度走 BUILDING_BASE_TIERS
         * （单侧台阶 0.6/1.5/2.6m），不再窄边同灰托盘。 */
        const tierH = [0.9, 0.32]; // R15 第三级绿化板走独立羽化平面批
        for (let ti = 0; ti < 2; ti++) {
          const tier = BUILDING_BASE_TIERS[ti];
          dummy.position.set(slot.x, slot.y + tier.topY - tierH[ti] / 2, slot.z);
          dummy.scale.set(
            slot.depth * baseMul + tier.expand, tierH[ti],
            slot.width * baseMul + tier.expand);
          dummy.updateMatrix();
          roofs.setMatrixAt(roofBase + slotList.length * ti + i, dummy.matrix);
          roofs.setColorAt(roofBase + slotList.length * ti + i,
            tintColor.setRGB(tier.rgb[0], tier.rgb[1], tier.rgb[2]));
        }
        // 株间色调漂移：同变体楼也不整排同脸（instanceColor 乘子）
        const seedV = slot.seed != null ? slot.seed : 0.5;
        tintColor.setRGB(0.86 + seedV * 0.18, 0.88 + seedV * 0.14, 0.92 + (1 - seedV) * 0.12);
        bodies.setColorAt(i, tintColor);
        if (slot.height > (isNear ? 14 : 28)) {
          const pH = Math.min(5, Math.max(3.2, slot.height * 0.14));
          const tH = slot.height - pH;

          // 裙楼 (Podium 阶梯体量)
          dummy.position.set(slot.x, slot.y + pH / 2 - 0.15, slot.z); // R7 裙楼入台座 0.15m 无缝
          dummy.rotation.set(0, slot.rotation, 0);
          dummy.scale.set(slot.depth * 1.16, pH, slot.width * 1.16);
          dummy.updateMatrix();
          if (podiums) podiums.setMatrixAt(tallIdx, dummy.matrix);

          // 主塔楼 (Tower)
          dummy.position.set(slot.x, slot.y + pH + tH / 2, slot.z);
          dummy.rotation.set(0, slot.rotation, 0);
          dummy.scale.set(slot.depth, tH, slot.width);
          dummy.updateMatrix();
          bodies.setMatrixAt(i, dummy.matrix);

          // 屋顶机房盒体 (Mechanical Penthouse)
          dummy.position.set(slot.x, slot.y + slot.height + 1.2, slot.z);
          dummy.scale.set(slot.depth * 0.45, 2.4, slot.width * 0.45);
          dummy.updateMatrix();
          roofs.setMatrixAt(slotList.length + tallIdx, dummy.matrix);

          // 屋顶女儿墙
          dummy.position.set(slot.x, slot.y + slot.height + 0.3, slot.z);
          dummy.scale.set(slot.depth * 0.85, 0.6, slot.width * 0.85);
          dummy.updateMatrix();
          roofs.setMatrixAt(i, dummy.matrix);

          tallIdx++;
        } else {
          dummy.position.set(slot.x, slot.y + slot.height / 2, slot.z);
          dummy.rotation.set(0, slot.rotation, 0);
          dummy.scale.set(slot.depth, slot.height, slot.width);
          dummy.updateMatrix();
          bodies.setMatrixAt(i, dummy.matrix);

          dummy.position.set(slot.x, slot.y + slot.height + 0.5, slot.z);
          dummy.scale.set(slot.depth * 0.72, 1, slot.width * 0.72);
          dummy.updateMatrix();
          roofs.setMatrixAt(i, dummy.matrix);
        }
      });

      // R8 roofs instanceColor 全量赋值（setColorAt 建缓冲后未赋值实例为黑）
      for (let ri = 0; ri < slotList.length + tallSlots.length; ri++) {
        roofs.setColorAt(ri, tintColor.setRGB(1, 1, 1));
      }
      bodies.instanceMatrix.needsUpdate = true;
      if (bodies.instanceColor) bodies.instanceColor.needsUpdate = true;
      roofs.instanceMatrix.needsUpdate = true;
      if (roofs.instanceColor) roofs.instanceColor.needsUpdate = true;
      // 显式 isNear（R2）：旧引用比较 slotList===nearMid 因 filter 后恒假，
       // 近景楼 castShadow 静默全关。
      bodies.castShadow = isNear && tier === 'high';
      bodies.receiveShadow = true;
      // R3 roofs 与 bodies/podiums 同口径（旧版 roofs 恒 false，近景
      // 屋顶机房/女儿墙不投阴影与楼体不一致）；name 供测试按近/远批次断言。
      roofs.castShadow = bodies.castShadow;
      roofs.receiveShadow = true;
      const batchTag = isNear ? 'near' : 'far';
      bodies.name = 'building-bodies-' + batchTag;
      roofs.name = 'building-roofs-' + batchTag;
      group.add(bodies, roofs);

      if (podiums) {
        podiums.instanceMatrix.needsUpdate = true;
        podiums.castShadow = bodies.castShadow;
        podiums.receiveShadow = true;
        podiums.name = 'building-podiums-' + (isNear ? 'near' : 'far');
        group.add(podiums);
      }
    };
    for (let variant = 0; variant < facadeMats.length; variant++) {
      buildBatch(
        nearMid.filter((slot) => facadeVariantForSeed(slot.seed) === variant),
        facadeMats[variant], roof, podiumMat, true,
      );
    }
    buildBatch(far, farFacade, farRoof, null, false);
    /* R15 草地平板独立批：全场 boxSlots 一批 InstancedMesh 平面
     * （+1 draw，预算内），世界草纹 + 边缘 alpha 羽化 + 色对齐
     * 地面橄榄。transparent + depthWrite 关 + renderOrder 1，
     * 羽化边透出地面而非硬直角；receiveShadow 保楼影落草面。 */
    if (boxSlots.length) {
      const tier2 = BUILDING_BASE_TIERS[2];
      const plateGeo = new THREE.PlaneGeometry(1, 1);
      plateGeo.rotateX(-Math.PI / 2);
      const plateMat = new THREE.MeshStandardMaterial({
        color: BUILDING_GRASS_PLATE_COLOR, roughness: 1.0, metalness: 0,
        transparent: true, depthWrite: false,
        polygonOffset: true, polygonOffsetFactor: -1, polygonOffsetUnits: -2,
      });
      // R17 草面分区噪声扭曲+宽羽化：feather 0.20→0.34，
      // 边缘距离两档值噪声扭曲（applyFeatheredGrassPlate），
      // 分区与地面宽渐变过渡、无几何直边
      applyFeatheredGrassPlate(plateMat, makeGrassTexture(),
        // R18 草纹降权 0.8→0.62，同档世界颗粒主导跨缝连续
        { tileM: 3.5, strength: 0.62, feather: 0.34 });
      const plates = new THREE.InstancedMesh(plateGeo, plateMat, boxSlots.length);
      plates.userData.groundPad = true;   // 地面薄板，不是相机障碍
      plates.name = 'building-grass-plate';
      boxSlots.forEach((slot, i) => {
        const baseMul = slot.height > 14 ? 1.16 : 1.0;
        dummy.rotation.set(0, slot.rotation, 0);
        dummy.position.set(slot.x, slot.y + tier2.topY + 0.005, slot.z);
        dummy.scale.set(
          slot.depth * baseMul + tier2.expand, 1,
          slot.width * baseMul + tier2.expand);
        dummy.updateMatrix();
        plates.setMatrixAt(i, dummy.matrix);
      });
      plates.instanceMatrix.needsUpdate = true;
      plates.receiveShadow = true;
      plates.renderOrder = 1;
      group.add(plates);
    }
    // 高层航空障碍红灯：全场合并一个 InstancedMesh
    const veryTall = boxSlots.filter((slot) => slot.height > 50);
    if (veryTall.length) {
      const redLights = new THREE.InstancedMesh(
        new THREE.BoxGeometry(0.5, 0.5, 0.5),
        new THREE.MeshBasicMaterial({ color: 0xff2222 }),
        veryTall.length,
      );
      veryTall.forEach((slot, i) => {
        dummy.position.set(slot.x, slot.y + slot.height + 2.5, slot.z);
        dummy.rotation.set(0, slot.rotation, 0);
        dummy.scale.set(1, 1, 1);
        dummy.updateMatrix();
        redLights.setMatrixAt(i, dummy.matrix);
      });
      redLights.instanceMatrix.needsUpdate = true;
      group.add(redLights);
    }

    collectSceneBoxes();   // 相机避障：裙楼 / 塔楼 / 屋顶等实体部件的世界 AABB

    if (store && store.layerVisibility) {
      group.visible = store.layerVisibility.buildings !== false;
    }
  }

  function update(store) {
    if (store && store.layerVisibility) {
      group.visible = store.layerVisibility.buildings !== false;
    }
  }

  /**
   * 返回所有已渲染建筑部件（裙楼 + 塔楼 + 任何其它实体部件）在 THREE 世界坐标下的 AABB。
   * 坐标：x = ENU 东，y = 向上，z = -ENU 北（即 three 的 world 坐标）。
   * 必须是**渲染实际用的**实例矩阵算出来的盒子（裙楼比塔楼 footprint 大，别只给 layout 里的塔楼）。
   * 没建出任何建筑时返回空数组。
   */
  function getObstacleBoxes() {
    return obstacleBoxes.slice();
  }

  return { build, clear, update, getGroup: () => group, getObstacleBoxes };
}
