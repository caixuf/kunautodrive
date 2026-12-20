/**
 * TopologyModel.js — 路网拓扑模型（3D 层单一事实源，P0 2026-08-14）
 *
 * 背景：路口拓扑此前被 5 个 view 各自计算或干脆不算——
 *   RoadView detectJunctions（标线裁剪）、ConnectorView detectJunctions（渠化）、
 *   TreeView detectJunctions（树避让）、StreetlightView 不算（路灯立路口中间）、
 *   BarrierView 不算（护栏路口穿插成圈，用户 2026-08-14 报障）。
 * 同一拓扑事实出现第二份计算 = 违规（模块职责铁律）。本模块收敛：
 *
 *   getTopology(roadNetwork) → {
 *     centers, byId,              // detectJunctions 原始输出（路口中心 + edge 映射）
 *     armsOfJunction(ci),         // 路口 arm 列表（折线点缓存 + 半宽 + walk 锚点）
 *     junctionsOfEdge(edgeId),    // edge 两端所属路口 [{ci, end}]
 *     segmentsOutsideJunctions,   // spine 按路口多边形拆段（无 poly 回退圆）
 *     pointInJunction,            // 点是否落在本 edge 任一路口多边形内
 *     nearJunction,               // 点在任一路口多边形内（路灯/树槽位避让）
 *   }
 *
 * 缓存：按 roadNetworkHash 单条目记忆（SceneDirector 只在 hash 变化时重建 view），
 * 同一重建周期内 5 个 view 共享一次拓扑计算。
 *
 * 坐标：centers/byId 与 JunctionDetect 约定一致（THREE 坐标系）。
 */

import { detectJunctions } from '../view/JunctionDetect.js';
import { worldToThree, pointInPolygonXZ, tangentToNormal, offsetAlongNormal } from '../math/Coord.js';
import { roadNetworkHash } from '../store/SceneStore.js';
import { DEFAULT_LANES, strictLaneWidth } from '../core/Constants.js';
import { computeEdgeAxis } from './RoadAxis.js';

/* 严格数字（V-C7 全面同一口径）：null/true 不落原点/1m。 */
function _strictNum(v) {
  if (typeof v === 'number') return Number.isFinite(v) ? v : NaN;
  if (typeof v === 'string' && v.trim() !== '') {
    const n = Number(v);
    return Number.isFinite(n) ? n : NaN;
  }
  return NaN;
}
function _strictXZ(n) {
  const x = Array.isArray(n) ? _strictNum(n[0]) : _strictNum(n && n.x);
  const y = Array.isArray(n) ? _strictNum(n[1]) : _strictNum(n && n.y);
  const z = Array.isArray(n) ? _strictNum(n[2]) : _strictNum(n && n.z);
  if (!Number.isFinite(x) || !Number.isFinite(y)) return null;
  const [tx, , tz] = worldToThree(x, y, Number.isFinite(z) ? z : 0);
  return { x: tx, z: tz };
}

/** 沿 edge 折线从路口端向外走，停在「到路口中心径向距离 ≥ exitRadius」的
 *  第一处，返回 {x, z, ux, uz}（THREE 坐标，(ux,uz)=远离路口的局部切线）。
 *  曲路修正（2026-08-14）：旧实现用「路口端最后一小段」直射线外推位置+朝向，
 *  弯道/隧道引道（如延安东路隧道，160 节点急弯）端段方向与路口外真实路向
 *  差达 72°，斑马线斜切路面。径向出圈语义（而非固定弧长）同时覆盖聚类
 *  中心偏移导致的端点不在圆上的情形（否则锚点可能落在路口圆内部）。 */
