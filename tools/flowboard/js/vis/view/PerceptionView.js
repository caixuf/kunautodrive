/**
 * PerceptionView.js — 3D 感知标注与多模态预测光带覆盖层
 *
 * 车规级 SR（Surrounding Reality）视觉元素：
 * - 完整 3D 线框（12 条边）+ 8 个三轴短臂角标，按类别着色（车/人/两轮/静态）
 * - 精细圆形 LiDAR 点云（真实点云高度渐变 / 目标受照面轮廓扫描点）
 * - 前保险杠传感器视场包络扇区 + 距离脉冲弧 + 贴地弱目标连线
 * - 多模态 Frenet 预测贴地 3D 渐变流光带（主模态 ~0.20m / 次模态 ~0.14m）
 *
 * 所有坐标/朝向/法线偏移均走 Coord.js，所有配色均取自 tokens.js (SCENE)。
 */

import {
  worldToThree,
  forwardENU,
  tangentToNormal,
  offsetAlongNormal,
  distanceENU,
  headingBetweenPoints,
} from '../math/Coord.js';
import { roadHeightAt } from '../math/RoadHeight.js';
import { SCENE } from '../theme/tokens.js';
import { VEHICLE_GROUND_Y } from './VehicleView.js';
import {
  presentationOf, finiteOr, finiteOrNull, dimensionOr,
  emphasisOf, desaturateRgb, hexToRgb01,
} from './PerceptionState.js';

// ── 角标框几何常量（每实体 8 个三轴 L 角标：4 顶角 + 4 底角） ──
const CORNER_LEN = 0.50;
const SEGMENTS_PER_CORNER = 3;
const VERTS_PER_SEGMENT = 2;
const COMPS_PER_VERT = 3;
const FLOATS_PER_CORNER = SEGMENTS_PER_CORNER * VERTS_PER_SEGMENT * COMPS_PER_VERT; // 18
const CORNERS = 8;
const FLOATS_PER_BOX = CORNERS * FLOATS_PER_CORNER; // 144
const VERTICES_PER_BOX = CORNERS * SEGMENTS_PER_CORNER * VERTS_PER_SEGMENT; // 48

// ── 完整 3D 线框：8 顶点 12 边（基础感知框，角标是附加装饰） ──
const EDGES_PER_BOX = 12;
const VERTS_PER_WIRE = EDGES_PER_BOX * 2;      // 24
const FLOATS_PER_WIRE = VERTS_PER_WIRE * 3;    // 72
const WIRE_EDGES = [
  [0, 1], [1, 2], [2, 3], [3, 0],   // bottom ring
  [4, 5], [5, 6], [6, 7], [7, 4],   // top ring
  [0, 4], [1, 5], [2, 6], [3, 7],   // verticals
];
const MAX_ENTITIES = 128;

// ── 传感器前视包络常量 ──
const SWEEP_SEGMENTS = 32;
const SWEEP_RADIUS = 22;
const BOUNDARY_RAY_LEN = 14;
const PULSE_CYCLE_FRAMES = 90;
const SWEEP_ABOVE_ROAD_M = 0.055;  // 相对路面(VEHICLE_GROUND_Y=0.10m)抬高至 0.155m，防止埋入沥青下方
const RAY_ABOVE_ROAD_M = 0.06;     // 贴地目标连线抬高至 0.16m

// ── LiDAR 点云常量（真实世界尺度 ~0.14m 柔和圆点） ──
const MAX_RADAR_POINTS = 4096;
const LIDAR_POINT_SIZE = 0.14;

// ── 多模态预测贴地光带常量 ──
const PRED_LIFT_M = 0.175;         // 高于全部道路标线(<=0.17m)，杜绝掠射角深度遮挡
const MIN_SECONDARY_PROB = 0.12;   // 过滤后端 5% 均匀底噪模态，仅在真实变道/切入/让行倾向时分叉显示次模态
const PRIMARY_WIDTH_START = 0.28;
const PRIMARY_WIDTH_END = 0.16;
const SECONDARY_WIDTH_START = 0.18;
const SECONDARY_WIDTH_END = 0.10;
const BEV_PRED_WIDTH_SCALE = 1.8;
const MAX_PRED_VERTS = 4096;
const MAX_PRED_INDICES = 12288;

const PREDICTION_COLORS = {
  lane_keep: SCENE.predLaneKeep,
  cut_in_left: SCENE.predCutIn,
  cut_in_right: SCENE.predCutIn,
  yield_decel: SCENE.predYield,
  default: SCENE.predDefault,
};

const _hexToRgb01 = hexToRgb01;

function _createLidarSpriteTexture() {
  if (typeof document === 'undefined') return null;
  const canvas = document.createElement('canvas');
  canvas.width = 64;
  canvas.height = 64;
  const ctx = canvas.getContext('2d');
  if (!ctx) return null;
  const grad = ctx.createRadialGradient(32, 32, 0, 32, 32, 30);
  grad.addColorStop(0.0, 'rgba(255, 255, 255, 1.0)');
  grad.addColorStop(0.45, 'rgba(235, 255, 252, 0.92)');
  grad.addColorStop(0.78, 'rgba(150, 245, 240, 0.30)');
  grad.addColorStop(1.0, 'rgba(0, 220, 210, 0.0)');
  ctx.clearRect(0, 0, 64, 64);
  ctx.fillStyle = grad;
  ctx.beginPath();
  ctx.arc(32, 32, 30, 0, Math.PI * 2);
  ctx.fill();
  return new THREE.CanvasTexture(canvas);
}

function _entityDims(ent) {
  const etype = (ent.type && ent.type !== 'unknown') ? ent.type : (ent.kind || ent.type || 'car');
  let defLen, defWid, defH;
  switch (etype) {
    case 'pedestrian':
      defLen = 0.55; defWid = 0.55; defH = 1.75; break;
    case 'bicycle': case 'cyclist': case 'motorcycle':
      defLen = 1.8; defWid = 0.65; defH = 1.6; break;
    case 'truck': case 'bus':
      defLen = 8.0; defWid = 2.5; defH = 3.6; break;
    case 'suv':
      defLen = 4.7; defWid = 2.0; defH = 1.82; break;
    case 'wheel_stop':
      defLen = 0.16; defWid = 1.85; defH = 0.18; break;
    case 'bollard':
      defLen = 0.18; defWid = 0.18; defH = 0.78; break;
    case 'charger': case 'ev_charger':
      defLen = 0.42; defWid = 0.34; defH = 1.55; break;
    case 'pole':
      defLen = 0.45; defWid = 0.45; defH = 6.5; break;
    case 'tree':
      defLen = 1.2; defWid = 1.2; defH = 4.5; break;
    case 'planter':
      defLen = 4.6; defWid = 5.1; defH = 0.7; break;
    case 'gate':
      defLen = 2.0; defWid = 0.35; defH = 1.2; break;
    case 'sign': case 'speed_limit': case 'stop': case 'stop_sign':
    case 'warning': case 'crosswalk_warn': case 'curve_warn':
    case 'slope_warn': case 'height_limit': case 'exit_sign':
      defLen = 0.55; defWid = 0.85; defH = 2.6; break;
    case 'barrier':
      defLen = 4.0; defWid = 0.35; defH = 0.85; break;
    case 'pier': case 'pillar':
      defLen = 1.2; defWid = 1.2; defH = 3.2; break;
    case 'wall':
      defLen = 4.0; defWid = 0.4; defH = 3.2; break;
    case 'hydrant':
      defLen = 0.45; defWid = 0.45; defH = 0.95; break;
    case 'bus_shelter':
      defLen = 4.2; defWid = 1.35; defH = 2.5; break;
    case 'bench':
      defLen = 1.5; defWid = 0.6; defH = 0.85; break;
    case 'unknown_static': case 'unknown': case 'construction':
      defLen = 0.8; defWid = 0.8; defH = 1.0; break;
    case 'car': default:
      defLen = 4.6; defWid = 2.0; defH = 1.5; break;
  }
  // 异常尺寸（NaN/负数/千米级）回退类别默认并钳制，不画巨框/倒置框。
  return {
    halfL: dimensionOr(ent.length, defLen, 30) * 0.5,
    halfW: dimensionOr(ent.width, defWid, 10) * 0.5,
    vehH: dimensionOr(ent.height, defH, 15),
  };
}

