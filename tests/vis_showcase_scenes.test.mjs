/**
 * vis_showcase_scenes.test.mjs — 综合展示门禁
 *
 * 目标：证明「其他场景的 3D 都建起来了」——把每个 scenarios/*.json 用
 * sceneAdapter 转成 scene 帧，喂进 SceneDirector 做 update + 连续 tick，
 * 任何一帧抛错即 FAIL。等价于 C 侧 demo_evaluator 的运行时回归，但只针对
 * 3D 渲染层，秒级完成。
 *
 * 另校验 tools/flowboard/showcase/index.json + 分片未过期（raw 与磁盘一致），
 * 防止 build_showcase.py 忘跑导致展示页看到旧场景。
 *
 * 跑法：
 *   node --import ./tests/support/three-preload.mjs tests/vis_showcase_scenes.test.mjs
 */
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { createSceneDirector } from '../tools/flowboard/js/vis/director/SceneDirector.js';
import * as ViewRegistry from '../tools/flowboard/js/vis/core/ViewRegistry.js';
import { scenarioToTopoData } from '../tools/flowboard/js/showcase/sceneAdapter.js';
import { ok, done } from './test-utils.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO = path.resolve(__dirname, '..');
const SCEN_DIR = path.join(REPO, 'scenarios');
const SHOWCASE_DIR = path.join(REPO, 'tools/flowboard/showcase');
const INDEX_JSON = path.join(SHOWCASE_DIR, 'index.json');

console.log('=== vis/ 综合展示场景渲染门禁 ===\n');

function listScenarioFiles() {
  return fs.readdirSync(SCEN_DIR)
    .filter((f) => f.endsWith('.json') && f !== 'suite.json' && !f.startsWith('.'))
    .sort();
}

// ── 1. 每个场景都能 update + tick 不抛错 ──
{
  console.log('--- 1. 逐场景渲染 ---');
  const files = listScenarioFiles();
  ok('发现场景文件 >= 10 个', files.length >= 10);

  for (const f of files) {
    const raw = JSON.parse(fs.readFileSync(path.join(SCEN_DIR, f), 'utf-8'));
    let staticMap = null;
    if (raw.map_file) {
      staticMap = JSON.parse(fs.readFileSync(
        path.resolve(SCEN_DIR, raw.map_file), 'utf-8'));
    }
    const topo = scenarioToTopoData(raw, staticMap);

    ViewRegistry.clear();
    const scene = globalThis.THREE.Scene();
    let pass = true;
    let errMsg = '';
    let store = null;
    try {
      const director = createSceneDirector(scene);
      director.update(topo);
      // 连续 3 帧 tick：抓「第二帧才崩」类回归。
      for (let i = 0; i < 3; i++) director.tickAnimation(1000 + i * 16);
      store = director.getStore();
    } catch (err) {
      pass = false;
      errMsg = err.message;
    }
    ok(`[${f}] update+tick 不抛错`, pass);
    if (!pass) console.log('        ' + errMsg);
    if (store) {
      ok(`[${f}] store.ego 已写入`, !!store.ego);
      ok(`[${f}] 路网 edges >= 1`,
        !!store.roadNetwork && Array.isArray(store.roadNetwork.edges) && store.roadNetwork.edges.length >= 1);
    }
  }
}

// ── 2. 场景实体转换正确性抽样 ──
{
  console.log('\n--- 2. 转换正确性抽样 (straight_road) ---');
  const raw = JSON.parse(fs.readFileSync(path.join(SCEN_DIR, 'straight_road.json'), 'utf-8'));
  const s = scenarioToTopoData(raw).metrics.scene;
  const actors = (raw.actors || []).length;
  const tls = (raw.traffic_lights || []).length;
  ok('entities 数 = actors + traffic_lights',
    s.entities.length === actors + tls);
  ok('红绿灯转为 type=tl 实体',
    s.entities.filter((e) => e.type === 'tl').length === tls);
  ok('ego 速度分量归零（静态快照防漂移）',
    (s.ego.vx || 0) === 0 && (s.ego.vy || 0) === 0);
  ok('actor 速度分量归零',
    s.entities.filter((e) => e.type !== 'tl').every((e) => (e.vx || 0) === 0 && (e.vy || 0) === 0));
  ok('edge.length 由 length_m 补全',
    s.road_network.edges.every((e) => typeof e.length === 'number' && e.length > 0));
}

