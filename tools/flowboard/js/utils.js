// ═════════════════════════════════════════════════════════════════════
// utils.js — Shared utility functions for FlowBoard dashboard
// ES module; no side effects on import.
// All globally-referenced functions are also set on window.* so inline
// HTML onclick handlers and the monolithic <script> block continue to work.
// ═════════════════════════════════════════════════════════════════════
import * as THREE from 'three';
import { UI, tokenRgba } from './vis/theme/tokens.js';
import { reportDiagEvent, resolveDiag, diagCenter, renderDiag } from './diag.js';

// ── Diagnostic state（F0-C4：统一走 diag.js 诊断中心）────────────
// 旧实现把 where/msg 未转义拼进 innerHTML（后端错误串可注入），且
// 无级别/时间/关闭追溯、超 8 条静默丢弃。现全部委托 diagCenter：
// 合并计数、级别、历史留痕、恢复 resolve，渲染全 textContent。

/**
 * reportDiag — 一次性错误上报（默认 error，进诊断条 + Toast）。
 * 事件型：到期自动转历史不永久挂活跃（R1 M5）；同入口 5s 节流，
 * 循环里反复抛错不逐次计数刷屏（R1 M2）。条件型错误请直接用
 * reportDiagEvent 带 key/persistent 并在成功路径 resolve。
 * opts 可覆盖 {level, key, detail, diag, toast, persistent, tone}。
 */
export function reportDiag(where, err, opts) {
  var msg = (err && err.message) ? err.message : String(err);
  var src = String(where || 'app');
  return reportDiagEvent(Object.assign(
    { level: 'error', source: src, message: msg,
      key: 'report:' + src, event: true, throttleMs: 5000 }, opts || {}));
}

/**
 * clearDiag — 兼容旧入口：全部已读（关闭活跃条目），历史保留可
 * 追溯，不再一键抹掉发生过什么。
 */
export function clearDiag() {
  diagCenter.dismissAll();
  renderDiag();
}

/**
 * safeCall — wrap fn in try/catch. 渲染循环里逐帧调用：抛错走
 * 条件型 key + 5s 中心节流（同签名不逐帧计数/重弹，错误文案
 * 变化立即报），成功即 resolve 转历史（R1 M2/M5），不永久挂。
 */
export function safeCall(where, fn) {
  var key = 'safecall:' + String(where || 'app');
  try {
    fn();
    resolveDiag(key, '渲染恢复');
    return true;
  } catch (err) {
    var msg = (err && err.message) ? err.message : String(err);
    reportDiagEvent({ level: 'error', source: String(where || 'app'),
      key: key, message: msg, throttleMs: 5000 });
    if (window.console && console.warn) console.warn('[' + where + ']', err);
    return false;
  }
}

// ── Three.js geometry helpers ────────────────────────────────────

// ── Contact (underbody) shadow ─────────────────────────────────
// 程序化软边径向渐变纹理，铺在车底地面模拟 AO 接触阴影，补充
// DirectionalLight 硬阴影（远处精度下降时尤其重要）。纹理全局共享。
let _contactShadowTex = null;
function _getContactShadowTex() {
  if (_contactShadowTex) return _contactShadowTex;
  var c = document.createElement('canvas');
  c.width = 128; c.height = 128;
  var ctx = c.getContext('2d');
  var grd = ctx.createRadialGradient(64, 64, 6, 64, 64, 62);
  grd.addColorStop(0, tokenRgba(UI.black, 0.58));
  grd.addColorStop(0.55, tokenRgba(UI.black, 0.30));
  grd.addColorStop(1, tokenRgba(UI.black, 0));
  ctx.fillStyle = grd;
  ctx.fillRect(0, 0, 128, 128);
  _contactShadowTex = new THREE.CanvasTexture(c);
  // 全局共享纹理：单车 dispose 不许误杀（V-C3 dispose 边界）。
  _contactShadowTex.userData = { sharedResource: true };
  return _contactShadowTex;
}

/**
 * _buildContactShadow — 车底接触阴影 mesh（水平平面，软边径向渐变）。
 * @param {number} w  阴影纵向宽度（沿车身 X）
 * @param {number} d  阴影横向深度（沿车身 Z）
 * @returns {THREE.Mesh}  rotation.x = -π/2 的水平平面，y≈0.015
 */
export function _buildContactShadow(w, d) {
  var mat = new THREE.MeshBasicMaterial({
    map: _getContactShadowTex(),
    transparent: true, opacity: 0.75,
    depthWrite: false,
    polygonOffset: true, polygonOffsetFactor: -2
  });
  var m = new THREE.Mesh(new THREE.PlaneGeometry(w, d), mat);
  m.rotation.x = -Math.PI / 2;
  m.position.y = 0.015;
  m.renderOrder = -1;
  return m;
}

// ── Shared car geometry (sedan) ──────────────────────────────────
// Pre-built geometries reused by every _buildSedan call so we only
// allocate geometry once. Phase 6 画质升级：增加圆角、车窗、轮毂等细节。
const _carGeom = {};

/* 共享车轴横梁材质（避免每辆车重复创建 MeshStandardMaterial） */
let _axleBeamMat = null;
function _getAxleBeamMat(T) {
  if (!_axleBeamMat) {
    _axleBeamMat = new T.MeshStandardMaterial({ color: 0x333333, metalness: 0.8, roughness: 0.3 });
    _axleBeamMat.userData = { sharedResource: true };
  }
  return _axleBeamMat;
}

/**
 * initCarMesh — create shared geometry objects used by _buildSedan.
 * Safe to call multiple times; only allocates on the first call.
 */
