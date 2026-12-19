/**
 * LabelView.js — 实体标签（头顶 速度 + ai_state/类别·置信度）
 *
 * V-C4 口径（判读在 PerceptionState.js 单处）：
 * - 限量分级：最多 12 张 NPC 标签，60m 外不挂；近处/弱势者全量档
 *   （速度+次级信息），远处紧凑档只给速度（无速度不挂空标签）；
 *   候选来自 entities + perceived（感知输出同样挂标签，(type,id)
 *   去重真值优先），入口有界抽样；拥挤时抬高/横移错开或丢弃低
 *   优先级，ego 占位纳入避让，不糊团。
 * - 只说真实字段：坐标/速度全走 finiteOrNull 清洗值，null/''/true/
 *   数字串坐标不落原点；ego 坐标无效不挂 ego 标签；速度显示域
 *   钳制；置信度只认 [0,1]，无则不显示。
 * - 归属可读：每张标签有短引导线连到实体顶部锚点。ego 标签屏幕
 *   锚定在车顶正上方近处（低抬高+小横移，限幅不飘到地平线贴
 *   前车，R3），大一号 + EGO 自车主文案 + 青色底板一眼认；
 *   NPC 标签按距离补偿世界尺度守最小可读像素。
 * - 速度单口径：ego 标签不显示数值速度（速度唯一出处是 HUD，
 *   平滑速度与 HUD 原始速度在突发推进时必然打架，stale 衰减
 *   0.0 与「最后已知」更打架，R3）；stale 时 ego 标签只标
 *   「最后已知」。NPC 速度无 HUD 对应物，照常显示（带符号）。
 * - 遮挡治理：标签/底板/引导线 depthTest 开启，被建筑/前车
 *   挡住的标签不穿墙假活；标签挂在实体顶上方，自身不被遮。
 * - 新鲜度一致降级：stale/disconnected/unknown 时标签去饱和转灰，
 *   但透明度有下限 + 底板加深，小窗下仍可读（降级不等于看不见）；
 *   与感知框/轨迹同口径，不单独报喜。
 * - 纹理生命周期：noCache 纹理归本视图所有，换纹理/删标签都
 *   dispose（旧实现换纹理不释放、且 dispose 的是共享缓存纹理）。
 */

import { worldToThree, forwardENU } from '../math/Coord.js';
import { roadHeightAt } from '../math/RoadHeight.js';
import { makeLabelTexture } from '../utils/CanvasTextureFactory.js';
import { SCENE } from '../theme/tokens.js';
import {
  presentationOf, selectLabels, finiteOrNull, dimensionOr,
  boundedSample, MAX_LABELS, frameBindingOf,
} from './PerceptionState.js';

const LABEL_SCALE_FULL = 3.6;    // R4: 36-40m 次级可读抬一档
const LABEL_SCALE_COMPACT = 3.0;
const LABEL_SCALE_EGO = 2.15;   // R4 尺度收敛：ego 近相机本就大，
                                // 旧 2.9+小窗1.3 压轨迹/前车（R3 图）
const LABEL_LIFT_NPC = 0.72;   // NPC 标签底边距实体顶（引导线短）
const LABEL_LIFT_EGO = 0.38;   // ego 屏幕锚定：贴车顶，不飘地平线
const EGO_SIDE_OFFSET_M = 1.0; // ego 横移限幅（旧 1.25+高抬高飘远）
const CANVAS_W = 320;   // R4 纹理分辨率提升，远距次级文案不糊
const CANVAS_H = 80;
const MAX_LEADERS = MAX_LABELS + 1; // NPC + ego

// 新鲜度色调：sprite material color 乘在纹理上。live 白（原样），
// stale 琥珀灰、disconnected 灰红、unknown 灰、demo 紫灰——
// 与 HUD/HMI 的状态色系一致（F0-C3），不新造一套。
const TINT_BY_STATE = {
  live: 0xffffff,
  demo: SCENE.labelTintDemo,
  unknown: SCENE.labelTintUnknown,
  stale: SCENE.labelTintStale,
  disconnected: SCENE.labelTintDisconnected,
};

