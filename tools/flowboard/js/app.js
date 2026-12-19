// ═══════════════════════════════════════════════════════════════
// FlowBoard — Entry Point ES Module
// ═══════════════════════════════════════════════════════════════
// Imports from sub-modules
import { init3DScene, resize3D, update3D, sceneReady, scene3d, setTopoData as setTopoData3D, setDebugCam, setCameraMode as setVisCameraMode, getCameraMode as getVisCameraMode, resetCamera, resetMapView, closeNPCDetail, setPerfTier, getPerfTier, getPerfTierSource, isSoftwareRendererActive, togglePerfOverlay, toggleMinimap, setRenderPaused, setLaneDiagVisible, setUserEnvironment } from './vis/main.js';
import { initCharts, updateCharts, onChartTopicChange, onChartRangeChange, setTopoData as setTopoDataChart } from './charts.js';
import { safeCall, reportDiag, clearDiag, _auditSceneMaterials } from './utils.js';
import { updateDeadReckon, _dr, initDeadReckon, tickDeadReckon } from './vis/core/DeadReckon.js';
import { selectCurrentMotionSegment } from './vis/math/Trajectory.js';
import { mapToRoadNetwork } from './showcase/sceneAdapter.js';
import { toTopo } from './mapPreview.js';
import { computeDrivingStatus } from './vis/hud/DrivingStatus.js';
import { buildHmiState } from './vis/hud/HmiModel.js';
import { initHmiPanel, updateHmiPanel } from './vis/hud/HmiPanel.js';
import { createFreshnessTracker, extractFreshnessSample, formatDataAge, freshnessReasonText } from './freshness.js';
import { aggregateLinks, layoutTopology, edgePath, statusColor, stageMeta, topoSignature, endpointRole as endpointRoleFromCaps, TOPO_LABEL_X, TOPO_COUNT_RIGHT, exportBannerLayout } from './topology.js';
import {
  CAMERA_LABELS, normalizeCameraMode, sceneViewForCamera, cameraForSceneView,
  normalizePerfTier, perfTierStatusText, normalizeEnvironment,
  VIS_LAYERS, VIS_LAYER_LABELS, normalizeVisLayer, normalizePerceptionMode,
  PERCEPTION_MODE_LABELS, minimapLabelText, minimapLabelParts,
  normalizeIncidentTrace,
  incidentEventPct, filterIncidentEvents, incidentAxisLabel, incidentAxisLabels,
  incidentEventTimeLabel, incidentVerdictText, readbackLayerState,
  readbackPerceptionState,
  perfTierRestoreDecision, createSeqGuard, strictNum,
  applyCameraButtons, applyLayerButtons, syncPerfSelect,
  evaluateLaneDiag, evaluateGameHud, gameEntryGate, shouldReleaseGameOn,
  resolveShortcut, freshnessPrefix, envReadbackDecision, nextPerceptionMode,
  gameLinkDecision, releaseRetryDelayMs, GAME_CONTROL_TIMEOUT_MS,
  fetchWithTimeout, fetchJsonWithTimeout, INCIDENT_TRACE_TIMEOUT_MS,
  ENV_SUBMIT_TIMEOUT_MS, ENV_READBACK_TIMEOUT_MS,
  envSubmitTimeoutDecision,
} from './observe.js';

var userEnv = { lighting: null, weather: null, visibility_m: null };
try {
  userEnv.lighting = localStorage.getItem('flowboard_user_lighting') || null;
  userEnv.weather = localStorage.getItem('flowboard_user_weather') || null;
  var _savedVis = localStorage.getItem('flowboard_user_visibility');
  if (_savedVis) userEnv.visibility_m = strictNum(_savedVis);
  // 存量非法整对校验清存量（R2 P1）：半对/非法不许恢复出怪状态
  if ((userEnv.lighting || userEnv.weather) &&
      !normalizeEnvironment(userEnv.lighting, userEnv.weather)) {
    userEnv = { lighting: null, weather: null, visibility_m: null };
    localStorage.removeItem('flowboard_user_lighting');
    localStorage.removeItem('flowboard_user_weather');
    localStorage.removeItem('flowboard_user_visibility');
  }
} catch (_) {}

function setText(id, val) {
  var el = document.getElementById(id);
  if (el) el.textContent = val;
}

/* 后端字符串拼 innerHTML 前统一转义（节点名/描述/话题名可含引号与
 * <img onerror> 类载荷，G9）；能用 textContent 的地方优先 textContent。 */
function escapeHtml(v) {
  return String(v == null ? '' : v)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

/* ═══════════════════════════════════════════════════════════════
 * F1 观察页四组件 UI 同步层（判读在 observe.js，这里只同步 DOM）
 * 相机/视图/图层/感知源/画质的「当前态」只从这一处写按钮状态：
 * 先让真实渲染层切换，再按读回/校验结果标 active + aria-pressed，
 * 不许按钮先亮、画面没切（假切换）。
 * ═══════════════════════════════════════════════════════════════ */
var _cameraMode = null;   // 未经 vis 读回确认前未知，不预亮按钮
var _last3dCamera = 'chase';
var _prePreviewCamera = null;
var _preGameCamera = null;

/* 状态行双槽（R2 M1）：常驻徽标（画质降档/环境提交）与瞬时状态
 * 分离，固定占位行不跳动、不互相覆盖、长文案不 ellipsis 截结论。 */
/* 用户动作 POST/读回统一超时（R7，R8 扩到 body）：挂起连接不许
 * 让徽标/按钮永停 pending，响应头到、body 挂同样超时。超时与
 * 取代（AbortError）分开判读见 observe.fetchWithTimeout；
 * 读 JSON 的调用方走 fetchJsonTimeout，不许拿到响应后再裸等
 * r.json()。 */
function fetchTimeout(url, options, timeoutMs) {
  return fetchWithTimeout(function (u, o) { return fetch(u, o); },
    url, options, timeoutMs);
}
function fetchJsonTimeout(url, options, timeoutMs) {
  return fetchJsonWithTimeout(function (u, o) { return fetch(u, o); },
    url, options, timeoutMs);
}
var _perfBadge = { text: '', tone: '' };
var _envBadge = { text: '', tone: '' };
function _renderSceneBadges() {
  var el = document.getElementById('scene-persist-badge');
  if (!el) return;
  var parts = [];
  if (_perfBadge.text) parts.push(_perfBadge.text);
  if (_envBadge.text) parts.push(_envBadge.text);
  el.textContent = parts.join(' · ');
  el.title = el.textContent;
  el.className = 'scene-persist-badge' +
    ((_perfBadge.tone === 'warn' || _envBadge.tone === 'warn')
      ? ' tone-warn' : '');
}
function _setSceneStatus(text, tone) {
  var el = document.getElementById('scene-view-status');
  if (!el) return;
  el.textContent = text || '';
  el.className = 'scene-view-status' + (tone ? ' tone-' + tone : '');
  el.title = text || '';
}

function _syncCameraButtons() {
  applyCameraButtons(document, _cameraMode);
}

/** 相机切换单入口：按钮/键盘/预览/接管全走这里，视图分段随之同步。 */
function applyCameraMode(mode, opts) {
  opts = opts || {};
  var m = normalizeCameraMode(mode);
  if (!m) {
    if (!opts.silent) toast('未知相机模式：' + mode);
    _syncCameraButtons();
    return false;
  }
  if (typeof gameMode !== 'undefined' && gameMode && !opts.internal) {
    toast('接管中不可切相机（Esc 退出接管）');
    _setSceneStatus('接管中不可切相机（Esc 退出接管）', 'warn');
    _syncCameraButtons();
    return false;
  }
  // 先切真实渲染层并读回，失败不亮按钮不报成功（R2 M3 假成功硬伤）
  var actual = null;
  try { actual = setVisCameraMode(m); } catch (e) { reportDiag('camera', e); }
  if (actual !== m) {
    if (!opts.silent) {
      toast('3D 场景未就绪，相机未切换');
      _setSceneStatus('相机切换未生效：3D 场景未就绪', 'warn');
    }
    _syncCameraButtons();
    return false;
  }
  _cameraMode = m;
  if (m !== 'bev' && !opts.internal) _last3dCamera = m;
  _syncCameraButtons();
  if (!opts.silent) {
    _setSceneStatus('相机：' + CAMERA_LABELS[m] +
      (m === 'bev' ? '（正交鸟瞰，车头朝上）' : ''), 'ok');
  }
  return true;
}

function switchSceneView(view) {
  var cam = cameraForSceneView(view, _last3dCamera);
  if (!cam) { toast('未知场景视图：' + view); _syncCameraButtons(); return; }
  applyCameraMode(cam);
}

/** 图层按钮按渲染层读回值同步；未就绪显未知态，不默认全开/Diff。 */
function _syncLayerButtons() {
  applyLayerButtons(document, window.visApp);
}

function toggleVisLayer(layer, btn) {
  var key = normalizeVisLayer(layer);
  if (!key) { toast('未知图层：' + layer); return; }
  var cur = readbackLayerState(window.visApp, key);
  if (!cur.known || !window.visApp ||
      typeof window.visApp.setLayerVisibility !== 'function') {
    toast('3D 图层层未就绪，' + VIS_LAYER_LABELS[key] + '未切换');
    _setSceneStatus(VIS_LAYER_LABELS[key] + '图层切换未生效：3D 未就绪', 'warn');
    _syncLayerButtons();
    return;
  }
  var actual = null;
  try {
    window.visApp.setLayerVisibility(key, !cur.on);
    actual = readbackLayerState(window.visApp, key);
  } catch (e) { reportDiag('layer', e); }
  _syncLayerButtons();
  if (!actual || !actual.known || actual.on === cur.on) {
    toast(VIS_LAYER_LABELS[key] + '图层切换未生效');
    _setSceneStatus(VIS_LAYER_LABELS[key] + '图层切换未生效', 'warn');
  } else {
    _setSceneStatus(VIS_LAYER_LABELS[key] + '图层：' + (actual.on ? '开' : '关'), 'ok');
  }
}

function setPerceptionModeUI(mode) {
  var m = normalizePerceptionMode(mode);
  if (!m) { toast('未知感知源：' + mode); _syncLayerButtons(); return; }
  if (!window.visApp || typeof window.visApp.setPerceptionMode !== 'function' ||
      typeof window.visApp.getPerceptionMode !== 'function') {
    toast('3D 感知层未就绪，感知源未切换');
    _setSceneStatus('感知源切换未生效：3D 未就绪', 'warn');
    _syncLayerButtons();
    return;
  }
  var actual = null;
  try {
    window.visApp.setPerceptionMode(m);
    actual = readbackPerceptionState(window.visApp);
  } catch (e) { reportDiag('perception', e); }
  _syncLayerButtons();
  if (!actual || !actual.known || actual.mode !== m) {
    // 明示未生效，不许状态行显示请求值与按钮矛盾（R2 读回残余）
    toast('感知源切换未生效');
    _setSceneStatus('感知源切换未生效（当前：' +
      (actual && actual.known ? PERCEPTION_MODE_LABELS[actual.mode] : '未知') + '）', 'warn');
    return;
  }
  _setSceneStatus('感知源：' + PERCEPTION_MODE_LABELS[actual.mode], 'ok');
}

/** 画质档 UI 同步：手动选档与 PHM 自动降档/软件渲染启动都走这里，
 *  下拉框永远显示真实档位；自动降档不覆盖用户保存的偏好。 */
function _syncPerfTierUI(tier, source, badgeText) {
  var badge = syncPerfSelect(document, tier, source, badgeText);
  if (!badge) return;
  _perfBadge = badge;
  _renderSceneBadges();
}

window.addEventListener('flowboard:perf-tier', function (e) {
  var d = (e && e.detail) || {};
  _syncPerfTierUI(d.tier, d.source);
});

/** init3DScene 后把工具栏/图层/小地图/车道诊断与真实渲染态对齐。 */
function syncObserveControls() {
  // 相机从 rig 读回对齐；读不到保持未知不预亮
  var rigMode = null;
  try { rigMode = getVisCameraMode(); } catch (_) {}
  if (normalizeCameraMode(rigMode)) {
    _cameraMode = rigMode;
    if (rigMode !== 'bev') _last3dCamera = rigMode;
  }
  _syncCameraButtons();
  _syncLayerButtons();
  // 保留真实来源（software/phm），不改写 manual 抹掉降档原因（R2 M1）
  _syncPerfTierUI(getPerfTier(), getPerfTierSource());
  if (typeof laneDiagOn !== 'undefined' && laneDiagOn) setLaneDiagVisible(true);
  _renderMinimapLabel(
    (_freshnessResult && _freshnessResult.state) || 'unknown');
}

/** 小地图标签渲染（R6）：后缀（最后已知等）放 nowrap span 整体
 *  换行，不许孤字断行（最后已/知）；base 与后缀分开判读。 */
function _renderMinimapLabel(state) {
  var label = document.getElementById('minimap-label');
  if (!label) return;
  var parts = minimapLabelParts(state);
  label.textContent = '';
  label.appendChild(document.createTextNode(parts.base));
  if (parts.suffix) {
    label.appendChild(document.createTextNode(' · '));
    var suffix = document.createElement('span');
    suffix.className = 'minimap-label-suffix';
    suffix.textContent = parts.suffix;
    label.appendChild(suffix);
  }
}

const MAP_ROUTES = {
  osm_munich: [
    { id: 'main', name: '主线（Lerchenauer Straße 1.8km 连续干道）', scenario: 'scenarios/osm_munich.json' },
  ],
  city_ring: [
    { id: 'main', name: '主线（地面→匝道→高架→返回）', scenario: 'scenarios/city_ring_map.json' },
    { id: 'on_ramp', name: '上匝道（草稿）', scenario: 'scenarios/city_ring_map.json', draft: true },
    { id: 'off_ramp', name: '下匝道（草稿）', scenario: 'scenarios/city_ring_map.json', draft: true },
    { id: 'viaduct', name: '高架（草稿）', scenario: 'scenarios/city_ring_map.json', draft: true },
  ],
  city_center: [
    { id: 'central_crossing', name: '中央大道→金融街（未验证）', scenario: '', draft: true },
    { id: 'riverside', name: '中央大道→滨江路（未验证）', scenario: '', draft: true },
    { id: 'underpass', name: '下穿道路（未验证）', scenario: '', draft: true },
  ],
};
const MAP_ROUTE_CACHE = {};

/* ── 独立地图路网覆盖（可视化与仿真解耦，方案 B）──
 * 主仪表盘加载 maps/<id>/map.json 生成 road_network，可覆盖 metrics.scene 里
 * 的仿真路网，让"路网"也脱离仿真（实体由 perception_entities 提供）。
 * mapToRoadNetwork 是 sceneAdapter 的纯函数（有 vis_maptoroad.test.mjs 门禁）。
 * 启用：URL ?map=<id>&route=<id>，或 UI 选择地图后点"独立地图"。 */
const INDEPENDENT_MAP_CACHE = {};   // mapId -> { map, roadNetwork, routeId }
let _independentMapActive = false;
let _previewActive = false;

async function loadIndependentMap(mapId, routeId) {
  if (!mapId) return false;
  const key = mapId + ':' + (routeId || '');
  if (INDEPENDENT_MAP_CACHE[key]) {
    _independentMapActive = true;
    return true;
  }
  try {
    var res = await fetchJsonTimeout('/api/map/preview', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({map: mapId}),
      cache: 'no-store',
    }, 20000);
    var response = res.response;
    var result = res.data;
    if (!response.ok || !result || !result.ok || !result.map) throw new Error('map load failed');
    INDEPENDENT_MAP_CACHE[key] = {
      map: result.map,
      roadNetwork: mapToRoadNetwork(result.map),
      routeId: routeId || null,
    };
    _independentMapActive = true;
    return true;
  } catch (error) {
    console.warn('[independent-map] load failed:', error && error.message);
    _independentMapActive = false;
    return false;
  }
}

/** 若独立地图模式激活，用独立 map 路网覆盖 topoData 的 scene.road_network。
 * 幂等：每帧调用安全。返回是否发生了覆盖。 */
function applyIndependentRoadNetwork(topo) {
  if (!_independentMapActive) return false;
  const cached = Object.values(INDEPENDENT_MAP_CACHE)[0];
  if (!cached || !cached.roadNetwork) return false;
  const scene = topo && topo.metrics && topo.metrics.scene;
  if (!scene) return false;
  scene.road_network = cached.roadNetwork;
  scene.source = 'perception';   // 独立地图模式下实体来自感知输出
  return true;
}

async function fetchMapRoutes(mapId) {
  if (MAP_ROUTE_CACHE[mapId]) return MAP_ROUTE_CACHE[mapId];
  try {
    var res = await fetchJsonTimeout('/api/map/routes', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({map: mapId}),
      cache: 'no-store',
    }, 20000);
    if (!res.response.ok) {
      // 兼容旧服务：回退至 /api/map/preview
      res = await fetchJsonTimeout('/api/map/preview', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({map: mapId}),
        cache: 'no-store',
      }, 20000);
    }
    var response = res.response;
    var result = res.data;
    var apiRoutes = result && result.routes && Array.isArray(result.routes.routes)
      ? result.routes.routes
      : null;
    if (!response.ok || !result || !result.ok || !apiRoutes) throw new Error(result && result.error ? result.error : 'route metadata unavailable');
    MAP_ROUTE_CACHE[mapId] = apiRoutes.map(function (item) {
      return {
        id: item.id,
        name: item.name || item.id,
        scenario: (item.draft !== true && item.validated !== false)
          ? (mapId === 'city_ring' ? 'scenarios/city_ring_map.json' : 'scenarios/' + mapId + '.json')
          : '',
        draft: item.draft === true || item.validated === false,
      };
    });
    return MAP_ROUTE_CACHE[mapId];
  } catch (_) {
    return MAP_ROUTES[mapId] || [];
  }
}

async function refreshRouteChoices() {
  var map = document.getElementById('map-choice');
  var routes = document.getElementById('route-choice');
  if (!map || !routes) return;
  routes.innerHTML = '<option value="">加载路线中…</option>';
  var items = await fetchMapRoutes(map.value);
  routes.innerHTML = items.map(function (item) {
    return '<option value="' + item.id + '">' + item.name + '</option>';
  }).join('');
  onRouteChoiceChange();
}

function onMapChoiceChange() {
  refreshRouteChoices();
}

function onRouteChoiceChange() {
  var map = document.getElementById('map-choice');
  var route = document.getElementById('route-choice');
  var help = document.getElementById('route-help');
  if (!map || !route || !help) return;
  var items = MAP_ROUTE_CACHE[map.value] || MAP_ROUTES[map.value] || [];
  var item = items.find(function (entry) {
    return entry.id === route.value;
  });
  help.textContent = item && item.draft
    ? '该路线仍是草稿，暂不允许启动仿真。'
    : '可运行：' + (item ? item.scenario : '');
}

async function runSelectedRoute() {
  var map = document.getElementById('map-choice');
  var route = document.getElementById('route-choice');
  var items = map ? (MAP_ROUTE_CACHE[map.value] || MAP_ROUTES[map.value] || []) : [];
  var item = map && route && items.find(function (entry) {
    return entry.id === route.value;
  });
  if (!item || item.draft || !item.scenario) {
    toast('该路线尚未通过闭环验证');
    return;
  }
  try {
    var res = await fetchJsonTimeout(serverUrl + '/api/sim/run', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({ route: item.id, map: map.value })
    }, 20000);
    var response = res.response;
    var result = res.data;
    if (!response.ok || !result || !result.ok) {
      toast((result && result.error) || '仿真启动失败');
      return;
    }
    toast('已启动路线：' + item.name + ' (PID ' + result.pid + ')');
  } catch (error) {
    toast(error && error.name === 'TimeoutError'
      ? '仿真启动未确认（请求超时），请查仿真状态' : '仿真启动接口离线');
    reportDiag('sim-run', error);
  }
}

async function previewSelectedRoute() {
  var map = document.getElementById('map-choice');
  var route = document.getElementById('route-choice');
  if (!map || !route) return;
  var mapId = map.value;
  var routeId = route.value;
  toast('正在主视口载入 ' + mapId + ' 地图…');
  try {
    var res = await fetchJsonTimeout('/api/map/preview', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({map: mapId}),
      cache: 'no-store',
    }, 20000);
    var response = res.response;
    var result = res.data;
    if (!response.ok || !result || !result.ok || !result.map) throw new Error(result && result.error ? result.error : 'map load failed');
    var topoData = toTopo(result.map, result.routes ? result.routes.routes : [], routeId);
    _previewActive = true;
    update3D(topoData);
    _prePreviewCamera = _cameraMode;
    applyCameraMode('orbit');
    resetMapView();
    var banner = document.getElementById('scene3d-preview-banner');
    var title = document.getElementById('scene3d-preview-title');
    if (banner) {
      if (title) title.textContent = '🗺️ 正在预览：' + mapId + ' · ' + (routeId || 'main');
      banner.style.display = 'flex';
    }
    toast('已直接在主 3D 视口载入：' + mapId + ' · ' + (routeId || 'main'));
  } catch (err) {
    console.warn('Direct 3D map load failed, fallback to modal:', err);
    var modal = document.getElementById('map-preview-modal');
    var frame = document.getElementById('map-preview-frame');
    if (modal && frame) {
      setRenderPaused(true);
      modal.style.display = 'block';
      frame.src = '/tools/flowboard/map_preview.html?map=' +
        encodeURIComponent(map.value) + '&route=' + encodeURIComponent(route.value) +
        '&v=20260812isolated2';
    }
  }
}

function exitMapPreview() {
  if (!_previewActive) return;
  _previewActive = false;
  var banner = document.getElementById('scene3d-preview-banner');
  if (banner) banner.style.display = 'none';
  applyCameraMode(_prePreviewCamera || 'chase');
  _prePreviewCamera = null;
  resetCamera();
  toast('已退出地图预览，返回实时态势');
}

function closeMapPreview() {
  exitMapPreview();
  var modal = document.getElementById('map-preview-modal');
  var frame = document.getElementById('map-preview-frame');
  if (frame) frame.src = 'about:blank';
  if (modal) modal.style.display = 'none';
  setRenderPaused(false);
}

function initMapPreviewDrag() {
  var panel = document.getElementById('map-preview-panel');
  var handle = document.getElementById('map-preview-handle');
  if (!panel || !handle || handle.dataset.dragReady) return;
  handle.dataset.dragReady = 'true';
  var drag = null;
  handle.addEventListener('pointerdown', function (event) {
    if (event.target.closest('button')) return;
    var rect = panel.getBoundingClientRect();
    drag = {dx: event.clientX - rect.left, dy: event.clientY - rect.top};
    panel.style.left = rect.left + 'px';
    panel.style.top = rect.top + 'px';
    panel.style.right = 'auto';
    handle.setPointerCapture(event.pointerId);
  });
  handle.addEventListener('pointermove', function (event) {
    if (!drag) return;
    var maxX = Math.max(0, window.innerWidth - panel.offsetWidth);
    var maxY = Math.max(0, window.innerHeight - panel.offsetHeight);
    panel.style.left = Math.max(0, Math.min(maxX, event.clientX - drag.dx)) + 'px';
    panel.style.top = Math.max(0, Math.min(maxY, event.clientY - drag.dy)) + 'px';
  });
  function stopDrag() { drag = null; }
  handle.addEventListener('pointerup', stopDrag);
  handle.addEventListener('pointercancel', stopDrag);
}

/* 预览窗口边缘拖拽缩放（保持固定宽高比）。
 * 从右下角手柄拖动，宽度跟随鼠标、高度按 data-ratio 同步，保证地图不拉伸。 */
function initMapPreviewResize() {
  var panel = document.getElementById('map-preview-panel');
  var handle = document.getElementById('map-preview-resize');
  if (!panel || !handle || handle.dataset.resizeReady) return;
  handle.dataset.resizeReady = 'true';
  var ratio = parseFloat(panel.getAttribute('data-ratio')) || 1.565;
  var MIN_W = 420, MAX_W = window.innerWidth - 60;
  var drag = null;
  handle.addEventListener('pointerdown', function (event) {
    drag = {
      startX: event.clientX,
      startW: panel.offsetWidth,
      startH: panel.offsetHeight,
    };
    handle.setPointerCapture(event.pointerId);
    event.preventDefault();
  });
  handle.addEventListener('pointermove', function (event) {
    if (!drag) return;
    var newW = Math.max(MIN_W, Math.min(MAX_W, drag.startW + (event.clientX - drag.startX)));
    var newH = newW / ratio;
    // 高度不超视口，超了按高度回算宽度
    var maxH = window.innerHeight - 40;
    if (newH > maxH) { newH = maxH; newW = newH * ratio; }
    var maxX = Math.max(0, window.innerWidth - newW);
    var maxY = Math.max(0, window.innerHeight - newH);
    var left = Math.min(parseFloat(panel.style.left || window.innerWidth - newW), maxX);
    var top = Math.min(parseFloat(panel.style.top || 18), maxY);
    panel.style.width = newW + 'px';
    panel.style.height = newH + 'px';
    panel.style.left = Math.max(0, left) + 'px';
    panel.style.top = Math.max(0, top) + 'px';
    panel.style.right = 'auto';
  });
  function stopResize() { drag = null; }
  handle.addEventListener('pointerup', stopResize);
  handle.addEventListener('pointercancel', stopResize);
}

// Click dimmed backdrop (not the panel) to close preview.
document.addEventListener('click', function (event) {
  var modal = document.getElementById('map-preview-modal');
  if (!modal || modal.style.display === 'none') return;
  if (event.target === modal) closeMapPreview();
});
document.addEventListener('DOMContentLoaded', function () {
  initMapPreviewDrag();
  initMapPreviewResize();
});

function gameAngleDeg(rad) {
  return rad * 180 / Math.PI;
}

function gameWrapAngle(rad) {
  while (rad > Math.PI) rad -= Math.PI * 2;
  while (rad < -Math.PI) rad += Math.PI * 2;
  return rad;
}

function updateGameHud() {
  if (!gameMode) return;
  var scene = (topoData.metrics || {}).scene || {};
  var trajectory = Array.isArray(scene.trajectory_path) ? scene.trajectory_path : [];
  var activeTrajectory = [];
  try {
    activeTrajectory = selectCurrentMotionSegment(trajectory, scene.ego || {}) || [];
  } catch (_) { activeTrajectory = []; }
  var m = topoData.metrics || {};
  var hud = evaluateGameHud({
    scene: scene,
    activeTrajCount: activeTrajectory.length,
    freshness: _freshnessResult && _freshnessResult.state,
    laneDiag: evaluateLaneDiag({
      planningDebug: m.planning_debug || null,
      laneMatch: m.lane_match || null,
      perceivedLanes: m.perceived_lanes || null,
      roadNetwork: scene.road_network || {},
      freshness: _freshnessResult && _freshnessResult.state,
      carHalfWidthM: _CAR_HALF_W,
    }),
  });
  setText('game-speed', hud.speedText);
  setText('game-gear', gameGear);
  setText('game-steer', gameAngleDeg(gameControl.steer).toFixed(1) + '°');
  setText('game-heading', hud.headingText);
  setText('game-motion', hud.motionText);
  setText('game-slip', hud.slipText);
  setText('game-traj-points', hud.trajPointsText);
  setText('game-traj-gears', hud.trajGearsText);
  setText('game-traj-gap', hud.trajGapText);
  var alert = document.getElementById('game-alert');
  if (alert && performance.now() > _rescueMsgUntil) {
    alert.textContent = _gameLinkDown
      ? '⚠ 控制链路中断：控制包连续发送失败' : hud.alert;
    alert.classList.toggle('warn',
      _gameLinkDown || hud.alertTone === 'warn' || hud.alertTone === 'bad');
    alert.classList.toggle('bad', hud.alertTone === 'bad');
  }
  var state = document.getElementById('game-state');
  if (state) {
    state.textContent = _gameLinkDown
      ? '控制链路中断 · 非全权控制'
      : (hud.hasEgo ? '玩家全权控制 · ADAS 仅告警' : '已接管 · 无自车遥测');
  }
}

function updateGameLightButtons() {
  var states = {
    'game-light-low': gameLights.lowBeam,
    'game-light-left': gameLights.turnSignal === 1,
    'game-light-right': gameLights.turnSignal === 2,
    'game-light-hazard': gameLights.hazard
  };
  Object.keys(states).forEach(function(id) {
    var button = document.getElementById(id);
    if (!button) return;
    button.classList.toggle('active', states[id]);
    button.setAttribute('aria-pressed', states[id] ? 'true' : 'false');
  });
}

function toggleGameLight(kind) {
  if (gameTogglePending) return;   // pending 期间不许发 enabled=true（R2 H3）
  if (kind === 'low') {
    gameLights.lowBeam = !gameLights.lowBeam;
  } else if (kind === 'left') {
    gameLights.turnSignal = gameLights.turnSignal === 1 ? 0 : 1;
    gameLights.hazard = false;
  } else if (kind === 'right') {
    gameLights.turnSignal = gameLights.turnSignal === 2 ? 0 : 2;
    gameLights.hazard = false;
  } else if (kind === 'hazard') {
    gameLights.hazard = !gameLights.hazard;
    if (gameLights.hazard) gameLights.turnSignal = 0;
  } else {
    return;
  }
  updateGameLightButtons();
  if (gameMode) {
    queueGameControl();
  }
  // 同步用户手动灯光控制到 3D 渲染 store
  var visStore = (window.__vis && window.__vis.store) ||
                 (window.__vis && window.__vis.director && window.__vis.director.getStore && window.__vis.director.getStore());
  if (visStore) {
    var mask = 0;
    if (gameLights.turnSignal === 1) mask |= 0x01;
    if (gameLights.turnSignal === 2) mask |= 0x02;
    if (gameLights.hazard) mask |= 0x04;
    if (gameLights.lowBeam) mask |= 0x10;
    visStore.userLightOverride = mask;
    if (visStore.ego) {
      visStore.ego.lights = ((visStore.ego.lights || 0) & ~(0x01 | 0x02 | 0x04 | 0x10)) | mask;
    }
  }
}

