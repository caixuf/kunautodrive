/**
 * main.js — vis/ 架构入口
 * 组装所有模块，导出 app.js 期望的接口。
 * 取代旧 scene3d_v2.js（3000 行 God Object）。
 *
 * app.js import:
 *   import { init3DScene, resize3D, update3D, sceneReady, scene3d,
 *            setTopoData, setCameraMode, resetCamera, resetMapView,
 *            closeNPCDetail, setPerfTier } from './vis/main.js';
 */

import { createRenderer, createComposer, renderFrame, resize, getRendererInfo, resetRendererInfo, setComposerGTAOPassEnabled, setResolutionScale, isSoftwareRenderer, setBloomTech } from './core/Renderer.js';
import { createCameraRig } from './core/CameraRig.js';
import { createLighting, updateSunShadow } from './core/Lighting.js';
import { createSkyEnv } from './core/SkyEnv.js';
import { PerfMonitor } from './core/PerfMonitor.js';
import { createSceneDirector } from './director/SceneDirector.js';
import { initModels } from './view/VehicleView.js';
import { createStatsView } from './view/StatsView.js';
import { createMinimapHUD } from './MinimapHUD.js';
import { STYLE } from './theme/roadStyle.js';
import { initWorkerBridge, processTopologyAsync, isWorkerSupported, getWorkerBridgeState } from './core/WorkerBridge.js';
import { getWorldLayoutFetchError } from './model/WorldLayoutClient.js';
import { getDeadReckonRejectedCount, getDeadReckonRejectedRecent, resetDeadReckonRejected } from './core/DeadReckon.js';
import { buildWorldDiagModel } from './hud/WorldDiag.js';
import { createWorldDiagBadge } from './hud/WorldDiagBadge.js';
import { getMapDataFetchError, resolveMapId } from './model/MapData.js';
import { createTopologyAuditScheduler, auditContentKey }
  from './core/TopologyAudit.js';

// ── 模块级状态（只此一处，取代旧架构 51 个 let）──
let _scene = null;
let _renderer = null;
let _composer = null;
let _cameraRig = null;
let _lights = null;
let _lastEnvironmentKey = '';
let _skyEnv = null;
let _director = null;
let _ready = false;
let _lastTopoData = null;
let _statsView = null;
let _lastMinimapDrawMs = 0;
let _renderPaused = false;
const MINIMAP_INTERVAL_MS = 1000 / 30;

let _userEnvOverride = null;

// env 值类型校验（R6 P2）：lighting/weather 只认白名单字符串、
// visibilityM 只认有限正数；畸形值（数字/对象/'150'/NaN）
// 丢弃该字段按缺失处理，不写进 store.env 污染下游判读。
const _ENV_LIGHTING = new Set(['day', 'night', 'dawn', 'morning',
  'noon', 'afternoon', 'dusk']);
const _ENV_WEATHER = new Set(['clear', 'cloudy', 'overcast', 'rain',
  'storm', 'snow', 'fog', 'sandstorm']);
export function sanitizeUserEnvironment(env) {
  if (!env || typeof env !== 'object' || Array.isArray(env)) return null;
  const out = {};
  if (_ENV_LIGHTING.has(env.lighting)) out.lighting = env.lighting;
  if (_ENV_WEATHER.has(env.weather)) out.weather = env.weather;
  if (typeof env.visibilityM === 'number' &&
      Number.isFinite(env.visibilityM) && env.visibilityM > 0) {
    out.visibilityM = env.visibilityM;
  }
  return Object.keys(out).length ? out : null;
}

export function setUserEnvironment(env) {
  const clean = sanitizeUserEnvironment(env);
  _userEnvOverride = clean;
  if (_director) {
    const store = _director.getStore();
    if (store && clean) {
      if (clean.lighting) store.env.lighting = clean.lighting;
      if (clean.weather) store.env.weather = clean.weather;
      if (clean.visibilityM) store.env.visibilityM = clean.visibilityM;
      store.env.userOverride = { ...clean };
    }
    _syncEnvironment(store);
  }
}

// 天气→默认能见度（R5 联动）：无显式 visibilityM 时按天气
// 推导并写回 store.env，SkyEnv 雾密度、VehicleLights 后雾灯
// （≤200m）与 VehicleView 散射 rig 三处同口径。旧实现一律
// 默认 20000m，weather=fog 的雾密度被 setVisibility(20000)
// 冲掉，夜间雾在画面上不可感知。
const WEATHER_DEFAULT_VISIBILITY_M = {
  fog: 150, sandstorm: 300, storm: 400, snow: 800, rain: 1500,
  overcast: 6000, cloudy: 12000, clear: 20000,
};
export function defaultVisibilityForWeather(weather) {
  return WEATHER_DEFAULT_VISIBILITY_M[weather] || 20000;
}

function _syncEnvironment(store) {
  if (!_skyEnv || !store) return;
  if (!store.env || typeof store.env !== 'object') store.env = {};
  const env = store.env;
  // 后端 env 同样过白名单（R6）：畸形 lighting/weather 回落
  // day/clear 并写回净化值，下游（SkyEnv/灯光）只读合法值。
  const lighting = (_userEnvOverride && _userEnvOverride.lighting) ||
    (_ENV_LIGHTING.has(env.lighting) ? env.lighting : 'day');
  const weather = (_userEnvOverride && _userEnvOverride.weather) ||
    (_ENV_WEATHER.has(env.weather) ? env.weather : 'clear');
  env.lighting = lighting;
  env.weather = weather;
  // 能见度联动口径：用户显式 visibilityM 最高优先；否则
  // 天气封顶——weather=fog 时后端下发的 1000m 与浓雾矛盾，
  // 有效能见度封顶到雾天量级（150m），后雾灯/散射/雾密度
  // 三处同读封顶值。上轮推导/封顶值不算显式，天气切换重算。
  const userVis = _userEnvOverride && _userEnvOverride.visibilityM;
  let visibilityM;
  let derived;
  if (Number.isFinite(userVis) && userVis > 0) {
    visibilityM = userVis;
    derived = false;
  } else {
    const backendVis = env.visibilityDerived ? undefined : env.visibilityM;
    const base = (Number.isFinite(backendVis) && backendVis > 0)
      ? backendVis : defaultVisibilityForWeather(weather);
    visibilityM = Math.min(base, defaultVisibilityForWeather(weather));
    derived = visibilityM !== backendVis;
  }
  env.visibilityM = visibilityM;
  env.visibilityDerived = derived;
  const environmentKey = `${lighting}|${weather}|${Math.round(visibilityM)}`;
  if (environmentKey === _lastEnvironmentKey) return;
  _skyEnv.setTimeOfDay(lighting === 'day' ? 'noon' : lighting);
  _skyEnv.setWeather(weather);
  _skyEnv.setVisibility(visibilityM);
  _lastEnvironmentKey = environmentKey;
}
let _minimap = null;

