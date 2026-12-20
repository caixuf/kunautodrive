/** MapData.js — OSM 权威地图一次性加载（P2 车道级渲染数据通道）
 *
 * live 仪表盘路径问题：scene/frame 每帧只带 road 级 road_network（lane 几何
 * ~590KB + junctions ~382KB 不适合 20Hz 透传）。车道级 lanes/junctions 由本
 * 模块按 scenario_name 经既有 POST /api/map/preview（gzip 静态服务）拉一次
 * 并缓存，由 SceneDirector 注入 roadNetwork（map_junctions / lane_data）。
 *
 * 数据到达会改变 roadNetworkHash（含注入标志位）→ 恰好触发一次 view 重建；
 * 非 OSM 场景 C 端检查 maps/<id>/map.json 不存在 → 拉取失败冷却，走启发式兜底
 * （f3fd00d 动态地图发现后 resolveMapId 不再本地判 null，零回归）。
 */

/* scenario_name 与 map 目录名不一致的别名表 */
const ALIAS = { osm_city_map: 'osm_test' };

/* 严格数字（全 V-C7 面同一口径）：只接受真数字与非空数字串。
 * null/true/''/对象一律 NaN——Number(null)=0、Number(true)=1 曾让
 * 坏坐标落到原点/1m 处冒充真数据。 */
function _strictNum(v) {
  if (typeof v === 'number') return Number.isFinite(v) ? v : NaN;
  if (typeof v === 'string' && v.trim() !== '') {
    const n = Number(v);
    return Number.isFinite(n) ? n : NaN;
  }
  return NaN;
}
/* 坐标量级上界（R3 防格爆炸）：ENU 本地坐标正常在百 km 级，
 * 1e6 m 已极宽容；超界点整点丢弃。旧版 1e12 坐标进走廊网格
 * addSeg 按包围盒逐格填，单段就能把 Map 撑爆/卡死主线程。 */
export const MAP_COORD_LIMIT_M = 1e6;
function _strictPoint(p) {
  if (!Array.isArray(p)) return null;
  const x = _strictNum(p[0]), y = _strictNum(p[1]);
  if (!Number.isFinite(x) || !Number.isFinite(y)) return null;
  if (Math.abs(x) > MAP_COORD_LIMIT_M || Math.abs(y) > MAP_COORD_LIMIT_M) return null;
  const z = _strictNum(p[2]);
  return [x, y, Number.isFinite(z) && Math.abs(z) <= 1e5 ? z : 0];
}
function _coordInRange(x, y) {
  return Number.isFinite(x) && Number.isFinite(y) &&
    Math.abs(x) <= MAP_COORD_LIMIT_M && Math.abs(y) <= MAP_COORD_LIMIT_M;
}

let _loadedMapId = null;   // 已成功加载的 map id
let _inflight = false;     // 有 fetch 进行中
let _fetchToken = 0;       // 请求代次：切场景/setMapData 后旧响应不许覆盖新数据
let _inflightId = null;    // 进行中请求的目标 map id
/* 拉取失败冷却（替代旧版永久 _failed）：失败后冷却期内不再重试（防 404 刷请求），
 * 冷却过后自动重试——服务器短暂不可用 / CWD 未就绪等瞬时故障可自行恢复，
 * 不再永久回退到"无 lanes → 路居中左缘 → 全图左偏"。 */
const RETRY_COOLDOWN_MS = 5000;
let _failedAt = new Map();  // mapId -> 上次失败时间戳
let _data = null;          // {junctions: Array, laneData: {roadId: lanes[]}}
let _mapFetchError = null; // {mapId, code, message, at} 最近地图拉取/构建失败（徽标消费）
export const MAP_FETCH_TIMEOUT_MS = 15000;
export function getMapDataFetchError(mapId) {
  if (mapId !== undefined && (!_mapFetchError || _mapFetchError.mapId !== mapId)) return null;
  return _mapFetchError;
}
function _noteMapError(mapId, code, message) {
  _mapFetchError = { mapId: mapId || '', code, message: String(message || ''), at: Date.now() };
}
/* 带超时的 fetch+json（R4 超时覆盖 body）：旧版 _fetchWithTimeout
 * 在响应头到达时就 finally 清计时器，r.json() 读 body 阶段挂起
 * 永不超时、_inflight 永不释放。现 fetch 与 body 解析同在一个
 * 超时窗内：AbortController 中止底层请求，Promise.race 保证
 * 即便宿主 json() 不响应 abort 信号也在时限内 reject
 * FETCH_TIMEOUT。HTTP 非 2xx 抛带 code 的错误（HTTP_<status>），
 * 调用方统一记诊断，不许静默回 null。 */
