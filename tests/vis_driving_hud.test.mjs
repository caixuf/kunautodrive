/**
 * vis_driving_hud.test.mjs — 驾驶态势 HUD（vis/hud/DrivingStatus.js）契约
 *
 * 纯函数层：
 *   - 前车判定沿车头方向投影（掉头返程朝 −x 也必须找对前车，与 safety_control 同一几何）
 *   - 相邻车道 / 后方 / 超视距目标不算前车
 *   - TTC 只在接近时有限；风险分级阈值 1.5s / 3s
 *   - 控制模式按严重度取最高（MRM > SAFE > MANEUVER）
 *   - 缺字段不抛错，降级为 null / 未决策
 * 接线层（静态检查）：index.html 有 DOM、app.js 已接线 + 快捷键 + ?hud=0、CSS 在手动驾驶时让位。
 */
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { ok, eq, done } from './test-utils.mjs';
import {
  behaviorInfo, controlModeInfo, findLeadVehicle, ttcRisk, oddInfo, torInfo, deriveP2PStatus,
  computeDrivingStatus, freshnessPresentation, numOrNull, formatTtc, ttcRiskFrac,
  l3EventsInfo, trafficLightInfo,
} from '../tools/flowboard/js/vis/hud/DrivingStatus.js';

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const read = (p) => fs.readFileSync(path.join(repo, p), 'utf8');
const near = (a, b, eps = 1e-6) => Math.abs(a - b) < eps;

console.log('=== driving HUD: lead vehicle geometry ===\n');

const egoEast = { x: 0, y: -1.75, heading: 0, speed: 20, vx: 20, vy: 0, length: 4.6 };
const npc = (x, y, vx, extra = {}) => ({ type: 'car', id: x, x, y, vx, vy: 0, speed: Math.abs(vx), length: 4.6, ...extra });

{
  const lead = findLeadVehicle(egoEast, [npc(50, -1.75, 10)], { laneWidth: 3.5 });
  ok('same-lane car ahead is the lead', !!lead);
  ok('gap = center distance − two half lengths', near(lead.gap, 50 - 4.6));
  ok('closing = ego along − lead along', near(lead.closing, 10));
  ok('ttc = gap / closing', near(lead.ttc, (50 - 4.6) / 10));
}
{
  const lead = findLeadVehicle(egoEast, [npc(30, -1.75, 25)], { laneWidth: 3.5 });
  ok('pulling-away lead → ttc = ∞', lead && lead.ttc === Infinity);
}
ok('adjacent-lane car (lat 3.5m) is not the lead',
  findLeadVehicle(egoEast, [npc(20, 1.75, 0)], { laneWidth: 3.5 }) === null);
ok('car behind is not the lead',
  findLeadVehicle(egoEast, [npc(-20, -1.75, 30)], { laneWidth: 3.5 }) === null);
ok('car beyond horizon is not the lead',
  findLeadVehicle(egoEast, [npc(400, -1.75, 0)], { laneWidth: 3.5, horizon: 150 }) === null);
ok('ego entity itself is skipped',
  findLeadVehicle(egoEast, [{ type: 'ego', x: 10, y: -1.75 }], {}) === null);
{
  const lead = findLeadVehicle(egoEast, [npc(80, -1.75, 0), npc(40, -1.75, 0), npc(60, -1.75, 0)], {});
  ok('nearest of several same-lane cars wins', lead && near(lead.gap, 40 - 4.6));
}
{
  /* 掉头返程：ego 朝 −x（heading=π），前车在 x=−40，同向行驶 vx=−5。
   * 用世界 dx 判断会把它当"后方"漏掉——必须沿车头投影。 */
  const egoWest = { x: 0, y: 1.75, heading: Math.PI, speed: 15, vx: -15, vy: 0, length: 4.6 };
  const lead = findLeadVehicle(egoWest, [npc(-40, 1.75, -5)], { laneWidth: 3.5 });
  ok('return leg (heading=π): lead at −x is found', !!lead);
  ok('return leg: closing uses heading projection (15 − 5 = 10)', lead && near(lead.closing, 10, 1e-9));
  ok('return leg: car at +x is behind, not lead',
    findLeadVehicle(egoWest, [npc(40, 1.75, -5)], { laneWidth: 3.5 }) === null);
}
{
  const lead = findLeadVehicle(egoEast, [{ type: 'car', x: 30, y: -1.75, speed: 5, heading: 0, length: 4.6 }], {});
  ok('missing vx/vy falls back to speed projected on ego heading', lead && near(lead.leadSpeed, 5));
}
ok('null ego → null', findLeadVehicle(null, [npc(10, 0, 0)]) === null);
ok('non-array entities → null', findLeadVehicle(egoEast, null) === null);

console.log('\n=== driving HUD: risk / labels ===\n');

eq('no lead → none', ttcRisk(null).level, 'none');
eq('ttc 1.0s → danger', ttcRisk({ ttc: 1.0, gap: 10, closing: 10 }).level, 'danger');
eq('ttc 2.5s → caution', ttcRisk({ ttc: 2.5, gap: 25, closing: 10 }).level, 'caution');
eq('ttc 5s → safe', ttcRisk({ ttc: 5, gap: 50, closing: 10 }).level, 'safe');
eq('gap 1m while closing → danger', ttcRisk({ ttc: 10, gap: 1, closing: 0.1 }).level, 'danger');
eq('gap 1m but separating → safe', ttcRisk({ ttc: Infinity, gap: 1, closing: -1 }).level, 'safe');

eq('CRUISE → 巡航', behaviorInfo('CRUISE').label, '巡航');
eq('U_TURN → 掉头', behaviorInfo('U_TURN').label, '掉头');
eq('EMERGENCY tone bad', behaviorInfo('EMERGENCY').tone, 'bad');
eq('NA → 未决策', behaviorInfo('NA').label, '未决策');
eq('unknown state → 行为未知（不上屏原文）', behaviorInfo('FOO_BAR').label, '行为未知');

eq('MRM+MANEUVER → MRM wins', controlModeInfo('MRM+MANEUVER').tone, 'bad');
eq('DATA_TIMEOUT+SAFE → bad', controlModeInfo('DATA_TIMEOUT+SAFE').tone, 'bad');
eq('HOLD+SAFE → warn', controlModeInfo('HOLD+SAFE').tone, 'warn');
eq('HOLD+MANEUVER → info', controlModeInfo('HOLD+MANEUVER').tone, 'info');
eq('HOLD → ok', controlModeInfo('HOLD').tone, 'ok');
eq('HOLD + hazard → warn', controlModeInfo('HOLD', true).tone, 'warn');
eq('empty mode → idle', controlModeInfo('').tone, 'idle');

eq('clear/day/1km → ODD 推断·域内', oddInfo({ weather: 'clear', lighting: 'day', visibility_m: 1000 }).label, 'ODD 推断·域内');
eq('rain → ODD 推断·边缘', oddInfo({ weather: 'rain', lighting: 'day', visibility_m: 800 }).label, 'ODD 推断·边缘');
eq('fog → ODD 推断·疑似超出', oddInfo({ weather: 'fog', lighting: 'day', visibility_m: 800 }).label, 'ODD 推断·疑似超出');
eq('visibility 100m → ODD 推断·疑似超出', oddInfo({ weather: 'clear', visibility_m: 100 }).label, 'ODD 推断·疑似超出');
eq('no env → ODD 未知', oddInfo({}).label, 'ODD 未知');

console.log('\n=== driving HUD: torInfo ===\n');

eq('tor undefined → L3 未知（不编造关闭）', torInfo(undefined).label, 'L3 未知');
eq('tor undefined tone → idle', torInfo(undefined).tone, 'idle');
eq('tor null state → empty', torInfo(null).state, '');
eq('tor null countdown_s → null（不编造 0）', torInfo(null).countdown_s, null);
eq('tor null reason → empty', torInfo(null).reason, '');
ok('tor null dms → null', torInfo(null).dms === null);
eq('tor empty object → L3 未知', torInfo({}).label, 'L3 未知');
eq('tor OFF → L3 关闭', torInfo({ state: 'OFF' }).label, 'L3 关闭');
eq('tor OFF tone → idle', torInfo({ state: 'OFF' }).tone, 'idle');
eq('tor READY → L3 就绪', torInfo({ state: 'READY' }).label, 'L3 就绪');
eq('tor READY tone → idle', torInfo({ state: 'READY' }).tone, 'idle');
eq('tor ACTIVE → L3 激活', torInfo({ state: 'ACTIVE' }).label, 'L3 激活');
eq('tor ACTIVE tone → ok', torInfo({ state: 'ACTIVE' }).tone, 'ok');

{
  const tr = torInfo({ state: 'TOR_REQUESTED', countdown_s: 7.23, reason: 'visibility' });
  eq('tor TOR_REQUESTED label with countdown', tr.label, '接管请求 (7.2s)');
  eq('tor TOR_REQUESTED tone → bad', tr.tone, 'bad');
  eq('tor TOR_REQUESTED reason passthrough', tr.reason, 'visibility');
  ok('tor TOR_REQUESTED countdown numeric', near(tr.countdown_s, 7.23));
}
{
  const dt = torInfo({
    state: 'DRIVER_TAKEOVER',
    dms: { attention: true, will_takeover: true, takeover_latency_s: 1.5 },
  });
  eq('tor DRIVER_TAKEOVER → 驾驶员接管', dt.label, '驾驶员接管');
  eq('tor DRIVER_TAKEOVER tone → info', dt.tone, 'info');
  ok('tor dms passthrough', dt.dms && dt.dms.attention === true && dt.dms.will_takeover === true);
}
{
  const mrm = torInfo({ state: 'MRM', reason: 'timeout' });
  eq('tor MRM → MRM 风险减速', mrm.label, 'MRM 风险减速');
  eq('tor MRM tone → bad', mrm.tone, 'bad');
  eq('tor MRM reason passthrough', mrm.reason, 'timeout');
}

console.log('\n=== driving HUD: oddInfo authoritative ===\n');

eq('empty oddMetric falls back to scene inference', oddInfo({ weather: 'clear', visibility_m: 1000 }, {}).label, 'ODD 推断·域内');
{
  const o1 = oddInfo({ weather: 'clear' }, { in_odd: true, violations: [], visibility_m: 1200 });
  eq('authoritative odd in_odd true → ODD 域内', o1.label, 'ODD 域内');
  eq('authoritative odd in_odd true tone → ok', o1.tone, 'ok');
  ok('odd items preserves visibility', o1.items.some((it) => it.label === '能见度 1.2km' && it.tone === 'ok'));
}
{
  const o2 = oddInfo(null, { in_odd: false, violations: ['visibility'], visibility_m: 80 });
  eq('authoritative odd in_odd false → 超出 ODD', o2.label, '超出 ODD');
  eq('authoritative odd in_odd false tone → bad', o2.tone, 'bad');
  ok('violation visibility mapped to 能见度超限', o2.items.some((it) => it.label === '能见度超限' && it.tone === 'bad'));
}
{
  const viols = ['loc_diverged', 'loc_untrustworthy', 'loc_stale', 'route_stale', 'degraded', 'weather'];
  const o3 = oddInfo(null, { in_odd: false, violations: viols });
  eq('all violations mapped', o3.label, '超出 ODD');
  const mapped = o3.items.map((it) => it.label);
  ok('loc_diverged mapped', mapped.includes('定位发散'));
  ok('loc_untrustworthy mapped', mapped.includes('定位不可信'));
  ok('loc_stale mapped', mapped.includes('定位超时'));
  ok('route_stale mapped', mapped.includes('路线超时'));
  ok('degraded mapped', mapped.includes('系统降级'));
  ok('weather mapped', mapped.includes('天气超限'));
}
{
  const o4 = oddInfo(null, { in_odd: false, violations: [] });
  eq('in_odd false with empty violations → 超出 ODD', o4.label, '超出 ODD');
  eq('in_odd false tone → bad', o4.tone, 'bad');
}

console.log('\n=== driving HUD: computeDrivingStatus ===\n');

{
  const st = computeDrivingStatus(undefined);
  ok('undefined metrics → hasData false, no throw', st.hasData === false && st.speed === null);
  eq('undefined metrics → behavior 未决策', st.behavior.label, '未决策');
  eq('undefined metrics → tor L3 未知', st.tor.label, 'L3 未知');
  eq('undefined metrics → odd ODD 未知', st.odd.label, 'ODD 未知');
}
{
  const metrics = {
    scene: {
      ego: egoEast, lane: { width: 3.5, count: 4 },
      weather: 'clear', lighting: 'day', visibility_m: 1000,
      entities: [{ type: 'ego', ...egoEast }, npc(30, -1.75, 15)],
      perception_entities: [npc(25, -1.75, 15)],
    },
    behavior: { state: 'FOLLOW', target_speed: 20, committed_lane: 1, lane_count: 4 },
    control_debug: { mode: 'HOLD+SAFE', throttle: 2, brake: -1, steer: 0.1, target_speed: 18 },
    planning_debug: { driver_mode: 'NOA:ACTIVE' },
  };
  const st = computeDrivingStatus(metrics);
  ok('hasData', st.hasData);
  ok('speedKmh = speed × 3.6', near(st.speedKmh, 72));
  ok('perceived entities preferred over truth', st.perceptionSource === '感知' && near(st.lead.gap, 25 - 4.6));
  ok('pedals clamped to [0,1]', st.throttle === 1 && st.brake === 0);
  ok('steer rad → deg', near(st.steerDeg, 0.1 * 180 / Math.PI));
  eq('behavior FOLLOW → 跟车', st.behavior.label, '跟车');
  eq('control HOLD+SAFE → 安全介入', st.control.label, '安全介入');
  eq('driver mode Chinese mapped', st.driverMode, '领航辅助·激活');
  ok('lane index/count', st.lane && st.lane.index === 1 && st.lane.count === 4);
  eq('cruise from behavior.target_speed', st.cruiseSpeed, 20);
  eq('command from control_debug.target_speed', st.commandSpeed, 18);
}
{
  const l3Metrics = {
    scene: { ego: egoEast, weather: 'clear', visibility_m: 1000 },
    odd: {
      in_odd: false,
      violations: ['visibility'],
      visibility_m: 80,
    },
    tor: {
      state: 'TOR_REQUESTED',
      countdown_s: 5.5,
      reason: 'visibility',
      dms: { attention: true, will_takeover: true, takeover_latency_s: 1.2 },
    },
  };
  const st = computeDrivingStatus(l3Metrics);
  ok('computeDrivingStatus exports tor', !!st.tor);
  eq('st.tor.label reflects countdown', st.tor.label, '接管请求 (5.5s)');
  eq('st.tor.tone is bad', st.tor.tone, 'bad');
  eq('st.tor.reason is visibility', st.tor.reason, 'visibility');
  ok('st.tor.dms attention is true', st.tor.dms && st.tor.dms.attention === true);
  eq('st.odd.label is 超出 ODD', st.odd.label, '超出 ODD');
  eq('st.odd.tone is bad', st.odd.tone, 'bad');
  ok('st.odd.items has violation', st.odd.items.some((it) => it.label === '能见度超限'));
}
{
  const st = computeDrivingStatus({
    scene: { ego: egoEast, entities: [npc(30, -1.75, 15)], perception_entities: [] },
  });
  ok('empty perception list → fall back to truth entities', st.perceptionSource === '真值' && !!st.lead);
}

