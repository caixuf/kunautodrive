import './bootstrap.js';
import { init3DScene, resize3D, update3D, setCameraMode, resetMapView, setOrbitLeftAction, togglePerfOverlay, scene3d } from './vis/main.js';
import { pickRoute, mapMetaText, shouldTogglePan, humanMapError } from './mapPreviewModel.js?v=20261219r3';
import { fetchJsonWithTimeout, humanFetchError } from './showcase/showcaseModel.js?v=20261219r3';
import { SCENE } from './vis/theme/tokens.js';
import { headingBetweenPoints, worldToThree } from './vis/math/Coord.js';
import { selectRoadsForPreview, selectBuildingsForPreview, isInternalRoad } from './vis/model/MapData.js';

function clonePoint(point) {
  return [Number(point[0] || 0), Number(point[1] || 0), Number(point[2] || 0)];
}

function appendPath(out, points) {
  for (const point of points || []) {
    const next = clonePoint(point);
    const prev = out[out.length - 1];
    if (!prev || Math.hypot(prev[0] - next[0], prev[1] - next[1], prev[2] - next[2]) > 1e-6) {
      out.push(next);
    }
  }
}

function chooseRouteSpine(road, laneDirection) {
  const lanes = Array.isArray(road.lanes) ? road.lanes : [];
  const candidates = lanes
    .filter((lane) => Array.isArray(lane.centerline) && lane.centerline.length >= 2)
    .filter((lane) => laneDirection == null || Number(lane.direction || 0) === Number(laneDirection))
    .sort((a, b) => Number(a.index || 0) - Number(b.index || 0));
  if (candidates.length) return candidates[0].centerline;
  if (Array.isArray(road.centerline) && road.centerline.length >= 2) return road.centerline;
  if (Array.isArray(road.nodes) && road.nodes.length >= 2) return road.nodes;
  return [];
}

function buildRoutePath(map, route) {
  const roadMap = new Map((map.roads || []).map((road) => [road.id, road]));
  const routePath = [];
  const chain = route && Array.isArray(route.road_chain) ? route.road_chain : [];
  const laneDirection = route && route.lane_direction != null ? route.lane_direction : null;
  for (const roadId of chain) {
    const road = roadMap.get(roadId);
    if (!road) continue;
    appendPath(routePath, chooseRouteSpine(road, laneDirection));
  }
  return routePath;
}

/* orbit 模式左键动作切换：按 P / Space 在 旋转 ↔ 平移 间切换，
 * 避免右键平移与浏览器上下文菜单冲突。 */
let _orbitLeftMode = 'rotate';
function _applyOrbitMode(hint, panBtn) {
  setOrbitLeftAction(_orbitLeftMode);
  if (hint) {
    hint.textContent = _orbitLeftMode === 'pan'
      ? '左键平移 · 滚轮缩放（按 P/Space 切回旋转）'
      : '左键旋转 · 滚轮缩放（按 P/Space 切换平移）';
  }
  if (panBtn) panBtn.setAttribute('aria-pressed', String(_orbitLeftMode === 'pan'));
}
function initOrbitModeSwitch(hint, panBtn) {
  const toggle = () => {
    _orbitLeftMode = _orbitLeftMode === 'pan' ? 'rotate' : 'pan';
    _applyOrbitMode(hint, panBtn);
  };
  window.addEventListener('keydown', function (event) {
    // repeat / Ctrl+P 等组合键 / 输入框 / Space 激活按钮都不吞（纯函数判定，门禁覆盖）。
    if (!shouldTogglePan({
      key: event.key, repeat: event.repeat,
      ctrlKey: event.ctrlKey, metaKey: event.metaKey, altKey: event.altKey,
      targetTag: event.target && event.target.tagName,
    })) return;
    event.preventDefault();
    toggle();
  });
  if (panBtn) panBtn.addEventListener('click', toggle);
  _applyOrbitMode(hint, panBtn);
}

/* 城市核心取景：有真实 OSM 建筑时，相机聚焦到建筑密集区（= 城市核心），
 * 而不是整条 route 的 5km 跨度（含大片郊区/高速走廊，画面显得空旷稀疏）。
 * 用每栋建筑的 footprint 质心（无 footprint 用 x/y）算 bbox；heading 固定 0
 * （城市俯视不随某条路的方向倾斜）。无建筑（旧地图/程序化）回退 route 取景。 */
