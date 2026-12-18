/**
 * Lighting.js — 电影感光照系统
 *
 * r160 迁移：
 *   - 构造器不再传 intensity 参数（r155 弃用三参数构造）
 *   - 砍掉纯白 AmbientLight（HDRI 接管环境光）
 *   - 半球光 0.7 → 0.3（只补底色，不洗白）
 *   - 太阳强度 1.2 → 3.0（physically correct，r155+ 单位变化）
 *   - 太阳色暖化（0xfff5e0 → 0xffe4b0）
 *   - 阴影 2048 → 4096（超锐）
 */

import { tierSpec, DEFAULT_PERF_TIER } from './Renderer.js';

/** 太阳光源距 ego 的距离（m）：shadow frustum ±90 的覆盖半径内。 */
export const SUN_SHADOW_RADIUS = 120;

/**
 * 太阳光源位置纯映射（可单测）：ego + 太阳方向 × R。
 * 所有权钉死：SkyEnv 只写 sun.userData.sunDirection（方向真相源），
 * 本函数/updateSunShadow 是 sun.position 与 sun.target 的唯一写者。
 * 旧实现 SkyEnv.tick 在 updateSunShadow 之后又把 sun.position 写回
 * 原点附近绝对坐标，ego 在 x=5000 时光源离车 5km、阴影方向全错。
 * 夜晚太阳在地平线下（dir.y<0）钳到低角度月光方向防阴影翻面。
 * 入参非有限返回 null（调用方保持原位，不写 NaN）。
 */
export function sunPositionForEgo(ego, dir) {
  if (!ego || !dir) return null;
  const tx = ego.x, tz = ego.y;   // three: x=worldX, z=worldY(ENU)
  const ty = Number.isFinite(ego.z) ? ego.z : 0;
  if (!Number.isFinite(tx) || !Number.isFinite(tz)) return null;
  if (!Number.isFinite(dir.x) || !Number.isFinite(dir.y) || !Number.isFinite(dir.z)) return null;
  const dy = Math.max(dir.y, 0.12);
  const len = Math.hypot(dir.x, dy, dir.z);
  if (!(len > 0)) return null;
  const R = SUN_SHADOW_RADIUS;
  return {
    position: [tx + dir.x / len * R, ty + dy / len * R, tz + dir.z / len * R],
    target: [tx, ty, tz],
  };
}

export function createLighting(scene) {
  // 环境光由 SkyEnv.js 管理（含时段切换），此处不重复添加 AmbientLight。
  // 仅保留半球光 + 方向光（太阳），SkyEnv 在构造时接管并调整它们的强度。

  // 半球光：天空蓝 → 地面绿，低强度补底色。
  // HDRI 接管环境光后，半球光只做"地面反弹"的色调暗示。
  const hemi = new THREE.HemisphereLight(0xb0d0ff, 0x6b7a55);
  hemi.intensity = 0.3;
  scene.add(hemi);

  // 方向光：太阳光，暖色斜射，强主光 + 深阴影的电影感。
  // r155+ physically correct：DirectionalLight 强度 ≈ irradiance，
  // 3.0 ≈ 明亮正午阳光（旧 1.2 在新单位下偏暗）。
  const sun = new THREE.DirectionalLight(0xffe4b0);
  sun.intensity = 3.0;
  sun.position.set(50, 80, 30);
  sun.castShadow = true;
  /* 阴影 2048（默认中档）：4096 在 PCFSoft 软阴影过滤下每帧渲 shadow map
   * 很贵，是卡顿来源之一。2048 在 ±90 范围 = 11.4px/m，车边缘仍清晰。
   * 高性能设备可 setPerfTier('high') 恢复 4096。 */
  /* 初始阴影尺寸从档位规格表出（默认档），与 _applyPerfTier 同源 */
  const initialShadow = tierSpec(DEFAULT_PERF_TIER).shadowSize || 2048;
  sun.shadow.mapSize.set(initialShadow, initialShadow);
  sun.shadow.camera.near = 1;
  sun.shadow.camera.far = 220;
  sun.shadow.camera.left = -90;
  sun.shadow.camera.right = 90;
  sun.shadow.camera.top = 90;
  sun.shadow.camera.bottom = -90;
  sun.shadow.bias = -0.0005;
  sun.shadow.normalBias = 0.02;
  scene.add(sun);
  scene.add(sun.target);

  return { hemi, sun };
}

/** 让太阳阴影相机跟随 ego，使小 frustum 始终罩住主车。
 * 每帧调用（开销极小，无论阴影开关——方向光方向同样由 position
 * 决定，关阴影时也不能让光向停在旧位置）。ego/方向非有限不动。 */
export function updateSunShadow(lights, ego) {
  if (!lights || !lights.sun || !ego) return false;
  const sun = lights.sun;
  const dir = (sun.userData && sun.userData.sunDirection) || { x: 50, y: 80, z: 30 };
  const placed = sunPositionForEgo(ego, dir);
  if (!placed) return false;
  sun.position.set(placed.position[0], placed.position[1], placed.position[2]);
  sun.target.position.set(placed.target[0], placed.target[1], placed.target[2]);
  sun.target.updateMatrixWorld();
  sun.shadow.camera.updateProjectionMatrix();
  return true;
}

/** 切换白天/夜间光照 */
/* 注意：时段光照的单一真相源是 SkyEnv（setTimeOfDay/setWeather 平滑过渡），
 * 本函数仅为无 SkyEnv 的独立场景保留，vis/main.js 不调用它，避免两处改光。 */
export function setNightMode(lights, isNight) {
  if (!lights) return;
  lights.hemi.intensity = isNight ? 0.1 : 0.3;
  lights.sun.intensity = isNight ? 0.3 : 3.0;
  lights.sun.color.setHex(isNight ? 0x8090b0 : 0xffe4b0);
}