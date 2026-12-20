/**
 * WorldDiagBadge.js — 世界模型诊断徽标渲染 + 叠加层统一排布（V-C7 R4，R5 障碍集补全）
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
import { UI, tokenRgba } from '../theme/tokens.js'; // shell token 单源（合并波 vehicle）

const GAP = 8;
const EDGE = 14;

/** 详情最低可读高（R5）：两行中文详情+内边距。候选分档优先
 * 满足全文所需高，其次最低可读高，再次 40px，最后硬地板
 * 28px（一行+滚动提示）——小窗组合态空间实在不足时宁可
 * 滚动可达，也不退回叠压位。 */
export const DETAIL_MIN_READABLE_PX = 56;
export const DETAIL_FLOOR_PX = 28;
export const DETAIL_SCROLL_HINT_PX = 18;

/** 按详情行长与候选宽度估算全文所需高（11px 字、行高 16.5、
 * 内边距 14；中文按 11px/字、ASCII 按 6px/字粗估，宁高勿低）。 */
/** 徽标按钮在候选宽度下的估算高（文本换行增高同步计入
 * 排布，防窄候选按单行高算、实际两行压住下方障碍）。 */
export function estimateBadgeHeight(text, width) {
  const inner = Math.max(80, (Number.isFinite(width) ? width : 440) - 20);
  let px = 0;
  for (const ch of String(text || '')) px += ch.charCodeAt(0) > 255 ? 11 : 6;
  const lines = Math.max(1, Math.ceil(px / inner));
  return Math.ceil(lines * 16.5 + 12);
}

