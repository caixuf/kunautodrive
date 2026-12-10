/**
 * GroundView.js — 地面（城市街区卫星图占位）
 *
 * 程序化生成"俯视城市"质感的地面纹理（占位卫星图素材）：
 *   - 不再是纯草地，而是街区网格 + 建筑屋顶色块 + 绿地点缀
 *   - 未来接入真实卫星图（OSM 拉取瓦片）时只需替换 _groundTexture 的
 *     生成来源，其余构建逻辑不变
 * 位置 y=-0.05（路面上方 0.10m，防 z-fight）。
 */

import { SCENE } from '../theme/tokens.js';
import { EDGE_TYPE } from '../core/Constants.js';
import { worldToThree } from '../math/Coord.js';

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

/* 程序化自然城市地表纹理（周期无缝多尺度噪声 + 城市硬质铺装结构）。
 *
 * 2026-12-09 观感修正（近景不再是"糊状米绿噪声"）：
 *   - 低频大色块幅度 ±16 → ±5：原先 64px(≈4.8m) 的大斑块在近景被放大成一整片
 *     糊状米绿，远看也是一团团脏色；
 *   - 细粒（8px≈0.6m 骨料）+ 逐像素颗粒（≈7.5cm）把"水泥/沥青"的粗糙质感做实；
 *   - 新增 2.4m 见方的铺装板缝（错缝砌法）：只在"铺装区"出现，铺装区由 128px
 *     (≈9.5m) 噪声掩膜决定，其余是素面沥青 —— 避免 20km 地面上出现规则重复网格
 *     与摩尔纹，远看仍是一片均匀的城市地表；
 *   - 所有噪声尺度都整除 512（128/64/32/8）→ 贴图周期无缝，平铺无接缝。
 * 贴图生成在页面加载时同步执行，尺寸保持 512²（首帧预算）。 */
