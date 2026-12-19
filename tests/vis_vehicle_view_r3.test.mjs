/**
 * vis_vehicle_view_r3.test.mjs — V-C3 R3 回归（真 THREE）
 * 运行：node --import ./tests/support/three-real-preload.mjs tests/vis_vehicle_view_r3.test.mjs
 * 覆盖硬伤1 冻结无最后已知无信号负例、硬伤2 body 真相压 store
 * 粘 live、空场幽灵徽标、徽标锚定/槽位回收/重试按钮、entities
 * ego 不覆写、同 id 换 type 重建、removeVehicle 同步徽标、
 * 简化 fallback 按 type 尺寸+升级、stale 去饱和/标记、极端值钳。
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
    setAttribute(k, v) { this.dataset[k] = v; },
    removeAttribute() {},
    appendChild(child) { child.parentElement = this; this.children.push(child); return child; },
    addEventListener() {},
    remove() { this.removed = true; },
  };
  return el;
}
const container = fakeEl('div');
container.id = 'scene3d';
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

const { createVehicleView, MAX_DETAILED_FALLBACK } =
  await import('../tools/flowboard/js/vis/view/VehicleView.js');
const models = await import('../tools/flowboard/js/models.js');
const renderer = { domElement: { parentElement: container } };
const egoLive = {
  x: 0, y: 0, z: 0, heading: 0, speed: 5, steer: 0.1,
  lights: 0x10, brake: 0, pitch: 0, roll: 0,
};

// ── 空场幽灵徽标 ──
const vvEmpty = createVehicleView(new realTHREE.Scene(), renderer);
vvEmpty.update({ ego: null, entities: [], freshness: 'stale', env: {} }, 0);
ok('空场无幽灵徽标（stale 也不编造 ego）',
  !vvEmpty.getProbe().presentation.showBadge &&
  vvEmpty.getProbe().presentation.counts.total === 0 &&
  vvEmpty.getProbe().badgeText === '');
vvEmpty.dispose();

// ── 硬伤1: 冻结无最后已知 → 无信号静态/隐藏，不消费冻结输入 ──
const vvFrozen = createVehicleView(new realTHREE.Scene(), renderer);
vvFrozen.update({
  ego: { ...egoLive, x: 50, lights: 0x01 | 0x10 | 0x80, brake: 0.95, speed: -3, gear: 'R' },
  entities: [{ id: 'n1', type: 'car', x: 10, y: 3, heading: 0, speed: -2,
    lights: 0x04 | 0x10, brake: 0.9, gear: 'R' }],
  freshness: 'stale', env: { isNight: true, lighting: 'night', weather: 'fog' },
  userLightOverride: 0x04 | 0x10,
}, 0);
{
  const p = vvFrozen.getProbe();
  const egoEntry = vvFrozen.getVehicleMap().get('ego');
  const ads = egoEntry.group.userData.adsIndicators;
  const ambient = egoEntry.group.userData.ambientLights;
  ok('首帧 stale 无最后已知：车辆隐藏不摆原点',
    p.vehicles.ego.visible === false && p.vehicles.n1.visible === false);
  ok('首帧 stale 无信号：灯光全灭不跟随冻结输入（刹车/转向/大灯/雾灯）',
    p.vehicles.ego.noSignal === true && p.vehicles.n1.noSignal === true &&
    Object.values(p.vehicles.ego.lightState).every((v) => v === false) &&
    Object.values(p.vehicles.n1.lightState).every((v) => v === false));
  ok('无信号 ads/氛围灯熄灭（不借冻结输入常亮）',
    ads.every((m) => m.material.emissiveIntensity === 0) &&
    ambient.every((m) => m.material.emissiveIntensity === 0));
  // 第二帧换一组冻结输入，仍无信号（不许攒出最后已知）
  vvFrozen.update({
    ego: { ...egoLive, x: 999, lights: 0x02, brake: 0 },
    entities: [], freshness: 'unknown', env: {},
  }, 1000);
  const p2 = vvFrozen.getProbe();
  ok('冻结帧不攒最后已知（第二帧仍无信号隐藏）',
    p2.vehicles.ego.noSignal === true && p2.vehicles.ego.visible === false &&
    p2.vehicles.ego.lastPose === null);
}
vvFrozen.dispose();

// ── 硬伤1b: 有最后已知时冻结不跟随新灯光/env/override ──
const vvLast = createVehicleView(new realTHREE.Scene(), renderer);
vvLast.update({ ego: { ...egoLive, lights: 0, brake: 0 }, entities: [],
  freshness: 'live', env: {} }, 0);
vvLast.update({
  ego: { ...egoLive, x: 500, lights: 0x01 | 0x10, brake: 0.95 },
  entities: [], freshness: 'stale',
  env: { isNight: true, lighting: 'night' }, userLightOverride: 0x10,
}, 1000);
{
  const p = vvLast.getProbe();
  ok('有最后已知冻结：灯光保持最后已知（灭），不跟随新输入/env/override',
    p.vehicles.ego.hasLastKnown === true && !p.vehicles.ego.noSignal &&
    Object.values(p.vehicles.ego.lightState).every((v) => v === false) &&
    p.vehicles.ego.position[0] !== 500);
}
vvLast.dispose();

// ── 硬伤2: body stale 压 store 粘 live（真页同口径）──
const vvConflict = createVehicleView(new realTHREE.Scene(), renderer);
vvConflict.update({ ego: egoLive, entities: [], freshness: 'live', env: {} }, 0);
const posLive = vvConflict.getProbe().vehicles.ego.position;
bodyFreshness = 'stale';
vvConflict.update({ ego: { ...egoLive, x: 300 }, entities: [],
  freshness: 'live', env: {} }, 1000);
{
  const p = vvConflict.getProbe();
  ok('body stale + store live：车辆冻结（DOM 真相优先）',
    p.presentation.freshness === 'stale' && p.presentation.poseFrozen &&
    JSON.stringify(p.vehicles.ego.position) === JSON.stringify(posLive));
}
bodyFreshness = null;
vvConflict.dispose();

// ── entities id=ego 不覆写 ──
const vvEgo = createVehicleView(new realTHREE.Scene(), renderer);
vvEgo.update({
  ego: egoLive,
  entities: [{ id: 'ego', type: 'car', x: 999, y: 999, heading: 0, speed: 0 }],
  freshness: 'live', env: {},
}, 0);
{
  const p = vvEgo.getProbe();
  ok('entities ego 不覆写自车（只计数披露）',
    p.present.length === 1 && p.vehicles.ego.type === 'su7' &&
    p.ignoredEgoEntities === 1 && p.vehicles.ego.lastPose.x === 0);
}
vvEgo.dispose();

// ── 同 id 换 type 重建 ──
const vvType = createVehicleView(new realTHREE.Scene(), renderer);
const npcCar = { id: 'x1', type: 'car', x: 10, y: 0, heading: 0, speed: 0, lights: 0x10, brake: 0.5 };
vvType.update({ ego: egoLive, entities: [npcCar], freshness: 'live', env: {} }, 0);
const carGroup = vvType.getVehicleMap().get('x1').group;
vvType.update({ ego: egoLive, entities: [{ ...npcCar, type: 'truck' }],
  freshness: 'stale', env: {} }, 1000);
{
  const entry = vvType.getVehicleMap().get('x1');
  const size = new realTHREE.Box3().setFromObject(entry.group).getSize(new realTHREE.Vector3());
  const p = vvType.getProbe();
  ok('同 id car→truck 重建（新组/卡车尺寸/灯光最后已知作废无信号）',
    entry.group !== carGroup && entry.type === 'truck' && size.x > 6 &&
    p.vehicles.x1.noSignal === true);
}
vvType.dispose();

// ── 简化 fallback 按 type 尺寸 + 升级策略 ──
const vvCap = createVehicleView(new realTHREE.Scene(), renderer);
const many = Array.from({ length: 16 }, (_, i) => ({
  id: 'n' + i, type: i % 3 === 0 ? 'truck' : (i % 3 === 1 ? 'suv' : 'car'),
  x: i * 10, y: 0, heading: 0, speed: 0, lights: 0, brake: 0,
}));
vvCap.update({ ego: egoLive, entities: many, freshness: 'live', env: {} }, 0);
{
  const p = vvCap.getProbe();
  const simplified = Object.entries(p.vehicles).filter(([, v]) => v.simplifiedFallback);
  const truckSimple = simplified.find(([, v]) => v.type === 'truck');
  const suvSimple = simplified.find(([, v]) => v.type === 'suv');
  ok('简化计数披露（counts.simplified + 徽标文案）',
    p.presentation.counts.simplified === simplified.length && simplified.length > 0 &&
    /简化车模/.test(p.badgeText));
  ok('简化尺寸按 type（truck 7m / suv 高于轿车）',
    truckSimple && truckSimple[1].dimensions.len === 7 &&
    suvSimple && suvSimple[1].dimensions.hgt > 1.6);
  // 车辆减少释放详细槽位 → 简化自动升级
  const keep = many.filter((e) => {
    const v = p.vehicles[e.id];
    return v.simplifiedFallback || e.id === 'n1';
  });
  vvCap.update({ ego: egoLive, entities: keep, freshness: 'live', env: {} }, 1000);
  const p2 = vvCap.getProbe();
  const simplified2 = Object.values(p2.vehicles).filter((v) => v.simplifiedFallback).length;
  ok('详细槽位释放后简化自动升级（简化数下降）',
    simplified2 < simplified.length &&
    Object.values(p2.vehicles).filter((v) => v.isFallback && !v.simplifiedFallback).length <= MAX_DETAILED_FALLBACK);
}
vvCap.dispose();

// ── stale 去饱和/标记 + unknown 超时升级 ──
const vvStale = createVehicleView(new realTHREE.Scene(), renderer);
vvStale.update({ ego: egoLive, entities: [], freshness: 'live', env: {} }, 0);
vvStale.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 1000);
{
  const p = vvStale.getProbe();
  const entry = vvStale.getVehicleMap().get('ego');
  let desat = false;
  entry.group.traverse((c) => {
    if (!c.isMesh || !c.material || !c.material.color) return;
    const m = Array.isArray(c.material) ? c.material[0] : c.material;
    if (typeof m.userData?._vc3OrigColor === 'number') {
      const orig = new realTHREE.Color(m.userData._vc3OrigColor);
      const oh = {}; const nh = {};
      orig.getHSL(oh); m.color.getHSL(nh);
      if (oh.s > 0.2 && nh.s < oh.s * 0.6) desat = true;
    }
  });
  ok('stale 车身去饱和 + 琥珀冻结标记环可见',
    desat && p.vehicles.ego.markerVisible === true &&
    p.vehicles.ego.markerColor === 0xd29922);
  vvStale.update({ ego: egoLive, entities: [], freshness: 'live', env: {} }, 2000);
  ok('恢复 live 冻结标记解除（idle 蓝灰标记接替，非琥珀）',
    vvStale.getProbe().vehicles.ego.markerColor === 0x6b8cae); // R6 idle 环降亮蓝灰
}
vvStale.update({ ego: egoLive, entities: [], freshness: 'unknown', env: {} }, 10000);
ok('unknown 初期中性校验中（未升级）',
  vvStale.getProbe().presentation.unknownEscalated === false &&
  vvStale.getProbe().presentation.issues.some((i) => i.tone === 'muted'));
vvStale.update({ ego: egoLive, entities: [], freshness: 'unknown', env: {} }, 16000);
ok('unknown 超时升级 warn',
  vvStale.getProbe().presentation.unknownEscalated === true &&
  vvStale.getProbe().presentation.tone === 'warn');
vvStale.dispose();

// ── 徽标锚定容器 / 槽位回收 / title 删除 ──
const vvA = createVehicleView(new realTHREE.Scene(), renderer);
const vvB = createVehicleView(new realTHREE.Scene(), renderer);
vvA.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
vvB.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
const probeA = vvA.getProbe();
const badgeA = badges.find((b) => b.id === probeA.badgeId);
ok('徽标锚定 3D 容器 absolute 避 HUD（bottom≥96）且无 title',
  probeA.badgeAnchor === 'container' && probeA.badgePosition === 'absolute' &&
  parseInt(probeA.badgeBottom, 10) >= 96 && badgeA.parentElement === container &&
  probeA.badgeTitle === '');
const slotA = probeA.badgeSlot;
vvA.dispose();
const vvC = createVehicleView(new realTHREE.Scene(), renderer);
vvC.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
ok('徽标槽位回收复用（dispose 后新实例同槽同偏移）',
  vvC.getProbe().badgeSlot === slotA &&
  vvC.getProbe().badgeBottom === probeA.badgeBottom);
vvB.dispose(); vvC.dispose();

// ── 极端有限值钳（真页位姿）──
const vvExtreme = createVehicleView(new realTHREE.Scene(), renderer);
vvExtreme.update({ ego: { ...egoLive, x: 1e308, y: -1e308, heading: 1e6, steer: 99 },
  entities: [], freshness: 'live', env: {} }, 0);
{
  const p = vvExtreme.getProbe();
  ok('极端位姿钳到值域且位置有限',
    p.vehicles.ego.lastPose.x === 100000 &&
    p.vehicles.ego.position.every(Number.isFinite));
}
vvExtreme.dispose();

// ── failed 重试按钮 + removeVehicle 同步徽标 ──
await models.initModelCache();
const vvFail = createVehicleView(new realTHREE.Scene(), renderer);
vvFail.update({
  ego: egoLive,
  entities: [{ id: 't1', type: 'truck', x: 20, y: 0, heading: 0, speed: 0, lights: 0, brake: 0 }],
  freshness: 'live', env: {},
}, 0);
{
  const p = vvFail.getProbe();
  const badge = badges.find((b) => b.id === p.badgeId);
  const btn = badge.children.find((c) => c.tag === 'button');
  ok('failed 徽标给重试按钮（接 retryFailed）+ 红标记环',
    p.presentation.canRetry === true && p.retryVisible === true &&
    btn && btn.style.display !== 'none' &&
    p.vehicles.t1.markerColor === 0xf85149);
  vvFail.removeVehicle('t1');
  const p2 = vvFail.getProbe();
  ok('removeVehicle 同步徽标（failed 计数消失）',
    p2.presentation.counts.failed === 0 && !/加载失败/.test(p2.badgeText) &&
    p2.present.length === 1);
  // 重新加回 failed 车后点重试，loader 转成功应恢复
  vvFail.update({
    ego: egoLive,
    entities: [{ id: 't1', type: 'truck', x: 20, y: 0, heading: 0, speed: 0, lights: 0, brake: 0 }],
    freshness: 'live', env: {},
  }, 1000);
  loaderMode = 'succeed';
  btn.onclick();
  await new Promise((r) => setTimeout(r, 30));
  ok('重试按钮真接 retryFailed（truck 恢复 ready）',
    models.getModelState('truck').status === 'ready');
}
vvFail.dispose();

done();
