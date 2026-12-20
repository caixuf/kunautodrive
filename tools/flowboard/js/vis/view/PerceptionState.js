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

/** RGB(0..1) 按饱和保留比向自身灰度靠拢；scale 再整体乘亮度。
 * saturation > 1 为过饱和外推（R8 预测模态补偿画布滤镜二次
 * 去饱和专用，见 predictionSaturationOf），通道钳回 [0,1]，
 * 上限 2.5 防外推把颜色推成纯色块丢色相。 */
export function desaturateRgb(rgb, saturation, scale = 1) {
  const [r, g, b] = rgb;
  const grey = 0.2126 * r + 0.7152 * g + 0.0722 * b;
  const s = Math.max(0, Math.min(2.5, saturation));
  const cl = (v) => Math.max(0, Math.min(1, v * scale));
  return [
    cl(grey + (r - grey) * s),
    cl(grey + (g - grey) * s),
    cl(grey + (b - grey) * s),
  ];
}

/* ── 预测模态饱和补偿（R8） ──────────────────────────────────
 * stale 降级分工：全景去饱和靠画布 CSS filter（style.css
 * body[data-freshness] #scene3d canvas，stale saturate(.48)/
 * disconnected .26/unknown .68/demo .72）+ 横幅 + 冻结动画 +
 * alpha 一致降级，预测丝带不许单独假活。但模态辨识面（绿
 * solid/品红 chevron/紫 banded）是安全语义，R7 内部饱和
 * 下限 0.92/0.82 再被画布 0.48 洗一层后有效饱和只剩
 * 0.44/0.39，图面放大只剩粉灰竖纹分不开（体验席实证）。
 * R8 只补偿辨识面：内部过饱和外推，使滤镜后有效饱和落到
 * 目标值（stale 主 0.78/次 0.68，仍明显低于 live 的 1.0，
 * 降级感保留；disconnected 主 0.55/次 0.47 更退一档）。
 * 其余感知面（框/点云/轨迹）不补偿，继续双重去饱和退场。
 * 画布滤镜数值与 style.css 同源登记于此，改 CSS 须同步。 */
export const CANVAS_SATURATION = {
  live: 1, demo: 0.72, unknown: 0.68, stale: 0.48, disconnected: 0.26,
};
const PRED_EFFECTIVE_SATURATION = {
  // [主模态, 次模态] 滤镜后有效饱和目标；live/demo 不补偿
  // （demo 内部 0.80 已与真数据区分，不再外推）。
  unknown: [0.70, 0.60],
  stale: [0.78, 0.68],
  disconnected: [0.55, 0.47],
};
export function predictionSaturationOf(pres, isPrimary) {
  // fail-closed（R9 P2）：bogus/缺失 state 一律按 unknown 补偿
  // 口径，saturation 腐蚀（NaN/Inf/数字串/缺失）回退该态呈现
  // 默认并钳 [0,1]——旧实现 bogus state + saturation 缺失产
  // NaN 内部饱和，颜色通道被 NaN 污染整条丝带消失无探针痕迹。
  const raw = pres && typeof pres === 'object' ? pres.state : null;
  const state = Object.hasOwn(CANVAS_SATURATION, raw) ? raw : 'unknown';
  const canvas = CANVAS_SATURATION[state];
  const target = PRED_EFFECTIVE_SATURATION[state];
  if (!target) {
    const internal = Math.max(0, Math.min(1,
      finiteOr(pres && pres.saturation, PRESENTATION[state].saturation)));
    return { internal, canvas, effective: internal * canvas };
  }
  const effective = target[isPrimary ? 0 : 1];
  return { internal: effective / canvas, canvas, effective };
}

