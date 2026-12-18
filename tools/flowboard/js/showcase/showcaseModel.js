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
  let bad = 0;
  for (const s of manifest.scenarios) {
    if (!s || typeof s.file !== 'string' || !shardUrl('', s.shard)) { bad++; continue; }
    entries.push(s);
  }
  return {
    entries,
    error: bad > 0 ? `清单中有 ${bad} 个条目损坏，已跳过` : null,
  };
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
  if (entry && entry.enabled === false) parts.push('未启用（suite 外场景）');
  return parts.join(' · ');
}

/**
 * 车辆模型加载状态判定（蓝方块降级的诚实提示口径）：
 *  - status.ready 且 su7/sedan 至少一个 loaded → 'ready'（不提示）
 *  - 未 ready 且未超时 → 'loading'（显示加载中）
 *  - ready 但关键模型 failed，或超时仍未 ready → 'degraded'（简模占位警告+恢复路径）
 * status 形状见 models.js modelCacheStatus()。
 */
export function modelLoadState(status, elapsedMs, timeoutMs = 10000) {
  const s = status || {};
  const loaded = Array.isArray(s.loaded) ? s.loaded : [];
  const failed = Array.isArray(s.failed) ? s.failed : [];
  const keyLoaded = loaded.includes('su7') || loaded.includes('sedan');
  if (s.ready && keyLoaded) return 'ready';
  if (s.ready && !keyLoaded) return 'degraded';
  if (failed.includes('su7') && failed.includes('sedan')) return 'degraded';
  if (elapsedMs >= timeoutMs) return 'degraded';
  return 'loading';
}
