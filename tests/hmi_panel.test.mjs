/**
 * hmi_panel.test.mjs — HMI 面板 DOM 层冒烟（无浏览器，用最小 document stub）
 *
 * 只验证 HmiPanel 的 DOM 写入契约：
 *  1. initHmiPanel 幂等（_hmiInit 置位，二次不重建）
 *  2. updateHmiPanel 把模型状态写进正确的元素（速度/行为/意图/计数）
 *  3. 空状态不抛错，降级占位
 *
 * 逻辑正确性在 hmi_model.test.mjs；这里只挡"DOM 层抛错/写错元素"。
 * 跑法：node tests/hmi_panel.test.mjs
 */

import { buildHmiState } from '../tools/flowboard/js/vis/hud/HmiModel.js';
import { initHmiPanel, updateHmiPanel, drawTrajectory, drawOccupancy } from '../tools/flowboard/js/vis/hud/HmiPanel.js';
import { ok, eq, done } from './test-utils.mjs';

console.log('=== HMI 面板 DOM 层冒烟 ===\n');

/* ── 最小 document stub：getElementById 按 id 复用一个元素 ── */
const _els = {};
const _fakeCtx = {
  fillStyle: '', strokeStyle: '', lineWidth: 0,
  clearRect() {}, fillRect() {}, beginPath() {}, moveTo() {},
  lineTo() {}, closePath() {}, fill() {}, stroke() {}, arc() {}, fillText() {},
};
function _mkEl() {
  return {
    _t: '',
    _inner: '',
    _children: [],
    get textContent() { return this._t; },
    set textContent(v) { this._t = String(v); },
    get innerHTML() { return this._inner; },
    set innerHTML(v) { this._inner = String(v); if (v === '') this._children = []; },
    className: '',
    style: {},
    width: 120,
    height: 150,
    getContext() { return _fakeCtx; },
    appendChild(c) { this._children.push(c); },
    querySelector() { return null; },
  };
}
globalThis.document = {
  getElementById(id) { return _els[id] || (_els[id] = _mkEl()); },
  createElement() { return _mkEl(); },
  querySelector() { return null; },
};

const body = _mkEl();

/* 1. init 幂等 */
initHmiPanel(body);
ok('init 置位 _hmiInit', body._hmiInit === true);
ok('init 注入四分区骨架', body.innerHTML.includes('hmi-grid') && body.innerHTML.includes('驾驶核心'));
const firstHtml = body.innerHTML;
initHmiPanel(body);
ok('init 二次不重建（幂等）', body.innerHTML === firstHtml);

/* 2. 满数据写入正确元素 */
const fullTopo = {
  metrics: {
    scene: {
      ego: { x: 0, y: 0, heading: 0, speed: 10, pitch: 0, roll: 0 },
      lane: { width: 3.5, count: 3 },
      entities: [{}, {}, {}, {}],
      perception_entities: [{}, {}],
    },
    behavior: { state: 'CRUISE', target_speed: 12, lane_count: 3, committed_lane: 1 },
    control_debug: { speed: 10, mode: 'TRACK', throttle: 0.3, brake: 0.0, steer: 0.02, hazard: false },
    planning_debug: { active_scenario: 'LANE_FOLLOW', active_stage: 'CRUISE', command_speed: 12 },
    bev: { count: 3 },
  },
};
updateHmiPanel(body, buildHmiState(fullTopo, 'live'));
eq('速度写 hmi-speed-kmh', _els['hmi-speed-kmh'].textContent, '36');
eq('行为写 hmi-beh', _els['hmi-beh'].textContent, '巡航');
eq('行为 tone 正常', _els['hmi-beh'].className, 'hmi-chip tone-ok');
eq('意图写 hmi-intent', _els['hmi-intent'].textContent, '车道保持');
eq('感知计数写 hmi-perc-count', _els['hmi-perc-count'].textContent, '2');
eq('无栅格明示无占用数据', _els['hmi-occ'].textContent.includes('无占用数据'), true);

/* 3b. 真占用栅格：canvas 绘制不抛错 + 文案更新 */
{
  const b64 = Buffer.from([1, 2, 1, 0]).toString('base64');
  const occTopo = {
    metrics: {
      occupancy: {
        grid_w: 2, grid_h: 2, cell_size_m: 0.5, origin_x: 0, origin_y: -0.5,
        frame: 'body', origin_x: 0, origin_y: 0, occupied_cells: 1, free_cells: 2, cells_b64: b64,
      },
    },
  };
  let threw2 = false;
  try { updateHmiPanel(body, buildHmiState(occTopo)); } catch (_) { threw2 = true; }
  ok('占用栅格绘制不抛错', !threw2);
  eq('占用栅格文案含占用数', _els['hmi-occ'].textContent.includes('占用 1'), true);
  eq('占用栅格文案含尺寸', _els['hmi-occ'].textContent.includes('2×2'), true);
}

