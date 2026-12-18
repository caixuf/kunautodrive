/**
 * Renderer.js — WebGLRenderer + 渲染循环 + 后处理管线
 *
 * r160 迁移：
 *   - outputEncoding/sRGBEncoding → outputColorSpace/SRGBColorSpace
 *   - 全 devicePixelRatio（演示画质优先）
 *   - 阴影 4096（超锐）
 *   - EffectComposer: GTAO + Bloom + OutputPass + SMAA
 */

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
  high:   Object.freeze({ tier: 'high',   postProcess: true,  gtao: true,  shadow: true,  shadowSize: 4096, dprCap: 1.5, resScale: 1 }),
  medium: Object.freeze({ tier: 'medium', postProcess: true,  gtao: false, shadow: true,  shadowSize: 2048, dprCap: 1.5, resScale: 1 }),
  low:    Object.freeze({ tier: 'low',    postProcess: false, gtao: false, shadow: false, shadowSize: 0,    dprCap: 1,   resScale: 1 }),
  ultra:  Object.freeze({ tier: 'ultra',  postProcess: false, gtao: false, shadow: false, shadowSize: 0,    dprCap: 1,   resScale: 0.5 }),
});

/** 档位规格 + 按设备 DPR 算出的实际像素比。非法档位回退 medium 并标注。 */
export function tierSpec(tier, devicePixelRatio) {
  const spec = PERF_TIER_SPECS[tier] || PERF_TIER_SPECS.medium;
  const dpr = Number.isFinite(devicePixelRatio) && devicePixelRatio > 0 ? devicePixelRatio : 1;
  return { ...spec, requestedTier: tier, pixelRatio: Math.min(dpr, spec.dprCap) };
}

export function createRenderer(canvas) {
  const renderer = new THREE.WebGLRenderer({
    canvas, antialias: true, powerPreference: 'high-performance'
  });
  /* 默认 DPR = 1.0，保证集显和各类高分屏下 100fps+ 极速流畅。
   * 高性能独显设备可通过 setPerfTier('high') 恢复高 DPR 与高级后处理。 */
  renderer.setPixelRatio(Math.min(window.devicePixelRatio || 1, 1.0));
  renderer.shadowMap.enabled = false;
  renderer.shadowMap.type = THREE.PCFShadowMap;
  /* r152+：outputColorSpace 替代 outputEncoding */
  renderer.outputColorSpace = THREE.SRGBColorSpace;
  renderer.toneMapping = THREE.ACESFilmicToneMapping;
  /* exposure 1.0：配合 ACES tonemap，避免纯白车道线过曝辉光 */
  renderer.toneMappingExposure = 1.0;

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
    composer.addPass(gtao);
  }

  // 3. Bloom — 仅对高亮车灯提供柔和高质感辉光，杜绝全屏过曝与光污染
  if (THREE.UnrealBloomPass) {
    const bloom = new THREE.UnrealBloomPass(
      new THREE.Vector2(window.innerWidth, window.innerHeight),
      0.35,  // strength：克制细腻的汽车透镜辉光
      0.40,  // radius：紧凑自然的边缘扩散
      0.90   // threshold：精准过滤非发光材质
    );
    bloom.userData = {
      realParams: { strength: 0.35, radius: 0.40, threshold: 0.90 },
      techParams: { strength: 0.45, radius: 0.45, threshold: 0.85 },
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
    const cappedDpr = Math.min(window.devicePixelRatio || 1, 1.0);
    composer.addPass(new THREE.SMAAPass(
      Math.max(1, window.innerWidth * cappedDpr),
      Math.max(1, window.innerHeight * cappedDpr)
    ));
  }

  return composer;
}

/** 渲染一帧 */
export function renderFrame(renderer, composer, scene, camera) {
  if (composer) composer.render();
  else renderer.render(scene, camera);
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
    return /swiftshader|llvmpipe|softpipe|software|angle \(software/i.test(name);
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
  _resScale = Math.max(0.2, Math.min(1, scale));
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

export function getResolutionScale() { return _resScale; }

/** composer 各 pass 的实际开关状态（状态读数/验收用，不猜标签）。 */
export function getComposerPassState(composer) {
  if (!composer || !composer.passes) return null;
  return composer.passes.map((p) => ({
    name: (p.constructor && p.constructor.name) || 'pass',
    enabled: p.enabled !== false,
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
