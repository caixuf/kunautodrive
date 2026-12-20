/**
 * vis_showcase_ui.test.mjs — F5-C1/F5-C2 展厅页纯逻辑 + 分片口径门禁
 *
 * 覆盖 showcaseModel.js（环境状态机 / 分片 URL 安全 / 清单校验 / 搜索 /
 * 深链 / meta 文案 / 模型降级判定）与 index.json 分片结构契约
 * （首屏体积预算、地图去重、旧 scenes.json 不得回潮）。
 * 由 run_vis_smoke.mjs 以 vis_ 前缀自动纳入 vis:check:smoke。
 */
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { ok, eq, done } from './test-utils.mjs';
import {
  createEnvState, envFromScene, envFromUser, envResetToScene, envPayload,
  formatBytes, shardUrl, parseIndex, filterScenarios, findSceneIndex,
  sceneMetaText, modelLoadState, modelChipText, mapFileState,
  shardMatchesEntry, fetchWithTimeout, fetchJsonWithTimeout, humanFetchError,
  splitDescription,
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
  const dupParsed = parseIndex({ count: 3, scenarios: [good, { ...good }, { file: 'scenarios/b.json', shard: 'scenes/b.json' }] });
  eq('重复条目去重', dupParsed.entries.length, 2);
  ok('重复条目如实报数', /重复条目/.test(dupParsed.error || ''));
  const countParsed = parseIndex({ count: 99, scenarios: [good] });
  ok('count 与实际不一致报错', /count=99/.test(countParsed.error || ''));
  ok('count 非数字报错', /count 不是数字/.test(
    parseIndex({ count: '51', scenarios: [good] }).error || ''));
  ok('count 为 null 报错', /count 不是数字/.test(
    parseIndex({ count: null, scenarios: [good] }).error || ''));
  const badRef = parseIndex({ count: 2, scenarios: [
    good, { file: 'scenarios/b.json', shard: 'scenes/b.json', map_ref: '../etc/passwd.json' }] });
  eq('非法 map_ref 条目跳过', badRef.entries.length, 1);
  ok('非法 map_ref 如实报数', /地图引用不合法/.test(badRef.error || ''));
  eq('合法 map_ref 保留', parseIndex({ scenarios: [
    { ...good, map_ref: 'maps/city_grid.json' }] }).entries.length, 1);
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
  ok('meta 停用文案与事实一致（suite 内 enabled=false）',
    meta.includes('已停用') && meta.includes('enabled=false') && !meta.includes('suite 外'));
  ok('meta suite 外仅展示标注',
    sceneMetaText({ counts: {}, in_suite: false, enabled: true }).includes('suite 外场景（仅展示）'));
  eq('formatBytes MB', formatBytes(29135832), '27.8 MB');
  eq('formatBytes KB', formatBytes(9216), '9.0 KB');
  eq('formatBytes 非法', formatBytes(NaN), '未知大小');
}