/* 3. 空状态不抛错、降级占位 */
let threw = false;
try { updateHmiPanel(body, buildHmiState({})); } catch (_) { threw = true; }
ok('空状态不抛错', !threw);
eq('空状态速度占位', _els['hmi-speed-kmh'].textContent, '--');
eq('空状态意图未知', _els['hmi-intent'].textContent, '意图未知');

/* 4. 规划意图增强：车道梯 / 并道 / 间隙 / 轨迹 canvas 不抛错 */
{
  const planTopo = {
    metrics: {
      scene: {
        ego: { x: 0, y: 0, heading: 0, speed: 6 },
        trajectory_path: [[0, 0, 5], [10, 0, 5], [20, 2, 3]],
      },
      behavior: {
        state: 'RIGHT_CHANGE', committed_lane: 2, target_lane: 3, lane_count: 4,
        left_ok: true, right_ok: false, left_gap: 5.5, right_gap: -1,
        dist_to_lane_drop_m: 120, upcoming_own_lanes: -1,
      },
    },
  };
  let threw = false;
  try { updateHmiPanel(body, buildHmiState(planTopo)); } catch (_) { threw = true; }
  ok('规划意图绘制不抛错', !threw);
  eq('R5 车道梯 当前 L3/4', _els['hmi-lane-cap'].textContent.includes('当前 L3/4'), true);
  eq('R5 车道梯 变道至 L4/4', _els['hmi-lane-cap'].textContent.includes('变道至 L4/4'), true);
  eq('并道提示', _els['hmi-drop'].textContent.includes('并道'), true);
  eq('间隙提示 左 ✓', _els['hmi-gaps'].textContent.includes('左 ✓'), true);
}

/* 5. 告警横幅 + 转向指示 */
{
  const alertTopo = {
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 2 } },
      behavior: { state: 'LEFT_CHANGE', lane_count: 4, committed_lane: 2 },
      control_debug: { mode: 'TRACK', speed: 2, hazard: false },
      tor: { state: 'MRM' },
      degrade: { active: true, reason_name: 'x' },
    },
  };
  let threw = false;
  try { updateHmiPanel(body, buildHmiState(alertTopo)); } catch (_) { threw = true; }
  ok('告警渲染不抛错', !threw);
  eq('告警横幅 tone-bad', _els['hmi-alerts'].className, 'hmi-alerts tone-bad');
  ok('告警至少 2 条 chip（MRM+降级）', (_els['hmi-alerts']._children || []).length >= 2);
  eq('左变道显示 blinker', _els['hmi-blinker'].textContent, '◀ 左');
}

/* 6. 转向三态 / 车道梯计数 / 图例 / 空告警占位 */
{
  // RIGHT_CHANGE → 右 ▶；4 车道方框
  updateHmiPanel(body, buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 2 } },
      behavior: { state: 'RIGHT_CHANGE', committed_lane: 1, target_lane: 2, lane_count: 4 },
      control_debug: { mode: 'TRACK', speed: 2, hazard: false },
    },
  }));
  eq('右变道 blinker', _els['hmi-blinker'].textContent, '右 ▶');
  eq('车道梯 4 个方框', (_els['hmi-lanes']._children || []).length, 4);
  ok('占用图例存在', (body.innerHTML || '').includes('hmi-occ-legend'));

  // MRM → ⚠ 双闪
  updateHmiPanel(body, buildHmiState({
    metrics: { scene: { ego: { x: 0, y: 0, heading: 0, speed: 2 } }, tor: { state: 'MRM' } },
  }));
  eq('MRM blinker 双闪', _els['hmi-blinker'].textContent, '⚠ 双闪');

  // CRUISE → blinker 隐藏
  updateHmiPanel(body, buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 2 } },
      behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 2 },
      control_debug: { mode: 'TRACK', speed: 2, hazard: false },
    },
  }));
  eq('巡航 blinker 隐藏', _els['hmi-blinker'].style.display, 'none');

  // 空数据 → 横幅明示校验中 + 暂无驾驶数据，不裸报喜
  updateHmiPanel(body, buildHmiState({}));
  ok('空数据横幅有 chip', (_els['hmi-alerts']._children || []).length >= 1);
  ok('空数据横幅含暂无/校验中', (_els['hmi-alerts']._children || [])
    .some((c) => c.textContent.includes('暂无驾驶数据') || c.textContent.includes('校验中')));
  eq('空数据感知计数 --', _els['hmi-perc-count'].textContent, '--');
  eq('空数据方向 --', _els['hmi-steer'].textContent, '--');
  eq('空数据 TTC --', _els['hmi-ttc'].textContent, '--');
  eq('空数据间隙 ? 未知（短文案不截断）', _els['hmi-gaps'].textContent, '左 ? 未知 · 右 ? 未知');
  ok('空数据新鲜度 tag 可见', _els['hmi-fresh-tag'].style.display !== 'none'
    && _els['hmi-fresh-tag'].textContent.includes('校验中'));
}

