/**
 * TopologyWorker.js — Web Worker for FlowBoard Data Pipeline
 *
 * 消息契约（V-C7 单一事实源，WorkerBridge 同步兜底共用 processTopologyPayload，
 * 两条路径结果逐字段一致，不再各写一份）：
 *   请求 { id, type: 'PROCESS_TOPOLOGY', payload: object|string(JSON) }
 *   成功 { id, success: true,  result: { ok:true, scenarioName, roadHash,
 *          hasRoadNetwork, ego, entities, trajectoryPath, env, raw } }
 *   失败 { id, success: false, error: string, code: string }
 * 未知 type / 坏 JSON / 非对象载荷一律回失败响应（旧实现未知 type 静默
 * 不回，主线程 Promise 永久挂起）；无 id 的消息无法回 correlating 响应，
 * 直接忽略（不抛错炸 worker）。
 */

const g = typeof globalThis !== 'undefined' ? globalThis : null;

/* 仅在真 Worker 全局里注册监听：主线程 import 本模块（同步兜底共用纯
 * 函数）时 window 也有 addEventListener，旧守卫会在主线程误注册
 * message 监听、把页面 postMessage 当拓扑请求处理。 */
const _isWorkerScope = !!g && typeof g.WorkerGlobalScope !== 'undefined' &&
  g instanceof g.WorkerGlobalScope;

if (_isWorkerScope && typeof g.addEventListener === 'function') {
  g.addEventListener('message', function(e) {
    const data = (e && e.data) || {};
    const { id, type, payload } = data;
    if (id === null || id === undefined) return;
    const reply = (msg) => { if (typeof g.postMessage === 'function') g.postMessage(msg); };
    if (type !== 'PROCESS_TOPOLOGY') {
      reply({ id, success: false, code: 'UNKNOWN_TYPE',
              error: 'Unknown worker message type: ' + String(type) });
      return;
    }
    try {
      let parsed = payload;
      if (typeof payload === 'string') {
        try { parsed = JSON.parse(payload); }
        catch (err) {
          reply({ id, success: false, code: 'INVALID_JSON',
                  error: 'Topology payload is not valid JSON: ' + err.message });
          return;
        }
      }
      reply({ id, success: true, result: processTopologyPayload(parsed) });
    } catch (err) {
      reply({ id, success: false, code: 'PROCESS_FAILED',
              error: String((err && err.message) || err) });
    }
  });
}

export function processTopologyPayload(topoData) {
  if (!topoData || typeof topoData !== 'object' || Array.isArray(topoData)) {
    return { ok: false, code: 'INVALID_PAYLOAD', reason: 'Invalid object' };
  }

  let frame = topoData;
  if (topoData.metrics && topoData.metrics.scene) frame = topoData.metrics.scene;
  else if (topoData.scene) frame = topoData.scene;

  if (!frame || typeof frame !== 'object' || Array.isArray(frame)) {
    return { ok: false, code: 'INVALID_FRAME', reason: 'Invalid frame' };
  }

  const rn = frame.road_network || frame.roads;
  let roadHash = '';
  if (rn && Array.isArray(rn.edges)) {
    /* 指纹含全部节点（R2：旧式只混首末节点，中间节点改线形 hash
     * 不变）+ edge 影响渲染的字段。严格数字量化到 cm：null/true
     * 节点记坏点标记，不冒充原点。双 FNV 64 位。 */
    let h1 = 2166136261 >>> 0, h2 = 4242424242 >>> 0;
    const step = (v) => {
      const x = v >>> 0;
      h1 = Math.imul(h1 ^ x, 16777619) >>> 0;
      h2 = Math.imul(h2 ^ (x + 2654435769), 16777619) >>> 0;
      h2 = (h2 ^ (h2 >>> 13)) >>> 0;
    };
    const mixStr = (str) => {
      const s = str === null || str === undefined ? '' : String(str);
      step(s.length);
      for (let i = 0; i < s.length; i++) step(s.charCodeAt(i));
    };
    const mixNum = (v, scale = 100) => {
      const n = (typeof v === 'number' && Number.isFinite(v)) ? v
        : (typeof v === 'string' && v.trim() !== '' && Number.isFinite(Number(v))
          ? Number(v) : NaN);
      step(Number.isFinite(n) ? Math.round(n * scale) : 2147483647);
    };
    mixStr('edges'); step(rn.edges.length);
    for (const edge of rn.edges) {
      if (!edge || typeof edge !== 'object') { mixStr('null-edge'); continue; }
      mixStr(edge.id); mixStr(edge.name); mixStr(edge.type);
      mixNum(edge.lanes, 1); mixNum(edge.lane_width, 1000);
      mixNum(edge.length !== undefined ? edge.length : edge.length_m);
      step((edge.one_way !== undefined ? edge.one_way : edge.oneway) ? 1 : 0);
      step(edge.tunnel ? 1 : 0); step(edge.bridge ? 1 : 0); mixStr(edge.detail);
      const nodes = Array.isArray(edge.nodes) ? edge.nodes : [];
      step(nodes.length);
      for (const n of nodes) {
        if (Array.isArray(n)) { mixNum(n[0]); mixNum(n[1]); mixNum(n[2]); }
        else if (n && typeof n === 'object') { mixNum(n.x); mixNum(n.y); mixNum(n.z); }
        else step(2147483646);
      }
    }
    roadHash = 'rn_' + h1.toString(16).padStart(8, '0') +
      h2.toString(16).padStart(8, '0');
  }

  // Deduplicate entities by (type, id); id 缺失的实体不参与去重（无身份
  // 依据时保留，避免把多个无 id 实体误并成一个）。
  const rawEntities = Array.isArray(frame.entities) ? frame.entities : [];
  const validEntities = [];
  const seen = new Set();
  let droppedEntities = 0;
  for (let i = 0; i < rawEntities.length; i++) {
    const ent = rawEntities[i];
    if (ent && typeof ent === 'object' && ent.type === 'ego') continue; // ego 入实体表是常态，不计丢弃
    if (!ent || typeof ent !== 'object') { droppedEntities++; continue; }
    if (ent.id !== null && ent.id !== undefined) {
      const key = (ent.type || 'car') + ':' + ent.id;
      if (seen.has(key)) { droppedEntities++; continue; }
      seen.add(key);
    }
    validEntities.push(ent);
  }

  return {
    ok: true,
    scenarioName: frame.scenario_name || '',
    roadHash,
    hasRoadNetwork: !!(rn && Array.isArray(rn.edges) && rn.edges.length > 0),
    ego: frame.ego || null,
    entities: validEntities,
    droppedEntities,
    trajectoryPath: Array.isArray(frame.trajectory_path) ? frame.trajectory_path : null,
    env: {
      lighting: frame.lighting || 'day',
      weather: frame.weather || 'clear',
      visibilityM: Number.isFinite(frame.visibility_m) ? frame.visibility_m : 20000
    },
    raw: topoData
  };
}
