/**
 * DeadReckon.js — Single source of truth for dead reckoning in FlowBoard
 *
 * Step 2 重构：从 tools/flowboard/js/deadreckon.js 移到 vis/core/，
 * 算法零改动。原 deadreckon.js 将在 Phase 4 清理时删除。
 *
 * 流畅专题：扩展为多实体。ego 仍走 `_dr` 单例（2D renderer 直接读
 * _dr.smooth*），新增 `_entities` Map 支持 NPC 插值。SSE 5Hz 数据 vs
 * 60fps 渲染：NPC 原先每帧直接 snap 到最新真值，导致 ~200ms 一次的跳变；
 * 现在每帧对平滑状态做指数 lerp + 速度外推，与 ego 一致。
 *
 * Pipeline:
 *   updateDeadReckon(x, z, speed, heading)        ← ego SSE tick (app.js sync2DTarget)
 *   updateEntityDeadReckon(id, x, y, v, h)        ← NPC SSE tick (SceneDirector.update)
 *   tickDeadReckon() / tickEntityDeadReckon(now)  ← 每动画帧 (SceneDirector.tickAnimation)
 *   getDeadReckonState() / getEntitySmooth(id)    ← 3D / 2D renderers 读
 *
 * Coordinate system (matches sim_world_node / monitor_node):
 *   X = forward (m), Z = lateral (m), heading = radians, speed = m/s.
 * 注意：ego 的第 2 参数 z 实际是 sim 的横向 y；entity 同理第 2 参数 = 横向 y。
 *
 * Frame-rate-independent smoothing:
 *   smooth += (target - smooth) * (1 - exp(-lambda * dt))
 * 这把平滑速度与渲染帧率解耦，30 fps 与 144 fps 表现一致。
 */

// ── Smoothing coefficients (higher = snappier) ──
// lambda=8 ≈ 0.125 lerp at 60 fps (matches the previous 0.15 factor)。
// Heading 用更小的 lambda，避免噪声输入导致抖动。
//
// 参数化（替代原硬编码 export var）：原 LAMBDA_POS / LAMBDA_HEADING 是
// 顶层 var，外部只能 import 后改本地绑定，无法运行时调整；现在通过
// setDeadReckonConfig({lambdaPos, lambdaHeading}) 在运行时调整，支持：
//   - 高速场景加大 lambda 让跟踪更紧（避免落后真值过多）
//   - 低速场景减小 lambda 抑制噪声输入导致的抖动
//   - 测试时拉到极大值关闭平滑，断言真值直通
// 默认值与原实现一致，行为保持兼容。
export const _cfg = {
  lambdaPos: 8.0,
  /* λHeading 与 λPos 对称（2026-08 修复）：旧值 6.0 使 heading 平滑比位置
   * 慢 30%（τ=167ms vs 125ms）→ 变道时位置先动、车头朝向后追 → 车身持续
   * 蟹行（0.05-0.2 m/s）→ "车屁股先移动"的观感。同速率后位置与朝向同步
   * 收敛，车头转向与横向位移一致。 */
  lambdaHeading: 8.0,
};

/* lambda 合法域 [0.01, 240]：0/负数让平滑永不收敛，Infinity/NaN 让 alpha
 * 变 NaN 毒化 smooth*（且比较恒 false 无法自愈）。非法值显式拒绝并返回
 * false，不静默吞、不改现值。240 ≈ 4×60fps 帧率，alpha 已≈1（直通）。 */
const _LAMBDA_MIN = 0.01, _LAMBDA_MAX = 240;
function _validLambda(v) { return typeof v === 'number' && isFinite(v) && v >= _LAMBDA_MIN && v <= _LAMBDA_MAX; }
export function setDeadReckonConfig(p) {
  if (!p || typeof p !== 'object') return false;
  let ok = true;
  if (p.lambdaPos !== undefined) {
    if (_validLambda(p.lambdaPos)) _cfg.lambdaPos = p.lambdaPos; else ok = false;
  }
  if (p.lambdaHeading !== undefined) {
    if (_validLambda(p.lambdaHeading)) _cfg.lambdaHeading = p.lambdaHeading; else ok = false;
  }
  return ok;
}