/* 7. stale 态：横幅首 chip 最后已知+年龄、标题 tag、诊断行同口径 */
{
  updateHmiPanel(body, buildHmiState(fullTopo, { state: 'stale', dataAgeSec: 42 }));
  const chips = _els['hmi-alerts']._children || [];
  ok('stale 横幅首 chip 最后已知+年龄', chips.length >= 1
    && chips[0].textContent === '最后已知 · 数据陈旧 42秒');
  ok('stale 无裸全部正常 chip', !chips.some((c) => c.textContent === '全部正常'));
  eq('stale 标题 tag（短标）', _els['hmi-fresh-tag'].textContent, '最后已知 · 42秒');
  eq('stale 诊断新鲜度行', _els['hmi-fresh'].textContent, '最后已知 · 数据陈旧 42秒');
  eq('stale 行为无逐芯片前缀（整条一处限定）', _els['hmi-beh'].textContent, '巡航');
  updateHmiPanel(body, buildHmiState(fullTopo, 'live'));
  eq('live 回正 tag 隐藏', _els['hmi-fresh-tag'].style.display, 'none');
  eq('live 行为无限定', _els['hmi-beh'].textContent, '巡航');
}

/* 8. R2: 根节点新鲜度类 / _bar 缺失 / title 规则 / 车道标号 / 栅格 tag */
{
  updateHmiPanel(body, buildHmiState(fullTopo, { state: 'stale', dataAgeSec: 75 }));
  ok('HMI root fresh-stale class', body.className.includes('fresh-stale'));
  ok('HMI root data-freshness stale',
    body.dataset && body.dataset.freshness === 'stale'
    || body.className.includes('fresh-stale'));
  eq('stale>30 banner crit class', _els['hmi-alerts'].className, 'hmi-alerts tone-crit');
  ok('lane boxes labelled L1..',
    (_els['hmi-lanes']._children || []).every((c, i) => c.textContent.startsWith('L' + (i + 1))));
  /* title 只给可截断行值 */
  ok('row val title = full text', _els['hmi-fresh'].title === _els['hmi-fresh'].textContent);
  ok('speed title cleared (not truncatable)', !_els['hmi-speed-kmh'].title);
  updateHmiPanel(body, buildHmiState(fullTopo, 'live'));
  ok('live root fresh-live', body.className.includes('fresh-live'));
  ok('no undefined text anywhere',
    Object.values(_els).every((e) => e.textContent !== 'undefined'));
  /* 栅格不完整 tag 不冒充已接入 + occupied/free -- */
  updateHmiPanel(body, buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: Buffer.from([1]).toString('base64') } } }, 'live'));
  eq('incomplete occ tag', _els['hmi-occ-tag'].textContent, '占用栅格几何畸形·不完整');
  ok('incomplete occ counts --', _els['hmi-occ'].textContent.includes('占用 -- / 空闲 --'));
  ok('incomplete occ canvas hidden', _els['hmi-occ-canvas'].style.display === 'none');
  /* 畸形 state 不抛错冻结 */
  let threw3 = false;
  try {
    updateHmiPanel(body, buildHmiState({ metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: true },
        parking_slots: [null], trajectory_path: [[null, null]] },
      l3_events: [{ type: 42 }],
    } }, 'live'));
  } catch (_) { threw3 = true; }
  ok('malformed panel update no throw', !threw3);
  eq('speed bool panel --', _els['hmi-speed-kmh'].textContent, '--');
}


/* 9. R3: 12 车道梯 / 栅格未知编码+不一致 / 间隙去伪精度 / 关键面行 */
{
  updateHmiPanel(body, buildHmiState({ metrics: {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 }, perception_entities: [] },
    behavior: { state: 'LEFT_CHANGE', committed_lane: 0, target_lane: 11, lane_count: 12,
      left_ok: true, right_ok: false, left_gap: 306.24, right_gap: 3.24 },
    control_debug: { mode: 'TRACK', speed: 5 },
    odd: { in_odd: true, violations: [] },
  } }, 'live'));
  const lanes = _els['hmi-lanes']._children || [];
  eq('M3 12 lane boxes all visible', lanes.length, 12);
  ok('M3 current L1 highlighted', lanes[0].className.includes('is-current'));
  ok('M3 target L12 highlighted', lanes[11].className.includes('is-target')
    && lanes[11].textContent.startsWith('L12'));
  eq('gap de-precision panel', _els['hmi-gaps'].textContent, '左 ✓ 306m · 右 ✗ 3.2m');
  eq('R14 key surfaces row warn suffix', _els['hmi-key-surfaces'].textContent, '前车✓ 行为✓ 控制✓ ODD✓ · 齐备但有注意项');
  eq('R5 route row dedup 未定', _els['hmi-target-route'].textContent, '未定');
  /* 栅格不一致 tag + 计数撤下 */
  updateHmiPanel(body, buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: Buffer.from([1, 2, 0, 1]).toString('base64'),
    occupied_cells: 9, free_cells: 2 } } }, 'live'));
  eq('M2 inconsistent occ tag incomplete', _els['hmi-occ-tag'].textContent, '占用栅格数据不完整');
  ok('M2 inconsistent counts withdrawn + noted',
    _els['hmi-occ'].textContent.includes('占用 --')
    && _els['hmi-occ'].textContent.includes('计数不一致'));
  ok('M2 inconsistent canvas hidden', _els['hmi-occ-canvas'].style.display === 'none');
  /* 占用 0 折叠小图 class */
  updateHmiPanel(body, buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: Buffer.from([1, 1, 1, 1]).toString('base64'),
    occupied_cells: 0, free_cells: 4 } } }, 'live'));
  ok('empty occ collapsed class', _els['hmi-occ-canvas'].className.includes('is-empty-occ'));
}


