/**
 * BuildingView.js — 道路两侧城市楼群
 *
 * 远景使用 2 个 InstancedMesh（楼体 + 屋顶），近景按预算复用真实
 * Downtown City 建筑；模型缺失时始终回退到程序化楼体。
 */

import { sampleEdgeNodes } from '../math/Curve.js';
import { directionToRotationY, tangentToNormal, worldToThree, headingToRotationY } from '../math/Coord.js';
import { EDGE_TYPE, LANE_WIDTH, isGarageOrRampEdge } from '../core/Constants.js';
import { getCityModel, initCityModelCache } from '../../models.js';
import { mergeGeometries } from '../math/GeometryMerge.js';
import { getStdMaterial } from '../core/AssetFactory.js';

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
 * M5: 升级程序化立面纹理（增加竖向幕墙明框立柱 mullions 与冷暖双色内透窗格层次）
 */
export function _makeFacadeTexture() {
  if (typeof document === 'undefined' || !document.createElement) return null;
  /* 2026-12-09 建模改进：立面贴图从 128x256 提到 256x512，窗格加密到
   * 16x32 格，且每格窗带"上亮下暗"的玻璃反光渐变与窗框内阴影 —— 原版是
   * 纯色块，近景看像贴纸而不是幕墙。 */
  const W = 256, H = 512, CELL = 16;
  const canvas = document.createElement('canvas');
  canvas.width = W;
  canvas.height = H;
  const ctx = canvas.getContext('2d');
  if (!ctx) return null;
  ctx.fillStyle = '#2b3644';
  ctx.fillRect(0, 0, W, H);

  // 竖向幕墙明框立柱 mullions 与横梁（楼层分隔）
  ctx.strokeStyle = '#1b2430';
  ctx.lineWidth = 2;
  for (let x = 0; x <= W; x += CELL) {
    ctx.beginPath();
    ctx.moveTo(x + 0.5, 0);
    ctx.lineTo(x + 0.5, H);
    ctx.stroke();
  }
  for (let y = 0; y <= H; y += CELL) {
    ctx.beginPath();
    ctx.moveTo(0, y + 0.5);
    ctx.lineTo(W, y + 0.5);
    ctx.stroke();
  }
  // 楼层带（每 4 格一条稍亮的腰带，暗示楼层分隔）
  ctx.fillStyle = '#333f4e';
  for (let y = 0; y < H; y += CELL * 4) ctx.fillRect(0, y + CELL - 3, W, 2);

  // 窗格：冷暖双色内透 + 上亮下暗的玻璃反光渐变
  for (let y = 3; y < H - 4; y += CELL) {
    for (let x = 3; x < W - 4; x += CELL) {
      const seed = ((x * 17 + y * 31) >>> 0) % 9;
      const w = CELL - 5, h = CELL - 6;
      if (seed === 0) {
        ctx.fillStyle = '#212c39';
      } else if (seed % 3 === 0) {
        ctx.fillStyle = '#8ec3eb';
      } else if (seed % 3 === 1) {
        ctx.fillStyle = '#ffd180';
      } else {
        ctx.fillStyle = '#5b7f9c';
      }
      ctx.fillRect(x, y, w, h);
      // 玻璃反光：上半格提亮
      ctx.fillStyle = 'rgba(255,255,255,0.16)';
      ctx.fillRect(x, y, w, Math.max(1, Math.round(h * 0.42)));
      // 窗框内阴影
      ctx.fillStyle = 'rgba(0,0,0,0.35)';
      ctx.fillRect(x, y + h - 1, w, 1);
    }
  }
  const texture = new THREE.CanvasTexture(canvas);
  texture.colorSpace = THREE.SRGBColorSpace;
  texture.wrapS = texture.wrapT = THREE.RepeatWrapping;
  /* BoxGeometry 每面 UV 为 0..1：一张图铺满整面楼。贴图本身已加密到
   * 16 列 x 32 行，典型 20m x 60m 的楼面 → 窗宽 ~1.25m、层高 ~1.9m，
   * 与真实幕墙尺度相符；不再额外 repeat（repeat 会把窗压成竖条纹）。 */
  texture.repeat.set(1, 1);
  texture.anisotropy = 4;
  return texture;
}

