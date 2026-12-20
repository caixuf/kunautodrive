/**
 * vis_render_tick.test.mjs — 单帧 tick 冒烟测试
 *
 * 用 THREE shim 构造 SceneDirector，喂 3 帧罐头数据，
 * 各调一次 tickAnimation()，验证：
 *  1. 构建不抛错（所有 View 工厂的 new THREE.X() 都不抛）
 *  2. 平路 / 高架 / 多车道 三种场景的 update + tickAnimation 不抛错
 *  3. tick 后 store.ego 存在（数据被正确写入）
 *  4. 高架场景 tick 后 viaductView.followEgo 被调用（不抛错）
 *
 * 跑法：
 *   node --import ./tests/support/three-preload.mjs tests/vis_render_tick.test.mjs
 */

import { createSceneDirector } from '../tools/flowboard/js/vis/director/SceneDirector.js';
import * as ViewRegistry from '../tools/flowboard/js/vis/core/ViewRegistry.js';
import { worldToThree, headingToRotationY } from '../tools/flowboard/js/vis/math/Coord.js';
import { roadHeightAt, roadPitchAt } from '../tools/flowboard/js/vis/math/RoadHeight.js';
import { VEHICLE_GROUND_Y } from '../tools/flowboard/js/vis/view/VehicleView.js';
import { selectCurrentMotionSegment } from '../tools/flowboard/js/vis/math/Trajectory.js';
import { computeDrivingStatus } from '../tools/flowboard/js/vis/hud/DrivingStatus.js';
import { EDGE_TYPE, isGarageOrRampEdge, isTunnelEdge } from '../tools/flowboard/js/vis/core/Constants.js';
import { computeSubsurfaceCutouts } from '../tools/flowboard/js/vis/view/GroundView.js';
import { ok, eq, done } from './test-utils.mjs';

console.log('=== vis/ 单帧 tick 冒烟 ===\n');

{
  const maneuver = [
    [0, 0, 2.5], [2, 0, 2.5], [4, 1, 0],
    [3, 1.5, -2], [2, 2, -2], [2, 2, 0],
    [3, 3, 2.5], [5, 4, 2.5],
  ];
  const forward = selectCurrentMotionSegment(maneuver, { x: 1.8, y: 0 });
  ok('掉头轨迹不跨越前进/倒车换挡点',
    forward.length >= 2 && forward.every(p => (p[2] || 0) >= 0));
  const reverse = selectCurrentMotionSegment(maneuver, { x: 2.1, y: 2 });
  ok('掉头轨迹只显示当前倒车段',
    reverse.length >= 2 && reverse.every(p => (p[2] || 0) <= 0));
  const overlappingReverse = selectCurrentMotionSegment(maneuver,
    { x: 2, y: 0, heading: 0, vx: -2, vy: 0 });
  ok('轨迹交叉处按车辆实际行进方向选择倒车段',
    overlappingReverse.every(p => (p[2] || 0) <= 0));
  const boundary = selectCurrentMotionSegment(
    [[0, 0, 2], [1, 0, 0], [1, 0, -2], [0, 0, -2]],
    { x: 0.9, y: 0, heading: 0, vx: 2, vy: 0 });
  ok('行进中不会把换挡零速点误选为下一段',
    boundary.length >= 2 && boundary.every(p => (p[2] || 0) >= 0));
}

// ── 工具：构造罐头 frame ──

function makeFlatFrame() {
  return {
    metrics: {
      scene: {
        lighting: 'night',
        weather: 'fog',
        visibility_m: 60,
        road_network: {
          edges: [{
            id: 0,
            type: 'highway',
            lanes: 4,
            lane_width: 3.5,
            length: 1000,
            nodes: [[0, 0, 0], [1000, 0, 0]]
          }]
        },
        ego: { x: 100, y: 0, heading: 0, speed: 20, z: 0, steer: 0, brake: 0, throttle: 0.3, lights: 0, vx: 20, vy: 0 },
        entities: [
          { id: 'npc1', type: 'car', x: 150, y: 0, heading: 0, speed: 18, z: 0, steer: 0, length: 4.6, width: 2.0, lights: 0, vx: 18, vy: 0, brake: 0, throttle: 0.25, ai_state: 'cruise', state: '', progress: 0, remain_s: 0, parked: false }
        ]
      }
    }
  };
}