function buildingFocus(buildings) {
  const pts = [];
  for (const b of buildings) {
    const fp = Array.isArray(b.footprint) ? b.footprint : null;
    if (fp && fp.length) {
      let cx = 0, cy = 0;
      for (const p of fp) { cx += p[0]; cy += p[1]; }
      pts.push([cx / fp.length, cy / fp.length, 0]);
    } else {
      pts.push([b.x || 0, b.y || 0, 0]);
    }
  }
  const rf = routeFocus(pts);
  return { ...rf, heading: 0, height: Math.max(90, Math.min(220, rf.height * 0.65)) };
}

function routeFocus(path) {
  if (!path.length) {
    return { centerX: 0, centerY: 0, centerZ: 0, heading: 0, height: 80 };
  }
  let minX = path[0][0], maxX = path[0][0];
  let minY = path[0][1], maxY = path[0][1];
  let minZ = path[0][2] || 0, maxZ = path[0][2] || 0;
  for (const point of path) {
    minX = Math.min(minX, point[0]); maxX = Math.max(maxX, point[0]);
    minY = Math.min(minY, point[1]); maxY = Math.max(maxY, point[1]);
    minZ = Math.min(minZ, point[2] || 0); maxZ = Math.max(maxZ, point[2] || 0);
  }
  const first = path[0];
  const second = path[1] || first;
  const heading = headingBetweenPoints(
    Number(first[0] || 0), Number(first[1] || 0),
    Number(second[0] || 0), Number(second[1] || 0),
  );
  const span = Math.max(maxX - minX, maxY - minY);
  return {
    centerX: (minX + maxX) / 2,
    centerY: (minY + maxY) / 2,
    centerZ: (minZ + maxZ) / 2,
    heading: Number.isFinite(heading) ? heading : 0,
    height: Math.max(80, Math.min(380, span * 0.72)),
  };
}

function extentFocus(edges) {
  let minX = Infinity, maxX = -Infinity;
  let minY = Infinity, maxY = -Infinity;
  let minZ = Infinity, maxZ = -Infinity;
  for (const edge of edges || []) {
    for (const point of edge.nodes || []) {
      if (Array.isArray(point) && point.length >= 2) {
        const x = Number(point[0] || 0);
        const y = Number(point[1] || 0);
        const z = Number(point[2] || 0);
        minX = Math.min(minX, x); maxX = Math.max(maxX, x);
        minY = Math.min(minY, y); maxY = Math.max(maxY, y);
        minZ = Math.min(minZ, z); maxZ = Math.max(maxZ, z);
      }
    }
  }
  if (!Number.isFinite(minX)) {
    return { centerX: 0, centerY: 0, centerZ: 0, heading: 0, height: 80 };
  }
  const span = Math.max(maxX - minX, maxY - minY);
  return {
    centerX: (minX + maxX) / 2,
    centerY: (minY + maxY) / 2,
    centerZ: (minZ + maxZ) / 2,
    heading: 0,
    height: Math.max(80, Math.min(450, span * 0.72)),
  };
}

