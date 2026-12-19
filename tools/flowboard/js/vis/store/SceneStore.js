import * as THREE from 'three';

/**
 * SceneStore.js — 单一数据源
 * 存储所有场景状态，View 只读。Director 写入。
 * 取代旧架构的 51 个模块级 let 全局变量。
 */

export class SceneStore {
  constructor() {
    // ── 道路网络 ──
    this.roadNetwork = null;        // { edges: [...], hash: string }
    this.roadHash = '';             // 用于 diff 检测
    this.worldLayout = null;        // Authoritative WorldEngine layout or compiler fallback
    this.worldLayoutHash = '';      // Active world_layout_hash
    this.isViaduct = false;         // 是否高架模式
    this.viaductVisLength = 0;      // 高架段实际建造长度（米），用于 wrap 周期；0 = 未建
    this.scenarioName = '';

    // ── ego ──
    this.ego = null;                // { x, y, heading, speed, steer, brake, throttle, lights, vx, vy, length, width, pitch, roll, mu_scale, road_grade }

    // ── 规划轨迹（planning_node 输出的全局 ENU 坐标点） ──
    this.trajectoryPath = null;     // [[x, y, v], ...]  全局 ENU 坐标，或 null

    // ── 实体列表 ──
    this.entities = [];             // [{ id, type, x, y, heading, speed, lights, ai_state, pitch, roll, mu_scale, road_grade, ... }]

    // ── M5: 预测、摩擦区、泊车目标与图层可见性 ──
    this.predictions = [];          // [{ id, x, y, vx, vy, branches: [...] }]
    this.frictionZones = [];        // [{ x_min, x_max, y_min, y_max, mu_scale, surface }]
    this.parkingGoal = null;        // { enabled, x, y, z, heading, width, length }
    this.parkOut = null;            // { enabled, slot_x, slot_y, slot_z, slot_heading, exit_x, exit_y, exit_z, exit_heading }
    this.parkingSlots = [];         // [{ x, y, z, heading, width, length, occupied }]
    this.facilities = [];           // [{ type, x, y, z, length, width, height, heading }]
    this.perceived = [];            // [{ id, type, x, y, vx, vy, length, width, confidence }]
    this.locMode = '';              // 'SLAM_INDOOR' | 'GNSS_FUSION' | ''
    this.bev = null;                // { count, age_ms }
    // 感知覆盖层数据源：gt=仅真值 / perception=仅感知输出 / diff=合并去重（默认）
    this.perceptionMode = 'diff';
    this.layerVisibility = {
      predictions: true,
      perception: true,
      corridor: true,
      buildings: true,
    };

    // ── 环境配置 ──
    this.env = {
      isNight: false,
      lighting: 'day',
      weather: 'clear',
      visibilityM: 20000,
    };

    // ── 性能档位 ──
    this.perfTier = 'high';         // high / medium / low

    // ── 数据新鲜度（F0-C3 五态，SceneDirector.setFreshness 写入）──
    // live/demo 才推进导演；stale/disconnected/unknown 冻结最后已知位姿。
    // 默认 'unknown'：无新鲜度信号不许假装 live（R2）。展厅/地图预览等
    // 离线页须显式声明 body[data-freshness=demo]，主应用由 app.js 判读写入。
    this.freshness = 'unknown';
    // 真帧标识（R5）：SceneDirector.update 从后端 scene.t_us
    // 生产写入，五面探针/横幅/HUD 同读此值做同帧对账；
    // 无真帧为 null，不编造序号。
    this.frameId = null;
    this.worldDiagnostics = null;   // layout.diagnostics（warnings/dropped），诊断徽标消费
    this.worldLayoutSource = '';    // authoritative 标记（world_engine / world_compiler_fallback）
    this.worldLayoutRequestedHash = ''; // 本帧请求的权威 hash（fetch 错误按 hash 过滤）
    this.workerTopology = null;     // Worker 生产接线最近审计 {roadHash,droppedEntities,at}

    // ── 调试 ──
    this.showLabels = true;
    this.paused = false;
  }

