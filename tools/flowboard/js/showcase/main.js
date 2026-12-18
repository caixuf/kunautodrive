/**
 * showcase/main.js — 综合 3D 场景展示控制器（F5-C1 展厅页 + F5-C2 分片加载）
 *
 * 复用现有 vis 3D 渲染架构（tools/flowboard/js/vis/main.js），把
 * scenarios/*.json 逐个转成一帧 scene 快照喂给 SceneDirector，实现
 * 「一个页面浏览全部场景的 3D」。不启动任何 C 管道，纯前端静态预览。
 *
 * 数据链路（F5-C2 分片口径，build_showcase.py 生成）：
 *   showcase/index.json（清单，仅元数据）
 *     → 点选场景时才 fetch showcase/scenes/<stem>.json（单场景分片）
 *       → 有内联地图再 fetch showcase/maps/<map_id>.json（去重后一份）
 *         → sceneAdapter.scenarioToTopoData(raw, map) → update3D
 * 首屏只下载清单 + 首个场景分片，不再整包拉旧口径 29MB 的 scenes.json。
 * 大地图（map_skipped，如 osm_zhengdong）经 POST /api/map/preview 懒加载。
 *
 * 纯判定口径在 showcaseModel.js（可单测），本文件只做 fetch + DOM 胶水。
 * 所有后端/清单字符串一律 textContent 写入，不拼 innerHTML。
 */
import '/tools/flowboard/js/bootstrap.js';
import {
  init3DScene,
  update3D,
  resize3D,
  resetCamera,
  setCameraMode,
  setUserEnvironment,
  togglePerfOverlay,
} from '/tools/flowboard/js/vis/main.js';
import { scenarioToTopoData } from '/tools/flowboard/js/showcase/sceneAdapter.js';
import { modelCacheStatus } from '/tools/flowboard/js/models.js';
import {
  LIGHTING_OPTIONS, WEATHER_OPTIONS,
  createEnvState, envFromScene, envFromUser, envResetToScene, envPayload,
  formatBytes, shardUrl, parseIndex, filterScenarios, findSceneIndex,
  sceneMetaText, modelLoadState,
} from '/tools/flowboard/js/showcase/showcaseModel.js';

const SHOWCASE_DIR = '/tools/flowboard/showcase';
const INDEX_URL = SHOWCASE_DIR + '/index.json';
const MAP_PREVIEW_URL = '/api/map/preview';
const SHARD_CACHE = new Map();   // url -> Promise<object>（失败不缓存，允许重试）

const els = {
  list: document.getElementById('scene-list'),
  count: document.getElementById('scene-count'),
  empty: document.getElementById('scene-empty'),
  search: document.getElementById('scene-search'),
  title: document.getElementById('scene-title'),
  pos: document.getElementById('scene-pos'),
  desc: document.getElementById('scene-desc'),
  descToggle: document.getElementById('desc-toggle'),
  meta: document.getElementById('scene-meta'),
  msg: document.getElementById('showcase-msg'),
  msgText: document.getElementById('msg-text'),
  msgSpinner: document.getElementById('msg-spinner'),
  msgRetry: document.getElementById('msg-retry'),
  canvas: document.getElementById('scene3d-canvas'),
  envLighting: document.getElementById('env-lighting'),
  envWeather: document.getElementById('env-weather'),
  envReset: document.getElementById('env-reset'),
  statsToggle: document.getElementById('stats-toggle'),
  modelChip: document.getElementById('model-chip'),
  modelChipText: document.getElementById('model-chip-text'),
};

let scenarios = [];
let activeIndex = -1;
let envState = createEnvState();
let retryAction = null;

/** 状态卡：kind = 'loading' | 'error' | ''（隐藏）。失败必须给重试路径。 */
function setMsg(text, kind = 'loading', onRetry = null) {
  if (!els.msg) return;
  els.msgText.textContent = text || '';
  els.msg.style.display = text ? 'flex' : 'none';
  els.msg.classList.toggle('error', kind === 'error');
  els.msgSpinner.style.display = kind === 'loading' ? 'block' : 'none';
  retryAction = onRetry;
  els.msgRetry.style.display = onRetry ? 'inline-block' : 'none';
}

