/**
 * StreetlightView.js — 路灯（普通道路场景）
 *
 * Step 4 重构：新增模块。Phase 3 View 清单 9 个中补的第 8 个。
 *
 * 仿真侧 scene_pub.cpp 只发道路几何（edges/nodes），不发路灯数据 —— 必须
 * 3D 层从 roadNetwork.edges 自动布局。
 *
 * 设计（2026-12-19 V-C5）：
 *   - 6 个 InstancedMesh：杆/法兰底座/悬臂/深色灯头/发光透镜/收敛辉光
 *   - 锥形镀锌杆 + 灯头朝下透镜，白天不再是奶油色光球
 *   - LAMP_SPACING = 40m，道路两侧交替放置
 *   - offset = halfWidth + 1.5m（路灯在路肩外）
 *   - 高架/匝道灯杆：墙顶立杆双侧 35m 间距补布（2026-12-21 核实：
 *     ViaductView 只服务合成直高架场景，park 场景权威 poles 仅 4 根在
 *     高架上、主线无灯——旧注释与实际不符，现由本模块统一补布）
 *
 * 坐标约定：
 *   edge.nodes 经 sampleEdgeNodes 采样后输出 [x, y_up, z_north, ...]
 *   （ENU→THREE 交换由 sampleEdgeNodes 内部完成，详见 Curve.js）
 *   所以这里直接用 p.x / p.z，不要再调 worldToThree。
 */

import { getStdMaterial, createEmissiveMaterial, disposeOwned } from '../core/AssetFactory.js';
import { EDGE_TYPE, isGarageOrRampEdge } from '../core/Constants.js';
import { directionToRotationY, worldToThree } from '../math/Coord.js';
import { computeEdgeAxis } from '../model/RoadAxis.js';
import { getTopology } from '../model/TopologyModel.js';

const LAMP_SPACING = 40;   // 路灯间距（米）
const LAMP_OFFSET  = 1.5;  // 路灯距路缘外距离（米）
const POLE_H       = 7.0;  // 杆高
const ARM_LEN      = 2.0;  // 悬臂长度
const HEAD_LEN     = 0.78; // 灯头长（沿悬臂方向）
const HEAD_W       = 0.30; // 灯头宽

const COLOR_POLE  = 0x4a5158;  // 镀锌钢
const COLOR_HEAD  = 0x2c3238;  // 灯头深灰铝壳
const COLOR_LENS  = 0xffd9a0;  // 暖白透镜