{
  /* R4-7 全未知栅格 tag 不标已接入 + 计数缺失 actual 明示 */
  updateHmiPanel(body, buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: Buffer.from([0, 0, 0, 0]).toString('base64'),
    occupied_cells: 0, free_cells: 0 } } }, 'live'));
  eq('R4-7 all-unknown occ tag', _els['hmi-occ-tag'].textContent, '占用栅格全未知·不完整');
  ok('R4-7 all-unknown summary noted', _els['hmi-occ'].textContent.includes('全未知'));
  ok('R4-7 all-unknown canvas hidden', _els['hmi-occ-canvas'].style.display === 'none');
  ok('R4-7 all-unknown cover 0%', _els['hmi-occ-cover'].textContent.startsWith('已知 0%'));
  updateHmiPanel(body, buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: Buffer.from([1, 2, 0, 1]).toString('base64') } } }, 'live'));
  eq('R4-7 missing counts actual in summary',
    _els['hmi-occ'].textContent.includes('占用 1 / 空闲 2'), true);
  ok('R4-7 cover pct', _els['hmi-occ-cover'].textContent.startsWith('已知 75%'));
  eq('R4-7 complete occ tag connected', _els['hmi-occ-tag'].textContent, '占用栅格已接入');
  /* R4 规划文案 + 轨迹摘要行 */
  updateHmiPanel(body, buildHmiState({ metrics: {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 },
      trajectory_path: [[0, 0, 5], [30, 2, 5]] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 0, route_lane_goal: 2 },
  } }, 'live'));
  eq('R5 route target row', _els['hmi-target-route'].textContent, 'L3/4（路线最终车道）');
  ok('R5 lane cap dedup format',
    _els['hmi-lane-cap'].textContent === '当前 L1/4 · 变道目标未定');
  ok('R4 traj summary row', _els['hmi-traj-summary'].textContent.includes('前向 30 m'));
  /* R4-6 绘制层 1e18 不冻结 + 标尺步数封顶 */
  let fillTexts = 0;
  const countingCtx = { ..._fakeCtx, fillText() { fillTexts++; } };
  const canvas = { width: 220, height: 110, getContext: () => countingCtx };
  eq('R4-6 drawTrajectory 1e18 → false', drawTrajectory(canvas,
    { pts: [[0, 0, 5], [1e18, 0, 5]] }), false);
  eq('R4-6 drawTrajectory NaN → false', drawTrajectory(canvas,
    { pts: [[0, 0, 5], [NaN, 0, 5]] }), false);
  const drew = drawTrajectory(canvas, { pts: [[0, 0, 5], [500, 0, 5]] });
  ok('R4-6 ruler steps capped (fillText<=32)', drew === true && fillTexts <= 32);
}