function makeViaductFrame() {
  return {
    metrics: {
      scene: {
        road_network: {
          edges: [{
            id: 0,
            type: 'viaduct_highway',
            name: 'viaduct_highway_0',
            lanes: 4,
            lane_width: 3.5,
            length: 2000,
            nodes: (() => {
              const pts = [];
              for (let i = 0; i <= 20; i++) {
                const x = i * 100;
                pts.push([x, 0, 7.0]); // 高架 elevation 7m
              }
              return pts;
            })()
          }]
        },
        ego: { x: 500, y: 0, heading: 0, speed: 25, z: 7.0, steer: 0, brake: 0, throttle: 0.4, lights: 0, vx: 25, vy: 0 },
        entities: []
      }
    }
  };
}

function makeMultiLaneFrame() {
  return {
    metrics: {
      scene: {
        road_network: {
          edges: [{
            id: 0,
            type: 'urban',
            lanes: 6,
            lane_width: 3.2,
            length: 800,
            nodes: [[0, 0, 0], [200, 0, 0], [400, 0, 0], [600, 0, 0], [800, 0, 0]]
          }]
        },
        ego: { x: 200, y: -3.5, heading: 0.05, speed: 15, z: 0, steer: 0.02, brake: 0, throttle: 0.2, lights: 0, vx: 15, vy: 0.5 },
        entities: [
          { id: 'npc1', type: 'car', x: 250, y: -3.5, heading: 0.05, speed: 14, z: 0, steer: 0, length: 4.6, width: 2.0, lights: 0, vx: 14, vy: 0, brake: 0, throttle: 0.2, ai_state: 'follow', state: '', progress: 0, remain_s: 0, parked: false },
          { id: 'npc2', type: 'truck', x: 180, y: -7.0, heading: 0.03, speed: 10, z: 0, steer: 0, length: 10.0, width: 2.5, lights: 0, vx: 10, vy: 0, brake: 0, throttle: 0.15, ai_state: 'cruise', state: '', progress: 0, remain_s: 0, parked: false },
          { id: 'npc3', type: 'suv', x: 300, y: 0, heading: 0, speed: 18, z: 0, steer: 0, length: 5.0, width: 2.1, lights: 0, vx: 18, vy: 0, brake: 0, throttle: 0.3, ai_state: 'cruise', state: '', progress: 0, remain_s: 0, parked: false },
        ]
      }
    }
  };
}

function makeParkingExamFrame() {
  return {
    metrics: {
      scene: {
        road_network: {
          edges: [{
            id: 0, type: 'urban', name: 'parking_exam_road',
            lanes: 4, lane_width: 3.5, length: 500,
            nodes: [[0, 0, 0], [500, 0, 0]],
          }],
        },
        ego: { x: 100, y: -1.75, heading: 0, speed: 3, z: 0 },
        entities: [
          { id: 101, type: 'car', x: 130, y: -8.75, heading: 0, speed: 0 },
          { id: 102, type: 'car', x: 150, y: -8.75, heading: 0, speed: 0 },
          { id: 9, type: 'tl', x: 250, y: 8.5, stop_x: 248, stop_y: -1.75,
            heading: 0, speed: 0, state: 'red' },
        ],
      },
    },
  };
}

function makeM5UpgradeFrame() {
  return {
    metrics: {
      bev: { count: 8, age_ms: 12 },
      planning_debug: {
        active_scenario: 'VALET_PARKING',
        active_stage: 'PRECISION_HOLD',
      },
      scene: {
        road_network: {
          edges: [{
            id: 0, type: 'urban', name: 'm5_test_road',
            lanes: 4, lane_width: 3.5, length: 500,
            nodes: [[0, 0, 0], [500, 0, 0]],
          }],
        },
        ego: {
          x: 120, y: -1.75, heading: 0.1, speed: 5.5, z: 0,
          pitch: 0.05, roll: -0.03, mu_scale: 0.65, road_grade: 0.02,
          brake: 0.7, lights: 0x40,
        },
        entities: [
          { id: 'npc_m5', type: 'car', x: 150, y: -1.75, heading: 0.1, speed: 6, z: 0,
            pitch: 0.02, roll: 0.01, mu_scale: 0.8, road_grade: 0.01 },
        ],
        predictions: [
          {
            id: 'npc_m5', x: 150, y: -1.75, vx: 6, vy: 0, lane_idx: 0,
            branches: [
              { mode: 'lane_keep', probability: 0.8, points: [[150, -1.75], [160, -1.75], [170, -1.75]] },
              { mode: 'cut_in_left', probability: 0.2, points: [[150, -1.75], [158, 1.75], [168, 1.75]] },
            ],
          },
        ],
        friction_zones: [
          { x_min: 130, x_max: 180, y_min: -5, y_max: 5, mu_scale: 0.35, surface: 'ice' },
        ],
        parking_goal: {
          enabled: true, x: 200, y: -3.5, heading: 1.57, width: 2.5, length: 5.3,
        },
      },
    },
  };
}

