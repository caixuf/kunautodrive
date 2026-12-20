/**
 * VehicleView.js — 车辆 3D 渲染 + 动画
 *
 * P2 画质升级：
 *   - glTF 车辆：遍历 mesh 把车身材质升级为 MeshPhysicalMaterial（envMap 反射 + clearcoat）
 *   - 程序化 fallback：MeshPhysicalMaterial 清漆替代 MeshStandardMaterial
 *   - PMREMGenerator 生成环境反射贴图
 *
 * 两套渲染路径：
 *   1. glTF 模型（models/*.gltf）—— 优先，加载失败回退到 2
 *   2. 程序化 fallback（utils._buildSedan 等）—— 兼容 /api/topology 无 model 字段
 *
 * Layer 树驱动：rootLayer.update(store, now) → 创建/更新车辆 + 每帧动画
 * （车轮转向/滚动、方向盘、刹车灯/转向灯/大灯控制）
 */

import {
  deriveLightState, isEmergencyBrake, isReverseLight,
} from './VehicleLights.js';
import { getStdMaterial } from '../core/AssetFactory.js';
import { SCENE } from '../theme/tokens.js';
import { initModelCache, getModel, getModelState, subscribeModelState,
  hasModel, reportEgoRenderedModel,
  _setVehicleLights, _relinkWheelUserData } from '../../models.js';
import { _buildSedan, _buildObstacle } from '../../utils.js';
import {
  clampSteer, clampSpeed, finiteNumber, freshnessAnimates,
  sanitizePose, vehiclePresentation, FROZEN_DIM_FACTOR,
} from './VehicleState.js';
import { freshnessOf, hasFreshnessSignal } from './FreshnessState.js';
import { worldToThree, headingToRotationY, forwardENU } from '../math/Coord.js';
import { roadHeightAt, roadPitchAt } from '../math/RoadHeight.js';

// ═══════════════════════════════════════════════════════════
// createVehicleLights — THREE 灯光网格工厂（原在 VehicleLights.js，
// 移到此处以保持 VehicleLights.js 零 THREE 依赖，供 Node 单元测试）
// ═══════════════════════════════════════════════════════════

const LIGHT_OFF = new THREE.Color(0x111111);
const LIGHT_BRAKE_ON = new THREE.Color(0xff0000);
const LIGHT_TURN_ON = new THREE.Color(0xffb300);  // 转向黄（R5 与刹车红分段可辨）
const LIGHT_HEAD_ON = new THREE.Color(0xffffcc);
const LIGHT_FOG_ON = new THREE.Color(0xffea66);
const LIGHT_CLEARANCE_ON = new THREE.Color(0xffeedd);

// 车辆接地偏移：车辆模型原点=路面(y=0，轮子下缘≈0)，而渲染路面画在
// RoadView.Y_ROAD=0.10（车道线/边线防 z-fight 的微抬升）。车辆 y 取所在位置
// 的道路高度(roadHeightAt) + 此偏移，保证匝道/高架高度变化时仍贴合渲染路面。
export const VEHICLE_GROUND_Y = 0.10;

const BRAKE_Y = 0.55;      // 尾灯高度
const BRAKE_X = -2.05;     // 车尾（X-forward）
const BRAKE_Z = 0.65;      // 左右间距
const TURN_X = -2.08;
const TURN_FRONT_Y = 0.68;
const TURN_REAR_Y = 0.72;
const TURN_Z = 0.78;
const HEAD_Y = 0.45;       // 前灯高度
const HEAD_X = 2.12;       // 车头
const HEAD_Z = 0.62;

const GEO_RECT = new THREE.PlaneGeometry(0.18, 0.10);
const GEO_BRAKE = new THREE.PlaneGeometry(0.10, 0.06);  // 刹车灯：窄条不占视觉
const GEO_TURN  = new THREE.PlaneGeometry(0.22, 0.12);  // 转向灯：更大更醒目
const GEO_HEAD  = new THREE.PlaneGeometry(0.26, 0.14);  // 近光灯：宽大明显
// 共享几何标记：所有车辆灯片复用，单车 dispose 不许误杀（V-C3 边界）。
[GEO_RECT, GEO_BRAKE, GEO_TURN, GEO_HEAD].forEach((g) => {
  g.userData = g.userData || {};
  g.userData.sharedResource = true;
});

function _makeRectMesh(geo, color, x, y, z) {
  const mat = new THREE.MeshBasicMaterial({
    color,
    side: THREE.DoubleSide,
    transparent: true,
    opacity: 0.95,
    depthWrite: false,
    blending: THREE.AdditiveBlending,
  });
  const m = new THREE.Mesh(geo, mat);
  // Vehicles are X-forward in the shared ENU/THREE contract; place the
  // rectangular light on the front/rear YZ face rather than the old Z face.
  m.rotation.y = Math.PI / 2;
  m.position.set(x, y, z);
  m.renderOrder = 14;
  return m;
}

function _findTurnAnchor(vehicleGroup, names, fallback) {
  let node = null;
  if (vehicleGroup && vehicleGroup.traverse) {
    vehicleGroup.traverse((child) => {
      if (!node && names.includes(child.name)) node = child;
    });
  }
  if (!node || !node.position) return fallback;
  const outward = node.position.x >= 0 ? 0.12 : -0.12;
  return { x: node.position.x + outward, y: node.position.y };
}

let _headlightCarpetTex = null;
function getHeadlightCarpetTexture() {
  if (_headlightCarpetTex) return _headlightCarpetTex;
  if (typeof document === 'undefined' || !document.createElement) return null;
  const canvas = document.createElement('canvas');
  canvas.width = 512;
  canvas.height = 512;
  const ctx = canvas.getContext('2d');
  ctx.fillStyle = '#000000';
  ctx.fillRect(0, 0, 512, 512);

  // 双透镜近光聚光核心：左右完全对称（同 y/半径/色标），
  // 旧 ECE Z 型左低右高在追尾机位读成光毯偏斜/不对称，已收敛。
  const lamp = (cx) => {
    const g = ctx.createRadialGradient(cx, 132, 0, cx, 132, 248);
    g.addColorStop(0.0, 'rgba(255, 255, 255, 0.92)');
    g.addColorStop(0.18, 'rgba(255, 250, 240, 0.82)');
    g.addColorStop(0.45, 'rgba(240, 245, 255, 0.48)');
    g.addColorStop(0.75, 'rgba(220, 235, 255, 0.16)');
    g.addColorStop(1.0, 'rgba(0, 0, 0, 0.0)');
    ctx.fillStyle = g;
    ctx.beginPath();
    ctx.arc(cx, 132, 248, 0, Math.PI * 2);
    ctx.fill();
  };
  lamp(180);
  lamp(332);  // 512-180，镜像对称

  const gSpread = ctx.createRadialGradient(256, 96, 10, 256, 128, 330);
  gSpread.addColorStop(0.0, 'rgba(255, 255, 255, 0.62)');
  gSpread.addColorStop(0.35, 'rgba(245, 248, 255, 0.34)');
  gSpread.addColorStop(0.70, 'rgba(200, 220, 255, 0.10)');
  gSpread.addColorStop(1.0, 'rgba(0, 0, 0, 0.0)');
  ctx.fillStyle = gSpread;
  ctx.beginPath();
  ctx.arc(256, 128, 330, 0, Math.PI * 2);
  ctx.fill();

  // 四边羽化：destination-in 径向蒙版把光毯边缘收进路面，
  // 不留矩形贴图硬边（小窗/夜间最明显）。
  ctx.globalCompositeOperation = 'destination-in';
  const feather = ctx.createRadialGradient(256, 256, 60, 256, 256, 360);
  feather.addColorStop(0.0, 'rgba(0,0,0,1)');
  feather.addColorStop(0.62, 'rgba(0,0,0,0.92)');
  feather.addColorStop(0.88, 'rgba(0,0,0,0.35)');
  feather.addColorStop(1.0, 'rgba(0,0,0,0)');
  ctx.fillStyle = feather;
  ctx.fillRect(0, 0, 512, 512);
  ctx.globalCompositeOperation = 'source-over';

  _headlightCarpetTex = new THREE.CanvasTexture(canvas);
  _headlightCarpetTex.userData = { sharedResource: true };
  return _headlightCarpetTex;
}

let _headlightFlareTex = null;
function getHeadlightFlareTexture() {
  if (_headlightFlareTex) return _headlightFlareTex;
  if (typeof document === 'undefined' || !document.createElement) return null;
  const canvas = document.createElement('canvas');
  canvas.width = 128;
  canvas.height = 128;
  const ctx = canvas.getContext('2d');
  const g = ctx.createRadialGradient(64, 64, 0, 64, 64, 64);
  g.addColorStop(0.0, 'rgba(255, 255, 255, 1.0)');
  g.addColorStop(0.15, 'rgba(255, 252, 245, 0.90)');
  g.addColorStop(0.40, 'rgba(210, 235, 255, 0.45)');
  g.addColorStop(0.70, 'rgba(150, 190, 255, 0.15)');
  g.addColorStop(1.0, 'rgba(0, 0, 0, 0.0)');
  ctx.fillStyle = g;
  ctx.beginPath();
  ctx.arc(64, 64, 64, 0, Math.PI * 2);
  ctx.fill();
  _headlightFlareTex = new THREE.CanvasTexture(canvas);
  _headlightFlareTex.userData = { sharedResource: true };
  return _headlightFlareTex;
}

let _headlightBeamTex = null;
function getHeadlightBeamTexture() {
  if (_headlightBeamTex) return _headlightBeamTex;
  if (typeof document === 'undefined' || !document.createElement) return null;
  const canvas = document.createElement('canvas');
  canvas.width = 256;
  canvas.height = 64;
  const ctx = canvas.getContext('2d');
  const g = ctx.createLinearGradient(0, 0, 256, 0);
  g.addColorStop(0.0, 'rgba(255, 255, 255, 1.0)');
  g.addColorStop(0.08, 'rgba(255, 250, 245, 0.90)');
  g.addColorStop(0.35, 'rgba(230, 242, 255, 0.55)');
  g.addColorStop(0.70, 'rgba(180, 215, 255, 0.20)');
  g.addColorStop(1.0, 'rgba(0, 0, 0, 0.0)');
  ctx.fillStyle = g;
  ctx.fillRect(0, 0, 256, 64);
  _headlightBeamTex = new THREE.CanvasTexture(canvas);
  _headlightBeamTex.userData = { sharedResource: true };
  return _headlightBeamTex;
}

/** 为车辆模型创建灯光网格组。
 *  @param {THREE.Group} vehicleGroup 车辆模型根节点
 *  @param {{brake?: boolean, turn?: boolean, head?: boolean}} options
 *  @returns {{group: THREE.Group, update: (v: object) => void}} */
function createVehicleLights(vehicleGroup, options = {}) {
  const group = new THREE.Group();
  const showBrakeOverlay = options.brake !== false;
  const showTurnOverlay = options.turn !== false;
  const showHeadOverlay = options.head !== false;
  const frontTurn = _findTurnAnchor(vehicleGroup,
    ['Light', 'Light.002', 'Light002', 'LightGlass.004', 'LightGlass004'],
    { x: HEAD_X + 0.12, y: TURN_FRONT_Y });
  const rearTurn = _findTurnAnchor(vehicleGroup,
    ['Light.003', 'Light003', 'LightGlass'],
    { x: TURN_X - 0.12, y: TURN_REAR_Y });

  const isSu7 = (vehicleGroup && vehicleGroup.userData && vehicleGroup.userData.modelType === 'su7');
  const anchors = (vehicleGroup && vehicleGroup.userData &&
    vehicleGroup.userData.lightAnchors) || {};
  const headX = finiteNumber(anchors.headX, isSu7 ? 2.28 : HEAD_X);
  const headY = finiteNumber(anchors.headY, isSu7 ? 0.70 : HEAD_Y);
  const headZ = finiteNumber(anchors.headZ, isSu7 ? 0.72 : HEAD_Z);
  const brakeX = finiteNumber(anchors.brakeX, BRAKE_X);
  const brakeY = finiteNumber(anchors.brakeY, BRAKE_Y);
  const brakeZ = finiteNumber(anchors.brakeZ, BRAKE_Z);
  const turnZ = finiteNumber(anchors.turnZ, TURN_Z);
  const turnFrontX = finiteNumber(anchors.turnFrontX, frontTurn.x);
  const turnRearX = finiteNumber(anchors.turnRearX, rearTurn.x);
  const turnY = finiteNumber(anchors.turnY, frontTurn.y);

  // In the shared X-forward frame, left is -Z and right is +Z. Keep each
  // pair on the same front/rear face; the previous wiring swapped X/Z and
  // put one brake/turn/head lamp at the wrong end of the car.
  const brakeL = _makeRectMesh(GEO_BRAKE, LIGHT_OFF, brakeX, brakeY, -brakeZ);
  const brakeR = _makeRectMesh(GEO_BRAKE, LIGHT_OFF, brakeX, brakeY,  brakeZ);
  const turnFL = _makeRectMesh(GEO_TURN, LIGHT_OFF, turnFrontX, turnY, -turnZ);
  const turnFR = _makeRectMesh(GEO_TURN, LIGHT_OFF, turnFrontX, turnY,  turnZ);
  const turnRL = _makeRectMesh(GEO_TURN, LIGHT_OFF, turnRearX, turnY, -turnZ);
  const turnRR = _makeRectMesh(GEO_TURN, LIGHT_OFF, turnRearX, turnY,  turnZ);
  const headL  = _makeRectMesh(GEO_HEAD, LIGHT_OFF, headX, headY, -headZ);
  const headR  = _makeRectMesh(GEO_HEAD, LIGHT_OFF, headX, headY,  headZ);
  const reverseL = _makeRectMesh(GEO_BRAKE, LIGHT_OFF, brakeX, brakeY - 0.12, -brakeZ * 0.7);
  const reverseR = _makeRectMesh(GEO_BRAKE, LIGHT_OFF, brakeX, brakeY - 0.12,  brakeZ * 0.7);

  // 熄灯时隐藏，避免暗色灯片显示为车身边缘的黑方块
  brakeL.visible = brakeR.visible = false;
  turnFL.visible = turnFR.visible = turnRL.visible = turnRR.visible = false;
  headL.visible = headR.visible = false;
  reverseL.visible = reverseR.visible = false;

  group.add(brakeL, brakeR, turnFL, turnFR, turnRL, turnRR, headL, headR, reverseL, reverseR);

  let lastBlinkOn = true;  // 冻结时保留最后闪烁相位，不强制常亮
  return {
    group,
    update(v, nowMs, env, presentation) {
      // stale/disconnected/unknown：冻结闪烁、灯光降为静态低亮度最后已知，
      // 不许转向灯继续闪出“活着”的假象（F0-C3 五态口径）。
      const blink = !presentation || presentation.blink !== false;
      const dim = !!(presentation && presentation.dimLights);
      const dimK = dim ? FROZEN_DIM_FACTOR : 1;
      const s = deriveLightState(v.lights, v.brake, env);
      const isEmerg = isEmergencyBrake(v.brake);
      const blinkFreq = isEmerg ? 4.0 : 1.5;
      let blinkOn;
      if (!blink) {
        blinkOn = (presentation && typeof presentation.blinkOn === 'boolean')
          ? presentation.blinkOn : lastBlinkOn;
      } else if (nowMs === undefined ||
          typeof nowMs !== 'number' || !Number.isFinite(nowMs)) {
        blinkOn = true;
        lastBlinkOn = blinkOn;
      } else {
        blinkOn = (((nowMs / 1000) * blinkFreq) % 1) < 0.5;
        lastBlinkOn = blinkOn;
      }

      // 刹车与示廓尾灯：刹车亮红(opacity 1.0)，示廓/大灯开启时常亮(opacity 0.45 示位红)
      const isTail = s.clearance || s.head || s.fog;
      brakeL.visible = showBrakeOverlay && (s.brake || isTail);
      brakeR.visible = showBrakeOverlay && (s.brake || isTail);
      brakeL.material.color.copy(LIGHT_BRAKE_ON);
      brakeR.material.color.copy(LIGHT_BRAKE_ON);
      brakeL.material.opacity = (s.brake ? 1.0 : 0.45) * dimK;
      brakeR.material.opacity = (s.brake ? 1.0 : 0.45) * dimK;

      // 转向黄段与刹车红段是独立灯片（分段）：刹车优先——
      // 刹车+转向同侧时红段恒亮不随转向相位熄灭，黄段独立闪。
      // 转向灯 / 急刹高频双闪
      const emergencyFlash = blink && isEmerg && blinkOn;
      const turnL = showTurnOverlay && (emergencyFlash || (s.turnL && blinkOn));
      const turnR = showTurnOverlay && (emergencyFlash || (s.turnR && blinkOn));
      turnFL.visible = turnRL.visible = turnL;
      turnFR.visible = turnRR.visible = turnR;
      turnFL.material.color.copy(LIGHT_TURN_ON);
      turnFR.material.color.copy(LIGHT_TURN_ON);
      turnRL.material.color.copy(LIGHT_TURN_ON);
      turnRR.material.color.copy(LIGHT_TURN_ON);
      turnFL.material.opacity = turnFR.material.opacity = 0.95 * dimK;
      turnRL.material.opacity = turnRR.material.opacity = 0.95 * dimK;

      // 倒车白灯
      const reversing = isReverseLight(v.speed, v.gear, v.lights);
      reverseL.visible = reversing;
      reverseR.visible = reversing;
      if (reversing) {
        reverseL.material.color.copy(LIGHT_HEAD_ON);
        reverseR.material.color.copy(LIGHT_HEAD_ON);
        reverseL.material.opacity = 0.95 * dimK;
        reverseR.material.opacity = 0.95 * dimK;
      }

      // 前大灯：近光高亮璀璨白光(0xfffaee, opacity 0.95)，示廓开启时微光(0.40)
      const isHeadOn = s.head || s.clearance;
      headL.visible = showHeadOverlay && isHeadOn;
      headR.visible = showHeadOverlay && isHeadOn;
      headL.material.color.copy(s.head ? LIGHT_HEAD_ON : LIGHT_CLEARANCE_ON);
      headR.material.color.copy(s.head ? LIGHT_HEAD_ON : LIGHT_CLEARANCE_ON);
      headL.material.opacity = (s.head ? 0.95 : 0.40) * dimK;
      headR.material.opacity = (s.head ? 0.95 : 0.40) * dimK;
    }
  };
}

