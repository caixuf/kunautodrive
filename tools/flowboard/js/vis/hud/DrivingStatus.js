/**
 * DrivingStatus.js — 驾驶态势 HUD 的纯函数层（无 DOM、无 THREE，可单测）
 *
 * 把 monitor 透传的 metrics（scene / behavior / control_debug / planning_debug）
 * 归约成一个 HUD 视图模型。只做"可观测量的陈述"，不做控制决策。
 * 前车判定沿车头方向投影（与 safety_control 同一套几何），方向向量只走
 * Coord.forwardENU。
 *
 * 诚实口径（R2 全清单）：
 *  - 数值只接受真数字与非空数字串（numOrNull，与 freshness._num 同口径）；
 *    bool/空白串/数组/对象一律 null，绝不经 Number() 强转编造 0/1。
 *  - 查表一律 own-property：'constructor' 等原型链键不许渲染函数文本/假 ok。
 *  - 纯函数绝不抛错：畸形字段（非字符串 type、null 车位等）降级未知。
 *  - 不可算 ≠ 安全：ego 位姿/heading 缺失、TTC NaN → 「前车未知」idle，
 *    不许「前方畅通」；未知枚举/控制模式不许编造正常态。
 *  - R3：ODD violations 畸形 → ODD 未知不报域内绿；空实体面只有权威面
 *    （感知空/真值仅自车）才许报畅通且标源，非权威空面报前车未知；
 *    速度/方向/姿态/踏板/倒计时全有合理域，哨兵/1e9 不裸报不顶爆布局。
 */
import { forwardENU } from '../math/Coord.js';
import { formatDataAge } from '../../freshness.js';

/** 色调：HUD 用 CSS class `tone-<tone>` 上色 */
export const TONE = Object.freeze({
  OK: 'ok', INFO: 'info', WARN: 'warn', BAD: 'bad', IDLE: 'idle',
});

/** own-property 查表：原型链键（constructor/toString/__proto__）一律未命中。 */
export function own(map, key) {
  return (map && typeof key === 'string'
    && Object.prototype.hasOwnProperty.call(map, key)) ? map[key] : undefined;
}

/** 普通对象守卫：数组/字符串/数字冒充子对象时按空对象降级，不抛错。 */
export function asObj(v) {
  return (v && typeof v === 'object' && !Array.isArray(v)) ? v : {};
}

/** R17 label 可见性单处判读（模型 summarizeAlerts 与面板
 * _itemOf 共用，禁止两处漂移）：剥零宽/双向控制/变体选择符/
 * 软连字符/组合记号/控制字符与空白后仍有字符才算可见。
 * 纯不可见字符 label（\u200b/\u200c\u200d/\u2060/\x00\x01）
 * 与空/空白同罪：tone 降 unknown，不许假正常。 */
export function hasVisibleText(v) {
  if (typeof v !== 'string') return false;
  /* R19 字符类系统口径（逐类核）：剥 \s + White_Space 全集
   * （Zs/Zl/Zp 与制表等）、C 全类（Cc 控制/Cf 格式含零宽
   * 双向隔离/Cs 孤代理/Co 私用区无标准字形/Cn 未赋值含
   * U+2065）、M 全类（Mn/Mc/Me 组合记号单独无字形）、
   * Default_Ignorable_Code_Point 全集（韩文填充符 U+115F/
   * U+1160/U+3164/U+FFA0、变体选择符、标签字符等），及
   * 非 DI 的无字形占位 U+2800 盲文空白、U+FFFC 对象替换符。
   * U+FFFD 替换符有可见字形不剥。剥后非空才可见；模型
   * summarizeAlerts 与面板 _itemOf 共用此单处判读。 */
  return v.replace(
    /[\s\p{White_Space}\p{C}\p{M}\p{Default_Ignorable_Code_Point}\u2800\ufffc]/gu,
    '') !== '';
}

/**
 * 新鲜度五态 → HUD/HMI 共用呈现（F0-C3 口径，单处实现）：
 * live 绿 / stale 琥珀 / disconnected 红 / unknown 灰 / demo 紫。
 * 缺失/未知一律 unknown（证据不足不报绿），不默认 live。
 * crit 升级只在这里判：stale 且年龄 >30s → tone crit，全表面
 * （横幅/诊断芯片/HMI 横幅/3D 横幅）同严重度，不许一处红一处琥珀。
 * 限定语只在整条一处（dh-fresh / HMI 横幅首 chip + 标题 tag），
 * 不再逐芯片加「最后已知·」前缀噪声（prefix 恒空，保留字段兼容）。
 */
export function freshnessPresentation(freshness, hasData) {
  const state = typeof freshness === 'string' ? freshness
    : (freshness && typeof freshness === 'object' && typeof freshness.state === 'string'
      ? freshness.state : '');
  const ageRaw = freshness && typeof freshness === 'object' ? freshness.dataAgeSec : null;
  /* R16 可选数字串年龄同口径：numOrNull 收真数字+非空数字串
   * （'40' 与 40 同判 stale/crit），空白/bool/负值仍 null
   * 不编造——旧口径数字串年龄被丢弃，live+大年龄串裸报绿。 */
  const ageNum = numOrNull(ageRaw);
  const ageSec = (ageNum !== null && ageNum >= 0) ? ageNum : null;
  const ageText = formatDataAge(ageSec);
  /* R15 可选自洽守卫：声称 live 却带大年龄（>3.5s 冻结
   * 阈值）是自相矛盾输入，按 stale 判读不裸报实时绿；
   * 年龄缺失不编造，live 照旧。 */
  const effState = (state === 'live' && ageSec !== null && ageSec > 3.5)
    ? 'stale' : state;
  switch (effState) {
    case 'live':
      return { state: effState, label: '实时数据', shortLabel: '', diagLabel: '', tone: TONE.OK, prefix: '', ageText, ageSec, lastKnown: false };
    case 'stale': {
      const crit = ageSec !== null && ageSec > 30;
      /* R5 最后已知只在真有冻结值时说；无数据只报状态本身。 */
      if (hasData === false) {
        return { state: effState, label: '数据陈旧 · 暂无数据' + (ageText ? ' ' + ageText : ''),
          shortLabel: '数据陈旧' + (ageText ? ' · ' + ageText : ''),
          diagLabel: '数据陈旧' + (ageText ? ' ' + ageText : ''),
          tone: crit ? 'crit' : TONE.WARN, prefix: '', ageText, ageSec, lastKnown: false };
      }
      return { state: effState, label: '最后已知 · 数据陈旧' + (ageText ? ' ' + ageText : ''),
        shortLabel: '最后已知' + (ageText ? ' · ' + ageText : ''),
        diagLabel: '数据陈旧' + (ageText ? ' ' + ageText : ''),
        tone: crit ? 'crit' : TONE.WARN, prefix: '', ageText, ageSec, lastKnown: true };
    }
    case 'disconnected':
      /* R11 disconnected 与 stale 同口径：shortLabel（HUD 速度旁
       * dh-fresh + HMI 标题 tag）/diagLabel（HUD diag）必须带
       * 年龄，与横幅 label/诊断行五处同帧同年龄；旧口径只有
       * 横幅带年龄、HUD 两处裸「断连/连接断开」，冻结多久无从
       * 判断。无年龄证据时不编造。 */
      if (hasData === false) {
        return { state: effState, label: '连接断开 · 暂无数据' + (ageText ? ' ' + ageText : ''),
          shortLabel: '连接断开' + (ageText ? ' · ' + ageText : ''),
          diagLabel: '连接断开' + (ageText ? ' ' + ageText : ''),
          tone: 'crit', prefix: '', ageText, ageSec, lastKnown: false };
      }
      return { state: effState, label: '最后已知 · 连接断开' + (ageText ? ' ' + ageText : ''),
        shortLabel: '最后已知 · 连接断开' + (ageText ? ' ' + ageText : ''),
        diagLabel: '连接断开' + (ageText ? ' ' + ageText : ''),
        tone: 'crit', prefix: '', ageText, ageSec, lastKnown: true };
    case 'demo':
      return { state, label: '演示数据', shortLabel: '演示数据', diagLabel: '演示数据', tone: 'demo', prefix: '', ageText, ageSec, lastKnown: false };
    default:
      /* R5 unknown 尚无可信值：只标数据校验中，绝不冒充最后已知。 */
      return { state: 'unknown', label: '数据校验中', shortLabel: '数据校验中',
        diagLabel: '数据校验中',
        tone: 'unknown', prefix: '', ageText, ageSec, lastKnown: false };
  }
}

/**
 * 数值字段诚实读取（与 freshness._num 同口径）：只接受真数字与
 * 非空数字串；null/bool/空白串/数组/对象/非有限 → null。
 * Number(true)=1、Number('  ')=0、Number([5])=5 这类强转编造全拒。
 */
export function numOrNull(v) {
  if (typeof v === 'number') return Number.isFinite(v) ? v : null;
  if (typeof v === 'string' && v.trim() !== '') {
    const n = Number(v);
    return Number.isFinite(n) ? n : null;
  }
  return null;
}

/** 整数诚实读取：非整数/越界 → null（车道 index/count 等）。 */
export function intOrNull(v, min, max) {
  const n = numOrNull(v);
  if (n === null || !Number.isInteger(n)) return null;
  if (min !== undefined && n < min) return null;
  if (max !== undefined && n > max) return null;
  return n;
}

/** 合理域内的数值，域外（哨兵/畸形）→ null。 */
export function inRange(v, min, max) {
  const n = numOrNull(v);
  return (n !== null && n >= min && n <= max) ? n : null;
}

/**
 * TTC 文案单处格式化（HUD/HMI 共用）：
 * 无前车/不可算 → --；不接近（∞）→「不接近」不显 ∞；
 * 有限值封顶：>30s 显「>30 s」，不报 105.3s 式伪精度。
 */
export function formatTtc(ttc) {
  if (ttc === Infinity) return '不接近';
  const n = numOrNull(ttc);
  if (n === null || n < 0) return '--';
  if (n > 30) return '>30 s';
  return n.toFixed(1) + ' s';
}

/**
 * TTC 风险条填充比例：单色填充编码风险（越满越危险），不彩虹满格装安全。
 * 无前车/不可算 → 0；不接近 → 微量 8%；有限值 6s→0、0s→满。
 */
export function ttcRiskFrac(lead) {
  if (!lead) return 0;
  if (lead.ttc === Infinity) return 0.08;
  const n = numOrNull(lead.ttc);
  if (n === null || n < 0) return 0;
  return Math.max(0.08, Math.min(1, 1 - n / 6));
}

const BEHAVIOR_LABELS = {
  CRUISE:         ['巡航', TONE.OK],
  FOLLOW:         ['跟车', TONE.INFO],
  LEFT_CHANGE:    ['左变道', TONE.INFO],
  RIGHT_CHANGE:   ['右变道', TONE.INFO],
  OVERTAKE_LEFT:  ['左侧超车', TONE.INFO],
  OVERTAKE_RIGHT: ['右侧超车', TONE.INFO],
  U_TURN:         ['掉头', TONE.INFO],
  UTURN_TRIGGER:  ['准备掉头', TONE.INFO],
  YIELD:          ['让行', TONE.WARN],
  STOP:           ['停车', TONE.WARN],
  BLOCKED:        ['受阻', TONE.WARN],
  LOST_LEAD:      ['前车丢失', TONE.WARN],
  EMERGENCY:      ['紧急', TONE.BAD],
};

export function behaviorInfo(state) {
  const key = typeof state === 'string' ? state.trim().toUpperCase() : '';
  if (!key || key === 'NA' || key === 'NONE' || key === 'UNKNOWN') {
    return { key: '', label: '未决策', tone: TONE.IDLE };
  }
  const hit = own(BEHAVIOR_LABELS, key);
  /* 未知枚举不上屏原文（l3_tor 式英文码），明示未知、不借 info 蓝裸报。 */
  return hit ? { key, label: hit[0], tone: hit[1] }
    : { key, label: '行为未知', tone: TONE.IDLE };
}

