/**
 * LaneDiagView.js — 车道可观测性叠加层（纯诊断，不参与任何控制）
 *
 * 目的：把"车道几何到底以谁为准"摊在同一屏，让"是不是感知出问题"肉眼可判。
 * 四组数据严格区分来源、颜色/线型互不相同：
 *
 *   ① 规划参考线     store.planningDebug.ref_x/ref_y      青·实线
 *                    —— 规划正在跟踪的 Frenet 参考线，即目标车道中心
 *   ② 车道格网       roadNetwork.lane_data 的 lanes[].centerline（有则用）
 *                    否则按 planning_debug.lane_width × n_lanes 从道路中心线推算
 *                    灰·虚线 —— "系统认为的车道在哪"
 *   ③ 权威车道定位   store.laneMatch（esmini Frenet 解算的 x/y）  绿·法向刻度
 *   ④ 感知车道线     store.perceivedLanes.boundaries[].pts（沙箱合成，synthetic）
 *                    橙·虚线 —— "感知实际输出了什么"
 *
 * 判读：② 与 ① 重合而自车不在其上 ⇒ 规划横向没收敛；④ 为空 ⇒ 感知支路没数据；
 * ①② 本身错位 ⇒ 标线来源与规划参考不同源。结论由 HUD 输出（app.js），
 * 本层只负责把四组几何画出来。
 *
 * 契约：颜色只从 theme/tokens.js 出；坐标只走 math/Coord.js；不读 DOM/window。
 * 数据缺失时本层留空——"缺失"本身就是证据，由 HUD 显式呈现。
 */

import {
  worldToThree, tangentToNormal, offsetAlongNormal, forwardENU,
} from '../math/Coord.js';
import { LANE_DIAG } from '../theme/tokens.js';
import {
  presentationOf, finiteOr, finiteOrNull, desaturateRgb, hexToRgb01,
  boundedSample, boundedIndices,
} from './PerceptionState.js';

const LINE_LIFT = 0.19;   // 高于路面(0.10m)与全部标线(<=0.17m)，避免诊断线被道路遮挡
const MAX_LINES  = 16;    // 单类最多画多少条（防止异常数据把场景刷爆）
const MAX_POINTS_PER_LINE = 512; // 单线点数上限（超量等距抽样）
const DASH_SIZE  = 1.4;
const DASH_GAP   = 1.0;
const MAX_SCAN_KEYS = 32;        // lane_data 键扫描上限
const MAX_SCAN_LANES = 64;       // 单键 lanes 扫描上限
const MAX_SCAN_BOUNDARIES = 64;  // 感知边界扫描上限（画出仍 <= MAX_LINES）
const MAX_SCAN_REF_POINTS = 1024; // 规划参考线点扫描上限
const CHECKSUM_POINTS = 64;      // 签名校验和每条线采样点上限