/* ── 性能档位（Performance Tier）──
 * 默认 medium（高画质流畅模式）：GTAO 关、Bloom + SMAA + 阴影 2048 全开，
 * 在绝大多数现代 GPU（含近 5 年集显与各类核显/独显）上轻松跑满 100~144fps。
 * 软件渲染（WSL/纯 CPU）在 init3DScene 时会自动检测并安全降级到 low 档。
 * 档位语义（_applyPerfTier 实现）：
 *   high   — composer 全开（GTAO+Bloom+SMAA），阴影 4096，DPR min(dpr,1.5)
 *   medium — composer 开但关 GTAO，阴影 2048，DPR min(dpr,1.5)（兼顾璀璨车灯辉光与超高帧率）
 *   low    — 极速原生渲染（直接前向 + 硬件 MSAA），关阴影，DPR 1（软件渲染安全兜底）
 *   ultra  — 同 low，再压低渲染分辨率（0.5x）由 CSS 放大，最后兜底
 * 自动降级由独立 watchdog（PerfMonitor，setInterval 不依赖 rAF）驱动。 */
let _perfTier = 'medium';
let _perfMonitor = null;
let _lastReportTs = 0;   // 上报节流：每 5s 最多上报一次可视化健康

/** 暴露 scene 对象（app.js 直接 import scene3d）*/
export let scene3d = null;

/** 同步后处理 pass 状态：档位 + 相机模式共同决定 GTAO。
 *  档位：medium 关 GTAO（最贵一趟），low/ultra 整条管线禁用。
 *  相机：BEV（正交）与 GTAO 不兼容，切过去时关 GTAO；其余视角按档位。
 *  在 _applyPerfTier 与 setCameraMode 两处调用，保证切档/切视角后状态一致。 */
function _syncPostProc() {
  if (!_composer) return;
  const isLow = _perfTier === 'low';
  const isUltra = _perfTier === 'ultra';
  const isMedium = _perfTier === 'medium';
  const bev = !!( _cameraRig && _cameraRig.isBev() );
  // low/ultra 时 composer 整体禁用走 renderer 旁路，此处只需管 medium/high 下
  // 的 GTAO：medium 关（性能）、BEV 关（正交不兼容），high+透视才开。
  setComposerGTAOPassEnabled(_composer, !isLow && !isUltra && !isMedium && !bev);
}

// ── 导出给 app.js 的接口 ──

/** 初始化 3D 场景 */
export function init3DScene(canvas) {
  // 幂等：已初始化则跳过（app.js 可能同时调 init3DScene + switchSceneView → 各 init 一次）
  if (_scene && _renderer) return _scene;

  // app.js 调 init3DScene() 不传参数，自己找/建 canvas
  if (!canvas) {
    canvas = document.getElementById('scene3d-canvas');
    if (!canvas) {
      // 找 #scene3d 容器 div，在里面建 canvas
      const container = document.getElementById('scene3d') || document.body;
      canvas = document.createElement('canvas');
      canvas.id = 'scene3d-canvas';
      canvas.style.width = '100%';
      canvas.style.height = '100%';
      canvas.style.display = 'block';
      container.appendChild(canvas);
    }
  }

  // 检查 Three.js 是否可用
  if (typeof THREE === 'undefined') {
    _showInitError('Three.js 未加载，请检查网络连接 /tools/three.min.js');
    return null;
  }

  try {
    _scene = new THREE.Scene();
    scene3d = _scene;  // 暴露给 app.js
    _renderer = createRenderer(canvas);
  } catch (err) {
    console.error('[vis] WebGL renderer creation failed:', err);
    _showInitError('WebGL 不可用: ' + err.message);
    return null;
  }

  try {
    _cameraRig = createCameraRig(canvas);
    _lights = createLighting(_scene);
    _skyEnv = createSkyEnv(_scene, _lights.sun, _lights.hemi);
    _skyEnv.setCamera(_cameraRig.camera);
    _director = createSceneDirector(_scene);
    _director.init();
    resetWorldDiagnostics(); // 重 init 不带旧徽标/审计/拒绝计数
    /* 烘焙 PMREM 环境贴图：把当前 scene（天空色 + hemisphere 灯光渐变）
     * 烘成预滤波 mipmap 环境贴图，赋给 scene.environment。
     * 低金属度车漆（metalness=0.15）+ clearcoat 清漆层依赖 envMap
     * 产生高光反射；有了 envMap，车身反射天空渐变高光，才有真车漆质感。
     * 用 fromScene 而非 HDR 文件：离线自洽，无需外部资产。 */
    _bakeEnvironment(_renderer, _scene);
  } catch (err) {
    console.error('[vis] Scene init failed:', err);
    _showInitError('场景初始化失败: ' + err.message);
    return null;
  }

  try {
    _composer = createComposer(_renderer, _scene, _cameraRig.camera);
  } catch (err) {
    console.warn('[vis] Composer creation failed, fallback to direct render:', err.message);
    _composer = null;
  }

  try {
    initWorkerBridge();
  } catch (e) {
    console.warn('[vis] WorkerBridge init notice:', e.message);
  }

  _ready = true;

  // 软件渲染（无 GPU 的 WSL/云 VM）直接低档启动：Bloom+SMAA+阴影在
  // SwiftShader/llvmpipe 下逐像素软件计算会卡成 PPT，等 6-9s 的 PHM
  // 自动降级期间用户已经在看 PPT 了（2026-08-04 后段卡顿实测）。
  if (isSoftwareRenderer(_renderer)) {
    if (_perfTier !== 'low' && _perfTier !== 'ultra') {
      console.warn('[vis] software renderer detected — starting at low tier (no post-processing)');
    }
    _perfTier = 'low';
  }
  // 应用性能档位（medium：关 GTAO、阴影 2048、DPR≤1.5）
  _applyPerfTier(_perfTier);
  _syncPerfTier();

  // 独立 PHM watchdog：setInterval 驱动，不依赖 rAF（GPU 卡死也能降级）
  _perfMonitor = new PerfMonitor({
    windowMs: 1000,
    lowFps: 30,
    downgradeWindows: 3,
    onDowngrade: _onPhmDowngrade,
    onReport: _onPhmReport,
  });
  _perfMonitor.start();

  // 小地图 HUD（叠层 2D canvas，右上角）
  const scene3dContainer = document.getElementById('scene3d');
  if (scene3dContainer) {
    _minimap = createMinimapHUD(scene3dContainer);
  }

  // 性能监控面板（DOM 层，非 3D 场景）
  _statsView = createStatsView();
  document.body.appendChild(_statsView.dom);

  _startRenderLoop();

  // 异步预加载 gltf 车辆模型（SU7/sedan/suv/truck）
  // 加载完成前用程序化 fallback，完成后新车自动用 gltf
  initModels();

  // 立即设置初始尺寸（否则 renderer 默认 300x150，canvas 看起来空白）
  // 用 ResizeObserver 监听容器变化，比 setTimeout 更可靠
  _initResizeObserver(canvas);
  resize3D();

  // 初始化后立即触发一次相机更新，确保第一帧就能看到场景
  try {
    const store = _director.getStore();
    _syncEnvironment(store);
    const roadGroup = store.isViaduct
      ? _director.getViaductView().getGroup()
      : _director.getRoadView().getRoadGroup();
    _cameraRig.update(store.ego, roadGroup, performance.now());
  } catch (e) {
    console.warn('[vis] Initial camera update failed:', e.message);
  }

  console.log('[vis] 3D scene initialized successfully');
  console.log('[vis] isViaduct:', _director.getStore().isViaduct);
  console.log('[vis] ego:', _director.getStore().ego);

  return _scene;
}

