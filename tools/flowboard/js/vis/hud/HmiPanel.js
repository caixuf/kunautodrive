/**
 * HmiPanel.js — HMI 专区的薄 DOM 渲染层（无业务逻辑）
 *
 * 把 `buildHmiState(topo)` 归约好的状态写进 `#hmi-body` 的四个分区。
 * 逻辑/映射全部在 HmiModel.js（可单测），这里禁止再做数据推导。
 * 模块顶层不触碰 document，vis_module_load 可安全 import。
 *
 * 模块顶层不触碰 document —— 只在 initHmiPanel/updateHmiPanel 被调用时才操作 DOM，
 * 保证 vis_module_load 冒烟能安全 import。
 *
 * 四分区：驾驶核心 / 感知·环境 / 规划意图 / 态势·诊断。
 * canvas 颜色读 tokens.js UI + tokenRgba，不抄 RGB 副本（R1）。
 * 新鲜度状态类挂在 HMI 根节点自身（fresh-live/stale/… + data-freshness），
 * 全部转色由根类驱动，不依赖 body[data-freshness]——两源不一致时
 * HMI 以自身判读为准，不裸报绿（R2-13）。
 */
import { UI, tokenRgba } from '../theme/tokens.js';

import { summarizeAlerts } from './HmiModel.js';
import { hasVisibleText } from './DrivingStatus.js';

const FRESH_STATES = ['live', 'stale', 'disconnected', 'unknown', 'demo'];
/* R15 G5 tone 白名单 own 守卫：旧/畸形 state 的 tone 若是
 * 'constructor' 等原型链键，查表不许渲染函数文本、class
 * 不许拼出 tone-constructor 假装有级；不在白名单一律
 * unknown。label/summaryText 非字符串同样不渲染原文。 */
const TONE_WHITELIST = { crit: 1, bad: 1, warn: 1, unknown: 1,
  demo: 1, idle: 1, info: 1, ok: 1 };
function _toneOf(tone) {
  return (typeof tone === 'string'
    && Object.prototype.hasOwnProperty.call(TONE_WHITELIST, tone))
    ? tone : 'unknown';
}
/* R16 空/空白 label 与模型 summarizeAlerts 同口径：条目畸形
 * tone 一律降 unknown，不许 {label:'',tone:'ok'} 绿边框+
 * 「正常 · 无告警」假正常（旧口径 label 换占位但 tone 保 ok）。 */
/* R17-6 label 有效性与模型同走 hasVisibleText 单处判读：
 * 纯零宽/控制字符 label 占位「告警项未知」+ tone unknown。
 * 可选：getter/Proxy 畸形不抛错降 unknown；label 长度封顶
 * 120 字防畸形长串撑爆横幅（汇总计数不受影响）。 */
const LABEL_RENDER_CAP = 120;
function _itemOf(it) {
  try {
    const rawLabel = it && typeof it === 'object' ? it.label : null;
    const valid = hasVisibleText(rawLabel);
    return {
      label: valid
        ? (rawLabel.length > LABEL_RENDER_CAP
          ? rawLabel.slice(0, LABEL_RENDER_CAP) + '…' : rawLabel)
        : '告警项未知',
      tone: valid ? _toneOf(it.tone) : 'unknown',
    };
  } catch {
    return { label: '告警项未知', tone: 'unknown' };
  }
}
function _alertItemsOf(alerts) {
  if (!alerts || !Array.isArray(alerts.items)) return null;
  return alerts.items.map(_itemOf);
}
/* R16 可选面板回落 items 上限：旧/畸形 state 的 items 可无界
 * （DOM chip 爆炸+sig 巨串）。渲染封顶 64 chip + 一条折叠
 * chip（tone 取被折叠项最高级）；汇总/横幅 level 仍由全量
 * items 现算，计数不因封顶缩水。 */
const ITEM_RENDER_CAP = 64;
const _SEV_RANK = { crit: 0, bad: 1, warn: 2, unknown: 3, demo: 4,
  idle: 5, info: 6, ok: 7 };
function _cappedItems(items) {
  if (items.length <= ITEM_RENDER_CAP) return items;
  const dropped = items.slice(ITEM_RENDER_CAP - 1);
  const worst = dropped.reduce((a, b) =>
    (_SEV_RANK[b.tone] < _SEV_RANK[a.tone] ? b : a), dropped[0]);
  return [...items.slice(0, ITEM_RENDER_CAP - 1),
    { label: '另有' + dropped.length + '项已折叠', tone: worst.tone }];
}

/** 根节点自带新鲜度状态类（保留其它类），供 CSS 全表面转色。 */
export function applyFreshnessRoot(el, state) {
  if (!el) return;
  const s = FRESH_STATES.includes(state) ? state : 'unknown';
  const kept = String(el.className || '').split(/\s+/)
    .filter((c) => c && !c.startsWith('fresh-'));
  kept.push('fresh-' + s);
  const cls = kept.join(' ');
  if (el.className !== cls) el.className = cls;
  if (typeof el.setAttribute === 'function') el.setAttribute('data-freshness', s);
  else if (el.dataset) el.dataset.freshness = s;
}

