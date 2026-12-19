/**
 * StatsView.js — 性能监控面板（FPS / drawcall / triangle / 纹理缓存）
 *
 * 挂在 DOM 层（非 3D 场景），每帧读取 renderer.info 统计渲染指标。
 * D3 收敛：默认收起（不常驻右上角遮挡拓扑/详情），顶栏 FPS 钮或
 * P 键显式打开；展厅/地图预览页同样默认收起。
 * R1：打开态落在顶栏下方（定位在 style.css #stats-view，不遮 FPS 钮），
 * 面板 token 化中性配色（只有 FPS 数值带语义色，不再 debug 彩虹字）；
 * 隐藏时 update() 直接跳过，不写 DOM。
 */

import { getTextureCacheSize } from '../utils/CanvasTextureFactory.js';
import { UI } from '../theme/tokens.js';

const UPDATE_INTERVAL = 500;  // 每 500ms 更新一次显示（避免每帧 DOM 操作）

export function createStatsView() {
  const container = document.createElement('div');
  container.id = 'stats-view';
  container.setAttribute('role', 'status');
  container.setAttribute('aria-label', '渲染性能');
  // 定位/底色/边框在 style.css #stats-view（var(--*) token）；
  // 这里只保留默认收起，打开走 setVisible。
  container.style.display = 'none';

  const title = document.createElement('div');
  title.className = 'stats-title';
  title.textContent = '渲染性能';
  container.appendChild(title);

  const rows = {
    fps:   _createRow(container, 'FPS'),
    ms:    _createRow(container, 'ms'),
    draw:  _createRow(container, 'Draw'),
    tri:   _createRow(container, 'Tri'),
    geo:   _createRow(container, 'Geo'),
    tex:   _createRow(container, 'Tex'),
    cache: _createRow(container, 'Cache'),
  };

  let lastTime = performance.now();
  let frameCount = 0;
  let fps = 0;
  let lastUpdate = 0;
  let visible = false;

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
    if (n >= 1000000) return (n / 1000000).toFixed(1) + 'M';
    if (n >= 1000) return (n / 1000).toFixed(1) + 'K';
    return String(n);
  }

  /** 显式开关；打开时重置计数窗，避免隐藏期帧数摊出假 FPS。 */
  function setVisible(v) {
    visible = !!v;
    container.style.display = visible ? '' : 'none';
    if (visible) {
      frameCount = 0;
      lastTime = performance.now();
      lastUpdate = 0;
    }
    return visible;
  }
  function isVisible() { return visible; }

  /**
   * 每帧调用（在 renderer.render 之后）；隐藏时零 DOM 写直接返回。
   * @param {THREE.WebGLRenderer} renderer
   */
  function update(renderer) {
    if (!visible) return;
    frameCount++;
    const now = performance.now();
    if (now - lastUpdate < UPDATE_INTERVAL) return;

    fps = Math.round(frameCount * 1000 / (now - lastTime));
    const ms = ((now - lastTime) / frameCount).toFixed(1);
    frameCount = 0;
    lastTime = now;
    lastUpdate = now;

    // 只有 FPS 带语义色：绿 >=50，黄 >=30，红 <30；其余数值中性色。
    rows.fps.style.color = fps >= 50 ? UI.success : fps >= 30 ? UI.yellow : UI.danger;
    rows.fps.textContent = fps;
    rows.ms.textContent = ms;

    if (renderer && renderer.info) {
      const info = renderer.info;
      rows.draw.textContent = _formatNumber(info.render.calls);
      rows.tri.textContent = _formatNumber(info.render.triangles);
      /* Geo / Tex 是个数（three info.memory 计数器），不是字节，
       * 如实显示计数，泄漏排查看单调增长。 */
      rows.geo.textContent = _formatNumber(info.memory.geometries);
      rows.tex.textContent = _formatNumber(info.memory.textures);
    }
    rows.cache.textContent = getTextureCacheSize();
  }

  function dispose() {
    if (container.parentNode) container.parentNode.removeChild(container);
  }

  return { dom: container, update, dispose, setVisible, isVisible };
}
