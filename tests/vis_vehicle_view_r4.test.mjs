/**
 * vis_vehicle_view_r4.test.mjs — V-C3 R4 回归（真 THREE）
 * 运行：node --import ./tests/support/three-real-preload.mjs tests/vis_vehicle_view_r4.test.mjs
 * 覆盖 R3 两席必须改：新鲜度畸形 fail-open（body 空串/store
 * 非字符串直调）、env 快照原地 mutate 泄漏负例、换组清
 * lightState/noSignal/hasLastKnown/modelStatus/steer 后冻结
 * 直调立即无信号、徽标自愈重挂/隐藏清文本 aria/步进≥高、
 * 重复 id/未知车型计数披露、stale 环（R5 贴地口径）、fallback 车轮轴向、
 * 夜间刹车点光收敛（distance=0/decay=2 无硬截断）。
 */
import { ok, done } from './test-utils.mjs';

const badges = [];
let bodyFreshness = null;
const _ctx = new Proxy({}, {
  get: (t, k) => (k === 'measureText'
    ? () => ({ width: 10 })
    : () => ({ addColorStop() {} })),
});
function fakeEl(tag) {
  const el = {
    tag, id: '', style: {}, textContent: '', title: 'preset',
    children: [], dataset: {}, disabled: false, removed: false,
    parentElement: null, isConnected: false,
    setAttribute(k, v) { this.dataset[k] = v; },
    removeAttribute(k) { delete this.dataset[k]; },
    appendChild(child) {
      child.parentElement = this;
      child.isConnected = true;
      if (!this.children.includes(child)) this.children.push(child);
      return child;
    },
    addEventListener() {},
    remove() {
      this.removed = true;
      this.isConnected = false;
      if (this.parentElement) {
        const i = this.parentElement.children.indexOf(this);
        if (i >= 0) this.parentElement.children.splice(i, 1);
      }
      this.parentElement = null;
    },
  };
  return el;
}
const container = fakeEl('div');
container.id = 'scene3d';
container.isConnected = true;
const fakeDocument = {
  createElement: (tag) => {
    if (tag === 'canvas') return { width: 0, height: 0, getContext: () => _ctx };
    const el = fakeEl(tag);
    if (tag === 'div') badges.push(el);
    return el;
  },
  getElementById: (id) => (id === 'scene3d' ? container : null),
  querySelector: () => null,
  querySelectorAll: () => [],
  body: {
    appendChild() {}, style: {}, dataset: {},
    getAttribute: (k) => (k === 'data-freshness' ? bodyFreshness : null),
    setAttribute() {},
  },
  addEventListener() {}, hidden: false,
};
globalThis.document = fakeDocument;
globalThis.location = { pathname: '/index.html', search: '' };

const realTHREE = globalThis.THREE;
let loaderMode = 'mixed';
function fakeGltf() {
  const scene = new realTHREE.Group();
  const body = new realTHREE.Mesh(
    new realTHREE.BoxGeometry(4.4, 0.6, 1.8),
    new realTHREE.MeshStandardMaterial({ color: 0x3366aa }));
  body.name = 'body';
  scene.add(body);
  const mkAxle = (name, x, wheels) => {
    const axle = new realTHREE.Group();
    axle.name = name;
    axle.position.set(x, 0.33, 0);
    wheels.forEach(([wn, z]) => {
      const w = new realTHREE.Mesh(
        new realTHREE.CylinderGeometry(0.33, 0.33, 0.24, 12),
        new realTHREE.MeshStandardMaterial({ color: 0x111111 }));
      w.name = wn;
      w.position.set(0, 0, z);
      axle.add(w);
    });
    scene.add(axle);
  };
  mkAxle('axle_front', 1.35, [['wheel_FL', -0.8], ['wheel_FR', 0.8]]);
  mkAxle('axle_rear', -1.35, [['wheel_RL', -0.8], ['wheel_RR', 0.8]]);
  return { scene };
}
class FakeGLTFLoader {
  setMeshoptDecoder() {}
  load(url, onLoad, _onProgress, onError) {
    if (loaderMode === 'succeed') { onLoad(fakeGltf()); return; }
    if (url.includes('truck')) { onError(new Error('truck 404')); return; }
    if (url.includes('suv')) { throw new Error('suv sync boom'); }
    if (url.includes('su7/sm_car')) { onLoad({ scene: null }); return; }
    onLoad(fakeGltf());
  }
}
globalThis.window = {
  THREE: { ...realTHREE, GLTFLoader: FakeGLTFLoader, MeshoptDecoder: {} },
  document: fakeDocument,
  location: globalThis.location,
};

