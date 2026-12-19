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
  emphasisOf, selectLabels, MAX_LABELS, boundedSample,
  rankPredictionBranches, probabilityOf, hazardLightOn, lightsMaskOf,
  clampLabelSpeed,
} = await import('../tools/flowboard/js/vis/view/PerceptionState.js');
const { createLabelView } = await import('../tools/flowboard/js/vis/view/LabelView.js');
const { createPerceptionView } = await import('../tools/flowboard/js/vis/view/PerceptionView.js');
const { createTrajectoryView } = await import('../tools/flowboard/js/vis/view/TrajectoryView.js');
const { createEffectView } = await import('../tools/flowboard/js/vis/view/EffectView.js');
const { createLaneDiagView } = await import('../tools/flowboard/js/vis/view/LaneDiagView.js');
const { createSceneStore } = await import('../tools/flowboard/js/vis/store/SceneStore.js');

console.log('=== V-C4 感知与轨迹面 ===\n');

/* ── 1. 新鲜度五态口径 ── */
eq('显式 stale 生效', freshnessOf({ freshness: 'stale' }), 'stale');
eq('非法状态回退 unknown 不默认 live', freshnessOf({ freshness: 'bogus' }), 'unknown');
eq('大写 STALE 不采信回退 unknown', freshnessOf({ freshness: 'STALE' }), 'unknown');
eq('空 store unknown', freshnessOf({}), 'unknown');
eq('null store unknown', freshnessOf(null), 'unknown');
ok('bogus/STALE/空 store 不动画',
  !presentationOf({ freshness: 'bogus' }).animate
  && !presentationOf({ freshness: 'STALE' }).animate
  && !presentationOf({}).animate && !presentationOf(null).animate);
eq('离线宿主显式 offlineDemo 才 demo', freshnessOf({ offlineDemo: true }), 'demo');
ok('demo 动画但降饱和与 live 区分',
  presentationOf({ offlineDemo: true }).animate
  && presentationOf({ offlineDemo: true }).saturation < 1);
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
eq('数字串腐蚀不强转', finiteOrNull('3.5'), null);
eq('坐标数字串不落原点', finiteOrNull('0'), null);
eq('置信度数字串缺失', confidenceOf({ confidence: '0.9' }), null);
eq('概率数字串非法', probabilityOf({ probability: '0.9' }), null);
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


/* ── 9. R2 新鲜度 DOM 口径 ── */
{
  const fakeDoc = (freshness) => ({
    body: { dataset: freshness === undefined ? {} : { freshness } },
    documentElement: { clientWidth: 1920 },
    createElement: () => ({
      width: 0, height: 0,
      getContext: () => ({
        beginPath() {}, roundRect() {}, rect() {}, fill() {}, stroke() {},
        clearRect() {}, fillText() {}, strokeText() {},
        measureText: () => ({ width: 60 }),
      }),
    }),
  });
  globalThis.document = fakeDoc('stale');
  eq('DOM data-freshness 生效', freshnessOf({}), 'stale');
  eq('store bogus 时 DOM 真相接管', freshnessOf({ freshness: 'bogus' }), 'stale');
  eq('body stale 压过 store 粘 live（R3 单一优先级）', freshnessOf({ freshness: 'live' }), 'stale');
  globalThis.document = fakeDoc('live');
  eq('body live 为 DOM 真相压过 store stale', freshnessOf({ freshness: 'stale' }), 'live');
  globalThis.document = fakeDoc(undefined);
  eq('无 DOM 真相时 store 显式注入生效', freshnessOf({ freshness: 'live' }), 'live');
  eq('offlineDemo 压过 store 粘 live', freshnessOf({ freshness: 'live', offlineDemo: true }), 'demo');
  globalThis.document = fakeDoc('STALE');
  eq('DOM 大写 STALE 不采信', freshnessOf({}), 'unknown');
  globalThis.document = fakeDoc(undefined);
  eq('DOM 无属性不默认 live', freshnessOf({}), 'unknown');
  globalThis.document = fakeDoc(undefined);
  globalThis.document.body.dataset.offlineDemo = 'true';
  eq('DOM 显式 offline-demo 才 demo', freshnessOf({}), 'demo');
  delete globalThis.document;
}

