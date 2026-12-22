/**
 * RoadView.js — 路面 ribbon + 车道线 + 路肩 + 弯道/匝道支持
 *
 * P1 画质升级：
 *   - 沥青 PBR：程序化 CanvasTexture 生成 albedo + normal map（颗粒感）
 *   - 车道线：轻微 emissive 反光 + 虚线 bug 修复
 *   - 路肩/路缘石：道路两侧各一条浅色窄带
 *   - 城市道路：路缘石、人行道和草地绿化带分层，避免建筑直接落在沥青旁
 *
 * P2 弯道/匝道（2026-08）：
 *   - 边缘类型感知：road/ramp_curve/viaduct_highway/urban
 *   - 弯道：CatmullRomCurve3 多点采样，平滑法线
 *   - 匝道：单行道、窄路面、无黄色中心线、汇入区虚线标识
 *   - 汇入区：匝道汇入主路时渲染渐变虚线
 *
 * P3 匝道过渡（2026-08）：
 * - 平行贴合主路的入口/出口自动识别，生成加速/减速车道
 * - 梯形并道边界和导流 V 线全部沿局部曲线构造
 * - 普通端点转弯不触发，避免在城市路口错误绘制高速导流区
 *
 * 车道线手法移植自 docs/scene.html（materials + polygonOffset 防 z-fight），
 * 但几何由 road_network 数据驱动（沿采样中心线按横向偏移铺设）。
 * road_network 变化时重建，ego 位姿变化不重建。
 */

import { edgeSampleCount as adaptiveEdgeSampleCount } from '../math/Curve.js';
import { mergeGeometries } from '../math/GeometryMerge.js';
import { LANE_WIDTH, DEFAULT_LANES, EDGE_TYPE, isTunnelEdge, isGarageOrRampEdge, strictLaneWidth } from '../core/Constants.js';
export { strictLaneWidth }; // R19 单一真相源在 Constants，此处转发供 ConnectorView/测试
import { tangentToNormal, forwardENU, worldToThree } from '../math/Coord.js';
import { getTopology } from '../model/TopologyModel.js';
import { disposeOwned } from '../core/AssetFactory.js';
import { computeEdgeAxis, sampleCleanPolyline, offsetSpine as axisOffsetSpine, buildCumulative } from '../model/RoadAxis.js';
import { bridgeDims, FLANGE_DEPTH } from '../model/BridgeDims.js';
import { computeSubsurfaceCutouts, isAuthoritativeMap, setGroundAuthoritativeMode } from './GroundView.js';
import { SCENE } from '../theme/tokens.js';
import { MARKING } from '../theme/roadStyle.js';
import {
  applyLaneWear, applyWorldDetail, laneWearBucketSpec, CITY_PERF_BUDGET,
  makeConcreteTexture, makeCurbTexture,
  makeGrassTexture, makePavingTexture, makeWearTexture,
} from '../utils/ProceduralMaterials.js';

/* 配色全部来自 theme/tokens.js（P3 设计 token 单一事实源）：
 * 路面/匝道/路肩/人行道/路缘石五级明度拉开（16→20→33→51→66%）。 */
const ASPHALT_COLOR = SCENE.asphalt; // R2 提亮见 tokens.js
const SHOULDER_COLOR = SCENE.shoulder;
const CURB_COLOR = SCENE.curb;
const SIDEWALK_COLOR = SCENE.sidewalk;
const VERGE_COLOR = SCENE.verge;
const RAMP_COLOR = SCENE.rampSurface;
const TUNNEL_COLOR = SCENE.tunnel;

const LINE_W = 0.15;      // 车道线宽度 (m)
const EDGE_LINE_W = 0.20; // 路缘边线宽度 (m)，比车道线略宽以区分路边界
const EDGE_INSET = 0.25;  // 边线相对路缘内缩 (m)
const Y_ROAD = 0.10;      // 路面高度
const Y_MARK = 0.13;      // 车道线高度（略高于路面防 z-fight）
const Y_EDGE = 0.14;      // 路缘边线高度，略高于车道线确保远距离可见
const Y_SHOULDER = 0.08;  // 路肩高度（略低于路面）
const Y_SIDEWALK = 0.09;
const Y_CURB = 0.15;
const Y_VERGE = 0.03;
const SHOULDER_W = 0.6;   // 路肩宽度 (m)
const CURB_W = 0.18;
const SIDEWALK_W = 2.4;
const VERGE_W = 3.2;
const DASH = 3.0;         // 虚线段长 (m)
const GAP = 6.0;          // 虚线间隔 (m)

/* 弯道/匝道采样密度：主路多点曲线用 32，匝道用 24，直道 2 点用 24 */
const SAMPLES_CURVE = 32;
const SAMPLES_RAMP = 24;
const SAMPLES_STRAIGHT = 24;

/* 匝道渲染参数 */
const RAMP_LANE_W = 3.0;   // 匝道车道宽度略窄 (m)

const RAMP_SHOULDER_W = 0.4; // 匝道路肩略窄
const TAPER_DEFAULT_M = 90.0;
const TAPER_MIN_M = 35.0;
const TAPER_MAX_M = 160.0;
const RAMP_JOIN_DISTANCE_M = 24.0;
const OSM_SIDEWALK_W = 1.8;
const URBAN_OSM_TYPES = new Set([
  'urban', 'primary', 'secondary', 'tertiary',
  'residential', 'living_street', 'unclassified', 'trunk', 'service', 'road',
]);

/** 沥青纹理世界空间平铺尺度（米）：保证 10m 短路与 600m 长路颗粒密度严格一致 */
export const ASPHALT_TILE_M = 8.0;

// ═══════════════════════════════════════════════════════════
// 程序化沥青纹理（CanvasTexture，零外部资源，周期无缝 + 中性亮度调制）
// ═══════════════════════════════════════════════════════════

let _asphaltTex = null;
let _asphaltNormal = null;

function _buildAsphaltTextures() {
  if (_asphaltTex) return;
  // 在 Node.js 无头测试环境中，document 不可用，跳过纹理生成
  if (typeof document === 'undefined') return;

  const SIZE = 512;
  const MASK = SIZE - 1;
  const canvas = document.createElement('canvas');
  canvas.width = SIZE; canvas.height = SIZE;
  const ctx = canvas.getContext('2d');
  // jsdom 等无头环境有 document 但 canvas 无 2D 上下文（无 canvas 包），同样跳过
  if (!ctx || typeof ctx.getImageData !== 'function') return;

  // 基底：近白中性调制色（Three.js MeshStandardMaterial 会做 color * map 乘法，
  // 若基底填暗色 #24262b 会与 SCENE.asphalt 二次相乘压成纯黑死墨；近白调制让真实色相/明度由 token 精确控制）
  ctx.fillStyle = '#e8eaee';
  ctx.fillRect(0, 0, SIZE, SIZE);

  const imageData = ctx.getImageData(0, 0, SIZE, SIZE);
  // 无头 canvas 桩（tests/support Proxy ctx）只写不读：getImageData 返回空壳，
  // 读不回像素就放弃纹理（材质 map 为 null 也能正常渲染纯色沥青）
  if (!imageData || !imageData.data || !imageData.data.length) return;
  const data = imageData.data;

  // 确定性周期哈希噪声（双尺度玄武岩/石英骨料颗粒，边界天然无缝）
  const hash2 = (ix, iy, salt) => {
    let h = ((ix & MASK) * 374761393 + (iy & MASK) * 668265263 + salt * 1442695041) | 0;
    h = Math.imul(h ^ (h >>> 13), 1274126177);
    return ((h ^ (h >>> 16)) >>> 0) / 4294967296;
  };

  const heightMap = new Float32Array(SIZE * SIZE);
  for (let y = 0; y < SIZE; y++) {
    for (let x = 0; x < SIZE; x++) {
      // R7 去麻点：逐像素细噪 ±15 + 石英 spark 是近景砂纸感真源；
      // 沥青颗粒改由 2px/8px 平滑骨料承担，逐像素只留微幅。
      // R16 straight 细颗粒可辨：逐像素/2px 骨料对比回抬一档
      // （fine ±3.5→±5.5、med ±6.5→±8），俯视被 mip 平均
      // 不抬 top stdev，追尾前景颗粒可辨；coarse 不动防云团。
      const fine = (hash2(x, y, 1) - 0.5) * 11;
      const med = (hash2(x >> 1, y >> 1, 7) - 0.5) * 16;
      const coarse = (hash2(x >> 3, y >> 3, 19) - 0.5) * 12;
      const spark = hash2(x >> 1, y >> 1, 31) > 0.982 ? 8 : 0;
      const delta = fine + med + coarse + spark;
      const pi = (y * SIZE + x) * 4;
      const r = Math.max(170, Math.min(255, Math.round(232 + delta)));
      const g = Math.max(172, Math.min(255, Math.round(234 + delta)));
      const b = Math.max(176, Math.min(255, Math.round(238 + delta)));
      data[pi] = r;
      data[pi + 1] = g;
      data[pi + 2] = b;
      data[pi + 3] = 255;
      heightMap[y * SIZE + x] = g / 255;
    }
  }
  ctx.putImageData(imageData, 0, 0);

  _asphaltTex = new THREE.CanvasTexture(canvas);
  _asphaltTex.wrapS = THREE.RepeatWrapping;
  _asphaltTex.wrapT = THREE.RepeatWrapping;
  _asphaltTex.repeat.set(1, 1);  // 配合世界米制 UV（ASPHALT_TILE_M = 8m）
  _asphaltTex.anisotropy = 8;
  _asphaltTex.colorSpace = THREE.SRGBColorSpace;

  // 法线贴图：全图周期环绕 Sobel（消除旧版 x=0/511, y=0/511 未初始化导致的横向黑缝）
  const normalCanvas = document.createElement('canvas');
  normalCanvas.width = SIZE; normalCanvas.height = SIZE;
  const nctx = normalCanvas.getContext('2d');

  const out = new Uint8ClampedArray(SIZE * SIZE * 4);
  const strength = 2.2;
  for (let y = 0; y < SIZE; y++) {
    const ym = (y - 1 + SIZE) & MASK;
    const yp = (y + 1) & MASK;
    for (let x = 0; x < SIZE; x++) {
      const xm = (x - 1 + SIZE) & MASK;
      const xp = (x + 1) & MASK;
      const idx = y * SIZE + x;
      const tl = heightMap[ym * SIZE + xm];
      const t = heightMap[ym * SIZE + x];
      const tr = heightMap[ym * SIZE + xp];
      const l = heightMap[y * SIZE + xm];
      const r = heightMap[y * SIZE + xp];
      const bl = heightMap[yp * SIZE + xm];
      const b = heightMap[yp * SIZE + x];
      const br = heightMap[yp * SIZE + xp];

      const gx = (tr + 2 * r + br) - (tl + 2 * l + bl);
      const gy = (bl + 2 * b + br) - (tl + 2 * t + tr);

      const nx = -gx * strength;
      const ny = -gy * strength;
      const nz = 1.0;
      const len = Math.sqrt(nx * nx + ny * ny + nz * nz);

      const pi = idx * 4;
      out[pi] = Math.round(((nx / len) * 0.5 + 0.5) * 255);
      out[pi + 1] = Math.round(((ny / len) * 0.5 + 0.5) * 255);
      out[pi + 2] = Math.round(((nz / len) * 0.5 + 0.5) * 255);
      out[pi + 3] = 255;
    }
  }
  const normalImgData = new ImageData(out, SIZE, SIZE);
  nctx.putImageData(normalImgData, 0, 0);

  _asphaltNormal = new THREE.CanvasTexture(normalCanvas);
  _asphaltNormal.wrapS = THREE.RepeatWrapping;
  _asphaltNormal.wrapT = THREE.RepeatWrapping;
  _asphaltNormal.repeat.set(1, 1);
  _asphaltNormal.anisotropy = 8;
  if (THREE.NoColorSpace !== undefined) {
    _asphaltNormal.colorSpace = THREE.NoColorSpace;
  }
}

export function getAsphaltTexture() {
  _buildAsphaltTextures();
  return _asphaltTex;
}

export function getAsphaltNormalTexture() {
  _buildAsphaltTextures();
  return _asphaltNormal;
}