console.log('\n=== driving HUD: wiring ===\n');

const html = read('tools/flowboard/index.html');
const app = read('tools/flowboard/js/app.js');
const css = read('tools/flowboard/css/style.css');
const mod = read('tools/flowboard/js/vis/hud/DrivingStatus.js');

for (const id of ['drive-hud', 'dh-kmh', 'dh-beh', 'dh-ctl', 'dh-risk', 'dh-gap', 'dh-ttc', 'dh-thr', 'dh-brk', 'dh-odd', 'dh-tor', 'dh-incident', 'incident-timeline']) {
  ok('index.html has #' + id, html.includes('id="' + id + '"'));
}
ok('app.js imports computeDrivingStatus', /import \{ computeDrivingStatus[^}]*\} from '\.\/vis\/hud\/DrivingStatus\.js'/.test(app));
/* R9 接线口径变更：updateAll 只调原子同帧 updateHudHmi(false)
 * （共享限流门+同一 snapshot），不再两边各调各的。 */
ok('app.js calls updateHudHmi from updateAll (R9 same-frame)',
  /updateHudHmi\(false\)/.test(app) && !/updateDriveHud\(false\)/.test(app));
ok('app.js handles st.tor', app.includes('st.tor'));
ok('app.js handles /api/incident/trace', app.includes('/api/incident/trace'));
ok('app.js binds shortcut I', read('tools/flowboard/js/observe.js').includes("case 'i': return 'toggle-drive-hud'") && app.includes('toggleDriveHud()'));
ok('app.js honors ?hud=0', app.includes("params.get('hud') === '0'"));
ok('CSS hides HUD in manual game mode', css.includes('#game-hud.active~#drive-hud'));
ok('module uses Coord.forwardENU (no raw Math.sin/cos)', mod.includes("from '../math/Coord.js'") && !/Math\.(sin|cos)\(/.test(mod));

console.log('\n=== driving HUD: deriveP2PStatus & modern-web HUD ===\n');

{
  const nonP2p = deriveP2PStatus({ scene: { ego: egoEast }, planning_debug: { active_scenario: 'LANE_FOLLOW' } });
  eq('non-P2P scene sets isP2P=false', nonP2p.isP2P, false);
  eq('missing loc_mode yields empty label', nonP2p.locLabel, '');

  const p2pB1 = deriveP2PStatus({
    scene: {
      ego: { x: 10, y: 0, z: -4.5 },
      park_out: { enabled: true, exit_x: 38 },
      parking_slots: [{ x: 3222, occupied: true }, { x: 3230.5, occupied: true }, { x: 3239.15, occupied: false }],
    },
    fusion_localization: { loc_mode: 'SLAM_INDOOR' },
    planning_debug: { active_scenario: 'PARK_OUT', selected_slot_index: 2 },
  });
  eq('P2P enabled when park_out/parking_slots present', p2pB1.isP2P, true);
  eq('SLAM_INDOOR locLabel', p2pB1.locLabel, 'SLAM 室内定位');
  eq('B1 park-out stageIndex = 0', p2pB1.stageIndex, 0);
  eq('selected slot text reflects P3/3', p2pB1.slotText, '车位 P3/3');

  const p2pRamp = deriveP2PStatus({
    scene: {
      ego: { x: 180, y: 0, z: -2.0 },
      park_out: { enabled: true, exit_x: 38 },
      parking_slots: [{ x: 3222, occupied: false }],
    },
    fusion_localization: { loc_mode: 'GNSS_FUSION' },
    planning_debug: { active_scenario: 'LANE_FOLLOW', selected_slot_index: -1 },
  });
  eq('GNSS_FUSION locLabel', p2pRamp.locLabel, 'GNSS 融合定位');
  eq('open ramp stageIndex = 1', p2pRamp.stageIndex, 1);

  const p2pValet = deriveP2PStatus({
    scene: {
      ego: { x: 3210, y: 0, z: 0 },
      park_out: { enabled: true, exit_x: 38 },
      parking_slots: [{ x: 3222, occupied: true }, { x: 3230.5, occupied: true }, { x: 3239.15, occupied: false }],
    },
    fusion_localization: { loc_mode: 'GNSS_FUSION' },
    planning_debug: { active_scenario: 'VALET_PARKING', selected_slot_index: 2 },
  });
  eq('surface park-in stageIndex = 3', p2pValet.stageIndex, 3);
  eq('surface park-in stageLabel', p2pValet.stageLabel, '地面寻位泊入');
}

for (const id of ['dh-loc-mode', 'dh-p2p-stages']) {
  ok('index.html has P2P HUD #' + id, html.includes('id="' + id + '"'));
}
ok('CSS applies contain: layout style & tabular-nums to HUD',
  /contain:\s*layout style/.test(css) && /font-variant-numeric:\s*tabular-nums/.test(css));
ok('app.js dirty-checks HUD text/classes/widths',
  app.includes('_ldSet') && app.includes('_dhChip') && app.includes('_dhWidth'));
ok('index.html has traffic-light HUD #dh-tl', html.includes('id="dh-tl"'));

{
  const tlStatus = computeDrivingStatus({
    scene: {
      ego: { x: 520, y: -1.75, heading: 0, speed: 0 },
      traffic_lights: [
        { id: 0, x: 538.5, y: -1.75, approach_heading: 0, state: 'red', remain_s: 4.2, has_left_arrow: true, left_state: 'green', left_remain_s: 9.1 },
        { id: 2, x: 561.75, y: -21.5, approach_heading: Math.PI / 2, state: 'red', remain_s: 12.0, has_left_arrow: false },
      ],
    },
  }).trafficLight;
  ok('trafficLight detects same-direction ahead TL', Boolean(tlStatus && tlStatus.visible));
  ok('R4 left-turn GREEN while straight RED reports BAD (worst phase, not green)',
    tlStatus.tone === 'bad' && tlStatus.label.includes('↑红') && tlStatus.label.includes('←绿'));

  const liveEntityTl = computeDrivingStatus({
    scene: {
      ego: { x: 510, y: -1.75, heading: 0, speed: 5 },
      entities: [
        { id: 52, type: 'tl', x: 545, y: -8.5, stop_x: 538.5, stop_y: -1.75, approach_heading: 0, state: 'red', remain_s: 3.1, has_left_arrow: true, left_state: 'green', left_remain_s: 7.4 },
      ],
    },
  }).trafficLight;
  ok('trafficLight falls back to live scene.entities type=tl',
    Boolean(liveEntityTl && liveEntityTl.visible && liveEntityTl.has_left_arrow && liveEntityTl.label.includes('←绿')));
}

console.log('\n=== driving HUD: F1-C3 freshness five-state presentation ===\n');
{
  eq('live label', freshnessPresentation('live').label, '实时数据');
  eq('live no prefix', freshnessPresentation('live').prefix, '');
  const stale = freshnessPresentation({ state: 'stale', dataAgeSec: 75 });
  eq('stale label with age', stale.label, '最后已知 · 数据陈旧 1分15秒');
  eq('stale>30s tone crit（单处升级）', stale.tone, 'crit');
  eq('stale<=30s tone warn', freshnessPresentation({ state: 'stale', dataAgeSec: 30 }).tone, 'warn');
  eq('no per-chip prefix', stale.prefix, '');
  eq('disconnected tone crit (red, not amber)', freshnessPresentation('disconnected').tone, 'crit');
  ok('disconnected label last-known', freshnessPresentation('disconnected').label.includes('连接断开'));
  eq('unknown tone grey', freshnessPresentation('unknown').tone, 'unknown');
  eq('demo tone violet, no prefix', freshnessPresentation('demo').tone + freshnessPresentation('demo').prefix, 'demo');
  eq('missing freshness → unknown, never live', freshnessPresentation(null).state, 'unknown');
  eq('garbage freshness → unknown', freshnessPresentation('LIVE-ish').state, 'unknown');
  ok('numOrNull null/empty/bool → null', numOrNull(null) === null && numOrNull('') === null && numOrNull(true) === null);
  eq('numOrNull numeric string', numOrNull('3.5'), 3.5);
}

console.log('\n=== driving HUD: F1-C3 honest empty / boundaries ===\n');
{
  const st = computeDrivingStatus({});
  ok('empty metrics hasData false', st.hasData === false);
  ok('empty throttle/brake/steer null (not fake 0)',
    st.throttle === null && st.brake === null && st.steerDeg === null);
  eq('empty mu unknown', st.muText, 'μ=--');
  eq('empty attitude unknown', st.attitudeText, 'P -- · R --');
  eq('empty scenario unknown (not LANE_FOLLOW)', st.scenarioStageText, '--');
  eq('empty perception source unknown (not 真值)', st.perceptionSource, '未知');
  eq('empty risk unknown (not 前方畅通)', st.risk.label, '前车未知');
  eq('empty risk tone idle', st.risk.tone, 'idle');
  ok('empty-object ego is not data', computeDrivingStatus({ scene: { ego: {} } }).hasData === false);
}
{
  /* 有实体面且本车道无前车 → 才许报前方畅通 */
  const st = computeDrivingStatus({ scene: { ego: egoEast, entities: [{ type: 'ego', ...egoEast }] } });
  eq('entity surface + no lead → 前方畅通', st.risk.label, '前方畅通');
  const st2 = computeDrivingStatus({ scene: { ego: egoEast } });
  eq('ego but no entity surface → 前车未知', st2.risk.label, '前车未知');
}
{
  /* TTC 分级边界：恰 1.5 caution、恰 3.0 safe、gap 恰 2 不 danger */
  eq('ttc exactly 1.5 → caution', ttcRisk({ ttc: 1.5, gap: 15, closing: 10 }).level, 'caution');
  eq('ttc just under 1.5 → danger', ttcRisk({ ttc: 1.499, gap: 15, closing: 10 }).level, 'danger');
  eq('ttc exactly 3.0 → safe', ttcRisk({ ttc: 3.0, gap: 30, closing: 10 }).level, 'safe');
  eq('gap exactly 2 closing → not danger by gap', ttcRisk({ ttc: 10, gap: 2, closing: 0.2 }).level, 'safe');
  /* ODD 能见度边界：150 warn / 400 ok */
  eq('visibility 149 → 推断疑似超出', oddInfo({ visibility_m: 149 }).label, 'ODD 推断·疑似超出');
  eq('visibility 150 → 推断边缘', oddInfo({ visibility_m: 150 }).label, 'ODD 推断·边缘');
  eq('visibility 399 → 推断边缘', oddInfo({ visibility_m: 399 }).label, 'ODD 推断·边缘');
  eq('visibility 400 → 推断域内', oddInfo({ visibility_m: 400 }).label, 'ODD 推断·域内');
  /* 权威 ODD：in_odd 缺失不编造超出 */
  eq('odd metric without in_odd → 未知', oddInfo(null, { visibility_m: 1000 }).label, 'ODD 未知');
  eq('odd in_odd true + violations → 超出',
    oddInfo(null, { in_odd: true, violations: ['weather'] }).label, '超出 ODD');
}
{
  /* 倒车速度带符号；车道越界不显示 */
  const st = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: -2 } },
    behavior: { state: 'U_TURN', committed_lane: 4, lane_count: 4 },
  });
  ok('reverse speedKmh signed', near(st.speedKmh, -7.2));
  ok('committed_lane == lane_count → lane null', st.lane === null);
}

