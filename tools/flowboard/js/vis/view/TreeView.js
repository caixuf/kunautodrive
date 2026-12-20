/**
 * TreeView.js — 行道树（沿路两侧低模树木）
 *
 * 设计（2026-12-19 V-C5 脱离棒棒糖）：
 *   - ≤5 个 InstancedMesh：树干/枝干/树池 + 树冠近/远两批（叶簇纹理 +
 *     平滑法线簇几何 + 株间色相漂移），大图树多自动降簇封顶三角面
 *   - 30m 间距、道路两侧成列，并与 40m 路灯错开相位
 *   - offset = halfWidth + 3.0m（树池在路灯外侧）
 *   - 道路坐标统一消费 sampleEdgeNodes 的 THREE 坐标与 Coord 法线
 *   - 纳入 vis:check（SceneDirector 注册）
 */

import { disposeOwned } from '../core/AssetFactory.js';
import { EDGE_TYPE, isGarageOrRampEdge } from '../core/Constants.js';
import { computeEdgeAxis } from '../model/RoadAxis.js';
import { getTopology } from '../model/TopologyModel.js';
import { pointInPolygonXZ, worldToThree } from '../math/Coord.js';
import {
  applyCanopyShade, canopyClusterCount, canopyClusters, canopyDetail, canopyIsNear,
  CANOPY_NEAR_MAX,
  makeBarkTexture, makeFoliageTexture, makeSoilTexture,
} from '../utils/ProceduralMaterials.js';

const TREE_SPACING = 30;
const TREE_PHASE   = 5;
const TREE_OFFSET  = 3.0;
const TRUNK_H      = 3.4;
const TRUNK_R      = 0.16;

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

const COLOR_TRUNK  = 0x6b4a33;
const COLOR_CANOPY = 0x67785e; // R3 再降饱和灰绿（株间色相靠 treeTint 拉开）
const COLOR_PIT    = 0x8a7a68; // R9 降饱和灰棕（R8 0x9a7c58 仍偏橙黄盘）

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

