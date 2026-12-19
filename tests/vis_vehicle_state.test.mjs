/**
 * vis_vehicle_state.test.mjs — V-C3 车辆呈现状态定向测试
 * 覆盖 D9（模型加载中/失败/降级显式呈现）与新鲜度五态车辆口径
 * （stale 不假活）、姿态/转向钳制、灯光脏数据。
 * 纯函数层，不依赖 THREE（VehicleView 导入需 three-preload）。
 */
import {
  clampSteer, clampBodyAttitude, resolveFreshness, vehiclePresentation,
  aggregateModelStates, sanitizePose, freshnessAnimates, finiteNumber,
  MAX_STEER_RAD, MAX_PITCH_RAD, MAX_ROLL_RAD,
} from '../tools/flowboard/js/vis/view/VehicleState.js';
import {
  deriveLightState, isEmergencyBrake, isReverseLight,
  sanitizeLightMask, sanitizeBrake,
  LIGHT_TURN_LEFT, LIGHT_REVERSE,
} from '../tools/flowboard/js/vis/view/VehicleLights.js';
import { freshnessOf, hasFreshnessSignal, storeFreshnessField } from '../tools/flowboard/js/vis/view/FreshnessState.js';
import { freshnessOf as perceptionFreshnessOf } from
  '../tools/flowboard/js/vis/view/PerceptionState.js';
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
ok('body data-freshness 为 DOM 真相优先', resolveFreshness({ storeState: 'stale', bodyState: 'live' }) === 'live');
ok('store 新鲜度兜底', resolveFreshness({ storeState: 'stale' }) === 'stale');
ok('展厅 demo 不被 store 默认 live 盖过',
  resolveFreshness({ storeState: 'live', offlineDemo: true }) === 'demo');
ok('body stale 盖过展厅 demo',
  resolveFreshness({ bodyState: 'stale', offlineDemo: true }) === 'stale');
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

// ── R2: 双异常双披露 + idle 单独文案 ──
ok('failed+stale 双披露（两问题都在 label/detail）',
  /加载失败/.test(both.label) && /陈旧/.test(both.label) &&
  /程序化/.test(both.detail) && /最后已知/.test(both.detail) &&
  both.issues.length === 2 && both.poseFrozen);
const idleOnly = vehiclePresentation({ modelStatus: 'idle', freshness: 'live' });
ok('idle 单独文案（未开始加载 ≠ 加载中）',
  /未开始加载/.test(idleOnly.label) && !/加载中/.test(idleOnly.label));
ok('loading 文案与 idle 可区分',
  loading.label !== idleOnly.label && /加载中/.test(loading.label));

// ── R2 H2: 聚合全部在场车型计数 ──
const agg = aggregateModelStates([
  { status: 'ready' }, { status: 'failed' }, { status: 'failed' },
  { status: 'loading' }, { status: 'idle' }, { status: 'degraded' },
  { status: 'ready', usingFallback: true }, { status: 'bogus' }, null,
]);
ok('聚合计数 failed/loading/idle/degraded/fallback',
  agg.total === 8 && agg.failed === 2 && agg.loading === 1 &&
  agg.idle === 2 && agg.degraded === 1 && agg.fallback === 1 && agg.ready === 2);
const npcFail = vehiclePresentation({
  freshness: 'live',
  modelStates: [{ status: 'ready' }, { status: 'failed' }],
});
ok('ego ready + NPC failed 仍显式徽标计数（H2）',
  npcFail.showBadge && /加载失败 ×1/.test(npcFail.label) && npcFail.tone === 'crit');
const npcLoading = vehiclePresentation({
  freshness: 'live',
  modelStates: [{ status: 'ready' }, { status: 'loading' }, { status: 'ready', usingFallback: true }],
});
ok('NPC loading + fallback 双计数披露',
  /加载中 ×1/.test(npcLoading.label) && /程序化车模降级 ×1/.test(npcLoading.label));
const allReady = vehiclePresentation({
  freshness: 'live',
  modelStates: [{ status: 'ready' }, { status: 'ready' }],
});
ok('全 ready+live 无徽标', !allReady.showBadge && allReady.animate && !allReady.poseFrozen);
for (const fresh of ['stale', 'disconnected', 'unknown']) {
  ok(fresh + ' poseFrozen 且不动画', !freshnessAnimates(fresh) &&
    vehiclePresentation({ modelStatus: 'ready', freshness: fresh }).poseFrozen);
}
ok('live/demo 允许位姿推进', freshnessAnimates('live') && freshnessAnimates('demo'));

