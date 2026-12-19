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
 * 新鲜度来源优先级单处在 FreshnessState（V-C3/V-C4/V-C7 同口径）：
 * body[data-freshness]（F0-C3 DOM 真相）> offlineDemo（离线宿主
 * 显式声明）> store.freshness（显式注入）> unknown。store 粘住的
 * 旧 live 不许压过 body stale。无判读绝不默认 live：
 * bogus/'STALE'/空 store 一律 unknown、冻结动画。
 */

import { FRESHNESS_STATES, freshnessOf } from './FreshnessState.js';
import { forwardENU } from '../math/Coord.js';

export { FRESHNESS_STATES, freshnessOf };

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

/**
 * 实体类别单处判读：type 有效且非 unknown 时认 type，否则回退 kind
 * （perceived 输出常用 kind 承载类别、type=unknown）。标签/感知框/
 * 强调分级全走这里，不许一处认 kind 另一处只认 type 导致同一目标
 * 有框无标签（R3）。
 */
export function entityKindOf(ent) {
  if (!ent || typeof ent !== 'object') return '';
  // trim+小写单处判读（R4）：' Car '/'UNKNOWN' 这类上游口径漂移
  // 不许一处认一处不认；消费点禁止再读 raw type/kind。
  const type = typeof ent.type === 'string' ? ent.type.trim().toLowerCase() : '';
  if (type && type !== 'unknown') return type;
  const kind = typeof ent.kind === 'string' ? ent.kind.trim().toLowerCase() : '';
  return kind || type;
}

/** parked 只认布尔 true（R4）：'false'/'true'/1 等字符串/数字腐蚀
 * 不许靠 truthiness 把行驶车辆误判停放、或把停放车放进切入候选。 */
export function isParked(ent) {
  return !!ent && ent.parked === true;
}

/**
 * 帧绑定探针字段（R4）：各面 userData 统一挂 freshness + frameId，
 * 截图 probe 同一次 evaluate 读横幅/HUD/各面探针做同帧对账，
 * 不许横幅说 stale、探针是上一帧 live 的拼凑证据。
 */
export function validFrameId(v) {
  // 收紧（R6 P2）：帧标识只认非负安全整数（t_us/frame_id/seq
  // 的真实口径）。旧实现任意有限数（-1/1.5/1e30）与任意非空
  // 字符串（'x'/'1e6'/' 123 '）都算真帧，探针同值对账会被
  // 腐蚀值冒充同帧证据。数字串只认纯十进制位串并归一为
  // number，与 DOM dataset 字符串形态对账时同值。
  if (typeof v === 'number') {
    return (Number.isSafeInteger(v) && v >= 0) ? v : null;
  }
  if (typeof v === 'string' && /^\d{1,15}$/.test(v)) {
    const n = Number(v);
    return Number.isSafeInteger(n) ? n : null;
  }
  return null;
}

/**
 * 高程参考收窄（R6 P2）：ego z 作 NPC 标签/丝带地面参考时
 * 只认本地高程域 [-30, 120]m。旧绝对域 [-50, 300] 太宽，
 * ego z=250 这类腐蚀参考能放行 z=245 的腐蚀 NPC 标签飘天；
 * 仿真 ENU z 是相对高程（高架/坡道在数十米内），120m 已留
 * 足余量。域外返回 null（无参考，走路高回退，不编造）。
 */
export const Z_REFERENCE_MIN = -30;
export const Z_REFERENCE_MAX = 120;
export function referenceZOf(v) {
  const n = finiteOrNull(v);
  return (n !== null && n >= Z_REFERENCE_MIN && n <= Z_REFERENCE_MAX)
    ? n : null;
}

/**
 * 真帧标识单处判读（R5）：生产路径 SceneDirector.update 把后端
 * scene.t_us（或 frame_id）写入 store.frameId，五面探针/横幅/HUD
 * DOM dataset 全读这一处同值；旧 R4 只读 store 上从未被生产写入
 * 的字段，探针 frameId 恒 null 假绑定。无真帧标识返回 null，
 * 不编造序号冒充同帧证据。
 */
export function frameIdOf(store) {
  if (!store || typeof store !== 'object') return null;
  for (const k of ['frameId', 'frame_id', 't_us', 'seq']) {
    const v = validFrameId(store[k]);
    if (v !== null) return v;
  }
  return null;
}

