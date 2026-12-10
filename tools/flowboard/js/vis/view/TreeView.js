/**
 * TreeView.js — 行道树（沿路两侧低模树木）
 *
 * 设计：
 *   - 3 个 InstancedMesh：树干 + 双层椭球树冠，共 3 draw call
 *   - 30m 间距、道路两侧成列，并与 40m 路灯错开相位
 *   - offset = halfWidth + 3.0m（树池在路灯外侧）
 *   - 道路坐标统一消费 sampleEdgeNodes 的 THREE 坐标与 Coord 法线
 *   - 纳入 vis:check（SceneDirector 注册）
 */

import { getStdMaterial } from '../core/AssetFactory.js';
import { EDGE_TYPE, isGarageOrRampEdge } from '../core/Constants.js';
import { computeEdgeAxis } from '../model/RoadAxis.js';
import { getTopology } from '../model/TopologyModel.js';
import { pointInPolygonXZ, worldToThree } from '../math/Coord.js';
import { mergeGeometries } from '../math/GeometryMerge.js';

const TREE_SPACING = 30;
const TREE_PHASE   = 5;
const TREE_OFFSET  = 3.0;
const TRUNK_H      = 3.6;
const TRUNK_R      = 0.16;
const TRUNK_R_TOP  = 0.30;   // 树干根部更粗（带根盘），顶部收细
const CANOPY_R     = 1.65;

/* 树冠配色：底冠深、中冠主色、顶冠亮，形成自下而上的明度层次，
 * 避免整棵树只有一个荧光绿球（远看像塑料玩具）。 */
/* ── 高架两侧绿化带（2026-12-09）────────────────────────────────────────
 * 旗舰场景的高架段（edge 5 elevated_ring_east）两侧原本是光秃秃的地面，
 * 俯瞰时"荒漠感"很重。这里在**桥面两侧的地面**补种一排行道树：成排、间距
 * 均匀、横向离桥面外缘 6~10m，避开桥墩（桥墩在桥面轮廓内，横向外扩后天然
 * 避开）与所有地面道路 / 匝道 / 泊位区。
 * 硬契约：行道树仍 3 个 InstancedMesh（draw call = 3）——只往既有 3 个实例
 * 网格里追加实例，不新增 mesh / 材质。 */
const VERGE_TREE_SPACING = 21;      // 间距 21m（要求 18~25m）
const VERGE_TREE_CLEARANCE = 8.0;   // 横向离桥面外缘 8m（要求 6~10m）
const VERGE_TREE_MAX = 80;         // 补充数量上限（克制，不让三角面明显上涨）
const VERGE_DECK_MIN_Z = 5.0;       // 桥面高程 ≥5m 才算高架段（匝道落地段不种）

const COLOR_TRUNK  = 0x5c3a1e;
const COLOR_CANOPY_LOWER = 0x245f2a;
const COLOR_CANOPY_UPPER = 0x4c9140;
const COLOR_PIT     = 0x2f3338;  // 树池（树下的深色铺装/土面）

/* ── 路面避让（2026-08-16 用户报障"树长在道路上"）─────────────────
 * v2 是 SUMO 单方向车道地图：每条 edge 的路面 = centerline 向行进方向
 * 右侧铺 lane 宽；两条对向 edge 并排时中间区域被两侧路面连续覆盖，edge
 * 外侧 3m 的树槽位会压到对向 edge 的路面（osm_lujiazui_v2 实测 1605/5507
 * = 29% 压路）。修复：收集全路网每条 edge 的路面带（spine ± halfWidth），
 * 空间网格索引，槽位落在**任何**路面带内即丢弃——树不该长在沥青上。
 * 对交叉口重叠 / axis 误差等一切"压路"成因同样有效。 */
const BAND_CELL = 12;   // 网格单元边长（m），3×3 邻域覆盖 halfW+3 ≤ 15m

function distToSeg(px, pz, x1, z1, x2, z2) {
  const abx = x2 - x1, abz = z2 - z1;
  const len2 = abx * abx + abz * abz || 1e-9;
  let t = ((px - x1) * abx + (pz - z1) * abz) / len2;
  t = Math.max(0, Math.min(1, t));
  return Math.hypot(px - (x1 + t * abx), pz - (z1 + t * abz));
}

