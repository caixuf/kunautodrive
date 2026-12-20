/**
 * ETCGateView.js — ETC 收费广场门架
 *
 * 从 utils.js _buildETCGate 搬迁：4 车道收费广场
 *   - 广场地面（深沥青）
 *   - 入口大型标志门架（跨全部车道，"ETC"发光字）
 *   - 4 个收费亭（黄黑警示岛 + 小屋 + 屋顶 + 窗 + 显示屏）
 *   - 4 套 ETC 门架（2 立柱 + 横梁 + 标志板 + 栏杆）
 *   - 4 个栏杆 boom：根据 entity.state 控制抬起角度
 *
 * update(store) 扫描 entities 里 type='etc_gate' 的实体，
 *   state='open'/'closed' 或 1/0 → boom.rotation.x 抬起/落下
 *
 * 单个 ETC 广场 mesh 内含全部 4 车道，position 取 entity.x/y。
 */

import { getStdMaterial, createEmissiveMaterial, disposeOwned } from '../core/AssetFactory.js';
import { worldToThree, headingToRotationY, directionToRotationY } from '../math/Coord.js';
import { roadHeightAt } from '../math/RoadHeight.js';
import {
  applyWorldDetail, makeConcreteTexture, makeWearTexture,
} from '../utils/ProceduralMaterials.js';
import { makeSignTexture } from '../utils/CanvasTextureFactory.js';
import { SCENE } from '../theme/tokens.js';

const _css = (hex) => '#' + hex.toString(16).padStart(6, '0');

/* R5 实体牌面：深色边框盒 + 正面文字面（朝 -x 来车方向）。
 * 旧版标志是无字黄条/蓝条悬在横梁上，读作漂浮色块；牌面必须
 * 有框、有字、有支撑。无 DOM 时退回纯色面（测试环境）。 */
function _signPanel(text, w, h, bgCss, fgCss, frameMat) {
  const grp = new THREE.Group();
  grp.userData = { signText: text, signW: w, signH: h };
  const frame = new THREE.Mesh(new THREE.BoxGeometry(0.06, h + 0.08, w + 0.08), frameMat);
  frame.name = 'etc-sign-frame';
  grp.add(frame);
  let faceMat;
  if (typeof document !== 'undefined') {
    try {
      const tex = makeSignTexture(text, bgCss, fgCss, fgCss, {
        width: 512, height: Math.max(64, Math.round(512 * h / w)),
        fontSize: Math.round(512 * h / w * 0.46), borderWidth: 6, // R7 首行边距：字号预留上下呼吸
      });
      faceMat = new THREE.MeshStandardMaterial({
        map: tex, emissiveMap: tex, emissive: SCENE.etcSignFg,
        emissiveIntensity: 0.38, roughness: 0.45, metalness: 0.05,
      });
    } catch (_e) { faceMat = null; }
  }
  if (!faceMat) faceMat = createEmissiveMaterial(SCENE.etcSignFaceFallback, 0.35);
  const face = new THREE.Mesh(new THREE.PlaneGeometry(w, h), faceMat);
  face.name = 'etc-sign-panel';
  face.position.x = -0.035;
  face.rotation.y = -Math.PI / 2;
  grp.add(face);
  /* R6 牌背边框纹理+加强筋：对向车道看到的牌背旧版是整块空白
   * 深色板，读作未完工黑板。背板带边框纹理与两道横筋。 */
  let backMat = null;
  if (typeof document !== 'undefined') {
    try {
      const backTex = makeSignTexture('', _css(SCENE.etcSignBack),
        _css(SCENE.etcSignBackRib), _css(SCENE.etcDarkMetal), {
        width: 512, height: Math.max(64, Math.round(512 * h / w)), borderWidth: 14,
      });
      backMat = new THREE.MeshStandardMaterial({
        map: backTex, roughness: 0.55, metalness: 0.35,
      });
    } catch (_e) { backMat = null; }
  }
  if (!backMat) backMat = getStdMaterial(SCENE.etcSignBack, 0.55, 0.35);
  const back = new THREE.Mesh(new THREE.PlaneGeometry(w, h), backMat);
  back.name = 'etc-sign-back';
  back.position.x = 0.035;
  back.rotation.y = Math.PI / 2;
  grp.add(back);
  const ribMat = getStdMaterial(SCENE.etcSignBackRib, 0.5, 0.4);
  for (const ry of [-h * 0.28, h * 0.28]) {
    const rib = new THREE.Mesh(new THREE.BoxGeometry(0.03, 0.045, w * 0.94), ribMat);
    rib.name = 'etc-sign-back-rib';
    rib.position.set(0.05, ry, 0);
    grp.add(rib);
  }
  // R9 牌背结构：竖筋两道与横筋成井字，背向近景读作加强结构非平板
  for (const rz of [-w * 0.3, w * 0.3]) {
    const vrib = new THREE.Mesh(new THREE.BoxGeometry(0.03, h * 0.92, 0.045), ribMat);
    vrib.name = 'etc-sign-back-vrib';
    vrib.position.set(0.05, 0, rz);
    grp.add(vrib);
  }
  return grp;
}