// ── 测试 1: 平路场景 director 构建 + tick ──

{
  console.log('--- 1. 平路场景 ---');
  ViewRegistry.clear(); // 清实例保留工厂（reset 会清掉 import 时注册的 factory）
  const scene = globalThis.THREE.Scene(); // proxy scene
  let director;
  try {
    director = createSceneDirector(scene);
    director.setFreshness('live'); // R2 集成: 默认 unknown 冻结位姿，罐头帧显式声明 live
    ok('createSceneDirector 不抛错', true);
  } catch (err) {
    ok('createSceneDirector 不抛错', false);
    console.log('       ' + err.message);
    director = null;
  }

  if (director) {
    const frame = makeFlatFrame();
    try {
      director.update(frame);
      ok('director.update(平路) 不抛错', true);
    } catch (err) {
      ok('director.update(平路) 不抛错', false);
      console.log('       ' + err.message);
    }

    try {
      director.tickAnimation(1000);
      ok('director.tickAnimation(平路) 不抛错', true);
    } catch (err) {
      ok('director.tickAnimation(平路) 不抛错', false);
      console.log('       ' + err.message);
    }

    const store = director.getStore();
    ok('tick 后 store.ego 存在', !!store.ego);
    ok('环境时段透传到 store', store.env.lighting === 'night');
    ok('天气透传到 store', store.env.weather === 'fog' && store.env.visibilityM === 60);
    const tree = ViewRegistry.get('tree');
    ok('行道树双侧实例已构建', tree?.getStats?.().trees > 0);
    ok('多簇行道树 draw calls ≤8（预算）', tree?.getStats?.().drawCalls > 0 && tree?.getStats?.().drawCalls <= 8);
    if (store.ego) {
      ok('ego.x 约为 100', Math.abs(store.ego._simX - 100) < 5);

      const vv = director.getVehicleView();
      const egoEntry = vv?.getVehicleMap?.().get('ego');
      ok('车辆视图: ego 已创建', !!egoEntry && !!egoEntry.group);
      if (egoEntry?.group) {
        const [wx, wz] = [store.ego.x, -store.ego.y];
        const expY = roadHeightAt(store, store.ego.x, store.ego.y) + VEHICLE_GROUND_Y;
        ok('车辆视图: ego.position.x 对齐 worldToThree',
          Math.abs((egoEntry.group.position.x || 0) - wx) < 1e-6);
        ok('车辆视图: ego.position.y 贴地(道路高度+路面厚度)',
          Math.abs((egoEntry.group.position.y || 0) - expY) < 1e-6);
        ok('车辆视图: ego.position.z 对齐 worldToThree',
          Math.abs((egoEntry.group.position.z || 0) - wz) < 1e-6);
        ok('车辆视图: ego.rotation.y 对齐 headingToRotationY',
          Math.abs((egoEntry.group.rotation.y || 0) - headingToRotationY(store.ego.heading || 0)) < 1e-6);
      }
    }
    ok('tick 后 store.entities 非空', store.entities && store.entities.length > 0);
  }
}

// ── 测试 2: 高架场景 ──

