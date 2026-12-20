// ═══════════════════════════════════════════════════════════════
// FlowBoard 数据新鲜度判读（F0-C3 / D1 陈旧数据假装实时）
//
// 背景：只起 flowmond、无仿真进程时，后端曾把残留 SHM/文件桥里的历史
// 拓扑以 source:"live", stale:false 下发，timestamp 与 scene.t_us 冻结、
// 节点全 alive。旧前端 applyLiveStatus() 无条件信任后端 d.stale，且每收到
// 一包就重置本地超时计时，于是绿「已连接」配冻结数据（假成功）。
//
// 本模块是新鲜度判读的单一实现（纯函数/纯状态机，不碰 DOM）：UI 只消费
// 返回的 state 渲染 pill / HUD / 拓扑降级，不再各自猜。判读取「更严者」：
// 后端自报 stale 与前端独立证据任一判陈旧，结论就是陈旧；后端自报
// stale:false 不能推翻前端的冻结/年龄证据。
//
// 状态机：
//   live         有推进证据：timestamp / scene.t_us 在阈值窗内推进过，
//                且 age_sec、后端 stale 均未判陈旧。
//   stale        陈旧：后端 stale:true，或 age_sec 超阈值，或任一在场
//                信号（timestamp / scene.t_us）冻结超阈值，或首帧
//                timestamp 的墙钟年龄已超阈值且尚无推进证据，或本地
//                超时窗内没有任何推进（tick）。
//   disconnected 连接层断开（SSE onerror / 重连中），由调用方经 tick /
//                markDisconnected 告知；与 stale 区分：一个是链路断了，
//                一个是链路通但数据不动。
//   unknown      证据不足：首帧尚在宽限窗内、还没观察到推进（校验中），
//                或载荷根本不带 timestamp/t_us/age_sec 可判读。不报绿。
//   demo         演示模式（source:"demo"），诚实标注，不参与 live 判读，
//                也不污染 live 的推进基线。
//
// 阈值依据：沿用既有 _staleThreshold = 3500ms（>3.5s 无数据判超时）。
// SSE 正常推送节奏远密于此（HUD 诊断以 sseGap>250ms 为延迟告警线），
// 仿真 scene.t_us 与拓扑 timestamp 在活链路上每包/每秒级推进，3.5s
// 冻结窗对正常抖动留了足够余量，又能在数秒内揭穿残留数据。边界口径
// 与旧超时一致：恰好等于阈值不判陈旧（> 阈值才判），age_sec 同理。
//
// 「变化」不等于「推进」（R2）：
//   · timestamp 是墙钟，活链路上应以约 1 秒/秒推进。推进证据按段校验：
//     一段观察窗（≥250ms）内 Δtimestamp/Δnow ≥ 0.5 才算推进——下限取
//     真实速率的一半，给 timestamp 量化（整秒更新）与后端 0.5Hz 刷新
//     留余量，又能揭穿「旧 3600s 后 +1ms 抖动」这类假自愈（速率 0.001
//     量级）；段长下限 250ms 揭穿「+1ms/1ms」瞬时假速率，须持续推进
//     满一段才报绿。段内速率不达标满 1s 则换段重测，冻结后恢复推进的
//     活链路最多多等一段（≤1s）即可自愈，不被冻结期稀释速率永久误杀。
//     墙钟年龄仍超阈值时（时钟偏斜或残留追赶），跳变式大步前进
//     （速率 >2.5）不算自愈证据，须再有一段约真实速率的持续推进；
//     跳到当前时刻（墙钟年龄新鲜）则直接算新数据。非额度回退（下探）
//     不许下移段锚点、段失败换段时锚点也不许低于高水位：段增量只按
//     越过高水位的新领地计，「下探→回收到高水位+ε」虚增的段速率
//     不算推进（R4，下探-回收净慢爬同慢爬口径）。
//   · scene.t_us 是仿真时钟（微秒），同样按段校验速率：一段观察窗
//     （≥250ms）内 Δt_us/Δnow ≥ 0.01 倍实时（≥10000µs/秒）且越过
//     历史高水位才算推进。下限取 0.01 的依据：仿真慢放（0.1×/0.02×）
//     与高负载下步长抖动、成簇推进都是合法形态，段校验把抖动摊平
//     后仍远高于 0.01；残留数据的 +1µs/秒级慢爬只有 1e-6 倍实时，
//     差四个数量级，不会被误放。段速率不达标满 1s 换段重测，暂停/
//     冻结后恢复推进最多多等一段即可自愈。两值 toggling 回到旧
//     高水位不算推进；场景重启回退（跌破高水位一半）只许一次，
//     之后须持续单调推进超过冻结阈值才恢复额度，且回退后须重新
//     递增才报绿——toggling 周期短于阈值会被额度卡死，长于阈值则
//     在两次「推进」之间先被冻结判读打回 stale，无法永久假绿。
//     「持续单调」按字面执行：冻结（值不变）超过 1.5s 即清
//     monotonicSince（短暂重复帧/整秒量化不打断），静默无帧同样在
//     额度判定时按最近递增时刻失效，回退→微增→冻结→再回退攒不
//     到额度。额度恢复还须增量达标（R4）：持续单调窗内净增量
//     ≥ 速率下限×窗长（t_us ≥10000µs/秒、timestamp ≥0.5 秒/秒），
//     每 1.4s 微增 1µs 攒时长不攒额度，回退洗 unknown 的路堵死；
//     真重启后以达标速率推进超阈值，额度照常恢复。
//   · 推进验证的净速率不变量（R4）：两次验证之间净增量/间隔须
//     ≥ 速率下限（间隔超阈值时按阈值计，重新获取须带来一整窗
//     的净增量），否则不算新推进。段失败换段重测只帮首次获取
//     与真恢复推进重新获取，不许在
//     持续 live 期间靠「闲置攒段→短时 burst」把净速率摊到下限
//     以下还续命——成簇/慢放/整秒量化净速率本就达标，不误伤。
//   · 在场信号须各自有推进证据才报 live：timestamp 推进而 t_us 自始
//     冻结时只报 unknown（校验中），冻结超阈值转 stale，不留假绿窗。
//   · 信号中途消失（载荷不再带该字段）保留墓碑（上次值/高水位/
//     冻结起始/回退额度），不许借消失清掉冻结计时：缺席宽限
//     （= 冻结阈值 3.5s）内，曾在场且未推进、或已冻结超过 1.5s
//     的信号仍计入判读——这类信号消失不许让另一信号单独报 live。
//     消失时正在推进的信号（最近推进距缺席起始 ≤1.5s）则不阻挡、
//     也不计冻结（R4）：合法移除字段/低频在场（在场帧带推进证据、
//     缺席帧由另一信号推进陪跑）不再闪 unknown/stale。取舍明示：
//     「推进中突然被移除」与合法移除不可区分，另一信号可单独
//     live；但墓碑照样保留，同值重现续算冻结直接 stale，冻结后
//     才消失的信号仍阻挡（presence toggling 口径不变）。缺席超过
//     宽限才停止阻挡（按数据源改版处理，另一信号可独立报 live），但
//     墓碑仍保留：信号以同值重现时续算冻结时长（缺席期一并计入），
//     presence toggling（在场冻结→缺席→同值重现）无论周期长短
//     都攒不出假绿；以推进后的值重现则按段速率校验（缺席期仿真
//     若真在跑，Δt_us 与缺席时长同量级，可正常自愈）。
// ═══════════════════════════════════════════════════════════════