export function fetchMapJsonWithTimeout(url, opts, timeoutMs = MAP_FETCH_TIMEOUT_MS) {
  if (typeof globalThis.fetch !== 'function') {
    const err = new Error('fetch 不可用（无网络宿主）');
    err.code = 'FETCH_UNSUPPORTED';
    return Promise.reject(err);
  }
  const controller = (typeof globalThis.AbortController !== 'undefined')
    ? new globalThis.AbortController() : null;
  let timer = null;
  const timeout = new Promise((_, reject) => {
    timer = setTimeout(() => {
      if (controller) { try { controller.abort(); } catch { /* 忽略 */ } }
      const err = new Error('地图拉取超时（' + timeoutMs + 'ms，含响应体读取）');
      err.code = 'FETCH_TIMEOUT';
      reject(err);
    }, timeoutMs);
  });
  const work = Promise.resolve()
    .then(() => globalThis.fetch(url,
      controller ? { ...opts, signal: controller.signal } : opts))
    .then((r) => {
      if (!r || !r.ok) {
        const err = new Error('地图接口返回 ' + (r ? r.status : '无响应'));
        err.code = 'HTTP_' + (r ? r.status : 'NO_RESPONSE');
        throw err;
      }
      return r.json();
    });
  return Promise.race([work, timeout])
    .finally(() => { if (timer) clearTimeout(timer); });
}
function _fetchErrorCode(err) {
  if (err && err.code) return err.code;
  if (err && err.name === 'AbortError') return 'FETCH_TIMEOUT';
  return 'FETCH_FAILED';
}
function _clearMapError(mapId) {
  if (_mapFetchError && _mapFetchError.mapId === mapId) _mapFetchError = null;
}

const LARGE_MAP_ROAD_LIMIT = 50000;
const PREVIEW_CORRIDOR_CELL_M = 800;   // 扩大走廊范围至 800m，显示更多远处道路细节
const BUILDING_CORRIDOR_M = 800;       // 建筑也保留至 800m 走廊内

/** SUMO 内部连接器在 map_compiler 后可能没有 sumo_id，road_j 前缀是当前
 * 编译产物保留下来的稳定语义。connector 仍进入 laneData 供导航消费，
 * 但绝不能进入可见道路 edges。 */
export function isInternalRoad(road) {
  return !!road && (road.internal === true ||
    (road.sumo_id && String(road.sumo_id).startsWith(':')) ||
    String(road.id || '').startsWith('road_j'));
}

/** 建筑走廊过滤：只保留 centroid 距任一选中道路中心线折线 < BUILDING_CORRIDOR_M
 * 的建筑。与 selectRoadsForPreview 同走廊语义，防止数万栋全城楼进渲染。
 * footprint 质心优先，缺失用 b.x/b.y。 */
