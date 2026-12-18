/**
 * LabelView.js — 实体标签（头顶 速度 + ai_state/类别·置信度）
 *
 * V-C4 口径（判读在 PerceptionState.js 单处）：
 * - 限量分级：最多 12 张 NPC 标签，60m 外不挂；近处/弱势者全量档
 *   （速度+次级信息），远处紧凑档只给速度；拥挤时抬高错开或丢弃
 *   低优先级，不糊团。
 * - 只说真实字段：速度缺失不编造（纹理 '?' 明示未知且仅在有
 *   ai_state/置信度可说时才挂）；置信度只认 [0,1]，无则不显示。
 * - 新鲜度一致降级：stale/disconnected/unknown 时标签去饱和转灰、
 *   降透明度，与感知框/轨迹同口径，不单独报喜。
 * - 纹理生命周期：noCache 纹理归本视图所有，换纹理/删标签都
 *   dispose（旧实现换纹理不释放、且 dispose 的是共享缓存纹理）。
 */

import { worldToThree } from '../math/Coord.js';
import { makeLabelTexture } from '../utils/CanvasTextureFactory.js';
import { SCENE } from '../theme/tokens.js';
import {
  presentationOf, selectLabels, finiteOr, dimensionOr,
} from './PerceptionState.js';

const LABEL_SCALE_FULL = 2.0;
const LABEL_SCALE_COMPACT = 1.55;
const CANVAS_W = 256;
const CANVAS_H = 64;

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

export function createLabelView(scene) {
  const labelGroup = new THREE.Group();
  labelGroup.name = 'labelGroup';
  scene.add(labelGroup);

  /** key(type:id | 'ego') → { sprite, textKey } */
  const _labelMap = new Map();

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
      entry = { sprite, textKey };
      _labelMap.set(key, entry);
    } else if (entry.textKey !== textKey) {
      const old = entry.sprite.material.map;
      entry.sprite.material.map = makeLabelTexture(speedKey, secondary,
        { width: CANVAS_W, height: CANVAS_H, noCache: true });
      entry.sprite.material.needsUpdate = true;
      if (old) old.dispose();
      entry.textKey = textKey;
    }
    return entry.sprite;
  }

  function _removeLabel(key) {
    const entry = _labelMap.get(key);
    if (!entry) return;
    labelGroup.remove(entry.sprite);
    if (entry.sprite.material.map) entry.sprite.material.map.dispose();
    entry.sprite.material.dispose();
    _labelMap.delete(key);
  }

  function _place(sprite, ent, yLift, scale, pres) {
    const [tx, ty, tz] = worldToThree(
      finiteOr(ent.x, 0), finiteOr(ent.y, 0), finiteOr(ent.z, 0));
    // 挂在实体真实高度上方（行人低、卡车高），缺失时回退 1.5m 车高。
    const h = dimensionOr(ent.height, 1.5, 6);
    sprite.position.set(tx, ty + h + 1.05 + yLift, tz);
    sprite.scale.set(scale, scale * (CANVAS_H / CANVAS_W), 1);
    sprite.material.color.setHex(TINT_BY_STATE[pres.state]);
    sprite.material.opacity = 0.55 + 0.45 * pres.opacity;
  }

  function update(store) {
    // 无 DOM 宿主（单测/SSR）没有 canvas 纹理，诚实跳过不崩。
    if (typeof document === 'undefined') return;
    if (!store || store.showLabels === false) {
      for (const key of Array.from(_labelMap.keys())) _removeLabel(key);
      return;
    }
    const pres = presentationOf(store);
    const active = new Set();

    if (store.ego && finiteOr(store.ego.x, null) !== null
        && finiteOr(store.ego.y, null) !== null) {
      active.add('ego');
      const egoSpeed = typeof store.ego.speed === 'number' && Number.isFinite(store.ego.speed)
        ? store.ego.speed : null;
      const sprite = _ensureLabel('ego', egoSpeed, 'ego');
      _place(sprite, store.ego, 0, LABEL_SCALE_FULL, pres);
    }

    for (const sel of selectLabels(store.entities, store.ego)) {
      const key = `${String(sel.ent.type).toLowerCase()}:${sel.ent.id}`;
      active.add(key);
      const sprite = _ensureLabel(key, sel.speed, sel.secondary);
      _place(sprite, sel.ent, sel.yLift,
        sel.tier === 'full' ? LABEL_SCALE_FULL : LABEL_SCALE_COMPACT, pres);
    }

    for (const key of Array.from(_labelMap.keys())) {
      if (!active.has(key)) _removeLabel(key);
    }
  }

  function clear() {
    for (const key of Array.from(_labelMap.keys())) _removeLabel(key);
  }

  function dispose() {
    clear();
    scene.remove(labelGroup);
  }

  return { update, clear, dispose };
}