export var FRESHNESS_STALE_THRESHOLD_MS = 3500;

function _num(v) {
  // 只接受真数字与非空数字串：null/布尔/空串经 Number() 强转会变成 0，
  // 把「无信号」伪装成「信号值为 0」，必须拒绝。
  if (typeof v === 'number') return Number.isFinite(v) ? v : null;
  if (typeof v === 'string' && v.trim() !== '') {
    var n = Number(v);
    return Number.isFinite(n) ? n : null;
  }
  return null;
}

/**
 * 从拓扑载荷提取新鲜度样本。只读判读需要的字段，不改载荷。
 * timestamp 可能是 epoch 秒（flowmond 实测 1797583839.53）或毫秒；
 * 归一化为秒供墙钟年龄计算，原始值另存供推进比较（不假设单位）。
 * scene.t_us 在 metrics.scene.t_us（SSE 侧正则提取的同一位置）。
 */
export function extractFreshnessSample(d) {
  if (!d || typeof d !== 'object' || Array.isArray(d)) return null;
  var scene = (d.metrics && typeof d.metrics === 'object' && d.metrics.scene) || {};
  var tsRaw = _num(d.timestamp);
  var tsSec = null;
  if (tsRaw !== null) {
    if (tsRaw > 1e12) tsSec = tsRaw / 1000;        // epoch 毫秒
    else if (tsRaw > 1e9) tsSec = tsRaw;           // epoch 秒
  }
  return {
    source: typeof d.source === 'string' ? d.source : null,
    backendStale: d.stale === true ? true : (d.stale === false ? false : null),
    ageSec: _num(d.age_sec),
    timestampRaw: tsRaw,
    timestampSec: tsSec,
    sceneTus: _num(scene.t_us),
  };
}