function snapPointToEdges(edges, laneData, routeIds, cx, cy, cz, fallbackHeading) {
  const searchPool = (filterFn) => {
    let bestD2 = Infinity;
    let best = null;
    for (const edge of edges || []) {
      if (!edge || edge.tunnel || !filterFn(edge)) continue;
      const rawLanes = laneData && (laneData[edge.name] || laneData[edge.id]);
      const candidates = Array.isArray(rawLanes) && rawLanes.length
        ? rawLanes.map((l) => ({ pts: l.centerline, dir: Number(l.direction) === -1 ? -1 : 1 }))
        : [{ pts: edge.nodes, dir: 1 }];
      for (const cand of candidates) {
        const nodes = cand.pts;
        if (!Array.isArray(nodes) || nodes.length < 2) continue;
        const lastIdx = nodes.length - 1;
        for (let i = 1; i <= lastIdx; i++) {
          const a = nodes[i - 1], b = nodes[i];
          if (!Array.isArray(a) || !Array.isArray(b)) continue;
          const ax = Number(a[0]) || 0, ay = Number(a[1]) || 0, az = Number(a[2]) || 0;
          const bx = Number(b[0]) || 0, by = Number(b[1]) || 0, bz = Number(b[2]) || 0;
          const abx = bx - ax, aby = by - ay;
          const len2 = abx * abx + aby * aby;
          if (len2 < 1e-6) continue;
          const tMin = i === 1 ? 0.25 : 0;
          const tMax = i === lastIdx ? 0.75 : 1;
          const t = Math.max(tMin, Math.min(tMax, ((cx - ax) * abx + (cy - ay) * aby) / len2));
          const px = ax + abx * t, py = ay + aby * t, pz = az + (bz - az) * t;
          const d2 = (cx - px) * (cx - px) + (cy - py) * (cy - py);
          if (d2 < bestD2) {
            bestD2 = d2;
            const h = cand.dir === -1
              ? headingBetweenPoints(bx, by, ax, ay)
              : headingBetweenPoints(ax, ay, bx, by);
            best = { x: px, y: py, z: pz, heading: Number.isFinite(h) ? h : fallbackHeading, d2 };
          }
        }
      }
    }
    return best;
  };

  if (routeIds && routeIds.size) {
    const onRoute = searchPool((e) => routeIds.has(e.name) || routeIds.has(String(e.id)));
    if (onRoute && onRoute.d2 <= 400 * 400) return onRoute;
  }
  const onMain = searchPool((e) => (Number(e.length_m || e.length) || 0) >= 35);
  if (onMain && onMain.d2 <= 350 * 350) return onMain;
  const anyRoad = searchPool(() => true);
  if (anyRoad && anyRoad.d2 <= 350 * 350) return anyRoad;
  return { x: cx, y: cy, z: cz, heading: fallbackHeading };
}

const _qs = new URLSearchParams(typeof location !== 'undefined' ? location.search : '');

