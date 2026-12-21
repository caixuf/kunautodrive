/**
 * vis_render_hud.test.mjs — V-C1 渲染核心 + V-C8 3D HUD 面定向测试
 * 覆盖：画质档规格状态机、PHM 降档/升档迟滞、StatsView 默认关/开关
 * 判定、HUD 纯函数（小地图模型/DrivingStatus 新鲜度）、相机/光照
 * 参数映射。跑法：node --import ./tests/support/three-preload.mjs \
 *   tests/vis_render_hud.test.mjs
 */
import { PhmController, perfTierRank, PHM_DEFAULTS, ReportFailureTracker } from '../tools/flowboard/js/vis/core/PerfMonitor.js';
import { tierSpec, PERF_TIER_SPECS, isPerfTier, setResolutionScale, getResolutionScale, resetResolutionScale, getComposerPassState, renderFrame, POSTPROCESS_TUNING, RENDERER_CONTEXT_ATTRS, isSoftwareRendererName, rendererContextAttrs, DECOR_MESH_NAMES, collectDecorMeshes, applyDecorVisibility } from '../tools/flowboard/js/vis/core/Renderer.js';
import { resolveEnvironmentParams, nightDimming, envIntensityNeedsApply } from '../tools/flowboard/js/vis/core/SkyEnv.js';
import { sunPositionForEgo, updateSunShadow, SUN_SHADOW_RADIUS } from '../tools/flowboard/js/vis/core/Lighting.js';
import { followPose, transitionEase, CAMERA_MODES, resolveEgoPose, BEV_VIEW_METERS, BEV_HINT_COLLAPSE_MS, bevHintPresentation, bevEgoMarkerState } from '../tools/flowboard/js/vis/core/CameraRig.js';
import { resolveStatsVisibility, statsViewportMode, resolveStatsEffectiveVisibility, statsPlacement } from '../tools/flowboard/js/vis/view/StatsView.js';
import { buildMinimapModel, isValidMinimapEdge, createMinimapPresenter } from '../tools/flowboard/js/vis/MinimapHUD.js';
import { edgeNodesENU, edgeIntersectsRange } from '../tools/flowboard/js/vis/math/MapProjection.js';
import { computeDrivingStatus, applyFreshnessToStatus, muTone, hasValidEgo, normalizeFreshness, behaviorInfo, oddInfo } from '../tools/flowboard/js/vis/hud/DrivingStatus.js';
import { buildHmiState } from '../tools/flowboard/js/vis/hud/HmiModel.js';
import { readFileSync } from 'node:fs';

let pass = 0, fail = 0;
function ok(name, cond, extra = '') {
  if (cond) { pass++; } else { fail++; console.log(`FAIL ${name} ${extra}`); }
}
function near(a, b, eps = 1e-9) { return Math.abs(a - b) <= eps; }

/* ── V-C1 画质档规格 ── */
{
  const high = tierSpec('high', 2);
  ok('high 后处理+GTAO+阴影4096+DPR1.5', high.postProcess && high.gtao && high.shadow && high.shadowSize === 4096 && high.pixelRatio === 1.5);
  const med = tierSpec('medium', 2);
  ok('medium 后处理开 GTAO关 阴影2048', med.postProcess && !med.gtao && med.shadowSize === 2048 && med.pixelRatio === 1.5);
  const low = tierSpec('low', 2);
  ok('low 直渲无阴影 DPR1', !low.postProcess && !low.shadow && low.pixelRatio === 1 && low.resScale === 1);
  const ultra = tierSpec('ultra', 2);
  ok('ultra 半分辨率兜底', !ultra.postProcess && ultra.resScale === 0.5);
  ok('DPR 小于上限时按设备值', tierSpec('high', 1.25).pixelRatio === 1.25);
  ok('非法 DPR 回退 1', tierSpec('high', NaN).pixelRatio === 1);
  const bad = tierSpec('cinematic', 2);
  ok('非法档位回退 medium 且保留 requestedTier', bad.tier === 'medium' && bad.requestedTier === 'cinematic');
  ok('四档规格齐全', Object.keys(PERF_TIER_SPECS).length === 4);
  ok('画布不透明 alpha:false（防宿主占位底色蓝矩形露底）',
    RENDERER_CONTEXT_ATTRS.alpha === false);
  ok('软件渲染名判定命中 SwiftShader/llvmpipe',
    isSoftwareRendererName('ANGLE (Google, Vulkan 1.3.0 (SwiftShader Device (Subzero)))') &&
    isSoftwareRendererName('llvmpipe (LLVM 17.0.6, 256 bits)') &&
    isSoftwareRendererName('ANGLE (Software, SwiftShader)'));
  ok('硬件渲染名不误判软件',
    !isSoftwareRendererName('ANGLE (NVIDIA, NVIDIA GeForce RTX 4070 Direct3D11)') &&
    !isSoftwareRendererName('ANGLE (AMD, AMD Radeon RX 6750 GRE)') &&
    !isSoftwareRendererName('') && !isSoftwareRendererName(null));
  ok('软件渲染关 MSAA、硬件保留，alpha 两档都 false',
    rendererContextAttrs(true).antialias === false &&
    rendererContextAttrs(false).antialias === true &&
    rendererContextAttrs(true).alpha === false &&
    rendererContextAttrs(false) === RENDERER_CONTEXT_ATTRS);
  ok('装饰实例 low/ultra 关、medium/high 开',
    tierSpec('low', 1).decor === false && tierSpec('ultra', 1).decor === false &&
    tierSpec('medium', 1).decor === true && tierSpec('high', 1).decor === true);
  {
    const mk = (name, visible = true) => ({ name, visible, userData: {} });
    const canopy = mk('tree-canopy-far'), glow = mk('streetlight_glow'),
      trunk = mk('tree-trunk'), userHidden = mk('tree-branch', false);
    const scene = { traverse(fn) { [canopy, glow, trunk, userHidden].forEach(fn); } };
    const decor = collectDecorMeshes(scene);
    ok('装饰名单只收树冠/树枝/辉光，不收树干',
      decor.length === 3 && DECOR_MESH_NAMES.includes('tree-canopy-far'));
    ok('关装饰只藏可见的、翻转计数对账',
      applyDecorVisibility(decor, false) === 2 && !canopy.visible && !glow.visible && trunk.visible);
    ok('开装饰只恢复自己藏的，不覆盖用户隐藏',
      applyDecorVisibility(decor, true) === 2 && canopy.visible && glow.visible && !userHidden.visible);
    ok('重复应用幂等', applyDecorVisibility(decor, true) === 0);
  }
  ok('档位阶梯序 ultra<low<medium<high',
    perfTierRank('ultra') < perfTierRank('low') && perfTierRank('low') < perfTierRank('medium') &&
    perfTierRank('medium') < perfTierRank('high') && perfTierRank('bad') === -1);
}

