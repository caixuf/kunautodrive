/**
 * SplatBackdrop.js — 3DGS 照片级背景层（原型，默认关）
 *
 * 设计（2026-12-22 调研定案，见 docs/3dgs-backdrop.md）：
 *   - 渲染器 GaussianSplats3D 0.4.7（MIT，peer three>=0.160 与仓内
 *     vendored r160 正好匹配；Spark 需 r180+，升级 three 是另一波）。
 *   - 懒加载：仅 URL 带 ?splat=1 时 dynamic import vendor 模块
 *     （617KB），默认演示零字节、零行为变化。
 *   - 混合渲染：DropInViewer 是 THREE.Group，splat 与几何 mesh 同
 *     scene 同深度缓冲，遮挡由深度测试决定；splat 自身按视距排序
 *     alpha 混合。几何真值（道路/车辆/感知）永远在上层语义，
 *     splat 只做背景氛围，不参与任何判定。
 *   - 降级开关：?splat=0 / 不带参数 = 关；window.visApp
 *     .setSplatVisible(false) 运行时关；加载失败只 console.warn，
 *     不拖垮孪生（错误隔离同 Layer 约定）。
 *   - sharedMemoryForWorkers=false：不要求 COOP/COEP 跨源隔离头，
 *     flowmond 现有托管方式零改动；排序走普通 Worker。
 *
 * 参数（URL query）：
 *   splat=1                 开启
 *   splatUrl=<url>          .ksplat/.splat/.ply 地址（默认本地样本）
 *   splatScale=<n>          均匀缩放（默认 8，样本场景非米制需标定）
 *   splatPos=x,y,z          世界坐标偏移（three 坐标：x 东 z=-北 y 上）
 *   splatRotY=<deg>         绕 Y 轴旋转度
 */

export const SPLAT_DEFAULT_URL =
  '/tools/flowboard/assets/splats/truck.ksplat';
export const SPLAT_VENDOR_PATH =
  '/tools/flowboard/vendor/gaussian-splats-3d.module.js';

function _num(v, fallback) {
  if (v === null || v === undefined || v === "") return fallback;
  const n = Number(v);
  return Number.isFinite(n) ? n : fallback;
}

function _vec3(v, fallback) {
  if (typeof v !== 'string') return fallback.slice();
  const parts = v.split(',').map((s) => Number(s.trim()));
  if (parts.length !== 3 || parts.some((n) => !Number.isFinite(n))) {
    return fallback.slice();
  }
  return parts;
}

/** 纯函数：解析 URL search → splat 配置（单测钉死）。 */
export function parseSplatParams(search) {
  const q = new URLSearchParams(
    typeof search === 'string' ? search : '');
  const enabled = q.get('splat') === '1';
  const scale = _num(q.get('splatScale'), 8);
  return Object.freeze({
    enabled,
    url: q.get('splatUrl') || SPLAT_DEFAULT_URL,
    // 缩放钳制：防 0/负数/天文数字把场景吞掉或炸显存
    scale: Math.min(200, Math.max(0.01, scale)),
    position: _vec3(q.get('splatPos'), [0, 0, 0]),
    rotYDeg: _num(q.get('splatRotY'), 0),
    flip: q.get('splatFlip') !== '0',
    alphaThreshold: 5,
  });
}

/** rotY 度 → 四元数 [x,y,z,w]（纯函数）。 */
export function rotYQuaternion(deg) {
  const half = (_num(deg, 0) * Math.PI) / 360;
  return [0, Math.sin(half), 0, Math.cos(half)]; // exempt 四元数构造，非 ENU 偏移手算
}

/**
 * splat 场景默认朝向：3DGS 训练坐标多为 COLMAP 系（Y 向下），
 * 直接进 three（Y 向上）会上下颠倒（原型截图实证）。默认绕 X
 * 轴翻 180° 再叠加 rotY；自采场景若已 Y-up 用 ?splatFlip=0 关。
 */
export function splatRotationQuaternion(rotYDeg, flip) {
  const qy = rotYQuaternion(rotYDeg);
  if (!flip) return qy;
  // q = qFlipX(pi) * qy，qFlipX=[1,0,0,0]
  return [qy[3], qy[2], -qy[1], -qy[0]];
}

/**
 * 把 splat 背景挂进现有 scene。返回 handle 或 null（未启用/失败）。
 * importFn 可注入（单测），默认 dynamic import vendor。
 */
export async function attachSplatBackdrop(scene, params, importFn) {
  if (!scene || !params || !params.enabled) return null;
  const load = importFn || ((p) => import(/* @vite-ignore */ p));
  let mod;
  try {
    mod = await load(SPLAT_VENDOR_PATH);
  } catch (err) {
    console.warn('[vis] splat vendor 加载失败，背景层跳过:', err.message);
    return null;
  }
  try {
    const viewer = new mod.DropInViewer({
      sharedMemoryForWorkers: false,
      gpuAcceleratedSort: false,
      dynamicScene: false,
    });
    viewer.name = 'splat-backdrop';
    // 背景层先画：renderOrder 压到几何之下，深度仍参与测试，
    // 几何遮挡 splat、splat 不盖几何语义层。
    viewer.renderOrder = -10;
    scene.add(viewer);
    const t0 = performance.now();
    await viewer.addSplatScene(params.url, {
      showLoadingUI: false,
      splatAlphaRemovalThreshold: params.alphaThreshold,
      position: params.position,
      rotation: splatRotationQuaternion(params.rotYDeg, params.flip),
      scale: [params.scale, params.scale, params.scale],
    });
    const loadMs = performance.now() - t0;
    let splatCount = null;
    try {
      const mesh = viewer.viewer && viewer.viewer.splatMesh;
      if (mesh && typeof mesh.getSplatCount === 'function') {
        splatCount = mesh.getSplatCount();
      }
    } catch (_e) { /* 计数拿不到不挡渲染 */ }
    console.log(
      `[vis] splat 背景层就绪 url=${params.url} ` +
      `splats=${splatCount} loadMs=${loadMs.toFixed(0)}`);
    return {
      viewer,
      splatCount,
      loadMs,
      setVisible(v) { viewer.visible = !!v; },
      isVisible() { return viewer.visible; },
      dispose() {
        scene.remove(viewer);
        try {
          if (viewer.viewer && viewer.viewer.dispose) {
            viewer.viewer.dispose();
          }
        } catch (_e) { /* dispose 失败不传染 */ }
      },
    };
  } catch (err) {
    console.warn('[vis] splat 场景加载失败，背景层跳过:', err.message);
    return null;
  }
}