export function createStreetlightView(scene) {
  let group = new THREE.Group();
  scene.add(group);

  function clear() {
    disposeOwned(group);
    while (group.children.length) group.remove(group.children[0]);
  }

  function build(roadNetwork, worldLayout = null) {
    clear();
    const hasAuthPoles = !!(worldLayout && Array.isArray(worldLayout.poles));
    if (!hasAuthPoles && (!roadNetwork || !roadNetwork.edges || roadNetwork.edges.length === 0)) return;

    const slots = [];  // [{x, z, nx, nz, side: +1|-1, py}]
    if (hasAuthPoles) {
      for (const p of worldLayout.poles) {
        const [tx, ty, tz] = worldToThree(p.x || 0, p.y || 0, p.z || 0);
        const [nxT, , nzT] = worldToThree(p.nx || 0, p.ny || 0, 0);
        // p.nx, p.ny 为 ENU 向外单位法线 → worldToThree 转成 THREE 向外向量，悬臂 dir = -nx*1 指向路中心
        slots.push({
          x: tx,
          z: tz,
          nx: nxT,
          nz: nzT,
          side: 1,
          py: ty,
        });
      }
    } else {
    /* P0 路口避让（TopologyModel 单一事实源）：路灯立在路口内/边缘会挡道且
     * 视觉上与路口渠化冲突。距路口中心 < radius + 2m 的槽位丢弃（与 TreeView 同 margin）。 */
    const topo = getTopology(roadNetwork);

    // ── 第一遍：收集所有有效路轴（含地下/敞口坡道净空带）供碰撞检测 ──
    const allAxes = [];
    const rampClearanceZones = [];
    for (const edge of roadNetwork.edges) {
      const axis = computeEdgeAxis(edge, roadNetwork.lane_data);
      if (!axis.ok || axis.spine.length < 2) continue;
      if (isGarageOrRampEdge(edge)) {
        rampClearanceZones.push({
          spine: axis.spine,
          hw: axis.halfWidth + 2.2,
        });
        continue;
      }
      if (edge.type === EDGE_TYPE.VIADUCT_HIGHWAY || edge.name === EDGE_TYPE.VIADUCT_HIGHWAY) continue;
      for (let i = 0; i < axis.spine.length; i++) axis.spine[i].cum = axis.cum[i];
      let minX = Infinity, maxX = -Infinity, minZ = Infinity, maxZ = -Infinity;
      for (const p of axis.spine) {
        if (p.px < minX) minX = p.px;
        if (p.px > maxX) maxX = p.px;
        if (p.pz < minZ) minZ = p.pz;
        if (p.pz > maxZ) maxZ = p.pz;
      }
      allAxes.push({
        edge,
        axis,
        halfW: axis.halfWidth,
        isOneWay: edge.oneway === true,
        minX, maxX, minZ, maxZ,
      });
    }

    /** 空间几何碰撞检测：判断点 (x, z, py) 是否落在任何同层路段或地库敞口坡道净空上方 */
    function isInsideAnyRoad(x, z, py) {
      if (py <= 1.0) {
        for (const rz of rampClearanceZones) {
          const sp = rz.spine;
          for (let k = 0; k < sp.length - 1; k++) {
            const p1 = sp[k], p2 = sp[k + 1];
            const segPy = ((p1.py || 0) + (p2.py || 0)) * 0.5;
            if (segPy > 0.5) continue;
            const dx = p2.px - p1.px, dz = p2.pz - p1.pz;
            const len2 = dx * dx + dz * dz;
            if (len2 < 1e-4) continue;
            const t = Math.max(0, Math.min(1, ((x - p1.px) * dx + (z - p1.pz) * dz) / len2));
            const projX = p1.px + dx * t, projZ = p1.pz + dz * t;
            if ((x - projX) * (x - projX) + (z - projZ) * (z - projZ) < rz.hw * rz.hw) return true;
          }
        }
      }
      for (const item of allAxes) {
        const hw = item.halfW + 0.15; // 道路边缘 0.15m 安全红线
        // AABB 粗筛：1 个指令跳过 99.9% 远端不相交道路，瞬时完成万级大图碰撞计算
        if (x < item.minX - hw || x > item.maxX + hw || z < item.minZ - hw || z > item.maxZ + hw) {
          continue;
        }
        const spine = item.axis.spine;
        for (let k = 0; k < spine.length - 1; k++) {
          const p1 = spine[k], p2 = spine[k + 1];
          // 若纵向高程差异 >= 2.5m（立体交叉上跨/下穿），不在同一空间水平面
          const segPy = ((p1.py || 0) + (p2.py || 0)) * 0.5;
          if (Math.abs(py - segPy) >= 2.5) continue;

          const dx = p2.px - p1.px, dz = p2.pz - p1.pz;
          const len2 = dx * dx + dz * dz;
          if (len2 < 1e-4) continue;
          const t = Math.max(0, Math.min(1, ((x - p1.px) * dx + (z - p1.pz) * dz) / len2));
          const projX = p1.px + dx * t;
          const projZ = p1.pz + dz * t;
          const dist2 = (x - projX) * (x - projX) + (z - projZ) * (z - projZ);
          if (dist2 < hw * hw) return true; // 落在任何道路沥青路面内
        }
      }
      return false;
    }

    // ── 第二遍：收集所有合法路灯放置点 ──
    for (const item of allAxes) {
      const { edge, axis, halfW, isOneWay } = item;
      const spine = axis.spine;
      const totalLen = axis.cum[axis.cum.length - 1];

      // 短接驳段/路口弯道（< 28m）不布设路灯，避免堵在路口转角或三角分流岛
      if (totalLen < 28) continue;

      const count = Math.floor(totalLen / LAMP_SPACING);
      if (count === 0) continue;

      for (let i = 0; i < count; i++) {
        const targetArc = (i + 0.5) * LAMP_SPACING;
        let j = 1;
        while (j < spine.length && spine[j].cum < targetArc) j++;
        if (j >= spine.length) j = spine.length - 1;
        const prev = spine[j - 1] || spine[j];
        const curr = spine[j];
        const segLen = (curr.cum || 0) - (prev.cum || 0);
        const u = segLen > 1e-6 ? Math.max(0, Math.min(1, (targetArc - prev.cum) / segLen)) : 0;
        const spx = prev.px + (curr.px - prev.px) * u;
        const spy = (prev.py || 0) + ((curr.py || 0) - (prev.py || 0)) * u;
        const spz = prev.pz + (curr.pz - prev.pz) * u;
        const rawNx = prev.nx + (curr.nx - prev.nx) * u;
        const rawNz = prev.nz + (curr.nz - prev.nz) * u;
        const nLen = Math.hypot(rawNx, rawNz) || 1;
        const snx = rawNx / nLen;
        const snz = rawNz / nLen;

        // 单行道/分幅道路：始终布设在右侧路肩（side = -1），严禁插在左侧车道隔离带与对向车道之间
        // 双向道路：优先交替，但若左侧与其他车道重叠，自动回退到右侧
        let side = isOneWay ? -1 : (i % 2 === 0 ? 1 : -1);
        let x = spx + snx * (halfW + LAMP_OFFSET) * side;
        let z = spz + snz * (halfW + LAMP_OFFSET) * side;

        // 若选定的位置侵入了相邻其他道路或弯道内侧路面
        if (isInsideAnyRoad(x, z, spy)) {
          if (!isOneWay && side === 1) {
            // 尝试换到右侧
            side = -1;
            x = spx + snx * (halfW + LAMP_OFFSET) * side;
            z = spz + snz * (halfW + LAMP_OFFSET) * side;
            if (isInsideAnyRoad(x, z, spy)) continue; // 两侧均受阻则放弃
          } else {
            continue; // 单行道右侧仍受阻则丢弃
          }
        }

        // 路口红线避让（距路口边界 < 3.0m 丢弃）
        if (topo && topo.nearJunction(x, z, 3.0)) continue;

        slots.push({ x, z, nx: snx, nz: snz, side, py: spy });
      }
    }
    }

    /* 高架/匝道灯杆补布：防撞墙顶立杆（杆位横向 = 半宽+0.83 ≈ 墙顶中心，
     * 杆底高程 = 桥面+1.02 压入压顶），双侧交错 35m 间距（城市高架
     * 30-35m 常规），与已有槽位 16m 内去重（权威 poles 不重复立杆）。
     * 复用同一套 6 个 InstancedMesh，零新增 draw call。 */
    if (roadNetwork && Array.isArray(roadNetwork.edges)) {
      const ELEV_SPACING = 35;
      for (const edge of roadNetwork.edges) {
        const nodes = Array.isArray(edge.nodes) ? edge.nodes : [];
        if (nodes.length < 2 || isGarageOrRampEdge(edge)) continue;
        const maxZ = nodes.reduce(
          (m, n) => Math.max(m, Array.isArray(n) ? (n[2] || 0) : (n.z || 0)), 0);
        const isElevated = edge.type === EDGE_TYPE.VIADUCT_HIGHWAY
          || edge.type === EDGE_TYPE.RAMP_CURVE || edge.bridge === true || maxZ >= 1.5;
        if (!isElevated) continue;
        const axis = computeEdgeAxis(edge, roadNetwork.lane_data);
        if (!axis || !axis.ok || axis.spine.length < 2) continue;
        const spine = axis.spine;
        const cum = axis.cum;
        const totalLen = cum[cum.length - 1];
        if (totalLen < 50) continue;
        const off = axis.halfWidth + 0.83;
        for (const side of [-1, 1]) {
          const phase = side === 1 ? ELEV_SPACING * 0.5 : 0;
          for (let sArc = 14 + phase; sArc < totalLen - 10; sArc += ELEV_SPACING) {
            let j = 1;
            while (j < spine.length && cum[j] < sArc) j++;
            if (j >= spine.length) j = spine.length - 1;
            const prev = spine[j - 1] || spine[j];
            const curr = spine[j];
            const segLen = cum[j] - cum[j - 1];
            const u = segLen > 1e-6
              ? Math.max(0, Math.min(1, (sArc - cum[j - 1]) / segLen)) : 0;
            const cx = prev.px + (curr.px - prev.px) * u;
            const cy = (prev.py || 0) + ((curr.py || 0) - (prev.py || 0)) * u;
            const cz = prev.pz + (curr.pz - prev.pz) * u;
            if (cy < 1.2) continue;   // 接地段不立墙顶杆
            let snx = prev.nx + (curr.nx - prev.nx) * u;
            let snz = prev.nz + (curr.nz - prev.nz) * u;
            const nl = Math.hypot(snx, snz) || 1;
            snx /= nl; snz /= nl;
            const x = cx + snx * off * side;
            const z = cz + snz * off * side;
            const py = cy + 1.02;
            const dup = slots.some((q) => Math.abs(q.py - py) < 3
              && Math.hypot(q.x - x, q.z - z) < 16);
            if (dup) continue;
            slots.push({ x, z, nx: snx, nz: snz, side, py });
          }
        }
      }
    }

    if (slots.length === 0) return;

    // ── 第二遍：构建 6 个 InstancedMesh ──
    const N = slots.length;
    const poleGeo = new THREE.CylinderGeometry(0.055, 0.11, POLE_H, 10);
    const baseGeo = new THREE.CylinderGeometry(0.19, 0.24, 0.42, 10);
    const armGeo = new THREE.CylinderGeometry(0.035, 0.05, ARM_LEN, 8);
    armGeo.rotateZ(Math.PI / 2); // 圆柱轴向 → +X，配合 directionToRotationY
    armGeo.translate(ARM_LEN / 2, 0, 0);
    const headGeo = new THREE.BoxGeometry(HEAD_LEN, 0.09, HEAD_W);
    const lensGeo = new THREE.BoxGeometry(HEAD_LEN * 0.78, 0.025, HEAD_W * 0.72);
    const glowGeo = new THREE.SphereGeometry(0.30, 10, 8);

    const poleMat = getStdMaterial(COLOR_POLE, 0.42, 0.55);
    const headMat = getStdMaterial(COLOR_HEAD, 0.45, 0.5);
    const lensMat = createEmissiveMaterial(COLOR_LENS, 0.30); // 白天透镜不发光
    lensMat.userData = { ownedByStreetlight: true };
    const glowMat = new THREE.MeshBasicMaterial({
      color: COLOR_LENS, transparent: true, opacity: 0.04, // 白天辉光近关
      blending: THREE.AdditiveBlending, depthWrite: false,
    });
    glowMat.userData = { ownedByStreetlight: true };

    const poleMesh = new THREE.InstancedMesh(poleGeo, poleMat, N);
    poleMesh.name = 'streetlight_pole';
    const baseMesh = new THREE.InstancedMesh(baseGeo, poleMat, N);
    baseMesh.name = 'streetlight_base';
    const armMesh = new THREE.InstancedMesh(armGeo, poleMat, N);
    armMesh.name = 'streetlight_arm';
    const headMesh = new THREE.InstancedMesh(headGeo, headMat, N);
    headMesh.name = 'streetlight_head';
    const lensMesh = new THREE.InstancedMesh(lensGeo, lensMat, N);
    lensMesh.name = 'streetlight_lens';
    const glowMesh = new THREE.InstancedMesh(glowGeo, glowMat, N);
    glowMesh.name = 'streetlight_glow';

    const dummy = new THREE.Object3D();
    for (let i = 0; i < N; i++) {
      const s = slots[i];
      dummy.scale.set(1, 1, 1);
      dummy.position.set(s.x, s.py + POLE_H / 2, s.z); // Coord: sampled THREE coordinates
      dummy.rotation.set(0, 0, 0);
      dummy.updateMatrix();
      poleMesh.setMatrixAt(i, dummy.matrix);

      dummy.position.set(s.x, s.py + 0.21, s.z); // Coord: sampled THREE coordinates
      dummy.updateMatrix();
      baseMesh.setMatrixAt(i, dummy.matrix);

      // 悬臂朝道路中心微上扬（仰角 ~6°），灯头在臂端水平
      const dirX = -s.nx * s.side;
      const dirZ = -s.nz * s.side;
      const armRotY = directionToRotationY(dirX, dirZ);
      dummy.position.set(s.x, s.py + POLE_H - 0.12, s.z); // Coord: sampled THREE coordinates
      dummy.rotation.set(0, armRotY, 0.10, 'YXZ');
      dummy.updateMatrix();
      armMesh.setMatrixAt(i, dummy.matrix);
      dummy.rotation.order = 'XYZ';

      const headX = s.x + dirX * (ARM_LEN + HEAD_LEN * 0.28);
      const headZ = s.z + dirZ * (ARM_LEN + HEAD_LEN * 0.28);
      const headY = s.py + POLE_H + 0.02;
      dummy.position.set(headX, headY, headZ); // Coord: sampled THREE coordinates
      dummy.rotation.set(0, armRotY, 0);
      dummy.updateMatrix();
      headMesh.setMatrixAt(i, dummy.matrix);

      dummy.position.set(headX, headY - 0.055, headZ); // Coord: sampled THREE coordinates
      dummy.updateMatrix();
      lensMesh.setMatrixAt(i, dummy.matrix);

      dummy.position.set(headX, headY - 0.12, headZ); // Coord: sampled THREE coordinates
      dummy.scale.set(1.1, 0.4, 0.8);
      dummy.updateMatrix();
      glowMesh.setMatrixAt(i, dummy.matrix);
    }
    for (const m of [poleMesh, baseMesh, armMesh, headMesh, lensMesh, glowMesh]) {
      m.instanceMatrix.needsUpdate = true;
      m.castShadow = m !== glowMesh && m !== lensMesh;
      group.add(m);
    }
  }

  function getGroup() { return group; }

  return { build, clear, getGroup };
}
