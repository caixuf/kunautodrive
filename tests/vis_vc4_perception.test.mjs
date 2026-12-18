/**
 * vis_vc4_perception.test.mjs — V-C4 感知与轨迹面定向门禁
 *
 * 合成数据仅用于单元测试（明示）：验证判读口径与几何契约，
 * 不冒充真实仿真验收（真链证据见证据包截图/probe）。
 *
 * 跑法：node --import ./tests/support/three-real-preload.mjs \
 *         tests/vis_vc4_perception.test.mjs
 */
import * as RealTHREE from '../tools/flowboard/vendor/three/three.module.js';
import { ok, eq, done } from './test-utils.mjs';

globalThis.THREE = RealTHREE;
const THREE = RealTHREE;

const {
  freshnessOf, presentationOf, finiteOrNull, confidenceOf, confidenceTier,
  emphasisOf, selectLabels, MAX_LABELS,
} = await import('../tools/flowboard/js/vis/view/PerceptionState.js');
const { createPerceptionView } = await import('../tools/flowboard/js/vis/view/PerceptionView.js');
const { createTrajectoryView } = await import('../tools/flowboard/js/vis/view/TrajectoryView.js');
const { createEffectView } = await import('../tools/flowboard/js/vis/view/EffectView.js');
const { createLaneDiagView } = await import('../tools/flowboard/js/vis/view/LaneDiagView.js');
const { createSceneStore } = await import('../tools/flowboard/js/vis/store/SceneStore.js');

console.log('=== V-C4 感知与轨迹面 ===\n');

/* ── 1. 新鲜度五态口径 ── */
eq('显式 stale 生效', freshnessOf({ freshness: 'stale' }), 'stale');
eq('非法状态不采信回退 live(无DOM宿主)', freshnessOf({ freshness: 'bogus' }), 'live');
ok('live 允许动画', presentationOf({ freshness: 'live' }).animate);
ok('demo 允许动画但降饱和',
  presentationOf({ freshness: 'demo' }).animate
  && presentationOf({ freshness: 'demo' }).saturation < 1);
for (const st of ['stale', 'disconnected', 'unknown']) {
  const pr = presentationOf({ freshness: st });
  ok(`${st} 冻结动画+去饱和+降透明`,
    !pr.animate && pr.saturation < 0.5 && pr.opacity < 0.8);
}
ok('disconnected 比 stale 更退',
  presentationOf({ freshness: 'disconnected' }).opacity
  < presentationOf({ freshness: 'stale' }).opacity);

/* ── 2. 异常字段清洗 ── */
eq('NaN 缺失', finiteOrNull(NaN), null);
eq('Inf 缺失', finiteOrNull(Infinity), null);
eq('null 不强转 0', finiteOrNull(null), null);
eq('布尔不强转', finiteOrNull(true), null);
eq('空串缺失', finiteOrNull(''), null);
eq('数字串接受', finiteOrNull('3.5'), 3.5);
eq('置信度 0.95', confidenceOf({ confidence: 0.95 }), 0.95);
eq('置信度百分数不擅自换算', confidenceOf({ confidence: 95 }), null);
eq('置信度 NaN 缺失', confidenceOf({ confidence: NaN }), null);
eq('置信度缺失不分级(不惩罚真值)', confidenceTier({}), null);
eq('低置信分级', confidenceTier({ confidence: 0.3 }), 'low');

/* ── 3. 分级亮度 ── */
const nearCar = emphasisOf({ type: 'car', confidence: 0.95 }, 10);
const farStatic = emphasisOf({ type: 'bollard' }, 90);
const lowConf = emphasisOf({ type: 'car', confidence: 0.3 }, 10);
ok('近处高置信车辆最亮', nearCar === 1);
ok('远处静态物退档', farStatic < 0.5);
ok('低置信退档', lowConf < nearCar);

