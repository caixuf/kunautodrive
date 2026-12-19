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
  boundedSample, rankPredictionBranches, entityKindOf,
  velocityVectorOf, dimensionDomainOf, frameBindingOf, readableOpacity,
  referenceZOf, predictionSaturationOf, gateScaleForCamDist,
  MAX_SCAN_ENTITIES, MAX_SCAN_PERCEIVED, MAX_SCAN_FACILITIES,
  MAX_SCAN_PREDICTIONS, MAX_SCAN_POINTS,
} from './PerceptionState.js';

// ── 角标框几何常量（每实体 8 个三轴 L 角标：4 顶角 + 4 底角） ──
const CORNER_LEN = 1.05; // R4 角标再加长+随距放大：多目标框可辨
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
const PRED_LIFT_M = 0.42;          // R7 抬升：贴地带(0.175m)在尾随相机下被前车
// 车身遮挡压缩成根部一团，前方带面几何上不可见；抬到
// 0.42m + 门架横档 1.25m 后远端越过前车车顶线可指认。
// 次模态概率门限在 PerceptionState.rankPredictionBranches 单处判读
// R4 1920 预测存在感：旧宽 0.38/0.22 在真链图几乎看不见、
// 更无法指认归属哪辆车；加宽+起点 flare 锚定目标车尾。
// R7 图面指认：贴地丝带在尾随相机掠射角下被压成细线，
// R6 live 图面只见青色 ego 轨迹连到前车尾、翡翠绿预测带
// 分不开。加宽只是其一，主力是横向门架横档（竖直横档面
// 对相机，高度不被掠射压扁）+ 暗描边衬底 + 去白色洗色。
const PRIMARY_WIDTH_START = 1.30;
const PRIMARY_WIDTH_END = 0.85;
const SECONDARY_WIDTH_START = 0.92;
const SECONDARY_WIDTH_END = 0.62;
const BEV_PRED_WIDTH_SCALE = 1.8;
// 顶点预算含描边带+门架横档（每分支约 4n+64），24 目标
// x3 模态满载仍有界，超限整分支跳过不半截绘制。
const MAX_PRED_VERTS = 32768;
const MAX_PRED_INDICES = 98304;

const PREDICTION_COLORS = {
  lane_keep: SCENE.predLaneKeep,
  cut_in_left: SCENE.predCutIn,
  cut_in_right: SCENE.predCutIn,
  yield_decel: SCENE.predYield,
  default: SCENE.predDefault,
};

// 模态形态拉开（R5 1920 可指认）：颜色之外形态也分——
// lane_keep 实心宽带、cut_in 齿状宽窄交替、yield 横纹分段、
// 次模态虚线间断。只靠颜色在去饱和 stale/小窗下分不开。
const PREDICTION_STYLE = {
  lane_keep: { form: 'solid', widthMul: 1.15 },
  cut_in_left: { form: 'chevron', widthMul: 1.0 },
  cut_in_right: { form: 'chevron', widthMul: 1.0 },
  yield_decel: { form: 'banded', widthMul: 0.85 },
  default: { form: 'solid', widthMul: 0.9 },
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
  const etype = entityKindOf(ent) || 'car'; // R4 raw kind 清除，trim/小写单处判读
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
  // 异常尺寸（NaN/负数/千米级）回退类别默认并按类别域钳制
  // （R3）：小汽车不许借卡车尺寸、设施不许画成幽灵大框。
  const [maxL, maxW, maxH] = dimensionDomainOf(etype);
  return {
    halfL: dimensionOr(ent.length, defLen, maxL) * 0.5,
    halfW: dimensionOr(ent.width, defWid, maxW) * 0.5,
    vehH: dimensionOr(ent.height, defH, maxH),
  };
}

function _perceptionKind(ent) {
  return entityKindOf(ent);
}

const PERCEIVABLE_DYNAMIC = new Set([
  'car', 'suv', 'truck', 'bus', 'motorcycle', 'bicycle', 'cyclist', 'pedestrian',
]);
const PERCEIVABLE_STATIC = new Set([
  'construction', 'unknown_static', 'unknown', 'bollard', 'wheel_stop', 'barrier', 'cone', 'hydrant',
  'pole', 'tree', 'sign', 'streetlight', 'speed_limit', 'stop', 'stop_sign', 'warning',
]);