// 标签透明度下限：stale/disconnected 降级靠色调+底板+横幅表达，
// 文字本身不许淡到小窗不可读。
const LABEL_OPACITY_FLOOR = 0.85;
// 底板不透明度：非 live 加深，衬托降饱和文字。
const BACKING_OPACITY = {
  live: 0.58, demo: 0.62, unknown: 0.68, stale: 0.74, disconnected: 0.78,
};

function _createLabelSprite(texture) {
  const material = new THREE.SpriteMaterial({
    map: texture,
    transparent: true,
    // 遮挡治理（R3）：旧 depthTest:false 让标签穿建筑/穿前车，
    // 远处目标标签糊在近处画面上误导归属。标签在实体顶上方，
    // 开深度测试只会被真正挡在前面的物体遮住。
    depthTest: true,
    depthWrite: false,
    sizeAttenuation: true,
  });
  const sprite = new THREE.Sprite(material);
  sprite.renderOrder = 30;
  return sprite;
}

function _createBackingTexture() {
  if (typeof document === 'undefined') return null;
  const canvas = document.createElement('canvas');
  canvas.width = 128;
  canvas.height = 32;
  const ctx = canvas.getContext('2d');
  if (!ctx) return null;
  ctx.beginPath();
  if (typeof ctx.roundRect === 'function') ctx.roundRect(1, 1, 126, 30, 8);
  else ctx.rect(1, 1, 126, 30);
  ctx.fillStyle = 'rgba(8, 12, 18, 1)';
  ctx.fill();
  return new THREE.CanvasTexture(canvas);
}