/*
 * 写文本：null/undefined → '--'（不写 "undefined" 进 DOM）；
 * title 只给可截断的行值（.hmi-row-val / .hmi-val）写全文，
 * 写前比对去重；非截断元素清掉旧 title 不残留。
 */
function _set(id, text) {
  const el = document.getElementById(id);
  if (!el) return;
  /* R15 G5：非字符串（函数/对象）不 String() 渲染原文，
   * 数字照常；其余降级占位。 */
  const t = (typeof text === 'string') ? text
    : (typeof text === 'number' && Number.isFinite(text))
      ? String(text) : '--';
  if (el.textContent !== t) el.textContent = t;
  const truncatable = /(^|\s)(hmi-row-val|hmi-val)(\s|$)/.test(String(el.className || ''));
  const title = truncatable ? t : '';
  if (el.title !== title) el.title = title;
}

function _val(id, text, tone) {
  const el = document.getElementById(id);
  if (!el) return;
  const cls = 'hmi-val hmi-row-val tone-' + _toneOf(tone || 'idle');
  if (el.className !== cls) el.className = cls;
  _set(id, text);
}

function _chip(id, text, tone) {
  const el = document.getElementById(id);
  if (!el) return;
  const t = (typeof text === 'string' && text) ? text
    : (typeof text === 'number' && Number.isFinite(text))
      ? String(text) : '—';
  if (el.textContent !== t) el.textContent = t;
  const cls = 'hmi-chip tone-' + _toneOf(tone || 'idle');
  if (el.className !== cls) el.className = cls;
}

/** 踏板条：元素缺失也返回 '--'，调用方 _set 不会写 undefined。 */
function _bar(id, frac) {
  const known = typeof frac === 'number' && Number.isFinite(frac);
  const el = document.getElementById(id);
  if (el) {
    const w = (known ? Math.max(0, Math.min(1, frac)) * 100 : 0).toFixed(1) + '%';
    if (el.style.width !== w) el.style.width = w;
    const op = known ? '' : '0.25';
    if (el.style.opacity !== op) el.style.opacity = op;
  }
  return known ? Math.round(Math.max(0, Math.min(1, frac)) * 100) + '%' : '--';
}

/**
 * mini BEV 占用栅格（车身系，索引 gx*grid_h+gy，前向上）。
 * 只在完整性成立（cells 长度 == gw*gh）时画并返回 true；
 * 视觉权重降档：FREE 淡绿不抢主读数，OCCUPIED 红保留。
 */
