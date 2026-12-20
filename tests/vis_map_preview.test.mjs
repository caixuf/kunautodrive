import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { ok, eq, done } from './test-utils.mjs';
import {
  pickRoute, mapMetaText, routeDisplayName, shouldTogglePan, humanMapError,
} from '../tools/flowboard/js/mapPreviewModel.js';

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const previewHtml = fs.readFileSync(
  path.join(repo, 'tools/flowboard/map_preview.html'), 'utf8');
const previewJs = fs.readFileSync(
  path.join(repo, 'tools/flowboard/js/mapPreview.js'), 'utf8');
const indexHtml = fs.readFileSync(
  path.join(repo, 'tools/flowboard/index.html'), 'utf8');
const appJs = fs.readFileSync(
  path.join(repo, 'tools/flowboard/js/app.js'), 'utf8');

console.log('=== isolated map preview contracts ===\n');

/* window.flowboard 命名空间切片：只在对象字面量范围内匹配实现，
 * 避免被 app.js 其它位置的同名属性误满足。 */
const flowboardNamespace = (() => {
  const start = appJs.indexOf('window.flowboard = {');
  if (start < 0) return '';
  let depth = 0;
  for (let i = appJs.indexOf('{', start); i < appJs.length; i++) {
    if (appJs[i] === '{') depth++;
    else if (appJs[i] === '}') {
      depth--;
      if (depth === 0) return appJs.slice(start, i + 1);
    }
  }
  return appJs.slice(start);
})();
const hasFlowboardImpl = (name) =>
  new RegExp('(?:^|[\\s{,])' + name + '\\s*:').test(flowboardNamespace);

ok('preview owns a real canvas',
  previewHtml.includes('<canvas id="scene3d-canvas"></canvas>'));
ok('preview initializes renderer with the canvas',
  previewJs.includes('init3DScene(canvas)'));
ok('preview never passes its container div as a canvas',
  !previewJs.includes("init3DScene(document.getElementById('scene3d'))"));
ok('preview installs THREE before loading view modules',
  previewJs.includes("import './bootstrap.js'"));
ok('preview does not override renderer software fallback',
  !previewJs.includes("setPerfTier('high')"));
ok('modal has a dedicated draggable panel and handle',
  indexHtml.includes('id="map-preview-panel"') &&
  indexHtml.includes('id="map-preview-handle"'));
ok('dragging uses pointer capture',
  appJs.includes('setPointerCapture') && appJs.includes("'pointermove'"));
/* 关闭按钮：页面上要有 data-act 意图，app.js 的 window.flowboard
 * 命名空间里也要有对应实现（否则按钮存在但点不动）。 */
ok('modal exposes a close control',
  indexHtml.includes('data-act="closeMapPreview"') &&
  hasFlowboardImpl('closeMapPreview'));
ok('preview includes extentFocus auto-framing for maps without route',
  previewJs.includes('function extentFocus') && previewJs.includes('extentFocus(edges)'));
ok('preview exports extentFocus',
  previewJs.includes('extentFocus }'));
ok('preview HUD has title/meta/legend info layer',
  previewHtml.includes('id="hud-title"') && previewHtml.includes('id="hud-meta"')
  && previewHtml.includes('id="legend"'));
ok('preview pan mode has a button, not only keyboard',
  previewHtml.includes('id="pan-toggle"') && previewJs.includes('panBtn'));
ok('preview stats overlay hidden by default with toggle (D3)',
  previewHtml.includes('id="stats-toggle"')
  && previewJs.includes("getElementById('stats-view')"));
ok('preview loading/error card has retry path',
  previewHtml.includes('id="msg-retry"') && previewJs.includes('msgRetry'));
ok('preview canvas touch-action none for drag smoothness',
  previewHtml.includes('touch-action: none'));

ok('preview zoom buttons for touch',
  previewHtml.includes('id="zoom-in"') && previewHtml.includes('id="zoom-out"')
  && previewJs.includes('WheelEvent'));
ok('preview route highlight + focus ring drawn (legend matches picture)',
  previewJs.includes('drawRouteHighlight') && previewJs.includes('RingGeometry')
  && previewHtml.includes('青色光带') && previewHtml.includes('橙色圆环'));