export function initCarMesh() {
  if (_carGeom.body) return; // already initialized
  const T = window.THREE;
  // ── 曲面车身（ExtrudeGeometry + Shape + bevel 倒角）──
  // 替代旧 BoxGeometry 拼装，做出极品飞车风格的平滑腰线/引擎盖/车顶曲线。
  // body：下半部分（底盘+引擎盖+后备箱），车侧轮廓 splineThru 平滑。
  // 坐标系：Shape 在 X-Y 平面，X=车长方向(+前/-后)，Y=高度(相对 body 原点)；
  //         ExtrudeGeometry 沿 +Z 拉伸出车宽，translate Z=-depth/2 居中。
  _carGeom.body = (function () {
    var s = new T.Shape();
    // 车侧轮廓点（逆时针）：前杠底→前杠上→引擎盖→后备箱→后杠→底盘
    var pts = [
      new T.Vector2(2.10, -0.36), new T.Vector2(2.22, -0.20),
      new T.Vector2(2.22, 0.08), new T.Vector2(2.08, 0.30),
      new T.Vector2(1.45, 0.36), new T.Vector2(-1.20, 0.36),
      new T.Vector2(-1.95, 0.33), new T.Vector2(-2.12, 0.26),
      new T.Vector2(-2.22, 0.08), new T.Vector2(-2.22, -0.20),
      new T.Vector2(-2.10, -0.36)
    ];
    s.moveTo(pts[0].x, pts[0].y);
    s.splineThru(pts.slice(1));
    s.closePath();
    var geo = new T.ExtrudeGeometry(s, {
      depth: 1.86, bevelEnabled: true, bevelThickness: 0.04, bevelSize: 0.04,
      bevelSegments: 3, curveSegments: 16, steps: 1
    });
    geo.translate(0, 0, -0.93);  // Z 居中（车宽 1.86 / 2）
    return geo;
  })();
  // cabin：上半部分（前挡风+车顶+后挡风），更窄(1.40m)形成车窗框
  _carGeom.cabin = (function () {
    var s = new T.Shape();
    var pts = [
      new T.Vector2(1.18, -0.27), new T.Vector2(1.05, 0.05),
      new T.Vector2(0.85, 0.23), new T.Vector2(-0.55, 0.27),
      new T.Vector2(-0.80, 0.18), new T.Vector2(-0.92, -0.13),
      new T.Vector2(-1.18, -0.27)
    ];
    s.moveTo(pts[0].x, pts[0].y);
    s.splineThru(pts.slice(1));
    s.closePath();
    var geo = new T.ExtrudeGeometry(s, {
      depth: 1.40, bevelEnabled: true, bevelThickness: 0.03, bevelSize: 0.03,
      bevelSegments: 2, curveSegments: 12, steps: 1
    });
    geo.translate(0, 0, -0.70);  // Z 居中（cabin 宽 1.40 / 2）
    return geo;
  })();
  _carGeom.windshield = new T.BoxGeometry(0.06, 0.42, 1.28);
  _carGeom.rearWindow = new T.BoxGeometry(0.06, 0.34, 1.16);
  // 宽 1.52 > cabin 1.40+bevel，避免玻璃面与 cabin 侧面共面闪烁条纹
  _carGeom.sideWindow = new T.BoxGeometry(1.55, 0.32, 1.52);
  // 前/后保险杠：带弧度感的宽体
  _carGeom.frontBumper = new T.BoxGeometry(0.14, 0.22, 1.66, 1, 1, 4);
  _carGeom.rearBumper = new T.BoxGeometry(0.14, 0.22, 1.66, 1, 1, 4);
  // 侧裙：降低视觉重心
  _carGeom.sideSkirt = new T.BoxGeometry(2.6, 0.06, 1.92, 4, 1, 1);
  // 轮胎：加宽并带胎纹环
  _carGeom.wheel = new T.CylinderGeometry(0.33, 0.33, 0.26, 24);
  _carGeom.tread = new T.TorusGeometry(0.33, 0.018, 6, 24);
  _carGeom.hubcap = new T.CylinderGeometry(0.21, 0.21, 0.27, 20);
  // 车灯：椭圆透镜造型（前灯加大更醒目，尾灯维持窄条不占视觉）
  _carGeom.headlight = new T.BoxGeometry(0.10, 0.16, 0.44, 1, 1, 3);
  _carGeom.taillight = new T.BoxGeometry(0.06, 0.14, 0.40, 1, 1, 3);
  _carGeom.mirror = new T.BoxGeometry(0.14, 0.2, 0.1, 1, 1, 2);
  _carGeom.doorHandle = new T.BoxGeometry(0.12, 0.04, 0.05);
  _carGeom.grille = new T.BoxGeometry(0.05, 0.15, 0.92, 1, 1, 4);
  _carGeom.licensePlate = new T.BoxGeometry(0.04, 0.14, 0.42, 1, 1, 3);
  _carGeom.antenna = new T.CylinderGeometry(0.012, 0.02, 0.09, 6);
  // 车轴横梁（圆柱沿 Z 连接左右轮，radius 0.04，长度与轮距一致不外露）
  _carGeom.axleBeam = new T.CylinderGeometry(0.04, 0.04, 1.78, 6);
  _carGeom.axleBeam.rotateX(Math.PI / 2);

  // ── SU7 标志性元素几何（贯穿式 LED 尾灯条 + 后扩散器 + 前唇 + 扰流板 + 内饰）──
  // 贯穿式 LED 尾灯条：长 1.70m，薄 0.08m 高，厚 0.04m，覆盖整个车尾
  _carGeom.ledTailBar = new T.BoxGeometry(0.06, 0.11, 1.64);
  // 后扩散器主体 + 前唇 splitter：薄长条
  _carGeom.diffuser = new T.BoxGeometry(0.15, 0.02, 1.28);
  _carGeom.splitter = new T.BoxGeometry(0.15, 0.02, 1.76);
  _carGeom.diffuserFin = new T.BoxGeometry(0.12, 0.06, 0.01);
  // 小扰流板（lip spoiler）+ 支架
  _carGeom.lipSpoiler = new T.BoxGeometry(0.14, 0.025, 1.40);
  _carGeom.spoilerSupport = new T.BoxGeometry(0.04, 0.09, 0.04);
  // 高位刹车灯（中央，贴后窗下沿）
  _carGeom.highBrake = new T.BoxGeometry(0.025, 0.022, 0.46);
  // 雾灯发光球（前杠两侧）
  _carGeom.fogSphere = new T.SphereGeometry(0.065, 16, 16);
  _carGeom.fogHousing = new T.BoxGeometry(0.04, 0.13, 0.18);
  // 内饰：方向盘（torus）+ 座椅 + 仪表盘
  _carGeom.intWheel = new T.TorusGeometry(0.14, 0.015, 8, 20);
  _carGeom.seat = new T.BoxGeometry(0.50, 0.45, 0.35);
  _carGeom.dash = new T.BoxGeometry(0.60, 0.15, 1.50);
  _carGeom.dashScreen = new T.BoxGeometry(0.02, 0.14, 0.80);
  // 腰线 / 肩线（车身侧特征线，subtle 高亮条）
  _carGeom.waistLine = new T.BoxGeometry(3.35, 0.01, 0.005);
  _carGeom.shoulderLine = new T.BoxGeometry(1.80, 0.008, 0.005);
  // 共享几何标记：每辆 _buildSedan 复用同一批几何，单车 dispose
  // 只许释放本车独占资源（V-C3 dispose 边界，见 VehicleView）。
  Object.keys(_carGeom).forEach(function(k) {
    _carGeom[k].userData = _carGeom[k].userData || {};
    _carGeom[k].userData.sharedResource = true;
  });
}

/**
 * _buildWheel — helper 构建带轮胎+胎纹+轮毂+5辐条的车轮。
 */
function _buildWheel(T) {
  // 车轮坐标系：X 前 / Y 上 / Z 横向，轮轴沿 Z、轮盘在 X-Y 平面，
  // 滚动绕 Z（rollAxis='z'，与 glTF 车轮同口径）。旧实现轮轴沿 X，
  // 侧面看车轮是窄竖条、滚动像硬币侧滚（R4 特写修复）。
  var wg = new T.Group();
  var rubberMat = new T.MeshStandardMaterial({ color: 0x1e1e1e, metalness: 0.05, roughness: 0.82 });
  // 轮轴沿车宽方向（Z）：圆柱默认轴 Y，绕 X 转 90° 后轴变 Z，胎面朝
  // 车头/车尾滚动。旧版绕 Z 转，轮轴沿车长，轮子像横着插进车身。
  var tire = new T.Mesh(_carGeom.wheel, rubberMat);
  tire.rotation.x = Math.PI / 2;
  tire.castShadow = true;
  wg.add(tire);
  // 胎纹：两条环在胎面宽度方向（Z）上错开
  var treadMat = new T.MeshStandardMaterial({ color: 0x0a0a0a, metalness: 0.0, roughness: 0.95 });
  var tread1 = new T.Mesh(_carGeom.tread, treadMat);
  tread1.position.z = 0.07;
  wg.add(tread1);
  var tread2 = tread1.clone(); tread2.position.z = -0.07;
  wg.add(tread2);
  // 轮毂
  var hubMat = new T.MeshStandardMaterial({ color: 0x6e767f, metalness: 0.55, roughness: 0.38 }); // exempt: wheel hub
  var hub = new T.Mesh(_carGeom.hubcap, hubMat);
  hub.rotation.x = Math.PI / 2;
  wg.add(hub);
  // 5 辐条星形轮毂（X-Y 平面内绕 Z 分布，两侧面都可见）
  // 辐条压暗收细（R6 去玩具）：旧亮灰粗辐条星形读成玩具轮；
  // 石墨灰细辐条+圆轮毂盘，深度与胎面齐平不外凸。
  var spokeMat = new T.MeshStandardMaterial({ color: 0x7d858f, metalness: 0.55, roughness: 0.4 }); // exempt: wheel spoke
  for (var si = 0; si < 5; si++) {
    var spoke = new T.Mesh(new T.BoxGeometry(0.40, 0.034, 0.262), spokeMat);
    spoke.rotation.z = (Math.PI * 2 / 5) * si;
    wg.add(spoke);
  }
  // 中心盖
  var cap = new T.Mesh(new T.CylinderGeometry(0.05, 0.05, 0.28, 12), hubMat);
  cap.rotation.x = Math.PI / 2;
  wg.add(cap);
  wg.userData.isWheel = true;
  wg.userData.rollAxis = 'z';   // 滚动绕轮轴 Z（VehicleView 据此选 rotation.z）
  return wg;
}