/** 已知常规控制模式 token 白名单；白名单外不许编造「轨迹跟随」ok。 */
const CONTROL_NORMAL = {
  TRACK: '轨迹跟随', HOLD: '轨迹跟随', FOLLOW: '轨迹跟随',
  LANE_FOLLOW: '轨迹跟随', CRUISE: '巡航控制', NORMAL: '轨迹跟随',
  AUTO: '自动控制', ACTIVE: '自动控制', LATERAL: '横向控制',
  LONGITUDINAL: '纵向控制', PARK: '泊车控制', PARKING: '泊车控制',
  ACCEL: '加速', DECEL: '减速', COAST: '滑行', STOP: '停车保持',
};

/**
 * 控制模式（control/raw_cmd 的 mode 字符串，safety 会追加 "+SAFE" 等后缀）。
 * 按严重度取最高：MRM / DATA_TIMEOUT > SAFE / ROAD_GUARD / BRAKE > MANEUVER > 常规。
 * 未知 mode → 「控制模式未知」idle，不报 ok。
 */
export function controlModeInfo(mode, hazard, hazardMalformed) {
  const m = typeof mode === 'string' ? mode.trim().toUpperCase() : '';
  if (m.includes('MRM'))          return { label: 'MRM 最小风险', tone: TONE.BAD };
  if (m.includes('DATA_TIMEOUT')) return { label: '数据超时', tone: TONE.BAD };
  if (m.includes('SAFE'))         return { label: '安全介入', tone: TONE.WARN };
  if (m.includes('ROAD_GUARD'))   return { label: '路沿保护', tone: TONE.WARN };
  if (m.includes('BRAKE'))        return { label: '制动', tone: TONE.WARN };
  if (m.includes('MANEUVER'))     return { label: '机动执行', tone: TONE.INFO };
  if (hazardMalformed)            return { label: '告警数据畸形', tone: TONE.WARN };
  if (hazard)                     return { label: '危险告警', tone: TONE.WARN };
  if (!m || m === 'NONE')         return { label: '—', tone: TONE.IDLE };
  const tokens = m.split(/[+|/,\s]+/).filter(Boolean);
  if (tokens.length && tokens.every((t) => own(CONTROL_NORMAL, t))) {
    return { label: own(CONTROL_NORMAL, tokens[0]), tone: TONE.OK };
  }
  return { label: '控制模式未知', tone: TONE.IDLE };
}

/**
 * L3 TOR 接管态势解析。缺失/未知 state → 「L3 未知」（不编造关闭）；
 * 倒计时缺失 → null，标签不编造 0.0s。
 */
export function torInfo(tor) {
  const t = asObj(tor);
  if (!tor || typeof tor !== 'object' || Array.isArray(tor)) {
    return { state: '', label: 'L3 未知', tone: TONE.IDLE, countdown_s: null, reason: '', dms: null };
  }
  const state = typeof t.state === 'string' ? t.state.trim().toUpperCase() : '';
  const cd = inRange(t.countdown_s, 0, 600);
  const countdown_s = cd;
  const reason = typeof t.reason === 'string' ? t.reason : '';
  const dms = (t.dms && typeof t.dms === 'object' && !Array.isArray(t.dms)) ? t.dms : null;

  let label = 'L3 未知';
  let tone = TONE.IDLE;
  if (state === 'ACTIVE') { label = 'L3 激活'; tone = TONE.OK; }
  else if (state === 'TOR_REQUESTED') {
    label = countdown_s === null ? '接管请求'
      : '接管请求 (' + countdown_s.toFixed(1) + 's)';
    tone = TONE.BAD;
  }
  else if (state === 'DRIVER_TAKEOVER') { label = '驾驶员接管'; tone = TONE.INFO; }
  else if (state === 'MRM') { label = 'MRM 风险减速'; tone = TONE.BAD; }
  else if (state === 'READY') { label = 'L3 就绪'; tone = TONE.IDLE; }
  else if (state === 'OFF') { label = 'L3 关闭'; tone = TONE.IDLE; }

  return { state, label, tone, countdown_s, reason, dms };
}

/** ego 位姿是否可算前车：x/y/heading 全为诚实数值才算。 */
export function egoPoseKnown(ego) {
  const e = asObj(ego);
  return inRange(e.x, -1e6, 1e6) !== null && inRange(e.y, -1e6, 1e6) !== null
    && inRange(e.heading, -4 * Math.PI, 4 * Math.PI) !== null;
}

/** 速度合理域（m/s）：倒车下限 -15、前进上限 70（252km/h）；哨兵/1e9 → null。 */
export function speedOrNull(v) { return inRange(v, -15, 70); }

/* R12 速度多源统一判读（ego/前车同口径，单处实现）：
 * 来源 = 分量 vx/vy + 标量 speed（ego 另含 control_debug.speed
 * 第二标量源）。任一源 present-but-malformed、或多源互相矛盾，
 * 整组速度不可信：along 不可算、risk 前车未知、旗标+blocker，
 * 不许挑一个好源把坏源盖掉报安全跟随/全部正常。只有来源
 * 缺失（null/undefined）才回落其余来源（R11 口径保留）。
 * 域：分量 ±70、模长 ≤70、沿自车航向纵向 ego [-15,70]/
 * 前车 [-20,70]、横向（相对自身航向）|lat| ≤15m/s（54km/h
 * 纯侧滑已非道路车辆可达；横穿车自身航向横向仍小，不误杀，
 * 航向缺失时按 ego 航向判横向，侧向高速与同向默认矛盾）。
 * 标量 speed = 沿自身航向带符号纵向速度：双分量时与自身
 * 航向投影 alongOwn 比对（前车航向与 ego 不同时不拿 ego
 * 投影误比），航向未知时与模长比对（|speed| 不得超模长、
 * 模长不得超 hypot(speed, 横向上限)）。单分量时用投影
 * 区间（缺失分量受模长域约束）+ 模长下界 |已知分量| 与
 * 标量比对：已知分量已把纵向/横向/模长钉死到与标量矛盾
 * 或超域，即畸形；区间仍容得下标量才回落标量。
 * 容差 0.5m/s + 2%：容忍轮速/GPS 量化与轻微滑移，
 * 矛盾（标量 5 vs 投影 20/60、10 vs 12）必抓。 */
export const SPEED_MAG_MAX = 70;
export const SPEED_LAT_MAX = 15;
function _speedTol(a, b) {
  return 0.5 + 0.02 * Math.max(Math.abs(a), Math.abs(b));
}
export function assessSpeedSources(o) {
  const opts = asObj(o);
  const refHeading = inRange(opts.refHeading, -4 * Math.PI, 4 * Math.PI);
  const refH = refHeading === null ? 0 : refHeading;
  const heading = inRange(opts.heading, -4 * Math.PI, 4 * Math.PI);
  const headingKnown = heading !== null;
  const ownH = headingKnown ? heading : refH;
  const [rfx, rfy] = forwardENU(refH);
  const [ofx, ofy] = forwardENU(ownH);
  const alongMin = typeof opts.alongMin === 'number' ? opts.alongMin : -15;
  const scalarMin = typeof opts.scalarMin === 'number' ? opts.scalarMin : alongMin;
  let malformed = false;
  let scalarBad = false;
  /* 标量源：present-but-malformed（非数/bool/空白/数组/对象/
   * 超 [scalarMin,70]）即畸形；多标量源互相矛盾同罪。 */
  const scalarVals = [];
  for (const raw of (Array.isArray(opts.speeds) ? opts.speeds : [])) {
    if (!_present(raw)) continue;
    const v = inRange(raw, scalarMin, SPEED_MAG_MAX);
    if (v === null) { malformed = true; scalarBad = true; }
    else scalarVals.push(v);
  }
  for (let i = 1; i < scalarVals.length; i++) {
    if (Math.abs(scalarVals[i] - scalarVals[0])
        > _speedTol(scalarVals[i], scalarVals[0])) {
      malformed = true; scalarBad = true;
    }
  }
  const scalar = scalarVals.length ? scalarVals[0] : null;
  /* 分量源：present-but-malformed/超 ±70 即畸形，不回落。 */
  const vx = inRange(opts.vx, -SPEED_MAG_MAX, SPEED_MAG_MAX);
  const vy = inRange(opts.vy, -SPEED_MAG_MAX, SPEED_MAG_MAX);
  if ((_present(opts.vx) && vx === null)
      || (_present(opts.vy) && vy === null)) malformed = true;
  let along = null;
  let magnitude = null;
  if (vx !== null && vy !== null) {
    magnitude = Math.hypot(vx, vy);
    const alongRef = vx * rfx + vy * rfy;
    const alongOwn = vx * ofx + vy * ofy;
    const latOwn = -vx * ofy + vy * ofx;
    if (magnitude > SPEED_MAG_MAX + 1e-9) malformed = true;
    if (Math.abs(latOwn) > SPEED_LAT_MAX + 1e-9) malformed = true;
    if (alongRef < alongMin - 1e-9 || alongRef > SPEED_MAG_MAX + 1e-9) {
      malformed = true;
    }
    if (headingKnown && (alongOwn < scalarMin - 1e-9
        || alongOwn > SPEED_MAG_MAX + 1e-9)) malformed = true;
    if (scalar !== null) {
      if (headingKnown) {
        if (Math.abs(scalar - alongOwn) > _speedTol(scalar, alongOwn)) {
          malformed = true; scalarBad = true;
        }
      } else if (Math.abs(scalar) > magnitude + _speedTol(scalar, magnitude)
          || magnitude > Math.hypot(scalar, SPEED_LAT_MAX)
            + _speedTol(scalar, magnitude)) {
        malformed = true; scalarBad = true;
      }
      /* 模长/横向超域时标量与分量组已矛盾（模长远超标量+
       * 横向上限可解释范围），标量读数一并撤下不裸报。 */
      if (magnitude > Math.hypot(scalar, SPEED_LAT_MAX)
          + _speedTol(scalar, magnitude)) scalarBad = true;
    }
    along = malformed ? null : alongRef;
  } else if (vx !== null || vy !== null) {
    /* 单分量：缺失分量受模长域约束，纵向/横向投影为区间；
     * 区间整体超域、或标量落在区间外、或模长下界超标量+
     * 横向上限可解释范围，即多源矛盾。区间容得下才回落。 */
    const knownX = vx !== null;
    const v = knownX ? vx : vy;
    magnitude = Math.abs(v);
    const missBound = Math.sqrt(Math.max(0,
      SPEED_MAG_MAX * SPEED_MAG_MAX - v * v));
    const interval = (partial, missCoeff) => {
      const r = Math.abs(missCoeff) * missBound;
      return [partial - r, partial + r];
    };
    const ownIv = interval(v * (knownX ? ofx : ofy), knownX ? ofy : ofx);
    const refIv = interval(v * (knownX ? rfx : rfy), knownX ? rfy : rfx);
    const latIv = interval(v * (knownX ? -ofy : ofx), knownX ? ofx : -ofy);
    if (refIv[1] < alongMin - 1e-9 || refIv[0] > SPEED_MAG_MAX + 1e-9) {
      malformed = true;
    }
    if (ownIv[1] < scalarMin - 1e-9 || ownIv[0] > SPEED_MAG_MAX + 1e-9) {
      malformed = true;
    }
    if (latIv[0] > SPEED_LAT_MAX + 1e-9
        || latIv[1] < -SPEED_LAT_MAX - 1e-9) malformed = true;
    if (scalar !== null) {
      if (scalar < ownIv[0] - _speedTol(scalar, ownIv[0])
          || scalar > ownIv[1] + _speedTol(scalar, ownIv[1])) {
        malformed = true; scalarBad = true;
      }
      if (magnitude > Math.hypot(scalar, SPEED_LAT_MAX)
          + _speedTol(scalar, magnitude)) {
        malformed = true; scalarBad = true;
      }
    }
    /* R13 单分量联合可行区间：上面逐区间判读只证明每个投影
     * 各自存在某个缺失分量 t 能满足，t 却是同一个未知数——
     * 斜航向时标量把 own 钉死即同时钉死 t 与 lat（如 heading
     * 45°、vx=0、vy 缺失、标量 20 ⇒ vy=28.3、lat=20>15），
     * 逐区间全过、联合交集为空，旧口径回落标量报安全跟随。
     * 把全部约束写成 t 的区间求交集：模长域、own 纵向域、
     * lat 横向域、ref 纵向域、每个标量源对 own 的钉死区间
     * （多标量逐个交，不只查首源）、标量+横向上限对模长的
     * 上界；|标量|≤模长下界是 t 的并集约束（|t|≥need），
     * 交集须与并集相交。交集为空即多源矛盾 malformed，
     * 有标量参与时标量读数一并撤下。 */
    {
      let lo = -missBound, hi = missBound;
      const constrain = (partial, coeff, cLo, cHi) => {
        /* partial + coeff·t ∈ [cLo, cHi] → t 区间与 [lo,hi] 求交 */
        if (Math.abs(coeff) < 1e-12) {
          if (partial < cLo - 1e-9 || partial > cHi + 1e-9) {
            lo = 1; hi = -1;
          }
          return;
        }
        let a = (cLo - partial) / coeff;
        let b = (cHi - partial) / coeff;
        if (a > b) [a, b] = [b, a];
        if (a > lo) lo = a;
        if (b < hi) hi = b;
      };
      const ownP = v * (knownX ? ofx : ofy);
      const ownC = knownX ? ofy : ofx;
      const latP = v * (knownX ? -ofy : ofx);
      const latC = knownX ? ofx : -ofy;
      const refP = v * (knownX ? rfx : rfy);
      const refC = knownX ? rfy : rfx;
      constrain(ownP, ownC, scalarMin, SPEED_MAG_MAX);
      constrain(latP, latC, -SPEED_LAT_MAX, SPEED_LAT_MAX);
      constrain(refP, refC, alongMin, SPEED_MAG_MAX);
      let needAbs = 0;
      for (const s of scalarVals) {
        const tol = _speedTol(s, s);
        constrain(ownP, ownC, s - tol, s + tol);
        const cap = Math.hypot(s, SPEED_LAT_MAX) + tol;
        if (cap < magnitude - 1e-9) { lo = 1; hi = -1; }
        else {
          const tCap = Math.sqrt(Math.max(0, cap * cap - v * v));
          if (-tCap > lo) lo = -tCap;
          if (tCap < hi) hi = tCap;
        }
        const need = Math.abs(s) - tol;
        if (need > magnitude) {
          needAbs = Math.max(needAbs,
            Math.sqrt(need * need - v * v));
        }
      }
      const jointEmpty = lo > hi + 1e-9
        || (needAbs > 0 && lo > -needAbs + 1e-9 && hi < needAbs - 1e-9);
      if (jointEmpty) {
        malformed = true;
        if (scalarVals.length) scalarBad = true;
      }
    }
    if (!malformed && scalar !== null) {
      along = opts.fallback === 'cos'
        ? (headingKnown ? scalar * (ofx * rfx + ofy * rfy) : null)
        : scalar;
    }
  } else if (!malformed && scalar !== null) {
    /* 分量全缺失才回落标量（前车须航向已知才投影）。 */
    along = opts.fallback === 'cos'
      ? (headingKnown ? scalar * (ofx * rfx + ofy * rfy) : null)
      : scalar;
  }
  return { malformed, scalarBad, along, scalar, magnitude };
}