/* ── V-C1 PHM 迟滞 ── */
{
  const mk = () => new PhmController({ warmupMs: 0 });
  // 降档：连续 3 窗 <30
  let phm = mk();
  ok('低帧 1 窗不降', phm.sample({ fps: 20, nowMs: 1000, tier: 'high', ceiling: 'high' }) === null);
  ok('低帧 2 窗不降', phm.sample({ fps: 20, nowMs: 2000, tier: 'high', ceiling: 'high' }) === null);
  const down = phm.sample({ fps: 20, nowMs: 3000, tier: 'high', ceiling: 'high' });
  ok('低帧 3 窗降一档 high->medium', down && down.action === 'downgrade' && down.to === 'medium');
  // 死区清零计数
  phm = mk();
  phm.sample({ fps: 20, nowMs: 1000, tier: 'high', ceiling: 'high' });
  phm.sample({ fps: 20, nowMs: 2000, tier: 'high', ceiling: 'high' });
  phm.sample({ fps: 40, nowMs: 3000, tier: 'high', ceiling: 'high' }); // 死区
  ok('死区后低帧计数重来', phm.sample({ fps: 20, nowMs: 4000, tier: 'high', ceiling: 'high' }) === null &&
     phm.sample({ fps: 20, nowMs: 5000, tier: 'high', ceiling: 'high' }) === null);
  ok('恰好 30fps 不算低帧（死区）', mk().sample({ fps: 30, nowMs: 1000, tier: 'high', ceiling: 'high' }) === null);
  ok('恰好 55fps 不算高帧（死区）', (() => {
    const p = mk();
    for (let i = 1; i <= 12; i++) {
      if (p.sample({ fps: 55, nowMs: i * 1000, tier: 'low', ceiling: 'high' })) return false;
    }
    return true;
  })());
  // 升档：10 窗 >55 且冷却已过，且不越上限
  phm = mk();
  let up = null;
  for (let i = 1; i <= 10; i++) up = phm.sample({ fps: 90, nowMs: i * 1000, tier: 'low', ceiling: 'high' }) || up;
  ok('高帧 10 窗升一档 low->medium', up && up.action === 'upgrade' && up.to === 'medium');
  phm = mk();
  let anyUp = null;
  for (let i = 1; i <= 15; i++) anyUp = phm.sample({ fps: 90, nowMs: i * 1000, tier: 'medium', ceiling: 'medium' }) || anyUp;
  ok('已达用户上限不升档', anyUp === null);
  // 降档后冷却：15s 内不升
  phm = mk();
  for (let i = 1; i <= 3; i++) phm.sample({ fps: 10, nowMs: i * 1000, tier: 'medium', ceiling: 'high' });
  let earlyUp = null;
  for (let i = 4; i <= 13; i++) earlyUp = phm.sample({ fps: 90, nowMs: i * 1000, tier: 'low', ceiling: 'high' }) || earlyUp;
  ok('降档后 15s 冷却内不升（防横跳）', earlyUp === null);
  let lateUp = null;
  for (let i = 14; i <= 20; i++) lateUp = phm.sample({ fps: 90, nowMs: i * 1000, tier: 'low', ceiling: 'high' }) || lateUp;
  ok('冷却过后高帧持续可升回', lateUp && lateUp.action === 'upgrade' && lateUp.to === 'medium');
  // 最低档不再降
  phm = mk();
  let ultraDown = null;
  for (let i = 1; i <= 6; i++) ultraDown = phm.sample({ fps: 5, nowMs: i * 1000, tier: 'ultra', ceiling: 'high' }) || ultraDown;
  ok('ultra 已是最低档不再降', ultraDown === null);
  // 暖机/隐藏/不可见/暂停不判定
  const warm = new PhmController({ warmupMs: 6000 });
  let warmAct = null;
  for (let i = 1; i <= 5; i++) warmAct = warm.sample({ fps: 5, nowMs: i * 1000, tier: 'high', ceiling: 'high' }) || warmAct;
  ok('暖机期低帧不降档', warmAct === null);
  for (const flag of ['hidden', 'paused']) {
    const p = mk(); let act = null;
    for (let i = 1; i <= 5; i++) act = p.sample({ fps: 5, nowMs: i * 1000, tier: 'high', ceiling: 'high', [flag]: true }) || act;
    ok(`${flag} 时低帧不降档`, act === null);
  }
  const pIn = mk(); let actIn = null;
  for (let i = 1; i <= 5; i++) actIn = pIn.sample({ fps: 5, nowMs: i * 1000, tier: 'high', ceiling: 'high', active: false }) || actIn;
  ok('3D 不可见（主动降帧）不降档', actIn === null);
  ok('非法 fps/档位不动作', mk().sample({ fps: NaN, nowMs: 1000, tier: 'high', ceiling: 'high' }) === null &&
     mk().sample({ fps: 5, nowMs: 1000, tier: 'bad', ceiling: 'high' }) === null);
}

/* ── V-C1 光照/天气参数映射 ── */
{
  const noonClear = resolveEnvironmentParams('noon', 'clear', 20000);
  const noonFog = resolveEnvironmentParams('noon', 'fog', 20000);
  ok('浓雾雾密度显著高于晴（天气倍率不再被能见度吃掉）', noonFog.fogDensity > noonClear.fogDensity * 8,
    `${noonFog.fogDensity} vs ${noonClear.fogDensity}`);
  const rain = resolveEnvironmentParams('noon', 'rain', 20000);
  ok('雨天有降水粒子且太阳变弱', rain.rainRate > 0 && rain.sunIntensity < noonClear.sunIntensity);
  const night = resolveEnvironmentParams('night', 'clear', 20000);
  ok('夜晚太阳强度远低于正午且 nightFactor=1', night.sunIntensity < noonClear.sunIntensity * 0.2 && night.nightFactor === 1);
  const dusk = resolveEnvironmentParams('dusk', 'clear', 20000);
  ok('黄昏太阳角在正午与夜晚之间', dusk.angle > noonClear.angle && dusk.angle < night.angle);
  const lowVis = resolveEnvironmentParams('noon', 'clear', 200);
  ok('低能见度雾密度更高', lowVis.fogDensity > noonClear.fogDensity * 10);
  const capped = resolveEnvironmentParams('noon', 'fog', 50);
  ok('雾密度封顶（等效能见度下限 30m）', capped.fogDensity <= Math.sqrt(-Math.log(0.05)) / 30 + 1e-12);
  const noVis = resolveEnvironmentParams('noon', 'storm', null);
  ok('无能见度时用时段雾×天气倍率', noVis.fogDensity > 0.003 && noVis.rainRate >= 10000);
  const bad = resolveEnvironmentParams('midnight', 'hail', 20000);
  ok('非法时段/天气回退且保留请求值', bad.timeOfDay === 'noon' && bad.weather === 'clear' &&
     bad.requestedTime === 'midnight' && bad.requestedWeather === 'hail');
  ok('雪天有雪粒子无雨', (() => { const sn = resolveEnvironmentParams('day', 'snow', 20000); return sn.snowRate > 0 && sn.rainRate === 0; })());
}