function startGameControlLoop() {
  if (gameSendTimer) clearInterval(gameSendTimer);
  updateGameControl();
  gameSendTimer = setInterval(function() {
    updateGameControl();
  }, 16);
}

function updateGameControl() {
  if (!gameMode || gameTogglePending) return;
  var scene = (topoData.metrics || {}).scene || {};
  var speed = strictNum((scene.ego || {}).speed) || 0;
  // D 挡：W/↑ 前进油门；R 挡：W/↑ 反向油门（倒车），S/↓ 作为倒车制动。
  // throttle 范围 [-1,1]：负值 = 倒车驱动（flowsim step_bicycle 支持负 throttle）。
  var throttle = (gameKeys.ArrowUp || gameKeys.w)
    ? (gameGear === 'R' ? -0.55 : 0.55) : 0;
  var brake = (gameKeys.ArrowDown || gameKeys.s) ? 0.7 : 0;
  var steerLimit = Math.max(0.03, Math.min(0.08, 0.10 - Math.abs(speed) * 0.004));
  var steerTarget = 0;
  if (gameKeys.ArrowLeft || gameKeys.a) steerTarget += steerLimit;
  if (gameKeys.ArrowRight || gameKeys.d) steerTarget -= steerLimit;
  if (gameKeys[' ']) { throttle = 0; brake = 1; }
  // 释放/退出失败 brake 兜底（R3）：保持制动直到用户再踩驾驶键
  if (_gameBrakeHold) { throttle = 0; brake = 1; }
  gameControl.throttle = throttle;
  gameControl.brake = brake;
  var response = steerTarget === 0 ? 0.36 : 0.20;
  gameControl.steer += (steerTarget - gameControl.steer) * response;
  if (Math.abs(gameControl.steer) < 0.001) gameControl.steer = 0;
  queueGameControl();
  updateGameHud();
}

function queueGameControl() {
  if (!gameMode || gameTogglePending) return;
  if (gameRequestInFlight) {
    gameRequestQueued = true;
    return;
  }
  gameRequestInFlight = true;
  postGameControl(true)
    .then(function () {
      if (_gameControlFailStreak > 0) {
        _gameControlFailStreak = 0;
        _gameFailSinceMs = 0;
        if (_gameLinkDown) {
          _gameLinkDown = false;
          toast('控制链路已恢复');
          updateGameHud();
        }
      }
    })
    .catch(function(e) {
      reportDiag('game-control', e);
      if (!_gameControlFailStreak) _gameFailSinceMs = performance.now();
      _gameControlFailStreak += 1;
      // 时间+计数双门（R3，秒数上限见 observe.gameLinkDecision）：
      // 快失败不误报、慢挂死有上限，不许 HUD 继续报全权控制
      var decision = gameLinkDecision(_gameControlFailStreak,
        performance.now() - _gameFailSinceMs);
      if (decision !== 'ok' && !_gameLinkDown) {
        _gameLinkDown = true;
        _gameBrakeHold = true;
        toast('控制链路中断：控制包连续发送失败，已保持制动，请退出接管');
        _setSceneStatus('控制链路中断：控制包连续发送失败，已保持制动', 'warn');
        updateGameHud();
      }
      if (decision === 'release' && gameMode) {
        releaseGameMode('link-down');
      }
    })
    .finally(function() {
      gameRequestInFlight = false;
      if (gameRequestQueued && gameMode && !gameTogglePending) {
        gameRequestQueued = false;
        queueGameControl();
      } else {
        gameRequestQueued = false;
        gameRequestIdleResolvers.splice(0).forEach(function(resolve) { resolve(); });
      }
    });
}

function waitForGameControlIdle() {
  if (!gameRequestInFlight) return Promise.resolve();
  return new Promise(function(resolve) {
    gameRequestIdleResolvers.push(resolve);
  });
}

function gameControlPayload(enabled) {
  return {
    enabled: enabled,
    // generation（R6）：每次接管/释放递增，pagehide disable 带更新
    // 的 generation。当前后端忽略此字段（只认 enabled 写/删标志
    // 文件），根治「旧 enable 后到覆盖 disable」需后端按 generation
    // 拒绝过期 enable——前端面内先把序号发出去并 abort 在飞 enable。
    generation: _gameGeneration,
    throttle: enabled ? gameControl.throttle : 0,
    brake: enabled ? gameControl.brake : 1,
    steer: enabled ? gameControl.steer : 0,
    turn_signal: enabled ? gameLights.turnSignal : 0,
    hazard: enabled ? gameLights.hazard : false,
    low_beam: enabled ? gameLights.lowBeam : false
  };
}

async function postGameControl(enabled) {
  // enabled=true 包 800ms 超时（R3）：挂死连接不许让失败计数
  // 永远涨不上去；disable 给 3s，超时即失败走重试收敛。
  var ctrl = typeof AbortController !== 'undefined'
    ? new AbortController() : null;
  // 在飞 enable 登记（R6）：pagehide 时 abort，不让旧 enable 在
  // disable beacon 之后落地把后端标志重新写回。disable 不登记，
  // pagehide 不许 abort 正在落地的 disable。
  if (enabled && ctrl) _gameEnableCtrl = ctrl;
  var timer = ctrl ? setTimeout(function () { ctrl.abort(); },
    enabled ? GAME_CONTROL_TIMEOUT_MS : 3000) : null;
  var r;
  try {
    r = await fetch(serverUrl + '/api/game/control', {
    method: 'POST',
    keepalive: !enabled,
    signal: ctrl ? ctrl.signal : undefined,

    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(gameControlPayload(enabled))
    });
  } finally {
    if (timer) clearTimeout(timer);
    if (enabled && _gameEnableCtrl === ctrl) _gameEnableCtrl = null;
  }
  if (!r.ok) throw new Error('HTTP ' + r.status);
}

async function rescueGameVehicle() {
  if (!gameMode || gameTogglePending) return;
  gameKeys = {};
  gameControl = { throttle: 0, brake: 0, steer: 0 };
  gameLights = { lowBeam: false, turnSignal: 0, hazard: false };
  updateGameLightButtons();
  try {
    var r = await fetchTimeout(serverUrl + '/api/game/rescue',
      { method: 'POST' }, 3000);
    if (!r.ok) throw new Error('HTTP ' + r.status);
    _rescueMsgUntil = performance.now() + 3000;
    setText('game-alert', '✓ 已回到最近车道');
    var alert = document.getElementById('game-alert');
    if (alert) alert.classList.remove('warn');
  } catch (e) {
    reportDiag('game-rescue', e);
    var alertEl = document.getElementById('game-alert');
    _rescueMsgUntil = performance.now() + 3000;
    var rescueTimeout = e && e.name === 'TimeoutError';
    if (alertEl) {
      alertEl.textContent = rescueTimeout
        ? '⚠ 回到车道未确认（请求超时）' : '⚠ 回到车道失败，车辆未救援';
      alertEl.classList.add('warn');
    }
    toast(rescueTimeout ? '回到车道未确认：救援请求超时'
                        : '回到车道失败：救援接口不可达');
  }
}

function _syncGameToggleUI() {
  var button = document.getElementById('game-toggle');
  var hud = document.getElementById('game-hud');
  if (button) {
    button.classList.toggle('active', gameMode);
    button.setAttribute('aria-pressed', gameMode ? 'true' : 'false');
    button.disabled = !!gameTogglePending;
    button.textContent = gameTogglePending
      ? (gameMode ? '退出接管中…' : '接管中…')
      : (_gameReleaseFailed && !gameMode ? '⚠ 重试释放接管'
        : (gameMode ? '⏹ 退出接管' : '🎮 接管车辆'));
    button.classList.toggle('release-failed',
      !!_gameReleaseFailed && !gameMode && !gameTogglePending);
    // 拒绝态预先明示（R2）：非 live 置灰降饱和 + 原因 title，不靠试错
    if (!gameMode && !gameTogglePending && _gameReleaseFailed) {
      // 释放失败持续告警（R3）：按钮变重试入口，不许装成可重新接管
      button.classList.remove('gate-blocked');
      button.title = '上次释放失败：后端可能仍在接管态，点击重试释放（已保持制动）';
    } else if (!gameMode && !gameTogglePending) {
      var gate = gameEntryGate({
        sceneReady: sceneReady(),
        freshness: _freshnessResult && _freshnessResult.state,
      });
      button.classList.toggle('gate-blocked', !gate.ok);
      button.title = gate.ok
        ? '接管车辆（Esc 退出；失焦/切页/数据离开实时自动释放）'
        : gate.reason;
    } else {
      button.classList.remove('gate-blocked');
      button.title = '退出接管（Esc）';
    }
  }
  if (hud) hud.classList.toggle('active', gameMode);
}

/** disable 失败自动重试（R3）：brake=1 兜底包退避重试，成功清
 *  告警；5 次仍失败保持持续告警，手动点「重试释放接管」再收敛。 */
function _scheduleReleaseRetry() {
  if (_releaseRetryTimer) return;
  var delay = releaseRetryDelayMs(_releaseRetryAttempt);
  if (delay === null) return;
  _releaseRetryTimer = setTimeout(function () {
    _releaseRetryTimer = null;
    if (!_gameReleaseFailed || gameMode) return;
    _releaseRetryAttempt += 1;
    postGameControl(false).then(function () {
      _gameReleaseFailed = false;
      _gameBrakeHold = false;
      _releaseRetryAttempt = 0;
      toast('接管已释放（自动重试成功）');
      _setSceneStatus('已释放接管（自动重试成功）', 'ok');
      _syncGameToggleUI();
    }).catch(function (e) {
      reportDiag('game-release-retry', e);
      _setSceneStatus('自动释放仍失败：后端可能仍在接管态，已保持制动，请重试', 'warn');
      _syncGameToggleUI();
      _scheduleReleaseRetry();
    });
  }, delay);
}
function _markReleaseFailed() {
  _gameReleaseFailed = true;
  _gameBrakeHold = true;
  _releaseRetryAttempt = 0;
  _syncGameToggleUI();
  _scheduleReleaseRetry();
}

async function toggleGameMode() {
  if (gameTogglePending) return;
  if (_gameReleaseFailed && !gameMode) {
    // 手动重试释放（R3）：不许误入重新接管
    gameTogglePending = true;
    _syncGameToggleUI();
    try {
      await postGameControl(false);
      _gameReleaseFailed = false;
      _gameBrakeHold = false;
      _releaseRetryAttempt = 0;
      if (_releaseRetryTimer) {
        clearTimeout(_releaseRetryTimer); _releaseRetryTimer = null;
      }
      toast('接管已释放，控制权交回 ADAS');
      _setSceneStatus('已释放接管（手动重试成功）', 'ok');
    } catch (e) {
      reportDiag('game-release-manual', e);
      toast('重试释放仍失败：后端可能仍在接管态，已保持制动');
      _setSceneStatus('重试释放仍失败：后端可能仍在接管态，请再试', 'warn');
      _scheduleReleaseRetry();
    } finally {
      gameTogglePending = false;
      _syncGameToggleUI();
    }
    return;
  }
  var next = !gameMode;
  if (next) {
    var gate = gameEntryGate({
      sceneReady: sceneReady(),
      freshness: _freshnessResult && _freshnessResult.state,
    });
    if (!gate.ok) {
      toast(gate.reason);
      _setSceneStatus(gate.reason, 'warn');
      return;
    }
  }
  gameTogglePending = true;
  _gameReleaseIntent = '';
  _gameGeneration += 1;
  _syncGameToggleUI();
  if (!next && gameSendTimer) {
    clearInterval(gameSendTimer);
    gameSendTimer = null;
    gameRequestQueued = false;
  }
  gameControl = { throttle: 0, brake: 0, steer: 0 };
  gameGear = 'D';
  gameLights = { lowBeam: false, turnSignal: 0, hazard: false };
  updateGameLightButtons();
  try {
    if (!next) await waitForGameControlIdle();
    await postGameControl(next);
  } catch (e) {
    reportDiag('game', e);
    if (!next) { _gameBrakeHold = true; startGameControlLoop(); }
    gameTogglePending = false;
    _syncGameToggleUI();
    toast(next ? '接管失败：控制接口不可达，未进入接管'
               : '退出接管失败：仍在接管中，请重试');
    if (!next) _setSceneStatus('退出接管失败：仍在接管中，请重试', 'warn');
    return;
  }
  // 进入 pending 期间失焦/切页/转 stale（R2 H2）：放弃进入并发 disable
  if (next && (_gameReleaseIntent || document.hidden ||
      !_freshnessResult || _freshnessResult.state !== 'live')) {
    var why = _gameReleaseIntent || '数据离开实时';
    _gameReleaseIntent = '';
    var abortOk = true;
    try { await postGameControl(false); } catch (e) {
      abortOk = false; reportDiag('game-abort', e);
    }
    gameTogglePending = false;
    if (!abortOk) {
      // 放弃进入但 disable 没落地（R3 H2 同测）：持续告警+重试，
      // 不许报「已取消」假成功
      _markReleaseFailed();
      toast('接管取消但释放失败：后端可能仍在接管态，已保持制动');
      _setSceneStatus('释放失败：后端可能仍在接管态，请重试释放', 'warn');
      return;
    }
    _syncGameToggleUI();
    toast('接管已取消：' + why);
    _setSceneStatus('接管已取消：' + why, 'warn');
    return;
  }
  gameMode = next;
  gameKeys = {};
  _gameBrakeHold = false;
  _gameControlFailStreak = 0;
  _gameFailSinceMs = 0;
  _gameLinkDown = false;
  _gameReleaseFailed = false;
  gameTogglePending = false;
  _syncGameToggleUI();
  if (gameMode) {
    _preGameCamera = _cameraMode;
    applyCameraMode('driver', { internal: true });
    startGameControlLoop();
    updateGameHud();
    toast('已接管车辆：WASD/方向键驾驶，Esc 退出；失焦/切页/数据离开实时自动释放');
    var sceneEl = document.getElementById('scene3d');
    if (sceneEl && sceneEl.focus) sceneEl.focus({ preventScroll: true });
  } else {
    var visStore = (window.__vis && window.__vis.store) ||
                   (window.__vis && window.__vis.director && window.__vis.director.getStore && window.__vis.director.getStore());
    if (visStore) {
      delete visStore.userLightOverride;
    }
    applyCameraMode(_preGameCamera || 'chase', { internal: true });
    _preGameCamera = null;
    toast('已退出接管，控制权交回 ADAS');
  }
}

/**
 * 自动释放接管（失焦/切页/关页/数据离开实时/链路中断）：停发送循环、
 * 通知后端 enabled=false、UI 回到未接管。释放结果显式（R2 H4）：
 * disable 落地后才报成功，失败 toast+状态行+pending 锁可重试；
 * pagehide beacon 载荷与 post 一致（含 brake=1）并查返回值，
 * beacon 失败回退 keepalive fetch。
 */
function _sendGameDisableBeacon() {
  var sent = false;
  try {
    sent = !!(navigator.sendBeacon && navigator.sendBeacon(
      serverUrl + '/api/game/control',
      new Blob([JSON.stringify(gameControlPayload(false))],
        { type: 'application/json' })));
  } catch (_) { sent = false; }
  if (!sent) {
    try {
      fetch(serverUrl + '/api/game/control', {
        method: 'POST', keepalive: true,
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(gameControlPayload(false)),
      }).catch(function () {});
    } catch (_) {}
  }
  return sent;
}
function releaseGameMode(reason) {
  if (reason === 'pagehide') {
    // 关页一律发 disable（R6）：进入 pending / 释放失败 / 退出
    // pending / 接管中四态都发。旧版进入 pending 只记 releaseIntent
    // 等 await 复查，页面已关、enable 落地后后端标志无人删且无
    // 超时兜底。先 abort 在飞 enable（不让旧 enable 后到覆盖
    // disable），generation 递增后 beacon 带更新序号。
    var wasActive = gameMode || gameTogglePending || _gameReleaseFailed;
    _gameGeneration += 1;
    if (_gameEnableCtrl) {
      try { _gameEnableCtrl.abort(); } catch (_) {}
      _gameEnableCtrl = null;
    }
    if (gameSendTimer) { clearInterval(gameSendTimer); gameSendTimer = null; }
    gameRequestQueued = false;
    gameMode = false;
    if (wasActive) _sendGameDisableBeacon();
    return;
  }
  if (!gameMode) {
    // 进入 pending 期间记录释放意图，await 后复查放弃进入（R2 H2）
    if (gameTogglePending) _gameReleaseIntent = reason;
    return;
  }
  gameMode = false;
  gameKeys = {};
  gameControl = { throttle: 0, brake: 0, steer: 0 };
  gameLights = { lowBeam: false, turnSignal: 0, hazard: false };
  updateGameLightButtons();
  if (gameSendTimer) { clearInterval(gameSendTimer); gameSendTimer = null; }
  gameRequestQueued = false;
  var visStore = (window.__vis && window.__vis.store) ||
                 (window.__vis && window.__vis.director && window.__vis.director.getStore && window.__vis.director.getStore());
  if (visStore) delete visStore.userLightOverride;
  _syncGameToggleUI();
  applyCameraMode(_preGameCamera || 'chase', { silent: true, internal: true });
  _preGameCamera = null;
  var reasonText = {
    blur: '窗口失焦', visibilityhidden: '切页', pagehide: '关页',
    'link-down': '控制链路中断',
  }[reason] || (String(reason).indexOf('freshness') === 0
    ? '数据离开实时' : reason);
  gameTogglePending = true;
  _syncGameToggleUI();
  waitForGameControlIdle()
    .then(function () { return postGameControl(false); })
    .then(function () {
      _gameReleaseFailed = false;
      _gameBrakeHold = false;
      toast(reasonText + '，已自动释放接管');
      _setSceneStatus('已自动释放接管（' + reasonText + '）', 'ok');
    })
    .catch(function (e) {
      reportDiag('game-release', e);
      toast('自动释放失败：后端可能仍在接管态，已保持制动并自动重试');
      _setSceneStatus('自动释放失败：后端可能仍在接管态，已保持制动，请重试释放', 'warn');
      _markReleaseFailed();
    })
    .finally(function () {
      gameTogglePending = false;
      _syncGameToggleUI();
    });
}
function setStyle(id, prop, val) {
  var el = document.getElementById(id);
  if (el) el.style[prop] = val;
}
function showEl(id, show) {
  var el = document.getElementById(id);
  if (el) el.style.display = show ? '' : 'none';
}

/**
 * Phase 4.9: setTopoData fan-out — push the latest topology payload into
 * each renderer module's store.
 */
function setTopoData(d) {
  setTopoData3D(d);
  setTopoDataChart(d);
}

// ═══════════════════════════════════════════════════════════════
// Constants
// ═══════════════════════════════════════════════════════════════
var COLORS = {1:'#3fb950',2:'#58a6ff',4:'#d29922',8:'#bc8cff',0:'#f85149'};

// ═══════════════════════════════════════════════════════════════
// Global State
// ═══════════════════════════════════════════════════════════════
//
// Phase 4.9 cleanup: previously scattered window.* assignments across modules.
// Now all global state lives in a single `flowboard` namespace object
// — this is the ONLY thing attached to window from this app.
// Internal modules talk to each other via ES module imports.
var topoData = {nodes:[], metrics:{}};

var frames = [];
var paused = false;
var frameCount = 0;
var serverUrl = defaultServerUrl();
// 首连失败时是否已经回退到本页 origin（避免历史遗留地址把页面永久钉在演示模式）
var _originFallbackTried = false;
var eventSource = null;
var selectedNode = null;
var reconnectTimer = null;
var sseRenewTimer = null;
var trainingPollTimer = null;
var opsPollTimer = null;
var chartTopic = '';
var workspaceMode = 'observe';
var connectRetries = 0;
var lastNodeNames = '';
var gameMode = false;
var gameKeys = {};
var gameGear = 'D';   // 游戏挡位：'D' 前进 / 'R' 倒车（R 键切换；R 挡时 W/↑ = 倒车）
var gameControl = { throttle: 0, brake: 0, steer: 0 };
var gameLights = { lowBeam: false, turnSignal: 0, hazard: false };
var gameSendTimer = null;
var gameTogglePending = false;
var gameRequestInFlight = false;
var gameRequestQueued = false;
var gameRequestIdleResolvers = [];
var _gameReleaseIntent = '';      // 进入 pending 期间的释放意图（R2 H2）
var _gameControlFailStreak = 0;   // 控制包连续失败计数
var _gameLinkDown = false;
var _rescueMsgUntil = 0;          // 救援结果不被 16ms HUD 覆盖
var _gameReleaseFailed = false;   // 释放失败显式态，可重试
var _gameBrakeHold = false;       // 释放/退出失败后 brake=1 兜底保持
var _gameFailSinceMs = 0;         // 控制包连续失败起始时刻（时间门）
var _gameGeneration = 0;          // 接管/释放序号，防旧 enable 后到（R6）
var _gameEnableCtrl = null;       // 在飞 enable 的 AbortController（R6）
var _releaseRetryTimer = null;    // disable 失败自动重试定时器
var _releaseRetryAttempt = 0;

// ── 性能节流：低频 DOM 更新时间戳 ──
var _lastTableUpdateMs = 0;   // updateTopicStats / updateProcessTopics 上次更新时间
var _lastChartUpdateMs = 0;   // updateCharts 上次更新时间
var _lastDomUpdateMs = 0;     // 指标卡 / frames / 计数器等高频 DOM 上次更新时间
var _TABLE_THROTTLE_MS = 1000; // 表格最多 1Hz
var _CHART_THROTTLE_MS = 1000; // 图表最多 1Hz
var _DOM_THROTTLE_MS = 200;    // 高频 DOM 最多 5Hz；3D 数据仍按 rAF 合并后实时喂入

// SSE / data freshness state
var _dataStaleTimer = null;     // 数据超时检测定时器
var _reconnectDelay = 2000;     // 当前重连间隔（指数退避）
var _maxReconnectDelay = 30000; // 最大重连间隔 30s
var _staleThreshold = 3500;     // >3.5s 无推进认为 stale（新鲜度阈值，见 freshness.js）
var _freshness = createFreshnessTracker({ thresholdMs: _staleThreshold });
var _freshnessResult = null;    // 最近一次新鲜度判读（UI 只消费它渲染）
var _lastFreshnessRenderKey = ''; // 节点列表随新鲜度重渲染的去重键

// Load saved state
try {
  var saved = JSON.parse(localStorage.getItem('flowboard')||'{}');
  if (saved.url) serverUrl = saved.url;
  if (saved.topic) chartTopic = saved.topic;
  if (saved.workspace) workspaceMode = saved.workspace;
} catch(e) {}

serverUrl = normalizeServerUrl(serverUrl);

// ═══════════════════════════════════════════════════════════════
// Utility helpers (not in utils.js because they depend on app state)
// ═══════════════════════════════════════════════════════════════

function setConnStatus(cls, text) {
  var el = document.getElementById('conn-dot');
  if (!el) return;
  el.className = 'pill pill-'+cls; el.textContent = text;
}

function defaultServerUrl() {
  if (/^https?:$/.test(window.location.protocol)) return window.location.origin;
  return 'http://127.0.0.1:8800';
}

