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

import { createRenderer, createComposer, renderFrame, resize, getRendererInfo, resetRendererInfo, setComposerGTAOPassEnabled, setResolutionScale, getResolutionScale, resetResolutionScale, isSoftwareRenderer, setBloomTech, tierSpec, isPerfTier, DEFAULT_PERF_TIER, getComposerPassState, refreshMaterialsForShadowToggle, disposeComposer, attachContextLossHandlers, collectDecorMeshes, applyDecorVisibility } from './core/Renderer.js';
import { createCameraRig, bevEgoMarkerState, bevHintPresentation, BEV_HINT_COLLAPSE_MS } from './core/CameraRig.js';
import { createLighting, updateSunShadow } from './core/Lighting.js';
import { createSkyEnv } from './core/SkyEnv.js';
import { PerfMonitor, PHM_DEFAULTS, ReportFailureTracker } from './core/PerfMonitor.js';
import { createSceneDirector } from './director/SceneDirector.js';
import { initModels } from './view/VehicleView.js';
import { createStatsView, resolveStatsVisibility, STATS_STORAGE_KEY } from './view/StatsView.js';
import { createMinimapHUD } from './MinimapHUD.js';
import { STYLE } from './theme/roadStyle.js';
import { UI, FONT, tokenRgba } from './theme/tokens.js';
import { reportDiagEvent, resolveDiag } from '../diag.js'; // F0-C4 诊断中心
import { initWorkerBridge, processTopologyAsync, isWorkerSupported, getWorkerBridgeState } from './core/WorkerBridge.js';
import { getWorldLayoutFetchError, getWorldLayoutFetchErrorForBanner } from './model/WorldLayoutClient.js';
import { getDeadReckonRejectedCount, getDeadReckonRejectedRecent, resetDeadReckonRejected } from './core/DeadReckon.js';
import { buildWorldDiagModel } from './hud/WorldDiag.js';
import { createWorldDiagBadge } from './hud/WorldDiagBadge.js';
import { getMapDataFetchError, resolveMapId } from './model/MapData.js';
import { createTopologyAuditScheduler, auditContentKey }
  from './core/TopologyAudit.js';
import { parseSplatParams, attachSplatBackdrop }
  from './world/SplatBackdrop.js';

// ── 模块级状态（只此一处，取代旧架构 51 个 let）──
let _scene = null;
let _renderer = null;
let _composer = null;
let _cameraRig = null;
let _obstacleBoxes = [];
let _obstacleKey = '';
let _lights = null;
let _lastEnvironmentKey = '';
let _skyEnv = null;
let _director = null;
let _splatBackdrop = null;
let _ready = false;
let _lastTopoData = null;
let _statsView = null;
let _lastMinimapDrawMs = 0;
let _renderPaused = false;
/* 小地图 10Hz 足够（ego 箭头/路网平移），30Hz 2D canvas 重绘与
 * WebGL canvas 同屏合成在无头 SwiftShader 下偶发右下 tile 洞
 * （p2p 蓝矩形）；降频减少合成失效面。 */
const MINIMAP_INTERVAL_MS = 1000 / 10;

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
let _perfTier = DEFAULT_PERF_TIER;    // 当前生效档位（PHM 可在此与上限之间自动调）
let _perfCeiling = DEFAULT_PERF_TIER; // 用户选定的上限档位（PHM 绝不越过）
let _perfSpec = tierSpec(DEFAULT_PERF_TIER);  // 生效档规格缓存（渲染循环消费）
let _decorMeshes = []; // 装饰网格缓存（90 帧刷新，见渲染循环）
let _perfSource = 'default';    // default | user | phm | software
let _perfMonitor = null;
let _contextLost = false;
let _lastNonBevMode = 'chase';  // switchSceneView('3d') 回到切 BEV 前的视角，不强制 chase
let _detachContextHandlers = null;
let _rafId = 0;
let _resizeObserver = null;
let _canvas = null;

/** 档位变化通知 UI（observe）：自动降档/软件渲染启动不许让下拉框
 * 继续显示旧档。来源单源 _perfSource（user 对外报 manual 与
 * observe 徽章口径对齐），detail 带 ceiling 供对账。 */
function _emitPerfTier() {
  const source = _perfSource === 'user' ? 'manual' : _perfSource;
  if (typeof window !== 'undefined' && typeof window.dispatchEvent === 'function') {
    window.dispatchEvent(new CustomEvent('flowboard:perf-tier', {
      detail: { tier: _perfTier, ceiling: _perfCeiling, source },
    }));
  }
}

export function getPerfTier() { return _perfTier; }
let _softwareRenderer = false;
export function isSoftwareRendererActive() { return _softwareRenderer; }
export function getPerfTierSource() {
  return _perfSource === 'user' ? 'manual' : _perfSource;
}
let _lastReportTs = 0;   // 上报节流：每 5s 最多上报一次可视化健康
const _reportFailures = new ReportFailureTracker();  // 上报失败计数/限频告警

/** 暴露 scene 对象（app.js 直接 import scene3d）*/
export let scene3d = null;

/** 同步后处理 pass 状态：档位 + 相机模式共同决定 GTAO。
 *  档位：medium 关 GTAO（最贵一趟），low/ultra 整条管线禁用。
 *  相机：BEV（正交）与 GTAO 不兼容，切过去时关 GTAO；其余视角按档位。
 *  在 _applyPerfTier 与 setCameraMode 两处调用，保证切档/切视角后状态一致。 */
function _syncPostProc() {
  if (!_composer) return;
  const spec = _perfSpec;
  const bev = !!( _cameraRig && _cameraRig.isBev() );
  // BEV 正交整条 composer 旁路直渲（renderFrame 按相机类型判定，
  // composer 的 pass 绑死透视相机）；GTAO 开关仍按档位同步，
  // 切回透视时状态即正确。low/ultra 规格里 gtao 本就为 false。
  setComposerGTAOPassEnabled(_composer, spec.gtao && !bev);
}

// ── 导出给 app.js 的接口 ──

/** 初始化 3D 场景 */
export function init3DScene(canvas) {
  /* 全段失败清理：_ready 置位之后的创建段（档位/PHM/小地图/
   * Stats/渲染循环/模型/RO）任一抛错都全复位可重试——旧实现
   * 只清 _ready 之前的两段，后段失败 _ready=true 半成品残留，
   * 幂等守卫让重试永远返回坏场景。 */
  try {
    return _init3DSceneInner(canvas);
  } catch (err) {
    console.error('[vis] init failed, full cleanup for retry:', err);
    _cleanupFailedInit();
    try { _showInitError('场景初始化失败: ' + (err && err.message)); } catch (_e) { /* 提示失败不挡复位 */ }
    return null;
  }
}

