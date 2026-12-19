/**
 * ProceduralMaterials.js — V-C2/V-C5/V-C6 共享程序化材质层（2026-12-19）
 *
 * 病根（盘点 D8）：楼体 Box UV 0..1 拉伸整张窗格图（窗随楼高变巨型条纹）、
 * 树是两团纯色球、地面/人行道/路缘/车库地坪大面积平色，与 SU7 车模断层。
 * 本模块提供零外部资产的程序化纹理 + 世界坐标采样 shader：
 *   - 立面按真实米制采样（层高 3m、开间 3m），楼多高窗都一样大；
 *   - 水平面（人行道/路缘/绿化/地坪/标线磨损）按世界 XZ 采样，接缝尺度恒定；
 *   - 地面双尺度混合打破平铺重复。
 * 纯函数（hash/树冠簇/变体选择/性能预算）与 DOM 解耦，可单测。
 * 纹理全部缓存共享；无 document（Node 单测）时返回 null，材质退回纯色不崩。
 */

/* ── 性能预算口径（送评证据与单测共用同一真相源）──
 * draw call 是静态场景的硬预算：实例化合批后与实体数量无关；
 * 三角面随实体数线性，靠簇数分级（大图树多时自动降簇）封顶。 */
export const CITY_PERF_BUDGET = Object.freeze({
  treeDrawCalls: 5,          // R16 记账修正：树干/枝干/树池 3 + 树冠近/远两批 2（R15 起非 5 层簇 mesh）
  canopyClustersNear: 9,     // 单树树冠簇（9 簇全进所属近/远批，簇数不增 draw）
  canopyClustersFar: 3,      // 单树树冠簇（大图，树数超阈值）
  canopyFarThreshold: 1200,  // 树数超过即降簇，三角面封顶
  canopyNearMax: 160,        // R16 近批数量上限：超限按距原点最近 160 棵留近批，其余降远批
  canopyTrisPerCluster: 80,  // 近批 detail 1 = 80 面/簇（近批 ≤40 棵 detail 2 = 320 面）；远批 detail 0 = 20 面
  facadeVariants: 3,         // 立面变体数（玻璃幕墙/混凝土框架/暖砖）
  buildingDrawCallsMax: 14,  // 3 变体×(楼体+屋顶批+裙楼)=9 + 远景楼体/屋顶 2 + 草板羽化 1 + 红灯 1 = 13，余量 1
  groundDrawCalls: 1,        // 地面恒 1 mesh
  streetlightDrawCalls: 6,   // 杆/底座/悬臂/灯头/透镜/辉光
  barrierTrisPerPost: 39,    // 桩12+双横梁24+反光片摊销3（每4桩一枚12面）
  // R17/R18 记账：沥青轮迹按 edge.lane_width 分桶材质（laneWearBucketSpec：
  // phase 吸附 {0,lw/2}、离群宽粗量化、每 kind ≤8 桶硬上限），
  // draw = 500m tile 数 × 实际桶数（主路/匝道各一份材质/桶，程序共享
  // 同一 shader 缓存键）；合成场景恒 1 桶，权威图实测桶为
  // {3.2, 2.75} 等少数离散值。总 Tri 口径：StatsView Tri 为全场景
  // 已提交三角（含地面分段/护栏实例/树冠近远批），单组件预算只锁
  // 本组件增量（树=簇数×detail 面数、护栏=39/桩），不与总 Tri 混算。
  // R19 删 laneWearBucketsTypical：旧值 2 只数 lane_width 离散值、
  // 不含 phase，陆家嘴含 phase 实测 3 桶，记账口径误导；桶数真相源
  // 为 RoadView stats.laneWearBucketCount + 三真图等值断言（3/4/2）。
  laneWearBucketsMaxPerKind: 8, // R18 硬上限：主路/匝道各 ≤8 桶，超限按 geos 数保留、余桶并入最近宽桶（合并桶轮迹周期按保留桶 uniform，漂移明示，RoadView capBuckets）
  laneWearAsphaltMeshesMax: 64, // R18 沥青 mesh 上限口径：桶数×500m tile 占用，三真图实测入测（见 evidence R18）
  // R19 world-sign 实例化预算：标志牌 mesh = 牌面批（kind×纹理）
  // + 背板批（≤5 kind）+ 肋 2 + 杆 1，与牌数无关；旧版逐牌
  // 4 mesh（陆家嘴 419 牌=1677 mesh、auth chase Draw 1130）。
  worldSignMeshesMax: 16, // 陆家嘴真图实测个位数批入测（vis_city_materials R19）
});

/** 确定性哈希 → [0,1)。同输入同输出，场景重建不闪烁。 */
export function hash01(a, b, salt = 0) {
  let h = (Math.imul(a | 0, 374761393) + Math.imul(b | 0, 668265263)
    + Math.imul(salt | 0, 1442695041)) | 0;
  h = Math.imul(h ^ (h >>> 13), 1274126177);
  return ((h ^ (h >>> 16)) >>> 0) / 4294967296;
}

/** 树数 → 单树树冠簇数（大图降簇封顶三角面）。 */
export function canopyClusterCount(treeCount) {
  return treeCount > CITY_PERF_BUDGET.canopyFarThreshold
    ? CITY_PERF_BUDGET.canopyClustersFar
    : CITY_PERF_BUDGET.canopyClustersNear;
}

/** R15 树冠近/远 LOD：旧口径按总树数一刀切（>160 棵全场
 * detail 0），straight/city 前景树只剩 20 面大刻面；全场抬
 * detail 1 又令 straight Tri +42%。现按距场景原点分批：
 * CANOPY_NEAR_RADIUS_M 内为近批（detail 见 canopyDetail：
 * 近批 ≤40 棵 detail 2、否则 detail 1），远批恒 detail 0。
 * 前景树拿到细几何、远树封顶三角面。局限：LOD 锚点是场景
 * 原点（showcase ego/机位所在），相机远离原点时近批不跟随，
 * 如实登记。 */
export const CANOPY_NEAR_RADIUS_M = 110;
export const CANOPY_NEAR_MAX = CITY_PERF_BUDGET.canopyNearMax;
export function canopyDetail(nearTreeCount) {
  // R16 保险：近批超上限（调用方未截断时）直接降 detail 0，
  // 三角面封顶优先于近景细度，杜绝密植场景近批爆面。
  if (nearTreeCount > CANOPY_NEAR_MAX) return 0;
  return nearTreeCount > 40 ? 1 : 2;
}
export function canopyIsNear(x, z, treeCount) {
  return treeCount <= 160 || Math.hypot(x, z) <= CANOPY_NEAR_RADIUS_M;
}

/**
 * 树冠簇布局（纯函数）：相对树干顶的偏移/半径/压扁/色相档。
 * 簇心错落成不规则冠形（非同心双球），variant 决定每棵树的姿态。
 * 返回 [{dx,dy,dz,r,sy,tint}]，dy 为相对树干顶高度（m）。
 */
export function canopyClusters(variant, count = CITY_PERF_BUDGET.canopyClustersNear) {
  const v = Math.min(1, Math.max(0, Number(variant) || 0));
  const seed = Math.round(v * 997);
  /* R11 冠底无平切：R10 底簇 dy 接近（0.62/0.72/0.92）+ sy 压扁
   * 0.72–0.76，簇底齐平读作水平切面。现底簇 dy 拉开三档
   * （0.38/0.78/1.05 下垂错落）、sy 回到 0.84–0.90 不压扁，
   * 且每簇带确定性 tilt（TreeView 实例旋转 x/z 倾斜），
   * 底面法线不再水平、冠底轮廓高低起伏。 */
  const all = [
    { dx: 0, dy: 1.55, dz: 0, r: 1.45, sy: 0.88 },
    // R16 破冠底直切：底簇三档高差再拉开（0.30/0.95/0.62）+
    // sy 错开（0.80/0.92/0.84），straight 机位冠底不再一条
    // 水平切线，底缘高低错落（几何 droop 锯齿见 TreeView）。
    // R18 底簇错层：底缘四档高差（0.05/0.55/1.05/1.35m 级）+
    // 小簇低垂成齿，冠底面内高低起伏而非同一水平弧面
    { dx: -1.12, dy: 0.42, dz: 0.42, r: 0.92, sy: 0.78 },
    { dx: 1.12, dy: 1.05, dz: -0.36, r: 0.94, sy: 0.92 },
    { dx: 0.28, dy: 2.42, dz: 0.60, r: 0.88, sy: 0.90 },
    { dx: -0.42, dy: 0.78, dz: -1.00, r: 0.82, sy: 0.84 },
    // R8 近景填簇：两枚小簇补冠形凹口，近景不再五团拼盘读作刻面球组
    { dx: -0.55, dy: 1.85, dz: -0.45, r: 0.72, sy: 0.86 },
    { dx: 0.72, dy: 0.72, dz: 0.78, r: 0.60, sy: 0.80 },
    // R15 外围小簇破轮廓：两枚小半径簇探出主冠包络（|dx|≈1.4），
    // 近景剪影不再是几团大球的规则并集弧，叶缘有小凸起层次
    { dx: -1.48, dy: 0.48, dz: -0.52, r: 0.52, sy: 0.80 },
    { dx: 1.40, dy: 1.95, dz: 0.60, r: 0.48, sy: 0.86 },
  ];
  return all.slice(0, Math.max(1, Math.min(all.length, count))).map((c, i) => {
    const isBottomJ = [1, 2, 4, 6, 7].includes(i);
    const jx = (hash01(seed, i, 11) - 0.5) * (isBottomJ ? 0.85 : 0.55);
    const jz = (hash01(seed, i, 23) - 0.5) * (isBottomJ ? 0.85 : 0.55);
    const jr = (0.80 + hash01(seed, i, 37) * 0.42) * (0.84 + v * 0.36); // R10 株间体量差：整排大小可辨
    const isBottom = [1, 2, 4, 6, 7].includes(i); // R18 idx6 降为低垂小齿簇
    return {
      dx: c.dx + jx,
      // R17 底簇 droop 方差：底簇 dy 抖动 0.58→0.92、sy 逐簇
      // 哈希错开（±0.14），冠底高低/压扁逐株互异，closeup
      // 锯齿可辨而非整排同一水平切线（几何 droop 见 TreeView，
      // 下半球提亮见 applyCanopyShade/treeTint）。
      dy: c.dy + (hash01(seed, i, 41) - 0.5) * (isBottom ? 1.05 : 0.42),
      dz: c.dz + jz,
      r: c.r * jr,
      sy: c.sy + (isBottom ? (hash01(seed, i, 59) - 0.5) * 0.28 : 0),
      droop: isBottom ? 0.35 + hash01(seed, i, 61) * 0.65 : hash01(seed, i, 61) * 0.25,
      // R11 簇倾斜：x/z 双轴确定性倾角（±0.38rad），底面不水平
      tiltX: (hash01(seed, i, 43) - 0.5) * 0.76,
      tiltZ: (hash01(seed, i, 47) - 0.5) * 0.76,
      tint: treeTint(v, i),
    };
  });
}