function normalizeServerUrl(raw) {
  var url = (raw || '').trim();
  if (!url) return defaultServerUrl();
  if (!/^https?:\/\//i.test(url)) url = 'http://' + url;
  try {
    var target = new URL(url);
    var current = new URL(window.location.href);
    var loopback = function(host) {
      return host === 'localhost' || host === '127.0.0.1' || host === '[::1]';
    };
    if (loopback(target.hostname) && loopback(current.hostname) &&
        target.port === current.port && target.protocol === current.protocol) {
      return current.origin;
    }
  } catch (_) {}
  // Windows 本机部署下优先 IPv4，规避部分环境 localhost 走 ::1 导致连接不稳。
  url = url.replace(/^https?:\/\/localhost(?=[:\/]|$)/i, function(m) {
    return m.toLowerCase().startsWith('https') ? 'https://127.0.0.1' : 'http://127.0.0.1'; // exempt
  });
  return url;
}

function _set3DStaleMessage(show, text, tone) {
  var el = document.getElementById('scene3d-msg');
  if (!el) return;
  // 若 3D 视图已存在初始化错误提示（WebGL 失败等），保留错误提示，避免被 stale 文案覆盖。
  if (el.getAttribute('data-init-error') === '1') return;
  if (!show) {
    if (el.getAttribute('data-stale') === '1') {
      el.style.display = 'none';
      el.removeAttribute('data-stale');
      el.className = '';
      el.textContent = '';
    }
    return;
  }
  // 顶部横幅（不遮挡画面主体）：陈旧/断连/校验中时明确标注画面为
  // 最后已知状态，与场景去饱和降级（style.css body[data-freshness]）配套。
  el.setAttribute('data-stale', '1');
  el.className = 'freshness-banner tone-' + (tone || 'warn');
  el.style.display = '';
  el.textContent = text || '数据陈旧 · 画面为最后已知状态';
}

/* ── 新鲜度渲染（F0-C3/D1）──
 * 判读全部在 freshness.js 纯状态机里，单处实现；这里只把 state 翻译成
 * pill / 详情行 / 拓扑徽标与降级类，HUD 诊断芯片与节点 alive 呈现读
 * 同一份 _freshnessResult，保证各处口径一致：陈旧时不许任何一处报绿。 */
function _renderFreshness(result, opts) {
  opts = opts || {};
  var prevState = _freshnessResult && _freshnessResult.state;
  _freshnessResult = result;
  document.body.setAttribute('data-freshness', result.state);
  var wm = document.getElementById('demo-watermark');
  var detail = document.getElementById('freshness-detail');
  var badge = document.getElementById('topo-freshness-badge');
  var topo = document.getElementById('topo');
  var pill = document.getElementById('conn-dot');
  var ageText = formatDataAge(result.dataAgeSec);
  var reasonText = freshnessReasonText(result.reason);
  var detailText = '';
  var badgeText = '';
  var degraded = false;
  // 详情行只留人话结论（年龄 + 最后已知），技术原因（timestamp/t_us
  // 等）放 title，不三段同义堆叠。
  if (result.state === 'live') {
    setConnStatus('live', '● 已连接');
    detailText = '实时数据';
    _set3DStaleMessage(false);
  } else if (result.state === 'stale') {
    setConnStatus('warn', '● 数据陈旧' + (ageText ? ' ' + ageText : ''));
    detailText = '数据年龄 ' + (ageText || '未知') + ' · 节点状态为最后已知值';
    badgeText = '数据陈旧' + (ageText ? ' ' + ageText : '');
    degraded = true;
    _set3DStaleMessage(true,
      '数据陈旧' + (ageText ? ' ' + ageText : '') + ' · 画面为最后已知状态',
      (typeof result.dataAgeSec === 'number' && result.dataAgeSec > 30) ? 'crit' : 'warn');
  } else if (result.state === 'disconnected') {
    setConnStatus('disconnected', opts.pillText || '● 连接断开');
    detailText = '连接断开' + (ageText ? ' · 数据年龄 ' + ageText : '') + ' · 节点状态为最后已知值';
    badgeText = '连接断开';
    degraded = true;
    _set3DStaleMessage(true, '连接断开 · 画面为最后已知状态', 'crit');
  } else if (result.state === 'demo') {
    setConnStatus('demo', '● 演示模式');
    detailText = '演示数据，非实时链路';
    badgeText = '演示数据';
    degraded = true; // 拓扑去饱和紫调（style.css body[data-freshness=demo]）
    _set3DStaleMessage(false);
  } else { // unknown：证据不足不报绿
    setConnStatus('unknown', '● 校验数据中');
    detailText = '数据校验中 · 节点状态为最后已知值';
    badgeText = '新鲜度校验中';
    degraded = true;
    _set3DStaleMessage(true, '数据校验中 · 画面为最后已知状态', 'unknown');
  }
  if (wm) wm.style.display = result.state === 'demo' ? '' : 'none';
  if (detail) {
    detail.textContent = detailText;
    detail.title = reasonText;
    detail.className = 'freshness-detail freshness-' + result.state;
  }
  if (badge) {
    badge.textContent = badgeText;
    badge.title = reasonText;
    badge.style.display = badgeText ? '' : 'none';
    badge.className = 'freshness-badge freshness-' + result.state;
  }
  if (topo) topo.classList.toggle('is-stale', degraded);
  if (pill) pill.title = detailText + '（' + reasonText + '）';
  // HUD 诊断芯片与节点列表在无新帧时不会被 updateAll 刷新（如仿真停了、
  // SSE 静默），必须随新鲜度判读同步，否则 pill 报陈旧、芯片/节点还报喜。
  if (result.state === 'stale') {
    _dhChip('dh-diag', '数据陈旧' + (ageText ? ' ' + ageText : ''),
      (typeof result.dataAgeSec === 'number' && result.dataAgeSec > 30) ? 'crit' : 'warn');
  } else if (result.state === 'unknown') {
    _dhChip('dh-diag', '数据校验中', 'unknown');
  } else if (result.state === 'disconnected') {
    _dhChip('dh-diag', '连接断开', 'crit');
  } else if (result.state === 'demo') {
    _dhChip('dh-diag', '演示数据', 'demo');
  }
  var renderKey = result.state + ':' + Math.round(result.dataAgeSec || 0);
  if (renderKey !== _lastFreshnessRenderKey) {
    _lastFreshnessRenderKey = renderKey;
    _renderNodeStatus();
  }
  // 状态切换时同步重渲染 HUD/HMI 文案面（「全部正常/前方畅通」类
  // 绿色语义文案要随新鲜度降级/加最后已知限定）：无新帧时
  // updateAll 不跑，只靠 tick 改 pill 会留下文案残影。
  _renderMinimapLabel(result.state);
  if (prevState !== result.state) {
    // 接管中数据离开 live 立即释放（R2 H1），同 blur 路径
    if (gameMode && result.state !== 'live') {
      releaseGameMode('freshness:' + result.state);
    }
    if (gameTogglePending && result.state !== 'live') {
      _gameReleaseIntent = '数据离开实时（' + result.state + '）';
    }
    _syncGameToggleUI();
    updateDriveHud(true);
    updateHmi(true);
    if (laneDiagOn) updateLaneDiagHud(true);
    if (gameMode) updateGameHud();
    if (_lastIncidentTrace) renderIncidentTimeline(_lastIncidentTrace, false);
    _refreshTopoStatusDots();
    // G-M1：详情面板开着时随新鲜度切换重渲染（live 打开后转 stale/
    // 断连，面板不许仍绿「运行中」）；节点已消失则 closeDetail 回收让位。
    _refreshDetailIfOpen();
  }
  return result;
}

/* 本地时钟判读：链路静默（无新帧）时靠 tick 判陈旧并刷新年龄显示。
 * 用户主动暂停时数据本就冻结，不判陈旧（恢复后由推进证据重新判读）。 */
function _checkDataStale() {
  if (paused) return;
  var prev = _freshnessResult;
  var result = _freshness.tick(performance.now(), !!eventSource);
  if (result && result !== prev) _renderFreshness(result);
}

/* 每帧载荷的新鲜度入口：不再无条件信任后端 stale 自报，也不再收到
 * 一包就重置超时——重置只发生在判读为 live 且信号真正推进时。 */
function applyLiveStatus(d) {
  return _renderFreshness(_freshness.observe(d, performance.now(), Date.now()));
}

/* 数据入口统一收编：空拓扑帧（无节点）不许清空最后已知拓扑。
 * 后端偶发下发空帧时保留上一帧节点降级呈现（新鲜度判读会把状态
 * 打到 unknown/stale，节点 alive 同步降级）；只有「本帧信号在推进
 * 且本帧判读 live」的空帧才按真空拓扑接受（系统确实无节点）。
 * 调用方必须先 applyLiveStatus(d) 拿到本帧判读再传入——用上一帧
 * 判读决定本帧去留会让真空拓扑/空帧洗白都错位一帧（R3-M4）。
 * demo 数据不走这里（doSimulate 直接赋值）。 */
function _adoptTopoData(d, freshnessResult) {
  if (!d || typeof d !== 'object') return d;
  var prevNodes = (topoData && topoData.nodes) || [];
  var empty = !Array.isArray(d.nodes) || d.nodes.length === 0;
  if (!empty || !prevNodes.length || d.source === 'demo') return d;
  var sample = extractFreshnessSample(d);
  var hasSignal = sample && (sample.timestampRaw !== null || sample.sceneTus !== null);
  if (hasSignal && freshnessResult && freshnessResult.state === 'live' &&
      freshnessResult.advanced) return d;
  var held = {};
  for (var k in d) held[k] = d[k];
  held.nodes = prevNodes;
  held._topologyHeld = true;
  return held;
}

/* 节点状态列表：updateMetrics 与新鲜度状态变化时共用一处渲染。 */
function _renderNodeStatus() {
  var el = document.getElementById('node-status');
  if (!el) return;
  var ns = Array.isArray(topoData.nodes) ? topoData.nodes : [];
  el.textContent = '';
  if (!ns.length) {
    var empty = document.createElement('span');
    empty.style.color = '#484f58';
    empty.textContent = '暂无节点';
    el.appendChild(empty);
    return;
  }
  ns.forEach(function(n) {
    var ap = _alivePresentation(n);
    var row = document.createElement('div');
    row.className = 'stat-row';
    var nameSpan = document.createElement('span');
    nameSpan.textContent = n.name || '?';
    var stateSpan = document.createElement('span');
    stateSpan.style.color = ap.color;
    stateSpan.style.cursor = 'pointer';
    stateSpan.textContent = n.alive === false ? (ap.icon + ' 离线')
      : (ap.icon + ' ' + ap.short + ' · PID ' + (n.pid || '—'));
    stateSpan.addEventListener('click', function() { showNodeDetail(n.name); });
    row.appendChild(nameSpan);
    row.appendChild(stateSpan);
    el.appendChild(row);
  });
}

/* 节点 alive 的统一呈现：新鲜度陈旧/断连时，alive 只是最后已知值，
 * 不许继续绿「运行中」报喜。节点列表与详情面板共用这一处。 */
function _alivePresentation(n) {
  if (n.alive === false) return { color: '#f85149', icon: '💀', label: '离线', short: '离线' };
  var st = _freshnessResult && _freshnessResult.state;
  if (st === 'stale') {
    return { color: '#d29922', icon: '◐', label: '陈旧（最后已知运行）', short: '陈旧' };
  }
  if (st === 'disconnected') {
    return { color: '#f85149', icon: '○', label: '断连（最后已知运行）', short: '断连' };
  }
  if (st === 'demo') {
    return { color: '#bc8cff', icon: '◐', label: '演示运行（模拟）', short: '演示' };
  }
  if (st !== 'live') {
    // unknown / 尚无判读：alive 只是最后已知值，不报绿「运行中」。
    return { color: '#8b949e', icon: '◐', label: '校验中（最后已知运行）', short: '校验中' };
  }
  return { color: '#3fb950', icon: '🟢', label: '运行中', short: '运行中' };
}

function topicFilter() {
  var raw = document.getElementById('topic-filter') ? document.getElementById('topic-filter').value.trim() : '';
  return raw ? raw.split(',').map(function(s){ return s.trim(); }).filter(Boolean) : [];
}

function topicMatches(tn) {
  var f = topicFilter();
  return f.length === 0 || f.some(function(p){ return tn.indexOf(p) >= 0 || p.indexOf(tn) >= 0; });
}

function roleClass(role) { return 'role role-'+(role||'unknown'); }

function saveState() {
  try {
    localStorage.setItem('flowboard', JSON.stringify({
      url: serverUrl,
      topic: chartTopic,
      workspace: workspaceMode,
      collapsed: Array.from(document.querySelectorAll('.card.collapsed')).map(function(c){
        return c.querySelector('h2').textContent.trim();
      })
    }));
  } catch(e) {}
}

function switchWorkspace(mode) {
  if (['observe','analyze','operate','perf'].indexOf(mode) < 0) mode = 'observe';
  workspaceMode = mode;
  document.body.setAttribute('data-workspace', mode);
  var nav = document.getElementById('workspace-nav');
  if (nav) {
    nav.querySelectorAll('.ws-btn').forEach(function(btn) {
      btn.classList.toggle('active', btn.getAttribute('data-ws') === mode);
    });
  }
  if (mode === 'observe') setTimeout(resize3D, 120);
  if (mode === 'perf') setTimeout(updatePerf, 50);
  saveState();
}

// ═══════════════════════════════════════════════════════════════
// D3 Topology Graph — F1-C1 确定性分层 chip 布局
// 旧力导向大球在宽扁容器里必然糊团/裁半，已删除。布局/聚合/状态色
// 纯逻辑在 topology.js（可 node 测试），这里只做渲染与交互。
// ═══════════════════════════════════════════════════════════════
var topoLinks = [];
var _topoZoom = null;            // 当前 d3.zoom 行为
var _topoUserZoomed = false;     // 用户手动缩放/平移过（重建时保留变换）
var _topoTransform = null;       // 最近一次 zoom transform（重建保留）
var _topoResizeObs = null;
var _topoResizeTimer = null;
var _topoLastSize = null;        // {w,h} 上次渲染尺寸，resize 防抖比对
var _topoLastData = null;        // 最近一次 updateTopo 入参（resize 重布局）
var _topoSelectedName = null;    // 选中节点名（重建保留）
var _topoHoverName = null;       // hover/聚焦节点名（高亮优先于选中）
var _topoDragOffsets = Object.create(null); // name -> {dx,dy} 拖拽微调（重置清零）
var _topoChipSel = null;         // 当前 chip d3 selection（选中同步用）
var _topoApplyHighlight = null;  // 当前重建的 applyHighlight 闭包
var _topoPinnedEdge = null;      // E-M1 点边钉住的链路 {source,target}（空白/Esc 解除）
var _topoPinnedTooltip = null;   // 钉住边 tooltip 内容+锚点（hover 离开/重建后恢复）
var _topoAggCache = { sig: null, links: null }; // tooltip 聚合按签名缓存
var _TOPO_LEGEND_H = 20;         // 底部图例条预留高，节点区不被遮挡

/* 新鲜度状态切换时只刷新状态点颜色（不全图重建）：
 * stale/断连/demo/unknown 时状态点绝不绿，与 _alivePresentation 同口径。 */
function _refreshTopoStatusDots() {
  var st = _freshnessResult && _freshnessResult.state;
  document.querySelectorAll('#topo .topo-status-dot').forEach(function(dot) {
    dot.setAttribute('fill', statusColor(dot.getAttribute('data-alive') !== '0', st));
  });
  // G-M1：chip aria-label 的新鲜度口径同步刷新（读屏不许报旧状态）
  var ns = (topoData && Array.isArray(topoData.nodes)) ? topoData.nodes : [];
  var byName = Object.create(null);
  ns.forEach(function(n) { if (n && n.name) byName[n.name] = n; });
  document.querySelectorAll('#topo .topo-chip').forEach(function(chip) {
    var name = chip.getAttribute('data-name');
    var n = name && byName[name];
    if (!n) return;
    chip.setAttribute('aria-label', name + '，' +
      stageMeta(chip.getAttribute('data-stage')).label + '，' +
      _alivePresentation(n).label);
  });
}

/* E-M1：解除钉住边（空白点击/Esc 先解除钉住，再点才关详情）。 */
function _clearTopoPinnedEdge() {
  if (!_topoPinnedEdge) return false;
  _topoPinnedEdge = null;
  _topoPinnedTooltip = null;
  var tip = document.querySelector('#topo .topo-tooltip');
  if (tip) tip.style.display = 'none';
  if (_topoApplyHighlight) _topoApplyHighlight();
  return true;
}

/* tooltip 度数聚合按拓扑签名缓存：签名不变不重复 aggregateLinks。 */
function _cachedAggregateLinks(nodes) {
  var sig = topoSignature(nodes || []);
  if (_topoAggCache.sig !== sig) {
    _topoAggCache = { sig: sig, links: aggregateLinks(nodes || []) };
  }
  return _topoAggCache.links;
}

function _initTopoResizeObserver() {
  var el = document.getElementById('topo');
  if (!el || typeof ResizeObserver === 'undefined') return;
  if (_topoResizeObs) { _topoResizeObs.disconnect(); _topoResizeObs = null; }
  _topoResizeObs = new ResizeObserver(function() {
    clearTimeout(_topoResizeTimer);
    _topoResizeTimer = setTimeout(function() {
      var w = el.clientWidth, h = el.clientHeight;
      if (!w || !h || !_topoLastData) return;
      if (_topoLastSize && Math.abs(w - _topoLastSize.w) < 3 && Math.abs(h - _topoLastSize.h) < 3) return;
      // 容器尺寸变了：按新尺寸确定性重布局（保留选中与用户 zoom）
      updateTopo(_topoLastData);
    }, 120);
  });
  _topoResizeObs.observe(el);
}

function initTopo() {
  var el = document.getElementById('topo');
  if (!el) return;
  var msg = document.getElementById('msg');
  if (msg) msg.style.display = 'block';
  _initTopoResizeObserver();
}

function _topoResetView() {
  _topoPinnedEdge = null;
  _topoPinnedTooltip = null;
  _topoDragOffsets = Object.create(null);
  _topoUserZoomed = false;
  _topoTransform = null;
  if (_topoLastData) updateTopo(_topoLastData);
}

/* 选中态单处同步（G4）：chip 高亮 + aria-pressed + 高亮变淡。
 * showNodeDetail / closeDetail 是唯一写入口，各入口（chip 点击、节点
 * 列表、话题矩阵、线程行、Esc、X、空白）都汇到这两处，不再各写一份。 */
function _syncTopoSelectionUI() {
  if (_topoChipSel) {
    _topoChipSel
      .classed('is-selected', function(d) { return !!d.name && d.name === _topoSelectedName; })
      // G-M3：选中溢出隐藏节点时在 +N chip 上标选中态，给出焦点落点
      .classed('has-selected-hidden', function(d) {
        return !!d.isOverflow && !!_topoSelectedName &&
          d.hiddenNames.indexOf(_topoSelectedName) >= 0;
      })
      .attr('aria-pressed', function(d) {
        return d.isOverflow ? null : String(!!d.name && d.name === _topoSelectedName);
      });
  }
  if (_topoApplyHighlight) _topoApplyHighlight();
}

function updateTopo(data) {
  var el = document.getElementById('topo');
  if (!el) return;
  var msg = document.getElementById('msg');
  var nodes = (data && Array.isArray(data.nodes)) ? data.nodes : [];
  _topoLastData = data;
  // 重建恢复键盘焦点：记下当前聚焦的 chip 名，DOM 重建后还给同名 chip
  var _focusedChipName = null;
  var _ae = document.activeElement;
  if (_ae && _ae.classList && _ae.classList.contains('topo-chip')) {
    _focusedChipName = _ae.getAttribute('data-name');
  }

  if (!nodes.length) {
    // 空数据占位保留；清掉旧图，避免残影冒充当前拓扑
    el.querySelectorAll('svg,.topo-legend,.topo-tooltip').forEach(function(n) { n.remove(); });
    if (msg) { msg.textContent = '等待拓扑数据…'; msg.style.display = 'block'; }
    _topoChipSel = null; _topoApplyHighlight = null;
    _topoPinnedEdge = null; _topoPinnedTooltip = null;
    // G-M1：节点全消失时关详情并回收 detail-open 让位，不留陈旧面板
    if (_topoSelectedName) closeDetail();
    _topoSelectedName = null; selectedNode = null;
    return;
  }
  if (typeof d3 === 'undefined') {
    el.innerHTML = '<div style="padding:20px;color:#f85149">D3.js 未加载</div>';
    return;
  }
  if (msg) msg.style.display = 'none';

  var cw = el.clientWidth || 800;
  var ch = el.clientHeight || 220;
  _topoLastSize = { w: cw, h: ch };
  var layoutH = Math.max(60, ch - _TOPO_LEGEND_H);

  var allLinks = aggregateLinks(nodes);
  var layout = layoutTopology(nodes, allLinks, cw, layoutH);
  var byName = Object.create(null);
  nodes.forEach(function(n) { if (n && n.name) byName[n.name] = n; });
  var itemByName = Object.create(null);
  layout.items.forEach(function(it) { if (it.name) itemByName[it.name] = it; });
  // 溢出隐藏节点的边不画（+N chip 已显式指示），避免端点缺失崩溃
  var links = allLinks.filter(function(l) { return itemByName[l.source] && itemByName[l.target]; });
  topoLinks = links;
  // G-M1：选中节点已消失则关详情（回收 detail-open 让位），不留陈旧面板；
  // 仍在则重建保留高亮，面板内容在重建末尾按当前数据重渲染。
  if (_topoSelectedName && !byName[_topoSelectedName]) closeDetail();
  selectedNode = _topoSelectedName ? byName[_topoSelectedName] : null;
  // 钉住边端点/链路已消失则解除钉住
  if (_topoPinnedEdge && !links.some(function(l) {
    return l.source === _topoPinnedEdge.source && l.target === _topoPinnedEdge.target;
  })) { _topoPinnedEdge = null; _topoPinnedTooltip = null; }
  _topoHoverName = null;

  function posOf(it) {
    var o = _topoDragOffsets[it.name] || { dx: 0, dy: 0 };
    return { x: it.x + o.dx, y: it.y + o.dy, w: it.w, h: it.h,
             cx: it.cx + o.dx, cy: it.cy + o.dy };
  }

  // ── 重建 DOM（textContent 构建，不拼后端字符串进 innerHTML）──
  el.querySelectorAll('svg,.topo-legend,.topo-tooltip').forEach(function(n) { n.remove(); });
  var svg = d3.select(el).append('svg')
    .attr('width', '100%').attr('height', '100%')
    .attr('role', 'group').attr('aria-label', '节点拓扑图');
  var defs = svg.append('defs');
  [['topo-arrow', '#5b7fa6'], ['topo-arrow-hl', '#79b8ff']].forEach(function(pair) {
    defs.append('marker').attr('id', pair[0])
      .attr('viewBox', '0 0 10 10').attr('refX', 9).attr('refY', 5)
      .attr('markerWidth', 6.5).attr('markerHeight', 6.5).attr('orient', 'auto-start-reverse')
      .append('path').attr('d', 'M0,0 L10,5 L0,10 z').attr('fill', pair[1]);
  });
  var g = svg.append('g');

  // 列分隔线 + 层标题（阶段名 + 节点数）
  var headG = g.append('g').attr('class', 'topo-headers');
  layout.columns.forEach(function(col, i) {
    if (i > 0) {
      headG.append('line').attr('class', 'topo-col-sep')
        .attr('x1', col.x - 5).attr('x2', col.x - 5)
        .attr('y1', 4).attr('y2', layoutH - 4);
    }
    var t = headG.append('text').attr('class', 'topo-stage-label')
      .attr('x', col.x + col.w / 2).attr('y', 14).attr('text-anchor', 'middle')
      .attr('fill', col.color);
    t.append('tspan').text(col.label);
    t.append('tspan').attr('class', 'topo-stage-count').text(' ·' + col.count);
  });

  // 聚合边：默认细线低透明、无标签；宽透明命中层供 hover
  var edgeG = g.append('g').attr('class', 'topo-edges');
  var edgeSel = edgeG.selectAll('path.topo-edge').data(links).join('path')
    .attr('class', 'topo-edge')
    .attr('stroke-width', function(d) { return Math.min(2.5, 1 + (d.count - 1) * 0.4); })
    .attr('marker-end', 'url(#topo-arrow)');
  var edgeHitSel = edgeG.selectAll('path.topo-edge-hit').data(links).join('path')
    .attr('class', 'topo-edge-hit');

  function drawEdges() {
    var pathOf = function(d) {
      return edgePath(posOf(itemByName[d.source]), posOf(itemByName[d.target])).d;
    };
    edgeSel.attr('d', pathOf);
    edgeHitSel.attr('d', pathOf);
  }
  drawEdges();

  // 节点 chip（溢出 +N chip 为指示件：不可选中，aria/tooltip 带隐藏全名）
  var freshState = _freshnessResult && _freshnessResult.state;
  var chipG = g.append('g').attr('class', 'topo-chips');
  var chipSel = chipG.selectAll('g.topo-chip').data(layout.items).join('g')
    .attr('class', function(d) {
      if (d.isOverflow) {
        return 'topo-chip is-overflow' +
          (_topoSelectedName && d.hiddenNames.indexOf(_topoSelectedName) >= 0
            ? ' has-selected-hidden' : '');
      }
      var n = byName[d.name];
      return 'topo-chip' + (n.alive === false ? ' is-offline' : '') +
        (d.name === _topoSelectedName ? ' is-selected' : '');
    })
    .attr('data-name', function(d) { return d.name || ''; })
    .attr('data-stage', function(d) { return d.stage; })
    .attr('tabindex', 0)
    .attr('role', function(d) { return d.isOverflow ? 'note' : 'button'; })
    .attr('aria-pressed', function(d) {
      return d.isOverflow ? null : String(d.name === _topoSelectedName);
    })
    .attr('aria-label', function(d) {
      if (d.isOverflow) {
        return stageMeta(d.stage).label + '另有 ' + d.hiddenCount +
          ' 个节点未显示：' + d.hiddenNames.join('、');
      }
      return d.fullName + '，' + stageMeta(d.stage).label + '，' +
        _alivePresentation(byName[d.name]).label;
    })
    .attr('transform', function(d) {
      var p = posOf(d); return 'translate(' + p.x + ',' + p.y + ')';
    });
  _topoChipSel = chipSel;
  chipSel.append('rect').attr('class', 'topo-chip-bg')
    .attr('width', function(d) { return d.w; }).attr('height', function(d) { return d.h; })
    .attr('rx', 7).attr('ry', 7);
  chipSel.append('rect').attr('class', 'topo-chip-bar')
    .attr('x', 0).attr('y', 4).attr('width', 3)
    .attr('height', function(d) { return Math.max(6, d.h - 8); }).attr('rx', 1.5)
    .attr('fill', function(d) { return d.color; });
  chipSel.filter(function(d) { return !d.isOverflow; })
    .append('circle').attr('class', 'topo-status-dot')
    .attr('cx', 10).attr('cy', function(d) { return d.h / 2; }).attr('r', 3.5)
    .attr('data-alive', function(d) { return byName[d.name].alive === false ? '0' : '1'; })
    .attr('fill', function(d) { return statusColor(byName[d.name].alive, freshState); });
  chipSel.append('text').attr('class', 'topo-chip-name')
    .attr('x', TOPO_LABEL_X).attr('y', function(d) { return d.h / 2; })
    .attr('dy', '0.35em').attr('font-size', layout.fontSize + 'px')
    .text(function(d) { return d.label; });
  chipSel.filter(function(d) { return d.showCount; })
    .append('text').attr('class', 'topo-chip-count')
    .attr('x', function(d) { return d.w - TOPO_COUNT_RIGHT; })
    .attr('y', function(d) { return d.h / 2; }).attr('dy', '0.35em')
    .attr('text-anchor', 'end')
    .text(function(d) { return d.topicCount; });

  // ── tooltip（textContent 构建）──
  var tooltip = document.createElement('div');
  tooltip.className = 'topo-tooltip';
  tooltip.style.display = 'none';
  el.appendChild(tooltip);
  function showTooltip(lines, clientX, clientY) {
    tooltip.textContent = '';
    lines.forEach(function(line, i) {
      var div = document.createElement('div');
      div.className = i === 0 ? 'topo-tt-title' : 'topo-tt-line';
      div.textContent = line;
      tooltip.appendChild(div);
    });
    tooltip.style.display = 'block';
    var r = el.getBoundingClientRect();
    var x = clientX - r.left + 14, y = clientY - r.top + 12;
    x = Math.min(x, Math.max(4, cw - tooltip.offsetWidth - 6));
    y = Math.min(y, Math.max(4, ch - tooltip.offsetHeight - 6));
    tooltip.style.left = Math.max(4, x) + 'px';
    tooltip.style.top = Math.max(4, y) + 'px';
  }
  function hideTooltip() { tooltip.style.display = 'none'; }

  // ── 高亮：hover/聚焦 > 钉住边（E-M1）> 选中；其余变淡 ──
  // G-M3：选中节点被 +N 溢出隐藏（不在 itemByName）时不 dim 全图，
  // 焦点落在 +N chip 的 has-selected-hidden 选中态上。
  function applyHighlight() {
    function clearAll() {
      chipSel.classed('is-dim', false);
      edgeSel.classed('is-dim', false).classed('is-hl', false)
        .attr('marker-end', 'url(#topo-arrow)');
    }
    var focus = _topoHoverName;
    if (!focus || !itemByName[focus]) {
      if (_topoPinnedEdge) {
        var ps = _topoPinnedEdge.source, pt = _topoPinnedEdge.target;
        chipSel.classed('is-dim', function(d) { return d.name !== ps && d.name !== pt; });
        edgeSel.each(function(d) {
          var hl = d.source === ps && d.target === pt;
          d3.select(this).classed('is-hl', hl).classed('is-dim', !hl)
            .attr('marker-end', hl ? 'url(#topo-arrow-hl)' : 'url(#topo-arrow)');
        });
        return;
      }
      focus = _topoSelectedName;
      if (!focus || !itemByName[focus]) { clearAll(); return; }
    }
    var neighbors = Object.create(null);
    neighbors[focus] = true;
    links.forEach(function(l) {
      if (l.source === focus) neighbors[l.target] = true;
      if (l.target === focus) neighbors[l.source] = true;
    });
    chipSel.classed('is-dim', function(d) { return !neighbors[d.name]; });
    edgeSel.each(function(d) {
      var hl = d.source === focus || d.target === focus;
      d3.select(this).classed('is-hl', hl).classed('is-dim', !hl)
        .attr('marker-end', hl ? 'url(#topo-arrow-hl)' : 'url(#topo-arrow)');
    });
  }
  _topoApplyHighlight = applyHighlight;
  applyHighlight();

  function selectNode(name) {
    // 再点已选中 = 关闭（closeDetail 清选中）；否则 showNodeDetail 写选中
    if (_topoSelectedName === name) closeDetail();
    else showNodeDetail(name);
  }

  // ── chip 交互：hover tooltip+高亮、点击选中、键盘、拖拽微调 ──
  // tooltip 现算（G6）：签名不变时不重建，hover 必须读当前 topoData，
  // 不许闭包捕获重建时的 freq/描述/PID 无限期报旧值。
  function currentNode(name) {
    var ns = (topoData && Array.isArray(topoData.nodes)) ? topoData.nodes : [];
    for (var i = 0; i < ns.length; i++) if (ns[i] && ns[i].name === name) return ns[i];
    return byName[name];
  }
  function nodeTooltipLines(d) {
    if (d.isOverflow) {
      // +N tooltip 截断展示（全名在 aria-label 与节点列表，不糊一屏）
      var shown = d.hiddenNames.slice(0, 12).join('、');
      if (d.hiddenNames.length > 12) {
        shown += ' …等共 ' + d.hiddenNames.length + ' 个（全名见节点列表）';
      }
      return [stageMeta(d.stage).label + ' · 另有 ' + d.hiddenCount + ' 个节点未显示',
              shown];
    }
    var n = currentNode(d.name) || {};
    var topics = Array.isArray(n.topics) ? n.topics : [];
    var pub = 0, sub = 0;
    topics.forEach(function(t) {
      var r = endpointRoleFromCaps(t);
      if (r === 'pub' || r === 'pubsub') pub++;
      if (r === 'sub' || r === 'pubsub') sub++;
    });
    var degree = 0;
    _cachedAggregateLinks((topoData && topoData.nodes) || []).forEach(function(l) {
      if (l.source === d.name || l.target === d.name) degree++;
    });
    var ap = _alivePresentation(n);
    var lines = [d.fullName + '（' + stageMeta(d.stage).label + '）'];
    if (n.description) lines.push(n.description);
    lines.push(ap.label + ' · PID ' + (n.pid || '—') +
      (n.version ? ' · v' + n.version : ''));
    lines.push('发布 ' + pub + ' · 订阅 ' + sub + ' · 话题 ' + topics.length +
      ' · 链路 ' + degree);
    return lines;
  }
  var dragMoved = false;
  chipSel
    .on('mouseenter', function(e, d) {
      if (!d.isOverflow) { _topoHoverName = d.name; applyHighlight(); }
      showTooltip(nodeTooltipLines(d), e.clientX, e.clientY);
    })
    .on('mousemove', function(e, d) {
      // 跟随鼠标但不重建内容
      var r = el.getBoundingClientRect();
      var x = Math.min(e.clientX - r.left + 14, Math.max(4, cw - tooltip.offsetWidth - 6));
      var y = Math.min(e.clientY - r.top + 12, Math.max(4, ch - tooltip.offsetHeight - 6));
      tooltip.style.left = Math.max(4, x) + 'px';
      tooltip.style.top = Math.max(4, y) + 'px';
    })
    .on('mouseleave', function() {
      _topoHoverName = null; applyHighlight();
      if (_topoPinnedTooltip) {
        showTooltip(_topoPinnedTooltip.lines, _topoPinnedTooltip.x, _topoPinnedTooltip.y);
      } else hideTooltip();
    })
    .on('focus', function(e, d) {
      if (!d.isOverflow) { _topoHoverName = d.name; applyHighlight(); }
    })
    .on('blur', function() { _topoHoverName = null; applyHighlight(); })
    .on('keydown', function(e, d) {
      if (gameMode) return;   // 接管键盘域：空格是急刹，不选节点（R3）
      if (d.isOverflow) return;
      if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); selectNode(d.name); }
    })
    .on('click', function(e, d) {
      e.stopPropagation();
      if (dragMoved) { dragMoved = false; return; }
      if (d.isOverflow) return;
      _topoPinnedEdge = null; _topoPinnedTooltip = null; hideTooltip();
      selectNode(d.name);
    })
    .on('dblclick', function(e) {
      // chip 上双击不触发 svg 复位（否则先 toggle 两次再复位，语义混乱）
      e.stopPropagation(); e.preventDefault();
    })
    .call(d3.drag()
      .filter(function(e, d) { return !d.isOverflow; })
      .on('start', function() { dragMoved = false; })
      .on('drag', function(e, d) {
        var o = _topoDragOffsets[d.name] || { dx: 0, dy: 0 };
        o.dx += e.dx; o.dy += e.dy;
        // 拖拽边界钳制：chip 不许拖出容器丢节点（复位才找得回）
        o.dx = Math.max(-d.x, Math.min(cw - d.w - d.x, o.dx));
        o.dy = Math.max(-d.y, Math.min(layoutH - d.h - d.y, o.dy));
        if (Math.abs(o.dx) + Math.abs(o.dy) > 3) dragMoved = true;
        _topoDragOffsets[d.name] = o;
        var p = posOf(d);
        d3.select(this).attr('transform', 'translate(' + p.x + ',' + p.y + ')');
        drawEdges();
      })
      .on('end', function() {
        // 拖后不自动重排，偏移保留至重置；chip 外松手时 click 不落在
        // chip 上，dragMoved 残留会吞掉下一次真点击——延时清零
        // （同 chip 的 click 在 mouseup 后同步派发，先于此定时器消费）。
        if (dragMoved) setTimeout(function() { dragMoved = false; }, 60);
      })
    );

  // 边 hover/click：话题列表 + 当前 freq 现算（有才显示，不吃重建快照）。
  // E-M1：边点击钉住高亮两端 chip + tooltip（不冒泡关详情），
  // 再点同边/空白/Esc 解除；hover 离开恢复钉住 tooltip。
  function edgeTooltipLines(d) {
    var freqNow = Object.create(null);
    var mts = (topoData && topoData.metrics && Array.isArray(topoData.metrics.topics))
      ? topoData.metrics.topics : [];
    mts.forEach(function(t) {
      if (t && t.topic && typeof t.freq === 'number') freqNow[t.topic] = t.freq;
    });
    var lines = [d.source + ' → ' + d.target + '（' + d.count + ' 话题）'];
    d.topics.slice(0, 8).forEach(function(t) {
      lines.push(t + (freqNow[t] != null ? ' · ' + freqNow[t] + ' Hz' : ''));
    });
    if (d.topics.length > 8) lines.push('…共 ' + d.topics.length + ' 个话题');
    return lines;
  }
  edgeHitSel
    .on('mouseenter', function(e, d) {
      edgeSel.filter(function(x) { return x === d; }).classed('is-hl', true)
        .attr('marker-end', 'url(#topo-arrow-hl)');
      showTooltip(edgeTooltipLines(d), e.clientX, e.clientY);
    })
    .on('mouseleave', function() {
      applyHighlight();
      if (_topoPinnedTooltip) {
        showTooltip(_topoPinnedTooltip.lines, _topoPinnedTooltip.x, _topoPinnedTooltip.y);
      } else hideTooltip();
    })
    .on('click', function(e, d) {
      e.stopPropagation();
      if (dragMoved) { dragMoved = false; return; }
      if (_topoPinnedEdge && _topoPinnedEdge.source === d.source &&
          _topoPinnedEdge.target === d.target) {
        _topoPinnedEdge = null; _topoPinnedTooltip = null;
        hideTooltip(); applyHighlight();
        return;
      }
      _topoPinnedEdge = { source: d.source, target: d.target };
      _topoPinnedTooltip = { lines: edgeTooltipLines(d), x: e.clientX, y: e.clientY };
      applyHighlight();
      showTooltip(_topoPinnedTooltip.lines, e.clientX, e.clientY);
    })
    .on('dblclick', function(e) { e.stopPropagation(); e.preventDefault(); });

  svg.on('click', function() {
    // 点击拓扑空白：先解除钉住边（E-M1），无钉住时与 X/Esc 同一条
    // closeDetail 路径（无选中也关面板，详情可能由节点列表/话题矩阵
    // 打开；无面板无选中时 closeDetail 空转）
    if (dragMoved) { dragMoved = false; return; }
    if (_clearTopoPinnedEdge()) return;
    closeDetail();
  });

  // ── zoom/pan：E-M5 普通滚轮放行页面滚动，Ctrl/Cmd+滚轮才缩放
  // （d3 filter 返回 false 时不 preventDefault，页面照常滚）；
  // chip 上拖拽不触发 pan，拖空白平移。──
  _topoZoom = d3.zoom().scaleExtent([0.4, 2.5])
    .filter(function(e) {
      if (e.type === 'wheel') return !!(e.ctrlKey || e.metaKey);
      return !(e.target.closest && e.target.closest('.topo-chip'));
    })
    .on('zoom', function(e) {
      _topoTransform = e.transform;
      if (e.sourceEvent) _topoUserZoomed = true;
      g.attr('transform', e.transform);
    });
  svg.call(_topoZoom);
  svg.on('dblclick.zoom', null);
  svg.on('dblclick', function(e) {
    if (e.target.closest && e.target.closest('.topo-chip,.topo-edge-hit')) return;
    e.preventDefault(); _topoResetView();
  });
  if (_topoUserZoomed && _topoTransform) {
    svg.call(_topoZoom.transform, _topoTransform);
  }

  // ── 图例条（底部预留区，不遮挡节点）+ 重置按钮 ──
  var legend = document.createElement('div');
  legend.className = 'topo-legend';
  var legendText = document.createElement('span');
  // E-M5 图例写明滚轮语义；小窗只留操作语义（状态色靠徽标/点色自明），
  // 保证 900px 下不被省略号吃掉关键信息。
  legendText.textContent = cw < 1100
    ? 'Ctrl+滚轮缩放 · 滚轮滚动页面 · 拖空白平移 · 双击/R 复位 · 点边钉住链路'
    : 'Ctrl+滚轮缩放 · 滚轮滚动页面 · 拖空白平移 · 双击空白/R 复位 · 点边钉住链路 · 状态点 绿=实时 琥珀=陈旧 红=离线/断连 紫=演示 · 右侧数字=话题数 · 边宽=话题数 箭头=发布→订阅';
  var resetBtn = document.createElement('button');
  resetBtn.type = 'button';
  resetBtn.className = 'topo-reset-btn';
  resetBtn.textContent = '⟲ 复位布局';
  resetBtn.addEventListener('click', function(e) { e.stopPropagation(); _topoResetView(); });
  legend.appendChild(legendText);
  legend.appendChild(resetBtn);
  el.appendChild(legend);

  // 钉住边 tooltip 重建后恢复（锚点取边中点，不吃旧 client 坐标）
  if (_topoPinnedEdge) {
    var pinnedLink = links.filter(function(l) {
      return l.source === _topoPinnedEdge.source && l.target === _topoPinnedEdge.target;
    })[0];
    if (pinnedLink) {
      var ep = edgePath(posOf(itemByName[pinnedLink.source]),
                        posOf(itemByName[pinnedLink.target]));
      var rect2 = el.getBoundingClientRect();
      _topoPinnedTooltip = { lines: edgeTooltipLines(pinnedLink),
                             x: rect2.left + ep.mx, y: rect2.top + ep.my };
      showTooltip(_topoPinnedTooltip.lines, _topoPinnedTooltip.x, _topoPinnedTooltip.y);
    }
  }
  // G-M1：签名重建后详情面板按当前 topoData 重渲染（alive/PID/话题
  // 变化不留快照）；选中已消失已在上方 closeDetail。
  _refreshDetailIfOpen();

  // 重建前聚焦的 chip 还原焦点（键盘操作不因签名重建丢焦点）
  if (_focusedChipName) {
    var again = null;
    el.querySelectorAll('.topo-chip').forEach(function(c) {
      if (c.getAttribute('data-name') === _focusedChipName) again = c;
    });
    if (again) again.focus({ preventScroll: true });
  }
}

