/**
 * VehicleState.js — V-C3 车辆呈现状态（纯函数，零 THREE / 零 DOM 依赖）
 *
 * 单处口径，VehicleView 只消费这里的结果：
 *  1. 模型状态：idle/loading/ready/degraded/failed —— 加载中与失败必须
 *     显式呈现，禁止静默退化成蓝方块还装作正常（盘点 D9）。聚合口径
 *     覆盖全部在场车辆（ego + NPC），非 ego 车型失败同样显式计数披露。
 *  2. 新鲜度五态（F0-C3）：live/demo 才允许车辆动画“活着”；stale /
 *     disconnected / unknown 时位姿同步、车轮/转向/闪烁全部冻结在
 *     最后已知状态，灯光降级为静态低亮度，不假活。demo 是诚实标注的
 *     演示数据，允许动画。
 *  3. 姿态钳制：steer/pitch/roll 只接受有限数并钳到物理合理范围，
 *     脏数据（NaN/Inf/天文数字）不许把车翻成陀螺；无数据不编造动画。
 *     布尔/字符串不强转成数值姿态（true 不等于 1 rad，'0.3' 不是信号）。
 */

import {
  FRESHNESS_STATES, normalizeFreshness, resolveFreshness, freshnessAnimates,
} from './FreshnessState.js';

export const MODEL_STATUSES = ['idle', 'loading', 'ready', 'degraded', 'failed'];
// 新鲜度判读单处在 FreshnessState（V-C3/V-C4/V-C7 同口径：
// body DOM 真相 > offlineDemo > store > unknown），此处只转发。
export { FRESHNESS_STATES, normalizeFreshness, resolveFreshness, freshnessAnimates };

/** 前轮转角物理上限（rad）：量产车满舵约 0.58，留余量到 0.65。 */
export const MAX_STEER_RAD = 0.65;
/** 车身俯仰/侧倾上限（rad）：坡道+悬架远小于此，超出即脏数据钳制。 */
export const MAX_PITCH_RAD = 0.45;
export const MAX_ROLL_RAD = 0.45;
/** 冻结态灯光降亮度系数（语义灯/overlay/小蓝灯/后雾灯/氛围灯同口径）。 */
export const FROZEN_DIM_FACTOR = 0.4;
/** 有限极端值域钳：坐标 ±100km（场景量级远小于此）、高度
 * [-50, 500]m、车速 ±80m/s。1e308 这类有限天文数字不许进
 * THREE 矩阵把整帧毒化成 NaN/消失。 */
export const MAX_COORD_M = 100000;
export const MIN_POSE_Z_M = -50;
export const MAX_POSE_Z_M = 500;
export const MAX_SPEED_MPS = 80;
/** unknown 持续超过此时长升级为 warn（与 F0-C3 冻结阈值同量级）。 */
export const UNKNOWN_ESCALATE_MS = 4000;
/** 徽标最多展开的问题数，其余折叠为「另有 N 项」（防双异常文案糊屏）。 */
export const MAX_BADGE_ISSUES = 2;
export const MAX_BADGE_DETAIL_CHARS = 200;

/** 严格有限数：只认 typeof number 的有限值，布尔/字符串/null 一律不强转。 */
export function finiteNumber(value, fallback) {
  return (typeof value === 'number' && Number.isFinite(value)) ? value : fallback;
}

export function clampFinite(value, min, max, fallback) {
  const n = finiteNumber(value, fallback);
  if (n === undefined) return undefined;
  return Math.max(min, Math.min(max, n));
}

/** heading 归一到 [-π, π]；极端有限值先取模，避免 sin/cos 精度毒化。 */
export function normalizeHeading(heading, fallback = 0) {
  const n = finiteNumber(heading, fallback);
  if (n === undefined) return undefined;
  const wrapped = ((n + Math.PI) % (Math.PI * 2) + Math.PI * 2) % (Math.PI * 2) - Math.PI;
  return Number.isFinite(wrapped) ? wrapped : fallback;
}

export function clampSpeed(speed) {
  return clampFinite(speed, -MAX_SPEED_MPS, MAX_SPEED_MPS, 0);
}

export function clampSteer(steer) {
  const n = finiteNumber(steer, 0);
  return Math.max(-MAX_STEER_RAD, Math.min(MAX_STEER_RAD, n));
}

