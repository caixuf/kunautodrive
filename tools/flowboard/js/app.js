// ═══════════════════════════════════════════════════════════════
// FlowBoard — Entry Point ES Module
// ═══════════════════════════════════════════════════════════════
// Imports from sub-modules
import { init3DScene, resize3D, update3D, sceneReady, scene3d, setTopoData as setTopoData3D, setDebugCam, setCameraMode, resetCamera, resetMapView, closeNPCDetail, setPerfTier, togglePerfOverlay, toggleMinimap, setRenderPaused, setLaneDiagVisible, setUserEnvironment } from './vis/main.js';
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
import { escapeHtml, freshnessBadge, perfShouldSample, dedupePerfItems, pickDefaultPerf, findThreadOwner, validateTrainingForm, validateOpsForm, validateModelName, confirmSpec, jobStatus, nextFocusIndex, decodeJsonResponse, assertTrainingStatus, assertOpsStatus, assertExecResponse, humanizeApiError, createInFlightGuard, pollDelayMs, shouldStopPolling, sortPerfByCpu, perfListSignature, sameNameCounts, loadTone, dropRatePct, fmtMemMB, memChartScale, axisMaxWithHeadroom, isUnknownOutcome, sysmonIssues, numOrNull, lastSegmentValues, validateJobShape, bagInfoSummaryLines, bagInfoFullText } from './opsPerf.js';
import { aggregateLinks, layoutTopology, edgePath, statusColor, stageMeta, topoSignature, endpointRole as endpointRoleFromCaps, TOPO_LABEL_X, TOPO_COUNT_RIGHT, exportBannerLayout } from './topology.js';

var userEnv = { lighting: null, weather: null, visibility_m: null };
try {
  userEnv.lighting = localStorage.getItem('flowboard_user_lighting') || null;
  userEnv.weather = localStorage.getItem('flowboard_user_weather') || null;
  var _savedVis = localStorage.getItem('flowboard_user_visibility');
  if (_savedVis) userEnv.visibility_m = Number(_savedVis);
} catch (_) {}

function setText(id, val) {
  var el = document.getElementById(id);
  if (el) el.textContent = val;
}

