/**
 * Renderer.js — WebGLRenderer + 渲染循环 + 后处理管线
 *
 * r160 迁移：
 *   - outputEncoding/sRGBEncoding → outputColorSpace/SRGBColorSpace
 *   - 全 devicePixelRatio（演示画质优先）
 *   - 阴影 4096（超锐）
 *   - EffectComposer: GTAO + Bloom + OutputPass + SMAA
 */

import { UI } from '../theme/tokens.js';

/* 当前 Bloom pass 引用（createComposer 时赋值，setBloomTech 切换 real/tech 参数） */
let _bloomPass = null;

/**
 * 画质档位规格（单一真相源，纯函数可单测）。
 * main.js 的 _applyPerfTier 只消费这张表，不再散落手写各档参数，
 * 状态读数（getPerfState）也从同一张表出，杜绝「标签一档、实际另一档」。
 *   high   — 后处理全开（GTAO+Bloom+SMAA），阴影 4096，DPR≤1.5
 *   medium — 后处理开但关 GTAO（最贵一趟），阴影 2048，DPR≤1.5
 *   low    — 直渲旁路后处理，关阴影，DPR 1
 *   ultra  — 同 low，再压渲染分辨率 0.5x 由 CSS 放大，最后兜底
 */
export const PERF_TIER_SPECS = Object.freeze({
  /* exposure：high 档 GTAO 全屏接触遮蔽会把天空/远景整体压灰
   * （R2 AB 实测泛灰），以 GTAO 混合强度下调（见 POSTPROCESS_TUNING）
   * 为主、曝光 +12% 为辅补偿；档差（GTAO/4096 阴影）不回退。 */
  high:   Object.freeze({ tier: 'high',   postProcess: true,  gtao: true,  shadow: true,  shadowSize: 4096, dprCap: 1.5, resScale: 1, exposure: 1.12, decor: true }),
  medium: Object.freeze({ tier: 'medium', postProcess: true,  gtao: false, shadow: true,  shadowSize: 2048, dprCap: 1.5, resScale: 1, exposure: 1.04, decor: true }),
  low:    Object.freeze({ tier: 'low',    postProcess: false, gtao: false, shadow: false, shadowSize: 0,    dprCap: 1,   resScale: 1, exposure: 1, decor: false }),
  ultra:  Object.freeze({ tier: 'ultra',  postProcess: false, gtao: false, shadow: false, shadowSize: 0,    dprCap: 1,   resScale: 0.5, exposure: 1, decor: false }),
});

/** 后处理调参单一真相源（R3 high 泛灰治理）：GTAO 混合 1.0→0.55
 * 只保留接触阴影立体感、不再全屏压灰天空；Bloom 收紧阈值/强度，
 * 只让真车灯辉光。tech（BEV/SR）仍比 real 激进一档，档差保留。 */
export const POSTPROCESS_TUNING = Object.freeze({
  gtaoBlendIntensity: 0.55,
  bloomReal: Object.freeze({ strength: 0.28, radius: 0.35, threshold: 0.92 }),
  bloomTech: Object.freeze({ strength: 0.42, radius: 0.45, threshold: 0.85 }),
});

/** 档位规格 + 按设备 DPR 算出的实际像素比。非法档位回退 medium 并标注。 */
export const DEFAULT_PERF_TIER = 'medium';

/** 查表一律 Object.hasOwn 守卫：'constructor'/'__proto__' 等原型链键
 * 不是档位，旧实现 PERF_TIER_SPECS['constructor'] 取到 Object 构造器
 * （truthy），展开后全字段 undefined、pixelRatio=NaN 毒化渲染器。 */
export function isPerfTier(tier) {
  return typeof tier === 'string' && Object.hasOwn(PERF_TIER_SPECS, tier);
}

export function tierSpec(tier, devicePixelRatio) {
  const spec = isPerfTier(tier) ? PERF_TIER_SPECS[tier] : PERF_TIER_SPECS[DEFAULT_PERF_TIER];
  const dpr = Number.isFinite(devicePixelRatio) && devicePixelRatio > 0 ? devicePixelRatio : 1;
  return { ...spec, requestedTier: tier, pixelRatio: Math.min(dpr, spec.dprCap) };
}

