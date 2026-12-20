/**
 * SceneDirector.js — 场景导演
 * 接 scene/frame JSON → 写 SceneStore → 驱动各 View 更新。
 * diff 检测：road_network hash 变了才重建路。
 *
 * 数据校验（Step 1 重构）：对 frame / road_network / ego / entities 做轻量
 * schema 校验。校验失败不抛错（保持向后兼容），只 console.warn 一次，避免
 * 后端发坏 JSON 时前端静默继续渲染、用户看不到原因。
 */

import { createSceneStore, roadNetworkHash, invalidateRoadNetworkHash } from '../store/SceneStore.js';
import { mapDataForScenario } from '../model/MapData.js';
import { headingBetweenPoints } from '../math/Coord.js';
import { roadHeightAt } from '../math/RoadHeight.js';
import { createRoadView } from '../view/RoadView.js';
import { createGroundView } from '../view/GroundView.js';
import { createVehicleView } from '../view/VehicleView.js';
import { createConnectorView } from '../view/ConnectorView.js';
import { createTrafficLightView } from '../view/TrafficLightView.js';
import { createETCGateView } from '../view/ETCGateView.js';
import { createViaductView } from '../view/ViaductView.js';
import { createStreetlightView } from '../view/StreetlightView.js';
import { createBarrierView } from '../view/BarrierView.js';
import { createConstructionView } from '../view/ConstructionView.js';
import { createTreeView } from '../view/TreeView.js';
import { createBuildingView } from '../view/BuildingView.js';
import { createLabelView } from '../view/LabelView.js';
import { frameIdFromFrame } from '../view/PerceptionState.js';
import { createPerceptionView } from '../view/PerceptionView.js';
import { createEffectView } from '../view/EffectView.js';
import { createTrajectoryView } from '../view/TrajectoryView.js';
import { createRoadFacilityView } from '../view/RoadFacilityView.js';
import { createStreetFurnitureView } from '../view/StreetFurnitureView.js';
import { createWorldPropsView } from '../view/WorldPropsView.js';
import { createLaneDiagView } from '../view/LaneDiagView.js';
import { createGarageView } from '../view/GarageView.js';
import { resolveWorldLayout, fetchWorldLayout } from '../model/WorldLayoutClient.js';
import {
  tickDeadReckon, _dr,
  updateEntityDeadReckon, tickEntityDeadReckon, getEntitySmooth,
  pruneEntities, resetEntities, setDeadReckonFrozen,
  resetDeadReckonRejected,
} from '../core/DeadReckon.js';
import * as ViewRegistry from '../core/ViewRegistry.js';
import { createLayer } from '../core/Layer.js';
// Step 5 重构：纯函数 validateFrame 抽到 FrameValidator.js，
// 零 THREE 依赖，便于 tests/vis_director_validation.test.mjs 直接 import。
import { validateFrame, validateSceneFrame, cleanEntity } from './FrameValidator.js';
import { LANE_WIDTH, EDGE_TYPE, VIADUCT_VIS_LENGTH } from '../core/Constants.js';

// 向后兼容：原调用方从 SceneDirector import validateFrame。
export { validateFrame, validateSceneFrame, cleanEntity };

/* P0-2 前端防御：dead-reckon Map key 用 (type, id) 复合键。
 * 后端已保证 e.id（pool 索引）全局唯一，这里再做一道独立命名空间防御，
 * 即便未来后端 id 空间再次重叠（如 actor 与 tl 同 id），也不会在 _entities
 * Map 里互相覆盖导致车被拉向红绿灯位置。所有 dead-reckon 调用必须走此函数。 */
function entityDrKey(ent) {
  return ent.type + ':' + ent.id;
}

/* 帧真值速度域校验（R6 P2）：stale HUD/标签显 frameSpeed，
 * 9999/'fast' 这类腐蚀值不许原样上屏；域外回 null（显 —），
 * 与 labelSpeedOf 的 [-30,80] 显示域同口径。 */
function _frameSpeedOf(v) {
  return (typeof v === 'number' && Number.isFinite(v)
    && v >= -30 && v <= 80) ? v : null;
}

/* ego 尺寸严格数字 + 上界：null/true/天文尺寸回退默认/钳制。 */
function _egoDim(v, dflt, max) {
  return (typeof v === 'number' && isFinite(v) && v > 0) ? Math.min(v, max) : dflt;
}

/* 场景级道闸（scene.etc_gates）→ etc_gate 实体。
 *
 * 静态路径（showcase/sceneAdapter.js）早已把 raw.etc_gates 适配成 etc_gate
 * 实体，实时帧路径（后端 metrics.scene）此前没有消费端 —— 后端在 scene frame
 * 里带 etc_gates 时道闸完全不渲染。这里补上消费端，形状与 sceneAdapter 保持
 * 一致（id 空间 5000+，与后端 entity pool 索引隔离），并按 (type,id) 与 0.5m
 * 位置与已有 etc_gate 实体去重，防止后端同时发布实体时同一道闸画两次。
 * 标记 _fromSceneGates 便于下一帧先摘掉旧的再重建：帧里字段消失即消失。 */
function _sceneGateEntities(gates, base) {
  const out = [];
  const takenIds = new Set();
  const existing = [];
  for (const e of base) {
    if (!e || e.type !== 'etc_gate') continue;
    takenIds.add(String(e.id));
    existing.push(e);
  }
  for (const g of gates) {
    if (!g) continue;
    const gx = Number(g.x);
    const gy = Number(g.y);
    if (!Number.isFinite(gx) || !Number.isFinite(gy)) continue;
    const id = 5000 + (Number(g.id) || 0);
    if (takenIds.has(String(id))) continue;
    let dup = false;
    for (const e of existing) {
      if (Math.hypot((Number(e.x) || 0) - gx, (Number(e.y) || 0) - gy) < 0.5) { dup = true; break; }
    }
    if (dup) continue;
    takenIds.add(String(id));
    out.push({
      type: 'etc_gate',
      id: id,
      x: gx,
      y: gy,
      z: Number(g.z) || 0,
      heading: g.heading != null ? g.heading : 0,
      state: g.state || (g.pass_through ? 'open' : 'closed'),
      gate_style: g.gate_style,
      _fromSceneGates: true,
    });
  }
  return out;
}