/* escapeHtml 单处实现在 opsPerf.js（F3/F4 本刀收敛）；能用
 * textContent 的地方优先 textContent，后端字符串不拼 innerHTML。 */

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
    var response = await fetch('/api/map/preview', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({map: mapId}),
      cache: 'no-store',
    });
    var result = await response.json();
    if (!response.ok || !result.ok || !result.map) throw new Error('map load failed');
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
    var response = await fetch('/api/map/routes', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({map: mapId}),
      cache: 'no-store',
    });
    if (!response.ok) {
      // 兼容旧服务：回退至 /api/map/preview
      response = await fetch('/api/map/preview', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({map: mapId}),
        cache: 'no-store',
      });
    }
    var result = await response.json();
    var apiRoutes = result && result.routes && Array.isArray(result.routes.routes)
      ? result.routes.routes
      : null;
    if (!response.ok || !result.ok || !apiRoutes) throw new Error(result && result.error ? result.error : 'route metadata unavailable');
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
    return '<option value="' + escapeHtml(item.id) + '">' + escapeHtml(item.name) + '</option>';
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
    var response = await fetch(serverUrl + '/api/sim/run', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({ route: item.id, map: map.value })
    });
    var result = await response.json();
    if (!response.ok || !result.ok) {
      toast(result.error || '仿真启动失败');
      return;
    }
    toast('已启动路线：' + item.name + ' (PID ' + result.pid + ')');
  } catch (error) {
    toast('仿真启动接口离线');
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
    var response = await fetch('/api/map/preview', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({map: mapId}),
      cache: 'no-store',
    });
    var result = await response.json();
    if (!response.ok || !result.ok || !result.map) throw new Error(result && result.error ? result.error : 'map load failed');
    var topoData = toTopo(result.map, result.routes ? result.routes.routes : [], routeId);
    _previewActive = true;
    update3D(topoData);
    setCameraMode('orbit');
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
  _previewActive = false;
  var banner = document.getElementById('scene3d-preview-banner');
  if (banner) banner.style.display = 'none';
  setCameraMode('chase');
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
document.addEventListener('keydown', function (event) {
  if (event.key === 'Escape') closeMapPreview();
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
  var ego = scene.ego || {};
  var speed = Number(ego.speed || 0);
  var heading = Number(ego.heading || 0);
  var vx = Number(ego.vx || 0);
  var vy = Number(ego.vy || 0);
  var moving = Math.hypot(vx, vy) > 0.3;
  var motion = moving ? Math.atan2(vy, vx) : heading;
  var slip = Math.abs(gameAngleDeg(gameWrapAngle(motion - heading)));
  var road = scene.road_network || {};
  var edge = Array.isArray(road.edges) ? road.edges[0] : null;
  var laneWidth = Number((edge && edge.lane_width) || 3.5);
  var laneOffset = Number(ego.lateral_offset);
  var laneIndex = Number.isFinite(laneOffset)
    ? Math.round((Math.abs(laneOffset) - laneWidth * 0.5) / laneWidth)
    : 0;
  var nearestLaneCenter = Math.sign(laneOffset || 1) *
    (Math.max(0, laneIndex) + 0.5) * laneWidth;
  var laneCenterOffset = Number.isFinite(laneOffset)
    ? laneOffset - nearestLaneCenter
    : 0;
  var laneDeparture = Number.isFinite(laneOffset) &&
    Math.abs(laneCenterOffset) > laneWidth * 0.5 - 0.25 && speed > 1;
  setText('game-speed', speed.toFixed(1) + ' m/s');
  setText('game-gear', gameGear);
  setText('game-steer', gameAngleDeg(gameControl.steer).toFixed(1) + '°');
  setText('game-heading', gameAngleDeg(heading).toFixed(1) + '°');
  setText('game-motion', gameAngleDeg(motion).toFixed(1) + '°');
  setText('game-slip', slip.toFixed(1) + '°');
  var trajectory = Array.isArray(scene.trajectory_path) ? scene.trajectory_path : [];
  var activeTrajectory = selectCurrentMotionSegment(trajectory, ego);
  var forwardPoints = 0;
  var reversePoints = 0;
  var stoppedPoints = 0;
  var maxTrajectoryGap = 0;
  for (var i = 0; i < trajectory.length; i++) {
    var pointSpeed = Number(trajectory[i][2] || 0);
    if (pointSpeed > 0.05) forwardPoints++;
    else if (pointSpeed < -0.05) reversePoints++;
    else stoppedPoints++;
    if (i > 0) {
      var dx = Number(trajectory[i][0]) - Number(trajectory[i - 1][0]);
      var dy = Number(trajectory[i][1]) - Number(trajectory[i - 1][1]);
      maxTrajectoryGap = Math.max(maxTrajectoryGap, Math.hypot(dx, dy));
    }
  }
  setText('game-traj-points', trajectory.length + ' / ' + activeTrajectory.length);
  setText('game-traj-gears', forwardPoints + ' / ' + reversePoints + ' / ' + stoppedPoints);
  setText('game-traj-gap', maxTrajectoryGap.toFixed(1) + ' m');
  var alert = document.getElementById('game-alert');
  if (alert) {
    var mismatch = moving && slip > 8;
    if (laneDeparture) {
      alert.textContent = '⚠ 车道偏离预警';
    } else {
      alert.textContent = mismatch ? '⚠ 车身/移动方向不一致' : '✓ 辅助驾驶仅告警';
    }
    alert.classList.toggle('warn', mismatch || laneDeparture);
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
  var scene = (topoData.metrics || {}).scene || {};
  var speed = Number((scene.ego || {}).speed || 0);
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
  gameControl.throttle = throttle;
  gameControl.brake = brake;
  var response = steerTarget === 0 ? 0.36 : 0.20;
  gameControl.steer += (steerTarget - gameControl.steer) * response;
  if (Math.abs(gameControl.steer) < 0.001) gameControl.steer = 0;
  queueGameControl();
  updateGameHud();
}

function queueGameControl() {
  if (gameRequestInFlight) {
    gameRequestQueued = true;
    return;
  }
  gameRequestInFlight = true;
  postGameControl(true)
    .catch(function(e) { reportDiag('game-control', e); })
    .finally(function() {
      gameRequestInFlight = false;
      if (gameRequestQueued && gameMode) {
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

async function postGameControl(enabled) {
  var r = await fetch(serverUrl + '/api/game/control', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({
      enabled: enabled,
      throttle: enabled ? gameControl.throttle : 0,
      brake: enabled ? gameControl.brake : 1,
      steer: enabled ? gameControl.steer : 0,
      turn_signal: enabled ? gameLights.turnSignal : 0,
      hazard: enabled ? gameLights.hazard : false,
      low_beam: enabled ? gameLights.lowBeam : false
    })
  });
  if (!r.ok) throw new Error('HTTP ' + r.status);
}

async function rescueGameVehicle() {
  if (!gameMode) return;
  gameKeys = {};
  gameControl = { throttle: 0, brake: 0, steer: 0 };
  gameLights = { lowBeam: false, turnSignal: 0, hazard: false };
  updateGameLightButtons();
  try {
    var r = await fetch(serverUrl + '/api/game/rescue', { method: 'POST' });
    if (!r.ok) throw new Error('HTTP ' + r.status);
    setText('game-alert', '✓ 已回到最近车道');
    var alert = document.getElementById('game-alert');
    if (alert) alert.classList.remove('warn');
  } catch (e) {
    reportDiag('game-rescue', e);
  }
}

async function toggleGameMode() {
  if (gameTogglePending) return;
  gameTogglePending = true;
  var next = !gameMode;
  if (next && !sceneReady()) {
    reportDiag('game', new Error('3D 场景尚未就绪'));
    gameTogglePending = false;
    return;
  }
  if (!next && gameSendTimer) {
    clearInterval(gameSendTimer);
    gameSendTimer = null;
    gameRequestQueued = false;
  }
  gameControl = { throttle: 0, brake: 0, steer: 0 };
  gameGear = 'D';   // 进入/退出游戏模式时挡位复位前进
  gameLights = { lowBeam: false, turnSignal: 0, hazard: false };
  updateGameLightButtons();
  try {
    if (!next) await waitForGameControlIdle();
    await postGameControl(next);
  } catch (e) {
    reportDiag('game', e);
    if (!next) startGameControlLoop();
    gameTogglePending = false;
    return;
  }
  gameMode = next;
  gameKeys = {};
  var button = document.getElementById('game-toggle');
  var hud = document.getElementById('game-hud');
  if (button) {
    button.classList.toggle('active', gameMode);
    button.textContent = gameMode ? '⏹ 退出接管' : '🎮 接管车辆';
  }
  if (hud) hud.classList.toggle('active', gameMode);
  if (gameMode) {
    setCameraMode('driver');
    startGameControlLoop();
  } else {
    var visStore = (window.__vis && window.__vis.store) ||
                   (window.__vis && window.__vis.director && window.__vis.director.getStore && window.__vis.director.getStore());
    if (visStore) {
      delete visStore.userLightOverride;
    }
  }
  gameTogglePending = false;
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
  // F4 R4：新鲜度判读处直接插断点——live→静默 stale（无新帧、
  // updatePerf 不跑）→live 之间必须有断口，不连假线。
  if (prevState && prevState !== result.state && typeof _perfBreakAll === 'function') {
    _perfBreakAll();
    _perfPrevState = result.state;
  }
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
  // F3/F4 徽标与 pill/拓扑同口径（freshnessBadge 纯映射，五态不借色）
  var _fb = freshnessBadge(result.state, ageText);
  ['ops-freshness', 'perf-freshness'].forEach(function(id) {
    var el = document.getElementById(id);
    if (el) { el.textContent = _fb.text; el.className = 'freshness-badge ' + _fb.cls; el.title = reasonText; }
  });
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
  if (prevState !== result.state) {
    if (workspaceMode === 'perf') updatePerf();
    if (workspaceMode === 'operate') renderOpsOverview();
    updateDriveHud(true);
    updateHmi(true);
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
  if (mode === 'operate') { renderOpsOverview(); refreshOpsOverview(); _startOperatePolling(); }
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
  fetch(serverUrl+'/api/topology')
    .then(function(r) { return r.json(); })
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
      var releaseResponse = await fetch(previousUrl + '/api/game/control', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({enabled:false})
      });
      if (!releaseResponse.ok) throw new Error('HTTP ' + releaseResponse.status);
    } catch (e) {
      reportDiag('game-release', e);
      startGameControlLoop();
      document.getElementById('url').value = serverUrl;
      return;
    }
    gameMode = false;
    var gameButton = document.getElementById('game-toggle');
    var gameHud = document.getElementById('game-hud');
    if (gameButton) {
      gameButton.classList.remove('active');
      gameButton.textContent = '🎮 接管车辆';
    }
    if (gameHud) gameHud.classList.remove('active');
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
  try {
    // 并行：/api/topology + startSSE 同时发，不串行等
    var r = await fetch(serverUrl+'/api/topology');
    var topoJson = await r.json();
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
  setLaneDiagVisible(laneDiagOn);
  var btn = document.getElementById('lane-diag-toggle');
  if (btn) btn.classList.toggle('active', laneDiagOn);
  var hud = document.getElementById('lane-diag-hud');
  if (hud) hud.classList.toggle('active', laneDiagOn);
  if (laneDiagOn) updateLaneDiagHud(true);
  if (!opts || !opts.silent) toast(laneDiagOn ? '车道诊断叠加层：开' : '车道诊断叠加层：关');
}

function toggleLaneDiag() { setLaneDiag(!laneDiagOn, null); }

function _ldNum(v, digits) {
  var n = Number(v);
  if (!Number.isFinite(n)) return '--';
  return n.toFixed(digits === undefined ? 2 : digits);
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
  var pd = m.planning_debug || null;
  var lm = m.lane_match || null;
  var pl = m.perceived_lanes || null;

  /* ① 规划参考线：target_lane_offset 是目标车道中心；ego_d 是自车在规划
   * 参考系里的横向位置，两者之差就是"规划还差多少没把车拉回中心"。 */
  var tgt = pd ? Number(pd.target_lane_offset) : NaN;
  var egoD = pd ? Number(pd.ego_d) : NaN;
  var laneW = (pd && Number(pd.lane_width)) || 3.5;
  _ldSet('ld-ref', Number.isFinite(tgt) ? (tgt >= 0 ? '+' : '') + tgt.toFixed(2) + ' m' : '--');
  _ldSet('ld-lat', (Number.isFinite(tgt) && Number.isFinite(egoD))
    ? _ldNum(egoD - tgt) + ' m' : '--');

  /* ② 车道格网来源：map.json 车道级数据，还是按 lane_width 的启发式兜底。
   * 这一行决定了"画出来的标线能不能当基准"。 */
  var rn = (m.scene && m.scene.road_network) || {};
  var hasLaneData = !!(rn.lane_data && Object.keys(rn.lane_data).length);
  var nLanes = (pd && Number(pd.n_lanes)) || (rn.edges && rn.edges[0] && Number(rn.edges[0].lanes)) || 0;
  _ldSet('ld-lattice', (hasLaneData ? 'map.json' : '启发式') + ' · ' + (nLanes || '?') + ' 车道');

  /* ③ 权威车道定位：esmini world_to_frenet 解算的 road/lane/offset（不是感知） */
  var lmOk = !!(lm && lm.ok !== false && Number.isFinite(Number(lm.x)));
  _ldSet('ld-match', lmOk ? ('road ' + _ldNum(lm.road_id, 0)) : '无解');
  _ldSet('ld-match2', lmOk ? ('lane ' + _ldNum(lm.lane_id, 0) + ' / ' + _ldNum(lm.offset) + ' m') : '--');

  /* ④ 感知车道线：沙箱合成边界（synthetic），不是真实相机检测 */
  var nB = (pl && Array.isArray(pl.boundaries)) ? pl.boundaries.length : 0;
  _ldSet('ld-det', nB > 0 ? (nB + ' 条 · synthetic') : '无数据');

  /* 结论行：只陈述可观测的不一致，不做因果猜测 */
  var vEl = document.getElementById('ld-verdict');
  if (!vEl) return;
  var text = '等待数据…';
  var cls = '';
  var offAbs = lmOk ? Math.abs(Number(lm.offset)) : NaN;
  var residual = (Number.isFinite(tgt) && Number.isFinite(egoD)) ? Math.abs(egoD - tgt) : NaN;
  if (!pd && !lm && nB === 0) {
    text = '等待数据…';
  } else if (Number.isFinite(offAbs) && offAbs > (laneW / 2) - _CAR_HALF_W) {
    text = '自车压车道线（定位 offset ' + _ldNum(lm.offset) + ' m）';
    cls = 'bad';
  } else if (Number.isFinite(residual) && residual > 0.5) {
    text = '规划横向未收敛（差 ' + _ldNum(egoD - tgt) + ' m）';
    cls = 'warn';
  } else if (nB === 0) {
    text = '车道居中正常 · 感知支路无数据';
  } else {
    text = '居中正常';
  }
  vEl.textContent = text;
  vEl.className = 'ld-verdict' + (cls ? ' ' + cls : '');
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
    var traceEvents = _lastIncidentTrace && _lastIncidentTrace.events;
    var traceHit = _lastIncidentTrace && _lastIncidentTrace.summary && _lastIncidentTrace.summary.has_incident;
    var hasEv = (st.l3Events && st.l3Events.length > 0) || traceHit || (traceEvents && traceEvents.length > 0);
    if (hasEv) {
      incEl.style.display = '';
      var activeEv = (st.l3Events && st.l3Events[0]) || (_lastIncidentTrace && _lastIncidentTrace.events && _lastIncidentTrace.events[0]);
      var incLabel = activeEv ? (activeEv.label || activeEv.type) : '关键事件';
      var incTone = activeEv ? (activeEv.tone || 'warn') : 'warn';
      _dhChip('dh-incident', incLabel, incTone);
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
var _incidentTraceFetching = false;
var _lastIncidentTraceFetchMs = 0;
var _INCIDENT_POLL_MS = 3000;
var _incidentDismissedSig = '';

function _incidentTraceSignature(traceData) {
  var events = (traceData && traceData.events) || [];
  var inc = traceData && traceData.incident;
  return String((inc && inc.type) || '') + ':' + events.length;
}

function dismissIncidentTimeline() {
  var timeline = document.getElementById('incident-timeline');
  if (timeline) timeline.style.display = 'none';
  if (_lastIncidentTrace) _incidentDismissedSig = _incidentTraceSignature(_lastIncidentTrace);
}

async function fetchIncidentTrace(force) {
  if (_incidentTraceFetching) return;
  var now = performance.now();
  if (!force && now - _lastIncidentTraceFetchMs < _INCIDENT_POLL_MS) return;
  _lastIncidentTraceFetchMs = now;
  _incidentTraceFetching = true;
  var btn = document.getElementById('incident-trace-btn');
  var statusText = document.getElementById('incident-status-text');
  if (force) {
    _incidentDismissedSig = '';
    if (btn) { btn.disabled = true; btn.textContent = '⟳ 追溯中…'; }
  }
  try {
    var res = await fetch(serverUrl + '/api/incident/trace');
    if (res.ok) {
      var data = await res.json();
      if (data && data.ok) {
        _lastIncidentTrace = data;
        renderIncidentTimeline(data, !!force);
      } else if (force && statusText) {
        statusText.textContent = '暂无可用诊断轨迹数据';
      }
    } else if (force && statusText) {
      statusText.textContent = '诊断接口返回 HTTP ' + res.status;
    }
  } catch (_) {
    if (force && statusText) statusText.textContent = '诊断追溯请求失败（服务未就绪）';
  } finally {
    _incidentTraceFetching = false;
    if (btn) { btn.disabled = false; btn.textContent = '⟳ 诊断追溯'; }
  }
}

function renderIncidentTimeline(traceData, forceOpen) {
  var timeline = document.getElementById('incident-timeline');
  if (!timeline) return;
  var events = (traceData && traceData.events) || [];
  var incident = traceData && traceData.incident;
  if (!events.length && !incident) {
    timeline.style.display = 'none';
    timeline.classList.remove('has-incident');
    return;
  }
  var sig = _incidentTraceSignature(traceData);
  if (!forceOpen && _incidentDismissedSig && _incidentDismissedSig === sig) {
    return;
  }
  timeline.style.display = '';
  var hasFail = !!(traceData && traceData.summary && traceData.summary.status === 'fail');
  timeline.classList.toggle('has-incident', !!(incident || hasFail || events.length));

  var chip = document.getElementById('incident-chip');
  if (chip) {
    var incType = (incident && incident.type) || (events[0] && events[0].type) || '正常';
    var text = incType === 'collision' ? '碰撞事故'
      : (incType === 'road_departure' ? '出路沿'
      : (incType.includes('tor') ? 'L3 TOR 接管'
      : (incType.includes('mrm') ? 'MRM 减速' : incType)));
    chip.textContent = text;
    chip.className = 'dh-chip tone-' + (hasFail ? 'bad' : 'warn');
  }

  var statusText = document.getElementById('incident-status-text');
  if (statusText && traceData.verdicts && traceData.verdicts.length) {
    var primary = traceData.verdicts.find(function(v) { return v.includes('❌'); }) || traceData.verdicts[0];
    statusText.textContent = primary;
    statusText.title = traceData.verdicts.join('\n');
  }

  var markersContainer = document.getElementById('incident-markers');
  if (markersContainer) {
    markersContainer.innerHTML = '';
    var samples = (traceData && traceData.timing_samples) || [];
    var tMin = samples.length ? samples[0].t : 0;
    var tMax = samples.length ? samples[samples.length - 1].t : Math.max(10, ((incident && incident.at_s) || 10));
    var span = Math.max(1.0, tMax - tMin);

    events.forEach(function(ev) {
      var evT = typeof ev.t_s === 'number' ? ev.t_s : (typeof ev.t === 'number' ? ev.t : 0);
      var pct = Math.max(0, Math.min(100, ((evT - tMin) / span) * 100));
      var m = document.createElement('div');
      var cls = 'incident-marker ';
      var icon = '⚠️';
      if (ev.type === 'l3_tor' || (ev.type && ev.type.includes('tor'))) { cls += 'ev-tor'; icon = '⚡'; }
      else if (ev.type === 'l3_mrm' || (ev.type && ev.type.includes('mrm'))) { cls += 'ev-mrm'; icon = '🛑'; }
      else if (ev.type === 'l3_collision' || (ev.type && ev.type.includes('collision'))) { cls += 'ev-collision'; icon = '💥'; }
      else if (ev.type === 'road_departure') { cls += 'ev-departure'; icon = '🚨'; }
      else { cls += 'ev-tor'; }
      m.className = cls;
      m.style.left = pct.toFixed(1) + '%';
      m.textContent = icon;
      m.title = (ev.type || '事件') + ' @ ' + evT.toFixed(1) + 's' + (ev.state ? ' (' + ev.state + ')' : '');
      m.onclick = function(e) {
        e.stopPropagation();
        if (statusText) statusText.textContent = '[' + (ev.type || '') + ' @ ' + evT.toFixed(1) + 's] ' + (ev.reason || ev.state || '');
      };
      markersContainer.appendChild(m);
    });
  }

  var listContainer = document.getElementById('incident-events-list');
  if (listContainer) {
    listContainer.innerHTML = '';
    events.slice(0, 4).forEach(function(ev) {
      var tag = document.createElement('span');
      var rawT = Number(ev.t_s);
      var evSec = Number.isFinite(rawT) ? rawT : (Number.isFinite(Number(ev.t)) ? Number(ev.t) : 0);
      tag.className = 'dh-chip tone-' + (ev.type === 'l3_collision' || ev.type === 'l3_mrm' ? 'bad' : 'warn');
      tag.textContent = (ev.type === 'l3_tor' ? '⚡ ' + (ev.state || 'TOR')
        : (ev.type === 'l3_mrm' ? '🛑 MRM'
        : (ev.type === 'l3_collision' ? '💥 碰撞'
        : (ev.type === 'road_departure' ? '🚨 出路沿' : ev.type)))) + ' (' + evSec.toFixed(1) + 's)';
      listContainer.appendChild(tag);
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
    if (lightingSelect) {
      if (userEnv.lighting) lightingSelect.value = userEnv.lighting;
      else if (sceneEnv.lighting) lightingSelect.value = sceneEnv.lighting;
    }
    if (weatherSelect) {
      if (userEnv.weather) weatherSelect.value = userEnv.weather;
      else if (sceneEnv.weather) weatherSelect.value = sceneEnv.weather;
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
  if (st === 'stale') return '#d8b26a';
  if (st === 'disconnected') return '#ff9d97';
  if (st === 'unknown') return '#9aa4ae';
  if (st === 'demo') return '#bc8cff';
  return base;
}
function _perfState() { return (_freshnessResult && _freshnessResult.state) || 'unknown'; }
function _perfKey(kind, it) { return kind === 'proc' ? it.pid : it.tid; }
function _cpuColor(v) { return v > 50 ? '#f85149' : (v > 20 ? '#d29922' : '#3fb950'); }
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
    if (pct) { pct.textContent = (it.cpu_pct || 0).toFixed(1) + '%'; pct.style.color = _cpuColor(it.cpu_pct || 0); }
    var meta = row.querySelector('.meta');
    if (meta) {
      meta.textContent = kind === 'proc'
        ? (_fmtMB(it.rss_kb) + ' · ' + (it.thread_count || 0) + ' 线程')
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
  if (pt) { pt.classList.toggle('active', perfMode === 'proc'); pt.setAttribute('aria-selected', perfMode === 'proc' ? 'true' : 'false'); }
  if (tt) { tt.classList.toggle('active', perfMode === 'thread'); tt.setAttribute('aria-selected', perfMode === 'thread' ? 'true' : 'false'); }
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
  drawPerfChart('perf-prss', data, _perfChartColor('#3fb950'), title, scale.unit, null, emptyText);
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
    drawPerfChart('perf-cpu', [], '#58a6ff', '系统 CPU', '%', 100, '无 sysmon 数据');
    drawPerfChart('perf-mem', [], '#d29922', '系统内存', '%', 100, '无 sysmon 数据');
    drawPerfChart('perf-pcpu', [], '#58a6ff', '选中对象 CPU', '%', 100, '无 sysmon 数据');
    drawPerfChart('perf-prss', [], '#3fb950', '选中对象内存', 'MB', null, '无 sysmon 数据');
    return;
  }
  if (_perfPrevState && _perfPrevState !== state) _perfBreakAll();
  _perfPrevState = state;
  var procD = dedupePerfItems('proc', Array.isArray(sm.procs) ? sm.procs : []);
  var threadD = dedupePerfItems('thread', Array.isArray(sm.threads) ? sm.threads : []);
  var chainPid = sm.pid || sm.proc_pid || sm.flowmond_pid || null;
  procD.items.forEach(function(it) { it._thisChain = !!chainPid && it.pid === chainPid; });
  var procs = sortPerfByCpu(procD.items), threads = sortPerfByCpu(threadD.items);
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
  drawPerfChart('perf-cpu', perfHistSysCpu, _perfChartColor('#58a6ff'),
    '系统 CPU · 负载 ' + (numOrNull(sm.load1) === null ? '—' : sm.load1.toFixed(2)), '%', 100);
  var memTxt = '系统内存';
  if (numOrNull(sm.mem_total_kb)) memTxt += ' · ' + _fmtMB(numOrNull(sm.mem_used_kb) || 0) + '/' + _fmtMB(sm.mem_total_kb);
  drawPerfChart('perf-mem', perfHistSysMem, _perfChartColor('#d29922'), memTxt, '%', 100);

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
  var p = procs.find(function(x) { return x.pid === perfSelPid; });
  if (!p) {
    if (sel) sel.textContent = '暂无进程数据';
    _renderPerfDetail(null);
    drawPerfChart('perf-pcpu', [], '#58a6ff', '进程 CPU', '%', 100, '暂无进程数据');
    drawPerfChart('perf-prss', [], '#3fb950', '进程内存', 'MB', null, '暂无进程数据');
    return;
  }
  _perfCheckIdentity('proc', p, null);
  if (sample || !perfHistCpu.length) {
    _perfPush(perfHistCpu, numOrNull(p.cpu_pct));
    _perfPush(perfHistMem, numOrNull(p.rss_kb) === null ? null : p.rss_kb / 1024);
  }
  if (sel) sel.textContent = (p.name || '?') + ' · PID ' + p.pid + (p._suspect ? '（疑似残留）' : '');
  drawPerfChart('perf-pcpu', perfHistCpu, _perfChartColor('#58a6ff'), (p.name || '?') + ' CPU', '%', 100);
  _drawMemChart((p.name || '?') + ' 内存');
  _renderPerfDetail([
    ['进程', (p.name || '?') + ' · PID ' + p.pid],
    ['CPU', (p.cpu_pct || 0).toFixed(1) + '%'],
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
  var t = threads.find(function(x) { return x.tid === perfSelTid; });
  if (!t) {
    if (sel) sel.textContent = '暂无线程数据';
    _renderPerfDetail(null);
    drawPerfChart('perf-pcpu', [], '#bc8cff', '线程 CPU', '%', 100, '暂无线程数据');
    drawPerfChart('perf-prss', [], '#3fb950', '所属进程内存', 'MB', null, '暂无线程数据');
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
  drawPerfChart('perf-pcpu', perfHistCpu, _perfChartColor('#bc8cff'), (t.name || '?') + ' CPU', '%', 100);
  _drawMemChart(ownerProc ? (ownerProc.name + ' 进程内存（参考）') : '所属进程内存（未知）',
    ownerProc ? null : (owner && owner.via === 'ambiguous'
      ? '同名进程 ' + owner.count + ' 条无法判定归属，断点不画' : '未找到所属进程，不画 0 点'));
  _renderPerfDetail([
    ['线程', (t.name || '?') + ' · TID ' + t.tid],
    ['CPU', (t.cpu_pct || 0).toFixed(1) + '%'],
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
  c.width = W * 2; c.height = H * 2; c.style.width = W + 'px'; c.style.height = H + 'px';
  var ctx = c.getContext('2d'); ctx.setTransform(2, 0, 0, 2, 0, 0);
  var pad = { t: 34, r: 64, b: 30, l: 46 }, w = W - pad.l - pad.r, h = H - pad.t - pad.b;
  ctx.fillStyle = '#090c10'; ctx.fillRect(0, 0, W, H);
  ctx.fillStyle = '#aeb9c6'; ctx.font = 'bold 11px system-ui'; ctx.textAlign = 'left';
  ctx.fillText(title, pad.l, pad.t - 10);
  var pts = (data || []).filter(function(d) { return d && d.v !== null && d.v !== undefined; });
  if (!pts.length) {
    ctx.fillStyle = '#6e7b8c'; ctx.font = '12px system-ui'; ctx.textAlign = 'center';
    ctx.fillText(emptyText || '等待数据…', W / 2, H / 2);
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
  ctx.strokeStyle = '#1a2230'; ctx.lineWidth = 0.5;
  for (var i = 0; i <= 4; i++) {
    var gy = pad.t + (h * i) / 4;
    ctx.beginPath(); ctx.moveTo(pad.l, gy); ctx.lineTo(W - pad.r, gy); ctx.stroke();
    ctx.fillStyle = '#6e7b8c'; ctx.font = '9px system-ui'; ctx.textAlign = 'right';
    ctx.fillText((maxV - (range * i) / 4).toFixed(1) + (i === 0 ? (unit || '') : ''), pad.l - 6, gy + 3);
  }
  // x 轴时间窗标注：首末采样时刻 + 窗口时长
  var t0 = pts[0].t, t1 = pts[pts.length - 1].t;
  ctx.fillStyle = '#6e7b8c'; ctx.font = '9px system-ui';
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
    ctx.fillStyle = '#6e7b8c'; ctx.font = '11px system-ui';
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
    ctx.fillStyle = 'rgba(9,12,16,0.82)';
    ctx.fillRect(bx, y - 10, tw + 8, 14);
    ctx.strokeStyle = 'rgba(120,140,165,0.35)'; ctx.lineWidth = 0.5;
    ctx.strokeRect(bx, y - 10, tw + 8, 14);
  }
  if (segVals.length >= 3) {
    var avgText = '本段平均 ' + avg.toFixed(1) + (unit || '');
    labelBackdrop(avgText, pad.l + 4, avgLabelY, 'left', '9px system-ui');
    ctx.fillStyle = color + 'ee'; ctx.font = '9px system-ui'; ctx.textAlign = 'left';
    ctx.fillText(avgText, pad.l + 4, avgLabelY);
  }
  var curText = '当前 ' + latest.toFixed(1) + (unit || '');
  labelBackdrop(curText, W - pad.r + 58, curY, 'right', 'bold 10px system-ui');
  ctx.fillStyle = '#fff'; ctx.font = 'bold 10px system-ui'; ctx.textAlign = 'right';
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

  // 性能时序：live/demo 时后台只采样不渲染（进页即有真实历史）；
  // 非实时不采样，冻结最后已知值。渲染仅 perf 工作区。
  if (workspaceMode === 'perf') updatePerf();
  else _perfSampleBackground();
  if (workspaceMode === 'operate') renderOpsOverview();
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
      if (kind) _modalKeydown(kind, e);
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
  var nearBottom = el.scrollHeight - el.scrollTop - el.clientHeight < 40;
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
      _execUnknown.train ? { freshAfter: sinceAtCall }
        : (forceFresh ? { freshAfter: performance.now() } : {}));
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
    _syncActionButtons();
    renderOpsOverview(true);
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

function renderModelList(models) {
  var el = document.getElementById('train-models');
  if (!el) return;
  el.textContent = '';
  if (!models.length) {
    el.appendChild(_opsEmpty('暂无模型产物。训练完成后模型会出现在这里。'));
    return;
  }
  models.slice().sort(function(a, b) { return (b.mtime || 0) - (a.mtime || 0); }).forEach(function(m) {
    var metric = (m.metrics && typeof m.metrics === 'object') ? m.metrics : {};
    var loss = (typeof metric.mse === 'number' && isFinite(metric.mse)) ? (' mse ' + metric.mse.toFixed(4))
      : ((typeof metric.mae === 'number' && isFinite(metric.mae)) ? (' mae ' + metric.mae.toFixed(4)) : '');
    var row = document.createElement('div'); row.className = 'model-row';
    var left = document.createElement('span');
    var name = document.createElement('b'); name.style.color = '#58a6ff';
    name.textContent = String(m.name || '?');
    var meta = document.createElement('span'); meta.className = 'muted';
    meta.textContent = String(m.backend || '?') + ' · 样本 ' + (m.sample_count || '?') + loss +
      (m.promotable ? ' · 可上线' : '');
    left.appendChild(name);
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
      btn.setAttribute('aria-label', '上线模型 ' + String(m.name || ''));
      btn.addEventListener('click', function() { promoteTrainingModel(String(m.name || '')); });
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
    toast('训练启动已受理，正在刷新状态确认（以任务状态为准）');
    if (d.job && !validateJobShape(d.job)) {
      renderTrainingStatus({ job: d.job, models: Array.isArray(d.models) ? d.models : null });
    }
    refreshTrainingStatus();
  } catch (err) {
    if (_handleExecError('train', err, '训练启动', refreshTrainingStatus)) {
      _setErrDetail('train', err.detail || err.message || '');
      return;
    }
    toast('训练启动失败：' + (err.human || humanizeApiError(err.message)));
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
    _syncActionButtons();
    renderOpsOverview(true);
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
    setOpsOutput('查询 Bag 信息中…（后端执行方式未验证）');
    return runOpsAction('bag_info', vals);
  });
}
function startLearningEval() { _opsConfirmAction('learning_eval_start'); }
function startLearningFull() { _opsConfirmAction('learning_full_start'); }
function stopLearningLoop() { _opsConfirmAction('learning_stop'); }

async function setEnvironment() {
  var lighting = document.getElementById('env-lighting').value;
  var weather = document.getElementById('env-weather').value;
  var visibility = {clear:1200, cloudy:1000, overcast:600, rain:220, storm:100, snow:150, fog:50, sandstorm:80}[weather] || 1000;
  userEnv.lighting = lighting;
  userEnv.weather = weather;
  userEnv.visibility_m = visibility;
  try {
    localStorage.setItem('flowboard_user_lighting', lighting);
    localStorage.setItem('flowboard_user_weather', weather);
    localStorage.setItem('flowboard_user_visibility', String(visibility));
  } catch (_) {}

  // 立即在前端 3D 渲染生效并永久保持（优先于后端数据）
  if (typeof setUserEnvironment === 'function') {
    setUserEnvironment({ lighting: lighting, weather: weather, visibilityM: visibility });
  }

  try {
    var r = await fetch(serverUrl + '/api/environment', {
      method: 'POST',
      headers: {'Content-Type':'application/json'},
      body: JSON.stringify({lighting:lighting, weather:weather, visibility_m:visibility})
    });
    if (!r.ok) throw new Error('HTTP ' + r.status);
  } catch (e) {
    console.error('[environment] update failed', e);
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
  hdr.parentElement.classList.toggle('collapsed');
  saveState();
  // If the 3D card was just expanded, resize the renderer
  setTimeout(function() {
    var card = hdr.parentElement;
    if (!card.classList.contains('collapsed')) {
      resize3D();
    }
  }, 50);
}

/* 折叠/展开 HMI 专区卡片（快捷键 T）。折叠态由 saveState 持久化。 */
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

// ═══════════════════════════════════════════════════════════════
// Keyboard shortcuts
// ═══════════════════════════════════════════════════════════════

document.addEventListener('keydown', function(e) {
  // G-M2：修饰键组合（Ctrl/Cmd+R/F 等浏览器快捷键）与输入区一律放行
  if (e.ctrlKey || e.metaKey || e.altKey) return;
  var tag = e.target && e.target.tagName;
  if (tag === 'INPUT' || tag === 'SELECT' || tag === 'TEXTAREA' ||
      (e.target && e.target.isContentEditable)) return;
  // R 复位拓扑；gameMode 下 R 是挡位切换（下方 game 处理器），不双触发
  if ((e.key === 'r' || e.key === 'R') && !gameMode) { e.preventDefault(); resetView(); }
  // F 只切 3D 独占整页（下方处理器），不再动拓扑 zoom（几何错误且双触发）；
  // 拓扑复位走 R / 双击空白 / 复位按钮。
  if (e.key === 't' || e.key === 'T') { e.preventDefault(); toggleHmiCard(); }
  if (e.key === 'Escape') {
    // Esc 先解除钉住边，再与 X/空白同一条 closeDetail 路径
    if (_topoPinnedEdge) { e.preventDefault(); _clearTopoPinnedEdge(); return; }
    var panel = document.getElementById('detail-panel');
    if (!_topoSelectedName && !(panel && panel.classList.contains('open'))) return;
    e.preventDefault();
    closeDetail();
  }
});

function initAll() {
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
    // Restore persistent user environment (weather/lighting)
    if (userEnv.lighting) {
      var elL = document.getElementById('env-lighting');
      if (elL) elL.value = userEnv.lighting;
    }
    if (userEnv.weather) {
      var elW = document.getElementById('env-weather');
      if (elW) elW.value = userEnv.weather;
    }
    if (userEnv.lighting || userEnv.weather) {
      setUserEnvironment({
        lighting: userEnv.lighting,
        weather: userEnv.weather,
        visibilityM: userEnv.visibility_m
      });
    }

    // Restore persistent user performance / quality tier
    try {
      var savedTier = localStorage.getItem('flowboard_perf_tier');
      if (savedTier && ['high', 'medium', 'low', 'ultra'].includes(savedTier)) {
        setPerfTier(savedTier);
        var elTier = document.getElementById('perf-tier-select');
        if (elTier) elTier.value = savedTier;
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
// Keyboard shortcuts
// ═══════════════════════════════════════════════════════════════

const _CAMERA_SHORTCUTS = {
  '1': 'chase', '2': 'top', '3': 'driver', '4': 'front', '5': 'map', '6': 'orbit',
};
const _TOGGLE_OBSERVE = new Set(['g', 't', 'l']);

document.addEventListener('keydown', function(ev) {
  // G-M2：修饰键组合与输入区（含 contentEditable）一律放行，
  // Ctrl/Cmd+F/R 不被吞成 3D 全屏/复位。
  if (ev.ctrlKey || ev.metaKey || ev.altKey) return;
  const tag = ev.target && ev.target.tagName;
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT' ||
      (ev.target && ev.target.isContentEditable)) return;

  const key = ev.key.toLowerCase();

  if (key === 'l' || (gameMode && (key === 'q' || key === 'e' || key === 'h'))) {
    toggleGameLight(key === 'l' ? 'low'
      : (key === 'q' ? 'left' : (key === 'e' ? 'right' : 'hazard')));
    ev.preventDefault();
    return;
  }

  // 1-6 切换视角
  if (key in _CAMERA_SHORTCUTS) {
    ev.preventDefault();
    const mode = _CAMERA_SHORTCUTS[key];
    setCameraMode(mode);
    // 同步按钮 active 状态
    const btn = document.querySelector(`[data-cam="${mode}"]`);
    if (btn) {
      document.querySelectorAll('#cam-mode-btns .toggle-btn').forEach(function(b) { b.classList.remove('active'); });
      btn.classList.add('active');
    }
    return;
  }

  // g — 切换地面显示
  if (key === 'g') {
    ev.preventDefault();
    const rg = window.__vis && window.__vis.roadGroup;
    if (rg) { rg.visible = !rg.visible; }
    return;
  }

  // t — 切换交通灯显示
  if (key === 't') {
    ev.preventDefault();
    // 交通灯 group 在 infra 层，toggle 其可见性
    if (window.__vis && window.__vis.director) {
      const infraLayer = window.__vis.director.getLayer('infra');
      if (infraLayer) {
        infraLayer.visible = !infraLayer.visible;
      }
    }
    return;
  }

  // l — 切换标签显示
  if (key === 'l') {
    ev.preventDefault();
    if (window.__vis && window.__vis.director) {
      const agentLayer = window.__vis.director.getLayer('agent');
      if (agentLayer) {
        agentLayer.visible = !agentLayer.visible;
      }
    }
    return;
  }

  // k — 车道诊断叠加层（规划参考线 / 车道格网 / 权威定位 / 感知车道线）
  if (key === 'k') {
    ev.preventDefault();
    toggleLaneDiag();
    return;
  }

  // i — 驾驶态势 HUD（速度 / 决策 / 控制模式 / 前车 TTC / ODD）
  if (key === 'i') {
    ev.preventDefault();
    toggleDriveHud();
    return;
  }

  // p — 切换性能悬浮窗
  if (key === 'p') {
    ev.preventDefault();
    togglePerfOverlay();
    return;
  }

  // m — 切换小地图
  if (key === 'm') {
    ev.preventDefault();
    toggleMinimap();
    return;
  }

  // f — 3D 独占整页切换（Shift+F 触发浏览器全屏）
  if (key === 'f') {
    ev.preventDefault();
    if (ev.shiftKey) {
      const el = document.getElementById('scene3d-card') || document.getElementById('scene3d');
      if (el) {
        if (document.fullscreenElement) document.exitFullscreen();
        else el.requestFullscreen();
      }
    } else {
      toggleSceneFullpage();
    }
    return;
  }
  if (ev.key === 'Escape' && document.body.classList.contains('scene3d-fullpage')) {
    ev.preventDefault();
    toggleSceneFullpage(false);
    return;
  }
});

function toggleSceneFullpage(force) {
  var next = typeof force === 'boolean' ? force : !document.body.classList.contains('scene3d-fullpage');
  document.body.classList.toggle('scene3d-fullpage', next);
  var btn = document.getElementById('scene3d-fullpage-btn');
  if (btn) btn.classList.toggle('active', next);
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
  toggleVisLayer: function(layer, btn) {
    if (typeof window !== 'undefined' && window.visApp && typeof window.visApp.setLayerVisibility === 'function') {
      var current = typeof window.visApp.getLayerVisibility === 'function'
        ? window.visApp.getLayerVisibility(layer)
        : true;
      var nextState = !current;
      window.visApp.setLayerVisibility(layer, nextState);
      if (btn) {
        if (nextState) btn.classList.add('active');
        else btn.classList.remove('active');
      }
    }
  },
  setPerceptionMode: function(mode) {
    ['gt', 'perception', 'diff'].forEach(function (m) {
      var b = document.getElementById('perc-mode-' + m);
      if (b) b.classList.toggle('active', m === mode);
    });
    if (window.visApp && typeof window.visApp.setPerceptionMode === 'function') {
      window.visApp.setPerceptionMode(mode);
    }
  },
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
  // scene view switch (3D / BEV)
  switchSceneView: function (mode) {
    document.querySelectorAll('#scene-view-btns .toggle-btn').forEach(function (b) {
      b.classList.toggle('active', b.dataset.view === mode);
    });
    if (mode === '2d' || mode === 'bev') {
      setCameraMode('bev');
    } else {
      setCameraMode('chase');
    }
  },
  // C.1: 3D camera controls
  setCameraMode: setCameraMode,
  resetCamera: resetCamera,
  resetMapView: resetMapView,
  setPerfTier: setPerfTier,
  onPerfTierChange: function(tier) {
    setPerfTier(tier);
    try {
      localStorage.setItem('flowboard_perf_tier', tier);
    } catch (_e) {}
  },
  // minimap
  toggleMinimap: toggleMinimap,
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
  // charts
  onChartTopicChange: function () { /* delegated via charts.js */ },
  onChartRangeChange: function () { /* delegated via charts.js */ },
  // debug exports (read-only refs for console inspection)
  _dr: _dr,
  _topoData: function () { return topoData; },
  _freshness: function () { return _freshnessResult; },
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
  _auditMaterials: function () { return _auditSceneMaterials(scene3d); }
};

// Chart delegation now lives entirely inside charts.js (onChartTopicChange /
// onChartRangeChange are ES module exports) and is exposed via the
// window.flowboard namespace above. No more window.* assignments here.

// ═══════════════════════════════════════════════════════════════
// Boot
// ═══════════════════════════════════════════════════════════════

window.addEventListener('keydown', function(e) {
  if (!gameMode) return;
  // G-M2：Ctrl/Cmd+R 等浏览器快捷键与输入区不触发挡位/驾驶键
  if (e.ctrlKey || e.metaKey || e.altKey) return;
  var gtag = e.target && e.target.tagName;
  if (gtag === 'INPUT' || gtag === 'TEXTAREA' || gtag === 'SELECT' ||
      (e.target && e.target.isContentEditable)) return;
  var key = e.key.length === 1 ? e.key.toLowerCase() : e.key;
  if (key === 'r') {
    // R 键切换挡位 D↔R（倒车）。rescue 用按钮触发。
    gameGear = (gameGear === 'D') ? 'R' : 'D';
    updateGameControl();
    e.preventDefault();
    return;
  }
  if (['ArrowUp','ArrowDown','ArrowLeft','ArrowRight','w','a','s','d',' '].indexOf(key) >= 0) {
    gameKeys[key] = true;
    updateGameControl();
    e.preventDefault();
  }
});
window.addEventListener('keyup', function(e) {
  if (!gameMode) return;
  var key = e.key.length === 1 ? e.key.toLowerCase() : e.key;
  gameKeys[key] = false;
  updateGameControl();
});
document.addEventListener('visibilitychange', function() {
  if (gameMode && document.hidden) {
    gameKeys = {};
    gameControl = { throttle: 0, brake: 0, steer: 0 };
    gameLights = { lowBeam: false, turnSignal: 0, hazard: false };
    updateGameLightButtons();
    queueGameControl();
  }
});
window.addEventListener('blur', function() {
  if (gameMode) {
    gameKeys = {};
    gameControl = { throttle: 0, brake: 0, steer: 0 };
    gameLights = { lowBeam: false, turnSignal: 0, hazard: false };
    updateGameLightButtons();
    queueGameControl();
  }
});
window.addEventListener('beforeunload', function() {
  if (gameMode) navigator.sendBeacon(
    serverUrl + '/api/game/control',
    new Blob([JSON.stringify({enabled:false})], {type:'application/json'})
  );
});

document.addEventListener('DOMContentLoaded', initAll);