/**
 * _buildSedan — build a detailed sedan mesh group.
 * @param {number} color        body colour (e.g. 0x4488dd)
 * @param {number} secondaryColor  roof / cabin colour (e.g. 0x3377bb)
 * @param {boolean} addSpots    是否挂 2 个车头 SpotLight（默认 true，
 *                              仅独立调用兼容）。VehicleView 的 fallback
 *                              路径恒传 false：多车各挂光源会把 forward
 *                              renderer 的 shader 撑爆，且常亮光源在
 *                              stale 冻结态假活；ego 真实大灯光源由
 *                              VehicleView 的 rig 统一提供并随冻结熄灭。
 * @returns {THREE.Group}
 */
export function _buildSedan(color, secondaryColor, addSpots) {
  if (addSpots === undefined) addSpots = true;
  initCarMesh(); // ensure shared geometries exist
  const T = window.THREE;
  var g = new T.Group();
  // 真实车漆：MeshPhysicalMaterial + clearcoat（清漆层）+ sheen（绒光），
  // 配合 scene.environment 的 PMREM 环境贴图产生高光反射。
  var bodyMat = new T.MeshPhysicalMaterial({
    color: color, metalness: 0.15, roughness: 0.22, envMapIntensity: 1.1,
    clearcoat: 1.0, clearcoatRoughness: 0.06, sheen: new T.Color(0.4, 0.4, 0.4)
  });
  var cabinMat = new T.MeshPhysicalMaterial({
    color: secondaryColor, metalness: 0.4, roughness: 0.28, envMapIntensity: 0.9,
    clearcoat: 0.6, clearcoatRoughness: 0.12
  });
  var glassMat = new T.MeshPhysicalMaterial({
    color: 0x223344, metalness: 0.9, roughness: 0.04, envMapIntensity: 1.3, // exempt: glass
    clearcoat: 1.0, clearcoatRoughness: 0.02
  });
  var blackMat = new T.MeshStandardMaterial({ color: 0x111111, roughness: 0.7 });
  var chromeMat = new T.MeshStandardMaterial({ color: 0xcccccc, metalness: 0.85, roughness: 0.14, envMapIntensity: 1.2 });
  var archMat = new T.MeshStandardMaterial({ color: 0x2a2f36, roughness: 0.85 });

  // ── 曲面车身（ExtrudeGeometry）：body 已含引擎盖/后备箱曲面，无需 hood/trunkDeck ──
  var body = new T.Mesh(_carGeom.body, bodyMat);
  body.position.y = 0.56;  // 抬高 4cm 露出后轮下沿（正后不再被车身下沿吞掉）
  body.castShadow = true; body.receiveShadow = true; g.add(body);

  // cabin：车顶曲面（前挡风根→车顶→后挡风根）
  var cabin = new T.Mesh(_carGeom.cabin, cabinMat);
  // 车舱降高压扁（旧版偏高偏方像货车驾驶室）：纵向拉长、高度压到 0.86，
  // 车顶约 1.29m，轿车比例。
  cabin.position.set(0.05, 1.06, 0); cabin.scale.set(1.05, 0.86, 0.97);
  cabin.castShadow = true; g.add(cabin);

  // Windshield / Rear window：玻璃薄方块，贴在 body 与 cabin 接缝处
  var ws = new T.Mesh(_carGeom.windshield, glassMat);
  ws.position.set(1.08, 1.00, 0); ws.rotation.z = -0.55; g.add(ws);
  var rw = new T.Mesh(_carGeom.rearWindow, glassMat);
  rw.position.set(-1.03, 0.96, 0); rw.rotation.z = 0.50; g.add(rw);
  // Side windows：贴在 cabin 侧面（cabin 宽 1.40，body 宽 1.86，玻璃 1.46 略宽于 cabin 露出）
  var sideWin = new T.Mesh(_carGeom.sideWindow, glassMat);
  sideWin.position.set(0.02, 1.09, 0); sideWin.scale.set(1.04, 0.88, 1); g.add(sideWin);
  // 车顶盖板（车身色，V-C3 分层）：座舱不再是一整块玻璃方块，追尾/环绕
  // 机位能读出车顶-玻璃-车身三层。高度按降高后的 cabin 顶（约 1.29）标定。
  var roof = new T.Mesh(new T.BoxGeometry(1.40, 0.05, 1.22), bodyMat);
  roof.position.set(-0.02, 1.30, 0); roof.castShadow = true; g.add(roof);
  // B 柱（深色竖条）：侧窗分前后两扇，座舱不再一整块玻璃板。
  [-0.77, 0.77].forEach(function(z) {
    var bp = new T.Mesh(new T.BoxGeometry(0.07, 0.30, 0.03),
      new T.MeshStandardMaterial({ color: 0x14181e, roughness: 0.5 }));
    bp.position.set(0.12, 1.09, z);
    g.add(bp);
  });

  // ── 轮拱 TorusGeometry 半圆弧：圆环在 X-Y 平面（车侧面），法线朝 Z，
  //    arc=π 取上半圆罩住轮胎上沿。旧版 rotation.y 把圆环转到 Y-Z 平面，
  //    轮拱横插进车身。z 贴车身侧面（半宽约 0.97），不外飘；内衬深色
  //    轮舱盘（下方 well）给轮胎一个真实舱口深度。
  var archGeo = new T.TorusGeometry(0.42, 0.05, 8, 20, Math.PI);
  var wellGeo = new T.CircleGeometry(0.375, 24);
  var wellMat = new T.MeshStandardMaterial({ color: 0x14181d, roughness: 0.95 });
  var archPositions = [
    [1.35, 1.00], [1.35, -1.00], [-1.35, 1.00], [-1.35, -1.00]
  ];
  for (var ai = 0; ai < 4; ai++) {
    var arch = new T.Mesh(archGeo, archMat);
    arch.name = 'wheel_arch';
    arch.position.set(archPositions[ai][0], 0.34, archPositions[ai][1]);
    g.add(arch);
    var well = new T.Mesh(wellGeo, wellMat);
    well.name = 'wheel_well';
    well.position.set(archPositions[ai][0], 0.34,
      archPositions[ai][1] > 0 ? 0.925 : -0.925);
    if (archPositions[ai][1] < 0) well.rotation.y = Math.PI;
    g.add(well);
  }

  // Side skirts
  var skirt = new T.Mesh(_carGeom.sideSkirt, bodyMat);
  skirt.position.set(0, 0.12, 0); g.add(skirt);

  // Bumpers
  // 保险杠是下沿深色饰条，不是整块镀铬灰平板：收窄(1.66<车宽1.94)、
  // 降高(0.22)、下移，后轮下沿与外侧从正后/正前都露得出来。
  var bumperMat = new T.MeshStandardMaterial({ color: 0x232a33, roughness: 0.55, metalness: 0.3 });
  var fb = new T.Mesh(_carGeom.frontBumper, bumperMat);
  fb.position.set(2.20, 0.30, 0); fb.castShadow = true; g.add(fb);
  var rb = new T.Mesh(_carGeom.rearBumper, bumperMat);
  rb.position.set(-2.20, 0.30, 0); rb.castShadow = true; g.add(rb);

  // Front grille + license plate
  var grille = new T.Mesh(_carGeom.grille, blackMat);
  grille.position.set(2.25, 0.50, 0); g.add(grille);
  var plateF = new T.Mesh(_carGeom.licensePlate, new T.MeshStandardMaterial({ color: 0xffffff, roughness: 0.4 }));
  plateF.position.set(2.28, 0.30, 0); g.add(plateF);
  var plateR = plateF.clone();
  plateR.position.set(-2.28, 0.30, 0); g.add(plateR);

  // Side mirrors
  var mL = new T.Mesh(_carGeom.mirror, bodyMat);
  mL.position.set(1.02, 0.92, 0.95); g.add(mL);
  var mR = new T.Mesh(_carGeom.mirror, bodyMat);
  mR.position.set(1.02, 0.92, -0.95); g.add(mR);

  // Door handles
  var dhL = new T.Mesh(_carGeom.doorHandle, chromeMat);
  dhL.position.set(0.35, 0.72, 0.95); g.add(dhL);
  var dhR = new T.Mesh(_carGeom.doorHandle, chromeMat);
  dhR.position.set(0.35, 0.72, -0.95); g.add(dhR);

  // 鲨鱼鳍天线（R6）：旧竖杆读成玩具天线；收成车顶后部小鳍，
  // 轮廓内不抢眼。高度按降高 cabin 的车顶盖板（1.30）标定。
  var ant = new T.Mesh(new T.ConeGeometry(0.035, 0.11, 8), bodyMat);
  ant.scale.set(2.2, 1, 0.55);
  ant.position.set(-0.62, 1.38, 0); g.add(ant);

  // 自动驾驶小蓝灯 ×2（R6 改语义形体）：旧圆柱圆盘坐在后备箱
  // 盖上读成青色圆盘玩具件；改车尾面内嵌细条（量产 ADS 灯
  // 语义：尾部横向指示条），贴尾灯带上方尾面、降亮。
  var adsLightGeo = new T.BoxGeometry(0.03, 0.035, 0.20);
  var adsIndicators = [];
  function addAdsLight(z, side) {
    // 每侧独立材质：冻结降亮度逐车控制，不与他车共享 emissive。
    var m = new T.Mesh(adsLightGeo, new T.MeshStandardMaterial({
      color: 0x1c4d7a, emissive: 0x2277ee, emissiveIntensity: 1.1,
      roughness: 0.15, metalness: 0.2 }));
    m.name = 'ads_indicator_' + side;
    m.position.set(-2.245, 0.76, z);
    g.add(m);
    adsIndicators.push(m);
  }
  addAdsLight(0.52, 'L'); addAdsLight(-0.52, 'R');
  g.userData.adsIndicators = adsIndicators;

  // Wheels (4) — 前轮用真实 kingpin 转向轴结构：轮胎刚性连接在 kingpin 上，
  // 转向绕各自轮心（kingpin.rotation.y，pivot 在轮心，不漂移），
  // 滚动在轮胎自身（rotation.x，cylinder axis=X）—— 两个独立自由度可同时进行，
  // 打方向时轮胎照常滚动（传动轴刚性带动），无需"锁滚动"规避冲突。
  // wheelZ 0.84：胎宽 0.26，外侧面 0.97 与 bevel 后车身侧面齐平
  // （R4 特写修正）；轮拱唇 z=1.00 微探出胎面，轮舱盘在胎后给深度。
  var axleX = 1.35, rearAxleX = -1.35, wheelY = 0.34, wheelZ = 0.84;
  var wheels = [];
  var frontAxle = new T.Group();
  frontAxle.position.set(axleX, wheelY, 0);
  var rearAxle = new T.Group();
  rearAxle.position.set(rearAxleX, wheelY, 0);
  for (var wi = 0; wi < 4; wi++) {
    var wh = _buildWheel(T);
    var zSign = (wi === 0 || wi === 2) ? wheelZ : -wheelZ;
    if (wi < 2) {
      // 前轮：包一层 kingpin（转向轴），pivot 在轮心；轮胎是 kingpin 的子节点
      var kingpin = new T.Group();
      kingpin.name = 'kingpin_' + (wi === 0 ? 'FL' : 'FR');
      kingpin.position.set(0, 0, zSign);
      wh.position.set(0, 0, 0);
      kingpin.add(wh);
      frontAxle.add(kingpin);
      wh.userData.kingpin = kingpin;   // VehicleView 据此绕轮心转向
    } else {
      wh.position.set(0, 0, zSign);
      rearAxle.add(wh);
    }
    wheels.push(wh);
  }
  // 车轴可视化横梁（共享 geo + mat，避免每车重复创建）
  frontAxle.add(new T.Mesh(_carGeom.axleBeam, _getAxleBeamMat(T)));
  rearAxle.add(new T.Mesh(_carGeom.axleBeam, _getAxleBeamMat(T)));
  g.add(frontAxle);
  g.add(rearAxle);
  g.userData.frontAxle = frontAxle;
  g.userData.rearAxle = rearAxle;
  g.userData.wheels = wheels;
  // 真实轮半径（_carGeom.wheel 半径 0.33），VehicleView 滚动角 = 里程 / r
  g.userData.wheelRadius = 0.33;

  // Headlights with chrome bezel（lens mesh 加 name 供 _setVehicleLights 查找）
  var hlMat = new T.MeshStandardMaterial({ color: 0xffbe55, emissive: 0xffa63d, emissiveIntensity: 1.15, roughness: 0.12 });
  var bezelMat = new T.MeshStandardMaterial({ color: 0xdddddd, metalness: 0.6, roughness: 0.25 });
  var headlightMeshes = [];
  function addHeadlight(z, side) {
    var bg = new T.Group();
    var lens = new T.Mesh(_carGeom.headlight, hlMat);
    lens.name = 'headlight_' + side;
    headlightMeshes.push(lens);
    var bezel = new T.Mesh(new T.BoxGeometry(0.09, 0.19, 0.47, 1, 1, 3), bezelMat);
    bezel.position.x = -0.02;
    bg.add(bezel); bg.add(lens);
    bg.position.set(2.24, 0.60, z);
    g.add(bg);
    return bg;
  }
  addHeadlight(0.55, 'L'); addHeadlight(-0.55, 'R');

  // Taillights（= 刹车灯，name brakelight_ 供 _setVehicleLights 查找）
  // SU7 标志性贯穿式 LED 尾灯条：长 1.70m 横贯车尾，左右各保留独立 brakelight_L/R 节点
  // 供 _setVehicleLights 按侧切换（实际物理是整条同时亮，但保留命名兼容现有灯光状态机）。
  var tlMat = new T.MeshStandardMaterial({ color: 0xc40000, emissive: 0x8f0000, emissiveIntensity: 0.85, roughness: 0.12 });
  var tlBarMat = tlMat.clone();  // 贯穿条本体材质（与左右透镜同步切换）
  var brakeLightMeshes = [];
  // 贯穿 LED 条本体
  var ledBar = new T.Mesh(_carGeom.ledTailBar, tlBarMat);
  ledBar.position.set(-2.26, 0.66, 0);
  ledBar.name = 'brakelight_bar';
  g.add(ledBar);
  brakeLightMeshes.push(ledBar);
  // 左右透镜（与 LED 条同步切换，保留 brakelight_L/R 命名兼容 glTF 扫描逻辑）
  function addTaillight(z, side) {
    var lens = new T.Mesh(_carGeom.taillight, tlMat);
    lens.name = 'brakelight_' + side;
    lens.position.set(-2.26, 0.66, z);
    g.add(lens);
    brakeLightMeshes.push(lens);
  }
  addTaillight(0.58, 'L'); addTaillight(-0.58, 'R');
  // 中央高位刹车灯（贴后窗下沿，SU7 量产车配置）
  var highBrakeMat = new T.MeshStandardMaterial({ color: 0xc40000, emissive: 0x8f0000, emissiveIntensity: 0.85, roughness: 0.15 });
  var highBrake = new T.Mesh(_carGeom.highBrake, highBrakeMat);
  // 贴后窗下沿（R6）：悬浮在后备箱盖上方读成悬空红条；移到
  // 后窗玻璃面下沿与车身相连，倾角随后窗（0.50）。
  highBrake.position.set(-1.08, 0.99, 0);
  highBrake.rotation.z = 0.50;
  highBrake.name = 'brakelight_high';
  g.add(highBrake);
  brakeLightMeshes.push(highBrake);

  // Turn signals（琥珀色，四角，name turnsignal_ 供 _setVehicleLights 查找）
  var turnMat = new T.MeshStandardMaterial({ color: 0x8a5a10, emissive: 0xffb300, emissiveIntensity: 0.08, roughness: 0.15 }); // 熄灯暗琥珀不读黄块，点亮语义黄（R6）
  var turnGeo = new T.BoxGeometry(0.08, 0.13, 0.18, 1, 1, 2);
  var turnSignals = {};
  function addTurnSignal(x, z, key) {
    var m = new T.Mesh(turnGeo, turnMat);
    m.name = 'turnsignal_' + key;
    m.position.set(x, x > 0 ? 0.60 : 0.66, z);
    g.add(m);
    turnSignals[key] = m;
  }
  addTurnSignal(2.24, 0.84, 'FL');
  addTurnSignal(2.24, -0.84, 'FR');
  addTurnSignal(-2.25, 0.84, 'RL');
  addTurnSignal(-2.25, -0.84, 'RR');

  // userData 供 _setVehicleLights 控制 emissiveIntensity（替代 glTF 版按名扫描的结果）
  g.userData.headlights = headlightMeshes;
  g.userData.brakeLights = brakeLightMeshes;
  g.userData.turnSignals = turnSignals;

  // 后挡泥板 + 双排气：正后视角车尾下沿有轮廓（旧版后轮下沿被车身
  // 下沿与阴影吞掉，只剩一整块平板）。
  var flapMat = new T.MeshStandardMaterial({ color: 0x2a2f36, roughness: 0.8 });
  [-0.94, 0.94].forEach(function(z) {
    var flap = new T.Mesh(new T.BoxGeometry(0.04, 0.34, 0.30), flapMat);
    flap.position.set(-1.74, 0.20, z);
    g.add(flap);
  });
  var exhaustGeo = new T.CylinderGeometry(0.045, 0.045, 0.14, 12);
  exhaustGeo.rotateZ(Math.PI / 2);
  [-0.58, 0.58].forEach(function(z) {
    var ex = new T.Mesh(exhaustGeo, chromeMat);
    ex.position.set(-2.24, 0.15, z);
    g.add(ex);
  });

  // 车头灯真实照射：addSpots 真 gate。false 时绝不挂 SpotLight
  // （fallback/NPC 多车光源爆 shader，且常亮光源在 stale 冻结态假活）；
  // ego 真实大灯光源由 VehicleView 的 headlightSpot 统一提供并随冻结熄灭。
  if (addSpots) {
    var spotL = new T.SpotLight(0xffffee, 3.0, 60, 0.45, 0.4, 1.2);
    spotL.position.set(2.2, 0.54, 0.55);
    spotL.target.position.set(18, 0, 0.55);
    spotL.castShadow = false;
    g.add(spotL); g.add(spotL.target);
    var spotR = new T.SpotLight(0xffffee, 3.0, 60, 0.45, 0.4, 1.2);
    spotR.position.set(2.2, 0.54, -0.55);
    spotR.target.position.set(18, 0, -0.55);
    spotR.castShadow = false;
    g.add(spotR); g.add(spotR.target);
  }

  // ── SU7 外观套件：前雾灯 + 前唇 splitter + 后扩散器 + 鳍片 + 小扰流板 ──
  // 前雾灯：球状发光体 + 深色外壳（不含 SpotLight，避免多车光源爆 shader）
  var fogMat = new T.MeshStandardMaterial({ color: 0xffdd88, emissive: 0xffdd88, emissiveIntensity: 0, roughness: 0.10, metalness: 0.2 });
  var fogHousingMat = new T.MeshStandardMaterial({ color: 0x111111, roughness: 0.7 });
  var fogLights = [];
  function addFogLight(z, side) {
    var housing = new T.Mesh(_carGeom.fogHousing, fogHousingMat);
    housing.position.set(2.26, 0.30, z);
    g.add(housing);
    var sphere = new T.Mesh(_carGeom.fogSphere, fogMat.clone());
    sphere.name = 'foglight_' + side;
    sphere.position.set(2.28, 0.30, z);
    g.add(sphere);
    fogLights.push(sphere);
  }
  addFogLight(0.62, 'L'); addFogLight(-0.62, 'R');
  g.userData.fogLights = fogLights;

  // 前唇 splitter（降低视觉重心，sport package 标配）
  var splitterMat = new T.MeshStandardMaterial({ color: 0x0a0a15, roughness: 0.5, metalness: 0.7 });
  var splitter = new T.Mesh(_carGeom.splitter, splitterMat);
  splitter.position.set(2.16, 0.12, 0);
  g.add(splitter);

  // 后扩散器 + 5 片垂直鳍片（SU7 后保险杠标志性元素）
  var diffuser = new T.Mesh(_carGeom.diffuser, splitterMat);
  diffuser.position.set(-2.10, 0.09, 0);
  g.add(diffuser);
  for (var fi = -2; fi <= 2; fi++) {
    var fin = new T.Mesh(_carGeom.diffuserFin, splitterMat);
    fin.position.set(-2.06, 0.10, fi * 0.24);
    g.add(fin);
  }

  // 小扰流板（lip spoiler，后备箱边缘，SU7 量产车标配）
  var spoilerMat = new T.MeshStandardMaterial({ color: 0x0a0a15, roughness: 0.3, metalness: 0.8 });
  var spoiler = new T.Mesh(_carGeom.lipSpoiler, spoilerMat);
  spoiler.position.set(-1.94, 0.915, 0);
  g.add(spoiler);
  // 扰流板支架 ×2
  [-0.6, 0.6].forEach(function(z) {
    var support = new T.Mesh(_carGeom.spoilerSupport, spoilerMat);
    support.position.set(-1.94, 0.855, z);
    g.add(support);
  });

  // 车身特征线：腰线（waist line）+ 肩线（shoulder line），subtle 高亮条增加层次感
  var lineMat = new T.MeshStandardMaterial({ color: 0x88aacc, roughness: 0.1, metalness: 0.95 });
  var waistL = new T.Mesh(_carGeom.waistLine, lineMat);
  waistL.position.set(0, 0.58, 0.96); g.add(waistL);
  var waistR = new T.Mesh(_carGeom.waistLine, lineMat);
  waistR.position.set(0, 0.58, -0.96); g.add(waistR);
  var shoulderL = new T.Mesh(_carGeom.shoulderLine, lineMat);
  shoulderL.position.set(0.1, 1.10, 0.86); g.add(shoulderL);
  var shoulderR = new T.Mesh(_carGeom.shoulderLine, lineMat);
  shoulderR.position.set(0.1, 1.10, -0.86); g.add(shoulderR);

  // ── 完整内饰（左舵，driver 在 -Z，透过玻璃可见）──
  var interiorMat = new T.MeshStandardMaterial({ color: 0x0d0d14, roughness: 0.9 });  // 深色搪塑
  var softMat = new T.MeshStandardMaterial({ color: 0x1a1a24, roughness: 0.85 });     // 软包/门板
  var seatMat = new T.MeshStandardMaterial({ color: 0x151520, roughness: 0.9 });      // 座椅
  var accentMat = new T.MeshStandardMaterial({ color: 0x20202e, roughness: 0.4, metalness: 0.3 }); // 饰条
  var chromeInt = new T.MeshStandardMaterial({ color: 0xbbbbbb, metalness: 0.8, roughness: 0.2 }); // 镀铬
  var darkTrim = new T.MeshStandardMaterial({ color: 0x0a0a0f, roughness: 0.7 });     // 深色饰条
  var screenMat = new T.MeshStandardMaterial({ color: 0x001122, emissive: 0x113355, emissiveIntensity: 0.6, roughness: 0.1, metalness: 0.5 });
  var gaugeMat = new T.MeshStandardMaterial({ color: 0x001122, emissive: 0x224466, emissiveIntensity: 0.7, roughness: 0.1, metalness: 0.4 });
  var domeMat = new T.MeshStandardMaterial({ color: 0xffeebb, emissive: 0xffdd88, emissiveIntensity: 1.2, roughness: 0.4 });
  function iBox(w, h, d, x, y, z, m) {
    var msh = new T.Mesh(new T.BoxGeometry(w, h, d), m);
    msh.position.set(x, y, z);
    g.add(msh);
    return msh;
  }

  // ── 仪表台（横贯，driver 侧凹进 + 贯穿氛围灯）──
  iBox(0.34, 0.16, 1.50, 0.68, 0.74, 0, interiorMat);                              // 主台上部
  iBox(0.02, 0.13, 1.50, 0.50, 0.74, 0, softMat);                                  // 朝向驾驶员的斜面
  var ambientStrip = iBox(0.30, 0.006, 1.44, 0.70, 0.66, 0, new T.MeshStandardMaterial({ color: 0x2244ff, emissive: 0x2244ff, emissiveIntensity: 1.5, roughness: 0.4 })); // 氛围灯带
  ambientStrip.name = 'ambient_light_strip';
  iBox(0.02, 0.10, 0.36, 0.60, 0.78, -0.38, gaugeMat);                            // 驾驶员液晶仪表
  iBox(0.02, 0.16, 0.40, 0.58, 0.80, 0.14, screenMat);                            // 中控悬浮大屏
  iBox(0.02, 0.10, 0.02, 0.58, 0.70, 0.14, darkTrim);                              // 中控屏支架
  [-0.55, 0.0, 0.55].forEach(function(z) { iBox(0.06, 0.03, 0.16, 0.66, 0.80, z, darkTrim); }); // 空调出风口×3

  // ── 方向盘（torus + 中心 hub + 多功能按键，左舵 -Z）──
  var intWheelMat = new T.MeshStandardMaterial({ color: 0x1c1c22, roughness: 0.75 });
  var intWheel = new T.Mesh(_carGeom.intWheel, intWheelMat);
  intWheel.position.set(0.80, 0.90, -0.38);
  intWheel.rotation.y = Math.PI / 2;
  intWheel.rotation.x = -0.35;
  g.add(intWheel);
  var hubInt = new T.Mesh(new T.CylinderGeometry(0.045, 0.045, 0.05, 16),
    new T.MeshStandardMaterial({ color: 0x2a2a33, roughness: 0.4, metalness: 0.5 }));
  hubInt.rotation.z = Math.PI / 2;
  hubInt.position.set(0.80, 0.90, -0.38);
  g.add(hubInt);
  [-0.07, 0.07].forEach(function(dx) { iBox(0.03, 0.05, 0.03, 0.80 + dx, 0.90, -0.38, darkTrim); }); // 多功能按键

  // ── 前排座椅（坐垫 + 靠背 + 头枕 + 头枕支柱）──
  function buildSeat(x, z) {
    iBox(0.48, 0.12, 0.46, x, 0.52, z, seatMat);          // 坐垫
    iBox(0.10, 0.50, 0.44, x - 0.08, 0.78, z, seatMat);   // 靠背（略后倾）
    iBox(0.10, 0.10, 0.28, x - 0.06, 1.05, z, seatMat);   // 头枕
    iBox(0.015, 0.08, 0.02, x - 0.08, 0.98, z, chromeInt); // 头枕支柱
  }
  buildSeat(0.05, -0.38);  // driver
  buildSeat(0.05, 0.38);   // passenger

  // ── 后排连排座椅（坐垫 + 靠背 + 头枕×2）──
  iBox(1.40, 0.12, 0.30, -0.70, 0.50, 0, seatMat);         // 坐垫
  iBox(0.10, 0.45, 1.30, -0.78, 0.72, 0, seatMat);         // 靠背
  [-0.42, 0.42].forEach(function(z) { iBox(0.10, 0.10, 0.30, -0.76, 0.98, z, seatMat); }); // 后排头枕

  // ── 中央扶手箱 + 电子档把 + 杯架 ──
  iBox(0.34, 0.06, 0.22, 0.22, 0.52, 0, accentMat);        // 扶手箱
  iBox(0.05, 0.06, 0.03, 0.30, 0.57, 0, chromeInt);        // 电子档把
  iBox(0.22, 0.02, 0.16, 0.16, 0.53, 0, darkTrim);         // 杯架

  // ── 踏板（driver 侧）──
  var pedalMat = new T.MeshStandardMaterial({ color: 0x111118, roughness: 0.5 });
  iBox(0.04, 0.10, 0.07, 0.98, 0.44, -0.44, pedalMat);     // 油门
  iBox(0.04, 0.12, 0.08, 0.92, 0.44, -0.34, pedalMat);     // 刹车

  // ── 门板内衬（前后门，两侧）+ 门扶手 ──
  [[0.45, 0.55], [-0.5, 0.45]].forEach(function(cfg) {
    var x = cfg[0], w = cfg[1];
    iBox(w, 0.30, 0.04, x, 0.62, 0.86, softMat);   // 左门板
    iBox(w, 0.30, 0.04, x, 0.62, -0.86, softMat);  // 右门板
    iBox(w * 0.5, 0.03, 0.05, x, 0.70, 0.83, accentMat);
    iBox(w * 0.5, 0.03, 0.05, x, 0.70, -0.83, accentMat);
  });

  // ── A/B/C 柱（车内视觉分隔）──
  [1.00, 0.15, -0.95].forEach(function(x) {
    [-0.66, 0.66].forEach(function(z) {
      var pillar = new T.Mesh(new T.CylinderGeometry(0.025, 0.025, 0.58, 8), interiorMat);
      pillar.position.set(x, 0.96, z);
      g.add(pillar);
    });
  });

  // ── 顶棚内衬 + 车顶内灯 ──
  iBox(1.70, 0.02, 1.28, 0.05, 1.24, 0, softMat);          // 顶棚内衬
  var domeLight = iBox(0.08, 0.02, 0.14, 0.30, 1.20, 0, domeMat); // 车顶内灯
  domeLight.name = 'ambient_dome_light';
  g.userData.ambientLights = [ambientStrip, domeLight];

  // ── 内后视镜 ──
  iBox(0.03, 0.09, 0.05, 0.92, 1.06, 0, darkTrim);         // 镜杆
  iBox(0.02, 0.07, 0.22, 0.93, 1.06, 0,
    new T.MeshStandardMaterial({ color: 0x88aacc, roughness: 0.2, metalness: 0.5 })); // 镜面

  // 车底接触阴影：软边径向渐变平面，补充 AO 感
  g.add(_buildContactShadow(4.6, 2.0));

  // 真实尺寸 1:1 建模，标记 realScale 供调用方跳过非均匀缩放
  g.userData.realScale = true;
  g.userData.trackHalfWidth = wheelZ;
  // 灯锚点与合并后实际灯位同源（F7 灯簇外移 + V-C3 锚点契约）：
  // 刹车贯穿条 (-2.26,0.66) / 转向四角 (2.24/-2.25, z=0.84) /
  // 前灯 (2.24,0.60,z=0.55)，overlay 灯片据此贴合不漂移。
  g.userData.lightAnchors = {
    brakeX: -2.26, brakeY: 0.66, brakeZ: 0.58,
    turnFrontX: 2.24, turnRearX: -2.25, turnY: 0.63, turnZ: 0.84,
    headX: 2.24, headY: 0.60, headZ: 0.55,
  };
  return g;
}