export function selectBuildingsForPreview(buildings, roads) {
  if (!Array.isArray(buildings) || !buildings.length) return buildings || [];
  if (!Array.isArray(roads) || !roads.length) return buildings;
  /* 网格边长 = 走廊半径：near 查 3×3 邻格即可覆盖 800m。旧 cell=100
   * 只查 ±1 格，实际走廊只有 ~100-200m，200-800m 的建筑被误丢。 */
  const cell = BUILDING_CORRIDOR_M;
  const grid = new Map();
  const cellKey = (x, y) => `${Math.floor(x / cell)},${Math.floor(y / cell)}`;
  const overflowSegs = []; // 超长段不按包围盒填格，near 时逐条查
  const addSeg = (x0, y0, x1, y1) => {
    const seg = { x0, y0, x1, y1 };
    const minX = Math.min(x0, x1), maxX = Math.max(x0, x1);
    const minY = Math.min(y0, y1), maxY = Math.max(y0, y1);
    const cellsX = Math.floor(maxX / cell) - Math.floor(minX / cell) + 1;
    const cellsY = Math.floor(maxY / cell) - Math.floor(minY / cell) + 1;
    /* 格爆炸防护：单段包围盒超 4096 格（对角长段/坏坐标量级）
     * 改走 overflow 逐条距离查，语义不变、内存有界。 */
    if (cellsX * cellsY > 4096) { overflowSegs.push(seg); return; }
    for (let cx = Math.floor(minX / cell); cx <= Math.floor(maxX / cell); cx++) {
      for (let cy = Math.floor(minY / cell); cy <= Math.floor(maxY / cell); cy++) {
        const k = cx + ',' + cy;
        let bucket = grid.get(k);
        if (!bucket) { bucket = []; grid.set(k, bucket); }
        bucket.push(seg);
      }
    }
  };
  for (const road of roads) {
    const pts = (road && (road.centerline || road.nodes)) || [];
    for (let i = 1; i < pts.length; i++) {
      const a = pts[i - 1], b = pts[i];
      const pa = _strictPoint(a), pb = _strictPoint(b);
      if (pa && pb) addSeg(pa[0], pa[1], pb[0], pb[1]);
    }
  }
  const near = (x, y) => {
    const cx = Math.floor(x / cell), cy = Math.floor(y / cell);
    let best = Infinity;
    for (let dx = -1; dx <= 1; dx++) {
      for (let dy = -1; dy <= 1; dy++) {
        const segs = grid.get((cx + dx) + ',' + (cy + dy));
        if (!segs) continue;
        for (const s of segs) {
          const abx = s.x1 - s.x0, aby = s.y1 - s.y0;
          const len2 = abx * abx + aby * aby || 1e-9;
          const t = Math.max(0, Math.min(1, ((x - s.x0) * abx + (y - s.y0) * aby) / len2));
          const d = Math.hypot(x - (s.x0 + abx * t), y - (s.y0 + aby * t));
          if (d < best) best = d;
        }
      }
    }
    for (const s of overflowSegs) {
      const abx = s.x1 - s.x0, aby = s.y1 - s.y0;
      const len2 = abx * abx + aby * aby || 1e-9;
      const t = Math.max(0, Math.min(1, ((x - s.x0) * abx + (y - s.y0) * aby) / len2));
      const d = Math.hypot(x - (s.x0 + abx * t), y - (s.y0 + aby * t));
      if (d < best) best = d;
    }
    return best < BUILDING_CORRIDOR_M;
  };
  return buildings.filter((b) => {
    if (!b || typeof b !== 'object') return false;
    const fp = Array.isArray(b.footprint) ? b.footprint : null;
    let bx, by;
    if (fp && fp.length) {
      let sx = 0, sy = 0, n = 0;
      for (const p of fp) {
        const pt = _strictPoint(p);
        if (pt) { sx += pt[0]; sy += pt[1]; n++; }
      }
      if (!n) return false; // 质心无有限坐标：丢弃，不按 (0,0) 误判走廊
      bx = sx / n; by = sy / n;
      if (!_coordInRange(bx, by)) return false;
    } else {
      bx = _strictNum(b.x); by = _strictNum(b.y);
      if (!_coordInRange(bx, by)) return false;
    }
    return near(bx, by);
  });
}

/** 判断是否为城市骨干路网（高速/快速路/主干道/立交/桥梁/隧道/三车道以上）
 * 骨干道路在超大地图 LOD 视锥与走廊过滤中全局保留，防止城市主干路在远景中被腰斩截断。 */
export function isArterialRoad(road) {
  if (!road) return false;
  if (road.bridge === true || road.tunnel === true || road.is_viaduct === true) return true;
  const t = String(road.type || road.highway || '').toLowerCase();
  if (t === 'motorway' || t === 'trunk' || t === 'primary' || t === 'secondary' ||
      t === 'motorway_link' || t === 'trunk_link' || t === 'primary_link') return true;
  if (Array.isArray(road.lanes) && road.lanes.length >= 3) return true;
  return false;
}

/** 超大地图只取路线周边走廊与骨干路网，避免把整张城市路网当成一帧 3D 细节图。
 * 小地图保持全量；骨干道路与路线本身永远保留，次要道路按中心线空间格保留约 800m 走廊。 */
