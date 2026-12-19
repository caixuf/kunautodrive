/**
 * hmi_model.test.mjs — HMI 专区纯模型门禁
 *
 * 只测 `buildHmiState(topo)` 的纯逻辑（不碰 DOM/THREE）：
 *  1. 空 / 缺失 topo 不抛错，全部降级为占位符
 *  2. 满数据正确归约（速度/行为/车道/前车/BEV/感知计数）
 *  3. 机动意图文本随 behavior 变化（巡航 / 左变道）
 *  4. occupancy 字段透传（HMI-2 数据源）
 *
 * 跑法：node --import ./tests/support/three-preload.mjs tests/hmi_model.test.mjs
 */

import { buildHmiState, malformedAlertFields, linkDelayPresentation, summarizeAlerts } from '../tools/flowboard/js/vis/hud/HmiModel.js';
import { computeDrivingStatus } from '../tools/flowboard/js/vis/hud/DrivingStatus.js';
import { ok, eq, done } from './test-utils.mjs';

console.log('=== HMI 专区纯模型门禁 ===\n');

/* ── 1. 空 / 缺失：不崩，降级占位 ── */
{
  const a = buildHmiState(undefined);
  const b = buildHmiState({});
  ok('空 topo 不抛错', !!a && !!b);
  eq('空 topo hasData=false', a.hasData, false);
  eq('空 topo 速度 null', a.driving.speedKmh, null);
  eq('空 topo 意图未知', a.planning.intent, '意图未知');
  eq('空 topo 感知计数 null（--，不编造 0）', a.perception.percCount, null);
  eq('空 topo occupancy null', a.perception.occupancy, null);
}

/* ── 2. 满数据 ── */
{
  const topo = {
    metrics: {
      scene: {
        ego: { x: 0, y: 0, heading: 0, speed: 10, pitch: 0, roll: 0, throttle: 0.3, brake: 0, steer: 0.02, mu_scale: 1.0 },
        lane: { width: 3.5, count: 3 },
        entities: [{ id: 1 }, { id: 2 }, { id: 3 }, { id: 4 }],
        perception_entities: [{ id: 1 }, { id: 2 }],
        traffic_lights: [],
        occupancy: { grid_w: 108, grid_h: 38, cell_size_m: 0.37 },
      },
      behavior: { state: 'CRUISE', target_speed: 12, lane_count: 3, committed_lane: 1, lane_width: 3.5 },
      control_debug: { speed: 10, target_speed: 12, steer: 0.02, throttle: 0.3, brake: 0.0, mode: 'TRACK', hazard: false },
      planning_debug: { active_scenario: 'LANE_FOLLOW', active_stage: 'CRUISE', command_speed: 12 },
      bev: { count: 3 },
    },
  };
  const s = buildHmiState(topo, 'live');
  ok('满数据 hasData=true', s.hasData === true);
  ok('速度 km/h ≈ 36', Math.abs(s.driving.speedKmh - 36) < 1e-9);
  eq('巡航目标 km/h = 43（12*3.6=43.2→显示层负责取整，这里保留精度）', Math.round(s.driving.cruiseKmh), 43);
  eq('行为标签 巡航', s.driving.behavior.label, '巡航');
  eq('车道 L2/3（1-based 与车道梯同口径）', s.driving.laneText, 'L2/3');
  eq('机动码 cruise', s.driving.maneuver, 'cruise');
  eq('意图 车道保持', s.planning.intent, '车道保持');
  eq('感知计数 2', s.perception.percCount, 2);
  eq('真值计数 4', s.perception.gtCount, 4);
  eq('BEV 文本', s.perception.bevText, 'BEV: 3');
  eq('感知源 感知', s.perception.source, '感知');
  eq('occupancy 透传 grid_w', s.perception.occupancy && s.perception.occupancy.grid_w, 108);
  eq('阶段文本中文映射', s.planning.stageText, '车道保持 · 巡航');
}

/* ── 3. 机动意图随 behavior 变化 ── */
{
  const topo = {
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 }, lane: { width: 3.5, count: 4 } },
      behavior: { state: 'LEFT_CHANGE', lane_count: 4, committed_lane: 2 },
      control_debug: { mode: 'MANEUVER', speed: 5, hazard: false },
    },
  };
  const s = buildHmiState(topo, 'live');
  eq('左变道 机动码', s.driving.maneuver, 'left');
  eq('左变道 意图', s.planning.intent, '向左变道');
  eq('左变道 行为标签', s.driving.behavior.label, '左变道');
}

/* ── 4. occupancy 尺寸为 0 视为未接入 ── */
{
  const s = buildHmiState({ metrics: { scene: { occupancy: { grid_w: 0, grid_h: 0 } } } });
  ok('occupancy grid_w=0 → present incomplete, not接入',
    s.perception.occupancy.present === true && s.perception.occupancy.complete === false
    && s.perception.occupancy.cells === null);
}

/* ── 5. 真占用栅格（metrics.occupancy + cells_b64 解码）── */
{
  const b64 = Buffer.from([1, 2, 1, 0]).toString('base64'); // free / occ / free / unknown
  const s = buildHmiState({
    metrics: {
      occupancy: {
        grid_w: 2, grid_h: 2, cell_size_m: 0.5,
        origin_x: 0, origin_y: -0.5, frame: 'body',
        occupied_cells: 1, free_cells: 2, cells_b64: b64,
      },
    },
  });
  const o = s.perception.occupancy;
  ok('occupancy cells 解码长度 = gw*gh', !!o && !!o.cells && o.cells.length === 4);
  eq('occupancy cell[1] = OCCUPIED', o.cells[1], 2);
  eq('occupancy occupied 计数透传', o.occupied, 1);
  eq('occupancy frame', o.frame, 'body');
  eq('occupancy 优先取 metrics.occupancy', o.grid_w, 2);
}

/* ── 6. 规划意图增强：目标车道 / 间隙 / 并道 / 轨迹片段 ── */
{
  const s = buildHmiState({
    metrics: {
      scene: {
        ego: { x: 0, y: 0, heading: 0, speed: 6 },
        trajectory_path: [[0, 0, 5], [10, 0, 5], [20, 2, 3]],
      },
      behavior: {
        state: 'RIGHT_CHANGE', committed_lane: 2, target_lane: 3, lane_count: 4,
        route_lane_goal: 3, dist_to_lane_drop_m: 120,
        left_ok: true, right_ok: false, left_gap: 5.5, right_gap: -1,
        upcoming_own_lanes: -1,
      },
    },
  });
  const pl = s.planning;
  eq('laneCount 4', pl.laneCount, 4);
  eq('currentLane 2', pl.currentLane, 2);
  eq('targetLane 3', pl.targetLane, 3);
  eq('变道方向 right', pl.laneChangeDir, 'right');
  eq('并道距离 120', pl.distToLaneDropM, 120);
  eq('左侧可行', pl.leftOk, true);
  eq('右侧不可行', pl.rightOk, false);
  eq('左间隙 5.5', pl.leftGapM, 5.5);
  ok('轨迹片段 pts>=2', !!pl.traj && pl.traj.pts.length === 3);
  eq('轨迹点[2] 前向=20', pl.traj.pts[2][0], 20);
  eq('轨迹点[2] 右向=2', pl.traj.pts[2][1], 2);
}

/* ── 7. 轨迹片段随 heading 旋转（ego 朝北 heading=π/2，正前方 +y）── */
{
  const s = buildHmiState({
    metrics: {
      scene: {
        ego: { x: 0, y: 0, heading: Math.PI / 2, speed: 3 },
        trajectory_path: [[0, 0, 3], [0, 10, 3]], // 世界 +y = ego 正前方
      },
    },
  });
  ok('朝北时正前方轨迹 fwd≈10/rht≈0',
    Math.abs(s.planning.traj.pts[1][0] - 10) < 1e-6 && Math.abs(s.planning.traj.pts[1][1]) < 1e-6);
}

/* ── 8. 告警聚合：MRM + 降级 → bad ── */
{
  const s = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 2 } },
      tor: { state: 'MRM', countdown_s: 0 },
      degrade: { active: true, reason_name: 'perception_timeout' },
    },
  });
  eq('MRM 告警级别 bad', s.alerts.level, 'bad');
  ok('含 MRM 告警', s.alerts.items.some((it) => it.label.includes('MRM')));
  ok('含降级告警', s.alerts.items.some((it) => it.label.includes('降级')));
}

/* ── 9. L3 激活 = ok；左变道 → blinker left ── */
{
  const s = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 } },
      behavior: { state: 'LEFT_CHANGE', lane_count: 4, committed_lane: 2 },
      control_debug: { mode: 'TRACK', speed: 5, hazard: false },
      tor: { state: 'ACTIVE' },
    },
  }, 'live');
  eq('R4 L3 激活但前提不全级别 unknown（不借绿）', s.alerts.level, 'unknown');
  /* R15 可选收口：blocker/未知在场时 L3 激活绿 chip 撤下，
   * 汇总无法判定，不挂绿变相正常 */
  ok('R15 blocker-only L3 green chip removed',
    !s.alerts.items.some((it) => it.label.includes('L3 激活'))
    && s.alerts.summaryText === '未知 · 无法判定');
  eq('左变道 blinker left', s.driving.blinker, 'left');
}

/* ── 10. safety_evidence.fault 是结构体：type=none 不报；真实故障报 bad（不出现 [object Object]）── */
{
  const noneS = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 1 } },
      safety_evidence: { fault: { id: 'none', type: 'none', component: 'safety_control' } },
      tor: { state: 'ACTIVE' },
    },
  });
  ok('fault=none 不报故障', !noneS.alerts.items.some((it) => it.label.includes('故障')));

  const realS = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 1 } },
      safety_evidence: { fault: { id: 'f1', type: 'sensor_lost', component: 'perception' } },
    },
  });
  eq('真实故障级别 bad', realS.alerts.level, 'bad');
  ok('故障标签中文映射且无 [object Object]/英文原文',
    realS.alerts.items.some((it) => it.label.includes('传感器丢失'))
    && !realS.alerts.items.some((it) => it.label.includes('[object')
      || it.label.includes('sensor_lost')));
}

/* ── 11. 告警升级：SAFE 控制模式 → warn 级 ── */
{
  const s = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 } },
      control_debug: { speed: 5, mode: 'SAFE', hazard: true },
    },
  });
  eq('安全介入 → warn 级别', s.alerts.level, 'warn');
  ok('含安全介入告警', s.alerts.items.some((it) => it.label.includes('安全介入')));
}

/* ── 12. ODD 越界 / 驶出 / 定位发散 ── */
{
  const s = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 3 } },
      odd: { in_odd: false, violations: [1, 2], loc_diverged: true },
    },
  });
  ok('畸形 violations 明示数据畸形（不冒充越界计数）',
    s.alerts.items.some((it) => it.label.includes('ODD 数据畸形')));
  ok('R5 ODD 去重单 chip 超出·定位发散', s.alerts.items
    .filter((it) => it.label.includes('ODD')).length === 2
    && s.alerts.items.some((it) => it.label === '超出 ODD·定位发散')
    && !s.alerts.items.some((it) => it.label.includes('驶出')));
  eq('R14 ODD 告警级别 bad（与 HUD/诊断同级）', s.alerts.level, 'bad');
}

/* ── 13. TOR 接管请求倒计时 → bad ── */
{
  const s = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 2 } },
      tor: { state: 'TOR_REQUESTED', countdown_s: 5.4 },
    },
  });
  eq('接管请求级别 bad', s.alerts.level, 'bad');
  ok('含接管请求倒计时(5s)', s.alerts.items.some((it) => it.label.includes('接管请求') && it.label.includes('5')));
  eq('接管请求 blinker 空（非 MRM）', s.driving.blinker, '');
}

/* ── 14. 左变道方向 + 车道缩减 + 轨迹 clip(≤~60m) + 倒挡段保留 ── */
{
  const path = [];
  for (let x = 0; x <= 200; x += 10) path.push([x, 0, x < 50 ? 3 : -2]); // 前向 x，后段倒挡 v<0
  const s = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 4 }, trajectory_path: path },
      behavior: { state: 'LEFT_CHANGE', committed_lane: 2, target_lane: 1, lane_count: 4, upcoming_own_lanes: 2 },
    },
  });
  eq('变道方向 left', s.planning.laneChangeDir, 'left');
  eq('upcomingOwnLanes 2', s.planning.upcomingOwnLanes, 2);
  ok('轨迹被 clip（少于全量）', !!s.planning.traj && s.planning.traj.pts.length < path.length);
  ok('轨迹近场（末点 fwd < 80m）', s.planning.traj.pts[s.planning.traj.pts.length - 1][0] < 80);
  ok('轨迹含倒挡速度 v<0', s.planning.traj.pts.some((p) => p[2] < 0));
}