// ── 3. showcase index + 分片未过期（F5-C2 分片口径，与 build_showcase.py --check 同等强度）──
{
  console.log('\n--- 3. showcase index/分片未过期 ---');
  if (!fs.existsSync(INDEX_JSON)) {
    ok('index.json 存在（跑 python3 tools/build_showcase.py 生成）', false);
  } else {
    const manifest = JSON.parse(fs.readFileSync(INDEX_JSON, 'utf-8'));
    const list = Array.isArray(manifest.scenarios) ? manifest.scenarios : [];
    const suite = JSON.parse(fs.readFileSync(path.join(SCEN_DIR, 'suite.json'), 'utf-8'));
    const suiteByName = new Map((suite.scenarios || []).map(
      (x) => [path.basename(x.file || ''), x]));
    ok('index 场景数 == 磁盘场景数', list.length === listScenarioFiles().length);
    ok('index count == 条目数', manifest.count === list.length);
    ok('旧口径 scenes.json 已退役', !fs.existsSync(path.join(SHOWCASE_DIR, 'scenes.json')));
    const seenFiles = new Set();
    let dup = 0;
    for (const e of list) { if (seenFiles.has(e.file)) dup++; seenFiles.add(e.file); }
    ok('index 无重复条目', dup === 0);

    let stale = 0;
    const staleNames = [];
    const expectedShards = new Set(['index.json']);
    for (const entry of list) {
      const name = path.basename(entry.file || '');
      const diskPath = path.join(SCEN_DIR, name);
      const shardPath = path.join(SHOWCASE_DIR, entry.shard || '');
      expectedShards.add(entry.shard);
      if (entry.map_ref) expectedShards.add(entry.map_ref);
      if (!fs.existsSync(diskPath) || !fs.existsSync(shardPath)) {
        stale++; staleNames.push(name + '(缺失)'); continue;
      }
      const disk = JSON.parse(fs.readFileSync(diskPath, 'utf-8'));
      const shard = JSON.parse(fs.readFileSync(shardPath, 'utf-8'));
      if (JSON.stringify(disk) !== JSON.stringify(shard.raw)) {
        stale++; staleNames.push(name);
      }
      if (shard.file !== entry.file) { stale++; staleNames.push(name + '(分片file串话)'); }
      // index 元数据过期校验：名称/描述/计数/时段天气/字节数/enabled/in_suite。
      const rn = disk.road_network || {};
      const suiteEntry = suiteByName.get(name);
      const metaOk = entry.name === (disk.name || name)
        && entry.description === (disk.description || '')
        && entry.lighting === (disk.lighting ?? null)
        && entry.weather === (disk.weather ?? null)
        && entry.counts.edges === (rn.edges || []).length
        && entry.counts.actors === (disk.actors || []).length
        && entry.counts.traffic_lights === (disk.traffic_lights || []).length
        && entry.shard_bytes === fs.statSync(shardPath).size
        && entry.enabled === (suiteEntry ? suiteEntry.enabled !== false : true)
        && entry.in_suite === !!suiteEntry;
      if (!metaOk) { stale++; staleNames.push(name + '(index元数据过期)'); }
      // 地图引用一致性：raw.map_file 与分片 map_ref/map_skipped 必须对得上，
      // 地图分片内容必须与磁盘 map.json 逐字（语义）一致。
      if (disk.map_file) {
        const m = /\/maps\/([^/]+)\/map\.json$/.exec(String(disk.map_file).replace(/\\/g, '/'));
        if (!m) { stale++; staleNames.push(name + '(map_file异形)'); }
        else if (entry.map_ref) {
          if (entry.map_ref !== `maps/${m[1]}.json` || shard.map_ref !== entry.map_ref) {
            stale++; staleNames.push(name + '(map_ref对不上)');
          } else {
            const mapShardPath = path.join(SHOWCASE_DIR, entry.map_ref);
            const mapDiskPath = path.resolve(SCEN_DIR, disk.map_file);
            if (!fs.existsSync(mapShardPath) || !fs.existsSync(mapDiskPath)) {
              stale++; staleNames.push(name + '(地图分片缺失)');
            } else {
              const mapShard = JSON.parse(fs.readFileSync(mapShardPath, 'utf-8'));
              const mapDisk = JSON.parse(fs.readFileSync(mapDiskPath, 'utf-8'));
              if (JSON.stringify(mapShard) !== JSON.stringify(mapDisk)) {
                stale++; staleNames.push(name + '(地图分片内容过期)');
              }
              if (entry.map_bytes !== fs.statSync(mapShardPath).size) {
                stale++; staleNames.push(name + '(map_bytes过期)');
              }
            }
          }
        } else if (!entry.map_skipped || !shard.map_skipped) {
          stale++; staleNames.push(name + '(map_file无ref/skipped)');
        }
      } else if (entry.map_ref || entry.map_skipped) {
        stale++; staleNames.push(name + '(无map_file却有地图引用)');
      }
    }
    ok('分片 raw/地图内容/index 元数据与磁盘一致（过期请重跑 build_showcase.py）', stale === 0);
    if (stale > 0) console.log(`        ${stale} 处过期: ${staleNames.join(', ')}`);
    // 多余分片：showcase 目录里不该有 index 未引用的文件。
    const onDisk = [];
    for (const sub of ['scenes', 'maps']) {
      const dir = path.join(SHOWCASE_DIR, sub);
      if (fs.existsSync(dir)) {
        for (const f of fs.readdirSync(dir)) if (f.endsWith('.json')) onDisk.push(`${sub}/${f}`);
      }
    }
    const extra = onDisk.filter((f) => !expectedShards.has(f));
    ok('无多余分片' + (extra.length ? `（多余: ${extra.join(', ')}）` : ''), extra.length === 0);
  }
}
done();
