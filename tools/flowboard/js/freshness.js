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
// ═══════════════════════════════════════════════════════════════

export var FRESHNESS_STALE_THRESHOLD_MS = 3500;

function _num(v) {
  var n = Number(v);
  return Number.isFinite(n) ? n : null;
}

/**
 * 从拓扑载荷提取新鲜度样本。只读判读需要的字段，不改载荷。
 * timestamp 可能是 epoch 秒（flowmond 实测 1797583839.53）或毫秒；
 * 归一化为秒供墙钟年龄计算，原始值另存供推进比较（不假设单位）。
 * scene.t_us 在 metrics.scene.t_us（SSE 侧正则提取的同一位置）。
 */
export function extractFreshnessSample(d) {
  if (!d || typeof d !== 'object') return null;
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
  return { value: null, firstSeenAt: null, lastAdvanceAt: null, everAdvanced: false };
}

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

  function _resetSignals() {
    ts = _signal(); tus = _signal();
    lastAdvanceAt = null; firstFrameAt = null;
  }

  // 记录一个信号的本帧值，返回本帧是否推进。
  // 首次出现不算推进（没有对照）；值变化（含 t_us 因场景重启回退、
  // timestamp 因新数据源跳变）算推进——冻结的定义是「不变」，不是
  // 「必须单调递增」，新一轮运行的时钟回退是活数据而非陈旧。
  function _track(sig, value, nowMs) {
    if (value === null) return false;
    if (sig.value === null) {
      sig.value = value; sig.firstSeenAt = nowMs;
      return false;
    }
    if (value !== sig.value) {
      sig.value = value; sig.lastAdvanceAt = nowMs; sig.everAdvanced = true;
      return true;
    }
    return false;
  }

  // 信号冻结时长（ms）：自最近一次推进（从未推进则自首次出现）起
  // 值一直未变的时长。信号缺席返回 null。
  function _frozenMs(sig, nowMs) {
    if (sig.value === null) return null;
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

  function observe(d, nowMs, wallNowMs) {
    var sample = extractFreshnessSample(d);
    if (!sample) {
      return _result('unknown', 'no-data', null, false, null, nowMs);
    }
    if (sample.source === 'demo') {
      // 演示数据不参与 live 判读，也不留推进基线：切回真链路时
      // 必须重新观察推进，不能拿 demo 时刻的基线冒充。
      _resetSignals();
      return _result('demo', 'demo', null, false, { sample: sample }, nowMs);
    }
    if (firstFrameAt === null) firstFrameAt = nowMs;

    var tsAdvanced = _track(ts, sample.timestampRaw, nowMs);
    var tusAdvanced = _track(tus, sample.sceneTus, nowMs);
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
    if (!hasSignal && state === 'stale') {
      // 无信号帧（后端偶发下发空拓扑：无 timestamp/t_us）不许把已判
      // 陈旧洗回 unknown——证据缺席不是数据变新鲜了。
      var prevAge = lastResult && lastResult.dataAgeSec;
      var grown = (typeof prevAge === 'number' && lastResultAt !== null)
        ? prevAge + Math.max(0, nowMs - lastResultAt) / 1000 : prevAge;
      return _result('stale', lastResult ? lastResult.reason : 'no-advance',
        typeof grown === 'number' ? grown : sample.ageSec, false,
        { sample: sample, reasons: lastResult && lastResult.reasons ? lastResult.reasons : ['no-advance'] }, nowMs);
    }
    if (!hasSignal) {
      // 载荷不带 timestamp/t_us：只有后端自报可依，不足以报绿。
      return _result('unknown', 'no-freshness-signal', sample.ageSec, false,
        { sample: sample }, nowMs);
    }
    if (!ts.everAdvanced && !tus.everAdvanced) {
      // 首帧宽限窗：还没观察到任何推进。年龄/墙钟都新鲜也只报
      // unknown（校验中），下一帧推进即转 live，冻结则在阈值后转 stale。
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

  function reset() {
    _resetSignals();
    state = 'unknown';
    lastResult = null;
    lastResultAt = null;
  }

  return {
    observe: observe,
    tick: tick,
    markDisconnected: markDisconnected,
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
  return Math.floor(s / 3600) + '小时' + String(Math.floor((s % 3600) / 60)).padStart(2, '0') + '分';
}

/** reason 码 → 人话（UI 详情行与 pill title 共用一处）。 */
export function freshnessReasonText(reason) {
  var map = {
    'advancing': 'timestamp 与仿真时钟推进中',
    'backend-stale': '后端自报数据陈旧',
    'age-sec': '数据年龄超阈值',
    'timestamp-frozen': 'timestamp 未推进',
    'scene-tus-frozen': '仿真时钟 t_us 未推进',
    'timestamp-old': 'timestamp 已过期',
    'no-advance': '超时未收到推进的新数据',
    'link-down': '连接断开',
    'awaiting-advance': '校验数据推进中',
    'no-freshness-signal': '载荷无新鲜度信号',
    'no-data': '尚无数据',
    'demo': '演示数据，非实时链路',
  };
  return String(reason || '').split('+').map(function (r) {
    return map[r] || r;
  }).join(' · ');
}