/** 烘焙环境贴图并赋给 scene.environment。
 *  用 PMREMGenerator.fromScene 从场景天空 + 半球光渐变烘成环境贴图。
 *  离线自洽，不依赖外网 HDRI。 */
function _bakeEnvironment(renderer, scene) {
  if (!THREE.PMREMGenerator) {
    console.warn('[vis] PMREMGenerator unavailable, PBR reflections disabled');
    return;
  }
  const pmrem = new THREE.PMREMGenerator(renderer);
  pmrem.compileEquirectangularShader();
  _bakeFromScene(pmrem, scene);
}

/** 回退：用 scene 内的天空 + 灯光烘 PMREM */
function _bakeFromScene(pmrem, scene) {
  const envRT = pmrem.fromScene(scene, 0.04);
  scene.environment = envRT.texture;
  pmrem.dispose();
}

/** 显示初始化错误提示 */
function _showInitError(msg) {
  const el = document.getElementById('scene3d-msg');
  if (el) {
    el.setAttribute('data-init-error', '1');
    el.style.display = '';
    el.style.color = '#f85149';
    el.innerHTML = '<div style="font-size:32px;margin-bottom:10px">⚠</div>' +
      '<div style="color:#f85149;font-size:14px;font-weight:600;margin-bottom:6px">3D 初始化失败</div>' +
      '<div style="color:#8b949e;font-size:11px;font-family:monospace;line-height:1.5;max-width:340px;word-break:break-all">' +
      msg + '</div>';
  }
}

/** 监听 canvas 容器尺寸变化，自动 resize */
function _initResizeObserver(canvas) {
  const container = canvas.parentElement || canvas;
  if (typeof ResizeObserver === 'undefined') return;
  const ro = new ResizeObserver(() => { resize3D(); });
  ro.observe(container);
}

/* ── 世界模型诊断徽标（V-C7 R2 用户可见面，R4 统一排布）────
 * diagnostics warnings/dropped、权威 layout 拉取失败、地图错误、
 * 坏样本拒绝计数、Worker 熔断降级、审计丢弃实体（时效窗内）——
 * 任一异常才显示；正常 fallback 编译不打扰。渲染/展开/排布在
 * hud/WorldDiagBadge.js：位置按横幅/车道诊断/时间轴/HUD/小地图
 * 实测矩形统一派生，组合态不叠压（R3 写死 top:92 与小窗横幅、
 * 车道诊断面板同位互盖）。 */
let _worldDiagBadgeCtl = null;
let _worldDiagLayoutCache = null;
let _worldDiagLayoutAt = 0;
function _relRect(el, hostRect) {
  if (!el || typeof el.getBoundingClientRect !== 'function') return null;
  const style = (typeof globalThis.getComputedStyle === 'function')
    ? globalThis.getComputedStyle(el) : null;
  if (style && (style.display === 'none' || style.visibility === 'hidden')) return null;
  const r = el.getBoundingClientRect();
  if (!r || (r.width === 0 && r.height === 0)) return null;
  return { left: r.left - hostRect.left, top: r.top - hostRect.top,
    right: r.right - hostRect.left, bottom: r.bottom - hostRect.top,
    width: r.width, height: r.height };
}
function _worldDiagLayoutEnv(host) {
  const hostRect = host.getBoundingClientRect();
  const bannerEl = document.getElementById('scene3d-msg');
  const laneEl = document.getElementById('lane-diag-hud');
  const timelineEl = document.getElementById('incident-timeline');
  const hudEl = document.getElementById('drive-hud');
  const minimapEl = document.getElementById('minimap-pip');
  /* R5 障碍集补全：冻结提示框（VC3 vehicle-state-badge 左下）、
   * 图层 chips 条（vis-layer-bar 右上）、showcase 场景说明
   * （topbar）+ 相机 controls、接管 HUD、左上按钮组——排布与
   * 探针共用同一障碍集，不许探针报无叠压而图上压着。 */
  const freezeEl = document.querySelector(
    '[id^="vehicle-state-badge-"]');
  const layerEl = document.getElementById('vis-layer-bar');
  const topbarEl = document.getElementById('topbar');
  const controlsEl = document.getElementById('controls');
  const gameHudEl = document.getElementById('game-hud');
  const extraEls = ['game-toggle', 'lane-diag-toggle',
    'sidebar-toggle-btn'].map((id) => document.getElementById(id));
  return {
    sceneWidth: hostRect.width,
    sceneHeight: hostRect.height,
    banner: (bannerEl && bannerEl.classList &&
        bannerEl.classList.contains('freshness-banner'))
      ? _relRect(bannerEl, hostRect) : null,
    laneDiag: (laneEl && laneEl.classList &&
        laneEl.classList.contains('active'))
      ? _relRect(laneEl, hostRect) : null,
    timeline: _relRect(timelineEl, hostRect),
    hud: (hudEl && !(hudEl.classList && hudEl.classList.contains('hidden')))
      ? _relRect(hudEl, hostRect) : null,
    minimap: _relRect(minimapEl, hostRect),
    freezeBox: _relRect(freezeEl, hostRect),
    layerBar: _relRect(layerEl, hostRect),
    topbar: _relRect(topbarEl, hostRect),
    controls: _relRect(controlsEl, hostRect),
    gameHud: (gameHudEl && gameHudEl.classList &&
        gameHudEl.classList.contains('active'))
      ? _relRect(gameHudEl, hostRect) : null,
    extraObstacles: extraEls.map((el) => _relRect(el, hostRect))
      .filter(Boolean),
    badgeHeight: (() => {
      const b = document.getElementById('world-diag-badge');
      const h = b ? b.getBoundingClientRect().height : 0;
      return h > 0 ? h : 32;
    })(),
  };
}
function _worldDiagBadgeProbe() {
  if (typeof document === 'undefined' || !document.body) return null;
  const host = document.getElementById('scene3d') || document.body;
  const hostRect = host.getBoundingClientRect();
  const env = _worldDiagLayoutEnv(host);
  const badgeEl = document.getElementById('world-diag-badge');
  const detailEl = document.getElementById('world-diag-detail');
  const hintEl = document.getElementById('world-diag-detail-hint');
  const badge = _relRect(badgeEl, hostRect);
  const detail = (detailEl && detailEl.style.display !== 'none')
    ? _relRect(detailEl, hostRect) : null;
  const named = { banner: env.banner, laneDiag: env.laneDiag,
    timeline: env.timeline, hud: env.hud, minimap: env.minimap,
    freezeBox: env.freezeBox, layerBar: env.layerBar,
    topbar: env.topbar, controls: env.controls, gameHud: env.gameHud };
  const overlaps = [];
  const hit = (a, b) => a && b && a.left < b.right && a.right > b.left &&
    a.top < b.bottom && a.bottom > b.top;
  for (const [name, rect] of Object.entries(named)) {
    if (hit(badge, rect)) overlaps.push('badge×' + name);
    if (hit(detail, rect)) overlaps.push('detail×' + name);
  }
  env.extraObstacles.forEach((rect, i) => {
    if (hit(badge, rect)) overlaps.push('badge×extra' + i);
    if (hit(detail, rect)) overlaps.push('detail×extra' + i);
  });
  return {
    freshness: document.body.getAttribute('data-freshness'),
    badgeText: badgeEl ? badgeEl.textContent : null,
    expanded: badgeEl
      ? badgeEl.getAttribute('aria-expanded') === 'true' : null,
    layout: _worldDiagBadgeCtl ? _worldDiagBadgeCtl.layout : null,
    rects: { ...named, extraObstacles: env.extraObstacles,
      badge, detail,
      hint: (hintEl && hintEl.style.display !== 'none')
        ? _relRect(hintEl, hostRect) : null,
      scene: { width: hostRect.width, height: hostRect.height } },
    detailScroll: detailEl ? {
      scrollHeight: detailEl.scrollHeight,
      clientHeight: detailEl.clientHeight,
      scrollable: detailEl.getAttribute('data-scrollable'),
      text: detailEl.textContent,
    } : null,
    overlaps,
  };
}
function _updateWorldDiagBadge(store) {
  if (typeof document === 'undefined' || !document.body) return;
  const host = document.getElementById('scene3d') || document.body;
  if (!_worldDiagBadgeCtl) {
    _worldDiagBadgeCtl = createWorldDiagBadge(document, host);
  }
  /* fetch 错误按当前请求 hash 过滤、地图错误按当前场景 map
   * 过滤（R4：旧版 mapError 不过滤，上一场景地图失败挂到当前
   * 场景徽标）、拒绝计数只报近 30s 窗口、审计丢弃计数带时效
   * 窗、Worker sync-unsupported/恢复验证中同样上徽标。 */
  const audit = store && store.workerTopology;
  const model = buildWorldDiagModel({
    diagnostics: store && store.worldDiagnostics,
    fetchError: getWorldLayoutFetchError(
      store ? store.worldLayoutRequestedHash : undefined),
    mapError: getMapDataFetchError(
      resolveMapId(store ? store.scenarioName : '') || ''),
    rejectedRecent: getDeadReckonRejectedRecent(),
    worker: getWorkerBridgeState(),
    droppedEntities: audit ? audit.droppedEntities : 0,
    droppedEntitiesAgeMs: audit && Number.isFinite(audit.at)
      ? Date.now() - audit.at : Infinity,
  });
  if (!model.text) { _worldDiagBadgeCtl.update(model, null); return; }
  /* 排布实测节流 250ms：每帧 getBoundingClientRect/getComputedStyle
   * 会强制回流；面板开关/横幅出现最迟 250ms 跟随，徽标文本
   * 变化时立即重测。 */
  const nowMs = Date.now();
  if (!_worldDiagLayoutCache || nowMs - _worldDiagLayoutAt > 250) {
    _worldDiagLayoutCache = _worldDiagLayoutEnv(host);
    _worldDiagLayoutAt = nowMs;
  }
  _worldDiagBadgeCtl.update(model, _worldDiagLayoutCache);
}