/* R7 entity type 大小写/分隔符归一：后端 'Ego'/'EGO'/' ego ' 与
 * 'ego' 同义，'Traffic_Light'/'TL'/'traffic-light' 与 'tl' 同义。
 * 旧口径严格 ==='ego' 时 Ego 条目被当普通障碍：语义空感知面不
 * 走真值兜底、甚至把自车当本车道前车。归一后全表面同口径。 */
export function entityTypeNorm(ent) {
  const t = ent && typeof ent === 'object' ? ent.type : null;
  return typeof t === 'string' ? t.trim().toLowerCase() : '';
}
export function isEgoEntity(ent) { return entityTypeNorm(ent) === 'ego'; }
export function isTlEntity(ent) {
  /* R8 signal 同义词：signal/traffic_signal/stop_light 与 tl 同义，
   * 双源合并时不许因叫法不同丢灯借绿。 */
  const t = entityTypeNorm(ent).replace(/[-_\s]+/g, '');
  return t === 'tl' || t === 'trafficlight' || t === 'signallight'
    || t === 'signal' || t === 'trafficsignal' || t === 'stoplight';
}

/* R8 尺寸口径：width 合理域 [0.2, 8]m（行人~宽体货车），缺失
 * 默认 1.9m（乘用车宽，明示口径：默认不是畸形）；present-but-
 * malformed（'x'/负值/超域/bool）与 length 同罪，不许默认兜底。 */
export const WIDTH_MIN = 0.2;
export const WIDTH_MAX = 8;
export const WIDTH_DEFAULT = 1.9;
export function widthOrNull(v) { return inRange(v, WIDTH_MIN, WIDTH_MAX); }
export function widthMalformed(v) {
  return v !== undefined && v !== null && widthOrNull(v) === null;
}

/** ego 位姿字段严格数值：字符串坐标不收（数据契约是数值，
 * 字符串说明上游序列化已坏，强转会把坏数据洗成正常位姿）。 */
function strictNum(v) {
  return typeof v === 'number' && Number.isFinite(v) ? v : NaN;
}

/**
 * R8 ego 位姿实体判定（不看 type）：坐标与 scene.ego 距离 ≤1.0m
 * 且 heading 在场时与 ego 航向差 ≤0.1rad（畸形 heading 不算位姿
 * 一致）。type='self'/'ego\u200b'/缺失/未知只要位姿就是自车，
 * 语义上就是自车条目；反之 type='ego' 但位姿在前方 30m 不是
 * 位姿实体（surfaceValid 另行整面非权威，不许过滤报畅通）。
 */
export function isEgoPoseEntity(ent, ego) {
  if (!ent || typeof ent !== 'object' || Array.isArray(ent)) return false;
  if (!ego || typeof ego !== 'object' || Array.isArray(ego)) return false;
  const exx = inRange(ent.x, -1e6, 1e6), eyy = inRange(ent.y, -1e6, 1e6);
  const gx = inRange(ego.x, -1e6, 1e6), gy = inRange(ego.y, -1e6, 1e6);
  if (exx === null || eyy === null || gx === null || gy === null) return false;
  if (Math.hypot(exx - gx, eyy - gy) > 1.0) return false;
  if (_present(ent.heading)) {
    const eh = inRange(ent.heading, -4 * Math.PI, 4 * Math.PI);
    const gh = inRange(ego.heading, -4 * Math.PI, 4 * Math.PI);
    if (eh === null || gh === null) return false;
    let d = Math.abs(eh - gh) % (2 * Math.PI);
    if (d > Math.PI) d = 2 * Math.PI - d;
    if (d > 0.1) return false;
  }
  return true;
}

/* R9 长车阈值：普通乘用车长 ≤~5.5m，货车/大巴 ≥7m；6.5m 为界。
 * heading 缺失/畸形的长车足迹投影不可算（横穿时车长整段横在
 * 自车道上），潜在侵入必须判未知；普通车 heading 缺失按同向
 * 默认（明示口径，与 width/length 缺失默认同族，真链实体带
 * heading 时走精确投影），present-malformed 则不默认、判未知。 */
export const LONG_VEHICLE_M = 6.5;
export const LENGTH_MAX = 30;

/**
 * 本车道前车：沿车头方向投影，横向判定取严（安全侧取大阈值）——
 * |lat| < max(半车道宽, ego 横向半幅 + 前车横向半幅) 的最近者。
 * R9 足迹投影：前车航向差 Δ 时横向半幅 = |sinΔ|·L/2+|cosΔ|·W/2、
 * 纵向半幅 = |cosΔ|·L/2+|sinΔ|·W/2（矩形足迹在 ego 轴上的投影）。
 * 只看 width 时横穿长车（Δ=90°、L=12）中心在邻道 lat 4m 也被
 * 判邻道不算前车、报畅通——车身实际整段侵入自车道；斜行同理。
 * 纵向 gap = ahead − ego 纵向半幅 − 前车纵向半幅，横穿车纵向
 * 半幅是 W/2 不是 L/2，旧口径把净距低估 (L−W)/2。
 * width 缺失默认 1.9m、length 缺失默认 4.6m（明示口径）；
 * width/length/heading present-malformed 或长车 heading 缺失时
 * 投影不可算：潜在候选（|lat| 小于最大可能投影阈值，最大投影
 * 半幅 = hypot(L,W)/2）以 lead 在场但 gap/ttc null 报前车未知，
 * 不许默认尺寸/航向报畅通；远到最大投影也不侵入者不误报。
 * ego 位姿/heading 缺失或非有限 → null（调用方据 egoPoseKnown 报未知，
 * 不许当「无前车=畅通」）。速度不可算时 closing/ttc 为 null（未知），
 * 不编造 0 速度算出假 TTC。
 *
 * @returns {null | {id, type, gap, closing, ttc, leadSpeed}}
 */
