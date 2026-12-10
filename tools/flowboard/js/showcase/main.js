/**
 * showcase/main.js — 综合 3D 场景展示控制器
 *
 * 复用现有 vis 3D 渲染架构（tools/flowboard/js/vis/main.js），把
 * scenarios/*.json 逐个转成一帧 scene 快照喂给 SceneDirector，实现
 * 「一个页面浏览全部场景的 3D」。不启动任何 C 管道，纯前端静态预览。
 *
 * 数据链路：
 *   showcase/scenes.json (build_showcase.py 生成)
 *     → sceneAdapter.scenarioToTopoData(raw)
 *       → update3D({metrics:{scene}})
 *         → SceneDirector 渲染
 */
import '/tools/flowboard/js/bootstrap.js';
import {
  init3DScene,
  update3D,
  resize3D,
  resetCamera,
  setCameraMode,
} from '/tools/flowboard/js/vis/main.js';
import { scenarioToTopoData } from '/tools/flowboard/js/showcase/sceneAdapter.js';

const SCENES_URL = '/tools/flowboard/showcase/scenes.json';
// 大地图（build_showcase.py 判定 >5MB 不内联，scenes.json 里只有 map_skipped 标记）
// 经 flowmond 的 POST /api/map/preview 懒加载，避免 scenes.json 撑爆 GitHub 100MB 限制。
const MAP_PREVIEW_URL = '/api/map/preview';
const MAP_SKIP_CACHE = {};   // map_file -> Promise<map|null>

const els = {
  list: document.getElementById('scene-list'),
  title: document.getElementById('scene-title'),
  desc: document.getElementById('scene-desc'),
  meta: document.getElementById('scene-meta'),
  msg: document.getElementById('showcase-msg'),
  canvas: document.getElementById('scene3d-canvas'),
};

let scenarios = [];
let activeIndex = -1;

function setMsg(text) {
  if (els.msg) els.msg.textContent = text || '';
  if (els.msg) els.msg.style.display = text ? 'block' : 'none';
}

/** 解析场景 map_file（如 ../maps/osm_zhengdong/map.json）得到 mapId（osm_zhengdong）。 */
function mapIdFromFile(mapFile) {
  if (!mapFile) return null;
  const m = /\/maps\/([^/]+)\/map\.json$/.exec(String(mapFile).replace(/\\/g, '/'));
  return m ? m[1] : null;
}

/** 大地图懒加载（scenes.json 未内联时）：经 /api/map/preview 拉权威 map。 */
function loadSkippedMap(raw) {
  if (!raw || !raw.map_file) return Promise.resolve(null);
  const mapFile = raw.map_file;
  if (MAP_SKIP_CACHE[mapFile]) return MAP_SKIP_CACHE[mapFile];
  const mapId = mapIdFromFile(mapFile);
  if (!mapId) {
    MAP_SKIP_CACHE[mapFile] = Promise.resolve(null);
    return MAP_SKIP_CACHE[mapFile];
  }
  MAP_SKIP_CACHE[mapFile] = fetch(MAP_PREVIEW_URL, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ map: mapId }),
    cache: 'no-cache',
  })
    .then((r) => (r.ok ? r.json() : null))
    .then((res) => (res && res.ok && res.map ? res.map : null))
    .catch(() => null);
  return MAP_SKIP_CACHE[mapFile];
}

/** ?look=enuX,enuY[,z]&h=&d=&yaw= 把 orbit 相机钉在出入口，不改场景里的 ego。 */
function applyLook(topo) {
  const q = new URLSearchParams(location.search);
  const look = q.get('look');
  const ego = topo && topo.metrics && topo.metrics.scene && topo.metrics.scene.ego;
  if (!look || !ego) return false;
  const parts = look.split(',').map(Number);
  if (parts.length < 2 || !parts.slice(0, 2).every(Number.isFinite)) return false;
  ego.map_view_target_x = parts[0];
  ego.map_view_target_y = parts[1];
  ego.map_view_target_z = Number.isFinite(parts[2]) ? parts[2] : 0;
  const h = Number(q.get('h'));
  const d = Number(q.get('d'));
  const yaw = Number(q.get('yaw'));
  ego.map_view_height = Number.isFinite(h) ? h : 28;
  ego.map_view_dist = Number.isFinite(d) ? d : 36;
  ego.map_view_yaw = Number.isFinite(yaw) ? yaw : 40;
  const rn = topo.metrics.scene.road_network;
  if (rn && q.get('focus') !== 'ego') {
    rn.focus_x = parts[0];
    rn.focus_y = parts[1];
  }
  return true;
}

/**
 * 场景级默认取景（?look= 的等价物，但只在 URL 没显式给 ?look= 时生效）。
 *
 * 旗舰场景 park_to_park_city 起步时 ego 停在 B1 车位（z=-4.5m），追尾相机落在
 * 车库墙外/地下，地面被背面剔除 → 首帧整屏雾白，只剩三个速度标签。这里给它一个
 * 「车库顶 + 坡道出库 + 城市道路」的俯瞰取景，演示第一眼就能看懂通勤路线。
 * 坐标是 ENU（x 东 / y 北 / z 上），与 ?look= 参数同一套语义。
 */
const DEFAULT_LOOKS = {
  park_to_park_city: { x: 150, y: -10.5, z: 0, h: 45, d: 70, yaw: 220 },
};