function _signal() {
  return {
    value: null,        // 最近一帧原始值
    valueSec: null,     // timestamp 归一化秒（t_us 不用）
    firstSeenAt: null,  // 本基线首次出现（或重启回退）的本地时刻
    lastAdvanceAt: null,
    everAdvanced: false,
    peak: null,         // 历史高水位：推进须越过它，toggling 回旧值不算
    anchorValue: null,  // 速率段锚点（timestamp 为秒，t_us 为微秒）
    anchorAt: null,
    lastRollbackAt: null,
    monotonicSince: null, // 本轮持续单调推进的起始时刻（回退额度恢复依据）
    monotonicStartValue: null, // 持续单调窗起始值（锚点单位，额度增量门槛依据）
    lastIncreaseAt: null, // 最近一次值递增的本地时刻（冻结清 monotonicSince 依据）
    lastAdvanceValue: null, // 最近一次验证推进时的值（锚点单位，净速率不变量依据）
    absentSince: null,  // 信号消失起始时刻（墓碑缺席宽限依据，null=在场/从未出现）
  };
}

// timestamp 速率段参数（依据见文件头）：段长下限 / 速率下限 /
// 段失败换段窗 / 墙钟仍过期时可接受的自愈速率上限。
var TS_SEGMENT_MIN_MS = 250;
var TS_RATE_MIN = 0.5;
var TS_SEGMENT_FAIL_MS = 1000;
var TS_SKEW_RATE_MAX = 2.5;
// t_us 速率段参数（依据见文件头）：段长下限与 timestamp 同口径；
// 速率下限 0.01 倍实时 = 10000µs/秒，容慢放/高负载，拒 µs 级慢爬。
var TUS_SEGMENT_MIN_MS = 250;
var TUS_RATE_MIN_US_PER_SEC = 10000;
var TUS_SEGMENT_FAIL_MS = 1000;
// 冻结超过此时长即打断「持续单调」并清 monotonicSince：1.5s 容整秒
// 量化 timestamp 与 SSE 重发重复帧，又远短于 3.5s 冻结阈值，
// 回退→微增→冻结数秒→再回退攒不到回退额度。
var MONOTONIC_FREEZE_GRACE_MS = 1500;

/**
 * 推进跟踪器。observe() 每收到一帧载荷调用一次；tick() 由本地定时器
 * 调用，处理「链路静默、没有任何新帧」时靠本地时钟判陈旧/断连。
 * nowMs 用单调时钟（performance.now()），wallNowMs 用墙钟（Date.now()），
 * 两者都由调用方注入，方便定向测试用假时钟覆盖全部状态转移。
 */