export function findLeadVehicle(ego, entities, opts = {}) {
  const e0 = asObj(ego);
  if (!ego || typeof ego !== 'object' || !Array.isArray(entities)) return null;
  const ex = inRange(e0.x, -1e6, 1e6), ey = inRange(e0.y, -1e6, 1e6);
  const heading = inRange(e0.heading, -4 * Math.PI, 4 * Math.PI);
  if (ex === null || ey === null || heading === null) return null;
  const [fx, fy] = forwardENU(heading);
  const o = asObj(opts);
  const laneWidth = inRange(o.laneWidth, 1, 12);
  const halfLane = (laneWidth === null ? 3.5 : laneWidth) / 2;
  const horizonRaw = inRange(o.horizon, 1, 2000);
  const horizon = horizonRaw === null ? 150 : horizonRaw;
  const egoLen = inRange(e0.length, 0.5, 30);
  /* R7 ego length present-but-malformed：默认 4.6 会高估间隙
   * （真车更长时净距被夸大），间隙不可算，不许默认兜底。 */
  const egoLenMalformed = e0.length !== undefined && e0.length !== null
    && egoLen === null;
  const egoHalfLen = (egoLen === null ? 4.6 : egoLen) / 2;
  const egoWidth = widthOrNull(e0.width);
  const egoWidthMalformed = widthMalformed(e0.width);
  const egoW = egoWidth === null ? WIDTH_DEFAULT : egoWidth;
  /* R12 ego 速度多源统一判读（assessSpeedSources）：分量/
   * 标量任一 present-malformed 或互相矛盾（单分量投影区间/
   * 模长下界 vs 标量、双分量模长/横向超域、标量 vs 沿航向
   * 投影）→ egoSpeed 不可算、risk 前车未知，不挑好源盖坏源；
   * 只有来源缺失才回落。opts.egoSpeeds 为第二标量源
   * （control_debug.speed，compute 层传入）。 */
  const egoAssess = assessSpeedSources({
    vx: e0.vx, vy: e0.vy,
    speeds: [e0.speed, ...(Array.isArray(o.egoSpeeds) ? o.egoSpeeds : [])],
    heading, refHeading: heading, alongMin: -15, scalarMin: -15 });
  const egoSpeedMalformed = egoAssess.malformed;
  const egoSpeed = egoAssess.along;

  let best = null;
  /* R10 风险聚合最差严重度胜出：候选逐个算风险等级再聚合，
   * danger > caution > unknown > safe，同级才比足迹净距。
   * 旧口径只按潜在净距选一辆：近处航向/尺寸未知候选（潜在
   * 净距小）会把更远但已确认的碰撞风险/注意前车顶成
   * 「前车未知」，已确认的危险被未知降级。unknown 仍压
   * safe（不报畅通/安全跟随），只是不许压 danger/caution。
   * 未知候选在场信息另行聚合导出（*Present），胜出者是
   * danger/caution 时 HMI 横幅仍明示另有未知，不静默吞掉。 */
  const RISK_RANK = { danger: 4, caution: 3, unknown: 2, safe: 1, none: 0 };
  const agg = { unknownPresent: false, headingUnknownPresent: false,
    lengthMalformedPresent: false, widthMalformedPresent: false,
    speedMalformedPresent: false };
  for (const ent of entities) {
    const e = asObj(ent);
    /* R8 跳过自车条目看位姿不看 type：位姿实体（self/零宽字符
     * ego/未知 type）不当前车；type=ego 但位姿在前方的不在此
     * 过滤（compute 层 surfaceValid 整面非权威兜底）。 */
    if (!ent || typeof ent !== 'object' || ent === ego
        || isEgoEntity(ent) || isEgoPoseEntity(ent, ego)) continue;
    const exx = inRange(e.x, -1e6, 1e6), eyy = inRange(e.y, -1e6, 1e6);
    if (exx === null || eyy === null) continue;
    const dx = exx - ex, dy = eyy - ey;
    const ahead = dx * fx + dy * fy;
    const lat = -dx * fy + dy * fx;
    const entWidth = widthOrNull(e.width);
    const entWidthMalformed = widthMalformed(e.width);
    const entW = entWidth === null ? WIDTH_DEFAULT : entWidth;
    const eLen = inRange(e.length, 0.5, LENGTH_MAX);
    /* R7 前车 length present-but-malformed（'x'/负值/超域/bool）：
     * 默认 4.6 高估净距（货车真长 12m 时夸大 ~3.7m），lead 在场
     * 但 gap/ttc 不可算 → 风险未知，不许拿默认长度报安全跟随。
     * length 缺失仍走默认（无此面，非畸形）。 */
    const lenMalformed = e.length !== undefined && e.length !== null
      && eLen === null;
    const entL = eLen === null ? 4.6 : eLen;
    /* R9 足迹投影：航向差 Δ 决定横/纵半幅。尺寸畸形时真尺寸
     * 可能达上限，潜在投影按上限算候选不漏；heading 畸形、或
     * 长车 heading 缺失时 Δ 不可算，最大投影半幅 hypot(L,W)/2
     * （Δ 取遍时投影半幅的极大值）作潜在侵入阈值，gap 不可算。 */
    const entHeading = inRange(e.heading, -4 * Math.PI, 4 * Math.PI);
    const headingMalformed = _present(e.heading) && entHeading === null;
    const longVehicle = entL >= LONG_VEHICLE_M || lenMalformed;
    const headingUnknown = headingMalformed
      || (!_present(e.heading) && longVehicle);
    const potL = lenMalformed ? LENGTH_MAX : entL;
    const potW = entWidthMalformed ? WIDTH_MAX : entW;
    let latHalf, longHalf;
    if (headingUnknown) {
      latHalf = Math.hypot(potL, potW) / 2;
      longHalf = latHalf;
    } else {
      const d = entHeading === null ? 0 : entHeading - heading;
      const [cdRaw, sdRaw] = forwardENU(d);
      const sd = Math.abs(sdRaw), cd = Math.abs(cdRaw);
      latHalf = sd * potL / 2 + cd * potW / 2;
      longHalf = cd * potL / 2 + sd * potW / 2;
    }
    /* 横向阈值取严：半车道与足迹区间重叠取大者。ego width
     * 畸形时 ego 横向半幅按 WIDTH_MAX/2 潜在算。远到最大
     * 投影也不侵入者不误报未知。 */
    const egoLatHalf = (egoWidthMalformed ? WIDTH_MAX : egoW) / 2;
    const latThresh = Math.max(halfLane, egoLatHalf + latHalf);
    if (ahead <= 0 || ahead > horizon || Math.abs(lat) >= latThresh) continue;
    const widthBad = entWidthMalformed || egoWidthMalformed;
    /* 足迹净距（潜在净距）：横穿/斜行长车中心更远但足迹更近
     * 时不被同向小车掩盖；R10 起净距只作同严重度级内的
     * tie-break，跨级由风险等级决定（见上方聚合口径）。 */
    const gapSort = Math.max(0, ahead - egoHalfLen - longHalf);
    /* width/length/heading 畸形或长车航向未知同口径：lead
     * 在场但 gap/ttc 不可算（投影/重叠未知），风险前车未知。 */
    const gap = (lenMalformed || egoLenMalformed || widthBad
      || headingUnknown) ? null : gapSort;
    /* R12 前车速度多源同口径：分量/标量任一 present-
     * malformed 或互相矛盾（单分量区间/模长下界 vs 标量、
     * 双分量模长/横向超域、标量 vs 自身航向投影）→ along
     * 不可算，不回落 speed+heading 借绿；来源缺失才回落。
     * 前车标量域 [-20,70] 与沿 ego 投影域同口径。 */
    const leadAssess = assessSpeedSources({
      vx: e.vx, vy: e.vy, speeds: [e.speed],
      heading: entHeading, refHeading: heading,
      alongMin: -20, scalarMin: -20, fallback: 'cos' });
    const along = leadAssess.along;
    const leadSpeedMalformed = leadAssess.malformed;
    const closing = (egoSpeed !== null && along !== null) ? egoSpeed - along : null;
    const cand = {
      id: e.id, type: typeof e.type === 'string' && e.type ? e.type : 'obstacle',
      gap, closing, leadSpeed: along, _gapSort: gapSort,
      lengthMalformed: lenMalformed || egoLenMalformed,
      widthMalformed: widthBad,
      egoWidthMalformed, entityWidthMalformed: entWidthMalformed,
      headingMalformed, headingUnknown,
      speedMalformed: leadSpeedMalformed, egoSpeedMalformed,
      latHalf, longHalf,
      ttc: (gap === null || closing === null) ? null
        : (closing > 0.1 ? gap / closing : Infinity),
    };
    cand.riskLevel = ttcRisk(cand).level;
    if (cand.riskLevel === 'unknown') agg.unknownPresent = true;
    if (headingUnknown) agg.headingUnknownPresent = true;
    if (cand.lengthMalformed) agg.lengthMalformedPresent = true;
    if (entWidthMalformed) agg.widthMalformedPresent = true;
    if (leadSpeedMalformed) agg.speedMalformedPresent = true;
    if (!best
        || RISK_RANK[cand.riskLevel] > RISK_RANK[best.riskLevel]
        || (RISK_RANK[cand.riskLevel] === RISK_RANK[best.riskLevel]
          && gapSort < best._gapSort)) {
      best = cand;
    }
  }
  if (best) {
    delete best._gapSort;
    Object.assign(best, agg);
  }
  return best;
}

/**
 * TTC 风险分级：<1.5s 危险，<3s 注意；净距 <2m 且仍在接近也算危险。
 * lead 为 null 只在调用方已确认「可算且本车道无前车」时才是畅通；
 * lead 存在但 ttc/gap/closing 不可算（NaN/null）→ 前车未知 idle，
 * 与不可算同口径，绝不落 safe/ok。
 */
export function ttcRisk(lead) {
  if (!lead) return { level: 'none', label: '前方畅通', tone: TONE.OK };
  const gap = numOrNull(lead.gap);
  const closing = numOrNull(lead.closing);
  const ttc = lead.ttc === Infinity ? Infinity : numOrNull(lead.ttc);
  if (gap === null || gap < 0 || ttc === null || (ttc !== Infinity && ttc < 0)) {
    return { level: 'unknown', label: '前车未知', tone: TONE.IDLE };
  }
  if (ttc < 1.5 || (gap < 2 && closing !== null && closing > 0)) {
    return { level: 'danger', label: '碰撞风险', tone: TONE.BAD };
  }
  if (ttc < 3.0) return { level: 'caution', label: '注意前车', tone: TONE.WARN };
  return { level: 'safe', label: '安全跟随', tone: TONE.OK };
}

const WEATHER_LABELS = {
  clear: ['晴', TONE.OK], cloudy: ['多云', TONE.OK], overcast: ['阴', TONE.OK],
  rain: ['雨', TONE.WARN], snow: ['雪', TONE.BAD], storm: ['雷暴', TONE.BAD],
  fog: ['雾', TONE.BAD], sandstorm: ['沙尘', TONE.BAD],
};
const LIGHTING_LABELS = {
  dawn: ['拂晓', TONE.OK], morning: ['清晨', TONE.OK], noon: ['正午', TONE.OK],
  day: ['白天', TONE.OK], afternoon: ['午后', TONE.OK],
  dusk: ['黄昏', TONE.WARN], night: ['夜间', TONE.WARN],
};

const ODD_VIOLATION_LABELS = {
  visibility: '能见度超限',
  loc_diverged: '定位发散',
  loc_untrustworthy: '定位不可信',
  loc_stale: '定位超时',
  route_stale: '路线超时',
  degraded: '系统降级',
  weather: '天气超限',
};

function _envItem(map, raw) {
  if (typeof raw !== 'string') return null;
  const hit = own(map, raw.trim().toLowerCase());
  return hit ? { label: hit[0], tone: hit[1] } : null;
}

function _visItem(raw) {
  /* 能见度合理域 0–20000m；负值/天文数字是哨兵或畸形，按未知省略。 */
  const vis = inRange(raw, 0, 20000);
  if (vis === null) return null;
  const tone = vis < 150 ? TONE.BAD : (vis < 400 ? TONE.WARN : TONE.OK);
  const txt = vis >= 1000 ? (vis / 1000).toFixed(1) + 'km' : Math.round(vis) + 'm';
  return { label: '能见度 ' + txt, tone };
}

/* R5 明细 present-but-malformed 判定：字段在场（非 null/undefined）
 * 但值不可信（能见度非数/负/超域、天气/光照未知枚举如 hail）→
 * 明细畸形，绝不静默省略后报域内绿。缺失不算畸形。 */
function _present(v) { return v !== undefined && v !== null; }
function _detailMalformed(map, raw) {
  return _present(raw) && _envItem(map, raw) === null;
}
function _visMalformed(raw) {
  return _present(raw) && inRange(raw, 0, 20000) === null;
}

/* 推断口径降一档色阶：ok→idle、warn→idle、bad→warn，
 * 不与权威 ODD 同色同级冒充已确认结论。 */
function _downgrade(item) {
  return { label: item.label, tone: item.tone === TONE.BAD ? TONE.WARN : TONE.IDLE };
}

/**
 * ODD 环境提示：优先权威 oddMetric（metrics.odd）；无权威时 scene 推断
 * 必须明示「推断」且降色阶，不与权威同级。原型链键不命中。
 */
