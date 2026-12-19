/**
 * StatsView.js — 性能监控面板（FPS / drawcall / triangle / 纹理缓存）
 *
 * D3 清零（2026-12-19）：默认不常驻。旧实现 init 时无条件挂到 body
 * 右上角，所有页面（含展厅/地图预览）都顶着一块绿色调试浮层。
 * 现在的口径：
 *   - 默认隐藏；仅当 URL 带 ?stats=1，或用户此前显式打开过
 *     （localStorage 'kun.statsView'='1'，三页共用同一开关状态）才显示；
 *   - 开关入口：观察页工具栏「性能」按钮 / 展厅与地图预览控制条同名
 *     按钮 / 观察页 P 键；按钮 aria-pressed 与面板状态同步；
 *   - 隐藏时 update() 直接返回，零 DOM 写入，不白耗帧预算；
 *   - 小窗（≤1100px）不再 CSS 强制隐藏（旧口径点「性能」无任何
 *     反馈、aria/isVisible 与实际可见不一致）：改紧凑形态，
 *     视口判定纳入本模块（statsViewportMode）；
 *   - 锚定场景容器 absolute 左上（接管/车道诊断按钮下方），
 *     不再 fixed 贴视口右下——旧口径小窗时压住场景工具栏，
 *     截图里面板飘在页面右下与场景无关（R3）。
 *
 * 显示内容：FPS / ms / 档位（含 PHM 自动调档标注）/ Draw / Tri /
 * Geo / Tex / Cache。Geo/Tex 是 three info.memory 的**计数**不是字节，
 * 如实显示个数（泄漏排查看的正是单调增长）。
 */

import { getTextureCacheSize } from '../utils/CanvasTextureFactory.js';

const UPDATE_INTERVAL = 500;
export const STATS_STORAGE_KEY = 'kun.statsView';

/**
 * StatsView 初始可见性纯判定（可单测）：
 * URL ?stats=1/0 优先于持久化选择；两者都无 → 默认隐藏。
 */
export function resolveStatsVisibility({ search = '', stored = null } = {}) {
  try {
    const q = new URLSearchParams(search || '');
    if (q.has('stats')) return q.get('stats') === '1' || q.get('stats') === 'true';
  } catch (_e) { /* search 非法时落到持久化/默认 */ }
  if (stored === '1') return true;
  if (stored === '0') return false;
  return false;
}

export const STATS_SMALL_WINDOW_MAX = 1100;

/** 视口形态纯判定：小窗 compact（紧凑贴右下），大窗 full。 */
export function statsViewportMode(viewportWidth) {
  return Number.isFinite(viewportWidth) && viewportWidth <= STATS_SMALL_WINDOW_MAX
    ? 'compact' : 'full';
}

/**
 * 有效可见性纯判定：用户意图 × 视口形态。小窗允许紧凑显示，
 * 故 effective 与 intent 一致；aria/isVisible/update 零写入三者
 * 统一以 effective 为准，不再出现「开着但 CSS 藏了」的分叉。
 */
export function resolveStatsEffectiveVisibility({ visible = false, viewportWidth } = {}) {
  const mode = statsViewportMode(viewportWidth);
  return { visible: !!visible, mode, compact: mode === 'compact' };
}

/**
 * 面板落位纯判定：锚定场景容器时 absolute 左上（top 96 避开
 * 接管/车道诊断两钮，左列无其他浮层；右上是图层条+小地图、
 * 底部中央是驾驶 HUD，都不能压）。无锚点（兜底）才 fixed 右上。
 */
export function statsPlacement(mode, anchored) {
  if (!anchored) {
    return { position: 'fixed', top: '8px', left: 'auto', right: '8px', bottom: 'auto' };
  }
  return {
    position: 'absolute',
    top: mode === 'compact' ? '92px' : '96px',
    left: '10px', right: 'auto', bottom: 'auto',
  };
}