// ── 4. 模型加载降级判定（蓝方块诚实提示）──
// R5 同源口径：自车呈现只认 egoRendered（VehicleView 回报的实际渲染
// 模型），loaded 清单只点名其余模型。构造状态必须带 egoRendered。
{
  console.log('\n--- 4. 模型加载/降级判定 ---');
  eq('加载中（自车实际简模）', modelLoadState(
    { ready: false, loaded: [], failed: [], egoRendered: 'fallback' }, 1000), 'loading');
  eq('超时自车仍简模判降级', modelLoadState(
    { ready: false, loaded: [], failed: [], egoRendered: 'fallback' }, 10001), 'degraded');
  eq('自车实际 SU7+非关键挂判 partial', modelLoadState(
    { ready: true, loaded: ['su7'], failed: ['truck'], egoRendered: 'su7' }, 500), 'partial');
  eq('自车实际 SU7+全模型在判 ready', modelLoadState(
    { ready: true, loaded: ['su7', 'truck'], failed: [], egoRendered: 'su7' }, 500), 'ready');
  eq('就绪但自车实际简模判降级',
    modelLoadState({ ready: true, loaded: ['pedestrian'], failed: ['su7', 'sedan'],
                     egoRendered: 'fallback' }, 500), 'degraded');
  eq('关键模型提前全挂不等超时',
    modelLoadState({ ready: false, loaded: [], failed: ['su7', 'sedan'],
                     egoRendered: 'fallback' }, 100), 'degraded');
  eq('空状态（自车未渲染）按加载中', modelLoadState(null, 0), 'loading');
  // R2 竞态：自车实际完整车模、未 ready 且未超时判非终态 pending
  // （调用方继续轮询），其余模型挂起超时判 partial，不假 ready 停轮询。
  eq('自车实际 SU7+未ready+未超时判 pending 非终态',
    modelLoadState({ ready: false, loaded: ['su7'], failed: [], egoRendered: 'su7',
                     pending: ['sedan', 'truck', 'suv', 'pedestrian'] }, 1000), 'pending');
  eq('自车实际 SU7+未ready+超时判 partial（其余挂起）',
    modelLoadState({ ready: false, loaded: ['su7'], failed: [],
                     egoRendered: 'su7' }, 99999), 'partial');
  eq('自车实际轿车+超时判 partial',
    modelLoadState({ ready: false, loaded: ['sedan'], failed: [],
                     egoRendered: 'sedan' }, 99999), 'partial');
  eq('pending 随后 truck 失败判 partial',
    modelLoadState({ ready: true, loaded: ['su7', 'sedan', 'suv', 'pedestrian'],
                     failed: ['truck'], pending: [], egoRendered: 'su7' }, 2000), 'partial');
  eq('自车实际 SU7+sedan 失败并入 partial 不静默',
    modelLoadState({ ready: true, loaded: ['su7', 'truck'],
                     failed: ['sedan'], pending: [], egoRendered: 'su7' }, 500), 'partial');
  ok('partial 文案点名轿车（自车实际 SU7）',
    modelChipText('partial', { ready: true, failed: ['sedan'], egoRendered: 'su7' })
      .includes('轿车'));
  ok('挂起 partial 文案点名未完成模型',
    modelChipText('partial', { ready: false, loaded: ['su7'], failed: [],
                               pending: ['truck'], egoRendered: 'su7' }).includes('卡车')
    && modelChipText('partial', { ready: false, loaded: ['su7'], failed: [],
                                  pending: ['truck'], egoRendered: 'su7' })
      .includes('仍未加载完成'));
  eq('自车实际 SU7+非关键失败判 partial',
    modelLoadState({ ready: true, loaded: ['su7', 'sedan'],
                     failed: ['truck', 'pedestrian'], egoRendered: 'su7' }, 500), 'partial');
  ok('partial 文案不宣称蓝方块（自车实际 SU7）',
    !modelChipText('partial', { failed: ['truck'], egoRendered: 'su7' }).includes('蓝方块')
    && modelChipText('partial', { failed: ['truck'], egoRendered: 'su7' })
      .includes('完整车模已就绪'));
  ok('degraded 文案明示自车暂用简模+蓝方块',
    modelChipText('degraded', { egoRendered: 'fallback' }).includes('自车暂用简模')
    && modelChipText('degraded', { egoRendered: 'fallback' }).includes('蓝方块'));
  // R4/R5：自车实际轿车、SU7 挂起/失败时明说已用轿车模型且不点名
  // SU7，其余未好模型照常点名——前提是 egoRendered 真的是 sedan。
  {
    const hung = modelChipText('partial', { ready: false, loaded: ['sedan'],
      failed: [], pending: ['su7', 'truck'], egoRendered: 'sedan' });
    ok('自车实际轿车+SU7 挂起：明说自车已用轿车模型', hung.includes('自车已用轿车模型'));
    ok('自车实际轿车+SU7 挂起：不点名 SU7、仍点名卡车',
      !hung.includes('SU7') && hung.includes('卡车'));
    const failedSu7 = modelChipText('partial', { ready: true,
      loaded: ['sedan', 'truck', 'suv', 'pedestrian'], failed: ['su7'],
      pending: [], egoRendered: 'sedan' });
    ok('自车实际轿车+仅 SU7 失败：不点名 SU7、不宣称完整车模',
      !failedSu7.includes('SU7') && failedSu7.includes('自车已用轿车模型'));
    const su7In = modelChipText('partial', { ready: false, loaded: ['su7'],
      failed: [], pending: ['sedan', 'truck'], egoRendered: 'su7' });
    ok('自车实际 SU7+sedan 挂起：完整车模口径且点名轿车',
      su7In.includes('完整车模已就绪') && su7In.includes('轿车'));
  }
  // R5 矛盾回归（体验席抓）：sedan 已 loaded 但自车实际还是蓝方块时，
  // 绝不判 partial、绝不宣称已用轿车模型——文案与画面同源。
  {
    const st = { ready: false, loaded: ['sedan', 'suv', 'pedestrian'],
                 failed: [], pending: ['su7', 'truck'], egoRendered: 'fallback' };
    eq('sedan loaded 但自车实际简模+超时判 degraded 不判 partial',
      modelLoadState(st, 99999), 'degraded');
    const txt = modelChipText(modelLoadState(st, 99999), st);
    ok('sedan loaded 但自车实际简模：文案说暂用简模、不谎报轿车',
      txt.includes('自车暂用简模') && !txt.includes('已用轿车模型'));
    const stReady = { ...st, ready: true, failed: ['su7', 'truck'], pending: [] };
    eq('sedan loaded+终态但自车实际简模仍判 degraded',
      modelLoadState(stReady, 500), 'degraded');
    // 反向：loaded 清单没报 sedan、但自车实际已是轿车 → 以实际为准。
    const stActual = { ready: true, loaded: [], failed: ['truck'],
                       pending: [], egoRendered: 'sedan' };
    eq('loaded 清单缺 sedan 但自车实际轿车判 partial',
      modelLoadState(stActual, 500), 'partial');
    ok('自车实际轿车文案不被 loaded 清单带偏',
      modelChipText('partial', stActual).includes('自车已用轿车模型'));
    // 自车还没渲染（egoRendered null）不许宣称任何完整车模。
    eq('egoRendered 未知+超时判 degraded 不判 partial',
      modelLoadState({ ready: false, loaded: ['sedan'], failed: [],
                       egoRendered: null }, 99999), 'degraded');
    ok('egoRendered 未知文案只说暂用简模',
      modelChipText('partial', { failed: ['truck'], egoRendered: null })
        .includes('自车暂用简模'));
  }
}