/** pitch/roll 钳制；非有限数按 0（无数据不编造姿态）。 */
export function clampBodyAttitude(pitch, roll) {
  return {
    pitch: Math.max(-MAX_PITCH_RAD, Math.min(MAX_PITCH_RAD, finiteNumber(pitch, 0))),
    roll: Math.max(-MAX_ROLL_RAD, Math.min(MAX_ROLL_RAD, finiteNumber(roll, 0))),
  };
}

export function normalizeModelStatus(status) {
  return MODEL_STATUSES.includes(status) ? status : 'idle';
}


/**
 * 聚合全部在场车辆的模型状态（H2：非 ego 失败不许静默）。
 * @param {Array<{status:string, usingFallback?:boolean}>} entries
 * @returns {{total:number, idle:number, loading:number, ready:number,
 *   degraded:number, failed:number, fallback:number, simplified:number}}
 *   fallback 只数 ready 却仍在用程序化车模的静默降级（failed/loading
 *   本身已显式披露，不重复计数）；simplified 单独数简化车模
 *   （详细 fallback 超上限的降级，须显式披露+有升级策略）。
 */
export function aggregateModelStates(entries) {
  const counts = {
    total: 0, idle: 0, loading: 0, ready: 0, degraded: 0, failed: 0, fallback: 0, simplified: 0,
  };
  if (!Array.isArray(entries)) return counts;
  for (const e of entries) {
    if (!e) continue;
    const status = normalizeModelStatus(e.status);
    counts.total++;
    counts[status]++;
    if (status === 'ready' && e.usingFallback === true) counts.fallback++;
    if (e.simplifiedFallback === true) counts.simplified++;
  }
  return counts;
}

/**
 * 位姿净化：x/y（或 px/py）只认严格有限数；单轴脏数据保留最后已知
 * 该轴，绝不瞬移原点。两轴都无有效值且无历史时返回 null（调用方
 * 隐藏该车而非摆到原点编造位置）。heading/yaw 同理保留最后已知。
 * @returns {{x:number,y:number,heading:number,z:number,
 *   pitch:number,roll:number,steer:number,parked:boolean}|null}
 */
export function sanitizePose(data, lastPose) {
  if (!data || typeof data !== 'object') return lastPose || null;
  const last = (lastPose && typeof lastPose === 'object') ? lastPose : null;
  const x = clampFinite(
    finiteNumber(data.x, finiteNumber(data.px, last ? last.x : undefined)),
    -MAX_COORD_M, MAX_COORD_M, undefined);
  const y = clampFinite(
    finiteNumber(data.y, finiteNumber(data.py, last ? last.y : undefined)),
    -MAX_COORD_M, MAX_COORD_M, undefined);
  if (x === undefined || y === undefined) return null;
  const heading = normalizeHeading(finiteNumber(data.heading,
    finiteNumber(data.yaw, last ? last.heading : 0)), last ? last.heading : 0);
  const att = clampBodyAttitude(
    finiteNumber(data.pitch, last ? last.pitch : 0),
    finiteNumber(data.roll, last ? last.roll : 0));
  return {
    x, y, heading,
    z: clampFinite(finiteNumber(data.z, last ? last.z : 0),
      MIN_POSE_Z_M, MAX_POSE_Z_M, 0),
    pitch: att.pitch, roll: att.roll,
    steer: clampSteer(finiteNumber(data.steer,
      finiteNumber(data.steerAngle, last ? last.steer : 0))),
    parked: data.parked_fixed === true || data.is_parked === true,
  };
}

const _TONE_RANK = { ok: 0, muted: 1, demo: 1, warn: 2, crit: 3 };

/** 车身去饱和/降亮系数（冻结面与感知面同方向，车辆更克制一档）。 */
// R4: stale/disconnected 去饱和再压一档，SU7 海湾蓝与 demo/live
// 并排一眼可辨（AB 图同机位对照），不靠徽标文字才知道冻结。
const _BODY_FACTOR = {
  live: { saturation: 1, brightness: 1 },
  demo: { saturation: 0.92, brightness: 0.97 },
  unknown: { saturation: 0.45, brightness: 0.78 },
  stale: { saturation: 0.30, brightness: 0.70 },
  disconnected: { saturation: 0.20, brightness: 0.60 },
};

function _reasonText(entries, status) {
  if (!Array.isArray(entries)) return '';
  for (const e of entries) {
    if (e && normalizeModelStatus(e.status) === status &&
        typeof e.detail === 'string' && e.detail.trim()) {
      return e.detail.trim().slice(0, 80);
    }
  }
  return '';
}

