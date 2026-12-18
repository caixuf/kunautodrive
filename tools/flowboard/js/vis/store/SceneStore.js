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
    // 默认 'live' = 无新鲜度信号的页面（展厅/地图预览）保持旧行为。
    this.freshness = 'live';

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
 *  缓存失效口径（V-C7 明确化，旧 WeakMap 只按对象引用缓存，注入/合并后
 *  hash 不变 → 世界不重建的假活）：
 *   - 校验戳：edges 数组引用/长度、首末 edge 引用、buildings 引用/长度、
 *     map_junctions / lane_data 引用与规模、world_gen 引用。任一变化重算。
 *     Director 每帧注入 buildings/map_junctions/lane_data、MapData 段合并
 *     push 新 edge，都会命中校验戳变化。
 *   - 仍不覆盖：同一 edge 对象内部 nodes 就地改写（首末引用不变）。这类
 *     改写方必须调 invalidateRoadNetworkHash(rn) 显式失效（MapData 段合并
 *     改已有 edge 时经 _data.version 换 synthRN 对象，见 SceneDirector）。
 *  hash 内容含影响世界编译的字段：edge 几何/类型/车道/oneway/tunnel/
 *  bridge/detail、buildings 规模与质心指纹、junctions/lane_data 规模。 */
const _rnHashCache = new WeakMap(); // rn -> {hash, stamp}
function _rnStamp(rn) {
  const edges = Array.isArray(rn.edges) ? rn.edges : [];
  const buildings = Array.isArray(rn.buildings) ? rn.buildings : null;
  return {
    edgesRef: rn.edges, edgesLen: edges.length,
    firstEdge: edges.length ? edges[0] : null,
    lastEdge: edges.length ? edges[edges.length - 1] : null,
    buildingsRef: rn.buildings || null,
    buildingsLen: buildings ? buildings.length : -1,
    mjRef: rn.map_junctions || null,
    mjLen: Array.isArray(rn.map_junctions) ? rn.map_junctions.length : -1,
    ldRef: rn.lane_data || null,
    ldLen: (rn.lane_data && typeof rn.lane_data === 'object')
      ? Object.keys(rn.lane_data).length : -1,
    wgRef: rn.world_gen || null,
  };
}
function _stampEqual(a, b) {
  return a.edgesRef === b.edgesRef && a.edgesLen === b.edgesLen &&
    a.firstEdge === b.firstEdge && a.lastEdge === b.lastEdge &&
    a.buildingsRef === b.buildingsRef && a.buildingsLen === b.buildingsLen &&
    a.mjRef === b.mjRef && a.mjLen === b.mjLen &&
    a.ldRef === b.ldRef && a.ldLen === b.ldLen && a.wgRef === b.wgRef;
}
export function roadNetworkHash(rn) {
  if (!rn || !Array.isArray(rn.edges)) return '';
  const stamp = _rnStamp(rn);
  const cached = _rnHashCache.get(rn);
  if (cached && _stampEqual(cached.stamp, stamp)) return cached.hash;
  const buildings = Array.isArray(rn.buildings) ? rn.buildings : [];
  /* buildings 指纹：数量 + 质心量化求和（同数量换一批楼也能区分，
   * 不必 stringify 数万栋楼）。非有限坐标跳过计数。 */
  let bSumX = 0, bSumY = 0, bFinite = 0;
  for (const b of buildings) {
    const bx = b && Number(b.x), by = b && Number(b.y);
    if (Number.isFinite(bx) && Number.isFinite(by)) {
      bSumX += Math.round(bx * 10); bSumY += Math.round(by * 10); bFinite++;
    }
  }
  const h = JSON.stringify({
    e: rn.edges.map(e => (e && typeof e === 'object') ? ({
      id: e.id ?? 0,
      name: e.name ?? '',
      type: e.type ?? '',
      lanes: e.lanes ?? 0,
      lane_width: e.lane_width ?? 0,
      length: e.length ?? e.length_m ?? 0,
      one_way: e.one_way ?? e.oneway ?? false,
      tunnel: !!e.tunnel, bridge: !!e.bridge, detail: e.detail ?? '',
      nodes: e.nodes ?? [],
    }) : null),
    b: [buildings.length, bFinite, bSumX, bSumY],
    mj: stamp.mjLen,
    ld: stamp.ldLen,
    wg: rn.world_gen ? 1 : 0,
  });
  _rnHashCache.set(rn, { hash: h, stamp });
  return h;
}

/** 显式失效某 roadNetwork 的 hash 缓存（就地改写 edge 内部几何后调用）。 */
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
  if (cached && cached.childCount === roadGroup.children.length &&
      cached.firstChild === roadGroup.children[0] &&
      cached.lastChild === roadGroup.children[roadGroup.children.length - 1]) {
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
  _centerCache.set(roadGroup, {
    center,
    childCount: roadGroup.children.length,
    firstChild: roadGroup.children[0],
    lastChild: roadGroup.children[roadGroup.children.length - 1],
  });
  return center;
}
