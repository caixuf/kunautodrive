/**
 * HmiModel.js — HMI 专区纯模型层（无 DOM、无 THREE，可单测）
 *
 * 把 monitor 透传的 `topo`（{ metrics }）归约成 HMI 面板的规范化状态。
 * 唯一事实源：真实数据从 `computeDrivingStatus(metrics)` 复用，不重算几何/前车。
 * 纯观察者；缺字段/畸形字段一律降级占位/未知，绝不抛错、绝不编造
 * （Number(null)=0、bool/空白串强转、原型链键、越界车道全拒）。
 */
import {
  computeDrivingStatus, applyFreshnessToStatus, freshnessPresentation,
  numOrNull, intOrNull,
  formatTtc, own, asObj, speedOrNull, inRange, hasVisibleText,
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
  /* R6 截断/畸形 base64 严格校验：长度须 4 的倍数、字符集与
   * padding 合法——Node Buffer 对畸形串静默忽略字符会把截断
   * 数据解成看似完整的栅格，必须先挡。 */
  if (s.length % 4 !== 0 || !/^[A-Za-z0-9+/]*={0,2}$/.test(s)) return null;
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
export const OCC_MIN_KNOWN_RATIO = 0.5;
const OCC_FRAMES = { body: 1, ego: 1, vehicle: 1, base_link: 1 };
function _occupancyOne(src) {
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
  /* R7 occupied/free present-but-malformed（'x'/bool/负值/小数）：
   * 标记计数畸形且不静默用 actual 补齐——声称计数坏掉说明
   * 生产者口径不可信，补齐会把畸形洗成完整接入。缺失才补。 */
  const present0 = (v) => v !== undefined && v !== null;
  const occupiedMalformed = present0(src.occupied_cells) && occupied === null;
  const freeMalformed = present0(src.free_cells) && free === null;
  const countMalformed = occupiedMalformed || freeMalformed;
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
  /* R4 全未知栅格：cells 全 0/域外 = 没有任何已知覆盖，不完整、
   * 不标已接入（画一整块灰冒充接入是假成功）。 */
  const allUnknown = !!(cellsComplete && total !== null && unknownCells === total);
  /* R4 计数缺失用 cells 实际计数补（声称缺失 ≠ 未知，实际可数）；
   * 声称与实际不一致时仍撤下计数并明示 inconsistent。 */
  if (cellsComplete && !inconsistent) {
    if (occupied === null && !occupiedMalformed) occupied = actualOccupied;
    if (free === null && !freeMalformed) free = actualFree;
  }
  /* R5 最低已知覆盖阈值 50%：已知格不过半时未知占主导，栅格
   * 对前方空间的陈述不可信——不 complete、不标已接入、阻断
   * 全部正常。依据：过半是「已知多于未知」的最低可陈述线，
   * 真实链路已知 100%（108×37），阈值不误伤正常接入；用精确
   * 比例判定（49.9% 显示 50% 仍不完整），不靠四舍五入过线。 */
  const knownRatio = (cellsComplete && total)
    ? (actualOccupied + actualFree) / total : null;
  const lowCoverage = !!(cellsComplete && knownRatio !== null
    && knownRatio < OCC_MIN_KNOWN_RATIO);
  /* R6 尺寸几何畸形阻断：cell_size 在场畸形/缺失、origin 在场
   * 畸形、物理尺寸超合理域（>500m）、cells_b64 在场非串/截断，
   * 一律不 complete。frame 不编造：缺失/未知坐标系明示未知且
   * 不 complete（按车身系画未知系栅格是假成功）。 */
  const present = (v) => v !== undefined && v !== null;
  const cellSize = inRange(src.cell_size_m, 0.01, 10);
  /* R7 origin 缺失/天文值阻断：frame 只许车身系（body/ego/
   * vehicle/base_link），origin 是车身系偏移，缺失则栅格落点
   * 不明、|origin|>1000m 是天文畸形，均不 complete 不画。
   * cells_b64 缺失 / grid 尺寸畸形同样 present-incomplete。 */
  const originX = inRange(src.origin_x, -1000, 1000);
  const originY = inRange(src.origin_y, -1000, 1000);
  const originMissing = !present(src.origin_x) || !present(src.origin_y);
  const cellsMissing = !present(src.cells_b64);
  const dimsMalformed = !dimsOk;
  const geometryMalformed = !!(
    (present(src.cells_b64) && typeof src.cells_b64 !== 'string')
    || (dimsOk && present(src.cells_b64) && !cellsComplete)
    || cellSize === null
    || originMissing || originX === null || originY === null
    || (dimsOk && cellSize !== null
      && (gw * cellSize > 500 || gh * cellSize > 500)));
  const frameRaw = typeof src.frame === 'string' ? src.frame.trim().toLowerCase() : '';
  const frameKnown = !!own(OCC_FRAMES, frameRaw);
  const complete = cellsComplete && !inconsistent && !allUnknown && !lowCoverage
    && !geometryMalformed && frameKnown && !countMalformed;
  const knownPct = knownRatio === null ? null : Math.round(knownRatio * 100);
  return {
    present: true,
    complete,
    geometryMalformed,
    frameKnown,
    inconsistent,
    allUnknown,
    lowCoverage,
    knownRatio,
    knownPct,
    grid_w: gw,
    grid_h: gh,
    cell_size_m: inRange(src.cell_size_m, 0.01, 10),
    /* 物理尺寸：grid_h 横向格数、grid_w 纵向前向格数（绘制同口径） */
    width_m: (gw !== null && gh !== null && inRange(src.cell_size_m, 0.01, 10) !== null)
      ? gh * inRange(src.cell_size_m, 0.01, 10) : null,
    depth_m: (gw !== null && gh !== null && inRange(src.cell_size_m, 0.01, 10) !== null)
      ? gw * inRange(src.cell_size_m, 0.01, 10) : null,
    origin_x: originX,
    origin_y: originY,
    originMissing,
    cellsMissing,
    dimsMalformed,
    countMalformed,
    occupiedMalformed,
    freeMalformed,
    /* 双源内容比对用原始 cells（_occupancy 出口删除，不外泄） */
    _cells: cellsComplete ? cells : null,
    frame: frameKnown ? frameRaw : null,
    occupied,
    free,
    actualOccupied,
    actualFree,
    unknownCells,
    cells: complete ? cells : null,
  };
}

/* R6 双源 occupancy 取更严：metrics 与 scene 两源都在场时逐源
 * 归约，任一源不完整/不一致/低覆盖/几何畸形/坐标系未知，
 * 整体不 complete 并明示；两源都完整但尺寸/计数打架同样
 * inconsistent。呈现取更严一源，不拿好源压坏源。 */
function _occupancy(metrics, scene) {
  const isObj = (v) => v && typeof v === 'object' && !Array.isArray(v);
  const a = isObj(metrics.occupancy) ? _occupancyOne(metrics.occupancy) : null;
  const b = isObj(scene.occupancy) ? _occupancyOne(scene.occupancy) : null;
  /* 任一源在场但类型畸形（非对象）同样更严：不许丢弃坏源。 */
  const malformedSrc = (('occupancy' in metrics && metrics.occupancy != null && !a)
    || ('occupancy' in scene && scene.occupancy != null && !b));
  if (!a && !b) {
    return malformedSrc ? {
      present: true, complete: false, geometryMalformed: true,
      frameKnown: false, inconsistent: true, allUnknown: false,
      lowCoverage: false, knownRatio: null, knownPct: null,
      grid_w: null, grid_h: null, cell_size_m: null, width_m: null,
      depth_m: null, origin_x: null, origin_y: null, frame: null,
      occupied: null, free: null, actualOccupied: null,
      actualFree: null, unknownCells: null, cells: null,
      originMissing: true, cellsMissing: true, dimsMalformed: true,
      countMalformed: false, occupiedMalformed: false, freeMalformed: false,
    } : null;
  }
  if (!a || !b) {
    const only = { ...(a || b) };
    delete only._cells;
    return malformedSrc
      ? { ...only, complete: false, inconsistent: true, cells: null }
      : only;
  }
  /* R7 双源比内容不只比计数：占用位置逐格比、frame 打架
   * （body vs ego 同为已知系但落点不同）、origin 打架/一缺一有，
   * 任一不一致 → inconsistent 不 complete。计数相同但占用
   * 位置镜像是典型假一致，旧口径只比计数会放行。 */
  let cellsDisagree = false;
  if (a._cells && b._cells) {
    if (a._cells.length !== b._cells.length) cellsDisagree = true;
    else {
      for (let i = 0; i < a._cells.length; i++) {
        if (a._cells[i] !== b._cells[i]) { cellsDisagree = true; break; }
      }
    }
  }
  const frameDisagree = a.frameKnown && b.frameKnown && a.frame !== b.frame;
  const originDisagree = (a.origin_x === null) !== (b.origin_x === null)
    || (a.origin_y === null) !== (b.origin_y === null)
    || (a.origin_x !== null && b.origin_x !== null
      && Math.abs(a.origin_x - b.origin_x) > 1e-6)
    || (a.origin_y !== null && b.origin_y !== null
      && Math.abs(a.origin_y - b.origin_y) > 1e-6);
  const disagree = a.grid_w !== b.grid_w || a.grid_h !== b.grid_h
    || a.actualOccupied !== b.actualOccupied
    || a.actualFree !== b.actualFree
    || a.cell_size_m !== b.cell_size_m
    || cellsDisagree || frameDisagree || originDisagree;
  const stricter = (!a.complete && b.complete) ? a
    : ((a.complete && !b.complete) ? b
      : ((a.knownRatio ?? 1) <= (b.knownRatio ?? 1) ? a : b));
  const merged = {
    ...stricter,
    complete: a.complete && b.complete && !disagree,
    inconsistent: a.inconsistent || b.inconsistent || disagree,
    allUnknown: a.allUnknown || b.allUnknown,
    lowCoverage: a.lowCoverage || b.lowCoverage,
    geometryMalformed: a.geometryMalformed || b.geometryMalformed,
    countMalformed: a.countMalformed || b.countMalformed,
    occupiedMalformed: a.occupiedMalformed || b.occupiedMalformed,
    freeMalformed: a.freeMalformed || b.freeMalformed,
    originMissing: a.originMissing || b.originMissing,
    cellsMissing: a.cellsMissing || b.cellsMissing,
    dimsMalformed: a.dimsMalformed || b.dimsMalformed,
    frameKnown: a.frameKnown && b.frameKnown,
    knownRatio: Math.min(a.knownRatio ?? 1, b.knownRatio ?? 1),
    knownPct: Math.min(a.knownPct ?? 100, b.knownPct ?? 100),
    cells: (a.complete && b.complete && !disagree) ? stricter.cells : null,
  };
  delete merged._cells;
  return merged;
}

/**
 * R4 告警字段 present-but-malformed：字段在场但类型畸形（尤其畸形
 * 真值 'true'/1/{}）时，旧口径 `=== true` 会静默当无告警——必须
 * 明示畸形并阻断「全部正常」。缺失不算畸形（无此面），null 不算。
 */
export function malformedAlertFieldNames(metrics, mb) {
  const m = asObj(metrics);
  const b = asObj(mb);
  const cd = asObj(m.control_debug);
  const has = (o, k) => Object.prototype.hasOwnProperty.call(o, k)
    && o[k] !== null && o[k] !== undefined;
  const badBool = (o, k) => has(o, k) && typeof o[k] !== 'boolean';
  const names = [];
  if (has(m, 'degrade')) {
    const d = m.degrade;
    if (typeof d !== 'object' || Array.isArray(d)) names.push('degrade');
    else {
      if (badBool(d, 'active')) names.push('degrade.active');
      /* 真实后端 degrade.reason 是数值枚举码（0=none），reason_name
       * 才是字符串；对象/数组/bool 才是畸形。 */
      if (has(d, 'reason') && typeof d.reason !== 'string'
          && !(typeof d.reason === 'number' && Number.isFinite(d.reason))) names.push('degrade.reason');
      if (has(d, 'reason_name') && typeof d.reason_name !== 'string') names.push('degrade.reason_name');
    }
  }
  if (has(m, 'safety_evidence')) {
    const se = m.safety_evidence;
    if (typeof se !== 'object' || Array.isArray(se)) names.push('safety_evidence');
    else {
      if (has(se, 'fault') && se.fault !== '') {
        const f = se.fault;
        if (typeof f !== 'string'
            && !(typeof f === 'object' && !Array.isArray(f)
              && (typeof f.type === 'string' || typeof f.id === 'string'))) names.push('safety.fault');
      }
      if (has(se, 'action')) {
        const a = se.action;
        if (typeof a !== 'object' || Array.isArray(a)) names.push('safety.action');
        else {
          if (badBool(a, 'immediate_stop')) names.push('safety.immediate_stop');
          if (badBool(a, 'mrm_stop')) names.push('safety.mrm_stop');
          if (badBool(a, 'disable_lane_change')) names.push('safety.disable_lane_change');
        }
      }
    }
  }
  /* R8 间隙 present-malformed 进告警畸形：'x'/bool/数组/超域
   * 不许静默当间隙未知还报全部正常；哨兵 -1 是已知未知编码
   * （不显 -1.0m 的既有口径），不算畸形不刷横幅。 */
  for (const k of ['left_gap', 'right_gap']) {
    if (!has(b, k)) continue;
    const v = b[k];
    if (v === -1) continue;
    const n = numOrNull(v);
    if (n === null || n < 0 || n > 500) names.push(k);
  }
  if (badBool(b, 'blocked')) names.push('blocked');
  if (badBool(b, 'trav_blocked')) names.push('trav_blocked');
  /* R5 hazard 非 boolean → 告警畸形（'true'/1 不许静默当无危险） */
  if (badBool(cd, 'hazard')) names.push('hazard');
  const odd = asObj(m.odd);
  if (badBool(odd, 'in_odd')) names.push('odd.in_odd');
  if (badBool(odd, 'loc_diverged')) names.push('odd.loc_diverged');
  return names;
}
export function malformedAlertFields(metrics, mb) {
  return malformedAlertFieldNames(metrics, mb).length > 0;
}

/**
 * R5 degrade/safety 矛盾字段：字段各自类型合法但互相打架时
 * 同样 warn + 阻断全部正常，不许挑好听的那半报喜。
 *  - degrade.active=false 却带非 none 原因（reason_name/reason）
 *  - degrade.active=true 却明示 reason=none
 *  - safety.fault 明示 none/空 却有 immediate_stop/mrm/禁用变道动作
 *  - odd.in_odd=true 却 loc_diverged=true
 */
export function contradictoryAlertFields(metrics) {
  const m = asObj(metrics);
  const out = [];
  const d = asObj(m.degrade);
  const reasonName = typeof d.reason_name === 'string'
    ? d.reason_name.trim().toLowerCase() : '';
  const reasonStr = typeof d.reason === 'string' ? d.reason.trim().toLowerCase() : '';
  const reasonNum = typeof d.reason === 'number' && Number.isFinite(d.reason)
    ? d.reason : null;
  const hasReason = (reasonName && reasonName !== 'none')
    || (reasonStr && reasonStr !== 'none')
    || (reasonNum !== null && reasonNum !== 0);
  const explicitNone = reasonName === 'none' || reasonStr === 'none' || reasonNum === 0;
  if (d.active === false && hasReason) out.push('degrade未激活却有降级原因');
  if (d.active === true && explicitNone && !hasReason) out.push('degrade激活却无原因');
  const se = asObj(m.safety_evidence);
  const faultRaw = se.fault;
  const faultType = typeof faultRaw === 'string' ? faultRaw.trim().toLowerCase()
    : (faultRaw && typeof faultRaw === 'object'
      ? String(faultRaw.type || faultRaw.id || '').trim().toLowerCase() : '');
  const faultExplicitNone = faultRaw === '' || faultType === 'none';
  const act = asObj(se.action);
  if (faultExplicitNone && (act.immediate_stop === true || act.mrm_stop === true
      || act.disable_lane_change === true)) {
    out.push('safety无故障却有停车动作');
  }
  const odd = asObj(m.odd);
  if (odd.in_odd === true && odd.loc_diverged === true) {
    out.push('ODD域内却定位发散');
  }
  return out;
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
/* R15 告警汇总单处判读（模型出文案、面板回落共用同一函数，
 * 不许两处口径漂移）：最高严重度 + 共N项（N 只数 crit/bad/
 * warn chip）+ 多级分级计数 + 另有未知附注。无 crit/bad/warn
 * 时按最高 tone 说话：unknown=无法判定、demo=不作告警判定
 * （旧「未知/演示 · 无告警」是变相全部正常，R15 废除），
 * 只有真 ok（live 全清）才许「正常 · 无告警」。items 畸形
 * 条目（非对象/非字符串或空/空白 label/tone 不在白名单）
 * 按 unknown 计，不抛错、不借绿（R16：{label:'',tone:'ok'}
 * 旧口径汇总「正常 · 无告警」假正常，面板同口径降 unknown）。 */
const SEV_LABEL = { crit: '严重', bad: '告警', warn: '注意',
  unknown: '未知', demo: '演示', ok: '正常' };
const ALERT_TONES = ['crit', 'bad', 'warn', 'unknown', 'demo',
  'idle', 'info', 'ok'];
export function summarizeAlerts(items) {
  /* R17 可选 getter/Proxy 畸形不抛错：items 本身或条目
   * label/tone getter 抛错一律降 unknown，不借绿不崩。 */
  let list = [];
  try { list = Array.isArray(items) ? [...items] : []; } catch { list = []; }
  const counts = { crit: 0, bad: 0, warn: 0 };
  let hasUnknown = false, hasDemo = false, hasOk = false;
  for (const it of list) {
    let tone = 'unknown';
    try {
      /* R17-6 label 有效性=含可见字符（hasVisibleText 单处
       * 判读）：纯零宽/控制字符 label + ok tone 仍假正常，
       * 与空/空白同降 unknown。 */
      if (it && typeof it === 'object' && hasVisibleText(it.label)
          && ALERT_TONES.includes(it.tone)) tone = it.tone;
    } catch { tone = 'unknown'; }
    if (Object.prototype.hasOwnProperty.call(counts, tone)) {
      counts[tone] += 1;
    } else if (tone === 'unknown') hasUnknown = true;
    else if (tone === 'demo') hasDemo = true;
    else if (tone === 'ok') hasOk = true;
  }
  const total = counts.crit + counts.bad + counts.warn;
  const level = counts.crit > 0 ? 'crit'
    : counts.bad > 0 ? 'bad'
    : counts.warn > 0 ? 'warn'
    : hasDemo ? 'demo'
    : (hasUnknown || !hasOk) ? 'unknown' : 'ok';
  let text;
  if (total > 0) {
    const graded = ['crit', 'bad', 'warn'].filter((t) => counts[t] > 0);
    const parts = graded.length > 1
      ? graded.map((t) => SEV_LABEL[t] + counts[t]) : [];
    if (hasUnknown) parts.push('另有未知');
    text = SEV_LABEL[level] + ' · 共' + total + '项'
      + (parts.length ? '（' + parts.join('·') + '）' : '');
  } else if (level === 'demo') text = '演示 · 不作告警判定';
  else if (level === 'unknown') text = '未知 · 无法判定';
  else text = '正常 · 无告警';
  return { level, text, counts: { ...counts, total } };
}

/* R15 链路延迟 diag 单处判读（app.js HUD diag 与本模型汇总
 * 共用，禁止双判）：帧间 sim 步长 / SSE 间隔超 3.5s 冻结
 * 阈值 = 链路延迟超时 bad；后端/SSE 延迟与渲染掉帧 warn；
 * 其余 DIAG ok。warn/bad 级由 buildHmiState 纳入横幅 chip +
 * 汇总最高级 + 关键面后缀，HUD 边框同 tone——diag 不再
 * tone-bad 却与 live 绿/注意汇总同屏打架。畸形输入按 0，
 * 不编造延迟。 */
export function linkDelayPresentation(simGapMs, sseGapMs, rafMs) {
  /* R16 可选域钳位：负值按 0（不编造负延迟/负帧时），
   * 1e18 级畸形大值封顶文案（>60s/>10s），不裸报天文数字。 */
  const clampMs = (v) => Math.min(Math.max(numOrNull(v) ?? 0, 0), 3600000);
  const sim = clampMs(simGapMs);
  const sse = clampMs(sseGapMs);
  const raf = clampMs(rafMs);
  const secText = (ms) => (ms > 60000 ? '>60s'
    : (ms / 1000).toFixed(1) + 's');
  if (sim > 3500 || sse > 3500) {
    return { label: '链路延迟超时 ' + secText(Math.max(sim, sse)),
      tone: 'bad' };
  }
  if (sim > 200) {
    return { label: '后端延迟 ' + (sim >= 1000
      ? secText(sim) : Math.round(sim) + 'ms'),
      tone: 'warn' };
  }
  if (raf > 33) {
    return { label: '渲染掉帧 ' + (raf > 10000 ? '>10s'
      : Math.round(raf) + 'ms'), tone: 'warn' };
  }
  if (sse > 250) {
    return { label: 'SSE 延迟 ' + (sse >= 1000
      ? secText(sse) : Math.round(sse) + 'ms'),
      tone: 'warn' };
  }
  return { label: '链路 ' + raf.toFixed(0) + 'ms', tone: 'ok' };
}

export function buildHmiState(topo, freshness, linkDiag) {
  const metrics = asObj(asObj(topo).metrics);
  const st = computeDrivingStatus(metrics);
  /* 新鲜度单源（render）：展示面走 applyFreshnessToStatus 统一降级
   * （ok/info 前缀+色调、非 live 不绿）；告警聚合仍用原始 st 判读，
   * 降级产生的 warn 不是真告警，不进横幅/不阻断（hud 严重度口径）。
   * freshness 缺省/非法由 freshnessPresentation 归 unknown，不默认 live。 */
  const fresh = freshnessPresentation(freshness, !!st.hasData);
  const stDegraded = applyFreshnessToStatus(st, fresh.state);
  /* HMI 面整条一处限定（横幅首 chip + 根节点 fresh-*，hud 口径）：
   * 展示标签剥掉纯函数层前缀、保留降级色调，不逐芯片重复限定。 */
  const stripPrefix = (item) => (!item || typeof item.label !== 'string')
    ? item
    : { ...item, label: item.label.replace(/^(最后已知·|演示·)/, '') };
  const stDisp = {
    ...stDegraded,
    behavior: stripPrefix(stDegraded.behavior),
    control: stripPrefix(stDegraded.control),
    risk: stripPrefix(stDegraded.risk),
    tor: stripPrefix(stDegraded.tor),
    trafficLight: stripPrefix(stDegraded.trafficLight),
    odd: stDegraded.odd ? { ...stripPrefix(stDegraded.odd),
      items: (stDegraded.odd.items || []).map(stripPrefix) } : stDegraded.odd,
    muText: typeof stDegraded.muText === 'string'
      ? stDegraded.muText.replace(/^(最后已知·|演示·)/, '') : stDegraded.muText,
  };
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
  /* R4 轨迹坐标合理域：ego/点坐标 ±1e6、相对前向 [-100,500]m、
   * 横向 ±200m、点数 ≤2000；1e18 式畸形整条未知不画，更不许把
   * 天文 maxF 喂给绘制层标尺循环冻结页面。 */
  if (ego && trajPath.length >= 2 && trajPath.length <= 2000) {
    const ex = inRange(ego.x, -1e6, 1e6), ey = inRange(ego.y, -1e6, 1e6);
    const heading = inRange(ego.heading, -4 * Math.PI, 4 * Math.PI);
    if (ex !== null && ey !== null && heading !== null) {
      const [c, s] = forwardENU(heading);
      const pts = [];
      let bad = false;
      for (let i = 0; i < trajPath.length; i++) {
        const p = trajPath[i];
        if (!Array.isArray(p) || p.length < 2) { bad = true; break; }
        const px = inRange(p[0], -1e6, 1e6), py = inRange(p[1], -1e6, 1e6);
        if (px === null || py === null) { bad = true; break; }
        const dx = px - ex, dy = py - ey;
        const fwd = dx * c + dy * s, lat = -dx * s + dy * c;
        if (fwd < -100 || fwd > 500 || lat < -200 || lat > 200) { bad = true; break; }
        pts.push([fwd, lat, speedOrNull(p[2])]);
      }
      if (!bad && pts.length >= 2) {
        const clip = [];
        for (let i = 0; i < pts.length; i++) {
          clip.push(pts[i]);
          if (pts[i][0] > 60) break;
        }
        if (clip.length >= 2) {
          const maxF = Math.max(...clip.map((q) => q[0]));
          traj = {
            pts: clip,
            laneWidth: inRange(asObj(scene.lane).width, 1, 12) !== null
              ? inRange(asObj(scene.lane).width, 1, 12) : 3.5,
            summaryText: '前向 ' + Math.max(0, Math.round(maxF)) + ' m · '
              + clip.length + ' 点',
          };
        }
      }
    }
  }

  const tor = st.tor || { state: '', label: 'L3 未知', tone: 'idle' };
  const odd = st.odd || { label: 'ODD 未知', tone: 'idle', items: [] };
  const torDisp = stDisp.tor || tor;
  const oddDisp = stDisp.odd || odd;
  const tlDisp = stDisp.trafficLight && stDisp.trafficLight.visible
    ? stDisp.trafficLight : null;
  const l3Count = st.l3EventsKnown ? _count(st.l3Events) : null;

  const degrade = asObj(metrics.degrade);
  const safetyEv = asObj(metrics.safety_evidence);
  const oddRaw = asObj(metrics.odd);
  const alertItems = [];
  const pushAlert = (label, tone) => {
    if (!label) return;
    if (alertItems.some((it) => it.label === label)) return;
    /* R6 MRM 语义去重真生效：MRM 停车/最小风险/减速/行为紧急
     * 中的 MRM 同一件事只报一条规范 chip。R5 截图真数据出现
     * 双 MRM chip（去重未在真链生效），本轮以规范化合并 +
     * 真数据形状回归（tor 非 MRM、safety mrm_stop + control
     * MRM + l3 mrm 三源同帧）锁死：后续 MRM 源只升级已有
     * chip 文案（含停车信息），绝不新增第二条。 */
    /* R15 接管请求语义去重：TOR chip（带倒计时）与 l3 事件
     * chip（裸「接管请求」）同一件事只报一条，保留带倒计时
     * 的信息量大者，tone 取 bad 不降级。 */
    if (label.startsWith('接管请求')) {
      const existing = alertItems.find((it) =>
        it.label.startsWith('接管请求'));
      if (existing) {
        if (label.length > existing.label.length) existing.label = label;
        existing.tone = 'bad';
        return;
      }
      alertItems.push({ label, tone: 'bad' });
      return;
    }
    if (label.includes('MRM')) {
      const existing = alertItems.find((it) => it.label.includes('MRM'));
      if (existing) {
        if (label.includes('停车') && !existing.label.includes('停车')) {
          existing.label = 'MRM 最小风险·停车';
        }
        existing.tone = 'bad';
        return;
      }
      alertItems.push({
        label: label.includes('停车') ? 'MRM 最小风险·停车' : 'MRM 最小风险',
        tone: 'bad',
      });
      return;
    }
    alertItems.push({ label, tone });
  };
  /* R15 新鲜度判读已在 st 后提前（fresh）：链路 diag 是否纳入
   * 汇总取决于 live 与否，须在全部正常判定前入列。 */
  const freshState = fresh.state;
  /* R15 E3：live 且有数据时，diag warn/bad（链路延迟超时/
   * 后端延迟/SSE 延迟/渲染掉帧）作为一条横幅 chip 纳入
   * 汇总计数与最高级——diag/汇总/关键面/HUD 边框四处同
   * 最高严重度。非 live 时 diag 可见面是新鲜度年龄，链路
   * 项不重复计数；无数据时 diag 是等待驾驶数据，同样不入。 */
  const linkPres = (linkDiag && typeof linkDiag === 'object')
    ? linkDelayPresentation(linkDiag.simGapMs, linkDiag.sseGapMs,
        linkDiag.rafMs)
    : null;
  if (linkPres && freshState === 'live' && st.hasData
      && (linkPres.tone === 'warn' || linkPres.tone === 'bad')) {
    pushAlert(linkPres.label, linkPres.tone);
  }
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
  /* R6 degrade reason-only 不静默：active 缺失/未激活但带非
   * none 原因，同样报降级（旧口径只看 active===true）。 */
  /* R7 reason_name='none' 不许压真原因：两字段独立判读，none/
   * 空/0 只表示该字段无原因，另一字段的真原因照常报降级；
   * 旧口径 reason_name 优先且 'none' 被映射成系统故障，
   * 真原因被吞、active 缺失时整条降级静默。 */
  const realFault = (raw) => {
    if (typeof raw !== 'string') return '';
    const t = raw.trim().toLowerCase();
    return (!t || t === 'none') ? '' : _faultLabel(raw);
  };
  const degradeReason = realFault(degrade.reason_name)
    || realFault(degrade.reason)
    || ((typeof degrade.reason === 'number' && degrade.reason !== 0)
      ? '系统故障' : '');
  const degradeReasonPresent = degradeReason !== '';
  if (degrade.active === true || degradeReasonPresent) {
    pushAlert('降级' + (degradeReason ? ': ' + degradeReason : ''), 'bad');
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
  else if (st.control && st.control.tone === 'warn') {
    pushAlert(st.control.label, 'warn');
  }
  /* 告警聚合用原始 st：新鲜度降级（stDisp 的 ok→warn+前缀）不是
   * 真告警，不进聚合；真 caution warn（注意前车）照常进。 */
  if (st.risk && st.risk.tone === 'bad') pushAlert('碰撞风险', 'bad');
  else if (st.risk && st.risk.tone === 'warn') pushAlert(st.risk.label, 'warn');
  /* R5 受阻只报一处：risk 面已收敛为前方受阻，横幅不重复堆。 */
  if (mb.trav_blocked === true && mb.blocked !== true
      && !(st.risk && st.risk.label === '前方受阻')) pushAlert('可通行受阻', 'warn');
  /* R5 ODD 横幅去重分级：一件事一 chip——超出只报一条带首因，
   * 不再 ODD越界+驶出ODD+定位发散 三连同义；畸形指名字段。 */
  /* R16 可选去重计数：重复 violation 只算一项（与 oddInfo
   * 明细去重同口径），共N项违规不被重复条目灌水。 */
  const oddViols = Array.isArray(oddRaw.violations)
    ? [...new Set(oddRaw.violations
      .filter((v) => hasVisibleText(v)).map((v) => v.trim()))] : [];
  if (odd.label === '超出 ODD') {
    const firstBad = (odd.items || []).find((it) => it.tone === 'bad'
      && !String(it.label).startsWith('ODD 明细畸形'));
    /* R14 ODD 超出横幅与 HUD/诊断 ODD tone 同级 bad（旧 warn
     * 横幅 + 注意汇总 + 关键面严重告警三处词汇打架）。 */
    pushAlert('超出 ODD' + (firstBad ? '·' + firstBad.label
        : (oddRaw.loc_diverged === true ? '·定位发散' : ''))
      /* R15 G6：chip 的项数是 ODD 违规数，与汇总「共N项」
       * （告警 chip 数）是两个物——明示「共N项违规」区分
       * 口径，旧「等N项」与汇总同屏撞词。 */
      + (oddViols.length > 1
        ? ' 共' + oddViols.length + '项违规' : ''), 'bad');
  } else if (oddRaw.loc_diverged === true) {
    pushAlert('定位发散', 'warn');
  }
  if (odd.malformed) {
    const fields = (odd.malformedFields || []).join('/');
    pushAlert('ODD 数据畸形' + (fields ? '·' + fields : ''), 'warn');
  }
  if (Array.isArray(st.l3Events)) {
    st.l3Events.slice(0, 3).forEach((ev) => pushAlert(ev.label || '关键事件', ev.tone || 'warn'));
  }
  /* R4 全部正常前提补全：以下任一成立都不许「全部正常」——
   * risk 未知、behavior warn/bad（EMERGENCY 等）、TOR/L3 未知、
   * 栅格计数不一致/全未知、告警字段 present-but-malformed、
   * 速度/车道缺失、μ 缺失或湿滑。warn/bad 级直接进横幅，
   * unknown 级记 blocker 并落「状态未知 · 数据不全」。 */
  const allNormalBlockers = [];
  if (!st.risk || st.risk.level === 'unknown') allNormalBlockers.push('risk-unknown');
  if (st.behavior && (st.behavior.tone === 'warn' || st.behavior.tone === 'bad')) {
    allNormalBlockers.push('behavior-' + st.behavior.tone);
    pushAlert('行为: ' + st.behavior.label, st.behavior.tone);
  }
  if (!torState || tor.label === 'L3 未知') allNormalBlockers.push('tor-unknown');
  if (occ && occ.inconsistent) {
    allNormalBlockers.push('occupancy-inconsistent');
    pushAlert('占用栅格计数不一致', 'warn');
  }
  if (occ && occ.allUnknown) {
    allNormalBlockers.push('occupancy-all-unknown');
    pushAlert('占用栅格全未知', 'unknown');
  }
  if (occ && occ.lowCoverage && !occ.allUnknown) {
    allNormalBlockers.push('occupancy-low-coverage');
    pushAlert('占用栅格覆盖不足 ' + occ.knownPct + '%', 'warn');
  }
  const malformedNames = malformedAlertFieldNames(metrics, mb);
  if (malformedNames.length) {
    allNormalBlockers.push('alert-fields-malformed');
    /* 畸形指名到字段，不笼统报一句让用户猜；hazard 已由控制面
     * 同名 chip 承载时 pushAlert 精确去重。 */
    pushAlert('告警数据畸形·' + malformedNames.join('/'), 'warn');
  }
  const contradictions = contradictoryAlertFields(metrics);
  if (contradictions.length) {
    allNormalBlockers.push('alert-fields-contradictory');
    contradictions.forEach((c) => pushAlert('告警字段矛盾·' + c, 'warn'));
  }
  if (odd.malformed) allNormalBlockers.push('odd-malformed');
  if (st.speed === null || st.speed === undefined) allNormalBlockers.push('speed-missing');
  if (!st.lane) allNormalBlockers.push('lane-missing');
  if (st.muScale === null || st.muScale === undefined) {
    allNormalBlockers.push('mu-unknown');
  } else if (st.isSlippery) {
    allNormalBlockers.push('mu-slippery');
    pushAlert('路面湿滑 ' + st.muText, 'warn');
  }
  if (odd.contradiction) {
    allNormalBlockers.push('odd-contradiction');
    pushAlert(odd.label, 'warn');
  }
  /* R6 告警静默项收口（横幅 + blocker 同口径）：
   * degrade reason-only / 信号未知 / 左变道不可行（及 left_ok
   * 畸形）/ planning EMERGENCY / 栅格几何畸形·坐标系未知 /
   * blocked 畸形，任一成立都不许全部正常。 */
  if (degradeReasonPresent && degrade.active !== true) {
    allNormalBlockers.push('degrade-reason-only');
  }
  if (tl && (tl.malformed || tl.label === '信号未知')) {
    allNormalBlockers.push('traffic-light-unknown');
    pushAlert('信号未知', 'warn');
  }
  /* R7 红/黄灯进横幅+blocker：旧口径只有信号未知进横幅，
   * 前方红灯时横幅可报全部正常。 */
  if (tl && tl.tone === 'bad') {
    allNormalBlockers.push('traffic-light-red');
    pushAlert('信号灯·' + tl.label.replace(/^信号 /, ''), 'bad');
  } else if (tl && tl.tone === 'warn') {
    allNormalBlockers.push('traffic-light-yellow');
    pushAlert('信号灯·' + tl.label.replace(/^信号 /, ''), 'warn');
  }
  if (mb.left_ok === false) {
    allNormalBlockers.push('left-change-infeasible');
    pushAlert('左变道不可行', 'warn');
  } else if (mb.left_ok !== undefined && mb.left_ok !== null
      && typeof mb.left_ok !== 'boolean') {
    allNormalBlockers.push('left-ok-malformed');
    pushAlert('告警数据畸形·left_ok', 'warn');
  }
  /* R7 right_ok 与 left_ok 同口径（旧口径只查左，右不可行/
   * 畸形静默，横幅可报全部正常）。 */
  if (mb.right_ok === false) {
    allNormalBlockers.push('right-change-infeasible');
    pushAlert('右变道不可行', 'warn');
  } else if (mb.right_ok !== undefined && mb.right_ok !== null
      && typeof mb.right_ok !== 'boolean') {
    allNormalBlockers.push('right-ok-malformed');
    pushAlert('告警数据畸形·right_ok', 'warn');
  }
  /* R7 尺寸畸形进横幅：前车 length 畸形距离不可算、ego 长/
   * 车道宽畸形整面非权威，均明示不静默。 */
  if (st.leadLengthMalformed) {
    allNormalBlockers.push('lead-length-malformed');
    pushAlert('前车尺寸畸形·距离未知', 'warn');
  }
  /* R8 width 畸形与 length 同口径进横幅+blocker：前车 width
   * 畸形横向重叠不可算（前车未知），ego width 畸形整面
   * 非权威，均阻断全部正常不静默。 */
  if (st.leadWidthMalformed) {
    allNormalBlockers.push('lead-width-malformed');
    pushAlert('前车尺寸畸形·距离未知', 'warn');
  }
  /* R9 前车航向畸形/长车航向缺失：足迹投影不可算、潜在
   * 侵入判前车未知，横幅指名+blocker 阻断全部正常。 */
  if (st.leadHeadingUnknown) {
    allNormalBlockers.push('lead-heading-unknown');
    pushAlert('前车航向未知·距离未知', 'warn');
  }
  /* R10 风险聚合：danger/caution 胜出不被近处未知候选顶掉，
   * 但未知在场不静默——横幅明示另有前车未知 + blocker，
   * 危险 chip 严重度更高仍排前（SEV 排序）。 */
  if (st.leadUnknownPresent && st.risk
      && (st.risk.level === 'danger' || st.risk.level === 'caution')) {
    allNormalBlockers.push('lead-unknown-present');
    pushAlert('另有前车未知', 'warn');
  }
  /* R12 速度多源 present-malformed/互相矛盾（分量/标量/
   * 模长/横向）：closing/ttc 不可算 risk 未知，横幅指名 +
   * blocker 阻断全部正常；danger/caution 胜出时另有速度
   * 畸形候选同样明示。 */
  if (st.egoSpeedMalformed) {
    allNormalBlockers.push('ego-speed-malformed');
    pushAlert('自车速度数据畸形', 'warn');
  }
  if (st.leadSpeedMalformed) {
    allNormalBlockers.push('lead-speed-malformed');
    pushAlert('前车速度数据畸形·TTC未知', 'warn');
  }
  if (st.entityWidthMalformed && !st.leadWidthMalformed) {
    allNormalBlockers.push('entity-width-malformed');
    pushAlert('实体尺寸畸形·前车未知', 'warn');
  }
  if (st.egoLengthMalformed || st.laneWidthMalformed
      || st.egoWidthMalformed) {
    allNormalBlockers.push('size-fields-malformed');
    pushAlert('自车/车道尺寸畸形·前车未知', 'warn');
  }
  if (st.planningEmergency
      || (st.behavior && st.behavior.key === 'EMERGENCY')) {
    allNormalBlockers.push('planning-emergency');
    if (!(st.behavior && st.behavior.key === 'EMERGENCY')) {
      pushAlert('紧急处置', 'bad');
    }
  }
  if (occ && occ.geometryMalformed) {
    allNormalBlockers.push('occupancy-geometry-malformed');
    pushAlert('占用栅格几何畸形', 'warn');
  }
  if (occ && !occ.frameKnown) {
    allNormalBlockers.push('occupancy-frame-unknown');
    pushAlert('占用栅格坐标系未知', 'warn');
  }
  if (occ && occ.countMalformed) {
    allNormalBlockers.push('occupancy-count-malformed');
    pushAlert('占用栅格计数畸形', 'warn');
  }
  /* R7 栅格 present-incomplete 兜底：grid_w 畸形/cells 缺失等
   * 无专项旗标的不完整同样进横幅+blocker，不许全部正常；
   * 已有专项栅格 chip 时不重复堆通用 chip。 */
  if (occ && occ.present && !occ.complete) {
    allNormalBlockers.push('occupancy-incomplete');
    if (!alertItems.some((it) => it.label.includes('占用栅格'))) {
      pushAlert('占用栅格数据不完整', 'warn');
    }
  }
  if (st.blockedMalformed) allNormalBlockers.push('blocked-malformed');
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
  if (!alertItems.length && st.hasData && keyComplete
      && allNormalBlockers.length === 0) {
    alertItems.push({ label: '全部正常', tone: 'ok' });
  } else if (st.hasData && (!alertItems.length
      || (allNormalBlockers.length > 0
        && alertItems.every((it) => it.tone === 'ok')))) {
    /* 只有 ok chip（如 L3 激活）但前提不全：补状态未知，不借绿报喜。 */
    alertItems.push({ label: '状态未知 · 数据不全', tone: 'unknown' });
  }
  if (!st.hasData) alertItems.push({ label: '暂无驾驶数据', tone: 'unknown' });

  /* 新鲜度降级（单处口径）：横幅首 chip 明示状态+年龄（整条一处限定），
   * 非 live 时纯绿色语义项撤下、告警保留；逐芯片不再加前缀，
   * 转色由 HMI 根节点 fresh-* 类统一驱动（含 info 蓝芯片）。 */
  /* R5 横幅分级：有 warn/bad/crit 时绿色 ok chip（L3 激活）撤下，
   * 不在琥珀/红带里混绿报喜（L3 状态诊断行仍可见）；其余按
   * 严重度排序，首 chip 即最高级。非 live 新鲜度 chip 恒首位。 */
  const hasAlertTone = alertItems.some((it) =>
    ['crit', 'bad', 'warn'].includes(it.tone));
  /* R14 非 live（最后已知/演示/校验中）或已有告警时，全部
   * 正常与其它 ok chip 一并撤下：旧口径豁免「全部正常」，
   * stale 帧横幅「最后已知 + 全部正常」把冻结结论报成当前
   * 正常。撤下后由新鲜度 chip 一处限定，不另造中性文案。 */
  /* R15 可选收口：live 但有 blocker/未知 chip 时 ok 绿 chip
   * （L3 激活）同样撤下——汇总报无法判定却挂绿 chip 是
   * 变相正常；只有 live 全清才保留绿。 */
  const hasUnknownTone = alertItems.some((it) => it.tone === 'unknown');
  if (hasAlertTone || freshState !== 'live' || hasUnknownTone
      || allNormalBlockers.length > 0) {
    for (let i = alertItems.length - 1; i >= 0; i--) {
      if (alertItems[i].tone === 'ok') alertItems.splice(i, 1);
    }
  }
  const SEV = { crit: 0, bad: 1, warn: 2, unknown: 3, demo: 4, idle: 5, info: 6, ok: 7 };
  alertItems.sort((a, b) => (SEV[a.tone] ?? 5) - (SEV[b.tone] ?? 5));
  if (freshState !== 'live') {
    alertItems.unshift({ label: fresh.label, tone: fresh.tone });
  }

  /* R14/R15 汇总走 summarizeAlerts 单处判读（见文件上方）：
   * 最高严重度词汇 crit=严重/bad=告警/warn=注意，unknown/
   * demo 无告警项时报无法判定/不作告警判定，不变相正常。 */
  const summary = summarizeAlerts(alertItems);
  const alertLevel = summary.level;
  const alertCounts = summary.counts;
  const alertTotal = summary.counts.total;
  const alertSummaryText = summary.text;

  /* R13 诊断关键面 tone 不许绿压红：关键面 ✓ 只说四面数据
   * 齐备，不说系统正常。live 故障帧（故障/紧急制动/控制
   * 数据超时/超出 ODD 同屏）旧口径 keyComplete 即 ok 绿，
   * 与横幅 bad 并排自相矛盾。严重告警（bad/crit、控制 bad
   * 含数据超时、ODD 超出 tone bad）→ 中性警告 warn +
   * 文案后缀明示；仅 warn/blocker → 中性 idle 不报绿；
   * 只有告警面全清才 ok。不完整仍 unknown。 */
  /* R14 关键面后缀按最高严重度取词，与汇总同映射：crit 才
   * 称严重告警，bad 只称告警（ODD 超出帧旧文案夸大一档），
   * warn 称注意项且 tone 中性 idle 不与横幅抢级。 */
  const keyHighest = alertCounts.crit > 0 ? 'crit'
    : (alertCounts.bad > 0
        || (st.control && st.control.tone === 'bad')
        || odd.tone === 'bad') ? 'bad'
    : alertCounts.warn > 0 ? 'warn' : null;
  const keySevere = keyHighest === 'crit' || keyHighest === 'bad';
  const keySurfaceTone = !keyComplete ? 'unknown'
    : keySevere ? 'warn'
    : (hasAlertTone || allNormalBlockers.length > 0
        || freshState !== 'live') ? 'idle' : 'ok';
  const keySuffix = !keyComplete || !keyHighest ? ''
    /* R15 E1：后缀前留空格给换行点，1920 四列窄格两行
     * 全显不省略号截断（CSS 同步允许换行）。 */
    : keyHighest === 'crit' ? ' · 齐备但有严重告警'
    : keyHighest === 'bad' ? ' · 齐备但有告警'
    : ' · 齐备但有注意项';
  const keySurfaceText = '前车' + (keySurfaces.lead ? '✓' : '?')
    + ' 行为' + (keySurfaces.behavior ? '✓' : '?')
    + ' 控制' + (keySurfaces.control ? '✓' : '?')
    + ' ODD' + (keySurfaces.odd ? '✓' : '?')
    + keySuffix;

  const blinker = (maneuver === 'left' || maneuver === 'right') ? maneuver
    : (torState === 'MRM' ? 'hazard' : '');

  return {
    hasData: !!st.hasData,
    freshness: fresh,
    driving: {
      speedKmh: numOrNull(st.speedKmh), // 带符号（倒车负值，hud 同源口径）
      speed: numOrNull(st.speed),
      /* 速度口径协调标注（vehicle R5 跨面）：HMI 显最后已知真值，
       * 驾驶 HUD 显最后已知并标注，两数口径写明防误判打架。 */
      speedNote: freshState === 'live' ? ''
        : freshState === 'demo' ? '演示速度，非实时'
        : '最后已知速度 · 画面已冻结，HUD 为衰减显示值',
      cruiseKmh,
      commandSpeed: numOrNull(st.commandSpeed),
      behavior: stDisp.behavior || { label: '未决策', tone: 'idle', key: '' },
      control: stDisp.control || { label: '—', tone: 'idle' },
      driverMode: st.driverMode || '—',
      scenarioStageText: st.scenarioStageText || '--',
      maneuver,
      laneText,
      throttle: numOrNull(st.throttle),
      brake: numOrNull(st.brake),
      steerDeg: numOrNull(st.steerDeg),
      attitudeText: st.attitudeText || 'P -- · R --',
      muText: stDisp.muText || 'μ=--',
      muTone: stDisp.muTone || 'idle',
      isSlippery: !!st.isSlippery,
      trafficLight: tlDisp ? { label: tlDisp.label, tone: tlDisp.tone } : null,
      risk: stDisp.risk || { label: '前车未知', tone: 'idle' },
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
      /* R9 lead 在场但 gap 不可算（尺寸/航向未知）与 HUD 风险
       * 同口径报前车未知，不显「距 -- · TTC --」半截读数。 */
      leadText: !st.leadComputable ? '前车未知'
        : (st.lead
          ? (st.lead.gap === null || st.lead.gap === undefined
            ? '前车未知' : `距 ${leadGapText} · TTC ${leadTtcText}`)
          : '前方畅通'),
      oddLabel: oddDisp.label || 'ODD 未知',
      trafficLightText: tlDisp ? tlDisp.label : '无信号灯数据',
      trafficLightTone: tlDisp ? tlDisp.tone : 'idle',
    },
    planning: {
      intent: (maneuver && own(INTENT_BY_MANEUVER, maneuver)) || '意图未知',
      behaviorLabel: (stDisp.behavior && stDisp.behavior.label) || '未决策',
      stageText: st.scenarioStageText || '--',
      p2pText,
      laneCount: laneCountPlan,
      currentLane,
      targetLane,
      laneChangeDir,
      routeLaneGoal,
      targetLaneText: targetLane >= 0 ? `L${targetLane + 1}/${laneCountPlan}` : '--',
      routeLaneText: routeLaneGoal >= 0 ? `L${routeLaneGoal + 1}/${laneCountPlan}` : '--',
      /* R5 规划去重可懂：车道梯 cap 讲当前→变道目标，本行只讲
       * 路线最终目标，不再两处重复同一组数字。 */
      targetRouteText: routeLaneGoal >= 0
        ? `L${routeLaneGoal + 1}/${laneCountPlan}（路线最终车道）` : '未定',
      laneCapText: '当前 '
        + (currentLane >= 0 ? `L${currentLane + 1}/${laneCountPlan}` : '--')
        + (targetLane >= 0 && currentLane >= 0 && targetLane !== currentLane
          ? ` → 变道至 L${targetLane + 1}/${laneCountPlan}`
          : (targetLane >= 0 ? ' · 保持当前车道' : ' · 变道目标未定')),
      trajSummaryText: traj ? traj.summaryText : '轨迹等待数据',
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
      locLabel: p2p.locLabel || '定位未知',
      locTone: p2p.locTone || 'idle',
      torLabel: torDisp.label || 'L3 未知',
      torTone: torDisp.tone || 'idle',
      torState: tor.state || '',
      l3Count,
      oddLabel: oddDisp.label || 'ODD 未知',
      oddTone: oddDisp.tone || 'idle',
      oddItems: Array.isArray(oddDisp.items) ? oddDisp.items.slice() : [],
      controlLabel: (stDisp.control && stDisp.control.label) || '—',
      controlTone: (stDisp.control && stDisp.control.tone) || 'idle',
      behaviorLabel: (stDisp.behavior && stDisp.behavior.label) || '未决策',
      behaviorTone: (stDisp.behavior && stDisp.behavior.tone) || 'idle',
      keySurfaces,
      keyComplete,
      keySurfaceTone,
      alertSummaryText,
      alertLevel,
      allNormalBlockers,
      keySurfaceText,
      l3Text: Array.isArray(st.l3Events) && st.l3Events.length
        ? st.l3Events.slice(0, 3).map((e) => e.label).join(' · ')
        : (st.l3EventsKnown ? '无' : '--'),
    },
    alerts: { level: alertLevel, items: alertItems,
      summaryText: alertSummaryText,
      counts: { ...alertCounts, total: alertTotal } },
  };
}