/* ── 10. R2 有界输入 ── */
{
  const big = Array.from({ length: 20000 }, (_, i) => i);
  const sampled = boundedSample(big, 512);
  ok('有界抽样不超 cap', sampled.length <= 512);
  eq('有界抽样保留末元素', sampled[sampled.length - 1], 19999);
  eq('非数组抽样为空', boundedSample('bad', 10).length, 0);
  eq('未超限原样返回', boundedSample([1, 2], 10).length, 2);

  // 无界 entities/perceived/预测点：入口抽样后计数仍有界、不崩
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10 };
  store.entities = Array.from({ length: 20000 }, (_, i) => ({
    id: i, type: 'car', x: 10 + (i % 80), y: (i % 40) - 20, z: 0, heading: 0,
  }));
  store.perceived = Array.from({ length: 20000 }, (_, i) => ({
    id: 50000 + i, type: 'car', x: 12 + (i % 70), y: (i % 30) - 15, z: 0,
  }));
  const sharedPts = Array.from(
    { length: 5000 }, (_, k) => [15 + k * 0.01, k * 0.001]);
  store.predictions = Array.from({ length: 5000 }, (_, i) => ({
    object_id: i, wx: 15, wy: 0,
    branches: Array.from({ length: 50 }, () => ({
      mode: 'lane_keep', probability: 0.5, points: sharedPts,
    })),
  }));
  view.update(store, 0);
  const wires = scene.children.find((o) => o.isLineSegments
    && o.geometry.attributes.position.array.length === 128 * 72);
  ok('无界输入线框计数有界', wires.geometry.drawRange.count <= 128 * 24);
  view.dispose();

  const trajScene = new THREE.Scene();
  const traj = createTrajectoryView(trajScene);
  const tStore = createSceneStore();
  tStore.freshness = 'live';
  tStore.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10 };
  tStore.trajectoryPath = Array.from(
    { length: 50000 }, (_, i) => [2 + i * 0.01, 0, 8]);
  traj.update(tStore);
  ok('无界轨迹有界渲染不崩',
    trajScene.children[0].children[1].geometry.drawRange.count > 0);
  traj.dispose();
}

/* ── 11. R2 非法概率不抢主模态、次模态过滤不绕过 ── */
{
  const ranked = rankPredictionBranches([
    { mode: 'illegal', probability: 5 },
    { mode: 'primary', probability: 0.8 },
    { mode: 'low', probability: 0.05 },
    { mode: 'secondary', probability: 0.2 },
    { mode: 'nan', probability: NaN },
  ]);
  eq('非法概率不抢主模态', ranked[0].branch.mode, 'primary');
  ok('主模态标记正确', ranked[0].isPrimary);
  eq('低概率+非法次模态都被过滤', ranked.length, 2);
  eq('合法次模态保留', ranked[1].branch.mode, 'secondary');
  const neutral = rankPredictionBranches([
    { mode: 'a' }, { mode: 'b', probability: 9 },
    { mode: 'c', probability: '0.9' }, { mode: 'd' },
  ]);
  eq('全非法中性限量 3', neutral.length, 3);
  ok('全非法第一条中性主模态', neutral[0].isPrimary && neutral[0].prob === null);

  // 视图集成：非法+低概率分支不画丝带
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10 };
  store.entities = [{ id: 1, type: 'car', x: 15, y: 0, z: 0, heading: 0 }];
  const pts = [[15, 0], [30, 0], [45, 0]];
  store.predictions = [{
    object_id: 1, wx: 15, wy: 0,
    branches: [
      { mode: 'lane_keep', probability: 5, points: pts },
      { mode: 'cut_in_left', probability: 0.8, points: pts },
      { mode: 'yield_decel', probability: 0.05, points: pts },
      { mode: 'lane_keep', probability: 0.2, points: pts },
    ],
  }];
  view.update(store, 0);
  const predMesh = scene.children.find((o) => o.isGroup
    && o.name === 'predictionTrajectories').children[0];
  eq('预测丝带只画主+合法次模态(2条)', predMesh.geometry.drawRange.count, 144);
  view.dispose();
}

