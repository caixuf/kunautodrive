/**
 * vis_vehicle_view_r2.test.mjs — V-C3 R2 回归（真 THREE）
 * 运行：node --import ./tests/support/three-real-preload.mjs tests/vis_vehicle_view_r2.test.mjs
 * 覆盖 H1 stale 位姿冻结负例、H2 非 ego 聚合披露、fallback SpotLight
 * gate、sprungGroup 换组重置、models 注册表（并发/抛错/重试）、
 * 冻结灯光降级、fallback 上限、Sprite 共享几何不误杀、徽标多实例。
 */
import { ok, done } from './test-utils.mjs';

// ── fake DOM（徽标 div + canvas 纹理桩）──
const badges = [];
const _ctx = new Proxy({}, {
  get: (t, k) => (k === 'measureText'
    ? () => ({ width: 10 })
    : () => ({ addColorStop() {} })),
});
const fakeDocument = {
  createElement: (tag) => {
    if (tag === 'canvas') return { width: 0, height: 0, getContext: () => _ctx };
    const el = {
      id: '', style: {}, textContent: '', title: '',
      setAttribute() {}, remove() { this.removed = true; },
    };
    badges.push(el);
    return el;
  },
  getElementById: () => null,
  querySelector: () => null,
  querySelectorAll: () => [],
  body: {
    appendChild() {}, style: {},
    getAttribute: () => null, setAttribute() {},
  },
  addEventListener() {}, hidden: false,
};
globalThis.document = fakeDocument;
globalThis.location = { pathname: '/index.html', search: '' };

// models.js 捕获 window.THREE：给它一份可注入 GLTFLoader 的副本
// （真实 THREE 命名空间不可变），类本身仍是真 THREE 类。
const realTHREE = globalThis.THREE;
let loaderMode = 'mixed';
const loadUrls = [];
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
    loadUrls.push(url);
    if (loaderMode === 'succeed') { onLoad(fakeGltf()); return; }
    if (url.includes('truck')) { onError(new Error('truck 404')); return; }
    if (url.includes('suv')) { throw new Error('suv sync boom'); }
    if (url.includes('su7/sm_car')) { onLoad({ scene: null }); return; } // 构建抛错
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
const { _buildSedan, _buildObstacle } =
  await import('../tools/flowboard/js/utils.js');

const countSpots = (g) => {
  let n = 0; const intensities = [];
  g.traverse((c) => { if (c.isSpotLight) { n++; intensities.push(c.intensity); } });
  return { n, intensities };
};
const meshCount = (g) => { let n = 0; g.traverse((c) => { if (c.isMesh) n++; }); return n; };

// ── fallback SpotLight 真 gate ──
ok('addSpots=false 无 SpotLight', countSpots(_buildSedan(0x224488, 0x224488, false)).n === 0);
ok('addSpots=true 有 2 个 SpotLight', countSpots(_buildSedan(0x224488, 0x224488, true)).n === 2);
ok('_buildObstacle car 无 SpotLight', countSpots(_buildObstacle('car', 0x884422)).n === 0);
ok('_buildObstacle truck 无 SpotLight', countSpots(_buildObstacle('truck', 0x444444)).n === 0);

// ── fallback 轮距/灯位/灯注册 ──
const sedan = _buildSedan(0x224488, 0x224488, false);
const frontKingpinZ = sedan.userData.wheels.slice(0, 2)
  .map((w) => Math.abs(w.userData.kingpin.position.z));
ok('fallback 前轮轮距半宽 0.84（胎外缘与 bevel 后车身齐平，R4 特写修正）',
  frontKingpinZ.every((z) => Math.abs(z - 0.84) < 1e-9) &&
  sedan.userData.trackHalfWidth === 0.84);
ok('fallback 灯锚点与实际灯位一致（合并口径：F7 灯簇四角 z=0.84）',
  sedan.userData.lightAnchors.turnZ === 0.84 &&
  Math.abs(sedan.userData.turnSignals.FL.position.z) === 0.84);
ok('fallback ads/雾灯/氛围灯已注册',
  sedan.userData.adsIndicators.length === 2 &&
  sedan.userData.fogLights.length === 2 &&
  sedan.userData.ambientLights.length === 2);

// ── _setVehicleLights 冻结降级（ads/rearFog/氛围/前雾）──
models._setVehicleLights(sedan, { fog: true, turnL: true }, undefined,
  { blinkOn: false, dimFactor: 0.4 });
