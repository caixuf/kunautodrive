/**
 * PerfMonitor.js — 可视化模块级 PHM（健康管理）监控
 *
 * 为什么需要独立 watchdog：
 *   自动降级若放在 requestAnimationFrame 循环里，一旦 GPU 被后处理/阴影
 *   卡死，rAF 回调被节流到几乎不触发 → 降级逻辑永远执行不到 → 卡死不可恢复。
 *   本模块用独立的 setInterval 定时器（1s）做降级看门狗，即使 rAF 只剩 2fps
 *   也能采样到真实帧率并主动降档，直到渲染恢复。
 *
 * 档位阶梯：high → medium → low → ultra（ultra 再压低渲染分辨率，最后兜底）。
 * 用户手动选的档位是「上限（ceiling）」：PHM 只能在上限以下自动降档，
 * 帧率恢复后也只能自动升回上限，绝不越过用户选择。
 *
 * 迟滞口径（PhmController 纯状态机，可单测）：
 *   - 降档：fps < 30 连续 3 个 1s 窗口 → 降一档；
 *   - 升档：fps > 55 连续 10 个窗口，且距上次降档 ≥15s → 升一档；
 *   - 30~55 之间为死区：既不降也不升，计数清零，杜绝临界抖动反复切档；
 *   - 暖机 6s、页面隐藏、3D 不可见（主动降帧）、手动暂停期间不参与判定。
 * 升档阈值（55）远高于降档阈值（30）+ 升档窗口数（10）远多于降档（3），
 * 是刻意的不对称：卡顿时快速自救，恢复时保守确认，避免「降了又升、升了又降」。
 *
 * 上报：每窗口把 {fps, frames, drawCalls, jank} 交给 onReport 回调，
 * 由上层 POST 到后端 /api/vis/health，让监控系统能感知可视化健康。
 */

export const PERF_TIER_LADDER = Object.freeze(['ultra', 'low', 'medium', 'high']);

/** PHM 阈值单一真相源：main.js 不再手写一份 30/55/3/10/15000。 */
export const PHM_DEFAULTS = Object.freeze({
  lowFps: 30, highFps: 55, downgradeWindows: 3, upgradeWindows: 10,
  upgradeCooldownMs: 15000, warmupMs: 6000,
});

/** 档位在阶梯中的序号（越大画质越高）；非法档位返回 -1。 */
export function perfTierRank(tier) {
  return PERF_TIER_LADDER.indexOf(tier);
}

/**
 * PHM 降档/升档纯状态机。sample() 输入一个采样窗口，输出动作或 null。
 * 不碰 DOM/定时器，时钟由调用方注入（nowMs），可确定性单测。
 */
export class PhmController {
  constructor({ lowFps = PHM_DEFAULTS.lowFps, highFps = PHM_DEFAULTS.highFps,
                downgradeWindows = PHM_DEFAULTS.downgradeWindows,
                upgradeWindows = PHM_DEFAULTS.upgradeWindows,
                upgradeCooldownMs = PHM_DEFAULTS.upgradeCooldownMs,
                warmupMs = PHM_DEFAULTS.warmupMs } = {}) {
    this.lowFps = lowFps;
    this.highFps = highFps;
    this.downgradeWindows = downgradeWindows;
    this.upgradeWindows = upgradeWindows;
    this.upgradeCooldownMs = upgradeCooldownMs;
    this.warmupMs = warmupMs;
    this._consecutiveLow = 0;
    this._consecutiveHigh = 0;
    this._lastDowngradeMs = -Infinity;
    this._startedMs = null;
    this._graceUntilMs = -Infinity;
    this.jankWindows = 0;
  }

  reset(nowMs) {
    this._consecutiveLow = 0;
    this._consecutiveHigh = 0;
    this._graceUntilMs = -Infinity;
    this._lastDowngradeMs = -Infinity;
    this.jankWindows = 0;
    this._startedMs = Number.isFinite(nowMs) ? nowMs : null;
  }

  /** 用户改档/改上限后调用：清计数 + 短宽限。旧实现计数残留——在
   * ultra 攒满的低帧计数会在用户手动升档后第一窗就把档位打回去，
   * 在上限攒满的高帧计数会在降档后绕过迟滞立刻升回。 */
  resetCounts(nowMs, graceMs = 2000) {
    this._consecutiveLow = 0;
    this._consecutiveHigh = 0;
    if (Number.isFinite(nowMs) && Number.isFinite(graceMs) && graceMs > 0) {
      this._graceUntilMs = nowMs + graceMs;
    }
  }