/* ── 12. R2 null/''/true/数字串坐标不落原点 ── */
{
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10 };
  store.entities = [
    { id: 1, type: 'car', x: null, y: 0, z: 0 },
    { id: 2, type: 'car', x: '', y: '', z: 0 },
    { id: 3, type: 'car', x: true, y: true, z: 0 },
    { id: 4, type: 'car', x: '15', y: '0', z: 0 },
    { id: 5, type: 'car', x: 20, y: 0, z: 0, heading: 0 },
  ];
  store.perceived = [
    { id: 6, type: 'car', x: null, y: null, z: 0 },
    { id: 7, type: 'car', x: '25', y: 0, z: 0 },
  ];
  store.facilities = [{ id: 8, type: 'bollard', x: null, y: 0, z: 0 }];
  view.update(store, 0);
  const wires = scene.children.find((o) => o.isLineSegments
    && o.geometry.attributes.position.array.length === 128 * 72);
  eq('腐蚀坐标实体全丢弃只剩真车', wires.geometry.drawRange.count, 24);

  // ego 缺失清预测残影
  store.predictions = [{
    object_id: 5, wx: 20, wy: 0,
    branches: [{ mode: 'lane_keep', probability: 0.9,
      points: [[20, 0], [35, 0], [50, 0]] }],
  }];
  view.update(store, 16);
  const predMesh = scene.children.find((o) => o.isGroup
    && o.name === 'predictionTrajectories').children[0];
  ok('有 ego 时预测丝带存在', predMesh.geometry.drawRange.count > 0);
  store.ego = null;
  view.update(store, 32);
  eq('ego 缺失清预测残影', predMesh.geometry.drawRange.count, 0);
  store.ego = { x: '0', y: null };
  view.update(store, 48);
  eq('ego 腐蚀坐标同样清残影', predMesh.geometry.drawRange.count, 0);
  view.update(null, 64);
  view.update(undefined, 80);
  view.update({}, 96);
  ok('PerceptionView 空/null store 不崩', true);
  view.dispose();
}

/* ── 13. R2 合成 vs 真实点云可区分 ── */
{
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10 };
  store.entities = [{ id: 1, type: 'car', x: 15, y: 0, z: 0, heading: 0 }];
  store.pointCloud = null;
  view.update(store, 0);
  const points = scene.children.find((o) => o.isPoints);
  eq('无原始流标记 synthetic', points.userData.pointCloudSource, 'synthetic');
  const synthSize = points.material.size;
  const synthOpacity = points.material.opacity;
  store.pointCloud = [{ x: 5, y: 0, z: 0.5 }, { x: 6, y: 1, z: 1.2 }];
  view.update(store, 16);
  eq('有原始流标记 real', points.userData.pointCloudSource, 'real');
  ok('真实点云更大更亮与合成区分',
    points.material.size > synthSize
    && points.material.opacity > synthOpacity);
  view.dispose();
}

