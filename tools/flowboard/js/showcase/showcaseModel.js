/**
 * showcaseModel.js — 展厅页纯逻辑（零 DOM / 零 THREE 依赖，可单测）
 *
 * F5-C1/F5-C2：把「清单校验 / 分片 URL 安全解析 / 环境（时段·天气）状态 /
 * 模型加载降级判定 / 文案格式化」从 main.js 的 DOM 胶水里拆出来，
 * 门禁 tests/vis_showcase_ui.test.mjs 直接 import 本模块断言。
 * main.js 只负责 fetch + DOM 渲染，不再内嵌这些判定口径。
 */

/** 时段选项（value 与 vis SkyEnv TIME_SLOTS / setUserEnvironment 同口径）。 */
export const LIGHTING_OPTIONS = [
  ['dawn', '拂晓 / 日出'],
  ['day', '正午 / 白天'],
  ['afternoon', '午后暖阳'],
  ['dusk', '黄昏 / 晚霞'],
  ['night', '夜晚 / 星空'],
];

/** 天气选项（value 与 vis SkyEnv WEATHER_MODES 同口径）。 */
export const WEATHER_OPTIONS = [
  ['clear', '晴朗'],
  ['cloudy', '多云'],
  ['overcast', '阴天'],
  ['rain', '中雨'],
  ['storm', '雷暴大雨'],
  ['snow', '雪景'],
  ['fog', '浓雾'],
  ['sandstorm', '沙尘'],
];

/** 天气 → 能见度（m），与驾驶舱 app.js setEnvironment 同一张表。 */
export const WEATHER_VISIBILITY_M = {
  clear: 1200, cloudy: 1000, overcast: 600, rain: 220,
  storm: 100, snow: 150, fog: 50, sandstorm: 80,
};

const LIGHTING_VALUES = new Set(LIGHTING_OPTIONS.map(([v]) => v));
const WEATHER_VALUES = new Set(WEATHER_OPTIONS.map(([v]) => v));

export function normalizeLighting(v) {
  if (v === 'noon' || v === 'morning') return 'day';
  return LIGHTING_VALUES.has(v) ? v : 'day';
}

export function normalizeWeather(v) {
  return WEATHER_VALUES.has(v) ? v : 'clear';
}

/**
 * 环境状态机：source='scene' 时跟随场景自带 lighting/weather；
 * 用户手动改过（source='user'）后切场景保持用户选择，直到点「恢复场景默认」。
 */
export function createEnvState() {
  return { lighting: 'day', weather: 'clear', source: 'scene' };
}

export function envFromScene(state, sceneLighting, sceneWeather) {
  if (state.source === 'user') return state;
  return {
    lighting: normalizeLighting(sceneLighting),
    weather: normalizeWeather(sceneWeather),
    source: 'scene',
  };
}

export function envFromUser(state, lighting, weather) {
  return {
    lighting: normalizeLighting(lighting != null ? lighting : state.lighting),
    weather: normalizeWeather(weather != null ? weather : state.weather),
    source: 'user',
  };
}

export function envResetToScene(state, sceneLighting, sceneWeather) {
  return envFromScene({ ...state, source: 'scene' }, sceneLighting, sceneWeather);
}

/** 给 vis setUserEnvironment 的载荷。 */
export function envPayload(state) {
  return {
    lighting: state.lighting,
    weather: state.weather,
    visibilityM: WEATHER_VISIBILITY_M[state.weather] || 1000,
  };
}

/** 字节数人话格式化（加载提示用，如 29.1 MB / 9.2 KB）。 */
export function formatBytes(n) {
  const v = Number(n);
  if (!Number.isFinite(v) || v < 0) return '未知大小';
  if (v < 1024) return `${Math.round(v)} B`;
  if (v < 1024 * 1024) return `${(v / 1024).toFixed(1)} KB`;
  return `${(v / 1024 / 1024).toFixed(1)} MB`;
}

/**
 * 分片相对路径 → 同源绝对 URL。只允许 showcase 目录下的
 * scenes/<stem>.json / maps/<id>.json，拒绝 .. / 绝对路径 / 外链，
 * 防止清单被污染时把 fetch 引到任意地址。
 */
export function shardUrl(baseDir, rel) {
  if (typeof rel !== 'string') return null;
  if (!/^(scenes|maps)\/[A-Za-z0-9._-]+\.json$/.test(rel)) return null;
  if (rel.includes('..')) return null;
  const base = String(baseDir || '').replace(/\/+$/, '');
  return `${base}/${rel}`;
}

/**
 * 校验 index.json 结构，返回 {entries, error}。
 * entries 每项至少要有 file/shard；坏项跳过并计数，不让一颗老鼠屎
 * 把整个展厅打成白屏，但要在 error 里如实报数（不静默吞）。
 */
