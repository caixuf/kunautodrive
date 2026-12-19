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
  treeDrawCalls: 8,          // 树干/枝干/树池 + ≤5 层树冠簇 mesh（R8 7 簇映射 5 层）
  canopyClustersNear: 7,     // 单树树冠簇（R8 近景 5→7 簇填平冠形，合批进 5 层 mesh 不增 draw）
  canopyClustersFar: 3,      // 单树树冠簇（大图，树数超阈值）
  canopyFarThreshold: 1200,  // 树数超过即降簇，三角面封顶
  canopyTrisPerCluster: 80,  // 近景 IcosahedronGeometry(r, 1) = 80 面；大图降 detail 0 = 20 面
  facadeVariants: 3,         // 立面变体数（玻璃幕墙/混凝土框架/暖砖）
  buildingDrawCallsMax: 14,  // 3 变体×(楼体+裙楼+屋顶机房合并) + 远景 3 + 红灯 1 + 余量
  groundDrawCalls: 1,        // 地面恒 1 mesh
  streetlightDrawCalls: 6,   // 杆/底座/悬臂/灯头/透镜/辉光
  barrierTrisPerPost: 39,    // 桩12+双横梁24+反光片摊销3（每4桩一枚12面）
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

/** 树冠簇几何细分档：小场景（≤160 棵）detail 1（80 面/簇），大图 detail 0（20 面/簇）。 */
export function canopyDetail(treeCount) {
  return treeCount > 160 ? 0 : 1;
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
    { dx: -1.12, dy: 0.38, dz: 0.42, r: 0.98, sy: 0.86 },
    { dx: 1.12, dy: 0.78, dz: -0.36, r: 0.94, sy: 0.90 },
    { dx: 0.28, dy: 2.42, dz: 0.60, r: 0.88, sy: 0.90 },
    { dx: -0.42, dy: 1.05, dz: -1.00, r: 0.82, sy: 0.84 },
    // R8 近景填簇：两枚小簇补冠形凹口，近景不再五团拼盘读作刻面球组
    { dx: -0.55, dy: 1.85, dz: -0.45, r: 0.72, sy: 0.86 },
    { dx: 0.65, dy: 1.30, dz: 0.70, r: 0.70, sy: 0.84 },
  ];
  return all.slice(0, Math.max(1, Math.min(all.length, count))).map((c, i) => {
    const jx = (hash01(seed, i, 11) - 0.5) * 0.55;
    const jz = (hash01(seed, i, 23) - 0.5) * 0.55;
    const jr = (0.80 + hash01(seed, i, 37) * 0.42) * (0.84 + v * 0.36); // R10 株间体量差：整排大小可辨
    return {
      dx: c.dx + jx,
      dy: c.dy + (hash01(seed, i, 41) - 0.5) * 0.42,
      dz: c.dz + jz,
      r: c.r * jr,
      sy: c.sy,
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
  const shade = [1.04, 0.82, 0.91, 1.13, 0.76, 0.97, 1.08][clusterIdx % 7];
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

/** 裙楼商业层：36m×12m 大 tile，12 开间仅 1 入口 + 11 连续橱窗。 */
export function makeStorefrontTexture() {
  const key = 'storefront';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvasWH(768, 256);
  if (!made) return null;
  const { c, ctx } = made;
  const W = 768;
  ctx.fillStyle = '#454c54';
  ctx.fillRect(0, 0, W, 256);
  // 上部退台墙面（裙楼顶层）：24 个 1.5m 模块窗，与立面同尺度
  ctx.fillStyle = '#565e66';
  ctx.fillRect(0, 0, W, 130);
  for (let row = 0; row < 4; row++) {
    for (let col = 0; col < 24; col++) {
      const wx = col * 32 + 6, wy = row * 32 + 4;
      ctx.fillStyle = '#1c232c';
      ctx.fillRect(wx - 2, wy - 2, 24, 23);
      const grad = ctx.createLinearGradient(wx, wy, wx + 22, wy + 20);
      grad.addColorStop(0, facadeWindowLit(col, row, 9) ? '#9c8f74' : '#728695');
      grad.addColorStop(1, '#42525f');
      ctx.fillStyle = grad;
      ctx.fillRect(wx, wy, 20, 19);
    }
  }
  // 店招带：逐开间明度变体 + 分缝（12 开间色序不重复相邻）
  const signTones = ['#2c3844', '#42505e', '#333f4b', '#4a5866',
    '#38434f', '#2e3a46', '#46545f', '#313d49',
    '#3d4a57', '#2a3541', '#43515f', '#36424e'];
  for (let bayI = 0; bayI < STOREFRONT_BAYS; bayI++) {
    ctx.fillStyle = signTones[bayI];
    ctx.fillRect(bayI * 64, 130, 64, 30);
    ctx.fillStyle = 'rgba(210,222,232,0.20)';
    ctx.fillRect(bayI * 64 + 6, 141, 52, 3);
  }
  ctx.fillStyle = 'rgba(0,0,0,0.45)';
  for (let x = 0; x <= W; x += 64) ctx.fillRect(x - 1, 130, 3, 30);
  ctx.fillStyle = 'rgba(255,255,255,0.10)';
  ctx.fillRect(0, 130, W, 2);
  ctx.fillStyle = 'rgba(0,0,0,0.35)';
  ctx.fillRect(0, 158, W, 2);
  // 通高店面：仅 DOOR_BAY 入口，其余连续橱窗内景变体
  for (let col = 0; col < STOREFRONT_BAYS; col++) {
    const x = col * 64;
    const wall = ctx.createLinearGradient(x, 160, x, 256);
    wall.addColorStop(0, '#6b6257');
    wall.addColorStop(0.55, '#57504a');
    wall.addColorStop(1, '#3d3a38');
    ctx.fillStyle = wall;
    ctx.fillRect(x + 3, 160, 58, 90);
    ctx.fillStyle = 'rgba(240,226,196,0.55)';
    ctx.fillRect(x + 8, 166, 48, 3);
    ctx.fillStyle = 'rgba(240,226,196,0.16)';
    ctx.fillRect(x + 8, 169, 48, 7);
    if (col === STOREFRONT_DOOR_BAY) {
      // 36m 内唯一入口：内收门斗 + 窄双扇玻璃门 + 细把手 + 雨棚线
      ctx.fillStyle = 'rgba(16,20,26,0.88)';
      ctx.fillRect(x + 14, 180, 36, 70);
      const door = ctx.createLinearGradient(x + 17, 184, x + 47, 250);
      door.addColorStop(0, '#5d7180');
      door.addColorStop(1, '#3c4c58');
      ctx.fillStyle = door;
      ctx.fillRect(x + 17, 184, 30, 66);
      ctx.fillStyle = '#10161e';
      ctx.fillRect(x + 31, 184, 2, 66);
      ctx.fillStyle = 'rgba(225,236,244,0.75)';
      ctx.fillRect(x + 28, 210, 2, 12);
      ctx.fillRect(x + 34, 210, 2, 12);
      ctx.fillStyle = 'rgba(255,255,255,0.20)';
      ctx.fillRect(x + 4, 174, 56, 3); // 雨棚线
      ctx.fillStyle = 'rgba(30,28,26,0.85)';
      ctx.fillRect(x + 5, 228, 8, 20);
      ctx.fillRect(x + 51, 222, 8, 26);
    } else {
      // 橱窗变体：展台高低/陈列/挂画按开间 hash 变位，连续
      // 橱窗不复制同一格（无门框/把手，不读作柜门）
      const tall = 22 + Math.floor(hash01(col, 7, 71) * 20);
      const short = 14 + Math.floor(hash01(col, 11, 73) * 20);
      const swap = hash01(col, 13, 79) > 0.5;
      ctx.fillStyle = 'rgba(32,30,28,0.90)';
      ctx.fillRect(x + (swap ? 36 : 9), 250 - tall, 16, tall);
      ctx.fillRect(x + (swap ? 9 : 36), 250 - short, 19, short);
      ctx.fillStyle = 'rgba(196,178,150,0.85)';
      ctx.fillRect(x + (swap ? 40 : 13), 250 - tall - 11, 8, 11);
      ctx.fillStyle = 'rgba(150,140,128,0.85)';
      ctx.fillRect(x + (swap ? 14 : 41), 250 - short - 14, 9, 14);
      ctx.fillStyle = 'rgba(226,214,190,0.5)';
      ctx.fillRect(x + (swap ? 40 : 13), 250 - tall - 11, 8, 2);
      ctx.strokeStyle = 'rgba(220,208,188,0.35)';
      ctx.lineWidth = 2;
      ctx.strokeRect(x + 20 + Math.floor(hash01(col, 17, 83) * 10), 186, 18, 22);
    }
    const floor = ctx.createLinearGradient(x, 232, x, 250);
    floor.addColorStop(0, 'rgba(210,222,232,0)');
    floor.addColorStop(1, 'rgba(210,222,232,0.22)');
    ctx.fillStyle = floor;
    ctx.fillRect(x + 3, 232, 58, 18);
    const glass = ctx.createLinearGradient(x, 160, x + 64, 256);
    glass.addColorStop(0, 'rgba(124,144,158,0.34)');
    glass.addColorStop(0.5, 'rgba(71,91,104,0.22)');
    glass.addColorStop(1, 'rgba(98,118,131,0.30)');
    ctx.fillStyle = glass;
    ctx.fillRect(x + 3, 160, 58, 90);
    ctx.fillStyle = 'rgba(215,228,238,0.10)';
    ctx.beginPath();
    ctx.moveTo(x + 12, 250);
    ctx.lineTo(x + 36, 164);
    ctx.lineTo(x + 48, 164);
    ctx.lineTo(x + 24, 250);
    ctx.closePath();
    ctx.fill();
    ctx.fillStyle = '#141c26';
    ctx.fillRect(x, 160, 3, 96);
  }
  ctx.fillStyle = '#222a33';
  ctx.fillRect(0, 248, W, 8);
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

/** 草地/绿化带：多尺度绿斑 + 草叶点（tile 6m）。 */
export function makeGrassTexture() {
  const key = 'grass';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(256);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#aebfa0';
  ctx.fillRect(0, 0, 256, 256);
  for (let i = 0; i < 46; i++) {
    const x = hash01(i, 29, 1) * 256, y = hash01(i, 29, 2) * 256;
    const r = 18 + hash01(i, 29, 3) * 42;
    ctx.fillStyle = ['rgba(148,172,128,0.5)', 'rgba(112,140,100,0.5)', 'rgba(178,192,148,0.45)'][i % 3];
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2); // exempt: 2D canvas 纹理绘制
    ctx.fill();
  }
  _speckle(ctx, 256, 2600, ['rgba(200,214,178,0.5)', 'rgba(102,132,92,0.5)', 'rgba(214,220,186,0.42)'], 31, 0.6, 1.7);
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

/** 叶簇：深浅叶团斑点，配 flatShading 簇几何读作 foliage 而非光球。 */
export function makeFoliageTexture() {
  const key = 'foliage';
  if (_texCache.has(key)) return _texCache.get(key);
  const made = _canvas(128);
  if (!made) return null;
  const { c, ctx } = made;
  ctx.fillStyle = '#87977e';
  ctx.fillRect(0, 0, 128, 128);
  _speckle(ctx, 128, 1500,
    ['rgba(150,170,140,0.75)', 'rgba(104,128,102,0.8)', 'rgba(178,192,164,0.65)', 'rgba(84,108,88,0.8)'],
    83, 1.2, 3.2);
  // R9 透光缝：稀疏浅色小斑模拟叶隙透光，冠面不再整片实色
  _speckle(ctx, 128, 260, ['rgba(226,236,210,0.5)', 'rgba(200,218,188,0.45)'], 87, 0.7, 1.6);
  return _finish(key, c);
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
  for (let i = 0; i < 22; i++) {
    const x = hash01(i, 101, 1) * 256, y = hash01(i, 101, 2) * 256;
    const r = 72 + hash01(i, 101, 3) * 82;
    const dark = i % 3 !== 2;
    const v = dark
      ? (strong ? 78 : 110) + Math.floor(hash01(i, 101, 4) * (strong ? 48 : 55))
      : 255;
    // R8 云团对比降：strong 暗斑 alpha 0.62→0.40，软斑只作明暗层次不读作云团
    const a = dark ? (strong ? 0.60 : 0.42) : (strong ? 0.44 : 0.24); // R11 strong 软斑追尾可辨（R10 对比在追尾距离被雾/光照吃掉）
    for (const ox of [-256, 0, 256]) for (const oy of [-256, 0, 256]) {
      if (x + ox + r < 0 || x + ox - r > 256 || y + oy + r < 0 || y + oy - r > 256) continue;
      softBlob(x + ox, y + oy, r, v, a);
    }
  }
  // 中频斑只留大半径低 alpha 补层次（R7：旧 44 斑 r16..46 +
  // 1400 speckle α0.42 在追尾近景读作麻点/砂纸，全部去掉）。
  for (let i = 0; i < 14; i++) {
    const x = hash01(i, 107, 1) * 256, y = hash01(i, 107, 2) * 256;
    const r = 38 + hash01(i, 107, 3) * 42;
    const v = (strong ? 116 : 128) + Math.floor(hash01(i, 107, 4) * (strong ? 48 : 52));
    softBlob(x, y, r, v, strong ? 0.36 : 0.18); // R11 中频斑同步抬升，追尾前景有明暗层次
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
export function applyWorldDetail(material, texture, { tileM = 4, strength = 1, desat = 0, tone = 1 } = {}) {
  if (!material || !texture) return material;
  material.onBeforeCompile = (shader) => {
    _injectWorldVaryings(shader);
    shader.uniforms.cityDetailMap = { value: texture };
    shader.uniforms.cityDetailTile = { value: tileM };
    shader.uniforms.cityDetailStrength = { value: strength };
    shader.uniforms.cityDetailDesat = { value: desat };
    shader.uniforms.cityDetailTone = { value: tone };
    shader.fragmentShader = _replaceOrThrow(WORLD_VARYING_VERT
      + 'uniform sampler2D cityDetailMap;\nuniform float cityDetailTile;\nuniform float cityDetailStrength;\nuniform float cityDetailDesat;\nuniform float cityDetailTone;\n'
      + shader.fragmentShader,
      '#include <map_fragment>',
      `#include <map_fragment>
       vec3 cityDetail = texture2D(cityDetailMap, vCityWorldPos.xz / cityDetailTile).rgb;
       diffuseColor.rgb *= mix(vec3(1.0), cityDetail, cityDetailStrength);
       // desat>0 时向灰度收（双黄降饱和加灰，token 色值不动）
       float cityLuma = dot(diffuseColor.rgb, vec3(0.299, 0.587, 0.114));
       diffuseColor.rgb = mix(diffuseColor.rgb, vec3(cityLuma), cityDetailDesat);
       diffuseColor.rgb *= cityDetailTone; // R11 明度乘子（token 色值不动）`,
      'map_fragment');
  };
  // tileM/strength 走 uniform，程序可共享同一缓存键
  material.customProgramCacheKey = () => 'city-detail';
  return material;
}

/** 地面双尺度混合：近景颗粒 + 远景宏观色块，破除单一平铺的重复感。 */
export function applyDualScaleGround(material) {
  if (!material) return material;
  material.onBeforeCompile = (shader) => {
    shader.fragmentShader = _replaceOrThrow(shader.fragmentShader,
      '#include <map_fragment>',
      `#ifdef USE_MAP
         vec4 cityBase = texture2D(map, vMapUv);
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
         diffuseColor.rgb *= cityGround;
       #endif`,
      'map_fragment');
  };
  material.customProgramCacheKey = () => 'city-ground-dual';
  return material;
}

/** 释放缓存纹理（测试/切场景）；生产路径纹理常驻共享，不随 rebuild 释放。 */
export function clearProceduralTextureCache() {
  for (const tex of _texCache.values()) tex.dispose();
  _texCache.clear();
}
