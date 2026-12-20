/**
 * GroundView.js — 地面（程序化地表，V-C6 2026-12-19）
 *
 * 双尺度混合（近景颗粒 + 宏观色块）+ 米制 tile，破除大面积平色与平铺重复；
 * 合成小场景用绿地/广场铺装镶嵌，不再画假街道/假屋顶与真实路网打架。
 * 未来接入真实卫星图时只需替换纹理生成来源，其余构建逻辑不变。
 * 位置 y=-0.05（路面上方 0.10m，防 z-fight）。
 */

import { SCENE } from '../theme/tokens.js';
import { EDGE_TYPE } from '../core/Constants.js';
import { worldToThree } from '../math/Coord.js';
import { applyDualScaleGround, groundRepeatForSize } from '../utils/ProceduralMaterials.js';

const MAX_CUTOUTS = 4;

/** Derive XZ cutaway rectangles [minX, minZ, maxX, maxZ] in THREE coords for B1 garage & open ramp trenches. */
export function computeSubsurfaceCutouts(roadNetwork) {
  const edges = Array.isArray(roadNetwork && roadNetwork.edges) ? roadNetwork.edges : [];
  if (!edges.length) return [];

  const toXY = (n) => (Array.isArray(n)
    ? [Number(n[0]) || 0, Number(n[1]) || 0, Number(n[2]) || 0]
    : [Number(n && n.x) || 0, Number(n && n.y) || 0, Number(n && n.z) || 0]);

  const rampEndpoints = [];
  for (const edge of edges) {
    if (!edge || edge.type !== EDGE_TYPE.OPEN_RAMP || !Array.isArray(edge.nodes) || edge.nodes.length < 2) continue;
    rampEndpoints.push(toXY(edge.nodes[0]), toXY(edge.nodes[edge.nodes.length - 1]));
  }
  const nearRampEndpoint = (x, y) => rampEndpoints.some((p) => Math.hypot(p[0] - x, p[1] - y) < 6.0);

  const boxes = [];
  const pushEnuRect = (ex0, ey0, ex1, ey1) => {
    const [tx0, , tz0] = worldToThree(ex0, ey0, 0);
    const [tx1, , tz1] = worldToThree(ex1, ey1, 0);
    boxes.push([
      Math.min(tx0, tx1),
      Math.min(tz0, tz1),
      Math.max(tx0, tx1),
      Math.max(tz0, tz1),
    ]);
  };

  for (const edge of edges) {
    if (!edge || !Array.isArray(edge.nodes) || edge.nodes.length < 2) continue;
    const pts = edge.nodes.map(toXY);
    const lanes = Number(edge.lanes) || 2;
    const laneW = Number(edge.lane_width) || 3.5;
    const halfW = lanes * laneW * 0.5;

    if (edge.type === EDGE_TYPE.GARAGE_HALL) {
      let minX = Infinity, maxX = -Infinity, minY = Infinity, maxY = -Infinity;
      for (const p of pts) {
        if (p[0] < minX) minX = p[0];
        if (p[0] > maxX) maxX = p[0];
        if (p[1] < minY) minY = p[1];
        if (p[1] > maxY) maxY = p[1];
      }
      const p0 = pts[0], p1 = pts[pts.length - 1];
      const padLeft = (Math.abs(p0[0] - minX) < 0.5 && nearRampEndpoint(p0[0], p0[1]))
        || (Math.abs(p1[0] - minX) < 0.5 && nearRampEndpoint(p1[0], p1[1])) ? 0.2 : 12.0;
      const padRight = (Math.abs(p0[0] - maxX) < 0.5 && nearRampEndpoint(p0[0], p0[1]))
        || (Math.abs(p1[0] - maxX) < 0.5 && nearRampEndpoint(p1[0], p1[1])) ? 0.2 : 12.0;
      pushEnuRect(minX - padLeft, minY - 11.8, maxX + padRight, maxY + 11.8);
    } else if (edge.type === EDGE_TYPE.OPEN_RAMP) {
      const OPEN_RAMP_CUTOFF_Z = -0.02;
      const subPts = [];
      for (let i = 0; i < pts.length; i++) {
        const cur = pts[i];
        if (cur[2] <= OPEN_RAMP_CUTOFF_Z) subPts.push(cur);
        if (i + 1 < pts.length) {
          const nxt = pts[i + 1];
          if ((cur[2] < OPEN_RAMP_CUTOFF_Z) !== (nxt[2] < OPEN_RAMP_CUTOFF_Z)) {
            const dz = nxt[2] - cur[2];
            const t = Math.abs(dz) > 1e-5 ? (OPEN_RAMP_CUTOFF_Z - cur[2]) / dz : 0.5;
            subPts.push([
              cur[0] + (nxt[0] - cur[0]) * t,
              cur[1] + (nxt[1] - cur[1]) * t,
              OPEN_RAMP_CUTOFF_Z,
            ]);
          }
        }
      }
      if (subPts.length >= 2) {
        let minX = Infinity, maxX = -Infinity, minY = Infinity, maxY = -Infinity;
        for (const p of subPts) {
          if (p[0] < minX) minX = p[0];
          if (p[0] > maxX) maxX = p[0];
          if (p[1] < minY) minY = p[1];
          if (p[1] > maxY) maxY = p[1];
        }
        const latPad = halfW + 0.14;
        pushEnuRect(minX - 0.5, minY - latPad, maxX, maxY + latPad);
      }
    }
    if (boxes.length >= MAX_CUTOUTS) break;
  }
  return boxes;
}