/** 点是否落在（任意）路面带内。margin=路面外额外净空；radius=网格搜索半径（格）。 */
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

  let stats = { trees: 0, drawCalls: 0, clustersPerTree: 0 };

  function clear() {
    // 自有 trunk/canopy 材质与几何释放；共享 pit 材质（工厂缓存）跳过
    disposeOwned(group);
    while (group.children.length) group.remove(group.children[0]);
    stats = { trees: 0, drawCalls: 0, clustersPerTree: 0 };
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
     * 边禁树），这里按桥面轴线补两排地面行道树。仍走下面同一批
     * InstancedMesh → draw call 不增。 */
    for (const s of inferViaductVergeSlots(roadNetwork)) slots.push(s);

    if (slots.length === 0) return;

    // ── 第二遍：实例化构建（树干/枝干/树池 + 多簇树冠）──
    const N = slots.length;
    const clustersPerTree = canopyClusterCount(N);
    const trunkGeo = new THREE.CylinderGeometry(TRUNK_R * 0.72, TRUNK_R * 1.45, TRUNK_H, 7);
    const branchGeo = new THREE.CylinderGeometry(0.035, 0.075, 1.5, 5);
    branchGeo.translate(0, 0.75, 0);
    /* R11 树池齐平无板边：R10 方盒坑（厚 0.10）侧面在人行道
     * 外草带上露出一圈板边，读作木板盖。现改零厚度平面土面
     * （PlaneGeometry 旋转贴地），顶面与人行道齐平 +0.091，
     * 无侧面即无板边；四角确定性收放破正方形、逐株错角。
     * 同 1 批 InstancedMesh 不增 draw。 */
    const pitGeo = new THREE.PlaneGeometry(1.24, 1.24);
    pitGeo.rotateX(-Math.PI / 2);
    {
      const pp = pitGeo.attributes.position;
      for (let vi = 0; vi < pp.count; vi++) {
        const px = pp.getX(vi), pz = pp.getZ(vi);
        if (Math.abs(px) > 0.5 && Math.abs(pz) > 0.5) {
          const k = 0.86 + ((Math.sign(px) * 3 + Math.sign(pz) * 7 + 10) % 5) * 0.055;
          pp.setX(vi, px * k); pp.setZ(vi, pz * (1.72 - k));
        }
      }
      pitGeo.computeVertexNormals();
    }
    /* R14 树冠近景破刻面团：旧 detail1 二十面体 + flatShading +
     * 弱扰动（0.92–1.08），近景大面片直边轮廓读作刻面团。现
     * ①径向扰动拉大到 0.82–1.20 并加切向错位（位置哈希函数，
     * 共享顶点同位移不开裂），轮廓不再是规则多边形；
     * ②顶点焊接后 computeVertexNormals 平滑法线 + 材质关
     * flatShading，面片明暗跳变消除（非索引几何直接算的仍是
     * 面法线，必须先焊接）；③叶簇纹理大斑明暗（见
     * ProceduralMaterials）。三角面不增，draw 不增。 */
    const makeCanopyGeo = (detail) => {
    let canopyGeo = THREE.IcosahedronGeometry
      ? new THREE.IcosahedronGeometry(1, detail)
      : new THREE.SphereGeometry(1, 7, 5); // 测试 stub 无 Icosahedron 时退回低面球
    {
      const pos = canopyGeo.attributes.position;
      const hash3 = (x, y, z, salt) =>
        (Math.abs(Math.round(x * 91 + y * 57 + z * 131 + salt * 37)) % 29) / 29;
      for (let vi = 0; vi < pos.count; vi++) {
        const vx = pos.getX(vi), vy = pos.getY(vi), vz = pos.getZ(vi);
        const jitter = 0.82 + hash3(vx, vy, vz, 1) * 0.38;
        // 切向错位：沿两正交方向小幅偏移，顶点不再落在规则球面格点
        const tx = (hash3(vx, vy, vz, 2) - 0.5) * 0.22;
        const tz = (hash3(vx, vy, vz, 3) - 0.5) * 0.22;
        // R17 底簇 droop 方差：下半球顶点下垂量逐顶点哈希
        // 拉开方差（droopK^1.6 使多数顶点小垂、少数深垂
        // 0.62，closeup 锯齿深浅互异可辨；均匀 0.75 曾拉
        // 巨三角，方差分布下深垂顶点稀疏不成片）+ taper
        // 内收随 droop 同步，冠底轮廓呈叶簇锯齿。
        const droopK = vy < -0.15
          ? (Math.abs(Math.round(vx * 173 + vz * 211)) % 23) / 23
          : 0;
        // R19 冠底锐利三角尖角收一档：深垂上限 0.62→0.52、
        // taper 内收减弱，单顶点深拉成星芒尖角的幅度封顶；
        // 底缘错层由底簇四档高差承担（R18 口径不回退）
        const droop = 1 + Math.pow(droopK, 1.6) * 0.52;
        const taper = vy < -0.15 ? 1 - droopK * 0.16 : 1;
        // R18 冠底面内高低起伏：下半球按方位角三/五瓣波浪
        // 起伏底缘（同位顶点同相位不开裂），底面不再是同一
        // 水平弧面，straight 剪影底缘波浪错层
        const ang = Math.atan2(vz, vx); // exempt: 树冠几何方位角，非道路放置
        const rimWave = vy < -0.15
          ? 1 + (0.07 * Math.sin(ang * 3 + 0.7) + 0.04 * Math.sin(ang * 5 + 1.9)) * (-vy) // exempt: 树冠底缘波浪几何，非道路偏移
          : 1;
        pos.setXYZ(vi, (vx * jitter + tx) * taper, vy * jitter * droop * rimWave,
          (vz * jitter + tz) * taper);
      }
      // 焊接同位顶点 → 索引几何 → 平滑法线（UV 取首见顶点，
      // 叶簇纹理为斑块图，焊缝 UV 跳变不可辨）
      const weld = new Map();
      const wPos = [], wUv = [], wIdx = [];
      const uvAttr = canopyGeo.attributes.uv;
      for (let vi = 0; vi < pos.count; vi++) {
        const x = pos.getX(vi), y = pos.getY(vi), z = pos.getZ(vi);
        const key = x.toFixed(4) + ',' + y.toFixed(4) + ',' + z.toFixed(4);
        let idx = weld.get(key);
        if (idx === undefined) {
          idx = wPos.length / 3;
          weld.set(key, idx);
          wPos.push(x, y, z);
          wUv.push(uvAttr ? uvAttr.getX(vi) : 0, uvAttr ? uvAttr.getY(vi) : 0);
        }
        wIdx.push(idx);
      }
      const smooth = new THREE.BufferGeometry();
      smooth.setAttribute('position', new THREE.Float32BufferAttribute(wPos, 3));
      smooth.setAttribute('uv', new THREE.Float32BufferAttribute(wUv, 2));
      smooth.setIndex(wIdx);
      smooth.computeVertexNormals();
      canopyGeo.dispose();
      canopyGeo = smooth;
    }
    return canopyGeo;
    };
    // R15 近/远 LOD 分批 + R16 近批数量上限保险：近批超
    // CANOPY_NEAR_MAX 时只留距原点最近的上限棵，其余降
    // 远批 detail 0，密植场景三角面封顶（canopyDetail
    // 另有超限降档兜底）。
    const nearFlags = slots.map((s) => canopyIsNear(s.x, s.z, N));
    let nearIdx = slots.map((s, i) => i).filter((i) => nearFlags[i]);
    if (nearIdx.length > CANOPY_NEAR_MAX) {
      nearIdx.sort((a, b) =>
        (slots[a].x ** 2 + slots[a].z ** 2) - (slots[b].x ** 2 + slots[b].z ** 2));
      for (const i of nearIdx.slice(CANOPY_NEAR_MAX)) nearFlags[i] = false;
      nearIdx = nearIdx.slice(0, CANOPY_NEAR_MAX);
    }
    const nearCount = nearIdx.length;
    const farCount = N - nearCount;

    const trunkMat = new THREE.MeshStandardMaterial({
      color: COLOR_TRUNK, roughness: 0.92, metalness: 0, map: makeBarkTexture(),
    });
    const canopyMat = new THREE.MeshStandardMaterial({
      color: COLOR_CANOPY, roughness: 0.95, metalness: 0,
      map: makeFoliageTexture(), flatShading: false, // R14 平滑法线破刻面
    });
    applyCanopyShade(canopyMat); // R17 下半球提亮+近景叶簇锯齿调制
    // 接触阴影/AO 接地盘：深色半透明，树不再漂浮（自有材质，clear 释放）
    // R3 AO 柔边低对比：径向渐隐 alpha 纹理 + opacity 0.42→0.30，
    // 不再是硬边深色圆盘贴在草地上。
    const pitMat = new THREE.MeshStandardMaterial({
      color: COLOR_PIT, roughness: 1.0, metalness: 0, map: makeSoilTexture(), // R8 土粒质感
    });

    const trunkMesh = new THREE.InstancedMesh(trunkGeo, trunkMat, N);
    trunkMesh.name = 'tree-trunk';
    const branchMesh = new THREE.InstancedMesh(branchGeo, trunkMat, N * 3);
    branchMesh.name = 'tree-branch';
    const pitMesh = new THREE.InstancedMesh(pitGeo, pitMat, N);
    pitMesh.name = 'tree-pit';
    /* R15 树冠近/远两批（各 1 InstancedMesh，draw 总数反降）：
     * 近批 detail 1/2、远批 detail 0，9 簇全进所属批。 */
    const canopyMeshes = [];
    const canopyCursor = { near: 0, far: 0 };
    const canopyMeshOf = {};
    if (nearCount > 0) {
      const m = new THREE.InstancedMesh(
        makeCanopyGeo(canopyDetail(nearCount)), canopyMat, nearCount * clustersPerTree);
      m.name = 'tree-canopy-near';
      canopyMeshOf.near = m; canopyMeshes.push(m);
    }
    if (farCount > 0) {
      const m = new THREE.InstancedMesh(
        makeCanopyGeo(0), canopyMat, farCount * clustersPerTree);
      m.name = 'tree-canopy-far';
      canopyMeshOf.far = m; canopyMeshes.push(m);
    }

    const dummy = new THREE.Object3D();
    const tint = new THREE.Color();
    for (let i = 0; i < N; i++) {
      const s = slots[i];
      const variant = s.variant != null ? s.variant : 0.5;
      // R10 株间体量整排可辨：高/冠幅差拉大（旧 ±10% 整排同模）
      const heightScale = s.heightScale != null ? s.heightScale : (0.82 + variant * 0.38);
      const crownScale = s.crownScale != null ? s.crownScale : (0.82 + variant * 0.42);
      const trunkH = TRUNK_H * heightScale;
      const rotY = variant * Math.PI * 2;

      dummy.position.set(s.x, s.py + trunkH / 2, s.z); // Coord: sampled THREE coordinates
      dummy.rotation.set(0, rotY, 0);
      const trunkR = 0.8 + variant * 0.55; // 株间树干粗细差异
      dummy.scale.set(trunkR, heightScale, trunkR);
      dummy.updateMatrix();
      trunkMesh.setMatrixAt(i, dummy.matrix);

      dummy.position.set(s.x, s.py + 0.091, s.z); // R11 零厚度土面与人行道顶面（+0.09）齐平、无板边
      dummy.rotation.set(0, rotY + variant * 0.9, 0); // 逐株错角，坑形整排不复制
      dummy.scale.set(0.92 + variant * 0.22, 1, 0.92 + (1 - variant) * 0.22);
      dummy.updateMatrix();
      pitMesh.setMatrixAt(i, dummy.matrix);

      // 三根主枝从树干上部斜出，撑起树冠簇（比例：枝长≈冠半径）
      for (let b = 0; b < 3; b++) {
        dummy.position.set(s.x, s.py + trunkH * 0.82, s.z); // Coord: sampled THREE coordinates
        dummy.rotation.set(0.62, rotY + b * (Math.PI * 2 / 3), 0, 'YXZ');
        dummy.scale.set(1, crownScale, 1);
        dummy.updateMatrix();
        branchMesh.setMatrixAt(i * 3 + b, dummy.matrix);
      }
      dummy.rotation.order = 'XYZ';

      const clusters = canopyClusters(variant, clustersPerTree);
      clusters.forEach((cl, ci) => {
        // 簇偏移随树姿态旋转，避免整排树冠朝向一致
        const cosR = Math.cos(rotY), sinR = Math.sin(rotY); // exempt: 树冠簇局部偏移旋转，非道路放置
        dummy.position.set(
          s.x + (cl.dx * cosR - cl.dz * sinR) * crownScale,
          // R17 底簇 droop 方差落位：droop 大的底簇整体下沉
          s.py + trunkH + (cl.dy - (cl.droop || 0) * 0.30) * crownScale, // R18 底簇下沉错层加大
          s.z + (cl.dx * sinR + cl.dz * cosR) * crownScale,
        ); // Coord: sampled THREE coordinates
        dummy.rotation.set(cl.tiltX || 0, rotY + ci * 1.13, cl.tiltZ || 0); // R11 簇倾斜，冠底不平切
        dummy.scale.set(cl.r * crownScale,
          cl.r * cl.sy * (1 + (cl.droop || 0) * 0.22) * crownScale, cl.r * crownScale);
        dummy.updateMatrix();
        const lod = nearFlags[i] ? 'near' : 'far';
        const slotIdx = canopyCursor[lod]++;
        canopyMeshOf[lod].setMatrixAt(slotIdx, dummy.matrix);
        tint.setRGB(cl.tint[0], cl.tint[1], cl.tint[2]);
        canopyMeshOf[lod].setColorAt(slotIdx, tint);
      });
    }
    const meshes = [trunkMesh, branchMesh, pitMesh, ...canopyMeshes];
    for (const m of meshes) {
      m.instanceMatrix.needsUpdate = true;
      if (m.instanceColor) m.instanceColor.needsUpdate = true;
      m.castShadow = m !== pitMesh; // AO 盘贴地不投阴影
      m.receiveShadow = true;
      m.frustumCulled = false; // 实例散布全图，包围球无意义（与旧实现一致）
      group.add(m);
    }
    stats = {
      trees: N, drawCalls: meshes.length, clustersPerTree,
      nearTrees: nearCount, farTrees: farCount,
      nearDetail: nearCount > 0 ? canopyDetail(nearCount) : null,
    };
  }

  function getGroup() { return group; }
  function getStats() { return { ...stats }; }

  return { build, clear, getGroup, getStats };
}