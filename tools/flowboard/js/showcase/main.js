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
  sceneMetaText, modelLoadState, modelChipText, mapFileState,
  shardMatchesEntry, fetchJsonWithTimeout, humanFetchError, splitDescription,
} from '/tools/flowboard/js/showcase/showcaseModel.js?v=20261219r5';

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
  warn: document.getElementById('showcase-warn'),
  warnText: document.getElementById('warn-text'),
  prev: document.getElementById('scene-prev'),
  next: document.getElementById('scene-next'),
  descDetail: document.getElementById('scene-desc-detail'),
};

let scenarios = [];
let activeIndex = -1;      // 最近一次请求切换的目标（竞态令牌）
let presentedIndex = -1;   // 画面上实际呈现的场景（失败时标题/meta 与它一致）
let envState = createEnvState();
let retryAction = null;
let wired = false;         // boot 重试幂等：接线只做一次
let statsWired = false;
let modelWatchStarted = false;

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

/** 警告卡（坏清单条目 / 深链不存在等）：独立于加载失败卡，可关闭，不互相覆盖。 */
function setWarn(text) {
  if (!els.warn) return;
  els.warnText.textContent = text || '';
  els.warn.style.display = text ? 'flex' : 'none';
}

/** 按体积给超时：小分片 15s 起，大地图分片按 MB 放宽，上限 90s。 */
function timeoutForBytes(bytes) {
  const mb = (Number(bytes) || 0) / (1024 * 1024);
  return Math.min(90000, 15000 + Math.round(mb * 8000));
}

function fetchJson(url, label, opts = {}) {
  if (SHARD_CACHE.has(url)) return SHARD_CACHE.get(url);
  const timeoutMs = opts.timeoutMs || 20000;
  // 超时覆盖 body 读完（fetchJsonWithTimeout）：慢滴/半开 body 也会被
  // abort 并清缓存，重选/重试不被 pending Promise 锁死。
  const p = fetchJsonWithTimeout(fetch, url, { cache: 'no-cache' }, timeoutMs, label,
    opts.onProgress || null, opts.totalBytes || 0);
  SHARD_CACHE.set(url, p);
  p.catch(() => SHARD_CACHE.delete(url));   // 失败/超时清缓存，重试真的重拉，不锁死
  return p;
}

/** 地图没加载上时的降级文案：按画面实际呈现措辞（场景自带道路还在
 *  渲染时不说「无路网」，只说地图的路网/建筑没显示）。 */
function degradedMapText(raw, reason) {
  const edges = raw && raw.road_network && Array.isArray(raw.road_network.edges)
    ? raw.road_network.edges.length : 0;
  const present = edges > 0
    ? '画面里只有场景自带的道路，地图里的路网和建筑没显示'
    : '画面里还没有路网';
  return `地图数据没加载上（${reason}）。${present}；修复后重新生成分片再重试。`;
}

/** 大地图懒加载（未内联时）：经 /api/map/preview 拉权威 map。 */
function loadSkippedMap(mapId) {
  const key = 'api-map:' + mapId;
  if (SHARD_CACHE.has(key)) return SHARD_CACHE.get(key);
  const p = fetchJsonWithTimeout(fetch, MAP_PREVIEW_URL, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ map: mapId }),
    cache: 'no-cache',
  }, 90000, '大地图').then((res) => {
    if (!res || !res.ok || !res.map) {
      throw new Error(humanFetchError(
        new Error((res && res.error) || ''), '大地图'));
    }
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
    const s = scenarios[presentedIndex >= 0 ? presentedIndex : activeIndex];
    envState = envResetToScene(envState, s && s.lighting, s && s.weather);
    applyEnv();
  });
  syncEnvControls();
}