ok('冻结 dim：ads 小蓝灯 3.0→1.2 不常亮假活',
  Math.abs(sedan.userData.adsIndicators[0].material.emissiveIntensity - 1.2) < 1e-9);
ok('冻结 dim：前雾灯降亮度', Math.abs(
  sedan.userData.fogLights[0].material.emissiveIntensity - 0.88) < 1e-9);
ok('冻结 dim：氛围灯降亮度', Math.abs(
  sedan.userData.ambientLights[0].material.emissiveIntensity - 0.6) < 1e-9);
ok('冻结保留最后相位：blinkOn=false 转向灯灭',
  sedan.userData.turnSignals.FL.material.emissiveIntensity === 0.05);
models._setVehicleLights(sedan, { fog: true }, undefined, { dimFactor: 1 });
ok('实时恢复：ads 回全亮、氛围灯不累积衰减',
  sedan.userData.adsIndicators[0].material.emissiveIntensity === 3.0 &&
  Math.abs(sedan.userData.ambientLights[0].material.emissiveIntensity - 1.5) < 1e-9);

// ── H1: stale/disconnected/unknown 位姿冻结负例 ──
const scene1 = new realTHREE.Scene();
const vv = createVehicleView(scene1, null);
const egoLive = {
  x: 0, y: 0, z: 0, heading: 0, speed: 5, steer: 0.2,
  lights: 0x01 | 0x10, brake: 0, pitch: 0.05, roll: 0,
};
const npcLive = {
  id: 'npc1', type: 'car', x: 10, y: 3, z: 0, heading: 0,
  speed: 5, steer: 0.1, lights: 0, brake: 0,
};
vv.update({ ego: egoLive, entities: [npcLive], freshness: 'live', env: {} }, 0);
vv.update({
  ego: { ...egoLive, x: 5 }, entities: [{ ...npcLive, x: 15 }],
  freshness: 'live', env: {},
}, 400); // 1.5Hz 闪烁相位 0.6 → blinkOff，冻结须保留
const before = vv.getProbe();
ok('live 位姿推进且闪烁相位为灭',
  before.vehicles.ego.position[0] !== 0 && before.vehicles.ego.blinkOn === false);
for (const fresh of ['stale', 'disconnected', 'unknown']) {
  vv.update({
    ego: { ...egoLive, x: 100, y: 50, heading: 1.2, steer: -0.5, brake: 0.9, pitch: -0.3 },
    entities: [{ ...npcLive, x: 999, y: 999, heading: 2, steer: -0.4 }],
    freshness: fresh, env: { isNight: true, lighting: 'night' },
  }, 5000);
  vv.update({
    ego: { ...egoLive, x: 200, y: 80, heading: 2 },
    entities: [{ ...npcLive, x: 1500 }],
    freshness: fresh, env: {},
  }, 6000);
  const p = vv.getProbe();
  ok(fresh + ' 注入移动位姿车不动（位置/朝向逐位冻结）',
    JSON.stringify(p.vehicles.ego.position) === JSON.stringify(before.vehicles.ego.position) &&
    p.vehicles.ego.rotationY === before.vehicles.ego.rotationY &&
    JSON.stringify(p.vehicles.npc1.position) === JSON.stringify(before.vehicles.npc1.position));
  ok(fresh + ' 轮角/转向/闪烁相位冻结',
    JSON.stringify(p.vehicles.ego.wheelAngles) === JSON.stringify(before.vehicles.ego.wheelAngles) &&
    JSON.stringify(p.vehicles.ego.kingpinYaws) === JSON.stringify(before.vehicles.ego.kingpinYaws) &&
    p.vehicles.ego.steerAngle === before.vehicles.ego.steerAngle &&
    p.vehicles.ego.blinkOn === false);
  ok(fresh + ' 徽标双披露（模型计数+新鲜度）',
    /未开始加载 ×2/.test(p.badgeText) && p.presentation.poseFrozen &&
    p.presentation.counts.total === 2);
}
const egoEntry = vv.getVehicleMap().get('ego');
ok('stale 无常亮假活光（ego rig SpotLight 全 0、fallback 无 spots）',
  countSpots(egoEntry.group).intensities.every((i) => i === 0));
