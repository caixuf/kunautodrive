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
/* HASH_MISMATCH 是 hash 对齐竞态（启动期 topology scene 指纹与
 * layout 文件一新一旧、或多实例共用文件），对齐时刻不可预测：
 * 沿用 10s 冷却会让横幅在已对齐后最长再挂 10s（p2p v3 实测
 * 启动横幅约 30s 仿真含冷却 overshoot）。mismatch 单独走快速
 * 重试（在途去重仍在，单 hash ≤~1.3 req/s 本地接口），对齐后
 * ≤750ms 自清；其它失败（超时/5xx）保持 10s 防刷后端。 */
export const WORLD_LAYOUT_MISMATCH_RETRY_COOLDOWN_MS = 750;
/* mismatch 横幅宽限：同一请求 hash 的 mismatch 持续超过宽限才
 * 上横幅——启动对齐竞态在宽限内自清不误报；持续不一致（多
 * 实例共用文件等真故障）宽限后照常横幅显式报错。宽限内错误
 * 本体不隐藏：getWorldLayoutFetchError 与探针始终可查（含
 * firstAt/count/serverHash 对账），只是横幅面走
 * getWorldLayoutFetchErrorForBanner 门控。 */
export const WORLD_LAYOUT_MISMATCH_BANNER_GRACE_MS = 3000;
let _lastFetchError = null;   // {hash, code, message, at, firstAt, count, serverHash} 最近一次拉取失败（显式失败面）
let _mismatchEpisode = null;  // {hash, firstAt, lastAt, count, serverHash} 当前 mismatch 持续段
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

/** 横幅面 fetch 错误（hash 对齐门控）：HASH_MISMATCH 持续未超
 * 宽限时返回 null（启动对齐竞态不误报），超宽限照常返回；
 * 其它错误码立即返回（真故障不延迟）。nowMs 可注入供单测。
 * 错误本体始终经 getWorldLayoutFetchError 可查，不隐藏。 */
export function getWorldLayoutFetchErrorForBanner(hash, nowMs) {
  const err = getWorldLayoutFetchError(hash);
  if (!err || err.code !== 'HASH_MISMATCH') return err;
  const now = Number.isFinite(nowMs) ? nowMs : Date.now();
  const firstAt = Number.isFinite(err.firstAt) ? err.firstAt : err.at;
  return (now - firstAt >= WORLD_LAYOUT_MISMATCH_BANNER_GRACE_MS) ? err : null;
}

/* 记录一次失败并维护 mismatch 持续段：同请求 hash 的连续
 * mismatch 累计 count、保留 firstAt（serverHash 变化不重置
 * 宽限——多实例轮番覆盖文件时不许靠抖动无限推迟横幅）；
 * 请求 hash 变化（topology 已翻新指纹）开启新持续段。 */
function _recordFetchError(hash, code, message, serverHash) {
  const now = Date.now();
  if (code === 'HASH_MISMATCH') {
    if (!_mismatchEpisode || _mismatchEpisode.hash !== hash) {
      _mismatchEpisode = { hash, firstAt: now, lastAt: now, count: 0,
                           serverHash: serverHash || '' };
    }
    _mismatchEpisode.lastAt = now;
    _mismatchEpisode.count++;
    if (serverHash) _mismatchEpisode.serverHash = serverHash;
    _lastFetchError = { hash, code, message, at: now,
                        firstAt: _mismatchEpisode.firstAt,
                        count: _mismatchEpisode.count,
                        serverHash: _mismatchEpisode.serverHash };
  } else {
    _mismatchEpisode = null;
    _lastFetchError = { hash, code, message, at: now, firstAt: now,
                        count: 1, serverHash: serverHash || '' };
  }
  return _lastFetchError;
}

/* 权威 layout 全数组条目校验（E1，R4 补全）：核心数组
 * poles/trees/barriers.posts/spans 必须存在；可选数组
 * piers/signs/furniture/buildings/props 出现则必须是数组。
 * 全部数组逐条校验：条目须为非 null 对象（null/数组/原始值
 * 回归面——旧版只查 poles/trees 条目，barriers 与可选数组里
 * 的 null 条目照单上图，渲染层读 .x 直接抛错或落原点）、
 * x/y 严格有限数字且量级 ≤1e6m（与 MapData 坐标上界同口径，
 * 1e308 有限但上图即爆炸）、z/heading 出现则有限、尺寸字段
 * （len/length/width/depth/height/radius）出现则有限且在
 * [0,1e5]。总条目数设预算，防异常大 layout 校验/渲染挂死。 */