function buildRoadBandGrid(rn) {
  const grid = new Map();   // "cx,cz" -> [{x1,z1,x2,z2,hw}]
  for (const edge of rn.edges) {
    const axis = computeEdgeAxis(edge, rn.lane_data);
    if (!axis.ok || axis.spine.length < 2) continue;
    const spine = axis.spine;
    for (let i = 0; i < spine.length - 1; i++) {
      const a = spine[i], b = spine[i + 1];
      const s = { x1: a.px, z1: a.pz, x2: b.px, z2: b.pz, hw: axis.halfWidth };
      const minX = Math.min(s.x1, s.x2) - s.hw, maxX = Math.max(s.x1, s.x2) + s.hw;
      const minZ = Math.min(s.z1, s.z2) - s.hw, maxZ = Math.max(s.z1, s.z2) + s.hw;
      for (let cx = Math.floor(minX / BAND_CELL); cx <= Math.floor(maxX / BAND_CELL); cx++) {
        for (let cz = Math.floor(minZ / BAND_CELL); cz <= Math.floor(maxZ / BAND_CELL); cz++) {
          const k = cx + ',' + cz;
          if (!grid.has(k)) grid.set(k, []);
          grid.get(k).push(s);
        }
      }
    }
  }
  return grid;
}

/**
 * 点是否落在（任意）路面带内。
 * @param {number} margin 额外余量（m）：路面外再留出的净空，树不贴着沥青种。
 * @param {number} radius 网格搜索半径（格）：默认 1 格；高架绿化带用 2 格，
 *        覆盖离桥面更远、可能落在远处匝道/地面道路路肩上的槽位。
 */
function onAnyRoadBand(x, z, grid, margin = 0, radius = 1) {
  const cx = Math.floor(x / BAND_CELL), cz = Math.floor(z / BAND_CELL);
  for (let dx = -radius; dx <= radius; dx++) {
    for (let dz = -radius; dz <= radius; dz++) {
      const segs = grid.get((cx + dx) + ',' + (cz + dz));
      if (!segs) continue;
      for (const s of segs) {
        if (distToSeg(x, z, s.x1, s.z1, s.x2, s.z2) < s.hw + margin) return true;
      }
    }
  }
  return false;
}

export function inferTreeSlots(roadNetwork) {
  const slots = [];
  if (!roadNetwork?.edges?.length) return slots;

  /* 2026-08-14 路口避让：树不落在路口内/路口边缘（OSM 实测树长在马路和
   * 路口中间）。到最近 junction 中心距离 < radius + 2m 的槽位丢弃。
   * P0：拓扑走 TopologyModel 单一事实源（与其他 view 共享同一次计算）。 */
  const topo = getTopology(roadNetwork);
  const nearJunction = (x, z) => !!(topo && topo.nearJunction(x, z, 2.0));

  /* 阶段6 植被按用地落位（安全消费，零回归）：landuse 多边形存在时，只在
   * 绿地（forest/grass）内种树，去掉"每条路两侧必种树"的邻近启发式；
   * landuse 缺失（当前 osm_lujiazui_v2 等地图暂未抽取）→ 保持两侧都种，行为不变。
   * DSL 枢纽抽取落地后自动点亮，无需回改本 view。 */
  const landuse = Array.isArray(roadNetwork.landuse) ? roadNetwork.landuse : null;
  const inLanduse = (x, z) => !landuse || landuse.some((poly) => pointInPolygonXZ(x, z, poly));

  /* 路面避让（2026-08-16）：全路网路面带索引，槽位压到任何沥青即丢弃。 */
  const bandGrid = buildRoadBandGrid(roadNetwork);

  /* 泊位区避让：地面停车场车位/目标车位周边禁止种行道树，防止树穿模入车位。 */
  const parkingZones = Array.isArray(roadNetwork.parking_zones) ? roadNetwork.parking_zones : [];
  const nearParkingZone = (x, z) => parkingZones.some((pz) => {
    const px = Number(pz.x) || 0;
    const pzThree = -(Number(pz.y) || 0);
    return Math.abs(x - px) < 14.0 && Math.abs(z - pzThree) < 10.0;
  });

  for (const edge of roadNetwork.edges) {
    if (edge.type === EDGE_TYPE.VIADUCT_HIGHWAY || edge.name === EDGE_TYPE.VIADUCT_HIGHWAY || isGarageOrRampEdge(edge)) continue;

    /* 共享路轴（单一事实源）：road.centerline 是最左车道左缘，须由 computeEdgeAxis
     * 推导 TRUE 中心 spine + 车道组半宽。家具相对 TRUE 中心偏移，才不会压路 /
     * 与 RoadView 错位（此前各视图各自从 edge.nodes 建 spine、按 lane count 估半宽，
     * 路整体左偏、树/灯落于沥青上）。lane_data 缺失时 fromLanes=false、居中回退。 */
    if (edge.type === 11 || edge.type === 12 || edge.type === 'open_ramp' || edge.type === 'garage_hall') continue;
    const axis = computeEdgeAxis(edge, roadNetwork.lane_data);
    if (!axis.ok || axis.spine.length < 2) continue;
    const spine = axis.spine;
    for (let i = 0; i < spine.length; i++) spine[i].cum = axis.cum[i];
    const halfWidth = axis.halfWidth;
    const totalLen = axis.cum[axis.cum.length - 1];
    const count = Math.floor((totalLen - TREE_PHASE) / TREE_SPACING) + 1;
    if (count <= 0) continue;

    for (let i = 0; i < count; i++) {
      const targetArc = TREE_PHASE + i * TREE_SPACING;
      if (targetArc > totalLen) break;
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
      for (const side of [-1, 1]) {
        if (edge.name === 'surface_lot_avenue' && spx >= 3200 && spx <= 3250) continue; // 地面停车场泊位区段不种行道树
        const x = spx + snx * (halfWidth + TREE_OFFSET) * side;
        const z = spz + snz * (halfWidth + TREE_OFFSET) * side;
        if (nearParkingZone(x, z)) continue; // 泊位与倒车包络避让
        if (nearJunction(x, z)) continue;   // 路口避让
        if (onAnyRoadBand(x, z, bandGrid)) continue;   // 2026-08-16 路面避让：树不上沥青
        if (!inLanduse(x, z)) continue;      // 阶段6：仅绿地内种树
        const variant = ((i * 17 + (side > 0 ? 7 : 3)) % 11) / 10;
        slots.push({ x, z, py: spy, side, arc: targetArc, variant });
      }
    }
  }
  return slots;
}

