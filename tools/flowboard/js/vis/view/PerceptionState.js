/**
 * PerceptionState.js — V-C4 感知与轨迹面共享判读（纯函数，无 THREE 依赖）
 *
 * 一处口径，五处消费（PerceptionView / TrajectoryView / LabelView /
 * EffectView / LaneDiagView）：
 *   1. 新鲜度五态呈现：live 才许动画（脉冲/流光/闪烁）；stale /
 *      disconnected / unknown 一律冻结动画 + 去饱和 + 降透明度，
 *      画面只呈现「最后已知状态」，不假活。demo 是诚实标注的模拟，
 *      允许动画但整体降一档饱和/透明度与真数据区分。
 *   2. 异常字段清洗：NaN/Inf/缺失/越界一律回退到「无此字段」语义，
 *      绝不把缺失编造成 0 速度、0.5 概率之类的假数值。
 *   3. 标签分级与避让：限量、按距离/弱势交通参与者优先、拥挤时
 *      抬高或丢弃低优先级标签，避免糊团。
 *
 * 新鲜度来源优先级：store.freshness（显式注入，测试/未来接线）>
 * document.body[data-freshness]（F0-C3 单处判读后发布的 DOM 真相，
 * 主应用里恒有）> 'live'（无新鲜度系统的宿主，如展厅离线页/单测，
 * 那里的数据本就是本地场景而非远端实时流）。
 */

export const FRESHNESS_STATES = ['live', 'stale', 'disconnected', 'unknown', 'demo'];

const PRESENTATION = {
  // animate: 是否允许时间驱动动画；saturation: 颜色饱和保留比；
  // opacity: 整体透明度保留比。数值与 style.css body[data-freshness]
  // 的 canvas 去饱和方向一致（stale .48 / disconnected .26 /
  // unknown .68），3D 内部再叠一层，让感知语义色先于全景退场。
  live:         { animate: true,  saturation: 1.00, opacity: 1.00 },
  demo:         { animate: true,  saturation: 0.80, opacity: 0.90 },
  unknown:      { animate: false, saturation: 0.45, opacity: 0.72 },
  stale:        { animate: false, saturation: 0.30, opacity: 0.62 },
  disconnected: { animate: false, saturation: 0.16, opacity: 0.50 },
};

export function freshnessOf(store) {
  const explicit = store && (store.freshness || store.freshnessState);
  if (FRESHNESS_STATES.includes(explicit)) return explicit;
  if (typeof document !== 'undefined' && document.body && document.body.dataset) {
    const fromDom = document.body.dataset.freshness;
    if (FRESHNESS_STATES.includes(fromDom)) return fromDom;
  }
  return 'live';
}

export function presentationOf(store) {
  const state = freshnessOf(store);
  return { state, ...PRESENTATION[state] };
}

/** 有限数才算数：数字串接受，null/布尔/空串/NaN/Inf 一律 null（缺失）。 */
export function finiteOrNull(v) {
  if (typeof v === 'number') return Number.isFinite(v) ? v : null;
  if (typeof v === 'string' && v.trim() !== '') {
    const n = Number(v);
    return Number.isFinite(n) ? n : null;
  }
  return null;
}

export function finiteOr(v, fallback) {
  const n = finiteOrNull(v);
  return n === null ? fallback : n;
}

/** 正尺寸清洗：有限且 >0 才用，钳到 [min,max]；否则回退类别默认。 */
export function dimensionOr(v, fallback, max) {
  const n = finiteOrNull(v);
  if (n === null || n <= 0) return fallback;
  return Math.min(n, max);
}

/**
 * 置信度只认 [0,1] 内的有限数。>1（如百分数 95）不擅自换算——
 * 口径不明就当缺失，宁可不显示也不编造。无字段返回 null。
 */
export function confidenceOf(ent) {
  if (!ent) return null;
  const c = finiteOrNull(ent.confidence);
  if (c === null || c < 0 || c > 1) return null;
  return c;
}

/** 置信度分级：high/mid/low；缺失为 null（不惩罚真值实体）。 */
export function confidenceTier(ent) {
  const c = confidenceOf(ent);
  if (c === null) return null;
  if (c >= 0.75) return 'high';
  if (c >= 0.45) return 'mid';
  return 'low';
}

/**
 * 感知框亮度保留比：距离越远越退、置信度越低越退、静态越退。
 * 近处高置信动态目标是主角，远处静态物不抢眼——糊团的解法是分级，
 * 不是把所有框一起调暗。返回 (0.25, 1]。
 */
export function emphasisOf(ent, distM) {
  let e = 1;
  const d = finiteOr(distM, 0);
  if (d > 25) e *= Math.max(0.45, 1 - (d - 25) / 110); // 25m→1，95m→~0.45
  const tier = confidenceTier(ent);
  if (tier === 'mid') e *= 0.78;
  else if (tier === 'low') e *= 0.55;
  const k = String((ent && (ent.type || ent.kind)) || '').toLowerCase();
  if (!['car', 'suv', 'truck', 'bus', 'motorcycle', 'bicycle', 'cyclist', 'pedestrian'].includes(k)) {
    e *= 0.72; // 静态危险物退一档
  }
  return Math.max(0.25, Math.min(1, e));
}