const { createVehicleView, BADGE_SLOT_STEP_PX } =
  await import('../tools/flowboard/js/vis/view/VehicleView.js');
const models = await import('../tools/flowboard/js/models.js');
const renderer = { domElement: { parentElement: container } };
const egoLive = {
  x: 0, y: 0, z: 0, heading: 0, speed: 5, steer: 0.1,
  lights: 0x10, brake: 0, pitch: 0, roll: 0,
};
const badgeOf = (vv) => badges.find((b) => b.id === vv.getProbe().badgeId);

// ── 硬伤: body 畸形 + store live 不回落（update 全链）──
const vvMal = createVehicleView(new realTHREE.Scene(), renderer);
vvMal.update({ ego: egoLive, entities: [], freshness: 'live', env: {} }, 0);
const posLive = vvMal.getProbe().vehicles.ego.position;
bodyFreshness = '';
vvMal.update({ ego: { ...egoLive, x: 300, lights: 0x1f, brake: 0.95 },
  entities: [], freshness: 'live', env: {} }, 1000);
{
  const p = vvMal.getProbe();
  ok('R4 body 空串畸形 + store live：unknown 冻结不回落',
    p.presentation.freshness === 'unknown' && p.presentation.poseFrozen &&
    JSON.stringify(p.vehicles.ego.position) === JSON.stringify(posLive));
}
bodyFreshness = 'bogus';
vvMal.update({ ego: { ...egoLive, x: 400 }, entities: [],
  freshness: 'live', env: {}, offlineDemo: true }, 2000);
ok('R4 body bogus + showcase demo 声明仍 unknown',
  vvMal.getProbe().presentation.freshness === 'unknown' &&
  JSON.stringify(vvMal.getProbe().vehicles.ego.position) ===
    JSON.stringify(posLive));
bodyFreshness = null;
// store 非字符串直调 updateVehicle 冻结
vvMal.updateVehicle('ego', { ...egoLive, x: 9999, steer: -0.5 },
  'su7', { freshness: 123 });
ok('R4 store 非字符串直调冻结（位姿不消费）',
  JSON.stringify(vvMal.getProbe().vehicles.ego.position) ===
    JSON.stringify(posLive));
const vvMal2 = createVehicleView(new realTHREE.Scene(), renderer);
vvMal2.updateVehicle('ego', { ...egoLive, x: 50, lights: 0x1f, brake: 0.9 },
  'su7', { freshness: '' });
{
  const p = vvMal2.getProbe();
  ok('R4 首帧 store 空串直调立即无信号隐藏',
    p.vehicles.ego.noSignal === true && p.vehicles.ego.visible === false &&
    Object.values(p.vehicles.ego.lightState).every((v) => v === false));
}
vvMal.dispose(); vvMal2.dispose();

// ── env 快照浅拷贝：原地 mutate 不泄漏进冻结最后已知 ──
const vvEnv = createVehicleView(new realTHREE.Scene(), renderer);
const env = { lighting: 'day', weather: 'clear', isNight: false };
vvEnv.update({ ego: { ...egoLive, lights: 0, brake: 0 }, entities: [],
  freshness: 'live', env }, 0);
const envEntry = vvEnv.getVehicleMap().get('ego');
ok('R4 env 快照是副本（非 store.env 引用）',
  envEntry._lastLightEnv !== env &&
  vvEnv.getProbe().vehicles.ego.lightEnv.lighting === 'day' &&
  vvEnv.getProbe().vehicles.ego.lightState.head === false);
env.lighting = 'night'; env.weather = 'fog'; env.isNight = true;
vvEnv.update({ ego: { ...egoLive, x: 500, lights: 0x1f, brake: 0.95 },
  entities: [], freshness: 'stale', env }, 1000);
{
  const p = vvEnv.getProbe();
  ok('R4 env 原地 mutate 不泄漏（冻结仍白天快照/灯灭）',
    p.vehicles.ego.lightEnv.lighting === 'day' &&
    p.vehicles.ego.lightEnv.weather === 'clear' &&
    Object.values(p.vehicles.ego.lightState).every((v) => v === false));
}
vvEnv.dispose();