console.log('\n=== driving HUD: F1-C3 small-window layout contract ===\n');
{
  ok('CSS never hides ODD column', !/\.dh-odd\{display:none\}/.test(css));
  ok('HUD wraps instead of cropping', /#drive-hud\{[^}]*flex-wrap:wrap/.test(css));
  ok('HUD width capped with margin', css.includes('width:min(1240px,calc(100% - 28px))'));
  ok('secondary chips hide first at <=1180', css.includes('#dh-scenario-stage,#dh-bev-count{display:none!important}'));
  ok('900 breakpoint R3 lead/odd bases', css.includes('#drive-hud .dh-lead{flex:0 1 172px}')
    && css.includes('#drive-hud .dh-odd{flex:0 1 108px}'));
  ok('index has dh-fresh last-known label', html.includes('id="dh-fresh"'));
  ok('index initial placeholders honest (no fake clear/mu/scenario)',
    !html.includes('id="dh-risk" class="dh-chip tone-ok">前方畅通')
    && !html.includes('>μ=1.00<') && !html.includes('>LANE_FOLLOW · CRUISE<'));
  const pkg = JSON.parse(read('package.json'));
  ok('vis_driving_hud wired into hmi:check gate',
    pkg.scripts['hmi:check'].includes('tests/vis_driving_hud.test.mjs'));
  ok('hmi:check reached from vis:check:all', pkg.scripts['vis:check:all'].includes('npm run hmi:check'));
}

console.log('\n=== driving HUD: R2 honest negatives ===\n');
{
  /* numOrNull 负例：bool/空白串/数组/对象全拒 */
  for (const v of [true, false, '  ', [], [5], {}, { valueOf: () => 5 }, NaN, Infinity]) {
    ok('numOrNull rejects ' + String(v), numOrNull(v) === null);
  }
  eq('numOrNull numeric string with spaces', numOrNull(' 3.5 '), 3.5);
  eq('numOrNull zero is real', numOrNull(0), 0);
}
{
  /* 前车不可算 → 前车未知 idle，不许前方畅通 */
  const noHeading = computeDrivingStatus({ scene: {
    ego: { x: 0, y: 0, speed: 5 }, entities: [{ type: 'ego' }] } });
  eq('heading missing → 前车未知', noHeading.risk.label, '前车未知');
  eq('heading missing tone idle', noHeading.risk.tone, 'idle');
  const nanPose = computeDrivingStatus({ scene: {
    ego: { x: NaN, y: 0, heading: 0, speed: 5 }, entities: [] } });
  eq('ego x NaN → 前车未知', nanPose.risk.label, '前车未知');
  const boolPose = computeDrivingStatus({ scene: {
    ego: { x: true, y: 0, heading: 0, speed: 5 }, entities: [] } });
  eq('ego x bool → 前车未知', boolPose.risk.label, '前车未知');
  eq('ttcRisk NaN ttc → unknown', ttcRisk({ ttc: NaN, gap: 10, closing: 1 }).level, 'unknown');
  eq('ttcRisk null ttc → 前车未知', ttcRisk({ ttc: null, gap: 10, closing: null }).label, '前车未知');
  eq('ttcRisk NaN gap → unknown', ttcRisk({ ttc: 5, gap: NaN, closing: 1 }).level, 'unknown');
}
{
  /* 旧 num() 路径全诚实：speed/cruise/command/lane bool/空白/数组 */
  const st = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: true } },
    behavior: { state: 'CRUISE', target_speed: '  ', committed_lane: [1], lane_count: 4 },
    control_debug: { mode: 'TRACK', speed: [5], target_speed: {} },
  });
  ok('speed bool/array → null', st.speed === null);
  ok('cruise blank → null', st.cruiseSpeed === null);
  ok('command object → null', st.commandSpeed === null);
  ok('lane index array → null lane', st.lane === null);
  const st2 = computeDrivingStatus({
    behavior: { committed_lane: 1.5, lane_count: 4 } });
  ok('lane index non-integer → null', st2.lane === null);
  const st3 = computeDrivingStatus({
    behavior: { committed_lane: 0, lane_count: 2.5 } });
  ok('lane count non-integer → null', st3.lane === null);
  const st4 = computeDrivingStatus({
    behavior: { target_speed: -1 }, planning_debug: { command_speed: -1 } });
  ok('cruise sentinel -1 → null', st4.cruiseSpeed === null);
}
{
  /* 原型链键不渲染函数文本/假 ok */
  const o = oddInfo({ weather: 'constructor', lighting: 'toString', visibility_m: 1000 });
  ok('weather constructor not ok item', !o.items.some((it) => it.tone === 'ok'));
  ok('weather constructor no function text',
    !JSON.stringify(o).includes('function'));
  const o2 = oddInfo(null, { in_odd: false, violations: ['constructor', '__proto__'] });
  ok('violation constructor → generic label',
    o2.items.every((it) => it.label === 'ODD 违规'));
  eq('behavior constructor → 行为未知', behaviorInfo('constructor').label, '行为未知');
}
{
  /* 纯函数不抛错：畸形 l3_events / parking_slots / 子对象 */
  let threw = false; let st;
  try {
    st = computeDrivingStatus({
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 1 },
        parking_slots: [null, undefined, 42, 'x'] },
      l3_events: [{ type: 42 }, { event: null }, null, 'x', { type: 'l3_tor', state: 7 }],
      odd: 'nope', tor: [1], behavior: 'x', control_debug: 42,
    });
  } catch (_) { threw = true; }
  ok('malformed metrics no throw', !threw);
  ok('l3 non-string type → 未知关键事件', st.l3Events[0].label === '未知关键事件');
  eq('l3_tor mapped Chinese', st.l3Events[st.l3Events.length - 1].label, '接管请求');
  ok('l3 labels no raw enum', st.l3Events.every((e) => !e.label.includes('l3_')));
  eq('l3EventsInfo string garbage → 未知关键事件不静默清零',
    l3EventsInfo('x')[0].label, '未知关键事件');
  const p2p = deriveP2PStatus({ scene: { parking_slots: [null] } });
  ok('parking_slots [null] no throw', !!p2p);
}
{
  /* 残留假默认 */
  eq('unknown control mode → 未知 idle', controlModeInfo('FOO').label, '控制模式未知');
  eq('unknown control mode tone idle', controlModeInfo('FOO').tone, 'idle');
  eq('TRACK known → 轨迹跟随 ok', controlModeInfo('TRACK').label, '轨迹跟随');
  eq('ACCEL real mode → 加速', controlModeInfo('ACCEL').label, '加速');
  const tl = trafficLightInfo({ ego: { x: 0, y: 0, heading: 0 },
    traffic_lights: [{ x: 30, y: 0, approach_heading: 0 }] });
  eq('tl state missing → 信号未知', tl.label, '信号未知');
  eq('tl state missing tone idle', tl.tone, 'idle');
  const tl2 = trafficLightInfo({ ego: { x: 0, y: 0, heading: 0 },
    traffic_lights: [{ x: 30, y: 0, approach_heading: 0, state: 'red', remain_s: null }] });
  eq('tl remain null no fake 0s', tl2.label, '信号 红');
  const tl3 = trafficLightInfo({ ego: { x: 0, y: 0, heading: 0 },
    traffic_lights: [{ x: 30, y: 0, approach_heading: 0, state: 'red', remain_s: 0 }] });
  eq('tl remain true 0 → 0s', tl3.label, '信号 红 0s');
  const inferred = oddInfo({ weather: 'clear', visibility_m: 1000 });
  ok('inferred odd marked + downgraded',
    inferred.inferred === true && inferred.tone === 'idle'
    && inferred.items.every((it) => it.tone !== 'ok'));
  const auth = oddInfo(null, { in_odd: true, violations: [], visibility_m: 1000 });
  ok('authoritative odd ok green', auth.tone === 'ok' && auth.inferred === false);
}
{
  /* TTC 呈现单处格式化 + 风险条 */
  eq('formatTtc Infinity → 不接近', formatTtc(Infinity), '不接近');
  eq('formatTtc >30 capped', formatTtc(105.3), '>30 s');
  eq('formatTtc 30 exact', formatTtc(30), '30.0 s');
  eq('formatTtc NaN → --', formatTtc(NaN), '--');
  eq('formatTtc null → --', formatTtc(null), '--');
  ok('risk frac danger > caution > safe',
    ttcRiskFrac({ ttc: 1 }) > ttcRiskFrac({ ttc: 2.5 })
    && ttcRiskFrac({ ttc: 2.5 }) > ttcRiskFrac({ ttc: 20 }));
  eq('risk frac no lead 0', ttcRiskFrac(null), 0);
  ok('risk frac not-approaching small', ttcRiskFrac({ ttc: Infinity }) <= 0.1);
}
{
  /* 根节点新鲜度契约（渲染级断言在 hud_hmi_layout 门禁） */
  const hmiCss = read('tools/flowboard/css/hmi.css');
  ok('HUD/HMI color not body-driven',
    !/body\[data-freshness[^\n]*(\.dh-|\.hmi-|#drive-hud|#hmi-)/.test(css)
    && !/body\[data-freshness/.test(hmiCss));
  ok('root fresh classes in CSS',
    css.includes('#drive-hud.fresh-stale') && css.includes('#hmi-body.fresh-stale'));
  ok('info chips desaturate non-live',
    css.includes('.dh-chip.tone-info') && css.includes('fresh-stale .dh-chip.tone-info'));
  ok('no aria-live on HUD (no screen-reader spam)', !html.includes('id="drive-hud" class="tone-idle fresh-unknown" data-freshness="unknown" aria-live'));
  ok('chip groups present', html.includes('dh-group-label'));
  ok('app syncs freshness roots', app.includes('_syncFreshnessRoots')
    && app.includes('applyFreshnessRoot(hud'));
  ok('app no-data resets dh-drv', app.includes("_dhChip('dh-drv', '—', 'idle')"));
  ok('app HUD update guarded', app.includes('_updateDriveHudInner')
    && app.includes("reportDiag('hud', e)"));
  ok('app crit not re-derived', !app.includes('dataAgeSec > 30'));
  ok('layout gate wired', JSON.parse(read('package.json'))
    .scripts['hmi:check'].includes('hud_hmi_layout'));
}


console.log('\n=== driving HUD: R3 H1/H2/H3/M4 negatives ===\n');
{
  /* H1 ODD 畸形 violations → ODD 未知不报域内绿 */
  for (const v of [[123], 'visibility', 42, {}, [null], ['']]) {
    const o = oddInfo(null, { in_odd: true, violations: v, visibility_m: 1200 });
    eq('H1 malformed violations ' + JSON.stringify(v) + ' → ODD 未知', o.label, 'ODD 未知');
    ok('H1 malformed tone not ok', o.tone !== 'ok' && o.malformed === true);
    ok('H1 malformed items no ok green', !o.items.some((it) => it.tone === 'ok'));
  }
  const mixed = oddInfo(null, { in_odd: true, violations: ['visibility', 42] });
  eq('H1 valid violation + malformed entry → 超出', mixed.label, '超出 ODD');
  ok('H1 mixed malformed flagged', mixed.malformed === true);
  eq('H1 malformed + in_odd false still 超出 (no alert downgrade)',
    oddInfo(null, { in_odd: false, violations: [123] }).label, '超出 ODD');
  eq('H1 clean violations [] + in_odd true → 域内',
    oddInfo(null, { in_odd: true, violations: [] }).label, 'ODD 域内');
  eq('H1 violations absent + in_odd true → 域内',
    oddInfo(null, { in_odd: true }).label, 'ODD 域内');
}
{
  /* H2 空实体面口径统一 */
  const ego = { x: 0, y: 0, heading: 0, speed: 5 };
  const percEmpty = computeDrivingStatus({ scene: { ego, perception_entities: [] } });
  eq('H2 perception empty authoritative source labelled', percEmpty.perceptionSource, '感知·空');
  eq('H2 perception empty → 前方畅通', percEmpty.risk.label, '前方畅通');
  ok('H2 perception empty leadComputable', percEmpty.leadComputable === true);
  const truthEmpty = computeDrivingStatus({ scene: { ego, entities: [] } });
  eq('H2 truth empty non-authoritative source unknown', truthEmpty.perceptionSource, '未知');
  eq('H2 truth empty → 前车未知 not 畅通', truthEmpty.risk.label, '前车未知');
  ok('H2 truth empty not computable', truthEmpty.leadComputable === false);
  const onlyEgo = computeDrivingStatus({ scene: { ego, entities: [{ type: 'ego', x: 0, y: 0 }] } });
  eq('H2 truth only-ego source labelled', onlyEgo.perceptionSource, '真值·空');
  eq('H2 truth only-ego → 前方畅通', onlyEgo.risk.label, '前方畅通');
  const malformed = computeDrivingStatus({ scene: { ego, perception_entities: [{ type: 'car' }, null] } });
  eq('H2 all-malformed surface → 前车未知', malformed.risk.label, '前车未知');
  const bothEmpty = computeDrivingStatus({ scene: { ego, perception_entities: [], entities: [] } });
  eq('H2 both empty → 感知·空畅通', bothEmpty.perceptionSource + '/' + bothEmpty.risk.label, '感知·空/前方畅通');
}
{
  /* H3 合理域封顶：1e9/哨兵不裸报 */
  const st = computeDrivingStatus({
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 1e9, pitch: 1e9, roll: -999, throttle: 1e9, brake: -1e9, steer: 1e9 } },
    control_debug: { mode: 'TRACK', speed: 9999, throttle: 1e9, brake: 1e9, steer: -999 },
  });
  eq('H3 speed 1e9 → null', st.speed, null);
  eq('H3 speedKmh null (no layout blowup)', st.speedKmh, null);
  eq('H3 steer 1e9 → null', st.steerDeg, null);
  eq('H3 throttle sentinel → null', st.throttle, null);
  eq('H3 brake sentinel → null', st.brake, null);
  eq('H3 attitude sentinel → --', st.attitudeText, 'P -- · R --');
  const st2 = computeDrivingStatus({ scene: { ego: { x: 0, y: 0, heading: 1e9, speed: 5 }, entities: [{ type: 'ego', x: 0, y: 0 }] } });
  eq('H3 heading 1e9 → 前车未知', st2.risk.label, '前车未知');
  const st3 = computeDrivingStatus({ scene: { ego: { x: 0, y: 0, heading: 0, speed: -999 } } });
  eq('H3 reverse sentinel -999 → null', st3.speed, null);
  const lead = findLeadVehicle({ x: 0, y: 0, heading: 0, speed: 10, vx: 1e9, vy: 0 },
    [{ type: 'car', x: 30, y: 0, vx: 1e9, vy: 0, length: 4.6 }], {});
  ok('H3 lead speed sentinel → closing/ttc null not fake', !!lead && lead.closing === null && lead.ttc === null);
  eq('H3 tor countdown 1e9 → null', torInfo({ state: 'TOR_REQUESTED', countdown_s: 1e9 }).countdown_s, null);
  ok('H3 tor countdown label no huge number',
    !torInfo({ state: 'TOR_REQUESTED', countdown_s: 1e9 }).label.includes('1000000000'));
  const okSt = computeDrivingStatus({ scene: { ego: { x: 0, y: 0, heading: 0, speed: 33, pitch: 0.1, roll: -0.05, steer: 0.5 } } });
  ok('H3 in-domain values pass', okSt.speed === 33 && Math.abs(okSt.steerDeg - 28.65) < 0.1);
}
{
  /* M4 字符串 l3 事件计未知关键事件 */
  eq('M4 string event known type mapped', l3EventsInfo('l3_tor')[0].label, '接管请求');
  eq('M4 string event unknown counted', l3EventsInfo('weird_thing')[0].label, '未知关键事件');
  eq('M4 string event tone warn', l3EventsInfo('weird_thing')[0].tone, 'warn');
  eq('M4 array string entries counted', l3EventsInfo(['l3_mrm', 'zzz']).length, 2);
  eq('M4 array null entry counted unknown', l3EventsInfo([null])[0].label, '未知关键事件');
  eq('M4 empty string → []', l3EventsInfo('').length, 0);
  const st = computeDrivingStatus({ l3_events: 'something_happened' });
  ok('M4 string l3 hasData + known + counted',
    st.hasData && st.l3EventsKnown && st.l3Events.length === 1);
}


{
  /* R4-1 混合畸形实体面：任一非 ego 坐标无效 → 非权威前车未知 */
  const ego = { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0 };
  const mixed = [
    [{ type: 'car', x: 100, y: 10, vx: 0, vy: 0 }, { type: 'car', x: null, y: 0 }],
    [{ type: 'car', x: 30, y: 0, vx: 0, vy: 0 }, { type: 'ped', x: 'bad', y: 0 }],
    [{ type: 'car', x: 1e9, y: 0 }],
    [null, { type: 'car', x: 100, y: 10 }],
    [{ type: 'car', x: true, y: 0 }],
    [{ type: 'car', x: 30, y: undefined }],
  ];
  mixed.forEach((ents, i) => {
    const st = computeDrivingStatus({ scene: { ego, perception_entities: ents } });
    ok(`R4-1 mixed malformed surface #${i} → 前车未知 not 畅通`,
      st.risk.label === '前车未知' && st.risk.tone === 'idle'
      && st.lead === null && st.leadComputable === false
      && st.entityAuthoritative === false);
  });
  const truthMixed = computeDrivingStatus({ scene: { ego,
    entities: [{ type: 'ego', x: 0, y: 0 }, { type: 'car', x: NaN, y: 0 }] } });
  ok('R4-1 truth mixed malformed → 前车未知', truthMixed.risk.label === '前车未知');
  const allValid = computeDrivingStatus({ scene: { ego,
    perception_entities: [{ type: 'car', x: 100, y: 10, vx: 0, vy: 0 }] } });
  ok('R4-1 all-valid surface still authoritative 畅通',
    allValid.risk.label === '前方畅通' && allValid.entityAuthoritative === true);

  /* R4-2 ODD 明细 bad + 标题矛盾降 warn，不绿压红 */
  const contra = oddInfo(null, { in_odd: true, violations: [], visibility_m: 80, weather: 'clear' });
  ok('R4-2 in_odd true + vis bad → 矛盾 warn not 域内 ok',
    contra.tone === 'warn' && contra.label.includes('矛盾') && contra.contradiction === true);
  ok('R4-2 contradiction detail ok items downgraded',
    contra.items.every((it) => it.tone !== 'ok'));
  const contra2 = oddInfo(null, { violations: [], weather: 'fog' });
  ok('R4-2 in_odd missing + fog bad → 矛盾 warn',
    contra2.tone === 'warn' && contra2.label.includes('矛盾'));
  const contra3 = oddInfo(null, { in_odd: true, violations: [123], visibility_m: 50 });
  ok('R4-2 malformed + bad detail → 矛盾·数据畸形 warn',
    contra3.tone === 'warn' && contra3.label.includes('矛盾'));
  const stillOut = oddInfo(null, { in_odd: false, violations: [], visibility_m: 80 });
  ok('R4-2 in_odd false still 超出 bad', stillOut.tone === 'bad' && stillOut.label === '超出 ODD');
  const fine = oddInfo(null, { in_odd: true, violations: [], visibility_m: 1200, weather: 'clear' });
  ok('R4-2 consistent in-odd still ok', fine.tone === 'ok' && fine.label === 'ODD 域内');

  /* R4-4 信号灯 tone 取最差相位 */
  const tlOf = (state, left) => trafficLightInfo({ ego: { x: 0, y: 0, heading: 0 },
    traffic_lights: [{ x: 30, y: 0, approach_heading: 0, state,
      has_left_arrow: true, left_state: left }] });
  eq('R4-4 straight red + left green → bad', tlOf('red', 'green').tone, 'bad');
  eq('R4-4 straight green + left red → bad', tlOf('green', 'red').tone, 'bad');
  eq('R4-4 straight green + left yellow → warn', tlOf('green', 'yellow').tone, 'warn');
  eq('R4-4 both green → ok', tlOf('green', 'green').tone, 'ok');
  eq('R4-4 straight green + left unknown → idle not green', tlOf('green', undefined).tone, 'idle');
  eq('R4-4 straight unknown + left green → idle', tlOf(undefined, 'green').tone, 'idle');
  eq('R4-4 straight unknown + left red → bad', tlOf(undefined, 'red').tone, 'bad');
}


{
  /* R5-1 ODD 明细 present-but-malformed → 畸形/未知降色 */
  const cases = [
    ['visibility bad string', { weather: 'clear', lighting: 'day' },
      { in_odd: true, violations: [], visibility_m: 'bad' }, '能见度'],
    ['visibility negative', { weather: 'clear', lighting: 'day' },
      { in_odd: true, violations: [], visibility_m: -5 }, '能见度'],
    ['weather hail', { lighting: 'day', visibility_m: 2000 },
      { in_odd: true, violations: [], weather: 'hail' }, '天气'],
    ['lighting unknown enum', { weather: 'clear', lighting: 'twilightish', visibility_m: 2000 },
      { in_odd: true, violations: [] }, '光照'],
    ['odd.weather malformed presses scene fog', { weather: 'fog', lighting: 'day', visibility_m: 2000 },
      { in_odd: true, violations: [], weather: 123 }, '天气'],
    ['scene visibility negative inferred', { weather: 'clear', visibility_m: -1 }, null, '能见度'],
    ['scene weather hail inferred', { weather: 'hail', visibility_m: 2000 }, null, '天气'],
  ];
  for (const [name, scene, odd, field] of cases) {
    const o = oddInfo(scene, odd || undefined);
    /* R6 双源取更严后：另一源 bad 明细（scene fog）与畸形并存
     * 时标题为 ODD 矛盾·数据畸形（比未知更严），其余仍未知。 */
    ok(`R5-1 ${name} → ODD未知/矛盾+畸形指名${field}+无ok明细`,
      (o.label === 'ODD 未知' || o.label === 'ODD 矛盾·数据畸形')
      && o.malformed === true
      && (o.malformedFields || []).includes(field)
      && o.tone !== 'ok' && o.items.every((it) => it.tone !== 'ok'));
  }
  const stillOut = oddInfo({ lighting: 'day' },
    { in_odd: false, violations: [], weather: 'hail' });
  ok('R5-1 malformed + in_odd false still 超出 (no alert downgrade)',
    stillOut.label === '超出 ODD' && stillOut.malformed === true);
  const good = oddInfo({ weather: 'clear', lighting: 'day', visibility_m: 2000 },
    { in_odd: true, violations: [], visibility_m: 2000, weather: 'clear' });
  ok('R5-1 well-formed details still 域内 ok', good.label === 'ODD 域内' && !good.malformed);

  /* R5-3 信号灯任一条目坐标畸形 → 信号未知不借远灯绿 */
  const tlScene = (lights) => ({ ego: { x: 0, y: 0, heading: 0 }, traffic_lights: lights });
  const farGreen = { x: 60, y: 0, state: 'green', remain_s: 9 };
  for (const [name, bad] of [
    ['coord missing', { state: 'red' }],
    ['coord bool', { x: true, y: 0, state: 'red' }],
    ['coord NaN', { x: NaN, y: 0, state: 'red' }],
    ['entry null', null],
    ['approach malformed', { x: 20, y: 0, state: 'red', approach_heading: 'x' }],
  ]) {
    const tl = trafficLightInfo(tlScene([bad, farGreen]));
    ok(`R5-3 tl ${name} → 信号未知 idle not far green`,
      tl && tl.visible && tl.label === '信号未知' && tl.tone === 'idle');
  }
  const tlGood = trafficLightInfo(tlScene([farGreen]));
  ok('R5-3 single valid green still green', tlGood.tone === 'ok');

  /* R5-4 异位/重复 ego → 整面非权威前车未知 */
  const egoBase = { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0 };
  const surf = (entities) => computeDrivingStatus({ scene: {
    ego: egoBase, perception_entities: entities } });
  const leadCar = { type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 4.6 };
  ok('R5-4 single consistent ego filtered, lead computable',
    surf([{ type: 'ego', x: 0, y: 0, heading: 0 }, leadCar]).risk.label === '安全跟随');
  for (const [name, entities] of [
    ['displaced ego ahead', [{ type: 'ego', x: 25, y: 0, heading: 0 }, leadCar]],
    ['duplicate ego', [{ type: 'ego', x: 0, y: 0, heading: 0 },
      { type: 'ego', x: 0, y: 0, heading: 0 }, leadCar]],
    ['ego heading flipped', [{ type: 'ego', x: 0, y: 0, heading: Math.PI }, leadCar]],
    ['ego coord malformed', [{ type: 'ego', x: null, y: 0 }, leadCar]],
  ]) {
    const st = surf(entities);
    ok(`R5-4 ${name} → 前车未知 non-authoritative`,
      st.risk.label === '前车未知' && st.lead === null
      && st.entityAuthoritative === false);
  }

  /* R5-5 hazard 非 boolean → 告警畸形 */
  for (const hz of ['true', 1, {}, []]) {
    const st = computeDrivingStatus({
      scene: { ego: egoBase, perception_entities: [] },
      control_debug: { mode: 'TRACK', hazard: hz } });
    ok(`R5-5 hazard ${JSON.stringify(hz)} → 告警数据畸形 warn`,
      st.hazardMalformed === true && st.control.label === '告警数据畸形'
      && st.control.tone === 'warn');
  }
  ok('R5-5 hazard false normal', computeDrivingStatus({
    control_debug: { mode: 'TRACK', hazard: false } }).control.tone === 'ok');

  /* R5 受阻与安全跟随收敛 + unknown 无最后已知 */
  const blocked = computeDrivingStatus({
    scene: { ego: egoBase, perception_entities: [leadCar] },
    behavior: { state: 'FOLLOW', blocked: true } });
  eq('R5 blocked risk converges 前方受阻 warn', blocked.risk.label, '前方受阻');
  eq('R5 blocked risk tone warn', blocked.risk.tone, 'warn');
  const unk = freshnessPresentation('unknown');
  ok('R5 unknown label 数据校验中 no 最后已知',
    unk.label === '数据校验中' && unk.shortLabel === '数据校验中'
    && !unk.label.includes('最后已知') && unk.lastKnown === false);
  const staleNoData = freshnessPresentation({ state: 'stale', dataAgeSec: 42 }, false);
  ok('R5 stale no-data no 最后已知', !staleNoData.label.includes('最后已知')
    && staleNoData.lastKnown === false);
  const staleData = freshnessPresentation({ state: 'stale', dataAgeSec: 42 }, true);
  ok('R5 stale with data keeps 最后已知', staleData.label.includes('最后已知'));
}


/* ── R6 两席必须改 ── */
{
  const ego = { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 };
  const lead = { type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 4.6 };
  /* 1 ODD 双源取更严 */
  const oddGood = { in_odd: true, violations: [], visibility_m: 1200,
    weather: 'clear', lighting: 'day' };
  let o = oddInfo({ visibility_m: 80, weather: 'clear', lighting: 'day' }, oddGood);
  ok('R6-1 scene bad visibility not pressed by odd good',
    o.tone === 'warn' && o.contradiction === true
    && o.items.some((it) => it.label.includes('80m') && it.tone === 'bad'));
  o = oddInfo({ visibility_m: 1200, weather: 'fog', lighting: 'day' }, oddGood);
  ok('R6-1 scene fog not pressed by odd clear',
    o.tone === 'warn' && o.items.some((it) => it.label === '雾'));
  o = oddInfo({ visibility_m: 1200, weather: 'clear', lighting: 'day' },
    { ...oddGood, lighting: 'hail' });
  ok('R6-1 odd.lighting malformed checked',
    o.malformed === true && o.malformedFields.includes('光照')
    && o.tone !== 'ok');
  o = oddInfo({ visibility_m: 'bad', weather: 'clear', lighting: 'day' }, oddGood);
  ok('R6-1 scene malformed visibility not pressed',
    o.malformed === true && o.tone !== 'ok');
  o = oddInfo({ visibility_m: 1200, weather: 'clear', lighting: 'night' }, oddGood);
  ok('R6-1 worse lighting wins (night warn item)',
    o.items.some((it) => it.label === '夜间' && it.tone === 'warn'));
  /* loc 矛盾降 HUD 主 chip */
  o = oddInfo({ visibility_m: 1200, weather: 'clear', lighting: 'day' },
    { ...oddGood, loc_diverged: true });
  ok('R6-6 in_odd+loc_diverged contradiction not green',
    o.tone === 'warn' && o.label.includes('矛盾')
    && o.items.some((it) => it.label === '定位发散'));
  const locSt = computeDrivingStatus({
    scene: { ego, perception_entities: [] },
    fusion_localization: { loc_mode: 'GNSS_FUSION' },
    odd: { ...oddGood, loc_diverged: true } });
  ok('R6-6 loc chip downgraded on loc_diverged',
    locSt.p2p.locLabel === '定位发散' && locSt.p2p.locTone === 'warn'
    && locSt.odd.tone !== 'ok');

  /* 2 语义空感知面走真值兜底 + ego heading 畸形非权威 */
  let st = computeDrivingStatus({ scene: { ego,
    perception_entities: [{ type: 'ego', x: 0, y: 0, heading: 0 }],
    entities: [{ type: 'ego', x: 0, y: 0, heading: 0 }, lead] },
    behavior: { state: 'FOLLOW' } });
  ok('R6-2 perc [ego-only] falls back to truth lead',
    st.perceptionSource === '真值' && !!st.lead
    && st.risk.label !== '前方畅通');
  st = computeDrivingStatus({ scene: { ego,
    perception_entities: [{ type: 'ego', x: 0, y: 0, heading: 0 }] },
    behavior: { state: 'CRUISE' } });
  ok('R6-2 perc [ego-only] no truth = 感知·空 authoritative',
    st.perceptionSource === '感知·空' && st.entityAuthoritative === true
    && st.risk.label === '前方畅通');
  st = computeDrivingStatus({ scene: { ego,
    perception_entities: [{ type: 'ego', x: 0, y: 0, heading: 'bad' }, lead] },
    behavior: { state: 'FOLLOW' } });
  ok('R6-2 ego entry heading malformed non-authoritative',
    st.entityAuthoritative === false && st.risk.label === '前车未知'
    && st.lead === null);
  st = computeDrivingStatus({ scene: {
    ego: { x: 0, y: 0, heading: 'bad', speed: 5 },
    perception_entities: [{ type: 'ego', x: 0, y: 0, heading: 0 }, lead] },
    behavior: { state: 'FOLLOW' } });
  ok('R6-2 scene ego heading malformed non-authoritative',
    st.entityAuthoritative === false && st.risk.label === '前车未知');

  /* 3 信号灯双源合并取最差/畸形不借绿 */
  const tlScene = (extra) => ({ ego, ...extra });
  const green = { x: 40, y: 0, state: 'green', remain_s: 10 };
  const red = { x: 60, y: 0, state: 'red', remain_s: 5 };
  let tl = trafficLightInfo(tlScene({
    traffic_lights: [green],
    entities: [{ type: 'tl', ...red }] }));
  ok('R6-3 dual-source worst red wins over green',
    tl.tone === 'bad' && tl.label.includes('红'));
  tl = trafficLightInfo(tlScene({
    traffic_lights: [red],
    entities: [{ type: 'traffic_light', ...green }] }));
  ok('R6-3 dual-source worst either order', tl.tone === 'bad');
  tl = trafficLightInfo(tlScene({
    traffic_lights: [{ ...green, stop_x: 'bad' }] }));
  ok('R6-3 stop_x malformed not borrow green via x',
    tl.label === '信号未知' && tl.tone === 'idle' && tl.malformed === true);
  tl = trafficLightInfo(tlScene({
    traffic_lights: [{ ...green, has_left_arrow: 'true', left_state: 'green' }] }));
  ok('R6-3 has_left_arrow malformed not green',
    tl.label === '信号未知' && tl.tone !== 'ok');
  tl = trafficLightInfo(tlScene({
    traffic_lights: [{ ...green, has_left_arrow: 1 }] }));
  ok('R6-3 has_left_arrow=1 malformed', tl.tone !== 'ok');
  tl = trafficLightInfo(tlScene({
    traffic_lights: [green, { x: 50, y: 0, state: 'purple' }] }));
  ok('R6-3 malformed phase candidate not borrow green',
    tl.label === '信号未知' && tl.tone === 'idle');
  tl = trafficLightInfo(tlScene({
    traffic_lights: [{ ...green, remain_s: 'bad' }] }));
  ok('R6-3 remain malformed not green', tl.tone !== 'ok');
  tl = trafficLightInfo(tlScene({ traffic_lights: [green] }));
  ok('R6-3 single green still green', tl.tone === 'ok');

  /* 6 blocked 畸形降 HUD 风险主 chip */
  st = computeDrivingStatus({ scene: { ego, perception_entities: [lead] },
    behavior: { state: 'FOLLOW', blocked: 'true' } });
  ok('R6-6 blocked malformed risk downgraded not safe',
    st.blockedMalformed === true && st.risk.label === '受阻未知'
    && st.risk.tone === 'warn');
  st = computeDrivingStatus({ scene: { ego, perception_entities: [] },
    behavior: { state: 'CRUISE', trav_blocked: 1 } });
  ok('R6-6 trav_blocked malformed not 前方畅通',
    st.risk.label === '受阻未知' && st.risk.tone === 'warn');
  /* planning EMERGENCY 导出 */
  st = computeDrivingStatus({ scene: { ego, perception_entities: [] },
    behavior: { state: 'CRUISE' },
    planning_debug: { active_scenario: 'EMERGENCY' } });
  ok('R6-5 planning EMERGENCY exported', st.planningEmergency === true);
}


/* ── R7 工程必须改负例 ── */
{
  const ego = { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0, length: 4.6, mu_scale: 1 };
  const car = { type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 4.6 };
  const stOf = (scene, extra = {}) => computeDrivingStatus({
    scene: { ego, ...scene }, behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: 10 }, ...extra });

  /* 3 entity type 大小写归一：Ego 语义空走真值兜底 */
  let st = stOf({ perception_entities: [{ type: 'Ego', x: 0, y: 0, heading: 0 }],
    entities: [{ type: 'EGO', x: 0, y: 0, heading: 0 }, car] });
  ok('R7-3 Ego semantic-empty falls back to truth lead',
    !!st.lead && st.perceptionSource === '真值' && st.risk.level !== 'none');
  st = stOf({ perception_entities: [{ type: ' ego ', x: 0, y: 0, heading: 0 }] });
  ok('R7-3 EGO-only perception authoritative empty',
    st.entityAuthoritative === true && st.perceptionSource === '感知·空'
    && st.risk.label === '前方畅通');
  st = stOf({ entities: [{ type: 'Ego', x: 0, y: 0, heading: 0 }] });
  ok('R7-3 truth Ego-only empty not lead',
    st.lead === null && st.perceptionSource === '真值·空');
  ok('R7-3 findLead skips Ego variant',
    findLeadVehicle(ego, [{ type: 'Ego', x: 10, y: 0 }], {}) === null);

  /* 3 TL 类型变体双源合并 + traffic_lights 非数组畸形源 */
  const tlRed = { type: 'Traffic_Light', x: 40, y: 0, state: 'red', remain_s: 5 };
  const tlGreen = { x: 40, y: 0, state: 'green', remain_s: 5 };
  let tl = trafficLightInfo({ ego, traffic_lights: [tlGreen], entities: [tlRed] });
  ok('R7-3 TL variant dual-source worst red', tl && tl.tone === 'bad');
  tl = trafficLightInfo({ ego, entities: [{ type: 'TL', x: 40, y: 0, state: 'yellow' }] });
  ok('R7-3 TL uppercase variant merged', tl && tl.tone === 'warn');
  tl = trafficLightInfo({ ego, entities: [{ type: 'traffic-light', x: 40, y: 0, state: 'green' }] });
  ok('R7-3 traffic-light hyphen variant', tl && tl.tone === 'ok');
  tl = trafficLightInfo({ ego, traffic_lights: { state: 'red' },
    entities: [{ type: 'tl', x: 40, y: 0, state: 'green' }] });
  ok('R7-3 traffic_lights non-array malformed not borrow green',
    tl && tl.label === '信号未知' && tl.malformed === true);
  tl = trafficLightInfo({ ego, traffic_lights: 'red', entities: [] });
  ok('R7-3 traffic_lights string malformed unknown',
    tl && tl.label === '信号未知');
  tl = trafficLightInfo({ ego, traffic_lights: [tlGreen], entities: 'bad' });
  ok('R7-3 entities non-array malformed source unknown',
    tl && tl.label === '信号未知');

  /* 4 length/width present-malformed */
  st = stOf({ perception_entities: [{ ...car, length: 'x' }] });
  ok('R7-4 lead length malformed gap/ttc null risk unknown',
    !!st.lead && st.lead.gap === null && st.lead.ttc === null
    && st.risk.label === '前车未知' && st.leadLengthMalformed === true);
  st = stOf({ perception_entities: [{ ...car, length: 100 }] });
  ok('R7-4 lead length over-domain unknown', st.risk.label === '前车未知');
  st = stOf({ perception_entities: [{ ...car, length: -3 }] });
  ok('R7-4 lead length negative unknown', st.risk.label === '前车未知');
  const noLen = { ...car }; delete noLen.length;
  st = stOf({ perception_entities: [noLen] });
  ok('R7-4 lead length missing still default computable',
    !!st.lead && st.lead.gap !== null);
  st = computeDrivingStatus({ scene: { ego: { ...ego, length: 'bad' },
      perception_entities: [car] },
    behavior: { state: 'FOLLOW' }, control_debug: { mode: 'TRACK', speed: 10 } });
  ok('R7-4 ego length malformed whole surface non-authoritative',
    st.entityAuthoritative === false && st.lead === null
    && st.risk.label === '前车未知' && st.egoLengthMalformed === true);
  st = stOf({ lane: { width: 'wide', count: 4 }, perception_entities: [car] });
  ok('R7-4 lane.width malformed whole surface non-authoritative',
    st.entityAuthoritative === false && st.risk.label === '前车未知'
    && st.laneWidthMalformed === true);
  st = stOf({ perception_entities: [car] },
    { behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1, lane_width: 99 } });
  ok('R7-4 beh lane_width malformed non-authoritative',
    st.entityAuthoritative === false && st.risk.label === '前车未知');

  /* 可选 μ 双源取严 */
  st = stOf({ mu_scale: 0.5, perception_entities: [] });
  ok('R7 mu dual-source stricter slippery',
    st.muScale === 0.5 && st.isSlippery === true);
  st = stOf({ mu_scale: 'bad', perception_entities: [] });
  ok('R7 mu one source malformed unknown', st.muScale === null);
}