/* 外推误差界：elapsed 钳制上限（秒）。目标位置距真值锚点 ≤ |v|×此值，
 * 数据停更后目标不再前进（见 _advanceState）；stale 冻结见下。 */
export const MAX_EXTRAPOLATION_SEC = 0.25;

/* ── 新鲜度冻结（V-C7：stale 态导演不假活推进）────────────────────
 * F0-C3 判读 stale/disconnected/unknown 时 SceneDirector 置冻结：
 * tick 不再外推/平滑位置与朝向（画面停在最后已知位姿），smoothSpeed
 * 指数衰减到 0——旧行为速度恒显最后真值（如陈旧帧 -1.96m/s 一直挂着）、
 * 位姿还向 250ms 外推目标 creep 数秒，看着像还在动。解冻（live/demo）
 * 时清帧时钟，首帧 dt 不跳变；新真值由下一帧 update 刷新锚点。 */
let _frozen = false;
export function setDeadReckonFrozen(frozen) {
  const next = frozen === true;
  if (next === _frozen) return _frozen;
  _frozen = next;
  _dr.lastFrameTime = 0;
  _entLastFrame = 0;
  return _frozen;
}
export function isDeadReckonFrozen() { return _frozen; }
function _finite(v) { return typeof v === 'number' && isFinite(v); }
/* 最短弧角差归一到 [-π, π]（不用裸 atan2，坐标门禁）。 */
function _wrapAngle(a) {
  let r = a % (2 * Math.PI);
  if (r > Math.PI) r -= 2 * Math.PI;
  if (r < -Math.PI) r += 2 * Math.PI;
  return r;
}
/* 非有限真值拒绝计数（显式失败面：调用方可查，不静默毒化状态）。
 * 时效窗口（R3）：徽标只报近窗口内拒绝，历史坏样本过期自动清零
 * 消失——旧版累计计数永不清零，一次坏帧徽标挂到页面关闭。
 * 总计数保留供探针/测试对账。 */
let _rejectedSamples = 0;
const _rejectedAt = []; // 最近拒绝时间戳（ms），有界环
export const REJECTED_WINDOW_MS = 30000;
function _noteRejected() {
  _rejectedSamples++;
  _rejectedAt.push(Date.now());
  if (_rejectedAt.length > 512) _rejectedAt.splice(0, _rejectedAt.length - 512);
}
export function getDeadReckonRejectedCount() { return _rejectedSamples; }
export function getDeadReckonRejectedRecent(windowMs = REJECTED_WINDOW_MS, nowMs = Date.now()) {
  const cutoff = nowMs - windowMs;
  while (_rejectedAt.length && _rejectedAt[0] < cutoff) _rejectedAt.shift();
  return _rejectedAt.length;
}
export function resetDeadReckonRejected() {
  _rejectedSamples = 0;
  _rejectedAt.length = 0;
}

export function getDeadReckonConfig() {
  return { lambdaPos: _cfg.lambdaPos, lambdaHeading: _cfg.lambdaHeading };
}

// ── 仿真时钟同步（数据时间轴 — NPC 顿挫根治，2026-08）────────────
// 真根因：SSE 交付节拍抖动（实测 100ms+10ms 突发成对），而外推时间轴
// 用的是"帧到达墙钟"（lastTime = performance.now()）→ 交付抖 ±50ms
// 直接变成 ±1m 的目标位置抖动 → NPC 以 ~9Hz 冲-停节拍顿挫。
// 根治：后端在 scene.t_us 导出仿真时间戳（严格均匀 60Hz），前端用
// min-tracking 估计 offset = 墙钟 − 仿真钟（取历史最小=交付延迟最小的
// 那帧），外推 elapsed = (墙钟 − offset) − 帧仿真时间。交付什么时候到
// 不再影响时间轴，只要内容带的 t_us 均匀，外推就均匀。
// offset 缓慢上漂（~6ms/s 上限）防时钟漂移让 min 卡死；跳变 >1s 视为
// 仿真重启，直接重置。
var _simClock = { offset: null, lastSyncWall: 0 };