{
  /* R5 panel: demo 无数据不挂驾驶模式 chip / 低覆盖 tag / 栅格比例标注 */
  updateHmiPanel(body, buildHmiState({ metrics: {} }, 'demo'));
  eq('R5 demo no-data drv chip hidden', _els['hmi-drv'].style.display, 'none');
  ok('R5 skeleton has real rows command/tl/size/alert-summary',
    body.innerHTML.includes('hmi-command') && body.innerHTML.includes('hmi-perc-tl')
    && body.innerHTML.includes('hmi-occ-size')
    && body.innerHTML.includes('hmi-alert-summary'));
  const cells20 = Buffer.from(
    Array.from({ length: 100 }, (_, i) => (i < 20 ? 1 : 0))).toString('base64');
  updateHmiPanel(body, buildHmiState({ metrics: { occupancy: {
    grid_w: 10, grid_h: 10, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: cells20,
    occupied_cells: 0, free_cells: 20 } } }, 'live'));
  eq('R5 low-coverage occ tag not connected',
    _els['hmi-occ-tag'].textContent, '占用栅格覆盖不足·不完整');
  ok('R5 occ size row physical', _els['hmi-occ-size'].textContent.includes('横 2.5m'));
  /* 栅格按格比例：37 横 × 108 纵画布窄高 + 标注 fillText */
  const texts = [];
  const ctx2 = { ..._fakeCtx, fillText(t) { texts.push(String(t)); } };
  const canvas2 = { width: 120, height: 150, getContext: () => ctx2 };
  const occState = buildHmiState({ metrics: { occupancy: {
    grid_w: 108, grid_h: 37, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0,
    cells_b64: Buffer.from(new Array(108 * 37).fill(1)).toString('base64'),
    occupied_cells: 0, free_cells: 108 * 37 } } }, 'live').perception.occupancy;
  ok('R5 drawOccupancy aspect-true plot + annotation canvas',
    drawOccupancy(canvas2, occState) === true
    && canvas2.width >= 128 && canvas2.height === 168);
  ok('R5 drawOccupancy dimension annotation',
    texts.some((t) => t.includes('9.3×27.0m'))
    && texts.some((t) => t === '25m'));
  /* 轨迹车道参照横向刻度 */
  const ttexts = [];
  const ctx3 = { ..._fakeCtx, fillText(t) { ttexts.push(String(t)); },
    setLineDash() {} };
  const canvas3 = { width: 220, height: 110, getContext: () => ctx3 };
  drawTrajectory(canvas3, { pts: [[0, 0, 5], [30, 1, 5]], laneWidth: 3.5 });
  ok('R5 traj lateral lane scale labels',
    ttexts.some((t) => t.includes('-1.8m')) && ttexts.some((t) => t.includes('+1.8m')));
}


/* ── R6 两席必须改（面板层） ── */
{
  /* demo 真数据带 driverMode 也藏 drv chip */
  const demoTopo = { metrics: {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, mu_scale: 1 },
      entities: [{ type: 'ego', x: 0, y: 0, heading: 0 }] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: 5 },
    planning_debug: { driver_mode: 'ACC' } } };
  updateHmiPanel(body, buildHmiState(demoTopo, 'demo'));
  eq('R6 demo with driverMode drv chip hidden',
    _els['hmi-drv'].style.display, 'none');
  updateHmiPanel(body, buildHmiState(demoTopo, 'unknown'));
  eq('R6 unknown drv chip hidden', _els['hmi-drv'].style.display, 'none');
  updateHmiPanel(body, buildHmiState(demoTopo, 'live'));
  ok('R6 live drv chip shown', _els['hmi-drv'].style.display !== 'none');
  /* unknown 新鲜度行无最后已知残留 */
  updateHmiPanel(body, buildHmiState({ metrics: {} }, 'unknown'));
  eq('R6 unknown fresh row 数据校验中 no 最后已知',
    _els['hmi-fresh'].textContent, '数据校验中');
  /* 栅格标注不裁切：canvas 宽容纳标注文本宽 */
  const texts = [];
  const ctx = { ..._fakeCtx,
    fillText(t) { texts.push(String(t)); },
    measureText(t) { return { width: String(t).length * 7 }; } };
  const canvas = { width: 120, height: 150, getContext: () => ctx };
  const occState = buildHmiState({ metrics: { occupancy: {
    grid_w: 108, grid_h: 37, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0,
    cells_b64: Buffer.from(new Array(108 * 37).fill(1)).toString('base64'),
    occupied_cells: 0, free_cells: 108 * 37 } } }, 'live').perception.occupancy;
  const label = '9.3×27.0m·0.25m/格';
  ok('R6 drawOccupancy canvas fits label',
    drawOccupancy(canvas, occState) === true
    && canvas.width >= label.length * 7 + 16
    && texts.some((t) => t === label));
  /* frame 未知 tag 分型 */
  updateHmiPanel(body, buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, origin_x: 0, origin_y: 0,
    cells_b64: Buffer.from([1, 1, 1, 1]).toString('base64'),
    occupied_cells: 0, free_cells: 4 } } }, 'live'));
  eq('R6 frame unknown occ tag', _els['hmi-occ-tag'].textContent,
    '占用栅格坐标系未知·不完整');
}


/* ── R13 关键面 tone 面板渲染：故障帧 warn 不绿、全清才 ok ── */
{
  const topo = (mut) => {
    const m = {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
          length: 4.6, width: 1.9, mu_scale: 1 },
        perception_entities: [{ type: 'car', x: 40, y: 0, vx: 5, vy: 0,
          speed: 5, heading: 0, length: 4.6, width: 1.9 }] },
      behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1,
        blocked: false, left_ok: true, right_ok: true },
      control_debug: { mode: 'TRACK', speed: 10, hazard: false },
      odd: { in_odd: true, violations: [], visibility_m: 1200 },
      tor: { state: 'READY' },
    };
    if (mut) mut(m);
    return { metrics: m };
  };
  updateHmiPanel(body, buildHmiState(topo(), 'live'));
  ok('R13 panel key surfaces ok tone when all clear',
    _els['hmi-key-surfaces'].className.includes('tone-ok'));
  updateHmiPanel(body, buildHmiState(topo((m) => {
    m.control_debug.mode = 'DATA_TIMEOUT';
    m.odd = { in_odd: false, violations: ['loc_untrustworthy'] };
    m.safety_evidence = { fault: 'system_fault',
      action: { immediate_stop: true } };
  }), 'live'));
  ok('R13 panel live fault key surfaces warn tone + severe text',
    _els['hmi-key-surfaces'].className.includes('tone-warn')
    && !_els['hmi-key-surfaces'].className.includes('tone-ok')
    && _els['hmi-key-surfaces'].textContent.includes('齐备但有告警'));
  updateHmiPanel(body, buildHmiState(topo((m) => {
    m.behavior.left_ok = false;
  }), 'live'));
  ok('R13 panel warn-only key surfaces neutral idle tone',
    _els['hmi-key-surfaces'].className.includes('tone-idle'));
}