/* ── 14. R2 标签口径 ── */
{
  const ego = { x: 0, y: 0 };
  eq('速度域钳制上限', clampLabelSpeed(1e9), 80);
  eq('速度域钳制下限', clampLabelSpeed(-1e9), -30);
  eq('速度数字串缺失', clampLabelSpeed('8'), null);
  const clamped = selectLabels(
    [{ id: 1, type: 'car', x: 10, y: 0, speed: 9999 }], ego);
  eq('标签速度钳制后显示', clamped[0].speed, 80);
  const fromVel = selectLabels(
    [{ id: 1, type: 'car', x: 10, y: 0, vx: 3, vy: 4 }], ego);
  eq('感知速度由 vx/vy 合成', fromVel[0].speed, 5);
  eq('紧凑档无速度不挂空标签', selectLabels(
    [{ id: 1, type: 'car', x: 45, y: 0, confidence: 0.9 }], ego).length, 0);
  const unknownDist = selectLabels(
    [{ id: 1, type: 'car', x: 10, y: 0, speed: 8 }], { x: NaN, y: 0 });
  eq('ego 无效距离 unknown 不编造 0', unknownDist[0].dist, null);
  eq('ego 无效只给紧凑档', unknownDist[0].tier, 'compact');
  eq('null 坐标标签不挂', selectLabels(
    [{ id: 1, type: 'car', x: null, y: 0, speed: 8 }], ego).length, 0);
  eq('数字串坐标标签不挂', selectLabels(
    [{ id: 1, type: 'car', x: '10', y: 0, speed: 8 }], ego).length, 0);

  // 拥挤豁免上限：10 个近处行人同点不糊团
  const peds = Array.from({ length: 10 }, (_, i) => ({
    id: i, type: 'pedestrian', x: 10, y: 0, speed: 1.4,
  }));
  const crowdSel = selectLabels(peds, ego);
  ok(`同点拥挤豁免有上限 (实际 ${crowdSel.length})`,
    crowdSel.length <= 4 && crowdSel.length >= 2);
  ok('拥挤标签横移错开', crowdSel.some((c) => c.xOffset !== 0 || c.yOffset !== 0));

  // ego 纳入避让：贴 ego 的 NPC 标签被抬高/横移
  const nearEgo = selectLabels(
    [{ id: 1, type: 'car', x: 1, y: 0, speed: 8 }], ego);
  ok('ego 占位避让抬高或横移',
    nearEgo[0].yLift > 0 || nearEgo[0].xOffset !== 0 || nearEgo[0].yOffset !== 0);
}

/* ── 15. R2 LabelView DOM 集成 ── */
{
  globalThis.document = {
    body: { dataset: {} },
    documentElement: { clientWidth: 1920 },
    createElement: () => ({
      width: 0, height: 0,
      getContext: () => ({
        beginPath() {}, roundRect() {}, rect() {}, fill() {}, stroke() {},
        clearRect() {}, fillText() {}, strokeText() {},
        measureText: () => ({ width: 60 }),
      }),
    }),
  };
  const scene = new THREE.Scene();
  const view = createLabelView(scene);
  const group = scene.children[0];
  const labelSprites = () => group.children.filter(
    (c) => c.isSprite && c.renderOrder === 30);
  const backings = () => group.children.filter(
    (c) => c.isSprite && c.renderOrder === 29);
  const leaders = () => group.children.find((c) => c.isLineSegments);

  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10, height: 1.5 };
  store.entities = [
    { id: 1, type: 'car', x: 15, y: 0, z: 0, speed: 8, height: 1.5 },
    { id: 2, type: 'car', x: null, y: 0, speed: 8 },
    { id: 3, type: 'car', x: '20', y: 0, speed: 8 },
  ];
  store.perceived = [
    { id: 9, type: 'pedestrian', x: 12, y: 4, z: 0, vx: 1, vy: 0 },
  ];
  view.update(store);
  eq('ego+真值+感知标签共 3 张(腐蚀坐标丢弃)', labelSprites().length, 3);
  eq('每张标签有底板', backings().length, 3);
  eq('引导线与标签同数', leaders().geometry.drawRange.count, 6);
  const liveBackingOpacity = backings()[0].material.opacity;
  const fullScale = Math.max(...labelSprites().map((s) => s.scale.x));

  store.freshness = 'stale';
  view.update(store);
  ok('stale 标签透明度有下限可读',
    labelSprites().every((s) => s.material.opacity >= 0.85));
  ok('stale 底板加深',
    backings()[0].material.opacity > liveBackingOpacity);

  // ego NaN 不挂 ego 标签，NPC 仍挂
  store.freshness = 'live';
  store.ego = { x: NaN, y: 0, speed: 10 };
  view.update(store);
  eq('ego NaN 不挂 ego 标签', labelSprites().length, 2);

  // 小窗放大
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 10, height: 1.5 };
  globalThis.document.documentElement.clientWidth = 900;
  view.update(store);
  const smallScale = Math.max(...labelSprites().map((s) => s.scale.x));
  ok('小窗标签放大补偿', smallScale > fullScale);

  view.update(null);
  eq('null store 清标签不崩', labelSprites().length, 0);
  view.update({});
  ok('空 store 不崩', true);
  view.dispose();
  eq('LabelView dispose 清空场景', scene.children.length, 0);
  delete globalThis.document;
}