  /** 当前计数快照（状态读数用，不改变状态）。 */
  snapshot() {
    return {
      consecutiveLow: this._consecutiveLow,
      consecutiveHigh: this._consecutiveHigh,
      lowFps: this.lowFps,
      highFps: this.highFps,
      downgradeWindows: this.downgradeWindows,
      upgradeWindows: this.upgradeWindows,
      upgradeCooldownMs: this.upgradeCooldownMs,
      jankWindows: this.jankWindows,
    };
  }

  /**
   * @param {object} s
   * @param {number} s.fps        本窗口帧率
   * @param {number} s.nowMs      当前时刻（performance.now 口径）
   * @param {string} s.tier       当前生效档位
   * @param {string} s.ceiling    用户选定的上限档位
   * @param {boolean} [s.active]  3D 是否可见参与判定（默认 true）
   * @param {boolean} [s.paused]  是否暂停自动调档
   * @param {boolean} [s.hidden]  页面是否隐藏（rAF 被浏览器暂停）
   * @returns {null|{action:'downgrade'|'upgrade', from:string, to:string, fps:number, reason:string}}
   */
  sample({ fps, nowMs, tier, ceiling, active = true, paused = false, hidden = false }) {
    if (this._startedMs === null && Number.isFinite(nowMs)) this._startedMs = nowMs;
    if (paused || !active || hidden) {
      this._consecutiveLow = 0;
      this._consecutiveHigh = 0;
      return null;
    }
    if (Number.isFinite(nowMs) && nowMs < this._graceUntilMs) {
      this._consecutiveLow = 0;
      this._consecutiveHigh = 0;
      return null;
    }
    if (Number.isFinite(nowMs) && this._startedMs !== null &&
        nowMs - this._startedMs < this.warmupMs) {
      this._consecutiveLow = 0;
      this._consecutiveHigh = 0;
      return null;
    }
    const rank = perfTierRank(tier);
    const ceilRank = perfTierRank(ceiling);
    if (rank < 0 || ceilRank < 0 || !Number.isFinite(fps)) return null;

    if (fps < this.lowFps) {
      this._consecutiveHigh = 0;
      this.jankWindows++;
      /* 已到最低档：计数清零不累积（到界封顶），否则残留计数在
       * 用户升档/改上限后一窗即触发误降。 */
      if (rank === 0) { this._consecutiveLow = 0; return null; }
      this._consecutiveLow = Math.min(this._consecutiveLow + 1, this.downgradeWindows);
      if (this._consecutiveLow >= this.downgradeWindows && rank > 0) {
        this._consecutiveLow = 0;
        this._lastDowngradeMs = Number.isFinite(nowMs) ? nowMs : 0;
        return {
          action: 'downgrade', from: tier, to: PERF_TIER_LADDER[rank - 1], fps,
          reason: `fps ${fps.toFixed(0)} < ${this.lowFps} 连续 ${this.downgradeWindows} 窗口`,
        };
      }
      return null;
    }

    if (fps > this.highFps) {
      this._consecutiveLow = 0;
      /* 已达上限：高帧计数清零不累积，防降档后绕过 10 窗迟滞升回。 */
      if (rank >= ceilRank) { this._consecutiveHigh = 0; return null; }
      this._consecutiveHigh = Math.min(this._consecutiveHigh + 1, this.upgradeWindows);
      const cooled = !Number.isFinite(nowMs) ||
        nowMs - this._lastDowngradeMs >= this.upgradeCooldownMs;
      if (this._consecutiveHigh >= this.upgradeWindows && cooled && rank < ceilRank) {
        this._consecutiveHigh = 0;
        return {
          action: 'upgrade', from: tier, to: PERF_TIER_LADDER[rank + 1], fps,
          reason: `fps ${fps.toFixed(0)} > ${this.highFps} 连续 ${this.upgradeWindows} 窗口且冷却已过`,
        };
      }
      return null;
    }

    /* 死区（lowFps ≤ fps ≤ highFps）：不降不升，计数清零防临界累积抖动。 */
    this._consecutiveLow = 0;
    this._consecutiveHigh = 0;
    return null;
  }
}