/* ── R14 汇总/关键面后缀面板渲染与模型同口径 ── */
{
  const topo = (mut) => {
    const m = {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
          length: 4.6, width: 1.9, mu_scale: 1 },
        perception_entities: [{ type: 'car', x: 40, y: 0, vx: 5, vy: 0,
          speed: 5, heading: 0, length: 4.6, width: 1.9 }] },
      behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1,
        blocked: false, left_ok: true, right_ok: true },
      control_debug: { mode: 'TRACK', speed: 10, hazard: false },
      odd: { in_odd: true, violations: [], visibility_m: 1200 },
      tor: { state: 'READY' },
    };
    if (mut) mut(m);
    return { metrics: m };
  };
  const chips = () => _els['hmi-alerts']._children || [];
  /* live 故障帧：汇总最高严重度+共N项、tone-bad，后缀告警 */
  updateHmiPanel(body, buildHmiState(topo((m) => {
    m.control_debug.mode = 'DATA_TIMEOUT';
    m.odd = { in_odd: false, violations: ['loc_untrustworthy'] };
    m.safety_evidence = { fault: 'system_fault',
      action: { immediate_stop: true } };
  }), 'live'));
  eq('R14 panel fault summary text',
    _els['hmi-alert-summary'].textContent, '告警 · 共4项');
  ok('R14 panel fault summary tone-bad',
    _els['hmi-alert-summary'].className.includes('tone-bad'));
  ok('R14 panel fault key suffix bad vocab',
    _els['hmi-key-surfaces'].textContent.endsWith(' · 齐备但有告警')
    && !_els['hmi-key-surfaces'].textContent.includes('严重'));
  ok('R14 panel ODD chip tone-bad',
    chips().some((c) => c.textContent.startsWith('超出 ODD')
      && c.className.includes('tone-bad')));
  /* stale crit+warn 多级分级计数 + 无全部正常 chip */
  updateHmiPanel(body, buildHmiState(topo((m) => {
    m.behavior.left_ok = false;
  }), { state: 'stale', dataAgeSec: 120 }));
  eq('R14 panel stale graded summary',
    _els['hmi-alert-summary'].textContent, '严重 · 共2项（严重1·注意1）');
  ok('R14 panel stale summary tone-crit',
    _els['hmi-alert-summary'].className.includes('tone-crit'));
  ok('R14 panel stale no all-normal chip',
    !chips().some((c) => c.textContent === '全部正常'));
  ok('R14 panel stale key suffix severe vocab',
    _els['hmi-key-surfaces'].textContent.endsWith(' · 齐备但有严重告警'));
  /* warn-only 后缀注意项 + 汇总注意 */
  updateHmiPanel(body, buildHmiState(topo((m) => {
    m.behavior.left_ok = false;
  }), 'live'));
  eq('R14 panel warn summary text',
    _els['hmi-alert-summary'].textContent, '注意 · 共1项');
  ok('R14 panel warn key suffix note vocab',
    _els['hmi-key-surfaces'].textContent.endsWith(' · 齐备但有注意项'));
  /* demo/unknown/disconnected 非 live 无全部正常 chip */
  for (const fresh of ['demo', 'unknown',
      { state: 'disconnected', dataAgeSec: 75 }]) {
    updateHmiPanel(body, buildHmiState(topo(), fresh));
    ok(`R14 panel non-live ${fresh.state || fresh} no all-normal`,
      !chips().some((c) => c.textContent === '全部正常'));
  }
  /* live 全清全部正常保留 + 汇总正常无告警 */
  updateHmiPanel(body, buildHmiState(topo(), 'live'));
  eq('R14 panel live clear summary',
    _els['hmi-alert-summary'].textContent, '正常 · 无告警');
  ok('R14 panel live clear all-normal chip preserved',
    chips().some((c) => c.textContent === '全部正常'));
}


