/**
 * flowboard_observe.test.mjs — F1 四组件纯判读门禁
 *
 * F1-C2 工具栏 / F1-C5 图层与小地图 / F1-C6 事故时间线 /
 * F1-C7 接管与车道诊断，判读单处在 tools/flowboard/js/observe.js。
 * 覆盖：状态切换一致性、图层/感知源枚举、事故空态与脏数据、
 * 车道判读不假正常、接管准入与释放、键盘单键单动作（T/L/R/F）。
 *
 * 跑法：node tests/flowboard_observe.test.mjs
 */

import { readFileSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import {
  strictNum, CAMERA_MODES, normalizeCameraMode, sceneViewForCamera,
  cameraForSceneView, normalizePerfTier, perfTierStatusText,
  normalizeEnvironment, normalizeVisLayer, normalizePerceptionMode,
  minimapEgoState, minimapEntities, minimapLabelText, minimapLabelParts,
  minimapEntityKind,
  readbackLayerState, readbackPerceptionState,
  perfTierRestoreDecision, createSeqGuard,
  normalizeIncidentTrace, incidentEventPct, filterIncidentEvents,
  incidentAxisLabel, incidentAxisLabels, incidentEventTimeLabel,
  incidentVerdictText,
  incidentCategory, evaluateLaneDiag, evaluateGameHud, gameEntryGate,
  applyCameraButtons, applyLayerButtons, syncPerfSelect,
  shouldReleaseGameOn, resolveShortcut, envReadbackDecision,
  nextPerceptionMode, MINIMAP_COLORS, gameLinkDecision,
  releaseRetryDelayMs, fetchWithTimeout, fetchJsonWithTimeout,
  INCIDENT_TRACE_TIMEOUT_MS, ENV_SUBMIT_TIMEOUT_MS,
  ENV_READBACK_TIMEOUT_MS, envSubmitTimeoutDecision,
} from '../tools/flowboard/js/observe.js';
import { ok, eq, done } from './test-utils.mjs';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const appJs = readFileSync(resolve(ROOT, 'tools/flowboard/js/app.js'), 'utf-8');
const html = readFileSync(resolve(ROOT, 'tools/flowboard/index.html'), 'utf-8');
const css = readFileSync(resolve(ROOT, 'tools/flowboard/css/style.css'), 'utf-8');
const statsViewJs = readFileSync(
  resolve(ROOT, 'tools/flowboard/js/vis/view/StatsView.js'), 'utf-8');
const visMainJs = readFileSync(
  resolve(ROOT, 'tools/flowboard/js/vis/main.js'), 'utf-8');
const minimapJs = readFileSync(
  resolve(ROOT, 'tools/flowboard/js/vis/MinimapHUD.js'), 'utf-8');
const worldLayoutJs = readFileSync(
  resolve(ROOT, 'tools/flowboard/js/vis/model/WorldLayoutClient.js'),
  'utf-8');

console.log('=== F1 四组件观察判读门禁 ===\n');

// ── 严格数字：无数据不许洗成 0 ──
eq('strictNum null 不是 0', strictNum(null), null);
eq('strictNum 布尔不是数字', strictNum(true), null);
eq('strictNum 空串不是数字', strictNum(''), null);
eq('strictNum NaN 不是数字', strictNum(NaN), null);
eq('strictNum 数字串可读', strictNum(' 2.5 '), 2.5);
eq('strictNum 0 是真数字', strictNum(0), 0);

// ── F1-C2 相机/视图一致性 ──
eq('7 种相机齐全', CAMERA_MODES.length, 7);
CAMERA_MODES.forEach(function (m) {
  eq('相机合法 ' + m, normalizeCameraMode(m), m);
});
eq('非法相机返回 null 不猜', normalizeCameraMode('cinematic'), null);
eq('constructor 不是相机', normalizeCameraMode('constructor'), null);
eq('BEV 相机即 BEV 视图', sceneViewForCamera('bev'), 'bev');
eq('尾随相机是 3D 视图', sceneViewForCamera('chase'), '3d');
eq('非法相机按 3D 视图呈现', sceneViewForCamera('nope'), '3d');
eq('切 BEV 视图进 bev 相机', cameraForSceneView('bev', 'orbit'), 'bev');
eq('切回 3D 恢复进 BEV 前相机', cameraForSceneView('3d', 'orbit'), 'orbit');
eq('无记录切回 3D 回尾随', cameraForSceneView('3d', null), 'chase');
eq('记录是 bev 时切回 3D 回尾随', cameraForSceneView('3d', 'bev'), 'chase');
eq('非法视图返回 null', cameraForSceneView('vr', 'chase'), null);

// ── F1-C2 画质档 ──
eq('ultra 是合法档（PHM 兜底）', normalizePerfTier('ultra'), 'ultra');
eq('非法档位返回 null', normalizePerfTier('cinematic'), null);
ok('自动降档文案说清帧率保护', perfTierStatusText('low', 'phm').includes('自动降'));
ok('软件渲染文案说清启动档', perfTierStatusText('low', 'software').includes('软件渲染'));
eq('非法档位无状态文案', perfTierStatusText('nope', 'manual'), '');

// ── F1-C2 时段天气 ──
var env = normalizeEnvironment('night', 'rain');
eq('夜晚细雨能见度 220m', env && env.visibilityM, 220);
ok('环境标签含时段天气能见度', env.label.includes('夜晚') && env.label.includes('细雨'));
eq('非法时段返回 null', normalizeEnvironment('noon', 'clear'), null);
eq('非法天气返回 null', normalizeEnvironment('day', 'hail'), null);

// ── F1-C5 图层/感知源 ──
['predictions', 'perception', 'corridor', 'buildings'].forEach(function (l) {
  eq('图层合法 ' + l, normalizeVisLayer(l), l);
});
eq('非法图层返回 null', normalizeVisLayer('labels'), null);
eq('感知源 gt 合法', normalizePerceptionMode('gt'), 'gt');
eq('非法感知源返回 null 不默认 diff 冒充', normalizePerceptionMode('raw'), null);

// ── F1-C5 小地图 ──
var egoOk = minimapEgoState({ ego: { x: 10, y: 20, heading: 0 } });
ok('有真自车位置', egoOk.hasEgo && egoOk.hasHeading);
// 北向 canvas 向量四向（R2 硬伤：旧公式错 90°）
function northVec(h) {
  var v = minimapEgoState({ ego: { x: 0, y: 0, heading: h } }).northCanvas;
  return [Math.round(v.x * 100) / 100, Math.round(v.y * 100) / 100].join(',');
}
eq('朝东正北指左', northVec(0), '-1,0');
eq('朝北正北指上', northVec(Math.PI / 2), '0,-1');
eq('朝西正北指右', northVec(Math.PI), '1,0');
eq('朝南正北指下', northVec(-Math.PI / 2), '0,1');
eq('heading 缺失北向未知', minimapEgoState({ ego: { x: 1, y: 2 } }).northCanvas, null);
ok('无 ego 不画假车', !minimapEgoState({}).hasEgo);
ok('ego 坐标 null 不洗成原点', !minimapEgoState({ ego: { x: null, y: 0, heading: 0 } }).hasEgo);
ok('朝向缺失单独标注', minimapEgoState({ ego: { x: 1, y: 2 } }).hasEgo &&
  !minimapEgoState({ ego: { x: 1, y: 2 } }).hasHeading);
var ents = minimapEntities({ entities: [
  { x: 1, y: 2, type: 'vehicle' }, { x: NaN, y: 0 }, null,
  { x: '3', y: 4, type: 'pedestrian' }, { y: 5 },
] });
eq('小地图实体只留真坐标（含行人）', ents.length, 2);
ok('小地图陈旧标签带最后已知', minimapLabelText('stale').includes('最后已知'));
ok('小地图演示标签带演示', minimapLabelText('demo').includes('演示'));
ok('小地图 live 标签不带降级词', !minimapLabelText('live').includes('最后已知'));

// ── F1-C6 事故时间线 ──
var emptyTrace = normalizeIncidentTrace({
  ok: true, incident: null, events: [], verdicts: ['✅ 巡航中'],
  timing_samples: [{ t: 0 }, { t: 10 }],
  summary: { has_incident: false, status: 'pass', event_count: 0 },
});
ok('无事故空态无内容（不占屏）', !emptyTrace.hasContent);
eq('空态事件数 0', emptyTrace.eventCount, 0);
ok('脏载荷 null 降级空态', !normalizeIncidentTrace(null).hasContent);
ok('脏载荷 events 非数组降级', !normalizeIncidentTrace({ events: 'x' }).hasContent);

var trace = normalizeIncidentTrace({
  ok: true,
  incident: { type: 'collision', at_s: 8 },
  events: [
    { type: 'l3_collision', t_s: 8 },
    { type: 'l3_tor', t_s: 3, state: 'TOR_REQUESTED', reason: 'odd exit' },
    null,
    { type: 42, t_s: 'bad' },
    { type: 'road_departure', t_s: 5 },
  ],
  verdicts: ['ℹ️ 说明', '❌ 感知: 盲开', 123],
  timing_samples: [{ t: 0 }, { t: 10 }],
  summary: { has_incident: true, status: 'pass', event_count: 4 },
});
ok('有事故有内容', trace.hasContent && trace.hasIncident);
eq('脏事件条目被过滤', trace.eventCount, 4);
eq('事件按仿真秒升序', trace.events[0].type, 'l3_tor');
eq('无时间事件沉底不冒充 t=0', trace.events[3].tSec, null);
eq('verdict 含 ❌ 即 fail（不信 summary pass）', trace.status, 'fail');
ok('主判词取 ❌ 条', trace.primaryVerdict.includes('盲开'));
eq('轴范围覆盖样本', trace.tMin + '-' + trace.tMax, '0-10');
eq('碰撞标记位置 80%', incidentEventPct(trace, trace.events[2]), 80);
eq('无时间事件不画标记', incidentEventPct(trace, trace.events[3]), null);
eq('筛选 TOR 只留 TOR', filterIncidentEvents(trace.events, 'tor').length, 1);
eq('筛选全部返回全部', filterIncidentEvents(trace.events, 'all').length, 4);
eq('非法筛选返回全部', filterIncidentEvents(trace.events, 'nope').length, 4);
var trace2 = normalizeIncidentTrace({
  incident: { type: 'collision', at_s: 9 },
  events: [{ type: 'l3_collision', t_s: 9 }],
  verdicts: [], timing_samples: [{ t: 0 }, { t: 10 }],
  summary: { has_incident: true, status: 'fail' },
});
ok('同类型不同时刻签名不同（收起后新事故能再弹）',
  trace.signature !== trace2.signature);
var single = normalizeIncidentTrace({
  incident: null, events: [{ type: 'l3_mrm', t_s: 4 }],
  verdicts: [], timing_samples: [], summary: {},
});
ok('单点事件轴有宽度', single.span >= 1);
ok('单点事件标记在轴内且不钉缘（R3 留白）', (function(){var pct=incidentEventPct(single, single.events[0]);return pct>0&&pct<100;})());
eq('轴刻度仿真秒口径', incidentAxisLabel(3.26), '3.3s');
eq('轴刻度脏值 --', incidentAxisLabel(null), '--');
// 真实口径：tor t_s 绝对仿真时钟 vs 样本相对秒，轴不许被拉爆
var absTrace = normalizeIncidentTrace({
  incident: null,
  events: [{ type: 'l3_tor', t_s: 588444.9, state: 'DRIVER_TAKEOVER' },
           { type: 'l3_mrm', t_s: 588447.9 }],
  verdicts: [], timing_samples: [{ t: 0 }, { t: 8.15 }],
  summary: { has_incident: false, status: 'pass' },
});
eq('样本+绝对事件判 mixed', absTrace.timeBase, 'mixed');
ok('绝对时钟轴只按事件窗口', absTrace.span < 60);
eq('绝对时钟事件显示相对首事件', incidentEventTimeLabel(absTrace, absTrace.events[1]), '+3.0s（仿真时钟）');
ok('绝对时钟标记落在轴内中部', incidentEventPct(absTrace, absTrace.events[0]) > 10 &&
  incidentEventPct(absTrace, absTrace.events[0]) < 90);
eq('相对口径事件显示原秒数', incidentEventTimeLabel(trace, trace.events[0]), '3.0s');

// ── F1-C7 车道诊断 ──
var laneOk = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.8, lane_width: 3.5, n_lanes: 2 },
  laneMatch: { ok: true, x: 50, road_id: 1, lane_id: -1, offset: 0.05 },
  perceivedLanes: { boundaries: [{}, {}] },
  roadNetwork: { lane_data: { a: 1 }, edges: [{ lanes: 2 }] },
  freshness: 'live', carHalfWidthM: 0.9,
});
eq('居中正常结论', laneOk.verdict, '居中正常');
eq('格网来源人话', laneOk.rows.lattice, '地图车道线 · 2 车道');
var laneStale = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.8, lane_width: 3.5 },
  laneMatch: { ok: true, x: 50, road_id: 1, lane_id: -1, offset: 0.05 },
  perceivedLanes: { boundaries: [{}] }, roadNetwork: {}, freshness: 'stale',
});
ok('陈旧时居中结论带最后已知', laneStale.verdict.startsWith('最后已知'));
ok('陈旧时正常结论不报绿 tone', laneStale.tone !== 'ok');
var laneNoLm = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.75, lane_width: 3.5 },
  laneMatch: null, perceivedLanes: { boundaries: [{}] },
  roadNetwork: {}, freshness: 'live',
});
ok('无权威定位不报居中正常', laneNoLm.verdict.includes('数据不足'));
var laneNull = evaluateLaneDiag({
  planningDebug: { target_lane_offset: null, ego_d: null },
  laneMatch: { ok: true, x: null, offset: null },
  perceivedLanes: null, roadNetwork: {}, freshness: 'live',
});
eq('null 目标偏移显示 -- 不洗 0', laneNull.rows.ref, '--');
eq('null 定位 x 判无解', laneNull.rows.match, '无解');
var lanePress = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.75, lane_width: 3.5 },
  laneMatch: { ok: true, x: 1, road_id: 1, lane_id: -1, offset: 1.2 },
  perceivedLanes: { boundaries: [{}] }, roadNetwork: {}, freshness: 'live',
});
ok('压线判 bad', lanePress.tone === 'bad' && lanePress.verdict.includes('压车道线'));
var laneWait = evaluateLaneDiag({ freshness: 'live' });
eq('全无数据等待', laneWait.verdict, '等待数据…');