/* ── R8 工程必须改负例 ── */
{
  const ego = { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
    length: 4.6, width: 1.9, mu_scale: 1 };
  const car = { type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 4.6, width: 1.9 };
  const stOf = (scene, egoOverride) => computeDrivingStatus({
    scene: { ego: egoOverride || ego, ...scene },
    behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: 10 } });

  /* 1 entity width present-malformed 同 length 口径 */
  for (const w of ['x', 100, -3, true, 0]) {
    const st = stOf({ perception_entities: [{ ...car, width: w }] });
    ok('R8-1 lead width malformed ' + JSON.stringify(w) + ' unknown',
      !!st.lead && st.lead.gap === null && st.lead.ttc === null
      && st.risk.label === '前车未知' && st.leadWidthMalformed === true);
  }
  let st = stOf({ perception_entities: [{ ...car, width: 1.9 }] });
  ok('R8-1 lead width valid computable', !!st.lead && st.lead.gap !== null);
  const noWidth = { ...car }; delete noWidth.width;
  st = stOf({ perception_entities: [noWidth] });
  ok('R8-1 lead width missing default computable (not malformed)',
    !!st.lead && st.lead.gap !== null && st.leadWidthMalformed === false);
  /* ego width malformed 整面非权威 */
  for (const w of ['wide', 100, -1]) {
    st = stOf({ perception_entities: [car] }, { ...ego, width: w });
    ok('R8-1 ego width malformed ' + JSON.stringify(w) + ' non-authoritative',
      st.entityAuthoritative === false && st.lead === null
      && st.risk.label === '前车未知' && st.egoWidthMalformed === true);
  }
  st = stOf({ perception_entities: [car] },
    { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0, length: 4.6, mu_scale: 1 });
  ok('R8-1 ego width missing default authoritative',
    st.entityAuthoritative === true && !!st.lead && st.lead.gap !== null);
  ok('R8-1 findLead ego width malformed gap null',
    (() => { const l = findLeadVehicle({ ...ego, width: 'x' }, [car], {});
      return !!l && l.gap === null && l.widthMalformed === true; })());

  /* 1 横向区间重叠取严：宽车侵入不畅通、邻道窄车不误报 */
  st = stOf({ perception_entities: [{ ...car, y: 2.0, width: 3.0 }] });
  ok('R8-1 wide vehicle intruding (lat2.0 w3.0) is lead not clear',
    !!st.lead && st.risk.level !== 'none' && st.lead.gap !== null);
  st = stOf({ perception_entities: [{ ...car, y: 2.6, width: 3.0 }] });
  ok('R8-1 wide vehicle no overlap (lat2.6 w3.0) not lead',
    st.lead === null && st.risk.label === '前方畅通');
  st = stOf({ perception_entities: [{ ...car, y: 3.5, width: 0.8 }] });
  ok('R8-1 adjacent-lane narrow (lat3.5 w0.8) not false lead',
    st.lead === null && st.risk.label === '前方畅通');
  st = stOf({ perception_entities: [{ ...car, y: 2.2, width: 0.8 }] });
  ok('R8-1 narrow outside lane no overlap (lat2.2 w0.8) not lead',
    st.lead === null && st.risk.label === '前方畅通');
  st = stOf({ perception_entities: [{ ...car, y: 1.6, width: 0.6 }] });
  ok('R8-1 narrow center in ego lane (lat1.6) lead by half-lane',
    !!st.lead && st.risk.level !== 'none');
  /* 缺失 width 默认 1.9 口径明示：lat1.8 重叠算前车、lat2.0 不算 */
  st = stOf({ perception_entities: [{ ...noWidth, y: 1.8 }] },
    { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0, length: 4.6, mu_scale: 1 });
  ok('R8-1 missing widths default 1.9 overlap lat1.8 lead', !!st.lead);
  st = stOf({ perception_entities: [{ ...noWidth, y: 2.0 }] },
    { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0, length: 4.6, mu_scale: 1 });
  ok('R8-1 missing widths default 1.9 no overlap lat2.0 clear',
    st.lead === null && st.risk.label === '前方畅通');
  /* width 畸形潜在候选：lat2.5 可能宽车侵入→未知；lat6 最大宽也不重叠→不误报 */
  st = stOf({ perception_entities: [{ ...car, y: 2.5, width: 'x' }] });
  ok('R8-1 width malformed potential intrusion lat2.5 unknown',
    !!st.lead && st.risk.label === '前车未知');
  st = stOf({ perception_entities: [{ ...car, y: 6, width: 'x' }] });
  ok('R8-1 width malformed far lat6 not false unknown',
    st.lead === null && st.risk.label === '前方畅通');

  /* 3 语义空看位姿不看 type（锁定二选一：位姿口径） */
  for (const t of ['self', 'ego\u200b', 'vehicle', undefined]) {
    const ent = { x: 0, y: 0, heading: 0 };
    if (t !== undefined) ent.type = t;
    st = stOf({ perception_entities: [ent], entities: [car] });
    ok('R8-3 pose-only type=' + String(t) + ' semantic-empty truth fallback',
      !!st.lead && st.perceptionSource === '真值' && st.risk.level !== 'none');
  }
  st = stOf({ perception_entities: [{ type: 'self', x: 0, y: 0, heading: 0 }] });
  ok('R8-3 self pose-only no truth authoritative empty',
    st.entityAuthoritative === true && st.perceptionSource === '感知·空'
    && st.risk.label === '前方畅通');
  st = stOf({ entities: [{ type: 'self', x: 0, y: 0, heading: 0 }] });
  ok('R8-3 truth self pose-only empty', st.lead === null
    && st.perceptionSource === '真值·空' && st.risk.label === '前方畅通');
  for (const t of ['self', 'ego\u200b', 'mystery']) {
    st = stOf({ perception_entities: [{ ...car, type: t }] });
    ok('R8-3 type=' + t + ' ahead is real lead not filtered',
      !!st.lead && st.lead.gap !== null && st.risk.level !== 'none');
  }
  st = stOf({ perception_entities: [
      { type: 'self', x: 0, y: 0, heading: 0 },
      { type: 'mystery', x: 0, y: 0, heading: 0 }],
    entities: [car] });
  ok('R8-3 duplicate pose entities non-authoritative not fallback',
    st.entityAuthoritative === false && st.risk.label === '前车未知');
  st = stOf({ perception_entities: [{ type: 'self', x: 0, y: 0, heading: 'bad' }],
    entities: [car] });
  ok('R8-3 pose xy heading malformed non-authoritative',
    st.entityAuthoritative === false && st.risk.label === '前车未知');
  st = stOf({ perception_entities: [{ type: 'self', x: 0, y: 0, heading: Math.PI }],
    entities: [car] });
  ok('R8-3 pose xy heading opposite non-authoritative',
    st.entityAuthoritative === false && st.risk.label === '前车未知');
  st = stOf({ perception_entities: [{ type: 'self', x: 0, y: 0, heading: 0, width: 'x' }],
    entities: [car] });
  ok('R8-3 pose entity width malformed non-authoritative',
    st.entityAuthoritative === false && st.risk.label === '前车未知'
    && st.entityWidthMalformed === true);

  /* 可选 signal 同义词 */
  let tl = trafficLightInfo({ ego,
    traffic_lights: [{ x: 40, y: 0, state: 'green', remain_s: 5 }],
    entities: [{ type: 'signal', x: 50, y: 0, state: 'red', remain_s: 5 }] });
  ok('R8 signal synonym dual-source worst red', !!tl && tl.tone === 'bad');
  tl = trafficLightInfo({ ego,
    entities: [{ type: 'traffic_signal', x: 40, y: 0, state: 'amber' }] });
  ok('R8 traffic_signal + amber synonym yellow', !!tl && tl.tone === 'warn');
  tl = trafficLightInfo({ ego,
    entities: [{ type: 'stop_light', x: 40, y: 0, state: 'red_light' }] });
  ok('R8 stop_light + red_light synonym', !!tl && tl.tone === 'bad');
}

