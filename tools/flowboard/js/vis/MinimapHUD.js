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

const DEFAULT_RANGE = 120;  // 显示范围（ENU 米，半宽）

/**
 * 小地图纯模型层（可单测）：从 store 归约出可绘制集合与空态原因。
 * 口径：无 ego 不许拿原点冒充中心画一圈路；坐标非有限的实体直接
 * 剔除（旧实现把 NaN 喂给 arc 静默消失）；无路网无实体时给诚实
 * 空态文案，不编造道路。行人点保留（旧实现跳过 pedestrian，
 * 小地图上行人恰是需要看见的弱势参与者，改用小点区分）。
 */
export function buildMinimapModel(store, range = DEFAULT_RANGE) {
  const ego = store && store.ego && Number.isFinite(store.ego.x) && Number.isFinite(store.ego.y)
    ? store.ego : null;
  const edges = store && store.roadNetwork && Array.isArray(store.roadNetwork.edges)
    ? store.roadNetwork.edges : [];
  const entities = [];
  if (ego && store && Array.isArray(store.entities)) {
    for (const e of store.entities) {
      if (!e || !Number.isFinite(e.x) || !Number.isFinite(e.y)) continue;
      if (Math.abs(e.x - ego.x) > range * 1.2 || Math.abs(e.y - ego.y) > range * 1.2) continue;
      entities.push({ x: e.x, y: e.y, type: e.type || 'obstacle' });
    }
  }
  const hasRoads = edges.length > 0;
  let emptyReason = null;
  if (!ego) emptyReason = '等待自车数据';
  else if (!hasRoads && entities.length === 0) emptyReason = '暂无路网数据';
  return { ego, hasRoads, entities, emptyReason, range };
}

const W = 220;   // canvas 物理像素宽（px）
const H = 160;   // canvas 物理像素高（px）

export function createMinimapHUD(container) {
  // ── DOM ──
  const pip = document.createElement('div');
  pip.id = 'minimap-pip';

  const label = document.createElement('span');
  label.id = 'minimap-label';
  label.textContent = '地图';
  pip.appendChild(label);

  const btn = document.createElement('button');
  btn.id = 'minimap-toggle';
  btn.title = '隐藏小地图（M 键切换）';
  btn.textContent = '×';
  const _onToggleClick = () => toggle();
  btn.addEventListener('click', _onToggleClick);
  pip.appendChild(btn);

  const canvas = document.createElement('canvas');
  canvas.id = 'minimap-canvas';
  canvas.width = W;
  canvas.height = H;
  pip.appendChild(canvas);
  container.appendChild(pip);

  const ctx = canvas.getContext('2d');
  let _visible = true;
  let _range = DEFAULT_RANGE;

  // ── 坐标映射：ENU → canvas 相对坐标（相对 ego 中心，未平移/旋转）──
  // 车头朝上模式（2026-08）：draw() 外层 translate(W/2,H/2)+rotate(-h)，
  // 此处只返回相对偏移。ENU y 轴向上 → canvas y 向下取负。
  function toCanvas(ex, ey, cx, cy, heading) {
    const scale = Math.min(W, H) / (2 * _range);
    return worldToEgoCanvas(ex, ey, cx, cy, heading, scale, 0, 0);
  }

  // ── 主绘制函数（每帧调用）──
  function draw(store) {
    if (!_visible) return;
    const model = buildMinimapModel(store, _range);
    const ego = model.ego;
    const cx = ego ? ego.x : 0;
    const cy = ego ? ego.y : 0;
    const h = (ego && ego.heading) || 0;
    label.textContent = model.emptyReason ? '地图 · 无数据' : `地图 · ±${_range}m`;

    ctx.clearRect(0, 0, W, H);

    // 背景
    ctx.fillStyle = 'rgba(8, 12, 20, 0.82)';
    ctx.fillRect(0, 0, W, H);

    if (model.emptyReason) {
      ctx.fillStyle = '#8b949e';
      ctx.font = '12px system-ui, sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText(model.emptyReason, W / 2, H / 2);
      ctx.strokeStyle = 'rgba(255,255,255,0.08)';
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
        asphalt: '#253246', edgeColor: '#44546d', dividerColor: '#8392aa',
        pxPerMeter: Math.min(W, H) / (2 * _range),
        egoX: cx, egoY: cy, range: _range,
      });

    const activePath = clipTrajectoryFromAnchor(
      selectCurrentMotionSegment(store.trajectoryPath, ego),
      ego,
      0,
    );
    strokePolyline(ctx, activePath,
      (x, y) => toCanvas(x, y, cx, cy, h), '#58a6ff', 1.5, [4, 3]);

    // ── NPC 实体（车头朝上坐标系：相对 ego 中心）──
    for (const e of model.entities) {
      const [px, py] = toCanvas(e.x, e.y, cx, cy, h);
      if (Math.abs(px) > W / 2 + 8 || Math.abs(py) > H / 2 + 8) continue;
      const isPed = e.type === 'pedestrian';
      ctx.fillStyle = e.type === 'vehicle' ? '#f7a825' : isPed ? '#ff7b72' : '#a0b4c8';
      ctx.beginPath();
      ctx.arc(px, py, isPed ? 2.2 : 3.5, 0, Math.PI * 2);
      ctx.fill();
    }

    // ── Ego 箭头（车头朝上：旋转已由外层 rotate(-h) 完成，箭头恒朝上）──
    if (ego) {
      const arrowLen = 9, arrowW = 5;

      // 车身矩形（箭头尖端朝 -y = canvas 向上）
      ctx.fillStyle = '#3fb950';
      ctx.fillRect(-arrowW / 2, -arrowLen * 0.3, arrowW, arrowLen * 0.8);

      // 箭头头部三角
      ctx.beginPath();
      ctx.moveTo(0, -arrowLen);
      ctx.lineTo(-arrowW * 0.8, -arrowLen * 0.3);
      ctx.lineTo(arrowW * 0.8, -arrowLen * 0.3);
      ctx.closePath();
      ctx.fillStyle = '#5cff7a';
      ctx.fill();

      // 速度圆圈（外环，绕 ego 中心 = 坐标原点）
      ctx.strokeStyle = '#3fb950';
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.arc(0, 0, 7, 0, Math.PI * 2);
      ctx.stroke();
    }

    // 恢复未旋转坐标系
    ctx.restore();

    // 边框（不随车旋转）
    ctx.strokeStyle = 'rgba(255,255,255,0.08)';
    ctx.lineWidth = 1;
    ctx.strokeRect(0.5, 0.5, W - 1, H - 1);
  }

  function show() { _visible = true; pip.style.display = ''; }
  function hide() { _visible = false; pip.style.display = 'none'; }
  function toggle() { _visible ? hide() : show(); }
  function setRange(r) {
    if (Number.isFinite(r)) _range = Math.max(30, Math.min(2000, r));
    return _range;
  }
  function isVisible() { return _visible; }
  function dispose() {
    btn.removeEventListener('click', _onToggleClick);
    if (pip.parentNode) pip.parentNode.removeChild(pip);
  }

  return { draw, show, hide, toggle, setRange, isVisible, dispose };
}