function buildNaturalGroundTexture() {
  if (_naturalGroundTexture || typeof document === 'undefined') return _naturalGroundTexture;

  const SIZE = 512;
  const MASK = SIZE - 1;
  const canvas = document.createElement('canvas');
  canvas.width = SIZE; canvas.height = SIZE;
  const ctx = canvas.getContext('2d');
  if (!ctx || typeof ctx.getImageData !== 'function') return null;

  /* 基底取 SCENE.groundBase（token 单一事实源），再向"城市硬质地面基底"的中性灰
   * 偏移：城市里楼区地面应是硬质浅灰褐，而不是草坪绿。混合 66% 让绿意退到
   * "城市中性"的程度（通道间差 < 5%），质感全部交给纹理结构而不是底色。 */
  const baseR = ((GROUND_BASE >> 16) & 0xff), baseG = ((GROUND_BASE >> 8) & 0xff), baseB = (GROUND_BASE & 0xff);
  const URBAN_R = 104, URBAN_G = 101, URBAN_B = 102;
  const MIX = 0.68;
  const groundR = Math.round(baseR * (1 - MIX) + URBAN_R * MIX);
  const groundG = Math.round(baseG * (1 - MIX) + URBAN_G * MIX);
  const groundB = Math.round(baseB * (1 - MIX) + URBAN_B * MIX);
  ctx.fillStyle = 'rgb(' + groundR + ',' + groundG + ',' + groundB + ')';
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

  const smoothstep = (e0, e1, x) => {
    const t = Math.max(0, Math.min(1, (x - e0) / (e1 - e0)));
    return t * t * (3 - 2 * t);
  };

  /* 铺装板：32px = 38.5m/16 ≈ 2.4m 见方；板缝 1px ≈ 7.5cm。 */
  const SLAB = 32;
  const HALF_SLAB = SLAB >> 1;
  /* 明暗总幅度上限：比原来的 ±34 更收，避免整块地面被推成脏色。 */
  const RANGE = 26;

  for (let y = 0; y < SIZE; y++) {
    const row = (y / SLAB) | 0;
    const ly = y % SLAB;
    for (let x = 0; x < SIZE; x++) {
      /* 铺装区掩膜（128px ≈ 9.5m 噪声块）：0 = 素面沥青，1 = 铺装板地。
       * 有了它，近景能看到"沥青 / 铺装板"两种硬质地面的交替，远景又不会
       * 出现一整片规则重复的方格。 */
      const paved = smoothstep(0.40, 0.56, smoothNoise(x, y, 128, 17));

      const macro = smoothNoise(x, y, 64, 11) - 0.5;   // ≈4.8m 大块明暗（幅度压小）
      const meso = smoothNoise(x, y, 32, 29) - 0.5;    // ≈2.4m 中频
      const detail = smoothNoise(x, y, 8, 53) - 0.5;   // ≈0.6m 骨料
      const grain = (fineHash(x, y) - 0.5) * 8;        // 逐像素颗粒（水泥/沥青砂粒）

      /* 铺装板缝（错缝砌法）：奇数行横向错半格，竖缝不连成一条直线。
       * 缝的强度再按 16px(≈1.2m) 的噪声起伏 —— 真实铺装的缝有深浅、有一段
       * 一段无，不做起伏的话远看就是一整片规则方格（"瓷砖地板"感）。 */
      const off = (row & 1) ? HALF_SLAB : 0;
      const lx = (x + off) % SLAB;
      const jointFade = 0.45 + 0.55 * smoothNoise(x, y, 16, 67);
      const joint = (lx === 0 || ly === 0) ? paved * jointFade : 0;
      /* 每块板自身的批次色差 + 冷暖抖动（真实铺装板砖的色差）。 */
      const slab = (hashGrid(((x + off) / SLAB) | 0, row, 16, 91) - 0.5) * 2;

      const shade = macro * 6 + meso * 8 + detail * 8 + grain
        + paved * (slab * 3.0 - 3)      // 板间色差
        - (1 - paved) * 4                // 素沥青比铺装板略深
        - joint * 9;                     // 板缝（缝内阴影，强度随缝起伏）
      const warm = slab * 1.8 * paved;

      const pi = (y * SIZE + x) * 4;
      data[pi]     = Math.max(groundR - RANGE, Math.min(groundR + RANGE, Math.round(groundR + shade + warm)));
      data[pi + 1] = Math.max(groundG - RANGE, Math.min(groundG + RANGE, Math.round(groundG + shade + warm * 0.25)));
      data[pi + 2] = Math.max(groundB - RANGE, Math.min(groundB + RANGE, Math.round(groundB + shade - warm * 0.7)));
      data[pi + 3] = 255;
    }
  }
  ctx.putImageData(imageData, 0, 0);

  _naturalGroundTexture = new THREE.CanvasTexture(canvas);
  _naturalGroundTexture.wrapS = THREE.RepeatWrapping;
  _naturalGroundTexture.wrapT = THREE.RepeatWrapping;
  /* 20km 地面 / 520 ≈ 38m 一个贴图周期：近景能看清板缝与骨料颗粒，
   * 远景又不会因重复过密而出现摩尔纹。 */
  _naturalGroundTexture.repeat.set(520, 520);
  _naturalGroundTexture.anisotropy = 8;
  _naturalGroundTexture.colorSpace = THREE.SRGBColorSpace;
  return _naturalGroundTexture;
}

