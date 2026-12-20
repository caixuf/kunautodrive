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
  clampLabelSpeed, entityKindOf, velocityVectorOf, labelSpeedOf, isParked,
  labelScaleFactor, dimensionDomainOf, boundedIndices,
  frameIdOf, frameIdFromFrame, frameBindingOf, labelSecondary,
  validFrameId, referenceZOf, labelRectOverlapArea, labelBoardOf,
  predictionSaturationOf, gateScaleForCamDist, desaturateRgb,
  CANVAS_SATURATION,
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
  // R7 几何含暗描边带+主带+门架横档，索引数随之增加；
  // 分支数仍只画主+合法次模态 2 条（非法/低概率不画）。
  eq('预测丝带只画主+合法次模态(2条)', predMesh.userData.targets.length, 2);
  const gateMesh = scene.children.find((o) => o.isGroup
    && o.name === 'predictionTrajectories').children[1];
  ok('预测丝带描边+主带索引', predMesh.geometry.drawRange.count > 0);
  ok('预测门架横档独立mesh索引', gateMesh.geometry.drawRange.count > 0
    && gateMesh.material.depthTest === false);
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
  eq('R5 腐蚀速度回 null 不挂假标签', clamped.length, 0);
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

/* ── 18. R3 体验/工程必须改 ── */
{
  // 新鲜度优先级与 V-C3 对齐 + 停摆场景：body stale、store 滞留 live
  globalThis.document = {
    body: { dataset: { freshness: 'stale' } },
    documentElement: { clientWidth: 1920 },
    createElement: () => ({
      width: 0, height: 0,
      getContext: () => ({
        beginPath() {}, roundRect() {}, rect() {}, fill() {}, stroke() {},
        clearRect() {}, fillText() {}, strokeText() {},
        createRadialGradient: () => ({ addColorStop() {} }),
        measureText: () => ({ width: 60 }),
      }),
    }),
  };
  eq('停摆时 body stale 压 store live', freshnessOf({ freshness: 'live' }), 'stale');
  ok('停摆时感知层不动画', !presentationOf({ freshness: 'live' }).animate);
  globalThis.document.body.dataset = { freshness: 'live' };
  eq('body live 压 store stale', freshnessOf({ freshness: 'stale' }), 'live');
  globalThis.document.body.dataset = {};

  // boundedSample 平滑：n=cap+1 不腰斩、恰好 cap、首末保留、单调
  const smooth = boundedSample(Array.from({ length: 513 }, (_, i) => i), 512);
  eq('抽样平滑 n=513 恰好 512', smooth.length, 512);
  eq('抽样保留首元素', smooth[0], 0);
  eq('抽样保留末元素', smooth[smooth.length - 1], 512);
  ok('抽样下标单调不减', smooth.every((v, i) => i === 0 || v >= smooth[i - 1]));
  eq('boundedIndices 平滑恰好 cap', boundedIndices(100000, 512).length, 512);
  eq('boundedIndices 保留末下标', boundedIndices(100000, 512)[511], 99999);

  // kind 回退 + 倒车速度符号 + vx/vy 域校验
  eq('kind 回退类别', entityKindOf({ type: 'unknown', kind: 'truck' }), 'truck');
  eq('type 有效优先', entityKindOf({ type: 'car', kind: 'truck' }), 'car');
  const kindSel = selectLabels(
    [{ id: 7, type: 'unknown', kind: 'car', x: 25, y: 0, speed: 6 }], { x: 0, y: 0 });
  eq('kind 回退可挂标签', kindSel.length, 1);
  eq('kind 标签类别', kindSel[0].kind, 'car');
  eq('倒车速度带负号', labelSpeedOf({ heading: 0, vx: -3, vy: 0 }), -3);
  eq('前进速度正号', labelSpeedOf({ heading: 0, vx: 3, vy: 4 }), 5);
  eq('heading 缺失只报模长', labelSpeedOf({ vx: -3, vy: 0 }), 3);
  eq('vx/vy 越界不合成', labelSpeedOf({ heading: 0, vx: 1e6, vy: 0 }), null);
  eq('vx/vy 半缺失不合成', labelSpeedOf({ heading: 0, vx: 3 }), null);
  eq('速度向量域校验', velocityVectorOf({ vx: 60, vy: 60 }), null);
  ok('速度向量域内通过', velocityVectorOf({ vx: 3, vy: 4 }).speed === 5);

  // 距离补偿 + 20-40m 全量档至少 3 张
  eq('近处不放大', labelScaleFactor(10), 1);
  ok('40m 距离补偿放大', labelScaleFactor(40) > 2.0);
  ok('60m 补偿封顶', labelScaleFactor(60) <= 3.2);
  ok('38m 补偿守次级可读(R4)', labelScaleFactor(38) >= 2.3);
  const midSel = selectLabels([
    { id: 1, type: 'car', x: 22, y: -3.5, speed: 7 },
    { id: 2, type: 'car', x: 30, y: 0, speed: 7 },
    { id: 3, type: 'car', x: 38, y: 3.5, speed: 7 },
  ], { x: 0, y: 0 });
  eq('20-40m 至少 3 张标签', midSel.length, 3);
  ok('20-40m 全量档可读', midSel.every((c) => c.tier === 'full'));
  ok('20-40m 补偿系数递增',
    midSel[0].scaleFactor <= midSel[2].scaleFactor
    && midSel[2].scaleFactor > 1.4);

  // 类别尺寸域
  ok('小汽车尺寸域钳制', dimensionDomainOf('car')[0] <= 6);
  ok('设施尺寸域钳制', dimensionDomainOf('bollard')[2] <= 1.4);

  // LabelView：ego 无数值速度/大一号/低净空/depthTest/探针计数
  const scene = new THREE.Scene();
  const view = createLabelView(scene);
  const group = scene.children[0];
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 17, height: 1.5 };
  store.entities = [
    { id: 1, type: 'car', x: 28, y: 0, z: 0, heading: 0, speed: 7, height: 1.5 },
    { id: 2, type: 'unknown', kind: 'car', x: 35, y: 3.5, heading: 0, vx: -2, vy: 0 },
  ];
  store.perceived = [];
  view.update(store);
  const sprites = group.children.filter((c) => c.isSprite && c.renderOrder === 30);
  const egoSprite = sprites.find((sp) => sp.userData.vc4.key === 'ego');
  ok('ego 标签存在', !!egoSprite);
  eq('ego 标签无数值速度(单口径归 HUD)', egoSprite.userData.vc4.speed, null);
  ok('ego 标签尺度收敛不压轨迹(R4)', egoSprite.scale.x >= 2.0 && egoSprite.scale.x <= 2.3);
  ok('ego 标签低净空贴车顶', egoSprite.position.y < 1.5 + 0.8);
  ok('标签 depthTest 开启防穿墙',
    sprites.every((sp) => sp.material.depthTest === true));
  const leaders = group.children.find((c) => c.isLineSegments);
  ok('引导线 depthTest 开启', leaders.material.depthTest === true);
  eq('探针标签计数', group.userData.labelCount, 3);
  eq('探针 NPC 标签计数', group.userData.npcLabelCount, 2);
  const rev = sprites.find((sp) => sp.userData.vc4.key === 'car:2');
  eq('倒车 NPC 标签负速度', rev.userData.vc4.speed, -2);
  const dupSel = selectLabels([
    { id: 1, type: 'car', x: 28, y: 0, speed: 7, _labelSource: 'gt' },
    { id: 101, type: 'unknown', kind: 'car', x: 28.4, y: 0.15, speed: 7, confidence: 0.92, _labelSource: 'perceived' },
  ], { x: 0, y: 0 });
  eq('真值/感知同车空间去重只留一张', dupSel.length, 1);
  const lead = sprites.find((sp) => sp.userData.vc4.key === 'car:1');
  ok('28m 前车标签距离补偿后尺度', lead.scale.x > 3.2);
  store.freshness = 'stale';
  view.update(store);
  eq('stale ego 标签标最后已知不显 0.0',
    egoSprite.userData.vc4.secondary, '最后已知');
  eq('stale ego 仍无数值速度', egoSprite.userData.vc4.speed, null);
  view.dispose();
  delete globalThis.document;
}

