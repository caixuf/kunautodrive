/**
 * WorldDiagBadge.js — 世界模型诊断徽标渲染 + 叠加层统一排布（V-C7 R4）
 *
 * R3 硬伤：徽标写死左上 top:92，与组合态叠压——
 * - stale 小窗新鲜度横幅改左上锚定 top:96，与徽标同位互盖；
 * - 车道诊断面板 top:90 left:14 宽 306，与徽标完全同位；
 * - 事故时间轴贴 HUD 上方，徽标展开详情 max-height:40vh
 *   向下伸展压住时间轴/HUD。
 * R4 统一排布：徽标位置由 computeWorldDiagLayout 按当前可见
 * 叠加层矩形（横幅/车道诊断/时间轴/HUD）实测派生，不再写死：
 * - 默认左列（接管/车道诊断按钮下方）；
 * - 横幅与徽标区横向重叠时徽标下移到横幅下方；
 * - 车道诊断打开时徽标移到诊断面板右侧同排（左列让给诊断），
 *   横幅在小窗改锚到诊断面板右侧上方（style.css :has 规则），
 *   徽标再落横幅下方——左列诊断、右列横幅+徽标，互不叠压；
 * - 详情高度按时间轴/HUD 顶边封顶并内部滚动，展开不压底部层；
 *   纵向空间不足（时间轴+HUD 占底）时徽标上移图层条下方一行
 *   （top:52、左移避开车道诊断按钮），给详情留出可读高度。
 * 展开箭头与展开态同源渲染（worldDiagBadgeLabel），点击立即
 * 同步箭头/aria/详情显隐。dispose 移除 DOM 并复位展开态，
 * 切场景/重 init 不带旧徽标。
 */
import { worldDiagBadgeLabel } from './WorldDiag.js';

const GAP = 8;
const EDGE = 14;

/**
 * 纯排布函数（单测断言面）。入参矩形均为相对 #scene3d 的
 * {left, top, right, bottom, width, height} 或 null（不可见）。
 * @returns {{top:number,left:number,maxWidth:number,detailMaxHeight:number}}
 */
export function computeWorldDiagLayout(env = {}) {
  const sceneW = Number.isFinite(env.sceneWidth) ? env.sceneWidth : 0;
  const sceneH = Number.isFinite(env.sceneHeight) ? env.sceneHeight : 0;
  const banner = env.banner || null;
  const lane = env.laneDiag || null;
  const timeline = env.timeline || null;
  const hud = env.hud || null;
  const minimap = env.minimap || null;
  const badgeH = Number.isFinite(env.badgeHeight) && env.badgeHeight > 0
    ? env.badgeHeight : 32;
  const obstacles = [banner, lane, timeline, hud, minimap].filter(Boolean);
  const overlaps = (a, b) => a.left < b.right && a.right > b.left &&
    a.top < b.bottom && a.bottom > b.top;

  /* 候选位（按偏好序）：左列默认 / 车道诊断右侧 / 横幅下方 /
   * 横幅右侧同排 / 横幅右侧上行 / 图层条下方一行 / 诊断下方 /
   * 小地图下方右列。逐个验叠压与详情可读高度，选最优。 */
  const candidates = [];
  if (lane) candidates.push({ left: lane.right + 12, top: Math.max(90, lane.top) });
  else candidates.push({ left: EDGE, top: 92 });
  if (banner) candidates.push({ left: EDGE, top: banner.bottom + GAP });
  if (lane && banner) {
    candidates.push({ left: lane.right + 12, top: banner.bottom + GAP });
  }
  if (banner) candidates.push({ left: banner.right + 12, top: banner.top });
  if (banner) candidates.push({ left: banner.right + 12, top: 52 });
  candidates.push({ left: 150, top: 52 });
  if (lane) candidates.push({ left: EDGE, top: lane.bottom + GAP });
  if (minimap && sceneW > 0) {
    candidates.push({ left: Math.max(EDGE, sceneW - 440 - EDGE),
      top: minimap.bottom + GAP });
  }

  let best = null;
  for (const cand of candidates) {
    let maxWidth = Math.min(440, sceneW > 0 ? sceneW - cand.left - EDGE : 440);
    if (minimap && minimap.left > cand.left &&
        minimap.bottom > cand.top && minimap.top < cand.top + badgeH + 120) {
      maxWidth = Math.min(maxWidth, minimap.left - GAP - cand.left);
    }
    if (maxWidth < 180) continue;
    const badgeRect = { left: cand.left, top: cand.top,
      right: cand.left + maxWidth, bottom: cand.top + badgeH };
    if (obstacles.some((o) => overlaps(badgeRect, o))) continue;
    const detailTop = cand.top + badgeH + 4;
    let detailMaxHeight = Math.min(280,
      (sceneH > 0 ? sceneH - EDGE : detailTop + 280) - detailTop);
    for (const o of obstacles) {
      const xOverlap = o.left < cand.left + maxWidth && o.right > cand.left;
      if (xOverlap && o.top >= detailTop) {
        detailMaxHeight = Math.min(detailMaxHeight, o.top - GAP - detailTop);
      }
    }
    /* 详情最低可读高 28px（一行中文+内边距，超出内部滚动）：
     * 900 小窗场景高约 320px，横幅+时间轴+HUD 组合下 40px
     * 门槛会让所有候选失效、退回叠压位（R4 实测图证）。 */
    if (detailMaxHeight < 28) continue;
    const score = detailMaxHeight;
    if (!best || score > best.score) {
      best = { top: cand.top, left: cand.left, maxWidth,
        detailMaxHeight, score };
    }
  }
  if (best) {
    const { score: _score, ...layout } = best;
    return layout;
  }
  /* 无候选全避让（极端小窗）：退回左列横幅/诊断下方，详情封顶
   * 滚动——徽标本身可达优先于详情高度。 */
  const top = Math.max(92, banner ? banner.bottom + GAP : 0,
    lane ? lane.bottom + GAP : 0);
  return { top, left: EDGE,
    maxWidth: Math.min(440, Math.max(160, sceneW - EDGE * 2)),
    detailMaxHeight: 64 };
}