/* ── V-C1 相机位姿映射 ── */
{
  ok('七种相机模式齐全', CAMERA_MODES.length === 7);
  const ego = { x: 100, y: 50, z: 0 };
  const chase = followPose('chase', ego, 0); // 朝东
  ok('chase 在车尾后 9m 注视车头前 4m', near(chase.pos[0], 91) && near(chase.look[0], 104) && near(chase.pos[2], -50));
  const driver = followPose('driver', ego, 0);
  ok('driver 在车头内向前看', near(driver.pos[0], 101) && near(driver.look[0], 120));
  const front = followPose('front', ego, 0);
  ok('front 在车头前 8m 回看', near(front.pos[0], 108) && near(front.look[0], 100));
  const top = followPose('top', ego, Math.PI / 2); // 朝北
  ok('top 正上方且 up 取车头前向（防滚转不确定）', near(top.pos[1], 150) && near(top.up[0], 0, 1e-9) && near(top.up[2], -1, 1e-9));
  ok('map/orbit/bev 不走 followPose', followPose('map', ego, 0) === null &&
     followPose('orbit', ego, 0) === null && followPose('bev', ego, 0) === null);
  ok('过渡缓动端点与单调', transitionEase(0) === 0 && transitionEase(1) === 1 &&
     transitionEase(0.25) < transitionEase(0.5) && transitionEase(0.5) < transitionEase(0.75) &&
     near(transitionEase(0.5), 0.5));
  const sub = followPose('chase', { x: 0, y: 0, z: -4.2 }, 0);
  ok('地库下沉压低尾随高度', sub.pos[1] < -4.2 + 3.0 && sub.pos[1] > -4.2 + 1.5);
}

/* ── V-C8 StatsView 默认关/开关判定 ── */
{
  ok('无参数无持久化默认隐藏（D3）', resolveStatsVisibility({}) === false);
  ok('?stats=1 显示', resolveStatsVisibility({ search: '?stats=1' }) === true);
  ok('?stats=0 隐藏且优先于持久化开', resolveStatsVisibility({ search: '?stats=0', stored: '1' }) === false);
  ok('持久化开则显示', resolveStatsVisibility({ stored: '1' }) === true);
  ok('持久化关则隐藏', resolveStatsVisibility({ stored: '0' }) === false);
  ok('其他查询参数不误开', resolveStatsVisibility({ search: '?map=osm&route=main' }) === false);
}

/* ── V-C8 小地图纯模型 ── */
{
  ok('无 store 空态等待自车', buildMinimapModel(null).emptyReason === '等待自车数据');
  ok('无 ego 不拿原点冒充', buildMinimapModel({ entities: [{ x: 0, y: 0 }] }).emptyReason === '等待自车数据');
  ok('有 ego 无路网无实体诚实空态',
    buildMinimapModel({ ego: { x: 0, y: 0, heading: 0 }, entities: [] }).emptyReason === '暂无路网数据');
  const m = buildMinimapModel({
    ego: { x: 0, y: 0, heading: 0 },
    roadNetwork: { edges: [{ nodes: [[-50, 0], [50, 0]] }, { nodes: [[0, -50], [0, 50]] }] },
    entities: [
      { x: 10, y: 0, type: 'vehicle' },
      { x: NaN, y: 0, type: 'vehicle' },
      { x: 5, y: Infinity, type: 'pedestrian' },
      { x: 9999, y: 0, type: 'vehicle' },
      { x: 3, y: 2, type: 'pedestrian' },
      null,
    ],
  });
  ok('非有限/超范围实体剔除，行人保留', m.entities.length === 2 &&
     m.entities.some((e) => e.type === 'pedestrian') && m.emptyReason === null && m.hasRoads);
}

/* ── V-C8 DrivingStatus 纯函数与新鲜度 ── */
{
  const empty = computeDrivingStatus(undefined);
  ok('无数据 hasData=false', empty.hasData === false);
  ok('无 ego 风险为前车未知 idle，不报畅通绿', empty.risk.label === '前车未知' && empty.risk.tone === 'idle');
  ok('无 μ 数据不编造 1.00（hud 口径 μ=--）', empty.muText === 'μ=--' && empty.muScale === null);
  const live = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 10, mu_scale: 0.9 }, perception_entities: [] },
    behavior: { state: 'CRUISE' },
  });
  ok('live 前方畅通 ok', live.risk.label === '前方畅通' && live.risk.tone === 'ok' && live.freshness === 'live');
  const stale = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 10 }, perception_entities: [] },
    behavior: { state: 'CRUISE' },
  }, 'stale');
  ok('stale 不报绿活：风险/行为降 warn 加最后已知前缀',
    stale.risk.tone === 'warn' && stale.risk.label.startsWith('最后已知·') &&
    stale.behavior.tone === 'warn' && stale.freshness === 'stale');
  const demo = applyFreshnessToStatus(live, 'demo');
  ok('demo 前缀演示·且非 ok', demo.risk.label.startsWith('演示·') && demo.risk.tone !== 'ok');
  const unknown = applyFreshnessToStatus(live, 'unknown');
  ok('unknown 降 idle', unknown.risk.tone === 'idle');
  const danger = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 20, vx: 20, vy: 0 },
             entities: [{ x: 12, y: 0, type: 'vehicle', speed: 0, vx: 0, vy: 0 }] },
  }, 'stale');
  ok('stale 不洗白碰撞风险 bad', danger.risk.tone === 'bad');
}