export function oddInfo(scene, oddMetric) {
  const s = asObj(scene);
  const om = asObj(oddMetric);
  if (oddMetric && typeof oddMetric === 'object' && !Array.isArray(oddMetric)
      && Object.keys(om).length > 0) {
    const items = [];
    /* H1：violations 畸形（非数组 / 含非字符串或空串，如 [123]）→
     * ODD 未知，绝不因 in_odd=true 报域内绿；in_odd=false 时仍报超出
     * （不降告警），但明细明示数据畸形。
     * R5：明细 present-but-malformed 同口径——能见度坏值/负值、
     * 天气未知枚举（hail）、光照未知枚举、odd.weather 畸形压住
     * scene 明细时，一律 ODD 畸形/未知 + 明细降色 + 阻断全部正常，
     * 不许省略坏明细后拿其余好明细报域内。 */
    const violMalformed = ('violations' in om) && (!Array.isArray(om.violations)
      || om.violations.some((v) => !hasVisibleText(v)));
    /* R16 可选去重：重复 violation 明细只出一 chip（与
     * HmiModel 共N项违规计数去重同口径）。 */
    /* R17 可选 trim 去重：' loc ' 与 'loc' 同一项，查表用
     * trim 后键（与 HmiModel 共N项违规同口径）。 */
    const viols = Array.isArray(om.violations)
      ? [...new Set(om.violations
        .filter((v) => hasVisibleText(v)).map((v) => v.trim()))] : [];
    for (const v of viols) {
      items.push({ label: own(ODD_VIOLATION_LABELS, v) || 'ODD 违规', tone: TONE.BAD });
    }
    const malformedFields = [];
    if (violMalformed) malformedFields.push('违规列表');
    /* R6 ODD 双源取更严：odd 与 scene 两源明细都查，任一源坏明细
     * （畸形或 bad）不许被另一源良好明细压住；odd.lighting 同查
     * （旧口径只看 scene.lighting，odd 侧光照畸形静默漏报）。 */
    const toneRank = { bad: 0, warn: 1, idle: 2, ok: 3 };
    const worstItem = (list) => list.filter(Boolean)
      .sort((a, b) => toneRank[a.tone] - toneRank[b.tone])[0] || null;
    if (_visMalformed(om.visibility_m) || _visMalformed(s.visibility_m)) {
      malformedFields.push('能见度');
    }
    if (_detailMalformed(WEATHER_LABELS, om.weather)
        || _detailMalformed(WEATHER_LABELS, s.weather)) malformedFields.push('天气');
    if (_detailMalformed(LIGHTING_LABELS, om.lighting)
        || _detailMalformed(LIGHTING_LABELS, s.lighting)) malformedFields.push('光照');
    if (_present(om.in_odd) && typeof om.in_odd !== 'boolean') malformedFields.push('in_odd');
    if (_present(om.loc_diverged) && typeof om.loc_diverged !== 'boolean') {
      malformedFields.push('loc_diverged');
    }
    const detailMalformed = malformedFields.length > 0;
    if (detailMalformed) {
      items.push({ label: 'ODD 明细畸形·' + malformedFields.join('/'), tone: TONE.WARN });
    }
    /* R6 loc 矛盾：loc_diverged=true 是 bad 明细，in_odd=true 时
     * 走下方矛盾分支降 warn，HUD ODD 主 chip 不许报域内绿。 */
    if (om.loc_diverged === true
        && !items.some((it) => it.label === '定位发散')) {
      items.push({ label: '定位发散', tone: TONE.BAD });
    }
    const vis = worstItem([_visItem(om.visibility_m), _visItem(s.visibility_m)]);
    if (vis) items.push(vis);
    const w = worstItem([_envItem(WEATHER_LABELS, om.weather),
      _envItem(WEATHER_LABELS, s.weather)]);
    if (w && !viols.includes('weather')) items.push(w);
    const l = worstItem([_envItem(LIGHTING_LABELS, om.lighting),
      _envItem(LIGHTING_LABELS, s.lighting)]);
    if (l) items.push(l);
    const downgradeOk = (list) => list.map((it) =>
      (it.tone === TONE.OK ? { label: it.label, tone: TONE.IDLE } : it));

    if (viols.length > 0 || om.in_odd === false) {
      return { items: downgradeOk(items), tone: TONE.BAD, label: '超出 ODD',
        source: 'authoritative', inferred: false,
        malformed: detailMalformed, malformedFields };
    }
    /* R4：明细已有 bad（能见度<150/雾雪雷暴等）而标题结论不是超出
     * （in_odd=true 或缺失）= 自相矛盾：标题降 warn 明示矛盾，
     * 明细 ok 绿一并降 idle，绝不绿标题压红明细。 */
    if (items.some((it) => it.tone === TONE.BAD)) {
      return {
        items: downgradeOk(items),
        tone: TONE.WARN,
        label: detailMalformed ? 'ODD 矛盾·数据畸形' : 'ODD 矛盾·明细异常',
        source: 'authoritative', inferred: false,
        malformed: detailMalformed, malformedFields, contradiction: true,
      };
    }
    if (detailMalformed) {
      return {
        items: downgradeOk(items),
        tone: TONE.IDLE, label: 'ODD 未知', source: 'authoritative',
        inferred: false, malformed: true, malformedFields,
      };
    }
    if (om.in_odd === true) {
      return { items, tone: TONE.OK, label: 'ODD 域内', source: 'authoritative', inferred: false, malformedFields };
    }
    /* in_odd 缺失：结论未知，明细 ok 绿一并降 idle，不裸报好环境。 */
    return {
      items: downgradeOk(items),
      tone: TONE.IDLE, label: 'ODD 未知', source: 'authoritative', inferred: false, malformedFields,
    };
  }

  const raw = [];
  const inferredMalformed = [];
  if (_detailMalformed(WEATHER_LABELS, s.weather)) inferredMalformed.push('天气');
  if (_detailMalformed(LIGHTING_LABELS, s.lighting)) inferredMalformed.push('光照');
  if (_visMalformed(s.visibility_m)) inferredMalformed.push('能见度');
  const w = _envItem(WEATHER_LABELS, s.weather);
  if (w) raw.push(w);
  const l = _envItem(LIGHTING_LABELS, s.lighting);
  if (l) raw.push(l);
  const vis = _visItem(s.visibility_m);
  if (vis) raw.push(vis);
  if (inferredMalformed.length > 0) {
    return {
      items: [...raw.map(_downgrade),
        { label: 'ODD 明细畸形·' + inferredMalformed.join('/'), tone: TONE.WARN }],
      tone: TONE.IDLE, label: 'ODD 未知', source: 'unknown', inferred: true,
      malformed: true, malformedFields: inferredMalformed,
    };
  }
  if (raw.length === 0) {
    return { items: [], tone: TONE.IDLE, label: 'ODD 未知', source: 'unknown', inferred: true };
  }
  const items = raw.map(_downgrade);
  const worstBad = raw.some((it) => it.tone === TONE.BAD);
  const worstWarn = raw.some((it) => it.tone === TONE.WARN);
  if (worstBad) return { items, tone: TONE.WARN, label: 'ODD 推断·疑似超出', source: 'inferred', inferred: true };
  if (worstWarn) return { items, tone: TONE.IDLE, label: 'ODD 推断·边缘', source: 'inferred', inferred: true };
  return { items, tone: TONE.IDLE, label: 'ODD 推断·域内', source: 'inferred', inferred: true };
}

const L3_EVENT_LABELS = {
  l3_tor: ['接管请求', TONE.WARN],
  tor: ['接管请求', TONE.WARN],
  l3_mrm: ['MRM 减速', TONE.BAD],
  mrm: ['MRM 减速', TONE.BAD],
  l3_collision: ['碰撞风险', TONE.BAD],
  collision: ['碰撞风险', TONE.BAD],
  road_departure: ['出路沿', TONE.BAD],
};

/** L3 事件归约：字符串事件/未知类型计「未知关键事件」warn，不静默清零、
 * 不上屏原文；已知字符串类型（'l3_tor'）按映射中文。 */
export function l3EventsInfo(eventsRaw) {
  const one = (typeRaw, details) => {
    const type = typeof typeRaw === 'string' ? typeRaw.trim().toLowerCase() : '';
    const hit = own(L3_EVENT_LABELS, type)
      || (type.includes('tor') ? L3_EVENT_LABELS.l3_tor : undefined)
      || (type.includes('mrm') ? L3_EVENT_LABELS.l3_mrm : undefined)
      || (type.includes('collision') ? L3_EVENT_LABELS.l3_collision : undefined);
    return {
      type,
      label: hit ? hit[0] : '未知关键事件',
      tone: hit ? hit[1] : TONE.WARN,
      t_s: details ? (numOrNull(details.t_s) !== null
        ? numOrNull(details.t_s) : numOrNull(details.t)) : null,
      details: details || null,
    };
  };
  if (typeof eventsRaw === 'string') {
    return eventsRaw.trim() ? [one(eventsRaw, null)] : [];
  }
  if (!Array.isArray(eventsRaw) || !eventsRaw.length) return [];
  const out = [];
  for (const evRaw of eventsRaw) {
    if (typeof evRaw === 'string') {
      if (evRaw.trim()) out.push(one(evRaw, null));
      else out.push(one('', null));
      continue;
    }
    const ev = asObj(evRaw);
    if (!evRaw || typeof evRaw !== 'object' || Array.isArray(evRaw)) {
      out.push(one('', null));
      continue;
    }
    const typeRaw = typeof ev.type === 'string' ? ev.type
      : (typeof ev.event === 'string' ? ev.event : '');
    out.push(one(typeRaw, ev));
  }
  return out;
}

export function deriveP2PStatus(metrics) {
  const m = asObj(metrics);
  const scene = asObj(m.scene);
  const ego = asObj(scene.ego);
  const pd = asObj(m.planning_debug);
  const fl = asObj(m.fusion_localization);
  const locMode = typeof fl.loc_mode === 'string' ? fl.loc_mode : '';
  let locLabel = '';
  let locTone = TONE.IDLE;
  if (locMode === 'SLAM_INDOOR') { locLabel = 'SLAM 室内定位'; locTone = TONE.WARN; }
  else if (locMode === 'GNSS_FUSION') { locLabel = 'GNSS 融合定位'; locTone = TONE.OK; }
  /* R6 loc 矛盾降 HUD 定位 chip：odd.loc_diverged 时不许 GNSS 绿。 */
  if (asObj(m.odd).loc_diverged === true) {
    locLabel = '定位发散'; locTone = TONE.WARN;
  }

  const parkOut = asObj(scene.park_out);
  const slots = Array.isArray(scene.parking_slots) ? scene.parking_slots : [];
  const activeScenario = typeof pd.active_scenario === 'string' ? pd.active_scenario
    : (typeof pd.scenario === 'string' ? pd.scenario : '');
  const isP2P = Boolean(parkOut.enabled === true || slots.length > 0
    || activeScenario === 'PARK_OUT');

  let stageIndex = 2;
  let stageLabel = '城市高架';
  if (isP2P) {
    const egoZ = numOrNull(ego.z);
    const egoX = numOrNull(ego.x);
    const exitX = numOrNull(parkOut.exit_x);
    const firstSlot = slots.length ? asObj(slots[0]) : {};
    const firstSlotX = numOrNull(firstSlot.x);
    if (activeScenario === 'PARK_OUT' || (egoZ !== null && egoZ < -3.8)) {
      stageIndex = 0; stageLabel = 'B1 泊出';
    } else if ((egoZ !== null && egoZ < -0.15)
        || (parkOut.enabled === true && egoX !== null && exitX !== null && egoX < exitX + 225)) {
      stageIndex = 1; stageLabel = '坡道出库';
    } else if (activeScenario === 'VALET_PARKING'
        || (slots.length > 0 && egoX !== null && firstSlotX !== null && egoX > firstSlotX - 65)) {
      stageIndex = 3; stageLabel = '地面寻位泊入';
    } else if (egoX === null && egoZ === null) {
      stageIndex = -1; stageLabel = '阶段未知';
    } else {
      stageIndex = 2; stageLabel = '城市高架';
    }
  }

  const selIdx = intOrNull(pd.selected_slot_index, 0, slots.length - 1);
  let slotText = '';
  if (slots.length > 0) {
    slotText = selIdx !== null
      ? `车位 P${selIdx + 1}/${slots.length}`
      : `寻位 ${slots.length} 席`;
  }

  return { locMode, locLabel, locTone, isP2P, stageIndex, stageLabel, slotText };
}

const TL_PHASE = { green: ['绿', TONE.OK], yellow: ['黄', TONE.WARN], red: ['红', TONE.BAD] };

function _tlPhase(raw) {
  if (typeof raw !== 'string') return null;
  /* R8 相位同义词：amber=黄、red_light/green-light 等归一；
   * 未知相位仍 null（信号未知），不借同义词编造。 */
  const t = raw.trim().toLowerCase().replace(/[-\s]+/g, '_')
    .replace(/_light$/, '');
  return own(TL_PHASE, t === 'amber' ? 'yellow' : t) || null;
}

function _tlRemain(raw) {
  const n = inRange(raw, 0, 600);
  return n === null ? '' : `${Math.ceil(n)}s`;
}

/**
 * 前方信号灯：state 缺失/未知不编造红（显「信号未知」idle），
 * remain 缺失不编造 0s（真 0 才显 0s）；ego heading 缺失不可算 → null。
 */