/* ── R9 足迹投影：横穿/斜行长车 + heading 缺失畸形 ── */
{
  const ego = { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
    length: 4.6, width: 1.9, mu_scale: 1 };
  const stOf = (ents) => computeDrivingStatus({
    scene: { ego, perception_entities: ents },
    behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: 10 } });
  const truck = { type: 'truck', x: 30, y: 4, vx: 0, vy: 5,
    length: 12, width: 2.5, heading: Math.PI / 2 };

  /* 横穿长车中心在邻道外 lat4：横向半幅 |sin90|*12/2=6 侵入
   * 自车道必须算前车（旧 width 口径阈值 2.2 漏报畅通）；
   * 纵向半幅 |cos90|*12/2+|sin90|*2.5/2=1.25，gap=30-2.3-1.25。 */
  let l = findLeadVehicle(ego, [truck], { laneWidth: 3.5 });
  ok('R9-3 crossing truck lat4 is lead (footprint latHalf=6)',
    !!l && near(l.latHalf, 6, 1e-9) && near(l.longHalf, 1.25, 1e-9));
  ok('R9-3 crossing truck gap uses longitudinal projection 26.45',
    !!l && near(l.gap, 26.45, 1e-9) && near(l.ttc, 2.645, 1e-9));
  let st = stOf([truck]);
  ok('R9-3 crossing truck risk caution not clear',
    st.risk.level === 'caution' && st.risk.label !== '前方畅通');
  st = stOf([{ ...truck, y: 7.5 }]);
  ok('R9-3 crossing truck lat7.5 beyond footprint not lead',
    st.lead === null && st.risk.label === '前方畅通');
  st = stOf([{ ...truck, y: -4, heading: -Math.PI / 2, vy: -5 }]);
  ok('R9-3 crossing truck from other side lat-4 is lead',
    !!st.lead && st.lead.gap !== null);

  /* 斜行 45°：横/纵半幅同为 |sin45|*6+|cos45|*1=4.9497 */
  l = findLeadVehicle(ego, [{ type: 'truck', x: 20, y: 4.5, vx: 5, vy: 5,
    length: 12, width: 2, heading: Math.PI / 4 }], {});
  ok('R9-3 diagonal truck lat4.5 is lead latHalf=4.9497',
    !!l && near(l.latHalf, 4.949747, 1e-6));
  ok('R9-3 diagonal truck gap longitudinal projection 12.75',
    !!l && near(l.gap, 20 - 2.3 - 4.949747, 1e-6));
  /* 斜行普通车 lat2.4：width 口径阈值 1.9 漏，足迹阈值 3.25 抓 */
  l = findLeadVehicle(ego, [{ type: 'car', x: 25, y: 2.4, vx: 5, vy: 5,
    length: 4.6, width: 1.9, heading: Math.PI / 4 }], {});
  ok('R9-3 diagonal car lat2.4 is lead by footprint', !!l);
  /* 同向长车 lat2.6 不侵入不误报；对向车足迹同同向 */
  st = stOf([{ ...truck, y: 2.6, heading: 0, vx: 5, vy: 0 }]);
  ok('R9-3 aligned truck lat2.6 no intrusion not lead',
    st.lead === null && st.risk.label === '前方畅通');
  l = findLeadVehicle(ego, [{ ...truck, y: 0, heading: Math.PI, vx: -5, vy: 0 }], {});
  ok('R9-3 oncoming truck gap = ahead - half lengths',
    !!l && near(l.gap, 30 - 2.3 - 6, 1e-9));

  /* heading 缺失长车潜在侵入判未知：lat5 < 0.95+hypot(12,2.5)/2 */
  const noHeadTruck = { type: 'truck', x: 30, y: 5, vx: 5, vy: 0,
    length: 12, width: 2.5 };
  st = stOf([noHeadTruck]);
  ok('R9-3 heading-missing long truck lat5 potential intrusion unknown',
    !!st.lead && st.lead.gap === null && st.lead.ttc === null
    && st.risk.label === '前车未知' && st.leadHeadingUnknown === true);
  st = stOf([{ ...noHeadTruck, y: 0 }]);
  ok('R9-3 heading-missing long truck lat0 unknown gap',
    !!st.lead && st.lead.gap === null && st.risk.label === '前车未知');
  st = stOf([{ ...noHeadTruck, y: 8 }]);
  ok('R9-3 heading-missing long truck lat8 beyond max projection clear',
    st.lead === null && st.risk.label === '前方畅通'
    && st.leadHeadingUnknown === false);
  /* heading 畸形长车同口径；畸形普通车在道内未知、远处不误报 */
  for (const h of ['x', true, 1e9, NaN]) {
    st = stOf([{ ...noHeadTruck, heading: h }]);
    ok('R9-3 heading malformed long truck ' + String(h) + ' unknown',
      !!st.lead && st.lead.gap === null && st.risk.label === '前车未知'
      && st.leadHeadingUnknown === true);
  }
  st = stOf([{ type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 4.6,
    width: 1.9, heading: 'bad' }]);
  ok('R9-3 heading malformed car in lane unknown',
    !!st.lead && st.lead.gap === null && st.risk.label === '前车未知');
  st = stOf([{ type: 'car', x: 30, y: 5, vx: 5, vy: 0, length: 4.6,
    width: 1.9, heading: 'bad' }]);
  ok('R9-3 heading malformed car lat5 beyond max projection clear',
    st.lead === null && st.risk.label === '前方畅通');
  /* 普通车 heading 缺失按同向默认（明示口径）：道内可算、
   * lat2.2 不按潜在横穿误报（与长车口径分界锁定） */
  st = stOf([{ type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 4.6 }]);
  ok('R9-3 heading-missing car in lane computable default aligned',
    !!st.lead && st.lead.gap !== null && st.leadHeadingUnknown === false);
  st = stOf([{ type: 'car', x: 30, y: 2.2, vx: 5, vy: 0, length: 4.6 }]);
  ok('R9-3 heading-missing car lat2.2 default aligned not lead',
    st.lead === null && st.risk.label === '前方畅通');
  /* length 畸形 + 横穿航向：潜在横向半幅按 L 上限 30 算候选 */
  st = stOf([{ ...truck, y: 5, length: 'x' }]);
  ok('R9-3 length malformed crossing lat5 potential lead unknown',
    !!st.lead && st.lead.gap === null && st.risk.label === '前车未知');
  /* 排序按足迹净距：斜行长车中心 30m 净距 22.75 < 同向车
   * 中心 28m 净距 23.4，足迹更近者胜出不被中心距掩盖 */
  l = findLeadVehicle(ego, [
    { type: 'car', id: 'near-center', x: 28, y: 0, vx: 5, vy: 0,
      length: 4.6, width: 1.9, heading: 0 },
    { type: 'truck', id: 'near-footprint', x: 30, y: 3, vx: 5, vy: 5,
      length: 12, width: 2, heading: Math.PI / 4 }], {});
  ok('R9-3 nearest by footprint gap not center distance',
    !!l && l.id === 'near-footprint');
}