/* ── 15. blinker：掉头 → 空；MRM → hazard ── */
{
  const uturn = buildHmiState({
    metrics: { scene: { ego: { x: 0, y: 0, heading: 0, speed: 1 } }, behavior: { state: 'U_TURN', lane_count: 4, committed_lane: 2 } },
  });
  eq('掉头 blinker 空', uturn.driving.blinker, '');
  const mrm = buildHmiState({
    metrics: { scene: { ego: { x: 0, y: 0, heading: 0, speed: 1 } }, tor: { state: 'MRM' } },
  });
  eq('MRM blinker hazard', mrm.driving.blinker, 'hazard');
}

/* ── 16. M1 关键面不全不许「全部正常」；齐备才许 ── */
{
  const okS = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 } },
      control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    },
  }, 'live');
  eq('关键面不全级别 unknown（旧固化假成功已改）', okS.alerts.level, 'unknown');
  ok('关键面不全报状态未知·数据不全',
    okS.alerts.items.some((it) => it.label === '状态未知 · 数据不全'));
  ok('关键面不全无全部正常', !okS.alerts.items.some((it) => it.label.includes('全部正常')));
  const fullS = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 },
        perception_entities: [] },
      behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1, blocked: false },
      control_debug: { mode: 'TRACK', speed: 5, hazard: false },
      odd: { in_odd: true, violations: [], visibility_m: 1200 },
      tor: { state: 'READY' },
      degrade: { active: false },
      safety_evidence: { fault: 'none', action: { immediate_stop: false } },
    },
  }, 'live');
  eq('关键面齐备级别 ok', fullS.alerts.level, 'ok');
  ok('关键面齐备显示全部正常', fullS.alerts.items.some((it) => it.label === '全部正常'));
  eq('关键面文本全✓', fullS.diag.keySurfaceText, '前车✓ 行为✓ 控制✓ ODD✓');
  const emptyS = buildHmiState({}, 'live');
  ok('无数据 → 明示暂无驾驶数据', emptyS.alerts.items.some((it) => it.label === '暂无驾驶数据'));
}


/* ── 17. 新鲜度五态（F0-C3/F1-C4）：非 live 横幅首 chip 明示最后已知
 * +年龄，绿色语义项撤下不裸报喜；缺省 unknown 不默认 live ── */
{
  const topo = {
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 } },
      control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    },
  };
  const liveS = buildHmiState(topo, 'live');
  eq('live 关键面不全 unknown（不固化假成功）', liveS.alerts.level, 'unknown');
  ok('live 报状态未知', liveS.alerts.items.some((it) => it.label === '状态未知 · 数据不全'));
  const staleS = buildHmiState(topo, { state: 'stale', dataAgeSec: 42 });
  eq('stale 42s 级别 crit（与诊断同严重度）', staleS.alerts.level, 'crit');
  eq('stale 首 chip 最后已知+年龄', staleS.alerts.items[0].label, '最后已知 · 数据陈旧 42秒');
  ok('stale 无裸全部正常', !staleS.alerts.items.some((it) => it.label.includes('全部正常')));
  eq('stale 诊断新鲜度行', staleS.diag.freshnessLabel, '最后已知 · 数据陈旧 42秒');
  const unkS = buildHmiState(topo, 'unknown');
  eq('unknown 级别 unknown（灰，不借琥珀）', unkS.alerts.level, 'unknown');
  ok('unknown 首 chip 校验中', unkS.alerts.items[0].label.includes('数据校验中'));
  const discS = buildHmiState(topo, 'disconnected');
  eq('disconnected 级别 crit', discS.alerts.level, 'crit');
  ok('disconnected 首 chip 连接断开', discS.alerts.items[0].label.includes('连接断开'));
  const demoS = buildHmiState(topo, 'demo');
  eq('demo 级别 demo（紫）', demoS.alerts.level, 'demo');
  ok('demo 首 chip 演示数据', demoS.alerts.items[0].label === '演示数据');
  const defS = buildHmiState(topo);
  eq('缺省新鲜度 unknown（不默认 live）', defS.freshness.state, 'unknown');
  ok('缺省不裸报全部正常', !defS.alerts.items.some((it) => it.label === '全部正常'));
  /* 告警项在 stale 时保留，状态 chip 在前 */
  const warnStale = buildHmiState({
    metrics: { scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 } },
      control_debug: { mode: 'SAFE', speed: 5, hazard: true } },
  }, 'stale');
  ok('stale 保留安全介入告警', warnStale.alerts.items.some((it) => it.label.includes('安全介入')));
  eq('stale+warn 首 chip 仍是新鲜度', warnStale.alerts.items[0].label.includes('最后已知'), true);
}

/* ── 18. F1-C4 诚实空值：哨兵/缺失不编造 ── */
{
  const s = buildHmiState({
    metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: -2 } },
      behavior: { state: 'U_TURN', committed_lane: null, target_lane: null,
        left_gap: -1, right_gap: -1 },
    },
  }, 'live');
  ok('倒车 speedKmh 带符号', Math.abs(s.driving.speedKmh + 7.2) < 1e-9);
  eq('间隙哨兵 -1 → null（不显 -1.0m）', s.planning.leftGapM, null);
  eq('右间隙哨兵 → null', s.planning.rightGapM, null);
  eq('left_ok 缺失 → null 三态', s.planning.leftOk, null);
  eq('committed_lane null 不编造车道 0', s.planning.currentLane, -1);
  eq('无前车 TTC --（不显 ∞）', s.driving.leadTtcText, '--');
  eq('无前车距 --', s.driving.leadGapText, '--');
  eq('真值计数缺失 null', s.perception.gtCount, null);
  eq('L3 事件缺失 null', s.diag.l3Count, null);
  eq('感知源未知', s.perception.source, '未知');
  eq('踏板缺失 null', s.driving.throttle, null);
  eq('方向缺失 null', s.driving.steerDeg, null);
  const emptyArr = buildHmiState({ metrics: { scene: { ego: { x: 0, y: 0, speed: 1 },
    entities: [], perception_entities: [] }, l3_events: [] } }, 'live');
  eq('空数组计数真 0', emptyArr.perception.gtCount, 0);
  eq('空 l3_events 真 0', emptyArr.diag.l3Count, 0);
}

/* ── 19. R2 负例：诚实读取/原型链/抛错/车道/栅格/轨迹 ── */
{
  const s = buildHmiState({ metrics: {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: true },
      entities: [{ type: 'ego', x: 0, y: 0, heading: 0 }] },
    behavior: { state: 'CRUISE', committed_lane: 9, target_lane: -2,
      route_lane_goal: 1.5, lane_count: 4, left_gap: '  ', right_gap: [5] },
    control_debug: { mode: 'TRACK', speed: '  ' },
  } }, 'live');
  eq('speed bool → null', s.driving.speedKmh, null);
  eq('committed 越界 → -1', s.planning.currentLane, -1);
  eq('target 负 → -1', s.planning.targetLane, -1);
  eq('route 非整数 → -1', s.planning.routeLaneGoal, -1);
  eq('left_gap 空白串 → null', s.planning.leftGapM, null);
  eq('right_gap 数组 → null', s.planning.rightGapM, null);
}
{
  /* 原型链 + 畸形不抛错 */
  let threw = false; let s;
  try {
    s = buildHmiState({ metrics: {
      scene: { ego: { x: 0, y: 0, heading: 0, speed: 3 },
        weather: 'constructor', parking_slots: [null] },
      behavior: { state: 'constructor' },
      l3_events: [{ type: 42 }, null],
      degrade: { active: true, reason_name: 42 },
      safety_evidence: { fault: { type: 'constructor', component: {} } },
    } }, 'live');
  } catch (_) { threw = true; }
  ok('prototype/malformed no throw', !threw);
  ok('no function text in alerts',
    !s.alerts.items.some((it) => it.label.includes('function')));
  eq('behavior constructor → 行为未知', s.driving.behavior.label, '行为未知');
}
{
  /* 轨迹 null 坐标整条未知；ego heading 缺失不画 */
  const s1 = buildHmiState({ metrics: { scene: {
    ego: { x: 0, y: 0, heading: 0, speed: 3 },
    trajectory_path: [[0, 0, 3], [null, 0, 3], [20, 0, 3]] } } });
  eq('traj null coord → null（禁编造原点）', s1.planning.traj, null);
  const s2 = buildHmiState({ metrics: { scene: {
    ego: { x: null, y: 0, heading: 0, speed: 3 },
    trajectory_path: [[0, 0, 3], [10, 0, 3]] } } });
  eq('ego x null → traj null', s2.planning.traj, null);
  const s3 = buildHmiState({ metrics: { scene: {
    ego: { x: 0, y: 0, speed: 3 },
    trajectory_path: [[0, 0, 3], [10, 0, 3]] } } });
  eq('ego heading missing → traj null', s3.planning.traj, null);
  const s4 = buildHmiState({ metrics: { scene: {
    ego: { x: 0, y: 0, heading: 0, speed: 3 },
    trajectory_path: [[0, 0, null], [10, 0, true]] } } });
  ok('traj speed missing → null not 0',
    !!s4.planning.traj && s4.planning.traj.pts[0][2] === null
    && s4.planning.traj.pts[1][2] === null);
}
{
  /* 占用栅格完整性 */
  const short = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: Buffer.from([1, 2]).toString('base64') } } });
  ok('cells length != gw*gh → incomplete',
    short.perception.occupancy.complete === false
    && short.perception.occupancy.cells === null);
  eq('occupied missing → null', short.perception.occupancy.occupied, null);
  eq('free missing → null', short.perception.occupancy.free, null);
  const frac = buildHmiState({ metrics: { occupancy: { grid_w: 2.5, grid_h: 2 } } });
  ok('grid_w non-integer → incomplete', frac.perception.occupancy.complete === false
    && frac.perception.occupancy.grid_w === null);
  const boolDim = buildHmiState({ metrics: { occupancy: { grid_w: true, grid_h: 2 } } });
  ok('grid_w bool → incomplete', boolDim.perception.occupancy.grid_w === null);
}
{
  /* TTC 呈现 + stale crit 全表面同严重度 + 无逐芯片前缀 */
  const topo = { metrics: {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0 },
      entities: [{ type: 'car', x: 40, y: 0, vx: 5, vy: 0, length: 4.6 }] },
    behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1 },
    control_debug: { mode: 'TRACK', speed: 5 },
    tor: { state: 'ACTIVE' },
  } };
  const live = buildHmiState(topo, 'live');
  eq('lead not approaching → 不接近', live.driving.leadTtcText, '不接近');
  const stale = buildHmiState(topo, { state: 'stale', dataAgeSec: 75 });
  eq('stale>30 banner crit', stale.alerts.items[0].tone, 'crit');
  eq('stale>30 diag crit（同严重度）', stale.diag.freshnessTone, 'crit');
  eq('stale>30 level crit', stale.alerts.level, 'crit');
  ok('no per-chip prefix behavior', !stale.driving.behavior.label.includes('最后已知'));
  ok('no per-chip prefix tor', !stale.diag.torLabel.includes('最后已知'));
  ok('stale ok alert removed', !stale.alerts.items.some((it) => it.tone === 'ok'));
  const staleWarn = buildHmiState(topo, { state: 'stale', dataAgeSec: 10 });
  eq('stale<=30 banner warn', staleWarn.alerts.items[0].tone, 'warn');
}


