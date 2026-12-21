/**
 * MinimapHUD.js — 3D 场景叠层 2D 小地图
 *
 * 叠在 #scene3d 右上角：离屏 canvas 用 2D Canvas API 绘制，
 * 再以 <img> 呈现（可见 canvas 与 WebGL 同屏会触发右下 tile
 * 冻结，见 createMinimapPresenter 注释），绘制内容：
 *   - 道路中心线（从 roadNetwork.edges）
 *   - NPC 点（entities）
 *   - Ego 箭头（带朝向）
 *   - 视野范围跟随 ego（±range 米，自动平移）
 *
 * 坐标约定：
 *   - roadNetwork.edges 用 THREE 坐标系（start_x, start_z; THREE.z = -ENU.y）
 *   - ego/entities 用 ENU（x, y）
 *   - 小地图统一用 ENU：enu_x = three_x, enu_y = -three_z
 */

import {
  drawRoadNetwork2D,
  edgeIntersectsRange,
  edgeNodesENU,
  strokePolyline,
  worldToEgoCanvas,
} from './math/MapProjection.js';
import { selectCurrentMotionSegment, clipTrajectoryFromAnchor } from './math/Trajectory.js';
import { UI, HUD, tokenRgba } from './theme/tokens.js';
import {
  minimapEgoState, minimapEntities, minimapLabelParts, MINIMAP_COLORS,
} from '../observe.js';

const DEFAULT_RANGE = 120;  // 显示范围（ENU 米，半宽）

/**
 * 小地图纯模型层（可单测）：从 store 归约出可绘制集合与空态原因。
 * 口径：无 ego 不许拿原点冒充中心画一圈路；坐标非有限的实体直接
 * 剔除（旧实现把 NaN 喂给 arc 静默消失）；无路网无实体时给诚实
 * 空态文案，不编造道路。行人点保留（旧实现跳过 pedestrian，
 * 小地图上行人恰是需要看见的弱势参与者，改用小点区分）。
 */
/** edge 几何校验：nodes 至少 2 个有限数值点且有非零长度段，
 * 才算「有路」。旧实现 edges.length>0 就算有路，[{},{}] 假边也
 * 报有路、画出来是空图还不进空态。 */
export function isValidMinimapEdge(edge) {
  /* 与绘制层 edgeNodesENU 同口径：字符串节点/坏点整边作废 */
  const pts = edgeNodesENU(edge);
  if (pts.length < 2) return false;
  for (let i = 1; i < pts.length; i++) {
    if (Math.hypot(pts[i][0] - pts[i - 1][0], pts[i][1] - pts[i - 1][1]) > 1e-6) return true;
  }
  return false;
}

/** 绘制过滤半径倍数：与 drawRoadNetwork2D 的 range*1.5 同源。
 * 口径登记（R4 不改）：hasRoads/绘制用 range*1.5=180m（段-圆
 * 相交），标签报 ±range=120m 可视半宽——120~180m 间的边算
 * 「有路」且会被画（画布边缘外裁掉），空态判定因此偏宽松；
 * 改成 1.0 会让长边穿越/临界边在空态与绘制间反复横跳，
 * 维持同源 1.5，标签与判定半径差在此明示。 */
export const MINIMAP_DRAW_RANGE_FACTOR = 1.5;