// ── F1-C7 接管 HUD 与准入 ──
var gameOk = evaluateGameHud({
  scene: {
    ego: { speed: 5, heading: 0, vx: 5, vy: 0, lateral_offset: 1.75 },
    road_network: { edges: [{ lane_width: 3.5 }] },
    trajectory_path: [[0, 0, 5], [3, 0, 5], [6, 0, 0], null, [9, 0, -1]],
  },
  activeTrajCount: 2, freshness: 'live',
});
eq('接管速度真值 km/h 口径', gameOk.speedText, '18 km/h · 5.0 m/s');
eq('轨迹点只数真坐标', gameOk.trajPointsText, '4 / 2');
eq('轨迹挡位计数', gameOk.trajGearsText, '2 / 1 / 1');
ok('live 告警绿', gameOk.alertTone === 'ok');
var gameNoEgo = evaluateGameHud({ scene: {}, freshness: 'live' });
eq('无遥测速度 --', gameNoEgo.speedText, '--');
ok('无遥测不报绿告警', gameNoEgo.alertTone === 'warn' &&
  gameNoEgo.alert.includes('无自车遥测'));
var gameStale = evaluateGameHud({
  scene: { ego: { speed: 0, heading: 0, vx: 0, vy: 0 } }, freshness: 'stale',
});
ok('陈旧接管告警带最后已知不报绿', gameStale.alertTone === 'warn' &&
  gameStale.alert.includes('最后已知'));