/* 架构升级：View 插件注册 + 错误隔离（Qt 对象树 + 单向依赖思路）。
 * 所有 View 工厂在模块加载时注册一次，createSceneDirector 实例化时
 * 走 ViewRegistry.instantiateAll(scene)，update() 里所有 view 方法调用
 * 走 ViewRegistry.safeCall —— 单个 View 抛错只 log + 跳过，兄弟继续渲染。
 * 对应"一个模块坏了整个 3D 就坏了"的痛点。 */
ViewRegistry.register('road',         createRoadView);
ViewRegistry.register('ground',       createGroundView);
ViewRegistry.register('garage',       createGarageView);
ViewRegistry.register('vehicle',      createVehicleView);
ViewRegistry.register('connector',    createConnectorView);
ViewRegistry.register('trafficLight', createTrafficLightView);
ViewRegistry.register('etcGate',      createETCGateView);
ViewRegistry.register('viaduct',     createViaductView);
ViewRegistry.register('streetlight',  createStreetlightView);
ViewRegistry.register('barrier',      createBarrierView);
ViewRegistry.register('construction', createConstructionView);
ViewRegistry.register('tree',         createTreeView);
ViewRegistry.register('building',     createBuildingView);
ViewRegistry.register('label',        createLabelView);
ViewRegistry.register('perception',   createPerceptionView);
ViewRegistry.register('effect',       createEffectView);
ViewRegistry.register('trajectory',   createTrajectoryView);
ViewRegistry.register('roadFacility', createRoadFacilityView);
ViewRegistry.register('streetFurniture', createStreetFurnitureView);
ViewRegistry.register('worldProps',   createWorldPropsView);
/* 车道诊断叠加层（观测用）：默认关闭，由 app.js 的 K 键 / 场景视图开关 /
 * ?lanediag=1 打开，避免影响常规观感。 */
ViewRegistry.register('laneDiag',    createLaneDiagView);