function _syncSimClock(dataTs, wallNow) {
  var cand = wallNow - dataTs;
  /* 上漂速率按墙钟限幅 6ms/s：旧式每调用 +min(差,50ms)*0.1 与调用频率
   * 成正比，60Hz 喂入时可达 300ms/s，offset 被交付延迟拖走、外推轴漂移。 */
  var wallDt = _simClock.lastSyncWall > 0 ? Math.max(0, wallNow - _simClock.lastSyncWall) : 0;
  _simClock.lastSyncWall = wallNow;
  if (_simClock.offset === null || Math.abs(cand - _simClock.offset) > 1.0) {
    _simClock.offset = cand;
  } else if (cand < _simClock.offset) {
    _simClock.offset = cand;
  } else {
    _simClock.offset += Math.min(cand - _simClock.offset, 0.006 * wallDt);
  }
}

/** simNow — 当前仿真时间估计（秒）；无同步数据时返回 null。 */
function _simNow(wallNow) {
  return _simClock.offset === null ? null : wallNow - _simClock.offset;
}

// ── Dead-reckoning state ─────────────────────────────────────────
// last*     : updateDeadReckon() 喂入的最新真值
// target*   : 用 last speed 外推出的预测位置
// smooth*   : 指数平滑后的值，渲染层消费
// lastFrameTime : 上一次 tickDeadReckon() 的墙钟
// lastVx/lastVy : 世界系速度（step_bicycle 的 vx/vy 含绕后轴切向分量
//                 half_wb·yaw_rate）。掉头/急转弯时 speed·(cos,sin) 外推
//                 会丢 ~34% 的横向速度 → 车尾横移（见 _advanceState）。
export var _dr = {
  lastX: 0,
  lastZ: 0,
  lastSpeed: 0,
  lastHeading: 0,
  lastVx: 0,
  lastVy: 0,
  hasVel: false,
  lastYawRate: 0,
  hasYawRate: false,
  lastTime: 0,
  dataTime: null,
  targetX: 0,
  targetZ: 0,
  targetHeading: 0,
  smoothX: 0,
  smoothZ: 0,
  smoothHeading: 0,
  smoothSpeed: 0,
  lastFrameTime: 0,
  init: false
};

/**
 * initDeadReckon — (re)initialise the dead-reckoning state to zero.
 * Called once during 3D scene init.
 */
export function initDeadReckon() {
  _dr.lastX = 0;
  _dr.lastZ = 0;
  _dr.lastSpeed = 0;
  _dr.lastHeading = 0;
  _dr.lastVx = 0;
  _dr.lastVy = 0;
  _dr.hasVel = false;
  _dr.lastYawRate = 0;
  _dr.hasYawRate = false;
  _dr.lastTime = 0;
  _dr.dataTime = null;
  _simClock.offset = null;
  _simClock.lastSyncWall = 0;
  /* 不清冻结态：冻结的单一真相源是 SceneDirector 的 freshness，
   * init 只重置位姿锚点。旧版在此清冻结 + 导演同态短路，stale 态
   * init 后导演再传 stale 被短路、冻结永不恢复 → 假活推进。
   * 解冻只走 setDeadReckonFrozen(false)（导演 live/demo、dispose）。 */
  _dr.targetX = 0;
  _dr.targetZ = 0;
  _dr.targetHeading = 0;
  _dr.smoothX = 0;
  _dr.smoothZ = 0;
  _dr.smoothHeading = 0;
  _dr.smoothSpeed = 0;
  _dr.lastFrameTime = 0;
  _dr.init = false;
  resetDeadReckonRejected(); // 诊断复位：新场景不继承旧拒绝计数
  resetEntities();
}

/**
 * updateDeadReckon — feed fresh ground-truth into the dead-reckoning
 * state.  Called on every SSE data tick (by app.js sync2DTarget).
 *
 * Position is only accepted when it actually moved; this rejects
 * duplicate / heartbeat frames that would otherwise reset the
 * extrapolation clock and cause a visible stutter.
 *
 * On the very first sample the smoothed state snaps to the ground
 * truth so the car does not lerp in from the world origin.
 *
 * @param {number} x       world X position (forward, m)
 * @param {number} z       world Z position (lateral, m)
 * @param {number} speed   forward speed (m/s)
 * @param {number} heading heading angle (radians)
 * @param {number} [vx]    world X velocity (m/s) — step_bicycle 的中心速度，
 *                         含绕后轴切向分量；缺省时回退 speed·(cos,sin) 外推
 * @param {number} [vy]    world Z (lateral) velocity (m/s)
 * @param {number} [yawRate] 横摆角速度 (rad/s) — heading 外推用，与位置外推
 *                         同构（斜坡 vs 阶跃的平滑滞后差异消除，2026-08）
 * @param {number} [dataTs] 帧仿真时间戳 (秒, scene.t_us/1e6) — 提供时外推
 *                         时间轴切到数据时钟，SSE 交付抖动不再影响平滑
 */