// ── R2: 布尔/字符串不强转编造姿态 ──
ok('steer true/字符串不强转', clampSteer(true) === 0 && clampSteer('0.3') === 0);
const attBool = clampBodyAttitude(true, '0.2');
ok('pitch/roll 布尔/字符串按 0', attBool.pitch === 0 && attBool.roll === 0);
ok('finiteNumber 严格口径',
  finiteNumber(1.5, 9) === 1.5 && finiteNumber('1.5', 9) === 9 &&
  finiteNumber(true, 9) === 9 && finiteNumber(NaN, 9) === 9);
const dirtyLights = deriveLightState(true, '0.9', { isNight: 'yes', visibilityM: '100' });
ok('灯光布尔/字符串不强转', !dirtyLights.brake && !dirtyLights.head && !dirtyLights.fog);
ok('急刹/倒车字符串不强转',
  !isEmergencyBrake('0.9') && !isReverseLight('-2', 'D', '64'));

// ── R2: 位姿净化 NaN/Inf 不瞬移原点 ──
ok('首帧 NaN 位姿返回 null（不摆原点）',
  sanitizePose({ x: NaN, y: Infinity, heading: 0 }) === null);
const lastPose = { x: 10, y: 20, heading: 0.5, z: 1, pitch: 0.1, roll: 0, steer: 0.2 };
const kept = sanitizePose({ x: NaN, y: 25, heading: 'x', steer: true }, lastPose);
ok('单轴 NaN 保留最后已知、有效轴更新',
  kept.x === 10 && kept.y === 25 && kept.heading === 0.5 && kept.steer === 0.2);
const moved = sanitizePose({ x: 11, y: 21, heading: 0.6, pitch: 9, parked_fixed: 'yes' }, lastPose);
ok('正常位姿透传+钳制+parked 只认 true',
  moved.x === 11 && moved.pitch === MAX_PITCH_RAD && moved.parked === false);
ok('px/py 别名仍可用', sanitizePose({ px: 3, py: 4 }).x === 3);

// ── R3 硬伤2: 新鲜度单一优先级冲突用例（V-C3/V-C4 同一实现）──
ok('冲突: body stale 压过 store 粘 live',
  resolveFreshness({ storeState: 'live', bodyState: 'stale' }) === 'stale');
ok('冲突: body disconnected/unknown 同样压过 store live',
  resolveFreshness({ storeState: 'live', bodyState: 'disconnected' }) === 'disconnected' &&
  resolveFreshness({ storeState: 'live', bodyState: 'unknown' }) === 'unknown');
ok('冲突: body live 为 DOM 真相压过 store stale',
  resolveFreshness({ storeState: 'stale', bodyState: 'live' }) === 'live');
// offlineDemo 优先级口径（R5 注释钉死，勿改序）：
//   body[data-freshness] DOM 真相 > offlineDemo > store > unknown。
// 理由：body 是 F0-C3 新鲜度面写回的单一真相，展厅离线页
// 定义上是演示数据（offlineDemo）压过 store 默认粘 live，
// 但真页 body 一旦判 stale/畸形，demo 声明不许把冻结画面
// 洗成可动画演示；body 畸形 fail-closed unknown，不回落。
ok('冲突: offlineDemo 压过 store 粘 live、body 压过 demo',
  resolveFreshness({ storeState: 'live', offlineDemo: true }) === 'demo' &&
  resolveFreshness({ storeState: 'live', bodyState: 'stale', offlineDemo: true }) === 'stale');
{
  const prevDoc = globalThis.document;
  globalThis.document = { body: { dataset: { freshness: 'stale' } } };
  ok('V-C3/V-C4 freshnessOf 同一判读（body stale + store live）',
    freshnessOf({ freshness: 'live' }) === 'stale' &&
    perceptionFreshnessOf({ freshness: 'live' }) === 'stale');
  globalThis.document = prevDoc;
}

// ── R3: 空场幽灵徽标 / 折叠上限 / unknown 升级 / idle 原因 ──
const empty = vehiclePresentation({ modelStates: [], freshness: 'stale' });
ok('空场不编造幽灵徽标（无车无徽标，仍冻结口径）',
  !empty.showBadge && empty.label === '' && empty.poseFrozen && empty.counts.total === 0);