export function selectRoadsForPreview(roads, route) {
  if (!Array.isArray(roads) || roads.length <= LARGE_MAP_ROAD_LIMIT ||
      !Array.isArray(route?.road_chain) || route.road_chain.length === 0) return roads || [];
  const routeIds = new Set(route.road_chain);
  const cells = new Set();
  const cell = PREVIEW_CORRIDOR_CELL_M;
  for (const road of roads) {
    if (!routeIds.has(road?.id)) continue;
    for (const p of (road.centerline || road.nodes || [])) {
      const pt = _strictPoint(p);
      if (pt) cells.add(`${Math.floor(pt[0] / cell)},${Math.floor(pt[1] / cell)}`);
    }
  }
  if (!cells.size) return roads;
  return roads.filter((road) => {
    if (routeIds.has(road?.id)) return true;
    if (isArterialRoad(road)) return true;
    return (road.centerline || road.nodes || []).some((p) => {
      const pt = _strictPoint(p);
      if (!pt) return false;
      const cx = Math.floor(pt[0] / cell);
      const cy = Math.floor(pt[1] / cell);
      for (let dx = -1; dx <= 1; dx++) {
        for (let dy = -1; dy <= 1; dy++) {
          if (cells.has(`${cx + dx},${cy + dy}`)) return true;
        }
      }
      return false;
    });
  });
}

/** scenario_name → map id（动态，不再需要硬编码 allowlist） */
export function resolveMapId(scenarioName) {
  if (!scenarioName) return null;
  const name = String(scenarioName);
  // 先查别名表
  if (ALIAS[name]) return ALIAS[name];
  // 直接返回 scenario_name，C端会动态检查 maps/<id>/map.json 是否存在
  return name;
}

/** road → edge 派生（buildIndex 与段合并共用一处，防两份实现漂移：
 *  段合并旧版自写一份且引用未定义 nodes，loadSegment 一调就抛
 *  ReferenceError 还被 catch 吞成 false）。坐标严格过滤：坏点整点
 *  丢弃、剩 <2 点整边不生成，绝不落原点。lane_width 钳 (0,10]、
 *  lanes 钳 [1,12]、length_m 严格数字回退实测弧长。 */
function _roadToEdge(r, fallbackId) {
  if (!r || typeof r !== 'object') return null;
  const cl = Array.isArray(r.centerline) ? r.centerline : (Array.isArray(r.nodes) ? r.nodes : []);
  const nodes = [];
  for (const p of cl) {
    const pt = _strictPoint(p);
    if (pt) nodes.push(pt);
  }
  if (nodes.length < 2) return null;
  let length = 0;
  for (let k = 0; k < nodes.length - 1; k++) {
    length += Math.hypot(nodes[k + 1][0] - nodes[k][0], nodes[k + 1][1] - nodes[k][1]);
  }
  const laneWidthRaw = _strictNum(r.lane_width);
  const lengthMRaw = _strictNum(r.length_m);
  const lanesRaw = typeof r.lanes === 'number' ? r.lanes
    : (Array.isArray(r.lanes) && r.lanes.length ? r.lanes.length : 2);
  return {
    id: fallbackId,
    name: String(r.id),
    type: r.type || 'urban',
    lanes: Math.max(1, Math.min(12, Math.floor(lanesRaw) || 2)),
    lane_width: (Number.isFinite(laneWidthRaw) && laneWidthRaw > 0 && laneWidthRaw <= 10)
      ? laneWidthRaw : 3.5,
    length,
    length_m: (Number.isFinite(lengthMRaw) && lengthMRaw > 0) ? lengthMRaw : length,
    oneway: !!r.oneway,
    speed_limit: r.speed_limit,
    nodes,
    tunnel: r.tunnel != null && r.tunnel !== false,
    bridge: r.bridge != null && r.bridge !== false,
    detail: r.detail || 'high',
  };
}

/** 由 map.json 构建消费索引：junctions 原样 + laneData 按 road.id 键控
 *  + edges（road 级，scene/frame 省略静态段时供 SceneDirector 合成 roadNetwork）
 *  + buildings（OSM 建筑轮廓，BuildingView 渲染）。 */
