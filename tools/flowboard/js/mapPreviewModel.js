/**
 * mapPreviewModel.js — OSM 地图预览页纯逻辑（零 DOM / 零 THREE，可单测）
 *
 * F6-C1：meta 文案口径 / 路线回退判定 / 平移切换按键判定 / 错误人话
 * 从 mapPreview.js 的 DOM 胶水里拆出来，门禁 vis_map_preview 直接断言。
 */

/** 路线显示名：无 name 不出 undefined，回退到 id。 */
export function routeDisplayName(route) {
  if (!route) return '无选定路线';
  if (route.name) return String(route.name);
  if (route.id) return `路线 ${route.id}`;
  return '未命名路线';
}

/** 按请求 id 选路线；不存在回退首条并如实标记 fellBack。 */
export function pickRoute(routes, routeId) {
  const list = Array.isArray(routes) ? routes : [];
  const hit = list.find((item) => item && item.id === routeId);
  if (hit) return { route: hit, fellBack: false };
  if (list.length) return { route: list[0], fellBack: true };
  return { route: null, fellBack: false };
}

/**
 * HUD meta 文案。计数口径必须标注：道路/建筑总数来自地图数据，
 * 画面实际渲染数（走廊裁剪后）不同时另行报出，不混为一谈。
 * renderCounts = {roads, buildings}（toTopo 裁剪后），可为 null。
 */
export function mapMetaText({ route, routeId, fellBack, map, renderCounts }) {
  const roadCount = map && Array.isArray(map.roads) ? map.roads.length : 0;
  const buildingCount = map && Array.isArray(map.buildings) ? map.buildings.length : 0;
  const chain = route && Array.isArray(route.road_chain) ? route.road_chain.length : 0;
  let text = routeDisplayName(route)
    + (chain ? ` · 路线 ${chain} 段` : '')
    + ` · 道路 ${roadCount} 条 · 建筑 ${buildingCount} 栋（地图数据总量）`;
  if (renderCounts
      && (renderCounts.roads !== roadCount || renderCounts.buildings !== buildingCount)) {
    text += ` · 画面渲染 道路 ${renderCounts.roads} 条 / 建筑 ${renderCounts.buildings} 栋`;
  }
  if (fellBack && route) {
    text += ` · 请求路线 ${routeId} 不存在，已回退首条`;
  }
  return text;
}

/**
 * 平移/旋转切换按键判定：P / Space 切换，但
 *  - 按住不放的 repeat 不连切；
 *  - Ctrl/Cmd/Alt 组合（如 Ctrl+P 打印）不吞；
 *  - 输入框/下拉聚焦时不抢；Space 在按钮聚焦时是激活按钮，不抢。
 */
export function shouldTogglePan(event) {
  if (!event || event.repeat) return false;
  if (event.ctrlKey || event.metaKey || event.altKey) return false;
  const tag = event.targetTag;
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return false;
  if (event.key === 'p' || event.key === 'P') return true;
  if (event.key === ' ') return tag !== 'BUTTON';
  return false;
}

/** 地图加载错误 → 人话（英文 TypeError 不原样上屏）。 */
export function humanMapError(error, mapId) {
  const msg = error && error.message ? String(error.message) : '';
  if (/超时/.test(msg)) return msg;
  if (/HTTP \d+/.test(msg)) return `地图「${mapId}」加载失败（${msg}），请确认 flowmond 已启动后重试。`;
  if (error instanceof TypeError || /Cannot read|undefined|null/.test(msg)) {
    return `地图「${mapId}」数据不完整或格式异常，无法预览；请确认地图文件完整后重试。`;
  }
  if (msg && /[\u4e00-\u9fff]/.test(msg)) return msg;
  return `地图「${mapId}」加载失败，请确认 flowmond 已启动后重试。`;
}