/** RGB(0..1) 按饱和保留比向自身灰度靠拢；scale 再整体乘亮度。 */
export function desaturateRgb(rgb, saturation, scale = 1) {
  const [r, g, b] = rgb;
  const grey = 0.2126 * r + 0.7152 * g + 0.0722 * b;
  const s = Math.max(0, Math.min(1, saturation));
  return [
    (grey + (r - grey) * s) * scale,
    (grey + (g - grey) * s) * scale,
    (grey + (b - grey) * s) * scale,
  ];
}

export function hexToRgb01(hex) {
  const n = Number(hex) || 0;
  return [((n >> 16) & 255) / 255, ((n >> 8) & 255) / 255, (n & 255) / 255];
}

/* ── 标签分级与避让 ──────────────────────────────────────────────
 * 限量 MAX_LABELS（不含 ego）；60m 外不挂标签（框还在，字已不可读）；
 * 全量档（速度+次级信息）给近处与弱势者，紧凑档只给速度；
 * 拥挤避让：与已放置标签水平距 <3.2m 视为可能重叠，逐级抬高
 * 0.55m（最多两级），仍挤且非近处弱势者则丢弃。
 * 速度/状态/置信度全缺失的实体不挂标签——没什么真实信息可说。
 */
export const MAX_LABELS = 12;
export const LABEL_MAX_DIST_M = 60;
const LABEL_CROWD_DIST_M = 3.2;
const VULNERABLE = new Set(['pedestrian', 'bicycle', 'cyclist', 'motorcycle']);
const LABEL_TYPES = new Set(['car', 'suv', 'truck', 'bus', 'motorcycle', 'bicycle', 'cyclist', 'pedestrian']);

function _labelPriority(ent, dist) {
  const k = String(ent.type || '').toLowerCase();
  let score = dist;
  if (VULNERABLE.has(k)) score -= 14;       // 弱势者优先占位
  else if (k === 'truck' || k === 'bus') score -= 4;
  if (confidenceTier(ent) === 'low') score -= 3; // 低置信更需要被看见核查
  return score;
}

/** 次级文本：ai_state（真实）> 类型+置信度 > 类型。截断防溢出纹理。 */
export function labelSecondary(ent, tier) {
  if (tier !== 'full') return '';
  const state = typeof ent.ai_state === 'string' ? ent.ai_state.trim() : '';
  if (state) return state.slice(0, 10); // 纹理宽 256，防次级文本溢出
  const conf = confidenceOf(ent);
  const type = String(ent.type || '').toLowerCase();
  if (conf !== null) return `${type} ${Math.round(conf * 100)}%`.trim();
  return type;
}

/**
 * 从实体列表选出要挂的标签。ego 为 {x,y} 或 null（无 ego 时按
 * 实体间相对位置仍可避让，距离按 0 计——只用于单测/离线宿主）。
 * 返回 [{ ent, dist, tier:'full'|'compact', yLift, speed, secondary }]
 * speed 为 null 表示后端没给（不编造，渲染层决定是否只显示次级）。
 */
export function selectLabels(entities, ego) {
  if (!Array.isArray(entities)) return [];
  const ex = ego ? finiteOrNull(ego.x) : null;
  const ey = ego ? finiteOrNull(ego.y) : null;
  const cands = [];
  const seen = new Set();
  for (const ent of entities) {
    if (!ent || ent.id === undefined || ent.id === null) continue;
    const type = String(ent.type || '').toLowerCase();
    if (!LABEL_TYPES.has(type)) continue;
    const x = finiteOrNull(ent.x);
    const y = finiteOrNull(ent.y);
    if (x === null || y === null) continue;
    const key = `${type}:${ent.id}`;
    if (seen.has(key)) continue; // (type,id) 撞车只留先到者，不叠两张
    seen.add(key);
    const dist = (ex !== null && ey !== null) ? Math.hypot(x - ex, y - ey) : 0;
    if (dist > LABEL_MAX_DIST_M) continue;
    const speed = finiteOrNull(ent.speed);
    const hasState = typeof ent.ai_state === 'string' && ent.ai_state.trim() !== '';
    if (speed === null && !hasState && confidenceOf(ent) === null) continue;
    cands.push({ ent, x, y, dist, speed, prio: _labelPriority(ent, dist) });
  }
  cands.sort((a, b) => a.prio - b.prio);

  const placed = [];
  for (const c of cands) {
    if (placed.length >= MAX_LABELS) break;
    const vulnerable = VULNERABLE.has(String(c.ent.type || '').toLowerCase());
    const tier = (c.dist <= 28 || (vulnerable && c.dist <= 42)) ? 'full' : 'compact';
    let neighbours = 0;
    for (const p of placed) {
      if (Math.hypot(c.x - p.x, c.y - p.y) < LABEL_CROWD_DIST_M) neighbours++;
    }
    // 拥挤丢弃：第三个挤在同一团里的低优先级标签只会糊团；
    // 近处弱势者不丢（安全相关），靠抬高错开。
    if (neighbours >= 2 && !(vulnerable && c.dist <= 18)) continue;
    placed.push({
      ent: c.ent,
      x: c.x,
      y: c.y,
      dist: c.dist,
      tier,
      yLift: Math.min(neighbours, 2) * 0.55,
      speed: c.speed,
      secondary: labelSecondary(c.ent, tier),
    });
  }
  return placed;
}
