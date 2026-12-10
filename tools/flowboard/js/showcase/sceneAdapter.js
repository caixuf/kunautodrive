/**
 * sceneAdapter.js — 场景 JSON → vis scene frame 转换器（纯函数，零 THREE 依赖）
 *
 * 背景：3D 渲染（SceneDirector）完全数据驱动，只消费 `metrics.scene` 帧：
 *   { road_network, ego, entities:[...], construction_zones, lighting }
 * 而 `scenarios/*.json` 已经携带 road_network / ego / actors / traffic_lights /
 * construction_zones —— 与后端 flowsim 运行时发布到 topology 的 scene 帧同源。
 *
 * 本模块把「静态场景定义」转换成「可直接喂给 SceneDirector 的一帧快照」，
 * 让综合展示页 showcase.html 无需启动整条 C 管道即可 3D 预览任意场景。
 *
 * 单一事实源：浏览器展示页与门禁测试 (tests/vis_showcase_scenes.test.mjs)
 * 都 import 本模块做转换，避免 Python/JS 两份转换逻辑漂移。
 *
 * 静态快照约定：actor / ego 的速度分量 vx/vy 归零 —— 展示页不跑仿真，
 * 死推算 (DeadReckon) 会用 vx/vy 逐帧外推位置，若不归零车辆会永久漂走。
 * heading 在归零前由 vx/vy 推出并显式写入，保证车头朝向正确。
 */

import { worldToThree } from '../vis/math/Coord.js';
import { isInternalRoad } from '../vis/model/MapData.js';

/** 把 node 归一化为 [x, y, z] 三元组（缺 z 补 0），满足 FrameValidator arity=3。 */
function normalizeNodes(nodes) {
  if (!Array.isArray(nodes)) return nodes;
  return nodes.map((n) => {
    if (Array.isArray(n)) {
      return [n[0] || 0, n[1] || 0, n[2] || 0];
    }
    if (n && typeof n === 'object') {
      return [n.x || 0, n.y || 0, n.z || 0];
    }
    return [0, 0, 0];
  });
}

function polylineLength(nodes) {
  if (!Array.isArray(nodes) || nodes.length < 2) return 0;
  let total = 0;
  for (let i = 1; i < nodes.length; i++) {
    const a = nodes[i - 1], b = nodes[i];
    total += Math.hypot((b[0] || 0) - (a[0] || 0), (b[1] || 0) - (a[1] || 0));
  }
  return total;
}

/** road_network 透传 + 字段补全（length_m→length，nodes 归一化）。 */
function adaptRoadNetwork(rn) {
  if (!rn || !Array.isArray(rn.edges)) {
    return { edges: [] };
  }
  const edges = rn.edges.map((e, i) => {
    const normNodes = normalizeNodes(e.nodes);
    const rawLen = e.length != null ? Number(e.length) : (e.length_m != null ? Number(e.length_m) : 0);
    const len = rawLen > 0 ? rawLen : polylineLength(normNodes);
    return {
      id: e.id != null ? e.id : i,
      name: e.name != null ? e.name : (e.id != null ? String(e.id) : 'edge_' + i),
      type: e.type || 'road',
      lanes: e.lanes || 4,
      lane_width: e.lane_width || 3.5,
      // FrameValidator/roadNetworkHash 读 length；scenario 用 length_m 别名。
      length: len,
      length_m: e.length_m != null && Number(e.length_m) > 0 ? Number(e.length_m) : len,
      oneway: e.oneway === true,
      nodes: normNodes,
      speed_limit: e.speed_limit,
      bridge: e.bridge != null && e.bridge !== false,
      tunnel: e.tunnel != null && e.tunnel !== false,
      detail: e.detail || 'high',
      ramp_role: e.ramp_role,
      taper_length_m: e.taper_length_m,
      /* lane_taper（高架两端楔形过渡段）：RoadAxis / RoadView / WorldCompiler 都读它；
       * 白名单不透传会让展示页静默退化成等宽路面，与 headless 门禁几何不一致。 */
      lane_taper: e.lane_taper,
      /* RoadView.buildRampTransition 读 accel_length_m / decel_length_m 决定匝道渐变段长度；
       * 缺省会退化成 TAPER_DEFAULT_M=90。本场景实测透传前后几何逐顶点一致（no-op）。 */
      accel_length_m: e.accel_length_m,
      decel_length_m: e.decel_length_m,
    };
  });
  const res = { edges };
  if (Array.isArray(rn.junctions)) res.junctions = rn.junctions;
  if (Array.isArray(rn.map_junctions)) res.map_junctions = rn.map_junctions;
  if (rn.lane_data) res.lane_data = rn.lane_data;
  if (Array.isArray(rn.landuse)) res.landuse = rn.landuse;
  if (Number.isFinite(rn.focus_x)) res.focus_x = rn.focus_x;
  if (Number.isFinite(rn.focus_y)) res.focus_y = rn.focus_y;
  /* WorldCompiler / WorldLayoutClient 读 roadNetwork.world_gen（exclude_zones、
   * edge_overrides、preset、seed）。白名单不透传会让展示页静默退回默认预设 ——
   * park_to_park_city 的 world_gen 就在 road_network 里，不在顶层。 */
  if (rn.world_gen) res.world_gen = rn.world_gen;
  return res;
}