  reset() {
    /* 诊断复位（R3）：切场景/reset 不许把上一世界的 diagnostics/
     * layout 来源/hash/Worker 审计带进新世界，徽标会误报旧降级。 */
    this.worldDiagnostics = null;
    this.worldLayout = null;
    this.worldLayoutHash = '';
    this.worldLayoutSource = '';
    this.worldLayoutRequestedHash = '';
    this.workerTopology = null;
    this.freshness = 'unknown';
    this.frameId = null;
    this.predictions = [];
    this.frictionZones = [];
    this.parkingGoal = null;
    this.parkOut = null;
    this.parkingSlots = [];
    this.facilities = [];
    this.perceived = [];
    this.locMode = '';
    this.bev = null;
    this.perceptionMode = 'diff';
    this.layerVisibility = {
      predictions: true,
      perception: true,
      corridor: true,
      buildings: true,
    };
  }
}

export function createSceneStore() {
  return new SceneStore();
}

/** 计算 road_network 的 hash，用于 diff 检测。
 *  缓存失效口径（V-C7 R2，旧校验戳只看首末 edge/buildings 规模、
 *  world_gen/lane_data 只看引用，中间元素替换/内容改写看不见）：
 *   - 校验戳覆盖全部元素引用：edges 及其 nodes 数组、buildings、
 *     map_junctions、lane_data 的键/车道数组/车道/centerline 引用，
 *     任一中间元素被替换即重算；world_gen 用增量指纹（循环/共享引用安全、
 *     不 stringify），同引用改内容也重算。
 *   - 仍不覆盖：同一对象内部坐标就地改写（引用全不变）。这类改写方
 *     必须调 invalidateRoadNetworkHash(rn) 显式失效——真实调用方：
 *     SceneDirector 在 MapData 段合并 version 变化时对 synthRN 调用
 *     （段合并就地 Object.assign 已有 edge）。
 *  hash 内容为 64 位内容指纹（双 FNV-1a），覆盖 edge 几何/类型/车道/
 *  oneway/tunnel/bridge/detail、buildings 位置/尺寸/朝向/footprint、
 *  junctions 位置/半径、lane_data 每条车道宽度与全部 centerline 点、
 *  world_gen 内容。旧实现返回整段 JSON.stringify（大图数百 KB 字符串
 *  每帧参与 key 拼接/比较），指纹化后 key 恒定短串；重算成本为
 *  O(节点+车道点) 一次混入，缓存命中只比引用戳。 */
const _rnHashCache = new WeakMap(); // rn -> {hash, stamp}

/* 严格数字：null/布尔/空串/对象一律 NaN（Number(null)=0、Number(true)=1
 * 曾让坏坐标在指纹里冒充原点/1m）。数字串接受（JSON 通道偶有字符串数）。 */
function _strictNum(v) {
  if (typeof v === 'number') return Number.isFinite(v) ? v : NaN;
  if (typeof v === 'string' && v.trim() !== '') {
    const n = Number(v);
    return Number.isFinite(n) ? n : NaN;
  }
  return NaN;
}

/** 循环引用安全的稳定内容签名：仅祖先链上的重复引用记 [cycle]，
 * 共享引用（同一子对象被两处引用、非环）每处都展开——旧 WeakSet
 * 全局 seen 把第二处共享引用也记 [cycle]，只差在第二处内容的两个
 * world_gen 签名相同、误命中同一 fallback。键排序保证字段顺序
 * 不同但内容相同的配置签名一致。 */
export function contentSignature(value) {
  if (value === null || value === undefined) return '';
  if (typeof value === 'string') return value;
  const ancestors = new Set();
  const ser = (v) => {
    if (v === null) return 'null';
    if (v === undefined) return 'undefined';
    const t = typeof v;
    if (t === 'number') return Number.isFinite(v) ? String(v) : 'num:' + String(v);
    if (t === 'boolean' || t === 'bigint') return String(v);
    if (t === 'string') return JSON.stringify(v);
    if (t !== 'object') return t + ':' + String(v);
    if (ancestors.has(v)) return '"[cycle]"';
    ancestors.add(v);
    try {
      if (Array.isArray(v)) return '[' + v.map(ser).join(',') + ']';
      const keys = Object.keys(v).sort();
      return '{' + keys.map(k => JSON.stringify(k) + ':' + ser(v[k])).join(',') + '}';
    } finally {
      ancestors.delete(v);
    }
  };
  try { return ser(value); } catch { return '[unserializable:' + typeof value + ']'; }
}

