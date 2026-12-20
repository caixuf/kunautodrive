import { forwardENU } from './Coord.js';
import { HUD } from '../theme/tokens.js';

export function edgeNodesENU(edge) {
  if (!edge || !Array.isArray(edge.nodes) || edge.nodes.length < 2) return [];
  /* 字符串节点严格拒绝（与 MinimapHUD.isValidMinimapEdge 同口径）：
   * 旧实现 Number() 强转字符串节点照画、模型层却判无路，
   * 「画了路却报空态/报有路却画不出」两头对不上。任一节点非法
   * 整边作废，不跳过坏点把相邻点连成假段。 */
  const pts = [];
  for (const p of edge.nodes) {
    if (!Array.isArray(p) || p.length < 2 ||
        typeof p[0] !== 'number' || !Number.isFinite(p[0]) ||
        typeof p[1] !== 'number' || !Number.isFinite(p[1])) return [];
    pts.push([p[0], p[1]]);
  }
  return pts;
}

/** 点到线段距离（ENU 米）。 */
export function pointSegmentDistance(px, py, ax, ay, bx, by) {
  const dx = bx - ax, dy = by - ay;
  const len2 = dx * dx + dy * dy;
  let t = len2 > 0 ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0;
  t = Math.max(0, Math.min(1, t));
  return Math.hypot(px - (ax + t * dx), py - (ay + t * dy));
}

/**
 * 边是否与 ego 周围 radius 范围相交（段-圆相交，含长边穿越：
 * 两端点都在范围外但线段穿过范围也算）。小地图 hasRoads 判定
 * 与 drawRoadNetwork2D 绘制过滤共用本函数，口径单源——旧实现
 * hasRoads 只看「有合法边」、绘制只看「节点在范围内」，远边
 * 假有路、长边穿越真有路却被绘制过滤，两头都对不上。
 */
export function edgeIntersectsRange(points, cx, cy, radius) {
  if (!Array.isArray(points) || points.length < 2) return false;
  if (!Number.isFinite(cx) || !Number.isFinite(cy) ||
      !Number.isFinite(radius) || radius <= 0) return false;
  for (let i = 1; i < points.length; i++) {
    if (pointSegmentDistance(cx, cy,
        points[i - 1][0], points[i - 1][1], points[i][0], points[i][1]) <= radius) {
      return true;
    }
  }
  return false;
}

export function worldToEgoCanvas(x, y, egoX, egoY, heading, scale, originX, originY) {
  const dx = x - egoX;
  const dy = y - egoY;
  const [c, s] = forwardENU(heading);
  const forward = dx * c + dy * s;
  const left = -dx * s + dy * c;
  return [originX - left * scale, originY - forward * scale];
}

export function drawRoadNetwork2D(ctx, roadNetwork, project, options = {}) {
  if (!roadNetwork || !Array.isArray(roadNetwork.edges)) return;
  const asphalt = options.asphalt || HUD.mapProjRoad;
  const edgeColor = options.edgeColor || HUD.mapProjEdge;
  const dividerColor = options.dividerColor || HUD.mapProjDivider;
  const centerColor = options.centerColor || HUD.mapProjCenter;
  const pxPerMeter = Number(options.pxPerMeter) || 1;
  const egoX = options.egoX;
  const egoY = options.egoY;
  const range = options.range;
  const hasFilter = Number.isFinite(egoX) && Number.isFinite(egoY) && Number.isFinite(range) && range > 0;
  const maxDist = range * 1.5;

  for (const edge of roadNetwork.edges) {
    const points = edgeNodesENU(edge);
    if (points.length < 2) continue;

    /* 段-范围相交（与 hasRoads 同口径）：长边穿越范围要画，
     * 远边整段在范围外不画。 */
    if (hasFilter && !edgeIntersectsRange(points, egoX, egoY, maxDist)) continue;

    const laneWidth = Number(edge.lane_width) || 3.5;
    const lanes = Math.max(1, Number(edge.lanes) || 2);
    const roadWidth = laneWidth * lanes;

    strokePolyline(ctx, points, project, edgeColor,
      (roadWidth + 0.4) * pxPerMeter, []);
    strokePolyline(ctx, points, project, asphalt, roadWidth * pxPerMeter, []);

    if (!edge.oneway && lanes >= 2) {
      strokePolyline(ctx, points, project, centerColor,
        Math.max(1, 0.15 * pxPerMeter), [3 * pxPerMeter, 2 * pxPerMeter]);
    }
    for (let lane = 1; lane < lanes; lane++) {
      if (!edge.oneway && lane === lanes / 2) continue;
      drawOffsetPolyline(ctx, points, project,
        (lane - lanes / 2) * laneWidth, dividerColor,
        Math.max(0.75, 0.1 * pxPerMeter), [3 * pxPerMeter, 4 * pxPerMeter]);
    }
  }
}

export function strokePolyline(ctx, points, project, color, width, dash = []) {
  if (!points || points.length < 2) return;
  ctx.save();
  ctx.strokeStyle = color;
  ctx.lineWidth = width;
  ctx.lineJoin = 'round';
  ctx.lineCap = 'round';
  ctx.setLineDash(dash);
  ctx.beginPath();
  for (let i = 0; i < points.length; i++) {
    const p = project(points[i][0], points[i][1]);
    if (i === 0) ctx.moveTo(p[0], p[1]);
    else ctx.lineTo(p[0], p[1]);
  }
  ctx.stroke();
  ctx.restore();
}

function drawOffsetPolyline(ctx, points, project, offset, color, width, dash) {
  const shifted = [];
  for (let i = 0; i < points.length; i++) {
    const prev = points[Math.max(0, i - 1)];
    const next = points[Math.min(points.length - 1, i + 1)];
    const dx = next[0] - prev[0];
    const dy = next[1] - prev[1];
    const length = Math.hypot(dx, dy) || 1;
    shifted.push([
      points[i][0] - dy / length * offset,
      points[i][1] + dx / length * offset,
    ]);
  }
  strokePolyline(ctx, shifted, project, color, width, dash);
}