// ═══════════════════════════════════════════════════════════════
// Demo data
// ═══════════════════════════════════════════════════════════════
function doSimulate() {
  /* demo 数据显式标 source:'demo'：新鲜度判读据此报演示模式并显示
   * 水印，不参与 live 判读、不污染推进基线；连上真服务器后真数据
   * 自然覆盖。后台波动循环只在真 demo 态运行（见 boot 处）。 */
  topoData = {
    source: 'demo',
    // demo 话题显式 role pub/sub（与 endpoints 同口径）：订阅端 freq=0，
    // 靠 freq 推断会判 unknown 致拓扑零边；不恢复推断兜底，数据自带角色。
    nodes: [
      {name:"monitor",pid:9001,alive:true,caps:0,topics:[{topic:"monitor/sysmon",role:"pub",freq:5}]},
      {name:"flowsim",pid:9002,alive:true,caps:1,topics:[{topic:"sim/state",role:"pub",freq:100},{topic:"perception/raw",role:"pub",freq:20}]},
      {name:"sensor_sim",pid:9003,alive:true,caps:1,topics:[{topic:"sensor/lidar",role:"pub",freq:20},{topic:"sensor/camera",role:"pub",freq:20},{topic:"sensor/gps",role:"pub",freq:10}]},
      {name:"perception",pid:9004,alive:true,caps:9,topics:[{topic:"sensor/lidar",role:"sub",freq:0},{topic:"sensor/camera",role:"sub",freq:0},{topic:"perception/detection",role:"pub",freq:20}]},
      {name:"object_tracker",pid:9005,alive:true,caps:1,topics:[{topic:"perception/detection",role:"sub",freq:0},{topic:"perception/tracked_objects",role:"pub",freq:20}]},
      {name:"situation",pid:9006,alive:true,caps:2,topics:[{topic:"perception/tracked_objects",role:"sub",freq:0},{topic:"situation/assessment",role:"pub",freq:10}]},
      {name:"behavior",pid:9007,alive:true,caps:2,topics:[{topic:"situation/assessment",role:"sub",freq:0},{topic:"behavior/command",role:"pub",freq:10}]},
      {name:"planning",pid:9008,alive:true,caps:2,topics:[{topic:"behavior/command",role:"sub",freq:0},{topic:"planning/trajectory",role:"pub",freq:10}]},
      {name:"control",pid:9009,alive:true,caps:2,topics:[{topic:"planning/trajectory",role:"sub",freq:0},{topic:"control/cmd",role:"pub",freq:100}]},
      {name:"safety_guard",pid:9010,alive:true,caps:1,topics:[{topic:"control/cmd",role:"sub",freq:0},{topic:"safety/alert",role:"pub",freq:10}]}
    ],
    metrics: {
      bus:{published:1250,delivered:2480,dropped:0},
      transport:{local_pub:1250,remote_pub:0},
      scheduler:{tasks:10,mode:"CHOREO"},
      latency:{avg_us:145,p50_us:120,p99_us:450},
      driver_mode:"ACC",
      vehicle:{speed:28.5,target_speed:33.0,throttle:0.92,brake:0,x:65.0,error:4.5},
      sysmon:{
        cpu_total_pct:38.4, mem_used_pct:58.2,
        mem_used_kb:19500000, mem_total_kb:33554432,
        load1:2.1, load5:1.9, load15:1.7, cpu_count:16,
        procs:[
          {pid:9001,name:"monitor",cpu_pct:3.2,rss_kb:122880,thread_count:3,threads:[
            {tid:91001,name:"main",cpu_pct:1.0,state:"R"},
            {tid:91002,name:"sysmon",cpu_pct:1.4,state:"S"},
            {tid:91003,name:"httpd",cpu_pct:0.8,state:"S"}]},
          {pid:9002,name:"flowsim",cpu_pct:12.5,rss_kb:870400,thread_count:4,threads:[
            {tid:92001,name:"sim_loop",cpu_pct:6.0,state:"R"},
            {tid:92002,name:"physics",cpu_pct:4.2,state:"R"},
            {tid:92003,name:"render",cpu_pct:1.5,state:"S"},
            {tid:92004,name:"io",cpu_pct:0.8,state:"S"}]},
          {pid:9003,name:"sensor_sim",cpu_pct:8.0,rss_kb:307200,thread_count:3,threads:[
            {tid:93001,name:"lidar",cpu_pct:4.0,state:"R"},
            {tid:93002,name:"camera",cpu_pct:3.0,state:"R"},
            {tid:93003,name:"gps",cpu_pct:1.0,state:"S"}]},
          {pid:9004,name:"perception",cpu_pct:22.0,rss_kb:1228800,thread_count:4,threads:[
            {tid:94001,name:"lidar_pipe",cpu_pct:8.0,state:"R"},
            {tid:94002,name:"camera_pipe",cpu_pct:7.0,state:"R"},
            {tid:94003,name:"bev",cpu_pct:5.0,state:"R"},
            {tid:94004,name:"fusion",cpu_pct:2.0,state:"S"}]},
          {pid:9005,name:"object_tracker",cpu_pct:9.5,rss_kb:512000,thread_count:3,threads:[
            {tid:95001,name:"tracker",cpu_pct:5.0,state:"R"},
            {tid:95002,name:"kalman",cpu_pct:3.0,state:"R"},
            {tid:95003,name:"gating",cpu_pct:1.5,state:"S"}]},
          {pid:9006,name:"situation",cpu_pct:6.2,rss_kb:409600,thread_count:3,threads:[
            {tid:96001,name:"rule_match",cpu_pct:3.0,state:"R"},
            {tid:96002,name:"risk_net",cpu_pct:2.2,state:"R"},
            {tid:96003,name:"assess",cpu_pct:1.0,state:"S"}]},
          {pid:9007,name:"behavior",cpu_pct:4.8,rss_kb:358400,thread_count:3,threads:[
            {tid:97001,name:"fsm",cpu_pct:2.0,state:"R"},
            {tid:97002,name:"route",cpu_pct:1.6,state:"S"},
            {tid:97003,name:"cmd",cpu_pct:1.2,state:"S"}]},
          {pid:9008,name:"planning",cpu_pct:15.0,rss_kb:921600,thread_count:3,threads:[
            {tid:98001,name:"traj_opt",cpu_pct:9.0,state:"R"},
            {tid:98002,name:"rule_check",cpu_pct:4.0,state:"R"},
            {tid:98003,name:"pub",cpu_pct:2.0,state:"S"}]},
          {pid:9009,name:"control",cpu_pct:5.5,rss_kb:256000,thread_count:3,threads:[
            {tid:99001,name:"pid",cpu_pct:2.5,state:"R"},
            {tid:99002,name:"stanley",cpu_pct:2.0,state:"R"},
            {tid:99003,name:"safety_mon",cpu_pct:1.0,state:"S"}]},
          {pid:9010,name:"safety_guard",cpu_pct:3.0,rss_kb:153600,thread_count:3,threads:[
            {tid:91010,name:"guard_main",cpu_pct:1.2,state:"R"},
            {tid:91011,name:"ttc_mon",cpu_pct:1.0,state:"S"},
            {tid:91012,name:"lane_mon",cpu_pct:0.8,state:"S"}]}
        ]
      },
      topics: [
        {topic:"monitor/sysmon",pub:5,del:50,drop:0,lat_us:30,freq:5.0,subs:1,reliability:"reliable",deadline_ms:0,transport:"shm"},
        {topic:"sim/state",pub:100,del:100,drop:0,lat_us:20,freq:100,subs:1,reliability:"best_effort",deadline_ms:0,transport:"shm"},
        {topic:"perception/raw",pub:500,del:500,drop:0,lat_us:90,freq:20,subs:1,reliability:"best_effort",deadline_ms:0,transport:"shm"},
        {topic:"sensor/lidar",pub:500,del:1000,drop:0,lat_us:145,freq:20,subs:2,reliability:"best_effort",deadline_ms:0,transport:"shm"},
        {topic:"sensor/camera",pub:500,del:500,drop:0,lat_us:95,freq:20,subs:1,reliability:"best_effort",deadline_ms:0,transport:"shm"},
        {topic:"sensor/gps",pub:250,del:250,drop:0,lat_us:40,freq:10,subs:1,reliability:"reliable",deadline_ms:0,transport:"shm"},
        {topic:"perception/detection",pub:500,del:1000,drop:0,lat_us:130,freq:20,subs:2,reliability:"best_effort",deadline_ms:0,transport:"shm"},
        {topic:"perception/tracked_objects",pub:500,del:1500,drop:0,lat_us:110,freq:20,subs:3,reliability:"reliable",deadline_ms:100,transport:"shm"},
        {topic:"situation/assessment",pub:250,del:500,drop:0,lat_us:80,freq:10,subs:2,reliability:"reliable",deadline_ms:100,transport:"shm"},
        {topic:"behavior/command",pub:250,del:500,drop:0,lat_us:75,freq:10,subs:1,reliability:"reliable",deadline_ms:20,transport:"dds"},
        {topic:"planning/trajectory",pub:200,del:200,drop:0,lat_us:85,freq:10,subs:1,reliability:"reliable",deadline_ms:20,transport:"dds"},
        {topic:"control/cmd",pub:1000,del:1000,drop:0,lat_us:35,freq:100,subs:1,reliability:"reliable",deadline_ms:10,transport:"dds"},
        {topic:"safety/alert",pub:250,del:250,drop:0,lat_us:25,freq:10,subs:1,reliability:"reliable",deadline_ms:0,transport:"shm"}
      ]
    },
    endpoints: [
      {node:"monitor",topic:"monitor/sysmon",role:"pub",type_id:"0x000000a1",freq:5.0},
      {node:"flowsim",topic:"sim/state",role:"pub",type_id:"0x000000a2",freq:100},
      {node:"flowsim",topic:"perception/raw",role:"pub",type_id:"0x000000a3",freq:20},
      {node:"sensor_sim",topic:"sensor/lidar",role:"pub",type_id:"0xd712aa51",freq:20},
      {node:"sensor_sim",topic:"sensor/camera",role:"pub",type_id:"0x4A1B0C2D",freq:20},
      {node:"sensor_sim",topic:"sensor/gps",role:"pub",type_id:"0x0596b0b7",freq:10},
      {node:"perception",topic:"sensor/lidar",role:"sub",type_id:"0xd712aa51",freq:0},
      {node:"perception",topic:"sensor/camera",role:"sub",type_id:"0x4A1B0C2D",freq:0},
      {node:"perception",topic:"perception/detection",role:"pub",type_id:"0x000000b1",freq:20},
      {node:"object_tracker",topic:"perception/detection",role:"sub",type_id:"0x000000b1",freq:0},
      {node:"object_tracker",topic:"perception/tracked_objects",role:"pub",type_id:"0x000000b2",freq:20},
      {node:"situation",topic:"perception/tracked_objects",role:"sub",type_id:"0x000000b2",freq:0},
      {node:"situation",topic:"situation/assessment",role:"pub",type_id:"0x000000c1",freq:10},
      {node:"behavior",topic:"situation/assessment",role:"sub",type_id:"0x000000c1",freq:0},
      {node:"behavior",topic:"behavior/command",role:"pub",type_id:"0x000000c2",freq:10},
      {node:"planning",topic:"behavior/command",role:"sub",type_id:"0x000000c2",freq:0},
      {node:"planning",topic:"planning/trajectory",role:"pub",type_id:"0x3A7B1C2D",freq:10},
      {node:"control",topic:"planning/trajectory",role:"sub",type_id:"0x3A7B1C2D",freq:0},
      {node:"control",topic:"control/cmd",role:"pub",type_id:"0x2d95c6d2",freq:100},
      {node:"safety_guard",topic:"control/cmd",role:"sub",type_id:"0x2d95c6d2",freq:0},
      {node:"safety_guard",topic:"safety/alert",role:"pub",type_id:"0x000000d1",freq:10}
    ]
  };
  updateAll();
  applyLiveStatus(topoData);
  document.getElementById('vehicle-card').style.display = '';
}

// ═══════════════════════════════════════════════════════════════
// SSE Connection + auto-reconnect
// ═══════════════════════════════════════════════════════════════

function startSSE() {
  if (eventSource) { eventSource.close(); eventSource = null; }
  if (sseRenewTimer) { clearTimeout(sseRenewTimer); sseRenewTimer = null; }
  if (_dataStaleTimer) { clearInterval(_dataStaleTimer); _dataStaleTimer = null; }

  // 已有新鲜度判读（live/stale/demo）时不许连接中 pill 覆盖它：
  // pill 必须与 badge/横幅同口径，链路重连不洗掉陈旧结论。
  if (!_freshnessResult || _freshnessResult.state === 'unknown' ||
      _freshnessResult.state === 'disconnected') {
    setConnStatus('warn', '● 连接中...');
  }
  _freshness.markConnecting(performance.now());
  eventSource = new EventSource(serverUrl+'/api/stream');

  // Seamless renewal: server caps each SSE stream at 300s.
  // Reopen at 270s — before server closes — so swap is invisible.
  sseRenewTimer = setTimeout(function() {
    if (!paused) startSSE();
  }, 270000);

  // 启动数据新鲜度检测（每 1s 检查一次）
  _dataStaleTimer = setInterval(_checkDataStale, 1000);

  // SSE: buffer latest raw payload; parse & render once per rAF to avoid
  // multi-message burst JSON.parse + GC micro-stutters on the main thread.
  var _pendingUpdate = false;
  var _latestSseRaw = null;
  var _lastSseAt = performance.now();
  var _prevSseTus = null;
  var _latestSseGapMs = 0;
  var _sseBurstDrops = 0;
  eventSource.onmessage = function(e) {
    if (paused) return;
    var nowSse = performance.now();
    var sseGapMs = nowSse - _lastSseAt;
    _lastSseAt = nowSse;
    // 在 SSE 接收侧按逐包提取 scene.t_us 计算真实后端仿真步长，
    // 避免 rAF 跳过中间包导致把前端渲染周期误算成「后端卡顿」。
    if (e.data) {
      var tusMatch = e.data.match(/"scene"\s*:\s*\{[^{}]*?"t_us"\s*:\s*(\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)/);
      if (tusMatch) {
        var sseTus = Number(tusMatch[1]);
        if (Number.isFinite(sseTus)) {
          if (typeof _prevSseTus === 'number') {
            _latestSseGapMs = sseTus >= _prevSseTus ? (sseTus - _prevSseTus) / 1000 : 0;
          }
          _prevSseTus = sseTus;
        }
      }
    }
    if (_pendingUpdate) _sseBurstDrops += 1;
    _latestSseRaw = e.data;
    // 收到消息只证明链路通（重置重连退避），不证明数据新鲜：
    // 新鲜度由 rAF 里 applyLiveStatus 按推进证据判读，冻结帧不重置超时。
    _reconnectDelay = 2000;
    connectRetries = 0;
    if (!_pendingUpdate) {
      _pendingUpdate = true;
      requestAnimationFrame(function() {
        _pendingUpdate = false;
        var raw = _latestSseRaw;
        _latestSseRaw = null;
        if (!raw) return;
        var t0 = performance.now();
        var parsed;
        try { parsed = JSON.parse(raw); }
        catch(err) {
          console.warn('[SSE] JSON parse failed:', err.message, 'data length:', raw ? raw.length : 0, 'first 200 chars:', (raw || '').slice(0, 200));
          return;
        }
        // 先判读本帧再收编拓扑：空帧去留用本帧结果，不用上一帧。
        topoData = _adoptTopoData(parsed, applyLiveStatus(parsed));
        updateAll();
        var rafMs = performance.now() - t0;
        _updateDiagChip(_latestSseGapMs, sseGapMs, rafMs, _sseBurstDrops);
      });
    }
  };

  eventSource.onerror = function() {
    if (_freshness.getState() === 'demo') setConnStatus('warn','● 重连中...');
    else _renderFreshness(_freshness.markDisconnected(performance.now()), { pillText: '● 重连中...' });
    if (eventSource) { eventSource.close(); eventSource = null; }
    if (sseRenewTimer) { clearTimeout(sseRenewTimer); sseRenewTimer = null; }
    if (_dataStaleTimer) { clearInterval(_dataStaleTimer); _dataStaleTimer = null; }
    if (reconnectTimer) clearTimeout(reconnectTimer);
    reconnectTimer = setTimeout(tryReconnect, _reconnectDelay);
  };

  eventSource.onopen = function() {
    // 链路打开 ≠ 数据新鲜：不报绿、不重置超时，等推进证据判 live。
    // 已有 live/stale 判读时不闪烁覆盖（如 270s 无感续订）。
    var st = _freshness.getState();
    if (!_freshnessResult || st === 'disconnected' || st === 'unknown') {
      setConnStatus('warn','● 连接中 · 校验数据');
    }
    _reconnectDelay = 2000;
    connectRetries = 0;
  };
}

function tryReconnect() {
  if (paused) { reconnectTimer = setTimeout(tryReconnect, _reconnectDelay); return; }
  setConnStatus('disconnected','● 重连中...');
  // P1 顺手（R8 登记）：topology 重连探活带 body deadline，
  // 头到 body 挂也走退避重试，不许永停「重连中」。
  fetchJsonTimeout(serverUrl+'/api/topology', undefined, 5000)
    .then(function(res) {
      if (!res.data) throw new Error('topology empty');
      return res.data;
    })
    .then(function(d) {
      topoData = _adoptTopoData(d, applyLiveStatus(d));
      updateAll();
      connectRetries = 0;
      _reconnectDelay = 2000;
      startSSE();
    })
    .catch(function() {
      _reconnectDelay = Math.min(_reconnectDelay * 2, _maxReconnectDelay);
      setConnStatus('disconnected','● 重连 ('+Math.round(_reconnectDelay/1000)+'秒后)');
      reconnectTimer = setTimeout(tryReconnect, _reconnectDelay);
    });
}

async function doConnect() {
  var nextServerUrl = normalizeServerUrl(document.getElementById('url').value);
  if (gameMode && nextServerUrl !== serverUrl) {
    var previousUrl = serverUrl;
    if (gameSendTimer) {
      clearInterval(gameSendTimer);
      gameSendTimer = null;
    }
    gameKeys = {};
    try {
      await waitForGameControlIdle();
      var releaseResponse = await fetchTimeout(
        previousUrl + '/api/game/control', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({enabled:false})
      }, 3000);
      if (!releaseResponse.ok) throw new Error('HTTP ' + releaseResponse.status);
    } catch (e) {
      reportDiag('game-release', e);
      startGameControlLoop();
      document.getElementById('url').value = serverUrl;
      return;
    }
    gameMode = false;
    _syncGameToggleUI();
    applyCameraMode(_preGameCamera || 'chase', { silent: true });
    _preGameCamera = null;
  }
  if (nextServerUrl !== serverUrl) {
    // 换数据源：旧推进基线作废，避免拿上一台的 timestamp 对照判读。
    _freshness.reset(performance.now());
    _freshnessResult = null;
  }
  serverUrl = nextServerUrl;
  document.getElementById('url').value = serverUrl;
  saveState();
  if (eventSource) { eventSource.close(); eventSource = null; }
  if (reconnectTimer) { clearTimeout(reconnectTimer); reconnectTimer = null; }
  if (_dataStaleTimer) { clearInterval(_dataStaleTimer); _dataStaleTimer = null; }
  setConnStatus('warn', '● 连接中...');
  // 首帧前明确渲染 unknown（R4）：body[data-freshness] 不许缺席，
  // 否则 unknown 降级样式不生效、pill 与图名口径对不上
  if (!_freshnessResult) _renderFreshness(_freshness.tick(performance.now()));
  try {
    // 并行：/api/topology + startSSE 同时发，不串行等。
    // P1 顺手（R8 登记）：首帧带 body deadline（10s，慢启动
    // 留余量），头到 body 挂走原重试/回退，不许永停「连接中」。
    var topoRes = await fetchJsonTimeout(
      serverUrl+'/api/topology', undefined, 10000);
    var topoJson = topoRes.data;
    if (!topoJson) throw new Error('topology empty');
    topoData = _adoptTopoData(topoJson, applyLiveStatus(topoJson));
    updateAll();
    connectRetries = 0;
    _reconnectDelay = 2000;
    _originFallbackTried = false;
    // SSE 与 topology fetch 并行启动（减少一跳延迟）
    startSSE();
  } catch(err) {
    // 保存的地址可能是历史遗留（例如旧版 Python dashboard 的 8801 端口，flowmond
    // 接手后已改为 8800）。它若连不上且不是本页 origin，先回退到 origin 试一次；
    // 否则会静默掉进 doSimulate() 的演示模式，那里没有自车遥测，车会一直冻在原点。
    var pageOrigin = defaultServerUrl();
    if (!_originFallbackTried && serverUrl !== pageOrigin) {
      _originFallbackTried = true;
      var staleUrl = serverUrl;
      serverUrl = pageOrigin;
      document.getElementById('url').value = pageOrigin;
      saveState();
      setConnStatus('warn', '● 改用 ' + pageOrigin);
      toast('后端 ' + staleUrl + ' 连不上，已改用 ' + pageOrigin);
      reconnectTimer = setTimeout(doConnect, 200);
      return;
    }
    connectRetries++;
    if (connectRetries <= 3) {
      var delay = 250 * Math.pow(2, connectRetries - 1);
      setConnStatus('warn','● 重试 ('+connectRetries+'/3)');
      reconnectTimer = setTimeout(doConnect, delay);
    } else {
      setConnStatus('dead','● 离线');
      doSimulate();
    }
  }
}

function doPause() {
  paused = !paused;
  if (paused && gameMode) releaseGameMode('freshness:pause');
  if (paused && gameTogglePending) _gameReleaseIntent = '已暂停';
  document.getElementById('pause-btn').textContent = paused ? '▶ 继续' : '⏯ 暂停';
  if (!paused && _freshness.getState() !== 'demo') {
    // 恢复时暂停时长不算数据陈旧：清基线重新观察推进，先报校验中。
    _freshness.reset(performance.now());
    _freshnessResult = null;
    setConnStatus('warn', '● 连接中 · 校验数据');
  }
}

/* ═══════════════════════════════════════════════════════════════
 * 车道诊断叠加层（LaneDiagView 的 3D 图层 + 这里的判读 HUD）
 *
 * 目的：把「地图/启发式标线 · 规划参考线 · 权威车道定位 · 感知车道线」四者
 * 摆在同一屏，让"是不是感知出问题"可以直接读出来，而不是靠猜。
 * 数据来自 monitor 透传的 metrics.planning_debug / lane_match / perceived_lanes；
 * 感知支路（lane_detection）是沙箱合成边界，HUD 会明确标 synthetic。
 * ═══════════════════════════════════════════════════════════════ */
var laneDiagOn = false;
var _lastLaneDiagHudMs = 0;
var _LANE_DIAG_HUD_MS = 250;     // HUD 4Hz：诊断数据本身只有 ~2Hz
var _CAR_HALF_W = 0.9;           // 半车宽（m）：判断"车轮压线"用

function setLaneDiag(on, opts) {
  laneDiagOn = !!on;
  var layerOk = setLaneDiagVisible(laneDiagOn);
  var btn = document.getElementById('lane-diag-toggle');
  if (btn) {
    btn.classList.toggle('active', laneDiagOn);
    btn.setAttribute('aria-pressed', laneDiagOn ? 'true' : 'false');
  }
  var hud = document.getElementById('lane-diag-hud');
  if (hud) hud.classList.toggle('active', laneDiagOn);
  if (laneDiagOn) updateLaneDiagHud(true);
  if (!opts || !opts.silent) {
    // 单 toast 说清（R2 P1：未就绪提示不被后一条覆盖）
    toast(laneDiagOn
      ? (layerOk ? '车道诊断叠加层：开' : '车道诊断判读 HUD：开（3D 层未就绪）')
      : '车道诊断叠加层：关');
  }
}

function toggleLaneDiag() { setLaneDiag(!laneDiagOn, null); }

function _ldSet(id, text) {
  var el = document.getElementById(id);
  if (!el || el._prevText === text) return;
  el._prevText = text;
  el.textContent = text;
}

