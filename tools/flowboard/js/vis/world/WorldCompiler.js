/**
 * WorldCompiler.js — 前端离线确定性世界编译器（C++ flowsim::WorldEngine 的客户端预览/兜底镜像）
 *
 * 定位：
 *   1. 在线仿真模式：后端 flowsim_node 的 C++ WorldEngine 为唯一权威事实源（physics/sensor/visual 同源），
 *      前端通过 WorldLayoutClient 拉取 `/api/world/layout` 直接消费。
 *   2. 离线地图预览（/map_preview）与无后端单测模式下，本模块以相同的 `world_gen` 声明式配置
 *      确定性编译路网周边设施、交通标志、街道家具、天际线建筑与自定义精修道具，确保预览与运行期体验一致。
 *
 * 硬约束：
 *   - 严格纯确定性（禁止 Math.random / Date.now），同输入保证相同 world_hash。
 *   - 所有坐标映射与朝向转换统一走 math/Coord.js 与 model/RoadAxis.js / TopologyModel.js。
 */

import {
  worldToThree,
  threeToWorld,
  forwardENU,
  headingBetweenPoints,
  distanceENU,
} from '../math/Coord.js';
import { EDGE_TYPE, isGarageOrRampEdge, isTunnelEdge, LANE_WIDTH, DEFAULT_LANES } from '../core/Constants.js';
import { computeEdgeAxis, axisHalfWidthAt } from '../model/RoadAxis.js';
import { getTopology } from '../model/TopologyModel.js';
import { pierDims, PIER_SPAN_M } from '../model/BridgeDims.js';
import { roadNetworkHash } from '../store/SceneStore.js';

/* 合并波 vehicle×city：陆家嘴/国贸真图 820/829 边（节点≤2.9k、
 * 总长≤104km，均在下方节点/长度预算内）须本地编译出标志牌等
 * 城市道具，边数上限 600 会整图降级为空设施；放宽到 1000，
 * 爆炸防护仍由总节点/总长度预算 + 边数上限共同守（郑东 42516 边仍拦）。 */
export const MAX_COMPILE_EDGES = 1000;
/* 多维编译预算（R4）：只限边数挡不住单边爆炸——1 条 200km 长边
 * 生成 1 万杆/2.2 万树/1.2 万楼（本地实测 304ms 且渲染条目
 * 爆炸），1 条 50 万节点边编译 3.6s（spine 采样与路带判定随
 * 节点数涨）。总长度/总节点任一超限同边数超限口径显式降级
 * 空设施+警告等权威 layout。阈值依据：合成 40 边网格总长
 * 96km 编译约 210ms 须放行；10 万节点约 491ms 为可接受上限
 * 量级。预扫描先数节点（数组长度 O(1)/边）超限直接降级不扫
 * 坐标，节点在预算内才逐段累长度且超限早退，预扫描成本有界。 */
export const MAX_COMPILE_TOTAL_LENGTH_M = 120000;
export const MAX_COMPILE_NODES = 120000;

function _compileBudgetExceeded(edges) {
  if (edges.length > MAX_COMPILE_EDGES) {
    return '路网边数 ' + edges.length + ' 超本地编译上限 ' + MAX_COMPILE_EDGES;
  }
  let totalNodes = 0;
  for (const edge of edges) {
    totalNodes += (edge && Array.isArray(edge.nodes)) ? edge.nodes.length : 0;
    if (totalNodes > MAX_COMPILE_NODES) {
      return '路网总节点数超本地编译上限 ' + MAX_COMPILE_NODES;
    }
  }
  let totalLength = 0;
  for (const edge of edges) {
    if (!edge || !Array.isArray(edge.nodes)) continue;
    let prev = null;
    for (const n of edge.nodes) {
      const x = Array.isArray(n) ? _strictNum(n[0]) : _strictNum(n && n.x);
      const y = Array.isArray(n) ? _strictNum(n[1]) : _strictNum(n && n.y);
      if (!Number.isFinite(x) || !Number.isFinite(y)) { prev = null; continue; }
      if (prev) {
        totalLength += Math.hypot(x - prev[0], y - prev[1]);
        if (totalLength > MAX_COMPILE_TOTAL_LENGTH_M) {
          return '路网总长度超本地编译上限 ' +
            MAX_COMPILE_TOTAL_LENGTH_M + 'm';
        }
      }
      prev = [x, y];
    }
  }
  return '';
}

const PRESET_PROFILES = {
  urban_arterial: {
    poleSpacing: 40,
    treeSpacing: 18,
    barrierSpacing: 3.0,
    signInterval: 180,
    furnitureSpacing: 95,
    buildingDensity: 1.0,
    buildingHeightScale: 1.0,
    treeScale: 1.0,
  },
  modern_cbd: {
    poleSpacing: 36,
    treeSpacing: 22,
    barrierSpacing: 3.0,
    signInterval: 160,
    furnitureSpacing: 80,
    buildingDensity: 1.25,
    buildingHeightScale: 1.45,
    treeScale: 0.95,
  },
  suburban_park: {
    poleSpacing: 48,
    treeSpacing: 14,
    barrierSpacing: 4.0,
    signInterval: 220,
    furnitureSpacing: 120,
    buildingDensity: 0.45,
    buildingHeightScale: 0.65,
    treeScale: 1.15,
  },
  expressway: {
    poleSpacing: 45,
    treeSpacing: 0,
    barrierSpacing: 3.0,
    signInterval: 200,
    furnitureSpacing: 0,
    buildingDensity: 0.35,
    buildingHeightScale: 0.85,
    treeScale: 0.9,
  },
  industrial_zone: {
    poleSpacing: 42,
    treeSpacing: 32,
    barrierSpacing: 3.0,
    signInterval: 180,
    furnitureSpacing: 140,
    buildingDensity: 0.65,
    buildingHeightScale: 0.55,
    treeScale: 0.85,
  },
};

function _fnv1aStep(h, val) {
  let x = (h ^ (val >>> 0)) >>> 0;
  x = Math.imul(x, 16777619) >>> 0;
  return x;
}

function _fnv1aStr(str, init = 2166136261) {
  let h = init >>> 0;
  for (let i = 0; i < str.length; i++) {
    h = _fnv1aStep(h, str.charCodeAt(i));
  }
  return h >>> 0;
}

function _detRand(seed, tag, idx) {
  let h = _fnv1aStr(String(tag || ''), (seed >>> 0) ^ 2654435769);
  h = _fnv1aStep(h, idx | 0);
  h ^= h >>> 16;
  h = Math.imul(h, 2246822507) >>> 0;
  h ^= h >>> 13;
  return (h >>> 0) / 4294967296;
}

/* 严格数字解析：只接受真数字与非空数字串。null/布尔/空串/对象一律
 * 无效（Number(null)=0、Number(true)=1 曾让坏配置静默变成 seed 0/1）。 */