/** diagnostics 全面复位（R4 dispose 面）：徽标 DOM/展开态、审计
 * 调度（在途结果作废）、拒绝计数、store 审计结果一并清，
 * 切场景/重 init/HMR 不带旧降级。director.dispose 另清 store
 * 与拒绝计数；本函数供 main 生命周期与探针调用。 */
export function resetWorldDiagnostics() {
  if (_worldDiagBadgeCtl) {
    _worldDiagBadgeCtl.dispose();
    _worldDiagBadgeCtl = null;
  }
  _worldDiagLayoutCache = null;
  _worldDiagLayoutAt = 0;
  _auditScheduler.reset();
  _lastAuditPayload = null;
  _lastHalfOpenTryMs = 0;
  resetDeadReckonRejected();
  if (_director) {
    const store = _director.getStore();
    if (store) store.workerTopology = null;
  }
}

/** 渲染循环 */
let _frameCount = 0;
let _lastRenderErr = null;

function _startRenderLoop() {
  let _lastFrameTime = 0;

  function loop(timestamp) {
    requestAnimationFrame(loop);
    // 标签页隐藏时跳过渲染（节省 GPU）
    if (document.hidden) return;
    if (_renderPaused) {
      if (_perfMonitor) _perfMonitor.setActive(false);
      return;
    }
    // observe 工作区不可见时降帧到 10fps（Analyze/Operate 工作区）
    const isObserve = document.body.getAttribute('data-workspace') !== 'analyze' &&
                      document.body.getAttribute('data-workspace') !== 'operate';
    // 3D 不可见（非 observe，主动降帧省 GPU）时，PHM 不参与降档判定，
    // 否则"主动降帧的低 FPS"会被误判为卡顿 → 自动降档关后处理 → 画质永久变差。
    if (_perfMonitor) _perfMonitor.setActive(isObserve);
    /* 可见时不做帧率节流：跟随显示器刷新率（60/100/144Hz）满帧渲染。
     * 旧的 minInterval=16.67ms 节流在 60Hz 屏上与 rAF 帧间隔(~16.6ms)
     * 临界竞争——delta 略小于阈值的帧被跳过 → 下一帧间隔变 33ms →
     * 规律性半帧率抖动（"一顿一顿"的前端成分之一）；在 100Hz+ 屏上
     * 则把帧率封死在 ~50fps。节流只保留给 3D 不可见的工作区。 */
    if (!isObserve && timestamp - _lastFrameTime < 100) return; // 10fps when hidden
    const dtSec = _lastFrameTime > 0
      ? Math.min(0.1, (timestamp - _lastFrameTime) / 1000) : 1 / 60;
    _lastFrameTime = timestamp;

    if (!_ready) return;

    try {
      const now = performance.now();
      const store = _director.getStore();
      /* 把当前相机模式透传给各 View（轨迹等需按 BEV/透视调整视觉尺度） */
      store.isBev = _cameraRig.isBev();
      _syncEnvironment(store);
      const roadGroup = store.isViaduct
        ? _director.getViaductView().getGroup()
        : _director.getRoadView().getRoadGroup();

      // ── 死推算：每帧 advance 平滑位置，弥补 SSE 5Hz 离散数据 ──
      // 架构升级：tickAnimation 内部走 Layer 树递归 update ——
      // agent 层 (vehicle) + infra 层 (trafficLight, etcGate) 都由它驱动，
      // 不再单独调 _director.getVehicleView().update(store, now)。
      /* F0-C3 新鲜度五态（app.js 写 body[data-freshness]）：stale/
       * disconnected/unknown 时导演冻结位姿不假活推进；属性缺失
       * 按 unknown 冻结（展厅/地图预览须显式声明 demo，不默认 live）。 */
      const _freshAttr = (typeof document !== 'undefined' && document.body)
        ? (document.body.getAttribute('data-freshness') || 'unknown')
        : 'unknown';
      _director.tickAnimation(now, _freshAttr);
      // 帧绑定 DOM 同步（R5）：与五面 view 同 tick 把真 frameId
      // 写到 body/横幅/HUD dataset，截图 probe 单次 evaluate
      // 读到的五面+横幅+HUD 必同值；无真帧写空不编造。
      if (typeof document !== 'undefined' && document.body) {
        const fid = (store.frameId === null || store.frameId === undefined)
          ? '' : String(store.frameId);
        document.body.dataset.frameId = fid;
        const _banner = document.getElementById('scene3d-msg');
        if (_banner) _banner.dataset.frameId = fid;
        const _hud = document.getElementById('drive-hud');
        if (_hud) _hud.dataset.frameId = fid;
      }
      _updateWorldDiagBadge(store);

      // 太阳阴影相机跟随 ego（仅当开启阴影时）
      if (_renderer && _renderer.shadowMap && _renderer.shadowMap.enabled) {
        updateSunShadow(_lights, store.ego);
      }

      _cameraRig.update(store.ego, roadGroup, now);

      const activeCam = _cameraRig.getActiveCamera();

      // 天空穹顶跟随相机 + 雨粒子动画（真实帧间 dt，高刷屏下速度不失真）
      // 雨效非动画冻结隐藏（R5）：stale/disconnected/unknown
      // 雨雪粒子与闪电不假活。
      _skyEnv.tick(dtSec, activeCam,
        _freshAttr === 'live' || _freshAttr === 'demo');

      // BEV（正交）GTAO 由 _syncPostProc 关掉（正交不兼容），但保留
      // Bloom+SMAA → 车道线/车灯在 BEV 下也有辉光。low/ultra 仍走旁路。
      const noPost = _perfTier === 'low' || _perfTier === 'ultra';
      /* 每帧渲染前手动清零一次 draw call / 三角形计数。
       * renderer.info.autoReset 已在 createRenderer 里关掉（见那里的注释）：
       * 开后处理时 composer 内部每趟 pass 各调一次 renderer.render()，若让 three
       * 自动清零，本帧结束时只剩最后一趟 OutputPass 的 1 draw / 1 tri。 */
      _renderer.info.reset();
      if (noPost) {
        _renderer.render(_scene, activeCam);
      } else {
        renderFrame(_renderer, _composer, _scene, activeCam);
      }
      _frameCount++;
      if (_perfMonitor) _perfMonitor.tickFrame();   // 供给 PHM watchdog 采样

      // 小地图是独立 Canvas 的完整重绘；它不需要与 60/120Hz 3D 同步。
      // 固定 30Hz 可消除它与 WebGL/DOM 同帧重绘造成的主线程尖峰。
      if (_minimap && now - _lastMinimapDrawMs >= MINIMAP_INTERVAL_MS) {
        _minimap.draw(store);
        _lastMinimapDrawMs = now;
      }

      // 性能监控面板（每 500ms 更新一次 DOM）
      if (_statsView) {
        _statsView.update(_renderer);
      }
    } catch (err) {
      console.error('[vis] render loop error:', err);
      _lastRenderErr = err;
    }
  }
  loop();
}