function buildingTexture() {
  return _makeFacadeTexture();
}

/* ── 立面 / 铺装基座的共享常量与几何工具（2026-12-09）─────────────────────
 * 程序化楼体（WorldCompiler 路径）与 OSM 真实建筑（地图预览路径）现在共用同一套
 * 立面材质、同一基色、同一种脚下铺装基座 → 两条路径观感一致。 */

/* 幕墙尺度：贴图 256×512 = 16 列窗格 × 32 层。
 * 窗宽 1.3m、层高 2.4m → 一张贴图横向铺 20.8m、纵向铺 76.8m。 */
const FACADE_CELL_W = 1.3;
const FACADE_CELL_H = 2.4;
const FACADE_COLS = 16;
const FACADE_ROWS = 32;
const FACADE_TILE_W = FACADE_COLS * FACADE_CELL_W;
const FACADE_TILE_H = FACADE_ROWS * FACADE_CELL_H;
const FACADE_BASE_COLOR = 0xa8b6c6;   // 立面基色（两条路径共用）
const PAD_COLOR = 0x4a4f56;          // 脚下铺装基座色（与程序化路径一致）
const PAD_APRON_M = 1.2;             // 基座外扩（≈ 程序化路径 1.18× 的等效值）
const PAD_TOP_Y = 0.12;              // 基座顶面高度（贴地薄板）

/** 归一化建筑轮廓：去重、统一为 ENU 逆时针（此时外法线 = (dy, -dx)）。 */
function normalizeFootprint(fp) {
  const pts = [];
  for (const p of fp) {
    if (!Array.isArray(p) || p.length < 2) continue;
    const x = Number(p[0]), y = Number(p[1]);
    if (!Number.isFinite(x) || !Number.isFinite(y)) continue;
    pts.push([x, y]);
  }
  const out = [];
  for (const p of pts) {
    const last = out[out.length - 1];
    if (last && Math.abs(last[0] - p[0]) < 1e-6 && Math.abs(last[1] - p[1]) < 1e-6) continue;
    out.push(p);
  }
  if (out.length > 2) {
    const first = out[0], last = out[out.length - 1];
    if (Math.abs(first[0] - last[0]) < 1e-6 && Math.abs(first[1] - last[1]) < 1e-6) out.pop();
  }
  if (out.length < 3) return out;
  let area = 0;
  for (let i = 0; i < out.length; i++) {
    const a = out[i], b = out[(i + 1) % out.length];
    area += a[0] * b[1] - b[0] * a[1];
  }
  if (area < 0) out.reverse();
  return out;
}