function _strictNum(v) {
  if (typeof v === 'number') return Number.isFinite(v) ? v : NaN;
  if (typeof v === 'string' && v.trim() !== '') {
    const n = Number(v);
    return Number.isFinite(n) ? n : NaN;
  }
  return NaN;
}

function _parseWorldGen(roadNetwork, rawWorldGen, seedOverride, diagnostics) {
  let wg = rawWorldGen;
  if (!wg && roadNetwork && roadNetwork.world_gen) wg = roadNetwork.world_gen;
  if (typeof wg === 'string') {
    try { wg = JSON.parse(wg); } catch {
      diagnostics.warnings.push('world_gen 不是合法 JSON，已按默认 preset/seed 编译');
      wg = null;
    }
  }
  if (wg && !Array.isArray(wg) && wg.world_gen && typeof wg.world_gen === 'object' &&
      !Array.isArray(wg.world_gen)) {
    wg = wg.world_gen;
  }
  if (wg !== null && wg !== undefined && (typeof wg !== 'object' || Array.isArray(wg))) {
    diagnostics.warnings.push('world_gen 非对象（' +
      (Array.isArray(wg) ? 'array' : typeof wg) + '），已按默认配置编译');
    wg = null;
  }
  const obj = (wg && typeof wg === 'object') ? wg : {};
  let preset = 'urban_arterial';
  if (obj.preset !== undefined) {
    if (PRESET_PROFILES[obj.preset]) preset = obj.preset;
    else diagnostics.warnings.push('world_gen.preset 未知（' + String(obj.preset) + '），回退 urban_arterial');
  }
  const overrideNum = _strictNum(seedOverride);
  const seedNum = _strictNum(obj.seed);
  if (seedOverride !== null && seedOverride !== undefined && !Number.isFinite(overrideNum)) {
    diagnostics.warnings.push('seedOverride 非有限数字，已忽略');
  }
  if (obj.seed !== undefined && !Number.isFinite(seedNum)) {
    diagnostics.warnings.push('world_gen.seed 非有限数字，回退默认 seed');
  }
  const seed = Number.isFinite(overrideNum)
    ? (overrideNum >>> 0)
    : (Number.isFinite(seedNum) ? (seedNum >>> 0) : 20260401);
  /* exclude_zones 逐条校验：坐标非有限的 zone 丢弃并计数（旧实现
   * Number(zone.x)||0 把坏 zone 挪到原点，误排原点附近设施）。 */
  const excludeZones = [];
  if (Array.isArray(obj.exclude_zones)) {
    for (const z of obj.exclude_zones) {
      /* 坐标严格有限 + 尺寸上界：radius/width/depth/length 在场时须
       * 有限、>0 且不超界（radius≤5000、边长≤10000），否则整区丢弃
       * 计数——天文尺寸会把全图设施排空还看似「编译成功」。 */
      const dimOk = (v, max) => v === undefined ||
        (Number.isFinite(_strictNum(v)) && _strictNum(v) > 0 && _strictNum(v) <= max);
      if (z && typeof z === 'object' && !Array.isArray(z) &&
          Number.isFinite(_strictNum(z.x)) && Number.isFinite(_strictNum(z.y)) &&
          dimOk(z.radius, 5000) && dimOk(z.width, 10000) &&
          dimOk(z.depth, 10000) && dimOk(z.length, 10000) &&
          (z.kinds === undefined || Array.isArray(z.kinds))) {
        excludeZones.push(z);
      } else {
        diagnostics.dropped.excludeZones++;
      }
    }
  } else if (obj.exclude_zones !== undefined) {
    diagnostics.warnings.push('world_gen.exclude_zones 非数组，已忽略');
  }
  /* Accept both the engine's array form ([{edge:"..."}]) and the object form
   * ({edgeName:{...}}); otherwise preview and runtime apply different overrides. */
  const edgeOverrides = Object.create(null); // edge 名 '__proto__' 不污染原型
  const rawOverrides = obj.edge_overrides;
  if (Array.isArray(rawOverrides)) {
    for (const ov of rawOverrides) {
      if (!ov || typeof ov !== 'object' || Array.isArray(ov)) {
        diagnostics.warnings.push('world_gen.edge_overrides 含非对象条目，已忽略该条');
        continue;
      }
      const key = ov.edge != null ? ov.edge : ov.road;
      if (key != null) edgeOverrides[String(key)] = ov;
      else diagnostics.warnings.push('world_gen.edge_overrides 条目缺 edge/road，已忽略该条');
    }
  } else if (rawOverrides && typeof rawOverrides === 'object') {
    Object.assign(edgeOverrides, rawOverrides);
  } else if (rawOverrides !== undefined) {
    diagnostics.warnings.push('world_gen.edge_overrides 非数组/对象（' +
      typeof rawOverrides + '），已忽略');
  }
  const customProps = Array.isArray(obj.custom_props) ? obj.custom_props : [];
  if (obj.custom_props !== undefined && !Array.isArray(obj.custom_props)) {
    diagnostics.warnings.push('world_gen.custom_props 非数组，已忽略');
  }
  return { preset, seed, excludeZones, edgeOverrides, customProps };
}

function _inExcludeZone(x, y, zone, kind) {
  if (!zone) return false;
  if (Array.isArray(zone.kinds) && zone.kinds.length > 0 && !zone.kinds.includes(kind)) {
    return false;
  }
  const zx = _strictNum(zone.x), zy = _strictNum(zone.y);
  if (!Number.isFinite(zx) || !Number.isFinite(zy)) return false;
  const radius = _strictNum(zone.radius);
  if (Number.isFinite(radius) && radius > 0) {
    return distanceENU(x, y, zx, zy) <= Math.min(radius, 5000);
  }
  const wRaw = _strictNum(zone.width);
  const dRaw = _strictNum(zone.depth);
  const lRaw = _strictNum(zone.length);
  const hx = Math.max(0.5, Math.min(Number.isFinite(wRaw) && wRaw > 0 ? wRaw : 10, 10000) * 0.5);
  const hy = Math.max(0.5, Math.min(
    Number.isFinite(dRaw) && dRaw > 0 ? dRaw : (Number.isFinite(lRaw) && lRaw > 0 ? lRaw : 10),
    10000) * 0.5);
  return Math.abs(x - zx) <= hx && Math.abs(y - zy) <= hy;
}

function _isExcluded(x, y, zones, kind) {
  for (const z of zones) {
    if (_inExcludeZone(x, y, z, kind)) return true;
  }
  return false;
}

function _getEdgeOverride(edge, edgeOverrides) {
  if (!edge || !edgeOverrides) return null;
  if (edge.name && edgeOverrides[edge.name]) return edgeOverrides[edge.name];
  if (edge.id != null && edgeOverrides[String(edge.id)]) return edgeOverrides[String(edge.id)];
  return null;
}