export function estimateDetailNeededHeight(details, width) {
  const rows = Array.isArray(details) ? details : [];
  if (!rows.length) return 0;
  const inner = Math.max(80, (Number.isFinite(width) ? width : 440) - 20);
  let lines = 0;
  for (const row of rows) {
    const text = '· ' + String(row || '');
    let px = 0;
    for (const ch of text) px += ch.charCodeAt(0) > 255 ? 11 : 6;
    lines += Math.max(1, Math.ceil(px / inner));
  }
  return Math.ceil(lines * 16.5 + 14);
}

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
  /* R5 障碍集补全：冻结提示框（vehicle-state-badge，左下）、
   * 图层 chips 条（vis-layer-bar，右上）、showcase 场景说明
   * （topbar）与相机 controls、接管 HUD——R4 排布与探针都没
   * 把它们算进去，徽标/详情实际压住冻结框与场景说明。 */
  const freezeBox = env.freezeBox || null;
  const layerBar = env.layerBar || null;
  const topbar = env.topbar || null;
  const controls = env.controls || null;
  const gameHud = env.gameHud || null;
  const extra = Array.isArray(env.extraObstacles)
    ? env.extraObstacles.filter(Boolean) : [];
  const badgeH = Number.isFinite(env.badgeHeight) && env.badgeHeight > 0
    ? env.badgeHeight : 32;
  const details = Array.isArray(env.details) ? env.details : null;
  const prev = (env.previous && Number.isFinite(env.previous.top) &&
    Number.isFinite(env.previous.left)) ? env.previous : null;
  const obstacles = [banner, lane, timeline, hud, minimap, freezeBox,
    layerBar, topbar, controls, gameHud, ...extra].filter(Boolean);
  const overlaps = (a, b) => a.left < b.right && a.right > b.left &&
    a.top < b.bottom && a.bottom > b.top;

  /* 候选位（按偏好序）：左列默认 / 车道诊断右侧 / 横幅下方 /
   * 横幅右侧同排 / 横幅右侧上行 / 图层条下方一行 / 诊断下方 /
   * 小地图下方右列；R5 补：场景说明下方、图层条下方、
   * 冻结框上方、以及每个障碍的下方/右侧通用候选。逐个验
   * 叠压与详情可读高度，分档选最优（全文 > 最低可读 >
   * 40px > 硬地板），同档内位置连续性优先（距上一位置近
   * 者胜，防障碍出现/消失时徽标在屏上跳位）。 */
  const candidates = [];
  const push = (left, top) => {
    if (!Number.isFinite(left) || !Number.isFinite(top)) return;
    if (left < 0 || top < 0) return;
    if (sceneW > 0 && left > sceneW - 120) return;
    if (sceneH > 0 && top > sceneH - badgeH) return;
    candidates.push({ left: Math.round(left), top: Math.round(top) });
  };
  if (prev) push(prev.left, prev.top);
  if (lane) push(lane.right + 12, Math.max(90, lane.top));
  else push(EDGE, 92);
  if (topbar) push(EDGE, topbar.bottom + GAP);
  if (banner) push(EDGE, banner.bottom + GAP);
  if (lane && banner) push(lane.right + 12, banner.bottom + GAP);
  if (banner) push(banner.right + 12, banner.top);
  if (banner) push(banner.right + 12, 52);
  push(150, 52);
  push(EDGE, 52);
  if (layerBar) push(Math.max(EDGE, layerBar.left), layerBar.bottom + GAP);
  if (freezeBox) push(EDGE, freezeBox.top - badgeH - GAP);
  if (lane) push(EDGE, lane.bottom + GAP);
  if (minimap && sceneW > 0) {
    push(Math.max(EDGE, sceneW - 440 - EDGE), minimap.bottom + GAP);
  }
  for (const o of obstacles) {
    push(EDGE, o.bottom + GAP);
    push(o.left, o.bottom + GAP);
    push(o.right + GAP, o.top);
  }
  /* 交叉候选：某障碍右侧 × 另一障碍下方（如冻结框右侧 ×
   * 横幅下方）——组合态唯一空位常在这种拐角，单障碍候选
   * 生成不到（R5 车道诊断组合实测）。 */
  for (const ox of obstacles) {
    for (const oy of obstacles) {
      push(ox.right + GAP, oy.bottom + GAP);
      push(ox.right + GAP, oy.top);
    }
  }

  let best = null;
  for (const cand of candidates) {
    let maxWidth = Math.min(440, sceneW > 0 ? sceneW - cand.left - EDGE : 440);
    /* 右侧障碍（小地图/图层条）同高段时收窄宽度避让，而非
     * 整候选放弃——详情换行变高由 needed 估算同步反映。 */
    for (const o of obstacles) {
      if (o.left > cand.left && o.bottom > cand.top &&
          o.top < cand.top + badgeH + 160) {
        maxWidth = Math.min(maxWidth, o.left - GAP - cand.left);
      }
    }
    if (maxWidth < 180) continue;
    maxWidth = Math.floor(maxWidth);
    const candBadgeH = env.badgeText
      ? Math.max(badgeH, estimateBadgeHeight(env.badgeText, maxWidth))
      : badgeH;
    const badgeRect = { left: cand.left, top: cand.top,
      right: cand.left + maxWidth, bottom: cand.top + candBadgeH };
    if (obstacles.some((o) => overlaps(badgeRect, o))) continue;
    const detailTop0 = cand.top + candBadgeH + 4;
    /* 详情 placements：默认徽标正下方；组合态正下方被冻结框/
     * 横幅/时间轴堵死时，允许详情落到邻近空位（障碍右侧 ×
     * 障碍下方拐角），与徽标同色边框保持归属——R5 车道诊断
     * 组合正下方无全文空间，拐角空位可全文可读。 */
    const placements = [{ left: cand.left, top: detailTop0, width: maxWidth }];
    const dxs = new Set([EDGE, cand.left]);
    const dys = new Set([detailTop0]);
    for (const o of obstacles) {
      dxs.add(Math.round(o.right + GAP));
      dxs.add(Math.round(o.left));
      dys.add(Math.round(o.bottom + GAP));
    }
    for (const dx of dxs) {
      for (const dy of dys) {
        if (dy < detailTop0 - 4) continue;
        placements.push({ left: dx, top: dy, width: 440 });
      }
    }
    for (const place of placements) {
      let dWidth = Math.min(place.width,
        sceneW > 0 ? sceneW - place.left - EDGE : place.width);
      for (const o of obstacles) {
        if (o.left > place.left && o.bottom > place.top &&
            o.top < place.top + 160) {
          dWidth = Math.min(dWidth, o.left - GAP - place.left);
        }
      }
      if (dWidth < 180) continue;
      dWidth = Math.floor(dWidth);
      let detailMaxHeight = Math.min(280,
        (sceneH > 0 ? sceneH - EDGE : place.top + 280) - place.top);
      for (const o of obstacles) {
        const xOverlap = o.left < place.left + dWidth && o.right > place.left;
        if (!xOverlap) continue;
        if (o.top >= place.top) {
          /* 封顶留 2px 最小间隙（R5）：8px 间隙会把恰好全文可读的
         * 空位判成滚动，间隙让位于全文可读但不许叠压。 */
        detailMaxHeight = Math.min(detailMaxHeight, o.top - 2 - place.top);
        } else if (o.bottom > place.top) {
          detailMaxHeight = -1;
          break;
        }
      }
      /* 详情不许压徽标本身（拐角位与徽标重叠时作废）。 */
      if (detailMaxHeight > 0 && overlaps(
          { left: place.left, top: place.top,
            right: place.left + dWidth,
            bottom: place.top + Math.min(detailMaxHeight, 64) },
          badgeRect)) continue;
      detailMaxHeight = Math.floor(detailMaxHeight);
      if (detailMaxHeight < DETAIL_FLOOR_PX) continue;
      const needed = details
        ? estimateDetailNeededHeight(details, dWidth)
        : (Number.isFinite(env.detailNeededHeight)
          ? env.detailNeededHeight : DETAIL_MIN_READABLE_PX);
      const tier = detailMaxHeight >= needed ? 3
        : detailMaxHeight >= DETAIL_MIN_READABLE_PX ? 2
        : detailMaxHeight >= 40 ? 1 : 0;
      const dist = prev
        ? Math.hypot(cand.left - prev.left, cand.top - prev.top) : 0;
      const detailDist = Math.hypot(place.left - cand.left,
        place.top - detailTop0);
      const score = Math.min(detailMaxHeight, DETAIL_MIN_READABLE_PX) * 2 +
        dWidth / 10 - Math.min(60, dist / 4) -
        Math.min(40, detailDist / 6);
      if (!best || tier > best.tier ||
          (tier === best.tier && score > best.score)) {
        best = { top: cand.top, left: cand.left, maxWidth,
          detailLeft: place.left, detailTop: place.top,
          detailWidth: dWidth,
          detailMaxHeight, detailNeededHeight: needed,
          scrollable: detailMaxHeight < needed, tier, score };
      }
    }
  }
  if (best) {
    const { score: _score, tier: _tier, ...layout } = best;
    return layout;
  }
  /* 无候选全避让（极端小窗）：退回左列横幅/诊断/说明下方，
   * 详情封顶滚动——徽标本身可达优先于详情高度。 */
  const top = Math.max(92, banner ? banner.bottom + GAP : 0,
    lane ? lane.bottom + GAP : 0,
    topbar ? topbar.bottom + GAP : 0);
  return { top, left: EDGE,
    maxWidth: Math.min(440, Math.max(160, sceneW - EDGE * 2)),
    detailLeft: EDGE, detailTop: top + badgeH + 4,
    detailWidth: Math.min(440, Math.max(160, sceneW - EDGE * 2)),
    detailMaxHeight: 64,
    detailNeededHeight: details
      ? estimateDetailNeededHeight(details, 440) : DETAIL_MIN_READABLE_PX,
    scrollable: true };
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
  let hint = null;
  let expanded = false;
  let text = '';
  let detailsKey = '';
  let layoutKey = '';
  let lastLayout = null;
  let lastDetails = [];

  function renderLabel() {
    if (!badge) return;
    badge.textContent = worldDiagBadgeLabel(text, expanded,
      !!(expanded && lastLayout && lastLayout.scrollable));
    badge.setAttribute('aria-expanded', String(expanded));
    if (detail) detail.style.display = expanded && text ? '' : 'none';
    syncScrollHint();
  }

  /* 滚动 affordance（R5）：详情被封顶截断时显式提示可滚动，
   * 不靠用户猜溢出内容；全文可读时提示消失。判定优先实测
   * scrollHeight，假 DOM/未展开时退回排布估算 scrollable。 */
  function syncScrollHint() {
    if (!hint) return;
    let show = false;
    if (expanded && text && detail) {
      const sh = detail.scrollHeight;
      const ch = detail.clientHeight;
      const budgetOk = !lastLayout ||
        lastLayout.detailMaxHeight >=
          DETAIL_FLOOR_PX + DETAIL_SCROLL_HINT_PX;
      show = budgetOk && ((Number.isFinite(sh) &&
          Number.isFinite(ch) && ch > 0)
        ? sh > ch + 1
        : !!(lastLayout && lastLayout.scrollable));
    }
    hint.style.display = show ? '' : 'none';
    if (detail) {
      const sh = detail.scrollHeight;
      const ch = detail.clientHeight;
      const actual = (expanded && text &&
          Number.isFinite(sh) && Number.isFinite(ch) && ch > 0)
        ? sh > ch + 1
        : !!(expanded && lastLayout && lastLayout.scrollable);
      detail.setAttribute('data-scrollable', actual ? 'true' : 'false');
    }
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
      'border-radius:6px;background:' + tokenRgba(UI.toneStaleBg, 0.92) + ';' +
      'border:1px solid ' + tokenRgba(UI.warn, 0.65) + ';color:' + UI.staleText + ';' +
      'font:inherit;text-align:left;cursor:pointer;pointer-events:auto;' +
      'white-space:normal;word-break:break-word';
    detail = doc.createElement('div');
    detail.id = 'world-diag-detail';
    detail.style.cssText = 'display:none;position:absolute;padding:7px 10px;' +
      'box-sizing:border-box;' +
      'border-radius:6px;background:' + tokenRgba(UI.bg, 0.94) + ';' +
      'border:1px solid ' + tokenRgba(UI.warn, 0.45) + ';color:' + UI.textStrong + ';' +
      'white-space:normal;word-break:break-word;overflow-y:auto;' +
      'overflow-x:hidden;scrollbar-width:thin;overscroll-behavior:contain;' +
      'pointer-events:auto';
    detail.setAttribute('tabindex', '0');
    detail.setAttribute('aria-label', '世界模型降级详情，可滚动查看');
    detail.setAttribute('data-scrollable', 'false');
    hint = doc.createElement('div');
    hint.id = 'world-diag-detail-hint';
    hint.textContent = '↕ 详情可滚动查看全文';
    hint.style.cssText = 'display:none;position:absolute;text-align:right;' +
      'color:' + UI.staleText + ';font-size:10px;line-height:1.4;pointer-events:none';
    badge.addEventListener('click', () => {
      expanded = !expanded;
      renderLabel(); // 箭头/aria/详情同帧同步，不等模型变化
    });
    wrap.appendChild(badge);
    wrap.appendChild(detail);
    wrap.appendChild(hint);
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
    lastDetails = model.details;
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
    /* 排布每帧按实测矩形派生；上一位置作连续性先验，签名
     * 未变或微动（≤2px）不写 style 防布局抖动/跳位。 */
    const env = { ...(layoutEnv || {}), details: lastDetails,
      badgeText: text + ' ▾ 收起 · 详情可滚动',
      previous: lastLayout
        ? { top: lastLayout.top, left: lastLayout.left } : null };
    const layout = computeWorldDiagLayout(env);
    const lk = [layout.top, layout.left, layout.maxWidth,
      layout.detailLeft, layout.detailTop, layout.detailWidth,
      layout.detailMaxHeight, layout.scrollable].join(',');
    const microMove = lastLayout &&
      Math.abs(layout.top - lastLayout.top) <= 2 &&
      Math.abs(layout.left - lastLayout.left) <= 2 &&
      Math.abs(layout.maxWidth - lastLayout.maxWidth) <= 4 &&
      Math.abs(layout.detailLeft - lastLayout.detailLeft) <= 2 &&
      Math.abs(layout.detailTop - lastLayout.detailTop) <= 2 &&
      Math.abs(layout.detailWidth - lastLayout.detailWidth) <= 4 &&
      Math.abs(layout.detailMaxHeight - lastLayout.detailMaxHeight) <= 4 &&
      layout.scrollable === lastLayout.scrollable;
    if (lk !== layoutKey && !microMove) {
      layoutKey = lk;
      lastLayout = layout;
      wrap.style.top = layout.top + 'px';
      wrap.style.left = layout.left + 'px';
      wrap.style.maxWidth = layout.maxWidth + 'px';
      /* 滚动提示占高从详情封顶里扣，总高不越障碍边界。 */
      const detailH = (layout.scrollable &&
          layout.detailMaxHeight >= DETAIL_FLOOR_PX + DETAIL_SCROLL_HINT_PX)
        ? layout.detailMaxHeight - DETAIL_SCROLL_HINT_PX
        : layout.detailMaxHeight;
      detail.style.maxHeight = detailH + 'px';
      /* 详情落排布空位（默认徽标正下方，组合态可拐角偏移）。 */
      detail.style.left = (layout.detailLeft - layout.left) + 'px';
      detail.style.top = (layout.detailTop - layout.top) + 'px';
      detail.style.width = layout.detailWidth + 'px';
      hint.style.left = (layout.detailLeft - layout.left) + 'px';
      hint.style.top = (layout.detailTop - layout.top + detailH + 2) + 'px';
      hint.style.width = layout.detailWidth + 'px';
    } else if (!lastLayout) {
      lastLayout = layout;
    }
    renderLabel();
  }

  function dispose() {
    expanded = false;
    text = '';
    detailsKey = '';
    layoutKey = '';
    lastLayout = null;
    lastDetails = [];
    if (wrap) {
      if (typeof wrap.remove === 'function') wrap.remove();
      else if (wrap.parentNode) wrap.parentNode.removeChild(wrap);
    }
    wrap = null;
    badge = null;
    detail = null;
    hint = null;
  }

  return {
    update,
    dispose,
    get expanded() { return expanded; },
    get visible() { return !!wrap && wrap.style.display !== 'none' && !!text; },
    get elements() { return { wrap, badge, detail, hint }; },
    get layout() { return lastLayout; },
  };
}