const GROUND_BASE = SCENE.groundBase;  // 城市地块基底（偏土绿，比纯草更中性）
const SR_GROUND_TINT = SCENE.srGroundTint;  // SR/BEV 深色冷底 tint
let _cityBlockTexture = null;
let _naturalGroundTexture = null;
let _authoritativeMapMode = false;

/** 判定当前路网是否为权威/多路段真实地图（OSM lane_data / map_junctions / >12 条路） */
export function isAuthoritativeMap(rn) {
  if (!rn || typeof rn !== 'object') return false;
  if (rn.lane_data && Object.keys(rn.lane_data).length > 0) return true;
  if (Array.isArray(rn.map_junctions) && rn.map_junctions.length > 0) return true;
  if (Array.isArray(rn.edges) && rn.edges.length > 12) return true;
  return false;
}

/** 供同周期先执行的 RoadView.build(rn) 同步地图模式，确保首帧 ground.build(20000) 即切换自然地表纹理 */
export function setGroundAuthoritativeMode(flag) {
  _authoritativeMapMode = Boolean(flag);
}

/* 程序化自然城市草坪/壤土地表纹理：周期无缝多尺度有机噪声，
 * 无假网格街道、无随机色块矩形、无噪点斑点，专供真实 OSM 路网与建筑垫底。 */
function buildNaturalGroundTexture() {
  if (_naturalGroundTexture || typeof document === 'undefined') return _naturalGroundTexture;

  const SIZE = 512;
  const MASK = SIZE - 1;
  const canvas = document.createElement('canvas');
  canvas.width = SIZE; canvas.height = SIZE;
  const ctx = canvas.getContext('2d');
  if (!ctx || typeof ctx.getImageData !== 'function') return null;

  ctx.fillStyle = '#677055';
  ctx.fillRect(0, 0, SIZE, SIZE);

  const imageData = ctx.getImageData(0, 0, SIZE, SIZE);
  if (!imageData || !imageData.data || !imageData.data.length) return null;
  const data = imageData.data;

  const hashGrid = (gx, gy, period, salt) => {
    const xw = ((gx % period) + period) % period;
    const yw = ((gy % period) + period) % period;
    let h = (xw * 374761393 + yw * 668265263 + salt * 1442695041) | 0;
    h = Math.imul(h ^ (h >>> 13), 1274126177);
    return ((h ^ (h >>> 16)) >>> 0) / 4294967296;
  };

  const smoothNoise = (px, py, scale, salt) => {
    const period = Math.max(2, Math.round(SIZE / scale));
    const fx = px / scale, fy = py / scale;
    const x0 = Math.floor(fx), y0 = Math.floor(fy);
    const tx = fx - x0, ty = fy - y0;
    const ux = tx * tx * (3 - 2 * tx);
    const uy = ty * ty * (3 - 2 * ty);
    const v00 = hashGrid(x0, y0, period, salt);
    const v10 = hashGrid(x0 + 1, y0, period, salt);
    const v01 = hashGrid(x0, y0 + 1, period, salt);
    const v11 = hashGrid(x0 + 1, y0 + 1, period, salt);
    const a = v00 + (v10 - v00) * ux;
    const b = v01 + (v11 - v01) * ux;
    return a + (b - a) * uy;
  };

  const fineHash = (ix, iy) => {
    let h = ((ix & MASK) * 2246822519 + (iy & MASK) * 3266489917 + 97) | 0;
    h = Math.imul(h ^ (h >>> 15), 668265263);
    return ((h ^ (h >>> 13)) >>> 0) / 4294967296;
  };

  for (let y = 0; y < SIZE; y++) {
    for (let x = 0; x < SIZE; x++) {
      const macro = smoothNoise(x, y, 64, 11) - 0.5;
      const meso = smoothNoise(x, y, 24, 29) - 0.5;
      const detail = smoothNoise(x, y, 8, 53) - 0.5;
      const loam = smoothNoise(x, y, 48, 71) - 0.5;
      const grain = (fineHash(x, y) - 0.5) * 7.5;

      const shade = macro * 26 + meso * 15 + detail * 8 + grain;
      const warmth = loam * 13;
      const pi = (y * SIZE + x) * 4;
      data[pi]     = Math.max(56, Math.min(152, Math.round(98 + shade + warmth)));
      data[pi + 1] = Math.max(66, Math.min(158, Math.round(112 + shade - warmth * 0.25)));
      data[pi + 2] = Math.max(46, Math.min(128, Math.round(78 + shade * 0.85 - warmth * 0.5)));
      data[pi + 3] = 255;
    }
  }
  ctx.putImageData(imageData, 0, 0);

  _naturalGroundTexture = new THREE.CanvasTexture(canvas);
  _naturalGroundTexture.wrapS = THREE.RepeatWrapping;
  _naturalGroundTexture.wrapT = THREE.RepeatWrapping;
  _naturalGroundTexture.repeat.set(220, 220);
  _naturalGroundTexture.anisotropy = 8;
  _naturalGroundTexture.colorSpace = THREE.SRGBColorSpace;
  return _naturalGroundTexture;
}