/** 从后端帧提取真帧标识（导演生产写入用）：scene.t_us 优先。 */
export function frameIdFromFrame(frame, topoData) {
  const candidates = [
    frame && frame.t_us, frame && frame.frame_id, frame && frame.frameId,
    topoData && topoData.t_us,
    topoData && topoData.metrics && topoData.metrics.t_us,
    topoData && topoData.metrics && topoData.metrics.scene
      && topoData.metrics.scene.t_us,
  ];
  for (const c of candidates) {
    const v = validFrameId(c);
    if (v !== null) return v;
  }
  return null;
}

export function frameBindingOf(store, pres) {
  return { freshness: pres ? pres.state : 'unknown', frameId: frameIdOf(store) };
}

/** 可读下限（R4）：降级靠去饱和+横幅+冻结表达，框/轨迹/预测的
 * 不透明度不许随 pres.opacity 一起沉到看不见——stale 帧仍须能
 * 指认前车框与轨迹走向（最后已知可读，不是假活）。 */
export function readableOpacity(base, pres, floor) {
  return Math.max(floor, base * (pres ? pres.opacity : 1));
}

/** 速度向量域上限（m/s）：单分量与合成模长都不许超此值。 */
export const MAX_VELOCITY_MS = 80;

/**
 * vx/vy 速度向量清洗：两分量都须是真数、单分量与模长都在域内。
 * 任一缺失/腐蚀/越界返回 null——半个向量或千米每秒级腐蚀值不许
 * 触发切入警示、也不许合成标签速度（R3）。返回 {vx, vy, speed}。
 */
export function velocityVectorOf(ent) {
  if (!ent || typeof ent !== 'object') return null;
  const vx = finiteOrNull(ent.vx);
  const vy = finiteOrNull(ent.vy);
  if (vx === null || vy === null) return null;
  if (Math.abs(vx) > MAX_VELOCITY_MS || Math.abs(vy) > MAX_VELOCITY_MS) return null;
  const speed = Math.hypot(vx, vy);
  if (speed > MAX_VELOCITY_MS) return null;
  return { vx, vy, speed };
}

/**
 * 类别尺寸域上限（长/宽/高，m）：感知框尺寸按类别钳制，设施/未知
 * 物不许借千米级或卡车级尺寸画成幽灵大框（R3）。未列类别走
 * 通用域（长 12 / 宽 4 / 高 6，覆盖一般道路构件）。
 */
