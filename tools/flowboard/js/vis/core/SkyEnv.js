/**
 * SkyEnv.js — 天空穹顶 + 环境光照 + 电影级全天候天气系统
 *
 * 核心升级：
 *   1. 连续时段系统（拂晓/清晨/正午/午后/黄昏/夜晚），动态太阳与月相天体位置、日晕/月晕与色温
 *   2. 程序化双层流动动态云层（FBM 噪声 + 风向演化 + 黄昏金边/紫霞镶边）
 *   3. 真实夜空明月与繁星闪烁系统（Twinkling Starfield）
 *   4. 倾斜雨丝（Rain Streaks）+ 地面同心圆雨滴涟漪水花（Ground Splash Ripples）
 *   5. 鹅毛大雪（Swirling Snowflakes）与风向扰动
 *   6. 动态雷暴闪电系统（Thunderstorm Electric Lightning Flash）
 *   7. 8 大天气预设：晴朗(clear)、多云(cloudy)、阴天(overcast)、中雨(rain)、雷暴(storm)、雪景(snow)、浓雾(fog)、沙尘(sandstorm)
 *
 * 性能保障：天空穹顶全部在单个 GLSL Fragment Shader 中完成，零额外 Draw Call，满帧 100+ FPS。
 */

const TAU = Math.PI * 2;
const SKY_RADIUS = 1500;
const FOG_EXTINCTION_AT_VISIBILITY = Math.sqrt(-Math.log(0.05));

// ═══════════════════════════════════════════════════════════
// 时段参数表
// ═══════════════════════════════════════════════════════════
// 正午/白天雾密度 0.0011（2026-12-22 高架观感）：FogExp2 下 500m
// 透过率约 0.74、1000m 约 0.30，主线两端在远景里自然溶入天际
// （无限延伸感），不再硬切出断头；旧 0.0007 在 1000m 仍有 0.61。

const TIME_SLOTS = {
  dawn:      { angle: 0.04,  label: 'dawn',     skyTop: 0x2b3a4a, skyBot: 0xeb6b56, horizonColor: 0xffb703, sunColor: 0xffaa33, moonColor: 0xdde8f0, sunIntensity: 1.4,  fogDensity: 0.0030, ambIntensity: 0.60, nightFactor: 0.0 },
  morning:   { angle: 0.14,  label: 'morning',  skyTop: 0x3a86ff, skyBot: 0x8ecae6, horizonColor: 0xd0f0fd, sunColor: 0xfffaed, moonColor: 0xdde8f0, sunIntensity: 2.0,  fogDensity: 0.0014, ambIntensity: 0.75, nightFactor: 0.0 },
  noon:      { angle: 0.25,  label: 'noon',     skyTop: 0x1d4ed8, skyBot: 0x60a5fa, horizonColor: 0xbfdbfe, sunColor: 0xffffff, moonColor: 0xdde8f0, sunIntensity: 2.2,  fogDensity: 0.0011, ambIntensity: 0.85, nightFactor: 0.0 },
  day:       { angle: 0.25,  label: 'day',      skyTop: 0x1d4ed8, skyBot: 0x60a5fa, horizonColor: 0xbfdbfe, sunColor: 0xffffff, moonColor: 0xdde8f0, sunIntensity: 2.2,  fogDensity: 0.0011, ambIntensity: 0.85, nightFactor: 0.0 },
  afternoon: { angle: 0.36,  label: 'afternoon',skyTop: 0x2563eb, skyBot: 0x93c5fd, horizonColor: 0xffedd5, sunColor: 0xfff5db, moonColor: 0xdde8f0, sunIntensity: 2.0,  fogDensity: 0.0016, ambIntensity: 0.75, nightFactor: 0.0 },
  dusk:      { angle: 0.46,  label: 'dusk',     skyTop: 0x311042, skyBot: 0x9d174d, horizonColor: 0xf43f5e, sunColor: 0xff5400, moonColor: 0xdde8f0, sunIntensity: 1.2,  fogDensity: 0.0035, ambIntensity: 0.50, nightFactor: 0.15 },
  night:     { angle: 0.72,  label: 'night',    skyTop: 0x050814, skyBot: 0x0f172a, horizonColor: 0x1e293b, sunColor: 0x1e293b, moonColor: 0xe0e7ff, sunIntensity: 0.15, fogDensity: 0.0055, ambIntensity: 0.14, nightFactor: 1.0 },
};

// ═══════════════════════════════════════════════════════════
// 天气模式表
// ═══════════════════════════════════════════════════════════

const WEATHER_MODES = {
  clear:     { rainRate: 0,     snowRate: 0,    cloudDensity: 0.15, cloudDarkness: 0.0,  skyTint: 0xffffff, fogDensityMul: 1.0,  sunIntensityMul: 1.0,  label: '晴朗' },
  cloudy:    { rainRate: 0,     snowRate: 0,    cloudDensity: 0.50, cloudDarkness: 0.2,  skyTint: 0xdde5ee, fogDensityMul: 1.3,  sunIntensityMul: 0.85, label: '多云' },
  overcast:  { rainRate: 0,     snowRate: 0,    cloudDensity: 0.85, cloudDarkness: 0.55, skyTint: 0x99a2aa, fogDensityMul: 2.2,  sunIntensityMul: 0.45, label: '阴天' },
  rain:      { rainRate: 6000,  snowRate: 0,    cloudDensity: 0.90, cloudDarkness: 0.70, skyTint: 0x778899, fogDensityMul: 3.0,  sunIntensityMul: 0.35, label: '中雨' },
  storm:     { rainRate: 10000, snowRate: 0,    cloudDensity: 0.98, cloudDarkness: 0.92, skyTint: 0x4a5568, fogDensityMul: 4.5,  sunIntensityMul: 0.20, label: '雷暴大雨' },
  snow:      { rainRate: 0,     snowRate: 3500, cloudDensity: 0.75, cloudDarkness: 0.30, skyTint: 0xddeeff, fogDensityMul: 2.5,  sunIntensityMul: 0.50, label: '雪景' },
  fog:       { rainRate: 0,     snowRate: 0,    cloudDensity: 0.60, cloudDarkness: 0.20, skyTint: 0xc8d0d2, fogDensityMul: 12.0, sunIntensityMul: 0.25, label: '浓雾' },
  sandstorm: { rainRate: 0,     snowRate: 0,    cloudDensity: 0.70, cloudDarkness: 0.60, skyTint: 0xd4a373, fogDensityMul: 6.0,  sunIntensityMul: 0.25, label: '沙尘' },
};