export function walkFromJunction(pts, fromEnd, cx, cz, exitRadius, insideFn) {
  /* 空/坏折线显式回退路口中心锚点（旧实现 pts[0].x 直接抛错，
   * 一个坏 edge 炸掉整个拓扑构建）。 */
  if (!Array.isArray(pts) || pts.length === 0 ||
      !Number.isFinite(cx) || !Number.isFinite(cz)) {
    return { x: Number.isFinite(cx) ? cx : 0, z: Number.isFinite(cz) ? cz : 0, ux: 1, uz: 0 };
  }
  if (pts.length === 1) return { x: pts[0].x, z: pts[0].z, ux: 1, uz: 0 };
  const n = pts.length;
  const step = fromEnd ? -1 : 1;
  let i = fromEnd ? n - 1 : 0;
  let px = pts[i].x, pz = pts[i].z;
  const outside = (x, z) => {
    if (typeof insideFn === 'function') return !insideFn(x, z);
    return Math.hypot(x - cx, z - cz) >= exitRadius;
  };
  while (true) {
    const j = i + step;
    if (j < 0 || j >= n) break;
    const dx = pts[j].x - px, dz = pts[j].z - pz;
    const l = Math.hypot(dx, dz);
    if (l < 1e-9) { i = j; continue; }
    const ux = dx / l, uz = dz / l;
    if (outside(px, pz)) return { x: px, z: pz, ux, uz };   // 已在域外：端点即锚点
    if (outside(pts[j].x, pts[j].z)) {
      // 本段内有一次出域（起点在内、终点在外，单极小值二次型 → 二分安全）
      let lo = 0, hi = 1;
      for (let k = 0; k < 24; k++) {
        const mid = (lo + hi) / 2;
        if (outside(px + dx * mid, pz + dz * mid)) hi = mid; else lo = mid;
      }
      return { x: px + dx * hi, z: pz + dz * hi, ux, uz };
    }
    px = pts[j].x; pz = pts[j].z; i = j;
  }
  // 整条路都在圆内（短 stub 全在路口里）：停在远端点，方向用末段
  const a = fromEnd ? pts[1] : pts[n - 2], b = fromEnd ? pts[0] : pts[n - 1];
  const dx = b.x - a.x, dz = b.z - a.z;
  const l = Math.hypot(dx, dz) || 1;
  return { x: px, z: pz, ux: dx / l, uz: dz / l };
}

/** 路口裁剪半径：不超过检测圆，但按车道组半宽收口。
 *  OSM fork 常把 radius 抬到 20m（connector 半长），圆会吃掉整段引道标线；
 *  而双幅分离主干道聚合路口（arms≥5）各分幅端点距质心可达 10~22m，需保证 exitRadius 越过子端点外缘。 */
export function clipRadiusFor(center, arms) {
  const r = _strictNum(center && center.radius);
  let maxHw = 0;
  let maxEndDist = 0;
  if (center && center.mergedFork && Array.isArray(arms)) {
    for (const a of arms) {
      if (!a || !a.pts || a.pts.length < 2) continue;
      const ep = a.pts[a.fromEnd ? a.pts.length - 1 : 0];
      const d = Math.hypot(ep.x - center.x, ep.z - center.z);
      if (d <= 28 && d > maxEndDist) maxEndDist = d;
    }
  }
  for (const a of arms || []) {
    const hw = _strictNum(a && a.hw);
    if (hw > maxHw) maxHw = hw;
  }
  const baseFitted = Math.max(6, 2.2 * (maxHw || 3.5));
  const fitted = maxEndDist > 3 ? Math.max(baseFitted, maxEndDist + 2.5) : baseFitted;
  if (!Number.isFinite(r) || r <= 0) return fitted;
  return maxEndDist > 3 ? Math.max(Math.min(r, fitted), maxEndDist + 2.0) : Math.min(r, fitted);
}

/** 二维凸包（Andrew Monotone Chain，按角度递增序 = THREE 顺时针，与 buildJunctionPolygon 一致）。
 *  多臂分裂主干道交叉口（≥5 臂，如双向分离双幅路 8 臂汇聚）直接极角排序会在两幅路之间向内凹陷成锯齿，
 *  取凸包可无缝覆盖中央分隔带开口，彻底消除锯齿与自相交。 */