/* ── 20. R3 M1/M2/M4/H1/H2 负例 ── */
{
  const base = {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 },
      perception_entities: [] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1, blocked: false },
    control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    odd: { in_odd: true, violations: [], visibility_m: 1200 },
    tor: { state: 'READY' },
  };
  const clone = () => JSON.parse(JSON.stringify(base));
  let m = clone(); delete m.behavior;
  ok('M1 行为缺失 → 无全部正常', !buildHmiState({ metrics: m }, 'live')
    .alerts.items.some((it) => it.label === '全部正常'));
  m = clone(); m.control_debug.mode = 'FOO';
  ok('M1 控制未知 → 无全部正常', !buildHmiState({ metrics: m }, 'live')
    .alerts.items.some((it) => it.label === '全部正常'));
  m = clone(); delete m.odd; m.scene.weather = 'clear'; m.scene.visibility_m = 1200;
  ok('M1 ODD 仅推断 → 无全部正常', !buildHmiState({ metrics: m }, 'live')
    .alerts.items.some((it) => it.label === '全部正常'));
  m = clone(); m.odd.violations = [123];
  const mal = buildHmiState({ metrics: m }, 'live');
  ok('H1 畸形 violations → 无全部正常+畸形告警',
    !mal.alerts.items.some((it) => it.label === '全部正常')
    && mal.alerts.items.some((it) => it.label.includes('ODD 数据畸形')));
  eq('H1 diag ODD 未知', mal.diag.oddLabel, 'ODD 未知');
  m = clone(); m.scene.perception_entities = undefined; m.scene.entities = [];
  ok('M1/H2 非权威空面 → 无全部正常', !buildHmiState({ metrics: m }, 'live')
    .alerts.items.some((it) => it.label === '全部正常'));
  m = clone();
  eq('H2 权威空面 leadText 前方畅通+源标', buildHmiState({ metrics: m }, 'live')
    .perception.leadText + '/' + buildHmiState({ metrics: m }, 'live').perception.source,
    '前方畅通/感知·空');
}
{
  /* M2 栅格编码域 + 交叉校验 */
  const b64 = (arr) => Buffer.from(arr).toString('base64');
  const okOcc = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([1, 2, 0, 1]),
    occupied_cells: 1, free_cells: 2 } } }, 'live').perception.occupancy;
  ok('M2 consistent occ complete', okOcc.complete === true && okOcc.unknownCells === 1);
  const badCount = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([1, 2, 0, 1]),
    occupied_cells: 3, free_cells: 2 } } }, 'live').perception.occupancy;
  ok('M2 claimed != actual → incomplete + counts withdrawn',
    badCount.complete === false && badCount.inconsistent === true
    && badCount.occupied === null && badCount.cells === null);
  const overTotal = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([1, 1, 1, 1]),
    occupied_cells: 0, free_cells: 99 } } }, 'live').perception.occupancy;
  ok('M2 free > gw*gh → inconsistent', overTotal.inconsistent === true);
  const sumOver = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, occupied_cells: 3, free_cells: 3 } } },
    'live').perception.occupancy;
  ok('M2 occupied+free > total → inconsistent', sumOver.inconsistent === true);
  const domain = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([3, 255, 1, 2]),
    occupied_cells: 1, free_cells: 1 } } }, 'live').perception.occupancy;
  ok('M2 out-of-domain cells counted unknown not free',
    domain.complete === true && domain.unknownCells === 2
    && domain.actualFree === 1 && domain.actualOccupied === 1);
}
{
  /* M4 字符串 l3 事件进告警不静默清零 */
  const s = buildHmiState({ metrics: {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5 } },
    l3_events: 'mystery_event' } }, 'live');
  eq('M4 string l3 count 1', s.diag.l3Count, 1);
  ok('M4 string l3 alert unknown event',
    s.alerts.items.some((it) => it.label === '未知关键事件'));
  ok('M4 no 全部正常 with unknown event',
    !s.alerts.items.some((it) => it.label === '全部正常'));
  const s2 = buildHmiState({ metrics: { l3_events: ['l3_tor'] } }, 'live');
  ok('M4 known string event mapped alert',
    s2.alerts.items.some((it) => it.label === '接管请求'));
}
{
  /* 间隙去伪精度 */
  const s = buildHmiState({ metrics: {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0 },
      perception_entities: [{ type: 'car', x: 40.37, y: 0, vx: 5, vy: 0, length: 4.6 }] },
    behavior: { state: 'FOLLOW', left_gap: 306.24, right_gap: 3.24 } } }, 'live');
  eq('gap >=20 integer m', s.driving.leadGapText, '36 m');
}


{
  /* R4-5 全部正常前提补全：逐项阻断 */
  const base = {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 },
      perception_entities: [] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1, blocked: false },
    control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    odd: { in_odd: true, violations: [], visibility_m: 1200 },
    tor: { state: 'READY' },
  };
  const clone = () => JSON.parse(JSON.stringify(base));
  const noAll = (m) => !buildHmiState({ metrics: m }, 'live')
    .alerts.items.some((it) => it.label === '全部正常');
  ok('R4-5 前提齐备仍全部正常', !noAll(clone()));
  let m = clone();
  m.scene.perception_entities = [{ type: 'car', x: 20, y: 0 }]; /* lead speed unknown → risk unknown */
  ok('R4-5 risk unknown → 无全部正常', noAll(m)
    && buildHmiState({ metrics: m }, 'live').diag.allNormalBlockers.includes('risk-unknown'));
  m = clone(); m.behavior.state = 'EMERGENCY';
  const em = buildHmiState({ metrics: m }, 'live');
  ok('R4-5 behavior EMERGENCY bad → 无全部正常+横幅',
    noAll(m) && em.alerts.items.some((it) => it.label.includes('紧急') && it.tone === 'bad'));
  m = clone(); m.behavior.state = 'YIELD';
  ok('R4-5 behavior warn → 无全部正常', noAll(m));
  m = clone(); delete m.tor;
  ok('R4-5 TOR 未知 → 无全部正常', noAll(m));
  m = clone(); m.tor = { state: 'WAT' };
  ok('R4-5 L3 未知态 → 无全部正常', noAll(m));
  const b64 = (arr) => Buffer.from(arr).toString('base64');
  m = clone();
  m.occupancy = { grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([1, 2, 0, 1]),
    occupied_cells: 3, free_cells: 2 };
  const inc = buildHmiState({ metrics: m }, 'live');
  ok('R4-5 栅格 inconsistent → 无全部正常+横幅',
    noAll(m) && inc.alerts.items.some((it) => it.label.includes('计数不一致')));
  const malformedCases = [
    (x) => { x.degrade = { active: 'true' }; },
    (x) => { x.degrade = { active: 1 }; },
    (x) => { x.degrade = 'yes'; },
    (x) => { x.degrade = { active: false, reason: {} }; },
    (x) => { x.safety_evidence = { fault: 123 }; },
    (x) => { x.safety_evidence = { fault: {} }; },
    (x) => { x.safety_evidence = { action: { immediate_stop: 'yes' } }; },
    (x) => { x.safety_evidence = { action: 'stop' }; },
    (x) => { x.behavior.blocked = 'true'; },
    (x) => { x.behavior.trav_blocked = 1; },
    (x) => { x.odd.in_odd = 'true'; },
  ];
  malformedCases.forEach((fn, i) => {
    const x = clone(); fn(x);
    const st = buildHmiState({ metrics: x }, 'live');
    ok(`R4-5 告警字段畸形真值 #${i} → 无全部正常+畸形横幅`,
      noAll(x) && st.alerts.items.some((it) => it.label.startsWith('告警数据畸形·')));
  });
  ok('R4-5 real backend degrade shape (reason numeric enum) not malformed',
    malformedAlertFields({ degrade: { active: false, reason: 0, reason_name: 'none' } }, { blocked: false }) === false);
  ok('R4-5 well-formed alert fields not malformed',
    malformedAlertFields({ degrade: { active: false },
      safety_evidence: { fault: 'none', action: { immediate_stop: false } },
      odd: { in_odd: true } }, { blocked: false }) === false);
  m = clone(); delete m.scene.ego.speed; delete m.control_debug.speed;
  ok('R4-5 速度缺失 → 无全部正常', noAll(m));
  m = clone(); delete m.behavior.committed_lane; delete m.behavior.lane_count;
  ok('R4-5 车道缺失 → 无全部正常', noAll(m));
  m = clone(); m.scene.ego.mu_scale = 0.4;
  const slip = buildHmiState({ metrics: m }, 'live');
  ok('R4-5 μ 湿滑 → 无全部正常+横幅',
    noAll(m) && slip.alerts.items.some((it) => it.label.includes('湿滑')));
  m = clone(); delete m.scene.ego.mu_scale;
  ok('R4-5 μ 缺失 → 无全部正常', noAll(m));
  m = clone(); m.odd.visibility_m = 80;
  const contra = buildHmiState({ metrics: m }, 'live');
  ok('R4-2 ODD 矛盾 → 无全部正常+矛盾横幅',
    noAll(m) && contra.alerts.items.some((it) => it.label.includes('矛盾'))
    && contra.diag.oddTone === 'warn');
  /* R4-1 HMI 连带：混合畸形面 leadText 前车未知 */
  m = clone();
  m.scene.perception_entities = [{ type: 'car', x: 30, y: 0, vx: 0, vy: 0 },
    { type: 'car', x: null, y: 0 }];
  const mix = buildHmiState({ metrics: m }, 'live');
  ok('R4-1 HMI mixed malformed → 前车未知 + gap/ttc --',
    mix.perception.leadText === '前车未知'
    && mix.driving.leadGapText === '--' && mix.driving.leadTtcText === '--'
    && noAll(m));
}
{
  /* R4-7 全未知栅格不完整 + 计数缺失用 actual */
  const b64 = (arr) => Buffer.from(arr).toString('base64');
  const allUnk = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([0, 0, 0, 0]),
    occupied_cells: 0, free_cells: 0 } } }, 'live').perception.occupancy;
  ok('R4-7 all-unknown grid incomplete not connected',
    allUnk.allUnknown === true && allUnk.complete === false && allUnk.cells === null
    && allUnk.knownPct === 0);
  const domainUnk = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([3, 255, 9, 0]) } } },
    'live').perception.occupancy;
  ok('R4-7 out-of-domain all unknown incomplete', domainUnk.allUnknown === true);
  const missingCounts = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([1, 2, 0, 1]) } } },
    'live').perception.occupancy;
  ok('R4-7 missing counts filled from actual',
    missingCounts.occupied === 1 && missingCounts.free === 2
    && missingCounts.complete === true && missingCounts.knownPct === 75);
  const oneMissing = buildHmiState({ metrics: { occupancy: {
    grid_w: 2, grid_h: 2, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0, cells_b64: b64([1, 2, 0, 1]), occupied_cells: 1 } } },
    'live').perception.occupancy;
  ok('R4-7 one missing count filled from actual', oneMissing.free === 2);
}
{
  /* R4-6 轨迹坐标合理域 */
  const trajOf = (path, egoExtra = {}) => buildHmiState({ metrics: {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, ...egoExtra },
      trajectory_path: path } } }, 'live').planning.traj;
  ok('R4-6 normal traj kept + summary',
    !!trajOf([[0, 0, 5], [10, 0, 5], [20, 1, 5]]));
  eq('R4-6 traj 1e18 → null', trajOf([[0, 0, 5], [1e18, 0, 5]]), null);
  eq('R4-6 traj lateral 1e9 → null', trajOf([[0, 0, 5], [10, 1e9, 5]]), null);
  eq('R4-6 traj forward 600 → null', trajOf([[0, 0, 5], [600, 0, 5]]), null);
  eq('R4-6 ego 1e18 → null', trajOf([[0, 0, 5], [10, 0, 5]], { x: 1e18 }), null);
  eq('R4-6 traj NaN point → null', trajOf([[0, 0, 5], [NaN, 0, 5]]), null);
  const many = Array.from({ length: 2001 }, (_, i) => [i * 0.01, 0, 5]);
  eq('R4-6 traj >2000 points → null', trajOf(many), null);
  const s = buildHmiState({ metrics: { scene: {
    ego: { x: 0, y: 0, heading: 0, speed: 5 },
    trajectory_path: [[0, 0, 5], [30, 2, 5]] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 0, route_lane_goal: 2 } } }, 'live');
  eq('R5 路线目标可懂文案', s.planning.targetRouteText, 'L3/4（路线最终车道）');
  eq('R5 车道 cap 当前+变道目标未定', s.planning.laneCapText, '当前 L1/4 · 变道目标未定');
  ok('R4 traj summary text', s.planning.trajSummaryText.includes('前向 30 m'));
}