// ── P2: 重复 id / 未知车型 / ego 混入计数披露 ──
const vvDup = createVehicleView(new realTHREE.Scene(), renderer);
vvDup.update({
  ego: egoLive,
  entities: [
    { id: 'n1', type: 'car', x: 10, y: 0, heading: 0, speed: 0, lights: 0, brake: 0 },
    { id: 'n1', type: 'car', x: 999, y: 0, heading: 0, speed: 0, lights: 0, brake: 0 },
    { id: 'n2', type: 'hovercraft', x: 20, y: 0, heading: 0, speed: 0 },
    { id: 'n3', type: 'boat', x: 30, y: 0, heading: 0, speed: 0 },
    { id: 'ego', type: 'car', x: 888, y: 0, heading: 0, speed: 0 },
    { id: 'tl1', type: 'tl', x: 40, y: 0 },
    { id: 'gate1', type: 'etc_gate', x: 50, y: 0 },
  ],
  freshness: 'live', env: {},
}, 0);
{
  const p = vvDup.getProbe();
  ok('R4 重复 id 保留首个不覆写 + 未知车型不建车 + 计数披露',
    p.vehicles.n1.lastPose.x === 10 && !p.vehicles.n2 && !p.vehicles.n3 &&
    p.dataIssues.duplicateIds === 1 && p.dataIssues.unknownTypes === 2 &&
    p.dataIssues.ignoredEgo === 1 &&
    /实体数据异常 ×4/.test(p.badgeText) && /未知车型 ×2/.test(p.badgeText));
}
vvDup.dispose();

// ── 徽标自愈重挂 / 隐藏清文本 aria / 步进≥高 ──
const vvBadge = createVehicleView(new realTHREE.Scene(), renderer);
const vvBadge2 = createVehicleView(new realTHREE.Scene(), renderer);
vvBadge.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
vvBadge2.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
{
  const badge = badgeOf(vvBadge);
  const title = badge.children.find(
    (c) => c.dataset['data-vehicle-badge-title'] === 'true');
  const detail = badge.children.find(
    (c) => c.dataset['data-vehicle-badge-detail'] === 'true');
  ok('R4 徽标标题/detail 分离（标题 balance 防孤行）',
    !!title && !!detail && /陈旧/.test(title.textContent) &&
    detail.textContent.length > 0 && detail.textContent.length <= 120 &&
    title.style.textWrap === 'balance');
  const bottom1 = parseInt(vvBadge.getProbe().badgeBottom, 10);
  const bottom2 = parseInt(vvBadge2.getProbe().badgeBottom, 10);
  ok('R4 多实例步进 ≥ 徽标最大高（步进=116）',
    BADGE_SLOT_STEP_PX >= 104 &&
    Math.abs(bottom2 - bottom1) === BADGE_SLOT_STEP_PX &&
    vvBadge.getProbe().badgeStep === BADGE_SLOT_STEP_PX);
  // 高徽标（双异常+重试 ~152px）动态步进 ≥ 高，不叠压上方实例
  badge.offsetHeight = 152;
  vvBadge.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 500);
  vvBadge2.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 500);
  ok('R4 高徽标动态步进≥高（152→步进160）',
    parseInt(vvBadge2.getProbe().badgeBottom, 10) -
      parseInt(vvBadge.getProbe().badgeBottom, 10) === 160);
  badge.offsetHeight = 0;
  // 外部移除后自愈重挂
  badge.remove();
  ok('R4 徽标被移除后探针报未连接',
    vvBadge.getProbe().badgeConnected === false);
  vvBadge.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 1000);
  ok('R4 徽标自愈重挂回 3D 容器',
    badge.parentElement === container && badge.isConnected === true &&
    badge.style.display === 'block');
  // 错父级（容器迁移）同样自愈
  const elsewhere = fakeEl('div');
  elsewhere.appendChild(badge);
  vvBadge.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 2000);
  ok('R4 徽标错父级自愈回容器',
    badge.parentElement === container);
  // 隐藏清文本/aria
  vvBadge.update({ ego: null, entities: [], freshness: 'live', env: {} }, 3000);
  ok('R4 隐藏徽标清文本与 aria',
    badge.style.display === 'none' && title.textContent === '' &&
    detail.textContent === '' &&
    badge.dataset['aria-label'] === undefined &&
    badge.dataset['aria-hidden'] === 'true' && badge.title === '' &&
    vvBadge.getProbe().badgeText === '');
}
vvBadge.dispose(); vvBadge2.dispose();

// ── stale 环抬路面之上 + fallback 车轮轴向/滚动轴 ──
const vvRing = createVehicleView(new realTHREE.Scene(), renderer);
vvRing.update({ ego: { ...egoLive, speed: 8 }, entities: [],
  freshness: 'live', env: {} }, 0);