/**
 * 独立 HD map（maps/<id>/map.json）→ 前端 road_network。
 * 可视化与仿真解耦：主仪表盘在独立地图模式下用它生成 road_network，
 * 替代从 metrics.scene 读取的仿真路网。纯函数，零 THREE 依赖。
 * @param {object} map  map.json（{roads:[{id,type,lanes[],centerline,...}]}）
 * @returns {{edges: Array, lane_data: Object, map_junctions: Array}}
 */
export function mapToRoadNetwork(map) {
  if (!map || !Array.isArray(map.roads)) return { edges: [] };
  const visibleRoads = map.roads.filter((road) => road && !isInternalRoad(road));
  const res = adaptRoadNetwork({
    edges: visibleRoads.map((road) => ({
      ...road,
      name: road.id || road.name,
      nodes: road.centerline || road.nodes,
      lanes: Array.isArray(road.lanes) ? road.lanes.length : road.lanes,
      lane_width: Array.isArray(road.lanes) && road.lanes[0]
        ? road.lanes[0].width : road.lane_width,
      length: road.length_m,
      length_m: road.length_m,
      bridge: road.bridge != null && road.bridge !== false,
      tunnel: road.tunnel != null && road.tunnel !== false,
      detail: road.detail || 'high',
    })),
  });
  const laneData = {};
  for (const road of map.roads) {
    if (road && Array.isArray(road.lanes) && road.lanes.length) {
      if (road.id != null) laneData[String(road.id)] = road.lanes;
      if (road.name != null) laneData[String(road.name)] = road.lanes;
    }
  }
  res.lane_data = laneData;
  res.map_junctions = map.junctions || [];
  if (Array.isArray(map.landuse)) res.landuse = map.landuse;
  return res;
}

/** ego 定义 → scene.ego（速度归零，静态快照）。 */
function adaptEgo(ego) {
  if (!ego) return { type: 'ego', id: 0, x: 0, y: 0, heading: 0, speed: 0 };
  return {
    type: 'ego',
    id: 0,
    x: ego.x || 0,
    y: ego.y || 0,
    z: ego.z || 0,
    heading: ego.heading || 0,
    // 展示用初速度作为标注速度；vx/vy 归零防死推算漂移。
    speed: ego.init_speed != null ? ego.init_speed : (ego.speed != null ? ego.speed : 0),
    steer: 0,
    throttle: 0,
    brake: 0,
    vx: 0,
    vy: 0,
    length: ego.length != null ? ego.length : 4.6,
    width: ego.width != null ? ego.width : 2.0,
    lights: 0,
  };
}

/** 单个 actor → scene entity（车辆/行人）。 */
function adaptActor(a) {
  const vx = a.vx || 0;
  const vy = a.vy || 0;
  const speed = Math.hypot(vx, vy);
  // heading：优先显式字段，否则由速度向量推（ENU：heading=0 指 +x 东）。
  // 这里算的是 ENU 航向数据（与后端 flowsim 发布的 heading 同一坐标空间），
  // 不是 THREE rotationY，故不适用 Coord.directionToRotationY。 // exempt: ENU heading data
  let heading = 0;
  if (a.heading != null) heading = a.heading;
  else if (speed > 1e-6) heading = Math.atan2(vy, vx); // exempt: ENU heading data, not THREE rotation
  return {
    type: a.type || 'car',
    id: a.id,
    x: a.x || 0,
    y: a.y || 0,
    z: a.z || 0,
    heading,
    speed,
    // 静态快照：vx/vy 归零，避免死推算把车逐帧外推出场。
    vx: 0,
    vy: 0,
    steer: 0,
    throttle: 0,
    brake: 0,
    length: a.len != null ? a.len : (a.length != null ? a.length : undefined),
    width: a.wid != null ? a.wid : (a.width != null ? a.width : undefined),
    ai_state: a.ai_state || '',
    lights: 0,
  };
}