function _perceptionKind(ent) {
  const raw = (ent && ent.type && ent.type !== 'unknown') ? ent.type : (ent && ent.kind) || (ent && ent.type) || '';
  return String(raw).toLowerCase();
}

const PERCEIVABLE_DYNAMIC = new Set([
  'car', 'suv', 'truck', 'bus', 'motorcycle', 'bicycle', 'cyclist', 'pedestrian',
]);
const PERCEIVABLE_STATIC = new Set([
  'construction', 'unknown_static', 'unknown', 'bollard', 'wheel_stop', 'barrier', 'cone', 'hydrant',
  'pole', 'tree', 'sign', 'streetlight', 'speed_limit', 'stop', 'stop_sign', 'warning',
]);

function _isPerceivableObstacle(ent) {
  if (!ent || ent.type === 'ego' || ent.type === 'tl') return false;
  const k = _perceptionKind(ent);
  return PERCEIVABLE_DYNAMIC.has(k) || PERCEIVABLE_STATIC.has(k);
}

/** 感知线框分类色：车辆青 / 行人琥珀 / 两轮嫩绿 / 静态石板灰 */
function _perceptionClassColor(ent) {
  const k = _perceptionKind(ent);
  if (k === 'pedestrian') return SCENE.percPedestrian;
  if (k === 'bicycle' || k === 'cyclist' || k === 'motorcycle') return SCENE.percCyclist;
  if (k === 'car' || k === 'suv' || k === 'truck' || k === 'bus') return SCENE.percVehicle;
  return SCENE.percStatic;
}

export const PERCEPTION_MODES = ['diff', 'gt', 'perception'];

function _gatherPerceptionTargets(ego, store) {
  const egoZ = Number.isFinite(Number(ego.z)) ? Number(ego.z) : 0;
  const hasRoadNet = Boolean(store?.roadNetwork?.edges?.length);
  // 数据源三态：gt=仅真值 / perception=仅感知输出 / diff=合并去重（默认）。
  // 只影响感知覆盖层，不改 base world（VehicleView 仍画真值孪生）。
  const mode = PERCEPTION_MODES.includes(store?.perceptionMode) ? store.perceptionMode : 'diff';
  const includeGt = mode !== 'perception';
  const includePerception = mode !== 'gt';
  const out = [];
  const pushDedup = (item, dedupDistM) => {
    if (!_isPerceivableObstacle(item)) return;
    const x = Number(item.x);
    const y = Number(item.y);
    if (!Number.isFinite(x) || !Number.isFinite(y)) return;
    const iz = (item.z != null && Number.isFinite(Number(item.z))) ? Number(item.z) : egoZ;
    if (Math.abs(iz - egoZ) > 3.5) return;
    const dist = distanceENU(ego.x || 0, ego.y || 0, x, y);
    if (dist > 95) return;
    if (dedupDistM > 0) {
      for (let i = 0; i < out.length; i++) {
        const o = out[i];
        const oz = (o.z != null && Number.isFinite(Number(o.z))) ? Number(o.z) : egoZ;
        if (Math.hypot((o.x || 0) - x, (o.y || 0) - y) < dedupDistM && Math.abs(oz - iz) < 2.2) {
          if (o.type === 'unknown') {
            if (!o.kind && (item.kind || item.type)) o.kind = item.kind || item.type;
            if (!(Number(o.height) > 0) && Number(item.height) > 0) o.height = Number(item.height);
          }
          return;
        }
      }
    }
    out.push({ ...item, _dist: dist });
  };

  if (includeGt) {
    for (const e of (store.entities || [])) pushDedup(e, 0);
  }
  if (includePerception) {
    for (const p of (store.perceived || [])) {
      if (!p) continue;
      const sp = Math.hypot(Number(p.vx) || 0, Number(p.vy) || 0);
      const pz = (p.z != null && Number.isFinite(Number(p.z)))
        ? Number(p.z)
        : (hasRoadNet ? roadHeightAt(store, p.x || 0, p.y || 0, egoZ) : egoZ);
      pushDedup({
        ...p,
        z: pz,
        heading: p.heading ?? (sp > 0.25 ? headingBetweenPoints(0, 0, p.vx || 0, p.vy || 0) : (ego.heading || 0)),
      }, 0.85);
    }
  }
  // 感知模式只看传感器输出：装饰设施是渲染/碰撞体，不是感知目标。
  // 设施量可能上千：有界扫描且动态目标已满时不再收静态物，
  // 避免去重 O(n·m) 在每帧吃掉帧预算（近处动态目标优先已入列）。
  if (mode !== 'perception' && out.length < MAX_ENTITIES) {
    const facs = store.facilities || [];
    const scan = Math.min(facs.length, 1024);
    for (let i = 0; i < scan && out.length < MAX_ENTITIES * 2; i++) {
      pushDedup(facs[i], 0.85);
    }
  }
  out.sort((a, b) => a._dist - b._dist);
  return out.slice(0, MAX_ENTITIES);
}