export function drawOccupancy(canvas, occ) {
  try {
    if (!canvas || !occ || !occ.cells) return false;
    const gw = occ.grid_w, gh = occ.grid_h;
    if (!Number.isInteger(gw) || !Number.isInteger(gh) || gw <= 0 || gh <= 0) return false;
    if (occ.cells.length !== gw * gh) return false;
    const ctx = canvas.getContext && canvas.getContext('2d');
    if (!ctx) return false;
    /* R5 按格比例画：cell 必须是正方形，画布宽高比 = gh:gw
     * （横向格数:纵向前向格数），不再把 37×108 拉成近方块；
     * 底部留 14px 标注带写物理尺寸/格宽。 */
    const cellPx = Math.max(1, Math.min(220 / gh, 150 / gw));
    const labelH = 18;
    const plotW = Math.round(gh * cellPx);
    /* R6 栅格标注不裁切：先量标注文本宽，画布宽至少容纳整行
     * 标注（旧口径固定 128 宽把「9.3×27.0m·0.25m/格」两头
     * 切掉）；格区按比例居中，两侧留白画纵向距离刻度。 */
    const cs0 = occ.cell_size_m;
    const dimText0 = cs0
      ? (gh * cs0).toFixed(1) + '×' + (gw * cs0).toFixed(1) + 'm·' + cs0 + 'm/格'
      : gh + '×' + gw + ' 格';
    let labelW = 128;
    try {
      const mctx = canvas.getContext && canvas.getContext('2d');
      if (mctx && typeof mctx.measureText === 'function') {
        mctx.font = '11px system-ui, sans-serif';
        labelW = Math.ceil(mctx.measureText(dimText0).width) + 16;
      }
    } catch (_) { /* 量宽失败退回 128 下限 */ }
    canvas.width = Math.max(128, plotW, labelW);
    canvas.height = Math.round(gw * cellPx) + labelH;
    const W = canvas.width, H = canvas.height - labelH;
    const offX = Math.round((W - plotW) / 2);
    const cw = plotW / gh, ch = H / gw;
    ctx.clearRect(0, 0, W, canvas.height);
    ctx.fillStyle = tokenRgba(UI.bg, 0.85);
    ctx.fillRect(0, 0, W, canvas.height);
    const cells = occ.cells;
    for (let gx = 0; gx < gw; gx++) {
      for (let gy = 0; gy < gh; gy++) {
        const v = cells[gx * gh + gy];
        if (v === 0) continue;
        /* M2 编码域外按未知灰渲染，不当空闲绿；空闲淡化降权重，
         * 占用 0 时不整块饱和绿抢主读数。 */
        ctx.fillStyle = (v === 2) ? tokenRgba(UI.danger, 0.80)
          : (v === 1 ? tokenRgba(UI.success, 0.10) : tokenRgba(UI.textDim, 0.38));
        ctx.fillRect(offX + gy * cw, (gw - 1 - gx) * ch, cw + 0.5, ch + 0.5);
      }
    }
    /* 比例标注：横×纵物理尺寸 + 格宽（无 cell_size 时标格数） */
    ctx.fillStyle = tokenRgba(UI.bgInset, 0.95);
    ctx.fillRect(0, H, W, labelH);
    ctx.fillStyle = tokenRgba(UI.text, 0.95);
    ctx.font = '11px system-ui, sans-serif';
    const cs = occ.cell_size_m;
    const dimText = cs
      ? (gh * cs).toFixed(1) + '×' + (gw * cs).toFixed(1) + 'm·' + cs + 'm/格'
      : gh + '×' + gw + ' 格';
    if (typeof ctx.fillText === 'function') {
      ctx.textAlign = 'center';
      ctx.fillText(dimText, W / 2, H + 13);
      ctx.textAlign = 'left';
    }
    /* 纵向距离刻度（前向 m）：左侧留白标 0/5/10…m */
    if (cs && typeof ctx.fillText === 'function') {
      ctx.fillStyle = tokenRgba(UI.textDim, 0.95);
      ctx.font = '8px system-ui, sans-serif';
      for (let d = 0; d <= gw * cs; d += 5) {
        const y = H - (d / cs) * ch;
        if (y < 8) break;
        ctx.fillText(d + 'm', 2, y + 2);
        ctx.fillStyle = tokenRgba(UI.accentEdge, 0.4);
        ctx.fillRect(offX - 3, y, 3, 1);
        ctx.fillStyle = tokenRgba(UI.textDim, 0.95);
      }
    }
    const cx = W / 2;
    ctx.fillStyle = tokenRgba(UI.accent, 0.95);
    ctx.beginPath();
    ctx.moveTo(cx, H - 10);
    ctx.lineTo(cx - 5, H - 1);
    ctx.lineTo(cx + 5, H - 1);
    ctx.closePath();
    ctx.fill();
    return true;
  } catch (_) { return false; }
}

/** 车道梯：每格标 L1..Ln，当前高亮、目标 ◎ 指示；签名不变跳过重建。 */
function _renderLanes(container, count, current, target) {
  if (!container || typeof document.createElement !== 'function'
      || typeof container.appendChild !== 'function') return;
  /* M3 与模型上限对齐：12 车道当前/目标都可见，不截到 10。 */
  const n = Number.isInteger(count) ? Math.max(0, Math.min(12, count)) : 0;
  const cur = Number.isInteger(current) && current >= 0 && current < n ? current : -1;
  const tgt = Number.isInteger(target) && target >= 0 && target < n ? target : -1;
  container.className = 'hmi-lanes' + (n > 8 ? ' many' : '');
  const sig = n + '|' + cur + '|' + tgt;
  if (container._sig === sig) return;
  container._sig = sig;
  container.innerHTML = '';
  for (let i = 0; i < n; i++) {
    const b = document.createElement('span');
    b.className = 'hmi-lane-box'
      + (i === cur ? ' is-current' : '')
      + (i === tgt ? ' is-target' : '');
    b.textContent = 'L' + (i + 1) + (i === tgt && i !== cur && n <= 8 ? ' ◎' : '');
    b.title = '车道 L' + (i + 1) + (i === cur ? '（当前）' : '')
      + (i === tgt ? '（目标）' : '');
    container.appendChild(b);
  }
}

/**
 * 规划轨迹片段（ego 相对，前向上、右向右）：带 10m 前向标尺线与
 * 标签、自车三角+方向、终点点；倒挡段（v 已知且 <0）红色。
 */