function applyDefaultLook(topo, scenario) {
  const cfg = scenario && DEFAULT_LOOKS[scenario.name];
  const ego = topo && topo.metrics && topo.metrics.scene && topo.metrics.scene.ego;
  if (!cfg || !ego) return false;
  ego.map_view_target_x = cfg.x;
  ego.map_view_target_y = cfg.y;
  ego.map_view_target_z = cfg.z;
  ego.map_view_height = cfg.h;
  ego.map_view_dist = cfg.d;
  ego.map_view_yaw = cfg.yaw;
  const rn = topo.metrics.scene.road_network;
  if (rn) { rn.focus_x = cfg.x; rn.focus_y = cfg.y; }
  return true;
}

/** 相机模式按钮的 active 态跟着真实相机模式走（程序切模式时也要同步）。 */
function syncCamButtons(mode) {
  document.querySelectorAll('[data-cam]').forEach((b) => {
    b.classList.toggle('active', b.getAttribute('data-cam') === mode);
  });
}

function presentScene(topo, scenario) {
  const framed = applyLook(topo) || applyDefaultLook(topo, scenario);
  update3D(topo);
  if (framed) { setCameraMode('orbit'); syncCamButtons('orbit'); }
  else resetCamera();
}

/** 选中并渲染第 i 个场景。 */
function selectScene(i) {
  if (i < 0 || i >= scenarios.length) return;
  activeIndex = i;
  const s = scenarios[i];

  // 高亮列表项
  const items = els.list ? els.list.querySelectorAll('.scene-item') : [];
  items.forEach((el, k) => el.classList.toggle('active', k === i));

  // 顶部信息
  if (els.title) els.title.textContent = s.name || s.file;
  if (els.desc) els.desc.textContent = s.description || '';
  const rn = (s.raw && s.raw.road_network && s.raw.road_network.edges) || [];
  const actors = (s.raw && s.raw.actors) || [];
  const tls = (s.raw && s.raw.traffic_lights) || [];
  if (els.meta) {
    els.meta.textContent =
      `道路段 ${rn.length} · 车辆/行人 ${actors.length} · 红绿灯 ${tls.length}` +
      (s.duration_s ? ` · 时长 ${s.duration_s}s` : '');
  }

  try {
    if (s.map) {
      // 小地图已内联（scenes.json）
      presentScene(scenarioToTopoData(s.raw, s.map), s);
      setMsg('');
    } else if (s.map_skipped && s.raw && s.raw.map_file) {
      // 大地图未内联：懒加载 /api/map/preview，加载期间显示进度
      setMsg('加载大地图…');
      loadSkippedMap(s.raw).then((map) => {
        if (activeIndex !== i) return;   // 切换期间已点到别的场景
        presentScene(scenarioToTopoData(s.raw, map), s);
        setMsg(map ? '' : '大地图加载失败，请改在仪表盘「地图预览」中查看');
      });
    } else {
      // 无 map_file 的普通场景
      presentScene(scenarioToTopoData(s.raw, null), s);
      setMsg('');
    }
  } catch (err) {
    console.error('[showcase] 渲染场景失败:', err);
    setMsg('渲染失败: ' + err.message);
  }
}

/** 构建左侧场景列表。 */
function buildList() {
  if (!els.list) return;
  els.list.innerHTML = '';
  scenarios.forEach((s, i) => {
    const item = document.createElement('button');
    item.className = 'scene-item' + (s.enabled === false ? ' disabled-scene' : '');
    item.type = 'button';
    const idx = document.createElement('span');
    idx.className = 'scene-idx';
    idx.textContent = String(i + 1).padStart(2, '0');
    const label = document.createElement('span');
    label.className = 'scene-name';
    label.textContent = s.name || s.file;
    item.appendChild(idx);
    item.appendChild(label);
    item.addEventListener('click', () => selectScene(i));
    els.list.appendChild(item);
  });
}

function wireControls() {
  document.querySelectorAll('[data-cam]').forEach((btn) => {
    btn.addEventListener('click', () => {
      setCameraMode(btn.getAttribute('data-cam'));
      syncCamButtons(btn.getAttribute('data-cam'));
    });
  });
  window.addEventListener('resize', () => resize3D());
}

async function bootFromFile(file) {
  const resp = await fetch('/' + String(file).replace(/^\/+/, ''), { cache: 'no-cache' });
  if (!resp.ok) throw new Error('HTTP ' + resp.status + ' ' + file);
  const raw = await resp.json();
  if (els.title) els.title.textContent = raw.name || file;
  if (els.desc) els.desc.textContent = raw.description || '';
  presentScene(scenarioToTopoData(raw, null), raw);
  setMsg('');
}

async function boot() {
  const params = new URLSearchParams(location.search);
  const file = params.get('file');
  if (file) {
    setMsg('加载 ' + file + '…');
    try {
      init3DScene(els.canvas);
      resize3D();
      wireControls();
      await bootFromFile(file);
    } catch (err) {
      console.error('[showcase] 文件预览失败:', err);
      setMsg('文件预览失败: ' + err.message);
    }
    return;
  }

  setMsg('加载场景清单…');
  try {
    init3DScene(els.canvas);
    resize3D();
  } catch (err) {
    console.error('[showcase] 3D 初始化失败:', err);
    setMsg('3D 初始化失败: ' + err.message);
    return;
  }

  wireControls();

  try {
    const resp = await fetch(SCENES_URL, { cache: 'no-cache' });
    if (!resp.ok) throw new Error('HTTP ' + resp.status);
    const manifest = await resp.json();
    scenarios = Array.isArray(manifest.scenarios) ? manifest.scenarios : [];
  } catch (err) {
    console.error('[showcase] 加载 scenes.json 失败:', err);
    setMsg('加载场景清单失败（请先运行 python3 tools/build_showcase.py）: ' + err.message);
    return;
  }

  if (scenarios.length === 0) {
    setMsg('没有可展示的场景');
    return;
  }

  buildList();
  selectScene(0);
}

boot();