/* ── 4. 标签限量/分级/避让 ── */
{
  const ego = { x: 0, y: 0 };
  const many = [];
  for (let i = 0; i < 40; i++) {
    many.push({ id: i, type: 'car', x: 10 + i * 2, y: (i % 5) * 4, speed: 8 });
  }
  const sel = selectLabels(many, ego);
  ok(`标签限量 <= ${MAX_LABELS}`, sel.length <= MAX_LABELS && sel.length > 0);

  const far = selectLabels([{ id: 1, type: 'car', x: 80, y: 0, speed: 8 }], ego);
  eq('60m 外不挂标签', far.length, 0);

  const ped = selectLabels([
    { id: 1, type: 'car', x: 12, y: 0, speed: 8 },
    { id: 2, type: 'pedestrian', x: 20, y: 0, speed: 1.4 },
  ], ego);
  eq('弱势者优先占位', ped[0].ent.id, 2);
  eq('弱势者 42m 内全量档', ped[0].tier, 'full');

  const crowd = selectLabels([
    { id: 1, type: 'car', x: 15, y: 0, speed: 8 },
    { id: 2, type: 'car', x: 16, y: 0.5, speed: 8 },
    { id: 3, type: 'car', x: 15.5, y: -0.5, speed: 8 },
    { id: 4, type: 'car', x: 15.2, y: 0.2, speed: 8 },
  ], ego);
  ok('拥挤团丢弃低优先级', crowd.length < 4);
  ok('拥挤保留者抬高错开', crowd.some((c) => c.yLift > 0));

  eq('速度/状态/置信全缺失不挂', selectLabels(
    [{ id: 1, type: 'car', x: 10, y: 0 }], ego).length, 0);
  const confOnly = selectLabels(
    [{ id: 1, type: 'car', x: 10, y: 0, confidence: 0.92 }], ego);
  eq('仅置信度可挂且速度为 null 不编造', confOnly[0].speed, null);
  ok('次级文本含真实置信度', confOnly[0].secondary.includes('92%'));
  eq('NaN 坐标不挂', selectLabels(
    [{ id: 1, type: 'car', x: NaN, y: 0, speed: 8 }], ego).length, 0);
  eq('NaN 速度当缺失', selectLabels(
    [{ id: 1, type: 'car', x: 10, y: 0, speed: NaN }], ego).length, 0);
  eq('(type,id) 撞车只留一张', selectLabels([
    { id: 1, type: 'car', x: 10, y: 0, speed: 8 },
    { id: 1, type: 'car', x: 12, y: 0, speed: 9 },
  ], ego).length, 1);
}

/* ── 5. PerceptionView：异常不崩 + stale 去饱和/冻结 ── */
function percStore(freshness) {
  const store = createSceneStore();
  store.freshness = freshness;
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10, length: 4.6 };
  store.entities = [
    { id: 1, type: 'car', x: 15, y: 0, z: 0, heading: 0, speed: 8, length: NaN, width: -2, height: 999 },
    { id: 2, type: 'pedestrian', x: NaN, y: 5, z: 0, heading: NaN, speed: 1 },
    { id: 3, type: 'car', x: 70, y: 3, z: 0, heading: 0, speed: 12 },
    null,
  ];
  store.perceived = [
    { id: 9, type: 'car', x: 20, y: -4, z: 0, heading: 0, confidence: 0.3 },
  ];
  store.predictions = [{
    object_id: 1, wx: 15, wy: 0,
    branches: [
      { mode: 'lane_keep', points: [[15, 0], [30, 0], [45, 0]] }, // 无概率
      { mode: 'cut_in_left', probability: NaN, points: [[15, 0], [30, 2], [45, 4]] },
      { mode: 'yield_decel', probability: 5, points: [[15, 0], [25, 0]] }, // 越界
    ],
  }];
  store.pointCloud = [
    { x: 5, y: 0, z: 0.5 }, { x: NaN, y: 0, z: 0 }, null, [6, 1, 1.2],
  ];
  return store;
}
{
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  view.update(percStore('live'), 0);
  const wires = scene.children.filter((o) => o.isLineSegments
    && o.geometry.attributes.position.array.length === 128 * 72);
  eq('线框 mesh 存在', wires.length, 1);
  const pos = wires[0].geometry.attributes.position.array;
  const col = wires[0].geometry.attributes.color.array;
  const n = wires[0].geometry.drawRange.count;
  ok('NaN 实体被过滤(车+远车+感知车=3框)', n === 3 * 24);
  let finite = true;
  for (let i = 0; i < n * 3; i++) if (!Number.isFinite(pos[i]) || !Number.isFinite(col[i])) finite = false;
  ok('异常尺寸/朝向下顶点与颜色全有限', finite);
  let maxY = -Infinity;
  for (let i = 1; i < n * 3; i += 3) maxY = Math.max(maxY, pos[i]);
  ok('999m 高度被钳制', maxY < 16);

  const liveCol = Array.from(col.slice(0, 72));
  const liveOpacity = wires[0].material.opacity;
  view.update(percStore('stale'), 1000);
  const staleCol = Array.from(col.slice(0, 72));
  const spread = (a) => Math.max(...a) - Math.min(...a);
  ok('stale 线框去饱和(色散收窄)', spread(staleCol) < spread(liveCol));
  ok('stale 线框降透明', wires[0].material.opacity < liveOpacity);

  // 空数据不崩
  const empty = createSceneStore();
  empty.freshness = 'stale';
  view.update(empty, 2000);
  ok('空 store 不崩', true);
  view.dispose();
  eq('dispose 后场景清空', scene.children.length, 0);
}