function convexHullXZ(points) {
  if (points.length <= 3) return points;
  const sorted = [...points].sort((a, b) => (a.x - b.x) || (a.z - b.z));
  const cross = (o, a, b) => (a.x - o.x) * (b.z - o.z) - (a.z - o.z) * (b.x - o.x);
  const lower = [];
  for (const p of sorted) {
    while (lower.length >= 2 && cross(lower[lower.length - 2], lower[lower.length - 1], p) <= 1e-6) {
      lower.pop();
    }
    lower.push(p);
  }
  const upper = [];
  for (let i = sorted.length - 1; i >= 0; i--) {
    const p = sorted[i];
    while (upper.length >= 2 && cross(upper[upper.length - 2], upper[upper.length - 1], p) <= 1e-6) {
      upper.pop();
    }
    upper.push(p);
  }
  lower.pop();
  upper.pop();
  return lower.concat(upper);
}

/** 由各臂出圈点左右缘（及可选内部转向道连接器包络点）构成的凸包多边形（THREE x,z）。无足够臂则 []。 */
export function buildJunctionPolygon(center, arms, extraHullPts = null) {
  if (!center || !arms || arms.length < 2) return [];
  const exitR = clipRadiusFor(center, arms);
  const pts = [];
  for (const a of arms) {
    if (!a.pts || a.pts.length < 2) continue;
    const w = walkFromJunction(a.pts, a.fromEnd, center.x, center.z, exitR);
    const pxn = -w.uz, pzn = w.ux;
    const hw = a.hw || 3.5;
    const bx = w.x + pxn * hw, bz = w.z + pzn * hw;
    const tx = w.x - pxn * hw, tz = w.z - pzn * hw;
    pts.push({ x: bx, z: bz, ang: Math.atan2(bz - center.z, bx - center.x) }); // exempt: 排序用，非 heading
    pts.push({ x: tx, z: tz, ang: Math.atan2(tz - center.z, tx - center.x) }); // exempt: 排序用，非 heading
  }
  const hasExtra = Array.isArray(extraHullPts) && extraHullPts.length > 0;
  if (hasExtra) {
    for (const ep of extraHullPts) {
      pts.push({ x: ep.x, z: ep.z, ang: 0 });
    }
  }
  if (pts.length < 3) return [];
  if (arms.length >= 5 || hasExtra) {
    const hull = convexHullXZ(pts);
    if (hull.length >= 3) return hull.map((p) => ({ x: p.x, z: p.z }));
  }
  pts.sort((a, b) => a.ang - b.ang);
  return pts.map((p) => ({ x: p.x, z: p.z }));
}