export const LAYOUT_COORD_LIMIT_M = 1e6;
export const LAYOUT_MAX_ENTRIES = 1000000;
const _CORE_ARRAYS = ['poles', 'trees'];
const _OPTIONAL_ARRAYS = ['piers', 'signs', 'furniture', 'buildings', 'props'];
const _SIZE_FIELDS = ['len', 'length', 'width', 'depth', 'height', 'radius'];
function _validateLayoutEntries(name, arr) {
  for (let i = 0; i < arr.length; i++) {
    const item = arr[i];
    if (!item || typeof item !== 'object' || Array.isArray(item)) {
      return 'layout ' + name + '[] 含非对象条目（下标 ' + i + '）';
    }
    if (typeof item.x !== 'number' || !Number.isFinite(item.x) ||
        typeof item.y !== 'number' || !Number.isFinite(item.y)) {
      return 'layout ' + name + '[] 含坏条目（坐标非有限，下标 ' + i + '）';
    }
    if (Math.abs(item.x) > LAYOUT_COORD_LIMIT_M ||
        Math.abs(item.y) > LAYOUT_COORD_LIMIT_M) {
      return 'layout ' + name + '[] 含超界坐标（量级超 ' +
        LAYOUT_COORD_LIMIT_M + 'm，下标 ' + i + '）';
    }
    if (item.z !== undefined &&
        (typeof item.z !== 'number' || !Number.isFinite(item.z) ||
         Math.abs(item.z) > 1e5)) {
      return 'layout ' + name + '[] 含坏 z（下标 ' + i + '）';
    }
    if (item.heading !== undefined &&
        (typeof item.heading !== 'number' || !Number.isFinite(item.heading))) {
      return 'layout ' + name + '[] 含坏 heading（下标 ' + i + '）';
    }
    for (const f of _SIZE_FIELDS) {
      const v = item[f];
      if (v !== undefined &&
          (typeof v !== 'number' || !Number.isFinite(v) || v < 0 || v > 1e5)) {
        return 'layout ' + name + '[] 含坏尺寸 ' + f + '（下标 ' + i + '）';
      }
    }
  }
  return '';
}
export function validateAuthoritativeLayout(layout, hash) {
  if (!layout || typeof layout !== 'object' || Array.isArray(layout)) return 'layout 不是对象';
  if (layout.world_hash !== hash) {
    /* 指纹不一致单独成码（HASH_MISMATCH）：多为多实例共用
     * /tmp/flow_world_layout.json 被其它场景覆盖，与内容
     * 校验失败（INVALID_LAYOUT）排查方向完全不同，不许混报。
     * 文案中文带双指纹，详情可直接对账。 */
    return 'HASH_MISMATCH:权威布局指纹不一致（请求 ' + hash +
      '，文件 ' + String(layout.world_hash) +
      '，多为多实例共用布局文件被其它场景覆盖）';
  }
  /* 预算早退（R5）：先只数各数组长度（形状/类型校验），总条目
   * 超预算立即拒绝，不逐条扫描——旧版扫完全部条目最后才查
   * 预算，异常大 layout 的校验成本与条目数成正比，预算形同
   * 虚设。条目级校验只在预算内执行。 */
  const arrays = [];
  let totalEntries = 0;
  for (const k of _CORE_ARRAYS) {
    if (!Array.isArray(layout[k])) return 'layout 缺核心数组 ' + k + '[]';
    arrays.push([k, layout[k]]);
    totalEntries += layout[k].length;
  }
  if (!layout.barriers || typeof layout.barriers !== 'object' ||
      Array.isArray(layout.barriers) ||
      !Array.isArray(layout.barriers.posts) || !Array.isArray(layout.barriers.spans)) {
    return 'layout 缺核心数组 barriers.posts/spans[]';
  }
  arrays.push(['barriers.posts', layout.barriers.posts]);
  arrays.push(['barriers.spans', layout.barriers.spans]);
  totalEntries += layout.barriers.posts.length + layout.barriers.spans.length;
  for (const k of _OPTIONAL_ARRAYS) {
    if (layout[k] === undefined) continue;
    if (!Array.isArray(layout[k])) {
      return 'layout 可选数组 ' + k + ' 类型错误';
    }
    arrays.push([k, layout[k]]);
    totalEntries += layout[k].length;
  }
  if (totalEntries > LAYOUT_MAX_ENTRIES) {
    return 'layout 总条目 ' + totalEntries + ' 超预算 ' + LAYOUT_MAX_ENTRIES;
  }
  for (const [name, arr] of arrays) {
    const bad = _validateLayoutEntries(name, arr);
    if (bad) return bad;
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
  if (_lastFetchError && _lastFetchError.hash === hash) {
    const cooldown = _lastFetchError.code === 'HASH_MISMATCH'
      ? WORLD_LAYOUT_MISMATCH_RETRY_COOLDOWN_MS
      : WORLD_LAYOUT_RETRY_COOLDOWN_MS;
    if (Date.now() - (_lastFetchError.at || 0) < cooldown) {
      return Promise.resolve(null);
    }
  }

  const generation = _generation;
  const url = `/api/world/layout?hash=${encodeURIComponent(hash)}`;
  /* 超时中止：旧 fetch 无超时，后端挂起时 _inFlight 永不释放，
   * 该 hash 永远停在 fallback 且无任何失败信号。 */
  const controller = (typeof globalThis.AbortController !== 'undefined')
    ? new globalThis.AbortController() : null;
  const timer = controller
    ? setTimeout(() => controller.abort(), WORLD_LAYOUT_FETCH_TIMEOUT_MS) : null;
  /* 双 deadline 并集：vehicle 15s controller 主守（含 body，clear 在
   * json 后）+ observe AbortSignal.timeout(20000) 兜底覆盖 body。 */
  const timeoutSignal = (typeof globalThis.AbortSignal !== 'undefined' &&
      globalThis.AbortSignal.timeout)
    ? globalThis.AbortSignal.timeout(20000) : null;
  const signal = (controller && timeoutSignal &&
      typeof globalThis.AbortSignal.any === 'function')
    ? globalThis.AbortSignal.any([controller.signal, timeoutSignal])
    : (controller ? controller.signal : timeoutSignal);
  let httpFailed = false;
  const promise = globalThis.fetch(url, signal ? { signal } : undefined)
    .then(async (resp) => {
      if (!resp || !resp.ok) {
        httpFailed = true;
        if (generation === _generation) {
          /* 409 = 服务端指纹校验拒绝（文件属其它场景），
           * 与内容校验失败分开报，排查指向多实例共用文件。
           * 409 body 带服务端当前文件指纹 current_hash，
           * 记录进错误面对账（请求 hash vs 文件 hash 谁旧）。 */
          const conflict = resp && resp.status === 409;
          let serverHash = '';
          if (conflict && resp && typeof resp.json === 'function') {
            try {
              const body = await resp.json();
              if (body && typeof body.current_hash === 'string') {
                serverHash = body.current_hash;
              }
            } catch (_e) { /* body 不可解析不掩盖 409 本体 */ }
          }
          if (generation === _generation) {
            _recordFetchError(hash,
              conflict ? 'HASH_MISMATCH'
                : 'HTTP_' + (resp ? resp.status : 'NO_RESPONSE'),
              conflict
                ? '权威布局指纹不一致（服务端文件属其它场景，多为多实例共用布局文件）'
                : 'world layout fetch failed',
              serverHash);
          }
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
        const mismatch = invalidReason.startsWith('HASH_MISMATCH:');
        _recordFetchError(hash,
          mismatch ? 'HASH_MISMATCH' : 'INVALID_LAYOUT',
          mismatch ? invalidReason.slice('HASH_MISMATCH:'.length)
                   : invalidReason,
          mismatch && layout && typeof layout.world_hash === 'string'
            ? layout.world_hash : '');
        return null;
      }
      if (_lastFetchError && _lastFetchError.hash === hash) _lastFetchError = null;
      if (_mismatchEpisode && _mismatchEpisode.hash === hash) _mismatchEpisode = null;
      _putLru(_authoritativeCache, hash, layout, _AUTHORITATIVE_MAX);
      if (typeof onReady === 'function') onReady(layout);
      return layout;
    })
    .catch((err) => {
      if (timer) clearTimeout(timer);
      if (generation !== _generation) return null;
      _inFlight.delete(hash);
      _recordFetchError(hash,
        (err && (err.name === 'AbortError' || err.name === 'TimeoutError'))
          ? 'FETCH_TIMEOUT' : 'FETCH_FAILED',
        String((err && err.message) || err), '');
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
  _mismatchEpisode = null;
}