/** 门架近相机收敛系数（R8）：rung 距尾随相机越近角尺寸越
 * 爆炸（live-small 左侧近相机 rung 巨型薄荷色足球门横跨
 * 草地、透显压过 ego/前车）。camDist<=13m 缩到 0.30 下限
 * （仍留归属标记不消失），28m 外全尺寸；alpha 同系数衰减
 * 由调用方按 0.30+0.70*scale 折算。距离腐蚀（NaN/Inf/null/
 * 数字串，R9 P2）fail-closed 取 0.30 保守下限——旧实现回 1
 * 全尺寸，腐蚀距离恰是近相机巨型门架最不该放大的情形。 */
export function gateScaleForCamDist(camDist) {
  const d = finiteOrNull(camDist);
  if (d === null) return 0.30;
  return Math.max(0.30, Math.min(1, (d - 6) / 22));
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

function _labelPriority(kind, conf, dist) {
  // 距离 unknown 时按中距计：弱势者仍优先，但不冒充近处。
  // kind/conf 由候选循环单处判读后传入（满载成本：不重复
  // entityKindOf trim/小写与 confidenceOf）；conf<0.45 与
  // confidenceTier 'low' 同口径。
  let score = dist === null ? 30 : dist;
  if (VULNERABLE.has(kind)) score -= 14;    // 弱势者优先占位
  else if (kind === 'truck' || kind === 'bus') score -= 4;
  if (conf !== null && conf < 0.45) score -= 3; // 低置信更需要被看见核查
  return score;
}

/** 次级文本：ai_state（真实）> 类型+置信度 > 类型。截断防溢出纹理。 */
export function labelSecondary(ent, tier, dist = null, known = null) {
  void dist; // R5 起次级全文不按距离截断，参数保留兼容调用方
  if (tier !== 'full') return '';
  const state = typeof ent.ai_state === 'string' ? ent.ai_state.trim() : '';
  // 次级不截断（R5）：R4 远距把长次级文案截到 7 字加省略号，
  // 密帧/远距下状态信息被吃掉还像真值。全文保留（仅 48 字
  // 安全上限防纹理爆炸），可读性由纹理自适应字号+距离补偿
  // 尺度守，不靠截断假装可读。
  if (state) return state.length > 48 ? state.slice(0, 48) : state;
  const conf = known ? known.conf : confidenceOf(ent);
  const type = known ? known.kind : entityKindOf(ent);
  if (conf !== null) return `${type} ${Math.round(conf * 100)}%`.trim();
  return type;
}


/* ── 标签板面几何（R7 单处口径，LabelView 与避让共用） ──────────
 * R6 图面实证：单行纹理把速度+长次级挤进 320px 再缩字，次级
 * 在 1920 下只有 ~8px 且板面互相压叠——probe 对账全文不等于
 * 用户看得见。R7 全量档改两行板（速度上、次级下），板宽随
 * 次级长度撑开守字号（长次级板更宽、字不更小）；紧凑档只
 * 速度一行。板面世界尺寸在此单处定义，渲染 sprite 与屏幕
 * 矩形避让模型共用同一组数字，不许两处各算一份漂移。
 */
export const LABEL_BOARD = {
  full:    { base: 2.85, aspectH: 0.286 },  // 两行板 448x128
  compact: { base: 2.40, aspectH: 0.313 },  // 速度一行 256x80
  ego:     { base: 2.15, aspectH: 0.250 },  // EGO 板 320x80
};
export function labelBoardWidthFactor(tier, secondary) {
  if (tier !== 'full') return tier === 'compact' ? 0.85 : 1;
  const len = typeof secondary === 'string' ? secondary.length : 0;
  return Math.min(1.48, Math.max(1, 0.98 + len * 0.02));
}
/** 板面世界尺寸：{widthFactor, boardW, boardH, scaleFactor}。 */
export function labelBoardOf(tier, secondary, dist, opts = {}) {
  const spec = LABEL_BOARD[tier] || LABEL_BOARD.compact;
  const widthFactor = labelBoardWidthFactor(tier, secondary);
  const scaleFactor = labelScaleFactor(dist) * (opts.shrink || 1);
  const vp = opts.viewportScale > 0 ? opts.viewportScale : 1;
  return {
    widthFactor,
    scaleFactor,
    boardW: spec.base * widthFactor * scaleFactor * vp,
    boardH: spec.base * spec.aspectH * scaleFactor * vp,
  };
}
/** 两板屏幕矩形（az/el 半角）交叠面积（rad^2），0 = 不压叠。 */
export function labelRectOverlapArea(a, b) {
  if (!a || !b) return 0;
  const ox = (a.halfW + b.halfW) - Math.abs(a.az - b.az);
  const oy = (a.halfH + b.halfH) - Math.abs(a.el - b.el);
  return (ox > 0 && oy > 0) ? ox * oy : 0;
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
    const conf = confidenceOf(ent);
    const hasState = typeof ent.ai_state === 'string' && ent.ai_state.trim() !== '';
    if (speed === null && !hasState && conf === null) continue;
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
      ent, x, y, dist, speed, tier, vulnerable, kind: type, conf,
      _labelSource: labelSource || null,
      z,
      // 帧真值速度（导演生产写入 frameSpeed）：stale 标签显
      // 最后已知真值，不显死推算衰减值（R5）。
      frameSpeed: labelSpeedOf({ speed: ent.frameSpeed,
        vx: ent.vx, vy: ent.vy, heading: ent.heading }),
      // height 与渲染同钳 6m（R8 工程席）：旧模型上限 12 与
      // LabelView dimensionOr(height,1.5,6) 不一致，高目标
      // 矩形 el 系统性偏高、避让失真。缺失/非正仍 null。
      height: (heightRaw !== null && heightRaw > 0)
        ? Math.min(heightRaw, 6) : null,
      prio: _labelPriority(type, conf, dist),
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
    // 无来源条目永不命中去重判定（查侧要求 d._labelSource
    // 非空且不同），不入网格省满载 Map/模板串成本，语义不变。
    if (src) {
      const key = `${Math.floor(c.x / 1.2)},${Math.floor(c.y / 1.2)}`;
      if (!grid.has(key)) grid.set(key, []);
      grid.get(key).push(c);
    }
  }
  cands.length = 0;
  cands.push(...deduped);

  // ego 纳入避让：自车标签占位，贴着 ego 的 NPC 标签抬高/横移，
  // 不与 ego 标签在屏幕上糊成一团。
  const placed = [];
  const placedHalf = []; // 与 placed 对齐的 halfAngleOf(dist,tier,'') 缓存
  // 夹角余弦：a.dist/b.dist 即 hypot(x-ex,y-ey) 本值（候选/已
  // 放置构造时同式算得），复用省每对两次 hypot，结果逐位一致。
  const cosBetween = (a, b) => {
    const ax = a.x - ex; const ay = a.y - ey;
    const bx = b.x - ex; const by = b.y - ey;
    return (ax * bx + ay * by) / Math.max(1e-9, a.dist * b.dist);
  };
  const angleBetween = (a, b) =>
    Math.acos(Math.max(-1, Math.min(1, cosBetween(a, b))));
  const halfAngleOf = (dist, tier, secondary) => {
    if (dist === null) return 0;
    const b = labelBoardOf(tier, secondary || '', dist);
    // 近侧目标相机距远小于 dist+9（侧方目标 dist+9 高估
    // 36% 级，R8 工程席），邻居判定按保守近距 dist+3、
    // 半宽系数 0.50（纹理板实际占比 440/448=98.2%）。
    return Math.atan((b.boardW * 0.50) / Math.max(4, dist + 3));
  };
  // ── R7 屏幕矩形硬避让（尾随相机模型） ──────────────────────
  // R6 体验席图面实证：降档口径 probe 成立，但保留全量板中心
  // 互相压叠、次级糊不可读，行人板被降档板压住。根因是旧
  // 避让模型与真实相机脱节（range 按 dist+11、俯仰按 lift-2.5、
  // 板高低估），模型说不重叠、图面叠成一团。R7 按 CameraRig
  // 尾随相机真参数建矩形模型：相机在 ego 后 9m、高 3.0m；
  // 板面尺寸走 labelBoardOf 单处口径（与渲染 sprite 同数）；
  // 放置要求与已放置板（含 ego）矩形交叠面积 = 0，试遍
  // 横移/抬高档位仍压叠的低优先级标签直接丢弃（感知框还在，
  // 不堆 10 张糊板），全量档放不下先降紧凑档再试。无航向
  // （BEV 正交俯视）不适用尾随模型，走下方世界距软避让。
  const egoHeading = ego ? finiteOrNull(ego.heading) : null;
  const chaseModel = egoKnown && egoHeading !== null;
  // labelViewportScale 内部钳上界（R8 P2）：调用方传 99 这类
  // 腐蚀值不许把板面撑爆矩形模型/图面，合法小窗补偿 1.18
  // 在界内；下界 0.5 防板面缩没。
  const vpRaw = ego ? finiteOrNull(ego.labelViewportScale) : null;
  const viewportScale = vpRaw !== null && vpRaw > 0
    ? Math.max(0.5, Math.min(1.35, vpRaw)) : 1;
  const denseScene = cands.length >= 6;
  let camX = ex; let camY = ey; let hfx = 1; let hfy = 0;
  if (chaseModel) {
    [hfx, hfy] = forwardENU(egoHeading);
    camX = ex - hfx * 9;
    camY = ey - hfy * 9;
  }
  // 板中心屏幕矩形：az 左正（相对 ego 航向）、el 相对相机水平面。
  // R8 工程席：range 用真实相机相对距离 hypot(fwd,left)，
  // 替代 dist+9 近似——侧方近目标（ego 原点航向 0、车在
  // (2,-10)/(2,-4)）dist+9 把相机距高估、角宽低估约 36%，
  // 旧模型零交叠而真实 sprite 复算交叠约 900px² 量级。
  // 板宽系数按纹理板实际占比：stacked 板 bgW 上限
  // 440/448=98.2%，半宽口径 0.50（含余量），半高同 0.50
  // 保守（stacked bgH 114/128=89%）；另留 0.002rad 间隙。
  // centreH 为相对 ego 地面的板中心高（调用方计入实体 z
  // 相对 ego z），相机高 3.0m 相对 ego 地面。
  const rectOf = (cx, cy, centreH, board) => {
    const vx = cx - camX; const vy = cy - camY;
    const fwd = vx * hfx + vy * hfy;
    const left = -vx * hfy + vy * hfx;
    const range = Math.max(2, Math.hypot(fwd, left));
    return {
      // 相机平面后方（fwd<=2）方位角直接判视口外，不许
      // atan(left/1) 把正后方目标算成小方位角假装可见。
      az: fwd <= 2 ? (left >= 0 ? 1.4 : -1.4)
        : Math.atan(left / fwd),
      el: Math.atan((centreH - 3.0) / range),
      halfW: Math.atan((board.boardW * 0.50) / range) + 0.002,
      halfH: Math.atan((board.boardH * 0.50) / range) + 0.002,
      camRange: range,
    };
  };
  const placedRects = [];
  if (chaseModel) {
    // ego 板占位：车顶低净空+右侧横移 1.0m（与 LabelView 同口径）
    const egoBoard = labelBoardOf('ego', '', 0);
    placedRects.push(rectOf(
      ex + hfy * 1.0, ey - hfx * 1.0,
      dimensionOr(ego.height, 1.5, 6) + 0.38, egoBoard));
  }
  const placedMeta = [];
  if (egoKnown) {
    placedMeta.push({ x: ex, y: ey, dist: 0, tier: 'ego',
      xOffset: 0, yOffset: 0, yLift: 0, isEgo: true,
      halfW: halfAngleOf(0, 'ego', '') });
  }
  // 世界距软避让重叠分（无航向/BEV 路径与旧口径一致）。
  // 满载成本（CI 8.54ms/次超 8ms 线）：旧实现每候选 20 个
  // 横移/抬高档位 × 全部已放置逐对重算 acos/halfAngleOf，
  // 而夹角/半宽/elP/已放置偏移模长与档位无关。先按候选
  // 预compute crowd 不变量，档位循环只剩算术；分项恒非负，
  // 部分分已不优于当前最佳时早退（胜者档位恒全量算完，
  // 选位与分数逐位不变）。
  const crowdOf = (c, cHalf) => {
    const crowd = [];
    for (const p of placedMeta) {
      const angular = egoKnown && !p.isEgo && c.dist !== null
        && c.dist > 6 && p.dist !== null && p.dist > 6;
      crowd.push({
        px: p.x + p.xOffset, py: p.y + p.yOffset,
        // 角重叠惩罚：同方位排队世界距不近但投影重叠，
        // 横移/抬高须能把分降下来（无航向软避让不糊团）。
        da: angular ? angleBetween(c, p) : null,
        halfW: angular ? cHalf + p.halfW : 0,
        elP: angular ? Math.atan((p.yLift - 0.78) / (p.dist + 9)) : 0,
        pOffTerm: angular
          ? Math.hypot(p.xOffset, p.yOffset) / (p.dist + 9) : 0,
      });
    }
    return crowd;
  };
  const overlapScore = (c, crowd, xOff, yOff, elC, sideM, cap) => {
    let sc = 0;
    const sideTerm = Math.abs(sideM) / (c.dist + 9);
    for (const p of crowd) {
      const d = Math.hypot(c.x + xOff - p.px, c.y + yOff - p.py);
      if (d < LABEL_CROWD_DIST_M) sc += (LABEL_CROWD_DIST_M - d);
      if (p.da !== null) {
        const azDiff = Math.max(0, p.da - sideTerm - p.pOffTerm);
        const ox = p.halfW - azDiff;
        const oy = p.halfW * 0.28 - Math.abs(elC - p.elP);
        if (ox > 0 && oy > 0) sc += ox * oy * 400;
      }
      if (sc >= cap) return sc; // 分项非负，不可能反超最佳
    }
    return sc;
  };
  let fullPlaced = 0;
  for (const c of cands) {
    if (placed.length >= MAX_LABELS) break;
    let neighbours = 0;
    let worldNeighbours = 0;
    const cHalf = halfAngleOf(c.dist, c.tier, '');
    for (let pi = 0; pi < placed.length; pi++) {
      const p = placed[pi];
      if (Math.hypot(c.x - p.x, c.y - p.y) < LABEL_CROWD_DIST_M) {
        neighbours++; worldNeighbours++;
      } else if (egoKnown && c.dist !== null && p.dist !== null
          && c.dist > 6 && p.dist > 6) {
        if (angleBetween(c, p) < (cHalf + placedHalf[pi]) * 1.6) {
          neighbours++;
        }
      }
    }
    const exempt = c.vulnerable && c.dist !== null && c.dist <= 18;
    const dx = egoKnown ? c.x - ex : 1;
    const dy = egoKnown ? c.y - ey : 0;
    const len = Math.hypot(dx, dy) || 1;
    const perpX = -dy / len; const perpY = dx / len;
    const secondaryFull = labelSecondary(c.ent, 'full', c.dist,
      { kind: c.kind, conf: c.conf });
    let chosen = null;
    if (chaseModel && c.dist !== null) {
      // 档位尝试：全量优先；密帧已保留 3 张全量且本候选拥挤
      // 时直接紧凑（保留全量 2-3 张守次级可读，低优先降档
      // 或丢弃，不再堆满屏板）。全量 ≤3 是软上限（R8 P2
      // 口径登记）：弱势者豁免、无邻居（neighbours=0）不
      // 触发，稀疏场景可多于 3 张全量，证据账面按此口径。
      const capFull = c.tier === 'full' && !c.vulnerable
        && fullPlaced >= 3 && neighbours >= 1;
      const tierAttempts = capFull ? ['compact']
        : (c.tier === 'full' && c.speed !== null
          ? ['full', 'compact'] : [c.tier]);
      const sideStep = Math.max(1.0, Math.min(2.4, (c.dist + 9) * 0.07));
      const liftStep = Math.max(0.85, Math.min(1.7, (c.dist + 9) * 0.042));
      const baseRect = rectOf(c.x, c.y, 0,
        labelBoardOf(c.tier, secondaryFull, c.dist, { viewportScale }));
      for (const tier of tierAttempts) {
        const downgraded = tier !== c.tier;
        const secondary = tier === 'full' ? secondaryFull : '';
        const board = labelBoardOf(tier, secondary, c.dist,
          { viewportScale, shrink: downgraded ? 0.96 : 1 });
        // centreH 计入实体 z 相对 ego z（R8）：坡道/高架上
        // 目标板中心真实抬高，旧模型恒按 ego 地面算 el，
        // 高差目标矩形纵向错位。z 缺失/腐蚀已置 null，
        // 相对高差记 0（渲染走路高回退，同口径近似）。
        const relZ = (c.z !== null && egoZ !== null) ? c.z - egoZ : 0;
        const centreH = relZ + dimensionOr(c.height, 1.5, 6) + 0.72;
        for (let sideTier = -3; sideTier <= 3; sideTier++) {
          const sideM = sideTier * sideStep;
          if (Math.abs(sideM) > 4.6) continue;
          for (let liftTier = 0; liftTier <= 4; liftTier++) {
            const lift = liftTier * liftStep;
            if (lift > 4.2) continue;
            const cx = c.x + perpX * sideM;
            const cy = c.y + perpY * sideM;
            const rect = rectOf(cx, cy, centreH + lift, board);
            // 视口钳制：板缘不许出保守视口（900 小窗半 FOV
            // 约 0.62rad），贴边目标只许向内横移；侧后/正后
            // 目标矩形整体在视口外，试遍档位自然无解被丢弃。
            if (Math.abs(rect.az) + rect.halfW > 0.62) continue;
            let overlap = 0;
            for (const pr of placedRects) {
              overlap += labelRectOverlapArea(rect, pr);
              if (overlap > 0) break;
            }
            if (overlap > 0) continue; // 硬口径：压叠即不选此位
            let score = (Math.abs(sideM) / 3.5) ** 2 * 0.25
              + (lift / 3.5) ** 2 * 2.2
              + (downgraded ? (c.vulnerable ? 1.2 : 0.12) : 0);
            // 密帧侧向目标向外让位：行人/邻道车板向外移一档，
            // 给同车道排队板留中心列（R6 行人板被压的解法）。
            if (denseScene && Math.abs(baseRect.az) > 0.07
                && (sideTier === 0
                  || (sideTier > 0) !== (baseRect.az > 0))) {
              score += 0.35;
            }
            if (!chosen || score < chosen.score) {
              chosen = { score, tier, downgraded, secondary, board,
                sideTier, liftTier, lift,
                xOff: perpX * sideM, yOff: perpY * sideM,
                rect, overlapArea: 0, labelAz: rect.az };
            }
          }
        }
      }
      if (!chosen) continue; // 试遍档位仍压叠：丢低优先级，不糊团
    } else {
      // 无航向软避让（BEV/离线）：世界距拥挤抬高/横移，
      // 同点糊团丢低优先级（旧口径保留）。
      const distBoost = c.dist === null ? 1
        : Math.max(1, Math.min(2.6, (c.dist + 11) / 20));
      const sideStep = 1.1 * distBoost;
      const liftStep = 0.85 * Math.max(1, Math.min(2.0,
        c.dist === null ? 1 : (c.dist + 11) / 26));
      const crowd = crowdOf(c, cHalf);
      // elC 只随 liftTier 变（dist null 时角项恒关，值不被读）
      const elCs = [0, 1, 2, 3].map((lt) => (c.dist === null ? 0
        : Math.atan((lt * liftStep - 0.78) / (c.dist + 9))));
      let best = null;
      for (const sideTier of [0, 1, -1, 2, -2]) {
        for (let liftTier = 0; liftTier <= 3; liftTier++) {
          const xOff = perpX * sideTier * sideStep;
          const yOff = perpY * sideTier * sideStep;
          const lift = liftTier * liftStep;
          const pen = Math.abs(sideTier) * 0.02 + liftTier * 0.02;
          const cap = best ? best.score - pen : Infinity;
          const score = overlapScore(c, crowd, xOff, yOff,
            elCs[liftTier], sideTier * sideStep, cap) + pen;
          if (!best || score < best.score) {
            best = { score, xOff, yOff, lift, sideTier, liftTier };
          }
        }
      }
      if (best.score > 1.4 && neighbours >= 2
          && !(exempt && neighbours < MAX_CROWD_CLUSTER)) continue;
      if (worldNeighbours >= 2 && best.score > 0.30
          && !(exempt && worldNeighbours < MAX_CROWD_CLUSTER)) continue;
      const board = labelBoardOf(c.tier,
        c.tier === 'full' ? secondaryFull : '', c.dist,
        { viewportScale });
      chosen = { score: best.score, tier: c.tier, downgraded: false,
        secondary: c.tier === 'full' ? secondaryFull : '', board,
        sideTier: best.sideTier, liftTier: best.liftTier,
        lift: best.lift, xOff: best.xOff, yOff: best.yOff,
        rect: null, overlapArea: null, labelAz: null };
    }
    const entry = {
      ent: c.ent,
      kind: c.kind,
      x: c.x,
      y: c.y,
      z: c.z,
      height: c.height,
      dist: c.dist,
      tier: chosen.tier,
      // 板面尺寸单处口径（R7）：scaleFactor 不再密帧收缩压字，
      // 糊团靠矩形硬避让+降档/丢弃解决，次级守字号。
      scaleFactor: chosen.board.scaleFactor,
      boardWidthFactor: chosen.board.widthFactor,
      boardW: chosen.board.boardW,
      boardH: chosen.board.boardH,
      rect: chosen.rect,
      overlapArea: chosen.overlapArea,
      yLift: chosen.lift,
      xOffset: chosen.xOff,
      yOffset: chosen.yOff,
      sideTier: chosen.sideTier,
      liftTier: chosen.liftTier,
      overlapScore: chosen.score,
      azimuthRad: chosen.labelAz,
      vulnerable: c.vulnerable,
      downgraded: chosen.downgraded,
      speed: c.speed,
      frameSpeed: c.frameSpeed,
      secondary: chosen.secondary,
    };
    placed.push(entry);
    placedHalf.push(halfAngleOf(entry.dist, entry.tier, ''));
    if (entry.tier === 'full') fullPlaced++;
    if (chosen.rect) placedRects.push(chosen.rect);
    placedMeta.push({ x: c.x, y: c.y, dist: c.dist, tier: entry.tier,
      xOffset: chosen.xOff, yOffset: chosen.yOff, yLift: chosen.lift,
      halfW: placedHalf[placedHalf.length - 1] });
  }
  // 无航向密帧降档（旧口径）：尾随模型已在放置时降档/丢弃，
  // BEV 等无矩形模型场景同屏 >=7 张时低优先全量降紧凑。
  if (!chaseModel && placed.length >= 7) {
    let kept = 0;
    for (const e of placed) {
      if (e.tier !== 'full') continue;
      const keep = e.vulnerable || (e.dist !== null && e.dist <= 18)
        || kept < 4;
      if (keep) { kept++; continue; }
      e.tier = 'compact';
      e.secondary = '';
      e.downgraded = true;
      const board = labelBoardOf('compact', '', e.dist,
        { viewportScale, shrink: 0.96 });
      e.scaleFactor = board.scaleFactor;
      e.boardWidthFactor = board.widthFactor;
      e.boardW = board.boardW;
      e.boardH = board.boardH;
    }
  }
  return placed;
}