/* ── 19. R3 幽灵框溯源 / facilities 不入 diff / heading 不编造 ── */
{
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 7 };
  store.entities = [
    { id: 1, type: 'car', x: 28, y: 0, z: 0, heading: 0, length: 99, width: 99, height: 99 },
    { id: 2, type: 'car', x: 20, y: 4, z: 0 }, // heading/vxvy 全缺失
  ];
  store.perceived = [
    { id: 9, type: 'unknown', kind: 'car', x: 35, y: -3.5, z: 0, vx: 7, vy: 0, confidence: 0.9 },
  ];
  store.facilities = [
    { id: 50, type: 'tree', x: 6, y: 5, z: 0, heading: 0, length: 4.6, width: 2, height: 4.5 },
    { id: 51, type: 'bollard', x: 8, y: -4, z: 0, heading: 0 },
  ];
  const brackets = () => scene.children.find((o) => o.name === 'vc4-perception-brackets');
  store.perceptionMode = 'diff';
  view.update(store, 0);
  eq('diff 模式设施不入框', brackets().userData.sourceCounts.facility, 0);
  eq('diff 来源计数 gt', brackets().userData.sourceCounts.gt, 1);
  eq('diff 来源计数 perceived(kind 回退)', brackets().userData.sourceCounts.perceived, 1);
  eq('heading 缺失动态目标不画假框', brackets().userData.gatheredCount, 2);
  eq('探针 pointCloudSource 绑定', brackets().userData.pointCloudSource, 'synthetic');
  ok('探针 bracketCount 绑定', brackets().userData.bracketCount >= 2);
  store.perceptionMode = 'gt';
  view.update(store, 16);
  ok('gt 模式设施分开计数', brackets().userData.sourceCounts.facility >= 1);
  store.perceptionMode = 'perception';
  view.update(store, 32);
  eq('perception 模式只有感知源', brackets().userData.sourceCounts.gt, 0);
  eq('perception 模式设施为 0', brackets().userData.sourceCounts.facility, 0);
  view.dispose();
}

/* ── 20. R3 切入 vx/vy 域校验 + heading 缺失不编造 ── */
{
  const scene = new THREE.Scene();
  const view = createEffectView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 7, brake: 1.2 };
  const cutinCount = () => scene.children[0].userData.vc4.cutin;
  // 合法切入：旁车横向速度足够
  store.entities = [{ id: 1, type: 'car', x: 10, y: 5, z: 0, heading: 0, speed: 7, vx: 7, vy: -3 }];
  view.update(store, 0);
  eq('合法切入触发警示', cutinCount(), 1);
  // vx 越界腐蚀：不触发
  store.entities = [{ id: 1, type: 'car', x: 10, y: 5, z: 0, heading: 0, speed: 7, vx: 1e6, vy: -3 }];
  view.update(store, 16);
  eq('vx 越界不触发假切入', cutinCount(), 0);
  // vy 半缺失：不触发
  store.entities = [{ id: 1, type: 'car', x: 10, y: 5, z: 0, heading: 0, speed: 7, vy: -3 }];
  view.update(store, 32);
  eq('vy 半缺失不触发假切入', cutinCount(), 0);
  // heading+vxvy 全缺失：不编造
  store.entities = [{ id: 1, type: 'car', x: 10, y: 5, z: 0, speed: 7 }];
  view.update(store, 48);
  eq('heading 缺失不编造切入', cutinCount(), 0);
  // ego heading 缺失：切入全清 + 制动光晕隐藏
  store.ego = { x: 0, y: 0, z: 0, speed: 7, brake: 1.2 };
  store.entities = [{ id: 1, type: 'car', x: 10, y: 5, z: 0, heading: 0, speed: 7, vx: 7, vy: -3 }];
  view.update(store, 64);
  eq('ego heading 缺失切入清零', cutinCount(), 0);
  eq('ego heading 缺失制动隐藏', scene.children[0].userData.vc4.brake, false);
  view.dispose();
}

/* ── 21. R3 LaneDiag 签名有界全覆盖 ── */
{
  const scene = new THREE.Scene();
  const view = createLaneDiagView(scene);
  view.setVisible(true);
  const group = scene.children[0];
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 10, y: 10, heading: 0 };
  store.planningDebug = { ref_x: [0, 10, 20], ref_y: [10, 10, 10], lane_width: 3.5, n_lanes: 2 };
  store.laneMatch = { x: 10, y: 10, lane_id: 1, offset: 0 };
  // 单线 2000 点：画出抽样 512 点，改非采样点不重建、改采样点重建
  const pts = Array.from({ length: 2000 }, (_, i) => [i * 0.05, 8]);
  store.perceivedLanes = { frame_id: 1, boundaries: [{ pts }] };
  store.roadNetwork = { edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }] };
  view.update(store);
  const rebuilds1 = group.userData.vc4.rebuilds;
  ok('LaneDiag 探针线计数', group.userData.vc4.lineCount > 0);
  const sampledIdx = new Set(boundedIndices(2000, 512));
  const nonSampled = pts.findIndex((_, i) => !sampledIdx.has(i) && i > 10);
  pts[nonSampled] = [pts[nonSampled][0], 99];
  view.update(store);
  eq('非采样点变化不重建(画面不变)', group.userData.vc4.rebuilds, rebuilds1);
  pts[1000] = [pts[1000][0], 6]; // 采样点（均匀铺开必含附近点则改首点更稳）
  pts[0] = [0, 6];
  view.update(store);
  ok('画出点变化触发重建', group.userData.vc4.rebuilds > rebuilds1);
  // 200k 键 lane_data：签名迭代有界，耗时断言
  const bigLaneData = {};
  for (let i = 0; i < 200000; i++) {
    bigLaneData['e' + i] = [{ centerline: [[0, 12], [20, 12]] }];
  }
  store.roadNetwork = {
    edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }],
    lane_data: bigLaneData,
  };
  store.roadHash = 'big';
  const t0 = performance.now();
  view.update(store);
  const elapsed = performance.now() - t0;
  ok(`200k 键签名有界耗时 ${elapsed.toFixed(1)}ms < 400ms`, elapsed < 400);
  eq('格网只画 16 线上限内', group.userData.vc4.latticeKind, 'lane_data');
  ok('总线数有界', group.userData.vc4.lineCount <= 16 + 4);
  view.dispose();
}


/* ── 22. R4 工程：切入零向量/无speed/倒车/parked/kind trim ── */
{
  const scene = new THREE.Scene();
  const view = createEffectView(scene);
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 7 };
  const cutin = () => scene.children[0].userData.vc4.cutin;
  // 零向量不回退 heading×speed 编造横向速度
  store.entities = [{ id: 1, type: 'car', x: 10, y: 5, z: 0, heading: 0.6, speed: 9, vx: 0, vy: 0 }];
  view.update(store, 0);
  eq('切入零向量不回退', cutin(), 0);
  // 无 speed 向量路径不依赖 speed
  store.entities = [{ id: 2, type: 'car', x: 10, y: 5, z: 0, heading: 0, vx: 7, vy: -3 }];
  view.update(store, 16);
  eq('无speed合法向量触发切入', cutin(), 1);
  // speed 腐蚀不压合法向量
  store.entities = [{ id: 3, type: 'car', x: 10, y: 5, z: 0, heading: 0, speed: 'fast', vx: 7, vy: -3 }];
  view.update(store, 32);
  eq('speed腐蚀不压合法向量切入', cutin(), 1);
  store.entities = [{ id: 4, type: 'car', x: 10, y: 5, z: 0, heading: 0, speed: 9999, vx: 7, vy: -3 }];
  view.update(store, 48);
  eq('speed越界不压合法向量切入', cutin(), 1);
  // 倒车切入：无向量 heading×负speed 横向分量足够
  store.entities = [{ id: 5, type: 'car', x: 10, y: 5, z: 0, heading: 0.9, speed: -4 }];
  view.update(store, 64);
  eq('倒车切入触发', cutin(), 1);
  // parked 字符串类型：'false' 不误杀、布尔 true 才排除
  store.entities = [{ id: 6, type: 'car', x: 10, y: 5, z: 0, heading: 0, speed: 7, vx: 7, vy: -3, parked: 'false' }];
  view.update(store, 80);
  eq("parked='false'字符串不误杀", cutin(), 1);
  store.entities = [{ id: 7, type: 'car', x: 10, y: 5, z: 0, heading: 0, speed: 7, vx: 7, vy: -3, parked: true }];
  view.update(store, 96);
  eq('parked=true排除切入', cutin(), 0);
  eq('isParked 只认布尔', isParked({ parked: 'true' }), false);
  // kind trim/小写：' Car ' 可切入、' Ego '/' TL ' 排除
  store.entities = [{ id: 8, type: ' Car ', x: 10, y: 5, z: 0, heading: 0, vx: 7, vy: -3 }];
  view.update(store, 112);
  eq("kind ' Car ' trim判读", cutin(), 1);
  store.entities = [{ id: 9, type: ' Ego ', x: 10, y: 5, z: 0, heading: 0, vx: 7, vy: -3 }];
  view.update(store, 128);
  eq("kind ' Ego ' 排除", cutin(), 0);
  ok('切入探针帧绑定', scene.children[0].userData.vc4.freshness === 'live');
  view.dispose();

  eq('entityKindOf trim小写', entityKindOf({ type: ' Truck ' }), 'truck');
  eq('entityKindOf UNKNOWN回退kind', entityKindOf({ type: ' UNKNOWN ', kind: ' Car ' }), 'car');
  eq('dimensionDomainOf trim', dimensionDomainOf(' Car ')[0] <= 6, true);
}