function buildIndex(map, routes) {
  const rn = (map && typeof map === 'object' && map.road_network &&
    typeof map.road_network === 'object') ? map.road_network
    : (map && typeof map === 'object' ? map : {});
  const roads = selectRoadsForPreview(Array.isArray(rn.roads) ? rn.roads : [],
    (routes && Array.isArray(routes.routes)) ? routes.routes[0] : null);
  const laneData = Object.create(null); // road id='__proto__' 不污染原型
  const edges = [];
  for (let i = 0; i < roads.length; i++) {
    const r = roads[i];
    if (!r || r.id == null) continue;
    /* net2map 把 SUMO 路口内部 connector（sumo_id 以 ':' 开头）也输出成 road。
     * 渲染成路面会在每个路口缠成一团、污染路口几何聚类（树/护栏/路灯槽位判定
     * 跟着错），路口本身由 junction patch 覆盖——故不进 edges（不铺路面）。
     * 但 connector 是 OSM→SUMO 的真实转向车道（lane successors 串起转向），
     * 2026-08-16 起保留其 laneData，供 ConnectorView 在交叉口内部画转向引导线
     * （此前整条跳过 → 交叉处无车道线"混乱"）。 */
    if (Array.isArray(r.lanes) && r.lanes.length) laneData[r.id] = r.lanes;
    if (isInternalRoad(r)) continue;
    /* edge schema 对齐 scene_pub.cpp build_road_network_json（FrameValidator
     * 必填：id/name/type/lanes/lane_width/nodes/oneway + length）；
     * name 用字符串 road id —— lane_data 键控依赖它（RoadAxis.computeEdgeAxis）。 */
    const edge = _roadToEdge(r, i);
    if (edge) edges.push(edge);
  }
  const junctions = Array.isArray(rn.junctions) ? rn.junctions : [];
  const buildings = selectBuildingsForPreview(
    Array.isArray(rn.buildings) ? rn.buildings : [], roads);
  return { junctions, laneData, edges, buildings, version: 1 };
}

/** 取当前场景的权威地图数据：已加载 → {junctions, laneData}；
 *  未加载 → 触发一次性 fetch 并返回 null（下帧再来问）。
 *  非 OSM 场景 / 拉取失败 → 永久 null（调用方走兜底）。 */
export function mapDataForScenario(scenarioName) {
  const id = resolveMapId(scenarioName);
  if (!id) return null;
  if (_loadedMapId === id && _data) return _data; // 已加载/直连注入不被旧失败冷却挡
  // 冷却期内不重试（防 404 刷请求）；冷却过后自动重试，瞬时故障自恢复。
  if (_failedAt.has(id) && Date.now() - _failedAt.get(id) < RETRY_COOLDOWN_MS) return null;
  if (_inflight && _inflightId === id) return null;
  /* 切到新场景时不排队等旧请求：代次+1 使旧响应作废，立即发新请求
   * （旧实现全局 _inflight 串行化，旧地图回来还会短暂冒充当前场景）。 */
  const token = ++_fetchToken;
  _inflight = true;
  _inflightId = id;
  /* fetch/JSON 失败走冷却重试；buildIndex 等编程错误不许被 catch
   * 吞成「拉取失败」（旧 mergeSegmentRoads 未定义 nodes 就这样被
   * 静默吞掉）——标记 fetch 阶段错误，其余原样抛出显式暴露。 */
  const fetchStage = (p) => p.catch((err) => { err.__mapFetchStage = true; throw err; });
  fetchStage(fetchMapJsonWithTimeout('/api/map/preview', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ map: id }),
  }))
    .then((res) => {
      if (token !== _fetchToken) return; // 已被更新的请求取代
      if (res && res.ok && res.map && typeof res.map === 'object') {
        _data = buildIndex(res.map, res.routes);
        _loadedMapId = id;
        _failedAt.delete(id);
        _clearMapError(id);
      } else {
        _failedAt.set(id, Date.now());
        _noteMapError(id, 'INVALID_MAP', 'map preview 响应缺 map 对象');
      }
    })
    .catch((err) => {
      if (token !== _fetchToken) return;
      /* 抛错冷却（R3）：fetch 失败与 buildIndex 编程错误都记
       * 诊断 + 进冷却。旧版编程错误原样 throw 成 unhandled
       * rejection 且不记冷却，下一帧立刻重拉、20Hz 刷请求+刷屏；
       * 现在显式 console.error + getMapDataFetchError 可查，
       * 冷却后自动重试（瞬时坏数据可自恢复）。 */
      _failedAt.set(id, Date.now());
      if (err && err.__mapFetchStage) {
        _noteMapError(id, _fetchErrorCode(err), (err && err.message) || err);
      } else {
        _noteMapError(id, 'BUILD_FAILED', (err && err.message) || err);
        console.error('[MapData] buildIndex failed for', id, err);
      }
    })
    .finally(() => {
      if (token === _fetchToken) { _inflight = false; _inflightId = null; }
    });
  return null;
}