export function trafficLightInfo(scene) {
  const s = asObj(scene);
  const ego = (s.ego && typeof s.ego === 'object' && !Array.isArray(s.ego)) ? s.ego : null;
  /* R6 双源合并：traffic_lights 与 entities 里的 tl 两源都收，
   * 取最差/畸形不借绿——旧口径一源非空就丢另一源，坏灯被好灯压住。 */
  /* R7 traffic_lights/entities present-but-non-array 是畸形源：
   * 旧口径静默丢弃坏源、借另一源绿灯报绿。坏源在场 → 信号
   * 未知（那盏看不见的灯可能就是前方红灯），不许借绿。 */
  const tlSrcMalformed = (_present(s.traffic_lights)
      && !Array.isArray(s.traffic_lights))
    || (_present(s.entities) && !Array.isArray(s.entities));
  const rawLights = [
    ...(Array.isArray(s.traffic_lights) ? s.traffic_lights : []),
    ...(Array.isArray(s.entities)
      ? s.entities.filter((e) => e && typeof e === 'object'
          && !Array.isArray(e) && isTlEntity(e)) : []),
  ];
  if (!rawLights.length && !tlSrcMalformed) return null;
  /* R5 任一信号灯条目坐标畸形（非对象/坐标缺失/bool/超域/
   * approach_heading 畸形）→ 信号未知：那盏看不见位置的灯可能
   * 就在前方，绝不跳过它借远处绿灯报绿。HUD/HMI 同走此函数。 */
  const tlUnknown = { visible: true, label: '信号未知', tone: TONE.IDLE,
    state: '', left_state: null, ahead_m: null, has_left_arrow: false,
    malformed: true };
  if (tlSrcMalformed) return tlUnknown;
  const phaseMalformed = new Set();
  for (const tlRaw of rawLights) {
    if (!tlRaw || typeof tlRaw !== 'object' || Array.isArray(tlRaw)) return tlUnknown;
    /* R6 stop_x/stop_y present-but-malformed 不许回落 x/y 借绿；
     * x/y 在场畸形同口径。has_left_arrow 非 bool、left_state/
     * remain 在场畸形同样信号未知，不静默当无左转/无倒计时报绿。 */
    for (const k of ['stop_x', 'stop_y', 'x', 'y']) {
      if (_present(tlRaw[k]) && inRange(tlRaw[k], -1e6, 1e6) === null) {
        return tlUnknown;
      }
    }
    const lx = _present(tlRaw.stop_x) ? inRange(tlRaw.stop_x, -1e6, 1e6)
      : inRange(tlRaw.x, -1e6, 1e6);
    const ly = _present(tlRaw.stop_y) ? inRange(tlRaw.stop_y, -1e6, 1e6)
      : inRange(tlRaw.y, -1e6, 1e6);
    if (lx === null || ly === null) return tlUnknown;
    if (_present(tlRaw.approach_heading)
        && inRange(tlRaw.approach_heading, -4 * Math.PI, 4 * Math.PI) === null) {
      return tlUnknown;
    }
    if (_present(tlRaw.has_left_arrow)
        && typeof tlRaw.has_left_arrow !== 'boolean') return tlUnknown;
    if (_present(tlRaw.left_state) && _tlPhase(tlRaw.left_state) === null) {
      return tlUnknown;
    }
    for (const k of ['remain_s', 'left_remain_s']) {
      if (_present(tlRaw[k]) && inRange(tlRaw[k], 0, 600) === null) {
        return tlUnknown;
      }
    }
    if (_present(tlRaw.state) && _tlPhase(tlRaw.state) === null) {
      /* 相位畸形：记在条目上，合并取最差时不借其它绿灯 */
      phaseMalformed.add(tlRaw);
    }
  }
  if (!ego) return tlUnknown;
  const ex = inRange(ego.x, -1e6, 1e6), ey = inRange(ego.y, -1e6, 1e6);
  const heading = inRange(ego.heading, -4 * Math.PI, 4 * Math.PI);
  if (ex === null || ey === null || heading === null) return tlUnknown;
  const [fx, fy] = forwardENU(heading);

  const candidates = [];
  for (const tlRaw of rawLights) {
    const tl = asObj(tlRaw);
    if (!tlRaw || typeof tlRaw !== 'object') continue;
    const lx = _present(tl.stop_x) ? inRange(tl.stop_x, -1e6, 1e6)
      : inRange(tl.x, -1e6, 1e6);
    const ly = _present(tl.stop_y) ? inRange(tl.stop_y, -1e6, 1e6)
      : inRange(tl.y, -1e6, 1e6);
    if (lx === null || ly === null) continue;
    if (_present(tl.approach_heading)) {
      const ah = inRange(tl.approach_heading, -4 * Math.PI, 4 * Math.PI);
      if (ah === null) continue;
      const [ax, ay] = forwardENU(ah);
      if (ax * fx + ay * fy < 0.45) continue;
    }
    const dx = lx - ex, dy = ly - ey;
    const ahead = dx * fx + dy * fy;
    const lat = Math.abs(-dx * fy + dy * fx);
    if (ahead < -4.0 || ahead > 120.0 || lat > 14.0) continue;
    candidates.push({ tl, ahead, malformed: phaseMalformed.has(tlRaw) });
  }
  if (!candidates.length) return null;
  /* R6 合并取最差：候选灯逐盏算 tone（主+左转最差），整体取
   * 最差者呈现；任一候选相位畸形/未知时不借绿（bad/warn 仍
   * 优先报出，不被未知压成 idle）。同级取最近。 */
  const tlToneOf = (tl) => {
    const main = _tlPhase(tl.state);
    const hasLeft = tl.has_left_arrow === true || _tlPhase(tl.left_state) !== null;
    if (hasLeft) {
      const left = _tlPhase(tl.left_state);
      const tones = [main, left].filter(Boolean).map((x) => x[1]);
      if (tones.includes(TONE.BAD)) return TONE.BAD;
      if (tones.includes(TONE.WARN)) return TONE.WARN;
      if (!main || !left) return null;
      return TONE.OK;
    }
    return main ? main[1] : null;
  };
  const rank = { bad: 0, warn: 1, ok: 3 };
  for (const c of candidates) c.tone = c.malformed ? null : tlToneOf(c.tl);
  const known = candidates.filter((c) => c.tone !== null);
  const hasUnknown = candidates.some((c) => c.tone === null);
  let best;
  if (known.some((c) => c.tone === TONE.BAD || c.tone === TONE.WARN)) {
    best = known.filter((c) => c.tone !== TONE.OK)
      .sort((a, b) => rank[a.tone] - rank[b.tone] || a.ahead - b.ahead)[0];
  } else if (hasUnknown) {
    return tlUnknown;
  } else {
    best = known.sort((a, b) => a.ahead - b.ahead)[0];
  }

  const tl = best.tl;
  const main = _tlPhase(tl.state);
  const mainRem = _tlRemain(tl.remain_s);
  const hasLeft = tl.has_left_arrow === true || _tlPhase(tl.left_state) !== null;
  if (hasLeft) {
    const left = _tlPhase(tl.left_state);
    const leftRem = _tlRemain(tl.left_remain_s);
    const label = `↑${main ? main[0] : '未知'}${mainRem ? ` ${mainRem}` : ''}`
      + ` · ←${left ? left[0] : '未知'}${leftRem ? ` ${leftRem}` : ''}`;
    /* R4：tone 取主相位与左转相位的最差者——直行红 + 左转绿绝不报绿；
     * 主相位未知时不借左转绿报 ok（直行未知 = 整体未知 idle）。 */
    const known = [main, left].filter(Boolean).map((x) => x[1]);
    let tone = TONE.IDLE;
    if (known.includes(TONE.BAD)) tone = TONE.BAD;
    else if (known.includes(TONE.WARN)) tone = TONE.WARN;
    else if (main && left) tone = TONE.OK;
    return {
      visible: true, label, tone,
      state: main ? String(tl.state).toLowerCase() : '',
      left_state: left ? String(tl.left_state).toLowerCase() : '',
      ahead_m: best.ahead, has_left_arrow: true,
    };
  }
  return {
    visible: true,
    label: main ? `信号 ${main[0]}${mainRem ? ` ${mainRem}` : ''}` : '信号未知',
    tone: main ? main[1] : TONE.IDLE,
    state: main ? String(tl.state).toLowerCase() : '',
    left_state: null,
    ahead_m: best.ahead,
    has_left_arrow: false,
  };
}

const DRIVER_MODE_LABELS = {
  NOA: '领航辅助', ACC: '自适应巡航', LCC: '车道居中', ICA: '集成巡航',
  MANUAL: '手动驾驶', AUTO: '自动驾驶', ADAS: '辅助驾驶',
  ACTIVE: '激活', OFF: '关闭', STANDBY: '待命', READY: '就绪',
};

/** 驾驶模式枚举 → 中文（NOA:ACTIVE → 领航辅助·激活）；未知不上屏原文。 */
export function driverModeLabel(raw) {
  if (typeof raw !== 'string' || !raw.trim()) return '';
  const parts = raw.trim().toUpperCase().split(/[:+|/]/).filter(Boolean);
  const mapped = parts.map((p) => own(DRIVER_MODE_LABELS, p));
  if (!mapped.length || mapped.some((x) => !x)) return '驾驶模式未知';
  return mapped.join('·');
}

const SCENARIO_LABELS = {
  LANE_FOLLOW: '车道保持', CRUISE: '巡航', FOLLOW: '跟车',
  PARK_OUT: '泊出', VALET_PARKING: '代客泊车', PARKING: '泊车',
  LANE_CHANGE: '变道', U_TURN: '掉头', UTURN: '掉头', STOP: '停车',
  INTERSECTION: '路口', MERGE: '汇入', RAMP: '匝道', HIGHWAY: '高速',
  CITY: '城市道路', EMERGENCY: '紧急', IDLE: '待命', NONE: '',
  PRECISION_HOLD: '精准保持',
};

function _scenarioLabel(raw, unknownLabel) {
  if (typeof raw !== 'string' || !raw.trim()) return null;
  const hit = own(SCENARIO_LABELS, raw.trim().toUpperCase());
  return hit === undefined ? (unknownLabel || '场景未知') : (hit || null);
}

/**
 * μ 色调纯函数：只收有限数值。未知/非有限/非数值/≤0/>2 一律 idle
 * （不知道附着系数不许报绿；μ>2 物理上不存在，是上游坏数据，
 * 旧实现 μ=999 也报 ok 绿）；<0.7 路面湿滑 warn；其余 ok。
 * app.js 只消费 status.muTone，不再自己用 isSlippery 推 ok 绿。
 */
export const MU_MAX_PLAUSIBLE = 2;
export function muTone(mu) {
  if (typeof mu !== 'number' || !Number.isFinite(mu) ||
      mu <= 0 || mu > MU_MAX_PLAUSIBLE) return TONE.IDLE;
  return mu < 0.7 ? TONE.WARN : TONE.OK;
}

/** 有效 ego：坐标与航向都严格有限数值才有「前方」概念（字符串坐标不收）。 */
export function hasValidEgo(ego) {
  return !!ego && Number.isFinite(strictNum(ego.x)) &&
    Number.isFinite(strictNum(ego.y)) && Number.isFinite(strictNum(ego.heading));
}

const FRESHNESS_STATES = Object.freeze(['live', 'stale', 'disconnected', 'unknown', 'demo']);

/** 新鲜度归一：空/非法一律 unknown（不许默认 live 报绿）。 */
export function normalizeFreshness(freshness) {
  return FRESHNESS_STATES.includes(freshness) ? freshness : 'unknown';
}

/**
 * 新鲜度降级（纯函数）：非 live 时绿色语义（tone ok）一律降级并加
 * 限定前缀，与 HmiModel 同口径（stale/disconnected→最后已知·+warn，
 * unknown→最后已知·+idle，demo→演示·+info）。warn/bad 本就是告警
 * 语义，不因陈旧而洗白或加重。app.js 传真实 freshness 消费本层，
 * 不再外层 _dhFreshLabel 双口径；CSS 只负责整面去饱和转色。
 */