/* ── 23. R4 标签：侧滑连续/speed腐蚀/z域/屏幕避让/次级降档 ── */
{
  // 侧滑符号连续：along 过零时速度连续收敛不跳满幅
  const s1 = labelSpeedOf({ heading: 0, vx: 0.1, vy: 5 });
  const s2 = labelSpeedOf({ heading: 0, vx: -0.1, vy: 5 });
  const s0 = labelSpeedOf({ heading: 0, vx: 0, vy: 5 });
  ok('侧滑符号连续过零', Math.abs(s1) < 0.5 && Math.abs(s2) < 0.5
    && s1 > 0 && s2 < 0 && s0 === 0);
  eq('纯倒车仍满幅负号', labelSpeedOf({ heading: 0, vx: -3, vy: 0 }), -3);
  eq('speed腐蚀让位合法向量', labelSpeedOf({ speed: 9999, heading: 0, vx: 3, vy: 0 }), 3);
  eq('speed数字串让位合法向量', labelSpeedOf({ speed: '9', heading: 0, vx: 3, vy: 0 }), 3);
  // z 域校验
  const zSel = selectLabels([
    { id: 1, type: 'car', x: 15, y: 0, z: 9999, speed: 7 },
    { id: 2, type: 'car', x: 18, y: 4, z: 1.2, speed: 7 },
  ], { x: 0, y: 0, z: 0 });
  eq('标签z腐蚀置null走路高', zSel.find((c) => c.ent.id === 1).z, null);
  eq('标签z合法保留', zSel.find((c) => c.ent.id === 2).z, 1.2);
  // 屏幕空间避让：同方位角排队三车（世界距远、投影重叠）
  const queue = selectLabels([
    { id: 1, type: 'car', x: 16, y: 0, speed: 7 },
    { id: 2, type: 'car', x: 26, y: 0.2, speed: 7 },
    { id: 3, type: 'car', x: 38, y: 0.3, speed: 7, ai_state: 'cruise_long_state' },
  ], { x: 0, y: 0, z: 0 });
  ok('同方位排队标签不糊团(丢弃或错开)',
    queue.length < 3 || queue.some((c) => c.yLift > 0
      || Math.abs(c.xOffset) + Math.abs(c.yOffset) > 0.5));
  const far38 = queue.find((c) => c.ent.id === 3);
  if (far38) eq('R5 38m次级全文不截断', far38.secondary, 'cruise_long_state');
  // 36-40m 次级可读档位
  const mid = selectLabels([
    { id: 1, type: 'car', x: 37, y: -3.5, speed: 7, ai_state: 'cruise' },
    { id: 2, type: 'car', x: 39, y: 3.5, speed: 7, ai_state: 'follow' },
  ], { x: 0, y: 0, z: 0 });
  ok('36-40m全量档次级保留', mid.length === 2
    && mid.every((c) => c.tier === 'full' && c.secondary.length > 0
      && c.scaleFactor >= 2.2));
}

/* ── 24. R4 stale 同生共死降级标记 + 可读下限 + 预测归属 ── */
{
  globalThis.document = {
    body: { dataset: {} },
    documentElement: { clientWidth: 900 },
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
  const store = createSceneStore();
  store.freshness = 'stale';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 0, height: 1.5, length: 4.6, width: 2 };
  store.entities = [{ id: 1, type: 'car', x: 30, y: 0, z: 0, heading: 0, speed: 7, height: 1.5 }];
  store.perceived = [];
  view.update(store);
  const foot = group.children.find((c) => c.name === 'vc4-ego-degraded-footprint');
  ok('stale ego降级锚点板可见(同生共死)', !!foot && foot.visible
    && foot.geometry.drawRange.count > 30
    && group.userData.egoAnchor && group.userData.egoAnchor.plate
    && group.userData.egoAnchor.arrow
    && group.userData.egoAnchor.length === 4.6);
  eq('stale探针egoDegradedMarker', group.userData.egoDegradedMarker, true);
  eq('标签探针帧绑定freshness', group.userData.freshness, 'stale');
  const egoSprite = group.children.find(
    (c) => c.isSprite && c.userData.vc4 && c.userData.vc4.key === 'ego');
  ok('900小窗ego尺度不放大压轨迹', egoSprite.scale.x <= 2.3);
  store.freshness = 'live';
  view.update(store);
  eq('live足迹标记隐藏', foot.visible, false);
  view.dispose();
  delete globalThis.document;

  // stale 框/轨迹可读下限
  const pscene = new THREE.Scene();
  const pview = createPerceptionView(pscene);
  const pstore = percStore('stale');
  pview.update(pstore, 0);
  const brackets = pscene.children.find((o) => o.name === 'vc4-perception-brackets');
  ok('stale角标可读下限', brackets.userData.boxOpacity >= 0.66);
  ok('stale线框可读下限', brackets.userData.wireOpacity >= 0.60);
  eq('感知探针帧绑定', brackets.userData.freshness, 'stale');
  let pred = null;
  pscene.traverse((o) => { if (o.name === 'vc4-predictions') pred = o; });
  ok('预测归属探针', Array.isArray(pred.userData.targets));
  pview.dispose();

  const tscene = new THREE.Scene();
  const tview = createTrajectoryView(tscene);
  const tstore = createSceneStore();
  tstore.freshness = 'stale';
  tstore.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 7 };
  tstore.trajectoryPath = [[2, 0, 7], [16, 0, 7], [32, 0.2, 7], [48, 0.4, 7]];
  tview.update(tstore);
  const traj = tscene.children.find((o) => o.name === 'vc4-trajectory');
  ok('stale轨迹可读下限', traj.userData.vc4.ribbonAlphaStart >= 0.66
    && traj.userData.vc4.ribbonAlphaEnd >= 0.34);
  eq('轨迹探针帧绑定', traj.userData.vc4.freshness, 'stale');
  tview.dispose();
}