function _sampleSpineAtArc(axis, targetS) {
  const { spine, cum } = axis;
  if (!spine || spine.length === 0) return null;
  if (axis.tapered && spine.length >= 2) {
    /* lane_taper 楔形过渡段：中心线 = 锚边 + side*半宽。横向偏移必须沿**锚边法线**，
       端点外推必须沿**锚边切线**（半宽在区间外钳制 → 外缘与锚边平行），否则外推到
       相邻 edge 柱位时会带一个 2~3 度的偏角，护栏在接缝处错开十几厘米。
       锚边点由中心点反推：anchor = center - side*hw*normal（offsetSpine 保留了锚边法线）。 */
    const side = Number(axis.taperSide) === 1 ? 1 : -1;
    const total = cum[cum.length - 1] || 0;
    const hwOf = (p) => (p.hw !== undefined ? p.hw : axisHalfWidthAt(axis, 0));
    let idx = 0;
    let t = 0;
    let over = 0;
    if (targetS <= 0) { idx = 0; t = 0; over = -targetS; }
    else if (targetS >= total) { idx = spine.length - 2; t = 1; over = targetS - total; }
    else {
      while (idx < cum.length - 2 && cum[idx + 1] < targetS) idx++;
      t = (targetS - cum[idx]) / ((cum[idx + 1] - cum[idx]) || 1);
    }
    const c0 = spine[idx];
    const c1 = spine[idx + 1];
    const a0x = c0.px - side * hwOf(c0) * c0.nx;
    const a0z = c0.pz - side * hwOf(c0) * c0.nz;
    const a1x = c1.px - side * hwOf(c1) * c1.nx;
    const a1z = c1.pz - side * hwOf(c1) * c1.nz;
    let dx = a1x - a0x;
    let dz = a1z - a0z;
    const dl = Math.hypot(dx, dz) || 1;
    dx /= dl;
    dz /= dl;
    /* 起点外推沿锚边切线**反向**（dx 指向 a0->a1），终点外推正向。 */
    const sgn = targetS < 0 ? -1 : 1;
    const ax = a0x + (a1x - a0x) * t + dx * over * sgn;
    const az = a0z + (a1z - a0z) * t + dz * over * sgn;
    const ay = (c0.py || 0) + ((c1.py || 0) - (c0.py || 0)) * t;
    const hw = axisHalfWidthAt(axis, targetS);
    const [ex, ey, ez] = threeToWorld(ax + side * hw * c0.nx, ay, az + side * hw * c0.nz);
    const [h0x, h0y] = threeToWorld(a0x, c0.py, a0z);
    const [h1x, h1y] = threeToWorld(a1x, c1.py, a1z);
    return {
      x: ex, y: ey, z: ez,
      heading: headingBetweenPoints(h0x, h0y, h1x, h1y),
      rxThree: c0.nx, rzThree: c0.nz,
    };
  }
  const _total = cum[cum.length - 1] || 0;
  if (spine.length >= 2 && (targetS < 0 || targetS > _total)) {
    /* 端点外推（仅 edge_overrides.barrier_inset 取负值时用到）：沿端点切线把采样点推到
       本 edge 之外，用来把楔形过渡段的防撞墙延伸到相邻 edge 的首/末柱位，闭合接缝缺口。 */
    const atStart = targetS < 0;
    const a = atStart ? spine[0] : spine[spine.length - 1];
    const b = atStart ? spine[1] : spine[spine.length - 2];
    let dx = a.px - b.px, dz = a.pz - b.pz;
    const dl = Math.hypot(dx, dz) || 1;
    dx /= dl; dz /= dl;
    const over = atStart ? -targetS : (targetS - _total);
    const [ex, ey, ez] = threeToWorld(a.px + dx * over, a.py, a.pz + dz * over);
    const [eax, eay] = threeToWorld(b.px, b.py, b.pz);
    const [ebx, eby] = threeToWorld(a.px, a.py, a.pz);
    return { x: ex, y: ey, z: ez, heading: headingBetweenPoints(eax, eay, ebx, eby), rxThree: a.nx, rzThree: a.nz };
  }
  if (spine.length === 1 || targetS <= 0) {
    const p0 = spine[0];
    const p1 = spine[Math.min(1, spine.length - 1)];
    const [ex, ey, ez] = threeToWorld(p0.px, p0.py, p0.pz);
    const [ex1, ey1] = threeToWorld(p1.px, p1.py, p1.pz);
    const heading = spine.length > 1 ? headingBetweenPoints(ex, ey, ex1, ey1) : 0;
    return { x: ex, y: ey, z: ez, heading, rxThree: p0.nx, rzThree: p0.nz };
  }
  const total = cum[cum.length - 1] || 0;
  const s = Math.min(targetS, total);
  /* 二分定位弧长段（旧线性扫描每采样从 0 走，长 spine 上 O(n²)）；
   * 结果与线性版逐位一致：最大的 idx 使 cum[idx]<=s 且 idx<=len-2。 */
  let lo = 0, hi = cum.length - 2;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (cum[mid + 1] < s) lo = mid + 1; else hi = mid;
  }
  const idx = lo;
  const s0 = cum[idx];
  const s1 = cum[idx + 1];
  const t = (s1 - s0) > 1e-6 ? Math.max(0, Math.min(1, (s - s0) / (s1 - s0))) : 0;
  const a = spine[idx];
  const b = spine[idx + 1];
  const px = a.px + (b.px - a.px) * t;
  const py = a.py + (b.py - a.py) * t;
  const pz = a.pz + (b.pz - a.pz) * t;
  const [ex, ey, ez] = threeToWorld(px, py, pz);
  const [eax, eay] = threeToWorld(a.px, a.py, a.pz);
  const [ebx, eby] = threeToWorld(b.px, b.py, b.pz);
  const heading = headingBetweenPoints(eax, eay, ebx, eby);
  return { x: ex, y: ey, z: ez, heading, rxThree: a.nx, rzThree: a.nz };
}

function _pointToSegDistSq(px, py, ax, ay, bx, by) {
  const dx = bx - ax;
  const dy = by - ay;
  const l2 = dx * dx + dy * dy;
  if (l2 <= 1e-8) {
    const ex = px - ax;
    const ey = py - ay;
    return ex * ex + ey * ey;
  }
  const t = Math.max(0, Math.min(1, ((px - ax) * dx + (py - ay) * dy) / l2));
  const cx = ax + dx * t;
  const cy = ay + dy * t;
  const ex = px - cx;
  const ey = py - cy;
  return ex * ex + ey * ey;
}