vvRing.update({ ego: { ...egoLive, speed: 8 }, entities: [],
  freshness: 'live', env: {} }, 1000);
{
  const entry = vvRing.getVehicleMap().get('ego');
  const wheel = entry.group.userData.wheels[0];
  const size = new realTHREE.Box3().setFromObject(wheel)
    .getSize(new realTHREE.Vector3());
  ok('R4 fallback 车轮轴向正确（盘面 X-Y：直径>胎宽）+ rollAxis z',
    size.x > 0.55 && size.z < 0.4 && wheel.userData.rollAxis === 'z' &&
    Math.abs(wheel.rotation.z) > 0.01 && wheel.rotation.x === 0);
}
vvRing.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 2000);
{
  const p = vvRing.getProbe();
  // R5 口径变更：环回贴地+深度遮挡（门高环侧面横穿车身），
  // 旧 R4 y≥0.3 断言由 R5 贴地断言取代，见 vis_vehicle_view_r5。
  ok('R5 stale 标记环贴地（y≤0.08）+深度遮挡且可见',
    p.vehicles.ego.markerVisible === true &&
    p.vehicles.ego.markerY <= 0.08 &&
    p.vehicles.ego.markerDepthTest === true);
}
vvRing.dispose();

// ── 换组清状态：同 id 换 type 冻结直调立即无信号 ──
const vvSwap = createVehicleView(new realTHREE.Scene(), renderer);
const npc = { id: 'x1', type: 'car', x: 10, y: 0, heading: 0, speed: 0,
  steer: 0.4, lights: 0x10, brake: 0.5 };
vvSwap.update({ ego: egoLive, entities: [npc], freshness: 'live', env: {} }, 0);
ok('R4 换组前有最后已知（灯亮/steer 非零）',
  vvSwap.getProbe().vehicles.x1.lightState.head === true &&
  vvSwap.getProbe().vehicles.x1.steerAngle === 0.4);
vvSwap.updateVehicle('x1',
  { ...npc, type: 'truck', x: 999, steer: -0.5, lights: 0x1f, brake: 0.95 },
  'truck', { freshness: 'stale' });
{
  const p = vvSwap.getProbe();
  ok('R4 换 type 冻结直调立即无信号（清灯/steer/最后已知）',
    p.vehicles.x1.noSignal === true &&
    p.vehicles.x1.hasLastKnown === false &&
    p.vehicles.x1.steerAngle === 0 &&
    Object.values(p.vehicles.x1.lightState).every((v) => v === false) &&
    p.vehicles.x1.modelStatus === models.getModelState('truck').status &&
    p.vehicles.x1.lastPose.x === 10);
}
vvSwap.dispose();

// ── 换组清状态：fallback→glTF 冻结直调立即无信号 + 夜间刹车光收敛 ──
const vvGltf = createVehicleView(new realTHREE.Scene(), renderer);
vvGltf.update({ ego: { ...egoLive, lights: 0x10, brake: 0.8 },
  entities: [], freshness: 'live',
  env: { lighting: 'night', isNight: true } }, 0);
const fallbackGroup = vvGltf.getVehicleMap().get('ego').group;
ok('R4 glTF 就绪前 ego 为 fallback 且灯亮',
  vvGltf.getProbe().vehicles.ego.isFallback === true &&
  vvGltf.getProbe().vehicles.ego.lightState.brake === true);
await models.initModelCache();
vvGltf.updateVehicle('ego',
  { ...egoLive, x: 999, steer: -0.5, lights: 0x1f, brake: 0.95 },
  'su7', { freshness: 'stale' });
{
  const p = vvGltf.getProbe();
  const entry = vvGltf.getVehicleMap().get('ego');
  ok('R4 fallback→glTF 换组冻结直调立即无信号',
    entry.group !== fallbackGroup &&
    p.vehicles.ego.noSignal === true &&
    p.vehicles.ego.hasLastKnown === false &&
    p.vehicles.ego.steerAngle === 0 &&
    Object.values(p.vehicles.ego.lightState).every((v) => v === false));
}
// 夜间刹车点光：distance=0/decay=2 自然收敛，冻结全关
vvGltf.update({ ego: { ...egoLive, lights: 0x10, brake: 0.8 },
  entities: [], freshness: 'live',
  env: { lighting: 'night', isNight: true } }, 1000);
{
  const rig = vvGltf.getProbe().vehicles.ego.rig;
  ok('R4 夜间刹车点光收敛无硬截断（distance=0/decay=2）',
    rig.brakePointDistance === 0 && rig.brakePointDecay === 2 &&
    rig.brakePointIntensity > 0 && rig.brakeCarpetOpacity <= 0.16 &&
    rig.spotIntensity > 0);
}
vvGltf.update({ ego: { ...egoLive, lights: 0x10, brake: 0.8 },
  entities: [], freshness: 'stale',
  env: { lighting: 'night', isNight: true } }, 2000);
ok('R4 冻结夜间 rig 全关（不假活）',
  vvGltf.getProbe().vehicles.ego.rig.brakePointIntensity === 0 &&
  vvGltf.getProbe().vehicles.ego.rig.spotIntensity === 0);
vvGltf.dispose();

done();