function toTopo(map, routes, routeId) {
  const route = routes.find((item) => item.id === routeId);
  /* 小地图保持全量；超大地图由 selectRoadsForPreview 保留路线及其 250m
   * 走廊，避免把整张城市路网一次性作为高精度 3D 细节。route 仍用于取景与轨迹线。
   * SUMO 路口内部 connector（road_j*）只服务导航拓扑，预览同样不渲染为普通道路。 */
  const roads = selectRoadsForPreview(map.roads || [], route)
    .filter((road) => !isInternalRoad(road));
  const routePath = buildRoutePath(map, route || {});
  const edges = roads.map((road, index) => {
    const lanes = Array.isArray(road.lanes) ? road.lanes : [];
    const nodes = (road.centerline || road.nodes || []).map((point) => [
      point[0] || 0, point[1] || 0, point[2] || 0,
    ]);
    let len = Number(road.length_m) || 0;
    if (len <= 0 && nodes.length >= 2) {
      for (let i = 1; i < nodes.length; i++) {
        len += Math.hypot(nodes[i][0] - nodes[i - 1][0], nodes[i][1] - nodes[i - 1][1]);
      }
    }
    return {
      id: road.id || index,
      name: road.id || `road_${index}`,
      type: road.type || 'road',
      lanes: lanes.length || road.lanes || 2,
      lane_width: lanes[0] && lanes[0].width ? lanes[0].width : 3.5,
      length: len,
      length_m: len,
      nodes,
      oneway: road.oneway === true,
      speed_limit: road.speed_limit,
      bridge: road.bridge != null && road.bridge !== false,
      tunnel: road.tunnel != null && road.tunnel !== false,
      detail: road.detail || 'high',
    };
  });
  /* 取景优先级：
   * 1. 真实 OSM 建筑密集区（城市核心视觉效果最优）；
   * 2. 选定路线 routePath（按路线跨度取景）；
   * 3. 全道路拓扑外包盒 extentFocus（无建筑且无路线时的自适应全局居中，绝不黑屏漂移至 (0,0)）。 */
  const laneData = {};
  for (const road of (map.roads || [])) {
    if (road && road.id && Array.isArray(road.lanes) && road.lanes.length) {
      laneData[road.id] = road.lanes;
    }
  }
  const corridorBuildings = selectBuildingsForPreview(
    Array.isArray(map.buildings) ? map.buildings : [], roads);
  let focus;
  const cxParam = _qs.get('cx') != null ? Number(_qs.get('cx')) : NaN;
  const cyParam = _qs.get('cy') != null ? Number(_qs.get('cy')) : NaN;
  const focusParam = _qs.get('focus');
  if (Number.isFinite(cxParam) && Number.isFinite(cyParam)) {
    const hParam = Number(_qs.get('h'));
    focus = {
      centerX: cxParam,
      centerY: cyParam,
      centerZ: 0,
      heading: 0,
      height: Number.isFinite(hParam) && hParam > 0 ? hParam : 35,
    };
  } else if (focusParam === 'viaduct') {
    /* 立体结构验收取景：对准高架/匝道（bridge 或 z>=1.5 的路段）的外包盒，
     * 低高度斜视，避免整图俯视时 9m 高架只剩几像素。 */
    const elevated = edges.filter((e) => e.bridge || e.nodes.some((n) => (n[2] || 0) >= 1.5));
    const pts = [];
    for (const e of elevated) for (const n of e.nodes) pts.push([n[0], n[1], n[2] || 0]);
    if (pts.length) {
      const rf = routeFocus(pts);
      const hParam = Number(_qs.get('h'));
      focus = { ...rf, heading: 0, height: Number.isFinite(hParam) && hParam > 0 ? hParam : 90 };
    }
  }
  if (focus) {
    /* focus=viaduct 已确定取景 */
  } else if (corridorBuildings.length) {
    focus = buildingFocus(corridorBuildings);
  } else if (routePath && routePath.length) {
    focus = routeFocus(routePath);
  } else {
    focus = extentFocus(edges);
  }
  const routeIds = new Set(Array.isArray(route?.road_chain) ? route.road_chain.map(String) : []);
  const egoPose = snapPointToEdges(edges, laneData, routeIds, focus.centerX, focus.centerY, focus.centerZ, focus.heading);
  const first = routePath[0] || (edges[0] && edges[0].nodes[0] ? edges[0].nodes[0] : [0, 0, 0]);
  /* P1 路口渠化：map.json 的 junctions[]（fork + connecting_roads[].turn）
   * 透传给 ConnectorView 画转向导流线/按来车归属停止线；无数据时几何兜底。
   * 字段名必须叫 map_junctions 而不是 junctions——junctions 是 {x,y,z,radius}
   * 路口中心格式（JunctionDetect 数据层优先消费），fork 记录没有 x/y/z，
   * 若同名传入会被当成 843 个位于 (0,0) 的路口中心，预览渲染全崩。 */
  const mapJunctions = Array.isArray(map.junctions) ? map.junctions : [];
  let renderEdges = edges;
  if (edges.length > 3500) {
    const nearR2 = 1500 * 1500;
    const artR2 = 3000 * 3000;
    const artTypes = new Set(['motorway', 'trunk', 'primary', 'highway', 'motorway_link', 'trunk_link']);
    renderEdges = edges.filter((e) => {
      if (routeIds.has(String(e.name)) || routeIds.has(String(e.id))) return true;
      const nodes = e.nodes;
      if (!Array.isArray(nodes) || nodes.length === 0) return false;
      const p0 = nodes[0];
      const pm = nodes[nodes.length >> 1];
      const p1 = nodes[nodes.length - 1];
      const dEgo2 = Math.min(
        (p0[0] - egoPose.x) ** 2 + (p0[1] - egoPose.y) ** 2,
        (pm[0] - egoPose.x) ** 2 + (pm[1] - egoPose.y) ** 2,
        (p1[0] - egoPose.x) ** 2 + (p1[1] - egoPose.y) ** 2,
      );
      if (dEgo2 <= nearR2) return true;
      const dFoc2 = (pm[0] - focus.centerX) ** 2 + (pm[1] - focus.centerY) ** 2;
      if (dFoc2 <= nearR2) return true;
      if (dEgo2 <= artR2 && artTypes.has(String(e.type || '').toLowerCase())) return true;
      return false;
    });
  }
  const roadNetwork = {
    edges: renderEdges,
    map_junctions: mapJunctions,
    lane_data: laneData,
    focus_x: egoPose.x,
    focus_y: egoPose.y,
  };
  if (Array.isArray(map.landuse)) {
    roadNetwork.landuse = map.landuse;
  } else if (edges.length > 2500) {
    const [fx, , fz] = worldToThree(egoPose.x, egoPose.y, 0);
    const r = 460;
    roadNetwork.landuse = [[[fx - r, fz - r], [fx + r, fz - r], [fx + r, fz + r], [fx - r, fz + r]]];
  }
  return {_previewCounts: { roads: renderEdges.length, buildings: corridorBuildings.length },
    _previewRoutePath: routePath,
    metrics: {scene: {
    t_us: 0,
    lighting: 'day',
    /* OSM 真实建筑（单源真相）：透传 map.buildings[]（footprint/height），
     * 与 live showcase 路径（sceneAdapter.js）一致。SceneDirector 读取
     * frame.buildings → rn.buildings → BuildingView 按真实轮廓挤出。
     * 仅保留选中路网走廊内的建筑，防数万栋全城楼进渲染。
     * 不传则 BuildingView 回退到程序化天际线（hash 随机盒体，看起来"胡来"）。 */
    buildings: corridorBuildings,
    road_network: roadNetwork,
    ego: {type: 'ego', id: 0, x: egoPose.x, y: egoPose.y, z: egoPose.z,
      heading: egoPose.heading, speed: 0, vx: 0, vy: 0, length: 4.6, width: 2,
      map_view_height: focus.height,
      map_view_dist: Number(_qs.get('d')) > 0 ? Number(_qs.get('d')) : undefined,
      map_view_yaw: _qs.get('yaw') != null ? Number(_qs.get('yaw')) : undefined,
      map_view_target_x: egoPose.x,
      map_view_target_y: egoPose.y,
      map_view_target_z: egoPose.z,
      route_anchor_x: first[0],
      route_anchor_y: first[1]},
    trajectory_path: routePath.map((point) => [point[0], point[1], point[2] || 0]),
    entities: [],
  }}};
}

