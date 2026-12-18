/**
 * PerceptionState.js — V-C4 感知与轨迹面共享判读（纯函数，无 THREE 依赖）
 *
 * 一处口径，五处消费（PerceptionView / TrajectoryView / LabelView /
 * EffectView / LaneDiagView）：
 *   1. 新鲜度五态呈现：live/demo 才许动画（脉冲/流光/闪烁）；stale /
 *      disconnected / unknown 一律冻结动画 + 去饱和 + 降透明度，
 *      画面只呈现「最后已知状态」，不假活。demo 是诚实标注的模拟，
 *      允许动画但整体降一档饱和/透明度与真数据区分。
 *   2. 异常字段清洗：只认 number 类型的有限数。null/''/true/'3.5'
 *      这类会被 Number() 强转成 0/1/3.5 的腐蚀值一律当缺失，绝不
 *      落原点、绝不把缺失编造成 0 速度、0.5 概率之类的假数值。
 *      消费点必须使用清洗后的值，不许回头读原始字段。
 *   3. 有界输入：entities/perceived/预测/轨迹/标签候选在入口先
 *      有界抽样，再去重/排序/样条，杜绝无界输入的 O(n·m)。
 *   4. 标签分级与避让：限量、按距离/弱势交通参与者优先、拥挤时
 *      抬高/横移或丢弃低优先级标签（含 ego 占位避让），避免糊团。
 *
 * 新鲜度来源优先级（与 V-C3 VehicleState.resolveFreshness 同口径）：
 * store.freshness（显式注入）> document.body[data-freshness]
 * （F0-C3 单处判读后发布的 DOM 真相）> 离线宿主显式声明 demo
 * （store.offlineDemo / body[data-offline-demo] / 展厅路径，与
 * VehicleView 同一判定）> unknown。无判读绝不默认 live：
 * bogus/'STALE'/空 store 一律 unknown、冻结动画。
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

function _offlineDemoDeclared(store) {
  if (store && store.offlineDemo === true) return true;
  if (typeof document !== 'undefined' && document.body && document.body.dataset) {
    const flag = document.body.dataset.offlineDemo;
    if (flag === 'true' || flag === 'demo') return true;
  }
  // 与 V-C3 VehicleView 同一离线宿主判定：展厅/渲染测试页的数据是
  // 本地场景，显式按 demo 呈现（降饱和），不冒充 live。
  if (typeof location !== 'undefined' && location.pathname) {
    return /showcase|su7_render_test/.test(location.pathname);
  }
  return false;
}

export function freshnessOf(store) {
  const explicit = store && (store.freshness || store.freshnessState);
  if (FRESHNESS_STATES.includes(explicit)) return explicit;
  if (typeof document !== 'undefined' && document.body && document.body.dataset) {
    const fromDom = document.body.dataset.freshness;
    if (FRESHNESS_STATES.includes(fromDom)) return fromDom;
  }
  if (_offlineDemoDeclared(store)) return 'demo';
  return 'unknown';
}

export function presentationOf(store) {
  const state = freshnessOf(store);
  return { state, ...PRESENTATION[state] };
}

/**
 * 有限数才算数，且只认 number 类型：null/''/true/'3.5'/NaN/Inf
 * 一律 null（缺失）。数字串是上游口径腐蚀，不擅自强转——强转
 * 正是 null→原点、''→0、true→1 这类假几何的来源。
 */