// 调试接口（挂到 window 方便控制台诊断）
if (typeof window !== 'undefined') {
  let _wireframeMode = false;
  let _fpsTimes = [];

  window.__vis = {
    get scene() { return _scene; },
    get renderer() { return _renderer; },
    get camera() { return _cameraRig ? _cameraRig.getActiveCamera() : null; },
    get director() { return _director; },
    get skyEnv() { return _skyEnv; },
    get ready() { return _ready; },
    get frameCount() { return _frameCount; },
    get lastError() { return _lastRenderErr; },
    get wireframe() { return _wireframeMode; },
    /** 获取渲染性能统计：calls(Draw Call), triangles, geometries, textures */
    get perf() {
      const info = getRendererInfo(_renderer);
      if (!info) return null;
      const now = performance.now();
      _fpsTimes.push(now);
      _fpsTimes = _fpsTimes.filter(t => now - t < 1000);
      return { ...info, fps: _fpsTimes.length };
    },
    /** 获取当前场景状态 */
    get store() {
      return _director ? _director.getStore() : null;
    },
    /** 获取道路组 */
    get roadGroup() {
      return _director ? _director.getRoadView().getRoadGroup() : null;
    },
    /** 获取相机位置和朝向 */
    get cameraInfo() {
      const cam = _cameraRig ? _cameraRig.camera : null;
      if (!cam) return null;
      return {
        pos: { x: cam.position.x, y: cam.position.y, z: cam.position.z },
        fov: cam.fov,
        near: cam.near,
        far: cam.far
      };
    },
    /** 获取实体列表 */
    get entities() {
      const store = _director ? _director.getStore() : null;
      return store ? store.entities : [];
    },
    /** 获取 ego 状态 */
    get ego() {
      const store = _director ? _director.getStore() : null;
      return store ? store.ego : null;
    },
    /** 重置渲染统计 */
    resetPerf() { resetRendererInfo(_renderer); },
    /** Worker 真路径探针：经真 Worker 往返一帧拓扑载荷（降级时
     *  返回同步结果 + mode 明示，不冒充 worker）。 */
    async workerProbe() {
      const payload = { metrics: { scene: {
        scenario_name: 'worker_probe', ego: { x: 1, y: 0 },
        road_network: { edges: [{ id: 0, name: 'probe', type: 'urban', lanes: 2,
          lane_width: 3.5, length: 100, nodes: [[0, 0, 0], [50, 1, 0], [100, 0, 0]] }] },
        entities: [],
      } } };
      const before = getWorkerBridgeState();
      /* 探针载荷极小，显式同步兜底保持探针口径（降级时返回
       * 同步结果 + mode 明示）；生产审计路径不用此档。 */
      const result = await processTopologyAsync(payload,
        { fallbackToSync: true });
      return { before, after: getWorkerBridgeState(),
               ok: !!(result && result.ok), roadHash: result && result.roadHash };
    },
    get workerState() { return getWorkerBridgeState(); },
    get worldDiagnostics() {
      const store = _director ? _director.getStore() : null;
      const layout = store ? store.worldLayout : null;
      const count = (arr) => Array.isArray(arr) ? arr.length : null;
      return {
        diagnostics: store ? store.worldDiagnostics : null,
        /* 权威 layout 上图探针（R3）：source + 上图 hash + 请求
         * hash + 核心数组计数同轮可查，徽标消失与之对账。 */
        source: store ? store.worldLayoutSource : '',
        layoutHash: store ? store.worldLayoutHash : '',
        requestedHash: store ? store.worldLayoutRequestedHash : '',
        authoritativeOnMap: !!(store && layout &&
          store.worldLayoutSource === 'world_engine' &&
          store.worldLayoutHash &&
          store.worldLayoutHash === store.worldLayoutRequestedHash),
        layoutCounts: layout ? {
          poles: count(layout.poles), trees: count(layout.trees),
          barrierPosts: count(layout.barriers && layout.barriers.posts),
          barrierSpans: count(layout.barriers && layout.barriers.spans),
          signs: count(layout.signs), props: count(layout.props),
        } : null,
        fetchError: getWorldLayoutFetchError(
          store ? store.worldLayoutRequestedHash : undefined),
        mapError: getMapDataFetchError(
          resolveMapId(store ? store.scenarioName : '') || ''),
        rejectedSamples: getDeadReckonRejectedCount(),
        rejectedRecent: getDeadReckonRejectedRecent(),
        worker: getWorkerBridgeState(),
        workerTopology: store ? store.workerTopology : null,
        /* demo 探针补（R5）：showcase 无 store.freshness 时回退
         * body 属性，demo 态探针不再全 null 与图面对不上。 */
        freshness: (store && store.freshness) ||
          (document.body
            ? document.body.getAttribute('data-freshness') : null),
        badge: _worldDiagBadgeProbe(),
      };
    },
    /** 徽标排布探针（R5）：障碍集与排布同源，含冻结框/图层
     * chips/场景说明矩形、徽标/详情矩形、叠压清单、详情
     * 滚动指标——截图证据与排布判定用同一份数对账。 */
    get worldDiagLayout() { return _worldDiagBadgeProbe(); },
    /** ego 标签探针：次级文本/尺度/降级标记（近机位可读对账）。 */
    get egoLabel() {
      let found = null;
      if (_scene) {
        _scene.traverse((o) => {
          if (!found && o.userData && Array.isArray(o.userData.labels)) {
            found = o.userData.labels.find((l) => l.key === 'ego') || null;
          }
        });
      }
      return found;
    },
    /** 手动渲染一帧（调试用） */
    debugRender() {
      if (!_renderer || !_scene) return 'no renderer/scene';
      try {
        _renderer.render(_scene, _cameraRig.camera);
        return 'rendered ok, frame=' + _frameCount;
      } catch (e) {
        return 'render failed: ' + e.message;
      }
    },
    /** 切换 wireframe 模式 */
    toggleWireframe() {
      _wireframeMode = !_wireframeMode;
      _scene.traverse(o => {
        if (o.material && !o.material.isSpriteMaterial) {
          o.material.wireframe = _wireframeMode;
        }
      });
      return 'wireframe ' + (_wireframeMode ? 'ON' : 'OFF');
    },
    /** 打印场景层级 */
    printHierarchy(root, depth = 0) {
      const obj = root || _scene;
      if (!obj) return;
      const prefix = '  '.repeat(depth);
      const type = obj.type || 'Object3D';
      const name = obj.name || '(unnamed)';
      console.log(prefix + type + (name ? ' "' + name + '"' : ''));
      if (obj.children) {
        obj.children.forEach(c => this.printHierarchy(c, depth + 1));
      }
    },
    /** 显示/隐藏道路 */
    toggleRoad(show) {
      const rg = this.roadGroup;
      if (!rg) return 'no road group';
      rg.visible = show !== false;
      return 'road ' + (rg.visible ? 'SHOWN' : 'HIDDEN');
    },
    /** 显示/隐藏所有 NPC */
    toggleNPCs(show) {
      const store = this.store;
      if (!store) return 'no store';
      const vv = _director ? _director.getVehicleView() : null;
      if (vv) {
        const npcPool = vv.getNPCPool ? vv.getNPCPool() : null;
        if (npcPool) {
          npcPool.forEach(npc => { npc.visible = show !== false; });
          return 'NPCs ' + (show !== false ? 'SHOWN' : 'HIDDEN');
        }
      }
      return 'no NPC pool';
    },
    /** 重置相机位置 */
    resetCamera() {
      if (_cameraRig) _cameraRig.reset(this.roadGroup);
      return 'camera reset';
    },
    /** 设置相机模式 */
    setCameraMode(mode) {
      if (_cameraRig) _cameraRig.setMode(mode);
      return 'camera mode: ' + mode;
    },
    /** 显示当前渲染器配置 */
    get rendererConfig() {
      if (!_renderer) return null;
      return {
        pixelRatio: _renderer.getPixelRatio(),
        shadowMapEnabled: _renderer.shadowMap.enabled,
        shadowMapType: _renderer.shadowMap.type === THREE.PCFSoftShadowMap ? 'PCFSoft'
                     : _renderer.shadowMap.type === THREE.PCFShadowMap ? 'PCF' : 'basic',
        antialias: true,
        toneMapping: 'ACESFilmic',
        outputEncoding: 'sRGB'
      };
    },
    /** 强制重渲染 */
    forceResize() { resize3D(); },
    /** 清除所有错误 */
    clearErrors() { _lastRenderErr = null; },
    /** 测量帧间隔分布（诊断"平均10ms却一卡一卡"的真实抖动源）。
     *  采样 N 帧 rAF 间隔，返回直方图 + 最大/中位/平均。卡顿往往不是
     *  平均帧率问题，而是偶发大间隔（GC/后处理/阴影重建）——这个直方图
     *  能直接暴露 spike 的分布和频率。 */
    frameHistogram(n) {
      const frames = (n && n > 0) ? n : 300;
      return new Promise(function(resolve) {
        let last = performance.now();
        const gaps = [];
        let count = 0;
        function sample() {
          const now = performance.now();
          gaps.push(now - last);
          last = now;
          count++;
          if (count < frames) requestAnimationFrame(sample);
          else {
            const sorted = gaps.slice().sort(function(a, b) { return a - b; });
            const sum = gaps.reduce(function(a, b) { return a + b; }, 0);
            const avg = sum / gaps.length;
            const median = sorted[Math.floor(sorted.length / 2)];
            const max = sorted[sorted.length - 1];
            // 直方图分桶：<17, 17-20, 20-25, 25-33, 33-50, 50-100, >100ms
            const buckets = [0, 0, 0, 0, 0, 0, 0];
            const LABELS = ['<17', '17-20', '20-25', '25-33', '33-50', '50-100', '>100'];
            gaps.forEach(function(g) {
              if (g < 17) buckets[0]++;
              else if (g < 20) buckets[1]++;
              else if (g < 25) buckets[2]++;
              else if (g < 33) buckets[3]++;
              else if (g < 50) buckets[4]++;
              else if (g < 100) buckets[5]++;
              else buckets[6]++;
            });
            const hist = LABELS.map(function(label, i) {
              return label + 'ms: ' + buckets[i] + (buckets[i] ? ' (' + Math.round(buckets[i] / gaps.length * 100) + '%)' : '');
            }).join('\n');
            console.log('[vis] frame histogram (' + frames + ' frames):');
            console.log('  avg=' + avg.toFixed(1) + 'ms  median=' + median.toFixed(1) + 'ms  max=' + max.toFixed(0) + 'ms');
            console.log(hist);
            resolve({ avg, median, max, hist, gaps });
          }
        }
        requestAnimationFrame(sample);
      });
    }
  };
}