function fetchJson(url, label) {
  if (SHARD_CACHE.has(url)) return SHARD_CACHE.get(url);
  const p = fetch(url, { cache: 'no-cache' }).then(async (r) => {
    if (!r.ok) throw new Error(`${label} HTTP ${r.status}`);
    return r.json();
  });
  SHARD_CACHE.set(url, p);
  p.catch(() => SHARD_CACHE.delete(url));   // 失败清缓存，重试真的重拉
  return p;
}

/** 解析场景 map_file（如 ../maps/osm_zhengdong/map.json）得到 mapId。 */
function mapIdFromFile(mapFile) {
  if (!mapFile) return null;
  const m = /\/maps\/([^/]+)\/map\.json$/.exec(String(mapFile).replace(/\\/g, '/'));
  return m ? m[1] : null;
}

/** 大地图懒加载（未内联时）：经 /api/map/preview 拉权威 map。 */
function loadSkippedMap(raw) {
  const mapId = raw && mapIdFromFile(raw.map_file);
  if (!mapId) return Promise.resolve(null);
  const key = 'api-map:' + mapId;
  if (SHARD_CACHE.has(key)) return SHARD_CACHE.get(key);
  const p = fetch(MAP_PREVIEW_URL, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ map: mapId }),
    cache: 'no-cache',
  }).then(async (r) => {
    if (!r.ok) throw new Error('大地图接口 HTTP ' + r.status);
    const res = await r.json();
    if (!res || !res.ok || !res.map) throw new Error((res && res.error) || '大地图数据为空');
    return res.map;
  });
  SHARD_CACHE.set(key, p);
  p.catch(() => SHARD_CACHE.delete(key));
  return p;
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

function presentScene(topo) {
  const framed = applyLook(topo);
  update3D(topo);
  if (framed) setCameraMode('orbit');
  else resetCamera();
  applyEnv();
}

/* ── 时段 / 天气 ── */
function syncEnvControls() {
  if (els.envLighting) els.envLighting.value = envState.lighting;
  if (els.envWeather) els.envWeather.value = envState.weather;
  if (els.envReset) {
    els.envReset.style.display = envState.source === 'user' ? 'inline-block' : 'none';
  }
}

function applyEnv() {
  setUserEnvironment(envPayload(envState));
  syncEnvControls();
}

function wireEnvControls() {
  const fill = (sel, options) => {
    if (!sel) return;
    sel.replaceChildren(...options.map(([value, label]) => {
      const o = document.createElement('option');
      o.value = value;
      o.textContent = label;
      return o;
    }));
  };
  fill(els.envLighting, LIGHTING_OPTIONS);
  fill(els.envWeather, WEATHER_OPTIONS);
  const onChange = () => {
    envState = envFromUser(envState, els.envLighting.value, els.envWeather.value);
    applyEnv();
  };
  els.envLighting.addEventListener('change', onChange);
  els.envWeather.addEventListener('change', onChange);
  els.envReset.addEventListener('click', () => {
    const s = scenarios[activeIndex];
    envState = envResetToScene(envState, s && s.lighting, s && s.weather);
    applyEnv();
  });
  syncEnvControls();
}

/* ── StatsView 浮层收敛（D3/V-C8 登记）：本页默认隐藏，按钮显式开关 ── */
function wireStatsToggle() {
  // init3DScene 已把浮层挂到 body 且默认可见；本页先收起，不改 vis 全局默认。
  const stats = document.getElementById('stats-view');
  if (stats) stats.style.display = 'none';
  els.statsToggle.addEventListener('click', () => {
    const visible = togglePerfOverlay();
    els.statsToggle.setAttribute('aria-pressed', String(visible));
  });
}

/* ── 车辆模型加载/降级提示（D9 蓝方块无声退化）── */
function watchModelLoading() {
  const started = performance.now();
  let dismissed = false;
  document.getElementById('model-chip-dismiss').addEventListener('click', () => {
    dismissed = true;
    els.modelChip.style.display = 'none';
  });
  document.getElementById('model-chip-reload').addEventListener('click', () => location.reload());
  const tick = () => {
    if (dismissed) return;
    const state = modelLoadState(modelCacheStatus(), performance.now() - started);
    if (state === 'ready') {
      els.modelChip.style.display = 'none';
      return;
    }
    els.modelChip.style.display = 'flex';
    els.modelChipText.textContent = state === 'loading'
      ? '车辆模型加载中，当前先用简模占位…'
      : '车辆模型尚未就绪，当前是简模占位（蓝方块）。加载完成后会自动切换；也可重新加载页面，或继续用简模浏览场景。';
    // 降级态也继续轮询：机器忙时模型可能只是慢，加载完成后提示必须自愈消失，
    // 不能把一次超时永久钉成「加载失败」。
    setTimeout(tick, 600);
  };
  tick();
}

