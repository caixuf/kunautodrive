/**
 * WorldLayoutClient.js — 权威程序化世界布局客户端（C++ WorldEngine 单一事实源通道）
 *
 * 工作流程：
 *   1. SceneDirector 从 metrics.scene.world_layout_hash 获知后端本帧权威世界布局指纹；
 *   2. 若本地已缓存该指纹对应的 `/api/world/layout` 结果，立即返回权威 JSON；
 *   3. 若尚未拉取，先异步发起 GET `/api/world/layout?hash=<hash>`（同指纹严格去重），
 *      期间同步返回确定性 WorldCompiler.js 预览布局兜底，待 HTTP 返回后触发单次热重建；
 *   4. 无后端（如 /map_preview 或离线单元测试）时自动使用 WorldCompiler.js 输出。
 */

import { compileWorld } from '../world/WorldCompiler.js';
import { roadNetworkHash, worldGenFingerprint } from '../store/SceneStore.js';

const _authoritativeCache = new Map(); // hash -> worldLayout JSON
const _inFlight = new Map();           // hash -> Promise<worldLayout|null>
const _fallbackCache = new Map();      // fallbackKey -> compiled worldLayout

const _FALLBACK_MAX = 8;
const _AUTHORITATIVE_MAX = 8; // 旧权威缓存无上限，切场景攒 layout 泄漏
export const WORLD_LAYOUT_FETCH_TIMEOUT_MS = 15000; // 高负载下权威生成可超 5s
export const WORLD_LAYOUT_RETRY_COOLDOWN_MS = 10000;
let _lastFetchError = null;   // {hash, code, message, at} 最近一次拉取失败（显式失败面）
let _generation = 0;          // clear 代次：在途 fetch 回来不许复活已清缓存

function _putLru(cache, key, value, max) {
  if (cache.has(key)) cache.delete(key);
  while (cache.size >= max) cache.delete(cache.keys().next().value);
  cache.set(key, value);
  return value;
}
function _getLru(cache, key) {
  if (!cache.has(key)) return null;
  const v = cache.get(key);
  cache.delete(key);
  cache.set(key, v); // 命中刷新 LRU 序（旧 fallback 是 FIFO，热条目会被误逐）
  return v;
}
function _putFallback(key, value) {
  return _putLru(_fallbackCache, key, value, _FALLBACK_MAX);
}

/** 最近一次权威布局拉取失败（无失败/已成功则 null）。
 * 传 hash 时按 hash 过滤（R3）：上一场景 hash 的失败不许挂到
 * 当前场景徽标上；不传保持旧口径（探针/测试看最近一次）。 */
export function getWorldLayoutFetchError(hash) {
  if (hash !== undefined && (!_lastFetchError || _lastFetchError.hash !== hash)) return null;
  return _lastFetchError;
}

/* 权威 layout 核心数组校验（E1）：poles/trees/barriers.posts/spans
 * 必须存在且为数组、条目为带有限 x/y 的对象；可选数组
 * （piers/signs/furniture/buildings/props）出现则必须是数组。
 * 旧版只查 poles 存在，world_hash 缺失也照单全收并按请求 hash
 * 缓存——错世界设施上图且徽标无信号。 */
const _CORE_ARRAYS = ['poles', 'trees'];
const _OPTIONAL_ARRAYS = ['piers', 'signs', 'furniture', 'buildings', 'props'];
export function validateAuthoritativeLayout(layout, hash) {
  if (!layout || typeof layout !== 'object' || Array.isArray(layout)) return 'layout 不是对象';
  if (layout.world_hash !== hash) {
    return 'layout world_hash ' + String(layout.world_hash) + ' != requested ' + hash;
  }
  for (const k of _CORE_ARRAYS) {
    if (!Array.isArray(layout[k])) return 'layout 缺核心数组 ' + k + '[]';
    for (const item of layout[k]) {
      if (!item || typeof item !== 'object' ||
          typeof item.x !== 'number' || !Number.isFinite(item.x) ||
          typeof item.y !== 'number' || !Number.isFinite(item.y)) {
        return 'layout ' + k + '[] 含坏条目（坐标非有限）';
      }
    }
  }
  if (!layout.barriers || typeof layout.barriers !== 'object' ||
      !Array.isArray(layout.barriers.posts) || !Array.isArray(layout.barriers.spans)) {
    return 'layout 缺核心数组 barriers.posts/spans[]';
  }
  for (const k of _OPTIONAL_ARRAYS) {
    if (layout[k] !== undefined && !Array.isArray(layout[k])) {
      return 'layout 可选数组 ' + k + ' 类型错误';
    }
  }
  return '';
}

/** 获取已缓存的 C++ 权威世界布局（未命中返回 null）。 */
export function getCachedWorldLayout(hash) {
  if (!hash || typeof hash !== 'string') return null;
  return _getLru(_authoritativeCache, hash);
}