/* ── R2 M1 太阳位置所有权：ego(5000,·) 光源 ≈ ego + dir×120 ── */
{
  const dir = { x: 0.6, y: 0.8, z: 0 };
  const placed = sunPositionForEgo({ x: 5000, y: 200, z: 0 }, dir);
  ok('M1 ego x=5000 光源跟随 ego 不回原点',
    near(placed.position[0], 5000 + 0.6 * SUN_SHADOW_RADIUS, 1e-6) &&
    near(placed.position[1], 0.8 * SUN_SHADOW_RADIUS, 1e-6) &&
    near(placed.target[0], 5000) && near(placed.target[2], 200));
  ok('M1 夜晚 dir.y<0 钳低角度不翻面',
    sunPositionForEgo({ x: 0, y: 0, z: 0 }, { x: 0, y: -1, z: 0 }).position[1] > 0);
  ok('M1 非有限 ego/dir 返回 null 不写 NaN',
    sunPositionForEgo({ x: NaN, y: 0 }, dir) === null &&
    sunPositionForEgo({ x: 0, y: 0 }, { x: NaN, y: 1, z: 0 }) === null);
  const sun = { position: { x: 0, y: 0, z: 0, set(x, y, z) { this.x = x; this.y = y; this.z = z; } },
    target: { position: { x: 0, y: 0, z: 0, set(x, y, z) { this.x = x; this.y = y; this.z = z; } },
              updateMatrixWorld() {} },
    shadow: { camera: { updateProjectionMatrix() {} } },
    userData: { sunDirection: dir } };
  ok('M1 updateSunShadow 集成探针 ego(5000) 光源≈ego+dir×120',
    updateSunShadow({ sun }, { x: 5000, y: 0, z: 0 }) === true &&
    near(sun.position.x, 5000 + 72, 1e-6) && near(sun.target.position.x, 5000));
  ok('M1 毒化 ego 不动光源', updateSunShadow({ sun }, { x: Infinity, y: 0 }) === false &&
    near(sun.position.x, 5000 + 72, 1e-6));
}

/* ── R2 M2 原型链键毒化 ── */
{
  for (const key of ['constructor', '__proto__', 'toString', 'hasOwnProperty', 'valueOf']) {
    const spec = tierSpec(key, 2);
    ok(`M2 tierSpec('${key}') 回退 medium 不毒化`,
      spec.tier === 'medium' && Number.isFinite(spec.pixelRatio) && spec.shadowSize === 2048);
    const env = resolveEnvironmentParams(key, key, 20000);
    ok(`M2 environment('${key}') 回退 noon/clear 全有限`,
      env.timeOfDay === 'noon' && env.weather === 'clear' &&
      Number.isFinite(env.angle) && Number.isFinite(env.sunIntensity) &&
      Number.isFinite(env.fogDensity) && Number.isFinite(env.envIntensity));
  }
  ok('M2 isPerfTier 原型键为假', !isPerfTier('constructor') && isPerfTier('high'));
  ok('M2 behaviorInfo CONSTRUCTOR 不取原型链（hud 口径：未知枚举明示行为未知 idle，不上屏原文）',
    behaviorInfo('CONSTRUCTOR').label === '行为未知' && behaviorInfo('__proto__').tone === 'idle');
  const odd = oddInfo({ weather: 'constructor', lighting: 'toString' }, null);
  ok('M2 oddInfo 原型键天气/时段不产 undefined 标签',
    odd.items.every((it) => typeof it.label === 'string' && it.label.length > 0));
  ok('M2 setResolutionScale NaN 自愈回 1',
    setResolutionScale(null, null, NaN) === 1 && getResolutionScale() === 1);
  setResolutionScale(null, null, 0.5);
  ok('M2 resetResolutionScale 复位', resetResolutionScale() === 1 && getResolutionScale() === 1);
  ok('M2 夜晚 envIntensity 压暗到 0.12',
    near(nightDimming(1).envIntensity, 0.12) && nightDimming(0).envIntensity === 1 &&
    nightDimming(NaN).envIntensity === 1 &&
    resolveEnvironmentParams('night', 'clear', 20000).ambientIntensity <
    resolveEnvironmentParams('noon', 'clear', 20000).ambientIntensity * 0.3);
}

/* ── R2 M3 PHM 计数残留 ── */
{
  const mk = () => new PhmController({ warmupMs: 0 });
  // ultra 到界低帧计数清零：升档后一窗不误降
  let phm = mk();
  for (let i = 1; i <= 10; i++) phm.sample({ fps: 5, nowMs: i * 1000, tier: 'ultra', ceiling: 'high' });
  ok('M3 ultra 到界低帧计数清零', phm.snapshot().consecutiveLow === 0);
  ok('M3 升回 low 后第一低窗不误降',
    phm.sample({ fps: 5, nowMs: 11000, tier: 'low', ceiling: 'high' }) === null);
  // 上限到界高帧计数清零：降档后不绕过迟滞升回
  phm = mk();
  for (let i = 1; i <= 15; i++) phm.sample({ fps: 90, nowMs: i * 1000, tier: 'medium', ceiling: 'medium' });
  ok('M3 上限到界高帧计数清零', phm.snapshot().consecutiveHigh === 0);
  let up = null;
  for (let i = 16; i <= 24; i++) up = phm.sample({ fps: 90, nowMs: i * 1000, tier: 'low', ceiling: 'medium' }) || up;
  ok('M3 降档后仍需满 10 窗才升', up === null);
  // resetCounts + 宽限
  phm = mk();
  phm.sample({ fps: 5, nowMs: 1000, tier: 'high', ceiling: 'high' });
  phm.sample({ fps: 5, nowMs: 2000, tier: 'high', ceiling: 'high' });
  phm.resetCounts(2000, 2000);
  ok('M3 resetCounts 清计数', phm.snapshot().consecutiveLow === 0);
  ok('M3 宽限内不判定', phm.sample({ fps: 5, nowMs: 3000, tier: 'high', ceiling: 'high' }) === null &&
    phm.snapshot().consecutiveLow === 0);
  ok('M3 宽限后重新计数', phm.sample({ fps: 5, nowMs: 5000, tier: 'high', ceiling: 'high' }) === null &&
    phm.snapshot().consecutiveLow === 1);
  ok('M5 PHM 阈值单源', PHM_DEFAULTS.lowFps === 30 && PHM_DEFAULTS.highFps === 55 &&
    new PhmController().snapshot().downgradeWindows === PHM_DEFAULTS.downgradeWindows);
}

/* ── R2 M4 相机非有限守卫 ── */
{
  const pose = followPose('chase', { x: NaN, y: Infinity, z: NaN }, NaN);
  ok('M4 followPose 非有限输入全有限输出',
    pose.pos.every(Number.isFinite) && pose.look.every(Number.isFinite));
  ok('M4 transitionEase NaN 回 0', transitionEase(NaN) === 0);
}