export function createPerceptionView(scene) {
  // ── 1. 3D 角标框 ──
  const boxPositions = new Float32Array(MAX_ENTITIES * FLOATS_PER_BOX);
  const boxGeo = new THREE.BufferGeometry();
  boxGeo.setAttribute('position', new THREE.BufferAttribute(boxPositions, 3));
  boxGeo.setDrawRange(0, 0);
  const boxMat = new THREE.LineBasicMaterial({
    color: SCENE.percBracket,
    transparent: true,
    opacity: 0.86,
    depthTest: true,
    depthWrite: false,
  });
  const boxMesh = new THREE.LineSegments(boxGeo, boxMat);
  boxMesh.renderOrder = 22;
  boxMesh.frustumCulled = false;
  scene.add(boxMesh);

  // ── 1b. 完整 3D 线框（12 边，按类别着色） ──
  const wirePositions = new Float32Array(MAX_ENTITIES * FLOATS_PER_WIRE);
  const wireColors = new Float32Array(MAX_ENTITIES * FLOATS_PER_WIRE);
  const wireGeo = new THREE.BufferGeometry();
  wireGeo.setAttribute('position', new THREE.BufferAttribute(wirePositions, 3));
  wireGeo.setAttribute('color', new THREE.BufferAttribute(wireColors, 3));
  wireGeo.setDrawRange(0, 0);
  const wireMat = new THREE.LineBasicMaterial({
    vertexColors: true,
    transparent: true,
    opacity: 0.78,
    depthTest: true,
    depthWrite: false,
  });
  const wireMesh = new THREE.LineSegments(wireGeo, wireMat);
  wireMesh.renderOrder = 23;
  wireMesh.frustumCulled = false;
  scene.add(wireMesh);

  // ── 2. 贴地感知目标关联线（从自车外廓地面出发，低不透明度，绝不穿自车后挡风玻璃） ──
  const rayPositions = new Float32Array(MAX_ENTITIES * 2 * 3);
  const rayColors = new Float32Array(MAX_ENTITIES * 2 * 3);
  const rayGeo = new THREE.BufferGeometry();
  rayGeo.setAttribute('position', new THREE.BufferAttribute(rayPositions, 3));
  rayGeo.setAttribute('color', new THREE.BufferAttribute(rayColors, 3));
  rayGeo.setDrawRange(0, 0);
  const rayMat = new THREE.LineBasicMaterial({
    vertexColors: true,
    transparent: true,
    opacity: 0.22,
    depthTest: true,
    depthWrite: false,
  });
  const rayMesh = new THREE.LineSegments(rayGeo, rayMat);
  rayMesh.renderOrder = 21;
  rayMesh.frustumCulled = false;
  scene.add(rayMesh);

  // ── 3. 前保险杠传感器视场扇形（带索引三角扇 + 径向顶点色衰减至 0） ──
  const sweepVertCount = SWEEP_SEGMENTS + 2;
  const sweepPositions = new Float32Array(sweepVertCount * 3);
  const sweepColors = new Float32Array(sweepVertCount * 3);
  const sweepIndices = new Uint16Array(SWEEP_SEGMENTS * 3);
  for (let i = 0; i < SWEEP_SEGMENTS; i++) {
    sweepIndices[i * 3 + 0] = 0;
    sweepIndices[i * 3 + 1] = i + 1;
    sweepIndices[i * 3 + 2] = i + 2;
  }
  const sweepGeo = new THREE.BufferGeometry();
  sweepGeo.setAttribute('position', new THREE.BufferAttribute(sweepPositions, 3));
  sweepGeo.setAttribute('color', new THREE.BufferAttribute(sweepColors, 3));
  sweepGeo.setIndex(new THREE.BufferAttribute(sweepIndices, 1));
  const sweepMat = new THREE.MeshBasicMaterial({
    vertexColors: true,
    transparent: true,
    opacity: 0.14,
    side: THREE.DoubleSide,
    depthTest: true,
    depthWrite: false,
    blending: THREE.AdditiveBlending,
    polygonOffset: true,
    polygonOffsetFactor: -3,
    polygonOffsetUnits: -6,
  });
  const sweepMesh = new THREE.Mesh(sweepGeo, sweepMat);
  sweepMesh.renderOrder = 20;
  sweepMesh.frustumCulled = false;
  scene.add(sweepMesh);

  // 前视视场左右短边界线 (2 段) + 向前传播的距离脉冲弧 (SWEEP_SEGMENTS 段)
  const sweepEdgeSegs = 2 + SWEEP_SEGMENTS;
  const sweepEdgePositions = new Float32Array(sweepEdgeSegs * 2 * 3);
  const sweepEdgeColors = new Float32Array(sweepEdgeSegs * 2 * 3);
  const sweepEdgeGeo = new THREE.BufferGeometry();
  sweepEdgeGeo.setAttribute('position', new THREE.BufferAttribute(sweepEdgePositions, 3));
  sweepEdgeGeo.setAttribute('color', new THREE.BufferAttribute(sweepEdgeColors, 3));
  const sweepEdgeMat = new THREE.LineBasicMaterial({
    vertexColors: true,
    transparent: true,
    opacity: 0.22,
    depthTest: true,
    depthWrite: false,
  });
  const sweepEdgeMesh = new THREE.LineSegments(sweepEdgeGeo, sweepEdgeMat);
  sweepEdgeMesh.renderOrder = 21;
  sweepEdgeMesh.frustumCulled = false;
  scene.add(sweepEdgeMesh);

  // ── 4. 3D LiDAR 点云（柔和圆形精灵 + 真实厘米级尺度） ──
  const pointPositions = new Float32Array(MAX_RADAR_POINTS * 3);
  const pointColors = new Float32Array(MAX_RADAR_POINTS * 3);
  const pointGeo = new THREE.BufferGeometry();
  pointGeo.setAttribute('position', new THREE.BufferAttribute(pointPositions, 3));
  pointGeo.setAttribute('color', new THREE.BufferAttribute(pointColors, 3));
  pointGeo.setDrawRange(0, 0);

  const pointSpriteTex = _createLidarSpriteTexture();
  const pointMat = new THREE.PointsMaterial({
    size: LIDAR_POINT_SIZE,
    sizeAttenuation: true,
    map: pointSpriteTex,
    alphaTest: 0.04,
    vertexColors: true,
    transparent: true,
    opacity: 0.90,
    depthTest: true,
    depthWrite: false,
  });
  const pointMesh = new THREE.Points(pointGeo, pointMat);
  pointMesh.renderOrder = 24;
  pointMesh.frustumCulled = false;
  scene.add(pointMesh);

  // ── 5. 多模态预测贴地渐变 3D 光带（单 Mesh 批处理，零逐帧分配） ──
  const predGroup = new THREE.Group();
  predGroup.name = 'predictionTrajectories';
  scene.add(predGroup);

  const predPositions = new Float32Array(MAX_PRED_VERTS * 3);
  const predColors = new Float32Array(MAX_PRED_VERTS * 4);
  const predIndices = new Uint16Array(MAX_PRED_INDICES);
  const predGeo = new THREE.BufferGeometry();
  predGeo.setAttribute('position', new THREE.BufferAttribute(predPositions, 3));
  predGeo.setAttribute('color', new THREE.BufferAttribute(predColors, 4));
  predGeo.setIndex(new THREE.BufferAttribute(predIndices, 1));
  predGeo.setDrawRange(0, 0);

  const predMat = new THREE.MeshBasicMaterial({
    vertexColors: true,
    transparent: true,
    depthTest: true,
    depthWrite: false,
    side: THREE.DoubleSide,
    polygonOffset: true,
    polygonOffsetFactor: -4,
    polygonOffsetUnits: -8,
  });
  const predMesh = new THREE.Mesh(predGeo, predMat);
  predMesh.renderOrder = 25;
  predMesh.frustumCulled = false;
  predGroup.add(predMesh);

  function _clearPredictions() {
    predGeo.setDrawRange(0, 0);
  }

  function _findMatchedEntity(pred, store) {
    const entities = store.entities || [];
    const objId = pred.object_id ?? pred.id;
    if (objId !== undefined && objId !== null) {
      for (let i = 0; i < entities.length; i++) {
        const cand = entities[i];
        if (_isPerceivableObstacle(cand) && cand.id === objId) return cand;
      }
    }
    const pwx = Number(pred.wx);
    const pwy = Number(pred.wy);
    if (Number.isFinite(pwx) && Number.isFinite(pwy)) {
      let best = null;
      let bestDist = 6.0;
      for (let i = 0; i < entities.length; i++) {
        const cand = entities[i];
        if (!_isPerceivableObstacle(cand)) continue;
        const d = distanceENU(pwx, pwy, cand.x || 0, cand.y || 0);
        if (d <= bestDist) {
          bestDist = d;
          best = cand;
        }
      }
      return best;
    }
    return null;
  }

  function _extractBranchWorldPoints(pred, br, ent, store) {
    if (Array.isArray(br.points) && br.points.length >= 2) {
      return { pts: br.points, hasElevation: true };
    }
    if (Array.isArray(br.world_waypoints) && br.world_waypoints.length >= 2) {
      const wps = br.world_waypoints;
      const firstWp0 = wps[0];
      if (!Array.isArray(firstWp0) || firstWp0.length < 2) return { pts: null, hasElevation: false };

      const pwx = Number(pred.wx);
      const pwy = Number(pred.wy);
      // 防御后端局部 Frenet 参考线截断夹紧幻影：若首预测点距目标真实坐标超过 16m，说明目标超出局部 Frenet 域被截断到自车附近，予以剔除
      if (Number.isFinite(pwx) && Number.isFinite(pwy)) {
        const jumpDist = distanceENU(pwx, pwy, Number(firstWp0[0]) || 0, Number(firstWp0[1]) || 0);
        if (jumpDist > 16.0) return { pts: null, hasElevation: false };
      }

      const out = [];
      let startIdx = 0;
      if (ent && Number.isFinite(ent.x) && Number.isFinite(ent.y)) {
        const [efx, efy] = forwardENU(finiteOr(ent.heading, 0));
        const frontOff = dimensionOr(ent.length, 4.6, 30) * 0.35;
        const ax = ent.x + efx * frontOff;
        const ay = ent.y + efy * frontOff;
        while (startIdx < wps.length - 1) {
          const wx0 = Number(wps[startIdx]?.[0]);
          const wy0 = Number(wps[startIdx]?.[1]);
          if (!Number.isFinite(wx0) || !Number.isFinite(wy0)) { startIdx++; continue; }
          if ((wx0 - ax) * efx + (wy0 - ay) * efy >= 0.35) break;
          startIdx++;
        }
        const firstWp = wps[startIdx];
        if (firstWp && distanceENU(ax, ay, Number(firstWp[0]) || 0, Number(firstWp[1]) || 0) <= 12.0) {
          out.push([ax, ay]);
        }
      } else if (Number.isFinite(pwx) && Number.isFinite(pwy)) {
        if (distanceENU(pwx, pwy, Number(firstWp0[0]) || 0, Number(firstWp0[1]) || 0) <= 12.0) {
          out.push([pwx, pwy]);
        }
      }

      for (let k = startIdx; k < wps.length; k++) {
        const wp = wps[k];
        if (Array.isArray(wp) && wp.length >= 2) {
          out.push([Number(wp[0]), Number(wp[1])]);
        }
      }
      return { pts: out, hasElevation: false };
    }
    if (Array.isArray(br.waypoints) && br.waypoints.length >= 2 && store.ego) {
      const ego = store.ego;
      const [fx, fy] = forwardENU(finiteOr(ego.heading, 0));
      const out = [];
      for (let k = 0; k < br.waypoints.length; k++) {
        const wp = br.waypoints[k];
        if (!Array.isArray(wp) || wp.length < 2) continue;
        const bx = Number(wp[0]);
        const by = Number(wp[1]);
        if (!Number.isFinite(bx) || !Number.isFinite(by)) continue;
        out.push([ego.x + fx * bx - fy * by, ego.y + fy * bx + fx * by]);
      }
      return { pts: out, hasElevation: false };
    }
    return { pts: null, hasElevation: false };
  }

  function _sampleBranchPoints(rawPts, store, hasElevation = false, seedGroundZ = undefined) {
    const raw3d = [];
    let prevGroundZ = Number.isFinite(Number(seedGroundZ)) ? Number(seedGroundZ) : undefined;
    for (let i = 0; i < rawPts.length; i++) {
      const pt = rawPts[i];
      if (!pt) continue;
      const px = Number(pt[0]);
      const py = Number(pt[1]);
      if (!Number.isFinite(px) || !Number.isFinite(py)) continue;
      const baseZ = (hasElevation && pt.length >= 3 && Number.isFinite(Number(pt[2])))
        ? Number(pt[2])
        : roadHeightAt(store, px, py, prevGroundZ);
      prevGroundZ = baseZ;
      const [tx, ty, tz] = worldToThree(px, py, baseZ + PRED_LIFT_M);
      raw3d.push(new THREE.Vector3(tx, ty, tz));
    }
    if (raw3d.length < 2) return [];
    if (raw3d[0].distanceTo(raw3d[raw3d.length - 1]) < 0.5) return [];

    if (raw3d.length === 2) {
      const a = raw3d[0], b = raw3d[1];
      const steps = 10;
      const out = [];
      for (let s = 0; s <= steps; s++) {
        const t = s / steps;
        out.push({
          x: a.x + (b.x - a.x) * t,
          y: a.y + (b.y - a.y) * t,
          z: a.z + (b.z - a.z) * t,
        });
      }
      return out;
    }

    const subdiv = Math.max(12, Math.min(28, (raw3d.length - 1) * 6));
    const curve = new THREE.CatmullRomCurve3(raw3d, false, 'centripetal', 0.5);
    return curve.getPoints(subdiv);
  }

  function _syncPredictions(store, pres) {
    const showPred = !store.layerVisibility || store.layerVisibility.predictions !== false;
    if (!showPred || !Array.isArray(store.predictions) || store.predictions.length === 0) {
      predGroup.visible = false;
      _clearPredictions();
      return;
    }
    predGroup.visible = true;

    const wScale = store.isBev ? BEV_PRED_WIDTH_SCALE : 1.0;
    let vCursor = 0;
    let iCursor = 0;

    // 限量：最多画离自车最近的 24 个目标的预测（无坐标的排后面），
    // 多目标场景不让丝带糊成一团；顶点缓冲上限仍是硬兜底。
    let preds = store.predictions;
    if (preds.length > 24 && store.ego) {
      const ex = finiteOr(store.ego.x, 0);
      const ey = finiteOr(store.ego.y, 0);
      preds = preds.slice().sort((a, b) => {
        const da = (a && finiteOrNull(a.wx) !== null && finiteOrNull(a.wy) !== null)
          ? Math.hypot(a.wx - ex, a.wy - ey) : Infinity;
        const db = (b && finiteOrNull(b.wx) !== null && finiteOrNull(b.wy) !== null)
          ? Math.hypot(b.wx - ex, b.wy - ey) : Infinity;
        return da - db;
      }).slice(0, 24);
    } else if (preds.length > 24) {
      preds = preds.slice(0, 24);
    }

    for (let p = 0; p < preds.length; p++) {
      const pred = preds[p];
      if (!pred) continue;
      const branches = Array.isArray(pred.branches)
        ? pred.branches
        : (Array.isArray(pred.trajectories) ? pred.trajectories : null);
      if (!branches || branches.length === 0) continue;

      let maxProb = 0;
      for (let b = 0; b < branches.length; b++) {
        const pr = finiteOrNull(branches[b]?.probability ?? branches[b]?.prob);
        if (pr !== null && pr >= 0 && pr <= 1 && pr > maxProb) maxProb = pr;
      }

      const matchedEnt = _findMatchedEntity(pred, store);
      if (!matchedEnt && store.ego && Number.isFinite(Number(pred.wx)) && Number.isFinite(Number(pred.wy))) {
        if (distanceENU(Number(pred.wx), Number(pred.wy), store.ego.x || 0, store.ego.y || 0) < 3.5) {
          continue;
        }
      }
      let isOpposing = false;
      if (matchedEnt && store.ego) {
        const [efx, efy] = forwardENU(finiteOr(store.ego.heading, 0));
        const [tfx, tfy] = forwardENU(finiteOr(matchedEnt.heading, 0));
        isOpposing = (efx * tfx + efy * tfy) < -0.35;
      }

      // 每目标最多 3 条模态（按概率降序），其余是底噪不画。
      const orderedBranches = branches.length > 3
        ? branches.slice().sort((a, b) =>
            (finiteOr(b && (b.probability ?? b.prob), -1)
             - finiteOr(a && (a.probability ?? a.prob), -1))).slice(0, 3)
        : branches;
      for (let b = 0; b < orderedBranches.length; b++) {
        const br = orderedBranches[b];
        if (!br) continue;

        const mode = br.mode || br.intent || 'lane_keep';
        // 概率缺失/越界不编造 0.5：probVal=null，alpha 走中性档，
        // 次模态过滤只对真实概率生效；主模态判定退到第一条。
        const rawProb = finiteOrNull(br.probability ?? br.prob);
        const probVal = (rawProb !== null && rawProb >= 0 && rawProb <= 1) ? rawProb : null;
        const isPrimary = probVal !== null
          ? probVal >= maxProb - 1e-3
          : b === 0;
        if (!isPrimary && probVal !== null && probVal < MIN_SECONDARY_PROB) continue;
        if (!isPrimary && isOpposing && String(mode).startsWith('cut_in')) continue;

        const { pts: rawPts, hasElevation } = _extractBranchWorldPoints(pred, br, matchedEnt, store);
        if (!rawPts || rawPts.length < 2) continue;

        const seedGroundZ = (matchedEnt && matchedEnt.z != null && Number.isFinite(Number(matchedEnt.z)))
          ? Number(matchedEnt.z)
          : ((store.ego && Number.isFinite(Number(store.ego.z))) ? Number(store.ego.z) : undefined);
        const pts = _sampleBranchPoints(rawPts, store, hasElevation, seedGroundZ);
        const n = pts.length;
        if (n < 2) continue;
        if (vCursor + n * 2 > MAX_PRED_VERTS || iCursor + (n - 1) * 6 > MAX_PRED_INDICES) break;

        const hex = PREDICTION_COLORS[mode] || PREDICTION_COLORS.default;
        const [baseR, baseG, baseB] = desaturateRgb(
          _hexToRgb01(hex), pres.saturation);

        const wStart = (isPrimary ? PRIMARY_WIDTH_START : SECONDARY_WIDTH_START) * wScale;
        const wEnd = (isPrimary ? PRIMARY_WIDTH_END : SECONDARY_WIDTH_END) * wScale;
        const probTerm = probVal === null ? 0.14 : 0.28 * Math.max(0.1, probVal);
        const alphaStart = (isPrimary ? (0.66 + probTerm) : (0.38 + probTerm)) * pres.opacity;
        const alphaEnd = (isPrimary ? 0.08 : 0.03) * pres.opacity;

        const baseVert = vCursor;
        for (let i = 0; i < n; i++) {
          const cur = pts[i];
          const prev = pts[Math.max(0, i - 1)];
          const next = pts[Math.min(n - 1, i + 1)];
          const dx = next.x - prev.x;
          const dz = next.z - prev.z;
          const [nx, nz] = tangentToNormal(dx, dz);

          const u = i / (n - 1);
          let width = wStart + (wEnd - wStart) * u;
          // 末端收尖为平滑导向箭头尖端
          if (u > 0.86) {
            const tipU = (u - 0.86) / 0.14;
            width = tipU < 0.28
              ? wEnd * (1.0 + 0.55 * (tipU / 0.28))
              : wEnd * 1.55 * (1.0 - (tipU - 0.28) / 0.72);
          }
          const halfW = Math.max(0.004, width * 0.5);

          const [lx, , lz] = offsetAlongNormal(cur.x, cur.z, nx, nz, -halfW);
          const [rx, , rz] = offsetAlongNormal(cur.x, cur.z, nx, nz, halfW);

          // 起点略提亮，沿远端地平线平滑衰减 alpha
          const glowBoost = (1.0 - u) * 0.22;
          const cr = Math.min(1.0, baseR + glowBoost);
          const cg = Math.min(1.0, baseG + glowBoost);
          const cb = Math.min(1.0, baseB + glowBoost);
          const alpha = alphaStart * (1.0 - u * 0.90) + alphaEnd * (u * 0.90);

          const vp = vCursor * 3;
          const vc = vCursor * 4;
          predPositions[vp + 0] = lx;
          predPositions[vp + 1] = cur.y;
          predPositions[vp + 2] = lz;
          predColors[vc + 0] = cr;
          predColors[vc + 1] = cg;
          predColors[vc + 2] = cb;
          predColors[vc + 3] = alpha;

          predPositions[vp + 3] = rx;
          predPositions[vp + 4] = cur.y;
          predPositions[vp + 5] = rz;
          predColors[vc + 4] = cr;
          predColors[vc + 5] = cg;
          predColors[vc + 6] = cb;
          predColors[vc + 7] = alpha;

          vCursor += 2;
        }

        for (let i = 0; i < n - 1; i++) {
          const a = baseVert + i * 2;
          const bIdx = a + 1;
          const c = a + 2;
          const d = a + 3;
          predIndices[iCursor++] = a;
          predIndices[iCursor++] = bIdx;
          predIndices[iCursor++] = c;
          predIndices[iCursor++] = bIdx;
          predIndices[iCursor++] = d;
          predIndices[iCursor++] = c;
        }
      }
    }

    predGeo.attributes.position.needsUpdate = true;
    predGeo.attributes.color.needsUpdate = true;
    predGeo.index.needsUpdate = true;
    predGeo.setDrawRange(0, iCursor);
  }

  function _updatePointCloud(ego, entities, store, pres) {
    let pIdx = 0;
    const egoZ = ego.z || 0;

    const pushThreePt = (tx, ty, tz, r, g, b) => {
      if (pIdx >= MAX_RADAR_POINTS) return;
      if (!Number.isFinite(tx) || !Number.isFinite(ty) || !Number.isFinite(tz)) return;
      const base = pIdx * 3;
      pointPositions[base + 0] = tx;
      pointPositions[base + 1] = ty;
      pointPositions[base + 2] = tz;
      const [dr, dg, db] = desaturateRgb([r, g, b], pres.saturation);
      pointColors[base + 0] = dr;
      pointColors[base + 1] = dg;
      pointColors[base + 2] = db;
      pIdx++;
    };

    if (Array.isArray(store.pointCloud) && store.pointCloud.length > 0) {
      // 超量时等距抽样覆盖全场（旧实现截断前 4096 点，远场整片消失）；
      // NaN/缺失点跳过，不落到原点编造回波。
      const stride = Math.max(1, Math.ceil(store.pointCloud.length / MAX_RADAR_POINTS));
      for (let i = 0; i < store.pointCloud.length; i += stride) {
        if (pIdx >= MAX_RADAR_POINTS) break;
        const pt = store.pointCloud[i];
        if (!pt) continue;
        const wx = finiteOrNull(pt.x ?? pt[0]);
        const wy = finiteOrNull(pt.y ?? pt[1]);
        const wz = finiteOrNull(pt.z ?? pt[2]);
        if (wx === null || wy === null || wz === null) continue;
        const [tx, ty, tz] = worldToThree(wx, wy, wz);
        const relZ = Math.max(0, wz - egoZ);

        // 连续高度梯度：地面深青 → 车身青绿 → 高处柔和暖琥珀（杜绝亮黄方块）
        let r, g, b;
        if (relZ < 0.22) {
          r = 0.08; g = 0.42; b = 0.54;
        } else if (relZ < 1.35) {
          const t = (relZ - 0.22) / 1.13;
          r = 0.02 + 0.06 * t;
          g = 0.80 + 0.14 * t;
          b = 0.92 - 0.20 * t;
        } else {
          const t = Math.min(1.0, (relZ - 1.35) / 1.85);
          r = 0.08 + 0.82 * t;
          g = 0.94 - 0.22 * t;
          b = 0.72 - 0.40 * t;
        }
        pushThreePt(tx, ty, tz, r, g, b);
      }
    } else {
      // 无原始点云流时：在感知目标朝向自车的保险杠与侧翼表面合成精细双线束 LiDAR 扫描轮廓点
      const [ego3X, , ego3Z] = worldToThree(ego.x, ego.y, egoZ);
      const bumperRatios = [-0.86, -0.57, -0.29, 0.0, 0.29, 0.57, 0.86];
      const flankRatios = [-0.72, -0.36, 0.0, 0.36, 0.72];
      const cabinRatios = [-0.54, -0.18, 0.18, 0.54];

      // 合成轮廓点只给最近 32 个目标（entities 已按距离排序）：
      // 远处目标有框无点，不糊团也不浪费点预算。
      const maxScanEntities = Math.min(entities.length, 32);
      for (let i = 0; i < maxScanEntities; i++) {
        const ent = entities[i];
        if (!_isPerceivableObstacle(ent)) continue;
        const dist = distanceENU(ego.x, ego.y, ent.x || 0, ent.y || 0);
        if (dist > 55 || dist < 0.3) continue;

        const { halfL, halfW, vehH } = _entityDims(ent);
        const entGroundZ = finiteOrNull(ent.z) !== null ? ent.z : roadHeightAt(store, ent.x || 0, ent.y || 0, egoZ);
        const [cx, cy, cz] = worldToThree(ent.x || 0, ent.y || 0, entGroundZ + VEHICLE_GROUND_Y);

        const [efx, efy] = forwardENU(finiteOr(ent.heading, 0));
        const [fwdX, , fwdZ] = worldToThree(efx, efy, 0);
        const [normX, normZ] = tangentToNormal(fwdX, fwdZ);

        const toEgoX = ego3X - cx;
        const toEgoZ = ego3Z - cz;
        const faceLong = (toEgoX * fwdX + toEgoZ * fwdZ) >= 0 ? 1 : -1;
        const faceLat = (toEgoX * normX + toEgoZ * normZ) >= 0 ? 1 : -1;

        const fade = Math.max(0.42, 1.0 - dist / 90);
        const etype = ent.kind || ent.type || 'car';
        const isSlenderStatic = etype === 'pole' || etype === 'tree' || etype === 'bollard' ||
          etype === 'wheel_stop' || (Math.max(halfL, halfW) <= 0.65 && vehH >= 2.0);
        if (isSlenderStatic) {
          // 细长静态设施（路灯杆/行道树/防撞柱）：仅在柱面实际直径内沿垂向采样紧凑回波点，避免渲染水平车头宽点阵
          const colHeights = [0.12, 0.28, 0.48, 0.68, 0.86];
          const surfX = cx + faceLong * (halfL * 0.72) * fwdX;
          const surfZ = cz + faceLong * (halfL * 0.72) * fwdZ;
          const arcRatios = [-0.55, 0.0, 0.55];
          for (let h = 0; h < colHeights.length; h++) {
            const yy = cy + vehH * colHeights[h];
            for (let k = 0; k < arcRatios.length; k++) {
              const [px, , pz] = offsetAlongNormal(surfX, surfZ, normX, normZ, arcRatios[k] * halfW * 0.75);
              pushThreePt(px, yy, pz, 0.05 * fade, 0.88 * fade, 0.82 * fade);
            }
          }
          continue;
        }

        const yBand1 = cy + vehH * 0.28;
        const yBand2 = cy + vehH * 0.54;
        const yBand3 = cy + vehH * 0.78;

        // 受照前/后保险杠双层水平激光线束
        const bumperCenterX = cx + faceLong * halfL * fwdX;
        const bumperCenterZ = cz + faceLong * halfL * fwdZ;
        for (let k = 0; k < bumperRatios.length; k++) {
          const lat = bumperRatios[k] * halfW;
          const [px, , pz] = offsetAlongNormal(bumperCenterX, bumperCenterZ, normX, normZ, lat);
          pushThreePt(px, yBand1, pz, 0.02 * fade, 0.84 * fade, 0.86 * fade);
          pushThreePt(px, yBand2, pz, 0.06 * fade, 0.94 * fade, 0.78 * fade);
        }

        // 受照侧翼双层水平激光线束（仅在存在侧向视角夹角时可见）
        const flankDot = Math.abs(toEgoX * normX + toEgoZ * normZ) / (dist || 1);
        if (flankDot > 0.06) {
          for (let k = 0; k < flankRatios.length; k++) {
            const lon = flankRatios[k] * halfL;
            const baseX = cx + lon * fwdX;
            const baseZ = cz + lon * fwdZ;
            const [px, , pz] = offsetAlongNormal(baseX, baseZ, normX, normZ, faceLat * halfW);
            pushThreePt(px, yBand1, pz, 0.02 * fade, 0.80 * fade, 0.84 * fade);
            pushThreePt(px, yBand2, pz, 0.06 * fade, 0.92 * fade, 0.76 * fade);
          }
        }

        // 舱体肩线/风挡受照微弱回波点
        const cabinCenterX = cx + faceLong * (halfL * 0.62) * fwdX;
        const cabinCenterZ = cz + faceLong * (halfL * 0.62) * fwdZ;
        for (let k = 0; k < cabinRatios.length; k++) {
          const lat = cabinRatios[k] * (halfW * 0.82);
          const [px, , pz] = offsetAlongNormal(cabinCenterX, cabinCenterZ, normX, normZ, lat);
          pushThreePt(px, yBand3, pz, 0.10 * fade, 0.95 * fade, 0.84 * fade);
        }
      }
    }

    pointGeo.attributes.position.needsUpdate = true;
    pointGeo.attributes.color.needsUpdate = true;
    pointGeo.setDrawRange(0, pIdx);
  }

  let _frame = 0;

  function update(store, _now) {
    const pres = presentationOf(store);
    // stale/disconnected/unknown：脉冲相位冻结，不继续假动画。
    if (pres.animate) _frame++;
    const ego = store.ego;
    const showPerc = !store.layerVisibility || store.layerVisibility.perception !== false;

    // 1. 同步多模态预测贴地光带
    _syncPredictions(store, pres);

    if (!ego || finiteOrNull(ego.x) === null || finiteOrNull(ego.y) === null || !showPerc) {
      boxMesh.visible = false;
      wireMesh.visible = false;
      rayMesh.visible = false;
      sweepMesh.visible = false;
      sweepEdgeMesh.visible = false;
      pointMesh.visible = false;
      pointGeo.setDrawRange(0, 0);
      return;
    }

    boxMesh.visible = true;
    wireMesh.visible = true;
    rayMesh.visible = true;
    sweepMesh.visible = true;
    sweepEdgeMesh.visible = true;
    pointMesh.visible = true;

    const isNight = !!(store.env && (store.env.isNight || store.env.lighting === 'night'));
    // 全层一致降级：框/线框/关联线/视场/点云同乘新鲜度透明度比。
    sweepMat.opacity = (isNight ? 0.14 : 0.22) * pres.opacity;
    boxMat.opacity = 0.86 * pres.opacity;
    wireMat.opacity = 0.78 * pres.opacity;
    rayMat.opacity = 0.22 * pres.opacity;
    sweepEdgeMat.opacity = 0.22 * pres.opacity;
    pointMat.opacity = 0.90 * pres.opacity;

    const entities = _gatherPerceptionTargets(ego, store);
    const count = Math.min(entities.length, MAX_ENTITIES);

    // 2. 角标框只给 60m 内目标（entities 按距离排序，取前缀）：
    // 远处只留完整线框一层，分级而不是全叠。线框颜色按
    // 距离/置信度/动静态分级（emphasisOf）+ 新鲜度去饱和。
    let bracketCount = 0;
    while (bracketCount < count && (entities[bracketCount]._dist ?? 0) <= 60) bracketCount++;
    _updateBrackets(ego, entities, bracketCount, store, boxPositions);
    boxGeo.attributes.position.needsUpdate = true;
    boxGeo.setDrawRange(0, bracketCount * VERTICES_PER_BOX);

    _updateWireframes(ego, entities, count, store, wirePositions, wireColors, pres);
    wireGeo.attributes.position.needsUpdate = true;
    wireGeo.attributes.color.needsUpdate = true;
    wireGeo.setDrawRange(0, count * VERTS_PER_WIRE);

    // 3. 关联线只给最近 24 个目标，防多目标蜘蛛网糊团。
    const rayCount = Math.min(count, 24);
    _updateRays(ego, entities, rayCount, store, rayPositions, rayColors, pres);
    rayGeo.attributes.position.needsUpdate = true;
    rayGeo.attributes.color.needsUpdate = true;
    rayGeo.setDrawRange(0, rayCount * 2);

    // 4. 更新前保险杠传感器视场包络与脉冲弧（stale 时相位已冻结）
    _updateSweep(ego, store, _frame, sweepPositions, sweepColors, sweepEdgePositions, sweepEdgeColors, pres);
    sweepGeo.attributes.position.needsUpdate = true;
    sweepGeo.attributes.color.needsUpdate = true;
    sweepEdgeGeo.attributes.position.needsUpdate = true;
    sweepEdgeGeo.attributes.color.needsUpdate = true;

    // 5. 更新精细 LiDAR 点云
    _updatePointCloud(ego, entities, store, pres);
  }

  function clear() {
    boxGeo.setDrawRange(0, 0);
    wireGeo.setDrawRange(0, 0);
    rayGeo.setDrawRange(0, 0);
    pointGeo.setDrawRange(0, 0);
    _clearPredictions();
    boxMesh.visible = false;
    wireMesh.visible = false;
    rayMesh.visible = false;
    sweepMesh.visible = false;
    sweepEdgeMesh.visible = false;
    pointMesh.visible = false;
    predGroup.visible = false;
  }

  function dispose() {
    clear();
    scene.remove(boxMesh);
    scene.remove(wireMesh);
    scene.remove(rayMesh);
    scene.remove(sweepMesh);
    scene.remove(sweepEdgeMesh);
    scene.remove(pointMesh);
    scene.remove(predGroup);
    boxGeo.dispose();
    boxMat.dispose();
    wireGeo.dispose();
    wireMat.dispose();
    rayGeo.dispose();
    rayMat.dispose();
    sweepGeo.dispose();
    sweepMat.dispose();
    sweepEdgeGeo.dispose();
    sweepEdgeMat.dispose();
    pointGeo.dispose();
    pointMat.dispose();
    pointSpriteTex?.dispose?.();
    predGeo.dispose();
    predMat.dispose();
  }

  return { update, clear, dispose };
}