function updateLaneDiagHud(force) {
  if (!laneDiagOn) return;
  var now = performance.now();
  if (!force && now - _lastLaneDiagHudMs < _LANE_DIAG_HUD_MS) return;
  _lastLaneDiagHudMs = now;

  var m = (topoData && topoData.metrics) || {};
  var diag = evaluateLaneDiag({
    planningDebug: m.planning_debug || null,
    laneMatch: m.lane_match || null,
    perceivedLanes: m.perceived_lanes || null,
    roadNetwork: (m.scene && m.scene.road_network) || {},
    freshness: _freshnessResult && _freshnessResult.state,
    carHalfWidthM: _CAR_HALF_W,
  });
  _ldSet('ld-ref', diag.rows.ref);
  _ldSet('ld-lat', diag.rows.lat);
  _ldSet('ld-lattice', diag.rows.lattice);
  _ldSet('ld-match', diag.rows.match);
  _ldSet('ld-match2', diag.rows.match2);
  _ldSet('ld-det', diag.rows.det);
  var vEl = document.getElementById('ld-verdict');
  if (vEl) {
    vEl.textContent = diag.verdict;
    vEl.className = 'ld-verdict' +
      (diag.tone === 'bad' ? ' bad'
        : (diag.tone === 'warn' ? ' warn'
          : (diag.tone === 'idle' ? ' idle' : '')));
  }
  // 偏移相对车道宽可视标尺：中线=车道中心，两端=车道线
  var marker = document.getElementById('ld-scale-marker');
  if (marker) {
    if (diag.offsetRatio === null) {
      marker.style.display = 'none';
    } else {
      marker.style.display = '';
      var pct = Math.max(0, Math.min(100, 50 + diag.offsetRatio * 50));
      marker.style.left = pct.toFixed(1) + '%';
    }
  }
  var scaleLabel = document.getElementById('ld-scale-label');
  if (scaleLabel) {
    scaleLabel.textContent = diag.offsetM === null
      ? '横向位置未知'
      : '横向偏移 ' + (diag.offsetM >= 0 ? '+' : '') +
        diag.offsetM.toFixed(2) + ' m（车道宽 ' + diag.laneWidthM.toFixed(1) + ' m）';
  }
}

/* ═══════════════════════════════════════════════════════════════
 * 驾驶态势 HUD（3D 视图底部常驻仪表条）
 *
 * 一眼读出"车在干什么、危不危险"：速度/巡航目标、behavior 状态、控制模式
 * （MRM/SAFE/机动）、本车道前车 gap/TTC 风险、ODD 环境提示。
 * 视图模型由 vis/hud/DrivingStatus.js 纯函数计算（有单测），这里只写 DOM。
 * 快捷键 I 开关；URL ?hud=0 默认关闭；手动驾驶模式下由 CSS 自动让位给 game-hud。
 * ═══════════════════════════════════════════════════════════════ */
var driveHudOn = true;
var _lastDriveHudMs = 0;
var _DRIVE_HUD_MS = 250;         // 4Hz：与车道诊断 HUD 同频，DOM 写入可忽略

/* HMI 专区（#hmi-card）：4Hz 限流，折叠时零开销；逻辑在 HmiModel/HmiPanel。 */
var _lastHmiMs = 0;
var _HMI_MS = 250;
function updateHmi(force) {
  var body = document.getElementById('hmi-body');
  if (!body) return;
  var card = document.getElementById('hmi-card');
  if (card && card.classList.contains('collapsed')) return;
  var now = performance.now();
  if (!force && now - _lastHmiMs < _HMI_MS) return;
  _lastHmiMs = now;
  try {
    updateHmiPanel(body, buildHmiState(topoData, _freshnessResult && _freshnessResult.state));
  } catch (e) {
    reportDiag('hmi', e);
  }
}
var _DH_TTC_FULL_S = 6;          // TTC 风险条满格对应的秒数

function setDriveHud(on, opts) {
  driveHudOn = !!on;
  var hud = document.getElementById('drive-hud');
  if (hud) hud.classList.toggle('hidden', !driveHudOn);
  if (driveHudOn) updateDriveHud(true);
  // HUD 隐藏后 --dh-h 要归零，事故时间轴才能落回底部
  _syncHudHeightVar();
  if (!opts || !opts.silent) toast(driveHudOn ? '驾驶态势 HUD：开' : '驾驶态势 HUD：关');
}

function toggleDriveHud() { setDriveHud(!driveHudOn, null); }

/* 绿色语义（tone-ok）芯片文案随新鲜度降级：陈旧/断连/校验中时
 * 「前方畅通/L3 激活」只是最后已知值，文案加限定、颜色由
 * style.css body[data-freshness] 同步转色；demo 加演示限定。
 * 非 ok 文案（告警类）不加限定——告警在陈旧时同样要醒目。 */
function _dhFreshLabel(label, tone) {
  if (tone !== 'ok' || !label) return label;
  var st = _freshnessResult && _freshnessResult.state;
  if (st === 'stale' || st === 'disconnected' || st === 'unknown') {
    return '最后已知·' + label;
  }
  if (st === 'demo') return '演示·' + label;
  return label;
}

function _dhChip(id, text, tone) {
  var el = document.getElementById(id);
  if (!el) return;
  var cls = 'dh-chip tone-' + (tone || 'idle');
  if (el._prevText !== text) {
    el._prevText = text;
    el.textContent = text;
  }
  if (el._prevCls !== cls) {
    el._prevCls = cls;
    el.className = cls;
  }
}

function _updateDiagChip(simGapMs, sseGapMs, rafMs, burstDrops) {
  var label = 'DIAG ' + rafMs.toFixed(0) + 'ms';
  var tone = 'ok';
  // 新鲜度优先：陈旧时芯片必须与 pill 一致报陈旧，不许只报 SSE 延迟
  // 甚至报 ok（D1 现场正是绿 pill + 橙延迟芯片自相矛盾）。
  var fr = _freshnessResult;
  if (fr && fr.state === 'stale') {
    var ageText = formatDataAge(fr.dataAgeSec);
    label = '数据陈旧' + (ageText ? ' ' + ageText : '');
    tone = (typeof fr.dataAgeSec === 'number' && fr.dataAgeSec > 30) ? 'crit' : 'warn';
    _dhChip('dh-diag', label, tone);
    var staleEl = document.getElementById('dh-diag');
    if (staleEl) staleEl.title = '数据新鲜度：' + freshnessReasonText(fr.reason)
      + ' | simGap=' + simGapMs.toFixed(1) + 'ms · sseGap=' + sseGapMs.toFixed(1) + 'ms';
    return;
  }
  if (fr && fr.state === 'unknown') {
    _dhChip('dh-diag', '数据校验中', 'unknown');
    return;
  }
  if (fr && fr.state === 'disconnected') {
    _dhChip('dh-diag', '连接断开', 'crit');
    return;
  }
  if (fr && fr.state === 'demo') {
    _dhChip('dh-diag', '演示数据', 'demo');
    return;
  }
  if (simGapMs > 200) {
    label = '后端卡顿 ' + Math.round(simGapMs) + 'ms';
    tone = 'crit';
  } else if (rafMs > 33) {
    label = '渲染掉帧 ' + Math.round(rafMs) + 'ms';
    tone = 'warn';
  } else if (sseGapMs > 250) {
    label = 'SSE 延迟 ' + Math.round(sseGapMs) + 'ms';
    tone = 'warn';
  }
  _dhChip('dh-diag', label, tone);
  var el = document.getElementById('dh-diag');
  if (el) {
    el.title = '实时自诊断 | simGap=' + simGapMs.toFixed(1) + 'ms · sseGap=' + sseGapMs.toFixed(1)
      + 'ms · rAF=' + rafMs.toFixed(1) + 'ms · burstSkip=' + burstDrops;
  }
}

/* HUD 根节点只切外观类（tone-xxx / tor-xxx），其它类（hidden / active）必须保留。
 * 旧实现直接 `hud.className = frame`——整串替换会把 setDriveHud 加上的
 * `hidden` 抹掉：用户按 I 关掉 HUD 后，只要数据刷新一次就自己又冒出来。
 * 现只摘掉旧的 tone-/tor- 类再挂新的。 */
function _applyHudTone(hud, frame) {
  if (!hud) return;
  Array.prototype.slice.call(hud.classList).forEach(function(c) {
    if (/^(tone-|tor-)/.test(c)) hud.classList.remove(c);
  });
  String(frame || '').split(/\s+/).forEach(function(c) {
    if (c) hud.classList.add(c);
  });
}

/* 把 HUD 实测高度写进 CSS 变量 --dh-h，供 #incident-timeline 定位避让。
 * HUD 是 flex 自适应宽度的，高度随 ODD 项/前车块换行变化（实测 105~119px），
 * 写死 bottom 值必然错位。 */
function _syncHudHeightVar() {
  var hud = document.getElementById('drive-hud');
  var host = document.getElementById('scene3d');
  if (!host) return;
  var h = 0;
  if (hud && getComputedStyle(hud).display !== 'none') {
    h = Math.round(hud.getBoundingClientRect().height) || 0;
  }
  if (host._dhH !== h) {
    host._dhH = h;
    host.style.setProperty('--dh-h', h + 'px');
  }
}

/* 只靠 updateDriveHud 里"渲染完顺手测一次"会漏：实测 1920 宽下 HUD 真实
 * 高 119px，而变量停在早先测到的 105px（内容/字体在测量之后才落定），
 * 时间轴按 105 定位 → 与 HUD 顶部重叠 6px。ResizeObserver 是唯一能在
 * HUD 盒子真正变化时被通知的原语，与谁改的内容无关。 */
function _initHudHeightObserver() {
  if (typeof ResizeObserver === 'undefined') return;
  var hud = document.getElementById('drive-hud');
  if (!hud || hud._dhObs) return;
  hud._dhObs = new ResizeObserver(function() { _syncHudHeightVar(); });
  hud._dhObs.observe(hud);
  _syncHudHeightVar();
}

function _dhWidth(id, frac) {
  var el = document.getElementById(id);
  if (!el) return;
  var w = (Math.max(0, Math.min(1, frac)) * 100).toFixed(1) + '%';
  if (el._prevW !== w) {
    el._prevW = w;
    el.style.width = w;
  }
}

function updateDriveHud(force) {
  if (!driveHudOn) return;
  var now = performance.now();
  if (!force && now - _lastDriveHudMs < _DRIVE_HUD_MS) return;
  _lastDriveHudMs = now;
  var hud = document.getElementById('drive-hud');
  if (!hud) return;

  var st = computeDrivingStatus(topoData && topoData.metrics);
  if (!st.hasData) {
    // 无数据时绿色语义芯片不许停留在初始 HTML 的「前方畅通/μ=1.00」：
    // 明确降为 idle 占位（demo/断连无数据面同样适用）。
    _dhChip('dh-risk', '—', 'idle');
    _dhChip('dh-mu', 'μ=—', 'idle');
    _applyHudTone(hud, 'tone-idle');
    _syncHudHeightVar();
    return;
  }

  /* 速度区：km/h 大字 + m/s 小字（仿真/日志都用 m/s，方便对照） */
  _ldSet('dh-kmh', st.speedKmh === null ? '--' : Math.max(0, st.speedKmh).toFixed(0));
  _ldSet('dh-ms', st.speed === null ? '-- m/s' : st.speed.toFixed(1) + ' m/s');
  var cruise = st.cruiseSpeed;
  var scale = Math.max(cruise || 0, st.speed || 0, 1) * 1.15;
  _dhWidth('dh-speed-fill', (st.speed || 0) / scale);
  var tick = document.getElementById('dh-target-tick');
  if (tick) {
    tick.style.display = cruise === null ? 'none' : '';
    if (cruise !== null) tick.style.left = ((cruise / scale) * 100).toFixed(1) + '%';
  }
  _ldSet('dh-target', cruise === null ? '目标 --'
    : '目标 ' + (cruise * 3.6).toFixed(0) + ' km/h' +
      (st.commandSpeed !== null ? ' · 指令 ' + (st.commandSpeed * 3.6).toFixed(0) : ''));

  /* 决策 / 控制 / 驾驶模式 chip */
  _dhChip('dh-beh', _dhFreshLabel(st.behavior.label, st.behavior.tone), st.behavior.tone);
  _dhChip('dh-ctl', _dhFreshLabel(st.control.label, st.control.tone), st.control.tone);
  var tlEl = document.getElementById('dh-tl');
  if (tlEl) {
    if (st.trafficLight && st.trafficLight.visible) {
      tlEl.style.display = '';
      _dhChip('dh-tl', st.trafficLight.label, st.trafficLight.tone);
    } else {
      tlEl.style.display = 'none';
    }
  }
  var drv = document.getElementById('dh-drv');
  if (drv) drv.textContent = st.driverMode || '—';

  /* L3 TOR 状态与接管指示 */
  var torEl = document.getElementById('dh-tor');
  if (torEl) {
    if (st.tor && st.tor.state && st.tor.state !== 'OFF') {
      torEl.style.display = '';
      _dhChip('dh-tor', _dhFreshLabel(st.tor.label, st.tor.tone), st.tor.tone);
      if (st.tor.state === 'TOR_REQUESTED') torEl.classList.add('dh-tor-alert');
      else if (st.tor.state === 'MRM') torEl.classList.add('dh-tor-mrm');
    } else {
      torEl.style.display = 'none';
    }
  } else if (st.tor && st.tor.state && st.tor.state !== 'OFF') {
    if (st.tor.state === 'TOR_REQUESTED' || st.tor.state === 'MRM') {
      _dhChip('dh-beh', st.tor.label, st.tor.tone);
    }
  }

  /* L3 法规与关键事件指示（Roadmap P3）*/
  var incEl = document.getElementById('dh-incident');
  if (incEl) {
    var incModel = _incidentModel;
    var hasEv = (st.l3Events && st.l3Events.length > 0) ||
      !!(incModel && incModel.hasContent);
    if (hasEv) {
      incEl.style.display = '';
      var incLabel, incTone;
      if (st.l3Events && st.l3Events.length > 0) {
        incLabel = st.l3Events[0].label || st.l3Events[0].type || '关键事件';
        incTone = st.l3Events[0].tone || 'warn';
      } else if (incModel.events.length > 0) {
        incLabel = incModel.events[0].icon + ' ' + incModel.events[0].label +
          (incModel.eventCount > 1 ? ' ×' + incModel.eventCount : '');
        incTone = incModel.status === 'fail' ? 'bad' : incModel.events[0].tone;
      } else {
        incLabel = '关键事件';
        incTone = incModel.status === 'fail' ? 'bad' : 'warn';
      }
      _dhChip('dh-incident',
        freshnessPrefix(_freshnessResult && _freshnessResult.state) + incLabel,
        incTone);
    } else {
      incEl.style.display = 'none';
    }
  }

  /* 踏板 + 方向盘 + M5 姿态与附着系数微仪表 */
  _dhWidth('dh-thr', st.throttle);
  _dhWidth('dh-brk', st.brake);
  _ldSet('dh-steer', (st.steerDeg >= 0 ? '+' : '') + st.steerDeg.toFixed(1) + '°');
  _ldSet('dh-att', st.attitudeText || 'P +0.0° · R +0.0°');
  _dhChip('dh-mu', _dhFreshLabel(st.muText || 'μ=1.00', st.isSlippery ? 'warn' : 'ok'), st.isSlippery ? 'warn' : 'ok');
  var muEl = document.getElementById('dh-mu');
  if (muEl && st.isSlippery) muEl.classList.add('dh-mu-alert');

  /* M5 规划场景/阶段徽章 + 定位模态 + P2P 4阶段进度 + BEV 感知目标数 */
  _ldSet('dh-scenario-stage', st.scenarioStageText || 'LANE_FOLLOW · CRUISE');
  var locEl = document.getElementById('dh-loc-mode');
  if (locEl) {
    if (st.p2p && st.p2p.locLabel) {
      if (locEl._prevDisp !== '') { locEl.style.display = ''; locEl._prevDisp = ''; }
      _dhChip('dh-loc-mode', st.p2p.locLabel, st.p2p.locTone);
    } else if (locEl._prevDisp !== 'none') {
      locEl.style.display = 'none';
      locEl._prevDisp = 'none';
    }
  }
  var p2pEl = document.getElementById('dh-p2p-stages');
  if (p2pEl) {
    if (st.p2p && st.p2p.isP2P) {
      if (p2pEl._prevDisp !== '') { p2pEl.style.display = ''; p2pEl._prevDisp = ''; }
      var stageSig = st.p2p.stageIndex + '|' + (st.p2p.slotText || '');
      if (p2pEl._prevSig !== stageSig) {
        p2pEl._prevSig = stageSig;
        var pills = p2pEl.querySelectorAll('span[data-stage]');
        for (var pi = 0; pi < pills.length; pi++) {
          var sIdx = Number(pills[pi].getAttribute('data-stage'));
          pills[pi].className = sIdx < st.p2p.stageIndex ? 'is-done' : (sIdx === st.p2p.stageIndex ? 'is-active' : '');
        }
        _ldSet('dh-p2p-slot', st.p2p.slotText || '');
      }
    } else if (p2pEl._prevDisp !== 'none') {
      p2pEl.style.display = 'none';
      p2pEl._prevDisp = 'none';
    }
  }
  var bevEl = document.getElementById('dh-bev-count');
  if (bevEl) {
    if (st.bevText) {
      if (bevEl._prevDisp !== '') { bevEl.style.display = ''; bevEl._prevDisp = ''; }
      if (bevEl._prevText !== st.bevText) { bevEl._prevText = st.bevText; bevEl.textContent = st.bevText; }
    } else if (bevEl._prevDisp !== 'none') {
      bevEl.style.display = 'none';
      bevEl._prevDisp = 'none';
    }
  }

  /* 前车 / TTC */
  _dhChip('dh-risk', _dhFreshLabel(st.risk.label, st.risk.tone), st.risk.tone);
  _ldSet('dh-src', '源: ' + st.perceptionSource);
  var lead = st.lead;
  _ldSet('dh-gap', lead ? lead.gap.toFixed(1) + ' m' : '—');
  _ldSet('dh-ttc', (lead && Number.isFinite(lead.ttc)) ? lead.ttc.toFixed(1) + ' s' : '∞');
  _ldSet('dh-lane', st.lane ? (st.lane.index + '/' + st.lane.count) : '--');
  _dhWidth('dh-ttc-fill', (lead && Number.isFinite(lead.ttc)) ? lead.ttc / _DH_TTC_FULL_S : 1);

  /* ODD 环境提示 */
  _dhChip('dh-odd', _dhFreshLabel(st.odd.label, st.odd.tone), st.odd.tone);
  var oddEl = document.getElementById('dh-odd-items');
  if (oddEl) {
    var sig = st.odd.items.map(function(it) { return it.tone + ':' + it.label; }).join('|');
    if (oddEl.dataset.sig !== sig) {
      oddEl.dataset.sig = sig;
      oddEl.textContent = '';
      st.odd.items.forEach(function(it) {
        var span = document.createElement('span');
        span.className = 'tone-' + it.tone;
        span.textContent = it.label;
        oddEl.appendChild(span);
      });
    }
  }

  /* 整条 HUD 边框按最高严重度发光：碰撞风险 / MRM / TOR > 注意 / 安全介入 */
  var tones = [st.risk.tone, st.control.tone, st.behavior.tone];
  if (st.tor && st.tor.state && st.tor.state !== 'OFF') {
    tones.push(st.tor.tone);
  }
  var frame = tones.indexOf('bad') >= 0 ? 'tone-bad' : (tones.indexOf('warn') >= 0 ? 'tone-warn' : 'tone-ok');
  if (st.tor && st.tor.state === 'TOR_REQUESTED') frame += ' tor-alert';
  else if (st.tor && st.tor.state === 'MRM') frame += ' tor-mrm';
  _applyHudTone(hud, frame);
  _syncHudHeightVar();
}

// ═══════════════════════════════════════════════════════════════
// 事故与 EDR 事件时间轴（Roadmap P3）
// ═══════════════════════════════════════════════════════════════
var _lastIncidentTrace = null;
var _incidentModel = null;
var _incidentTraceFetching = false;
var _lastIncidentTraceFetchMs = 0;
var _INCIDENT_POLL_MS = 3000;
var _incidentDismissedSig = '';
var _incidentFilter = 'all';
var _incidentSelectedKey = '';
var _incidentRenderSig = '';     // 签名未变不重建 DOM（保键盘焦点，R2）
var _incidentFetchWarn = false;  // 轮询失败标注（空态也要标，防假阴性）

function dismissIncidentTimeline() {
  var timeline = document.getElementById('incident-timeline');
  if (timeline) {
    timeline.style.display = 'none';
    timeline.classList.remove('incident-open');
  }
  if (_incidentModel) _incidentDismissedSig = _incidentModel.signature;
}

function setIncidentFilter(filter) {
  _incidentFilter = filter;
  if (_lastIncidentTrace) renderIncidentTimeline(_lastIncidentTrace, true);
}

function _selectIncidentEvent(ev, statusText) {
  _incidentSelectedKey = ev.key || (ev.type + '@' + (ev.tSec === null ? '?' : ev.tSec));
  if (statusText) {
    statusText.textContent = '[' + ev.label + ' @ ' +
      incidentEventTimeLabel(_incidentModel, ev) + '] ' +
      (ev.reason || ev.state || ev.type);
    statusText.title = statusText.textContent;
  }
  document.querySelectorAll('#incident-markers .incident-marker, ' +
    '#incident-events-list .incident-event-btn').forEach(function (el) {
    el.classList.toggle('selected', el.dataset.evKey === _incidentSelectedKey);
  });
}

async function fetchIncidentTrace(force) {
  if (_incidentTraceFetching && !force) return;
  var now = performance.now();
  if (!force && now - _lastIncidentTraceFetchMs < _INCIDENT_POLL_MS) return;
  _lastIncidentTraceFetchMs = now;
  _incidentTraceFetching = true;
  var btn = document.getElementById('incident-trace-btn');
  var chipBtn = document.getElementById('incident-entry-btn');
  if (force) {
    _incidentDismissedSig = '';
    _incidentRenderSig = '';
    if (btn) { btn.disabled = true; btn.textContent = '⟳ 追溯中…'; }
    if (chipBtn) chipBtn.disabled = true;
  }
  try {
    // 单 deadline 覆盖响应头+body（R8，R2 P1 守卫扩围）：
    // body 挂起也超时，finally 必复位 _incidentTraceFetching
    // 与 force 按钮，非 force 轮询不许被永久挡住静默死亡。
    var res = await fetchJsonTimeout(serverUrl + '/api/incident/trace',
      undefined, INCIDENT_TRACE_TIMEOUT_MS);
    if (!res.response.ok) throw new Error('HTTP ' + res.response.status);
    var data = res.data;
    if (!data || !data.ok) throw new Error('诊断接口无可用轨迹');
    _lastIncidentTrace = data;
    _incidentModel = normalizeIncidentTrace(data);
    _incidentFetchWarn = false;
    renderIncidentTimeline(data, !!force);
    if (force && !_incidentModel.hasContent) {
      toast('诊断追溯：未发现事故或 L3 事件');
    }
  } catch (e) {
    _incidentFetchWarn = true;
    if (force) {
      toast((e && e.name === 'TimeoutError'
        ? '诊断追溯超时，未确认' : '诊断追溯请求失败（服务未就绪）') +
        (_incidentModel && _incidentModel.hasContent ? '，显示上次结果' : ''));
      if (_lastIncidentTrace) {
        _incidentRenderSig = '';
        renderIncidentTimeline(_lastIncidentTrace, true);
      }
    } else if (_incidentModel && _incidentModel.hasContent) {
      var statusText = document.getElementById('incident-status-text');
      if (statusText && !statusText.dataset.fetchWarn) {
        statusText.dataset.fetchWarn = '1';
        statusText.textContent = '追溯接口暂不可达 · 显示上次结果';
      }
    } else {
      // 空态轮询失败也要标注，防假阴性（R2 P1）：入口钮变警示
      var entry = document.getElementById('incident-entry-btn');
      if (entry) {
        entry.textContent = '⚠ 事件追溯不可达';
        entry.classList.add('warn');
      }
    }
  } finally {
    _incidentTraceFetching = false;
    if (btn) { btn.disabled = false; btn.textContent = '⟳ 诊断追溯'; }
    if (chipBtn) chipBtn.disabled = false;
  }
}

function renderIncidentTimeline(traceData, forceOpen) {
  var timeline = document.getElementById('incident-timeline');
  if (!timeline) return;
  var model = normalizeIncidentTrace(traceData);
  _incidentModel = model;
  var entry = document.getElementById('incident-entry-btn');
  if (entry && !_incidentFetchWarn) {
    entry.textContent = model.hasContent
      ? '⏱ 事件 ' + model.eventCount : '⏱ 事件追溯';
    entry.classList.toggle('warn', model.status === 'fail');
  }
  if (!model.hasContent) {
    timeline.style.display = 'none';
    timeline.classList.remove('has-incident');
    timeline.classList.remove('incident-open');
    _incidentRenderSig = '';
    return;
  }
  if (!forceOpen && _incidentDismissedSig &&
      _incidentDismissedSig === model.signature) {
    return;
  }
  // 签名未变不重建 DOM：3s 轮询不许打断键盘定位/焦点/滚动（R2）
  var renderSig = model.signature + '|' + _incidentFilter + '|' +
    (_incidentFetchWarn ? 'warn' : '');
  if (!forceOpen && renderSig === _incidentRenderSig &&
      timeline.style.display !== 'none') {
    // 新鲜度变化只更新前缀文案，不重建 DOM 打断键盘焦点
    var pfx = freshnessPrefix(_freshnessResult && _freshnessResult.state);
    var chipEl = document.getElementById('incident-chip');
    if (chipEl && model.primaryEvent) {
      chipEl.textContent = pfx + model.primaryEvent.icon + ' ' +
        model.primaryEvent.label + (model.eventCount > 1
          ? ' · 共 ' + model.eventCount + ' 事件' : '');
    }
    return;
  }
  _incidentRenderSig = renderSig;
  timeline.style.display = '';
  timeline.classList.add('incident-open');
  // 红态语义：真事故或 fail 判词（与证据口径对齐）
  timeline.classList.toggle('has-incident',
    model.hasIncident || model.status === 'fail');
  var freshState = _freshnessResult && _freshnessResult.state;
  var prefix = freshnessPrefix(freshState);

  var chip = document.getElementById('incident-chip');
  if (chip) {
    var head = model.primaryEvent;
    chip.textContent = prefix + (head
      ? head.icon + ' ' + head.label + (model.eventCount > 1
          ? ' · 共 ' + model.eventCount + ' 事件' : '')
      : (model.status === 'fail' ? '❌ 判词失败' : '事故摘要'));
    chip.className = 'dh-chip tone-' + (model.status === 'fail' ? 'bad' : 'warn');
  }

  var statusText = document.getElementById('incident-status-text');
  if (statusText) {
    if (_incidentFetchWarn) {
      statusText.dataset.fetchWarn = '1';
      statusText.textContent = '追溯接口暂不可达 · 显示上次结果';
    } else {
      delete statusText.dataset.fetchWarn;
      statusText.textContent = prefix + (incidentVerdictText(model.primaryVerdict) ||
        (model.primaryEvent
          ? model.primaryEvent.label + '事件，见事件列表'
          : '存在 L3 法规事件，见事件列表'));
    }
    statusText.title = model.verdicts.join('\n');
  }

  var filtersEl = document.getElementById('incident-filters');
  if (filtersEl) {
    filtersEl.textContent = '';
    var cats = ['all'];
    model.events.forEach(function (ev) {
      if (cats.indexOf(ev.category) < 0) cats.push(ev.category);
    });
    if (cats.indexOf(_incidentFilter) < 0) _incidentFilter = 'all';
    var catLabels = { all: '全部', collision: '碰撞', departure: '出路沿',
      tor: 'TOR', mrm: 'MRM', other: '其他' };
    cats.forEach(function (cat) {
      var n = filterIncidentEvents(model.events, cat).length;
      var b = document.createElement('button');
      b.type = 'button';
      b.className = 'incident-filter-btn' + (cat === _incidentFilter ? ' active' : '');
      b.setAttribute('aria-pressed', cat === _incidentFilter ? 'true' : 'false');
      b.textContent = catLabels[cat] + ' ' + n;
      b.addEventListener('click', function () { setIncidentFilter(cat); });
      filtersEl.appendChild(b);
    });
  }

  var visible = filterIncidentEvents(model.events, _incidentFilter);

  var axisEl = document.getElementById('incident-axis');
  if (axisEl) {
    axisEl.textContent = '';
    var labels = incidentAxisLabels(model);
    ['left', 'mid', 'right'].forEach(function (k) {
      var span = document.createElement('span');
      span.textContent = labels[k];
      axisEl.appendChild(span);
    });
  }

  var markersContainer = document.getElementById('incident-markers');
  if (markersContainer) {
    markersContainer.textContent = '';
    // 轴断裂标记（R3 单断点，R6 多段）：每段边界一个 ‖，跨段
    // 距离不代表真实间隔，位置语义明示。
    var axisBreaks = Array.isArray(model.axisBreaks) && model.axisBreaks.length
      ? model.axisBreaks
      : (model.axisBreak ? [model.axisBreak] : []);
    axisBreaks.forEach(function (axisBreak) {
      var brk = document.createElement('span');
      brk.className = 'incident-axis-break';
      brk.style.left = axisBreak.pct.toFixed(1) + '%';
      brk.textContent = '‖';
      brk.title = '时钟切换：左侧相对秒，右侧仿真时钟（相对段首），跨段间隔不代表真实时长';
      markersContainer.appendChild(brk);
    });
    visible.forEach(function (ev) {
      var pct = incidentEventPct(model, ev);
      if (pct === null) return;
      var m = document.createElement('button');
      m.type = 'button';
      m.className = 'incident-marker ev-' + ev.category;
      m.style.left = pct.toFixed(1) + '%';
      m.textContent = ev.icon;
      m.dataset.evKey = ev.key;
      m.title = ev.label + ' @ ' + incidentEventTimeLabel(model, ev) +
        (ev.state ? ' (' + ev.state + ')' : '') +
        (ev.reason ? ' — ' + ev.reason : '');
      m.setAttribute('aria-label', m.title);
      m.addEventListener('click', function (e) {
        e.stopPropagation();
        _selectIncidentEvent(ev, statusText);
      });
      markersContainer.appendChild(m);
    });
  }

  var listContainer = document.getElementById('incident-events-list');
  if (listContainer) {
    var scrollTop = listContainer.scrollTop;
    listContainer.textContent = '';
    // 列表全量可滚动（R2：不再 slice(0,8) 与「全量」宣称矛盾）
    visible.forEach(function (ev) {
      var tag = document.createElement('button');
      tag.type = 'button';
      tag.className = 'dh-chip incident-event-btn tone-' + ev.tone;
      tag.dataset.evKey = ev.key;
      tag.textContent = ev.icon + ' ' + ev.label +
        (ev.state ? ' ' + ev.state : '') +
        ' (' + incidentEventTimeLabel(model, ev) + ')';
      tag.title = ev.reason || ev.state || ev.type;
      tag.addEventListener('click', function () {
        _selectIncidentEvent(ev, statusText);
      });
      listContainer.appendChild(tag);
    });
    if (!visible.length) {
      var none = document.createElement('span');
      none.className = 'dh-chip tone-idle';
      none.textContent = model.status === 'fail'
        ? '判词失败（无事件条目，见上方判词）' : '该筛选下无事件';
      listContainer.appendChild(none);
    }
    listContainer.scrollTop = scrollTop;
  }
  if (_incidentSelectedKey) {
    document.querySelectorAll('#incident-markers .incident-marker, ' +
      '#incident-events-list .incident-event-btn').forEach(function (el) {
      el.classList.toggle('selected', el.dataset.evKey === _incidentSelectedKey);
    });
  }
}