{
  /* R5 全套：ODD畸形阻断 / 栅格阈值两侧 / 矛盾 / 横幅去重分级 */
  const base = {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 },
      perception_entities: [] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1, blocked: false },
    control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    odd: { in_odd: true, violations: [], visibility_m: 1200, weather: 'clear' },
    tor: { state: 'READY' },
  };
  const clone = () => JSON.parse(JSON.stringify(base));
  const noAll = (m) => !buildHmiState({ metrics: m }, 'live')
    .alerts.items.some((it) => it.label === '全部正常');
  ok('R5 base still 全部正常', !noAll(clone()));
  for (const [name, fn] of [
    ['odd weather hail', (x) => { x.odd.weather = 'hail'; }],
    ['odd visibility negative', (x) => { x.odd.visibility_m = -3; }],
    ['scene lighting unknown', (x) => { x.scene.lighting = 'midnightish'; }],
    ['hazard string', (x) => { x.control_debug.hazard = 'true'; }],
    ['degrade inactive with reason', (x) => {
      x.degrade = { active: false, reason_name: 'localization_lost' }; }],
    ['degrade active reason none', (x) => {
      x.degrade = { active: true, reason: 0, reason_name: 'none' }; }],
    ['safety none but stop action', (x) => {
      x.safety_evidence = { fault: 'none', action: { immediate_stop: true } }; }],
    ['odd in-odd but loc diverged', (x) => { x.odd.loc_diverged = true; }],
  ]) {
    const x = clone(); fn(x);
    const st = buildHmiState({ metrics: x }, 'live');
    ok(`R5 ${name} → 无全部正常 + warn 横幅`, noAll(x)
      && st.alerts.items.some((it) => it.tone === 'warn' || it.tone === 'bad'));
  }
  const hz = clone(); hz.control_debug.hazard = 1;
  ok('R5 hazard malformed named in banner',
    buildHmiState({ metrics: hz }, 'live').alerts.items
      .some((it) => it.label.includes('hazard')));
  const contra = clone();
  contra.degrade = { active: false, reason_name: 'sensor_lost' };
  ok('R5 contradiction named in banner',
    buildHmiState({ metrics: contra }, 'live').alerts.items
      .some((it) => it.label.includes('告警字段矛盾')));

  /* 栅格覆盖阈值两侧：49% 不完整 / 50% 完整 / 49.9% 显示50仍不完整 */
  const grid = (known, total) => {
    const cells = Array.from({ length: total }, (_, i) => (i < known ? 1 : 0));
    return { grid_w: 10, grid_h: total / 10, cell_size_m: 0.25, frame: 'body', origin_x: 0, origin_y: 0,
      cells_b64: Buffer.from(cells).toString('base64'),
      occupied_cells: 0, free_cells: known };
  };
  const occOf = (known, total) => buildHmiState(
    { metrics: { occupancy: grid(known, total) } }, 'live').perception.occupancy;
  const o49 = occOf(49, 100), o50 = occOf(50, 100), o499 = occOf(499, 1000);
  ok('R5 occ 49% lowCoverage incomplete cells null',
    o49.lowCoverage === true && o49.complete === false && o49.cells === null);
  ok('R5 occ 50% complete at threshold',
    o50.lowCoverage === false && o50.complete === true && !!o50.cells);
  ok('R5 occ 49.9% displays 50 but incomplete (exact ratio)',
    o499.knownPct === 50 && o499.complete === false);
  const low = clone(); low.occupancy = grid(20, 100);
  const lowSt = buildHmiState({ metrics: low }, 'live');
  ok('R5 low coverage blocks 全部正常 + banner',
    noAll(low) && lowSt.alerts.items.some((it) => it.label.includes('覆盖不足')));
  ok('R5 occ physical size width/depth',
    o50.width_m === 2.5 && o50.depth_m === 2.5);

  /* 横幅去重分级：live 绿 chip 不混琥珀带 + ODD 单 chip */
  const mix = clone();
  mix.tor = { state: 'ACTIVE' };
  mix.behavior.blocked = true;
  mix.odd = { in_odd: false, violations: ['loc_untrustworthy'], loc_diverged: true };
  const mixSt = buildHmiState({ metrics: mix }, 'live');
  ok('R5 banner no green chip in warn band',
    !mixSt.alerts.items.some((it) => it.tone === 'ok'));
  ok('R5 banner ODD single chip',
    mixSt.alerts.items.filter((it) => it.label.includes('ODD')).length === 1);
  ok('R5 banner blocked single + risk converged',
    mixSt.alerts.items.filter((it) => it.label === '前方受阻').length === 1
    && mixSt.driving.risk.label === '前方受阻');
  ok('R14 banner severity sorted bad first (ODD bad)',
    mixSt.alerts.items[0].tone === 'bad');
  const greenOnly = clone(); greenOnly.tor = { state: 'ACTIVE' };
  ok('R5 L3 green kept when no warn',
    buildHmiState({ metrics: greenOnly }, 'live').alerts.items
      .some((it) => it.label === 'L3 激活' && it.tone === 'ok'));

  /* unknown / 无数据最后已知口径 */
  const unkSt = buildHmiState({ metrics: {} }, 'unknown');
  ok('R5 unknown banner 数据校验中 no 最后已知',
    unkSt.alerts.items[0].label === '数据校验中'
    && !unkSt.alerts.items.some((it) => it.label.includes('最后已知')));
  const mrmDup = clone();
  mrmDup.tor = { state: 'MRM' };
  mrmDup.safety_evidence = { fault: 'sensor_lost', action: { mrm_stop: true } };
  ok('R5 MRM banner semantic dedup single chip',
    buildHmiState({ metrics: mrmDup }, 'live').alerts.items
      .filter((it) => it.label.includes('MRM')).length === 1);
  const staleEmpty = buildHmiState({ metrics: {} }, { state: 'stale', dataAgeSec: 9 });
  ok('R5 stale no-data banner no 最后已知',
    !staleEmpty.alerts.items.some((it) => it.label.includes('最后已知')));
}


/* ── R6 两席必须改 ── */
{
  const base = {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 },
      perception_entities: [] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1,
      blocked: false, left_ok: true },
    control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    odd: { in_odd: true, violations: [], visibility_m: 1200 },
    tor: { state: 'READY' },
  };
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m) => buildHmiState({ metrics: m }, 'live');
  const noAll = (m) => !stOf(m).alerts.items
    .some((it) => it.label === '全部正常');
  ok('R6 base still 全部正常', !noAll(clone()));

  /* MRM 去重真数据回归：R5 stale 截图形状三源同帧只一条 */
  const mrmReal = clone();
  mrmReal.tor = { state: 'READY' };
  mrmReal.degrade = { active: true, reason_name: 'localization_lost' };
  mrmReal.safety_evidence = { fault: 'none',
    action: { mrm_stop: true, disable_lane_change: true } };
  mrmReal.control_debug.mode = 'MRM';
  mrmReal.l3_events = ['l3_mrm'];
  const mrmSt = stOf(mrmReal);
  ok('R6 MRM real-shape dedup single chip',
    mrmSt.alerts.items.filter((it) => it.label.includes('MRM')).length === 1);
  ok('R6 MRM canonical label keeps 停车',
    mrmSt.alerts.items.some((it) => it.label === 'MRM 最小风险·停车'));

  /* 5 告警静默项 */
  let m = clone(); m.degrade = { reason_name: 'localization_lost' };
  ok('R6-5 degrade reason-only banner+blocker',
    noAll(m) && stOf(m).alerts.items.some((it) => it.label.includes('降级'))
    && stOf(m).diag.allNormalBlockers.includes('degrade-reason-only'));
  m = clone(); m.degrade = { reason: 3 };
  ok('R6-5 degrade numeric reason-only banner',
    stOf(m).alerts.items.some((it) => it.label.includes('降级')));
  m = clone();
  m.scene.traffic_lights = [{ x: 40, y: 0, state: 'purple' }];
  ok('R6-5 signal unknown banner+blocker',
    noAll(m) && stOf(m).alerts.items.some((it) => it.label === '信号未知')
    && stOf(m).diag.allNormalBlockers.includes('traffic-light-unknown'));
  m = clone(); m.behavior.left_ok = false;
  ok('R6-5 left change infeasible banner+blocker',
    noAll(m) && stOf(m).alerts.items.some((it) => it.label === '左变道不可行')
    && stOf(m).diag.allNormalBlockers.includes('left-change-infeasible'));
  m = clone(); m.behavior.left_ok = 'yes';
  ok('R6-5 left_ok malformed banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('left-ok-malformed'));
  m = clone(); m.planning_debug = { active_scenario: 'EMERGENCY' };
  ok('R6-5 planning EMERGENCY banner+blocker',
    noAll(m) && stOf(m).alerts.items
      .some((it) => it.label === '紧急处置' && it.tone === 'bad')
    && stOf(m).diag.allNormalBlockers.includes('planning-emergency'));
  m = clone(); m.behavior.blocked = 'true';
  ok('R6-6 blocked malformed blocker + risk downgraded',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('blocked-malformed')
    && stOf(m).driving.risk.label === '受阻未知');

  /* 4 栅格截断/几何/frame/双源 */
  const goodOcc = () => ({ grid_w: 2, grid_h: 2, cell_size_m: 0.25,
    frame: 'body', origin_x: 0, origin_y: 0,
    cells_b64: Buffer.from([1, 1, 1, 1]).toString('base64'),
    occupied_cells: 0, free_cells: 4 });
  const occOf = (occ, sceneOcc) => buildHmiState({ metrics: {
    occupancy: occ, scene: sceneOcc ? { occupancy: sceneOcc } : {} } },
    'live').perception.occupancy;
  ok('R6-4 good occ complete frame body',
    occOf(goodOcc()).complete === true && occOf(goodOcc()).frame === 'body');
  let occ = goodOcc(); occ.cells_b64 = occ.cells_b64.slice(0, 4);
  ok('R6-4 truncated cells_b64 blocked',
    occOf(occ).complete === false && occOf(occ).cells === null
    && occOf(occ).geometryMalformed === true);
  occ = goodOcc(); occ.cells_b64 = '!!!!';
  ok('R6-4 invalid b64 charset blocked', occOf(occ).complete === false);
  occ = goodOcc(); occ.cell_size_m = 'bad';
  ok('R6-4 cell_size malformed blocked',
    occOf(occ).complete === false && occOf(occ).geometryMalformed === true);
  occ = goodOcc(); delete occ.cell_size_m;
  ok('R6-4 cell_size missing blocked', occOf(occ).complete === false);
  occ = goodOcc(); occ.origin_x = 'bad';
  ok('R6-4 origin malformed blocked', occOf(occ).complete === false);
  occ = goodOcc(); occ.grid_w = 1024; occ.grid_h = 1024; occ.cell_size_m = 1;
  occ.cells_b64 = Buffer.from(new Array(1024 * 1024).fill(1)).toString('base64');
  occ.occupied_cells = 0; occ.free_cells = 1024 * 1024;
  ok('R6-4 physical size >500m geometry blocked',
    occOf(occ).complete === false && occOf(occ).geometryMalformed === true);
  occ = goodOcc(); delete occ.frame;
  ok('R6-4 frame missing not fabricated body',
    occOf(occ).frame === null && occOf(occ).frameKnown === false
    && occOf(occ).complete === false);
  occ = goodOcc(); occ.frame = 'map';
  ok('R6-4 frame map unknown not drawn as body',
    occOf(occ).frame === null && occOf(occ).complete === false);
  /* 双源取更严 */
  const badOcc = goodOcc(); badOcc.cells_b64 = badOcc.cells_b64.slice(0, 4);
  ok('R6-4 dual-source bad scene occ not pressed by good metrics',
    occOf(goodOcc(), badOcc).complete === false
    && occOf(goodOcc(), badOcc).cells === null);
  ok('R6-4 dual-source identical good complete',
    occOf(goodOcc(), goodOcc()).complete === true);
  const diffOcc = goodOcc();
  diffOcc.cells_b64 = Buffer.from([2, 1, 1, 1]).toString('base64');
  diffOcc.occupied_cells = 1; diffOcc.free_cells = 3;
  ok('R6-4 dual-source disagree inconsistent',
    occOf(goodOcc(), diffOcc).complete === false
    && occOf(goodOcc(), diffOcc).inconsistent === true);
  m = clone(); m.occupancy = { ...goodOcc() }; delete m.occupancy.frame;
  ok('R6-4 frame unknown banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers
      .includes('occupancy-frame-unknown')
    && stOf(m).alerts.items.some((it) => it.label.includes('坐标系未知')));
}