/* 合成小场景占位地面：仅用于 1~12 条边的微型合成演示场景。 */
function buildCityBlockTexture() {
  if (_cityBlockTexture || typeof document === 'undefined') return _cityBlockTexture;

  const CELL = 256;            // 每像素代表 200m/256 ≈ 0.78m
  const cells = 2;             // 纹理含 2×2 个 200m 街区
  const size = CELL * cells;
  const canvas = document.createElement('canvas');
  canvas.width = size; canvas.height = size;
  const ctx = canvas.getContext('2d');
  if (!ctx || typeof ctx.getImageData !== 'function') return null;

  // ── 基底：中性城市地块色（比纯草灰、淡）──
  ctx.fillStyle = '#6b7257';
  ctx.fillRect(0, 0, size, size);

  // ── 街区网格：每个 200m 街区填一块（轻微色差）──
  for (let cy = 0; cy < cells; cy++) {
    for (let cx = 0; cx < cells; cx++) {
      const seed = (cx * 73856093 ^ cy * 19349663) >>> 0;
      const hue = 60 + (seed % 12);      // 黄绿-棕绿
      const light = 38 + (seed % 10);    // 亮度微差
      ctx.fillStyle = `hsl(${hue}, ${26 + (seed % 8)}%, ${light}%)`;
      ctx.fillRect(cx * CELL, cy * CELL, CELL, CELL);
    }
  }

  // ── 街道带：每个街区边缘一条深色带（模拟道路俯视）──
  ctx.fillStyle = '#4a4d42';
  for (let i = 0; i <= cells; i++) {
    ctx.fillRect(0, i * CELL - 6, size, 12);   // 横街
    ctx.fillRect(i * CELL - 6, 0, 12, size);   // 竖街
  }

  // ── 建筑屋顶块：每个街区随机 4~9 个灰色矩形 ──
  for (let cy = 0; cy < cells; cy++) {
    for (let cx = 0; cx < cells; cx++) {
      const seed = (cx * 19349663 + cy * 73856093 + 17) >>> 0;
      const count = 5 + (seed % 5);
      let s = seed >>> 3;
      for (let b = 0; b < count; b++) {
        s = (s * 1664525 + 1013904223) >>> 0;
        const bw = 24 + (s % 90);
        s = (s * 1664525 + 1013904223) >>> 0;
        const bh = 20 + (s % 80);
        s = (s * 1664525 + 1013904223) >>> 0;
        const bx = cx * CELL + 12 + (s % (CELL - bw - 24));
        s = (s * 1664525 + 1013904223) >>> 0;
        const by = cy * CELL + 12 + (s % (CELL - bh - 24));
        s = (s * 1664525 + 1013904223) >>> 0;
        const roofLight = 45 + (s % 25);
        ctx.fillStyle = `hsl(210, ${10 + (s % 12)}%, ${roofLight}%)`;
        ctx.fillRect(bx, by, bw, bh);
        // 屋顶阴影边（东南）
        ctx.fillStyle = 'rgba(0,0,0,0.16)';
        ctx.fillRect(bx, by + bh, bw, 3);
        ctx.fillRect(bx + bw, by, 3, bh);
      }
    }
  }

  // ── 绿地点缀：每个街区随机 2~4 块绿地 ──
  for (let cy = 0; cy < cells; cy++) {
    for (let cx = 0; cx < cells; cx++) {
      const seed = (cx * 2246822519 + cy * 3266489917 + 31) >>> 0;
      let s = seed >>> 3;
      const greens = 2 + (s % 3);
      for (let g = 0; g < greens; g++) {
        s = (s * 1664525 + 1013904223) >>> 0;
        const gw = 30 + (s % 70);
        s = (s * 1664525 + 1013904223) >>> 0;
        const gh = 24 + (s % 60);
        s = (s * 1664525 + 1013904223) >>> 0;
        const gx = cx * CELL + 10 + (s % (CELL - gw - 20));
        s = (s * 1664525 + 1013904223) >>> 0;
        const gy = cy * CELL + 10 + (s % (CELL - gh - 20));
        s = (s * 1664525 + 1013904223) >>> 0;
        ctx.fillStyle = `hsl(${95 + (s % 25)}, ${30 + (s % 18)}%, ${34 + (s % 12)}%)`;
        ctx.fillRect(gx, gy, gw, gh);
      }
    }
  }

  // ── 全局轻微噪点，避免色块生硬（确定性 PRNG，消除场景切换闪烁）──
  const imageData = ctx.getImageData(0, 0, size, size);
  if (!imageData || !imageData.data || !imageData.data.length) return null;
  const data = imageData.data;
  let noiseSeed = 42;
  for (let i = 0; i < data.length; i += 4) {
    noiseSeed = (noiseSeed * 1664525 + 1013904223) >>> 0;
    const noise = ((noiseSeed >>> 16) / 65535 - 0.5) * 12;
    data[i] = Math.max(0, Math.min(255, data[i] + noise));
    data[i + 1] = Math.max(0, Math.min(255, data[i + 1] + noise));
    data[i + 2] = Math.max(0, Math.min(255, data[i + 2] + noise));
  }
  ctx.putImageData(imageData, 0, 0);

  _cityBlockTexture = new THREE.CanvasTexture(canvas);
  _cityBlockTexture.wrapS = THREE.RepeatWrapping;
  _cityBlockTexture.wrapT = THREE.RepeatWrapping;
  // 每 200m 一格：20000 / 200 = 100 格
  _cityBlockTexture.repeat.set(100, 100);
  _cityBlockTexture.colorSpace = THREE.SRGBColorSpace;
  return _cityBlockTexture;
}