function _init3DSceneInner(canvas) {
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

  _canvas = canvas;
  try {
    _scene = new THREE.Scene();
    scene3d = _scene;  // 暴露给 app.js
    _renderer = createRenderer(canvas);
    _detachContextHandlers = attachContextLossHandlers(canvas, {
      onLost: _onContextLost,
      onRestored: _onContextRestored,
    });
  } catch (err) {
    console.error('[vis] WebGL renderer creation failed:', err);
    _cleanupFailedInit();   // 清半成品状态，init 失败可重试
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
    /* 相机楼体避让：把「建筑实际渲染出来的部件包围盒」喂给 CameraRig。
     * 建筑是按 worldLayout/路网 hash 重建的，这里按 hash 缓存，避免每帧重算。 */
    _cameraRig.setObstacleProvider(() => {
      const st = _director.getStore();
      const key = String(st.worldLayoutHash || '') + '|' + String(st.roadHash || '');
      if (key === _obstacleKey) return _obstacleBoxes;
      _obstacleKey = key;
      const bv = _director.getBuildingView ? _director.getBuildingView() : null;
      _obstacleBoxes = (bv && typeof bv.getObstacleBoxes === 'function')
        ? (bv.getObstacleBoxes() || []) : [];
      /* 行道树：soft 盒，只参与 CameraRig 的「近段视锥净空」判定，
       * 不参与「相机是否落在楼里」的硬约束（否则贴着树站就算撞楼）。 */
      const trees = (st.worldLayout && Array.isArray(st.worldLayout.trees))
        ? st.worldLayout.trees : [];
      for (let i = 0; i < trees.length; i++) {
        const t = trees[i];
        if (!t) continue;
        const tx = Number(t.x), ty = Number(t.y);
        if (!Number.isFinite(tx) || !Number.isFinite(ty)) continue;
        const hs = Number(t.height_scale) > 0 ? Number(t.height_scale) : 1;
        const cs = Number(t.crown_scale) > 0 ? Number(t.crown_scale) : 1;
        const r = 1.8 * cs;
        _obstacleBoxes.push({
          soft: true,
          minX: tx - r, maxX: tx + r,
          minY: 0, maxY: 8.2 * hs,
          minZ: -ty - r, maxZ: -ty + r,
        });
      }
      return _obstacleBoxes;
    });
    /* 烘焙 PMREM 环境贴图：把当前 scene（天空色 + hemisphere 灯光渐变）
     * 烘成预滤波 mipmap 环境贴图，赋给 scene.environment。
     * 低金属度车漆（metalness=0.15）+ clearcoat 清漆层依赖 envMap
     * 产生高光反射；有了 envMap，车身反射天空渐变高光，才有真车漆质感。
     * 用 fromScene 而非 HDR 文件：离线自洽，无需外部资产。 */
    _bakeEnvironment(_renderer, _scene);
  } catch (err) {
    console.error('[vis] Scene init failed:', err);
    _cleanupFailedInit();
    _showInitError('场景初始化失败: ' + err.message);
    return null;
  }

  try {
    _composer = createComposer(_renderer, _scene, _cameraRig.camera);
  } catch (err) {
    console.warn('[vis] Composer creation failed, fallback to direct render:', err.message);
    reportDiagEvent({ level: 'warn', source: 'vis', key: 'vis-composer',
      message: '后期合成不可用，已降级为直接渲染', detail: err.message,
      toast: false, persistent: true });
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
    _softwareRenderer = true;
    if (_perfTier !== 'low' && _perfTier !== 'ultra') {
      console.warn('[vis] software renderer detected — starting at low tier (no post-processing)');
    }
    /* 软件渲染上限也压到 low：否则 PHM 升档逻辑会把生效档位升回
     * medium 再降下来，SwiftShader 下反复横跳。用户手动选档可越过。 */
    _perfTier = 'low';
    _perfCeiling = 'low';
    _perfSource = 'software';
    _emitPerfTier();
  }
  _applyPerfTier(_perfTier);
  _syncPerfTier();

  // 独立 PHM watchdog：setInterval 驱动，不依赖 rAF（GPU 卡死也能降级）。
  // 降档/升档迟滞口径见 PerfMonitor.PhmController（30fps×3 窗降、
  // 55fps×10 窗+15s 冷却升、死区不动作、上限不越用户选择）。
  _perfMonitor = new PerfMonitor({
    windowMs: 1000,
    ...PHM_DEFAULTS,   // 阈值单一真相源（PerfMonitor.PHM_DEFAULTS）
    getTierState: () => ({ tier: _perfTier, ceiling: _perfCeiling }),
    onTierChange: _onPhmTierChange,
    onReport: _onPhmReport,
  });
  _perfMonitor.start();

  // 小地图 HUD（叠层 2D canvas，右上角）
  const scene3dContainer = document.getElementById('scene3d');
  if (scene3dContainer) {
    _minimap = createMinimapHUD(scene3dContainer);
  }

  /* 性能监控面板：默认不常驻（render D3），仅 ?stats=1 或用户此前
   * 显式打开过（localStorage 三页共用）才显示；观察页挂进场景状态
   * 行内联槽位（observe R6，永不遮挡图层条），无槽位锚定场景容器。 */
  let _storedStats = null;
  try { _storedStats = window.localStorage.getItem(STATS_STORAGE_KEY); } catch (_e) { /* 隐私模式等 */ }
  const statsSlot = document.querySelector('.scene-status-row');
  const statsAnchor = statsSlot || scene3dContainer ||
    (canvas && canvas.parentElement) || null;
  _statsView = createStatsView({
    visible: resolveStatsVisibility({
      search: window.location ? window.location.search : '',
      stored: _storedStats,
    }),
    anchor: statsAnchor,
  });
  if (!_statsView.mount(statsAnchor)) document.body.appendChild(_statsView.dom);
  _syncStatsButtons();

  _startRenderLoop();

  // 异步预加载 gltf 车辆模型（SU7/sedan/suv/truck）
  // 加载完成前用程序化 fallback，完成后新车自动用 gltf
  initModels();

  /* 3DGS 照片级背景层（原型，默认关）：仅 ?splat=1 时懒加载
   * vendor+样本，失败隔离不拖垮孪生；开关见 SplatBackdrop.js。 */
  const _splatParams = parseSplatParams(
    window.location ? window.location.search : '');
  if (_splatParams.enabled) {
    attachSplatBackdrop(_scene, _splatParams)
      .then((h) => { _splatBackdrop = h; })
      .catch((e) => console.warn('[vis] splat 背景层跳过:', e.message));
  }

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

  /* 重试成功清掉上次 init 失败横幅（旧实现横幅常驻盖场景，
   * 与已恢复的画面自相矛盾）；新鲜度横幅共用同一元素，只清
   * data-init-error 标记的，不动 freshness-banner。 */
  const _msgEl = document.getElementById('scene3d-msg');
  if (_msgEl && _msgEl.getAttribute('data-init-error') === '1' &&
      !_msgEl.classList.contains('freshness-banner')) {
    _msgEl.removeAttribute('data-init-error');
    _msgEl.style.display = 'none';
    _msgEl.textContent = '';
  }
  console.log('[vis] 3D scene initialized successfully');
  console.log('[vis] isViaduct:', _director.getStore().isViaduct);
  console.log('[vis] ego:', _director.getStore().ego);

  return _scene;
}

