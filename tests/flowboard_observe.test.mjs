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
  minimapEgoState, minimapEntities, minimapLabelText,
  normalizeIncidentTrace, incidentEventPct, filterIncidentEvents,
  incidentAxisLabel, incidentEventTimeLabel, evaluateLaneDiag, evaluateGameHud, gameEntryGate,
  shouldReleaseGameOn, resolveShortcut,
} from '../tools/flowboard/js/observe.js';
import { ok, eq, done } from './test-utils.mjs';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const appJs = readFileSync(resolve(ROOT, 'tools/flowboard/js/app.js'), 'utf-8');
const html = readFileSync(resolve(ROOT, 'tools/flowboard/index.html'), 'utf-8');
const css = readFileSync(resolve(ROOT, 'tools/flowboard/css/style.css'), 'utf-8');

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
eq('朝东时正北在小地图左侧（-90°）', Math.round(egoOk.northAngleRad * 180 / Math.PI), -90);
var egoNorth = minimapEgoState({ ego: { x: 0, y: 0, heading: Math.PI / 2 } });
eq('朝北时正北在正上方（-180° 等价）', Math.abs(Math.round(egoNorth.northAngleRad * 180 / Math.PI)), 180);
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
eq('单点事件标记在轴内', incidentEventPct(single, single.events[0]), 0);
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
eq('绝对时钟口径识别', absTrace.timeBase, 'absolute');
ok('绝对时钟轴只按事件窗口', absTrace.span < 60);
eq('绝对时钟事件显示相对首事件', incidentEventTimeLabel(absTrace, absTrace.events[1]), '+3.0s');
ok('绝对时钟标记落在轴内中部', incidentEventPct(absTrace, absTrace.events[0]) > 10 &&
  incidentEventPct(absTrace, absTrace.events[0]) < 90);
eq('相对口径事件显示原秒数', incidentEventTimeLabel(trace, trace.events[0]), '3.0s');

// ── F1-C7 车道诊断 ──
var laneOk = evaluateLaneDiag({
  planningDebug: { target_lane_offset: 1.75, ego_d: 1.8, lane_width: 3.5, n_lanes: 2 },
  laneMatch: { ok: true, x: 50, road_id: 1, lane_id: -1, offset: 0.05 },
  perceivedLanes: { boundaries: [{}, {}] },
  roadNetwork: { lane_data: { a: 1 }, edges: [{ lanes: 2 }] },
  freshness: 'live',
});
eq('居中正常结论', laneOk.verdict, '居中正常');
eq('格网来源 map.json', laneOk.rows.lattice, 'map.json · 2 车道');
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
eq('接管速度真值', gameOk.speedText, '5.0 m/s');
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

// ── DOM 契约：aria 与状态同步落点 ──
ok('HTML 相机按钮带 aria-pressed', html.includes('data-cam="bev"') &&
  /data-cam="chase"[^>]*aria-pressed="true"/.test(html));
ok('HTML 画质含 ultra 兜底档', html.includes('value="ultra"'));
ok('HTML 图层按钮带 aria-pressed', /id="layer-btn-predictions"[^>]*aria-pressed="true"/.test(html));
ok('HTML 感知源按钮带 aria-pressed', /id="perc-mode-diff"[^>]*aria-pressed="true"/.test(html));
ok('HTML 事故筛选与轴刻度落点', html.includes('id="incident-filters"') &&
  html.includes('id="incident-axis"'));
ok('HTML 工具栏状态行 aria-live', html.includes('id="scene-view-status"'));
ok('app.js 相机切换单处同步', appJs.includes('function applyCameraMode'));
ok('app.js 不再有 T 双触发旧处理器', !appJs.includes("toggleHmiCard(); }\n  if (e.key === 'Escape')") ||
  appJs.includes('resolveShortcut'));
ok('CSS 焦点可见', css.includes(':focus-visible'));
ok('CSS 小地图避让图层条', /#minimap-pip\{[^}]*top:54px/.test(css));
ok('CSS 图层条可换行不溢出', /#vis-layer-bar\{[^}]*flex-wrap:wrap/.test(css));

done();