export function updateDeadReckon(x, z, speed, heading, vx, vy, yawRate, dataTs) {
  /* 非有限真值整帧拒绝、保留最后已知锚点：NaN 一旦写入 last/smooth 状态，
   * 后续去重比较恒 false，状态永久毒化且无自愈路径。 */
  if (!_finite(x) || !_finite(z) || !_finite(speed) || !_finite(heading)) {
    _noteRejected();
    return false;
  }
  var now = performance.now() / 1000;
  var hasTs = (typeof dataTs === 'number' && isFinite(dataTs) && dataTs > 0);
  if (hasTs) _syncSimClock(dataTs, now);
  var hasVel = (typeof vx === 'number' && isFinite(vx) &&
                typeof vy === 'number' && isFinite(vy));
  var hasYaw = (typeof yawRate === 'number' && isFinite(yawRate));
  if (
    !_dr.init ||
    _dr.hasVel !== hasVel ||
    _dr.hasYawRate !== hasYaw ||
    Math.abs(x - _dr.lastX) > 0.01 ||
    Math.abs(z - _dr.lastZ) > 0.01 ||
    Math.abs(speed - _dr.lastSpeed) > 0.1 ||
    Math.abs(heading - _dr.lastHeading) > 0.002 ||
    (hasYaw && Math.abs(yawRate - _dr.lastYawRate) > 0.01) ||
    (hasVel && (Math.abs(vx - _dr.lastVx) > 0.1 || Math.abs(vy - _dr.lastVy) > 0.1))
  ) {
    _dr.lastX = x;
    _dr.lastZ = z;
    _dr.lastSpeed = speed;
    _dr.lastHeading = heading;
    _dr.hasVel = hasVel;
    if (hasVel) { _dr.lastVx = vx; _dr.lastVy = vy; }
    _dr.hasYawRate = hasYaw;
    if (hasYaw) { _dr.lastYawRate = yawRate; }
    _dr.lastTime = now;
    _dr.dataTime = hasTs ? dataTs : null;
    if (!_dr.init) {
      // First sample: snap smooth to truth so we do not lerp from (0,0).
      _dr.smoothX = x;
      _dr.smoothZ = z;
      _dr.smoothHeading = heading;
      _dr.smoothSpeed = speed;
      _dr.targetX = x;
      _dr.targetZ = z;
      _dr.targetHeading = heading;
      _dr.init = true;
    }
  }
  return true;
}

/**
 * tickDeadReckon — advance the dead-reckoning prediction by one frame.
 * Must be called from every renderer's animation loop (3D and 2D).
 *
 * Performs:
 *   1. Speed-based position extrapolation (target = last + v * dt)。
 *   2. Frame-rate-independent exponential smoothing toward target。
 *   3. Shortest-path angular lerp for heading (修原先穿越 ±π 时整圈
 *      旋转的 wrap bug)。
 */
export function tickDeadReckon() {
  if (!_dr.init) return;
  var now = performance.now() / 1000;
  if (_frozen) {
    /* 冻结：位姿不动，显示速度衰减到 0（不假活）。帧时钟照常推进，
     * 解冻首帧 dt 正常。 */
    if (_dr.lastFrameTime === 0) _dr.lastFrameTime = now;
    var fdt = Math.min(0.1, Math.max(0, now - _dr.lastFrameTime));
    _dr.lastFrameTime = now;
    _dr.smoothSpeed *= Math.exp(-_cfg.lambdaPos * fdt);
    if (Math.abs(_dr.smoothSpeed) < 1e-4) _dr.smoothSpeed = 0;
    return;
  }
  if (_dr.lastFrameTime === 0) _dr.lastFrameTime = now;
  // Clamp dt: 后台切走 10s 回来不能让车一下窜出 100m。
  var dt = now - _dr.lastFrameTime;
  if (dt > 0.1) dt = 0.1;
  if (dt <= 0) { _dr.lastFrameTime = now; return; }
  _dr.lastFrameTime = now;
  _advanceState(_dr, dt, now);
}