/** init 中途失败清理：旧实现 _scene/_renderer 半成品残留，
 * 幂等守卫 `if (_scene && _renderer)` 让重试永远返回坏场景。 */
function _cleanupFailedInit() {
  /* 与 dispose3D 同一套全复位：档位/上限/来源/resScale/上报计数/
   * 暂停/PHM/RO/rAF/小地图/Stats/横幅/PMREM 环境贴图全清，
   * 失败后可干净重试，不残留半成品毒化下一次 init。 */
  try { dispose3D(); } catch (_e) { /* 清理不抛，状态已在 dispose 内逐项复位 */ }
  _ready = false;
  _scene = null;
  scene3d = null;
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
  try {
    pmrem.compileEquirectangularShader();
    _bakeFromScene(pmrem, scene);
  } finally {
    pmrem.dispose();  // 生成器本身即时释放；envRT 纹理由 dispose3D 释放
  }
}

/** 回退：用 scene 内的天空 + 灯光烘 PMREM */
function _bakeFromScene(pmrem, scene) {
  const envRT = pmrem.fromScene(scene, 0.04);
  scene.environment = envRT.texture;
  scene.userData = scene.userData || {};
  scene.userData.__kunEnvRT = envRT;  // dispose 时连 RT 一起释放
}

/** 显示初始化错误提示 */
function _showInitError(msg) {
  const el = document.getElementById('scene3d-msg');
  if (el) {
    el.setAttribute('data-init-error', '1');
    el.classList.remove('u-hidden');
    el.style.color = UI.danger;
    // F0-C4：msg 可含后端/浏览器错误串，textContent 构建防注入（D10）
    el.textContent = '';
    const icon = document.createElement('div');
    icon.style.cssText = 'font-size:32px;margin-bottom:10px';
    icon.textContent = '⚠';
    const title = document.createElement('div');
    title.style.cssText = `color:${UI.danger};font-size:14px;font-weight:600;margin-bottom:6px`;
    title.textContent = '3D 初始化失败';
    const detail = document.createElement('div');
    detail.style.cssText = `color:${UI.textDim};font-size:${FONT.xs};font-family:${FONT.familyMono};line-height:1.5;max-width:340px;word-break:break-all`;
    detail.textContent = String(msg == null ? '' : msg);
    el.append(icon, title, detail);
    reportDiagEvent({ level: 'crit', source: 'vis-init', key: 'vis-init',
      message: '3D 初始化失败', detail: String(msg == null ? '' : msg),
      persistent: true });
  }
}

/* ── WebGL 上下文丢失/恢复 ──
 * 丢失时停渲染 + 显式提示（不静默黑屏），PHM 不参与判定（帧率归零
 * 不是性能问题）；恢复后重应用档位/尺寸/材质，自动续渲。 */
function _onContextLost() {
  _contextLost = true;
  if (_perfMonitor) _perfMonitor.setActive(false);
  const parent = _canvas && _canvas.parentElement;
  if (parent && !document.getElementById('vis-context-lost')) {
    const el = document.createElement('div');
    el.id = 'vis-context-lost';
    el.setAttribute('role', 'alert');
    el.style.cssText = 'position:absolute;inset:0;display:grid;place-items:center;' +
      'background:' + tokenRgba(UI.bgInset, 0.72) + ';color:' + UI.yellow + ';font:13px system-ui,sans-serif;' +
      'z-index:5;text-align:center;padding:16px';
    el.textContent = 'WebGL 上下文已丢失（GPU 驱动重置或资源耗尽），正在等待恢复…若长时间无画面请刷新页面。';
    if (window.getComputedStyle(parent).position === 'static') parent.style.position = 'relative';
    parent.appendChild(el);
  }
  console.warn('[vis] WebGL context lost — render paused, waiting for restore');
}

function _onContextRestored() {
  _contextLost = false;
  const el = document.getElementById('vis-context-lost');
  if (el && el.parentNode) el.parentNode.removeChild(el);
  /* 恢复后 GPU 资源由 three 重建；材质程序与档位状态重新对齐 */
  refreshMaterialsForShadowToggle(_scene);
  _applyPerfTier(_perfTier);
  resize3D();
  /* 恢复不覆盖暂停：用户暂停中上下文恢复，PHM 仍不参与判定 */
  if (_perfMonitor) _perfMonitor.setActive(!_renderPaused);
  console.warn('[vis] WebGL context restored — tier/resize re-applied');
}