export function createLabelView(scene) {
  const labelGroup = new THREE.Group();
  labelGroup.name = 'labelGroup';
  scene.add(labelGroup);

  /** key(type:id | 'ego') → { sprite, backing, textKey } */
  const _labelMap = new Map();
  const _backingTex = _createBackingTexture();

  // 引导线池：标签 → 实体顶部锚点，一条 LineSegments 全量复用。
  const _leaderPos = new Float32Array(MAX_LEADERS * 2 * 3);
  const _leaderGeo = new THREE.BufferGeometry();
  _leaderGeo.setAttribute('position', new THREE.BufferAttribute(_leaderPos, 3));
  _leaderGeo.setDrawRange(0, 0);
  const _leaderMat = new THREE.LineBasicMaterial({
    color: 0xffffff, transparent: true, opacity: 0.55,
    depthTest: true, depthWrite: false,
  });
  const _leaders = new THREE.LineSegments(_leaderGeo, _leaderMat);
  _leaders.renderOrder = 29;
  _leaders.frustumCulled = false;
  labelGroup.add(_leaders);

  // ego 降级足迹标记（R4 同生共死）：stale 首帧车辆面无最后已知
  // 位姿会隐藏车体（V-C3 硬口径），旧 ego 标签于是浮空无归属。
  // 非动画态在 ego 最后已知位姿画地面足迹框+标签+引导线同生
  // 共死，显式表明「这是最后已知位置」而非假装车还在实时画面。
  const _egoFootPos = new Float32Array(8 * 3);
  const _egoFootGeo = new THREE.BufferGeometry();
  _egoFootGeo.setAttribute('position',
    new THREE.BufferAttribute(_egoFootPos, 3));
  _egoFootGeo.setDrawRange(0, 0);
  const _egoFootMat = new THREE.LineBasicMaterial({
    color: SCENE.labelTintStale, transparent: true, opacity: 0.92,
    depthTest: true, depthWrite: false,
  });
  const _egoFootprint = new THREE.LineSegments(_egoFootGeo, _egoFootMat);
  _egoFootprint.name = 'vc4-ego-degraded-footprint';
  _egoFootprint.renderOrder = 28;
  _egoFootprint.frustumCulled = false;
  _egoFootprint.visible = false;
  labelGroup.add(_egoFootprint);

  function _ensureLabel(key, speed, secondary, primaryText = null) {
    // 速度量化到 0.5 m/s 再换纹理，避免每帧重建 canvas。
    // primaryText 非空时主文案替代速度（ego 标签速度单口径归 HUD）。
    const speedKey = speed === null ? null : Math.round(speed * 2) / 2;
    const textKey = `${speedKey}|${secondary}|${primaryText || ''}`;
    let entry = _labelMap.get(key);
    if (!entry) {
      const tex = makeLabelTexture(speedKey, secondary,
        { width: CANVAS_W, height: CANVAS_H, noCache: true, primaryText, fontSize: 40 });
      const sprite = _createLabelSprite(tex);
      labelGroup.add(sprite);
      let backing = null;
      if (_backingTex) {
        backing = new THREE.Sprite(new THREE.SpriteMaterial({
          map: _backingTex, transparent: true, opacity: BACKING_OPACITY.live,
          depthTest: true, depthWrite: false, sizeAttenuation: true,
        }));
        backing.renderOrder = 29;
        labelGroup.add(backing);
      }
      entry = { sprite, backing, textKey };
      _labelMap.set(key, entry);
    } else if (entry.textKey !== textKey) {
      const old = entry.sprite.material.map;
      entry.sprite.material.map = makeLabelTexture(speedKey, secondary,
        { width: CANVAS_W, height: CANVAS_H, noCache: true, primaryText, fontSize: 40 });
      entry.sprite.material.needsUpdate = true;
      if (old) old.dispose();
      entry.textKey = textKey;
    }
    return entry;
  }

  function _removeLabel(key) {
    const entry = _labelMap.get(key);
    if (!entry) return;
    labelGroup.remove(entry.sprite);
    if (entry.sprite.material.map) entry.sprite.material.map.dispose();
    entry.sprite.material.dispose();
    if (entry.backing) {
      labelGroup.remove(entry.backing);
      entry.backing.material.dispose(); // 底板纹理共享，dispose 时统一释放
    }
    _labelMap.delete(key);
  }

  function _clearAll() {
    for (const key of Array.from(_labelMap.keys())) _removeLabel(key);
    _leaderGeo.setDrawRange(0, 0);
    _egoFootprint.visible = false;
    _egoFootGeo.setDrawRange(0, 0);
    labelGroup.userData.egoDegradedMarker = false;
    labelGroup.userData.labelCount = 0;
    labelGroup.userData.npcLabelCount = 0;
    labelGroup.userData.egoLabel = false;
    labelGroup.userData.labels = [];
  }

  // 小窗放大一档：900px 级窗口下标签像素数先天不足，世界尺度补偿。
  function _viewportScale(isEgo = false) {
    if (typeof document !== 'undefined' && document.documentElement
        && typeof document.documentElement.clientWidth === 'number'
        && document.documentElement.clientWidth > 0
        && document.documentElement.clientWidth < 1100) {
      // ego 近相机小窗不放大（R4：900 下旧 1.3 倍压轨迹）；
      // NPC 远距小窗仍补偿一档但收敛到 1.18 防糊团。
      return isEgo ? 1 : 1.18;
    }
    return 1;
  }

  /**
   * 放置标签并记录引导线。x/y/z/height 必须是清洗后值（调用方保证），
   * offset 为世界 ENU 横移（拥挤错开 / ego 归属错开）。
   * 返回引导线端点 [labelX,labelY,labelZ, anchorX,anchorY,anchorZ]。
   */
  function _place(entry, x, y, z, height, yLift, xOffset, yOffset, scale, pres, lift = LABEL_LIFT_NPC, isEgo = false) {
    const [tx, ty, tz] = worldToThree(x + xOffset, y + yOffset, z);
    const [ax, ay, az] = worldToThree(x, y, z);
    // 挂在实体真实高度上方（行人低、卡车高），缺失时回退 1.5m 车高。
    // lift 是标签中心距实体顶的净空：旧 1.05m 在尾随相机下把 ego
    // 标签投影到地平线贴前车（R2 图实证），ego 限幅 0.38、NPC 0.72。
    const h = dimensionOr(height, 1.5, 6);
    const labelY = ty + h + lift + yLift;
    const s = scale * _viewportScale(isEgo);
    entry.sprite.position.set(tx, labelY, tz);
    entry.sprite.scale.set(s, s * (CANVAS_H / CANVAS_W), 1);
    entry.sprite.material.color.setHex(TINT_BY_STATE[pres.state]);
    entry.sprite.material.opacity = Math.max(
      LABEL_OPACITY_FLOOR, 0.55 + 0.45 * pres.opacity);
    if (entry.backing) {
      entry.backing.position.set(tx, labelY, tz);
      // 底板只衬文字区（纹理内文字约占中部 60% 宽），不做大 billboard。
      entry.backing.scale.set(s * 0.82, s * (CANVAS_H / CANVAS_W) * 0.92, 1);
      entry.backing.material.opacity = BACKING_OPACITY[pres.state];
    }
    return [tx, labelY - s * (CANVAS_H / CANVAS_W) * 0.5, tz, ax, ay + h + 0.1, az];
  }

  function update(store) {
    // 无 DOM 宿主（单测/SSR）没有 canvas 纹理，诚实跳过不崩。
    if (typeof document === 'undefined') return;
    if (!store || store.showLabels === false) {
      _clearAll();
      return;
    }
    const pres = presentationOf(store);
    const active = new Set();
    const leaderEnds = [];
    const probeLabels = [];

    const ego = store.ego;
    const egoX = ego ? finiteOrNull(ego.x) : null;
    const egoY = ego ? finiteOrNull(ego.y) : null;
    if (egoX !== null && egoY !== null) {
      active.add('ego');
      // 速度单口径（R3 集成）：ego 标签不挂数值速度，HUD 是唯一出处；
      // stale/unknown 只标「最后已知」，demo 明示「演示」（吸收 V-C7
      // 次级文本意图，不恢复第二速度源），禁 0.0 与横幅打架。
      const egoSecondary = pres.state === 'demo' ? '演示'
        : pres.animate ? '' : '最后已知';
      const entry = _ensureLabel('ego', null, egoSecondary, 'EGO 自车');
      // ego 标签屏幕锚定：车顶上方低净空 + 右侧小横移限幅，
      // 短引导线连回车顶锚点归属自车（不靠猜哪个标签是 ego）。
      const heading = finiteOrNull(ego.heading);
      let offX = EGO_SIDE_OFFSET_M;
      let offY = 0;
      if (heading !== null) {
        const [fx, fy] = forwardENU(heading);
        offX = fy * EGO_SIDE_OFFSET_M;   // 右侧法向（ENU）
        offY = -fx * EGO_SIDE_OFFSET_M;
      }
      // ego z 域校验（R4）：腐蚀高程不许标签飘天/埋地，走路高。
      const roadZ = roadHeightAt(store, egoX, egoY, undefined);
      const egoZRaw = finiteOrNull(ego.z);
      const egoZ = (egoZRaw !== null && egoZRaw >= -50 && egoZRaw <= 300
        && Math.abs(egoZRaw - roadZ) <= 12) ? egoZRaw : roadZ;
      leaderEnds.push(_place(entry, egoX, egoY,
        egoZ, ego.height, 0, offX, offY,
        LABEL_SCALE_EGO, pres, LABEL_LIFT_EGO, true));
      // 降级足迹与标签同生共死（见创建处注释）。
      const degraded = !pres.animate;
      _egoFootprint.visible = degraded;
      if (degraded) {
        const halfL = dimensionOr(ego.length, 4.6, 6.5) * 0.5;
        const halfW = dimensionOr(ego.width, 2.0, 3.0) * 0.5;
        const [hfx, hfy] = heading !== null
          ? forwardENU(heading) : [1, 0];
        const corners = [
          [halfL, -halfW], [halfL, halfW],
          [-halfL, halfW], [-halfL, -halfW],
        ].map(([fo, ro]) => worldToThree(
          egoX + fo * hfx - ro * hfy,
          egoY + fo * hfy + ro * hfx, egoZ + 0.14));
        const order = [0, 1, 1, 2, 2, 3, 3, 0];
        order.forEach((ci, i) => {
          _egoFootPos[i * 3] = corners[ci][0];
          _egoFootPos[i * 3 + 1] = corners[ci][1];
          _egoFootPos[i * 3 + 2] = corners[ci][2];
        });
        _egoFootGeo.attributes.position.needsUpdate = true;
        _egoFootGeo.setDrawRange(0, 8);
        _egoFootMat.color.setHex(TINT_BY_STATE[pres.state]);
        _egoFootMat.opacity = 0.92;
      } else {
        _egoFootGeo.setDrawRange(0, 0);
      }
      labelGroup.userData.egoDegradedMarker = degraded;
      if (entry.backing) {
        entry.backing.material.color.setHex(SCENE.labelEgoBacking);
      }
      entry.sprite.userData.vc4 = {
        key: 'ego', speed: null, secondary: egoSecondary,
        dist: 0, tier: 'ego', scale: entry.sprite.scale.x,
        degradedMarker: !pres.animate,
      };
      probeLabels.push(entry.sprite.userData.vc4);
    }

    if (!active.has('ego')) {
      _egoFootprint.visible = false;
      _egoFootGeo.setDrawRange(0, 0);
      labelGroup.userData.egoDegradedMarker = false;
    }
    // 候选 = 真值 entities 优先 + 感知 perceived 补位（有界抽样后
    // 交 selectLabels 去重/限量/避让）；感知目标同样有标签可读，
    // 与感知框计数口径对得上。
    // 包装项打来源（R4 满载成本）：不再 spread 拷贝全部字段。
    const candidates = [
      ...boundedSample(store.entities, 384)
        .map((e) => (e && typeof e === 'object'
          ? { ent: e, _labelSource: 'gt' } : e)),
      ...boundedSample(store.perceived, 128)
        .map((e) => (e && typeof e === 'object'
          ? { ent: e, _labelSource: 'perceived' } : e)),
    ];
    let npcCount = 0;
    for (const sel of selectLabels(candidates, ego)) {
      const key = `${sel.kind}:${sel.ent.id}`;
      active.add(key);
      npcCount++;
      const entry = _ensureLabel(key, sel.speed, sel.secondary);
      // 标签 z 走路高（R3）：ent.z 缺失时按 roadHeightAt 落路面，
      // 不再默认 0 埋进坡道/高架下。距离补偿守最小可读像素。
      const entZ = sel.z ?? roadHeightAt(store, sel.x, sel.y,
        finiteOrNull(ego && ego.z) ?? undefined);
      const baseScale = sel.tier === 'full'
        ? LABEL_SCALE_FULL : LABEL_SCALE_COMPACT;
      leaderEnds.push(_place(entry, sel.x, sel.y,
        entZ, sel.height, sel.yLift,
        sel.xOffset, sel.yOffset,
        baseScale * sel.scaleFactor, pres));
      if (entry.backing) {
        entry.backing.material.color.setHex(SCENE.labelBacking);
      }
      entry.sprite.userData.vc4 = {
        key, speed: sel.speed, secondary: sel.secondary,
        dist: sel.dist, tier: sel.tier, scale: entry.sprite.scale.x,
      };
      probeLabels.push(entry.sprite.userData.vc4);
    }
    // 探针绑定（R3）：标签计数/明细挂 labelGroup.userData，
    // 截图 probe 经 __vis.scene 遍历核对，不靠数像素猜。
    labelGroup.userData.labelCount = probeLabels.length;
    labelGroup.userData.npcLabelCount = npcCount;
    labelGroup.userData.egoLabel = active.has('ego');
    labelGroup.userData.labels = probeLabels;
    Object.assign(labelGroup.userData, frameBindingOf(store, pres));

    for (const key of Array.from(_labelMap.keys())) {
      if (!active.has(key)) _removeLabel(key);
    }

    const n = Math.min(leaderEnds.length, MAX_LEADERS);
    for (let i = 0; i < n; i++) {
      _leaderPos.set(leaderEnds[i], i * 6);
    }
    _leaderGeo.attributes.position.needsUpdate = true;
    _leaderGeo.setDrawRange(0, n * 2);
    _leaderMat.color.setHex(TINT_BY_STATE[pres.state]);
    _leaderMat.opacity = Math.max(0.5, 0.65 * pres.opacity);
  }

  function clear() {
    _clearAll();
  }

  function dispose() {
    _clearAll();
    labelGroup.remove(_egoFootprint);
    _egoFootGeo.dispose();
    _egoFootMat.dispose();
    labelGroup.remove(_leaders);
    _leaderGeo.dispose();
    _leaderMat.dispose();
    if (_backingTex) _backingTex.dispose();
    scene.remove(labelGroup);
  }

  return { update, clear, dispose };
}