/* ── R7 工程必须改负例 ── */
{
  const base = {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 },
      perception_entities: [] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1, blocked: false,
      left_ok: true, right_ok: true },
    control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    odd: { in_odd: true, violations: [], visibility_m: 1200 },
    tor: { state: 'READY' },
  };
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m) => buildHmiState({ metrics: m }, 'live');
  const noAll = (m) => !stOf(m).alerts.items.some((it) => it.label === '全部正常');
  ok('R7 baseline all normal', !noAll(clone()));

  /* 1 红/黄灯进横幅+blocker */
  let m = clone();
  m.scene.traffic_lights = [{ x: 40, y: 0, state: 'red', remain_s: 5 }];
  ok('R7-1 red light banner+blocker no all-normal',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('traffic-light-red')
    && stOf(m).alerts.items.some((it) => it.label.includes('红') && it.tone === 'bad'));
  m = clone();
  m.scene.traffic_lights = [{ x: 40, y: 0, state: 'yellow', remain_s: 2 }];
  ok('R7-1 yellow light banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('traffic-light-yellow')
    && stOf(m).alerts.items.some((it) => it.label.includes('黄') && it.tone === 'warn'));
  m = clone();
  m.scene.traffic_lights = [{ x: 40, y: 0, state: 'green', remain_s: 9 }];
  ok('R7-1 green light still all normal', !noAll(m));

  /* 1 right_ok false/畸形 */
  m = clone(); m.behavior.right_ok = false;
  ok('R7-1 right_ok false banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('right-change-infeasible')
    && stOf(m).alerts.items.some((it) => it.label === '右变道不可行'));
  m = clone(); m.behavior.right_ok = 'yes';
  ok('R7-1 right_ok malformed banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('right-ok-malformed')
    && stOf(m).alerts.items.some((it) => it.label.includes('right_ok')));

  /* 1 degrade reason_name none 不压真原因 / active 缺失 */
  m = clone(); m.degrade = { reason_name: 'none', reason: 'localization_lost' };
  ok('R7-1 reason_name none not suppress true reason (active missing)',
    noAll(m) && stOf(m).alerts.items.some((it) => it.label === '降级: 定位丢失'));
  m = clone(); m.degrade = { active: false, reason_name: 'none', reason: 'sensor_lost' };
  ok('R7-1 reason_name none + true reason active=false still degrade',
    noAll(m) && stOf(m).alerts.items.some((it) => it.label === '降级: 传感器丢失'));
  m = clone(); m.degrade = { reason: 'localization_lost' };
  ok('R7-1 degrade active missing reason-only banner',
    noAll(m) && stOf(m).alerts.items.some((it) => it.label.includes('降级')));
  m = clone(); m.degrade = { active: false, reason_name: 'none', reason: 'none' };
  ok('R7-1 degrade none/none still all normal', !noAll(m));

  /* 1/2 栅格 present-incomplete / origin / 计数畸形 / 双源内容 */
  const goodOcc = () => ({ grid_w: 2, grid_h: 2, cell_size_m: 0.25,
    frame: 'body', origin_x: 0, origin_y: 0,
    cells_b64: Buffer.from([1, 2, 1, 1]).toString('base64'),
    occupied_cells: 1, free_cells: 3 });
  const occOf = (occ, sceneOcc) => buildHmiState({ metrics: {
    occupancy: occ, scene: sceneOcc ? { occupancy: sceneOcc } : {} } },
    'live').perception.occupancy;
  m = clone(); m.occupancy = { ...goodOcc(), grid_w: 'bad' };
  ok('R7-1 grid_w bad banner+blocker no all-normal',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('occupancy-incomplete')
    && stOf(m).alerts.items.some((it) => it.label.includes('占用栅格')));
  m = clone(); m.occupancy = { ...goodOcc() }; delete m.occupancy.cells_b64;
  ok('R7-1 cells missing banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('occupancy-incomplete')
    && stOf(m).perception.occupancy.cellsMissing === true
    && stOf(m).alerts.items.some((it) => it.label.includes('占用栅格')));
  m = clone(); m.occupancy = goodOcc();
  ok('R7 good occ still all normal', !noAll(m)
    && stOf(m).perception.occupancy.complete === true);
  let occ = goodOcc(); delete occ.origin_x;
  ok('R7-2 origin missing blocked incomplete',
    occOf(occ).complete === false && occOf(occ).originMissing === true
    && occOf(occ).cells === null);
  occ = goodOcc(); occ.origin_x = 1e9;
  ok('R7-2 origin astronomical blocked', occOf(occ).complete === false);
  occ = goodOcc(); occ.origin_y = -5000;
  ok('R7-2 origin beyond body domain blocked', occOf(occ).complete === false);
  occ = goodOcc(); occ.occupied_cells = 'x';
  ok('R7-2 occupied malformed marked not filled',
    occOf(occ).countMalformed === true && occOf(occ).occupied === null
    && occOf(occ).complete === false);
  occ = goodOcc(); occ.free_cells = -1;
  ok('R7-2 free malformed marked not filled',
    occOf(occ).countMalformed === true && occOf(occ).free === null
    && occOf(occ).complete === false);
  m = clone(); m.occupancy = { ...goodOcc(), occupied_cells: true };
  ok('R7-2 count malformed banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('occupancy-count-malformed')
    && stOf(m).alerts.items.some((it) => it.label.includes('计数畸形')));
  /* 双源同计数不同占用位置 → inconsistent */
  const mirror = goodOcc();
  mirror.cells_b64 = Buffer.from([1, 1, 2, 1]).toString('base64');
  ok('R7-2 dual-source same counts diff positions inconsistent',
    occOf(goodOcc(), mirror).complete === false
    && occOf(goodOcc(), mirror).inconsistent === true);
  const egoFrame = { ...goodOcc(), frame: 'ego' };
  ok('R7-2 dual-source frame conflict inconsistent',
    occOf(goodOcc(), egoFrame).complete === false
    && occOf(goodOcc(), egoFrame).inconsistent === true);
  const shifted = { ...goodOcc(), origin_x: 5 };
  ok('R7-2 dual-source origin conflict inconsistent',
    occOf(goodOcc(), shifted).complete === false
    && occOf(goodOcc(), shifted).inconsistent === true);
  ok('R7-2 dual-source identical content complete',
    occOf(goodOcc(), goodOcc()).complete === true);

  /* 4 尺寸畸形横幅 */
  m = clone();
  m.scene.perception_entities = [{ type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 'x' }];
  ok('R7-4 lead length malformed banner+blocker gap --',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('lead-length-malformed')
    && stOf(m).driving.leadGapText === '--'
    && stOf(m).alerts.items.some((it) => it.label.includes('前车尺寸畸形')));
  m = clone(); m.scene.ego.length = 'bad';
  m.scene.perception_entities = [{ type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 4.6 }];
  ok('R7-4 ego length malformed banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('size-fields-malformed'));
}


/* ── R8 工程必须改负例 ── */
{
  const base = {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 },
      perception_entities: [] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1, blocked: false,
      left_ok: true, right_ok: true },
    control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    odd: { in_odd: true, violations: [], visibility_m: 1200 },
    tor: { state: 'READY' },
  };
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m) => buildHmiState({ metrics: m }, 'live');
  const noAll = (m) => !stOf(m).alerts.items.some((it) => it.label === '全部正常');
  ok('R8 baseline all normal', !noAll(clone()));

  let m = clone();
  m.scene.perception_entities = [{ type: 'car', x: 30, y: 0, vx: 5, vy: 0,
    length: 4.6, width: 'x' }];
  ok('R8-1 lead width malformed banner+blocker gap --',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('lead-width-malformed')
    && stOf(m).driving.leadGapText === '--'
    && stOf(m).alerts.items.some((it) => it.label.includes('前车尺寸畸形')));
  m = clone(); m.scene.ego.width = 'wide';
  m.scene.perception_entities = [{ type: 'car', x: 30, y: 0, vx: 5, vy: 0,
    length: 4.6, width: 1.9 }];
  ok('R8-1 ego width malformed banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('size-fields-malformed')
    && stOf(m).perception.leadText === '前车未知');
  m = clone();
  m.scene.perception_entities = [{ type: 'car', x: 30, y: 2.0, vx: 5, vy: 0,
    length: 4.6, width: 3.0 }];
  ok('R8-1 wide intruding vehicle HMI lead not clear',
    stOf(m).perception.leadText !== '前方畅通'
    && stOf(m).driving.leadGapText !== '--');
  m = clone();
  m.scene.perception_entities = [{ type: 'self', x: 0, y: 0, heading: 0 }];
  m.scene.entities = [{ type: 'car', x: 30, y: 0, vx: 5, vy: 0, length: 4.6 }];
  ok('R8-3 self pose semantic-empty HMI truth fallback lead',
    stOf(m).perception.leadText !== '前方畅通'
    && stOf(m).perception.source === '真值');

  /* 可选 gap 畸形 blocker（哨兵 -1 不算畸形） */
  m = clone(); m.behavior.left_gap = 'x';
  ok('R8 gap left_gap malformed banner+blocker',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('alert-fields-malformed')
    && stOf(m).alerts.items.some((it) => it.label.includes('left_gap')));
  m = clone(); m.behavior.right_gap = 9999;
  ok('R8 gap right_gap over-domain malformed blocker',
    noAll(m) && stOf(m).alerts.items.some((it) => it.label.includes('right_gap')));
  m = clone(); m.behavior.left_gap = -1; m.behavior.right_gap = -1;
  ok('R8 gap sentinel -1 not malformed still all normal', !noAll(m));
  m = clone(); m.behavior.left_gap = 12.5; m.behavior.right_gap = 30;
  ok('R8 gap valid values still all normal', !noAll(m));
}

/* ── R9 足迹投影横穿/斜行 + heading 未知 + 跨组件同源一致 ── */
{
  const base = {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 5, vx: 5, vy: 0, mu_scale: 1 },
      perception_entities: [] },
    behavior: { state: 'CRUISE', lane_count: 4, committed_lane: 1, blocked: false,
      left_ok: true, right_ok: true },
    control_debug: { mode: 'TRACK', speed: 5, hazard: false },
    odd: { in_odd: true, violations: [], visibility_m: 1200 },
    tor: { state: 'READY' },
  };
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m) => buildHmiState({ metrics: m }, 'live');
  const noAll = (m) => !stOf(m).alerts.items.some((it) => it.label === '全部正常');
  const truck = { type: 'truck', x: 30, y: 4, vx: 0, vy: 5,
    length: 12, width: 2.5, heading: Math.PI / 2 };

  let m = clone(); m.scene.perception_entities = [truck];
  ok('R9-3 HMI crossing truck lead not clear gap 26m',
    stOf(m).perception.leadText !== '前方畅通'
    && stOf(m).driving.leadGapText === '26 m'
    && stOf(m).driving.risk.label !== '前方畅通');
  m = clone();
  m.scene.perception_entities = [{ type: 'truck', x: 20, y: 4.5, vx: 5, vy: 5,
    length: 12, width: 2, heading: Math.PI / 4 }];
  ok('R9-3 HMI diagonal truck lead not clear',
    stOf(m).perception.leadText !== '前方畅通'
    && stOf(m).driving.leadGapText === '12.8 m');
  m = clone(); m.scene.perception_entities = [{ ...truck, y: 7.5 }];
  ok('R9-3 HMI crossing truck beyond footprint clear',
    stOf(m).perception.leadText === '前方畅通');

  const noHead = { type: 'truck', x: 30, y: 5, vx: 5, vy: 0,
    length: 12, width: 2.5 };
  m = clone(); m.scene.perception_entities = [noHead];
  ok('R9-3 HMI heading-missing long truck banner+blocker unknown',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('lead-heading-unknown')
    && stOf(m).alerts.items.some((it) => it.label.includes('前车航向未知'))
    && stOf(m).perception.leadText === '前车未知'
    && stOf(m).driving.leadGapText === '--');
  m = clone(); m.scene.perception_entities = [{ ...noHead, heading: 'bad' }];
  ok('R9-3 HMI heading-malformed long truck banner+blocker unknown',
    noAll(m) && stOf(m).diag.allNormalBlockers.includes('lead-heading-unknown')
    && stOf(m).perception.leadText === '前车未知');
  m = clone(); m.scene.perception_entities = [{ ...noHead, y: 8 }];
  ok('R9-3 HMI heading-missing long truck far clear no blocker',
    stOf(m).perception.leadText === '前方畅通'
    && !stOf(m).diag.allNormalBlockers.includes('lead-heading-unknown'));

  /* R9-1 跨组件同源：同一 metrics 下 HUD 模型与 HMI 模型
   * kmh/方向/油门/制动/L3/BEV/车道/风险逐项相等（同帧渲染
   * 的模型层前提；app 层共享限流门见 layout 静态契约）。 */
  m = clone();
  m.scene.ego = { x: 0, y: 0, heading: 0, speed: -1, vx: -1, vy: 0,
    length: 4.6, width: 1.9, mu_scale: 1, throttle: 0.37, brake: 0.12,
    steer: -0.6 };
  m.control_debug = { mode: 'MANEUVER', speed: -1, hazard: false,
    throttle: 0.37, brake: 0.12, steer: -0.6 };
  m.behavior.state = 'U_TURN';
  m.tor = { state: 'ACTIVE' };
  m.bev = { count: 42 };
  m.scene.perception_entities = [{ type: 'car', x: 30, y: 0, vx: 5, vy: 0,
    length: 4.6, width: 1.9, heading: 0 }];
  const hud = computeDrivingStatus(m);
  const hmi = stOf(m);
  ok('R9-1 HUD/HMI same-source kmh/ms equal (reverse -3.6kmh)',
    hud.speedKmh === hmi.driving.speedKmh && hud.speed === hmi.driving.speed
    && Math.abs(hud.speedKmh + 3.6) < 1e-9);
  ok('R9-1 HUD/HMI steer/throttle/brake equal',
    hud.steerDeg === hmi.driving.steerDeg
    && hud.throttle === hmi.driving.throttle
    && hud.brake === hmi.driving.brake);
  ok('R9-1 HUD/HMI L3 tor/BEV/lane/risk equal',
    hud.tor.label === hmi.diag.torLabel
    && hud.bevText === hmi.perception.bevText && hud.bevText === 'BEV: 42'
    && ('L' + (hud.lane.index + 1) + '/' + hud.lane.count)
      === hmi.driving.laneText
    && hud.risk.label === hmi.driving.risk.label
    && hud.behavior.label === hmi.driving.behavior.label
    && hud.control.label === hmi.driving.control.label);
}