/** 是否是"整条都在高处"的高架桥面（匝道落地段不算，避免把树种在匝道上）。 */
function isElevatedDeckEdge(edge) {
  if (!edge) return false;
  if (edge.type === EDGE_TYPE.VIADUCT_HIGHWAY || edge.name === EDGE_TYPE.VIADUCT_HIGHWAY) return true;
  if (edge.bridge === true) {
    const nodes = Array.isArray(edge.nodes) ? edge.nodes : [];
    let maxZ = -Infinity;
    for (const n of nodes) {
      const z = Array.isArray(n) ? Number(n[2]) : Number(n && n.z);
      if (Number.isFinite(z)) maxZ = Math.max(maxZ, z);
    }
    return maxZ >= VERGE_DECK_MIN_Z;
  }
  return false;
}

/**
 * 高架桥面两侧的行道树槽位（地面层，py = 0）。
 *  - 沿桥面轴线每 VERGE_TREE_SPACING 米取一点，左右各一棵；
 *  - 横向离桥面外缘 VERGE_TREE_CLEARANCE 米（±小幅交错，避免机械对称）；
 *  - 避开所有路面带（地面道路 / 匝道 / 出入口）、路口与泊位区。
 * 返回的槽位直接喂给既有 3 个 InstancedMesh → draw call 仍是 3。
 */