export function buildMinimapModel(store, range = DEFAULT_RANGE, freshness = 'live') {
  /* range/heading 有限守卫：NaN range 让全部实体被过滤还报正常；
   * heading 非有限时车头朝上无从谈起，按等待自车数据空态。 */
  const safeRange = Number.isFinite(range) && range > 0
    ? Math.max(30, Math.min(2000, range)) : DEFAULT_RANGE;
  range = safeRange;
  const ego = store && store.ego && Number.isFinite(store.ego.x) &&
    Number.isFinite(store.ego.y) && Number.isFinite(store.ego.heading)
    ? store.ego : null;
  const edges = store && store.roadNetwork && Array.isArray(store.roadNetwork.edges)
    ? store.roadNetwork.edges : [];
  const validEdgeCount = edges.reduce((n, e) => n + (isValidMinimapEdge(e) ? 1 : 0), 0);
  /* hasRoads 按范围内可绘制几何判定（段-范围相交，与绘制同口径）：
   * 远边（整段在 ±range*1.5 外）不算有路，长边穿越算有路。 */
  const drawableEdgeCount = ego ? edges.reduce((n, e) => n +
    (isValidMinimapEdge(e) &&
     edgeIntersectsRange(edgeNodesENU(e), ego.x, ego.y, range * MINIMAP_DRAW_RANGE_FACTOR)
      ? 1 : 0), 0) : 0;
  const entities = [];
  if (ego && store && Array.isArray(store.entities)) {
    for (const e of store.entities) {
      if (!e || !Number.isFinite(e.x) || !Number.isFinite(e.y)) continue;
      if (Math.abs(e.x - ego.x) > range * 1.2 || Math.abs(e.y - ego.y) > range * 1.2) continue;
      entities.push({ x: e.x, y: e.y, type: e.type || 'obstacle' });
    }
  }
  const hasRoads = drawableEdgeCount > 0;
  let emptyReason = null;
  if (!ego) emptyReason = '等待自车数据';
  else if (!hasRoads && entities.length === 0) emptyReason = '暂无路网数据';
  /* stale 降级口径：最后已知标注（画布去饱和由 draw 配色 + CSS
   * body[data-freshness] filter 双路保证，标签文案在此单源）。 */
  const fresh = ['live', 'stale', 'disconnected', 'unknown', 'demo'].includes(freshness)
    ? freshness : 'unknown';
  const stale = fresh === 'stale' || fresh === 'disconnected' || fresh === 'unknown';
  const label = emptyReason
    ? (stale ? `地图 · 最后已知 · 无数据` : '地图 · 无数据')
    : fresh === 'demo' ? `地图 · 演示 ±${range}m`
    : stale ? `地图 · 最后已知 ±${range}m`
    : `地图 · ±${range}m`;
  return { ego, hasRoads, validEdgeCount, drawableEdgeCount, entities, emptyReason, range,
           freshness: fresh, stale, label };
}

/** 小地图降级标注（R5 跨面）：冻结/演示/无路网时标签明示，
 * 不许小地图顶着「地图」二字冒充实时权威图。 */
export function minimapLabelText(freshness, hasRoads) {
  if (!hasRoads) return '地图·无路网';
  if (freshness === 'demo') return '地图·演示';
  if (freshness === 'stale' || freshness === 'disconnected' ||
      freshness === 'unknown') return '地图·最后已知';
  return '地图';
}

const W = 220;   // canvas 物理像素宽（px）
const H = 160;   // canvas 物理像素高（px）

/**
 * 小地图呈现层（可单测）：离屏 canvas 绘制 → PNG Blob → <img>。
 *
 * 为什么不直接把 2D canvas 挂 DOM：无头 SwiftShader 合成下，
 * 可见 canvas（2D / bitmaprenderer / OffscreenCanvas 占位都算）
 * 与 WebGL 主画布同屏重绘时，主画布右下出现一块与小地图同尺寸
 * （211x151，位置为小地图矩形纵向翻转）的冻结 tile——内容停在
 * 旧帧、左边界锐边，室外段真仿真 screencast 量化冻结帧占比
 * 基线 72.6%（98/135，35s）。同口径对照：img 呈现 0/123、
 * SVG 0/90、CSS background 0/81；bitmaprenderer 57.1%、
 * OffscreenCanvas 44.1% 仍冻结。alpha:false 只能封住宿主底色
 * 透出的蓝矩形，封不住 tile 冻结本身。故呈现面换成 <img>，
 * 绘制仍走原 2D canvas（不挂 DOM），像素内容不变。
 *
 * present() 在途合并：toBlob 异步编码期间的新帧只记 pending，
 * 编码完成后再呈现最新一帧，不排队、不重排；旧 ObjectURL 在
 * 新图 load 后回收，dispose 回收当前 URL。编码失败计数并保留
 * 上一帧（不假装已更新，stats().failures 可查）。
 */