/* ── 25. R4 LaneDiag 分区签名 + 继承键有界 ── */
{
  const scene = new THREE.Scene();
  const view = createLaneDiagView(scene);
  view.setVisible(true);
  const group = scene.children[0];
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 10, y: 10, heading: 0 };
  store.planningDebug = { ref_x: [0, 20], ref_y: [10, 10], lane_width: 3.5, n_lanes: 2 };
  store.laneMatch = { x: 10, y: 10, lane_id: 1, offset: 0 };
  // 同一条几何线先放格网、再挪到感知边界：分区不同必重建
  store.roadNetwork = {
    edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }],
    lane_data: { e1: [{ centerline: [[0, 8], [20, 8]] }] },
  };
  store.perceivedLanes = { frame_id: 1, boundaries: [] };
  view.update(store);
  const r1 = group.userData.vc4.rebuilds;
  store.roadNetwork = { edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }] };
  store.perceivedLanes = { frame_id: 1, boundaries: [{ pts: [[0, 8], [20, 8]] }] };
  view.update(store);
  ok('线跨分区移动触发重建(分区标记)', group.userData.vc4.rebuilds > r1);
  // 继承键有界：原型挂大量可枚举键不拖垮枚举
  const proto = {};
  for (let i = 0; i < 50000; i++) proto['p' + i] = [{ centerline: [[0, 12], [20, 12]] }];
  const laneData = Object.create(proto);
  laneData.own = [{ centerline: [[0, 9], [20, 9]] }];
  store.roadNetwork = {
    edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }],
    lane_data: laneData,
  };
  const t0 = performance.now();
  view.update(store);
  const elapsed = performance.now() - t0;
  ok(`继承键枚举有界耗时 ${elapsed.toFixed(1)}ms < 200ms`, elapsed < 200);
  view.dispose();
}

/* ── 26. R4 满载成本 ── */
{
  const many = [];
  for (let i = 0; i < 512; i++) {
    many.push({ id: i, type: i % 7 === 0 ? 'pedestrian' : 'car',
      x: 5 + (i % 60), y: (i % 13) - 6, z: 0, heading: 0,
      speed: 7, vx: 7, vy: 0, confidence: 0.9 });
  }
  // 判据不变（满载 <8ms/次）；量法改预热+5 轮中位数：
  // 本地稳态约 0.5ms/次，CI 单轮均值曾被调度抢占污染到
  // 8.54ms（run 50608326233），单轮均值量的是抢占不是
  // 成本。中位数仍要求过半轮次真达标，不放宽阈值/负载。
  for (let k = 0; k < 3; k++) selectLabels(many, { x: 0, y: 0, z: 0 });
  const rounds = [];
  for (let r = 0; r < 5; r++) {
    const t0 = performance.now();
    for (let k = 0; k < 20; k++) selectLabels(many, { x: 0, y: 0, z: 0 });
    rounds.push((performance.now() - t0) / 20);
  }
  rounds.sort((a, b) => a - b);
  const perCall = rounds[2];
  ok(`满载selectLabels 中位${perCall.toFixed(2)}ms/次 < 8ms`
    + `（轮次${rounds.map((v) => v.toFixed(2)).join('/')}）`, perCall < 8);
}


/* ── 27. R5 frameId 真值绑定 ── */
{
  eq('frameIdOf 生产字段优先', frameIdOf({ frameId: 123456, t_us: 999 }), 123456);
  eq('frameIdOf 无真帧 null 不编造', frameIdOf({}), null);
  eq('frameIdOf 腐蚀值 null(R6收紧)', frameIdOf({ frameId: NaN, t_us: 'x ' }), null);
  eq('frameIdFromFrame scene.t_us', frameIdFromFrame({ t_us: 606849703671 }, null), 606849703671);
  eq('frameIdFromFrame 无标识 null', frameIdFromFrame({}, { metrics: {} }), null);
  const store = createSceneStore();
  eq('store.frameId 默认 null', store.frameId, null);
  store.frameId = 42;
  eq('frameBindingOf 同值', frameBindingOf(store, { state: 'stale' }).frameId, 42);
  store.reset();
  eq('reset 清 frameId', store.frameId, null);
}

/* ── 28. R5 labelSpeed 腐蚀回 null / 次级不截断 ── */
{
  eq('speed 9999 无向量回 null 不钳 80', labelSpeedOf({ speed: 9999 }), null);
  eq('speed -9999 无向量回 null', labelSpeedOf({ speed: -9999 }), null);
  eq('speed 腐蚀有合法向量让位向量',
    labelSpeedOf({ speed: 9999, vx: 7, vy: 0, heading: 0 }), 7);
  const longState = 'pedestrian_crossing_ahead';
  eq('次级全文不截断(远距)', labelSecondary({ ai_state: longState }, 'full', 45), longState);
  eq('次级全文不截断(近距)', labelSecondary({ ai_state: longState }, 'full', 10), longState);
}

/* ── 29. R5 标签 z 参考校验 ── */
{
  const egoBadZ = { x: 0, y: 0, z: 9999 };
  const sel = selectLabels([
    { id: 1, type: 'car', x: 20, y: 0, z: 5, speed: 7 },
    { id: 2, type: 'car', x: 25, y: 4, z: 9999, speed: 7 },
    { id: 3, type: 'car', x: 30, y: -4, z: -9999, speed: 7 },
  ], egoBadZ);
  const byId = Object.fromEntries(sel.map((e) => [e.ent.id, e]));
  eq('ego z 腐蚀时合法 NPC z 保留', byId[1].z, 5);
  eq('NPC z 9999 置 null 走路高', byId[2].z, null);
  eq('NPC z -9999 置 null', byId[3].z, null);
}

/* ── 30. R5 密帧避让 + 次级不截断 ── */
{
  const ego = { x: 0, y: 0, z: 0 };
  const dense = [];
  for (let i = 0; i < 8; i++) {
    dense.push({ id: i + 1, type: 'car', x: 16 + i * 3.2, y: 0, z: 0,
      heading: 0, speed: 7, vx: 7, vy: 0, ai_state: 'lane_keep_cruise' });
  }
  const sel = selectLabels(dense, ego);
  // R7 口径：密帧不堆满屏糊板，保留可读张数、低优先丢弃
  // （感知框还在）；无航向软避让同样不全员中心叠放。
  ok(`密帧同车道排队保留可读张数 (${sel.length})`,
    sel.length >= 4 && sel.length < 8);
  ok('密帧保留全量档次级全文', sel.filter((e) => e.tier === 'full')
    .every((e) => e.secondary === 'lane_keep_cruise'));
  const tiers = new Set(sel.map((e) => `${e.sideTier}/${e.liftTier}`));
  ok(`密帧避让档位分散 (${[...tiers].join(' ')})`, tiers.size >= 3);
  ok('密帧重叠分有界', sel.every((e) => e.overlapScore < 1.4));
}

/* ── 31. R5 LaneDiag 前键无效不漏线 ── */
{
  const scene = new THREE.Scene();
  const view = createLaneDiagView(scene);
  view.setVisible(true);
  const group = scene.children[0];
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 10, y: 10, heading: 0 };
  const laneData = {};
  for (let i = 0; i < 40; i++) laneData['bad' + i] = 'not-lanes';
  laneData.good = [{ centerline: [[0, 8], [20, 8]] }];
  store.roadNetwork = {
    edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }],
    lane_data: laneData,
  };
  store.perceivedLanes = { frame_id: 1, boundaries: [] };
  view.update(store);
  eq('前40键无效仍采到有效格网线', group.userData.vc4.latticeKind, 'lane_data');
  view.dispose();
}


/* ── 32. R6 validFrameId 收紧 + ego z 参考收窄 ── */
{
  eq('validFrameId t_us 整数', validFrameId(610394030109), 610394030109);
  eq('validFrameId 0 合法(seq)', validFrameId(0), 0);
  eq('validFrameId 纯数字串归一', validFrameId('123456'), 123456);
  eq('validFrameId 负数拒绝', validFrameId(-1), null);
  eq('validFrameId 小数拒绝', validFrameId(1.5), null);
  eq('validFrameId 超安全整数拒绝', validFrameId(1e30), null);
  eq('validFrameId 任意字符串拒绝', validFrameId('x'), null);
  eq('validFrameId 科学计数串拒绝', validFrameId('1e6'), null);
  eq('validFrameId 带空格串拒绝', validFrameId(' 123 '), null);
  eq('validFrameId 布尔拒绝', validFrameId(true), null);
  eq('frameIdOf 腐蚀 frameId 回退合法 t_us',
    frameIdOf({ frameId: 'bogus', t_us: 999 }), 999);

  eq('referenceZOf 域内', referenceZOf(25), 25);
  eq('referenceZOf 250 腐蚀参考拒绝', referenceZOf(250), null);
  eq('referenceZOf -9999 拒绝', referenceZOf(-9999), null);
  eq('referenceZOf 数字串拒绝', referenceZOf('5'), null);
  // ego z=250 腐蚀簇：NPC z=245 不再被同簇参考放行
  const cluster = selectLabels([
    { id: 1, type: 'car', x: 20, y: 0, z: 245, speed: 7 },
    { id: 2, type: 'car', x: 25, y: 4, z: 5, speed: 7 },
  ], { x: 0, y: 0, z: 250 });
  const cById = Object.fromEntries(cluster.map((e) => [e.ent.id, e]));
  eq('腐蚀簇 NPC z 置 null', cById[1].z, null);
  eq('腐蚀参考下合法 NPC z 保留', cById[2].z, 5);
  // 高差收窄 12->8：ego 0 / NPC z=10 置 null，z=7 保留
  const diff = selectLabels([
    { id: 1, type: 'car', x: 20, y: 0, z: 10, speed: 7 },
    { id: 2, type: 'car', x: 25, y: 4, z: 7, speed: 7 },
  ], { x: 0, y: 0, z: 0 });
  const dById = Object.fromEntries(diff.map((e) => [e.ent.id, e]));
  eq('高差10m>8 置 null', dById[1].z, null);
  eq('高差7m 保留', dById[2].z, 7);
}