/** 调整大小。不传参数时自动从 canvas 父容器读取尺寸。 */
export function resize3D(width, height) {
  if (!_renderer || !_cameraRig) return;
  if (width === undefined || height === undefined) {
    const canvas = _renderer.domElement;
    const container = canvas ? canvas.parentElement : null;
    if (container) {
      const rect = container.getBoundingClientRect();
      width = rect.width || container.clientWidth || window.innerWidth;
      height = rect.height || container.clientHeight || window.innerHeight;
    } else {
      width = window.innerWidth;
      height = window.innerHeight;
    }
  }
  if (width <= 0 || height <= 0) return;  // 容器还没渲染出来
  resize(_renderer, _composer, _cameraRig.camera, width, height);
  // 同步更新 BEV 正交相机视锥（透视/Composer 已由上面的 resize 处理）
  if (_cameraRig && _cameraRig.resize) _cameraRig.resize(width, height);
}

/* ── Worker 生产接线（R3 真接线，R4 调度口径）────────────────
 * 路网/实体内容变化时把拓扑载荷经 processTopologyAsync 送
 * Worker 做指纹+实体去重审计，结果写 store.workerTopology 供
 * 徽标/探针消费。调度在 core/TopologyAudit.js：内容键 hash
 * （场景+路网内容+实体签名）触发、单飞合并最新、1s 节流、
 * 20s 周期复审（徽标计数时效窗 30s 内不断档）。Worker 超时/
 * 出错不主线程重算（syncFallback:'unsupported'，仅环境不
 * 支持 Worker 时同步），失败旧审计不刷新时间戳、计数过期
 * 清零，降级由 Worker 徽标明示。逐帧实体流本身不等待审计，
 * 导演同步更新不被审计阻塞。 */