export function createMinimapPresenter(img, canvas, deps = {}) {
  const createObjectURL = deps.createObjectURL ||
    (typeof URL !== 'undefined' && URL.createObjectURL
      ? URL.createObjectURL.bind(URL) : null);
  const revokeObjectURL = deps.revokeObjectURL ||
    (typeof URL !== 'undefined' && URL.revokeObjectURL
      ? URL.revokeObjectURL.bind(URL) : null);
  let inFlight = false;
  let pending = false;
  let disposed = false;
  let currentUrl = null;
  const supersededUrls = new Set();
  let presented = 0;
  let failures = 0;

  function present() {
    if (disposed) return false;
    if (inFlight) { pending = true; return true; }
    if (!img || !canvas || typeof canvas.toBlob !== 'function' ||
        !createObjectURL) {
      failures++;
      return false;
    }
    inFlight = true;
    try {
      canvas.toBlob((blob) => {
        inFlight = false;
        if (!disposed && blob) {
          const url = createObjectURL(blob);
          if (currentUrl) supersededUrls.add(currentUrl);
          currentUrl = url;
          if (supersededUrls.size && revokeObjectURL) {
            /* 新图 load 后再回收全部被取代的 URL（含 load 被跳过
             * 的中间帧，避免 ObjectURL 泄漏），不回收正在显示的帧 */
            img.onload = () => {
              for (const u of supersededUrls) revokeObjectURL(u);
              supersededUrls.clear();
            };
          }
          img.src = url;
          presented++;
        } else if (!disposed) {
          failures++;
        }
        if (!disposed && pending) { pending = false; present(); }
      }, 'image/png');
    } catch (_e) {
      inFlight = false;
      failures++;
      return false;
    }
    return true;
  }

  function dispose() {
    disposed = true;
    pending = false;
    if (revokeObjectURL) {
      if (currentUrl) revokeObjectURL(currentUrl);
      for (const u of supersededUrls) revokeObjectURL(u);
    }
    supersededUrls.clear();
    currentUrl = null;
  }

  function stats() {
    return { presented, failures, inFlight, pending };
  }

  return { present, dispose, stats };
}

