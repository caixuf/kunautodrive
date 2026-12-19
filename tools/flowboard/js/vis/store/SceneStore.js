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
    this.worldDiagnostics = null;   // layout.diagnostics（warnings/dropped），诊断徽标消费
    this.worldLayoutSource = '';    // authoritative 标记（world_engine / world_compiler_fallback）

    // ── 调试 ──
    this.showLabels = true;
    this.paused = false;
  }

  reset() {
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
 *     任一中间元素被替换即重算；world_gen 用内容签名（循环引用安全
 *     stringify），同引用改内容也重算。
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

/** 循环引用安全的稳定内容签名：重复引用记 [cycle]，其余字段照常混入，
 *  两个不同的循环 world_gen 不会因同为「不可序列化」而误命中缓存。 */
export function contentSignature(value) {
  if (value === null || value === undefined) return '';
  if (typeof value === 'string') return value;
  const seen = new WeakSet();
  try {
    return JSON.stringify(value, (k, v) => {
      if (v && typeof v === 'object') {
        if (seen.has(v)) return '[cycle]';
        seen.add(v);
      }
      return v;
    }) || '';
  } catch {
    return '[unserializable:' + typeof value + ']';
  }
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
    mjRef: rn.map_junctions || rn.junctions || null,
    mjRefs: _refsOf(rn.map_junctions || rn.junctions),
    ldRef: laneData,
    laneKeys,
    laneRefs,
    wgSig: contentSignature(rn.world_gen),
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
    }
  } else if (Array.isArray(rn.buildings)) return false;
  const mj = rn.map_junctions || rn.junctions || null;
  if (stamp.mjRef !== mj) return false;
  if (stamp.mjRefs) {
    if (!Array.isArray(mj) || stamp.mjRefs.length !== mj.length) return false;
    for (let i = 0; i < mj.length; i++) if (stamp.mjRefs[i] !== mj[i]) return false;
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
  return stamp.wgSig === contentSignature(rn.world_gen);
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