/* ── R2 M5/M6 读数与上报 ── */
{
  const passes = getComposerPassState(
    { passes: [{ enabled: true, constructor: { name: 'RenderPass' } }] },
    tierSpec('low', 1));
  ok('M5 low 档 passes 标注 bypassed', passes[0].bypassed === true &&
    passes[0].effectiveEnabled === false && passes[0].enabled === true);
  const passesHigh = getComposerPassState(
    { passes: [{ enabled: true, constructor: { name: 'RenderPass' } }] },
    tierSpec('high', 1));
  ok('M5 high 档 passes 不 bypass', passesHigh[0].bypassed === false &&
    passesHigh[0].effectiveEnabled === true);
  const tracker = new ReportFailureTracker({ warnIntervalMs: 60000 });
  ok('M6 首次失败告警', tracker.recordFailure(0, new Error('down')) === true);
  ok('M6 限频内不重复告警但计数', tracker.recordFailure(1000, new Error('down')) === false &&
    tracker.snapshot().consecutiveFailures === 2);
  ok('M6 限频过后再次告警', tracker.recordFailure(61000, new Error('down')) === true);
  tracker.recordSuccess();
  ok('M6 成功清零连续失败', tracker.snapshot().consecutiveFailures === 0 &&
    tracker.snapshot().totalFailures === 3);
}

/* ── R2 M8/M9 有效 ego / μ / freshness ── */
{
  const badEgo = computeDrivingStatus({
    scene: { ego: { x: NaN, y: 0, heading: 0, speed: 10 }, entities: [] },
  }, 'live');
  ok('M8 坐标非有限 ego 不报畅通绿（前车未知）', badEgo.risk.tone === 'idle' && badEgo.risk.label === '前车未知');
  const noHeading = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, speed: 10 }, entities: [] },
  }, 'live');
  ok('M8 无 heading 不报畅通绿', noHeading.risk.tone === 'idle');
  ok('M8 hasValidEgo 判定', hasValidEgo({ x: 0, y: 0, heading: 0 }) &&
    !hasValidEgo({ x: 0, y: 0 }) && !hasValidEgo(null));
  ok('M8 muTone 未知 idle/湿滑 warn/良好 ok',
    muTone(null) === 'idle' && muTone(NaN) === 'idle' && muTone('0.9') === 'idle' &&
    muTone(0) === 'idle' && muTone(0.5) === 'warn' && muTone(0.9) === 'ok');
  const muStr = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, mu_scale: '0.9' }, entities: [] },
  }, 'live');
  ok('M8 μ 字符串不收、μ=— idle', muStr.muText === 'μ=--' && muStr.muTone === 'idle');
  const muOk = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, mu_scale: 0.9 }, entities: [] },
  }, 'stale');
  ok('M9 stale μ 降级加前缀不报绿', muOk.muTone === 'warn' && muOk.muText.startsWith('最后已知·μ='));
  const infoStale = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 10 }, entities: [] },
    behavior: { state: 'FOLLOW' },
  }, 'stale');
  ok('M9 info 语义 stale 加最后已知前缀',
    infoStale.behavior.label.startsWith('最后已知·') && infoStale.behavior.tone === 'info');
  ok('M9 空/非法 freshness 按 unknown',
    normalizeFreshness('') === 'unknown' && normalizeFreshness('bogus') === 'unknown' &&
    normalizeFreshness(null) === 'unknown' && normalizeFreshness('live') === 'live');
  const emptyFresh = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 10 }, perception_entities: [] },
  }, '');
  ok('M9 显式空 freshness 不报绿', emptyFresh.freshness === 'unknown' &&
    emptyFresh.risk.tone === 'idle' && emptyFresh.risk.label.startsWith('最后已知·'));
  const bogusFresh = applyFreshnessToStatus(
    computeDrivingStatus({ scene: { ego: { x: 0, y: 0, heading: 0 }, perception_entities: [] } }, 'live'),
    'constructor');
  ok('M9 非法 freshness apply 按 unknown', bogusFresh.freshness === 'unknown' &&
    bogusFresh.risk.tone === 'idle');
}

/* ── R2 M10 StatsView 小窗 ── */
{
  ok('M10 小窗 compact 判定', statsViewportMode(900) === 'compact' &&
    statsViewportMode(1100) === 'compact' && statsViewportMode(1101) === 'full' &&
    statsViewportMode(NaN) === 'full');
  const small = resolveStatsEffectiveVisibility({ visible: true, viewportWidth: 900 });
  ok('M10 小窗打开态有效可见（紧凑形态）', small.visible === true && small.compact === true);
  const smallOff = resolveStatsEffectiveVisibility({ visible: false, viewportWidth: 900 });
  ok('M10 小窗关闭态不可见', smallOff.visible === false);
}

/* ── R2 M11 小地图几何/range/heading/stale ── */
{
  ok('M11 假边不算有路', !isValidMinimapEdge({}) && !isValidMinimapEdge({ nodes: [[0, 0]] }) &&
    !isValidMinimapEdge({ nodes: [[0, 0], [0, 0]] }) &&
    !isValidMinimapEdge({ nodes: [['0', '0'], ['1', '1']] }) &&
    isValidMinimapEdge({ nodes: [[0, 0], [10, 0]] }));
  const fake = buildMinimapModel({
    ego: { x: 0, y: 0, heading: 0 },
    roadNetwork: { edges: [{}, {}] }, entities: [],
  });
  ok('M11 只有假边进诚实空态', fake.hasRoads === false && fake.emptyReason === '暂无路网数据');
  const real = buildMinimapModel({
    ego: { x: 0, y: 0, heading: 0 },
    roadNetwork: { edges: [{ nodes: [[-50, 0], [50, 0]] }] }, entities: [],
  });
  ok('M11 真实 edge 算有路', real.hasRoads === true && real.validEdgeCount === 1 &&
    real.emptyReason === null);
  const nanRange = buildMinimapModel({
    ego: { x: 0, y: 0, heading: 0 },
    roadNetwork: { edges: [{ nodes: [[-50, 0], [50, 0]] }] },
    entities: [{ x: 10, y: 0, type: 'vehicle' }],
  }, NaN);
  ok('M11 NaN range 回退默认不吞实体', nanRange.range === 120 && nanRange.entities.length === 1);
  const nanHeading = buildMinimapModel({
    ego: { x: 0, y: 0, heading: NaN },
    roadNetwork: { edges: [{ nodes: [[-50, 0], [50, 0]] }] }, entities: [],
  });
  ok('M11 heading 非有限进等待空态', nanHeading.emptyReason === '等待自车数据');
  const staleMap = buildMinimapModel({
    ego: { x: 0, y: 0, heading: 0 },
    roadNetwork: { edges: [{ nodes: [[-50, 0], [50, 0]] }] }, entities: [],
  }, 120, 'stale');
  ok('M11/⑥ stale 小地图最后已知标注', staleMap.stale === true &&
    staleMap.label.includes('最后已知'));
  const bogusFresh = buildMinimapModel({
    ego: { x: 0, y: 0, heading: 0 },
    roadNetwork: { edges: [{ nodes: [[-50, 0], [50, 0]] }] }, entities: [],
  }, 120, 'bogus');
  ok('M11 非法 freshness 按 unknown 降级', bogusFresh.freshness === 'unknown' && bogusFresh.stale);
}