/**
 * getDeadReckonState — return the current dead-reckoning object.
 * Renderers read smoothX / smoothZ / smoothHeading / smoothSpeed
 * (and lastX / lastZ for world-anchoring obstacles & LiDAR)。
 */
export function getDeadReckonState() {
  return _dr;
}

// ═══════════════════════════════════════════════════════════════════
// 多实体 dead reckoning（流畅专题：NPC 插值）
// ═══════════════════════════════════════════════════════════════════
// SSE 5Hz 真值 vs 60fps 渲染：NPC 原先 zero interpolation，每帧直接 snap
// 真值 → ~200ms 一次跳变。这里给每个 NPC 维护一份与 ego 同构的 drState，
// 每帧做同样的 外推 + 指数 lerp，消除卡顿。
//
// 状态生命周期：updateEntityDeadReckon 喂真值（SSE tick）→
// tickEntityDeadReckon 推进平滑（rAF）→ getEntitySmooth 读（View 层）。
// SceneDirector.update 负责调 pruneEntities 清理消失的实体。

export const _entities = new Map();  // id -> drState
let _entLastFrame = 0;

function _newState(x, y, speed, heading, now, vx, vy, dataTs) {
  var hasVel = (typeof vx === 'number' && isFinite(vx) &&
                typeof vy === 'number' && isFinite(vy));
  return {
    lastX: x, lastZ: y, lastSpeed: speed, lastHeading: heading,
    lastVx: hasVel ? vx : 0, lastVy: hasVel ? vy : 0, hasVel: hasVel,
    lastTime: now,
    dataTime: (typeof dataTs === 'number' && isFinite(dataTs) && dataTs > 0) ? dataTs : null,
    targetX: x, targetZ: y, targetHeading: heading,
    smoothX: x, smoothZ: y, smoothHeading: heading, smoothSpeed: speed,
    init: true
  };
}

/**
 * updateEntityDeadReckon — 喂入某 NPC 的最新真值。SceneDirector.update
 * 构建 store.entities 时对每个 entity 调一次。
 * 与 ego 同样做心跳去重（位移 < 1cm 且速度变化 < 0.1m/s 视为重复帧，
 * 不刷新 lastTime，避免外推时钟被重置）。
 */
export function updateEntityDeadReckon(id, x, y, speed, heading, vx, vy, dataTs) {
  if (id === null || id === undefined || !_finite(x) || !_finite(y) ||
      !_finite(speed) || !_finite(heading)) {
    _noteRejected();
    return false;
  }
  var now = performance.now() / 1000;
  var hasTs = (typeof dataTs === 'number' && isFinite(dataTs) && dataTs > 0);
  if (hasTs) _syncSimClock(dataTs, now);
  var s = _entities.get(id);
  if (!s) {
    _entities.set(id, _newState(x, y, speed, heading, now, vx, vy, dataTs));
    return true;
  }
  var hasVel = (typeof vx === 'number' && isFinite(vx) &&
                typeof vy === 'number' && isFinite(vy));
  if (
    s.hasVel !== hasVel ||
    Math.abs(x - s.lastX) > 0.01 ||
    Math.abs(y - s.lastZ) > 0.01 ||
    Math.abs(speed - s.lastSpeed) > 0.1 ||
    /* 原地转向（位置/速度不变、heading 变）旧去重会整帧吞掉，朝向永远
     * 停在旧值；与 ego 同阈值纳入变化检测（最短弧差，防 ±π 跳变误判）。 */
    Math.abs(_wrapAngle(heading - s.lastHeading)) > 0.002 ||
    (hasVel && (Math.abs(vx - s.lastVx) > 0.1 || Math.abs(vy - s.lastVy) > 0.1))
  ) {
    s.lastX = x;
    s.lastZ = y;
    s.lastSpeed = speed;
    s.lastHeading = heading;
    s.hasVel = hasVel;
    if (hasVel) { s.lastVx = vx; s.lastVy = vy; }
    s.lastTime = now;
    s.dataTime = hasTs ? dataTs : null;
  }
  return true;
}