/** world_gen 增量指纹（R3 消每帧 stringify，R4 getter 兜底+
 * 深度/量化口径登记）：遍历时逐值混入双 FNV，不建大字符串、
 * 不分配中间数组；共享引用每处展开、真环记 cycle 标记。
 * roadNetworkHash 校验戳与 fallback key 每帧走这里，成本为
 * O(节点数) 数值运算，远低于 JSON.stringify 全量序列化。
 * 同引用改内容仍可检出（每帧重走指纹，不按引用缓存结果）。
 * 已知量化/深度边界（登记，非缺陷掩盖）：
 * - 数字按 0.001 量化混入：差 <0.001 的 world_gen 数值改动
 *   指纹不变（配置量级下无渲染差异）；
 * - 嵌套深度超 WG_FINGERPRINT_MAX_DEPTH 的子树记深度标记，
 *   仅在该深度以下不同的配置指纹相同；
 * - 抛错 getter 的键记 unreadable 标记混入（键名仍入混），
 *   其余键照常参与指纹——旧版 getter 抛错直接炸穿每帧
 *   hash/resolve 路径。 */
const _wgKeyHash = new Map(); // 键名 -> 预混值，避免每帧逐字混键
function _keyMix(k) {
  let v = _wgKeyHash.get(k);
  if (v === undefined) {
    v = 2166136261 >>> 0;
    for (let i = 0; i < k.length; i++) v = Math.imul(v ^ k.charCodeAt(i), 16777619) >>> 0;
    if (_wgKeyHash.size > 512) _wgKeyHash.clear();
    _wgKeyHash.set(k, v);
  }
  return v;
}
const _wgStrHash = new Map(); // 短字符串值预混（kind/preset 等重复值）
function _strMix(str) {
  let v = _wgStrHash.get(str);
  if (v === undefined) {
    v = 2166136261 >>> 0;
    for (let i = 0; i < str.length; i++) v = Math.imul(v ^ str.charCodeAt(i), 16777619) >>> 0;
    if (_wgStrHash.size > 1024) _wgStrHash.clear();
    _wgStrHash.set(str, v);
  }
  return v;
}
/* 增量节点缓存：对象/数组节点指纹按快照校验复用（同引用深处
 * 改值递归校验可检出）；新对象走快混路径。指纹对经深度槽位
 * 传递，避免每值分配数组/闭包（2000 props 时分配是主成本）。
 * 含环子树不入缓存（指纹依赖入口，防误复用）。 */