// ── 内部几何更新函数 ──

function _updateBrackets(ego, entities, count, store, positions) {
  for (let i = 0; i < count; i++) {
    const ent = entities[i];
    const bi = i * FLOATS_PER_BOX;
    if (!_isPerceivableObstacle(ent)) {
      for (let j = 0; j < FLOATS_PER_BOX; j++) positions[bi + j] = 0;
      continue;
    }

    const dist = distanceENU(ego.x, ego.y, ent.x || 0, ent.y || 0);
    if (dist > 95 || dist < 0.3) {
      for (let j = 0; j < FLOATS_PER_BOX; j++) positions[bi + j] = 0;
      continue;
    }

    const { halfL: rawHalfL, halfW: rawHalfW, vehH } = _entityDims(ent);
    const halfL = rawHalfL + 0.08;
    const halfW = rawHalfW + 0.06;

    const minDim = Math.min(halfL * 2, halfW * 2);
    const cl = Math.max(0.06, Math.min(CORNER_LEN, minDim * 0.24));
    const clV = Math.max(0.04, Math.min(cl, vehH * 0.45));

    const entZ = finiteOrNull(ent.z) !== null ? ent.z : roadHeightAt(store, ent.x || 0, ent.y || 0, ego.z);
    const [cx, cyRaw, cz] = worldToThree(ent.x || 0, ent.y || 0, entZ + VEHICLE_GROUND_Y);
    const bottomY = cyRaw + 0.04;
    const roofY = cyRaw + vehH + 0.04;

    const [efx, efy] = forwardENU(finiteOr(ent.heading, 0));
    const [fwdX, , fwdZ] = worldToThree(efx, efy, 0);
    const [normX, normZ] = tangentToNormal(fwdX, fwdZ);

    // 4 个角点：[前/后偏移 (沿 fwd), 右/左偏移 (沿右侧法线 norm)]
    const cornerOffsets = [
      [ halfL, -halfW], // front-left
      [ halfL,  halfW], // front-right
      [-halfL,  halfW], // back-right
      [-halfL, -halfW], // back-left
    ];

    let idx = 0;
    const writeCorners = (planeY, isTop) => {
      const vDir = isTop ? -1 : 1;
      for (let c = 0; c < cornerOffsets.length; c++) {
        const [foff, roff] = cornerOffsets[c];
        const longX = cx + foff * fwdX;
        const longZ = cz + foff * fwdZ;
        const [cx3, , cz3] = offsetAlongNormal(longX, longZ, normX, normZ, roff);

        const inFwd = -Math.sign(foff);
        const inNorm = -Math.sign(roff);
        const [latEndX, , latEndZ] = offsetAlongNormal(cx3, cz3, normX, normZ, inNorm * cl);

        // 1) 垂直短臂（按实体高度缩放，防止矮物体角标倒置穿插）
        positions[bi + idx++] = cx3; positions[bi + idx++] = planeY;             positions[bi + idx++] = cz3;
        positions[bi + idx++] = cx3; positions[bi + idx++] = planeY + vDir * clV; positions[bi + idx++] = cz3;

        // 2) 纵向向内短臂
        positions[bi + idx++] = cx3;                   positions[bi + idx++] = planeY; positions[bi + idx++] = cz3;
        positions[bi + idx++] = cx3 + inFwd * cl * fwdX; positions[bi + idx++] = planeY; positions[bi + idx++] = cz3 + inFwd * cl * fwdZ;

        // 3) 横向向内短臂
        positions[bi + idx++] = cx3;     positions[bi + idx++] = planeY; positions[bi + idx++] = cz3;
        positions[bi + idx++] = latEndX; positions[bi + idx++] = planeY; positions[bi + idx++] = latEndZ;
      }
    };

    writeCorners(roofY, true);
    writeCorners(bottomY, false);
  }
}