/* 合成小场景占位地面：有机噪声地表（灰绿城市地块），无街区矩形/步道带/
 * 广场镶嵌块——R1 的分区矩形在追尾机位读作浅色镶嵌面、自车不在路上，
 * R2 改与自然地表同族的平滑噪声，只换色相（更灰、更城市），道路走廊
 * 由 RoadView 围裙外伸保证连续，地面不再与路网打架。 */
function buildCityBlockTexture() {
  if (_cityBlockTexture || typeof document === 'undefined') return _cityBlockTexture;

  const SIZE = 512;
  const MASK = SIZE - 1;
  const canvas = document.createElement('canvas');
  canvas.width = SIZE; canvas.height = SIZE;
  const ctx = canvas.getContext('2d');
  if (!ctx || typeof ctx.getImageData !== 'function') return null;

  ctx.fillStyle = '#6d7260';
  ctx.fillRect(0, 0, SIZE, SIZE);
  const imageData = ctx.getImageData(0, 0, SIZE, SIZE);
  if (!imageData || !imageData.data || !imageData.data.length) return null;
  const data = imageData.data;

  const hashGrid = (gx, gy, period, salt) => {
    const xw = ((gx % period) + period) % period;
    const yw = ((gy % period) + period) % period;
    let h = (xw * 374761393 + yw * 668265263 + salt * 1442695041) | 0;
    h = Math.imul(h ^ (h >>> 13), 1274126177);
    return ((h ^ (h >>> 16)) >>> 0) / 4294967296;
  };
  const smoothNoise = (px, py, scale, salt) => {
    const period = Math.max(2, Math.round(SIZE / scale));
    const fx = px / scale, fy = py / scale;
    const x0 = Math.floor(fx), y0 = Math.floor(fy);
    const tx = fx - x0, ty = fy - y0;
    const ux = tx * tx * (3 - 2 * tx);
    const uy = ty * ty * (3 - 2 * ty);
    const v00 = hashGrid(x0, y0, period, salt);
    const v10 = hashGrid(x0 + 1, y0, period, salt);
    const v01 = hashGrid(x0, y0 + 1, period, salt);
    const v11 = hashGrid(x0 + 1, y0 + 1, period, salt);
    const a = v00 + (v10 - v00) * ux;
    const b = v01 + (v11 - v01) * ux;
    return a + (b - a) * uy;
  };
  const fineHash = (ix, iy) => {
    let h = ((ix & MASK) * 2246822519 + (iy & MASK) * 3266489917 + 131) | 0;
    h = Math.imul(h ^ (h >>> 15), 668265263);
    return ((h ^ (h >>> 13)) >>> 0) / 4294967296;
  };

  for (let y = 0; y < SIZE; y++) {
    for (let x = 0; x < SIZE; x++) {
      const macro = smoothNoise(x, y, 96, 13) - 0.5;
      const meso = smoothNoise(x, y, 32, 37) - 0.5;
      const detail = smoothNoise(x, y, 9, 59) - 0.5;
      const dry = smoothNoise(x, y, 64, 83) - 0.5;
      const grain = (fineHash(x, y) - 0.5) * 6.0;
      const shade = macro * 22 + meso * 13 + detail * 7 + grain;
      const warmth = dry * 11;
      const pi = (y * SIZE + x) * 4;
      data[pi]     = Math.max(66, Math.min(150, Math.round(104 + shade + warmth)));
      data[pi + 1] = Math.max(72, Math.min(152, Math.round(112 + shade - warmth * 0.2)));
      data[pi + 2] = Math.max(54, Math.min(122, Math.round(86 + shade * 0.85 - warmth * 0.45)));
      data[pi + 3] = 255;
    }
  }
  ctx.putImageData(imageData, 0, 0);

  _cityBlockTexture = new THREE.CanvasTexture(canvas);
  _cityBlockTexture.wrapS = THREE.RepeatWrapping;
  _cityBlockTexture.wrapT = THREE.RepeatWrapping;
  _cityBlockTexture.anisotropy = 8;
  _cityBlockTexture.colorSpace = THREE.SRGBColorSpace;
  return _cityBlockTexture;
}

