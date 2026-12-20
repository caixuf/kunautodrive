/**
 * AssetFactory.js — 几何体/材质工厂，实例化缓存
 * 所有 View 共享，避免重复创建相同几何体。
 */

const _geoCache = new Map();
const _matCache = new Map();

/* 所有权契约（R2 逐 view 对账）：工厂缓存的几何/材质为共享资产，打
 * userData.sharedAsset 标记；各 view 的 clear() 只释放自有资产，共享的
 * 由工厂常驻，释放了会毒化其他 view 的重建。 */
export function tagSharedAsset(asset) {
  asset.userData = { ...(asset.userData || {}), sharedAsset: true };
  return asset;
}
const _tagShared = tagSharedAsset;

export function isSharedAsset(asset) {
  return !!(asset && asset.userData && asset.userData.sharedAsset);
}

/**
 * 释放 root 子树里自有的几何/材质与全部 InstancedMesh 实例缓冲。
 * 共享资产（工厂缓存/单例材质）跳过；同一资产多 mesh 共用只 dispose 一次。
 * 纹理不在此释放（CanvasTextureFactory/ProceduralMaterials 缓存常驻，
 * material.dispose() 本身也不释放 map）。
 */
export function disposeOwned(root) {
  if (!root || typeof root.traverse !== 'function') return;
  const geos = new Set();
  const mats = new Set();
  root.traverse((node) => {
    if (node.isInstancedMesh && node.dispose) node.dispose();
    if (node.geometry && !isSharedAsset(node.geometry)) geos.add(node.geometry);
    const list = Array.isArray(node.material) ? node.material : [node.material];
    for (const m of list) if (m && !isSharedAsset(m)) mats.add(m);
  });
  for (const g of geos) g.dispose();
  for (const m of mats) m.dispose();
}

/* 几何工厂值域（R4）：尺寸须有限正数（圆柱半径允许 0=锥尖，但两端
 * 不可同 0）、分段数须 3..128 整数。旧版负数/NaN/0 静默进缓存键
 * 生成退化几何，画面上是消失的 mesh，排查无从下手。 */
function _checkDim(name, v, { allowZero = false } = {}) {
  if (!Number.isFinite(v)) {
    throw new TypeError(`AssetFactory ${name} 需要有限数，收到 ${String(v)}`);
  }
  if (v < 0 || (v === 0 && !allowZero) || v > 10000) {
    throw new RangeError(`AssetFactory ${name} 须 ${allowZero ? '[0,10000]' : '(0,10000]'}，收到 ${v}`);
  }
}

export function getBox(w, h, d) {
  _checkDim('getBox w', w); _checkDim('getBox h', h); _checkDim('getBox d', d);
  const key = `box_${w}_${h}_${d}`;
  if (!_geoCache.has(key)) _geoCache.set(key, _tagShared(new THREE.BoxGeometry(w, h, d)));
  return _geoCache.get(key);
}

export function getCylinder(rTop, rBot, h, seg = 8) {
  _checkDim('getCylinder rTop', rTop, { allowZero: true });
  _checkDim('getCylinder rBot', rBot, { allowZero: true });
  _checkDim('getCylinder h', h);
  if (rTop === 0 && rBot === 0) {
    throw new RangeError('getCylinder rTop/rBot 不可同为 0');
  }
  if (!Number.isInteger(seg) || seg < 3 || seg > 128) {
    throw new RangeError(`getCylinder seg 须 3..128 整数，收到 ${String(seg)}`);
  }
  const key = `cyl_${rTop}_${rBot}_${h}_${seg}`;
  if (!_geoCache.has(key)) _geoCache.set(key, _tagShared(new THREE.CylinderGeometry(rTop, rBot, h, seg)));
  return _geoCache.get(key);
}

export function getPlane(w, h) {
  _checkDim('getPlane w', w); _checkDim('getPlane h', h);
  const key = `plane_${w}_${h}`;
  if (!_geoCache.has(key)) _geoCache.set(key, _tagShared(new THREE.PlaneGeometry(w, h)));
  return _geoCache.get(key);
}

export function getStdMaterial(color, roughness = 0.7, metalness = 0.0) {
  /* 位置参数契约：传对象（如 {roughness, metalness}）曾静默失效整批材质
   * 参数（WorldProps 9 处），非有限数直接抛错，不再静默吞。 */
  if (!Number.isFinite(roughness) || !Number.isFinite(metalness)) {
    throw new TypeError(
      `getStdMaterial(color, roughness, metalness) 需要有限数，收到 roughness=${String(roughness)} metalness=${String(metalness)}`);
  }
  // R3 值域收口：color 须 24 位整数、roughness/metalness 须 [0,1]，
  // 越界曾静默进缓存键生成怪材质（如 roughness=45 把百分比当小数）。
  if (!Number.isInteger(color) || color < 0 || color > 0xffffff) {
    throw new RangeError(`getStdMaterial color 须 0..0xffffff 整数，收到 ${String(color)}`);
  }
  if (roughness < 0 || roughness > 1 || metalness < 0 || metalness > 1) {
    throw new RangeError(
      `getStdMaterial roughness/metalness 须 [0,1]，收到 roughness=${roughness} metalness=${metalness}`);
  }
  const key = `mat_${color}_${roughness}_${metalness}`;
  if (!_matCache.has(key)) {
    _matCache.set(key, _tagShared(new THREE.MeshStandardMaterial({ color, roughness, metalness })));
  }
  return _matCache.get(key);
}

/** 发光材质（车灯用，缓存版）。
 *  警告：缓存返回同一实例，多对象共享会导致状态串扰。
 *  需要独立状态的（如车灯每帧切换 emissiveIntensity）用 createEmissiveMaterial。 */
export function getEmissiveMaterial(color, intensity = 1) {
  const key = `emi_${color}_${intensity}`;
  if (!_matCache.has(key)) {
    _matCache.set(key, _tagShared(new THREE.MeshStandardMaterial({
      color: 0x000000, emissive: color, emissiveIntensity: intensity, roughness: 0.4
    })));
  }
  return _matCache.get(key);
}

/** 创建独立发光材质（不缓存，每辆车/每个灯独立实例，可自由改 emissiveIntensity） */
export function createEmissiveMaterial(color, intensity = 1) {
  return new THREE.MeshStandardMaterial({
    color: 0x000000, emissive: color, emissiveIntensity: intensity, roughness: 0.4
  });
}

/** 清空缓存（场景重建时调） */
export function clearCache() {
  _geoCache.clear();
  _matCache.clear();
}