export function finiteOrNull(v) {
  return (typeof v === 'number' && Number.isFinite(v)) ? v : null;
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

/* ── 有界输入 ────────────────────────────────────────────────────
 * 入口抽样上限：真实场景 entities/perceived 在几十量级，上限留
 * 足余量；异常/攻击性输入在入口被截到有界规模，后续去重
 * O(cap·m)、排序 O(cap·log cap)、样条都与原始 n 无关。
 */
export const MAX_SCAN_ENTITIES = 512;
export const MAX_SCAN_PERCEIVED = 512;
export const MAX_SCAN_FACILITIES = 512;
export const MAX_SCAN_PREDICTIONS = 128;
export const MAX_SCAN_BRANCHES = 16;
export const MAX_SCAN_POINTS = 128;   // 单条预测分支点数
export const MAX_SCAN_TRAJECTORY = 512;
export const MAX_SCAN_LABELS = 512;

/**
 * 等距抽样到至多 cap 个（覆盖全数组而非只截头部，保留末元素）。
 * 非数组返回 []；长度未超限时原样返回（调用方不得原地排序它）。
 */
export function boundedSample(arr, cap) {
  if (!Array.isArray(arr)) return [];
  const limit = Math.max(1, Math.floor(cap) || 1);
  if (arr.length <= limit) return arr;
  const stride = Math.ceil(arr.length / limit);
  const out = [];
  for (let i = 0; i < arr.length; i += stride) out.push(arr[i]);
  // 末元素是轨迹终点/最新点，意图的一部分：替换末位纳入，不超 cap。
  if (out[out.length - 1] !== arr[arr.length - 1]) {
    out[out.length - 1] = arr[arr.length - 1];
  }
  return out;
}

/** 与 boundedSample 同口径的下标版（ref_x/ref_y 等配对数组用）。 */
export function boundedIndices(length, cap) {
  const n = Math.max(0, Math.floor(finiteOrNull(length)) || 0);
  const limit = Math.max(1, Math.floor(cap) || 1);
  if (n <= limit) return Array.from({ length: n }, (_, i) => i);
  const stride = Math.ceil(n / limit);
  const out = [];
  for (let i = 0; i < n; i += stride) out.push(i);
  if (out[out.length - 1] !== n - 1) out[out.length - 1] = n - 1;
  return out;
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
 * 预测概率只认 [0,1] 有限数；缺失/越界/数字串一律 null（非法）。
 * 非法概率不许抢主模态、也不许绕过次模态过滤（见 rankBranches）。
 */
export function probabilityOf(branch) {
  if (!branch) return null;
  const p = finiteOrNull(branch.probability ?? branch.prob);
  if (p === null || p < 0 || p > 1) return null;
  return p;
}

export const MAX_PREDICTION_BRANCHES_SHOWN = 3;
export const MIN_SECONDARY_PROB = 0.12;

/**
 * 预测分支排序与主/次模态判定（单处口径）：
 * - 有合法概率时：合法者按概率降序（同概率保持原序），最高者为
 *   主模态；次模态须 prob >= MIN_SECONDARY_PROB 才显示；非法概率
 *   分支排在全部合法者之后且不显示——不抢主模态、不绕过滤。
 * - 全部非法/缺失时：不编造概率，第一条为中性主模态，最多显示
 *   3 条中性丝带（alpha 走中性档由渲染层处理）。
 * 返回 [{ branch, prob, isPrimary }]，已限量到显示上限。
 */
export function rankPredictionBranches(branches) {
  const scanned = boundedSample(branches, MAX_SCAN_BRANCHES)
    .map((branch, idx) => ({ branch, idx, prob: probabilityOf(branch) }))
    .filter((e) => e.branch && typeof e.branch === 'object');
  if (scanned.length === 0) return [];
  const valid = scanned.filter((e) => e.prob !== null)
    .sort((a, b) => (b.prob - a.prob) || (a.idx - b.idx));
  if (valid.length === 0) {
    return scanned.slice(0, MAX_PREDICTION_BRANCHES_SHOWN)
      .map((e, i) => ({ branch: e.branch, prob: null, isPrimary: i === 0 }));
  }
  const out = [];
  for (let i = 0; i < valid.length && out.length < MAX_PREDICTION_BRANCHES_SHOWN; i++) {
    const e = valid[i];
    const isPrimary = i === 0;
    if (!isPrimary && e.prob < MIN_SECONDARY_PROB) continue;
    out.push({ branch: e.branch, prob: e.prob, isPrimary });
  }
  return out;
}

/**
 * 灯光位掩码域校验：只认 [0,255] 整数（vehicle_lights.h 八位）。
 * 4.5/-4/260/'4'/true 都是腐蚀值，不许靠 |0 强转点亮双闪。
 */
export function lightsMaskOf(v) {
  const n = finiteOrNull(v);
  if (n === null || !Number.isInteger(n) || n < 0 || n > 0xff) return null;
  return n;
}

export const LIGHT_HAZARD_MASK = 0x04;
export function hazardLightOn(v) {
  const mask = lightsMaskOf(v);
  return mask !== null && (mask & LIGHT_HAZARD_MASK) !== 0;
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
 * 全量档（速度+次级信息）给近处与弱势者，紧凑档只给速度——紧凑档
 * 无速度不挂空标签；拥挤避让：与已放置标签（含 ego 占位）水平距
 * <3.2m 视为可能重叠，逐级抬高+横移错开，仍挤则丢弃低优先级；
 * 近处弱势者豁免有上限，同点糊团最多保留 MAX_CROWD_CLUSTER 张。
 * ego 坐标无效时距离为 null（unknown，不编造 0）：不按近处全量档
 * 挂，只给紧凑档且弱势者优先；ego 本体标签由 LabelView 判定，
 * 坐标无效不挂。
 * 速度只说真实字段：speed 缺失时可由 vx/vy 合成（感知输出口径），
 * 显示域钳制 [-30, 80] m/s，腐蚀值不许把纹理撑爆。
 */
export const MAX_LABELS = 12;
export const LABEL_MAX_DIST_M = 60;
export const MAX_CROWD_CLUSTER = 4;  // 同一拥挤团（含豁免）最多保留张数
const LABEL_CROWD_DIST_M = 3.2;
const LABEL_SPEED_MIN = -30;
const LABEL_SPEED_MAX = 80;
const VULNERABLE = new Set(['pedestrian', 'bicycle', 'cyclist', 'motorcycle']);
const LABEL_TYPES = new Set(['car', 'suv', 'truck', 'bus', 'motorcycle', 'bicycle', 'cyclist', 'pedestrian']);

export function clampLabelSpeed(v) {
  const n = finiteOrNull(v);
  if (n === null) return null;
  return Math.max(LABEL_SPEED_MIN, Math.min(LABEL_SPEED_MAX, n));
}

/** 标签速度：speed 优先，缺失时由 vx/vy 合成（两者都须是真数）。 */
export function labelSpeedOf(ent) {
  if (!ent) return null;
  const direct = clampLabelSpeed(ent.speed);
  if (direct !== null) return direct;
  const vx = finiteOrNull(ent.vx);
  const vy = finiteOrNull(ent.vy);
  if (vx === null || vy === null) return null;
  return clampLabelSpeed(Math.hypot(vx, vy));
}

function _labelPriority(ent, dist) {
  const k = String(ent.type || '').toLowerCase();
  // 距离 unknown 时按中距计：弱势者仍优先，但不冒充近处。
  let score = dist === null ? 30 : dist;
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
 * 从实体列表选出要挂的标签。ego 为 {x,y} 或 null/无效（距离
 * unknown）。入口有界抽样后再排序避让。返回
 * [{ ent, x, y, dist|null, tier, yLift, xOffset, yOffset, speed, secondary }]
 * x/y/speed 均为清洗后值，渲染层只许用这些，不回读 ent 原始字段。
 * speed 为 null 表示后端没给（不编造，仅全量档靠次级信息挂）。
 */
export function selectLabels(entities, ego) {
  const ex = ego ? finiteOrNull(ego.x) : null;
  const ey = ego ? finiteOrNull(ego.y) : null;
  const egoKnown = ex !== null && ey !== null;
  const cands = [];
  const seen = new Set();
  for (const ent of boundedSample(entities, MAX_SCAN_LABELS)) {
    if (!ent || ent.id === undefined || ent.id === null) continue;
    const type = String(ent.type || '').toLowerCase();
    if (!LABEL_TYPES.has(type)) continue;
    const x = finiteOrNull(ent.x);
    const y = finiteOrNull(ent.y);
    if (x === null || y === null) continue;
    const key = `${type}:${ent.id}`;
    if (seen.has(key)) continue; // (type,id) 撞车只留先到者，不叠两张
    seen.add(key);
    const dist = egoKnown ? Math.hypot(x - ex, y - ey) : null;
    if (dist !== null && dist > LABEL_MAX_DIST_M) continue;
    const speed = labelSpeedOf(ent);
    const hasState = typeof ent.ai_state === 'string' && ent.ai_state.trim() !== '';
    if (speed === null && !hasState && confidenceOf(ent) === null) continue;
    const vulnerable = VULNERABLE.has(type);
    const tier = (dist !== null && (dist <= 28 || (vulnerable && dist <= 42)))
      ? 'full' : 'compact';
    // 紧凑档只给速度：无速度的紧凑标签是空标签，不挂。
    if (tier === 'compact' && speed === null) continue;
    cands.push({
      ent, x, y, dist, speed, tier, vulnerable,
      prio: _labelPriority(ent, dist),
    });
  }
  cands.sort((a, b) => a.prio - b.prio);

  // ego 纳入避让：自车标签占位，贴着 ego 的 NPC 标签抬高/横移，
  // 不与 ego 标签在屏幕上糊成一团（世界距避让是投影重叠的缓解层）。
  const placed = [];
  const obstacles = egoKnown ? [{ x: ex, y: ey }] : [];
  for (const c of cands) {
    if (placed.length >= MAX_LABELS) break;
    let neighbours = 0;
    for (const p of placed) {
      if (Math.hypot(c.x - p.x, c.y - p.y) < LABEL_CROWD_DIST_M) neighbours++;
    }
    let egoNeighbour = 0;
    for (const o of obstacles) {
      if (Math.hypot(c.x - o.x, c.y - o.y) < LABEL_CROWD_DIST_M) egoNeighbour++;
    }
    const crowd = neighbours + egoNeighbour;
    // 拥挤丢弃：第三个挤在同一团里的低优先级标签只会糊团；
    // 近处弱势者豁免但有上限（同团最多 MAX_CROWD_CLUSTER 张），
    // 豁免不是无限叠标签的通行证。
    const exempt = c.vulnerable && c.dist !== null && c.dist <= 18;
    if (neighbours >= 2 && !(exempt && neighbours < MAX_CROWD_CLUSTER)) continue;
    // 横移错开：沿 ego→实体方向的垂线交替偏移，缓解屏幕投影重叠；
    // 距离 unknown 时沿 +x 垂线（+y）偏移。偏移有界，不漂离实体。
    let xOffset = 0;
    let yOffset = 0;
    if (crowd > 0) {
      const dx = egoKnown ? c.x - ex : 1;
      const dy = egoKnown ? c.y - ey : 0;
      const len = Math.hypot(dx, dy) || 1;
      const side = crowd % 2 === 1 ? 1 : -1;
      const mag = Math.min(1.8, 0.9 * Math.ceil(crowd / 2));
      xOffset = (-dy / len) * side * mag;
      yOffset = (dx / len) * side * mag;
    }
    placed.push({
      ent: c.ent,
      x: c.x,
      y: c.y,
      dist: c.dist,
      tier: c.tier,
      yLift: Math.min(crowd, 3) * 0.55,
      xOffset,
      yOffset,
      speed: c.speed,
      secondary: labelSecondary(c.ent, c.tier),
    });
  }
  return placed;
}