export function createLaneDiagView(scene) {
  const group = new THREE.Group();
  group.name = 'laneDiag';
  scene.add(group);

  let visible = false;      // 默认关闭：诊断叠加层不参与常规观感，由 app.js 打开
  let signature = '';
  let _missingFrameTick = 0; // frame_id 缺失时逐帧变签名，强制重建
  const pool = [];
  group.visible = false;

  /** 释放位置 i 之后的线（几何 + 材质一起回收） */
  function _releaseFrom(i) {
    while (pool.length > i) {
      const line = pool.pop();
      group.remove(line);
      if (line.geometry) line.geometry.dispose();
      if (line.material) line.material.dispose();
    }
  }

  function _addLine(points3, color, dashed, opacity, pres) {
    if (!Array.isArray(points3) || points3.length < 2) return false;
    // 新鲜度一致降级：去饱和 + 降透明度（诊断线也是最后已知数据）。
    const [r, g, b] = desaturateRgb(hexToRgb01(color), pres.saturation);
    const tinted = (Math.round(r * 255) << 16)
      | (Math.round(g * 255) << 8) | Math.round(b * 255);
    color = tinted;
    opacity = opacity * pres.opacity;
    const arr = new Float32Array(points3.length * 3);
    for (let i = 0; i < points3.length; i++) {
      arr[i * 3]     = points3[i][0];
      arr[i * 3 + 1] = points3[i][1];
      arr[i * 3 + 2] = points3[i][2];
    }
    const geometry = new THREE.BufferGeometry();
    geometry.setAttribute('position', new THREE.BufferAttribute(arr, 3));
    const material = dashed
      ? new THREE.LineDashedMaterial({
          color, dashSize: DASH_SIZE, gapSize: DASH_GAP,
          transparent: true, opacity, depthWrite: false,
        })
      : new THREE.LineBasicMaterial({ color, transparent: true, opacity, depthWrite: false });
    const line = new THREE.Line(geometry, material);
    if (dashed) line.computeLineDistances();
    line.renderOrder = 26;
    line.frustumCulled = false;
    group.add(line);
    pool.push(line);
    return true;
  }

  /** ENU 折线 [[x,y],...] → THREE 世界点 [[x, lift, z],...]（唯一坐标入口） */
  function _enuToThree(nodes) {
    const out = [];
    // 入口有界抽样；坐标只认 number 有限数，null/''/true/数字串
    // 一律丢弃，绝不强转落原点画出假车道线。
    for (const p of boundedSample(nodes, MAX_POINTS_PER_LINE)) {
      if (!Array.isArray(p) || p.length < 2) continue;
      const x = finiteOrNull(p[0]);
      const y = finiteOrNull(p[1]);
      if (x === null || y === null) continue;
      const t = worldToThree(x, y, 0);
      out.push([t[0], LINE_LIFT, t[2]]);
    }
    return out;
  }

  /** 折线内容校验和：有界采样量化混入，内容变签名必变。 */
  function _lineChecksum(nodes) {
    if (!Array.isArray(nodes)) return 'na';
    let h = nodes.length;
    for (const p of boundedSample(nodes, CHECKSUM_POINTS)) {
      const x = Array.isArray(p) ? finiteOrNull(p[0]) : null;
      const y = Array.isArray(p) ? finiteOrNull(p[1]) : null;
      h = (h * 31 + (x === null ? 7919 : Math.round(x * 10))) | 0;
      h = (h * 31 + (y === null ? 104729 : Math.round(y * 10))) | 0;
    }
    return h;
  }

  /** 把 THREE 折线沿法向平移 offset（m） */
  function _offsetPolyline(points3, offset) {
    if (points3.length < 2) return [];
    const out = [];
    for (let i = 0; i < points3.length; i++) {
      const a = points3[Math.max(0, i - 1)];
      const b = points3[Math.min(points3.length - 1, i + 1)];
      const normal = tangentToNormal(b[0] - a[0], b[2] - a[2]);
      const q = offsetAlongNormal(points3[i][0], points3[i][2], normal[0], normal[1], offset);
      out.push([q[0], LINE_LIFT, q[2]]);
    }
    return out;
  }

  /** ② 车道格网。返回画出的条数（0 = 无可用数据） */
  function _buildLattice(roadNetwork, planningDebug, pres) {
    let made = 0;
    const laneData = roadNetwork && roadNetwork.lane_data;
    if (laneData) {
      const keys = boundedSample(Object.keys(laneData), MAX_SCAN_KEYS);
      for (let ki = 0; ki < keys.length && made < MAX_LINES; ki++) {
        const lanes = boundedSample(laneData[keys[ki]], MAX_SCAN_LANES);
        for (let li = 0; li < lanes.length && made < MAX_LINES; li++) {
          const lane = lanes[li];
          if (_addLine(_enuToThree(lane && lane.centerline),
                       LANE_DIAG.lattice, true, 0.55, pres)) made++;
        }
      }
    }
    if (made > 0) return made;

    /* 启发式兜底（demo/直道场景无 lane_data）：道路中心线 ± lane_width 推算。
     * 只画一次中心线平移，不复制标线样式——它标的是"车道中心"，不是标线。 */
    const edges = (roadNetwork && Array.isArray(roadNetwork.edges)) ? roadNetwork.edges : [];
    const edge0 = edges[0];
    const center3 = _enuToThree(edge0 && edge0.nodes);
    if (center3.length < 2) return 0;
    const nLanesRaw = finiteOrNull(planningDebug && planningDebug.n_lanes)
      ?? finiteOrNull(edge0.lanes) ?? 2;
    const nLanes = Math.max(1, Math.min(MAX_LINES, Math.round(nLanesRaw)));
    const laneWRaw = finiteOrNull(planningDebug && planningDebug.lane_width)
      ?? finiteOrNull(edge0.lane_width) ?? 3.5;
    const laneW = Math.max(1, Math.min(8, laneWRaw));
    for (let i = 0; i < nLanes && made < MAX_LINES; i++) {
      const off = (i - (nLanes - 1) / 2) * laneW;
      if (_addLine(_offsetPolyline(center3, off), LANE_DIAG.lattice, true, 0.45, pres)) made++;
    }
    return made;
  }

  function _rebuild(store, pres) {
    _releaseFrom(0);
    const planningDebug = store.planningDebug || null;
    const laneMatch     = store.laneMatch || null;
    const perceived     = store.perceivedLanes || null;

    /* ① 规划参考线：ref_x/ref_y 是规划侧 Frenet 参考线的世界坐标序列 */
    if (planningDebug
        && Array.isArray(planningDebug.ref_x)
        && Array.isArray(planningDebug.ref_y)) {
      const n = Math.min(planningDebug.ref_x.length, planningDebug.ref_y.length);
      const nodes = boundedIndices(n, MAX_SCAN_REF_POINTS)
        .map((i) => [planningDebug.ref_x[i], planningDebug.ref_y[i]]);
      _addLine(_enuToThree(nodes), LANE_DIAG.plannerRef, false, 0.95, pres);
    }

    /* ② 车道格网 */
    _buildLattice(store.roadNetwork || null, planningDebug, pres);

    /* ③ 权威车道定位：在 esmini 解算出的自车位置画一段横跨本车道的法向刻度，
     * 刻度长度取一个车道宽 —— 一眼看出车压在车道内还是骑在线上。 */
    const lx = finiteOrNull(laneMatch && laneMatch.x);
    const ly = finiteOrNull(laneMatch && laneMatch.y);
    if (lx !== null && ly !== null) {
      const laneWRaw = finiteOrNull(planningDebug && planningDebug.lane_width) ?? 3.5;
      const half = Math.max(1, Math.min(8, laneWRaw)) / 2;
      // 刻度垂直于自车航向（旧实现恒沿南北向，东西向道路上读数全错）；
      // 无航向时画十字，不假装知道方向。
      const heading = finiteOrNull(store.ego && store.ego.heading);
      if (heading !== null) {
        const [fx, fy] = forwardENU(heading);
        _addLine(_enuToThree([
          [lx - fy * half, ly + fx * half],
          [lx + fy * half, ly - fx * half],
        ]), LANE_DIAG.laneMatch, false, 0.95, pres);
      } else {
        _addLine(_enuToThree([[lx, ly - half], [lx, ly + half]]),
                 LANE_DIAG.laneMatch, false, 0.95, pres);
        _addLine(_enuToThree([[lx - half, ly], [lx + half, ly]]),
                 LANE_DIAG.laneMatch, false, 0.95, pres);
      }
    }

    /* ④ 感知车道线：沙箱合成的边界折线（pts 已是世界 ENU） */
    const boundaries = boundedSample(
      perceived && perceived.boundaries, MAX_SCAN_BOUNDARIES);
    for (let i = 0; i < boundaries.length && i < MAX_LINES; i++) {
      const b = boundaries[i];
      if (!b || !Array.isArray(b.pts)) continue;
      _addLine(_enuToThree(b.pts), LANE_DIAG.detected, true, 0.85, pres);
    }
  }

  /** 数据签名：变了才重建（诊断数据 ~2Hz，签名天然限流，不必每帧重建几何）。
   * 签名必须覆盖全部几何输入：新鲜度、参考线内容、heading（刻度
   * 方向）、lane_width/n_lanes（刻度长/格网）、laneMatch、感知边界
   * 内容校验和、lane_data/道路中心线内容校验和。任一输入变了
   * 签名不变 = 诊断线停在旧几何误导判读，比多重建一次更伤。
   * perceivedLanes 存在但 frame_id 缺失时不信任缓存，逐帧强制重建。 */
  function _signature(store, pres) {
    const pd = store.planningDebug || {};
    const lm = store.laneMatch || {};
    const pl = store.perceivedLanes || null;
    const rn = store.roadNetwork || {};
    const rx = Array.isArray(pd.ref_x) ? pd.ref_x : [];
    const ry = Array.isArray(pd.ref_y) ? pd.ref_y : [];
    const refNodes = boundedIndices(
      Math.min(rx.length, ry.length), CHECKSUM_POINTS)
      .map((i) => [rx[i], ry[i]]);
    const bounds = boundedSample(pl && pl.boundaries, MAX_SCAN_BOUNDARIES);
    const boundSig = bounds.map(
      (b) => _lineChecksum(b && b.pts)).join(',');
    const laneData = rn.lane_data;
    let laneDataSig = 'na';
    if (laneData && typeof laneData === 'object') {
      const parts = [];
      for (const key of boundedSample(Object.keys(laneData), MAX_SCAN_KEYS)) {
        for (const lane of boundedSample(laneData[key], MAX_SCAN_LANES)) {
          parts.push(_lineChecksum(lane && lane.centerline));
        }
      }
      laneDataSig = parts.join(',');
    }
    const edges = Array.isArray(rn.edges) ? rn.edges : [];
    const edge0 = edges[0] || {};
    const heading = finiteOrNull(store.ego && store.ego.heading);
    const frameId = pl ? pl.frame_id : null;
    const frameMissing = !!pl
      && (frameId === null || frameId === undefined || frameId === '');
    return [
      pres.state,
      rx.length, ry.length, _lineChecksum(refNodes),
      finiteOr(pd.target_lane_offset, 'na'), finiteOr(pd.ego_d, 'na'),
      finiteOr(pd.lane_width, 'na'), finiteOr(pd.n_lanes, 'na'),
      heading === null ? 'na' : heading.toFixed(3),
      lm.lane_id, finiteOr(lm.offset, 'na'),
      finiteOr(lm.x, 'na'), finiteOr(lm.y, 'na'),
      frameMissing ? `noframe:${++_missingFrameTick}` : frameId,
      bounds.length, boundSig,
      laneDataSig,
      _lineChecksum(edge0.nodes),
      finiteOr(edge0.lanes, 'na'), finiteOr(edge0.lane_width, 'na'),
      store.roadHash,
    ].join('|');
  }

  function update(store) {
    if (!visible) return;
    if (!store) {
      // 空 store 清残留诊断线，不留上一帧几何假活。
      _releaseFrom(0);
      signature = '';
      return;
    }
    const pres = presentationOf(store);
    const sig = _signature(store, pres);
    if (sig === signature) return;
    signature = sig;
    _rebuild(store, pres);
  }

  function setVisible(on) {
    visible = !!on;
    group.visible = visible;
    if (visible) signature = '';   // 重新打开时强制重建一次，避免显示过期几何
  }

  function isVisible() { return visible; }

  function clear() {
    _releaseFrom(0);
    signature = '';
  }

  function dispose() {
    clear();
    if (group.parent) group.parent.remove(group);
  }

  return { update, clear, dispose, setVisible, isVisible };
}