ok('live 且场景就绪可接管', gameEntryGate({ sceneReady: true, freshness: 'live' }).ok);
ok('陈旧不许接管', !gameEntryGate({ sceneReady: true, freshness: 'stale' }).ok);
ok('演示不许接管', !gameEntryGate({ sceneReady: true, freshness: 'demo' }).ok);
ok('断连不许接管', !gameEntryGate({ sceneReady: true, freshness: 'disconnected' }).ok);
ok('场景未就绪不许接管', !gameEntryGate({ sceneReady: false, freshness: 'live' }).ok);
ok('失焦释放接管', shouldReleaseGameOn('blur'));
ok('切页释放接管', shouldReleaseGameOn('visibilityhidden'));
ok('关页释放接管', shouldReleaseGameOn('pagehide'));
ok('普通事件不释放', !shouldReleaseGameOn('click'));

// ── 键盘路由：单键单动作 ──
function key(k, extra) {
  return resolveShortcut(Object.assign({ key: k }, extra || {}));
}
eq('T 只切红绿灯（双触发修复）', key('t'), 'toggle-traffic');
eq('Shift+T 折叠 HMI', key('T', { shiftKey: true }), 'toggle-hmi');
eq('非接管 L 切标签', key('l'), 'toggle-labels');
eq('接管 L 切近光', key('l', { gameMode: true }), 'game-light-low');
eq('接管 Q 左转灯', key('q', { gameMode: true }), 'game-light-left');
eq('非接管 Q 无动作', key('q'), null);
eq('接管 R 切挡位', key('r', { gameMode: true }), 'game-gear');
eq('非接管 R 拓扑复位', key('r'), 'topo-reset');
eq('F 独占整页', key('f'), 'toggle-fullpage');
eq('Shift+F 浏览器全屏', key('F', { shiftKey: true }), 'browser-fullscreen');
eq('接管 W 驾驶', key('w', { gameMode: true }), 'game-drive');
eq('非接管 W 无动作', key('w'), null);
eq('接管空格急刹', key(' ', { gameMode: true }), 'game-drive');
eq('1 尾随（既有映射）', key('1'), 'camera:chase');
eq('3 第一人称（既有映射）', key('3'), 'camera:driver');
eq('6 自由（既有映射）', key('6'), 'camera:orbit');
eq('7 BEV（新增）', key('7'), 'camera:bev');
eq('Ctrl+R 放行浏览器', key('r', { ctrlKey: true }), null);
eq('输入框内 T 放行打字', key('t', { targetTag: 'INPUT' }), null);
eq('下拉框内方向键放行', key('ArrowDown', { targetTag: 'SELECT', gameMode: true }), null);
eq('contentEditable 内 K 放行', key('k', { isContentEditable: true }), null);
eq('Esc 单一动作', key('Escape'), 'escape');
// 全键扫描：任一键在任一模式下至多一个动作（路由函数本身保证，
// 这里锁住映射表不回退成多义：同一输入两次调用结果一致且非数组）
var allKeys = 'abcdefghijklmnopqrstuvwxyz1234567 '.split('');
var deterministic = allKeys.every(function (k) {
  var a = key(k, { gameMode: true }), b = key(k, { gameMode: true });
  return a === b && (a === null || typeof a === 'string');
});
ok('全键路由确定性单动作', deterministic);

// ══ R2 必须改回归 ══
// F1-C2 保存档恢复不越保护线 + 环境竞态序号
eq('软件渲染保存 high 不恢复', perfTierRestoreDecision('high',
  { softwareRenderer: true, currentTier: 'low' }).tier, null);
ok('软件渲染恢复文案说清保护', perfTierRestoreDecision('high',
  { softwareRenderer: true, currentTier: 'low' }).text.includes('帧率保护'));
eq('软件渲染保存 low 可恢复', perfTierRestoreDecision('low',
  { softwareRenderer: true, currentTier: 'low' }).tier, 'low');
eq('普通恢复保存档', perfTierRestoreDecision('high',
  { softwareRenderer: false, currentTier: 'medium' }).tier, 'high');
ok('恢复文案明示保护仍开启', perfTierRestoreDecision('high',
  { softwareRenderer: false }).text.includes('自动降档保护仍开启'));
var guard = createSeqGuard();
var seq1 = guard.next(); var seq2 = guard.next();
ok('过期环境响应被序号守卫拒绝', !guard.isCurrent(seq1) && guard.isCurrent(seq2));

// F1-C5 读回三路径 + label 未知 + 实体类别
eq('无 visApp 图层未知不默认开', readbackLayerState(null, 'buildings').known, false);
eq('半残 visApp 无 getter 未知', readbackLayerState({ setLayerVisibility: function () {} }, 'buildings').known, false);
eq('getter 抛错未知', readbackLayerState({ getLayerVisibility: function () { throw new Error('x'); } }, 'buildings').known, false);
eq('getter 返回 undefined 未知不洗开', readbackLayerState({ getLayerVisibility: function () { return undefined; } }, 'buildings').known, false);
eq('getter 真布尔读回', readbackLayerState({ getLayerVisibility: function () { return false; } }, 'buildings').on, false);
eq('无 director 感知源未知不默认 Diff', readbackPerceptionState(null).known, false);
eq('感知源非法读回未知', readbackPerceptionState({ getPerceptionMode: function () { return 'raw'; } }).known, false);
eq('感知源真读回', readbackPerceptionState({ getPerceptionMode: function () { return 'gt'; } }).mode, 'gt');
ok('label undefined 带校验中', minimapLabelText(undefined).includes('校验中'));
ok('label 非法带校验中', minimapLabelText('bogus').includes('校验中'));
ok('label 范围口径横纵分开', minimapLabelText('live').includes('纵±120') &&
  minimapLabelText('live').includes('横±165'));
ok('label setRange 更新', minimapLabelText('live', 60).includes('纵±60'));
eq('car 是车辆点', minimapEntityKind('car'), 'vehicle');
eq('suv 是车辆点', minimapEntityKind('suv'), 'vehicle');
eq('truck 是车辆点', minimapEntityKind('truck'), 'vehicle');
eq('pedestrian 行人点', minimapEntityKind('pedestrian'), 'pedestrian');

// F1-C6 混钟绕过原载荷：departure 相对 + TOR 绝对 + incident.at_s 相对
var mixed = normalizeIncidentTrace({
  incident: { type: 'l3_tor', at_s: 6 },
  events: [
    { type: 'road_departure', t_s: 5 },
    { type: 'l3_tor', t_s: 588444.9, state: 'DRIVER_TAKEOVER' },
  ],
  verdicts: [], timing_samples: [{ t: 0 }, { t: 8.15 }],
  summary: { has_incident: true, status: 'fail' },
});
eq('混钟判 mixed', mixed.timeBase, 'mixed');
ok('混钟轴不拉爆', mixed.span < 60);
ok('混钟两标记都落轴内', mixed.events.every(function (e) {
  var pct = incidentEventPct(mixed, e); return pct >= 0 && pct <= 100;
}));
eq('混钟相对事件标签原秒', incidentEventTimeLabel(mixed, mixed.events[0]), '5.0s');
ok('混钟绝对事件标签带口径', incidentEventTimeLabel(mixed, mixed.events[1]).includes('仿真时钟'));
// 无样本绝对时钟
var noSample = normalizeIncidentTrace({
  incident: null,
  events: [{ type: 'l3_tor', t_s: 588444.9 }, { type: 'l3_mrm', t_s: 588447.9 }],
  verdicts: [], timing_samples: [], summary: {},
});
eq('无样本绝对时钟识别', noSample.timeBase, 'absolute');
eq('无样本轴左标签 +0.0s 不出现 +-', incidentAxisLabels(noSample).left, '+0.0s');
ok('无样本标记落轴内', noSample.events.every(function (e) {
  var pct = incidentEventPct(noSample, e); return pct > 0 && pct < 100;
}));
// 阈值带内：样本 0-8，事件 2000/3600
var band = normalizeIncidentTrace({
  incident: null,
  events: [{ type: 'l3_tor', t_s: 2000 }, { type: 'l3_mrm', t_s: 3600 }],
  verdicts: [], timing_samples: [{ t: 0 }, { t: 8 }], summary: {},
});
ok('阈值带事件不挤右缘', incidentEventPct(band, band.events[0]) < 50 &&
  incidentEventPct(band, band.events[1]) > 50);