/** 完整 3D 线框：8 顶点 / 12 边，按类别着色，给感知目标一个清晰的立体外框。 */
const _wireCornerX = new Float64Array(8);
const _wireCornerZ = new Float64Array(8);

function _updateWireframes(ego, entities, count, store, positions, colors, pres) {
  const cornerX = _wireCornerX;
  const cornerZ = _wireCornerZ;
  for (let i = 0; i < count; i++) {
    const ent = entities[i];
    const bi = i * FLOATS_PER_WIRE;
    if (!_isPerceivableObstacle(ent)) {
      for (let j = 0; j < FLOATS_PER_WIRE; j++) { positions[bi + j] = 0; colors[bi + j] = 0; }
      continue;
    }
    const dist = distanceENU(ego.x, ego.y, ent.x || 0, ent.y || 0);
    if (dist > 95 || dist < 0.3) {
      for (let j = 0; j < FLOATS_PER_WIRE; j++) { positions[bi + j] = 0; colors[bi + j] = 0; }
      continue;
    }

    const { halfL, halfW, vehH } = _entityDims(ent);
    const entZ = finiteOrNull(ent.z) !== null ? ent.z : roadHeightAt(store, ent.x || 0, ent.y || 0, ego.z);
    const [cx, cyRaw, cz] = worldToThree(ent.x || 0, ent.y || 0, entZ + VEHICLE_GROUND_Y);
    const bottomY = cyRaw + 0.05;
    const roofY = cyRaw + vehH + 0.05;

    const [efx, efy] = forwardENU(finiteOr(ent.heading, 0));
    const [fwdX, , fwdZ] = worldToThree(efx, efy, 0);
    const [normX, normZ] = tangentToNormal(fwdX, fwdZ);

    // 底环 0..3（前左/前右/后右/后左），顶环 4..7 同序
    const offsets = [[halfL, -halfW], [halfL, halfW], [-halfL, halfW], [-halfL, -halfW]];
    for (let c = 0; c < 4; c++) {
      const [foff, roff] = offsets[c];
      const longX = cx + foff * fwdX;
      const longZ = cz + foff * fwdZ;
      const [px, , pz] = offsetAlongNormal(longX, longZ, normX, normZ, roff);
      cornerX[c] = px; cornerZ[c] = pz;
      cornerX[c + 4] = px; cornerZ[c + 4] = pz;
    }

    const [r, g, b] = desaturateRgb(
      _hexToRgb01(_perceptionClassColor(ent)),
      pres.saturation, emphasisOf(ent, dist));
    let idx = 0;
    for (let e = 0; e < WIRE_EDGES.length; e++) {
      const [a, bb] = WIRE_EDGES[e];
      const ay = a < 4 ? bottomY : roofY;
      const by = bb < 4 ? bottomY : roofY;
      positions[bi + idx] = cornerX[a]; positions[bi + idx + 1] = ay; positions[bi + idx + 2] = cornerZ[a]; idx += 3;
      positions[bi + idx] = cornerX[bb]; positions[bi + idx + 1] = by; positions[bi + idx + 2] = cornerZ[bb]; idx += 3;
      colors[bi + idx - 6] = r; colors[bi + idx - 5] = g; colors[bi + idx - 4] = b;
      colors[bi + idx - 3] = r; colors[bi + idx - 2] = g; colors[bi + idx - 1] = b;
    }
  }
}