export function drawTrajectory(canvas, traj) {
  try {
    if (!canvas || !traj || !Array.isArray(traj.pts) || traj.pts.length < 2) return false;
    const ctx = canvas.getContext && canvas.getContext('2d');
    if (!ctx) return false;
    const W = canvas.width, H = canvas.height;
    ctx.clearRect(0, 0, W, H);
    ctx.fillStyle = tokenRgba(UI.bgInset, 0.9);
    ctx.fillRect(0, 0, W, H);

    /* R4 绘制层再守合理域：畸形点（1e18/NaN）整条不画，
     * 标尺循环步数封顶，绝不冻结页面。 */
    for (const p of traj.pts) {
      if (!Array.isArray(p) || !Number.isFinite(p[0]) || !Number.isFinite(p[1])
          || p[0] < -100 || p[0] > 500 || Math.abs(p[1]) > 200) return false;
    }
    let maxF = 15, maxR = 5;
    for (const p of traj.pts) {
      if (p[0] > maxF) maxF = p[0];
      if (Math.abs(p[1]) > maxR) maxR = Math.abs(p[1]);
    }
    maxF = Math.min(maxF, 500); maxR = Math.min(maxR, 200);
    const s = Math.min((W / 2 - 14) / maxR, (H - 18) / maxF);
    const px = (p) => W / 2 + p[1] * s;
    const py = (fwd) => H - 10 - Math.max(0, fwd) * s;

    /* 标尺：每 10m 一条横线 + 左侧标签，中线为自车纵轴 */
    ctx.lineWidth = 1;
    ctx.font = '8px system-ui, sans-serif';
    const step = maxF > 240 ? 50 : (maxF > 120 ? 20 : 10);
    for (let d = step, guard = 0; d <= maxF && guard < 32; d += step, guard++) {
      const y = py(d);
      if (y < 4) break;
      ctx.strokeStyle = tokenRgba(UI.accentEdge, 0.35);
      ctx.beginPath(); ctx.moveTo(18, y); ctx.lineTo(W - 4, y); ctx.stroke();
      ctx.fillStyle = tokenRgba(UI.textDim, 0.9);
      ctx.fillText(d + 'm', 1, y + 2);
    }
    ctx.strokeStyle = tokenRgba(UI.accentEdge, 0.45);
    ctx.beginPath(); ctx.moveTo(W / 2, 4); ctx.lineTo(W / 2, H - 10); ctx.stroke();
    /* R5 车道参照：自车道左右边界（±半车道宽）虚线 + 横向刻度
     * 标签，轨迹偏出车道一眼可辨，不再只有纵向标尺。 */
    const laneW = (typeof traj.laneWidth === 'number'
      && traj.laneWidth >= 1 && traj.laneWidth <= 12) ? traj.laneWidth : 3.5;
    const half = laneW / 2;
    ctx.strokeStyle = tokenRgba(UI.warnSoft, 0.55);
    if (typeof ctx.setLineDash === 'function') ctx.setLineDash([4, 3]);
    for (const lat of [-half, half]) {
      const x = W / 2 + lat * s;
      if (x < 2 || x > W - 2) continue;
      ctx.beginPath(); ctx.moveTo(x, 4); ctx.lineTo(x, H - 10); ctx.stroke();
    }
    if (typeof ctx.setLineDash === 'function') ctx.setLineDash([]);
    ctx.fillStyle = tokenRgba(UI.warnSoft, 0.9);
    ctx.font = '8px system-ui, sans-serif';
    const latLabel = (lat, txt, dx) => {
      const x = W / 2 + lat * s + dx;
      if (x >= 2 && x <= W - 30 && typeof ctx.fillText === 'function') {
        ctx.fillText(txt, x, H - 12);
      }
    };
    latLabel(-half, '-' + half.toFixed(1) + 'm', -30);
    latLabel(half, '+' + half.toFixed(1) + 'm', 4);

    ctx.lineWidth = 2;
    for (let i = 1; i < traj.pts.length; i++) {
      const a = traj.pts[i - 1], b = traj.pts[i];
      ctx.strokeStyle = (typeof b[2] === 'number' && b[2] < -0.1)
        ? tokenRgba(UI.danger, 0.95) : tokenRgba(UI.accent, 0.95);
      ctx.beginPath();
      ctx.moveTo(px(a), py(a[0]));
      ctx.lineTo(px(b), py(b[0]));
      ctx.stroke();
    }
    /* 终点 */
    const last = traj.pts[traj.pts.length - 1];
    ctx.fillStyle = tokenRgba(UI.warnSoft, 0.95);
    ctx.beginPath(); ctx.arc(px(last), py(last[0]), 2.5, 0, Math.PI * 2); ctx.fill();
    /* 自车三角（朝上=车头方向） */
    ctx.fillStyle = tokenRgba(UI.success, 0.95);
    ctx.beginPath();
    ctx.moveTo(W / 2, H - 16);
    ctx.lineTo(W / 2 - 5, H - 4);
    ctx.lineTo(W / 2 + 5, H - 4);
    ctx.closePath(); ctx.fill();
    return true;
  } catch (_) { return false; }
}

/** 顶部告警横幅：高度随内容，crit/warn 色阶可区分。 */
function _renderAlerts(container, alerts) {
  if (!container) return;
  /* R15 G5：横幅 tone 由 items 现算最高级，不信旧 state 的
   * level（level='ok' + crit item 旧口径横幅绿边框假正常）；
   * items 非数组/条目畸形不抛错，降级未知。 */
  const items = _alertItemsOf(alerts) || [];
  const lvl = items.length ? summarizeAlerts(items).level : 'unknown';
  const cls = 'hmi-alerts tone-' + lvl;
  if (container.className !== cls) container.className = cls;
  const shown = _cappedItems(items);
  const sig = lvl + '|' + items.length + '|'
    + shown.map((it) => it.tone + ':' + it.label).join('|');
  if (container._sig === sig) return;
  container._sig = sig;
  if (typeof document.createElement !== 'function'
      || typeof container.appendChild !== 'function') {
    container.textContent = sig;
    return;
  }
  container.innerHTML = '';
  if (!items.length) { container.textContent = '暂无驾驶数据'; return; }
  shown.forEach((it) => {
    const s = document.createElement('span');
    s.className = 'hmi-alert-chip tone-' + it.tone;
    s.textContent = it.label;
    container.appendChild(s);
  });
}