const manyIssues = vehiclePresentation({
  freshness: 'stale',
  modelStates: [
    { status: 'failed', detail: 'truck 404' }, { status: 'loading' },
    { status: 'idle' }, { status: 'degraded' },
    { status: 'ready', usingFallback: true, simplifiedFallback: true },
  ],
});
ok('双异常以上折叠上限（展开2+另有N项，detail封顶）',
  manyIssues.issues.length >= 5 && manyIssues.foldedCount === manyIssues.issues.length - 2 &&
  /另有 \d+ 项/.test(manyIssues.label) && manyIssues.detail.length <= 240 &&
  manyIssues.canRetry);
const unknownYoung = vehiclePresentation({ modelStatus: 'ready', freshness: 'unknown', unknownAgeMs: 500 });
const unknownOld = vehiclePresentation({ modelStatus: 'ready', freshness: 'unknown', unknownAgeMs: 9000 });
ok('unknown 中性校验中、超时升级 warn',
  unknownYoung.tone === 'muted' && /校验中/.test(unknownYoung.label) &&
  unknownOld.tone === 'warn' && unknownOld.unknownEscalated && /长时间未确认/.test(unknownOld.label));
const idleReason = vehiclePresentation({
  freshness: 'live',
  modelStates: [{ status: 'idle', detail: 'loader 未就绪' }],
});
ok('idle 披露原因', /原因：loader 未就绪/.test(idleReason.detail));
const idleDefault = vehiclePresentation({ modelStatus: 'idle', freshness: 'live' });
ok('idle 无原因时给默认出路说明', /initModels/.test(idleDefault.detail));
const simplifiedP = vehiclePresentation({
  freshness: 'live',
  modelStates: [{ status: 'ready', usingFallback: true, simplifiedFallback: true }],
});
ok('简化计数披露+升级策略文案',
  simplifiedP.counts.simplified === 1 && /简化车模 ×1/.test(simplifiedP.label) &&
  /自动升级/.test(simplifiedP.detail));
const staleBody = vehiclePresentation({ modelStatus: 'ready', freshness: 'stale' });
ok('stale 车身去饱和/降亮/冻结标记口径',
  staleBody.bodySaturation < 0.5 && staleBody.bodyBrightness < 0.8 && staleBody.frozenMarker);
ok('live 车身不去饱和无标记',
  live.bodySaturation === 1 && live.bodyBrightness === 1 && !live.frozenMarker);

// ── R3: 有限极端值域钳 ──
const extreme = sanitizePose(
  { x: 1e308, y: -1e308, z: 1e9, heading: 1e6, steer: 99, pitch: 9 });
ok('极端有限坐标/高度/转向钳到值域',
  extreme.x === 100000 && extreme.y === -100000 && extreme.z === 500 &&
  Math.abs(extreme.heading) <= Math.PI && extreme.steer === MAX_STEER_RAD);
ok('灯光掩码域校验（极端/小数/负数无信号）',
  sanitizeLightMask(255) === 255 && sanitizeLightMask(260) === 0 &&
  sanitizeLightMask(4.5) === 0 && sanitizeLightMask(-4) === 0 &&
  sanitizeLightMask(1e20) === 0 && sanitizeLightMask('16') === 0);
ok('brake 域钳 [0,1]',
  sanitizeBrake(99) === 1 && sanitizeBrake(-3) === 0 && sanitizeBrake('0.9') === 0);
const extremeLights = deriveLightState(1e20, 99, null);
ok('极端 mask 不编造灯光、brake 钳后刹车成立',
  !extremeLights.turnL && !extremeLights.head && extremeLights.brake);


// ── R4 硬伤: 新鲜度畸形 fail-closed（存在不回落，缺失才下一级）──
ok('R4 body 空串畸形不回落 store live',
  resolveFreshness({ bodyState: '', storeState: 'live' }) === 'unknown');
ok('R4 body 畸形不回落 showcase demo',
  resolveFreshness({ bodyState: 'bogus', offlineDemo: true, storeState: 'live' }) === 'unknown' &&
  resolveFreshness({ bodyState: '', offlineDemo: true }) === 'unknown');
ok('R4 body 非字符串畸形冻结（数字/布尔/对象）',
  resolveFreshness({ bodyState: 42, storeState: 'live' }) === 'unknown' &&
  resolveFreshness({ bodyState: true, storeState: 'demo' }) === 'unknown' &&
  resolveFreshness({ bodyState: {}, offlineDemo: true }) === 'unknown');
ok('R4 body 缺失（null/undefined）才看下一级',
  resolveFreshness({ bodyState: null, storeState: 'live' }) === 'live' &&
  resolveFreshness({ bodyState: undefined, offlineDemo: true }) === 'demo' &&
  resolveFreshness({ bodyState: null, storeState: null }) === 'unknown');
