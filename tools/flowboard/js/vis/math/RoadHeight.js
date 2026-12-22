import { LANE_WIDTH } from '../core/Constants.js';
import { forwardENU } from './Coord.js';

/**
 * RoadHeight.js — 路面高度单一事实源
 * 
 * 从 road_network.edges[].nodes 插值计算任意 (x,y) 点的路面高度 z。
 * 所有"路上物体"（车辆、红绿灯、路灯等）的高度都应从此函数获取，
 * 消除硬编码 viaductOffset=7.7、z=0 等魔法数字。
 * 
 * 插值逻辑复用 Curve.js 的采样算法：
 *   - 直道（2个节点）：线性插值
 *   - 弯道（多节点）：Catmull-Rom 曲线插值
 * 
 * @param {object} store SceneStore，含 roadNetwork
 * @param {number} x ENU East（前向）坐标
 * @param {number} y ENU North（侧向）坐标
 * @returns {number} 路面高度 z（无路网/越界时返回 0）
 */

/** 从 edge 的 nodes 数组采样，返回指定参数 t(0~1) 处的高度 z */
function _sampleEdgeZ(nodes, t) {
  if (!nodes || nodes.length < 2) return 0;
  t = Math.max(0, Math.min(1, t));
  
  if (nodes.length === 2) {
    const a = nodes[0], b = nodes[1];
    const az = a[2] || 0, bz = b[2] || 0;
    return az + (bz - az) * t;
  }
  
  const points = nodes.map(p => ({ x: p[0], y: p[1], z: p[2] || 0 }));
  const n = points.length;
  const i = Math.floor(t * (n - 1));
  const localT = (t * (n - 1)) - i;
  const a = points[Math.min(i, n - 2)];
  const b = points[Math.min(i + 1, n - 1)];
  return a.z + (b.z - a.z) * localT;
}

/** 计算点 (x,y) 到 edge 中心线的最近距离和投影参数 t（oneway 右偏半幅时沿右法向对齐） */
function _closestOnEdge(nodes, px, py, shiftRightM = 0) {
  if (!nodes || nodes.length < 2) return { dist: Infinity, t: 0, z: 0 };

  let minDist = Infinity;
  let minT = 0;
  let minZ = 0;

  for (let i = 0; i < nodes.length - 1; i++) {
    const a = nodes[i], b = nodes[i + 1];
    const ax0 = a[0], ay0 = a[1], bx0 = b[0], by0 = b[1];
    const dx = bx0 - ax0, dy = by0 - ay0;
    const len2 = dx * dx + dy * dy;
    if (len2 < 1e-6) continue;
    const len = Math.sqrt(len2);
    // ENU 左法向为 (-dy/len, dx/len)，故右偏 shiftRightM 为 (+dy/len, -dx/len)*shiftRightM
    const ox = shiftRightM !== 0 ? (dy / len) * shiftRightM : 0;
    const oy = shiftRightM !== 0 ? (-dx / len) * shiftRightM : 0;
    const ax = ax0 + ox, ay = ay0 + oy;

    let t = ((px - ax) * dx + (py - ay) * dy) / len2;
    t = Math.max(0, Math.min(1, t));

    const projX = ax + dx * t;
    const projY = ay + dy * t;
    const dist2 = (px - projX) * (px - projX) + (py - projY) * (py - projY);

    if (dist2 < minDist) {
      minDist = dist2;
      const edgeT = (i + t) / (nodes.length - 1);
      minT = edgeT;
      minZ = _sampleEdgeZ(nodes, edgeT);
    }
  }

  return { dist: Math.sqrt(minDist), t: minT, z: minZ };
}

/* Per-road-network edge bounding boxes. roadPitchAt calls roadHeightAt twice
 * per vehicle per frame; without this, every vehicle scans every OSM edge and
 * every segment (12k edges -> ~2.2ms/vehicle). */
const _bboxCache = new WeakMap();
function _edgeBBoxes(rn) {
  const cached = _bboxCache.get(rn);
  if (cached && cached.edges === rn.edges) return cached.boxes;
  const edges = rn.edges;
  const boxes = edges.map((edge) => {
    const nodes = edge.nodes;
    if (!nodes || nodes.length < 2) return null;
    let minX = Infinity, maxX = -Infinity, minY = Infinity, maxY = -Infinity;
    for (const n of nodes) {
      const px = Number(n[0]) || 0;
      const py = Number(n[1]) || 0;
      if (px < minX) minX = px;
      if (px > maxX) maxX = px;
      if (py < minY) minY = py;
      if (py > maxY) maxY = py;
    }
    return { minX, maxX, minY, maxY };
  });
  _bboxCache.set(rn, { edges, boxes });
  return boxes;
}