const _wgNodeCache = new WeakMap(); // node -> {keys, vals, childH1, childH2, h1, h2, isArray}
export const WG_FINGERPRINT_MAX_DEPTH = 64;
const _pairH1 = new Array(80).fill(0);
const _pairH2 = new Array(80).fill(0);
const _pairTainted = new Array(80).fill(false);
function _wgPrim(v, depth) {
  let h1 = 2166136261 >>> 0, h2 = 4242424242 >>> 0;
  const step = (x0) => {
    const x = x0 >>> 0;
    h1 = Math.imul(h1 ^ x, 16777619) >>> 0;
    h2 = Math.imul(h2 ^ (x + 2654435769), 16777619) >>> 0;
    h2 = (h2 ^ (h2 >>> 13)) >>> 0;
  };
  if (v === null) step(11);
  else if (v === undefined) step(12);
  else if (typeof v === 'number') {
    step(13);
    if (!Number.isFinite(v)) step(v !== v ? 101 : (v > 0 ? 102 : 103));
    else {
      step(Math.round(v * 1000));
      if (Math.abs(v) >= 4294967) step(Math.floor(v / 4294967));
    }
  } else if (typeof v === 'string') {
    step(14); step(v.length); step(_strMix(v));
  } else if (typeof v === 'boolean') step(v ? 15 : 16);
  else { step(17); step(String(v).length); }
  _pairH1[depth] = h1; _pairH2[depth] = h2; _pairTainted[depth] = false;
}
function _wgRead(obj, key) {
  try { return { ok: true, value: obj[key] }; }
  catch { return { ok: false, value: undefined }; }
}
function _wgNode(v, ancestors, validated, depth) {
  if (!v || typeof v !== 'object') { _wgPrim(v, depth); return; }
  if (depth > WG_FINGERPRINT_MAX_DEPTH) {
    _pairH1[depth] = 18; _pairH2[depth] = 19; _pairTainted[depth] = true; return;
  }
  if (ancestors.includes(v)) {
    _pairH1[depth] = 19; _pairH2[depth] = 18; _pairTainted[depth] = true; return;
  }
  const cached = _wgNodeCache.get(v);
  if (cached && validated.has(v)) {
    _pairH1[depth] = cached.h1; _pairH2[depth] = cached.h2;
    _pairTainted[depth] = false; return;
  }
  ancestors.push(v);
  let tainted = false;
  if (cached) {
    const keys = Object.keys(v);
    let valid = keys.length === cached.keys.length &&
      Array.isArray(v) === cached.isArray;
    if (valid) {
      for (let i = 0; i < keys.length; i++) {
        if (keys[i] !== cached.keys[i]) { valid = false; break; }
        const read = _wgRead(v, keys[i]);
        if (!read.ok) { valid = false; break; }
        const cur = read.value;
        if (cur !== cached.vals[i] &&
            (!cur || typeof cur !== 'object' ||
             !cached.vals[i] || typeof cached.vals[i] !== 'object')) {
          valid = false; break;
        }
        if (cur && typeof cur === 'object') {
          _wgNode(cur, ancestors, validated, depth + 1);
          if (_pairTainted[depth + 1]) tainted = true;
          if (_pairH1[depth + 1] !== cached.childH1[i] ||
              _pairH2[depth + 1] !== cached.childH2[i]) { valid = false; break; }
        }
      }
    }
    if (valid && !tainted) {
      ancestors.pop();
      validated.add(v);
      _pairH1[depth] = cached.h1; _pairH2[depth] = cached.h2;
      _pairTainted[depth] = false; return;
    }
  }
  const keys = Object.keys(v);
  const vals = new Array(keys.length);
  const childH1 = new Array(keys.length);
  const childH2 = new Array(keys.length);
  let h1 = 2166136261 >>> 0, h2 = 4242424242 >>> 0;
  const step = (x0) => {
    const x = x0 >>> 0;
    h1 = Math.imul(h1 ^ x, 16777619) >>> 0;
    h2 = Math.imul(h2 ^ (x + 2654435769), 16777619) >>> 0;
    h2 = (h2 ^ (h2 >>> 13)) >>> 0;
  };
  step(Array.isArray(v) ? 20 : 21);
  step(keys.length);
  for (let i = 0; i < keys.length; i++) {
    const read = _wgRead(v, keys[i]);
    if (!read.ok) {
      /* getter 抛错兜底：记 unreadable 标记（含键名）继续其余键，
       * 不炸穿每帧路径；含不可读键的子树不入节点缓存（tainted），
       * getter 恢复后指纹随之恢复可检出。 */
      tainted = true;
      vals[i] = undefined;
      childH1[i] = 2147483646; childH2[i] = 2147483645;
      step(_keyMix(keys[i]));
      step(childH1[i]); step(childH2[i]);
      continue;
    }
    const cur = read.value;
    vals[i] = cur;
    _wgNode(cur, ancestors, validated, depth + 1);
    if (_pairTainted[depth + 1]) tainted = true;
    childH1[i] = _pairH1[depth + 1];
    childH2[i] = _pairH2[depth + 1];
    step(_keyMix(keys[i]));
    step(childH1[i]); step(childH2[i]);
  }
  ancestors.pop();
  if (!tainted) {
    _wgNodeCache.set(v, { keys, vals, childH1, childH2, h1, h2,
      isArray: Array.isArray(v) });
    validated.add(v);
  }
  _pairH1[depth] = h1; _pairH2[depth] = h2; _pairTainted[depth] = tainted;
}
export function worldGenFingerprint(value) {
  if (value === null || value === undefined) return '';
  try {
    _wgNode(value, [], new Set(), 0);
  } catch {
    /* Proxy/Object.keys 抛错等极端宿主：稳定兜底指纹不炸帧路径
     * （不同不可读配置可能同指纹，属登记边界）。 */
    return 'wg_unreadable';
  }
  return 'wg_' + _pairH1[0].toString(16).padStart(8, '0') +
    _pairH2[0].toString(16).padStart(8, '0');
}

