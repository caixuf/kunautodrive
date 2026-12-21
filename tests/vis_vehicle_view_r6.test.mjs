/**
 * vis_vehicle_view_r6.test.mjs — V-C3 R6 回归（真 THREE）
 * 运行：node --import ./tests/support/three-real-preload.mjs tests/vis_vehicle_view_r6.test.mjs
 * 覆盖 R5 两席必须改 + 工程 P2：
 *  - 冻结环追尾可见不横穿：细整环+车尾后弧厚带，loading/idle
 *    降粗亮（细环低透明、后弧隐藏）。
 *  - 雾可感知：SkyEnv fogFactor 阈值、雾密度下限、关星空
 *    uniform、远景降对比（直射降/环境填充升）。
 *  - fallback 去玩具：简化版黄灯内嵌齐平/圆轮毂/拱收细，
 *    详细版 ADS 细条贴尾面/高位刹车贴后窗/辐条压暗。
 *  - 刹车灯片对齐尾灯带（bbox 锚点）+ 错侧橙晕收敛
 *    （刹车点光强度/位置）。
 *  - 工程 P2：env 值类型校验、id 类型归一、雾/刹车段语义
 *    分离（雾不点刹车段、后雾晕不随刹车叠档）。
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
    tag, id: '', style: {}, textContent: '', title: '',
    children: [], dataset: {}, disabled: false, removed: false,
    parentElement: null, isConnected: false, clientHeight: 0,
    setAttribute(k, v) { this.dataset[k] = v; },
    removeAttribute(k) { delete this.dataset[k]; },
    appendChild(child) {
      if (child.parentElement && child.parentElement !== this) {
        const i = child.parentElement.children.indexOf(child);
        if (i >= 0) child.parentElement.children.splice(i, 1);
      }
      child.parentElement = this;
      child.isConnected = this.isConnected;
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
container.clientHeight = 900;
const bodyEl = fakeEl('body');
bodyEl.isConnected = true;
bodyEl.getAttribute = (k) => (k === 'data-freshness' ? bodyFreshness : null);
bodyEl.setAttribute = () => {};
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
  body: bodyEl,
  addEventListener() {}, hidden: false,
};
globalThis.document = fakeDocument;
globalThis.location = { pathname: '/index.html', search: '' };
const realTHREE = globalThis.THREE;
globalThis.window = {
  THREE: { ...realTHREE },
  document: fakeDocument,
  location: globalThis.location,
};

const { createVehicleView, snapshotLightEnv, normalizeEntityId } =
  await import('../tools/flowboard/js/vis/view/VehicleView.js');
const models = await import('../tools/flowboard/js/models.js');
const { createSkyEnv } =
  await import('../tools/flowboard/js/vis/core/SkyEnv.js');
const renderer = { domElement: { parentElement: container } };
const egoLive = {
  x: 0, y: 0, z: 0, heading: 0, speed: 5, steer: 0.1,
  lights: 0x10, brake: 0, pitch: 0, roll: 0,
};

// ── 冻结环后弧 + loading 降粗亮 ──
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  vv.update({ ego: egoLive, entities: [], freshness: 'live', env: {} }, 0);
  let p = vv.getProbe();
  ok('R6 loading/idle 细环降亮后弧隐藏',
    p.vehicles.ego.markerVisible === true &&
    p.vehicles.ego.markerOpacity <= 0.45 &&
    p.vehicles.ego.markerRearArcVisible === false);
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 1000);
  p = vv.getProbe();
  ok('R6 冻结环后弧可见（追尾）贴地深度遮挡不横穿',
    p.vehicles.ego.markerVisible === true &&
    p.vehicles.ego.markerRearArcVisible === true &&
    p.vehicles.ego.markerOpacity >= 0.8 &&
    p.vehicles.ego.markerY <= 0.08 &&
    p.vehicles.ego.markerDepthTest === true);
  const entry = vv.getVehicleMap().get('ego');
  const arc = entry._stateMarker.userData.rearArc;
  arc.geometry.computeBoundingBox();
  const bb = arc.geometry.boundingBox;
  ok('R6 后弧只占车尾（bbox 全在车尾半区）',
    bb.max.x < -1.3 && bb.min.x < -3.1);
  vv.dispose();
}

// ── env 值类型校验 ──
{
  const snap = snapshotLightEnv({
    lighting: 123, weather: { x: 1 }, visibilityM: '150',
    isNight: 'yes', inGarage: true,
    userOverride: { lighting: 'night', weather: 'fog', visibilityM: -5 },
  });
  ok('R6 env 畸形值丢弃不强转',
    snap.lighting === undefined && snap.weather === undefined &&
    snap.visibilityM === undefined && snap.isNight === undefined &&
    snap.inGarage === true &&
    snap.userOverride.lighting === 'night' &&
    snap.userOverride.weather === 'fog' &&
    snap.userOverride.visibilityM === undefined);
  ok('R6 env 非对象/数组回 null',
    snapshotLightEnv('fog') === null &&
    snapshotLightEnv(['fog']) === null &&
    snapshotLightEnv(null) === null);
  const good = snapshotLightEnv({
    lighting: 'night', weather: 'fog', visibilityM: 150, isNight: true,
  });
  ok('R6 env 合法值保留',
    good.lighting === 'night' && good.weather === 'fog' &&
    good.visibilityM === 150 && good.isNight === true);
}

// ── id 类型归一 ──
{
  ok('R6 id 归一口径',
    normalizeEntityId('n1') === 'n1' &&
    normalizeEntityId(123) === '123' &&
    normalizeEntityId(0) === '0' &&
    normalizeEntityId('') === null &&
    normalizeEntityId({}) === null &&
    normalizeEntityId(true) === null &&
    normalizeEntityId(NaN) === null &&
    normalizeEntityId(null) === null);
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  vv.update({
    ego: egoLive,
    entities: [
      { id: 123, type: 'car', x: 10, y: 0, heading: 0, speed: 0 },
      { id: '123', type: 'car', x: 99, y: 0, heading: 0, speed: 0 },
      { id: {}, type: 'car', x: 20, y: 0, heading: 0, speed: 0 },
      { id: true, type: 'car', x: 30, y: 0, heading: 0, speed: 0 },
    ],
    freshness: 'live', env: {},
  }, 0);
  const p = vv.getProbe();
  ok('R6 数字/字符串同 id 只建一辆+重复计数，畸形 id 计数不建车',
    !!p.vehicles['123'] &&
    Object.keys(p.vehicles).length === 2 &&
    p.dataIssues.duplicateIds === 1 &&
    p.dataIssues.missingIds === 2);
  ok('R6 直调畸形 id 不建车',
    vv.updateVehicle({}, egoLive, 'car', { freshness: 'live' }) === null);
  vv.dispose();
}

// ── 雾/刹车模型灯语义分离（无贴条）──
{
  const geo = new realTHREE.BufferGeometry();
  geo.setAttribute('position', new realTHREE.BufferAttribute(
    new Float32Array([-2.5, 0.9, -0.7, -2.5, 0.9, 0.7, -2.5, 0.8, 0]), 3));
  geo.setIndex([0, 1, 2]);
  const rear = new realTHREE.Mesh(geo, [
    new realTHREE.MeshStandardMaterial({ name: 'Car_ight' }),
    new realTHREE.MeshStandardMaterial({ name: 'Car_ight' }),
  ]);
  rear.name = 'LightGlass';
  rear.userData.su7LampSideSplit = true;
  rear.userData.su7LampMaterialCount = 1;
  const group = new realTHREE.Group();
  group.add(rear);
  group.userData.su7RawLights = { front: [], rear: [rear] };
  models._setVehicleLights(group,
    { brake: false, turnL: false, turnR: false, head: true, clearance: true, fog: true },
    undefined, { blinkOn: true });
  ok('R6 雾走模型尾灯穿透红、无贴条节点',
    rear.material[0].emissive.getHex() === 0xff0000 &&
    group.userData.rearLampSegments === undefined);
  models._setVehicleLights(group,
    { brake: true, turnL: true, turnR: false, head: true, clearance: true, fog: false },
    undefined, { blinkOn: false });
  ok('R6 刹车右尾灯恒亮红、左转灭相位熄',
    rear.material[1].emissive.getHex() === 0xff1e1a &&
    rear.material[1].emissiveIntensity >= 4 &&
    rear.material[0].emissiveIntensity <= 0.1);
}

// ── SkyEnv 雾可感知 ──
{
  const scene = new realTHREE.Scene();
  const sun = new realTHREE.DirectionalLight(0xffffff, 1);
  const hemi = new realTHREE.HemisphereLight(0xffffff, 0x333333, 0.5);
  scene.add(sun, hemi);
  const sky = createSkyEnv(scene, sun, hemi);
  sky.setTimeOfDay('night');
  sky.setWeather('clear');
  sky.setVisibility(20000);
  const clearFog = sky.getFogFactor();
  const clearDensity = scene.fog.density;
  const clearSun = sun.intensity;
  const clearAmb = sky.getAmbient().intensity;
  sky.setWeather('fog');
  sky.setVisibility(150);
  const fogDensity = scene.fog.density;
  ok('R6 雾因子阈值：晴夜 0 / 浓雾 1',
    clearFog === 0 && sky.getFogFactor() === 1);
  ok('R6 雾密度下限 0.02（远景可感知）',
    fogDensity >= 0.02 && fogDensity > clearDensity * 10);
  ok('R6 远景降对比：直射降+环境填充升',
    sun.intensity < clearSun &&
    sky.getAmbient().intensity > clearAmb);
  const skyMesh = scene.children.find((c) => c.name === 'skyDome');
  ok('R6 关星空 uniform 随雾因子',
    !!skyMesh &&
    skyMesh.material.uniforms.uFogFactor.value === 1 &&
    skyMesh.material.fragmentShader.includes('(1.0 - uFogFactor)'));
  sky.setWeather('clear');
  sky.setVisibility(400);
  ok('R6 能见度 400m 雾因子 0.6', sky.getFogFactor() === 0.6);
  sky.dispose();
}

// ── fallback 去玩具（简化+详细）──
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  const entities = Array.from({ length: 16 }, (_, i) => ({
    id: 'n' + i, type: 'car', x: -30 + (i % 4) * 18,
    y: -18 - Math.floor(i / 4) * 14, heading: 0, speed: 0,
    steer: 0.3, lights: 0x10, brake: 0.8,
  }));
  vv.update({ ego: egoLive, entities, freshness: 'live', env: {} }, 0);
  const p = vv.getProbe();
  const simpleId = Object.keys(p.vehicles).find(
    (k) => p.vehicles[k].simplifiedFallback);
  const simple = vv.getVehicleMap().get(simpleId).group;
  const dims = simple.userData.dimensions;
  const turn = simple.userData.turnSignals;
  const halfL = dims.len / 2;
  ok('R6 简化转向灯内嵌不外凸轮廓',
    Math.abs(turn.FL.position.x) + 0.025 <= halfL + 0.001 &&
    Math.abs(turn.RL.position.x) + 0.025 <= halfL + 0.001 &&
    turn.FL.material.color.getHex() !== 0xffb300);
  let hubSegs = 0;
  simple.traverse((c) => {
    if (c.isMesh && c.geometry && c.geometry.type === 'CylinderGeometry' &&
        c.geometry.parameters &&
        c.geometry.parameters.radialSegments >= 16 &&
        Math.abs(c.geometry.parameters.radiusTop - dims.wheelR * 0.56) < 0.01) {
      hubSegs++;
    }
  });
  ok('R6 简化轮毂圆盘（≥16 边 ×4）', hubSegs === 4);
  const egoGroup = vv.getVehicleMap().get('ego').group;
  const ads = egoGroup.userData.adsIndicators || [];
  ok('R6 详细 ADS 细条贴尾面非圆盘',
    ads.length === 2 &&
    ads.every((m) => m.geometry.type === 'BoxGeometry' &&
      m.position.x < -2.15 && m.position.y < 0.8));
  let highBrake = null;
  egoGroup.traverse((c) => {
    if (c.name === 'brakelight_high') highBrake = c;
  });
  ok('R6 高位刹车贴后窗不悬浮',
    !!highBrake && highBrake.position.x > -1.3 &&
    highBrake.position.x < -0.8);
  // 刹车点光收敛（错侧橙晕）
  const entry = vv.getVehicleMap().get('ego');
  vv.update({ ego: { ...egoLive, lights: 0x10, brake: 0.8 },
    entities: [], freshness: 'live',
    env: { lighting: 'night', isNight: true, weather: 'clear', visibilityM: 20000 } }, 1000);
  const rig = vv.getProbe().vehicles.ego.rig;
  ok('R6 刹车点光强度收敛无橙晕',
    rig.brakePointIntensity !== null && rig.brakePointIntensity <= 2.0 &&
    entry.brakePointLight.position.z === 0);
  vv.dispose();
}

// ── 停放车不许分到 truck（2026-12-20 B1 压线回归）──
// park_to_park_city 北侧停放车 id=3 哈希命中 truck：真值长 4.6m、
// 垂直车位长 5.3m，truck 渲染长 7.0-7.5m 必然探出车位压边线。
// 停放车（parked_fixed）必须降为 sedan；同 id 行驶车保留多样化。
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  const parked = { id: 3, type: 'car', x: 36, y: -3.7, z: -4.5,
    heading: -Math.PI / 2, speed: 0, steer: 0, lights: 0, brake: 0,
    length: 4.6, width: 1.9, parked_fixed: true };
  vv.update({ ego: egoLive, entities: [parked], freshness: 'live',
    env: {} }, 0);
  const entry = vv.getVehicleMap().get('3') || vv.getVehicleMap().get(3);
  const box = new realTHREE.Box3().setFromObject(entry.group);
  const size = new realTHREE.Vector3();
  box.getSize(size);
  // bbox 含灯毯等非车身件，长轴只作宽松上限；车型断言是主判据
  ok('停放车 id=3 不渲染 truck（降为 sedan）',
    entry.group.userData.fallbackType === 'sedan' &&
    Math.max(size.x, size.z) <= 6.5);
  vv.dispose();
}

done();