// ═══════════════════════════════════════════════════════════
// 车漆参数（MeshPhysicalMaterial）
// ═══════════════════════════════════════════════════════════

const PAINT_CLEARCOAT = 0.9;
const PAINT_CLEARCOAT_ROUGHNESS = 0.15;
const PAINT_ROUGHNESS = 0.35;
const PAINT_METALNESS = 0.15;
const ENVMAP_INTENSITY = 0.9;

const BODY_KEYWORDS = ['body', 'car', 'paint', 'chassis', 'body_', 'Body', 'Chassis', 'CAR', 'Paint', 'Car', 'mesh_'];

/* ── NPC 车型与车漆多样化（2026-12-09 建模改进）────────────────────────
 * 此前所有 NPC 的 type 都是 'car'，models.js 的 getModel('car') 一律映射到
 * sedan —— 于是镜头里是一排同款同色的白模复制品。改法：
 *   - 车型：按 entity id 做**稳定哈希**，分配到已有的 sedan / suv / truck
 *     三种真实资产（形态本就不同：轿车 / 越野 / 带货箱的货车）；
 *   - 车漆：按 id 从色板里选一种，逐车独立材质（getModel 已逐实例克隆材质，
 *     不会污染缓存原型）；
 *   - 同一 id 永远得到同一款车与同一颜色，不会每帧跳变；
 *   - 自车（su7 授权模型）完全不受影响，这里显式排除。
 */
const NPC_PAINT_COLORS = SCENE.npcPaint; // 色板单源 tokens.js
// 城区车流以轿车为主，SUV 次之，货车少量 —— 比例接近真实街道
const NPC_MODEL_MIX = [
  'sedan', 'sedan', 'sedan', 'sedan', 'sedan', 'sedan',
  'suv', 'suv', 'truck',
];

/** FNV-1a 稳定哈希：同一 id 恒得同一结果（跨会话、跨帧都稳定）。 */
function _stableHash(str) {
  let h = 2166136261 >>> 0;
  for (let i = 0; i < str.length; i++) {
    h ^= str.charCodeAt(i);
    h = Math.imul(h, 16777619) >>> 0;
  }
  return h >>> 0;
}

/** NPC 车型解析：'car' → 稳定分配的 sedan/suv/truck（停放车排除 truck）；其它类型原样返回。 */
function _resolveNpcModelType(id, type, parked) {
  if (type !== 'car') return type;
  const resolved = NPC_MODEL_MIX[_stableHash('npc:' + String(id)) % NPC_MODEL_MIX.length];
  /* 停放车（parked_fixed）真值长 4.6m、垂直车位长 5.3m：哈希分到
   * truck（glTF 7.5m / fallback 7.0m）时车身必然探出车位、压过
   * 行车道边线（2026-12-20 park_to_park_city B1 实测 id=3 命中）。
   * 停放车只许 sedan/suv（≤4.8m，车位内留 ≥0.25m 余量）。 */
  if (parked === true && resolved === 'truck') return 'sedan';
  return resolved;
}

/** 给 NPC 整车件上独立车漆色（只改车漆材质，玻璃/轮胎/灯具不动）。 */
function _applyNpcPaint(scene, id, type) {
  if (type === 'su7' || type === 'pedestrian') return;
  const color = NPC_PAINT_COLORS[_stableHash('paint:' + String(id)) % NPC_PAINT_COLORS.length];
  scene.traverse((child) => {
    if (!child.isMesh || !child.material) return;
    if (_isLightMesh(child)) return;
    const mats = Array.isArray(child.material) ? child.material : [child.material];
    for (const m of mats) {
      if (!m || !m.color) continue;
      const matName = (m.name || '').toLowerCase();
      const isPaintMat = matName.indexOf('paint') >= 0;
      if (!isPaintMat && !_isBodyMesh(child)) continue;
      m.color.setHex(color);
    }
  });
}

// ═══════════════════════════════════════════════════════════
// 全局 envMap 缓存（PMREMGenerator）
// ═══════════════════════════════════════════════════════════

let _pmrem = null;
let _envMap = null;
let _envMapOwned = false;  // 借用 scene.environment 时不许 dispose（V-C3 边界）

/** 确保 envMap 已生成，返回共享的 envMap texture */
function _ensureEnvMap(renderer, scene) {
  if (_envMap) return _envMap;
  if (!renderer || !scene) return null;
  // main.js already bakes the scene environment during initialization. Reuse
  // it instead of creating a second PMREM target on the first vehicle tick.
  if (scene.environment) {
    _envMap = scene.environment;
    _envMapOwned = false;
    return _envMap;
  }
  try {
    _pmrem = new THREE.PMREMGenerator(renderer);
    // 从场景渲染环境贴图（天空 + 光照）
    _envMap = _pmrem.fromScene(scene, 0.04).texture;
    _envMap.colorSpace = THREE.SRGBColorSpace;
    _envMapOwned = true;
  } catch (e) {
    console.warn('[VehicleView] PMREMGenerator failed, envMap unavailable:', e.message);
  }
  return _envMap;
}

function _isLightMesh(mesh) {
  if (!mesh) return false;
  const name = (mesh.name || '').toLowerCase();
  if (name.includes('light') || name.includes('lamp') || name.includes('lens') || name.includes('fog')) return true;
  const mat = mesh.material;
  const matName = Array.isArray(mat) ? mat.map(m => m && m.name || '').join(' ') : (mat && mat.name || '');
  if (/car_ight|light|lamp|emissive|fog/i.test(matName)) return true;
  return false;
}

/** 判断 mesh 是否是车身（需要车漆升级） */
function _isBodyMesh(mesh) {
  if (_isLightMesh(mesh)) return false;
  const name = mesh.name || '';
  return BODY_KEYWORDS.some(kw => name.includes(kw));
}

/** 把 mesh 的材质升级为车漆 MeshPhysicalMaterial */
function _upgradeToCarPaint(mesh, envMap) {
  if (!mesh.material) return;

  const upgrade = (oldMat) => {
    if (!oldMat || (oldMat.isMeshPhysicalMaterial && oldMat.clearcoat > 0.5)) return oldMat;
    // Black trim/interior is intentionally not car paint.  Keeping its
    // original StandardMaterial avoids turning a rough dark part into a
    // mirror-black PhysicalMaterial.
    const materialName = (oldMat.name || '').toLowerCase();
    if (materialName.includes('smoothblack') ||
        materialName.includes('frostedblack') ||
        materialName.includes('iron') ||
        materialName.includes('wheel') ||
        materialName.includes('logo')) {
      return oldMat;
    }

    // Preserve the common StandardMaterial fields explicitly. Three r160's
    // MeshPhysicalMaterial.copy() also copies physical-only fields and throws
    // when its source is a MeshStandardMaterial.
    const mat = new THREE.MeshPhysicalMaterial();
    mat.name = oldMat.name || '';
    if (oldMat.color) mat.color.copy(oldMat.color);
    if (oldMat.emissive && mat.emissive) mat.emissive.copy(oldMat.emissive);
    mat.map = oldMat.map || null;
    mat.lightMap = oldMat.lightMap || null;
    mat.lightMapIntensity = oldMat.lightMapIntensity !== undefined ? oldMat.lightMapIntensity : 1;
    mat.aoMap = oldMat.aoMap || null;
    mat.aoMapIntensity = oldMat.aoMapIntensity !== undefined ? oldMat.aoMapIntensity : 1;
    mat.emissiveMap = oldMat.emissiveMap || null;
    mat.emissiveIntensity = oldMat.emissiveIntensity !== undefined ? oldMat.emissiveIntensity : 1;
    mat.bumpMap = oldMat.bumpMap || null;
    mat.bumpScale = oldMat.bumpScale !== undefined ? oldMat.bumpScale : 1;
    mat.normalMap = oldMat.normalMap || null;
    mat.normalMapType = oldMat.normalMapType;
    if (oldMat.normalScale && mat.normalScale) mat.normalScale.copy(oldMat.normalScale);
    mat.displacementMap = oldMat.displacementMap || null;
    mat.displacementScale = oldMat.displacementScale !== undefined ? oldMat.displacementScale : 1;
    mat.displacementBias = oldMat.displacementBias !== undefined ? oldMat.displacementBias : 0;
    mat.roughnessMap = oldMat.roughnessMap || null;
    mat.metalnessMap = oldMat.metalnessMap || null;
    mat.alphaMap = oldMat.alphaMap || null;
    mat.transparent = !!oldMat.transparent;
    mat.opacity = oldMat.opacity !== undefined ? oldMat.opacity : 1;
    mat.alphaTest = oldMat.alphaTest !== undefined ? oldMat.alphaTest : 0;
    mat.side = oldMat.side !== undefined ? oldMat.side : THREE.FrontSide;
    mat.vertexColors = !!oldMat.vertexColors;
    mat.flatShading = !!oldMat.flatShading;
    mat.depthWrite = oldMat.depthWrite !== undefined ? oldMat.depthWrite : true;
    mat.depthTest = oldMat.depthTest !== undefined ? oldMat.depthTest : true;
    mat.toneMapped = oldMat.toneMapped !== undefined ? oldMat.toneMapped : true;
    mat.metalness = oldMat.metalness !== undefined
      ? Math.min(oldMat.metalness, PAINT_METALNESS)
      : PAINT_METALNESS;
    const oldRoughness = oldMat.roughness !== undefined
      ? oldMat.roughness
      : PAINT_ROUGHNESS;
    // Avoid a near-zero roughness mirror that becomes black when the
    // reflection probe has little energy, while retaining the glossy paint.
    mat.roughness = Math.max(0.15, Math.min(oldRoughness, PAINT_ROUGHNESS));
    mat.clearcoat = PAINT_CLEARCOAT;
    mat.clearcoatRoughness = PAINT_CLEARCOAT_ROUGHNESS;
    mat.envMap = envMap || oldMat.envMap || null;
    mat.envMapIntensity = ENVMAP_INTENSITY;
    oldMat.dispose();
    return mat;
  };

  if (Array.isArray(mesh.material)) {
    mesh.material = mesh.material.map(upgrade);
  } else {
    mesh.material = upgrade(mesh.material);
  }
}

/** 遍历 glTF scene，给车身 mesh 上清漆 */
function _applyCarPaintToScene(gltfScene, envMap) {
  gltfScene.traverse((child) => {
    if (!child.isMesh) return;
    if (_isBodyMesh(child)) {
      _upgradeToCarPaint(child, envMap);
    }
  });
}

/** Keep the authorized SU7 as a clean production vehicle.
 * The source asset contains a text/logo AO decal and separate plate/badge
 * meshes. They are presentation stickers rather than vehicle paint. */
export function _cleanSu7Exterior(scene) {
  scene.traverse((child) => {
    const name = child.name || '';
    if (name === 'ChePai' || name.toLowerCase().indexOf('logo') === 0) {
      child.visible = false;
      return;
    }
    if (!child.isMesh || !child.material) return;
    const materials = Array.isArray(child.material) ? child.material : [child.material];
    materials.forEach((material) => {
      if ((material.name || '').toLowerCase() === 'car_body') {
        // sm_car_img0 is a text/logo atlas used as ambient occlusion on the
        // paint shell. Removing only this map preserves the original color
        // while eliminating the baked-on lettering.
        material.aoMap = null;
        material.aoMapIntensity = 1;
      }
    });
  });
}

/** 新能源绿牌纹理，依据 GA 36-2018《中华人民共和国机动车号牌》小型新能源
 *  汽车号牌规格绘制（Canvas 1px=1mm，零外部资源）：
 *  - 外廓 440×140mm，8 字符（省简称 + 发牌字母 + 6 位序号）；
 *  - 字高 90mm；前两字宽 45mm，后 6 字宽 43mm，字距 9mm；
 *  - 渐变绿底、黑字、黑框线，第 2/3 字间有间隔圆点。
 *  逐字符排版并按实测字宽横向压缩，避免方形西文字体把 8 个字挤出板面。 */
function _makeNewEnergyPlateTexture(plateText) {
  const W = 440, H = 140;
  const c = document.createElement('canvas');
  c.width = W; c.height = H;
  const ctx = c.getContext('2d');

  // 渐变绿底（上亮下深）
  const g = ctx.createLinearGradient(0, 0, 0, H);
  g.addColorStop(0, '#3fc05a');
  g.addColorStop(1, '#0d7d3a');
  ctx.fillStyle = g;
  ctx.fillRect(0, 0, W, H);

  const text = String(plateText || '京A6666666').slice(0, 8);

  // GA 36-2018 字符布局（mm）：字高 90，前两字 45 宽、后六字 43 宽
  const widths = [45, 45, 43, 43, 43, 43, 43, 43];
  const gap = 9;
  const contentW = widths.reduce((a, b) => a + b, 0) + gap * (widths.length - 1);
  let x = (W - contentW) / 2;
  const centers = widths.map((w) => { x += w / 2; const cx = x; x += w / 2 + gap; return cx; });

  // 黑框线（距边 5mm，线宽 2mm）
  ctx.strokeStyle = '#0a0a0a';
  ctx.lineWidth = 2;
  ctx.strokeRect(5, 5, W - 10, H - 10);

  // 第 2、3 字符之间的间隔圆点（直径 8mm）
  ctx.fillStyle = '#0a0a0a';
  ctx.beginPath();
  ctx.arc((centers[1] + widths[1] / 2 + centers[2] - widths[2] / 2) / 2, H / 2, 4, 0, Math.PI * 2);
  ctx.fill();

  // 逐字符绘制：测量实际字宽后横向压缩进 43/45mm 字格（只压不拉，窄字符如 1 保留自然字宽）
  ctx.fillStyle = '#0a0a0a';
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.font = '900 90px "Arial Black","PingFang SC","Microsoft YaHei","Noto Sans CJK SC",sans-serif';
  for (let i = 0; i < text.length; i++) {
    const ch = text[i];
    const targetW = widths[i] || 43;
    const measured = ctx.measureText(ch).width || targetW;
    const sx = Math.min(1, targetW / measured);
    ctx.save();
    ctx.translate(centers[i], H / 2);
    ctx.scale(sx, 1);
    ctx.fillText(ch, 0, 2);
    ctx.restore();
  }

  const tex = new THREE.CanvasTexture(c);
  tex.colorSpace = THREE.SRGBColorSpace;
  tex.anisotropy = 4;
  return tex;
}

/** 给 su7 叠加新能源绿牌（前后各一块）。
 *  定位全部来自模型自带 "ChePai" 节点的实测顶点（解码 meshopt 压缩后取世界坐标）：
 *  - 前牌：垂直平面，位于前保险杠凹槽内，x≈2.627、y 中心≈0.546、z≈0，
 *    尺寸 0.428(宽)×0.133(高)；外框唇边在 x≈2.630，车牌收进框内 3mm。
 *  - 后牌：随尾门倾斜，绝非竖直——底边靠后 x≈-2.584、顶边靠前 x≈-2.536，
 *    中心 (-2.560, 0.502, 0)，尺寸 0.428×0.135。用基底矩阵把平面旋到贴合
 *    尾门斜面（法线朝后并略向上）。
 *  车牌尺寸取 ChePai 实测值而非国标 0.48×0.14，以恰好落进原厂预留框。 */
function _applyNewEnergyPlate(scene, plateText) {
  const tex = _makeNewEnergyPlateTexture(plateText);
  tex.userData = { ownedResource: true };  // 每车独占，dispose 时释放
  const mat = new THREE.MeshStandardMaterial({ map: tex, roughness: 0.35, metalness: 0.1 });

  // 前牌：垂直，正面朝 +X。比 ChePai(2.627) 前出 1mm 避免 z-fight，仍收在唇边(2.630)内。
  const front = new THREE.Mesh(new THREE.PlaneGeometry(0.428, 0.133), mat);
  front.rotation.y = Math.PI / 2;                 // 纹理右沿世界 -Z，正面朝 +X
  front.position.set(2.628, 0.546, -0.001);
  scene.add(front);

  // 后牌：贴合倾斜尾门。局部 X(宽)→世界 +Z，局部 Y(高)→尾门向上方向，
  // 局部 Z(正面)→外法线（朝后且略向上）。
  const rear = new THREE.Mesh(new THREE.PlaneGeometry(0.428, 0.135), mat);
  const right = new THREE.Vector3(0, 0, 1);
  // 底边中心 (-2.584, 0.439) → 顶边中心 (-2.536, 0.567)
  const up = new THREE.Vector3(0.048, 0.128, 0).normalize();
  const normal = new THREE.Vector3().crossVectors(right, up).normalize();
  rear.quaternion.setFromRotationMatrix(new THREE.Matrix4().makeBasis(right, up, normal));
  rear.position.set(-2.560, 0.502, 0.0).addScaledVector(normal, 0.003);
  scene.add(rear);
}

