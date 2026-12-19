/**
 * HmiModel.js — HMI 专区纯模型层（无 DOM、无 THREE，可单测）
 *
 * 把 monitor 透传的 `topo`（{ metrics }）归约成 HMI 面板的规范化状态。
 * 唯一事实源：真实数据从 `computeDrivingStatus(metrics)` 复用，不重算几何/前车。
 * 纯观察者；缺字段/畸形字段一律降级占位/未知，绝不抛错、绝不编造
 * （Number(null)=0、bool/空白串强转、原型链键、越界车道全拒）。
 */
import {
  computeDrivingStatus, freshnessPresentation, numOrNull, intOrNull,
  formatTtc, own, asObj, speedOrNull,
} from './DrivingStatus.js';

/** 间隙/前车距去伪精度：≥20m 整数、<20m 一位小数；未知 --。 */
export function formatGapM(v) {
  const n = numOrNull(v);
  if (n === null || n < 0) return '--';
  return (n >= 20 ? Math.round(n) + ' m' : n.toFixed(1) + ' m');
}
import { forwardENU } from '../math/Coord.js';

const MANEUVER_BY_KEY = {
  LEFT_CHANGE: 'left', OVERTAKE_LEFT: 'left',
  RIGHT_CHANGE: 'right', OVERTAKE_RIGHT: 'right',
  U_TURN: 'uturn', UTURN_TRIGGER: 'uturn',
  STOP: 'stop', YIELD: 'yield',
  FOLLOW: 'follow', LOST_LEAD: 'follow', CRUISE: 'cruise',
  BLOCKED: 'blocked', EMERGENCY: 'emergency',
};

const INTENT_BY_MANEUVER = {
  left: '向左变道', right: '向右变道', uturn: '掉头',
  stop: '停止让行', yield: '减速让行', follow: '跟车',
  cruise: '车道保持', blocked: '受阻停车', emergency: '紧急处置',
};

/* 故障/降级原因枚举 → 中文；未知不上屏英文原文。 */
const FAULT_LABELS = {
  sensor_lost: '传感器丢失', perception_timeout: '感知超时',
  localization_lost: '定位丢失', loc_lost: '定位丢失',
  control_timeout: '控制超时', planning_timeout: '规划超时',
  camera_blocked: '摄像头遮挡', lidar_fault: '激光雷达故障',
  brake_fault: '制动故障', steer_fault: '转向故障',
};

function _faultLabel(raw) {
  if (typeof raw !== 'string' || !raw.trim()) return '';
  return own(FAULT_LABELS, raw.trim().toLowerCase()) || '系统故障';
}

function _count(arr) {
  return Array.isArray(arr) ? arr.length : null;
}

/** base64 → Uint8Array。浏览器用 atob，Node 用 Buffer；都没有则 null。 */
function _decodeB64(s) {
  if (typeof s !== 'string' || !s) return null;
  try {
    if (typeof globalThis.atob === 'function') {
      const bin = globalThis.atob(s);
      const a = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) a[i] = bin.charCodeAt(i);
      return a;
    }
    if (globalThis.Buffer && typeof globalThis.Buffer.from === 'function') {
      return new Uint8Array(globalThis.Buffer.from(s, 'base64'));
    }
  } catch (_) { /* 畸形 base64 → 无完整栅格 */ }
  return null;
}

/**
 * 占用栅格诚实归约：grid_w/h 须正整数、cells 长度须 == gw*gh 才算
 * 完整可画；occupied/free 缺失为 null（显示 --，不编造 0）。
 * 尺寸畸形但字段存在 → present:true/complete:false，面板明示不完整，
 * 不冒充已接入、也不假装等待。
 */