/* 选定路线高亮光带 + 取景中心圆环（本页自绘，不依赖规划轨迹的 64 点裁剪）：
 * 图例写什么画面就有什么——青色光带沿整条路线，橙色圆环标取景中心，
 * 与绿色点状树木在颜色和形状上都可区分。 */
let _routeHighlight = null;
function drawRouteHighlight(routePath, focus) {
  const THREE = window.THREE;
  if (!THREE || !scene3d) return;
  if (_routeHighlight) {
    scene3d.remove(_routeHighlight);
    _routeHighlight.traverse((o) => {
      if (o.geometry) o.geometry.dispose();
      if (o.material) o.material.dispose();
    });
    _routeHighlight = null;
  }
  const group = new THREE.Group();
  group.name = 'map-preview-route-highlight';
  const pts = (routePath || []).filter((pt) => Array.isArray(pt) && pt.length >= 2);
  if (pts.length >= 2) {
    const halfW = 2.2;   // 光带半宽（m），俯视下清晰可见又不盖住道路
    const positions = [];
    const indices = [];
    for (let i = 0; i < pts.length; i++) {
      const prev = pts[Math.max(0, i - 1)];
      const next = pts[Math.min(pts.length - 1, i + 1)];
      let dx = next[0] - prev[0];
      let dy = next[1] - prev[1];
      const len = Math.hypot(dx, dy) || 1;
      dx /= len; dy /= len;
      const [lx, , lz] = worldToThree(pts[i][0] - dy * halfW, pts[i][1] + dx * halfW, 0);
      const [rx, , rz] = worldToThree(pts[i][0] + dy * halfW, pts[i][1] - dx * halfW, 0);
      // 高程跟路线走：高架段光带贴在桥面上方，不被桥面遮住；无 z 回退地面 0.55。
      const z = Number.isFinite(Number(pts[i][2])) ? Number(pts[i][2]) : 0;
      positions.push(lx, z + 0.55, lz, rx, z + 0.55, rz);
      if (i > 0) {
        const a = (i - 1) * 2;
        indices.push(a, a + 1, a + 2, a + 1, a + 3, a + 2);
      }
    }
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.Float32BufferAttribute(positions, 3));
    geo.setIndex(indices);
    const ribbon = new THREE.Mesh(geo, new THREE.MeshBasicMaterial({
      color: SCENE.parkingBox, transparent: true, opacity: 0.55,
      depthWrite: false, side: THREE.DoubleSide,
    }));
    ribbon.renderOrder = 40;
    group.add(ribbon);
  }
  if (focus && Number.isFinite(focus.x) && Number.isFinite(focus.y)) {
    const [fx, , fz] = worldToThree(focus.x, focus.y, 0);
    const ring = new THREE.Mesh(
      new THREE.RingGeometry(7, 9.5, 48),
      new THREE.MeshBasicMaterial({
        color: SCENE.cutinChevron, transparent: true, opacity: 0.95,
        depthWrite: false, side: THREE.DoubleSide,
      }));
    ring.rotation.x = -Math.PI / 2;
    const focusZ = Number.isFinite(Number(focus.z)) ? Number(focus.z) : 0;
    ring.position.set(fx, focusZ + 0.7, fz);
    ring.renderOrder = 41;
    group.add(ring);
    const dot = new THREE.Mesh(
      new THREE.CircleGeometry(1.6, 24),
      new THREE.MeshBasicMaterial({ color: SCENE.cutinChevron, depthWrite: false, side: THREE.DoubleSide }));
    dot.rotation.x = -Math.PI / 2;
    dot.position.set(fx, focusZ + 0.7, fz);
    dot.renderOrder = 41;
    group.add(dot);
  }
  scene3d.add(group);
  _routeHighlight = group;
}