/** 树冠色相/明度乘子（RGB）：下层深、上层亮，株间黄绿↔深绿漂移。 */
export function treeTint(variant, clusterIdx) {
  const v = Math.min(1, Math.max(0, Number(variant) || 0));
  const warm = (v - 0.5) * 0.60; // R10 株间色相再拉开：整排黄绿↔深绿逐株可辨
  /* R10 簇间明暗：按簇位给明度档（顶簇最亮、底/背簇最暗、侧簇中档），
   * 同一棵树冠内有受光面/背光面层次，不再整团同明度读作实心球；
   * 株间色相靠 warm 拉开（黄绿株 R↑B↓、深绿株 R↓B↑）。
   * 通道钳 [0.62,1.28] 防极端株冲白/死黑。 */
  // R17 下半球提亮：底簇 shade 0.82/0.76→0.93/0.88，冠底不再
  // 死黑一团、叶簇层次在 closeup 可辨（仍低于顶簇保受光序）。
  const shade = [1.04, 0.93, 0.96, 1.13, 0.88, 0.97, 1.08, 0.99, 1.10][clusterIdx % 9];
  const clamp = (x) => Math.min(1.28, Math.max(0.62, x));
  return [
    clamp((0.86 + warm) * shade),
    clamp((0.99 - Math.abs(warm) * 0.22) * shade),
    clamp((0.88 - warm * 0.85) * shade),
  ];
}

/** 建筑 seed → 立面变体 0/1/2（同街区混排，避免整排同脸）。 */
export function facadeVariantForSeed(seed) {
  const s = Math.abs(Number(seed) || 0);
  return Math.floor(hash01(Math.round(s * 1000), 7, 3) * CITY_PERF_BUDGET.facadeVariants)
    % CITY_PERF_BUDGET.facadeVariants;
}

/** 窗格是否亮灯（确定性，白天约 3%）：立面纹理与单测共用。白天场景
 * 亮灯窗应近零（R8 约 1.2%），余下窗面走冷色反光，不再满楼暖黄。 */
export function facadeWindowLit(col, row, seed = 0) {
  return hash01(col * 3 + seed * 131, row * 5 + seed * 17, 53) < 0.006; // R10 白天亮灯再降半（约 0.6%）
}

/** 地面纹理重复数：tile 恒定米制，地面再大颗粒尺度不变。 */
export function groundRepeatForSize(size, tileM = 26) {
  return Math.max(1, Math.round((Number(size) || 0) / tileM));
}

/* ═══════════════ Canvas 纹理（缓存共享） ═══════════════ */

const _texCache = new Map();

function _canvas(size) {
  if (typeof document === 'undefined' || !document.createElement) return null;
  const c = document.createElement('canvas');
  c.width = size; c.height = size;
  const ctx = c.getContext && c.getContext('2d');
  if (!ctx || typeof ctx.fillRect !== 'function') return null;
  return { c, ctx };
}

function _canvasWH(w, h) {
  if (typeof document === 'undefined' || !document.createElement) return null;
  const c = document.createElement('canvas');
  c.width = w; c.height = h;
  const ctx = c.getContext && c.getContext('2d');
  if (!ctx || typeof ctx.fillRect !== 'function') return null;
  return { c, ctx };
}

function _finish(key, canvas, anisotropy = 8) {
  const tex = new THREE.CanvasTexture(canvas);
  tex.wrapS = THREE.RepeatWrapping;
  tex.wrapT = THREE.RepeatWrapping;
  tex.anisotropy = anisotropy;
  tex.colorSpace = THREE.SRGBColorSpace;
  _texCache.set(key, tex);
  return tex;
}

function _speckle(ctx, size, count, colors, seed, rMin = 1, rMax = 2.4) {
  for (let i = 0; i < count; i++) {
    const x = hash01(i, seed, 1) * size;
    const y = hash01(i, seed, 2) * size;
    const r = rMin + hash01(i, seed, 3) * (rMax - rMin);
    ctx.fillStyle = colors[Math.floor(hash01(i, seed, 4) * colors.length) % colors.length];
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  }
}

/**
 * 立面纹理：256px = 12m×12m（4 开间 × 4 层，层高/开间各 3m）。
 * variant 0 玻璃幕墙 / 1 混凝土框架 / 2 暖砖。世界坐标采样见 applyWorldFacade。
 */
export function makeFacadeTexture(variant = 0) {
  const key = 'facade' + variant;
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(256);
  if (!made) return null;
  const { c, ctx } = made;
  const palettes = [
    { wall: '#39424c', wall2: '#323b45', frame: '#1c232c', glass: '#7d8f9c', glass2: '#4d5f6d', lit: '#9c8f74', spandrel: '#2a323c' },
    { wall: '#a3a7a9', wall2: '#93989b', frame: '#666c70', glass: '#687d8c', glass2: '#42525f', lit: '#a2947a', spandrel: '#868c90' },
    { wall: '#8f7362', wall2: '#7f6555', frame: '#55423a', glass: '#667a83', glass2: '#40525b', lit: '#9e8f72', spandrel: '#756052' },
  ];
  const p = palettes[variant % palettes.length];
  ctx.fillStyle = p.wall;
  ctx.fillRect(0, 0, 256, 256);
  const bay = 32; // 12m tile / 8 = 1.5m 模块（开间/层高视觉加密一档）
  for (let row = 0; row < 8; row++) {
    for (let col = 0; col < 8; col++) {
      const x = col * bay, y = row * bay;
      // 墙面逐格微差 + 楼板线
      ctx.fillStyle = hash01(col, row, variant * 9 + 5) > 0.5 ? p.wall : p.wall2;
      ctx.fillRect(x, y, bay, bay);
      ctx.fillStyle = p.spandrel;
      ctx.fillRect(x, y + bay - 5, bay, 5);
      // 窗洞（幕墙大玻璃 / 框架小窗）
      const inset = variant === 0 ? 3 : 6;
      const wx = x + inset, wy = y + 4, ww = bay - inset * 2, wh = bay - 13;
      ctx.fillStyle = p.frame; // R9 窗框加粗一档，亮灯窗降明度后靠框读窗洞
      ctx.fillRect(wx - 3, wy - 3, ww + 6, wh + 6);
      const lit = facadeWindowLit(col, row, variant);
      const grad = ctx.createLinearGradient(wx, wy, wx + ww, wy + wh);
      if (lit) {
        grad.addColorStop(0, p.lit);
        grad.addColorStop(1, '#77694f'); // R10 亮灯窗再降明度/饱和（白天暖窗不抢立面）
      } else {
        grad.addColorStop(0, p.glass);
        grad.addColorStop(0.45, p.glass2);
        grad.addColorStop(1, p.glass);
      }
      ctx.fillStyle = grad;
      ctx.fillRect(wx, wy, ww, wh);
      // 玻璃斜向反光 + 竖框
      ctx.fillStyle = 'rgba(255,255,255,0.13)';
      ctx.beginPath();
      ctx.moveTo(wx + ww * 0.12, wy + wh);
      ctx.lineTo(wx + ww * 0.42, wy);
      ctx.lineTo(wx + ww * 0.62, wy);
      ctx.lineTo(wx + ww * 0.32, wy + wh);
      ctx.closePath();
      ctx.fill();
      if (variant === 0) {
        ctx.fillStyle = p.frame;
        ctx.fillRect(wx + ww / 2 - 1, wy, 2, wh);
      }
    }
  }
  // 竖向明框立柱
  ctx.fillStyle = 'rgba(0,0,0,0.35)';
  for (let x = 0; x <= 256; x += bay) ctx.fillRect(x - 1, 0, 2, 256);
  return _finish(key, c);
}

/* R11 裙楼大 tile 真源修复：旧 tile 12m 世界采样、每 tile 一扇
 * 入口门，沿街每 12m 重复一门（30m 内 2–3 门读作储物柜排）。
 * 现 tile 横向 36m（768px，12 开间×3m）竖向 12m（256px），
 * 仅 col=5 一扇入口、其余 11 开间连续橱窗（展台/挂画/灯带
 * 逐开间变体），世界采样下沿街门距恒 36m ≥30m，与楼体
 * 分段无关。常量导出供单测锁门距。 */
export const STOREFRONT_TILE_M = 36;
export const STOREFRONT_TILE_Y_M = 12;
export const STOREFRONT_BAYS = 12;
export const STOREFRONT_DOOR_BAY = 5;
/* R12 门距记账口径：门心在 tile 内 (5.5/12)*36=16.5m，世界
 * 采样下同一街面门心恒在 coord ≡ 16.5 (mod 36)，门距恒 36m。
 * 转角双门相位口径：相邻两街面分别按各自世界坐标 (x / z)
 * 独立取相位，拐角周长上两门距离 = 两面各自到拐角距离之和，
 * 不承诺 ≥30m（最坏相位可接近 0）；承诺的只有单街面 36m
 * 门距。storefrontDoorPhase 供单测锁此口径，不再口头声明。 */
export const STOREFRONT_DOOR_CENTER_M = (STOREFRONT_DOOR_BAY + 0.5) / STOREFRONT_BAYS * STOREFRONT_TILE_M;
/* R14 裙楼构图高度口径（世界米，单测锁）：旧构图 fascia 在纹理
 * 4.5–5.9m 段、吊灯在 4.6m，而裙楼高仅 3.2–5m（BuildingView
 * pH），世界采样 v=y/12 下 fascia/吊灯在多数裙楼上根本不入画，
 * 只剩内景灰渐变+竖框读作灰板拼缝墙。现构图压进裙楼真实高度：
 * 玻璃内景 0.18–2.55m、连续 fascia 店招带 2.55–3.10m（最低
 * 裙楼 3.2m 亦整带入画）、其上才是上部窗格。 */