export function inferViaductVergeSlots(roadNetwork) {
  const slots = [];
  if (!roadNetwork || !Array.isArray(roadNetwork.edges) || !roadNetwork.edges.length) return slots;

  const bandGrid = buildRoadBandGrid(roadNetwork);
  const topo = getTopology(roadNetwork);
  const nearJunction = (x, z) => !!(topo && topo.nearJunction(x, z, 2.0));
  const parkingZones = Array.isArray(roadNetwork.parking_zones) ? roadNetwork.parking_zones : [];
  const nearParkingZone = (x, z) => parkingZones.some((pz) => {
    const px = Number(pz.x) || 0;
    const pzThree = -(Number(pz.y) || 0);
    return Math.abs(x - px) < 14.0 && Math.abs(z - pzThree) < 10.0;
  });

  for (const edge of roadNetwork.edges) {
    if (!isElevatedDeckEdge(edge)) continue;
    const axis = computeEdgeAxis(edge, roadNetwork.lane_data);
    if (!axis.ok || axis.spine.length < 2) continue;
    const spine = axis.spine;
    for (let i = 0; i < spine.length; i++) spine[i].cum = axis.cum[i];
    const halfWidth = axis.halfWidth || ((edge.lanes || 2) * (edge.lane_width || 3.5) * 0.5);
    const totalLen = axis.cum[axis.cum.length - 1] || 0;
    if (totalLen < 40) continue;

    const steps = Math.floor((totalLen - 26) / VERGE_TREE_SPACING);
    for (let k = 0; k <= steps; k++) {
      const targetArc = 16 + k * VERGE_TREE_SPACING;
      if (targetArc > totalLen - 12) break;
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
      const snx = rawNx / nLen, snz = rawNz / nLen;
      if (spy < VERGE_DECK_MIN_Z) continue;    // 桥面还没抬起来（匝道段）不种

      for (const side of [-1, 1]) {
        const lateral = halfWidth + VERGE_TREE_CLEARANCE + (k % 2) * 1.4;
        const x = spx + snx * lateral * side;
        const z = spz + snz * lateral * side;
        if (onAnyRoadBand(x, z, bandGrid, 1.5, 2)) continue;   // 路面 + 路肩余量
        if (nearJunction(x, z)) continue;
        if (nearParkingZone(x, z)) continue;
        const variant = ((k * 13 + (side > 0 ? 5 : 2)) % 11) / 10;
        slots.push({ x, z, py: 0, side, arc: targetArc, variant });
      }
    }
  }
  return slots.length > VERGE_TREE_MAX ? slots.slice(0, VERGE_TREE_MAX) : slots;
}