function _build(rn) {
  const { centers, byId } = detectJunctions(rn);
  const edges = Array.isArray(rn.edges) ? rn.edges : [];
  /* 重复 edge id：保留首个并显式告警（旧 Map 构造静默后覆盖前，
   * arms/axis 查到的 edge 与 detectJunctions 看到的不是同一条）。 */
  const edgeMap = new Map();
  for (const e of edges) {
    if (!e || typeof e !== 'object') continue;
    const k = String(e.id);
    if (edgeMap.has(k)) {
      console.warn('[TopologyModel] duplicate edge id ' + k + '，保留首个');
      continue;
    }
    edgeMap.set(k, e);
  }
  const laneData = rn.lane_data || null;

  // edge 真实路轴缓存（有 lane_data 时走 RoadAxis 单一事实源，消除 OSM 左缘参考线 3~5m 侧偏，并供 RoadView 直接复用免二次计算）
  const _rawAxisCache = new Map();
  function edgeAxis(edgeId) {
    const id = String(edgeId);
    if (_rawAxisCache.has(id)) return _rawAxisCache.get(id);
    const edge = edgeMap.get(id);
    const axis = edge ? computeEdgeAxis(edge, laneData) : null;
    _rawAxisCache.set(id, axis);
    return axis;
  }

  const _axisCache = new Map();
  function edgeAxisInfo(edgeId) {
    const id = String(edgeId);
    if (_axisCache.has(id)) return _axisCache.get(id);
    const edge = edgeMap.get(id);
    let info = null;
    if (edge && laneData) {
      const key = edge.name != null ? String(edge.name) : id;
      const lanes = laneData[key] || laneData[id];
      if (Array.isArray(lanes) && lanes.length > 0) {
        const axis = edgeAxis(id);
        if (axis && axis.ok && axis.fromLanes && axis.spine.length >= 2) {
          info = {
            pts: axis.spine.map((p) => ({ x: p.px, z: p.pz })),
            hw: axis.halfWidth,
          };
        }
      }
    }
    _axisCache.set(id, info);
    return info;
  }

  // edge 折线点（THREE XZ）每 edge 只转一次，arms/裁剪共用
  const _ptsCache = new Map();
  function edgePts(edgeId) {
    const id = String(edgeId);
    if (_ptsCache.has(id)) return _ptsCache.get(id);
    const axisInfo = edgeAxisInfo(id);
    if (axisInfo && axisInfo.pts) {
      _ptsCache.set(id, axisInfo.pts);
      return axisInfo.pts;
    }
    const edge = edgeMap.get(id);
    let pts = null;
    const rawNodes = edge && (edge.nodes || edge.centerline);
    if (edge && Array.isArray(rawNodes) && rawNodes.length >= 2) {
      pts = rawNodes.map(_strictXZ).filter(Boolean);
      if (pts.length < 2) pts = null; // 坏点不落原点拉尖刺
    }
    _ptsCache.set(id, pts);
    return pts;
  }

  // edge → 两端路口 [{ci, end:'start'|'end'}]
  const _junctionsOfEdgeCache = new Map();
  function junctionsOfEdge(edgeId) {
    const id = String(edgeId);
    if (_junctionsOfEdgeCache.has(id)) return _junctionsOfEdgeCache.get(id);
    const entry = byId.get(id);
    const out = [];
    if (entry) {
      if (entry.start != null) out.push({ ci: entry.start, end: 'start' });
      if (entry.end != null && entry.end !== entry.start) out.push({ ci: entry.end, end: 'end' });
    }
    _junctionsOfEdgeCache.set(id, out);
    return out;
  }

  /* 预建 junction → edge 引用。若 armsOfJunction 每次都扫描整个 byId，
   * 大地图会退化成 O(junctions × edges)。 */
  const _edgeRefsByJunction = new Map();
  for (const [edgeId, entry] of byId) {
    for (const ci of [entry.start, entry.end]) {
      if (ci == null) continue;
      let refs = _edgeRefsByJunction.get(ci);
      if (!refs) { refs = []; _edgeRefsByJunction.set(ci, refs); }
      if (!refs.some((ref) => ref.edgeId === edgeId)) refs.push({ edgeId, entry });
    }
  }

  // 路口 arm 列表（每路口只算一次）：{edgeId, fromEnd, pts, hw, roadW, edge}
  const _armsCache = new Map();
  function armsOfJunction(ci) {
    if (_armsCache.has(ci)) return _armsCache.get(ci);
    const arms = [];
    for (const { edgeId, entry } of (_edgeRefsByJunction.get(ci) || [])) {
      const edge = edgeMap.get(edgeId);
      const pts = edgePts(edgeId);
      if (!edge || !pts) continue;
      // 双幅分离主干道聚合路口（mergedFork）内部连接段（首尾两端均落在同一路口 ci 内且长度 < 60m）不是外部进出臂，
      // 跳过以免在中央分隔带开口内部误画斑马线与停止线（单节点弯道环或长闭合环道仍正常保留）。
      const cObj = centers[ci];
      if (cObj && cObj.mergedFork && entry.start === ci && entry.end === ci) {
        const lenRaw = _strictNum(edge.length_m !== undefined ? edge.length_m : edge.length);
        let approxLen = (Number.isFinite(lenRaw) && lenRaw > 0) ? lenRaw : 0;
        if (approxLen <= 0) {
          for (let k = 1; k < pts.length; k++) {
            approxLen += Math.hypot(pts[k].x - pts[k - 1].x, pts[k].z - pts[k - 1].z);
          }
        }
        if (approxLen < 60) continue;
      }
      const fromEnd = entry.end === ci;
      const axisInfo = edgeAxisInfo(edgeId);
      const laneW = strictLaneWidth(edge); // R19 严格口径同几何层（city 归一）
      const lanesRaw = _strictNum(edge.lanes);
      const lanesN = Math.max(1, Math.min(12,
        (Number.isFinite(lanesRaw) && lanesRaw > 0) ? Math.floor(lanesRaw) : DEFAULT_LANES));
      const hw = (axisInfo && axisInfo.hw > 0) ? axisInfo.hw : (lanesN * laneW) / 2;
      const roadW = (axisInfo && axisInfo.hw > 0) ? axisInfo.hw * 2 : (lanesN * laneW + 0.6);
      arms.push({ edgeId, fromEnd, pts, hw, roadW, edge });
    }
    _armsCache.set(ci, arms);
    return arms;
  }

  const junctionData = rn.map_junctions || rn.junctions || [];
  const forkByPrefix = new Map();
  if (laneData && Array.isArray(junctionData)) {
    for (const f of junctionData) {
      if (!f || f.type !== 'fork' || !f.incoming_road) continue;
      const inc = String(f.incoming_road);
      const alt = inc.startsWith('road_r') ? inc.replace('road_r', 'road_') : inc;
      for (const k of [inc, alt]) {
        let bucket = forkByPrefix.get(k);
        if (!bucket) { bucket = []; forkByPrefix.set(k, bucket); }
        if (!bucket.includes(f)) bucket.push(f);
      }
    }
  }
  const collectPrefixKeys = (str) => {
    if (!str) return [];
    const parts = String(str).split('_');
    const out = [];
    let cur = '';
    for (let i = 0; i < parts.length; i++) {
      cur = cur ? `${cur}_${parts[i]}` : parts[i];
      out.push(cur);
    }
    return out;
  };

  for (let ci = 0; ci < centers.length; ci++) {
    const c = centers[ci];
    const arms = armsOfJunction(ci);
    c.clipRadius = clipRadiusFor(c, arms);
    let extraHullPts = null;
    if (laneData && arms.length >= 3 && forkByPrefix.size > 0) {
      const maxHullR = Math.max(c.clipRadius + 8, (Number(c.radius) || 8) + 4);
      const seenForks = new Set();
      const seenConns = new Set();
      for (const a of arms) {
        const eName = a.edge && a.edge.name != null ? String(a.edge.name) : '';
        const keys = [...collectPrefixKeys(a.edgeId), ...collectPrefixKeys(eName)];
        for (const k of keys) {
          const forks = forkByPrefix.get(k);
          if (!forks) continue;
          for (const f of forks) {
            if (seenForks.has(f)) continue;
            seenForks.add(f);
            for (const conn of (f.connecting_roads || [])) {
              const cid = conn && conn.id != null ? String(conn.id) : '';
              if (!cid || seenConns.has(cid)) continue;
              const connLanes = laneData[cid];
              if (!Array.isArray(connLanes) || !connLanes.length) continue;
              seenConns.add(cid);
              for (const clane of connLanes) {
                const cl = clane && clane.centerline;
                if (!Array.isArray(cl) || cl.length < 2) continue;
                const sPt = _strictXZ(cl[0]);
                const ePt = _strictXZ(cl[cl.length - 1]);
                if (!sPt || !ePt) continue;
                const sx = sPt.x, sz = sPt.z, ex = ePt.x, ez = ePt.z;
                if (Math.hypot(sx - c.x, sz - c.z) > maxHullR || Math.hypot(ex - c.x, ez - c.z) > maxHullR) {
                  continue;
                }
                const cwRaw = _strictNum(clane.width);
                const pad = ((Number.isFinite(cwRaw) && cwRaw > 0 && cwRaw <= 10) ? cwRaw : 3.5) * 0.5 + 0.8;
                const tPts = cl.map(_strictXZ).filter(Boolean);
                if (tPts.length < 2) continue;
                for (let m = 0; m < tPts.length; m++) {
                  const cur = tPts[m];
                  if (Math.hypot(cur.x - c.x, cur.z - c.z) > maxHullR) continue;
                  const pPrev = tPts[Math.max(0, m - 1)];
                  const pNext = tPts[Math.min(tPts.length - 1, m + 1)];
                  const [nx, nz] = tangentToNormal(pNext.x - pPrev.x, pNext.z - pPrev.z);
                  const [lx, , lz] = offsetAlongNormal(cur.x, cur.z, nx, nz, -pad);
                  const [rx, , rz] = offsetAlongNormal(cur.x, cur.z, nx, nz, pad);
                  if (!extraHullPts) extraHullPts = [];
                  extraHullPts.push({ x: lx, z: lz }, { x: rx, z: rz });
                }
              }
            }
          }
        }
      }
    }
    c.poly = buildJunctionPolygon(c, arms, extraHullPts);
  }

  // 本 edge 路口列表（带 poly / clipRadius）
  function junctionCirclesOfEdge(edgeId) {
    return junctionsOfEdge(edgeId).map((j) => centers[j.ci]).filter(Boolean);
  }

  function centerContains(j, x, z, margin = 0) {
    if (j.poly && j.poly.length >= 3) {
      if (pointInPolygonXZ(x, z, j.poly)) return true;
      if (margin > 0 && Math.hypot(x - j.x, z - j.z) <= (j.clipRadius || 0) + margin) {
        return true;
      }
      return false;
    }
    const r = j.clipRadius || j.radius || 0;
    return Math.hypot(x - j.x, z - j.z) <= r + margin;
  }

  /** spine 按「本 edge 路口多边形外」拆成若干连续段（路口内不画
   *  标线/侧向元素），并在进出路口边界处二分插值交点，消除采样步长导致的数米断缝
   *  及短连接段仅 1 个外点被整段丢弃的问题。无路口 → [spine]。 */
  function segmentsOutsideJunctions(edgeId, spine, pad = 0) {
    const js = junctionCirclesOfEdge(edgeId);
    if (!js.length || !spine || spine.length < 2) return [spine];
    const isOut = (x, z) => js.every((j) => !centerContains(j, x, z, pad));
    const interpBorder = (inPt, outPt) => {
      let lo = 0, hi = 1;
      for (let iter = 0; iter < 10; iter++) {
        const mid = (lo + hi) * 0.5;
        const mx = inPt.px + (outPt.px - inPt.px) * mid;
        const mz = inPt.pz + (outPt.pz - inPt.pz) * mid;
        if (isOut(mx, mz)) hi = mid; else lo = mid;
      }
      const nxRaw = inPt.nx + (outPt.nx - inPt.nx) * hi;
      const nzRaw = inPt.nz + (outPt.nz - inPt.nz) * hi;
      const nl = Math.hypot(nxRaw, nzRaw) || 1;
      const border = {
        px: inPt.px + (outPt.px - inPt.px) * hi,
        py: (inPt.py || 0) + ((outPt.py || 0) - (inPt.py || 0)) * hi,
        pz: inPt.pz + (outPt.pz - inPt.pz) * hi,
        nx: nxRaw / nl,
        nz: nzRaw / nl,
      };
      if (inPt.hw !== undefined || outPt.hw !== undefined) {
        const hwA = inPt.hw !== undefined ? inPt.hw : 0;
        const hwB = outPt.hw !== undefined ? outPt.hw : 0;
        border.hw = hwA + (hwB - hwA) * hi;
      }
      return border;
    };

    const segs = [];
    let cur = [];
    let prev = null;
    let prevOut = false;
    for (const c of spine) {
      const out = isOut(c.px, c.pz);
      if (out) {
        if (prev && !prevOut) {
          cur.push(interpBorder(prev, c));
        }
        cur.push(c);
      } else {
        if (prev && prevOut) {
          const border = interpBorder(c, prev);
          const last = cur[cur.length - 1];
          if (!last || Math.hypot(border.px - last.px, border.pz - last.pz) > 0.05) {
            cur.push(border);
          }
        }
        if (cur.length >= 2) segs.push(cur);
        cur = [];
      }
      prev = c;
      prevOut = out;
    }
    if (cur.length >= 2) segs.push(cur);
    return segs;
  }

  /** 点是否落在本 edge 的任一路口多边形内（护栏/家具裁剪用） */
  function pointInJunction(edgeId, x, z, margin = 0) {
    for (const j of junctionCirclesOfEdge(edgeId)) {
      if (centerContains(j, x, z, margin)) return true;
    }
    return false;
  }

  /* nearJunction 是树/路灯槽位的热路径。中心网格把每次查询从全量 centers
   * 降为附近少数候选，尤其重要于 OSM 大地图。 */
  const CENTER_CELL = 64;
  const centerGrid = new Map();
  let maxCenterRadius = 0;
  for (let i = 0; i < centers.length; i++) {
    const c = centers[i];
    /* 预筛半径取 max(radius, clipRadius)：mergedFork 的 clipRadius 可
     * 大于检测 radius，旧预筛按 radius 提前跳过，clip 环带内的点
     * nearJunction 误报 false → 树/路灯种进路口。 */
    c._nearRadius = Math.max(c.radius || 0, c.clipRadius || 0);
    maxCenterRadius = Math.max(maxCenterRadius, c._nearRadius);
    const key = `${Math.floor(c.x / CENTER_CELL)},${Math.floor(c.z / CENTER_CELL)}`;
    let bucket = centerGrid.get(key);
    if (!bucket) { bucket = []; centerGrid.set(key, bucket); }
    bucket.push(i);
  }

  /** 点距**任何**路口中心 < 半径+margin（路灯/树槽位避让，不带 edge 语境） */
  function nearJunction(x, z, margin = 0) {
    const range = Math.ceil((maxCenterRadius + margin) / CENTER_CELL) + 1;
    const cx = Math.floor(x / CENTER_CELL);
    const cz = Math.floor(z / CENTER_CELL);
    for (let dx = -range; dx <= range; dx++) {
      for (let dz = -range; dz <= range; dz++) {
        const bucket = centerGrid.get(`${cx + dx},${cz + dz}`);
        if (!bucket) continue;
        for (const i of bucket) {
          const c = centers[i];
          if (Math.hypot(x - c.x, z - c.z) > (c._nearRadius || 0) + margin) continue;
          if (centerContains(c, x, z, margin)) return true;
        }
      }
    }
    return false;
  }

  /** 检测点是否落在除 excludeCi 外的任一同高程层路口多边形内（防止紧密相邻路口斑马线互踩） */
  function nearOtherJunction(excludeCi, level, x, z, margin = 0) {
    const range = Math.ceil((maxCenterRadius + margin) / CENTER_CELL) + 1;
    const cx = Math.floor(x / CENTER_CELL);
    const cz = Math.floor(z / CENTER_CELL);
    for (let dx = -range; dx <= range; dx++) {
      for (let dz = -range; dz <= range; dz++) {
        const bucket = centerGrid.get(`${cx + dx},${cz + dz}`);
        if (!bucket) continue;
        for (const i of bucket) {
          if (i === excludeCi) continue;
          const c = centers[i];
          if (level != null && c.level != null && c.level !== level) continue;
          if (Math.hypot(x - c.x, z - c.z) > (c._nearRadius || 0) + margin) continue;
          if (centerContains(c, x, z, margin)) return true;
        }
      }
    }
    return false;
  }

  return {
    centers, byId,
    armsOfJunction, junctionsOfEdge,
    segmentsOutsideJunctions, pointInJunction, nearJunction, nearOtherJunction,
    edgePts, edgeAxis,
  };
}

/* 两条目 LRU：主场景与地图预览/展厅交替取拓扑时，旧单条目缓存每次
 * 全量重建（detectJunctions+全部路口多边形）。键=roadNetworkHash，
 * 失效口径随 SceneStore 校验戳（注入/合并后 hash 变 → 自动重建）。 */
const _topoCache = new Map(); // hash -> topo（插入序即 LRU 序）
const _TOPO_CACHE_MAX = 2;

/** 取 roadNetwork 的拓扑模型（按 roadNetworkHash 两条目 LRU 缓存）。 */
export function getTopology(roadNetwork) {
  if (!roadNetwork || !Array.isArray(roadNetwork.edges) || !roadNetwork.edges.length) return null;
  const h = roadNetworkHash(roadNetwork);
  const hit = _topoCache.get(h);
  if (hit) {
    _topoCache.delete(h);
    _topoCache.set(h, hit);
    return hit;
  }
  const topo = _build(roadNetwork);
  _topoCache.set(h, topo);
  while (_topoCache.size > _TOPO_CACHE_MAX) {
    _topoCache.delete(_topoCache.keys().next().value);
  }
  return topo;
}

/** 测试用：强制失效缓存 */
export function _invalidateTopologyCache() {
  _topoCache.clear();
}