/* ── R10 风险聚合：danger/caution 不被 unknown 顶掉（HMI 同口径） ── */
{
  const base = {
    scene: { ego: { x: 0, y: 0, heading: 0, speed: 10, vx: 10, vy: 0,
        length: 4.6, width: 1.9, mu_scale: 1 },
      perception_entities: [] },
    behavior: { state: 'FOLLOW', lane_count: 4, committed_lane: 1,
      blocked: false, left_ok: true, right_ok: true },
    control_debug: { mode: 'TRACK', speed: 10, hazard: false },
    odd: { in_odd: true, violations: [], visibility_m: 1200 },
    tor: { state: 'ACTIVE' },
  };
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m) => buildHmiState({ metrics: m }, 'live');
  const unknownNear = { type: 'truck', id: 'unknown-near', x: 12, y: 3,
    vx: 5, vy: 0, length: 12, width: 2.5 };
  const dangerFar = { type: 'car', id: 'danger-far', x: 17, y: 0,
    vx: 0, vy: 0, length: 4.6, width: 1.9, heading: 0 };
  const cautionFar = { type: 'car', id: 'caution-far', x: 25, y: 0,
    vx: 0, vy: 0, length: 4.6, width: 1.9, heading: 0 };

  let m = clone();
  m.scene.perception_entities = [unknownNear, dangerFar];
  let h = stOf(m);
  ok('R10 HMI danger wins over nearer unknown, gap from danger lead',
    h.driving.risk.level === 'danger'
    && h.driving.risk.label === '碰撞风险'
    && h.driving.leadGapText === '12.4 m'
    && h.perception.leadText !== '前车未知');
  ok('R10 HMI banner keeps danger + unknown-present chips + blockers',
    h.alerts.items.some((it) => it.label === '碰撞风险'
      && it.tone === 'bad')
    && h.alerts.items.some((it) => it.label === '另有前车未知')
    && h.alerts.items.some((it) => it.label.includes('前车航向未知'))
    && h.diag.allNormalBlockers.includes('lead-unknown-present')
    && h.diag.allNormalBlockers.includes('lead-heading-unknown')
    && h.alerts.level === 'bad'
    && !h.alerts.items.some((it) => it.label === '全部正常'));
  m = clone();
  m.scene.perception_entities = [cautionFar, unknownNear];
  h = stOf(m);
  ok('R10 HMI caution wins over nearer unknown',
    h.driving.risk.level === 'caution'
    && h.alerts.items.some((it) => it.label === '注意前车')
    && h.alerts.items.some((it) => it.label === '另有前车未知')
    && h.diag.allNormalBlockers.includes('lead-unknown-present'));
  m = clone();
  m.scene.perception_entities = [unknownNear,
    { type: 'car', id: 'safe-far', x: 60, y: 0, vx: 5, vy: 0,
      length: 4.6, width: 1.9, heading: 0 }];
  h = stOf(m);
  ok('R10 HMI unknown still beats safe, no all-normal',
    h.driving.risk.level === 'unknown'
    && h.perception.leadText === '前车未知'
    && !h.alerts.items.some((it) => it.label === '全部正常'));
}


/* ── R11 disconnected 五处年龄 + 速度分量畸形 HMI 不全部正常 ── */
{
  const base = {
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
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m, fresh) => buildHmiState({ metrics: m }, fresh || 'live');
  const noAll = (h) => !h.alerts.items.some((it) => it.label === '全部正常');
  ok('R11 base still all-normal capable', !noAll(stOf(clone())));
  /* disconnected 五处：banner 首 chip / diag 新鲜度行 /
   * freshness.shortLabel(HUD fresh+HMI tag) / diagLabel(HUD diag)
   * 年龄全有且相等 */
  const disc = stOf(clone(), { state: 'disconnected', dataAgeSec: 75 });
  const ageOf = (t) => (String(t).match(/(\d+分\d+秒|\d+秒)/) || [])[1]
    || null;
  const five = [disc.freshness.shortLabel, disc.freshness.diagLabel,
    disc.alerts.items[0].label, disc.freshness.shortLabel,
    disc.diag.freshnessLabel].map(ageOf);
  ok('R11 HMI disconnected five-place ages present and equal '
    + JSON.stringify(five),
    five.every((a) => a === '1分15秒')
    && disc.alerts.items[0].label === '最后已知 · 连接断开 1分15秒'
    && disc.diag.freshnessLabel === '最后已知 · 连接断开 1分15秒');
  /* ego 分量畸形/超域：risk unknown + 横幅指名 + blocker */
  for (const bad of ['x', true, 1e9]) {
    const m = clone(); m.scene.ego.vx = bad;
    const h = stOf(m);
    ok('R11 HMI ego vx malformed ' + JSON.stringify(bad)
      + ' → risk unknown, no all-normal, banner+blocker',
      h.driving.risk.level === 'unknown' && noAll(h)
      && h.alerts.items.some((it) => it.label.includes('自车速度数据畸形'))
      && h.diag.allNormalBlockers.includes('ego-speed-malformed')
      && h.driving.leadTtcText === '--');
  }
  let m = clone(); m.scene.ego.vy = 'x';
  let h = stOf(m);
  ok('R11 HMI ego vy malformed → no all-normal + blocker',
    h.driving.risk.level === 'unknown' && noAll(h)
    && h.diag.allNormalBlockers.includes('ego-speed-malformed'));
  m = clone(); m.scene.ego.vx = -20;
  h = stOf(m);
  ok('R11 HMI ego along out-of-domain → no all-normal + blocker',
    h.driving.risk.level === 'unknown' && noAll(h)
    && h.diag.allNormalBlockers.includes('ego-speed-malformed'));
  /* 前车分量畸形/超域：speed 在场也不回落 */
  for (const bad of ['x', false, -71]) {
    const m2 = clone(); m2.scene.perception_entities[0].vx = bad;
    const h2 = stOf(m2);
    ok('R11 HMI lead vx malformed ' + JSON.stringify(bad)
      + ' → risk unknown, no all-normal, banner+blocker',
      h2.driving.risk.level === 'unknown' && noAll(h2)
      && h2.alerts.items.some((it) => it.label.includes('前车速度数据畸形'))
      && h2.diag.allNormalBlockers.includes('lead-speed-malformed')
      && h2.driving.leadTtcText === '--'
      && h2.perception.leadText.includes('TTC --'));
  }
  m = clone(); m.scene.perception_entities[0].vy = {};
  h = stOf(m);
  ok('R11 HMI lead vy malformed → no all-normal + blocker',
    h.driving.risk.level === 'unknown' && noAll(h)
    && h.diag.allNormalBlockers.includes('lead-speed-malformed'));
  m = clone(); m.scene.perception_entities[0].vx = -30;
  h = stOf(m);
  ok('R11 HMI lead along out-of-domain → no all-normal + blocker',
    h.driving.risk.level === 'unknown' && noAll(h)
    && h.diag.allNormalBlockers.includes('lead-speed-malformed'));
  /* 缺失才回落：分量缺失走 speed，仍可全部正常不误杀 */
  m = clone(); delete m.scene.ego.vx; delete m.scene.ego.vy;
  delete m.scene.perception_entities[0].vx;
  delete m.scene.perception_entities[0].vy;
  h = stOf(m);
  ok('R11 HMI vx/vy missing falls back, all-normal preserved',
    !noAll(h) && h.driving.risk.level === 'safe');
  /* ego 畸形空面同样不全部正常 */
  m = clone(); m.scene.ego.vx = 'x'; m.scene.perception_entities = [];
  h = stOf(m);
  ok('R11 HMI ego vx malformed empty surface → no all-normal',
    noAll(h)
    && h.diag.allNormalBlockers.includes('ego-speed-malformed'));
}

/* ── R12 速度多源矛盾 HMI 不全部正常（ego/前车同口径） ── */
{
  const base = {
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
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m) => buildHmiState({ metrics: m }, 'live');
  const noAll = (h) => !h.alerts.items.some((it) => it.label === '全部正常');
  const egoBad = (name, mut) => {
    const m = clone(); mut(m); const h = stOf(m);
    ok('R12 HMI ego ' + name
      + ' → risk unknown, no all-normal, banner+blocker',
      h.driving.risk.level === 'unknown' && noAll(h)
      && h.alerts.items.some((it) => it.label.includes('自车速度数据畸形'))
      && h.diag.allNormalBlockers.includes('ego-speed-malformed')
      && h.driving.leadTtcText === '--');
    return h;
  };
  const leadBad = (name, mut) => {
    const m = clone(); mut(m); const h = stOf(m);
    ok('R12 HMI lead ' + name
      + ' → risk unknown, no all-normal, banner+blocker',
      h.driving.risk.level === 'unknown' && noAll(h)
      && h.alerts.items.some((it) => it.label.includes('前车速度数据畸形'))
      && h.diag.allNormalBlockers.includes('lead-speed-malformed')
      && h.driving.leadTtcText === '--'
      && h.perception.leadText.includes('TTC --'));
    return h;
  };
  ok('R12 base still all-normal capable', !noAll(stOf(clone())));
  /* 标量 present-malformed / 与 along 矛盾 / 第二标量源 */
  egoBad('scalar malformed', (m) => { m.scene.ego.speed = 'x'; });
  egoBad('scalar 5 vs along 20', (m) => {
    m.scene.ego.speed = 5; m.scene.ego.vx = 20;
    m.control_debug.speed = 5; });
  egoBad('cd scalar malformed', (m) => { m.control_debug.speed = []; });
  egoBad('cd scalar contradiction', (m) => { m.control_debug.speed = 20; });
  leadBad('scalar malformed',
    (m) => { m.scene.perception_entities[0].speed = true; });
  leadBad('scalar 20 vs along 5',
    (m) => { m.scene.perception_entities[0].speed = 20; });
  /* 双分量模长/横向超域 */
  egoBad('magnitude out', (m) => {
    m.scene.ego.speed = 50; m.scene.ego.vx = 50; m.scene.ego.vy = 50;
    m.control_debug.speed = 50; });
  egoBad('lateral out', (m) => { m.scene.ego.vy = 30; });
  leadBad('magnitude out', (m) => {
    const e = m.scene.perception_entities[0];
    e.speed = 50; e.vx = 50; e.vy = 50; });
  leadBad('lateral out',
    (m) => { m.scene.perception_entities[0].vy = -16; });
  /* 单分量投影/模长下界与标量矛盾 */
  egoBad('single vx60 vs scalar 5', (m) => {
    m.scene.ego.vx = 60; delete m.scene.ego.vy;
    m.scene.ego.speed = 5; m.control_debug.speed = 5; });
  egoBad('single vy60 vs scalar 5', (m) => {
    delete m.scene.ego.vx; m.scene.ego.vy = 60;
    m.scene.ego.speed = 5; m.control_debug.speed = 5; });
  leadBad('single vx5 vs scalar 10', (m) => {
    const e = m.scene.perception_entities[0];
    delete e.vy; e.speed = 10; });
  leadBad('single vy20 lateral exact', (m) => {
    const e = m.scene.perception_entities[0];
    delete e.vx; e.vy = 20; e.speed = 20; });
  /* 缺失回落保全部正常；一致单分量不误杀 */
  let m = clone();
  delete m.scene.ego.vy; delete m.scene.perception_entities[0].vy;
  ok('R12 HMI single-component consistent fallback all-normal',
    !noAll(stOf(m)) && stOf(m).driving.risk.level === 'safe');
  m = clone();
  delete m.scene.ego.speed; delete m.control_debug.speed;
  delete m.scene.perception_entities[0].speed;
  const hNoScalar = stOf(m);
  ok('R12 HMI scalar missing dual components not malformed',
    hNoScalar.driving.risk.level === 'safe'
    && !hNoScalar.diag.allNormalBlockers.includes('ego-speed-malformed')
    && !hNoScalar.diag.allNormalBlockers.includes('lead-speed-malformed'));
  /* ego 标量矛盾空面同样不全部正常 */
  m = clone();
  m.scene.ego.speed = 5; m.scene.ego.vx = 20;
  m.control_debug.speed = 5; m.scene.perception_entities = [];
  const hEmpty = stOf(m);
  ok('R12 HMI ego scalar contradiction empty surface no all-normal',
    noAll(hEmpty)
    && hEmpty.diag.allNormalBlockers.includes('ego-speed-malformed'));
}