// ═══════════════════════════════════════════════════════════
// 方向盘程序化注入
// ═══════════════════════════════════════════════════════════

const STEERING_DEADZONE = 0.005;
const STEERING_WHEEL_RATIO = 7;

/** 将后端前轮转角映射到前轴和方向盘的显示轴。 */
export function _steeringVisualState(steer) {
  // 钳到物理满舵范围：脏 steer（如 99 rad）不许把前轮/方向盘拧成陀螺。
  const numericSteer = clampSteer(steer);
  const filteredSteer = Math.abs(numericSteer) < STEERING_DEADZONE ? 0 : numericSteer;
  return {
    frontAxleYaw: filteredSteer,
    steeringWheelRoll: filteredSteer * STEERING_WHEEL_RATIO,
    steeringWheelAxis: 'x',
  };
}

/** 方向盘网格不能进入车轮滚动分支，否则会随车速持续“自转”。 */
export function _isSteeringWheelNode(name) {
  const normalized = String(name || '').toLowerCase().replace(/[-\s]/g, '_');
  return normalized === 'steering_wheel' || normalized === 'steeringwheel';
}

/**
 * 车轮滚动里程（沿车头方向累计的有符号位移）。
 * 用死推算的**平滑位姿**（NPC 的 smoothX，ego 的 _dr.smoothX）逐帧位移来
 * 积分，而不是 speed×帧间隔：平滑位姿本就是帧率无关、无抖动地推进的，所以
 * 车轮角速度与渲染帧率 / 速度信号抖动完全解耦——车速不变时车轮匀速转动，
 * 不再忽快忽慢。直接用 ego 的 raw lastX 不行：lastX 只在 SSE tick 落点才变
 * （心跳去重丢弃 <1cm 的重复帧），两次 tick 之间恒定，里程会"台阶式"跳变
 * → 车轮反而更卡。相机仍用 raw lastX（定案：raw 无顿挫），与此处互不影响。
 * 首帧无历史位姿时回退 speed×dt，保证 dt/speed 仍被引用。
 * @returns {number} 累计滚动里程（米，可正可负）
 */
export function _advanceWheelOdometry(entry, v, dt, speed_mps) {
  // 优先用平滑位姿（ego 经 SceneDirector 注入 smoothX/smoothZ/smoothHeading；
  // NPC ent.x 本就是 smooth）。拿不到时回退 raw。布尔/字符串/NaN 不强转：
  // 位姿全脏时保持上一里程原地不动，绝不按原点算位移疯转车轮。
  v = v || {};
  const clampCoord = (n) => (n === undefined ? undefined
    : Math.max(-100000, Math.min(100000, n)));
  const ex = clampCoord(finiteNumber(v.smoothX, finiteNumber(v.x, finiteNumber(v.px, undefined))));
  const ey = clampCoord(finiteNumber(v.smoothZ, finiteNumber(v.y, finiteNumber(v.py, undefined))));
  const h = finiteNumber(v.smoothHeading,
    finiteNumber(v.heading, finiteNumber(v.yaw, 0)));
  if (ex === undefined || ey === undefined) {
    return entry._odoDist || 0;
  }
  if (entry._odoPrevX === undefined) {
    entry._odoPrevX = ex; entry._odoPrevY = ey;
    entry._odoDist = clampSpeed(speed_mps) * Math.max(0, Math.min(0.5, finiteNumber(dt, 0)));
    return entry._odoDist;
  }
  const dx = ex - entry._odoPrevX;
  const dy = ey - entry._odoPrevY;
  entry._odoPrevX = ex; entry._odoPrevY = ey;
  // 沿车头方向取有符号位移（支持倒车）：位移在 forwardENU(h) 上的投影。
  const [fx, fy] = forwardENU(h);
  let d = dx * fx + dy * fy;
  // 钳制：正常每帧位移 = speed×dt；超过约 3 倍预期值的突变视为瞬移 / 重连
  // 落点，钳住避免车轮被异常位移带着整圈疯转。这样高速 + 低帧率（如非
  // observe 10fps）下的正常大位移不会被误杀，仍能匀速转动。
  const cap = Math.max(0.5, Math.abs(clampSpeed(speed_mps)) * Math.max(0, Math.min(0.5, finiteNumber(dt, 0))) * 3);
  if (d > cap) d = cap; else if (d < -cap) d = -cap;
  entry._odoDist = (entry._odoDist || 0) + d;
  return entry._odoDist;
}

/* glTF 模型（sedan/suv/truck/su7）均无 "steering"/"steer"/"handle" 命名节点，
 * 因此程序化注入一个带 steering_column / steering_axis / steering_wheel_pivot
 * 的真实转向组件。仿真约定 steer>0 会让 ENU heading/y 增大（左转），
 * steer<0 是右转；前轴和方向盘都沿这个约定显示。 */
function _createSteeringWheel() {
  const pos = new THREE.Group();
  pos.name = 'steering_system';
  // SU7 is left-hand drive: the shared vehicle frame maps the driver's side
  // to -Z (THREE left), not the passenger side at +Z.
  pos.position.set(0.5, 1.0, -0.4);

  const axis = new THREE.Group();
  axis.name = 'steering_axis';
  axis.rotation.z = -0.10;  // column points from dashboard toward the driver

  const columnGeo = new THREE.CylinderGeometry(0.022, 0.028, 0.34, 8);
  const columnMat = new THREE.MeshStandardMaterial({
    color: 0x222228, roughness: 0.5, metalness: 0.65, // exempt: steering column
  });
  const column = new THREE.Mesh(columnGeo, columnMat);
  column.name = 'steering_column_shaft';
  column.rotation.z = Math.PI / 2;  // cylinder axis Y → local steering axis X
  column.position.x = -0.15;
  axis.add(column);

  const wheelPivot = new THREE.Group();
  wheelPivot.name = 'steering_wheel_pivot';
  wheelPivot.position.x = -0.30;

  // 方向盘圆环：旋转到 YZ 平面，法线沿车辆 X 轴。
  const torusGeo = new THREE.TorusGeometry(0.16, 0.018, 8, 24);
  const torusMat = new THREE.MeshStandardMaterial({
    color: 0x111111, roughness: 0.45, metalness: 0.7,  // exempt: steering wheel rim (non-body metal)
  });
  const torus = new THREE.Mesh(torusGeo, torusMat);
  torus.name = 'steering_wheel';  // 让 _updateGltfVehicle 的 traverse 选中
  torus.rotation.y = Math.PI / 2;
  torus.castShadow = false;       // 方向盘不投影，避免车内饰阴影噪音

  // 中心 hub（child of torus，跟随旋转）
  const hubGeo = new THREE.CylinderGeometry(0.04, 0.04, 0.05, 16);
  const hubMat = new THREE.MeshStandardMaterial({
    color: 0x222222, roughness: 0.4, metalness: 0.8,  // exempt: steering wheel hub (non-body metal)
  });
  const hub = new THREE.Mesh(hubGeo, hubMat);
  hub.rotation.z = Math.PI / 2;  // 圆柱轴 Y → X (沿 column)
  torus.add(hub);

  // 3 条辐条（child of torus，跟随旋转；各 120° 间隔）
  const spokeGeo = new THREE.BoxGeometry(0.022, 0.30, 0.010);
  const spokeMat = new THREE.MeshStandardMaterial({
    color: 0x333333, roughness: 0.5, metalness: 0.6,  // exempt: steering wheel spokes (non-body metal)
  });
  for (let i = 0; i < 3; i++) {
    const spoke = new THREE.Mesh(spokeGeo, spokeMat);
    spoke.rotation.x = (i * 120) * Math.PI / 180;
    torus.add(spoke);
  }

  wheelPivot.add(torus);
  axis.add(wheelPivot);
  pos.add(axis);
  return pos;
}

// ═══════════════════════════════════════════════════════════
// 主工厂
// ═══════════════════════════════════════════════════════════

/** 异步预加载 glTF 车辆模型（SU7/sedan/suv/truck）。
 *  加载完成前用程序化 fallback，完成后新车自动用 glTF。
 *  main.js 在 init3DScene 中调用，无需 await。 */
export function initModels(options) {
  return initModelCache(options);
}

/** 详细程序化 fallback 上限：超出降级为简化车模（防多车 mesh 爆炸）。 */
export const MAX_DETAILED_FALLBACK = 12;
let _vehicleViewSeq = 0;
// 徽标槽位池：dispose 归还，后建实例复用最小空槽，纵向偏移
// 不随实例创建次数无限上漂（旧实现 seq 只增不回收）。
const _badgeSlotsInUse = new Set();
/** 多实例徽标纵向步进（px）：须 ≥ 徽标最大高度（标题≤2 行 +
 * detail≤2 行 + 重试按钮 ≈ 104px），步进小于高会让相邻实例
 * 徽标互相遮挡（R4）。探针 badgeStep 供真页对账实测高。 */
export const BADGE_SLOT_STEP_PX = 116;
export const BADGE_BASE_BOTTOM_PX = 96;
// 各槽位徽标实测高：双异常+重试按钮徽标可达 ~152px，固定步进
// 116 仍会叠压；实际 bottom 按下方槽位实测高动态堆叠，
// 步进 = max(116, 下方徽标高+8) ≥ 高（R4 真页实测对账）。
const _badgeSlotHeights = new Map();
function _badgeBottomPx(slot) {
  let bottom = BADGE_BASE_BOTTOM_PX;
  for (let sIdx = 0; sIdx < slot; sIdx++) {
    const h = _badgeSlotHeights.get(sIdx) || 0;
    bottom += Math.max(BADGE_SLOT_STEP_PX, h + 8);
  }
  return bottom;
}
/** env 嵌套白名单快照（R5）：只保留灯光判读真正消费的字段，
 * userOverride 只保留 lighting/weather/visibilityM 三键深拷贝；
 * 其余嵌套对象/函数一律不进快照——上游原地 mutate 嵌套对象
 * （env.userOverride.weather 等）不许泄漏进冻结最后已知，
 * 探针读出也不暴露无关嵌套引用。 */
const _ENV_LIGHTING = new Set(['day', 'night', 'dawn', 'morning',
  'noon', 'afternoon', 'dusk']);
const _ENV_WEATHER = new Set(['clear', 'cloudy', 'overcast', 'rain',
  'storm', 'snow', 'fog', 'sandstorm']);
function _sanitizeEnvFields(src, keys) {
  const out = {};
  for (const k of keys) {
    const v = src[k];
    if (v === undefined) continue;
    // env 值类型校验（R6 P2）：畸形值不进快照/冻结最后已知——
    // lighting/weather 只认白名单字符串，visibilityM 只认有限
    // 正数（'150'/NaN/负数不强转），布尔字段只认 boolean。
    // 畸形即丢弃该字段（按缺失处理），不编造昼夜/雾信号。
    if (k === 'lighting' && _ENV_LIGHTING.has(v)) out[k] = v;
    else if (k === 'weather' && _ENV_WEATHER.has(v)) out[k] = v;
    else if (k === 'visibilityM' && typeof v === 'number' &&
        Number.isFinite(v) && v > 0) out[k] = v;
    else if ((k === 'isNight' || k === 'inGarage' ||
        k === 'visibilityDerived') && typeof v === 'boolean') out[k] = v;
  }
  return out;
}
export function snapshotLightEnv(env) {
  if (!env || typeof env !== 'object' || Array.isArray(env)) return null;
  const out = _sanitizeEnvFields(env, ['lighting', 'weather',
    'visibilityM', 'isNight', 'inGarage', 'visibilityDerived']);
  if (env.userOverride && typeof env.userOverride === 'object' &&
      !Array.isArray(env.userOverride)) {
    out.userOverride = _sanitizeEnvFields(env.userOverride,
      ['lighting', 'weather', 'visibilityM']);
  }
  return out;
}
/** 实体 id 归一（R6 P2）：只认非空字符串与有限数字（数字转
 * 字符串，与 '123' 同一实体防 Map/probe 键碰撞双建）；对象/
 * 布尔/NaN 等畸形 id 返回 null，调用方计数披露不建车。 */
export function normalizeEntityId(id) {
  if (typeof id === 'string' && id !== '') return id;
  if (typeof id === 'number' && Number.isFinite(id)) return String(id);
  return null;
}
/** 矮容器阈值（px）：FlowBoard 嵌入 #scene3d 最小高 320，
 * 徽标 bottom 96+高 ~135 会压住居中 drive-hud 并占满画面；
 * 低于此高走紧凑排布（左上锚定+收 detail，R5）。 */
export const BADGE_COMPACT_MAX_CONTAINER_H = 540;
export const BADGE_COMPACT_STEP_PX = 46;

function _allocBadgeSlot() {
  let slot = 0;
  while (_badgeSlotsInUse.has(slot)) slot++;
  _badgeSlotsInUse.add(slot);
  return slot;
}