function _buildGroundGeometry(size, cutouts) {
  if (!cutouts || cutouts.length === 0 || typeof THREE.Shape !== 'function' || typeof THREE.Path !== 'function' || typeof THREE.ShapeGeometry !== 'function') {
    return new THREE.PlaneGeometry(size, size);
  }

  const half = size * 0.5;
  const groundShape = new THREE.Shape();
  groundShape.moveTo(-half, -half);
  groundShape.lineTo(half, -half);
  groundShape.lineTo(half, half);
  groundShape.lineTo(-half, half);
  groundShape.closePath();

  // Convert Three.js XZ boxes [minX, minZ, maxX, maxZ] to Shape XY [minX, -maxZ, maxX, -minZ]
  const rects = cutouts.map((b) => ({
    x0: b[0],
    y0: -b[3],
    x1: b[2],
    y1: -b[1],
    used: false,
  }));

  for (let i = 0; i < rects.length; i++) {
    if (rects[i].used) continue;
    const a = rects[i];
    let merged = false;

    // Merge touching/overlapping T-junction (e.g. B1 hall + open ramp) into one clean polygon hole
    for (let j = i + 1; j < rects.length; j++) {
      if (rects[j].used) continue;
      const b = rects[j];
      const xOverlap = a.x1 >= b.x0 - 0.05 && b.x1 >= a.x0 - 0.05;
      const yOverlap = a.y1 >= b.y0 - 0.05 && b.y1 >= a.y0 - 0.05;
      if (xOverlap && yOverlap) {
        const wide = (a.y1 - a.y0) >= (b.y1 - b.y0) ? a : b;
        const narrow = wide === a ? b : a;
        if (wide.y0 <= narrow.y0 && wide.y1 >= narrow.y1 && narrow.x1 >= wide.x1 && narrow.x0 >= wide.x0) {
          const hole = new THREE.Path();
          hole.moveTo(wide.x0, wide.y0);
          hole.lineTo(wide.x0, wide.y1);
          hole.lineTo(wide.x1, wide.y1);
          hole.lineTo(wide.x1, narrow.y1);
          hole.lineTo(narrow.x1, narrow.y1);
          hole.lineTo(narrow.x1, narrow.y0);
          hole.lineTo(wide.x1, narrow.y0);
          hole.lineTo(wide.x1, wide.y0);
          hole.closePath();
          groundShape.holes.push(hole);
          a.used = true;
          b.used = true;
          merged = true;
          break;
        }
      }
    }

    if (!merged) {
      const hole = new THREE.Path();
      hole.moveTo(a.x0, a.y0);
      hole.lineTo(a.x0, a.y1);
      hole.lineTo(a.x1, a.y1);
      hole.lineTo(a.x1, a.y0);
      hole.closePath();
      groundShape.holes.push(hole);
      a.used = true;
    }
  }

  const geo = new THREE.ShapeGeometry(groundShape);
  const posAttr = geo.attributes && geo.attributes.position;
  const uvAttr = geo.attributes && geo.attributes.uv;
  if (posAttr && uvAttr && typeof posAttr.getX === 'function' && typeof uvAttr.setXY === 'function') {
    for (let i = 0; i < posAttr.count; i++) {
      const px = posAttr.getX(i);
      const py = posAttr.getY(i);
      uvAttr.setXY(i, (px + half) / size, (py + half) / size);
    }
    uvAttr.needsUpdate = true;
  }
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

  function applyTextureForMode(authMode) {
    if (!mesh || !mesh.material) return;
    if (currentAuthMode === authMode) return;
    const tex = selectTexture(authMode);
    mesh.material.map = tex;
    if (!tex) mesh.material.color.setHex(GROUND_BASE);
    mesh.material.needsUpdate = true;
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
    const texture = selectTexture(authMode);
    const mat = new THREE.MeshStandardMaterial({
      color: texture ? 0xffffff : GROUND_BASE,
      map: texture,
      roughness: 1.0,
      polygonOffset: true,
      polygonOffsetFactor: 4,
      polygonOffsetUnits: 8,
    });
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