ok('R4 store 畸形冻结不默认 live（空串/非字符串/大小写）',
  resolveFreshness({ storeState: '' }) === 'unknown' &&
  resolveFreshness({ storeState: 123 }) === 'unknown' &&
  resolveFreshness({ storeState: false }) === 'unknown' &&
  resolveFreshness({ storeState: 'LIVE' }) === 'unknown');
{
  const prevDoc = globalThis.document;
  const prevLoc = globalThis.location;
  // body 属性存在但空串 + store live → unknown（真 DOM getAttribute 通道）
  globalThis.document = { body: { dataset: {},
    getAttribute: (k) => (k === 'data-freshness' ? '' : null) } };
  globalThis.location = { pathname: '/index.html' };
  ok('R4 body 空串属性 + store live → unknown 且有信号',
    freshnessOf({ freshness: 'live' }) === 'unknown' &&
    hasFreshnessSignal({ freshness: 'live' }) === true &&
    perceptionFreshnessOf({ freshness: 'live' }) === 'unknown');
  // showcase 路径 + body 畸形 → unknown 不回落 demo
  globalThis.location = { pathname: '/tools/flowboard/showcase.html' };
  ok('R4 showcase + body 畸形 → unknown 不回落 demo',
    freshnessOf({ freshness: 'live' }) === 'unknown');
  // body 缺失 + showcase → demo（缺失才下一级）
  globalThis.document = { body: { dataset: {},
    getAttribute: () => null } };
  ok('R4 body 缺失 + showcase → demo',
    freshnessOf({ freshness: 'live' }) === 'demo');
  globalThis.location = { pathname: '/index.html' };
  // store 字段存在非 null 即信号（空串/数字/布尔/对象）
  ok('R4 store 非字符串字段即信号且冻结',
    hasFreshnessSignal({ freshness: '' }) === true &&
    hasFreshnessSignal({ freshness: 123 }) === true &&
    hasFreshnessSignal({ freshness: true }) === true &&
    hasFreshnessSignal({ freshness: {} }) === true &&
    freshnessOf({ freshness: 123 }) === 'unknown' &&
    freshnessOf({ freshness: '' }) === 'unknown');
  ok('R4 store 字段缺失/null 无信号，null 才看 freshnessState',
    hasFreshnessSignal({}) === false &&
    hasFreshnessSignal({ freshness: null }) === false &&
    hasFreshnessSignal(null) === false &&
    freshnessOf({ freshness: null, freshnessState: 'live' }) === 'live' &&
    freshnessOf({ freshness: '', freshnessState: 'live' }) === 'unknown' &&
    storeFreshnessField({ freshness: 0 }).present === true);
  globalThis.document = prevDoc;
  globalThis.location = prevLoc;
}

// ── R4 P2: 重复 id/未知车型计数披露 + detail 精简 + 去饱和 ──
{
  const p = vehiclePresentation({
    modelStates: [{ status: 'ready' }], freshness: 'live',
    dataIssues: { duplicateIds: 2, unknownTypes: 3, ignoredEgo: 1 },
  });
  ok('R4 实体异常计数披露（徽标+结构化计数）',
    p.showBadge && /实体数据异常 ×6/.test(p.label) &&
    /重复 id ×2/.test(p.detail) && /未知车型 ×3/.test(p.detail) &&
    p.dataIssues.duplicateIds === 2 && p.dataIssues.unknownTypes === 3);
  const emptyIssues = vehiclePresentation({
    modelStates: [], freshness: 'live',
    dataIssues: { unknownTypes: 4 },
  });
  ok('R4 空场未知车型仍披露（不读成路上没车）',
    emptyIssues.showBadge && /未知车型 ×4/.test(emptyIssues.detail));
  const clean = vehiclePresentation({
    modelStates: [{ status: 'ready' }], freshness: 'live',
    dataIssues: { duplicateIds: 0, unknownTypes: -1, ignoredEgo: 'x' },
  });
  ok('R4 无实体异常不编造徽标（脏计数归零）',
    !clean.showBadge && clean.dataIssues.unknownTypes === 0);
  const stale = vehiclePresentation({ modelStatus: 'ready', freshness: 'stale' });
  const demoP = vehiclePresentation({ modelStatus: 'ready', freshness: 'demo' });
  ok('R4 stale 去饱和与 demo 一眼可辨（饱和差≥0.5）',
    stale.bodySaturation <= 0.32 &&
    demoP.bodySaturation - stale.bodySaturation >= 0.5 &&
    stale.detail.length <= 60);
}

done();