/* ── StatsView 浮层收敛（D3/V-C8 登记）：本页默认隐藏，按钮显式开关 ── */
function wireStatsToggle() {
  if (statsWired) return;
  statsWired = true;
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
  if (modelWatchStarted) return;
  modelWatchStarted = true;
  const started = performance.now();
  let dismissed = false;
  document.getElementById('model-chip-dismiss').addEventListener('click', () => {
    dismissed = true;
    els.modelChip.style.display = 'none';
  });
  document.getElementById('model-chip-reload').addEventListener('click', () => location.reload());
  const tick = () => {
    if (dismissed) return;
    const status = modelCacheStatus();
    const state = modelLoadState(status, performance.now() - started);
    if (state === 'ready' && status.ready) {
      els.modelChip.style.display = 'none';
      return;   // 终态：全部模型出结果且无失败
    }
    if (state === 'pending') {
      // 关键模型已就绪、其余还在加载：芯片先不出现（不谎报），但必须
      // 继续轮询——truck 随后失败/挂起要能报 partial，不能停在这里。
      els.modelChip.style.display = 'none';
      setTimeout(tick, 600);
      return;
    }
    els.modelChip.style.display = 'flex';
    els.modelChipText.textContent = modelChipText(state, status);
    document.getElementById('model-chip-reload').style.display =
      state === 'partial' ? 'none' : 'inline-block';
    if (state === 'partial' && status.ready) return;   // 终态：等用户关闭
    // loading/degraded/未 ready 的 partial 继续轮询：机器忙时模型可能
    // 只是慢，加载完成后提示必须自愈消失/更新，不能永久钉成失败。
    setTimeout(tick, 600);
  };
  tick();
}

/** 成功呈现后才提交标题/meta/环境/URL：加载失败时画面与文字保持旧场景一致。 */
function commitHeader(i) {
  const s = scenarios[i];
  presentedIndex = i;
  els.list.querySelectorAll('.scene-item').forEach((el) => {
    el.classList.toggle('active', Number(el.dataset.index) === i);
  });
  els.title.textContent = s.name || s.file;
  els.pos.textContent = `${i + 1} / ${scenarios.length}`;
  const { summary, detail } = splitDescription(s.description);
  els.desc.textContent = summary;
  els.desc.classList.remove('expanded');
  if (els.descDetail) {
    els.descDetail.textContent = detail;
    els.descDetail.style.display = 'none';
  }
  els.descToggle.setAttribute('aria-expanded', 'false');
  els.descToggle.textContent = '展开说明';
  els.descToggle.style.display = detail ? 'inline-block' : 'none';
  els.meta.textContent = sceneMetaText(s);
  envState = envFromScene(envState, s.lighting, s.weather);
  syncEnvControls();
  const stem = String(s.file).split('/').pop().replace(/\.json$/, '');
  const url = new URL(location.href);
  url.searchParams.set('scene', stem);
  history.replaceState(null, '', url);
  if (els.prev) els.prev.disabled = i <= 0;
  if (els.next) els.next.disabled = i >= scenarios.length - 1;
  schedulePrefetch(i + 1);
}

/** 空闲预取下一场景分片（不含大地图），hover 时连地图一起预取。 */
function prefetchScene(i, withMap) {
  const s = scenarios[i];
  if (!s) return;
  const shard = shardUrl(SHOWCASE_DIR, s.shard);
  if (!shard) return;
  fetchJson(shard, '场景分片', { timeoutMs: timeoutForBytes(s.shard_bytes) })
    .then((data) => {
      if (withMap && data && data.map_ref) {
        const mapUrl = shardUrl(SHOWCASE_DIR, data.map_ref);
        if (mapUrl) fetchJson(mapUrl, '地图分片', { timeoutMs: timeoutForBytes(s.map_bytes) }).catch(() => {});
      }
    })
    .catch(() => {});
}

function schedulePrefetch(i) {
  if (i < 0 || i >= scenarios.length) return;
  const run = () => prefetchScene(i, false);
  if (typeof requestIdleCallback === 'function') requestIdleCallback(run, { timeout: 4000 });
  else setTimeout(run, 1500);
}

