/**
 * vis_showcase_ui.test.mjs — F5-C1/F5-C2 展厅页纯逻辑 + 分片口径门禁
 *
 * 覆盖 showcaseModel.js（环境状态机 / 分片 URL 安全 / 清单校验 / 搜索 /
 * 深链 / meta 文案 / 模型降级判定）与 index.json 分片结构契约
 * （首屏体积预算、地图去重、旧 scenes.json 不得回潮）。
 * 由 run_vis_smoke.mjs 以 vis_ 前缀自动纳入 vis:check:smoke。
 */
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { ok, eq, done } from './test-utils.mjs';
import {
  createEnvState, envFromScene, envFromUser, envResetToScene, envPayload,
  formatBytes, shardUrl, parseIndex, filterScenarios, findSceneIndex,
  sceneMetaText, modelLoadState,
} from '../tools/flowboard/js/showcase/showcaseModel.js';

const REPO = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const SHOWCASE_DIR = path.join(REPO, 'tools/flowboard/showcase');

console.log('=== showcase UI 纯逻辑 + 分片口径门禁 ===\n');

// ── 1. 环境状态机 ──
{
  console.log('--- 1. 时段/天气环境状态 ---');
  let st = createEnvState();
  eq('初始跟随场景 day/clear', st.lighting + '/' + st.weather + '/' + st.source, 'day/clear/scene');
  st = envFromScene(st, 'night', 'rain');
  eq('跟随场景采用场景环境', st.lighting + '/' + st.weather, 'night/rain');
  st = envFromUser(st, 'dusk', null);
  eq('用户改时段后 source=user 且天气保留', st.lighting + '/' + st.weather + '/' + st.source, 'dusk/rain/user');
  st = envFromScene(st, 'day', 'clear');
  eq('用户态切场景不被场景环境覆盖', st.lighting + '/' + st.weather, 'dusk/rain');
  st = envResetToScene(st, 'day', 'fog');
  eq('恢复场景默认', st.lighting + '/' + st.weather + '/' + st.source, 'day/fog/scene');
  eq('非法时段回退 day', envFromScene(createEnvState(), 'bogus', 'clear').lighting, 'day');
  eq('noon 归一 day', envFromScene(createEnvState(), 'noon', 'clear').lighting, 'day');
  eq('非法天气回退 clear', envFromScene(createEnvState(), 'day', 'hail').weather, 'clear');
  eq('envPayload 带能见度', envPayload({ lighting: 'day', weather: 'fog' }).visibilityM, 50);
}

// ── 2. 分片 URL 安全 ──
{
  console.log('\n--- 2. 分片 URL 安全解析 ---');
  eq('合法场景分片', shardUrl('/tools/flowboard/showcase', 'scenes/straight_road.json'),
    '/tools/flowboard/showcase/scenes/straight_road.json');
  eq('合法地图分片', shardUrl('/x', 'maps/osm_lujiazui_v2.json'), '/x/maps/osm_lujiazui_v2.json');
  ok('拒绝 .. 穿越', shardUrl('/x', 'scenes/../secret.json') === null);
  ok('拒绝绝对路径', shardUrl('/x', '/etc/passwd.json') === null);
  ok('拒绝外链', shardUrl('/x', 'https://evil.example/scenes/a.json') === null);
  ok('拒绝非 json', shardUrl('/x', 'scenes/a.js') === null);
  ok('拒绝空值', shardUrl('/x', null) === null && shardUrl('/x', '') === null);
}

// ── 3. 清单校验 / 搜索 / 深链 / meta ──
{
  console.log('\n--- 3. 清单校验与列表逻辑 ---');
  const good = { file: 'scenarios/a.json', name: 'alpha', shard: 'scenes/a.json' };
  const parsed = parseIndex({ scenarios: [good, { file: 'x' }, null] });
  eq('坏条目跳过计数', parsed.entries.length, 1);
  ok('坏条目如实报数不静默', /2 个条目损坏/.test(parsed.error || ''));
  ok('缺 scenarios 报错', parseIndex({}).error !== null);
  const entries = [
    { file: 'scenarios/straight_road.json', name: 'straight_road' },
    { file: 'scenarios/osm_munich.json', name: 'osm_munich' },
  ];
  eq('搜索过滤', filterScenarios(entries, 'MUNICH').length, 1);
  eq('空搜索全量带原索引', filterScenarios(entries, '')[1].index, 1);
  eq('深链按 stem 定位', findSceneIndex(entries, 'osm_munich'), 1);
  eq('深链不存在返回 -1', findSceneIndex(entries, 'nope'), -1);
  const meta = sceneMetaText({
    counts: { edges: 0, actors: 3, traffic_lights: 1 }, map_ref: 'maps/x.json',
    duration_s: 45, enabled: false,
  });
  ok('地图场景 meta 不谎报道路段 0', meta.includes('路网来自地图数据') && !meta.includes('道路段 0'));
  ok('meta 标注未启用', meta.includes('未启用'));
  eq('formatBytes MB', formatBytes(29135832), '27.8 MB');
  eq('formatBytes KB', formatBytes(9216), '9.0 KB');
  eq('formatBytes 非法', formatBytes(NaN), '未知大小');
}