/**
 * 徽标控制器。doc/host 注入便于单测假 DOM；main.js 传真 document
 * 与 #scene3d。update(model, layoutEnv) 每帧可调：文本未变只
 * 重排布（面板开关/横幅出现时位置跟随），不重建 DOM。
 */
export function createWorldDiagBadge(doc, host) {
  let wrap = null;
  let badge = null;
  let detail = null;
  let expanded = false;
  let text = '';
  let detailsKey = '';
  let layoutKey = '';

  function renderLabel() {
    if (!badge) return;
    badge.textContent = worldDiagBadgeLabel(text, expanded);
    badge.setAttribute('aria-expanded', String(expanded));
    if (detail) detail.style.display = expanded && text ? '' : 'none';
  }

  function ensureDom() {
    if (wrap) return;
    wrap = doc.createElement('div');
    wrap.id = 'world-diag-wrap';
    wrap.style.cssText = 'position:absolute;z-index:31;' +
      'font:11px/1.5 system-ui,sans-serif';
    badge = doc.createElement('button');
    badge.id = 'world-diag-badge';
    badge.type = 'button';
    badge.setAttribute('aria-expanded', 'false');
    badge.setAttribute('aria-controls', 'world-diag-detail');
    badge.style.cssText = 'display:block;max-width:100%;padding:5px 10px;' +
      'border-radius:6px;background:rgba(46,32,8,0.92);' +
      'border:1px solid rgba(210,153,34,0.65);color:#e3b341;' +
      'font:inherit;text-align:left;cursor:pointer;pointer-events:auto;' +
      'white-space:normal;word-break:break-word';
    detail = doc.createElement('div');
    detail.id = 'world-diag-detail';
    detail.style.cssText = 'display:none;margin-top:4px;padding:7px 10px;' +
      'border-radius:6px;background:rgba(13,17,23,0.94);' +
      'border:1px solid rgba(210,153,34,0.45);color:#e6edf3;' +
      'white-space:normal;word-break:break-word;overflow:auto';
    badge.addEventListener('click', () => {
      expanded = !expanded;
      renderLabel(); // 箭头/aria/详情同帧同步，不等模型变化
    });
    wrap.appendChild(badge);
    wrap.appendChild(detail);
    host.appendChild(wrap);
  }

  function update(model, layoutEnv) {
    if (!model || !model.text) {
      if (wrap) wrap.style.display = 'none';
      if (text) { text = ''; detailsKey = ''; expanded = false; renderLabel(); }
      return;
    }
    ensureDom();
    const key = model.details.join('\n');
    if (model.text !== text || key !== detailsKey) {
      text = model.text;
      detailsKey = key;
      badge.title = model.details.join('\n');
      detail.textContent = '';
      for (const line of model.details) {
        const row = doc.createElement('div');
        row.textContent = '· ' + line;
        detail.appendChild(row);
      }
      renderLabel();
    }
    wrap.style.display = '';
    /* 排布每帧按实测矩形派生；签名未变不写 style 防布局抖动。 */
    const layout = computeWorldDiagLayout(layoutEnv || {});
    const lk = [layout.top, layout.left, layout.maxWidth,
      layout.detailMaxHeight].join(',');
    if (lk !== layoutKey) {
      layoutKey = lk;
      wrap.style.top = layout.top + 'px';
      wrap.style.left = layout.left + 'px';
      wrap.style.maxWidth = layout.maxWidth + 'px';
      detail.style.maxHeight = layout.detailMaxHeight + 'px';
    }
  }

  function dispose() {
    expanded = false;
    text = '';
    detailsKey = '';
    layoutKey = '';
    if (wrap) {
      if (typeof wrap.remove === 'function') wrap.remove();
      else if (wrap.parentNode) wrap.parentNode.removeChild(wrap);
    }
    wrap = null;
    badge = null;
    detail = null;
  }

  return {
    update,
    dispose,
    get expanded() { return expanded; },
    get visible() { return !!wrap && wrap.style.display !== 'none' && !!text; },
    get elements() { return { wrap, badge, detail }; },
  };
}