/* ── R3 ② BEV 正交绕过 composer（冻结假鸟瞰硬伤） ── */
{
  let composerCalls = 0, directCalls = 0;
  const fakeComposer = { render() { composerCalls++; } };
  const fakeRenderer = { render() { directCalls++; } };
  const ortho = { isOrthographicCamera: true };
  const persp = { isPerspectiveCamera: true };
  ok('R3② BEV ortho+medium 档直渲不走 composer',
    renderFrame(fakeRenderer, fakeComposer, {}, ortho, tierSpec('medium', 1)) === 'direct' &&
    composerCalls === 0 && directCalls === 1);
  ok('R3② BEV ortho+high 档直渲不走 composer',
    renderFrame(fakeRenderer, fakeComposer, {}, ortho, tierSpec('high', 1)) === 'direct' &&
    composerCalls === 0 && directCalls === 2);
  ok('R3② 透视+medium 走 composer',
    renderFrame(fakeRenderer, fakeComposer, {}, persp, tierSpec('medium', 1)) === 'composer' &&
    composerCalls === 1);
  ok('R3② 透视+low 直渲旁路',
    renderFrame(fakeRenderer, fakeComposer, {}, persp, tierSpec('low', 1)) === 'direct');
  const bevPasses = getComposerPassState(
    { passes: [{ enabled: true, constructor: { name: 'RenderPass' } }] },
    tierSpec('medium', 1), true);
  ok('R3② BEV passes 读数标注 bypassed', bevPasses[0].bypassed === true &&
    bevPasses[0].effectiveEnabled === false);
  ok('R3 登记 high 泛灰调参：GTAO 混合下调+曝光补偿+档差保留',
    POSTPROCESS_TUNING.gtaoBlendIntensity < 1 &&
    tierSpec('high', 1).exposure > tierSpec('medium', 1).exposure &&
    tierSpec('high', 1).gtao === true && tierSpec('high', 1).shadowSize === 4096 &&
    POSTPROCESS_TUNING.bloomTech.strength > POSTPROCESS_TUNING.bloomReal.strength);
}

/* ── R3 ④ 相机 NaN ego 保持上一有效位姿 ── */
{
  const last = resolveEgoPose({ x: 500, y: 200, z: 1, heading: 0.5 }, null);
  ok('R3④ 有效 ego 正常解析', last.valid && last.x === 500 && last.heading === 0.5);
  const held = resolveEgoPose({ x: NaN, y: NaN, heading: NaN }, last);
  ok('R3④ NaN ego 保持上一有效位姿不跳原点',
    !held.valid && held.x === 500 && held.y === 200 && held.heading === 0.5);
  const heldStr = resolveEgoPose({ x: '500', y: '200', heading: '0.5' }, last);
  ok('R3④ 字符串坐标 ego 同样保持上一有效', !heldStr.valid && heldStr.x === 500);
  const noHist = resolveEgoPose(null, null);
  ok('R3④ 无历史才回退原点占位', !noHist.valid && noHist.x === 0);
  const zMissing = resolveEgoPose({ x: 510, y: 200, heading: 0.5 }, last);
  ok('R3④ z 缺失沿用上一有效高度', zMissing.valid && zMissing.z === 1);
}

/* ── R3 ⑥ StatsView 锚定场景容器 ── */
{
  const compact = statsPlacement('compact', true);
  ok('R3⑥ 小窗锚定场景 absolute 左上避工具栏',
    compact.position === 'absolute' && compact.left === '10px' &&
    compact.right === 'auto' && compact.bottom === 'auto' && compact.top === '92px');
  const full = statsPlacement('full', true);
  ok('R3⑥ 大窗同样锚定场景不贴视口', full.position === 'absolute' && full.top === '96px');
  ok('R3⑥ 无锚点才 fixed 兜底', statsPlacement('full', false).position === 'fixed');
}

/* ── R3 ⑩ 小地图 hasRoads 范围内可绘制几何 ── */
{
  const ego = { x: 0, y: 0, heading: 0 };
  const far = buildMinimapModel({
    ego, roadNetwork: { edges: [{ nodes: [[10000, 0], [10100, 0]] }] }, entities: [],
  }, 120, 'live');
  ok('R3⑩ 远边假有路探针：整段在范围外不算有路进空态',
    far.hasRoads === false && far.validEdgeCount === 1 &&
    far.drawableEdgeCount === 0 && far.emptyReason === '暂无路网数据');
  const crossing = buildMinimapModel({
    ego, roadNetwork: { edges: [{ nodes: [[-10000, 0], [10000, 0]] }] }, entities: [],
  }, 120, 'live');
  ok('R3⑩ 长边穿越探针：端点全在外但段穿范围算有路',
    crossing.hasRoads === true && crossing.drawableEdgeCount === 1 &&
    crossing.emptyReason === null);
  const parallelOut = buildMinimapModel({
    ego, roadNetwork: { edges: [{ nodes: [[-10000, 500], [10000, 500]] }] }, entities: [],
  }, 120, 'live');
  ok('R3⑩ 长边平行在范围外（500m>180m）不算有路', parallelOut.hasRoads === false);
  const justIn = buildMinimapModel({
    ego, roadNetwork: { edges: [{ nodes: [[-10000, 179], [10000, 179]] }] }, entities: [],
  }, 120, 'live');
  ok('R3⑩ 段距 179m<180m 绘制半径内算有路', justIn.hasRoads === true);
  ok('R3⑩ 字符串节点边口径统一：模型与绘制都拒绝',
    !isValidMinimapEdge({ nodes: [['0', '0'], ['10', '0']] }) &&
    edgeNodesENU({ nodes: [['0', '0'], ['10', '0']] }).length === 0 &&
    edgeNodesENU({ nodes: [[0, 0], ['bad', 0], [10, 0]] }).length === 0);
  ok('R3⑩ edgeIntersectsRange 段-圆判定',
    edgeIntersectsRange([[-100, 0], [100, 0]], 0, 0, 50) === true &&
    edgeIntersectsRange([[-100, 60], [100, 60]], 0, 0, 50) === false &&
    edgeIntersectsRange([[10, 0], [20, 0]], 0, 0, 50) === true);
}