// ── Obstacle model ───────────────────────────────────────────────
/**
 * _buildObstacle — build an obstacle mesh shaped by type.
 * car/suv 复用 _buildSedan 曲面车身（addSpots=false），truck 为
 * 7.0×2.2m 货箱建模，均真实尺寸 1:1 并标记 realScale=true。
 * pedestrian（胶囊+头，约 1.03m 高）/cone 为简化形体，不标
 * realScale。未知 type 落 truck 分支前须由调用方校验类型。
 * @param {string} type   'car'/'suv'/'truck'/'pedestrian'/'cone'
 * @param {number} color  body colour (e.g. 0xff9944). Legacy call signature
 *                        _buildObstacle(colorNumber) is accepted → treated as car.
 * @returns {THREE.Group}
 */
export function _buildObstacle(type, color) {
  const T = window.THREE;
  // Backward-compat: _buildObstacle(number) → sedan of that colour.
  if (typeof type === 'number') { color = type; type = 'car'; }
  color = color || 0xff9944;
  var g = new T.Group();

  if (type === 'pedestrian') {
    // 胶囊形行人：圆柱身体 + 球形头部（区别于车辆轿车外形）
    var pBody = new T.Mesh(
      new T.CylinderGeometry(0.18, 0.18, 0.7, 12),
      new T.MeshStandardMaterial({ color: color, metalness: 0.1, roughness: 0.6 })
    );
    pBody.position.y = 0.35; pBody.castShadow = true; g.add(pBody);
    var head = new T.Mesh(
      new T.SphereGeometry(0.18, 12, 12),
      new T.MeshStandardMaterial({ color: 0xffd9a0, metalness: 0.1, roughness: 0.5 })
    );
    head.position.y = 0.85; g.add(head);
    return g;
  }

  if (type === 'cone') {
    // 圆锥形路障 + 方形底座
    var cone = new T.Mesh(
      new T.ConeGeometry(0.25, 0.7, 16),
      new T.MeshStandardMaterial({ color: color, metalness: 0.1, roughness: 0.5 })
    );
    cone.position.y = 0.35; cone.castShadow = true; g.add(cone);
    var base = new T.Mesh(
      new T.BoxGeometry(0.5, 0.06, 0.5),
      new T.MeshStandardMaterial({ color: 0x222222, roughness: 0.8 })
    );
    base.position.y = 0.03; g.add(base);
    return g;
  }

  // ── car：直接复用 _buildSedan 的 ExtrudeGeometry 曲面车身（同款车漆/轮拱/车灯）──
  // 这样 NPC 轿车与 ego 同等画质，避免 NPC 是方块、ego 是曲面的割裂感。
  if (type === 'car' || type === 'suv') {
    return _buildSedan(color, color, false);
  }

  // ── truck：保留方块货箱建模（卡车货箱本身就是方块，曲面反而失真）──
  g.userData.realScale = true;

  var bodyMat = new T.MeshPhysicalMaterial({
    color: color, metalness: 0.15, roughness: 0.24, envMapIntensity: 1.0,
    clearcoat: 0.9, clearcoatRoughness: 0.08, sheen: new T.Color(0.3, 0.3, 0.3)
  });
  var glassMat = new T.MeshPhysicalMaterial({
    color: 0x223344, metalness: 0.85, roughness: 0.06, envMapIntensity: 1.1, // exempt: glass
    clearcoat: 1.0, clearcoatRoughness: 0.03
  });
  var blackMat = new T.MeshStandardMaterial({ color: 0x151515, roughness: 0.8 });
  var tireMat = new T.MeshStandardMaterial({ color: 0x111111, metalness: 0.05, roughness: 0.82 });
  var hubMat = new T.MeshStandardMaterial({ color: 0x6e767f, metalness: 0.55, roughness: 0.38 }); // exempt: wheel hub

  // 卡车真实尺寸常量
  var BL = 7.0, BH = 1.0, BW = 2.2;
  var wheelR = 0.42, wheelW = 0.32;
  var wFrontX = 2.4, wRearX = -2.4, wZ = 0.95;

  // 车身主体
  var body = new T.Mesh(new T.BoxGeometry(BL, BH, BW, 4, 1, 3), bodyMat);
  body.position.y = 0.52; body.castShadow = true; body.receiveShadow = true; g.add(body);

  {
    // 卡车驾驶室（更高）
    var cab = new T.Mesh(new T.BoxGeometry(2.0, 1.4, BW, 2, 1, 2), bodyMat);
    cab.position.set(BL / 2 - 1.0, 1.2, 0); cab.castShadow = true; g.add(cab);
    // 货箱
    var cargo = new T.Mesh(new T.BoxGeometry(BL - 2.5, 1.6, BW - 0.1, 2, 1, 2), blackMat);
    cargo.position.set(-0.5, 1.3, 0); cargo.castShadow = true; g.add(cargo);
    // 驾驶室车窗
    var tWin = new T.Mesh(new T.BoxGeometry(0.06, 0.5, BW - 0.3), glassMat);
    tWin.position.set(BL / 2 - 0.2, 1.5, 0); g.add(tWin);
  }

  // 轮拱内衬
  var archGeo = new T.BoxGeometry(0.7, 0.38, 0.3, 2, 1, 1);
  var archPos = [[wFrontX, wZ], [wRearX, wZ]];
  for (var ai2 = 0; ai2 < 2; ai2++) {
    var aL = new T.Mesh(archGeo, blackMat);
    aL.position.set(archPos[ai2][0], 0.34, archPos[ai2][1]); g.add(aL);
    var aR = aL.clone(); aR.position.z = -archPos[ai2][1]; g.add(aR);
  }

  // 车轮 — 前后轴分别建 Group，前轴支持转向动画。
  // 轴 Group pivot 在轴中心，车轮相对轴定位（同 _buildSedan 模式）。
  var wheels = [];
  var wheelGeo = new T.CylinderGeometry(wheelR, wheelR, wheelW, 20);
  var hubGeo = new T.CylinderGeometry(wheelR * 0.55, wheelR * 0.55, wheelW + 0.01, 14);
  var spokeGeo = new T.BoxGeometry(wheelR * 1.7, 0.06, wheelW + 0.01);
  var frontAxle = new T.Group();
  frontAxle.position.set(wFrontX, wheelR, 0);
  var rearAxle = new T.Group();
  rearAxle.position.set(wRearX, wheelR, 0);
  for (var wi = 0; wi < 4; wi++) {
    var wg = new T.Group();
    var tire = new T.Mesh(wheelGeo, tireMat);
    tire.rotation.x = Math.PI / 2; tire.castShadow = true; wg.add(tire);
    var hub = new T.Mesh(hubGeo, hubMat);
    hub.rotation.x = Math.PI / 2; wg.add(hub);
    for (var si = 0; si < 5; si++) {
      var spoke = new T.Mesh(spokeGeo, hubMat);
      spoke.rotation.z = (Math.PI * 2 / 5) * si;
      wg.add(spoke);
    }
    var zSign = (wi === 0 || wi === 2) ? wZ : -wZ;
    wg.position.set(0, 0, zSign);
    wg.userData.isWheel = true;
    wg.userData.rollAxis = 'z';
    wheels.push(wg);
    if (wi < 2) frontAxle.add(wg); else rearAxle.add(wg);
  }
  // 车轴可视化横梁（共享 geo + mat）
  frontAxle.add(new T.Mesh(_carGeom.axleBeam, _getAxleBeamMat(T)));
  rearAxle.add(new T.Mesh(_carGeom.axleBeam, _getAxleBeamMat(T)));
  g.add(frontAxle);
  g.add(rearAxle);
  g.userData.frontAxle = frontAxle;
  g.userData.rearAxle = rearAxle;
  g.userData.wheels = wheels;
  // 卡车真实轮半径（wheelR = 0.42），VehicleView 滚动角 = 里程 / r
  g.userData.wheelRadius = wheelR;

  // 车灯（简化 emissive，不加 SpotLight 避免多车动态光源性能灾难）
  // 命名 + userData 引用与 _buildSedan 一致，_setVehicleLights 才能切换刹车/转向/大灯。
  var headMat = new T.MeshStandardMaterial({ color: 0xffffee, emissive: 0xffffee, emissiveIntensity: 1.2, roughness: 0.2 });
  var tailMat = new T.MeshStandardMaterial({ color: 0xff2222, emissive: 0xff1111, emissiveIntensity: 1.2, roughness: 0.2 });
  var hlGeo = new T.BoxGeometry(0.10, 0.20, 0.50, 1, 1, 2);
  var tlGeo = new T.BoxGeometry(0.06, 0.16, 0.42, 1, 1, 2);
  var lightX = BL / 2 - 0.04;
  var headlightMeshes = [], brakeLightMeshes = [];
  function makeObsLight(z, isHead, side) {
    var m = new T.Mesh(isHead ? hlGeo : tlGeo, isHead ? headMat : tailMat);
    m.name = (isHead ? 'headlight_' : 'brakelight_') + side;
    m.position.set(isHead ? lightX : -lightX, 0.58, z);
    g.add(m);
    if (isHead) headlightMeshes.push(m); else brakeLightMeshes.push(m);
  }
  makeObsLight(0.58, true, 'L'); makeObsLight(-0.58, true, 'R');
  makeObsLight(0.58, false, 'L'); makeObsLight(-0.58, false, 'R');

  // 转向灯（琥珀色，四角，name turnsignal_ 供 _setVehicleLights 查找）
  var turnMat = new T.MeshStandardMaterial({ color: 0x8a5a10, emissive: 0xffb300, emissiveIntensity: 0.08, roughness: 0.15 }); // 熄灯暗琥珀不读黄块，点亮语义黄（R6）
  var turnGeo = new T.BoxGeometry(0.10, 0.18, 0.36, 1, 1, 2);
  var turnSignals = {};
  function addTruckTurn(x, z, key) {
    var m = new T.Mesh(turnGeo, turnMat);
    m.name = 'turnsignal_' + key;
    m.position.set(x, 0.85, z);
    g.add(m);
    turnSignals[key] = m;
  }
  addTruckTurn(BL / 2 - 0.02, 1.02, 'FL');
  addTruckTurn(BL / 2 - 0.02, -1.02, 'FR');
  addTruckTurn(-BL / 2 + 0.02, 1.02, 'RL');
  addTruckTurn(-BL / 2 + 0.02, -1.02, 'RR');

  g.userData.headlights = headlightMeshes;
  g.userData.brakeLights = brakeLightMeshes;
  g.userData.turnSignals = turnSignals;
  g.userData.trackHalfWidth = wZ;
  g.userData.lightAnchors = {
    brakeX: -lightX, brakeY: 0.58, brakeZ: 0.58,
    turnFrontX: BL / 2 - 0.02, turnRearX: -BL / 2 + 0.02, turnY: 0.85, turnZ: 1.02,
    headX: lightX, headY: 0.58, headZ: 0.58,
  };

  // 车底接触阴影（真实尺寸）
  g.add(_buildContactShadow(BL * 1.1, BW * 1.1));

  return g;
}