function clearFrames() {
  frames = [];
  frameCount = 0;
  updateFrames();
}

// ═══════════════════════════════════════════════════════════════
// Update pipeline
// ═══════════════════════════════════════════════════════════════

function updateAll() {
  // 独立地图模式：用独立 map 路网覆盖仿真 scene.road_network（可视化与仿真解耦）
  if (_independentMapActive) applyIndependentRoadNetwork(topoData);

  // Each sub-renderer is isolated: a fault must not stop subsequent renders.
  // Failures surface in the diagnostic bar instead of being silently swallowed.
  //
  // Phase 4.9: push topoData into the per-module stores first so each renderer
  // (scene3d, charts) reads from its own module-scoped var.
  setTopoData(topoData);

  /* 车道诊断 HUD：内部按 4Hz 限流，未开启时直接 return（零开销） */
  updateLaneDiagHud(false);
  /* 驾驶态势 HUD：同样 4Hz 限流 */
  updateDriveHud(false);
  /* HMI 专区：同样 4Hz 限流，折叠时零开销 */
  updateHmi(false);
  /* 周期性拉取 /api/incident/trace 事故摘要（节流 3s） */
  fetchIncidentTrace(false);

  const now = performance.now();
  // ── 工作区可见性门控 ──
  // 当前不在 observe 工作区时跳过 3D/2D（节省 GPU；rAF 循环仍跑但 update3D 不喂数据）
  const in3D = workspaceMode === 'observe';
  // 当前不在 analyze 工作区时跳过图表/拓扑表格（避免隐藏 DOM 全量 paint）
  const inAnalyze = workspaceMode === 'analyze';
  const doDomUpdate = (now - _lastDomUpdateMs >= _DOM_THROTTLE_MS);

  if (doDomUpdate) {
    _lastDomUpdateMs = now;
    safeCall('metrics', updateMetrics);
    safeCall('frames', updateFrames);
    var sceneEnv = (topoData.metrics || {}).scene || {};
    var lightingSelect = document.getElementById('env-lighting');
    var weatherSelect = document.getElementById('env-weather');
    if (lightingSelect && document.activeElement !== lightingSelect) {
      var wantLighting = userEnv.lighting || sceneEnv.lighting;
      if (wantLighting && normalizeEnvironment(wantLighting, 'clear')) {
        lightingSelect.value = wantLighting;
      }
    }
    if (weatherSelect && document.activeElement !== weatherSelect) {
      var wantWeather = userEnv.weather || sceneEnv.weather;
      if (wantWeather && normalizeEnvironment('day', wantWeather)) {
        weatherSelect.value = wantWeather;
      }
    }
  }

  // 表格（topicStats / processTopics）：节流 1Hz，且只在 analyze 工作区更新
  if (inAnalyze && now - _lastTableUpdateMs >= _TABLE_THROTTLE_MS) {
    _lastTableUpdateMs = now;
    safeCall('topicStats', updateTopicStats);
    safeCall('processTopics', updateProcessTopics);
  }

  if (in3D && !_previewActive) {
    // Feed dead reckoning FIRST so update3D reads fresh _dr.lastX/Z for
    // obstacle / LiDAR world-anchoring without a one-frame lag.
    safeCall('deadreckon', sync2DTarget);
    safeCall('scene3d', function () { update3D(topoData); });
  }

  if (doDomUpdate) {
    safeCall('topology', function() {
      // 签名含 alive + 话题角色：小更新不全图重建，alive 变化能刷新
      var nn = topoSignature(topoData.nodes || []);
      // 签名在 updateTopo 成功后才推进：重建抛错时下帧重试，
      // 不许先推进签名让冻结的旧图冒充当前拓扑
      if (nn !== lastNodeNames) { updateTopo(topoData); lastNodeNames = nn; }
    });
  }

  // 图表：节流 1Hz（D3 重绘开销大，500ms 数据帧更新 2 次没有意义）
  if (now - _lastChartUpdateMs >= _CHART_THROTTLE_MS) {
    _lastChartUpdateMs = now;
    safeCall('charts', updateCharts);
  }

  if (doDomUpdate) {
    safeCall('counters', function() {
      document.getElementById('node-n').textContent = (topoData.nodes||[]).length;
      document.getElementById('frame-n').textContent = frameCount;
    });
  }
}

function switchSysView(view) {
  document.querySelectorAll('.toggle-btn').forEach(function(b) {
    b.classList.toggle('active', b.dataset.view === view);
  });
  document.getElementById('sys-view-system').style.display = (view === 'system' ? '' : 'none');
  document.getElementById('sys-view-threads').style.display = (view === 'threads' ? '' : 'none');
}

// ── 性能分析窗口：系统/进程/线程 时序占用图 + 列表选择 ──
var PERF_HIST_MAX = 150;     // 时序点数（~25s @6Hz）
var perfMode = 'proc';        // 'proc' | 'thread'：下方列表/两大表展示对象
var perfSelPid = -1;          // 进程模式选中 pid
var perfSelTid = -1;          // 线程模式选中 tid
var perfHistSysCpu = [], perfHistSysMem = [];
var perfHistCpu = [], perfHistMem = [];   // 选中对象（进程或线程）的两大表
// 列表"原地更新"缓存：集合不变时只改数值，不重建 DOM，避免闪烁与点击丢失。
var _perfListSig = '', _perfListRows = {};

function _perfPush(arr, v) {
  arr.push({ v: v });
  if (arr.length > PERF_HIST_MAX) arr.shift();
}

function _perfRowKey(kind, it) { return kind === 'proc' ? it.pid : it.tid; }

function _perfRowHTML(kind, it) {
  var color = it.cpu_pct > 50 ? '#f85149' : (it.cpu_pct > 20 ? '#d29922' : '#3fb950');
  var key = _perfRowKey(kind, it);
  var active = kind === 'proc' ? (key === perfSelPid) : (key === perfSelTid);
  var meta;
  if (kind === 'proc') {
    meta = key+' · '+Math.round((it.rss_kb||0)/1024)+'MB · '+(it.thread_count||0)+'<svg class="ic" aria-hidden="true"><use href="#i-list"/></svg>';
  } else {
    var st = it.state === 'R' ? '运行' : (it.state === 'S' ? '睡眠' : '阻塞');
    meta = 'TID '+key+' · '+st;
  }
  var fn = kind === 'proc' ? 'selectPerfProc' : 'selectPerfThread';
  /* title 提供全名：.perf-row .nm 在窄侧栏里必然被省略号截断
   * （实测 1024 宽下 scrollWidth 68 > clientWidth 29），没有 title 就再也
   * 看不到完整进程/线程名。 */
  return '<div class="perf-row'+(active ? ' active' : '')+'" data-key="'+key+'" '+
    'title="'+it.name+'" '+
    'onclick="flowboard.'+fn+'('+key+')">'+
    '<span class="pct" style="color:'+color+'">'+(it.cpu_pct||0).toFixed(1)+'%</span>'+
    '<span class="nm">'+it.name+'</span>'+
    '<span class="meta">'+meta+'</span></div>';
}

// 统一列表渲染：集合变化才重建 DOM，否则原地更新数值/高亮
function _renderPerfList(kind, items) {
  var el = document.getElementById('perf-list');
  if (!el) return;
  var sig = items.map(function(it){ return _perfRowKey(kind, it); }).join(',');
  if (sig !== _perfListSig) {
    _perfListSig = sig; _perfListRows = {};
    el.innerHTML = items.length
      ? items.map(function(it){ return _perfRowHTML(kind, it); }).join('')
      : '<span style="color:#484f58">暂无数据</span>';
    el.querySelectorAll('.perf-row').forEach(function(row) {
      _perfListRows[Number(row.getAttribute('data-key'))] = row;
    });
  }
  items.forEach(function(it) {
    var key = _perfRowKey(kind, it);
    var row = _perfListRows[key]; if (!row) return;
    var color = it.cpu_pct > 50 ? '#f85149' : (it.cpu_pct > 20 ? '#d29922' : '#3fb950');
    var pct = row.querySelector('.pct');
    if (pct) { pct.textContent = (it.cpu_pct||0).toFixed(1)+'%'; pct.style.color = color; }
    var meta = row.querySelector('.meta');
    if (meta) {
      meta.textContent = kind === 'proc'
        ? (key+' · '+Math.round((it.rss_kb||0)/1024)+'MB · '+(it.thread_count||0)+'🧵')
        : ('TID '+key);
    }
    row.classList.toggle('active', kind === 'proc' ? (key === perfSelPid) : (key === perfSelTid));
  });
}

function _syncPerfTabs() {
  var pt = document.getElementById('perf-tab-proc');
  var tt = document.getElementById('perf-tab-thread');
  if (pt) pt.classList.toggle('active', perfMode === 'proc');
  if (tt) tt.classList.toggle('active', perfMode === 'thread');
  var lt = document.getElementById('perf-list-title');
  if (lt) lt.textContent = perfMode === 'proc' ? '进程列表' : '线程列表';
}

function setPerfMode(mode) {
  if (mode !== 'proc' && mode !== 'thread') return;
  perfMode = mode;
  perfSelPid = -1; perfSelTid = -1;
  perfHistCpu = []; perfHistMem = [];
  _perfListSig = ''; _perfListRows = {};
  var sel = document.getElementById('perf-sel-name');
  if (sel) sel.textContent = '点击左侧列表选择查看';
  _syncPerfTabs();
  updatePerf();
  updateGameHud();
}

function selectPerfProc(pid) {
  perfMode = 'proc';
  perfSelPid = pid; perfSelTid = -1;
  perfHistCpu = []; perfHistMem = [];
  _syncPerfTabs();
  updatePerf();
}

function selectPerfThread(tid) {
  perfMode = 'thread';
  perfSelTid = tid; perfSelPid = -1;
  perfHistCpu = []; perfHistMem = [];
  _syncPerfTabs();
  updatePerf();
}

function updatePerf() {
  var sm = (topoData.metrics||{}).sysmon;
  if (!sm) return;
  var procs = sm.procs || [];
  var threads = sm.threads || [];
  _syncPerfTabs();

  // ── 系统级时序图（保持） ──
  _perfPush(perfHistSysCpu, sm.cpu_total_pct || 0);
  _perfPush(perfHistSysMem, sm.mem_used_pct || 0);
  drawPerfChart('perf-cpu', perfHistSysCpu, '#58a6ff',
    '系统 CPU · 负载 '+(sm.load1||0).toFixed(2), '%', 100);
  var memTxt = '系统内存';
  if (sm.mem_total_kb) {
    memTxt += ' · '+Math.round((sm.mem_used_kb||0)/1024)+'/'+Math.round(sm.mem_total_kb/1024)+'MB';
  }
  drawPerfChart('perf-mem', perfHistSysMem, '#d29922', memTxt, '%', 100);

  // ── 下方：按模式切换列表 + 两大表 ──
  if (perfMode === 'thread') updatePerfThreads(threads, procs);
  else updatePerfProcs(procs);
}

function updatePerfProcs(procs) {
  _renderPerfList('proc', procs);
  var sel = document.getElementById('perf-sel-name');
  if (perfSelPid < 0) { if (sel) sel.textContent = '点击左侧进程查看其 CPU / 内存'; return; }
  var p = procs.find(function(x){ return x.pid === perfSelPid; });
  if (!p) {
    perfSelPid = -1; perfHistCpu = []; perfHistMem = [];
    if (sel) sel.textContent = '点击左侧进程查看其 CPU / 内存';
    return;
  }
  _perfPush(perfHistCpu, p.cpu_pct || 0);
  _perfPush(perfHistMem, (p.rss_kb||0)/1024);
  if (sel) sel.textContent = p.name;
  drawPerfChart('perf-pcpu', perfHistCpu, '#58a6ff', p.name+' CPU', '%', 100);
  drawPerfChart('perf-prss', perfHistMem, '#3fb950', p.name+' 内存', 'MB', null);
}

function updatePerfThreads(threads, procs) {
  _renderPerfList('thread', threads);
  var sel = document.getElementById('perf-sel-name');
  if (perfSelTid < 0) { if (sel) sel.textContent = '点击左侧线程查看其 CPU'; return; }
  var t = threads.find(function(x){ return x.tid === perfSelTid; });
  if (!t) {
    perfSelTid = -1; perfHistCpu = []; perfHistMem = [];
    if (sel) sel.textContent = '点击左侧线程查看其 CPU';
    return;
  }
  // 线程无独立内存，内存图表取同名进程的 RSS 作为参考
  var rss = 0;
  for (var i = 0; i < procs.length; i++) {
    if (procs[i].name === t.name) { rss = procs[i].rss_kb; break; }
  }
  _perfPush(perfHistCpu, t.cpu_pct || 0);
  _perfPush(perfHistMem, rss/1024);
  if (sel) sel.textContent = t.name;
  drawPerfChart('perf-pcpu', perfHistCpu, '#bc8cff', t.name+' CPU', '%', 100);
  drawPerfChart('perf-prss', perfHistMem, '#3fb950', t.name+' 进程内存', 'MB', null);
}