export function createVehicleView(scene, renderer, modelCache) {
  const vehicleMap = new Map();  // id → { group, lights, modelData, ... }
  let vehicleGroup = new THREE.Group();
  let lastUpdateMs = null;
  scene.add(vehicleGroup);

  /* ── V-C3 状态徽标（D9 + 新鲜度五态）────────────────────────────
   * 锚定 3D 容器（renderer canvas 父级 / #scene3d / 展厅 #main），
   * absolute 定位在容器左下、HUD 上方（bottom 96px 避开居中
   * drive-hud 与展厅 controls），不再 fixed 漂在视口上压 HUD。
   * 无 3D 容器时才回退 body+fixed。文案口径单处在 VehicleState；
   * detail 直接可见，不再挂 pointer-events:none 下不可达的 title。 */
  const _instanceSeq = ++_vehicleViewSeq;
  const _badgeSlot = _allocBadgeSlot();
  let _badgeEl = null;
  let _badgeTitleEl = null;
  let _badgeDetailEl = null;
  let _badgeRetryBtn = null;
  let _badgeAnchor = null;  // 'container' | 'body'
  let _badgeText = '';
  let _retrying = false;
  let _disposed = false;
  let _lastStore = null;
  let _lastPresent = [];  // [{id,type}] 全部在场车辆（聚合披露口径）
  let _unknownSinceMs = null;
  let _ignoredEgoEntities = 0;
  let _dataIssues = { duplicateIds: 0, unknownTypes: 0, ignoredEgo: 0,
    missingIds: 0, entitiesNotArray: 0 };
  let _badgeCompact = false;
  let _presentation = vehiclePresentation({
    modelStates: [], freshness: 'unknown',
  });
  function _badgeContainer() {
    // 容器脱离回落（R5）：canvas 父级/#scene3d 已被移出文档
    // （isConnected===false）时不再往脱离容器里挂徽标——徽标
    // 会跟着脱离容器一起消失且探针假报已连接；回落 body+fixed，
    // 容器重新入文档后下一帧自愈重挂回容器。仅显式 false 判
    // 脱离，fake DOM 未声明 isConnected 时不误判。
    const usable = (el) => !!(el && el.appendChild &&
      el.isConnected !== false);
    const canvas = renderer && renderer.domElement;
    if (canvas && usable(canvas.parentElement)) return canvas.parentElement;
    if (typeof document !== 'undefined' && document.getElementById) {
      const host = document.getElementById('scene3d') ||
        document.getElementById('main');
      if (usable(host)) return host;
      const cv = document.getElementById('scene3d-canvas');
      if (cv && usable(cv.parentElement)) return cv.parentElement;
    }
    return null;
  }
  function _badgeIsCompact(container) {
    if (!container) return false;
    const clientH = container.clientHeight;
    const offsetH = container.offsetHeight;
    const h = (typeof clientH === 'number' && clientH > 0) ? clientH
      : (typeof offsetH === 'number' ? offsetH : 0);
    return h > 0 && h < BADGE_COMPACT_MAX_CONTAINER_H;
  }
  function _makeBadgeChild(kind) {
    if (typeof document === 'undefined' || !document.createElement) {
      return null;
    }
    if (kind === 'retry') {
      const btn = document.createElement('button');
      if (!btn || !btn.style) return null;
      btn.type = 'button';
      btn.textContent = '';  // 隐藏时不污染徽标 textContent
      btn.setAttribute && btn.setAttribute('data-vehicle-retry', 'true');
      Object.assign(btn.style, {
        display: 'none', marginTop: '6px', pointerEvents: 'auto',
        padding: '3px 12px', borderRadius: '6px', cursor: 'pointer',
        background: '#21262d', color: '#f0f6fc',
        border: '1px solid rgba(248,81,73,0.65)',
        font: '12px/1.5 system-ui,sans-serif',
      });
      const onRetry = () => {
        if (_retrying || _disposed) return;
        _retrying = true;
        btn.disabled = true;
        btn.textContent = '重试中…';
        // 接 models 注册表 retryFailed：只重试 failed 车型，
        // 成功后状态订阅自动刷新徽标/换组，不静默。
        Promise.resolve()
          .then(() => initModels({ retryFailed: true }))
          .catch(() => {})
          .then(() => {
            _retrying = false;
            btn.disabled = false;
            btn.textContent = '';
            _badgeText = '';  // 强制重渲染（失败原因可能已更新）
            if (!_disposed) _refreshPresentation(_lastStore);
          });
      };
      if (btn.addEventListener) btn.addEventListener('click', onRetry);
      btn.onclick = onRetry;
      return btn;
    }
    const el = document.createElement('div');
    if (!el || !el.style) return null;
    if (kind === 'title') {
      Object.assign(el.style, {
        fontWeight: '650', fontSize: '12.5px', lineHeight: '1.35',
        textWrap: 'balance', overflowWrap: 'anywhere',
      });
      el.setAttribute &&
        el.setAttribute('data-vehicle-badge-title', 'true');
    } else {
      Object.assign(el.style, {
        marginTop: '2px', fontSize: '11.5px', lineHeight: '1.45',
        opacity: '0.88', textWrap: 'pretty',
        overflowWrap: 'anywhere',
      });
      el.setAttribute &&
        el.setAttribute('data-vehicle-badge-detail', 'true');
    }
    return el;
  }
  /** 徽标子节点自愈（R5）：title/detail/retry 任一被外部移除
   * 或错父级时下一帧重建/重挂并强制重渲染，不许徽标只剩空壳
   * 或重试按钮静默消失。返回是否有子节点被修复。 */
  function _ensureBadgeChildren(el) {
    if (!el || !el.appendChild) return false;
    let healed = false;
    const fix = (kind, cur, set) => {
      if (cur && cur.parentElement === el) return cur;
      const next = (cur && cur.parentElement && cur.appendChild === undefined)
        ? cur : (cur || _makeBadgeChild(kind));
      if (next && next !== cur) healed = true;
      if (next && next.parentElement !== el) {
        el.appendChild(next);
        healed = true;
      }
      set(next || null);
      return next;
    };
    fix('title', _badgeTitleEl, (v) => { _badgeTitleEl = v; });
    fix('detail', _badgeDetailEl, (v) => { _badgeDetailEl = v; });
    fix('retry', _badgeRetryBtn, (v) => { _badgeRetryBtn = v; });
    if (healed) {
      // 恢复 title→detail→retry 顺序（单独重挂会落到末尾）。
      [_badgeTitleEl, _badgeDetailEl, _badgeRetryBtn].forEach((c) => {
        if (!c) return;
        if (c.remove) c.remove();  // 先摘后挂，顺序不依赖 appendChild 移动语义
        el.appendChild(c);
      });
      _badgeText = '';  // 强制下一渲染写回文案/按钮态
    }
    return healed;
  }
  /** 徽标排布（R5 矮容器避让）：常规容器左下 bottom 96 避
   * HUD/controls；嵌入矮容器（<540px，如 FlowBoard 320px）
   * 改左上锚定 + 收 detail（只留标题+重试，aria-label 仍含
   * 全文），不压居中 drive-hud、不占满 3D 画面。 */
  function _layoutBadge(el, container) {
    _badgeCompact = _badgeIsCompact(container);
    el.style.position = container ? 'absolute' : 'fixed';
    if (_badgeCompact) {
      el.style.top = (12 + _badgeSlot * BADGE_COMPACT_STEP_PX) + 'px';
      el.style.bottom = 'auto';
      el.style.maxWidth = 'min(340px, calc(100% - 24px))';
      el.style.padding = '6px 10px 6px 11px';
    } else {
      el.style.top = 'auto';
      el.style.bottom = _badgeBottomPx(_badgeSlot) + 'px';
      el.style.maxWidth = 'min(400px, calc(100% - 24px))';
      el.style.padding = '8px 11px 8px 12px';
    }
    if (_badgeDetailEl) {
      _badgeDetailEl.style.display = _badgeCompact ? 'none' : '';
    }
    if (_badgeRetryBtn) {
      _badgeRetryBtn.style.marginTop = _badgeCompact ? '4px' : '6px';
    }
    el.setAttribute && el.setAttribute('data-badge-compact',
      _badgeCompact ? 'true' : 'false');
  }
  function _ensureBadge() {
    if (_disposed) return null;
    if (_badgeEl) {
      // 自愈重挂：徽标被外部移除（isConnected=false/parent 丢失）、
      // 3D 容器更换（canvas 迁移）或容器脱离文档时，下一帧渲染
      // 自动挂回当前容器/body 并同步锚定样式，不许徽标静默消失。
      const container = _badgeContainer();
      const expected = container ||
        (typeof document !== 'undefined' ? document.body : null);
      const detached = _badgeEl.isConnected === false ||
        !_badgeEl.parentElement;
      const wrongParent = expected && _badgeEl.parentElement &&
        _badgeEl.parentElement !== expected;
      if (expected && expected.appendChild && (detached || wrongParent)) {
        _badgeAnchor = container ? 'container' : 'body';
        if (container && container.style &&
            (!container.style.position ||
             container.style.position === 'static')) {
          container.style.position = 'relative';
        }
        expected.appendChild(_badgeEl);
      }
      _ensureBadgeChildren(_badgeEl);
      _layoutBadge(_badgeEl, container);
      return _badgeEl;
    }
    if (typeof document === 'undefined' || !document.createElement ||
        !document.body || !document.body.appendChild) return null;
    const el = document.createElement('div');
    if (!el || !el.style || typeof el.style !== 'object') return null;
    el.id = 'vehicle-state-badge-' + _instanceSeq;
    el.setAttribute && el.setAttribute('role', 'status');
    el.setAttribute && el.setAttribute('data-vehicle-view', String(_instanceSeq));
    el.setAttribute && el.setAttribute('data-badge-slot', String(_badgeSlot));
    const container = _badgeContainer();
    _badgeAnchor = container ? 'container' : 'body';
    if (container && container.style &&
        (!container.style.position || container.style.position === 'static')) {
      container.style.position = 'relative';
    }
    Object.assign(el.style, {
      position: container ? 'absolute' : 'fixed', left: '12px',
      bottom: _badgeBottomPx(_badgeSlot) + 'px',
      zIndex: '30',
      maxWidth: 'min(400px, calc(100% - 24px))',
      padding: '8px 11px 8px 12px', borderRadius: '8px',
      background: 'rgba(13,17,23,0.90)', color: '#e6edf3',
      border: '1px solid rgba(255,255,255,0.22)',
      borderLeft: '3px solid rgba(139,148,158,0.8)',
      font: '12px/1.5 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif',
      letterSpacing: '0.01em', whiteSpace: 'pre-line',
      overflowWrap: 'anywhere', wordBreak: 'break-word',
      pointerEvents: 'none', display: 'none',
      boxShadow: '0 4px 16px rgba(0,0,0,0.35)',
      backdropFilter: 'blur(6px)',
    });
    _badgeEl = el;
    _ensureBadgeChildren(el);
    (container || document.body).appendChild(el);
    _layoutBadge(el, container);
    return el;
  }
  const _TONE_BORDER = {
    ok: 'rgba(63,185,80,0.7)', warn: 'rgba(210,153,34,0.85)',
    crit: 'rgba(248,81,73,0.9)', muted: 'rgba(139,148,158,0.7)',
    demo: 'rgba(188,140,255,0.85)',
  };
  function _renderBadge(presentation) {
    const el = _ensureBadge();
    if (!el) return;
    // 排布已在 _ensureBadge 同步（常规 bottom 让位/矮容器左上
    // 收 detail）；紧凑态切换须强制重渲染 detail 显隐。
    if (!presentation.showBadge) {
      // 隐藏即清：文本/aria-label/title 全部清空，读屏与探针
      // 不许读到已隐藏的旧异常（R4）。
      el.style.display = 'none';
      if (_badgeTitleEl) _badgeTitleEl.textContent = '';
      if (_badgeDetailEl) _badgeDetailEl.textContent = '';
      if (!_badgeTitleEl && !_badgeDetailEl) el.textContent = '';
      el.title = '';
      if (el.removeAttribute) el.removeAttribute('aria-label');
      el.setAttribute && el.setAttribute('aria-hidden', 'true');
      _badgeText = '';
      if (_badgeRetryBtn) {
        _badgeRetryBtn.style.display = 'none';
        if (!_retrying) _badgeRetryBtn.textContent = '';
      }
      return;
    }
    const text = presentation.label + '\n' + presentation.detail;
    const retryKey = (presentation.canRetry ? '|retry' : '') +
      (_badgeCompact ? '|compact' : '');
    if (text + retryKey === _badgeText &&
        el.style.display === 'block') {
      { const oh = el.offsetHeight; if (oh > 0) _badgeSlotHeights.set(_badgeSlot, oh); }
      return;
    }
    _badgeText = text + retryKey;
    if (_badgeTitleEl) _badgeTitleEl.textContent = presentation.label;
    if (_badgeDetailEl) _badgeDetailEl.textContent = presentation.detail;
    if (!_badgeTitleEl && !_badgeDetailEl) el.textContent = text;
    el.title = '';  // detail 已可见，title 在 pointer-events:none 下不可达，删除
    el.setAttribute && el.setAttribute('aria-label', text);
    el.setAttribute && el.setAttribute('aria-hidden', 'false');
    el.style.display = 'block';
    el.style.borderColor = _TONE_BORDER[presentation.tone] || _TONE_BORDER.muted;
    el.style.borderLeftColor = _TONE_BORDER[presentation.tone] || _TONE_BORDER.muted;
    if (_badgeRetryBtn) {
      _badgeRetryBtn.style.display = presentation.canRetry ? 'inline-block' : 'none';
      if (!_retrying) {
        _badgeRetryBtn.textContent = presentation.canRetry ? '重试加载' : '';
      }
    }
    { const oh = el.offsetHeight; if (oh > 0) _badgeSlotHeights.set(_badgeSlot, oh); }
  }
  /** 新鲜度单处判读（FreshnessState：body 真相 > demo > store）。 */
  function _currentFreshness(store) {
    return freshnessOf(store);
  }
  function _refreshPresentation(store, nowMs) {
    if (_disposed) return _presentation;
    if (store) _lastStore = store;
    // H2：聚合全部在场车辆；空场不编造幽灵 ego 徽标。
    const modelStates = _lastPresent.map(({ id, type }) => {
      const entry = vehicleMap.get(id);
      const st = getModelState(_resolveNpcModelType(id, type));
      return {
        status: st.status,
        detail: st.detail,
        usingFallback: !!(entry && entry.group && entry.group.userData &&
          entry.group.userData.isFallback),
        simplifiedFallback: !!(entry && entry.group && entry.group.userData &&
          entry.group.userData.simplifiedFallback),
      };
    });
    const freshness = _currentFreshness(store || _lastStore);
    const now = finiteNumber(nowMs,
      (typeof performance !== 'undefined' && performance.now)
        ? performance.now() : Date.now());
    if (freshness === 'unknown') {
      if (_unknownSinceMs === null) _unknownSinceMs = now;
    } else {
      _unknownSinceMs = null;
    }
    _presentation = vehiclePresentation({
      modelStates,
      freshness,
      unknownAgeMs: _unknownSinceMs === null ? 0 : Math.max(0, now - _unknownSinceMs),
      dataIssues: _dataIssues,
    });
    _renderBadge(_presentation);
    _applyBodyPresentation();
    return _presentation;
  }
  // 真订阅模型注册表：状态变化即刷新徽标（不等下一帧 update，
  // 帧停时徽标也不过期）；dispose 时退订。
  const _unsubscribeModelState = subscribeModelState(() => {
    if (!_disposed) _refreshPresentation(_lastStore);
  });

  /* ── 车身去饱和/降亮 + 状态标记环 ─────────────────────────────
   * stale/disconnected/unknown：车身材质按 presentation 系数
   * 去饱和+降亮（原色存 userData，恢复 live 精确还原，不累积）；
   * 地面标记环：冻结=琥珀、failed=红、loading/idle=蓝灰，
   * loading/failed 车身一眼可辨，不只靠徽标文字。共享材质
   * （sharedResource）跳过，防一车降级污染他车/原型。 */
  const _markerGeoCache = new Map();
  function _markerGeometry(len, wid, rearArc) {
    const key = len.toFixed(2) + 'x' + wid.toFixed(2) +
      (rearArc ? ':rear' : ':ring');
    if (!_markerGeoCache.has(key)) {
      // R6 环降粗：整环带宽 0.16→0.07（内径 0.93），不再是
      // 一圈粗亮蓝边贴地；冻结/失败另加车尾后弧（内径 0.84
      // 厚带，只占车尾 ±54°）——追尾机位后弧落在后杠外路面
      // 一眼可见，侧面机位后弧在车尾之后不横穿车门。整环
      // 外扩 0.55→0.42m 收进轮廓。depthTest 恒开真遮挡。
      const geo = rearArc
        ? new THREE.RingGeometry(0.76, 1.0, 40, 1,
            Math.PI - 0.95, 1.90)
        : new THREE.RingGeometry(0.93, 1.0, 56);
      geo.rotateX(-Math.PI / 2);
      // 后弧纵向外延 +0.95m：追尾机位后杠外 0.33m 的地面带
      // 被车身遮挡读不到（R6 首拍实测），外延后后杠外可见
      // 带深 ~0.85m；侧面仍在车尾之后不横穿车门。
      geo.scale(len / 2 + (rearArc ? 0.95 : 0.42), 1, wid / 2 + 0.42);
      geo.userData = { sharedResource: true };
      _markerGeoCache.set(key, geo);
    }
    return _markerGeoCache.get(key);
  }
  function _entryDims(entry) {
    const ud = (entry.group && entry.group.userData) || {};
    if (ud.dimensions) return ud.dimensions;
    if (entry.type === 'truck') return { len: 7.0, wid: 2.2 };
    if (entry.type === 'pedestrian') return { len: 0.7, wid: 0.7 };
    return { len: 4.8, wid: 1.9 };
  }
  function _ensureMarker(entry) {
    if (!entry.group) return null;
    if (entry._stateMarker && entry._stateMarker.parent === entry.group) {
      return entry._stateMarker;
    }
    const d = _entryDims(entry);
    const mkMat = () => new THREE.MeshBasicMaterial({
      color: 0xd29922, transparent: true, opacity: 0.9,
      // 深度遮挡（R5）：depthTest 恒开，远弧被车身真实遮挡，
      // 不许透明环穿透车身画线；depthWrite 关防环自遮挡排序。
      depthTest: true, depthWrite: false, side: THREE.DoubleSide,
      // polygonOffset 强拉（R6）：路面/标线层深度偏移会把贴地
      // 环整圈吃掉（首拍追尾环不可见实测），-6/-12 保证环压
      // 路面但仍被车身真遮挡（depthTest 恒开）。
      polygonOffset: true, polygonOffsetFactor: -6,
      polygonOffsetUnits: -12,
    });
    const marker = new THREE.Group();
    marker.name = 'vehicle_state_marker';
    const ring = new THREE.Mesh(_markerGeometry(d.len, d.wid, false),
      mkMat());
    ring.name = 'vehicle_state_marker_ring';
    const rearArc = new THREE.Mesh(_markerGeometry(d.len, d.wid, true),
      mkMat());
    rearArc.name = 'vehicle_state_marker_rear_arc';
    // 后弧微倾 -0.10rad（R6）：纯贴地弧在追尾机位被路面深度
    // 吃掉，微倾让外缘抬离路面 ~0.3m 读成车尾地面警戒带，
    // 侧面仍在车尾之后不横穿车门/车身。
    rearArc.rotation.z = -0.10;
    marker.add(ring, rearArc);
    marker.userData.ring = ring;
    marker.userData.rearArc = rearArc;
    // 贴地 y=0.07（轮胎接地点一线）：抬到门高会侧面横穿车身
    // （R4 教训）；追尾可见靠车尾后弧厚带，不靠抬高整环。
    marker.position.y = 0.07;
    marker.renderOrder = 3;
    ring.renderOrder = 3;
    rearArc.renderOrder = 4;
    marker.visible = false;
    entry.group.add(marker);
    entry._stateMarker = marker;
    return marker;
  }
  function _applyBodyPresentation() {
    const sat = _presentation.bodySaturation;
    const bri = _presentation.bodyBrightness;
    for (const { id, type } of _lastPresent) {
      const entry = vehicleMap.get(id);
      if (!entry || !entry.group) continue;
      const status = getModelState(_resolveNpcModelType(id, type)).status;
      entry._modelStatus = status;
      // 车身去饱和/降亮（只动本车独占材质的 color）。
      entry.group.traverse((child) => {
        if (!child.isMesh || child.isSprite || !child.material) return;
        if (child.name && child.name.startsWith('vehicle_state_marker')) return;
        const mats = Array.isArray(child.material)
          ? child.material : [child.material];
        mats.forEach((m) => {
          if (!m || !m.color || typeof m.color.getHSL !== 'function') return;
          if (m.userData && m.userData.sharedResource) return;
          if (!m.userData || typeof m.userData !== 'object') m.userData = {};
          if (typeof m.userData._vc3OrigColor !== 'number') {
            m.userData._vc3OrigColor = m.color.getHex();
          }
          const key = sat + ':' + bri;
          if (m.userData._vc3BodyKey === key) return;
          m.userData._vc3BodyKey = key;
          m.color.setHex(m.userData._vc3OrigColor);
          if (sat < 1 || bri < 1) {
            const hsl = { h: 0, s: 0, l: 0 };
            m.color.getHSL(hsl);
            m.color.setHSL(hsl.h, hsl.s * sat, hsl.l * bri);
          }
        });
      });
      // 状态标记环：failed 优先于冻结，loading/idle 次之。
      const marker = _ensureMarker(entry);
      if (marker) {
        let color = null;
        let strong = false;
        if (status === 'failed') { color = 0xf85149; strong = true; }
        else if (_presentation.frozenMarker) {
          color = 0xd29922; strong = true;
        } else if (status === 'loading' || status === 'idle') {
          color = 0x6b8cae;  // 蓝灰降亮：加载/未开始不是告警
        }
        marker.visible = color !== null && entry.group.visible !== false;
        if (color !== null) {
          // 强状态（冻结/失败）：整环 0.85 + 后弧厚带 0.98，
          // 追尾机位后弧一眼可见；弱状态（loading/idle）只留
          // 细环 0.42 降粗亮，后弧隐藏不抢画面（R6）。
          const ring = marker.userData.ring;
          const rearArc = marker.userData.rearArc;
          ring.material.color.setHex(color);
          ring.material.opacity = strong ? 0.85 : 0.42;
          rearArc.material.color.setHex(color);
          rearArc.material.opacity = strong ? 0.98 : 0;
          rearArc.visible = strong;
          entry._markerOpacity = ring.material.opacity;
          entry._markerRearArcVisible = strong;
        } else {
          entry._markerOpacity = null;
          entry._markerRearArcVisible = false;
        }
        entry._markerColor = color;
      }
    }
  }

  // ── 辅助工具 ──

  /** 获取车辆的可视 group（兼容 glTF 包裹层） */
  function _getVisGroup(entry) {
    if (!entry) return null;
    if (entry.visGroup) return entry.visGroup;
    // glTF 路径：scene 对象本身可能就是个 group
    if (entry.modelData && entry.modelData.scene) {
      return entry.modelData.scene;
    }
    return entry.group;
  }

  /** 创建程序化 fallback（V-C3 / D9）：
   * 旧实现是蓝方块+两片玻璃，加载中/失败时静默退化成方块还装正常。
   * 现复用 utils 的详细程序化车模（曲面车身/轮拱/轮毂辐条/灯组/接触
   * 阴影，共享几何），且状态徽标明确标注“加载中/失败·程序化降级”。
   * addSpots=false：fallback 不挂 SpotLight，避免多车光源爆 shader；
   * ego 的真实大灯光源由 update() 的 headlightSpot 统一提供。 */
  /** 简化 fallback 尺寸按车型（长/宽/高/轴距/轮半径，米）：
   * truck 不再被压成轿车尺寸，suv 更高更宽。 */
  const _SIMPLE_DIMS = {
    su7:   { len: 4.99, wid: 1.96, hgt: 1.44, wheelbase: 3.00, wheelR: 0.35, cabinH: 0.46 },
    sedan: { len: 4.70, wid: 1.86, hgt: 1.45, wheelbase: 2.80, wheelR: 0.34, cabinH: 0.47 },
    car:   { len: 4.70, wid: 1.86, hgt: 1.45, wheelbase: 2.80, wheelR: 0.34, cabinH: 0.47 },
    suv:   { len: 4.80, wid: 1.95, hgt: 1.75, wheelbase: 2.85, wheelR: 0.37, cabinH: 0.72 },
    truck: { len: 7.00, wid: 2.20, hgt: 2.60, wheelbase: 4.80, wheelR: 0.42, cabinH: 1.05 },
  };
  function _simpleDims(type) {
    return _SIMPLE_DIMS[type] || _SIMPLE_DIMS.car;
  }
  /** 简化 fallback（详细超上限）：侧轮廓 Extrude 曲面车身+座舱
   * （追尾/环绕不读成方块），mesh ~20，保留位姿/转向/滚动/语义灯
   * 契约。显式 isFallback+simplifiedFallback，徽标计数披露；
   * 详细槽位释放或 glTF 就绪后自动升级（见 _maybeUpgradeSimplified）。 */
  function _createSimpleFallbackVehicle(type, id, color) {
    const d = _simpleDims(type);
    const halfL = d.len / 2;
    const halfW = d.wid / 2;
    const bodyTop = d.hgt - d.cabinH;
    const group = new THREE.Group();
    const bodyMat = new THREE.MeshStandardMaterial({
      color, metalness: 0.25, roughness: 0.32 });
    const glassMat = new THREE.MeshStandardMaterial({
      color: 0x3a4c5e, metalness: 0.35, roughness: 0.28 }); // exempt: glass
    const extrudeProfile = (pts, width, mat) => {
      const shape = new THREE.Shape();
      shape.moveTo(pts[0][0], pts[0][1]);
      shape.splineThru(pts.slice(1).map(([x, y]) => new THREE.Vector2(x, y)));
      shape.closePath();
      const geo = new THREE.ExtrudeGeometry(shape, {
        depth: width, bevelEnabled: true, bevelThickness: 0.03,
        bevelSize: 0.03, bevelSegments: 2, curveSegments: 10, steps: 1,
      });
      geo.translate(0, 0, -width / 2);
      const mesh = new THREE.Mesh(geo, mat);
      mesh.castShadow = true;
      return mesh;
    };
    let body;
    let cabin;
    if (type === 'truck') {
      // 驾驶室 + 货箱阶梯轮廓（货箱本身方正，轮廓仍带倒角/收分）。
      body = extrudeProfile([
        [halfL, 0.28], [halfL, 0.95], [halfL - 0.55, 1.02],
        [halfL - 1.55, 1.02], [halfL - 1.62, bodyTop],
        [-halfL + 0.08, bodyTop], [-halfL, bodyTop - 0.10],
        [-halfL, 0.28],
      ], d.wid - 0.10, bodyMat);
      cabin = extrudeProfile([
        [halfL - 0.10, bodyTop - 0.55], [halfL - 0.28, d.hgt - 0.28],
        [halfL - 0.62, d.hgt], [halfL - 1.55, d.hgt],
        [halfL - 1.62, bodyTop - 0.55],
      ], d.wid - 0.24, glassMat);
    } else {
      body = extrudeProfile([
        [halfL - 0.10, 0.16], [halfL, 0.34], [halfL - 0.06, bodyTop - 0.18],
        [halfL - 0.72, bodyTop], [-halfL + 0.55, bodyTop],
        [-halfL + 0.10, bodyTop - 0.14], [-halfL, 0.40],
        [-halfL + 0.08, 0.16],
      ], d.wid - 0.08, bodyMat);
      const cabFront = type === 'suv' ? halfL - 1.05 : halfL - 1.08;
      const cabRear = type === 'suv' ? -halfL + 0.55 : -halfL + 0.82;
      cabin = extrudeProfile([
        [cabFront, bodyTop - 0.06], [cabFront - 0.42, d.hgt - 0.10],
        [cabFront - 0.72, d.hgt], [cabRear + 0.38, d.hgt],
        [cabRear, bodyTop + 0.10], [cabRear - 0.08, bodyTop - 0.06],
      ], d.wid - 0.42, glassMat);
    }
    group.add(body, cabin);
    // 车顶盖板（车身色）：座舱不再一整块黑玻璃板（R6 去玩具，
    // mesh 预算 23+1<25）。
    if (type !== 'truck') {
      const roofCap = new THREE.Mesh(
        new THREE.BoxGeometry(d.len * 0.34, 0.045, d.wid - 0.52), bodyMat);
      roofCap.position.set(-0.12, d.hgt - 0.01, 0);
      roofCap.castShadow = true;
      group.add(roofCap);
    }
    // 前后保险杠收分条 + 侧裙：追尾机位有层次，不是一整块板。
    const trimMat = new THREE.MeshStandardMaterial({
      color: 0x16181c, roughness: 0.65 });
    const mkTrim = (x, y, len, hgt, wid) => {
      const m = new THREE.Mesh(new THREE.BoxGeometry(len, hgt, wid), trimMat);
      m.position.set(x, y, 0);
      group.add(m);
      return m;
    };
    mkTrim(halfL - 0.02, 0.30, 0.14, 0.24, d.wid - 0.12);
    mkTrim(-halfL + 0.02, 0.32, 0.14, 0.26, d.wid - 0.12);
    // 侧裙条由轮拱环替代（R5 mesh 预算 <25：拱进、裙出）。
    const tireMat = new THREE.MeshStandardMaterial({ color: 0x111111, roughness: 0.85 });
    const hubMat = new THREE.MeshStandardMaterial({
      color: 0x767f8a, metalness: 0.55, roughness: 0.38 }); // exempt: wheel hub
    const wheelGeo = new THREE.CylinderGeometry(d.wheelR, d.wheelR, 0.24, 18);
    wheelGeo.rotateX(Math.PI / 2);
    // 圆形轮毂盘（R6）：旧五边形轮毂侧面读成灰色多边形贴纸
    // （玩具感）；20 边圆盘+石墨灰与胎面同宽齐平，零增 mesh。
    const hubGeo = new THREE.CylinderGeometry(d.wheelR * 0.56, d.wheelR * 0.56, 0.25, 20);
    hubGeo.rotateX(Math.PI / 2);
    const wheels = [];
    const frontAxle = new THREE.Group();
    frontAxle.position.set(d.wheelbase / 2, d.wheelR, 0);
    const rearAxle = new THREE.Group();
    rearAxle.position.set(-d.wheelbase / 2, d.wheelR, 0);
    const trackZ = halfW - 0.13;
    [[frontAxle, -trackZ, true], [frontAxle, trackZ, true],
     [rearAxle, -trackZ, false], [rearAxle, trackZ, false]].forEach(([axle, z, front]) => {
      const wheel = new THREE.Group();
      const tire = new THREE.Mesh(wheelGeo, tireMat);
      tire.castShadow = true;
      const hub = new THREE.Mesh(hubGeo, hubMat);
      wheel.add(tire, hub);
      wheel.userData.rollAxis = 'z';
      wheel.name = front ? 'wheel_F' : 'wheel_R';
      if (front) {
        const kingpin = new THREE.Group();
        kingpin.position.set(0, 0, z);
        kingpin.add(wheel);
        axle.add(kingpin);
        wheel.userData.kingpin = kingpin;
      } else {
        wheel.position.set(0, 0, z);
        axle.add(wheel);
      }
      wheels.push(wheel);
    });
    // 轮拱露出（R5）：深色拱环（RingGeometry 一 mesh/轮，
    // 守简化版 mesh 预算 <25）贴车身侧面外皮，车轮不再半埋
    // 进侧板读成贴纸；拱在 sprungGroup 内随车身俯仰。
    const archMat = new THREE.MeshStandardMaterial({
      color: 0x1b2027, roughness: 0.9, side: THREE.DoubleSide });
    const archGeo = new THREE.RingGeometry(
      d.wheelR + 0.02, d.wheelR + 0.075, 28, 1, 0, Math.PI);
    [d.wheelbase / 2, -d.wheelbase / 2].forEach((ax) => {
      [-1, 1].forEach((side) => {
        const arch = new THREE.Mesh(archGeo, archMat);
        arch.name = 'wheel_arch';
        arch.position.set(ax, d.wheelR, side * (halfW + 0.012));
        group.add(arch);
      });
    });
    group.add(frontAxle, rearAxle);
    group.userData.frontAxle = frontAxle;
    group.userData.rearAxle = rearAxle;
    group.userData.wheels = wheels;
    group.userData.wheelRadius = d.wheelR;
    group.userData.dimensions = { ...d };
    const lightY = Math.min(0.72, bodyTop - 0.12);
    const mkLight = (name, x, y, z, hex, wid) => {
      // 灯片内嵌齐平（R6）：盒深 0.05、面与车头/尾轮廓齐平
      // 不外凸；基础色压暗（熄灯不读成黄/红方块），点亮时
      // _setVehicleLights 写 emissive 语义色+强度。
      const m = new THREE.Mesh(new THREE.BoxGeometry(0.05, 0.09, wid || 0.42),
        new THREE.MeshStandardMaterial({
          color: hex, emissive: hex, emissiveIntensity: 0.08, roughness: 0.2 }));
      m.name = name;
      m.position.set(x, y, z);
      group.add(m);
      return m;
    };
    const lightZ = halfW - 0.36;
    const turnZ = halfW - 0.15;
    group.userData.headlights = [
      mkLight('headlight_L', halfL - 0.04, lightY, -lightZ, 0xd8d2c2),
      mkLight('headlight_R', halfL - 0.04, lightY, lightZ, 0xd8d2c2)];
    // 贯穿尾灯条即刹车段（R5 分段：内红条/外黄转向段；
    // 独立左右刹车片并入贯穿条，守简化版 mesh 预算）。
    group.userData.brakeLights = [
      mkLight('brakelight_bar', -halfL + 0.015, lightY, 0, 0x8f1414, d.wid - 0.34)];
    group.userData.turnSignals = {
      FL: mkLight('turnsignal_FL', halfL - 0.04, lightY, -turnZ, 0x9a6208, 0.16),
      FR: mkLight('turnsignal_FR', halfL - 0.04, lightY, turnZ, 0x9a6208, 0.16),
      RL: mkLight('turnsignal_RL', -halfL + 0.04, lightY, -turnZ, 0x9a6208, 0.16),
      RR: mkLight('turnsignal_RR', -halfL + 0.04, lightY, turnZ, 0x9a6208, 0.16),
    };
    group.userData.lightAnchors = {
      brakeX: -halfL - 0.01, brakeY: lightY, brakeZ: lightZ,
      turnFrontX: halfL + 0.01, turnRearX: -halfL - 0.01,
      turnY: lightY, turnZ,
      headX: halfL + 0.01, headY: lightY, headZ: lightZ,
    };
    group.name = 'fallback_simple_' + type + '_' + id;
    group.userData.isFallback = true;
    group.userData.simplifiedFallback = true;
    group.userData.fallbackType = type;
    return group;
  }

  function _createFallbackVehicle(type, id, simplified) {
    const COLOR_MAP = {
      su7: 0x1d4a73,    // 海湾蓝（压饱和，R6 去玩具）
      sedan: 0x24507e,   // 深蓝灰
      car: 0x24507e,
      truck: 0x454a4f,   // 深灰
      suv: 0x2c4f38,     // 深绿灰
      pedestrian: 0xcc8844,
    };
    const color = COLOR_MAP[type] || 0xcccccc;
    let group;
    if (simplified && type !== 'pedestrian') {
      group = _createSimpleFallbackVehicle(type, id, color);
    } else if (type === 'pedestrian' || type === 'truck') {
      group = _buildObstacle(type, color);
    } else {
      // 座舱色压暗一档：与车身同色时侧面读成一整块板（R4 特写）。
      const cabinColor = new THREE.Color(color).multiplyScalar(0.45).getHex();
      group = _buildSedan(color, cabinColor, false);
    }
    group.name = 'fallback_' + type + '_' + id;
    group.userData.isFallback = true;
    group.userData.fallbackType = type;

    if (type !== 'pedestrian') {
      // sprungGroup：非车轴子部件（车身/内饰/灯）随俯仰侧倾，
      // 前后轴与接触阴影留在根部贴地——与 glTF 路径同一口径。
      const sprungGroup = new THREE.Group();
      sprungGroup.name = 'sprungGroup';
      const keepAtRoot = new Set([
        group.userData.frontAxle, group.userData.rearAxle,
      ].filter(Boolean));
      const move = [];
      group.children.forEach((child) => {
        const isShadow = child.isMesh && child.renderOrder === -1 &&
          child.geometry && child.geometry.type === 'PlaneGeometry';
        if (!keepAtRoot.has(child) && !isShadow) move.push(child);
      });
      move.forEach((child) => { group.remove(child); sprungGroup.add(child); });
      group.add(sprungGroup);
      group.userData.sprungGroup = sprungGroup;
    }
    return group;
  }

  /** 从 glTF 创建车辆/行人。
   *  getModel() 返回的已经是 THREE.Group（非 loader 原始 {scene}），
   *  直接使用，不要再次 clone 或走 .scene，否则会浪费一份完整模型并
   *  让大模型加载时产生额外卡顿。
   *  行人只显示躯干+头+腿，不注入方向盘/车漆/车轮动画。 */
  function _createGltfVehicle(gltf, id, type) {
    const scene = gltf;
    scene.name = 'gltf_' + id;
    // clone() 不深拷贝 userData 引用，重建 wheel/light 引用
    _relinkWheelUserData(scene);
    if (type === 'pedestrian') {
      // 行人：无车漆、无方向盘、无灯光节点
      return scene;
    }
    // 应用车漆升级
    if (type === 'su7') _cleanSu7Exterior(scene);
    _applyCarPaintToScene(scene, _envMap);
    // NPC 逐车车漆（自车 su7 授权模型跳过）
    _applyNpcPaint(scene, id, type);
    // 新能源绿牌（京A6666666，前后各一块）
    if (type === 'su7') _applyNewEnergyPlate(scene, '京A6666666');
    // 注入方向盘：sedan/suv/truck 由 gen_models.py 生成，只有四个外露车轮、
    // 没有内饰，需要程序化补一个方向盘以提供转向反馈。SU7 是授权高精度模型，
    // 驾驶位自带方向盘（interior.009 @ 左舵驾驶位），不能再叠一个丑的。
    if (type !== 'su7') scene.add(_createSteeringWheel());

    // M5: 创建 sprungGroup 并将非车轮/车桥子部件移入，车身俯仰侧倾时车轮始终贴地
    const sprungGroup = new THREE.Group();
    sprungGroup.name = 'sprungGroup';

    const wheelNodes = new Set();
    const ud = scene.userData || {};
    if (ud.frontAxle) wheelNodes.add(ud.frontAxle);
    if (ud.rearAxle) wheelNodes.add(ud.rearAxle);
    if (Array.isArray(ud.wheels)) {
      ud.wheels.forEach(w => {
        wheelNodes.add(w);
        if (w.parent && w.parent !== scene) wheelNodes.add(w.parent);
      });
    }

    const nonWheelChildren = [];
    for (let i = 0; i < scene.children.length; i++) {
      const child = scene.children[i];
      const name = (child.name || '').toLowerCase();
      const isWheelOrAxle = wheelNodes.has(child) ||
        name.includes('wheel') || name.includes('axle') || name.includes('tire') || name.includes('rim');
      if (!isWheelOrAxle) {
        nonWheelChildren.push(child);
      }
    }
    nonWheelChildren.forEach(child => {
      scene.remove(child);
      sprungGroup.add(child);
    });
    scene.add(sprungGroup);
    scene.userData.sprungGroup = sprungGroup;

    return scene;
  }

  /** 每帧更新 glTF 车辆/行人：前轴转向 + 车轮旋转 + 灯光 */
  function _updateGltfVehicle(entry, v, dt, type) {
    const vis = _getVisGroup(entry);
    if (!vis) return;
    // 行人：无方向盘/车轮/灯光动画
    if (type === 'pedestrian') return;
    // SceneDirector normalizes the dashboard contract to `speed` (m/s).
    // Keep speed_mps as a compatibility alias for standalone callers.
    const speed_mps = v
      ? (Number.isFinite(v.speed_mps) ? v.speed_mps
        : (Number.isFinite(v.speed) ? v.speed : 0))
      : 0;

    // 车轮里程（沿车头方向累计位移）：每帧只算一次、所有车轮共享同一个值，
    // 否则在 vis.traverse 里逐轮调用会重复累加 entry._odoPrevX，导致第 2 个
    // 起的车轮 dx=0 永不转动。里程只与"实际走过的路程"相关，与渲染帧率 /
    // 速度信号抖动完全解耦——车速不变时车轮匀速滚动，不再忽快忽慢。
    const wheelOdo = _advanceWheelOdometry(entry, v, dt, speed_mps);

    // 前轴转向：glTF 模型 axle_front（含 wheel_FL/wheel_FR）整体绕 Y 旋转。
    // 仿真 steer>0 会让 ENU y/heading 增大，即左转；THREE +Y 也把 +X
    // 车头转向 -Z（左侧），所以不再额外取反。steer<0 正确显示右转。
    // 1:1 映射（2026-08 修复）：后端 step_bicycle 的 steer 就是前轮转角 δ，
    // 直接显示 —— 变道 0.05-0.1 rad ≈ 3-6°（可见），掉头满舵 0.45-0.60 rad
    // ≈ 26-34°（真实前轮最大转角）。旧乘子 0.6 把前轮角又缩小 40%，
    // 变道时前轮只转 2-3.5° 肉眼不可见 → "前轮不会动"。
    // 死区滤波：|steer| < 0.005 时视为 0，避免直路巡航时方向盘和车轮微动。
    const steering = _steeringVisualState(entry && entry.steerAngle);

    /* 节点缓存（性能）：旧实现每车每帧 traverse 三次找前轮/方向盘/
     * 滚动轮。节点集只随 group 更换而变，缓存后每帧只写 rotation。 */
    if (!entry._animNodes || entry._animNodesFor !== vis) {
      const frontWheels = [];
      const rollWheels = [];
      const legacySteering = [];
      let steeringWheelPivot = null;
      const fa0 = vis.userData && vis.userData.frontAxle;
      if (fa0) {
        fa0.traverse((child) => {
          if (child.isMesh && !_isSteeringWheelNode(child.name) &&
              /wheel|tire|tyre/i.test(child.name || '')) {
            frontWheels.push(child);
          }
        });
      }
      vis.traverse((child) => {
        if (!steeringWheelPivot && child.name === 'steering_wheel_pivot') {
          steeringWheelPivot = child;
        }
        const name = (child.name || '').toLowerCase();
        if (name.includes('steering') || name.includes('steer') ||
            name.includes('handle')) {
          legacySteering.push(child);
        }
        if (child.isMesh && !_isSteeringWheelNode(child.name) &&
            (name.includes('wheel') || name.includes('tire') ||
             name.includes('tyre'))) {
          rollWheels.push(child);
        }
      });
      entry._animNodes = { frontWheels, rollWheels, legacySteering, steeringWheelPivot };
      entry._animNodesFor = vis;
    }
    const nodes = entry._animNodes;

    /* 前轴转向：每个前轮绕自身垂直轴(kingpin)原地转向，轮心不动，
     * 不整体 yaw axle_front（满舵时车轮会脱离轮拱“漂移”）。 */
    const fa = vis.userData && vis.userData.frontAxle;
    if (fa) {
      fa.rotation.y = 0;
      nodes.frontWheels.forEach((child) => {
        child.rotation.y = steering.frontAxleYaw;
      });
    }

    if (nodes.steeringWheelPivot) {
      // 真实 pivot：柱/毂/辐条共享同一物理转向轴。
      nodes.steeringWheelPivot.rotation.x = steering.steeringWheelRoll;
    } else {
      // 兼容外部 glTF 的旧 steering_wheel 节点。
      nodes.legacySteering.forEach((child) => {
        child.rotation.z = steering.steeringWheelRoll;
      });
    }

    // 车轮滚动：里程累计与帧率解耦；转向与滚动是独立自由度。
    const wheelAngle = (wheelOdo / 0.35) % (Math.PI * 2);
    nodes.rollWheels.forEach((child) => {
      if (child.userData && child.userData.rollAxis === 'z') {
        child.rotation.z = wheelAngle;
      } else {
        child.rotation.x = wheelAngle;
      }
    });
  }

  // ── 公共 API ──

  /** 换组（fallback→glTF / 简化升级 / 换 type / 新建）时重置
   * 全部逐车视觉引用与最后已知：sprungGroup/动画节点/灯光 rig
   * 绝不指向已 dispose 的旧组；lightState/noSignal/hasLastKnown/
   * modelStatus/steer 一并清零（R4），冻结态直调 updateVehicle
   * 立即走无信号，不许把旧组的灯光/转向/模型状态套到新组。
   * 位姿 lastPose 保留（同一实体位置仍可信，冻结补写新组）。 */
  function _resetEntryVisual(entry) {
    entry.lights = null;
    entry.sprungGroup = null;
    entry._animNodes = null;
    entry._animNodesFor = null;
    entry._poseAppliedToGroup = null;
    entry.headlightSpotL = entry.headlightSpotR = null;
    entry.headlightFlareL = entry.headlightFlareR = null;
    entry.brakePointLight = null;
    entry.rearFogGlow = null;
    entry.headlightCarpet = entry.brakeCarpet = null;
    entry.headlightBeams = null;
    entry.headlightBeamMat = null;
    entry._stateMarker = null;
    entry._markerColor = null;
    entry._markerOpacity = null;
    entry._markerRearArcVisible = false;
    entry._lastVehicleInput = null;
    entry._lastLightState = null;
    entry._lastBlinkOn = null;
    entry._lastLightEnv = null;
    entry._lastEffectiveLights = null;
    entry._lightState = { brake: false, turnL: false, turnR: false,
      head: false, clearance: false, fog: false };
    entry._noSignal = true;
    entry._hasLastKnown = false;
    entry._modelStatus = null;
    entry.steerAngle = 0;
  }

  /** 同 id 换 type：旧组/旧 glTF/旧灯光最后已知全部作废重建，
   * 不许把 sedan 的模型与灯光状态套到 truck 身上（拒绝静默沿用）。
   * 位姿最后已知保留（同一实体位置仍可信），灯光无最后已知，
   * 冻结态走无信号静态。 */
  function _rebuildForTypeChange(entry, id, type) {
    if (entry.group) {
      vehicleGroup.remove(entry.group);
      _disposeGroup(entry.group);
    }
    entry.group = null;
    entry.modelData = null;
    entry.modelType = null;
    entry.type = type;
    entry._odoPrevX = undefined;
    entry._odoPrevY = undefined;
    entry._odoDist = 0;
    _resetEntryVisual(entry);
  }

  /** 简化 fallback 升级策略：详细槽位释放（车辆减少）后，
   * 在场简化车按 present 顺序逐辆升级为详细 fallback；
   * glTF 就绪时 updateVehicle 的换组路径优先于此。 */
  function _maybeUpgradeSimplified(store, frozen) {
    let detailed = 0;
    for (const { id } of _lastPresent) {
      const e = vehicleMap.get(id);
      if (e && e.group && e.group.userData && e.group.userData.isFallback &&
          !e.group.userData.simplifiedFallback) detailed++;
    }
    if (detailed >= MAX_DETAILED_FALLBACK) return;
    for (const { id, type } of _lastPresent) {
      if (detailed >= MAX_DETAILED_FALLBACK) break;
      const entry = vehicleMap.get(id);
      if (!entry || !entry.group || !entry.group.userData ||
          !entry.group.userData.simplifiedFallback) continue;
      const lastIn = entry._lastVehicleInput;
      const ms = getModelState(_resolveNpcModelType(id, type,
        !!(lastIn && (lastIn.parked_fixed === true ||
          lastIn.is_parked === true)))).status;
      if (ms === 'ready' || ms === 'degraded') continue;  // glTF 就绪交给换组
      const raw = entry._lastVehicleInput ||
        (store && id === 'ego' ? store.ego : null);
      vehicleGroup.remove(entry.group);
      _disposeGroup(entry.group);
      entry.group = null;
      _resetEntryVisual(entry);
      updateVehicle(id, raw, type, store, { frozen });
      detailed++;
    }
  }

  /** 把已净化位姿写到当前 group（贴地高度/坡道俯仰/簧上姿态）。 */
  function _applyPose(entry, pose, store) {
    const [tx, , tz] = worldToThree(pose.x, pose.y, 0);
    const roadZ = store ? roadHeightAt(store, pose.x, pose.y, pose.z) : pose.z;
    const ty = finiteNumber(roadZ, pose.z) + VEHICLE_GROUND_Y;
    const slopePitch = (!pose.parked && store)
      ? finiteNumber(roadPitchAt(store, pose.x, pose.y, pose.heading, roadZ), 0)
      : 0;
    entry.group.position.set(tx, ty, tz);
    entry.group.rotation.set(0, headingToRotationY(pose.heading), slopePitch);
    entry.steerAngle = pose.steer;
    // sprungGroup 永远取当前 group 的（换组后旧引用已重置，防写死组）。
    const sprung = (entry.group.userData && entry.group.userData.sprungGroup) || null;
    entry.sprungGroup = sprung;
    if (sprung) {
      sprung.rotation.z = -pose.pitch;
      sprung.rotation.x = pose.roll;
    }
    entry._poseAppliedToGroup = entry.group;
    entry.group.visible = true;
  }

  /** 添加或更新一辆车。options.frozen 显式给出时以其为准；否则按
   * store 新鲜度判读：stale/disconnected/unknown 时位姿同步冻结在
   * 最后已知（H1），新注入的移动位姿一律不落到画面。 */
  function updateVehicle(id, vehicleData, type, store, options) {
    // dispose 后守卫（R5）：已释放实例不许被迟到帧复活——
    // 不建车、不挂徽标、不写 scene，探针保持空场。
    if (_disposed) return null;
    id = normalizeEntityId(id);
    if (id === null) return null;
    _ensureEnvMap(renderer, scene);

    let entry = vehicleMap.get(id);
    if (!entry) {
      entry = {
        group: null, lights: null, modelData: null, modelType: null,
        steerAngle: 0, type, lastPose: null, sprungGroup: null,
      };
      vehicleMap.set(id, entry);
    }
    if (entry.type !== type) _rebuildForTypeChange(entry, id, type);
    /* NPC 车型多样化：'car' → 按 id 稳定分配 sedan/suv/truck。
     * entry.type 保留原始实体类型（换型检测口径不变），以下模型
     * 解析/状态/回退一律用解析后的车型。 */
    type = _resolveNpcModelType(id, type,
      !!(vehicleData && (vehicleData.parked_fixed === true ||
        vehicleData.is_parked === true)));

    const frozen = (options && typeof options.frozen === 'boolean')
      ? options.frozen
      : (hasFreshnessSignal(store)
        ? !freshnessAnimates(freshnessOf(store)) : false);

    // Only clone a cached glTF when this vehicle has not adopted it yet,
    // or when the desired model changed and the better one has arrived
    // (ego: sedan stand-in first, upgrade to SU7 once it loads).
    // Calling getModel() unconditionally here cloned the full SU7 hierarchy
    // (169k triangles/materials) on every animation frame.
    if (entry.group && entry.group.userData &&
        entry.group.userData.isFallback &&
        entry.group.userData.fallbackType &&
        entry.group.userData.fallbackType !== type) {
      vehicleGroup.remove(entry.group);
      _disposeGroup(entry.group);
      entry.group = null;
      entry.modelData = null;
      entry.modelType = null;
      _resetEntryVisual(entry);
    }
    const wantsSwap = !!entry.modelData && entry.modelType !== type;
    const gltf = (!entry.modelData || wantsSwap) ? getModel(type) : null;
    if (gltf) {
      if (entry.group) {
        vehicleGroup.remove(entry.group);
        _disposeGroup(entry.group);
        entry.group = null;
        _resetEntryVisual(entry);
      }
      entry.modelData = gltf;
      entry.modelType = type;
      entry.group = _createGltfVehicle(gltf, id, type);
      vehicleGroup.add(entry.group);
      _resetEntryVisual(entry);

      const ud = entry.group.userData || {};
      const hasCompleteSemanticLights = ud.brakeLights && ud.turnSignals && ud.headlights;
      const hasRawSu7Lights = !!ud.su7RawLights;
      entry.lights = hasCompleteSemanticLights || hasRawSu7Lights ? null : createVehicleLights(entry.group, {
        brake: !ud.brakeLights,
        turn: !ud.turnSignals,
        head: !ud.headlights,
      });
      if (entry.lights) {
        entry.group.add(entry.lights.group);
      }
    }

    if (!entry.group) {
      // 详细 fallback 上限：ego 恒详细，NPC 超限降级简化车模（显式计数）。
      let detailedCount = 0;
      vehicleMap.forEach((other, otherId) => {
        if (otherId !== id && other.group && other.group.userData &&
            other.group.userData.isFallback &&
            !other.group.userData.simplifiedFallback) detailedCount++;
      });
      const simplified = id !== 'ego' && detailedCount >= MAX_DETAILED_FALLBACK;
      entry.modelType = null;  // 简模占位：同源回报走 'fallback'
      entry.group = _createFallbackVehicle(type, id, simplified);
      vehicleGroup.add(entry.group);
      _resetEntryVisual(entry);
      const fud = entry.group.userData || {};
      const hasSemantic = fud.brakeLights && fud.turnSignals && fud.headlights;
      entry.lights = (type === 'pedestrian' || hasSemantic)
        ? null : createVehicleLights(entry.group);
      if (entry.lights && entry.lights.group) {
        entry.group.add(entry.lights.group);
      }
    }

    // 同源回报：自车此刻实际渲染的是哪个模型，降级芯片只认这个值，
    // 不许用 loaded 清单推断（sedan loaded ≠ 自车已换上轿车模型）。
    if (id === 'ego') {
      reportEgoRenderedModel(entry.modelData ? entry.modelType : 'fallback');
    }

    if (frozen) {
      // H1：冻结位姿同步——只把最后已知位姿补写到（可能刚换的）新组，
      // 绝不消费本帧注入的新位姿/转向/姿态。
      if (entry.lastPose && entry._poseAppliedToGroup !== entry.group) {
        _applyPose(entry, entry.lastPose, store);
      } else if (!entry.lastPose) {
        entry.group.visible = false;  // 无最后已知：不编造原点位置
      }
      // R4 直调即时状态：换组后最后已知已清 → 立即无信号
      // （灯光全灭/steer 归零/modelStatus 取当前注册表），
      // 不等下一帧 update 才更新探针/呈现；有最后已知则保留。
      const hasLastKnown = !!(entry._lastVehicleInput &&
        entry._lastLightState);
      entry._hasLastKnown = hasLastKnown;
      entry._noSignal = !hasLastKnown;
      entry._lightState = hasLastKnown
        ? { ...entry._lastLightState }
        : { brake: false, turnL: false, turnR: false,
            head: false, clearance: false, fog: false };
      if (!hasLastKnown) entry.steerAngle = 0;
      entry._modelStatus = getModelState(type).status;
      return entry;
    }

    if (vehicleData) {
      const pose = sanitizePose(vehicleData, entry.lastPose);
      if (!pose) {
        entry.group.visible = false;  // NaN/Inf 且无历史：不瞬移原点
        return entry;
      }
      entry.lastPose = pose;
      _applyPose(entry, pose, store);
    } else if (entry.lastPose && entry._poseAppliedToGroup !== entry.group) {
      // 换组/升级重建后无新数据：把最后已知位姿补写到新组，
      // 不许新组停在原点冒充车辆位置。
      _applyPose(entry, entry.lastPose, store);
    }

    return entry;
  }

  /* ── tick() 已删除 ──
   *
   * MVC 重构后 Layer 树只调 view.update()，不调 view.tick()。
   * 车轮转向/滚动 + 灯光控制等每帧动画已全部合并到 update() 中。
   * 若需单独驱动动画，直接调 update(store, now) 即可。 */


  /** 释放一个车辆 group 的独占资源（V-C3 dispose 边界）：
   *  - 共享几何/材质/纹理（userData.sharedResource：glTF 原型几何、
   *    _buildSedan 共享几何、灯片几何、接触阴影纹理等）绝不 dispose，
   *    否则删一辆车会误杀缓存原型与其他车辆（旧实现正是如此）；
   *  - 材质逐车克隆，可释放；材质贴图默认与原型共享，只释放标记
   *    ownedResource 的（如每车新能源牌纹理）；
   *  - Set 去重：同一资源被多 mesh 引用只 dispose 一次。 */
  function _disposeGroup(group) {
    if (!group || !group.traverse) return;
    const geos = new Set();
    const mats = new Set();
    const texs = new Set();
    group.traverse((child) => {
      // Sprite 几何是 THREE 全局共享单例，单车 dispose 误杀会让
      // 所有 Sprite 失效——永远跳过。
      if (child.geometry && !child.isSprite &&
          !(child.geometry.userData && child.geometry.userData.sharedResource)) {
        geos.add(child.geometry);
      }
      const materials = Array.isArray(child.material)
        ? child.material : (child.material ? [child.material] : []);
      materials.forEach((m) => {
        if (!m || (m.userData && m.userData.sharedResource)) return;
        mats.add(m);
        ['map', 'emissiveMap', 'aoMap', 'normalMap', 'roughnessMap',
         'metalnessMap', 'alphaMap', 'bumpMap', 'lightMap'].forEach((k) => {
          const tex = m[k];
          if (tex && tex.userData && tex.userData.ownedResource) texs.add(tex);
        });
      });
      if (child.material && child.material.map &&
          child.material.map.userData &&
          child.material.map.userData.ownedResource) {
        texs.add(child.material.map);
      }
    });
    texs.forEach((t) => t.dispose && t.dispose());
    mats.forEach((m) => m.dispose && m.dispose());
    geos.forEach((g) => g.dispose && g.dispose());
  }

  /** 移除车辆：同步在场名单与徽标（不留已删车辆的计数幽灵）。 */
  function removeVehicle(id) {
    if (_disposed && vehicleMap.size === 0) return;
    id = normalizeEntityId(id);
    if (id === null) return;
    if (id === 'ego') reportEgoRenderedModel(null);
    const entry = vehicleMap.get(id);
    if (!entry) return;
    if (entry.group) {
      vehicleGroup.remove(entry.group);
      _disposeGroup(entry.group);
    }
    vehicleMap.delete(id);
    _lastPresent = _lastPresent.filter((p) => p.id !== id);
    if (!_disposed) _refreshPresentation(_lastStore);
  }

  /** 清理 */
  function dispose() {
    if (_disposed) return;
    _disposed = true;
    vehicleMap.forEach((entry, id) => removeVehicle(id));
    vehicleMap.clear();
    scene.remove(vehicleGroup);
    if (_pmrem) {
      _pmrem.dispose();
      _pmrem = null;
    }
    if (_envMap && _envMapOwned) {
      _envMap.dispose();
    }
    _envMap = null;
    _envMapOwned = false;
    if (_badgeEl && _badgeEl.remove) _badgeEl.remove();
    _badgeEl = null;
    _badgeTitleEl = null;
    _badgeDetailEl = null;
    _badgeRetryBtn = null;
    _badgeText = '';
    _badgeSlotsInUse.delete(_badgeSlot);  // 槽位归还复用
    _badgeSlotHeights.delete(_badgeSlot);
    if (_unsubscribeModelState) _unsubscribeModelState();
  }

  function getVehicleGroup() { return vehicleGroup; }
  function getVehicleMap() { return vehicleMap; }

  /** 语义灯材质整体降亮度（stale 等冻结态）：_setVehicleLights 每帧
   * 先写绝对强度，这里再乘系数。token 保证同一帧重复调用幂等不
   * 累积衰减；ads/后雾/前雾/氛围由 _setVehicleLights dimFactor 同步降。 */
  function _dimSemanticLights(vis, token) {
    const ud = vis.userData || {};
    const meshes = [];
    const pushAll = (v) => {
      if (Array.isArray(v)) meshes.push(...v);
      else if (v && typeof v === 'object') {
        Object.values(v).forEach((x) => {
          if (Array.isArray(x)) meshes.push(...x); else if (x) meshes.push(x);
        });
      } else if (v) meshes.push(v);
    };
    pushAll(ud.brakeLights);
    pushAll(ud.headlights);
    pushAll(ud.turnSignals);
    // ads/前雾/氛围/后雾已在 _setVehicleLights 按 dimFactor 降过，
    // 这里再乘会双重衰减（1.2→0.48），故只 dim 语义主灯。
    if (ud.su7RawLights) {
      pushAll(ud.su7RawLights.front);
      pushAll(ud.su7RawLights.rear);
    }
    const seen = new Set();
    meshes.forEach((mesh) => {
      const mats = Array.isArray(mesh && mesh.material)
        ? mesh.material : (mesh && mesh.material ? [mesh.material] : []);
      mats.forEach((m) => {
        if (!m || seen.has(m)) return;
        seen.add(m);
        if (!m.userData || typeof m.userData !== 'object') m.userData = {};
        if (token !== undefined && m.userData._vc3DimToken === token) return;
        if (token !== undefined) m.userData._vc3DimToken = token;
        if (typeof m.emissiveIntensity === 'number' &&
            Number.isFinite(m.emissiveIntensity)) {
          m.emissiveIntensity *= FROZEN_DIM_FACTOR;
        }
      });
    });
  }

  /** Layer 树每帧调用：从 store 同步 ego + entities → 创建/更新/删除车辆 + 动画 */
  let _frameSeq = 0;
  function update(store, now) {
    if (_disposed || !store) return;
    _frameSeq++;
    const nowMs = finiteNumber(now, undefined);
    const dt = lastUpdateMs === null || nowMs === undefined
      ? 1 / 60
      : Math.min(0.1, Math.max(0, (nowMs - lastUpdateMs) / 1000));
    lastUpdateMs = nowMs === undefined ? lastUpdateMs : nowMs;

    // 先判新鲜度再同步位姿：冻结态新位姿一律不落画面（H1）。
    const frozen = !freshnessAnimates(_currentFreshness(store));

    // 收集所有需要渲染的实体（ego + 其他车辆/NPC）；Map 索引防 O(N²)。
    const activeIds = new Set();
    const present = [];
    const entityById = new Map();
    // ego 选型：优先 SU7；SU7 还没到/失败而轿车模型已就绪时真切换
    // 用轿车模型呈现（不再顶着蓝方块等 SU7）；两者都没到才简模占位，
    // 任一到达后 updateVehicle 自动换上、SU7 后到再升级回 SU7
    // （换 type 走 _rebuildForTypeChange 清旧组，不叠双模型）。
    const egoType = hasModel('su7') ? 'su7'
      : (hasModel('sedan') ? 'sedan' : 'su7');
    const VEHICLE_TYPES = new Set(['car', 'suv', 'truck', 'pedestrian']);
    // store.entities 是混合实体流：信号灯/ETC/停车线/标志由其它
    // 面渲染，不是未知车型，不计异常（否则展厅常态误报）。
    const NON_VEHICLE_TYPES = new Set(['traffic_light', 'tl', 'etc_gate',
      'stop_line', 'sign', 'cone', 'obstacle', 'building', 'tree']);
    // entities 非数组（对象/字符串/数字等上游畸形）计数披露
    // （R5）：静默按空场处理会把实体流故障读成「路上没车」。
    // 缺失/null 视为未提供不计异常。
    const entitiesNotArray = (store.entities !== undefined &&
      store.entities !== null && !Array.isArray(store.entities)) ? 1 : 0;
    const entities = Array.isArray(store.entities) ? store.entities : [];
    let ignoredEgoEntities = 0;
    let duplicateIds = 0;
    let unknownTypes = 0;
    let missingIds = 0;
    for (const ent of entities) {
      // 无 id 实体计数披露（R5）：null/非对象/空 id 不建车，
      // 但必须进徽标，不许静默丢弃。
      const entId = (ent && typeof ent === 'object')
        ? normalizeEntityId(ent.id) : null;
      if (entId === null) {
        missingIds++;
        continue;
      }
      // 未知车型只计数披露不建车（P2）：静默丢弃会让上游实体流
      // 故障在画面上读成「路上没车」。
      if (!VEHICLE_TYPES.has(ent.type)) {
        if (!NON_VEHICLE_TYPES.has(ent.type)) unknownTypes++;
        continue;
      }
      // entities 里 id='ego' 不许覆写自车（ego 由 store.ego 权威
      // 驱动，类型 su7）；混入的同名实体只计数披露，不建第二辆。
      if (entId === 'ego') { ignoredEgoEntities++; continue; }
      // 重复 id 只计数披露，保留首个实体，不许后到者静默覆写
      // 已在场车辆的位姿/灯光（P2）。
      if (entityById.has(entId)) { duplicateIds++; continue; }
      entityById.set(entId, ent);
    }
    _ignoredEgoEntities = ignoredEgoEntities;
    _dataIssues = { duplicateIds, unknownTypes,
      ignoredEgo: ignoredEgoEntities, missingIds, entitiesNotArray };

    if (store.ego) {
      activeIds.add('ego');
      present.push({ id: 'ego', type: egoType });
      updateVehicle('ego', store.ego, egoType, store, { frozen });
    }
    for (const [id, ent] of entityById) {
      activeIds.add(id);
      present.push({ id, type: ent.type || 'car' });
      updateVehicle(id, ent, ent.type || 'car', store, { frozen });
    }
    _lastPresent = present;

    // 3. 删除消失的车辆
    for (const id of Array.from(vehicleMap.keys())) {
      if (!activeIds.has(id)) {
        removeVehicle(id);
      }
    }

    // 简化车模升级：详细槽位释放后逐辆升级（glTF 就绪走换组）。
    _maybeUpgradeSimplified(store, frozen);

    // 4. 呈现口径（模型状态 + 新鲜度五态）+ 状态徽标
    const presentation = _refreshPresentation(store, nowMs);

    // 5. 每帧动画：前轴转向 + 车轮旋转 + 灯光。
    // stale/disconnected/unknown 时 animate=false：车轮/转向/闪烁冻结
    // 在最后已知状态，灯光静态降亮度——不假活（F0-C3 五态）。
    const animateVehicle = (id, type) => {
      const entry = vehicleMap.get(id);
      if (!entry) return;
      const rawV = (id === 'ego') ? store.ego : entityById.get(id);
      if (!rawV) return;
      // 冻结态灯光/动画输入只用最后已知，绝不消费本帧新数据；
      // 无最后已知（首帧即 stale/unknown/换 type 后）走无信号
      // 静态：灯光全灭/隐藏，不拿冻结输入编造刹车/转向/大灯。
      const hasLastKnown = !!(entry._lastVehicleInput && entry._lastLightState);
      const noSignal = !presentation.animate && !hasLastKnown;
      const v = presentation.animate
        ? rawV
        : (hasLastKnown ? entry._lastVehicleInput
          : { lights: 0, brake: 0, speed: 0, gear: 'P', z: 0 });
      if (presentation.animate) entry._lastVehicleInput = { ...rawV };
      entry._noSignal = noSignal;
      entry._hasLastKnown = hasLastKnown;

      // glTF 动画（行人跳过方向盘/车轮/灯光）；冻结态整段跳过，
      // 保持最后已知转向/轮角，不编造动画。
      if (entry.modelData) {
        if (presentation.animate) _updateGltfVehicle(entry, v, dt, type);
        // 行人灯光不处理
        if (type === 'pedestrian') return;
      } else if (presentation.animate) {
        // 程序化 fallback（_buildSedan）前轮 kingpin 转向 + 全轮滚动。
        const vis = _getVisGroup(entry);
        if (vis && vis.userData && vis.userData.wheels) {
          const steering = _steeringVisualState(entry && entry.steerAngle);
          const yaw = steering.frontAxleYaw;
          // 前轮转向：绕各自 kingpin（轮心垂直轴，pivot 在轮心）→ 原地转不漂移。
          vis.userData.wheels.forEach((w, wi) => {
            if (w.userData && w.userData.kingpin) {
              w.userData.kingpin.rotation.y = yaw;
            } else if (wi < 2) {
              // 无 kingpin 的 fallback（truck）：前轮组绕自身轮心 yaw。
              w.rotation.y = yaw;
            }
          });
          // 车轮滚动：同样用里程累计（与 glTF 路径共享 _advanceWheelOdometry，
          // 每帧只调一次避免逐轮重复累加）。半径取程序化模型的实际轮胎半径。
          const speed_mps = clampSpeed(finiteNumber(v.speed_mps, finiteNumber(v.speed, 0)));
          const radius = vis.userData.wheelRadius || 0.33;
          const wheelOdo = _advanceWheelOdometry(entry, v, dt, speed_mps);
          const TAU = Math.PI * 2;
          const wheelAngle = (wheelOdo / radius) % TAU;
          vis.userData.wheels.forEach((w) => {
            if (w.userData && w.userData.rollAxis === 'z') {
              w.rotation.z = wheelAngle;
            } else {
              w.rotation.x = wheelAngle;
            }
          });
        }
      }

      // userLightOverride 只在可动画态生效；冻结态不消费新输入。
      const userOverride = (presentation.animate && id === 'ego' &&
          typeof store.userLightOverride === 'number' &&
          Number.isFinite(store.userLightOverride))
        ? store.userLightOverride : null;
      const effectiveLights = presentation.animate
        ? ((userOverride !== null) ? userOverride : v.lights)
        : (hasLastKnown ? entry._lastEffectiveLights : 0);
      const inGarage = typeof v.z === 'number' && Number.isFinite(v.z) && v.z < -1.2;
      // env 嵌套白名单快照（R4 浅拷贝→R5 白名单深拷贝）：
      // store.env 及嵌套 userOverride 被上游原地 mutate
      // （昼夜/天气翻转）不许泄漏进冻结最后已知；消费/存储/
      // 探针读出都走 snapshotLightEnv，非白名单嵌套不进快照。
      const lightEnv = presentation.animate
        ? (inGarage
          ? { ...snapshotLightEnv(store.env || {}), inGarage: true }
          : snapshotLightEnv(store.env))
        : (hasLastKnown
          ? snapshotLightEnv(entry._lastLightEnv)
          : null);
      let ls;
      let blinkOn;
      if (presentation.animate) {
        ls = deriveLightState(effectiveLights, v.brake, lightEnv);
        const freq = isEmergencyBrake(v.brake) ? 4.0 : 1.5;
        blinkOn = nowMs === undefined
          ? true : (((nowMs / 1000) * freq) % 1) < 0.5;
        if (isEmergencyBrake(v.brake)) {
          ls.turnL = blinkOn;
          ls.turnR = blinkOn;
        }
        entry._lastLightState = { ...ls };
        entry._lastBlinkOn = blinkOn;
        entry._lastLightEnv = snapshotLightEnv(lightEnv);
        entry._lastEffectiveLights = effectiveLights;
      } else if (hasLastKnown) {
        // 冻结：灯光状态与闪烁相位都保留最后已知，只降亮度。
        ls = { ...entry._lastLightState };
        blinkOn = typeof entry._lastBlinkOn === 'boolean'
          ? entry._lastBlinkOn : false;
      } else {
        // 无最后已知：无信号静态，全灭，不消费冻结帧的任何字段。
        ls = { brake: false, turnL: false, turnR: false,
          head: false, clearance: false, fog: false };
        blinkOn = false;
      }
      entry._lightState = { ...ls };
      const lightPresentation = { ...presentation, blinkOn };

      if (entry.lights) {
        entry.lights.update(
          { ...v, lights: effectiveLights },
          nowMs, lightEnv, lightPresentation);
      }

      // glTF 模型 emissive 灯光（含 ads_indicator 小蓝灯与后雾灯）
      const vis = _getVisGroup(entry);
      if (vis && vis.userData &&
          (vis.userData.su7RawLights ||
           vis.userData.rearFogLight ||
           vis.userData.brakeLights ||
           vis.userData.turnSignals ||
           vis.userData.headlights ||
           vis.userData.adsIndicators ||
           vis.userData.fogLights ||
           vis.userData.ambientLights)) {
        // 冻结态保留最后闪烁相位 + dimFactor 降小蓝灯/后雾灯/氛围灯；
        // 随后语义主灯整体降亮度（token 幂等）同一口径。
        _setVehicleLights(vis, ls,
          presentation.blink && nowMs !== undefined ? nowMs / 1000 : undefined,
          { blinkOn, noSignal,
            dimFactor: presentation.dimLights ? FROZEN_DIM_FACTOR : 1 });
        if (presentation.dimLights) {
          _dimSemanticLights(vis, _frameSeq + ':' + id);
        }
      }

      // 真实环境物理光照系统：大灯铺路切线光斑、双前灯物理投影光源、车尾刹车红光与立体空间光锥
      if (id === 'ego' && entry.group) {
        if (!entry.headlightSpotL && THREE && typeof THREE.SpotLight === 'function') {
          // 1. 左右前大灯真实物理 SpotLight 光源（真实照亮前方道路、车道线与周围场景）
          const spotL = new THREE.SpotLight(0xfffdf5, 0, 120, Math.PI / 3.0, 0.8, 1.0);
          spotL.position.set(2.35, 0.70, -0.68);
          const targetL = new THREE.Object3D();
          targetL.position.set(45.0, -0.1, -0.80);
          entry.group.add(spotL);
          entry.group.add(targetL);
          spotL.target = targetL;
          entry.headlightSpotL = spotL;

          const spotR = new THREE.SpotLight(0xfffdf5, 0, 120, Math.PI / 3.0, 0.8, 1.0);
          spotR.position.set(2.35, 0.70, 0.68);
          const targetR = new THREE.Object3D();
          targetR.position.set(45.0, -0.1, 0.80);
          entry.group.add(spotR);
          entry.group.add(targetR);
          spotR.target = targetR;
          entry.headlightSpotR = spotR;

          // 2. 车头左右大灯透镜晶莹光晕 (Lens Corona Glow Flare Sprites)
          if (THREE.Sprite && THREE.SpriteMaterial) {
            const flareTex = getHeadlightFlareTexture();
            const flareMatL = new THREE.SpriteMaterial({
              map: flareTex,
              color: 0xffffff,
              transparent: true,
              opacity: 0.0,
              blending: THREE.AdditiveBlending,
              depthWrite: false,
            });
            const flareL = new THREE.Sprite(flareMatL);
            flareL.position.set(2.32, 0.70, -0.68);
            flareL.scale.set(0.95, 0.95, 1.0);
            entry.group.add(flareL);
            entry.headlightFlareL = flareL;

            const flareMatR = new THREE.SpriteMaterial({
              map: flareTex,
              color: 0xffffff,
              transparent: true,
              opacity: 0.0,
              blending: THREE.AdditiveBlending,
              depthWrite: false,
            });
            const flareR = new THREE.Sprite(flareMatR);
            flareR.position.set(2.32, 0.70, 0.68);
            flareR.scale.set(0.95, 0.95, 1.0);
            entry.group.add(flareR);
            entry.headlightFlareR = flareR;
          }

          // 3. 车尾刹车地面物理点光源（刹车时照亮车尾地表与后车）
          if (THREE.PointLight) {
            // distance=0 + 物理 decay=2：靠平方反比自然收敛，
            // 无 distance 硬截断边缘（R4 夜间三态无硬边）。
            const brakeLight = new THREE.PointLight(0xff1800, 0, 0, 2);
            brakeLight.position.set(-2.85, 0.42, 0.0);
            entry.group.add(brakeLight);
            entry.brakePointLight = brakeLight;
          }

          // 3b. 后雾灯散射光晕（R5）：雾天车尾独立红雾灯的
          // 体积散射——追尾机位在雾里先读到一团红晕再读到车，
          // 与 env 能见度联动强度（见 rig fogK），非雾天全关。
          if (THREE.Sprite && THREE.SpriteMaterial) {
            const fogGlowMat = new THREE.SpriteMaterial({
              map: getHeadlightFlareTexture(),
              color: 0xff1800,
              transparent: true,
              opacity: 0.0,
              blending: THREE.AdditiveBlending,
              depthWrite: false,
            });
            const fogGlow = new THREE.Sprite(fogGlowMat);
            fogGlow.name = 'rear_fog_glow';
            fogGlow.position.set(-2.58, 0.42, 0.0);
            fogGlow.scale.set(1.7, 1.0, 1.0);
            entry.group.add(fogGlow);
            entry.rearFogGlow = fogGlow;
          }

          // 4. 铺路光毯（前大灯开启时投射在车头前方的宽幅切线地面高光）
          if (THREE.PlaneGeometry && THREE.MeshBasicMaterial) {
            const carpetGeo = new THREE.PlaneGeometry(10.0, 34.0);
            const carpetTex = getHeadlightCarpetTexture();
            const carpetMat = new THREE.MeshBasicMaterial({
              color: 0xffffff,
              map: carpetTex,
              transparent: true,
              opacity: 0.0,
              depthWrite: false,
              blending: THREE.AdditiveBlending,
              side: THREE.DoubleSide,
              polygonOffset: true,
              polygonOffsetFactor: -3,
              polygonOffsetUnits: -6,
            });
            const carpetMesh = new THREE.Mesh(carpetGeo, carpetMat);
            carpetMesh.rotation.x = -Math.PI / 2;
            carpetMesh.rotation.z = -Math.PI / 2;
            carpetMesh.position.set(18.5, 0.06, 0.0);
            carpetMesh.renderOrder = 8;
            entry.group.add(carpetMesh);
            entry.headlightCarpet = carpetMesh;

            // 车尾刹车地表红色光晕
            const brakeCarpetGeo = new THREE.PlaneGeometry(3.6, 5.0);
            const brakeCarpetMat = new THREE.MeshBasicMaterial({
              color: 0xff1100,
              map: getHeadlightFlareTexture(),
              transparent: true,
              opacity: 0.0,
              depthWrite: false,
              blending: THREE.AdditiveBlending,
              side: THREE.DoubleSide,
              polygonOffset: true,
              polygonOffsetFactor: -3,
              polygonOffsetUnits: -6,
            });
            const brakeCarpetMesh = new THREE.Mesh(brakeCarpetGeo, brakeCarpetMat);
            brakeCarpetMesh.rotation.x = -Math.PI / 2;
            brakeCarpetMesh.rotation.z = -Math.PI / 2;
            brakeCarpetMesh.position.set(-3.6, 0.06, 0.0);
            brakeCarpetMesh.renderOrder = 8;
            entry.group.add(brakeCarpetMesh);
            entry.brakeCarpet = brakeCarpetMesh;
          }

          // 5. 左右前大灯 3D 立体光学光锥（Volumetric Light Beams，从透镜柱射出穿透黑夜）
          if (THREE.CylinderGeometry && THREE.MeshBasicMaterial) {
            const beamGeo = new THREE.CylinderGeometry(0.12, 1.8, 28.0, 16, 1, true);
            beamGeo.rotateZ(-Math.PI / 2);
            beamGeo.translate(14.0, 0, 0); // 几何中心向 +X 前移 14m，原点对齐透镜位置
            const beamTex = getHeadlightBeamTexture();
            const beamMat = new THREE.MeshBasicMaterial({
              color: 0xfffdf5,
              map: beamTex,
              transparent: true,
              opacity: 0.0,
              depthWrite: false,
              blending: THREE.AdditiveBlending,
              side: THREE.DoubleSide,
            });
            const beamL = new THREE.Mesh(beamGeo, beamMat);
            beamL.position.set(2.26, 0.70, -0.72);
            beamL.rotation.y = -0.02;
            beamL.renderOrder = 9;

            const beamR = new THREE.Mesh(beamGeo, beamMat);
            beamR.position.set(2.26, 0.70, 0.72);
            beamR.rotation.y = 0.02;
            beamR.renderOrder = 9;

            const beamsGroup = new THREE.Group();
            beamsGroup.add(beamL, beamR);
            entry.group.add(beamsGroup);
            entry.headlightBeams = beamsGroup;
            entry.headlightBeamMat = beamMat;
          }
        }

        // 环境感知与昼夜判定；冻结态（stale 等）光毯/光锥/聚光全关，
        // 不许用灯光特效把最后已知画面演成实时。
        const rigK = presentation.dimLights || noSignal ? 0 : 1;
        const rigEnv = presentation.animate
          ? snapshotLightEnv(store.env)
          : (hasLastKnown
            ? snapshotLightEnv(entry._lastLightEnv)
            : null);
        const isNight = !!(rigEnv && (rigEnv.isNight === true || rigEnv.lighting === 'night'));
        const isDim = isNight || inGarage || !!(rigEnv && (rigEnv.lighting === 'dusk' || rigEnv.lighting === 'dawn')) || !!ls.fog;
        // 雾散射联动 fogK 阈值（R6 阈值文档，与 SkyEnv
        // fogFactor/VehicleLights 同口径）：雾灯信号为前提，
        // visibilityM≤200m→1（浓雾，GB 后雾灯阈值）、
        // ≤500m→0.6（部分散射）、>500m→0.3（弱散射）；
        // 能见度缺失时 fogK=1 只认雾灯/天气信号，不编造雾。
        const visM = (rigEnv && typeof rigEnv.visibilityM === 'number' &&
          Number.isFinite(rigEnv.visibilityM)) ? rigEnv.visibilityM : null;
        const fogK = !ls.fog ? 0
          : (visM === null ? 1
            : (visM <= 200 ? 1 : (visM <= 500 ? 0.6 : 0.3)));
        entry._fogK = rigK * fogK;

        // 1. 物理 SpotLight 光源：白天关闭，仅在夜间/黄昏/浓雾且大灯开启时柔和照亮前方道路
        // 雾天聚光收一档防散射白墙，散射感交给光锥/光晕。
        const spotIntensity = rigK * (ls.head
          ? (ls.fog ? 240.0 : (isNight ? 220.0 : (isDim ? 120.0 : 0.0)))
          : 0.0);
        if (entry.headlightSpotL) entry.headlightSpotL.intensity = spotIntensity;
        if (entry.headlightSpotR) entry.headlightSpotR.intensity = spotIntensity;

        // 2. 透镜光晕（Flare Sprite）：白天仅柔和晶莹点缀(0.20)，夜间自然发光(0.50)
        const flareOp = rigK * (ls.head
          ? (isDim ? 0.50 : 0.20)
          : (ls.clearance ? (isDim ? 0.18 : 0.08) : 0.0));
        const flareScale = 0.95 + fogK * 0.65;  // 雾中透镜散射晕扩大
        if (entry.headlightFlareL && entry.headlightFlareL.material) {
          entry.headlightFlareL.material.opacity = flareOp;
          entry.headlightFlareL.visible = flareOp > 0.001;
          entry.headlightFlareL.scale.set(flareScale, flareScale, 1.0);
        }
        if (entry.headlightFlareR && entry.headlightFlareR.material) {
          entry.headlightFlareR.material.opacity = flareOp;
          entry.headlightFlareR.visible = flareOp > 0.001;
          entry.headlightFlareR.scale.set(flareScale, flareScale, 1.0);
        }
        // 后雾灯散射红晕语义（R6 P2）：只表达后雾灯散射，
        // 不随刹车叠档——刹车由刹车段/刹车毯表达，雾与刹车
        // 不共用同一视觉通道，避免雾天误读成刹车。
        if (entry.rearFogGlow && entry.rearFogGlow.material) {
          const fogGlowOp = rigK * fogK * 0.55;
          entry.rearFogGlow.material.opacity = fogGlowOp;
          entry.rearFogGlow.visible = fogGlowOp > 0.001;
        }

        // 3. 车尾刹车地面物理点光源
        if (entry.brakePointLight) {
          // 强度 10→2（R6）：旧值把车尾草地照成橙色光晕且
          // 偏一侧读成错侧转向晕；收敛后只剩车尾正后方红晕。
          entry.brakePointLight.intensity = rigK * (ls.brake ? 2.0 : (isDim && ls.head ? 0.8 : 0.0));
        }

        // 4. 铺路光毯：大白天完全隐藏，仅夜间/雾天显现自然沥青路面漫反射切线光斑
        if (entry.headlightCarpet && entry.headlightCarpet.material) {
          const carpetOp = rigK * (ls.head
            ? (ls.fog ? 0.24 + fogK * 0.08 : (isNight ? 0.22 : (isDim ? 0.12 : 0.0)))
            : 0.0);
          entry.headlightCarpet.material.opacity = carpetOp;
          entry.headlightCarpet.visible = carpetOp > 0.001;
        }
        if (entry.brakeCarpet && entry.brakeCarpet.material) {
          const brakeCarpetOp = rigK * (ls.brake
            ? (isDim ? 0.05 + fogK * 0.03 : 0.025)
            : (isDim && ls.head ? 0.02 + fogK * 0.03 : 0.0));
          entry.brakeCarpet.material.opacity = brakeCarpetOp;
          entry.brakeCarpet.visible = brakeCarpetOp > 0.001;
        }

        // 5. 3D 立体空间光锥：白天完全隐藏，仅在浓雾/夜间显现淡淡的丁达尔穿透光
        if (entry.headlightBeamMat) {
          let beamOpacity = 0.0;
          if (!rigK) beamOpacity = 0.0;
          if (ls.head) {
            if (ls.fog) {
              beamOpacity = 0.14 + fogK * 0.10;  // 雾中光锥散射最可感知
            } else if (isNight) {
              beamOpacity = 0.07;
            } else if (isDim) {
              beamOpacity = 0.04;
            }
          }
          entry.headlightBeamMat.opacity = rigK * beamOpacity;
          if (entry.headlightBeams) {
            entry.headlightBeams.visible = rigK * beamOpacity > 0.001;
          }
        }
      }
    };

    for (const { id, type } of present) animateVehicle(id, type);
  }

  return {
    update, updateVehicle, removeVehicle, dispose,
    getVehicleGroup, getVehicleMap,
    getPresentation: () => ({ ..._presentation }),
    // 验收探针：只读快照（位姿/轮角/转向/闪烁相位/徽标），不改状态。
    getProbe: () => {
      const vehicles = {};
      vehicleMap.forEach((entry, id) => {
        const g = entry.group;
        const wheels = (g && g.userData && g.userData.wheels) || [];
        vehicles[id] = {
          type: entry.type,
          isFallback: !!(g && g.userData && g.userData.isFallback),
          simplifiedFallback: !!(g && g.userData && g.userData.simplifiedFallback),
          visible: g ? g.visible !== false : false,
          position: g ? [g.position.x, g.position.y, g.position.z] : null,
          rotationY: g ? g.rotation.y : null,
          steerAngle: entry.steerAngle,
          wheelAngles: wheels.map((w) => [w.rotation.x, w.rotation.y, w.rotation.z]),
          kingpinYaws: wheels.map((w) =>
            (w.userData && w.userData.kingpin) ? w.userData.kingpin.rotation.y : null),
          blinkOn: typeof entry._lastBlinkOn === 'boolean' ? entry._lastBlinkOn : null,
          lastPose: entry.lastPose ? { ...entry.lastPose } : null,
          modelStatus: entry._modelStatus || getModelState(entry.type).status,
          hasLastKnown: !!entry._hasLastKnown,
          noSignal: !!entry._noSignal,
          lightState: entry._lightState ? { ...entry._lightState } : null,
          markerVisible: !!(entry._stateMarker && entry._stateMarker.visible),
          markerColor: entry._markerColor || null,
          markerY: entry._stateMarker ? entry._stateMarker.position.y : null,
          markerDepthTest: entry._stateMarker &&
              entry._stateMarker.userData.ring
            ? entry._stateMarker.userData.ring.material.depthTest !== false
            : null,
          markerOpacity: typeof entry._markerOpacity === 'number'
            ? entry._markerOpacity : null,
          markerRearArcVisible: !!entry._markerRearArcVisible,
          fogK: typeof entry._fogK === 'number' ? entry._fogK : null,
          lightEnv: snapshotLightEnv(entry._lastLightEnv),
          rig: {
            brakePointIntensity: entry.brakePointLight
              ? entry.brakePointLight.intensity : null,
            brakePointDistance: entry.brakePointLight
              ? entry.brakePointLight.distance : null,
            brakePointDecay: entry.brakePointLight
              ? entry.brakePointLight.decay : null,
            brakeCarpetOpacity: entry.brakeCarpet &&
              entry.brakeCarpet.material
              ? entry.brakeCarpet.material.opacity : null,
            headlightCarpetOpacity: entry.headlightCarpet &&
              entry.headlightCarpet.material
              ? entry.headlightCarpet.material.opacity : null,
            spotIntensity: entry.headlightSpotL
              ? entry.headlightSpotL.intensity : null,
            beamOpacity: entry.headlightBeamMat
              ? entry.headlightBeamMat.opacity : null,
            rearFogGlowOpacity: entry.rearFogGlow &&
              entry.rearFogGlow.material
              ? entry.rearFogGlow.material.opacity : null,
          },
          dimensions: (g && g.userData && g.userData.dimensions) || null,
        };
      });
      return {
        presentation: { ..._presentation },
        badgeText: _badgeText,
        badgeId: _badgeEl ? _badgeEl.id : null,
        badgeAnchor: _badgeAnchor,
        badgeSlot: _badgeSlot,
        badgeStep: BADGE_SLOT_STEP_PX,
        badgeHeight: _badgeEl && _badgeEl.offsetHeight
          ? _badgeEl.offsetHeight : null,
        badgeConnected: _badgeEl
          ? _badgeEl.isConnected !== false && !!_badgeEl.parentElement
          : false,
        dataIssues: { ..._dataIssues },
        badgePosition: _badgeEl ? _badgeEl.style.position : null,
        badgeCompact: _badgeCompact,
        badgeTop: _badgeEl ? (_badgeEl.style.top || null) : null,
        badgeDetailVisible: !!(_badgeDetailEl &&
          _badgeDetailEl.style.display !== 'none' &&
          _badgeDetailEl.textContent),
        disposed: _disposed,
        badgeBottom: _badgeEl ? _badgeEl.style.bottom : null,
        badgeTitle: _badgeEl ? (_badgeEl.title || '') : null,
        retryVisible: !!(_badgeRetryBtn &&
          _badgeRetryBtn.style.display !== 'none'),
        ignoredEgoEntities: _ignoredEgoEntities,
        present: _lastPresent.map((x) => ({ ...x })),
        vehicles,
      };
    },
  };
}
