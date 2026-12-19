/**
 * EffectView.js — 车周动态视觉特效（制动尾光 / 双闪告警 / 旁车切入贴地警示翼 / 雨天轮胎水雾）
 *
 * 职责边界：
 *   - 全局雨丝、地面雨滴涟漪与雪花由 SkyEnv.js 统一渲染（避免重复叠加方形粒子点）
 *   - 3D 障碍物感知框与点云由 PerceptionView.js 统一渲染（移除旧头顶悬浮方块）
 *   - 本视图专注车周物理与安全告警贴地特效：
 *       1. 紧急制动车尾贴地红光晕（brake > 0.5）
 *       2. 紧急双闪光效（hazard 标志位激活）
 *       3. 旁车切入贴地双 V 警示翼（按车体航向与切入侧法线贴地放置）
 *       4. 降雨天气高速行驶双后轮水雾尾迹（仅 rain/storm 且车速 > 2 m/s）
 *
 * 所有坐标/朝向/法线偏移均走 Coord.js，所有颜色均来自 tokens.js (SCENE)。
 */

import {
  worldToThree,
  forwardENU,
  headingToRotationY,
  tangentToNormal,
  offsetAlongNormal,
  distanceENU,
  headingBetweenPoints,
} from '../math/Coord.js';
import { roadHeightAt, roadPitchAt } from '../math/RoadHeight.js';
import { SCENE } from '../theme/tokens.js';
import {
  presentationOf, finiteOr, finiteOrNull, dimensionOr,
  desaturateRgb, hexToRgb01, boundedSample, hazardLightOn,
  velocityVectorOf, entityKindOf, isParked, frameBindingOf,
  MAX_SCAN_ENTITIES,
} from './PerceptionState.js';

const BRAKE_THRESHOLD = 0.5;
const CUTIN_LATERAL_SPEED = 1.8;   // 切入预警横向速度阈值 (m/s)
const CUTIN_MAX_DIST_M = 28.0;     // 切入预警纵向/欧氏距离门限 (m)
const CUTIN_LIFT_M = 0.17;         // 贴地警示翼离地高度 (m，高于路面 0.10m 与车道线 0.14m)
const BRAKE_REAR_OFFSET_M = 2.35;  // 制动光晕相对自车中心后移距离 (m)
const BRAKE_LIFT_M = 0.16;         // 制动地面光晕离地高度 (m)
const HAZARD_HEIGHT_M = 1.62;
const FLASH_INTERVAL_MS = 500;
const WAKE_REAR_OFFSET_M = 2.15;
const WAKE_TRACK_HALF_M = 0.78;
const WAKE_LIFT_M = 0.16;          // 雨天双后轮水雾贴片离地高度 (m)
const MAX_CUTIN_WARNINGS = 6;      // 切入警示限量：只给最近/最急的 6 个

/** 材质颜色按新鲜度去饱和（原地写，零分配）。 */
function _tintMaterial(mat, hex, pres) {
  const [r, g, b] = desaturateRgb(hexToRgb01(hex), pres.saturation);
  mat.color.setRGB(r, g, b);
}

function _createSoftMistTexture() {
  if (typeof document === 'undefined') return null;
  const canvas = document.createElement('canvas');
  canvas.width = 64;
  canvas.height = 64;
  const ctx = canvas.getContext('2d');
  if (!ctx) return null;
  const grad = ctx.createRadialGradient(32, 32, 2, 32, 32, 30);
  grad.addColorStop(0.0, 'rgba(255, 255, 255, 0.90)');
  grad.addColorStop(0.45, 'rgba(220, 235, 250, 0.45)');
  grad.addColorStop(1.0, 'rgba(180, 210, 240, 0.0)');
  ctx.clearRect(0, 0, 64, 64);
  ctx.fillStyle = grad;
  ctx.beginPath();
  ctx.arc(32, 32, 30, 0, Math.PI * 2);
  ctx.fill();
  return new THREE.CanvasTexture(canvas);
}

/**
 * 构建贴地切入警示翼几何体（局部坐标系：+X 为车头前向，+Z 为切入外侧方向）
 * 包含 1 条车侧警示边条 + 2 枚指向 +Z 切入侧的贴地 V 形导流翼。
 */