function _refsOf(arr) {
  return Array.isArray(arr) ? arr.slice() : null;
}
function _rnStamp(rn) {
  const edges = Array.isArray(rn.edges) ? rn.edges : [];
  const laneData = (rn.lane_data && typeof rn.lane_data === 'object') ? rn.lane_data : null;
  const laneKeys = laneData ? Object.keys(laneData) : [];
  const laneRefs = [];
  for (const k of laneKeys) {
    const lanes = laneData[k];
    laneRefs.push(lanes);
    if (Array.isArray(lanes)) {
      for (const lane of lanes) {
        laneRefs.push(lane);
        laneRefs.push(lane && typeof lane === 'object' ? lane.centerline : null);
      }
    }
  }
  return {
    edgesRef: rn.edges,
    edgeRefs: _refsOf(edges),
    nodeRefs: edges.map(e => (e && typeof e === 'object') ? e.nodes : null),
    buildingsRef: rn.buildings || null,
    buildingRefs: _refsOf(rn.buildings),
    /* footprint/polygon 数组引用入戳（R3）：中间建筑换 footprint、
     * 中间路口换 polygon 旧戳看不见，hash 不变不重建。 */
    footprintRefs: (Array.isArray(rn.buildings) ? rn.buildings : [])
      .map(b => (b && typeof b === 'object') ? (b.footprint || null) : null),
    mjRef: rn.map_junctions || rn.junctions || null,
    mjRefs: _refsOf(rn.map_junctions || rn.junctions),
    polygonRefs: (Array.isArray(rn.map_junctions || rn.junctions)
      ? (rn.map_junctions || rn.junctions) : [])
      .map(j => (j && typeof j === 'object') ? (j.polygon || null) : null),
    ldRef: laneData,
    laneKeys,
    laneRefs,
    wgSig: worldGenFingerprint(rn.world_gen),
  };
}
/* 无分配比对：缓存命中路径每帧走，不新建引用数组（大图 2000 边/
 * 5000 楼/6000 车道时建戳分配曾达 ~1.1ms/call）。 */