// ── Material sanity audit ────────────────────────────────────────
/**
 * _auditSceneMaterials — scan a THREE.Scene for materials whose Color-typed
 * property holds something other than a real THREE.Color (e.g. a raw number
 * mistakenly passed where a Color is required, as with the `sheen: 0.4`
 * MeshPhysicalMaterial bug in _buildSedan/_buildObstacle/models.js). Pure
 * read — safe to call from devtools or from an error handler.
 *
 * @param {THREE.Scene} scene
 * @returns {Array} up to 20 findings: { objectName, objectType, materialType, materialUuid, prop, value, valueType }
 */
export function _auditSceneMaterials(scene) {
  var COLOR_PROPS = ['color', 'emissive', 'sheen', 'specular', 'sheenColor'];
  var findings = [];
  if (!scene || !scene.traverse) return findings;
  scene.traverse(function(obj) {
    if (findings.length >= 20) return;
    if (!(obj.isMesh || obj.isLine || obj.isPoints || obj.isSprite) || !obj.material) return;
    var mats = Array.isArray(obj.material) ? obj.material : [obj.material];
    for (var i = 0; i < mats.length; i++) {
      var m = mats[i];
      if (!m) continue;
      for (var j = 0; j < COLOR_PROPS.length; j++) {
        var prop = COLOR_PROPS[j];
        var v = m[prop];
        if (v === null || v === undefined || v.isColor === true) continue;
        findings.push({
          objectName: obj.name || '(unnamed)',
          objectType: obj.type,
          materialType: m.type,
          materialUuid: m.uuid,
          prop: prop,
          value: typeof v === 'object' ? JSON.stringify(v) : v,
          valueType: typeof v
        });
        if (findings.length >= 20) return;
      }
    }
  });
  return findings;
}

// ── Colour map ───────────────────────────────────────────────────
const _obsColors = {
  car: 0xff9944,
  truck: 0xff4422,
  pedestrian: 0x33ff88,
  cyclist: 0x33ddff,
  cone: 0xff6600
};

// ═════════════════════════════════════════════════════════════════
// Phase 4.9: removed all `window.X = X` assignments here.
// app.js re-publishes the names used by inline-onclick handlers under
// a single `window.flowboard` namespace object. Internal modules
// communicate via ES module imports only.
// ═════════════════════════════════════════════════════════════════