/* ── R10 风险聚合最差严重度胜出：danger/caution 不被 unknown 顶掉 ── */
{
  const ego = { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
    length: 4.6, width: 1.9, mu_scale: 1 };
  const stOf = (ents) => computeDrivingStatus({
    scene: { ego, perception_entities: ents },
    behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: 10 } });
  /* 近处未知：heading 缺失长车 x12 lat3，潜在净距 3.6m 最小，
   * 旧口径按净距选它 → 整面「前车未知」顶掉已确认危险。 */
  const unknownNear = { type: 'truck', id: 'unknown-near', x: 12, y: 3,
    vx: 5, vy: 0, length: 12, width: 2.5 };
  const dangerFar = { type: 'car', id: 'danger-far', x: 17, y: 0,
    vx: 0, vy: 0, length: 4.6, width: 1.9, heading: 0 };
  const cautionFar = { type: 'car', id: 'caution-far', x: 25, y: 0,
    vx: 0, vy: 0, length: 4.6, width: 1.9, heading: 0 };
  for (const ents of [[unknownNear, dangerFar], [dangerFar, unknownNear]]) {
    const st = stOf(ents);
    ok('R10 danger not topped by nearer unknown (order '
      + ents[0].id + ' first)',
      st.risk.level === 'danger' && st.risk.label === '碰撞风险'
      && st.lead.id === 'danger-far' && near(st.lead.gap, 12.4, 1e-9)
      && st.leadUnknownPresent === true
      && st.leadHeadingUnknown === true);
  }
  for (const ents of [[unknownNear, cautionFar], [cautionFar, unknownNear]]) {
    const st = stOf(ents);
    ok('R10 caution not topped by nearer unknown (order '
      + ents[0].id + ' first)',
      st.risk.level === 'caution' && st.risk.label === '注意前车'
      && st.lead.id === 'caution-far'
      && st.leadUnknownPresent === true);
  }
  /* 速度缺失型 unknown（closing 不可算）同样不顶 danger */
  const stSpeed = stOf([
    { type: 'car', id: 'no-speed', x: 14, y: 0, length: 4.6,
      width: 1.9, heading: 0 }, dangerFar]);
  ok('R10 danger not topped by speed-unknown candidate',
    stSpeed.risk.level === 'danger' && stSpeed.lead.id === 'danger-far'
    && stSpeed.leadUnknownPresent === true);
  /* danger 压 caution（即使 caution 更近）：最差严重度胜出 */
  const stDC = stOf([
    { type: 'car', id: 'caution-near', x: 18, y: 0, vx: 5, vy: 0,
      length: 4.6, width: 1.9, heading: 0 },
    { type: 'car', id: 'danger-far2', x: 30, y: 0, vx: -10, vy: 0,
      length: 4.6, width: 1.9, heading: 0 }]);
  ok('R10 danger beats nearer caution',
    stDC.risk.level === 'danger' && stDC.lead.id === 'danger-far2');
  /* caution 压 safe（即使 safe 更近） */
  const stCS = stOf([
    { type: 'car', id: 'safe-near', x: 15, y: 0, vx: 9, vy: 0,
      length: 4.6, width: 1.9, heading: 0 }, cautionFar]);
  ok('R10 caution beats nearer safe',
    stCS.risk.level === 'caution' && stCS.lead.id === 'caution-far');
  /* unknown 仍压 safe：不许借远处安全车报安全跟随 */
  const stUS = stOf([unknownNear,
    { type: 'car', id: 'safe-far', x: 60, y: 0, vx: 5, vy: 0,
      length: 4.6, width: 1.9, heading: 0 }]);
  ok('R10 unknown still beats safe (no false safe-follow)',
    stUS.risk.level === 'unknown' && stUS.lead.id === 'unknown-near');
  /* 同级 tie-break 仍按足迹净距：两 danger 取更近者 */
  const stTie = stOf([dangerFar,
    { type: 'car', id: 'danger-nearer', x: 15, y: 0, vx: 0, vy: 0,
      length: 4.6, width: 1.9, heading: 0 }]);
  ok('R10 same severity tie-break by footprint gap',
    stTie.risk.level === 'danger' && stTie.lead.id === 'danger-nearer');
}