function _occupancy(metrics, scene) {
  const src = (metrics.occupancy && typeof metrics.occupancy === 'object'
      && !Array.isArray(metrics.occupancy)) ? metrics.occupancy
    : ((scene.occupancy && typeof scene.occupancy === 'object'
      && !Array.isArray(scene.occupancy)) ? scene.occupancy : null);
  if (!src) return null;
  const gw = intOrNull(src.grid_w, 1, 1024);
  const gh = intOrNull(src.grid_h, 1, 1024);
  const dimsOk = gw !== null && gh !== null && gw * gh <= 1048576;
  const total = dimsOk ? gw * gh : null;
  const cells = dimsOk ? _decodeB64(src.cells_b64) : null;
  const cellsComplete = !!(cells && cells.length === total);
  /* M2 cell 编码域：0 未知 / 1 空闲 / 2 占用；域外值按未知计数，
   * 渲染层同口径画灰，不许当空闲绿。 */
  let actualOccupied = null, actualFree = null, unknownCells = null;
  if (cellsComplete) {
    actualOccupied = 0; actualFree = 0; unknownCells = 0;
    for (let i = 0; i < cells.length; i++) {
      if (cells[i] === 2) actualOccupied++;
      else if (cells[i] === 1) actualFree++;
      else unknownCells++;
    }
  }
  let occupied = intOrNull(src.occupied_cells, 0, 1048576);
  let free = intOrNull(src.free_cells, 0, 1048576);
  /* M2 交叉校验：声称计数须与 gw*gh 及 cells 实际计数一致，
   * 不一致 → 数据不完整且计数撤下（--），不裸报对不上的数字。 */
  let inconsistent = false;
  if (total !== null) {
    if ((occupied !== null && occupied > total)
        || (free !== null && free > total)
        || (occupied !== null && free !== null && occupied + free > total)) {
      inconsistent = true;
    }
    if (cellsComplete) {
      if ((occupied !== null && occupied !== actualOccupied)
          || (free !== null && free !== actualFree)) inconsistent = true;
    }
  }
  if (inconsistent) { occupied = null; free = null; }
  const complete = cellsComplete && !inconsistent;
  return {
    present: true,
    complete,
    inconsistent,
    grid_w: gw,
    grid_h: gh,
    cell_size_m: numOrNull(src.cell_size_m),
    origin_x: numOrNull(src.origin_x),
    origin_y: numOrNull(src.origin_y),
    frame: typeof src.frame === 'string' && src.frame ? src.frame : 'body',
    occupied,
    free,
    actualOccupied,
    actualFree,
    unknownCells,
    cells: complete ? cells : null,
  };
}

/** 车道字段校验：整数且 0 ≤ index < count，否则 -1（未知/回退）。 */
function _laneIndex(raw, count) {
  if (!count || count <= 0) return -1;
  const n = intOrNull(raw, 0, count - 1);
  return n === null ? -1 : n;
}

/**
 * @param {object} topo  monitor 透传的拓扑对象（含 metrics）
 * @param {string|object} [freshness]  新鲜度判读；缺省 unknown，不默认 live。
 */
