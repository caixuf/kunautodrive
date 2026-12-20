/**
 * MinimapHUD.js — 3D 场景叠层 2D 小地图
 *
 * 叠在 #scene3d 右上角的绝对定位 canvas，每帧用 2D Canvas API 绘制：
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
  strokePolyline,
  worldToEgoCanvas,
} from './math/MapProjection.js';
import { selectCurrentMotionSegment, clipTrajectoryFromAnchor } from './math/Trajectory.js';
import { UI, HUD, tokenRgba } from './theme/tokens.js';
import {
  minimapEgoState, minimapEntities, minimapLabelParts, MINIMAP_COLORS,
} from '../observe.js';

const W = 220;   // canvas 物理像素宽（px）
const H = 160;   // canvas 物理像素高（px）
const DEFAULT_RANGE = 120;  // 显示范围（ENU 米，半宽）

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
  btn.addEventListener('click', () => toggle());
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

  canvas.id = 'minimap-canvas';
  canvas.width = W;
  canvas.height = H;
  pip.appendChild(canvas);
  container.appendChild(pip);

  const ctx = canvas.getContext('2d');
  let _visible = true;
  let _range = DEFAULT_RANGE;
  renderLabel('unknown');

  // ── 坐标映射：ENU → canvas 相对坐标（相对 ego 中心，未平移/旋转）──
  // 车头朝上模式（2026-08）：draw() 外层 translate(W/2,H/2)+rotate(-h)，
  // 此处只返回相对偏移。ENU y 轴向上 → canvas y 向下取负。
  function toCanvas(ex, ey, cx, cy, heading) {
    const scale = Math.min(W, H) / (2 * _range);
    return worldToEgoCanvas(ex, ey, cx, cy, heading, scale, 0, 0);
  }

  // ── 主绘制函数（每帧调用）──
  function draw(store) {
    if (!_visible || !store) return;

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

    ctx.clearRect(0, 0, W, H);

    // 背景
    ctx.fillStyle = tokenRgba(HUD.minimapBg, 0.82);
    ctx.fillRect(0, 0, W, H);

    if (!egoState.hasEgo) {
      // 无自车遥测：空态明说，不许把车钉在原点冒充真实位置
      ctx.fillStyle = UI.textDim;
      ctx.font = '600 11px system-ui, sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText('无自车数据', W / 2, H / 2 - 4);
      ctx.font = '10px system-ui, sans-serif';
      ctx.fillStyle = UI.textMuted;
      ctx.fillText('等待实时位置…', W / 2, H / 2 + 14);
      ctx.strokeStyle = tokenRgba(UI.white, 0.08);
      ctx.lineWidth = 1;
      ctx.strokeRect(0.5, 0.5, W - 1, H - 1);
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
        asphalt: HUD.minimapRoad, edgeColor: HUD.minimapRoadEdge, dividerColor: HUD.minimapRoadDivider,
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

    // ── NPC 实体（车头朝上坐标系：相对 ego 中心；行人紫点单独区分）──
    for (const e of minimapEntities(store)) {
      const [px, py] = toCanvas(e.x, e.y, cx, cy, h);
      if (Math.abs(px) > W / 2 + 8 || Math.abs(py) > H / 2 + 8) continue;
      ctx.fillStyle = MINIMAP_COLORS[e.kind] || MINIMAP_COLORS.other;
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
      ctx.fillStyle = MINIMAP_COLORS.ego;
      ctx.fillRect(-arrowW / 2, -arrowLen * 0.3, arrowW, arrowLen * 0.8);

      // 箭头头部三角
      ctx.beginPath();
      ctx.moveTo(0, -arrowLen);
      ctx.lineTo(-arrowW * 0.8, -arrowLen * 0.3);
      ctx.lineTo(arrowW * 0.8, -arrowLen * 0.3);
      ctx.closePath();
      ctx.fillStyle = HUD.minimapEgoHead;
      ctx.fill();

      // 速度圆圈（外环，绕 ego 中心 = 坐标原点）
      ctx.strokeStyle = MINIMAP_COLORS.ego;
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

    // 边框（不随车旋转）
    ctx.strokeStyle = tokenRgba(UI.white, 0.08);
    ctx.lineWidth = 1;
    ctx.strokeRect(0.5, 0.5, W - 1, H - 1);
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
    if (!(r > 0)) return;
    _range = r;
    const state = document.body && document.body.getAttribute('data-freshness');
    renderLabel(state || 'unknown');
    label.title = '小地图：车头朝上，纵向 ±' + Math.round(_range) +
      'm / 横向 ±' + Math.round(_range * 1.375) + 'm，N 为正北';
  }
  function isVisible() { return _visible; }

  return { draw, show, hide, toggle, setRange, isVisible };
}