export class PerfMonitor {
  /**
   * @param {object}   opts
   * @param {number}   opts.windowMs          采样窗口（默认 1000ms）
   * @param {Function} opts.getTierState      () => ({tier, ceiling}) 当前档位与上限
   * @param {Function} opts.onTierChange      PHM 动作回调 (action) => void
   * @param {Function} opts.onDowngrade       兼容旧回调 (fps) => void
   * @param {Function} opts.onReport          上报回调 (stats) => void
   * 其余阈值参数透传 PhmController。
   */
  constructor({ windowMs = 1000, getTierState = null, onTierChange = null,
                onDowngrade = null, onReport = null, ...phmOpts } = {}) {
    this._windowMs = windowMs;
    this._getTierState = getTierState;
    this._onTierChange = onTierChange;
    this._onDowngrade = onDowngrade;
    this._onReport = onReport;
    this._phm = new PhmController(phmOpts);

    this._frames = 0;
    this._windowStart = 0;
    this._timer = null;
    this._paused = false;
    this._active = true;
    this._fps = 0;
    this._drawCalls = 0;
  }

  tickFrame() { this._frames++; }
  frameCount() { return this._frames; }
  pause() { this._paused = true; }
  resume() { this._paused = false; }
  isPaused() { return this._paused; }

  /** 3D 不可见（主动降帧省 GPU）时置 false，不计入低帧误降画质。 */
  setActive(active) { this._active = !!active; }
  isActive() { return this._active; }

  /** 用户改档/改上限：PHM 计数重置 + 短宽限（见 PhmController）。 */
  notifyTierConfigChange(graceMs = 2000) {
    this._phm.resetCounts(performance.now(), graceMs);
  }

  /** 上报用 draw calls（渲染循环每帧写入最近一帧真值）。 */
  setDrawCalls(n) { if (Number.isFinite(n)) this._drawCalls = n; }

  start() {
    if (this._timer) return;
    this._windowStart = performance.now();
    this._phm.reset(this._windowStart);
    this._timer = setInterval(() => this._onWindow(), this._windowMs);
  }

  dispose() {
    if (this._timer) { clearInterval(this._timer); this._timer = null; }
  }

  getFps() { return this._fps; }
  snapshot() {
    return { fps: this._fps, paused: this._paused, active: this._active, ...this._phm.snapshot() };
  }

  _onWindow() {
    const now = performance.now();
    const elapsed = (now - this._windowStart) / 1000;
    const frames = this._frames;
    this._frames = 0;
    this._windowStart = now;

    const fps = elapsed > 0 ? frames / elapsed : 0;
    this._fps = fps;

    if (this._onReport) {
      /* 非活跃/隐藏/暂停也上报但带标志：隐藏页 fps≈0 是 rAF 暂停
       * 不是性能崩塌，后端必须能区分，不许把 0fps 当真卡顿。 */
      this._onReport({
        fps, frames, drawCalls: this._drawCalls, jank: this._phm.jankWindows,
        active: this._active, paused: this._paused,
        hidden: typeof document !== 'undefined' && !!document.hidden,
      });
    }

    const state = this._getTierState ? this._getTierState() : null;
    if (!state) return;
    const action = this._phm.sample({
      fps, nowMs: now, tier: state.tier, ceiling: state.ceiling,
      active: this._active, paused: this._paused,
      hidden: typeof document !== 'undefined' && !!document.hidden,
    });
    if (!action) return;
    if (this._onTierChange) this._onTierChange(action);
    else if (action.action === 'downgrade' && this._onDowngrade) this._onDowngrade(action.fps);
  }
}

/**
 * 健康上报失败计数（纯状态机）：fetch 失败不许静默吞掉——计数、
 * 限频告警（默认 60s 最多 warn 一次，带累计次数），成功清零。
 */
export class ReportFailureTracker {
  constructor({ warnIntervalMs = 60000 } = {}) {
    this._warnIntervalMs = warnIntervalMs;
    this._failures = 0;
    this._totalFailures = 0;
    this._lastWarnMs = -Infinity;
    this._lastError = null;
  }
  /** @returns {boolean} 本次是否应输出告警 */
  recordFailure(nowMs, err) {
    this._failures++;
    this._totalFailures++;
    this._lastError = err ? String(err.message || err) : 'unknown';
    const now = Number.isFinite(nowMs) ? nowMs : 0;
    if (now - this._lastWarnMs >= this._warnIntervalMs) {
      this._lastWarnMs = now;
      return true;
    }
    return false;
  }
  recordSuccess() { this._failures = 0; this._lastError = null; }
  reset() {
    this._failures = 0; this._totalFailures = 0;
    this._lastWarnMs = -Infinity; this._lastError = null;
  }
  snapshot() {
    return {
      consecutiveFailures: this._failures,
      totalFailures: this._totalFailures,
      lastError: this._lastError,
    };
  }
}