const N_BOOTHS = 4;
const LANE_W = 3.5;

export function createETCGateView(scene) {
  // entity id → { group, booms: [boom×4] }
  const pool = new Map();

  function _createETCGate() {
    const g = new THREE.Group();
    const totalWidth = N_BOOTHS * LANE_W;
    const halfW = totalWidth / 2;

    // ── 共享材质 ──
    const plazaMat    = applyWorldDetail(new THREE.MeshStandardMaterial({
      color: SCENE.etcPlaza, roughness: 0.9, metalness: 0.02,
    }), makeWearTexture(), { tileM: 7, strength: 0.55 });
    // R10 plaza 岛面混凝土灰（旧整岛发光黄读作黄块）；黄只作岛端警示条
    const islandMat   = applyWorldDetail(new THREE.MeshStandardMaterial({
      color: SCENE.etcIslandConcrete, roughness: 0.82, metalness: 0.05,
    }), makeConcreteTexture(), { tileM: 3, strength: 0.75 });
    const islandHazardMat = createEmissiveMaterial(SCENE.etcHazard, 0.15);
    const boothMat    = applyWorldDetail(new THREE.MeshStandardMaterial({
      color: SCENE.etcBooth, roughness: 0.5, metalness: 0.12,
    }), makeConcreteTexture(), { tileM: 3, strength: 0.45 });
    const boothRoofMat= createEmissiveMaterial(SCENE.etcBoothRoof, 0.18);
    boothRoofMat.color.setHex(SCENE.etcBoothRoof); boothRoofMat.emissive.setHex(SCENE.etcBoothRoofEmissive);
    const glassMat    = createEmissiveMaterial(SCENE.etcGlass, 0.12);
    glassMat.color.setHex(SCENE.etcGlass); glassMat.emissive.setHex(SCENE.etcGlassEmissive);
    const poleMat     = getStdMaterial(SCENE.etcPole, 0.35, 0.6);
    const signMat     = createEmissiveMaterial(SCENE.etcSignBlue, 0.55);
    signMat.color.setHex(SCENE.etcSignBlue); signMat.emissive.setHex(SCENE.etcSignBlueEmissive);
    const boomMat     = createEmissiveMaterial(SCENE.etcBoomYellow, 0.35);
    boomMat.color.setHex(SCENE.etcBoomYellow); boomMat.emissive.setHex(SCENE.etcBoomEmissive);
    const tipMat      = createEmissiveMaterial(SCENE.etcTipRed, 0.9);

    // ── 广场地面 ──
    const plaza = new THREE.Mesh(
      new THREE.PlaneGeometry(10.0, totalWidth + 2.5),
      plazaMat
    );
    plaza.rotation.x = -Math.PI / 2;
    plaza.position.y = 0.02;
    plaza.receiveShadow = true;
    g.add(plaza);

    // ── 入口大型标志门架 ──
    const megaPoleGeo = new THREE.CylinderGeometry(0.16, 0.20, 7.0, 12);
    const megaPole1 = new THREE.Mesh(megaPoleGeo, poleMat);
    megaPole1.position.set(-3.5, 3.5, -halfW - 0.7);
    megaPole1.castShadow = true;
    g.add(megaPole1);
    const megaPole2 = new THREE.Mesh(megaPoleGeo, poleMat);
    megaPole2.position.set(-3.5, 3.5, halfW + 0.7);
    megaPole2.castShadow = true;
    g.add(megaPole2);
    const megaBeam = new THREE.Mesh(
      new THREE.BoxGeometry(0.22, 0.22, totalWidth + 1.6),
      poleMat
    );
    megaBeam.position.set(-3.5, 6.85, 0);
    megaBeam.castShadow = true;
    g.add(megaBeam);
    const megaSign = new THREE.Mesh(
      new THREE.BoxGeometry(0.10, 0.85, totalWidth * 0.7),
      signMat
    );
    megaSign.position.set(-3.38, 6.85, 0);
    g.add(megaSign);
    // R5：ETC 字面落实到标志牌正面（旧版绿条悬在牌下读作漂浮件）
    const megaFace = _signPanel('ETC 收费站', totalWidth * 0.66, 0.72,
      _css(SCENE.etcSignGreen), _css(SCENE.etcSignFg), poleMat);
    megaFace.position.set(-3.44, 6.85, 0);
    g.add(megaFace);

    // ── 共享几何体 ──
    const poleGeo   = new THREE.CylinderGeometry(0.08, 0.10, 5.0, 10);
    const beamGeo   = new THREE.BoxGeometry(0.12, 0.12, LANE_W - 0.15);
    const signGeo   = new THREE.BoxGeometry(0.06, 0.32, (LANE_W - 0.15) * 0.75);
    /* R12 etc_plaza 余量真实放大（记账）：R11 岛 3.4×1.70
     * 垫侧余量 0.25m 仍贴边。岛扩至 4.2×2.10，垫四周余量
     * x 1.17 / z 0.45m；相邻岛间距 3.5m，岛间仍留 1.4m
     * 车道净空，不侵车道。 */
    const islandGeo = new THREE.BoxGeometry(4.2, 0.20, 2.10);
    const boothGeo  = new THREE.BoxGeometry(1.7, 2.3, 1.05);
    const roofGeo   = new THREE.BoxGeometry(1.85, 0.12, 1.2);
    const winGeo    = new THREE.BoxGeometry(0.04, 0.7, 0.85);

    const booms = [];

    // ── 4 个并列收费口 ──
    for (let i = 0; i < N_BOOTHS; i++) {
      const zCenter = (i - (N_BOOTHS - 1) / 2) * LANE_W;
      const poleZ1 = zCenter - LANE_W / 2 + 0.15;
      const poleZ2 = zCenter + LANE_W / 2 - 0.15;
      const islandZ = zCenter + LANE_W / 2 - 0.25;

      // 收费岛（混凝土灰承托面，警示黄只留岛端条，见下）
      const island = new THREE.Mesh(islandGeo, islandMat);
      island.name = 'etc-plaza-island';
      island.position.set(0, 0.10, islandZ);
      island.castShadow = true; island.receiveShadow = true;
      g.add(island);
      // 岛端警示条（来车端，贴岛面）+ 亭体底座垫（底座贴合岛面）
      const endStripe = new THREE.Mesh(new THREE.BoxGeometry(0.28, 0.02, 2.00), islandHazardMat);
      endStripe.name = 'etc-plaza-island-stripe';
      endStripe.position.set(-1.92, 0.205, islandZ);
      g.add(endStripe);
      const boothPlinth = new THREE.Mesh(new THREE.BoxGeometry(1.86, 0.08, 1.20),
        getStdMaterial(SCENE.etcPlinthConcrete, 0.8, 0.06));
      boothPlinth.name = 'etc-plaza-booth-plinth';
      boothPlinth.position.set(0, 0.24, islandZ);
      boothPlinth.receiveShadow = true;
      g.add(boothPlinth);

      // 收费亭
      const booth = new THREE.Mesh(boothGeo, boothMat);
      booth.name = 'etc-plaza-booth';
      booth.position.set(0, 1.43, islandZ); // R10 亭底落在底座垫顶面 0.28
      booth.castShadow = true;
      g.add(booth);
      const roof = new THREE.Mesh(roofGeo, boothRoofMat);
      roof.position.set(0, 2.64, islandZ);
      g.add(roof);
      const win = new THREE.Mesh(winGeo, glassMat);
      win.position.set(-0.86, 1.58, islandZ);
      g.add(win);
      const screenBezel = new THREE.Mesh(
        new THREE.BoxGeometry(0.05, 0.30, 0.57), poleMat);
      screenBezel.name = 'etc-screen-bezel';
      screenBezel.position.set(-0.87, 1.13, islandZ);
      g.add(screenBezel);
      const screenFace = _signPanel('ETC', 0.45, 0.18, _css(SCENE.etcScreenBg), _css(SCENE.etcScreenFg), poleMat);
      screenFace.position.set(-0.905, 1.13, islandZ);
      g.add(screenFace);

      /* R12 门架立柱同岛面不穿台阶：旧 pole1/pole2 在 x=0
       * 正穿收费亭体与岛面（柱底 y=0 埋入岛下）。现两柱移
       * 岛东缘 x=1.62（垫边 0.93 与岛边 2.10 之间），柱底
       * 落岛顶 y=0.20、柱顶齐横梁 4.85；首车道 pole1 无岛
       * 落广场地面 y=0。横梁/车道牌随柱移至 x=1.62。 */
      const islandPoleGeo = new THREE.CylinderGeometry(0.08, 0.10, 4.65, 10);
      const pole1 = new THREE.Mesh(i === 0 ? poleGeo : islandPoleGeo, poleMat);
      pole1.name = 'etc-plaza-pole';
      pole1.position.set(1.62, i === 0 ? 2.5 : 2.525, poleZ1);
      pole1.castShadow = true;
      g.add(pole1);
      const pole2 = new THREE.Mesh(islandPoleGeo, poleMat);
      pole2.name = 'etc-plaza-pole';
      pole2.position.set(1.62, 2.525, poleZ2);
      pole2.castShadow = true;
      g.add(pole2);
      const beam = new THREE.Mesh(beamGeo, poleMat);
      beam.position.set(1.62, 4.85, zCenter);
      beam.castShadow = true;
      g.add(beam);
      const laneSign = new THREE.Mesh(signGeo, signMat);
      laneSign.position.set(1.71, 4.85, zCenter);
      g.add(laneSign);
      const laneFace = _signPanel('ETC 车道', (LANE_W - 0.15) * 0.7, 0.26,
        _css(SCENE.etcSignGreen), _css(SCENE.etcSignFg), poleMat);
      laneFace.position.set(1.675, 4.85, zCenter);
      g.add(laneFace);

      // 栏杆 boom（pivot 在 pole1 端，绕 Y 抬起）
      const boomLen = LANE_W - 0.35;
      const boomGeo = new THREE.BoxGeometry(0.07, 0.07, boomLen);
      boomGeo.translate(0, 0, boomLen / 2);
      const boom = new THREE.Mesh(boomGeo, boomMat);
      boom.position.set(1.62, 4.45, poleZ1); // R12 随门架柱移岛东缘
      boom.castShadow = true;
      g.add(boom);
      booms.push(boom);

      // 末端红色警示灯
      const tipLight = new THREE.Mesh(
        new THREE.SphereGeometry(0.06, 8, 6),
        tipMat
      );
      tipLight.position.set(0, 4.45, poleZ1 + boomLen);
      g.add(tipLight);
    }

    g.userData.booms = booms;
    scene.add(g);
    return { group: g, booms };
  }

  /** 判断闸门是停车场/匝道单车道道闸，还是高速公路 4 车道 ETC 收费广场 */
  function _isParkingBarrier(store, ent) {
    if (ent && ent.gate_style === 'etc_plaza') return false;
    if (ent && ent.gate_style === 'parking_barrier') return true;
    const edges = (store && store.roadNetwork && Array.isArray(store.roadNetwork.edges))
      ? store.roadNetwork.edges
      : [];
    let bestDist = Infinity;
    let bestEdge = null;
    const ex = Number(ent && ent.x) || 0;
    const ey = Number(ent && ent.y) || 0;
    for (const edge of edges) {
      const nodes = Array.isArray(edge && edge.nodes) ? edge.nodes : [];
      for (let i = 1; i < nodes.length; i++) {
        const a = nodes[i - 1], b = nodes[i];
        const ax = Array.isArray(a) ? a[0] : a.x;
        const ay = Array.isArray(a) ? a[1] : a.y;
        const bx = Array.isArray(b) ? b[0] : b.x;
        const by = Array.isArray(b) ? b[1] : b.y;
        const dx = bx - ax, dy = by - ay;
        const len2 = dx * dx + dy * dy || 1e-9;
        const t = Math.max(0, Math.min(1, ((ex - ax) * dx + (ey - ay) * dy) / len2));
        const d = Math.hypot(ex - (ax + t * dx), ey - (ay + t * dy));
        if (d < bestDist) {
          bestDist = d;
          bestEdge = edge;
        }
      }
    }
    if (!bestEdge) return true;
    const t = String(bestEdge.type || '').toLowerCase();
    const n = String(bestEdge.name || '').toLowerCase();
    if (t === 'open_ramp' || t === 'garage_hall' || t === 'ramp' || t === 'parking') return true;
    if (n.includes('ramp') || n.includes('lot') || n.includes('park') || n.includes('garage')) return true;
    return (Number(bestEdge.lanes) || 2) <= 2;
  }

  /** 停车场/坡道出口标准道闸（安全岛 + 黄色道闸机箱 + 红白条纹起落杆 + 车牌识别一体机 + LED 屏） */
  function _createParkingBarrierGate() {
    const g = new THREE.Group();

    const islandMat = applyWorldDetail(new THREE.MeshStandardMaterial({
      color: SCENE.etcIslandConcrete, roughness: 0.8, metalness: 0.08,
    }), makeConcreteTexture(), { tileM: 3, strength: 0.8 });
    const hazardMat = createEmissiveMaterial(SCENE.etcHazard, 0.12); // R10 黄反光降发光
    const cabinetMat = createEmissiveMaterial(SCENE.etcCabinet, 0.10); // R10 机箱橙降饱和发光
    const darkMetalMat = getStdMaterial(SCENE.etcDarkMetal, 0.45, 0.4);
    const poleMat = getStdMaterial(SCENE.etcPoleLight, 0.38, 0.45);
    const ledRedMat = createEmissiveMaterial(SCENE.etcLedRed, 0.9);
    const ledGreenMat = createEmissiveMaterial(SCENE.etcLedGreen, 0.9);
    const whiteBarMat = getStdMaterial(SCENE.etcBarWhite, 0.35, 0.05);
    const redBarMat = createEmissiveMaterial(SCENE.etcBarRed, 0.28);
    const lensMat = createEmissiveMaterial(SCENE.etcLensBlue, 0.65);

    /* R12 安全岛余量入图再放大：R11 岛 4.4×1.28 图上底座
     * 仍贴岛边、余量不可读。岛扩至 5.2×1.70（中心 z 2.12，
     * z∈[1.27,2.97] 车道侧不侵入），垫四周余量 ≥0.37m
     * （机箱垫车道侧 0.37、牌柱垫外侧 0.61、端部 ≥1.19）。 */
    const island = new THREE.Mesh(new THREE.BoxGeometry(5.2, 0.16, 1.70), islandMat);
    island.name = 'etc-safety-island';
    island.position.set(0, 0.08, 2.12);
    island.castShadow = true;
    island.receiveShadow = true;
    g.add(island);

    // R9 警示条只留岛端两道：R8 四道黄条横贯岛面读作沟槽切分，
    // 岛面应是整块混凝土灰承托面，警示只在来车端头
    for (const sx of [-2.42, 2.42]) {
      const stripe = new THREE.Mesh(new THREE.BoxGeometry(0.20, 0.02, 1.62), hazardMat);
      stripe.name = 'etc-island-stripe';
      stripe.position.set(sx, 0.165, 2.12);
      g.add(stripe);
    }

    // R9 设备承托垫全落岛内（包含断言入测）：岛 x∈[-1.8,1.8]、
    // z∈[1.52,2.38]；R8 牌柱垫 pz=2.18 深 0.62 → z 上沿 2.49
    // 探出岛外 0.11m。现牌柱垫收至 pz=2.05（上沿 2.36<2.38）。
    // 承托垫与岛同混凝土色系（略亮一档），不再异色块压岛面。
    const plinthMat = applyWorldDetail(new THREE.MeshStandardMaterial({
      color: SCENE.etcPlinthConcrete, roughness: 0.82, metalness: 0.06,
    }), makeConcreteTexture(), { tileM: 3, strength: 0.7 });
    for (const [px, pw, pz] of [[0, 0.62, 1.95], [-1.0, 0.52, 1.95], [1.15, 0.52, 2.05]]) {
      const plinth = new THREE.Mesh(new THREE.BoxGeometry(pw, 0.07, 0.62), plinthMat);
      plinth.name = 'etc-device-plinth';
      plinth.position.set(px, 0.195, pz);
      plinth.receiveShadow = true;
      g.add(plinth);
    }

    // 2. 道闸机箱（黄色主机箱 + 顶部红/绿状态灯）
    const cabinet = new THREE.Mesh(new THREE.BoxGeometry(0.42, 1.08, 0.36), cabinetMat);
    cabinet.name = 'etc-cabinet';
    cabinet.position.set(0.0, 0.77, 1.95);
    // R10 设备底座裙边贴合承托垫（机箱/识别机底与垫面无缝）
    for (const [bx, bz, bw, bd] of [[0, 1.95, 0.50, 0.44], [-1.0, 1.95, 0.30, 0.28]]) {
      const skirt = new THREE.Mesh(new THREE.BoxGeometry(bw, 0.06, bd), darkMetalMat);
      skirt.name = 'etc-device-base';
      skirt.position.set(bx, 0.26, bz);
      g.add(skirt);
    }
    cabinet.castShadow = true;
    g.add(cabinet);

    const cap = new THREE.Mesh(new THREE.BoxGeometry(0.46, 0.10, 0.40), darkMetalMat);
    cap.position.set(0.0, 1.35, 1.95);
    g.add(cap);

    const statusLed = new THREE.Mesh(new THREE.BoxGeometry(0.28, 0.06, 0.41), ledRedMat);
    statusLed.position.set(0.0, 1.29, 1.95);
    g.add(statusLed);

    // 3. 红白相间起落杆（pivot 在机箱左侧 z=+1.68, y=0.92，向 -z 横跨车道 3.45m）
    const boomPivot = new THREE.Group();
    boomPivot.name = 'etc-boom-pivot';
    // R6 栏杆端抵机箱：枢轴移入机箱轮廓内（机箱 z 1.70..2.06），
    // 旧枢轴 z=1.68 与机箱留缝，近景读作栏杆悬空未接机
    boomPivot.position.set(0.0, 0.99, 1.93);
    const boomLen = 3.63; // 远端仍到 z=-1.77，与 R5 一致
    const segCount = 8;
    const segLen = boomLen / segCount;
    for (let i = 0; i < segCount; i++) {
      const seg = new THREE.Mesh(
        new THREE.BoxGeometry(0.06, 0.085, segLen),
        i % 2 === 0 ? redBarMat : whiteBarMat
      );
      seg.position.set(0, 0, -(i + 0.5) * segLen);
      seg.name = 'etc-boom-seg';
      seg.castShadow = true;
      boomPivot.add(seg);
    }
    const rubberEdge = new THREE.Mesh(
      new THREE.BoxGeometry(0.05, 0.03, boomLen),
      darkMetalMat
    );
    rubberEdge.position.set(0, -0.055, -boomLen * 0.5);
    boomPivot.add(rubberEdge);
    const tipLight = new THREE.Mesh(new THREE.SphereGeometry(0.055, 8, 6), ledRedMat);
    tipLight.position.set(0, 0, -boomLen);
    boomPivot.add(tipLight);
    g.add(boomPivot);

    // 4. 车牌识别一体机（位于道闸前方 1.0m 安全岛上）
    const kioskPole = new THREE.Mesh(new THREE.BoxGeometry(0.20, 1.52, 0.18), darkMetalMat);
    kioskPole.position.set(-1.0, 0.99, 1.95);
    kioskPole.castShadow = true;
    g.add(kioskPole);

    // R5 识别屏：边框 + 可读内容（旧版纯绿发光块无框无字）
    // R6 识别屏横版两行：旧版竖屏 0.36×0.44 塞车牌字面截断成 '88'
    const screenBezel = new THREE.Mesh(new THREE.BoxGeometry(0.06, 0.40, 0.68), darkMetalMat);
    screenBezel.name = 'etc-screen-bezel';
    screenBezel.position.set(-1.10, 1.45, 1.95);
    g.add(screenBezel);
    const screenFace = _signPanel('沪A·88888\nETC 通行', 0.60, 0.32, _css(SCENE.etcScreenBg), _css(SCENE.etcScreenFg), darkMetalMat);
    screenFace.name = 'etc-screen-face';
    screenFace.position.set(-1.16, 1.45, 1.95); // R7 屏面在边框前，首行不被框沿切
    g.add(screenFace);

    /* R8 相机盒支架成体系：识别机立柱顶伸竖杆→横臂→相机盒，
     * 加斜撑三角，旧版横臂/安装板/盒体三件错位读作漂浮黑盒。 */
    const camMast = new THREE.Mesh(new THREE.BoxGeometry(0.06, 0.42, 0.06), poleMat);
    camMast.name = 'etc-cam-bracket';
    camMast.position.set(-0.94, 1.86, 1.95);
    g.add(camMast);
    const camArm = new THREE.Mesh(new THREE.BoxGeometry(0.34, 0.05, 0.06), poleMat);
    camArm.name = 'etc-cam-bracket';
    camArm.position.set(-1.06, 2.05, 1.95);
    g.add(camArm);
    const camBrace = new THREE.Mesh(new THREE.BoxGeometry(0.30, 0.035, 0.035), poleMat);
    camBrace.name = 'etc-cam-bracket';
    camBrace.position.set(-1.03, 1.93, 1.95);
    camBrace.rotation.z = 0.62;
    g.add(camBrace);
    const camMount = new THREE.Mesh(new THREE.BoxGeometry(0.05, 0.18, 0.20), darkMetalMat);
    camMount.name = 'etc-cam-bracket';
    camMount.position.set(-1.20, 1.96, 1.95);
    g.add(camMount);
    const camHousing = new THREE.Mesh(new THREE.BoxGeometry(0.26, 0.16, 0.17), poleMat);
    camHousing.name = 'etc-cam-housing';
    camHousing.position.set(-1.24, 1.92, 1.95);
    g.add(camHousing);
    const camHood = new THREE.Mesh(new THREE.BoxGeometry(0.12, 0.03, 0.19), darkMetalMat);
    camHood.name = 'etc-cam-hood';
    camHood.position.set(-1.38, 2.02, 1.95);
    camHood.rotation.z = 0.15;
    g.add(camHood);

    const camLens = new THREE.Mesh(new THREE.CylinderGeometry(0.04, 0.04, 0.06, 8), lensMat);
    camLens.rotation.z = Math.PI / 2;
    camLens.position.set(-1.39, 1.92, 1.95);
    g.add(camLens);

    /* 5. R5 拆龙门架：旧版双柱横跨车道，并排双闸时内侧柱正好
     * 站在相邻车道中央、无安全岛（中央立柱），黄标志条无字悬在
     * 横梁上读作漂浮色块。改为安全岛侧单立柱 + 实体牌面：立柱
     * 落在岛上（z=+1.88，与机箱同岛），牌面朝来车方向，支架
     * 把牌背与立柱连成一体，车道内零立柱。 */
    /* R8 左柱真移牌背（图证口径）：旧版立柱 z=1.88 落在牌面
     * z 投影内（牌心 1.30 宽 1.45 → 0.58..2.02），背向机位柱身
     * 整段压在牌背上读作柱在牌前。现立柱移到牌面投影外
     * （z=2.22，岛面加宽后仍落岛），x=1.15 在牌背之后，
     * 双横臂沿 z 把牌背与立柱连成一体——正/背机位柱身都不
     * 切牌面。 */
    const signPost = new THREE.Mesh(new THREE.CylinderGeometry(0.055, 0.07, 2.42, 10), poleMat);
    signPost.name = 'etc-island-sign-post';
    // R12 立柱同岛面不穿台阶：旧柱高 2.7/中心 1.42 柱底
    // y=0.07 穿承托垫（顶 0.23）与岛面（顶 0.16）；现柱底
    // 恰落垫顶 0.23，与机箱/识别机同承托面，柱顶 2.65
    signPost.position.set(1.15, 1.44, 2.16);
    signPost.castShadow = true;
    g.add(signPost);
    const postBase = new THREE.Mesh(new THREE.CylinderGeometry(0.16, 0.18, 0.10, 12), darkMetalMat);
    postBase.name = 'etc-sign-post-base';
    postBase.position.set(1.15, 0.28, 2.16);
    g.add(postBase);
    const signPanel = _signPanel('ETC 停车场', 1.45, 0.48, _css(SCENE.etcSignGreen), _css(SCENE.etcSignFg), poleMat);
    signPanel.name = 'etc-parking-sign';
    signPanel.position.set(0.86, 2.42, 1.30);
    g.add(signPanel);
    for (const by of [2.28, 2.56]) {
      // 横臂：牌背 (x0.92,z1.55) → 立柱 (x1.15,z2.22) 斜连
      const armLen = Math.hypot(1.15 - 0.92, 2.16 - 1.55);
      const bracket = new THREE.Mesh(new THREE.BoxGeometry(armLen, 0.07, 0.06), poleMat);
      bracket.name = 'etc-sign-bracket';
      bracket.position.set((0.92 + 1.15) / 2, by, (1.55 + 2.16) / 2);
      bracket.rotation.y = directionToRotationY(1.15 - 0.92, 2.16 - 1.55);
      g.add(bracket);
      const collar = new THREE.Mesh(new THREE.CylinderGeometry(0.085, 0.085, 0.09, 10), darkMetalMat);
      collar.name = 'etc-sign-bracket';
      collar.position.set(1.15, by, 2.16);
      g.add(collar);
    }

    scene.add(g);
    return {
      group: g,
      booms: [boomPivot],
      isParkingBarrier: true,
      statusLed,
      ledRedMat,
      ledGreenMat,
    };
  }

  /** boom 抬起角度：state='open'/1 → 抬起；'opening' → 按 progress 平滑抬起；'closed'/0 → 0° 落下 */
  function _setBoomState(entry, state, progress) {
    const isOpen = state === 'open' || state === 1 || state === true;
    const isOpening = state === 'opening';
    const p = (typeof progress === 'number' && Number.isFinite(progress))
      ? Math.max(0, Math.min(1, progress))
      : (isOpen ? 1 : (isOpening ? 0.5 : 0));
    if (entry.isParkingBarrier) {
      const targetAngle = isOpen ? Math.PI * 0.46 : (isOpening ? Math.PI * 0.46 * p : 0);
      for (const boom of entry.booms) {
        boom.rotation.x = targetAngle;
      }
      if (entry.statusLed) {
        entry.statusLed.material = (isOpen || p >= 0.85) ? entry.ledGreenMat : entry.ledRedMat;
      }
      return;
    }
    const targetAngle = isOpen ? -Math.PI / 3 : (isOpening ? (-Math.PI / 3) * p : 0);
    for (const boom of entry.booms) {
      boom.rotation.x = targetAngle;
    }
  }

  /** 主更新入口：扫描 entities 找 type='etc_gate' */
  function update(store) {
    const all = (store.entities || []).filter(e => e.type === 'etc_gate');

    const aliveIds = new Set(all.map(e => e.id));
    for (const [id, entry] of pool.entries()) {
      if (!aliveIds.has(id)) {
        scene.remove(entry.group);
        disposeOwned(entry.group);
        pool.delete(id);
      }
    }

    for (const ent of all) {
      const wantParking = _isParkingBarrier(store, ent);
      let entry = pool.get(ent.id);
      if (entry && Boolean(entry.isParkingBarrier) !== wantParking) {
        scene.remove(entry.group);
        disposeOwned(entry.group);
        pool.delete(ent.id);
        entry = null;
      }
      if (!entry) {
        entry = wantParking ? _createParkingBarrierGate() : _createETCGate();
        pool.set(ent.id, entry);
      }
      const z = (typeof ent.z === 'number' && Number.isFinite(ent.z))
        ? ent.z
        : roadHeightAt(store, ent.x, ent.y);
      entry.group.position.set(...worldToThree(ent.x || 0, ent.y || 0, z));
      entry.group.rotation.y = headingToRotationY(ent.heading || 0);
      _setBoomState(entry, ent.state, ent.progress);
    }
  }

  function clear() {
    for (const [, entry] of pool) {
      scene.remove(entry.group);
      disposeOwned(entry.group);
    }
    pool.clear();
  }

  return { update, clear };
}