/** 单个红绿灯定义 → scene entity（type='tl'）。 */
function adaptTrafficLight(t) {
  const hasLeft = Boolean(t.has_left_arrow || (t.left_green_s > 0));
  const out = {
    type: 'tl',
    id: t.id,
    x: t.x || 0,
    // scenario 用 y_lane 表示灯所管辖车道的横向位置。
    y: t.y != null ? t.y : (t.y_lane != null ? t.y_lane : 0),
    z: t.z || 0,
    heading: t.heading != null ? t.heading : 0,
    // 静态展示默认绿灯（无仿真相位推进）。
    state: t.state || 'green',
    remain_s: 0,
  };
  if (hasLeft) {
    out.has_left_arrow = true;
    out.left_state = t.left_state || out.state;
  }
  return out;
}

/**
 * 场景 JSON → vis scene frame。
 * @param {object} raw  scenarios/*.json 解析后的对象
 * @returns {{road_network, ego, entities, construction_zones, lighting, t_us}}
 */
export function scenarioToScene(raw, staticMap) {
  raw = raw || {};
  const entities = [];

  const actors = Array.isArray(raw.actors) ? raw.actors : [];
  for (const a of actors) entities.push(adaptActor(a));

  const tls = Array.isArray(raw.traffic_lights) ? raw.traffic_lights : [];
  for (const t of tls) entities.push(adaptTrafficLight(t));

  const gates = Array.isArray(raw.etc_gates) ? raw.etc_gates : [];
  for (const g of gates) {
    entities.push({
      type: 'etc_gate',
      id: 5000 + (Number(g.id) || 0),
      x: g.x || 0,
      y: g.y || 0,
      z: g.z || 0,
      heading: g.heading != null ? g.heading : 0,
      state: g.state || (g.pass_through ? 'open' : 'closed'),
      gate_style: g.gate_style,
    });
  }

  const scene = {
    t_us: 0,
    scenario_name: raw.name || '',
    lighting: raw.lighting || 'day',
    weather: raw.weather,
    visibility_m: raw.visibility_m,
    road_network: raw.road_network
      ? adaptRoadNetwork(raw.road_network)
      : mapToRoadNetwork(staticMap),
    ego: adaptEgo(raw.ego),
    entities,
  };

  if (scene.road_network && scene.ego) {
    scene.road_network.focus_x = scene.ego.x || 0;
    scene.road_network.focus_y = scene.ego.y || 0;
    if (!Array.isArray(scene.road_network.landuse)
        && Array.isArray(scene.road_network.edges)
        && scene.road_network.edges.length > 2500) {
      const [fx, , fz] = worldToThree(scene.ego.x || 0, scene.ego.y || 0, 0);
      const r = 650;
      scene.road_network.landuse = [[[fx - r, fz - r], [fx + r, fz - r], [fx + r, fz + r], [fx - r, fz + r]]];
    }
  }

  /* world_gen is a top-level scenario field in scenarios/*.json, while
   * WorldCompiler reads roadNetwork.world_gen. Preserve it across the adapter
   * or showcase/map preview silently falls back to the default preset. */
  if (raw.world_gen) {
    scene.world_gen = raw.world_gen;
    if (scene.road_network) scene.road_network.world_gen = raw.world_gen;
  }

  if (raw.parking_bay) scene.parking_bay = raw.parking_bay;
  if (raw.parking_goal) scene.parking_goal = raw.parking_goal;
  if (raw.park_out) scene.park_out = raw.park_out;
  if (Array.isArray(raw.parking_slots)) scene.parking_slots = raw.parking_slots;
  if (Array.isArray(raw.friction_zones) && raw.friction_zones.length > 0) {
    scene.friction_zones = raw.friction_zones;
  }

  // OSM 建筑（单源真相）：从静态 map.json 透传 buildings[] 给前端 BuildingView。
  if (staticMap && Array.isArray(staticMap.buildings)) {
    scene.buildings = staticMap.buildings;
  }

  if (Array.isArray(raw.construction_zones) && raw.construction_zones.length > 0) {
    scene.construction_zones = raw.construction_zones.map((cz) => ({
      id: cz.id,
      x: cz.x || 0,
      y: cz.y || 0,
      length: cz.length || 0,
      width: cz.width || 0,
    }));
  }

  return scene;
}

/**
 * 包一层 topoData 结构（SceneDirector.update 期望 metrics.scene）。
 * @param {object} raw  scenarios/*.json 解析后的对象
 */
export function scenarioToTopoData(raw, staticMap) {
  return { metrics: { scene: scenarioToScene(raw, staticMap) } };
}