/* ── 33. R6 密帧降档 + 横移视口钳制 ── */
{
  const ego = { x: 0, y: 0, z: 0, heading: 0 };
  const dense = [];
  for (let i = 0; i < 8; i++) {
    dense.push({ id: i + 1, type: 'car', x: 16 + i * 3.2, y: 0, z: 0,
      heading: 0, speed: 7, vx: 7, vy: 0, ai_state: 'lane_keep_cruise' });
  }
  dense.push({ id: 9, type: 'pedestrian', x: 22, y: -5.25, z: 0,
    heading: 1.57, speed: 1.4, vx: 0, vy: 1.4,
    ai_state: 'pedestrian_crossing_ahead' });
  const sel = selectLabels(dense, ego);
  const full = sel.filter((e) => e.tier === 'full');
  ok(`密帧全量档 <=5 含弱势者 (${full.length})`, full.length <= 5);
  ok('密帧弱势者不降档', sel.find((e) => e.ent.id === 9).tier === 'full');
  ok('密帧最近车不降档', sel.find((e) => e.ent.id === 1).tier === 'full');
  // R7：低优先降紧凑或直接丢弃，不再远车全量堆叠
  ok('密帧低优先降档明示', sel.some((e) => e.downgraded
    && e.tier === 'compact' && e.secondary === ''));
  ok('密帧远低优先丢弃不糊团', sel.length <= 6
    && sel.every((e) => e.dist <= 26));
  ok('降档速度板面不放大减叠', sel.filter((e) => e.downgraded)
    .every((e) => e.scaleFactor > 0.8));

  // 视口钳制：贴左边缘目标（方位角约 33°）+ 同方位排队
  // 拥挤，横移不许把标签推出 0.60rad 限外被屏幕裁切。
  const edge = [];
  for (let i = 0; i < 5; i++) {
    const d = 18 + i * 4;
    edge.push({ id: i + 1, type: 'car',
      x: d * Math.cos(0.58), y: d * Math.sin(0.58), z: 0,
      heading: 0, speed: 7, vx: 7, vy: 0, ai_state: 'cruise' });
  }
  const esel = selectLabels(edge, ego);
  ok(`贴边标签方位角钳制内 (${esel.map((e) => e.azimuthRad?.toFixed(2)).join(',')})`,
    esel.length > 0 && esel.every((e) => e.azimuthRad === null
      || Math.abs(e.azimuthRad) <= 0.62));
  // R7 矩形口径：板缘不许出保守视口 0.62rad（横移方向
  // 本身不作断言，图面不裁切为准）
  ok('贴边板缘不出视口', esel.every((e) => !e.rect
    || Math.abs(e.rect.az) + e.rect.halfW <= 0.62));
  // 视口外剔除：正后方/侧后方标签不占限量，前方保留
  const behind = selectLabels([
    { id: 1, type: 'car', x: 20, y: 0, z: 0, heading: 0, speed: 7, ai_state: 'cruise' },
    { id: 2, type: 'car', x: -18, y: 2, z: 0, heading: 0, speed: 7, ai_state: 'cruise' },
    { id: 3, type: 'car', x: -5, y: 20, z: 0, heading: 0, speed: 7, ai_state: 'cruise' },
  ], ego);
  eq('视口外标签剔除只留前方', behind.length, 1);
  eq('前方标签保留', behind[0].ent.id, 1);
  // 无 heading（BEV 口径）不剔除
  const bev = selectLabels([
    { id: 2, type: 'car', x: -18, y: 2, z: 0, heading: 0, speed: 7, ai_state: 'cruise' },
  ], { x: 0, y: 0, z: 0 });
  eq('无航向不剔除(BEV)', bev.length, 1);
}

/* ── 34. R6 LaneDiag 聚合预算 + 511 键仍采 ── */
{
  const scene = new THREE.Scene();
  const view = createLaneDiagView(scene);
  view.setVisible(true);
  const group = scene.children[0];
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 10, y: 10, heading: 0 };
  store.planningDebug = { ref_x: [0, 20], ref_y: [10, 10], lane_width: 3.5, n_lanes: 2 };
  store.laneMatch = { x: 10, y: 10, lane_id: 1, offset: 0 };
  store.perceivedLanes = { frame_id: 1, boundaries: [] };

  // 511 个廉价无效键 + 第 512 键有效：仍采到（预算按成本扣）
  const laneData = {};
  for (let i = 0; i < 511; i++) laneData['bad' + i] = 'not-lanes';
  laneData.good = [{ centerline: [[0, 8], [20, 8]] }];
  store.roadNetwork = {
    edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }],
    lane_data: laneData,
  };
  view.update(store);
  eq('511无效键后有效线仍采', group.userData.vc4.latticeKind, 'lane_data');
  eq('511键扫描未截断', group.userData.vc4.scanTruncated, false);

  // 对抗：512 键 × 64 车道 × 512 无效点（全无效永不填满）
  const badPts = Array.from({ length: 512 }, () => [null, null]);
  const adv = {};
  for (let k = 0; k < 512; k++) {
    adv['k' + k] = Array.from({ length: 64 },
      () => ({ centerline: badPts }));
  }
  store.roadNetwork = {
    edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }],
    lane_data: adv,
  };
  store.perceivedLanes = { frame_id: 2, boundaries: Array.from(
    { length: 64 }, () => ({ pts: badPts })) };
  const t0 = performance.now();
  view.update(store);
  const elapsed = performance.now() - t0;
  ok(`对抗聚合扫描耗时 ${elapsed.toFixed(1)}ms < 200ms`, elapsed < 200);
  ok(`聚合预算封顶 scanUsed=${group.userData.vc4.scanUsed}<=${group.userData.vc4.scanBudget}`,
    group.userData.vc4.scanUsed <= group.userData.vc4.scanBudget);
  eq('对抗扫描截断明示', group.userData.vc4.scanTruncated, true);
  view.dispose();
}