/* ── R11 disconnected 年龄五处 + 速度分量畸形不回落 speed ── */
{
  /* disconnected shortLabel/diagLabel 必须带年龄，与 label
   * （横幅/诊断行）同值；旧口径 HUD 两处裸「断连/连接断开」。 */
  const disc = freshnessPresentation(
    { state: 'disconnected', dataAgeSec: 75 }, true);
  eq('R11 disconnected label age', disc.label,
    '最后已知 · 连接断开 1分15秒');
  eq('R11 disconnected shortLabel carries age', disc.shortLabel,
    '最后已知 · 连接断开 1分15秒');
  eq('R11 disconnected diagLabel carries age', disc.diagLabel,
    '连接断开 1分15秒');
  const discNo = freshnessPresentation(
    { state: 'disconnected', dataAgeSec: 9 }, false);
  eq('R11 disconnected no-data shortLabel age', discNo.shortLabel,
    '连接断开 · 9秒');
  eq('R11 disconnected no-data diagLabel age', discNo.diagLabel,
    '连接断开 9秒');
  const discNoAge = freshnessPresentation('disconnected', true);
  ok('R11 disconnected without age evidence does not fabricate',
    discNoAge.shortLabel === '最后已知 · 连接断开'
    && discNoAge.diagLabel === '连接断开'
    && !/\d+秒/.test(discNoAge.label));
  /* 五处年龄相等负例门禁：fresh(short)/diag(diag)/banner(label)/
   * tag(short)/hmiFresh(label) 提取年龄必须全有且相等，
   * 任一处缺年龄（旧口径）即不相等被抓。 */
  const ageOf = (t) => (String(t).match(/(\d+分\d+秒|\d+秒)/) || [])[1]
    || null;
  const five = [disc.shortLabel, disc.diagLabel, disc.label,
    disc.shortLabel, disc.label].map(ageOf);
  ok('R11 disconnected five-place ages present and equal',
    five.every((a) => a === '1分15秒'));
  const fiveStale = (() => {
    const st = freshnessPresentation(
      { state: 'stale', dataAgeSec: 75 }, true);
    return [st.shortLabel, st.diagLabel, st.label,
      st.shortLabel, st.label].map(ageOf);
  })();
  ok('R11 stale five-place ages present and equal',
    fiveStale.every((a) => a === '1分15秒'));

  const ego = { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
    length: 4.6, width: 1.9, mu_scale: 1 };
  const leadCar = { type: 'car', x: 30, y: 0, vx: 5, vy: 0,
    speed: 5, heading: 0, length: 4.6, width: 1.9 };
  const stOf = (ego2, ents) => computeDrivingStatus({
    scene: { ego: ego2, perception_entities: ents },
    behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: 10 } });
  /* ego 分量 present-malformed：speed 在场也不回落 */
  for (const bad of ['x', true, [], {}, NaN, '  ', 1e9, -71]) {
    const st = stOf({ ...ego, vx: bad }, [leadCar]);
    ok('R11 ego vx malformed ' + JSON.stringify(bad)
      + ' → closing/ttc null risk unknown',
      st.lead && st.lead.closing === null && st.lead.ttc === null
      && st.risk.level === 'unknown' && st.risk.label === '前车未知'
      && st.egoSpeedMalformed === true);
  }
  for (const bad of ['x', false, [0], 71]) {
    const st = stOf({ ...ego, vy: bad }, [leadCar]);
    ok('R11 ego vy malformed ' + JSON.stringify(bad)
      + ' → closing/ttc null risk unknown',
      st.lead && st.lead.closing === null && st.lead.ttc === null
      && st.risk.level === 'unknown'
      && st.egoSpeedMalformed === true);
  }
  /* ego 双分量在域内但投影超速域（vx=vy=70 朝向对角投影
   * 99m/s / 倒车投影 -20m/s）同样不可算不回落 */
  const stDiag = stOf({ ...ego, heading: Math.PI / 4, vx: 70, vy: 70 },
    [{ ...leadCar, x: 21.2, y: 21.2 }]);
  ok('R11 ego along out-of-domain → closing/ttc null unknown',
    stDiag.lead && stDiag.lead.closing === null
    && stDiag.lead.ttc === null && stDiag.risk.level === 'unknown'
    && stDiag.egoSpeedMalformed === true);
  const stRev = stOf({ ...ego, vx: -20, vy: 0 }, [leadCar]);
  ok('R11 ego reverse along out-of-domain → unknown',
    stRev.lead && stRev.lead.closing === null
    && stRev.risk.level === 'unknown'
    && stRev.egoSpeedMalformed === true);
  /* 前车分量 present-malformed：speed+heading 在场也不回落 */
  for (const bad of ['x', true, [], {}, NaN, 1e9, -71]) {
    const st = stOf(ego, [{ ...leadCar, vx: bad }]);
    ok('R11 lead vx malformed ' + JSON.stringify(bad)
      + ' → closing/ttc null risk unknown',
      st.lead && st.lead.closing === null && st.lead.ttc === null
      && st.lead.leadSpeed === null
      && st.risk.level === 'unknown'
      && st.leadSpeedMalformed === true);
  }
  for (const bad of ['x', false, [0], 71]) {
    const st = stOf(ego, [{ ...leadCar, vy: bad }]);
    ok('R11 lead vy malformed ' + JSON.stringify(bad)
      + ' → closing/ttc null risk unknown',
      st.lead && st.lead.closing === null && st.lead.ttc === null
      && st.risk.level === 'unknown'
      && st.leadSpeedMalformed === true);
  }
  /* 前车投影超域（vx=vy=70 对角 99 / vx=-30 倒车超 -20） */
  const stLeadDiag = stOf({ ...ego, heading: Math.PI / 4, vx: 7.07,
    vy: 7.07 }, [{ ...leadCar, x: 21.2, y: 21.2, vx: 70, vy: 70 }]);
  ok('R11 lead along out-of-domain → closing/ttc null unknown',
    stLeadDiag.lead && stLeadDiag.lead.closing === null
    && stLeadDiag.risk.level === 'unknown'
    && stLeadDiag.leadSpeedMalformed === true);
  const stLeadRev = stOf(ego, [{ ...leadCar, vx: -30, vy: 0 }]);
  ok('R11 lead reverse along out-of-domain → unknown',
    stLeadRev.lead && stLeadRev.lead.closing === null
    && stLeadRev.risk.level === 'unknown'
    && stLeadRev.leadSpeedMalformed === true);
  /* 缺失才回落：ego/前车分量缺失（null/undefined/单分量
   * 缺失）走 speed，closing 可算不误杀 */
  const egoNoVel = { ...ego }; delete egoNoVel.vx; delete egoNoVel.vy;
  const stEgoMiss = stOf(egoNoVel, [leadCar]);
  ok('R11 ego vx/vy missing falls back to speed',
    stEgoMiss.lead && near(stEgoMiss.lead.closing, 5)
    && stEgoMiss.egoSpeedMalformed === false);
  const stEgoNull = stOf({ ...ego, vx: null, vy: null }, [leadCar]);
  ok('R11 ego vx/vy null falls back to speed',
    stEgoNull.lead && near(stEgoNull.lead.closing, 5)
    && stEgoNull.egoSpeedMalformed === false);
  const egoOneMiss = { ...ego }; delete egoOneMiss.vy;
  const stEgoOne = stOf(egoOneMiss, [leadCar]);
  ok('R11 ego single component missing falls back to speed',
    stEgoOne.lead && near(stEgoOne.lead.closing, 5)
    && stEgoOne.egoSpeedMalformed === false);
  const leadNoVel = { ...leadCar };
  delete leadNoVel.vx; delete leadNoVel.vy;
  const stLeadMiss = stOf(ego, [leadNoVel]);
  ok('R11 lead vx/vy missing falls back to speed+heading',
    stLeadMiss.lead && near(stLeadMiss.lead.leadSpeed, 5)
    && near(stLeadMiss.lead.closing, 5)
    && stLeadMiss.leadSpeedMalformed === false);
  const stLeadNull = stOf(ego, [{ ...leadCar, vx: null, vy: null }]);
  ok('R11 lead vx/vy null falls back to speed+heading',
    stLeadNull.lead && near(stLeadNull.lead.closing, 5)
    && stLeadNull.leadSpeedMalformed === false);
  /* danger 胜出 + 另有速度畸形候选：聚合旗标不静默吞掉 */
  const stAgg = stOf(ego, [
    { type: 'car', id: 'bad-vel', x: 14, y: 0, vx: 'x', vy: 0,
      speed: 5, heading: 0, length: 4.6, width: 1.9 },
    { type: 'car', id: 'danger', x: 17, y: 0, vx: 0, vy: 0,
      length: 4.6, width: 1.9, heading: 0 }]);
  ok('R11 danger wins but speed-malformed present flagged',
    stAgg.risk.level === 'danger' && stAgg.lead.id === 'danger'
    && stAgg.leadSpeedMalformed === true
    && stAgg.leadUnknownPresent === true);
  /* ego 分量畸形无前车：旗标独立导出（HMI 阻断全部正常） */
  const stEmpty = stOf({ ...ego, vx: 'x' }, []);
  ok('R11 ego vx malformed flagged even with empty surface',
    stEmpty.egoSpeedMalformed === true);
}

