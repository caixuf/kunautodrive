// ═══════════════════════════════════════════════════════════════
// FlowBoard — Entry Point ES Module
// ═══════════════════════════════════════════════════════════════
// Imports from sub-modules
import { init3DScene, resize3D, update3D, sceneReady, scene3d, setTopoData as setTopoData3D, setDebugCam, setCameraMode as setVisCameraMode, getCameraMode as getVisCameraMode, resetCamera, resetMapView, setPerfTier, getPerfTier, getPerfTierSource, isSoftwareRendererActive, togglePerfOverlay, toggleMinimap, setRenderPaused, setLaneDiagVisible, setUserEnvironment } from './vis/main.js';
import { initCharts, updateCharts, onChartTopicChange, onChartRangeChange, setTopoData as setTopoDataChart, setChartFreshness } from './charts.js';
import { fmtCount, fmtLatUs, fmtHz, deliveryRatio, topicRisk, sortTopics, summarizeTopics, summarizeEndpoints, frameSampleDecision, frameDelta, emptyState, qosSignature, buildFreqIndex, frameTone, endpointState, filterEndpoints, groupEndpoints, qosRowKey, needsFullAppend, fmtLatCell, frameLineModel, matrixGroupClickOverride, fmtGroupHeader, matrixSignature, qosReliability, latTone, frameIntervalNote, frameSparseNote, freqLabel, matrixExpandAllAllowed, endpointStateLabel, collapseRepeatedFrames, isSameRestartFrame, restartValueKey, annotateEndpointFreq, isFrozenFreshness, frameObservedMsAfter, frameIntervalState } from './analyze.js';
import { safeCall, reportDiag, clearDiag, _auditSceneMaterials } from './utils.js';
import { updateDeadReckon, _dr, initDeadReckon, tickDeadReckon } from './vis/core/DeadReckon.js';
import { decideEgoFeed } from './vis/core/EgoFeed.js';
import { formatHudSpeed, speedFillFraction } from './vis/hud/DriveHudSpeed.js';
import { selectCurrentMotionSegment } from './vis/math/Trajectory.js';
import { mapToRoadNetwork } from './showcase/sceneAdapter.js';
import { toTopo } from './mapPreview.js';
import { computeDrivingStatus, freshnessPresentation, formatTtc, ttcRiskFrac } from './vis/hud/DrivingStatus.js';
import { buildHmiState, linkDelayPresentation } from './vis/hud/HmiModel.js';
import { initHmiPanel, updateHmiPanel, applyFreshnessRoot } from './vis/hud/HmiPanel.js';
import { createFreshnessTracker, extractFreshnessSample, formatDataAge, freshnessReasonText } from './freshness.js';
import { escapeCsvCell, safeClassToken, reportDiagEvent, resolveDiag, freshnessDiag, nodeDetailModel, npcDetailModel, matchThreadNode, renderDiag, diagCenter } from './diag.js';
import { freshnessBadge, perfShouldSample, dedupePerfItems, pickDefaultPerf, findThreadOwner, validateTrainingForm, validateOpsForm, validateModelName, confirmSpec, jobStatus, nextFocusIndex, decodeJsonResponse, assertTrainingStatus, assertOpsStatus, assertExecResponse, humanizeApiError, createInFlightGuard, pollDelayMs, shouldStopPolling, sortPerfByCpu, perfListSignature, sameNameCounts, loadTone, dropRatePct, fmtMemMB, memChartScale, axisMaxWithHeadroom, isUnknownOutcome, sysmonIssues, numOrNull, lastSegmentValues, validateJobShape, bagInfoSummaryLines, bagInfoFullText } from './opsPerf.js';
import { aggregateLinks, layoutTopology, edgePath, statusColor, stageMeta, topoSignature, endpointRole as endpointRoleFromCaps, TOPO_LABEL_X, TOPO_COUNT_RIGHT, exportBannerLayout } from './topology.js';
import { UI, STATE, FONT, BREAKPOINTS, tokenRgba } from './vis/theme/tokens.js';
import { isWorkspace, nextSidebarState, sidebarModeForWidth, workspaceKeyTarget, freshnessPillClass, connectionPillClass, shortRouteLabel } from './shell.js';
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

/* localStorage 统一入口：失败显式 console.warn，不静默吞（R1） */
function lsGet(key) {
  try { return localStorage.getItem(key); }
  catch (e) { console.warn('[flowboard] localStorage 读取失败', key, e); return null; }
}
function lsSet(key, value) {
  try { localStorage.setItem(key, value); return true; }
  catch (e) { console.warn('[flowboard] localStorage 写入失败', key, e); return false; }
}
var userEnv = { lighting: null, weather: null, visibility_m: null };
userEnv.lighting = lsGet('flowboard_user_lighting') || null;
userEnv.weather = lsGet('flowboard_user_weather') || null;
var _savedVis = lsGet('flowboard_user_visibility');
if (_savedVis) userEnv.visibility_m = strictNum(_savedVis);
// 存量非法整对校验清存量（R2 P1）：半对/非法不许恢复出怪状态
if ((userEnv.lighting || userEnv.weather) &&
    !normalizeEnvironment(userEnv.lighting, userEnv.weather)) {
  userEnv = { lighting: null, weather: null, visibility_m: null };
  try {
    localStorage.removeItem('flowboard_user_lighting');
    localStorage.removeItem('flowboard_user_weather');
    localStorage.removeItem('flowboard_user_visibility');
  } catch (_) {}
}

function setText(id, val) {
  var el = document.getElementById(id);
  if (el) el.textContent = val;
}

/* F0-C4/D10 + R2 M1/M9：本文件 innerHTML 只许清空，
 * 后端字符串一律 DOM/textContent 构建（ops/perf/线程/帧行全 DOM），
 * 源码门禁在 tests/flowboard_diag.test.mjs；escapeHtml 单处实现
 * 在 opsPerf.js 供纯逻辑层使用。 */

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
    resolveDiag('independent-map', '独立地图载入成功');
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
    resolveDiag('independent-map', '独立地图载入成功');
    return true;
  } catch (error) {
    console.warn('[independent-map] load failed:', error && error.message);
    _independentMapActive = false;
    reportDiagEvent({ level: 'error', source: 'independent-map', key: 'independent-map',
      message: '独立地图载入失败：' + mapId, detail: error && error.message });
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
    resolveDiag('map-routes', '路线接口恢复');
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
  } catch (err) {
    // F0-C4：回退内置路线不再静默——诊断条留痕（不弹 Toast 刷屏）
    reportDiagEvent({ level: 'warn', source: 'map-routes', key: 'map-routes',
      message: '路线接口失败，已回退内置路线（可能过期）',
      detail: err && err.message, toast: false, persistent: true });
    return MAP_ROUTES[mapId] || [];
  }
}

async function refreshRouteChoices() {
  var map = document.getElementById('map-choice');
  var routes = document.getElementById('route-choice');
  if (!map || !routes) return;
  routes.textContent = '';
  var loading = document.createElement('option');
  loading.value = ''; loading.textContent = '加载路线中…';
  routes.appendChild(loading);
  var items = await fetchMapRoutes(map.value);
  // F0-C4：路线 id/name 是后端字符串，DOM 赋值不拼 innerHTML
  routes.textContent = '';
  items.forEach(function (item) {
    var opt = document.createElement('option');
    opt.value = item.id == null ? '' : String(item.id);
    /* 闭合态短文案整行可读，全文在 option title + 下方 help 行（R2） */
    opt.textContent = shortRouteLabel(item.name, item.draft);
    opt.title = item.name == null ? '' : String(item.name);
    routes.appendChild(opt);
  });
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
  route.title = item ? String(item.name || '') : '';
  if (map.selectedOptions && map.selectedOptions[0]) map.title = map.selectedOptions[0].title || '';
  help.classList.toggle('draft', !!(item && item.draft));
  help.textContent = item
    ? (item.draft ? item.name + '（草稿，暂不允许启动仿真）'
                  : item.name + ' · 可运行：' + item.scenario)
    : '暂无可用路线';
}

async function runSelectedRoute() {
  var map = document.getElementById('map-choice');
  var route = document.getElementById('route-choice');
  var items = map ? (MAP_ROUTE_CACHE[map.value] || MAP_ROUTES[map.value] || []) : [];
  var item = map && route && items.find(function (entry) {
    return entry.id === route.value;
  });
  if (!item || item.draft || !item.scenario) {
    toast('该路线尚未通过闭环验证', { level: 'warn', source: 'sim-run', key: 'sim-run' });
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
      toast((result && result.error) || '仿真启动失败',
        { level: 'error', source: 'sim-run', key: 'sim-run' });
      return;
    }
    resolveDiag('sim-run', '仿真启动成功');
    toast('已启动路线：' + item.name + ' (PID ' + result.pid + ')', { source: 'sim-run' });
  } catch (error) {
    toast(error && error.name === 'TimeoutError'
      ? '仿真启动未确认（请求超时），请查仿真状态' : '仿真启动接口离线',
      { level: 'error', source: 'sim-run', key: 'sim-run',
        detail: error && error.message });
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
    resolveDiag('map-preview', '地图预览载入成功');
    update3D(topoData);
    _prePreviewCamera = _cameraMode;
    applyCameraMode('orbit');
    resetMapView();
    var banner = document.getElementById('scene3d-preview-banner');
    var title = document.getElementById('scene3d-preview-title');
    if (banner) {
      if (title) title.textContent = '🗺️ 正在预览：' + mapId + ' · ' + (routeId || 'main');
      banner.classList.remove('u-hidden');
    }
    toast('已直接在主 3D 视口载入：' + mapId + ' · ' + (routeId || 'main'));
  } catch (err) {
    console.warn('Direct 3D map load failed, fallback to modal:', err);
    toast('主视口载入失败，已改用地图预览弹窗',
      { level: 'warn', source: 'map-preview', key: 'map-preview',
        detail: err && err.message });
    var modal = document.getElementById('map-preview-modal');
    var frame = document.getElementById('map-preview-frame');
    if (modal && frame) {
      setRenderPaused(true);
      modal.classList.remove('u-hidden');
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
  if (banner) banner.classList.add('u-hidden');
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
  if (modal) modal.classList.add('u-hidden');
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
  if (!modal || modal.classList.contains('u-hidden')) return;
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
/* 显隐一律走 class（.u-hidden 带 !important）。
 * 用 style.display='' 「恢复显示」只会清掉内联样式、回落 CSS 规则 —— 而规则
 * 本身就是 display:none，等于没恢复（合并波把内联 display:none 换成 class 后的回归防线）。 */
function showEl(id, show) {
  var el = document.getElementById(id);
  if (el) el.classList.toggle('u-hidden', !show);
}
/* 只换语义色调、保留元素上其它 class（避免 className 整体覆盖把布局类冲掉）。 */
function setTone(el, tone) {
  if (!el) return;
  el.classList.remove('tone-ok', 'tone-info', 'tone-warn', 'tone-bad', 'tone-idle');
  if (tone) el.classList.add(tone);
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
var COLORS = {1:UI.success,2:UI.accent,4:UI.warn,8:UI.violet,0:UI.danger};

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
  var saved = JSON.parse(lsGet('flowboard')||'{}');
  if (saved.url) serverUrl = saved.url;
  if (saved.topic) chartTopic = saved.topic;
  if (saved.workspace) workspaceMode = saved.workspace;
} catch(e) {}

serverUrl = normalizeServerUrl(serverUrl);

// ═══════════════════════════════════════════════════════════════
// Utility helpers (not in utils.js because they depend on app state)
// ═══════════════════════════════════════════════════════════════

/* pill 样式后缀真单源（shell.js）：五态走 freshnessPillClass，
 * 连接过程态走 connectionPillClass；这里只渲染，不再硬编码映射。 */
function setConnStatus(cls, text) {
  var el = document.getElementById('conn-dot');
  if (el) { el.className = 'pill pill-'+cls; el.textContent = text; }
  var mini = document.getElementById('conn-dot-mini');
  if (mini) { mini.className = 'pill pill-'+cls+' conn-mini'; mini.textContent = text; }
  var railDot = document.getElementById('rail-dot');
  if (railDot) railDot.className = 'rail-dot pill-'+cls;
  var railStatus = document.getElementById('rail-status');
  if (railStatus) railStatus.setAttribute('aria-label', text.replace('● ', '') + '，点击展开侧栏');
  var railText = document.getElementById('rail-status-text');
  if (railText) railText.textContent = ({live:'已连接',warn:'陈旧',disconnected:'断开',dead:'离线',demo:'演示',unknown:'校验中'})[cls] || '校验中';
}
function setFreshnessPill(state, text) { setConnStatus(freshnessPillClass(state), text); }
function setConnectionPill(processState, text) { setConnStatus(connectionPillClass(processState), text); }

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
      el.removeAttribute('data-stale');
      el.className = 'u-hidden';
      el.textContent = '';
    }
    return;
  }
  // 顶部横幅（不遮挡画面主体）：陈旧/断连/校验中时明确标注画面为
  // 最后已知状态，与场景去饱和降级（style.css body[data-freshness]）配套。
  el.setAttribute('data-stale', '1');
  el.className = 'freshness-banner tone-' + (tone || 'warn');
  el.textContent = text || '数据陈旧 · 画面为最后已知状态';
}

/* ── 新鲜度渲染（F0-C3/D1）──
 * 判读全部在 freshness.js 纯状态机里，单处实现；这里只把 state 翻译成
 * pill / 详情行 / 拓扑徽标与降级类，HUD 诊断芯片与节点 alive 呈现读
 * 同一份 _freshnessResult，保证各处口径一致：陈旧时不许任何一处报绿。 */
/* F0-C4：新鲜度五态进诊断中心。只在状态迁移/陈旧升 crit 时上报
 * （年龄增长只 updateOnly 刷新文案，不计数不重弹）；回 live 自动
 * resolve 并报绿——绿只许真活。unknown 首帧校验不报（正常瞬态），
 * 从已确立状态退化到 unknown 才留痕；demo 紫色 info 只进诊断条。 */