eq('轴三段相对口径', incidentAxisLabels(trace).mid, '仿真时间');
ok('轴左标签无 +-', !incidentAxisLabels(absTrace).left.includes('+-'));
// fail 无 events 可见 + incident:{} 不算事故
ok('fail 判词无 events 仍有内容', normalizeIncidentTrace({
  incident: null, events: [], verdicts: ['❌ 盲开'],
  timing_samples: [], summary: { status: 'fail' },
}).hasContent);
ok('incident 空对象不算事故', !normalizeIncidentTrace({
  incident: {}, events: [], verdicts: [], timing_samples: [], summary: {},
}).hasContent);
// 分类词界 + 主事件取最严重 + key 唯一
eq('monitor 不误判 TOR', incidentCategory('monitor_heartbeat'), 'other');
eq('restore 不误判 TOR', incidentCategory('restore_done'), 'other');
eq('torque 不误判 TOR', incidentCategory('torque_limit'), 'other');
eq('l3_tor 判 TOR', incidentCategory('l3_tor'), 'tor');
eq('主事件取最严重非最早', trace.primaryEvent.category, 'collision');
var dupKeys = normalizeIncidentTrace({
  incident: null,
  events: [{ type: 'l3_tor', t_s: 3 }, { type: 'l3_tor', t_s: 3 }],
  verdicts: [], timing_samples: [], summary: {},
});
ok('同 type 同时刻 key 唯一', dupKeys.events[0].key !== dupKeys.events[1].key);

// F1-C7 车道静默默认 + 两 HUD 统一
var laneDefaultGeo = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.75 },
  laneMatch: { ok: true, x: 1, offset: 0.05 },
  perceivedLanes: { boundaries: [{}] }, roadNetwork: {}, freshness: 'live',
});
ok('默认几何不报居中正常绿', laneDefaultGeo.tone === 'warn' &&
  laneDefaultGeo.verdict.includes('证据不足'));
ok('默认几何明示估算', laneDefaultGeo.rows.lattice.includes('默认 3.5m'));
var laneStrFalse = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.75, lane_width: 3.5 },
  laneMatch: { ok: 'false', x: 1, offset: 0.05 },
  perceivedLanes: { boundaries: [{}] }, roadNetwork: {}, freshness: 'live',
  carHalfWidthM: 0.9,
});
ok('lm.ok 字符串 false 不算 ok', laneStrFalse.verdict.includes('数据不足'));
var laneNoOffset = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.75, lane_width: 3.5 },
  laneMatch: { ok: true, x: 1, offset: null },
  perceivedLanes: { boundaries: [{}] }, roadNetwork: {}, freshness: 'live',
  carHalfWidthM: 0.9,
});
ok('offset 缺失不报居中', laneNoOffset.verdict.includes('定位偏移缺失'));
var laneNoPerc = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.75, lane_width: 3.5 },
  laneMatch: { ok: true, x: 1, offset: 0.05 },
  perceivedLanes: { boundaries: [] }, roadNetwork: {}, freshness: 'live',
  carHalfWidthM: 0.9,
});
eq('感知无数据不报绿', laneNoPerc.tone, 'warn');
ok('freshness 非法带校验中限定', evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.75, lane_width: 3.5 },
  laneMatch: { ok: true, x: 1, offset: 0.05 },
  perceivedLanes: { boundaries: [{}] }, roadNetwork: {}, freshness: 'bogus',
  carHalfWidthM: 0.9,
}).verdict.startsWith('校验中'));
// 几何估算会报偏离、权威诊断居中 → 以诊断为准不打架
var gameUnified = evaluateGameHud({
  scene: {
    ego: { speed: 5, heading: 0, vx: 5, vy: 0, lateral_offset: 3.4 },
    road_network: { edges: [{ lane_width: 3.5 }] }, trajectory_path: [],
  },
  freshness: 'live', laneDiag: laneOk,
});
ok('两 HUD 统一不打架', gameUnified.alertTone === 'ok');
var gameDiagBad = evaluateGameHud({
  scene: {
    ego: { speed: 5, heading: 0, vx: 5, vy: 0, lateral_offset: 1.75 },
    road_network: { edges: [{ lane_width: 3.5 }] }, trajectory_path: [],
  },
  freshness: 'live', laneDiag: lanePress,
});
ok('诊断压线接管 HUD 同步告警', gameDiagBad.alertTone === 'bad' &&
  gameDiagBad.alert.includes('压车道线'));
// 接管期键盘域 + select Esc
eq('接管中相机键限制', key('1', { gameMode: true }), 'game-blocked');
eq('接管中 F 限制', key('f', { gameMode: true }), 'game-blocked');
eq('接管中 T 限制', key('t', { gameMode: true }), 'game-blocked');
eq('select 聚焦 Esc 可达', key('Escape', { targetTag: 'SELECT' }), 'escape');


// ── DOM 同步行为层（fake document 桩）──
function fakeEl(dataset) {
  var classes = new Set();
  return {
    dataset: dataset || {}, attrs: {}, title: '', value: '',
    classList: {
      toggle: function (c, on) { on ? classes.add(c) : classes.delete(c); },
      contains: function (c) { return classes.has(c); },
    },
    setAttribute: function (k, v) { this.attrs[k] = v; },
    removeAttribute: function (k) { delete this.attrs[k]; },
  };
}
var camBtns = ['chase', 'bev'].map(function (m) { return fakeEl({ cam: m }); });
var viewBtns = ['3d', 'bev'].map(function (m) { return fakeEl({ view: m }); });
var layerEls = {};
['predictions', 'perception', 'corridor', 'buildings'].forEach(function (l) {
  layerEls['layer-btn-' + l] = fakeEl();
});
['gt', 'perception', 'diff'].forEach(function (m) {
  layerEls['perc-mode-' + m] = fakeEl();
});
var perfSel = fakeEl();
var fakeDoc = {
  querySelectorAll: function (sel) {
    return sel.indexOf('data-view') >= 0 ? viewBtns : camBtns;
  },
  getElementById: function (id) {
    return id === 'perf-tier-select' ? perfSel : (layerEls[id] || null);
  },
};
applyCameraButtons(fakeDoc, null);
ok('相机未知不预亮任何按钮', camBtns.every(function (b) {
  return !b.classList.contains('active') && b.attrs['aria-pressed'] === 'false';
}));
applyCameraButtons(fakeDoc, 'bev');
ok('BEV 相机与视图分段同步亮', camBtns[1].classList.contains('active') &&
  viewBtns[1].classList.contains('active') && !camBtns[0].classList.contains('active'));
applyCameraButtons(fakeDoc, cameraForSceneView('3d', 'top'));
ok('切回 3D 恢复进 BEV 前相机（top 不在桩内则全灭）',
  !camBtns[1].classList.contains('active') && viewBtns[0].classList.contains('active'));
applyLayerButtons(fakeDoc, null);
ok('无 visApp 图层全未知不亮', layerEls['layer-btn-buildings'].classList.contains('unknown') &&
  !layerEls['layer-btn-buildings'].classList.contains('active'));
ok('无 visApp Diff 不预亮', !layerEls['perc-mode-diff'].classList.contains('active') &&
  layerEls['perc-mode-diff'].attrs['aria-checked'] === 'false');
applyLayerButtons(fakeDoc, {
  getLayerVisibility: function (k) { return k !== 'buildings'; },
  getPerceptionMode: function () { return 'gt'; },
});
ok('读回建筑关/GT 亮', !layerEls['layer-btn-buildings'].classList.contains('active') &&
  layerEls['layer-btn-predictions'].classList.contains('active') &&
  layerEls['perc-mode-gt'].classList.contains('active'));
var badge = syncPerfSelect(fakeDoc, 'ultra', 'phm');
eq('画质事件同步下拉', perfSel.value, 'ultra');
ok('自动降档徽标 warn', badge.tone === 'warn' && badge.text.includes('自动降'));
eq('非法档不动下拉', syncPerfSelect(fakeDoc, 'bogus', 'manual'), null);
eq('非法档后下拉保持', perfSel.value, 'ultra');


// ── DOM 契约：aria 与状态同步落点 ──
ok('HTML 相机按钮带 aria-pressed', html.includes('data-cam="bev"') &&
  /data-cam="chase"[^>]*aria-pressed="true"/.test(html));