export const STOREFRONT_GLASS_TOP_M = 2.45; // R16 玻璃顶下收，fascia 带加高容真字形
export const STOREFRONT_FASCIA_TOP_M = 3.18; // R16 带高 0.73m（旧 0.55m），仍 ≤ 最低裙楼 3.2m
export const STOREFRONT_PODIUM_MIN_M = 3.2;
export function storefrontDoorPhase(coord) {
  const m = ((coord - STOREFRONT_DOOR_CENTER_M) % STOREFRONT_TILE_M + STOREFRONT_TILE_M) % STOREFRONT_TILE_M;
  return Math.min(m, STOREFRONT_TILE_M - m); // 到最近门心的距离
}

/** 裙楼商业层：36m×12m 大 tile，12 开间仅 1 入口 + 11 连续橱窗。
 * R14 构图压进裙楼真实高度（见 STOREFRONT_*_M 口径）：玻璃化
 * 斜反光带 + 内景明暗货架/吊灯 + 连续 fascia 店招带三者同框，
 * 灰板拼缝弱化（竖框 alpha 0.55→0.26、上部窗框同降）。画布
 * 768×512 竖向分辨率翻倍，货架/吊灯在 closeup 距离可辨。 */
export function makeStorefrontTexture() {
  const key = 'storefront';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvasWH(768, 512);
  if (!made) return null;
  const { c, ctx } = made;
  const W = 768, H = 512;
  const yOf = (m) => H - (m / STOREFRONT_TILE_Y_M) * H; // 世界高→画布 y（flipY）
  const glassTop = yOf(STOREFRONT_GLASS_TOP_M);   // ≈403
  const fasciaTop = yOf(STOREFRONT_FASCIA_TOP_M); // ≈380
  const baseTop = yOf(0.18);                      // ≈504
  // 上部退台墙面（fascia 以上）：1.5m 模块窗，框线弱化不读作拼缝板
  ctx.fillStyle = '#59616a';
  ctx.fillRect(0, 0, W, fasciaTop);
  for (let row = 0; row < 6; row++) {
    for (let col = 0; col < 24; col++) {
      const wx = col * 32 + 6, wy = fasciaTop - (row + 1) * 64 + 8;
      if (wy + 48 < 0) continue;
      ctx.fillStyle = 'rgba(24,32,40,0.45)';
      ctx.fillRect(wx - 2, wy - 2, 24, 50);
      const grad = ctx.createLinearGradient(wx, wy, wx + 22, wy + 46);
      grad.addColorStop(0, facadeWindowLit(col, row, 9) ? '#9c8f74' : '#7d8f9d');
      grad.addColorStop(1, '#46545f');
      ctx.fillStyle = grad;
      ctx.fillRect(wx, wy, 20, 46);
    }
  }
  // 连续 fascia 店招带：整幅深青灰 + 连续亮线 + 真字形店名
  // R16 真字形笔画：旧版宽字形块+暗缝远看仍是条码/色块，
  // 现 fillText 真店名（笔画完整），亮度降档（alpha 0.88→
  // 0.72–0.74 暖灰白，不再荧光白块）靠深底对比读字；
  // 带高 0.55→0.73m、字高约 0.45m，closeup 距离可读招牌。
  // 画布横向 21px/m、竖向 43px/m 不等比，绘制时 x 向压
  // 0.52 补偿，字形在世界里不拉宽。
  const fascia = ctx.createLinearGradient(0, fasciaTop, 0, glassTop);
  fascia.addColorStop(0, '#263f47');
  fascia.addColorStop(0.5, '#1e343c');
  fascia.addColorStop(1, '#172a31');
  ctx.fillStyle = fascia;
  ctx.fillRect(0, fasciaTop, W, glassTop - fasciaTop);
  ctx.fillStyle = 'rgba(190,220,228,0.35)';
  ctx.fillRect(0, fasciaTop, W, 2);
  ctx.fillStyle = 'rgba(240,226,196,0.50)';
  ctx.fillRect(0, glassTop - 3, W, 2); // 店招带下沿暖光线，整幅连续（R16 降亮）
  const shopNames = [
    { text: '城市咖啡', style: 'rgba(228,234,230,0.74)' },
    { text: '便利商店', style: 'rgba(236,220,190,0.72)' },
    { text: '书店文创', style: 'rgba(214,228,236,0.72)' },
  ];
  const fasciaMidY = (fasciaTop + glassTop) / 2;
  for (let g = 0; g < shopNames.length; g++) {
    const gx = g * 256 + 36;
    const name = shopNames[g];
    if (typeof ctx.fillText === 'function' && typeof ctx.save === 'function') {
      ctx.save();
      ctx.translate(gx, fasciaMidY + 7);
      ctx.scale(0.52, 1);
      ctx.font = '700 19px "Noto Sans SC", "PingFang SC", sans-serif';
      ctx.textBaseline = 'alphabetic';
      // 逐字排布拉开字距（字距约 0.16m），店名占幅约 3m
      for (let k = 0; k < name.text.length; k++) {
        ctx.fillStyle = 'rgba(10,18,22,0.35)';
        ctx.fillText(name.text[k], k * 30 + 1, 1); // 笔画投影，降亮不糊字
        ctx.fillStyle = name.style;
        ctx.fillText(name.text[k], k * 30, 0);
      }
      ctx.restore();
    } else {
      // 无 fillText 的极简桩回退：宽字形块（生产 canvas 恒有 fillText）
      for (let k = 0; k < 4; k++) {
        ctx.fillStyle = name.style;
        ctx.fillRect(gx + k * 34, fasciaMidY - 5, 24, 10);
      }
    }
    // 组间分隔点（招牌分段，非逐开间复制）
    if (g < shopNames.length - 1) {
      ctx.fillStyle = 'rgba(210,226,232,0.40)';
      ctx.fillRect(g * 256 + 246, fasciaMidY - 2, 4, 4);
    }
  }
  // R15 玻璃基底蓝灰：旧暖棕内景（#7a6a55）透过玻璃读作米灰
  // 板墙；现内景基底改蓝灰纵深（顶棚深蓝灰→中段灰蓝→地坪
  // 深灰蓝），暖光只留吊灯/门头点位，整幅先读作玻璃幕墙
  const interior = ctx.createLinearGradient(0, glassTop, 0, baseTop);
  interior.addColorStop(0, '#2e3c47');
  interior.addColorStop(0.32, '#546874');
  interior.addColorStop(0.75, '#42525e');
  interior.addColorStop(1, '#2a353f');
  ctx.fillStyle = interior;
  ctx.fillRect(0, glassTop, W, baseTop - glassTop);
  // 逐开间内景明暗 + 货架剪影 + 吊灯（羽化边缘无竖柱）
  for (let col = 0; col < STOREFRONT_BAYS; col++) {
    const x = col * 64;
    const depth = hash01(col, 23, 91); // 0 深 .. 1 浅
    const g = ctx.createLinearGradient(x, 0, x + 64, 0);
    const tone = depth > 0.5 ? '196,214,226' : '18,26,34';
    const a = 0.05 + Math.abs(depth - 0.5) * 0.26; // R15 逐开间明暗差降对比（旧上限 0.40 读作拼板）
    g.addColorStop(0, `rgba(${tone},0)`);
    g.addColorStop(0.5, `rgba(${tone},${a.toFixed(3)})`);
    g.addColorStop(1, `rgba(${tone},0)`);
    ctx.fillStyle = g;
    ctx.fillRect(x, glassTop, 64, baseTop - glassTop);
    if (col === STOREFRONT_DOOR_BAY) continue; // 入口开间不摆货架
    // R15 内景剪影降对比缩小：货架层板收窄（52→38px）+ alpha
    // 0.72→0.36、陈列块高 10–24→6–14px 且 alpha 减半——剪影
    // 只作玻璃后纵深暗示，不再是贴在玻璃上的深色方块阵列
    for (let sh = 0; sh < 2; sh++) {
      const shelfY = glassTop + 56 + sh * 28 + Math.floor(hash01(col, 29 + sh, 93) * 8);
      ctx.fillStyle = 'rgba(22,30,38,0.36)';
      ctx.fillRect(x + 13, shelfY, 38, 3);
      ctx.fillStyle = 'rgba(205,220,230,0.28)';
      ctx.fillRect(x + 13, shelfY - 1, 38, 1);
      for (let k = 0; k < 4; k++) {
        const bw = 4 + hash01(col * 4 + k, sh, 139) * 4;
        const bh = 6 + hash01(col * 4 + k, sh, 149) * 8;
        ctx.fillStyle = k % 2 ? 'rgba(26,34,42,0.32)' : 'rgba(190,206,218,0.30)';
        ctx.fillRect(x + 15 + k * 9, shelfY - 1 - bh, bw, bh);
      }
    }
    // 吊灯：吊线 + 暖光灯头 + 光晕，逐开间错位错高
    const lampX = x + 16 + Math.floor(hash01(col, 31, 97) * 32);
    const lampY = glassTop + 16 + Math.floor(hash01(col, 37, 101) * 12);
    ctx.fillStyle = 'rgba(20,26,32,0.45)';
    ctx.fillRect(lampX, glassTop + 2, 1, lampY - glassTop - 2);
    ctx.fillStyle = 'rgba(255,232,190,0.15)';
    ctx.fillRect(lampX - 5, lampY - 2, 10, 8); // 光晕（R15 收小降对比）
    ctx.fillStyle = 'rgba(255,238,204,0.78)';
    ctx.fillRect(lampX - 3, lampY, 6, 3); // 灯头
  }
  // 顶棚灯带整幅连续 + 地坪反光带
  ctx.fillStyle = 'rgba(210,226,236,0.34)';
  ctx.fillRect(0, glassTop + 3, W, 3);
  const counter = ctx.createLinearGradient(0, baseTop - 22, 0, baseTop);
  counter.addColorStop(0, 'rgba(210,222,232,0.04)');
  counter.addColorStop(1, 'rgba(210,222,232,0.24)');
  ctx.fillStyle = counter;
  ctx.fillRect(0, baseTop - 22, W, 22);
  // 唯一入口：内收门斗 + 双扇玻璃门 + 雨棚 + 门头暖光
  {
    const x = STOREFRONT_DOOR_BAY * 64;
    ctx.fillStyle = 'rgba(240,226,196,0.42)';
    ctx.fillRect(x + 4, glassTop + 4, 56, 6); // 门头暖光带
    ctx.fillStyle = 'rgba(12,16,22,0.92)';
    ctx.fillRect(x + 10, glassTop + 18, 44, baseTop - glassTop - 18); // 门斗暗框
    ctx.fillStyle = '#2f4353'; // 门扇唯一色（单测数门扇=2）
    ctx.fillRect(x + 13, glassTop + 22, 18, baseTop - glassTop - 22);
    ctx.fillRect(x + 33, glassTop + 22, 18, baseTop - glassTop - 22);
    ctx.fillStyle = 'rgba(190,214,230,0.34)';
    ctx.fillRect(x + 15, glassTop + 26, 5, baseTop - glassTop - 34);
    ctx.fillRect(x + 35, glassTop + 26, 5, baseTop - glassTop - 34);
    ctx.fillStyle = 'rgba(225,236,244,0.9)';
    ctx.fillRect(x + 28, glassTop + 58, 2, 16); // 把手
    ctx.fillRect(x + 34, glassTop + 58, 2, 16);
    ctx.fillStyle = 'rgba(230,238,244,0.6)';
    ctx.fillRect(x + 2, glassTop + 14, 60, 3); // 雨棚线
  }
  // 整幅玻璃冷罩 + 三道宽幅斜反光带（软边渐变，跨开间/门扇连续）
  const glass = ctx.createLinearGradient(0, glassTop, W, baseTop);
  glass.addColorStop(0, 'rgba(140,164,180,0.26)');
  glass.addColorStop(0.5, 'rgba(84,106,122,0.12)');
  glass.addColorStop(1, 'rgba(112,134,148,0.20)');
  ctx.fillStyle = glass;
  ctx.fillRect(0, glassTop, W, baseTop - glassTop);
  // R15 反光跨开间连续：旧三道窄带（宽 ~90px）被竖框切碎读作
  // 逐开间高光；现带宽拉到 ~230px（跨 3–4 开间）+ 峰值降至
  // 0.26 软边更宽，整幅另加天光竖向渐变（上亮下收），反光
  // 是整面玻璃的属性而非每格一块
  const sky = ctx.createLinearGradient(0, glassTop, 0, baseTop);
  sky.addColorStop(0, 'rgba(198,220,234,0.30)');
  sky.addColorStop(0.45, 'rgba(198,220,234,0.08)');
  sky.addColorStop(1, 'rgba(198,220,234,0)');
  ctx.fillStyle = sky;
  ctx.fillRect(0, glassTop, W, baseTop - glassTop);
  for (const bx of [-70, 250, 540]) {
    const band = ctx.createLinearGradient(bx, baseTop, bx + 230, glassTop);
    band.addColorStop(0, 'rgba(224,238,246,0)');
    band.addColorStop(0.35, 'rgba(224,238,246,0.26)');
    band.addColorStop(0.62, 'rgba(224,238,246,0.15)');
    band.addColorStop(1, 'rgba(224,238,246,0)');
    ctx.fillStyle = band;
    ctx.beginPath();
    ctx.moveTo(bx, baseTop);
    ctx.lineTo(bx + 90, glassTop);
    ctx.lineTo(bx + 320, glassTop);
    ctx.lineTo(bx + 230, baseTop);
    ctx.closePath();
    ctx.fill();
  }
  // 细竖框 1.5m 间距（alpha 0.26 弱化拼缝，非灰板分格）
  ctx.fillStyle = 'rgba(30,40,50,0.26)';
  for (let x = 0; x <= W; x += 32) ctx.fillRect(x - 1, glassTop, 2, baseTop - glassTop);
  ctx.fillRect(0, glassTop, W, 2);
  ctx.fillStyle = '#222a33';
  ctx.fillRect(0, baseTop, W, H - baseTop);
  return _finish(key, c);
}