export function applyFreshnessToStatus(status, freshness) {
  const fresh = normalizeFreshness(freshness);
  if (!status || typeof status !== 'object') return { freshness: fresh };
  if (fresh === 'live') return { ...status, freshness: fresh };
  const prefix = fresh === 'demo' ? '演示·' : '最后已知·';
  const tone = fresh === 'unknown' ? TONE.IDLE : fresh === 'demo' ? TONE.INFO : TONE.WARN;
  /* ok 降级转色；info 语义（跟车/机动）同样加最后已知前缀限定，
   * 色调保留 info（陈旧的跟车不是告警，但也不许冒充实时状态）；
   * warn/bad 本就是告警，不洗白也不加重。 */
  const degrade = (item) => {
    if (!item || typeof item.label !== 'string') return item;
    if (item.tone === TONE.OK) return { ...item, label: prefix + item.label, tone };
    if (item.tone === TONE.INFO) {
      return { ...item, label: prefix + item.label,
               tone: fresh === 'unknown' ? TONE.IDLE : item.tone };
    }
    return item;
  };
  const out = {
    ...status,
    freshness: fresh,
    behavior: degrade(status.behavior),
    control: degrade(status.control),
    risk: degrade(status.risk),
    odd: status.odd ? { ...degrade(status.odd),
      items: (status.odd.items || []).map(degrade) } : status.odd,
    tor: degrade(status.tor),
    trafficLight: status.trafficLight ? degrade(status.trafficLight) : status.trafficLight,
  };
  if (status.muTone === TONE.OK) {
    out.muTone = tone;
    if (typeof status.muText === 'string') out.muText = prefix + status.muText;
  }
  return out;
}

/**
 * 顶层归约：metrics → HUD 视图模型。缺字段一律降级 null/未知，绝不抛错。
 * freshness 显式传入（含空/非法→unknown）时出口统一降级
 * （applyFreshnessToStatus 单源）；省略按 live（旧调用方）。
 */