const _row = (label, id, val) =>
  `<div class="hmi-row"><span>${label}</span><b class="hmi-row-val" id="${id}">${val}</b></div>`;

/** 首次调用：把四分区骨架注入 body（幂等）。格高按内容，不等高拉伸。 */
export function initHmiPanel(body) {
  if (!body || body._hmiInit) return;
  body._hmiInit = true;
  applyFreshnessRoot(body, 'unknown');
  body.innerHTML = `
    <div class="hmi-alerts tone-idle" id="hmi-alerts"></div>
    <div class="hmi-grid">
      <section class="hmi-sec">
        <h3 class="hmi-sec-title">驾驶核心<em class="hmi-tag" id="hmi-fresh-tag"></em></h3>
        <div class="hmi-speed"><b id="hmi-speed-kmh">--</b><span class="hmi-unit">km/h</span><em id="hmi-speed-ms">-- m/s</em></div>
        <div class="hmi-row" id="hmi-speed-note-row" style="display:none"><span id="hmi-speed-note"></span></div>
        ${_row('目标巡航', 'hmi-cruise', '--')}
        ${_row('控制指令', 'hmi-command', '--')}
        <div class="hmi-group"><span class="hmi-group-label">行为</span><div class="hmi-chips">
          <span class="hmi-chip tone-idle" id="hmi-beh">未决策</span>
          <span class="hmi-chip tone-idle" id="hmi-drv">—</span>
          <span class="hmi-chip tone-idle" id="hmi-blinker" style="display:none">◀</span>
        </div></div>
        <div class="hmi-group"><span class="hmi-group-label">控制</span><div class="hmi-chips">
          <span class="hmi-chip tone-idle" id="hmi-ctl">—</span>
          <span class="hmi-chip tone-idle" id="hmi-tl" style="display:none">信号 --</span>
        </div></div>
        <div class="hmi-bars">
          <span>油门</span><div class="hmi-bar"><i id="hmi-thr"></i></div><b id="hmi-thr-val">--</b>
          <span>制动</span><div class="hmi-bar hmi-brk"><i id="hmi-brk"></i></div><b id="hmi-brk-val">--</b>
          <span>方向</span><b id="hmi-steer">--</b><span class="hmi-bars-note">姿态 <b id="hmi-att">P -- · R --</b></span>
        </div>
        ${_row('车道', 'hmi-lane', '--')}
        <div class="hmi-lead">
          <span class="hmi-chip tone-idle" id="hmi-risk">前车未知</span>
          <span>前车距 <b id="hmi-gap">--</b></span>
          <span>TTC <b id="hmi-ttc">--</b></span>
        </div>
      </section>

      <section class="hmi-sec">
        <h3 class="hmi-sec-title">感知 / 环境 <em class="hmi-tag" id="hmi-occ-tag">占用栅格无数据</em></h3>
        ${_row('感知源', 'hmi-src', '未知')}
        ${_row('感知目标', 'hmi-perc-count', '--')}
        ${_row('真值目标', 'hmi-gt-count', '--')}
        ${_row('BEV', 'hmi-bev', '—')}
        ${_row('前车', 'hmi-lead-summary', '前车未知')}
        ${_row('ODD', 'hmi-perc-odd', 'ODD 未知')}
        ${_row('信号灯', 'hmi-perc-tl', '无信号灯数据')}
        ${_row('栅格覆盖', 'hmi-occ-cover', '--')}
        ${_row('栅格尺寸', 'hmi-occ-size', '--')}
        <div class="hmi-occwrap">
          <canvas id="hmi-occ-canvas" width="120" height="150" class="hmi-occ-canvas"></canvas>
          <div class="hmi-occ-legend" id="hmi-occ-legend" style="display:none"><i class="lg-free"></i>空闲 <i class="lg-occ"></i>占用 <i class="lg-unk"></i>未知 <i class="lg-ego"></i>自车·前向上</div>
          <div class="hmi-occ" id="hmi-occ">无占用数据（等待接入）</div>
        </div>
      </section>

      <section class="hmi-sec">
        <h3 class="hmi-sec-title">规划意图</h3>
        <div class="hmi-intent" id="hmi-intent">意图未知</div>
        <div class="hmi-lanes" id="hmi-lanes"></div>
        <div class="hmi-lane-cap" id="hmi-lane-cap">--</div>
        ${_row('路线目标', 'hmi-target-route', '未定')}
        <canvas id="hmi-traj-canvas" width="220" height="110" class="hmi-traj-canvas" style="display:none"></canvas>
        <div class="hmi-occ" id="hmi-traj-empty">轨迹片段：等待数据…</div>
        ${_row('轨迹摘要', 'hmi-traj-summary', '轨迹等待数据')}
        ${_row('并道 / 缩线', 'hmi-drop', '—')}
        ${_row('变道间隙', 'hmi-gaps', '—')}
        ${_row('场景 · 阶段', 'hmi-stage', '--')}
      </section>

      <section class="hmi-sec">
        <h3 class="hmi-sec-title">态势 / 诊断</h3>
        ${_row('数据新鲜度', 'hmi-fresh', '数据校验中')}
        ${_row('行为', 'hmi-diag-beh', '未决策')}
        ${_row('控制模式', 'hmi-diag-ctl', '—')}
        ${_row('定位', 'hmi-loc', '—')}
        ${_row('TOR', 'hmi-tor', 'L3 未知')}
        ${_row('L3 事件', 'hmi-l3', '--')}
        ${_row('事件明细', 'hmi-l3-text', '--')}
        ${_row('关键面', 'hmi-key-surfaces', '--')}
        ${_row('告警汇总', 'hmi-alert-summary', '--')}
        ${_row('ODD', 'hmi-odd', 'ODD 未知')}
        <div class="hmi-odd-items" id="hmi-odd-items"></div>
      </section>
    </div>`;
}

