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
import { roadNetworkHash } from '../store/SceneStore.js';

const _authoritativeCache = new Map(); // hash -> worldLayout JSON
const _inFlight = new Map();           // hash -> Promise<worldLayout|null>
const _fallbackCache = new Map();      // fallbackKey -> compiled worldLayout

const _FALLBACK_MAX = 8;
const _AUTHORITATIVE_MAX = 8; // 旧权威缓存无上限，切场景攒 layout 泄漏
export const WORLD_LAYOUT_FETCH_TIMEOUT_MS = 5000;
let _lastFetchError = null;   // {hash, code, message} 最近一次拉取失败（显式失败面）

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

/** 最近一次权威布局拉取失败（无失败/已成功则 null）。 */
export function getWorldLayoutFetchError() { return _lastFetchError; }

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

  const url = `/api/world/layout?hash=${encodeURIComponent(hash)}`;
  /* 超时中止：旧 fetch 无超时，后端挂起时 _inFlight 永不释放，
   * 该 hash 永远停在 fallback 且无任何失败信号。 */
  const controller = (typeof AbortController !== 'undefined') ? new AbortController() : null;
  const timer = controller
    ? setTimeout(() => controller.abort(), WORLD_LAYOUT_FETCH_TIMEOUT_MS) : null;
  const promise = globalThis.fetch(url, controller ? { signal: controller.signal } : undefined)
    .then((resp) => {
      if (!resp || !resp.ok) {
        _lastFetchError = { hash, code: 'HTTP_' + (resp ? resp.status : 'NO_RESPONSE'),
                            message: 'world layout fetch failed' };
        return null;
      }
      return resp.json();
    })
    .then((layout) => {
      if (timer) clearTimeout(timer);
      _inFlight.delete(hash);
      if (!layout || !Array.isArray(layout.poles)) {
        if (!_lastFetchError || _lastFetchError.hash !== hash) {
          _lastFetchError = { hash, code: 'INVALID_LAYOUT',
                              message: 'world layout missing poles[]' };
        }
        return null;
      }
      if (layout.world_hash && layout.world_hash !== hash) {
        // 即使后端切了更新一轮布局，也先按各自 hash 写入缓存供匹配使用
        _putLru(_authoritativeCache, layout.world_hash, layout, _AUTHORITATIVE_MAX);
        _lastFetchError = { hash, code: 'HASH_MISMATCH',
                            message: 'layout world_hash ' + layout.world_hash + ' != requested ' + hash };
        return null;
      }
      _lastFetchError = null;
      _putLru(_authoritativeCache, hash, layout, _AUTHORITATIVE_MAX);
      if (typeof onReady === 'function') onReady(layout);
      return layout;
    })
    .catch((err) => {
      if (timer) clearTimeout(timer);
      _inFlight.delete(hash);
      _lastFetchError = {
        hash,
        code: (err && err.name === 'AbortError') ? 'FETCH_TIMEOUT' : 'FETCH_FAILED',
        message: String((err && err.message) || err),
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
  let wgSig = '';
  if (effectiveWg) {
    if (typeof effectiveWg === 'string') wgSig = effectiveWg;
    else {
      try { wgSig = JSON.stringify(effectiveWg); }
      catch { wgSig = '__unserializable_world_gen__'; } // 循环引用不许炸 resolve
    }
  }
  const fbKey = `${roadNetworkHash(roadNetwork)}|${wgSig}|${seed != null ? seed : ''}`;

  const cachedFallback = _getLru(_fallbackCache, fbKey);
  if (cachedFallback) return cachedFallback;
  const compiled = compileWorld(roadNetwork, effectiveWg, seed);
  return _putFallback(fbKey, compiled);
}

/** 清空全部缓存（供单元测试与切换场景隔离调用）。 */
export function clearWorldLayoutCache() {
  _authoritativeCache.clear();
  _inFlight.clear();
  _fallbackCache.clear();
  _lastFetchError = null;
}