export function createMinimapHUD(container) {
  // ── DOM ──
  const pip = document.createElement('div');
  pip.id = 'minimap-pip';

  const label = document.createElement('span');
  label.id = 'minimap-label';
  // 后缀整体换行（R6）：suffix 放 nowrap span，不许孤字断行
  function renderLabel(state) {
    const parts = minimapLabelParts(state, _range);
    label.textContent = '';
    label.appendChild(document.createTextNode(parts.base));
    if (parts.suffix) {
      label.appendChild(document.createTextNode(' · '));
      const suffix = document.createElement('span');
      suffix.className = 'minimap-label-suffix';
      suffix.textContent = parts.suffix;
      label.appendChild(suffix);
    }
  }
  label.title = '小地图：车头朝上，纵向 ±120m / 横向 ±165m，N 为正北';
  pip.appendChild(label);

  const btn = document.createElement('button');
  btn.type = 'button';
  btn.id = 'minimap-toggle';
  btn.title = '隐藏小地图（M 键切换）';
  btn.setAttribute('aria-expanded', 'true');
  btn.setAttribute('aria-label', '隐藏小地图');
  btn.textContent = '×';
  const _onToggleClick = () => toggle();
  btn.addEventListener('click', _onToggleClick);
  pip.appendChild(btn);

  const canvas = document.createElement('canvas');
  const legend = document.createElement('div');
  legend.id = 'minimap-legend';
  // 图例符号色与 canvas 共用 MINIMAP_COLORS（R3），逐项上色，
  // 不许整行灰字与图内彩色符号对不上
  [['ego', '自车'], ['vehicle', '车辆'], ['pedestrian', '行人'],
    ['other', '其它']].forEach(([kind, text], i) => {
    if (i) legend.appendChild(document.createTextNode('  '));
    const dot = document.createElement('span');
    dot.className = 'minimap-legend-dot';
    dot.style.color = MINIMAP_COLORS[kind];
    dot.textContent = '●';
    legend.appendChild(dot);
    legend.appendChild(document.createTextNode(' ' + text));
  });
  legend.title = '图例：绿=自车，橙=车辆，紫=行人，灰=其它';
  pip.appendChild(legend);

  /* 2x backing store（呈现 CSS 仍 220x160）：retina 清晰度。
   * canvas 只作离屏绘制面、不挂 DOM：可见 canvas 与 WebGL
   * 同屏是右下 tile 冻结的触发面（量化见 presenter 注释）。 */
  canvas.width = W * 2;
  canvas.height = H * 2;

  /* alpha:false：小地图每帧以不透明实底 fillRect 全覆盖，
   * 不需要 alpha 通道，PNG 呈现也无透明洞可露。 */
  const ctx = canvas.getContext('2d', { alpha: false });

  /* 呈现面 <img>；toBlob/ObjectURL 不可用时诚实回退可见 canvas
   * （功能优先，dataset.presentation 明示回退，不冒充已根治）。 */
  const canPresentImg = typeof canvas.toBlob === 'function' &&
    typeof URL !== 'undefined' && typeof URL.createObjectURL === 'function';
  let presenter = null;
  if (canPresentImg) {
    const img = document.createElement('img');
    img.id = 'minimap-img';
    img.className = 'minimap-surface';
    img.alt = '';
    img.setAttribute('aria-hidden', 'true');
    img.draggable = false;
    pip.appendChild(img);
    presenter = createMinimapPresenter(img, canvas);
    pip.dataset.presentation = 'img';
  } else {
    canvas.id = 'minimap-canvas';
    canvas.className = 'minimap-surface';
    pip.appendChild(canvas);
    pip.dataset.presentation = 'canvas-fallback';
  }
  container.appendChild(pip);
  let _visible = true;
  let _range = DEFAULT_RANGE;
  let _lastLabelKey = '';
  renderLabel('unknown');

  // ── 坐标映射：ENU → canvas 相对坐标（相对 ego 中心，未平移/旋转）──
  // 车头朝上模式（2026-08）：draw() 外层 translate(W/2,H/2)+rotate(-h)，
  // 此处只返回相对偏移。ENU y 轴向上 → canvas y 向下取负。
  function toCanvas(ex, ey, cx, cy, heading) {
    const scale = Math.min(W, H) / (2 * _range);
    return worldToEgoCanvas(ex, ey, cx, cy, heading, scale, 0, 0);
  }

  // ── 主绘制函数（10Hz 调用）：离屏绘制 + img 呈现 ──
  function draw(store, freshness) {
    if (!_visible || !store) return;
    drawFrame(store, freshness);
    if (presenter) presenter.present();
  }

  function drawFrame(store, freshness) {
    if (!_visible || !store) return;
    const freshState = freshness ||
      (document.body && document.body.getAttribute('data-freshness')) || 'unknown';
    /* 纯模型（render）：stale/空态/有路判定单源；自车朝向真值
     * 与实体类别走 observe（minimapEgoState/minimapEntities）。 */
    const model = buildMinimapModel(store, _range, freshState);
    const egoState = minimapEgoState(store);
    // 朝向真值对账落点（R3）：探针比对 store heading 与北向向量
    if (egoState.hasHeading && egoState.northCanvas) {
      pip.dataset.heading = egoState.heading.toFixed(4);
      pip.dataset.northX = egoState.northCanvas.x.toFixed(4);
      pip.dataset.northY = egoState.northCanvas.y.toFixed(4);
    } else {
      delete pip.dataset.heading;
      delete pip.dataset.northX;
      delete pip.dataset.northY;
    }
    const ego = egoState.hasEgo ? store.ego : null;
    const cx = egoState.hasEgo ? egoState.x : 0;
    const cy = egoState.hasEgo ? egoState.y : 0;
    // heading 缺失不许假装朝东（R2 硬伤2）：北向上中性投影 + 明示文案，
    // 自车画中性圆点不画箭头。h=π/2 即北向上。
    const h = egoState.hasHeading ? egoState.heading : Math.PI / 2;
    // 标签走 observe minimapLabelParts（suffix nowrap span），状态变化才重写
    const labelKey = freshState + '|' + _range;
    if (labelKey !== _lastLabelKey) { _lastLabelKey = labelKey; renderLabel(freshState); }
    label.style.color = model.stale ? UI.minimapStaleText : '';

    ctx.setTransform(2, 0, 0, 2, 0, 0);
    ctx.clearRect(0, 0, W, H);

    /* 不透明实底（render）：半透明让 3D 画面透进来糊成一片；
     * stale 底色去饱和。色值走 token 单源。 */
    ctx.fillStyle = model.stale ? UI.surface : HUD.minimapBg;
    ctx.fillRect(0, 0, W, H);

    if (!egoState.hasEgo) {
      /* 空态实底 + 虚线内框 + 主副文案，一眼是「没数据」不是没加载完；
       * 无自车遥测不许把车钉在原点冒充真实位置。 */
      ctx.strokeStyle = model.stale
        ? tokenRgba(UI.warnSoft, 0.55) : tokenRgba(UI.textDim, 0.5);
      ctx.lineWidth = 1;
      ctx.setLineDash([5, 4]);
      ctx.strokeRect(6.5, 6.5, W - 13, H - 13);
      ctx.setLineDash([]);
      ctx.fillStyle = UI.textStrong;
      ctx.font = '700 13px system-ui, sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText(model.emptyReason || '无自车数据', W / 2, H / 2 - 2);
      ctx.fillStyle = UI.textDim;
      ctx.font = '10px system-ui, sans-serif';
      ctx.fillText(model.stale ? '最后已知 · 等待数据更新' : '等待数据接入',
        W / 2, H / 2 + 16);
      return;
    }

    // 车头朝上（与主场景第三人称一致）：绕 ego 中心旋转 -h。
    // 旧实现固定北向上 → 车向东开时主场景车头朝上、小地图箭头朝右，
    // 观感"小地图与真实场景不同步"（2026-08 修复）。
    // ENU heading 逆时针为正（0=东），canvas 旋转顺时针为正 → 取负。
    ctx.save();
    ctx.translate(W / 2, H / 2);

    // ── 道路 ──
    drawRoadNetwork2D(ctx, store.roadNetwork,
      (x, y) => toCanvas(x, y, cx, cy, h),
      {
        /* stale 去饱和配色（render，与 CSS filter 同向，canvas 内先降一层；
         * live 走 HUD token，stale 走中性 token） */
        asphalt: model.stale ? UI.surfaceHover : HUD.minimapRoad,
        edgeColor: model.stale ? UI.border : HUD.minimapRoadEdge,
        dividerColor: model.stale ? UI.textMuted : HUD.minimapRoadDivider,
        pxPerMeter: Math.min(W, H) / (2 * _range),
        egoX: cx, egoY: cy, range: _range,
      });

    const activePath = clipTrajectoryFromAnchor(
      selectCurrentMotionSegment(store.trajectoryPath, ego),
      ego,
      0,
    );
    strokePolyline(ctx, activePath,
      (x, y) => toCanvas(x, y, cx, cy, h), UI.accent, 1.5, [4, 3]);

    // ── NPC 实体（车头朝上；类别/色走 MINIMAP_COLORS 单源，行人紫点；
    // stale 全灰降级不报彩色活态）──
    for (const e of minimapEntities(store)) {
      const [px, py] = toCanvas(e.x, e.y, cx, cy, h);
      if (Math.abs(px) > W / 2 + 8 || Math.abs(py) > H / 2 + 8) continue;
      ctx.fillStyle = model.stale ? UI.textDim
        : (MINIMAP_COLORS[e.kind] || MINIMAP_COLORS.other);
      ctx.beginPath();
      ctx.arc(px, py, e.kind === 'pedestrian' ? 2.5 : 3.5, 0, Math.PI * 2);
      ctx.fill();
    }

    // ── Ego：有朝向画箭头；朝向未知画中性圆点 + 文案 ──
    if (ego && !egoState.hasHeading) {
      ctx.fillStyle = UI.warn;
      ctx.beginPath();
      ctx.arc(0, 0, 5, 0, Math.PI * 2);
      ctx.fill();
      ctx.strokeStyle = UI.warn;
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.arc(0, 0, 8, 0, Math.PI * 2);
      ctx.stroke();
    } else if (ego) {
      const arrowLen = 9, arrowW = 5;

      // 车身矩形（箭头尖端朝 -y = canvas 向上）
      ctx.fillStyle = model.stale ? UI.textMuted : MINIMAP_COLORS.ego;
      ctx.fillRect(-arrowW / 2, -arrowLen * 0.3, arrowW, arrowLen * 0.8);

      // 箭头头部三角
      ctx.beginPath();
      ctx.moveTo(0, -arrowLen);
      ctx.lineTo(-arrowW * 0.8, -arrowLen * 0.3);
      ctx.lineTo(arrowW * 0.8, -arrowLen * 0.3);
      ctx.closePath();
      ctx.fillStyle = model.stale ? UI.unknownText : HUD.minimapEgoHead;
      ctx.fill();

      // 速度圆圈（外环，绕 ego 中心 = 坐标原点）
      ctx.strokeStyle = model.stale ? UI.textMuted : MINIMAP_COLORS.ego;
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.arc(0, 0, 7, 0, Math.PI * 2);
      ctx.stroke();
    }

    // 恢复未旋转坐标系
    ctx.restore();

    // 朝向未知明示（不静默渲染）
    if (egoState.hasEgo && !egoState.hasHeading) {
      ctx.fillStyle = UI.warn;
      ctx.font = '700 10px system-ui, sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText('朝向未知 · 北向上', W / 2, 16);
    }

    // 北向标：canvas 向量 (-cos h, -sin h)，朝东指左、朝北指上
    if (egoState.northCanvas) {
      const nx = W - 18, ny = 30;
      const dx = egoState.northCanvas.x * 8;
      const dy = egoState.northCanvas.y * 8;
      ctx.strokeStyle = MINIMAP_COLORS.north;
      ctx.fillStyle = MINIMAP_COLORS.north;
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.moveTo(nx - dx, ny - dy);
      ctx.lineTo(nx + dx, ny + dy);
      ctx.stroke();
      ctx.beginPath();
      ctx.arc(nx + dx, ny + dy, 2, 0, Math.PI * 2);
      ctx.fill();
      ctx.font = '700 9px system-ui, sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText('N', nx, ny + 18);
    }

    if (model.stale) {
      /* stale 降级一眼可辨（render）：琥珀斜纹罩 + 内框 + 右下角标，
       * 不只靠去饱和（灰路网与夜景本来就接近）。色走 token。 */
      ctx.save();
      ctx.beginPath();
      ctx.rect(0, 0, W, H);
      ctx.clip();
      ctx.strokeStyle = tokenRgba(UI.warnSoft, 0.10);
      ctx.lineWidth = 6;
      for (let x = -H; x < W + H; x += 22) {
        ctx.beginPath();
        ctx.moveTo(x, H);
        ctx.lineTo(x + H, 0);
        ctx.stroke();
      }
      ctx.restore();
      ctx.strokeStyle = tokenRgba(UI.warnSoft, 0.75);
      ctx.lineWidth = 1.5;
      ctx.strokeRect(0.75, 0.75, W - 1.5, H - 1.5);
      ctx.fillStyle = tokenRgba(UI.toneWarnBg, 0.92);
      ctx.fillRect(W - 62, H - 20, 56, 14);
      ctx.fillStyle = UI.yellow;
      ctx.font = '700 9px system-ui, sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText('最后已知', W - 34, H - 10);
    } else {
      // 边框（不随车旋转）
      ctx.strokeStyle = tokenRgba(UI.white, 0.14);
      ctx.lineWidth = 1;
      ctx.strokeRect(0.5, 0.5, W - 1, H - 1);
    }
  }

  // 收起后留一个「地图」重开钮（旧实现整块 display:none，只能靠 M 键猜）
  function show() {
    _visible = true;
    pip.classList.remove('collapsed');
    btn.textContent = '×';
    btn.title = '隐藏小地图（M 键切换）';
    btn.setAttribute('aria-expanded', 'true');
    btn.setAttribute('aria-label', '隐藏小地图');
  }
  function hide() {
    _visible = false;
    pip.classList.add('collapsed');
    btn.textContent = '地图';
    btn.title = '显示小地图（M 键切换）';
    btn.setAttribute('aria-expanded', 'false');
    btn.setAttribute('aria-label', '显示小地图');
  }
  function toggle() { _visible ? hide() : show(); }
  function setRange(r) {
    if (Number.isFinite(r)) _range = Math.max(30, Math.min(2000, r));
    const state = document.body && document.body.getAttribute('data-freshness');
    _lastLabelKey = (state || 'unknown') + '|' + _range;
    renderLabel(state || 'unknown');
    label.title = '小地图：车头朝上，纵向 ±' + Math.round(_range) +
      'm / 横向 ±' + Math.round(_range * 1.375) + 'm，N 为正北';
    return _range;
  }
  function isVisible() { return _visible; }
  function dispose() {
    btn.removeEventListener('click', _onToggleClick);
    if (presenter) presenter.dispose();
    if (pip.parentNode) pip.parentNode.removeChild(pip);
  }

  return { draw, show, hide, toggle, setRange, isVisible, dispose };
}