async function boot() {
  const params = new URLSearchParams(location.search);
  const mapId = params.get('map') || 'city_ring';
  const routeId = params.get('route') || 'main';
  const msg = document.getElementById('msg');
  const msgText = document.getElementById('msg-text');
  const msgSpinner = document.getElementById('msg-spinner');
  const msgRetry = document.getElementById('msg-retry');
  const title = document.getElementById('hud-title');
  const meta = document.getElementById('hud-meta');
  const resetBtn = document.getElementById('reset-view');
  const panBtn = document.getElementById('pan-toggle');
  const statsBtn = document.getElementById('stats-toggle');
  const zoomInBtn = document.getElementById('zoom-in');
  const zoomOutBtn = document.getElementById('zoom-out');
  const hint = document.getElementById('hint');
  const setMsg = (text, isError) => {
    if (!msg) return;
    if (msgText) msgText.textContent = text;
    msg.classList.toggle('error', !!isError);
    if (msgSpinner) msgSpinner.style.display = isError ? 'none' : 'block';
    if (msgRetry) msgRetry.style.display = isError ? 'inline-block' : 'none';
    msg.style.display = text ? 'flex' : 'none';
  };
  if (title) title.textContent = 'OSM 地图预览 · ' + mapId;
  // 接线只做一次；重试只重拉地图，不 reload、不重复绑监听。
  if (!boot._wired) {
    boot._wired = true;
    if (msgRetry) msgRetry.addEventListener('click', () => boot());
    if (resetBtn) resetBtn.addEventListener('click', () => resetMapView());
    // 缩放按钮（触控可用）：向 canvas 派发滚轮事件，走 OrbitControls 同一路径。
    const zoom = (deltaY) => {
      const canvas = document.getElementById('scene3d-canvas');
      if (canvas) canvas.dispatchEvent(new WheelEvent('wheel', {
        deltaY, bubbles: true, cancelable: true,
      }));
    };
    if (zoomInBtn) zoomInBtn.addEventListener('click', () => zoom(-240));
    if (zoomOutBtn) zoomOutBtn.addEventListener('click', () => zoom(240));
  }
  try {
    const canvas = document.getElementById('scene3d-canvas');
    if (!canvas || typeof canvas.getContext !== 'function') {
      throw new Error('3D canvas unavailable');
    }
    if (!init3DScene(canvas)) {
      throw new Error('WebGL renderer initialization failed');
    }
    // StatsView 浮层收敛（D3/V-C8 登记）：本页默认隐藏，按钮显式开关。
    // 接线放在拉地图之前：地图加载失败时平移/性能按钮也不能是死的。
    const stats = document.getElementById('stats-view');
    if (stats) stats.style.display = 'none';
    if (!boot._controlsWired) {
      boot._controlsWired = true;
      if (statsBtn) {
        statsBtn.addEventListener('click', () => {
          statsBtn.setAttribute('aria-pressed', String(togglePerfOverlay()));
        });
      }
      initOrbitModeSwitch(hint, panBtn);
    }
    setMsg('加载地图 ' + mapId + '…', false);
    // 超时覆盖 body 读完（与展厅共用 fetchJsonWithTimeout）：慢滴/半开
    // 响应同样被 abort，不会把加载卡永久钉住。
    const result = await fetchJsonWithTimeout(fetch, '/api/map/preview', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({map: mapId}),
      cache: 'no-store',
    }, 45000, '地图');
    if (!result || !result.ok) {
      throw new Error((result && result.error) || '地图加载失败，请确认 flowmond 已启动后重试。');
    }
    if (!result.map || !Array.isArray(result.map.roads)) {
      throw new Error(`地图「${mapId}」数据为空或格式异常，无法预览；请确认地图文件完整后重试。`);
    }
    const availableRoutes = result.routes && Array.isArray(result.routes.routes) ? result.routes.routes : [];
    const { route, fellBack } = pickRoute(availableRoutes, routeId);
    const activeRouteId = route ? route.id : routeId;
    const topo = toTopo(result.map, availableRoutes, activeRouteId);
    if (meta) {
      meta.textContent = mapMetaText({
        route, routeId, fellBack, map: result.map,
        renderCounts: topo._previewCounts,
      });
    }
    let topologyError = null;
    if (params.get('topology') === '1') {
      try {
        // 同样带超时（body 读完为止）：接口挂起时不能把整页钉在加载卡上。
        const topoData = await fetchJsonWithTimeout(fetch, '/api/topology',
          { cache: 'no-store' }, 15000, '实时位置');
        if (topoData) {
          const simScene = topoData && topoData.metrics && topoData.metrics.scene;
          if (simScene) {
            if (simScene.ego) {
              const egoZ = simScene.ego.z != null ? Number(simScene.ego.z) : 6.0;
              const egoX = Number(simScene.ego.x) || 0;
              const egoY = Number(simScene.ego.y) || 0;
              const hVal = Number(params.get('h')) || topo.metrics.scene.ego.map_view_height || 35;
              const dVal = Number(params.get('d')) || topo.metrics.scene.ego.map_view_dist;
              const yawVal = params.get('yaw') != null ? Number(params.get('yaw')) : topo.metrics.scene.ego.map_view_yaw;
              const targetX = Number(params.get('cx')) || egoX;
              const targetY = Number(params.get('cy')) || egoY;
              topo.metrics.scene.ego = {
                ...topo.metrics.scene.ego,
                ...simScene.ego,
                z: egoZ,
                map_view_height: hVal,
                map_view_dist: dVal,
                map_view_yaw: yawVal,
                map_view_target_x: targetX,
                map_view_target_y: targetY,
                map_view_target_z: egoZ,
              };
            }
            if (Array.isArray(simScene.entities) && simScene.entities.length > 0) {
              topo.metrics.scene.entities = simScene.entities;
            }
            if (Array.isArray(simScene.trajectory_path) && simScene.trajectory_path.length > 0) {
              topo.metrics.scene.trajectory_path = simScene.trajectory_path;
            }
            if (Array.isArray(simScene.perception_entities) && simScene.perception_entities.length > 0) {
              topo.metrics.scene.perception_entities = simScene.perception_entities;
            }
          }
        }
      } catch (err) {
        topologyError = err;
        console.warn('[map-preview] topology overlay load failed:', err);
      }
    }
    update3D(topo);
    const ego = topo.metrics.scene.ego;
    drawRouteHighlight(topo._previewRoutePath, {
      x: ego.map_view_target_x, y: ego.map_view_target_y,
      z: ego.map_view_target_z,
    });
    const cameraMode = params.get('mode') || 'orbit';
    setCameraMode(cameraMode);
    resetMapView();
    resize3D();
    if (topologyError) {
      // 地图本身已正常显示，只明示实时位置没拉到，并给重试入口，
      // 不永停加载卡、也不假装全部成功。
      setMsg('地图已显示，但' + humanFetchError(topologyError, '实时位置')
        + '。可点重试重新拉取。', true);
    } else {
      setMsg('', false);
    }
  } catch (error) {
    setMsg(`预览失败：${humanMapError(error, mapId)}`, true);
    if (meta) meta.textContent = '地图数据未加载，3D 区为空。修复后点重试。';
    console.error('[map-preview]', error);
  }
}

export { toTopo, buildRoutePath, routeFocus, buildingFocus, extentFocus };

if (typeof window !== 'undefined' && document.getElementById('scene3d-canvas')) {
  window.addEventListener('resize', resize3D);
  boot();
}