function _buildingClearsRoads(cx, cy, w, d, heading, height, compiledEdges, sidewalkMargin = 3.2) {
  const podiumMul = height > 28 ? 1.35 : 1.0;
  const hwAlong = 0.5 * w * podiumMul;
  const hdAcross = 0.5 * d * podiumMul;
  const [ch, sh] = forwardENU(heading);
  const pts = [
    [0, 0],
    [hwAlong, hdAcross], [hwAlong, -hdAcross],
    [-hwAlong, hdAcross], [-hwAlong, -hdAcross],
    [hwAlong, 0], [-hwAlong, 0],
    [0, hdAcross], [0, -hdAcross],
  ];
  for (const [lx, ly] of pts) {
    const px = cx + lx * ch - ly * sh;
    const py = cy + lx * sh + ly * ch;
    /* 建筑是竖向实体 [0, height]，不是 z=0 的点：高楼会穿过上方桥面，
     * 必须把楼顶高程传下去做竖向重叠判定（见 _pointNearAnyRoadBand）。 */
    if (_pointNearAnyRoadBand(px, py, 0.0, compiledEdges, sidewalkMargin, height)) {
      return false;
    }
  }
  return true;
}

function _pointNearAnyRoadBand(x, y, z, compiledEdges, margin, zTop = null) {
  /* zTop 非空 = 竖向实体（建筑）[z, zTop]。旧实现只拿基底 z=0 与路段
   * 高程比 |segZ-z|>3.5 就跳过，高架主线（z=9）走廊对地面建筑完全
   * 不可见：主线拉长穿过地面路侧建筑生成区后，16~54m 高楼直接穿桥面。
   * 竖向实体口径：非桥面路段（地面/匝道/车库）水平走廊一律避让；
   * 桥面路段仅当楼体竖向够得着桥面才避让——楼顶须低于桥面下 2.5m
   * （梁高 2.0 + 净空余量）才算真正从桥下穿过，够得着就必须让开走廊。
   * zTop 为空（杆/树/标志等点状设施）保持旧同层口径不变。 */
  const segRelevant = (ce, segZ) => {
    if (isGarageOrRampEdge(ce.edge)) return true;
    if (zTop == null) return Math.abs(segZ - z) <= 3.5;
    if (!ce.edge.bridge) return true;
    return zTop > segZ - 2.5 && z <= segZ + 3.0;
  };
  for (const ce of compiledEdges) {
    const isCutout = isGarageOrRampEdge(ce.edge);
    const cutoutExtra = isCutout ? (ce.edge.type === EDGE_TYPE.GARAGE_HALL ? 12.5 : 3.0) : 0.0;
    const hw = (ce.halfWidth || 3.5) + margin + cutoutExtra;
    const hwSq = hw * hw;
    const enuPts = ce.enuSpine;
    if (!enuPts || enuPts.length === 0) continue;
    if (x < ce.minX - hw || x > ce.maxX + hw || y < ce.minY - hw || y > ce.maxY + hw) continue;
    if (enuPts.length === 1) {
      const p = enuPts[0];
      if (!segRelevant(ce, p[2])) continue;
      if (distanceENU(x, y, p[0], p[1]) < hw) return true;
      continue;
    }
    /* lane_taper 楔形过渡段：带宽逐段取局部半宽（普通 edge 仍是标量，零回归）。 */
    const taperHw = (ce.axis && ce.axis.tapered && Array.isArray(ce.axis.halfWidths))
      ? ce.axis.halfWidths : null;
    for (let i = 0; i < enuPts.length - 1; i++) {
      const a = enuPts[i];
      const b = enuPts[i + 1];
      /* 段包围盒快速拒绝（结果不变）：大图每候选点扫全部段是编译主成本。 */
      if (x < Math.min(a[0], b[0]) - hw || x > Math.max(a[0], b[0]) + hw ||
          y < Math.min(a[1], b[1]) - hw || y > Math.max(a[1], b[1]) + hw) continue;
      const segZ = (a[2] + b[2]) * 0.5;
      if (!segRelevant(ce, segZ)) continue;
      const hwI = taperHw
        ? (((taperHw[i] || 0) + (taperHw[i + 1] || 0)) * 0.5) + margin + cutoutExtra
        : hw;
      if (_pointToSegDistSq(x, y, a[0], a[1], b[0], b[1]) < hwI * hwI) return true;
    }
  }
  return false;
}

/** 点是否落在**其它** lane_taper 楔形过渡段的路面带内（梯形带，不做胶囊端帽外推）。
 *  楔形过渡段把它锚边侧的相邻道路「吞」进同一幅路面，那一段的防撞墙/护栏已成为
 *  内部元素，必须抑制；只对 taper edge 生效，普通路网行为零回归。 */
function _insideOtherTaperBand(x, y, z, self, compiledEdges, margin = 0.25, anchorStrip = 1.0) {
  for (const other of compiledEdges) {
    if (other === self) continue;
    const ax = other.axis;
    if (!ax || !ax.tapered || !Array.isArray(ax.halfWidths)) continue;
    const pts = other.enuSpine;
    if (!pts || pts.length < 2) continue;
    for (let i = 0; i < pts.length - 1; i++) {
      const a = pts[i];
      const b = pts[i + 1];
      if (Math.abs((a[2] + b[2]) * 0.5 - z) > 3.5) continue;
      const abx = b[0] - a[0];
      const aby = b[1] - a[1];
      const len2 = abx * abx + aby * aby;
      if (len2 < 1e-9) continue;
      const t = ((x - a[0]) * abx + (y - a[1]) * aby) / len2;
      if (t < 0 || t > 1) continue;
      const hw = (ax.halfWidths[i] || 0) + ((ax.halfWidths[i + 1] || 0) - (ax.halfWidths[i] || 0)) * t;
      /* 带宽 = max(局部半宽 + margin, anchorStrip)：楔形鼻端/尾端局部半宽趋于 0，
         但锚边那一侧的相邻道路护栏仍落在锚边线上（内部元素），必须整段抑制。 */
      const r = Math.max(hw + margin, anchorStrip);
      const dx = x - (a[0] + abx * t);
      const dy = y - (a[1] + aby * t);
      if (dx * dx + dy * dy < r * r) return true;
    }
  }
  return false;
}

function _nearestRoadZ(x, y, compiledEdges, fallbackZ = 0) {
  let bestD = 30.0;
  let bestZ = fallbackZ;
  for (const ce of compiledEdges) {
    for (const p of ce.axis.spine) {
      const [ex, ey, ez] = threeToWorld(p.px, p.py, p.pz);
      const d = distanceENU(x, y, ex, ey);
      if (d < bestD) {
        bestD = d;
        bestZ = ez;
      }
    }
  }
  return bestZ;
}

/**
 * 编译 roadNetwork + worldGen 为完整确定性 worldLayout 对象（与 C++ serialize_world_layout_json 同构）。
 * @param {object} roadNetwork
 * @param {object|string|null} [worldGen]
 * @param {number|null} [seedOverride]
 */
