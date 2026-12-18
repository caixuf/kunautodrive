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
  sun.shadow.mapSize.set(2048, 2048);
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
 *  每帧调用（开销极小）。ego 缺省时不动。 */
export function updateSunShadow(lights, ego) {
  if (!lights || !ego) return;
  const sun = lights.sun;
  const tx = ego.x, tz = ego.y;   // three: x=worldX, z=worldY
  const ty = Number.isFinite(ego.z) ? ego.z : 0;
  sun.target.position.set(tx, ty, tz);
  /* 方向归 SkyEnv 所有（时段决定太阳方位，写入 sun.userData.sunDirection）。
   * 旧实现每帧把太阳钉回固定偏移 (50,80,30)：拂晓/黄昏/夜晚的阴影方向
   * 与天空太阳盘完全对不上，时段切换只改颜色不改光向。这里沿真实
   * 太阳方向把光源放到 ego 上方 120m，shadow frustum 仍罩住主车；
   * 夜晚太阳在地平线下时方向 y 为负，钳到低角度月光方向避免阴影翻面。 */
  const dir = sun.userData && sun.userData.sunDirection;
  if (dir && Number.isFinite(dir.x)) {
    const dy = Math.max(dir.y, 0.12);
    const len = Math.hypot(dir.x, dy, dir.z) || 1;
    const R = 120;
    sun.position.set(tx + dir.x / len * R, ty + dy / len * R, tz + dir.z / len * R);
  } else {
    sun.position.set(tx + 50, ty + 80, tz + 30);
  }
  sun.target.updateMatrixWorld();
  sun.shadow.camera.updateProjectionMatrix();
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