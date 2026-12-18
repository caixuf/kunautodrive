/**
 * vis_vehicle_state.test.mjs — V-C3 车辆呈现状态定向测试
 * 覆盖 D9（模型加载中/失败/降级显式呈现）与新鲜度五态车辆口径
 * （stale 不假活）、姿态/转向钳制、灯光脏数据。
 * 纯函数层，不依赖 THREE（VehicleView 导入需 three-preload）。
 */
import {
  clampSteer, clampBodyAttitude, resolveFreshness, vehiclePresentation,
  MAX_STEER_RAD, MAX_PITCH_RAD, MAX_ROLL_RAD,
} from '../tools/flowboard/js/vis/view/VehicleState.js';
import {
  deriveLightState, isEmergencyBrake, isReverseLight,
  LIGHT_TURN_LEFT, LIGHT_REVERSE,
} from '../tools/flowboard/js/vis/view/VehicleLights.js';
import { ok, done } from './test-utils.mjs';

// ── 新鲜度五态 × 模型 ready ──
const live = vehiclePresentation({ modelStatus: 'ready', freshness: 'live' });
ok('live+ready 不显示徽标且允许动画', !live.showBadge && live.animate && live.blink && !live.dimLights);

for (const fresh of ['stale', 'disconnected', 'unknown']) {
  const p = vehiclePresentation({ modelStatus: 'ready', freshness: fresh });
  ok(fresh + ' 冻结动画/闪烁并降灯光（不假活）',
    p.showBadge && !p.animate && !p.blink && p.dimLights && p.label.length > 0);
}
const demo = vehiclePresentation({ modelStatus: 'ready', freshness: 'demo' });
ok('demo 诚实标注且允许演示动画', demo.showBadge && demo.animate && demo.tone === 'demo');
ok('stale 与 disconnected 文案可区分',
  vehiclePresentation({ modelStatus: 'ready', freshness: 'stale' }).label !==
  vehiclePresentation({ modelStatus: 'ready', freshness: 'disconnected' }).label);

// ── D9 模型状态 ──
const loading = vehiclePresentation({ modelStatus: 'loading', freshness: 'live' });
ok('加载中显式标注临时降级', loading.showBadge && /加载中/.test(loading.label));
const failed = vehiclePresentation({ modelStatus: 'failed', freshness: 'live' });
ok('加载失败显式标注程序化降级且 crit', failed.showBadge && failed.tone === 'crit' && /失败/.test(failed.label));
const degraded = vehiclePresentation({ modelStatus: 'degraded', freshness: 'live' });
ok('备用资产降级显式标注', degraded.showBadge && /降级/.test(degraded.label));
const fb = vehiclePresentation({ modelStatus: 'ready', freshness: 'live', usingFallback: true });
ok('ready 却用 fallback 不许静默', fb.showBadge && /程序化/.test(fb.label));
const both = vehiclePresentation({ modelStatus: 'failed', freshness: 'stale' });
ok('模型失败+stale 双异常仍冻结不假活', !both.animate && both.dimLights && both.tone === 'crit');
const idle = vehiclePresentation({ modelStatus: 'idle', freshness: 'unknown' });
ok('idle+unknown 不报 live', idle.showBadge && !idle.animate);
ok('未知状态输入不崩且不报绿',
  vehiclePresentation({ modelStatus: 'bogus', freshness: 'bogus' }).showBadge &&
  vehiclePresentation().showBadge);

// ── 新鲜度来源优先级 ──
ok('store 显式新鲜度优先', resolveFreshness({ storeState: 'stale', bodyState: 'live' }) === 'stale');
ok('body data-freshness 次之', resolveFreshness({ bodyState: 'disconnected' }) === 'disconnected');
ok('无判读不默认 live', resolveFreshness({}) === 'unknown');
ok('离线页显式 demo', resolveFreshness({ offlineDemo: true }) === 'demo');
ok('脏新鲜度值回落 unknown/demo 口径',
  resolveFreshness({ storeState: 'LIVE!!', bodyState: 42 }) === 'unknown');

// ── 钳制 ──
ok('steer 钳到满舵', clampSteer(99) === MAX_STEER_RAD && clampSteer(-99) === -MAX_STEER_RAD);
ok('steer NaN/Inf 按 0 不编造', clampSteer(NaN) === 0 && clampSteer(Infinity) === 0 && clampSteer(undefined) === 0);
ok('steer 正常值透传', clampSteer(0.2) === 0.2);
const att = clampBodyAttitude(9, -9);
ok('pitch/roll 钳制', att.pitch === MAX_PITCH_RAD && att.roll === -MAX_ROLL_RAD);
const attNaN = clampBodyAttitude(NaN, 'x');
ok('pitch/roll 脏数据按 0', attNaN.pitch === 0 && attNaN.roll === 0);

// ── 灯光脏数据 ──
const dirty = deriveLightState(NaN, Infinity, null);
ok('脏 mask/brake 不编造灯光', !dirty.brake && !dirty.turnL && !dirty.head);
const turn = deriveLightState(LIGHT_TURN_LEFT, 0.5, null);
ok('正常转向+刹车仍成立', turn.turnL && turn.brake);
ok('急刹判定拒绝 Inf', !isEmergencyBrake(Infinity) && isEmergencyBrake(0.8));
ok('倒车灯：掩码/负速/脏数据',
  isReverseLight(0, 'D', LIGHT_REVERSE) && isReverseLight(-1, 'D', 0) &&
  !isReverseLight(NaN, 'D', NaN));

done();