/**
 * tickEntityDeadReckon — 推进所有 NPC 的平滑状态一帧。
 * 所有实体共享同一帧时钟（_entLastFrame），dt 与 ego 路径一致。
 */
export function tickEntityDeadReckon(nowSec) {
  if (_entities.size === 0) return;
  var now = nowSec != null ? nowSec : performance.now() / 1000;
  if (_frozen) {
    if (_entLastFrame === 0) _entLastFrame = now;
    var fdt = Math.min(0.1, Math.max(0, now - _entLastFrame));
    _entLastFrame = now;
    var decay = Math.exp(-_cfg.lambdaPos * fdt);
    _entities.forEach(function(s) {
      s.smoothSpeed *= decay;
      if (Math.abs(s.smoothSpeed) < 1e-4) s.smoothSpeed = 0;
    });
    return;
  }
  if (_entLastFrame === 0) _entLastFrame = now;
  var dt = now - _entLastFrame;
  if (dt > 0.1) dt = 0.1;
  if (dt <= 0) { _entLastFrame = now; return; }
  _entLastFrame = now;
  _entities.forEach(function(s) { _advanceState(s, dt, now); });
}

/**
 * _advanceState — ego 与 entity 共用的单步推进：速度外推 + 指数平滑 +
 * 最短路径 heading lerp。state 字段布局与 _dr 一致。
 */
function _advanceState(s, dt, now) {
  // 1. 外推 target（真 dead reckoning）。
  if (s.lastTime > 0) {
    // 时间轴选择：帧带仿真时间戳（dataTime）且时钟已同步 → 用数据时间轴
    // （elapsed = 仿真当前时间 − 帧仿真时间，SSE 交付抖动完全不影响）；
    // 否则回退到达墙钟轴（旧行为）。
    var elapsed;
    var simNow = (s.dataTime !== null && s.dataTime !== undefined) ? _simNow(now) : null;
    if (simNow !== null) {
      elapsed = simNow - s.dataTime;
      if (elapsed < 0) elapsed = 0;
    } else {
      elapsed = now - s.lastTime;
    }
    if (elapsed > MAX_EXTRAPOLATION_SEC) elapsed = MAX_EXTRAPOLATION_SEC; // 误差界：目标距锚点 ≤ |v|·0.25s
    // 位置外推与 heading 外推必须**同构**（否则位置与朝向解耦 → 车身侧滑）。
    // 旧实现：位置用 lastVx/lastVy 沿**切线直线**外推，heading 用 lastYawRate
    // 做**旋转**外推。急弯/掉头（高 yaw_rate）时两块 SSE 包之间（~200ms）中心
    // 沿切线走、车头却转 → 平滑后的位置与朝向收敛到不一致目标 → 车身侧滑
    // （"屁股横移"）。2D 因车钉在屏中央只渲染旋转、看不到平移所以无感；
    // 3D 真实平移到世界坐标才暴露。修复：把速度向量旋转到**弧中点**方向
    // （圆弧/割线近似），让位置与朝向同步收敛。
    var dHeading = s.hasYawRate ? s.lastYawRate * elapsed : 0;
    if (s.hasVel) {
      // 世界系速度外推：step_bicycle 的 vx/vy 是车辆中心速度，含绕后轴的
      // 切向分量 half_wb·yaw_rate·(-sin h, cos h)。只用 speed·(cos,sin)
      // 会在掉头/急转弯时丢掉 ~34% 的横向速度 → 中心横向漂移。vx/vy 由后端
      // 直接发布，无需前端猜半轴距。
      if (dHeading !== 0) {
        var mid = dHeading * 0.5;
        var c = Math.cos(mid), sn = Math.sin(mid);
        var vx2 = s.lastVx * c - s.lastVy * sn;
        var vy2 = s.lastVx * sn + s.lastVy * c;
        s.targetX = s.lastX + vx2 * elapsed;
        s.targetZ = s.lastZ + vy2 * elapsed;
      } else {
        s.targetX = s.lastX + s.lastVx * elapsed;
        s.targetZ = s.lastZ + s.lastVy * elapsed;
      }
    } else {
      // 回退：无 vx/vy（旧 payload / vehicle-only 路径）时沿 heading 圆弧外推
      //（与 heading 旋转一致），无 yaw_rate 才退化为直线。
      if (Math.abs(dHeading) > 1e-6) {
        var th0 = s.lastHeading;
        var R = s.lastSpeed / s.lastYawRate;
        s.targetX = s.lastX + R * (Math.sin(th0 + dHeading) - Math.sin(th0));
        s.targetZ = s.lastZ + R * (Math.cos(th0) - Math.cos(th0 + dHeading));
      } else {
        s.targetX = s.lastX + Math.cos(s.lastHeading) * s.lastSpeed * elapsed;
        s.targetZ = s.lastZ + Math.sin(s.lastHeading) * s.lastSpeed * elapsed;
      }
    }
    // heading 外推（与位置同构）：lastHeading + yawRate·elapsed。
    // 旧实现 targetHeading = lastHeading（每包阶跃）→ 指数平滑对"阶跃"
    // 目标有跟踪滞后、对"斜坡"（位置外推）无滞后 → 位置领先朝向 →
    // 车身横着滑（"车屁股平移"的前端根源，2026-08 修复）。
    if (s.hasYawRate) {
      s.targetHeading = s.lastHeading + s.lastYawRate * elapsed;
    } else {
      s.targetHeading = s.lastHeading;
    }
    // 防倒退保护：前进挡位下若外推超前量因交付抖动回落，禁止把渲染位置往车尾方向拉回
    if (s.lastSpeed > 0.5 && Math.abs(dHeading) < 0.5) {
      var fx = Math.cos(s.smoothHeading), fz = Math.sin(s.smoothHeading);
      var fwdDelta = (s.targetX - s.smoothX) * fx + (s.targetZ - s.smoothZ) * fz;
      if (fwdDelta < 0 && fwdDelta > -3.0) {
        s.targetX -= fwdDelta * fx;
        s.targetZ -= fwdDelta * fz;
      }
    }
  }

  // 2. 帧率无关的指数平滑。读 _cfg 而非 LAMBDA_POS/LAMBDA_HEADING 顶层常量，
  // 让 setDeadReckonConfig() 的运行时调整立即生效。
  var alphaPos = 1 - Math.exp(-_cfg.lambdaPos * dt);
  var alphaHeading = 1 - Math.exp(-_cfg.lambdaHeading * dt);
  s.smoothX += (s.targetX - s.smoothX) * alphaPos;
  s.smoothZ += (s.targetZ - s.smoothZ) * alphaPos;
  s.smoothSpeed += (s.lastSpeed - s.smoothSpeed) * alphaPos;

  // 3. Heading: shortest-path angular lerp (handles ±π wrap)。
  var dh = s.targetHeading - s.smoothHeading;
  while (dh > Math.PI) dh -= 2 * Math.PI;
  while (dh < -Math.PI) dh += 2 * Math.PI;
  s.smoothHeading += dh * alphaHeading;
}