let _lastAuditPayload = null;
let _lastHalfOpenTryMs = 0;
const _auditScheduler = createTopologyAuditScheduler({
  process: (payload) => processTopologyAsync(payload,
    { syncFallback: 'unsupported' }),
  onResult: (result, meta) => {
    if (!_director) return;
    _director.getStore().workerTopology = {
      roadHash: result && result.roadHash ? result.roadHash : '',
      droppedEntities: result && Number.isFinite(result.droppedEntities)
        ? result.droppedEntities : 0,
      scenarioName: meta.scenario || '',
      mode: getWorkerBridgeState().mode,
      at: Date.now(),
    };
  },
  onError: () => { /* 降级徽标 + 时效窗过期明示，不伪造审计结果 */ },
});
function _auditTopologyViaWorker(topoData, force) {
  if (!_director || !topoData || typeof topoData !== 'object') return;
  const frame = (topoData.metrics && topoData.metrics.scene) || topoData.scene || topoData;
  if (!frame || typeof frame !== 'object') return;
  const rn = frame.road_network || frame.roads || null;
  const scenario = frame.scenario_name || '';
  const entities = Array.isArray(frame.entities) ? frame.entities : [];
  if (!rn && !force) return;
  const payload = { metrics: { scene: {
    scenario_name: scenario,
    road_network: rn,
    ego: frame.ego || null,
    entities,
    trajectory_path: frame.trajectory_path || null,
  } } };
  _lastAuditPayload = payload;
  _auditScheduler.submit(
    auditContentKey(scenario, rn, entities), payload, { scenario }, !!force);
}

/** 每帧更新（app.js 调用） */
export function update3D(topoData) {
  if (!_director) return;
  _lastTopoData = topoData;
  _director.update(topoData);
  _auditTopologyViaWorker(topoData, false);
  /* 半开恢复：冷却过后无路网变化也要重试一帧验证，徽标常驻
   * 到成功帧消失（5s 节流防每帧拉起）。 */
  const workerState = getWorkerBridgeState();
  if (workerState.halfOpenReady && _lastAuditPayload &&
      Date.now() - _lastHalfOpenTryMs > 5000) {
    _lastHalfOpenTryMs = Date.now();
    _auditTopologyViaWorker(_lastTopoData, true);
  }
}

/**
 * 设置 topology 数据（app.js setTopoData fan-out）。
 * 流畅专题：原先 setTopoData 直接调 update3D → _director.update，而
 * app.js updateAll 又单独 safeCall('scene3d', update3D) 再调一次，导致
 * 每个 SSE tick 触发两次 _director.update（双倍 CPU + store.entities 重写
 * 双倍 GC）。现改为只缓存数据引用，director 更新统一由 update3D 单点驱动。
 * _lastTopoData 仍在这里刷新，方便调试 / 未来读侧使用。
 */
export function setTopoData(data) {
  _lastTopoData = data;
}

/** 场景是否就绪 */
export function sceneReady() {
  return _ready;
}

export function setRenderPaused(paused) {
  _renderPaused = paused === true;
  if (_perfMonitor) _perfMonitor.setActive(!_renderPaused);
}

/** 车道诊断叠加层开关（app.js 的 K 键 / 场景视图 checkbox / ?lanediag=1）。
 *  返回是否成功切到目标状态（scene 未就绪时返回 false，不抛错）。 */
export function setLaneDiagVisible(on) {
  const view = _director ? _director.getLaneDiagView() : null;
  if (!view || typeof view.setVisible !== 'function') return false;
  view.setVisible(on);
  return true;
}

// scene3d 已在模块顶部 export let 声明，init3DScene 里赋值

/** 切换视角 */
export function setCameraMode(mode) {
  if (_cameraRig) _cameraRig.setMode(mode);
  _syncPostProc();   // BEV 切走 GTAO，其余视角按档位恢复
  _applySceneStyle(mode);  // BEV 升级 SR 科技风，其余视角恢复写实风
}

/** 应用场景风格：BEV（升级后的 SR 视角）用科技风，其余视角保持写实风。
 *  通过各 View 暴露的 setter 动态改材质，不建两套场景、不污染原 3D 界面。
 *  风格参数全部来自 theme/roadStyle.js 的 STYLE 表（换肤即换表）。 */
function _applySceneStyle(mode) {
  if (!_director) return;
  const style = STYLE[mode === 'bev' ? 'sr' : 'real'];
  if (!style) return;
  // 标线发光：SR/BEV 抬高 emissive 配合 Bloom 出霓虹辉光，透视恢复 0（写实）
  const road = _director.getRoadView();
  if (road && road.setMarkingEmissive) {
    road.setMarkingEmissive(style.markingEmissiveWhite, style.markingEmissiveYellow);
  }
  // 地面：SR/BEV 深色冷底，透视还原纯纹理
  const ground = _director.getGroundView();
  if (ground && ground.setTechMode) ground.setTechMode(!!style.groundTint);
  // Bloom：SR/BEV 激进（标线辉光），透视保守
  setBloomTech(style.bloomTech);
}