function _updateRays(ego, entities, count, store, positions, colors, pres) {
  const egoGroundZ = (ego.z != null) ? ego.z : roadHeightAt(store, ego.x, ego.y, ego.z);
  const [ex, ey, ez] = worldToThree(ego.x, ego.y, egoGroundZ + VEHICLE_GROUND_Y + RAY_ABOVE_ROAD_M);
  const [efx, efy] = forwardENU(finiteOr(ego.heading, 0));
  const [egoFwdX, , egoFwdZ] = worldToThree(efx, efy, 0);
  const egoHalfL = (ego.length || 4.6) * 0.5;
  const [fovR, fovG, fovB] = desaturateRgb(_hexToRgb01(SCENE.percFov), pres.saturation);
  const [brkR, brkG, brkB] = desaturateRgb(_hexToRgb01(SCENE.percBracket), pres.saturation);

  for (let i = 0; i < count; i++) {
    const ent = entities[i];
    const baseIdx = i * 6;
    if (!_isPerceivableObstacle(ent)) {
      for (let j = 0; j < 6; j++) { positions[baseIdx + j] = 0; colors[baseIdx + j] = 0; }
      continue;
    }

    const dist = distanceENU(ego.x, ego.y, ent.x || 0, ent.y || 0);
    const entGroundZ = finiteOrNull(ent.z) !== null ? ent.z : roadHeightAt(store, ent.x || 0, ent.y || 0, egoGroundZ);
    const [tx, ty, tz] = worldToThree(ent.x || 0, ent.y || 0, entGroundZ + VEHICLE_GROUND_Y + RAY_ABOVE_ROAD_M);

    const dirX = (tx - ex) / (dist || 1);
    const dirZ = (tz - ez) / (dist || 1);
    const forwardDot = dirX * egoFwdX + dirZ * egoFwdZ;

    // 仅对自车前向/侧前方视场内 (forwardDot >= -0.10) 且距离适中的目标绘制贴地弱连线
    if (dist > 75 || dist < 1.2 || forwardDot < -0.10) {
      for (let j = 0; j < 6; j++) { positions[baseIdx + j] = 0; colors[baseIdx + j] = 0; }
      continue;
    }

    const { halfL: targetHalfL } = _entityDims(ent);
    const startOff = egoHalfL + 0.55;
    const endOff = Math.max(startOff, dist - targetHalfL - 0.35);
    const atten = Math.max(0.28, 1.0 - dist / 85);

    positions[baseIdx + 0] = ex + dirX * startOff;
    positions[baseIdx + 1] = ey;
    positions[baseIdx + 2] = ez + dirZ * startOff;
    colors[baseIdx + 0] = fovR * 0.82 * atten;
    colors[baseIdx + 1] = fovG * 0.82 * atten;
    colors[baseIdx + 2] = fovB * 0.82 * atten;

    positions[baseIdx + 3] = ex + dirX * endOff;
    positions[baseIdx + 4] = ty;
    positions[baseIdx + 5] = ez + dirZ * endOff;
    colors[baseIdx + 3] = brkR * atten;
    colors[baseIdx + 4] = brkG * atten;
    colors[baseIdx + 5] = brkB * atten;
  }
}