/* ── 35. R6 预测归属 perceived + stale 丝带可分 ── */
{
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  const store = createSceneStore();
  store.freshness = 'stale';
  store.frameId = 610394030109;
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 7 };
  store.entities = [{ id: 1, type: 'car', x: 30, y: 3.5, z: 0,
    heading: 0, speed: 7, length: 4.6, width: 2, height: 1.5 }];
  // object_id=298 只存在于 perceived（真链 live 口径）
  store.perceived = [{ id: 298, type: 'car', kind: 'car', x: 24, y: 0,
    z: 0, heading: 0, speed: 7, length: 4.6, width: 2, height: 1.5,
    confidence: 0.9 }];
  store.predictions = [{ object_id: 298, wx: 24, wy: 0, branches: [
    { mode: 'lane_keep', probability: 0.6,
      points: [[26, 0], [38, 0], [52, 0]] },
    { mode: 'cut_in_left', probability: 0.3,
      points: [[26, 0], [38, 1.9], [52, 3.5]] },
    { mode: 'yield_decel', probability: 0.15,
      points: [[26, 0], [36, -1.4], [48, -3.5]] },
  ] }];
  view.update(store, 0);
  let pred = null;
  scene.traverse((o) => { if (o.name === 'vc4-predictions') pred = o; });
  const targets = pred.userData.targets;
  ok(`预测三模态齐 (${targets.length})`, targets.length === 3);
  ok('预测归属 matchedId 非 null', targets.every((t) => t.matchedId === 298));
  ok('预测归属来源 perceived', targets.every((t) => t.matchedSource === 'perceived'));
  ok('预测根部锚定距非 null 有界', targets.every((t) => t.rootDistM !== null
    && t.rootDistM < 6));
  ok('stale 丝带饱和下限(R7不双重去饱和)', targets.every((t) => t.saturationUsed >= 0.82));
  ok('stale 主模态 alpha 下限', targets.find((t) => t.primary).alphaStart >= 0.72);
  ok('丝带宽度 1920 存在感', targets.find((t) => t.primary).widthStart >= 0.9);
  const colorDist = (a, b) => Math.hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
  ok('stale 模态色可分(绿/品红/紫)',
    colorDist(targets[0].colorRgb, targets[1].colorRgb) > 0.35
    && colorDist(targets[0].colorRgb, targets[2].colorRgb) > 0.35
    && colorDist(targets[1].colorRgb, targets[2].colorRgb) > 0.35);
  view.dispose();
}

/* ── 36. R6 validate 失败清 frameId + frameSpeed 域 ── */
{
  const { createSceneDirector } = await import(
    '../tools/flowboard/js/vis/director/SceneDirector.js');
  const scene = new THREE.Scene();
  const director = createSceneDirector(scene);
  const store = director.getStore();
  director.update({ metrics: { scene: {
    t_us: 610394030109,
    ego: { x: 0, y: 0, z: 0, heading: 0, speed: 9999 },
    entities: [{ id: 1, type: 'car', x: 20, y: 0, z: 0, heading: 0,
      speed: 'fast', vx: 7, vy: 0 }],
    road_network: { edges: [{ id: 0, lanes: 2, lane_width: 3.5,
      nodes: [[-10, 0, 0], [90, 0, 0]] }] },
  } } });
  eq('有效帧 frameId 生产写入', store.frameId, 610394030109);
  eq('ego frameSpeed 腐蚀回 null', store.ego.frameSpeed, null);
  ok('entity frameSpeed 腐蚀让位向量域内',
    store.entities.length === 0
    || store.entities[0].frameSpeed === null
    || Math.abs(store.entities[0].frameSpeed) <= 80);
  director.update(null);
  eq('validate 失败清 frameId', store.frameId, null);
  director.update({ metrics: { scene: 'corrupt' } });
  eq('validate 失败 frameId 保持 null', store.frameId, null);
  director.dispose();
}



/* ── 37. R7 密帧矩形零重叠 + 预测横档 + LaneDiag P2 ── */
{
  // 密帧图面闭环：尾随相机矩形模型两两交叠面积 = 0，
  // 保留全量 3 张（ped+car1+car2）次级全文，低优先降档/丢弃。
  const ego = { x: 0, y: 0, z: 0, heading: 0 };
  const dense = [];
  for (let i = 0; i < 8; i++) {
    dense.push({ id: i + 1, type: 'car', x: 16 + i * 3.2, y: 0, z: 0,
      heading: 0, speed: 7, vx: 7, vy: 0, ai_state: 'lane_keep_cruise' });
  }
  dense.push({ id: 9, type: 'pedestrian', x: 22, y: -5.25, z: 0,
    heading: 1.57, speed: 1.4, vx: 0, vy: 1.4,
    ai_state: 'pedestrian_crossing_ahead' });
  const sel = selectLabels(dense, ego);
  let maxOverlap = 0;
  for (let i = 0; i < sel.length; i++) {
    for (let j = i + 1; j < sel.length; j++) {
      maxOverlap = Math.max(maxOverlap,
        labelRectOverlapArea(sel[i].rect, sel[j].rect));
    }
  }
  eq('R7密帧板面矩形两两交叠面积=0', maxOverlap, 0);
  ok('R7密帧矩形齐全', sel.every((e) => e.rect && e.overlapArea === 0));
  const full = sel.filter((e) => e.tier === 'full');
  eq('R7密帧保留全量3张', full.length, 3);
  ok('R7全量次级全文', full.every((e) => e.secondary.length >= 15));
  ok('R7行人板不被压且全量', sel.find((e) => e.ent.id === 9).tier === 'full');
  // 板宽随次级长度撑开守字号：长次级板更宽、板高同档
  const longBoard = labelBoardOf('full', 'pedestrian_crossing_ahead', 22);
  const shortBoard = labelBoardOf('full', 'cruise', 22);
  ok('R7长次级板更宽守字号', longBoard.boardW > shortBoard.boardW * 1.2
    && Math.abs(longBoard.boardH - shortBoard.boardH) < 1e-9);
  // 900 小窗补偿计入矩形模型仍零重叠
  const selSmall = selectLabels(dense,
    { ...ego, labelViewportScale: 1.18 });
  let maxOverlapSmall = 0;
  for (let i = 0; i < selSmall.length; i++) {
    for (let j = i + 1; j < selSmall.length; j++) {
      maxOverlapSmall = Math.max(maxOverlapSmall,
        labelRectOverlapArea(selSmall[i].rect, selSmall[j].rect));
    }
  }
  eq('R7小窗密帧矩形交叠=0', maxOverlapSmall, 0);

  // 预测门架横档/末端 alpha/描边探针
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  const store = createSceneStore();
  store.freshness = 'stale';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 7 };
  store.entities = [{ id: 1, type: 'car', x: 20, y: 0, z: 0,
    heading: 0, speed: 7, length: 4.6, width: 2, height: 1.5 }];
  store.perceived = [];
  store.predictions = [{ object_id: 1, wx: 20, wy: 0, branches: [
    { mode: 'lane_keep', probability: 0.6, points: [[22, 0], [34, 0], [48, 0]] },
    { mode: 'cut_in_left', probability: 0.3, points: [[22, 0], [34, 1.9], [48, 3.5]] },
    { mode: 'yield_decel', probability: 0.15, points: [[22, 0], [32, -1.4], [44, -3.5]] },
  ] }];
  view.update(store, 0);
  let pred = null;
  scene.traverse((o) => { if (o.name === 'vc4-predictions') pred = o; });
  const targets = pred.userData.targets;
  ok('R7预测三模态横档齐', targets.length === 3
    && targets.every((t) => t.rungs >= 3));
  ok('R7预测末端alpha不沉没', targets.every((t) => t.alphaEnd >= 0.36));
  ok('R7预测描边带', targets.every((t) => t.outlineWidth > 0));
  eq('R7预测形态 solid/chevron/banded',
    targets.map((t) => t.form).join('/'), 'solid/chevron/banded');
  view.dispose();
}
{
  // LaneDiag 队头阻塞：贵候选被拒后廉价有效线仍采到，
  // 聚合预算封顶与截断明示不回归。
  const scene = new THREE.Scene();
  const view = createLaneDiagView(scene);
  view.setVisible(true);
  const group = scene.children[0];
  const store = createSceneStore();
  store.freshness = 'live';
  store.ego = { x: 10, y: 10, heading: 0 };
  store.planningDebug = { ref_x: [0, 20], ref_y: [10, 10],
    lane_width: 3.5, n_lanes: 2 };
  store.laneMatch = { x: 10, y: 10, lane_id: 1, offset: 0 };
  const badPts = Array.from({ length: 512 }, () => [null, null]);
  // 格网贵无效线先吃掉大半聚合预算（剩约 441），边界
  // 第一候选成本 513 被拒，其后廉价有效边界必须仍被
  // 采到（旧 break 队头阻塞采不到，工程席 R6 实证）。
  store.roadNetwork = {
    edges: [{ nodes: [[0, 10], [20, 10]], lanes: 2, lane_width: 3.5 }],
    lane_data: {
      bad: Array.from({ length: 63 }, () => ({ centerline: badPts })),
      good: [{ centerline: [[0, 8], [20, 8]] }],
    },
  };
  store.perceivedLanes = { frame_id: 7, boundaries: [
    { pts: badPts }, { pts: [[0, 6], [20, 6]] }] };
  view.update(store);
  eq('R7拒贵后廉价边界仍采', group.userData.vc4.boundaryCount, 1);
  eq('R7截断明示不回归', group.userData.vc4.scanTruncated, true);
  ok('R7聚合预算封顶', group.userData.vc4.scanUsed
    <= group.userData.vc4.scanBudget);
  // 探针计数 stale 置空：关闭/null store 不停旧值
  ok('R7可见探针计数在', group.userData.vc4.lineCount > 0
    && group.userData.vc4.scanUsed !== null);
  view.setVisible(false);
  eq('R7不可见lineCount置空', group.userData.vc4.lineCount, 0);
  eq('R7不可见scanUsed置空', group.userData.vc4.scanUsed, null);
  eq('R7不可见visible明示', group.userData.vc4.visible, false);
  view.setVisible(true);
  view.update(store);
  ok('R7重开重建计数恢复', group.userData.vc4.lineCount > 0);
  view.update(null);
  eq('R7 null store lineCount置空', group.userData.vc4.lineCount, 0);
  eq('R7 null store scanUsed置空', group.userData.vc4.scanUsed, null);
  eq('R7 null store freshness unknown',
    group.userData.vc4.freshness, 'unknown');
  view.dispose();
}