/** 路面高度查询主函数（支持 3D 竖向分层匹配） */
export function roadHeightAt(store, x, y, currentZ) {
  const rn = store && store.roadNetwork;
  if (!rn || !rn.edges || !rn.edges.length) return 0;

  const hasCurrentZ = Number.isFinite(currentZ);
  let sameLayerScore = Infinity;
  let sameLayerZ = 0;
  /* 精确同层候选：查询点落在某幅路面足迹内（dist <= 半宽+0.5，车库大厅
   * 用其放宽匹配宽）且该路面高程与 currentZ 差 <= 0.5m。汇入/分流平行
   * 重叠区（主线桥面盖住下方匝道）里，下层匝道中心线可能离查询点更近，
   * 旧 score=dist+zDiff*2 会把主线南侧车道（z=9，离主线中心 8.75m、
   * 离下层匝道中心仅 1.0m、匝道 z=7.45）误判到匝道层，标线/车辆沉进
   * 桥面 1.5m。调用方已给出 currentZ 时，同层足迹内候选必须优先于
   * 「中心更近但不同层」的候选；无精确同层候选时才走旧 score 回退，
   * 保留残留 prevZ 跨层时的 anyLayer 兜底。 */
  let exactLayerScore = Infinity;
  let exactLayerZ = 0;
  let anyLayerScore = Infinity;
  let anyLayerZ = 0;
  const bboxes = _edgeBBoxes(rn);

  for (let ei = 0; ei < rn.edges.length; ei++) {
    const edge = rn.edges[ei];
    const nodes = edge.nodes;
    if (!nodes || nodes.length < 2) continue;
    const bb = bboxes[ei];
    /* Conservative 24m pad covers half road width + garage threshold. */
    if (bb && (x < bb.minX - 24 || x > bb.maxX + 24 ||
               y < bb.minY - 24 || y > bb.maxY + 24)) continue;

    const laneWidth = edge.lane_width || LANE_WIDTH;
    const lanes = edge.lanes || 2;
    const halfWidth = (lanes * laneWidth) / 2;
    const key = edge.name != null ? String(edge.name) : String(edge.id);
    const hasLaneData = Boolean(
      rn.lane_data && ((rn.lane_data[key] && rn.lane_data[key].length) ||
        (rn.lane_data[String(edge.id)] && rn.lane_data[String(edge.id)].length))
    );
    const shiftRightM = (edge.oneway === true && !hasLaneData) ? halfWidth : 0;
    const matchHalfW = (edge.type === 'garage_hall')
      ? Math.max(halfWidth + 4.0, 13.5)
      : (halfWidth + 4.0);

    const { dist, z } = _closestOnEdge(nodes, x, y, shiftRightM);

    if (dist <= matchHalfW) {
      if (dist < anyLayerScore) {
        anyLayerScore = dist;
        anyLayerZ = z;
      }
      // 3D 竖向分层匹配：若传入当前高程，优先匹配同高度层（|z - currentZ| <= 3.2m，
      // 严格隔离 B1 -4.5m 地库 / 0m 地面 / 6.5m 高架）；若当前位置不存在同层道路
      // （例如从地库驶出到纯地面路段但 prevZ 残留 -4.5m），则回退到最近真实路面 anyLayerZ，
      // 防止车辆被锁死在地下或半空。
      const zDiff = hasCurrentZ ? Math.abs(z - currentZ) : 0;
      if (hasCurrentZ && zDiff > 3.2) continue;
      const score = dist + zDiff * 2.0;
      if (score < sameLayerScore) {
        sameLayerScore = score;
        sameLayerZ = z;
      }
      const deckHalfW = (edge.type === 'garage_hall') ? matchHalfW : halfWidth + 0.5;
      if (hasCurrentZ && zDiff <= 0.5 && dist <= deckHalfW && score < exactLayerScore) {
        exactLayerScore = score;
        exactLayerZ = z;
      }
    }
  }

  if (exactLayerScore < Infinity) return exactLayerZ;
  if (sameLayerScore < Infinity) return sameLayerZ;
  if (anyLayerScore < Infinity) return anyLayerZ;
  return hasCurrentZ ? currentZ : 0;
}

/** 简单版本：按 edge 起点到终点的距离比例插值，不做投影 */
export function roadHeightAtSimple(store, x) {
  const rn = store && store.roadNetwork;
  if (!rn || !rn.edges || !rn.edges.length) return 0;
  
  const edge = rn.edges[0];
  const nodes = edge.nodes;
  if (!nodes || nodes.length < 2) return 0;
  
  const length = edge.length || edge.length_m || 1000;
  if (length <= 0) return 0;
  
  const t = Math.max(0, Math.min(1, x / length));
  return _sampleEdgeZ(nodes, t);
}

/**
 * 计算车辆所在位置沿航向的路面俯仰角 (rad, 上坡为正)
 * 用于让车辆姿态、地面光毯、尾流、切入警示翼等贴地特效随匝道/高架坡度俯仰。
 */
export function roadPitchAt(store, x, y, heading, currentZ, sampleHalfM = 1.5) {
  const rn = store && store.roadNetwork;
  if (!rn || !rn.edges || !rn.edges.length) return 0;
  const ds = Math.max(0.5, sampleHalfM);
  const [fx, fy] = forwardENU(Number(heading) || 0);
  const zCenter = Number.isFinite(currentZ) ? currentZ : roadHeightAt(store, x, y);
  const zFwd = roadHeightAt(store, x + fx * ds, y + fy * ds, zCenter);
  const zBack = roadHeightAt(store, x - fx * ds, y - fy * ds, zCenter);
  // 防止跨出路缘/地下车库边界时高程跳变导致停放车辆俯仰异常
  if (Math.abs(zFwd - zCenter) > 0.6 || Math.abs(zBack - zCenter) > 0.6) return 0;
  const pitch = Math.atan((zFwd - zBack) / (2 * ds));
  return Math.max(-0.35, Math.min(0.35, pitch));
}