export function parseIndex(manifest) {
  if (!manifest || !Array.isArray(manifest.scenarios)) {
    return { entries: [], error: '清单格式不正确（缺 scenarios 数组）' };
  }
  const entries = [];
  const problems = [];
  let bad = 0;
  let dup = 0;
  const seenFile = new Set();
  const seenShard = new Set();
  for (const s of manifest.scenarios) {
    if (!s || typeof s.file !== 'string' || !shardUrl('', s.shard)) { bad++; continue; }
    if (seenFile.has(s.file) || seenShard.has(s.shard)) { dup++; continue; }
    seenFile.add(s.file);
    seenShard.add(s.shard);
    entries.push(s);
  }
  if (bad > 0) problems.push(`清单中有 ${bad} 个条目损坏，已跳过`);
  if (dup > 0) problems.push(`清单中有 ${dup} 个重复条目，已去重`);
  if (typeof manifest.count === 'number' && manifest.count !== manifest.scenarios.length) {
    problems.push(`清单 count=${manifest.count} 与实际条目 ${manifest.scenarios.length} 不一致，请重新生成分片`);
  }
  return { entries, error: problems.length ? problems.join('；') : null };
}

/** 场景列表搜索过滤（名称/文件名子串，不分大小写）。 */
export function filterScenarios(entries, query) {
  const q = String(query || '').trim().toLowerCase();
  if (!q) return entries.map((entry, index) => ({ entry, index }));
  const out = [];
  entries.forEach((entry, index) => {
    const hay = `${entry.name || ''} ${entry.file || ''}`.toLowerCase();
    if (hay.includes(q)) out.push({ entry, index });
  });
  return out;
}

/** ?scene=<stem 或 name> 深链定位，找不到返回 -1（调用方回退首个并提示）。 */
export function findSceneIndex(entries, key) {
  if (!key) return -1;
  const k = String(key).toLowerCase();
  return entries.findIndex((s) => {
    const stem = String(s.file || '').split('/').pop().replace(/\.json$/, '');
    return stem.toLowerCase() === k || String(s.name || '').toLowerCase() === k;
  });
}

/** 顶部 meta 行文案（计数来自 index，地图场景 edges 可能为 0 时如实标注）。 */
export function sceneMetaText(entry) {
  const c = (entry && entry.counts) || {};
  const parts = [];
  if (c.edges > 0) parts.push(`道路段 ${c.edges}`);
  else if (entry && (entry.map_ref || entry.map_skipped)) parts.push('路网来自地图数据');
  parts.push(`车辆/行人 ${c.actors || 0}`);
  parts.push(`红绿灯 ${c.traffic_lights || 0}`);
  if (entry && entry.duration_s) parts.push(`时长 ${entry.duration_s}s`);
  // enabled=false 只出现在 suite 内被停用的场景；suite 外场景 enabled=true 仅展示。
  if (entry && entry.enabled === false) parts.push('已停用（suite 内 enabled=false，不参与回归）');
  else if (entry && entry.in_suite === false) parts.push('suite 外场景（仅展示）');
  return parts.join(' · ');
}

/**
 * 车辆模型加载状态判定（蓝方块降级的诚实提示口径）：
 *  - 关键模型 su7/sedan 任一已 loaded → 自车是完整车模，绝不判 degraded：
 *    全部就绪（或其余还在加载）→ 'ready'（不提示）；
 *    已 ready 但非关键模型（truck/suv/pedestrian）失败 → 'partial'
 *    （只提示那些车辆/行人用简模，不宣称自车是蓝方块）。
 *  - 关键模型都还没 loaded：未超时 → 'loading'；
 *    ready 仍无关键模型 / 关键模型全 failed / 超时 → 'degraded'（蓝方块警告+恢复路径）。
 * status 形状见 models.js modelCacheStatus()（failed 仅在 ready 后非空）。
 */
export const KEY_MODELS = ['su7', 'sedan'];
export function modelLoadState(status, elapsedMs, timeoutMs = 10000) {
  const s = status || {};
  const loaded = Array.isArray(s.loaded) ? s.loaded : [];
  const failed = Array.isArray(s.failed) ? s.failed : [];
  const keyLoaded = KEY_MODELS.some((m) => loaded.includes(m));
  if (keyLoaded) {
    const nonKeyFailed = failed.filter((m) => !KEY_MODELS.includes(m));
    if (s.ready && nonKeyFailed.length > 0) return 'partial';
    return 'ready';
  }
  if (s.ready) return 'degraded';
  if (KEY_MODELS.every((m) => failed.includes(m))) return 'degraded';
  if (elapsedMs >= timeoutMs) return 'degraded';
  return 'loading';
}