/* ── 38. R8 两席必须改：饱和补偿/近相机门架/矩形真模型/gate dispose ── */
{
  // 饱和补偿分工：stale 有效饱和主 0.78/次 0.68（低于 live 1.0
  // 保留降级），内部过饱和外推补偿画布 0.48；disconnected 更退。
  const staleP = predictionSaturationOf({ state: 'stale', saturation: 0.3 }, true);
  const staleS = predictionSaturationOf({ state: 'stale', saturation: 0.3 }, false);
  ok('R8 stale有效饱和主0.78次0.68且内部过饱和补偿',
    Math.abs(staleP.effective - 0.78) < 1e-9
    && Math.abs(staleS.effective - 0.68) < 1e-9
    && staleP.internal > 1.5 && staleS.internal > 1.3
    && staleP.canvas === 0.48);
  const discP = predictionSaturationOf(
    { state: 'disconnected', saturation: 0.16 }, true);
  ok('R8 disconnected有效饱和更退一档',
    discP.effective < staleP.effective && discP.effective <= 0.55);
  const liveP = predictionSaturationOf({ state: 'live', saturation: 1 }, true);
  ok('R8 live不补偿', liveP.internal === 1 && liveP.effective === 1);
  // 滤镜后色距：内部过饱和色再经画布 saturate(0.48) 模拟，
  // 三模态两两色距仍 >0.35（R7 有效饱和 0.44 时色距被洗没）。
  const modeHex = [[0, 0.784, 0.325], [1, 0.176, 0.471], [0.396, 0.122, 1]];
  const afterFilter = modeHex.map((rgb, i) => desaturateRgb(
    desaturateRgb(rgb, i === 0 ? staleP.internal : staleS.internal), 0.48));
  let minDist = Infinity;
  for (let i = 0; i < 3; i++) for (let j = i + 1; j < 3; j++) {
    const d = Math.hypot(...afterFilter[i].map((v, k) => v - afterFilter[j][k]));
    minDist = Math.min(minDist, d);
  }
  ok(`R8 stale滤镜后三模态色距 ${minDist.toFixed(3)} > 0.35`, minDist > 0.35);
  ok('R8过饱和通道钳制不溢出',
    desaturateRgb([1, 0.176, 0.471], 2.5).every((v) => v >= 0 && v <= 1));

  // 近相机门架收敛系数
  ok('R8近相机gateScale收敛/远距全尺寸',
    gateScaleForCamDist(10) <= 0.35 && gateScaleForCamDist(13) <= 0.35
    && gateScaleForCamDist(28) === 1 && gateScaleForCamDist(60) === 1);

  // 矩形真模型：评审反例 ego 原点航向 0、两车 (2,-10)/(2,-4)。
  // 旧 dist+9 模型零交叠但真实 sprite 复算交叠约 900px² 量级；
  // R8 真相机距模型下放置结果必须模型零交叠且真实投影像素
  // 零交叠（或低优先被丢弃/降档，有据不糊团）。
  const ego = { x: 0, y: 0, z: 0, heading: 0 };
  const nearSide = [
    { id: 1, type: 'car', x: 2, y: -10, z: 0, heading: 0, speed: 7,
      vx: 7, vy: 0, height: 1.5, ai_state: 'lane_keep_cruise' },
    { id: 2, type: 'car', x: 2, y: -4, z: 0, heading: 0, speed: 7,
      vx: 7, vy: 0, height: 1.5, ai_state: 'lane_keep_cruise' },
  ];
  const selNear = selectLabels(nearSide, ego);
  let modelOverlap = 0;
  for (let i = 0; i < selNear.length; i++) {
    for (let j = i + 1; j < selNear.length; j++) {
      modelOverlap = Math.max(modelOverlap,
        labelRectOverlapArea(selNear[i].rect, selNear[j].rect));
    }
  }
  eq('R8近侧反例模型矩形零交叠', modelOverlap, 0);
  // 独立真实投影复算（不复用 rectOf）：相机 ego 后 9m 高 3m、
  // FOV 58°、1920x1080，板面按完整 sprite 尺寸投影。
  const projectRect = (e) => {
    const cx = e.x + e.xOffset; const cy = e.y + e.yOffset;
    const centreH = (e.z ?? 0) + Math.min(e.height ?? 1.5, 6) + 0.72 + e.yLift;
    const fwd = cx + 9; const left = cy;
    const range = Math.hypot(fwd, left);
    const az = Math.atan2(left, fwd);
    const el = Math.atan2(centreH - 3.0, range);
    const halfW = Math.atan((e.boardW * 0.5) / range);
    const halfH = Math.atan((e.boardH * 0.5) / range);
    const pxPerRadX = 960 / Math.tan(0.775); // hfov/2≈44.4°
    const pxPerRadY = 540 / Math.tan(0.506); // vfov/2=29°
    return { x0: (az - halfW) * pxPerRadX, x1: (az + halfW) * pxPerRadX,
      y0: (el - halfH) * pxPerRadY, y1: (el + halfH) * pxPerRadY };
  };
  let pxOverlap = 0;
  const rects = selNear.map(projectRect);
  for (let i = 0; i < rects.length; i++) {
    for (let j = i + 1; j < rects.length; j++) {
      const ox = Math.min(rects[i].x1, rects[j].x1)
        - Math.max(rects[i].x0, rects[j].x0);
      const oy = Math.min(rects[i].y1, rects[j].y1)
        - Math.max(rects[i].y0, rects[j].y0);
      if (ox > 0 && oy > 0) pxOverlap = Math.max(pxOverlap, ox * oy);
    }
  }
  eq('R8近侧反例真实板面像素零交叠', pxOverlap, 0);
  ok('R8近侧反例丢弃/降档有据或双置零交叠',
    selNear.length < 2 || selNear.some((e) => e.downgraded)
    || pxOverlap === 0);

  // 规范密帧 1920/900 零重叠不回归（真实投影复算同口径）
  const dense = [];
  for (let i = 0; i < 8; i++) {
    dense.push({ id: i + 1, type: 'car', x: 16 + i * 3.2, y: 0, z: 0,
      heading: 0, speed: 7, vx: 7, vy: 0, ai_state: 'lane_keep_cruise' });
  }
  dense.push({ id: 9, type: 'pedestrian', x: 22, y: -5.25, z: 0,
    heading: 1.57, speed: 1.4, vx: 0, vy: 1.4,
    ai_state: 'pedestrian_crossing_ahead' });
  for (const [name, egoArg] of [['1920', ego],
    ['900', { ...ego, labelViewportScale: 1.18 }]]) {
    const sel = selectLabels(dense, egoArg);
    const rr = sel.map(projectRect);
    let ov = 0;
    for (let i = 0; i < rr.length; i++) {
      for (let j = i + 1; j < rr.length; j++) {
        const ox = Math.min(rr[i].x1, rr[j].x1) - Math.max(rr[i].x0, rr[j].x0);
        const oy = Math.min(rr[i].y1, rr[j].y1) - Math.max(rr[i].y0, rr[j].y0);
        if (ox > 0 && oy > 0) ov = Math.max(ov, ox * oy);
      }
    }
    eq(`R8密帧${name}真实板面像素零交叠`, ov, 0);
  }

  // height 同钳 6m + centreH 计入 z 相对高差
  const tall = selectLabels([
    { id: 1, type: 'truck', x: 20, y: 0, z: 5, heading: 0, speed: 5,
      vx: 5, vy: 0, height: 9, ai_state: 'cruise' },
  ], ego);
  ok('R8 height钳6m与渲染同口径',
    tall.length === 1 && tall[0].height === 6);
  const expectEl = Math.atan2((5 + 6 + 0.72 + tall[0].yLift) - 3.0, 29);
  ok('R8 centreH计入z相对高差',
    Math.abs(tall[0].rect.el - expectEl) < 0.01);

  // labelViewportScale 内部钳上界（P2）
  const vpSel = selectLabels([
    { id: 1, type: 'car', x: 20, y: 0, z: 0, heading: 0, speed: 7,
      vx: 7, vy: 0, ai_state: 'cruise' },
  ], { ...ego, labelViewportScale: 99 });
  const vpBoardCap = labelBoardOf('full', 'cruise', 20,
    { viewportScale: 1.35 });
  ok('R8 labelViewportScale钳上界1.35',
    vpSel.length === 1 && vpSel[0].boardW <= vpBoardCap.boardW + 1e-9);

  // 预测探针：饱和分工三数、近相机收敛、tip 门架抬高、alphaEnd 真值
  const scene = new THREE.Scene();
  const view = createPerceptionView(scene);
  const store = createSceneStore();
  store.freshness = 'stale';
  store.ego = { x: 0, y: 0, z: 0, heading: 0, speed: 7 };
  store.entities = [{ id: 1, type: 'car', x: 8, y: 0, z: 0,
    heading: 0, speed: 7, length: 4.6, width: 2, height: 1.5 }];
  store.perceived = [];
  store.predictions = [{ object_id: 1, wx: 8, wy: 0, branches: [
    { mode: 'lane_keep', probability: 0.6, points: [[10, 0], [24, 0], [42, 0]] },
    { mode: 'cut_in_left', probability: 0.3, points: [[10, 0], [24, 1.9], [42, 3.5]] },
    { mode: 'yield_decel', probability: 0.15, points: [[10, 0], [22, -1.4], [38, -3.5]] },
  ] }];
  view.update(store, 0);
  let pred = null; let gate = null;
  scene.traverse((o) => {
    if (o.name === 'vc4-predictions') pred = o;
    if (o.name === 'vc4-prediction-gates') gate = o;
  });
  const targets = pred.userData.targets;
  ok('R8探针饱和分工三数齐',
    targets.every((t) => t.canvasSaturation === 0.48
      && t.effectiveSaturation >= 0.68
      && t.saturationUsed > 1.3));
  ok('R8近相机rung收敛系数入探针',
    targets.every((t) => t.nearGateScale < 1 && t.nearGateScale >= 0.3));
  ok('R8 tip门架抬高向前延伸',
    targets.every((t) => t.tipGateHeightM > 2.2
      && t.maxGateHeightM >= t.tipGateHeightM - 0.01));
  ok('R8 alphaEnd为真实末端alpha地板',
    targets.every((t) => t.alphaEnd === t.alphaEndFloor
      && t.alphaEnd >= 0.40));
  // gate dispose 泄漏（工程席）：geometry/material dispose 事件必发
  let gateGeoDisposed = false; let gateMatDisposed = false;
  gate.geometry.addEventListener('dispose', () => { gateGeoDisposed = true; });
  gate.material.addEventListener('dispose', () => { gateMatDisposed = true; });
  view.dispose();
  ok('R8预测叠加不吃雾', gate.material.fog === false
    && pred.material.fog === false);
  ok('R8 gateGeo dispose释放', gateGeoDisposed);
  ok('R8 gateMat dispose释放', gateMatDisposed);
}