/** 监听 canvas 容器尺寸变化，自动 resize */
function _initResizeObserver(canvas) {
  const container = canvas.parentElement || canvas;
  if (typeof ResizeObserver === 'undefined') return;
  _resizeObserver = new ResizeObserver(() => { resize3D(); });
  _resizeObserver.observe(container);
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
    /* 横幅面走 hash 对齐门控：启动期 HASH_MISMATCH 宽限内
     * 不误报、持续不一致超宽限照常横幅；原始错误探针面
     * （worldDiagnostics.fetchError）始终可查不隐藏。 */
    fetchError: getWorldLayoutFetchErrorForBanner(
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
let _renderErrActive = false;

function _startRenderLoop() {
  let _lastFrameTime = 0;

  function loop(timestamp) {
    _rafId = requestAnimationFrame(loop);
    if (_contextLost || _renderPaused) {
      /* 不渲染、不喂 PHM；StatsView 仍更新并标暂停/陈旧，
       * 不拿暂停前的 FPS 冒充当前帧率。 */
      if (_perfMonitor) _perfMonitor.setActive(false);
      if (_statsView && _statsView.isVisible()) {
        _statsView.update(_renderer, getPerfState());
      }
      return;
    }

    // 标签页隐藏时跳过渲染（节省 GPU）
    if (document.hidden) return;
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
    const rawDtSec = _lastFrameTime > 0 ? (timestamp - _lastFrameTime) / 1000 : 1 / 60;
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

      /* 太阳光源跟随 ego（唯一写者，见 Lighting 所有权口径）。
       * 无论阴影开关都更新：方向光方向由 position 决定，关阴影
       * 时光向也不能停在旧位置。SkyEnv.tick 只写方向不写位置。 */
      updateSunShadow(_lights, store.ego);

      _cameraRig.update(store.ego, roadGroup, now);
      _syncBevEgoMarker(store.ego);

      const activeCam = _cameraRig.getActiveCamera();

      // 天空穹顶跟随相机 + 雨粒子动画（真实帧间 dt，高刷屏下速度不失真）
      /* 天空/环境过渡用真实帧间隔（上限 1s）；vehicle R5 非 live
       * 雨雪粒子/闪电冻结隐藏，不给最后已知画面假活。 */
      _skyEnv.tick(Math.min(1, rawDtSec), activeCam,
        _freshAttr === 'live' || _freshAttr === 'demo');

      // BEV（正交）整条 composer 旁路直渲（renderFrame 按相机
      // 类型判定）：composer 的 pass 绑死透视相机，走 composer
      // 画面冻结在切 BEV 前的透视帧。后处理开关消费规格表
      // spec.postProcess，不手写档位名。
      /* 每帧渲染前手动清零一次 draw call / 三角形计数。
       * renderer.info.autoReset 已在 createRenderer 里关掉（见那里的注释）：
       * 开后处理时 composer 内部每趟 pass 各调一次 renderer.render()，若让 three
       * 自动清零，本帧结束时只剩最后一趟 OutputPass 的 1 draw / 1 tri。 */
      /* 装饰实例按档开关（low/ultra 藏树冠/辉光，见 Renderer
       * DECOR_MESH_NAMES）：视图重建会换新网格，缓存每 90 帧
       * 刷新一次；每帧只对缓存列表做可见性对账，防视图把
       * 已藏网格重新显示。 */
      if (_frameCount % 90 === 0) _decorMeshes = collectDecorMeshes(_scene);
      applyDecorVisibility(_decorMeshes, !_perfSpec || _perfSpec.decor !== false);
      _renderer.info.reset();
      renderFrame(_renderer, _composer, _scene, activeCam, _perfSpec);
      _frameCount++;
      if (_perfMonitor) {
        _perfMonitor.tickFrame();   // 供给 PHM watchdog 采样
        _perfMonitor.setDrawCalls(_renderer.info.render.calls);
      }

      // 小地图是独立 Canvas 的完整重绘；它不需要与 60/120Hz 3D 同步。
      // 固定 30Hz 可消除它与 WebGL/DOM 同帧重绘造成的主线程尖峰。
      if (_minimap && now - _lastMinimapDrawMs >= MINIMAP_INTERVAL_MS) {
        _minimap.draw(store, document.body.getAttribute('data-freshness') || 'unknown');
        _lastMinimapDrawMs = now;
      }

      // 性能监控面板（隐藏时 update 零开销返回）
      if (_statsView) {
        _statsView.update(_renderer, _statsView.isVisible() ? getPerfState() : null);
      }
      // 渲染恢复即 resolve（只在曾报错时调，不逐帧 churn）
      if (_renderErrActive) {
        _renderErrActive = false;
        resolveDiag('vis-render', '3D 渲染恢复');
      }
    } catch (err) {
      console.error('[vis] render loop error:', err);
      _lastRenderErr = err;
      _renderErrActive = true;
      // R2 M2：逐帧 catch 走中心 5s 节流——同签名不逐帧计数/
      // 重弹/重建 DOM，错误文案变化立即报；恢复帧 resolve。
      reportDiagEvent({ level: 'error', source: 'vis-render', key: 'vis-render',
        message: '3D 渲染出错', detail: err && err.message, throttleMs: 5000,
        // 固定签名：err.message 逐帧带变量数字时不绕节流（R3）
        throttleSignature: 'vis-render' });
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
    get cameraRig() { return _cameraRig; },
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
    /** 画质档位/PHM 状态读数（生效档 vs 上限、来源、实际像素比/阴影/pass） */
    get perfState() { return getPerfState(); },
    /** 环境状态读数（请求 vs 生效时段/天气、真实光照/雾参数） */
    get envState() { return _skyEnv ? _skyEnv.getState() : null; },
    get cameraMode() { return _cameraRig ? _cameraRig.getMode() : null; },
    get cameraTransitioning() { return _cameraRig ? _cameraRig.isTransitioning() : false; },
    get sunState() {
      if (!_lights || !_lights.sun) return null;
      const sun = _lights.sun;
      return {
        position: { x: sun.position.x, y: sun.position.y, z: sun.position.z },
        target: { x: sun.target.position.x, y: sun.target.position.y, z: sun.target.position.z },
        direction: (sun.userData && sun.userData.sunDirection) || null,
        intensity: sun.intensity,
      };
    },
    dispose3D() { return dispose3D(); },  // 返回逐项释放失败清单（空=全释放）
    setRenderPaused(paused) { setRenderPaused(paused); return _renderPaused; },
    setSceneViewMode(mode) { return setSceneViewMode(mode); },
    get lastNonBevMode() { return _lastNonBevMode; },
    init3DScene() { return init3DScene(_canvas) ? 'reinitialized' : 'init failed'; },
    get statsVisible() { return _statsView ? _statsView.isVisible() : false; },
    toggleStats() { return togglePerfOverlay(); },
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
    /** 设置相机模式（走统一入口，按钮高亮同步不许绕过） */
    setCameraMode(mode) {
      return setCameraMode(mode) ? 'camera mode: ' + mode : 'invalid camera mode: ' + mode;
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
  if (_perfMonitor) _perfMonitor.setActive(!_renderPaused && !_contextLost);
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

/** 同步相机按钮高亮：所有切相机路径（按钮/键盘/游戏接管/地图
 * 预览/BEV 视图切换）统一经 setCameraMode 在此同步，杜绝程序化
 * 切相机后按钮还停在旧模式的 desync。 */
function _syncCameraButtons(mode) {
  document.querySelectorAll('[data-cam]').forEach((btn) => {
    const on = btn.getAttribute('data-cam') === mode;
    btn.classList.toggle('active', on);
    btn.setAttribute('aria-pressed', on ? 'true' : 'false');
  });
  /* data-view 只同步场景视图按钮组：系统/线程切换也用 data-view，
   * 全局同步会把它们的 active 一并清掉（串扰）。 */
  document.querySelectorAll('#scene-view-btns [data-view]').forEach((btn) => {
    const on = btn.getAttribute('data-view') === (mode === 'bev' ? 'bev' : '3d');
    btn.classList.toggle('active', on);
    btn.setAttribute('aria-pressed', on ? 'true' : 'false');
  });
}

let _camHintTimer = 0;
/** BEV 提示：切入时左下角完整说明（不压前向道路中心，旧顶部居中
 * 正压在车头前方路面上），数秒后收成小角标「鸟瞰」；文案去黑话
 * （不说正交/瞬切/视图类型）。切离 BEV 立即隐藏。 */
function _showBevHint() {
  const parent = (_canvas && _canvas.parentElement) || document.body;
  let el = document.getElementById('vis-cam-hint');
  if (!el) {
    el = document.createElement('div');
    el.id = 'vis-cam-hint';
    el.setAttribute('role', 'status');
    if (window.getComputedStyle(parent).position === 'static') parent.style.position = 'relative';
    parent.appendChild(el);
  }
  const apply = (pres) => {
    el.textContent = pres.label;
    el.dataset.collapsed = pres.collapsed ? '1' : '0';
    el.style.cssText = 'position:absolute;left:12px;bottom:12px;' +
      'background:' + tokenRgba(UI.bg, pres.collapsed ? 0.72 : 0.92) + ';color:' + UI.textStrong + ';' +
      'font:' + (pres.collapsed ? '10px' : '11px') + ' system-ui,sans-serif;font-weight:600;' +
      'padding:' + (pres.collapsed ? '3px 8px' : '5px 12px') + ';border-radius:999px;' +
      'border:1px solid ' + tokenRgba(UI.accent, pres.collapsed ? 0.35 : 0.55) + ';' +
      'z-index:29;pointer-events:none;white-space:nowrap;box-shadow:0 4px 16px ' + tokenRgba(UI.black, 0.5) + ';' +
      'transition:opacity .3s ease,padding .3s ease';
    el.style.display = '';
  };
  apply(bevHintPresentation(0));
  if (_camHintTimer) clearTimeout(_camHintTimer);
  _camHintTimer = setTimeout(() => {
    _camHintTimer = 0;
    if (_cameraRig && _cameraRig.isBev()) apply(bevHintPresentation(BEV_HINT_COLLAPSE_MS));
  }, BEV_HINT_COLLAPSE_MS);
}

/** 切离 BEV 立即隐藏提示与自车标记，不等定时器。 */
function _hideBevHint() {
  if (_camHintTimer) { clearTimeout(_camHintTimer); _camHintTimer = 0; }
  const el = document.getElementById('vis-cam-hint');
  if (el) el.style.display = 'none';
  const marker = document.getElementById('vis-bev-ego-marker');
  if (marker) marker.style.display = 'none';
  /* 必须清标记同步 key：BEV→chase→BEV 若在两帧之间完成，
   * _syncBevEgoMarker 一帧都没跑到 chase 的 'off'，切回后 key
   * 仍是旧 'on|<fresh>' 与新 key 相同早退，display:none 挂死、
   * 标记环永久消失。清 key 强制切回后首帧重写 DOM 恢复。 */
  _bevMarkerKey = '';
}

/** BEV 自车标记环：相机以 ego 为中心、车头朝上，标记恒在画面
 * 中心（环+朝上三角+「自车」签），一眼定位，不靠猜轨迹虚线。
 * 无有效 ego 不显示（不拿中心冒充）；非 live 数据环转琥珀并
 * 标注最后已知，与新鲜度口径一致。渲染循环每帧调用，只在
 * 状态变化时写 DOM。 */
let _bevMarkerKey = '';
function _syncBevEgoMarker(ego) {
  const mode = _cameraRig ? _cameraRig.getMode() : null;
  const st = bevEgoMarkerState(mode, ego);
  const fresh = document.body.getAttribute('data-freshness') || 'unknown';
  const key = st.visible ? `on|${fresh}` : 'off';
  if (key === _bevMarkerKey) return;
  _bevMarkerKey = key;
  const parent = (_canvas && _canvas.parentElement) || document.body;
  let el = document.getElementById('vis-bev-ego-marker');
  if (!st.visible) { if (el) el.style.display = 'none'; return; }
  if (!el) {
    el = document.createElement('div');
    el.id = 'vis-bev-ego-marker';
    el.setAttribute('aria-hidden', 'true');
    if (window.getComputedStyle(parent).position === 'static') parent.style.position = 'relative';
    parent.appendChild(el);
  }
  const stale = fresh !== 'live' && fresh !== 'demo';
  const color = stale ? UI.yellow : UI.teal;
  el.dataset.freshness = fresh;
  el.style.cssText = 'position:absolute;left:50%;top:50%;width:52px;height:52px;' +
    'transform:translate(-50%,-50%);border:2px solid ' + color + ';border-radius:50%;' +
    'box-shadow:0 0 0 2px ' + tokenRgba(UI.bgInset, 0.65) + ',0 0 18px ' + tokenRgba(color, 0.4) + ';' +
    'z-index:27;pointer-events:none';
  el.textContent = '';
  const tri = document.createElement('div');
  tri.style.cssText = 'position:absolute;left:50%;top:-11px;transform:translateX(-50%);' +
    'width:0;height:0;border-left:7px solid transparent;border-right:7px solid transparent;' +
    'border-bottom:11px solid ' + color + ';filter:drop-shadow(0 1px 2px ' + tokenRgba(UI.black, 0.8) + ')';
  el.appendChild(tri);
  const tag = document.createElement('div');
  tag.textContent = stale ? '自车·最后已知' : '自车';
  tag.style.cssText = 'position:absolute;left:56px;top:50%;transform:translateY(-50%);' +
    'background:' + tokenRgba(UI.bgInset, 0.88) + ';color:' + color + ';font:700 10px system-ui,sans-serif;' +
    'padding:2px 7px;border-radius:999px;border:1px solid ' + tokenRgba(color, 0.53) + ';white-space:nowrap';
  el.appendChild(tag);
  el.style.display = '';
}

/** 切换视角（唯一入口） */
export function setCameraMode(mode) {
  if (!['chase', 'top', 'orbit', 'driver', 'front', 'map', 'bev'].includes(mode)) {
    return null;
  }
  if (!_cameraRig) return null;   // vis 未就绪不许假成功（R2 M3）
  if (_cameraRig.setMode(mode) === false) return null;
  if (mode !== 'bev') _lastNonBevMode = mode;
  _syncCameraButtons(mode);
  _syncPostProc();   // BEV 旁路 composer，其余视角按档位恢复
  _applySceneStyle(mode);  // BEV 升级 SR 科技风，其余视角恢复写实风
  if (mode === 'bev') _showBevHint(); else _hideBevHint();
  return typeof _cameraRig.getMode === 'function'
    ? _cameraRig.getMode() : mode;
}

export function getCameraMode() {
  return _cameraRig && typeof _cameraRig.getMode === 'function'
    ? _cameraRig.getMode() : null;
}

/**
 * 场景视图切换（3D/BEV 按钮）：'3d' 回到切 BEV 前的视角
 * （旧实现强制 chase）；失败返回 false，调用方不许先动按钮高亮。
 * app.js 主入口走 applyCameraMode 单入口，本函数供 visApp/外部调用。
 */
export function setSceneViewMode(mode) {
  if (mode === 'bev' || mode === '2d') return setCameraMode('bev') === 'bev';
  if (mode === '3d') return setCameraMode(_lastNonBevMode || 'chase') !== null;
  return false;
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
  if (!_cameraRig || !_director) return false;
  if (_cameraRig && _director) {
    const store = _director.getStore();
    const roadGroup = store.isViaduct
      ? _director.getViaductView().getGroup()
      : _director.getRoadView().getRoadGroup();
    _cameraRig.reset(roadGroup);
    return true;
  }
  return false;
}

/** 重置 Map 视角 */
export function resetMapView() {
  return resetCamera();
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

/**
 * 设置性能档位（用户手动，render 画质档位单源）：同时设定上限与
 * 生效档位，PHM 只能在上限以下自动降档、恢复时升回上限（迟滞见
 * PerfMonitor），不再手动选档后永久 pause 自动调档。opts.keepProtection
 * （保存档恢复）与手动同口径：resume + 短宽限，不暂停保护。
 * 返回生效档位字符串（app.js 读回对账），非法档返回 null。
 * 先应用后发事件：应用抛错时 UI 不许已报新档。
 */
export function setPerfTier(tier, opts) {
  if (!isPerfTier(tier)) return null;
  _applyPerfTier(tier);
  _perfCeiling = tier;
  _perfTier = tier;
  _perfSource = 'user';
  if (_perfMonitor) {
    _perfMonitor.resume();
    /* 改档/改上限重置 PHM 计数 + 短宽限，残留计数不许一窗打回 */
    _perfMonitor.notifyTierConfigChange();
  }
  _syncPerfTierUI();   // 渲染器未就绪时 UI 也要同步，不留假标签
  _syncPerfTier();
  _emitPerfTier();
  return _perfTier;
}

/**
 * 画质状态读数（单一出口）：生效档/上限/来源 + 实际落到渲染器的
 * 像素比、阴影、分辨率缩放、后处理 pass 开关。验收与 StatsView
 * 档位行都读这里，标签与实际不一致时以此为准对账。
 */
export function getPerfState() {
  const spec = tierSpec(_perfTier, window.devicePixelRatio);
  _perfSpec = spec;
  return {
    tier: _perfTier,
    ceiling: _perfCeiling,
    source: _perfSource,
    spec,
    pixelRatio: _renderer ? _renderer.getPixelRatio() : null,
    drawingBuffer: _renderer ? {
      width: _renderer.domElement.width,
      height: _renderer.domElement.height,
    } : null,
    shadowMapEnabled: _renderer ? !!_renderer.shadowMap.enabled : null,
    /* 无阴影档 shadowSize 以规格为准报 0，不报残留的旧 mapSize */
    shadowSize: spec.shadow && _lights && _lights.sun
      ? _lights.sun.shadow.mapSize.x : 0,
    resScale: getResolutionScale(),
    /* BEV 正交直渲：后处理实际未跑，读数如实报 bypass */
    cameraMode: _cameraRig ? _cameraRig.getMode() : null,
    postProcessActive: spec.postProcess && !!_composer &&
      !(_cameraRig && _cameraRig.isBev()),
    exposure: _renderer ? _renderer.toneMappingExposure : null,
    passes: getComposerPassState(_composer, spec,
      !!(_cameraRig && _cameraRig.isBev())),
    contextLost: _contextLost,
    renderPaused: _renderPaused,
    report: _reportFailures.snapshot(),
    phm: _perfMonitor ? _perfMonitor.snapshot() : null,
  };
}

/* 同步档位 UI：下拉显示生效档，状态小字说明上限与自动调档，
 * 杜绝 PHM 已降档而下拉还停在 high 的假标签。 */
function _syncPerfTierUI() {
  const sel = document.getElementById('perf-tier-select');
  if (sel && sel.value !== _perfTier) sel.value = _perfTier;
  const el = document.getElementById('perf-tier-state');
  if (el) {
    el.textContent = _perfTier !== _perfCeiling
      ? `自动${_perfSource === 'phm' ? '调档' : '降档'} · 上限 ${_perfCeiling}`
      : _perfSource === 'software'
        ? `软件渲染 · 上限 ${_perfCeiling}（可手动升档）`
        : '';
    el.title = `当前生效 ${_perfTier}，用户上限 ${_perfCeiling}，来源 ${_perfSource}；帧率恢复后自动升回上限`;
  }
  if (sel) {
    sel.title = `渲染画质 / 性能档位（当前生效 ${_perfTier}，上限 ${_perfCeiling}）`;
  }
}

/* 应用性能档位到渲染器/灯光/后处理。参数全部来自 tierSpec 单一
 * 真相源；low/ultra 禁用整个 composer 走直渲旁路（真正的降级）。 */
function _applyPerfTier(tier) {
  const spec = tierSpec(tier, window.devicePixelRatio);
  _perfSpec = spec;
  if (!_renderer || !_lights || !_lights.sun) return;
  const sun = _lights.sun;

  /* 阴影开关翻转必须重编译材质，否则已编译程序仍按旧状态渲染 */
  if (_renderer.shadowMap.enabled !== spec.shadow) {
    _renderer.shadowMap.enabled = spec.shadow;
    refreshMaterialsForShadowToggle(_scene);
  }
  if (spec.shadow && sun.shadow.mapSize.x !== spec.shadowSize) {
    sun.shadow.mapSize.set(spec.shadowSize, spec.shadowSize);
    if (sun.shadow.map) sun.shadow.map.dispose();
    sun.shadow.map = null;   // 强制重建阴影贴图
  }

  /* DPR：renderer 与 composer 必须同步。旧实现只改 renderer，
   * composer 的 render target 停在旧像素比，medium/high 实际
   * 分辨率与档位规格对不上。 */
  _renderer.toneMappingExposure = spec.exposure;
  _renderer.setPixelRatio(spec.pixelRatio);
  if (_composer && typeof _composer.setPixelRatio === 'function') {
    _composer.setPixelRatio(spec.pixelRatio);
  }

  /* 分辨率缩放每档都明确设定（含从 ultra 恢复回 1），composer 同步 */
  setResolutionScale(_renderer, _composer, spec.resScale);

  _syncPostProc();
  _syncPerfTierUI();
  resize3D();
}

/* ── PHM 降级/上报回调（由 PerfMonitor watchdog 驱动）──
 * watchdog 用独立 setInterval，即使 rAF 被 GPU 卡死仍能采样降级。 */

/** PHM 自动调档：降档自救 / 恢复升回上限（迟滞口径见 PerfMonitor） */
function _onPhmTierChange(action) {
  if (!action || action.to === _perfTier) return;
  _perfTier = action.to;
  _perfSource = 'phm';
  _applyPerfTier(action.to);
  _syncPerfTier();
  _emitPerfTier();
  console.warn(`[vis] PHM ${action.action}: ${action.from} -> ${action.to} (${action.reason})`);
  reportDiagEvent({ level: 'info', source: 'vis-phm', key: 'vis-phm-downgrade',
    message: '帧率保护自动调档：' + action.from + ' → ' + action.to,
    detail: action.reason || '', diag: false, event: true });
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
      ceiling: _perfCeiling,
      source: _perfSource,
      drawCalls: stats.drawCalls,
      jank: stats.jank,
      active: stats.active !== false,
      hidden: !!stats.hidden,
      paused: !!stats.paused,
      ts: Date.now(),
    });
    fetch('/api/vis/health', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body,
      keepalive: true,   // 页面关闭时仍尽量送达
    }).then((r) => {
      // 上报失败双路留痕：失败计数/限频告警（render，getPerfState().report
      // 可读）+ 诊断条合并计数（diag，不弹 Toast 刷屏），恢复自动 resolve。
      if (r && r.ok) {
        _reportFailures.recordSuccess();
        resolveDiag('vis-health', '上报恢复');
      } else {
        const err = new Error('vis health report HTTP ' + (r ? r.status : 'no response'));
        if (_reportFailures.recordFailure(performance.now(), err)) {
          console.warn('[vis] health report failing:', err.message,
            'consecutive failures:', _reportFailures.snapshot().consecutiveFailures);
        }
        reportDiagEvent({ level: 'warn', source: 'vis-health', key: 'vis-health',
          message: '可视化健康上报失败', detail: 'HTTP ' + (r && r.status),
          toast: false, persistent: true });
      }
    }).catch((e) => {
      if (_reportFailures.recordFailure(performance.now(), e)) {
        console.warn('[vis] health report failing:', e && e.message,
          'consecutive failures:', _reportFailures.snapshot().consecutiveFailures);
      }
      reportDiagEvent({ level: 'warn', source: 'vis-health', key: 'vis-health',
        message: '可视化健康上报失败（后端不可达）',
        detail: e && e.message, toast: false, persistent: true });
    });
  } catch (e) {
    _reportFailures.recordFailure(performance.now(), e);
    reportDiagEvent({ level: 'warn', source: 'vis-health', key: 'vis-health',
      message: '可视化健康上报失败', detail: e && e.message,
      toast: false, persistent: true });
  }
}

/** 调试相机（占位，Phase 3 实现） */
export function setDebugCam(mode) {
  setCameraMode(mode);
}

/** 关闭 NPC 详情：F0-C4 起 NPC 与节点共用 app.js 的统一 inspector，
 * 这里只发关闭事件，不再维护第二套 NPC 浮层。 */
export function closeNPCDetail() {
  if (typeof document !== 'undefined') {
    document.dispatchEvent(new CustomEvent('flowboard:close-npc-detail'));
  }
}

function _syncStatsButtons() {
  const on = _statsView ? _statsView.isVisible() : false;
  document.querySelectorAll('[data-stats-toggle]').forEach((btn) => {
    btn.setAttribute('aria-pressed', on ? 'true' : 'false');
    btn.classList.toggle('active', on);
  });
}

/** 设置性能面板可见性并持久化（三页共用同一开关状态）。 */
export function setStatsVisible(on) {
  if (!_statsView) return false;
  const visible = _statsView.setVisible(on);
  try { window.localStorage.setItem(STATS_STORAGE_KEY, visible ? '1' : '0'); } catch (_e) { /* 隐私模式不持久化 */ }
  _syncStatsButtons();
  return visible;
}

/** 切换性能监控面板可见性（默认隐藏）；无实例返回 null，
 * 调用方给用户反馈，不许假装已开关。 */
export function togglePerfOverlay() {
  if (!_statsView) return null;
  return setStatsVisible(!_statsView.isVisible());
}
/** 切换小地图可见性 */
export function toggleMinimap() {
  if (!_minimap) return null;   // 未初始化明示，不许报「关」假成功
  _minimap.toggle();
  return _minimap.isVisible();
}

/** M5: 设置 SR 世界模型图层可见性 */
export function setLayerVisibility(key, val) {
  if (!['predictions', 'perception', 'corridor', 'buildings'].includes(key)) {
    return null;
  }
  if (!_director) return null;
  _director.setLayerVisibility(key, val);
  return getLayerVisibility(key);
}

/** M5: 获取 SR 世界模型图层可见性 */
export function getLayerVisibility(key) {
  if (!['predictions', 'perception', 'corridor', 'buildings'].includes(key)) {
    return null;
  }
  if (!_director) return null;   // 未就绪未知，不许默认开（R2 硬伤3）
  const store = _director.getStore();
  const v = store && store.layerVisibility ? store.layerVisibility[key] : null;
  return typeof v === 'boolean' ? v : null;
}

/** 感知覆盖层数据源：gt / perception / diff（只影响覆盖层，不改世界真值） */
export function setPerceptionMode(mode) {
  if (!['gt', 'perception', 'diff'].includes(mode)) return null;
  if (!_director) return null;
  const store = _director.getStore();
  if (!store) return null;
  store.perceptionMode = mode;
  return store.perceptionMode;
}

export function getPerceptionMode() {
  if (!_director) return null;   // 未就绪未知，不许默认 Diff
  const store = _director.getStore();
  const m = store && store.perceptionMode;
  return ['gt', 'perception', 'diff'].includes(m) ? m : null;
}

/**
 * 释放 3D 场景资源：停渲染循环/watchdog/ResizeObserver，释放
 * composer/天空/小地图/StatsView/相机 controls 与 renderer。
 * 供页面切换/重初始化使用，旧实现无任何释放路径（rAF 与监听器
 * 随页面生命周期泄漏）。释放后可再次 init3DScene。
 */
export function dispose3D() {
  /* 逐项 try 守卫（非原子）：任一项释放抛错只记该项、继续释放
   * 其余并照常全复位——旧实现中段抛错会跳过后面全部清理，
   * 残留档位/DOM 毒化下一次 init。失败项收集后统一 warn。 */
  const failures = [];
  const step = (name, fn) => {
    try { fn(); } catch (e) { failures.push(name + ': ' + (e && e.message)); }
  };
  step('raf', () => { if (_rafId) { cancelAnimationFrame(_rafId); _rafId = 0; } });
  step('camHintTimer', () => { if (_camHintTimer) { clearTimeout(_camHintTimer); _camHintTimer = 0; } });
  step('perfMonitor', () => { if (_perfMonitor) { _perfMonitor.dispose(); _perfMonitor = null; } });
  step('resizeObserver', () => { if (_resizeObserver) { _resizeObserver.disconnect(); _resizeObserver = null; } });
  step('contextHandlers', () => { if (_detachContextHandlers) { _detachContextHandlers(); _detachContextHandlers = null; } });
  step('statsView', () => { if (_statsView) { _statsView.dispose(); _statsView = null; } });
  step('minimap', () => { if (_minimap) { _minimap.dispose(); _minimap = null; } });
  step('skyEnv', () => { if (_skyEnv) { _skyEnv.dispose(); _skyEnv = null; } });
  step('cameraRig', () => { if (_cameraRig) { _cameraRig.dispose(); _cameraRig = null; } });
  step('director', () => { if (_director) { _director.dispose(); _director = null; } });
  step('shadowMap', () => {
    if (_lights && _lights.sun && _lights.sun.shadow && _lights.sun.shadow.map) {
      _lights.sun.shadow.map.dispose();
      _lights.sun.shadow.map = null;
    }
  });
  step('composer', () => { if (_composer) { disposeComposer(_composer); _composer = null; } });
  /* PMREM 环境贴图 + RT 释放（旧实现只 dispose 生成器，纹理泄漏） */
  step('envTexture', () => {
    if (_scene && _scene.environment) {
      if (typeof _scene.environment.dispose === 'function') _scene.environment.dispose();
      _scene.environment = null;
    }
  });
  step('envRT', () => {
    if (_scene && _scene.userData && _scene.userData.__kunEnvRT) {
      const rt = _scene.userData.__kunEnvRT;
      if (rt && typeof rt.dispose === 'function') rt.dispose();
      _scene.userData.__kunEnvRT = null;
    }
  });
  step('renderer', () => { if (_renderer) { _renderer.dispose(); _renderer = null; } });
  /* 横幅/提示/标记 DOM 清理 */
  step('dom', () => {
    for (const id of ['vis-context-lost', 'vis-cam-hint', 'vis-bev-ego-marker']) {
      const el = document.getElementById(id);
      if (el && el.parentNode) el.parentNode.removeChild(el);
    }
  });
  /* key 复位挪到 dom 步外：dom 步抛错被 step 守卫吞掉时，
   * 步内复位会被跳过，残留 key 毒化下一次 init 的标记同步
   * （同 key 早退、标记永不重建）。 */
  _bevMarkerKey = '';
  /* 状态全复位：残留档位/暂停/分辨率缩放不许毒化下一次 init */
  step('resetResolutionScale', () => resetResolutionScale());
  _renderPaused = false;
  _perfTier = DEFAULT_PERF_TIER;
  _perfCeiling = DEFAULT_PERF_TIER;
  _perfSource = 'default';
  _perfSpec = tierSpec(DEFAULT_PERF_TIER);
  _userEnvOverride = null;
  _lastNonBevMode = 'chase';
  _lastTopoData = null;
  _lastMinimapDrawMs = 0;
  _lastReportTs = 0;
  step('reportFailures', () => _reportFailures.reset());
  _frameCount = 0;
  _lastRenderErr = null;
  _scene = null;
  scene3d = null;
  _lights = null;
  _ready = false;
  _contextLost = false;
  _lastEnvironmentKey = '';
  /* aria/按钮与复位后状态一致 */
  step('syncStatsButtons', () => _syncStatsButtons());
  step('syncCameraButtons', () => _syncCameraButtons('chase'));
  step('syncPerfTierUI', () => _syncPerfTierUI());
  if (failures.length) {
    console.warn('[vis] dispose3D 部分释放失败（其余已释放并复位）:', failures.join('; '));
  }
  return failures;
}

if (typeof window !== 'undefined') {
  /* 展厅/地图预览的「性能」按钮不依赖 app.js，直接走此入口 */
  window.__kunToggleStats = () => togglePerfOverlay();
  window.visApp = window.visApp || {};
  window.visApp.setLayerVisibility = setLayerVisibility;
  window.visApp.getLayerVisibility = getLayerVisibility;
  window.visApp.setPerceptionMode = setPerceptionMode;
  window.visApp.getPerceptionMode = getPerceptionMode;
  window.visApp.setSplatVisible = (v) => {
    if (_splatBackdrop) _splatBackdrop.setVisible(v);
    return _splatBackdrop ? _splatBackdrop.isVisible() : null;
  };
}

export { initWorkerBridge, processTopologyAsync, isWorkerSupported, getWorkerBridgeState };