// ═══════════════════════════════════════════════════════════
// 环境参数纯映射（时段 × 天气 × 能见度 → 光照/雾/降水参数）
// 单一真相源：createSkyEnv 只消费这份结果做平滑过渡，状态读数也出自
// 同一份，杜绝「下拉选了浓雾、画面还是晴空」的标签与实际不一致。
// ═══════════════════════════════════════════════════════════

export const TIME_OF_DAY_KEYS = Object.freeze(Object.keys(TIME_SLOTS));
export const WEATHER_KEYS = Object.freeze(Object.keys(WEATHER_MODES));

function _lerpHex(a, b, t) {
  const ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
  const br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
  const r = Math.round(ar + (br - ar) * t);
  const g = Math.round(ag + (bg - ag) * t);
  const bl = Math.round(ab + (bb - ab) * t);
  return (r << 16) | (g << 8) | bl;
}

/**
 * @param {string} timeOfDay  dawn/morning/noon/day/afternoon/dusk/night
 * @param {string} weather    clear/cloudy/overcast/rain/storm/snow/fog/sandstorm
 * @param {number} [visibilityM] 后端能见度（米）；缺省用时段雾密度
 * 非法时段/天气回退 noon/clear，但 requested* 保留原值供读数对账。
 *
 * 雾密度口径：有能见度时以能见度为基（密度=1.73/能见度），天气倍率
 * 再乘上去 —— 旧实现只要 visibility 在场就完全忽略天气倍率，而
 * main.js 恒传默认 20000m，于是选「浓雾/雷暴」雾效纹丝不动。
 * 密度封顶 1.73/30（等效能见度下限 30m），防后端低能见度与天气
 * 倍率双重叠加把画面糊成纯色。
 */
/**
 * 夜晚压暗纯映射：nightFactor 0→1 时环境贴图强度 1→0.12。
 * scene.environment 是白天烘的 PMREM，不随夜晚压暗的话地面/树冠
 * 等 PBR 材质夜里仍吃满白天环境光——天空黑了地面还亮的真因。
 */
/**
 * envIntensity 是否需要真正写入：死区 0.02 只省材质遍历，
 * 但过渡收尾（settled）必须强制对齐——旧实现收尾差 <0.02
 * 永久不写，读数报目标值、实际停在旧值（白天回不到 1、
 * 夜里停在 0.13），读数与画面对不上。
 */
export function envIntensityNeedsApply(applied, value, force = false) {
  if (force) return true;
  if (applied === null || applied === undefined) return true;
  return Math.abs(value - applied) >= 0.02;
}

export function nightDimming(nightFactor) {
  const nf = Number.isFinite(nightFactor)
    ? Math.max(0, Math.min(1, nightFactor)) : 0;
  return { nightFactor: nf, envIntensity: 1 - 0.88 * nf };
}

export function resolveEnvironmentParams(timeOfDay, weather, visibilityM) {
  /* hasOwn 守卫：'constructor' 等原型链键不是时段/天气，旧实现取到
   * Object 构造器后 angle=undefined，NaN 沿过渡状态机毒化全部光照。 */
  const appliedTime = (typeof timeOfDay === 'string' && Object.hasOwn(TIME_SLOTS, timeOfDay))
    ? timeOfDay : 'noon';
  const appliedWeather = (typeof weather === 'string' && Object.hasOwn(WEATHER_MODES, weather))
    ? weather : 'clear';
  const t = TIME_SLOTS[appliedTime];
  const w = WEATHER_MODES[appliedWeather];
  const vis = Number.isFinite(visibilityM) && visibilityM > 0 ? visibilityM : null;
  const fogCap = FOG_EXTINCTION_AT_VISIBILITY / 30;
  const fogDensity = vis !== null
    ? Math.min(fogCap, (FOG_EXTINCTION_AT_VISIBILITY / vis) * w.fogDensityMul)
    : t.fogDensity * w.fogDensityMul;
  return {
    requestedTime: timeOfDay, requestedWeather: weather,
    timeOfDay: appliedTime, weather: appliedWeather,
    visibilityM: vis,
    angle: t.angle,
    skyTop: _lerpHex(t.skyTop, w.skyTint, 0.45),
    skyBot: _lerpHex(t.skyBot, w.skyTint, 0.45),
    horizonColor: _lerpHex(t.horizonColor || t.skyBot, w.skyTint, 0.35),
    sunColor: t.sunColor,
    moonColor: t.moonColor || 0xe0e7ff,
    sunIntensity: t.sunIntensity * w.sunIntensityMul,
    ambientIntensity: t.ambIntensity * w.sunIntensityMul,
    hemiIntensity: t.ambIntensity * 0.45 * w.sunIntensityMul,
    fogDensity,
    cloudDensity: w.cloudDensity,
    cloudDarkness: w.cloudDarkness,
    nightFactor: t.nightFactor || 0,
    envIntensity: nightDimming(t.nightFactor || 0).envIntensity,
    rainRate: w.rainRate,
    snowRate: w.snowRate,
  };
}

// ═══════════════════════════════════════════════════════════
// Sky dome shader (电影级大气散射 + 日月天体 + 2层流云 + 繁星 + 闪电)
// ═══════════════════════════════════════════════════════════

const SKY_VERT = `
varying vec3 vDirection;
void main() {
  vDirection = position;
  gl_Position = projectionMatrix * modelViewMatrix * vec4(position, 1.0);
}`;