/** 测试/预览直连：已有 map 对象时免 fetch 注入（mapPreview 用）。 */
export function setMapData(mapId, map) {
  _fetchToken++; // 在途 fetch 响应作废，不许覆盖直连注入
  _segGeneration++; // 在途段响应作废：同 mapId 重新注入也不许旧段合并进新数据
  _inflight = false;
  _inflightId = null;
  if (!mapId || !map || typeof map !== 'object') {
    _data = null;
    _loadedMapId = null;
    _noteMapError(mapId || '', 'INVALID_MAP', 'setMapData 入参为空');
    return null;
  }
  _data = buildIndex(map);
  _loadedMapId = mapId;
  _failedAt.delete(mapId); // 直连注入成功清旧失败冷却（city 真图标志牌回归）
  _clearMapError(mapId);
  return _data;
}

/* 阶段4：按段加载能力（大图扩展）。
 * 郑东走廊已压缩到 12.4MB 一次性加载足够快，默认仍走走廊基线（零回归）。
 * loadSegment/fetchSegmentIndex 提供"按段拉取并合并"的完整能力，供未来
 * 整城级大图（走廊本身超大时）流式加载当前段。段文件只含 roads，junctions/
 * buildings 仍需走廊基线提供。前端判段需段几何，而几何已含在走廊基线里，
 * 故当前规模下走廊即最优加载单元——此能力为规模化预埋。
 */

let _segIndex = null;        // {mapId, index} 段索引按 map 键控（旧实现跨 map 复用）
let _loadedSegs = new Set(); // 已加载段键 `${mapId}:${idx}`
let _segGeneration = 0;      // 段代次：reset/直连注入/切图后旧段响应作废

/** 拉取并缓存段索引（index.json，segment=-1）。失败返回 null
 * （走走廊兜底）并记诊断：HTTP 非 2xx / 响应形状无效同样记
 * （旧版 r.ok 为假直接回 null 无诊断，段接口 500 时徽标无信号、
 * 排查无据）。成功清同 map 错误。代次守卫：reset/切图后旧
 * 响应不许复活段索引。 */
export function fetchSegmentIndex(mapId) {
  if (!mapId) return Promise.resolve(null);
  if (_segIndex && _segIndex.mapId === mapId) return Promise.resolve(_segIndex.index);
  const generation = _segGeneration;
  return fetchMapJsonWithTimeout('/api/map/segment', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ map: mapId, segment: -1 }),
    signal: (typeof globalThis.AbortSignal !== 'undefined' && globalThis.AbortSignal.timeout)
      ? globalThis.AbortSignal.timeout(20000) : undefined,
  })
    .then((res) => {
      if (generation !== _segGeneration) return null; // 已被 reset/切图取代
      if (res && res.ok && res.map && res.map.n_segments) {
        _segIndex = { mapId, index: res.map };
        _clearMapError(mapId);
        return res.map;
      }
      _noteMapError(mapId, 'INVALID_MAP', '段索引响应缺 n_segments');
      return null;
    })
    .catch((err) => {
      if (generation !== _segGeneration) return null;
      _noteMapError(mapId, _fetchErrorCode(err), (err && err.message) || err);
      return null; // 仅 fetch/JSON 阶段失败回退走廊，诊断已记录
    });
}

