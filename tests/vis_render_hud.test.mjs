/**
 * vis_render_hud.test.mjs — V-C1 渲染核心 + V-C8 3D HUD 面定向测试
 * 覆盖：画质档规格状态机、PHM 降档/升档迟滞、StatsView 默认关/开关
 * 判定、HUD 纯函数（小地图模型/DrivingStatus 新鲜度）、相机/光照
 * 参数映射。跑法：node --import ./tests/support/three-preload.mjs \
 *   tests/vis_render_hud.test.mjs
 */
import { PhmController, perfTierRank } from '../tools/flowboard/js/vis/core/PerfMonitor.js';
import { tierSpec, PERF_TIER_SPECS } from '../tools/flowboard/js/vis/core/Renderer.js';
import { resolveEnvironmentParams } from '../tools/flowboard/js/vis/core/SkyEnv.js';
import { followPose, transitionEase, CAMERA_MODES } from '../tools/flowboard/js/vis/core/CameraRig.js';
import { resolveStatsVisibility } from '../tools/flowboard/js/vis/view/StatsView.js';
import { buildMinimapModel } from '../tools/flowboard/js/vis/MinimapHUD.js';
import { computeDrivingStatus, applyFreshnessToStatus } from '../tools/flowboard/js/vis/hud/DrivingStatus.js';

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
    buildMinimapModel({ ego: { x: 0, y: 0 }, entities: [] }).emptyReason === '暂无路网数据');
  const m = buildMinimapModel({
    ego: { x: 0, y: 0, heading: 0 },
    roadNetwork: { edges: [{}, {}] },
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
  ok('无 ego 风险为前方未知 idle，不报畅通绿', empty.risk.label === '前方未知' && empty.risk.tone === 'idle');
  ok('无 μ 数据不编造 1.00', empty.muText === 'μ=—' && empty.muScale === null);
  const live = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 10, mu_scale: 0.9 }, entities: [] },
    behavior: { state: 'CRUISE' },
  });
  ok('live 前方畅通 ok', live.risk.label === '前方畅通' && live.risk.tone === 'ok' && live.freshness === 'live');
  const stale = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 10 }, entities: [] },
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

console.log(`\n=== vis_render_hud: ${pass} pass, ${fail} fail ===`);
process.exit(fail > 0 ? 1 : 0);
