/**
 * ConnectorView.js — 路段拼接连接件
 *
 * 解决多段 edge 直接拼接的视觉断层：
 *   1. LaneTaper    — 车道数/宽度变化的锥形过渡
 *   2. JunctionCap  — 路口两端的路口区域补齐
 *   3. RampMerge    — 匝道汇入主路的喇叭口导流线
 *   4. ViaductPier  — 高架段桥墩支撑
 *   5. BarrierEndCap— 护栏端头防撞桶
 *
 * 全部从 road_network.edges 元数据自动派生，零配置。
 * 连接件 mesh 加到 connectorGroup，road_network 变化时整体重建。
 */

import { getBox, getCylinder, getStdMaterial, disposeOwned } from '../core/AssetFactory.js';
import { DEFAULT_LANES, isTunnelEdge, isGarageOrRampEdge } from '../core/Constants.js';
import { worldToThree, threeToWorld, forwardENU, directionToRotationY, pointInPolygonXZ, tangentToNormal } from '../math/Coord.js';
import { computeEdgeAxis } from '../model/RoadAxis.js';
import { bridgeDims, pierDims, BEARING_STACK_H, PIER_SPAN_M } from '../model/BridgeDims.js';
import { getTopology, walkFromJunction } from '../model/TopologyModel.js';
import { mergeGeometries } from '../math/GeometryMerge.js';
import { SCENE } from '../theme/tokens.js';
import { ASPHALT_TILE_M, getAsphaltTexture, getAsphaltNormalTexture, strictLaneWidth } from './RoadView.js';
import {
  applyWorldDetail, makeConcreteTexture, makeCurbTexture, makePavingTexture, makeWearTexture,
} from '../utils/ProceduralMaterials.js';

/* 配色全部来自 theme/tokens.js（P3 设计 token 单一事实源）。
 * TAPER/JUNCTION 必须与 RoadView 路面同色（无缝），所以共享 SCENE.asphalt。 */
const TAPER_COLOR  = SCENE.asphalt;   // 锥形过渡路面（同沥青色）
const JUNCTION_COLOR = SCENE.asphalt; // 与主路同色，路口补丁不再纯黑团
const CROSSWALK_COLOR = SCENE.crosswalk; // 斑马线白
const MERGE_LINE_COLOR = SCENE.guideLine; // 导流线白
const ARROW_COLOR      = SCENE.lineWhite; // 地面导向箭头与菱形白
const PIER_COLOR   = SCENE.pier;      // 桥墩灰
const BARREL_RED   = SCENE.barrelRed;   // 防撞桶红
const BARREL_WHITE = SCENE.barrelWhite;   // 防撞桶白
const CROSSWALK_STRIPE_W = 0.42; // R10 条宽收窄（旧 0.5 纯白宽条占满路口）
const CROSSWALK_GAP = 0.58;      // 间距同步放宽，步距恒 1.0 条数不变
const CROSSWALK_LENGTH = 2.5;    // 条纹沿道路长度（GB 5768.3 交叉口 ≥2m）
const STOP_LINE_W = 0.45;        // 停止线宽（垂直于行车的横条）
const PATCH_Y = 0.105;           // 路口铺装略高于路面防 z-fight
const CROSS_Y = 0.16;            // 斑马线高度
const STOP_Y = 0.17;             // 停止线高度（比斑马线再高一点防 z-fight）
// 断头判定容差：两条 road 相接的接缝（连续连接/弯道转折/路口汇聚）端点几乎
// 重合（OSM 段首尾精确同点），只有无任何邻接端点的孤端才是真断头。1.5m 既
// 能覆盖 OSM 聚类 gap，又不会把相邻道路端点（远大于 1.5m）误判成接缝。
const DEAD_END_TOL_M = 1.5;
/* R8 扇面道路等级门控：角部铺装扇面只服务有 sidewalk 的城市路口——
 * 两臂都须 urban（合成 urban 或 OSM urban 等级且有 lane_data，与
 * RoadView 人行道生成口径一致）；garage/motorway/highway/ramp 臂
 * 参与的角部零扇面（旧版无门控，车库/高速路口也铺人行道扇面）。 */
const URBAN_OSM_TYPES = new Set([
  'urban', 'primary', 'secondary', 'tertiary',
  'residential', 'living_street', 'unclassified', 'trunk', 'service', 'road',
]);
const EDGE_TYPE_URBAN = 'urban';
function armIsUrban(edge, laneData) {
  if (!edge || isGarageOrRampEdge(edge) || isTunnelEdge(edge)) return false;
  const type = String(edge.type || '').toLowerCase();
  if (type === 'motorway' || type === 'motorway_link' || type === 'highway'
    || type === 'viaduct_highway' || type === 'ramp_curve' || type.endsWith('_link')) return false;
  if (type === EDGE_TYPE_URBAN || String(edge.name || '').toLowerCase().includes('urban')) return true;
  const hasLane = !!(laneData && (laneData[edge.name] || laneData[edge.id]));
  return hasLane && URBAN_OSM_TYPES.has(type);
}

/* R14 导流虚线不穿待转框 + R15 过滤扩斑马带：导流弧端点在
 * exitR+2.5，正落斑马带 [exitR+0.75, exitR+3.25] 内，弧线
 * 首段压斑马（top 图四臂皆有）。现待转框与斑马带都登记 OBB
 * （基点+前进/横向单位向量+长+半宽），导流 dash 线段与任一
 * 框（外扩 margin）相交即整段清除——框内孤段、穿框段、压
 * 斑马段一并清，框外弧线不受影响。纯函数供单测锁。 */
export function guideDashHitsWaitingBox(dash, box, margin = 0.3) {
  if (!dash || !box) return false;
  // dash 方向由 rotY 还原：实例盒长轴 local X 经 rotY 旋转
  const dx = Math.cos(dash.rotY || 0), dz = -Math.sin(dash.rotY || 0); // exempt: 实例 rotY 还原长轴方向做穿框判定，非道路放置偏移
  const half = (dash.len || 0) / 2;
  for (const t of [-1, -0.5, 0, 0.5, 1]) {
    const px = dash.x + dx * half * t - box.bx;
    const pz = dash.z + dz * half * t - box.bz;
    const along = px * box.ux + pz * box.uz;
    const lat = px * box.rx + pz * box.rz;
    if (along >= -margin && along <= box.boxLen + margin
      && Math.abs(lat) <= box.halfBoxW + margin) return true;
  }
  return false;
}

export function filterGuideDashesInWaitingBoxes(instances, boxes) {
  if (!Array.isArray(instances) || !Array.isArray(boxes) || !boxes.length) {
    return instances;
  }
  // 只清导流 dash（kind='guide'）；待转框自身线段 kind='waitbox' 保留
  return instances.filter((inst) => inst.kind !== 'guide'
    || !boxes.some((box) => guideDashHitsWaitingBox(inst, box)));
}

/** 锤头/梯形盖梁单位几何：截面梯形棱柱，顶宽 1.0、底宽 0.84、
 *  端部斜收（真实盖梁端部斜收约 0.4-1.2m；旧底宽 0.72 在主线
 *  15m 长盖梁上斜收 2.1m，像一条船）。实例化时按 (len, h, w)
 *  缩放。非索引面片 → 平面法线，棱角分明。 */
function makeHammerheadCapGeo() {
  const t = 0.5, b = 0.42, d = 0.5;   // 半顶宽/半底宽/半深（单位空间）
  const A = [-t, 0.5, -d], B = [t, 0.5, -d], C = [b, -0.5, -d], D = [-b, -0.5, -d];
  const E = [-t, 0.5, d], F = [t, 0.5, d], G = [b, -0.5, d], H = [-b, -0.5, d];
  const quads = [
    [E, F, G, H],   // 前
    [B, A, D, C],   // 后
    [A, B, F, E],   // 顶
    [D, C, G, H],   // 底
    [B, C, G, F],   // 右斜端
    [A, E, H, D],   // 左斜端
  ];
  const positions = [], uvs = [];
  for (const [p0, p1, p2, p3] of quads) {
    for (const pt of [p0, p1, p2, p0, p2, p3]) {
      positions.push(pt[0], pt[1], pt[2]);
      uvs.push(pt[0] + 0.5, pt[1] + 0.5);
    }
  }
  const geo = new THREE.BufferGeometry();
  geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
  geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
  geo.computeVertexNormals();
  return geo;
}