/** 选中并渲染第 i 个场景（分片按需拉取，切换竞态以 activeIndex 为准）。 */
async function selectScene(i) {
  if (i < 0 || i >= scenarios.length) return;
  activeIndex = i;
  const s = scenarios[i];
  const stem = String(s.file).split('/').pop().replace(/\.json$/, '');

  const shard = shardUrl(SHOWCASE_DIR, s.shard);
  if (!shard) {
    setMsg('这个场景的数据路径不合法，请重新生成分片后重试。', 'error', () => selectScene(i));
    return;
  }
  setMsg(`加载场景 ${s.name || stem}（${formatBytes(s.shard_bytes)}）…`);
  try {
    const data = await fetchJson(shard, '场景分片', { timeoutMs: timeoutForBytes(s.shard_bytes) });
    if (activeIndex !== i) return;
    if (!shardMatchesEntry(s, data)) {
      throw new Error('场景数据与清单对不上，请重新生成分片后重试');
    }
    const mapState = mapFileState(data.raw, data);
    let map = null;
    if (mapState.kind === 'missing') {
      // map_file 缺失/异形：呈现骨架但明示降级，绝不静默假成功。
      presentScene(scenarioToTopoData(data.raw, null), s);
      commitHeader(i);
      setMsg(degradedMapText(data.raw, mapState.reason),
        'error', () => selectScene(i));
      return;
    }
    if (mapState.kind === 'ref') {
      const mapUrl = shardUrl(SHOWCASE_DIR, data.map_ref);
      if (!mapUrl) throw new Error('地图数据路径不合法，请重新生成分片后重试');
      setMsg(`加载地图数据（${formatBytes(s.map_bytes)}）…`);
      map = await fetchJson(mapUrl, '地图分片', {
        timeoutMs: timeoutForBytes(s.map_bytes),
        totalBytes: s.map_bytes,
        onProgress: (got, total) => {
          if (activeIndex !== i) return;
          const pct = total > 0 ? ` ${Math.min(100, Math.round(got / total * 100))}%` : '';
          setMsg(`加载地图数据${pct}（${formatBytes(got)} / ${formatBytes(total || s.map_bytes)}）…`);
        },
      });
      if (activeIndex !== i) return;
    } else if (mapState.kind === 'skipped') {
      setMsg('加载大地图（经 /api/map/preview）…');
      try {
        map = await loadSkippedMap(mapState.mapId);
      } catch (err) {
        if (activeIndex !== i) return;
        // 大地图失败不挡场景本身：先把无路网版本呈现出来并明说降级。
        presentScene(scenarioToTopoData(data.raw, null), s);
        commitHeader(i);
        setMsg(degradedMapText(data.raw, humanFetchError(err, '大地图'))
          + '也可改在仪表盘「地图预览」中查看。',
          'error', () => selectScene(i));
        return;
      }
      if (activeIndex !== i) return;
    }
    presentScene(scenarioToTopoData(data.raw, map), s);
    commitHeader(i);
    setMsg('');
  } catch (err) {
    if (activeIndex !== i) return;
    console.error('[showcase] 加载/渲染场景失败:', err);
    // 标题/meta/环境保持画面上旧场景（presentedIndex），不先斩后奏。
    setMsg(`场景「${s.name || stem}」没加载上：${humanFetchError(err, '场景数据')}。画面仍是上一个场景，可重试。`,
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
      + (i === presentedIndex ? ' active' : '');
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
      badge.textContent = '已停用';
      item.appendChild(badge);
    }
    item.addEventListener('click', () => selectScene(i));
    item.addEventListener('mouseenter', () => prefetchScene(i, true));
    item.addEventListener('focus', () => prefetchScene(i, true));
    return item;
  }));
}

function wireControls() {
  document.querySelectorAll('[data-cam]').forEach((btn) => {
    btn.addEventListener('click', () => {
      setCameraMode(btn.getAttribute('data-cam'));
      syncCamButtons(btn.getAttribute('data-cam'));
    });
  });
  window.addEventListener('resize', () => resize3D());
  els.msgRetry.addEventListener('click', () => { if (retryAction) retryAction(); });
  const warnClose = document.getElementById('warn-close');
  if (warnClose) warnClose.addEventListener('click', () => setWarn(''));
  if (els.prev) els.prev.addEventListener('click', () => selectScene(Math.max(presentedIndex - 1, 0)));
  if (els.next) els.next.addEventListener('click', () => selectScene(Math.min(presentedIndex + 1, scenarios.length - 1)));
  els.descToggle.addEventListener('click', () => {
    const expanded = els.descToggle.getAttribute('aria-expanded') !== 'true';
    els.descToggle.setAttribute('aria-expanded', String(expanded));
    els.descToggle.textContent = expanded ? '收起说明' : '展开说明';
    if (els.descDetail) els.descDetail.style.display = expanded ? 'block' : 'none';
  });
  if (els.search) els.search.addEventListener('input', buildList);
  document.addEventListener('keydown', (e) => {
    const tag = e.target.tagName;
    if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return;
    const base = presentedIndex >= 0 ? presentedIndex : activeIndex;
    if (e.key === 'ArrowDown' || e.key === 'ArrowRight') selectScene(Math.min(base + 1, scenarios.length - 1));
    if (e.key === 'ArrowUp' || e.key === 'ArrowLeft') selectScene(Math.max(base - 1, 0));
  });
}

