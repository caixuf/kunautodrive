/**
 * FreshnessState.js — V-C3/V-C4/V-C7 新鲜度来源单一判读（纯函数，
 * 零 THREE 依赖；DOM 只读不写）。
 *
 * 单一优先级（三面同口径，禁止各面再自排顺序）：
 *   1. body[data-freshness] —— F0-C3 app.js 单处判读后发布的 DOM
 *      真相。store 可能是粘住的旧 live（SceneStore 默认/导演透传
 *      滞后），绝不许压过 body 的 stale/disconnected/unknown。
 *   2. offlineDemo —— 展厅/渲染测试页定义上就是演示数据；store
 *      粘 live 同样不许把离线页谎报成实时。
 *   3. store.freshness / store.freshnessState —— 无 DOM 真相时
 *      （单测/独立宿主显式注入）才采信。
 *   4. unknown —— 无判读绝不默认 live。
 *
 * R4 畸形 fail-closed（存在性语义，禁止回落）：
 *   - body 属性存在但值非法（含空串/大小写/非字符串）→ unknown
 *     冻结，绝不回落 offlineDemo/store 的 live/demo。只有属性
 *     缺失（getAttribute 返回 null / dataset 无此键）才看下一级。
 *   - store 字段存在且非 null（含空串/数字/布尔/对象）即显式
 *     信号；值非法 → unknown 冻结。字段缺失或为 null/undefined
 *     才算无信号（freshness 为 null 时才看 freshnessState）。
 *   - hasFreshnessSignal 同口径：任一显式信号存在（含畸形）即
 *     true，直调 updateVehicle 必须据此冻结，不许当无信号放行。
 *
 * V-C7 导演层（SceneDirector.setFreshness）由 main.js 每帧从
 * body[data-freshness] 透传进 store，与本口径同源；冲突时以
 * body 为准即与导演冻结结论一致，不会出现车辆冻结、感知假活
 * （或反之）的分叉画面。
 */

export const FRESHNESS_STATES = ['live', 'stale', 'disconnected', 'unknown', 'demo'];

export function normalizeFreshness(state) {
  return FRESHNESS_STATES.includes(state) ? state : 'unknown';
}

/** 信号存在性：null/undefined 是缺失，其余（含空串/0/false）都是存在。 */
function _present(value) {
  return value !== null && value !== undefined;
}

/**
 * 纯优先级判读（不碰 DOM，冲突/畸形用例直接测这里）。
 * bodyState/storeState 传 null/undefined 表示该级缺失；
 * 传任何其它非法值表示该级信号畸形 → unknown，不回落下一级。
 */
export function resolveFreshness({ storeState, bodyState, offlineDemo } = {}) {
  if (_present(bodyState)) {
    return FRESHNESS_STATES.includes(bodyState) ? bodyState : 'unknown';
  }
  if (offlineDemo) return 'demo';
  if (_present(storeState)) {
    return FRESHNESS_STATES.includes(storeState) ? storeState : 'unknown';
  }
  return 'unknown';
}

/** 新鲜度是否允许位姿/动画推进（live 与诚实标注的 demo）。 */
export function freshnessAnimates(freshness) {
  const fresh = normalizeFreshness(freshness);
  return fresh === 'live' || fresh === 'demo';
}

function _bodyDataset() {
  if (typeof document === 'undefined' || !document.body) return null;
  return document.body;
}

/**
 * body[data-freshness] 原始值：属性缺失 → null；属性存在 →
 * 原样返回（含空串畸形），由 resolveFreshness fail-closed。
 * dataset 与 getAttribute 双通道都认存在性（真 DOM 两者同源，
 * 单测 fake 可能只提供其一）：dataset 有键且非 undefined 先取，
 * 否则 getAttribute（null=缺失，''=存在但畸形）。
 */
function _bodyFreshness() {
  const body = _bodyDataset();
  if (!body) return null;
  if (body.dataset && 'freshness' in body.dataset &&
      body.dataset.freshness !== undefined) {
    return body.dataset.freshness;
  }
  if (typeof body.getAttribute === 'function') {
    return body.getAttribute('data-freshness');
  }
  if (body.dataset && body.dataset.freshness !== undefined) {
    return body.dataset.freshness;
  }
  return null;
}

/**
 * store 新鲜度字段提取（存在性语义）：freshness 存在且非 null
 * 即以其为准（畸形也不看 freshnessState 回落）；freshness
 * 缺失/null 时才看 freshnessState。返回 {present, value}。
 */
export function storeFreshnessField(store) {
  if (!store || typeof store !== 'object') {
    return { present: false, value: null };
  }
  if ('freshness' in store && _present(store.freshness)) {
    return { present: true, value: store.freshness };
  }
  if ('freshnessState' in store && _present(store.freshnessState)) {
    return { present: true, value: store.freshnessState };
  }
  return { present: false, value: null };
}

export function offlineDemoDeclared(store) {
  if (store && store.offlineDemo === true) return true;
  const body = _bodyDataset();
  if (body) {
    const flag = (body.dataset && body.dataset.offlineDemo) ||
      (typeof body.getAttribute === 'function'
        ? body.getAttribute('data-offline-demo') : null);
    if (flag === 'true' || flag === 'demo') return true;
  }
  // 展厅/渲染测试页的数据是本地场景，显式按 demo 呈现（降饱和），
  // 不冒充 live。showcase.html 已显式写 data-freshness="demo"，
  // 路径判定只是旧宿主兜底，优先级仍低于 body 真相（body 畸形
  // 时 resolveFreshness 先行 unknown，路径 demo 不许回落放行）。
  if (typeof location !== 'undefined' && location.pathname) {
    return /showcase|su7_render_test/.test(location.pathname);
  }
  return false;
}

/**
 * 从 store + DOM 读当前新鲜度（三面共用入口）。
 * store 显式注入只在 body 属性缺失且非离线演示页时生效；
 * body 畸形或 store 畸形一律 unknown 冻结。
 */
export function freshnessOf(store) {
  const field = storeFreshnessField(store);
  return resolveFreshness({
    storeState: field.present ? field.value : null,
    bodyState: _bodyFreshness(),
    offlineDemo: offlineDemoDeclared(store),
  });
}

/**
 * 是否存在任一显式新鲜度信号（body 属性/demo/store 字段）。
 * VehicleView.updateVehicle 直调兼容旧契约时用：无信号不冻结，
 * 有信号（含畸形空串/非字符串）则按 freshnessOf 的单一优先级
 * 判读，畸形 → unknown 冻结，禁止当无信号 fail-open。
 */
export function hasFreshnessSignal(store) {
  if (_present(_bodyFreshness())) return true;
  if (offlineDemoDeclared(store)) return true;
  return storeFreshnessField(store).present;
}
