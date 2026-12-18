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
 * - 归属可读：每张标签有引导线连到实体顶部锚点，ego 标签横移
 *   错开并以引导线归属自车，不与 NPC 标签在投影上混成一团。
 * - 新鲜度一致降级：stale/disconnected/unknown 时标签去饱和转灰，
 *   但透明度有下限 + 底板加深，小窗下仍可读（降级不等于看不见）；
 *   与感知框/轨迹同口径，不单独报喜。
 * - 纹理生命周期：noCache 纹理归本视图所有，换纹理/删标签都
 *   dispose（旧实现换纹理不释放、且 dispose 的是共享缓存纹理）。
 */

import { worldToThree, forwardENU } from '../math/Coord.js';
import { makeLabelTexture } from '../utils/CanvasTextureFactory.js';
import { SCENE } from '../theme/tokens.js';
import {
  presentationOf, selectLabels, finiteOrNull, dimensionOr,
  boundedSample, clampLabelSpeed, MAX_LABELS,
} from './PerceptionState.js';

const LABEL_SCALE_FULL = 2.6;
const LABEL_SCALE_COMPACT = 2.1;
const CANVAS_W = 256;
const CANVAS_H = 64;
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
  live: 0.34, demo: 0.42, unknown: 0.55, stale: 0.64, disconnected: 0.70,
};

function _createLabelSprite(texture) {
  const material = new THREE.SpriteMaterial({
    map: texture,
    transparent: true,
    depthTest: false,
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
    color: 0xffffff, transparent: true, opacity: 0.45,
    depthTest: false, depthWrite: false,
  });
  const _leaders = new THREE.LineSegments(_leaderGeo, _leaderMat);
  _leaders.renderOrder = 29;
  _leaders.frustumCulled = false;
  labelGroup.add(_leaders);

  function _ensureLabel(key, speed, secondary) {
    // 速度量化到 0.5 m/s 再换纹理，避免每帧重建 canvas。
    const speedKey = speed === null ? null : Math.round(speed * 2) / 2;
    const textKey = `${speedKey}|${secondary}`;
    let entry = _labelMap.get(key);
    if (!entry) {
      const tex = makeLabelTexture(speedKey, secondary,
        { width: CANVAS_W, height: CANVAS_H, noCache: true });
      const sprite = _createLabelSprite(tex);
      labelGroup.add(sprite);
      let backing = null;
      if (_backingTex) {
        backing = new THREE.Sprite(new THREE.SpriteMaterial({
          map: _backingTex, transparent: true, opacity: BACKING_OPACITY.live,
          depthTest: false, depthWrite: false, sizeAttenuation: true,
        }));
        backing.renderOrder = 29;
        labelGroup.add(backing);
      }
      entry = { sprite, backing, textKey };
      _labelMap.set(key, entry);
    } else if (entry.textKey !== textKey) {
      const old = entry.sprite.material.map;
      entry.sprite.material.map = makeLabelTexture(speedKey, secondary,
        { width: CANVAS_W, height: CANVAS_H, noCache: true });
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
  }

  // 小窗放大一档：900px 级窗口下标签像素数先天不足，世界尺度补偿。
  function _viewportScale() {
    if (typeof document !== 'undefined' && document.documentElement
        && typeof document.documentElement.clientWidth === 'number'
        && document.documentElement.clientWidth > 0
        && document.documentElement.clientWidth < 1100) {
      return 1.18;
    }
    return 1;
  }

  /**
   * 放置标签并记录引导线。x/y/z/height 必须是清洗后值（调用方保证），
   * offset 为世界 ENU 横移（拥挤错开 / ego 归属错开）。
   * 返回引导线端点 [labelX,labelY,labelZ, anchorX,anchorY,anchorZ]。
   */
  function _place(entry, x, y, z, height, yLift, xOffset, yOffset, scale, pres) {
    const [tx, ty, tz] = worldToThree(x + xOffset, y + yOffset, z);
    const [ax, ay, az] = worldToThree(x, y, z);
    // 挂在实体真实高度上方（行人低、卡车高），缺失时回退 1.5m 车高。
    const h = dimensionOr(height, 1.5, 6);
    const labelY = ty + h + 1.05 + yLift;
    const s = scale * _viewportScale();
    entry.sprite.position.set(tx, labelY, tz);
    entry.sprite.scale.set(s, s * (CANVAS_H / CANVAS_W), 1);
    entry.sprite.material.color.setHex(TINT_BY_STATE[pres.state]);
    entry.sprite.material.opacity = Math.max(
      LABEL_OPACITY_FLOOR, 0.55 + 0.45 * pres.opacity);
    if (entry.backing) {
      entry.backing.position.set(tx, labelY, tz);
      // 底板只衬文字区（纹理内文字约占中部 60% 宽），不做大 billboard。
      entry.backing.scale.set(s * 0.68, s * (CANVAS_H / CANVAS_W) * 0.92, 1);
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

    const ego = store.ego;
    const egoX = ego ? finiteOrNull(ego.x) : null;
    const egoY = ego ? finiteOrNull(ego.y) : null;
    if (egoX !== null && egoY !== null) {
      active.add('ego');
      const egoSpeed = clampLabelSpeed(ego.speed);
      const entry = _ensureLabel('ego', egoSpeed, 'ego');
      // ego 标签沿自车右侧横移 + 抬高，与 NPC 标签错开投影位置，
      // 引导线连回车顶锚点归属自车（不靠猜哪个标签是 ego）。
      const heading = finiteOrNull(ego.heading);
      let offX = 1.25;
      let offY = 0;
      if (heading !== null) {
        const [fx, fy] = forwardENU(heading);
        offX = fy * 1.25;   // 右侧法向（ENU）
        offY = -fx * 1.25;
      }
      leaderEnds.push(_place(entry, egoX, egoY,
        finiteOrNull(ego.z) ?? 0, ego.height, 0.3, offX, offY,
        LABEL_SCALE_COMPACT, pres));
    }

    // 候选 = 真值 entities 优先 + 感知 perceived 补位（有界抽样后
    // 交 selectLabels 去重/限量/避让）；感知目标同样有标签可读，
    // 与感知框计数口径对得上。
    const candidates = [
      ...boundedSample(store.entities, 384),
      ...boundedSample(store.perceived, 128),
    ];
    for (const sel of selectLabels(candidates, ego)) {
      const key = `${String(sel.ent.type).toLowerCase()}:${sel.ent.id}`;
      active.add(key);
      const entry = _ensureLabel(key, sel.speed, sel.secondary);
      leaderEnds.push(_place(entry, sel.x, sel.y,
        finiteOrNull(sel.ent.z) ?? 0, sel.ent.height, sel.yLift,
        sel.xOffset, sel.yOffset,
        sel.tier === 'full' ? LABEL_SCALE_FULL : LABEL_SCALE_COMPACT, pres));
    }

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
    labelGroup.remove(_leaders);
    _leaderGeo.dispose();
    _leaderMat.dispose();
    if (_backingTex) _backingTex.dispose();
    scene.remove(labelGroup);
  }

  return { update, clear, dispose };
}