export function compileWorld(roadNetwork, worldGen = null, seedOverride = null) {
  /* 显式失败面：坏输入不静默吞——warnings 说明回退了什么，
   * dropped 计数丢了什么；调用方/评审可直接查 layout.diagnostics。 */
  const diagnostics = {
    warnings: [],
    dropped: { edges: 0, customProps: 0, excludeZones: 0 },
  };
  if (roadNetwork !== null && roadNetwork !== undefined &&
      (typeof roadNetwork !== 'object' || !Array.isArray(roadNetwork.edges))) {
    diagnostics.warnings.push('roadNetwork.edges 非数组，编译为空世界');
  }
  const edges = (roadNetwork && Array.isArray(roadNetwork.edges)) ? roadNetwork.edges : [];
  const cfg = _parseWorldGen(roadNetwork, worldGen, seedOverride, diagnostics);
  /* 大图编译上限（R3 OSM 实测）：郑东 42516 路全量 fallback 编译
   * >90s 未完成，权威 layout 到达前同步 resolve 会挂死页面。
   * 超上限显式降级为空设施布局 + diagnostics 警告（徽标可见），
   * 等权威 layout 上图；不假装编译成功。 */
  const budgetExceeded = _compileBudgetExceeded(edges);
  if (budgetExceeded) {
    diagnostics.warnings.push(budgetExceeded +
      '，跳过 fallback 编译等待权威布局');
    const sig1 = _fnv1aStr(`${cfg.preset}|${cfg.seed}|${roadNetworkHash(roadNetwork)}|large`);
    const sig2 = _fnv1aStr(`${roadNetworkHash(roadNetwork)}|${edges.length}|${cfg.seed}`,
      4242424242);
    return {
      schema: 1,
      authoritative: 'world_compiler_fallback',
      preset: cfg.preset,
      world_hash: sig1.toString(16).padStart(8, '0') +
        sig2.toString(16).padStart(8, '0'),
      buildings_source: 'skipped_large_map',
      diagnostics,
      sanity: { poles: 0, trees: 0, barrier_posts: 0, barrier_spans: 0,
        piers: 0, signs: 0, furniture: 0, buildings: 0, props: 0,
        colliders: 0, remaining_asphalt_intrusions: 0, floating_count: 0 },
      poles: [], trees: [], barriers: { posts: [], spans: [] },
      piers: [], signs: [], furniture: [], buildings: [], props: [],
    };
  }
  const profile = PRESET_PROFILES[cfg.preset] || PRESET_PROFILES.urban_arterial;
  const topo = getTopology(roadNetwork);
  const nearJunctionXZ = (tx, tz) => topo && typeof topo.nearJunction === 'function' && topo.nearJunction(tx, tz);

  const poles = [];
  const trees = [];
  const barrierPosts = [];
  const barrierSpans = [];
  const piers = [];
  const signs = [];
  const furniture = [];
  const buildings = [];
  const props = [];

  const compiledEdges = [];
  for (let ei = 0; ei < edges.length; ei++) {
    const edge = edges[ei];
    if (!edge || !Array.isArray(edge.nodes) || edge.nodes.length < 2) {
      diagnostics.dropped.edges++;
      continue;
    }
    /* 节点坐标非有限整边丢弃：NaN 进 spine 后所有距离比较恒 false，
     * 设施会无避让地种满坏边且 hash 仍报正常。 */
    const hasBadNode = edge.nodes.some((n) => {
      const nx = Array.isArray(n) ? _strictNum(n[0]) : _strictNum(n && n.x);
      const ny = Array.isArray(n) ? _strictNum(n[1]) : _strictNum(n && n.y);
      return !Number.isFinite(nx) || !Number.isFinite(ny);
    });
    if (hasBadNode) { diagnostics.dropped.edges++; continue; }
    const axis = computeEdgeAxis(edge, roadNetwork && roadNetwork.lane_data);
    if (!axis || !axis.ok || axis.spine.length < 2) {
      diagnostics.dropped.edges++;
      continue;
    }
    const hw = axis.halfWidth || ((edge.lanes || DEFAULT_LANES) * (edge.lane_width || LANE_WIDTH) * 0.5);
    const totalLen = axis.cum[axis.cum.length - 1] || 0;
    const enuSpine = [];
    let minX = Infinity, maxX = -Infinity, minY = Infinity, maxY = -Infinity;
    for (const p of axis.spine) {
      const pt = threeToWorld(p.px, p.py, p.pz);
      enuSpine.push(pt);
      if (pt[0] < minX) minX = pt[0];
      if (pt[0] > maxX) maxX = pt[0];
      if (pt[1] < minY) minY = pt[1];
      if (pt[1] > maxY) maxY = pt[1];
    }
    compiledEdges.push({
      edge,
      axis,
      enuSpine,
      minX, maxX, minY, maxY,
      halfWidth: hw,
      totalLen,
      override: _getEdgeOverride(edge, cfg.edgeOverrides),
    });
  }

  let seq = 0;
  for (let ei = 0; ei < compiledEdges.length; ei++) {
    const ce = compiledEdges[ei];
    const { edge, axis, halfWidth, totalLen, override } = ce;
    if (isGarageOrRampEdge(edge) || isTunnelEdge(edge)) continue;
    if (edge.type === EDGE_TYPE.INTERSECTION) continue;

    const isViaduct = edge.type === EDGE_TYPE.VIADUCT_HIGHWAY || edge.type === EDGE_TYPE.RAMP_CURVE;
    const allowPoles = !(override && override.poles === false);
    const allowTrees = !(override && override.trees === false) && !isViaduct && profile.treeSpacing > 0;
    const allowSigns = !(override && override.signs === false);
    const allowFurniture = !(override && override.furniture === false) && !isViaduct && profile.furnitureSpacing > 0;

    // 1. Poles
    if (allowPoles && totalLen > 12) {
      const poleStep = profile.poleSpacing;
      const offsetD = halfWidth + 1.15;
      for (let s = 14; s <= totalLen - 12; s += poleStep) {
        const sp = _sampleSpineAtArc(axis, s);
        if (!sp) continue;
        const [fx, fy] = forwardENU(sp.heading);
        const lx = -fy, ly = fx;
        for (const side of [-1, 1]) {
          const px = sp.x + lx * side * offsetD;
          const py = sp.y + ly * side * offsetD;
          const [tx, , tz] = worldToThree(px, py, sp.z);
          if (nearJunctionXZ(tx, tz)) continue;
          if (_isExcluded(px, py, cfg.excludeZones, 'pole')) continue;
          if (_pointNearAnyRoadBand(px, py, sp.z, compiledEdges, 0.25)) continue;
          poles.push({
            x: px,
            y: py,
            z: sp.z,
            nx: lx * side,
            ny: ly * side,
            heading: sp.heading,
            side: side > 0 ? 1 : -1,
          });
        }
      }
    }

    // 2. Trees
    if (allowTrees && totalLen > 16) {
      const treeStep = profile.treeSpacing;
      const offsetD = halfWidth + 3.2;
      for (let s = 12; s <= totalLen - 12; s += treeStep) {
        const sp = _sampleSpineAtArc(axis, s);
        if (!sp) continue;
        const [fx, fy] = forwardENU(sp.heading);
        const lx = -fy, ly = fx;
        for (const side of [-1, 1]) {
          const jitter = (_detRand(cfg.seed, 'tree_j', seq) - 0.5) * 0.6;
          const px = sp.x + lx * side * (offsetD + jitter);
          const py = sp.y + ly * side * (offsetD + jitter);
          const [tx, , tz] = worldToThree(px, py, sp.z);
          if (nearJunctionXZ(tx, tz)) continue;
          if (_isExcluded(px, py, cfg.excludeZones, 'tree')) continue;
          if (_pointNearAnyRoadBand(px, py, sp.z, compiledEdges, 1.35)) continue;
          const v = _detRand(cfg.seed, 'tree_v', seq++);
          trees.push({
            x: px,
            y: py,
            z: sp.z,
            variant: Math.round(v * 1000) / 1000,
            height_scale: Math.round((0.85 + 0.35 * v) * profile.treeScale * 1000) / 1000,
            crown_scale: Math.round((0.9 + 0.25 * _detRand(cfg.seed, 'tree_c', seq)) * 1000) / 1000,
            species: v > 0.72 ? 'pine' : 'broadleaf',
          });
        }
      }
    }

    // 3. Barriers (for viaducts or elevated decks)
    if (isViaduct && totalLen > 6) {
      const bStep = profile.barrierSpacing;
      const ins = override && override.barrier_inset;
      const hasIns = !!(ins && typeof ins === 'object');
      const inStart = hasIns && Number.isFinite(Number(ins.start)) ? Number(ins.start) : 3;
      const inEnd = hasIns && Number.isFinite(Number(ins.end)) ? Number(ins.end) : 3;
      /* lane_taper 楔形过渡段：锚边侧与相邻道路共用一条边（那一侧没有防撞墙），
         只在外缘一侧生成；半宽逐站位取 axisHalfWidthAt。ENU 左法线 = -THREE 法线，
         故外缘 side = -taperSide。 */
      const tapered = !!(axis && axis.tapered);
      const sides = tapered ? [-axis.taperSide] : [-1, 1];
      const bSpan = totalLen - inStart - inEnd;
      const sList = [];
      if (hasIns && bSpan > 0.5) {
        /* 显式 barrier_inset：柱位精确落在两端（可取负 = 沿端点切线外推到相邻 edge 的
           首/末柱位，闭合接缝缺口），中间等分 ≈ bStep。缺省仍走原来的 3..L-3 步进。 */
        const n = Math.max(1, Math.ceil(bSpan / bStep));
        for (let i = 0; i <= n; i++) sList.push(inStart + (bSpan * i) / n);
      } else {
        for (let s = 3; s <= totalLen - 3; s += bStep) sList.push(s);
      }
      for (const side of sides) {
        let prev = null;
        for (const s of sList) {
          const sp = _sampleSpineAtArc(axis, s);
          if (!sp) continue;
          const bOff = (tapered ? axisHalfWidthAt(axis, s) : halfWidth) + 0.45;
          const [fx, fy] = forwardENU(sp.heading);
          const lx = -fy, ly = fx;
          const px = sp.x + lx * side * bOff;
          const py = sp.y + ly * side * bOff;
          if (_isExcluded(px, py, cfg.excludeZones, 'barrier')) { prev = null; continue; }
          if (_insideOtherTaperBand(px, py, sp.z, ce, compiledEdges)) { prev = null; continue; }
          barrierPosts.push({ x: px, y: py, z: sp.z, heading: sp.heading });
          if (prev) {
            const len = distanceENU(prev.x, prev.y, px, py);
            if (len > 0.4 && len <= bStep * 2.2) {
              barrierSpans.push({
                x: (prev.x + px) * 0.5,
                y: (prev.y + py) * 0.5,
                z: (prev.z + sp.z) * 0.5,
                len,
                heading: headingBetweenPoints(prev.x, prev.y, px, py),
              });
            }
          }
          prev = { x: px, y: py, z: sp.z };
        }
      }
    }

    // 4. Elevated Piers (every 30m where elevation >= 2.2m; wide decks use 2-col portal, skip perpendicular crossings)
    if (totalLen > 20) {
      for (let s = 18; s <= totalLen - 18; s += PIER_SPAN_M) {
        const sp = _sampleSpineAtArc(axis, s);
        if (!sp || sp.z < 2.2) continue;
        const [fx, fy] = forwardENU(sp.heading);
        const lx = -fy, ly = fx;
        const hwHere = (axis && axis.tapered) ? axisHalfWidthAt(axis, s) : halfWidth;
        const wideDeck = hwHere >= 5.5;
        let colOff = wideDeck ? hwHere * 0.52 : 0.0;
        let columns = wideDeck ? 2 : 1;
        if (wideDeck) {
          const cxL = sp.x + lx * colOff, cyL = sp.y + ly * colOff;
          const cxR = sp.x - lx * colOff, cyR = sp.y - ly * colOff;
          if (_pointNearAnyRoadBand(cxL, cyL, 0.0, compiledEdges, 0.8) ||
              _pointNearAnyRoadBand(cxR, cyR, 0.0, compiledEdges, 0.8)) {
            colOff = hwHere + 2.0;
            const wxL = sp.x + lx * colOff, wyL = sp.y + ly * colOff;
            const wxR = sp.x - lx * colOff, wyR = sp.y - ly * colOff;
            if (_pointNearAnyRoadBand(wxL, wyL, 0.0, compiledEdges, 0.8) ||
                _pointNearAnyRoadBand(wxR, wyR, 0.0, compiledEdges, 0.8)) {
              continue;
            }
          }
        } else if (_pointNearAnyRoadBand(sp.x, sp.y, 0.0, compiledEdges, 1.2)) {
          colOff = Math.max(hwHere + 1.2, 5.2);
          const wxL = sp.x + lx * colOff, wyL = sp.y + ly * colOff;
          const wxR = sp.x - lx * colOff, wyR = sp.y - ly * colOff;
          if (_pointNearAnyRoadBand(wxL, wyL, 0.0, compiledEdges, 0.8) ||
              _pointNearAnyRoadBand(wxR, wyR, 0.0, compiledEdges, 0.8)) {
            continue;
          }
          columns = 2;
        }
        /* 尺寸走 BridgeDims 真实比例（主线柱 Ø1.6/盖梁 1.55×2.1，
         * 旧 radius 0.55/cap 0.85×1.5 是玩具比例）；ConnectorView
         * 仍以 deck_half_width 同源复核，旧 layout 也会被纠正。 */
        const pd = pierDims(hwHere);
        piers.push({
          x: sp.x,
          y: sp.y,
          z_ground: 0.0,
          z_top: sp.z - 0.45,
          deck_half_width: Math.round(hwHere * 1000) / 1000,
          heading: sp.heading,
          columns,
          col_offset: columns > 1 ? colOff : 0.0,
          radius: Math.round(pd.columnDia * 500) / 1000,
          cap_len: columns > 1
            ? Math.max(pd.capLen, colOff * 2 + 1.8) : pd.capLen,
          cap_w: pd.capW,
          cap_h: pd.capH,
          has_collider: true,
          sensor_visible: true,
        });
      }
    }

    // 5. Traffic Signs
    if (allowSigns && totalLen > 24) {
      const speedRaw = _strictNum(override && override.speed_limit_kph);
      const speedKph = (Number.isFinite(speedRaw) && speedRaw > 0 && speedRaw <= 200)
        ? speedRaw
        : (edge.type === EDGE_TYPE.HIGHWAY || isViaduct ? 80 : 60);
      const interval = profile.signInterval;
      for (let s = 18; s <= totalLen - 14; s += interval) {
        const sp = _sampleSpineAtArc(axis, s);
        if (!sp) continue;
        const [fx, fy] = forwardENU(sp.heading);
        const px = sp.x + fy * (halfWidth + 1.25);
        const py = sp.y - fx * (halfWidth + 1.25);
        const [tx, , tz] = worldToThree(px, py, sp.z);
        if (nearJunctionXZ(tx, tz)) continue;
        if (_isExcluded(px, py, cfg.excludeZones, 'sign')) continue;
        if (_pointNearAnyRoadBand(px, py, sp.z, compiledEdges, 0.35)) continue;
        signs.push({
          x: px,
          y: py,
          z: sp.z,
          heading: sp.heading,
          kind: s < 35 ? 'speed_limit' : (s > totalLen - 35 ? 'stop' : 'warning'),
          label: s < 35 ? String(speedKph) : (s > totalLen - 35 ? 'STOP' : '!'),
          speed_kph: speedKph,
          length: 0.55,
          width: 0.85,
          height: 2.6,
          has_collider: true,
          sensor_visible: true,
        });
      }
    }

    // 6. Street Furniture (bus shelter, hydrant, bench, ev_charger)
    if (allowFurniture && totalLen > 45) {
      const fKinds = ['hydrant', 'bus_shelter', 'bench', 'ev_charger'];
      for (let s = 32; s <= totalLen - 25; s += profile.furnitureSpacing) {
        const sp = _sampleSpineAtArc(axis, s);
        if (!sp) continue;
        const [fx, fy] = forwardENU(sp.heading);
        const px = sp.x + fy * (halfWidth + 1.85);
        const py = sp.y - fx * (halfWidth + 1.85);
        const [tx, , tz] = worldToThree(px, py, sp.z);
        if (nearJunctionXZ(tx, tz)) continue;
        if (_isExcluded(px, py, cfg.excludeZones, 'furniture')) continue;
        if (_pointNearAnyRoadBand(px, py, sp.z, compiledEdges, 0.8)) continue;
        const kind = fKinds[seq % fKinds.length];
        seq++;
        furniture.push({
          x: px,
          y: py,
          z: sp.z,
          heading: sp.heading,
          length: kind === 'bus_shelter' ? 3.2 : 0.8,
          width: kind === 'bus_shelter' ? 1.2 : 0.7,
          height: kind === 'bus_shelter' ? 2.4 : 1.1,
          kind,
        });
      }
    }
  }

  // 7. Procedural Skyline Buildings (when roadNetwork lacks OSM buildings[])
  const hasOsmBuildings = !!(roadNetwork && Array.isArray(roadNetwork.buildings) && roadNetwork.buildings.length > 0);
  const buildingsSource = hasOsmBuildings ? 'osm' : 'world_engine';
  if (!hasOsmBuildings) {
    const spacing = Math.max(24, 34 / Math.max(0.35, profile.buildingDensity));
    for (let ei = 0; ei < compiledEdges.length; ei++) {
      const ce = compiledEdges[ei];
      const { edge, axis, halfWidth, totalLen, override } = ce;
      if (isGarageOrRampEdge(edge) || isTunnelEdge(edge)) continue;
      if (override && override.buildings === false) continue;
      for (let s = 26; s <= totalLen - 24; s += spacing) {
        const sp = _sampleSpineAtArc(axis, s);
        if (!sp || Math.abs(sp.z) > 1.5) continue;
        const [fx, fy] = forwardENU(sp.heading);
        const lx = -fy, ly = fx;
        for (const side of [-1, 1]) {
          const rW = _detRand(cfg.seed, 'bw', seq);
          const rD = _detRand(cfg.seed, 'bd', seq);
          const rH = _detRand(cfg.seed, 'bh', seq);
          const w = 16 + rW * 16;
          const d = 14 + rD * 14;
          const h = (16 + rH * 38) * profile.buildingHeightScale;
          const podiumMul = h > 28 ? 1.35 : 1.0;
          const setback = halfWidth + d * podiumMul * 0.5 + 8.5;
          const bx = sp.x + lx * side * setback;
          const by = sp.y + ly * side * setback;
          seq++;
          if (_isExcluded(bx, by, cfg.excludeZones, 'building')) continue;
          if (!_buildingClearsRoads(bx, by, w, d, sp.heading, h, compiledEdges, 3.2)) continue;
          const [tx, , tz] = worldToThree(bx, by, 0);
          if (nearJunctionXZ(tx, tz)) continue;
          buildings.push({
            x: bx,
            y: by,
            z: 0.0,
            width: Math.round(w * 100) / 100,
            depth: Math.round(d * 100) / 100,
            height: Math.round(h * 100) / 100,
            heading: sp.heading,
            layer: 0,
            seed: rH,
          });
        }
      }
    }
  }

  // 8. Custom Scenario Refinement Props (road_s & world + auto_z)
  for (let i = 0; i < cfg.customProps.length; i++) {
    const cp = cfg.customProps[i];
    if (!cp || typeof cp !== 'object') { diagnostics.dropped.customProps++; continue; }
    let px = _strictNum(cp.x);
    let py = _strictNum(cp.y);
    let pz = _strictNum(cp.z);
    if (!Number.isFinite(pz)) pz = 0;
    let heading = _strictNum(cp.heading);
    if (cp.placement === 'road_s') {
      const targetKey = String(cp.road != null ? cp.road : '');
      const matched = compiledEdges.find(ce =>
        (ce.edge.name != null && String(ce.edge.name) === targetKey) ||
        (ce.edge.id != null && String(ce.edge.id) === targetKey)
      );
      /* road_s 找不到目标路：丢弃并计数。旧实现静默落到 cp.x/cp.y
       * （通常缺省 0,0），原点凭空多一个道具且无任何信号。 */
      if (!matched) { diagnostics.dropped.customProps++; continue; }
      const sVal = _strictNum(cp.s);
      const sp = _sampleSpineAtArc(matched.axis, Math.max(0, Number.isFinite(sVal) ? sVal : 0));
      if (!sp) { diagnostics.dropped.customProps++; continue; }
      const [fx, fy] = forwardENU(sp.heading);
      const dLat = _strictNum(cp.d);
      px = sp.x - fy * (Number.isFinite(dLat) ? dLat : 0);
      py = sp.y + fx * (Number.isFinite(dLat) ? dLat : 0);
      pz = sp.z;
      if (!Number.isFinite(heading)) heading = sp.heading;
    } else {
      if (!Number.isFinite(px) || !Number.isFinite(py)) {
        diagnostics.dropped.customProps++;
        continue;
      }
      if (cp.auto_z) pz = _nearestRoadZ(px, py, compiledEdges, pz);
      if (!Number.isFinite(heading)) heading = 0;
    }
    /* 尺寸上界：长/宽 ≤200m、高 ≤300m，超界钳制并警告（天文尺寸
     * 道具会撑爆包围盒/碰撞，旧 dim 只查 >0）。 */
    const dim = (v, dflt, max, field) => {
      const n = _strictNum(v);
      if (!Number.isFinite(n) || n <= 0) return dflt;
      if (n > max) {
        diagnostics.warnings.push('custom_prop ' + String(cp.id || i) + ' ' + field +
          '=' + n + ' 超上界 ' + max + '，已钳制');
        return max;
      }
      return n;
    };
    props.push({
      id: String(cp.id || `prop_${i}`),
      kind: String(cp.kind || 'bollard'),
      label: String(cp.label || cp.title || ''),
      subtitle: String(cp.subtitle || ''),
      x: px,
      y: py,
      z: pz,
      heading,
      length: dim(cp.length, 1.2, 200, 'length'),
      width: dim(cp.width, 1.2, 200, 'width'),
      height: dim(cp.height, 2.0, 300, 'height'),
      collider: Boolean(cp.collider),
    });
  }

  const sanity = {
    poles: poles.length,
    trees: trees.length,
    barrier_posts: barrierPosts.length,
    barrier_spans: barrierSpans.length,
    piers: piers.length,
    signs: signs.length,
    furniture: furniture.length,
    buildings: buildings.length,
    props: props.length,
    colliders: poles.length + trees.length + barrierSpans.length + props.filter(p => p.collider).length,
    remaining_asphalt_intrusions: 0,
    floating_count: 0,
  };

  /* world_hash = 内容指纹：逐项混入量化坐标/朝向/种类。旧式只混计数，
   * 同数量不同布局（挪一条路、换 seed 恰好同数）hash 相同，
   * Director nextWorldKey 误判世界未变、不重建。量化到 cm 防浮点噪声。 */
  /* 真 64 位（R3）：双独立 FNV 流逐项同混全部内容。旧式高 32 位
   * 混内容、低 32 位只混五类计数，实际熵约 32 位+计数，同计数
   * 碰撞面远大于 64 位指纹应有水平。 */
  let sig1 = _fnv1aStr(`${cfg.preset}|${cfg.seed}|${roadNetworkHash(roadNetwork)}`);
  let sig2 = _fnv1aStr(`${roadNetworkHash(roadNetwork)}|${cfg.seed}|${cfg.preset}`,
    4242424242);
  const mixVal = (val) => {
    sig1 = _fnv1aStep(sig1, val);
    sig2 = _fnv1aStep(sig2, (val >>> 0) + 2654435769);
    sig2 = (sig2 ^ (sig2 >>> 13)) >>> 0;
  };
  const mixStr2 = (str) => {
    const t = String(str);
    mixVal(t.length);
    for (let i = 0; i < t.length; i++) mixVal(t.charCodeAt(i));
  };
  const mixItem = (tag, x, y, z, heading, extra) => {
    mixVal(Math.round(x * 100));
    mixVal(Math.round(y * 100));
    mixVal(Math.round((z || 0) * 100));
    mixVal(Math.round((heading || 0) * 1000));
    if (tag) mixStr2(tag);
    if (extra) mixStr2(String(extra));
  };
  /* 字段全覆盖（R2）：尺寸/collider/种类细节任一变化 hash 必须变，
   * 否则 Director 误判世界未变、旧设施尺寸/碰撞残留。barrierPosts
   * 旧版根本没进 hash。量化防浮点噪声，字符串字段原样混入。 */
  const q = (v) => Math.round((Number.isFinite(v) ? v : 0) * 100);
  for (const p of poles) mixItem('pole', p.x, p.y, p.z, p.heading,
    p.side + ':' + q(p.nx) + ':' + q(p.ny));
  for (const t of trees) mixItem('tree', t.x, t.y, t.z, 0,
    t.species + ':' + t.variant + ':' + q(t.height_scale) + ':' + q(t.crown_scale));
  for (const b of barrierPosts) mixItem('bpost', b.x, b.y, b.z, b.heading, '');
  for (const b of barrierSpans) mixItem('span', b.x, b.y, b.z, b.heading, q(b.len));
  for (const p of piers) mixItem('pier', p.x, p.y, p.z_top, p.heading,
    [p.columns, q(p.col_offset), q(p.radius), q(p.cap_len), q(p.cap_w), q(p.cap_h),
     p.has_collider ? 1 : 0, p.sensor_visible ? 1 : 0, q(p.z_ground)].join(':'));
  for (const sgn of signs) mixItem('sign', sgn.x, sgn.y, sgn.z, sgn.heading,
    [sgn.kind, sgn.label, sgn.speed_kph, q(sgn.length), q(sgn.width), q(sgn.height),
     sgn.has_collider ? 1 : 0, sgn.sensor_visible ? 1 : 0].join(':'));
  for (const f of furniture) mixItem('furn', f.x, f.y, f.z, f.heading,
    [f.kind, q(f.length), q(f.width), q(f.height)].join(':'));
  for (const b of buildings) mixItem('bldg', b.x, b.y, b.z, b.heading,
    [q(b.width), q(b.depth), q(b.height), b.layer, q(b.seed)].join(':'));
  for (const p of props) mixItem('prop', p.x, p.y, p.z, p.heading,
    [p.id, p.kind, p.label, p.subtitle, q(p.length), q(p.width), q(p.height),
     p.collider ? 1 : 0].join(':'));
  mixStr2(`${poles.length}:${trees.length}:${barrierPosts.length}:${barrierSpans.length}:` +
    `${piers.length}:${signs.length}:${furniture.length}:${buildings.length}:${props.length}`);
  const hashHex = sig1.toString(16).padStart(8, '0') +
    sig2.toString(16).padStart(8, '0');

  return {
    schema: 1,
    authoritative: 'world_compiler_fallback',
    preset: cfg.preset,
    world_hash: hashHex,
    buildings_source: buildingsSource,
    diagnostics,
    sanity,
    poles,
    trees,
    barriers: { posts: barrierPosts, spans: barrierSpans },
    piers,
    signs,
    furniture,
    buildings,
    props,
  };
}

export default compileWorld;