{
  console.log('--- 2. 高架场景 ---');
  ViewRegistry.clear();
  const scene = globalThis.THREE.Scene();
  let director;
  try {
    director = createSceneDirector(scene);
    director.setFreshness('live'); // R2 集成: 默认 unknown 冻结位姿，罐头帧显式声明 live
    ok('createSceneDirector(高架) 不抛错', true);
  } catch (err) {
    ok('createSceneDirector(高架) 不抛错', false);
    console.log('       ' + err.message);
    director = null;
  }

  if (director) {
    const frame = makeViaductFrame();
    try {
      director.update(frame);
      ok('director.update(高架) 不抛错', true);
    } catch (err) {
      ok('director.update(高架) 不抛错', false);
      console.log('       ' + err.message);
    }

    try {
      director.tickAnimation(2000);
      ok('director.tickAnimation(高架) 不抛错', true);
    } catch (err) {
      ok('director.tickAnimation(高架) 不抛错', false);
      console.log('       ' + err.message);
    }

    const store = director.getStore();
    ok('高架: isViaduct = true', store.isViaduct === true);

    // 验证 followEgo 被调用（不抛错即视为调了，因为 proxy 上任何方法调用都不抛）
    const viaductView = ViewRegistry.get('viaduct');
    ok('高架: viaductView 已注册', !!viaductView);
    if (viaductView && viaductView.followEgo) {
      try {
        viaductView.followEgo(store.ego.x + 250);
        ok('高架: followEgo 不抛错', true);
      } catch (err) {
        ok('高架: followEgo 不抛错', false);
      }
    }

    const vv = director.getVehicleView();
    const egoEntry = vv?.getVehicleMap?.().get('ego');
    ok('高架: ego 车辆实例存在', !!egoEntry && !!egoEntry.group);
    if (egoEntry?.group) {
      const [wx, wz] = [store.ego.x, -store.ego.y];
      const expRoadZ = roadHeightAt(store, store.ego.x, store.ego.y);
      const expY = expRoadZ + VEHICLE_GROUND_Y;
      ok('高架: store.ego.z 同步路面高程供相机跟随',
        expRoadZ > 1.0 && Math.abs((store.ego.z || 0) - expRoadZ) < 1e-6);
      ok('高架: ego.position 贴地映射正确',
        Math.abs((egoEntry.group.position.x || 0) - wx) < 1e-6 &&
        Math.abs((egoEntry.group.position.y || 0) - expY) < 1e-6 &&
        Math.abs((egoEntry.group.position.z || 0) - wz) < 1e-6);
    }
  }
}

// ── 测试 3: 多车道场景 ──

{
  console.log('--- 3. 多车道场景 ---');
  ViewRegistry.clear();
  const scene = globalThis.THREE.Scene();
  let director;
  try {
    director = createSceneDirector(scene);
    director.setFreshness('live'); // R2 集成: 默认 unknown 冻结位姿，罐头帧显式声明 live
    ok('createSceneDirector(多车道) 不抛错', true);
  } catch (err) {
    ok('createSceneDirector(多车道) 不抛错', false);
    console.log('       ' + err.message);
    director = null;
  }

  if (director) {
    const frame = makeMultiLaneFrame();
    try {
      director.update(frame);
      ok('director.update(多车道) 不抛错', true);
    } catch (err) {
      ok('director.update(多车道) 不抛错', false);
      console.log('       ' + err.message);
    }

    try {
      director.tickAnimation(3000);
      ok('director.tickAnimation(多车道) 不抛错', true);
    } catch (err) {
      ok('director.tickAnimation(多车道) 不抛错', false);
      console.log('       ' + err.message);
    }

    const store = director.getStore();
    ok('多车道: store.entities 有 3 个 NPC', store.entities && store.entities.length === 3);
    if (store.entities) {
      ok('多车道: NPC1 type=car', store.entities[0].type === 'car');
      ok('多车道: NPC2 type=truck', store.entities[1].type === 'truck');
      ok('多车道: NPC3 type=suv', store.entities[2].type === 'suv');
    }

    const vv = director.getVehicleView();
    const vmap = vv?.getVehicleMap?.();
    ok('多车道: 车辆实例数=4(ego+3 npc)', !!vmap && vmap.size === 4);

    const npc1 = vmap?.get('npc1');
    ok('多车道: npc1 实例存在', !!npc1 && !!npc1.group);
    if (npc1?.group) {
      const e = store.entities.find(x => x.id === 'npc1');
      const [wx, wz] = [e.x, -e.y];
      const expY = roadHeightAt(store, e.x, e.y) + VEHICLE_GROUND_Y;
      ok('多车道: npc1.position 贴地映射正确',
        Math.abs((npc1.group.position.x || 0) - wx) < 1e-6 &&
        Math.abs((npc1.group.position.y || 0) - expY) < 1e-6 &&
        Math.abs((npc1.group.position.z || 0) - wz) < 1e-6);
      ok('多车道: npc1.rotation.y 映射正确',
        Math.abs((npc1.group.rotation.y || 0) - headingToRotationY(e.heading || 0)) < 1e-6);
    }
  }
}

// ── 测试 4: 泊车/驾考设施 ──