ok('preview fetch has timeout covering body', previewJs.includes('fetchJsonWithTimeout'));
ok('preview topology fetch has timeout + retry entry',
  previewJs.includes("'/api/topology'") && previewJs.includes('topologyError')
  && previewJs.includes('地图已显示') && previewJs.includes('实时位置'));
ok('preview route ribbon uses route elevation z',
  previewJs.includes('z + 0.55') && previewJs.includes('focusZ + 0.7'));
ok('preview retry rewires once (no reload)',
  !previewJs.includes('location.reload') && previewJs.includes('boot._wired'));

// ── 行为化纯函数断言（F6-C1 R1）──
{
  const routes = [{ id: 'main', name: 'SUMO 主线', road_chain: [1, 2, 3] }, { id: 'alt', road_chain: [4] }];
  eq('pickRoute 命中不回退', pickRoute(routes, 'alt').fellBack, false);
  eq('pickRoute 不存在回退首条', pickRoute(routes, 'nope').route.id, 'main');
  eq('pickRoute 回退标记', pickRoute(routes, 'nope').fellBack, true);
  eq('pickRoute 空表 route=null', pickRoute([], 'main').route, null);
  eq('route 无 name 用 id 不出 undefined', routeDisplayName({ id: 'alt' }), '路线 alt');
  const meta = mapMetaText({
    route: routes[0], routeId: 'nope', fellBack: true,
    map: { roads: new Array(2738), buildings: new Array(564) },
    renderCounts: { roads: 900, buildings: 300 },
  });
  ok('meta 标注地图总量口径', meta.includes('地图里有 2738 条道路、564 栋建筑'));
  ok('meta 标注画面显示数', meta.includes('画面中显示 900 条道路、300 栋建筑'));
  ok('meta 路线名去黑话去重复段数',
    routeDisplayName({ name: 'SUMO 主线（最长几何连接真实道路链，47 段）' }) === '主线路线'
    && !meta.includes('SUMO'));
  const meta47 = mapMetaText({
    route: { id: 'main', name: 'SUMO 主线（最长几何连接真实道路链，47 段）',
             road_chain: new Array(47) },
    routeId: 'main', fellBack: false,
    map: { roads: [1], buildings: [] }, renderCounts: null,
  });
  eq('meta 段数只报一次', (meta47.match(/47 段/g) || []).length, 1);
  ok('meta 回退明示', meta.includes('请求路线 nope 不存在，已回退首条'));
  const metaSame = mapMetaText({
    route: { id: 'x' }, routeId: 'x', fellBack: false,
    map: { roads: [1, 2], buildings: [] }, renderCounts: { roads: 2, buildings: 0 },
  });
  ok('meta 显示数一致时不重复报', !metaSame.includes('画面中显示') && !metaSame.includes('undefined'));
  ok('P 切换平移', shouldTogglePan({ key: 'p', targetTag: 'BODY' }));
  ok('Space 切换平移', shouldTogglePan({ key: ' ', targetTag: 'BODY' }));
  ok('repeat 不连切', !shouldTogglePan({ key: 'p', repeat: true, targetTag: 'BODY' }));
  ok('Ctrl+P 不吞', !shouldTogglePan({ key: 'p', ctrlKey: true, targetTag: 'BODY' }));
  ok('Cmd+P 不吞', !shouldTogglePan({ key: 'p', metaKey: true, targetTag: 'BODY' }));
  ok('Space 在按钮聚焦不抢激活', !shouldTogglePan({ key: ' ', targetTag: 'BUTTON' }));
  ok('输入框聚焦不抢', !shouldTogglePan({ key: 'p', targetTag: 'INPUT' }));
  const typeErr = humanMapError(new TypeError("Cannot read properties of undefined (reading 'roads')"), 'city_ring');
  ok('英文 TypeError 不原样上屏', !typeErr.includes('Cannot read') && typeErr.includes('city_ring'));
  ok('超时错误透传人话', humanMapError(new Error('地图接口超时（45s 未响应），可重试'), 'x').includes('超时'));
  ok('Failed to fetch 转人话不误报数据格式',
    humanMapError(new TypeError('Failed to fetch'), 'city_ring').includes('连不上地图服务'));
  const nested = humanMapError(
    new Error('地图加载失败（HTTP 500，请确认 flowmond 已启动）'), 'city_ring');
  ok('失败文案不嵌套重复',
    (nested.match(/加载失败/g) || []).length === 1 && nested.includes('HTTP 500'));
}

done();
