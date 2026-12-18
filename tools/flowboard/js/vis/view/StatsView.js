/**
 * StatsView.js — 性能监控面板（FPS / drawcall / triangle / 纹理缓存）
 *
 * 挂在 DOM 层（非 3D 场景），每帧读取 renderer.info 统计渲染指标。
 * D3 收敛：默认收起（不常驻右上角遮挡拓扑/详情），顶栏 FPS 钮或
 * P 键显式打开；展厅/地图预览页同样默认收起。
 *
 * 使用方式：
 *   const stats = createStatsView();
 *   document.body.appendChild(stats.dom);
 *   // 每帧渲染循环中
 *   stats.update(renderer);
 *
 * 显示内容：
 *   FPS      — 帧率（绿色 >=50，黄色 >=30，红色 <30）
 *   ms       — 帧耗时
 *   Draw     — drawcall 数量
 *   Tri      — 三角形数量
 *   Geo      — geometry 内存占用
 *   Tex      — texture 内存占用（含 CanvasTextureFactory 缓存）
 *   Cache    — CanvasTextureFactory 缓存条目数
 */

import { getTextureCacheSize } from '../utils/CanvasTextureFactory.js';
import { UI, FONT } from '../theme/tokens.js';

const UPDATE_INTERVAL = 500;  // 每 500ms 更新一次显示（避免每帧 DOM 操作）

export function createStatsView() {
  const container = document.createElement('div');
  container.id = 'stats-view';
  container.style.cssText = `
    position: fixed;
    top: 8px;
    right: 8px;
    z-index: 9999;
    display: none;
    background: color-mix(in srgb, ${UI.black} 75%, transparent);
    color: ${UI.success};
    font-family: ${FONT.familyMono};
    font-size: ${FONT.xs};
    line-height: 1.4;
    padding: 8px 10px;
    border-radius: 4px;
    border: 1px solid color-mix(in srgb, ${UI.success} 30%, transparent);
    pointer-events: none;
    user-select: none;
    min-width: 120px;
  `;

  const rows = {
    fps:   _createRow(container, 'FPS', UI.success),
    ms:    _createRow(container, 'ms', UI.success),
    draw:  _createRow(container, 'Draw', UI.accentSoft),
    tri:   _createRow(container, 'Tri', UI.accentSoft),
    geo:   _createRow(container, 'Geo', UI.warnText),
    tex:   _createRow(container, 'Tex', UI.warnText),
    cache: _createRow(container, 'Cache', UI.violet),
  };

  let lastTime = performance.now();
  let frameCount = 0;
  let fps = 0;
  let lastUpdate = 0;

  function _createRow(parent, label, color) {
    const row = document.createElement('div');
    row.style.cssText = 'display:flex;justify-content:space-between;';
    const labelEl = document.createElement('span');
    labelEl.textContent = label;
    labelEl.style.color = UI.textDim;
    const valueEl = document.createElement('span');
    valueEl.style.color = color;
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

  /**
   * 每帧调用（在 renderer.render 之后）
   * @param {THREE.WebGLRenderer} renderer
   */
  function update(renderer) {
    frameCount++;
    const now = performance.now();

    // 每 500ms 更新一次 DOM
    if (now - lastUpdate < UPDATE_INTERVAL) return;

    fps = Math.round(frameCount * 1000 / (now - lastTime));
    const ms = ((now - lastTime) / frameCount).toFixed(1);
    frameCount = 0;
    lastTime = now;
    lastUpdate = now;

    // FPS 颜色：绿 >=50，黄 >=30，红 <30
    const fpsColor = fps >= 50 ? UI.success : fps >= 30 ? UI.yellow : UI.danger;
    rows.fps.style.color = fpsColor;
    rows.fps.textContent = fps;
    rows.ms.textContent = ms;

    if (renderer && renderer.info) {
      const info = renderer.info;
      rows.draw.textContent = _formatNumber(info.render.calls);
      rows.tri.textContent = _formatNumber(info.render.triangles);
      /* 🔴 Geo / Tex 显示的是**个数**，不是字节。
       * three 的 `info.memory.geometries` / `.textures` 是计数器（几何体数、纹理数），
       * 旧实现写 `_formatBytes(n * 1000)` 把它们乘 1000 再按 KB/MB 格式化 ——
       * 于是「215 个几何体」被显示成「Geo 215.0KB」，一个凭空捏造的内存读数。
       * 这里改为如实显示计数：泄漏排查（纹理缓存/几何体只增不减）看的正是这两个
       * 数字的单调增长，伪装成字节反而把判据盖掉了。 */
      rows.geo.textContent = _formatNumber(info.memory.geometries);
      rows.tex.textContent = _formatNumber(info.memory.textures);
    }

    rows.cache.textContent = getTextureCacheSize();
  }

  function dispose() {
    if (container.parentNode) {
      container.parentNode.removeChild(container);
    }
  }

  return { dom: container, update, dispose };
}
