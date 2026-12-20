/**
 * vis_vehicle_view_r5.test.mjs — V-C3 R5 回归（真 THREE）
 * 运行：node --import ./tests/support/three-real-preload.mjs tests/vis_vehicle_view_r5.test.mjs
 * 覆盖 R4 两席必须改 + 工程 P2：
 *  - 徽标遮 HUD：嵌入矮容器（320px）左上锚定+收 detail，
 *    常规容器恢复左下全 detail；容器脱离回落 body+fixed。
 *  - 夜间雾联动：weather=fog 默认能见度 150m 推导、后雾散射
 *    红晕/光锥散射随 fogK、刹车红/转向黄分段刹车优先。
 *  - fallback 环贴地深度遮挡 + 轮拱露出（详细/简化）。
 *  - dispose 后 update/updateVehicle 守卫不复活。
 *  - 徽标子节点自愈（title/detail/retry 被移除/错父级）。
 *  - 无 id / entities 非数组计数披露。
 *  - env 嵌套白名单快照（userOverride 深拷贝+非白名单剔除）。
 * offlineDemo 优先级口径注释见 vis_vehicle_state.test.mjs：
 * body DOM 真相 > offlineDemo > store > unknown，勿改序。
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

const { createVehicleView, snapshotLightEnv, BADGE_COMPACT_MAX_CONTAINER_H } =
  await import('../tools/flowboard/js/vis/view/VehicleView.js');
const { vehiclePresentation } =
  await import('../tools/flowboard/js/vis/view/VehicleState.js');
const models = await import('../tools/flowboard/js/models.js');
const renderer = { domElement: { parentElement: container } };
const egoLive = {
  x: 0, y: 0, z: 0, heading: 0, speed: 5, steer: 0.1,
  lights: 0x10, brake: 0, pitch: 0, roll: 0,
};
const badgeOf = (vv) => badges.find((b) => b.id === vv.getProbe().badgeId);
const childOf = (badge, attr) => badge.children.find(
  (c) => c.dataset[attr] === 'true');

// ── 徽标矮容器避让/收 detail + 恢复 ──
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
  const badge = badgeOf(vv);
  ok('R5 常规容器徽标左下全 detail',
    vv.getProbe().badgeCompact === false &&
    badge.style.bottom === '96px' &&
    childOf(badge, 'data-vehicle-badge-detail').style.display !== 'none' &&
    vv.getProbe().badgeDetailVisible === true);
  container.clientHeight = 320;  // FlowBoard 嵌入矮容器
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 1000);
  ok('R5 矮容器徽标左上锚定+收 detail 不压 HUD',
    BADGE_COMPACT_MAX_CONTAINER_H > 320 &&
    vv.getProbe().badgeCompact === true &&
    badge.style.top === '12px' && badge.style.bottom === 'auto' &&
    childOf(badge, 'data-vehicle-badge-detail').style.display === 'none' &&
    vv.getProbe().badgeDetailVisible === false &&
    /陈旧/.test(childOf(badge, 'data-vehicle-badge-title').textContent) &&
    /陈旧/.test(badge.dataset['aria-label'] || ''));
  container.clientHeight = 900;
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 2000);
  ok('R5 容器恢复高后徽标回左下 detail 展开',
    vv.getProbe().badgeCompact === false &&
    badge.style.bottom === '96px' &&
    childOf(badge, 'data-vehicle-badge-detail').style.display !== 'none');
  vv.dispose();
}

// ── 容器脱离回落 body+fixed，重新入文档自愈回容器 ──
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
  const badge = badgeOf(vv);
  ok('R5 徽标初始锚定容器', badge.parentElement === container &&
    vv.getProbe().badgeAnchor === 'container');
  container.isConnected = false;  // 容器被移出文档
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 1000);
  ok('R5 容器脱离回落 body+fixed 不假报连接',
    badge.parentElement === bodyEl &&
    badge.style.position === 'fixed' &&
    vv.getProbe().badgeAnchor === 'body' &&
    vv.getProbe().badgeConnected === true);
  container.isConnected = true;
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 2000);
  ok('R5 容器重新入文档徽标自愈回容器',
    badge.parentElement === container &&
    badge.style.position === 'absolute' &&
    vv.getProbe().badgeAnchor === 'container');
  vv.dispose();
}

// ── 徽标子节点自愈 ──
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
  const badge = badgeOf(vv);
  const title = childOf(badge, 'data-vehicle-badge-title');
  const detail = childOf(badge, 'data-vehicle-badge-detail');
  const retry = childOf(badge, 'data-vehicle-retry');
  title.remove(); detail.remove(); retry.remove();
  ok('R5 子节点被移除后徽标只剩空壳（负例成立）',
    badge.children.length === 0);
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 1000);
  const title2 = childOf(badge, 'data-vehicle-badge-title');
  const detail2 = childOf(badge, 'data-vehicle-badge-detail');
  const retry2 = childOf(badge, 'data-vehicle-retry');
  ok('R5 子节点自愈重建+文案写回+顺序恢复',
    !!title2 && !!detail2 && !!retry2 &&
    /陈旧/.test(title2.textContent) && detail2.textContent.length > 0 &&
    badge.children[0] === title2 && badge.children[1] === detail2 &&
    badge.children[2] === retry2);
  // 错父级同样自愈
  const elsewhere = fakeEl('div');
  elsewhere.isConnected = true;
  elsewhere.appendChild(detail2);
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 2000);
  ok('R5 子节点错父级自愈回徽标',
    detail2.parentElement === badge && badge.children[1] === detail2);
  vv.dispose();
}

// ── dispose 后 update 守卫 ──
{
  const scene = new realTHREE.Scene();
  const vv = createVehicleView(scene, renderer);
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 0);
  const badge = badgeOf(vv);
  vv.dispose();
  const childrenAfterDispose = scene.children.length;
  vv.update({ ego: egoLive, entities: [], freshness: 'stale', env: {} }, 1000);
  const ret = vv.updateVehicle('ego', egoLive, 'su7', { freshness: 'live' });
  const p = vv.getProbe();
  ok('R5 dispose 后 update/updateVehicle 不复活',
    ret === null && p.disposed === true &&
    Object.keys(p.vehicles).length === 0 &&
    badge.parentElement === null &&
    scene.children.length === childrenAfterDispose &&
    p.badgeConnected === false);
  vv.dispose();  // 重复 dispose 安全
}

// ── 无 id / entities 非数组计数披露 ──
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  vv.update({
    ego: egoLive,
    entities: [
      { type: 'car', x: 1, y: 0 },
      { id: '', type: 'car', x: 2, y: 0 },
      null,
      'junk',
      { id: 'n1', type: 'car', x: 10, y: 0, heading: 0, speed: 0 },
    ],
    freshness: 'live', env: {},
  }, 0);
  let p = vv.getProbe();
  ok('R5 无 id 实体计数披露不建车',
    p.dataIssues.missingIds === 4 && !!p.vehicles.n1 &&
    /无 id 实体 ×4/.test(p.badgeText));
  vv.update({ ego: egoLive, entities: { n1: {} }, freshness: 'live', env: {} }, 1000);
  p = vv.getProbe();
  ok('R5 entities 非数组计数披露',
    p.dataIssues.entitiesNotArray === 1 &&
    /entities 非数组 ×1/.test(p.badgeText));
  vv.update({ ego: egoLive, entities: null, freshness: 'live', env: {} }, 2000);
  ok('R5 entities null 视为未提供不误报',
    vv.getProbe().dataIssues.entitiesNotArray === 0);
  vv.dispose();
  const pres = vehiclePresentation({
    modelStates: [], freshness: 'live',
    dataIssues: { missingIds: 2, entitiesNotArray: 1 },
  });
  ok('R5 空场无 id/非数组仍披露（纯函数）',
    pres.showBadge && /实体数据异常 ×3/.test(pres.label) &&
    pres.dataIssues.missingIds === 2 &&
    pres.dataIssues.entitiesNotArray === 1);
}

// ── env 嵌套白名单快照 ──
{
  const env = {
    lighting: 'day', weather: 'clear', visibilityM: 20000,
    userOverride: { lighting: 'day', weather: 'clear', evil: { x: 1 } },
    nested: { weather: 'fog' }, fn: () => 1,
  };
  const snap = snapshotLightEnv(env);
  ok('R5 env 白名单快照剔除非白名单嵌套/函数',
    snap.lighting === 'day' && snap.nested === undefined &&
    snap.fn === undefined && snap.userOverride.evil === undefined &&
    snap.userOverride !== env.userOverride);
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  vv.update({ ego: { ...egoLive, lights: 0, brake: 0 }, entities: [],
    freshness: 'live', env }, 0);
  env.lighting = 'night'; env.weather = 'fog';
  env.userOverride.weather = 'fog'; env.userOverride.lighting = 'night';
  vv.update({ ego: { ...egoLive, x: 500, lights: 0x1f, brake: 0.95 },
    entities: [], freshness: 'stale', env }, 1000);
  const p = vv.getProbe();
  ok('R5 env 嵌套 mutate 不泄漏进冻结最后已知',
    p.vehicles.ego.lightEnv.lighting === 'day' &&
    p.vehicles.ego.lightEnv.weather === 'clear' &&
    p.vehicles.ego.lightEnv.userOverride.weather === 'clear' &&
    p.vehicles.ego.lightEnv.nested === undefined &&
    Object.values(p.vehicles.ego.lightState).every((v) => v === false));
  vv.dispose();
}

// ── 夜间雾联动：散射 rig + 后雾红晕 ──
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  vv.update({ ego: { ...egoLive, lights: 0x10 | 0x01, brake: 0.8 },
    entities: [], freshness: 'live',
    env: { lighting: 'night', isNight: true, weather: 'clear', visibilityM: 20000 } }, 0);
  let p = vv.getProbe();
  const clearBeam = p.vehicles.ego.rig.beamOpacity;
  ok('R5 夜间晴无后雾红晕 fogK=0',
    p.vehicles.ego.fogK === 0 &&
    (p.vehicles.ego.rig.rearFogGlowOpacity || 0) === 0 &&
    p.vehicles.ego.lightState.fog === false);
  vv.update({ ego: { ...egoLive, lights: 0x10 | 0x01 | 0x80, brake: 0.8 },
    entities: [], freshness: 'live',
    env: { lighting: 'night', isNight: true, weather: 'fog', visibilityM: 150 } }, 1000);
  p = vv.getProbe();
  ok('R5 夜间雾后雾/散射联动（fogK=1 红晕+光锥增强）',
    p.vehicles.ego.lightState.fog === true &&
    p.vehicles.ego.lightState.brake === true &&
    p.vehicles.ego.lightState.turnL === true &&
    p.vehicles.ego.fogK === 1 &&
    p.vehicles.ego.rig.rearFogGlowOpacity >= 0.5 &&
    p.vehicles.ego.rig.beamOpacity > clearBeam &&
    p.vehicles.ego.rig.spotIntensity === 240);
  vv.dispose();
}

// ── 尾灯分段刹车优先（models _setVehicleLights）──
{
  const group = new realTHREE.Group();
  const mkSeg = (name, color) => {
    const m = new realTHREE.Mesh(new realTHREE.PlaneGeometry(0.3, 0.09),
      new realTHREE.MeshBasicMaterial({ color, transparent: true, opacity: 0 }));
    m.name = name; m.visible = false; group.add(m); return m;
  };
  group.userData.rearLampSegments = {
    brakeL: mkSeg('rear_segment_brake_L', 0xff1a1a),
    brakeR: mkSeg('rear_segment_brake_R', 0xff1a1a),
    turnL: mkSeg('rear_segment_turn_L', 0xffb300),
    turnR: mkSeg('rear_segment_turn_R', 0xffb300),
  };
  const seg = group.userData.rearLampSegments;
  // 刹车+左转，转向灭相位：刹车红段恒亮，转向黄段灭
  models._setVehicleLights(group,
    { brake: true, turnL: true, turnR: false, head: true, clearance: true, fog: true },
    undefined, { blinkOn: false });
  ok('R5 刹车优先：转向灭相位刹车红段不熄',
    seg.brakeL.visible && seg.brakeL.material.opacity >= 0.9 &&
    seg.brakeL.material.color.getHex() === 0xff1a1a &&
    !seg.turnL.visible);
  // 同状态转向亮相位：红黄分段同亮可分辨
  models._setVehicleLights(group,
    { brake: true, turnL: true, turnR: false, head: true, clearance: true, fog: true },
    undefined, { blinkOn: true });
  ok('R5 刹车红/转向黄分段同亮',
    seg.brakeL.visible && seg.turnL.visible &&
    seg.turnL.material.color.getHex() === 0xffb300 &&
    !seg.turnR.visible);
  // 无刹车无雾：刹车段灭，转向段独立
  models._setVehicleLights(group,
    { brake: false, turnL: false, turnR: true, head: true, clearance: true, fog: false },
    undefined, { blinkOn: true });
  ok('R5 无刹车刹车段灭转向段独立黄闪',
    !seg.brakeL.visible && !seg.brakeR.visible && seg.turnR.visible);
  // noSignal 全灭
  models._setVehicleLights(group,
    { brake: true, turnL: true, turnR: true, head: true, clearance: true, fog: true },
    undefined, { blinkOn: true, noSignal: true });
  ok('R5 noSignal 分段全灭',
    !seg.brakeL.visible && !seg.turnL.visible && !seg.turnR.visible);
}

// ── fallback 环贴地深度遮挡 + 轮拱露出 ──
{
  const vv = createVehicleView(new realTHREE.Scene(), renderer);
  const entities = Array.from({ length: 16 }, (_, i) => ({
    id: 'n' + i, type: 'car', x: -30 + (i % 4) * 18,
    y: -18 - Math.floor(i / 4) * 14, heading: 0, speed: 0,
    steer: 0.3, lights: 0x10, brake: 0.8,
  }));
  vv.update({ ego: egoLive, entities, freshness: 'live', env: {} }, 0);
  vv.update({ ego: egoLive, entities, freshness: 'stale', env: {} }, 1000);
  const p = vv.getProbe();
  ok('R5 标记环贴地+深度遮挡（不穿车身）',
    p.vehicles.ego.markerVisible === true &&
    p.vehicles.ego.markerY <= 0.08 &&
    p.vehicles.ego.markerDepthTest === true);
  const archZ = (entry) => {
    const zs = [];
    entry.group.traverse((c) => {
      if (c.name === 'wheel_arch') zs.push(Math.abs(c.position.z));
    });
    return zs;
  };
  const egoEntry = vv.getVehicleMap().get('ego');
  const egoArch = archZ(egoEntry);
  ok('R5 详细 fallback 轮拱露出外皮（|z|≥0.93 ×4）',
    egoArch.length === 4 && egoArch.every((z) => z >= 0.93));
  const simpleId = Object.keys(p.vehicles).find(
    (k) => p.vehicles[k].simplifiedFallback);
  const simpleArch = simpleId ? archZ(vv.getVehicleMap().get(simpleId)) : [];
  ok('R5 简化 fallback 轮拱露出（×4）',
    !!simpleId && simpleArch.length === 4 &&
    simpleArch.every((z) => z >= 0.9));
  vv.dispose();
}

done();