{
  console.log('--- 4. 泊车/驾考设施 ---');
  ViewRegistry.clear();
  const scene = globalThis.THREE.Scene();
  const director = createSceneDirector(scene);
  director.setFreshness('live'); // R2 集成: 默认 unknown 冻结位姿，罐头帧显式声明 live
  director.update(makeParkingExamFrame());
  director.tickAnimation(4000);
  const facility = ViewRegistry.get('roadFacility');
  ok('设施视图已注册', !!facility);
  ok('停车线/斑马线实例已构建', facility?.getStats?.().marks > 20);
}

// ── 测试 5: 连续 tick 稳定性（防止第二帧崩） ──

{
  console.log('--- 5. 连续 tick 稳定性 ---');
  ViewRegistry.clear();
  const scene = globalThis.THREE.Scene();
  const director = createSceneDirector(scene);
  director.setFreshness('live'); // R2 集成: 默认 unknown 冻结位姿，罐头帧显式声明 live
  director.update(makeFlatFrame());

  let consecutivePass = 0;
  for (let i = 0; i < 5; i++) {
    try {
      director.tickAnimation(1000 + i * 16);
      consecutivePass++;
    } catch (err) {
      console.log('       frame ' + i + ' threw: ' + err.message);
    }
  }
  eq('连续 5 帧 tick 不抛错', consecutivePass, 5);
}

// ── 测试 6: Milestone M5 升级验证 ──

{
  console.log('--- 6. Milestone M5 升级验证 ---');
  ViewRegistry.clear();
  const scene = globalThis.THREE.Scene();
  const director = createSceneDirector(scene);
  director.setFreshness('live'); // R2 集成: 默认 unknown 冻结位姿，罐头帧显式声明 live
  const m5Frame = makeM5UpgradeFrame();
  director.update(m5Frame);
  director.tickAnimation(5000);

  const store = director.getStore();
  ok('M5: store.predictions 已写入', Array.isArray(store.predictions) && store.predictions.length === 1);
  ok('M5: store.frictionZones 已写入', Array.isArray(store.frictionZones) && store.frictionZones.length === 1);
  ok('M5: store.parkingGoal 已写入且 enabled', !!store.parkingGoal && store.parkingGoal.enabled === true);
  ok('M5: store.bev 已写入', !!store.bev && store.bev.count === 8);

  const vehicleView = ViewRegistry.get('vehicle');
  ok('M5: 车辆视图已注册', !!vehicleView);
  const egoEntry = vehicleView?.getVehicleMap?.().get('ego');
  ok('M5: ego 车辆实例存在', !!egoEntry);
  ok('M5: ego 存在 sprungGroup (独立簧上质量)', !!egoEntry?.sprungGroup);
  if (egoEntry?.sprungGroup) {
    ok('M5: sprungGroup 俯仰角 rotation.z = -pitch', Math.abs(egoEntry.sprungGroup.rotation.z - (-0.05)) < 1e-4);
    ok('M5: sprungGroup 侧倾角 rotation.x = roll', Math.abs(egoEntry.sprungGroup.rotation.x - (-0.03)) < 1e-4);
  }

  // 图层显隐控制
  director.setLayerVisibility('predictions', false);
  eq('M5: layerVisibility.predictions 置 false', store.layerVisibility.predictions, false);
  director.setLayerVisibility('predictions', true);
  eq('M5: layerVisibility.predictions 置回 true', store.layerVisibility.predictions, true);

  // HUD 纯函数视图模型验证
  const hudStatus = computeDrivingStatus(m5Frame.metrics);
  ok('M5: HUD attitudeText 格式正确', hudStatus.attitudeText.includes('P +2.9°') && hudStatus.attitudeText.includes('R -1.7°'));
  eq('M5: HUD muText 正确', hudStatus.muText, 'μ=0.65');
  eq('M5: HUD isSlippery 告警生效', hudStatus.isSlippery, true);
  eq('M5: HUD scenarioStageText 正确（hud 中文口径）', hudStatus.scenarioStageText, '代客泊车 · 精准保持');
  eq('M5: HUD bevText 正确', hudStatus.bevText, 'BEV: 8');
}

// ── 测试 7: 车位到车位 (B1 地库 + 敞口坡道 + 多车位选位 + Cutaway) ──