/** 选中并渲染第 i 个场景（分片按需拉取，切换竞态以 activeIndex 为准）。 */
async function selectScene(i) {
  if (i < 0 || i >= scenarios.length) return;
  activeIndex = i;
  const s = scenarios[i];

  els.list.querySelectorAll('.scene-item').forEach((el) => {
    el.classList.toggle('active', Number(el.dataset.index) === i);
  });
  els.title.textContent = s.name || s.file;
  els.pos.textContent = `${i + 1} / ${scenarios.length}`;
  els.desc.textContent = s.description || '';
  els.desc.classList.remove('expanded');
  els.descToggle.setAttribute('aria-expanded', 'false');
  els.descToggle.textContent = '展开说明';
  // 说明被 3 行截断时才给展开钮（scrollHeight > clientHeight）。
  requestAnimationFrame(() => {
    els.descToggle.style.display =
      els.desc.scrollHeight > els.desc.clientHeight + 2 ? 'inline-block' : 'none';
  });
  els.meta.textContent = sceneMetaText(s);
  envState = envFromScene(envState, s.lighting, s.weather);
  syncEnvControls();
  const stem = String(s.file).split('/').pop().replace(/\.json$/, '');
  const url = new URL(location.href);
  url.searchParams.set('scene', stem);
  history.replaceState(null, '', url);

  const shard = shardUrl(SHOWCASE_DIR, s.shard);
  if (!shard) {
    setMsg(`场景分片路径不合法：${s.shard}`, 'error');
    return;
  }
  setMsg(`加载场景 ${s.name || stem}（${formatBytes(s.shard_bytes)}）…`);
  try {
    const data = await fetchJson(shard, '场景分片');
    if (activeIndex !== i) return;
    let map = null;
    if (data.map_ref) {
      const mapUrl = shardUrl(SHOWCASE_DIR, data.map_ref);
      if (!mapUrl) throw new Error('地图分片路径不合法：' + data.map_ref);
      setMsg(`加载地图数据（${formatBytes(s.map_bytes)}）…`);
      map = await fetchJson(mapUrl, '地图分片');
      if (activeIndex !== i) return;
    } else if (data.map_skipped && data.raw && data.raw.map_file) {
      setMsg('加载大地图（经 /api/map/preview）…');
      try {
        map = await loadSkippedMap(data.raw);
      } catch (err) {
        if (activeIndex !== i) return;
        // 大地图失败不挡场景本身：先把无路网版本呈现出来并明说降级。
        presentScene(scenarioToTopoData(data.raw, null));
        setMsg(`大地图加载失败（${err.message}），当前只有场景骨架；可重试，或改在仪表盘「地图预览」中查看。`,
          'error', () => selectScene(i));
        return;
      }
      if (activeIndex !== i) return;
    }
    presentScene(scenarioToTopoData(data.raw, map));
    setMsg('');
  } catch (err) {
    if (activeIndex !== i) return;
    console.error('[showcase] 加载/渲染场景失败:', err);
    setMsg(`场景加载失败：${err.message}。请确认已运行 python3 tools/build_showcase.py 生成分片。`,
      'error', () => selectScene(i));
  }
}