function _buildCutinChevronGeometry() {
  const verts = [];
  const pushQuad = (ax, az, bx, bz, cx, cz, dx, dz) => {
    verts.push(
      ax, 0, az, bx, 0, bz, cx, 0, cz,
      ax, 0, az, cx, 0, cz, dx, 0, dz
    );
  };

  // 车侧边缘细警示条
  pushQuad(-1.05, 0.0, 1.05, 0.0, 1.05, 0.08, -1.05, 0.08);

  // 两枚并列指向 +Z（切入侧）的贴地 V 形翼标
  const centers = [-0.44, 0.44];
  for (let i = 0; i < centers.length; i++) {
    const xc = centers[i];
    const z0 = 0.16;
    const zTipOut = 0.54;
    const zTipIn = 0.38;
    // 左翼臂
    pushQuad(xc - 0.34, z0, xc - 0.19, z0, xc, zTipIn, xc, zTipOut);
    // 右翼臂
    pushQuad(xc, zTipOut, xc, zTipIn, xc + 0.19, z0, xc + 0.34, z0);
  }

  const geo = new THREE.BufferGeometry();
  geo.setAttribute('position', new THREE.BufferAttribute(new Float32Array(verts), 3));
  return geo;
}

export function createEffectView(scene) {
  const group = new THREE.Group();
  group.name = 'effectGroup';
  group.userData.vc4 = { brake: false, hazard: false, cutin: 0, wake: false };
  scene.add(group);

  const mistTex = _createSoftMistTexture();

  // 对象池：几何/材质只建一次、显隐复用。旧实现制动/双闪/切入
  // 每次触发都新建几何+材质、消失即 dispose，抖动触发时反复
  // 分配 GPU 资源。切入警示共享一份几何，材质按槽位池复用。
  const brakeGeo = new THREE.PlaneGeometry(1.7, 2.2);
  brakeGeo.rotateX(-Math.PI / 2);
  const brakeMat = new THREE.MeshBasicMaterial({
    color: SCENE.brakeGlow, map: mistTex, transparent: true, opacity: 0.35,
    side: THREE.DoubleSide, depthTest: true, depthWrite: false,
    blending: THREE.AdditiveBlending,
    polygonOffset: true, polygonOffsetFactor: -3, polygonOffsetUnits: -6,
  });
  const brakeGlow = new THREE.Mesh(brakeGeo, brakeMat);
  brakeGlow.renderOrder = 19;
  brakeGlow.visible = false;
  group.add(brakeGlow);

  const hazardGeo = new THREE.SphereGeometry(0.22, 10, 10);
  const hazardMat = new THREE.MeshBasicMaterial({
    color: SCENE.hazardOrange, transparent: true, opacity: 0.75,
    depthTest: true, depthWrite: false,
  });
  const hazardFlash = new THREE.Mesh(hazardGeo, hazardMat);
  hazardFlash.visible = false;
  group.add(hazardFlash);

  const cutinGeo = _buildCutinChevronGeometry();
  const cutinPool = [];   // [{ mesh, mat, id }]
  for (let i = 0; i < MAX_CUTIN_WARNINGS; i++) {
    const mat = new THREE.MeshBasicMaterial({
      color: SCENE.cutinChevron, transparent: true, opacity: 0.72,
      side: THREE.DoubleSide, depthTest: true, depthWrite: false,
      polygonOffset: true, polygonOffsetFactor: -3, polygonOffsetUnits: -6,
    });
    const mesh = new THREE.Mesh(cutinGeo, mat);
    mesh.renderOrder = 23;
    mesh.visible = false;
    group.add(mesh);
    cutinPool.push({ mesh, mat, id: null });
  }

  // 降雨天气双后轮柔和雾化水花贴片（不与 SkyEnv 全局雨丝冲突）
  const wakeGroup = new THREE.Group();
  wakeGroup.visible = false;
  const wakeGeo = new THREE.PlaneGeometry(1.9, 0.65);
  wakeGeo.rotateX(-Math.PI / 2);
  const wakeMat = new THREE.MeshBasicMaterial({
    color: SCENE.sprayMist,
    map: mistTex,
    transparent: true,
    opacity: 0.20,
    depthTest: true,
    depthWrite: false,
    side: THREE.DoubleSide,
    polygonOffset: true,
    polygonOffsetFactor: -3,
    polygonOffsetUnits: -6,
  });
  const wakeLeft = new THREE.Mesh(wakeGeo, wakeMat);
  const wakeRight = new THREE.Mesh(wakeGeo, wakeMat);
  wakeGroup.add(wakeLeft);
  wakeGroup.add(wakeRight);
  group.add(wakeGroup);

  function _clearDynamicPools() {
    brakeGlow.visible = false;
    hazardFlash.visible = false;
    for (const slot of cutinPool) { slot.mesh.visible = false; slot.id = null; }
  }

  function clear() {
    _clearDynamicPools();
    wakeGroup.visible = false;
  }

  function dispose() {
    _clearDynamicPools();
    group.remove(wakeGroup);
    wakeGeo.dispose();
    wakeMat.dispose();
    group.remove(brakeGlow);
    brakeGeo.dispose();
    brakeMat.dispose();
    group.remove(hazardFlash);
    hazardGeo.dispose();
    hazardMat.dispose();
    for (const slot of cutinPool) {
      group.remove(slot.mesh);
      slot.mat.dispose();
    }
    cutinPool.length = 0;
    cutinGeo.dispose();
    mistTex?.dispose?.();
    scene.remove(group);
  }

  /** 紧急制动车尾贴地柔和红光晕（最后已知制动态，stale 时降级保留） */
  function _updateBrakeGlow(ego, store, pres) {
    const brakeRaw = finiteOrNull(ego.brake);
    const brake = brakeRaw === null ? null
      : Math.max(0, Math.min(2, brakeRaw)); // 制动域钳制，腐蚀大值不撑爆光晕
    if (brake === null || brake <= BRAKE_THRESHOLD) {
      brakeGlow.visible = false;
      return;
    }
    // heading 缺失不编造朝北（R3）：车尾位置无从判定，隐藏光晕。
    const heading = finiteOrNull(ego.heading);
    if (heading === null) { brakeGlow.visible = false; return; }
    brakeGlow.visible = true;
    const [fx, fy] = forwardENU(heading);
    const rearEnuX = ego.x - fx * BRAKE_REAR_OFFSET_M;
    const rearEnuY = ego.y - fy * BRAKE_REAR_OFFSET_M;
    const egoZ = finiteOrNull(ego.z);
    const groundZ = egoZ !== null ? egoZ
      : roadHeightAt(store, rearEnuX, rearEnuY, egoZ ?? undefined);
    const slopePitch = roadPitchAt(store, rearEnuX, rearEnuY, heading, groundZ);
    const [bx, by, bz] = worldToThree(rearEnuX, rearEnuY, groundZ + BRAKE_LIFT_M);
    brakeGlow.position.set(bx, by, bz);
    brakeGlow.rotation.set(0, headingToRotationY(heading), slopePitch);
    const intensity = Math.min(1.0, brake / 1.5);
    _tintMaterial(brakeMat, SCENE.brakeGlow, pres);
    brakeMat.opacity = (0.18 + intensity * 0.34) * pres.opacity;
    const sc = 0.75 + intensity * 0.45;
    brakeGlow.scale.set(sc, 1.0, sc);
  }

  /** 紧急双闪光效；非 live 冻结闪烁相位（稳态弱光，不假活） */
  function _updateHazardFlash(ego, store, now, pres) {
    // 位掩码域校验：只认 [0,255] 整数，4.5/-4/260/'4' 不点亮双闪。
    const isHazard = hazardLightOn(ego.lights);
    if (!isHazard) {
      hazardFlash.visible = false;
      return;
    }
    hazardFlash.visible = true;
    const flashOn = pres.animate
      ? Math.floor(finiteOr(now, 0) / FLASH_INTERVAL_MS) % 2 === 0
      : false;
    const egoZ = finiteOrNull(ego.z);
    const groundZ = egoZ !== null ? egoZ
      : roadHeightAt(store, ego.x, ego.y, egoZ ?? undefined);
    const [tx, ty, tz] = worldToThree(ego.x, ego.y, groundZ + HAZARD_HEIGHT_M);
    hazardFlash.position.set(tx, ty, tz);
    const hs = flashOn ? 1.0 : 0.55;
    hazardFlash.scale.set(hs, hs, hs);
    _tintMaterial(hazardMat, flashOn ? SCENE.hazardOrange : SCENE.hazardYellow, pres);
    hazardMat.opacity = (flashOn ? 0.72 : 0.30) * pres.opacity;
  }

  /** 旁车切入贴地双 V 警示翼：先收集候选按紧迫度排序限量 6 个，
   * 再填对象池槽位；非 live 脉冲冻结为稳态弱警示。 */
  function _updateCutinWarning(store, now, pres) {
    const ego = store.ego;
    // ego heading 缺失：横向轴无从判定，不编造朝北触发假切入。
    const egoHeading = finiteOrNull(ego.heading);
    if (egoHeading === null) {
      for (const slot of cutinPool) { slot.mesh.visible = false; slot.id = null; }
      return;
    }
    const [efx, efy] = forwardENU(egoHeading);
    const [egoFwdX, , egoFwdZ] = worldToThree(efx, efy, 0);
    const [egoNormX, egoNormZ] = tangentToNormal(egoFwdX, egoFwdZ);

    const phase = ((finiteOr(now, 0)) % 700) / 700;
    const tri = 1.0 - Math.abs(2.0 * phase - 1.0);
    const smoothPulse = pres.animate ? tri * tri * (3.0 - 2.0 * tri) : 0.35;

    const cands = [];
    // 入口有界抽样再排序；坐标/速度只用清洗值，null/''/true/
    // 数字串实体丢弃不落原点触发假切入警示。
    const entities = boundedSample(store.entities, MAX_SCAN_ENTITIES);
    for (let i = 0; i < entities.length; i++) {
      const ent = entities[i];
      // kind 单处判读 + parked 只认布尔 true（R4）：raw type
      // ' Ego ' 不漏、parked='false' 字符串不误杀行驶车辆。
      const kind = entityKindOf(ent);
      if (!ent || kind === 'ego' || kind === 'tl' || isParked(ent)) continue;
      const entX = finiteOrNull(ent.x);
      const entY = finiteOrNull(ent.y);
      if (entX === null || entY === null) continue;
      const dist = distanceENU(ego.x, ego.y, entX, entY);
      if (!Number.isFinite(dist) || dist > CUTIN_MAX_DIST_M) continue;
      // vx/vy 域校验（R3）：向量字段只要出现就必须过域——半缺失/
      // 腐蚀/千米每秒级越界一律丢弃该候选，不回退编造、不用
      // 越界横向速度触发假切入。完全无向量时才用 heading×speed，
      // 且 heading 缺失同样丢弃（不编造朝北）。
      const hasVelField = (ent.vx !== undefined && ent.vx !== null)
        || (ent.vy !== undefined && ent.vy !== null);
      const vel = velocityVectorOf(ent);
      if (hasVelField && !vel) continue;
      let entHeading = finiteOrNull(ent.heading);
      let vx; let vy;
      if (vel) {
        // 向量路径不依赖 speed（R4）：无 speed/ speed 腐蚀的
        // 感知目标凭合法 vx/vy 判切入；零向量是真实静止证据，
        // 不许回退 heading×speed 编造横向速度（零向量不回退）。
        vx = vel.vx; vy = vel.vy;
        if (vel.speed <= 1e-3) continue;
        if (entHeading === null) {
          // 朝向由真实速度向量导出（非编造）：警示翼贴车侧方向。
          entHeading = headingBetweenPoints(0, 0, vx, vy);
        }
      } else {
        // 无向量才 heading×speed；倒车切入（R4）：负 speed 是
        // 真实倒车证据，域 [-30,-0.5]∪[0.5,80]，不许按前进编造。
        const speed = finiteOrNull(ent.speed);
        if (entHeading === null || speed === null
            || Math.abs(speed) < 0.5 || speed > 80 || speed < -30) continue;
        const [hfx, hfy] = forwardENU(entHeading);
        vx = hfx * speed; vy = hfy * speed;
      }
      const [nfx, nfy] = forwardENU(entHeading);
      const [tvx, , tvz] = worldToThree(vx, vy, 0);
      const lateralVel = tvx * egoNormX + tvz * egoNormZ;
      if (!Number.isFinite(lateralVel) || Math.abs(lateralVel) < CUTIN_LATERAL_SPEED) continue;
      cands.push({ ent, entX, entY, dist, entHeading, nfx, nfy, lateralVel,
        urgency: dist - Math.abs(lateralVel) * 4 });
    }
    cands.sort((a, b) => a.urgency - b.urgency);

    for (let i = 0; i < cutinPool.length; i++) {
      const slot = cutinPool[i];
      const cand = cands[i];
      if (!cand) { slot.mesh.visible = false; slot.id = null; continue; }
      const { ent, entX, entY, entHeading, nfx, nfy, lateralVel } = cand;
      slot.id = ent.id ?? null;
      slot.mesh.visible = true;
      const [fwdX, , fwdZ] = worldToThree(nfx, nfy, 0);
      const [normX, normZ] = tangentToNormal(fwdX, fwdZ);
      const cutSignEgo = lateralVel >= 0 ? 1 : -1;
      const cutDirX = cutSignEgo * egoNormX;
      const cutDirZ = cutSignEgo * egoNormZ;
      const sideSign = (cutDirX * normX + cutDirZ * normZ) >= 0 ? 1 : -1;
      const entZ = finiteOrNull(ent.z);
      const egoZ = finiteOrNull(ego.z);
      const entGroundZ = entZ !== null ? entZ
        : roadHeightAt(store, entX, entY, egoZ ?? undefined);
      const slopePitch = roadPitchAt(store, entX, entY, entHeading, entGroundZ);
      const [cx, cy, cz] = worldToThree(entX, entY, entGroundZ + CUTIN_LIFT_M);
      const halfW = dimensionOr(ent.width, 2.0, 10) * 0.5;
      const [px, , pz] = offsetAlongNormal(cx, cz, normX, normZ, sideSign * (halfW + 0.14));
      slot.mesh.position.set(px, cy, pz);
      slot.mesh.rotation.set(0, headingToRotationY(entHeading), slopePitch);
      slot.mesh.scale.set(1.0, 1.0, sideSign);
      _tintMaterial(slot.mat, SCENE.cutinChevron, pres);
      slot.mat.opacity = (0.42 + 0.44 * smoothPulse) * pres.opacity;
    }
  }

  /** 雨天双后轮柔和雾化尾迹（仅在 rain/storm 且车速 > 2 m/s 时显示） */
  function _updateWeatherWake(ego, store, pres) {
    const weather = store.env && store.env.weather;
    const isRain = (weather === 'rain' || weather === 'storm');
    // speed/heading 缺失不编造（R3）：无速度不喷雾、无朝向不定位。
    const speedRaw = finiteOrNull(ego.speed);
    const heading = finiteOrNull(ego.heading);
    const speed = speedRaw === null ? null
      : Math.min(80, Math.abs(speedRaw));

    // 水雾是运动特效：非 live 直接隐藏，不给静止的最后已知画面加动感。
    if (!isRain || speed === null || speed <= 2.0 || heading === null
        || !pres.animate) {
      wakeGroup.visible = false;
      return;
    }

    wakeGroup.visible = true;
    const [fx, fy] = forwardENU(heading);
    const rearEnuX = ego.x - fx * WAKE_REAR_OFFSET_M;
    const rearEnuY = ego.y - fy * WAKE_REAR_OFFSET_M;
    const egoZ = finiteOrNull(ego.z);
    const groundZ = egoZ !== null ? egoZ
      : roadHeightAt(store, rearEnuX, rearEnuY, egoZ ?? undefined);
    const [rx, ry, rz] = worldToThree(rearEnuX, rearEnuY, groundZ + WAKE_LIFT_M);

    const [fwdX, , fwdZ] = worldToThree(fx, fy, 0);
    const [normX, normZ] = tangentToNormal(fwdX, fwdZ);
    const [lx, , lz] = offsetAlongNormal(rx, rz, normX, normZ, -WAKE_TRACK_HALF_M);
    const [rtx, , rtz] = offsetAlongNormal(rx, rz, normX, normZ, WAKE_TRACK_HALF_M);

    const rotY = headingToRotationY(heading);
    const slopePitch = roadPitchAt(store, rearEnuX, rearEnuY, heading, groundZ);
    const lenScale = Math.min(1.8, 0.7 + speed * 0.045);

    wakeLeft.position.set(lx, ry, lz);
    wakeLeft.rotation.set(0, rotY, slopePitch);
    wakeLeft.scale.set(lenScale, 1.0, 1.0);

    wakeRight.position.set(rtx, ry, rtz);
    wakeRight.rotation.set(0, rotY, slopePitch);
    wakeRight.scale.set(lenScale, 1.0, 1.0);

    _tintMaterial(wakeMat, SCENE.sprayMist, pres);
    wakeMat.opacity = Math.min(0.28, 0.05 + speed * 0.012) * pres.opacity;
  }

  function update(store, now = 0) {
    const pres = presentationOf(store);
    if (!store || !store.ego
        || finiteOrNull(store.ego.x) === null
        || finiteOrNull(store.ego.y) === null) {
      // 无自车数据时清掉全部特效，不留上一帧残影假活。
      _clearDynamicPools();
      wakeGroup.visible = false;
      return;
    }
    _updateBrakeGlow(store.ego, store, pres);
    _updateHazardFlash(store.ego, store, now, pres);
    _updateCutinWarning(store, now, pres);
    _updateWeatherWake(store.ego, store, pres);
    // 探针绑定（R3）：特效可见计数挂 group.userData 供截图核对。
    group.userData.vc4 = {
      brake: brakeGlow.visible,
      hazard: hazardFlash.visible,
      cutin: cutinPool.filter((slot) => slot.mesh.visible).length,
      cutinIds: cutinPool.filter((slot) => slot.mesh.visible)
        .map((slot) => slot.id),
      wake: wakeGroup.visible,
      ...frameBindingOf(store, pres),
    };
  }

  return { update, clear, dispose };
}