/* ── R15 E2/E3/G5 面板回落现算与守卫 ── */
{
  const topo = (mut) => {
    const m = {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
          length: 4.6, width: 1.9, mu_scale: 1 },
        perception_entities: [{ type: 'car', x: 40, y: 0, vx: 5, vy: 0,
          speed: 5, heading: 0, length: 4.6, width: 1.9 }] },
      behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1,
        blocked: false, left_ok: true, right_ok: true },
      control_debug: { mode: 'TRACK', speed: 10, hazard: false },
      odd: { in_odd: true, violations: [], visibility_m: 1200 },
      tor: { state: 'READY' },
    };
    if (mut) mut(m);
    return { metrics: m };
  };
  const chips = () => _els['hmi-alerts']._children || [];
  /* E2 demo/unknown 汇总无法判定类文案（面板与模型同口径） */
  updateHmiPanel(body, buildHmiState(topo(), 'demo'));
  eq('R15 panel demo summary no-judgement',
    _els['hmi-alert-summary'].textContent, '演示 · 不作告警判定');
  updateHmiPanel(body, buildHmiState(topo(), 'unknown'));
  eq('R15 panel unknown summary cannot-judge',
    _els['hmi-alert-summary'].textContent, '未知 · 无法判定');
  /* E3 live 超时帧面板汇总/横幅同 bad */
  updateHmiPanel(body, buildHmiState(topo(), 'live',
    { simGapMs: 8300, sseGapMs: 100, rafMs: 10 }));
  eq('R15 panel link timeout summary',
    _els['hmi-alert-summary'].textContent, '告警 · 共1项');
  ok('R15 panel link timeout banner chip + tone',
    chips().some((c) => c.textContent === '链路延迟超时 8.3s'
      && c.className.includes('tone-bad'))
    && _els['hmi-alerts'].className.includes('tone-bad')
    && _els['hmi-key-surfaces'].textContent
      .endsWith(' · 齐备但有告警'));
  /* G5 旧 state level/summaryText 假正常：items 现算压过 */
  let st = buildHmiState(topo(), 'live');
  st.alerts = { level: 'ok', summaryText: '正常 · 无告警',
    items: [{ label: '故障', tone: 'crit' }] };
  st.diag.alertSummaryText = '正常 · 无告警';
  st.diag.alertLevel = 'ok';
  updateHmiPanel(body, st);
  eq('R15 panel stale-state summary recomputed crit',
    _els['hmi-alert-summary'].textContent, '严重 · 共1项');
  ok('R15 panel stale-state banner tone crit not ok',
    _els['hmi-alerts'].className.includes('tone-crit')
    && _els['hmi-alert-summary'].className.includes('tone-crit'));
  /* G5 constructor 查表/函数文本/items 畸形条目不抛错 */
  st = buildHmiState(topo(), 'live');
  st.alerts = { level: 'constructor', summaryText: Object,
    items: [{ label: Object, tone: 'constructor' }, null, 'x',
      { label: '注意项', tone: 'warn' }] };
  st.diag.alertSummaryText = Object;
  let threw15 = false;
  try { updateHmiPanel(body, st); } catch (_) { threw15 = true; }
  ok('R15 panel constructor/malformed items no throw', !threw15);
  eq('R15 panel malformed items summary warn+unknown',
    _els['hmi-alert-summary'].textContent, '注意 · 共1项（另有未知）');
  ok('R15 panel no function text / tone-constructor rendered',
    !chips().some((c) => c.textContent.includes('function')
      || c.className.includes('constructor')));
  /* G5 items 非数组 + summaryText 非字符串：无法判定不抛错 */
  for (const badItems of ['x', 123, undefined, { length: 1 }]) {
    st = buildHmiState(topo(), 'live');
    st.alerts = { level: 'ok', summaryText: 123, items: badItems };
    st.diag.alertSummaryText = 123;
    threw15 = false;
    try { updateHmiPanel(body, st); } catch (_) { threw15 = true; }
    ok('R15 panel non-array items cannot-judge '
      + String(badItems && badItems.length !== undefined
        ? 'array-like' : badItems),
      !threw15
      && _els['hmi-alert-summary'].textContent === '未知 · 无法判定'
      && _els['hmi-alert-summary'].className.includes('tone-unknown'));
  }
  /* G5 keySurfaceText 函数不渲染原文 */
  st = buildHmiState(topo(), 'live');
  st.diag.keySurfaceText = Object;
  updateHmiPanel(body, st);
  eq('R15 panel key surface function text guarded',
    _els['hmi-key-surfaces'].textContent, '--');
  /* R16-4 空/空白 label + ok tone：面板绿边框假正常收口，
   * 与模型 summarizeAlerts 同口径降 unknown */
  for (const blank of ['', '   ']) {
    st = buildHmiState(topo(), 'live');
    st.alerts = { level: 'ok', summaryText: '正常 · 无告警',
      items: [{ label: blank, tone: 'ok' }] };
    updateHmiPanel(body, st);
    ok('R16 panel blank-label ok not normal ' + JSON.stringify(blank),
      _els['hmi-alert-summary'].textContent === '未知 · 无法判定'
      && _els['hmi-alert-summary'].className.includes('tone-unknown')
      && _els['hmi-alerts'].className.includes('tone-unknown')
      && chips().length === 1
      && chips()[0].className.includes('tone-unknown')
      && chips()[0].textContent === '告警项未知');
  }
  st = buildHmiState(topo(), 'live');
  st.alerts = { level: 'ok', summaryText: '正常 · 无告警',
    items: [{ label: '全部正常', tone: 'ok' }] };
  updateHmiPanel(body, st);
  ok('R16 panel real-label ok preserved',
    _els['hmi-alert-summary'].textContent === '正常 · 无告警'
    && _els['hmi-alerts'].className.includes('tone-ok'));
  /* R16 可选 items 渲染上限：200 warn 封顶 64 chip+折叠条，
   * 汇总计数仍全量共200项不缩水 */
  st = buildHmiState(topo(), 'live');
  st.alerts = { level: 'warn', summaryText: '',
    items: Array.from({ length: 200 },
      (_, i) => ({ label: '注意项' + i, tone: 'warn' })) };
  updateHmiPanel(body, st);
  ok('R16 panel items render capped with fold chip',
    chips().length === 64
    && chips()[63].textContent === '另有137项已折叠'
    && chips()[63].className.includes('tone-warn'));
  eq('R16 panel capped summary counts full items',
    _els['hmi-alert-summary'].textContent, '注意 · 共200项');
  /* R17-6 不可见字符 label：面板与模型同口径降 unknown */
  for (const inv of ['\u200b', '\u200c\u200d', '\u2060',
      '\x00\x01']) {
    st = buildHmiState(topo(), 'live');
    st.alerts = { level: 'ok', summaryText: '正常 · 无告警',
      items: [{ label: inv, tone: 'ok' }] };
    updateHmiPanel(body, st);
    ok('R17 panel invisible-label ok not normal '
      + JSON.stringify(inv),
      _els['hmi-alert-summary'].textContent === '未知 · 无法判定'
      && chips().length === 1
      && chips()[0].className.includes('tone-unknown')
      && chips()[0].textContent === '告警项未知');
  }
  /* R18-5 不可见字符集扩容：面板与模型同口径降 unknown */
  for (const inv of ['\u2003\u3000', '\u202f\u205f', '\u1680',
      '\u2800', '\u3164\uffa0', '\u2066\u2069']) {
    st = buildHmiState(topo(), 'live');
    st.alerts = { level: 'ok', summaryText: '正常 · 无告警',
      items: [{ label: inv, tone: 'ok' }] };
    updateHmiPanel(body, st);
    ok('R18 panel invisible-label ok not normal '
      + JSON.stringify(inv),
      _els['hmi-alert-summary'].textContent === '未知 · 无法判定'
      && chips().length === 1
      && chips()[0].className.includes('tone-unknown')
      && chips()[0].textContent === '告警项未知');
  }
  /* R19-5 面板同口径：U+115F/U+1160/U+2065 纯 label 降
   * unknown，填充符+可见保 ok。 */
  for (const inv of ['\u115f', '\u1160', '\u2065', '\ue000']) {
    st = buildHmiState(topo(), 'live');
    st.alerts = { level: 'ok', summaryText: '正常 · 无告警',
      items: [{ label: inv, tone: 'ok' }] };
    updateHmiPanel(body, st);
    ok('R19 panel invisible-label ok not normal '
      + JSON.stringify(inv),
      _els['hmi-alert-summary'].textContent === '未知 · 无法判定'
      && chips().length === 1
      && chips()[0].className.includes('tone-unknown'));
  }
  st = buildHmiState(topo(), 'live');
  st.alerts = { level: 'ok', summaryText: '正常 · 无告警',
    items: [{ label: '\u115f全部正常\u1160', tone: 'ok' }] };
  updateHmiPanel(body, st);
  ok('R19 panel filler+visible ok preserved',
    _els['hmi-alert-summary'].textContent === '正常 · 无告警');
  /* R17 可选 label 长度封顶 + getter 畸形不抛错 */
  st = buildHmiState(topo(), 'live');
  st.alerts = { level: 'warn', summaryText: '',
    items: [{ label: '长'.repeat(500), tone: 'warn' }] };
  updateHmiPanel(body, st);
  ok('R17 panel long label capped',
    chips().length === 1 && chips()[0].textContent.length === 121
    && chips()[0].textContent.endsWith('…'));
  const evil = {};
  Object.defineProperty(evil, 'label',
    { get() { throw new Error('boom'); } });
  st = buildHmiState(topo(), 'live');
  st.alerts = { level: 'ok', summaryText: '正常 · 无告警',
    items: [evil] };
  updateHmiPanel(body, st);
  ok('R17 panel throwing getter unknown not crash',
    _els['hmi-alert-summary'].textContent === '未知 · 无法判定'
    && chips()[0].textContent === '告警项未知');
}

done();