/** 重置相机 */
export function resetCamera() {
  if (_cameraRig && _director) {
    const store = _director.getStore();
    const roadGroup = store.isViaduct
      ? _director.getViaductView().getGroup()
      : _director.getRoadView().getRoadGroup();
    _cameraRig.reset(roadGroup);
  }
}

/** 重置 Map 视角 */
export function resetMapView() {
  resetCamera();
}

/** orbit 预览：切换左键动作（rotate/pan），键盘快捷键用（见 mapPreview.js） */
export function setOrbitLeftAction(action) {
  if (_cameraRig) return _cameraRig.setOrbitLeftAction(action);
  return 'rotate';
}

/** 同步档位到 store（视图可读：TrajectoryView 低档跳过装饰性加法混合层） */
function _syncPerfTier() {
  if (_director) _director.getStore().perfTier = _perfTier;
}

/** 设置性能档位 */
export function setPerfTier(tier) {
  if (!tier || !['low', 'medium', 'high', 'ultra'].includes(tier)) return;
  _perfTier = tier;
  if (_perfMonitor) _perfMonitor.pause();   // 手动设档后暂停自动降级，避免被覆盖
  _applyPerfTier(tier);
  _syncPerfTier();

  /* 手动设档后重置分辨率，避免曾降到 ultra 的低分辨率残留 */
  if (!_renderer) return;
  if (tier === 'ultra') setResolutionScale(_renderer, 0.5);
  else setResolutionScale(_renderer, 1);
}

/* 应用性能档位到渲染器/灯光/后处理。
 * 关键：low/ultra 档「禁用 composer 直接渲染」—— 这是真正的降级，
 * 之前只关阴影/降 DPR 却仍每帧跑 GTAO+Bloom+SMAA，等于没降。 */
function _applyPerfTier(tier) {
  if (!_renderer || !_lights || !_lights.sun) return;

  const isLow = tier === 'low';
  const isUltra = tier === 'ultra';
  const isMedium = tier === 'medium';
  const noPost = isLow || isUltra;   // 禁用整个后处理管线

  /* 阴影：low/ultra 关，medium 2048，high 4096 */
  _renderer.shadowMap.enabled = !noPost;
  const shadowSize = isMedium ? 2048 : 4096;
  const sun = _lights.sun;
  if (sun.shadow.mapSize.x !== shadowSize) {
    sun.shadow.mapSize.set(shadowSize, shadowSize);
    if (sun.shadow.map) sun.shadow.map.dispose();
    sun.shadow.map = null;   // 强制重建阴影贴图
  }

  /* DPR：low/ultra=1，medium/high=min(dpr,1.5) */
  _renderer.setPixelRatio(noPost ? 1 : Math.min(window.devicePixelRatio, 1.5));

  /* ultra 额外压低渲染分辨率（0.5x），CSS 拉伸到全屏 —— 最后兜底 */
  if (isUltra) setResolutionScale(_renderer, 0.5);

  /* 后处理：low/ultra 禁用整个 composer（直接渲染），medium/BEV 关 GTAO
   * 保留 Bloom+SMAA（见 _syncPostProc） */
  _syncPostProc();
}

/* ── PHM 降级/上报回调（由 PerfMonitor watchdog 驱动）──
 * watchdog 用独立 setInterval，即使 rAF 被 GPU 卡死仍能采样降级。 */

/** 自动降级：连续 3 个 1s 窗口 <30fps → 降一档（high→medium→low→ultra） */
function _onPhmDowngrade(fps) {
  const next = _perfTier === 'high' ? 'medium'
            : _perfTier === 'medium' ? 'low'
            : _perfTier === 'low' ? 'ultra' : null;
  if (!next) return;   // 已到最低档 ultra，不再降
  _perfTier = next;
  _applyPerfTier(next);
  _syncPerfTier();
  console.warn(`[vis] PHM: FPS ${fps.toFixed(0)} < 30 for 3s — downgraded to '${next}'`);
}

/** 上报可视化健康到后端（POST /api/vis/health），每 5s 节流一次 */
function _onPhmReport(stats) {
  const now = performance.now();
  if (now - _lastReportTs < 5000) return;
  _lastReportTs = now;
  try {
    const body = JSON.stringify({
      fps: Math.round(stats.fps),
      tier: _perfTier,
      drawCalls: stats.drawCalls,
      jank: stats.jank,
      ts: Date.now(),
    });
    fetch('/api/vis/health', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body,
      keepalive: true,   // 页面关闭时仍尽量送达
    }).catch(() => { /* 后端不可达时静默，不影响渲染 */ });
  } catch (e) { /* 忽略 */ }
}

/** 调试相机（占位，Phase 3 实现） */
export function setDebugCam(mode) {
  setCameraMode(mode);
}

/** 关闭 NPC 详情面板（占位，Phase 3 实现） */
export function closeNPCDetail() {
  // Phase 3 VehicleView 实现 NPC 详情面板后补全
}

/** 切换性能监控面板可见性 */
export function togglePerfOverlay() {
  if (!_statsView) return false;
  const el = _statsView.dom;
  el.style.display = el.style.display === 'none' ? '' : 'none';
  return el.style.display !== 'none';
}
/** 切换小地图可见性 */
export function toggleMinimap() {
  if (!_minimap) return false;
  _minimap.toggle();
  return _minimap.isVisible();
}

/** M5: 设置 SR 世界模型图层可见性 */
export function setLayerVisibility(key, val) {
  if (_director) {
    _director.setLayerVisibility(key, val);
  }
}

/** M5: 获取 SR 世界模型图层可见性 */
export function getLayerVisibility(key) {
  if (_director) {
    const store = _director.getStore();
    return store && store.layerVisibility ? store.layerVisibility[key] : true;
  }
  return true;
}

/** 感知覆盖层数据源：gt / perception / diff（只影响覆盖层，不改世界真值） */
export function setPerceptionMode(mode) {
  if (!_director) return;
  const store = _director.getStore();
  if (!store) return;
  store.perceptionMode = ['gt', 'perception', 'diff'].includes(mode) ? mode : 'diff';
}

export function getPerceptionMode() {
  if (_director) {
    const store = _director.getStore();
    return (store && store.perceptionMode) || 'diff';
  }
  return 'diff';
}

if (typeof window !== 'undefined') {
  window.visApp = window.visApp || {};
  window.visApp.setLayerVisibility = setLayerVisibility;
  window.visApp.getLayerVisibility = getLayerVisibility;
  window.visApp.setPerceptionMode = setPerceptionMode;
  window.visApp.getPerceptionMode = getPerceptionMode;
}

export { initWorkerBridge, processTopologyAsync, isWorkerSupported, getWorkerBridgeState };