const SKY_FRAG = `
uniform vec3 uTopColor;
uniform vec3 uBotColor;
uniform vec3 uHorizonColor;
uniform vec3 uSunDirection;
uniform vec3 uSunColor;
uniform vec3 uMoonDirection;
uniform vec3 uMoonColor;
uniform float uCloudDensity;
uniform float uCloudDarkness;
uniform float uNightFactor;
uniform float uLightningFlash;
uniform float uFogFactor;
uniform vec3 uFogColor;
uniform float uTime;
uniform float uOffset;
uniform float uExponent;

varying vec3 vDirection;

// Fast 2D procedural noise for volumetric clouds
float hash(vec2 p) {
  return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123);
}

float noise(vec2 p) {
  vec2 i = floor(p);
  vec2 f = fract(p);
  vec2 u = f * f * (3.0 - 2.0 * f);
  return mix(mix(hash(i + vec2(0.0, 0.0)), hash(i + vec2(1.0, 0.0)), u.x),
             mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0, 1.0)), u.x), u.y);
}

float fbm(vec2 p) {
  float v = 0.0;
  float a = 0.5;
  mat2 rot = mat2(0.8, -0.6, 0.6, 0.8);
  for (int i = 0; i < 4; ++i) {
    v += a * noise(p);
    p = rot * p * 2.02 + vec2(11.3);
    a *= 0.5;
  }
  return v;
}

void main() {
  vec3 dir = normalize(vDirection);
  float h = dir.y;

  // 1. 大气背景与地平线渐变
  float t = max(pow(max(h + uOffset, 0.0), uExponent), 0.0);
  vec3 baseSky = mix(uBotColor, uTopColor, min(t, 1.0));
  float horizonBand = 1.0 - smoothstep(0.0, 0.28, abs(h));
  vec3 sky = mix(baseSky, uHorizonColor, horizonBand * 0.72);

  // 2. 真实太阳天体与光晕 (Sun disc, corona & glare)
  float sunCos = dot(dir, normalize(uSunDirection));
  float sunDisc = smoothstep(0.9993, 0.9998, sunCos);
  float sunCorona = pow(max(0.0, sunCos), 96.0) * 0.7 + pow(max(0.0, sunCos), 12.0) * 0.3;
  vec3 sunGlow = uSunColor * (sunDisc * 3.8 + sunCorona * max(0.0, 1.0 - uCloudDensity * 0.75)) * (1.0 - uNightFactor);

  // 3. 真实夜空明月与月晕 (Moon disc, halo & moonlight)
  float moonCos = dot(dir, normalize(uMoonDirection));
  float moonDisc = smoothstep(0.9988, 0.9996, moonCos);
  float moonHalo = pow(max(0.0, moonCos), 48.0) * 0.35 + pow(max(0.0, moonCos), 8.0) * 0.12;
  vec3 moonGlow = uMoonColor * (moonDisc * 2.2 + moonHalo) * uNightFactor * (1.0 - uFogFactor * 0.92);

  // 4. 夜空繁星与闪烁 (Twinkling starfield)
  if (uNightFactor > 0.05 && h > 0.02) {
    vec2 starUV = dir.xz / (h + 0.1) * 260.0;
    float starSeed = hash(floor(starUV));
    if (starSeed > 0.988) {
      float twinkle = sin(uTime * 2.8 + starSeed * 100.0) * 0.45 + 0.55;
      float starBright = (starSeed - 0.988) / 0.012 * twinkle;
      // 雾天关星空（R6）：浓雾里星星照亮=雾不可感知的主因；
      // uFogFactor=1 时星空全关，晴夜保持繁星，AB 一眼可分。
      sky += vec3(0.9, 0.95, 1.0) * starBright * smoothstep(0.02, 0.2, h) * uNightFactor * (1.0 - uCloudDensity) * (1.0 - uFogFactor);
    }
  }

  // 5. 程序化双层流动动态云层 (2-Layer Volumetric Clouds)
  if (h > 0.01 && uCloudDensity > 0.02) {
    vec2 cloudCoord = (dir.xz / (h + 0.18)) * 0.45;
    vec2 wind1 = vec2(uTime * 0.012, uTime * 0.007);
    vec2 wind2 = vec2(uTime * -0.006, uTime * 0.010);
    float c1 = fbm(cloudCoord + wind1);
    float c2 = fbm(cloudCoord * 2.2 + wind2);
    float cloudNoise = c1 * 0.65 + c2 * 0.35;
    float threshold = 1.0 - uCloudDensity * 0.75;
    float cloudMask = smoothstep(threshold, threshold + 0.35, cloudNoise);

    // 云朵受光与边缘晚霞着色 (Cloud shading + Sunset rim lighting)
    vec3 cloudLit = mix(vec3(0.96, 0.97, 1.0), uSunColor * 1.2, max(0.0, sunCos) * 0.4);
    vec3 cloudDark = mix(vec3(0.35, 0.38, 0.44), vec3(0.12, 0.13, 0.16), uCloudDarkness);
    vec3 cloudCol = mix(cloudLit, cloudDark, uCloudDarkness);

    // 黄昏晚霞给云彩镶上金边/红边
    float sunsetRim = pow(max(0.0, 1.0 - abs(sunCos - 0.2)), 4.0) * (1.0 - uNightFactor) * 0.6;
    cloudCol = mix(cloudCol, uHorizonColor * 1.5, sunsetRim);

    sky = mix(sky, cloudCol, cloudMask * smoothstep(0.01, 0.15, h));
  }

  // 6. 闪电电光爆发 (Lightning electric flash)
  if (uLightningFlash > 0.01) {
    vec3 flashColor = vec3(0.85, 0.92, 1.0) * uLightningFlash * 3.2;
    sky = mix(sky, flashColor, 0.65) + flashColor * 0.35;
  }

  sky += sunGlow * (1.0 - uFogFactor * 0.85) + moonGlow;
  // 雾色收敛（R6 远景降对比）：天空整体向雾色混合，地平线/
  // 天顶差消失，远景建筑树木被 scene.fog 同色吞没。
  sky = mix(sky, uFogColor, uFogFactor * 0.78);
  gl_FragColor = vec4(sky, 1.0);
}
`;

// ═══════════════════════════════════════════════════════════
// 主工厂
// ═══════════════════════════════════════════════════════════