/** 异步从 monitor_server 拉取 C++ 编译好的世界布局 JSON（按 hash 去重，静默容错）。 */
export function fetchWorldLayout(hash, onReady) {
  if (!hash || typeof hash !== 'string') return Promise.resolve(null);
  const existing = _getLru(_authoritativeCache, hash);
  if (existing) {
    if (typeof onReady === 'function') onReady(existing);
    return Promise.resolve(existing);
  }
  if (_inFlight.has(hash)) {
    const p = _inFlight.get(hash);
    if (typeof onReady === 'function') {
      p.then((layout) => { if (layout) onReady(layout); });
    }
    return p;
  }
  if (typeof globalThis.fetch !== 'function') {
    return Promise.resolve(null);
  }
  /* 失败冷却：导演每帧都可能再请求同一 hash，冷却内不重复打
   * 后端（HTTP 立即失败时防 20Hz 刷请求）；冷却后允许重试，
   * 超时/瞬时故障可自恢复到权威 layout（旧版一次超时永久 fallback）。 */
  if (_lastFetchError && _lastFetchError.hash === hash &&
      Date.now() - (_lastFetchError.at || 0) < WORLD_LAYOUT_RETRY_COOLDOWN_MS) {
    return Promise.resolve(null);
  }

  const generation = _generation;
  const url = `/api/world/layout?hash=${encodeURIComponent(hash)}`;
  /* 超时中止：旧 fetch 无超时，后端挂起时 _inFlight 永不释放，
   * 该 hash 永远停在 fallback 且无任何失败信号。 */
  const controller = (typeof globalThis.AbortController !== 'undefined')
    ? new globalThis.AbortController() : null;
  const timer = controller
    ? setTimeout(() => controller.abort(), WORLD_LAYOUT_FETCH_TIMEOUT_MS) : null;
  let httpFailed = false;
  const promise = globalThis.fetch(url, controller ? { signal: controller.signal } : undefined)
    .then((resp) => {
      if (!resp || !resp.ok) {
        httpFailed = true;
        if (generation === _generation) {
          _lastFetchError = { hash, code: 'HTTP_' + (resp ? resp.status : 'NO_RESPONSE'),
                              message: 'world layout fetch failed', at: Date.now() };
        }
        return null;
      }
      return resp.json();
    })
    .then((layout) => {
      if (timer) clearTimeout(timer);
      if (generation !== _generation) return null; // clear 后在途响应作废，不复活缓存/不回调
      _inFlight.delete(hash);
      if (httpFailed) return null; // HTTP 错误已记录，不被 INVALID_LAYOUT 覆盖
      const invalidReason = validateAuthoritativeLayout(layout, hash);
      if (invalidReason) {
        /* INVALID_LAYOUT 不缓存（E1）：hash 不等/核心数组缺失的
         * layout 不按请求 hash 也不按自带 hash 入缓存，防错世界
         * 设施被后续 resolve 当权威命中。 */
        _lastFetchError = { hash, code: 'INVALID_LAYOUT',
                            message: invalidReason, at: Date.now() };
        return null;
      }
      if (_lastFetchError && _lastFetchError.hash === hash) _lastFetchError = null;
      _putLru(_authoritativeCache, hash, layout, _AUTHORITATIVE_MAX);
      if (typeof onReady === 'function') onReady(layout);
      return layout;
    })
    .catch((err) => {
      if (timer) clearTimeout(timer);
      if (generation !== _generation) return null;
      _inFlight.delete(hash);
      _lastFetchError = {
        hash,
        code: (err && err.name === 'AbortError') ? 'FETCH_TIMEOUT' : 'FETCH_FAILED',
        message: String((err && err.message) || err),
        at: Date.now(),
      };
      return null;
    });

  _inFlight.set(hash, promise);
  return promise;
}

/**
 * 同步解析当前应渲染的 worldLayout：
 *   - 若 C++ 权威 layout 已到达且匹配 worldLayoutHash，直接返回；
 *   - 否则返回缓存的确定性 WorldCompiler.js 兜底编译结果。
 */
export function resolveWorldLayout({ worldLayoutHash = '', roadNetwork = null, mapData = null, worldGen = null } = {}) {
  const auth = getCachedWorldLayout(worldLayoutHash);
  if (auth) return auth;

  const edges = roadNetwork && Array.isArray(roadNetwork.edges) ? roadNetwork.edges : [];
  if (!edges.length) return null;

  const effectiveWg = worldGen || (roadNetwork && roadNetwork.world_gen) || (mapData && mapData.world_gen) || null;
  const seed = (mapData && mapData.random_seed != null) ? mapData.random_seed : null;
  /* 增量指纹（循环/共享引用安全）：不同循环配置不误命中。 */
  const wgSig = worldGenFingerprint(effectiveWg); // 增量指纹，不每帧 stringify
  const fbKey = `${roadNetworkHash(roadNetwork)}|${wgSig}|${seed != null ? seed : ''}`;

  const cachedFallback = _getLru(_fallbackCache, fbKey);
  if (cachedFallback) return cachedFallback;
  const compiled = compileWorld(roadNetwork, effectiveWg, seed);
  return _putFallback(fbKey, compiled);
}

/** 清空全部缓存（供单元测试与切换场景隔离调用）。 */
export function clearWorldLayoutCache() {
  _generation++; // 在途 fetch 代次作废，回来不许把已清缓存复活
  _authoritativeCache.clear();
  _inFlight.clear();
  _fallbackCache.clear();
  _lastFetchError = null;
}