export function createConnectorView(scene) {
  const group = new THREE.Group();
  scene.add(group);
  let built = false;
  let waitingBoxes = []; // R14 待转框 OBB 注册表（build 时重置）
  let crosswalkBoxes = []; // R15 斑马带 OBB 注册表（导流过滤扩斑马带）

  /** 创建与主路面无缝同质的沥青材质（带世界米制纹理/法线贴图 + DoubleSide + 紧凑 polygonOffset） */
  function _makeAsphaltMat(colorHex, offsetFactor = -1) {
    const mat = new THREE.MeshStandardMaterial({
      color: colorHex,
      map: getAsphaltTexture(),
      normalMap: getAsphaltNormalTexture(),
      normalScale: new THREE.Vector2(0.22, 0.22), // R12 与主路同口径（旧 0.4 令 fillet/补丁法线更糙、三角轮廓可辨）
      roughness: 0.88,
      metalness: 0.02,
      side: THREE.DoubleSide,
      polygonOffset: true,
      polygonOffsetFactor: offsetFactor,
      polygonOffsetUnits: offsetFactor * 2,
    });
    // R16 路口补丁无车道方向（转向区），只叠大尺度极低
    // 对比随机明暗（26m tile），与主路轮迹同明度、无 wisps
    applyWorldDetail(mat, makeWearTexture(true), { tileM: 26, strength: 0.55, tone: 0.74 }); // tone 与主路基调一致
    mat.userData = { ownedByConnector: true };
    return mat;
  }

  /** 创建防 z-fight 路面标线材质（紧凑负偏移，避免遮挡上方规划轨迹与感知层） */
  function _makeMarkMat(colorHex, wearStrength = 0.55, wearTileM = 2.5, desat = 0, tone = 1) {
    const mat = new THREE.MeshStandardMaterial({
      color: colorHex,
      roughness: 0.85,
      metalness: 0.0,
      // transparent：标线进透明 pass 并靠 renderOrder(3/4) 排在
      // 路口补丁(2)之后绘制；否则补丁 alpha=1 内芯后绘盖住导流虚线
      // （标线 depthWrite=false 不写深度，补丁深度测试挡不住）
      transparent: true,
      depthWrite: false,
      polygonOffset: true,
      polygonOffsetFactor: -2.5,
      polygonOffsetUnits: -5,
    });
    /* R11 tone 明度乘子走 shader：斑马 token 近白、desat 对
     * 近白无效（灰度≈原色）前景仍纯白；tone 压明度才是真源
     * 修复，且 material.color 保持 token 精确值（junction
     * 测试按色值识别斑马条纹，乘 color 会打挂识别）。 */
    applyWorldDetail(mat, makeWearTexture(), { tileM: wearTileM, strength: wearStrength, desat, tone });
    mat.userData = { ownedByConnector: true };
    return mat;
  }

  /** 清空连接件 */
  function clear() {
    // 自有沥青/标线/桥墩盖梁材质与几何释放；共享几何（getBox/getCylinder）
    // 与共享材质跳过；InstancedMesh 实例缓冲必释放
    disposeOwned(group);
    while (group.children.length) group.remove(group.children[0]);
    built = false;
  }

  /** 主构建入口：扫描 edges，自动派生连接件 */
  function build(roadNetwork, opts = null) {
    clear();
    waitingBoxes = [];
    crosswalkBoxes = [];
    if (!roadNetwork || !roadNetwork.edges) return;

    const edges = roadNetwork.edges;
    /* fork/merge 转向记录：优先 map_junctions（map.json 原样透传），
     * 其次 junctions（map_compiler 生成）。两者都是 fork 契约格式。 */
    const junctions = roadNetwork.map_junctions || roadNetwork.junctions || [];

    // 拓扑（单一事实源）：路口中心 / edge↔路口映射，供 LaneTaper 邻接与
    // JunctionPatch 共用。须先于 1. LaneTaper 计算（旧实现依赖 id 连续，现用拓扑）。
    const topo = getTopology(roadNetwork);
    const centers = topo ? topo.centers : [];
    const byId = topo ? topo.byId : new Map();

    // ── 1. LaneTaper：相邻共线延续 edge 车道数/宽度不同 ──
    // 统一基于 TopologyModel 的 RoadAxis 居中 arm.pts 与 arm.hw，并强制共线门限（dot≥0.75），
    // 既兼容非连续 id 与反向数字化双幅连接段，又杜绝急折角/反向边法线翻转扎出黑色尖刺。
    if (topo && centers.length) {
      for (let ci = 0; ci < centers.length; ci++) {
        const c = centers[ci];
        const arms = topo.armsOfJunction(ci);
        if (!arms || arms.length < 2) continue;
        const pairs = [];
        if (arms.length === 2) {
          pairs.push([arms[0], arms[1]]);
        } else {
          for (let i = 0; i < arms.length; i++) {
            if (!arms[i].fromEnd) continue;
            for (let j = 0; j < arms.length; j++) {
              if (i === j || arms[j].fromEnd) continue;
              pairs.push([arms[i], arms[j]]);
            }
          }
        }
        for (const [armB, armA] of pairs) {
          if (!armB || !armA || isTunnelEdge(armB.edge) || isTunnelEdge(armA.edge)) continue;
          const hB = armB.hw || ((armB.edge.lanes || DEFAULT_LANES) * strictLaneWidth(armB.edge) * 0.5); // R19 严格口径同几何层
          const hA = armA.hw || ((armA.edge.lanes || DEFAULT_LANES) * strictLaneWidth(armA.edge) * 0.5);
          if (Math.abs(hA - hB) < 0.08) continue;
          _buildLaneTaper(armB, armA, hB, hA, c);
        }
      }
    }

    // ── 2b. 交叉口路面补齐：在每个检测到的路口中心铺一块**真实路口多边形**
    //  沥青路面（比路宽大一点，覆盖四向收口后的缺口）+ 四个方向斑马线。
    //  laneData 供 connectingRoads 解析内部 connector → 真实 edge 的转向路径。 ──
    _buildJunctionPatch(topo, centers, junctions, roadNetwork.lane_data || null, roadNetwork);

    // ── 2c. 转向连接曲线已删除（2026-08-15，P1 渠化替代）：旧实现按 fork turn 画
    //  彩色 ribbon，但 incoming_road 是 base 路名、byId 键是分段 edge id，键型
    //  不匹配导致其从未渲染过任何东西（死代码）；正确的数据版 = 2b 内的
    //  转向引导虚线（connectingRoads 前缀匹配 + 二次贝塞尔导流线）。 ──

    // ── 3. 匝道过渡导流已统一由 RoadView.js 沿真实曲线生成，此处无需重复绘制 ──

    // ── 4. ViaductPier：高架（bridge/z>=1.5）edge 自适应多柱桥墩与盖梁收集 ──
    const pierInstances = [];
    const capInstances = [];
    const authPiers = (opts && opts.worldLayout && Array.isArray(opts.worldLayout.piers))
      ? opts.worldLayout.piers
      : null;
    if (authPiers) {
      /* 权威 piers 不带 deck_half_width 时（旧 layout），按最近高架边
       * 半宽推箱梁底高程：盖梁必须落在梁底之下，否则整根盖梁+支座
       * 被箱梁吞掉、墩顶与梁体视觉脱节（2026-12-21 截图实测）。 */
      const elevAxes = [];
      for (const edge of edges) {
        const nodes = Array.isArray(edge.nodes) ? edge.nodes : [];
        const maxZ = nodes.reduce(
          (m, n) => Math.max(m, Array.isArray(n) ? (n[2] || 0) : (n.z || 0)), 0);
        if (!edge.bridge && maxZ < 1.5) continue;
        const axis = computeEdgeAxis(edge, roadNetwork.lane_data);
        if (axis && axis.ok && axis.spine.length >= 2) elevAxes.push(axis);
      }
      const nearestDeckHw = (tx, tz) => {
        let best = Infinity, hw = 0;
        for (const axis of elevAxes) {
          const sp = axis.spine;
          const stride = Math.max(1, Math.floor(sp.length / 24));
          for (let i = 0; i < sp.length; i += stride) {
            const d = Math.hypot(sp[i].px - tx, sp[i].pz - tz);
            if (d < best) { best = d; hw = axis.halfWidth; }
          }
        }
        return best < 40 ? hw : 0;
      };
      for (const pr of authPiers) {
        const zGround = pr.z_ground || 0;
        /* 尺寸全部走 BridgeDims 同一真相源（与 RoadView 箱梁截面同源）：
         * z_top 约定 = 桥面高程 - 0.45，梁底 = 桥面 - deckDepth；
         * 支座+垫石栈高 0.25 贴梁底，盖梁顶在其下——盖梁不再被
         * 箱梁吞、也不从斜腹板穿出。旧 layout 的 cap_h/cap_w/radius
         * 是玩具比例（0.85/1.5/0.55），有 deck_half_width 时一律
         * 以真实尺寸覆盖；无半宽信息才回退记录值。 */
        const zTopRaw = (pr.z_top != null ? pr.z_top : 6.5);
        const [pcx, , pcz] = worldToThree(pr.x || 0, pr.y || 0, zGround);
        const deckHw = Number(pr.deck_half_width) > 0
          ? Number(pr.deck_half_width) : nearestDeckHw(pcx, pcz);
        const dims = deckHw > 0 ? bridgeDims(deckHw) : null;
        const pd = deckHw > 0 ? pierDims(deckHw) : null;
        const beamBottom = dims ? zTopRaw + 0.45 - dims.deckDepth : zTopRaw;
        const capH = pd ? pd.capH : (pr.cap_h || 1.25);
        const capW = pd ? pd.capW : (pr.cap_w || 1.8);
        const columns = (pr.columns || 1) >= 2 ? 2 : 1;
        const colOff = pr.col_offset || (pd ? pd.colOffset : 5.0);
        let capLen = pd ? pd.capLen : (pr.cap_len || 6.0);
        /* 门式墩柱在桥面投影外时盖梁必须够到柱顶（盖梁顶在梁底下
         * 0.25m，横穿箱梁下方不穿腹板）。 */
        if (columns >= 2) capLen = Math.max(capLen, colOff * 2 + 1.8);
        const dia = pd ? pd.columnDia : Math.max(1.1, (pr.radius || 0.55) * 2);
        /* 墩柱顶入盖梁底 0.15m 嵌固，不再捅进箱梁 */
        const h = Math.max(0.5, beamBottom - BEARING_STACK_H - capH + 0.15 - zGround);
        const heading = pr.heading || 0;
        const [fx, fy] = forwardENU(heading);
        const lx = -fy, ly = fx;
        const [cx, , cz] = worldToThree(pr.x || 0, pr.y || 0, zGround);
        /* 排水立管方向：墩侧横向（ENU 左向量 → THREE (lx,-ly)） */
        const pipeDir = { x: lx, z: -ly };
        if (columns >= 2) {
          for (const side of [-1, 1]) {
            const [px, , pz] = worldToThree((pr.x || 0) + lx * side * colOff, (pr.y || 0) + ly * side * colOff, zGround);
            pierInstances.push({ tx: px, tz: pz, baseY: zGround, h, dia, pipeDir });
          }
        } else {
          pierInstances.push({ tx: cx, tz: cz, baseY: zGround, h, dia, pipeDir, single: true });
        }
        capInstances.push({
          tx: cx,
          ty: beamBottom - 0.5 * capH,
          tz: cz,
          len: capLen,
          h: capH,
          w: capW,
          bearingOff: columns >= 2 ? colOff : capLen * 0.30,
          rotY: directionToRotationY(lx, -ly),
        });
      }
    } else {
      /* 下层地面车道段（墩位避让用）：墩不能落在下层行车道内
       * （BeamNG/RoadMaker 布墩原则），收集时命中则沿桥向挪位。 */
      const groundSegs = [];
      for (const edge of edges) {
        const nodes = Array.isArray(edge.nodes) ? edge.nodes : [];
        if (nodes.length < 2 || isGarageOrRampEdge(edge) || isTunnelEdge(edge)) continue;
        const maxZ = nodes.reduce((m, n) => Math.max(m, Array.isArray(n) ? (n[2] || 0) : (n.z || 0)), 0);
        if (edge.bridge || maxZ >= 1.5) continue;
        const hw = ((Number(edge.lanes) || 2) * 3.5) / 2 + 0.8;
        for (let i = 0; i < nodes.length - 1; i++) {
          const a = Array.isArray(nodes[i]) ? nodes[i] : [nodes[i].x || 0, nodes[i].y || 0];
          const b = Array.isArray(nodes[i + 1]) ? nodes[i + 1] : [nodes[i + 1].x || 0, nodes[i + 1].y || 0];
          groundSegs.push({ ax: a[0], ay: a[1], bx: b[0], by: b[1], hw });
        }
      }
      for (const edge of edges) {
        const nodes = Array.isArray(edge.nodes) ? edge.nodes : [];
        const maxZ = nodes.reduce((m, n) => Math.max(m, Array.isArray(n) ? (n[2] || 0) : (n.z || 0)), 0);
        if (!edge.bridge && maxZ < 1.5) continue;
        _collectViaductPiers(edge, pierInstances, capInstances, roadNetwork.lane_data, groundSegs);
      }
    }
    /* 桥墩（2026-12-22 真实比例）：等径微锥墩柱（主线 Ø1.6/匝道
     * Ø1.3，旧锥台上口仅 Ø0.85 像筷子）+ 墩顶喇叭口（独柱花瓶墩
     * 放大、双柱微放）+ 承台（厚 2.5 大半埋地，露出约 0.55m）+
     * 盖梁 + 支座/垫石分开 + 沿墩排水立管 Ø160，全部 InstancedMesh。 */
    if (pierInstances.length > 0) {
      const pierGeo = getCylinder(0.47, 0.50, 1, 16);   // 单位直径微锥柱
      const pierMat = applyWorldDetail(
        new THREE.MeshStandardMaterial({ color: PIER_COLOR, roughness: 0.9, metalness: 0 }),
        makeConcreteTexture(), { tileM: 4, strength: 0.75 });
      const pierMesh = new THREE.InstancedMesh(pierGeo, pierMat, pierInstances.length);
      pierMesh.name = 'viaduct-pier';
      const flareMesh = new THREE.InstancedMesh(
        getCylinder(0.62, 0.48, 1, 16), pierMat, pierInstances.length);
      flareMesh.name = 'pier-flare';
      const footingMesh = new THREE.InstancedMesh(
        getBox(1, 1, 1), pierMat, pierInstances.length);
      footingMesh.name = 'pier-footing';
      const pipeMesh = new THREE.InstancedMesh(
        getCylinder(0.08, 0.08, 1, 8),
        getStdMaterial(SCENE.pierPipe, 0.5, 0.55), pierInstances.length);
      pipeMesh.name = 'pier-drainpipe';
      const dummy = new THREE.Object3D();
      pierInstances.forEach((p, i) => {
        const baseY = p.baseY || 0;
        const dia = p.dia || 1.4;
        const shaftR = dia * 0.5;
        dummy.rotation.set(0, 0, 0);
        dummy.position.set(p.tx, baseY + p.h / 2, p.tz);
        dummy.scale.set(dia, p.h, dia);
        dummy.updateMatrix();
        pierMesh.setMatrixAt(i, dummy.matrix);
        /* 墩顶喇叭口：独柱花瓶墩顶放大到 1.45×柱径承托锤头盖梁，
         * 双柱只微放 1.12×；高 0.9m，顶贴盖梁底。 */
        const flareScale = dia * (p.single ? 1.45 : 1.12);
        dummy.position.set(p.tx, baseY + p.h - 0.35, p.tz);
        dummy.scale.set(flareScale, 0.9, flareScale);
        dummy.updateMatrix();
        flareMesh.setMatrixAt(i, dummy.matrix);
        /* 承台：平面比柱径大 1.5m，露出地面约 0.55m（余下埋地） */
        dummy.position.set(p.tx, baseY + 0.18, p.tz);
        dummy.scale.set(dia + 1.5, 0.75, dia + 1.5);
        dummy.updateMatrix();
        footingMesh.setMatrixAt(i, dummy.matrix);
        /* 排水立管 Ø160：贴墩身横向侧，桥面雨水沿墩落地 */
        const pd = p.pipeDir || { x: 1, z: 0 };
        const pdl = Math.hypot(pd.x, pd.z) || 1;
        dummy.position.set(
          p.tx + (pd.x / pdl) * (shaftR + 0.10),
          baseY + p.h / 2,
          p.tz + (pd.z / pdl) * (shaftR + 0.10));
        dummy.scale.set(1, p.h, 1);
        dummy.updateMatrix();
        pipeMesh.setMatrixAt(i, dummy.matrix);
      });
      for (const m of [pierMesh, flareMesh, footingMesh, pipeMesh]) {
        m.instanceMatrix.needsUpdate = true;
        m.frustumCulled = true;
        group.add(m);
      }
    }
    if (capInstances.length > 0) {
      const capGeo = makeHammerheadCapGeo();
      const capMat = applyWorldDetail(
        new THREE.MeshStandardMaterial({ color: PIER_COLOR, roughness: 0.92, metalness: 0 }),
        makeConcreteTexture(), { tileM: 4, strength: 0.7 });
      const capMesh = new THREE.InstancedMesh(capGeo, capMat, capInstances.length);
      capMesh.name = 'viaduct-pier-cap';
      const bearingMesh = new THREE.InstancedMesh(
        getBox(1, 1, 1), getStdMaterial(SCENE.pierBearing, 0.55, 0.5), capInstances.length * 2);
      bearingMesh.name = 'pier-bearing';
      const padMesh = new THREE.InstancedMesh(
        getBox(1, 1, 1), capMat, capInstances.length * 2);
      padMesh.name = 'pier-pad';
      const dummyCap = new THREE.Object3D();
      capInstances.forEach((c, i) => {
        /* 盖梁顶 = 梁底 - 支座栈高 0.25（ty 为梁底下半盖梁高处） */
        dummyCap.position.set(c.tx, c.ty - BEARING_STACK_H, c.tz);
        dummyCap.rotation.set(0, c.rotY, 0);
        dummyCap.scale.set(c.len, c.h, c.w);
        dummyCap.updateMatrix();
        capMesh.setMatrixAt(i, dummyCap.matrix);
        const dirX = Math.cos(c.rotY), dirZ = -Math.sin(c.rotY); // exempt: 实例 rotY 还原盖梁长轴方向，非道路放置偏移
        const beamBottomY = c.ty + c.h / 2;
        for (let k = 0; k < 2; k++) {
          const off = (k === 0 ? -1 : 1) * (c.bearingOff || c.len * 0.30);
          /* 垫石（混凝土，0.78×0.13×0.78）坐在盖梁顶 */
          dummyCap.position.set(
            c.tx + dirX * off, beamBottomY - BEARING_STACK_H + 0.065, c.tz + dirZ * off);
          dummyCap.rotation.set(0, c.rotY, 0);
          dummyCap.scale.set(0.78, 0.13, 0.78);
          dummyCap.updateMatrix();
          padMesh.setMatrixAt(i * 2 + k, dummyCap.matrix);
          /* 盆式支座（钢，平面 0.58×0.58、高 0.12）顶贴梁底 */
          dummyCap.position.set(
            c.tx + dirX * off, beamBottomY - 0.06, c.tz + dirZ * off);
          dummyCap.scale.set(0.58, 0.12, 0.58);
          dummyCap.updateMatrix();
          bearingMesh.setMatrixAt(i * 2 + k, dummyCap.matrix);
        }
      });
      for (const m of [capMesh, bearingMesh, padMesh]) {
        m.instanceMatrix.needsUpdate = true;
        m.frustumCulled = true;
        group.add(m);
      }
    }

    // ── 4b. BridgeRamp：桥隧端点坡道渐变过渡（消除 6m 悬崖） ──
    const rampGeos = [];
    for (const edge of edges) {
      if (isGarageOrRampEdge(edge)) continue;
      const nodes = Array.isArray(edge.nodes) ? edge.nodes : [];
      const maxZ = nodes.reduce((m, n) => Math.max(m, Array.isArray(n) ? (n[2] || 0) : (n.z || 0)), 0);
      if (!edge.bridge && !isTunnelEdge(edge) && maxZ < 1.5) continue;
      _collectBridgeRamps(edge, rampGeos, roadNetwork.lane_data);
    }
    if (rampGeos.length > 0) {
      const mergedRampGeo = mergeGeometries(rampGeos);
      if (mergedRampGeo) {
        const rampMat = _makeAsphaltMat(TAPER_COLOR, -1);
        const rampMesh = new THREE.Mesh(mergedRampGeo, rampMat);
        rampMesh.receiveShadow = true;
        rampMesh.frustumCulled = true;
        group.add(rampMesh);
      }
      for (const g of rampGeos) g.dispose();
    }

    // ── 5. BarrierEndCap：只在**真断头端点**（孤端）放防撞桶 ──
    const endpointLocs = [];
    for (const e of edges) {
      if (!Array.isArray(e.nodes) || e.nodes.length < 2) continue;
      const ns = e.nodes.map((n) =>
        Array.isArray(n) ? n : [n.x || 0, n.y || 0, n.z || 0]);
      const [sx, , sz] = worldToThree(ns[0][0] || 0, ns[0][1] || 0, ns[0][2] || 0);
      const [ex, , ez] = worldToThree(
        ns[ns.length - 1][0] || 0, ns[ns.length - 1][1] || 0, ns[ns.length - 1][2] || 0);
      endpointLocs.push({ x: sx, z: sz, id: String(e.id) });
      endpointLocs.push({ x: ex, z: ez, id: String(e.id) });
    }
    const EP_CELL = 8;
    const endpointGrid = new Map();
    for (const ep of endpointLocs) {
      const k = `${Math.floor(ep.x / EP_CELL)},${Math.floor(ep.z / EP_CELL)}`;
      let bucket = endpointGrid.get(k);
      if (!bucket) { bucket = []; endpointGrid.set(k, bucket); }
      bucket.push(ep);
    }
    const barrelLocs = [];
    for (const edge of edges) {
      if (edge.type === 'ramp_curve' || edge.type === 'intersection' || isGarageOrRampEdge(edge)) continue;
      _collectBarrierEndCaps(edge, byId, endpointLocs, endpointGrid, EP_CELL, barrelLocs);
    }
    if (barrelLocs.length > 0) {
      const redGeo = getCylinder(0.3, 0.35, 0.4);
      const redMat = getStdMaterial(BARREL_RED, 0.6, 0.1);
      const redMesh = new THREE.InstancedMesh(redGeo, redMat, barrelLocs.length);
      const dummyRed = new THREE.Object3D();
      barrelLocs.forEach((loc, i) => {
        dummyRed.position.set(loc.x, 0.3, loc.z);
        dummyRed.updateMatrix();
        redMesh.setMatrixAt(i, dummyRed.matrix);
      });
      redMesh.instanceMatrix.needsUpdate = true;
      redMesh.frustumCulled = true;
      group.add(redMesh);

      const whiteGeo = getCylinder(0.3, 0.3, 0.3);
      const whiteMat = getStdMaterial(BARREL_WHITE, 0.6, 0.1);
      const whiteMesh = new THREE.InstancedMesh(whiteGeo, whiteMat, barrelLocs.length);
      const dummyWhite = new THREE.Object3D();
      barrelLocs.forEach((loc, i) => {
        dummyWhite.position.set(loc.x, 0.75, loc.z);
        dummyWhite.updateMatrix();
        whiteMesh.setMatrixAt(i, dummyWhite.matrix);
      });
      whiteMesh.instanceMatrix.needsUpdate = true;
      whiteMesh.frustumCulled = true;
      group.add(whiteMesh);
    }

    built = true;
  }

  /** 1. LaneTaper：锥形过渡路面
   *  基于 RoadAxis 居中后的 armB→armA 接缝生成共线渐变梯形（半宽 hB → hA），
   *  仅在两臂走廊前向夹角 <41°（dot≥0.75）时铺设，彻底消除反向边法线翻转导致的侧向黑刺。 */
  function _buildLaneTaper(armB, armA, hB, hA, center) {
    if (!armB.pts || armB.pts.length < 2 || !armA.pts || armA.pts.length < 2) return;
    const wB = walkFromJunction(armB.pts, armB.fromEnd, center.x, center.z, 2.5);
    const wA = walkFromJunction(armA.pts, armA.fromEnd, center.x, center.z, 2.5);
    // armB 进入路口的走廊方向 = -wB；armA 驶离路口的走廊方向 = +wA
    const inX = -wB.ux, inZ = -wB.uz;
    const outX = wA.ux, outZ = wA.uz;
    const alignDot = inX * outX + inZ * outZ;
    if (alignDot < 0.75) return;

    let dirx = inX + outX;
    let dirz = inZ + outZ;
    const dl = Math.hypot(dirx, dirz);
    if (dl < 1e-4) return;
    dirx /= dl;
    dirz /= dl;

    const epB = armB.pts[armB.fromEnd ? armB.pts.length - 1 : 0];
    const epA = armA.pts[armA.fromEnd ? armA.pts.length - 1 : 0];
    if (Math.hypot(epB.x - epA.x, epB.z - epA.z) > 6.0) return;
    const yBase = (Number(center.py) || 0) + 0.104;

    const taperLen = 5.0;
    const [nx, nz] = tangentToNormal(dirx, dirz);
    // 仅在窄臂侧向内铺设渐变段（宽臂端锚定于交界点 ep，窄臂端沿窄臂退 taperLen），绝不超出宽臂或窄臂包络半毫
    const bIsNarrow = hB < hA;
    const pBx = bIsNarrow ? epB.x + wB.ux * taperLen : epB.x;
    const pBz = bIsNarrow ? epB.z + wB.uz * taperLen : epB.z;
    const pAx = bIsNarrow ? epA.x : epA.x + wA.ux * taperLen;
    const pAz = bIsNarrow ? epA.z : epA.z + wA.uz * taperLen;
    const invTile = 1 / ASPHALT_TILE_M;
    const x0 = pBx + nx * hB, z0 = pBz + nz * hB;
    const x1 = pBx - nx * hB, z1 = pBz - nz * hB;
    const x2 = pAx + nx * hA, z2 = pAz + nz * hA;
    const x3 = pAx - nx * hA, z3 = pAz - nz * hA;
    const positions = [
      x0, yBase, z0,
      x1, yBase, z1,
      x2, yBase, z2,
      x3, yBase, z3,
    ];
    const uvs = [
      x0 * invTile, z0 * invTile,
      x1 * invTile, z1 * invTile,
      x2 * invTile, z2 * invTile,
      x3 * invTile, z3 * invTile,
    ];
    const indices = [0, 2, 1, 1, 2, 3];
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    const mat = _makeAsphaltMat(TAPER_COLOR, -1);
    const mesh = new THREE.Mesh(geo, mat);
    mesh.receiveShadow = true;
    group.add(mesh);
  }

  /** 2b. 交叉口路面补齐：在每个检测到的路口中心铺一块**真实路口多边形**。
   *  拓扑（centers/arms/折线点）来自 TopologyModel 单一事实源；
   *  标线用 walkFromJunction 径向出圈取位置与局部切线（曲路贴弯）；
   *  polygon 裁进车行道走廊并集（R5）+ 内缩羽化环；转向导流线用 junctionData 的 turn。 */
  /* fork 索引（消 connectingRoads 的 O(J×F)）：郑东 12027 fork × 11763 路口
   * 全遍历 = 1.4 亿次 fromIndices。预建 Map<key, [forkIdx]>，
   * key ∈ {incoming, incoming+'_', altId, altId+'_'}；查询时按 arm.edgeId
   * 的下划线前缀族查候选，只对候选跑 fromIndices（前缀/fromEnd 语义不变）。 */
  const buildForkIndex = (junctionDataArr) => {
    const idx = new Map();
    junctionDataArr.forEach((f, fi) => {
      if (!f || f.type !== 'fork') return;
      const id = String(f.incoming_road || '');
      if (!id) return;
      const isRev = id.startsWith('road_r');
      const altId = isRev ? id.replace('road_r', 'road_') : id;
      for (const key of [id, id + '_', altId, altId + '_']) {
        let arr = idx.get(key);
        if (!arr) { arr = []; idx.set(key, arr); }
        arr.push(fi);
      }
    });
    return idx;
  };
  /** arm.edgeId 的下划线前缀族 + altId（road_r→road_）前缀族 */
  const edgePrefixKeys = (edgeId) => {
    const keys = new Set();
    const add = (s) => {
      if (!s) return;
      const parts = s.split('_');
      let cur = '';
      for (let i = 0; i < parts.length; i++) {
        cur = cur ? cur + '_' + parts[i] : parts[i];
        keys.add(cur);
      }
    };
    add(edgeId);
    if (edgeId && edgeId.startsWith('road_r')) add(edgeId.replace('road_r', 'road_'));
    return [...keys];
  };

  /** 判断路口臂 a 是否有驶向本路口 ci 的来车流：
   *  单向道（oneway=true）且起于本路口向外驶离（fromEnd=false，且无反向车道）为纯驶离出口臂，
   *  绝不参与 incoming 归属，也绝不绘制出口停止线与逆向地面导向箭头。 */
  function armHasApproachingTraffic(a, laneData) {
    if (!a || !a.edge) return true;
    const isOneWay = a.edge.oneway === true;
    const eName = a.edge.name != null ? String(a.edge.name) : '';
    const lanes = laneData && ((eName && laneData[eName]) || laneData[a.edgeId]);
    if (Array.isArray(lanes) && lanes.length > 0) {
      const hasFwd = lanes.some((l) => Number(l.direction || 0) >= 0);
      const hasRev = lanes.some((l) => Number(l.direction || 0) < 0);
      return (a.fromEnd && hasFwd) || (!a.fromEnd && hasRev);
    }
    if (isOneWay) return Boolean(a.fromEnd);
    return true;
  }

  function armHasExitingTraffic(a, laneData) {
    if (!a || !a.edge) return true;
    const isOneWay = a.edge.oneway === true;
    const eName = a.edge.name != null ? String(a.edge.name) : '';
    const lanes = laneData && ((eName && laneData[eName]) || laneData[a.edgeId]);
    if (Array.isArray(lanes) && lanes.length > 0) {
      const hasFwd = lanes.some((l) => Number(l.direction || 0) >= 0);
      const hasRev = lanes.some((l) => Number(l.direction || 0) < 0);
      return (!a.fromEnd && hasFwd) || (a.fromEnd && hasRev);
    }
    if (isOneWay) return !a.fromEnd;
    return true;
  }

  function armPolylineLength(pts) {
    if (!Array.isArray(pts) || pts.length < 2) return 0;
    let total = 0;
    for (let i = 1; i < pts.length; i++) {
      total += Math.hypot(pts[i].x - pts[i - 1].x, pts[i].z - pts[i - 1].z);
    }
    return total;
  }

  function pointNearArmAsphalt(px, pz, arm) {
    if (!arm || !Array.isArray(arm.pts) || arm.pts.length < 2) return false;
    const hw = (arm.hw || 3.5) + 0.6;
    const hw2 = hw * hw;
    const pts = arm.pts;
    for (let i = 1; i < pts.length; i++) {
      const ax = pts[i - 1].x, az = pts[i - 1].z;
      const bx = pts[i].x, bz = pts[i].z;
      const dx = bx - ax, dz = bz - az;
      const len2 = dx * dx + dz * dz || 1e-9;
      const t = Math.max(0, Math.min(1, ((px - ax) * dx + (pz - az) * dz) / len2));
      const qx = ax + dx * t, qz = az + dz * t;
      if ((px - qx) * (px - qx) + (pz - qz) * (pz - qz) <= hw2) return true;
    }
    return false;
  }

  /** 判断路口是否真正存在横向相交支路（最大两臂正弦夹角 ≥ sin(22°)≈0.38）：
   *  双幅主干道在路段中途按车道变化切分并被合并成 4 臂共线节点时，所有臂均沿同一走廊（无横交道路），
   *  此类共线分幅接缝只铺沥青补片，绝不在路中重复刷人行横道和停止线。 */
  function hasCrossStreetAngle(arms, center) {
    if (!arms || arms.length < 3) return false;
    const dirs = [];
    for (const a of arms) {
      if (!a || !a.pts || a.pts.length < 2) continue;
      const w = walkFromJunction(a.pts, a.fromEnd, center.x, center.z, 3.0);
      dirs.push(w);
    }
    for (let i = 0; i < dirs.length; i++) {
      for (let j = i + 1; j < dirs.length; j++) {
        const cross = Math.abs(dirs[i].ux * dirs[j].uz - dirs[i].uz * dirs[j].ux);
        if (cross >= 0.38) return true;
      }
    }
    return false;
  }

  function _buildJunctionPatch(topo, centers, junctionData, laneData, roadNetwork = null) {
    if (!topo || !centers.length) return;

    const forkIndex = buildForkIndex(junctionData);

    // 超大图（>1500 路口）亚米级路口标线按焦点 900m 裁剪，避免远端不可见斑马线消耗数百万 InstancedMesh 三角面
    let hasFocus = false, focusX = 0, focusZ = 0;
    if (centers.length > 1500 && roadNetwork) {
      if (Number.isFinite(roadNetwork.focus_x) && Number.isFinite(roadNetwork.focus_y)) {
        const [fx, , fz] = worldToThree(roadNetwork.focus_x, roadNetwork.focus_y, 0);
        focusX = fx; focusZ = fz; hasFocus = true;
      } else if (Array.isArray(roadNetwork.buildings) && roadNetwork.buildings.length > 0) {
        let sx = 0, sy = 0, cnt = 0;
        for (const b of roadNetwork.buildings) {
          const fp = Array.isArray(b.footprint) && b.footprint.length ? b.footprint[0] : null;
          if (fp) { sx += Number(fp[0]) || 0; sy += Number(fp[1]) || 0; cnt++; }
        }
        if (cnt > 0) {
          const [fx, , fz] = worldToThree(sx / cnt, sy / cnt, 0);
          focusX = fx; focusZ = fz; hasFocus = true;
        }
      }
    }

    // 路口多边形（小图合并单 mesh，>400 路口按 1000m 瓦片分桶支持视锥剔除）
    const useTiledPatches = centers.length > 400;
    const PATCH_TILE_M = 1000;
    const patchBuckets = new Map();
    const getPatchBucket = (cx, cz) => {
      const key = useTiledPatches
        ? `${Math.floor(cx / PATCH_TILE_M)}:${Math.floor(cz / PATCH_TILE_M)}`
        : 'all';
      let b = patchBuckets.get(key);
      if (!b) {
        b = { pos: [], uvs: [], cols: [], idx: [] };
        patchBuckets.set(key, b);
      }
      return b;
    };
    const invTile = 1 / ASPHALT_TILE_M;
    const crossInstances = [];    // {x, z, rotY, len, w}
    const stopInstances = [];     // {x, z, rotY, len, w}
    const guideInstances = [];    // {x, z, rotY, len, w} 转向引导虚线
    const arrowInstances = [];    // {x, z, rotY, len, w} 地面导向箭头与人行预告菱形
    // R19 路口沥青 underlay：权威图臂 ribbon 与走廊裁剪补丁
    // 之间留三角缺口，地面绿楔穿出沥青（auth chase 车左前方
    // 探针证：隐藏地面楔消失）。underlay 为路口多边形内缩
    // 扇面、y=0.055（路面 0.10/人行道 0.09/路肩 0.08 之下，
    // 土草带 0.03/地面之上）、顶点 alpha 中心 1→缘 0 羽化，
    // 只在覆盖缺口处可见，角部草地靠羽化+内缩不读作黑盘
    const underlayBuckets = new Map();
    const getUnderlayBucket = (cx, cz) => {
      const key = useTiledPatches
        ? `${Math.floor(cx / PATCH_TILE_M)}:${Math.floor(cz / PATCH_TILE_M)}`
        : 'all';
      let b = underlayBuckets.get(key);
      if (!b) {
        b = { pos: [], uvs: [], cols: [], idx: [] };
        underlayBuckets.set(key, b);
      }
      return b;
    };
    const apronPos = [];          // R7 路口四角人行道铺装扇面（合并三角）
    const cornerCurbPos = [];     // R7 四角圆角路缘带（合并三角）
    const cornerFilletPos = [];   // R11 四角沥青转角 fillet（消月牙）
    const cornerFilletUv = [];    // R12 fillet 世界 UV（旧无 UV 恒定采样成暗三角）

    for (let ci = 0; ci < centers.length; ci++) {
      const c = centers[ci];
      const baseY = c.py || 0;   // 高架/隧道路口的标线随路面高程，不再钉在地面
      const arms = topo.armsOfJunction(ci);
      /* 段边界 vs 真实交叉口（郑东 OSM 大地图）：
       *  - 2 臂且两臂路口侧端点重合（<1.5m）→ SUMO 分段段边界，路面 ribbon
       *    贯穿已连续，画 patch 反而把路"切"成段段盖板 → 跳过
       *  - 2 臂但端点有 gap（≥1.5m）→ 同路两段没接上，需 patch 补空隙
       *  - ≥3 臂 → 真实交叉口，总是 patch */
      const isSegBoundary = arms.length === 2;
      if (isSegBoundary) {
        const p0 = arms[0].pts[arms[0].fromEnd ? arms[0].pts.length - 1 : 0];
        const p1 = arms[1].pts[arms[1].fromEnd ? arms[1].pts.length - 1 : 0];
        const segGap = Math.hypot(p0.x - p1.x, p0.z - p1.z);
        if (segGap < 1.5 || segGap > 10.0) continue;
      }
      if (arms.length < 2) continue;
      const exitR = c.clipRadius || c.radius;
      let smoothPoly = null;
      let junctionPts = null;
      {
        const pts = (c.poly && c.poly.length >= 3)
          ? c.poly.map((p) => ({ x: p.x, z: p.z }))
          : (() => {
            const raw = [];
            for (const a of arms) {
              const w = walkFromJunction(a.pts, a.fromEnd, c.x, c.z, exitR);
              const pxn = -w.uz, pzn = w.ux;
              raw.push({ x: w.x + pxn * a.hw, z: w.z + pzn * a.hw });
              raw.push({ x: w.x - pxn * a.hw, z: w.z - pzn * a.hw });
            }
            raw.forEach((p) => { p.ang = Math.atan2(p.z - c.z, p.x - c.x); }); // exempt: 排序用，非 heading
            raw.sort((a, b) => a.ang - b.ang);
            return raw;
          })();
        /* R5 裁剪至车行道并集：旧版补丁多边形（含 Chaikin 圆角+
         * 1.4m 外扩羽化裙边）把四角象限的人行道/草地也盖上深色
         * 沥青，读作黑团外溢。现把多边形逐臂裁进该臂车行道走廊
         * （中心线±hw、纵向 -hw..exitR），并集即真实车行道；
         * 羽化带改为内缩环（外环 alpha 0 → 内环 alpha 1，带宽
         * ~1.4m 全在路面内），四角零几何、零外溢。走廊重叠区
         * 同材质同世界纹理同色，alpha 叠加不产生色差。 */
        const clipHalfPlane = (poly, nx, nz, d) => {
          // 保留 (p-c)·n <= d 的部分（Sutherland–Hodgman）
          const out = [];
          for (let i = 0; i < poly.length; i++) {
            const p = poly[i], q = poly[(i + 1) % poly.length];
            const dp = (p.x - c.x) * nx + (p.z - c.z) * nz - d;
            const dq = (q.x - c.x) * nx + (q.z - c.z) * nz - d;
            if (dp <= 0) out.push(p);
            if ((dp < 0 && dq > 0) || (dp > 0 && dq < 0)) {
              const t = dp / (dp - dq);
              out.push({ x: p.x + (q.x - p.x) * t, z: p.z + (q.z - p.z) * t });
            }
          }
          return out;
        };
        const bucket = getPatchBucket(c.x, c.z);
        const pushVert = (p, alpha) => {
          bucket.pos.push(p.x, baseY + PATCH_Y, p.z);
          bucket.uvs.push(p.x * invTile, p.z * invTile);
          bucket.cols.push(1, 1, 1, alpha);
          return bucket.pos.length / 3 - 1;
        };
        const pushTri = (ia, ib, ic, a, b, cc) => {
          const ny = (b.z - a.z) * (cc.x - a.x) - (b.x - a.x) * (cc.z - a.z);
          if (ny >= 0) bucket.idx.push(ia, ib, ic);
          else bucket.idx.push(ia, ic, ib);
        };
        let anyPatch = false;
        for (const a of arms) {
          const w = walkFromJunction(a.pts, a.fromEnd, c.x, c.z, exitR);
          const dl = Math.hypot(w.ux, w.uz) || 1;
          const ux = w.ux / dl, uz = w.uz / dl;
          const pxn = -uz, pzn = ux;
          const hw = a.hw || 3.5;
          let poly = pts;
          poly = clipHalfPlane(poly, pxn, pzn, hw);
          poly = clipHalfPlane(poly, -pxn, -pzn, hw);
          poly = clipHalfPlane(poly, ux, uz, exitR + 0.01);
          poly = clipHalfPlane(poly, -ux, -uz, hw);
          if (poly.length < 3) continue;
          anyPatch = true;
          // 内缩羽化环：顶点向裁剪多边形质心内移 1.4m（不越质心）
          let gx = 0, gz = 0;
          for (const p of poly) { gx += p.x; gz += p.z; }
          gx /= poly.length; gz /= poly.length;
          const inner = poly.map((p) => {
            const dx = gx - p.x, dz = gz - p.z;
            const l = Math.hypot(dx, dz) || 1;
            const m = Math.min(1.4, l * 0.45);
            return { x: p.x + (dx / l) * m, z: p.z + (dz / l) * m };
          });
          const outerIdx = poly.map((p) => pushVert(p, 0));
          const innerIdx = inner.map((p) => pushVert(p, 1));
          for (let i = 0; i < poly.length; i++) {
            const j = (i + 1) % poly.length;
            pushTri(outerIdx[i], outerIdx[j], innerIdx[j], poly[i], poly[j], inner[j]);
            pushTri(outerIdx[i], innerIdx[j], innerIdx[i], poly[i], inner[j], inner[i]);
          }
          for (let i = 1; i < inner.length - 1; i++) {
            pushTri(innerIdx[0], innerIdx[i], innerIdx[i + 1],
              inner[0], inner[i], inner[i + 1]);
          }
        }
        smoothPoly = anyPatch ? pts : null;
        junctionPts = pts;
      }
      // R19 underlay 扇面（≥3 臂真实路口、近地面层级）
      if (junctionPts && junctionPts.length >= 3 && arms.length >= 3
          && Math.abs(baseY) < 0.6) {
        const ub = getUnderlayBucket(c.x, c.z);
        const pushU = (x, z, alpha) => {
          ub.pos.push(x, baseY + 0.055, z);
          ub.uvs.push(x * invTile, z * invTile);
          ub.cols.push(1, 1, 1, alpha);
          return ub.pos.length / 3 - 1;
        };
        // 双环 alpha：内环（0.68 缩放）alpha 0.95 近不透明盖
        // 缺口（单环线性渐变在缺口处 alpha~0.4 仍透绿），
        // 外环（0.88 缩放）alpha 0 羽化进角部草地/人行道
        const centerIdx = pushU(c.x, c.z, 1);
        const ring = (scale, alpha) => junctionPts.map((pt) => pushU(
          c.x + (pt.x - c.x) * scale, c.z + (pt.z - c.z) * scale, alpha));
        const innerIdx = ring(0.68, 0.95);
        const outerIdx = ring(0.88, 0);
        const tri = (ia, ib, ic, a, b, cc) => {
          const ny = (b.z - a.z) * (cc.x - a.x) - (b.x - a.x) * (cc.z - a.z);
          if (ny >= 0) ub.idx.push(ia, ib, ic);
          else ub.idx.push(ia, ic, ib);
        };
        const scaled = (scale) => junctionPts.map((pt) => ({
          x: c.x + (pt.x - c.x) * scale, z: c.z + (pt.z - c.z) * scale,
        }));
        const innerPts = scaled(0.68); const outerPts = scaled(0.88);
        for (let i = 0; i < junctionPts.length; i++) {
          const j = (i + 1) % junctionPts.length;
          tri(centerIdx, innerIdx[i], innerIdx[j], c, innerPts[i], innerPts[j]);
          tri(innerIdx[i], outerIdx[i], outerIdx[j], innerPts[i], outerPts[i], outerPts[j]);
          tri(innerIdx[i], outerIdx[j], innerIdx[j], innerPts[i], outerPts[j], innerPts[j]);
        }
      }

      // ── 斑马线 + 停止线 + 导向箭头 + 转向导流线（只给 ≥3 臂真实交叉口）──
      // 2 臂 gap 段边界只是补空隙，不是交叉口，不画行人/停止线/箭头。
      if (arms.length >= 3) {
      if (hasFocus && Math.hypot(c.x - focusX, c.z - focusZ) > 900) continue;
      const conns = connectingRoads(ci, arms, junctionData, laneData, forkIndex);
      const incomingIdx = new Set();
      for (const conn of conns) {
        if (conn.fromIdx != null) incomingIdx.add(conn.fromIdx);
      }
      /* OSM 大地图有 fork 契约：解析不出本路口转向时，禁止「全臂猜画」
       * （斑马铺满 + 按车道序号发明左右转箭头 = 复杂口白网）。
       * 无 fork 的合成/旧场景保持全臂兜底，零回归。 */
      const hasForkAuthority = Array.isArray(junctionData)
        && junctionData.some((j) => j && j.type === 'fork');
      const isCrossJunction = hasCrossStreetAngle(arms, c);
      const paintFurniture = isCrossJunction && (!hasForkAuthority || incomingIdx.size > 0);
      /* 立交/多路汇合：常规单点 ≥6 臂只保留停止线；双幅分离聚合十字路口（mergedFork，常为 6~8 单向分幅臂）放宽至 ≥9 臂。 */
      const tooComplex = c.mergedFork ? arms.length >= 9 : arms.length >= 6;
      const inOtherJunction = (wx, wz) =>
        topo && topo.nearOtherJunction ? topo.nearOtherJunction(ci, c.level, wx, wz, 0.5) : false;


      /* R9 锐角扇面重做（真实面积覆盖角部）：
       * R8 病根：锐角时两偏移线交点 vii 沿楔尖远移（30° 时 x≈29m），
       * 再把全部顶点径向钳到 maxR 圆上，扇面被压成贴圆弧的细条，
       * 面积≈0（0.69rad 实测 2.2m²），角部实际没铺；且 0.7 两侧
       * outPad/圆角/钳制三处跳变（0.69 maxR16.7/面积2.2 →
       * 0.71 maxR28.7/面积35.6）不连续。
       * R9 口径：扇面 = 扇区（两臂方向之间）∩ 两臂外缘半平面
       * （d_i ≤ hw_i+outPad）∩ 圆盘（半径 maxHw+9.7，24 半平面
       * 近似），Sutherland–Hodgman 半平面裁剪——裁剪保面积，
       * 不再顶点径向钳制。扇面 y=0.095 低于沥青 0.10、高于
       * 人行道 0.09：路面下不可见，角部缺口/人行道带上读作
       * 连续铺装，楔区真实覆盖面积 ≥5m²（单测采样入测）。
       * 连续性：outPad 与路缘圆角 r 随夹角 smoothstep 连续插值
       * （0.35→0.95rad：3.4→4.7m / 0.8→1.6m），圆盘钳制全角度
       * 同口径，0.69/0.71 两侧 maxR 与面积连续（单测入测）。
       * 0.35–0.39rad 口径明示：仍生成扇面（面积≥5m² 入测），
       * 不是静默漏铺；<0.35rad 视为汇流喉道不铺（两臂近共线，
       * 角部由两臂自身 ribbon 覆盖，单测 0.34rad 零扇面）；
       * >2.4rad 钝角扇区不铺（对侧臂扇区承担）。
       * 门控：两臂都 urban/OSM urban 才生成（armIsUrban）。 */
      // R9 扇面与 isCrossJunction 解耦：0.35–0.39rad 锐角汇流
      // cross<0.38 过不了十字门控，但角部扇面仍须生成（口径明示）
      if (!tooComplex && arms.length >= 3 && Math.abs(baseY) < 0.6) {
        const armDirs = arms.filter((a) => !isTunnelEdge(a.edge)).map((a) => {
          const w = walkFromJunction(a.pts, a.fromEnd, c.x, c.z, exitR);
          const dl = Math.hypot(w.ux, w.uz) || 1;
          return {
            ux: w.ux / dl, uz: w.uz / dl, hw: a.hw || 3.5,
            urban: armIsUrban(a.edge, laneData),
          };
        }).sort((a, b) => Math.atan2(a.uz, a.ux) - Math.atan2(b.uz, b.ux)); // exempt: 象限排序
        const lineIntersect = (a1, d1, a2, d2) => {
          const p1x = -a1.uz, p1z = a1.ux, p2x = -a2.uz, p2z = a2.ux;
          const s1 = Math.sign(p1x * a2.ux + p1z * a2.uz) || 1;
          const s2 = Math.sign(p2x * a1.ux + p2z * a1.uz) || 1;
          const q1x = c.x + p1x * s1 * d1, q1z = c.z + p1z * s1 * d1;
          const q2x = c.x + p2x * s2 * d2, q2z = c.z + p2z * s2 * d2;
          const det = a1.ux * (-a2.uz) - a1.uz * (-a2.ux);
          if (Math.abs(det) < 1e-6) return null;
          const tt = ((q2x - q1x) * (-a2.uz) - (q2z - q1z) * (-a2.ux)) / det;
          return { x: q1x + a1.ux * tt, z: q1z + a1.uz * tt };
        };
        const pushTriPos = (arr, a, b, cc, y) => {
          arr.push(a.x, y, a.z, b.x, y, b.z, cc.x, y, cc.z);
        };
        // 半平面裁剪：保留 dot(p-c, n) ≤ lim 的部分（保面积）
        const clipHalf = (poly, nx, nz, lim) => {
          const out = [];
          for (let i = 0; i < poly.length; i++) {
            const cur = poly[i], prv = poly[(i + poly.length - 1) % poly.length];
            const dc = (cur.x - c.x) * nx + (cur.z - c.z) * nz - lim;
            const dp = (prv.x - c.x) * nx + (prv.z - c.z) * nz - lim;
            if (dc <= 0) {
              if (dp > 0) {
                const t = dp / (dp - dc);
                out.push({ x: prv.x + (cur.x - prv.x) * t, z: prv.z + (cur.z - prv.z) * t });
              }
              out.push(cur);
            } else if (dp <= 0) {
              const t = dp / (dp - dc);
              out.push({ x: prv.x + (cur.x - prv.x) * t, z: prv.z + (cur.z - prv.z) * t });
            }
          }
          return out;
        };
        const clipDisk = (poly, radius) => {
          let out = poly;
          for (let k = 0; k < 24 && out.length; k++) {
            const a = (k / 24) * Math.PI * 2;
            out = clipHalf(out, Math.cos(a), Math.sin(a), radius); // exempt: 圆盘裁剪半平面法线，非道路放置偏移
          }
          return out;
        };
        const smooth01 = (t) => { const u = Math.max(0, Math.min(1, t)); return u * u * (3 - 2 * u); };
        for (let ai = 0; ai < armDirs.length; ai++) {
          const a1 = armDirs[ai];
          const a2 = armDirs[(ai + 1) % armDirs.length];
          if (!a1.urban || !a2.urban) continue; // R8 等级门控
          const dot = Math.max(-1, Math.min(1, a1.ux * a2.ux + a1.uz * a2.uz));
          const ang = Math.acos(dot);
          /* R10 锐角路缘零口径（记账明示）：<0.35rad 汇流喉道
           * 扇面与圆角路缘带同为零——此处 continue 在扇面/路缘
           * 两段生成之前，两者同门控不存在「有路缘无扇面」的
           * 孤带；>2.4rad 钝角同理（对侧扇区承担）。单测
           * 0.34rad 断言 apron 与 corner-curb 双零。 */
          if (ang < 0.35 || ang > 2.4) continue;
          // R9 连续参数：0.7 边界无跳变
          const blend = smooth01((ang - 0.35) / 0.6);
          const outPad = 3.4 + 1.3 * blend;
          const maxR = Math.max(a1.hw, a2.hw) + 9.7;
          // 朝向扇区内侧的法线（n1 指向 a2 侧、n2 指向 a1 侧）
          const n1 = { x: -a1.uz, z: a1.ux };
          if (n1.x * a2.ux + n1.z * a2.uz < 0) { n1.x = -n1.x; n1.z = -n1.z; }
          const n2 = { x: -a2.uz, z: a2.ux };
          if (n2.x * a1.ux + n2.z * a1.uz < 0) { n2.x = -n2.x; n2.z = -n2.z; }
          const S = maxR + 20;
          let poly = [
            { x: c.x - S, z: c.z - S }, { x: c.x + S, z: c.z - S },
            { x: c.x + S, z: c.z + S }, { x: c.x - S, z: c.z + S },
          ];
          poly = clipHalf(poly, n1.x, n1.z, a1.hw + outPad);
          poly = clipHalf(poly, n2.x, n2.z, a2.hw + outPad);
          // 扇区：cross(a1,p-c)≥0 且 cross(p-c,a2)≥0（armDirs 已 CCW 排序）
          poly = clipHalf(poly, a1.uz, -a1.ux, 0);
          poly = clipHalf(poly, -a2.uz, a2.ux, 0);
          poly = clipDisk(poly, maxR);
          if (poly.length < 3) continue;
          let gx = 0, gz = 0;
          for (const q of poly) { gx += q.x; gz += q.z; }
          const centroid = { x: gx / poly.length, z: gz / poly.length };
          for (let k = 0; k < poly.length; k++) {
            pushTriPos(apronPos, centroid, poly[k], poly[(k + 1) % poly.length], baseY + 0.095);
          }
          /* R11 四角圆弧路缘贴路面边缘 + 月牙消（真源）：
           * R10 路缘弧 r≈2.2 内缩在扇面里，弧与路面方角之间
           * 露出铺装月牙（扇面填满方角、弧只是一条线）。
           * 真实转角是路面边缘本身走圆弧：现以 R=4.2m 圆弧
           * 与两臂路缘线（hw+0.62）相切，弧内侧（方角与弧
           * 之间）铺沥青转角 fillet 覆盖扇面月牙区，路缘带
           * 沿弧外侧贴路面边缘——弧即沥青/铺装分界，无月牙。
           * 仅近直角/钝角（0.85–1.95rad）走 fillet；锐角
           * 切点远移仍走 R10 小弧+钳制路径（单测口径不变）。 */
          const cIn1 = a1.hw + 0.62, cIn2 = a2.hw + 0.62;
          const out1 = a1.hw + outPad, out2 = a2.hw + outPad;
          const cii = lineIntersect(a1, cIn1, a2, cIn2);
          const cio = lineIntersect(a1, cIn1, a2, out2);
          const coi = lineIntersect(a1, out1, a2, cIn2);
          if (!cii || !cio || !coi) continue;
          const clampCurb = (q) => {
            const l = Math.hypot(q.x - c.x, q.z - c.z);
            const lim = maxR - 0.25;
            return l > lim
              ? { x: c.x + (q.x - c.x) / l * lim, z: c.z + (q.z - c.z) / l * lim }
              : q;
          };
          if (ang >= 0.85 && ang <= 1.95) {
            const Rr = 4.2;
            const Lt = Rr / Math.tan(ang / 2); // 切点距方角距离
            const dirOf = (to) => {
              const dx = to.x - cii.x, dz = to.z - cii.z;
              const l = Math.hypot(dx, dz) || 1;
              return { x: dx / l, z: dz / l, len: l };
            };
            const d1 = dirOf(cio), d2 = dirOf(coi);
            const T1 = { x: cii.x + d1.x * Lt, z: cii.z + d1.z * Lt };
            const T2 = { x: cii.x + d2.x * Lt, z: cii.z + d2.z * Lt };
            const O = lineIntersect(a1, cIn1 + Rr, a2, cIn2 + Rr);
            if (!O) continue;
            const a0 = Math.atan2(T1.z - O.z, T1.x - O.x); // exempt: 弧插值角，非 heading
            let da = Math.atan2(T2.z - O.z, T2.x - O.x) - a0; // exempt: 同上
            while (da > Math.PI) da -= Math.PI * 2;
            while (da < -Math.PI) da += Math.PI * 2;
            const arcPts = [];
            for (let k = 0; k <= 12; k++) {
              const aa = a0 + da * (k / 12);
              arcPts.push({ x: O.x + Math.cos(aa) * Rr, z: O.z + Math.sin(aa) * Rr }); // exempt: 圆弧点
            }
            /* R12 删穿转角浅灰直带：R11 fillet 只盖 cii→弧，
             * 弧西南侧 hw..hw+0.62 的路肩/路缘直带仍沿两臂直穿
             * 方角成浅灰 L 带，圆弧不是唯一分界。现 fillet 扩至
             * 两臂路面边线交点 P 与切点垂足 A1/A2（路面边线上的
             * 切点投影），整块盖住直带——沥青/铺装分界只剩
             * 圆弧 + 其切线方向的直路缘。UV 按世界坐标/沥青
             * tile 与主路同相位，材质同色同磨损，无三角轮廓。 */
            const P = lineIntersect(a1, a1.hw, a2, a2.hw) || cii;
            const A1 = { x: T1.x - n1.x * 0.62, z: T1.z - n1.z * 0.62 };
            const A2 = { x: T2.x - n2.x * 0.62, z: T2.z - n2.z * 0.62 };
            const fillet = [P, A1, T1, ...arcPts.slice(1, -1), T2, A2];
            for (let k = 1; k + 1 < fillet.length; k++) {
              const tri = [fillet[0], fillet[k], fillet[k + 1]];
              pushTriPos(cornerFilletPos, tri[0], tri[1], tri[2], baseY + 0.108);
              for (const q of tri) cornerFilletUv.push(q.x / ASPHALT_TILE_M, q.z / ASPHALT_TILE_M);
            }
            // 路缘带沿弧外侧（朝 O 侧=铺装侧）贴路面边缘
            const end1 = { x: cii.x + d1.x * (Lt + 1.8), z: cii.z + d1.z * (Lt + 1.8) };
            const end2 = { x: cii.x + d2.x * (Lt + 1.8), z: cii.z + d2.z * (Lt + 1.8) };
            const curbLine = [end1, T1, ...arcPts.slice(1, -1), T2, end2];
            for (let k = 0; k + 1 < curbLine.length; k++) {
              const pA = curbLine[k], pB = curbLine[k + 1];
              const ex = pB.x - pA.x, ez = pB.z - pA.z;
              const el = Math.hypot(ex, ez) || 1;
              let nx = -ez / el, nz = ex / el;
              const mx = (pA.x + pB.x) / 2, mz = (pA.z + pB.z) / 2;
              if (nx * (O.x - mx) + nz * (O.z - mz) < 0) { nx = -nx; nz = -nz; }
              const qA = { x: pA.x + nx * 0.24, z: pA.z + nz * 0.24 }; // R12 路缘带收窄，弧为分界非宽亮带
              const qB = { x: pB.x + nx * 0.24, z: pB.z + nz * 0.24 };
              pushTriPos(cornerCurbPos, pA, pB, qB, baseY + 0.16);
              pushTriPos(cornerCurbPos, pA, qB, qA, baseY + 0.16);
            }
            continue;
          }
          const r = 1.0 + 1.2 * blend; // R10 圆弧半径加大，扇面转角弧线可读
          const toward = (from, to, dist) => {
            const dx = to.x - from.x, dz = to.z - from.z;
            const l = Math.hypot(dx, dz) || 1;
            const m = Math.min(dist, l * 0.8);
            return { x: from.x + (dx / l) * m, z: from.z + (dz / l) * m };
          };
          const arcA = toward(cii, cio, r);
          const arcB = toward(cii, coi, r);
          const arcPts = [];
          for (let k = 0; k <= 9; k++) {
            const tt = k / 9, uu = 1 - tt;
            arcPts.push({
              x: uu * uu * arcA.x + 2 * uu * tt * cii.x + tt * tt * arcB.x,
              z: uu * uu * arcA.z + 2 * uu * tt * cii.z + tt * tt * arcB.z,
            });
          }
          /* R10 锐角路缘钳制：路缘线点径向钳到 maxR-0.25，
           * 锐角沿扇面外缘成弧（见 R10 记录）。 */
          const curbLine = [cio, ...arcPts, coi].map(clampCurb);
          for (let k = 0; k + 1 < curbLine.length; k++) {
            const pA = curbLine[k], pB = curbLine[k + 1];
            const inOff = (q) => {
              const dx = cii.x - q.x, dz = cii.z - q.z;
              const l = Math.hypot(dx, dz) || 1;
              return { x: q.x + (dx / l) * 0.30, z: q.z + (dz / l) * 0.30 };
            };
            const quad = clipDisk([pA, pB, inOff(pB), inOff(pA)], maxR);
            for (let m = 1; m + 1 < quad.length; m++) {
              pushTriPos(cornerCurbPos, quad[0], quad[m], quad[m + 1], baseY + 0.16);
            }
          }
        }
      }

      if (paintFurniture) {
      for (let ai = 0; ai < arms.length; ai++) {
        const a = arms[ai];
        if (isTunnelEdge(a.edge)) continue;
        const hasApproach = armHasApproachingTraffic(a, laneData);
        const isOneWay = a.edge && a.edge.oneway === true;
        // 有 fork 权威时：来车臂按 incomingIdx 判定；纯驶离单向出口臂若位于真实交叉口外围，仍允许铺设行人过街斑马线（但不画停止线与箭头）
        if (incomingIdx.size && !incomingIdx.has(ai) && !(isOneWay && !hasApproach)) continue;
        const totalLanes = Math.max(1, Number(a.edge && a.edge.lanes) || 2);
        const apprLanes = isOneWay ? totalLanes : Math.max(1, Math.floor(totalLanes / 2));
        const laneW = strictLaneWidth(a.edge, a.roadW / totalLanes);
        const apprW = isOneWay ? a.roadW : a.roadW * 0.5;
        const armLen = Number(a.edge && (a.edge.length_m || a.edge.length)) || armPolylineLength(a.pts) || 50;
        const edgeEntry = topo.byId ? topo.byId.get(a.edgeId) : null;
        const otherCi = edgeEntry ? (a.fromEnd ? edgeEntry.start : edgeEntry.end) : null;
        const otherArms = (otherCi != null && otherCi !== ci) ? topo.armsOfJunction(otherCi) : null;
        const betweenTwoIntersections = !!(otherArms && otherArms.length >= 3 && hasCrossStreetAngle(otherArms, centers[otherCi]));
        // 两个真实横交路口之间的超短连接喉道（<28m）禁止重复铺设双份斑马线
        const suppressMedianCrosswalk = betweenTwoIntersections && armLen < 28;

        if (!tooComplex && !suppressMedianCrosswalk) {
          const wc = walkFromJunction(a.pts, a.fromEnd, c.x, c.z, exitR + 2.0);
          if (!inOtherJunction(wc.x, wc.z)) {
            const rotY = directionToRotationY(wc.ux, wc.uz);
            const step = CROSSWALK_STRIPE_W + CROSSWALK_GAP;
            const paintW = hasForkAuthority ? apprW : a.roadW;
            const stripeCount = Math.max(2, Math.round(paintW / step));
            /* 双向路有 fork：斑马只铺来车右半幅 [0, +apprW]；
             * 单行道（含 OSM 分幅路）或无 fork：全幅居中 [-apprW/2, +apprW/2]，绝不侧偏到草地上！ */
            const halfSideOnly = hasForkAuthority && !isOneWay;
            const nx = wc.uz, nz = -wc.ux;
            for (let i = 0; i < stripeCount; i++) {
              const across = halfSideOnly
                ? (i + 0.5) * step
                : (i - (stripeCount - 1) / 2) * step;
              crossInstances.push({
                x: wc.x + nx * across, z: wc.z + nz * across,
                y: baseY + CROSS_Y, rotY, len: CROSSWALK_LENGTH, w: CROSSWALK_STRIPE_W,
              });
            }
            // R15 登记斑马带 OBB 供导流过滤：基点=带内缘中心
            // （wc 沿外向退半带长），u=外向，r=横向，半宽=铺装
            // 半幅（halfSideOnly 时带心横移 paintW/2）
            {
              const acrossC = halfSideOnly ? paintW / 2 : 0;
              crosswalkBoxes.push({
                bx: wc.x + nx * acrossC - wc.ux * (CROSSWALK_LENGTH / 2),
                bz: wc.z + nz * acrossC - wc.uz * (CROSSWALK_LENGTH / 2),
                ux: wc.ux, uz: wc.uz, rx: nx, rz: nz,
                boxLen: CROSSWALK_LENGTH, halfBoxW: paintW / 2,
              });
            }
          }
        }

        // 纯驶离单向臂（交通只远离路口）及极短内部喉道绝不画停止线与地面导向箭头！
        if (!hasApproach || (betweenTwoIntersections && armLen < 18)) continue;
        if (incomingIdx.size && !incomingIdx.has(ai)) continue;

        const ws = walkFromJunction(a.pts, a.fromEnd, c.x, c.z, exitR + 2.0 + CROSSWALK_LENGTH + 1.5);
        const halfW = apprW * 0.5;
        // 单行道整幅均为来车车道，停止线中心就在路轴 ws 上；双向路才向右侧偏移半幅 halfW
        const stopShift = isOneWay ? 0 : halfW;
        const stopX = ws.x + ws.uz * stopShift;
        const stopZ = ws.z - ws.ux * stopShift;
        if (!inOtherJunction(stopX, stopZ)) {
          stopInstances.push({
            x: stopX, z: stopZ,
            y: baseY + STOP_Y,
            rotY: directionToRotationY(ws.ux, ws.uz) + Math.PI / 2,
            len: apprW, w: STOP_LINE_W,
          });
        }

        if (tooComplex) continue;

        const armTurns = new Set();
        for (const conn of conns) {
          if (conn.fromIdx === ai && conn.turn) armTurns.add(conn.turn);
        }
        const arrowDists = armLen > 70 ? [18.0, 50.0] : (armLen > 25 ? [18.0] : [10.0]);

        for (const dist of arrowDists) {
          if (exitR + 2.0 + CROSSWALK_LENGTH + dist > armLen - 3.0) continue;
          const wa = walkFromJunction(a.pts, a.fromEnd, c.x, c.z, exitR + 2.0 + CROSSWALK_LENGTH + dist);
          if (inOtherJunction(wa.x, wa.z)) continue;
          const ux = -wa.ux, uz = -wa.uz;
          const [rx, rz] = tangentToNormal(ux, uz);
          for (let k = 0; k < apprLanes; k++) {
            const lOffset = isOneWay
              ? (k + 0.5 - apprLanes * 0.5) * laneW
              : (k + 0.5) * laneW;
            const turnType = hasForkAuthority
              ? _arrowTypeFromTurns(k, apprLanes, armTurns)
              : _arrowTypeGuessed(k, apprLanes);
            _drawGroundArrow(wa.x + rx * lOffset, baseY + STOP_Y, wa.z + rz * lOffset,
              ux, uz, turnType, arrowInstances);
          }
        }

        // 无 fork 数据的合成四向交叉口：为内侧左转道增加左转待转区（虚线框 + 前端停止线）
        if (!hasForkAuthority && arms.length >= 4 && apprLanes >= 2 && !tooComplex) {
          const pWait = walkFromJunction(a.pts, a.fromEnd, c.x, c.z, exitR + 0.6);
          const wx = -pWait.ux, wz = -pWait.uz;
          const [wrx, wrz] = tangentToNormal(wx, wz);
          const lLeft = isOneWay ? (0.5 - apprLanes * 0.5) * laneW : 0.5 * laneW;
          const bx = pWait.x + wrx * lLeft;
          const bz = pWait.z + wrz * lLeft;
          if (!inOtherJunction(bx, bz)) {
            _drawLeftWaitingZone(bx, baseY + STOP_Y, bz, wx, wz, wrx, wrz,
              laneW, Math.hypot(bx - c.x, bz - c.z), exitR, guideInstances);
          }
        }
      }
      if (!tooComplex) {
        for (const conn of conns) {
          if (conn.fromIdx == null || conn.toIdx == null) continue;
          const fa = arms[conn.fromIdx], ta = arms[conn.toIdx];
          const p0 = walkFromJunction(fa.pts, fa.fromEnd, c.x, c.z, exitR + 2.5);
          const p1 = walkFromJunction(ta.pts, ta.fromEnd, c.x, c.z, exitR + 2.5);
          _drawTurnGuide(p0, p1, conn.turn, baseY + STOP_Y, guideInstances, smoothPoly, c, exitR, fa, ta);
        }
        // 无 fork 的合成四向交叉口：自动补充左转引导虚线弧
        if (!hasForkAuthority && conns.length === 0 && arms.length >= 4) {
          for (let fi = 0; fi < arms.length; fi++) {
            const fa = arms[fi];
            if (isTunnelEdge(fa.edge) || !armHasApproachingTraffic(fa, laneData)) continue;
            const faLen = Number(fa.edge && (fa.edge.length_m || fa.edge.length)) || armPolylineLength(fa.pts) || 50;
            if (faLen < 12) continue;
            const p0Raw = walkFromJunction(fa.pts, fa.fromEnd, c.x, c.z, exitR + 2.5);
            const d0x = -p0Raw.ux, d0z = -p0Raw.uz;
            const [r0x, r0z] = tangentToNormal(d0x, d0z);
            const faOneWay = fa.edge && fa.edge.oneway === true;
            const faTotal = Math.max(1, Number(fa.edge && fa.edge.lanes) || 2);
            const faAppr = faOneWay ? faTotal : Math.max(1, Math.floor(faTotal / 2));
            const faLaneW = strictLaneWidth(fa.edge, fa.roadW / faTotal);
            const l0 = faOneWay ? (0.5 - faAppr * 0.5) * faLaneW : 0.5 * faLaneW;
            const p0 = { x: p0Raw.x + r0x * l0, z: p0Raw.z + r0z * l0, ux: p0Raw.ux, uz: p0Raw.uz };

            for (let ti = 0; ti < arms.length; ti++) {
              if (ti === fi) continue;
              const ta = arms[ti];
              if (isTunnelEdge(ta.edge) || !armHasExitingTraffic(ta, laneData)) continue;
              const p1Raw = walkFromJunction(ta.pts, ta.fromEnd, c.x, c.z, exitR + 2.5);
              const d1x = p1Raw.ux, d1z = p1Raw.uz;
              const cross = d0x * d1z - d0z * d1x;
              const dot = d0x * d1x + d0z * d1z;
              if (cross >= -0.5 || Math.abs(dot) > 0.72) continue;
              const [r1x, r1z] = tangentToNormal(d1x, d1z);
              const taOneWay = ta.edge && ta.edge.oneway === true;
              const taTotal = Math.max(1, Number(ta.edge && ta.edge.lanes) || 2);
              const taExit = taOneWay ? taTotal : Math.max(1, Math.floor(taTotal / 2));
              const taLaneW = strictLaneWidth(ta.edge, ta.roadW / taTotal);
              const l1 = taOneWay ? (0.5 - taExit * 0.5) * taLaneW : 0.5 * taLaneW;
              const p1 = { x: p1Raw.x + r1x * l1, z: p1Raw.z + r1z * l1, ux: p1Raw.ux, uz: p1Raw.uz };
              _drawTurnGuide(p0, p1, 'left', baseY + STOP_Y, guideInstances, smoothPoly, c, exitR, fa, ta);
            }
          }
        }
      }
      }
      }
    }

    // 路口多边形：小图单 mesh，大图按瓦片生成独立 mesh 支持 frustumCulled
    let sharedPatchMat = null;
    for (const bucket of patchBuckets.values()) {
      if (bucket.pos.length < 9) continue;
      if (!sharedPatchMat) {
        sharedPatchMat = _makeAsphaltMat(JUNCTION_COLOR, -1);
        // R5 羽化带走顶点 alpha（color 属性 4 分量，three r160
        // USE_COLOR_ALPHA），带全在车行道内。R19 depthWrite 关：
        // 逐臂裁剪多边形在路口中心重叠共面，旧 depthWrite 开
        // 令重叠三角深度互斥成三角接缝线（auth chase 实测）；
        // 标线 renderOrder 3/4 在补丁(2)之后绘制不靠补丁深度，
        // 同色 alpha 叠加不产生色差
        sharedPatchMat.transparent = true;
        sharedPatchMat.vertexColors = true;
        sharedPatchMat.depthWrite = false;
      }
      const geo = new THREE.BufferGeometry();
      geo.setAttribute('position', new THREE.Float32BufferAttribute(bucket.pos, 3));
      geo.setAttribute('uv', new THREE.Float32BufferAttribute(bucket.uvs, 2));
      geo.setAttribute('color', new THREE.Float32BufferAttribute(bucket.cols, 4));
      geo.setIndex(bucket.idx);
      geo.computeVertexNormals();
      const mesh = new THREE.Mesh(geo, sharedPatchMat);
      mesh.name = 'junction-patch';
      mesh.receiveShadow = true;
      mesh.frustumCulled = true;
      mesh.renderOrder = 2;
      group.add(mesh);
    }

    // R19 underlay mesh（与补丁同材质口径、独立材质实例，
    // renderOrder 2 同补丁层、标线之前）
    let sharedUnderlayMat = null;
    for (const bucket of underlayBuckets.values()) {
      if (bucket.pos.length < 9) continue;
      if (!sharedUnderlayMat) {
        sharedUnderlayMat = _makeAsphaltMat(JUNCTION_COLOR, -1);
        sharedUnderlayMat.transparent = true;
        sharedUnderlayMat.vertexColors = true;
        sharedUnderlayMat.depthWrite = false;
      }
      const geo = new THREE.BufferGeometry();
      geo.setAttribute('position', new THREE.Float32BufferAttribute(bucket.pos, 3));
      geo.setAttribute('uv', new THREE.Float32BufferAttribute(bucket.uvs, 2));
      geo.setAttribute('color', new THREE.Float32BufferAttribute(bucket.cols, 4));
      geo.setIndex(bucket.idx);
      geo.computeVertexNormals();
      const mesh = new THREE.Mesh(geo, sharedUnderlayMat);
      mesh.name = 'junction-underlay';
      mesh.receiveShadow = true;
      mesh.frustumCulled = true;
      mesh.renderOrder = 2;
      group.add(mesh);
    }

    if (apronPos.length) {
      const geo = new THREE.BufferGeometry();
      geo.setAttribute('position', new THREE.Float32BufferAttribute(apronPos, 3));
      geo.computeVertexNormals();
      const mat = new THREE.MeshStandardMaterial({
        color: SCENE.sidewalk, roughness: 0.92, metalness: 0,
        side: THREE.DoubleSide, polygonOffset: true,
        polygonOffsetFactor: 0.5, polygonOffsetUnits: 1,
      });
      applyWorldDetail(mat, makePavingTexture(), { tileM: 2.4, strength: 0.95 });
      const mesh = new THREE.Mesh(geo, mat);
      mesh.name = 'junction-corner-apron';
      mesh.receiveShadow = true;
      group.add(mesh);
    }
    if (cornerFilletPos.length) {
      // R11 沥青转角 fillet：与主路同材质同磨损，覆盖扇面
      // 月牙区，圆弧路缘即其外缘（贴路面边缘）
      const geo = new THREE.BufferGeometry();
      geo.setAttribute('position', new THREE.Float32BufferAttribute(cornerFilletPos, 3));
      geo.setAttribute('uv', new THREE.Float32BufferAttribute(cornerFilletUv, 2));
      geo.computeVertexNormals();
      const mesh = new THREE.Mesh(geo, _makeAsphaltMat(JUNCTION_COLOR, -1));
      mesh.name = 'junction-corner-fillet';
      mesh.receiveShadow = true;
      mesh.renderOrder = 2;
      group.add(mesh);
    }
    if (cornerCurbPos.length) {
      const geo = new THREE.BufferGeometry();
      geo.setAttribute('position', new THREE.Float32BufferAttribute(cornerCurbPos, 3));
      geo.computeVertexNormals();
      const mat = new THREE.MeshStandardMaterial({
        // R10 路缘用 curb 最亮 token 与扇面铺装/沥青双向拉开，
        // 圆弧路缘在图上成一条可读亮弧（旧 shoulder 与扇面同灰）
        color: SCENE.curb, roughness: 0.82, metalness: 0,
        side: THREE.DoubleSide, polygonOffset: true,
        polygonOffsetFactor: -1, polygonOffsetUnits: -2,
      });
      applyWorldDetail(mat, makeCurbTexture(), { tileM: 2, strength: 0.9 });
      const mesh = new THREE.Mesh(geo, mat);
      mesh.name = 'junction-corner-curb';
      mesh.receiveShadow = true;
      group.add(mesh);
    }

    if (crossInstances.length) {
      const geo = getBox(1, 0.02, 1);
      // R11 斑马前景非纯白：tone 0.72 压明度 + 逐条明度差
      // （0.86–1.0 确定性），磨损 tile 收小加密
      const mat = _makeMarkMat(CROSSWALK_COLOR, 0.95, 1.8, 0.20, 0.72);
      const mesh = new THREE.InstancedMesh(geo, mat, crossInstances.length);
      mesh.name = 'crosswalk-stripes';
      mesh.renderOrder = 4;
      const dummy = new THREE.Object3D();
      const stripeTint = new THREE.Color();
      crossInstances.forEach((s, i) => {
        dummy.position.set(s.x, s.y, s.z);
        dummy.rotation.y = s.rotY;
        dummy.scale.set(s.len, 1, s.w);
        dummy.updateMatrix();
        mesh.setMatrixAt(i, dummy.matrix);
        const v = 0.86 + ((i * 37) % 10) / 10 * 0.14;
        mesh.setColorAt(i, stripeTint.setRGB(v, v, v * 0.99));
      });
      if (mesh.instanceColor) mesh.instanceColor.needsUpdate = true;
      mesh.instanceMatrix.needsUpdate = true;
      mesh.receiveShadow = true;
      group.add(mesh);
    }

    if (stopInstances.length) {
      const geo = getBox(1, 0.02, 1);
      const mat = _makeMarkMat(MERGE_LINE_COLOR);
      const mesh = new THREE.InstancedMesh(geo, mat, stopInstances.length);
      const dummy = new THREE.Object3D();
      stopInstances.forEach((s, i) => {
        dummy.position.set(s.x, s.y, s.z);
        dummy.rotation.y = s.rotY;
        dummy.scale.set(s.len, 1, s.w);
        dummy.updateMatrix();
        mesh.setMatrixAt(i, dummy.matrix);
      });
      mesh.instanceMatrix.needsUpdate = true;
      mesh.receiveShadow = true;
      mesh.renderOrder = 3;  /* after asphalt(1)/junction patch(2) */
      group.add(mesh);
    }

    // R14 导流不穿待转框 + R15 不压斑马带：成批前按登记 OBB 清段
    const guideFinal = filterGuideDashesInWaitingBoxes(
      guideInstances, [...waitingBoxes, ...crosswalkBoxes]);
    // 转向引导虚线（白，左转专用）：左转弯导流线，与停止线同高防 z-fight
    if (guideFinal.length) {
      const geo = getBox(1, 0.02, 1);
      const mat = _makeMarkMat(MERGE_LINE_COLOR, 0.72, 3.0); // R7 导流磨损大尺度
      const mesh = new THREE.InstancedMesh(geo, mat, guideFinal.length);
      mesh.name = 'turn-guide-dashes';
      const dummy = new THREE.Object3D();
      guideFinal.forEach((s, i) => {
        dummy.position.set(s.x, s.y, s.z);
        dummy.rotation.y = s.rotY;
        dummy.scale.set(s.len, 1, s.w);
        dummy.updateMatrix();
        mesh.setMatrixAt(i, dummy.matrix);
      });
      mesh.instanceMatrix.needsUpdate = true;
      mesh.receiveShadow = true;
      mesh.renderOrder = 3;
      group.add(mesh);
    }

    // 地面导向箭头与人行预告菱形（白，GB 5768.3 标线标准）
    if (arrowInstances.length) {
      const geo = getBox(1, 0.02, 1);
      const mat = _makeMarkMat(ARROW_COLOR);
      const mesh = new THREE.InstancedMesh(geo, mat, arrowInstances.length);
      const dummy = new THREE.Object3D();
      arrowInstances.forEach((s, i) => {
        dummy.position.set(s.x, s.y, s.z);
        dummy.rotation.y = s.rotY;
        dummy.scale.set(s.len, 1, s.w);
        dummy.updateMatrix();
        mesh.setMatrixAt(i, dummy.matrix);
      });
      mesh.instanceMatrix.needsUpdate = true;
      mesh.receiveShadow = true;
      mesh.frustumCulled = true;
      mesh.renderOrder = 3;
      group.add(mesh);
    }

    /* SUMO connector 是导航拓扑，不是可见车道边界。它们的 centerline 若再
     * 画成白线，会与真实 lane marking、停止线、斑马线叠成白网；真实转向
     * 导流线统一由上面的 fork turn 数据生成。 */
  }

  /** 本路口的转向连接列表：fork 记录里 incoming_road 与 connecting_road 都有
   *  arm 在本路口的，才算本路口的转向路径。返回 [{fromIdx, toIdx, turn}]。
   *  incoming_road 是 base 路名（如 "东泰路"），arm edgeId 可能是其分段
   *  （"东泰路_47279978"）——来车匹配 = 精确相等 OR `base_` 前缀（下划线
   *  分隔防"东泰路北段"类误配）；一条双向路的所有分段 arm 都是来车端。
   *
   *  OSM 大地图（郑东等）：fork 的 connecting_roads 全部是 SUMO 内部 connector
   *  （road_j*），它们不在 edges/arms 列表中。直接 lookup armIdx.get(conn.id)
   *  必定 null → 全部跳过 → 转向导流线/停止线归属永远画不出来。
   *  修复：connector 走不通直查时，从 laneData 取其 lane successors →
   *  提取 base road id → 在 armIdx 里找目标 arm。
   *
   *  fork→路口 1:1 归属（2026-08-19 修复 fork 鬼连接）：
   *  SUMO 语义：fork 转向发生在 incoming_road.to_node = edge 末端。一条 road
   *  段两端各接一个路口、同时是两端 arm（fromEnd 一真一假），旧 prefix+altId
   *  无脑匹配让同一 fork 在两端各画一次——40–100m 外的鬼停止线/导流线。
   *  refined 匹配规则：
   *    exact/前缀（主匹配）→ fromEnd===true（转向在末端）
   *    altId 兜底（road_r→road_）→ fromEnd===false（forward 边的 to_node =
   *      reverse 边的 from_node，reverse 终点侧路口里 forward 边是起端） */
  function resolveConnectorTarget(connId, laneData, armIdx) {
    if (!laneData) return [];
    const found = [];
    const visited = new Set([connId]);
    let frontier = [connId];
    for (let depth = 0; depth < 4 && frontier.length > 0; depth++) {
      const nextFrontier = [];
      for (const curId of frontier) {
        const lanes = laneData[curId];
        if (!Array.isArray(lanes)) continue;
        for (const lane of lanes) {
          for (const s of (lane.successors || [])) {
            const base = String(s).split('.lane.')[0];
            if (!base) continue;
            const idx = armIdx.get(base);
            if (idx != null) {
              if (!found.includes(idx)) found.push(idx);
            } else if (!visited.has(base) && laneData[base]) {
              visited.add(base);
              nextFrontier.push(base);
            }
          }
        }
      }
      if (found.length > 0) break;
      frontier = nextFrontier;
    }
    return found;
  }

  function connectingRoads(ci, arms, junctionData, laneData, forkIndex) {
    const out = [];
    if (!Array.isArray(junctionData) || !junctionData.length) return out;
    const armIdx = new Map();   // edgeId / edge.name -> arms 下标（兼容 live 数值 id 与 preview 字符串 id）
    arms.forEach((a, i) => {
      if (!armIdx.has(a.edgeId)) armIdx.set(a.edgeId, i);
      const eName = a.edge && a.edge.name != null ? String(a.edge.name) : '';
      if (eName && !armIdx.has(eName)) armIdx.set(eName, i);
    });
    // 匹配规则见函数头注释：主匹配 fromEnd===true；altId（road_r→road_）兜底要求 fromEnd===false。
    const fromIndices = (incoming) => {
      const id = String(incoming);
      const isReverse = id.startsWith('road_r');
      const altId = isReverse ? id.replace('road_r', 'road_') : id;
      const idPrefix = id + '_';
      const altPrefix = isReverse ? altId + '_' : null;
      const idxs = [];
      for (let i = 0; i < arms.length; i++) {
        const a = arms[i];
        if (!armHasApproachingTraffic(a, laneData)) continue;
        const eName = a.edge && a.edge.name != null ? String(a.edge.name) : '';
        const matchDirect = a.edgeId === id || eName === id ||
          a.edgeId.startsWith(idPrefix) || (eName && eName.startsWith(idPrefix));
        if (matchDirect) {
          if (a.fromEnd) idxs.push(i);
          continue;
        }
        const matchAlt = altPrefix && (
          a.edgeId === altId || eName === altId ||
          a.edgeId.startsWith(altPrefix) || (eName && eName.startsWith(altPrefix))
        );
        if (matchAlt) {
          if (!a.fromEnd) idxs.push(i);
        }
      }
      return idxs;
    };
    // 候选 fork：由 arms 的 edgeId / edge.name 前缀族查 forkIndex（消 O(J×F)）。
    let candidates = junctionData;
    if (forkIndex && forkIndex.size && arms.length) {
      const candSet = new Set();
      for (const a of arms) {
        const keys = new Set(edgePrefixKeys(a.edgeId));
        const eName = a.edge && a.edge.name != null ? String(a.edge.name) : '';
        if (eName) for (const k of edgePrefixKeys(eName)) keys.add(k);
        for (const key of keys) {
          const arr = forkIndex.get(key);
          if (arr) for (const fi of arr) candSet.add(fi);
        }
      }
      if (candSet.size) candidates = [...candSet].sort((a, b) => a - b).map((fi) => junctionData[fi]);
    }
    for (const f of candidates) {
      if (!f || f.type !== 'fork') continue;
      const fromIdxs = fromIndices(f.incoming_road);
      if (!fromIdxs.length) continue;
      for (const conn of (f.connecting_roads || [])) {
        let toIdxs = armIdx.has(String(conn.id)) ? [armIdx.get(String(conn.id))] : [];
        if (!toIdxs.length) {
          toIdxs = resolveConnectorTarget(String(conn.id), laneData, armIdx);
        }
        for (const toIdx of toIdxs) {
          for (const fromIdx of fromIdxs) {
            if (toIdx === fromIdx) continue;
            out.push({ fromIdx, toIdx, turn: conn.turn || 'straight' });
          }
        }
      }
    }
    return out;
  }

  /** 左转弯引导虚线：从来车 arm 停止线锚点到目标 arm 锚点的二次贝塞尔，
   *  按 1m 实线 + 1m 间隔铺虚线段。控制点 = 两臂切线交点（平行退化为中点）。
   *  p0 的 walk 方向朝路口外，交通进入路口 = -u0；p1 朝路口外 = +u1（驶离）。 */
  function _drawTurnGuide(p0, p1, turn, y, out, smoothPoly = null, center = null, exitR = 0, fa = null, ta = null) {
    if (turn !== 'left') return;   // 只画左转导流（直行/右转不画，避免杂乱）
    const d0x = -p0.ux, d0z = -p0.uz;    // 入路口方向
    const d1x = p1.ux, d1z = p1.uz;      // 出路口方向
    /* 几何一致性过滤：数据说左转，实际转向也必须是左。incoming_road 前缀
     * 匹配会把同路 continuation 段也拉进候选（从该 arm 出发的同目标连接
     * 几何上是右转 = 幽灵导流），用转向符号剔除。
     * ENU 左转 = THREE XZ 有向角为负（y 轴翻转）。 */
    const cross = d0x * d1z - d0z * d1x;
    const dot = d0x * d1x + d0z * d1z;
    if (Math.atan2(cross, dot) > -0.3) return;   // exempt: 转向符号判定，非 heading 输出
    const midX = (p0.x + p1.x) * 0.5;
    const midZ = (p0.z + p1.z) * 0.5;
    const span = Math.hypot(p1.x - p0.x, p1.z - p0.z);
    // 两切线交点：p0 + t·d0 = p1 + s·d1（前向入路口要求 t>0 且反向回退 s<0）
    const det = d0x * (-d1z) - d0z * (-d1x);
    let ctrl;
    if (Math.abs(det) < 1e-6) {
      ctrl = { x: midX, z: midZ };
    } else {
      const t = ((p1.x - p0.x) * (-d1z) - (p1.z - p0.z) * (-d1x)) / det;
      const s = (d0x * (p1.z - p0.z) - d0z * (p1.x - p0.x)) / det;
      if (t <= 0 || s >= 0 || t > span * 1.1 || -s > span * 1.1) {
        const pull = Math.min(span * 0.38, Math.max(2.0, exitR * 0.45));
        ctrl = { x: midX + (d0x - d1x) * pull * 0.5, z: midZ + (d0z - d1z) * pull * 0.5 };
      } else {
        ctrl = { x: p0.x + d0x * t, z: p0.z + d0z * t };
      }
    }
    if (center && exitR > 0) {
      const maxR = Math.max(exitR * 0.95, span * 0.55);
      const cdx = ctrl.x - center.x, cdz = ctrl.z - center.z;
      const cd = Math.hypot(cdx, cdz);
      if (cd > maxR && cd > 1e-6) {
        ctrl = { x: center.x + (cdx / cd) * maxR, z: center.z + (cdz / cd) * maxR };
      }
    }
    // 二次贝塞尔按弧长重采样后整段铺虚线（R4）：旧版在 24 个采样段
    // 边界处把 1m dash 切成碎片再逐片裁剪，路口内读作碎乱白点。
    // 现以 0.1m 步长建弧长表，每条 dash（1.2m 实 + 0.8m 空）作为
    // 单个实例按端点弦定位，长度恒定；裁剪只按 dash 中点判定，
    // 整段保留或整段丢弃，不产生碎片。尾段不足 0.6m 不画。
    const hasClipPoly = Array.isArray(smoothPoly) && smoothPoly.length >= 3;
    const N = 240, pts = [];
    for (let i = 0; i <= N; i++) {
      const t = i / N, u = 1 - t;
      pts.push({
        x: u * u * p0.x + 2 * u * t * ctrl.x + t * t * p1.x,
        z: u * u * p0.z + 2 * u * t * ctrl.z + t * t * p1.z,
      });
    }
    const cum = [0];
    for (let i = 1; i < pts.length; i++) {
      cum.push(cum[i - 1] + Math.hypot(pts[i].x - pts[i - 1].x, pts[i].z - pts[i - 1].z));
    }
    const total = cum[cum.length - 1];
    const atArc = (sArc) => {
      let lo = 0, hi = cum.length - 1;
      while (lo < hi) {
        const mid = (lo + hi) >> 1;
        if (cum[mid] < sArc) lo = mid + 1; else hi = mid;
      }
      const i = Math.max(1, lo);
      const segLen = (cum[i] - cum[i - 1]) || 1e-9;
      const f = Math.max(0, Math.min(1, (sArc - cum[i - 1]) / segLen));
      return {
        x: pts[i - 1].x + (pts[i].x - pts[i - 1].x) * f,
        z: pts[i - 1].z + (pts[i].z - pts[i - 1].z) * f,
      };
    };
    const DASH_ON = 1.02, DASH_PERIOD = 1.5; // R15 斑马带过滤清掉弧端段后密度回调，弧线仍连续可读且段数过门（R6 先例：回调密度不改既有测试）
    for (let s0 = 0; s0 + 0.6 <= total; s0 += DASH_PERIOD) {
      const s1 = Math.min(s0 + DASH_ON, total);
      if (s1 - s0 < 0.6) break;
      const a = atArc(s0), b = atArc(s1);
      const mx = (a.x + b.x) / 2, mz = (a.z + b.z) / 2;
      /* R7 四弧不织网：中央冲突区（距路口中心 < coreR）整段断开，
       * 四条左转弧只在各自象限外侧出现、互不交叉；旧版四弧在中心
       * 两两相交读作白网。待转框完整闭合承担中央引导。 */
      if (center && exitR > 0 &&
          Math.hypot(mx - center.x, mz - center.z) < Math.min(5.6, Math.max(2.6, exitR * 0.48))) continue; // 小路口按比例缩核
      if (hasClipPoly &&
          !pointInPolygonXZ(mx, mz, smoothPoly) &&
          !pointNearArmAsphalt(mx, mz, fa) &&
          !pointNearArmAsphalt(mx, mz, ta)) {
        continue;
      }
      out.push({
        x: mx, z: mz, y, kind: 'guide', // R14 与待转框线段区分，穿框过滤只清导流
        rotY: directionToRotationY(b.x - a.x, b.z - a.z),
        len: Math.hypot(b.x - a.x, b.z - a.z), w: 0.15,
      });
    }
  }

  /** 左转待转区虚线框（GB 5768.3 5.18）：沿左转车道从斑马线内缘向路口前探，预留中心冲突净空 */
  function _drawLeftWaitingZone(bx, y, bz, ux, uz, rx, rz, laneW, distFromCenter, exitR, out) {
    const coreClear = Math.max(6.0, exitR * 0.55); // R7 与导流弧中央断开同半径
    const boxLen = Math.min(4.6, distFromCenter - coreClear);
    if (boxLen < 2.2) return;
    const halfBoxW = Math.min(laneW * 0.42, 1.55);
    waitingBoxes.push({ bx, bz, ux, uz, rx, rz, boxLen, halfBoxW }); // R14 登记供导流穿框过滤
    const rotFwd = directionToRotationY(ux, uz);
    const rotStop = rotFwd + Math.PI / 2;
    /* R8 待转框完整闭合：侧边改整段实线与前后横线在角部重叠
     * 闭合（R7 密虚线截图仍读作断口残框）；框内无填充。 */
    for (const side of [-1, 1]) {
      const lat = side * halfBoxW;
      out.push({
        kind: 'waitbox',
        x: bx + ux * (boxLen / 2) + rx * lat,
        z: bz + uz * (boxLen / 2) + rz * lat,
        y,
        rotY: rotFwd,
        len: boxLen + 0.14,
        w: 0.13,
      });
    }
    out.push({
      kind: 'waitbox',
      x: bx + ux * boxLen,
      z: bz + uz * boxLen,
      y,
      rotY: rotStop,
      len: halfBoxW * 2 + 0.13,
      w: 0.18,
    });
    out.push({
      kind: 'waitbox',
      x: bx, z: bz, y,
      rotY: rotStop,
      len: halfBoxW * 2 + 0.13,
      w: 0.14,
    });
  }

  /** 无 fork 时的旧猜测（合成图零回归）：按车道序号发明左右转。 */
  function _arrowTypeGuessed(k, apprLanes) {
    if (apprLanes === 1) return 'straight_left';
    if (apprLanes === 2) return (k === 0) ? 'straight_left' : 'straight_right';
    return (k === 0) ? 'left' : (k === apprLanes - 1) ? 'right' : 'straight';
  }

  /** 有 fork 时只画数据里存在的转向，不再发明对面没有的左右转。 */
  function _arrowTypeFromTurns(k, apprLanes, turns) {
    const hasL = turns.has('left') || turns.has('uturn');
    const hasR = turns.has('right');
    const hasS = turns.has('straight') || turns.size === 0;
    if (apprLanes === 1) {
      if (hasL && hasS) return 'straight_left';
      if (hasR && hasS) return 'straight_right';
      if (hasL && !hasR) return 'left';
      if (hasR && !hasL) return 'right';
      return 'straight';
    }
    if (k === 0 && hasL) return hasS ? 'straight_left' : 'left';
    if (k === apprLanes - 1 && hasR) return hasS ? 'straight_right' : 'right';
    return 'straight';
  }

  /** 地面导向箭头生成（GB 5768.3 5.14）：直行、左转、右转、直行+左转、直行+右转 */
  function _drawGroundArrow(x, y, z, ux, uz, turnType, out) {
    // ux, uz: 车道来车前向单位向量 (THREE x, z)
    // nx, nz: 车道左侧法向单位向量 (THREE x, z) = -tangentToNormal(ux, uz)
    const nx = uz, nz = -ux;
    const rotForward = directionToRotationY(ux, uz);

    // 1. 直行主干与箭头 (Straight stem + head chevron meeting perfectly at tip)
    if (turnType === 'straight' || turnType === 'straight_left' || turnType === 'straight_right') {
      const tipX = x + ux * 1.5, tipZ = z + uz * 1.5;
      // 主干直条 (中心位于 x, 长度 3.0，前端止于 tip)
      out.push({ x: x, y, z: z, rotY: rotForward, len: 3.0, w: 0.24 });

      // 左翼倒刺 (从 tip 顶点向后偏左 30 度倒折: vector = -ux*cos(30°) + nx*sin(30°))
      const wvx_l = -ux * 0.866 + nx * 0.50, wvz_l = -uz * 0.866 + nz * 0.50;
      out.push({
        x: tipX + wvx_l * 0.55, y, z: tipZ + wvz_l * 0.55,
        rotY: directionToRotationY(wvx_l, wvz_l), len: 1.1, w: 0.22,
      });

      // 右翼倒刺 (从 tip 顶点向后偏右 30 度倒折: vector = -ux*cos(30°) - nx*sin(30°))
      const wvx_r = -ux * 0.866 - nx * 0.50, wvz_r = -uz * 0.866 - nz * 0.50;
      out.push({
        x: tipX + wvx_r * 0.55, y, z: tipZ + wvz_r * 0.55,
        rotY: directionToRotationY(wvx_r, wvz_r), len: 1.1, w: 0.22,
      });
    }

    // 2. 左转弯曲主干与箭头 (Left hook + head)
    if (turnType === 'left' || turnType === 'straight_left' || turnType === 'turn') {
      const isCombo = turnType === 'straight_left';
      const ox = x;
      const oz = z;

      // 纵向直干段 (从 ox - ux*1.5 到 ox；组合箭头复用直行主干下半段)
      if (!isCombo) {
        out.push({ x: ox - ux * 0.75, y, z: oz - uz * 0.75, rotY: rotForward, len: 1.5, w: 0.24 });
      }

      // 左转圆弧过渡段 (45度折角)
      const lux = ux * 0.707 + nx * 0.707, luz = uz * 0.707 + nz * 0.707;
      out.push({
        x: ox + ux * 0.35 + nx * 0.35, y, z: oz + uz * 0.35 + nz * 0.35,
        rotY: directionToRotationY(lux, luz), len: 1.0, w: 0.24,
      });

      // 水平左向主干 (纯向左 nx, nz, 延伸到 tip)
      const tipX = ox + ux * 0.70 + nx * 1.50;
      const tipZ = oz + uz * 0.70 + nz * 1.50;
      out.push({
        x: tipX - nx * 0.40, y, z: tipZ - nz * 0.40,
        rotY: directionToRotationY(nx, nz), len: 0.8, w: 0.24,
      });

      // 箭头头部倒刺 (从 tip 顶点向后右、后左 30度折回)
      const b1x = -nx * 0.866 + ux * 0.50, b1z = -nz * 0.866 + uz * 0.50;
      out.push({
        x: tipX + b1x * 0.45, y, z: tipZ + b1z * 0.45,
        rotY: directionToRotationY(b1x, b1z), len: 0.9, w: 0.22,
      });
      const b2x = -nx * 0.866 - ux * 0.50, b2z = -nz * 0.866 - uz * 0.50;
      out.push({
        x: tipX + b2x * 0.45, y, z: tipZ + b2z * 0.45,
        rotY: directionToRotationY(b2x, b2z), len: 0.9, w: 0.22,
      });
    }

    // 3. 右转弯曲主干与箭头 (Right hook + head)
    if (turnType === 'right' || turnType === 'straight_right') {
      const isCombo = turnType === 'straight_right';
      const ox = x;
      const oz = z;

      // 纵向直干段 (从 ox - ux*1.5 到 ox；组合箭头复用直行主干下半段)
      if (!isCombo) {
        out.push({ x: ox - ux * 0.75, y, z: oz - uz * 0.75, rotY: rotForward, len: 1.5, w: 0.24 });
      }

      // 右转圆弧过渡段 (45度折角)
      const rux = ux * 0.707 - nx * 0.707, ruz = uz * 0.707 - nz * 0.707;
      out.push({
        x: ox + ux * 0.35 - nx * 0.35, y, z: oz + uz * 0.35 - nz * 0.35,
        rotY: directionToRotationY(rux, ruz), len: 1.0, w: 0.24,
      });

      // 水平右向主干 (纯向右 -nx, -nz, 延伸到 tip)
      const tipX = ox + ux * 0.70 - nx * 1.50;
      const tipZ = oz + uz * 0.70 - nz * 1.50;
      out.push({
        x: tipX + nx * 0.40, y, z: tipZ + nz * 0.40,
        rotY: directionToRotationY(-nx, -nz), len: 0.8, w: 0.24,
      });

      // 箭头头部倒刺 (从 tip 顶点向后右、后左 30度折回)
      const b1x = nx * 0.866 + ux * 0.50, b1z = nz * 0.866 + uz * 0.50;
      out.push({
        x: tipX + b1x * 0.45, y, z: tipZ + b1z * 0.45,
        rotY: directionToRotationY(b1x, b1z), len: 0.9, w: 0.22,
      });
      const b2x = nx * 0.866 - ux * 0.50, b2z = nz * 0.866 - uz * 0.50;
      out.push({
        x: tipX + b2x * 0.45, y, z: tipZ + b2z * 0.45,
        rotY: directionToRotationY(b2x, b2z), len: 0.9, w: 0.22,
      });
    }
  }

  /** 人行横道预告菱形标线（GB 5768.3 5.16） */
  function _drawDiamondMarking(x, y, z, ux, uz, out) {
    const nx = -uz, nz = ux;
    const halfL = 1.4, halfW = 0.55, w = 0.18;
    const len = Math.hypot(halfL, halfW);

    // 4 条边构成长轴 2.8m、短轴 1.1m 的标准菱形
    // 1. 前左边
    const e1x = -ux * halfL + nx * halfW, e1z = -uz * halfL + nz * halfW;
    out.push({
      x: x + ux * (halfL * 0.5) + nx * (halfW * 0.5), y,
      z: z + uz * (halfL * 0.5) + nz * (halfW * 0.5),
      rotY: directionToRotationY(e1x, e1z), len, w,
    });

    // 2. 前右边
    const e2x = -ux * halfL - nx * halfW, e2z = -uz * halfL - nz * halfW;
    out.push({
      x: x + ux * (halfL * 0.5) - nx * (halfW * 0.5), y,
      z: z + uz * (halfL * 0.5) - nz * (halfW * 0.5),
      rotY: directionToRotationY(e2x, e2z), len, w,
    });

    // 3. 后左边
    const e3x = ux * halfL + nx * halfW, e3z = uz * halfL + nz * halfW;
    out.push({
      x: x - ux * (halfL * 0.5) + nx * (halfW * 0.5), y,
      z: z - uz * (halfL * 0.5) + nz * (halfW * 0.5),
      rotY: directionToRotationY(e3x, e3z), len, w,
    });

    // 4. 后右边
    const e4x = ux * halfL - nx * halfW, e4z = uz * halfL - nz * halfW;
    out.push({
      x: x - ux * (halfL * 0.5) - nx * (halfW * 0.5), y,
      z: z - uz * (halfL * 0.5) - nz * (halfW * 0.5),
      rotY: directionToRotationY(e4x, e4z), len, w,
    });
  }

  /** 4. ViaductPier：高架桥墩与盖梁收集（支持单柱/双柱自适应与真实盖梁） */
  function _collectViaductPiers(edge, pierInstances, capInstances, laneData = null, groundSegs = null) {
    const axis = computeEdgeAxis(edge, laneData);
    const nodes = (axis && axis.ok && axis.spine.length >= 2)
      ? axis.spine.map(c => threeToWorld(c.px, c.py, c.pz))
      : (edge.nodes || []).map((n) =>
        Array.isArray(n) ? [n[0] || 0, n[1] || 0, n[2] || 0]
          : [n.x || 0, n.y || 0, n.z || 0]);
    if (nodes.length < 2) return;

    const laneW = strictLaneWidth(edge);
    const lanes = Math.max(1, Number(edge.lanes) || 2);
    const halfW = (axis && axis.ok && axis.halfWidth > 0 ? axis.halfWidth : (lanes * laneW) / 2) + 0.6;

    const cum = [0];
    for (let i = 1; i < nodes.length; i++) {
      cum.push(cum[i - 1] + Math.hypot(
        (nodes[i][0] - nodes[i - 1][0]) || 0, (nodes[i][1] - nodes[i - 1][1]) || 0));
    }
    const total = cum[cum.length - 1] || (edge.length_m || 0);
    if (total <= 0) return;

    const sampleAt = (s) => {
      if (s <= 0) return { x: nodes[0][0], y: nodes[0][1], z: nodes[0][2] };
      if (s >= total) {
        const n = nodes[nodes.length - 1];
        return { x: n[0], y: n[1], z: n[2] };
      }
      for (let i = 1; i < cum.length; i++) {
        if (cum[i] >= s) {
          const t = (s - cum[i - 1]) / ((cum[i] - cum[i - 1]) || 1);
          return {
            x: nodes[i - 1][0] + (nodes[i][0] - nodes[i - 1][0]) * t,
            y: nodes[i - 1][1] + (nodes[i][1] - nodes[i - 1][1]) * t,
            z: nodes[i - 1][2] + (nodes[i][2] - nodes[i - 1][2]) * t,
          };
        }
      }
      const n = nodes[nodes.length - 1];
      return { x: n[0], y: n[1], z: n[2] };
    };

    const hitsGroundRoad = (x, y) => {
      if (!groundSegs) return false;
      for (const g of groundSegs) {
        const dx = g.bx - g.ax, dy = g.by - g.ay;
        const len2 = dx * dx + dy * dy;
        if (len2 < 1e-4) continue;
        const t = Math.max(0, Math.min(1, ((x - g.ax) * dx + (y - g.ay) * dy) / len2));
        const px = g.ax + dx * t, py = g.ay + dy * t;
        if (Math.hypot(x - px, y - py) < g.hw) return true;
      }
      return false;
    };

    let lastS = -1e9;
    for (let s = 15; s < total; s += PIER_SPAN_M) {   // 30m 标准跨
      let p = sampleAt(s);
      /* 墩位避下层车道：命中则沿桥向 ±8m 挪位，仍命中则跳过该墩（跨径拉长） */
      if (hitsGroundRoad(p.x, p.y)) {
        const alt = [s + 8, s - 8]
          .filter((ss) => ss > 6 && ss < total - 4)
          .map((ss) => sampleAt(ss))
          .find((q) => !hitsGroundRoad(q.x, q.y));
        if (!alt) continue;
        p = alt;
      }
      const h = p.z || 0;
      if (h < 0.8) continue;
      if (s - lastS < 24) continue;

      const pNext = sampleAt(Math.min(total, s + 1.0));
      const [tx, , tz] = worldToThree(p.x, p.y, h);
      const [tnx, , tnz] = worldToThree(pNext.x, pNext.y, pNext.z || h);
      const dx = tnx - tx, dz = tnz - tz;
      const dl = Math.hypot(dx, dz) || 1;
      const ux = dx / dl, uz = dz / dl;
      const nx = -uz, nz = ux;
      /* 盖梁长轴横桥向（法线方向），旧版误用切线导致盖梁沿路躺 */
      const rotY = directionToRotationY(nx, nz);
      const pipeDir = { x: nx, z: nz };

      /* 尺寸走 BridgeDims 同一真相源（halfW 含 0.6 路肩，扣回车道
         半宽口径）：梁底 = 桥面 - deckDepth，支座栈 0.25 + 盖梁
         落在梁底之下，不被箱梁吞掉。 */
      const deckHw = Math.max(0.4, halfW - 0.6);
      const dims = bridgeDims(deckHw);
      const pd = pierDims(deckHw);
      const beamBottom = h - dims.deckDepth;
      const colH = Math.max(0.5, beamBottom - BEARING_STACK_H - pd.capH + 0.15);
      if (deckHw < 5.5) {
        // 窄路面/单向匝道：独柱花瓶墩 + 锤头盖梁
        pierInstances.push({ tx, tz, h: colH, dia: pd.columnDia, pipeDir, single: true });
        if (capInstances) {
          capInstances.push({
            tx, ty: beamBottom - pd.capH / 2, tz,
            len: pd.capLen, h: pd.capH, w: pd.capW,
            bearingOff: pd.capLen * 0.30,
            rotY,
          });
        }
      } else {
        // 宽幅主线高架：双柱门式墩 + 连续盖梁（长收到腹板内侧）
        const colOffset = pd.colOffset;
        pierInstances.push({ tx: tx - nx * colOffset, tz: tz - nz * colOffset, h: colH, dia: pd.columnDia, pipeDir });
        pierInstances.push({ tx: tx + nx * colOffset, tz: tz + nz * colOffset, h: colH, dia: pd.columnDia, pipeDir });
        if (capInstances) {
          capInstances.push({
            tx, ty: beamBottom - pd.capH / 2, tz,
            len: pd.capLen, h: pd.capH, w: pd.capW,
            bearingOff: colOffset,
            rotY,
          });
        }
      }
      lastS = s;
    }
  }

  /** 4b. BridgeRamp：桥隧端点坡道渐变过渡（消除 6m 悬崖）几何收集 */
  function _collectBridgeRamps(edge, rampGeos, laneData = null) {
    const axis = computeEdgeAxis(edge, laneData);
    const nodes = (axis && axis.ok && axis.spine.length >= 2)
      ? axis.spine.map(c => threeToWorld(c.px, c.py, c.pz))
      : (edge.nodes || []).map((n) =>
        Array.isArray(n) ? [n[0] || 0, n[1] || 0, n[2] || 0]
          : [n.x || 0, n.y || 0, n.z || 0]);
    if (nodes.length < 2) return;

    const laneW = strictLaneWidth(edge);
    const lanes = Number(edge.lanes) || 2;
    const halfW = (axis && axis.ok && axis.halfWidth > 0 ? axis.halfWidth : (lanes * laneW) / 2) + 0.6;
    const RAMP_LEN = 30;
    const THRESHOLD = 2.0;

    const h0 = nodes[0][2] || 0;
    const h1 = nodes[1][2] || 0;
    const hEnd = nodes[nodes.length - 1][2] || 0;
    const hPrev = nodes[nodes.length - 2][2] || 0;

    if (Math.abs(h1 - h0) > THRESHOLD) {
      const geo = _createRampSegmentGeo(nodes, 0, 1, halfW, h0, RAMP_LEN);
      if (geo) rampGeos.push(geo);
    }
    if (Math.abs(hEnd - hPrev) > THRESHOLD) {
      const geo = _createRampSegmentGeo(nodes, nodes.length - 1, nodes.length - 2, halfW, hEnd, RAMP_LEN);
      if (geo) rampGeos.push(geo);
    }
  }

  function _createRampSegmentGeo(nodes, tipIdx, adjIdx, halfW, tipH, rampLen) {
    const tip = nodes[tipIdx], adj = nodes[adjIdx];
    if (!tip || !adj) return null;
    const dx = tip[0] - adj[0], dy = tip[1] - adj[1];
    const dl = Math.hypot(dx, dy) || 1;
    const ux = dx / dl, uy = dy / dl;
    const nx = -uy, ny = ux;

    const steps = 4;
    const invTile = 1 / ASPHALT_TILE_M;
    const positions = [];
    const uvs = [];
    const indices = [];
    for (let i = 0; i <= steps; i++) {
      const t = i / steps;
      const ex = tip[0] + ux * rampLen * t;
      const ey = tip[1] + uy * rampLen * t;
      const h = tipH * (1 - t);
      const [lx, , lz] = worldToThree(ex + nx * halfW, ey + ny * halfW, 0);
      const [rx, , rz] = worldToThree(ex - nx * halfW, ey - ny * halfW, 0);
      positions.push(lx, h, lz, rx, h, rz);
      uvs.push(lx * invTile, lz * invTile, rx * invTile, rz * invTile);
    }
    for (let i = 0; i < steps; i++) {
      const base = i * 2;
      indices.push(base, base + 1, base + 2, base + 1, base + 3, base + 2);
    }
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return geo;
  }

  /** 5. BarrierEndCap：防撞桶收集 */
  function _collectBarrierEndCaps(edge, byId, endpointLocs, endpointGrid, epCell, barrelLocs) {
    const entry = byId ? byId.get(String(edge.id)) : null;
    const nodes = (edge.nodes || []).map((n) =>
      Array.isArray(n) ? n : [n.x || 0, n.y || 0, n.z || 0]);
    if (nodes.length < 2) return;

    const isDeadEnd = (node) => {
      const [x, , z] = worldToThree(node[0] || 0, node[1] || 0, node[2] || 0);
      const cx = Math.floor(x / epCell), cz = Math.floor(z / epCell);
      for (let dx = -1; dx <= 1; dx++) {
        for (let dz = -1; dz <= 1; dz++) {
          const bucket = endpointGrid.get(`${cx + dx},${cz + dz}`);
          if (!bucket) continue;
          for (const ep of bucket) {
            if (ep.id === String(edge.id)) continue;
            if (Math.hypot(ep.x - x, ep.z - z) < DEAD_END_TOL_M) return false;
          }
        }
      }
      return true;
    };

    const startDead = entry ? entry.start == null : true;
    if (startDead && isDeadEnd(nodes[0])) {
      const [sx, , sz] = worldToThree(nodes[0][0] || 0, nodes[0][1] || 0, nodes[0][2] || 0);
      const [nx1, , nz1] = worldToThree(nodes[1][0] || 0, nodes[1][1] || 0, nodes[1][2] || 0);
      const tx = nx1 - sx, tz = nz1 - sz;
      const tl = Math.hypot(tx, tz) || 1;
      barrelLocs.push({ x: sx - (tz / tl) * 0.5, z: sz + (tx / tl) * 0.5 });
    }
    const endDead = entry ? entry.end == null : true;
    if (endDead && isDeadEnd(nodes[nodes.length - 1])) {
      const a = nodes[nodes.length - 2], b = nodes[nodes.length - 1];
      const [ax, , az] = worldToThree(a[0] || 0, a[1] || 0, a[2] || 0);
      const [bx, , bz] = worldToThree(b[0] || 0, b[1] || 0, b[2] || 0);
      const tx = bx - ax, tz = bz - az;
      const tl = Math.hypot(tx, tz) || 1;
      barrelLocs.push({ x: bx - (tz / tl) * 0.5, z: bz + (tx / tl) * 0.5 });
    }
  }

  /** 工具：获取 edge 起点（优先用 nodes[0]，否则用 length_m 累计）
   *  注意：scene_pub 输出的 nodes 是 ENU [x_ENU, y_North, z_Up] 三元组，
   *  ENU→THREE 翻转统一走 worldToThree（门禁强制，禁止手写裸 -y/交换 y/z）。
   *  返回 THREE 坐标 {x, y(up), z}。 */
  function _getEdgeStart(edge) {
    if (edge.nodes && edge.nodes.length >= 1) {
      const n = edge.nodes[0];
      if (Array.isArray(n)) {
        const [tx, ty, tz] = worldToThree(n[0] || 0, n[1] || 0, n[2] || 0);
        return { x: tx, y: ty, z: tz };
      }
      if (typeof n === 'object') {
        const [tx, ty, tz] = worldToThree(n.x || 0, n.y || 0, n.z || 0);
        return { x: tx, y: ty, z: tz };
      }
    }
    if (edge.start_x != null) {
      const [tx, ty, tz] = worldToThree(edge.start_x, edge.start_z || 0, 0);
      return { x: tx, y: ty, z: tz };
    }
    return null;
  }

  /** 工具：获取 edge 终点 */
  function _getEdgeEnd(edge) {
    if (edge.nodes && edge.nodes.length >= 2) {
      const n = edge.nodes[edge.nodes.length - 1];
      if (Array.isArray(n)) {
        const [tx, ty, tz] = worldToThree(n[0] || 0, n[1] || 0, n[2] || 0);
        return { x: tx, y: ty, z: tz };
      }
      if (typeof n === 'object') {
        const [tx, ty, tz] = worldToThree(n.x || 0, n.y || 0, n.z || 0);
        return { x: tx, y: ty, z: tz };
      }
    }
    if (edge.start_x != null) {
      const len = edge.length_m || 100;
      const h = edge.heading || 0;
      const [fex, fey] = forwardENU(h);
      const sx = edge.start_x + fex * len;
      const sy = (edge.start_z || 0) + fey * len;
      const [tx, ty, tz] = worldToThree(sx, sy, 0);
      return { x: tx, y: ty, z: tz };
    }
    return null;
  }

  function isBuilt() { return built; }
  function getGroup() { return group; }

  return { build, clear, isBuilt, getGroup };
}