/* ── 16. R2 LaneDiag 签名覆盖全部几何输入 ── */
{
  const scene = new THREE.Scene();
  const view = createLaneDiagView(scene);
  view.setVisible(true);
  const group = scene.children[0];
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 10, y: 10, heading: 0 };
  store.planningDebug = {
    ref_x: [0, 10, 20], ref_y: [10, 10, 10], lane_width: 3.5, n_lanes: 2,
  };
  store.laneMatch = { x: 10, y: 10, lane_id: 1, offset: 0 };
  store.perceivedLanes = { frame_id: 1, boundaries: [{ pts: [[0, 8], [20, 8]] }] };
  store.roadNetwork = { edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }] };
  const tickOf = () => group.children.find((c) => c.geometry.attributes.position.count === 2
    && c.material.color.getHex() === 0x3fb950);
  const detectedOf = () => group.children.find(
    (c) => c.material.color.getHex() === 0xff9f1c);
  const latticeCount = () => group.children.filter(
    (c) => c.material.color.getHex() === 0x8b949e).length;

  view.update(store);
  const tick1 = Array.from(tickOf().geometry.attributes.position.array);
  // 只改 heading：刻度方向必须变（签名含 heading）
  store.ego = { x: 10, y: 10, heading: Math.PI / 2 };
  view.update(store);
  const tick2 = Array.from(tickOf().geometry.attributes.position.array);
  ok('heading 变化触发刻度重建', tick1.some((v, i) => Math.abs(v - tick2[i]) > 0.5));
  // 只改 lane_width：刻度长度必须变
  store.planningDebug = { ...store.planningDebug, lane_width: 7 };
  view.update(store);
  const tp = tickOf().geometry.attributes.position.array;
  const tickLen = Math.hypot(tp[0] - tp[3], tp[2] - tp[5]);
  ok(`lane_width 变化触发重建 (刻度长 ${tickLen.toFixed(1)})`, tickLen > 6);
  store.planningDebug = { ...store.planningDebug, lane_width: 3.5 };
  // 只改 n_lanes：格网条数变
  view.update(store);
  const latticeBefore = latticeCount();
  store.planningDebug = { ...store.planningDebug, n_lanes: 4 };
  view.update(store);
  ok('n_lanes 变化触发格网重建', latticeCount() > latticeBefore);
  store.planningDebug = { ...store.planningDebug, n_lanes: 2 };
  view.update(store);
  // 边界内容变（同 frame_id、同点数）：校验和触发重建
  const boundBefore = Array.from(detectedOf().geometry.attributes.position.array);
  store.perceivedLanes = { frame_id: 1, boundaries: [{ pts: [[0, 6], [20, 6]] }] };
  view.update(store);
  const boundAfter = Array.from(detectedOf().geometry.attributes.position.array);
  ok('boundary 内容变化触发重建',
    boundBefore.some((v, i) => Math.abs(v - boundAfter[i]) > 0.5));
  // frame_id 缺失：原地改边界也强制重建
  store.perceivedLanes = { boundaries: [{ pts: [[0, 4], [20, 4]] }] };
  view.update(store);
  const noFrame1 = Array.from(detectedOf().geometry.attributes.position.array);
  store.perceivedLanes.boundaries[0].pts = [[0, 2], [20, 2]];
  view.update(store);
  const noFrame2 = Array.from(detectedOf().geometry.attributes.position.array);
  ok('frame_id 缺失强制重建',
    noFrame1.some((v, i) => Math.abs(v - noFrame2[i]) > 0.5));
  // lane_data 内容变（同 roadHash）：格网跟随
  store.roadNetwork = {
    edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }],
    lane_data: { e1: [{ centerline: [[0, 12], [20, 12]] }] },
  };
  store.roadHash = 'same';
  view.update(store);
  const lattice1 = group.children.find(
    (c) => c.material.color.getHex() === 0x8b949e);
  const latticePos1 = Array.from(lattice1.geometry.attributes.position.array);
  store.roadNetwork.lane_data.e1[0].centerline = [[0, 14], [20, 14]];
  view.update(store);
  const lattice2 = group.children.find(
    (c) => c.material.color.getHex() === 0x8b949e);
  const latticePos2 = Array.from(lattice2.geometry.attributes.position.array);
  ok('lane_data 内容变化触发重建',
    latticePos1.some((v, i) => Math.abs(v - latticePos2[i]) > 0.5));
  // 腐蚀坐标边界不落原点：null 点丢弃后只剩 1 点不成线
  store.perceivedLanes = {
    frame_id: 9,
    boundaries: [{ pts: [[null, null], ['', true], ['5', '5']] }],
  };
  view.update(store);
  eq('腐蚀坐标边界不画假线', detectedOf(), undefined);
  view.update(null);
  eq('LaneDiag null store 清残留', group.children.length, 0);
  view.dispose();
}