/* ── R3 ⑧⑨ HMI freshness 单源 / hasOwn / μ ── */
{
  const topo = {
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0, mu_scale: 0.9 },
        perception_entities: [] },
      behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1, blocked: false },
      control_debug: { mode: 'MANEUVER', speed: 10, hazard: false },
      odd: { in_odd: true, violations: [], visibility_m: 1200 },
      tor: { state: 'READY' },
      degrade: { active: false },
      safety_evidence: { fault: 'none', action: { immediate_stop: false } },
    },
  };
  const staleHmi = buildHmiState(topo, 'stale');
  ok('R3⑧ stale info 语义色调保留、标签无逐芯片前缀（hud 整条一处限定）',
    !staleHmi.driving.behavior.label.startsWith('最后已知·') &&
    !staleHmi.driving.control.label.startsWith('最后已知·') &&
    staleHmi.alerts.items[0].label.includes('最后已知'));
  ok('R3⑧ stale risk tone 降级不报绿、无逐芯片前缀',
    staleHmi.driving.risk.tone === 'warn' &&
    !staleHmi.driving.risk.label.startsWith('最后已知·'));
  ok('R3⑧ stale 不重复双前缀',
    !staleHmi.driving.behavior.label.startsWith('最后已知·最后已知·') &&
    !staleHmi.driving.risk.label.startsWith('最后已知·最后已知·'));
  const nullHmi = buildHmiState(topo, null);
  ok('R3⑧ freshness null 归 unknown 不报全部正常绿',
    nullHmi.freshness.state === 'unknown' &&
    !nullHmi.alerts.items.some((it) => it.label === '全部正常' && it.tone === 'ok') &&
    nullHmi.driving.risk.tone === 'idle');
  const discHmi = buildHmiState(topo, 'disconnected');
  ok('R3⑧ disconnected 告警级别 crit+连接断开首 chip、无全部正常（hud 严重度口径）',
    discHmi.alerts.level === 'crit' &&
    discHmi.alerts.items[0].label.includes('连接断开') &&
    !discHmi.alerts.items.some((it) => it.label.includes('全部正常')));
  ok('R3⑧ 省略 freshness 按 unknown 不默认 live（hud 口径）、显式 null 同 unknown',
    buildHmiState(topo).freshness.state === 'unknown' && nullHmi.freshness.state === 'unknown');
  const liveHmi = buildHmiState(topo, 'live');
  ok('R3⑧ live 正常报全部正常/畅通',
    liveHmi.alerts.items.some((it) => it.label === '全部正常' && it.tone === 'ok') &&
    liveHmi.driving.risk.tone === 'ok');
  const ctorHmi = buildHmiState({
    metrics: { scene: { ego: { x: 0, y: 0, heading: 0 }, entities: [] },
               behavior: { state: 'CONSTRUCTOR' } },
  }, 'live');
  ok('R3⑨ HmiModel 查表 hasOwn：constructor 机动不毒化',
    ctorHmi.driving.maneuver === '' && typeof ctorHmi.planning.intent === 'string');
  const noMuHmi = buildHmiState({
    metrics: { scene: { ego: { x: 0, y: 0, heading: 0 }, entities: [] } },
  }, 'live');
  ok('R3⑨ muText 无 1.00 死 fallback', noMuHmi.driving.muText === 'μ=--' &&
    noMuHmi.driving.muTone === 'idle');
  ok('R3 登记 μ>2 归未知', muTone(2) === 'ok' && muTone(2.01) === 'idle' &&
    muTone(999) === 'idle');
  const bigMu = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, mu_scale: 999 }, entities: [] },
  }, 'live');
  ok('R3 登记 μ=999 显示 μ=— idle 不报绿', bigMu.muText === 'μ=--' && bigMu.muTone === 'idle');
  ok('R3 登记 ego 字符串坐标严格判定',
    !hasValidEgo({ x: '0', y: '0', heading: '0' }) &&
    computeDrivingStatus({
      scene: { ego: { x: '0', y: '0', heading: '0', speed: 10 }, entities: [] },
    }, 'live').risk.tone === 'idle');
}

/* ── R3 登记 envIntensity 死区读数一致 ── */
{
  ok('R3 登记 envIntensity 死区内不写、收尾 force 对齐',
    envIntensityNeedsApply(0.99, 1) === false &&
    envIntensityNeedsApply(0.99, 1, true) === true &&
    envIntensityNeedsApply(null, 0.5) === true &&
    envIntensityNeedsApply(0.5, 0.9) === true);
}

/* ── R4 BEV ego 可辨识 / 提示条收角标 / HMI 显式 undefined ── */
{
  ok('R4② BEV 默认视野缩小到 90m（自车像素占比翻倍量级）',
    BEV_VIEW_METERS === 90 && BEV_VIEW_METERS < 150);
  ok('R4② BEV+有效 ego 显示标记环且车头朝上',
    bevEgoMarkerState('bev', { x: 1, y: 2, heading: 0.3 }).visible === true &&
    bevEgoMarkerState('bev', { x: 1, y: 2, heading: 0.3 }).headingUp === true);
  ok('R4② 非 BEV 不显示标记环',
    bevEgoMarkerState('chase', { x: 1, y: 2, heading: 0 }).visible === false);
  ok('R4② 无效 ego 不拿中心冒充自车',
    bevEgoMarkerState('bev', null).visible === false &&
    bevEgoMarkerState('bev', { x: NaN, y: 0, heading: 0 }).visible === false &&
    bevEgoMarkerState('bev', { x: '1', y: '2', heading: '0' }).visible === false);
  ok('R4③ 提示条先完整说明、数秒后收小角标',
    bevHintPresentation(0).collapsed === false &&
    bevHintPresentation(BEV_HINT_COLLAPSE_MS - 1).collapsed === false &&
    bevHintPresentation(BEV_HINT_COLLAPSE_MS).collapsed === true &&
    bevHintPresentation(BEV_HINT_COLLAPSE_MS).label === '鸟瞰');
  ok('R4③ 提示文案去黑话（无正交/瞬切/视图类型）',
    !/正交|瞬切|视图类型/.test(bevHintPresentation(0).label) &&
    bevHintPresentation(0).label.includes('车头朝上'));
  const topo = { metrics: { scene: { ego: { x: 0, y: 0, heading: 0 }, entities: [] } } };
  ok('R4 登记 buildHmiState 显式 undefined 归 unknown 不报绿',
    buildHmiState(topo, undefined).freshness.state === 'unknown' &&
    buildHmiState(topo, undefined).driving.risk.tone === 'idle');
  ok('R4 登记 buildHmiState 省略参数同归 unknown 不默认 live（hud 口径）',
    buildHmiState(topo).freshness.state === 'unknown');
  ok('R4 登记 hasRoads 半径口径：179m 算有路、181m 不算（range*1.5=180）',
    buildMinimapModel({ ego: { x: 0, y: 0, heading: 0 },
      roadNetwork: { edges: [{ nodes: [[-10000, 179], [10000, 179]] }] },
      entities: [] }, 120, 'live').hasRoads === true &&
    buildMinimapModel({ ego: { x: 0, y: 0, heading: 0 },
      roadNetwork: { edges: [{ nodes: [[-10000, 181], [10000, 181]] }] },
      entities: [] }, 120, 'live').hasRoads === false);
}