/** 轮廓外扩（斜接 miter，尖角限幅）：楼脚下多出一圈硬质铺装。 */
function offsetFootprint(fp, dist) {
  const n = fp.length;
  if (n < 3 || !(dist > 0)) return fp.slice();
  const out = [];
  for (let i = 0; i < n; i++) {
    const prev = fp[(i - 1 + n) % n], cur = fp[i], next = fp[(i + 1) % n];
    const e1x = cur[0] - prev[0], e1y = cur[1] - prev[1];
    const e2x = next[0] - cur[0], e2y = next[1] - cur[1];
    const l1 = Math.hypot(e1x, e1y) || 1, l2 = Math.hypot(e2x, e2y) || 1;
    const m1x = e1y / l1, m1y = -e1x / l1;   // 入边外法线（ENU 逆时针）
    const m2x = e2y / l2, m2y = -e2x / l2;   // 出边外法线
    let mx = m1x + m2x, my = m1y + m2y;
    const ml = Math.hypot(mx, my);
    if (ml < 1e-6) { out.push([cur[0] + m1x * dist, cur[1] + m1y * dist]); continue; }
    mx /= ml; my /= ml;
    const scale = (2 * dist) / Math.max(0.35, ml);   // miter 长度 = dist / cos(θ/2)
    out.push([cur[0] + mx * scale, cur[1] + my * scale]);
  }
  return out;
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

/**
 * 自建幕墙墙体几何：按真实尺度铺 UV（窗宽 1.3m / 层高 2.4m）。
 * ExtrudeGeometry 的 UV 是世界坐标（几千米 ENU 绝对值），贴图会被重复上千次 →
 * 近看远看都是一块纯色灰盒，这里改为自己算 UV。
 */
function buildFacadeWallGeometry(fp, h) {
  const positions = [], normals = [], uvs = [], indices = [];
  const n = fp.length;
  for (let i = 0; i < n; i++) {
    const a = fp[i], b = fp[(i + 1) % n];
    const ax = a[0], az = -a[1];
    const bx = b[0], bz = -b[1];
    const ex = bx - ax, ez = bz - az;
    const len = Math.hypot(ex, ez);
    if (len < 1e-3) continue;
    const nx = -ez / len, nz = ex / len;          // 外法线（ENU 逆时针 → THREE）
    const cols = Math.max(1, Math.round(len / FACADE_TILE_W));
    const u1 = len / (cols * FACADE_TILE_W);      // 整数个贴图周期 → 边缘不切半扇窗
    const rows = Math.max(1, Math.round(h / FACADE_TILE_H));
    const v1 = h / (rows * FACADE_TILE_H);
    const base = positions.length / 3;
    positions.push(ax, 0, az, bx, 0, bz, bx, h, bz, ax, h, az);
    for (let k = 0; k < 4; k++) normals.push(nx, 0, nz);
    uvs.push(0, 0, u1, 0, u1, v1, 0, v1);
    indices.push(base, base + 1, base + 2, base, base + 2, base + 3);
  }
  if (!positions.length) return null;
  const geo = new THREE.BufferGeometry();
  geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
  geo.setAttribute('normal', new THREE.Float32BufferAttribute(normals, 3));
  geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
  geo.setIndex(indices);
  return geo;
}

/** 平顶多边形几何（屋顶 / 铺装基座）：XY 面 → XZ 面，法线朝上。 */
function buildFlatPolygonGeometry(fp, y) {
  if (!fp || fp.length < 3) return null;
  const shape = new THREE.Shape();
  shape.moveTo(fp[0][0], fp[0][1]);
  for (let i = 1; i < fp.length; i++) shape.lineTo(fp[i][0], fp[i][1]);
  shape.closePath();
  const geo = new THREE.ShapeGeometry(shape);
  geo.rotateX(-Math.PI / 2);      // (x, y, 0) → (x, 0, -y)：ENU.y → -THREE.z
  geo.translate(0, y, 0);
  ensureUpward(geo);
  return geo;
}

/** 修正平面多边形的缠绕方向并把法线统一朝上（ShapeGeometry 的朝向随轮廓而变）。 */
function ensureUpward(geo) {
  const pos = geo.attributes && geo.attributes.position;
  const idx = geo.index;
  if (!pos || !idx || !idx.count) return geo;
  let flipped = false;
  for (let t = 0; t + 2 < idx.count && !flipped; t += 3) {
    const a = idx.getX(t), b = idx.getX(t + 1), c = idx.getX(t + 2);
    const e1x = pos.getX(b) - pos.getX(a), e1y = pos.getY(b) - pos.getY(a), e1z = pos.getZ(b) - pos.getZ(a);
    const e2x = pos.getX(c) - pos.getX(a), e2y = pos.getY(c) - pos.getY(a), e2z = pos.getZ(c) - pos.getZ(a);
    const nx = e1y * e2z - e1z * e2y;
    const ny = e1z * e2x - e1x * e2z;
    const nz = e1x * e2y - e1y * e2x;
    if (Math.abs(nx) + Math.abs(ny) + Math.abs(nz) < 1e-9) continue;   // 退化三角形，跳过
    if (ny < 0) {
      for (let i = 0; i < idx.count; i += 3) {
        const i1 = idx.getX(i + 1), i2 = idx.getX(i + 2);
        idx.setX(i + 1, i2); idx.setX(i + 2, i1);
      }
      idx.needsUpdate = true;
    }
    flipped = true;
  }
  const nrm = geo.attributes && geo.attributes.normal;
  if (nrm) {
    for (let i = 0; i < nrm.count; i++) nrm.setXYZ(i, 0, 1, 0);
    nrm.needsUpdate = true;
  }
  return geo;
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
    while (group.children.length) {
      const child = group.children[0];
      group.remove(child);
      const isCityAsset = !!child.userData.cityAsset;
      child.traverse((node) => {
        if (!node.isMesh) return;
        // City clones share immutable geometry/textures with the cache. Their
        // per-instance materials are safe to release; disposing shared assets
        // would corrupt the next road-network rebuild.
        if (!isCityAsset && node.geometry) node.geometry.dispose();
        const materials = Array.isArray(node.material) ? node.material : [node.material];
        for (const material of materials) {
          if (!material) continue;
          if (!isCityAsset && material.map) material.map.dispose();
          material.dispose();
        }
      });
    }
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
      /* 2026-12-09 观感修正（地图预览此前是"纯色灰盒"）：
       *   旧实现用 ExtrudeGeometry 挤出后直接上幕墙贴图，但 ExtrudeGeometry 的 UV
       *   取的是**世界坐标**（几千米的 ENU 绝对值），贴图被重复上千次 → 远看近看
       *   都是一块均匀灰色。现在改为自建几何：
       *     - 墙体按真实尺度铺 UV（窗宽 1.3m / 层高 2.4m），幕墙窗格看得见；
       *     - 立面基色与程序化楼体共用 FACADE_BASE_COLOR；
       *     - 脚下补一圈深色铺装基座（≈ 程序化路径 1.18× 的等效外扩），
       *       楼不再"从地里长出来"。
       * 墙 / 顶 / 基座各自合并 → 3 个 draw call。 */
      const facade = new THREE.MeshStandardMaterial({
        color: FACADE_BASE_COLOR, roughness: 0.78, metalness: 0.04, map: buildingTexture(),
      });
      const roof = new THREE.MeshStandardMaterial({ color: 0x4a5664, roughness: 0.9 });
      const padMat = getStdMaterial(PAD_COLOR, 0.95, 0.02);

      const wallGeos = [], roofGeos = [], padGeos = [];
      for (const b of realBuildings) {
        const fpRaw = Array.isArray(b.footprint) ? b.footprint : null;
        if (!fpRaw || fpRaw.length < 3) continue;
        const h = Number(b.height) > 0 ? Number(b.height) : 12;
        const fp = normalizeFootprint(fpRaw);
        if (fp.length < 3) continue;
        const wall = buildFacadeWallGeometry(fp, h);
        if (wall) wallGeos.push(wall);
        const roofGeo = buildFlatPolygonGeometry(fp, h);
        if (roofGeo) roofGeos.push(roofGeo);
        const padGeo = buildFlatPolygonGeometry(offsetFootprint(fp, PAD_APRON_M), PAD_TOP_Y);
        if (padGeo) padGeos.push(padGeo);
        /* 相机避障用：逐栋世界 AABB（合并 mesh 的包围盒对避障没有意义）。 */
        obstacleBoxes.push(footprintBox(fp, h));
      }
      if (wallGeos.length > 0) {
        const wallMesh = new THREE.Mesh(mergeGeometries(wallGeos), facade);
        wallMesh.castShadow = tier === 'high';
        wallMesh.receiveShadow = tier === 'high';
        wallMesh.frustumCulled = true;
        wallMesh.userData.skipObstacle = true;   // 已按栋记入 obstacleBoxes
        group.add(wallMesh);
        for (const g of wallGeos) g.dispose();

        if (roofGeos.length) {
          const roofMesh = new THREE.Mesh(mergeGeometries(roofGeos), roof);
          roofMesh.castShadow = tier === 'high';
          roofMesh.receiveShadow = tier === 'high';
          roofMesh.frustumCulled = true;
          roofMesh.userData.skipObstacle = true;
          group.add(roofMesh);
          for (const g of roofGeos) g.dispose();
        }
        if (padGeos.length) {
          const padMesh = new THREE.Mesh(mergeGeometries(padGeos), padMat);
          padMesh.receiveShadow = true;
          padMesh.frustumCulled = true;
          padMesh.userData.groundPad = true;
          padMesh.userData.skipObstacle = true;
          group.add(padMesh);
          for (const g of padGeos) g.dispose();
        }
        console.log('[vis] rendered ' + wallGeos.length + ' OSM buildings (walls/roofs/pads, 3 draw calls)');
        collectSceneBoxes();
        return;  // 真实建筑已渲染，跳过程序化天际线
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
    function occAddSegment(x0, y0, x1, y1, hw) {
      const seg = { x0, y0, x1, y1, hw };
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
      const isViaductOnly = edge.type === EDGE_TYPE.VIADUCT_HIGHWAY ||
        edge.name === EDGE_TYPE.VIADUCT_HIGHWAY;
      // ENU 坐标下切分中心线折线
      const pts = raw.map(n => Array.isArray(n)
        ? [n[0] || 0, n[1] || 0, n[2] || 0]
        : [n.x || 0, n.y || 0, n.z || 0]);
      for (let i = 1; i < pts.length; i++) {
        const a = pts[i - 1], b = pts[i];
        if ((isViaductOnly || edge.bridge) && Math.min(a[2], b[2]) >= 2.8) continue;
        // 长段按 OCCUPANCY_CELL_M 分段，保证落在所有经过的格子
        const len = Math.hypot(b[0] - a[0], b[1] - a[1]);
        const steps = Math.max(1, Math.ceil(len / OCCUPANCY_CELL_M));
        for (let s = 0; s < steps; s++) {
          const t0 = s / steps, t1 = (s + 1) / steps;
          const x0 = a[0] + (b[0] - a[0]) * t0, y0 = a[1] + (b[1] - a[1]) * t0;
          const x1 = a[0] + (b[0] - a[0]) * t1, y1 = a[1] + (b[1] - a[1]) * t1;
          occAddSegment(x0, y0, x1, y1, edgeHw);
          if (edge.type === EDGE_TYPE.GARAGE_HALL) {
            const [nx, nz] = tangentToNormal(b[0] - a[0], -(b[1] - a[1]));
            const nyEnu = -nz;
            occAddSegment(x0 + nx * 12.0, y0 + nyEnu * 12.0, x1 + nx * 12.0, y1 + nyEnu * 12.0, edgeHw);
            occAddSegment(x0 - nx * 12.0, y0 - nyEnu * 12.0, x1 - nx * 12.0, y1 - nyEnu * 12.0, edgeHw);
          }
        }
      }
    }
    /** 点到最近路面边线净距（<0 表示侵入车道/路侧净空）。 */
    function roadEdgeClearance(px, py) {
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
            const cx = s.x0 + dx * t, cy = s.y0 + dy * t;
            const d = Math.hypot(px - cx, py - cy) - (s.hw || 3.5);
            if (d < best) best = d;
          }
        }
      }
      return best;
    }
    function footprintClearsRoad(enuX, enuY, nx, nz, w, d, h) {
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
      ];
      for (const [da, dt] of samples) {
        const sx = enuX + ax * da + tx * dt;
        const sy = enuY + ay * da + ty * dt;
        if (roadEdgeClearance(sx, sy) < MIN_ROAD_SIDEWALK_CLEARANCE_M) return false;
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
            if (!footprintClearsRoad(enuX, enuY, nx, nz, width, depth, height)) continue;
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

    const facade = new THREE.MeshStandardMaterial({
      color: FACADE_BASE_COLOR,
      roughness: 0.78,
      metalness: 0.04,
      map: buildingTexture(),
    });
    const roof = new THREE.MeshStandardMaterial({
      color: 0x4a5664,
      roughness: 0.9,
    });
    // 远景排：剪影材质（低饱和被雾冲淡 + 无窗格贴图，降低 draw call 与视觉噪点）
    const farFacade = new THREE.MeshStandardMaterial({
      color: 0x8a95a5,
      roughness: 0.95,
      metalness: 0.0,
    });
    const farRoof = new THREE.MeshStandardMaterial({
      color: 0x6b7686,
      roughness: 1.0,
    });

    const nearMid = boxSlots.filter((s) => s.layer < 2);
    const far = boxSlots.filter((s) => s.layer >= 2);

    const bodyGeo = new THREE.BoxGeometry(1, 1, 1);
    const roofGeo = new THREE.BoxGeometry(1, 1, 1);
    const dummy = new THREE.Object3D();
    const buildBatch = function(slotList, facadeMat, roofMat) {
      if (!slotList.length) return;
      const tallSlots = slotList.filter(s => s.height > 28);
      const veryTallSlots = slotList.filter(s => s.height > 50);

      const bodies = new THREE.InstancedMesh(bodyGeo, facadeMat, slotList.length);
      const roofs = new THREE.InstancedMesh(roofGeo, roofMat, slotList.length);

      /* 地块铺装基座（2026-12-09 建模改进）：程序化楼体原先直接坐在草地上，
       * 近景看是"楼从地里长出来"。给每栋楼脚铺一块略大于轮廓的深色铺装板
       * （建筑红线内的硬质地面），楼与草地之间就有了清晰的材质分界。
       * 宽度取轮廓的 1.18 倍：楼体净距路缘 ≥3.2m，扩边约 1m 仍在净距内，
       * 不会压到路面。 */
      const padMat = getStdMaterial(PAD_COLOR, 0.95, 0.02);
      const pads = new THREE.InstancedMesh(new THREE.BoxGeometry(1, 1, 1), padMat, slotList.length);
      pads.userData.groundPad = true;   // 地面薄板，不是相机障碍

      let podiums = null;
      let penthouses = null;
      if (tallSlots.length > 0) {
        podiums = new THREE.InstancedMesh(bodyGeo, facadeMat, tallSlots.length);
        penthouses = new THREE.InstancedMesh(roofGeo, roofMat, tallSlots.length);
      }

      let redLights = null;
      if (veryTallSlots.length > 0) {
        const lightGeo = new THREE.BoxGeometry(0.5, 0.5, 0.5);
        const redMat = new THREE.MeshBasicMaterial({ color: 0xff2222 });
        redLights = new THREE.InstancedMesh(lightGeo, redMat, veryTallSlots.length);
      }

      let tallIdx = 0;
      let vTallIdx = 0;

      slotList.forEach((slot, i) => {
        // 地块铺装基座（贴地薄板，略高于地面以免 z-fight）
        dummy.position.set(slot.x, slot.y + 0.06, slot.z);
        dummy.rotation.set(0, slot.rotation, 0);
        dummy.scale.set(slot.depth * 1.18, 0.12, slot.width * 1.18);
        dummy.updateMatrix();
        pads.setMatrixAt(i, dummy.matrix);

        if (slot.height > 28) {
          const pH = Math.min(10, slot.height * 0.22);
          const tH = slot.height - pH;

          // 裙楼 (Podium 阶梯体量)
          dummy.position.set(slot.x, slot.y + pH / 2, slot.z);
          dummy.rotation.set(0, slot.rotation, 0);
          dummy.scale.set(slot.depth * 1.35, pH, slot.width * 1.35);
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
          if (penthouses) penthouses.setMatrixAt(tallIdx, dummy.matrix);

          // 屋顶女儿墙
          dummy.position.set(slot.x, slot.y + slot.height + 0.3, slot.z);
          dummy.scale.set(slot.depth * 0.85, 0.6, slot.width * 0.85);
          dummy.updateMatrix();
          roofs.setMatrixAt(i, dummy.matrix);

          // 高层航空障碍红灯点缀
          if (slot.height > 50 && redLights) {
            dummy.position.set(slot.x, slot.y + slot.height + 2.5, slot.z);
            dummy.scale.set(1, 1, 1);
            dummy.updateMatrix();
            redLights.setMatrixAt(vTallIdx, dummy.matrix);
            vTallIdx++;
          }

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

      bodies.instanceMatrix.needsUpdate = true;
      roofs.instanceMatrix.needsUpdate = true;
      pads.instanceMatrix.needsUpdate = true;
      pads.receiveShadow = true;
      bodies.castShadow = slotList === nearMid ? tier === 'high' : false;
      bodies.receiveShadow = true;
      group.add(bodies, roofs, pads);

      if (podiums) {
        podiums.instanceMatrix.needsUpdate = true;
        podiums.castShadow = bodies.castShadow;
        podiums.receiveShadow = true;
        group.add(podiums);
      }
      if (penthouses) {
        penthouses.instanceMatrix.needsUpdate = true;
        group.add(penthouses);
      }
      if (redLights) {
        redLights.instanceMatrix.needsUpdate = true;
        group.add(redLights);
      }
    };
    buildBatch(nearMid, facade, roof);
    buildBatch(far, farFacade, farRoof);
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