/* ── 39. R9 横幅避让 + 纯函数 fail-closed + 画布饱和对账 ── */
{
  // gateScale 距离腐蚀 fail-closed 0.30 保守（R8 旧口径回 1
  // 全尺寸已废：腐蚀距离不许放大近相机门架）。
  ok('R9 gateScale腐蚀距离fail-closed 0.30',
    [null, undefined, NaN, Infinity, -Infinity, '10', true, {}]
      .every((v) => gateScaleForCamDist(v) === 0.30));
  ok('R9 gateScale合法距离不回归',
    gateScaleForCamDist(12) === 0.30 && gateScaleForCamDist(13) <= 0.35 && gateScaleForCamDist(28) === 1
    && gateScaleForCamDist(60) === 1
    && gateScaleForCamDist(20) > 0.30 && gateScaleForCamDist(20) < 1);

  // predictionSaturationOf bogus state / 腐蚀 saturation 不产 NaN
  const bogusCases = [
    { state: 'bogus', saturation: NaN }, { state: 'STALE' },
    { state: 'live' }, { state: 'live', saturation: Infinity },
    { state: 'demo', saturation: '0.8' }, {}, null, undefined,
    { state: '__proto__', saturation: 9 }, { state: 'live', saturation: -3 },
  ];
  ok('R9 predictionSaturationOf bogus不产NaN且有界',
    bogusCases.every((p) => [true, false].every((pri) => {
      const r = predictionSaturationOf(p, pri);
      return [r.internal, r.canvas, r.effective]
        .every((v) => Number.isFinite(v) && v >= 0)
        && r.effective <= 1 && r.canvas > 0 && r.canvas <= 1;
    })));
  const bogus = predictionSaturationOf({ state: 'bogus', saturation: NaN }, true);
  ok('R9 bogus state按unknown补偿口径',
    bogus.canvas === CANVAS_SATURATION.unknown
    && Math.abs(bogus.effective - 0.70) < 1e-9);
  ok('R9 live缺saturation回退呈现默认1不NaN',
    predictionSaturationOf({ state: 'live' }, true).internal === 1);

  // CANVAS_SATURATION 与 style.css 画布滤镜对账（单处数值双处
  // 登记，改 CSS 不同步 JS 时此断言必红）：解析
  // body[data-freshness="X"] #scene3d canvas{filter:saturate(N)}
  const { readFileSync } = await import('node:fs');
  const css = readFileSync(new URL(
    '../tools/flowboard/css/style.css', import.meta.url), 'utf8');
  const cssSat = {};
  for (const m of css.matchAll(
    /body\[data-freshness="(\w+)"\] #scene3d canvas\{filter:saturate\(([\d.]+)\)/g)) {
    cssSat[m[1]] = Number(m[2]);
  }
  ok('R9 CANVAS_SATURATION与style.css对账',
    ['stale', 'disconnected', 'unknown', 'demo'].every(
      (st) => cssSat[st] === CANVAS_SATURATION[st])
    && CANVAS_SATURATION.live === 1 && cssSat.live === undefined);

  // 横幅小窗避让口径进测试：<=1100 横幅 top 必须在两行工具栏
  // （高约 118px）下沿之下，车道诊断组合态 left 避左列面板；
  // 1920 居中口径 top:64 不回归（图面证据见 vc4/r9）。
  const small = css.slice(css.indexOf('@media (max-width:1100px)'));
  const bannerTop = small.match(
    /#scene3d-msg\.freshness-banner\{top:(\d+)px!important/);
  ok('R9小窗横幅top在工具栏下沿之下(>=124px)',
    bannerTop && Number(bannerTop[1]) >= 124);
  ok('R9小窗车道诊断组合态横幅避左列',
    /#scene3d:has\(#lane-diag-hud\.active\) #scene3d-msg\.freshness-banner\{left:332px!important/
      .test(small));
  ok('R9 1920横幅居中且在工具栏下沿之下',
    /#scene3d-msg\.freshness-banner\{top:(7[2-9]|[89]\d|\d{3,})px!important;left:50%/.test(css));
}

done();