/** 构建左侧场景列表（带搜索过滤；名称/徽标全部 textContent）。 */
function buildList() {
  const query = els.search ? els.search.value : '';
  const visible = filterScenarios(scenarios, query);
  const enabled = scenarios.filter((s) => s.enabled !== false).length;
  els.count.textContent = query
    ? `匹配 ${visible.length} / ${scenarios.length} 个场景`
    : `共 ${scenarios.length} 个场景 · ${enabled} 个启用 · 点选按需加载`;
  els.empty.style.display = visible.length ? 'none' : 'block';
  els.list.replaceChildren(...visible.map(({ entry: s, index: i }) => {
    const item = document.createElement('button');
    item.className = 'scene-item' + (s.enabled === false ? ' disabled-scene' : '')
      + (i === activeIndex ? ' active' : '');
    item.type = 'button';
    item.dataset.index = String(i);
    item.title = s.description || s.name || s.file;
    const idx = document.createElement('span');
    idx.className = 'scene-idx';
    idx.textContent = String(i + 1).padStart(2, '0');
    const label = document.createElement('span');
    label.className = 'scene-name';
    label.textContent = s.name || s.file;
    item.append(idx, label);
    if (s.map_ref || s.map_skipped) {
      const badge = document.createElement('span');
      badge.className = 'scene-badge map';
      badge.textContent = s.map_skipped ? '大地图' : '地图';
      item.appendChild(badge);
    }
    if (s.enabled === false) {
      const badge = document.createElement('span');
      badge.className = 'scene-badge';
      badge.textContent = '未启用';
      item.appendChild(badge);
    }
    item.addEventListener('click', () => selectScene(i));
    return item;
  }));
}

function wireControls() {
  document.querySelectorAll('[data-cam]').forEach((btn) => {
    btn.addEventListener('click', () => {
      setCameraMode(btn.getAttribute('data-cam'));
      document.querySelectorAll('[data-cam]').forEach((b) => b.classList.remove('active'));
      btn.classList.add('active');
    });
  });
  window.addEventListener('resize', () => resize3D());
  els.msgRetry.addEventListener('click', () => { if (retryAction) retryAction(); });
  els.descToggle.addEventListener('click', () => {
    const expanded = els.desc.classList.toggle('expanded');
    els.descToggle.setAttribute('aria-expanded', String(expanded));
    els.descToggle.textContent = expanded ? '收起说明' : '展开说明';
  });
  if (els.search) els.search.addEventListener('input', buildList);
  document.addEventListener('keydown', (e) => {
    const tag = e.target.tagName;
    if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return;
    if (e.key === 'ArrowDown' || e.key === 'ArrowRight') selectScene(Math.min(activeIndex + 1, scenarios.length - 1));
    if (e.key === 'ArrowUp' || e.key === 'ArrowLeft') selectScene(Math.max(activeIndex - 1, 0));
  });
}

async function bootFromFile(file) {
  const resp = await fetch('/' + String(file).replace(/^\/+/, ''), { cache: 'no-cache' });
  if (!resp.ok) throw new Error('HTTP ' + resp.status + ' ' + file);
  const raw = await resp.json();
  els.title.textContent = raw.name || file;
  els.desc.textContent = raw.description || '';
  envState = envFromScene(envState, raw.lighting, raw.weather);
  presentScene(scenarioToTopoData(raw, null));
  setMsg('');
}

async function boot() {
  const params = new URLSearchParams(location.search);
  wireControls();
  wireEnvControls();
  setMsg('初始化 3D…');
  try {
    init3DScene(els.canvas);
    resize3D();
  } catch (err) {
    console.error('[showcase] 3D 初始化失败:', err);
    setMsg('3D 初始化失败：' + err.message + '（请确认浏览器已启用 WebGL）', 'error',
      () => location.reload());
    return;
  }
  wireStatsToggle();
  watchModelLoading();

  const file = params.get('file');
  if (file) {
    setMsg('加载 ' + file + '…');
    try {
      await bootFromFile(file);
    } catch (err) {
      console.error('[showcase] 文件预览失败:', err);
      setMsg('文件预览失败：' + err.message, 'error', () => boot());
    }
    return;
  }

  setMsg('加载场景清单…');
  let manifest;
  try {
    manifest = await fetchJson(INDEX_URL, '场景清单');
  } catch (err) {
    console.error('[showcase] 加载 index.json 失败:', err);
    setMsg('加载场景清单失败（请先运行 python3 tools/build_showcase.py）：' + err.message,
      'error', () => boot());
    return;
  }
  const { entries, error } = parseIndex(manifest);
  scenarios = entries;
  if (scenarios.length === 0) {
    setMsg('没有可展示的场景' + (error ? '：' + error : ''), 'error', () => boot());
    return;
  }
  buildList();
  const wanted = params.get('scene');
  const start = findSceneIndex(scenarios, wanted);
  if (wanted && start < 0) {
    console.warn('[showcase] ?scene=' + wanted + ' 不存在，回退首个场景');
  }
  await selectScene(start >= 0 ? start : 0);
  if (error) setMsg(error, 'error');
}

boot();