/** WebGL context 属性（单一真相源，单测钉死 alpha:false）。 */
export const RENDERER_CONTEXT_ATTRS = Object.freeze({
  antialias: true, alpha: false, powerPreference: 'high-performance',
});

/** 软件渲染器名判定（纯函数，单测钉死）。SwiftShader/llvmpipe 等
 * 逐像素 CPU 光栅化：MSAA resolve 与 shader 程序日志检查都是
 * 纯 CPU 成本，2026-12-21 无头实测 low 档 1.1fps、profile 里
 * getProgramInfoLog 独占 25%。硬件渲染不命中此判定。 */
export function isSoftwareRendererName(name) {
  return /swiftshader|llvmpipe|softpipe|software|angle \(software/i.test(String(name || ''));
}

/** 按软件/硬件渲染出 context 属性：软件渲染关 MSAA（antialias
 * 在 SwiftShader 下是整屏多重采样+resolve，low/ultra 直渲档
 * 又没有 SMAA 兜底，锯齿换帧率是软件档的正确取舍）。 */
export function rendererContextAttrs(software) {
  return software
    ? Object.freeze({ ...RENDERER_CONTEXT_ATTRS, antialias: false })
    : RENDERER_CONTEXT_ATTRS;
}

let _softwareProbeCache = null;
/** 建主 context 前用一次性小 canvas 探针判定软件渲染。
 * antialias 是 context 创建期属性，建完改不了；旧实现先按
 * 硬件参数建 context、后判定软件渲染降档，MSAA 成本全程
 * 挂着。探针 context 用完即丢（loseContext 释放槽位，
 * 浏览器 WebGL context 上限 ~16，不占名额）。 */
export function probeSoftwareRenderer() {
  if (_softwareProbeCache !== null) return _softwareProbeCache;
  let software = false;
  try {
    const probe = document.createElement('canvas');
    const gl = probe.getContext('webgl2') || probe.getContext('webgl');
    if (gl) {
      const ext = gl.getExtension('WEBGL_debug_renderer_info');
      const name = ext ? gl.getParameter(ext.UNMASKED_RENDERER_WEBGL) : '';
      software = isSoftwareRendererName(name);
      const lose = gl.getExtension('WEBGL_lose_context');
      if (lose) lose.loseContext();
    }
  } catch (_e) { software = false; }
  _softwareProbeCache = software;
  return software;
}

export function createRenderer(canvas) {
  /* alpha:false 钉死不透明画布：3D 场景有天空穹顶+scene.background
   * 全屏覆盖，不需要 alpha 合成。three r160 WebGLRenderer 内部
   * 硬编码 alpha:true 建 context（构造参数 alpha 只影响 clear
   * alpha），无头 SwiftShader 合成偶发右下 tile alpha 洞，宿主
   * 占位底色以 211x150 蓝矩形露出来（p2p 视频残差
   * 实证：canvas 自截像素正常、改宿主底色矩形跟着变色、隐藏
   * 小地图 canvas 矩形消失）。故先以 alpha:false 自建 context
   * 再传给 three，drawing buffer 不透明，合成无洞可露。 */
  const attrs = rendererContextAttrs(probeSoftwareRenderer());
  let context = null;
  try {
    context = canvas.getContext('webgl2', attrs) ||
      canvas.getContext('webgl', attrs);
  } catch (_e) { context = null; }
  const renderer = new THREE.WebGLRenderer({
    canvas, ...(context ? { context } : {}), ...attrs,
  });
  /* 生产关 shader 错误日志检查：three 默认 checkShaderErrors=true
   * 时每次程序编译都同步 getProgramInfoLog+getShaderInfoLog，
   * SwiftShader 下单次 ~70ms（2026-12-21 profile 独占 25%）。
   * 编译失败仍走 three 的 console.error 路径显形，不静默。 */
  renderer.debug.checkShaderErrors = false;
  renderer.setClearColor(UI.scenePlaceholder, 1); // 首帧前与宿主占位底同色，不闪黑
  /* 默认 DPR = 1.0，保证集显和各类高分屏下 100fps+ 极速流畅。
   * 高性能独显设备可通过 setPerfTier('high') 恢复高 DPR 与高级后处理。 */
  /* 初始值从规格表出（默认档 medium），不另写一份初始参数与规格漂移；
   * 软件渲染降档与用户选档随后经 _applyPerfTier 覆盖。 */
  const initialSpec = tierSpec(DEFAULT_PERF_TIER, window.devicePixelRatio);
  renderer.setPixelRatio(initialSpec.pixelRatio);
  renderer.shadowMap.enabled = initialSpec.shadow;
  renderer.shadowMap.type = THREE.PCFShadowMap;
  /* r152+：outputColorSpace 替代 outputEncoding */
  renderer.outputColorSpace = THREE.SRGBColorSpace;
  renderer.toneMapping = THREE.ACESFilmicToneMapping;
  /* 曝光从规格表出（切档时 _applyPerfTier 覆盖），不另写一份。 */
  renderer.toneMappingExposure = initialSpec.exposure;

  /* 🔴 renderer.info.autoReset 必须关掉，改由渲染循环每帧手动 reset 一次。
   * 原因：开后处理时走 `composer.render()`，而 EffectComposer 内部对每趟 pass
   * 都调一次 `renderer.render()`；three 的 autoReset 会在**每次 render 开头清零**
   * 计数，于是整帧渲染结束后 `info.render` 只剩最后一趟的值 —— 也就是 OutputPass
   * 那个全屏三角形。实测性能面板因此长期显示 `Draw 1 / Tri 1`（场景实际 766 个
   * mesh / 17 个 InstancedMesh），面板变成废数，任何"降 draw call"的优化都失去
   * 度量基准。关掉 autoReset 后 info 跨 pass 累加，配合循环里的 info.reset()
   * 得到整帧真值。 */
  renderer.info.autoReset = false;

  return renderer;
}

/** 创建后处理 Composer。
 *  r160 后处理管线：RenderPass → GTAOPass → Bloom → OutputPass → SMAA
 *
 *  - GTAOPass：地面接触遮蔽 + 立体感（物体"落地"）
 *  - UnrealBloomPass：车灯/路灯/HDRI 高光辉光（阈值 0.8 只让灯发光）
 *  - OutputPass：r16x 新范式，把 ACES tonemap + colorSpace 收到管线末端
 *  - SMAAPass：开 Composer 会丢 MSAA，用 SMAA 补回抗锯齿 */
export function createComposer(renderer, scene, camera) {
  if (!THREE.EffectComposer) {
    console.warn('[Renderer] EffectComposer unavailable, falling back to direct render');
    return null;
  }

  const composer = new THREE.EffectComposer(renderer);

  // 1. 基础渲染 Pass
  const renderPass = new THREE.RenderPass(scene, camera);
  composer.addPass(renderPass);

  // 2. GTAO — 接触阴影 + 立体感
  if (THREE.GTAOPass) {
    const gtao = new THREE.GTAOPass(scene, camera);
    gtao.output = THREE.GTAOPass.OUTPUT.Default;
    /* 混合强度下调：默认 1.0 把天空/远景一并压灰（high 泛灰真因） */
    if ('blendIntensity' in gtao) gtao.blendIntensity = POSTPROCESS_TUNING.gtaoBlendIntensity;
    composer.addPass(gtao);
  }

  // 3. Bloom — 仅对高亮车灯提供柔和高质感辉光，杜绝全屏过曝与光污染
  if (THREE.UnrealBloomPass) {
    const real = POSTPROCESS_TUNING.bloomReal;
    const bloom = new THREE.UnrealBloomPass(
      new THREE.Vector2(window.innerWidth, window.innerHeight),
      real.strength, real.radius, real.threshold
    );
    bloom.userData = {
      realParams: { ...POSTPROCESS_TUNING.bloomReal },
      techParams: { ...POSTPROCESS_TUNING.bloomTech },
    };
    _bloomPass = bloom;
    composer.addPass(bloom);
  }

  // 4. OutputPass — tonemap + colorSpace 统一在管线末端
  if (THREE.OutputPass) {
    composer.addPass(new THREE.OutputPass());
  }

  // 5. SMAA — 补回 Composer 丢掉的 MSAA
  // 注意：分辨率必须与 renderer 的受限 DPR 对齐（min(dpr,1.5)），否则高分屏下
  // SMAA 在器渲染目标之上更高的原始 DPR 分辨率跑，额外增加整屏开销。
  if (THREE.SMAAPass) {
    const cappedDpr = tierSpec(DEFAULT_PERF_TIER, window.devicePixelRatio).pixelRatio;
    composer.addPass(new THREE.SMAAPass(
      Math.max(1, window.innerWidth * cappedDpr),
      Math.max(1, window.innerHeight * cappedDpr)
    ));
  }

  return composer;
}

/** 渲染一帧。spec 给定时后处理开关以规格表为准（low/ultra 即使
 * composer 存在也直渲旁路），渲染循环不再手写档位名判断。 */
export function renderFrame(renderer, composer, scene, camera, spec = null) {
  /* 正交相机（BEV）必须绕过 composer 直渲：composer 的 RenderPass/
   * GTAOPass 在创建时绑死了透视相机，composer.render() 不接受相机
   * 参数——旧实现 BEV+medium/high（默认档）画面停在切 BEV 前的
   * 透视帧冻结假鸟瞰，ego 移动画面不跟随（R3 硬伤）。直渲丢
   * Bloom/SMAA，但 BEV 标线发光靠材质 emissive 本身可读。 */
  const ortho = !!(camera && camera.isOrthographicCamera);
  if (composer && !ortho && (!spec || spec.postProcess)) {
    composer.render();
    return 'composer';
  }
  renderer.render(scene, camera);
  return 'direct';
}

/** 判断是否为软件渲染（无 GPU 的 WSL/云 VM/远程桌面）。
 * SwiftShader / llvmpipe / Softpipe / Mesa(无硬件) 是软件 WebGL 常见实现，
 * 跑 medium 档的 Bloom+SMAA+2048 阴影会卡成 PPT —— 必须直接落低档启动，
 * 不能等 6-9s 的自动降级（这段时间里用户已经在看 PPT 了）。 */
export function isSoftwareRenderer(renderer) {
  try {
    const gl = renderer.getContext();
    const ext = gl.getExtension('WEBGL_debug_renderer_info');
    if (!ext) return false;
    const name = String(gl.getParameter(ext.UNMASKED_RENDERER_WEBGL) || '');
    return isSoftwareRendererName(name);
  } catch (_e) {
    return false;
  }
}

/** 判断 pass 是否为 GTAO（接触阴影）。GTAO 是全屏后处理里最贵的一趟，
 * low 档禁用整个 composer、medium 档单独关掉 GTAO 以明显降 GPU 压力。 */
function _isGTAOPass(p) {
  return p && (p.isGTAOPass || (p.constructor && p.constructor.name === 'GTAOPass'));
}

/** 启用/禁用 composer 中的 GTAO pass（medium 档用，保留 Bloom+SMAA） */
export function setComposerGTAOPassEnabled(composer, enabled) {
  if (!composer || !composer.passes || !composer.passes.length) return;
  for (const p of composer.passes) {
    if (_isGTAOPass(p)) p.enabled = !!enabled;
  }
}

/** 调整大小 */
export function resize(renderer, composer, camera, width, height) {
  if (!Number.isFinite(width) || !Number.isFinite(height) || width <= 0 || height <= 0) return;
  if (!Number.isFinite(_resScale) || _resScale <= 0) _resScale = 1;  // NaN 毒化自愈
  /* ultra 档：渲染到缩放后的分辨率（如 0.5x），CSS 仍拉伸到全屏。
   * setSize 第三参 updateStyle=false 保证 canvas 由 CSS 100% 拉伸，
   * 避免覆盖 layout 的固定尺寸。 */
  const w = Math.max(1, Math.floor(width * _resScale));
  const h = Math.max(1, Math.floor(height * _resScale));
  renderer.setSize(w, h, false);
  if (composer) composer.setSize(w, h);
  /* setResolutionScale 会以 camera=null 调用（只重设分辨率），须判空 */
  if (camera) {
    camera.aspect = width / height;  // 用原始容器宽高比，避免拉伸变形
    camera.updateProjectionMatrix();
  }
}

/* 当前渲染分辨率缩放（默认 1，ultra 档降为 0.5） */
let _resScale = 1;

/** 设置渲染分辨率缩放（0.2~1）。ultra 档最后兜底：先降分辨率再让 CSS 放大，
 * 即使弱 GPU 也能把 2fps 提到可用的 15-30fps。 */
export function setResolutionScale(renderer, composer, scale) {
  /* 兼容旧签名 setResolutionScale(renderer, scale) */
  if (typeof composer === 'number') { scale = composer; composer = null; }
  /* 非有限 scale 不许进状态：Math.max/min 夹不住 NaN，旧实现一旦写入
   * NaN，后续每帧 resize 尺寸全 NaN 且无自愈路径。非法回退 1。 */
  _resScale = Number.isFinite(scale) ? Math.max(0.2, Math.min(1, scale)) : 1;
  if (renderer && renderer.domElement) {
    const canvas = renderer.domElement;
    const container = canvas.parentElement;
    if (container) {
      const rect = container.getBoundingClientRect();
      /* composer 必须同步 resize：旧实现传 null，从 ultra 恢复时
       * composer 仍停在半分辨率 RT 上，画面糊且读数对不上。 */
      resize(renderer, composer, null, rect.width || window.innerWidth, rect.height || window.innerHeight);
    }
  }
  return _resScale;
}

export function getResolutionScale() {
  if (!Number.isFinite(_resScale) || _resScale <= 0) _resScale = 1;
  return _resScale;
}

/** dispose 时把模块级分辨率缩放复位，避免 ultra 残留毒化下一次 init。 */
export function resetResolutionScale() { _resScale = 1; return _resScale; }

/** composer 各 pass 的实际开关状态（状态读数/验收用，不猜标签）。 */
export function getComposerPassState(composer, spec = null, forceBypass = false) {
  if (!composer || !composer.passes) return null;
  /* low/ultra 整条 composer 被直渲旁路、BEV 正交同样旁路（forceBypass）：
   * pass 自身 enabled=true 不等于本帧在跑，读数必须标注
   * bypassed/effectiveEnabled 防误读。 */
  const bypassed = !!(forceBypass || (spec && !spec.postProcess));
  return composer.passes.map((p) => ({
    name: (p.constructor && p.constructor.name) || 'pass',
    enabled: p.enabled !== false,
    bypassed,
    effectiveEnabled: p.enabled !== false && !bypassed,
  }));
}

/**
 * 阴影开关切换后强制材质重编译。
 * three 的 shadowMap.enabled 参与 shader 程序选择，运行时翻转若不置
 * material.needsUpdate，已编译材质仍按旧程序渲染 —— 表现为切到 low
 * 阴影还在、切回 medium 阴影不回来（标签与实际不一致）。
 */
export function refreshMaterialsForShadowToggle(scene) {
  if (!scene || typeof scene.traverse !== 'function') return 0;
  let n = 0;
  scene.traverse((o) => {
    const mats = Array.isArray(o.material) ? o.material : (o.material ? [o.material] : []);
    for (const m of mats) { m.needsUpdate = true; n++; }
  });
  return n;
}

/**
 * 纯装饰实例网格名单（low/ultra 档隐藏）。
 * 2026-12-21 无头实测：场景 43.8 万三角里 tree-canopy-far
 * 6.4 万 + tree-branch 2.1 万 + streetlight_glow 2.9 万，
 * 合计 26%；三者都是全图散布的 InstancedMesh、frustumCulled
 * 无意义（包围球覆盖全图），每帧全量顶点处理。软件渲染
 * 逐顶点 CPU 计算下这是帧时间大头，降分辨率救不了（ultra
 * 半分辨率实测无效）。树干/灯杆/护栏等结构件保留，场景
 * 骨架不塌；升回 medium/high 自动恢复。
 */
export const DECOR_MESH_NAMES = Object.freeze([
  'tree-canopy-far', 'tree-branch', 'streetlight_glow',
  /* 高架细节层（2026-12-21 建模升级）：影带/伸缩缝/承台/支座/排水管
     纯装饰，low/ultra 隐藏；Jersey 墙/箱梁/墩身/盖梁/灯杆是骨架保留。 */
  'bridge-shadow-band', 'bridge-expansion-joint',
  'pier-footing', 'pier-bearing', 'pier-pad', 'pier-drainpipe',
  'bridge-sound-barrier', 'bridge-sound-barrier-frame',
  'bridge-under-planting',
]);

/** 收集场景里的装饰网格（渲染循环低频刷新缓存用）。 */
export function collectDecorMeshes(scene) {
  const out = [];
  if (!scene || typeof scene.traverse !== 'function') return out;
  const names = new Set(DECOR_MESH_NAMES);
  scene.traverse((o) => { if (o && names.has(o.name)) out.push(o); });
  return out;
}

/**
 * 按档位开关装饰网格。只恢复自己藏的（userData._perfHidden
 * 标记），不覆盖图层开关/视图自身的 visible 决定。
 * 返回本轮实际翻转的网格数。
 */
export function applyDecorVisibility(meshes, decorOn) {
  let flipped = 0;
  for (const m of meshes || []) {
    if (!m) continue;
    if (!decorOn && m.visible) {
      m.visible = false;
      m.userData = m.userData || {};
      m.userData._perfHidden = true;
      flipped++;
    } else if (decorOn && m.userData && m.userData._perfHidden) {
      m.visible = true;
      delete m.userData._perfHidden;
      flipped++;
    }
  }
  return flipped;
}

/** 释放 composer 的 render target 与各 pass 资源。 */
export function disposeComposer(composer) {
  if (!composer) return;
  if (composer.passes) {
    for (const p of composer.passes) {
      if (p && typeof p.dispose === 'function') { try { p.dispose(); } catch (_e) { /* 单 pass 释放失败不挡其余 */ } }
    }
  }
  if (typeof composer.dispose === 'function') { try { composer.dispose(); } catch (_e) { /* 同上 */ } }
  if (_bloomPass && composer.passes && composer.passes.includes(_bloomPass)) _bloomPass = null;
}

/**
 * WebGL 上下文丢失/恢复处置：preventDefault 是恢复的前提（不阻止默认
 * 行为浏览器不会再发 restored），回调让上层停渲染、显式提示、恢复后
 * 重应用档位与尺寸，杜绝静默黑屏。返回解绑函数。
 */
export function attachContextLossHandlers(canvas, { onLost = null, onRestored = null } = {}) {
  if (!canvas || typeof canvas.addEventListener !== 'function') return () => {};
  const lost = (ev) => { ev.preventDefault(); if (onLost) onLost(ev); };
  const restored = (ev) => { if (onRestored) onRestored(ev); };
  canvas.addEventListener('webglcontextlost', lost);
  canvas.addEventListener('webglcontextrestored', restored);
  return () => {
    canvas.removeEventListener('webglcontextlost', lost);
    canvas.removeEventListener('webglcontextrestored', restored);
  };
}

/** 获取渲染器性能统计（Draw Call 数、三角形数等）*/
export function getRendererInfo(renderer) {
  if (!renderer || !renderer.info) return null;
  const info = renderer.info;
  return {
    calls: info.render.calls,
    triangles: info.render.triangles,
    points: info.render.points,
    lines: info.render.lines,
    geometries: info.memory.geometries,
    textures: info.memory.textures,
  };
}

/** 重置渲染器统计 */
export function resetRendererInfo(renderer) {
  if (renderer && renderer.info) {
    renderer.info.reset();
  }
}

/** SR/BEV 科技风：切换 Bloom 参数。
 *  tech=true → 激进（threshold 0.8，标线/路牌辉光），SR/BEV 视角用；
 *  tech=false → 保守（threshold 1.0，只真车灯），透视写实风默认。 */
export function setBloomTech(tech) {
  if (!_bloomPass) return;
  const p = _bloomPass;
  const t = p.userData ? (tech ? p.userData.techParams : p.userData.realParams) : null;
  if (!t) return;
  p.strength = t.strength;
  p.radius = t.radius;
  p.threshold = t.threshold;
}