/* ── R5 BEV 标记环帧间快速切回恢复（工程 8.9 唯一差项） ──
 * main.js 是入口模块（import 即 init3DScene、依赖 DOM），Node
 * 门禁内以源码契约探针钉死两处 key 复位，行为本身由真实页面
 * 帧间快速切换实测对账（证据包 R5 章 readings-r5.json）。 */
{
  const mainSrc = readFileSync(
    new URL('../tools/flowboard/js/vis/main.js', import.meta.url), 'utf8');
  const hideStart = mainSrc.indexOf('function _hideBevHint()');
  const hideEnd = mainSrc.indexOf('/** BEV 自车标记环', hideStart);
  const hideBody = hideStart >= 0 && hideEnd > hideStart
    ? mainSrc.slice(hideStart, hideEnd) : '';
  ok('R5 _hideBevHint 隐藏标记的同时清 _bevMarkerKey',
    hideBody.includes("marker.style.display = 'none'") &&
    hideBody.includes("_bevMarkerKey = '';"));
  /* 帧间序列模拟：BEV 已同步 on|live → 切 chase（hide，帧间
   * sync 未跑到 off）→ 立即切回 BEV，sync 算出同一 key。
   * hide 清 key 时不得早退、display 必须恢复；不清则挂死。 */
  let simKey = 'on|live'; let simDisplay = '';
  simDisplay = 'none';                       // _hideBevHint 隐藏
  if (hideBody.includes("_bevMarkerKey = '';")) simKey = '';
  const nextKey = 'on|live';                 // 切回 BEV 首帧 sync
  if (nextKey !== simKey) { simKey = nextKey; simDisplay = ''; }
  ok('R5 帧间 BEV→chase→BEV 切回标记恢复（同 key 不早退挂死）',
    simDisplay === '' && simKey === 'on|live');
  const domStepStart = mainSrc.indexOf("step('dom', () => {");
  const domStepEnd = mainSrc.indexOf('  });', domStepStart);
  const domStepBody = domStepStart >= 0 && domStepEnd > domStepStart
    ? mainSrc.slice(domStepStart, domStepEnd) : '';
  const afterDomStep = domStepEnd >= 0
    ? mainSrc.slice(domStepEnd, domStepEnd + 400) : '';
  ok('R5 dispose dom 步内不再复位 key（抛错不跳过复位）',
    domStepBody.length > 0 && !domStepBody.includes('_bevMarkerKey'));
  ok('R5 dispose dom 步外无条件复位 _bevMarkerKey',
    /\}\);[\s\S]*?_bevMarkerKey = '';/.test(afterDomStep));
}

/* ── 小地图 img 呈现层（右下 tile 冻结根治）──
 * 可见 canvas 与 WebGL 同屏触发冻结 tile（基线 72.6% 冻结帧），
 * 呈现面换 <img>；此处钉 presenter 的在途合并/回收/失败口径。 */
{
  const revoked = [];
  let urlSeq = 0;
  const deps = {
    createObjectURL: () => `blob:fake-${++urlSeq}`,
    revokeObjectURL: (u) => revoked.push(u),
  };
  const img = { src: '', onload: null };
  const callbacks = [];
  const canvas = { toBlob: (cb) => callbacks.push(cb) };
  const presenter = createMinimapPresenter(img, canvas, deps);
  ok('presenter 首帧发起编码', presenter.present() === true && callbacks.length === 1);
  ok('presenter 在途新帧合并 pending 不排队',
    presenter.present() === true && callbacks.length === 1 &&
    presenter.stats().pending === true);
  callbacks.shift()({});  // 首帧编码完成 → 应自动呈现 pending 的最新帧
  ok('presenter 首帧上屏且 pending 触发下一帧编码',
    img.src === 'blob:fake-1' && presenter.stats().presented === 1 &&
    callbacks.length === 1);
  callbacks.shift()({});  // 第二帧完成
  ok('presenter 第二帧上屏', img.src === 'blob:fake-2' &&
    presenter.stats().presented === 2);
  ok('presenter 旧 URL 待新图 load 后回收', revoked.length === 0 &&
    typeof img.onload === 'function');
  img.onload();
  ok('presenter load 后回收旧 URL', revoked.join(',') === 'blob:fake-1');
  presenter.dispose();
  ok('presenter dispose 回收当前 URL 且不再呈现',
    revoked.includes('blob:fake-2') && presenter.present() === false);

  /* load 被跳过的中间帧 URL 也须回收，不泄漏 */
  const revoked2 = [];
  let seq2 = 0;
  const img2 = { src: '', onload: null };
  const cbs2 = [];
  const p2 = createMinimapPresenter(img2,
    { toBlob: (cb) => cbs2.push(cb) },
    { createObjectURL: () => `blob:skip-${++seq2}`,
      revokeObjectURL: (u) => revoked2.push(u) });
  p2.present(); cbs2.shift()({});
  p2.present(); cbs2.shift()({});  // 第二帧未 load 即被第三帧取代
  p2.present(); cbs2.shift()({});
  img2.onload();
  ok('presenter 跳过 load 的中间帧 URL 一并回收',
    revoked2.join(',') === 'blob:skip-1,blob:skip-2' &&
    img2.src === 'blob:skip-3');
  p2.dispose();

  const failImg = { src: '', onload: null };
  const failPresenter = createMinimapPresenter(failImg,
    { toBlob: (cb) => cb(null) }, deps);
  failPresenter.present();
  ok('presenter 编码失败计数且不换图（保留上一帧）',
    failPresenter.stats().failures === 1 && failImg.src === '');
  const noBlob = createMinimapPresenter(failImg, {}, deps);
  ok('presenter 无 toBlob 明确失败不假成功',
    noBlob.present() === false && noBlob.stats().failures === 1);

  /* 结构守护：呈现面必须是 img，离屏 canvas 不挂 DOM */
  const minimapSrc = readFileSync(
    new URL('../tools/flowboard/js/vis/MinimapHUD.js', import.meta.url), 'utf-8');
  ok('小地图呈现面为 img，canvas 仅回退路径挂 DOM',
    minimapSrc.includes("document.createElement('img')") &&
    minimapSrc.includes("pip.dataset.presentation = 'img'") &&
    minimapSrc.split('pip.appendChild(canvas)').length === 2);
}

console.log(`\n=== vis_render_hud: ${pass} pass, ${fail} fail ===`);
process.exit(fail > 0 ? 1 : 0);