// ── 4b. map_file 缺失/异形判定 + 分片串话 + fetch 超时 + 说明分层 ──
{
  console.log('\n--- 4b. 地图引用/串话/超时/说明 ---');
  eq('无 map_file 为 none', mapFileState({}, {}).kind, 'none');
  eq('ref 一致为 ref',
    mapFileState({ map_file: '../maps/city_grid/map.json' }, { map_ref: 'maps/city_grid.json' }).kind, 'ref');
  eq('大地图 skipped',
    mapFileState({ map_file: '../maps/osm_zhengdong/map.json' }, { map_skipped: true }).kind, 'skipped');
  eq('map_file 有但无 ref/skipped 判 missing（硬伤回归）',
    mapFileState({ map_file: '../maps/ghost/map.json' }, {}).kind, 'missing');
  eq('map_file 异形判 missing',
    mapFileState({ map_file: 'weird/path.json' }, {}).kind, 'missing');
  eq('ref 与 map_file 对不上判 missing',
    mapFileState({ map_file: '../maps/a/map.json' }, { map_ref: 'maps/b.json' }).kind, 'missing');
  ok('分片与清单一致', shardMatchesEntry({ file: 'scenarios/a.json' }, { file: 'scenarios/a.json' }));
  ok('分片串话被拒', !shardMatchesEntry({ file: 'scenarios/a.json' }, { file: 'scenarios/b.json' }));
  const split = splitDescription('综合直路场景：双向 4 车道。NPC 用旧格式世界坐标，flowsim 投影。');
  eq('说明首句作摘要', split.summary, '综合直路场景：双向 4 车道。');
  ok('工程细节折叠', split.detail.includes('flowsim'));
  const single = splitDescription(
    '综合直路+S弯场景：3000m 双向 4 车道，前 350m/后 700m 直道（两端物理掉头），'
    + '中段缓 S 弯（峰值横向约 ±35m，min R≳500m）。');
  ok('单句超长摘要去工程参数括号',
    !single.summary.includes('min R') && !single.summary.includes('两端物理掉头')
    && single.summary.includes('双向 4 车道'));
  ok('单句原文整段进 detail', single.detail.includes('min R'));
}
{
  // fetch 超时：挂起的 fetch 必须被 abort 并报人话，不锁死重试。
  const hanging = (url, opts) => new Promise((_, reject) => {
    opts.signal.addEventListener('abort', () => {
      const e = new Error('aborted'); e.name = 'AbortError'; reject(e);
    });
  });
  let timeoutErr = null;
  try { await fetchWithTimeout(hanging, '/x', {}, 30, '场景分片'); } catch (e) { timeoutErr = e; }
  ok('fetch 挂起超时报错', !!timeoutErr && /超时/.test(timeoutErr.message));
  // 负例：响应头立刻到、body 慢滴/半开永不结束 → 超时必须覆盖 body，
  // 否则 Promise 缓存锁死、重试重拉不了。
  const slowDrip = (url, opts) => Promise.resolve({
    ok: true, status: 200,
    headers: { get: () => null },
    body: { getReader: () => ({ read: () => new Promise((_, reject) => {
      opts.signal.addEventListener('abort', () => {
        const e = new Error('aborted'); e.name = 'AbortError'; reject(e);
      });
    }) }) },
    json: () => new Promise((_, reject) => {
      opts.signal.addEventListener('abort', () => {
        const e = new Error('aborted'); e.name = 'AbortError'; reject(e);
      });
    }),
  });
  let dripErr = null;
  try {
    await fetchJsonWithTimeout(slowDrip, '/x', {}, 30, '地图分片', () => {}, 100);
  } catch (e) { dripErr = e; }
  ok('body 慢滴(reader)超时报错不锁死', !!dripErr && /超时/.test(dripErr.message));
  let jsonErr = null;
  try { await fetchJsonWithTimeout(slowDrip, '/x', {}, 30, '场景分片'); }
  catch (e) { jsonErr = e; }
  ok('body 半开(json)超时报错不锁死', !!jsonErr && /超时/.test(jsonErr.message));
  const goodJson = () => Promise.resolve({
    ok: true, status: 200, headers: { get: () => null },
    json: async () => ({ hello: 1 }),
  });
  eq('正常 json 读完返回', (await fetchJsonWithTimeout(goodJson, '/x', {}, 1000, 'x')).hello, 1);
  ok('Failed to fetch 转人话不上屏英文',
    !humanFetchError(new TypeError('Failed to fetch'), '场景数据').includes('Failed')
    && humanFetchError(new TypeError('Failed to fetch'), '场景数据').includes('连不上服务'));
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
    // 真断言：city_grid 被两个场景引用，磁盘上只能有一份文件；
    // maps/ 目录文件数 == 唯一引用数（无多余分片）。
    eq('city_grid 双引单份', refs.filter((r) => r === 'maps/city_grid.json').length, 2);
    const mapFiles = fs.readdirSync(path.join(SHOWCASE_DIR, 'maps'))
      .filter((f) => f.endsWith('.json'));
    eq('地图分片文件数 == 唯一引用数', mapFiles.length, uniqueRefs.size);
    ok('city_grid 分片文件恰一份',
      mapFiles.filter((f) => f === 'city_grid.json').length === 1);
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

// ── 5b. --check 挂门禁 + 生成器负例（map_file 缺失/异形必须报错退出）──
{
  console.log('\n--- 5b. build_showcase --check 门禁 + 负例 ---');
  const check = spawnSync('python3', ['tools/build_showcase.py', '--check'],
    { cwd: REPO, encoding: 'utf-8', timeout: 120000 });
  ok('build_showcase.py --check 通过（分片/地图/index 全量比对）', check.status === 0);
  if (check.status !== 0) console.log('        ' + (check.stderr || check.stdout || '').slice(0, 500));

  // 负例探针：在临时目录造场景，map_file 缺失/异形时生成器必须非零退出。
  const probe = (mapFile) => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'showcase-probe-'));
    fs.mkdirSync(path.join(dir, 'scenarios'), { recursive: true });
    fs.mkdirSync(path.join(dir, 'maps'), { recursive: true });
    fs.writeFileSync(path.join(dir, 'scenarios', 'suite.json'),
      JSON.stringify({ scenarios: [{ file: 'scenarios/probe.json', enabled: true }] }));
    fs.writeFileSync(path.join(dir, 'scenarios', 'probe.json'),
      JSON.stringify({ name: 'probe', map_file: mapFile }));
    const code = [
      'import importlib.util, sys',
      `spec = importlib.util.spec_from_file_location("bs", ${JSON.stringify(path.join(REPO, 'tools/build_showcase.py'))})`,
      'bs = importlib.util.module_from_spec(spec); spec.loader.exec_module(bs)',
      `bs.REPO_ROOT = ${JSON.stringify(dir)}`,
      `bs.SCENARIOS_DIR = ${JSON.stringify(path.join(dir, 'scenarios'))}`,
      `bs.SUITE_PATH = ${JSON.stringify(path.join(dir, 'scenarios', 'suite.json'))}`,
      'bs.build_outputs()',
    ].join('\n');
    const r = spawnSync('python3', ['-c', code], { encoding: 'utf-8', timeout: 60000 });
    fs.rmSync(dir, { recursive: true, force: true });
    return r;
  };
  const missing = probe('../maps/ghost_map/map.json');
  ok('生成器拒绝 map_file 指向不存在的地图', missing.status !== 0
    && /不存在/.test(missing.stderr + missing.stdout));
  const weird = probe('somewhere/else.json');
  ok('生成器拒绝异形 map_file 路径', weird.status !== 0
    && /路径异常/.test(weird.stderr + weird.stdout));
  // --check 必须查 showcase 根多余 json：existing_shard_files 含根目录
  // .json，多余文件才会进 stale 列表被 --check 报出。
  {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'showcase-root-'));
    fs.mkdirSync(path.join(dir, 'scenes'), { recursive: true });
    fs.mkdirSync(path.join(dir, 'maps'), { recursive: true });
    fs.writeFileSync(path.join(dir, 'index.json'), '{}');
    fs.writeFileSync(path.join(dir, 'stray.json'), '{}');
    const code = [
      'import importlib.util',
      `spec = importlib.util.spec_from_file_location("bs", ${JSON.stringify(path.join(REPO, 'tools/build_showcase.py'))})`,
      'bs = importlib.util.module_from_spec(spec); spec.loader.exec_module(bs)',
      `bs.OUT_DIR = ${JSON.stringify(dir)}`,
      `bs.SCENES_DIR = ${JSON.stringify(path.join(dir, 'scenes'))}`,
      `bs.MAPS_DIR = ${JSON.stringify(path.join(dir, 'maps'))}`,
      `bs.INDEX_PATH = ${JSON.stringify(path.join(dir, 'index.json'))}`,
      'import os; print(sorted(os.path.basename(p) for p in bs.existing_shard_files()))',
    ].join('\n');
    const r = spawnSync('python3', ['-c', code], { encoding: 'utf-8', timeout: 60000 });
    fs.rmSync(dir, { recursive: true, force: true });
    ok('--check 覆盖 showcase 根多余 json', r.status === 0
      && r.stdout.includes('stray.json'));
  }
}