/* 地面分段数（R3 按 size 自适应）：目标格边 ~208m，clamp [4,96]。
 * 实测口径（R2 探针）：20000m 单 quad 地面在 1920×1080 追尾机位盖住
 * 前景路面（隐藏地面后前景像素由地面色变路面色），96×96 分段后
 * 前景恢复路面；机理未做 GPU 级归因（掠射角大三角插值/深度精度为
 * 推测），只按实测结论保持分段。cutout 旧版 ShapeGeometry 仅 8 三角
 * 巨面、同病未治，R3 改矩形分解分段（见下）。 */
export function groundSegmentCount(size) {
  return Math.max(4, Math.min(96, Math.ceil((Number(size) || 0) / 208)));
}

function _buildGroundGeometry(size, cutouts) {
  /* 矩形分解：以 cutout 边缘为切分线把地面切成矩形格，落在 cutout
   * 内的格丢弃（挖空边缘精确到米），其余格按目标格边再分段——
   * 无 cutout 时退化为均匀分段网格，与旧 PlaneGeometry(96,96) 同量级；
   * 有 cutout 时同样分段，不再有 ShapeGeometry 巨三角。 */
  const half = size * 0.5;
  const cell = size / groundSegmentCount(size);
  // cutout [minX,minZ,maxX,maxZ](THREE) → 本地 XY [x0,y0,x1,y1]（y=-z）
  const rects = (cutouts || []).map((b) => ({
    x0: Math.max(-half, b[0]), y0: Math.max(-half, -b[3]),
    x1: Math.min(half, b[2]), y1: Math.min(half, -b[1]),
  })).filter((r) => r.x1 > r.x0 && r.y1 > r.y0);
  const xs = [...new Set([-half, half, ...rects.flatMap((r) => [r.x0, r.x1])])].sort((a, b) => a - b);
  const ys = [...new Set([-half, half, ...rects.flatMap((r) => [r.y0, r.y1])])].sort((a, b) => a - b);
  const positions = [], uvs = [], indices = [];
  let vi = 0;
  const quad = (x0, y0, x1, y1) => {
    positions.push(x0, y0, 0, x1, y0, 0, x1, y1, 0, x0, y1, 0);
    uvs.push((x0 + half) / size, (y0 + half) / size,
      (x1 + half) / size, (y0 + half) / size,
      (x1 + half) / size, (y1 + half) / size,
      (x0 + half) / size, (y1 + half) / size);
    indices.push(vi, vi + 1, vi + 2, vi, vi + 2, vi + 3);
    vi += 4;
  };
  for (let i = 0; i < xs.length - 1; i++) {
    for (let j = 0; j < ys.length - 1; j++) {
      const x0 = xs[i], x1 = xs[i + 1], y0 = ys[j], y1 = ys[j + 1];
      const cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
      if (rects.some((r) => cx > r.x0 && cx < r.x1 && cy > r.y0 && cy < r.y1)) continue;
      const nx = Math.max(1, Math.ceil((x1 - x0) / cell));
      const ny = Math.max(1, Math.ceil((y1 - y0) / cell));
      for (let a = 0; a < nx; a++) {
        for (let b2 = 0; b2 < ny; b2++) {
          quad(x0 + (x1 - x0) * a / nx, y0 + (y1 - y0) * b2 / ny,
            x0 + (x1 - x0) * (a + 1) / nx, y0 + (y1 - y0) * (b2 + 1) / ny);
        }
      }
    }
  }
  const geo = new THREE.BufferGeometry();
  geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
  geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
  geo.setIndex(indices);
  geo.computeVertexNormals();
  return geo;
}