export function createFreshnessTracker(opts) {
  var thresholdMs = (opts && _num(opts.thresholdMs)) || FRESHNESS_STALE_THRESHOLD_MS;
  var ts = _signal();    // timestamp 信号
  var tus = _signal();   // scene.t_us 信号
  var state = 'unknown';
  var lastResult = null;
  var lastResultAt = null;
  var lastAdvanceAt = null;  // 任一信号最近一次真正推进的本地时刻
  var firstFrameAt = null;   // 首帧（非 demo）到达的本地时刻
  var awaitingSince = null;  // reset/连接后尚无首帧的起始时刻（静默超时判读）

  function _resetSignals() {
    ts = _signal(); tus = _signal();
    lastAdvanceAt = null; firstFrameAt = null;
  }

  // 信号消失：保留墓碑（口径见文件头），只记缺席起始。基线/高水位/
  // 冻结计时/回退额度全保留，同值重现续算冻结，presence toggling
  // 借消失清计时攒假绿的路堵死。从未出现的信号不留墓碑。
  function _markAbsent(sig, nowMs) {
    if (sig.value !== null && sig.absentSince === null) sig.absentSince = nowMs;
  }

  // 缺席是否已超过宽限（= 冻结阈值）：超过后墓碑不再阻挡另一信号
  // 单独报 live（数据源改版），但墓碑本身保留供同值重现续算。
  function _absentBeyondGrace(sig, nowMs) {
    return sig.absentSince !== null && nowMs - sig.absentSince > thresholdMs;
  }

  // 消失时是否正在推进：最近一次验证推进距缺席起始 ≤1.5s（与持续
  // 单调口径同值）。这类消失按合法移除/低频在场处理（文件头 R4
  // 取舍）；冻结超过 1.5s 后才消失的是 toggling 洗白，照常阻挡。
  function _absentWasAdvancing(sig) {
    return sig.absentSince !== null && sig.everAdvanced &&
      sig.lastAdvanceAt !== null &&
      sig.absentSince - sig.lastAdvanceAt <= MONOTONIC_FREEZE_GRACE_MS;
  }

  // 缺席墓碑是否阻挡另一信号单独报 live：曾在场、缺席未超宽限，
  // 且消失时未在推进（从未推进，或消失前已冻结超过 1.5s）。
  // 推进中消失（字段抖动/合法移除/低频在场）不打断 live，
  // 墓碑保留供同值重现续算冻结。
  function _absentBlocksLive(sig, nowMs) {
    if (sig.value === null || _absentBeyondGrace(sig, nowMs)) return false;
    if (_absentWasAdvancing(sig)) return false;
    return true;
  }

  // 冻结打断持续单调：值不变的帧到达时，若距最近递增已超过宽限，
  // 清 monotonicSince（与文件头「持续单调」口径一致）。
  function _noteFrozenFrame(sig, nowMs) {
    if (sig.lastIncreaseAt !== null &&
        nowMs - sig.lastIncreaseAt > MONOTONIC_FREEZE_GRACE_MS) {
      sig.monotonicSince = null;
      sig.monotonicStartValue = null;
    }
  }

  // 递增帧记持续单调窗：窗起始值与起始时刻同记，额度恢复时按
  // 窗内净增量是否达到速率下限×窗长判定（微增攒时长无效）。
  function _noteIncrease(sig, nowMs, anchorValue) {
    if (sig.monotonicSince === null) {
      sig.monotonicSince = nowMs;
      sig.monotonicStartValue = anchorValue;
    }
    sig.lastIncreaseAt = nowMs;
  }

  // 净速率不变量：距上次验证推进未超冻结阈值时，本次验证须带来
  // ≥ 速率下限×间隔的净增量；超阈值后重新获取须带来 ≥ 速率下限
  // ×阈值的净增量（不许掐着阈值刚过用一小口 burst 重新获取，
  // 帧间没观察到 stale 就续命）。首次获取（从未验证）只过段
  // 校验，段速率本身达标；之后每次验证都受本不变量约束。
  // 真恢复推进（实时/慢放/成簇跳变）净增量远超此门槛，最多
  // 多等一小段攒够净增量。
  function _netRateOk(sig, nowMs, anchorValue, rateFloorPerSec) {
    if (sig.lastAdvanceAt === null || sig.lastAdvanceValue === null) return true;
    var gapMs = Math.min(nowMs - sig.lastAdvanceAt, thresholdMs);
    return anchorValue - sig.lastAdvanceValue >= rateFloorPerSec * (gapMs / 1000);
  }

  // 回退额度：首次回退允许；之后须先持续单调推进超过阈值才恢复。
  // 只按「距上次回退的时间」恢复会被周期 toggling 绕过（回退→跳回
  // →等额度→再回退），持续单调要求则让 toggling 永远攒不够额度。
  // 静默无帧时冻结帧清不到 monotonicSince，故判定时再按最近递增
  // 时刻复核：距最近递增超过冻结宽限，持续单调已中断，额度不恢复。
  function _rollbackAllowed(sig, nowMs, currentValue, rateFloorPerSec) {
    if (sig.lastRollbackAt === null) return true;
    if (sig.monotonicSince === null || sig.monotonicStartValue === null) return false;
    if (sig.lastIncreaseAt === null ||
        nowMs - sig.lastIncreaseAt > MONOTONIC_FREEZE_GRACE_MS) return false;
    var windowMs = nowMs - sig.monotonicSince;
    if (windowMs <= thresholdMs) return false;
    // 增量门槛：窗内净增量须达到速率下限×窗长。每 1.4s 微增 1µs
    // 能攒够时长与「最近递增」，但增量差四个数量级，额度不恢复。
    return currentValue - sig.monotonicStartValue >=
      rateFloorPerSec * (windowMs / 1000);
  }

  // 允许的重启回退：新基线，须重新观察推进才报绿。
  function _applyRollback(sig, nowMs, anchorValue) {
    sig.lastRollbackAt = nowMs;
    sig.monotonicSince = nowMs;
    sig.monotonicStartValue = anchorValue;
    sig.lastIncreaseAt = nowMs;
    sig.firstSeenAt = nowMs;
    sig.lastAdvanceAt = null;
    sig.lastAdvanceValue = null;
    sig.everAdvanced = false;
  }

  // timestamp 推进跟踪：按段校验速率（依据见文件头），返回本帧是否
  // 构成推进证据。首次出现/回退/抖动/慢爬都不算推进。
  function _trackTimestamp(value, nowMs, wallNowMs) {
    if (value === null) { _markAbsent(ts, nowMs); return false; }
    var vSec = Math.abs(value) > 1e12 ? value / 1000 : value;
    if (ts.value === null) {
      ts.value = value; ts.valueSec = vSec; ts.firstSeenAt = nowMs;
      ts.peak = vSec; ts.anchorValue = vSec; ts.anchorAt = nowMs;
      return false;
    }
    // 墓碑重现：基线/锚点/冻结计时全部续用（同值续算冻结，推进值
    // 按段速率校验，缺席时长计入段长），只清缺席标记。
    ts.absentSince = null;
    var prevSec = ts.valueSec;
    ts.value = value; ts.valueSec = vSec;
    if (vSec < prevSec) {
      // 时钟回退：额度内按数据源切换/重启处理（新基线重新校验）；
      // 额度外下探不许下移段锚点（R4：否则回收到高水位+ε 的段
      // 增量含下探幅度，净慢爬虚增段速率），高水位保留，
      // toggling 回旧值不算推进。锚点与锚点时刻都不动，回收
      // 增量只按越过锚点/高水位的新领地计。
      if (_rollbackAllowed(ts, nowMs, prevSec, TS_RATE_MIN)) {
        _applyRollback(ts, nowMs, vSec);
        ts.peak = vSec;
        ts.anchorValue = vSec; ts.anchorAt = nowMs;
      } else {
        ts.monotonicSince = null;
        ts.monotonicStartValue = null;
      }
      return false;
    }
    if (vSec === prevSec) { _noteFrozenFrame(ts, nowMs); return false; } // 冻结帧，段锚点不动
    _noteIncrease(ts, nowMs, vSec);
    var elapsedMs = nowMs - ts.anchorAt;
    var deltaSec = vSec - ts.anchorValue;
    var rate = elapsedMs > 0 ? deltaSec / (elapsedMs / 1000) : 0;
    var wallAgeSec = (typeof wallNowMs === 'number' && Number.isFinite(wallNowMs) && vSec > 1e9)
      ? wallNowMs / 1000 - vSec : null;
    var validated = elapsedMs >= TS_SEGMENT_MIN_MS && deltaSec > 0 &&
      rate >= TS_RATE_MIN && vSec > ts.peak &&
      _netRateOk(ts, nowMs, vSec, TS_RATE_MIN) &&
      // 墙钟仍过期时跳变追赶不算自愈，须约真实速率持续推进（文件头）。
      !(wallAgeSec !== null && wallAgeSec * 1000 > thresholdMs && rate > TS_SKEW_RATE_MAX);
    if (vSec > ts.peak) ts.peak = vSec;
    if (validated) {
      ts.everAdvanced = true; ts.lastAdvanceAt = nowMs;
      ts.lastAdvanceValue = vSec;
      ts.anchorValue = vSec; ts.anchorAt = nowMs;
      return true;
    }
    if (elapsedMs >= TS_SEGMENT_FAIL_MS) {
      // 本段速率不达标（抖动/慢爬/跳变追赶）：换段重测，活链路恢复
      // 推进后下一段即可自愈，假推进则每段都过不了。锚点不许低于
      // 高水位（R4：下探后小增触发换段也不许把锚点埋到高水位下，
      // 否则随后回收的段增量仍含下探幅度）。
      ts.anchorValue = Math.max(vSec, ts.peak); ts.anchorAt = nowMs;
    }
    return false;
  }

  // scene.t_us 推进跟踪：按段校验速率（≥0.01 倍实时，依据见文件头）
  // 且单调递增越过高水位才算推进，µs 级慢爬不算；重启回退只许
  // 一次（持续单调超阈值才恢复额度）且须跌破高水位一半，回退后
  // 须重新递增。段锚点在验证通过/段失败满 1s/回退时更新。
  function _trackTus(value, nowMs) {
    if (value === null) { _markAbsent(tus, nowMs); return false; }
    if (tus.value === null) {
      tus.value = value; tus.firstSeenAt = nowMs; tus.peak = value;
      tus.anchorValue = value; tus.anchorAt = nowMs;
      return false;
    }
    // 墓碑重现：基线/锚点/冻结计时续用（同值续算冻结，推进值按段
    // 速率校验且缺席时长计入段长），只清缺席标记。
    tus.absentSince = null;
    var prev = tus.value;
    tus.value = value;
    if (value === prev) { _noteFrozenFrame(tus, nowMs); return false; }
    if (value < prev) {
      if (value < tus.peak / 2 &&
          _rollbackAllowed(tus, nowMs, prev, TUS_RATE_MIN_US_PER_SEC)) {
        _applyRollback(tus, nowMs, value);
        tus.peak = value;
        tus.anchorValue = value; tus.anchorAt = nowMs;
      } else {
        // 非额度下探不许下移段锚点（R4）：锚点/锚点时刻都不动，
        // 回收到高水位+ε 的段增量只剩 ε，下探-回收净慢爬过不了
        // 速率下限；合法小幅时钟修正后真推进越过高水位仍可自愈。
        tus.monotonicSince = null;
        tus.monotonicStartValue = null;
      }
      return false;
    }
    // value > prev：递增。持续单调窗与段速率校验分开记——慢爬
    // 也算单调窗时长，但额度恢复另有增量门槛（见 _rollbackAllowed），
    // 慢爬本身更不算推进证据。
    _noteIncrease(tus, nowMs, value);
    var elapsedMs = nowMs - tus.anchorAt;
    var deltaUs = value - tus.anchorValue;
    var rateUsPerSec = elapsedMs > 0 ? deltaUs / (elapsedMs / 1000) : 0;
    var validated = elapsedMs >= TUS_SEGMENT_MIN_MS && deltaUs > 0 &&
      rateUsPerSec >= TUS_RATE_MIN_US_PER_SEC && value > tus.peak &&
      _netRateOk(tus, nowMs, value, TUS_RATE_MIN_US_PER_SEC);
    if (value > tus.peak) tus.peak = value;
    if (validated) {
      tus.everAdvanced = true; tus.lastAdvanceAt = nowMs;
      tus.lastAdvanceValue = value;
      tus.anchorValue = value; tus.anchorAt = nowMs;
      return true;
    }
    if (elapsedMs >= TUS_SEGMENT_FAIL_MS) {
      // 本段速率不达标（慢爬/冻结后小步恢复）：换段重测，真推进
      // 下一段即可自愈，慢爬则每段都过不了。锚点不许低于高水位
      // （R4：下探后小增触发换段也不许埋锚点，回收增量只计
      // 越过高水位的新领地）。
      tus.anchorValue = Math.max(value, tus.peak); tus.anchorAt = nowMs;
    }
    // 其余情形（慢爬 / 回到旧高水位）都不算推进，冻结计时继续走，
    // 超阈值判 stale。
    return false;
  }

  // 信号冻结时长（ms）：自最近一次推进（从未推进则自首次出现）起
  // 值一直未变的时长。从未出现返回 null；缺席超过宽限后墓碑不再
  // 计入冻结判读（另一信号可独立报 live），宽限内照常计入——
  // 冻结信号消失不许洗掉陈旧证据。
  function _frozenMs(sig, nowMs) {
    if (sig.value === null) return null;
    if (_absentBeyondGrace(sig, nowMs)) return null;
    // 推进中消失的信号缺席期不计冻结（合法移除/低频在场，R4）；
    // 同值重现时 absentSince 已清，冻结按 lastAdvanceAt 续算，
    // 缺席期一并计入——放宽只免缺席帧闪烁，不洗重现证据。
    if (_absentWasAdvancing(sig)) return null;
    var since = sig.lastAdvanceAt !== null ? sig.lastAdvanceAt : sig.firstSeenAt;
    return Math.max(0, nowMs - since);
  }

  function _result(nextState, reason, dataAgeSec, advanced, extra, nowMs) {
    state = nextState;
    if (typeof nowMs === 'number') lastResultAt = nowMs;
    lastResult = {
      state: nextState,
      reason: reason,
      // 数据年龄（秒）：各证据取最大者，UI 显示「陈旧 Xs」用；无证据为 null。
      dataAgeSec: dataAgeSec,
      advanced: !!advanced,
      // 本地超时计时只许被真正推进、且结论为 live 的新数据重置。
      // 陈旧/重复/冻结帧、demo、unknown 一律不重置——这是 D1 的机制修复点。
      shouldResetTimeout: nextState === 'live' && !!advanced,
      thresholdMs: thresholdMs,
    };
    if (extra) {
      for (var k in extra) lastResult[k] = extra[k];
    }
    return lastResult;
  }

  // 无信号帧（null/非对象/空拓扑）共用口径：证据缺席不是数据变新鲜，
  // 已判 stale/disconnected/demo 时保留原判读（年龄继续增长），
  // 不许洗回 unknown；尚无判读时报 unknown，静默超阈值转 stale。
  function _noSignalResult(nowMs, sample) {
    if (state === 'stale' || state === 'disconnected' || state === 'demo') {
      var prevAge = lastResult && lastResult.dataAgeSec;
      var grown = (typeof prevAge === 'number' && lastResultAt !== null)
        ? prevAge + Math.max(0, nowMs - lastResultAt) / 1000 : prevAge;
      return _result(state, lastResult ? lastResult.reason : 'no-advance',
        typeof grown === 'number' ? grown : (sample ? sample.ageSec : null), false,
        { sample: sample || null,
          reasons: lastResult && lastResult.reasons ? lastResult.reasons : undefined }, nowMs);
    }
    if (awaitingSince === null && firstFrameAt === null) awaitingSince = nowMs;
    if (awaitingSince !== null && nowMs - awaitingSince > thresholdMs) {
      return _result('stale', 'no-data', (nowMs - awaitingSince) / 1000, false,
        { sample: sample || null, reasons: ['no-data'] }, nowMs);
    }
    return _result('unknown', sample ? 'no-freshness-signal' : 'no-data',
      sample ? sample.ageSec : null, false, { sample: sample || null }, nowMs);
  }

  function observe(d, nowMs, wallNowMs) {
    var sample = extractFreshnessSample(d);
    if (!sample) return _noSignalResult(nowMs, null);
    if (sample.source === 'demo') {
      // 演示数据不参与 live 判读，也不留推进基线：切回真链路时
      // 必须重新观察推进，不能拿 demo 时刻的基线冒充。
      _resetSignals();
      awaitingSince = null;
      return _result('demo', 'demo', null, false, { sample: sample }, nowMs);
    }
    if (firstFrameAt === null) firstFrameAt = nowMs;
    awaitingSince = null;

    var tsAdvanced = _trackTimestamp(sample.timestampRaw, nowMs, wallNowMs);
    var tusAdvanced = _trackTus(sample.sceneTus, nowMs);
    var advanced = tsAdvanced || tusAdvanced;
    if (advanced) lastAdvanceAt = nowMs;

    var reasons = [];
    var ageEvidenceSec = null;
    function _evidence(sec) {
      if (sec !== null && Number.isFinite(sec)) {
        ageEvidenceSec = ageEvidenceSec === null ? sec : Math.max(ageEvidenceSec, sec);
      }
    }

    // 1) 后端自报陈旧：直接采信（取更严者）。后端自报不陈旧不作数，
    //    还要过下面全部前端独立证据。
    if (sample.backendStale === true) {
      reasons.push('backend-stale');
      _evidence(sample.ageSec);
    }
    // 2) 后端给的数据年龄超阈值：哪怕 stale:false 也是陈旧。
    if (sample.ageSec !== null && sample.ageSec * 1000 > thresholdMs) {
      reasons.push('age-sec');
      _evidence(sample.ageSec);
    }
    // 3) 任一在场信号冻结超阈值：timestamp 与 scene.t_us 都要在场时
    //    都推进。monitor 活着、仿真死了时 timestamp 会推进而 t_us
    //    冻结——那正是「界面在动、场景是尸体」的假活，必须判陈旧。
    var tsFrozen = _frozenMs(ts, nowMs);
    var tusFrozen = _frozenMs(tus, nowMs);
    if (tsFrozen !== null && tsFrozen > thresholdMs) {
      reasons.push('timestamp-frozen');
      _evidence(tsFrozen / 1000);
    }
    if (tusFrozen !== null && tusFrozen > thresholdMs) {
      reasons.push('scene-tus-frozen');
      _evidence(tusFrozen / 1000);
    }
    // 4) 首帧墙钟年龄：timestamp 是 epoch 且已老于阈值、且该信号
    //    从未推进过 → 残留数据当场判陈旧，不等冻结窗走完。
    //    一旦观察到 timestamp 推进（哪怕墙钟年龄仍大，如后端时钟
    //    偏斜），墙钟证据作废，以推进为准，避免偏斜时钟误杀活链路。
    if (sample.timestampSec !== null && !ts.everAdvanced &&
        typeof wallNowMs === 'number' && Number.isFinite(wallNowMs)) {
      var wallAgeSec = wallNowMs / 1000 - sample.timestampSec;
      if (wallAgeSec * 1000 > thresholdMs) {
        reasons.push('timestamp-old');
        _evidence(wallAgeSec);
      }
    }

    if (reasons.length > 0) {
      // 已判陈旧时年龄只增不减：新一帧的弱证据（如冻结 5s）不能把
      // 之前更强的年龄证据（如墙钟过期 3600s）冲小。
      if (state === 'stale' && lastResult &&
          typeof lastResult.dataAgeSec === 'number' && lastResultAt !== null) {
        _evidence(lastResult.dataAgeSec + Math.max(0, nowMs - lastResultAt) / 1000);
      }
      if (ageEvidenceSec === null && lastAdvanceAt !== null) {
        ageEvidenceSec = Math.max(0, (nowMs - lastAdvanceAt) / 1000);
      }
      return _result('stale', reasons.join('+'), ageEvidenceSec, advanced,
        { sample: sample, reasons: reasons }, nowMs);
    }

    // 无陈旧证据，但也要有推进证据才许报 live：
    // 本帧是否带信号（不是历史上有没有）：空拓扑帧不带任何信号。
    var hasSignal = sample.timestampRaw !== null || sample.sceneTus !== null;
    if (!hasSignal) return _noSignalResult(nowMs, sample);
    // 在场信号须各自有推进证据才报 live：任一在场信号自始未推进
    // （如 timestamp 推进、t_us 冻结）只报 unknown 校验中，冻结超
    // 阈值由上面判 stale——不留单信号假绿窗。缺席信号同理：曾在场
    // 的墓碑在缺席宽限内仍阻挡单信号报 live（冻结/未推进信号消失
    // 不许让另一信号单独报绿），缺席超过宽限才放行；从未出现的
    // 信号不阻挡（单信号数据源合法）。
    var tsOk = sample.timestampRaw !== null ? ts.everAdvanced
      : !_absentBlocksLive(ts, nowMs);
    var tusOk = sample.sceneTus !== null ? tus.everAdvanced
      : !_absentBlocksLive(tus, nowMs);
    if (!tsOk || !tusOk) {
      return _result('unknown', 'awaiting-advance', sample.ageSec, false,
        { sample: sample }, nowMs);
    }
    return _result('live', 'advancing', sample.ageSec, advanced,
      { sample: sample }, nowMs);
  }

  /**
   * 本地时钟判读（无新帧时由定时器调用）。
   * connected === false → disconnected（链路断开，优先于陈旧）；
   * demo 不受 tick 影响；已判 stale 时只刷新年龄；
   * live/unknown 超过阈值没有任何推进 → stale（静默冻结）。
   */
  function tick(nowMs, connected) {
    if (state === 'demo') return lastResult;
    if (connected === false) {
      var discAge = lastAdvanceAt !== null
        ? Math.max(0, (nowMs - lastAdvanceAt) / 1000)
        : (firstFrameAt !== null ? Math.max(0, (nowMs - firstFrameAt) / 1000) : null);
      return _result('disconnected', 'link-down', discAge, false, null, nowMs);
    }
    if (firstFrameAt === null) {
      // reset/连接后 SSE 通但静默无首帧：从起始时刻计时，超阈值判
      // stale，不许永久 unknown。起始时刻未记时以首次 tick 为准。
      if (awaitingSince === null) awaitingSince = nowMs;
      if (nowMs - awaitingSince > thresholdMs) {
        return _result('stale', 'no-data', (nowMs - awaitingSince) / 1000,
          false, { reasons: ['no-data'] }, nowMs);
      }
      return _result('unknown', 'no-data', null, false, null, nowMs);
    }
    var sinceAdvance = lastAdvanceAt !== null ? lastAdvanceAt : firstFrameAt;
    var silentMs = nowMs - sinceAdvance;
    if (silentMs > thresholdMs) {
      var prevAge = lastResult && lastResult.dataAgeSec;
      // 已有年龄证据（如墙钟过期 3600s）时随本地时钟继续增长，不冻结显示。
      var grownAge = (typeof prevAge === 'number' && lastResultAt !== null)
        ? prevAge + Math.max(0, nowMs - lastResultAt) / 1000 : 0;
      var ageSec = Math.max(silentMs / 1000, grownAge);
      return _result('stale',
        state === 'stale' && lastResult ? lastResult.reason : 'no-advance',
        ageSec, false,
        { reasons: lastResult && lastResult.reasons ? lastResult.reasons : ['no-advance'] }, nowMs);
    }
    return lastResult || _result('unknown', 'awaiting-advance', null, false, null, nowMs);
  }

  function markDisconnected(nowMs) {
    return tick(nowMs, false);
  }

  function reset(nowMs) {
    _resetSignals();
    state = 'unknown';
    lastResult = null;
    lastResultAt = null;
    awaitingSince = typeof nowMs === 'number' ? nowMs : null;
  }

  // 连接开始（尚无首帧）记起始时刻，供静默超时判读；已有数据时不
  // 覆盖（如 SSE 270s 无感续订不重置判读）。
  function markConnecting(nowMs) {
    if (firstFrameAt === null && awaitingSince === null &&
        typeof nowMs === 'number') awaitingSince = nowMs;
  }

  return {
    observe: observe,
    tick: tick,
    markDisconnected: markDisconnected,
    markConnecting: markConnecting,
    reset: reset,
    getState: function () { return state; },
    getLastResult: function () { return lastResult; },
    getLastAdvanceAt: function () { return lastAdvanceAt; },
    thresholdMs: thresholdMs,
  };
}