const MODEL_LABELS = { su7: 'SU7', sedan: '轿车', truck: '卡车', suv: 'SUV', pedestrian: '行人' };

/** 模型芯片文案（与画面一致：partial 时自车完整车模已就绪，不提蓝方块）。 */
export function modelChipText(state, status) {
  const failed = (status && Array.isArray(status.failed)) ? status.failed : [];
  if (state === 'loading') return '车辆模型加载中，当前先用简模占位…';
  if (state === 'partial') {
    const names = failed.filter((m) => !KEY_MODELS.includes(m))
      .map((m) => MODEL_LABELS[m] || m).join('、');
    return `自车完整车模已就绪；${names || '部分'}模型未加载，相关车辆/行人暂用简模。`;
  }
  if (state === 'degraded') {
    return '车辆模型尚未就绪，当前是简模占位（蓝方块）。加载完成后会自动切换；也可重新加载页面，或继续用简模浏览场景。';
  }
  return '';
}

/**
 * 场景分片的地图引用判定（防 map_file 缺失/异形时静默假成功）：
 *  - raw 无 map_file → 'none'
 *  - 有 map_ref 且与 map_file 的 map id 一致 → 'ref'
 *  - map_skipped（大地图走接口）且 map_file 可解析 id → 'skipped'
 *  - 其余（有 map_file 但无 ref/skipped、ref 与 map_file 对不上、
 *    map_file 异形解析不出 id）→ 'missing'，调用方必须明示降级。
 */
export function mapIdFromFile(mapFile) {
  if (!mapFile || typeof mapFile !== 'string') return null;
  const m = /(?:^|\/)maps\/([^/]+)\/map\.json$/.exec(mapFile.replace(/\\/g, '/'));
  return m ? m[1] : null;
}

export function mapFileState(raw, shard) {
  const mapFile = raw && raw.map_file;
  if (!mapFile) return { kind: 'none', mapId: null };
  const mapId = mapIdFromFile(mapFile);
  if (!mapId) return { kind: 'missing', mapId: null, reason: `map_file 路径异常：${mapFile}` };
  if (shard && shard.map_ref) {
    if (shard.map_ref !== `maps/${mapId}.json`) {
      return { kind: 'missing', mapId, reason: `地图分片 ${shard.map_ref} 与 map_file（${mapId}）对不上` };
    }
    return { kind: 'ref', mapId };
  }
  if (shard && shard.map_skipped) return { kind: 'skipped', mapId };
  return { kind: 'missing', mapId, reason: `场景引用地图 ${mapId}，但分片没有地图数据（文件缺失或未重新生成）` };
}

/** 分片内容与清单条目是否同一场景（防分片串话：点 A 显示 B）。 */
export function shardMatchesEntry(entry, shard) {
  return !!(entry && shard && typeof shard.file === 'string' && shard.file === entry.file);
}

/**
 * 带超时的 fetch：挂起超过 timeoutMs 主动 abort 并报人话错误，
 * 避免 pending Promise 把重选/重试永久锁死。fetchImpl 可注入便于单测。
 */
export async function fetchWithTimeout(fetchImpl, url, options, timeoutMs, label) {
  const ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null;
  const timer = ctrl ? setTimeout(() => ctrl.abort(), timeoutMs) : null;
  try {
    return await fetchImpl(url, { ...(options || {}), signal: ctrl ? ctrl.signal : undefined });
  } catch (err) {
    if (err && (err.name === 'AbortError' || (ctrl && ctrl.signal.aborted))) {
      throw new Error(`${label || '请求'}超时（${Math.round(timeoutMs / 1000)}s 未响应），可重试`);
    }
    throw err;
  } finally {
    if (timer) clearTimeout(timer);
  }
}

/**
 * 场景说明分层：首句作人可读摘要，其余工程细节折叠。
 * 描述原文多为工程黑话墙（参数/断言/模块名），首屏只给摘要。
 */
export function splitDescription(desc) {
  const text = String(desc || '').trim();
  if (!text) return { summary: '', detail: '' };
  const m = /^[^。；\n]{4,}?[。；]/.exec(text);
  if (m && m[0].length < text.length) {
    // 摘要去掉括号里的工程参数（min R≳500m 之类），原文在 detail 里完整保留。
    const summary = m[0].replace(/（[^）]*）/g, '').replace(/\([^)]*\)/g, '').trim();
    return { summary: summary || m[0].trim(), detail: text.slice(m[0].length).trim() };
  }
  if (text.length > 90) return { summary: text.slice(0, 90).trim() + '…', detail: text };
  return { summary: text, detail: '' };
}