function _updateSweep(ego, store, frame, positions, colors, edgePositions, edgeColors, pres) {
  const heading = finiteOr(ego.heading, 0);
  const halfFov = Math.PI * 38 / 180;
  const sweepStart = heading - halfFov;
  const sweepEnd = heading + halfFov;

  const egoHalfL = (ego.length || 4.6) * 0.5;
  const [efx, efy] = forwardENU(heading);
  const bumperEnuX = ego.x + efx * egoHalfL;
  const bumperEnuY = ego.y + efy * egoHalfL;
  const egoGroundZ = (ego.z != null) ? ego.z : roadHeightAt(store, bumperEnuX, bumperEnuY);
  const sweepSurfaceZ = egoGroundZ + VEHICLE_GROUND_Y + SWEEP_ABOVE_ROAD_M;
  const [bx, by, bz] = worldToThree(bumperEnuX, bumperEnuY, sweepSurfaceZ);

  const [fovR, fovG, fovB] = desaturateRgb(_hexToRgb01(SCENE.percFov), pres.saturation);

  // 扇形中心顶点（前保险杠正中央，径向亮度最高，向外缘平滑衰减至 0）
  positions[0] = bx;
  positions[1] = by;
  positions[2] = bz;
  colors[0] = fovR;
  colors[1] = fovG;
  colors[2] = fovB;

  const sweepZOffset = VEHICLE_GROUND_Y + SWEEP_ABOVE_ROAD_M;
  for (let i = 0; i <= SWEEP_SEGMENTS; i++) {
    const t = sweepStart + (sweepEnd - sweepStart) * (i / SWEEP_SEGMENTS);
    const [fx, fy] = forwardENU(t);
    const tipX = bumperEnuX + fx * SWEEP_RADIUS;
    const tipY = bumperEnuY + fy * SWEEP_RADIUS;
    const rawTipZ = roadHeightAt(store, tipX, tipY, egoGroundZ);
    const clampedTipZ = Math.abs(rawTipZ - egoGroundZ) <= 1.2 ? rawTipZ : egoGroundZ;
    const tipZ = clampedTipZ + sweepZOffset;
    const [px, py, pz] = worldToThree(tipX, tipY, tipZ);
    const vi = (i + 1) * 3;
    positions[vi + 0] = px;
    positions[vi + 1] = py;
    positions[vi + 2] = pz;
    colors[vi + 0] = 0;
    colors[vi + 1] = 0;
    colors[vi + 2] = 0;
  }

  // 左右短视场边界线（长 18m，远端顶点色衰减至 0）
  const [fxL, fyL] = forwardENU(sweepEnd);
  const bLx = bumperEnuX + fxL * BOUNDARY_RAY_LEN;
  const bLy = bumperEnuY + fyL * BOUNDARY_RAY_LEN;
  const [lx, ly, lz] = worldToThree(bLx, bLy, roadHeightAt(store, bLx, bLy, egoGroundZ) + sweepZOffset);
  const [fxR, fyR] = forwardENU(sweepStart);
  const bRx = bumperEnuX + fxR * BOUNDARY_RAY_LEN;
  const bRy = bumperEnuY + fyR * BOUNDARY_RAY_LEN;
  const [rx, ry, rz] = worldToThree(bRx, bRy, roadHeightAt(store, bRx, bRy, egoGroundZ) + sweepZOffset);

  edgePositions[0] = bx; edgePositions[1] = by; edgePositions[2] = bz;
  edgeColors[0] = fovR;  edgeColors[1] = fovG;  edgeColors[2] = fovB;
  edgePositions[3] = lx; edgePositions[4] = ly; edgePositions[5] = lz;
  edgeColors[3] = 0;     edgeColors[4] = 0;     edgeColors[5] = 0;

  edgePositions[6] = bx;  edgePositions[7] = by;  edgePositions[8] = bz;
  edgeColors[6] = fovR;   edgeColors[7] = fovG;   edgeColors[8] = fovB;
  edgePositions[9] = rx;  edgePositions[10] = ry; edgePositions[11] = rz;
  edgeColors[9] = 0;      edgeColors[10] = 0;     edgeColors[11] = 0;

  // 向前推进的柔和雷达距离脉冲弧（4m → 34m 循环扩散并自然淡出）
  const pulsePhase = (frame % PULSE_CYCLE_FRAMES) / PULSE_CYCLE_FRAMES;
  const pulseRadius = 4.0 + pulsePhase * 30.0;
  const pulseFade = (1.0 - pulsePhase * 0.88) * (0.50 + 0.50 * Math.min(1.0, pulsePhase * 4.0));

  for (let i = 0; i < SWEEP_SEGMENTS; i++) {
    const u0 = i / SWEEP_SEGMENTS;
    const u1 = (i + 1) / SWEEP_SEGMENTS;
    const t0 = sweepStart + (sweepEnd - sweepStart) * u0;
    const t1 = sweepStart + (sweepEnd - sweepStart) * u1;
    const [f0x, f0y] = forwardENU(t0);
    const [f1x, f1y] = forwardENU(t1);
    const a0x = bumperEnuX + f0x * pulseRadius;
    const a0y = bumperEnuY + f0y * pulseRadius;
    const a1x = bumperEnuX + f1x * pulseRadius;
    const a1y = bumperEnuY + f1y * pulseRadius;
    const [p0x, p0y, p0z] = worldToThree(a0x, a0y, roadHeightAt(store, a0x, a0y, egoGroundZ) + sweepZOffset);
    const [p1x, p1y, p1z] = worldToThree(a1x, a1y, roadHeightAt(store, a1x, a1y, egoGroundZ) + sweepZOffset);

    // 两侧边缘羽化，中间最清晰
    const edgeFeather0 = 1.0 - Math.abs(2.0 * u0 - 1.0) * 0.85;
    const edgeFeather1 = 1.0 - Math.abs(2.0 * u1 - 1.0) * 0.85;
    const a0 = pulseFade * edgeFeather0;
    const a1 = pulseFade * edgeFeather1;

    const base = (2 + i) * 6;
    edgePositions[base + 0] = p0x; edgePositions[base + 1] = p0y; edgePositions[base + 2] = p0z;
    edgeColors[base + 0] = fovR * a0; edgeColors[base + 1] = fovG * a0; edgeColors[base + 2] = fovB * a0;

    edgePositions[base + 3] = p1x; edgePositions[base + 4] = p1y; edgePositions[base + 5] = p1z;
    edgeColors[base + 3] = fovR * a1; edgeColors[base + 4] = fovG * a1; edgeColors[base + 5] = fovB * a1;
  }
}
