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
 *   - 小窗（≤1100px）CSS 仍强制收起，避免遮挡 HUD（既有口径保留）。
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

export function createStatsView({ visible = false } = {}) {
  const container = document.createElement('div');
  container.id = 'stats-view';
  container.setAttribute('role', 'status');
  container.setAttribute('aria-label', '渲染性能面板');
  container.style.cssText = `
    position: fixed;
    top: 8px;
    right: 8px;
    z-index: 9999;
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

  function setVisible(on) {
    _visible = !!on;
    container.style.display = _visible ? '' : 'none';
    container.setAttribute('aria-hidden', _visible ? 'false' : 'true');
    /* 重新打开时重置采样窗，避免把隐藏期间的帧数算成假 FPS */
    frameCount = 0;
    lastTime = performance.now();
    lastUpdate = 0;
    return _visible;
  }

  function isVisible() { return _visible; }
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

    rows.fps.style.color = fps >= 50 ? '#3fb950' : fps >= 30 ? '#d29922' : '#f85149';
    rows.fps.textContent = String(fps);
    rows.ms.textContent = String(ms);
    if (perfState && perfState.tier) {
      rows.tier.textContent = perfState.tier === perfState.ceiling
        ? perfState.tier
        : `${perfState.tier}（上限 ${perfState.ceiling}）`;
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
    if (container.parentNode) container.parentNode.removeChild(container);
  }

  setVisible(visible);
  return { dom: container, update, dispose, setVisible, isVisible, toggle };
}