async function bootFromFile(file) {
  const raw = await fetchJsonWithTimeout(fetch, '/' + String(file).replace(/^\/+/, ''),
    { cache: 'no-cache' }, 30000, '文件预览');
  const mapState = mapFileState(raw, {});
  els.title.textContent = raw.name || file;
  const { summary, detail } = splitDescription(raw.description);
  els.desc.textContent = summary;
  if (els.descDetail) {
    els.descDetail.textContent = detail;
    els.descDetail.style.display = 'none';
  }
  els.descToggle.style.display = detail ? 'inline-block' : 'none';
  envState = envFromScene(envState, raw.lighting, raw.weather);
  presentScene(scenarioToTopoData(raw, null), raw);
  if (mapState.kind === 'missing' || mapState.kind === 'ref' || mapState.kind === 'skipped') {
    const edges = raw.road_network && Array.isArray(raw.road_network.edges)
      ? raw.road_network.edges.length : 0;
    setWarn('文件预览没加载地图：' + (edges > 0
      ? '画面里只有场景自带的道路，地图里的路网和建筑没显示。'
      : '画面里还没有路网。'));
  }
  setMsg('');
}

/** 拉清单并进入首个/深链场景。重试只重拉清单，不重复接线/初始化 3D。 */
async function loadManifest(params) {
  setMsg('加载场景清单…');
  let manifest;
  try {
    manifest = await fetchJson(INDEX_URL, '场景清单', { timeoutMs: 20000 });
  } catch (err) {
    console.error('[showcase] 加载 index.json 失败:', err);
    setMsg(`场景清单没拉下来：${humanFetchError(err, '场景清单')}。`
      + '若分片还没生成，请先运行 python3 tools/build_showcase.py。',
      'error', () => loadManifest(params));
    return;
  }
  const { entries, error } = parseIndex(manifest);
  scenarios = entries;
  if (scenarios.length === 0) {
    setMsg('没有可展示的场景' + (error ? '：' + error : ''), 'error', () => loadManifest(params));
    return;
  }
  buildList();
  const wanted = params.get('scene');
  const start = findSceneIndex(scenarios, wanted);
  const warnings = [];
  if (error) warnings.push(error);
  if (wanted && start < 0) {
    warnings.push(`链接指定的场景「${wanted}」不存在，已打开第一个场景。`);
  }
  await selectScene(start >= 0 ? start : 0);
  // 警告走独立警告卡：不覆盖 selectScene 的加载失败重试卡。
  if (warnings.length) setWarn(warnings.join(' '));
}

async function boot() {
  const params = new URLSearchParams(location.search);
  if (!wired) {
    wired = true;
    wireControls();
    wireEnvControls();
    setMsg('初始化 3D…');
    try {
      init3DScene(els.canvas);
      resize3D();
    } catch (err) {
      console.error('[showcase] 3D 初始化失败:', err);
      setMsg('3D 没启动起来，请确认浏览器已启用 WebGL 后重新加载。', 'error',
        () => location.reload());
      return;
    }
    wireStatsToggle();
    watchModelLoading();
  }

  const file = params.get('file');
  if (file) {
    setMsg('加载 ' + file + '…');
    try {
      await bootFromFile(file);
    } catch (err) {
      console.error('[showcase] 文件预览失败:', err);
      setMsg(`文件预览没打开：${humanFetchError(err, '文件数据')}。`, 'error', () => boot());
    }
    return;
  }
  await loadManifest(params);
}

boot();