// ── 4. 模型加载降级判定（蓝方块诚实提示）──
{
  console.log('\n--- 4. 模型加载/降级判定 ---');
  eq('加载中', modelLoadState({ ready: false, loaded: [], failed: [] }, 1000), 'loading');
  eq('超时未就绪判降级', modelLoadState({ ready: false, loaded: [], failed: [] }, 10001), 'degraded');
  eq('就绪且关键模型在', modelLoadState({ ready: true, loaded: ['su7'], failed: ['truck'] }, 500), 'ready');
  eq('就绪但关键模型全挂判降级',
    modelLoadState({ ready: true, loaded: ['pedestrian'], failed: ['su7', 'sedan'] }, 500), 'degraded');
  eq('关键模型提前全挂不等超时',
    modelLoadState({ ready: false, loaded: [], failed: ['su7', 'sedan'] }, 100), 'degraded');
  eq('空状态按加载中', modelLoadState(null, 0), 'loading');
}

// ── 5. 分片结构契约（真实生成物）──
{
  console.log('\n--- 5. index + 分片结构契约 ---');
  const indexPath = path.join(SHOWCASE_DIR, 'index.json');
  ok('index.json 存在（跑 python3 tools/build_showcase.py 生成）', fs.existsSync(indexPath));
  ok('旧口径 scenes.json 已退役', !fs.existsSync(path.join(SHOWCASE_DIR, 'scenes.json')));
  if (fs.existsSync(indexPath)) {
    const indexBytes = fs.statSync(indexPath).size;
    const manifest = JSON.parse(fs.readFileSync(indexPath, 'utf-8'));
    const { entries, error } = parseIndex(manifest);
    ok('清单条目全部合法', error === null && entries.length === manifest.count);
    // 首屏预算：清单 + 首个场景分片必须在 256KB 内（旧口径单文件 29MB）。
    const firstShard = entries[0] && path.join(SHOWCASE_DIR, entries[0].shard);
    const firstBytes = firstShard && fs.existsSync(firstShard) ? fs.statSync(firstShard).size : Infinity;
    ok(`首屏体积预算 index(${indexBytes})+首分片(${firstBytes}) < 256KB`,
      indexBytes + firstBytes < 256 * 1024);
    // 地图去重：被多个场景引用的 map_ref 只能有一份文件（city_grid 双引）。
    const refs = entries.map((e) => e.map_ref).filter(Boolean);
    const uniqueRefs = new Set(refs);
    ok('地图引用去重（引用数 >= 唯一地图数）', refs.length >= uniqueRefs.size);
    let missing = 0;
    for (const e of entries) {
      if (!fs.existsSync(path.join(SHOWCASE_DIR, e.shard))) missing++;
      if (e.map_ref && !fs.existsSync(path.join(SHOWCASE_DIR, e.map_ref))) missing++;
    }
    eq('分片文件齐全', missing, 0);
    // 分片字节数与清单自报一致（加载提示不谎报大小）。
    let sizeMismatch = 0;
    for (const e of entries) {
      const p = path.join(SHOWCASE_DIR, e.shard);
      if (fs.existsSync(p) && fs.statSync(p).size !== e.shard_bytes) sizeMismatch++;
    }
    eq('清单 shard_bytes 与实际一致', sizeMismatch, 0);
  }
}

// ── 6. 页面契约（静态检查，防回潮）──
{
  console.log('\n--- 6. 展厅/杂项页静态契约 ---');
  const read = (rel) => fs.readFileSync(path.join(REPO, rel), 'utf-8');
  const showcaseHtml = read('tools/flowboard/showcase.html');
  const showcaseMain = read('tools/flowboard/js/showcase/main.js');
  ok('展厅说明卡实底（不再压天空）', showcaseHtml.includes('rgba(13, 17, 23, .88)'));
  ok('展厅有时段/天气控件', showcaseHtml.includes('id="env-lighting"') && showcaseHtml.includes('id="env-weather"'));
  ok('展厅 StatsView 默认隐藏可开关',
    showcaseHtml.includes('id="stats-toggle"') && showcaseMain.includes("getElementById('stats-view')"));
  ok('展厅不再拉旧 scenes.json', !showcaseMain.includes('showcase/scenes.json'));
  ok('展厅无 innerHTML 拼接', !/\.innerHTML\s*=/.test(showcaseMain));
  const su7 = read('tools/flowboard/su7_render_test.html');
  ok('SU7 页无 CDN 依赖', !su7.includes('unpkg.com') && !su7.includes('cdn.jsdelivr'));
  const docsScene = read('docs/scene.html');
  ok('docs/scene 无 CDN 依赖', !docsScene.includes('unpkg.com') && !docsScene.includes('cdn.jsdelivr'));
  const vehicleLab = read('tools/vehicle_lab.html');
  ok('vehicle_lab 画布不再固定 900px 溢出', !vehicleLab.includes('width="900"'));
  ok('vehicle_lab 无 innerHTML 拼接', !/\.innerHTML\s*=/.test(vehicleLab));
}

done();