ok('stale ads 小蓝灯降亮度',
  Math.abs(egoEntry.group.userData.adsIndicators[0].material.emissiveIntensity - 1.2) < 1e-9);
vv.update({
  ego: { ...egoLive, x: 6 }, entities: [{ ...npcLive, x: 16 }],
  freshness: 'live', env: {},
}, 7000);
ok('恢复 live 位姿继续推进',
  vv.getProbe().vehicles.ego.position[0] !== before.vehicles.ego.position[0]);

// ── NaN/Inf 位姿不瞬移原点 ──
const posBeforeNaN = vv.getProbe().vehicles.ego.position;
vv.update({
  ego: { ...egoLive, x: NaN, y: Infinity, heading: NaN },
  entities: [], freshness: 'live', env: {},
}, 8000);
ok('live NaN 位姿保留最后已知不瞬移',
  JSON.stringify(vv.getProbe().vehicles.ego.position) === JSON.stringify(posBeforeNaN));
const vvNaN = createVehicleView(new realTHREE.Scene(), null);
vvNaN.update({
  ego: { ...egoLive, x: NaN, y: NaN }, entities: [], freshness: 'live', env: {},
}, 0);
ok('首帧 NaN 车辆隐藏不摆原点', vvNaN.getProbe().vehicles.ego.visible === false);
vvNaN.dispose();

// ── 徽标多实例 id/错位 ──
const vvA = createVehicleView(new realTHREE.Scene(), null);
const vvB = createVehicleView(new realTHREE.Scene(), null);
vvA.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
vvB.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
const badgeA = badges.find((b) => b.id === vvA.getProbe().badgeId);
const badgeB = badges.find((b) => b.id === vvB.getProbe().badgeId);
ok('徽标多实例 id 唯一且纵向错位不叠压',
  badgeA && badgeB && badgeA.id !== badgeB.id &&
  badgeA.style.bottom !== badgeB.style.bottom &&
  badgeA.style.whiteSpace === 'pre-line');
vvA.dispose(); vvB.dispose();
ok('dispose 移除徽标', badgeA.removed === true && badgeB.removed === true);

// ── fallback 上限降级 ──
const vvCap = createVehicleView(new realTHREE.Scene(), null);
const many = Array.from({ length: 16 }, (_, i) => ({
  id: 'n' + i, type: 'car', x: i * 8, y: 0, z: 0, heading: 0,
  speed: 0, steer: 0, lights: 0, brake: 0,
}));
vvCap.update({ ego: egoLive, entities: many, freshness: 'live', env: {} }, 0);
const capProbe = vvCap.getProbe();
const simplified = Object.values(capProbe.vehicles)
  .filter((v) => v.simplifiedFallback).length;
const detailed = Object.values(capProbe.vehicles)
  .filter((v) => v.isFallback && !v.simplifiedFallback).length;
ok('详细 fallback 上限 ' + MAX_DETAILED_FALLBACK + '，超限简化降级',
  detailed <= MAX_DETAILED_FALLBACK && simplified >= 4 &&
  capProbe.vehicles.ego.simplifiedFallback === false);
const simpleEntry = [...vvCap.getVehicleMap().values()]
  .find((e) => e.group.userData.simplifiedFallback);
// R6 口径更新：状态标记环（细环+后弧 2 mesh）是呈现覆盖层
// 不计入车模 mesh 预算，车模本体仍 <25。
const simpleMeshCount = (() => { let n = 0;
  simpleEntry.group.traverse((c) => {
    if (c.isMesh && !(c.name || "").startsWith("vehicle_state_marker")) n++;
  }); return n; })();
ok('简化 fallback mesh 数远低于详细版且保留语义灯',
  simpleMeshCount < 25 &&
  !!simpleEntry.group.userData.brakeLights &&
  simpleEntry.group.userData.wheels.length === 4);
vvCap.dispose();