export function buildHmiState(topo, freshness) {
  const metrics = asObj(asObj(topo).metrics);
  const st = computeDrivingStatus(metrics);
  const scene = asObj(metrics.scene);

  const maneuver = own(MANEUVER_BY_KEY, st.behavior && st.behavior.key) || '';
  const laneText = st.lane ? `L${st.lane.index + 1}/${st.lane.count}` : '--';
  const leadGapText = st.lead ? formatGapM(st.lead.gap) : '--';
  /* TTC 与 HUD 共用 formatTtc：无前车 --、不接近、>30s 封顶。 */
  const leadTtcText = st.lead ? formatTtc(st.lead.ttc) : '--';
  const cruiseKmh = numOrNull(st.cruiseSpeed) !== null ? st.cruiseSpeed * 3.6 : null;
  const tl = st.trafficLight && st.trafficLight.visible ? st.trafficLight : null;

  const occ = _occupancy(metrics, scene);

  const p2p = st.p2p || {};
  const p2pText = p2p.isP2P
    ? `${p2p.stageLabel || ''}${p2p.slotText ? ' · ' + p2p.slotText : ''}`.trim()
    : '—';

  const mb = asObj(metrics.behavior);
  const laneCountPlan = intOrNull(mb.lane_count, 1, 12) !== null
    ? intOrNull(mb.lane_count, 1, 12)
    : (st.lane ? st.lane.count : 0);
  let currentLane = _laneIndex(mb.committed_lane, laneCountPlan);
  if (currentLane < 0 && st.lane) currentLane = st.lane.index;
  const targetLane = _laneIndex(mb.target_lane, laneCountPlan);
  const routeLaneGoal = _laneIndex(mb.route_lane_goal, laneCountPlan);
  let laneChangeDir = '';
  if (targetLane >= 0 && currentLane >= 0 && targetLane !== currentLane) {
    laneChangeDir = targetLane > currentLane ? 'right' : 'left';
  } else if (maneuver === 'left' || maneuver === 'right') {
    laneChangeDir = maneuver;
  }
  let distToLaneDropM = numOrNull(mb.dist_to_lane_drop_m);
  if (distToLaneDropM === null || distToLaneDropM < 0 || distToLaneDropM > 5000) {
    distToLaneDropM = null;
  }
  const gapOrNull = (v) => {
    const n = numOrNull(v);
    return n !== null && n >= 0 && n <= 500 ? n : null;
  };
  const leftGapM = gapOrNull(mb.left_gap);
  const rightGapM = gapOrNull(mb.right_gap);

  /* 轨迹片段：ego/轨迹点坐标全走 numOrNull；任一关键坐标缺失/畸形
   * 整条未知不画（禁 Number(null)=0 把点编造到原点）。速度缺失为
   * null（不编造 0），绘制层只对已知倒挡段标红。 */
  let traj = null;
  const ego = (scene.ego && typeof scene.ego === 'object' && !Array.isArray(scene.ego))
    ? scene.ego : null;
  const trajPath = Array.isArray(scene.trajectory_path) ? scene.trajectory_path : [];
  if (ego && trajPath.length >= 2) {
    const ex = numOrNull(ego.x), ey = numOrNull(ego.y);
    const heading = (numOrNull(ego.heading) !== null
      && Math.abs(ego.heading) <= 4 * Math.PI) ? ego.heading : null;
    if (ex !== null && ey !== null && heading !== null) {
      const [c, s] = forwardENU(heading);
      const pts = [];
      let bad = false;
      for (let i = 0; i < trajPath.length; i++) {
        const p = trajPath[i];
        if (!Array.isArray(p) || p.length < 2) { bad = true; break; }
        const px = numOrNull(p[0]), py = numOrNull(p[1]);
        if (px === null || py === null) { bad = true; break; }
        const dx = px - ex, dy = py - ey;
        pts.push([dx * c + dy * s, -dx * s + dy * c, speedOrNull(p[2])]);
      }
      if (!bad && pts.length >= 2) {
        const clip = [];
        for (let i = 0; i < pts.length; i++) {
          clip.push(pts[i]);
          if (pts[i][0] > 60) break;
        }
        if (clip.length >= 2) traj = { pts: clip };
      }
    }
  }

  const tor = st.tor || { state: '', label: 'L3 未知', tone: 'idle' };
  const odd = st.odd || { label: 'ODD 未知', tone: 'idle', items: [] };
  const l3Count = st.l3EventsKnown ? _count(st.l3Events) : null;

  const degrade = asObj(metrics.degrade);
  const safetyEv = asObj(metrics.safety_evidence);
  const oddRaw = asObj(metrics.odd);
  const alertItems = [];
  const pushAlert = (label, tone) => {
    if (label && !alertItems.some((it) => it.label === label)) {
      alertItems.push({ label, tone });
    }
  };
  const torState = (st.tor && st.tor.state) || '';
  if (torState === 'TOR_REQUESTED') {
    const cd = numOrNull(st.tor.countdown_s);
    pushAlert(cd === null ? '接管请求'
      : '接管请求 ' + Math.max(0, Math.round(cd)) + 's', 'bad');
  } else if (torState === 'MRM') {
    pushAlert('MRM 最小风险', 'bad');
  } else if (torState === 'ACTIVE') {
    pushAlert('L3 激活', 'ok');
  }
  if (degrade.active === true) {
    const reason = _faultLabel(degrade.reason_name) || _faultLabel(degrade.reason);
    pushAlert('降级' + (reason ? ': ' + reason : ''), 'bad');
  }
  const seFault = safetyEv.fault;
  const seFaultObj = asObj(seFault);
  const seFaultType = typeof seFault === 'string' ? seFault
    : (typeof seFaultObj.type === 'string' ? seFaultObj.type
      : (typeof seFaultObj.id === 'string' ? seFaultObj.id : ''));
  if (seFaultType && seFaultType !== 'none') {
    pushAlert('故障: ' + _faultLabel(seFaultType), 'bad');
  }
  const seAction = asObj(safetyEv.action);
  if (seAction.immediate_stop === true) pushAlert('紧急制动', 'bad');
  else if (seAction.mrm_stop === true) pushAlert('MRM 停车', 'bad');
  if (seAction.disable_lane_change === true) pushAlert('禁用变道', 'warn');
  if (st.control && st.control.tone === 'bad') pushAlert(st.control.label, 'bad');
  else if (st.control && st.control.tone === 'warn') pushAlert(st.control.label, 'warn');
  if (st.risk && st.risk.tone === 'bad') pushAlert('碰撞风险', 'bad');
  else if (st.risk && st.risk.tone === 'warn') pushAlert(st.risk.label, 'warn');
  if (mb.blocked === true) pushAlert('前方受阻', 'warn');
  if (mb.trav_blocked === true) pushAlert('可通行受阻', 'warn');
  if (Array.isArray(oddRaw.violations)
      && oddRaw.violations.some((v) => typeof v === 'string' && v.trim())) {
    pushAlert('ODD 越界 '
      + oddRaw.violations.filter((v) => typeof v === 'string' && v.trim()).length, 'warn');
  }
  if (odd.malformed) pushAlert('ODD 数据畸形', 'warn');
  if (oddRaw.in_odd === false) pushAlert('驶出 ODD', 'warn');
  if (oddRaw.loc_diverged === true) pushAlert('定位发散', 'warn');
  if (Array.isArray(st.l3Events)) {
    st.l3Events.slice(0, 3).forEach((ev) => pushAlert(ev.label || '关键事件', ev.tone || 'warn'));
  }
  /* M1「全部正常」须关键面齐备：前车可算 + 行为已知 + 控制已知 +
   * ODD 权威已知；缺任一面只报状态未知/数据不全，不固化假成功。 */
  const behaviorKnown = !!(st.behavior && st.behavior.key
    && st.behavior.label !== '行为未知' && st.behavior.label !== '未决策');
  const controlKnown = !!(st.control && st.control.label
    && st.control.label !== '—' && st.control.label !== '控制模式未知');
  const oddKnown = !!(odd.source === 'authoritative' && !odd.malformed
    && (odd.label === 'ODD 域内' || odd.label === '超出 ODD'));
  const keySurfaces = {
    lead: !!st.leadComputable, behavior: behaviorKnown,
    control: controlKnown, odd: oddKnown,
  };
  const keyComplete = keySurfaces.lead && keySurfaces.behavior
    && keySurfaces.control && keySurfaces.odd;
  if (!alertItems.length && st.hasData && keyComplete) {
    alertItems.push({ label: '全部正常', tone: 'ok' });
  } else if (!alertItems.length && st.hasData) {
    alertItems.push({ label: '状态未知 · 数据不全', tone: 'unknown' });
  }
  if (!st.hasData) alertItems.push({ label: '暂无驾驶数据', tone: 'unknown' });

  /* 新鲜度降级（单处口径）：横幅首 chip 明示状态+年龄（整条一处限定），
   * 非 live 时纯绿色语义项撤下、告警保留；逐芯片不再加前缀，
   * 转色由 HMI 根节点 fresh-* 类统一驱动（含 info 蓝芯片）。 */
  const fresh = freshnessPresentation(freshness);
  const freshState = fresh.state;
  if (freshState !== 'live') {
    for (let i = alertItems.length - 1; i >= 0; i--) {
      if (alertItems[i].tone === 'ok') alertItems.splice(i, 1);
    }
    /* crit 与 warn 分开：stale>30s 横幅 crit 色阶，与诊断/HUD 同严重度。 */
    alertItems.unshift({ label: fresh.label, tone: fresh.tone });
  }

  let alertLevel = 'ok';
  if (alertItems.some((it) => it.tone === 'crit')) alertLevel = 'crit';
  else if (alertItems.some((it) => it.tone === 'bad')) alertLevel = 'bad';
  else if (alertItems.some((it) => it.tone === 'warn')) alertLevel = 'warn';
  else if (alertItems.some((it) => it.tone === 'demo')) alertLevel = 'demo';
  else if (alertItems.some((it) => it.tone === 'unknown')) alertLevel = 'unknown';

  const blinker = (maneuver === 'left' || maneuver === 'right') ? maneuver
    : (torState === 'MRM' ? 'hazard' : '');

  return {
    hasData: !!st.hasData,
    freshness: fresh,
    driving: {
      speedKmh: numOrNull(st.speedKmh),
      speed: numOrNull(st.speed),
      cruiseKmh,
      commandSpeed: numOrNull(st.commandSpeed),
      behavior: st.behavior || { label: '未决策', tone: 'idle', key: '' },
      control: st.control || { label: '—', tone: 'idle' },
      driverMode: st.driverMode || '—',
      scenarioStageText: st.scenarioStageText || '--',
      maneuver,
      laneText,
      throttle: numOrNull(st.throttle),
      brake: numOrNull(st.brake),
      steerDeg: numOrNull(st.steerDeg),
      attitudeText: st.attitudeText || 'P -- · R --',
      muText: st.muText || 'μ=--',
      isSlippery: !!st.isSlippery,
      trafficLight: tl ? { label: tl.label, tone: tl.tone } : null,
      risk: st.risk || { label: '前车未知', tone: 'idle' },
      leadGapText,
      leadTtcText,
      blinker,
    },
    perception: {
      source: st.perceptionSource || '未知',
      gtCount: _count(scene.entities),
      percCount: _count(scene.perception_entities),
      bevText: st.bevText || '—',
      bevCount: intOrNull(st.bevCount, 0, 100000),
      occupancy: occ,
      leadText: st.lead ? `距 ${leadGapText} · TTC ${leadTtcText}`
        : (st.leadComputable ? '前方畅通' : '前车未知'),
      oddLabel: odd.label || 'ODD 未知',
    },
    planning: {
      intent: (maneuver && own(INTENT_BY_MANEUVER, maneuver)) || '意图未知',
      behaviorLabel: (st.behavior && st.behavior.label) || '未决策',
      stageText: st.scenarioStageText || '--',
      p2pText,
      laneCount: laneCountPlan,
      currentLane,
      targetLane,
      laneChangeDir,
      routeLaneGoal,
      targetLaneText: targetLane >= 0 ? `L${targetLane + 1}/${laneCountPlan}` : '--',
      routeLaneText: routeLaneGoal >= 0 ? `L${routeLaneGoal + 1}/${laneCountPlan}` : '--',
      distToLaneDropM,
      leftGapM,
      rightGapM,
      leftOk: typeof mb.left_ok === 'boolean' ? mb.left_ok : null,
      rightOk: typeof mb.right_ok === 'boolean' ? mb.right_ok : null,
      blocked: mb.blocked === true,
      travBlocked: mb.trav_blocked === true,
      upcomingOwnLanes: intOrNull(mb.upcoming_own_lanes, 0, 12) !== null
        ? intOrNull(mb.upcoming_own_lanes, 0, 12) : -1,
      traj,
    },
    diag: {
      freshnessLabel: fresh.label,
      freshnessTone: fresh.tone,
      locLabel: p2p.locLabel || '—',
      locTone: p2p.locTone || 'idle',
      torLabel: tor.label || 'L3 未知',
      torTone: tor.tone || 'idle',
      torState: tor.state || '',
      l3Count,
      oddLabel: odd.label || 'ODD 未知',
      oddTone: odd.tone || 'idle',
      oddItems: Array.isArray(odd.items) ? odd.items.slice() : [],
      controlLabel: (st.control && st.control.label) || '—',
      controlTone: (st.control && st.control.tone) || 'idle',
      behaviorLabel: (st.behavior && st.behavior.label) || '未决策',
      behaviorTone: (st.behavior && st.behavior.tone) || 'idle',
      keySurfaces,
      keyComplete,
      keySurfaceText: '前车' + (keySurfaces.lead ? '✓' : '?')
        + ' 行为' + (keySurfaces.behavior ? '✓' : '?')
        + ' 控制' + (keySurfaces.control ? '✓' : '?')
        + ' ODD' + (keySurfaces.odd ? '✓' : '?'),
      l3Text: Array.isArray(st.l3Events) && st.l3Events.length
        ? st.l3Events.slice(0, 3).map((e) => e.label).join(' · ')
        : (st.l3EventsKnown ? '无' : '--'),
    },
    alerts: { level: alertLevel, items: alertItems },
  };
}