/* ── R13 关键面 tone 降中性警告 + 联合区间/ego 实体 blocker ── */
{
  const base = {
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
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m, fresh) => buildHmiState({ metrics: m }, fresh || 'live');
  const noAll = (h) => !h.alerts.items.some((it) => it.label === '全部正常');
  /* 全清才绿 */
  const hOk = stOf(clone());
  ok('R13 key surfaces ok tone only when all clear',
    hOk.diag.keySurfaceTone === 'ok'
    && hOk.diag.keySurfaceText === '前车✓ 行为✓ 控制✓ ODD✓');
  /* live 故障帧形状：故障+紧急制动+数据超时+超出 ODD 同屏，
   * 关键面齐备但 tone 降 warn + 文案明示，不绿压红 */
  let m = clone();
  m.control_debug.mode = 'DATA_TIMEOUT';
  m.odd = { in_odd: false, violations: ['loc_untrustworthy'] };
  m.safety_evidence = { fault: 'system_fault',
    action: { immediate_stop: true } };
  let h = stOf(m);
  ok('R13 live fault frame key tone warn not ok, text notes severe',
    h.diag.keyComplete === true
    && h.diag.keySurfaceTone === 'warn'
    && h.diag.keySurfaceText.includes('齐备但有告警')
    && h.alerts.level === 'bad' && noAll(h));
  /* 单项严重源逐个降 tone：控制超时 / ODD 超出 / crit 新鲜度 */
  m = clone(); m.control_debug.mode = 'DATA_TIMEOUT';
  ok('R13 control timeout alone downgrades key tone',
    stOf(m).diag.keySurfaceTone === 'warn');
  m = clone(); m.odd = { in_odd: false, violations: ['weather'] };
  ok('R13 ODD-out alone downgrades key tone',
    stOf(m).diag.keySurfaceTone === 'warn');
  ok('R13 stale crit downgrades key tone',
    stOf(clone(), { state: 'stale', dataAgeSec: 120 })
      .diag.keySurfaceTone === 'warn');
  /* 仅 warn（左变道不可行）→ 中性 idle 不报绿 */
  m = clone(); m.behavior.left_ok = false;
  ok('R13 warn-only key tone neutral idle',
    stOf(m).diag.keySurfaceTone === 'idle');
  /* 不完整仍 unknown */
  m = clone(); delete m.odd;
  ok('R13 incomplete key tone unknown',
    stOf(m).diag.keySurfaceTone === 'unknown');
  /* 单分量联合空集 ego/前车 HMI blocker */
  const D = Math.PI / 4;
  m = clone();
  m.scene.ego.heading = D; m.scene.ego.vx = 0;
  delete m.scene.ego.vy; m.scene.ego.speed = 20;
  m.control_debug.speed = 20;
  m.scene.perception_entities[0].x = 28.3;
  m.scene.perception_entities[0].y = 28.3;
  h = stOf(m);
  ok('R13 HMI ego joint-empty → unknown banner blocker no all-normal',
    h.driving.risk.level === 'unknown' && noAll(h)
    && h.alerts.items.some((it) => it.label.includes('自车速度数据畸形'))
    && h.diag.allNormalBlockers.includes('ego-speed-malformed'));
  m = clone();
  const le = m.scene.perception_entities[0];
  le.heading = D; le.vx = 0; delete le.vy; le.speed = 20;
  h = stOf(m);
  ok('R13 HMI lead joint-empty → unknown banner blocker no all-normal',
    h.driving.risk.level === 'unknown' && noAll(h)
    && h.alerts.items.some((it) => it.label.includes('前车速度数据畸形'))
    && h.diag.allNormalBlockers.includes('lead-speed-malformed')
    && h.driving.leadTtcText === '--');
  /* 联合可行良性保全部正常 */
  m = clone();
  m.scene.ego.heading = D; m.scene.ego.vx = 0;
  delete m.scene.ego.vy; m.scene.ego.speed = 10;
  m.scene.perception_entities = [{ type: 'car', x: 28.3, y: 28.3,
    vx: 3.54, vy: 3.54, speed: 5, heading: D, length: 4.6, width: 1.9 }];
  ok('R13 HMI ego joint-feasible all-normal preserved',
    !noAll(stOf(m)));
  /* ego 实体速度矛盾 HMI blocker + 非权威 */
  m = clone();
  m.scene.perception_entities.unshift({ type: 'ego', x: 0, y: 0,
    heading: 0, vx: 20, vy: 0, speed: 20, length: 4.6, width: 1.9 });
  h = stOf(m);
  ok('R13 HMI ego-entity contradiction → unknown banner blocker',
    h.driving.risk.level === 'unknown' && noAll(h)
    && h.alerts.items.some((it) => it.label.includes('自车速度数据畸形'))
    && h.diag.allNormalBlockers.includes('ego-speed-malformed')
    && h.perception.leadText === '前车未知');
  m = clone();
  m.scene.perception_entities.unshift({ type: 'ego', x: 0, y: 0,
    heading: 0, vx: 10, vy: 0, speed: 10, length: 4.6, width: 1.9 });
  ok('R13 HMI ego-entity consistent all-normal preserved',
    !noAll(stOf(m)));
}