// ── 6. 页面契约（静态检查，防回潮）──
{
  console.log('\n--- 6. 展厅/杂项页静态契约 ---');
  const read = (rel) => fs.readFileSync(path.join(REPO, rel), 'utf-8');
  const showcaseHtml = read('tools/flowboard/showcase.html');
  const showcaseMain = read('tools/flowboard/js/showcase/main.js');
  ok('展厅说明卡实底（不再压天空，token 单源）', showcaseHtml.includes('color-mix(in srgb,var(--bg) 88%,transparent)'));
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
  // CDN 契约扩面：五页都不得有外链脚本/样式（tailwind/lucide/unpkg/jsdelivr 类）。
  const pages = {
    'showcase.html': showcaseHtml,
    'map_preview.html': read('tools/flowboard/map_preview.html'),
    'su7_render_test.html': su7,
    'docs/scene.html': docsScene,
    'vehicle_lab.html': vehicleLab,
  };
  const cdnRe = /(?:src|href)\s*=\s*["']https?:\/\/|(?:import|fetch)\s*\(\s*["']https?:\/\//;
  ok('CDN 契约正则覆盖单引号外链',
    cdnRe.test("<script src='https://evil.example/x.js'>")
    && cdnRe.test("await import('https://evil.example/x.js')"));
  for (const [name, html] of Object.entries(pages)) {
    ok(`${name} 无外链 CDN 资源`,
      !cdnRe.test(html)
      && !/unpkg\.com|cdn\.jsdelivr|cdn\.tailwindcss|tailwindcss\.com|lucide/.test(
        html.replace(/<!--[^]*?-->/g, '').replace(/\/\/[^\n]*/g, '')));
  }
  // docs/scene 工具类覆盖：markup 用到的每个 class 都必须有本地 CSS 定义。
  {
    const used = new Set();
    for (const m of docsScene.matchAll(/class="([^"]+)"/g)) {
      for (const c of m[1].split(/\s+/)) if (c) used.add(c);
    }
    for (const m of docsScene.matchAll(/classList\.(?:add|remove|toggle)\('([^']+)'/g)) {
      used.add(m[1]);
    }
    // 只在 <style> 块里查定义：JS 里的 querySelectorAll('.lane-btn')
    // 不是 CSS 定义，旧口径全文 includes 会假阳性放过缺失类。
    const styleText = [...docsScene.matchAll(/<style[^>]*>([^]*?)<\/style>/g)]
      .map((m) => m[1]).join('\n');
    const missing = [...used].filter((c) => {
      // CSS 选择器里特殊字符带字面反斜杠（如 .left-1\/2），按字符串查。
      const esc = c.replace(/[^a-zA-Z0-9_-]/g, (ch) => '\\' + ch);
      return !styleText.includes('.' + esc) && !styleText.includes('.' + c);
    });
    eq('docs/scene 工具类全覆盖（缺失: ' + missing.join(',') + '）', missing.length, 0);
    ok('docs/scene 含 bg-muted-foreground/text-primary-foreground 定义',
      docsScene.includes('.bg-muted-foreground') && docsScene.includes('.text-primary-foreground'));
    ok('docs/scene 天空 shader uniform 名一致（无黑带）',
      docsScene.includes('uniform vec3 topColor') && !docsScene.includes('uniform vec3 t;'));
  }
  ok('展厅有上一/下一按钮与警告卡',
    showcaseHtml.includes('id="scene-prev"') && showcaseHtml.includes('id="scene-next"')
    && showcaseHtml.includes('id="showcase-warn"'));
  ok('vehicle_lab 固定步长累加器', vehicleLab.includes('accumulator'));
  ok('SU7 页动态 import 失败出错误卡 + hashchange 同步',
    su7.includes("await import('/tools/flowboard/js/utils.js')")
    && su7.includes('hashchange'));
  ok('SU7/docs 错误卡后不 throw（pageerror 0 口径）',
    !su7.includes('throw e') && !docsScene.includes('throw e2'));
  ok('docs/scene 无 importmap 裸说明符钉死、兜底改写 three 引用',
    !docsScene.includes('type="importmap"')
    && docsScene.includes('from \'" + threeUrl'));
  ok('展厅失败卡重试按钮 nowrap 不竖排',
    showcaseHtml.includes('#msg-retry') && showcaseHtml.includes('white-space: nowrap'));
  ok('vehicle_lab 车体放大口径 + 车头标识 + 公式不折行',
    vehicleLab.includes('/ 9.5') && vehicleLab.includes('车头')
    && vehicleLab.includes('white-space: pre;'));
  ok('vehicle_lab 页头说人话（无 bicycle/step_bicycle/heading/crab 黑话上屏）',
    vehicleLab.includes('车辆转弯实验台') && vehicleLab.includes('横滑指数')
    && !vehicleLab.includes('纯本地 bicycle') && !vehicleLab.includes('crab 指数'));
  // R5 自车真切换 + 同源回报：SU7 没到时自车用轿车模型呈现，实际
  // 渲染模型由 VehicleView 回报，芯片判定不许退回 loaded 清单推断。
  {
    const vv = read('tools/flowboard/js/vis/view/VehicleView.js');
    const models = read('tools/flowboard/js/models.js');
    const sm = read('tools/flowboard/js/showcase/showcaseModel.js');
    ok('自车选型 SU7→轿车→简模真切换',
      vv.includes("hasModel('su7') ? 'su7'")
      && vv.includes("hasModel('sedan') ? 'sedan'"));
    ok('轿车替身后 SU7 到达可升级换模（modelType 追踪）',
      vv.includes('entry.modelType !== type')
      && vv.includes('entry.modelType = type'));
    ok('VehicleView 回报自车实际渲染模型',
      vv.includes("reportEgoRenderedModel(entry.modelData ? entry.modelType : 'fallback')")
      && models.includes('egoRendered: _egoRendered'));
    ok('芯片判定只认 egoRendered 不认 loaded 推断',
      sm.includes("s.egoRendered === 'su7' || s.egoRendered === 'sedan'")
      && !sm.includes('KEY_MODELS.some'));
  }
  // R4 SU7 正后视角：尾灯带必须在车尾面外（旧 -2.18 埋进车身看不见红），
  // 保险杠收窄降高不再是整块灰平板，前灯暖黄与尾灯红区分。
  {
    const utils = read('tools/flowboard/js/utils.js');
    ok('SU7 贯穿尾灯带外移到车尾面外且为红色',
      utils.includes('ledBar.position.set(-2.26, 0.66, 0)')
      && utils.includes('color: 0xc40000'));
    ok('SU7 保险杠收窄降高 + 深色饰条（非镀铬灰大板）',
      utils.includes('BoxGeometry(0.14, 0.22, 1.66')
      && utils.includes('bumperMat'));
    ok('SU7 前灯暖黄（与尾灯红区分）', utils.includes('emissive: 0xffa63d'));
    ok('SU7 高位刹车灯不再悬空（合并口径：贴后窗下沿，V-C3 R6）',
      utils.includes('highBrake.position.set(-1.08, 0.99, 0)'));
  }
}

done();