/* ── R12 速度多源矛盾：单分量区间/模长下界 vs 标量、标量
 * present-malformed/与 along 矛盾、双分量模长/横向超域，
 * ego 与前车均畸形未知+旗标；缺失回落口径保留 ── */
{
  const ego = { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
    length: 4.6, width: 1.9, mu_scale: 1 };
  const leadCar = { type: 'car', x: 30, y: 0, vx: 5, vy: 0,
    speed: 5, heading: 0, length: 4.6, width: 1.9 };
  const stOf = (ego2, ents, cdSpeed) => computeDrivingStatus({
    scene: { ego: ego2, perception_entities: ents },
    behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: cdSpeed } });
  const egoBad = (name, ego2, cdSpeed) => {
    const st = stOf(ego2, [leadCar], cdSpeed);
    ok('R12 ego ' + name + ' → closing/ttc null risk unknown flag',
      st.lead && st.lead.closing === null && st.lead.ttc === null
      && st.risk.level === 'unknown' && st.risk.label === '前车未知'
      && st.egoSpeedMalformed === true);
    return st;
  };
  const leadBad = (name, lead2) => {
    const st = stOf(ego, [lead2], 10);
    ok('R12 lead ' + name + ' → closing/ttc null risk unknown flag',
      st.lead && st.lead.closing === null && st.lead.ttc === null
      && st.lead.leadSpeed === null
      && st.risk.level === 'unknown' && st.risk.label === '前车未知'
      && st.leadSpeedMalformed === true);
    return st;
  };
  /* 标量 present-malformed：双分量完好也不许盖坏标量 */
  for (const bad of ['x', true, [], {}, NaN, '  ', 71, -16, 1e9]) {
    const st = egoBad('scalar malformed ' + JSON.stringify(bad),
      { ...ego, speed: bad }, undefined);
    ok('R12 ego scalar malformed ' + JSON.stringify(bad)
      + ' → speed reading withdrawn', st.speed === null);
  }
  for (const bad of ['x', false, [], NaN, '  ', 71, -21]) {
    leadBad('scalar malformed ' + JSON.stringify(bad),
      { ...leadCar, speed: bad });
  }
  /* 标量与 along 矛盾（双分量）：小标量/大标量/符号反 */
  egoBad('scalar 5 vs along 20', { ...ego, speed: 5, vx: 20 }, 5);
  egoBad('scalar 20 vs along 5', { ...ego, speed: 20, vx: 5 }, 20);
  egoBad('scalar -5 vs along 10', { ...ego, speed: -5 }, -5);
  leadBad('scalar 20 vs along 5', { ...leadCar, speed: 20 });
  leadBad('scalar 5 vs along 20', { ...leadCar, vx: 20 });
  leadBad('scalar -5 vs along 5', { ...leadCar, speed: -5 });
  /* 第二标量源 control_debug.speed 畸形/矛盾同罪 */
  egoBad('cd scalar malformed', ego, 'x');
  egoBad('cd scalar 20 vs ego 10', ego, 20);
  /* 双分量模长超域：along 在域内、横向在界内也抓 */
  egoBad('magnitude 70.6 (69,15)', { ...ego, speed: 69, vx: 69, vy: 15 }, 69);
  egoBad('magnitude 70.7 (50,50)', { ...ego, speed: 50, vx: 50, vy: 50 }, 50);
  leadBad('magnitude 70.6 (69,15)', { ...leadCar, speed: 69, vx: 69, vy: 15 });
  leadBad('magnitude 70.7 (50,50)', { ...leadCar, speed: 50, vx: 50, vy: 50 });
  /* 横向分量超域：along/标量自洽、模长在域内也抓 */
  egoBad('lateral 30', { ...ego, vy: 30 }, 10);
  egoBad('lateral -16', { ...ego, vy: -16 }, 10);
  leadBad('lateral 30', { ...leadCar, vy: 30 });
  leadBad('lateral -16', { ...leadCar, vy: -16 });
  /* 单分量投影/模长下界与标量矛盾 */
  const egoOne = (patch) => {
    const e = { ...ego, ...patch };
    if (!('vx' in patch)) delete e.vx;
    if (!('vy' in patch)) delete e.vy;
    return e;
  };
  egoBad('single vx60 vs scalar 5', egoOne({ vx: 60, speed: 5 }), 5);
  egoBad('single vx5 vs scalar 10 (projection exact)',
    egoOne({ vx: 5, speed: 10 }), 10);
  egoBad('single vy60 vs scalar 5 (magnitude lower bound)',
    egoOne({ vy: 60, speed: 5 }), 5);
  egoBad('single vy20 vs scalar 20 (lateral exact)',
    egoOne({ vy: 20, speed: 20 }), 20);
  egoBad('single vx-20 vs scalar 10', egoOne({ vx: -20, speed: 10 }), 10);
  egoBad('single vx-20 no scalar (along interval out)',
    egoOne({ vx: -20, speed: undefined }), undefined);
  const leadOne = (patch) => {
    const e = { ...leadCar, ...patch };
    if (!('vx' in patch)) delete e.vx;
    if (!('vy' in patch)) delete e.vy;
    return e;
  };
  leadBad('single vx60 vs scalar 5', leadOne({ vx: 60, speed: 5 }));
  leadBad('single vx5 vs scalar 10 (projection exact)',
    leadOne({ vx: 5, speed: 10 }));
  leadBad('single vy60 vs scalar 5 (magnitude lower bound)',
    leadOne({ vy: 60, speed: 5 }));
  leadBad('single vy20 vs scalar 20 (lateral exact)',
    leadOne({ vy: 20, speed: 20 }));
  leadBad('single vx-30 no scalar (along interval out)',
    leadOne({ vx: -30, speed: undefined }));
  /* 一致/边界/缺失回落不误杀：容差内、横向界内、单分量
   * 区间容得下标量、标量缺失双分量、单分量缺标量未知不畸形 */
  const stTol = stOf({ ...ego, vx: 10.5 }, [leadCar], 10);
  ok('R12 ego scalar within tolerance stays safe',
    stTol.risk.level === 'safe' && stTol.egoSpeedMalformed === false);
  const stLatEdge = stOf({ ...ego, vy: 15 }, [leadCar], 10);
  ok('R12 ego lateral at bound 15 stays safe',
    stLatEdge.risk.level === 'safe'
    && stLatEdge.egoSpeedMalformed === false);
  const stLeadLatEdge = stOf(ego, [{ ...leadCar, vy: 15 }], 10);
  ok('R12 lead lateral at bound 15 stays safe',
    stLeadLatEdge.risk.level === 'safe'
    && stLeadLatEdge.leadSpeedMalformed === false);
  const stOneOk = stOf(egoOne({ vy: 5, speed: 10 }), [leadCar], 10);
  ok('R12 ego single vy5 scalar 10 falls back safe',
    stOneOk.risk.level === 'safe' && near(stOneOk.lead.closing, 5)
    && stOneOk.egoSpeedMalformed === false);
  const stLeadOneOk = stOf(ego, [leadOne({ vy: 0, speed: 5 })], 10);
  ok('R12 lead single vy0 scalar 5 falls back safe',
    stLeadOneOk.risk.level === 'safe'
    && near(stLeadOneOk.lead.leadSpeed, 5)
    && stLeadOneOk.leadSpeedMalformed === false);
  const egoNoScalar = { ...ego }; delete egoNoScalar.speed;
  const stNoScalar = stOf(egoNoScalar, [leadCar], undefined);
  ok('R12 ego scalar missing dual components still computable',
    stNoScalar.risk.level === 'safe'
    && stNoScalar.egoSpeedMalformed === false);
  const stLeadNoScalarOne = stOf(ego,
    [leadOne({ vx: 5, speed: undefined })], 10);
  ok('R12 lead single component no scalar unknown not malformed',
    stLeadNoScalarOne.risk.level === 'unknown'
    && stLeadNoScalarOne.leadSpeedMalformed === false);
  /* 前车航向垂直：标量比自身航向投影不比 ego 投影，
   * 一致不误杀、矛盾照抓 */
  const stCross = stOf(ego,
    [{ ...leadCar, heading: Math.PI / 2, vx: 0, vy: 20, speed: 20 }], 10);
  ok('R12 crossing lead scalar consistent with own heading',
    stCross.leadSpeedMalformed === false
    && near(stCross.lead.leadSpeed, 0)
    && stCross.risk.level === 'caution');
  leadBad('crossing scalar 5 vs own projection 20',
    { ...leadCar, heading: Math.PI / 2, vx: 0, vy: 20, speed: 5 });
  /* 前车倒车标量域 [-20,70]：-18 自洽不误杀 */
  const stLeadRevOk = stOf(ego, [{ ...leadCar, vx: -18, speed: -18 }], 10);
  ok('R12 lead reverse scalar -18 consistent danger not malformed',
    stLeadRevOk.risk.level === 'danger'
    && stLeadRevOk.leadSpeedMalformed === false);
  /* danger 胜出 + 另有标量矛盾候选：聚合旗标不吞 */
  const stAgg = stOf(ego, [
    { type: 'car', id: 'bad-scalar', x: 14, y: 0, vx: 5, vy: 0,
      speed: 20, heading: 0, length: 4.6, width: 1.9 },
    { type: 'car', id: 'danger', x: 17, y: 0, vx: 0, vy: 0,
      length: 4.6, width: 1.9, heading: 0 }], 10);
  ok('R12 danger wins but scalar-contradiction present flagged',
    stAgg.risk.level === 'danger' && stAgg.lead.id === 'danger'
    && stAgg.leadSpeedMalformed === true
    && stAgg.leadUnknownPresent === true);
  /* ego 标量矛盾空面旗标独立导出 */
  const stEmpty = stOf({ ...ego, speed: 5, vx: 20 }, [], 5);
  ok('R12 ego scalar contradiction flagged even with empty surface',
    stEmpty.egoSpeedMalformed === true && stEmpty.speed === null);
  /* 年龄封顶文案五处同值 */
  const old = freshnessPresentation(
    { state: 'stale', dataAgeSec: 90000 }, true);
  ok('R12 age capped at 24h wording five places equal',
    old.label === '最后已知 · 数据陈旧 24小时以上'
    && old.shortLabel === '最后已知 · 24小时以上'
    && old.diagLabel === '数据陈旧 24小时以上');
}


/* ── R13 单分量联合可行区间交集空集 + ego 实体速度源 ── */
{
  const ego = { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
    length: 4.6, width: 1.9, mu_scale: 1 };
  const leadCar = { type: 'car', x: 30, y: 0, vx: 5, vy: 0,
    speed: 5, heading: 0, length: 4.6, width: 1.9 };
  const stOf = (ego2, ents, cdSpeed, extra) => computeDrivingStatus({
    scene: { ego: ego2, perception_entities: ents, ...(extra || {}) },
    behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: cdSpeed } });
  const D = Math.PI / 4;
  /* 斜航向单分量：逐区间全过、联合交集空（标量钉死 own 即
   * 钉死缺失分量与 lat>15），ego/前车 vx/vy 缺失四形态 */
  const egoJointBad = (name, ego2, cd) => {
    const sgn = ego2.heading < 0 ? -1 : 1;
    const st = stOf(ego2,
      [{ ...leadCar, x: 21.2, y: 21.2 * sgn }], cd);
    ok('R13 ego joint-empty ' + name
      + ' → risk unknown flag speed withdrawn',
      st.risk.level === 'unknown' && st.egoSpeedMalformed === true
      && st.speed === null);
  };
  egoJointBad('heading45 vx0 vy-missing scalar20',
    { ...ego, heading: D, vx: 0, vy: undefined, speed: 20 }, 20);
  egoJointBad('heading45 vy0 vx-missing scalar20',
    { ...ego, heading: D, vx: undefined, vy: 0, speed: 20 }, 20);
  egoJointBad('heading-45 vx0 vy-missing scalar20',
    { ...ego, heading: -D, vx: 0, vy: undefined, speed: 20 }, 20);
  egoJointBad('heading-45 vy0 vx-missing scalar20',
    { ...ego, heading: -D, vx: undefined, vy: 0, speed: 20 }, 20);
  /* 多标量联合：首源 20 与 cd 20.8 各自容差内、联合仍空 */
  egoJointBad('dual scalars 20/20.8 joint-empty',
    { ...ego, heading: D, vx: 0, vy: undefined, speed: 20 }, 20.8);
  const leadJointBad = (name, lead2) => {
    const st = stOf(ego, [lead2], 10);
    ok('R13 lead joint-empty ' + name
      + ' → closing/ttc null risk unknown flag',
      st.lead && st.lead.closing === null && st.lead.ttc === null
      && st.risk.level === 'unknown'
      && st.leadSpeedMalformed === true);
  };
  leadJointBad('heading45 vx0 vy-missing scalar20',
    { ...leadCar, heading: D, vx: 0, vy: undefined, speed: 20 });
  leadJointBad('heading45 vy0 vx-missing scalar20',
    { ...leadCar, heading: D, vx: undefined, vy: 0, speed: 20 });
  leadJointBad('heading-45 vx0 vy-missing scalar20',
    { ...leadCar, heading: -D, vx: 0, vy: undefined, speed: 20 });
  leadJointBad('heading-45 vy0 vx-missing scalar20',
    { ...leadCar, heading: -D, vx: undefined, vy: 0, speed: 20 });
  /* 联合可行良性：标量 10 钉死 lat=10 在界内、lat 恰 15 边界 */
  const stEgoJointOk = stOf(
    { ...ego, heading: D, vx: 0, vy: undefined, speed: 10 },
    [{ ...leadCar, x: 21.2, y: 21.2, vx: 3.54, vy: 3.54, speed: 5,
      heading: D }], 10);
  ok('R13 ego joint-feasible heading45 scalar10 stays safe',
    stEgoJointOk.risk.level === 'safe'
    && stEgoJointOk.egoSpeedMalformed === false);
  const stEgoJointEdge = stOf(
    { ...ego, heading: D, vx: 0, vy: undefined,
      speed: 15 },
    [{ ...leadCar, x: 21.2, y: 21.2 }], 15);
  ok('R13 ego joint lat-at-bound 15 not malformed',
    stEgoJointEdge.egoSpeedMalformed === false);
  const stLeadJointOk = stOf(ego,
    [{ ...leadCar, heading: D, vx: 0, vy: undefined, speed: 10 }], 10);
  ok('R13 lead joint-feasible heading45 scalar10 not malformed',
    stLeadJointOk.leadSpeedMalformed === false
    && stLeadJointOk.risk.level !== 'unknown');
  const stLeadJointOk2 = stOf(ego,
    [{ ...leadCar, heading: D, vx: undefined, vy: 0, speed: 10 }], 10);
  ok('R13 lead joint-feasible vy-known scalar10 not malformed',
    stLeadJointOk2.leadSpeedMalformed === false);

  /* ego 实体速度源矛盾进 assess + 整面非权威 */
  const egoEnt = (patch) => ({ type: 'ego', x: 0, y: 0, heading: 0,
    length: 4.6, width: 1.9, ...patch });
  const entBad = (name, ents, extra) => {
    const st = stOf(ego, ents, 10, extra);
    ok('R13 ego-entity ' + name
      + ' → non-authoritative risk unknown flag lead null',
      st.entityAuthoritative === false && st.lead === null
      && st.risk.level === 'unknown'
      && st.egoSpeedMalformed === true
      && st.egoEntitySpeedMalformed === true);
    return st;
  };
  entBad('vx malformed', [egoEnt({ vx: 'x', vy: 0 }), leadCar]);
  entBad('vy malformed', [egoEnt({ vx: 10, vy: [] }), leadCar]);
  entBad('speed malformed', [egoEnt({ speed: 'x' }), leadCar]);
  entBad('speed 20 vs scene 10', [egoEnt({ speed: 20 }), leadCar]);
  entBad('components 20 vs scalar 10',
    [egoEnt({ vx: 20, vy: 0 }), leadCar]);
  entBad('lateral vector contradiction vy10',
    [egoEnt({ vx: 10, vy: 10 }), leadCar]);
  entBad('single vx60 vs scalar 10',
    [egoEnt({ vx: 60 }), leadCar]);
  entBad('pose-entity type self speed 20',
    [{ ...egoEnt({ speed: 20 }), type: 'self' }, leadCar]);
  /* 真值面 ego 实体矛盾（感知语义空走真值兜底也不掩盖） */
  entBad('truth-surface ego speed 20',
    [egoEnt({ vx: 10, vy: 0, speed: 10 })],
    { entities: [egoEnt({ speed: 20 }), leadCar] });
  /* 一致/缺失不误杀：实体速度与 scene 一致、实体无速度源 */
  const stEntOk = stOf(ego,
    [egoEnt({ vx: 10, vy: 0, speed: 10 }), leadCar], 10);
  ok('R13 ego-entity consistent stays safe authoritative',
    stEntOk.risk.level === 'safe'
    && stEntOk.entityAuthoritative === true
    && stEntOk.egoEntitySpeedMalformed === false);
  const stEntNone = stOf(ego, [egoEnt({}), leadCar], 10);
  ok('R13 ego-entity no speed sources not malformed',
    stEntNone.risk.level === 'safe'
    && stEntNone.egoEntitySpeedMalformed === false);
  const stEntSingleOk = stOf(ego, [egoEnt({ vy: 0 }), leadCar], 10);
  ok('R13 ego-entity single vy0 joint-feasible not malformed',
    stEntSingleOk.risk.level === 'safe'
    && stEntSingleOk.egoEntitySpeedMalformed === false);
}

done();
