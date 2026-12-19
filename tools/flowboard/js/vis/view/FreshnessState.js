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
 * V-C7 导演层（SceneDirector.setFreshness）由 main.js 每帧从
 * body[data-freshness] 透传进 store，与本口径同源；冲突时以
 * body 为准即与导演冻结结论一致，不会出现车辆冻结、感知假活
 * （或反之）的分叉画面。
 */

export const FRESHNESS_STATES = ['live', 'stale', 'disconnected', 'unknown', 'demo'];

export function normalizeFreshness(state) {
  return FRESHNESS_STATES.includes(state) ? state : 'unknown';
}

/** 纯优先级判读（不碰 DOM，冲突用例直接测这里）。 */
export function resolveFreshness({ storeState, bodyState, offlineDemo } = {}) {
  if (FRESHNESS_STATES.includes(bodyState)) return bodyState;
  if (offlineDemo) return 'demo';
  if (FRESHNESS_STATES.includes(storeState)) return storeState;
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

function _bodyFreshness() {
  const body = _bodyDataset();
  if (!body) return null;
  if (body.dataset && typeof body.dataset.freshness === 'string') {
    return body.dataset.freshness;
  }
  if (typeof body.getAttribute === 'function') {
    return body.getAttribute('data-freshness');
  }
  return null;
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
  // 路径判定只是旧宿主兜底，优先级仍低于 body 真相。
  if (typeof location !== 'undefined' && location.pathname) {
    return /showcase|su7_render_test/.test(location.pathname);
  }
  return false;
}

/**
 * 从 store + DOM 读当前新鲜度（三面共用入口）。
 * store 显式注入只在 body 无合法值且非离线演示页时生效。
 */
export function freshnessOf(store) {
  return resolveFreshness({
    storeState: store && (store.freshness || store.freshnessState),
    bodyState: _bodyFreshness(),
    offlineDemo: offlineDemoDeclared(store),
  });
}

/**
 * 是否存在任一显式新鲜度信号（body/demo/store）。
 * VehicleView.updateVehicle 直调兼容旧契约时用：无信号不冻结，
 * 有信号则按 freshnessOf 的单一优先级判读，禁止再自排顺序。
 */
export function hasFreshnessSignal(store) {
  if (FRESHNESS_STATES.includes(_bodyFreshness())) return true;
  if (offlineDemoDeclared(store)) return true;
  const explicit = store && (store.freshness || store.freshnessState);
  return typeof explicit === 'string' && explicit !== '';
}