/**
 * 车辆呈现口径。模型面与新鲜度面双异常时双披露（展开上限
 * MAX_BADGE_ISSUES 项，其余折叠计数不糊屏）；聚合覆盖全部在场
 * 车辆。空场（modelStates=[]）不编造幽灵徽标：无车即无车辆面
 * 问题，新鲜度由 HUD/横幅面承担。
 * @param {object} input
 * @param {string} [input.modelStatus]  单车模型状态（兼容旧调用）
 * @param {boolean} [input.usingFallback] 单车是否在用程序化 fallback
 * @param {Array} [input.modelStates]   全部在场车辆状态（优先于单车）
 * @param {string} input.freshness      新鲜度五态
 * @param {number} [input.unknownAgeMs] unknown 已持续毫秒（超时升级）
 * @param {object} [input.dataIssues]   实体数据异常计数
 *   {duplicateIds, unknownTypes, ignoredEgo, missingIds,
 *   entitiesNotArray}：重复 id/未知车型/entities 混入 ego/
 *   无 id 实体/entities 非数组只计数披露不建车（P2/R5），
 *   空场也披露，不许上游实体流故障读成「路上没车」。
 * @returns animate/poseFrozen：stale/disconnected/unknown 时位姿与
 *   车轮/转向/闪烁全部冻结在最后已知；dimLights：灯光静态低亮度；
 *   bodySaturation/bodyBrightness：车身去饱和/降亮；
 *   canRetry：存在 failed 车型，徽标须给重试出路。
 */