/**
 * getEntitySmooth — 返回某 NPC 的平滑状态 {x, y, heading, speed}。
 * VehicleView 等渲染层通过 SceneDirector 写回 store.entities 后间接消费。
 * 未初始化（id 未知）返回 null。
 */
export function getEntitySmooth(id) {
  var s = _entities.get(id);
  if (!s) return null;
  return {
    x: s.smoothX,
    y: s.smoothZ,
    heading: s.smoothHeading,
    speed: s.smoothSpeed
  };
}

/**
 * pruneEntities — 只保留 aliveIds 中的实体，清理消失的 NPC。
 * SceneDirector.update 构建 store.entities 后调一次，防止 Map 无限增长。
 */
export function pruneEntities(aliveIds) {
  /* 接受 Set / 数组 / 可迭代；null/undefined 视为「无存活信息」不误删
   * （旧实现直接 .has 抛错，director update 整帧中断）。 */
  if (aliveIds === null || aliveIds === undefined) return 0;
  var alive = (typeof aliveIds.has === 'function') ? aliveIds : new Set(aliveIds);
  var removed = 0;
  _entities.forEach(function(_, id) {
    if (!alive.has(id)) { _entities.delete(id); removed++; }
  });
  return removed;
}

/** resetEntities — 清空所有实体状态（切场景 / HMR 时调）。 */
export function resetEntities() {
  _entities.clear();
  _entLastFrame = 0;
}