/** 屋面：防水卷材拼缝 + 设备基座色块（tile 12m）。 */
export function makeRoofTexture() {
  const key = 'roof';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(256);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#5d6266';
  ctx.fillRect(0, 0, 256, 256);
  // 大面积卷材色差用有机斑块，不再 4x4 棋盘格
  for (let i = 0; i < 26; i++) {
    const x = hash01(i, 61, 1) * 256, y = hash01(i, 61, 2) * 256;
    const r = 26 + hash01(i, 61, 3) * 58;
    ctx.fillStyle = i % 2 ? 'rgba(255,255,255,0.05)' : 'rgba(0,0,0,0.07)';
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  }
  ctx.fillStyle = 'rgba(20,24,28,0.20)';
  for (let k = 0; k <= 256; k += 128) {
    ctx.fillRect(k - 1, 0, 2, 256);
    ctx.fillRect(0, k - 1, 256, 2);
  }
  _speckle(ctx, 256, 1400, ['rgba(255,255,255,0.06)', 'rgba(0,0,0,0.10)'], 67);
  return _finish(key, c);
}

/** 人行道铺装：tile 2.4m，错缝砖 0.6×0.3m（8 行、隔行错半砖）+
 * 细浅接缝 + 逐砖微差（R10：旧 0.6m 方砖对缝大模数+深缝，
 * 近景读作棋盘格；模数缩小+错缝+缝压浅后读作真实铺装）。 */
export function makePavingTexture() {
  const key = 'paving';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(256);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#aeb4b8'; // 接缝底（浅灰，缝不再深压）
  ctx.fillRect(0, 0, 256, 256);
  const tones = ['#d8dcdf', '#d2d6da', '#ccd1d5', '#d5d9dc'];
  for (let row = 0; row < 8; row++) {
    const off = (row % 2) * 32; // 错缝：隔行错半砖
    for (let col = -1; col < 5; col++) {
      const t = hash01(col + 4, row, 13);
      ctx.fillStyle = tones[Math.floor(t * tones.length) % tones.length];
      // 砖面内收 1px 露细缝（缝宽约 2px≈2cm）
      ctx.fillRect(col * 64 + off + 1, row * 32 + 1, 62, 30);
    }
  }
  _speckle(ctx, 256, 1100, ['rgba(255,255,255,0.06)', 'rgba(0,0,0,0.06)'], 17, 0.6, 1.6);
  return _finish(key, c);
}

/** 路缘石：混凝土颗粒 + 分段缝（tile 2m）。 */
export function makeCurbTexture() {
  const key = 'curb';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(128);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#eceade';
  ctx.fillRect(0, 0, 128, 128);
  _speckle(ctx, 128, 700, ['rgba(255,255,255,0.10)', 'rgba(60,58,50,0.12)'], 19, 0.6, 1.8);
  ctx.fillStyle = 'rgba(70,68,60,0.65)';
  ctx.fillRect(0, 0, 3, 128);
  ctx.fillRect(64, 0, 3, 128);
  return _finish(key, c);
}

/** 草地/绿化带：多尺度绿斑 + 草叶点（tile 6m）。
 * R14 羽化：旧硬边圆斑（alpha 0.5 实心圆）色块边界读作硬直角
 * 拼贴；现大斑改径向渐变软边 + wrap 镜像，色块过渡羽化。 */
export function makeGrassTexture() {
  const key = 'grass';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(256);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#a9b898';
  ctx.fillRect(0, 0, 256, 256);
  const softPatch = (x, y, r, rgb, a) => {
    if (typeof ctx.createRadialGradient === 'function') {
      const g = ctx.createRadialGradient(x, y, 0, x, y, r);
      g.addColorStop(0, `rgba(${rgb},${a})`);
      g.addColorStop(0.6, `rgba(${rgb},${a * 0.5})`);
      g.addColorStop(1, `rgba(${rgb},0)`);
      ctx.fillStyle = g;
    } else {
      ctx.fillStyle = `rgba(${rgb},${a * 0.4})`;
    }
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  };
  for (let i = 0; i < 40; i++) {
    const x = hash01(i, 29, 1) * 256, y = hash01(i, 29, 2) * 256;
    const r = 26 + hash01(i, 29, 3) * 52;
    const rgb = ['140,166,120', '106,134,96', '172,188,142'][i % 3];
    for (const ox of [-256, 0, 256]) for (const oy of [-256, 0, 256]) {
      if (x + ox + r < 0 || x + ox - r > 256 || y + oy + r < 0 || y + oy - r > 256) continue;
      softPatch(x + ox, y + oy, r, rgb, 0.42);
    }
  }
  // R16 前景草面细颗粒：旧 speckle 稀疏，前景草面读作平板；
  // 加密两档细草叶点（亮/暗），近景有草茬颗粒、远景被 mip 收掉
  _speckle(ctx, 256, 5200, ['rgba(200,214,178,0.55)', 'rgba(102,132,92,0.55)', 'rgba(214,220,186,0.46)'], 31, 0.5, 1.4);
  _speckle(ctx, 256, 2600, ['rgba(84,112,76,0.5)', 'rgba(226,234,196,0.42)'], 33, 0.4, 0.9);
  return _finish(key, c);
}