/* ── R14 严重度三处口径统一 + 非 live 撤全部正常 ── */
{
  const base = {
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
  const clone = () => JSON.parse(JSON.stringify(base));
  const stOf = (m, fresh) => buildHmiState({ metrics: m }, fresh || 'live');
  const noAll = (h) => !h.alerts.items.some((it) => it.label === '全部正常');
  const noOk = (h) => !h.alerts.items.some((it) => it.tone === 'ok');
  /* ODD 超出横幅 bad（与 HUD/诊断 ODD tone 同级），汇总与
   * 关键面后缀同词「告警」，不再 warn/注意/严重告警打架 */
  let m = clone();
  m.odd = { in_odd: false, violations: ['weather'] };
  let h = stOf(m);
  ok('R14 ODD-out banner tone bad',
    h.alerts.items.some((it) => it.label.startsWith('超出 ODD')
      && it.tone === 'bad')
    && h.alerts.level === 'bad' && noAll(h));
  eq('R14 ODD-out summary highest+total', h.alerts.summaryText,
    '告警 · 共1项');
  ok('R14 ODD-out key suffix bad vocab not severe',
    h.diag.keySurfaceText.endsWith(' · 齐备但有告警')
    && !h.diag.keySurfaceText.includes('严重')
    && h.diag.keySurfaceTone === 'warn');
  /* 汇总单级：warn 两项只报最高+共N项，不附分级括号 */
  m = clone(); m.behavior.left_ok = false; m.behavior.right_ok = false;
  h = stOf(m);
  eq('R14 summary warn single-level', h.alerts.summaryText,
    '注意 · 共2项');
  ok('R14 key suffix warn vocab idle tone',
    h.diag.keySurfaceText.endsWith(' · 齐备但有注意项')
    && !h.diag.keySurfaceText.includes('告警')
    && h.diag.keySurfaceTone === 'idle');
  /* 汇总多级分级计数：crit+warn / bad+warn */
  m = clone(); m.behavior.left_ok = false;
  h = stOf(m, { state: 'stale', dataAgeSec: 120 });
  eq('R14 summary crit+warn graded', h.alerts.summaryText,
    '严重 · 共2项（严重1·注意1）');
  ok('R14 key suffix crit severe vocab',
    h.diag.keySurfaceText.endsWith(' · 齐备但有严重告警')
    && h.diag.keySurfaceTone === 'warn' && noAll(h) && noOk(h));
  m = clone(); m.behavior.left_ok = false;
  m.odd = { in_odd: false, violations: ['weather'] };
  h = stOf(m);
  eq('R14 summary bad+warn graded', h.alerts.summaryText,
    '告警 · 共2项（告警1·注意1）');
  /* live 故障帧四 bad 单级汇总（旧「注意 · 2 项」口径作废） */
  m = clone();
  m.control_debug.mode = 'DATA_TIMEOUT';
  m.odd = { in_odd: false, violations: ['loc_untrustworthy'] };
  m.safety_evidence = { fault: 'system_fault',
    action: { immediate_stop: true } };
  h = stOf(m);
  eq('R14 fault frame summary bad total', h.alerts.summaryText,
    '告警 · 共4项');
  ok('R14 fault frame counts exported',
    h.alerts.counts.bad === 4 && h.alerts.counts.total === 4
    && h.diag.alertSummaryText === h.alerts.summaryText);
  /* 无告警：live 全清汇总正常+全部正常保留 */
  h = stOf(clone());
  eq('R14 live clear summary no-alert', h.alerts.summaryText,
    '正常 · 无告警');
  ok('R14 live clear all-normal preserved',
    !noAll(h) && h.diag.keySurfaceTone === 'ok'
    && h.diag.keySurfaceText === '前车✓ 行为✓ 控制✓ ODD✓');
  /* 非 live 四态全部正常撤下（连 ok chip 一并），汇总只数
   * crit/bad/warn，demo/unknown 无告警不冒充项数 */
  const nonLive = [
    ['stale-warn', { state: 'stale', dataAgeSec: 10 }, '注意 · 共1项'],
    ['stale-crit', { state: 'stale', dataAgeSec: 120 }, '严重 · 共1项'],
    ['demo', 'demo', '演示 · 不作告警判定'],
    ['unknown', 'unknown', '未知 · 无法判定'],
    ['disconnected', { state: 'disconnected', dataAgeSec: 75 },
      '严重 · 共1项'],
  ];
  for (const [name, fresh, summ] of nonLive) {
    const hh = stOf(clone(), fresh);
    ok(`R14 non-live ${name} all-normal removed`,
      noAll(hh) && noOk(hh) && hh.alerts.summaryText === summ);
  }
  /* 有告警 live 帧同样无全部正常/ok chip 残留 */
  m = clone(); m.behavior.left_ok = false;
  ok('R14 live warn frame no ok chip residue',
    noAll(stOf(m)) && noOk(stOf(m)));
}


/* ── R15 E2/E3/G6 + 可选收口 ── */
{
  const base = {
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
  const clone = () => JSON.parse(JSON.stringify(base));
  const noAll = (h) => !h.alerts.items.some((it) => it.label === '全部正常');
  const noOk = (h) => !h.alerts.items.some((it) => it.tone === 'ok');
  /* E2 unknown/demo 汇总无法判定类文案，不变相全部正常 */
  eq('R15 unknown summary cannot-judge',
    buildHmiState({ metrics: clone() }, 'unknown').alerts.summaryText,
    '未知 · 无法判定');
  eq('R15 demo summary no-judgement',
    buildHmiState({ metrics: clone() }, 'demo').alerts.summaryText,
    '演示 · 不作告警判定');
  eq('R15 summarizeAlerts malformed items unknown',
    summarizeAlerts([null, 'x', { label: 1, tone: 'ok' },
      { label: 'a', tone: 'constructor' }]).text, '未知 · 无法判定');
  eq('R15 summarizeAlerts warn+unknown suffix',
    summarizeAlerts([{ label: 'a', tone: 'warn' },
      { label: 'b', tone: 'unknown' }]).text, '注意 · 共1项（另有未知）');
  /* E3 diag 超时纳入汇总/关键面：live 全清 + 8.3s 超时 */
  let h = buildHmiState({ metrics: clone() }, 'live',
    { simGapMs: 8300, sseGapMs: 100, rafMs: 10 });
  ok('R15 link timeout banner chip bad',
    h.alerts.items.some((it) => it.label === '链路延迟超时 8.3s'
      && it.tone === 'bad') && noAll(h) && noOk(h));
  eq('R15 link timeout summary bad total', h.alerts.summaryText,
    '告警 · 共1项');
  ok('R15 link timeout key suffix bad vocab',
    h.diag.keySurfaceText.endsWith(' · 齐备但有告警')
    && h.alerts.level === 'bad');
  /* E3 diag warn（后端延迟 2.2s）同样纳入，不与绿汇总打架 */
  h = buildHmiState({ metrics: clone() }, 'live',
    { simGapMs: 2200, sseGapMs: 100, rafMs: 10 });
  eq('R15 link warn summary note total', h.alerts.summaryText,
    '注意 · 共1项');
  ok('R15 link warn key suffix note vocab',
    h.diag.keySurfaceText.endsWith(' · 齐备但有注意项') && noAll(h));
  /* E3 链路正常不误伤全部正常；非 live/无数据不重复计数 */
  h = buildHmiState({ metrics: clone() }, 'live',
    { simGapMs: 100, sseGapMs: 100, rafMs: 10 });
  ok('R15 link ok all-normal preserved',
    !noAll(h) && h.alerts.summaryText === '正常 · 无告警');
  h = buildHmiState({ metrics: clone() },
    { state: 'stale', dataAgeSec: 120 },
    { simGapMs: 8300, sseGapMs: 100, rafMs: 10 });
  ok('R15 stale link timeout not double-counted',
    !h.alerts.items.some((it) => it.label.includes('链路延迟超时'))
    && h.alerts.summaryText === '严重 · 共1项');
  h = buildHmiState({ metrics: {} }, 'live',
    { simGapMs: 8300, sseGapMs: 100, rafMs: 10 });
  ok('R15 no-data link timeout not counted',
    !h.alerts.items.some((it) => it.label.includes('链路延迟超时')));
  /* linkDelayPresentation 阈值边界 + 畸形不编造 */
  ok('R15 linkDelay thresholds',
    linkDelayPresentation(3500, 0, 0).tone === 'warn'
    && linkDelayPresentation(3501, 0, 0).tone === 'bad'
    && linkDelayPresentation(0, 3501, 0).tone === 'bad'
    && linkDelayPresentation(200, 250, 33).tone === 'ok'
    && linkDelayPresentation(201, 0, 0).label === '后端延迟 201ms'
    && linkDelayPresentation(0, 251, 0).tone === 'warn'
    && linkDelayPresentation(0, 0, 34).tone === 'warn'
    && linkDelayPresentation(NaN, 'x', null).tone === 'ok');
  /* G6 ODD chip 共N项违规 vs 汇总共N项两口径区分 */
  const m = clone();
  m.odd = { in_odd: false,
    violations: ['weather', 'visibility', 'loc_untrustworthy'] };
  h = buildHmiState({ metrics: m }, 'live');
  ok('R15 ODD chip violation-count wording',
    h.alerts.items.some((it) => it.label.includes('共3项违规')
      && !it.label.includes('等3项'))
    && h.alerts.summaryText === '告警 · 共1项');
  /* 可选：接管请求双 chip 语义去重（TOR 倒计时 + l3 事件） */
  const m2 = clone();
  m2.tor = { state: 'TOR_REQUESTED', countdown_s: 9 };
  m2.l3_events = [{ type: 'l3_tor' }];
  h = buildHmiState({ metrics: m2 }, 'live');
  ok('R15 takeover request single chip with countdown',
    h.alerts.items.filter((it) =>
      it.label.startsWith('接管请求')).length === 1
    && h.alerts.items.some((it) => it.label === '接管请求 9s'));
  /* 可选：汇总附另有未知（warn + 栅格全未知 unknown chip） */
  const m3 = clone();
  m3.behavior.left_ok = false;
  m3.occupancy = { grid_w: 2, grid_h: 2, cell_size_m: 0.5,
    frame: 'body', origin_x: 0, origin_y: 0,
    cells_b64: Buffer.from([0, 0, 0, 0]).toString('base64'),
    occupied_cells: 0, free_cells: 0 };
  h = buildHmiState({ metrics: m3 }, 'live');
  ok('R15 summary appends unknown-present',
    h.alerts.summaryText.includes('另有未知')
    && h.alerts.summaryText.startsWith('注意 · 共'));
  /* 可选：live + 大年龄自洽守卫按 stale 判读 */
  h = buildHmiState({ metrics: clone() },
    { state: 'live', dataAgeSec: 120 });
  ok('R15 live with large age downgraded stale',
    h.freshness.state === 'stale' && noAll(h) && noOk(h)
    && h.alerts.summaryText === '严重 · 共1项');
  h = buildHmiState({ metrics: clone() },
    { state: 'live', dataAgeSec: 1 });
  ok('R15 live with small age preserved', h.freshness.state === 'live');
}

/* ── R16 空 label 假正常 + 可选四项 ── */
{
  const base = {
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
  const clone = () => JSON.parse(JSON.stringify(base));
  /* R16-4 空/空白 label + ok tone 不许正常无告警，降 unknown */
  eq('R16 summarizeAlerts empty-label ok unknown',
    summarizeAlerts([{ label: '', tone: 'ok' }]).text, '未知 · 无法判定');
  eq('R16 summarizeAlerts blank-label ok unknown',
    summarizeAlerts([{ label: '   ', tone: 'ok' }]).level, 'unknown');
  eq('R16 summarizeAlerts blank-label crit unknown',
    summarizeAlerts([{ label: '', tone: 'crit' }]).level, 'unknown');
  eq('R16 summarizeAlerts padded-label ok preserved',
    summarizeAlerts([{ label: ' 全部正常 ', tone: 'ok' }]).text,
    '正常 · 无告警');
  eq('R16 summarizeAlerts warn+blank-ok unknown suffix',
    summarizeAlerts([{ label: 'a', tone: 'warn' },
      { label: '', tone: 'ok' }]).text, '注意 · 共1项（另有未知）');
  /* 可选 linkDelay 负值/1e18 域钳位+封顶文案 */
  ok('R16 linkDelay negative clamped ok',
    linkDelayPresentation(-5000, -1, -5).tone === 'ok'
    && linkDelayPresentation(-5000, -1, -5).label === '链路 0ms');
  ok('R16 linkDelay huge capped bad',
    linkDelayPresentation(1e18, 0, 0).tone === 'bad'
    && linkDelayPresentation(1e18, 0, 0).label === '链路延迟超时 >60s'
    && linkDelayPresentation(0, 1e18, 0).label === '链路延迟超时 >60s');
  ok('R16 linkDelay huge raf capped warn',
    linkDelayPresentation(0, 0, 1e18).label === '渲染掉帧 >10s');
  ok('R16 linkDelay normal labels unchanged',
    linkDelayPresentation(8300, 0, 10).label === '链路延迟超时 8.3s'
    && linkDelayPresentation(2200, 0, 10).label === '后端延迟 2.2s');
  /* 可选 freshness 数字串年龄同口径 */
  let h = buildHmiState({ metrics: clone() },
    { state: 'live', dataAgeSec: '120' });
  ok('R16 live numeric-string large age downgraded stale',
    h.freshness.state === 'stale'
    && h.alerts.summaryText === '严重 · 共1项');
  h = buildHmiState({ metrics: clone() },
    { state: 'live', dataAgeSec: '1' });
  ok('R16 live numeric-string small age preserved',
    h.freshness.state === 'live');
  h = buildHmiState({ metrics: clone() },
    { state: 'live', dataAgeSec: '  ' });
  ok('R16 live blank-string age not fabricated',
    h.freshness.state === 'live');
  /* 可选 ODD violations 去重计数 */
  const m = clone();
  m.odd = { in_odd: false,
    violations: ['weather', 'weather', 'visibility', 'weather'] };
  h = buildHmiState({ metrics: m }, 'live');
  ok('R16 ODD duplicate violations dedup count',
    h.alerts.items.some((it) => it.label.includes('共2项违规'))
    && !h.alerts.items.some((it) => it.label.includes('共4项违规')));
  /* R17-6 不可见字符 label + ok tone 仍假正常：零宽/控制
   * 字符剥后无可见字符，降 unknown；带可见字符保 ok */
  for (const inv of ['\u200b', '\u200c\u200d', '\u2060',
      '\x00\x01', '\ufeff\u00ad']) {
    eq('R17 summarizeAlerts invisible-label ok unknown '
      + JSON.stringify(inv),
      summarizeAlerts([{ label: inv, tone: 'ok' }]).text,
      '未知 · 无法判定');
  }
  eq('R17 summarizeAlerts invisible+visible ok preserved',
    summarizeAlerts([{ label: '\u200b全部正常\u2060', tone: 'ok' }]).text,
    '正常 · 无告警');
  /* R18-5 不可见字符集扩容：Unicode 空白全集/双向隔离/
   * 盲文空白/韩文填充符纯 label 降 unknown，带可见保 ok */
  for (const inv of ['\u2000\u2001\u2002\u2003\u2004\u2005',
      '\u2006\u2007\u2008\u2009\u200a', '\u3000', '\u202f',
      '\u205f', '\u1680', '\u2800', '\u3164', '\uffa0',
      '\u2066\u2067\u2068\u2069']) {
    eq('R18 summarizeAlerts invisible-label ok unknown '
      + JSON.stringify(inv),
      summarizeAlerts([{ label: inv, tone: 'ok' }]).text,
      '未知 · 无法判定');
  }
  eq('R18 summarizeAlerts invisible+visible ok preserved',
    summarizeAlerts([{ label: '\u3000全部正常\u2800', tone: 'ok' }]).text,
    '正常 · 无告警');
  /* R19-5 字符类系统核：韩文填充符 U+115F/U+1160（Lo 类
   * Default_Ignorable）、U+2065（Cn 未赋值）、私用区 Co、
   * 孤代理 Cs、标签字符/变体选择符（DI）纯 label 降
   * unknown；U+FFFD 有可见字形保 ok 不误剥。 */
  for (const inv of ['\u115f', '\u1160', '\u115f\u1160',
      '\u2065', '\ue000', '\ud800', '\u{e0001}',
      '\ufe0f', '\u{17b4}', '\u034f']) {
    eq('R19 summarizeAlerts invisible-label ok unknown '
      + JSON.stringify(inv),
      summarizeAlerts([{ label: inv, tone: 'ok' }]).text,
      '未知 · 无法判定');
  }
  eq('R19 summarizeAlerts filler+visible ok preserved',
    summarizeAlerts([{ label: '\u115f全部正常\u1160', tone: 'ok' }]).text,
    '正常 · 无告警');
  eq('R19 summarizeAlerts U+FFFD visible preserved',
    summarizeAlerts([{ label: '\ufffd', tone: 'ok' }]).text,
    '正常 · 无告警');
  /* R17 可选 getter/Proxy 畸形不抛错降 unknown */
  const evil = {};
  Object.defineProperty(evil, 'label',
    { get() { throw new Error('boom'); } });
  eq('R17 summarizeAlerts throwing getter unknown',
    summarizeAlerts([evil]).level, 'unknown');
  eq('R17 summarizeAlerts proxy items unknown',
    summarizeAlerts(new Proxy([], {
      get() { throw new Error('boom'); },
    })).level, 'unknown');
  /* R17 可选 ODD violations trim 去重计数 */
  const m2 = clone();
  m2.odd = { in_odd: false,
    violations: [' weather ', 'weather', 'visibility'] };
  h = buildHmiState({ metrics: m2 }, 'live');
  ok('R17 ODD trim duplicate violations dedup count',
    h.alerts.items.some((it) => it.label.includes('共2项违规'))
    && !h.alerts.items.some((it) => it.label.includes('共3项违规')));
}

done();