var _diagFreshSig = '';
var _diagFreshAgeSec = -1;
var _diagFreshLevel = null;
var _lastRecoveryToastMs = 0;
function _syncFreshnessDiag(result, prevState) {
  var d = freshnessDiag(result.state, result.dataAgeSec);
  var sig = result.state + ':' + (d ? d.level : '');
  if (sig === _diagFreshSig) {
    var ageSec = Math.round(result.dataAgeSec || 0);
    if (d && result.state === 'stale' && ageSec !== _diagFreshAgeSec) {
      _diagFreshAgeSec = ageSec;
      reportDiagEvent({ level: d.level, tone: d.tone, source: 'freshness',
        key: 'freshness', message: d.message, updateOnly: true, toast: false });
    }
    return;
  }
  var prevLevel = _diagFreshLevel;
  _diagFreshSig = sig;
  _diagFreshLevel = d ? d.level : null;
  _diagFreshAgeSec = Math.round(result.dataAgeSec || 0);
  if (result.state === 'live') {
    var was = resolveDiag('freshness', '数据恢复实时');
    resolveDiag('connect', '连接恢复');
    if (was && prevState && prevState !== 'live' && prevState !== 'unknown') {
      // E9 恢复 Toast 去抖：15s 内反复翻转只进历史合并 ×N
      // （首末时间在历史行），不逐次弹；首恢复正常弹。
      var nowMs = Date.now();
      var debounce = nowMs - _lastRecoveryToastMs < 15000;
      if (!debounce) _lastRecoveryToastMs = nowMs;
      reportDiagEvent({ level: 'info', tone: 'live', source: 'freshness',
        key: 'freshness-recovered', message: '数据恢复实时',
        diag: false, historyOnly: true, event: true,
        toast: !debounce });
    }
    return;
  }
  if (!d) return;
  if (result.state === 'unknown' &&
      (!prevState || prevState === 'unknown' || prevState === 'demo')) return;
  // Toast 只在新集/升级时弹（E2）：crit 降 warn 只更新诊断条，
  // 不再弹一条 warn；warn 升 crit / 转断连才弹，超时自动收。
  var rank = { info: 0, warn: 1, error: 2, crit: 3 };
  var escalated = prevLevel == null || rank[d.level] > rank[prevLevel];
  var newEpisode = !prevState || prevState === 'live' || prevState === 'demo';
  var toDisconnected = result.state === 'disconnected' &&
    prevState && prevState !== 'disconnected';
  reportDiagEvent({ level: d.level, tone: d.tone, source: 'freshness',
    key: 'freshness', message: d.message,
    detail: freshnessReasonText(result.reason), persistent: true,
    // stale crit → disconnected crit 同级恶化真补弹（R3 E2）：
    // forceToast 突破已读静默，Toast 文案更新为断连口径。
    forceToast: toDisconnected,
    toast: (result.state === 'stale' || result.state === 'disconnected') &&
      (escalated || newEpisode || toDisconnected) });
}
function _renderFreshness(result, opts) {
  opts = opts || {};
  var prevState = _freshnessResult && _freshnessResult.state;
  _syncFreshnessDiag(result, prevState);
  _freshnessResult = result;
  // F4 R4：新鲜度判读处直接插断点——live→静默 stale（无新帧、
  // updatePerf 不跑）→live 之间必须有断口，不连假线。
  if (prevState && prevState !== result.state && typeof _perfBreakAll === 'function') {
    _perfBreakAll();
    _perfPrevState = result.state;
  }
  document.body.setAttribute('data-freshness', result.state);
  setChartFreshness(result.state, result.ageMs);
  // F2 四组件徽标与新鲜度同源同步，不等各自 1Hz 表格节流（防口径不一致）
  var _ft = _freshnessTone();
  ['qos-badge', 'frames-badge', 'matrix-badge'].forEach(function(id) {
    _analyzeBadge(id, _ft.label, _ft.tone);
  });
  /* HUD/HMI 根节点自带新鲜度类驱动自身转色，不依赖 body 属性（双源
   * 不一致时以根节点判读为准）；这里与 updateDriveHud/updateHmi 同步。 */
  _syncFreshnessRoots(result.state);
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
    setFreshnessPill('live', '● 已连接');
    detailText = '实时数据';
    _set3DStaleMessage(false);
  } else if (result.state === 'stale') {
    setFreshnessPill('stale', '● 数据陈旧') /* 年龄只在详情行，不与 pill 重复 */;
    detailText = '数据年龄 ' + (ageText || '未知') + ' · 节点状态为最后已知值';
    badgeText = '数据陈旧' + (ageText ? ' ' + ageText : '');
    degraded = true;
    _set3DStaleMessage(true,
      '数据陈旧' + (ageText ? ' ' + ageText : '') + ' · 画面为最后已知状态',
      freshnessPresentation(result).tone);
  } else if (result.state === 'disconnected') {
    setFreshnessPill('disconnected', opts.pillText || '● 连接断开');
    detailText = '连接断开' + (ageText ? ' · 数据年龄 ' + ageText : '') + ' · 节点状态为最后已知值';
    badgeText = '连接断开';
    degraded = true;
    _set3DStaleMessage(true, '连接断开 · 画面为最后已知状态', 'crit');
  } else if (result.state === 'demo') {
    setFreshnessPill('demo', '● 演示模式');
    detailText = '演示数据，非实时链路';
    badgeText = '演示数据';
    degraded = true; // 拓扑去饱和紫调（style.css body[data-freshness=demo]）
    _set3DStaleMessage(false);
  } else { // unknown：证据不足不报绿
    setFreshnessPill('unknown', '● 校验数据中');
    detailText = '数据校验中 · 尚无可信数据';
    badgeText = '新鲜度校验中';
    degraded = true;
    _set3DStaleMessage(true, '数据校验中 · 尚无可信数据', 'unknown');
  }
  if (wm) wm.classList.toggle('u-hidden', result.state !== 'demo');
  if (detail) {
    detail.textContent = detailText;
    detail.title = reasonText;
    detail.className = 'freshness-detail freshness-' + result.state;
  }
  if (badge) {
    badge.textContent = badgeText;
    badge.title = reasonText;
    badge.className = 'freshness-badge freshness-' + result.state +
      (badgeText ? '' : ' u-hidden');
  }
  if (topo) topo.classList.toggle('is-stale', degraded);
  // F3/F4 徽标与 pill/拓扑同口径（freshnessBadge 纯映射，五态不借色）
  var _fb = freshnessBadge(result.state, ageText);
  ['ops-freshness', 'perf-freshness'].forEach(function(id) {
    var el = document.getElementById(id);
    if (el) { el.textContent = _fb.text; el.className = 'freshness-badge ' + _fb.cls; el.title = reasonText; }
  });
  if (pill) pill.title = detailText + '（' + reasonText + '）';
  /* R10 diag/fresh 年龄收进共享门：旧口径这里直写 dh-diag 年龄
   * 与 dh-fresh 标签，HMI 横幅年龄却走 updateHudHmi 250ms 门，
   * 同页 HUD 年龄先走一步、HMI 横幅停上一帧（diag 5秒 vs
   * 横幅 4秒同页打架）。现在 diag/fresh 只由共享门内的
   * _updateDriveHudInner 以同一 fresh snapshot 渲染，与 HMI
   * 横幅/tag/诊断行同帧同年龄；本函数只更新 pill/详情/根类
   * 并经下方 renderKey/状态切换触发共享门。 */
  var renderKey = result.state + ':' + Math.round(result.dataAgeSec || 0);
  if (renderKey !== _lastFreshnessRenderKey) {
    _lastFreshnessRenderKey = renderKey;
    _renderNodeStatus();
    // F0-C4：详情注记年龄与 pill 同步（陈旧/断连时每秒刷新注记，
    // 不许面板停在打开时的年龄与 pill 对不上）
    if (result.state === 'stale' || result.state === 'disconnected') {
      _refreshDetailIfOpen();
    }
    /* 非 live 且无新帧时，HMI 横幅/诊断的数据年龄也要随 tick 走，
     * 不许停在切换瞬间的值装新鲜。走非 force 路径受 updateHudHmi
     * 共享 250ms 限流，tick 约 1Hz 时年龄照常推进（注释与代码同口径）。 */
    if (result.state !== 'live') updateHudHmi(false);
  }
  // 状态切换时同步重渲染 HUD/HMI 文案面（「全部正常/前方畅通」类
  // 绿色语义文案要随新鲜度降级/加最后已知限定）：无新帧时
  // updateAll 不跑，只靠 tick 改 pill 会留下文案残影。
  _renderMinimapLabel(result.state);
  /* 非 live 每轮 tick 都刷新 HUD/HMI（vehicle：衰减/年龄跟上，不冻在
   * 切换瞬间）；状态切换专属动作（接管释放/工作区重渲染）只在切换时。
   * HUD+HMI 走共享门 updateHudHmi 同帧同 snapshot（hud 波单源）。 */
  if (prevState !== result.state || result.state === 'stale' ||
      result.state === 'disconnected' || result.state === 'unknown') {
    if (prevState !== result.state) {
      // 接管中数据离开 live 立即释放（R2 H1），同 blur 路径
      if (gameMode && result.state !== 'live') {
        releaseGameMode('freshness:' + result.state);
      }
      if (gameTogglePending && result.state !== 'live') {
        _gameReleaseIntent = '数据离开实时（' + result.state + '）';
      }
      _syncGameToggleUI();
      if (workspaceMode === 'perf') updatePerf();
      if (workspaceMode === 'operate') renderOpsOverview();
      if (_lastIncidentTrace) renderIncidentTimeline(_lastIncidentTrace, false);
    }
    updateHudHmi(true);
    if (laneDiagOn) updateLaneDiagHud(true);
    if (gameMode) updateGameHud();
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

/* 节点状态列表：updateMetrics 与新鲜度状态变化时共用一处渲染。
 * F0-C4：签名（节点名/alive/PID + 新鲜度态）未变不重建——旧实现
 * 每秒全量重建，键盘焦点在列表内会被换掉落回 body，详情 Esc
 * 归还的焦点也撑不过一秒。呈现只依赖签名内字段，跳过无副作用。 */
var _nodeStatusSig = null;
function _renderNodeStatus() {
  var el = document.getElementById('node-status');
  if (!el) return;
  var ns = Array.isArray(topoData.nodes) ? topoData.nodes : [];
  var sig = ((_freshnessResult && _freshnessResult.state) || '') + '|' +
    ns.map(function(n) {
      return (n.name || '') + ':' + (n.alive === false ? 0 : 1) + ':' + (n.pid || '');
    }).join(',');
  if (sig === _nodeStatusSig && el.childNodes.length) return;
  _nodeStatusSig = sig;
  // 焦点保全：合法重建（新鲜度翻转/节点增减）也不许把键盘焦点
  // 换掉落回 body——记 aria-label，重建后还给同名入口。
  var active = document.activeElement;
  var focusLabel = (active && el.contains(active))
    ? active.getAttribute('aria-label') : null;
  el.textContent = '';
  if (!ns.length) {
    var empty = document.createElement('span');
    empty.style.color = UI.textFaint;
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
    // F0-C4：详情入口键盘可达（Enter/Space 与点击同路径）
    stateSpan.setAttribute('role', 'button');
    stateSpan.setAttribute('tabindex', '0');
    stateSpan.setAttribute('aria-label', '查看节点详情 ' + (n.name || ''));
    stateSpan.addEventListener('click', function() { showNodeDetail(n.name); });
    stateSpan.addEventListener('keydown', function(ev) {
      if (ev.key === 'Enter' || ev.key === ' ') {
        ev.preventDefault(); showNodeDetail(n.name);
      }
    });
    row.appendChild(nameSpan);
    row.appendChild(stateSpan);
    el.appendChild(row);
  });
  if (focusLabel) {
    var back = el.querySelector(
      '[aria-label="' + focusLabel.replace(/"/g, '\\"') + '"]');
    if (back) back.focus();
  }
}

/* 节点 alive 的统一呈现：新鲜度陈旧/断连时，alive 只是最后已知值，
 * 不许继续绿「运行中」报喜。节点列表与详情面板共用这一处。 */
function _alivePresentation(n) {
  if (n.alive === false) return { color: STATE.offline, icon: '💀', label: '离线', short: '离线' };
  var st = _freshnessResult && _freshnessResult.state;
  if (st === 'stale') {
    return { color: STATE.stale, icon: '◐', label: '陈旧（最后已知运行）', short: '陈旧' };
  }
  if (st === 'disconnected') {
    return { color: STATE.disconnected, icon: '○', label: '断连（最后已知运行）', short: '断连' };
  }
  if (st === 'demo') {
    return { color: STATE.demo, icon: '◐', label: '演示运行（模拟）', short: '演示' };
  }
  if (st !== 'live') {
    // unknown / 尚无判读：alive 只是最后已知值，不报绿「运行中」。
    return { color: STATE.unknown, icon: '◐', label: '校验中（最后已知运行）', short: '校验中' };
  }
  return { color: STATE.live, icon: '🟢', label: '运行中', short: '运行中' };
}

function topicFilter() {
  var raw = document.getElementById('topic-filter') ? document.getElementById('topic-filter').value.trim() : '';
  return raw ? raw.split(',').map(function(s){ return s.trim(); }).filter(Boolean) : [];
}

function topicMatches(tn) {
  var f = topicFilter();
  return f.length === 0 || f.some(function(p){ return tn.indexOf(p) >= 0 || p.indexOf(tn) >= 0; });
}

function roleClass(role) { return 'role role-' + safeClassToken(role); } // 后端 role 进 class 白名单

function saveState() {
  lsSet('flowboard', JSON.stringify({
      url: serverUrl,
      topic: chartTopic,
      workspace: workspaceMode,
      collapsed: Array.from(document.querySelectorAll('.card.collapsed')).map(function(c){
        return c.querySelector('h2').textContent.trim();
      })
    }));
}

/* ── 壳层状态（F0-C1）：侧栏展开/窄栏/抽屉，纯逻辑在 shell.js ── */
var _sidebarState = { collapsed: false, drawerOpen: false };
_sidebarState.collapsed = lsGet('flowboard_sidebar_collapsed') === '1';

function applySidebarState() {
  var prevMode = document.documentElement.getAttribute('data-sidebar');
  var mode = sidebarModeForWidth(window.innerWidth, _sidebarState.collapsed);
  if (mode !== 'drawer') _sidebarState.drawerOpen = false;
  var drawerOpen = mode === 'drawer' && _sidebarState.drawerOpen;
  document.documentElement.setAttribute('data-sidebar', mode);
  document.body.setAttribute('data-sidebar', mode);
  document.body.classList.toggle('drawer-open', drawerOpen);
  var sidebar = document.getElementById('sidebar');
  var scrim = document.getElementById('sidebar-scrim');
  var toggle = document.getElementById('sidebar-toggle');
  var main = document.getElementById('main');
  var drawerClosed = mode === 'drawer' && !_sidebarState.drawerOpen;
  if (sidebar) {
    /* 离屏抽屉内容不可键盘到达；rail 图标栏本身可达（R1 不再整栏 inert） */
    sidebar.inert = drawerClosed;
    sidebar.setAttribute('aria-hidden', drawerClosed ? 'true' : 'false');
  }
  /* 焦点陷阱：抽屉打开时 main（含顶栏）inert，Tab 不出界 */
  if (main) main.inert = drawerOpen;
  if (scrim) scrim.hidden = !drawerOpen;
  if (toggle) {
    var expanded = mode === 'drawer' ? _sidebarState.drawerOpen : !_sidebarState.collapsed;
    toggle.setAttribute('aria-expanded', expanded ? 'true' : 'false');
    toggle.setAttribute('aria-label',
      mode === 'drawer' ? (_sidebarState.drawerOpen ? '关闭侧栏' : '打开侧栏')
        : (_sidebarState.collapsed ? '展开侧栏' : '折叠侧栏'));
  }
  /* resize 跨断点焦点迁移：焦点落在将被隐藏的侧栏内容里时迁到菜单钮，
   * 不许焦点掉进 display:none / inert 区变成 body。 */
  var ae = document.activeElement;
  if (ae && sidebar && sidebar.contains(ae) && prevMode !== mode) {
    var inRailNav = ae.closest && ae.closest('#rail-nav');
    if ((drawerClosed) || (mode === 'rail' && !inRailNav) ||
        (mode === 'expanded' && inRailNav)) {
      if (toggle) toggle.focus();
    }
  }
  return mode;
}

function toggleSidebar() {
  var wasDrawerOpen = _sidebarState.drawerOpen;
  _sidebarState = nextSidebarState(_sidebarState, 'toggle', window.innerWidth);
  /* 抽屉 toggle 不写宽屏折叠偏好（R2）：只有宽屏 expanded/rail 切换才持久化 */
  if (sidebarModeForWidth(window.innerWidth, _sidebarState.collapsed) !== 'drawer') {
    lsSet('flowboard_sidebar_collapsed', _sidebarState.collapsed ? '1' : '0');
  }
  var mode = applySidebarState();
  if (mode === 'drawer' && _sidebarState.drawerOpen && !wasDrawerOpen) {
    var close = document.getElementById('sidebar-close');
    if (close) close.focus();
  }
  if (mode === 'drawer' && !_sidebarState.drawerOpen && wasDrawerOpen) {
    var toggle = document.getElementById('sidebar-toggle');
    if (toggle) toggle.focus();
  }
  setTimeout(resize3D, 280);
}

function closeSidebarDrawer() {
  if (!_sidebarState.drawerOpen) return;
  _sidebarState = nextSidebarState(_sidebarState, 'close-drawer', window.innerWidth);
  applySidebarState();
  var toggle = document.getElementById('sidebar-toggle');
  if (toggle) toggle.focus();
}

/* 窄栏路线入口：展开侧栏并聚焦路线下拉（全文在 help 行/title） */
function expandSidebarToRoute() {
  if (sidebarModeForWidth(window.innerWidth, _sidebarState.collapsed) === 'rail') {
    _sidebarState.collapsed = false;
    lsSet('flowboard_sidebar_collapsed', '0');
    applySidebarState();
    setTimeout(resize3D, 280);
  }
  var route = document.getElementById('route-choice');
  if (route) route.focus();
}

/* D5 收敛：侧栏训练/运维只做状态速览 + 导航，功能本体在运维工作台 */
function gotoOperate() {
  closeSidebarDrawer();
  switchWorkspace('operate');
}

/* D3：FPS 浮层默认收起，顶栏钮/P 键显式开关，aria-pressed 同步 */
function toggleStats() {
  var visible = togglePerfOverlay();
  var btn = document.getElementById('stats-toggle');
  if (visible === null) {
    if (btn) btn.setAttribute('aria-pressed', 'false');
    toast('3D 性能面板尚未初始化');
    return false;
  }
  if (btn) btn.setAttribute('aria-pressed', visible ? 'true' : 'false');
  return visible;
}

function switchWorkspace(mode) {
  if (!isWorkspace(mode)) mode = 'observe';
  workspaceMode = mode;
  document.body.setAttribute('data-workspace', mode);
  var nav = document.getElementById('workspace-nav');
  if (nav) {
    nav.querySelectorAll('.ws-btn').forEach(function(btn) {
      var active = btn.getAttribute('data-ws') === mode;
      btn.classList.toggle('active', active);
      if (active) btn.setAttribute('aria-current', 'page');
      else btn.removeAttribute('aria-current');
      btn.tabIndex = active ? 0 : -1;
      /* 小窗 tabs 横滚：激活 tab 滚入可视区，不被渐隐遮罩淡掉（R2） */
      if (active && btn.scrollIntoView) btn.scrollIntoView({ block: 'nearest', inline: 'nearest' });
    });
  }
  if (mode === 'perf') drawPerfEmptyState();
  /* R3: 切入分析页下一帧按真实容器宽重绘三图，不等 1Hz 节流、不留 void */
  if (mode === 'analyze') requestAnimationFrame(function() { safeCall('charts', updateCharts); });
  if (mode === 'observe') setTimeout(resize3D, 120);
  if (mode === 'perf') setTimeout(updatePerf, 50);
  if (mode === 'operate') { renderOpsOverview(); refreshOpsOverview(); _syncOpsOverview(); _startOperatePolling(); }
  else _stopOperatePolling();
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
    el.textContent = '';
    var d3Msg = document.createElement('div');
    d3Msg.style.cssText = 'padding:20px;color:var(--danger)';
    d3Msg.textContent = 'D3.js 未加载';
    el.appendChild(d3Msg);
    // R2 M2：updateTopo 可逐帧调，D3 缺失走中心 5s 节流；
    // D3 恢复后下方成功路径 resolve。
    reportDiagEvent({ level: 'error', source: 'topology', key: 'd3-missing',
      message: 'D3.js 未加载，拓扑图不可用', throttleMs: 5000 });
    return;
  }
  resolveDiag('d3-missing', 'D3.js 已加载');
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
  [['topo-arrow', UI.accentEdge], ['topo-arrow-hl', UI.accentEdgeHl]].forEach(function(pair) {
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
    mts.forEach(function(t, idx) {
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
  document.getElementById('vehicle-card').classList.remove('u-hidden');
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
  /* unknown 已有专属 pill「校验数据中」（灰），连接过程 pill 不许覆盖，
   * 否则 pill/detail/badge 三处口径不一致（R2 五态图文不符根因） */
  if (!_freshnessResult) {
    setConnectionPill('connecting','● 连接中...');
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
          // 坏帧不再只进 console；中心 5s 节流（同签名不逐帧计数），
          // 下一帧解析成功即 resolve 转历史（R1 M2/M5）。
          reportDiagEvent({ level: 'error', source: 'sse', key: 'sse-parse',
            message: 'SSE 数据帧解析失败，已丢弃该帧',
            detail: err.message + ' · ' + (raw ? raw.length : 0) + ' 字节',
            throttleMs: 5000,
            // 固定签名：err.message 含 position 数字逐帧变，不许
            // 签名变化绕过节流逐帧计数（R3 工程残留）
            throttleSignature: 'sse-parse' });
          return;
        }
        resolveDiag('sse-parse', '数据帧解析恢复');
        // 先判读本帧再收编拓扑：空帧去留用本帧结果，不用上一帧。
        topoData = _adoptTopoData(parsed, applyLiveStatus(parsed));
        /* R15 E3 同帧顺序：先写链路 diag 原始间隔再 updateAll，
         * 本帧 HMI 汇总/关键面与 HUD diag 同判读，不滞后一帧。 */
        var rafMs = performance.now() - t0;
        _updateDiagChip(_latestSseGapMs, sseGapMs, rafMs, _sseBurstDrops);
        updateAll();
      });
    }
  };

  eventSource.onerror = function() {
    if (_freshness.getState() === 'demo') {
      // demo 态 SSE 本就无后端：只改 pill，不许 crit updateOnly
      // 把 demo info 行升级成「连接断开」crit（R7 顺手）
      setConnectionPill('retrying','● 重连中...');
    } else {
      _renderFreshness(_freshness.markDisconnected(performance.now()), { pillText: '● 重连中...' });
      reportDiagEvent({ level: 'crit', tone: 'disconnected', source: 'freshness',
        key: 'freshness', message: '连接断开，画面为最后已知状态',
        detail: 'SSE 断开，' + Math.round(_reconnectDelay / 1000) + '秒后重连',
        // toastSync：可见 Toast 详情同步为断连注记，与诊断行一致
        updateOnly: true, toastSync: true, toast: false, persistent: true });
    }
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
    if (!_freshnessResult) {
      setConnectionPill('connecting','● 连接中 · 校验数据');
    }
    _reconnectDelay = 2000;
    connectRetries = 0;
  };
}

function tryReconnect() {
  if (paused) { reconnectTimer = setTimeout(tryReconnect, _reconnectDelay); return; }
  setConnectionPill('reconnecting','● 重连中...');
  // 断连行详情与 pill 同口径（R5）：尝试中不挂过期倒计时
  reportDiagEvent({ level: 'crit', tone: 'disconnected', source: 'freshness',
    key: 'freshness', message: '连接断开，画面为最后已知状态',
    detail: 'SSE 断开，正在重连',
    updateOnly: true, toastSync: true, toast: false, persistent: true });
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
      resolveDiag('sse-reconnect', '重连成功');
      startSSE();
    })
    .catch(function(err) {
      _reconnectDelay = Math.min(_reconnectDelay * 2, _maxReconnectDelay);
      setConnectionPill('reconnecting','● 重连 ('+Math.round(_reconnectDelay/1000)+'秒后)');
      // F0-C4：重连失败进诊断条合并计数（Toast 已由断连 crit 报过，不刷屏）
      reportDiagEvent({ level: 'warn', source: 'sse', key: 'sse-reconnect',
        message: '重连失败，' + Math.round(_reconnectDelay / 1000) + '秒后重试',
        detail: err && err.message, toast: false, persistent: true });
      // 断连行倒计时与 pill 同口径（R5）：同一 _reconnectDelay
      // 同步进 freshness 行详情与可见 Toast，不挂初始 2 秒过期值
      reportDiagEvent({ level: 'crit', tone: 'disconnected',
        source: 'freshness', key: 'freshness',
        message: '连接断开，画面为最后已知状态',
        detail: 'SSE 断开，' + Math.round(_reconnectDelay / 1000) + '秒后重连',
        updateOnly: true, toastSync: true, toast: false,
        persistent: true });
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
  setConnectionPill('connecting','● 连接中...');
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
      setConnectionPill('connecting', '● 改用 ' + pageOrigin);
      toast('后端 ' + staleUrl + ' 连不上，已改用 ' + pageOrigin, { level: 'warn', source: 'connect' });
      reconnectTimer = setTimeout(doConnect, 200);
      return;
    }
    connectRetries++;
    if (connectRetries <= 3) {
      var delay = 250 * Math.pow(2, connectRetries - 1);
      setConnectionPill('retrying','● 重试 ('+connectRetries+'/3)');
      reportDiagEvent({ level: 'warn', source: 'connect', key: 'connect',
        message: '连接后端失败，正在重试（' + connectRetries + '/3）',
        detail: err && err.message, toast: false, persistent: true });
      reconnectTimer = setTimeout(doConnect, delay);
    } else {
      setConnectionPill('offline','● 离线');
      toast('后端离线，已进入演示模式',
        { level: 'error', tone: 'demo', source: 'connect', key: 'connect',
          detail: err && err.message, persistent: true });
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
    setConnectionPill('connecting','● 连接中 · 校验数据');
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

function _ldNum(v, digits) {
  var n = Number(v);
  if (!Number.isFinite(n)) return '--';
  var d = digits === undefined ? 2 : digits;
  var text = n.toFixed(d);
  /* -0.00 归一（R5 跨面）：负小值四舍五入到零不显负号，
   * 与 HUD 负小值口径一致，防误读成反向偏移。 */
  if (Number(text) === 0) text = (0).toFixed(d);
  return text;
}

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
      marker.classList.add('u-hidden');
    } else {
      marker.classList.remove('u-hidden');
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
/* R9 同页跨组件同帧：HUD 与 HMI 共用一个 4Hz 限流门、同一
 * topoData snapshot 原子渲染。旧口径两边各 250ms 限流相位
 * 不同，数据在动时同页 HUD 渲染帧 N、HMI 渲染帧 N+k——
 * r8 after-stale-1920 实测 HUD -3km/h/-1.0m/s 与 HMI
 * 2km/h/0.4m/s 同页打架（方向/油门/L3/BEV 同理）。共享门
 * 后任一入口触发都把两边一起刷到同一帧，不存在半新半旧。 */
var _lastHudHmiMs = 0;
/* R15 E3 链路 diag 原始间隔（sim/sse/raf ms）：SSE 侧写入，
 * HUD diag 渲染与 HMI 模型汇总共用 linkDelayPresentation
 * 单处判读，不双判。 */
var _linkDiagRaw = null;
var _HUD_HMI_MS = 250;           // 4Hz：与车道诊断 HUD 同频，DOM 写入可忽略
function updateHudHmi(force) {
  var now = performance.now();
  if (!force && now - _lastHudHmiMs < _HUD_HMI_MS) return;
  _lastHudHmiMs = now;
  var snap = topoData;
  var fresh = _freshnessResult;
  updateDriveHud(snap, fresh);
  updateHmi(snap, fresh);
}
function _syncFreshnessRoots(state) {
  var hud = document.getElementById('drive-hud');
  if (hud) applyFreshnessRoot(hud, state);
  var hmiBody = document.getElementById('hmi-body');
  if (hmiBody) applyFreshnessRoot(hmiBody, state);
  var hmiCard = document.getElementById('hmi-card');
  if (hmiCard) applyFreshnessRoot(hmiCard, state);
}

/* HMI 专区（#hmi-card）：折叠时零开销；逻辑在 HmiModel/HmiPanel。
 * 只由 updateHudHmi 以同一 snapshot 调用，不自带限流/数据源。 */
function updateHmi(snap, fresh) {
  var body = document.getElementById('hmi-body');
  if (!body) return;
  applyFreshnessRoot(body, freshnessPresentation(fresh).state);
  var card = document.getElementById('hmi-card');
  if (card) applyFreshnessRoot(card, freshnessPresentation(fresh).state);
  if (card && card.classList.contains('collapsed')) return;
  try {
    /* 传整个判读结果（含数据年龄），HMI 横幅/诊断与 pill 同口径。 */
    updateHmiPanel(body, buildHmiState(snap, fresh, _linkDiagRaw));
  } catch (e) {
    reportDiag('hmi', e);
  }
}
/* TTC 风险条：单色填充编码风险（ttcRiskFrac，越满越危险）。 */

function setDriveHud(on, opts) {
  driveHudOn = !!on;
  var hud = document.getElementById('drive-hud');
  if (hud) hud.classList.toggle('hidden', !driveHudOn);
  if (driveHudOn) updateHudHmi(true);
  // HUD 隐藏后 --dh-h 要归零，事故时间轴才能落回底部
  _syncHudHeightVar();
  if (!opts || !opts.silent) toast(driveHudOn ? '驾驶态势 HUD：开' : '驾驶态势 HUD：关');
}

function toggleDriveHud() { setDriveHud(!driveHudOn, null); }

/* 新鲜度降级单源（render 纯函数层 applyFreshnessToStatus）；
 * HUD 面整条一处限定（dh-fresh + 根节点 fresh-*），不逐芯片加
 * 前缀（hud 口径），app.js 不再外层二次加工避免双前缀；dh-fresh 就近标
 * 最后已知+年龄，HUD 根节点 fresh-* 类整面降饱和。此函数保留为
 * 调用点兼容，恒等返回。 */
function _dhFreshLabel(label, tone) {
  return label;
}

/* 速度主读数旁的新鲜度限定：冻结速度必须就近标最后已知+年龄，
 * 不能只靠诊断芯片/侧栏 pill 暗示。live 时隐藏，不占版面。 */
function _updateHudFreshLabel(hasData, fresh) {
  var el = document.getElementById('dh-fresh');
  if (!el) return;
  /* R5 最后已知只在真有冻结值时标；unknown 只标数据校验中。
   * fresh 缺省（新鲜度 tick 单独刷新标签时）读当前判读。 */
  var pres = freshnessPresentation(
    fresh === undefined ? _freshnessResult : fresh, hasData);
  var show = pres.state !== 'live';
  var text = show ? (pres.shortLabel || pres.label) : '';
  if (el._prevText !== text) { el._prevText = text; el.textContent = text; }
  var cls = 'dh-fresh tone-' + pres.tone +
    (el.classList.contains('u-hidden') ? ' u-hidden' : '');
  if (el._prevCls !== cls) { el._prevCls = cls; el.className = cls; }
  el.classList.toggle('u-hidden', !show);
}

function _dhChip(id, text, tone) {
  var el = document.getElementById(id);
  if (!el) return;
  /* R4 diag 是次级小字行，不是主芯片：不挂 dh-chip 权重。 */
  var cls = (id === 'dh-diag' ? 'dh-diag-text tone-' : 'dh-chip tone-')
    + (tone || 'idle')
    + (el.classList.contains('dh-chip-dim') ? ' dh-chip-dim' : '')
    + (el.classList.contains('dh-chip-secondary') ? ' dh-chip-secondary' : '')
    + (el.classList.contains('u-hidden') ? ' u-hidden' : '');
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
  /* R15 E3 原始间隔先存共享槽：HMI 模型以同一原始值经
   * linkDelayPresentation 判读纳入汇总，与这里渲染的 diag
   * 同源同级，不双判。 */
  _linkDiagRaw = { simGapMs: simGapMs, sseGapMs: sseGapMs, rafMs: rafMs };
  // 新鲜度优先：陈旧时芯片必须与 pill 一致报陈旧，不许只报 SSE 延迟
  // 甚至报 ok（D1 现场正是绿 pill + 橙延迟芯片自相矛盾）。
  var fr = _freshnessResult;
  if (fr && fr.state !== 'live') {
    /* R10 非 live diag 年龄归共享门（_updateDriveHudInner 同
     * snapshot 渲染，与 HMI 横幅同帧）；这里在 SSE rAF 里直写
     * 会绕过 250ms 门让 HUD 年龄领先 HMI 一帧。只留 title
     * 诊断信息，不写可见年龄文案。 */
    var staleEl = document.getElementById('dh-diag');
    if (staleEl) staleEl.title = '数据新鲜度：' + freshnessReasonText(fr.reason)
      + ' | simGap=' + simGapMs.toFixed(1) + 'ms · sseGap=' + sseGapMs.toFixed(1) + 'ms';
    return;
  }
  /* R15 E3 diag DOM 不在此直写：SSE 每帧直写而 HMI/HUD 走
   * 250ms 共享门，冻结瞬间 diag warn 与汇总/边框上一门帧
   * 打架（r15 截图门禁实测抓到）。这里只存原始间隔 +
   * title，diag 可见文案由共享门 _updateDriveHudInner 与
   * HMI 汇总/关键面/HUD 边框同帧同判读渲染。 */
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

function updateDriveHud(snap, fresh) {
  /* HUD 更新路径抛错不冻结整页：守卫为主（纯函数不抛错），
   * 这里兜底只降级 HUD 自身并报 diag，其余 updateAll 照常。
   * 只由 updateHudHmi 以同一 snapshot 调用，不自带限流。 */
  try {
    _updateDriveHudInner(snap, fresh);
  } catch (e) {
    reportDiag('hud', e);
    _dhChip('dh-diag', 'HUD 数据异常', 'crit');
  }
}

function _updateDriveHudInner(snap, fresh) {
  if (!driveHudOn) return;
  var hud = document.getElementById('drive-hud');
  if (!hud) return;
  applyFreshnessRoot(hud, freshnessPresentation(fresh).state);

  /* HUD 展示不逐芯片加前缀（hud 口径）：整条一处限定走 dh-fresh
   * 标签 + 根节点 fresh-* 降饱和；纯函数层 applyFreshnessToStatus
   * 的前缀/降色供 HMI 展示面与单测消费，HUD 不重复限定。 */
  var st = computeDrivingStatus(snap && snap.metrics);
  _updateHudFreshLabel(st.hasData, fresh);
  /* R10 diag 年龄与 fresh 标签同在共享门内以同一 fresh 渲染：
   * 非 live 时 diag 报新鲜度年龄（与 HMI 横幅/tag 同帧同值），
   * live 时 diag 归 _updateDiagChip 的延迟诊断，不在此覆盖。 */
  var presDiag = freshnessPresentation(fresh, st.hasData);
  if (presDiag.state !== 'live') {
    _dhChip('dh-diag', presDiag.diagLabel || presDiag.shortLabel,
      presDiag.tone);
  } else if (st.hasData) {
    /* R15 E3 live diag 在共享门内渲染：与 HMI 汇总纳入的
     * 链路 chip、关键面后缀、HUD 边框同一原始间隔同一
     * linkDelayPresentation 判读，同帧同级。 */
    var linkPres = _linkDiagRaw
      ? linkDelayPresentation(_linkDiagRaw.simGapMs,
          _linkDiagRaw.sseGapMs, _linkDiagRaw.rafMs)
      : { label: '链路 --', tone: 'idle' };
    _dhChip('dh-diag', linkPres.label, linkPres.tone);
  }
  if (!st.hasData) {
    /* 无数据：整条 HUD 回诚实占位，不许残留上一帧冻结值或初始
     * HTML 的假值（前方畅通/μ=1.00/LANE_FOLLOW）装活。 */
    _ldSet('dh-kmh', '--');
    _ldSet('dh-ms', '-- m/s');
    _ldSet('dh-target', '目标 --');
    _dhWidth('dh-speed-fill', 0);
    var tick0 = document.getElementById('dh-target-tick');
    if (tick0) tick0.classList.add('u-hidden');
    _dhChip('dh-beh', '未决策', 'idle');
    _dhChip('dh-ctl', '—', 'idle');
    _dhChip('dh-drv', '—', 'idle');
    var drv0 = document.getElementById('dh-drv');
    if (drv0) drv0.classList.add('u-hidden');
    _dhChip('dh-risk', '前车未知', 'idle');
    _dhChip('dh-mu', 'μ=--', 'idle');
    _dhChip('dh-odd', 'ODD 未知', 'idle');
    var muEl0 = document.getElementById('dh-mu');
    if (muEl0) muEl0.classList.remove('dh-mu-alert');
    var presN = freshnessPresentation(fresh);
    if (presN.state !== 'live') _dhChip('dh-diag', presN.diagLabel || presN.shortLabel, presN.tone);
    else _dhChip('dh-diag', '等待驾驶数据', 'idle');
    _ldSet('dh-p2p-slot', '');
    _ldSet('dh-scenario-stage', '场景 --');
    _ldSet('dh-src', '源: 未知');
    _ldSet('dh-gap', '--');
    _ldSet('dh-ttc', '--');
    _ldSet('dh-lane', '--');
    _ldSet('dh-steer', '--');
    _ldSet('dh-att', 'P -- · R --');
    _dhWidth('dh-thr', 0);
    _dhWidth('dh-brk', 0);
    _ldSet('dh-thr-val', '--');
    _ldSet('dh-brk-val', '--');
    _dhWidth('dh-ttc-fill', 0);
    ['dh-tl', 'dh-tor', 'dh-incident', 'dh-loc-mode', 'dh-bev-count', 'dh-p2p-stages']
      .forEach(function(id) {
        var el = document.getElementById(id);
        if (el) {
          el.classList.add('u-hidden');
          el.classList.remove('dh-tor-alert', 'dh-tor-mrm');
        }
      });
    var ttcFill0 = document.getElementById('dh-ttc-fill');
    if (ttcFill0) ttcFill0.className = 'tone-idle';
    var oddBox0 = document.getElementById('dh-odd-items');
    if (oddBox0 && oddBox0.dataset.sig !== '') {
      oddBox0.dataset.sig = '';
      oddBox0.textContent = '环境明细 --';
    }
    _applyHudTone(hud, 'tone-idle');
    _syncHudHeightVar();
    return;
  }

  /* 速度区：km/h 大字 + m/s 小字（仿真/日志都用 m/s，方便对照）。
   * 新鲜度协调（V-C7 R2）：stale/disconnected/unknown 时 3D 位姿已
   * 冻结、_dr.smoothSpeed 衰减到 0，HUD 不许恒显最后真值速度假活
   * ——改显衰减中的显示速度并标注「最后已知」；live/demo 原口径。 */
  var freshState = _freshnessResult && _freshnessResult.state;
  var speedStale = freshState === 'stale' || freshState === 'disconnected' ||
    freshState === 'unknown';
  var dispSpeed = st.speed;
  if (speedStale) {
    /* 最后已知口径（R5）：显帧真值速度并标注「最后已知」，
     * 不显死推算衰减值（旧衰减到 0 与横幅/标签打架）、不编
     * 0.5 下限；无帧真值显 —。st.speed 即最后帧 ego 真值。 */
    dispSpeed = Number.isFinite(st.speed) ? st.speed : null;
  }
  /* 负速口径（R3）：km/h 与 m/s 同带符号 + 倒车标注，条按绝对值。 */
  var speedFmt = formatHudSpeed(dispSpeed, speedStale);
  _ldSet('dh-kmh', speedFmt.kmhText);
  _ldSet('dh-ms', speedFmt.msText);
  var cruise = st.cruiseSpeed;
  var scale = Math.max(Math.abs(cruise || 0), Math.abs(dispSpeed || 0), 1) * 1.15;
  _dhWidth('dh-speed-fill', speedFillFraction(dispSpeed, cruise));
  var tick = document.getElementById('dh-target-tick');
  if (tick) {
    tick.classList.toggle('u-hidden', cruise === null);
    if (cruise !== null) tick.style.left = ((cruise / scale) * 100).toFixed(1) + '%';
  }
  /* R19 900 目标行断行点前移：分隔符前给断行机会（ZWSP）、
   * 分隔符后 NBSP 绑定指令段，窄列换行时 · 随指令落第二行，
   * 不悬空行尾；宽列单行视觉不变。 */
  _ldSet('dh-target', cruise === null ? '目标 --'
    : '目标 ' + (cruise * 3.6).toFixed(0) + ' km/h' +
      (st.commandSpeed !== null
        ? ' \u200b·\u00a0指令 ' + (st.commandSpeed * 3.6).toFixed(0) : ''));

  /* 决策 / 控制 / 驾驶模式 chip */
  _dhChip('dh-beh', st.behavior.label, st.behavior.tone);
  _dhChip('dh-ctl', st.control.label, st.control.tone);
  var tlEl = document.getElementById('dh-tl');
  if (tlEl) {
    if (st.trafficLight && st.trafficLight.visible) {
      tlEl.classList.remove('u-hidden');
      _dhChip('dh-tl', st.trafficLight.label, st.trafficLight.tone);
    } else {
      tlEl.classList.add('u-hidden');
    }
  }
  /* R5 无驾驶模式值不挂空 chip（demo 无数据尤其） */
  var drv = document.getElementById('dh-drv');
  var drvFresh = freshnessPresentation(fresh).state;
  if (st.driverMode && drvFresh !== 'demo' && drvFresh !== 'unknown') {
    if (drv) drv.classList.remove('u-hidden');
    _dhChip('dh-drv', st.driverMode,
      st.driverMode !== '驾驶模式未知' ? 'info' : 'idle');
    if (drv) drv.classList.add('dh-chip-dim', 'dh-chip-secondary');
  } else if (drv) {
    drv.classList.add('u-hidden');
  }

  /* L3 TOR 状态与接管指示 */
  var torEl = document.getElementById('dh-tor');
  if (torEl) {
    if (st.tor && st.tor.state && st.tor.state !== 'OFF') {
      torEl.classList.remove('u-hidden');
      _dhChip('dh-tor', st.tor.label, st.tor.tone);
      if (st.tor.state === 'TOR_REQUESTED') torEl.classList.add('dh-tor-alert');
      else if (st.tor.state === 'MRM') torEl.classList.add('dh-tor-mrm');
    } else {
      torEl.classList.add('u-hidden');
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
      incEl.classList.remove('u-hidden');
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
      incEl.classList.add('u-hidden');
    }
  }

  /* 踏板 + 方向盘 + M5 姿态与附着系数微仪表 */
  _dhWidth('dh-thr', st.throttle === null ? 0 : st.throttle);
  _dhWidth('dh-brk', st.brake === null ? 0 : st.brake);
  _ldSet('dh-thr-val', st.throttle === null ? '--'
    : Math.round(st.throttle * 100) + '%');
  _ldSet('dh-brk-val', st.brake === null ? '--'
    : Math.round(st.brake * 100) + '%');
  /* 方向零点吸附与 HMI 同口径：|deg|<0.05 显 +0.0°，不一面
   * -0.0° 一面 +0.0° 同页打架（R9 跨组件一致）。 */
  _ldSet('dh-steer', st.steerDeg === null ? '--'
    : (Math.abs(st.steerDeg) < 0.05 ? '+0.0°'
      : (st.steerDeg > 0 ? '+' : '') + st.steerDeg.toFixed(1) + '°'));
  _ldSet('dh-att', st.attitudeText || 'P -- · R --');
  /* μ 色调纯函数单源（render muTone）：未知 idle 不报绿、无 1.00 fallback */
  _dhChip('dh-mu', _dhFreshLabel(st.muText || 'μ=--', st.muTone), st.muTone || 'idle');
  var muEl = document.getElementById('dh-mu');
  if (muEl) muEl.classList.toggle('dh-mu-alert', !!st.isSlippery);

  /* M5 规划场景/阶段徽章 + 定位模态 + P2P 4阶段进度 + BEV 感知目标数 */
  _ldSet('dh-scenario-stage', st.scenarioStageText === '--' ? '场景 --' : st.scenarioStageText);
  var locEl = document.getElementById('dh-loc-mode');
  if (locEl) {
    if (st.p2p && st.p2p.locLabel) {
      locEl.classList.remove('u-hidden');
      _dhChip('dh-loc-mode', st.p2p.locLabel, st.p2p.locTone);
    } else {
      locEl.classList.add('u-hidden');
    }
  }
  var p2pEl = document.getElementById('dh-p2p-stages');
  if (p2pEl) {
    if (st.p2p && st.p2p.isP2P) {
      p2pEl.classList.remove('u-hidden');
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
    } else {
      p2pEl.classList.add('u-hidden');
    }
  }
  var bevEl = document.getElementById('dh-bev-count');
  if (bevEl) {
    if (st.bevText) {
      bevEl.classList.remove('u-hidden');
      if (bevEl._prevText !== st.bevText) { bevEl._prevText = st.bevText; bevEl.textContent = st.bevText; }
    } else {
      bevEl.classList.add('u-hidden');
    }
  }

  /* 前车 / TTC */
  _dhChip('dh-risk', st.risk.label, st.risk.tone);
  _ldSet('dh-src', '源: ' + st.perceptionSource);
  var lead = st.leadComputable ? st.lead : null; /* 非权威面不显 gap/TTC */
  _ldSet('dh-gap', lead && typeof lead.gap === 'number'
    ? (lead.gap >= 20 ? Math.round(lead.gap) + ' m' : lead.gap.toFixed(1) + ' m') : '--');
  /* TTC 单处格式化：无前车 --、不接近、>30s 封顶；风险条单色
   * 填充编码风险（越满越危险），颜色随风险等级一色，不彩虹满格。 */
  _ldSet('dh-ttc', lead ? formatTtc(lead.ttc) : '--');
  _ldSet('dh-lane', st.lane ? ('L' + (st.lane.index + 1) + '/' + st.lane.count) : '--');
  _dhWidth('dh-ttc-fill', ttcRiskFrac(lead));
  var ttcFill = document.getElementById('dh-ttc-fill');
  if (ttcFill) {
    var ttcCls = 'tone-' + (st.risk.tone || 'idle');
    if (ttcFill.className !== ttcCls) ttcFill.className = ttcCls;
  }

  /* ODD 环境提示 */
  _dhChip('dh-odd', st.odd.label, st.odd.tone);
  var oddEl = document.getElementById('dh-odd-items');
  if (oddEl) {
    var sig = st.odd.items.map(function(it) { return it.tone + ':' + it.label; }).join('|');
    if (oddEl.dataset.sig !== sig) {
      oddEl.dataset.sig = sig;
      oddEl.textContent = st.odd.items.length ? '' : '环境明细 --';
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
  /* R15 E3 HUD 边框与 diag/汇总同最高级：live 时链路 diag
   * warn/bad 入边框判级（超时 bad 边框不再绿）。 */
  if (freshnessPresentation(fresh).state === 'live' && _linkDiagRaw) {
    var linkTone = linkDelayPresentation(_linkDiagRaw.simGapMs,
      _linkDiagRaw.sseGapMs, _linkDiagRaw.rafMs).tone;
    if (linkTone === 'warn' || linkTone === 'bad') tones.push(linkTone);
  }
  if (st.tor && st.tor.state && st.tor.state !== 'OFF') {
    tones.push(st.tor.tone);
  }
  /* 非 live 时整条边框不报 ok 绿：demo 紫、其余中性（状态色由
   * HUD 根节点 fresh-* 边框规则给），告警 warn/bad 照常压过。 */
  var freshState = freshnessPresentation(fresh).state;
  var frame = tones.indexOf('bad') >= 0 ? 'tone-bad'
    : (tones.indexOf('warn') >= 0 ? 'tone-warn'
    : (freshState === 'demo' ? 'tone-demo' : (freshState === 'live' ? 'tone-ok' : 'tone-idle')));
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
    timeline.classList.add('u-hidden');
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
    resolveDiag('incident-trace', '诊断接口恢复');
    _incidentFetchWarn = false;
    renderIncidentTimeline(data, !!force);
    if (force && !_incidentModel.hasContent) {
      toast('诊断追溯：未发现事故或 L3 事件');
    }
  } catch (e) {
    _incidentFetchWarn = true;
    reportDiagEvent({ level: 'warn', source: 'incident', key: 'incident-trace',
      message: '诊断追溯请求失败（服务未就绪）',
      detail: e && e.message, toast: false, persistent: true });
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
    timeline.classList.add('u-hidden');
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
      !timeline.classList.contains('u-hidden')) {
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
  timeline.classList.remove('u-hidden');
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
  _lastFrameSample = null;
  _frameRendered = [];
  _silentRunCount = 0; _lastChangeMs = 0;
  var fc = document.getElementById('frames');
  if (fc) { fc.textContent = ''; delete fc.dataset.emptySig; delete fc.dataset.statusSig; }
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
  /* 驾驶态势 HUD + HMI 专区：共享 4Hz 门、同一 snapshot 原子
   * 同帧渲染（R9），不许两边各渲染一帧同页打架。 */
  updateHudHmi(false);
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
    // 详情开着时随数据刷新（NPC 位置/数据时刻、节点话题频率）：
    // 原地更新不抢焦点；500ms 节流防逐帧 churn。
    if (now - _lastDetailRefreshMs >= 500) {
      _lastDetailRefreshMs = now;
      _refreshDetailIfOpen();
    }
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

  // 图表：节流 1Hz 采样；R8 C4⑤ 非 analyze 工作区只采样不绘制
  if (now - _lastChartUpdateMs >= _CHART_THROTTLE_MS) {
    _lastChartUpdateMs = now;
    safeCall('charts', function() { updateCharts(null, { draw: inAnalyze }); });
  }

  if (doDomUpdate) {
    safeCall('counters', function() {
      document.getElementById('node-n').textContent = (topoData.nodes||[]).length;
      document.getElementById('frame-n').textContent = frameCount;
      if (workspaceMode === 'operate') _syncOpsOverview();
    });
  }
}

function switchSysView(view) {
  document.querySelectorAll('.toggle-btn').forEach(function(b) {
    b.classList.toggle('active', b.dataset.view === view);
  });
  document.getElementById('sys-view-system').classList.toggle('u-hidden', view !== 'system');
  document.getElementById('sys-view-threads').classList.toggle('u-hidden', view !== 'threads');
}

// ── 性能分析窗口：系统/进程/线程 时序占用图 + 列表选择（F4-C1）──
// 口径：同名不同 pid 是后端真报多条（基线 flowmond 两行 pid 不同、
// 一行 0MB/0 线程疑似残留），前端只合并同 pid/tid 重复上报并标注
// 疑似残留，不隐藏后端数据。非 live 时不追加时序采样（冻结最后
// 已知值 + 徽标明示），不画假装实时的平线。纯逻辑在 opsPerf.js。
var PERF_HIST_MAX = 150;     // 时序点数（~25s @6Hz）
var perfMode = 'proc';        // 'proc' | 'thread'
var perfSelPid = -1;
var perfSelTid = -1;
var perfHistSysCpu = [], perfHistSysMem = [];
var perfHistCpu = [], perfHistMem = [];
var _perfListSig = '', _perfListRows = {};
var _perfDupNote = '';

function _perfPush(arr, v) {
  // v=null 表示断点（状态切换/归属未知）：图表断线，不画假连线/0 点
  arr.push({ v: v, t: Date.now() });
  if (arr.length > PERF_HIST_MAX) arr.shift();
}

/* R2 M1（diag）：pid/tid/cpu 数值硬化——后端字符串载荷只显 '—'/0，
 * cpu_pct 为字符串也不再 toFixed 抛错；行渲染走 ops 键控复用。 */
function _perfInt(v) {
  // 拒 bool/null/空串/对象：Number(true)=1、Number(null)=0、
  // Number('')=0、Number([])=0 不许编造成真实 pid/tid（R3）
  if (v == null || typeof v === 'boolean' || typeof v === 'object') return null;
  if (typeof v === 'string' && v.trim() === '') return null;
  var n = Number(v);
  return (Number.isFinite(n) && Math.floor(n) === n) ? n : null;
}
function _perfNum(v) {
  if (v == null || typeof v === 'boolean' || typeof v === 'object') return 0;
  if (typeof v === 'string' && v.trim() === '') return 0;
  var n = Number(v);
  return Number.isFinite(n) ? n : 0;
}
function _perfBreakAll() {
  [perfHistSysCpu, perfHistSysMem, perfHistCpu, perfHistMem].forEach(function(a) {
    if (a.length && a[a.length - 1].v !== null) _perfPush(a, null);
  });
}
var _perfPrevState = '';
var _perfHadSysmon = null; // sysmon 整体有无（有→无插断点，恢复新段）
function _perfNoteSysmon(has) {
  // sysmon 整体消失：系统+选中四条时序各插一次断点（_perfBreakAll
  // 末点已 null 不重复插）；恢复后采样落在新段，平均不跨段。
  if (_perfHadSysmon === true && !has) _perfBreakAll();
  _perfHadSysmon = !!has;
}
var _perfSelIdentity = { proc: null, thread: null }; // 选中身份（pid+name+owner），pid 复用换名/owner 切换插断点
function _perfIdentityOf(kind, it, ownerProc) {
  if (!it) return null;
  return JSON.stringify([kind, kind === 'proc' ? it.pid : it.tid, it.name || '',
    ownerProc ? ownerProc.pid : null]);
}
function _perfCheckIdentity(kind, it, ownerProc) {
  var id = _perfIdentityOf(kind, it, ownerProc);
  var prev = _perfSelIdentity[kind];
  if (prev && id && prev !== id) {
    // 同 pid/tid 身份变化（复用换名/owner 切换）：断点，不把两个对象连成一条线
    if (perfHistCpu.length && perfHistCpu[perfHistCpu.length - 1].v !== null) _perfPush(perfHistCpu, null);
    if (perfHistMem.length && perfHistMem[perfHistMem.length - 1].v !== null) _perfPush(perfHistMem, null);
  }
  if (id) _perfSelIdentity[kind] = id;
  return id;
}
function _perfSelectedGone(kind) {
  // 选中消失：插断点（不清空历史冒充新对象连续曲线）
  if (perfHistCpu.length && perfHistCpu[perfHistCpu.length - 1].v !== null) _perfPush(perfHistCpu, null);
  if (perfHistMem.length && perfHistMem[perfHistMem.length - 1].v !== null) _perfPush(perfHistMem, null);
  _perfSelIdentity[kind] = null;
}
function _perfChartColor(base) {
  var st = _perfState();
  if (st === 'stale') return UI.staleText;
  if (st === 'disconnected') return UI.dangerSoft;
  if (st === 'unknown') return UI.unknownText;
  if (st === 'demo') return UI.violet;
  return base;
}
function _perfState() { return (_freshnessResult && _freshnessResult.state) || 'unknown'; }
function _perfKey(kind, it) { return kind === 'proc' ? it.pid : it.tid; }
function _cpuColor(v) { return v > 50 ? UI.danger : (v > 20 ? UI.warn : UI.success); }
function _fmtMB(kb) { return fmtMemMB((kb || 0) / 1024); }

function _perfRowTags(kind, it, nameCounts) {
  var tags = [];
  if (it._suspect) tags.push(['疑似残留', '后端上报 RSS=0 且线程数=0，疑似残留条目；未隐藏，请以后端为准', 'tag']);
  // 同名区分靠行内 PID/TID + 摘要条说明，不再每行挂「同名×N」噪声标签
  if (it._thisChain) tags.push(['本链路', '后端标注为本页面服务进程', 'tag']);
  if (it._dupCount > 1) tags.push(['重复上报×' + it._dupCount,
    '后端同 ' + (kind === 'proc' ? 'PID' : 'TID') + ' 重复上报，已合并为一行', 'tag']);
  return tags;
}
function _renderPerfList(kind, items) {
  var el = document.getElementById('perf-list');
  if (!el) return;
  var nameCounts = sameNameCounts(items);
  items.forEach(function(it) { it._sameCount = nameCounts[it.name || '?'] || 1; });
  var sig = perfListSignature(kind, items);
  if (sig !== _perfListSig) {
    // 集合/标注变化才增删行；已存在行节点复用（保焦点），
    // 不再整表 textContent='' 销毁。suspect 等标注随更新刷新。
    // R5：签名建行成功后才推进；构建异常不推进、不抛错断
    // updatePerf，下轮同签名重试（与 C1 _rebuildSection 同口径）。
    try {
    var seen = {};
    items.forEach(function(it) {
      var key = _perfKey(kind, it);
      seen[key] = true;
      if (_perfListRows[key]) return;
      var row = document.createElement('button');
      row.type = 'button';
      row.className = 'perf-row';
      row.setAttribute('data-key', String(key));
      row.setAttribute('aria-pressed', 'false');
      var pct = document.createElement('span'); pct.className = 'pct';
      var nm = document.createElement('span'); nm.className = 'nm';
      var id = document.createElement('span'); id.className = 'pid';
      id.textContent = (kind === 'proc' ? 'PID ' : 'TID ') + key;
      var tags = document.createElement('span'); tags.className = 'tags';
      var meta = document.createElement('span'); meta.className = 'meta';
      row.appendChild(pct); row.appendChild(nm); row.appendChild(id);
      row.appendChild(tags); row.appendChild(meta);
      row.addEventListener('click', function() {
        if (kind === 'proc') selectPerfProc(key); else selectPerfThread(key);
      });
      _perfListRows[key] = row;
    });
    Object.keys(_perfListRows).forEach(function(k) {
      if (!seen[k]) { _perfListRows[k].remove(); delete _perfListRows[k]; }
    });
    // 清理模式切换遗留的孤儿行（_perfListRows 被重置但 DOM 还在）
    el.querySelectorAll('.perf-row').forEach(function(r) {
      if (_perfListRows[r.getAttribute('data-key')] !== r) r.remove();
    });
    var emptyOld = el.querySelector('.ops-empty');
    if (emptyOld) emptyOld.remove();
    if (!items.length) {
      var empty = document.createElement('span');
      empty.className = 'ops-empty';
      empty.textContent = kind === 'proc'
        ? '暂无进程数据：后端 sysmon 未上报进程列表（仿真未运行或数据陈旧）。'
        : '暂无线程数据：后端 sysmon 未上报线程列表（仿真未运行或数据陈旧）。';
      el.appendChild(empty);
    }
    _perfListSig = sig; // 建行成功后才推进签名
    } catch (err) {
      var noteEl = document.getElementById('perf-note');
      if (noteEl) noteEl.textContent = '进程/线程列表渲染异常：' +
        (err && err.message ? err.message : err) + '（签名未推进，下轮重试）';
      return;
    }
  }
  // 按当前顺序重排已有节点（appendChild 移动节点不销毁焦点；
  // 焦点行被移动时浏览器保留 activeElement）。不主动滚动劫持：
  // 仅选中变化且行完全不可见时才 nearest 滚动一次（见下）。
  var curOrder = Array.from(el.querySelectorAll('.perf-row'))
    .map(function(r) { return r.getAttribute('data-key'); }).join(',');
  var wantOrder = items.map(function(it) { return String(_perfKey(kind, it)); }).join(',');
  if (curOrder !== wantOrder) {
    items.forEach(function(it) {
      var row = _perfListRows[_perfKey(kind, it)];
      if (row) el.appendChild(row);
    });
  }
  items.forEach(function(it) {
    var key = _perfKey(kind, it);
    var row = _perfListRows[key]; if (!row) return;
    row.title = String(it.name || '') + ' · ' + (kind === 'proc' ? 'PID ' : 'TID ') + key;
    var nm = row.querySelector('.nm');
    if (nm && nm.textContent !== (it.name || '?')) nm.textContent = it.name || '?';
    var idEl = row.querySelector('.pid');
    if (idEl) idEl.textContent = (kind === 'proc' ? 'PID ' : 'TID ') + key;
    var tagsEl = row.querySelector('.tags');
    if (tagsEl) {
      var tags = _perfRowTags(kind, it, nameCounts);
      var tagSig = tags.map(function(t) { return t[0]; }).join('|');
      if (tagsEl.getAttribute('data-sig') !== tagSig) {
        tagsEl.setAttribute('data-sig', tagSig);
        tagsEl.textContent = '';
        tags.forEach(function(t) {
          var sp = document.createElement('span'); sp.className = t[2];
          sp.textContent = t[0]; sp.title = t[1];
          tagsEl.appendChild(sp);
        });
      }
    }
    var pct = row.querySelector('.pct');
    if (pct) { pct.textContent = _perfNum(it.cpu_pct).toFixed(1) + '%'; pct.style.color = _cpuColor(_perfNum(it.cpu_pct)); }
    var meta = row.querySelector('.meta');
    if (meta) {
      meta.textContent = kind === 'proc'
        ? (_fmtMB(it.rss_kb) + ' · ' + (_perfInt(it.thread_count) || 0) + ' 线程')
        : (it.state === 'R' ? '运行' : (it.state === 'S' ? '睡眠' : '阻塞/其他 ' + (it.state || '?')));
    }
    var active = kind === 'proc' ? (key === perfSelPid) : (key === perfSelTid);
    var wasActive = row.classList.contains('active');
    row.classList.toggle('active', active);
    row.setAttribute('aria-pressed', active ? 'true' : 'false');
    if (active && !wasActive && document.activeElement !== row) {
      var r = row.getBoundingClientRect(), box = el.getBoundingClientRect();
      if (r.bottom < box.top || r.top > box.bottom) row.scrollIntoView({ block: 'nearest' });
    }
  });
}

function _syncPerfTabs() {
  var pt = document.getElementById('perf-tab-proc');
  var tt = document.getElementById('perf-tab-thread');
  if (pt) { pt.classList.toggle('active', perfMode === 'proc'); pt.setAttribute('aria-pressed', perfMode === 'proc' ? 'true' : 'false'); }
  if (tt) { tt.classList.toggle('active', perfMode === 'thread'); tt.setAttribute('aria-pressed', perfMode === 'thread' ? 'true' : 'false'); }
  var lt = document.getElementById('perf-list-title');
  if (lt) lt.textContent = perfMode === 'proc' ? '进程列表（同名以 PID 区分）' : '线程列表（同名以 TID 区分）';
}

function setPerfMode(mode) {
  if (mode !== 'proc' && mode !== 'thread') return;
  perfMode = mode;
  perfSelPid = -1; perfSelTid = -1;
  _perfSelIdentity = { proc: null, thread: null };
  perfHistCpu = []; perfHistMem = [];
  _perfListSig = ''; _perfListRows = {};
  _syncPerfTabs();
  updatePerf();
  updateGameHud();
}

function selectPerfProc(pid) {
  perfMode = 'proc';
  perfSelPid = pid; perfSelTid = -1;
  _perfSelIdentity.proc = null;
  perfHistCpu = []; perfHistMem = [];
  _syncPerfTabs();
  updatePerf();
}

function selectPerfThread(tid) {
  perfMode = 'thread';
  perfSelTid = tid; perfSelPid = -1;
  _perfSelIdentity.thread = null;
  perfHistCpu = []; perfHistMem = [];
  _syncPerfTabs();
  updatePerf();
}

/* 性能页未选对象/无 sysmon 时的诚实空态（标题+轴线+引导，不留黑块） */
function drawPerfEmptyState() {
  if (perfSelPid < 0 && perfSelTid < 0) {
    var kind = perfMode === 'thread' ? '线程' : '进程';
    drawPerfChart('perf-pcpu', [], UI.accent, '选中' + kind + ' CPU', '%', 100,
      '未选择' + kind + ' · 点击左侧列表查看 CPU 曲线');
    drawPerfChart('perf-prss', [], UI.success, '选中' + kind + '内存', 'MB', null,
      '未选择' + kind + ' · 点击左侧列表查看内存曲线');
  }
  var sm = (topoData.metrics || {}).sysmon;
  if (!sm) {
    drawPerfChart('perf-cpu', [], UI.accent, '系统 CPU', '%', 100, '暂无系统指标 · 连接后自动填充');
    drawPerfChart('perf-mem', [], UI.warn, '系统内存', '%', 100, '暂无系统指标 · 连接后自动填充');
  }
}
/* R3 运维次级信息区同步：全部读 topoData/侧栏同源状态，缺数据诚实 — */
function _syncOpsOverview() {
  if (!document.getElementById('ops-ov-nodes')) return;
  var nodes = topoData.nodes || [], m = topoData.metrics || {};
  var bus = m.bus || {}, lat = m.latency || {}, sm = m.sysmon || null;
  var alive = nodes.filter(function(n) { return n.alive !== false; }).length;
  setText('ops-ov-nodes', nodes.length ? alive + ' / ' + nodes.length : '—');
  setText('ops-ov-pub', bus.published != null ? _fmtCount(bus.published) : '—');
  setText('ops-ov-del', bus.delivered != null ? _fmtCount(bus.delivered) : '—');
  setText('ops-ov-drop', bus.dropped != null ? _fmtCount(bus.dropped) : '—');
  setText('ops-ov-lat', lat.avg_us != null ? Math.round(lat.avg_us).toLocaleString() : '—');
  setText('ops-ov-sys', sm ? (sm.cpu_total_pct || 0).toFixed(0) + '% / ' + (sm.mem_used_pct || 0).toFixed(0) + '%' : '—');
  var fresh = document.body.getAttribute('data-freshness') || '';
  setText('ops-ov-note', fresh === 'live' ? '实时数据' :
    fresh === 'stale' ? '数据陈旧 · 下列为最后已知值' :
    fresh === 'demo' ? '演示数据' : '等待数据…');
  var conn = document.getElementById('conn-dot');
  var ovConn = document.getElementById('ops-ov-conn');
  if (conn && ovConn) { ovConn.textContent = conn.textContent.replace(/^●\s*/, ''); ovConn.style.color = getComputedStyle(conn).color; }
  var mirror = function(fromId, toId) {
    var from = document.getElementById(fromId), to = document.getElementById(toId);
    if (from && to) { to.textContent = from.textContent; to.style.color = from.style.color || ''; to.title = from.title || ''; }
  };
  mirror('train-status', 'ops-ov-train');
  mirror('train-model', 'ops-ov-model');
  mirror('ops-bag-state', 'ops-ov-bag');
  mirror('ops-learning-state', 'ops-ov-learning');
}
function _syncPerfSummary(sm, procs, threads) {
  /* sysmon 字段异常（字符串/缺失）显 — 不画 0、不抛错断 updatePerf */
  var fp = function(v, d, unit) { var n = numOrNull(v); return n === null ? '—' : n.toFixed(d) + unit; };
  setText('perf-sum-cpu', fp(sm.cpu_total_pct, 1, '%'));
  setText('perf-sum-mem', fp(sm.mem_used_pct, 1, '%'));
  setText('perf-sum-load', fp(sm.load1, 2, ''));
  setText('perf-sum-procs', procs.length + ' / ' + threads.length);
  var top = procs.slice().sort(function(a, b) { return _perfNum(b.cpu_pct) - _perfNum(a.cpu_pct); })[0];
  var topEl = document.getElementById('perf-sum-top');
  if (topEl) {
    topEl.textContent = top ? ((top.name || '?') + ' · ' + _perfNum(top.cpu_pct).toFixed(1) + '%') : '暂无进程数据';
    topEl.title = topEl.textContent;
  }
}
function _perfDetailCell(label, value) {
  var d = document.createElement('div'); d.className = 'ops-stat';
  var v = document.createElement('div'); v.className = 'ops-stat-val'; v.textContent = value; v.title = value;
  var l = document.createElement('div'); l.className = 'ops-stat-lbl'; l.textContent = label;
  d.appendChild(v); d.appendChild(l);
  return d;
}
function _histStats(arr, unit) {
  var vals = lastSegmentValues(arr); // 平均/最高不跨断点段
  if (!vals.length) return '—';
  if (vals.length < 3) return '当前 ' + vals[vals.length - 1].toFixed(1) + unit + ' · ' + vals.length + ' 点（积累中）';
  var avg = vals.reduce(function(a, b) { return a + b; }, 0) / vals.length;
  var max = Math.max.apply(null, vals);
  return '本段平均 ' + avg.toFixed(1) + unit + ' · 本段最高 ' + max.toFixed(1) + unit + ' · ' + vals.length + ' 点';
}

function _renderPerfDetail(cells) {
  var el = document.getElementById('perf-detail');
  if (!el) return;
  el.textContent = '';
  if (!cells || !cells.length) {
    var s = document.createElement('span'); s.className = 'ops-empty';
    s.textContent = '暂无选中对象：等待 sysmon 数据，或点击左侧列表选择。';
    el.appendChild(s);
    return;
  }
  cells.forEach(function(c) { el.appendChild(_perfDetailCell(c[0], c[1])); });
}

function _renderPerfTop(kind, items) {
  var el = document.getElementById('perf-top');
  if (!el) return;
  el.textContent = '';
  var top = items.slice().sort(function(a, b) { return (b.cpu_pct || 0) - (a.cpu_pct || 0); }).slice(0, 5);
  if (!top.length) {
    var s = document.createElement('div'); s.className = 'ops-empty perf-top-empty';
    s.textContent = '暂无 Top5：sysmon 未上报' + (kind === 'thread' ? '线程' : '进程') +
      '（仿真未运行或链路断开）；数据恢复后自动显示，不以 0 冒充。';
    el.appendChild(s); return;
  }
  var max = Math.max.apply(null, top.map(function(it) { return it.cpu_pct || 0; }).concat([1]));
  top.forEach(function(it) {
    var row = document.createElement('div'); row.className = 'perf-top-row';
    var nm = document.createElement('span'); nm.className = 'nm';
    nm.textContent = (it.name || '?') + ' ' + (kind === 'proc' ? it.pid : it.tid);
    nm.title = nm.textContent;
    var bar = document.createElement('div'); bar.className = 'perf-top-bar';
    var fill = document.createElement('div'); fill.className = 'perf-top-fill';
    fill.style.width = Math.max(2, (it.cpu_pct || 0) / max * 100) + '%';
    bar.appendChild(fill);
    var v = document.createElement('span'); v.className = 'v';
    v.textContent = (it.cpu_pct || 0).toFixed(1) + '%';
    row.appendChild(nm); row.appendChild(bar); row.appendChild(v);
    el.appendChild(row);
  });
}

function _renderPerfSysStrip(sm) {
  var el = document.getElementById('perf-sys-strip');
  if (!el) return;
  el.textContent = '';
  if (!sm) {
    var s = document.createElement('span'); s.className = 'ops-empty';
    s.textContent = '无 sysmon 数据：后端未上报系统资源（仿真未运行或链路断开），以下图表为空态。';
    el.appendChild(s); return;
  }
  var fp = function(v, d) { var n = numOrNull(v); return n === null ? '—' : n.toFixed(d); };
  var fm = function(v) { var n = numOrNull(v); return n === null ? '—' : _fmtMB(n); };
  var chips = [
    ['CPU', fp(sm.cpu_total_pct, 1) + '%（用户程序 ' + fp(sm.cpu_user_pct, 1) +
      ' / 系统内核 ' + fp(sm.cpu_sys_pct, 1) + ' / 等磁盘 ' + fp(sm.cpu_iowait_pct, 1) + '）'],
    ['内存', fm(sm.mem_used_kb) + ' / ' + fm(sm.mem_total_kb) + '（可用 ' + fm(sm.mem_available_kb) + '）'],
    ['负载', fp(sm.load1, 2) + ' / ' + fp(sm.load5, 2) + ' / ' + fp(sm.load15, 2)],
    ['核心', numOrNull(sm.cpu_count) === null ? '—' : String(sm.cpu_count)],
    ['线程', numOrNull(sm.thread_count) === null ? '—' : String(sm.thread_count)],
    ['磁盘读写', '读 ' + (numOrNull(sm.disk_read_bps) === null ? '—' : (sm.disk_read_bps / 1024).toFixed(0)) +
      ' / 写 ' + (numOrNull(sm.disk_write_bps) === null ? '—' : (sm.disk_write_bps / 1024).toFixed(0)) + ' KB/s'],
    ['监控服务内存', fm(sm.proc_rss_kb) + ((sm.pid || sm.proc_pid || sm.flowmond_pid) ? ' · PID ' + (sm.pid || sm.proc_pid || sm.flowmond_pid) : '')],
  ];
  var issues = sysmonIssues(sm);
  if (issues.length) chips.push(['字段异常', issues.join('、') + '（已显 —，不画 0）']);
  chips.forEach(function(c) {
    var chip = document.createElement('span'); chip.className = 'perf-chip';
    var b = document.createElement('b'); b.textContent = c[0] + ' ';
    chip.appendChild(b);
    chip.appendChild(document.createTextNode(c[1]));
    chip.title = c[0] + ' ' + c[1]; // pill 单行省略时悬浮看全文
    el.appendChild(chip);
  });
}

function _perfSampleBackground() {
  var sm = (topoData.metrics || {}).sysmon;
  _perfNoteSysmon(!!(sm && typeof sm === 'object' && !Array.isArray(sm)));
  // 不在 perf 页时状态切换（stale→live 等）同样插断点，
  // 后台采样不把冻结段与新段连成假线
  var st = _perfState();
  if (_perfPrevState && _perfPrevState !== st) _perfBreakAll();
  _perfPrevState = st;
  if (!sm || typeof sm !== 'object' || !perfShouldSample(st)) return;
  _perfPush(perfHistSysCpu, numOrNull(sm.cpu_total_pct));
  _perfPush(perfHistSysMem, numOrNull(sm.mem_used_pct));
  if (perfMode === 'thread') {
    var threads = dedupePerfItems('thread', Array.isArray(sm.threads) ? sm.threads : []).items;
    if (perfSelTid < 0) perfSelTid = pickDefaultPerf('thread', threads) || -1;
    var t = threads.find(function(x) { return x.tid === perfSelTid; });
    if (t) {
      var owner = findThreadOwner(t.tid, t.name,
        dedupePerfItems('proc', Array.isArray(sm.procs) ? sm.procs : []).items);
      _perfCheckIdentity('thread', t, owner && owner.proc);
      _perfPush(perfHistCpu, numOrNull(t.cpu_pct));
      _perfPush(perfHistMem, owner && owner.proc ? numOrNull(owner.proc.rss_kb) === null ? null : owner.proc.rss_kb / 1024 : null);
    } else if (perfSelTid >= 0) _perfSelectedGone('thread');
  } else {
    var procs = dedupePerfItems('proc', Array.isArray(sm.procs) ? sm.procs : []).items;
    if (perfSelPid < 0) perfSelPid = pickDefaultPerf('proc', procs) || -1;
    var p = procs.find(function(x) { return x.pid === perfSelPid; });
    if (p) {
      _perfCheckIdentity('proc', p, null);
      _perfPush(perfHistCpu, numOrNull(p.cpu_pct));
      _perfPush(perfHistMem, numOrNull(p.rss_kb) === null ? null : p.rss_kb / 1024);
    } else if (perfSelPid >= 0) _perfSelectedGone('proc');
  }
}

function _drawMemChart(title, emptyText) {
  var vals = perfHistMem.filter(function(d) { return d.v !== null; }).map(function(d) { return d.v; });
  var scale = memChartScale(vals.length ? Math.max.apply(null, vals) : 0);
  var data = perfHistMem.map(function(d) {
    return { v: d.v === null ? null : d.v / scale.divisor, t: d.t };
  });
  drawPerfChart('perf-prss', data, _perfChartColor(UI.success), title, scale.unit, null, emptyText);
}
function updatePerf() {
  var smRaw = (topoData.metrics || {}).sysmon;
  var sm = (smRaw && typeof smRaw === 'object' && !Array.isArray(smRaw)) ? smRaw : null;
  _syncPerfTabs();
  _renderPerfSysStrip(sm || null);
  var note = document.getElementById('perf-note');
  var state = _perfState();
  var sample = perfShouldSample(state);
  _perfNoteSysmon(!!sm);
  if (!sm) {
    _renderPerfList(perfMode, []);
    _renderPerfTop(perfMode, []);
    _renderPerfDetail(null);
    var sel0 = document.getElementById('perf-sel-name');
    if (sel0) sel0.textContent = '无 sysmon 数据';
    if (note) note.textContent = '后端未上报 sysmon（整体消失/未运行）：时序已插断点，图表为空态而非实时值；恢复后从新段采样，本段平均不跨消失段。';
    drawPerfChart('perf-cpu', [], UI.accent, '系统 CPU', '%', 100, '无 sysmon 数据');
    drawPerfChart('perf-mem', [], UI.warn, '系统内存', '%', 100, '无 sysmon 数据');
    drawPerfChart('perf-pcpu', [], UI.accent, '选中对象 CPU', '%', 100, '无 sysmon 数据');
    drawPerfChart('perf-prss', [], UI.success, '选中对象内存', 'MB', null, '无 sysmon 数据');
    return;
  }
  if (_perfPrevState && _perfPrevState !== state) _perfBreakAll();
  _perfPrevState = state;
  var procD = dedupePerfItems('proc', Array.isArray(sm.procs) ? sm.procs : []);
  var threadD = dedupePerfItems('thread', Array.isArray(sm.threads) ? sm.threads : []);
  var chainPid = sm.pid || sm.proc_pid || sm.flowmond_pid || null;
  procD.items.forEach(function(it) { it._thisChain = !!chainPid && it.pid === chainPid; });
  var procs = sortPerfByCpu(procD.items), threads = sortPerfByCpu(threadD.items);
  _syncPerfSummary(sm, procs, threads);
  var droppedN = perfMode === 'thread' ? threadD.dropped : procD.dropped;
  var dupTotal = procs.concat(threads).reduce(function(a, it) { return a + (it._dupCount - 1); }, 0);
  _perfDupNote = dupTotal > 0 ? '后端重复上报 ' + dupTotal + ' 条已按 PID/TID 合并；' : '';
  if (note) {
    var counts = sameNameCounts(perfMode === 'thread' ? threads : procs);
    var sameNote = Object.keys(counts).filter(function(n) { return counts[n] > 1; })
      .map(function(n) { return n + '×' + counts[n]; }).join('、');
    var idKind = perfMode === 'thread' ? 'TID' : 'PID';
    var smIssues = sysmonIssues(sm);
    note.textContent = (smIssues.length ? 'sysmon 字段异常：' + smIssues.join('、') + '（已显 —，不画 0）；' : '') + _perfDupNote +
      (droppedN ? (perfMode === 'thread' ? '线程' : '进程') + '无效条目 ' + droppedN + ' 条已丢弃；' : '') +
      (sameNote ? '同名多条：' + sameNote + '（后端多' + (perfMode === 'thread' ? '线程' : '进程') + '，以 ' + idKind + ' 区分' +
        (perfMode === 'proc' ? (chainPid ? '，本链路 PID ' + chainPid : '，后端未标注哪条是本页面服务进程') : '') + '）；' : '') +
      (sample ? '' : '选中行/tab 高亮已降为状态色（非实时蓝）。') +
      (sample
      ? (state === 'demo' ? '演示数据，时序为模拟波动。' : '实时采样中。')
      : '数据非实时：时序已冻结，数值为最后已知值。');
  }
  // 系统时序：live/demo 追加；非实时只在无历史时种一个最后已知点
  if (sample || !perfHistSysCpu.length) {
    _perfPush(perfHistSysCpu, numOrNull(sm.cpu_total_pct));
    _perfPush(perfHistSysMem, numOrNull(sm.mem_used_pct));
  }
  drawPerfChart('perf-cpu', perfHistSysCpu, _perfChartColor(UI.accent),
    '系统 CPU · 负载 ' + (numOrNull(sm.load1) === null ? '—' : sm.load1.toFixed(2)), '%', 100);
  var memTxt = '系统内存';
  if (numOrNull(sm.mem_total_kb)) memTxt += ' · ' + _fmtMB(numOrNull(sm.mem_used_kb) || 0) + '/' + _fmtMB(sm.mem_total_kb);
  drawPerfChart('perf-mem', perfHistSysMem, _perfChartColor(UI.warn), memTxt, '%', 100);

  if (perfMode === 'thread') updatePerfThreads(threads, procs, sample);
  else updatePerfProcs(procs, sample);
  _renderPerfTop(perfMode, perfMode === 'thread' ? threads : procs);
}

function updatePerfProcs(procs, sample) {
  if (perfSelPid < 0 || !procs.some(function(x) { return x.pid === perfSelPid; })) {
    var picked = pickDefaultPerf('proc', procs);
    if (picked !== null && picked !== perfSelPid) {
      if (perfSelPid >= 0) _perfSelectedGone('proc'); // 选中消失断点，不清史连假线
      perfSelPid = picked;
    }
  }
  _renderPerfList('proc', procs);
  var sel = document.getElementById('perf-sel-name');
  if (perfSelPid < 0) { if (sel) sel.textContent = '点击左侧进程查看其 CPU / 内存'; drawPerfEmptyState(); return; }
  var p = procs.find(function(x){ return x.pid === perfSelPid; });
  if (!p) {
    if (sel) sel.textContent = '暂无进程数据';
    _renderPerfDetail(null);
    drawPerfChart('perf-pcpu', [], UI.accent, '进程 CPU', '%', 100, '暂无进程数据');
    drawPerfChart('perf-prss', [], UI.success, '进程内存', 'MB', null, '暂无进程数据');
    return;
  }
  _perfCheckIdentity('proc', p, null);
  if (sample || !perfHistCpu.length) {
    _perfPush(perfHistCpu, numOrNull(p.cpu_pct));
    _perfPush(perfHistMem, numOrNull(p.rss_kb) === null ? null : p.rss_kb / 1024);
  }
  if (sel) sel.textContent = (p.name || '?') + ' · PID ' + p.pid + (p._suspect ? '（疑似残留）' : '');
  setText('perf-pcpu-caption', (p.name || '?') + ' CPU'); setText('perf-prss-caption', (p.name || '?') + ' 内存');
  drawPerfChart('perf-pcpu', perfHistCpu, _perfChartColor(UI.accent), (p.name || '?') + ' CPU', '%', 100);
  _drawMemChart((p.name || '?') + ' 内存');
  _renderPerfDetail([
    ['进程', (p.name || '?') + ' · PID ' + p.pid],
    ['CPU', _perfNum(p.cpu_pct).toFixed(1) + '%'],
    ['内存占用', _fmtMB(p.rss_kb)],
    ['线程数', String(p.thread_count || 0)],
    ['CPU 时序', _histStats(perfHistCpu, '%')],
    ['内存时序', _histStats(perfHistMem, 'MB')],
    ['重复上报', p._dupCount > 1 ? '×' + p._dupCount + ' 已合并为一行' : '无'],
    ['数据状态', _perfState() === 'live' ? '实时' : '最后已知值（' + ({stale:'数据陈旧',disconnected:'连接断开',unknown:'校验中',demo:'演示数据'}[_perfState()] || _perfState()) + '）'],
  ]);
}

function updatePerfThreads(threads, procs, sample) {
  if (perfSelTid < 0 || !threads.some(function(x) { return x.tid === perfSelTid; })) {
    var picked = pickDefaultPerf('thread', threads);
    if (picked !== null && picked !== perfSelTid) {
      if (perfSelTid >= 0) _perfSelectedGone('thread');
      perfSelTid = picked;
    }
  }
  _renderPerfList('thread', threads);
  var sel = document.getElementById('perf-sel-name');
  if (perfSelTid < 0) { if (sel) sel.textContent = '点击左侧线程查看其 CPU'; drawPerfEmptyState(); return; }
  var t = threads.find(function(x){ return x.tid === perfSelTid; });
  if (!t) {
    if (sel) sel.textContent = '暂无线程数据';
    _renderPerfDetail(null);
    drawPerfChart('perf-pcpu', [], UI.violet, '线程 CPU', '%', 100, '暂无线程数据');
    drawPerfChart('perf-prss', [], UI.success, '所属进程内存', 'MB', null, '暂无线程数据');
    return;
  }
  var owner = findThreadOwner(t.tid, t.name, procs);
  var ownerProc = owner && owner.proc ? owner.proc : null;
  var rssKb = ownerProc ? numOrNull(ownerProc.rss_kb) : null;
  _perfCheckIdentity('thread', t, ownerProc);
  if (sample || !perfHistCpu.length) {
    _perfPush(perfHistCpu, numOrNull(t.cpu_pct));
    _perfPush(perfHistMem, rssKb === null ? null : rssKb / 1024);
  }
  if (sel) sel.textContent = (t.name || '?') + ' · TID ' + t.tid;
  setText('perf-pcpu-caption', (t.name || '?') + ' CPU'); setText('perf-prss-caption', (t.name || '?') + ' 进程内存');
  drawPerfChart('perf-pcpu', perfHistCpu, _perfChartColor(UI.violet), (t.name || '?') + ' CPU', '%', 100);
  _drawMemChart(ownerProc ? (ownerProc.name + ' 进程内存（参考）') : '所属进程内存（未知）',
    ownerProc ? null : (owner && owner.via === 'ambiguous'
      ? '同名进程 ' + owner.count + ' 条无法判定归属，断点不画' : '未找到所属进程，不画 0 点'));
  _renderPerfDetail([
    ['线程', (t.name || '?') + ' · TID ' + t.tid],
    ['CPU', _perfNum(t.cpu_pct).toFixed(1) + '%'],
    ['状态', t.state === 'R' ? '运行 (R)' : (t.state === 'S' ? '睡眠 (S)' : '阻塞/其他 (' + (t.state || '?') + ')')],
    ['所属进程', ownerProc ? ((ownerProc.name || '?') + ' · PID ' + ownerProc.pid + (owner.via === 'name' ? '（同名唯一匹配）' : '')) : (owner && owner.via === 'ambiguous' ? '未知（同名 ' + owner.count + ' 条无法判定）' : '未知')],
    ['所属进程内存（参考）', rssKb === null ? '—' : _fmtMB(rssKb)],
    ['CPU 时序', _histStats(perfHistCpu, '%')],
    ['重复上报', t._dupCount > 1 ? '×' + t._dupCount + ' 已合并为一行' : '无'],
    ['数据状态', _perfState() === 'live' ? '实时' : '最后已知值（' + ({stale:'数据陈旧',disconnected:'连接断开',unknown:'校验中',demo:'演示数据'}[_perfState()] || _perfState()) + '）'],
  ]);
}

// 简单 Canvas 折线图（面积 + 折线 + avg，可选固定 y 轴上限）
// y 轴标签自上而下 max→min（旧版标签顺序写反：0 在顶、100 在底）。
function drawPerfChart(canvasId, data, color, title, unit, fixedMax, emptyText) {
  var c = document.getElementById(canvasId);
  if (!c) return;
  var box = c.parentElement;
  var W = box.clientWidth, H = box.clientHeight;
  if (W < 10 || H < 10) return;
  c.width = W * 2; c.height = H * 2; c.style.width = ''; c.style.height = '';
  var ctx = c.getContext('2d'); ctx.setTransform(2, 0, 0, 2, 0, 0);
  var pad = { t: 34, r: 64, b: 30, l: 46 }, w = W - pad.l - pad.r, h = H - pad.t - pad.b;
  ctx.fillStyle = UI.bgDeep; ctx.fillRect(0, 0, W, H);
  ctx.fillStyle = UI.textSoft; ctx.font = 'bold 11px system-ui'; ctx.textAlign = 'left';
  ctx.fillText(title, pad.l, pad.t - 10);
  var pts = (data || []).filter(function(d) { return d && d.v !== null && d.v !== undefined; });
  if (!pts.length) {
    /* 空态也要有轴线/刻度（shell R2/R5）：不是一整块黑，标题+网格+
     * 诚实空态文案；fixedMax=null 只底轴标一次 0，相邻同值只标一次。 */
    ctx.strokeStyle = UI.surface; ctx.lineWidth = 0.5;
    var seenPerfTickLabels = {};
    for (var gi = 0; gi <= 4; gi++) {
      var gy2 = pad.t + (h * gi) / 4;
      ctx.beginPath(); ctx.moveTo(pad.l, gy2); ctx.lineTo(W - pad.r, gy2); ctx.stroke();
      if (!fixedMax && gi !== 4) continue;
      var perfTickLabel = fixedMax ? String(Math.round(fixedMax * (4 - gi) / 4)) : '0';
      if (seenPerfTickLabels[perfTickLabel]) continue;
      seenPerfTickLabels[perfTickLabel] = true;
      ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
      ctx.fillText(perfTickLabel, pad.l - 6, gy2 + 3);
    }
    ctx.strokeStyle = UI.border; ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(pad.l, pad.t); ctx.lineTo(pad.l, pad.t + h);
    ctx.lineTo(W - pad.r, pad.t + h); ctx.stroke();
    ctx.fillStyle = UI.textMuted; ctx.font = '12px system-ui'; ctx.textAlign = 'center';
    ctx.fillText(emptyText || '等待数据…', pad.l + w / 2, pad.t + h / 2);
    return;
  }
  var vals = pts.map(function(d) { return d.v; });
  var rawMax = Math.max.apply(null, vals.concat([1]));
  var maxV = axisMaxWithHeadroom(rawMax, fixedMax);
  var minV = 0;
  var range = (maxV - minV) || 1;
  var latest = vals[vals.length - 1];
  var segVals = lastSegmentValues(data); // 本段平均只算最后一段，不跨断点（口径已标在标签上）
  var avg = segVals.length
    ? segVals.reduce(function(a, b) { return a + b; }, 0) / segVals.length : latest;
  var n = data.length;
  var ys = h / range;
  // x 轴按采样时间定位（非等距下标）：断点/间隔如实反映
  var tMin = pts[0].t || 0, tMax = pts[pts.length - 1].t || 0;
  function xOf(d, ii) {
    if (tMax > tMin && d.t) return pad.l + (d.t - tMin) / (tMax - tMin) * w;
    return pad.l + (n > 1 ? ii / (n - 1) * w : w / 2);
  }
  ctx.strokeStyle = UI.borderFaint; ctx.lineWidth = 0.5;
  var seenPerfDataTickLabels = {};
  for (var i = 0; i <= 4; i++) {
    var gy = pad.t + (h * i) / 4;
    ctx.beginPath(); ctx.moveTo(pad.l, gy); ctx.lineTo(W - pad.r, gy); ctx.stroke();
    /* shell R5 刻度去重：小量程相邻刻度同值只标一次（网格线保留） */
    var perfDataTickLabel = (maxV - (range * i) / 4).toFixed(1);
    if (seenPerfDataTickLabels[perfDataTickLabel]) continue;
    seenPerfDataTickLabels[perfDataTickLabel] = true;
    ctx.fillStyle = UI.textFaint; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText(perfDataTickLabel + (i === 0 ? (unit || '') : ''), pad.l - 6, gy + 3);
  }
  // x 轴时间窗标注：首末采样时刻 + 窗口时长
  var t0 = pts[0].t, t1 = pts[pts.length - 1].t;
  ctx.fillStyle = UI.textMuted; ctx.font = '9px system-ui';
  if (t0 && t1 && t1 > t0) {
    var fmtT = function(t) { var d = new Date(t); var p2 = function(x) { return String(x).padStart(2, '0'); };
      return p2(d.getHours()) + ':' + p2(d.getMinutes()) + ':' + p2(d.getSeconds()); };
    ctx.textAlign = 'left'; ctx.fillText(fmtT(t0), pad.l, H - 8);
    ctx.textAlign = 'center';
    ctx.fillText('时间窗 ' + Math.max(1, Math.round((t1 - t0) / 1000)) + ' 秒 · ' + vals.length + ' 点', pad.l + w / 2, H - 8);
    ctx.textAlign = 'right'; ctx.fillText(fmtT(t1), W - pad.r, H - 8);
  } else {
    ctx.textAlign = 'center'; ctx.fillText('单个采样点，无时间窗', pad.l + w / 2, H - 8);
  }
  if (vals.length === 1) {
    // stale 单点：大字读数，不假装曲线
    ctx.fillStyle = color; ctx.font = 'bold 30px system-ui'; ctx.textAlign = 'center';
    ctx.fillText(latest.toFixed(1) + (unit || ''), W / 2, H / 2);
    ctx.fillStyle = UI.textMuted; ctx.font = '11px system-ui';
    ctx.fillText('单个最后已知采样点（时序积累中/已冻结）', W / 2, H / 2 + 22);
    return;
  }
  var avgY = pad.t + (maxV - avg) * ys;
  if (segVals.length >= 3) {
    ctx.strokeStyle = color + '44'; ctx.lineWidth = 1; ctx.setLineDash([4, 6]);
    ctx.beginPath(); ctx.moveTo(pad.l, avgY); ctx.lineTo(W - pad.r, avgY); ctx.stroke();
    ctx.setLineDash([]);
  }
  // 分段绘制：null 断点处断线，不连假线
  ctx.strokeStyle = color; ctx.lineWidth = 1.5;
  var pen = false;
  ctx.beginPath();
  data.forEach(function(d, ii) {
    if (!d || d.v === null || d.v === undefined) { pen = false; return; }
    var x = xOf(d, ii), y = pad.t + (maxV - d.v) * ys;
    if (!pen) { ctx.moveTo(x, y); pen = true; } else ctx.lineTo(x, y);
  });
  ctx.stroke();
  var lastIdx = n - 1;
  while (lastIdx > 0 && (data[lastIdx].v === null || data[lastIdx].v === undefined)) lastIdx -= 1;
  var lx = xOf(data[lastIdx], lastIdx), ly = pad.t + (maxV - latest) * ys;
  ctx.fillStyle = color; ctx.beginPath(); ctx.arc(lx, ly, 2.5, 0, 6.2832); ctx.fill();
  // 平均/当前标签防重叠：当前在上、平均在下，太近时错开
  var curY = Math.max(pad.t + 2, ly - 6);
  var avgLabelY = avgY - 3;
  if (Math.abs(avgLabelY - curY) < 13) avgLabelY = curY + 14;
  avgLabelY = Math.min(pad.t + h, Math.max(pad.t + 8, avgLabelY));
  // 标签底衬：平均/当前文字压线时仍可读（四图同口径）
  function labelBackdrop(text, x, y, align, font) {
    ctx.font = font;
    var tw = ctx.measureText(text).width;
    var bx = align === 'right' ? x - tw - 4 : x - 4;
    ctx.fillStyle = tokenRgba(UI.bgDeep, 0.82);
    ctx.fillRect(bx, y - 10, tw + 8, 14);
    ctx.strokeStyle = tokenRgba(UI.textSoft, 0.35); ctx.lineWidth = 0.5;
    ctx.strokeRect(bx, y - 10, tw + 8, 14);
  }
  if (segVals.length >= 3) {
    var avgText = '本段平均 ' + avg.toFixed(1) + (unit || '');
    labelBackdrop(avgText, pad.l + 4, avgLabelY, 'left', '9px system-ui');
    ctx.fillStyle = tokenRgba(color, 0.93); ctx.font = '9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText(avgText, pad.l + 4, avgLabelY);
  }
  var curText = '当前 ' + latest.toFixed(1) + (unit || '');
  labelBackdrop(curText, W - pad.r + 58, curY, 'right', 'bold 10px system-ui');
  ctx.fillStyle = UI.white; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'right';
  ctx.fillText(curText, W - pad.r + 58, curY);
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
  document.getElementById('m-drop').style.color = (b.dropped||0) > 0 ? UI.danger : UI.success;
  document.getElementById('m-lat').textContent = fmtLatUs(l.avg_us).replace('ms','');
  document.getElementById('m-lat').title = fmtLatUs(l.avg_us) + '（平均）';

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
    setStyle('v-throttle', 'color', (v.throttle||0) > 0.5 ? UI.warn : UI.success);
    setText('v-brake', ((v.brake||0)*100).toFixed(0)+'%');
    setText('v-error', (v.error||0).toFixed(1));
    var driverMode = (topoData.metrics||{}).driver_mode || 'NA:READY';
    var modeColors = {NA:UI.textDim, ACC:UI.accent, CP:UI.warn, NP:UI.success, NOA:UI.violet};
    var modeTop = driverMode.split(':')[0];
    setText('v-mode', driverMode);
    setStyle('v-mode', 'color', modeColors[modeTop] || UI.violet);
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
      setStyle('v-route', 'color', UI.routeOrange);
    } else {
      setText('v-route', curLane >= 0 ? ('L' + curLane) : '--');
      setStyle('v-route', 'color', curLane >= 0 ? UI.success : UI.textFaint);
    }
  } else {
    showEl('vehicle-card', false);
  }

  // System resources
  var sm = (topoData.metrics||{}).sysmon;
  if (sm) {
    document.getElementById('sysmon-card').classList.remove('u-hidden');
    var cpu = sm.cpu_total_pct || 0, memp = sm.mem_used_pct || 0;
    var rssMb = Math.round((sm.proc_rss_kb||0)/1024);
    var usedMb = Math.round((sm.mem_used_kb||0)/1024);
    var totMb = Math.round((sm.mem_total_kb||0)/1024);
    document.getElementById('s-cpu').textContent = cpu.toFixed(1);
    document.getElementById('s-cpu').style.color = cpu > 80 ? UI.danger : (cpu > 50 ? UI.warn : UI.accent);
    document.getElementById('s-mem').textContent = memp.toFixed(1);
    document.getElementById('s-mem').style.color = memp > 85 ? UI.danger : UI.warn;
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
    // R2 M1/M9：线程行全 DOM 构建，tid/cpu 整数化/Number 化，
    // 节点匹配按词段（matchThreadNode）不子串误配。
    threadsEl.textContent = '';
    if (!thrArr.length) {
      var thrEmpty = document.createElement('span');
      thrEmpty.style.color = UI.textFaint;
      thrEmpty.textContent = '暂无线程数据';
      threadsEl.appendChild(thrEmpty);
    }
    thrArr.forEach(function(th) {
      var cpu = _perfNum(th.cpu_pct);
      var cpuColor = cpu > 50 ? UI.danger : (cpu > 20 ? UI.warn : UI.success);
      var matchedNode = nodeNames.find(function(nm){
        return matchThreadNode(th.name, nm);
      });
      var row = document.createElement('div');
      row.className = 'thread-row';
      row.style.cursor = matchedNode ? 'pointer' : 'default';
      var stateSpan = document.createElement('span');
      stateSpan.className = 'th-state';
      stateSpan.title = th.state == null ? '' : String(th.state);
      if (th.state === 'R' || th.state === 'S') {
        stateSpan.textContent = th.state === 'R' ? '🟢' : '💤';
      } else {
        // shell 图标单源：暂停走 SVG symbol，不用 emoji（DOM 建 use）
        var pauseSvg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
        pauseSvg.setAttribute('class', 'ic');
        pauseSvg.setAttribute('aria-hidden', 'true');
        var pauseUse = document.createElementNS('http://www.w3.org/2000/svg', 'use');
        pauseUse.setAttribute('href', '#i-pause');
        pauseSvg.appendChild(pauseUse);
        stateSpan.appendChild(pauseSvg);
      }
      var nameSpan = document.createElement('span');
      nameSpan.className = 'th-name';
      var nameInner = document.createElement('span');
      if (matchedNode) nameInner.style.color = UI.accent;
      nameInner.textContent = matchedNode || (th.name == null ? '—' : String(th.name));
      nameSpan.appendChild(nameInner);
      var tidSpan = document.createElement('span');
      tidSpan.className = 'th-tid';
      var tidNum = _perfInt(th.tid);
      tidSpan.textContent = 'TID ' + (tidNum === null ? '—' : tidNum);
      var cpuSpan = document.createElement('span');
      cpuSpan.className = 'th-cpu';
      cpuSpan.style.color = cpuColor;
      cpuSpan.textContent = cpu.toFixed(1) + '%';
      var bar = document.createElement('div');
      bar.className = 'th-bar';
      var fill = document.createElement('div');
      fill.className = 'th-bar-fill';
      fill.style.width = Math.min(100, cpu * 2) + '%';
      fill.style.background = cpuColor;
      bar.appendChild(fill);
      row.appendChild(stateSpan);
      row.appendChild(nameSpan);
      row.appendChild(tidSpan);
      row.appendChild(cpuSpan);
      row.appendChild(bar);
      if (matchedNode) {
        row.addEventListener('click', function() { showNodeDetail(matchedNode); });
      }
      threadsEl.appendChild(row);
    });
  } else {
    document.getElementById('sysmon-card').classList.add('u-hidden');
  }

  _renderNodeStatus();

  // 性能时序：live/demo 时后台只采样不渲染（进页即有真实历史）；
  // 非实时不采样，冻结最后已知值。渲染仅 perf 工作区。
  if (workspaceMode === 'perf') updatePerf();
  else _perfSampleBackground();
  if (workspaceMode === 'operate') renderOpsOverview();
}

var _lastFrameSample = null;
function _analyzeBadge(id, text, tone) {
  var el = document.getElementById(id);
  if (!el) return;
  _setText(el, text || '');
  var cls = 'analyze-badge' + (tone ? ' tone-' + tone : '');
  if (el.className !== cls) el.className = cls;
}
function _setStyle(el, prop, val) { if (el && el.style[prop] !== val) el.style[prop] = val; }
function _setTitle(el, val) { if (el && el.title !== val) el.title = val; }
function _freshnessTone() {
  var st = _freshnessResult && _freshnessResult.state;
  if (st === 'live') return { state: st, label: '实时', tone: 'ok' };
  if (st === 'stale') return { state: st, label: '数据陈旧', tone: 'warn' };
  if (st === 'disconnected') return { state: st, label: '已断连', tone: 'bad' };
  if (st === 'demo') return { state: st, label: '演示模式', tone: 'demo' };
  return { state: st || 'unknown', label: '校验中', tone: 'warn' };
}
function _setText(el, text) {
  // R7 QoS 空白机制修：值未变不写 DOM。旧实现每秒重建话题单元格 span +
  // 全单元格 textContent 赋值，整表失效重栅格；高负载无头软件渲染下
  // 截图/合成帧赶在栅格完成前取帧，整表空白（DOM 与 hit-test 均正常）。
  if (el && el.textContent !== text) el.textContent = text;
}
function _summaryChips(id, chips) {
  var el = document.getElementById(id);
  if (!el) return;
  var sig = JSON.stringify(chips.map(function(c) { return [c.value, c.label, c.tone || '', c.title || '', c.onClick ? 1 : 0]; }));
  if (el.dataset.sig === sig) return;
  el.dataset.sig = sig;
  el.textContent = '';
  chips.forEach(function(c) {
    var chip = document.createElement(c.onClick ? 'button' : 'span');
    if (c.title) chip.title = c.title;
    if (c.onClick) { chip.type = 'button'; chip.addEventListener('click', c.onClick); }
    chip.className = 'analyze-chip' + (c.tone ? ' ' + c.tone : '') + (c.onClick ? ' chip-btn' : '');
    var b = document.createElement('b'); b.textContent = c.value;
    chip.appendChild(b);
    chip.appendChild(document.createTextNode(c.label));
    el.appendChild(chip);
  });
}
function _emptyBox(container, kind, hasFilterOpt) {
  if (!container) return;
  // R9 C2① hasFilter 只对 qos/matrix（受话题过滤影响）；帧空态不误归因
  // 于过滤、不吞 stale/断连。调用方可显式传 hasFilterOpt 覆盖。
  var hasFilter = hasFilterOpt != null ? !!hasFilterOpt
    : (kind === 'qos' || kind === 'matrix')
      ? !!(document.getElementById('topic-filter') || {}).value : false;
  var es = emptyState(kind, _freshnessTone().state, hasFilter);
  // R8 C1③ 空态签名守卫：同文案不每秒重建（QoS/矩阵/帧同）
  var sig = JSON.stringify([kind, es.title, es.hint]);
  if (container.dataset.emptySig === sig && container.querySelector('.analyze-empty')) return;
  container.dataset.emptySig = sig;
  container.classList.add('is-empty');
  container.textContent = '';
  var box = document.createElement('div'); box.className = 'analyze-empty';
  var t = document.createElement('div'); t.className = 't'; t.textContent = es.title;
  var h = document.createElement('div'); h.className = 'h'; h.textContent = es.hint;
  box.appendChild(t); box.appendChild(h); container.appendChild(box);
}

// R8 C2② 帧增量渲染：新行 prepend、只更新衰减跨界的前几行 class、超 60 行
// 尾删；旧实现 5Hz 全量重建 60 行 DOM。_frameRendered 与 frames 尾部同序（新→旧）。
var _frameRendered = []; // [{f, el, cumEl}]
function _buildFrameLine(f, older) {
  var model = frameLineModel(f, older);
  var line = document.createElement('div');
  function seg(text, color, cls) {
    var sp = document.createElement('span');
    if (cls) sp.className = cls;
    if (color) sp.style.color = color;
    sp.textContent = text;
    line.appendChild(sp);
    return sp;
  }
  model.segs.forEach(function(sg) { seg(sg.text, sg.color, sg.cls); });
  // R9 C2② cum 去重：重启行模型已显累计、静默行不复读累计，此处不再加
  // cumEl；累计段只由 age0 普通行专属添加（见 updateFrames）。
  var cumEl = null;
  if (!f.silent) {
    seg('延 ' + fmtLatUs(f.lat), latTone(f.lat, 0).color);
    if (model.modeChanged) seg('模式→' + String(f.mode), UI.violet, 'f-mode');
    var note = frameIntervalNote(f.intervalSec, f.intervalUnknown);
    if (note) seg(note, UI.warn, 'f-interval-warn'); // Δ 异常大：暂停追赶明示
    // R10 Δ 小字对比度：text-faint 在深底近不可读，提到 text-dim
    else if (f.intervalSec) seg('Δ' + f.intervalSec.toFixed(1) + 's', UI.textDim, 'f-interval');
  }
  return { f: f, el: line, cumEl: cumEl };
}
function _syncFrameSparseNote(container) {
  // R9 C2① 稀疏帧占位说明 + 高度收缩（is-sparse），不留六成空黑
  var rows = container.querySelectorAll('.frame-line').length;
  var text = frameSparseNote(rows);
  container.classList.toggle('is-sparse', !!text);
  var note = container.querySelector('.frame-sparse-note');
  if (!text) { if (note) note.parentNode.removeChild(note); return; }
  if (!note) {
    note = document.createElement('div');
    note.className = 'frame-sparse-note';
    container.appendChild(note);
  }
  _setText(note, text);
}
function _frameLineClass(f, ageIndex) {
  var tone = frameTone(f.dDrop || 0, f.dPub || 0, ageIndex,
    { denominatorUnknown: (f.resetCounters || []).indexOf('pub') >= 0 });
  return 'frame-line' + (f.silent ? ' silent' : '') +
    (f.fullReset ? ' frame-reset' : f.partialReset ? ' frame-partial' : '') +
    (tone.level !== 'none' ? ' drop-' + tone.level + (tone.decayed ? ' drop-decayed' : '') : '');
}
var _silentRunCount = 0, _lastChangeMs = 0;
var _lastObservedMs = 0; // 最后一次 live 观测时刻（R11 冻结帧不刷新，见下）
var _frameWasFrozen = false; // 上次观测是否 stale/断连冻结（恢复帧 Δ 判读）
var _restartSameCounts = Object.create(null); // 同值重启累计次数（非连续标注）

function updateFrames() {
  var m = topoData.metrics || {}, b = m.bus || {};
  var cur = {
    ts: new Date().toTimeString().slice(0, 8),
    atMs: performance.now(),
    // R10 计数器可能是字符串：入口统一转数值，增量/比较不走字符串序
    pub: Number(b.published) || 0, del: Number(b.delivered) || 0, drop: Number(b.dropped) || 0,
    mode: m.driver_mode || 'NA', lat: Number((m.latency || {}).avg_us) || 0,
  };
  var decision = frameSampleDecision(_lastFrameSample, cur, cur.atMs, 5000);
  var olderFrame = _lastFrameSample;
  var prevObservedMs = _lastObservedMs;
  // R11 C2：stale/断连冻结帧不刷新观测时刻——冻结的重复数据不是新
  // 观测，刷了会让恢复追赶帧 Δ 缩成 ~1s 冒充一帧增量。live/demo 等
  // 非冻结观测照常刷新（静默心跳后首帧仍不误标长间隔，R10 口径保留）。
  var freshState = _freshnessTone().state;
  var wasFrozen = _frameWasFrozen;
  _lastObservedMs = frameObservedMsAfter(prevObservedMs, cur.atMs, freshState);
  _frameWasFrozen = isFrozenFreshness(freshState);
  if (decision.record) {
    var d = frameDelta(_lastFrameSample, cur);
    cur.dPub = d.dPub; cur.dDel = d.dDel; cur.dDrop = d.dDrop;
    cur.silent = decision.silent; cur.reset = d.reset;
    cur.resetCounters = d.resetCounters;
    cur.partialReset = d.partialReset; cur.fullReset = d.fullReset;
    // R10 Δ 距上个观测样本（非上个记录帧）：静默心跳后首帧不误标长间隔。
    // R11 冻结恢复：prevObserved 停在冻结前，Δ 含冻结时长标长间隔；
    // 冻结态打开页面无基线则 Δ 未知（中断期间累计），不冒充一帧。
    var iv = frameIntervalState(prevObservedMs, cur.atMs, wasFrozen);
    cur.intervalSec = iv.sec;
    cur.intervalUnknown = iv.unknown && !cur.silent;
    if (cur.silent) {
      // R9 C2③ 静默合并计数：连续心跳折成一帧（静默 ×N · Xs），不逐条成行
      _silentRunCount++;
      cur.silentCount = _silentRunCount;
      cur.silentSec = _lastChangeMs ? (cur.atMs - _lastChangeMs) / 1000 : cur.intervalSec;
      if (frames.length && frames[frames.length - 1].silent) {
        frames[frames.length - 1] = cur; // 合并进上一静默帧，不新增行
      } else {
        frames.push(cur); frameCount++;
      }
    } else {
      _silentRunCount = 0; _lastChangeMs = cur.atMs;
      if (cur.fullReset) {
        var rkey = restartValueKey(cur);
        _restartSameCounts[rkey] = (_restartSameCounts[rkey] || 0) + 1;
        cur.restartSameCount = _restartSameCounts[rkey];
        if (Object.keys(_restartSameCounts).length > 64) _restartSameCounts = Object.create(null);
      }
      var lastFrame = frames[frames.length - 1];
      if (isSameRestartFrame(lastFrame, cur)) {
        // R10 连续同值重启合并计数 ×N，不逐行复读同一组累计值
        lastFrame.repeatCount = Math.max(1, lastFrame.repeatCount || 1) + 1;
        lastFrame.ts = cur.ts; lastFrame.atMs = cur.atMs;
        lastFrame.intervalSec = cur.intervalSec; lastFrame.mode = cur.mode;
        lastFrame.lat = cur.lat; lastFrame.restartSameCount = cur.restartSameCount;
        cur = lastFrame; // 渲染路径原地更新顶行（见下方 merged 分支）
        cur._mergedRestart = true;
      } else {
        frames.push(cur); frameCount++;
      }
    }
    if (frames.length > 200) frames.shift();
    _lastFrameSample = cur;
  }
  var ft = _freshnessTone();
  _analyzeBadge('frames-badge', ft.label, ft.tone);
  var last = frames[frames.length - 1];
  _summaryChips('frames-summary', last ? [
    { value: fmtCount(last.pub), label: '累计发布' },
    { value: fmtCount(last.del), label: '累计投递', tone: 'ok' },
    { value: fmtCount(last.drop), label: '累计丢弃', tone: last.drop ? 'bad' : 'ok' },
    { value: fmtLatUs(last.lat), label: '总线平均延迟', tone: latTone(last.lat, 0).level === 'bad' ? 'bad' : latTone(last.lat, 0).level === 'warn' ? 'warn' : 'ok' },
    { value: String(last.mode), label: '驱动模式' },
  ] : []);
  var container = document.getElementById('frames');
  if (!container) return;
  var hasData = frames.some(function(f) { return f.pub || f.del || f.drop; });
  if (!hasData) {
    _frameRendered = [];
    _emptyBox(container, 'frames', false); // R9 帧空态不归因过滤；is-empty 收缩高度
    return;
  }
  container.classList.remove('is-empty');
  delete container.dataset.emptySig;
  // C2⑤ 静默/stale 状态说明行：不留空黑/旧行冒充实时
  var statusText = '';
  if (ft.state === 'stale') statusText = '数据陈旧 · 以下为最后已知帧，计数器未推进';
  else if (ft.state === 'disconnected') statusText = '已断连 · 以下为最后已知帧';
  else if (last && last.silent) statusText = '静默 · 总线计数器未变化（心跳记录）';
  var statusEl = container.querySelector('.frame-status');
  if (statusText) {
    if (!statusEl) {
      statusEl = document.createElement('div');
      statusEl.className = 'frame-status';
      container.insertBefore(statusEl, container.firstChild);
    }
    _setText(statusEl, statusText);
  } else if (statusEl) {
    statusEl.parentNode.removeChild(statusEl);
  }
  // 容器被空态/外部替换过则全量重建一次，之后走增量
  if (_frameRendered.length && _frameRendered[0].el.parentNode !== container) _frameRendered = [];
  if (!_frameRendered.length) {
    container.querySelectorAll('.frame-line, .analyze-empty, .frame-sparse-note').forEach(function(el) { el.parentNode.removeChild(el); });
    var shown = collapseRepeatedFrames(frames.slice(-60).reverse());
    shown.forEach(function(f, ageIndex) {
      var idx = frames.indexOf(f);
      if (idx < 0 && f.atMs) idx = frames.findIndex(function(x) { return x.atMs === f.atMs; });
      var item = _buildFrameLine(f, idx > 0 ? frames[idx - 1] : null);
      item.el.className = _frameLineClass(f, ageIndex);
      // 首行累计段（age0 普通行专属；重启/静默/部分回退不重复累计段）
      if (ageIndex === 0 && !f.silent && !(f.resetCounters || []).length) {
        var sp = document.createElement('span');
        sp.className = 'f-cum'; sp.style.color = UI.textDim;
        sp.textContent = '累计 ' + fmtCount(f.pub) + '/' + fmtCount(f.del);
        item.el.insertBefore(sp, item.el.children[4] || null);
        item.cumEl = sp; item.cumAge0 = true;
      }
      container.appendChild(item.el);
      _frameRendered.push(item);
    });
    _syncFrameSparseNote(container);
    return;
  }
  if (!decision.record) { _syncFrameSparseNote(container); return; } // 无新帧只更新状态行
  // R9 C2③ 静默合并 / R10 同值重启合并：顶行原地更新计数，不 prepend 新行
  if (_frameRendered.length && ((cur.silent && _frameRendered[0].f.silent) || cur._mergedRestart)) {
    var merged = _buildFrameLine(cur, olderFrame);
    merged.el.className = _frameLineClass(cur, 0);
    container.replaceChild(merged.el, _frameRendered[0].el);
    _frameRendered[0] = merged;
    delete cur._mergedRestart;
    _syncFrameSparseNote(container);
    return;
  }
  delete cur._mergedRestart;
  var item = _buildFrameLine(cur, olderFrame);
  item.el.className = _frameLineClass(cur, 0);
  if (!cur.silent && !(cur.resetCounters || []).length) {
    var sp2 = document.createElement('span');
    sp2.className = 'f-cum'; sp2.style.color = UI.textDim;
    sp2.textContent = '累计 ' + fmtCount(cur.pub) + '/' + fmtCount(cur.del);
    item.el.insertBefore(sp2, item.el.children[4] || null);
    item.cumEl = sp2; item.cumAge0 = true;
  }
  var anchor = container.querySelector('.frame-line');
  container.insertBefore(item.el, anchor || null);
  _frameRendered.unshift(item);
  // 前一行失去 age0 累计段；衰减跨界只可能在前 5 行
  _frameRendered.forEach(function(it, ageIndex) {
    if (ageIndex > 5) return;
    if (ageIndex === 1 && it.cumAge0 && it.cumEl) {
      it.cumEl.parentNode.removeChild(it.cumEl); it.cumEl = null; it.cumAge0 = false;
    }
    var cls = _frameLineClass(it.f, ageIndex);
    if (it.el.className !== cls) it.el.className = cls;
  });
  while (_frameRendered.length > 60) {
    var tail = _frameRendered.pop();
    if (tail.el.parentNode) tail.el.parentNode.removeChild(tail.el);
  }
  _syncFrameSparseNote(container);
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
var _tsRowCache = Object.create(null); // key = source|topic（多源同名不合并、原型键安全）
var _ptRowCache = Object.create(null);

function _ensureTable(containerId, headers, extraClass) {
  var container = document.getElementById(containerId);
  if (!container) return null;
  container.classList.remove('is-empty');
  delete container.dataset.emptySig;
  var table = container.querySelector('table.inc-table');
  if (!table) {
    container.innerHTML = '';
    table = document.createElement('table');
    table.className = 'inc-table' + (extraClass ? ' ' + extraClass : '');
    var thead = document.createElement('thead');
    var hr = document.createElement('tr');
    hr.style.cssText = 'color:var(--text-dim);border-bottom:1px solid var(--surface-chip)';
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
  var raw = (topoData.metrics || {}).topics || [];
  var ts = sortTopics(raw.filter(Boolean).filter(function(t) { return topicMatches(t.topic || t.name || ''); }));
  var container = document.getElementById('topic-stats');
  var ft = _freshnessTone();
  _analyzeBadge('qos-badge', ft.label, ft.tone);
  var sum = summarizeTopics(ts);
  var sig = qosSignature(ts, ft.state, (document.getElementById('topic-filter')||{}).value||'');
  if (container.dataset.sig === sig && (container.querySelector('tbody tr') || container.querySelector('.analyze-empty'))) return;
  container.dataset.sig = sig;
  // R9 C1 摘要账目补齐：覆盖+无订阅+订阅未知+零发布=话题总数，四类全显
  // （含 0），46=33+9+0+4 一眼可核，不留未交代的余数。
  // R10 C1 chip 密度：账目式上 chip 面（覆盖+无订阅+未知+零发布=总数
  // 一眼可核，不藏 title），不再四枚独立 chip 占两行；口径不回退 R9。
  _summaryChips('qos-summary', ts.length ? [
    { value: String(sum.count), label: '话题' },
    { value: sum.ratio === null ? '—' : ((sum.ratio < 1 && sum.ratio * 100 >= 99.95) ? '99.9' : (sum.ratio * 100).toFixed(1)) + '%',
      label: '投递率 覆盖' + sum.covered + '+无订阅' + sum.nosub + '+订阅未知' + sum.unknownSubs + '+零发布' + sum.zeroPub + '=' + sum.count,
      tone: sum.ratio !== null && sum.ratio < 0.99 ? 'warn' : 'ok',
      title: '账目：覆盖 ' + sum.covered + '（pub>0 且有订阅，计入投递率）+ 无订阅 ' + sum.nosub + ' + 订阅未知 ' + sum.unknownSubs + ' + 零发布 ' + sum.zeroPub + ' = ' + sum.count + ' 话题；后三类不计入投递率' },
    { value: fmtCount(sum.drop), label: '总丢包', tone: sum.drop ? 'bad' : 'ok' },
    { value: fmtCount(sum.deadline), label: '截止超时', tone: sum.deadline ? 'bad' : 'ok' },
    { value: fmtLatUs(sum.maxLatUs), label: '最大平均延迟', tone: latTone(sum.maxLatUs, 0).level === 'bad' ? 'bad' : latTone(sum.maxLatUs, 0).level === 'warn' ? 'warn' : 'ok' },
    { value: String(sum.bad), label: '低投递/丢包/超时话题', tone: sum.bad ? 'bad' : 'ok' },
    ...(sum.unknownQos ? [{ value: String(sum.unknownQos), label: 'QoS未知话题', tone: 'warn', title: '后端未上报 QoS 可靠性（远程话题），不默认尽力' }] : []),
  ] : []);
  if (!ts.length) { _emptyBox(container, 'qos', !!(document.getElementById('topic-filter') || {}).value); _tsRowCache = Object.create(null); return; }
  if (container.scrollTop > 0 && !container.querySelector('tbody tr')) container.scrollTop = 0;
  var tbody = _ensureTable('topic-stats', [
    { label: '话题' }, { label: 'QoS' }, { label: '发布', style: 'text-align:right' },
    { label: '接收', style: 'text-align:right' }, { label: '投递率', style: 'text-align:right' },
    { label: '丢包', style: 'text-align:right' }, { label: '延迟 avg/p99', style: 'text-align:right' },
    { label: '超时', style: 'text-align:right' }, { label: 'Hz', style: 'text-align:right' },
  ]);
  if (!tbody) return;
  // R10 C1 QoS 全未知列折叠：整列「未知」无信息量，折叠该列把宽度还给
  // 话题/延迟；摘要 QoS未知 chip 保留计数。任一话题上报 QoS 即恢复列。
  var qosColVisible = sum.unknownQos < sum.count;
  var qosThs = tbody.parentElement.querySelectorAll('th');
  if (qosThs[1]) _setStyle(qosThs[1], 'display', qosColVisible ? '' : 'none');
  var seen = Object.create(null);
  var dupCount = Object.create(null);
  var desiredKeys = ts.map(function(t) {
    var base = qosRowKey(t);
    var n = dupCount[base] || 0;
    dupCount[base] = n + 1;
    return qosRowKey(t, n);
  });
  ts.forEach(function(t, idx) {
    var key = desiredKeys[idx]; // R8 C1① 纯话题键去 idx，置换不自锁
    seen[key] = true;
    var cache = _tsRowCache[key];
    if (!cache) {
      var tr = document.createElement('tr');
      tr.title = '点击按此话题过滤（再点清除）';
      (function(topicKey) {
        tr.addEventListener('click', function() {
          var el = document.getElementById('topic-filter');
          if (el) { el.value = el.value === topicKey ? '' : topicKey; onFilterChange(); }
        });
      })(t.topic || t.name || '?');
      var cells = [];
      for (var i = 0; i < 9; i++) {
        var td = document.createElement('td');
        if (i >= 2) td.className = 'num';
        tr.appendChild(td); cells.push(td);
      }
      tbody.appendChild(tr);
      cache = _tsRowCache[key] = { tr: tr, cells: cells, key: key };
    }
    cache.key = key;
    var c = cache.cells;
    var risk = topicRisk(t);
    var rowCls = risk === 'ok' ? '' : 'risk-' + risk;
    if (cache.tr.className !== rowCls) cache.tr.className = rowCls;
    var topicName = t.topic || t.name || '?';
    var topicKey = JSON.stringify([topicName, t.source || '']); // 防分隔符碰撞
    if (cache.topicKey !== topicKey) {
      // 话题名未变不重建 span（整表失效是 QoS 空白的机制之一，见 _setText）
      cache.topicKey = topicKey;
      var slash = topicName.lastIndexOf('/');
      c[0].textContent = '';
      if (slash > 0) {
        var ns = document.createElement('span'); ns.className = 'topic-ns';
        ns.textContent = topicName.slice(0, slash + 1); c[0].appendChild(ns);
      }
      var leaf = document.createElement('span'); leaf.className = 'topic-leaf';
      leaf.textContent = (slash >= 0 ? topicName.slice(slash + 1) : topicName) + (t.source ? ' @' + t.source : '');
      c[0].appendChild(leaf);
      _setTitle(c[0], topicName + (t.source ? '（来源 ' + t.source + '）' : ''));
    }
    var rel = qosReliability(t); // R9 缺失=未知，不默认 best_effort 冒充尽力
    _setStyle(c[1], 'display', qosColVisible ? '' : 'none');
    _setText(c[1], rel.text);
    _setTitle(c[1], rel.title);
    _setStyle(c[1], 'color', rel.color);
    _setText(c[2], fmtCount(t.pub || 0));
    _setText(c[3], fmtCount(t.del || 0));
    var ratio = deliveryRatio(t);
    _setText(c[4], ratio === null ? ((t.pub || 0) > 0 ? (t.subs == null ? '未知' : '无订阅') : '—') : ((ratio < 1 && ratio * 100 >= 99.95) ? '99.9' : (ratio * 100).toFixed(1)) + '%');
    _setStyle(c[4], 'color', ratio === null ? UI.textFaint : ratio < 0.9 ? UI.danger : ratio < 0.99 ? UI.warn : UI.success);
    _setText(c[5], fmtCount(t.drop || 0));
    _setStyle(c[5], 'color', (t.drop || 0) > 0 ? UI.danger : UI.success);
    _setText(c[6], fmtLatCell(t.lat_us, t.p99_us)); // 无 p99 明示 p99 —
    _setTitle(c[6], 'avg=' + fmtLatUs(t.lat_us) + ' p50=' + fmtLatUs(t.p50_us) + ' p99=' + fmtLatUs(t.p99_us) + '（avg≥50ms 琥珀/≥100ms 红，p99≥250ms 琥珀）');
    _setStyle(c[6], 'color', latTone(t.lat_us, t.p99_us).color); // 按阈值着色，整列不恒琥珀
    var dl = t.deadline_violations || 0;
    _setText(c[7], dl > 999 ? '999+' : String(dl));
    _setStyle(c[7], 'color', dl > 0 ? UI.danger : UI.success);
    _setStyle(c[7], 'fontWeight', dl > 0 ? 'bold' : '');
    _setText(c[8], fmtHz(t.freq));
  });
  Object.keys(_tsRowCache).forEach(function(k) {
    if (!seen[k]) { var r = _tsRowCache[k].tr; if (r.parentNode) r.parentNode.removeChild(r); delete _tsRowCache[k]; }
  });
  // R8 C1① DOM 现序 != sortTopics 序则全量 append 校正（含不动点置换，
  // 不依赖 orderKey 记忆，错序不自锁）
  var domKeys = Array.prototype.map.call(tbody.children, function(tr) {
    return tr.dataset ? tr.dataset.rowKey : undefined;
  });
  desiredKeys.forEach(function(k) { if (_tsRowCache[k]) _tsRowCache[k].tr.dataset.rowKey = k; });
  if (needsFullAppend(domKeys, desiredKeys)) {
    desiredKeys.forEach(function(k) { if (_tsRowCache[k]) tbody.appendChild(_tsRowCache[k].tr); });
  }
}

var _matrixCollapsed = Object.create(null); // node -> bool，用户手动折叠/展开覆盖默认
var _matrixFilter = 'all';
var _matrixAllNodes = []; // 全量进程名（筛选前），展开/折叠全部以此为准
function onMatrixFilterChange() {
  var el = document.getElementById('matrix-filter');
  _matrixFilter = el ? el.value : 'all';
  _syncMatrixExpandButtons();
  updateProcessTopics();
}
function _syncMatrixExpandButtons() {
  // R9 C3① 筛选模式展开/折叠全部禁用（强制展开下点击无效果且污染 overrides）
  var allowed = matrixExpandAllAllowed(_matrixFilter);
  ['matrix-expand-all', 'matrix-collapse-all'].forEach(function(id) {
    var btn = document.getElementById(id);
    if (!btn) return;
    btn.disabled = !allowed;
    btn.title = allowed ? '' : '筛选模式下组强制展开，展开/折叠全部不可用（不写手动覆盖）';
  });
}
function setMatrixExpandedAll(expanded) {
  if (!matrixExpandAllAllowed(_matrixFilter)) return; // 筛选模式不写 overrides
  // R8 C3② 基于全量进程名（筛选后 DOM 只有子集，旧实现漏写被筛掉的组）
  var names = _matrixAllNodes.slice();
  if (!names.length) {
    var box = document.getElementById('process-topics');
    if (box) box.querySelectorAll('tr.matrix-group').forEach(function(tr) { names.push(tr.dataset.node); });
  }
  names.forEach(function(n) { _matrixCollapsed[n] = !!expanded; });
  updateProcessTopics();
}
function onMatrixUnknownChip() {
  var el = document.getElementById('matrix-filter');
  if (el) el.value = 'unknown';
  _matrixFilter = 'unknown';
  _syncMatrixExpandButtons();
  updateProcessTopics();
}
function onMatrixInactiveChip() {
  // R8 C3⑥ 失活 chip 直达仅失活筛选
  var el = document.getElementById('matrix-filter');
  if (el) el.value = 'inactive';
  _matrixFilter = 'inactive';
  _syncMatrixExpandButtons();
  updateProcessTopics();
}

function updateProcessTopics() {
  _syncMatrixExpandButtons();
  // R9 C3② 全量端点（话题过滤前）：_matrixAllNodes 以此为准，
  // 展开/折叠全部不漏被话题过滤掉的进程
  var rawEndpoints = (topoData.endpoints || []).filter(Boolean).slice();
  if (!rawEndpoints.length) {
    (topoData.nodes || []).filter(Boolean).forEach(function(n) {
      (n.topics || []).filter(Boolean).forEach(function(t) {
        rawEndpoints.push({ node: n.name, topic: t.topic || t.name, role: endpointRoleFromCaps(t), type_id: t.type_id || '0x00000000', freq: Number(t.freq || 0) });
      });
    });
  }
  _matrixAllNodes = Array.from(new Set(rawEndpoints.map(function(e) { return e.node || '?'; })));
  var endpoints = rawEndpoints.filter(function(e) { return topicMatches(e.topic || ''); });
  // 端点表不带频率时用 metrics.topics 的真实 Hz 回填（annotateEndpointFreq
  // 统一口径，R11）：同源且同节点同话题单发布端才是自身频率；非同源
  // 或同节点多发布端共用总频均标 freqTopicTotal、降活跃未知不计 active。
  // 注：发布端计数以话题过滤后的 endpoints 为准（与摘要同口径）。
  var freqIndex = buildFreqIndex((topoData.metrics || {}).topics || []);
  endpoints = annotateEndpointFreq(endpoints, freqIndex);
  var ft = _freshnessTone();
  _analyzeBadge('matrix-badge', ft.label, ft.tone);
  var sum = summarizeEndpoints(endpoints);
  var pubTotal = sum.pub + sum.pubsub;
  // R10 C3 摘要/筛选/组计数同口径：活跃(自身)+活跃未知(总频推断)+失活
  // =发布端总数，账目上 chip 面；总频回填不计活跃、不冒充推断活跃。
  _summaryChips('matrix-summary', endpoints.length ? [
    { value: String(sum.nodes), label: '进程' },
    { value: String(sum.topics), label: '端点话题' },
    { value: String(sum.count), label: '端点' },
    { value: String(pubTotal), label: '发布端', tone: 'ok' },
    { value: String(sum.sub + sum.pubsub), label: '订阅端' },
    { value: pubTotal ? sum.active + '/' + pubTotal : '—', label: '发布端活跃(自身频率)', tone: sum.active < pubTotal ? 'warn' : 'ok',
      title: '账目：自身活跃 ' + sum.active + ' + 活跃未知 ' + sum.unknownActive + ' + 失活 ' + sum.inactive + ' = ' + pubTotal + ' 发布端' },
    ...(sum.unknownActive ? [{ value: String(sum.unknownActive), label: '活跃未知（点击筛选）', tone: 'warn', onClick: onMatrixUnknownChip, title: '点击只看活跃未知的发布端（† 含义见矩阵工具栏图例）' }] : []),
    ...(sum.inactive ? [{ value: String(sum.inactive), label: '失活发布端（点击筛选）', tone: 'bad', onClick: onMatrixInactiveChip, title: '点击看失活发布端（含活跃未知 ' + sum.unknownActive + ' 一并显示防漏检）' }] : []),
  ] : []);
  var container = document.getElementById('process-topics');
  if (!endpoints.length) {
    _emptyBox(container, 'matrix', !!(document.getElementById('topic-filter') || {}).value); // 签名守卫不每秒重建
    _ptRowCache = Object.create(null);
    if (container) delete container.dataset.msig;
    return;
  }
  // R8 矩阵签名守卫：展示字段/筛选/展开覆盖/新鲜度全未变不重绘
  var msig = matrixSignature(endpoints, _matrixFilter, _matrixCollapsed, ft.state);
  if (container && container.dataset.msig === msig && container.querySelector('tbody tr')) return;
  if (container) container.dataset.msig = msig;
  var shown = filterEndpoints(endpoints, _matrixFilter);
  var hasType = endpoints.some(function(e) { return e.type_id && e.type_id !== '0x00000000'; });
  var tbody = _ensureTable('process-topics', [
    { label: '进程' }, { label: '角色' }, { label: '话题' },
    { label: '类型ID' }, { label: '频率 †' },
    { label: '状态' }, { label: '频率来源' },
  ], 'matrix-table');
  if (!tbody) return;
  var ths = tbody.parentElement.querySelectorAll('th');
  // 旧缓存表（5 列）与新表头不一致时重建表头，避免列错位
  if (ths.length !== 7) {
    var thead = tbody.parentElement.querySelector('thead');
    if (thead) {
      thead.textContent = '';
      var hr2 = document.createElement('tr');
      ['进程', '角色', '话题', '类型ID', '频率 †', '状态', '频率来源'].forEach(function(lb) {
        var th2 = document.createElement('th'); th2.textContent = lb; hr2.appendChild(th2);
      });
      thead.appendChild(hr2);
      ths = tbody.parentElement.querySelectorAll('th');
    }
    _ptRowCache = Object.create(null);
    tbody.textContent = '';
    if (container) container.dataset.order = '';
  }
  if (ths[3]) _setStyle(ths[3], 'display', hasType ? '' : 'none');
  if (ths[4] && ths[4].className !== 'freq-head') ths[4].className = 'freq-head';
  if (ths[4]) _setTitle(ths[4], ''); // R11 † 含义只在工具栏图例解释一处，表头不复读
  // R8 C3⑦ 定宽列布局去空洞：进程/角色定宽、话题列左移吃剩余、频率定宽留边
  var tableEl = tbody.parentElement;
  var colgroup = tableEl.querySelector('colgroup');
  if (!colgroup) {
    colgroup = document.createElement('colgroup');
    ['col-node', 'col-role', 'col-topic', 'col-type', 'col-freq', 'col-state', 'col-source'].forEach(function(cls) {
      var col = document.createElement('col'); col.className = cls; colgroup.appendChild(col);
    });
    tableEl.insertBefore(colgroup, tableEl.firstChild);
  }
  if (colgroup.children.length !== 7) {
    colgroup.textContent = '';
    ['col-node', 'col-role', 'col-topic', 'col-type', 'col-freq', 'col-state', 'col-source'].forEach(function(cls) {
      var col2 = document.createElement('col'); col2.className = cls; colgroup.appendChild(col2);
    });
  }
  var tblCls = 'inc-table matrix-table' + (hasType ? '' : ' no-type');
  if (tableEl.className !== tblCls) tableEl.className = tblCls;
  var typeCol = colgroup.children[3];
  if (typeCol) _setStyle(typeCol, 'display', hasType ? '' : 'none');
  if (!shown.length) {
    // 筛选无结果与真无数据分开，不留旧行冒充
    Object.keys(_ptRowCache).forEach(function(k) {
      var r = _ptRowCache[k].tr; if (r.parentNode) r.parentNode.removeChild(r);
    });
    _ptRowCache = Object.create(null);
    if (container) container.dataset.order = '';
    var tr0 = document.createElement('tr');
    var td0 = document.createElement('td');
    td0.colSpan = 7; td0.className = 'matrix-filter-empty';
    td0.textContent = '当前筛选（' + _matrixFilter + '）下无端点，切换上方筛选可看全部。';
    tr0.appendChild(td0); tbody.appendChild(tr0);
    _ptRowCache['__filter_empty__'] = { tr: tr0, cells: [td0] };
    return;
  }
  // R7 C3：进程分组折叠。默认含失活发布端的组展开、首组展开、其余折叠，
  // 141 行先看组头摘要（端点/发/订/失活），点组头展开；筛选时强制展开
  // 命中组（找失活不许被折叠藏住）。
  var groups = groupEndpoints(shown, _matrixCollapsed);
  // R10 组头进度分母：筛选前全量分组计数（已见/总数、失活/发布端）
  var totalsByNode = Object.create(null);
  groupEndpoints(endpoints, null).forEach(function(tg) {
    totalsByNode[tg.node] = { endpoints: tg.endpoints.length, pub: tg.pub, inactive: tg.inactive, unknownActive: tg.unknownActive };
  });
  if (_matrixFilter !== 'all') groups.forEach(function(g) { g.expanded = true; });
  var seen = Object.create(null);
  var orderKeys = [];
  groups.forEach(function(g, groupIdx) {
    var gkey = JSON.stringify(['group', g.node]); // 防分隔符碰撞
    seen[gkey] = true; orderKeys.push(gkey);
    var gcache = _ptRowCache[gkey];
    if (!gcache) {
      var gtr = document.createElement('tr');
      gtr.className = 'matrix-group';
      gtr.dataset.node = g.node;
      gtr.title = '点击折叠/展开该进程';
      (function(nodeName) {
        gtr.addEventListener('click', function() {
          // R8 C3① 筛选模式强制展开，组头点击不写 overrides 污染默认态
          var next = matrixGroupClickOverride(_matrixFilter, (_ptRowCache[JSON.stringify(['group', nodeName])] || {}).expanded);
          if (next === null) return;
          _matrixCollapsed[nodeName] = next;
          updateProcessTopics();
        });
      })(g.node);
      var gtd = document.createElement('td');
      gtd.colSpan = 7;
      gtr.appendChild(gtd);
      tbody.appendChild(gtr);
      gcache = _ptRowCache[gkey] = { tr: gtr, cells: [gtd], isGroup: true };
    }
    gcache.expanded = g.expanded;
    _setText(gcache.cells[0], fmtGroupHeader(g, _matrixFilter, totalsByNode[g.node]));
    _setTitle(gcache.tr, _matrixFilter !== 'all' ? '筛选模式下组头不可折叠' : '点击折叠/展开该进程');
    var gcls = 'matrix-group' + (g.inactive ? ' has-inactive' : g.unknownActive ? ' has-unknown' : '') + (_matrixFilter !== 'all' ? ' filter-locked' : '');
    if (gcache.tr.className !== gcls) gcache.tr.className = gcls;
    var dupCount = Object.create(null);
    g.endpoints.forEach(function(e, idx) {
      var baseKey = JSON.stringify([e.node || '', e.topic || '', e.role || '', e.type_id || '']);
      var dup = dupCount[baseKey] || 0; dupCount[baseKey] = dup + 1;
      var key = JSON.stringify([e.node || '', e.topic || '', e.role || '', e.type_id || '', dup]);
      seen[key] = true; orderKeys.push(key);
      var cache = _ptRowCache[key];
      if (!cache) {
        var tr = document.createElement('tr');
        tr.title = '点击查看节点详情';
        (function(nodeName) {
          tr.addEventListener('click', function() { showNodeDetail(nodeName); });
        })(e.node || '');
        var cells = [];
        for (var i = 0; i < 7; i++) {
          var td = document.createElement('td');
          tr.appendChild(td); cells.push(td);
        }
        cells[2].className = 'topic-full';
        cells[3].className = 'muted mono';
        cells[4].className = 'num freq-cell';
        cells[5].className = 'state-cell';
        cells[6].className = 'source-cell muted';
        var roleSpan = document.createElement('span');
        cells[1].appendChild(roleSpan);
        var bar = document.createElement('span'); bar.className = 'freq-bar';
        var barFill = document.createElement('i'); bar.appendChild(barFill);
        var freqText = document.createElement('span'); freqText.className = 'freq-text';
        cells[4].appendChild(bar); cells[4].appendChild(freqText);
        tbody.appendChild(tr);
        cache = _ptRowCache[key] = { tr: tr, cells: cells, roleSpan: roleSpan, bar: bar, barFill: barFill, freqText: freqText };
      }
      var st = endpointState(e);
      _setStyle(cache.tr, 'display', g.expanded ? '' : 'none');
      var rcls = (groupIdx % 2 ? 'group-alt' : '') + (st === 'inactive-pub' ? ' inactive-pub' : st === 'unknown-pub' ? ' unknown-pub' : '');
      if (cache.tr.className !== rcls) cache.tr.className = rcls;
      _setText(cache.cells[0], e.node || '?');
      _setTitle(cache.cells[0], e.node || '?');
      // R10 C3 组内进程名弱化但可读：首行 text-dim、后续 text-muted
      // （旧 resize-handle 色+opacity.55+10px 近不可读，弱化过头）
      _setStyle(cache.cells[0], 'color', idx === 0 ? UI.textDim : UI.textMuted);
      _setStyle(cache.cells[0], 'fontWeight', '400');
      _setStyle(cache.cells[0], 'fontSize', '');
      _setStyle(cache.cells[0], 'opacity', idx === 0 ? '' : '0.85');
      var role = e.role || 'unknown';
      var roleCls = roleClass(role);
      if (cache.roleSpan.className !== roleCls) cache.roleSpan.className = roleCls;
      _setText(cache.roleSpan, { pub: '发布', sub: '订阅', pubsub: '发/订', unknown: '—' }[role] || role);
      _setText(cache.cells[2], e.topic || '?');
      _setTitle(cache.cells[2], e.topic || '?');
      _setText(cache.cells[3], e.type_id || '—');
      _setStyle(cache.cells[3], 'display', hasType ? '' : 'none');
      var freq = Number(e.freq || 0);
      // 订阅端空轨道明确呈现：斜纹空轨 + 「订阅·无频率」，与失活发布区分
      var barCls = 'freq-bar' + (st === 'sub-nofreq' ? ' sub-empty' : st === 'inactive-pub' ? ' inactive' : st === 'unknown-pub' ? ' unknown' : '');
      if (cache.bar.className !== barCls) cache.bar.className = barCls;
      var fl = freqLabel(e); // R10 †总频标记行内、完整口径在 title/表头图例
      _setText(cache.freqText, fl.text);
      _setTitle(cache.cells[4], fl.title);
      // 总频回填不绿字复读：琥珀区别于自身活跃绿
      _setStyle(cache.freqText, 'color', fl.kind === 'inactive' ? UI.danger : fl.kind === 'total' ? UI.warn : fl.kind === 'own' ? UI.success : UI.textDim);
      var stl = endpointStateLabel(e);
      _setText(cache.cells[5], stl.text);
      _setStyle(cache.cells[5], 'color', stl.color);
      // R11 来源列只报来源本身，不复读图例已解释的 † 口径
      var srcText = st === 'unknown-pub'
        ? ((e.freqSources || []).length ? e.freqSources.join('/') : '†回填') +
          (e.freqNodePubCount > 1 ? ' · 同节点' + e.freqNodePubCount + '发布端'
            : e.freqPubCount > 1 ? ' · ' + e.freqPubCount + '发布端' : '')
        : st === 'active' && (e.role === 'pub' || e.role === 'pubsub')
          ? (e.freqSameSource ? '自身（同源）' : '自身')
          : '—';
      _setText(cache.cells[6], srcText);
      _setTitle(cache.cells[6], srcText);
      var w = (freq > 0 && sum.maxFreq > 0 ? Math.min(100, Math.log10(1 + freq) / Math.log10(1 + sum.maxFreq) * 100) : 0).toFixed(1) + '%';
      _setStyle(cache.barFill, 'width', w);
    });
  });
  var ptOrder = JSON.stringify(orderKeys); // 防分隔符碰撞
  if (container && container.dataset.order !== ptOrder) {
    container.dataset.order = ptOrder;
    orderKeys.forEach(function(k) { if (_ptRowCache[k]) tbody.appendChild(_ptRowCache[k].tr); });
  }
  Object.keys(_ptRowCache).forEach(function(k) {
    if (!seen[k]) { var r = _ptRowCache[k].tr; if (r.parentNode) r.parentNode.removeChild(r); delete _ptRowCache[k]; }
  });
}

// ═══════════════════════════════════════════════════════════════
// Node detail panel
// ═══════════════════════════════════════════════════════════════

/* F0-C4 详情浮层：节点与 NPC 共用同一 inspector（拓扑详情），
 * 模型在 diag.js 纯函数（真实字段/陈旧标注），这里只做 DOM
 * textContent 渲染 + 焦点管理（打开聚焦关闭钮、Esc/X/空白关闭
 * 归还焦点、刷新重渲染不抢焦点）。 */
var _detailMode = null;       // 'node' | 'npc' | null
var _lastDetailRefreshMs = 0;
var _detailNpcId = null;
var _detailReturnFocus = null;

var _detailModelSig = '';
var _detailRowRefs = [];
var _detailNoteEl = null;
function _renderDetailModel(model) {
  document.getElementById('det-name').textContent = model.title;
  var body = document.getElementById('det-body');
  // 结构签名（标题+行标签+段标题）：同结构只原地改值/注记，
  // 逐秒年龄与 NPC 位置刷新不重建 DOM、不吃滚动/选区/焦点。
  var flatRows = model.rows.slice();
  model.sections.forEach(function(sec) {
    flatRows.push({ section: sec.title });
    sec.rows.forEach(function(r) { flatRows.push(r); });
  });
  var sig = model.kind + '|' + model.title + '|' +
    flatRows.map(function(r) { return r.section || r.label; }).join('|') +
    '|' + (model.note ? model.note.tone : '');
  if (sig === _detailModelSig && body.childNodes.length) {
    if (_detailNoteEl && model.note) {
      _detailNoteEl.textContent = model.note.text;
    }
    var idx = 0;
    flatRows.forEach(function(row) {
      if (row.section) return;
      var ref = _detailRowRefs[idx++];
      if (ref) {
        if (ref.textContent !== row.value) ref.textContent = row.value;
        if (row.color) ref.style.color = row.color;
      }
    });
    return;
  }
  _detailModelSig = sig;
  _detailRowRefs = [];
  _detailNoteEl = null;
  body.textContent = '';
  if (model.note) {
    var note = document.createElement('div');
    note.className = 'diag-det-note diag-tone-' + safeClassToken(model.note.tone);
    note.textContent = model.note.text;
    body.appendChild(note);
    _detailNoteEl = note;
  }
  var addRow = function(row) {
    var div = document.createElement('div');
    div.className = 'stat-row diag-det-row';
    if (row.wide) {
      div.style.cssText = 'flex-direction:column;align-items:flex-start;gap:2px';
    }
    var label = document.createElement('span');
    label.className = row.labelClass || 'label';
    label.textContent = row.label;
    var value = document.createElement('span');
    value.className = 'value' + (row.mono ? ' mono' : '') +
      (row.role ? ' ' + roleClass(row.role) : '');
    if (row.wide) {
      value.style.cssText = 'text-align:left;word-break:break-word;font-size:12px;font-weight:400;color:var(--text)';
    }
    if (row.color) value.style.color = row.color;
    value.textContent = row.value;
    div.appendChild(label);
    div.appendChild(value);
    body.appendChild(div);
    _detailRowRefs.push(value);
  };
  model.rows.forEach(addRow);
  model.sections.forEach(function(sec) {
    var head = document.createElement('div');
    head.className = 'diag-det-section';
    head.textContent = sec.title;
    body.appendChild(head);
    sec.rows.forEach(addRow);
  });
}
/* 详情开/关后拓扑确定性重布局（R3 E7）：#main padding-right
 * 与面板 right 均 .3s 过渡，过渡中拓扑旧布局宽于容器、右列
 * 被切；ResizeObserver 防抖在过渡期反复重置。过渡结束后显式
 * 按最终尺寸重布局一次，不只靠 RO 时序。 */
var _topoRelayoutTimer = null;
function _scheduleTopoRelayout() {
  if (_topoRelayoutTimer) clearTimeout(_topoRelayoutTimer);
  _topoRelayoutTimer = setTimeout(function () {
    _topoRelayoutTimer = null;
    var el = document.getElementById('topo');
    if (!el || !_topoLastData) return;
    var w = el.clientWidth, h = el.clientHeight;
    if (!w || !h) return;
    if (_topoLastSize && Math.abs(w - _topoLastSize.w) < 3 &&
        Math.abs(h - _topoLastSize.h) < 3) return;
    updateTopo(_topoLastData);
  }, 360);
}

function _openDetailPanel(opts) {
  var panel = document.getElementById('detail-panel');
  var wasOpen = panel.classList.contains('open');
  panel.classList.add('open');
  document.getElementById('detail-overlay').classList.add('show');
  // 非模态 inspector 让位（E1）：桌面端 body.detail-open 给 #main 右侧
  // 预留面板宽，拓扑 ResizeObserver 确定性重布局，右列节点不被盖住；
  // 小窗面板改底部抽屉，并把拓扑卡滚到抽屉上方可见区。
  document.body.classList.add('detail-open');
  _scheduleTopoRelayout();
  if (!wasOpen && !(opts && opts.refresh)) {
    var active = document.activeElement;
    // 节点列表每秒重渲染，入口元素会被换掉：存 aria-label/id 描述，
    // 关闭时按描述重查活元素归还焦点，不只认旧 DOM 节点。
    _detailReturnFocus = (active && active !== document.body &&
      !panel.contains(active))
      ? { el: active, id: active.id || '',
          ariaLabel: active.getAttribute && active.getAttribute('aria-label') }
      : null;
    var closeBtn = document.getElementById('det-close');
    if (closeBtn) closeBtn.focus();
  }
  if (!(opts && opts.refresh) && window.innerWidth <= BREAKPOINTS.compact) {
    var topoEl = document.getElementById('topo');
    if (topoEl) {
      var rect = topoEl.getBoundingClientRect();
      var panelTop = window.innerHeight - Math.min(window.innerHeight * 0.42, 360);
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

function showNodeDetail(name, opts) {
  opts = opts || {};
  var n = (Array.isArray(topoData.nodes) ? topoData.nodes : [])
    .find(function(x) { return x && x.name === name; });
  if (!n) return;
  // 新打开/切换节点解除钉住边；刷新重渲染（opts.refresh）保留钉住
  if (!opts.refresh) { _topoPinnedEdge = null; _topoPinnedTooltip = null; }
  // 选中态唯一写入口（G4）：所有打开路径都写 _topoSelectedName 并同步
  // chip 高亮/aria，列表切换不再停在旧节点高亮。
  _detailMode = 'node';
  _detailNpcId = null;
  _topoSelectedName = name;
  selectedNode = n;
  _syncTopoSelectionUI();
  var apDetail = _alivePresentation(n);
  _renderDetailModel(nodeDetailModel(n, {
    freshnessState: _freshnessResult && _freshnessResult.state,
    ageSec: _freshnessResult && _freshnessResult.dataAgeSec,
    nowMs: Date.now(),
    aliveLabel: apDetail.label,
    aliveColor: apDetail.color,
    topicStats: (topoData.metrics || {}).topics || [],
    threads: ((topoData.metrics || {}).sysmon || {}).threads || [],
    roleOf: endpointRoleFromCaps,
  }));
  _openDetailPanel(opts);
}

/* NPC 详情：与节点同一 inspector。实体来自 scene.entities（真值）
 * 或 perception_entities（感知），字段原样呈现、无数据不编造。
 * 3D 拾取入口属 V 面未实现（登记未验证），本函数是统一打开路径。 */
function _findNpcEntity(id) {
  var scene = (topoData.metrics || {}).scene || {};
  var lists = [
    { items: scene.entities, label: '仿真真值' },
    { items: scene.perception_entities, label: '感知输出' },
  ];
  for (var i = 0; i < lists.length; i++) {
    var items = Array.isArray(lists[i].items) ? lists[i].items : [];
    var hit = items.find(function(e) {
      return e && e.type !== 'ego' && String(e.id) === String(id);
    });
    if (hit) return { entity: hit, sourceLabel: lists[i].label };
  }
  return null;
}

function showNpcDetail(idOrEntity, opts) {
  opts = opts || {};
  var id = (idOrEntity && typeof idOrEntity === 'object')
    ? idOrEntity.id : idOrEntity;
  var found = _findNpcEntity(id);
  if (!found) {
    if (!opts.refresh) {
      toast('未找到 NPC 实体：' + id, { level: 'warn', source: 'detail' });
    }
    return false;
  }
  _detailMode = 'npc';
  _detailNpcId = found.entity.id;
  _topoSelectedName = null;
  selectedNode = null;
  _syncTopoSelectionUI();
  _renderDetailModel(npcDetailModel(found.entity, {
    freshnessState: _freshnessResult && _freshnessResult.state,
    ageSec: _freshnessResult && _freshnessResult.dataAgeSec,
    nowMs: Date.now(),
    sourceLabel: found.sourceLabel,
  }));
  _openDetailPanel(opts);
  return true;
}

function closeNPCDetail() {
  if (_detailMode === 'npc') closeDetail();
}
document.addEventListener('flowboard:close-npc-detail', closeNPCDetail);

/* G-M1：详情开着时按当前 topoData + 新鲜度重渲染；选中节点/实体
 * 已消失即 closeDetail（回收 detail-open 让位）。新鲜度切换与
 * 签名重建共用。 */
function _refreshDetailIfOpen() {
  var panel = document.getElementById('detail-panel');
  if (!panel || !panel.classList.contains('open')) return;
  if (_detailMode === 'npc') {
    if (!showNpcDetail(_detailNpcId, { refresh: true })) closeDetail();
    return;
  }
  if (!_topoSelectedName) return;
  var exists = (Array.isArray(topoData.nodes) ? topoData.nodes : [])
    .some(function(x) { return x && x.name === _topoSelectedName; });
  if (!exists) { closeDetail(); return; }
  showNodeDetail(_topoSelectedName, { refresh: true });
}

function closeDetail() {
  var panel = document.getElementById('detail-panel');
  var wasOpen = panel && panel.classList.contains('open');
  if (!wasOpen && !_topoSelectedName && !_topoPinnedEdge && !_detailMode) return;
  _topoPinnedEdge = null; _topoPinnedTooltip = null;
  var tip = document.querySelector('#topo .topo-tooltip');
  if (tip) tip.style.display = 'none';
  panel.classList.remove('open');
  document.getElementById('detail-overlay').classList.remove('show');
  document.body.classList.remove('detail-open');
  _scheduleTopoRelayout();
  // 关闭唯一路径（X/Esc/空白/再点已选中）：清选中并同步 UI，
  // 不全图重建（桌面端让位回收由 ResizeObserver 重布局）。
  _topoSelectedName = null;
  selectedNode = null;
  _detailMode = null;
  _detailNpcId = null;
  _detailModelSig = '';
  _syncTopoSelectionUI();
  // 焦点归还：焦点在面板内或已落 body 时回到打开入口，不抢用户
  // 当前正在操作的元素（点空白关闭时焦点可能已在别处）。
  var active = document.activeElement;
  if (_detailReturnFocus &&
      (!active || active === document.body || panel.contains(active))) {
    var target = null;
    if (_detailReturnFocus.el && document.contains(_detailReturnFocus.el)) {
      target = _detailReturnFocus.el;
    } else if (_detailReturnFocus.id) {
      target = document.getElementById(_detailReturnFocus.id);
    } else if (_detailReturnFocus.ariaLabel) {
      target = document.querySelector(
        '[aria-label="' + _detailReturnFocus.ariaLabel.replace(/"/g, '\\"') + '"]');
    }
    if (target && target.focus) target.focus();
  }
  _detailReturnFocus = null;
}


// ═══════════════════════════════════════════════════════════════
// Export
// ═══════════════════════════════════════════════════════════════

function _closeExportMenu(refocus) {
  var menu = document.getElementById('export-menu');
  var btn = document.getElementById('export-menu-btn');
  if (!menu || !menu.classList.contains('show')) return false;
  menu.classList.remove('show');
  if (btn) btn.setAttribute('aria-expanded', 'false');
  if (refocus && btn) btn.focus();
  return true;
}

function toggleExportMenu() {
  var menu = document.getElementById('export-menu');
  var btn = document.getElementById('export-menu-btn');
  var open = menu.classList.toggle('show');
  if (btn) btn.setAttribute('aria-expanded', open ? 'true' : 'false');
  if (open) {
    // E1：菜单左缘不许裁出视口——CSS left:0 对齐按钮后仍按
    // 实测 rect 钳制（侧栏滚动/小窗下双保险）。
    menu.style.transform = '';
    var rect = menu.getBoundingClientRect();
    var dx = 0;
    if (rect.left < 8) dx = 8 - rect.left;
    else if (rect.right > window.innerWidth - 8) {
      dx = (window.innerWidth - 8) - rect.right;
    }
    if (dx) menu.style.transform = 'translateX(' + dx + 'px)';
    var first = menu.querySelector('button');
    if (first) first.focus();
  } else {
    menu.style.transform = '';
  }
}

/* 导出菜单：点外关闭、Esc 关闭并归还焦点（F0-C4） */
document.addEventListener('click', function(ev) {
  var menu = document.getElementById('export-menu');
  if (!menu || !menu.classList.contains('show')) return;
  if (!ev.target.closest || !ev.target.closest('.dropdown')) _closeExportMenu(false);
});
document.addEventListener('keydown', function(ev) {
  // 分层 Esc：菜单开着先只关菜单，不连带关详情浮层
  if (ev.key === 'Escape' && _closeExportMenu(true)) {
    ev.preventDefault(); ev.stopImmediatePropagation();
    return;
  }
  // 导出菜单方向键导航（role=menu 顺序：打开聚焦首项，↑↓ 循环）
  var menu = document.getElementById('export-menu');
  if (menu && menu.classList.contains('show') &&
      (ev.key === 'ArrowDown' || ev.key === 'ArrowUp' ||
       ev.key === 'Home' || ev.key === 'End')) {
    var items = Array.from(menu.querySelectorAll('button'));
    if (!items.length) return;
    ev.preventDefault();
    var idx = items.indexOf(document.activeElement);
    if (ev.key === 'Home') idx = 0;
    else if (ev.key === 'End') idx = items.length - 1;
    else if (ev.key === 'ArrowDown') idx = (idx + 1) % items.length;
    else idx = (idx - 1 + items.length) % items.length;
    items[idx].focus();
    return;
  }
  // 详情浮层 Tab 陷阱：焦点在面板内时 Tab/Shift+Tab 只在面板
  // 可聚焦元素间循环（关闭钮等），Esc 退出并归还入口焦点。
  if (ev.key === 'Tab') {
    var panel = document.getElementById('detail-panel');
    if (panel && panel.classList.contains('open') &&
        panel.contains(document.activeElement)) {
      var focusables = Array.from(panel.querySelectorAll(
        'button, [href], input, select, textarea, [tabindex]:not([tabindex="-1"])'))
        .filter(function(el) { return !el.disabled && el.offsetParent !== null; });
      if (!focusables.length) return;
      ev.preventDefault();
      var cur = focusables.indexOf(document.activeElement);
      var next = ev.shiftKey
        ? (cur - 1 + focusables.length) % focusables.length
        : (cur + 1) % focusables.length;
      focusables[next].focus();
    }
  }
});

function exportPNG() {
  var svg = document.querySelector('#topo svg');
  if (!svg) { toast('暂无拓扑图可导出', { level: 'warn', source: 'export' }); _closeExportMenu(false); return; }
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
  bannerBg.setAttribute('fill', fr.state === 'live' ? UI.bannerLiveBg
    : fr.state === 'demo' ? UI.toneDemoBg
    : fr.state === 'disconnected' ? UI.diagBg : UI.pillWarnBg);
  var bannerTx = document.createElementNS('http://www.w3.org/2000/svg', 'text');
  bannerTx.setAttribute('fill', fr.state === 'live' ? UI.success
    : fr.state === 'demo' ? UI.violet
    : fr.state === 'disconnected' ? UI.dangerSoft : UI.warnSoft);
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
    `.topo-stage-count{fill:${UI.textMuted};font-weight:400}` +
    `.topo-col-sep{stroke:${UI.accent};stroke-opacity:.08;stroke-dasharray:3 5}` +
    `.topo-edge{fill:none;stroke:${UI.accentEdge};opacity:.26}` +
    `.topo-edge.is-hl{stroke:${UI.accentEdgeHl};opacity:.95}` +
    '.topo-edge.is-dim{opacity:.05}' +
    '.topo-edge-hit{fill:none;stroke:transparent;stroke-width:10}' +
    `.topo-chip{font-family:${FONT.family}}` +
    '.topo-chip.is-dim{opacity:.48}' +
    `.topo-chip-bg{fill:${UI.surfaceTopoChip};stroke:${UI.topoChipBorder};stroke-width:1}` +
    `.topo-chip.is-selected .topo-chip-bg{fill:${UI.surfaceTopoChipSelected};stroke:${UI.accent};stroke-width:1.6}` +
    '.topo-chip.is-offline{opacity:.55}' +
    `.topo-chip-name{fill:${UI.textStrong};font-weight:500;letter-spacing:.1px}` +
    `.topo-chip.is-offline .topo-chip-name{fill:${UI.textDim}}` +
    `.topo-chip-count{fill:${UI.textMuted};font-size:10px;font-family:${FONT.familyMono}}` +
    `text{font-family:${FONT.family}}`;
  clone.insertBefore(styleEl, clone.firstChild);
  var bg = document.createElementNS('http://www.w3.org/2000/svg', 'rect');
  bg.setAttribute('x', 0); bg.setAttribute('y', 0);
  bg.setAttribute('width', w); bg.setAttribute('height', h + bannerH);
  bg.setAttribute('fill', UI.bgDeep);
  clone.insertBefore(bg, styleEl.nextSibling);
  var data = new XMLSerializer().serializeToString(clone);
  var canvas = document.createElement('canvas');
  canvas.width = w*2; canvas.height = (h + bannerH)*2;
  var ctx = canvas.getContext('2d');
  var img = new Image();
  img.onload = function() {
    ctx.fillStyle = UI.bgDeep;
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    ctx.drawImage(img, 0, 0, canvas.width, canvas.height);
    var a = document.createElement('a');
    a.download = 'topology-' + (fr.state || 'unknown') + '-' +
      stamp.replace(/[-: ]/g, function(c) { return c === ' ' ? '-' : ''; }) + '.png';
    a.href = canvas.toDataURL();
    a.click();
    toast('PNG 已导出（' + stateLabel + '）', { source: 'export' });
  };
  img.onerror = function() { toast('PNG 导出失败：拓扑图渲染异常', { level: 'error', source: 'export' }); };
  try {
    img.src = 'data:image/svg+xml;base64,'+btoa(unescape(encodeURIComponent(data)));
  } catch (err) {
    toast('PNG 导出失败：' + (err && err.message), { level: 'error', source: 'export' });
  }
  _closeExportMenu(false);
}

function exportCSV() {
  try {
    var ts = (topoData.metrics||{}).topics||[];
    // F0-C4：单元格统一 escapeCsvCell（引号包裹 + 公式注入防护）；
    // 文件名带新鲜度状态，导出物不冒充实时（与 PNG 同口径）。
    var csv = 'topic,pub,del,drop,lat_us,freq,subs\n';
    ts.forEach(function(t) {
      csv += [t.topic||t.name, t.pub||0, t.del||0, t.drop||0, t.lat_us||0, t.freq||0, t.subs||0]
        .map(escapeCsvCell).join(',')+'\n';
    });
    var fr = _freshnessResult || {};
    var now = new Date();
    var pad2 = function(v) { return String(v).padStart(2, '0'); };
    var stamp = now.getFullYear() + pad2(now.getMonth() + 1) + pad2(now.getDate()) +
      '-' + pad2(now.getHours()) + pad2(now.getMinutes()) + pad2(now.getSeconds());
    var a = document.createElement('a');
    a.download = 'qos-' + safeClassToken(fr.state) + '-' + stamp + '.csv';
    a.href = 'data:text/csv;charset=utf-8,'+encodeURIComponent(csv);
    a.click();
    toast('CSV 已导出（' + ts.length + ' 个话题）', { source: 'export' });
  } catch (err) {
    toast('CSV 导出失败：' + (err && err.message), { level: 'error', source: 'export' });
  }
  _closeExportMenu(false);
}

/* Toast 统一入口：默认 info 只弹通知不进诊断条；warn 及以上
 * 同时进诊断条留痕。无 key = 一次性事件（到期自动转历史，
 * 不永久挂活跃 R1 M5）；带 key = 条件型，成功路径 resolve。
 * crit Toast 12s 收起、诊断条留痕。opts: {level, source,
 * detail, key, tone, diag, persistent, event, historyOnly} */
function toast(msg, opts) {
  opts = opts || {};
  var level = opts.level || 'info';
  reportDiagEvent({
    level: level,
    source: opts.source || 'app',
    message: String(msg == null ? '' : msg),
    detail: opts.detail || '',
    key: opts.key,
    tone: opts.tone,
    diag: opts.diag != null ? opts.diag : level !== 'info',
    // 未指定传 undefined（R6 工程）：不冒充显式 false 把已有
    // persistent 条件型条目洗成事件型到期转历史；带 key 未
    // 指定 event 同样保持原口径，无 key 才默认一次性事件。
    persistent: opts.persistent != null ? !!opts.persistent : undefined,
    event: opts.event != null ? !!opts.event
      : (opts.key ? undefined : true),
    historyOnly: opts.historyOnly != null ? !!opts.historyOnly : undefined,
  });
}

// ═══════════════════════════════════════════════════════════════
// F3 运维工作台 + 训练/运维模态框
// 安全口径：状态查询只读；启动训练/上线/回灌/评估/闭环/停止
// 全部先过确认门（confirmSpec 写清参数与副作用），校验不过不发
// 请求。模态框焦点管理：打开聚焦首字段、Tab 陷阱、Esc/遮罩/
// 关闭按钮三路关闭、关闭回焦触发元素。纯逻辑在 opsPerf.js。
// ═══════════════════════════════════════════════════════════════

var _trainJob = null, _opsJobs = null;
var _trainStatusError = '', _opsStatusError = '';
var _trainErrDetail = '', _opsErrDetail = '';
var _trainKnown = false, _opsKnown = false;
var _lastModels = [];
var _trainQueriedAt = null, _opsQueriedAt = null;
var _execUnknown = { train: false, ops: false }; // POST 结果未知，确认前禁重复提交
var _execUnknownSince = { train: 0, ops: 0 };    // 未知时刻（performance.now），旧 GET 快照不解除
var _execGuard = createInFlightGuard();
var _fetchInFlight = {};
var _statusSeq = { train: 0, ops: 0 };
var _pollFailures = { train: 0, ops: 0 };
var _operatePollTimer = null;
var _opsOverviewAt = 0;
var _modalCtx = {
  train: { overlayId: 'training-modal', trigger: null, pending: null, confirmTrigger: null },
  ops: { overlayId: 'ops-modal', trigger: null, pending: null, confirmTrigger: null },
};

function _focusables(root) {
  return Array.from(root.querySelectorAll(
    'button:not([disabled]), input:not([disabled]), select:not([disabled]), textarea:not([disabled]), summary, [tabindex="0"]'
  )).filter(function(el) { return el.offsetParent !== null || el === document.activeElement; });
}

function _setBackgroundInert(on) {
  ['sidebar', 'main'].forEach(function(id) {
    var el = document.getElementById(id);
    if (el && 'inert' in el) el.inert = !!on;
  });
}
function _openModal(kind, focusId) {
  var other = kind === 'train' ? 'ops' : 'train';
  var otherEl = document.getElementById(_modalCtx[other].overlayId);
  if (otherEl && otherEl.classList.contains('show')) {
    toast('请先关闭当前弹窗，再打开另一个（防跨弹窗串扰）');
    return;
  }
  var ctx = _modalCtx[kind];
  var overlay = document.getElementById(ctx.overlayId);
  if (!overlay) return;
  ctx.trigger = document.activeElement;
  overlay.classList.add('show');
  _setBackgroundInert(true);
  var body = overlay.querySelector('.modal-body');
  if (body && !body.getAttribute('data-scroll-init')) {
    body.setAttribute('data-scroll-init', '1');
    body.addEventListener('scroll', function() { _updateScrollHint(body); });
  }
  if (body) requestAnimationFrame(function() { _updateScrollHint(body); });
  var target = (focusId && document.getElementById(focusId)) || _focusables(overlay)[0];
  if (target) target.focus();
}

/* 滚动暗示近底阈值（px）：命名常量，不裸数值比较（shell 断点契约） */
var SCROLL_HINT_NEAR_BOTTOM_PX = 40;
function _updateScrollHint(body) {
  if (!body) return;
  // R5：暗示条在 modal-footer（滚动流外），不再 sticky 叠压字段
  var hint = (body.parentElement || body).querySelector('.scroll-hint');
  if (!hint) return;
  var more = body.scrollHeight - body.clientHeight - body.scrollTop > 40;
  hint.classList.toggle('show-hint', more);
}
function _closeModal(kind) {
  var ctx = _modalCtx[kind];
  var overlay = document.getElementById(ctx.overlayId);
  if (overlay) overlay.classList.remove('show');
  _setBackgroundInert(false);
  _hideConfirm(kind, false);
  if (ctx.trigger && document.contains(ctx.trigger)) ctx.trigger.focus();
  ctx.trigger = null;
}

function _modalKeydown(kind, e) {
  var ctx = _modalCtx[kind];
  var overlay = document.getElementById(ctx.overlayId);
  if (!overlay || !overlay.classList.contains('show')) return;
  var gate = document.getElementById(kind + '-confirm');
  var gateOpen = gate && !gate.hidden;
  if (e.key === 'Escape') {
    e.preventDefault();
    if (_execGuard.isBusy(kind)) { toast('操作执行中，暂不能关闭（防重复提交）'); return; }
    if (gateOpen) cancelConfirm(kind);
    else if (kind === 'train') closeTrainingModal();
    else closeOpsModal();
    return;
  }
  if (e.key !== 'Tab') return;
  var root = gateOpen ? gate : overlay;
  var items = _focusables(root);
  var idx = items.indexOf(document.activeElement);
  var next = nextFocusIndex(items.length, idx, e.shiftKey);
  if (next >= 0) { e.preventDefault(); items[next].focus(); }
}

var _modalDocInit = false;
function _initModals() {
  if (!_modalDocInit) {
    _modalDocInit = true;
    // document 级捕获：点击模态框空白后焦点落到 body，Esc/Tab 仍被陷阱接管
    document.addEventListener('keydown', function(e) {
      var kind = document.getElementById('training-modal').classList.contains('show') ? 'train'
        : (document.getElementById('ops-modal').classList.contains('show') ? 'ops' : null);
      if (kind && (e.key === 'Escape' || e.key === 'Tab')) {
        _modalKeydown(kind, e);
        e.stopPropagation();   // Esc 单分发：模态层已消费，不连带关详情/整页/接管
      }
    }, true);
    window.addEventListener('resize', function() { _refreshScrollHints(); });
    document.addEventListener('focusin', function(e) {
      var kind = document.getElementById('training-modal').classList.contains('show') ? 'train'
        : (document.getElementById('ops-modal').classList.contains('show') ? 'ops' : null);
      if (!kind) return;
      var overlay = document.getElementById(_modalCtx[kind].overlayId);
      var gate = document.getElementById(kind + '-confirm');
      if (gate && !gate.hidden && !gate.contains(e.target)) {
        // 确认门开着时焦点拉回门内（默认取消），不落回表单
        var cancel = document.getElementById(kind + '-confirm-cancel');
        if (cancel) cancel.focus();
        return;
      }
      if (overlay && !overlay.contains(e.target)) {
        var items = _focusables(overlay);
        if (items.length) items[0].focus();
      }
    }, true);
  }
  ['train', 'ops'].forEach(function(kind) {
    var overlay = document.getElementById(_modalCtx[kind].overlayId);
    if (!overlay || overlay.getAttribute('data-modal-init')) return;
    overlay.setAttribute('data-modal-init', '1');
    overlay.addEventListener('click', function(e) {
      if (e.target === overlay && !_execGuard.isBusy(kind)) {
        if (kind === 'train') closeTrainingModal(); else closeOpsModal();
      }
    });
  });
}

function _showConfirm(kind, action, values, execute) {
  var spec = confirmSpec(action, values);
  if (!spec) { toast('未知操作，已拒绝执行'); return; }
  var ctx = _modalCtx[kind];
  ctx.pending = { action: action, values: values, execute: execute };
  ctx.confirmTrigger = document.activeElement;
  var gate = document.getElementById(kind + '-confirm');
  document.getElementById(kind + '-confirm-title').textContent = spec.title;
  var ul = document.getElementById(kind + '-confirm-lines');
  ul.textContent = '';
  spec.lines.forEach(function(line) {
    var li = document.createElement('li');
    li.textContent = line;
    ul.appendChild(li);
  });
  document.getElementById(kind + '-confirm-ok').textContent = spec.confirmText;
  gate.hidden = false;
  gate.classList.add('show');
  // 危险操作默认聚焦「取消」，防回车误触执行
  document.getElementById(kind + '-confirm-cancel').focus();
}

function _hideConfirm(kind, refocus) {
  var gate = document.getElementById(kind + '-confirm');
  if (gate) { gate.hidden = true; gate.classList.remove('show'); }
  var ctx = _modalCtx[kind];
  ctx.pending = null;
  if (refocus && ctx.confirmTrigger && document.contains(ctx.confirmTrigger)) {
    ctx.confirmTrigger.focus();
  }
  ctx.confirmTrigger = null;
}

function cancelConfirm(kind) { _hideConfirm(kind, true); }

function _setModalBusy(kind, busy) {
  var overlay = document.getElementById(_modalCtx[kind].overlayId);
  if (!overlay) return;
  overlay.querySelectorAll('button, input, select, textarea').forEach(function(b) {
    if (b.classList.contains('modal-close')) return;
    if (busy) {
      if (!b.hasAttribute('data-was-disabled')) {
        b.setAttribute('data-was-disabled', b.disabled ? '1' : '');
      }
      b.disabled = true;
    }
    else if (b.hasAttribute('data-was-disabled')) {
      b.disabled = b.getAttribute('data-was-disabled') === '1';
      b.removeAttribute('data-was-disabled');
    }
  });
  overlay.setAttribute('aria-busy', busy ? 'true' : 'false');
}
async function _runGuarded(kind, fn) {
  if (!_execGuard.tryAcquire(kind)) { toast('操作执行中，请勿重复提交'); return false; }
  _setModalBusy(kind, true);
  try { await fn(); return true; }
  finally {
    _execGuard.release(kind); _setModalBusy(kind, false);
    if (kind === 'train' && document.getElementById('train-backend')) syncTrainingForm();
    _syncActionButtons();
  }
}
function acceptConfirm(kind) {
  var ctx = _modalCtx[kind];
  var pending = ctx.pending;
  if (!pending) return;
  if (_execGuard.isBusy(kind)) { toast('操作执行中，请勿重复提交'); return; }
  var trigger = ctx.confirmTrigger;
  _hideConfirm(kind, false);
  _runGuarded(kind, function() { return pending.execute(pending.values); })
    .then(function() {
      if (trigger && document.contains(trigger) && !trigger.disabled) trigger.focus();
      else {
        var overlay = document.getElementById(ctx.overlayId);
        var items = overlay ? _focusables(overlay) : [];
        if (items.length) items[0].focus();
      }
    });
}

function _showFormErrors(kind, errors) {
  var box = document.getElementById(kind + '-form-error');
  var ids = Object.keys(errors || {});
  ['train-backend', 'train-name', 'train-init', 'train-run-demo', 'train-epochs', 'train-hidden',
   'ops-bag-path', 'ops-eval-model', 'ops-eval-duration', 'ops-loop-backend',
   'ops-loop-collect', 'ops-loop-name'].forEach(function(id) {
    var el = document.getElementById(id);
    if (el) el.removeAttribute('aria-invalid');
  });
  if (!ids.length) { if (box) { box.hidden = true; box.textContent = ''; } return true; }
  ids.forEach(function(id) {
    var el = document.getElementById(id);
    if (el) el.setAttribute('aria-invalid', 'true');
  });
  if (box) {
    box.hidden = false;
    box.textContent = '请修正：' + ids.map(function(id) { return errors[id]; }).join('；');
  }
  var first = document.getElementById(ids[0]);
  if (first) first.focus();
  return false;
}

function _apiError(human, detail) {
  var e = new Error(human);
  e.human = human; e.detail = detail || human;
  return e;
}
/* 执行失败统一处置：POST 超时/断网标结果未知、强制刷新状态、
 * 刷新确认前禁用重复提交（_syncActionButtons 读 _execUnknown）。 */
function _handleExecError(kind, err, label, refreshFn) {
  if (err && err.unknownOutcome) {
    _execUnknown[kind] = true;
    _execUnknownSince[kind] = performance.now();
    _syncActionButtons();
    toast(label + '结果未知（可能已执行），正在刷新状态确认；确认前已禁用重复提交');
    if (refreshFn) refreshFn();
    return true;
  }
  return false;
}
function _fetchJson(url, opts) {
  opts = opts || {};
  var method = (opts.method || 'GET').toUpperCase();
  var key = method + ' ' + url;
  // 同接口 GET 在途去重，防乱序覆盖；但未知态确认刷新必须晚于
  // POST 失败时刻：opts.freshAfter 之前的在途旧快照不去重、强制新发。
  if (method === 'GET' && _fetchInFlight[key] &&
      !(opts.freshAfter && _fetchInFlight[key].startedAt <= opts.freshAfter)) {
    return _fetchInFlight[key].promise;
  }
  var startedAt = performance.now();
  var promise = (async function() {
    var ctrl = (typeof AbortController !== 'undefined') ? new AbortController() : null;
    var timer = ctrl ? setTimeout(function() { ctrl.abort(); }, opts.timeoutMs || (method === 'POST' ? 30000 : 8000)) : null;
    try {
      var fetchOpts = Object.assign({}, opts);
      delete fetchOpts.timeoutMs;
      delete fetchOpts.freshAfter;
      if (ctrl) fetchOpts.signal = ctrl.signal;
      var r = await fetch(url, fetchOpts);
      var text = await r.text();
      var decoded = decodeJsonResponse(r.status, r.ok, text);
      if (!decoded.ok) {
        var de = _apiError(decoded.human, decoded.detail);
        de.status = decoded.status; de.kind = decoded.kind; de.data = decoded.data;
        // POST 5xx/非 JSON/网关 502/503/504：可能已执行，标结果未知
        de.unknownOutcome = isUnknownOutcome(method, decoded);
        throw de;
      }
      return decoded.data;
    } catch (err) {
      if (err && err.human) throw err;
      var isTimeout = !!(err && err.name === 'AbortError');
      var raw = isTimeout ? '请求超时（AbortError）'
        : (err && err.message ? err.message : '接口离线');
      var wrapped = _apiError(humanizeApiError(raw), raw);
      wrapped.isTimeout = isTimeout;
      wrapped.unknownOutcome = isUnknownOutcome(method, {
        timeout: isTimeout,
        network: /failed to fetch|network|load failed/i.test(raw),
        status: err && err.status, kind: err && err.kind,
      });
      throw wrapped;
    } finally {
      if (timer) clearTimeout(timer);
      if (method === 'GET' && _fetchInFlight[key] &&
          _fetchInFlight[key].promise === promise) delete _fetchInFlight[key];
    }
  })();
  promise._startedAt = startedAt;
  if (method === 'GET') _fetchInFlight[key] = { promise: promise, startedAt: startedAt };
  return promise;
}
/* 执行守卫（handler 层，不只靠按钮 disabled）：返回拒绝原因或 ''。
 * kind=train/ops；needKnown=false 仅 bag_info 查询类分级放行，
 * 但结果未知时一律禁。 */
function _execBlocked(kind, needKnown) {
  if (_execUnknown[kind]) return '上次操作结果未知，已禁用重复提交；先刷新状态确认';
  if (needKnown !== false) {
    if (kind === 'train' && !_trainKnown) return '训练状态未知，已禁用；先刷新状态确认';
    if (kind === 'ops' && !_opsKnown) return '运维状态未知，已禁用；先刷新状态确认';
  }
  return '';
}

function copyLog(id) {
  var el = document.getElementById(id);
  if (!el) return;
  var text = el.textContent || '';
  function done() { toast('日志已复制'); }
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(text).then(done, function() { _selectLog(el); });
  } else {
    _selectLog(el);
  }
}
function _selectLog(el) {
  el.focus();
  try {
    var range = document.createRange();
    range.selectNodeContents(el);
    var sel = window.getSelection();
    sel.removeAllRanges(); sel.addRange(range);
    toast('已选中日志，可手动复制');
  } catch (e) { toast('复制失败，请手动选择日志'); }
}

/* ── 运维工作台总览（只读真实状态，无数据明示空态）── */
function _opsRow(k, v, tone) {
  var row = document.createElement('div'); row.className = 'ops-row';
  var ks = document.createElement('span'); ks.className = 'k'; ks.textContent = k; ks.title = k;
  var vs = document.createElement('span'); vs.className = 'v' + (tone ? ' tone-' + tone : '');
  vs.textContent = v;
  row.appendChild(ks); row.appendChild(vs);
  return row;
}
function _opsEmpty(text) {
  var d = document.createElement('div'); d.className = 'ops-empty'; d.textContent = text;
  return d;
}

function _setErrDetail(kind, detail) {
  var box = document.getElementById(kind + '-err-detail');
  var txt = document.getElementById(kind + '-err-detail-text');
  if (box) box.hidden = !detail;
  if (txt) txt.textContent = detail || '';
}
function _setTileStatus(id, text, tone) {
  var el = document.getElementById(id);
  if (el) { el.textContent = text; el.className = 'ops-tile-status tone-' + (tone || 'idle'); }
}
function _setModalState(id, text, tone) {
  var el = document.getElementById(id);
  if (el) { el.textContent = text; el.className = 'modal-state tone-' + (tone || 'idle'); }
}
function _refreshScrollHints() {
  document.querySelectorAll('.modal-overlay.show .modal-body').forEach(_updateScrollHint);
}
function _logSet(el, text, isEmpty) {
  if (!el) return;
  var nearBottom = el.scrollHeight - el.scrollTop - el.clientHeight < SCROLL_HINT_NEAR_BOTTOM_PX;
  if (el.textContent !== text) el.textContent = text;
  el.classList.toggle('is-empty', !!isEmpty);
  if (nearBottom && !isEmpty) el.scrollTop = el.scrollHeight;
}
function _syncActionButtons() {
  function setBtn(id, disabled, reason) {
    var b = document.getElementById(id);
    if (!b) return;
    if (_execGuard.isBusy('train') || _execGuard.isBusy('ops')) return; // busy 期间由 _setModalBusy 管
    b.disabled = !!disabled;
    b.title = disabled && reason ? reason : '';
  }
  var trainRunning = !!(_trainJob && _trainJob.running);
  setBtn('train-start-btn', !_trainKnown || trainRunning || _execUnknown.train,
    _execUnknown.train ? '上次提交结果未知，刷新确认状态前禁用重复提交'
      : (!_trainKnown ? '训练状态未知，已禁用开始训练（先刷新状态）' : '训练运行中，不能重复启动'));
  // R6 侧栏「开始训练」与模态框开始按钮同口径同步外观/禁用态：
  // 状态未知/查询失败/运行中/结果未知时去饱和禁用，不亮蓝误导
  // （入口仍可从运维瓷砖打开控制台，侧栏刷新钮不受影响）。
  setBtn('sidebar-train-btn', !_trainKnown || trainRunning || _execUnknown.train,
    _execUnknown.train ? '上次提交结果未知，刷新确认状态前禁用开始训练'
      : (!_trainKnown ? '训练状态未知/查询失败，已禁用开始训练（先点右侧刷新确认）' : '训练运行中，不能重复启动'));
  var hint = document.getElementById('train-hint');
  if (hint) hint.textContent = _execUnknown.train
    ? '上次提交结果未知：已禁用重复提交，点「刷新状态」确认后再操作。'
    : (!_trainKnown
    ? '训练状态未知：开始训练已禁用，先点「刷新状态」确认。'
    : (trainRunning ? '训练运行中：不能重复启动；无停止端点。'
      : '状态与日志只读拉取，不会启动任何任务。'));
  var bag = _opsJobs && _opsJobs.bag_replay, learn = _opsJobs && _opsJobs.learning_loop;
  var bagRun = !!(bag && bag.running), learnRun = !!(learn && learn.running);
  setBtn('ops-bag-start-btn', !_opsKnown || bagRun || _execUnknown.ops,
    _execUnknown.ops ? '上次提交结果未知，刷新确认前禁用重复提交' : (!_opsKnown ? '运维状态未知，已禁用回灌' : 'Bag 回灌运行中，不能重复启动'));
  setBtn('ops-bag-stop-btn', !_opsKnown || !bagRun || _execUnknown.ops,
    _execUnknown.ops ? '上次操作结果未知，刷新确认前禁用停止' : (!_opsKnown ? '运维状态未知' : 'Bag 回灌未运行，无需停止'));
  setBtn('ops-bag-info-btn', _execUnknown.ops,
    '上次操作结果未知，刷新确认前禁用查询 Bag 信息');
  setBtn('ops-eval-start-btn', !_opsKnown || learnRun || _execUnknown.ops,
    _execUnknown.ops ? '上次提交结果未知，刷新确认前禁用重复提交' : (!_opsKnown ? '运维状态未知，已禁用评估' : '学习任务运行中，不能重复启动评估'));
  setBtn('ops-loop-start-btn', !_opsKnown || learnRun || _execUnknown.ops,
    _execUnknown.ops ? '上次提交结果未知，刷新确认前禁用重复提交' : (!_opsKnown ? '运维状态未知，已禁用学习闭环' : '学习闭环运行中，不能重复启动'));
  setBtn('ops-loop-stop-btn', !_opsKnown || !learnRun || _execUnknown.ops,
    _execUnknown.ops ? '上次操作结果未知，刷新确认前禁用停止' : (!_opsKnown ? '运维状态未知' : '学习任务未运行，无需停止'));
  // 模型上线动态按钮同样受状态未知/结果未知约束
  document.querySelectorAll('.promote-btn').forEach(function(b) {
    if (_execGuard.isBusy('train')) return;
    var dis = !_trainKnown || _execUnknown.train;
    b.disabled = dis;
    b.title = dis ? (_execUnknown.train
      ? '上次操作结果未知，刷新确认前禁用上线' : '训练状态未知，已禁用上线；先刷新状态') : '';
  });
}
function _startOperatePolling() {
  if (_operatePollTimer) return;
  _operatePollTimer = setInterval(function() {
    if (workspaceMode === 'operate') refreshOpsOverview();
  }, 10000);
}
function _stopOperatePolling() {
  if (_operatePollTimer) { clearInterval(_operatePollTimer); _operatePollTimer = null; }
}
function _fmtClock(d) {
  return d ? d.toLocaleTimeString('zh-CN', { hour12: false }) : '尚未查询';
}
/* 面板重建保展开与焦点：签名不变跳过重建；变化时恢复 details
 * 展开态与 summary 焦点，不被 800ms 节流渲染打断。 */
function _rebuildSection(el, sig, build) {
  if (!el) return;
  if (el.getAttribute('data-sig') === sig) return;
  var det = el.querySelector('details.err-detail');
  var wasOpen = !!(det && det.open);
  var focusSummary = !!(det && document.activeElement === det.querySelector('summary'));
  el.textContent = '';
  try {
    build(el);
  } catch (err) {
    // 构建异常明示且不推进签名：下轮渲染重试，不抛错断轮询
    el.textContent = '';
    el.appendChild(_opsEmpty('面板渲染异常：' + (err && err.message ? err.message : err) +
      '（数据形状可能异常，已保留轮询重试）'));
    return;
  }
  el.setAttribute('data-sig', sig); // build 成功后才推进签名
  var det2 = el.querySelector('details.err-detail');
  if (det2 && wasOpen) det2.open = true;
  if (det2 && focusSummary) det2.querySelector('summary').focus();
}
function renderOpsOverview(force) {
  var now = performance.now();
  if (!force && now - _opsOverviewAt < 800) return;
  _opsOverviewAt = now;
  var nodesRaw = Array.isArray(topoData.nodes) ? topoData.nodes : [];
  var badNodes = 0;
  var nodes = nodesRaw.filter(function(n) {
    var okNode = n && typeof n === 'object' && !Array.isArray(n);
    if (!okNode) badNodes += 1;
    return okNode;
  }).map(function(n) {
    return {
      name: typeof n.name === 'string' && n.name ? n.name : '?',
      alive: n.alive === true ? true : (n.alive === false ? false : null),
      pid: numOrNull(n.pid),
    };
  });
  var metrics = (topoData.metrics && typeof topoData.metrics === 'object') ? topoData.metrics : {};
  var topicsRaw = Array.isArray(metrics.topics) ? metrics.topics : [];
  var badTopics = 0;
  var topics = topicsRaw.filter(function(t) {
    var okT = t && typeof t === 'object' && !Array.isArray(t);
    if (!okT) badTopics += 1;
    return okT;
  }).map(function(t) {
    var freq = numOrNull(t.freq), drop = numOrNull(t.drop), pub = numOrNull(t.pub);
    if (freq === null || drop === null || pub === null) badTopics += 1;
    return { topic: typeof t.topic === 'string' && t.topic ? t.topic : '?',
             freq: freq, drop: drop, pub: pub };
  });
  var sm = (metrics.sysmon && typeof metrics.sysmon === 'object' &&
    !Array.isArray(metrics.sysmon)) ? metrics.sysmon : null;
  var smIssues = sm ? sysmonIssues(sm) : [];
  var alive = nodes.filter(function(n) { return n.alive === true; }).length;
  var unknownAlive = nodes.filter(function(n) { return n.alive !== true && n.alive !== false; }).length;
  var drops = topics.reduce(function(a, t) { return a + (t.drop || 0); }, 0);
  var pubs = topics.reduce(function(a, t) { return a + (t.pub || 0); }, 0);
  // 数值异常话题不计入丢包率分母冒充 0（badTopics 面板明示）
  var dr = dropRatePct(drops, pubs);
  setText('ops-stat-nodes', nodes.length
    ? '存活 ' + alive + '/' + nodes.length + (unknownAlive ? ' · 未知 ' + unknownAlive : '') : '节点 —');
  setText('ops-stat-topics', topics.length
    ? '话题 ' + topics.length + ' · 丢包 ' + (dr === null ? '—' : dr.toFixed(1) + '%') : '话题 —');
  var sysEl = document.getElementById('ops-stat-sys');
  if (sysEl) {
    sysEl.className = 'ops-stat-val';
    sysEl.textContent = '';
    if (!sm) sysEl.textContent = '系统 —';
    else {
      // 只染负载段：CPU/内存中性，负载按核数阈值上色
      var lt = loadTone(numOrNull(sm.load1) || 0, numOrNull(sm.cpu_count) || 1);
      var fp0 = function(v) { var n = numOrNull(v); return n === null ? '—' : n.toFixed(0); };
      sysEl.appendChild(document.createTextNode(
        'CPU ' + fp0(sm.cpu_total_pct) + '% · 内存 ' + fp0(sm.mem_used_pct) + '% · '));
      var loadSpan = document.createElement('span');
      loadSpan.className = 'tone-' + lt;
      loadSpan.textContent = '负载 ' + (numOrNull(sm.load1) === null ? '—' : sm.load1.toFixed(2)) +
        '/' + (numOrNull(sm.cpu_count) === null ? '?' : sm.cpu_count) + '核' +
        (smIssues.length ? ' · 字段异常 ' + smIssues.length : '');
      sysEl.appendChild(loadSpan);
      sysEl.title = '负载按核数判定：负载/核数 ≥1.2 过载、≥0.7 偏高；仅负载段上色';
    }
  }
  var running = 0;
  if (_trainJob && _trainJob.running) running += 1;
  if (_opsJobs) {
    if (_opsJobs.bag_replay && _opsJobs.bag_replay.running) running += 1;
    if (_opsJobs.learning_loop && _opsJobs.learning_loop.running) running += 1;
  }
  setText('ops-stat-jobs', (_trainStatusError || _opsStatusError || !_trainKnown || !_opsKnown)
    ? '运行中 —' : '运行中 ' + running);
  var upd = document.getElementById('ops-job-updated');
  if (upd) upd.textContent = '训练 ' + _fmtClock(_trainQueriedAt) + ' · 运维 ' + _fmtClock(_opsQueriedAt);

  var bag = _opsJobs ? _opsJobs.bag_replay : null;
  var learn = _opsJobs ? _opsJobs.learning_loop : null;
  // 故障短报收敛：本页详情只在任务面板一处（行+可展开原始报错）；
  // 瓷砖只留「— 见任务状态」，最近输出逐任务极短标注。
  var jobSig = JSON.stringify([_trainStatusError, _opsStatusError,
    _trainJob, bag, learn, _trainErrDetail, _opsErrDetail,
    _fmtClock(_trainQueriedAt), _fmtClock(_opsQueriedAt),
    _execUnknown.train, _execUnknown.ops, _perfState()]);
  _rebuildSection(document.getElementById('ops-job-rows'), jobSig, function(jobRows) {
    if (_trainStatusError && _opsStatusError) {
      jobRows.appendChild(_opsRow('任务状态', '查询失败', 'crit'));
    } else {
      var ts = _trainStatusError ? { label: '查询失败', tone: 'crit' } : jobStatus(_trainJob);
      jobRows.appendChild(_opsRow('训练' + (_trainJob && _trainJob.model_name ? ' · ' + _trainJob.model_name : ''),
        ts.label, ts.tone));
      var bs = _opsStatusError ? { label: '查询失败', tone: 'crit' } : jobStatus(bag);
      var ls = _opsStatusError ? { label: '查询失败', tone: 'crit' } : jobStatus(learn);
      jobRows.appendChild(_opsRow('Bag 回灌', bs.label, bs.tone));
      jobRows.appendChild(_opsRow('学习闭环', ls.label, ls.tone));
    }
    if (_trainStatusError || _opsStatusError) {
      var det = document.createElement('details'); det.className = 'err-detail';
      var sum = document.createElement('summary');
      sum.textContent = '查询失败详情（原始报错）';
      var pre = document.createElement('pre');
      pre.textContent = [_trainErrDetail, _opsErrDetail].filter(Boolean).join('\n');
      det.appendChild(sum); det.appendChild(pre);
      jobRows.appendChild(det);
    }
    if (!_trainJob && !_opsJobs && !_trainStatusError && !_opsStatusError) {
      jobRows.appendChild(_opsEmpty('尚未查询任务状态，点右上角刷新（只读）。'));
    }
    jobRows.appendChild(_opsRow('训练查询', _fmtClock(_trainQueriedAt), 'idle'));
    jobRows.appendChild(_opsRow('运维查询', _fmtClock(_opsQueriedAt), 'idle'));
    var unknownKinds = [];
    if (_execUnknown.train) unknownKinds.push('训练');
    if (_execUnknown.ops) unknownKinds.push('运维');
    jobRows.appendChild(_opsRow('提交保护', unknownKinds.length
      ? unknownKinds.join('、') + '上次操作结果未知，相关按钮已禁用，刷新确认后恢复'
      : '无结果未知操作；状态未知时启动/上线/停止自动禁用', unknownKinds.length ? 'warn' : 'idle'));
    jobRows.appendChild(_opsRow('数据状态', _perfState() === 'live' ? '实时' : '最后已知值（' +
      ({stale:'数据陈旧',disconnected:'连接断开',unknown:'校验中',demo:'演示数据'}[_perfState()] || _perfState()) + '）',
      _perfState() === 'live' ? 'ok' : 'warn'));
    var foot = document.createElement('div'); foot.className = 'ops-panel-foot';
    foot.textContent = '只读查询，不启动任务；执行入口在上方瓷砖弹窗（均有确认门）。';
    jobRows.appendChild(foot);
  });

  var nodeSig = JSON.stringify([_perfState(), badNodes, nodes.map(function(n) {
    return [n.name, n.alive, n.pid]; })]);
  _rebuildSection(document.getElementById('ops-node-summary'), nodeSig, function(nodeBox) {
    if (!nodes.length) {
      nodeBox.appendChild(_opsEmpty('等待拓扑数据：仿真未运行或链路未连接时无节点上报。'));
      return;
    }
    var offline = nodes.filter(function(n) { return n.alive === false; });
    // 存活行不染红（红只给离线）：非 live 存活灰/琥珀降级，离线单独红
    nodeBox.appendChild(_opsRow('存活', alive + ' / ' + nodes.length, _perfState() === 'live' ? 'ok' : 'warn'));
    if (unknownAlive) nodeBox.appendChild(_opsRow('存活未知', unknownAlive + ' 个（后端未报 alive）', 'warn'));
    nodeBox.appendChild(_opsRow('离线', offline.length
      ? offline.slice(0, 4).map(function(n) { return n.name || '?'; }).join('、') + (offline.length > 4 ? ' 等 ' + offline.length + ' 个' : '')
      : '无', offline.length ? 'crit' : (_perfState() === 'live' ? 'ok' : 'warn')));
    // Map 分组：节点名前缀 __proto__/constructor 不污染原型
    var groups = new Map();
    nodes.forEach(function(n) {
      var g = String(n.name || '?').split(/[_\-/]/)[0] || '?';
      if (!groups.has(g)) groups.set(g, { total: 0, alive: 0 });
      var gv = groups.get(g);
      gv.total += 1; if (n.alive === true) gv.alive += 1;
    });
    var grow = document.createElement('div'); grow.className = 'ops-group-row';
    Array.from(groups.keys()).sort().forEach(function(g) {
      var sp = document.createElement('span');
      var b = document.createElement('b'); b.textContent = g;
      sp.appendChild(b);
      sp.appendChild(document.createTextNode(' ' + groups.get(g).alive + '/' + groups.get(g).total));
      grow.appendChild(sp);
    });
    if (badNodes) nodeBox.appendChild(_opsRow('异常条目', badNodes + ' 条节点数据形状异常已丢弃', 'warn'));
    nodeBox.appendChild(grow);
    var chips = document.createElement('div'); chips.className = 'ops-node-chips';
    nodes.forEach(function(n) {
      var chip = document.createElement('span');
      chip.className = 'ops-node-chip' + (n.alive === false ? ' is-off'
        : (n.alive !== true ? ' is-unknown' : ' is-alive'));
      chip.textContent = (n.alive === false ? '○ ' : (n.alive !== true ? '? ' : '● ')) + (n.name || '?');
      chip.title = (n.name || '?') + (n.pid ? ' · PID ' + n.pid : '') +
        (_perfState() === 'live' ? '' : ' · 最后已知状态');
      chips.appendChild(chip);
    });
    nodeBox.appendChild(chips);
    nodeBox.appendChild(_opsRow('数据状态', _perfState() === 'live' ? '实时' : '最后已知值（' + ({stale:'数据陈旧',disconnected:'连接断开',unknown:'校验中',demo:'演示数据'}[_perfState()] || _perfState()) + '）',
      _perfState() === 'live' ? 'ok' : 'warn'));
    var nfoot = document.createElement('div'); nfoot.className = 'ops-panel-foot';
    nfoot.textContent = '● 存活（非实时灰/琥珀降级）· ○ 离线（始终红色）· ? 存活未知。';
    nodeBox.appendChild(nfoot);
  });

  var topicSig = JSON.stringify([badTopics, topics.map(function(t) {
    return [t.topic, t.freq === null ? null : Math.round(t.freq * 10), t.drop, t.pub]; })]);
  _rebuildSection(document.getElementById('ops-topic-summary'), topicSig, function(topicBox) {
    if (!topics.length) {
      topicBox.appendChild(_opsEmpty('等待话题数据：仿真未运行或链路未连接时无话题上报。'));
      return;
    }
    topics.slice().sort(function(a, b) { return (b.freq || 0) - (a.freq || 0); }).slice(0, 8)
      .forEach(function(t) {
        var tr = (t.drop === null || t.pub === null) ? null : dropRatePct(t.drop, t.pub);
        topicBox.appendChild(_opsRow(String(t.topic || '?'),
          (t.freq === null ? '— Hz' : t.freq.toFixed(1) + ' Hz') +
          ' · 丢 ' + (t.drop === null ? '—' : t.drop) +
          (tr !== null && tr > 0 ? '（' + tr.toFixed(1) + '%）' : ''),
          t.drop > 0 ? 'warn' : ''));
      });
    if (badTopics) topicBox.appendChild(_opsRow('异常条目', badTopics + ' 条话题数值异常，显 — 不计 0', 'warn'));
    if (topics.length > 8) {
      topicBox.appendChild(_opsEmpty('其余 ' + (topics.length - 8) + ' 个话题频率更低，见「分析」话题 QoS。'));
    }
    topicBox.appendChild(_opsRow('总丢包率',
      dr === null ? '—' : dr.toFixed(2) + '%（丢 ' + drops + ' / 发 ' + pubs + '）',
      dr > 1 ? 'warn' : ''));
  });

  // 最近输出逐任务分别报：已知空闲不说未知，失败/未查/陈旧分开标注
  function recentRow(label, job, known, err, queriedAt) {
    if (err) return [label, '查询失败（详情见任务状态）', 'idle'];
    if (!known || !job) return [label, '尚未查询', 'idle'];
    var tail = Array.isArray(job.log_tail)
      ? job.log_tail.filter(function(l) { return typeof l === 'string'; }) : [];
    var last = tail.length ? tail[tail.length - 1] : '';
    if (last) {
      return [label, last + (job.running ? '' :
        '（任务未运行，最后输出 · 查询于 ' + _fmtClock(queriedAt) + '）'), ''];
    }
    return [label, job.running ? '运行中，暂无输出' : '空闲，无输出', 'idle'];
  }
  var recentRows = [
    recentRow('训练', _trainJob, _trainKnown, _trainStatusError, _trainQueriedAt),
    recentRow('Bag 回灌', bag, _opsKnown, _opsStatusError, _opsQueriedAt),
    recentRow('学习闭环', learn, _opsKnown, _opsStatusError, _opsQueriedAt),
  ];
  _rebuildSection(document.getElementById('ops-recent-output'),
    JSON.stringify(recentRows), function(recent) {
      recentRows.forEach(function(l) { recent.appendChild(_opsRow(l[0], l[1], l[2])); });
    });
}

function refreshOpsOverview() {
  refreshTrainingStatus();
  refreshOpsStatus();
}

/* ── 训练控制台 ── */
function defaultTrainName() {
  var b = document.getElementById('train-backend').value || 'torch';
  var d = new Date();
  var pad = function(n) { return String(n).padStart(2, '0'); };
  return 'e2e_' + b + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
    '_' + pad(d.getHours()) + pad(d.getMinutes()) + pad(d.getSeconds());
}

function openTrainingModal() {
  _initModals();
  if (!document.getElementById('train-name').value) {
    document.getElementById('train-name').value = defaultTrainName();
  }
  _showFormErrors('train', {});
  _openModal('train', 'train-backend');
  _pollFailures.train = 0;
  refreshTrainingStatus();
  _scheduleTrainPoll();
}

function closeTrainingModal() {
  _closeModal('train');
  if (trainingPollTimer) { clearTimeout(trainingPollTimer); trainingPollTimer = null; }
}
function _trainModalOpen() {
  var el = document.getElementById('training-modal');
  return !!(el && el.classList.contains('show'));
}
function _scheduleTrainPoll() {
  if (trainingPollTimer) clearTimeout(trainingPollTimer);
  if (!_trainModalOpen()) { trainingPollTimer = null; return; }
  if (shouldStopPolling(_pollFailures.train)) {
    trainingPollTimer = null;
    var hint = document.getElementById('train-hint');
    if (hint) hint.textContent = '自动刷新已停止（连续查询失败），点「刷新状态」重试。';
    return;
  }
  trainingPollTimer = setTimeout(function() {
    trainingPollTimer = null;
    if (!_trainModalOpen()) return;
    refreshTrainingStatus().then(_scheduleTrainPoll);
  }, pollDelayMs(_pollFailures.train, 2000));
}
function _opsModalOpen() {
  var el = document.getElementById('ops-modal');
  return !!(el && el.classList.contains('show'));
}
function _scheduleOpsPoll() {
  if (opsPollTimer) clearTimeout(opsPollTimer);
  if (!_opsModalOpen()) { opsPollTimer = null; return; }
  if (shouldStopPolling(_pollFailures.ops)) { opsPollTimer = null; return; }
  opsPollTimer = setTimeout(function() {
    opsPollTimer = null;
    if (!_opsModalOpen()) return;
    refreshOpsStatus().then(_scheduleOpsPoll);
  }, pollDelayMs(_pollFailures.ops, 2000));
}

function syncTrainingForm() {
  var backend = document.getElementById('train-backend').value;
  document.getElementById('train-init').disabled = (backend !== 'torch');
  // 不覆盖用户输入：仅当名称为空或仍是自动生成式样时才刷新
  var nameEl = document.getElementById('train-name');
  if (!nameEl.value || /^e2e_(torch|tiny)_\d{8}_\d{6}$/.test(nameEl.value)) {
    nameEl.value = defaultTrainName();
  }
}

async function refreshTrainingStatus(forceFresh) {
  var seq = ++_statusSeq.train;
  var sinceAtCall = _execUnknownSince.train;
  try {
    // forceFresh（R7 rejected 后）：不复用 POST 前发出的在途旧快照
    var req = _fetchJson(serverUrl + '/api/training/status',
      _execUnknown.train ? { freshAfter: sinceAtCall, timeoutMs: 5000 }
        : (forceFresh ? { freshAfter: performance.now(), timeoutMs: 5000 } : { timeoutMs: 5000 }));
    var reqStartedAt = req._startedAt || performance.now();
    var d = await req;
    if (seq !== _statusSeq.train) return;
    var shape = assertTrainingStatus(d);
    if (!shape.ok) throw _apiError(shape.human, shape.detail);
    _trainStatusError = ''; _trainErrDetail = ''; _trainKnown = true; _trainQueriedAt = new Date();
    // 只有晚于 POST 失败时刻发出的确认请求才能解除未知态
    if (_execUnknown.train && reqStartedAt > _execUnknownSince.train) {
      _execUnknown.train = false; toast('已刷新确认训练状态，可继续操作');
    }
    _pollFailures.train = 0;
    
    _setErrDetail('train', '');
    resolveDiag('training-status', '训练接口恢复');
    renderTrainingStatus({ job: shape.job, models: shape.models });
    if (_trainModalOpen() && !trainingPollTimer) _scheduleTrainPoll();
  } catch (err) {
    if (seq !== _statusSeq.train) return;
    _trainKnown = false; _trainQueriedAt = new Date();
    _pollFailures.train += 1;
    
    _trainStatusError = '训练状态查询失败：' + (err.human || humanizeApiError(err.message));
    _trainErrDetail = err.detail || err.message || '';
    var st = document.getElementById('train-status');
    if (st) { st.textContent = '查询失败'; st.className = 'value tone-crit'; }
    _setModalState('train-modal-state', '训练：状态查询失败 · 任务模型：未知', 'crit');
    _setTileStatus('ops-tile-training', '— 见任务状态', 'idle');
    _setErrDetail('train', _trainErrDetail);
    var models = document.getElementById('train-models');
    if (models && !models.querySelector('.model-row')) {
      models.textContent = '';
      models.appendChild(_opsEmpty('模型列表不可用（状态查询失败，详情见上方）。'));
    }
    /* diag：离线诊断条留痕（toast 不刷屏，轮询失败同集不计数） */
    reportDiagEvent({ level: 'warn', source: 'training', key: 'training-status',
      message: '训练状态接口离线', detail: err && err.message,
      toast: false, persistent: true });
    setText('ops-tile-train-state', '离线');
    var _tileTrain = document.getElementById('ops-tile-train-state');
    if (_tileTrain) _tileTrain.style.color = UI.danger;
    setText('ops-tile-train-log', '训练接口离线，暂无最近记录');
    _syncActionButtons();
    renderOpsOverview(true);
    _syncOpsOverview();
  }
}

function renderTrainingStatus(d) {
  var job = (d && d.job && typeof d.job === 'object' && !Array.isArray(d.job)) ? d.job : {};
  // models 缺失（null）时保留已有列表，启动成功不清模型列表；
  // 渲染前再过形状过滤，坏元素不进列表/下拉
  var models = (d && Array.isArray(d.models))
    ? d.models.filter(function(m) {
        return m && typeof m === 'object' && typeof m.name === 'string' && m.name;
      })
    : _lastModels;
  _lastModels = models;
  _trainJob = job;
  var st = document.getElementById('train-status'), modelEl = document.getElementById('train-model');
  var js = jobStatus(job);
  /* shell 瓷砖速览与侧栏同源同步（真实状态，无记录诚实空态） */
  if (st) {
    setText('ops-tile-train-state', st.textContent);
    var tileTrainState = document.getElementById('ops-tile-train-state');
    if (tileTrainState) tileTrainState.className = 'value tone-' + js.tone;
  }
  var tileModel = document.getElementById('ops-tile-train-model');
  if (tileModel) { tileModel.textContent = job.model_name || '—'; tileModel.title = tileModel.textContent; }
  var recentModels = models.slice().sort(function(a, b) { return (b.mtime || 0) - (a.mtime || 0); })
    .slice(0, 3).map(function(m) { return m.name; }).filter(Boolean);
  var rmEl = document.getElementById('ops-tile-recent-models');
  if (rmEl) { rmEl.textContent = recentModels.length ? recentModels.join(' · ') : '暂无模型产物'; rmEl.title = rmEl.textContent; }
  var logLines = (Array.isArray(job.log_tail) ? job.log_tail : [])
    .filter(function(x) { return typeof x === 'string' && x.trim(); });
  var tlEl = document.getElementById('ops-tile-train-log');
  if (tlEl) { tlEl.textContent = logLines.length ? logLines[logLines.length - 1] : '暂无训练记录'; tlEl.title = tlEl.textContent; }
  _syncOpsOverview();
  if (st) { st.textContent = js.label; st.className = 'value tone-' + js.tone; }
  if (modelEl) modelEl.textContent = job.model_name || '—';
  // 标题口径写清：这里是「当前任务模型」，不是模型列表有无
  _setModalState('train-modal-state',
    '训练：' + js.label + ' · 任务模型：' + (job.model_name || '无'), js.tone);
  _setTileStatus('ops-tile-training',
    js.label + (job.model_name ? ' · 任务模型 ' + job.model_name : ' · 暂无训练任务'), js.tone);
  var log = (Array.isArray(job.log_tail)
    ? job.log_tail.filter(function(l) { return typeof l === 'string'; }) : []).join('\n');
  _logSet(document.getElementById('train-log'),
    log || (job.running ? '训练运行中，暂无日志输出。' : '暂无训练任务。开始训练前会先过确认门。'),
    !log);
  // 模型列表/下拉签名不变不重建，轮询不打断焦点
  var modelSig = JSON.stringify(models.map(function(m) {
    return [m.name, m.backend, m.mtime, m.promotable ? 1 : 0,
      m.sample_count, m.metrics || null];
  }));
  if (modelSig !== renderTrainingStatus._modelSig) {
    renderTrainingStatus._modelSig = modelSig;
    renderModelList(models);
    var init = document.getElementById('train-init');
    if (init) {
      var cur = init.value;
      init.textContent = '';
      var none = document.createElement('option');
      none.value = ''; none.textContent = '无 (从头训练)';
      init.appendChild(none);
      models.filter(function(m) { return m.backend === 'torch'; }).forEach(function(m) {
        var opt = document.createElement('option');
        opt.value = String(m.name || '');
        opt.textContent = String(m.name || '');
        init.appendChild(opt);
      });
      if (cur && !Array.from(init.options).some(function(o) { return o.value === cur; })) {
        // 原选初始化模型已消失：明示保留为禁用项，校验会拒绝，不静默换值
        var gone = document.createElement('option');
        gone.value = cur;
        gone.textContent = cur + '（已消失，请重选）';
        gone.disabled = true;
        init.appendChild(gone);
        init.value = cur;
        init.title = '原选初始化模型「' + cur + '」已不在模型列表中，请重选';
      } else {
        init.value = cur;
        init.title = '';
      }
    }
  }
  _syncActionButtons();
  renderOpsOverview(true);
  _refreshScrollHints();
}

function _fmtModelMtime(mtime) {
  if (typeof mtime !== 'number' || !isFinite(mtime) || mtime <= 0) return '';
  var diffS = Math.floor(Date.now() / 1000 - mtime);
  if (diffS < 60) return '刚刚';
  if (diffS < 3600) return Math.floor(diffS / 60) + ' 分钟前';
  if (diffS < 86400) return Math.floor(diffS / 3600) + ' 小时前';
  var d = new Date(mtime * 1000);
  var pad = function(n) { return (n < 10 ? '0' : '') + n; };
  var md = pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + pad(d.getHours()) + ':' + pad(d.getMinutes());
  return (d.getFullYear() === new Date().getFullYear()) ? md : (d.getFullYear() + '-' + md);
}

function renderModelList(models) {
  var el = document.getElementById('train-models');
  if (!el) return;
  el.textContent = '';
  if (!models.length) {
    var empty = _opsEmpty('暂无模型产物。首跑引导：点下方按钮填入 tiny 快速训练（内置后端、1 轮），' +
      '再点「开始训练」过确认门；训练完成后模型会出现在这里，含样本数与产物时间。');
    var fillBtn = document.createElement('button');
    fillBtn.type = 'button';
    fillBtn.className = 'sm';
    fillBtn.textContent = '填入 tiny 快速训练';
    fillBtn.addEventListener('click', function() {
      var backend = document.getElementById('train-backend');
      var epochs = document.getElementById('train-epochs');
      var name = document.getElementById('train-name');
      if (backend) backend.value = 'tiny';
      if (epochs) epochs.value = '1';
      if (name && !name.value) name.value = 'tiny_quickstart';
      if (typeof syncTrainingForm === 'function') syncTrainingForm();
      toast('已填入 tiny 快速训练，点「开始训练」确认后启动');
      var startBtn = document.getElementById('train-start-btn');
      if (startBtn) startBtn.focus();
    });
    empty.appendChild(document.createElement('br'));
    empty.appendChild(fillBtn);
    el.appendChild(empty);
    return;
  }
  models.slice().sort(function(a, b) { return (b.mtime || 0) - (a.mtime || 0); }).forEach(function(m) {
    var metric = (m.metrics && typeof m.metrics === 'object') ? m.metrics : {};
    var loss = (typeof metric.mse === 'number' && isFinite(metric.mse)) ? (' mse ' + metric.mse.toFixed(4))
      : ((typeof metric.mae === 'number' && isFinite(metric.mae)) ? (' mae ' + metric.mae.toFixed(4)) : '');
    var row = document.createElement('div'); row.className = 'model-row';
    var left = document.createElement('span');
    var nameEl = document.createElement('b'); nameEl.style.color = UI.accent;
    nameEl.textContent = m.name == null ? '?' : String(m.name);
    var meta = document.createElement('span'); meta.className = 'muted';
    var sampleText = (typeof m.sample_count === 'number' && isFinite(m.sample_count))
      ? String(m.sample_count) : '?';
    var mtimeText = _fmtModelMtime(m.mtime);
    meta.textContent = String(m.backend || '?') + ' · 样本 ' + sampleText + loss +
      (mtimeText ? ' · ' + mtimeText : '') +
      (m.promotable ? ' · 可上线' : '');
    if (typeof m.mtime === 'number' && isFinite(m.mtime) && m.mtime > 0) {
      meta.title = '产物时间 ' + new Date(m.mtime * 1000).toLocaleString();
    }
    left.appendChild(nameEl);
    left.appendChild(document.createElement('br'));
    left.appendChild(meta);
    var right = document.createElement('span');
    if (m.promotable) {
      var btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'promote-btn';
      btn.textContent = '上线';
      if (!_trainKnown || _execUnknown.train) {
        btn.disabled = true;
        btn.title = _execUnknown.train
          ? '上次操作结果未知，刷新确认前禁用上线' : '训练状态未知，已禁用上线；先刷新状态';
      }
      btn.setAttribute('aria-label', '上线模型 ' + (m.name == null ? '' : String(m.name)));
      btn.addEventListener('click', function() { promoteTrainingModel(m.name); });
      right.appendChild(btn);
    }
    row.appendChild(left); row.appendChild(right);
    el.appendChild(row);
  });
}

function startTraining() {
  var blocked = _execBlocked('train');
  if (blocked) { toast(blocked); _syncActionButtons(); return; }
  if (_trainJob && _trainJob.running) { toast('训练运行中，不能重复启动'); return; }
  var v = validateTrainingForm({
    backend: document.getElementById('train-backend').value,
    name: document.getElementById('train-name').value,
    init_from: document.getElementById('train-init').value,
    run_demo_seconds: document.getElementById('train-run-demo').value,
    epochs: document.getElementById('train-epochs').value,
    hidden: document.getElementById('train-hidden').value,
    known_models: _lastModels.filter(function(m) { return m.backend === 'torch'; })
      .map(function(m) { return String(m.name || ''); }),
  });
  if (!_showFormErrors('train', v.errors)) return;
  // status_unknown 只进确认文案，不进后端 payload
  var confirmValues = Object.assign({}, v.values, { status_unknown: !_trainKnown });
  _showConfirm('train', 'training_start', confirmValues, function() {
    return _doStartTraining(v.values);
  });
}

async function _doStartTraining(payload) {
  var blocked = _execBlocked('train');
  if (blocked) { toast(blocked); _syncActionButtons(); return; }
  // 确认执行前复检：确认门打开期间状态可能已变（轮询刷新），
  // 已运行则不发第二次启动 POST。
  if (_trainJob && _trainJob.running) {
    toast('训练已在运行（确认期间状态已变），未重复提交'); _syncActionButtons(); return;
  }
  var clean = Object.assign({}, payload);
  delete clean.status_unknown;
  try {
    var d = await _fetchJson(serverUrl + '/api/training/start', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(clean),
    });
    var shape = assertExecResponse(d, 'training_start');
    if (!shape.ok) {
      var se = _apiError(shape.human, shape.detail);
      se.kind = shape.kind; se.data = shape.data;
      // 含糊/矛盾响应(shape)可能已执行标未知；明确业务拒绝(rejected)不标
      se.unknownOutcome = shape.kind !== 'rejected';
      throw se;
    }
    toast('训练启动已受理，正在刷新状态确认（以任务状态为准）', { source: 'training' });
    if (d.job && !validateJobShape(d.job)) {
      renderTrainingStatus({ job: d.job, models: Array.isArray(d.models) ? d.models : null });
    }
    refreshTrainingStatus();
  } catch (err) {
    if (_handleExecError('train', err, '训练启动', refreshTrainingStatus)) {
      _setErrDetail('train', err.detail || err.message || '');
      return;
    }
    toast('训练启动失败：' + (err.human || humanizeApiError(err.message)), { level: 'error', source: 'training' });
    _setErrDetail('train', err.detail || err.message || '');
    // R7 rejected 也强制刷新状态防旧快照（await 期间 busy 防重提），
    // 刷新成功后恢复拒绝详情不被状态刷新清掉
    await refreshTrainingStatus(true);
    if (_trainKnown) _setErrDetail('train', err.detail || err.message || '');
  }
}

function promoteTrainingModel(name) {
  if (!validateModelName(name)) { toast('模型名不合法，已拒绝上线'); return; }
  var blocked = _execBlocked('train');
  if (blocked) { toast(blocked); _syncActionButtons(); return; }
  _showConfirm('train', 'training_promote', { name: name }, async function(values) {
    var blocked2 = _execBlocked('train');
    if (blocked2) { toast(blocked2); _syncActionButtons(); return; }
    try {
      var d = await _fetchJson(serverUrl + '/api/training/promote', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name: values.name }),
      });
      var shape = assertExecResponse(d, 'training_promote');
      if (!shape.ok) {
        var se = _apiError(shape.human, shape.detail);
        se.kind = shape.kind; se.data = shape.data;
        se.unknownOutcome = shape.kind !== 'rejected';
        throw se;
      }
      toast('已上线 ' + values.name);
      refreshTrainingStatus();
    } catch (err) {
      if (_handleExecError('train', err, '模型上线', refreshTrainingStatus)) {
        _setErrDetail('train', err.detail || err.message || '');
        return;
      }
      toast('上线失败：' + (err.human || humanizeApiError(err.message)));
      _setErrDetail('train', err.detail || err.message || '');
      await refreshTrainingStatus(true); // R7 rejected 强制刷新防旧快照
      if (_trainKnown) _setErrDetail('train', err.detail || err.message || '');
    }
  });
}

/* ── 运维控制台 ── */
function _renderOpsJob(idPrefix, job) {
  var js = jobStatus(job);
  var stateEl = document.getElementById(idPrefix + '-state');
  if (stateEl) { stateEl.textContent = js.label; stateEl.className = 'value tone-' + js.tone; }
  _setModalState(idPrefix + '-modal-state',
    (idPrefix === 'ops-bag' ? 'Bag 回灌：' : '学习闭环：') + js.label, js.tone);
  _setTileStatus(idPrefix === 'ops-bag' ? 'ops-tile-bag' : 'ops-tile-learning',
    js.label + (job && job.running ? '' : (idPrefix === 'ops-bag' ? ' · 暂无回灌任务' : ' · 暂无学习任务')),
    js.tone);
  var lines = (job && Array.isArray(job.log_tail))
    ? job.log_tail.filter(function(l) { return typeof l === 'string'; }) : [];
  /* shell 瓷砖速览同步：状态 + 最近一条日志（无记录诚实空态） */
  var tileState = document.getElementById(idPrefix === 'ops-bag' ? 'ops-tile-bag-state' : 'ops-tile-learning-state');
  if (tileState) { tileState.textContent = js.label; tileState.className = 'value tone-' + js.tone; }
  var tileLog = document.getElementById(idPrefix === 'ops-bag' ? 'ops-tile-bag-log' : 'ops-tile-learning-log');
  if (tileLog) {
    var tailLines = (job && Array.isArray(job.log_tail) ? job.log_tail : [])
      .filter(function(x) { return typeof x === 'string' && x.trim(); });
    tileLog.textContent = tailLines.length ? tailLines[tailLines.length - 1]
      : (idPrefix === 'ops-bag' ? '暂无 bag 回灌记录' : '暂无学习闭环记录');
    tileLog.title = tileLog.textContent;
  }
  _logSet(document.getElementById(idPrefix + '-log'),
    lines.length ? lines.join('\n')
      : (job && job.running ? '任务运行中，暂无日志输出。'
        : (idPrefix === 'ops-bag' ? '暂无 Bag 回灌任务。回灌前会先过确认门。' : '暂无学习闭环任务。执行前会先过确认门。')),
    !lines.length);
}

function openOpsModal(section) {
  _initModals();
  _showFormErrors('ops', {});
  _openModal('ops', section === 'learning' ? 'ops-loop-collect' : 'ops-bag-path');
  if (section === 'learning') {
    var group = document.getElementById('ops-learning-group');
    if (group) group.scrollIntoView({ block: 'center' });
  }
  _pollFailures.ops = 0;
  refreshOpsStatus();
  _scheduleOpsPoll();
}

function closeOpsModal() {
  _closeModal('ops');
  if (opsPollTimer) { clearTimeout(opsPollTimer); opsPollTimer = null; }
}

function setOpsOutput(text) {
  _logSet(document.getElementById('ops-output'), text || '（无输出）', !text);
}

async function refreshOpsStatus(forceFresh) {
  var seq = ++_statusSeq.ops;
  var sinceAtCall = _execUnknownSince.ops;
  try {
    // forceFresh（R7 rejected 后）：不复用 POST 前发出的在途旧快照
    var req = _fetchJson(serverUrl + '/api/ops/status',
      _execUnknown.ops ? { freshAfter: sinceAtCall }
        : (forceFresh ? { freshAfter: performance.now() } : {}));
    var reqStartedAt = req._startedAt || performance.now();
    var d = await req;
    if (seq !== _statusSeq.ops) return;
    var shape = assertOpsStatus(d);
    if (!shape.ok) throw _apiError(shape.human, shape.detail);
    _opsStatusError = ''; _opsErrDetail = ''; _opsKnown = true; _opsQueriedAt = new Date();
    if (_execUnknown.ops && reqStartedAt > _execUnknownSince.ops) {
      _execUnknown.ops = false; toast('已刷新确认运维状态，可继续操作');
    }
    _pollFailures.ops = 0;
    
    _setErrDetail('ops', '');
    resolveDiag('ops-status', '运维接口恢复');
    _opsJobs = shape.jobs;
    _renderOpsJob('ops-bag', _opsJobs.bag_replay || {});
    _renderOpsJob('ops-learning', _opsJobs.learning_loop || {});
    var bagJs = jobStatus(_opsJobs.bag_replay || {});
    var learnJs = jobStatus(_opsJobs.learning_loop || {});
    _setModalState('ops-modal-state',
      'Bag 回灌：' + bagJs.label + ' · 学习闭环：' + learnJs.label,
      (bagJs.tone === 'crit' || learnJs.tone === 'crit') ? 'crit'
        : ((bagJs.tone === 'warn' || learnJs.tone === 'warn') ? 'warn' : 'idle'));
    _syncActionButtons();
    renderOpsOverview(true);
    _syncOpsOverview();
    if (_opsModalOpen() && !opsPollTimer) _scheduleOpsPoll();
  } catch (err) {
    if (seq !== _statusSeq.ops) return;
    _opsKnown = false; _opsQueriedAt = new Date();
    _pollFailures.ops += 1;
    
    _opsStatusError = '运维状态查询失败：' + (err.human || humanizeApiError(err.message));
    _opsErrDetail = err.detail || err.message || '';
    _setModalState('ops-modal-state', 'Bag 回灌：状态查询失败 · 学习闭环：状态查询失败', 'crit');
    _setModalState('ops-bag-modal-state', 'Bag 回灌：状态查询失败', 'crit');
    _setModalState('ops-learning-modal-state', '学习闭环：状态查询失败', 'crit');
    _setTileStatus('ops-tile-bag', '— 见任务状态', 'idle');
    _setTileStatus('ops-tile-learning', '— 见任务状态', 'idle');
    _setErrDetail('ops', _opsErrDetail);
    /* diag：离线诊断条留痕（toast 不刷屏）+ 瓷砖速览离线语义 */
    reportDiagEvent({ level: 'warn', source: 'ops', key: 'ops-status',
      message: '运维状态接口离线', detail: err && err.message,
      toast: false, persistent: true });
    setText('ops-tile-bag-state', '离线'); setText('ops-tile-learning-state', '离线');
    _syncActionButtons();
    renderOpsOverview(true);
    _syncOpsOverview();
  }
}

/* R7+R8 Bag 信息内容呈现：info/bag 双字段并存两份都呈现
 * （不只挑一份），人话摘要（路径/时长/话题数等有则显、空
 * 对象明示为空）+ 可展开全文（长字段截断，纯逻辑在
 * opsPerf bagInfoSummaryLines/bagInfoFullText）。DOM
 * textContent 构建不拼 HTML；含 error 时同样呈现，配合
 * 不报成功判定。 */
function _hasBagInfo(d) {
  return !!(d && typeof d === 'object' && (d.info !== undefined || d.bag !== undefined));
}
function setOpsOutputBag(prefix, d) {
  var el = document.getElementById('ops-output');
  if (!el || !_hasBagInfo(d)) { setOpsOutput(prefix); return; }
  el.textContent = '';
  el.classList.remove('is-empty');
  if (prefix) {
    var pre = document.createElement('div');
    pre.textContent = prefix;
    el.appendChild(pre);
  }
  bagInfoSummaryLines(d).forEach(function(line) {
    var row = document.createElement('div');
    row.textContent = line;
    el.appendChild(row);
  });
  var details = document.createElement('details');
  var summary = document.createElement('summary');
  summary.textContent = '展开 Bag 信息全文（长字段已截断）';
  var full = document.createElement('pre');
  full.textContent = bagInfoFullText(d);
  details.appendChild(summary);
  details.appendChild(full);
  el.appendChild(details);
  el.scrollTop = 0;
}
var OPS_ACTIONS = ['bag_replay_start', 'bag_replay_stop', 'bag_info',
  'learning_eval_start', 'learning_full_start', 'learning_stop'];
async function runOpsAction(action, extra) {
  if (OPS_ACTIONS.indexOf(action) < 0) {
    setOpsOutput('未知操作「' + action + '」，已拒绝执行。');
    toast('未知操作，已拒绝执行');
    return;
  }
  var blocked = _execBlocked('ops', action !== 'bag_info');
  if (blocked) { toast(blocked); setOpsOutput(blocked + '。未发出请求。'); _syncActionButtons(); return; }
  // 确认执行前复检 running/idle：确认期间状态已变则不发 POST
  var bagRunNow = !!(_opsJobs && _opsJobs.bag_replay && _opsJobs.bag_replay.running);
  var learnRunNow = !!(_opsJobs && _opsJobs.learning_loop && _opsJobs.learning_loop.running);
  var stateBlock = '';
  if (action === 'bag_replay_start' && bagRunNow) stateBlock = 'Bag 回灌已在运行（确认期间状态已变），未重复提交';
  else if ((action === 'learning_eval_start' || action === 'learning_full_start') && learnRunNow) stateBlock = '学习任务已在运行（确认期间状态已变），未重复提交';
  else if (action === 'bag_replay_stop' && !bagRunNow) stateBlock = 'Bag 回灌未运行（确认期间状态已变），未发出停止';
  else if (action === 'learning_stop' && !learnRunNow) stateBlock = '学习任务未运行（确认期间状态已变），未发出停止';
  if (stateBlock) { toast(stateBlock); setOpsOutput(stateBlock + '。未发出请求。'); _syncActionButtons(); return; }
  var payload = Object.assign({ action: action }, extra || {});
  delete payload.status_unknown;
  try {
    var d = await _fetchJson(serverUrl + '/api/ops/run', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(payload),
    });
    var shape = assertExecResponse(d, action);
    if (!shape.ok) {
      var se = _apiError(shape.human, shape.detail);
      se.kind = shape.kind; se.data = shape.data;
      se.unknownOutcome = shape.kind !== 'rejected';
      throw se;
    }
    var outParts = [];
    if (typeof d.message === 'string' && d.message) outParts.push(d.message);
    if (typeof d.output === 'string' && d.output) outParts.push(d.output);
    setOpsOutputBag(outParts.join('\n') ||
      (action === 'bag_info' && !_hasBagInfo(d)
        ? 'Bag 信息查询已返回（后端 ok:true 受理确认，但未返回 info 内容）。'
        : (action === 'bag_info' ? 'Bag 信息查询已返回。'
          : '操作已受理（后端 ok:true 受理确认，未返回输出；任务状态以刷新为准）。')), d);
    toast(action === 'bag_info' ? 'Bag 信息查询已返回' : '操作已受理，正在刷新状态确认');
    refreshOpsStatus();
  } catch (err) {
    if (_handleExecError('ops', err, '操作', refreshOpsStatus)) {
      // R8 未知态也呈现原始报错原因（如另一任务旧错误互毒、
      // info/bag 双字段异常），不只报一句「结果未知」
      setOpsOutputBag('操作结果未知（可能已执行）。已强制刷新状态，确认前禁用重复提交。' +
        (err.detail ? '\n原始报错：' + err.detail : ''), err && err.data);
      return;
    }
    setOpsOutputBag('操作失败：' + (err.human || humanizeApiError(err.message)) +
      (err.detail ? '\n原始报错：' + err.detail : ''), err && err.data);
    toast('操作失败');
    // R7 rejected 也强制刷新状态防旧快照（await 期间 busy 防重提），
    // 刷新成功后恢复拒绝详情；操作输出（含 info）不被刷新覆盖
    await refreshOpsStatus(true);
    if (_opsKnown) _setErrDetail('ops', err.detail || err.message || '');
  }
}

function _opsFormValues() {
  return {
    path: document.getElementById('ops-bag-path').value,
    model: document.getElementById('ops-eval-model').value,
    duration: document.getElementById('ops-eval-duration').value,
    promote: document.getElementById('ops-eval-promote').checked,
    backend: document.getElementById('ops-loop-backend').value,
    collect: document.getElementById('ops-loop-collect').value,
    name: document.getElementById('ops-loop-name').value,
  };
}

function _opsConfirmAction(action, extraValues) {
  var blocked = _execBlocked('ops', action !== 'bag_info');
  if (blocked) { toast(blocked); _syncActionButtons(); return; }
  var bagRun = !!(_opsJobs && _opsJobs.bag_replay && _opsJobs.bag_replay.running);
  var learnRun = !!(_opsJobs && _opsJobs.learning_loop && _opsJobs.learning_loop.running);
  if (action === 'bag_replay_start' && bagRun) { toast('Bag 回灌运行中，不能重复启动'); return; }
  if ((action === 'learning_eval_start' || action === 'learning_full_start') && learnRun) {
    toast('学习任务运行中，不能重复启动'); return;
  }
  if (action === 'bag_replay_stop' && !bagRun) { toast('Bag 回灌未运行，无需停止'); return; }
  if (action === 'learning_stop' && !learnRun) { toast('学习任务未运行，无需停止'); return; }
  var raw = _opsFormValues();
  if (action === 'learning_full_start') raw.promote = document.getElementById('ops-loop-promote').checked;
  var v = validateOpsForm(action, raw);
  if (!_showFormErrors('ops', v.errors)) return;
  var values = Object.assign({}, v.values, extraValues || {});
  _showConfirm('ops', action, values, function(vals) { return runOpsAction(action, vals); });
}

function startBagReplay() { _opsConfirmAction('bag_replay_start'); }
function stopBagReplay() { _opsConfirmAction('bag_replay_stop'); }
function runBagInfo() {
  var blocked = _execBlocked('ops', false);
  if (blocked) { toast(blocked); _syncActionButtons(); return; }
  var v = validateOpsForm('bag_info', _opsFormValues());
  if (!_showFormErrors('ops', v.errors)) return;
  _showConfirm('ops', 'bag_info', v.values, function(vals) {
    setOpsOutput('查询 Bag 信息中…');
    return runOpsAction('bag_info', vals);
  });
}
function startLearningEval() { _opsConfirmAction('learning_eval_start'); }
function startLearningFull() { _opsConfirmAction('learning_full_start'); }
function stopLearningLoop() { _opsConfirmAction('learning_stop'); }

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
  lsSet('flowboard_user_lighting', env.lighting);
  lsSet('flowboard_user_weather', env.weather);
  lsSet('flowboard_user_visibility', String(env.visibilityM));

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
    // F0-C4：本地 3D 已生效但后端同步失败必须明说，不假装全成功
    toast('环境本地已生效，后端提交失败',
      { level: 'warn', source: 'environment', detail: e && e.message });
  }
}


// ═══════════════════════════════════════════════════════════════
// Dead-reckoning feed + 2D trail sync — runs inside updateAll() on
// every SSE data tick. This is the SINGLE feed point for the
// dead-reckoning engine, so it works whether 3D, 2D, or the 2D
// fallback is the active renderer.
// ═══════════════════════════════════════════════════════════════

var gpsHistory = [];

function sync2DTarget() {
  /* 喂入决策抽到 EgoFeed.decideEgoFeed 单测（R3）：严格有限才喂，
   * 坏帧 reject 经拒绝路径计数、锚点保留最后已知，不落原点。 */
  var decision = decideEgoFeed(topoData, {
    lastHeading: _dr.lastHeading, gpsHistory: gpsHistory,
  });
  if (decision.action === 'reject') {
    updateDeadReckon(decision.x, decision.y, decision.speed, decision.heading);
    return;
  }
  if (decision.action === 'feed') {
    updateDeadReckon(decision.x, decision.y, decision.speed, decision.heading,
      decision.vx, decision.vy, decision.yawRate, decision.dataTs);
  }
  /* none：ego 与 vehicle 都无有限位姿，不喂，锚点保留最后已知。 */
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
  /* R10 折叠期间 updateHmi 早退不渲染，展开瞬间必须强制
   * 共享门以当前 snapshot 原子重刷 HUD+HMI，否则 HMI 停在
   * 折叠前旧帧与 HUD 同页打架（数据在折叠期间已变化）。 */
  updateHudHmi(true);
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
  /* R10 同 toggleCard：展开强制 updateHudHmi(true) 同帧重刷，
   * 折叠期间变化的数据/年龄展开即与 HUD 相等，不等下一帧。 */
  updateHudHmi(true);
  saveState();
}

function resetView() {
  // 与双击空白/复位按钮同一语义：清拖拽偏移 + 用户 zoom 状态，
  // 重建不回弹到旧 transform（旧实现另起 d3.zoom 只动 DOM 不动状态）。
  _topoResetView();
}


/* 抽屉焦点陷阱（R1）：Tab 在侧栏内循环（main 已 inert，双保险）；
 * Esc 在输入区内也能关抽屉。 */
document.addEventListener('keydown', function(e) {
  if (!_sidebarState.drawerOpen) return;
  if (e.key === 'Escape') { e.preventDefault(); e.stopImmediatePropagation(); closeSidebarDrawer(); return; }
  if (e.key !== 'Tab') return;
  var sidebar = document.getElementById('sidebar');
  if (!sidebar) return;
  var focusables = Array.from(sidebar.querySelectorAll(
    'button:not([disabled]),a[href],input:not([disabled]),select:not([disabled]),[tabindex]:not([tabindex="-1"])'))
    .filter(function(el) { return el.offsetParent !== null || el === document.activeElement; });
  if (!focusables.length) return;
  var first = focusables[0], last = focusables[focusables.length - 1];
  if (e.shiftKey && document.activeElement === first) { e.preventDefault(); last.focus(); }
  else if (!e.shiftKey && document.activeElement === last) { e.preventDefault(); first.focus(); }
  else if (!sidebar.contains(document.activeElement)) { e.preventDefault(); first.focus(); }
});

/* 抽屉焦点丢失回收（合并适配）：侧栏内诊断列表等动态重渲染会删掉
 * 当前聚焦元素，焦点掉到 body，Tab 陷阱要等下一次按键才回收，
 * 期间键盘用户实际已出界。监听侧栏 DOM 变更，焦点落 body 时
 * 立即拉回关闭钮；合法移焦到侧栏外浮层（activeElement 非 body）
 * 不干预。 */
(function() {
  var sidebarEl = document.getElementById(sidebar);
  if (!sidebarEl) return;
  function recoverIfLost() {
    if (!_sidebarState.drawerOpen) return;
    if (document.activeElement !== document.body) return;
    var closeBtn = document.getElementById(sidebar-close);
    if (closeBtn) closeBtn.focus();
  }
  /* 变更回调时焦点可能还没掉到 body（浏览器在变更后才重置），
   * 延一拍复查；focusout 同理覆盖 Tab 移焦目标被删的情形。 */
  function recoverDeferred() { setTimeout(recoverIfLost, 0); }
  if (typeof MutationObserver !== undefined) {
    new MutationObserver(recoverDeferred)
      .observe(sidebarEl, { childList: true, subtree: true });
  }
  document.addEventListener(focusout, recoverDeferred);
})();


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

/* ══════════════════════════════════════════════════════════════════════
 * 统一事件委托（阶段二：index.html 去内联 onclick）
 * ══════════════════════════════════════════════════════════════════════
 * index.html 原先有上百处内联 onclick（onclick="flowboard.xxx()"）。
 * 内联处理器无法集中审阅、无法被门禁静态校验、也让 HTML 与 JS 双向耦合。
 * 现在 HTML 只声明意图（data-act），具体调用集中在这里一处：
 *
 *   data-act="<方法名>"      → window.flowboard.<方法名>
 *   data-act-arg="<值>"      → 第 1 个参数（字符串）
 *   data-act-arg2="<值>"     → 第 2 个参数（字符串）
 *   data-act-self-only="1"   → 仅当点击目标就是该元素本身时触发
 *                              （等价旧写法 if(event.target===this)）
 *   data-act-pass-btn="1"    → 把被点击元素作为第 2 个参数传入
 *   data-stop-prop="1"       → 该子树内阻止冒泡
 *                              （等价旧写法 onclick="event.stopPropagation()"）
 *
 * 说明：切换类动作（toggleVisLayer / switchSceneView 等）内部自己会
 * 更新按钮 active 态，这里不再重复处理，避免两处状态源。
 */

/* data-act-arg 的字符串 → 实际参数类型（'false'/'true' 转布尔） */
function _coerceArg(v) {
  if (v === 'true') return true;
  if (v === 'false') return false;
  if (v === undefined || v === null) return undefined;
  return v;
}

function _handleDelegatedAction(el, event) {
  var name = el.getAttribute('data-act');
  if (!name) return;
  var ns = window.flowboard;
  if (!ns || typeof ns[name] !== 'function') {
    console.warn('[flowboard] 未注册的 data-act: ' + name);
    return;
  }
  /* self-only：只处理"点击的就是这个元素本身"的情形。
   * 旧写法是 onclick="if(event.target===this)flowboard.closeXxx()"，
   * 用于弹层遮罩（点击遮罩空白处关闭，点弹层内容不关）。 */
  if (el.getAttribute('data-act-self-only') === '1' && event.target !== el) return;

  var arg = _coerceArg(el.getAttribute('data-act-arg'));
  var arg2 = _coerceArg(el.getAttribute('data-act-arg2'));
  var args = [];
  if (arg !== undefined) args.push(arg);
  if (arg2 !== undefined) args.push(arg2);
  if (el.getAttribute('data-act-pass-btn') === '1') args.push(el);

  /* toggleCard 旧写法是 onclick="flowboard.toggleCard(this)"，
   * 实现取 hdr.parentElement。这里等价地补上 header 元素，
   * 使 data-act="toggleCard" 可以直接标在 .card-header 上。 */
  if (name === 'toggleCard') {
    var hdr = el.classList && el.classList.contains('card-header')
      ? el
      : (el.closest ? el.closest('.card-header') : null);
    if (!hdr) return;
    args = [hdr];
  }

  ns[name].apply(null, args);
}

function initDelegatedEvents() {
  /* 点击：统一委托到 document，命中最近的 [data-act] 祖先 */
  document.addEventListener('click', function (event) {
    var el = event.target.closest && event.target.closest('[data-act]');
    if (!el) return;

    /* data-stop-prop 子树：等价旧写法 onclick="event.stopPropagation()"。
     * 场景：卡片头里嵌了按钮组（3D/BEV 切换、相机模式、画质下拉），
     * 点这些控件不应该顺带把整张卡片折叠掉。
     * 规则：命中的 data-act 宿主若位于 stop 容器**之内**，照常执行；
     * 若位于 stop 容器**之外**（即冒泡本会到达的那个祖先宿主），则跳过。 */
    var stopper = event.target.closest && event.target.closest('[data-stop-prop]');
    if (stopper && stopper !== el && !stopper.contains(el)) return;

    _handleDelegatedAction(el, event);
  });

  /* 下拉/输入：select 的 onchange、input 的 oninput 同样收归委托 */
  document.addEventListener('change', function (event) {
    var el = event.target.closest && event.target.closest('[data-change-act]');
    if (!el) return;
    var name = el.getAttribute('data-change-act');
    var ns = window.flowboard;
    if (!ns || typeof ns[name] !== 'function') {
      console.warn('[flowboard] 未注册的 data-change-act: ' + name);
      return;
    }
    ns[name].call(el, el.value);
  });

  document.addEventListener('input', function (event) {
    var el = event.target.closest && event.target.closest('[data-input-act]');
    if (!el) return;
    var name = el.getAttribute('data-input-act');
    var ns = window.flowboard;
    if (!ns || typeof ns[name] !== 'function') return;
    ns[name].call(el, el.value);
  });
}

function initAll() {
  initDelegatedEvents();
  initCardCollapse();
  renderDiag();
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
  applySidebarState();
  var _scrim = document.getElementById('sidebar-scrim');
  if (_scrim) _scrim.addEventListener('click', closeSidebarDrawer);
  var _wsNav = document.getElementById('workspace-nav');
  if (_wsNav) _wsNav.addEventListener('keydown', function(ev) {
    var target = workspaceKeyTarget(workspaceMode, ev.key);
    if (!target) return;
    ev.preventDefault();
    switchWorkspace(target);
    var btn = _wsNav.querySelector('.ws-btn[data-ws="' + target + '"]');
    if (btn) btn.focus();
  });
  var _resizeTimer = null;
  window.addEventListener('resize', function() {
    clearTimeout(_resizeTimer);
    _resizeTimer = setTimeout(function() { applySidebarState(); resize3D(); }, 120);
  });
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
  if (hmiBody) { initHmiPanel(hmiBody); updateHudHmi(true); }

  // 5. Restore saved UI state
  setTimeout(function() {
    var sel = document.getElementById('chart-range');
    if (chartTopic) document.getElementById('chart-topic').value = chartTopic;

    // Restore collapsed cards — but NEVER collapse the 3D scene card
    try {
      var s = JSON.parse(lsGet('flowboard')||'{}');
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
        lsGet('flowboard_perf_tier'), {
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
    doConnect().catch(function(err) {
      reportDiagEvent({ level: 'error', source: 'connect', key: 'connect',
        message: '连接流程异常，已进入演示模式', detail: err && err.message,
        persistent: true });
      doSimulate();
    });
  }, 100);
  _initModals();
  setTimeout(function() { _initModals(); _syncActionButtons(); refreshTrainingStatus(); refreshOpsStatus(); }, 300);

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
        (modal && !modal.classList.contains('u-hidden'))) {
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
  refreshTrainingAndOps: function() { refreshTrainingStatus(); refreshOpsStatus(); },
  dismissIncidentTimeline: dismissIncidentTimeline,
  clearFrames: clearFrames,
  resetView: resetView,
  // filter
  onFilterChange: onFilterChange,
  clearTopicFilter: clearTopicFilter,
  onMatrixFilterChange: onMatrixFilterChange,
  setMatrixExpandedAll: setMatrixExpandedAll,
  // node detail
  showNodeDetail: showNodeDetail,
  showNpcDetail: showNpcDetail,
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
    lsSet('flowboard_perf_tier', t);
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
  refreshOpsOverview: refreshOpsOverview,
  copyLog: copyLog,
  cancelConfirm: cancelConfirm,
  acceptConfirm: acceptConfirm,
  // diag
  clearDiag: clearDiag,
  // card collapse
  toggleCard: toggleCard,
  toggleHmi: toggleHmiCard,
  switchWorkspace: switchWorkspace,
  toggleSidebar: toggleSidebar,
  closeSidebarDrawer: closeSidebarDrawer,
  expandSidebarToRoute: expandSidebarToRoute,
  gotoOperate: gotoOperate,
  toggleStats: toggleStats,
  // charts
  onChartTopicChange: onChartTopicChange,
  onChartRangeChange: onChartRangeChange,
  // debug exports (read-only refs for console inspection)
  _dr: _dr,
  _topoData: function () { return topoData; },
  _freshness: function () { return _freshnessResult; },
  _diag: function () { return { counts: diagCenter.counts(), history: diagCenter.history() }; },
  _updatePerf: updatePerf,
  _perfSampleBackground: _perfSampleBackground,
  _perfDebug: function () {
    return { sysCpu: perfHistSysCpu.slice(), sysMem: perfHistSysMem.slice(),
      cpu: perfHistCpu.slice(), mem: perfHistMem.slice(),
      sysStats: _histStats(perfHistSysCpu, '%'),
      selStats: _histStats(perfHistCpu, '%'),
      hadSysmon: _perfHadSysmon, listSig: _perfListSig,
      selPid: perfSelPid, selTid: perfSelTid,
      identity: Object.assign({}, _perfSelIdentity) };
  },
  _debugSetFreshness: function (state) {
    return _renderFreshness({ state: state, dataAgeSec: 0, reason: 'probe' });
  },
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