export function createGroundView(scene) {
  let mesh = null;
  let currentAuthMode = null;
  let currentSize = 20000;
  let lastCutoutSig = '';

  function selectTexture(authMode) {
    return authMode ? buildNaturalGroundTexture() : buildCityBlockTexture();
  }

  /* build 与模式切换共用：纹理 + 米制 repeat + color 一并按模式落位。
   * R1 模式切换只换 map 不重设 repeat/color，合成↔自然切换后颗粒尺度
   * 与 tint 残留错误。 */
  function applyGroundTexture(mat, authMode, size) {
    const tex = selectTexture(authMode);
    if (tex) {
      const repeat = authMode ? groundRepeatForSize(size, 26) : groundRepeatForSize(size, 160);
      tex.repeat.set(repeat, repeat);
    }
    mat.map = tex;
    mat.color.setHex(tex ? 0xffffff : GROUND_BASE);
    mat.needsUpdate = true;
    return tex;
  }

  function applyTextureForMode(authMode) {
    if (!mesh || !mesh.material) return;
    if (currentAuthMode === authMode) return;
    applyGroundTexture(mesh.material, authMode, currentSize);
    currentAuthMode = authMode;
  }

  function build(size = 20000, roadNetwork = null) {
    currentSize = size;
    if (roadNetwork && typeof roadNetwork === 'object') {
      _authoritativeMapMode = isAuthoritativeMap(roadNetwork);
    }
    if (mesh) {
      scene.remove(mesh);
      mesh.geometry.dispose();
      mesh.material.dispose();
      mesh = null;
    }
    if (size <= 0) return;
    const cutouts = computeSubsurfaceCutouts(roadNetwork);
    lastCutoutSig = cutouts.map((c) => c.map((v) => v.toFixed(1)).join(',')).join('|');
    const geo = _buildGroundGeometry(size, cutouts);
    const authMode = _authoritativeMapMode;
    const mat = new THREE.MeshStandardMaterial({
      color: 0xffffff,
      roughness: 1.0,
      polygonOffset: true,
      polygonOffsetFactor: 4,
      polygonOffsetUnits: 8,
    });
    // 米制 tile：自然地表 26m/块、合成地表 160m/块，地面尺寸变化颗粒不变
    const texture = applyGroundTexture(mat, authMode, size);
    if (texture) applyDualScaleGround(mat);
    mesh = new THREE.Mesh(geo, mat);
    mesh.rotation.x = -Math.PI / 2;
    mesh.position.y = -0.05;
    mesh.receiveShadow = true;
    mesh.frustumCulled = true;
    currentAuthMode = authMode;
    scene.add(mesh);
  }

  function update(store) {
    if (!store || !store.roadNetwork) return;
    const cutouts = computeSubsurfaceCutouts(store.roadNetwork);
    const sig = cutouts.map((c) => c.map((v) => v.toFixed(1)).join(',')).join('|');
    if (sig !== lastCutoutSig) {
      build(currentSize, store.roadNetwork);
      return;
    }
    const authMode = isAuthoritativeMap(store.roadNetwork);
    _authoritativeMapMode = authMode;
    applyTextureForMode(authMode);
  }

  function setAuthoritativeMode(flag) {
    const authMode = Boolean(flag);
    _authoritativeMapMode = authMode;
    applyTextureForMode(authMode);
  }

  function getMesh() { return mesh; }

  /* SR/BEV 科技风：深色冷底。real 写实风用原纹理；tech 时把材质整体乘一个
   * 深冷灰 tint（color 与 map 相乘），地面压暗变冷，标线/车灯更突出。 */
  function setTechMode(tech) {
    if (!mesh || !mesh.material) return;
    const mat = mesh.material;
    if (tech) {
      mat.color.setHex(SR_GROUND_TINT);   // 深蓝冷灰
      mat.needsUpdate = true;
    } else {
      mat.color.setHex(0xffffff);   // 还原为纯纹理色
      mat.needsUpdate = true;
    }
  }

  return { build, update, getMesh, setTechMode, setAuthoritativeMode };
}