export function createStatsView({ visible = false, anchor = null } = {}) {
  const container = document.createElement('div');
  container.id = 'stats-view';
  container.setAttribute('role', 'status');
  container.setAttribute('aria-label', '渲染性能面板');
  container.style.cssText = `
    position: absolute;
    top: 96px;
    left: 10px;
    z-index: 35;
    background: rgba(13, 17, 23, 0.82);
    color: #c9d1d9;
    font-family: 'JetBrains Mono', 'Consolas', monospace;
    font-size: 11px;
    line-height: 1.4;
    padding: 8px 10px;
    border-radius: 6px;
    border: 1px solid rgba(110, 118, 129, 0.4);
    pointer-events: none;
    user-select: none;
    min-width: 132px;
    backdrop-filter: blur(8px);
  `;

  const rows = {
    fps:   _createRow(container, 'FPS'),
    ms:    _createRow(container, 'ms'),
    tier:  _createRow(container, '档位'),
    draw:  _createRow(container, 'Draw'),
    tri:   _createRow(container, 'Tri'),
    geo:   _createRow(container, 'Geo'),
    tex:   _createRow(container, 'Tex'),
    cache: _createRow(container, 'Cache'),
  };

  let _visible = false;
  let _mode = 'full';
  let lastTime = performance.now();
  let frameCount = 0;
  let lastUpdate = 0;

  function _createRow(parent, label) {
    const row = document.createElement('div');
    row.style.cssText = 'display:flex;justify-content:space-between;gap:12px;';
    const labelEl = document.createElement('span');
    labelEl.textContent = label;
    labelEl.style.color = '#8b949e';
    const valueEl = document.createElement('span');
    valueEl.textContent = '-';
    row.appendChild(labelEl);
    row.appendChild(valueEl);
    parent.appendChild(row);
    return valueEl;
  }

  function _formatNumber(n) {
    if (!Number.isFinite(n)) return '-';
    if (n >= 1000000) return (n / 1000000).toFixed(1) + 'M';
    if (n >= 1000) return (n / 1000).toFixed(1) + 'K';
    return String(Math.round(n));
  }

  function _applyViewport() {
    const width = typeof window !== 'undefined' ? window.innerWidth : undefined;
    const eff = resolveStatsEffectiveVisibility({ visible: _visible, viewportWidth: width });
    _mode = eff.mode;
    container.dataset.viewport = _mode;
    const anchored = !!(anchor && container.parentNode === anchor);
    const place = statsPlacement(_mode, anchored);
    container.style.position = place.position;
    container.style.top = place.top;
    container.style.left = place.left;
    container.style.right = place.right;
    container.style.bottom = place.bottom;
    container.dataset.anchored = anchored ? 'scene' : 'viewport';
    if (eff.compact) {
      container.style.fontSize = '10px';
      container.style.minWidth = '112px';
      container.style.padding = '6px 8px';
    } else {
      container.style.fontSize = '11px';
      container.style.minWidth = '132px';
      container.style.padding = '8px 10px';
    }
    return eff;
  }
  const _onResize = () => { _applyViewport(); };
  if (typeof window !== 'undefined' && window.addEventListener) {
    window.addEventListener('resize', _onResize);
  }

  function setVisible(on) {
    _visible = !!on;
    _applyViewport();
    container.style.display = _visible ? '' : 'none';
    container.setAttribute('aria-hidden', _visible ? 'false' : 'true');
    /* 重新打开时重置采样窗，避免把隐藏期间的帧数算成假 FPS */
    frameCount = 0;
    lastTime = performance.now();
    lastUpdate = 0;
    return _visible;
  }

  function isVisible() {
    return resolveStatsEffectiveVisibility({
      visible: _visible,
      viewportWidth: typeof window !== 'undefined' ? window.innerWidth : undefined,
    }).visible;
  }
  function viewportMode() { return _mode; }
  function toggle() { return setVisible(!_visible); }

  /**
   * 每帧调用（渲染之后）。隐藏时零开销返回。
   * @param {THREE.WebGLRenderer} renderer
   * @param {object} [perfState] getPerfState() 读数（档位行）
   */
  function update(renderer, perfState) {
    if (!_visible) return;
    frameCount++;
    const now = performance.now();
    if (now - lastUpdate < UPDATE_INTERVAL) return;

    const elapsed = now - lastTime;
    const fps = elapsed > 0 ? Math.round(frameCount * 1000 / elapsed) : 0;
    const ms = frameCount > 0 ? (elapsed / frameCount).toFixed(1) : '-';
    frameCount = 0;
    lastTime = now;
    lastUpdate = now;

    /* 暂停/上下文丢失时标陈旧：不拿暂停前的 FPS 冒充当前帧率 */
    const paused = !!(perfState && (perfState.renderPaused || perfState.contextLost));
    rows.fps.style.color = paused ? '#d29922'
      : fps >= 50 ? '#3fb950' : fps >= 30 ? '#d29922' : '#f85149';
    rows.fps.textContent = paused ? '暂停' : String(fps);
    rows.ms.textContent = paused ? '—' : String(ms);
    if (perfState && perfState.tier) {
      const base = perfState.tier === perfState.ceiling
        ? perfState.tier
        : `${perfState.tier}（上限 ${perfState.ceiling}）`;
      rows.tier.textContent = paused
        ? `${base}（${perfState.contextLost ? '上下文丢失' : '已暂停'}）` : base;
    }

    if (renderer && renderer.info) {
      const info = renderer.info;
      rows.draw.textContent = _formatNumber(info.render.calls);
      rows.tri.textContent = _formatNumber(info.render.triangles);
      rows.geo.textContent = _formatNumber(info.memory.geometries);
      rows.tex.textContent = _formatNumber(info.memory.textures);
    }
    rows.cache.textContent = String(getTextureCacheSize());
  }

  function dispose() {
    if (typeof window !== 'undefined' && window.removeEventListener) {
      window.removeEventListener('resize', _onResize);
    }
    _visible = false;
    container.setAttribute('aria-hidden', 'true');
    if (container.parentNode) container.parentNode.removeChild(container);
  }

  /** 挂到场景容器（absolute 锚定）；容器 static 时补 relative。 */
  function mount(parent) {
    if (!parent) return false;
    if (typeof window !== 'undefined' && window.getComputedStyle &&
        window.getComputedStyle(parent).position === 'static') {
      parent.style.position = 'relative';
    }
    parent.appendChild(container);
    _applyViewport();
    return true;
  }

  setVisible(visible);
  return { dom: container, update, dispose, setVisible, isVisible, toggle, viewportMode, mount };
}