export function vehiclePresentation({
  modelStatus, freshness, usingFallback, modelStates, unknownAgeMs,
  dataIssues,
} = {}) {
  const fresh = normalizeFreshness(freshness);
  const liveLike = fresh === 'live' || fresh === 'demo';
  const emptyField = Array.isArray(modelStates) && modelStates.length === 0;
  const counts = Array.isArray(modelStates)
    ? aggregateModelStates(modelStates)
    : aggregateModelStates([{ status: modelStatus, usingFallback }]);
  const unknownAge = finiteNumber(unknownAgeMs, 0);
  const unknownEscalated = fresh === 'unknown' && unknownAge >= UNKNOWN_ESCALATE_MS;
  const _count = (v) => (typeof v === 'number' && Number.isFinite(v) && v > 0)
    ? Math.floor(v) : 0;
  const issues0 = (dataIssues && typeof dataIssues === 'object') ? dataIssues : {};
  const dataIssueCounts = {
    duplicateIds: _count(issues0.duplicateIds),
    unknownTypes: _count(issues0.unknownTypes),
    ignoredEgo: _count(issues0.ignoredEgo),
    missingIds: _count(issues0.missingIds),
    entitiesNotArray: _count(issues0.entitiesNotArray),
  };
  const dataIssueTotal = dataIssueCounts.duplicateIds +
    dataIssueCounts.unknownTypes + dataIssueCounts.ignoredEgo +
    dataIssueCounts.missingIds + dataIssueCounts.entitiesNotArray;

  const issues = [];
  if (!emptyField) {
    if (counts.failed > 0) {
      const reason = _reasonText(modelStates, 'failed');
      issues.push({
        tone: 'crit',
        label: '车模加载失败 ×' + counts.failed + ' · 程序化降级',
        detail: counts.failed + ' 辆为程序化车模（非真实模型）' +
          (reason ? '（' + reason + '）' : '') +
          '；点「重试加载」，仍失败查资产路径/网络后刷新',
      });
    }
    if (counts.loading > 0) {
      issues.push({
        tone: 'warn',
        label: '车模加载中 ×' + counts.loading,
        detail: counts.loading + ' 辆暂为程序化车模（蓝灰标记），就绪后自动切换',
      });
    }
    if (counts.idle > 0) {
      const reason = _reasonText(modelStates, 'idle');
      issues.push({
        tone: 'warn',
        label: '车模未开始加载 ×' + counts.idle,
        detail: counts.idle + ' 辆暂为程序化车模；原因：' +
          (reason || '预加载未启动（initModels 未调用或 loader 未就绪）'),
      });
    }
    if (counts.degraded > 0) {
      issues.push({
        tone: 'warn',
        label: '车模降级资产 ×' + counts.degraded,
        detail: counts.degraded + ' 辆主资产不可用，使用备用车模资产',
      });
    }
    if (counts.fallback > 0) {
      issues.push({
        tone: 'warn',
        label: '程序化车模降级 ×' + counts.fallback,
        detail: counts.fallback + ' 辆未使用 glTF 车模，为程序化车模',
      });
    }
    if (counts.simplified > 0) {
      issues.push({
        tone: 'warn',
        label: '简化车模 ×' + counts.simplified,
        detail: counts.simplified + ' 辆因详细上限用简化形体（尺寸按车型）；' +
          '车辆减少或 glTF 就绪后自动升级',
      });
    }
    if (fresh === 'stale') {
      issues.push({
        tone: 'warn',
        label: '车辆数据陈旧 · 已冻结',
        detail: '最后已知状态，位姿/车轮/转向/灯光已冻结，车身去饱和+冻结环，不代表实时',
      });
    } else if (fresh === 'disconnected') {
      issues.push({
        tone: 'crit',
        label: '车辆数据断连 · 已冻结',
        detail: '与后端断连，最后已知状态，车身去饱和+冻结环，不代表实时',
      });
    } else if (fresh === 'unknown' && unknownEscalated) {
      issues.push({
        tone: 'warn',
        label: '车辆数据长时间未确认 · 已冻结',
        detail: '判读超 ' + Math.round(UNKNOWN_ESCALATE_MS / 1000) +
          ' 秒未确认，冻结最后已知（无则隐藏+灯光无信号）；查后端/SSE',
      });
    } else if (fresh === 'unknown') {
      issues.push({
        tone: 'muted',
        label: '车辆数据校验中',
        detail: '新鲜度未确认，位姿与动画冻结等待判读',
      });
    } else if (fresh === 'demo') {
      issues.push({
        tone: 'demo',
        label: '演示数据 · 非实时车辆',
        detail: '离线/演示场景，动画不代表真实仿真状态',
      });
    }
  }
  if (dataIssueTotal > 0) {
    const parts = [];
    if (dataIssueCounts.duplicateIds > 0) {
      parts.push('重复 id ×' + dataIssueCounts.duplicateIds);
    }
    if (dataIssueCounts.unknownTypes > 0) {
      parts.push('未知车型 ×' + dataIssueCounts.unknownTypes);
    }
    if (dataIssueCounts.ignoredEgo > 0) {
      parts.push('entities 混入 ego ×' + dataIssueCounts.ignoredEgo);
    }
    if (dataIssueCounts.missingIds > 0) {
      parts.push('无 id 实体 ×' + dataIssueCounts.missingIds);
    }
    if (dataIssueCounts.entitiesNotArray > 0) {
      parts.push('entities 非数组 ×' + dataIssueCounts.entitiesNotArray);
    }
    issues.push({
      tone: 'warn',
      label: '实体数据异常 ×' + dataIssueTotal,
      detail: parts.join('、') + '；未建车/未覆写自车，请查上游实体流',
    });
  }

  const tone = issues.reduce(
    (worst, i) => (_TONE_RANK[i.tone] > _TONE_RANK[worst] ? i.tone : worst), 'ok');
  // 折叠上限：展开最严重的前 MAX_BADGE_ISSUES 项（保持原顺序中
  // 严重度优先），其余只报计数+短名，detail 总长封顶。
  const ranked = issues.map((issue, idx) => ({ issue, idx }))
    .sort((a, b) => (_TONE_RANK[b.issue.tone] - _TONE_RANK[a.issue.tone]) ||
      (a.idx - b.idx));
  const shown = ranked.slice(0, MAX_BADGE_ISSUES)
    .sort((a, b) => a.idx - b.idx).map((r) => r.issue);
  const folded = ranked.slice(MAX_BADGE_ISSUES).map((r) => r.issue);
  let label = shown.map((i) => i.label).join(' · ');
  if (folded.length) label += ' · 另有 ' + folded.length + ' 项';
  let detail = shown.map((i) => i.detail).join('；');
  if (folded.length) {
    detail += '；另有：' + folded.map((i) => i.label).join('、');
  }
  if (detail.length > MAX_BADGE_DETAIL_CHARS) {
    detail = detail.slice(0, MAX_BADGE_DETAIL_CHARS - 1) + '…';
  }
  const body = _BODY_FACTOR[fresh];
  return {
    tone,
    showBadge: issues.length > 0,
    label,
    detail,
    issues,
    foldedCount: folded.length,
    counts,
    freshness: fresh,
    animate: liveLike,
    blink: liveLike,
    dimLights: !liveLike,
    poseFrozen: !liveLike,
    bodySaturation: body.saturation,
    bodyBrightness: body.brightness,
    frozenMarker: !liveLike && !emptyField,
    canRetry: counts.failed > 0 && !emptyField,
    unknownEscalated,
    emptyField,
    dataIssues: dataIssueCounts,
  };
}