/* ── 17. R2 lights 位掩码域校验 + 空 store 全面不崩 ── */
{
  eq('lights 合法掩码', lightsMaskOf(4), 4);
  eq('lights 小数非法', lightsMaskOf(4.5), null);
  eq('lights 负数非法', lightsMaskOf(-4), null);
  eq('lights 超八位非法', lightsMaskOf(260), null);
  eq('lights 数字串非法', lightsMaskOf('4'), null);
  ok('双闪位判定', hazardLightOn(4) && hazardLightOn(0xff) && !hazardLightOn(0xfb));
  ok('腐蚀 lights 不点亮双闪',
    !hazardLightOn(4.5) && !hazardLightOn(-4) && !hazardLightOn(260)
    && !hazardLightOn('4') && !hazardLightOn(true));

  const scene = new THREE.Scene();
  const view = createEffectView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.entities = [];
  const hazard = () => scene.children[0].children[1];
  const brake = () => scene.children[0].children[0];
  for (const bad of [4.5, -4, 260, '4', true]) {
    store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 5, lights: bad, brake: '9' };
    view.update(store, 0);
    ok(`lights=${JSON.stringify(bad)} 双闪不亮且制动串不亮`,
      !hazard().visible && !brake().visible);
  }
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 5, lights: 4, brake: 1.2 };
  view.update(store, 0);
  ok('合法 lights/brake 正常点亮', hazard().visible && brake().visible);
  view.update(null, 0);
  view.update({}, 0);
  ok('EffectView 空/null store 不崩', true);
  view.dispose();

  const trajScene = new THREE.Scene();
  const traj = createTrajectoryView(trajScene);
  traj.update(null);
  traj.update({});
  traj.update({ ego: { x: null, y: '' }, trajectoryPath: [[null, 0], ['', 1]] });
  ok('TrajectoryView 空/腐蚀 store 不崩', true);
  traj.dispose();
}

done();