// 简单 Canvas 折线图（面积 + 折线 + avg，可选固定 y 轴上限）
function drawPerfChart(canvasId, data, color, title, unit, fixedMax) {
  var c = document.getElementById(canvasId);
  if (!c) return;
  var box = c.parentElement;
  var W = box.clientWidth, H = box.clientHeight;
  if (W < 10 || H < 10) return;
  c.width = W * 2; c.height = H * 2; c.style.width = W + 'px'; c.style.height = H + 'px';
  var ctx = c.getContext('2d'); ctx.setTransform(2, 0, 0, 2, 0, 0);
  var pad = { t: 34, r: 56, b: 30, l: 46 }, w = W - pad.l - pad.r, h = H - pad.t - pad.b;
  ctx.fillStyle = '#090c10'; ctx.fillRect(0, 0, W, H);
  ctx.fillStyle = '#8b949e'; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'left';
  ctx.fillText(title, pad.l, pad.t - 10);
  if (!data || data.length < 2) {
    ctx.fillStyle = '#30363d'; ctx.font = '11px system-ui'; ctx.textAlign = 'center';
    ctx.fillText('等待数据...', W / 2, H / 2);
    return;
  }
  var vals = data.map(function(d){ return d.v; });
  var maxV = fixedMax || Math.max.apply(null, vals.concat([1]));
  var minV = fixedMax ? 0 : Math.min.apply(null, vals.concat([0]));
  var range = (maxV - minV) || 1;
  var latest = vals[vals.length - 1];
  var avg = vals.reduce(function(a, b){ return a + b; }, 0) / vals.length;
  var xs = w / Math.max(data.length - 1, 1), ys = h / range;
  // grid
  ctx.strokeStyle = '#161b22'; ctx.lineWidth = 0.5;
  for (var i = 0; i <= 4; i++) {
    var gy = pad.t + (h * i) / 4;
    ctx.beginPath(); ctx.moveTo(pad.l, gy); ctx.lineTo(W - pad.r, gy); ctx.stroke();
    ctx.fillStyle = '#484f58'; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText((minV + (range * i) / 4).toFixed(1), pad.l - 6, gy + 3);
  }
  // avg 线
  var avgY = pad.t + (maxV - avg) * ys;
  ctx.strokeStyle = color + '44'; ctx.lineWidth = 1; ctx.setLineDash([4, 6]);
  ctx.beginPath(); ctx.moveTo(pad.l, avgY); ctx.lineTo(W - pad.r, avgY); ctx.stroke();
  ctx.setLineDash([]);
  ctx.fillStyle = color + '88'; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
  ctx.fillText('avg ' + avg.toFixed(1), W - pad.r, avgY - 3);
  // 面积
  ctx.fillStyle = color + '18'; ctx.beginPath();
  ctx.moveTo(pad.l, pad.t + h);
  data.forEach(function(d, ii) {
    ctx.lineTo(pad.l + ii * xs, pad.t + (maxV - d.v) * ys);
  });
  ctx.lineTo(pad.l + xs * (data.length - 1), pad.t + h);
  ctx.closePath(); ctx.fill();
  // 折线
  ctx.strokeStyle = color; ctx.lineWidth = 1.5; ctx.beginPath();
  data.forEach(function(d, ii) {
    var x = pad.l + ii * xs, y = pad.t + (maxV - d.v) * ys;
    if (ii === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
  });
  ctx.stroke();
  // 最新值 + 标记
  var lx = pad.l + xs * (data.length - 1), ly = pad.t + (maxV - latest) * ys;
  ctx.fillStyle = color; ctx.beginPath(); ctx.arc(lx, ly, 2.5, 0, 6.2832); ctx.fill();
  ctx.fillStyle = '#fff'; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'right';
  ctx.fillText(latest.toFixed(1) + (unit || ''), W - pad.r, ly - 6);
}

/* 总线计数器紧凑格式：18px 粗体 + tabular-nums 下每字符约 11px，
 * 侧栏 mini-stat 内容宽只有 ~74px（card 251 − 卡内 padding − 网格 gap），
 * 只装得下 6~7 字符。"10,788,122"（10 字符 ≈ 104px）必然溢出把卡片撑破
 * ——实测 .card-body scrollWidth 261 > clientWidth 249。
 * 因此 ≥10 万起改用 K/M/B 紧凑写法（保留 2~3 位有效数字），
 * 精确值放 title 悬浮显示。仪表盘要的是量级，不是逐位读数。 */
function _fmtCount(n) {
  n = Number(n) || 0;
  var abs = Math.abs(n);
  if (abs < 100000) return n.toLocaleString();
  var units = [[1e9,'B'],[1e6,'M'],[1e3,'K']];
  for (var i = 0; i < units.length; i++) {
    var div = units[i][0], suf = units[i][1];
    if (abs >= div) {
      var v = n / div;
      var digits = Math.abs(v) >= 100 ? 0 : (Math.abs(v) >= 10 ? 1 : 2);
      return v.toFixed(digits) + suf;
    }
  }
  return n.toLocaleString();
}

function _setCount(id, value) {
  var el = document.getElementById(id);
  if (!el) return;
  el.textContent = _fmtCount(value);
  el.title = (Number(value) || 0).toLocaleString();
}

function updateMetrics() {
  var m = topoData.metrics || {}, b = m.bus || {}, l = m.latency || {};
  _setCount('m-pub', b.published);
  _setCount('m-del', b.delivered);
  document.getElementById('m-drop').textContent = (b.dropped||0);
  document.getElementById('m-drop').title = (b.dropped||0) + ' 条丢弃';
  document.getElementById('m-drop').style.color = (b.dropped||0) > 0 ? '#f85149' : '#3fb950';
  document.getElementById('m-lat').textContent = (l.avg_us||0);
  document.getElementById('m-lat').title = (l.avg_us||0) + ' µs（平均）';

  // Alert: drop > 0 -> flash bus card
  var bc = document.getElementById('bus-card');
  if ((b.dropped||0) > 0) {
    bc.classList.add('alert');
    document.getElementById('m-drop').parentElement.querySelector('.lbl').textContent = '⚠ 丢包';
  } else {
    bc.classList.remove('alert');
    document.getElementById('m-drop').parentElement.querySelector('.lbl').textContent = '丢弃';
  }

  // Vehicle
  var v = (topoData.metrics||{}).vehicle;
  if (v) {
    showEl('vehicle-card', true);
    setText('v-speed', (v.speed||0).toFixed(1));
    setText('v-target', (v.target_speed||0).toFixed(1));
    setText('v-throttle', ((v.throttle||0)*100).toFixed(0)+'%');
    setStyle('v-throttle', 'color', (v.throttle||0) > 0.5 ? '#d29922' : '#3fb950');
    setText('v-brake', ((v.brake||0)*100).toFixed(0)+'%');
    setText('v-error', (v.error||0).toFixed(1));
    var driverMode = (topoData.metrics||{}).driver_mode || 'NA:READY';
    var modeColors = {NA:'#8b949e', ACC:'#58a6ff', CP:'#d29922', NP:'#3fb950', NOA:'#bc8cff'};
    var modeTop = driverMode.split(':')[0];
    setText('v-mode', driverMode);
    setStyle('v-mode', 'color', modeColors[modeTop] || '#bc8cff');
    /* NOA 车道：route_lane 是"导航目标车道索引"（lane_change 步骤触发后
     * 永久保持，如 =2），不是方向信号——旧代码 `>0 → 右变道` 把它当方向用，
     * 变道完成后卡片永远挂着"→ 右变道"。正在变道与否由 behavior.state
     * (LEFT_CHANGE/RIGHT_CHANGE) 判定；平时显示当前车道号。 */
    var bhv = (topoData.metrics||{}).behavior || {};
    var bhvState = bhv.state || '';
    var curLane = (typeof bhv.committed_lane === 'number' && bhv.committed_lane >= 0)
      ? bhv.committed_lane
      : ((topoData.metrics||{}).route_lane >= 0 ? (topoData.metrics||{}).route_lane : -1);
    if (bhvState === 'LEFT_CHANGE' || bhvState === 'RIGHT_CHANGE') {
      setText('v-route', bhvState === 'LEFT_CHANGE' ? '← 左变道' : '→ 右变道');
      setStyle('v-route', 'color', '#f0883e');
    } else {
      setText('v-route', curLane >= 0 ? ('L' + curLane) : '--');
      setStyle('v-route', 'color', curLane >= 0 ? '#3fb950' : '#484f58');
    }
  } else {
    showEl('vehicle-card', false);
  }

  // System resources
  var sm = (topoData.metrics||{}).sysmon;
  if (sm) {
    document.getElementById('sysmon-card').style.display = '';
    var cpu = sm.cpu_total_pct || 0, memp = sm.mem_used_pct || 0;
    var rssMb = Math.round((sm.proc_rss_kb||0)/1024);
    var usedMb = Math.round((sm.mem_used_kb||0)/1024);
    var totMb = Math.round((sm.mem_total_kb||0)/1024);
    document.getElementById('s-cpu').textContent = cpu.toFixed(1);
    document.getElementById('s-cpu').style.color = cpu > 80 ? '#f85149' : (cpu > 50 ? '#d29922' : '#58a6ff');
    document.getElementById('s-mem').textContent = memp.toFixed(1);
    document.getElementById('s-mem').style.color = memp > 85 ? '#f85149' : '#d29922';
    document.getElementById('s-rss').textContent = rssMb;
    document.getElementById('s-load').textContent = (sm.load1||0).toFixed(2);
    document.getElementById('s-detail').textContent =
      '核心 '+(sm.cpu_count||0)+' · 内存 '+usedMb+'/'+totMb+'MB · '+
      '负载 '+(sm.load1||0).toFixed(2)+'/'+(sm.load5||0).toFixed(2)+'/'+(sm.load15||0).toFixed(2)+' · '+
      '线程 '+(sm.thread_count||0)+' · 磁盘 R'+((sm.disk_read_bps||0)/1024).toFixed(0)+' W'+((sm.disk_write_bps||0)/1024).toFixed(0)+'KB/s';

    // Threads view
    var thrArr = (sm.threads||[]);
    document.getElementById('thread-cnt').textContent = thrArr.length;
    var nodeNames = (topoData.nodes||[]).map(function(n){ return n.name||''; });
    var threadsEl = document.getElementById('threads-list');
    threadsEl.innerHTML = thrArr.length
      ? thrArr.map(function(th) {
          var cpu = Number(th.cpu_pct) || 0;
          var cpuColor = cpu > 50 ? '#f85149' : (cpu > 20 ? '#d29922' : '#3fb950');
          var barColor = cpuColor;
          var barPct = Math.min(100, cpu * 2);
          var stateIcon = th.state === 'R' ? '🟢' : (th.state === 'S' ? '💤' : '<svg class="ic" aria-hidden="true"><use href="#i-pause"/></svg>');
          var matchedNode = nodeNames.find(function(nm){ return nm && th.name && th.name.indexOf(nm) >= 0; });
          var nameDisplay = matchedNode ? '<span style="color:#58a6ff">'+escapeHtml(matchedNode)+'</span>' : '<span>'+escapeHtml(th.name)+'</span>';
          return '<div class="thread-row" data-node="'+escapeHtml(matchedNode || '')+'" style="cursor:'+(matchedNode?'pointer':'default')+'">'+
            '<span class="th-state" title="'+escapeHtml(th.state)+'">'+stateIcon+'</span>'+
            '<span class="th-name">'+nameDisplay+'</span>'+
            '<span class="th-tid">TID '+escapeHtml(th.tid)+'</span>'+
            '<span class="th-cpu" style="color:'+cpuColor+'">'+cpu.toFixed(1)+'%</span>'+
            '<div class="th-bar"><div class="th-bar-fill" style="width:'+barPct+'%;background:'+barColor+'"></div></div>'+
            '</div>';
        }).join('')
      : '<span style="color:#484f58">暂无线程数据</span>';
    threadsEl.querySelectorAll('.thread-row[data-node]').forEach(function(row) {
      var nm = row.getAttribute('data-node');
      if (nm) row.addEventListener('click', function() { showNodeDetail(nm); });
    });
  } else {
    document.getElementById('sysmon-card').style.display = 'none';
  }

  _renderNodeStatus();

  // 性能分析面板
  updatePerf();
}

function updateFrames() {
  var m = topoData.metrics || {}, b = m.bus || {};
  var now = new Date().toISOString().slice(11, 23);
  frames.push({
    ts: now,
    pub: b.published||0,
    del: b.delivered||0,
    drop: b.dropped||0,
    mode: m.driver_mode||'NA',
    lat: (m.latency||{}).avg_us||0
  });
  if (frames.length > 200) frames.shift();
  frameCount++;
  document.getElementById('frames').innerHTML = frames.slice(-60).reverse().map(function(f) {
    return '<div class="frame-line">'+
      '<span style="color:#484f58;min-width:72px">'+f.ts+'</span>'+
      '<span style="color:#58a6ff;min-width:60px">发:'+f.pub+'</span>'+
      '<span style="min-width:60px">收:'+f.del+'</span>'+
      '<span style="color:'+(f.drop?'#f85149':'#484f58')+';min-width:50px">丢:'+f.drop+'</span>'+
      '<span style="color:#d29922;min-width:60px">延:'+f.lat+'µs</span>'+
      '<span style="color:#bc8cff;min-width:70px">模式:'+f.mode+'</span></div>';
  }).join('') || '<span style="color:#484f58">等待数据...</span>';
}

// ═══════════════════════════════════════════════════════════════
// Topic QoS / Process Matrix
// ═══════════════════════════════════════════════════════════════

function onFilterChange() { saveState(); updateAll(); }
function clearTopicFilter() {
  var el = document.getElementById('topic-filter');
  if (el) el.value = '';
  onFilterChange();
}

// ── 增量 DOM 更新：键控行缓存，避免全量 innerHTML 重建 ──
var _tsRowCache = {};   // key = topic name, value = {tr, cells[]}
var _ptRowCache = {};   // key = node+'|'+topic, value = {tr, cells[]}

function _ensureTable(containerId, headers) {
  var container = document.getElementById(containerId);
  if (!container) return null;
  var table = container.querySelector('table.inc-table');
  if (!table) {
    container.innerHTML = '';
    table = document.createElement('table');
    table.className = 'inc-table';
    table.style.cssText = 'width:100%;font-size:10px;border-collapse:collapse';
    var thead = document.createElement('thead');
    var hr = document.createElement('tr');
    hr.style.cssText = 'color:#8b949e;border-bottom:1px solid#21262d';
    headers.forEach(function(h) {
      var th = document.createElement('th');
      th.style.cssText = h.style||'';
      th.textContent = h.label;
      hr.appendChild(th);
    });
    thead.appendChild(hr);
    table.appendChild(thead);
    table.appendChild(document.createElement('tbody'));
    container.appendChild(table);
  }
  return table.querySelector('tbody');
}

function updateTopicStats() {
  var ts = (topoData.metrics||{}).topics || [];
  ts = ts.filter(function(t) { return topicMatches(t.topic||t.name||''); });
  var container = document.getElementById('topic-stats');
  if (!ts.length) {
    container.innerHTML = '<span style="color:#484f58">等待话题数据...</span>';
    _tsRowCache = {};
    return;
  }
  var tbody = _ensureTable('topic-stats', [
    {label:'话题',style:'text-align:left;padding:2px 3px'},
    {label:'QoS',style:'text-align:center;padding:2px 3px'},
    {label:'发布',style:'text-align:right;padding:2px 3px'},
    {label:'接收',style:'text-align:right;padding:2px 3px'},
    {label:'丢包',style:'text-align:right;padding:2px 3px'},
    {label:'延迟',style:'text-align:right;padding:2px 3px'},
    {label:'超时',style:'text-align:right;padding:2px 3px'},
    {label:'Hz',style:'text-align:right;padding:2px 3px'}
  ]);
  if (!tbody) return;

  var seen = {};
  ts.forEach(function(t) {
    var key = t.topic||t.name||'?';
    seen[key] = true;
    var drop = t.drop||0;
    var dl = t.deadline_violations||0;
    var rel = t.qos_reliability||t.reliability||'best_effort';
    var freq = (t.freq||0).toFixed(1);
    var lat = (t.lat_us||0)+'µs';
    var dlStr = dl>999?'999+':String(dl);

    var cache = _tsRowCache[key];
    if (!cache) {
      var tr = document.createElement('tr');
      tr.style.cssText = 'border-bottom:1px solid#161b22;cursor:pointer';
      (function(topicKey) {
        tr.addEventListener('click', function() {
          var el = document.getElementById('topic-filter');
          if (el) { el.value = el.value === topicKey ? '' : topicKey; onFilterChange(); }
        });
      })(key);
      var cells = [];
      for (var i = 0; i < 8; i++) {
        var td = document.createElement('td');
        tr.appendChild(td);
        cells.push(td);
      }
      cells[0].style.cssText = 'padding:2px 3px;color:#58a6ff';
      cells[0].title = key;
      cells[1].style.cssText = 'text-align:center;padding:2px 3px;font-size:9px';
      cells[2].style.cssText = 'text-align:right;padding:2px 3px';
      cells[3].style.cssText = 'text-align:right;padding:2px 3px';
      cells[4].style.cssText = 'text-align:right;padding:2px 3px';
      cells[5].style.cssText = 'text-align:right;padding:2px 3px;color:#d29922';
      cells[6].style.cssText = 'text-align:right;padding:2px 3px';
      cells[7].style.cssText = 'text-align:right;padding:2px 3px';
      tbody.appendChild(tr);
      cache = _tsRowCache[key] = {tr:tr, cells:cells};
    }
    var c = cache.cells;
    c[0].textContent = key.split('/').pop();
    c[1].textContent = rel;
    c[1].style.color = rel === 'reliable' ? '#3fb950' : '#8b949e';
    c[2].textContent = t.pub||0;
    c[3].textContent = t.del||0;
    c[4].textContent = drop;
    c[4].style.color = drop > 0 ? '#f85149' : '#3fb950';
    c[5].textContent = lat;
    c[5].title = 'p50='+(t.p50_us||'?')+'µs p99='+(t.p99_us||'?')+'µs';
    c[6].textContent = dlStr;
    c[6].style.color = dl > 0 ? '#f85149' : '#3fb950';
    c[6].style.fontWeight = dl > 0 ? 'bold' : '';
    c[7].textContent = freq;
  });
  // 删除已不存在的行
  Object.keys(_tsRowCache).forEach(function(k) {
    if (!seen[k]) { var r = _tsRowCache[k].tr; if (r.parentNode) r.parentNode.removeChild(r); delete _tsRowCache[k]; }
  });
}

function updateProcessTopics() {
  var endpoints = (topoData.endpoints||[]).filter(function(e) { return topicMatches(e.topic||''); });
  if (!endpoints.length) {
    (topoData.nodes||[]).forEach(function(n) {
      (n.topics||[]).forEach(function(t) {
        endpoints.push({node:n.name, topic:t.topic||t.name, role:endpointRoleFromCaps(t), type_id:t.type_id||'0x00000000', freq:Number(t.freq||0)});
      });
    });
  }
  if (!endpoints.length) {
    document.getElementById('process-topics').innerHTML = '<span class="muted">等待注册数据...</span>';
    _ptRowCache = {};
    return;
  }
  var tbody = _ensureTable('process-topics', [
    {label:'进程',style:'text-align:left;padding:3px 4px'},
    {label:'角色',style:'text-align:left;padding:3px 4px'},
    {label:'话题',style:'text-align:left;padding:3px 4px'},
    {label:'类型ID',style:'text-align:left;padding:3px 4px'},
    {label:'频率',style:'text-align:right;padding:3px 4px'}
  ]);
  if (!tbody) return;

  var seen = {};
  endpoints.sort(function(a,b) {
    return (a.node||'').localeCompare(b.node||'') || (a.topic||'').localeCompare(b.topic||'');
  }).forEach(function(e) {
    var key = (e.node||'')+'|'+(e.topic||'');
    seen[key] = true;
    var freq = Number(e.freq||0).toFixed(1)+'Hz';
    var role = e.role||'unknown';
    var cache = _ptRowCache[key];
    if (!cache) {
      var tr = document.createElement('tr');
      tr.style.cssText = 'border-bottom:1px solid#161b22;cursor:pointer';
      (function(nodeName) {
        tr.addEventListener('click', function() { showNodeDetail(nodeName); });
      })(e.node||'');
      var cells = [];
      for (var i = 0; i < 5; i++) {
        var td = document.createElement('td');
        tr.appendChild(td);
        cells.push(td);
      }
      cells[0].style.cssText = 'padding:3px 4px;color:#c9d1d9';
      cells[1].style.cssText = 'padding:3px 4px';
      cells[2].style.cssText = 'padding:3px 4px';
      cells[2].className = 'topic-full';
      cells[3].style.cssText = 'padding:3px 4px';
      cells[3].className = 'muted mono';
      cells[4].style.cssText = 'text-align:right;padding:3px 4px';
      var roleSpan = document.createElement('span');
      cells[1].appendChild(roleSpan);
      tbody.appendChild(tr);
      cache = _ptRowCache[key] = {tr:tr, cells:cells, roleSpan:roleSpan};
    }
    cache.cells[0].textContent = e.node||'?';
    cache.roleSpan.className = roleClass(role);
    var roleLabel = {pub:'发布',sub:'订阅',pubsub:'发/订',unknown:'—'}[role] || role;
    cache.roleSpan.textContent = roleLabel;
    cache.cells[2].textContent = e.topic||'?';
    cache.cells[3].textContent = e.type_id||'—';
    cache.cells[4].textContent = freq;
  });
  Object.keys(_ptRowCache).forEach(function(k) {
    if (!seen[k]) { var r = _ptRowCache[k].tr; if (r.parentNode) r.parentNode.removeChild(r); delete _ptRowCache[k]; }
  });
}

// ═══════════════════════════════════════════════════════════════
// Node detail panel
// ═══════════════════════════════════════════════════════════════

function showNodeDetail(name, opts) {
  opts = opts || {};
  var n = (Array.isArray(topoData.nodes) ? topoData.nodes : [])
    .find(function(x) { return x && x.name === name; });
  if (!n) return;
  // 新打开/切换节点解除钉住边；刷新重渲染（opts.refresh）保留钉住
  if (!opts.refresh) { _topoPinnedEdge = null; _topoPinnedTooltip = null; }
  // 选中态唯一写入口（G4）：所有打开路径都写 _topoSelectedName 并同步
  // chip 高亮/aria，列表切换不再停在旧节点高亮。
  _topoSelectedName = name;
  selectedNode = n;
  _syncTopoSelectionUI();
  document.getElementById('det-name').textContent = n.name;
  var html = '<div class="stat-row"><span class="label">PID</span><span class="value">'+escapeHtml(n.pid || '—')+'</span></div>';
  var apDetail = _alivePresentation(n);
  html += '<div class="stat-row"><span class="label">状态</span><span class="value" style="color:'+apDetail.color+'">'+escapeHtml(apDetail.label)+'</span></div>';
  if (n.description) html += '<div class="stat-row" style="flex-direction:column;align-items:flex-start;gap:2px"><span class="label">描述</span><span class="value" style="text-align:left;word-break:break-word;font-size:12px;font-weight:400;color:#c9d1d9">'+escapeHtml(n.description)+'</span></div>';
  if (n.plugin) html += '<div class="stat-row"><span class="label">插件</span><span class="value mono" style="font-size:10px">'+escapeHtml(n.plugin)+'</span></div>';
  html += '<div style="margin-top:8px;font-weight:600;color:#8b949e;font-size:10px">话题列表</div>';
  (Array.isArray(n.topics) ? n.topics : []).forEach(function(t) {
    if (!t) return;
    var role = endpointRoleFromCaps(t);
    var roleLabel = {pub:'发布',sub:'订阅',pubsub:'发/订',unknown:'—'}[role] || role;
    html += '<div class="stat-row"><span style="color:#58a6ff;font-size:11px">'+escapeHtml(t.topic || t.name)+'</span><span><span class="'+roleClass(role)+'">'+escapeHtml(roleLabel)+'</span> '+(Number(t.freq||0)>0?Number(t.freq).toFixed(1)+'Hz':'')+'</span></div>';
  });
  // Per-topic live stats for this node
  var ts = (topoData.metrics||{}).topics||[];
  var nodeTopics = (Array.isArray(n.topics) ? n.topics : []).map(function(t) { return t && (t.topic||t.name); });
  var matchedTs = (Array.isArray(ts) ? ts : []).filter(function(t) { return t && nodeTopics.indexOf(t.topic||t.name) >= 0; });
  if (matchedTs.length) {
    html += '<div style="margin-top:8px;font-weight:600;color:#8b949e;font-size:10px">实时统计</div>';
    matchedTs.forEach(function(t) {
      html += '<div class="stat-row"><span style="font-size:10px">'+escapeHtml(String(t.topic||t.name||'').split('/').pop())+'</span><span style="font-size:10px">发:'+escapeHtml(t.pub||0)+' 收:'+escapeHtml(t.del||0)+' 延:'+escapeHtml(t.lat_us||0)+'µs</span></div>';
    });
  }
  // Thread resources for this node
  var smThr = (topoData.metrics||{}).sysmon||{};
  var thrArr = Array.isArray(smThr.threads) ? smThr.threads : [];
  var matchThreads = thrArr.filter(function(th) { return th && th.name && th.name.indexOf(n.name) >= 0; });
  if (matchThreads.length) {
    html += '<div style="margin-top:8px;font-weight:600;color:#8b949e;font-size:10px">线程资源</div>';
    matchThreads.forEach(function(th) {
      var cpu = Number(th.cpu_pct) || 0;
      var cpuColor = cpu > 50 ? '#f85149' : (cpu > 20 ? '#d29922' : '#3fb950');
      var stateIcon = th.state === 'R' ? '🟢' : (th.state === 'S' ? '💤' : '<svg class="ic" aria-hidden="true"><use href="#i-pause"/></svg>');
      html += '<div class="stat-row"><span style="font-size:10px">'+stateIcon+' '+escapeHtml(th.name)+' (TID '+escapeHtml(th.tid)+')</span><span style="font-size:11px;font-weight:700;color:'+cpuColor+'">'+cpu.toFixed(1)+'%</span></div>';
    });
  }
  document.getElementById('det-body').innerHTML = html;
  document.getElementById('detail-panel').classList.add('open');
  document.getElementById('detail-overlay').classList.add('show');
  // 非模态 inspector 让位（E1）：桌面端 body.detail-open 给 #main 右侧
  // 预留面板宽，拓扑 ResizeObserver 确定性重布局，右列节点不被盖住；
  // 小窗面板改底部抽屉，并把拓扑卡滚到抽屉上方可见区。
  document.body.classList.add('detail-open');
  if (!opts.refresh && window.innerWidth <= 900) {
    // 抽屉高 min(30vh,300px)：拓扑在视口内时把主区滚到拓扑底边
    // 落在抽屉顶边之上，整图可见可点（不只 scrollIntoView 卡片顶）。
    var topoEl = document.getElementById('topo');
    if (topoEl) {
      var rect = topoEl.getBoundingClientRect();
      var panelTop = window.innerHeight - Math.min(window.innerHeight * 0.30, 300);
      var diff = rect.bottom - panelTop + 8;
      if (diff > 0 && rect.top < window.innerHeight && rect.bottom > 0) {
        var mainEl = document.getElementById('main');
        var before = mainEl ? mainEl.scrollTop : 0;
        if (mainEl) mainEl.scrollTop += diff;
        var remaining = diff - ((mainEl ? mainEl.scrollTop : 0) - before);
        if (remaining > 0) window.scrollBy(0, remaining);
      }
    }
  }
}

/* G-M1：详情开着时按当前 topoData + 新鲜度重渲染；选中节点已消失
 * 即 closeDetail（回收 detail-open 让位）。新鲜度切换与签名重建共用。 */
function _refreshDetailIfOpen() {
  var panel = document.getElementById('detail-panel');
  if (!panel || !panel.classList.contains('open') || !_topoSelectedName) return;
  var exists = (Array.isArray(topoData.nodes) ? topoData.nodes : [])
    .some(function(x) { return x && x.name === _topoSelectedName; });
  if (!exists) { closeDetail(); return; }
  showNodeDetail(_topoSelectedName, { refresh: true });
}

function closeDetail() {
  var panel = document.getElementById('detail-panel');
  var wasOpen = panel && panel.classList.contains('open');
  if (!wasOpen && !_topoSelectedName && !_topoPinnedEdge) return; // 空转，不重建
  _topoPinnedEdge = null; _topoPinnedTooltip = null;
  var tip = document.querySelector('#topo .topo-tooltip');
  if (tip) tip.style.display = 'none';
  panel.classList.remove('open');
  document.getElementById('detail-overlay').classList.remove('show');
  document.body.classList.remove('detail-open');
  // 关闭唯一路径（X/Esc/空白/再点已选中）：清选中并同步 UI，
  // 不全图重建（桌面端让位回收由 ResizeObserver 重布局）。
  _topoSelectedName = null;
  selectedNode = null;
  _syncTopoSelectionUI();
}

// ═══════════════════════════════════════════════════════════════
// Export
// ═══════════════════════════════════════════════════════════════

function toggleExportMenu() {
  document.getElementById('export-menu').classList.toggle('show');
}

function exportPNG() {
  var svg = document.querySelector('#topo svg');
  if (!svg) { toast('暂无拓扑图可导出'); return; }
  var clone = svg.cloneNode(true), w = svg.clientWidth, h = svg.clientHeight;
  // E-M2：导出归一瞬时态——去掉 hover/钉住 dim/hl 与用户 zoom/pan，
  // 导出的是完整拓扑而非克隆瞬间的变淡/裁切画面（选中态保留）。
  clone.querySelectorAll('.is-dim,.is-hl').forEach(function(n) {
    n.classList.remove('is-dim'); n.classList.remove('is-hl');
    if (n.classList.contains('topo-edge')) n.setAttribute('marker-end', 'url(#topo-arrow)');
  });
  // E-M2：图内新鲜度标注条（状态 + 数据年龄 + 导出时间），截图流传
  // 不冒充实时；文件名同步带状态/时间。窄图（w≈320）两行+缩字号
  // 不裁切，状态标签恒在第一行（exportBannerLayout 纯函数单测）。
  var fr = _freshnessResult || {};
  // null 原型查表：fr.state 异常值（如 'constructor'）不命中原型链
  var stateLabel = Object.assign(Object.create(null),
    { live: '实时', stale: '数据陈旧', disconnected: '连接断开',
      demo: '演示数据', unknown: '新鲜度校验中' })[fr.state] || '新鲜度未知';
  var ageText = formatDataAge(fr.dataAgeSec);
  var now = new Date();
  var pad2 = function(v) { return String(v).padStart(2, '0'); };
  var stamp = now.getFullYear() + '-' + pad2(now.getMonth() + 1) + '-' + pad2(now.getDate()) +
    ' ' + pad2(now.getHours()) + ':' + pad2(now.getMinutes()) + ':' + pad2(now.getSeconds());
  var banner = exportBannerLayout(stateLabel,
    fr.state !== 'live' ? ageText : '', stamp,
    (topoData.nodes || []).length, topoLinks.length, w);
  var bannerH = banner.height;
  var rootG = clone.querySelector(':scope > g');
  if (rootG) rootG.setAttribute('transform', 'translate(0,' + bannerH + ')');
  clone.setAttribute('xmlns', 'http://www.w3.org/2000/svg');
  clone.setAttribute('width', w); clone.setAttribute('height', h + bannerH);
  clone.setAttribute('viewBox', '0 0 ' + w + ' ' + (h + bannerH));
  var bannerBg = document.createElementNS('http://www.w3.org/2000/svg', 'rect');
  bannerBg.setAttribute('x', 0); bannerBg.setAttribute('y', 0);
  bannerBg.setAttribute('width', w); bannerBg.setAttribute('height', bannerH);
  bannerBg.setAttribute('fill', fr.state === 'live' ? '#0d2818'
    : fr.state === 'demo' ? '#2a1a4d'
    : fr.state === 'disconnected' ? '#3a1414' : '#33220d');
  var bannerTx = document.createElementNS('http://www.w3.org/2000/svg', 'text');
  bannerTx.setAttribute('fill', fr.state === 'live' ? '#3fb950'
    : fr.state === 'demo' ? '#bc8cff'
    : fr.state === 'disconnected' ? '#ff7b72' : '#f0c674');
  bannerTx.setAttribute('font-size', banner.fontSize + 'px');
  bannerTx.setAttribute('font-weight', '600');
  banner.lines.forEach(function(line, i) {
    var tspan = document.createElementNS('http://www.w3.org/2000/svg', 'tspan');
    tspan.setAttribute('x', 12);
    tspan.setAttribute('y', bannerH / 2 +
      (i - (banner.lines.length - 1) / 2) * (banner.fontSize + 4));
    tspan.setAttribute('dy', '0.35em');
    tspan.textContent = line;
    bannerTx.appendChild(tspan);
  });
  clone.appendChild(bannerBg);
  clone.appendChild(bannerTx);
  // chip/边样式在 CSS 类里，序列化 svg 不带样式表会导出黑图：
  // 嵌入关键样式 + 背景矩形，导出与屏上同貌。
  var styleEl = document.createElementNS('http://www.w3.org/2000/svg', 'style');
  styleEl.textContent =
    '.topo-stage-label{font-size:11px;font-weight:600;letter-spacing:.4px}' +
    '.topo-stage-count{fill:#6e7681;font-weight:400}' +
    '.topo-col-sep{stroke:rgba(88,166,255,.08);stroke-dasharray:3 5}' +
    '.topo-edge{fill:none;stroke:#5b7fa6;opacity:.26}' +
    '.topo-edge.is-hl{stroke:#79b8ff;opacity:.95}' +
    '.topo-edge.is-dim{opacity:.05}' +
    '.topo-edge-hit{fill:none;stroke:transparent;stroke-width:10}' +
    '.topo-chip{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","PingFang SC","Microsoft YaHei",sans-serif}' +
    '.topo-chip.is-dim{opacity:.48}' +
    '.topo-chip-bg{fill:#131a24;stroke:#2b3648;stroke-width:1}' +
    '.topo-chip.is-selected .topo-chip-bg{fill:#16283f;stroke:#58a6ff;stroke-width:1.6}' +
    '.topo-chip.is-offline{opacity:.55}' +
    '.topo-chip-name{fill:#e6edf3;font-weight:500;letter-spacing:.1px}' +
    '.topo-chip.is-offline .topo-chip-name{fill:#8b949e}' +
    '.topo-chip-count{fill:#6e7681;font-size:10px;font-family:"JetBrains Mono",ui-monospace,monospace}' +
    'text{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","PingFang SC","Microsoft YaHei",sans-serif}';
  clone.insertBefore(styleEl, clone.firstChild);
  var bg = document.createElementNS('http://www.w3.org/2000/svg', 'rect');
  bg.setAttribute('x', 0); bg.setAttribute('y', 0);
  bg.setAttribute('width', w); bg.setAttribute('height', h + bannerH);
  bg.setAttribute('fill', '#090c10');
  clone.insertBefore(bg, styleEl.nextSibling);
  var data = new XMLSerializer().serializeToString(clone);
  var canvas = document.createElement('canvas');
  canvas.width = w*2; canvas.height = (h + bannerH)*2;
  var ctx = canvas.getContext('2d');
  var img = new Image();
  img.onload = function() {
    ctx.fillStyle = '#090c10';
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    ctx.drawImage(img, 0, 0, canvas.width, canvas.height);
    var a = document.createElement('a');
    a.download = 'topology-' + (fr.state || 'unknown') + '-' +
      stamp.replace(/[-: ]/g, function(c) { return c === ' ' ? '-' : ''; }) + '.png';
    a.href = canvas.toDataURL();
    a.click();
    toast('PNG 已导出（' + stateLabel + '）');
  };
  img.onerror = function() { toast('PNG 导出失败：拓扑图渲染异常'); };
  img.src = 'data:image/svg+xml;base64,'+btoa(unescape(encodeURIComponent(data)));
  document.getElementById('export-menu').classList.remove('show');
}

function exportCSV() {
  var ts = (topoData.metrics||{}).topics||[];
  var csv = 'topic,pub,del,drop,lat_us,freq,subs\n';
  ts.forEach(function(t) {
    csv += [t.topic||t.name, t.pub||0, t.del||0, t.drop||0, t.lat_us||0, t.freq||0, t.subs||0].join(',')+'\n';
  });
  var a = document.createElement('a');
  a.download = 'qos.csv';
  a.href = 'data:text/csv;charset=utf-8,'+encodeURIComponent(csv);
  a.click();
  toast('CSV 已导出');
  document.getElementById('export-menu').classList.remove('show');
}

function toast(msg) {
  var t = document.getElementById('toast');
  t.textContent = msg;
  t.classList.add('show');
  setTimeout(function() { t.classList.remove('show'); }, 1500);
}

// ═══════════════════════════════════════════════════════════════
// Training modal
// ═══════════════════════════════════════════════════════════════

function defaultTrainName() {
  var b = document.getElementById('train-backend').value || 'torch';
  var d = new Date();
  var pad = function(n) { return String(n).padStart(2,'0'); };
  return 'e2e_'+b+'_'+d.getFullYear()+pad(d.getMonth()+1)+pad(d.getDate())+'_'+pad(d.getHours())+pad(d.getMinutes())+pad(d.getSeconds());
}

function openTrainingModal() {
  document.getElementById('training-modal').classList.add('show');
  if (!document.getElementById('train-name').value) document.getElementById('train-name').value = defaultTrainName();
  refreshTrainingStatus();
}

function closeTrainingModal() {
  document.getElementById('training-modal').classList.remove('show');
}

function syncTrainingForm() {
  var backend = document.getElementById('train-backend').value;
  document.getElementById('train-init').disabled = (backend !== 'torch');
  document.getElementById('train-name').value = defaultTrainName();
}

async function refreshTrainingStatus() {
  try {
    // P1 顺手（R8 登记）：状态轮询带 body deadline，挂起落离线。
    var res = await fetchJsonTimeout(
      serverUrl+'/api/training/status', undefined, 5000);
    if (!res.data) throw new Error('training status empty');
    renderTrainingStatus(res.data);
  } catch(err) {
    document.getElementById('train-status').textContent = '离线';
    document.getElementById('train-status').style.color = '#f85149';
  }
}

function renderTrainingStatus(d) {
  var job = d.job || {}, models = d.models || [];
  var st = document.getElementById('train-status'), modelEl = document.getElementById('train-model');
  var statusMap = {running:'训练中', done:'已完成', failed:'失败', idle:'空闲'};
  var statusKey = job.running ? 'running' : (job.returncode===0 ? 'done' : (job.error ? 'failed' : 'idle'));
  st.textContent = statusMap[statusKey] || '空闲';
  st.style.color = job.running ? '#d29922' : (job.returncode===0 ? '#3fb950' : (job.error ? '#f85149' : '#58a6ff'));
  modelEl.textContent = job.model_name || '—';
  var log = (job.log_tail||[]).join('\n');
  var logEl = document.getElementById('train-log');
  if (logEl) { logEl.textContent = log || '暂无训练任务。'; logEl.scrollTop = logEl.scrollHeight; }
  renderModelList(models);

  var init = document.getElementById('train-init');
  if (init) {
    var cur = init.value;
    init.innerHTML = '<option value="">无 (从头训练)</option>'+
      models.filter(function(m) { return m.backend === 'torch'; })
        .map(function(m) { return '<option value="'+m.name+'">'+m.name+'</option>'; }).join('');
    init.value = cur;
  }

  if (job.running && !trainingPollTimer) trainingPollTimer = setInterval(refreshTrainingStatus, 1500);
  if (!job.running && trainingPollTimer) { clearInterval(trainingPollTimer); trainingPollTimer = null; }
}

function renderModelList(models) {
  var el = document.getElementById('train-models');
  if (!el) return;
  if (!models.length) { el.innerHTML = '<span class="muted">暂无模型产物</span>'; return; }
  el.innerHTML = models.slice().sort(function(a,b) { return (b.mtime||0) - (a.mtime||0); }).map(function(m) {
    var metric = m.metrics||{};
    var loss = metric.mse != null ? (' mse '+Number(metric.mse).toFixed(4)) : (metric.mae != null ? (' mae '+Number(metric.mae).toFixed(4)) : '');
    var promote = m.promotable ? '<button onclick="promoteTrainingModel(\''+m.name+'\')">上线</button>' : '';
    return '<div class="model-row"><span><b style="color:#58a6ff">'+m.name+'</b><br><span class="muted">'+m.backend+' · 样本 '+(m.sample_count||'?')+loss+'</span></span><span>'+promote+'</span></div>';
  }).join('');
}

function readOptionalInt(id) {
  var v = document.getElementById(id).value.trim();
  return v ? parseInt(v,10) : null;
}

async function startTraining() {
  var payload = {
    backend: document.getElementById('train-backend').value,
    name: document.getElementById('train-name').value.trim(),
    init_from: document.getElementById('train-init').value,
    run_demo_seconds: readOptionalInt('train-run-demo'),
    epochs: readOptionalInt('train-epochs'),
    hidden: readOptionalInt('train-hidden')
  };
  try {
    var res = await fetchJsonTimeout(serverUrl+'/api/training/start', {
      method: 'POST',
      headers: {'Content-Type':'application/json'},
      body: JSON.stringify(payload)
    }, 20000);
    var d = res.data;
    if (!d || !d.ok) { toast((d && d.error)||'训练启动失败'); return; }
    toast('训练已启动');
    renderTrainingStatus({job:d.job, models:[]});
    refreshTrainingStatus();
  } catch(err) {
    toast(err && err.name === 'TimeoutError'
      ? '训练启动未确认（请求超时），请查训练状态' : '训练接口离线');
  }
}

var _envSeqGuard = createSeqGuard();
var _envAbort = null;
async function setEnvironment() {
  var lightingEl = document.getElementById('env-lighting');
  var weatherEl = document.getElementById('env-weather');
  var env = normalizeEnvironment(
    lightingEl && lightingEl.value, weatherEl && weatherEl.value);
  if (!env) {
    toast('时段/天气选择无效，未生效');
    if (lightingEl && userEnv.lighting) lightingEl.value = userEnv.lighting;
    if (weatherEl && userEnv.weather) weatherEl.value = userEnv.weather;
    return;
  }
  var seq = _envSeqGuard.next();
  if (_envAbort) { try { _envAbort.abort(); } catch (_) {} }
  userEnv.lighting = env.lighting;
  userEnv.weather = env.weather;
  userEnv.visibility_m = env.visibilityM;
  try {
    localStorage.setItem('flowboard_user_lighting', env.lighting);
    localStorage.setItem('flowboard_user_weather', env.weather);
    localStorage.setItem('flowboard_user_visibility', String(env.visibilityM));
  } catch (_) {}

  setUserEnvironment({
    lighting: env.lighting, weather: env.weather, visibilityM: env.visibilityM,
  });
  _envBadge = { text: '环境 ' + env.label + '（本地已生效，提交后端中…）', tone: 'ok' };
  _renderSceneBadges();

  try {
    _envAbort = typeof AbortController !== 'undefined' ? new AbortController() : null;
    // POST 本体超时（R7，R4 工程 P1）：只给 GET 加超时不够，POST
    // 挂起时徽标永停「提交后端中…」。超时落未确认态（见 catch），
    // 迟到响应被 fetchWithTimeout 丢弃不覆盖新态。
    var r = await fetchTimeout(serverUrl + '/api/environment', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      signal: _envAbort ? _envAbort.signal : undefined,
      body: JSON.stringify({
        lighting: env.lighting, weather: env.weather,
        visibility_m: env.visibilityM,
      })
    }, ENV_SUBMIT_TIMEOUT_MS);
    if (!_envSeqGuard.isCurrent(seq)) return;   // 过期响应不写状态
    if (!r.ok) throw new Error('HTTP ' + r.status);
    // 后端读回对账（R3）：GET 一致才说已确认生效，读不到/不一致
    // 降级「已提交，未确认生效」，不许把 POST 200 冒充生效
    var readback = null;
    // 读回 GET 3s 超时（R4 P1，R7 与 POST 同机制）：后端挂死不许
    // 徽标永停「提交中」，超时按未确认生效降级；控制器挂回
    // _envAbort，新一轮改环境可取消
    var getCtrl = typeof AbortController !== 'undefined'
      ? new AbortController() : null;
    _envAbort = getCtrl;
    try {
      // R8：deadline 覆盖到读回 body 读完，头到 body 挂也
      // 超时落未确认，不许徽标永停「提交后端中…」。
      var gr = await fetchJsonTimeout(serverUrl + '/api/environment', {
        signal: getCtrl ? getCtrl.signal : undefined,
      }, ENV_READBACK_TIMEOUT_MS);
      if (gr.response.ok) readback = gr.data;
    } catch (_) { readback = null; }
    if (!_envSeqGuard.isCurrent(seq)) return;
    var decision = envReadbackDecision(env, readback);
    _envBadge = { text: decision.text, tone: decision.confirmed ? 'ok' : 'warn' };
    _renderSceneBadges();
  } catch (e) {
    if (!_envSeqGuard.isCurrent(seq)) return;
    if (e && e.name === 'TimeoutError') {
      // POST 超时（R7）：离开提交中态，落诚实未确认，不假成功
      var timeoutDecision = envSubmitTimeoutDecision(env);
      _envBadge = { text: timeoutDecision.text, tone: 'warn' };
      _renderSceneBadges();
      toast('环境本地已生效，提交超时，未确认生效');
      return;
    }
    if (e && e.name === 'AbortError') return;
    console.error('[environment] update failed', e);
    _envBadge = { text: '环境 ' + env.label + '（本地已生效，后端提交失败）', tone: 'warn' };
    _renderSceneBadges();
    toast('环境本地已生效，后端提交失败');
  }
}