// ── Sprite 共享几何不误杀 ──
const vvSprite = createVehicleView(new realTHREE.Scene(), null);
vvSprite.update({
  ego: { ...egoLive, lights: 0x10 }, entities: [], freshness: 'live',
  env: { isNight: true, lighting: 'night' },
}, 0);
const spriteEntry = vvSprite.getVehicleMap().get('ego');
let spriteGeoDisposed = false;
let sharedGeoDisposed = false;
if (spriteEntry.headlightFlareL) {
  spriteEntry.headlightFlareL.geometry.addEventListener('dispose',
    () => { spriteGeoDisposed = true; });
}
spriteEntry.group.traverse((c) => {
  if (c.isMesh && c.geometry && c.geometry.userData &&
      c.geometry.userData.sharedResource) {
    c.geometry.addEventListener('dispose', () => { sharedGeoDisposed = true; });
  }
});
vvSprite.dispose();
ok('dispose 不误杀 Sprite 共享几何/共享几何',
  spriteGeoDisposed === false && sharedGeoDisposed === false);

// ── sprungGroup 换组重置（init 前 fallback，init 后 glTF）──
const vvSwap = createVehicleView(new realTHREE.Scene(), null);
const swapNpc = { ...npcLive, id: 'swap1', pitch: 0.2, roll: 0.1 };
vvSwap.update({ ego: egoLive, entities: [swapNpc], freshness: 'live', env: {} }, 0);
const swapEntry = vvSwap.getVehicleMap().get('swap1');
const oldSprung = swapEntry.sprungGroup;
ok('fallback sprungGroup 生效', !!oldSprung &&
  Math.abs(oldSprung.rotation.z + 0.2) < 1e-9);

// ── models 注册表：订阅/并发/构建抛错/同步抛错/failed ──
ok('注册表初始全 idle 且含全部车型',
  Object.keys(models.getModelStates()).length === 5 &&
  Object.values(models.getModelStates()).every((s) => s.status === 'idle'));
const subEvents = [];
const unsubscribe = models.subscribeModelState((name, st) => {
  subEvents.push(name + ':' + st.status);
});
const p1 = models.initModelCache();
const p2 = models.initModelCache();
ok('并发 init 共享同一 promise', p1 === p2);
await p1;
const states = models.getModelStates();
ok('构建抛错走备用资产 degraded（pending 不悬挂）',
  states.su7.status === 'degraded' && states.su7.attempts === 2);
ok('loader 错误/sync 抛错落 failed，正常车型 ready',
  states.truck.status === 'failed' && states.suv.status === 'failed' &&
  states.sedan.status === 'ready' && states.pedestrian.status === 'ready');
ok('subscribeModelState 收到状态变化', subEvents.length >= 5 &&
  subEvents.some((e) => e === 'truck:failed'));

// ── H2: 非 ego failed 聚合徽标 ──
const vvH2 = createVehicleView(new realTHREE.Scene(), null);
vvH2.update({
  ego: egoLive,
  entities: [
    { ...npcLive, id: 't1', type: 'truck' },
    { ...npcLive, id: 's1', type: 'suv', x: 20 },
  ],
  freshness: 'live', env: {},
}, 0);
const h2 = vvH2.getProbe();
ok('H2 ego degraded + NPC failed×2 全部计数披露',
  /加载失败 ×2/.test(h2.badgeText) && /降级资产 ×1/.test(h2.badgeText) &&
  h2.presentation.counts.failed === 2);
vvH2.dispose();

// ── 换组后 sprungGroup 指向新组 ──
vvSwap.update({
  ego: egoLive, entities: [{ ...swapNpc, pitch: -0.1, roll: 0 }],
  freshness: 'live', env: {},
}, 100);
ok('sprungGroup 换组重置（新组引用+姿态落新组）',
  swapEntry.sprungGroup !== oldSprung &&
  swapEntry.sprungGroup === swapEntry.group.userData.sprungGroup &&
  Math.abs(swapEntry.sprungGroup.rotation.z - 0.1) < 1e-9);
vvSwap.dispose();
vv.dispose();

// ── failed 重试口径 ──
unsubscribe();
const eventsAfterUnsub = subEvents.length;
loaderMode = 'succeed';
const loadsBefore = loadUrls.length;
await models.initModelCache();
ok('普通 init 不重试 failed', loadUrls.length === loadsBefore &&
  models.getModelState('truck').status === 'failed');
await models.initModelCache({ retryFailed: true });
ok('retryFailed 只重试 failed 车型并恢复 ready',
  loadUrls.length === loadsBefore + 2 &&
  models.getModelState('truck').status === 'ready' &&
  models.getModelState('suv').status === 'ready' &&
  models.getModelState('truck').attempts === 2);
ok('退订后不再收到状态事件', subEvents.length === eventsAfterUnsub);

done();