function _stampMatches(stamp, rn) {
  if (stamp.edgesRef !== rn.edges) return false;
  const edges = rn.edges;
  if (stamp.edgeRefs.length !== edges.length) return false;
  for (let i = 0; i < edges.length; i++) {
    if (stamp.edgeRefs[i] !== edges[i]) return false;
    const nodes = (edges[i] && typeof edges[i] === 'object') ? edges[i].nodes : null;
    if (stamp.nodeRefs[i] !== nodes) return false;
  }
  if (stamp.buildingsRef !== (rn.buildings || null)) return false;
  if (stamp.buildingRefs) {
    if (!Array.isArray(rn.buildings) ||
        stamp.buildingRefs.length !== rn.buildings.length) return false;
    for (let i = 0; i < rn.buildings.length; i++) {
      if (stamp.buildingRefs[i] !== rn.buildings[i]) return false;
      const fp = (rn.buildings[i] && typeof rn.buildings[i] === 'object')
        ? (rn.buildings[i].footprint || null) : null;
      if (!stamp.footprintRefs || stamp.footprintRefs[i] !== fp) return false;
    }
  } else if (Array.isArray(rn.buildings)) return false;
  const mj = rn.map_junctions || rn.junctions || null;
  if (stamp.mjRef !== mj) return false;
  if (stamp.mjRefs) {
    if (!Array.isArray(mj) || stamp.mjRefs.length !== mj.length) return false;
    for (let i = 0; i < mj.length; i++) {
      if (stamp.mjRefs[i] !== mj[i]) return false;
      const poly = (mj[i] && typeof mj[i] === 'object') ? (mj[i].polygon || null) : null;
      if (!stamp.polygonRefs || stamp.polygonRefs[i] !== poly) return false;
    }
  } else if (Array.isArray(mj)) return false;
  const laneData = (rn.lane_data && typeof rn.lane_data === 'object') ? rn.lane_data : null;
  if (stamp.ldRef !== laneData) return false;
  if (laneData) {
    const keys = Object.keys(laneData);
    if (keys.length !== stamp.laneKeys.length) return false;
    let li = 0;
    for (let ki = 0; ki < keys.length; ki++) {
      if (stamp.laneKeys[ki] !== keys[ki]) return false;
      const lanes = laneData[keys[ki]];
      if (stamp.laneRefs[li++] !== lanes) return false;
      if (Array.isArray(lanes)) {
        for (const lane of lanes) {
          if (stamp.laneRefs[li++] !== lane) return false;
          const cl = (lane && typeof lane === 'object') ? lane.centerline : null;
          if (stamp.laneRefs[li++] !== cl) return false;
        }
      }
    }
    if (li !== stamp.laneRefs.length) return false;
  }
  return stamp.wgSig === worldGenFingerprint(rn.world_gen);
}

function _mixer() {
  let h1 = 2166136261 >>> 0, h2 = 4242424242 >>> 0;
  const step = (v) => {
    const x = v >>> 0;
    h1 = Math.imul(h1 ^ x, 16777619) >>> 0;
    h2 = Math.imul(h2 ^ (x + 2654435769), 16777619) >>> 0;
    h2 = (h2 ^ (h2 >>> 13)) >>> 0;
  };
  return {
    num(v, scale = 100) {
      const n = _strictNum(v);
      if (!Number.isFinite(n)) { step(2147483647); return; }
      step(Math.round(n * scale));
    },
    str(v) {
      const s = v === null || v === undefined ? '' : String(v);
      step(s.length);
      for (let i = 0; i < s.length; i++) step(s.charCodeAt(i));
    },
    bool(v) { step(v ? 1 : 0); },
    point(p) {
      if (Array.isArray(p)) { this.num(p[0]); this.num(p[1]); this.num(p[2]); }
      else if (p && typeof p === 'object') { this.num(p.x); this.num(p.y); this.num(p.z); }
      else step(2147483646);
    },
    hex() {
      return h1.toString(16).padStart(8, '0') + h2.toString(16).padStart(8, '0');
    },
  };
}