/** 加载单个段，把 roads 合并进 _data.edges/laneData。
 *  返回 Promise<bool>：true=成功合并；false=段不存在或 fetch 失败
 *  （忽略，走走廊兜底，可重试）。合并阶段的编程错误不吞：Promise
 *  reject 原样暴露（旧版 mergeSegmentRoads 引用未定义 nodes 抛
 *  ReferenceError，被 catch 吞成 false，段加载永远静默失败）。
 *  R4：HTTP 非 2xx/形状无效记诊断（旧版静默 false）；代次守卫
 *  （reset/setMapData 同 mapId 重注入/切图后旧段不合并进新
 *  数据，旧版只查 _loadedMapId，同 id 重注入时旧段照样合并）；
 *  成功清同 map 错误。 */
export function loadSegment(mapId, idx) {
  const segKey = mapId + ':' + idx;
  if (!_data || _loadedMapId !== mapId || _loadedSegs.has(segKey)) return Promise.resolve(false);
  _loadedSegs.add(segKey);
  const generation = _segGeneration;
  const dataAtStart = _data;
  return fetchMapJsonWithTimeout('/api/map/segment', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ map: mapId, segment: idx }),
    signal: (typeof globalThis.AbortSignal !== 'undefined' && globalThis.AbortSignal.timeout)
      ? globalThis.AbortSignal.timeout(20000) : undefined,
  })
    .then((res) => {
      if (generation !== _segGeneration || _data !== dataAtStart ||
          _loadedMapId !== mapId) {
        _loadedSegs.delete(segKey); // 期间 reset/切图/重注入：旧段作废可重试
        return false;
      }
      if (!(res && res.ok && res.map && Array.isArray(res.map.roads))) {
        _loadedSegs.delete(segKey);   // 失败可重试
        _noteMapError(mapId, 'INVALID_MAP', '段响应缺 roads 数组');
        return false;
      }
      try {
        mergeSegmentRoads(res.map.roads);
      } catch (err) {
        _loadedSegs.delete(segKey);
        if (err && typeof err === 'object') err.__segMergeError = true;
        throw err; // 编程错误显式暴露，不伪装成段不存在
      }
      _clearMapError(mapId);
      return true;
    })
    .catch((err) => {
      if (err && err.__segMergeError) throw err;
      _loadedSegs.delete(segKey);
      if (generation === _segGeneration) {
        _noteMapError(mapId, _fetchErrorCode(err), (err && err.message) || err);
      }
      return false; // fetch/JSON/HTTP 阶段失败可重试，诊断已记录
    });
}

/** 把一段 roads 转成 edges + laneData 并合并进 _data（与 buildIndex
 *  共用 _roadToEdge：严格坐标过滤、坏点丢弃、剩 <2 点不生成边）。
 *  合并后不触发重建——由 SceneDirector 每帧读 _data 检测 version
 *  变化 → invalidateRoadNetworkHash + roadNetworkHash 重算 → 重建。 */
function mergeSegmentRoads(roads) {
  if (!_data || !Array.isArray(roads)) return;
  /* version+1：已有 edge 就地 Object.assign 时 roadNetworkHash 校验戳
   * 看不见，Director 靠 version 换 synthRN 对象并显式失效 hash。 */
  _data.version = (_data.version || 1) + 1;
  for (const r of roads) {
    if (!r || r.id == null) continue;
    if (!Array.isArray(r.lanes) || !r.lanes.length) {
      if (_data.laneData[r.id]) delete _data.laneData[r.id];
    } else {
      _data.laneData[r.id] = r.lanes;
    }
    if (isInternalRoad(r)) continue;
    const existing = _data.edges.find((e) => e.name === String(r.id));
    const edge = _roadToEdge(r, existing ? existing.id : _data.edges.length);
    if (!edge) continue; // 全坏坐标：不生成原点假边，已有边保留最后已知
    if (existing) Object.assign(existing, edge);
    else _data.edges.push(edge);
  }
}

/** 测试辅助：复位全部缓存。 */
export function resetMapData() {
  _loadedMapId = null;
  _fetchToken++;
  _inflight = false;
  _inflightId = null;
  _failedAt = new Map();
  _data = null;
  _segIndex = null;
  _loadedSegs = new Set();
  _segGeneration++; // 在途段/段索引响应作废，不许复活已清状态
  _mapFetchError = null; // 诊断复位
}