export function createTreeView(scene) {
  const group = new THREE.Group();
  scene.add(group);

  let trunkMesh, lowerCanopyMesh, upperCanopyMesh;
  let stats = { trees: 0, drawCalls: 0 };

  function clear() {
    while (group.children.length) {
      const c = group.children[0];
      group.remove(c);
      if (c.geometry) c.geometry.dispose();
      if (c.material) {
        if (Array.isArray(c.material)) c.material.forEach(m => m.dispose());
        else c.material.dispose();
      }
    }
    trunkMesh = lowerCanopyMesh = upperCanopyMesh = null;
    stats = { trees: 0, drawCalls: 0 };
  }

  function build(roadNetwork, worldLayout = null) {
    clear();
    const hasAuthTrees = !!(worldLayout && Array.isArray(worldLayout.trees));
    const slots = hasAuthTrees
      ? worldLayout.trees.map((t) => {
          const [tx, ty, tz] = worldToThree(t.x || 0, t.y || 0, t.z || 0);
          return {
            x: tx,
            py: ty,
            z: tz,
            variant: t.variant != null ? t.variant : 0.5,
            heightScale: t.height_scale,
            crownScale: t.crown_scale,
          };
        })
      : inferTreeSlots(roadNetwork);

    /* 高架两侧绿化带：程序化世界布局本身不给高架种树（WorldCompiler 对高架
     * 边禁树），这里按桥面轴线补两排地面行道树。仍走下面同一批 3 个
     * InstancedMesh → draw call 保持 3。 */
    for (const s of inferViaductVergeSlots(roadNetwork)) slots.push(s);

    if (slots.length === 0) return;

    // ── 第二遍：构建 3 个 InstancedMesh ──
    const N = slots.length;
    /* 造型升级（2026-12-09）：原先是 1 圆柱 + 2 球，剪影是"棒棒糖"。
     * 现在主干带根盘与分叉、树冠由多个错位球体交叠成不规则团簇，
     * 但仍合并成 3 个 BufferGeometry —— draw call 保持 3（门禁契约）。 */
    const trunkGeo = mergeGeometries([
      new THREE.CylinderGeometry(TRUNK_R, TRUNK_R_TOP, TRUNK_H, 8),
      // 主干分叉：两根短枝从树干中上部斜向外伸出
      (() => { const g = new THREE.CylinderGeometry(TRUNK_R * 0.55, TRUNK_R * 0.8, 1.25, 6);
                g.translate(0, 0.62, 0); g.rotateZ(0.62); g.translate(0, TRUNK_H * 0.62, 0); return g; })(),
      (() => { const g = new THREE.CylinderGeometry(TRUNK_R * 0.5, TRUNK_R * 0.75, 1.1, 6);
                g.translate(0, 0.55, 0); g.rotateZ(-0.7); g.rotateY(1.9);
                g.translate(0, TRUNK_H * 0.72, 0); return g; })(),
    ]);
    // 下冠：3 个错位球体交叠（横向拉伸、纵向压扁），剪影不再是单一圆球
    const lowerCanopyGeo = mergeGeometries([
      new THREE.SphereGeometry(CANOPY_R, 8, 6),
      (() => { const g = new THREE.SphereGeometry(CANOPY_R * 0.78, 8, 6);
                g.applyMatrix4(new THREE.Matrix4().makeScale(1, 0.82, 1)); g.translate(-CANOPY_R * 0.52, -CANOPY_R * 0.16, CANOPY_R * 0.18); return g; })(),
      (() => { const g = new THREE.SphereGeometry(CANOPY_R * 0.66, 8, 6);
                g.applyMatrix4(new THREE.Matrix4().makeScale(1, 0.8, 1)); g.translate(CANOPY_R * 0.58, -CANOPY_R * 0.1, -CANOPY_R * 0.22); return g; })(),
    ]);
    // 上冠：2 个小球偏心堆叠，形成"顶盖"轮廓
    const upperCanopyGeo = mergeGeometries([
      new THREE.SphereGeometry(CANOPY_R * 0.82, 8, 6),
      (() => { const g = new THREE.SphereGeometry(CANOPY_R * 0.58, 8, 6);
                g.translate(CANOPY_R * 0.34, CANOPY_R * 0.22, -CANOPY_R * 0.16); return g; })(),
    ]);

    const trunkMat = getStdMaterial(COLOR_TRUNK, 0.8, 0.5);
    const lowerCanopyMat = getStdMaterial(COLOR_CANOPY_LOWER, 0.78, 0.0);
    const upperCanopyMat = getStdMaterial(COLOR_CANOPY_UPPER, 0.72, 0.0);

    trunkMesh = new THREE.InstancedMesh(trunkGeo, trunkMat, N);
    lowerCanopyMesh = new THREE.InstancedMesh(lowerCanopyGeo, lowerCanopyMat, N);
    upperCanopyMesh = new THREE.InstancedMesh(upperCanopyGeo, upperCanopyMat, N);

    const dummy = new THREE.Object3D();
    for (let i = 0; i < N; i++) {
      const s = slots[i];
      const heightScale = s.heightScale != null ? s.heightScale : (0.88 + s.variant * 0.24);
      const crownScale = s.crownScale != null ? s.crownScale : (0.90 + s.variant * 0.18);
      const trunkH = TRUNK_H * heightScale;
      dummy.position.set(s.x, s.py + trunkH / 2, s.z); // Coord: sampled THREE coordinates
      dummy.rotation.set(0, s.variant * Math.PI * 2, 0);
      dummy.scale.set(1, heightScale, 1);
      dummy.updateMatrix();
      trunkMesh.setMatrixAt(i, dummy.matrix);

      dummy.position.set(s.x, s.py + trunkH + 0.72, s.z); // Coord: sampled THREE coordinates
      dummy.scale.set(crownScale, 0.80 * crownScale, crownScale);
      dummy.updateMatrix();
      lowerCanopyMesh.setMatrixAt(i, dummy.matrix);

      dummy.position.set(
        s.x + (s.variant - 0.5) * 0.55,
        s.py + trunkH + 2.35,
        s.z + (0.5 - s.variant) * 0.42,
      ); // Coord: sampled THREE coordinates
      dummy.scale.set(0.84 * crownScale, 0.94 * crownScale, 0.84 * crownScale);
      dummy.updateMatrix();
      upperCanopyMesh.setMatrixAt(i, dummy.matrix);
    }
    trunkMesh.instanceMatrix.needsUpdate = true;
    lowerCanopyMesh.instanceMatrix.needsUpdate = true;
    upperCanopyMesh.instanceMatrix.needsUpdate = true;

    group.add(trunkMesh, lowerCanopyMesh, upperCanopyMesh);
    stats = { trees: N, drawCalls: 3 };
  }

  function getGroup() { return group; }
  function getStats() { return { ...stats }; }

  return { build, clear, getGroup, getStats };
}