export function createSceneDirector(scene) {
  const store = createSceneStore();
  store.perfTier = 'low';
  /* 实例化所有已注册 View。instantiateAll 内部已有 try/catch，
   * 工厂本身抛错不会炸整个 director。 */
  ViewRegistry.instantiateAll(scene);
  let lastRoadHash = '';
  let lastWorldKey = '';
  let lastStaticRN = null;
  let requestedLayoutHash = '';
  let egoLayerReset = false;
  let disposed = false;

  /* ── Layer 树（Qt 对象树 + 单向依赖）──────────────────────────
   * 4 个语义层，构成完整对象树。所有 View（静态 + 动态）都挂到 Layer，
   * dispose 时递归清理 geometry/material，不再需要手动管理生命周期。
   *
   * 层级：
   *   root
   *   ├── env     (ground, viaduct)              — 环境层
   *   ├── road     (road, streetlight, barrier, connector)  — 道路层
   *   ├── agent    (vehicle)                      — 智能体层
   *   └── infra    (trafficLight, etcGate)        — 路侧设施层
   *
   * 静态布局 View（road/ground/...）的 build 仍由 update() 内部条件性调用
   * （高架 vs 普通道路分支不同），不走 Layer.build（Layer 树只管递归 update
   * 和 dispose）。
   * 动态 View（vehicle/trafficLight/etcGate）每帧由 tickAnimation →
   * rootLayer.update(store, now) 递归调用，单个抛错只 log + 跳过。 */
  const rootLayer  = createLayer('root', scene);
  const envLayer   = rootLayer.addChild(createLayer('env', scene));
  const roadLayer  = rootLayer.addChild(createLayer('road', scene));
  const agentLayer = rootLayer.addChild(createLayer('agent', scene));
  const infraLayer = rootLayer.addChild(createLayer('infra', scene));
  /* View 实例从 ViewRegistry 取（register 后 instantiateAll 已建好），
   * 不再保留 9 个顶层 const —— ViewRegistry 是单一事实来源，避免双份引用。 */
  for (const [layerName, viewNames] of [
    ['env',   ['ground', 'viaduct', 'garage']],
    ['road',  ['road', 'streetlight', 'barrier', 'connector', 'tree', 'construction', 'roadFacility', 'streetFurniture', 'worldProps']],
    ['agent', ['vehicle', 'label', 'perception', 'effect', 'trajectory']],
    ['infra', ['trafficLight', 'etcGate', 'laneDiag']],
  ]) {
    const layer = rootLayer.findDescendant(layerName);
    for (const vn of viewNames) {
      const v = ViewRegistry.get(vn);
      if (v) layer.addView(v);
    }
  }

  /* 已 warn 过的字段 key 集合，避免 20Hz × N 字段刷屏。
   * key 形如 'ego.x' / 'entities[3].heading' / 'road_network.edges' */
  const _warned = new Set();
  function _warnOnce(key, msg) {
    if (_warned.has(key)) return;
    _warned.add(key);
    console.warn('[SceneDirector] ' + msg + ' (后续同类问题不再重复打印)');
  }

  /* 重置 warn 集合（测试 / 切场景时调用，避免漏掉新场景的问题） */
  function resetWarnings() { _warned.clear(); }

  /* ── 新鲜度门控（V-C7：stale 态导演不假活推进）──────────────────
   * F0-C3 五态经 main.js 从 body[data-freshness] 读入（app.js 已写，
   * 不新增跨组件耦合）。live/demo 正常推进；stale/disconnected/unknown
   * 冻结 DeadReckon（位姿停最后已知、显示速度衰减到 0），View 照常
   * 渲染冻结帧。无信号默认 unknown 冻结（展厅/地图预览显式 demo）。
   * 非法状态值显式拒绝、保持现值。
   * 单一真相源：store.freshness。同态不短路——initDeadReckon/外部
   * 复位可能清掉冻结而 store 仍 stale，每帧 tickAnimation 对齐
   * 冻结态到 store（旧同态短路使冻结永不恢复、假活推进）。 */
  const FRESHNESS_STATES = ['live', 'stale', 'disconnected', 'unknown', 'demo'];
  function _alignFrozen() {
    setDeadReckonFrozen(store.freshness !== 'live' && store.freshness !== 'demo');
  }
  function setFreshness(state) {
    if (!FRESHNESS_STATES.includes(state)) return false;
    store.freshness = state;
    _alignFrozen();
    return true;
  }
  function getFreshness() { return store.freshness; }

  function init() {
    ViewRegistry.safeCall('ground', 'build', 20000);
    const defaultRN = {
      edges: [{
        id: 0,
        name: 'highway',
        type: 'highway',
        lanes: 4,
        lane_width: LANE_WIDTH,
        length: 10000,
        oneway: false,
        nodes: [[0, 0, 0], [10000, 0, 0]]
      }]
    };
    update({ metrics: { scene: { road_network: defaultRN, ego: { x: 50, y: 0, heading: 0, speed: 0, z: 0 }, entities: [] } } });
  }

  function update(topoData) {
    /* 车道诊断数据先写 store，再走 scene 契约校验 —— LaneDiagView 读的是
     * metrics 里的 planning_debug / lane_match / perceived_lanes，即使某一帧
     * 的 metrics.scene 不完整，诊断叠加层也应显示最新值（观测优先于渲染）。 */
    const diagMetrics = (topoData && topoData.metrics) || {};
    store.planningDebug  = diagMetrics.planning_debug || null;
    store.laneMatch      = diagMetrics.lane_match || null;
    store.perceivedLanes = diagMetrics.perceived_lanes || null;
    store.locMode = (diagMetrics.fusion_localization && diagMetrics.fusion_localization.loc_mode)
      || store.locMode || '';

    /* Step 5 重构：校验逻辑下沉到 validateFrame / validateSceneFrame 纯函数，
     * update() 只负责把校验结果 emit 到 _warnOnce + 实际构建。 */
    const v = validateSceneFrame(topoData);
    if (!v.ok) {
      for (const w of v.warnings) _warnOnce(w.key, w.msg);
      // validate 失败清 frameId（R6 P2）：旧实现直接 return，
      // store.frameId 停在上一有效帧，五面探针/横幅/HUD 继续
      // 拿旧帧标识冒充当前同帧。失败帧无真标识，写 null。
      store.frameId = null;
      return;
    }
    for (const w of v.warnings) _warnOnce(w.key, w.msg);

    const { frame, clean, skipRoad, skipEgo, skipEntities } = v;
    // 真帧标识生产写入（R5）：后端 scene.t_us/frame_id 写进
    // store.frameId，五面探针与横幅/HUD DOM 同读此值；本帧
    // 无标识写 null，不沿用上一帧冒充同帧。
    store.frameId = frameIdFromFrame(frame, topoData);
    let { rn } = v;
    if (Object.prototype.hasOwnProperty.call(frame, 'scenario_name')) {
      store.scenarioName = frame.scenario_name || '';
    }
    if (store.env.userOverride) {
      if (store.env.userOverride.lighting) store.env.lighting = store.env.userOverride.lighting;
      if (store.env.userOverride.weather) store.env.weather = store.env.userOverride.weather;
      if (Number.isFinite(store.env.userOverride.visibilityM)) store.env.visibilityM = store.env.userOverride.visibilityM;
      store.env.isNight = store.env.lighting === 'night';
    } else {
      if (typeof frame.lighting === 'string') {
        store.env.lighting = frame.lighting;
        store.env.isNight = frame.lighting === 'night';
      }
      if (typeof frame.weather === 'string') store.env.weather = frame.weather;
      if (Number.isFinite(frame.visibility_m)) store.env.visibilityM = frame.visibility_m;
    }

    /* OSM 大地图静态段通道（2026-08-15）：scene/frame 静态段超 64KB 总线
     * 上限时 flowsim 省略 road_network（scene_pub.cpp），rn 为空 → 用
     * MapData 权威地图合成 road 级 edges（同一 /api/map/preview 数据源）。
     * md.edges 引用稳定，合成结果缓存到 md.synthRN，避免每帧新建对象
     * 触发 roadNetworkHash 全量 stringify。小地图 frame 自带 rn，不走此分支。 */
    if ((!rn || !Array.isArray(rn.edges) || rn.edges.length === 0) && !skipRoad) {
      const md0 = mapDataForScenario(store.scenarioName);
      if (md0 && md0.edges && md0.edges.length) {
        /* MapData 段合并就地改 edge 后 version+1：换 synthRN 对象使
         * roadNetworkHash 重算（旧引用缓存下合并永远不触发重建）。 */
        if (!md0.synthRN || md0.synthRN._mdVersion !== (md0.version || 1)) {
          /* 段合并就地改写已有 edge 内部几何，校验戳看不见：
           * 显式失效旧 synthRN 的 hash 缓存（invalidate 真实调用方）。 */
          if (md0.synthRN) invalidateRoadNetworkHash(md0.synthRN);
          md0.synthRN = { edges: md0.edges, _mdVersion: md0.version || 1 };
        }
        rn = md0.synthRN;
      }
    }

    if (rn && !skipRoad) {
      // OSM 建筑（单源真相）：scene frame 顶层 buildings[] 优先；frame 省略时
      // 回退 MapData 权威地图 buildings（大地图静态段省略场景）。
      if (frame && Array.isArray(frame.buildings)) rn.buildings = frame.buildings;
      else if (!rn.buildings) {
        const mdB = mapDataForScenario(store.scenarioName);
        if (mdB && mdB.buildings && mdB.buildings.length) rn.buildings = mdB.buildings;
      }
      /* P2 车道级数据：OSM 权威地图经 MapData 一次性取回后注入 map_junctions /
       * lane_data；注入标志位计入 roadNetworkHash → 数据到达帧恰好触发一次
       * view 重建。非 OSM 场景返回 null，走启发式兜底（零回归）。 */
      const md = mapDataForScenario(store.scenarioName);
      if (md) {
        if (!rn.map_junctions && md.junctions.length) rn.map_junctions = md.junctions;
        if (!rn.lane_data && Object.keys(md.laneData).length) rn.lane_data = md.laneData;
      }
      const hash = roadNetworkHash(rn);
      const frameLayoutHash = (clean && typeof clean.world_layout_hash === 'string')
        ? clean.world_layout_hash
        : (frame && typeof frame.world_layout_hash === 'string' ? frame.world_layout_hash : '');
      const edgesArr = Array.isArray(rn.edges) ? rn.edges : [];
      const isViaduct = edgesArr.length === 1 && edgesArr.some(e =>
        e && (e.name === EDGE_TYPE.VIADUCT_HIGHWAY || e.type === EDGE_TYPE.VIADUCT_HIGHWAY)
      );

      const rebuildStaticWorld = (layoutHash) => {
        if (disposed) return;
        const resolvedLayout = isViaduct
          ? null
          : resolveWorldLayout({ worldLayoutHash: layoutHash, roadNetwork: rn, mapData: md });
        const authTag = resolvedLayout ? `${resolvedLayout.authoritative || 'fb'}:${resolvedLayout.world_hash || ''}` : 'none';
        /* 停车区/施工区影响 tree/construction build，纳入 worldKey：
         * 旧 key 只看路网+layout，停车位变化后树仍种在车位里不重建。 */
        const pSig = Array.isArray(frame.parking_slots)
          ? frame.parking_slots.map((ps) => ps ? `${Math.round((Number(ps.x) || 0) * 10)},${Math.round((Number(ps.y) || 0) * 10)}` : '').join(';')
          : '';
        const cSig = Array.isArray(frame.construction_zones)
          ? frame.construction_zones.length + ':' + frame.construction_zones.map(
              (cz) => cz ? `${Math.round((Number(cz.x) || 0) * 10)},${Math.round((Number(cz.y) || 0) * 10)}` : '').join(';')
          : '';
        const nextWorldKey = `${hash}|${layoutHash}|${authTag}|p:${pSig}|c:${cSig}`;
        const roadChanged = hash !== lastRoadHash;
        /* 诊断面进 store（徽标消费）：即使世界未重建也要刷新，
         * 否则降级原因停在上一世界。 */
        store.worldDiagnostics = resolvedLayout ? (resolvedLayout.diagnostics || null) : null;
        store.worldLayoutSource = resolvedLayout ? (resolvedLayout.authoritative || '') : '';
        store.worldLayoutRequestedHash = layoutHash || '';
        if (!roadChanged && nextWorldKey === lastWorldKey) return;

        store.worldLayout = resolvedLayout;
        store.worldLayoutHash = resolvedLayout ? (resolvedLayout.world_hash || '') : '';

        if (roadChanged) {
          ViewRegistry.safeCall('road', 'build', rn);
          ViewRegistry.safeCall('construction', 'build', rn, frame.construction_zones);
          ViewRegistry.safeCall('ground', 'build', 20000, rn);
          ViewRegistry.safeCall('garage', 'build', rn, frame);
        }
        ViewRegistry.safeCall('streetFurniture', 'build', rn, { worldLayout: resolvedLayout });

        if (isViaduct) {
          const edge0 = edgesArr[0] || {};
          const laneCount = edge0.lanes || 4;
          const laneWidth = edge0.lane_width || 3.5;
          const actualLength = edge0.length || edge0.length_m || VIADUCT_VIS_LENGTH;
          ViewRegistry.safeCall('viaduct', 'build', { laneCount, laneWidth, length: actualLength, withEnvironment: true });
          ViewRegistry.safeCall('streetlight', 'build', { edges: [] });
          ViewRegistry.safeCall('barrier', 'build', { edges: [] });
          ViewRegistry.safeCall('tree', 'build', { edges: [] });
          ViewRegistry.safeCall('building', 'build', { edges: [] }, store);
          ViewRegistry.safeCall('worldProps', 'build', { edges: [] });
          store.isViaduct = true;
          store.viaductVisLength = actualLength;
        } else {
          const pZones = [];
          if (Array.isArray(frame.parking_slots)) {
            for (const ps of frame.parking_slots) {
              if (ps && Math.abs(Number(ps.z) || 0) < 1.5) pZones.push({ x: ps.x, y: ps.y });
            }
          }
          if (frame.parking_goal && frame.parking_goal.enabled && Math.abs(Number(frame.parking_goal.z) || 0) < 1.5) {
            pZones.push({ x: frame.parking_goal.x, y: frame.parking_goal.y });
          }
          const treeRn = pZones.length ? { ...rn, parking_zones: pZones } : rn;
          ViewRegistry.safeCall('streetlight', 'build', rn, resolvedLayout);
          ViewRegistry.safeCall('barrier', 'build', rn, resolvedLayout);
          ViewRegistry.safeCall('tree', 'build', treeRn, resolvedLayout);
          ViewRegistry.safeCall('building', 'build', rn, store);
          ViewRegistry.safeCall('worldProps', 'build', rn, { worldLayout: resolvedLayout });
          const edge0 = edgesArr[0] || {};
          const nodes = Array.isArray(edge0.nodes) ? edge0.nodes : [];
          const isStraight = edgesArr.length === 1 && nodes.length >= 2 && nodes.every((node) => {
            const y = Array.isArray(node) ? node[1] : node.y;
            const y0 = Array.isArray(nodes[0]) ? nodes[0][1] : nodes[0].y;
            return Math.abs((y || 0) - (y0 || 0)) < 1;
          });
          if (roadChanged) {
            if (isStraight) {
              ViewRegistry.safeCall('viaduct', 'build', {
                laneCount: 4,
                laneWidth: edge0.lane_width || LANE_WIDTH,
                length: Math.min(edge0.length || edge0.length_m || 1000, 1600),
                lateralOffset: 70,
                withNationalHighway: false,
                withEnvironment: false,
              });
            } else {
              ViewRegistry.safeCall('viaduct', 'build', { enabled: false });
            }
          }
          store.isViaduct = false;
          store.viaductVisLength = VIADUCT_VIS_LENGTH;
        }

        ViewRegistry.safeCall('connector', 'build', rn, { worldLayout: resolvedLayout });
        lastRoadHash = hash;
        lastWorldKey = nextWorldKey;
        store.roadNetwork = rn;
        store.roadHash = hash;
        if (roadChanged) {
          egoLayerReset = true;
          resetEntities();
        }
      };

      lastStaticRN = rn;
      rebuildStaticWorld(frameLayoutHash);

      if (frameLayoutHash && frameLayoutHash !== requestedLayoutHash && !isViaduct) {
        requestedLayoutHash = frameLayoutHash;
        fetchWorldLayout(frameLayoutHash, () => {
          /* 回调时复核仍是当前请求的 hash：场景已切走时旧 layout
           * 不许把世界重建成上一场景的设施。 */
          if (!disposed && lastStaticRN === rn && requestedLayoutHash === frameLayoutHash) {
            rebuildStaticWorld(frameLayoutHash);
          }
        }).then((layout) => {
          /* 拉取失败（超时/HTTP）清请求标记，下一帧经客户端冷却后
           * 重试——旧版一次超时永久停在 fallback 还挂降级徽标。 */
          if (!layout && requestedLayoutHash === frameLayoutHash) {
            requestedLayoutHash = '';
          }
        });
      }
    }

    if (frame.ego !== undefined && !skipEgo) {
      const e = frame.ego;
      const newX = e.x || 0;
      const newY = e.y || 0;
      const prevZ = (!egoLayerReset && store.ego) ? store.ego.z : undefined;
      egoLayerReset = false;
      const hasFiniteZ = (typeof e.z === 'number' && isFinite(e.z));
      let resolvedZ;
      if (hasFiniteZ && e.z !== 0) {
        resolvedZ = e.z;
      } else if (store.roadNetwork) {
        // e.z === 0 可能是真实地面路高程，也可能是未填 z 的默认 0（如 B1 测试帧）：
        // 若当前 (x, y) 存在地面路层（z≈0），优先信任 e.z=0；仅当当前位置无 z≈0 路面时才回退 prevZ。
        const surfaceZ = hasFiniteZ ? roadHeightAt(store, newX, newY, 0) : NaN;
        if (hasFiniteZ && Math.abs(surfaceZ) <= 1.5 && (prevZ === undefined || Math.abs(prevZ) <= 3.2)) {
          resolvedZ = surfaceZ;
        } else {
          resolvedZ = roadHeightAt(store, newX, newY, prevZ);
        }
      } else {
        resolvedZ = hasFiniteZ ? e.z : 0;
      }

      store.ego = {
        x: newX,
        y: newY,
        z: resolvedZ,
        pitch: (typeof e.pitch === 'number' && isFinite(e.pitch)) ? e.pitch : 0,
        roll: (typeof e.roll === 'number' && isFinite(e.roll)) ? e.roll : 0,
        mu_scale: (typeof e.mu_scale === 'number' && isFinite(e.mu_scale)) ? e.mu_scale : 1.0,
        road_grade: (typeof e.road_grade === 'number' && isFinite(e.road_grade)) ? e.road_grade : 0,
        heading: Number.isFinite(e.heading) ? e.heading
          : (Number.isFinite(e.h) ? e.h : (store.ego ? store.ego.heading : 0)),
        /* 冻结态不重置显示速度（R3）：残留帧每帧 update 若把
         * speed 写回帧真值，tick 外探针/标签会与 HUD 衰减值不一致；
         * 保留上一帧衰减中的显示速度，tick 继续衰减到 0。 */
        speed: (store.freshness !== "live" && store.freshness !== "demo" &&
                store.ego && Number.isFinite(store.ego.speed))
          ? store.ego.speed
          : (Number.isFinite(e.speed) ? e.speed
            : (Number.isFinite(e.spd) ? e.spd : 0)),
        steer: e.steer || 0,
        brake: e.brake || 0,
        throttle: e.throttle || 0,
        lights: e.lights || 0,
        vx: e.vx || 0,
        vy: e.vy || 0,
        length: _egoDim(e.length != null ? e.length : e.len, 4.6, 30),
        width: _egoDim(e.width != null ? e.width : e.wid, 2.0, 10),
        height: _egoDim(e.height, 1.5, 10),
        mapViewHeight: e.map_view_height,
        mapViewDist: e.map_view_dist,
        mapViewYaw: e.map_view_yaw,
        mapViewTargetX: e.map_view_target_x,
        mapViewTargetY: e.map_view_target_y,
        mapViewTargetZ: e.map_view_target_z,
        ai_state: e.ai_state || e.ai || '',
        // 帧真值速度（R5）：tick 死推算会覆盖 speed 为衰减值，
        // stale HUD/标签显最后已知真值读 frameSpeed。
        frameSpeed: _frameSpeedOf(e.speed) ?? _frameSpeedOf(e.spd),
        _simX: newX,
        _visualX: newX,
        _wrapOffset: 0,
      };
    }

    // ── 规划轨迹（planning/trajectory → scene.trajectory_path: [[x,y,v],...]） ──
    if (frame.trajectory_path && Array.isArray(frame.trajectory_path)) {
      // 校验每个点是 [x, y, v] 三元组且 x/y 为有限数
      const valid = frame.trajectory_path.every(p =>
        Array.isArray(p) && p.length >= 2 &&
        typeof p[0] === 'number' && isFinite(p[0]) &&
        typeof p[1] === 'number' && isFinite(p[1])
      );
      store.trajectoryPath = valid ? frame.trajectory_path : null;
    } else {
      store.trajectoryPath = null;
    }

    // ── 实体渲染数据源（与仿真解耦，见 docs/FLOWBOARD_SCENE_CONTRACT.md）──
    // scene.source === "perception" 时用感知输出 perception_entities（后端已把
    // 车体系逆变换回世界 ENU + 推导 heading/speed），否则用仿真真值 entities。
    // 默认 entities（ground_truth），保证实车/仿真切换时前端行为一致。
    const entitiesSource = (frame.source === 'perception' && Array.isArray(frame.perception_entities))
      ? frame.perception_entities
      : frame.entities;

    if (entitiesSource !== undefined && !skipEntities) {
      /* P2-7 前端 invariant：scene.entities 的 (type, id) 必须全局唯一。
       *
       * 防御 P0-2 类 id 撞车污染：后端 entity pool 用业务 id 覆盖 pool 索引
       * 时，actors(id=1..10) / tls(id=0..9) / ego(id=0) 三类 id 空间重合，
       * 发布到前端时若被 dead-reckon Map 以纯 id 作 key 合并，TL 会覆盖
       * 同 id 的车，导致车 x 被拉向 TL 的 x（千米级瞬移）。
       *
       * 这里在 map 前做一次唯一性扫描，发现 (type, id) 重复即打
       * [ENTITY_ID_COLLISION] marker 到 console.error，供 CI 截图/日志
       * 扫描；同时保留所有实体（不丢数据），由 entityDrKey 复合键天然
       * 隔离 dead-reckon 写入。
       *
       * 只警告不抛错 —— 抛错会让整个 SceneDirector 崩溃，更糟。 */
      const _seenKeys = new Set();
      const _collisions = [];
      for (const e of entitiesSource) {
        if (!e || e.type === 'ego') continue;
        const k = (e.type || '?') + ':' + (e.id != null ? e.id : '?');
        if (_seenKeys.has(k)) _collisions.push(k);
        else _seenKeys.add(k);
      }
      if (_collisions.length > 0) {
        console.error('[ENTITY_ID_COLLISION] duplicates in frame.entities:',
          _collisions.slice(0, 5).join(', '),
          _collisions.length > 5 ? `(+${_collisions.length - 5} more)` : '');
      }
      store.entities = entitiesSource.filter(e => e && e.type !== 'ego').map((e) => {
        /* 按类型给出默认尺寸（后端 len/wid/height 缺失时兜底） */
        const etype = e.type || 'car';
        let defLen, defWid, defH;
        switch (etype) {
          case 'pedestrian': defLen = 0.5; defWid = 0.5; defH = 1.75; break;
          case 'bicycle': case 'cyclist': case 'motorcycle': defLen = 1.8; defWid = 0.6; defH = 1.6; break;
          case 'truck': case 'bus': defLen = 8.0; defWid = 2.5; defH = 4.0; break;
          case 'suv': defLen = 4.7; defWid = 2.0; defH = 1.85; break;
          case 'car': default: defLen = 4.6; defWid = 2.0; defH = 1.5; break;
        }
        const rawLen = e.length != null ? e.length : (e.len != null ? e.len : defLen);
        const rawWid = e.width != null ? e.width : (e.wid != null ? e.wid : defWid);
        const rawH   = e.height != null ? e.height : defH;

        /* 速度分量（ENU 世界系，后端 obstacles 发布 vx=east, vy=north） */
        const evx = e.vx || 0;
        const evy = e.vy || 0;
        const speedFromVel = Math.hypot(evx, evy);
        /* heading 优先级：
         * - 车辆(Car/SUV/Truck)：后端显式 heading > h > 从 vx/vy 推算
         * - 行人(pedestrian)：优先从 vx/vy 推算（后端 heading 可能是道路航向而非行人朝向），
         *   静止时保留上次 heading（由 dead-reckon 平滑） */
        let heading;
        if (etype === 'pedestrian') {
          if (speedFromVel > 0.3) heading = headingBetweenPoints(0, 0, evx, evy);
          else if (e.heading != null) heading = e.heading;
          else if (e.h != null) heading = e.h;
          else heading = 0;
        } else {
          if (e.heading != null) heading = e.heading;
          else if (e.h != null) heading = e.h;
          else if (speedFromVel > 0.5) heading = headingBetweenPoints(0, 0, evx, evy);
          else heading = 0;
        }

        const cleaned = cleanEntity(e);
        if (!cleaned) return null; // 位姿非有限：丢弃，不在原点造假实体
        const ent = {
          ...cleaned,
          heading: heading,
          speed: e.speed != null ? e.speed : (e.spd != null ? e.spd : speedFromVel),
          frameSpeed: _frameSpeedOf(e.speed) ?? _frameSpeedOf(e.spd)
            ?? _frameSpeedOf(speedFromVel),
          length: rawLen,
          width: rawWid,
          height: rawH,
        };
        /* 流畅专题：把真值喂进多实体 dead reckon Map。tickAnimation 每帧
         * 会用平滑后的 x/y/heading/speed 覆盖上面的真值，让 NPC 在 SSE
         * 5Hz 离散帧之间平滑插值，不再每帧 snap 跳变。
         * vx/vy（世界系，含切向分量）：转弯/掉头时只用 speed·(cos,sin) 外推
         * 会丢 ~34% 横向速度导致车体横移。
         * t_us：仿真时间轴 — 外推 elapsed 基于帧自带时间戳而非 SSE 到达
         * 墙钟，交付节拍抖动（实测 100+10ms 突发成对）不再变成位置抖动。 */
        updateEntityDeadReckon(entityDrKey(ent), ent.x, ent.y, ent.speed, ent.heading, ent.vx, ent.vy,
                               frame.t_us ? frame.t_us / 1e6 : undefined);
        return ent;
      }).filter(Boolean);
      /* 清理消失的 NPC，防止 Map 无限增长。 */
      pruneEntities(new Set(store.entities.map(e => entityDrKey(e))));
    }

    /* ── 场景级道闸（metrics.scene.etc_gates）──
     * 见 _sceneGateEntities 注释。放在 entities 块之后：base 里已含后端发布的
     * 实体，去重才有意义。pruneEntities 只按真值实体算 keep 集合，道闸是静态
     * 设施、不进 dead-reckon Map（tickAnimation 里 getEntitySmooth 返回
     * undefined 会被 if (sm) 跳过）。 */
    const sceneGates = (frame && Array.isArray(frame.etc_gates)) ? frame.etc_gates : null;
    if (sceneGates || (store.entities || []).some(e => e && e._fromSceneGates)) {
      const baseEnts = (store.entities || []).filter(e => !(e && e._fromSceneGates));
      store.entities = baseEnts.concat(sceneGates ? _sceneGateEntities(sceneGates, baseEnts) : []);
    }

    _applyToStore(store, clean, topoData);

    /* 动态 View 不在 update() 里调，统一由 tickAnimation(now) 每帧走 Layer 树
     * 递归 update（agent/infra 层）。update() 只负责写 store 数据 + 触发
     * 静态 View 的 build（roadHash 变了才重建）。 */
  }

  function _applyToStore(store, clean, raw) {
    if (clean) {
      store.predictions = Array.isArray(clean.predictions) ? clean.predictions : [];
      store.frictionZones = Array.isArray(clean.friction_zones) ? clean.friction_zones : [];
      store.parkingGoal = clean.parking_goal || null;
      store.parkOut = clean.park_out || null;
      store.parkingSlots = Array.isArray(clean.parking_slots) ? clean.parking_slots : [];
      store.facilities = Array.isArray(clean.facilities) ? clean.facilities : [];
      store.perceived = Array.isArray(clean.perceived) ? clean.perceived : [];
    }
    if (raw && raw.metrics && raw.metrics.bev) {
      store.bev = raw.metrics.bev;
    }
  }

  /* ── tickAnimation(now) — 每帧推进死推算 + Layer 树递归 update ──
   *
   * Step 2 重构：原 main.js 行 104-112 直接 import deadreckon + 覆盖
   * store.ego.x/y/heading/speed，违反"Director → Store → View 单向流"。
   * 现在此逻辑下沉到 SceneDirector。
   *
   * 架构升级：每帧 view update 走 rootLayer.update(store, now) 递归 ——
   * 取代 main.js 单独调 _director.getVehicleView().update(store, now) +
   * SceneDirector 末尾逐个 safeCall trafficLight/etcGate。
   * 一个 view 抛错只 log + 跳过，不传染兄弟（Layer 错误隔离）。
   *
   * 数据流：
   *   app.js sync2DTarget (SSE tick) → updateDeadReckon(x,z,speed,heading) → _dr
   *   main.js 渲染帧 → director.tickAnimation(now)
   *     → tickDeadReckon() 推进 _dr.smooth*
   *     → 把 smooth* 写入 store.ego（覆盖 x/y/heading/speed，保留 _simX 等原始字段）
   *     → rootLayer.update(store, now) 递归 update agent/infra 层所有 view
   * _dr 全局单例维护死推算状态，保证 ego 位置与朝向在帧间平滑推进。
   *
   * @param {number} now 当前 performance.now() 毫秒（传给 view.update 需要 simTime）
   */
  function tickAnimation(now, freshness) {
    if (freshness !== undefined) {
      /* C1 准硬伤（R3）：tick 是每帧信号通道，非法值（属性被写坏/
       * 大小写漂移/未知新态）不许沿用上一帧 live 继续假活推进——
       * 按 unknown 冻结对齐。setFreshness API 的非法拒绝保持现值
       * 语义不变（显式调用方有返回值可查），两条通道口径分明。 */
      if (FRESHNESS_STATES.includes(freshness)) setFreshness(freshness);
      else { store.freshness = 'unknown'; _alignFrozen(); }
    } else _alignFrozen(); // 每帧对齐冻结态到 store 单一真相源
    tickDeadReckon();
    if (store.ego && !_dr.init &&
        store.freshness !== 'live' && store.freshness !== 'demo') {
      /* unknown/stale 且无 DR 锚点：ego 标签速度与 HUD 同口径显 0，
       * 不恒显帧内最后真值（HUD 侧 DriveHudSpeed 同规则）。 */
      store.ego.speed = 0;
    }
    if (store.ego && _dr.init) {
      const egoZ = egoLayerReset ? undefined : store.ego.z;
      /* 帧率与时钟同步：自车、相机与 NPC 统一按仿真时间轴（_simClock）
       * 60Hz 速度外推与指数平滑（smooth*），消除自车离散阶跃与 NPC 连续插值
       * 之间的相位撕裂，根治超车近距离观察时的相对抖动。 */
      store.ego.x = _dr.smoothX;
      store.ego.y = _dr.smoothZ;
      store.ego.heading = _dr.smoothHeading;
      store.ego.speed = _dr.smoothSpeed;
      store.ego.z = store.roadNetwork
        ? roadHeightAt(store, store.ego.x, store.ego.y, egoZ)
        : egoZ;
      store.ego.smoothX = _dr.smoothX;
      store.ego.smoothZ = _dr.smoothZ;
      store.ego.smoothHeading = _dr.smoothHeading;
    }
    /* 流畅专题：NPC 与 ego 同构的 dead reckon。
     * now 是 performance.now() 毫秒，转秒喂给 entity tick（与 ego 路径
     * 的 performance.now()/1000 一致）。tick 后用平滑值覆盖 store.entities
     * 的 x/y/heading/speed，VehicleView 读到的就是插值后位姿。
     * 首帧（entity 刚 init）smooth 已 snap 到真值，不会从原点 lerp。 */
    if (store.entities && store.entities.length) {
      tickEntityDeadReckon(now / 1000);
      for (let i = 0; i < store.entities.length; i++) {
        const ent = store.entities[i];
        const sm = getEntitySmooth(entityDrKey(ent));
        if (sm) {
          ent.x = sm.x;
          ent.y = sm.y;
          ent.heading = sm.heading;
          ent.speed = sm.speed;
        }
      }
    }
    /* Layer 树递归 update：agent(vehicle) + infra(trafficLight, etcGate) */
    rootLayer.update(store, now);

    // M5: 根据 store.layerVisibility 渲染/控制各图层显隐
    _renderViews(now);

    // B2 fix: 高架 deck 跟随 ego 移动，消除"钉死在世界原点"的视觉 bug
    if (store.isViaduct && store.ego) {
      const viaductView = ViewRegistry.get('viaduct');
      if (viaductView && viaductView.followEgo) {
        const visLen = store.viaductVisLength || VIADUCT_VIS_LENGTH;
        viaductView.followEgo(store.ego.x + visLen / 2);
      }
    }
  }

  function _renderViews(_dt) {
    if (!store.layerVisibility) return;
    const bldg = ViewRegistry.get('building');
    if (bldg && bldg.getGroup) {
      bldg.getGroup().visible = store.layerVisibility.buildings !== false;
    }
    const traj = ViewRegistry.get('trajectory');
    if (traj && traj.getGroup) {
      traj.getGroup().visible = store.layerVisibility.corridor !== false;
    }
  }

  function setLayerVisibility(layer, enabled) {
    if (store && store.layerVisibility) {
      store.layerVisibility[layer] = !!enabled;
      _renderViews(0);
    }
    return store.layerVisibility;
  }

  function getStore() { return store; }
  /* getter 代理到 ViewRegistry —— ViewRegistry 是单一事实来源，
   * 避免顶层 const + getter 两份引用。删掉实际无人调用的
   * getGroundView/getConnectorView/getTrafficLightView/getETCGateView/
   * getStreetlightView/getBarrierView（API 表面更诚实）。
   * 保留 main.js 实际还在调的 4 个：getRoadView/getViaductView/
   * getVehicleView + getStore。 */
  const getRoadView    = () => ViewRegistry.get('road');
  const getGroundView  = () => ViewRegistry.get('ground');
  const getViaductView = () => ViewRegistry.get('viaduct');
  const getVehicleView = () => ViewRegistry.get('vehicle');
  const getLaneDiagView = () => ViewRegistry.get('laneDiag');
  /* 相机楼体避让需要建筑包围盒（BuildingView.getObstacleBoxes），main.js 走这里取。 */
  const getBuildingView = () => ViewRegistry.get('building');

  /* ── Layer 树访问（调试 + dispose 用）── */
  function getRootLayer() { return rootLayer; }
  function getLayer(name) { return rootLayer.findDescendant(name); }

  /* ── dispose() — 切场景 / 卸载时调用，递归清理所有 View 资源 ──
   * 调用后 director 不可再用（store/layer 都已 dispose）。
   * 当前 main.js 没用到（页面生命周期内不卸载），但留出口便于
   * 未来动态切场景、HMR、单测隔离用。 */
  function dispose() {
    disposed = true;
    store.reset(); // 诊断/layout/freshness 复位，不带进下一实例
    requestedLayoutHash = '';
    /* 清理全局 DeadReckon 实体/冻结态/拒绝计数，不把上一场景
     * 状态带进下一实例（R4：拒绝计数旧版只在 initDeadReckon
     * 复位，dispose 后新实例徽标继承旧拒绝数）。审计/徽标态
     * 由 main.resetWorldDiagnostics 清（调度器与 DOM 在 main）。 */
    resetEntities();
    resetDeadReckonRejected();
    setDeadReckonFrozen(false);
    rootLayer.dispose();
  }

  return { init, update, tickAnimation, dispose, setFreshness, getFreshness,
           getStore, getRoadView, getGroundView, getViaductView, getVehicleView,
           getLaneDiagView, getBuildingView, getRootLayer, getLayer, resetWarnings,
           setLayerVisibility, _applyToStore, _renderViews };
}