ok('HTML 画质含 ultra 兜底档', html.includes('value="ultra"'));
ok('HTML 图层按钮初始未知态不预亮', /id="layer-btn-predictions"[^>]*aria-pressed="false"[^>]*aria-disabled="true"/.test(html));
ok('HTML 感知源 radio 初始未知不预亮 Diff', /id="perc-mode-diff"[^>]*role="radio"[^>]*aria-checked="false"/.test(html) &&
  html.includes('role="radiogroup"'));
ok('HTML 事故筛选与轴刻度落点', html.includes('id="incident-filters"') &&
  html.includes('id="incident-axis"'));
ok('HTML 工具栏状态行 aria-live', html.includes('id="scene-view-status"'));
ok('app.js 相机切换单处同步', appJs.includes('function applyCameraMode'));
ok('app.js 不再有 T 双触发旧处理器', !appJs.includes("toggleHmiCard(); }\n  if (e.key === 'Escape')") ||
  appJs.includes('resolveShortcut'));
ok('CSS 焦点可见', css.includes(':focus-visible'));
ok('CSS 小地图避让图层条', /#minimap-pip\{[^}]*top:54px/.test(css));
ok('CSS 图层条可换行不溢出', /#vis-layer-bar\{[^}]*flex-wrap:wrap/.test(css));

// ── R3：环境读回对账 ──
var envNight = normalizeEnvironment('night', 'clear');
ok('读回一致才确认生效', envReadbackDecision(envNight,
  { lighting: 'night', weather: 'clear' }).confirmed);
ok('读回嵌套一致确认', envReadbackDecision(envNight,
  { environment: { lighting: 'night', weather: 'clear' } }).confirmed);
ok('读回不一致降级未确认', !envReadbackDecision(envNight,
  { lighting: 'day', weather: 'clear' }).confirmed &&
  envReadbackDecision(envNight, { lighting: 'day', weather: 'clear' })
    .text.includes('已提交，未确认生效'));
ok('读回缺失降级未确认', !envReadbackDecision(envNight, null).confirmed);
ok('app.js 环境走读回对账', appJs.includes('envReadbackDecision'));

// ── R3：感知源 radio 方向键 + roving tabindex ──
eq('radio 右键 gt→perception', nextPerceptionMode('gt', 'ArrowRight'), 'perception');
eq('radio 右键 diff 循环回 gt', nextPerceptionMode('diff', 'ArrowRight'), 'gt');
eq('radio 左键 gt 循环到 diff', nextPerceptionMode('gt', 'ArrowLeft'), 'diff');
eq('radio Home 首个', nextPerceptionMode('diff', 'Home'), 'gt');
eq('radio End 末个', nextPerceptionMode('gt', 'End'), 'diff');
eq('radio 非方向键 null', nextPerceptionMode('gt', 'x'), null);
eq('焦点 radio 右键路由', resolveShortcut(
  { key: 'ArrowRight', targetTag: 'BUTTON', targetId: 'perc-mode-gt' }),
  'perc-radio:ArrowRight');
eq('接管中 radio 方向键是驾驶键', resolveShortcut(
  { key: 'ArrowRight', targetTag: 'BUTTON', targetId: 'perc-mode-gt',
    gameMode: true }), 'game-drive');
applyLayerButtons(fakeDoc, {
  getLayerVisibility: function () { return true; },
  getPerceptionMode: function () { return 'perception'; },
});
eq('roving 选中项 tabindex 0', layerEls['perc-mode-perception'].tabIndex, 0);
eq('roving 非选中 tabindex -1', layerEls['perc-mode-gt'].tabIndex, -1);
applyLayerButtons(fakeDoc, null);
eq('roving 未知首个可达', layerEls['perc-mode-gt'].tabIndex, 0);
ok('HTML radio 初始 roving', html.includes('id="perc-mode-gt"') &&
  /id="perc-mode-gt"[^>]*tabindex="0"/.test(html) &&
  /id="perc-mode-diff"[^>]*tabindex="-1"/.test(html));

// ── R3：小地图图例色单一真相源 + unknown 可见样式 ──
eq('图例自车色', MINIMAP_COLORS.ego, '#3fb950');
eq('图例车辆色', MINIMAP_COLORS.vehicle, '#f7a825');
eq('图例行人色', MINIMAP_COLORS.pedestrian, '#bc8cff');
ok('CSS unknown 未就绪后缀可见', css.includes(".vis-layer-btn.unknown::after") &&
  css.includes('未就绪'));
ok('CSS 小地图标签实底 pill', /#minimap-label\{background:color-mix\(in srgb,var\(--minimap-bg\) 88%/.test(css));  // 合并波：rgba(8,12,20) 入 token
ok('CSS 900 独占工具栏避退出钮', css.includes('top:54px;max-height:38vh'));

// ── R3：事故混合轴断裂 + pct 断言 + 阈值边界 ──
var mixed = normalizeIncidentTrace({
  events: [
    { type: 'road_departure', t_s: 5.0 },
    { type: 'l3_tor', t_s: 588444.9, reason: 'ODD exit' },
  ],
  timing_samples: [{ t: 0 }, { t: 8.15 }],
  summary: { has_incident: true },
});
eq('混钟 timeBase mixed', mixed.timeBase, 'mixed');
ok('混钟有断轴标记', !!mixed.axisBreak &&
  mixed.axisBreak.pct > 0 && mixed.axisBreak.pct < 100);
var mixedPcts = mixed.events.map(function (e) {
  return incidentEventPct(mixed, e);
});
ok('混钟相对事件在断轴左侧', mixedPcts[0] < mixed.axisBreak.pct);
ok('混钟绝对事件在断轴右侧且落轴内',
  mixedPcts[1] > mixed.axisBreak.pct && mixedPcts[1] <= 100);
eq('混钟单绝对事件相对首事件 +0.0s',
  incidentEventTimeLabel(mixed, mixed.events[1]), '+0.0s（仿真时钟）');
ok('混钟轴文案含断轴语义', incidentAxisLabels(mixed).mid.includes('‖') &&
  incidentAxisLabels(mixed).right.includes('仿真时钟 +0.0s'));
var mixedSingle = normalizeIncidentTrace({
  events: [{ type: 'l3_tor', t_s: 588444.9 }],
  timing_samples: [{ t: 0 }, { t: 8.15 }],
  summary: { has_incident: true },
});
var singlePct = incidentEventPct(mixedSingle, mixedSingle.events[0]);
ok('单事件 +0.0s 落点有断轴解释（断轴在其左）',
  !!mixedSingle.axisBreak && mixedSingle.axisBreak.pct < singlePct);
eq('阈值边界 sampleMax+300 仍相对', normalizeIncidentTrace({
  events: [{ type: 'tor', t_s: 308.15 }],
  timing_samples: [{ t: 0 }, { t: 8.15 }],
}).events[0].clock, 'relative');
eq('阈值边界 sampleMax+300.01 判绝对', normalizeIncidentTrace({
  events: [{ type: 'tor', t_s: 308.16 }],
  timing_samples: [{ t: 0 }, { t: 8.15 }],
}).events[0].clock, 'absolute');
eq('无样本 86400 仍相对', normalizeIncidentTrace({
  events: [{ type: 'tor', t_s: 86400 }], timing_samples: [],
}).timeBase, 'relative');
eq('无样本 86400.01 判绝对', normalizeIncidentTrace({
  events: [{ type: 'tor', t_s: 86400.01 }], timing_samples: [],
}).timeBase, 'absolute');
var relSingle = normalizeIncidentTrace({
  events: [{ type: 'tor', t_s: 5 }], timing_samples: [],
});
var relPct = incidentEventPct(relSingle, relSingle.events[0]);
ok('无样本单相对事件不钉左缘', relPct > 10 && relPct < 90);
ok('app.js 渲染断轴标记', appJs.includes('incident-axis-break'));

// ── R3：控制链路时间门 + 释放重试退避 ──
eq('链路快失败 5 包未满 1s 不误报', gameLinkDecision(5, 100), 'ok');
eq('链路 5 包满 1s 告警', gameLinkDecision(5, 1000), 'warn');
eq('链路 2 包挂 3s 告警', gameLinkDecision(2, 3000), 'warn');
eq('链路 5 包满 10s 释放', gameLinkDecision(5, 10000), 'release');
eq('链路 50 包立即释放', gameLinkDecision(50, 100), 'release');
eq('链路正常 ok', gameLinkDecision(0, 0), 'ok');
eq('重试退避首档 1s', releaseRetryDelayMs(0), 1000);
eq('重试退避末档 15s', releaseRetryDelayMs(4), 15000);
eq('重试 5 次后停自动', releaseRetryDelayMs(5), null);
ok('app.js 释放失败重试接线', appJs.includes('_scheduleReleaseRetry') &&
  appJs.includes('重试释放接管'));

// ── R3：接管键盘域 Enter 不绕过 ──
eq('接管中聚焦相机钮 Enter 限制', resolveShortcut(
  { key: 'Enter', targetTag: 'BUTTON', targetId: 'cam-bev', gameMode: true }),
  'game-blocked');
eq('接管中退出钮 Enter 放行', resolveShortcut(
  { key: 'Enter', targetTag: 'BUTTON', targetId: 'game-toggle',
    gameMode: true }), null);
eq('非接管 Enter 不拦截', resolveShortcut(
  { key: 'Enter', targetTag: 'BUTTON', targetId: 'cam-bev' }), null);


// ── R4：混钟残洞（无样本相对+绝对同现 / 窗下离群 / 断层）──
var noSampleMixed = normalizeIncidentTrace({
  events: [
    { type: 'road_departure', t_s: 5.0 },
    { type: 'l3_tor', t_s: 588444.9, state: 'DRIVER_TAKEOVER' },
  ],
  timing_samples: [], summary: { has_incident: true },
});
eq('R4 无样本混钟判 mixed 不拉爆', noSampleMixed.timeBase, 'mixed');
ok('R4 无样本混钟轴宽收敛', noSampleMixed.span < 60);
var nsmPcts = noSampleMixed.events.map(function (e) {
  return incidentEventPct(noSampleMixed, e);
});
ok('R4 无样本混钟相对标记不挤左缘且在断轴左',
  nsmPcts[0] > 1 && nsmPcts[0] < noSampleMixed.axisBreak.pct);
ok('R4 无样本混钟绝对标记在断轴右落轴内',
  nsmPcts[1] > noSampleMixed.axisBreak.pct && nsmPcts[1] <= 100);
eq('R4 无样本混钟相对标签原秒',
  incidentEventTimeLabel(noSampleMixed, noSampleMixed.events[0]), '5.0s');
eq('R4 无样本混钟绝对标签相对首事件',
  incidentEventTimeLabel(noSampleMixed, noSampleMixed.events[1]),
  '+0.0s（仿真时钟）');
ok('R4 无样本混钟轴文案断轴语义',
  incidentAxisLabels(noSampleMixed).mid.includes('‖'));
var gapMixed = normalizeIncidentTrace({
  events: [{ type: 'road_departure', t_s: 5 }, { type: 'l3_tor', t_s: 50000 }],
  timing_samples: [], summary: { has_incident: true },
});
eq('R4 无样本断层混钟判 mixed', gapMixed.timeBase, 'mixed');
ok('R4 无样本断层轴不拉爆', gapMixed.span < 60 &&
  gapMixed.events.every(function (e) {
    var pct = incidentEventPct(gapMixed, e);
    return pct > 0 && pct <= 100;
  }));
var belowWindow = normalizeIncidentTrace({
  events: [
    { type: 'l3_tor', t_s: -588444.9 },
    { type: 'road_departure', t_s: 5.0 },
  ],
  timing_samples: [{ t: 0 }, { t: 8.15 }], summary: { has_incident: true },
});
eq('R4 窗下离群判 mixed', belowWindow.timeBase, 'mixed');
ok('R4 窗下离群轴不拉爆', belowWindow.span < 60);
var bwPcts = belowWindow.events.map(function (e) {
  return incidentEventPct(belowWindow, e);
});
ok('R4 窗下离群两标记分居断轴两侧',
  bwPcts[1] < belowWindow.axisBreak.pct &&
  bwPcts[0] > belowWindow.axisBreak.pct && bwPcts[0] <= 100);
var negMixed = normalizeIncidentTrace({
  events: [{ type: 'l3_tor', t_s: -90000 }, { type: 'road_departure', t_s: 5 }],
  timing_samples: [], summary: { has_incident: true },
});
eq('R4 无样本负时钟混钟判 mixed', negMixed.timeBase, 'mixed');
ok('R4 无样本负时钟轴不拉爆', negMixed.span < 60);
eq('R4 absolute 无 displaySec 不假定位右缘',
  incidentEventPct(noSampleMixed,
    { tSec: 588444.9, displaySec: null, clock: 'absolute' }), null);
// ── R4：小地图标签换行 / 车道面板避 HUD 几何契约 ──
ok('R4 CSS 小地图标签换行不截断后缀',
  /#minimap-label\{white-space:normal;overflow:visible/.test(css));
ok('R4 CSS 车道诊断打开场景增高',
  css.includes('#scene3d:has(> #lane-diag-hud.active){min-height:472px}'));
ok('R4 CSS 小窗车道场景增高 420 入镜',
  css.includes('#scene3d:has(> #lane-diag-hud.active){min-height:420px}'));
ok('R4 CSS 接管+诊断同开面板右移避 game HUD',
  css.includes('#game-hud.active ~ #lane-diag-hud{left:364px}'));


// ── R4b：判词人话 + unknown 图层条单行 + 轴注提亮 + 环境读回超时 ──
eq('R4 判词去符号前缀人话', incidentVerdictText('❌ TOR 接管请求已触发'),
  'TOR 接管请求已触发');
eq('R4 判词去对勾前缀', incidentVerdictText('✅ 巡航中'), '巡航中');
eq('R4 判词非字符串空', incidentVerdictText(null), '');
ok('R4 CSS unknown 图层钮紧凑单行',
  css.includes('.vis-layer-btn.unknown{font-size:10px;padding:2px 6px'));
ok('R4 CSS 事故轴注提亮放大',
  css.includes('#incident-axis{font-size:10.5px;color:var(--text)'));  // 合并波：裸色映射 shell token
ok('R4 环境读回 GET 3s 超时接线（R7 同机制）',
  appJs.includes('ENV_READBACK_TIMEOUT_MS'));
ok('R4 app 表头判词走人话判读',
  appJs.includes('incidentVerdictText(model.primaryVerdict)'));


ok('R4 body 初始 freshness unknown 不缺席',
  html.includes('<body data-freshness="unknown"'));
ok('R4 连接首帧前渲染 unknown',
  appJs.includes('if (!_freshnessResult) _renderFreshness(_freshness.tick(performance.now()));'));
ok('R4 CSS unknown 图层条加宽单行',
  css.includes('#vis-layer-bar:has(.vis-layer-btn.unknown){max-width:min(920px'));


ok('R5 CSS 车道卡片不 shrink 全高',
  css.includes('#scene3d-card:has(#lane-diag-hud.active){flex:0 0 auto;min-height:560px}'));


// ── R6：C6 混钟三形态（R5 工程席原载荷）+ 同族变体 ──
// 形态一：samples[0,8] + road_departure@400 + l3_tor@588444.9。
// 旧版 400 与 588444 同组 absolute：span 635098、断轴 0%、
// 标记 0/92.6%、右端 +588044.9、出路沿标 +0.0s 仿真时钟。
var r6Form1 = normalizeIncidentTrace({
  events: [
    { type: 'road_departure', t_s: 400 },
    { type: 'l3_tor', t_s: 588444.9 },
  ],
  timing_samples: [{ t: 0 }, { t: 8 }],
  summary: { has_incident: true },
});
eq('R6 形态一判 mixed', r6Form1.timeBase, 'mixed');
ok('R6 形态一轴宽收敛不拉爆', r6Form1.span < 60);
eq('R6 形态一 absolute 分两段', r6Form1.absSegmentCount, 2);
eq('R6 形态一两断轴', r6Form1.axisBreaks.length, 2);
ok('R6 形态一断轴不在 0% 且递增',
  r6Form1.axisBreaks[0].pct > 1 &&
  r6Form1.axisBreaks[1].pct > r6Form1.axisBreaks[0].pct &&
  r6Form1.axisBreaks[1].pct < 100);
var r6Form1Pcts = r6Form1.events.map(function (e) {
  return incidentEventPct(r6Form1, e);
});
ok('R6 形态一两标记落轴内且分居末断轴两侧',
  r6Form1Pcts[0] > r6Form1.axisBreaks[0].pct &&
  r6Form1Pcts[0] < r6Form1.axisBreaks[1].pct &&
  r6Form1Pcts[1] > r6Form1.axisBreaks[1].pct &&
  r6Form1Pcts[1] < 100);
eq('R6 形态一相对量级不改口径标 400.0s',
  incidentEventTimeLabel(r6Form1, r6Form1.events[0]), '400.0s');
eq('R6 形态一绝对段标仿真时钟 +0.0s',
  incidentEventTimeLabel(r6Form1, r6Form1.events[1]), '+0.0s（仿真时钟）');
eq('R6 形态一轴右端不冒充整组跨度',
  incidentAxisLabels(r6Form1).right, '仿真时钟 +0.0s');
// 形态二：负绝对 + 相对 + 正绝对。旧版 span 1271049、断轴 0%。
var r6Form2 = normalizeIncidentTrace({
  events: [
    { type: 'l3_tor', t_s: -588444.9 },
    { type: 'road_departure', t_s: 5 },
    { type: 'l3_mrm', t_s: 588444.9 },
  ],
  timing_samples: [{ t: 0 }, { t: 8.15 }],
  summary: { has_incident: true },
});
eq('R6 形态二判 mixed', r6Form2.timeBase, 'mixed');
ok('R6 形态二轴宽收敛', r6Form2.span < 60);
eq('R6 形态二两段两断轴', r6Form2.axisBreaks.length, 2);
ok('R6 形态二断轴不在 0%',
  r6Form2.axisBreaks.every(function (b) { return b.pct > 1 && b.pct < 100; }));
var r6Form2Pcts = r6Form2.events.map(function (e) {
  return incidentEventPct(r6Form2, e);
});
ok('R6 形态二相对标记在首断轴左、两绝对标记在断轴右落轴内',
  r6Form2Pcts[1] < r6Form2.axisBreaks[0].pct &&
  r6Form2Pcts[0] > r6Form2.axisBreaks[0].pct &&
  r6Form2Pcts[2] > r6Form2.axisBreaks[1].pct &&
  r6Form2Pcts.every(function (pct) { return pct > 0 && pct < 100; }));
eq('R6 形态二正绝对标签相对本段段首不跨纪元',
  incidentEventTimeLabel(r6Form2, r6Form2.events[2]), '+0.0s（仿真时钟）');
// 形态三：无样本 4000+50000。旧版全 relative、span 53360。
var r6Form3 = normalizeIncidentTrace({
  events: [
    { type: 'road_departure', t_s: 4000 },
    { type: 'l3_tor', t_s: 50000 },
  ],
  timing_samples: [],
  summary: { has_incident: true },
});
eq('R6 形态三断层判 mixed 不全 relative', r6Form3.timeBase, 'mixed');
ok('R6 形态三轴宽收敛', r6Form3.span < 60);
eq('R6 形态三一断轴', r6Form3.axisBreaks.length, 1);
var r6Form3Pcts = r6Form3.events.map(function (e) {
  return incidentEventPct(r6Form3, e);
});
ok('R6 形态三两标记分居断轴两侧落轴内',
  r6Form3Pcts[0] > 0 && r6Form3Pcts[0] < r6Form3.axisBreaks[0].pct &&
  r6Form3Pcts[1] > r6Form3.axisBreaks[0].pct && r6Form3Pcts[1] < 100);
eq('R6 形态三首事件标相对秒 4000.0s',
  incidentEventTimeLabel(r6Form3, r6Form3.events[0]), '4000.0s');
// 同族变体：样本离群 / 相对负秒 / 多纪元
var r6Outlier = normalizeIncidentTrace({
  events: [
    { type: 'road_departure', t_s: 5 },
    { type: 'l3_tor', t_s: 588444.9 },
  ],
  timing_samples: [{ t: 0 }, { t: 4 }, { t: 8.15 }, { t: 588444.9 }],
  summary: { has_incident: true },
});
eq('R6 样本离群不进窗口判 mixed', r6Outlier.timeBase, 'mixed');
eq('R6 样本离群计数', r6Outlier.sampleOutlierCount, 1);
ok('R6 样本离群轴宽收敛', r6Outlier.span < 60);
var r6RelNeg = normalizeIncidentTrace({
  events: [
    { type: 'road_departure', t_s: -100 },
    { type: 'l3_tor', t_s: 588444.9 },
  ],
  timing_samples: [],
  summary: { has_incident: true },
});
ok('R6 相对负秒两标记不钳死左缘',
  r6RelNeg.events.every(function (e) {
    var pct = incidentEventPct(r6RelNeg, e);
    return pct > 1 && pct < 100;
  }));
eq('R6 相对负秒轴左端如实负秒', incidentAxisLabels(r6RelNeg).left, '-101.0s');
ok('R6 app 渲染多断轴', appJs.includes('model.axisBreaks'));

// ── R6：C5 小地图后缀整体换行 + stats 不遮挡 ──
eq('R6 小地图 stale 后缀独立', minimapLabelParts('stale').suffix, '最后已知');
eq('R6 小地图 live 无后缀', minimapLabelParts('live').suffix, '');
ok('R6 CSS 后缀 nowrap 提亮放大',
  css.includes('.minimap-label-suffix{white-space:nowrap;font-size:11px') &&
  css.includes('color:var(--minimap-stale-text)'));  // 合并波：#ffe08a 入 token 单源
ok('R6 CSS 标签 keep-all 不孤字断行',
  css.includes('#minimap-label{word-break:keep-all;overflow-wrap:normal'));
ok('R6 CSS 标签 z-index 抬过画布不被压暗',
  css.includes('font-size:10px;z-index:2'));
ok('R6 app/MinimapHUD 后缀 span 渲染',
  appJs.includes('minimap-label-suffix') &&
  minimapJs.includes('minimap-label-suffix'));
ok('R6 StatsView 不再 fixed 右上角浮层',
  !statsViewJs.includes('position: fixed') &&
  // 合并波：内联 pill 样式收敛到 style.css #stats-view（token），
  // StatsView 只管默认收起/setVisible，不再自带 cssText 裸色
  css.includes('#stats-view{display:inline-flex') &&
  statsViewJs.includes('setVisible'));
ok('R6 stats 挂状态行布局槽位',
  visMainJs.includes("querySelector('.scene-status-row')"));
ok('R6 CSS 横幅恒第二行避图层条',
  css.includes('body:not(.scene3d-fullpage) #scene3d-msg.freshness-banner{top:52px'));
ok('R6 CSS 1101-1280 车道+接管小地图下移',
  css.includes('@media (min-width:1101px) and (max-width:1280px)') &&
  css.includes('#minimap-pip{top:292px}'));
ok('R6 CSS 三开事故条纵向分配',
  css.includes('#incident-timeline.incident-open') &&
  appJs.includes("classList.add('incident-open')"));

// ── R6：C7 pagehide pending 一律 disable beacon + abort enable ──
ok('R6 pagehide 四态发 beacon 接线',
  appJs.includes('wasActive = gameMode || gameTogglePending || _gameReleaseFailed') &&
  appJs.includes('_sendGameDisableBeacon()'));
ok('R6 pagehide abort 在飞 enable',
  appJs.includes('_gameEnableCtrl.abort()') &&
  appJs.includes('if (enabled && ctrl) _gameEnableCtrl = ctrl'));
ok('R6 控制包带 generation 防旧 enable 后到',
  appJs.includes('generation: _gameGeneration') &&
  appJs.includes('_gameGeneration += 1'));

// ── R7：环境 POST 本体超时 + 同族 POST 机制 ──
eq('R7 环境 POST 超时与 GET 同级 3s', ENV_SUBMIT_TIMEOUT_MS, 3000);
eq('R7 环境读回超时 3s', ENV_READBACK_TIMEOUT_MS, 3000);
var envTimeout = envSubmitTimeoutDecision(envNight);
ok('R7 超时判读未确认不假成功', !envTimeout.confirmed &&
  envTimeout.text.includes('提交超时，未确认生效') &&
  !envTimeout.text.includes('已确认') &&
  !envTimeout.text.includes('提交后端中'));
ok('R7 app.js 环境 POST 接超时机制',
  appJs.includes('ENV_SUBMIT_TIMEOUT_MS') &&
  appJs.includes('envSubmitTimeoutDecision(env)'));
ok('R7 app.js 救援/释放 POST 接超时',
  /api\/game\/rescue'[\s\S]{0,80}3000/.test(appJs) &&
  appJs.includes("previousUrl + '/api/game/control'"));
{
  // 挂起 fetch（忽略 abort 信号、迟到才回）：超时先拒绝，迟到丢弃
  var lateResolve;
  var hanging = function () {
    return new Promise(function (res) { lateResolve = res; });
  };
  var outcome = 'pending';
  var p = fetchWithTimeout(hanging, '/api/environment',
    { method: 'POST' }, 30);
  p.then(function () { outcome = 'resolved'; },
         function (e) { outcome = e.name; });
  await new Promise(function (r) { setTimeout(r, 90); });
  eq('R7 挂起 POST 超时触发 TimeoutError', outcome, 'TimeoutError');
  lateResolve({ ok: true });
  await new Promise(function (r) { setTimeout(r, 30); });
  eq('R7 迟到响应不覆盖超时态', outcome, 'TimeoutError');
  // 外部取代 abort 与超时分开：AbortError 静默让位
  var ext = new AbortController();
  var outcome2 = 'pending';
  var p2 = fetchWithTimeout(hanging, '/api/environment',
    { method: 'POST', signal: ext.signal }, 5000);
  p2.then(function () { outcome2 = 'resolved'; },
          function (e) { outcome2 = e.name; });
  ext.abort();
  await new Promise(function (r) { setTimeout(r, 30); });
  eq('R7 取代 abort 是 AbortError 非超时', outcome2, 'AbortError');
  // 快响应正常透传
  var fast = await fetchWithTimeout(
    function () { return Promise.resolve({ ok: true, tag: 'fast' }); },
    '/api/environment', { method: 'POST' }, 1000);
  eq('R7 快响应正常透传', fast.tag, 'fast');
}


// ── R8：超时覆盖 body 读取（R7 工程共用必须改 C2+C6）──
eq('R8 事故 trace 守卫 5s', INCIDENT_TRACE_TIMEOUT_MS, 5000);
ok('R8 app.js 无裸等 json()（注释除外）',
  !/await [^\n]*\.json\(\)/.test(appJs) &&
  !appJs.includes('return r.json()'));
ok('R8 app.js 环境读回/incident 走 fetchJsonTimeout',
  appJs.includes("fetchJsonTimeout(serverUrl + '/api/environment'") &&
  appJs.includes("fetchJsonTimeout(serverUrl + '/api/incident/trace'") &&
  appJs.includes('INCIDENT_TRACE_TIMEOUT_MS'));
ok('R8 app.js sim/training/ops/map 走带 body deadline 的 fetch',
  appJs.includes("fetchJsonTimeout(serverUrl + '/api/sim/run'") &&
  // 合并波：training/ops 走 ops 波 _fetchJson（AbortController 定时器
  // 覆盖 r.text() body 读取，finally 才清），同为单 deadline 守 body
  appJs.includes("_fetchJson(serverUrl + '/api/training/start'") &&
  appJs.includes("_fetchJson(serverUrl + '/api/ops/run'") &&
  appJs.includes("fetchJsonTimeout('/api/map/preview'"));
ok('R8 P1 顺手 topology/status 带 deadline 登记',
  appJs.includes("fetchJsonTimeout(serverUrl+'/api/topology'") &&
  appJs.includes("serverUrl + '/api/training/status'") &&
  appJs.includes("serverUrl + '/api/ops/status'"));
ok('R8 P1 顺手 WorldLayout AbortSignal.timeout 覆盖 body',
  worldLayoutJs.includes('AbortSignal.timeout(20000)'));
{
  // 头到 body 挂：fetch 立即 resolve 响应头，json() 迟到才回。
  // 改前定时器在响应头后被清、json() 裸等；改后单 deadline 守 body。
  var lateBody;
  var headFastBodyHang = function () {
    return Promise.resolve({
      ok: true, status: 200,
      json: function () {
        return new Promise(function (res) { lateBody = res; });
      },
    });
  };
  var outcome = 'pending';
  var p = fetchJsonWithTimeout(headFastBodyHang, '/api/environment',
    undefined, 30);
  p.then(function () { outcome = 'resolved'; },
         function (e) { outcome = e.name; });
  await new Promise(function (r) { setTimeout(r, 90); });
  eq('R8 body 挂起超时触发 TimeoutError', outcome, 'TimeoutError');
  lateBody({ lighting: 'night', weather: 'rain' });
  await new Promise(function (r) { setTimeout(r, 30); });
  eq('R8 迟到 body 不覆盖超时态', outcome, 'TimeoutError');
  // 取代发生在 body 读取期：AbortError 与超时分离，静默让位
  var ext2 = new AbortController();
  var outcome2 = 'pending';
  var p2 = fetchJsonWithTimeout(headFastBodyHang, '/api/incident/trace',
    { signal: ext2.signal }, 5000);
  p2.then(function () { outcome2 = 'resolved'; },
          function (e) { outcome2 = e.name; });
  await new Promise(function (r) { setTimeout(r, 20); });
  ext2.abort();
  await new Promise(function (r) { setTimeout(r, 30); });
  eq('R8 body 期取代是 AbortError 非超时', outcome2, 'AbortError');
  // 不读 body 的调用方：text() 排空同样受 deadline 守
  var lateText;
  var outcome3 = 'pending';
  var p3 = fetchWithTimeout(function () {
    return Promise.resolve({
      ok: true, status: 200,
      text: function () {
        return new Promise(function (res) { lateText = res; });
      },
    });
  }, '/api/game/rescue', { method: 'POST' }, 30);
  p3.then(function () { outcome3 = 'resolved'; },
          function (e) { outcome3 = e.name; });
  await new Promise(function (r) { setTimeout(r, 90); });
  eq('R8 rescue 类 body 挂起超时未确认', outcome3, 'TimeoutError');
  lateText('{}');
  await new Promise(function (r) { setTimeout(r, 30); });
  eq('R8 rescue 迟到 body 不覆盖超时态', outcome3, 'TimeoutError');
  // 快 body 正常透传 {response, data}
  var fastJson = await fetchJsonWithTimeout(function () {
    return Promise.resolve({
      ok: true, status: 200,
      json: function () { return Promise.resolve({ ok: true, n: 1 }); },
    });
  }, '/api/ops/run', { method: 'POST' }, 1000);
  ok('R8 快 body 透传 response+data',
    fastJson.response.ok && fastJson.data.n === 1);
  // 非 2xx 非 JSON body：data=null 走原失败/回退分支不抛
  var errPage = await fetchJsonWithTimeout(function () {
    return Promise.resolve({
      ok: false, status: 502,
      json: function () {
        return Promise.reject(new SyntaxError('not json'));
      },
    });
  }, '/api/map/routes', { method: 'POST' }, 1000);
  ok('R8 非2xx非JSON data=null', !errPage.response.ok &&
    errPage.data === null);
  // 2xx 坏 JSON：按 r.json() 原语义拒绝，不洗成成功
  var badOutcome = 'pending';
  await fetchJsonWithTimeout(function () {
    return Promise.resolve({
      ok: true, status: 200,
      json: function () {
        return Promise.reject(new SyntaxError('not json'));
      },
    });
  }, '/api/environment', undefined, 1000).then(
    function () { badOutcome = 'resolved'; },
    function (e) { badOutcome = e.name; });
  eq('R8 2xx 坏 JSON 拒绝不假成功', badOutcome, 'SyntaxError');
}

done();