export function roadNetworkHash(rn) {
  if (!rn || !Array.isArray(rn.edges)) return '';
  const cached = _rnHashCache.get(rn);
  if (cached && _stampMatches(cached.stamp, rn)) return cached.hash;
  const stamp = _rnStamp(rn);
  const m = _mixer();
  m.str('edges'); m.num(rn.edges.length, 1);
  for (const e of rn.edges) {
    if (!e || typeof e !== 'object') { m.str('null-edge'); continue; }
    m.str(e.id); m.str(e.name); m.str(e.type);
    m.num(e.lanes, 1); m.num(e.lane_width, 1000);
    m.num(e.length !== undefined ? e.length : e.length_m);
    m.bool(e.one_way !== undefined ? e.one_way : e.oneway);
    m.bool(e.tunnel); m.bool(e.bridge); m.str(e.detail);
    const nodes = Array.isArray(e.nodes) ? e.nodes : [];
    m.num(nodes.length, 1);
    for (const n of nodes) m.point(n);
  }
  const buildings = Array.isArray(rn.buildings) ? rn.buildings : [];
  m.str('buildings'); m.num(buildings.length, 1);
  for (const b of buildings) {
    if (!b || typeof b !== 'object') { m.str('null-bldg'); continue; }
    m.num(b.x); m.num(b.y); m.num(b.z);
    m.num(b.width); m.num(b.depth); m.num(b.height); m.num(b.heading, 1000);
    const fp = Array.isArray(b.footprint) ? b.footprint : [];
    m.num(fp.length, 1);
    for (const p of fp) m.point(p);
  }
  const junctions = Array.isArray(rn.map_junctions) ? rn.map_junctions
    : (Array.isArray(rn.junctions) ? rn.junctions : []);
  m.str('junctions'); m.num(junctions.length, 1);
  for (const j of junctions) {
    if (!j || typeof j !== 'object') { m.str('null-junc'); continue; }
    m.str(j.id); m.num(j.x); m.num(j.y); m.num(j.z); m.num(j.radius);
    const poly = Array.isArray(j.polygon) ? j.polygon : [];
    m.num(poly.length, 1);
    for (const p of poly) m.point(p);
  }
  const laneData = (rn.lane_data && typeof rn.lane_data === 'object') ? rn.lane_data : null;
  m.str('lane_data');
  if (laneData) {
    const keys = Object.keys(laneData).sort();
    m.num(keys.length, 1);
    for (const k of keys) {
      m.str(k);
      const lanes = Array.isArray(laneData[k]) ? laneData[k] : [];
      m.num(lanes.length, 1);
      for (const lane of lanes) {
        if (!lane || typeof lane !== 'object') { m.str('null-lane'); continue; }
        m.str(lane.id); m.num(lane.width, 1000); m.str(lane.type);
        const cl = Array.isArray(lane.centerline) ? lane.centerline : [];
        m.num(cl.length, 1);
        for (const p of cl) m.point(p);
      }
    }
  }
  m.str('world_gen'); m.str(stamp.wgSig);
  const h = 'rn2_' + m.hex();
  _rnHashCache.set(rn, { hash: h, stamp });
  return h;
}

/** 显式失效某 roadNetwork 的 hash 缓存（就地改写内部几何后调用）。 */
export function invalidateRoadNetworkHash(rn) {
  if (rn && typeof rn === 'object') _rnHashCache.delete(rn);
}

/**
 * 获取道路组的中心点坐标 {x, z}。
 * 流畅专题：roadGroup 只在 roadHash 变化时重建（SceneDirector.update 里
 * 新建对象），所以中心点可按 roadGroup 引用缓存（WeakMap）。原先每次调用
 * 都 new THREE.Box3().setFromObject() 遍历整棵路树，CameraRig 每帧调
 * 1~3 次 → 60fps 下显著 GC 压力。重建后旧 roadGroup 被 GC，缓存条目自动
 * 回收，无需手动失效。
 */
const _centerCache = new WeakMap(); // roadGroup -> {center, childCount, firstChild, lastChild}
const _centerBox = new THREE.Box3();
export function getCenter(roadGroup) {
  if (!roadGroup || !roadGroup.children || roadGroup.children.length === 0) {
    return { x: 0, z: 0 };
  }
  /* 校验戳：子节点增删/首末替换后重算（旧缓存只按 group 引用，
   * 同 group 内重建路面后中心点停在旧值、相机锚点漂移）。 */
  const cached = _centerCache.get(roadGroup);
  if (cached && cached.childRefs.length === roadGroup.children.length &&
      cached.childRefs.every((c, i) => c === roadGroup.children[i])) {
    return cached.center;
  }
  _centerBox.setFromObject(roadGroup);
  if (!isFinite(_centerBox.min.x) || !isFinite(_centerBox.max.x)) {
    return { x: 0, z: 0 };
  }
  const center = {
    x: (_centerBox.min.x + _centerBox.max.x) / 2,
    z: (_centerBox.min.z + _centerBox.max.z) / 2
  };
  _centerCache.set(roadGroup, { center, childRefs: roadGroup.children.slice() });
  return center;
}