/** 数据年龄的人话格式：12秒 / 2分05秒 / 1小时03分。null → ''。 */
export function formatDataAge(ageSec) {
  if (typeof ageSec !== 'number' || !Number.isFinite(ageSec) || ageSec < 0) return '';
  var s = Math.round(ageSec);
  if (s < 60) return s + '秒';
  if (s < 3600) return Math.floor(s / 60) + '分' + String(s % 60).padStart(2, '0') + '秒';
  /* R12 年龄封顶文案：≥24 小时只报「24小时以上」，不让
   * 残留链年龄涨成三位数小时顶爆 HUD/HMI 五处标签；
   * 五处同走本函数，封顶后仍同帧同文案。 */
  if (s >= 86400) return '24小时以上';
  return Math.floor(s / 3600) + '小时' + String(Math.floor((s % 3600) / 60)).padStart(2, '0') + '分';
}

/** reason 码 → 人话（UI 详情行与 pill title 共用一处）。 */
export function freshnessReasonText(reason) {
  var map = {
    'advancing': 'timestamp 与仿真时钟推进中',
    'backend-stale': '后端自报数据陈旧',
    'age-sec': '数据年龄超阈值',
    'timestamp-frozen': 'timestamp 未有效推进',
    'scene-tus-frozen': '仿真时钟 t_us 未有效推进',
    'timestamp-old': 'timestamp 已过期',
    'no-advance': '超时未收到推进的新数据',
    'link-down': '连接断开',
    'awaiting-advance': '校验数据推进中',
    'no-freshness-signal': '载荷无新鲜度信号',
    'no-data': '超时未收到数据',
    'demo': '演示数据，非实时链路',
  };
  return String(reason || '').split('+').map(function (r) {
    return map[r] || r;
  }).join(' · ');
}