/** 每帧（限流后）把状态写进 DOM。缺省/无数据显式占位，不残留旧值。 */
export function updateHmiPanel(body, state) {
  if (!body) return;
  if (!body._hmiInit) initHmiPanel(body);
  if (!state) return;

  const d = state.driving || {};
  const p = state.perception || {};
  const pl = state.planning || {};
  const dg = state.diag || {};
  const fresh = state.freshness || {};

  /* 根节点新鲜度类先行：本帧全部转色以自身判读为准。 */
  applyFreshnessRoot(body, fresh.state);

  _renderAlerts(document.getElementById('hmi-alerts'), state.alerts);

  const freshTag = document.getElementById('hmi-fresh-tag');
  if (freshTag) {
    const tagText = fresh.state && fresh.state !== 'live'
      ? (fresh.shortLabel || fresh.label || '') : '';
    if (freshTag.textContent !== tagText) freshTag.textContent = tagText;
    const cls = 'hmi-tag hmi-fresh-tag tone-' + (fresh.tone || 'unknown');
    if (freshTag.className !== cls) freshTag.className = cls;
    freshTag.style.display = tagText ? '' : 'none';
  }
  const fin = (v) => (typeof v === 'number' && Number.isFinite(v) ? v : null);
  _set('hmi-speed-kmh', fin(d.speedKmh) !== null && Math.abs(d.speedKmh) <= 252 ? d.speedKmh.toFixed(0) : '--');
  _set('hmi-speed-ms', fin(d.speed) !== null && Math.abs(d.speed) <= 70 ? d.speed.toFixed(1) + ' m/s' : '-- m/s');
  _set('hmi-cruise', fin(d.cruiseKmh) !== null ? d.cruiseKmh.toFixed(0) + ' km/h' : '--');
  _set('hmi-command', fin(d.commandSpeed) !== null
    ? (d.commandSpeed * 3.6).toFixed(0) + ' km/h' : '--');
  const noteRow = document.getElementById('hmi-speed-note-row');
  if (noteRow) {
    noteRow.style.display = d.speedNote ? '' : 'none';
    if (d.speedNote) _set('hmi-speed-note', d.speedNote);
  }
  _chip('hmi-beh', d.behavior ? d.behavior.label : '未决策', d.behavior ? d.behavior.tone : 'idle');
  _chip('hmi-ctl', d.control ? d.control.label : '—', d.control ? d.control.tone : 'idle');
  /* R6 demo/unknown 驾驶模式 chip 隐藏（demo 真数据带 ACC
   * 也不挂，避免演示值冒充真实模式）；无值同样不挂空 chip。 */
  {
    const drvEl = document.getElementById('hmi-drv');
    const hasDrv = !!(d.driverMode && d.driverMode !== '—'
      && fresh.state !== 'demo' && fresh.state !== 'unknown');
    if (drvEl) drvEl.style.display = hasDrv ? '' : 'none';
    if (hasDrv) _chip('hmi-drv', d.driverMode, 'info');
  }
  const blEl = document.getElementById('hmi-blinker');
  if (blEl) {
    if (d.blinker === 'left') { blEl.style.display = ''; _chip('hmi-blinker', '◀ 左', 'info'); }
    else if (d.blinker === 'right') { blEl.style.display = ''; _chip('hmi-blinker', '右 ▶', 'info'); }
    else if (d.blinker === 'hazard') { blEl.style.display = ''; _chip('hmi-blinker', '⚠ 双闪', 'warn'); }
    else { blEl.style.display = 'none'; }
  }
  const tlEl = document.getElementById('hmi-tl');
  if (tlEl) {
    if (d.trafficLight) {
      tlEl.style.display = '';
      _chip('hmi-tl', d.trafficLight.label, d.trafficLight.tone);
    } else {
      tlEl.style.display = 'none';
    }
  }
  _set('hmi-thr-val', _bar('hmi-thr', d.throttle));
  _set('hmi-brk-val', _bar('hmi-brk', d.brake));
  _set('hmi-steer', fin(d.steerDeg) !== null && Math.abs(d.steerDeg) <= 90
    ? (Math.abs(d.steerDeg) < 0.05 ? '+0.0°'
      : (d.steerDeg > 0 ? '+' : '') + d.steerDeg.toFixed(1) + '°') : '--');
  _set('hmi-att', d.attitudeText || 'P -- · R --');
  _set('hmi-lane', d.laneText || '--');
  _chip('hmi-risk', d.risk ? d.risk.label : '前车未知', d.risk ? d.risk.tone : 'idle');
  _set('hmi-gap', d.leadGapText || '--');
  _set('hmi-ttc', d.leadTtcText || '--');

  /* 感知 / 环境 */
  _set('hmi-src', p.source || '未知');
  _set('hmi-perc-count', p.percCount === null || p.percCount === undefined ? '--' : String(p.percCount));
  _set('hmi-gt-count', p.gtCount === null || p.gtCount === undefined ? '--' : String(p.gtCount));
  _set('hmi-bev', p.bevText || '—');
  _set('hmi-lead-summary', p.leadText || '前车未知');
  _set('hmi-perc-odd', p.oddLabel || 'ODD 未知');
  _val('hmi-perc-tl', p.trafficLightText || '无信号灯数据', p.trafficLightTone || 'idle');
  {
    const occ = p.occupancy;
    const canvas = document.getElementById('hmi-occ-canvas');
    const drew = occ ? drawOccupancy(canvas, occ) : false;
    if (canvas) canvas.style.display = drew ? '' : 'none';
    const legend = document.getElementById('hmi-occ-legend');
    if (legend) legend.style.display = drew ? '' : 'none';
    /* tag 以实际画出/完整性为准：画不出不许说已接入。 */
    _set('hmi-occ-tag', drew ? '占用栅格已接入'
      : (occ && occ.allUnknown ? '占用栅格全未知·不完整'
        : (occ && occ.lowCoverage ? '占用栅格覆盖不足·不完整'
          : (occ && occ.geometryMalformed ? '占用栅格几何畸形·不完整'
            : (occ && !occ.frameKnown ? '占用栅格坐标系未知·不完整'
              : (occ ? '占用栅格数据不完整' : '占用栅格无数据'))))));
    _set('hmi-occ-cover', occ && occ.knownPct !== null && occ.knownPct !== undefined
      ? '已知 ' + occ.knownPct + '%'
        + (occ.cell_size_m ? ' · ' + occ.cell_size_m + ' m/格' : '')
      : '--');
    _set('hmi-occ-size', occ && occ.width_m && occ.depth_m
      ? '横 ' + occ.width_m.toFixed(1) + 'm × 纵 ' + occ.depth_m.toFixed(1) + 'm'
      : (occ && occ.grid_w && occ.grid_h
        ? occ.grid_h + '×' + occ.grid_w + ' 格' : '--'));
    if (canvas) {
      canvas.className = 'hmi-occ-canvas'
        + (drew && occ && occ.occupied === 0 ? ' is-empty-occ' : '');
    }
    /* 计数缺失用 actual 兜底明示；不一致撤下计数并明示。 */
    const occN = occ && occ.occupied !== null && occ.occupied !== undefined
      ? occ.occupied
      : (occ && !occ.inconsistent ? occ.actualOccupied : null);
    const freeN = occ && occ.free !== null && occ.free !== undefined
      ? occ.free
      : (occ && !occ.inconsistent ? occ.actualFree : null);
    _set('hmi-occ', occ
      ? `占用 ${occN === null || occN === undefined ? '--' : occN}`
        + ` / 空闲 ${freeN === null || freeN === undefined ? '--' : freeN} cell`
        + (occ.unknownCells ? ` / 未知 ${occ.unknownCells}` : '')
        + ` · ${occ.grid_w || '--'}×${occ.grid_h || '--'}`
        + (occ.allUnknown ? ' · 全未知'
          : (occ.lowCoverage ? ' · 覆盖不足'
            : (occ.inconsistent ? ' · 计数不一致' : (drew ? '' : ' · 无完整占用数据'))))
      : '无占用数据（等待接入）');
    if (!drew && canvas && canvas.getContext) {
      try {
        const ctx = canvas.getContext('2d');
        if (ctx) ctx.clearRect(0, 0, canvas.width, canvas.height);
      } catch (_) { /* canvas 不可用不冻结面板 */ }
    }
  }

  /* 规划意图 */
  _set('hmi-intent', pl.intent || '意图未知');
  _renderLanes(document.getElementById('hmi-lanes'), pl.laneCount, pl.currentLane, pl.targetLane);
  {
    const lanesEl = document.getElementById('hmi-lanes');
    if (lanesEl) lanesEl.style.display = pl.laneCount > 0 ? '' : 'none';
  }
  _set('hmi-lane-cap', pl.laneCapText || '当前 -- · 变道目标未定');
  /* R5 路线目标单处呈现（cap 已讲当前→变道目标，不重复）。 */
  _set('hmi-target-route', pl.targetRouteText || '未定');
  {
    const trajCanvas = document.getElementById('hmi-traj-canvas');
    const drewTraj = drawTrajectory(trajCanvas, pl.traj);
    if (trajCanvas) trajCanvas.style.display = drewTraj ? '' : 'none';
    const trajEmpty = document.getElementById('hmi-traj-empty');
    if (trajEmpty) trajEmpty.style.display = drewTraj ? 'none' : '';
    _set('hmi-traj-summary', pl.trajSummaryText || '轨迹等待数据');
  }
  _set('hmi-drop', pl.distToLaneDropM != null
    ? '前方 ' + Math.max(0, pl.distToLaneDropM).toFixed(0) + ' m 并道'
    : (pl.upcomingOwnLanes >= 0 ? '前方车道数 ' + pl.upcomingOwnLanes
        : ((pl.blocked || pl.travBlocked) ? '受阻' : '—')));
  {
    /* 间隙缺失时可行性显 ? 并注明依据，不 ✓/✗ 与 — 矛盾同屏。 */
    const side = (okVal, gap) => {
      if (gap === null || gap === undefined) return '? 未知';
      const mark = okVal === true ? '✓' : (okVal === false ? '✗' : '?');
      const g = gap >= 20 ? Math.round(gap) + 'm' : gap.toFixed(1) + 'm';
      return mark + ' ' + g + (mark === '?' ? ' 可行?' : '');
    };
    _set('hmi-gaps', '左 ' + side(pl.leftOk, pl.leftGapM)
      + ' · 右 ' + side(pl.rightOk, pl.rightGapM));
  }
  _set('hmi-stage', pl.stageText || '--');

  /* 态势 / 诊断 */
  /* R6 清 fallback 最后已知残留：unknown 只标数据校验中。 */
  _val('hmi-fresh', dg.freshnessLabel || '数据校验中', dg.freshnessTone || 'unknown');
  _val('hmi-diag-beh', dg.behaviorLabel || '未决策', dg.behaviorTone);
  _val('hmi-diag-ctl', dg.controlLabel || '—', dg.controlTone);
  _val('hmi-loc', dg.locLabel || '—', dg.locTone);
  _val('hmi-tor', dg.torLabel || 'L3 未知', dg.torTone);
  _set('hmi-l3', dg.l3Count === null || dg.l3Count === undefined ? '--' : String(dg.l3Count));
  _set('hmi-l3-text', dg.l3Text || '--');
  /* R13 关键面 tone 由模型判读（齐备≠正常：严重告警同屏
   * 降中性警告，不绿压红）；旧 state 无 tone 时回落旧口径。 */
  _val('hmi-key-surfaces', dg.keySurfaceText || '--',
    dg.keySurfaceTone || (dg.keyComplete ? 'ok' : 'unknown'));
  {
    /* R15 G5/E2 汇总回落同口径：由 items 现算最高级与文案
     * （summarizeAlerts 与模型同一函数），不信旧 state 的
     * level/summaryText（假正常/函数文本/constructor 查表
     * 全挡）；items 非数组不抛错，报未知·无法判定。模型
     * 正常路径 items 齐备，现算结果与模型文案一致。 */
    const items = _alertItemsOf(state.alerts);
    const summary = items ? summarizeAlerts(items)
      : { level: 'unknown', text: '未知 · 无法判定' };
    _val('hmi-alert-summary', summary.text, summary.level);
  }
  _val('hmi-odd', dg.oddLabel || 'ODD 未知', dg.oddTone);
  {
    const box = document.getElementById('hmi-odd-items');
    const items = (Array.isArray(dg.oddItems) ? dg.oddItems : [])
      .map(_itemOf);
    const shown = _cappedItems(items);
    const sig = items.length + '|'
      + shown.map((it) => (it.tone || '') + ':' + it.label).join('|');
    if (box && box._sig !== sig) {
      box._sig = sig;
      if (typeof document.createElement === 'function'
          && typeof box.appendChild === 'function') {
        box.innerHTML = '';
        if (!items.length) box.textContent = '环境明细 --';
        shown.forEach((it) => {
          const chip = document.createElement('span');
          chip.className = 'hmi-chip tone-' + it.tone;
          chip.textContent = it.label;
          box.appendChild(chip);
        });
      } else {
        box.textContent = shown.map((it) => it.label).join(' · ') || '环境明细 --';
      }
    }
  }

  const empty = body.querySelector && body.querySelector('.hmi-empty');
  if (empty) empty.style.display = state.hasData ? 'none' : '';
}