export function computeDrivingStatus(metrics, freshness) {
  const m = asObj(metrics);
  const scene = asObj(m.scene);
  const ego = (scene.ego && typeof scene.ego === 'object' && !Array.isArray(scene.ego))
    ? scene.ego : null;
  const beh = asObj(m.behavior);
  const cd = asObj(m.control_debug);
  const pd = asObj(m.planning_debug);
  const lane = asObj(scene.lane);

  /* H2 空实体面口径：感知非空用感知；感知空但真值非空用真值（仿真
   * 真值兜底）；感知空且无真值 = 权威空面「感知·空」可报畅通；
   * 真值仅自车 = 权威空面「真值·空」；真值空数组/无面 = 非权威，
   * 源未知且不报畅通。非空面全畸形（无一有效坐标）同样非权威。 */
  const percArr = Array.isArray(scene.perception_entities)
    ? scene.perception_entities : null;
  const truthArr = Array.isArray(scene.entities) ? scene.entities : null;
  /* R4：混合畸形面——任一非 ego 实体坐标无效（缺失/bool/非有限/
   * 超合理域/条目非对象）整面非权威：那台看不见的车可能就在本车道，
   * 不许拿其余有效实体报「前方畅通」。全有效才权威。 */
  /* R5 ego 条目只许过滤与 scene.ego 位姿一致的单个：异位 ego
   * （位置偏离 >1m 或航向偏离 >0.1rad）/重复 ego/坐标畸形 ego
   * 一律整面非权威——被标成 ego 的那台车可能就是本车道前车，
   * 过滤掉它报畅通是假成功。容差 1m/0.1rad 容忍同帧量化误差。 */
  const surfaceValid = (arr) => {
    const egoEntries = arr.filter((e) => e && typeof e === 'object'
      && !Array.isArray(e) && isEgoEntity(e));
    if (egoEntries.length > 1) return false;
    /* R8 位姿实体（不看 type）：重复 ego 位姿条目、位姿条目
     * width 畸形、或贴在 ego 坐标上但 heading 畸形/不一致的
     * 条目，整面非权威——它可能是被错标的本车道目标，不许
     * 当语义空过滤掉报畅通。 */
    const poseEntries = arr.filter((e) => isEgoPoseEntity(e, ego));
    if (poseEntries.length > 1) return false;
    if (poseEntries.some((e) => widthMalformed(e.width))) return false;
    if (egoEntries.some((e) => widthMalformed(e.width))) return false;
    const gx0 = ego ? inRange(ego.x, -1e6, 1e6) : null;
    const gy0 = ego ? inRange(ego.y, -1e6, 1e6) : null;
    if (gx0 !== null && gy0 !== null && arr.some((e) => {
      if (!e || typeof e !== 'object' || Array.isArray(e)) return false;
      const exx = inRange(e.x, -1e6, 1e6), eyy = inRange(e.y, -1e6, 1e6);
      return exx !== null && eyy !== null
        && Math.hypot(exx - gx0, eyy - gy0) <= 1.0
        && !isEgoPoseEntity(e, ego);
    })) return false;
    if (egoEntries.length === 1) {
      const e = egoEntries[0];
      const exx = inRange(e.x, -1e6, 1e6), eyy = inRange(e.y, -1e6, 1e6);
      if (exx === null || eyy === null || !ego) return false;
      const gx = inRange(ego.x, -1e6, 1e6), gy = inRange(ego.y, -1e6, 1e6);
      if (gx === null || gy === null) return false;
      if (Math.hypot(exx - gx, eyy - gy) > 1.0) return false;
      const eh = inRange(e.heading, -4 * Math.PI, 4 * Math.PI);
      const gh = inRange(ego.heading, -4 * Math.PI, 4 * Math.PI);
      /* R6 ego heading 畸形非权威：ego 条目 heading 在场畸形或
       * scene.ego heading 缺失/畸形，整面不许报畅通。 */
      if (_present(e.heading) && eh === null) return false;
      if (gh === null) return false;
      if (eh !== null && gh !== null) {
        let d = Math.abs(eh - gh) % (2 * Math.PI);
        if (d > Math.PI) d = 2 * Math.PI - d;
        if (d > 0.1) return false;
      }
    }
    const others = arr.filter((e) => !(e && typeof e === 'object'
      && !Array.isArray(e) && (isEgoEntity(e) || isEgoPoseEntity(e, ego))));
    return others.every((e) => e && typeof e === 'object' && !Array.isArray(e)
      && inRange(e.x, -1e6, 1e6) !== null && inRange(e.y, -1e6, 1e6) !== null);
  };
  let entities = [];
  let perceptionSource = '未知';
  let entityAuthoritative = false;
  /* R6 语义空感知面：感知面只有 ego 条目（[ego-only]）等于没
   * 看见任何目标，不许压住真值面报感知畅通——走真值兜底；
   * ego 条目本身畸形/异位时不算语义空，整面非权威不兜底掩盖。
   * R8 语义空看位姿不看 type（二选一锁定位姿口径）：单条
   * ego 位姿实体（type=self/ego+零宽字符/缺失/未知均可）=
   * 语义空走真值兜底；位姿不在 ego 处的未知 type 是真目标，
   * 照常当前车判定，不整面误杀。 */
  const percSemanticEmpty = !!(percArr && percArr.length
    && percArr.every((e) => isEgoPoseEntity(e, ego))
    && surfaceValid(percArr));
  const truthHasOthers = !!(truthArr && truthArr.some((e) =>
    !isEgoPoseEntity(e, ego)));
  if (percArr && percArr.length && !(percSemanticEmpty && truthHasOthers)) {
    entities = percArr;
    perceptionSource = percSemanticEmpty ? '感知·空' : '感知';
    entityAuthoritative = surfaceValid(percArr);
  } else if (truthArr && truthArr.length) {
    entities = truthArr;
    const onlyEgo = truthArr.every((e) => isEgoPoseEntity(e, ego));
    perceptionSource = onlyEgo ? '真值·空' : '真值';
    entityAuthoritative = surfaceValid(truthArr);
  } else if (percArr) {
    entities = []; perceptionSource = '感知·空'; entityAuthoritative = true;
  }
  const laneWidthRaw = inRange(lane.width, 1, 12) !== null
    ? inRange(lane.width, 1, 12) : inRange(beh.lane_width, 1, 12);
  /* R7 ego length / lane.width present-but-malformed → 整面非
   * 权威：车道宽决定本车道判定、ego 长决定净距，任一畸形时
   * 默认 3.5/4.6 都可能把邻道车算进/把间隙高估，前车结论
   * 整体不可信（risk 前车未知），不许挑默认继续报畅通。 */
  const egoLengthMalformed = !!(ego && _present(ego.length)
    && inRange(ego.length, 0.5, 30) === null);
  /* R8 ego width present-malformed 与 ego length 同口径：横向
   * 区间重叠判定不可算，整面非权威，不许默认 1.9 继续报。 */
  const egoWidthMalformed = !!(ego && widthMalformed(ego.width));
  const laneWidthMalformed = (_present(lane.width)
      && inRange(lane.width, 1, 12) === null)
    || (_present(beh.lane_width) && inRange(beh.lane_width, 1, 12) === null);
  if (egoLengthMalformed || laneWidthMalformed || egoWidthMalformed) {
    entityAuthoritative = false;
  }
  /* R12 ego 速度多源畸形独立导出（无前车/空面同样阻断全部
   * 正常）；判定与 findLeadVehicle 同一 assessSpeedSources，
   * 含 control_debug.speed 第二标量源。标量本身畸形或与
   * 分量矛盾（scalarBad）时速度读数撤下为 null，不拿另一
   * 源盖坏源裸报；仅分量畸形而标量自洽时读数保留、risk
   * 未知 + blocker 明示。 */
  const egoHeading = ego
    ? inRange(ego.heading, -4 * Math.PI, 4 * Math.PI) : null;
  const egoAssessTop = assessSpeedSources({
    vx: ego && ego.vx, vy: ego && ego.vy,
    speeds: [ego && ego.speed, cd.speed],
    heading: egoHeading, refHeading: egoHeading,
    alongMin: -15, scalarMin: -15 });
  /* R13 ego 实体速度源进 assess：感知/真值面里的 ego 条目
   * （type=ego 或位姿实体）自带 vx/vy/speed 是第四组自车
   * 速度源，旧口径只拿它判位姿一致、速度矛盾静默过滤，
   * scene.ego 自洽就报安全跟随/全部正常。双面 ego 条目逐个
   * 同口径 assess（实体分量/标量 + scene.ego 标量 + cd 标量
   * 联合判读，含单分量联合可行区间）；scene 侧无标量时以
   * 分量投影 along 作标量源比对。双分量时横向分量再与
   * scene.ego 横向比对（along 同、lat 差 10 同样是向量
   * 矛盾）。任一矛盾/畸形 → egoSpeedMalformed 旗标 +
   * 整面非权威（lead 撤下、risk 前车未知）+ HMI blocker，
   * 不挑 scene 好源盖实体坏源。实体速度全缺失不误杀。 */
  let egoEntitySpeedMalformed = false;
  let egoEntityScalarBad = false;
  {
    const seen = new Set();
    const egoEntries = [];
    for (const arr of [percArr, truthArr]) {
      if (!arr) continue;
      for (const e of arr) {
        if (!e || typeof e !== 'object' || Array.isArray(e)
            || seen.has(e)) continue;
        if (isEgoEntity(e) || isEgoPoseEntity(e, ego)) {
          seen.add(e);
          egoEntries.push(e);
        }
      }
    }
    const egoScalarAbsent = !_present(ego && ego.speed)
      && !_present(cd.speed);
    const egoVx = ego ? inRange(ego.vx, -SPEED_MAG_MAX, SPEED_MAG_MAX) : null;
    const egoVy = ego ? inRange(ego.vy, -SPEED_MAG_MAX, SPEED_MAG_MAX) : null;
    for (const ent of egoEntries) {
      if (!_present(ent.vx) && !_present(ent.vy)
          && !_present(ent.speed)) continue;
      const entHeading = inRange(ent.heading,
        -4 * Math.PI, 4 * Math.PI);
      const a = assessSpeedSources({
        vx: ent.vx, vy: ent.vy,
        speeds: [ent.speed, ego && ego.speed, cd.speed,
          (egoScalarAbsent && egoAssessTop.along !== null)
            ? egoAssessTop.along : undefined],
        heading: entHeading !== null ? entHeading : egoHeading,
        refHeading: egoHeading,
        alongMin: -15, scalarMin: -15 });
      if (a.malformed) egoEntitySpeedMalformed = true;
      if (a.scalarBad) egoEntityScalarBad = true;
      const entVx = inRange(ent.vx, -SPEED_MAG_MAX, SPEED_MAG_MAX);
      const entVy = inRange(ent.vy, -SPEED_MAG_MAX, SPEED_MAG_MAX);
      if (egoHeading !== null && egoVx !== null && egoVy !== null
          && entVx !== null && entVy !== null) {
        const [fx, fy] = forwardENU(egoHeading);
        const egoLat = -egoVx * fy + egoVy * fx;
        const entLat = -entVx * fy + entVy * fx;
        if (Math.abs(entLat - egoLat) > _speedTol(entLat, egoLat)) {
          egoEntitySpeedMalformed = true;
        }
      }
    }
  }
  if (egoEntitySpeedMalformed) entityAuthoritative = false;
  const leadRaw = findLeadVehicle(ego, entities,
    { laneWidth: laneWidthRaw === null ? 3.5 : laneWidthRaw,
      egoSpeeds: [cd.speed] });
  /* 非权威面/位姿不可算时 lead 一律 null：HUD/HMI 无从显示 gap/TTC
   * 冒充已确认前车，risk 同步报前车未知。 */
  const lead = (egoPoseKnown(ego) && entityAuthoritative) ? leadRaw : null;
  const egoSpeedMalformed = egoAssessTop.malformed
    || egoEntitySpeedMalformed;

  /* 速度/巡航/指令全走诚实读取；巡航哨兵（负值/超合理域）→ null。 */
  const speed = (egoAssessTop.scalarBad || egoEntityScalarBad) ? null
    : (speedOrNull(ego && ego.speed) !== null
      ? speedOrNull(ego && ego.speed) : speedOrNull(cd.speed));
  const cruiseRaw = numOrNull(beh.target_speed) !== null
    ? numOrNull(beh.target_speed) : numOrNull(pd.command_speed);
  const cruiseSpeed = (cruiseRaw !== null && cruiseRaw >= 0 && cruiseRaw <= 70)
    ? cruiseRaw : null;
  const commandRaw = numOrNull(cd.target_speed);
  const commandSpeed = (commandRaw !== null && commandRaw >= 0 && commandRaw <= 70)
    ? commandRaw : null;

  const laneCount = intOrNull(beh.lane_count, 1, 12) !== null
    ? intOrNull(beh.lane_count, 1, 12) : intOrNull(lane.count, 1, 12);
  const committed = laneCount === null ? null
    : intOrNull(beh.committed_lane, 0, laneCount - 1);

  const driverMode = driverModeLabel(
    typeof pd.driver_mode === 'string' && pd.driver_mode ? pd.driver_mode : m.driver_mode);

  const pitch = inRange(ego && ego.pitch, -Math.PI / 2, Math.PI / 2);
  const roll = inRange(ego && ego.roll, -Math.PI, Math.PI);
  const pitchDeg = pitch === null ? null : pitch * 180 / Math.PI;
  const rollDeg = roll === null ? null : roll * 180 / Math.PI;
  const degText = (d) => (d === null ? '--'
    : (Math.abs(d) < 0.05 ? '+0.0°' : (d > 0 ? '+' : '') + d.toFixed(1) + '°'));
  const attitudeText = `P ${degText(pitchDeg)} · R ${degText(rollDeg)}`;

  /* μ 合理域 (0, 1.2]：0/负/超域是哨兵或畸形，按未知。
   * R7 双源取严：ego/scene 两源都在场取更小（更湿滑）者，
   * 任一源 present-but-malformed → μ 未知，不拿好源压坏源。 */
  const muSources = [ego && ego.mu_scale, scene.mu_scale]
    .filter((v) => _present(v));
  /* μ 严格数值（render）：字符串 '0.9' 不强转收，present-malformed
   * 按未知，不拿字符串冒充附着系数报绿。 */
  const muVals = muSources.map((v) =>
    (typeof v === 'number' && Number.isFinite(v) ? v : null));
  const muScale = (muVals.length && muVals.every((v) => v !== null
      && v > 0 && v <= 1.2)) ? Math.min(...muVals) : null;
  const muText = muScale === null ? 'μ=--' : `μ=${muScale.toFixed(2)}`;
  const muToneValue = muTone(muScale);
  const isSlippery = muToneValue === TONE.WARN;

  const activeScenario = _scenarioLabel(pd.active_scenario);
  const activeStage = _scenarioLabel(pd.active_stage, '阶段未知');
  const scenarioStageText = (activeScenario || activeStage)
    ? `${activeScenario || '--'} · ${activeStage || '--'}` : '--';

  const bevCount = intOrNull(asObj(m.bev).count, 0, 100000);
  const bevText = bevCount !== null ? `BEV: ${bevCount}` : '';
  const p2p = deriveP2PStatus(m);

  /* 踏板合理域 [-1,2] 内钳 [0,1]，域外哨兵/1e9 → null 不装满格；
   * 方向角合理域 ±1.5rad（±86°），域外 → null 不裸报天文角度。 */
  const pedalOrNull = (a, b) => {
    const v = inRange(a, -1, 2) !== null ? inRange(a, -1, 2)
      : inRange(b, -1, 2);
    return v;
  };
  const throttleRaw = pedalOrNull(cd.throttle, ego && ego.throttle);
  const brakeRaw = pedalOrNull(cd.brake, ego && ego.brake);
  const steerRaw = inRange(cd.steer, -1.5, 1.5) !== null
    ? inRange(cd.steer, -1.5, 1.5) : inRange(ego && ego.steer, -1.5, 1.5);

  /* 前车风险诚实分级：ego 位姿不可算 / 无实体面 → 未知，不是畅通。 */
  const leadComputable = egoPoseKnown(ego) && entityAuthoritative;
  let risk = leadComputable
    ? ttcRisk(lead)
    : { level: 'unknown', label: '前车未知', tone: TONE.IDLE };
  /* R5 前方受阻与安全跟随收敛：blocked/trav_blocked/BLOCKED 行为
   * 成立时风险面不许同时报安全跟随/前方畅通（危险/注意更高
   * 严重度保留）。HUD 风险 chip 与 HMI 横幅同口径只报一处受阻。 */
  const blockedAhead = beh.blocked === true || beh.trav_blocked === true
    || behaviorInfo(beh.state).key === 'BLOCKED';
  if (blockedAhead && (risk.level === 'safe' || risk.level === 'none')) {
    risk = { level: 'blocked', label: '前方受阻', tone: TONE.WARN };
  }
  /* R6 blocked/trav_blocked present-but-malformed（'true'/1）：
   * HMI 已报告警畸形，HUD 风险主 chip 同口径降级，不许一面
   * warn 一面安全跟随/前方畅通。 */
  const blockedMalformed = ['blocked', 'trav_blocked'].some((k) =>
    _present(beh[k]) && typeof beh[k] !== 'boolean');
  if (blockedMalformed && (risk.level === 'safe' || risk.level === 'none')) {
    risk = { level: 'blocked-unknown', label: '受阻未知', tone: TONE.WARN };
  }
  /* R6 planning EMERGENCY：planning_debug 任一状态面报紧急，
   * 与 behavior EMERGENCY 同口径进横幅/blocker，不静默。 */
  const planningEmergency = [pd.state, pd.mode, pd.decision,
    pd.active_scenario, pd.active_stage].some((v) =>
    typeof v === 'string' && v.trim().toUpperCase() === 'EMERGENCY');
  const hazardMalformed = ('hazard' in cd) && cd.hazard !== null
    && cd.hazard !== undefined && typeof cd.hazard !== 'boolean';

  const oddObj = asObj(m.odd);
  const hasData = !!(
    (ego && (speedOrNull(ego.speed) !== null || inRange(ego.x, -1e6, 1e6) !== null))
    || (typeof beh.state === 'string' && beh.state)
    || (typeof cd.mode === 'string' && cd.mode) || speedOrNull(cd.speed) !== null
    || (typeof asObj(m.tor).state === 'string' && asObj(m.tor).state)
    || Object.keys(oddObj).length > 0
    || activeScenario || activeStage
    || (Array.isArray(m.l3_events) && m.l3_events.length > 0)
    || (typeof m.l3_events === 'string' && !!m.l3_events.trim()));

  const status = {
    hasData,
    speed,
    speedKmh: speed === null ? null : speed * 3.6,
    cruiseSpeed,
    commandSpeed,
    throttle: throttleRaw === null ? null : Math.max(0, Math.min(1, throttleRaw)),
    brake: brakeRaw === null ? null : Math.max(0, Math.min(1, brakeRaw)),
    steerDeg: steerRaw === null ? null : steerRaw * 180 / Math.PI,
    pitchDeg,
    rollDeg,
    attitudeText,
    muScale,
    muText,
    muTone: muToneValue,
    isSlippery,
    activeScenario,
    activeStage,
    scenarioStageText,
    bevCount,
    bevText,
    behavior: behaviorInfo(beh.state),
    control: controlModeInfo(cd.mode, cd.hazard === true, hazardMalformed),
    hazardMalformed,
    blockedAhead,
    blockedMalformed,
    egoLengthMalformed,
    egoWidthMalformed,
    laneWidthMalformed,
    leadLengthMalformed: !!(lead && (lead.lengthMalformed
      || lead.lengthMalformedPresent)),
    /* R10 聚合未知在场：danger/caution 胜出时近处未知候选
     * 不被吞，HMI 横幅+blocker 明示另有前车未知。 */
    leadUnknownPresent: !!(lead && lead.unknownPresent),
    /* R8 前车 width 畸形（lead 在场但横向重叠不可算）与位姿/
     * ego 条目 width 畸形（整面非权威）分开导出，HMI 各自
     * blocker+横幅，不静默。 */
    leadWidthMalformed: !!(lead && (lead.entityWidthMalformed
      || lead.widthMalformedPresent)),
    /* R9 前车航向畸形/长车航向缺失：足迹投影不可算、潜在
     * 侵入判未知，HMI 横幅+blocker 同口径不静默。 */
    leadHeadingUnknown: !!(lead && (lead.headingUnknown
      || lead.headingUnknownPresent)),
    /* R12 速度多源畸形：ego 独立旗标 + 前车候选聚合（danger
     * 胜出时另有速度未知候选同样明示，不静默吞掉）。 */
    egoSpeedMalformed,
    /* R13 ego 实体速度源矛盾单列（整面非权威已同步生效）。 */
    egoEntitySpeedMalformed,
    leadSpeedMalformed: !!(lead && (lead.speedMalformed
      || lead.speedMalformedPresent)),
    entityWidthMalformed: !!(lead && lead.entityWidthMalformed)
      || entities.some((e) => e && typeof e === 'object'
        && !Array.isArray(e) && widthMalformed(e.width)
        && (isEgoEntity(e) || isEgoPoseEntity(e, ego))),
    planningEmergency,
    driverMode,
    lane: (laneCount !== null && committed !== null)
      ? { index: committed, count: laneCount } : null,
    lead,
    leadComputable,
    entityAuthoritative,
    entityMalformed: !entityAuthoritative && entities.length > 0,
    entitySurface: perceptionSource,
    risk,
    perceptionSource,
    trafficLight: trafficLightInfo(scene),
    odd: oddInfo(scene, m.odd),
    tor: torInfo(m.tor),
    l3Events: l3EventsInfo(m.l3_events),
    l3EventsKnown: Array.isArray(m.l3_events)
      || (typeof m.l3_events === 'string' && !!m.l3_events.trim()),
    p2p,
  };
  /* freshness 显式传入（含空/非法）按 normalizeFreshness 归一，
   * 空/非法→unknown；完全省略才按 live（HmiModel 等旧调用方，
   * 其自身另做降级）。app.js 已传真实 freshness，不走省略分支。 */
  return arguments.length >= 2
    ? applyFreshnessToStatus(status, freshness)
    : { ...status, freshness: 'live' };
}