/* ── 6. TrajectoryView：NaN 点/缺失速度 + stale 冻结流光 ── */
{
  const scene = new THREE.Scene();
  const view = createTrajectoryView(scene);
  const store = createSceneStore();
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10 };
  store.trajectoryPath = [[2, 0], [NaN, 0, 5], [12, 0], [22, 1], null, [32, 1]];
  store.freshness = 'live';
  view.update(store);
  const group = scene.children[0];
  const ribbon = group.children[1];
  ok('缺失速度轨迹仍渲染', ribbon.geometry.drawRange.count > 0);
  const col = ribbon.geometry.attributes.color.array;
  let finite = true;
  for (let i = 0; i < ribbon.geometry.drawRange.count * 4; i++) {
    if (!Number.isFinite(col[i])) finite = false;
  }
  ok('缺失速度不产生 NaN 颜色', finite);
  const liveAlpha = col[3];
  store.freshness = 'stale';
  view.update(store);
  ok('stale 轨迹降透明', col[3] < liveAlpha);
  const flow = group.children[3];
  const flowCol = flow.geometry.attributes.color.array;
  let flowMax = 0;
  for (let i = 3; i < flow.geometry.drawRange.count * 4; i += 4) {
    flowMax = Math.max(flowMax, flowCol[i]);
  }
  eq('stale 流光高亮熄灭(不假活)', flowMax, 0);
  store.trajectoryPath = null;
  view.update(store);
  eq('无轨迹清空', ribbon.geometry.drawRange.count, 0);
  view.dispose();
}

/* ── 7. EffectView：池复用 + stale 冻结 + 无 ego 清残影 ── */
{
  const scene = new THREE.Scene();
  const view = createEffectView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10, brake: 1.2, lights: 4 };
  store.entities = [];
  for (let i = 0; i < 10; i++) {
    store.entities.push({
      id: i, type: 'car', x: 10 + i, y: 4, z: 0, heading: 0,
      speed: 10, vx: 8, vy: -3, width: 2,
    });
  }
  store.env = { weather: 'rain' };
  view.update(store, 0);
  const group = scene.children[0];
  const childCount = group.children.length;
  const visibleCutin = group.children.filter(
    (c) => c.visible && c.geometry && c.geometry.attributes.position.count === 30).length;
  ok(`切入警示限量 <=6 (实际 ${visibleCutin})`, visibleCutin <= 6 && visibleCutin > 0);
  view.update(store, 500);
  eq('池复用:子对象数不增长', group.children.length, childCount);

  store.freshness = 'stale';
  view.update(store, 1000);
  const wake = group.children.find((c) => c.isGroup);
  eq('stale 雨雾隐藏', wake.visible, false);

  store.ego = null;
  view.update(store, 1500);
  ok('无 ego 清全部特效残影',
    group.children.every((c) => !c.visible || c.isGroup));
  view.dispose();
  eq('dispose 后场景清空', scene.children.length, 0);
}

/* ── 8. LaneDiagView：刻度方向 + stale 签名重建 ── */
{
  const scene = new THREE.Scene();
  const view = createLaneDiagView(scene);
  view.setVisible(true);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 10, y: 10, heading: 0 }; // 朝东
  store.planningDebug = {
    ref_x: [0, 10, 20], ref_y: [10, 10, 10], lane_width: 3.5, n_lanes: 2,
  };
  store.laneMatch = { x: 10, y: 10, lane_id: 1, offset: 0 };
  store.perceivedLanes = { frame_id: 1, boundaries: [{ pts: [[0, 8], [20, 8]] }] };
  store.roadNetwork = { edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }] };
  view.update(store);
  const group = scene.children[0];
  ok('诊断线已建', group.children.length >= 3);
  // 朝东时刻度应沿南北(ENU y 变化、x 不变)；worldToThree 后 z 变化
  const tick = group.children.find((c) => c.geometry.attributes.position.count === 2
    && c.material.color.getHex() === 0x3fb950);
  const tp = tick.geometry.attributes.position.array;
  ok('刻度垂直于航向', Math.abs(tp[0] - tp[3]) < 1e-6 && Math.abs(tp[2] - tp[5]) > 3);
  const liveOpacity = tick.material.opacity;
  store.freshness = 'stale';
  view.update(store);
  const tick2 = group.children.find((c) => c.geometry.attributes.position.count === 2
    && c.material.opacity < liveOpacity);
  ok('stale 诊断线降透明(签名含新鲜度触发重建)',
    tick2.material.opacity < liveOpacity);
  // 异常数据不崩
  store.planningDebug = { ref_x: [NaN, 'x'], ref_y: [null], lane_width: NaN, n_lanes: NaN };
  store.laneMatch = { x: NaN, y: undefined };
  store.perceivedLanes = { boundaries: [null, { pts: 'bad' }, { pts: [[NaN, 0]] }] };
  view.update(store);
  ok('异常诊断数据不崩', true);
  view.dispose();
}

done();
