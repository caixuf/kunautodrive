import * as THREE from 'three';
import * as OrbitControlsModule from 'three/addons/controls/OrbitControls.js';

const OrbitControls = OrbitControlsModule.OrbitControls;
const MapControls = OrbitControlsModule.MapControls || OrbitControls;

/**
 * CameraRig.js — 相机控制器
 * 支持 chase / top / driver / front / map / orbit 六种模式
 * D-2: orbit 模式改用 OrbitControls，跟车模式保持手动计算
 */

/* 流畅专题：复用单个 Box3，替代每帧 new THREE.Box3().setFromObject()。
 * roadGroup 在 roadHash 变化时才重建，setFromObject 每帧重新算只是为
 * clamp ego 的 x 边界，没必要每帧分配新对象。 */
const _roadBBox = new THREE.Box3();
let _roadBBoxOwner = null;

export function createCameraRig(canvas) {
  const camera = new THREE.PerspectiveCamera(
    58,                                    // FOV, closer to a wide real driving camera
    (canvas.clientWidth || 1) / (canvas.clientHeight || 1),  // aspect
    0.5,                                   // near
    /* far 原 2000m：陆家嘴大地图对角 ~7.8km，2000m 远裁面把整张地图远端直接
     * 剪掉，配合低可见度雾根本看不到城市全景。提到 15000m 覆盖全图仍有余量
     * （无地面/海面大平面，不会引发远处共面 z-fighting）。 */
    15000                                  // far
  );

  /* BEV（鸟瞰）正交相机：平行投影，无透视畸变，俯视 ego 且车头朝屏幕上方
   * （heading-up，类 Tesla FSD BEV HMI）。复用同一 3D 场景，车模/道路/轨迹/
   * 感知叠层从正上方看即 BEV。初始视锥为占位，真实尺寸由 resize(w,h) 按宽高比
   * 与 userData.viewMeters（可视范围约 150m）计算。 */
  const bevCamera = new THREE.OrthographicCamera(-75, 75, 75, -75, 0.1, 2000);
  bevCamera.position.set(0, 100, 0);
  bevCamera.userData.viewMeters = 150;

  let mode = 'chase';
  let needsControlSnap = false;
  let mapAutoFollow = false;

  // D-2: OrbitControls — 初始 disabled，仅 orbit 模式启用
  // 只创建 orbitControls，在 map 模式下也复用它（禁用 rotate），
  // 避免两个 controls 同时绑定 canvas 导致事件冲突/缩放卡住。
  const orbitControls = new OrbitControls(camera, canvas);
  orbitControls.enabled = false;
  orbitControls.screenSpacePanning = true;   // 平移沿屏幕平面，俯视预览"手抓地图"更直观
  orbitControls.zoomToCursor = false;        // 关闭光标缩放，避免鼠标不在canvas时缩放失效
  orbitControls.mouseButtons.RIGHT = -1;     // 禁用右键（避免 contextmenu 冲突），左键用 P/Space 切换旋转/平移
  orbitControls.target.set(0, 0, 0);
  orbitControls.minDistance = 2;             // 近距离限制，防止穿入地面
  orbitControls.maxDistance = 15000;         // 远距离限制，支持大地图缩放
  orbitControls.zoomSpeed = 2.0;            // 提高缩放灵敏度，近距离时仍有响应
  orbitControls.dampingFactor = 0.08;        // 阻尼系数，平滑缩放
  orbitControls.enableDamping = true;        // 启用阻尼，改善缩放手感
  orbitControls.update();

  // mapControls 已废弃——复用 orbitControls + enableRotate=false 替代
  // （保留引用以防外部代码引用，但不再绑定 canvas）
  const mapControls = orbitControls;

  // map 和 orbit 都复用 orbitControls，start 事件统一处理
  orbitControls.addEventListener('start', () => {
    if (mode === 'map') mapAutoFollow = false;
  });

  /* 相机跟随（2026-08 顿挫复盘重写）：
   * 位置**刚性锁定** ego 显示位姿，不做二次平滑。
   * 旧实现对"已被 DeadReckon λ=8 平滑过的 ego"再叠一层 λ=12 指数平滑,
   * 车 mesh 与相机变成两个时间常数不同的低通——SSE 到达抖动/外推回拉
   * 先打到车、再打到相机,相位差全部表现为"车相对画面前后蹿"(顿挫感
   * 的直接来源:人眼盯车时以画面为参照,残余高频全集中在车上)。
   * 刚性锁定后车在 chase 画面里像素级固定,顿挫在光学上不可能出现;
   * 抖动转移到均匀纹理的路面滚动上,人眼不敏感。
   * 变道横移由 DeadReckon 本身平滑(旧注释担心的"路跟着晃"针对的是
   * 平滑前的 5Hz 原始跳变,现已不存在)。
   * heading 保留轻量平滑(λ=12):转向瞬态里相机滞后车头一点,能看清
   * 打轮动作,且避免朝向噪声直接晃动整个画面。 */
  let _camSH = 0, _camInit = false;
  let _camLastT = 0;
  // 自由视角(orbit)跟车：记录上一帧 ego 位置，按位移把 orbit 目标+相机整体平移，
  // 让用户自由环绕/缩放时仍贴着移动中的 ego，而不是钉在进入环绕时的旧位置。
  let _orbitPrevEgo = null;

  /* 楼体避让（2026-12-09）：orbit 相机按 ?look=/默认机位落点时，可能正好停在某栋
   * 楼的裙楼/塔楼内部 —— 楼体是单面材质，从里面看整面墙被背面剔除，只剩脚下的
   * 地块铺装板露出来（表现为「一块深蓝色平面悬在空中」）。这里在每帧 orbit 更新后
   * 把相机沿最近的那个立面推出去，位移最小、视角基本不变。
   * 盒子由外部注入（main.js → BuildingView.getObstacleBoxes()），THREE 世界坐标：
   * x=ENU 东、y=上、z=-ENU 北。 */
  let _obstacleProvider = null;
  const OBSTACLE_MARGIN = 1.2;      // 与立面保持的净距 (m)
  const OBSTACLE_MAX_ITER = 4;      // 兜底立面外推的最大迭代次数
  const OBSTACLE_HOP_MAX = 22;      // 允许「抬过裙楼」的最大抬升量 (m)
  const OBSTACLE_SHRINK = 1.5;      // 抬升判定用的水平收缩量：旋转楼体的 AABB 偏保守
  const OBSTACLE_RAY_MAX = 16;      // 近段视锥净空检查距离 (m)
  const OBSTACLE_RAY_YAW = [-0.6, 0, 0.6];          // 水平偏角 (rad)
  const OBSTACLE_RAY_PITCH = [0, -0.35, -0.6];      // 俯仰偏角 (rad)，向下看
  const OBSTACLE_ROT = [0];
  for (let i = 1; i <= 9; i++) { OBSTACLE_ROT.push(i * 0.35, -i * 0.35); }   // 绕目标旋转候选，整圈

  function setObstacleProvider(fn) {
    _obstacleProvider = (typeof fn === 'function') ? fn : null;
  }

  /** 点 (px,py,pz) 是否落在任一「实体」建筑盒内（含净距）；命中返回该盒，否则 null。
   *  margin 传负值 = 水平收缩（抬升判定用：旋转楼体的 AABB 比真实轮廓大一圈）。 */
  function _obstacleAt(boxes, px, py, pz, margin = OBSTACLE_MARGIN) {
    for (let i = 0; i < boxes.length; i++) {
      const b = boxes[i];
      if (!b || b.soft) continue;
      if (px > b.minX - margin && px < b.maxX + margin &&
          pz > b.minZ - margin && pz < b.maxZ + margin &&
          py > b.minY - 0.2 && py < b.maxY + OBSTACLE_MARGIN) return b;
    }
    return null;
  }

  /** 相机点所在的最矮实体建筑盒（决定能不能「抬过裙楼」）。 */
  function _lowestObstacleAt(boxes, px, py, pz) {
    let best = null;
    for (let i = 0; i < boxes.length; i++) {
      const b = boxes[i];
      if (!b || b.soft) continue;
      if (px > b.minX - OBSTACLE_MARGIN && px < b.maxX + OBSTACLE_MARGIN &&
          pz > b.minZ - OBSTACLE_MARGIN && pz < b.maxZ + OBSTACLE_MARGIN &&
          py > b.minY - 0.2 && py < b.maxY + OBSTACLE_MARGIN) {
        if (!best || b.maxY < best.maxY) best = b;
      }
    }
    return best;
  }

  /** 射线与 AABB 相交（slab 法），t∈(0,maxT] 内命中返回 true。 */
  function _rayHitsBox(ox, oy, oz, dx, dy, dz, b, maxT) {
    let t0 = 0, t1 = maxT;
    for (let ax = 0; ax < 3; ax++) {
      const o = ax === 0 ? ox : ax === 1 ? oy : oz;
      const d = ax === 0 ? dx : ax === 1 ? dy : dz;
      const mn = ax === 0 ? b.minX : ax === 1 ? b.minY : b.minZ;
      const mx = ax === 0 ? b.maxX : ax === 1 ? b.maxY : b.maxZ;
      if (Math.abs(d) < 1e-9) { if (o < mn || o > mx) return false; continue; }
      let a = (mn - o) / d, c = (mx - o) / d;
      if (a > c) { const t = a; a = c; c = t; }
      if (a > t0) t0 = a;
      if (c < t1) t1 = c;
      if (t0 > t1) return false;
    }
    return true;
  }

  /** 射线与 AABB 的最近命中距离（slab 法），maxT 内无命中返回 maxT。 */
  function _rayHitDist(ox, oy, oz, dx, dy, dz, b, maxT) {
    let t0 = 0, t1 = maxT;
    for (let ax = 0; ax < 3; ax++) {
      const o = ax === 0 ? ox : ax === 1 ? oy : oz;
      const d = ax === 0 ? dx : ax === 1 ? dy : dz;
      const mn = ax === 0 ? b.minX : ax === 1 ? b.minY : b.minZ;
      const mx = ax === 0 ? b.maxX : ax === 1 ? b.maxY : b.maxZ;
      if (Math.abs(d) < 1e-9) { if (o < mn || o > mx) return maxT; continue; }
      let a = (mn - o) / d, c = (mx - o) / d;
      if (a > c) { const t = a; a = c; c = t; }
      if (a > t0) t0 = a;
      if (c < t1) t1 = c;
      if (t0 > t1) return maxT;
    }
    return t0;
  }

  /** 候选机位近段视锥的连续遮挡量：每条射线按 (1 - 命中距离/检查距离) 累加。
   *  0 = 完全干净；越大说明近处被挡得越厉害（树冠糊脸会拿到接近上限的分数）。 */
  function _viewObstruction(boxes, px, py, pz, tx, ty, tz) {
    const vx = tx - px, vy = ty - py, vz = tz - pz;
    const len = Math.hypot(vx, vy, vz);
    if (len < 1e-3) return 0;
    const fx = vx / len, fy = vy / len, fz = vz / len;
    const hl = Math.hypot(fx, fz) || 1;
    const rx = -fz / hl, rz = fx / hl;         // 水平右向量
    const basePitch = Math.asin(Math.max(-1, Math.min(1, fy)));
    let total = 0;
    for (let a = 0; a < OBSTACLE_RAY_YAW.length; a++) {
      const cy = Math.cos(OBSTACLE_RAY_YAW[a]), sy = Math.sin(OBSTACLE_RAY_YAW[a]);
      for (let p = 0; p < OBSTACLE_RAY_PITCH.length; p++) {
        const pitch = basePitch + OBSTACLE_RAY_PITCH[p];
        const cp = Math.cos(pitch), sp = Math.sin(pitch);
        const hx = fx * cy + rx * sy, hz = fz * cy + rz * sy;
        const hl2 = Math.hypot(hx, hz) || 1;
        const dx = hx / hl2 * cp, dz = hz / hl2 * cp, dy = sp;
        let near = OBSTACLE_RAY_MAX;
        for (let i = 0; i < boxes.length; i++) {
          const b = boxes[i];
          if (!b) continue;
          const t = _rayHitDist(px, py, pz, dx, dy, dz, b, near);
          if (t < near) near = t;
        }
        if (near < OBSTACLE_RAY_MAX) total += 1 - near / OBSTACLE_RAY_MAX;
      }
    }
    return total;
  }

  /** 相机落在建筑盒内时的多候选避让；返回是否发生位移。 */
  function avoidObstacles() {
    if (!_obstacleProvider) return false;
    let boxes = null;
    try { boxes = _obstacleProvider(); } catch (err) { return false; }
    if (!boxes || !boxes.length) return false;
    const px0 = camera.position.x, py0 = camera.position.y, pz0 = camera.position.z;
    if (!_obstacleAt(boxes, px0, py0, pz0)) return false;

    const tx = orbitControls.target.x, ty = orbitControls.target.y, tz = orbitControls.target.z;
    const ox = px0 - tx, oy = py0 - ty, oz = pz0 - tz;
    const baseDist = Math.hypot(ox, oy, oz);
    /* 评分基准用向量量，不算角度（门禁禁止裸 atan2）：
     * 仰角 ≈ 视线单位向量的竖直分量；方位角 ≈ 水平单位向量点积。 */
    const baseElev = baseDist > 1e-6 ? -oy / baseDist : 0;
    const baseHD = Math.hypot(ox, oz) || 1;
    const baseHx = ox / baseHD, baseHz = oz / baseHD;

    const cands = [];
    /* ① 抬过裙楼：水平位置与环绕距离都不变，构图最接近原机位 */
    const low = _lowestObstacleAt(boxes, px0, py0, pz0);
    if (low) {
      for (const extra of [OBSTACLE_MARGIN, 8]) {
        const hy = low.maxY + extra;
        if (hy - py0 <= OBSTACLE_HOP_MAX &&
            !_obstacleAt(boxes, px0, hy, pz0, -OBSTACLE_SHRINK)) cands.push([px0, hy, pz0]);
      }
    }
    /* ② 沿视线朝目标回缩到第一个净空点 */
    if (baseDist > 1e-3) {
      for (let s = 0.5; s <= baseDist * 0.7; s += 0.5) {
        const k = s / baseDist;
        const qx = px0 - ox * k, qy = py0 - oy * k, qz = pz0 - oz * k;
        if (!_obstacleAt(boxes, qx, qy, qz)) { cands.push([qx, qy, qz]); break; }
      }
    }
    /* ③ 绕目标旋转（保持半径与高度） */
    for (let i = 0; i < OBSTACLE_ROT.length; i++) {
      const a = OBSTACLE_ROT[i];
      const c = Math.cos(a), s = Math.sin(a);
      const qx = tx + ox * c - oz * s, qz = tz + ox * s + oz * c;
      if (!_obstacleAt(boxes, qx, py0, qz)) cands.push([qx, py0, qz]);
    }

    let best = null, bestScore = Infinity;
    for (let i = 0; i < cands.length; i++) {
      const qx = cands[i][0], qy = cands[i][1], qz = cands[i][2];
      const d = Math.hypot(qx - tx, qy - ty, qz - tz);
      const elev = d > 1e-6 ? (ty - qy) / d : 0;
      const hd = Math.hypot(qx - tx, qz - tz) || 1;
      const yawDot = ((qx - tx) / hd) * baseHx + ((qz - tz) / hd) * baseHz;
      let score = Math.abs(d - baseDist) / Math.max(1, baseDist) * 30
        + Math.abs(elev - baseElev) * 40
        + (1 - yawDot) * 45;
      score += _viewObstruction(boxes, qx, qy, qz, tx, ty, tz) * 45;
      if (score < bestScore) { bestScore = score; best = cands[i]; }
    }
    if (best) {
      camera.position.set(best[0], best[1], best[2]);
      camera.lookAt(tx, ty, tz);
      return true;
    }

    /* ④ 兜底：没有候选落在楼外 → 沿最近立面外推 */
    let moved = false;
    for (let iter = 0; iter < OBSTACLE_MAX_ITER; iter++) {
      const px = camera.position.x, py = camera.position.y, pz = camera.position.z;
      const hit = _obstacleAt(boxes, px, py, pz);
      if (!hit) break;
      const dLeft = px - (hit.minX - OBSTACLE_MARGIN);
      const dRight = (hit.maxX + OBSTACLE_MARGIN) - px;
      const dNear = pz - (hit.minZ - OBSTACLE_MARGIN);
      const dFar = (hit.maxZ + OBSTACLE_MARGIN) - pz;
      const dRoof = (hit.maxY + OBSTACLE_MARGIN) - py;
      let bd = dLeft, axis = 0;
      if (dRight < bd) { bd = dRight; axis = 1; }
      if (dNear < bd) { bd = dNear; axis = 2; }
      if (dFar < bd) { bd = dFar; axis = 3; }
      if (dRoof < bd * 0.5) { bd = dRoof; axis = 4; }
      if (axis === 0) camera.position.x = hit.minX - OBSTACLE_MARGIN;
      else if (axis === 1) camera.position.x = hit.maxX + OBSTACLE_MARGIN;
      else if (axis === 2) camera.position.z = hit.minZ - OBSTACLE_MARGIN;
      else if (axis === 3) camera.position.z = hit.maxZ + OBSTACLE_MARGIN;
      else camera.position.y = hit.maxY + OBSTACLE_MARGIN;
      moved = true;
    }
    if (moved) camera.lookAt(tx, ty, tz);
    return moved;
  }

  function update(ego, roadGroup, now) {
    let ex = ego ? ego.x : 0;
    const ez = ego ? -(ego.y) : 0;
    const ehRaw = ego ? ego.heading || 0 : 0;
    const eg = ego ? ego.z || 0 : 0;
    const mapTargetX = ego && Number.isFinite(ego.mapViewTargetX) ? ego.mapViewTargetX : ex;
    const mapTargetZ = ego && Number.isFinite(ego.mapViewTargetY) ? -ego.mapViewTargetY : ez;
    const mapTargetY = ego && Number.isFinite(ego.mapViewTargetZ) ? ego.mapViewTargetZ : eg;
    const mapHeight = ego && Number.isFinite(ego.mapViewHeight) ? ego.mapViewHeight : 80;

    /* 帧间 dt（now 单位与渲染一致）；首帧 snap 到真值防漂移 */
    const tSec = (now != null && now > 0) ? now : 0;
    const dt = _camLastT > 0 ? Math.min(0.1, Math.max(0.001, tSec - _camLastT)) : 0.016;
    _camLastT = tSec;
    if (!_camInit) { _camSH = ehRaw; _camInit = true; }
    const alpha = 1 - Math.exp(-12 * dt);
    /* heading 最短角插值 */
    let dh = ehRaw - _camSH;
    while (dh > Math.PI) dh -= 2 * Math.PI;
    while (dh < -Math.PI) dh += 2 * Math.PI;
    _camSH += dh * alpha;
    const sEH = _camSH;

    // 流畅专题：原先这里每帧 const c = getCenter(roadGroup) 但 c 在所有
    // switch 分支里都被各自的 const c 覆盖，属于死代码 + 白算一次 Box3。
    // map/orbit 分支需要时各自调 getCenter（已走 SceneStore WeakMap 缓存）。
    let hasBBox = false;
    /* roadGroup 只在 roadHash 变化时重建。不要每帧 setFromObject 遍历整张
     * OSM 路网；郑东地图会把数百/数千个 tile mesh 的包围盒重复算 60 次/秒。 */
    if (roadGroup && roadGroup !== _roadBBoxOwner && roadGroup.children && roadGroup.children.length > 0) {
      _roadBBox.setFromObject(roadGroup);
      _roadBBoxOwner = roadGroup;
      hasBBox = isFinite(_roadBBox.min.x) && isFinite(_roadBBox.max.x);
    } else if (roadGroup === _roadBBoxOwner) {
      hasBBox = isFinite(_roadBBox.min.x) && isFinite(_roadBBox.max.x);
    }
    if (hasBBox) {
      const padding = 500;
      const minX = _roadBBox.min.x - padding;
      const maxX = _roadBBox.max.x + padding;
      if (ex < minX) ex = minX;
      else if (ex > maxX) ex = maxX;
    }

    const eh = sEH;
    // ENU (cos h, sin h) -> THREE (cos h, 0, -sin h); -forward points behind the rear bumper.
    const fwdX = Math.cos(eh);
    const fwdZ = -Math.sin(eh);
    switch (mode) {
      case 'chase': {
        // Keep the road vanishing point above the vehicle without turning
        // chase mode into a top-down map view.
        // 位置刚性锁定 ego 显示位姿（不做二次平滑，避免与 DeadReckon 相位差引发画面前后蹿动/顿挫）。
        // 在 B1 地库下沉高度平滑压低尾随高度，防止穿过顶梁；驶出敞口坡道后立即抬升至地面以上。
        const subBlend = Math.max(0, Math.min(1, (-3.2 - eg) / 1.0));
        const behind = 9 - 1.6 * subBlend, height = 3.0 - 0.95 * subBlend;
        camera.position.set(
          ex - fwdX * behind,
          eg + height,
          ez - fwdZ * behind
        );
        camera.lookAt(ex + fwdX * 4, eg + 1.05, ez + fwdZ * 4);
        break;
      }
      case 'top': {
        camera.position.set(ex, eg + 150, ez);
        camera.lookAt(ex, eg, ez);
        break;
      }
      case 'bev': {
        // 正交俯视：相机在 ego 正上方，看向 ego；up 设为 ego 前向在地面投影，
        // 使车头朝屏幕上方（heading-up）。高度 H 只影响 near/far，不改变投影比例。
        const H = 100;
        bevCamera.position.set(ex, eg + H, ez);
        bevCamera.up.set(fwdX, 0, fwdZ);
        bevCamera.lookAt(ex, eg, ez);
        break;
      }
      case 'driver': {
        camera.position.set(
          ex + fwdX * 1.0, eg + 1.5,
          ez + fwdZ * 1.0
        );
        camera.lookAt(ex + fwdX * 20, eg + 1.4, ez + fwdZ * 20);
        break;
      }
      case 'front': {
        camera.position.set(
          ex + fwdX * 8, eg + 2.0,
          ez + fwdZ * 8
        );
        camera.lookAt(ex, eg + 1.0, ez);
        break;
      }
      case 'map': {
        if (needsControlSnap || mapAutoFollow) {
          camera.position.set(mapTargetX, mapTargetY + mapHeight, mapTargetZ);
          orbitControls.target.set(mapTargetX, mapTargetY, mapTargetZ);
          camera.lookAt(mapTargetX, mapTargetY, mapTargetZ);
          needsControlSnap = false;
        }
        orbitControls.update();
        break;
      }
      case 'orbit': {
        if (needsControlSnap) {
          if (ego && Number.isFinite(ego.mapViewHeight)) {
            // 预览页（mapPreview.js 注入 map_view_* 字段）：定位到地图上方倾角俯视，
            // 保持水平偏置，避免垂直俯视 (0, -1, 0) 与 up (0, 1, 0) 平行引发 OrbitControls 万向节死锁。
            const offset = Math.max(30, mapHeight * 0.55);
            if (Number.isFinite(ego.mapViewDist)) {
              // 验收/低角度侧视：显式水平距离 + 偏航角（度），默认行为不变
              const yaw = (Number.isFinite(ego.mapViewYaw) ? ego.mapViewYaw : 45) * Math.PI / 180;
              camera.position.set(mapTargetX - ego.mapViewDist * Math.cos(yaw), // exempt: 相机环绕
                mapTargetY + mapHeight, mapTargetZ - ego.mapViewDist * Math.sin(yaw));
            } else {
              camera.position.set(mapTargetX - offset, mapTargetY + mapHeight, mapTargetZ - offset);
            }
            orbitControls.target.set(mapTargetX, mapTargetY, mapTargetZ);
            camera.lookAt(mapTargetX, mapTargetY, mapTargetZ);
          } else {
            orbitControls.target.set(ex, eg, ez);
          }
          needsControlSnap = false;
        } else if (_orbitPrevEgo) {
          // 按 ego 位移整体平移 target + 相机，保持用户既有的环绕半径/视角，
          // 同时让自由视角"跟随"移动中的车辆（否则车开出屏幕只剩空路）。
          const dx = ex - _orbitPrevEgo.x;
          const dy = eg - _orbitPrevEgo.y;
          const dz = ez - _orbitPrevEgo.z;
          if (Math.abs(dx) + Math.abs(dy) + Math.abs(dz) > 1e-6) {
            camera.position.x += dx;
            camera.position.y += dy;
            camera.position.z += dz;
            orbitControls.target.x += dx;
            orbitControls.target.y += dy;
            orbitControls.target.z += dz;
          }
        }
        _orbitPrevEgo = { x: ex, y: eg, z: ez };
        orbitControls.update();
        avoidObstacles();
        break;
      }
    }
  }

  function setMode(m) {
    if (['chase', 'top', 'driver', 'front', 'map', 'orbit', 'bev'].includes(m)) {
      mode = m;
      needsControlSnap = (mode === 'map' || mode === 'orbit');
      mapAutoFollow = (mode === 'map');
      // map 和 orbit 都复用 orbitControls（map 模式下禁用旋转）
      orbitControls.enabled = (mode === 'map' || mode === 'orbit');
      if (mode === 'map') {
        orbitControls.enableRotate = false;    // map 模式：只平移+缩放
      } else {
        orbitControls.enableRotate = true;     // orbit 模式：旋转+平移+缩放
      }
    }
  }

  /* 当前活动相机：BEV 模式用正交相机，其余用透视相机。渲染循环据此选择
   * 渲染相机（BEV 还应绕过透视专用的后处理 Composer）。 */
  function getActiveCamera() {
    return mode === 'bev' ? bevCamera : camera;
  }

  function isBev() {
    return mode === 'bev';
  }

  /* orbit 模式下切换左键动作：'rotate' 左键旋转 / 'pan' 左键平移。
   * 键盘切换（见 mapPreview.js），避免右键平移与浏览器上下文菜单冲突。 */
  function setOrbitLeftAction(action) {
    const mapMode = mode === 'map';
    // map 和 orbit 都复用 orbitControls，无需同时设置两个
    if (action === 'pan') {
      orbitControls.mouseButtons.LEFT = THREE.MOUSE.PAN;
    } else {
      orbitControls.mouseButtons.LEFT = THREE.MOUSE.ROTATE;
    }
    return mapMode ? 'map' : (action === 'pan' ? 'pan' : 'rotate');
  }

  /* 更新正交相机视锥：按画布宽高比与可视范围（userData.viewMeters）计算，
   * 使纵向始终覆盖 viewMeters 米、横向随比例扩展，俯视比例不拉伸。 */
  function resize(w, h) {
    const aspect = (h && h > 0) ? w / h : 1;
    const m = bevCamera.userData.viewMeters || 150;
    bevCamera.top = m / 2;
    bevCamera.bottom = -m / 2;
    bevCamera.left = -m * aspect / 2;
    bevCamera.right = m * aspect / 2;
    bevCamera.updateProjectionMatrix();
  }

  function reset(roadGroup) {
    // mapControls 已合并到 orbitControls，无需重复 reset
    needsControlSnap = (mode === 'map' || mode === 'orbit');
    mapAutoFollow = (mode === 'map');

    if (mode === 'chase' || mode === 'top' || mode === 'driver' || mode === 'front' || mode === 'map') {
      // B3 fix: 不再用路包围盒中心（10km 路→x=5000，车在 x≈50 时看空路），
      // 改为对准原点——车初始位置在原点附近，reset 后能看到车。
      camera.position.set(-10, 10, 0);
      camera.lookAt(0, 0, 0);
      orbitControls.target.set(0, 0, 0);
      orbitControls.update();
    }
  }

  return { camera, update, setMode, reset, getActiveCamera, isBev, resize, setOrbitLeftAction,
           setObstacleProvider };
}