export function createSkyEnv(scene, sunLight, hemiLight) {
  // ── 天空穹顶 ──
  const skyGeo = new THREE.SphereGeometry(SKY_RADIUS, 48, 24);
  const skyMat = new THREE.ShaderMaterial({
    vertexShader: SKY_VERT,
    fragmentShader: SKY_FRAG,
    uniforms: {
      uTopColor:       { value: new THREE.Color(0x1d4ed8) },
      uBotColor:       { value: new THREE.Color(0x60a5fa) },
      uHorizonColor:   { value: new THREE.Color(0xbfdbfe) },
      uSunDirection:   { value: new THREE.Vector3(0, 1, 0) },
      uSunColor:       { value: new THREE.Color(0xffffff) },
      uMoonDirection:  { value: new THREE.Vector3(0.5, 0.8, -0.3).normalize() },
      uMoonColor:      { value: new THREE.Color(0xe0e7ff) },
      uCloudDensity:   { value: 0.15 },
      uCloudDarkness:  { value: 0.0 },
      uNightFactor:    { value: 0.0 },
      uLightningFlash: { value: 0.0 },
      uFogFactor:      { value: 0.0 },
      uFogColor:       { value: new THREE.Color(0x8fa3b8) },
      uTime:           { value: 0.0 },
      uOffset:         { value: 0.08 },
      uExponent:       { value: 0.65 },
    },
    side: THREE.BackSide,
    depthWrite: false,
  });
  const sky = new THREE.Mesh(skyGeo, skyMat);
  sky.renderOrder = -1;
  sky.name = 'skyDome';
  scene.add(sky);

  // ── scene.background 兜底 ──
  scene.background = new THREE.Color(0x60a5fa);

  // ── 雾 ──
  scene.fog = new THREE.FogExp2(0x60a5fa, 0.0011);

  // ── 接管 Lighting.js 的 sun + hemi；补充 AmbientLight ──
  const sun = sunLight;
  const hemi = hemiLight;
  const ambient = new THREE.AmbientLight(0xffffff, 0.85);
  scene.add(ambient);

  // ── 降水粒子系统配置 ──
  const PRECIP_AREA = 80;        // 覆盖范围 (m)
  const PRECIP_HEIGHT = 36;      // 下落高度 (m)

  // ── 雨丝系统（LineSegments，倾斜拉长真实雨丝） ──
  let rainMesh = null;
  let rainCount = 0;

  // ── 雨滴地面水花涟漪（InstancedMesh 同心圆环） ──
  const MAX_RIPPLES = 64;
  let rippleMesh = null;
  const ripplePool = []; // [{x, z, life, maxLife, scale}]
  let _precipSeed = 1;

  function _nextDet01() {
    _precipSeed = (_precipSeed * 1664525 + 1013904223) >>> 0;
    return _precipSeed / 4294967296;
  }

  function _initRippleMesh() {
    if (rippleMesh) return;
    const ringGeo = new THREE.RingGeometry(0.08, 0.16, 16);
    ringGeo.rotateX(-Math.PI / 2);
    const ringMat = new THREE.MeshBasicMaterial({
      color: 0xccddff,
      transparent: true,
      opacity: 0.4,
      side: THREE.DoubleSide,
      depthWrite: false,
      fog: false,
    });
    rippleMesh = new THREE.InstancedMesh(ringGeo, ringMat, MAX_RIPPLES);
    rippleMesh.frustumCulled = false;
    rippleMesh.instanceMatrix.setUsage(THREE.DynamicDrawUsage);
    const dummy = new THREE.Object3D();
    dummy.position.set(0, -999, 0);
    dummy.updateMatrix();
    for (let i = 0; i < MAX_RIPPLES; i++) {
      rippleMesh.setMatrixAt(i, dummy.matrix);
      ripplePool.push({ x: 0, z: 0, life: 1, maxLife: 0.4 + _nextDet01() * 0.3, scale: 0.1 });
    }
    rippleMesh.instanceMatrix.needsUpdate = true;
    scene.add(rippleMesh);
  }

  function _buildRainMesh(count) {
    if (rainMesh) {
      scene.remove(rainMesh);
      rainMesh.geometry.dispose();
      rainMesh.material.dispose();
      rainMesh = null;
    }
    if (count <= 0) {
      if (rippleMesh) rippleMesh.visible = false;
      return;
    }

    _initRippleMesh();
    if (rippleMesh) rippleMesh.visible = true;

    const geo = new THREE.BufferGeometry();
    const positions = new Float32Array(count * 6); // 2 顶点/段 = 6 float
    const velocities = new Float32Array(count);
    const windTiltX = 0.12, windTiltZ = 0.08;
    const streakLen = 1.15;
    const cx = _camera ? _camera.position.x : 0;
    const cy = _camera ? _camera.position.y : 0;
    const cz = _camera ? _camera.position.z : 0;

    for (let i = 0; i < count; i++) {
      const rx = cx + (_nextDet01() - 0.5) * PRECIP_AREA;
      const ry = cy - 2.0 + _nextDet01() * PRECIP_HEIGHT;
      const rz = cz + (_nextDet01() - 0.5) * PRECIP_AREA;

      const idx = i * 6;
      positions[idx]     = rx;
      positions[idx + 1] = ry;
      positions[idx + 2] = rz;
      positions[idx + 3] = rx - windTiltX * streakLen;
      positions[idx + 4] = ry - streakLen;
      positions[idx + 5] = rz - windTiltZ * streakLen;

      velocities[i] = 22.0 + _nextDet01() * 8.0;
    }
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));

    const mat = new THREE.LineBasicMaterial({
      color: 0xb0d0ff,
      transparent: true,
      opacity: 0.48,
      depthWrite: false,
      fog: false,
    });

    rainMesh = new THREE.LineSegments(geo, mat);
    rainMesh.name = 'vc4-rain';
    rainMesh.frustumCulled = false;
    rainMesh.userData.velocities = velocities;
    rainMesh.userData.streakLen = streakLen;
    rainMesh.userData.windTiltX = windTiltX;
    rainMesh.userData.windTiltZ = windTiltZ;
    scene.add(rainMesh);
  }

  // ── 雪花系统（多尺度摇曳漂浮 Points + 柔和圆形雪花贴图） ──
  let snowMesh = null;
  let snowCount = 0;
  let snowTexture = null;

  function _getSnowTexture() {
    if (snowTexture) return snowTexture;
    if (typeof document !== 'undefined') {
      const canvas = document.createElement('canvas');
      canvas.width = 32;
      canvas.height = 32;
      const ctx = canvas.getContext('2d');
      if (ctx) {
        const grad = ctx.createRadialGradient(16, 16, 0, 16, 16, 16);
        grad.addColorStop(0.0, 'rgba(255, 255, 255, 1.0)');
        grad.addColorStop(0.45, 'rgba(240, 245, 255, 0.85)');
        grad.addColorStop(0.8, 'rgba(220, 235, 255, 0.35)');
        grad.addColorStop(1.0, 'rgba(200, 220, 255, 0.0)');
        ctx.fillStyle = grad;
        ctx.beginPath();
        ctx.arc(16, 16, 16, 0, Math.PI * 2);
        ctx.fill();
        snowTexture = new THREE.CanvasTexture(canvas);
      }
    }
    return snowTexture;
  }

  function _buildSnowMesh(count) {
    if (snowMesh) {
      scene.remove(snowMesh);
      snowMesh.geometry.dispose();
      snowMesh.material.dispose();
      snowMesh = null;
    }
    if (count <= 0) return;

    const geo = new THREE.BufferGeometry();
    const positions = new Float32Array(count * 3);
    const speeds = new Float32Array(count);
    const seeds = new Float32Array(count);
    const cx = _camera ? _camera.position.x : 0;
    const cy = _camera ? _camera.position.y : 0;
    const cz = _camera ? _camera.position.z : 0;

    for (let i = 0; i < count; i++) {
      positions[i * 3]     = cx + (_nextDet01() - 0.5) * PRECIP_AREA;
      positions[i * 3 + 1] = Math.max(0, cy - 4.0) + _nextDet01() * PRECIP_HEIGHT;
      positions[i * 3 + 2] = cz + (_nextDet01() - 0.5) * PRECIP_AREA;
      speeds[i] = 1.2 + _nextDet01() * 2.2;
      seeds[i] = _nextDet01() * 100.0;
    }
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));

    const mat = new THREE.PointsMaterial({
      color: 0xffffff,
      size: 0.30,
      map: _getSnowTexture() || null,
      transparent: true,
      opacity: 0.90,
      depthWrite: false,
      sizeAttenuation: true,
      fog: false,
    });

    snowMesh = new THREE.Points(geo, mat);
    snowMesh.name = 'vc4-snow';
    snowMesh.frustumCulled = false;
    snowMesh.userData.speeds = speeds;
    snowMesh.userData.seeds = seeds;
    scene.add(snowMesh);
  }

  // ── 内部状态 ──
  let _timeOfDay = 'noon';
  let _weather = 'clear';
  let _requestedTime = 'noon';
  let _requestedWeather = 'clear';
  let _visibilityM = null;
  let _fogFactor = 0;
  /** 雾感知因子阈值（R6 阈值文档，与 VehicleView fogK /
   * VehicleLights 后雾灯同口径）：weather=fog 或能见度
   * ≤200m→1（浓雾：关星空/月晕、天空收敛雾色、远景降
   * 对比）；sandstorm→0.85；storm 或 ≤500m→0.6；rain/snow→0.35；
   * 其余 0（>500m 能见度不设档，后端默认 1000m 为占位）。取天气与能见度两者较大值。 */
  function _computeFogFactor() {
    let f = 0;
    if (_weather === 'fog') f = 1;
    else if (_weather === 'sandstorm') f = 0.85;
    else if (_weather === 'storm') f = 0.6;
    else if (_weather === 'rain' || _weather === 'snow') f = 0.35;
    if (_visibilityM != null) {
      if (_visibilityM <= 200) f = Math.max(f, 1);
      else if (_visibilityM <= 500) f = Math.max(f, 0.6);
      // >500m 不设雾因子：后端默认能见度 1000m 是占位值，
      // 设档会让晴夜星空无故变暗（R6 首拍实测）。
    }
    return f;
  }
  let _dayMode = true;
  let _camera = null;
  let _elapsedTime = 0;

  // ── 闪电控制器 ──
  let _lightningTimer = 4.0;
  let _lightningFlash = 0.0;

  // ── 太阳与月亮方向计算 ──
  function _setSunDirection(angle) {
    const safeAngle = Number.isFinite(angle) ? angle : 0.25;
    const a = safeAngle * TAU;
    const r = 120;
    const x = Math.cos(a) * r;
    const y = Math.sin(a) * r;
    const z = 35;
    /* 所有权钉死：SkyEnv 只写方向（天空 uniform + sunDirection），
     * 绝不写 sun.position——光源位置唯一写者是
     * Lighting.updateSunShadow（ego + 方向×120）。旧实现在这里把
     * sun.position 写回原点附近绝对坐标，且 tick 顺序在
     * updateSunShadow 之后，ego 远离原点时阴影光源离车数公里。 */
    skyMat.uniforms.uSunDirection.value.set(x, y, z).normalize();
    const _dl = Math.hypot(x, y, z) || 1;
    sun.userData.sunDirection = { x: x / _dl, y: y / _dl, z: z / _dl };

    // 月亮处于太阳反面偏南偏高处
    const ma = (safeAngle + 0.5) * TAU;
    const mx = Math.cos(ma) * r;
    const my = Math.max(15, Math.sin(ma) * r * 0.85);
    const mz = -50;
    skyMat.uniforms.uMoonDirection.value.set(mx, my, mz).normalize();
  }

  /* ── 环境参数平滑过渡 ──
   * 时段/天气切换不瞬切：_target 为 resolveEnvironmentParams 的目标值，
   * _current 在 tick 里以 λ=2.2/s 指数趋近（约 1.5s 到位），颜色/强度/
   * 雾/云量/太阳角全部同节奏，杜绝点一下下拉画面啪地跳变。首帧 snap。 */
  let _target = null;
  let _targetCurrent = null;  // _target 的 Color 形式缓存，避免每帧分配
  let _current = null;

  function _paramsToCurrent(params) {
    return {
      angle: params.angle,
      skyTop: new THREE.Color(params.skyTop),
      skyBot: new THREE.Color(params.skyBot),
      horizonColor: new THREE.Color(params.horizonColor),
      sunColor: new THREE.Color(params.sunColor),
      moonColor: new THREE.Color(params.moonColor),
      sunIntensity: params.sunIntensity,
      ambientIntensity: params.ambientIntensity,
      hemiIntensity: params.hemiIntensity,
      fogDensity: params.fogDensity,
      cloudDensity: params.cloudDensity,
      cloudDarkness: params.cloudDarkness,
      nightFactor: params.nightFactor,
      envIntensity: params.envIntensity,
    };
  }

  /* 环境贴图强度随夜晚压暗（地面/树冠等 PBR 材质的夜亮真因）。
   * three 新版有 scene.environmentIntensity 直接用；旧版遍历材质
   * envMapIntensity（原值缓存 userData，只在变化>0.02 或每秒补刷
   * 时遍历，覆盖夜里新建的材质）。 */
  let _appliedEnvIntensity = null;
  let _envApplyElapsed = 0;
  function _applyEnvIntensity(value, force = false) {
    const v = Number.isFinite(value) ? Math.max(0, Math.min(1, value)) : 1;
    /* scene.environmentIntensity 直写零成本，不走死区；死区只
     * 省旧版材质遍历，且收尾 force 必须对齐（见上）。 */
    if (!('environmentIntensity' in scene) &&
        !envIntensityNeedsApply(_appliedEnvIntensity, v, force)) return;
    _appliedEnvIntensity = v;
    if ('environmentIntensity' in scene) {
      scene.environmentIntensity = v;
      return;
    }
    const seen = new Set();
    scene.traverse((o) => {
      const mats = Array.isArray(o.material) ? o.material : (o.material ? [o.material] : []);
      for (const m of mats) {
        if (!m || seen.has(m) || typeof m.envMapIntensity !== 'number') continue;
        seen.add(m);
        if (m.userData.__kunEnvBase === undefined) {
          m.userData.__kunEnvBase = Number.isFinite(m.envMapIntensity) ? m.envMapIntensity : 1;
        }
        m.envMapIntensity = m.userData.__kunEnvBase * v;
      }
    });
  }

  function _writeCurrent() {
    const c = _current;
    skyMat.uniforms.uTopColor.value.copy(c.skyTop);
    skyMat.uniforms.uBotColor.value.copy(c.skyBot);
    skyMat.uniforms.uHorizonColor.value.copy(c.horizonColor);
    skyMat.uniforms.uSunColor.value.copy(c.sunColor);
    skyMat.uniforms.uMoonColor.value.copy(c.moonColor);
    skyMat.uniforms.uCloudDensity.value = c.cloudDensity;
    skyMat.uniforms.uCloudDarkness.value = c.cloudDarkness;
    skyMat.uniforms.uNightFactor.value = c.nightFactor;
    _setSunDirection(c.angle);
    sun.color.copy(c.sunColor);
    /* vehicle R6 雾感知并入过渡写回：雾因子越高直射越弱、灰色环境
     * 填充越强，远景对比被雾色压平（基数走 _current 过渡值）。 */
    _fogFactor = _computeFogFactor();
    sun.intensity = c.sunIntensity * (1 - _fogFactor * 0.55);
    ambient.intensity = c.ambientIntensity * (1 + _fogFactor * 3.6);
    if (hemi) hemi.intensity = c.hemiIntensity * (1 + _fogFactor * 2.6);
    skyMat.uniforms.uFogFactor.value = _fogFactor;
    _applyEnvIntensity(c.envIntensity);
    if (scene.fog) {
      /* 密度下限（vehicle R6 标定）：fog 0.02/sandstorm 0.01，
       * 否则 150m 能见度物理密度在追尾机位不可感知。 */
      let fogDensity = c.fogDensity;
      if (_weather === 'fog') fogDensity = Math.max(fogDensity, 0.02);
      if (_weather === 'sandstorm') fogDensity = Math.max(fogDensity, 0.01);
      scene.fog.density = fogDensity;
      scene.fog.color.copy(c.skyBot);
      if (_fogFactor > 0) {
        // 雾色夜间灰蓝抬升（近黑读成黑屏）、白天灰白，强度随雾因子
        const fogTint = c.nightFactor > 0.5
          ? new THREE.Color(0x93a7ba) : new THREE.Color(0xb8c2c8);
        scene.fog.color.lerp(fogTint, 0.35 + _fogFactor * 0.55);
      }
      skyMat.uniforms.uFogColor.value.copy(scene.fog.color);
    }
    if (scene.background && scene.background.isColor) {
      scene.background.copy(c.skyBot);
    }
  }

  function _stepTransition(dt) {
    if (!_target || !_current) return;
    const alpha = 1 - Math.exp(-2.2 * Math.max(0, dt));
    if (alpha <= 0) return;
    const t = _targetCurrent;
    const c = _current;
    /* 太阳角走最短圆弧（night 0.72 → dawn 0.04 不倒扫大半圈） */
    let dAngle = t.angle - c.angle;
    while (dAngle > 0.5) dAngle -= 1;
    while (dAngle < -0.5) dAngle += 1;
    c.angle = ((c.angle + dAngle * alpha) % 1 + 1) % 1;
    c.skyTop.lerp(t.skyTop, alpha);
    c.skyBot.lerp(t.skyBot, alpha);
    c.horizonColor.lerp(t.horizonColor, alpha);
    c.sunColor.lerp(t.sunColor, alpha);
    c.moonColor.lerp(t.moonColor, alpha);
    for (const k of ['sunIntensity', 'ambientIntensity', 'hemiIntensity',
                     'fogDensity', 'cloudDensity', 'cloudDarkness', 'nightFactor',
                     'envIntensity']) {
      c[k] += (t[k] - c[k]) * alpha;
    }
    /* NaN 自愈：任一状态被毒化（非法输入/外部写入）直接 snap 到
     * 目标，不让 NaN 沿指数趋近永久传播（NaN 永远趋近不了）。 */
    const numericKeys = ['angle', 'sunIntensity', 'ambientIntensity', 'hemiIntensity',
      'fogDensity', 'cloudDensity', 'cloudDarkness', 'nightFactor', 'envIntensity'];
    if (numericKeys.some((k) => !Number.isFinite(c[k]) || !Number.isFinite(t[k]))) {
      _current = _paramsToCurrent(_target);
      _writeCurrent();
      return;
    }
    /* 足够接近直接 snap，避免无限趋近的残余漂移 */
    if (Math.abs(dAngle) < 0.0005 &&
        Math.abs(c.sunIntensity - t.sunIntensity) < 0.001 &&
        Math.abs(c.fogDensity - t.fogDensity) < 0.00001) {
      _current = t;
    }
    _writeCurrent();
  }

  /** 应用时段与天气参数（目标值；instant=true 时直接到位，首帧用） */
  function _applyTimeSlot(slot, instant) {
    _target = resolveEnvironmentParams(slot, _weather, _visibilityM);
    _targetCurrent = _paramsToCurrent(_target);
    _timeOfDay = _target.timeOfDay;
    if (instant || !_current) {
      _current = _paramsToCurrent(_target);
    }
    /* vehicle 雾因子/密度下限/降对比即时生效（不待过渡 tick）：
     * 写回 _current 过渡基数 + 新雾因子，时段/天气基数仍平滑趋近。 */
    _writeCurrent();
    /* 降水粒子数即时切换（粒子本身有下落动画，不需要参数过渡） */
    if (_target.rainRate !== rainCount) {
      rainCount = _target.rainRate;
      _buildRainMesh(rainCount);
    }
    if (_target.snowRate !== snowCount) {
      snowCount = _target.snowRate;
      _buildSnowMesh(snowCount);
    }
    return _target;
  }

  /** 设置时段（兼容旧 day/night bool 或多时段字符串） */
  function setTimeOfDay(time) {
    let requested = time;
    if (time === true) requested = 'noon';
    else if (time === false) requested = 'night';
    _requestedTime = requested;
    const applied = _applyTimeSlot(requested);
    _dayMode = (applied.timeOfDay !== 'night');
    return applied.timeOfDay;
  }

  /** 设置天气（8 大天气模式） */
  function setWeather(mode) {
    _requestedWeather = mode;
    _weather = (typeof mode === 'string' && Object.hasOwn(WEATHER_MODES, mode)) ? mode : 'clear';
    _applyTimeSlot(_timeOfDay);
    return _weather;
  }

  /** 设置视距（米） */
  function setVisibility(distanceM) {
    _visibilityM = Number.isFinite(distanceM) && distanceM > 0
      ? Math.max(1, distanceM)
      : null;
    _applyTimeSlot(_timeOfDay);
    return _visibilityM;
  }

  /** 环境状态读数：请求值 vs 实际生效值 + 当前过渡中的真实光照参数。 */
  function getState() {
    return {
      requestedTime: _requestedTime, requestedWeather: _requestedWeather,
      timeOfDay: _timeOfDay, weather: _weather, visibilityM: _visibilityM,
      isDay: _dayMode,
      sunIntensity: _current ? _current.sunIntensity : null,
      ambientIntensity: _current ? _current.ambientIntensity : null,
      fogDensity: _current ? _current.fogDensity : null,
      targetFogDensity: _target ? _target.fogDensity : null,
      cloudDensity: _current ? _current.cloudDensity : null,
      nightFactor: _current ? _current.nightFactor : null,
      /* 读数报实际写入值（死区内与目标可差 <0.02），目标另报 */
      envIntensity: _appliedEnvIntensity !== null ? _appliedEnvIntensity
        : (_current ? _current.envIntensity : null),
      envIntensityTarget: _current ? _current.envIntensity : null,
      rainRate: rainCount, snowRate: snowCount,
      sunDirection: (sun.userData && sun.userData.sunDirection) || null,
    };
  }

  function getTimeOfDay() { return _timeOfDay; }
  function getWeather() { return _weather; }
  function getVisibility() { return _visibilityM; }
  function getFogFactor() { return _fogFactor; }
  function isDay() { return _dayMode; }

  function setCamera(cam) {
    if (_camera === cam) return;
    _camera = cam;
    if (rainMesh && rainCount > 0) _buildRainMesh(rainCount);
    if (snowMesh && snowCount > 0) _buildSnowMesh(snowCount);
  }

  // ── 每帧渲染 tick ──
  // animate=false（stale/disconnected/unknown，R5）：雨/雪粒子
  // 与闪电是时间驱动动画，非动画态冻结隐藏，不给最后已知画面
  // 加假活的天气动感；天空/雾等静态环境保留。
  function tick(dt, activeCam, animate = true) {
    if (activeCam && _camera !== activeCam) {
      _camera = activeCam;
    }
    if (rainMesh) {
      rainMesh.visible = animate !== false;
      rainMesh.userData.frozenHidden = animate === false;
    }
    if (snowMesh) {
      snowMesh.visible = animate !== false;
      snowMesh.userData.frozenHidden = animate === false;
    }
    const delta = animate === false ? 0
      : (Number.isFinite(dt) && dt > 0 ? Math.min(dt, 1) : 0.016);
    _elapsedTime += delta;
    _stepTransition(delta);
    /* 夜里新建材质（路网重建/树重建）envMapIntensity 默认为 1，
     * 每秒补刷一次压暗；白天 envIntensity=1 无需遍历。 */
    _envApplyElapsed += delta;
    if (_envApplyElapsed >= 1 && _current &&
        (_current.envIntensity < 0.98 ||
         (_appliedEnvIntensity !== null &&
          Math.abs(_current.envIntensity - _appliedEnvIntensity) > 0.001))) {
      _envApplyElapsed = 0;
      _applyEnvIntensity(_current.envIntensity, true);
    }
    skyMat.uniforms.uTime.value = _elapsedTime;

    // 天空穹顶跟随相机，使地平线在长路段保持稳定
    if (_camera) {
      sky.position.copy(_camera.position);
    }

    const t = Object.hasOwn(TIME_SLOTS, _timeOfDay) ? TIME_SLOTS[_timeOfDay] : TIME_SLOTS.noon;
    const w = Object.hasOwn(WEATHER_MODES, _weather) ? WEATHER_MODES[_weather] : WEATHER_MODES.clear;

    // ── 雷暴天气闪电控制器 ──
    if (_weather === 'storm') {
      _lightningTimer -= delta;
      if (_lightningTimer <= 0) {
        _lightningFlash = 1.0;
        _lightningTimer = 3.5 + _nextDet01() * 5.0;
      }
      if (_lightningFlash > 0.001) {
        _lightningFlash = Math.max(0, _lightningFlash - delta * 5.5);
        skyMat.uniforms.uLightningFlash.value = _lightningFlash;
        ambient.intensity = (_current ? _current.ambientIntensity : t.ambIntensity * w.sunIntensityMul) + _lightningFlash * 2.8;
      } else {
        skyMat.uniforms.uLightningFlash.value = 0.0;
      }
    } else {
      skyMat.uniforms.uLightningFlash.value = 0.0;
    }

    const cx = _camera ? _camera.position.x : 0;
    const cy = _camera ? _camera.position.y : 0;
    const cz = _camera ? _camera.position.z : 0;
    const halfArea = PRECIP_AREA * 0.5;

    // 动态计算降水包络垂直范围：BEV/Top 等高空相机以路面 (y=0) 为基准，追逐/驾驶员视角贴近相机
    const isHighCam = cy > 30.0;
    const topY = isHighCam ? 24.0 : (cy + 24.0);
    const bottomY = isHighCam ? -1.0 : Math.max(-1.0, cy - 8.0);

    // ── 雨丝与地面涟漪动画（动态包络跟随相机） ──
    if (rainMesh && rainCount > 0) {
      const pos = rainMesh.geometry.attributes.position;
      const arr = pos.array;
      const vel = rainMesh.userData.velocities;
      const streakLen = rainMesh.userData.streakLen;
      const windTiltX = rainMesh.userData.windTiltX;
      const windTiltZ = rainMesh.userData.windTiltZ;

      for (let i = 0; i < rainCount; i++) {
        const idx = i * 6;
        const speed = vel[i] * delta;

        // 顶端与底端同步下落
        arr[idx + 1] -= speed;
        arr[idx + 4] -= speed;

        // 水平环形跟随相机（支持任意车速与瞬移，确保粒子永不脱离相机包络）
        const dx = arr[idx] - cx;
        const dz = arr[idx + 2] - cz;
        if (dx > halfArea) {
          const shift = Math.ceil((dx - halfArea) / PRECIP_AREA) * PRECIP_AREA;
          arr[idx] -= shift; arr[idx + 3] -= shift;
        } else if (dx < -halfArea) {
          const shift = Math.ceil((-dx - halfArea) / PRECIP_AREA) * PRECIP_AREA;
          arr[idx] += shift; arr[idx + 3] += shift;
        }

        if (dz > halfArea) {
          const shift = Math.ceil((dz - halfArea) / PRECIP_AREA) * PRECIP_AREA;
          arr[idx + 2] -= shift; arr[idx + 5] -= shift;
        } else if (dz < -halfArea) {
          const shift = Math.ceil((-dz - halfArea) / PRECIP_AREA) * PRECIP_AREA;
          arr[idx + 2] += shift; arr[idx + 5] += shift;
        }

        // 垂直循环：下落至地面下方或超出当前天顶高度时回收
        if (arr[idx + 4] < bottomY) {
          const newX = cx + (_nextDet01() - 0.5) * PRECIP_AREA;
          const newY = topY + _nextDet01() * 8.0;
          const newZ = cz + (_nextDet01() - 0.5) * PRECIP_AREA;

          arr[idx]     = newX;
          arr[idx + 1] = newY;
          arr[idx + 2] = newZ;
          arr[idx + 3] = newX - windTiltX * streakLen;
          arr[idx + 4] = newY - streakLen;
          arr[idx + 5] = newZ - windTiltZ * streakLen;

          // 在地面激起涟漪
          if (ripplePool.length > 0 && _nextDet01() < 0.08) {
            const ripIdx = Math.floor(_nextDet01() * ripplePool.length);
            const rip = ripplePool[ripIdx];
            if (rip.life >= 1.0) {
              rip.x = newX;
              rip.z = newZ;
              rip.life = 0.0;
              rip.scale = 0.15;
            }
          }
        } else if (arr[idx + 4] > topY + 12.0) {
          const newY = bottomY + _nextDet01() * (topY - bottomY);
          arr[idx + 1] = newY;
          arr[idx + 4] = newY - streakLen;
        }
      }
      pos.needsUpdate = true;

      // 涟漪水花扩散动画
      if (rippleMesh) {
        const dummy = new THREE.Object3D();
        for (let i = 0; i < ripplePool.length; i++) {
          const rip = ripplePool[i];
          if (rip.life < 1.0) {
            rip.life += delta / rip.maxLife;
            rip.scale = 0.15 + (rip.life * 1.2);
            dummy.position.set(rip.x, 0.145, rip.z);
            dummy.scale.set(rip.scale, 1, rip.scale);
            dummy.updateMatrix();
            rippleMesh.setMatrixAt(i, dummy.matrix);
          } else {
            dummy.position.set(0, -999, 0);
            dummy.updateMatrix();
            rippleMesh.setMatrixAt(i, dummy.matrix);
          }
        }
        rippleMesh.instanceMatrix.needsUpdate = true;
      }
    }

    // ── 雪花飘摇动画（动态包络紧贴相机） ──
    if (snowMesh && snowCount > 0) {
      const pos = snowMesh.geometry.attributes.position;
      const arr = pos.array;
      const speeds = snowMesh.userData.speeds;
      const seeds = snowMesh.userData.seeds;

      for (let i = 0; i < snowCount; i++) {
        const idx = i * 3;
        arr[idx + 1] -= speeds[i] * delta;
        // 风中摇曳微摆
        arr[idx]     += Math.sin(_elapsedTime * 1.5 + seeds[i]) * delta * 1.2;
        arr[idx + 2] += Math.cos(_elapsedTime * 1.2 + seeds[i]) * delta * 1.2;

        // 水平环形跟随相机
        const dx = arr[idx] - cx;
        const dz = arr[idx + 2] - cz;
        if (dx > halfArea) {
          const shift = Math.ceil((dx - halfArea) / PRECIP_AREA) * PRECIP_AREA;
          arr[idx] -= shift;
        } else if (dx < -halfArea) {
          const shift = Math.ceil((-dx - halfArea) / PRECIP_AREA) * PRECIP_AREA;
          arr[idx] += shift;
        }

        if (dz > halfArea) {
          const shift = Math.ceil((dz - halfArea) / PRECIP_AREA) * PRECIP_AREA;
          arr[idx + 2] -= shift;
        } else if (dz < -halfArea) {
          const shift = Math.ceil((-dz - halfArea) / PRECIP_AREA) * PRECIP_AREA;
          arr[idx + 2] += shift;
        }

        // 垂直循环：下落至地面下方后回到天顶
        if (arr[idx + 1] < bottomY) {
          arr[idx + 1] = topY + _nextDet01() * 4.0;
          arr[idx]     = cx + (_nextDet01() - 0.5) * PRECIP_AREA;
          arr[idx + 2] = cz + (_nextDet01() - 0.5) * PRECIP_AREA;
        } else if (arr[idx + 1] > topY + 10.0) {
          arr[idx + 1] = bottomY + _nextDet01() * (topY - bottomY);
        }
      }
      pos.needsUpdate = true;
    }
  }

  function getSun() { return sun; }
  function getAmbient() { return ambient; }

  function dispose() {
    _applyEnvIntensity(1, true);  // 环境强度复位，不毒化下一次 init
    scene.remove(sky);
    scene.remove(ambient);
    skyGeo.dispose();
    skyMat.dispose();
    if (rainMesh) {
      scene.remove(rainMesh);
      rainMesh.geometry.dispose();
      rainMesh.material.dispose();
    }
    if (rippleMesh) {
      scene.remove(rippleMesh);
      rippleMesh.geometry.dispose();
      rippleMesh.material.dispose();
    }
    if (snowMesh) {
      scene.remove(snowMesh);
      snowMesh.geometry.dispose();
      snowMesh.material.dispose();
    }
  }

  // 初始应用
  _applyTimeSlot(_timeOfDay, true);

  return {
    setTimeOfDay, setWeather, setVisibility,
    getTimeOfDay, getWeather, getVisibility, getFogFactor, isDay, getState,
    setCamera, tick, dispose,
    getSun, getAmbient,
  };
}