export function createRoadView(scene) {
  let roadGroup = new THREE.Group();
  scene.add(roadGroup);
  let built = false;
  let stats = { rampTransitions: 0 };
  let _topo = null;    // TopologyModel（P0 单一事实源，build 时按 hash 缓存共享）
  let _laneData = null; // P2 车道级 lane_data（MapData/预览注入，无则启发式兜底）
  let _axisByEdgeId = null; // build 周期内 computeEdgeAxis 缓存
  let _roadOccGrid = null;  // 同层相邻机动车道空间占用网格（防分幅路中央路缘石切入邻道）
  let _subsurfaceCutouts = []; // 地库/敞口斜坡挖空包围盒（防止路侧绿篱/人行道凌空封顶）
  let _totalEdges = 0;      // 当前路网总边数（大图细分与侧向几何预算分级）
  let _accessAnchors = [];  // 出入库/匝道接入口坐标（外缘实线自动留虚线开口）
  let _deadEnds = new Set(); // 无邻接孤端 'edgeIdx:start|end'（围裙判定，build 时算）
  let _apronLimits = new Map(); // 孤端 → 围裙截断长度 m（与其它 edge 走廊求交，R4）
  let _apronAllowed = false; // 仅合成场景外伸；权威地图不外伸（R3）
  let _hasFocus = false;
  let _focusX = 0;
  let _focusZ = 0;
  /* 标线材质引用（SR/BEV 科技风发光用）：build 时赋值，setMarkingEmissive 改。
   * real 风 emissiveIntensity=0（不发光，保持写实）；SR/BEV 风抬高配合 Bloom 辉光。 */
  let _whiteLineMat = null;
  let _yellowLineMat = null;
  let _asphaltMats = []; // R17 按 lane_width 分桶的沥青材质（天气调参全桶同步）
  let _rampMats = [];

  // 确保纹理已生成
  _buildAsphaltTextures();

  // ── 几何辅助 ──

  /** 从中心线样点（含法线）+ 半宽构建朝上的 ribbon 几何体（世界米制 UV）。
   *  centers: [{px,py,pz,nx,nz}]，法线在 XZ 平面。yOff: 抬高量。 */
  function ribbonGeo(centers, halfW, yOff) {
    if (centers.length < 2) return null;
    const positions = [], indices = [], uvs = [];
    const invTile = 1 / ASPHALT_TILE_M;
    let cumS = 0;
    for (let k = 0; k < centers.length; k++) {
      const c = centers[k];
      /* 逐站位半宽（lane_taper 楔形过渡段）：样点自带 c.hw 时以它为准，
         否则回退标量 halfW —— 普通道路行为零回归。 */
      const hw = (c && c.hw !== undefined) ? c.hw : halfW;
      if (k > 0) {
        const prev = centers[k - 1];
        cumS += Math.hypot(c.px - prev.px, (c.py || 0) - (prev.py || 0), c.pz - prev.pz);
      }
      /* 超高横坡 c.roll：横向 ±hw 两缘高程差 = 2*hw*roll（匝道弯道外侧抬高） */
      const roll = c.roll || 0;
      positions.push(c.px + c.nx * hw, c.py + yOff + roll * hw, c.pz + c.nz * hw);
      positions.push(c.px - c.nx * hw, c.py + yOff - roll * hw, c.pz - c.nz * hw);
      const v = cumS * invTile;
      uvs.push(-hw * invTile, v, hw * invTile, v);
    }
    const vertCount = positions.length / 3;
    for (let i = 0; i < vertCount - 2; i += 2) {
      indices.push(i, i + 2, i + 1);
      indices.push(i + 1, i + 2, i + 3);
    }
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return geo;
  }

  /** 从中心线样点 + 半宽构建高架桥：斜腹板梯形箱梁 + 悬臂翼缘 + Jersey 折面防撞墙。
   *  2026-12-22 观感重做（整体构成优先，对标真实高架照片）：
   *   - 截面尺寸全部走 model/BridgeDims 单一真相源：主线梁高 2.0m、
   *     匝道 1.6m、悬臂钳 1.75-3.5m（旧值梁高钳 1.6、悬臂 ~6.3m，
   *     是"细节对、拼一起不行"的比例病根）；
   *   - Jersey profile：下斜面（爬坡面）+ 折点 0.36m + 上直面，
   *     墙高 1.0m/底宽 0.5/顶宽 0.25（SA 级），压顶与墙面同色系微差
   *     （旧深色压顶带 0.34 太跳，真实压顶就是墙体混凝土）；
   *   - 顶点色 AO 克制：梁底 0.60（真实桥下是天光漫射灰，旧 0.42
   *     像涂黑），墙顶 0.92；
   *   - opts.collectors {shadow, joints, barrierPanel, barrierFrame,
   *     planting}：桥下影带/伸缩缝/声屏障/桥下绿化带几何收集，调用方合批；
   *   - c.roll 超高横坡逐站位继承（路面/墙/箱梁同倾）。
   *  centers: [{px,py,pz,nx,nz,roll?}], halfW: 道路半宽 (m),
   *  edgeId: 所属道路 ID（做路口与邻道路缘裁剪） */
  function bridgeDeckGeo(centers, halfW, edgeId = null, opts = null) {
    if (!centers || centers.length < 2) return null;
    const positions = [], indices = [], uvs = [], colors = [];
    const flangeDepth = FLANGE_DEPTH;   // 翼缘根部厚 0.28（顶板+铺装）
    const wallHeight = 1.0;                    // 防撞墙高（路面以上，真实 1.0-1.1）
    const wallTop = Y_ROAD + wallHeight;
    const wallBaseW = 0.50;                    // Jersey 底宽
    const wallTopW = 0.25;                     // Jersey 顶宽
    const kinkH = Y_ROAD + 0.36;               // 折点高（F 型折点 0.33-0.38）
    const kinkInset = 0.30;                    // 折点距外立面
    /* skipSide：+1 = 不画法线右侧（切向右侧）防撞墙，-1 = 不画左侧。
       lane_taper 楔形过渡段的锚边侧与相邻道路共用一条边，那一侧没有防撞墙。 */
    const skipSide = opts && opts.skipSide ? opts.skipSide : 0;
    const collectors = opts && opts.collectors ? opts.collectors : null;
    /* 逐站位尺寸（lane_taper 楔形过渡段 c.hw 存在时以它为准，否则用标量 halfW）。
       楔形额外把底板宽钳到 ≤ totalW，避免鼻端箱梁比桥面还宽。 */
    const dimsAt = (c) => bridgeDims((c && c.hw !== undefined) ? c.hw : halfW);

    /* 截面 18 点/站位（off 横向偏移，dy 相对中心线高程，shade 顶点色 AO）：
       0/1 梁底左右，2/3 翼缘底外缘，4/5 外立面滴水槽，6/7 墙顶外（外立面），
       8/9 压顶内缘，10/11 Jersey 折点，12/13 墙基内缘，14/15 外立面路面高程带，
       16/17 压顶外缘（深色副本，压顶带与外立面明度分离） */
    for (let k = 0; k < centers.length; k++) {
      const c = centers[k];
      const py = c.py;
      const nx = c.nx, nz = c.nz;
      const px = c.px, pz = c.pz;
      const roll = c.roll || 0;
      const { totalW, bottomW, deckDepth } = dimsAt(c);
      const ring = [
        [-bottomW, -deckDepth, 0.60], [bottomW, -deckDepth, 0.60],
        [-totalW, -flangeDepth, 0.68], [totalW, -flangeDepth, 0.68],
        [-(totalW - 0.03), 0.55, 0.64], [(totalW - 0.03), 0.55, 0.64],
        [-totalW, wallTop, 0.92], [totalW, wallTop, 0.92],
        [-(totalW - wallTopW), wallTop, 0.88], [(totalW - wallTopW), wallTop, 0.88],
        [-(totalW - kinkInset), kinkH, 0.98], [(totalW - kinkInset), kinkH, 0.98],
        [-(totalW - wallBaseW), Y_ROAD, 0.78], [(totalW - wallBaseW), Y_ROAD, 0.78],
        [-totalW, Y_ROAD, 0.84], [totalW, Y_ROAD, 0.84],
        [-totalW, wallTop, 0.90], [totalW, wallTop, 0.90],
      ];
      for (const [off, dy, shade] of ring) {
        positions.push(px + nx * off, py + dy + roll * off, pz + nz * off);
        uvs.push(off * 0.25, k);
        /* 梁底/腹板下部偏冷暗（天光遮蔽），墙面微暖；只调明度不改材质基色 */
        colors.push(shade, shade * 0.995, shade * (shade < 0.65 ? 1.02 : 0.985));
      }
    }

    const segs = centers.length - 1;
    for (let k = 0; k < segs; k++) {
      const b0 = k * 18;
      const b1 = (k + 1) * 18;
      const c0 = centers[k];
      const c1 = centers[k + 1];

      // 匝道接地过渡段（高程 < 0.35m）不再绘制地下箱梁与防撞侧墙，避免与地面道路/路口穿插
      if (Math.max(c0.py || 0, c1.py || 0) < 0.35) {
        continue;
      }

      // 底板 (0-1)
      indices.push(b0 + 0, b1 + 0, b0 + 1);
      indices.push(b0 + 1, b1 + 0, b1 + 1);

      // 左斜腹板 (0-2)
      indices.push(b0 + 0, b0 + 2, b1 + 0);
      indices.push(b1 + 0, b0 + 2, b1 + 2);

      // 右斜腹板 (1-3)
      indices.push(b0 + 1, b1 + 1, b0 + 3);
      indices.push(b0 + 3, b1 + 1, b1 + 3);

      // 护栏侧墙生成判定：路口内或侵入邻道时坚决不画侧墙，防止匝道/立交并线穿路
      let allowLeftWall = true;
      let allowRightWall = true;
      const d0 = dimsAt(c0), d1 = dimsAt(c1);
      if (skipSide === -1) allowLeftWall = false;
      if (skipSide === 1) allowRightWall = false;
      if (edgeId != null && _topo) {
        const inJunc0 = _topo.pointInJunction(edgeId, c0.px, c0.pz) || _topo.nearJunction(c0.px, c0.pz, 1.0);
        const inJunc1 = _topo.pointInJunction(edgeId, c1.px, c1.pz) || _topo.nearJunction(c1.px, c1.pz, 1.0);
        if (inJunc0 || inJunc1) {
          allowLeftWall = false;
          allowRightWall = false;
        }
      }
      if (allowLeftWall && edgeId != null) {
        const lx0 = c0.px - c0.nx * d0.totalW, lz0 = c0.pz - c0.nz * d0.totalW;
        const lx1 = c1.px - c1.nx * d1.totalW, lz1 = c1.pz - c1.nz * d1.totalW;
        if (!isClearOfOtherRoads(edgeId, c0.py || 0, lx0, lz0, 0.5) ||
          !isClearOfOtherRoads(edgeId, c1.py || 0, lx1, lz1, 0.5)) {
          allowLeftWall = false;
        }
      }
      if (allowRightWall && edgeId != null) {
        const rx0 = c0.px + c0.nx * d0.totalW, rz0 = c0.pz + c0.nz * d0.totalW;
        const rx1 = c1.px + c1.nx * d1.totalW, rz1 = c1.pz + c1.nz * d1.totalW;
        if (!isClearOfOtherRoads(edgeId, c0.py || 0, rx0, rz0, 0.5) ||
          !isClearOfOtherRoads(edgeId, c1.py || 0, rx1, rz1, 0.5)) {
          allowRightWall = false;
        }
      }

      /* 左墙：外立面三带（翼缘底→路面高程→滴水槽→墙顶）+ 压顶 + Jersey 内折面 */
      if (allowLeftWall) {
        const quadL = (p, q) => {
          indices.push(b0 + p, b0 + q, b1 + p);
          indices.push(b1 + p, b0 + q, b1 + q);
        };
        quadL(2, 14); quadL(14, 4); quadL(4, 6);
        quadL(16, 8);                       // 压顶深色带
        indices.push(b0 + 12, b1 + 12, b0 + 10);   // 下斜面（爬坡面）
        indices.push(b1 + 12, b1 + 10, b0 + 10);
        indices.push(b0 + 10, b1 + 10, b0 + 8);    // 上直面
        indices.push(b1 + 10, b1 + 8, b0 + 8);
      }

      /* 右墙：镜像 */
      if (allowRightWall) {
        const quadR = (p, q) => {
          indices.push(b0 + p, b1 + p, b0 + q);
          indices.push(b0 + q, b1 + p, b1 + q);
        };
        quadR(3, 15); quadR(15, 5); quadR(5, 7);
        quadR(9, 17);                       // 压顶深色带
        indices.push(b0 + 13, b0 + 11, b1 + 13);   // 下斜面
        indices.push(b0 + 11, b1 + 11, b1 + 13);
        indices.push(b0 + 11, b0 + 9, b1 + 11);    // 上直面
        indices.push(b0 + 9, b1 + 9, b1 + 11);
      }
    }

    /* 端面封口：箱梁两端原本是敞开的空腔，桥头与匝道并入处能直接
     * 看进梁体内部（表现为「断头」）。首尾各补一块封端板：顶边压到路面高度
     * （Y_ROAD），不遮挡接续道路；绕序按外法线方向判定，正反面都对。 */
    const capEnds = [0, centers.length - 1];
    for (const k of capEnds) {
      const c = centers[k];
      if ((c.py || 0) < 0.35) continue;      // 接地过渡段本来就不画箱梁
      const ref = centers[k === 0 ? 1 : centers.length - 2];
      let ox = c.px - ref.px, oz = c.pz - ref.pz;   // 指向梁体之外
      const ol = Math.hypot(ox, oz) || 1;
      ox /= ol; oz /= ol;
      const { totalW, bottomW, deckDepth } = dimsAt(c);
      const roll = c.roll || 0;
      const base = positions.length / 3;
      const ring = [
        [-bottomW, -deckDepth], [bottomW, -deckDepth],
        [totalW, -flangeDepth], [totalW, Y_ROAD],
        [-totalW, Y_ROAD], [-totalW, -flangeDepth],
      ];
      for (const [off, dy] of ring) {
        positions.push(c.px + c.nx * off, c.py + dy + roll * off, c.pz + c.nz * off);
        uvs.push(0.5, 0.5);
        colors.push(0.66, 0.655, 0.65);
      }
      for (let i = 1; i < ring.length - 1; i++) {
        const a = base, b = base + i, d = base + i + 1;
        const ax = positions[a * 3], ay = positions[a * 3 + 1], az = positions[a * 3 + 2];
        const ux = positions[b * 3] - ax, uy = positions[b * 3 + 1] - ay, uz = positions[b * 3 + 2] - az;
        const vx = positions[d * 3] - ax, vy = positions[d * 3 + 1] - ay, vz = positions[d * 3 + 2] - az;
        const nxw = uy * vz - uz * vy, nzw = ux * vy - uy * vx;
        if (nxw * ox + nzw * oz >= 0) indices.push(a, b, d);
        else indices.push(a, d, b);
      }
    }

    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setAttribute('color', new THREE.Float32BufferAttribute(colors, 3));
    geo.setIndex(indices);
    geo.computeVertexNormals();

    if (collectors) {
      const shadow = bridgeShadowGeo(centers, dimsAt);
      if (shadow) collectors.shadow.push(shadow);
      const joints = bridgeJointGeo(centers, dimsAt, skipSide);
      if (joints) collectors.joints.push(joints);
      const barrier = bridgeSoundBarrierGeo(centers, halfW, dimsAt, skipSide);
      if (barrier) {
        collectors.barrierPanel.push(barrier.panel);
        collectors.barrierFrame.push(barrier.frame);
      }
      const planting = bridgeUnderPlantingGeo(centers, halfW, dimsAt, edgeId);
      if (planting) collectors.planting.push(planting);
    }
    return geo;
  }

  /** 桥下影带：沿中心线贴地暗带（宽 = 翼缘全宽 + 3.2m 羽化），顶点 alpha
   *  横向渐变（中心 0.32 → 边缘 0）、随桥高淡入（接地段无影）。
   *  真实照片桥下是柔和暗带 + 地面反光，不是涂黑的硬带（旧中心
   *  0.44 太重）；无真实阴影档位（low 关 shadow map）下治桥底与
   *  地面同亮的大平面，有真实阴影时只做环境遮蔽补强。 */
  function bridgeShadowGeo(centers, dimsAt) {
    const frac = [-1, -0.78, -0.45, 0.45, 0.78, 1];
    const alpha0 = [0, 0.16, 0.32, 0.32, 0.16, 0];
    const positions = [], indices = [], uvs = [], colors = [];
    const fadeAt = (py) => Math.max(0, Math.min(1, ((py || 0) - 1.8) / 3.5));
    for (let k = 0; k < centers.length; k++) {
      const c = centers[k];
      const { totalW } = dimsAt(c);
      const half = totalW + 1.6;
      const fade = fadeAt(c.py);
      for (let j = 0; j < frac.length; j++) {
        const off = frac[j] * half;
        positions.push(c.px + c.nx * off, 0.055, c.pz + c.nz * off);
        uvs.push(frac[j], k);
        colors.push(0.05, 0.055, 0.06, alpha0[j] * fade);
      }
    }
    for (let k = 0; k < centers.length - 1; k++) {
      if (fadeAt(centers[k].py) <= 0.01 && fadeAt(centers[k + 1].py) <= 0.01) continue;
      const b0 = k * frac.length;
      const b1 = (k + 1) * frac.length;
      for (let j = 0; j < frac.length - 1; j++) {
        indices.push(b0 + j, b1 + j, b0 + j + 1);
        indices.push(b0 + j + 1, b1 + j, b1 + j + 1);
      }
    }
    if (!indices.length) return null;
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setAttribute('color', new THREE.Float32BufferAttribute(colors, 4));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return geo;
  }

  /** 伸缩缝暗线：每 ~105m 一道横向暗带（桥面）+ 两侧墙面竖条，
   *  真实联长 84-134m、80/120 型缝宽 0.08-0.12m（暗带总宽 0.12，
   *  旧 0.36 像一道沟）；合并成单几何，调用方单 mesh 绘制。 */
  function bridgeJointGeo(centers, dimsAt, skipSide) {
    const JOINT_SPACING_M = 105;
    const positions = [], indices = [], uvs = [];
    const cum = [0];
    for (let k = 1; k < centers.length; k++) {
      cum.push(cum[k - 1] + Math.hypot(
        centers[k].px - centers[k - 1].px, centers[k].pz - centers[k - 1].pz));
    }
    const total = cum[cum.length - 1];
    const quad = (pts) => {
      const base = positions.length / 3;
      for (const pt of pts) {
        positions.push(pt[0], pt[1], pt[2]);
        uvs.push(0, 0);
      }
      indices.push(base, base + 1, base + 2, base, base + 2, base + 3);
    };
    for (let s = JOINT_SPACING_M; s < total - 6; s += JOINT_SPACING_M) {
      let i = 1;
      while (i < cum.length && cum[i] < s) i++;
      if (i >= centers.length) break;
      const a = centers[i - 1], b = centers[i];
      const t = (s - cum[i - 1]) / ((cum[i] - cum[i - 1]) || 1);
      const c = {
        px: a.px + (b.px - a.px) * t,
        py: (a.py || 0) + ((b.py || 0) - (a.py || 0)) * t,
        pz: a.pz + (b.pz - a.pz) * t,
        nx: a.nx + (b.nx - a.nx) * t,
        nz: a.nz + (b.nz - a.nz) * t,
        roll: (a.roll || 0) + ((b.roll || 0) - (a.roll || 0)) * t,
      };
      if (a.hw !== undefined || b.hw !== undefined) {
        c.hw = (a.hw !== undefined ? a.hw : 0) + ((b.hw !== undefined ? b.hw : 0) - (a.hw !== undefined ? a.hw : 0)) * t;
      }
      if (c.py < 0.35) continue;
      const nl = Math.hypot(c.nx, c.nz) || 1;
      c.nx /= nl; c.nz /= nl;
      const tx = c.nz, tz = -c.nx;   // 切线（n=(-tz,tx) 的逆）
      const { totalW } = dimsAt(c);
      const ptAt = (off, dy, along) => [
        c.px + c.nx * off + tx * along,
        c.py + dy + c.roll * off,
        c.pz + c.nz * off + tz * along,
      ];
      const deckHalf = totalW - 0.55;
      quad([ptAt(-deckHalf, Y_ROAD + 0.02, -0.06), ptAt(deckHalf, Y_ROAD + 0.02, -0.06),
        ptAt(deckHalf, Y_ROAD + 0.02, 0.06), ptAt(-deckHalf, Y_ROAD + 0.02, 0.06)]);
      for (const side of [-1, 1]) {
        if (skipSide === side) continue;
        const off = side * (totalW - 0.32);
        quad([ptAt(off, 0.12, -0.05), ptAt(off, 0.12, 0.05),
          ptAt(off, Y_ROAD + 0.98, 0.05), ptAt(off, Y_ROAD + 0.98, -0.05)]);
      }
    }
    if (!indices.length) return null;
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return geo;
  }

  /** 声屏障（场景密度/远近层次）：国内高架居民区段常见半透明声屏障，
   *  只在主线（hw>=8）北侧中段（弧长 32%-68%）克制地加一段——
   *  透明板 + 深灰钢骨架（立柱每 ~4m + 顶梁），总高桥面以上 3.2m
   *  （防撞墙 1.0 + 板 2.2），立在墙顶内侧。北侧 = ENU +y = THREE -z，
   *  按整段平均法线 z 分量定侧，弯道上不翻面。返回 {panel, frame}
   *  两份合并几何（各单 mesh），不满足条件返回 null。 */
  function bridgeSoundBarrierGeo(centers, halfW, dimsAt, skipSide) {
    if (halfW < 8 || centers.length < 4) return null;
    const cum = [0];
    for (let k = 1; k < centers.length; k++) {
      cum.push(cum[k - 1] + Math.hypot(
        centers[k].px - centers[k - 1].px, centers[k].pz - centers[k - 1].pz));
    }
    const total = cum[cum.length - 1];
    if (total < 180) return null;
    let avgNz = 0;
    for (const c of centers) avgNz += c.nz;
    if (Math.abs(avgNz) < centers.length * 0.25) return null; // 南北向主线不硬分侧
    const side = avgNz > 0 ? -1 : 1;   // offset 方向 z 分量为负 = 北侧
    if (skipSide === side) return null;
    const s0 = total * 0.32, s1 = total * 0.68;
    const topDy = Y_ROAD + 3.2;
    const botDy = Y_ROAD + 0.95;
    const panelPos = [], panelIdx = [], panelUv = [];
    const framePos = [], frameIdx = [], frameUv = [];
    const pushQuad = (pos, idx, uv, pts) => {
      const base = pos.length / 3;
      for (const pt of pts) { pos.push(pt[0], pt[1], pt[2]); uv.push(0, 0); }
      idx.push(base, base + 1, base + 2, base, base + 2, base + 3);
    };
    const ptAt = (c, dy) => {
      const { totalW } = dimsAt(c);
      const off = side * (totalW - 0.16);
      return [c.px + c.nx * off, c.py + dy + (c.roll || 0) * off, c.pz + c.nz * off];
    };
    let prev = null;
    let nextPostS = s0;
    for (let k = 0; k < centers.length; k++) {
      const c = centers[k];
      if (cum[k] < s0 || cum[k] > s1 || (c.py || 0) < 3) { prev = null; continue; }
      const bot = ptAt(c, botDy), top = ptAt(c, topDy);
      if (prev) {
        pushQuad(panelPos, panelIdx, panelUv, [prev.bot, bot, top, prev.top]);
        /* 顶梁：沿板顶的深灰横梁带 */
        const prevRail = [prev.top[0], prev.top[1] - 0.09, prev.top[2]];
        const rail = [top[0], top[1] - 0.09, top[2]];
        pushQuad(framePos, frameIdx, frameUv, [prevRail, rail, top, prev.top]);
      }
      if (cum[k] >= nextPostS) {
        nextPostS = cum[k] + 4;
        const tx = c.nz, tz = -c.nx;
        const w = 0.07;
        pushQuad(framePos, frameIdx, frameUv, [
          [bot[0] - tx * w, bot[1] - 0.1, bot[2] - tz * w],
          [bot[0] + tx * w, bot[1] - 0.1, bot[2] + tz * w],
          [top[0] + tx * w, top[1], top[2] + tz * w],
          [top[0] - tx * w, top[1], top[2] - tz * w],
        ]);
      }
      prev = { bot, top };
    }
    if (!panelIdx.length) return null;
    const mk = (pos, idx, uv) => {
      const g = new THREE.BufferGeometry();
      g.setAttribute('position', new THREE.Float32BufferAttribute(pos, 3));
      g.setAttribute('uv', new THREE.Float32BufferAttribute(uv, 2));
      g.setIndex(idx);
      g.computeVertexNormals();
      return g;
    };
    return { panel: mk(panelPos, panelIdx, panelUv), frame: mk(framePos, frameIdx, frameUv) };
  }

  /** 桥下中央绿化带（场景密度）：主线桥下双柱之间是国内高架标配的
   *  中央种植带，治"桥下空旷大平面"。只在主线（hw>=8）、桥高 >=3m
   *  且地面无交叉道路时铺（地面占用网格判定，交叉口自动断开），
   *  宽收到双柱内侧（半宽 <=4.4m），贴地 0.04m 草纹带。 */
  function bridgeUnderPlantingGeo(centers, halfW, dimsAt, edgeId) {
    if (halfW < 8 || centers.length < 2) return null;
    const positions = [], indices = [], uvs = [];
    let cumS = 0;
    for (let k = 0; k < centers.length; k++) {
      const c = centers[k];
      if (k > 0) {
        cumS += Math.hypot(c.px - centers[k - 1].px, c.pz - centers[k - 1].pz);
      }
      const { bottomW } = dimsAt(c);
      const half = Math.max(2.5, Math.min(4.4, bottomW * 0.55));
      positions.push(c.px + c.nx * half, 0.04, c.pz + c.nz * half);
      positions.push(c.px - c.nx * half, 0.04, c.pz - c.nz * half);
      uvs.push(-half / 6, cumS / 6, half / 6, cumS / 6);
    }
    for (let k = 0; k < centers.length - 1; k++) {
      const a = centers[k], b = centers[k + 1];
      if (Math.min(a.py || 0, b.py || 0) < 3) continue;
      if (edgeId != null) {
        const mx = (a.px + b.px) * 0.5, mz = (a.pz + b.pz) * 0.5;
        if (!isClearOfOtherRoads(edgeId, 0, mx, mz, 2.0)) continue;
      }
      const b0 = k * 2;
      indices.push(b0, b0 + 2, b0 + 1, b0 + 1, b0 + 2, b0 + 3);
    }
    if (!indices.length) return null;
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return geo;
  }

  /** 从中心线样点 + 半宽构建隧道洞身衬砌结构（两侧深色侧墙 + 顶部拱顶板）。 */
  function tunnelStructureGeo(centers, halfW) {
    if (!centers || centers.length < 2) return null;
    const positions = [], indices = [], uvs = [];
    const wallThick = 0.35;
    const wallH = 5.2;

    for (let k = 0; k < centers.length; k++) {
      const c = centers[k];
      const py = c.py;
      const totalW = ((c && c.hw !== undefined) ? c.hw : halfW) + SHOULDER_W + 0.3;
      const nx = c.nx, nz = c.nz;
      const px = c.px, pz = c.pz;

      // 0: 左外底
      positions.push(px - nx * (totalW + wallThick), py, pz - nz * (totalW + wallThick));
      // 1: 左内底
      positions.push(px - nx * totalW, py, pz - nz * totalW);
      // 2: 左内顶
      positions.push(px - nx * totalW, py + wallH, pz - nz * totalW);
      // 3: 左外顶
      positions.push(px - nx * (totalW + wallThick), py + wallH + wallThick, pz - nz * (totalW + wallThick));
      // 4: 右外顶
      positions.push(px + nx * (totalW + wallThick), py + wallH + wallThick, pz + nz * (totalW + wallThick));
      // 5: 右内顶
      positions.push(px + nx * totalW, py + wallH, pz + nz * totalW);
      // 6: 右内底
      positions.push(px + nx * totalW, py, pz + nz * totalW);
      // 7: 右外底
      positions.push(px + nx * (totalW + wallThick), py, pz + nz * (totalW + wallThick));

      uvs.push(0, k, 0.1, k, 0.1, k + 1, 0, k + 1, 1, k + 1, 0.9, k + 1, 0.9, k, 1, k);
    }

    const segs = centers.length - 1;
    for (let k = 0; k < segs; k++) {
      const b0 = k * 8;
      const b1 = (k + 1) * 8;

      // 左内侧墙 (1-2)
      indices.push(b0 + 1, b0 + 2, b1 + 1);
      indices.push(b1 + 1, b0 + 2, b1 + 2);

      // 右内侧墙 (6-5)
      indices.push(b0 + 6, b1 + 6, b0 + 5);
      indices.push(b0 + 5, b1 + 6, b1 + 5);

      // 内顶板 (2-5)
      indices.push(b0 + 2, b0 + 5, b1 + 2);
      indices.push(b1 + 2, b0 + 5, b1 + 5);

      // 外顶板 (3-4)
      indices.push(b0 + 3, b1 + 3, b0 + 4);
      indices.push(b0 + 4, b1 + 3, b1 + 4);
    }

    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return geo;
  }

  /* 阶段5 瓦片合批（支撑震撼大图）：按 500m 网格分桶，每桶独立 mesh
   * （自带包围球）→ three 默认 frustumCulled 跳过屏外 tile，大图缩放/
   * 平移不再全量绘制。材质按表面类型各一份，跨 tile 共享、重建时幂等 dispose。
   * 网格原点偏半格：世界 (0,0) 落在 tile 内部。否则沿 z=0 的 demo 中心线
   * 会把双黄左右缘（z≈±0.12）拆进 0:0 与 0:-1，合批断言假红。 */
  const TILE_SIZE_M = 500;
  const TILE_ORIGIN = TILE_SIZE_M * 0.5;
  function tileKey(cx, cz) {
    return Math.floor((cx + TILE_ORIGIN) / TILE_SIZE_M) + ':'
      + Math.floor((cz + TILE_ORIGIN) / TILE_SIZE_M);
  }
  function addMergedByTile(geometries, material, renderOrder = 0, attributes = null) {
    if (!geometries || !geometries.length) return 0;
    const buckets = new Map();
    for (const g of geometries) {
      g.computeBoundingBox();
      const bb = g.boundingBox;
      const cx = (bb.min.x + bb.max.x) * 0.5;
      const cz = (bb.min.z + bb.max.z) * 0.5;
      const key = tileKey(cx, cz);
      let b = buckets.get(key);
      if (!b) { b = []; buckets.set(key, b); }
      b.push(g);
    }
    let meshCount = 0;
    for (const b of buckets.values()) {
      const merged = mergeGeometries(b, attributes || undefined);
      if (!merged) continue;
      const mesh = new THREE.Mesh(merged, material);
      mesh.name = material.name || ''; // R18 Draw 归因：mesh 名=材质名
      mesh.receiveShadow = true;
      mesh.frustumCulled = true;   // 屏外 tile 自动跳过
      if (renderOrder) mesh.renderOrder = renderOrder;
      roadGroup.add(mesh);
      meshCount++;
    }
    return meshCount;
  }

  /** 把中心线整体横向偏移 d（委托 RoadAxis.offsetSpine 单一实现：曲率钳制 + 前向单调防回折环结）。 */
  function offsetSpine(spine, d, hwOverride) {
    return axisOffsetSpine(spine, d, hwOverride);
  }

  /** 沿 spine 按弧长比例插值样点 */
  function sampleSpineAt(spine, cum, s) {
    const total = cum[cum.length - 1];
    if (s <= 0) return spine[0];
    if (s >= total) return spine[spine.length - 1];
    let i = 1; while (i < cum.length && cum[i] < s) i++;
    const t = (s - cum[i - 1]) / ((cum[i] - cum[i - 1]) || 1);
    const a = spine[i - 1], b = spine[i];
    const out = {
      px: a.px + (b.px - a.px) * t, py: a.py + (b.py - a.py) * t,
      pz: a.pz + (b.pz - a.pz) * t, nx: a.nx + (b.nx - a.nx) * t,
      nz: a.nz + (b.nz - a.nz) * t,
    };
    if (a.hw !== undefined || b.hw !== undefined) {
      const hwA = a.hw !== undefined ? a.hw : 0;
      const hwB = b.hw !== undefined ? b.hw : 0;
      out.hw = hwA + (hwB - hwA) * t;
    }
    if (a.roll || b.roll) out.roll = (a.roll || 0) + ((b.roll || 0) - (a.roll || 0)) * t;
    return out;
  }

  /** 实线：沿偏移中心线铺一条连续窄 ribbon */
  function solidLine(spine, d) {
    return ribbonGeo(offsetSpine(spine, d, LINE_W / 2), LINE_W / 2, Y_MARK);
  }

  /** 路缘边线（实线，比车道线略宽略高，远距离可见） */
  function edgeLine(spine, d) {
    return ribbonGeo(offsetSpine(spine, d, EDGE_LINE_W / 2), EDGE_LINE_W / 2, Y_EDGE);
  }

  /** 外缘边线：若靠近出入库/汇入匝道锚点，则自动将该段改为白色引导虚线开口 */
  function pushEdgeLineWithAccessOpenings(outGeos, seg, d) {
    if (_accessAnchors.length > 0 && seg && seg.length >= 2) {
      const off = offsetSpine(seg, d, EDGE_LINE_W / 2);
      const cum = buildCumulative(off);
      const total = cum[cum.length - 1];
      const holes = [];
      for (const a of _accessAnchors) {
        let bestDist = Infinity, bestS = -1;
        for (let k = 0; k < off.length; k++) {
          const dist = Math.hypot(off[k].px - a.px, off[k].pz - a.pz);
          if (dist < bestDist) { bestDist = dist; bestS = cum[k]; }
        }
        if (bestDist < 24.0 && bestS >= 0) {
          const half = a.halfLen || 22.0;
          holes.push([Math.max(0, bestS - half), Math.min(total, bestS + half)]);
        }
      }
      if (holes.length > 0) {
        holes.sort((x, y) => x[0] - y[0]);
        let cur = 0;
        for (const [hs, he] of holes) {
          if (hs > cur + 0.5) {
            const sub = off.filter((_, idx) => cum[idx] >= cur && cum[idx] <= hs);
            if (sub.length >= 2) {
              const g = ribbonGeo(sub, EDGE_LINE_W / 2, Y_EDGE);
              if (g) outGeos.push(g);
            }
          }
          for (const dg of dashedLineInRange(seg, d, hs, he)) outGeos.push(dg);
          cur = Math.max(cur, he);
        }
        if (cur < total - 0.5) {
          const sub = off.filter((_, idx) => cum[idx] >= cur);
          if (sub.length >= 2) {
            const g = ribbonGeo(sub, EDGE_LINE_W / 2, Y_EDGE);
            if (g) outGeos.push(g);
          }
        }
        return 1;
      }
    }
    const g = edgeLine(seg, d);
    if (g) { outGeos.push(g); return 1; }
    return 0;
  }

  /** 虚线：沿偏移中心线按弧长 march，每 (DASH+GAP) 铺一段。
   *  2026-08 P1：整条虚线的所有段**合并成一个 BufferGeometry**（每段一个 quad，
   *  共享一个 geo）——旧实现每段各建一个 BufferGeometry，OSM 491 路 × 多虚线 ×
   *  每路几十段 ≈ 数万 geo + 数万次 computeVertexNormals，RoadView.build 占
   *  SceneDirector.update 87%（~3s）。合批后每条虚线 1 个 geo。 */
  function dashedLine(spine, d) {
    const centers = offsetSpine(spine, d);
    const cum = buildCumulative(centers);
    const total = cum[cum.length - 1];
    const positions = [], indices = [], uvs = [];
    const hw = LINE_W / 2;
    let quads = 0;
    for (let s = 0; s < total; s += DASH + GAP) {
      const end = Math.min(s + DASH, total);
      if (end - s < 0.1) continue;
      const a = sampleSpineAt(centers, cum, s);
      const b = sampleSpineAt(centers, cum, end);
      const nx = a.nx, nz = a.nz;   // 用起点的法线（段很短，法线变化可忽略）
      const base = positions.length / 3;
      positions.push(a.px + nx * hw, a.py + Y_MARK, a.pz + nz * hw);
      positions.push(a.px - nx * hw, a.py + Y_MARK, a.pz - nz * hw);
      positions.push(b.px + nx * hw, b.py + Y_MARK, b.pz + nz * hw);
      positions.push(b.px - nx * hw, b.py + Y_MARK, b.pz - nz * hw);
      uvs.push(0, 0, 1, 0, 0, 1, 1, 1);
      indices.push(base, base + 2, base + 1, base + 1, base + 2, base + 3);
      quads++;
    }
    if (quads === 0) return [];
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return [geo];
  }

  /** 在指定弧长范围 [rangeStart, rangeEnd) 内生成虚线（同样合批成单 geo） */
  function dashedLineInRange(spine, d, rangeStart, rangeEnd) {
    const centers = offsetSpine(spine, d);
    const cum = buildCumulative(centers);
    const total = cum[cum.length - 1];
    const rs = Math.max(0, rangeStart);
    const re = Math.min(total, rangeEnd);
    if (rs >= re) return [];

    const positions = [], indices = [], uvs = [];
    const hw = LINE_W / 2;
    const pattern = DASH + GAP;
    let quads = 0;
    let s = Math.floor(rs / pattern) * pattern;
    for (; s < re; s += pattern) {
      const end = Math.min(s + DASH, re);
      if (end - s < 0.1 || end <= rs) continue;
      const a = sampleSpineAt(centers, cum, Math.max(s, rs));
      const b = sampleSpineAt(centers, cum, end);
      const nx = a.nx, nz = a.nz;
      const base = positions.length / 3;
      positions.push(a.px + nx * hw, a.py + Y_MARK, a.pz + nz * hw);
      positions.push(a.px - nx * hw, a.py + Y_MARK, a.pz - nz * hw);
      positions.push(b.px + nx * hw, b.py + Y_MARK, b.pz + nz * hw);
      positions.push(b.px - nx * hw, b.py + Y_MARK, b.pz - nz * hw);
      uvs.push(0, 0, 1, 0, 0, 1, 1, 1);
      indices.push(base, base + 2, base + 1, base + 1, base + 2, base + 3);
      quads++;
    }
    if (quads === 0) return [];
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return [geo];
  }

  /** 自定义 dash/gap 虚线（如待转区 1m/1m、高速 6m/9m） */
  function dashedLineWithParams(spine, d, dashLen = DASH, gapLen = GAP) {
    const centers = offsetSpine(spine, d);
    const cum = buildCumulative(centers);
    const total = cum[cum.length - 1];
    const positions = [], indices = [], uvs = [];
    const hw = LINE_W / 2;
    let quads = 0;
    for (let s = 0; s < total; s += dashLen + gapLen) {
      const end = Math.min(s + dashLen, total);
      if (end - s < 0.1) continue;
      const a = sampleSpineAt(centers, cum, s);
      const b = sampleSpineAt(centers, cum, end);
      const nx = a.nx, nz = a.nz;
      const base = positions.length / 3;
      positions.push(a.px + nx * hw, a.py + Y_MARK, a.pz + nz * hw);
      positions.push(a.px - nx * hw, a.py + Y_MARK, a.pz - nz * hw);
      positions.push(b.px + nx * hw, b.py + Y_MARK, b.pz + nz * hw);
      positions.push(b.px - nx * hw, b.py + Y_MARK, b.pz - nz * hw);
      uvs.push(0, 0, 1, 0, 0, 1, 1, 1);
      indices.push(base, base + 2, base + 1, base + 1, base + 2, base + 3);
      quads++;
    }
    if (quads === 0) return [];
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return [geo];
  }

  /** 车行道纵向减速标线（GB 5768.3 5.17）：车道线两侧菱形减速块 */
  function decelerationLine(spine, d) {
    const centers = offsetSpine(spine, d);
    const cum = buildCumulative(centers);
    const total = cum[cum.length - 1];
    const positions = [], indices = [], uvs = [];
    const dHw = 0.20, dLen = 1.4;
    let quads = 0;
    for (let s = 0; s < total; s += 3.0) {
      const end = Math.min(s + dLen, total);
      if (end - s < 0.2) continue;
      const mid = sampleSpineAt(centers, cum, (s + end) / 2);
      const nx = mid.nx, nz = mid.nz;
      const tx = -nz, tz = nx;
      for (const side of [-1, 1]) {
        const off = side * 0.35;
        const cx = mid.px + nx * off, cz = mid.pz + nz * off;
        const base = positions.length / 3;
        positions.push(cx - tx * (dLen * 0.5), mid.py + Y_MARK, cz - tz * (dLen * 0.5));
        positions.push(cx - nx * dHw, mid.py + Y_MARK, cz - nz * dHw);
        positions.push(cx + nx * dHw, mid.py + Y_MARK, cz + nz * dHw);
        positions.push(cx + tx * (dLen * 0.5), mid.py + Y_MARK, cz + tz * (dLen * 0.5));
        uvs.push(0.5, 0, 0, 0.5, 1, 0.5, 0.5, 1);
        indices.push(base, base + 1, base + 2, base + 1, base + 3, base + 2);
        quads++;
      }
    }
    if (quads === 0) return [];
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return [geo];
  }

  /** 加减速车道宽度剖面（2026-12-22 标线对账）：真实汇入/分流是
   *  平行段（全宽车道）+ 鼻端渐变段，不是全程斜线收窄——旧线性
   *  剖面让边界斜切过加速车道行车轨迹，用户看图即"压线"。
   *  merge（宽→0）：前 55% 平行、后 45% smoothstep 圆顺收至鼻端；
   *  diverge（0→宽）镜像。鼻端切线与主路边线相切，不突兀。 */
  function taperWidthAt(t, startWidth, endWidth) {
    const merge = startWidth > endWidth;
    const u = merge
      ? Math.max(0, Math.min(1, (t - 0.55) / 0.45))
      : Math.max(0, Math.min(1, t / 0.45));
    const smooth = u * u * (3 - 2 * u);
    return startWidth + (endWidth - startWidth) * smooth;
  }

  /** 车道从主路边缘向外展宽/收窄的梯形路面。 */
  function taperLaneGeo(spine, cum, startS, endS, side, edgeOffset, startWidth, endWidth) {
    const length = endS - startS;
    if (length < 1 || spine.length < 2) return null;
    const positions = [], indices = [], uvs = [];
    const invTile = 1 / ASPHALT_TILE_M;
    const count = Math.max(2, Math.ceil(length / 3) + 1);
    for (let i = 0; i < count; i++) {
      const t = i / (count - 1);
      const s = startS + length * t;
      const c = sampleSpineAt(spine, cum, s);
      const width = taperWidthAt(t, startWidth, endWidth);
      const inner = side * edgeOffset;
      const outer = side * (edgeOffset + Math.max(0.03, width));
      positions.push(
        c.px + c.nx * inner, c.py + Y_ROAD + 0.002, c.pz + c.nz * inner,
        c.px + c.nx * outer, c.py + Y_ROAD + 0.002, c.pz + c.nz * outer,
      );
      uvs.push(inner * invTile, s * invTile, outer * invTile, s * invTile);
    }
    for (let i = 0; i < count - 1; i++) {
      const base = i * 2;
      indices.push(base, base + 2, base + 1, base + 1, base + 2, base + 3);
    }
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return geo;
  }

  function taperBoundaryGeo(spine, cum, startS, endS, side, edgeOffset, startWidth, endWidth) {
    const length = endS - startS;
    if (length < 1) return null;
    const count = Math.max(2, Math.ceil(length / 3) + 1);
    const centers = [];
    for (let i = 0; i < count; i++) {
      const t = i / (count - 1);
      const c = sampleSpineAt(spine, cum, startS + length * t);
      const width = taperWidthAt(t, startWidth, endWidth);
      centers.push({
        px: c.px + c.nx * side * (edgeOffset + width),
        py: c.py,
        pz: c.pz + c.nz * side * (edgeOffset + width),
        nx: c.nx, nz: c.nz,
      });
    }
    return ribbonGeo(centers, LINE_W * 0.5, Y_MARK);
  }

  /** 导流区斜纹（2026-08-15 P1b，对齐真实匝道汇入/汇出照片 + GB 5768.3）：
   *  45° 对角条纹横跨导流区全宽（内缘主路边线 → 外缘渐变边界），线宽 0.45m，
   *  沿程间距 5m；尖端宽度 <1.2m 处自然中止（与真实鼻端一致）。
   *  条纹端点挂主路局部切线采样点，弯道上不错位。
   *  旧实现：最多 7 个 spread≤1.25m 的小 V 浮在导流区中央，密度/角度都不对。 */
  function addGoreChevrons(geos, spine, cum, startS, endS, side, edgeOffset,
    startWidth, endWidth) {
    const length = endS - startS;
    if (length < 1) return;
    const STRIPE_W = 0.45;    // GB 5768.3 导流线宽 45cm
    const SPACING = 4.0;      // 沿程间距（真实导流区 4~6m，鼻端区加密）
    const widthAt = (s) => taperWidthAt((s - startS) / length, startWidth, endWidth);
    for (let s = startS + SPACING * 0.5; s + 1 < endS; s += SPACING) {
      const w0 = widthAt(s);
      if (w0 < 1.2) continue;             // 鼻端尖端不画
      /* 平行加速/减速车道段不画斜纹（那是行车道不是导流区，
       * 斜纹压过去就是用户指出的"压线"）；只在宽度变化的
       * 鼻端三角区画。 */
      if (Math.abs(widthAt(Math.min(endS, s + 3)) - widthAt(Math.max(startS, s - 3))) < 0.08) continue;
      // 45°：沿程跨度 = 横向跨度（条纹从内缘上游斜到外缘下游）
      const s2 = Math.min(s + w0, endS);
      const w1 = widthAt(s2);
      const a = sampleSpineAt(spine, cum, s);
      const b = sampleSpineAt(spine, cum, s2);
      const p1x = a.px + a.nx * side * edgeOffset;
      const p1z = a.pz + a.nz * side * edgeOffset;
      const p2x = b.px + b.nx * side * (edgeOffset + w1);
      const p2z = b.pz + b.nz * side * (edgeOffset + w1);
      const dx = p2x - p1x, dz = p2z - p1z;
      if (Math.hypot(dx, dz) < 0.5) continue;
      const [snx, snz] = tangentToNormal(dx, dz);
      const stripe = ribbonGeo([
        { px: p1x, py: a.py, pz: p1z, nx: snx, nz: snz },
        { px: p2x, py: b.py, pz: p2z, nx: snx, nz: snz },
      ], STRIPE_W / 2, Y_MARK);
      if (stripe) geos.push(stripe);
    }
  }

  /** 从 edge nodes 构建 spine（中心线样点 + XZ 法线） */
  function buildSpine(points) {
    const spine = [];
    for (let i = 0; i < points.length; i += 3) {
      const px = points[i], py = points[i + 1], pz = points[i + 2];
      let tx = 1, tz = 0;
      // 向后差分必须用上一点的 z（i-1），不是 i-2（那是上一点的 y/up）。两点直道
      // 各点 y=0，误用 i-2 会让末站位切线竖向翻转、法线翻转 → 末站位横向投影反相。
      if (i + 6 < points.length) { tx = points[i + 3] - px; tz = points[i + 5] - pz; }
      else if (i >= 3) { tx = px - points[i - 3]; tz = pz - points[i - 1]; }
      const [nx, nz] = tangentToNormal(tx, tz);
      spine.push({ px, py, pz, nx, nz });
    }
    return spine;
  }

  /* 孤端判定 + 围裙截断（R3 邻接、R4 走廊求交）：
   * R3：端点与其它 edge 折线的点-边段距离 < 该 edge 半路宽+3m，或与
   * 其它端点距离 <1.5m 即邻接不外伸（T 型支路端点落在横路中部不再
   * 穿横路；真实距离不用网格键，格界不误判）。权威地图整体不外伸。
   * R4 余洞：端点距横路中心线 10.5/12/20m 时不算邻接，旧版一律外伸
   * 90m 仍穿过横路。修：围裙矩形走廊（中心线外伸段 × 本边全走廊半宽，
   * 含路肩/路缘/人行道/绿化）与其它 edge 走廊（折线段 × 其全走廊半宽）
   * 求交，截断到首次相交前 0.5m；截断后 <2m 不外伸（不留碎 stub）。
   * 单边闭环（一条 edge 自成环路）端点与自身非入射段相邻，认自邻接
   * 不外伸——旧版跳过 j===i，闭环两端被判孤端向外扎 90m。 */
  function _distToSeg2D(px, py, ax, ay, bx, by) {
    const abx = bx - ax, aby = by - ay;
    const len2 = abx * abx + aby * aby || 1e-9;
    let t = ((px - ax) * abx + (py - ay) * aby) / len2;
    t = Math.max(0, Math.min(1, t));
    return Math.hypot(px - (ax + t * abx), py - (ay + t * aby));
  }

  function _edgeHalfW(edge) {
    return ((Number(edge.lanes) || DEFAULT_LANES)
      * strictLaneWidth(edge)) / 2;
  }

  /* 全走廊半宽：合成 urban 路面外还有路肩+路缘+人行道+绿化带
   * （buildEdge strips 同口径），围裙侧向带穿横路同样算穿路，
   * 求交必须按全走廊而非仅沥青半宽。非 urban 只计路肩余量。 */
  function _corridorHalfW(edge) {
    const t = String(edge.type || '').toLowerCase();
    const urban = t === EDGE_TYPE.URBAN
      || String(edge.name || '').toLowerCase().includes('urban');
    return _edgeHalfW(edge) + (urban
      ? SHOULDER_W + CURB_W + SIDEWALK_W + VERGE_W : 1.2);
  }

  /* 围裙矩形（p + t·u + s·n, t∈[0,L], |s|≤ownR）首次进入其它走廊
   * （段 a→b 的矩形缓冲：沿段坐标 w∈[0,len]、横向 |v|≤R，方头帽
   * 比圆头保守）时的 t。约束在 (t,s) 平面是线性不等式组，最小 t
   * 在可行域顶点取到，枚举约束线两两交点即可精确求解，不采样。 */
  function _apronEntryT(p, u, ownR, a, b, R) {
    const ex = b[0] - a[0], ey = b[1] - a[1];
    const len = Math.hypot(ex, ey);
    if (len < 1e-9) return Infinity;
    const wx = ex / len, wy = ey / len;      // 沿段单位向量
    const vx = -wy, vy = wx;                 // 横向单位向量
    const nx = -u[1], ny = u[0];             // 围裙横向
    const relx = p[0] - a[0], rely = p[1] - a[1];
    const w0 = relx * wx + rely * wy;
    const v0 = relx * vx + rely * vy;
    const wt = u[0] * wx + u[1] * wy, ws = nx * wx + ny * wy;
    const vt = u[0] * vx + u[1] * vy, vs = nx * vx + ny * vy;
    // 约束 a·t + b·s ≤ c
    const cons = [
      [0, 1, ownR], [0, -1, ownR], [-1, 0, 0],
      [vt, vs, R - v0], [-vt, -vs, R + v0],
      [wt, ws, len - w0], [-wt, -ws, w0],
    ];
    let best = Infinity;
    for (let i = 0; i < cons.length; i++) {
      for (let j = i + 1; j < cons.length; j++) {
        const [a1, b1, c1] = cons[i];
        const [a2, b2, c2] = cons[j];
        const det = a1 * b2 - a2 * b1;
        if (Math.abs(det) < 1e-12) continue;
        const t = (c1 * b2 - c2 * b1) / det;
        const s = (a1 * c2 - a2 * c1) / det;
        if (cons.every(([aa, bb, cc]) => aa * t + bb * s <= cc + 1e-9)) {
          if (t < best) best = t;
        }
      }
    }
    return best;
  }

  function _computeDeadEnds(edges) {
    const parsed = edges.map((e) => parseNodes(e));
    const dead = new Set();
    const limits = new Map();
    const APRON_MAX_M = 90;
    for (let i = 0; i < edges.length; i++) {
      const ns = parsed[i];
      if (!ns || ns.length < 2) continue;
      const ends = [['start', ns[0]], ['end', ns[ns.length - 1]]];
      const closedLoop = Math.hypot(ns[0][0] - ns[ns.length - 1][0],
        ns[0][1] - ns[ns.length - 1][1]) < 1.5;
      for (const [side, p] of ends) {
        let adjacent = closedLoop;
        // 自邻接：端点贴自身非入射段（闭环/发卡弯回贴）认邻接。
        // 入射段及其下一段排除——端点天然贴入射段，急弯贴第二段
        // 也不该误判；闭环的闭合段在索引远端，不受排除影响。
        if (!adjacent) {
          const thresh = _edgeHalfW(edges[i]) + 3;
          const segCount = ns.length - 1;
          for (let k = 0; k < segCount && !adjacent; k++) {
            if (side === 'start' && k < 2) continue;
            if (side === 'end' && k > segCount - 3) continue;
            if (_distToSeg2D(p[0], p[1], ns[k][0], ns[k][1],
              ns[k + 1][0], ns[k + 1][1]) < thresh) adjacent = true;
          }
        }
        for (let j = 0; j < edges.length && !adjacent; j++) {
          if (j === i) continue;
          const other = parsed[j];
          if (!other || other.length < 2) continue;
          const thresh = _edgeHalfW(edges[j]) + 3;
          for (let k = 0; k < other.length - 1; k++) {
            if (_distToSeg2D(p[0], p[1], other[k][0], other[k][1],
              other[k + 1][0], other[k + 1][1]) < thresh) { adjacent = true; break; }
          }
          if (!adjacent) {
            for (const q of [other[0], other[other.length - 1]]) {
              if (Math.hypot(p[0] - q[0], p[1] - q[1]) < 1.5) { adjacent = true; break; }
            }
          }
        }
        if (adjacent) continue;
        const key = i + ':' + side;
        dead.add(key);
        // 围裙外伸方向（ENU）：start 沿首段反向、end 沿末段正向
        const q = side === 'start' ? ns[1] : ns[ns.length - 2];
        let ux = p[0] - q[0];
        let uy = p[1] - q[1];
        const ul = Math.hypot(ux, uy) || 1;
        ux /= ul; uy /= ul;
        const ownR = _corridorHalfW(edges[i]);
        let entry = Infinity;
        for (let j = 0; j < edges.length; j++) {
          const other = parsed[j];
          if (!other || other.length < 2) continue;
          const R = _corridorHalfW(edges[j]);
          const segCount = other.length - 1;
          for (let k = 0; k < segCount; k++) {
            // 自身入射段与围裙共线相接，排除；自身其余段参与求交
            // （发卡弯另一臂在前方时围裙同样截断不穿自家路）
            if (j === i && ((side === 'start' && k < 1)
              || (side === 'end' && k > segCount - 2))) continue;
            const t = _apronEntryT(p, [ux, uy], ownR, other[k], other[k + 1], R);
            if (t < entry) entry = t;
          }
        }
        const limit = Math.max(0, Math.min(APRON_MAX_M, entry - 0.5));
        limits.set(key, limit < 2 ? 0 : limit);
      }
    }
    return { dead, limits };
  }

  function extendDeadEndApron(edge, nodes, spine, edgeIdx) {
    if (!_apronAllowed) return spine;
    if (spine.length < 2 || !nodes || nodes.length < 2) return spine;
    const t = String(edge.type || '').toLowerCase();
    if (isGarageOrRampEdge(edge) || isTunnelEdge(edge)
      || t === EDGE_TYPE.VIADUCT_HIGHWAY || edge.bridge === true) return spine;
    const ext = (p, sign, len) => {
      // 端部切线（由法线反推：n=(-tz,tx) → t=(nz,-nx)），沿 sign 方向外伸
      const tx = p.nz * sign, tz = -p.nx * sign;
      const steps = Math.max(2, Math.ceil(len / 15));
      const out = [];
      for (let i = steps; i >= 1; i--) {
        const d = (len / steps) * i;
        out.push({ px: p.px + tx * d, py: p.py, pz: p.pz + tz * d, nx: p.nx, nz: p.nz });
      }
      return out;
    };
    let result = spine;
    const startLen = _apronLimits.get(edgeIdx + ':start') || 0;
    if (startLen >= 2 && Math.abs(spine[0].py || 0) < 0.5
      && _deadEnds.has(edgeIdx + ':start')) {
      result = [...ext(spine[0], -1, startLen), ...result];
    }
    const tail = spine[spine.length - 1];
    const endLen = _apronLimits.get(edgeIdx + ':end') || 0;
    if (endLen >= 2 && Math.abs(tail.py || 0) < 0.5
      && _deadEnds.has(edgeIdx + ':end')) {
      result = [...result, ...ext(tail, 1, endLen).reverse()];
    }
    return result;
  }

  /** 计算原始折线 2D 弦长（米） */
  function polylineLength2D(nodes) {
    let len = 0;
    for (let i = 1; i < nodes.length; i++) {
      const a = nodes[i - 1], b = nodes[i];
      len += Math.hypot((b[0] || 0) - (a[0] || 0), (b[1] || 0) - (a[1] || 0));
    }
    return len;
  }

  /** 计算折线到相机/自车焦点 (_focusX, _focusZ) 的最小近似距离（米） */
  function edgeDistToFocus(nodes) {
    if (!_hasFocus || !Array.isArray(nodes) || nodes.length === 0) return 0;
    const indices = [0, nodes.length >> 1, nodes.length - 1];
    let best = Infinity;
    for (const idx of indices) {
      const n = nodes[idx];
      if (!n) continue;
      const ex = Array.isArray(n) ? (Number(n[0]) || 0) : (Number(n.x) || 0);
      const ey = Array.isArray(n) ? (Number(n[1]) || 0) : (Number(n.y) || 0);
      const [tx, , tz] = worldToThree(ex, ey, 0);
      const d = Math.hypot(tx - _focusX, tz - _focusZ);
      if (d < best) best = d;
    }
    return best;
  }

  /** 确定 edge 的采样密度（polygonOffset 已根除地面穿模，直道与远景弯道按图幅自适应控预算） */
  function edgeSampleCount(nodes, edgeType, isDistant = false) {
    if (edgeType === EDGE_TYPE.RAMP_CURVE) return isDistant ? 10 : SAMPLES_RAMP;
    if (nodes.length > 2) {
      return isDistant
        ? Math.max(4, Math.ceil(polylineLength2D(nodes) / 10))
        : adaptiveEdgeSampleCount(nodes);
    }
    const chord = polylineLength2D(nodes);
    if (_totalEdges > 400) {
      return Math.min(16, Math.max(4, Math.ceil(chord / 40)));
    }
    return Math.min(64, Math.max(SAMPLES_STRAIGHT, Math.ceil(chord / 18)));
  }

  // ── 匝道渲染 ──

  /** 匝道超高（横坡）：曲率驱动 frame 绕切线转角。CJJ 11 口径：
   *  匝道 40km/h 最大超高 6%，R=60m 满超高（kappa×3.6 钳 ±0.06），
   *  正常路拱横坡 2% 与超高反向，渐变率绕中线旋转 1/150，
   *  渐变段长 L = b×Δi/ε（b=半宽、Δi=超高+路拱、ε=1/150）——
   *  双车道匝道满超高时 L≈3.5×0.08×150=42m（旧两端固定 30m 偏短，
   *  鼻端横坡扭转太急）。roll = dy/横向米，正值 = 法线 +n 侧抬高。
   *  左弯（曲率中心在 -n 侧）外侧 +n 抬高 → roll>0。
   *  返回最大 |roll| 供 stats 记账。 */
  function applyRampSuperelevation(spine, halfW = 3.5) {
    const n = spine.length;
    if (n < 3) return 0;
    const cum = buildCumulative(spine);
    const total = cum[n - 1];
    if (total < 40) return 0;
    const raw = new Array(n).fill(0);
    for (let i = 0; i < n; i++) {
      const a = spine[Math.max(0, i - 1)];
      const b = spine[Math.min(n - 1, i + 1)];
      const t0x = a.nz, t0z = -a.nx;
      const t1x = b.nz, t1z = -b.nx;
      const crossY = t0z * t1x - t0x * t1z;
      const dot = t0x * t1x + t0z * t1z;
      const ang = Math.atan2(crossY, dot); // exempt: 曲率转角（非朝向），directionToRotationY 不适用
      const ds = Math.max(1, cum[Math.min(n - 1, i + 1)] - cum[Math.max(0, i - 1)]);
      const kappa = ang / ds;
      raw[i] = Math.max(-0.06, Math.min(0.06, kappa * 3.6));
    }
    let smooth = raw;
    for (let pass = 0; pass < 2; pass++) {
      const next = new Array(n).fill(0);
      for (let i = 0; i < n; i++) {
        let sum = 0, cnt = 0;
        for (let j = Math.max(0, i - 2); j <= Math.min(n - 1, i + 2); j++) {
          sum += smooth[j]; cnt++;
        }
        next[i] = sum / cnt;
      }
      smooth = next;
    }
    const peak = smooth.reduce((m, v) => Math.max(m, Math.abs(v)), 0);
    /* 渐变段长 L = b×(emax+路拱 2%)/ε，ε=1/150，钳 35-60m */
    const transLen = Math.max(35, Math.min(60, halfW * (peak + 0.02) * 150));
    let maxAbs = 0;
    for (let i = 0; i < n; i++) {
      const endDist = Math.min(cum[i], total - cum[i]);
      const endFade = Math.max(0, Math.min(1, endDist / transLen));
      const hFade = Math.max(0, Math.min(1, ((spine[i].py || 0) - 0.3) / 2.5));
      const roll = smooth[i] * endFade * endFade * (3 - 2 * endFade) * hFade;
      if (Math.abs(roll) > 0.0005) spine[i].roll = roll;
      maxAbs = Math.max(maxAbs, Math.abs(roll));
    }
    return maxAbs;
  }

  /** 渲染匝道：窄路面、无黄色中心线、白虚线边线 */
  function buildRamp(edge, nodes) {
    const isDistant = _totalEdges > 800 && edgeDistToFocus(nodes) > 450;
    const points = sampleCleanPolyline(nodes, isDistant ? 10 : SAMPLES_RAMP);
    const spine = buildSpine(points);
    if (spine.length < 2) return {
      roadGeos: [], shoulderGeos: [], curbGeos: [], sidewalkGeos: [],
      vergeGeos: [], whiteGeos: [],
    };

    const laneWidth = strictLaneWidth(edge, RAMP_LANE_W);
    const rampLanes = Math.max(1, edge.lanes || 1);
    const hw = (rampLanes * laneWidth) / 2;
    const aligned = applySharedAxis(edge, spine, hw);
    /* 克隆站位再写超高 roll，避免污染共享 axis 缓存 */
    const rampSpine = aligned.roadSpine.map((c) => ({ ...c }));
    const rampHw = aligned.roadHw;
    const maxRoll = applyRampSuperelevation(rampSpine, rampHw);
    if (maxRoll > 0) {
      stats.rampSuperelevationMax = Math.max(stats.rampSuperelevationMax || 0, maxRoll);
    }

    // 匝道路面（略浅色）
    const road = ribbonGeo(rampSpine, rampHw, Y_ROAD);

    // 路肩
    const shoulderW = RAMP_SHOULDER_W;
    const shoulderL = ribbonGeo(rampSpine.map(c => ({
      px: c.px + c.nx * (rampHw + shoulderW * 0.5),
      py: c.py + (c.roll || 0) * (rampHw + shoulderW * 0.5),
      pz: c.pz + c.nz * (rampHw + shoulderW * 0.5),
      nx: c.nx, nz: c.nz, roll: c.roll || 0,
    })), shoulderW * 0.5, Y_SHOULDER);
    const shoulderR = ribbonGeo(rampSpine.map(c => ({
      px: c.px - c.nx * (rampHw + shoulderW * 0.5),
      py: c.py - (c.roll || 0) * (rampHw + shoulderW * 0.5),
      pz: c.pz - c.nz * (rampHw + shoulderW * 0.5),
      nx: c.nx, nz: c.nz, roll: c.roll || 0,
    })), shoulderW * 0.5, Y_SHOULDER);

    const whiteGeos = [];
    // 匝道两侧路缘边线（白实线；汇入/分流鼻端经 access anchor
    // 自动改虚线开口，轨迹并线不压实线）
    pushEdgeLineWithAccessOpenings(whiteGeos, rampSpine, rampHw - EDGE_INSET);
    pushEdgeLineWithAccessOpenings(whiteGeos, rampSpine, -(rampHw - EDGE_INSET));

    // 多车道匝道内部车道分隔（白虚线，随车道对齐后的路面走）
    if (rampLanes > 1) {
      for (let k = 1; k < rampLanes; k++) {
        const d = -rampHw + k * laneWidth;
        for (const g of dashedLine(rampSpine, d)) whiteGeos.push(g);
      }
    }

    const maxRampZ = spine.reduce((m, p) => Math.max(m, p.py || 0), 0);
    const isRampElevated = edge.bridge === true || maxRampZ >= 1.5;
    const rampDeckGeos = [];
    const collectors = { shadow: [], joints: [], barrierPanel: [], barrierFrame: [], planting: [] };
    if (isRampElevated) {
      const deck = bridgeDeckGeo(rampSpine, rampHw, edge.id, { collectors });
      if (deck) rampDeckGeos.push(deck);
    }

    return {
      roadGeos: [road],
      shoulderGeos: [shoulderL, shoulderR].filter(Boolean),
      curbGeos: [], sidewalkGeos: [], vergeGeos: [],
      deckGeos: rampDeckGeos,
      shadowGeos: collectors.shadow, jointGeos: collectors.joints,
      barrierPanelGeos: collectors.barrierPanel,
      barrierFrameGeos: collectors.barrierFrame,
      plantingGeos: collectors.planting,
      whiteGeos, spine, cum: buildCumulative(spine),
    };
  }

  /** 在主路内部点识别与匝道平行的连接。端点交汇多为普通转弯，不能误画加速道。 */
  function findRampConnection(rampEdge, rampSpine, rampCum, main) {
    if (rampSpine.length < 2 || main.spine.length < 4) return null;
    const rampTotal = rampCum[rampCum.length - 1];
    const candidates = [
      { endpoint: 'start', point: rampSpine[0], adjacent: sampleSpineAt(rampSpine, rampCum, Math.min(10, rampTotal)) },
      { endpoint: 'end', point: rampSpine[rampSpine.length - 1], adjacent: sampleSpineAt(rampSpine, rampCum, Math.max(0, rampTotal - 10)) },
    ];
    let best = null;
    for (const candidate of candidates) {
      for (let i = 0; i < main.spine.length; i++) {
        const c = main.spine[i];
        const distance = Math.hypot(c.px - candidate.point.px, c.pz - candidate.point.pz);
        if (!best || distance < best.distance) best = { ...candidate, distance, index: i, mainPoint: c };
      }
    }
    if (!best || best.distance > RAMP_JOIN_DISTANCE_M) return null;
    const mainTotal = main.cum[main.cum.length - 1];
    const joinS = main.cum[best.index];
    const accel = Math.max(TAPER_MIN_M, Math.min(TAPER_MAX_M,
      Number(rampEdge.accel_length_m) || TAPER_MAX_M));

    const rampForward = best.endpoint === 'end'
      ? { x: best.point.px - best.adjacent.px, z: best.point.pz - best.adjacent.pz }
      : { x: best.adjacent.px - best.point.px, z: best.adjacent.pz - best.point.pz };
    const next = main.spine[Math.min(best.index + 1, main.spine.length - 1)];
    const prev = main.spine[Math.max(best.index - 1, 0)];
    const mainForward = { x: next.px - prev.px, z: next.pz - prev.pz };
    const rampLength = Math.hypot(rampForward.x, rampForward.z) || 1;
    const mainLength = Math.hypot(mainForward.x, mainForward.z) || 1;
    const alignment = (rampForward.x * mainForward.x + rampForward.z * mainForward.z) /
      (rampLength * mainLength);
    if (alignment < 0.65) return null;

    const sideVector = {
      x: best.adjacent.px - best.mainPoint.px,
      z: best.adjacent.pz - best.mainPoint.pz,
    };
    const side = sideVector.x * best.mainPoint.nx + sideVector.z * best.mainPoint.nz < 0 ? -1 : 1;
    /* 匝道接在主路端点：若已并排对齐主路最外侧车道（如八车道高架第 4 车道），
     * 主路本身已包含加减速车道，不在桥体外侧额外悬挑锯齿形导流框；
     * 端点直接续接的普通转弯同样不误绘。 */
    if (joinS < TAPER_MIN_M || joinS > mainTotal - TAPER_MIN_M) {
      return null;
    }

    const explicitRole = String(rampEdge.ramp_role || rampEdge.layout || '').toLowerCase();
    const role = explicitRole === 'diverge' || explicitRole === 'exit' ? 'diverge'
      : explicitRole === 'merge' || explicitRole === 'entry' ? 'merge'
        : best.endpoint === 'end' ? 'merge' : 'diverge';
    return { role, side, joinS };
  }

  /** 主路/匝道间绿色隔离带（2026-08-15 P1b）：渐变段之外匝道与主路逐渐分开的
   *  楔形区铺草皮——真实互通里这里是绿化带/导流岛，不是沥青直连。
   *  沿匝道 spine 逐样点找主路最近点，横向间隙 ∈ [0.8, 25]m 且不在渐变段
   *  弧长范围内时铺 quad 条带（内缘 = 主路肩外界，外缘 = 匝道肩内界）。 */
  function buildRampVerge(rampSpine, main, connection, mainHw, rampHw, startS, endS) {
    const side = connection.side;
    const inner = side * (mainHw + SHOULDER_W);
    const positions = [], indices = [], uvs = [];
    let prev = null;
    for (const rp of rampSpine) {
      let bi = -1, bestD = Infinity;
      for (let i = 0; i < main.spine.length; i++) {
        const d = Math.hypot(main.spine[i].px - rp.px, main.spine[i].pz - rp.pz);
        if (d < bestD) { bestD = d; bi = i; }
      }
      if (bi < 0) break;
      const s = main.cum[bi];
      if (s > startS - 1 && s < endS + 1) { prev = null; continue; }   // 渐变段是沥青
      const mp = main.spine[bi];
      const lat = (rp.px - mp.px) * mp.nx + (rp.pz - mp.pz) * mp.nz;   // 匝道侧向位置
      const outer = lat - side * (rampHw + RAMP_SHOULDER_W);
      const gap = (outer - inner) * side;
      if (gap < 0.8 || gap > 25) { prev = null; continue; }
      const cur = {
        ix: mp.px + mp.nx * inner, iz: mp.pz + mp.nz * inner,
        ox: mp.px + mp.nx * outer, oz: mp.pz + mp.nz * outer, py: mp.py,
      };
      if (prev) {
        const base = positions.length / 3;
        positions.push(
          prev.ix, prev.py + Y_VERGE, prev.iz, prev.ox, prev.py + Y_VERGE, prev.oz,
          cur.ix, cur.py + Y_VERGE, cur.iz, cur.ox, cur.py + Y_VERGE, cur.oz);
        /* 与 ribbonGeo 一致的 uv（mergeGeometries 要求属性集合一致，缺 uv 会
         * 与城市路 verge 合并失败返 null） */
        uvs.push(0, 0, 1, 0, 0, 1, 1, 1);
        indices.push(base, base + 2, base + 1, base + 1, base + 2, base + 3);
      }
      prev = cur;
    }
    if (!indices.length) return null;
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setAttribute('uv', new THREE.Float32BufferAttribute(uvs, 2));
    geo.setIndex(indices);
    geo.computeVertexNormals();
    return geo;
  }

  /** 构建加速/减速车道、渐变并道线与导流斜纹。 */
  function buildRampTransition(rampEdge, rampSpine, rampCum, main) {
    const connection = findRampConnection(rampEdge, rampSpine, rampCum, main);
    if (!connection) return { roadGeos: [], whiteGeos: [], vergeGeos: [] };
    const mainTotal = main.cum[main.cum.length - 1];
    const requested = Number(rampEdge.taper_length_m ?? rampEdge.accel_length_m ??
      rampEdge.decel_length_m ?? TAPER_DEFAULT_M);
    const taperLength = Math.max(TAPER_MIN_M, Math.min(TAPER_MAX_M,
      Number.isFinite(requested) ? requested : TAPER_DEFAULT_M));
    const startS = connection.role === 'merge'
      ? Math.max(0, connection.joinS - taperLength) : connection.joinS;
    const endS = connection.role === 'merge'
      ? connection.joinS : Math.min(mainTotal, connection.joinS + taperLength);
    if (endS - startS < TAPER_MIN_M) return { roadGeos: [], whiteGeos: [], vergeGeos: [] };

    const laneWidth = strictLaneWidth(main.edge);
    const edgeOffset = (Number(main.edge.lanes) || DEFAULT_LANES) * laneWidth * 0.5;
    const startWidth = connection.role === 'merge' ? laneWidth : 0;
    const endWidth = connection.role === 'merge' ? 0 : laneWidth;
    const road = taperLaneGeo(main.spine, main.cum, startS, endS, connection.side,
      edgeOffset, startWidth, endWidth);
    const boundary = taperBoundaryGeo(main.spine, main.cum, startS, endS, connection.side,
      edgeOffset, startWidth, endWidth);
    const whiteGeos = boundary ? [boundary] : [];
    addGoreChevrons(whiteGeos, main.spine, main.cum, startS, endS, connection.side,
      edgeOffset, startWidth, endWidth);
    const rampHw = (Number(rampEdge.lanes) || 1) * strictLaneWidth(rampEdge, RAMP_LANE_W) * 0.5;
    const verge = buildRampVerge(rampSpine, main, connection, edgeOffset, rampHw, startS, endS);
    return { roadGeos: road ? [road] : [], whiteGeos, vergeGeos: verge ? [verge] : [] };
  }

  /** 路面半宽/中心只认 RoadAxis。高密度采样仍在本函数，偏移量来自共享路轴。
   *  包络失败（fromLanes=false）则路面与标线一起降级，禁止 split-brain。 */
  function applySharedAxis(edge, spine, fallbackHw) {
    const eid = String(edge.id);
    const axis = (_axisByEdgeId && _axisByEdgeId.get(eid))
      || (_topo && _topo.edgeAxis ? _topo.edgeAxis(eid) : null)
      || computeEdgeAxis(edge, _laneData);
    const rec = _laneData && (_laneData[edge.name] || _laneData[eid]);
    const laneRec = Array.isArray(rec) && rec.length ? rec : null;
    if (!axis || !axis.ok) {
      return { roadSpine: spine, roadHw: fallbackHw, fromLanes: false, laneRec, tapered: false };
    }
    if (axis.tapered) {
      /* lane_taper：本地采样密度与 RoadAxis 内部不同，不能按下标取 axis.halfWidths，
         改为按本地 spine 自己的累计弧长重新插值车道数 → 逐站位中心偏移 + 逐站位半宽。
         中心 = 锚边 + side*半宽，锚边恒定，只有外缘线性外扩/内收。 */
      const lw = Number(axis.laneWidth) || LANE_WIDTH;
      const tFrom = Number(axis.taperFrom) || 0;
      const tTo = Number(axis.taperTo) || 0;
      const tSide = Number(axis.taperSide) === 1 ? 1 : -1;
      const localCum = buildCumulative(spine);
      const localTotal = localCum[localCum.length - 1] || 0;
      const offs = localCum.map((s) => {
        const t = localTotal > 1e-6 ? Math.max(0, Math.min(1, s / localTotal)) : 0;
        return tSide * (Math.max(0, tFrom + (tTo - tFrom) * t) * lw / 2);
      });
      const taperSpine = offsetSpine(spine, offs);
      const cumS = buildCumulative(taperSpine);
      const totalS = cumS[cumS.length - 1] || 0;
      let hwMax = 0;
      for (let i = 0; i < taperSpine.length; i++) {
        const t = totalS > 1e-6 ? Math.max(0, Math.min(1, cumS[i] / totalS)) : 0;
        const hw = Math.max(0, tFrom + (tTo - tFrom) * t) * lw / 2;
        taperSpine[i].hw = hw;
        if (hw > hwMax) hwMax = hw;
      }
      return {
        roadSpine: taperSpine,
        roadHw: hwMax > 0 ? hwMax : fallbackHw,
        fromLanes: false,
        laneRec,
        tapered: true,
        taperSide: tSide,
        taperFrom: tFrom,
        taperTo: tTo,
        laneWidth: lw,
      };
    }
    const offset = Number(axis.centerOffset) || 0;
    const roadSpine = Math.abs(offset) > 1e-6 ? offsetSpine(spine, offset) : spine;
    return {
      roadSpine,
      roadHw: axis.halfWidth > 0 ? axis.halfWidth : fallbackHw,
      fromLanes: axis.fromLanes === true,
      laneRec,
      tapered: false,
    };
  }

  const OCC_CELL = 16;
  const MAX_OCC_CLEARANCE_M = 2.6;

  /** 检测侧向点 (x,z) 是否未侵入其它同高程层道路的沥青路面。
   *  构建时已按 hw + MAX_OCC_CLEARANCE_M 外扩写入网格，查询只需访问单格 + AABB 快筛（郑东 1.2 万路 < 50ms）。 */
  function isClearOfOtherRoads(edgeId, py, x, z, clearanceM) {
    if ((py || 0) >= -0.6 && _subsurfaceCutouts.length > 0) {
      for (let i = 0; i < _subsurfaceCutouts.length; i++) {
        const [minX, minZ, maxX, maxZ] = _subsurfaceCutouts[i];
        if (x >= minX - clearanceM && x <= maxX + clearanceM
          && z >= minZ - clearanceM && z <= maxZ + clearanceM) {
          return false;
        }
      }
    }
    if (!_roadOccGrid) return true;
    const bucket = _roadOccGrid.get(`${Math.floor(x / OCC_CELL)},${Math.floor(z / OCC_CELL)}`);
    if (!bucket) return true;
    const selfId = String(edgeId);
    for (let i = 0; i < bucket.length; i++) {
      const seg = bucket[i];
      if (seg.id === selfId) continue;
      if (Math.abs((py || 0) - seg.py) > 2.5) continue;
      const r = seg.hw + clearanceM;
      if (x < seg.minX - clearanceM || x > seg.maxX + clearanceM ||
        z < seg.minZ - clearanceM || z > seg.maxZ + clearanceM) continue;
      const abx = seg.x1 - seg.x0, abz = seg.z1 - seg.z0;
      const len2 = abx * abx + abz * abz;
      if (len2 < 1e-6) continue;
      const t = Math.max(0, Math.min(1, ((x - seg.x0) * abx + (z - seg.z0) * abz) / len2));
      const dx = x - (seg.x0 + abx * t), dz = z - (seg.z0 + abz * t);
      if (dx * dx + dz * dz < r * r) return false;
    }
    return true;
  }

  function splitSpineByClearance(seg, edgeId, lateralOffset, clearanceM) {
    if (!_roadOccGrid) return [seg];
    const runs = [];
    let cur = [];
    for (const c of seg) {
      const tx = c.px + c.nx * lateralOffset;
      const tz = c.pz + c.nz * lateralOffset;
      if (isClearOfOtherRoads(edgeId, c.py || 0, tx, tz, clearanceM)) {
        cur.push(c);
      } else {
        if (cur.length >= 2) runs.push(cur);
        cur = [];
      }
    }
    if (cur.length >= 2) runs.push(cur);
    return runs;
  }

  /** 车道级标线（2026-08-15 P2）：lane_data 的 lanes[]{centerline,width,markings}
   *  直接成图——标线 = 车道边界数据本身，不是启发式 offset。
   *  side 语义（osm_to_map 数据契约）：相对**道路参考线**（centerline 折线）
   *  坐标系，right = +法线，与 lane.direction 无关（双向路 dir=-1 车道的
   *  double_yellow 标 right = 几何中央，实测验证）。
   *  相邻车道共享边界会被两侧各报一次 → 端点+中点规范化无向 key 去重；
   *  边界折线过路口圆裁剪（TopologyModel 段拆分，与启发式路径同源）。
   *  @returns 生成的 geo 数（0 = 数据不可用，调用方回退启发式） */
  /** 识别 OSM 断头掉头灯泡/微型环岛（首尾相距 <12m、总弧长 <75m 且累计转角 >137°）：
   *  此类小半径死胡同回转盘在真实道路中为无标线铺装回转场，若强刷双向双黄线与路缘石会自相交打结。 */
  function isTightTurnaroundBulb(pts) {
    if (!Array.isArray(pts) || pts.length < 3) return false;
    const p0 = pts[0], pN = pts[pts.length - 1];
    const x0 = Array.isArray(p0) ? (p0[0] || 0) : (p0.x || 0);
    const y0 = Array.isArray(p0) ? (p0[1] || 0) : (p0.y || 0);
    const xN = Array.isArray(pN) ? (pN[0] || 0) : (pN.x || 0);
    const yN = Array.isArray(pN) ? (pN[1] || 0) : (pN.y || 0);
    if (Math.hypot(xN - x0, yN - y0) >= 12) return false;
    const totalLen = polylineLength2D(pts);
    if (totalLen >= 75) return false;
    let totalTurn = 0;
    for (let i = 1; i + 1 < pts.length; i++) {
      const a = pts[i - 1], m = pts[i], b = pts[i + 1];
      const ax = Array.isArray(a) ? (a[0] || 0) : (a.x || 0);
      const ay = Array.isArray(a) ? (a[1] || 0) : (a.y || 0);
      const mx = Array.isArray(m) ? (m[0] || 0) : (m.x || 0);
      const my = Array.isArray(m) ? (m[1] || 0) : (m.y || 0);
      const bx = Array.isArray(b) ? (b[0] || 0) : (b.x || 0);
      const by = Array.isArray(b) ? (b[1] || 0) : (b.y || 0);
      const ux = mx - ax, uy = my - ay;
      const vx = bx - mx, vy = by - my;
      const l1 = Math.hypot(ux, uy), l2 = Math.hypot(vx, vy);
      if (l1 > 1e-3 && l2 > 1e-3) {
        const dot = Math.max(-1, Math.min(1, (ux * vx + uy * vy) / (l1 * l2)));
        totalTurn += Math.acos(dot);
      }
    }
    return totalTurn > 2.4;
  }

  function buildLaneMarkingsInto(lanes, edgeId, whiteGeos, yellowGeos, isDistant = false) {
    let made = 0;
    const seen = new Set();
    const q = (v) => Math.round(v * 2);
    for (const lane of lanes) {
      const cl = lane && lane.centerline;
      if (!Array.isArray(cl) || cl.length < 2) continue;
      if (isTightTurnaroundBulb(cl)) continue;
      const chord = polylineLength2D(cl);
      let laneSamples;
      if (cl.length > 2) {
        laneSamples = isDistant
          ? Math.max(4, Math.ceil(chord / 10))
          : adaptiveEdgeSampleCount(cl);
      } else if (_totalEdges > 400) {
        laneSamples = Math.min(16, Math.max(4, Math.ceil(chord / 40)));
      } else {
        laneSamples = Math.min(64, Math.max(SAMPLES_STRAIGHT, Math.ceil(chord / 18)));
      }
      const pts = sampleCleanPolyline(cl, laneSamples);
      const spine = buildSpine(pts);
      if (spine.length < 2) continue;
      const hw = (Number(lane.width) || LANE_WIDTH) / 2;
      for (const mk of (lane.markings || [])) {
        if (!mk || !mk.type) continue;
        const d = (mk.side === 'right' ? 1 : -1) * hw;
        const boundary = offsetSpine(spine, d);
        if (boundary.length < 2) continue;
        const b0 = boundary[0];
        const b1 = boundary[boundary.length - 1];
        const m0 = boundary[boundary.length >> 1];
        const m1 = boundary[(boundary.length - 1) >> 1];
        const mx = (m0.px + m1.px) * 0.5;
        const mz = (m0.pz + m1.pz) * 0.5;
        const epA = `${q(b0.px)},${q(b0.pz)}`;
        const epB = `${q(b1.px)},${q(b1.pz)}`;
        const pair = epA <= epB ? `${epA}|${epB}` : `${epB}|${epA}`;
        const key = `${mk.type}|${pair}|${q(mx)},${q(mz)}`;
        if (seen.has(key)) continue;
        seen.add(key);
        for (const seg of filterSpineOutsideJunctions(boundary, edgeId, 6.0)) {
          if (mk.type === 'dashed_white') {
            for (const g of dashedLine(seg, 0)) { whiteGeos.push(g); made++; }
          } else if (mk.type === 'solid_white') {
            made += pushEdgeLineWithAccessOpenings(whiteGeos, seg, 0);
          } else if (mk.type === 'double_yellow') {
            const CENTER_GAP = 0.12;
            const l = solidLine(seg, -CENTER_GAP);
            const r = solidLine(seg, CENTER_GAP);
            if (l) { yellowGeos.push(l); made++; }
            if (r) { yellowGeos.push(r); made++; }
          } else if (mk.type === 'single_yellow') {
            const g = solidLine(seg, 0);
            if (g) { yellowGeos.push(g); made++; }
          } else if (mk.type === 'dashed_yellow') {
            for (const g of dashedLine(seg, 0)) { yellowGeos.push(g); made++; }
          } else if (mk.type === 'left_turn_waiting') {
            for (const g of dashedLineWithParams(seg, 0, 1.0, 1.0)) { whiteGeos.push(g); made++; }
          } else if (mk.type === 'deceleration') {
            for (const g of decelerationLine(seg, 0)) { whiteGeos.push(g); made++; }
            for (const g of dashedLine(seg, 0)) { whiteGeos.push(g); made++; }
          }
        }
      }
    }
    return made;
  }

  /** 从 edge nodes 构建主路路面 + 车道线 + 路肩 */
  function buildStandardRoad(edge, nodes, edgeIdx = -1) {
    const distToFocus = edgeDistToFocus(nodes);
    const nearRadius = _totalEdges > 2500 ? 350 : 450;
    const isNearFocus = !_hasFocus || _totalEdges <= 800 || distToFocus <= nearRadius;
    const isDistant = !isNearFocus;
    const turnaroundBulb = isTightTurnaroundBulb(nodes);
    const sampleCount = edgeSampleCount(nodes, edge.type, isDistant);
    const points = sampleCleanPolyline(nodes, sampleCount);
    /* 2026-08-14 路口一劳永逸：路面 ribbon 永不截断（贯穿路口，相邻路自然
     * 重叠覆盖，沥青色一致看不出缝）；标线/路肩/人行道/绿化带在路口边界停
     * （简单距离过滤：spine 点到最近 junction 中心 > radius 才画），不再依赖
     * 精确弧段裁剪——截断半径与 patch 对不齐的"烂路口"和裁剪退化导致的
     * 打结都消失。 */
    let spine = buildSpine(points);
    if (spine.length < 2) {
      return {
        roadGeos: [], shoulderGeos: [], curbGeos: [], sidewalkGeos: [],
        vergeGeos: [], whiteGeos: [], yellowGeos: [], spine, cum: [],
      };
    }
    /* 路面围裙（R2 前景断层）：合成场景 ego 停在路起点附近，追尾机位
     * 下半截落在路外地面上读作"车不在路上"。孤端（无邻接 edge 的断头）
     * 沿端部切线外伸 90m 完整走廊（路面+标线+路肩+人行道同 spine 派生，
     * 自动连续）；有邻接的端点不伸，避免标线穿过横路。地库/坡道/高架/
     * 隧道不伸。 */
    spine = extendDeadEndApron(edge, nodes, spine, edgeIdx);
    const markSpine = filterSpineOutsideJunctions(spine, edge.id);

    const lanes = edge.lanes || DEFAULT_LANES;
    const laneWidth = strictLaneWidth(edge);
    const hw = (lanes * laneWidth) / 2;
    const aligned = applySharedAxis(edge, spine, hw);
    const roadSpine = aligned.roadSpine;
    const roadHw = aligned.roadHw;
    const laneRec = aligned.laneRec;
    const roadMarkSpine = (roadSpine === spine) ? markSpine
      : filterSpineOutsideJunctions(roadSpine, edge.id);

    // 路面保持贯穿路口不截断（与 ConnectorView 路口铺装同色沥青无缝衔接，避免外圈留缝）；
    // 标线（pad=6.0）与路肩/路缘石（pad=0）在路口边界精确收口。
    /* GarageView paints the B1 epoxy floor on top (zBase - 0.02) and its aisle
     * arrows at zBase + 0.005. Keep the RoadView ribbon below that floor or it
     * hides every B1 marking (0.10 m above the GarageView layer). */
    const roadY = (edge.type === EDGE_TYPE.GARAGE_HALL) ? Y_ROAD - 0.20 : Y_ROAD;
    const road = ribbonGeo(roadSpine, roadHw, roadY);
    const roadGeos = road ? [road] : [];

    /* 隧道/地道（2026-08-14）：只铺路面，不画标线/路肩/人行道。
     * 地下段若按地表道路全量渲染，俯视时会斜穿街区形成"假路/假路口"噪声
     * （OSM 陆家嘴：延安东路隧道斜穿地表路网，白虚线横跨建筑）。
     * 路面保留（车辆仍可能通行），由 build() 归入 tunnelGeos 暗色网格。 */
    if (isTunnelEdge(edge)) {
      return {
        roadGeos, shoulderGeos: [], curbGeos: [], sidewalkGeos: [],
        vergeGeos: [], whiteGeos: [], yellowGeos: [], spine, cum: buildCumulative(spine),
        tunnel: true,
      };
    }

    /* LOD 分级（阶段3）：走廊远区（detail='low'，corridor_map.py 标注）或微型回转灯泡只铺
     * 路面不画标线/路肩/人行道 → 降 draw call 且消除灯泡回转盘双黄线自交乱团。 */
    if (edge.detail === 'low' || turnaroundBulb) {
      if (turnaroundBulb) {
        if (laneRec) stats.p2Edges++;
        else stats.heuristicEdges++;
      }
      return {
        roadGeos, shoulderGeos: [], curbGeos: [], sidewalkGeos: [],
        vergeGeos: [], whiteGeos: [], yellowGeos: [], spine, cum: buildCumulative(spine),
      };
    }

    // 车库出入口喉道：单车道沥青，不铺路肩/人行道。出口标线停在主路路缘外，
    // 不再把双黄线和边线画进四车道中间。
    const accessKind = accessThroatKind(edge);

    // 路肩（路口边界停；>800 边大图仅在焦点 450m 内铺设 3D 路肩，远景省三角面）
    const shoulderGeos = [];
    if (isNearFocus && !accessKind) {
      const taperHw = aligned.tapered === true;
      for (const seg of roadMarkSpine) {
        const offL = taperHw
          ? seg.map((c) => (c.hw !== undefined ? c.hw : roadHw) + SHOULDER_W * 0.5)
          : (roadHw + SHOULDER_W * 0.5);
        const offR = taperHw
          ? seg.map((c) => -((c.hw !== undefined ? c.hw : roadHw) + SHOULDER_W * 0.5))
          : -(roadHw + SHOULDER_W * 0.5);
        const sL = ribbonGeo(offsetSpine(seg, offL, SHOULDER_W * 0.5), SHOULDER_W * 0.5, Y_SHOULDER);
        const sR = ribbonGeo(offsetSpine(seg, offR, SHOULDER_W * 0.5), SHOULDER_W * 0.5, Y_SHOULDER);
        if (sL) shoulderGeos.push(sL);
        if (sR) shoulderGeos.push(sR);
      }
    }

    const whiteGeos = [];
    const yellowGeos = [];

    // 路缘边线（白实线）：路缘内缩。外沿=实线（真路约定 + 静态 invariant
    // 「外沿=实线」一致）；虚线只用于同向车道分隔。边线比车道线宽（0.20m vs
    // 0.15m）且略高（0.14m vs 0.13m），远距离可见，与车道分隔虚线视觉区分明显。
    // 有 lane_data：只画 lanes[].markings（数据即几何）。P2 返回 0
    //（空 markings / 全被路口裁掉）也禁止启发式，否则会按 lanes×width 再发明一套。
    // 无 lane_data：straight_road 等 demo 才走启发式，画在已对齐的 roadMarkSpine 上。
    const isGarageHall = edge.type === EDGE_TYPE.GARAGE_HALL;
    const isOpenRamp = edge.type === EDGE_TYPE.OPEN_RAMP;
    let paintMarkSpine = filterSpineOutsideJunctions(roadSpine, edge.id, 6.0);
    if (accessKind === 'exit_merge') {
      paintMarkSpine = paintMarkSpine.flatMap((seg) => clipSpineSouthOf(seg, -6.6));
    }

    if (isGarageHall) {
      // B1 地下车库由 GarageView 统一绘制地坪、车位线、导向箭头与中心黄虚线，
      // 跳过 RoadView 的双向双黄实线与边线，消除地库内双黄线重叠。
    } else if (aligned.tapered) {
      /* lane_taper 楔形过渡段标线：外缘白实线随局部半宽走；内部车道分隔**平行于锚边**
         （锚边系横向偏移恒为 k*laneWidth），按局部宽度裁剪 → 车道逐条出现/消失，
         而不是整幅路面一起扇形展开。锚边侧不画线（相邻道路自带边线）。 */
      stats.heuristicEdges++;
      const tSide = aligned.taperSide;
      const tLw = aligned.laneWidth;
      const maxLanes = Math.max(aligned.taperFrom, aligned.taperTo);
      const hwAt = (c) => (c.hw !== undefined ? c.hw : 0);
      for (const seg of paintMarkSpine) {
        pushEdgeLineWithAccessOpenings(whiteGeos, seg,
          seg.map((c) => tSide * (hwAt(c) - EDGE_INSET)));
        for (let k = 1; k < maxLanes; k++) {
          const need = k * tLw;
          const sub = seg.filter((c) => hwAt(c) * 2 >= need - 1e-6);
          if (sub.length < 2) continue;
          const offs = sub.map((c) => tSide * (need - hwAt(c)));
          for (const g of dashedLine(sub, offs)) whiteGeos.push(g);
        }
      }
    } else if (laneRec && !isOpenRamp) {
      buildLaneMarkingsInto(laneRec, edge.id, whiteGeos, yellowGeos, isDistant);
      stats.p2Edges++;
    } else {
      stats.heuristicEdges++;
      for (const seg of paintMarkSpine) {
        pushEdgeLineWithAccessOpenings(whiteGeos, seg, roadHw - EDGE_INSET);
        pushEdgeLineWithAccessOpenings(whiteGeos, seg, -(roadHw - EDGE_INSET));
      }

      // 标线按 GB 5768 语义生成（与 extract_city_map._markings / json_to_xodr
      // 一致，单一真相）：对向分隔=双黄实线（地库出口坡道采用单黄虚线衔接 B1）；
      // 同向车道分隔=白色虚线；外缘白实线由上方 edgeLine 负责。
      const oneway = edge.oneway === true;
      const nPerSide = oneway ? lanes : Math.max(1, Math.floor(lanes / 2));
      for (const seg of paintMarkSpine) {
        for (let k = 1; k < lanes; k++) {
          const d = -roadHw + k * laneWidth;
          const isCenter = !oneway && k === nPerSide;
          if (isCenter) {
            if (isOpenRamp) {
              for (const g of dashedLine(seg, d)) yellowGeos.push(g);
            } else {
              const CENTER_GAP = 0.12;
              const left = solidLine(seg, d - CENTER_GAP);
              const right = solidLine(seg, d + CENTER_GAP);
              if (left) yellowGeos.push(left);
              if (right) yellowGeos.push(right);
            }
          } else {
            for (const g of dashedLine(seg, d)) whiteGeos.push(g);
          }
        }
      }
    }

    const curbGeos = [];
    const sidewalkGeos = [];
    const vergeGeos = [];

    const minZ = spine.reduce((m, p) => Math.min(m, p.py || 0), 0);
    const maxZ = spine.reduce((m, p) => Math.max(m, p.py || 0), 0);
    const isGarageOrRamp = isGarageOrRampEdge(edge);
    const isElevated = edge.bridge === true || maxZ >= 1.5;
    const isTunnel = !isGarageOrRamp && (edge.tunnel === true || isTunnelEdge(edge) || minZ <= -1.5);

    const deckGeos = [];
    const deckCollectors = { shadow: [], joints: [], barrierPanel: [], barrierFrame: [], planting: [] };
    if (isElevated && (_totalEdges <= 800 || distToFocus <= 900)) {
      const deck = bridgeDeckGeo(roadSpine, roadHw, edge.id, {
        skipSide: aligned.tapered ? -aligned.taperSide : 0,
        collectors: deckCollectors,
      });
      if (deck) deckGeos.push(deck);
    } else if (isTunnel && (_totalEdges <= 800 || distToFocus <= 900)) {
      const tube = tunnelStructureGeo(roadSpine, roadHw);
      if (tube) curbGeos.push(tube);
    } else if (!isElevated && !isTunnel && !isGarageOrRamp && isNearFocus) {
      const edgeType = String(edge.type || '').toLowerCase();
      const isSyntheticUrban = edgeType === EDGE_TYPE.URBAN ||
        String(edge.name || '').toLowerCase().includes('urban');
      const isOsmUrban = Boolean(laneRec) &&
        !edgeType.endsWith('_link') &&
        URBAN_OSM_TYPES.has(edgeType);

      if (isSyntheticUrban && !laneRec) {
        const strips = [
          { off: roadHw + SHOULDER_W + CURB_W * 0.5, hw: CURB_W * 0.5, y: Y_CURB, pad: 0.25, out: curbGeos },
          { off: roadHw + SHOULDER_W + CURB_W + SIDEWALK_W * 0.5, hw: SIDEWALK_W * 0.5, y: Y_SIDEWALK, pad: 0.35, out: sidewalkGeos },
          /* R6 撤回口径（R7 复核）：verge 草带删除后四角橄榄矩形
           * 面仍在——真源不是 verge，是人行道/路缘被路口净空截断后
           * 四角露出地面（ConnectorView 角部铺装扇面补齐，见该文件）。
           * verge 副作用：人行道外缘直切草地无过渡，补外缘路缘带
           * （与内路缘同材质）作 sidewalk→grass 落地过渡。 */
          { off: roadHw + SHOULDER_W + CURB_W + SIDEWALK_W + CURB_W * 0.5, hw: CURB_W * 0.5, y: Y_CURB, pad: 0.25, out: curbGeos },
          /* R8 verge 路肩土带层次：人行道外缘路缘外加 1.1m 土草带
           * （sidewalk→curb→土草→地面四级过渡，旧版人行道直切草原）。
           * 路口净空截断的角部缺口由 ConnectorView 扇面（外缘
           * hw+4.7 覆盖土带外缘 hw+4.56）补齐，不再现 R6 橄榄板。 */
          { off: roadHw + SHOULDER_W + CURB_W + SIDEWALK_W + CURB_W + 0.55, hw: 0.55, y: Y_VERGE, pad: 0.3, out: vergeGeos },
        ];
        for (const seg of roadMarkSpine) {
          for (const side of [-1, 1]) {
            for (const st of strips) {
              const latOff = side * st.off;
              for (const run of splitSpineByClearance(seg, edge.id, latOff, st.hw + st.pad)) {
                const geo = ribbonGeo(offsetSpine(run, latOff, st.hw), st.hw, st.y);
                if (geo) st.out.push(geo);
              }
            }
          }
        }
      } else if (isOsmUrban || isSyntheticUrban) {
        for (const seg of roadMarkSpine) {
          for (const side of [-1, 1]) {
            const curbOff = side * (roadHw + SHOULDER_W + CURB_W * 0.5);
            for (const cRun of splitSpineByClearance(seg, edge.id, curbOff, CURB_W * 0.5 + 0.25)) {
              const curb = ribbonGeo(offsetSpine(cRun, curbOff, CURB_W * 0.5), CURB_W * 0.5, Y_CURB);
              if (curb) curbGeos.push(curb);
            }
            const swOff = side * (roadHw + SHOULDER_W + CURB_W + OSM_SIDEWALK_W * 0.5);
            for (const sRun of splitSpineByClearance(seg, edge.id, swOff, OSM_SIDEWALK_W * 0.5 + 0.35)) {
              const sidewalk = ribbonGeo(offsetSpine(sRun, swOff, OSM_SIDEWALK_W * 0.5), OSM_SIDEWALK_W * 0.5, Y_SIDEWALK);
              if (sidewalk) sidewalkGeos.push(sidewalk);
            }
            // R8 OSM urban 同口径土草带（0.9m，人行道外收边）
            const vgOff = side * (roadHw + SHOULDER_W + CURB_W + OSM_SIDEWALK_W + 0.45);
            for (const vRun of splitSpineByClearance(seg, edge.id, vgOff, 0.45 + 0.3)) {
              const verge = ribbonGeo(offsetSpine(vRun, vgOff), 0.45, Y_VERGE);
              if (verge) vergeGeos.push(verge);
            }
          }
        }
      }
    }

    return {
      roadGeos, shoulderGeos, curbGeos, sidewalkGeos, vergeGeos,
      deckGeos, shadowGeos: deckCollectors.shadow, jointGeos: deckCollectors.joints,
      barrierPanelGeos: deckCollectors.barrierPanel,
      barrierFrameGeos: deckCollectors.barrierFrame,
      plantingGeos: deckCollectors.planting,
      whiteGeos, yellowGeos, spine, cum: buildCumulative(spine),
    };
  }

  /** 车库出口汇入 / 右转进场。live 拓扑里 xodr road name 就是这个 type。 */
  function accessThroatKind(edge) {
    const t = String((edge && edge.type) || '');
    const n = String((edge && edge.name) || '');
    if (t === 'exit_merge' || n.indexOf('exit_merge') !== -1) return 'exit_merge';
    if (t === 'right_in' || n.indexOf('right_in') !== -1) return 'right_in';
    return '';
  }

  /** 只保留主路南缘以外的样点（ENU y <= yMax）。出口标线用它停在路缘外。 */
  function clipSpineSouthOf(spine, yMax) {
    const runs = [];
    let cur = [];
    for (let i = 0; i < spine.length; i++) {
      const p = spine[i];
      if (-p.pz <= yMax) cur.push(p);
      else if (cur.length >= 2) { runs.push(cur); cur = []; }
      else cur = [];
    }
    if (cur.length >= 2) runs.push(cur);
    return runs;
  }

  /** 路口边界停：委托 TopologyModel 把 spine 按「到最近 junction 中心 > radius」
   *  拆成若干连续段（路口内不画标线/侧向元素），返回段数组（每段 ≥2 点）。
   *  路面不截断（贯穿路口），只有标线/侧向元素用这些段，避免中心线连桥穿路口。 */
  function filterSpineOutsideJunctions(spine, edgeId, pad = 0) {
    if (!_topo) return [spine];
    return _topo.segmentsOutsideJunctions(edgeId, spine, pad);
  }

  /** 从 edge nodes 构建（兼容三种 edge 格式） */
  function parseNodes(edge) {
    let nodes = edge.nodes;
    if (!nodes || nodes.length < 2) {
      const len = edge.length_m || 100;
      const h = edge.heading || 0;
      const sx = edge.start_x || 0, sz = edge.start_z || 0;
      const [fex, fey] = forwardENU(h);
      nodes = [[sx, sz, 0], [sx + fex * len, sz + fey * len, 0]];
    } else if (nodes[0] && typeof nodes[0] === 'object' && !Array.isArray(nodes[0])) {
      nodes = nodes.map(n => [n.x || 0, n.y || 0, n.z || 0]);
    }
    return nodes;
  }

  /** 检测 edge 是否为匝道。
   *  2026-08 P1：**不要用 oneway 判匝道**——oneway 是单行道（城市主干道普遍），
   *  不是匝道。旧判断含 `edge.oneway === true`，导致 OSM 330/491 条单行道被
   *  误判为匝道：① 主路画成匝道样式（无双黄中心线/城市路肩）；② build() 第二遍
   *  匝道循环 ramp×main 全组合跑 findRampConnection（330×161 次 O(n) 点扫）→
   *  RoadView.build ~3s 卡顿首帧。匝道只由 type=ramp_curve 或 name 含 ramp 判定。 */
  function isRampEdge(edge) {
    if (isGarageOrRampEdge(edge)) return false;
    return edge.type === EDGE_TYPE.RAMP_CURVE
      || (edge.name && edge.name.indexOf('ramp') !== -1);
  }

  /** 从 road_network 构建全部路面 + 车道线 + 路肩 */
  function build(roadNetwork) {
    disposeOwned(roadGroup);
    while (roadGroup.children.length) roadGroup.remove(roadGroup.children[0]);
    built = false;
    stats = { rampTransitions: 0, doubleYellowCenterlines: 0, p2Edges: 0, heuristicEdges: 0 };

    if (!roadNetwork || !roadNetwork.edges || roadNetwork.edges.length === 0) {
      setGroundAuthoritativeMode(false);
      return;
    }
    setGroundAuthoritativeMode(isAuthoritativeMap(roadNetwork));

    _totalEdges = roadNetwork.edges.length;
    _accessAnchors = [];
    // R3：权威地图（OSM/lane_data/多路段）不外伸围裙——真实路网断头
    // 是数据事实，外伸会穿横路/建筑；仅合成小场景为追尾机位前景外伸。
    _apronAllowed = !isAuthoritativeMap(roadNetwork);
    if (_apronAllowed) {
      const apron = _computeDeadEnds(roadNetwork.edges);
      _deadEnds = apron.dead;
      _apronLimits = apron.limits;
    } else {
      _deadEnds = new Set();
      _apronLimits = new Map();
    }
    for (const ae of roadNetwork.edges) {
      const ak = String(ae.type || '').toLowerCase();
      const ans = ae.nodes;
      if (!ans || ans.length < 2) continue;
      if (ak === 'exit_merge' || ak === 'right_in') {
        const pt = (ak === 'exit_merge') ? ans[ans.length - 1] : ans[0];
        _accessAnchors.push({ px: pt[0], pz: -pt[1] });
        continue;
      }
      /* 匝道汇入/分流标线对账（2026-12-22）：主路边线在加减速
       * 车道段应为虚线（可跨越并线），实线只保留鼻端外侧。
       * 每个匝道端点登记鼻端开口（±22m 虚线）+ 沿行车方向偏移的
       * 过渡段开口（merge 向后/ diverge 向前覆盖整个渐变段），
       * pushEdgeLineWithAccessOpenings 据此把实线改虚线。 */
      if (!isRampEdge(ae)) continue;
      const taperLen = Math.max(TAPER_MIN_M, Math.min(TAPER_MAX_M,
        Number(ae.taper_length_m ?? ae.accel_length_m ?? ae.decel_length_m)
        || TAPER_DEFAULT_M));
      const ends = [
        { pt: ans[0], next: ans[1], role: 'diverge' },
        { pt: ans[ans.length - 1], next: ans[ans.length - 2], role: 'merge' },
      ];
      for (const { pt, next, role } of ends) {
        const px = Array.isArray(pt) ? pt[0] : pt.x;
        const py = Array.isArray(pt) ? pt[1] : pt.y;
        const nx2 = Array.isArray(next) ? next[0] : next.x;
        const ny2 = Array.isArray(next) ? next[1] : next.y;
        /* 行车方向（ENU）：diverge 自端点向外，merge 自上游向端点 */
        let fx = role === 'diverge' ? nx2 - px : px - nx2;
        let fy = role === 'diverge' ? ny2 - py : py - ny2;
        const fl = Math.hypot(fx, fy) || 1;
        fx /= fl; fy /= fl;
        _accessAnchors.push({ px, pz: -py });
        const shift = taperLen * 0.5;
        const cx = role === 'merge' ? px - fx * shift : px + fx * shift;
        const cy = role === 'merge' ? py - fy * shift : py + fy * shift;
        _accessAnchors.push({ px: cx, pz: -cy, halfLen: shift });
      }
    }
    _hasFocus = false;
    _focusX = 0;
    _focusZ = 0;
    if (Number.isFinite(roadNetwork.focus_x) && Number.isFinite(roadNetwork.focus_y)) {
      const [fx, , fz] = worldToThree(roadNetwork.focus_x, roadNetwork.focus_y, 0);
      _focusX = fx;
      _focusZ = fz;
      _hasFocus = true;
    } else if (_totalEdges > 800) {
      let sx = 0, sy = 0, cnt = 0;
      const blds = Array.isArray(roadNetwork.buildings) ? roadNetwork.buildings : [];
      if (blds.length > 0) {
        for (const b of blds) {
          const fp = Array.isArray(b.footprint) && b.footprint.length ? b.footprint[0] : null;
          if (fp) { sx += Number(fp[0]) || 0; sy += Number(fp[1]) || 0; cnt++; }
        }
      } else {
        const step = Math.max(1, Math.floor(_totalEdges / 256));
        for (let i = 0; i < _totalEdges; i += step) {
          const ns = roadNetwork.edges[i] && roadNetwork.edges[i].nodes;
          if (Array.isArray(ns) && ns.length) {
            const p = ns[ns.length >> 1];
            const px = Array.isArray(p) ? p[0] : p.x;
            const py = Array.isArray(p) ? p[1] : p.y;
            sx += Number(px) || 0;
            sy += Number(py) || 0;
            cnt++;
          }
        }
      }
      if (cnt > 0) {
        const [fx, , fz] = worldToThree(sx / cnt, sy / cnt, 0);
        _focusX = fx;
        _focusZ = fz;
        _hasFocus = true;
      }
    }

    // 交叉口拓扑：TopologyModel 单一事实源（按 roadNetworkHash 缓存，
    // 与 ConnectorView/TreeView/StreetlightView/BarrierView 共享同一次计算）
    _topo = getTopology(roadNetwork);
    _laneData = roadNetwork.lane_data || null;
    _subsurfaceCutouts = computeSubsurfaceCutouts(roadNetwork);
    _axisByEdgeId = new Map();
    _roadOccGrid = new Map();
    if (_roadOccGrid) {
      for (const edge of roadNetwork.edges) {
        if (!edge || isTunnelEdge(edge)) continue;
        const eid = String(edge.id);
        const axis = (_topo && _topo.edgeAxis ? _topo.edgeAxis(eid) : null)
          || computeEdgeAxis(edge, _laneData);
        _axisByEdgeId.set(eid, axis);
        if (!axis || !axis.ok || axis.spine.length < 2) continue;
        const sp = axis.spine;
        if (_totalEdges > 800 && _hasFocus) {
          const mid = sp[sp.length >> 1];
          if (Math.hypot(mid.px - _focusX, mid.pz - _focusZ) > 520 &&
            Math.hypot(sp[0].px - _focusX, sp[0].pz - _focusZ) > 520 &&
            Math.hypot(sp[sp.length - 1].px - _focusX, sp[sp.length - 1].pz - _focusZ) > 520) {
            continue;
          }
        }
        const hwMax = axis.halfWidth || 3.5;
        const pad = hwMax + MAX_OCC_CLEARANCE_M;
        const stride = Math.max(1, Math.floor(sp.length / 16));
        for (let i = 0; i < sp.length - 1; i += stride) {
          const a = sp[i];
          const b = sp[Math.min(sp.length - 1, i + stride)];
          /* lane_taper：逐段取局部半宽（保守取两端较大者），普通 edge 仍是标量。 */
          const hw = (a.hw !== undefined && b.hw !== undefined) ? Math.max(a.hw, b.hw) : hwMax;
          const minX = Math.min(a.px, b.px) - hw;
          const maxX = Math.max(a.px, b.px) + hw;
          const minZ = Math.min(a.pz, b.pz) - hw;
          const maxZ = Math.max(a.pz, b.pz) + hw;
          const seg = {
            id: eid, x0: a.px, z0: a.pz, x1: b.px, z1: b.pz,
            minX, maxX, minZ, maxZ,
            hw, py: ((a.py || 0) + (b.py || 0)) * 0.5,
          };
          const minCx = Math.floor((Math.min(a.px, b.px) - pad) / OCC_CELL);
          const maxCx = Math.floor((Math.max(a.px, b.px) + pad) / OCC_CELL);
          const minCz = Math.floor((Math.min(a.pz, b.pz) - pad) / OCC_CELL);
          const maxCz = Math.floor((Math.max(a.pz, b.pz) + pad) / OCC_CELL);
          for (let cx = minCx; cx <= maxCx; cx++) {
            for (let cz = minCz; cz <= maxCz; cz++) {
              const k = `${cx},${cz}`;
              let bucket = _roadOccGrid.get(k);
              if (!bucket) { bucket = []; _roadOccGrid.set(k, bucket); }
              bucket.push(seg);
            }
          }
        }
      }
    }

    // R17 轮迹分桶：主路/匝道几何按 edge.lane_width + 相位
    // （半宽 mod 车道宽）分桶，每桶一份材质（uniform 车道宽
    // = 真实值）。R16 写死主路 3.5/匝道 3.0，3.2m 权威图
    // 轮迹逐车道漂移 0.3m/车道、与标线错位。相位偏移令
    // 奇数车道/权威半宽下边界仍对齐 phase=0。
    const roadBuckets = new Map();
    const rampBuckets = new Map();
    const pushBucket = (map, geos, edge, fallbackLw) => {
      if (!geos.length) return;
      // R18 lane_width 严格 typeof：字符串/布尔/数组不蒙混，
      // 非法回退该 kind 缺省宽；桶键与 uniform 同用 spec 量化值
      // （phase 吸附 {0,lw/2}、离群宽粗量化，见 laneWearBucketSpec）
      const lw = strictLaneWidth(edge, fallbackLw); // R19 与几何层同口径
      const axis = _axisByEdgeId && _axisByEdgeId.get(String(edge.id));
      const hw = (axis && axis.halfWidth > 0)
        ? axis.halfWidth : ((Number(edge.lanes) || DEFAULT_LANES) * lw) / 2;
      const spec = laneWearBucketSpec(lw, hw % lw);
      let b = map.get(spec.key);
      if (!b) {
        b = { geos: [], laneWidthM: spec.laneWidthM, phaseOffsetM: spec.phaseOffsetM, meshes: 0 };
        map.set(spec.key, b);
      }
      for (const g of geos) b.geos.push(g);
    };
    // R18 桶数硬上限：每 kind ≤ laneWearBucketsMaxPerKind，
    // 超限时按 geos 数保留 top-max 桶，其余桶几何并入宽最
    // 接近的保留桶（同 phase 优先）——被并几何的轮迹周期/
    // 相位按保留桶 uniform 渲染，与自身 lane_width 有漂移
    // （R19 注释与实现对齐：保留口径是 geos 数非离群程度），
    // 桶数不随地图 lane_width 离散值个数无界增长
    const capBuckets = (map) => {
      const max = CITY_PERF_BUDGET.laneWearBucketsMaxPerKind;
      if (map.size <= max) return;
      const sorted = [...map.entries()].sort((a, b) => b[1].geos.length - a[1].geos.length);
      const keep = sorted.slice(0, max);
      for (const [key, b] of sorted.slice(max)) {
        let best = keep[0][1]; let bestD = Infinity;
        for (const [, k] of keep) {
          const d = Math.abs(k.laneWidthM - b.laneWidthM)
            + (k.phaseOffsetM === b.phaseOffsetM ? 0 : 0.01);
          if (d < bestD) { bestD = d; best = k; }
        }
        for (const g of b.geos) best.geos.push(g);
        map.delete(key);
      }
    };
    const shoulderGeos = [];
    const curbGeos = [];
    const deckGeos = [];      // 高架箱梁+Jersey 墙（顶点色 AO，独立混凝土材质）
    const shadowGeos = [];    // 桥下影带
    const jointGeos = [];     // 伸缩缝暗线
    const barrierPanelGeos = []; // 声屏障透明板
    const barrierFrameGeos = []; // 声屏障钢骨架
    const plantingGeos = [];  // 桥下中央绿化带
    const sidewalkGeos = [];
    const vergeGeos = []; // 匝道绿色隔离带（SCENE.verge 锁定色）
    const soilGeos = [];  // R8 城市路 verge 土草带（SCENE.vergeSoil）
    const whiteLineGeos = [];
    const yellowLineGeos = [];
    const tunnelGeos = [];

    // 收集所有主路 edge 的 spine（用于汇入区检测）
    const mainRoadSpines = [];

    // 第一遍：主路渲染
    for (let edgeIdx = 0; edgeIdx < roadNetwork.edges.length; edgeIdx++) {
      const edge = roadNetwork.edges[edgeIdx];
      if (isRampEdge(edge)) continue;
      const nodes = parseNodes(edge);
      const result = buildStandardRoad(edge, nodes, edgeIdx);
      if (result.tunnel) {
        for (const g of result.roadGeos) tunnelGeos.push(g);
      } else {
        pushBucket(roadBuckets, result.roadGeos, edge, LANE_WIDTH);
      }
      for (const g of result.shoulderGeos) shoulderGeos.push(g);
      for (const g of result.curbGeos) curbGeos.push(g);
      for (const g of result.deckGeos || []) deckGeos.push(g);
      for (const g of result.shadowGeos || []) shadowGeos.push(g);
      for (const g of result.jointGeos || []) jointGeos.push(g);
      for (const g of result.barrierPanelGeos || []) barrierPanelGeos.push(g);
      for (const g of result.barrierFrameGeos || []) barrierFrameGeos.push(g);
      for (const g of result.plantingGeos || []) plantingGeos.push(g);
      for (const g of result.sidewalkGeos) sidewalkGeos.push(g);
      for (const g of result.vergeGeos) soilGeos.push(g); // 城市土草带
      for (const g of result.whiteGeos) whiteLineGeos.push(g);
      for (const g of result.yellowGeos) yellowLineGeos.push(g);
      if (result.yellowGeos.length === 2) stats.doubleYellowCenterlines++;
      if (result.spine.length >= 2) {
        mainRoadSpines.push({ edge, spine: result.spine, cum: result.cum });
      }
    }

    // 第二遍：匝道渲染
    for (const edge of roadNetwork.edges) {
      if (!isRampEdge(edge)) continue;
      const nodes = parseNodes(edge);
      const result = buildRamp(edge, nodes);
      pushBucket(rampBuckets, result.roadGeos, edge, RAMP_LANE_W); // R17 匝道同分桶（真 lane_width，非写死 3.0）
      for (const g of result.shoulderGeos) shoulderGeos.push(g);
      for (const g of result.whiteGeos) whiteLineGeos.push(g);
      /* 匝道箱梁 + 防撞墙必须落地：2026-12-09 之前这里漏搬，elevated
       * ramp_curve 只剩裸沥青带，侧面看是悬空纸片。桥头接缝处由
       * bridgeDeckGeo 的邻道净空判定自动收掉侧墙。 */
      for (const g of result.curbGeos) curbGeos.push(g);
      for (const g of result.deckGeos || []) deckGeos.push(g);
      for (const g of result.shadowGeos || []) shadowGeos.push(g);
      for (const g of result.jointGeos || []) jointGeos.push(g);
      for (const g of result.barrierPanelGeos || []) barrierPanelGeos.push(g);
      for (const g of result.barrierFrameGeos || []) barrierFrameGeos.push(g);
      for (const g of result.plantingGeos || []) plantingGeos.push(g);

      // 在几何上真正贴合主路的平行匝道上，补齐加速/减速车道、
      // 渐变并道线和导流 V 线；普通端点转弯不会误触发。
      if (result.spine && result.spine.length >= 2) {
        for (const ms of mainRoadSpines) {
          const transition = buildRampTransition(edge, result.spine, result.cum, ms);
          // 过渡段梯形路面属主路车道宽桶（taper UV 横向同口径）
          pushBucket(roadBuckets, transition.roadGeos, ms.edge, LANE_WIDTH);
          if (transition.roadGeos.length) stats.rampTransitions++;
          for (const g of transition.whiteGeos) {
            whiteLineGeos.push(g);
          }
          for (const g of transition.vergeGeos) vergeGeos.push(g);
        }
      }
    }

    // ── 合并 + 上材质 ──

    // 主路路面：沥青 PBR（由 GroundView 正向 +4/+8 退让底面深度，路面仅用极小负偏移 -0.5/-1，绝不吞噬上方轨迹/感知层）
    // R17 每 lane_width 桶一份材质：draw = tile 数 × 桶数
    // （合成场景 1 桶不变，权威图少数离散宽），shader 程序
    // 共享同一缓存键、仅 uniform 不同。stats 记账供单测/证据。
    capBuckets(roadBuckets);
    capBuckets(rampBuckets);
    _asphaltMats = [];
    for (const b of roadBuckets.values()) {
      const mat = new THREE.MeshStandardMaterial({
        color: ASPHALT_COLOR,
        map: _asphaltTex,
        normalMap: _asphaltNormal,
        normalScale: new THREE.Vector2(0.22, 0.22), // R7 法线收敛，近景不再砂纸
        roughness: 0.88,
        metalness: 0.02,
        side: THREE.DoubleSide,
        polygonOffset: true, polygonOffsetFactor: -0.5, polygonOffsetUnits: -1,
      });
      applyLaneWear(mat, makeWearTexture(true),
        { laneWidthM: b.laneWidthM, phaseOffsetM: b.phaseOffsetM, uvTileM: ASPHALT_TILE_M });
      mat.name = 'asphalt-lw' + b.laneWidthM.toFixed(2)
        + (b.phaseOffsetM > 0 ? '-ph' + b.phaseOffsetM.toFixed(2) : '');
      _asphaltMats.push(mat);
      b.meshes = addMergedByTile(b.geos, mat, 1);
    }

    // 匝道路面（略浅色，R17 同分桶：真 lane_width）
    _rampMats = [];
    for (const b of rampBuckets.values()) {
      const mat = new THREE.MeshStandardMaterial({
        color: RAMP_COLOR,
        map: _asphaltTex,
        normalMap: _asphaltNormal,
        normalScale: new THREE.Vector2(0.4, 0.4),
        roughness: 0.85,
        metalness: 0.02,
        side: THREE.DoubleSide,
        polygonOffset: true, polygonOffsetFactor: -0.5, polygonOffsetUnits: -1,
      });
      applyLaneWear(mat, makeWearTexture(true),
        { laneWidthM: b.laneWidthM, phaseOffsetM: b.phaseOffsetM, uvTileM: ASPHALT_TILE_M });
      mat.name = 'ramp-lw' + b.laneWidthM.toFixed(2)
        + (b.phaseOffsetM > 0 ? '-ph' + b.phaseOffsetM.toFixed(2) : '');
      _rampMats.push(mat);
      b.meshes = addMergedByTile(b.geos, mat, 1);
    }
    stats.laneWearBuckets = [
      ...[...roadBuckets.values()].map((b) => ({
        kind: 'road', laneWidthM: b.laneWidthM, phaseOffsetM: b.phaseOffsetM,
        geos: b.geos.length, meshes: b.meshes,
      })),
      ...[...rampBuckets.values()].map((b) => ({
        kind: 'ramp', laneWidthM: b.laneWidthM, phaseOffsetM: b.phaseOffsetM,
        geos: b.geos.length, meshes: b.meshes,
      })),
    ];
    // R18 预算口径实测记账：沥青 mesh 总数（桶×tile）入 stats，
    // 上限 CITY_PERF_BUDGET.laneWearAsphaltMeshesMax，三真图入测
    stats.asphaltMeshes = stats.laneWearBuckets.reduce((n, b) => n + b.meshes, 0);
    stats.laneWearBucketCount = stats.laneWearBuckets.length;

    // 隧道/地道路面（暗色、无标线：俯视读作地下走廊，不斜穿街区抢眼）
    if (tunnelGeos.length) {
      const mat = new THREE.MeshStandardMaterial({
        color: TUNNEL_COLOR,
        roughness: 0.92,
        metalness: 0.0,
        side: THREE.DoubleSide,
        polygonOffset: true, polygonOffsetFactor: -0.5, polygonOffsetUnits: -1,
      });
      addMergedByTile(tunnelGeos, mat);
    }

    // 路肩
    if (shoulderGeos.length) {
      const shoulderMat = new THREE.MeshStandardMaterial({
        color: SHOULDER_COLOR,
        roughness: 0.85,
        metalness: 0.05,
        side: THREE.DoubleSide,
        polygonOffset: true, polygonOffsetFactor: 0.5, polygonOffsetUnits: 1,
      });
      applyWorldDetail(shoulderMat, makeConcreteTexture(), { tileM: 4, strength: 0.7 });
      addMergedByTile(shoulderGeos, shoulderMat);
    }

    // 城市路缘石、人行道和绿化带分别合批（瓦片化，见 addMergedByTile），静态路网不随帧更新。
    const addSurface = function (geometries, color, roughness, poFactor = 0.5, detail = null) {
      if (!geometries.length) return;
      const mat = new THREE.MeshStandardMaterial({
        color, roughness, metalness: 0, side: THREE.DoubleSide,
        polygonOffset: true, polygonOffsetFactor: poFactor, polygonOffsetUnits: poFactor * 2,
        // R19 土草带边缘 alpha 羽化需透明 pass（detail.transparent）
        ...(detail && detail.transparent
          ? { transparent: true, depthWrite: false } : {}),
      });
      // 世界坐标细节：路缘分段缝/人行道方砖接缝/绿化草纹，尺度与几何无关
      if (detail) applyWorldDetail(mat, detail.texture, detail);
      addMergedByTile(geometries, mat);
    };
    addSurface(curbGeos, CURB_COLOR, 0.78, -1,
      { texture: makeCurbTexture(), tileM: 2, strength: 0.9 });

    /* 高架箱梁/Jersey 墙：混凝土色系材质（与墩/盖梁同基色微差，
     * 不再借路缘石暖色），顶点色 AO 分面；瓦片合批保 frustum culling。 */
    stats.bridgeDeckGeos = deckGeos.length;
    stats.bridgeShadowGeos = shadowGeos.length;
    stats.bridgeJointGeos = jointGeos.length;
    stats.soundBarrierGeos = barrierPanelGeos.length;
    stats.underPlantingGeos = plantingGeos.length;
    if (deckGeos.length) {
      const deckMat = new THREE.MeshStandardMaterial({
        color: SCENE.bridgeConcrete, roughness: 0.9, metalness: 0,
        vertexColors: true, side: THREE.DoubleSide,
      });
      applyWorldDetail(deckMat, makeConcreteTexture(), { tileM: 4, strength: 0.75 });
      deckMat.name = 'bridge-deck';
      stats.bridgeDeckMeshes = addMergedByTile(
        deckGeos, deckMat, 0, ['position', 'normal', 'uv', 'color']);
    }
    /* 桥下影带：单 mesh 合批（三角少，frustum 收益低，省 draw call）；
     * 顶点 RGBA alpha 横向渐变，low/ultra 档按 DECOR 名单隐藏。 */
    if (shadowGeos.length) {
      const shadowMat = new THREE.MeshBasicMaterial({
        vertexColors: true, transparent: true, depthWrite: false,
        side: THREE.DoubleSide,
        polygonOffset: true, polygonOffsetFactor: -2, polygonOffsetUnits: -4,
      });
      shadowMat.name = 'bridge-shadow-band';
      const merged = mergeGeometries(shadowGeos, ['position', 'normal', 'uv', 'color']);
      if (merged && merged.attributes.position.count > 0) {
        const mesh = new THREE.Mesh(merged, shadowMat);
        mesh.name = 'bridge-shadow-band';
        mesh.renderOrder = 1;
        mesh.frustumCulled = false;
        roadGroup.add(mesh);
      }
    }
    /* 伸缩缝暗线：单 mesh，low/ultra 隐藏。 */
    if (jointGeos.length) {
      const jointMat = new THREE.MeshStandardMaterial({
        color: SCENE.bridgeJoint, roughness: 0.95, metalness: 0,
        side: THREE.DoubleSide,
        polygonOffset: true, polygonOffsetFactor: -3, polygonOffsetUnits: -6,
      });
      jointMat.name = 'bridge-expansion-joint';
      const merged = mergeGeometries(jointGeos);
      if (merged && merged.attributes.position.count > 0) {
        const mesh = new THREE.Mesh(merged, jointMat);
        mesh.name = 'bridge-expansion-joint';
        mesh.renderOrder = 2;
        mesh.frustumCulled = false;
        roadGroup.add(mesh);
      }
    }
    /* 声屏障：透明板 + 深灰钢骨架各单 mesh 合批，low/ultra 隐藏。 */
    if (barrierPanelGeos.length) {
      const panelMat = new THREE.MeshStandardMaterial({
        color: SCENE.soundBarrierGlass, roughness: 0.25, metalness: 0.1,
        transparent: true, opacity: 0.38, side: THREE.DoubleSide,
        depthWrite: false,
      });
      panelMat.name = 'bridge-sound-barrier';
      const mergedPanel = mergeGeometries(barrierPanelGeos);
      if (mergedPanel && mergedPanel.attributes.position.count > 0) {
        const mesh = new THREE.Mesh(mergedPanel, panelMat);
        mesh.name = 'bridge-sound-barrier';
        mesh.renderOrder = 3;
        mesh.frustumCulled = false;
        roadGroup.add(mesh);
      }
      const frameMat = new THREE.MeshStandardMaterial({
        color: SCENE.pierPipe, roughness: 0.5, metalness: 0.5,
        side: THREE.DoubleSide,
      });
      frameMat.name = 'bridge-sound-barrier-frame';
      const mergedFrame = mergeGeometries(barrierFrameGeos);
      if (mergedFrame && mergedFrame.attributes.position.count > 0) {
        const mesh = new THREE.Mesh(mergedFrame, frameMat);
        mesh.name = 'bridge-sound-barrier-frame';
        mesh.frustumCulled = false;
        roadGroup.add(mesh);
      }
    }
    /* 桥下中央绿化带：草纹带单 mesh，low/ultra 隐藏。 */
    if (plantingGeos.length) {
      const plantMat = new THREE.MeshStandardMaterial({
        color: VERGE_COLOR, roughness: 1.0, metalness: 0,
        side: THREE.DoubleSide,
        polygonOffset: true, polygonOffsetFactor: -1, polygonOffsetUnits: -2,
      });
      applyWorldDetail(plantMat, makeGrassTexture(), { tileM: 6, strength: 0.9, grassGrain: true });
      plantMat.name = 'bridge-under-planting';
      const mergedPlant = mergeGeometries(plantingGeos);
      if (mergedPlant && mergedPlant.attributes.position.count > 0) {
        const mesh = new THREE.Mesh(mergedPlant, plantMat);
        mesh.name = 'bridge-under-planting';
        mesh.receiveShadow = true;
        mesh.frustumCulled = false;
        roadGroup.add(mesh);
      }
    }
    addSurface(sidewalkGeos, SIDEWALK_COLOR, 0.92, 0.5,
      { texture: makePavingTexture(), tileM: 2.4, strength: 0.95 });
    addSurface(vergeGeos, VERGE_COLOR, 1.0, 1,
      { texture: makeGrassTexture(), tileM: 6, strength: 0.9, grassGrain: true });
    // R19 土草带 ribbon UV u 归一 [-1,1]（城市带半宽 0.55 /
    // OSM 带 0.45 混合合批，逐 geo 按自身 max|u| 缩放），
    // 供边缘 alpha 羽化 shader 按归一横向坐标溶入地面
    for (const g of soilGeos) {
      const uv = g.attributes && g.attributes.uv;
      if (!uv) continue;
      let maxU = 0;
      for (let i = 0; i < uv.count; i++) maxU = Math.max(maxU, Math.abs(uv.getX(i)));
      if (maxU > 1e-6) {
        for (let i = 0; i < uv.count; i++) uv.setX(i, uv.getX(i) / maxU);
      }
    }
    addSurface(soilGeos, SCENE.vergeSoil, 1.0, 1, // R8 土草带
      // R19 草缝同档收口：探针证 closeup 右前景平滑橄榄面
      // 是地面（非草板），R18 tone 0.60 压暗土草带反而拉开
      // 与地面均值差 (15,12,8)、草纹 strength 0.80 的 cm
      // speckle 对地面平滑噪声颗粒差 6 倍。现基色提回
      // tone 0.72/desat 0.34、草纹 strength 0.55 与地面新
      // 同档草纹细节（applyDualScaleGround）对齐，外缘
      // alpha 噪声羽化溶入地面，缝不可沿直线追踪
      { texture: makeGrassTexture(), tileM: 3.5, strength: 0.55, tone: 0.66, desat: 0.20, grassGrain: true, ribbonEdgeFeather: true, transparent: true });

    // 白色车道线（材质引用存 _whiteLineMat；emissive 由 setMarkingEmissive 控制，
    //   real 风默认 0 不发光，SR/BEV 风抬高配合 Bloom 出霓虹辉光）
    if (whiteLineGeos.length) {
      const mat = new THREE.MeshStandardMaterial({
        color: MARKING.white.color,
        roughness: 0.6,
        metalness: 0.05,
        emissive: MARKING.white.emissive,   // 冷白蓝自发光（色值不动 color，绕开测试锁定）
        emissiveIntensity: 0,               // real 风默认关闭，SR/BEV 风由 setter 打开
        side: THREE.DoubleSide,
        depthWrite: false,
        polygonOffset: true, polygonOffsetFactor: -2, polygonOffsetUnits: -4,
      });
      applyWorldDetail(mat, makeWearTexture(), { tileM: 3.5, strength: 0.62 }); // R7 白线磨损大尺度可辨
      _whiteLineMat = mat;
      addMergedByTile(whiteLineGeos, mat, 3);
    }

    // 黄色中心线
    if (yellowLineGeos.length) {
      const mat = new THREE.MeshStandardMaterial({
        color: MARKING.yellow.color,
        roughness: 0.78,
        metalness: 0.05,
        emissive: MARKING.yellow.emissive,   // 黄线自发光，辉光略弱于白线
        emissiveIntensity: 0,
        side: THREE.DoubleSide,
        depthWrite: false,
        polygonOffset: true, polygonOffsetFactor: -2, polygonOffsetUnits: -4,
      });
      // R3 双黄降饱和加灰：shader desat 向灰度收 38% + 灰磨损
      // （token 色值不动，观感去荧光黄）
      applyWorldDetail(mat, makeWearTexture(), { tileM: 4.5, strength: 0.55, desat: 0.52 }); // R8 双黄再降饱和（截图仍荧光黄）
      _yellowLineMat = mat;
      addMergedByTile(yellowLineGeos, mat, 3);
    }

    built = true;
  }

  function getRoadGroup() { return roadGroup; }
  function isBuilt() { return built; }
  function getStats() { return { ...stats }; }

  /** SR/BEV 科技风：设置标线自发光强度（配合 Bloom 辉光）。
   *  whiteI/yellowI 传 0 = real 写实风（不发光）；>0 = 霓虹科技风。 */
  function setMarkingEmissive(whiteI, yellowI) {
    if (_whiteLineMat) _whiteLineMat.emissiveIntensity = whiteI;
    if (_yellowLineMat) _yellowLineMat.emissiveIntensity = yellowI;
  }

  /** M5: 根据天气（雨/雪）动态调整路面粗糙度与高光反射 */
  function update(store) {
    if (!store || !store.env) return;
    const weather = store.env.weather;
    const [aR, aM, rR, rM] = (weather === 'rain' || weather === 'storm')
      ? [0.32, 0.08, 0.32, 0.08]
      : weather === 'snow' ? [0.65, 0.05, 0.65, 0.05] : [0.88, 0.02, 0.85, 0.02];
    for (const m of _asphaltMats) { m.roughness = aR; m.metalness = aM; }
    for (const m of _rampMats) { m.roughness = rR; m.metalness = rM; }
  }

  return { build, update, getRoadGroup, isBuilt, getStats, setMarkingEmissive };
}