/**
 * StatsView.js — 性能监控面板（FPS / drawcall / triangle / 纹理缓存）
 *
 * 挂在 DOM 层（非 3D 场景），每帧读取 renderer.info 统计渲染指标。
 * D3 清零（render）：默认不常驻、默认隐藏；仅 ?stats=1 或用户此前
 * 显式打开过（localStorage 'kun.statsView'='1'，三页共用）才显示。
 * 开关入口：顶栏 FPS 钮（data-stats-toggle）/ 展厅与地图预览「性能」
 * 按钮 / P 键；按钮 aria-pressed 与面板状态同步。隐藏时 update()
 * 直接返回，零 DOM 写入。
 * R6 内联槽位（observe）：观察页横排内联读数挂进场景状态行布局
 * 槽位，与控件同排分配空间、永不遮挡图层条；无槽位页（展厅/地图
 * 预览）锚定场景容器 absolute 左上。小窗（≤1100px）紧凑形态，
 * 不再 CSS 强制隐藏（aria/isVisible 与实际可见一致）。
 * 定位/配色在 style.css #stats-view（var(--*) token），只有 FPS
 * 数值带语义色。显示 FPS / ms / 档位（含 PHM 自动调档标注）/
 * Draw / Tri / Geo / Tex / Cache（Geo/Tex 是计数不是字节）。
 */

import { getTextureCacheSize } from '../utils/CanvasTextureFactory.js';
import { UI } from '../theme/tokens.js';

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
export function statsPlacement(mode, anchored, inline = false) {
  if (inline) {
    return { position: 'static', top: 'auto', left: 'auto', right: 'auto', bottom: 'auto' };
  }
  if (!anchored) {
    return { position: 'fixed', top: '8px', left: 'auto', right: '8px', bottom: 'auto' };
  }
  return {
    position: 'absolute',
    top: mode === 'compact' ? '92px' : '96px',
    left: '10px', right: 'auto', bottom: 'auto',
  };
}

export function createStatsView({ visible = false, anchor: anchorArg = null } = {}) {
  let anchor = anchorArg;
  const container = document.createElement('div');
  container.id = 'stats-view';
  container.setAttribute('role', 'status');
  container.setAttribute('aria-label', '渲染性能');
  // 横排内联 pill 样式在 style.css #stats-view；默认收起，
  // 打开走 setVisible（display 回到 CSS 的 inline-flex）。
  container.style.display = 'none';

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
    row.className = 'stats-row';
    const labelEl = document.createElement('span');
    labelEl.className = 'stats-label';
    labelEl.textContent = label;
    const valueEl = document.createElement('span');
    valueEl.className = 'stats-value';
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
    const inline = !!(anchor && container.parentNode === anchor &&
      anchor.classList && anchor.classList.contains('scene-status-row'));
    const anchored = !!(anchor && container.parentNode === anchor);
    const place = statsPlacement(_mode, anchored, inline);
    container.style.position = place.position;
    container.style.top = place.top;
    container.style.left = place.left;
    container.style.right = place.right;
    container.style.bottom = place.bottom;
    container.dataset.anchored = inline ? 'inline' : anchored ? 'scene' : 'viewport';
    if (!inline) {
      // 浮层形态（展厅/地图预览）才需要面板尺寸；内联 pill 尺寸走 CSS
      container.style.fontSize = eff.compact ? '10px' : '11px';
      container.style.minWidth = eff.compact ? '112px' : '132px';
      container.style.padding = eff.compact ? '6px 8px' : '8px 10px';
    } else {
      container.style.fontSize = '';
      container.style.minWidth = '';
      container.style.padding = '';
    }
    return eff;
  }
  const _onResize = () => { _applyViewport(); };
  if (typeof window !== 'undefined' && window.addEventListener) {
    window.addEventListener('resize', _onResize);
  }

  /** 显式开关；打开时重置计数窗，避免隐藏期帧数摊出假 FPS。 */
  function setVisible(on) {
    _visible = !!on;
    _applyViewport();
    container.style.display = _visible ? '' : 'none';
    container.setAttribute('aria-hidden', _visible ? 'false' : 'true');
    if (_visible) {
      frameCount = 0;
      lastTime = performance.now();
      lastUpdate = 0;
    }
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

    /* 暂停/上下文丢失时标陈旧（render）：不拿暂停前的 FPS 冒充当前帧率；
     * 只有 FPS 带语义色，其余数值中性色（token 单源）。 */
    const paused = !!(perfState && (perfState.renderPaused || perfState.contextLost));
    rows.fps.style.color = paused ? UI.warn
      : fps >= 50 ? UI.success : fps >= 30 ? UI.yellow : UI.danger;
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
      /* Geo / Tex 是个数（three info.memory 计数器），不是字节，
       * 如实显示计数，泄漏排查看单调增长。 */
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

  /** 挂到父容器：状态行槽位走内联 pill，场景容器走 absolute 锚定。 */
  function mount(parent) {
    if (!parent) return false;
    anchor = parent;
    if (typeof window !== 'undefined' && window.getComputedStyle &&
        window.getComputedStyle(parent).position === 'static' &&
        !(parent.classList && parent.classList.contains('scene-status-row'))) {
      parent.style.position = 'relative';
    }
    parent.appendChild(container);
    _applyViewport();
    container.style.display = _visible ? '' : 'none';
    return true;
  }

  setVisible(visible);
  return { dom: container, update, dispose, setVisible, isVisible, toggle, viewportMode, mount };
}