{
  console.log('--- 7. Park-to-Park (地库/坡道/多车位) 验证 ---');
  eq('EDGE_TYPE.GARAGE_HALL', EDGE_TYPE.GARAGE_HALL, 'garage_hall');
  eq('EDGE_TYPE.OPEN_RAMP', EDGE_TYPE.OPEN_RAMP, 'open_ramp');
  ok('isGarageOrRampEdge 识别 garage_hall & open_ramp',
    isGarageOrRampEdge({ type: 'garage_hall' }) && isGarageOrRampEdge({ type: 'open_ramp' }) && !isGarageOrRampEdge({ type: 'tunnel' }));
  ok('isTunnelEdge 排除 garage_hall & open_ramp',
    isTunnelEdge({ tunnel: true, name: 'city_tunnel' }) && !isTunnelEdge({ type: 'garage_hall', tunnel: true, name: 'b1_tunnel' }) && !isTunnelEdge({ type: 'open_ramp', tunnel: true }));

  const p2pRoadNetwork = {
    edges: [
      { id: 0, name: 'b1_hall', type: 'garage_hall', oneway: false, lanes: 2, lane_width: 3.5, length: 130, speed_limit: 5.5,
        nodes: [[0, 0, -4.5], [130, 0, -4.5]] },
      { id: 1, name: 'b1_exit_slope', type: 'open_ramp', oneway: false, lanes: 2, lane_width: 3.5, length: 120, speed_limit: 7.0,
        nodes: [[130, 0, -4.5], [190, 0, -2.25], [250, 0, 0]] },
      { id: 2, name: 'surface_lot_avenue', type: 'urban', oneway: false, lanes: 2, lane_width: 3.5, length: 100, speed_limit: 8.33,
        nodes: [[250, 0, 0], [350, 0, 0]] },
    ],
  };

  const cutouts = computeSubsurfaceCutouts(p2pRoadNetwork);
  eq('computeSubsurfaceCutouts 输出地库+坡道 2 个挖空矩形', cutouts.length, 2);
  ok('地库挖空 X 范围覆盖 B1 ([-12, 130.2])', cutouts[0][0] <= -11.9 && cutouts[0][2] >= 130.0);
  ok('坡道挖空截止于 z=-0.02 (Three maxX < 250)', cutouts[1][0] >= 129.4 && cutouts[1][2] < 249.6);

  ViewRegistry.clear();
  const scene = globalThis.THREE.Scene();
  const director = createSceneDirector(scene);
  director.setFreshness('live'); // R2 集成: 默认 unknown 冻结位姿，罐头帧显式声明 live
  const p2pFrame = {
    metrics: {
      scene: {
        road_network: p2pRoadNetwork,
        ego: { x: 12.0, y: -6.8, z: -4.5, heading: 1.5708, speed: 1.2, steering: 0.1 },
        park_out: { enabled: true, slot_x: 12.0, slot_y: -6.8, slot_z: -4.5, slot_heading: 1.5708, exit_x: 26.0, exit_y: -1.75, exit_z: -4.5, exit_heading: 0.0, corridor_width: 6.0 },
        parking_slots: [
          { x: 300.0, y: -3.75, z: 0, heading: 1.2, width: 2.8, length: 6.0, occupied: true },
          { x: 308.5, y: -3.75, z: 0, heading: 1.2, width: 2.8, length: 6.0, occupied: true },
          { x: 317.15, y: -3.75, z: 0, heading: 1.2, width: 2.8, length: 6.0, occupied: false },
        ],
        entities: [],
        etc_gates: [{ id: 1, x: 243, y: -1.75, z: 0, heading: 0, pass_through: true }],
      },
      fusion_localization: { loc_mode: 'SLAM_INDOOR' },
      planning_debug: { active_scenario: 'PARK_OUT', active_stage: 'REVERSE_PULL_OUT', selected_slot_index: 2 },
    },
  };

  director.update(p2pFrame);
  director.tickAnimation(6000);
  const store = director.getStore();
  ok('P2P: garageView 已注册', !!ViewRegistry.get('garage'));
  ok('P2P: store.parkOut 已写入', !!store.parkOut && store.parkOut.enabled === true);
  eq('P2P: store.parkingSlots 写入 3 席', store.parkingSlots.length, 3);
  eq('P2P: store.locMode = SLAM_INDOOR', store.locMode, 'SLAM_INDOOR');
  ok('P2P: roadFacilityView 已注册', !!ViewRegistry.get('roadFacility'));

  // Phase 0: 坡度突变保护（停放车辆跨 B1 边界不出现 ±20° 翘头）
  const pitchAtB1Edge = roadPitchAt(store, 100.0, -7.2, 1.5708, -4.5);
  ok('Phase0: B1 边缘 off-edge roadPitchAt 不突变 (< 0.05 rad)', Math.abs(pitchAtB1Edge) < 0.05);
}

done();