function _isPerceivableObstacle(ent) {
  if (!ent) return false;
  const k = _perceptionKind(ent);
  if (k === 'ego' || k === 'tl') return false;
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
  // ego 已由 update 清洗（x/y 为真数）；这里只消费清洗值。
  const egoZ = finiteOrNull(ego.z) ?? 0;
  const hasRoadNet = Boolean(store?.roadNetwork?.edges?.length);
  // 数据源三态：gt=仅真值 / perception=仅感知输出 / diff=合并去重（默认）。
  // 只影响感知覆盖层，不改 base world（VehicleView 仍画真值孪生）。
  const mode = PERCEPTION_MODES.includes(store?.perceptionMode) ? store.perceptionMode : 'diff';
  const includeGt = mode !== 'perception';
  const includePerception = mode !== 'gt';
  const out = [];
  const pushDedup = (item, dedupDistM, source) => {
    if (!_isPerceivableObstacle(item)) return;
    // 坐标只认 number 有限数：null/''/true/数字串丢弃，不落原点。
    const x = finiteOrNull(item.x);
    const y = finiteOrNull(item.y);
    if (x === null || y === null) return;
    const iz = finiteOrNull(item.z) ?? egoZ;
    if (Math.abs(iz - egoZ) > 3.5) return;
    const dist = distanceENU(ego.x, ego.y, x, y);
    if (dist > 95) return;
    if (dedupDistM > 0) {
      for (let i = 0; i < out.length; i++) {
        const o = out[i];
        if (Math.hypot(o.x - x, o.y - y) < dedupDistM
            && Math.abs(o.z - iz) < 2.2) {
          if (entityKindOf(o) === 'unknown') {
            const itemKind = entityKindOf(item);
            if (itemKind && itemKind !== 'unknown') o.kind = itemKind;
            const ih = finiteOrNull(item.height);
            if (!(finiteOrNull(o.height) > 0) && ih !== null && ih > 0) o.height = ih;
          }
          return;
        }
      }
    }
    // heading 不编造（R3）：缺失时先由域内速度向量导出；动态
    // 目标仍无朝向则丢弃（朝北假框比无框更误导），静态物
    // 轴对齐绘制并标记 headingKnown=false。
    let heading = finiteOrNull(item.heading);
    let headingKnown = heading !== null;
    if (!headingKnown) {
      const vel = velocityVectorOf(item);
      if (vel && vel.speed > 0.25) {
        heading = headingBetweenPoints(0, 0, vel.vx, vel.vy);
        headingKnown = true;
      } else if (PERCEIVABLE_DYNAMIC.has(_perceptionKind(item))) {
        return;
      } else {
        heading = 0;
      }
    }
    // 入列即清洗：下游（框/线/点云）只读这里的数值字段，
    // 不回头读原始 item 的腐蚀值。_source 溯源（gt/perceived/
    // facility）供计数探针核对幽灵框来源（R3）。
    out.push({
      ...item, x, y, z: iz,
      heading, headingKnown,
      _dist: dist,
      _source: source,
    });
  };

  // 入口有界抽样再去重/排序：无界 entities/perceived 不许把
  // 去重 O(n·m) 带进每帧。真实量级几十，上限留足余量。
  if (includeGt) {
    for (const e of boundedSample(store.entities, MAX_SCAN_ENTITIES)) {
      pushDedup(e, 0, 'gt');
    }
  }
  if (includePerception) {
    for (const p of boundedSample(store.perceived, MAX_SCAN_PERCEIVED)) {
      if (!p) continue;
      const px = finiteOrNull(p.x);
      const py = finiteOrNull(p.y);
      if (px === null || py === null) continue;
      const pz = finiteOrNull(p.z)
        ?? (hasRoadNet ? roadHeightAt(store, px, py, egoZ) : egoZ);
      // heading 缺失不在此借 ego 朝向编造（R3）：pushDedup 内
      // 由速度向量导出或丢弃动态目标。
      pushDedup({ ...p, x: px, y: py, z: pz }, 0.85, 'perceived');
    }
  }
  // 设施溯源（R3）：facilities 是世界装饰/碰撞体，不是感知目标。
  // diff（默认）与 perception 模式一律不入框——旧实现把树/杆/
  // 设施画成感知框，正是自车旁幽灵大框的来源；仅 gt 模式
  // （用户显式看真值世界）才收，并以 _source='facility' 分开
  // 计数。设施量可能上千：有界扫描防 O(n·m)。
  if (mode === 'gt' && out.length < MAX_ENTITIES) {
    for (const fac of boundedSample(store.facilities, MAX_SCAN_FACILITIES)) {
      if (out.length >= MAX_ENTITIES * 2) break;
      pushDedup(fac, 0.85, 'facility');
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
  boxMesh.name = 'vc4-perception-brackets';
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
  wireMesh.name = 'vc4-perception-wireframes';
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
  pointMesh.name = 'vc4-perception-points';
  pointMesh.renderOrder = 24;
  pointMesh.frustumCulled = false;
  scene.add(pointMesh);

  // ── 5. 多模态预测贴地渐变 3D 光带（单 Mesh 批处理） ──
  // 分配口径如实（R8 P2）：顶点/索引缓冲预分配、逐帧只写
  // drawRange，GPU 缓冲零逐帧重分配；JS 侧每分支有有界
  // samples 数组与发射闭包（≤24 目标×3 模态×29 采样点），
  // 不是零逐帧分配，注释与代码对齐不夸大。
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
    // 预测叠加不吃雾（R8）：远端丝带/门架被场景雾洗成
    // 天空色是 stale 三模态只剩粉灰竖纹的另一半根因，
    // 辨识面 fog:false，降级仍靠滤镜+横幅+冻结+alpha。
    fog: false,
  });
  const predMesh = new THREE.Mesh(predGeo, predMat);
  predMesh.name = 'vc4-predictions';
  predMesh.renderOrder = 25;
  predMesh.frustumCulled = false;
  predGroup.add(predMesh);

  // 门架横档独立 mesh（R7）：预测带在前车正前方，门架
  // 投影正好被前车车身+标签板遮挡（真链实测门架像素
  // 全落在标签板/车框内），深度测试下图面不可指认。
  // 门架是预测叠加注释，走 depthTest=false 叠加层
  // （丝带本体仍深度测试贴地），alpha 适中不冒充实体。
  const MAX_GATE_VERTS = 8192;
  const MAX_GATE_INDICES = 12288;
  const gatePositions = new Float32Array(MAX_GATE_VERTS * 3);
  const gateColors = new Float32Array(MAX_GATE_VERTS * 4);
  const gateIndices = new Uint16Array(MAX_GATE_INDICES);
  const gateGeo = new THREE.BufferGeometry();
  gateGeo.setAttribute('position', new THREE.BufferAttribute(gatePositions, 3));
  gateGeo.setAttribute('color', new THREE.BufferAttribute(gateColors, 4));
  gateGeo.setIndex(new THREE.BufferAttribute(gateIndices, 1));
  gateGeo.setDrawRange(0, 0);
  // gate material 具名（R8 工程席）：旧匿名 material 在
  // dispose 时无引用可释放，gateGeo 同样漏放（探针
  // gateGeo=false/gateMat=false 实证泄漏）。
  const gateMat = new THREE.MeshBasicMaterial({
    vertexColors: true,
    transparent: true,
    depthTest: false,
    depthWrite: false,
    side: THREE.DoubleSide,
    fog: false,
  });
  const gateMesh = new THREE.Mesh(gateGeo, gateMat);
  gateMesh.name = 'vc4-prediction-gates';
  gateMesh.renderOrder = 26;
  gateMesh.frustumCulled = false;
  predGroup.add(gateMesh);

  function _clearPredictions(store, pres) {
    predGeo.setDrawRange(0, 0);
    gateGeo.setDrawRange(0, 0);
    gateMesh.userData.gateVerts = 0;
    predMesh.userData.branchCount = 0;
    predMesh.userData.targetCount = 0;
    predMesh.userData.branchVerts = 0;
    predMesh.userData.targets = [];
    // 清残影也刷新帧绑定（R5）：无预测帧不许探针停在旧 frameId。
    if (store && pres) {
      Object.assign(predMesh.userData, frameBindingOf(store, pres));
    }
  }

  function _entityIndex(store) {
    // 满载成本（R4）：id 索引每帧只建一次，24 条预测不再
    // 各扫 512 实体。坐标清洗在建索引时完成。
    // 归属双源（R6）：预测 object_id 是感知轨迹 id（真链
    // live 实测 298/422 等，gt entities id 为小整数），旧
    // 索引只查 gt，live 帧 matchedId/rootDistM 全 null，
    // 丝带归属不可指认。perceived 与 gt 双索引，id 命中
    // 优先 perceived（轨迹语义），gt 兜底；来源随探针出。
    const entities = boundedSample(store.entities, MAX_SCAN_ENTITIES);
    const perceived = boundedSample(store.perceived, MAX_SCAN_PERCEIVED);
    const build = (list) => {
      const byId = new Map();
      for (const cand of list) {
        if (_isPerceivableObstacle(cand) && cand.id !== undefined
            && cand.id !== null && finiteOrNull(cand.x) !== null
            && finiteOrNull(cand.y) !== null && !byId.has(cand.id)) {
          byId.set(cand.id, cand);
        }
      }
      return byId;
    };
    return { entities, perceived,
      gtById: build(entities), percById: build(perceived) };
  }

  /** 返回 { ent, source: 'perceived'|'gt' } | null。 */
  function _findMatchedEntity(pred, store, index) {
    const idx = index || _entityIndex(store);
    const objId = pred.object_id ?? pred.id;
    if (objId !== undefined && objId !== null) {
      const percHit = idx.percById.get(objId);
      if (percHit) return { ent: percHit, source: 'perceived' };
      const gtHit = idx.gtById.get(objId);
      if (gtHit) return { ent: gtHit, source: 'gt' };
    }
    const pwx = finiteOrNull(pred.wx);
    const pwy = finiteOrNull(pred.wy);
    if (pwx !== null && pwy !== null) {
      let best = null;
      let bestDist = 6.0;
      const scan = (list, source) => {
        for (const cand of list) {
          if (!_isPerceivableObstacle(cand)) continue;
          const cx = finiteOrNull(cand.x);
          const cy = finiteOrNull(cand.y);
          if (cx === null || cy === null) continue;
          const d = distanceENU(pwx, pwy, cx, cy);
          if (d <= bestDist) {
            bestDist = d;
            best = { ent: cand, source };
          }
        }
      };
      scan(idx.entities, 'gt');
      scan(idx.perceived, 'perceived');
      return best;
    }
    return null;
  }

  /** 分支点清洗：有界抽样 + 只认 number 坐标，返回纯数值点数组。 */
  function _cleanBranchPoints(raw) {
    const out = [];
    for (const pt of boundedSample(raw, MAX_SCAN_POINTS)) {
      if (!Array.isArray(pt) || pt.length < 2) continue;
      const px = finiteOrNull(pt[0]);
      const py = finiteOrNull(pt[1]);
      if (px === null || py === null) continue;
      const pz = pt.length >= 3 ? finiteOrNull(pt[2]) : null;
      out.push(pz === null ? [px, py] : [px, py, pz]);
    }
    return out;
  }

  function _extractBranchWorldPoints(pred, br, ent, store) {
    if (Array.isArray(br.points) && br.points.length >= 2) {
      return { pts: _cleanBranchPoints(br.points), hasElevation: true };
    }
    if (Array.isArray(br.world_waypoints) && br.world_waypoints.length >= 2) {
      const wps = _cleanBranchPoints(br.world_waypoints);
      if (wps.length < 2) return { pts: null, hasElevation: false };
      const firstWp0 = wps[0];

      const pwx = finiteOrNull(pred.wx);
      const pwy = finiteOrNull(pred.wy);
      // 防御后端局部 Frenet 参考线截断夹紧幻影：若首预测点距目标真实坐标超过 16m，说明目标超出局部 Frenet 域被截断到自车附近，予以剔除
      if (pwx !== null && pwy !== null) {
        const jumpDist = distanceENU(pwx, pwy, firstWp0[0], firstWp0[1]);
        if (jumpDist > 16.0) return { pts: null, hasElevation: false };
      }

      const out = [];
      let startIdx = 0;
      const entX = ent ? finiteOrNull(ent.x) : null;
      const entY = ent ? finiteOrNull(ent.y) : null;
      if (entX !== null && entY !== null) {
        const [efx, efy] = forwardENU(finiteOr(ent.heading, 0));
        const frontOff = dimensionOr(ent.length, 4.6, 30) * 0.35;
        const ax = entX + efx * frontOff;
        const ay = entY + efy * frontOff;
        while (startIdx < wps.length - 1) {
          const wx0 = wps[startIdx][0];
          const wy0 = wps[startIdx][1];
          if ((wx0 - ax) * efx + (wy0 - ay) * efy >= 0.35) break;
          startIdx++;
        }
        const firstWp = wps[startIdx];
        if (firstWp && distanceENU(ax, ay, firstWp[0], firstWp[1]) <= 12.0) {
          out.push([ax, ay]);
        }
      } else if (pwx !== null && pwy !== null) {
        if (distanceENU(pwx, pwy, firstWp0[0], firstWp0[1]) <= 12.0) {
          out.push([pwx, pwy]);
        }
      }

      for (let k = startIdx; k < wps.length; k++) out.push(wps[k]);
      return { pts: out, hasElevation: false };
    }
    const egoX = store.ego ? finiteOrNull(store.ego.x) : null;
    const egoY = store.ego ? finiteOrNull(store.ego.y) : null;
    if (Array.isArray(br.waypoints) && br.waypoints.length >= 2
        && egoX !== null && egoY !== null) {
      const [fx, fy] = forwardENU(finiteOr(store.ego.heading, 0));
      const out = [];
      for (const wp of _cleanBranchPoints(br.waypoints)) {
        out.push([egoX + fx * wp[0] - fy * wp[1],
                  egoY + fy * wp[0] + fx * wp[1]]);
      }
      return { pts: out, hasElevation: false };
    }
    return { pts: null, hasElevation: false };
  }

  function _sampleBranchPoints(rawPts, store, hasElevation = false, seedGroundZ = undefined) {
    const raw3d = [];
    let prevGroundZ = finiteOrNull(seedGroundZ) ?? undefined;
    // 入口有界抽样再样条；坐标只认清洗值。
    for (const pt of boundedSample(rawPts, MAX_SCAN_POINTS)) {
      if (!Array.isArray(pt)) continue;
      const px = finiteOrNull(pt[0]);
      const py = finiteOrNull(pt[1]);
      if (px === null || py === null) continue;
      const pz = (hasElevation && pt.length >= 3) ? finiteOrNull(pt[2]) : null;
      const baseZ = pz !== null ? pz : roadHeightAt(store, px, py, prevGroundZ);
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
      _clearPredictions(store, pres);
      return;
    }
    predGroup.visible = true;

    const wScale = store.isBev ? BEV_PRED_WIDTH_SCALE : 1.0;
    let vCursor = 0;
    let iCursor = 0;
    let gCursor = 0;
    let giCursor = 0;
    let branchCount = 0;
    let targetCount = 0;
    const egoX = store.ego ? finiteOrNull(store.ego.x) : null;
    const egoY = store.ego ? finiteOrNull(store.ego.y) : null;
    // 尾随相机近似位（ego 后 9m，CameraRig 同口径）：门架
    // 近相机尺度收敛按 rung 到相机距离算（R8），THREE 坐标
    // x=ENU x、z=-ENU y。ego/航向缺失时退化为 ego 位/原点，
    // 收敛只会更保守不编造几何。
    const egoHeading = store.ego ? finiteOrNull(store.ego.heading) : null;
    const [camFx, camFy] = egoHeading !== null
      ? forwardENU(egoHeading) : [1, 0];
    const camTx = (egoX ?? 0) - camFx * 9;
    const camTz = -((egoY ?? 0) - camFy * 9);
    const entityIndex = _entityIndex(store);
    const predTargets = [];

    // 入口有界抽样再按距排序限量 24：无界 predictions 不许先
    // 全量排序再截断。无坐标的排后面，多目标不让丝带糊成一团；
    // 顶点缓冲上限仍是硬兜底。
    let preds = boundedSample(store.predictions, MAX_SCAN_PREDICTIONS);
    if (preds.length > 24 && egoX !== null && egoY !== null) {
      preds = preds.slice().sort((a, b) => {
        const awx = a ? finiteOrNull(a.wx) : null;
        const awy = a ? finiteOrNull(a.wy) : null;
        const bwx = b ? finiteOrNull(b.wx) : null;
        const bwy = b ? finiteOrNull(b.wy) : null;
        const da = (awx !== null && awy !== null)
          ? Math.hypot(awx - egoX, awy - egoY) : Infinity;
        const db = (bwx !== null && bwy !== null)
          ? Math.hypot(bwx - egoX, bwy - egoY) : Infinity;
        return da - db;
      }).slice(0, 24);
    } else if (preds.length > 24) {
      preds = preds.slice(0, 24);
    }

    for (let p = 0; p < preds.length; p++) {
      const pred = preds[p];
      if (!pred || typeof pred !== 'object') continue;
      targetCount++;
      const branches = Array.isArray(pred.branches)
        ? pred.branches
        : (Array.isArray(pred.trajectories) ? pred.trajectories : null);
      if (!branches || branches.length === 0) continue;

      const match = _findMatchedEntity(pred, store, entityIndex);
      const matchedEnt = match ? match.ent : null;
      const matchedSource = match ? match.source : null;
      const predWx = finiteOrNull(pred.wx);
      const predWy = finiteOrNull(pred.wy);
      if (!matchedEnt && egoX !== null && egoY !== null
          && predWx !== null && predWy !== null) {
        if (distanceENU(predWx, predWy, egoX, egoY) < 3.5) continue;
      }
      let isOpposing = false;
      if (matchedEnt && store.ego) {
        const [efx, efy] = forwardENU(finiteOr(store.ego.heading, 0));
        const [tfx, tfy] = forwardENU(finiteOr(matchedEnt.heading, 0));
        isOpposing = (efx * tfx + efy * tfy) < -0.35;
      }

      // 主/次模态单处判读：非法概率不抢主模态、不绕次模态过滤；
      // 全非法时中性显示（prob=null，alpha 中性档）。
      for (const ranked of rankPredictionBranches(branches)) {
        const br = ranked.branch;
        const mode = br.mode || br.intent || 'lane_keep';
        const probVal = ranked.prob;
        const isPrimary = ranked.isPrimary;
        if (!isPrimary && isOpposing && String(mode).startsWith('cut_in')) continue;

        const { pts: rawPts, hasElevation } = _extractBranchWorldPoints(pred, br, matchedEnt, store);
        if (!rawPts || rawPts.length < 2) continue;

        const seedGroundZ = (matchedEnt ? referenceZOf(matchedEnt.z) : null)
          ?? (store.ego ? referenceZOf(store.ego.z) : null)
          ?? undefined;
        const pts = _sampleBranchPoints(rawPts, store, hasElevation, seedGroundZ);
        const n = pts.length;
        if (n < 2) continue;
        if (vCursor + n * 4 > MAX_PRED_VERTS || iCursor + (n - 1) * 12 > MAX_PRED_INDICES
            || gCursor + 224 > MAX_GATE_VERTS || giCursor + 336 > MAX_GATE_INDICES) break;
        branchCount++;

        const hex = PREDICTION_COLORS[mode] || PREDICTION_COLORS.default;
        // stale 三模态可分（R8）：R7 内部饱和下限主 0.92/次
        // 0.82 再被画布 saturate(0.48) 洗一层，有效饱和只剩
        // 0.44/0.39，注入帧放大只剩粉灰竖纹（体验席实证，
        // R7 证据「可分」过头）。R8 按 predictionSaturationOf
        // 单处口径过饱和外推补偿画布二次去饱和：stale 有效
        // 饱和主 0.78/次 0.68（仍低于 live 1.0）。分工：降级
        // 靠画布滤镜+横幅+冻结+alpha 一致表达，补偿只针对
        // 预测模态辨识面，其余感知面不补偿、不假活。
        const sat = predictionSaturationOf(pres, isPrimary);
        const satUsed = sat.internal;
        const [baseR, baseG, baseB] = desaturateRgb(
          _hexToRgb01(hex), satUsed);

        const style = PREDICTION_STYLE[mode] || PREDICTION_STYLE.default;
        const wStart = (isPrimary ? PRIMARY_WIDTH_START : SECONDARY_WIDTH_START)
          * wScale * style.widthMul;
        const wEnd = (isPrimary ? PRIMARY_WIDTH_END : SECONDARY_WIDTH_END)
          * wScale * style.widthMul;
        const probTerm = probVal === null ? 0.14 : 0.28 * Math.max(0.1, probVal);
        // stale 可读下限（R4）：预测丝带不随 pres.opacity 沉没。
        const alphaStart = readableOpacity(
          Math.min(0.97, isPrimary ? (0.80 + probTerm) : (0.62 + probTerm)),
          pres, isPrimary ? 0.82 : 0.68);
        // 末端 alpha 不再衰减到沉没（R7）：前车前方远端正是
        // 指认区，旧 0.30 末端在灰路面+掠射下不可见。
        // 命名口径（R8 P2）：alphaTipFloor 是 u=1 处的真实
        // 末端 alpha（下方线性插值 alphaStart->alphaTipFloor，
        // 探针 alphaEnd 即此值），旧公式 0.15*start+0.85*end
        // 使 alphaEnd 名不副实，已改真插值并抬地板补偿。
        const alphaTipFloor = readableOpacity(
          isPrimary ? 0.56 : 0.42, pres, isPrimary ? 0.55 : 0.40);
        const alphaEnd = alphaTipFloor;
        // 归属探针（R4）：每条丝带指认到目标 id/模态/概率，
        // 截图 probe 能核对画面丝带属于哪辆车，不靠猜。
        predTargets.push({
          objectId: pred.object_id ?? pred.id ?? null,
          matchedId: matchedEnt ? (matchedEnt.id ?? null) : null,
          matchedSource,
          mode: String(mode), prob: probVal, primary: isPrimary,
          verts: n * 2, form: style.form,
          // 1920 可见/可分探针（R6）：实际渲染色/饱和/alpha/
          // 宽度随帧出，截图门禁断言 stale 模态色距与下限，
          // 不靠肉眼猜丝带在不在。
          colorRgb: [baseR, baseG, baseB].map((v) => Math.round(v * 1000) / 1000),
          saturationUsed: satUsed,
          // R8 饱和分工探针：内部过饱和/画布滤镜/有效饱和
          // 三数齐出，图面像素饱和自查与此对账，不只报 colorRgb。
          canvasSaturation: sat.canvas,
          effectiveSaturation: Math.round(sat.effective * 1000) / 1000,
          alphaStart, alphaEndFloor: alphaTipFloor, widthStart: wStart,
          // 根部锚定距：丝带起点到匹配目标中心的距离，
          // 归属可对账（起点应贴目标车尾附近）。
          rootDistM: matchedEnt
            ? Math.hypot(pts[0].x - (finiteOrNull(matchedEnt.x) ?? pts[0].x),
              pts[0].z - (-(finiteOrNull(matchedEnt.y) ?? -pts[0].z)))
            : null,
          // R7 图面定位探针：末端相对根部沿目标航向的前方
          // 距离与丝带高度，负值=真链点向后/埋地，截图对账用。
          tipAheadM: (() => {
            const [fx, fy] = forwardENU(finiteOr(
              matchedEnt ? matchedEnt.heading
                : (store.ego ? store.ego.heading : 0), 0));
            const dx = pts[n - 1].x - pts[0].x;
            const dy = -(pts[n - 1].z - pts[0].z);
            return Math.round((dx * fx + dy * fy) * 100) / 100;
          })(),
          rootHeightY: Math.round(pts[0].y * 1000) / 1000,
          tipHeightY: Math.round(pts[n - 1].y * 1000) / 1000,
        });

        // ── R7 丝带几何：暗描边带 + 主带 + 门架横档 ──────────
        // 逐点先算中心/法向/宽/alpha，再三层发射：描边带
        // （宽+0.42m 深色衬底，灰路面/白标线上勾边）、主带
        // （模态色实心）、门架横档（竖直横档面正对尾随相机，
        // 高度不被掠射压扁，形态分模态：solid 单横档、
        // chevron V 形双翼、banded 双横档）。根部横档加高
        // 锚定归属车尾，末端箭头收尖。
        const samples = [];
        for (let i = 0; i < n; i++) {
          const cur = pts[i];
          const prev = pts[Math.max(0, i - 1)];
          const next = pts[Math.min(n - 1, i + 1)];
          const dx = next.x - prev.x;
          const dz = next.z - prev.z;
          const [nx, nz] = tangentToNormal(dx, dz);
          const tLen = Math.hypot(dx, dz) || 1;
          const u = i / (n - 1);
          let width = wStart + (wEnd - wStart) * u;
          if (style.form === 'chevron') {
            width *= 0.78 + 0.45 * Math.abs(((u * 7) % 1) * 2 - 1);
          } else if (style.form === 'banded') {
            width *= ((u * 9) % 1) < 0.55 ? 1.0 : 0.50;
          }
          if (u < 0.08) width *= 1 + 0.35 * (1 - u / 0.08);
          if (u > 0.86) {
            const tipU = (u - 0.86) / 0.14;
            width = tipU < 0.28
              ? wEnd * (1.0 + 0.7 * (tipU / 0.28))
              : wEnd * 1.7 * Math.max(0.04, 1.0 - (tipU - 0.28) / 0.72);
          }
          let alpha = alphaStart * (1.0 - u) + alphaTipFloor * u;
          // 次模态虚线间断保留但间断 alpha 不沉没（R7：旧
          // 0.12 倍在图面等于没有，形态指认不出）。
          if (!isPrimary && u > 0.08 && ((u * 10) % 1) > 0.62) {
            alpha *= 0.55;
          }
          if (style.form === 'banded' && ((u * 9) % 1) >= 0.55) {
            alpha *= 0.60;
          }
          samples.push({ x: cur.x, y: cur.y, z: cur.z, nx, nz,
            tx: dx / tLen, tz: dz / tLen, width, alpha, u });
        }
        const emitVert = (x, y, z, r, g, b, a) => {
          const vp = vCursor * 3;
          const vc = vCursor * 4;
          predPositions[vp] = x;
          predPositions[vp + 1] = y;
          predPositions[vp + 2] = z;
          predColors[vc] = r;
          predColors[vc + 1] = g;
          predColors[vc + 2] = b;
          predColors[vc + 3] = a;
          return vCursor++;
        };
        const emitQuad = (a, b, c, d) => {
          predIndices[iCursor++] = a;
          predIndices[iCursor++] = b;
          predIndices[iCursor++] = c;
          predIndices[iCursor++] = b;
          predIndices[iCursor++] = d;
          predIndices[iCursor++] = c;
        };
        // 描边带先画（同 mesh 内按索引序绘制，主带压其上）
        const emitGateVert = (x, y, z, r, g, b, a) => {
          const vp = gCursor * 3;
          const vc = gCursor * 4;
          gatePositions[vp] = x;
          gatePositions[vp + 1] = y;
          gatePositions[vp + 2] = z;
          gateColors[vc] = r;
          gateColors[vc + 1] = g;
          gateColors[vc + 2] = b;
          gateColors[vc + 3] = a;
          return gCursor++;
        };
        const emitGateQuad = (a, b, c, d) => {
          gateIndices[giCursor++] = a;
          gateIndices[giCursor++] = b;
          gateIndices[giCursor++] = c;
          gateIndices[giCursor++] = b;
          gateIndices[giCursor++] = d;
          gateIndices[giCursor++] = c;
        };
        const outlineBase = vCursor;
        const gateBase = gCursor;
        for (const sm of samples) {
          const halfW = Math.max(0.01, (sm.width + 0.42) * 0.5);
          const [lx, , lz] = offsetAlongNormal(sm.x, sm.z, sm.nx, sm.nz, -halfW);
          const [rx, , rz] = offsetAlongNormal(sm.x, sm.z, sm.nx, sm.nz, halfW);
          const oa = (isPrimary ? 0.58 : 0.45)
            * (0.55 + 0.45 * (sm.alpha / Math.max(0.01, alphaStart)));
          emitVert(lx, sm.y - 0.012, lz, 0.02, 0.05, 0.09, oa);
          emitVert(rx, sm.y - 0.012, rz, 0.02, 0.05, 0.09, oa);
        }
        for (let i = 0; i < n - 1; i++) {
          const a = outlineBase + i * 2;
          emitQuad(a, a + 1, a + 2, a + 3);
        }
        // 主带：模态色不加白色洗色（R7：旧 glowBoost 给三通道
        // 同加 0.22，翡翠绿被洗成近青白与 ego 轨迹分不开），
        // 根部只乘性提亮保色相。
        const mainBase = vCursor;
        for (const sm of samples) {
          const halfW = Math.max(0.004, sm.width * 0.5);
          const [lx, , lz] = offsetAlongNormal(sm.x, sm.z, sm.nx, sm.nz, -halfW);
          const [rx, , rz] = offsetAlongNormal(sm.x, sm.z, sm.nx, sm.nz, halfW);
          const boost = 1 + (1 - sm.u) * 0.08;
          const cr = Math.min(1, baseR * boost);
          const cg = Math.min(1, baseG * boost);
          const cb = Math.min(1, baseB * boost);
          emitVert(lx, sm.y, lz, cr, cg, cb, sm.alpha);
          emitVert(rx, sm.y, rz, cr, cg, cb, sm.alpha);
        }
        for (let i = 0; i < n - 1; i++) {
          const a = mainBase + i * 2;
          emitQuad(a, a + 1, a + 2, a + 3);
        }
        // 门架横档：沿分支每 ~1/8 长一档，根部档锚定归属、
        // 末端档必画（tip 指认方向）。R8 两处收敛/延伸：
        // ①近相机 rung 尺度封顶+alpha 衰减（gateScaleForCamDist，
        // 近距足球门不再横跨草地透显压过 ego/前车）；
        // ②远端 rung 随 u 抬高（1+0.85u，tip 再 ×1.3），
        // live-full 预测方向越过标签板/车框矩形向前延伸
        // 可见，读作向前预测而非选中框；与青色 ego 轨迹靠
        // 翡翠绿+门架形态分开，归属靠根部档贴目标车尾。
        let rungCount = 0;
        let nearGateScale = 1;
        let maxGateHeightM = 0;
        let tipGateHeightM = 0;
        const rungStep = Math.max(2, Math.round(n / 8));
        const rungIdx = [];
        for (let i = 0; i < n - 1; i += rungStep) rungIdx.push(i);
        if (rungIdx[rungIdx.length - 1] !== n - 1) rungIdx.push(n - 1);
        const rungH = (isPrimary ? 1.85 : 1.55) * wScale;
        for (const i of rungIdx) {
          const sm = samples[i];
          const isTip = i === n - 1;
          const camDist = Math.hypot(sm.x - camTx, sm.z - camTz);
          const gScale = gateScaleForCamDist(camDist);
          nearGateScale = Math.min(nearGateScale, gScale);
          const hgt = rungH * (i === 0 ? 1.15 : 1)
            * (1 + 0.85 * sm.u) * (isTip ? 1.3 : 1) * gScale;
          maxGateHeightM = Math.max(maxGateHeightM, hgt);
          if (isTip) tipGateHeightM = hgt;
          const ra = Math.min(0.97, sm.alpha * 1.18 + 0.08
            + (pres.animate ? 0 : 0.10))
            * (0.30 + 0.70 * gScale);
          const halfW = Math.max(isPrimary ? 1.75 : 1.50,
            sm.width * 0.52) * gScale
            * (1 + 0.18 * sm.u);
          // 顶梁厚/立柱宽随 u 增厚，远端小角尺寸下形态仍可分；
          // 形态差异加大（R8）：solid 单厚梁、chevron 深 V
          // （中心后 1.05m/翼尖前 0.75m）、banded 双框间距
          // 拉开 ±0.55m 且后框矮一档，stale 去饱和下靠形态
          // 也能分，不只靠颜色。
          const beamT = 0.28 * (0.75 + 0.55 * sm.u) * Math.max(0.6, gScale);
          const postW = 0.30 * Math.max(0.6, gScale);
          const bar = (cx, cz, hw, hh) => {
            const [lx, , lz] = offsetAlongNormal(cx, cz, sm.nx, sm.nz, -hw);
            const [rx, , rz] = offsetAlongNormal(cx, cz, sm.nx, sm.nz, hw);
            const topY = sm.y + hh;
            const beamY = topY - beamT;
            let a = emitGateVert(lx, beamY, lz, baseR, baseG, baseB, ra);
            let b = emitGateVert(rx, beamY, rz, baseR, baseG, baseB, ra);
            let c = emitGateVert(lx, topY, lz, baseR, baseG, baseB, ra);
            let d = emitGateVert(rx, topY, rz, baseR, baseG, baseB, ra);
            emitGateQuad(a, b, c, d);
            for (const [ex, ez, sgn] of [[lx, lz, 1], [rx, rz, -1]]) {
              const ix = ex + sm.nx * postW * sgn;
              const iz = ez + sm.nz * postW * sgn;
              a = emitGateVert(ex, sm.y, ez, baseR, baseG, baseB, ra);
              b = emitGateVert(ix, sm.y, iz, baseR, baseG, baseB, ra);
              c = emitGateVert(ex, beamY, ez, baseR, baseG, baseB, ra);
              d = emitGateVert(ix, beamY, iz, baseR, baseG, baseB, ra);
              emitGateQuad(a, b, c, d);
            }
          };
          if (style.form === 'chevron') {
            for (const sgn of [-1, 1]) {
              const backX = sm.x - sm.tx * 1.05;
              const backZ = sm.z - sm.tz * 1.05;
              const [sx, , sz] = offsetAlongNormal(
                sm.x + sm.tx * 0.75, sm.z + sm.tz * 0.75,
                sm.nx, sm.nz, sgn * halfW);
              const topY = sm.y + hgt;
              const beamY = topY - beamT;
              const a = emitGateVert(backX, beamY, backZ, baseR, baseG, baseB, ra);
              const b = emitGateVert(sx, beamY, sz, baseR, baseG, baseB, ra);
              const c = emitGateVert(backX, topY, backZ, baseR, baseG, baseB, ra);
              const d = emitGateVert(sx, topY, sz, baseR, baseG, baseB, ra);
              emitGateQuad(a, b, c, d);
              const ix = sx - sm.nx * postW * sgn;
              const iz = sz - sm.nz * postW * sgn;
              const e = emitGateVert(sx, sm.y, sz, baseR, baseG, baseB, ra);
              const f = emitGateVert(ix, sm.y, iz, baseR, baseG, baseB, ra);
              const g = emitGateVert(sx, beamY, sz, baseR, baseG, baseB, ra);
              const h = emitGateVert(ix, beamY, iz, baseR, baseG, baseB, ra);
              emitGateQuad(e, f, g, h);
            }
          } else if (style.form === 'banded') {
            bar(sm.x - sm.tx * 0.55, sm.z - sm.tz * 0.55, halfW, hgt);
            bar(sm.x + sm.tx * 0.55, sm.z + sm.tz * 0.55, halfW, hgt * 0.78);
          } else {
            bar(sm.x, sm.z, halfW, hgt);
          }
          rungCount++;
        }
        // 探针补齐实际几何量（横档数/末端 alpha/描边宽），
        // 图面指认以截图为准，探针只辅助对账。
        const probeEntry = predTargets[predTargets.length - 1];
        probeEntry.rungs = rungCount;
        probeEntry.alphaEnd = alphaEnd;
        // R8 门架探针：近相机最小收敛系数、最高/tip 门架高，
        // 图面足球门收敛与向前延伸以截图为准、探针对账。
        probeEntry.nearGateScale = Math.round(nearGateScale * 1000) / 1000;
        probeEntry.maxGateHeightM = Math.round(maxGateHeightM * 100) / 100;
        probeEntry.tipGateHeightM = Math.round(tipGateHeightM * 100) / 100;
        probeEntry.outlineWidth = 0.42;
        probeEntry.verts = (vCursor - outlineBase) + (gCursor - gateBase);
      }
    }
    predGeo.attributes.position.needsUpdate = true;
    predGeo.attributes.color.needsUpdate = true;
    predGeo.index.needsUpdate = true;
    predGeo.setDrawRange(0, iCursor);
    gateGeo.attributes.position.needsUpdate = true;
    gateGeo.attributes.color.needsUpdate = true;
    gateGeo.index.needsUpdate = true;
    gateGeo.setDrawRange(0, giCursor);
    gateMesh.userData.gateVerts = gCursor;
    predMesh.userData.branchVerts = vCursor;
    predMesh.userData.branchCount = branchCount;
    predMesh.userData.targetCount = targetCount;
    predMesh.userData.targets = predTargets;
    Object.assign(predMesh.userData, frameBindingOf(store, pres));
  }

  function _updatePointCloud(ego, entities, store, pres) {
    let pIdx = 0;
    const egoZ = finiteOrNull(ego.z) ?? 0;
    // 真实点云与合成轮廓点可区分：真实点更大更亮（高度梯度色），
    // 合成点更小更淡（轮廓线束色）；来源写入 userData 供探针核对，
    // 不许把合成点冒充传感器回波。
    const hasRealCloud = Array.isArray(store.pointCloud)
      && store.pointCloud.length > 0;
    pointMesh.userData.pointCloudSource = hasRealCloud ? 'real' : 'synthetic';
    pointMat.size = hasRealCloud ? 0.15 : 0.10;
    pointMat.opacity = readableOpacity(hasRealCloud ? 0.95 : 0.62,
      pres, hasRealCloud ? 0.70 : 0.48); // stale 可读下限 R4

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

    if (hasRealCloud) {
      // 入口有界等距抽样覆盖全场（旧实现截断前 4096 点，远场整片
      // 消失）；腐蚀点跳过，不落到原点编造回波。
      for (const pt of boundedSample(store.pointCloud, MAX_RADAR_POINTS)) {
        if (pIdx >= MAX_RADAR_POINTS) break;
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
        const dist = distanceENU(ego.x, ego.y, ent.x, ent.y);
        if (dist > 55 || dist < 0.3) continue;

        const { halfL, halfW, vehH } = _entityDims(ent);
        const entGroundZ = finiteOrNull(ent.z)
          ?? roadHeightAt(store, ent.x, ent.y, egoZ);
        const [cx, cy, cz] = worldToThree(ent.x, ent.y, entGroundZ + VEHICLE_GROUND_Y);

        const [efx, efy] = forwardENU(finiteOr(ent.heading, 0));
        const [fwdX, , fwdZ] = worldToThree(efx, efy, 0);
        const [normX, normZ] = tangentToNormal(fwdX, fwdZ);

        const toEgoX = ego3X - cx;
        const toEgoZ = ego3Z - cz;
        const faceLong = (toEgoX * fwdX + toEgoZ * fwdZ) >= 0 ? 1 : -1;
        const faceLat = (toEgoX * normX + toEgoZ * normZ) >= 0 ? 1 : -1;

        const fade = Math.max(0.30, 1.0 - dist / 90) * 0.78; // 合成点整体退一档，与真实回波区分
        const etype = entityKindOf(ent) || 'car'; // R4 raw kind 清除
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
    // stale/disconnected/unknown/bogus/空 store：脉冲相位冻结，
    // 不继续假动画。
    if (pres.animate) _frame++;
    if (!store) { clear(); return; }
    const egoRaw = store.ego;
    const egoX = egoRaw ? finiteOrNull(egoRaw.x) : null;
    const egoY = egoRaw ? finiteOrNull(egoRaw.y) : null;
    const showPerc = !store.layerVisibility || store.layerVisibility.perception !== false;

    if (egoX === null || egoY === null || !showPerc) {
      // ego 缺失/无效：预测丝带一并清掉，不留上一帧残影假活。
      _clearPredictions(store, pres);
      Object.assign(boxMesh.userData, frameBindingOf(store, pres));
      predGroup.visible = false;
      boxMesh.visible = false;
      wireMesh.visible = false;
      rayMesh.visible = false;
      sweepMesh.visible = false;
      sweepEdgeMesh.visible = false;
      pointMesh.visible = false;
      pointGeo.setDrawRange(0, 0);
      pointMesh.userData.pointCloudSource = 'none';
      return;
    }
    // 下游只消费清洗后的 ego（坐标/朝向/尺寸均为真数或缺失）。
    const ego = {
      ...egoRaw, x: egoX, y: egoY,
      z: finiteOrNull(egoRaw.z) ?? undefined,
      heading: finiteOrNull(egoRaw.heading) ?? 0,
      length: dimensionOr(egoRaw.length, 4.6, 30),
    };
    const cleanStore = { ...store, ego };

    // 1. 同步多模态预测贴地光带
    _syncPredictions(cleanStore, pres);

    boxMesh.visible = true;
    wireMesh.visible = true;
    rayMesh.visible = true;
    sweepMesh.visible = true;
    sweepEdgeMesh.visible = true;
    pointMesh.visible = true;

    const isNight = !!(store.env && (store.env.isNight || store.env.lighting === 'night'));
    // 全层一致降级：框/线框/关联线/视场/点云同乘新鲜度透明度比。
    // live 档线框/角标立起来可辨，stale 仍按 pres 退场。
    // stale 框/轨迹可读下限（R4）：去饱和+横幅表达降级，
    // 角标/线框不沉到指认不出前车（R3 stale 帧框几乎消失）。
    sweepMat.opacity = readableOpacity(isNight ? 0.14 : 0.22, pres, 0.10);
    boxMat.opacity = readableOpacity(0.98, pres, 0.66);
    wireMat.opacity = readableOpacity(0.92, pres, 0.60);
    rayMat.opacity = readableOpacity(0.26, pres, 0.16);
    sweepEdgeMat.opacity = readableOpacity(0.26, pres, 0.16);
    // pointMat 透明度/点径在 _updatePointCloud 按真实/合成来源定。

    const entities = _gatherPerceptionTargets(ego, cleanStore);
    const count = Math.min(entities.length, MAX_ENTITIES);
    // 计数口径供探针/证据核对：gathered=去重后感知目标（gt+
    // perceived+设施，<=95m、限 128），brackets=60m 内角标数。
    boxMesh.userData.gatheredCount = count;
    // 来源分开计数（R3 幽灵框溯源）：diff 模式 facility 必须为 0。
    const sourceCounts = { gt: 0, perceived: 0, facility: 0 };
    for (let i = 0; i < count; i++) {
      const src = entities[i]._source;
      if (src in sourceCounts) sourceCounts[src]++;
    }
    boxMesh.userData.sourceCounts = sourceCounts;
    boxMesh.userData.perceptionMode = PERCEPTION_MODES.includes(store.perceptionMode)
      ? store.perceptionMode : 'diff';
    boxMesh.userData.nearestDist = count > 0 ? entities[0]._dist : null;
    boxMesh.userData.boxOpacity = boxMat.opacity;
    boxMesh.userData.wireOpacity = wireMat.opacity;
    Object.assign(boxMesh.userData, frameBindingOf(store, pres));

    // 2. 角标框只给 60m 内目标（entities 按距离排序，取前缀）：
    // 远处只留完整线框一层，分级而不是全叠。线框颜色按
    // 距离/置信度/动静态分级（emphasisOf）+ 新鲜度去饱和。
    let bracketCount = 0;
    while (bracketCount < count && (entities[bracketCount]._dist ?? 0) <= 60) bracketCount++;
    boxMesh.userData.bracketCount = bracketCount;
    _updateBrackets(ego, entities, bracketCount, cleanStore, boxPositions);
    boxGeo.attributes.position.needsUpdate = true;
    boxGeo.setDrawRange(0, bracketCount * VERTICES_PER_BOX);

    _updateWireframes(ego, entities, count, cleanStore, wirePositions, wireColors, pres);
    wireGeo.attributes.position.needsUpdate = true;
    wireGeo.attributes.color.needsUpdate = true;
    wireGeo.setDrawRange(0, count * VERTS_PER_WIRE);

    // 3. 关联线只给最近 24 个目标，防多目标蜘蛛网糊团。
    const rayCount = Math.min(count, 24);
    _updateRays(ego, entities, rayCount, cleanStore, rayPositions, rayColors, pres);
    rayGeo.attributes.position.needsUpdate = true;
    rayGeo.attributes.color.needsUpdate = true;
    rayGeo.setDrawRange(0, rayCount * 2);

    // 4. 更新前保险杠传感器视场包络与脉冲弧（stale 时相位已冻结）
    _updateSweep(ego, cleanStore, _frame, sweepPositions, sweepColors, sweepEdgePositions, sweepEdgeColors, pres);
    sweepGeo.attributes.position.needsUpdate = true;
    sweepGeo.attributes.color.needsUpdate = true;
    sweepEdgeGeo.attributes.position.needsUpdate = true;
    sweepEdgeGeo.attributes.color.needsUpdate = true;

    // 5. 更新精细 LiDAR 点云
    _updatePointCloud(ego, entities, cleanStore, pres);
    boxMesh.userData.pointCloudSource = pointMesh.userData.pointCloudSource;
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
    gateGeo.dispose();
    gateMat.dispose();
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

    const dist = distanceENU(ego.x, ego.y, ent.x, ent.y);
    if (dist > 95 || dist < 0.3) {
      for (let j = 0; j < FLOATS_PER_BOX; j++) positions[bi + j] = 0;
      continue;
    }

    const { halfL: rawHalfL, halfW: rawHalfW, vehH } = _entityDims(ent);
    const halfL = rawHalfL + 0.08;
    const halfW = rawHalfW + 0.06;

    const minDim = Math.min(halfL * 2, halfW * 2);
    // 角标随距放大守屏幕长度（R4 多目标可辨），仍不超框边一半。
    const cl = Math.max(0.06, Math.min(CORNER_LEN, minDim * 0.48,
      Math.max(minDim * 0.32, dist * 0.02)));
    const clV = Math.max(0.04, Math.min(cl, vehH * 0.45));

    const entZ = finiteOrNull(ent.z)
      ?? roadHeightAt(store, ent.x, ent.y, finiteOrNull(ego.z) ?? undefined);
    const [cx, cyRaw, cz] = worldToThree(ent.x, ent.y, entZ + VEHICLE_GROUND_Y);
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
    const dist = distanceENU(ego.x, ego.y, ent.x, ent.y);
    if (dist > 95 || dist < 0.3) {
      for (let j = 0; j < FLOATS_PER_WIRE; j++) { positions[bi + j] = 0; colors[bi + j] = 0; }
      continue;
    }

    const { halfL, halfW, vehH } = _entityDims(ent);
    const entZ = finiteOrNull(ent.z)
      ?? roadHeightAt(store, ent.x, ent.y, finiteOrNull(ego.z) ?? undefined);
    const [cx, cyRaw, cz] = worldToThree(ent.x, ent.y, entZ + VEHICLE_GROUND_Y);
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
  const egoGroundZ = finiteOrNull(ego.z)
    ?? roadHeightAt(store, ego.x, ego.y, undefined);
  const [ex, ey, ez] = worldToThree(ego.x, ego.y, egoGroundZ + VEHICLE_GROUND_Y + RAY_ABOVE_ROAD_M);
  const [efx, efy] = forwardENU(finiteOr(ego.heading, 0));
  const [egoFwdX, , egoFwdZ] = worldToThree(efx, efy, 0);
  const egoHalfL = dimensionOr(ego.length, 4.6, 30) * 0.5;
  const [fovR, fovG, fovB] = desaturateRgb(_hexToRgb01(SCENE.percFov), pres.saturation);
  const [brkR, brkG, brkB] = desaturateRgb(_hexToRgb01(SCENE.percBracket), pres.saturation);

  for (let i = 0; i < count; i++) {
    const ent = entities[i];
    const baseIdx = i * 6;
    if (!_isPerceivableObstacle(ent)) {
      for (let j = 0; j < 6; j++) { positions[baseIdx + j] = 0; colors[baseIdx + j] = 0; }
      continue;
    }

    const dist = distanceENU(ego.x, ego.y, ent.x, ent.y);
    const entGroundZ = finiteOrNull(ent.z)
      ?? roadHeightAt(store, ent.x, ent.y, egoGroundZ);
    const [tx, ty, tz] = worldToThree(ent.x, ent.y, entGroundZ + VEHICLE_GROUND_Y + RAY_ABOVE_ROAD_M);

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

  const egoHalfL = dimensionOr(ego.length, 4.6, 30) * 0.5;
  const [efx, efy] = forwardENU(heading);
  const bumperEnuX = ego.x + efx * egoHalfL;
  const bumperEnuY = ego.y + efy * egoHalfL;
  const egoGroundZ = finiteOrNull(ego.z)
    ?? roadHeightAt(store, bumperEnuX, bumperEnuY);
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