async function promoteTrainingModel(name) {
  try {
    var res = await fetchJsonTimeout(serverUrl+'/api/training/promote', {
      method: 'POST',
      headers: {'Content-Type':'application/json'},
      body: JSON.stringify({name: name})
    }, 20000);
    var d = res.data;
    toast(d && d.ok ? '已上线 '+name
      : ((d && (d.output||d.error)) || '上线失败'));
    refreshTrainingStatus();
  } catch(err) {
    toast(err && err.name === 'TimeoutError'
      ? '上线未确认（请求超时），请查模型状态' : '上线接口离线');
  }
}

// ═══════════════════════════════════════════════════════════════
// Operations modal (bag replay + learning loop)
// ═══════════════════════════════════════════════════════════════

function _renderOpsJob(idPrefix, job) {
  var stateEl = document.getElementById(idPrefix + '-state');
  var logEl = document.getElementById(idPrefix + '-log');
  if (stateEl) {
    stateEl.textContent = job && job.running ? ('运行中 (pid '+(job.pid||'?')+')') : '空闲';
    stateEl.style.color = job && job.running ? '#d29922' : '#58a6ff';
  }
  if (logEl) {
    var lines = (job && job.log_tail) || [];
    logEl.textContent = lines.length ? lines.join('\n') : ('ops-bag' === idPrefix ? '暂无 bag 回灌任务。' : '暂无学习闭环任务。');
    logEl.scrollTop = logEl.scrollHeight;
  }
}

function openOpsModal() {
  document.getElementById('ops-modal').classList.add('show');
  refreshOpsStatus();
  if (!opsPollTimer) opsPollTimer = setInterval(refreshOpsStatus, 1500);
}

function closeOpsModal() {
  document.getElementById('ops-modal').classList.remove('show');
  if (opsPollTimer) { clearInterval(opsPollTimer); opsPollTimer = null; }
}

function setOpsOutput(text) {
  var el = document.getElementById('ops-output');
  if (!el) return;
  el.textContent = text || '';
  el.scrollTop = el.scrollHeight;
}

async function refreshOpsStatus() {
  try {
    // P1 顺手（R8 登记）：状态轮询带 body deadline，挂起落离线。
    var res = await fetchJsonTimeout(
      serverUrl + '/api/ops/status', undefined, 5000);
    var d = res.data;
    if (!d || !d.ok) {
      setOpsOutput((d && d.error) || '获取运维状态失败');
      return;
    }
    var jobs = d.jobs || {};
    _renderOpsJob('ops-bag', jobs.bag_replay || {});
    _renderOpsJob('ops-learning', jobs.learning_loop || {});
  } catch(err) {
    setOpsOutput('运维接口离线');
  }
}

async function runOpsAction(action, extra) {
  var payload = Object.assign({ action: action }, extra || {});
  try {
    var res = await fetchJsonTimeout(serverUrl + '/api/ops/run', {
      method: 'POST',
      headers: {'Content-Type':'application/json'},
      body: JSON.stringify(payload)
    }, 20000);
    var d = res.data;
    if (!d || !d.ok) {
      setOpsOutput(((d && d.error) || '操作失败') +
        (d && d.output ? '\n' + d.output : ''));
      toast('操作失败');
    } else {
      var msg = d.message || d.output || (action + ' 执行成功');
      setOpsOutput(msg);
      toast('操作已提交');
    }
    refreshOpsStatus();
  } catch(err) {
    var opsTimeout = err && err.name === 'TimeoutError';
    setOpsOutput(opsTimeout ? '运维操作未确认（请求超时），请查状态'
                            : '运维接口离线');
    toast(opsTimeout ? '运维操作未确认（请求超时）' : '运维接口离线');
  }
}

function startBagReplay() {
  var path = (document.getElementById('ops-bag-path').value || '').trim();
  runOpsAction('bag_replay_start', { path: path });
}

function stopBagReplay() {
  runOpsAction('bag_replay_stop');
}

function runBagInfo() {
  var path = (document.getElementById('ops-bag-path').value || '').trim();
  runOpsAction('bag_info', { path: path });
}

function startLearningEval() {
  var model = (document.getElementById('ops-eval-model').value || '').trim();
  var duration = parseInt((document.getElementById('ops-eval-duration').value || '45').trim(), 10);
  var promote = !!document.getElementById('ops-eval-promote').checked;
  runOpsAction('learning_eval_start', { model: model, duration: duration, promote: promote });
}

function startLearningFull() {
  var backend = document.getElementById('ops-loop-backend').value;
  var collect = parseInt((document.getElementById('ops-loop-collect').value || '60').trim(), 10);
  var name = (document.getElementById('ops-loop-name').value || '').trim();
  var promote = !!document.getElementById('ops-loop-promote').checked;
  runOpsAction('learning_full_start', { backend: backend, collect: collect, name: name, promote: promote });
}

function stopLearningLoop() {
  runOpsAction('learning_stop');
}

// ═══════════════════════════════════════════════════════════════
// Dead-reckoning feed + 2D trail sync — runs inside updateAll() on
// every SSE data tick. This is the SINGLE feed point for the
// dead-reckoning engine, so it works whether 3D, 2D, or the 2D
// fallback is the active renderer.
// ═══════════════════════════════════════════════════════════════

var gpsHistory = [];

function sync2DTarget() {
  var m = (topoData.metrics || {}), scn = m.scene, v = m.vehicle || {};

  // ── Feed ground-truth into the central dead-reckoning engine ──
  // updateDeadReckon() dedups heartbeat frames and snaps the first
  // sample, so calling it every tick is safe.
  if (scn && scn.ego) {
    // vx/vy（世界系中心速度，含绕后轴切向分量）让死推算在掉头/急转弯时
    // 保持正确——只用 speed·(cos,sin) 外推会丢切向项导致车尾横移。
    // yaw_rate：heading 外推用（位置是斜坡外推、heading 是阶跃+平滑 →
    // 平滑器跟踪斜坡无滞后、跟踪阶跃有滞后 → 位置领先朝向 → 车身横着滑。
    // 与位置同构外推后位置/朝向完全同步，2026-08）。
    updateDeadReckon(
      scn.ego.x || 0,
      scn.ego.y || 0,
      scn.ego.speed || v.speed || 0,
      scn.ego.heading || 0,
      scn.ego.vx,
      scn.ego.vy,
      scn.ego.yaw_rate || 0,
      scn.t_us ? scn.t_us / 1e6 : undefined  // 仿真时间轴（交付抖动解耦）
    );
  } else if (v) {
    // Vehicle-only payload has no heading → derive from GPS history.
    var heading = _dr.lastHeading;
    gpsHistory.push({ x: v.x || 0, z: (v.y || 0) * 5 });
    if (gpsHistory.length > 60) gpsHistory.shift();
    if (gpsHistory.length > 1) {
      var l = gpsHistory[gpsHistory.length - 1];
      var p = gpsHistory[gpsHistory.length - 2];
      heading = Math.atan2(l.x - p.x, l.z - p.z);
    }
    updateDeadReckon(v.x || 0, v.y || 0, v.speed || 0, heading);
  }
}

// ═══════════════════════════════════════════════════════════════
// UI helpers
// ═══════════════════════════════════════════════════════════════

function toggleCard(hdr) {
  var card = hdr.closest ? hdr.closest('.card') : hdr.parentElement;
  if (!card) return;
  card.classList.toggle('collapsed');
  var btn = card.querySelector('.card-collapse-btn');
  if (btn) btn.setAttribute('aria-expanded',
    card.classList.contains('collapsed') ? 'false' : 'true');
  saveState();
  // If the 3D card was just expanded, resize the renderer
  setTimeout(function() {
    var card = hdr.closest ? hdr.closest('.card') : hdr.parentElement;
    if (card && !card.classList.contains('collapsed')) {
      resize3D();
    }
  }, 50);
}

/* 折叠/展开 HMI 专区卡片（快捷键 Shift+T；T 是红绿灯层，见 observe.js 路由表）。 */
function toggleHmiCard() {
  var card = document.getElementById('hmi-card');
  if (!card) return;
  card.classList.toggle('collapsed');
  saveState();
}

function resetView() {
  // 与双击空白/复位按钮同一语义：清拖拽偏移 + 用户 zoom 状态，
  // 重建不回弹到旧 transform（旧实现另起 d3.zoom 只动 DOM 不动状态）。
  _topoResetView();
}

/* 折叠只认真 button（R2 M6）：▼ span 改 button+aria-expanded，
 * 点工具栏空白/状态行不再误折叠整卡。 */
function initCardCollapse() {
  document.querySelectorAll('.card-header').forEach(function (hdr) {
    hdr.removeAttribute('onclick');
    var toggle = hdr.querySelector('.toggle');
    if (!toggle || toggle.tagName === 'BUTTON') return;
    var btn = document.createElement('button');
    btn.type = 'button';
    btn.className = 'toggle card-collapse-btn';
    btn.textContent = '▼';
    btn.title = '折叠/展开';
    btn.setAttribute('aria-label', '折叠/展开卡片');
    var card = hdr.closest('.card');
    btn.setAttribute('aria-expanded',
      card && card.classList.contains('collapsed') ? 'false' : 'true');
    btn.addEventListener('click', function (e) {
      e.stopPropagation();
      toggleCard(hdr);
    });
    toggle.replaceWith(btn);
  });
}

function initAll() {
  initCardCollapse();
  var urlInput = document.getElementById('url');
  if (urlInput) urlInput.value = serverUrl;
  refreshRouteChoices();
  // 独立地图模式：?map=<id>&route=<id> 时加载独立 HD map 覆盖仿真路网
  // （可视化与仿真解耦，方案 B：路网来自 map.json，实体来自感知输出）
  try {
    var params = new URLSearchParams(location.search);
    var mapId = params.get('map');
    if (mapId) {
      loadIndependentMap(mapId, params.get('route') || undefined).then(function(okFlag) {
        if (okFlag) toast('独立地图已启用：' + mapId + '（路网来自 map.json，实体来自感知）');
      });
    }
    /* ?lanediag=1 —— 直接进车道诊断视角（讨论"车压线/感知有没有看到车道线"
     * 时免去每次手点开关）。 */
    if (params.get('lanediag') === '1') setLaneDiag(true, {silent: true});
    /* ?hud=0 —— 录屏/截图时关掉底部驾驶态势 HUD */
    if (params.get('hud') === '0') setDriveHud(false, {silent: true});
  } catch (_) {}
  switchWorkspace(workspaceMode || 'observe');
  // 1. Initialize D3 topology graph
  initTopo();

  // 2. Initialize 3D scene (Three.js)
  init3DScene();
  // 工具栏/图层/画质/小地图与真实渲染态对齐（软件渲染自动低档等）
  syncObserveControls();
  _syncGameToggleUI();

  // 3. Initialize charts
  initCharts();

  // 3b. HUD 高度 → CSS 变量（事故时间轴据此避让，见 _initHudHeightObserver）
  _initHudHeightObserver();
  var hmiBody = document.getElementById('hmi-body');
  if (hmiBody) { initHmiPanel(hmiBody); updateHmi(true); }

  // 5. Restore saved UI state
  setTimeout(function() {
    var sel = document.getElementById('chart-range');
    if (chartTopic) document.getElementById('chart-topic').value = chartTopic;

    // Restore collapsed cards — but NEVER collapse the 3D scene card
    try {
      var s = JSON.parse(localStorage.getItem('flowboard')||'{}');
      (s.collapsed||[]).forEach(function(name) {
        document.querySelectorAll('.card-header h2').forEach(function(h) {
          var card = h.parentElement.parentElement;
          if (card.id === 'scene3d-card') return;
          if (h.textContent.trim().startsWith(name.substring(0,8))) card.classList.add('collapsed');
        });
      });
    } catch(e) {}
    // Restore persistent user environment (weather/lighting) 整对恢复
    var restoredEnv = normalizeEnvironment(userEnv.lighting, userEnv.weather);
    if (restoredEnv) {
      var elL = document.getElementById('env-lighting');
      var elW = document.getElementById('env-weather');
      if (elL) elL.value = restoredEnv.lighting;
      if (elW) elW.value = restoredEnv.weather;
      _envBadge = { text: '环境 ' + restoredEnv.label + '（本地已恢复）', tone: 'ok' };
      _renderSceneBadges();
    }
    if (restoredEnv) {
      setUserEnvironment({
        lighting: userEnv.lighting,
        weather: userEnv.weather,
        visibilityM: userEnv.visibility_m
      });
    }

    // Restore persistent user performance / quality tier
    // 恢复不暂停 PHM、软件渲染不越保护线（R2 工程硬伤）
    try {
      var decision = perfTierRestoreDecision(
        localStorage.getItem('flowboard_perf_tier'), {
          softwareRenderer: isSoftwareRendererActive(),
          currentTier: getPerfTier(),
        });
      if (decision.tier) {
        setPerfTier(decision.tier, { keepProtection: true });
        _syncPerfTierUI(getPerfTier(), 'manual', decision.text);
      } else if (decision.text) {
        _syncPerfTierUI(getPerfTier(), 'software', decision.text);
      }
    } catch (_e) {}

    // Ensure 3D card is always open on load
    var sc = document.getElementById('scene3d-card');
    if (sc) sc.classList.remove('collapsed');
    // Resize 3D renderer once card is visible
    setTimeout(resize3D, 200);

    // Re-resize on window resize (debounced)
    var _resizeDebounce;
    window.addEventListener('resize', function() {
      clearTimeout(_resizeDebounce);
      _resizeDebounce = setTimeout(resize3D, 100);
    });

    // On mobile: re-resize when 3D card scrolls into view
    try {
      var scene3dObserver = new IntersectionObserver(function(entries) {
        if (entries[0].isIntersecting) { resize3D(); scene3dObserver.disconnect(); }
      }, {threshold: 0.1});
      var scene3dElement = document.getElementById('scene3d');
      if (scene3dElement) scene3dObserver.observe(scene3dElement);
    } catch(e) {}
  }, 100);

  // 6. Connect to server (with fallback to demo)
  setTimeout(function() {
    doConnect().catch(function() { doSimulate(); });
  }, 100);
  setTimeout(function() { refreshTrainingStatus(); refreshOpsStatus(); }, 300);

  // 7. Background data simulation when not connected
  // P1 demo fallback：此循环仅在 !eventSource（未连接）时运行，等价 demo 模式。
  // 显式标 source='demo' 让 applyLiveStatus 一致显示水印；若 topoData 来源
  // 已是 live（服务器返回但随后断流，eventSource 为 null），保留原 source 不覆盖。
  setInterval(function() {
    // 只在真演示态跑模拟波动：连接中/断连重连时不许把空数据或最后已知
    // 的真数据改标 demo、更不许随机抖动指标冒充活数据（F0-C3）。
    if (!eventSource && !paused && _freshness.getState() === 'demo') {
      if (topoData && typeof topoData === 'object') {
        if (topoData.source !== 'live') topoData.source = 'demo';
      }
      var m = topoData.metrics||{}, b = m.bus||{}, l = m.latency||{};
      b.published = (b.published||1000) + Math.floor(Math.random()*50 - 25);
      b.delivered = (b.delivered||2000) + Math.floor(Math.random()*100 - 50);
      b.dropped = Math.random() < 0.05 ? (b.dropped||0) + 1 : (b.dropped||0);
      l.avg_us = Math.max(80, (l.avg_us||150) + Math.floor(Math.random()*20 - 10));
      l.p99_us = Math.max(200, (l.p99_us||400) + Math.floor(Math.random()*60 - 30));
      // 演示模式：让系统负载与各进程/线程 CPU 小幅波动，性能分析面板呈现实时变化
      var sm = m.sysmon;
      if (sm) {
        sm.cpu_total_pct = Math.max(2, Math.min(96, (sm.cpu_total_pct||0) + (Math.random()*6 - 3)));
        sm.load1 = Math.max(0.1, (sm.load1||0) + (Math.random()*0.4 - 0.2));
        (sm.procs||[]).forEach(function(p) {
          p.cpu_pct = Math.max(0.1, Math.min(95, (p.cpu_pct||0) + (Math.random()*4 - 2)));
          (p.threads||[]).forEach(function(t) {
            t.cpu_pct = Math.max(0.05, Math.min(90, (t.cpu_pct||0) + (Math.random()*2.5 - 1.25)));
          });
        });
      }
      updateAll();
      // 显式同步水印/状态（之前漏调，导致 demo 数据下 watermark 状态不稳定）
      applyLiveStatus(topoData);
    }
  }, 1000);
}

// ═══════════════════════════════════════════════════════════════
// Keyboard shortcuts — 单分发（路由表在 observe.js resolveShortcut）
// 一个按键最多一个动作：T=红绿灯 / Shift+T=HMI 折叠，L 接管中=近光、
// 非接管=标签，R 接管中=挡位、非接管=拓扑复位，Esc 按
// 钉住边 > 详情 > 独占整页 > 地图预览 优先级只关一层。
// ═══════════════════════════════════════════════════════════════

function _toggleVisGroup(kind) {
  if (kind === 'road') {
    var rg = window.__vis && window.__vis.roadGroup;
    if (!rg) { toast('道路层未就绪'); return; }
    rg.visible = !rg.visible;
    _setSceneStatus('道路层：' + (rg.visible ? '开' : '关'), 'ok');
    return;
  }
  var layerName = kind === 'traffic' ? 'infra' : 'agent';
  var label = kind === 'traffic' ? '红绿灯层' : '标签层';
  var layer = window.__vis && window.__vis.director &&
    window.__vis.director.getLayer(layerName);
  if (!layer) { toast(label + '未就绪'); return; }
  layer.visible = !layer.visible;
  _setSceneStatus(label + '：' + (layer.visible ? '开' : '关'), 'ok');
}

document.addEventListener('keydown', function (ev) {
  var action = resolveShortcut({
    key: ev.key,
    shiftKey: ev.shiftKey, ctrlKey: ev.ctrlKey,
    metaKey: ev.metaKey, altKey: ev.altKey,
    targetTag: ev.target && ev.target.tagName,
    targetId: ev.target && ev.target.id,
    isContentEditable: !!(ev.target && ev.target.isContentEditable),
    gameMode: gameMode,
  });
  if (!action) return;

  if (action === 'escape') {
    if (gameMode) {   // Esc 退出接管最高优先（R2）
      ev.preventDefault();
      toggleGameMode();
      return;
    }
    if (_topoPinnedEdge) { ev.preventDefault(); _clearTopoPinnedEdge(); return; }
    var panel = document.getElementById('detail-panel');
    if (_topoSelectedName || (panel && panel.classList.contains('open'))) {
      ev.preventDefault(); closeDetail(); return;
    }
    if (document.body.classList.contains('scene3d-fullpage')) {
      ev.preventDefault(); toggleSceneFullpage(false); return;
    }
    var modal = document.getElementById('map-preview-modal');
    if (_previewActive ||
        (modal && modal.style.display && modal.style.display !== 'none')) {
      ev.preventDefault(); closeMapPreview();
    }
    return;
  }
  if (action === 'game-gear') {
    ev.preventDefault();
    if (!ev.repeat) {
      gameGear = (gameGear === 'D') ? 'R' : 'D';
      setText('game-gear', gameGear);
      updateGameControl();
    }
    return;
  }
  if (action.indexOf('perc-radio:') === 0) {
    ev.preventDefault();
    var curMode = (ev.target.id || '').replace('perc-mode-', '');
    var nextMode = nextPerceptionMode(curMode, action.slice(11));
    if (nextMode) {
      setPerceptionModeUI(nextMode);
      var nb = document.getElementById('perc-mode-' + nextMode);
      if (nb && nb.focus) nb.focus({ preventScroll: true });
    }
    return;
  }
  if (action === 'game-drive') {
    ev.preventDefault();
    _gameBrakeHold = false;   // 用户再踩驾驶键才解除制动兜底
    var gkey = ev.key.length === 1 ? ev.key.toLowerCase() : ev.key;
    gameKeys[gkey] = true;
    updateGameControl();
    return;
  }
  if (action.indexOf('game-light-') === 0) {
    ev.preventDefault();
    if (!ev.repeat) toggleGameLight(action.slice('game-light-'.length));
    return;
  }
  if (action === 'game-blocked') {
    ev.preventDefault();
    if (!ev.repeat) toast('接管中该快捷键不可用（Esc 退出接管）');
    return;
  }
  if (action.indexOf('camera:') === 0) {
    ev.preventDefault();
    applyCameraMode(action.slice('camera:'.length));
    return;
  }
  ev.preventDefault();
  switch (action) {
    case 'topo-reset': resetView(); break;
    case 'toggle-hmi': toggleHmiCard(); break;
    case 'toggle-traffic': _toggleVisGroup('traffic'); break;
    case 'toggle-labels': _toggleVisGroup('labels'); break;
    case 'toggle-road': _toggleVisGroup('road'); break;
    case 'toggle-lane-diag': toggleLaneDiag(); break;
    case 'toggle-drive-hud': toggleDriveHud(); break;
    case 'toggle-perf':
      _setSceneStatus('性能浮层：' + (togglePerfOverlay() ? '开' : '关'), 'ok');
      break;
    case 'toggle-minimap': {
      var mm = toggleMinimap();
      if (mm === null) {
        toast('小地图未初始化');
        _setSceneStatus('小地图未初始化', 'warn');
      } else {
        _setSceneStatus('小地图：' + (mm ? '开' : '关'), 'ok');
      }
      break;
    }
    case 'toggle-fullpage':
      if (!ev.repeat) toggleSceneFullpage();
      break;
    case 'browser-fullscreen': {
      if (ev.repeat) break;
      var el = document.getElementById('scene3d-card') ||
        document.getElementById('scene3d');
      var failFs = function () {
        toast('浏览器全屏被拒绝');
        _setSceneStatus('浏览器全屏被拒绝', 'warn');
      };
      if (el) {
        try {
          var pr = document.fullscreenElement
            ? document.exitFullscreen()
            : (el.requestFullscreen ? el.requestFullscreen() : null);
          if (pr && pr.catch) pr.catch(failFs);
          if (!pr && !document.fullscreenElement) failFs();
        } catch (_) { failFs(); }
      } else failFs();
      break;
    }
  }
});

function toggleSceneFullpage(force) {
  var next = typeof force === 'boolean' ? force : !document.body.classList.contains('scene3d-fullpage');
  document.body.classList.toggle('scene3d-fullpage', next);
  var btn = document.getElementById('scene3d-fullpage-btn');
  if (btn) {
    btn.classList.toggle('active', next);
    btn.setAttribute('aria-pressed', next ? 'true' : 'false');
    if (!next && btn.focus) btn.focus({ preventScroll: true });
  }
  _setSceneStatus(next ? '独占整页（Esc 退出）' : '已退出独占整页', 'ok');
  setTimeout(resize3D, 30);
}

// ═══════════════════════════════════════════════════════════════
// Single namespace export — only `window.flowboard` is added to the
// global scope, holding references to every function the inline
// onclick handlers in index.html need.
// Phase 4.9: replaces ~30 individual window.X = X assignments.
// ═══════════════════════════════════════════════════════════════
window.flowboard = {
  // connect / data
  doConnect: doConnect,
  doSimulate: doSimulate,
  onMapChoiceChange: onMapChoiceChange,
  onRouteChoiceChange: onRouteChoiceChange,
  runSelectedRoute: runSelectedRoute,
  previewSelectedRoute: previewSelectedRoute,
  exitMapPreview: exitMapPreview,
  closeMapPreview: closeMapPreview,
  doPause: doPause,
  toggleSceneFullpage: toggleSceneFullpage,
  toggleLaneDiag: toggleLaneDiag,
  toggleDriveHud: toggleDriveHud,
  toggleVisLayer: toggleVisLayer,
  setPerceptionMode: setPerceptionModeUI,
  refreshIncidentTrace: function() { fetchIncidentTrace(true); },
  dismissIncidentTimeline: dismissIncidentTimeline,
  clearFrames: clearFrames,
  resetView: resetView,
  // filter
  onFilterChange: onFilterChange,
  clearTopicFilter: clearTopicFilter,
  // node detail
  showNodeDetail: showNodeDetail,
  closeDetail: closeDetail,
  // sysmon view switch
  switchSysView: switchSysView,
  // perf window
  setPerfMode: setPerfMode,
  selectPerfProc: selectPerfProc,
  selectPerfThread: selectPerfThread,
  // scene view switch (3D / BEV) 与相机单入口
  switchSceneView: switchSceneView,
  setCameraMode: function (mode) { applyCameraMode(mode); },
  resetCamera: function () {
    if (resetCamera()) _setSceneStatus('相机已重置', 'ok');
    else {
      toast('3D 场景未就绪，相机未重置');
      _setSceneStatus('相机重置未生效：3D 未就绪', 'warn');
    }
  },
  resetMapView: function () {
    if (resetMapView()) _setSceneStatus('相机已回到自车', 'ok');
    else {
      toast('3D 场景未就绪，相机未回到自车');
      _setSceneStatus('相机回到自车未生效：3D 未就绪', 'warn');
    }
  },
  setPerfTier: setPerfTier,
  onPerfTierChange: function (tier) {
    var t = normalizePerfTier(tier);
    if (!t) {
      toast('未知画质档：' + tier);
      _syncPerfTierUI(getPerfTier(), 'manual');
      return;
    }
    var actual = setPerfTier(t);
    if (actual !== t) {
      toast('画质切换未生效');
      _syncPerfTierUI(getPerfTier(), getPerfTierSource());
      return;
    }
    try {
      localStorage.setItem('flowboard_perf_tier', t);
    } catch (_e) {}
    _syncPerfTierUI(getPerfTier(), 'manual');
  },
  // minimap
  toggleMinimap: function () {
    var mm = toggleMinimap();
    if (mm === null) {
      toast('小地图未初始化');
      _setSceneStatus('小地图未初始化', 'warn');
    } else {
      _setSceneStatus('小地图：' + (mm ? '开' : '关'), 'ok');
    }
  },
  toggleGameMode: toggleGameMode,
  rescueGameVehicle: rescueGameVehicle,
  toggleGameLight: toggleGameLight,
  // C.2: NPC detail panel
  closeNPCDetail: closeNPCDetail,
  // export
  toggleExportMenu: toggleExportMenu,
  exportPNG: exportPNG,
  exportCSV: exportCSV,
  // training
  openTrainingModal: openTrainingModal,
  closeTrainingModal: closeTrainingModal,
  syncTrainingForm: syncTrainingForm,
  refreshTrainingStatus: refreshTrainingStatus,
  startTraining: startTraining,
  setEnvironment: setEnvironment,
  promoteTrainingModel: promoteTrainingModel,
  // ops
  openOpsModal: openOpsModal,
  closeOpsModal: closeOpsModal,
  refreshOpsStatus: refreshOpsStatus,
  startBagReplay: startBagReplay,
  stopBagReplay: stopBagReplay,
  runBagInfo: runBagInfo,
  startLearningEval: startLearningEval,
  startLearningFull: startLearningFull,
  stopLearningLoop: stopLearningLoop,
  // diag
  clearDiag: clearDiag,
  // card collapse
  toggleCard: toggleCard,
  toggleHmi: toggleHmiCard,
  switchWorkspace: switchWorkspace,
  // charts
  onChartTopicChange: function () { /* delegated via charts.js */ },
  onChartRangeChange: function () { /* delegated via charts.js */ },
  // debug exports (read-only refs for console inspection)
  _dr: _dr,
  _topoData: function () { return topoData; },
  _freshness: function () { return _freshnessResult; },
  _observe: function () {
    return {
      cameraMode: _cameraMode, gameMode: gameMode,
      releaseFailed: _gameReleaseFailed, brakeHold: _gameBrakeHold,
      linkDown: _gameLinkDown, failStreak: _gameControlFailStreak,
      laneDiagOn: laneDiagOn, incidentFilter: _incidentFilter,
      incidentModel: _incidentModel,
    };
  },
  _auditMaterials: function () { return _auditSceneMaterials(scene3d); }
};

// Chart delegation now lives entirely inside charts.js (onChartTopicChange /
// onChartRangeChange are ES module exports) and is exposed via the
// window.flowboard namespace above. No more window.* assignments here.

// ═══════════════════════════════════════════════════════════════
// Boot
// ═══════════════════════════════════════════════════════════════

window.addEventListener('keyup', function (e) {
  if (!gameMode) return;
  var key = e.key.length === 1 ? e.key.toLowerCase() : e.key;
  if (['ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight',
       'w', 'a', 's', 'd', ' '].indexOf(key) < 0) return;
  // 空格/方向键 keyup 不许激活聚焦按钮或滚动页面（急刹键的另一半）
  e.preventDefault();
  gameKeys[key] = false;
  updateGameControl();
});
document.addEventListener('visibilitychange', function () {
  if (document.hidden && shouldReleaseGameOn('visibilityhidden')) {
    releaseGameMode('visibilityhidden');
  }
});
window.addEventListener('blur', function () {
  if (shouldReleaseGameOn('blur')) releaseGameMode('blur');
});
window.addEventListener('pagehide', function () {
  if (shouldReleaseGameOn('pagehide')) releaseGameMode('pagehide');
});

document.addEventListener('DOMContentLoaded', initAll);