/** 混凝土（桥墩/挡墙/ETC 岛）：模板拼缝 + 拉杆孔 + 水渍（tile 4m）。 */
export function makeConcreteTexture() {
  const key = 'concrete';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(256);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#e3e3de';
  ctx.fillRect(0, 0, 256, 256);
  for (let i = 0; i < 2; i++) {
    for (let j = 0; j < 2; j++) {
      ctx.fillStyle = hash01(i, j, 43) > 0.5 ? '#eaeae5' : '#d8d8d2';
      ctx.fillRect(i * 128, j * 128, 128, 128);
    }
  }
  ctx.fillStyle = 'rgba(60,60,58,0.5)';
  ctx.fillRect(126, 0, 3, 256);
  ctx.fillRect(0, 126, 256, 3);
  ctx.fillStyle = 'rgba(70,70,66,0.55)';
  for (const [x, y] of [[64, 64], [192, 64], [64, 192], [192, 192]]) {
    ctx.beginPath();
    ctx.arc(x, y, 4, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  }
  for (let i = 0; i < 12; i++) {
    const x = hash01(i, 47, 1) * 256;
    ctx.fillStyle = 'rgba(80,82,78,0.16)';
    ctx.fillRect(x, hash01(i, 47, 2) * 120, 5 + hash01(i, 47, 3) * 9, 90);
  }
  _speckle(ctx, 256, 1100, ['rgba(255,255,255,0.07)', 'rgba(0,0,0,0.07)'], 53, 0.6, 1.7);
  return _finish(key, c);
}

/** 树皮：竖向纵裂纹（tile 环绕树干）。 */
export function makeBarkTexture() {
  const key = 'bark';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(128);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#9a7a5c';
  ctx.fillRect(0, 0, 128, 128);
  for (let i = 0; i < 26; i++) {
    const x = hash01(i, 59, 1) * 128;
    ctx.fillStyle = i % 2 ? 'rgba(38,26,18,0.75)' : 'rgba(122,92,66,0.6)';
    ctx.fillRect(x, 0, 2 + hash01(i, 59, 2) * 4, 128);
  }
  _speckle(ctx, 128, 420, ['rgba(150,118,84,0.4)', 'rgba(30,20,14,0.4)'], 61, 0.6, 1.6);
  return _finish(key, c);
}

/** 叶簇：叶团斑块 + 明暗对比，配平滑法线簇几何读作 foliage。
 * R15 叶纹细化：R14 256px 大斑（r4–13）在近景读作迷彩团块；
 * 现 512px、斑半径收小（r5–14/512 ≈ 旧 r2.5–7）数量加密、
 * 对比降一档，另 repeat 2×2 把叶团尺度再压细，近景冠面是
 * 细叶簇颗粒而非大色斑。 */
export function makeFoliageTexture() {
  const key = 'foliage';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(512);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#7e9074';
  ctx.fillRect(0, 0, 512, 512);
  const blob = (x, y, r, style) => {
    ctx.fillStyle = style;
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  };
  // R16 叶纹再细化：斑半径 5–14→3.5–9.5、数量 1100→1800、
  // alpha 降一档，straight 近景冠面是细叶簇而非迷彩大斑
  for (let i = 0; i < 1800; i++) {
    const x = hash01(i, 83, 1) * 512, y = hash01(i, 83, 2) * 512;
    const r = 3.5 + hash01(i, 83, 3) * 6;
    const style = ['rgba(146,168,134,0.50)', 'rgba(96,122,94,0.54)',
      'rgba(176,194,158,0.44)', 'rgba(72,98,76,0.56)'][i % 4];
    for (const ox of [-512, 0, 512]) for (const oy of [-512, 0, 512]) {
      if (x + ox + r < 0 || x + ox - r > 512 || y + oy + r < 0 || y + oy - r > 512) continue;
      blob(x + ox, y + oy, r, style);
    }
  }
  _speckle(ctx, 512, 4200,
    ['rgba(226,238,208,0.38)', 'rgba(58,84,62,0.38)', 'rgba(196,216,180,0.34)'],
    87, 0.6, 1.5);
  const tex = _finish(key, c);
  tex.repeat.set(3, 3); // R16 叶团尺度再压细（repeat 走 UV 变换）
  return tex;
}

/** 车库环氧地坪：细噪 + 伸缩缝网格（tile 6m，缝距 3m）。 */
export function makeEpoxyTexture() {
  const key = 'epoxy';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(256);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#c3ccd4';
  ctx.fillRect(0, 0, 256, 256);
  for (let i = 0; i < 30; i++) {
    const x = hash01(i, 89, 1) * 256, y = hash01(i, 89, 2) * 256;
    ctx.fillStyle = i % 2 ? 'rgba(255,255,255,0.035)' : 'rgba(0,0,0,0.035)'; // R9 暗斑减半，车库地坪不再读作油渍斑
    ctx.beginPath();
    ctx.arc(x, y, 14 + hash01(i, 89, 3) * 36, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  }
  _speckle(ctx, 256, 700, ['rgba(255,255,255,0.05)', 'rgba(0,0,0,0.06)'], 97, 0.5, 1.2); // R7 环氧细噪收敛
  // R7 伸缩缝软化：旧 α0.8/3px 硬格读作瓷砖缝，环氧应是同色微缝
  ctx.fillStyle = 'rgba(16,20,25,0.42)';
  ctx.fillRect(0, 0, 2, 256);
  ctx.fillRect(128, 0, 2, 256);
  ctx.fillRect(0, 0, 256, 2);
  ctx.fillRect(0, 128, 256, 2);
  return _finish(key, c);
}

/** 磨损调制图（灰度近白调制）：标线/沥青叠加，破除纯平色。
 * R3：硬边圆斑改大半径径向渐变软斑去补丁格；R4：软斑对比度抬升
 * （基底 242、暗斑 v95..155 alpha 0.52、亮斑 255 alpha 0.30，
 * 调制范围约 0.62..1.0）——R3 基底 230+暗斑 alpha 0.34 调制仅
 * 0.88..1.0，追尾机位沥青仍读作平色。仍全软边，无硬轮廓。 */
/* 磨损纹理两档：默认档给标线/广场（磨损可见但不吃掉标线可辨度），
 * strong 档给沥青主路/路口补丁——R5 追尾距离软斑对比再抬一档，
 * 暗斑更深、亮斑更亮；标线不跟着加重（双黄/白线磨损过度会读作
 * 褪色残线）。两档独立缓存键，互不污染。 */
export function makeWearTexture(strong = false) {
  const key = strong ? 'wear-strong' : 'wear';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(256);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#f2f2f2';
  ctx.fillRect(0, 0, 256, 256);
  const softBlob = (x, y, r, v, a) => {
    if (typeof ctx.createRadialGradient === 'function') {
      const g = ctx.createRadialGradient(x, y, 0, x, y, r);
      g.addColorStop(0, `rgba(${v},${v},${v},${a})`);
      g.addColorStop(0.55, `rgba(${v},${v},${v},${a * 0.55})`);
      g.addColorStop(1, `rgba(${v},${v},${v},0)`);
      ctx.fillStyle = g;
    } else {
      ctx.fillStyle = `rgba(${v},${v},${v},${a * 0.4})`;
    }
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  };
  // 低频大斑（半径 55..140px，跨 tile 边界靠 wrap 镜像补画保持无缝）：
  // 暗斑（修补/油渍/轮迹带）与亮斑（骨料泛白）交替，追尾距离可辨
  // R7 大尺度软斑：低频斑半径再放大（tile 10m 时单斑 5..12m），
  // 中频小斑与 speckle 麻点是近景"砂纸感"真源，整体退场（见下）。
  // R16 strong 随机斑极低对比大尺度：沥青磨损改由车道对齐
  // 轮迹承担（applyLaneWear），随机云团只留大尺度微明暗——
  // 斑数 22→14、半径放大、暗 alpha 0.20→0.08/亮 0.12→0.05，
  // top 俯视不再有 wisps 云团、亮度 stdev 随之下降。
  const lowCount = strong ? 14 : 22;
  for (let i = 0; i < lowCount; i++) {
    const x = hash01(i, 101, 1) * 256, y = hash01(i, 101, 2) * 256;
    const r = strong ? 95 + hash01(i, 101, 3) * 85 : 72 + hash01(i, 101, 3) * 82;
    const dark = i % 3 !== 2;
    const v = dark
      ? (strong ? 124 : 110) + Math.floor(hash01(i, 101, 4) * (strong ? 36 : 55))
      : 255;
    const a = dark ? (strong ? 0.08 : 0.42) : (strong ? 0.05 : 0.24);
    for (const ox of [-256, 0, 256]) for (const oy of [-256, 0, 256]) {
      if (x + ox + r < 0 || x + ox - r > 256 || y + oy + r < 0 || y + oy - r > 256) continue;
      softBlob(x + ox, y + oy, r, v, a);
    }
  }
  /* R15 中频斑降对比 + 半径拉大 + 路向拉伸破点阵：R14 中频
   * 26 枚圆斑 r26–60、α0.50、v90–130，单斑调制下限约 0.65，
   * 俯视读作豹纹点阵（top 图）。现 16 枚椭圆斑：长轴
   * rx 58–98px（tile 8m 时长 3.6–6.1m）、短轴 ry 24–40px，
   * 长轴近纹理 u 向（世界 x 向，E-W 路即路向轮迹拉伸）并
   * 逐斑角度抖动 ±0.45rad 破规则点阵；α0.30、v120–150，
   * 单斑调制下限 (242·0.7+120·0.3)/242 ≈ 0.85。对比靠大
   * 面积软斑在追尾前景仍可辨（straight 软斑保留），俯视
   * 不再是等距圆点阵。wrap 镜像补画保持无缝（R12 口径）。 */
  const softEllipse = (x, y, rx, ry, ang, v, a) => {
    if (typeof ctx.save !== 'function' || typeof ctx.createRadialGradient !== 'function') {
      softBlob(x, y, rx, v, a * 0.4);
      return;
    }
    ctx.save();
    ctx.translate(x, y);
    ctx.rotate(ang);
    ctx.scale(rx, ry);
    const g = ctx.createRadialGradient(0, 0, 0, 0, 0, 1);
    g.addColorStop(0, `rgba(${v},${v},${v},${a})`);
    g.addColorStop(0.55, `rgba(${v},${v},${v},${a * 0.55})`);
    g.addColorStop(1, `rgba(${v},${v},${v},0)`);
    ctx.fillStyle = g;
    ctx.beginPath();
    ctx.arc(0, 0, 1, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
    ctx.restore();
  };
  // R16 strong 档删除中频拉伸椭圆斑：随机椭圆跨车道斜切是
  // top wisps 真源；轮迹暗化改车道对齐（applyLaneWear）。
  // 默认档（标线磨损）保留椭圆斑，标线尺度下不读作云团。
  for (let i = 0; i < (strong ? 0 : 16); i++) {
    const x = hash01(i, 107, 1) * 256, y = hash01(i, 107, 2) * 256;
    const rx = 58 + hash01(i, 107, 3) * 40;
    const ry = 24 + hash01(i, 107, 5) * 16;
    const ang = (hash01(i, 107, 6) - 0.5) * 0.9;
    const v = (strong ? 120 : 140) + Math.floor(hash01(i, 107, 4) * (strong ? 30 : 40));
    for (const ox of [-256, 0, 256]) for (const oy of [-256, 0, 256]) {
      if (x + ox + rx < 0 || x + ox - rx > 256 || y + oy + rx < 0 || y + oy - rx > 256) continue;
      softEllipse(x + ox, y + oy, rx, ry, ang, v, strong ? 0.30 : 0.16);
    }
  }
  return _finish(key, c);
}


/** 种植土：暖棕土粒 + 木屑斑（树池顶面，R8 替树皮纹理黑盘）。 */
export function makeSoilTexture() {
  const key = 'soil';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(128);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#9a8a74'; // R9 树池土降饱和灰棕
  ctx.fillRect(0, 0, 128, 128);
  for (let i = 0; i < 22; i++) {
    const x = hash01(i, 71, 1) * 128, y = hash01(i, 71, 2) * 128;
    const r = 8 + hash01(i, 71, 3) * 20;
    ctx.fillStyle = i % 2 ? 'rgba(116,102,86,0.32)' : 'rgba(176,164,146,0.32)';
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  }
  _speckle(ctx, 128, 900,
    ['rgba(96,84,70,0.5)', 'rgba(196,184,164,0.5)', 'rgba(138,124,106,0.55)'],
    73, 0.6, 1.9);
  return _finish(key, c);
}

/** 柔边圆盘 alpha 纹理（树池 AO 接地）：中心实、边缘渐隐，无硬圆边。 */
export function makeSoftDiscTexture() {
  const key = 'softdisc';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(128);
  if (!made) return null;
  const { c, ctx } = made;
  if (typeof ctx.createRadialGradient === 'function') {
    const g = ctx.createRadialGradient(64, 64, 4, 64, 64, 64);
    g.addColorStop(0, 'rgba(255,255,255,0.9)');
    g.addColorStop(0.62, 'rgba(255,255,255,0.45)');
    g.addColorStop(1, 'rgba(255,255,255,0)');
    ctx.fillStyle = g;
  } else {
    ctx.fillStyle = 'rgba(255,255,255,0.5)';
  }
  ctx.fillRect(0, 0, 128, 128);
  return _finish(key, c);
}

/* ═══════════════ 世界坐标 shader 注入 ═══════════════ */

const WORLD_VARYING_VERT = `
varying vec3 vCityWorldPos;
varying vec3 vCityWorldNormal;
`;

/* R16 平滑值噪声（双线性 smoothstep 插值）：floor 哈希阶跃
 * 在前景读作矩形石板，必须平滑过渡才是草茬/骨料颗粒。 */
const CITY_NOISE_GLSL = `
float cityHash21(vec2 p) {
  return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453);
}
float cityValueNoise(vec2 p) {
  vec2 i = floor(p);
  vec2 f = fract(p);
  vec2 u = f * f * (3.0 - 2.0 * f);
  return mix(mix(cityHash21(i), cityHash21(i + vec2(1.0, 0.0)), u.x),
             mix(cityHash21(i + vec2(0.0, 1.0)), cityHash21(i + vec2(1.0, 1.0)), u.x), u.y);
}
`;

/** R18 世界草颗粒共享片段（地面/草板/土草带同档同公式）：
 * 9m/23m 中尺度明暗不随距离淡出 + 0.55m 草茬/2.3m 草团/
 * 0.18m 细颗粒近景（35-75m 淡出）+ 黄绿漂移。世界坐标采样，
 * 三面在同一世界位置调制量逐位相同，颗粒跨缝连续不断档——
 * R17 草板只有 7.5m 中尺度、土草带只有草纹，closeup 缝两侧
 * 颗粒档位不同读作拼贴。调用方须已注入 CITY_NOISE_GLSL。 */
export const CITY_GRASS_GRAIN_GLSL = `
       float cityMidFar = cityValueNoise(vCityWorldPos.xz / 9.0 + 7.0) * 0.6
         + cityValueNoise(vCityWorldPos.xz / 23.0 + 19.0) * 0.4;
       diffuseColor.rgb *= 0.93 + 0.14 * cityMidFar;
       diffuseColor.rgb = mix(diffuseColor.rgb,
         diffuseColor.rgb * vec3(1.04, 1.01, 0.92), cityMidFar * 0.30);
       float cityHashA = cityValueNoise(vCityWorldPos.xz / 0.55);
       float cityHashB = cityValueNoise(vCityWorldPos.xz / 2.3 + 17.0);
       float cityNearFade = 1.0 - smoothstep(35.0, 75.0, length(vViewPosition));
       float cityHashC = cityValueNoise(vCityWorldPos.xz / 0.18 + 31.0);
       float cityGrain = (cityHashA - 0.5) * 0.34 + (cityHashB - 0.5) * 0.30
         + (cityHashC - 0.5) * 0.18;
       diffuseColor.rgb *= 1.0 + cityGrain * cityNearFade;
       diffuseColor.rgb = mix(diffuseColor.rgb,
         diffuseColor.rgb * vec3(1.05, 1.02, 0.90), cityHashB * 0.35 * cityNearFade);`;

function _replaceOrThrow(src, needle, replacement, what) {
  if (!src.includes(needle)) {
    throw new Error(`ProceduralMaterials shader 注入未命中 ${what}（three 版本变更？）`);
  }
  return src.replace(needle, replacement);
}

function _injectWorldVaryings(shader) {
  shader.vertexShader = WORLD_VARYING_VERT + _replaceOrThrow(shader.vertexShader,
    '#include <begin_vertex>',
    `#include <begin_vertex>
     vec4 cityWp = vec4(transformed, 1.0);
     vec3 cityN = normal; // 属性直读，Basic/Standard 材质通用
     #ifdef USE_INSTANCING
       cityWp = instanceMatrix * cityWp;
       cityN = mat3(instanceMatrix) * cityN;
     #endif
     cityWp = modelMatrix * cityWp;
     vCityWorldPos = cityWp.xyz;
     vCityWorldNormal = normalize(mat3(modelMatrix) * cityN);`,
    'begin_vertex');
}

/**
 * 立面世界米制采样：窗格大小与楼体尺寸解耦；顶面自动切屋面纹理。
 * 材质须带 map=立面纹理；roofTexture 可空（顶面退回纯色调制）。
 */
export function applyWorldFacade(material, { tileM = 12, tileMY = null, roofTexture = null } = {}) {
  if (!material) return material;
  material.onBeforeCompile = (shader) => {
    _injectWorldVaryings(shader);
    shader.uniforms.cityTileM = { value: tileM };
    shader.uniforms.cityTileMY = { value: tileMY || tileM };
    shader.uniforms.cityRoofMap = { value: roofTexture };
    shader.uniforms.cityHasRoof = { value: roofTexture ? 1 : 0 };
    shader.fragmentShader = _replaceOrThrow(WORLD_VARYING_VERT
      + 'uniform float cityTileM;\nuniform float cityTileMY;\nuniform sampler2D cityRoofMap;\nuniform int cityHasRoof;\n'
      + shader.fragmentShader,
      '#include <map_fragment>',
      `#ifdef USE_MAP
         vec3 cityAn = abs(normalize(vCityWorldNormal));
         vec2 cityUv;
         if (cityAn.y > 0.55) {
           cityUv = vCityWorldPos.xz / cityTileM;
           vec4 cityRoof = cityHasRoof == 1
             ? texture2D(cityRoofMap, cityUv) : vec4(0.42, 0.45, 0.48, 1.0);
           diffuseColor.rgb *= cityRoof.rgb * 1.55;
         } else {
           // R11 横/竖 tile 解耦：裙楼大 tile 横向 36m（门不随
           // 12m 平铺重复）、竖向仍 12m（店面高度尺度不变）
           cityUv = (cityAn.x > cityAn.z
             ? vec2(vCityWorldPos.z / cityTileM, vCityWorldPos.y / cityTileMY)
             : vec2(vCityWorldPos.x / cityTileM, vCityWorldPos.y / cityTileMY));
           diffuseColor.rgb *= texture2D(map, cityUv).rgb;
         }
       #endif`,
      'map_fragment');
  };
  // tileM/roof 走 uniform，程序可共享同一缓存键
  material.customProgramCacheKey = () => 'city-facade';
  return material;
}

/**
 * 水平面世界细节叠加：按世界 XZ 采样细节纹理乘进 diffuse。
 * strength 0..1 控制强度；tileM 为纹理代表的真实米数。
 */
export function applyWorldDetail(material, texture, { tileM = 4, strength = 1, desat = 0, tone = 1, grassGrain = false, ribbonEdgeFeather = false } = {}) {
  if (!material || !texture) return material;
  material.onBeforeCompile = (shader) => {
    _injectWorldVaryings(shader);
    if (ribbonEdgeFeather) {
      // R19 土草带外缘 alpha 羽化：ribbon UV u 已由调用方归一
      // 到 [-1,1]（-1/+1 为带两侧缘），边缘距离 + 世界噪声
      // 破碎溶入地面，几何直边不再可沿直线追踪（closeup 草缝）
      shader.vertexShader = _replaceOrThrow(
        'varying float vCityRibbonU;\n' + shader.vertexShader,
        '#include <begin_vertex>',
        '#include <begin_vertex>\n     vCityRibbonU = uv.x;',
        'begin_vertex ribbon u');
    }
    shader.uniforms.cityDetailMap = { value: texture };
    shader.uniforms.cityDetailTile = { value: tileM };
    shader.uniforms.cityDetailStrength = { value: strength };
    shader.uniforms.cityDetailDesat = { value: desat };
    shader.uniforms.cityDetailTone = { value: tone };
    shader.fragmentShader = _replaceOrThrow(WORLD_VARYING_VERT
      + ((grassGrain || ribbonEdgeFeather) ? CITY_NOISE_GLSL : '')
      + (ribbonEdgeFeather ? 'varying float vCityRibbonU;\n' : '')
      + 'uniform sampler2D cityDetailMap;\nuniform float cityDetailTile;\nuniform float cityDetailStrength;\nuniform float cityDetailDesat;\nuniform float cityDetailTone;\n'
      + shader.fragmentShader,
      '#include <map_fragment>',
      `#include <map_fragment>
       vec3 cityDetail = texture2D(cityDetailMap, vCityWorldPos.xz / cityDetailTile).rgb;
       diffuseColor.rgb *= mix(vec3(1.0), cityDetail, cityDetailStrength);
       // desat>0 时向灰度收（双黄降饱和加灰，token 色值不动）
       float cityLuma = dot(diffuseColor.rgb, vec3(0.299, 0.587, 0.114));
       diffuseColor.rgb = mix(diffuseColor.rgb, vec3(cityLuma), cityDetailDesat);
       diffuseColor.rgb *= cityDetailTone; // R11 明度乘子（token 色值不动）
       ${ribbonEdgeFeather ? `float cityRibbonBreak = cityValueNoise(vCityWorldPos.xz / 0.35 + 47.0) * 0.65
         + cityValueNoise(vCityWorldPos.xz / 0.9 + 13.0) * 0.35;
       diffuseColor.a *= 1.0 - smoothstep(0.42, 1.0,
         abs(vCityRibbonU) + (cityRibbonBreak - 0.5) * 0.55);` : ''}
       ${grassGrain ? CITY_GRASS_GRAIN_GLSL : ''}`,
      'map_fragment');
  };
  // tileM/strength 走 uniform，程序可共享同一缓存键
  material.customProgramCacheKey = () => (ribbonEdgeFeather
    ? 'city-detail-grass-feather' : (grassGrain ? 'city-detail-grass' : 'city-detail'));
  return material;
}

/** R15 草地平板边缘 alpha 羽化 + 世界草纹：楼基绿化板旧为
 * roofs 合批盒体（屋面纹理×深绿 instanceColor），矩形硬边 +
 * 与地面橄榄色差读作色块拼贴。现独立平面批：世界 XZ 采样
 * 草纹（尺度恒定）、本地坐标边缘 smoothstep 羽化 alpha，
 * 材质 color 由调用方对齐地面橄榄。feather 为本地半宽占比
 * （R17 调用方 0.34 宽羽化 + 噪声扭曲边缘，见下）。 */
export function applyFeatheredGrassPlate(material, texture, { tileM = 6, strength = 0.55, feather = 0.12 } = {}) {
  if (!material || !texture) return material;
  material.onBeforeCompile = (shader) => {
    _injectWorldVaryings(shader);
    shader.uniforms.cityDetailMap = { value: texture };
    shader.uniforms.cityDetailTile = { value: tileM };
    shader.uniforms.cityDetailStrength = { value: strength };
    shader.uniforms.cityPlateFeather = { value: feather };
    shader.vertexShader = _replaceOrThrow(
      'varying vec2 vCityPlateLocal;\n' + shader.vertexShader,
      '#include <begin_vertex>',
      '#include <begin_vertex>\n     vCityPlateLocal = position.xz;',
      'begin_vertex plate local');
    shader.fragmentShader = _replaceOrThrow(WORLD_VARYING_VERT + CITY_NOISE_GLSL
      + 'varying vec2 vCityPlateLocal;\nuniform sampler2D cityDetailMap;\nuniform float cityDetailTile;\nuniform float cityDetailStrength;\nuniform float cityPlateFeather;\n'
      + shader.fragmentShader,
      '#include <map_fragment>',
      `#include <map_fragment>
       vec3 cityGrass = texture2D(cityDetailMap, vCityWorldPos.xz / cityDetailTile).rgb;
       diffuseColor.rgb *= mix(vec3(1.0), cityGrass, cityDetailStrength);
       // R17 草面分区噪声扭曲+宽羽化：边缘距离先被两档世界
       // 值噪声（2.6m 草丛团 + 0.9m 细锯齿）扭曲，板边呈
       // 不规则草丛轮廓而非几何直边；羽化带再随草纹明暗
       // 起伏（调用方 feather 0.20→0.34 宽羽化），分区色
       // 与地面之间是宽渐变带不是色块直切。
       float cityWarp = cityValueNoise(vCityWorldPos.xz / 2.6)
         + 0.55 * cityValueNoise(vCityWorldPos.xz / 0.9 + 13.0);
       float cityWobble = 0.55 + 0.9 * cityGrass.g;
       vec2 cityEdge = vec2(0.5) - abs(vCityPlateLocal);
       // R18 alpha 噪声破碎齿状溶入：0.35m/0.9m 两档世界噪声
       // 把边缘距离打碎成草丛齿，羽化带内 alpha 逐齿起伏溶入
       // 地面，不再是连续光滑的渐隐直边（closeup 缝不可辨）
       float cityBreak = cityValueNoise(vCityWorldPos.xz / 0.35 + 47.0) * 0.65
         + cityValueNoise(vCityWorldPos.xz / 0.9 + 13.0) * 0.35;
       float cityEdgeDist = min(cityEdge.x, cityEdge.y)
         + (cityWarp - 0.775) * cityPlateFeather * 0.85
         + (cityBreak - 0.5) * cityPlateFeather * 0.30; // 齿深约 ±0.05 本地单位（米级）
       float cityFeather = smoothstep(0.0, cityPlateFeather * cityWobble, cityEdgeDist);
       diffuseColor.a *= cityFeather;
       // R18 与地面同档世界草颗粒（共享片段，跨缝连续）
       ${CITY_GRASS_GRAIN_GLSL}`,
      'map_fragment plate');
  };
  material.customProgramCacheKey = () => 'city-grass-plate';
  return material;
}

/** 地面双尺度混合：近景颗粒 + 远景宏观色块，破除单一平铺的重复感。 */
export function applyDualScaleGround(material) {
  if (!material) return material;
  material.onBeforeCompile = (shader) => {
    _injectWorldVaryings(shader);
    // R19 地面同档草纹细节：R18 地面只有平滑值噪声颗粒，
    // 土草带另有草纹 cm 级 speckle，closeup 缝两侧相邻像素
    // 颗粒差 6 倍断档、右侧均值与 R17 逐位相同（颗粒未兑现
    // 在地面侧）。现地面绿面同采样草纹（tile/strength 与
    // 土草带同档 3.5m/0.55，35-75m 淡出防远景噪声毯），
    // 两侧基色+颗粒真正同档。纹理缺失（Node 桩）不注入。
    const grassTex = makeGrassTexture();
    shader.uniforms.cityGroundGrassMap = { value: grassTex };
    shader.fragmentShader = _replaceOrThrow(WORLD_VARYING_VERT + CITY_NOISE_GLSL
      + 'uniform sampler2D cityGroundGrassMap;\n' + shader.fragmentShader,
      '#include <map_fragment>',
      `#ifdef USE_MAP
         // R17 分区噪声扭曲：采样坐标被 18m 世界值噪声域扭曲，
         // 地面分区/tile 边界不再轴对齐直边；色拉近见下方
         // 向明度收敛，远景中尺度明暗见 cityMidFar。
         vec2 cityWarp = vec2(
           cityValueNoise(vCityWorldPos.xz / 18.0),
           cityValueNoise(vCityWorldPos.xz / 18.0 + 23.0)) - 0.5;
         vec4 cityBase = texture2D(map, vMapUv + cityWarp * 0.028);
         // 宏观/细颗粒采样带斜切偏移，破除轴对齐 tile 矩形感；对比收敛防噪声毯
         // R3 鸟瞰重复纹：宏观层再放大尺度（0.061→0.023，色斑 ~40 倍 tile）
         // 并加强斜切，鸟瞰下 tile 周期被大尺度色斑/斜向采样打散；
         // 中观层补一档斜切，避免宏观与近景之间留周期带。
         vec4 cityMacro = texture2D(map, vMapUv * 0.023 + vec2(vMapUv.y, -vMapUv.x) * 0.011 + vec2(0.37, 0.73));
         vec4 cityMeso = texture2D(map, vMapUv * 0.31 + vec2(-vMapUv.y, vMapUv.x) * 0.09 + vec2(0.61, 0.17));
         vec4 cityFine = texture2D(map, vMapUv * 7.31 + vec2(vMapUv.y, -vMapUv.x) * 0.83 + vec2(0.19, 0.41));
         vec3 cityGround = cityBase.rgb
           * mix(vec3(0.82), cityMacro.rgb * 1.34, 0.46)
           * mix(vec3(0.94), cityMeso.rgb * 1.14, 0.30)
           * mix(vec3(1.0), cityFine.rgb * 1.08, 0.22);
         // R17 分区色拉近：向自身明度收 18%，相邻分区色差
         // 收窄、边界靠宽羽化过渡而非色块对撞
         float cityGroundLuma = dot(cityGround, vec3(0.299, 0.587, 0.114));
         cityGround = mix(cityGround, vec3(cityGroundLuma), 0.18);
         diffuseColor.rgb *= cityGround;
         ${grassTex ? `float cityGrassFade = 1.0 - smoothstep(35.0, 75.0, length(vViewPosition));
         vec3 cityGrassDetail = texture2D(cityGroundGrassMap, vCityWorldPos.xz / 3.5).rgb;
         diffuseColor.rgb *= mix(vec3(1.0), cityGrassDetail * 2.2, 0.55 * cityGrassFade);` : ''}
         // R18 世界草颗粒共享片段（与草板/土草带同档，跨缝连续）
         ${CITY_GRASS_GRAIN_GLSL}
       #endif`,
      'map_fragment');
  };
  material.customProgramCacheKey = () => 'city-ground-dual';
  return material;
}


/** R16/R17 车道对齐磨损调制（纯函数，shader 同公式单测锁）：
 * latM 为距道路中心线横向距离（ribbon UV u×8m 还原），
 * phaseOffsetM 为路面半宽 mod 车道宽（奇数车道/权威半宽时
 * 左缘对齐车道边界，边界在 lat+phase ≡ 0 (mod laneWidth)），
 * 车道中心在半宽处。laneWidthM 必须传 edge.lane_width 真值
 * （R17 分桶，见 laneWearBucketKey），写死 3.5 会令 3.2m
 * 权威图轮迹逐车道漂移、与标线错位。
 * 轮迹（中心 ±0.8m）暗化约 8%、车道中心提亮约 3.6%、
 * 标线旁路肩侧微亮 1.8%——磨损结构与车道对齐，替代随机
 * 云团斑（top wisps 真源）。 */
export function laneWearModulation(latM, laneWidthM = 3.5, phaseOffsetM = 0) {
  const lw = (typeof laneWidthM === 'number' && Number.isFinite(laneWidthM)
    && laneWidthM > 0) ? laneWidthM : 3.5;
  const phase = (((latM + phaseOffsetM) / lw) % 1 + 1) % 1;
  const centerDist = Math.abs(phase - 0.5) * lw; // 0=车道中心
  const wheel = Math.exp(-((centerDist - 0.8) ** 2) / (2 * 0.30 ** 2));
  const center = Math.exp(-(centerDist ** 2) / (2 * 0.42 ** 2));
  const edgeDist = lw / 2 - centerDist; // 0=车道边界
  const edge = Math.exp(-(edgeDist ** 2) / (2 * 0.28 ** 2));
  return 1 - 0.11 * wheel + 0.045 * center + 0.018 * edge;
}

/** R18 轮迹分桶规格（纯函数，单一真相源）：输入 edge.lane_width
 * 与相位（半宽 mod 车道宽），输出量化后的 {laneWidthM,
 * phaseOffsetM, key}——桶键与 shader uniform 必须同用此量化值
 * （R17 键量化 0.01 但 uniform 传首见原始值，同桶异 uniform）。
 * 规则：
 *  - lane_width 严格 typeof number 且有限、(0.5,10]，字符串/
 *    布尔/数组/NaN 一律回退 3.5（Number('3.2')/Number(true)
 *    不再蒙混成桶）；phase 同样严格 typeof，非数按 0。
 *  - 常见宽 [2.5,4.0] 量化 0.05m（2.75/3.2/3.25/3.5 精确落格）；
 *    离群宽（<2.5 或 >4.0）粗量化 0.5m 并钳 [1.0,8.0]，离群
 *    值域再宽也只产生少数桶。
 *  - phase 先 wrap 归一到 [0,lw)，再吸附最近的 {0, lw/2}
 *    （圆周距离）：车道边界相位本就只有整/半车道两态，权威
 *    半宽连续漂移不再逐 edge 生新桶；吸附误差 ≤lw/4 仅出现在
 *    半宽本就不对齐车道边界的离群几何上。
 * API：RoadView 每 edge 调一次分桶，每桶 uniform 传 spec 值。 */
export function laneWearBucketSpec(laneWidthM, phaseOffsetM = 0) {
  const ok = typeof laneWidthM === 'number' && Number.isFinite(laneWidthM)
    && laneWidthM > 0.5 && laneWidthM <= 10;
  if (!ok) return { laneWidthM: 3.5, phaseOffsetM: 0, key: '3.50:0.00' };
  const lw = (laneWidthM >= 2.5 && laneWidthM <= 4.0)
    ? Math.round(laneWidthM / 0.05) * 0.05
    : Math.min(8.0, Math.max(1.0, Math.round(laneWidthM / 0.5) * 0.5));
  const lwQ = Math.round(lw * 100) / 100;
  const phRaw = (typeof phaseOffsetM === 'number' && Number.isFinite(phaseOffsetM))
    ? phaseOffsetM : 0;
  const wrapped = ((phRaw % lwQ) + lwQ) % lwQ;
  // 吸附 {0, lw/2}：到 0 的圆周距离 vs 到 lw/2 的距离
  const dZero = Math.min(wrapped, lwQ - wrapped);
  const dHalf = Math.abs(wrapped - lwQ / 2);
  const phase = dHalf < dZero ? lwQ / 2 : 0;
  const phaseQ = Math.round(phase * 100) / 100;
  return {
    laneWidthM: lwQ,
    phaseOffsetM: phaseQ,
    key: lwQ.toFixed(2) + ':' + phaseQ.toFixed(2),
  };
}

/** 分桶键（兼容入口）：恒等于 laneWearBucketSpec(...).key。 */
export function laneWearBucketKey(laneWidthM, phaseOffsetM = 0) {
  return laneWearBucketSpec(laneWidthM, phaseOffsetM).key;
}

/** R17 纵向轮迹深度（纯函数，shader 同结构单测锁）：弧长
 * sM 处深度 = 22m 格点哈希值噪声 smoothstep 插值，逐车道
 * 错相。R16 用 floor(s/22) 阶跃哈希，22m 处深度跳变读作
 * 横向接缝；插值后处处连续（单测锁跨界差分）。 */
export function laneWearDepthAt(sM, laneIdx = 0) {
  const hash = (seg) => {
    const v = Math.sin(seg * 127.1 + laneIdx * 311.7) * 43758.5453; // exempt: 哈希噪声非坐标偏移
    return v - Math.floor(v);
  };
  const segF = (Number(sM) || 0) / 22.0;
  const seg = Math.floor(segF);
  const f = segF - seg;
  const u = f * f * (3 - 2 * f);
  return 0.78 + 0.38 * (hash(seg) + (hash(seg + 1) - hash(seg)) * u);
}

/** R17 树冠下半球提亮 + 近景叶簇锯齿调制：几何本地 y
 * （簇半径≈1）越低越亮（+16%），冠底不再死黑；世界坐标
 * 0.45m 值噪声近距调制明暗，closeup 叶缘锯齿可辨。
 * API：TreeView 对树冠材质调一次，近/远批共用。 */
export function applyCanopyShade(material) {
  if (!material) return material;
  material.onBeforeCompile = (shader) => {
    _injectWorldVaryings(shader);
    shader.vertexShader = _replaceOrThrow(
      'varying float vCityCanopyY;\n' + shader.vertexShader,
      '#include <begin_vertex>',
      '#include <begin_vertex>\n     vCityCanopyY = position.y;',
      'begin_vertex canopy y');
    shader.fragmentShader = _replaceOrThrow(WORLD_VARYING_VERT + CITY_NOISE_GLSL
      + 'varying float vCityCanopyY;\n' + shader.fragmentShader,
      '#include <map_fragment>',
      `#include <map_fragment>
       float cityLower = smoothstep(0.25, -0.95, vCityCanopyY);
       diffuseColor.rgb *= 1.0 + cityLower * 0.20;
       float cityLeafJag = cityValueNoise(vCityWorldPos.xz * 2.2
         + vCityWorldPos.y * 1.7);
       float cityLeafFade = 1.0 - smoothstep(18.0, 45.0, length(vViewPosition));
       // R19 冠底大块平坦暗刻面再收一档：焊接 UV 首见取样令
       // 部分三角面纹理近恒定成平色块，世界坐标双档叶团噪声
       // （0.45m + 0.18m）面内打碎，底缘错层口径不变
       float cityLeafFine = cityValueNoise(vCityWorldPos.xz * 5.5
         + vCityWorldPos.y * 4.2 + 23.0);
       diffuseColor.rgb *= 1.0 + ((cityLeafJag - 0.5) * 0.26
         + (cityLeafFine - 0.5) * 0.20) * cityLeafFade;`,
      'map_fragment canopy shade');
  };
  material.customProgramCacheKey = () => 'city-canopy-shade';
  return material;
}

/** R16/R17 沥青车道磨损 shader：ribbon UV（u=横向/8m、v=弧长/8m，
 * RoadView.ribbonGeo 口径）还原横向位置做轮迹/中心调制，
 * 纵向强度随弧长慢变（逐车道相位不同，轮迹不整段等深）；
 * 随机磨损纹理只作 26m 大尺度极低对比明暗叠加。无 map
 * （Node 桩）时退回世界细节口径不崩。 */
export function applyLaneWear(material, texture, { laneWidthM = 3.5, phaseOffsetM = 0, uvTileM = 8 } = {}) {
  if (!material || !texture) return material;
  // R18 uniform 恒为量化值（与桶键同一 spec，原始漂移值不进 shader）
  const spec = laneWearBucketSpec(laneWidthM, phaseOffsetM);
  material.onBeforeCompile = (shader) => {
    _injectWorldVaryings(shader);
    shader.uniforms.cityDetailMap = { value: texture };
    shader.uniforms.cityLaneWidth = { value: spec.laneWidthM };
    shader.uniforms.cityLanePhase = { value: spec.phaseOffsetM };
    shader.uniforms.cityUvTile = { value: uvTileM };
    shader.fragmentShader = _replaceOrThrow(WORLD_VARYING_VERT + CITY_NOISE_GLSL
      + 'uniform sampler2D cityDetailMap;\nuniform float cityLaneWidth;\nuniform float cityLanePhase;\nuniform float cityUvTile;\n'
      + shader.fragmentShader,
      '#include <map_fragment>',
      `#include <map_fragment>
       // 大尺度随机明暗（26m tile，极低对比，替旧 8m 云团）
       vec3 cityWear = texture2D(cityDetailMap, vCityWorldPos.xz / 26.0).rgb;
       // 0.80 基调：旧随机磨损纹理均值约 0.87 压暗路面，
       // 去云团后不补基调路面整体漂白（top mean 86→113，
       // 0.88 时仍 104、0.80 时 99，0.74 回到约 91 与人行道拉开明度差）
       diffuseColor.rgb *= mix(vec3(1.0), cityWear, 0.55) * 0.74;
       #ifdef USE_MAP
       float cityLat = vMapUv.x * cityUvTile;
       // R17 相位编码：lat+半宽偏移后取模，奇数车道/权威
       // 半宽下车道边界仍落在 phase=0（见 laneWearModulation）
       float cityPhase = fract((cityLat + cityLanePhase) / cityLaneWidth);
       float cityCenterDist = abs(cityPhase - 0.5) * cityLaneWidth;
       float cityWheel = exp(-pow(cityCenterDist - 0.8, 2.0) / 0.18);
       float cityCenter = exp(-pow(cityCenterDist, 2.0) / 0.3528);
       float cityEdge = exp(-pow(cityLaneWidth * 0.5 - cityCenterDist, 2.0) / 0.1568);
       // R17 纵向值噪声插值：22m 格点哈希 smoothstep 插值
       // （laneWearDepthAt 同结构），消 R16 floor 阶跃在
       // 22m 处的横向深度接缝；逐车道相位错开
       float cityLaneIdx = floor((cityLat + cityLanePhase) / cityLaneWidth);
       float citySegF = vMapUv.y * cityUvTile / 22.0;
       float citySeg = floor(citySegF);
       float citySegU = fract(citySegF);
       citySegU = citySegU * citySegU * (3.0 - 2.0 * citySegU);
       float cityHash0 = fract(sin(dot(vec2(citySeg, cityLaneIdx), vec2(127.1, 311.7))) * 43758.5453);
       float cityHash1 = fract(sin(dot(vec2(citySeg + 1.0, cityLaneIdx), vec2(127.1, 311.7))) * 43758.5453);
       float cityLong = mix(cityHash0, cityHash1, citySegU);
       float cityDepth = 0.78 + 0.38 * cityLong;
       float cityLaneMod = 1.0 - 0.11 * cityWheel * cityDepth
         + 0.045 * cityCenter + 0.018 * cityEdge;
       diffuseColor.rgb *= cityLaneMod;
       // 前景细颗粒：0.4m 值噪声微调，近景沥青有骨料颗粒
       float cityGrainH = cityValueNoise(vCityWorldPos.xz / 0.4);
       float cityGrainFade = 1.0 - smoothstep(30.0, 70.0, length(vViewPosition));
       diffuseColor.rgb *= 1.0 + (cityGrainH - 0.5) * 0.045 * cityGrainFade;
       #endif`,
      'map_fragment lane wear');
  };
  material.customProgramCacheKey = () => 'city-lane-wear';
  return material;
}

/** 释放缓存纹理（测试/切场景）；生产路径纹理常驻共享，不随 rebuild 释放。 */
export function clearProceduralTextureCache() {
  for (const tex of _texCache.values()) tex.dispose();
  _texCache.clear();
}