const DIMENSION_DOMAIN = {
  pedestrian: [1.2, 1.2, 2.2],
  bicycle: [2.4, 1.2, 2.0], cyclist: [2.4, 1.2, 2.0],
  motorcycle: [2.8, 1.4, 2.2],
  car: [6.0, 2.6, 2.4], suv: [6.2, 2.7, 2.6],
  truck: [14, 3.2, 4.5], bus: [15, 3.2, 4.2],
  bollard: [0.6, 0.6, 1.4], wheel_stop: [0.6, 2.4, 0.6],
  cone: [0.8, 0.8, 1.2], hydrant: [0.8, 0.8, 1.4],
  barrier: [8, 1.2, 1.6], charger: [1.2, 1.2, 2.2],
  ev_charger: [1.2, 1.2, 2.2], pole: [1.0, 1.0, 9],
  tree: [3.5, 3.5, 9], planter: [8, 8, 1.5],
  gate: [6, 1.2, 3], sign: [1.5, 2.0, 4], streetlight: [1.0, 1.0, 12],
  speed_limit: [1.5, 2.0, 4], stop: [1.5, 2.0, 4], stop_sign: [1.5, 2.0, 4],
  warning: [1.5, 2.0, 4], crosswalk_warn: [1.5, 2.0, 4],
  curve_warn: [1.5, 2.0, 4], slope_warn: [1.5, 2.0, 4],
  height_limit: [1.5, 2.0, 4], exit_sign: [1.5, 2.0, 4],
  pier: [3, 3, 8], pillar: [3, 3, 8], wall: [12, 1.5, 6],
  bus_shelter: [8, 3.5, 4], bench: [3, 1.5, 1.5],
  unknown: [4, 3, 8], unknown_static: [4, 3, 8], construction: [6, 4, 6],
};
export function dimensionDomainOf(kind) {
  return DIMENSION_DOMAIN[String(kind || '').trim().toLowerCase()] || [12, 4, 6];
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
 * 等距抽样到恰好 cap 个（覆盖全数组而非只截头部，首末元素必含）。
 * 平滑口径（R3）：下标按 i*(n-1)/(cap-1) 均匀铺开，n 刚超 cap 时
 * 只丢极少数点——旧 ceil 步长在 n=cap+1 时步长跳到 2、样本量
 * 腰斩，轨迹/点云在门限两侧观感突变。成本 O(cap)，与 n 无关；
 * 非数组返回 []；长度未超限时原样返回（调用方不得原地排序它）。
 */
export function boundedSample(arr, cap) {
  if (!Array.isArray(arr)) return [];
  const limit = Math.max(1, Math.floor(cap) || 1);
  if (arr.length <= limit) return arr;
  if (limit === 1) return [arr[arr.length - 1]];
  const out = new Array(limit);
  const last = arr.length - 1;
  for (let i = 0; i < limit; i++) {
    out[i] = arr[Math.round(i * last / (limit - 1))];
  }
  return out;
}

/** 与 boundedSample 同口径的下标版（ref_x/ref_y 等配对数组用）。 */
export function boundedIndices(length, cap) {
  const n = Math.max(0, Math.floor(finiteOrNull(length)) || 0);
  const limit = Math.max(1, Math.floor(cap) || 1);
  if (n <= limit) return Array.from({ length: n }, (_, i) => i);
  if (limit === 1) return [n - 1];
  const out = new Array(limit);
  for (let i = 0; i < limit; i++) {
    out[i] = Math.round(i * (n - 1) / (limit - 1));
  }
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
  const k = entityKindOf(ent);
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

/**
 * 标签速度：speed 优先（带符号，倒车为负）；缺失时由 vx/vy 合成，
 * 向量先过域校验，再按 heading 投影定符号——倒车/逆行目标不许
 * 被 hypot 抹成正速度（R3）。heading 缺失时只报模长（方向未知
 * 不编造符号）；向量越界/半缺失返回 null。
 */
export function labelSpeedOf(ent) {
  if (!ent) return null;
  const rawDirect = finiteOrNull(ent.speed);
  // speed 腐蚀不压合法向量（R4）：域内 speed 优先；9999/'fast'
  // 这类腐蚀值在有合法 vx/vy 时让位向量，无向量才钳制显示。
  if (rawDirect !== null && rawDirect >= LABEL_SPEED_MIN
      && rawDirect <= LABEL_SPEED_MAX) return rawDirect;
  const vel = velocityVectorOf(ent);
  // 腐蚀 speed 回 null（R5 P2）：9999/-9999 无合法向量时旧实现
  // 钳成 80/-30 编造速度挂标签；域外即缺失，不显示假数值。
  if (!vel) return null;
  const heading = finiteOrNull(ent.heading);
  if (heading === null || vel.speed < 1e-6) return clampLabelSpeed(vel.speed);
  const [hfx, hfy] = forwardENU(heading);
  const along = vel.vx * hfx + vel.vy * hfy;
  // 侧滑符号连续（R4）：旧 along<0?-speed:+speed 在速度近垂直
  // 航向（侧滑/横移）时符号瞬跳满幅。纵向分量占比 >=0.5 时报
  // 全模长带符号；占比更小时线性收敛到 0，符号随 along 连续
  // 过零，不跳变。前进/倒车纯纵向口径不变。
  const ratio = along / vel.speed;
  const signed = Math.abs(ratio) >= 0.5
    ? Math.sign(ratio) * vel.speed
    : 2 * along;
  return clampLabelSpeed(signed);
}

/**
 * 标签距离补偿系数：尾随相机距 ego 约 11m，标签世界尺度随
 * (dist+11) 线性放大、封顶 2.6，使 20–60m 标签屏幕像素高
 * 大致守恒（最小可读像素，R3）；近处不缩小。dist 未知按 1。
 */
export function labelScaleFactor(dist) {
  const d = finiteOrNull(dist);
  if (d === null || d <= 14) return 1;
  // R4 再抬一档：R3 真链 36-38m 标签次级文案在 1920 下仍糊
  // （体验席指认），38m 系数 2.04→2.33，配合全量基尺度上调
  // 与纹理分辨率提升守次级可读；糊团由屏幕空间避让兜底。
  return Math.min(3.2, 1 + (d - 14) / 18);
}

function _labelPriority(ent, dist) {
  const k = entityKindOf(ent);
  // 距离 unknown 时按中距计：弱势者仍优先，但不冒充近处。
  let score = dist === null ? 30 : dist;
  if (VULNERABLE.has(k)) score -= 14;       // 弱势者优先占位
  else if (k === 'truck' || k === 'bus') score -= 4;
  if (confidenceTier(ent) === 'low') score -= 3; // 低置信更需要被看见核查
  return score;
}

/** 次级文本：ai_state（真实）> 类型+置信度 > 类型。截断防溢出纹理。 */
export function labelSecondary(ent, tier, dist = null) {
  void dist; // R5 起次级全文不按距离截断，参数保留兼容调用方
  if (tier !== 'full') return '';
  const state = typeof ent.ai_state === 'string' ? ent.ai_state.trim() : '';
  // 次级不截断（R5）：R4 远距把长次级文案截到 7 字加省略号，
  // 密帧/远距下状态信息被吃掉还像真值。全文保留（仅 48 字
  // 安全上限防纹理爆炸），可读性由纹理自适应字号+距离补偿
  // 尺度守，不靠截断假装可读。
  if (state) return state.length > 48 ? state.slice(0, 48) : state;
  const conf = confidenceOf(ent);
  const type = entityKindOf(ent);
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
  // z 参考校验（R5 P2，R6 收窄）：ego z 先过 referenceZOf
  // 本地高程域 [-30,120]，腐蚀参考（9999/250）不许把合法
  // NPC z 判成离谱、或放行同簇腐蚀 z。
  const egoZ = ego ? referenceZOf(ego.z) : null;
  const cands = [];
  const seen = new Set();
  for (const item of boundedSample(entities, MAX_SCAN_LABELS)) {
    // 包装项 {ent,_labelSource}（R4 满载成本）：LabelView 不再
    // spread 拷贝每个实体的全部字段只为打来源标记。
    const ent = (item && typeof item === 'object' && item.ent
      && typeof item.ent === 'object' && item.x === undefined)
      ? item.ent : item;
    const labelSource = (item && item !== ent) ? item._labelSource
      : (ent && ent._labelSource);
    if (!ent || ent.id === undefined || ent.id === null) continue;
    const type = entityKindOf(ent);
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
    // 全量档放宽到 40m（弱势者 48m）：20–40m 是前车判读区，
    // 紧凑小字在此距离不可读（R3 要求该距离段至少 3 张可读）。
    const tier = (dist !== null && (dist <= 40 || (vulnerable && dist <= 48)))
      ? 'full' : 'compact';
    // 紧凑档只给速度：无速度的紧凑标签是空标签，不挂。
    if (tier === 'compact' && speed === null) continue;
    // 标签 z 域校验（R4，R6 收窄）：与 ego 参考高差 >8m
    // （旧 12m 放行邻层/腐蚀簇）或绝对高程离谱（>150m）的
    // z 是腐蚀值，置 null 走路高回退，不许标签飘上天/埋地下。
    let z = finiteOrNull(ent.z);
    if (z !== null && (z < -50 || z > 150
        || (egoZ !== null && Math.abs(z - egoZ) > 8))) z = null;
    const heightRaw = finiteOrNull(ent.height);
    cands.push({
      ent, x, y, dist, speed, tier, vulnerable, kind: type,
      _labelSource: labelSource || null,
      z,
      // 帧真值速度（导演生产写入 frameSpeed）：stale 标签显
      // 最后已知真值，不显死推算衰减值（R5）。
      frameSpeed: labelSpeedOf({ speed: ent.frameSpeed,
        vx: ent.vx, vy: ent.vy, heading: ent.heading }),
      height: (heightRaw !== null && heightRaw > 0 && heightRaw <= 12)
        ? heightRaw : null,
      prio: _labelPriority(ent, dist),
    });
  }
  cands.sort((a, b) => a.prio - b.prio);
  // 空间去重（R3 注入帧实证）：真值与感知同一物理目标 id 不同，
  // (kind,id) 去重挡不住，两张标签叠同一辆车。1.2m 内只留
  // 优先级高者（同距时真值候选在前，稳定排序保留真值）。
  const deduped = [];
  // 空间网格去重（R4 满载成本）：512 候选两两 hypot 是 26 万次
  // 开方/帧；1.2m 网格只查邻格，成本与候选密度成正比有界。
  const grid = new Map();
  for (const c of cands) {
    const src = c._labelSource;
    let dup = false;
    if (src) {
      const gx = Math.floor(c.x / 1.2);
      const gy = Math.floor(c.y / 1.2);
      for (let ix = gx - 1; ix <= gx + 1 && !dup; ix++) {
        for (let iy = gy - 1; iy <= gy + 1 && !dup; iy++) {
          const cell = grid.get(`${ix},${iy}`);
          if (!cell) continue;
          for (const d of cell) {
            if (d._labelSource && d._labelSource !== src
                && Math.hypot(c.x - d.x, c.y - d.y) < 1.2) { dup = true; break; }
          }
        }
      }
    }
    if (dup) continue;
    deduped.push(c);
    const key = `${Math.floor(c.x / 1.2)},${Math.floor(c.y / 1.2)}`;
    if (!grid.has(key)) grid.set(key, []);
    grid.get(key).push(c);
  }
  cands.length = 0;
  cands.push(...deduped);

  // ego 纳入避让：自车标签占位，贴着 ego 的 NPC 标签抬高/横移，
  // 不与 ego 标签在屏幕上糊成一团（世界距避让是投影重叠的缓解层）。
  const placed = [];
  // 屏幕空间避让（R4）：世界距不近但同方位角排队的目标（同车道
  // 前后车）投影重叠糊团，旧世界距避让看不见。按标签角宽估算
  // 投影重叠：角距 < 两标签半角宽和即视为屏幕邻居，抬高/横移
  // 量随距离放大（远处 0.9m 横移在屏幕上几乎不动）。
  // 方位角差走点积 acos（坐标约定门禁禁裸 atan2 朝向计算）。
  const angleBetween = (a, b) => {
    const ax = a.x - ex; const ay = a.y - ey;
    const bx = b.x - ex; const by = b.y - ey;
    const cos = (ax * bx + ay * by)
      / Math.max(1e-9, Math.hypot(ax, ay) * Math.hypot(bx, by));
    return Math.acos(Math.max(-1, Math.min(1, cos)));
  };
  const halfAngleOf = (dist, tier) => {
    if (dist === null) return 0;
    const baseW = tier === 'full' ? 3.6 : 3.0;
    const w = baseW * labelScaleFactor(dist) * 0.62; // 文字区约占精灵宽六成
    return Math.atan((w / 2) / (dist + 11));
  };
  // 屏幕空间贪心避让（R5 密帧）：旧实现只按拥挤计数交替横移
  // 一档，同车道排队/密帧下多张标签仍投影重叠糊团。现在对每张
  // 候选试 (横移档 × 抬高档) 组合，按与已放置标签（含 ego 占位）
  // 的角重叠量选最小者；横移/抬高量随距离放大守屏幕位移。
  // 仍重叠严重且非豁免的低优先级标签才丢弃，不硬叠。
  const placedMeta = [];
  if (egoKnown) {
    placedMeta.push({ x: ex, y: ey, dist: 0, tier: 'ego',
      xOffset: 0, yOffset: 0, yLift: 0, isEgo: true });
  }
  const overlapScore = (c, xOff, yOff, lift) => {
    if (!egoKnown || c.dist === null) {
      let sc = 0;
      for (const p of placedMeta) {
        const d = Math.hypot(c.x + xOff - (p.x + p.xOffset),
          c.y + yOff - (p.y + p.yOffset));
        if (d < LABEL_CROWD_DIST_M) sc += (LABEL_CROWD_DIST_M - d);
      }
      return sc;
    }
    // 标签中心相对 ego 的方位/俯仰角（小角近似，横移垂向分量
    // 与抬高分别映射到水平/垂直角位移）。
    const dx = c.x - ex; const dy = c.y - ey;
    const len = Math.hypot(dx, dy) || 1;
    const perpX = -dy / len; const perpY = dx / len;
    const sideM = xOff * perpX + yOff * perpY;
    const range = c.dist + 11;
    const az = Math.atan(sideM / range);
    // 基础俯仰：尾随相机高于标签，同方位不同距离的标签在
    // 屏幕上天然纵向分离，模型须计入否则密帧误判全重叠。
    const el = Math.atan((lift - 2.5) / range);
    const halfW = halfAngleOf(c.dist, c.tier);
    const halfH = halfW * 0.40; // R6: 旧 0.30 低估板高，密帧中排仍叠
    let score = 0;
    for (const p of placedMeta) {
      if (p.dist === null) continue;
      const pdx = p.x - ex; const pdy = p.y - ey;
      const plen = Math.hypot(pdx, pdy) || 1;
      const pSideM = p.xOffset * (-pdy / plen) + p.yOffset * (pdx / plen);
      const pRange = (p.dist || 0) + 11;
      // 两标签中心方位角差（点积 acos，坐标门禁禁裸 atan2 朝向）
      const da = p.isEgo ? Math.abs(az)
        : angleBetween(c, p);
      const azDiff = Math.abs(da + az - Math.atan(pSideM / pRange));
      const elDiff = Math.abs(el - Math.atan((p.yLift - 2.5) / pRange));
      const pHalfW = p.isEgo ? 0.045 : halfAngleOf(p.dist, p.tier);
      const pHalfH = pHalfW * 0.40;
      const ox = (halfW + pHalfW) - azDiff;
      const oy = (halfH + pHalfH) - elDiff;
      if (ox > 0 && oy > 0) {
        score += (ox * oy) / Math.max(1e-9, halfW * halfH) * 0.25;
      }
      // 世界距过近额外惩罚（近处标签物理重叠）
      const wd = Math.hypot(c.x + xOff - (p.x + p.xOffset),
        c.y + yOff - (p.y + p.yOffset));
      if (wd < LABEL_CROWD_DIST_M) score += (LABEL_CROWD_DIST_M - wd) * 0.5;
    }
    return score;
  };
  for (const c of cands) {
    if (placed.length >= MAX_LABELS) break;
    let neighbours = 0;
    for (const p of placed) {
      if (Math.hypot(c.x - p.x, c.y - p.y) < LABEL_CROWD_DIST_M) neighbours++;
      else if (egoKnown && c.dist !== null && p.dist !== null
          && c.dist > 6 && p.dist > 6) {
        const da = angleBetween(c, p);
        if (da < (halfAngleOf(c.dist, c.tier)
            + halfAngleOf(p.dist, p.tier)) * 0.92) neighbours++;
      }
    }
    const exempt = c.vulnerable && c.dist !== null && c.dist <= 18;
    // 试位：横移 0/±1/±2 档 × 抬高 0..3 档，选重叠最小；
    // 同分偏好小偏移（不漂离实体）。
    const dx = egoKnown ? c.x - ex : 1;
    const dy = egoKnown ? c.y - ey : 0;
    const len = Math.hypot(dx, dy) || 1;
    const perpX = -dy / len; const perpY = dx / len;
    const distBoost = c.dist === null ? 1
      : Math.max(1, Math.min(2.6, (c.dist + 11) / 20));
    const sideStep = 1.1 * distBoost;
    const liftStep = 0.85 * Math.max(1, Math.min(2.0,
      c.dist === null ? 1 : (c.dist + 11) / 26));
    // 横移视口钳制（R6）：尾随相机垂直 FOV 58°，900×700
    // 水平半 FOV 约 35.5°、1920 约 44.6°；取保守限 0.60rad
    // （34.4°）减标签半角宽。旧横移只看重叠，贴边目标被
    // 避让横移推出视口、标签与引导线被屏幕裁切。方位角走
    // 点积 acos + 叉积符号（坐标门禁禁裸 atan2 朝向计算）；
    // ego 航向缺失时不钳制（方向未知不编造）。
    const egoHeading = ego ? finiteOrNull(ego.heading) : null;
    let baseAz = null;
    let azLimit = null;
    if (egoKnown && egoHeading !== null && c.dist !== null && c.dist > 0) {
      const [hfx, hfy] = forwardENU(egoHeading);
      const vx = c.x - ex; const vy = c.y - ey;
      const cosAz = (hfx * vx + hfy * vy) / Math.max(1e-9, c.dist);
      const crossAz = hfx * vy - hfy * vx; // 左正
      baseAz = Math.acos(Math.max(-1, Math.min(1, cosAz)))
        * (crossAz >= 0 ? 1 : -1);
      azLimit = Math.max(0.18, 0.60 - halfAngleOf(c.dist, c.tier));
    }
    let best = null;
    for (const sideTier of [0, 1, -1, 2, -2]) {
      for (let liftTier = 0; liftTier <= 3; liftTier++) {
        const xOff = perpX * sideTier * sideStep;
        const yOff = perpY * sideTier * sideStep;
        const lift = liftTier * liftStep;
        let score = overlapScore(c, xOff, yOff, lift)
          + Math.abs(sideTier) * 0.02 + liftTier * 0.02;
        let labelAz = baseAz;
        if (baseAz !== null) {
          // 横移垂向分量（左正，与方位角同号）映射角位移
          const sideM = sideTier * sideStep;
          labelAz = baseAz + Math.atan(sideM / (c.dist + 11));
          const over = Math.abs(labelAz) - azLimit;
          if (over > 0) score += over * 10; // 出视口强惩罚，优先向内横移
        }
        if (!best || score < best.score) {
          best = { score, xOff, yOff, lift, sideTier, liftTier, labelAz };
        }
      }
    }
    // 丢弃口径：试遍档位仍严重重叠（score 高）且同团已挤，
    // 低优先级不硬叠；豁免弱势者上限 MAX_CROWD_CLUSTER。
    if (best.score > 1.4 && neighbours >= 2
        && !(exempt && neighbours < MAX_CROWD_CLUSTER)) continue;
    // 视口外剔除（R6）：钳制后方位角仍 >0.85rad 的标签
    // （车侧后方/正后方）尾随相机根本看不见，旧实现照样
    // 占 12 张限量、引导线横穿画面。剔除让位前方目标；
    // BEV 由 LabelView 不传 heading 跳过钳制/剔除。
    if (best.labelAz !== null && best.labelAz !== undefined
        && Math.abs(best.labelAz) > 0.85) continue;
    // 同点糊团（世界距 <3.2m 的邻居 >=2）归属本身含糊，
    // 避让档位救不回指认，丢低优先级；同车道排队（世界距
    // 不近、仅投影重叠）靠档位避让保留，不误杀密帧。
    let worldNeighbours = 0;
    for (const p of placed) {
      if (Math.hypot(c.x - p.x, c.y - p.y) < LABEL_CROWD_DIST_M) {
        worldNeighbours++;
      }
    }
    if (worldNeighbours >= 2 && best.score > 0.30
        && !(exempt && worldNeighbours < MAX_CROWD_CLUSTER)) continue;
    const entry = {
      ent: c.ent,
      kind: c.kind,
      x: c.x,
      y: c.y,
      z: c.z,
      height: c.height,
      dist: c.dist,
      tier: c.tier,
      // 密帧收缩（R5，R6 放宽）：旧 0.78 收缩把次级小字压到
      // 1920 不可读；R6 靠低优先级降档（见下）减糊团，保留
      // 全量档只轻收 0.86，次级守可读。
      scaleFactor: labelScaleFactor(c.dist)
        * (neighbours >= 3 ? 0.86 : neighbours >= 1 ? 0.94 : 1),
      yLift: best.lift,
      xOffset: best.xOff,
      yOffset: best.yOff,
      sideTier: best.sideTier,
      liftTier: best.liftTier,
      overlapScore: best.score,
      azimuthRad: best.labelAz,
      vulnerable: c.vulnerable,
      downgraded: false,
      speed: c.speed,
      frameSpeed: c.frameSpeed,
      secondary: labelSecondary(c.ent, c.tier, c.dist),
    };
    placed.push(entry);
    placedMeta.push({ x: c.x, y: c.y, dist: c.dist, tier: c.tier,
      xOffset: best.xOff, yOffset: best.yOff, yLift: best.lift });
  }
  // 密帧降档（R6）：同屏 >=7 张时次级全文在 1920 下必然糊
  // 成小字（R5 密帧图实证）。口径二选一落降档：优先级前 4
  // 张全量档保留次级全文并守尺度，低优先级全量档降紧凑档
  // 只留速度大字（不放大，板面收一档减叠），弱势者与近处
  // （<=18m）不降。降档明示 downgraded，探针可对账。
  if (placed.length >= 7) {
    let fullKept = 0;
    for (const e of placed) {
      if (e.tier !== 'full') continue;
      const keep = e.vulnerable || (e.dist !== null && e.dist <= 18)
        || fullKept < 4;
      if (keep) { fullKept++; continue; }
      e.tier = 'compact';
      e.secondary = '';
      e.downgraded = true;
      e.scaleFactor *= 0.92;
    }
  }
  return placed;
}
