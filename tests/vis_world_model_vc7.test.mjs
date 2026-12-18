/**
 * vis_world_model_vc7.test.mjs — V-C7 世界模型面定向门禁
 * 覆盖：编译确定性/内容 hash/坏输入显式诊断、航位推算误差界与冻结、
 * Worker 消息契约/超时/错误/终止、缓存失效口径、导演 stale 不假活。
 * 由 run_vis_smoke 自动发现（vis_*.test.mjs）+ vis:check:all 显式快失败。
 */
import * as THREE from 'three';
import { compileWorld } from '../tools/flowboard/js/vis/world/WorldCompiler.js';
import {
  resolveWorldLayout, fetchWorldLayout, clearWorldLayoutCache,
  getWorldLayoutFetchError,
} from '../tools/flowboard/js/vis/model/WorldLayoutClient.js';
import { roadNetworkHash, invalidateRoadNetworkHash } from '../tools/flowboard/js/vis/store/SceneStore.js';
import { selectBuildingsForPreview, resetMapData, setMapData, mapDataForScenario } from '../tools/flowboard/js/vis/model/MapData.js';
import { walkFromJunction } from '../tools/flowboard/js/vis/model/TopologyModel.js';
import { sampleCleanPolyline, computeRoadAxis } from '../tools/flowboard/js/vis/model/RoadAxis.js';
import {
  _dr, initDeadReckon, updateDeadReckon, tickDeadReckon,
  updateEntityDeadReckon, tickEntityDeadReckon, getEntitySmooth,
  setDeadReckonConfig, getDeadReckonConfig, setDeadReckonFrozen,
  isDeadReckonFrozen, pruneEntities, MAX_EXTRAPOLATION_SEC,
  getDeadReckonRejectedCount,
} from '../tools/flowboard/js/vis/core/DeadReckon.js';
import { processTopologyPayload } from '../tools/flowboard/js/vis/worker/TopologyWorker.js';
import {
  initWorkerBridge, processTopologyAsync, syncProcessTopology,
  terminateWorkerBridge, getPendingWorkerCount,
} from '../tools/flowboard/js/vis/core/WorkerBridge.js';
import { validateSceneFrame, cleanEntity } from '../tools/flowboard/js/vis/director/FrameValidator.js';
import { createSceneDirector } from '../tools/flowboard/js/vis/director/SceneDirector.js';

let pass = 0, fail = 0;
function ok(name, cond, detail = '') {
  if (cond) { pass++; console.log('  PASS  ' + name); }
  else { fail++; console.log('  FAIL  ' + name + (detail ? ' — ' + detail : '')); }
}
const waitMs = (ms) => { const t = Date.now(); while (Date.now() - t < ms) {} };
const rnStraight = () => ({ edges: [
  { id: 0, name: 'main', type: 'urban', lanes: 4, lane_width: 3.5, oneway: false,
    length: 600, nodes: [[0, 0, 0], [600, 0, 0]] },
]});

console.log('--- 1. WorldCompiler 确定性 / 内容 hash / 诊断 ---');
{
  const a = compileWorld(rnStraight(), { preset: 'urban_arterial', seed: 42 });
  const b = compileWorld(rnStraight(), { preset: 'urban_arterial', seed: 42 });
  ok('同输入编译 bit-identical（含 diagnostics）', JSON.stringify(a) === JSON.stringify(b));
  ok('world_hash 16 hex', /^[0-9a-f]{16}$/.test(a.world_hash), a.world_hash);
  // 同数量不同位置：挪路 10m，计数大概率相同但内容 hash 必须变
  const rnMoved = rnStraight(); rnMoved.edges[0].nodes = [[0, 10, 0], [600, 10, 0]];
  const c = compileWorld(rnMoved, { preset: 'urban_arterial', seed: 42 });
  ok('同计数不同布局 world_hash 不同', c.world_hash !== a.world_hash,
     `counts poles ${a.poles.length}/${c.poles.length} hash ${a.world_hash}/${c.world_hash}`);
  const d = compileWorld(rnStraight(), { preset: 'urban_arterial', seed: 43 });
  ok('不同 seed world_hash 不同', d.world_hash !== a.world_hash);
  ok('正常输入 diagnostics 无警告无丢弃',
     a.diagnostics.warnings.length === 0 && a.diagnostics.dropped.edges === 0);

  const badJson = compileWorld(rnStraight(), '{not json');
  ok('坏 world_gen JSON 显式警告不静默', badJson.diagnostics.warnings.some(w => w.includes('JSON')));
  const badPreset = compileWorld(rnStraight(), { preset: 'nope', seed: null });
  ok('未知 preset + null seed 显式警告', badPreset.diagnostics.warnings.length >= 2,
     badPreset.diagnostics.warnings.join('|'));
  ok('null seed 不再强制 seed 0（回退默认与显式默认一致）',
     badPreset.world_hash === compileWorld(rnStraight(), { preset: 'urban_arterial' }).world_hash);
  const badEdge = compileWorld({ edges: [
    { id: 0, name: 'bad', type: 'urban', lanes: 2, lane_width: 3.5, nodes: [[0, 0, 0], [NaN, 5, 0]] },
    rnStraight().edges[0],
  ]}, { seed: 1 });
  ok('非有限节点整边丢弃并计数', badEdge.diagnostics.dropped.edges === 1);
  const badProps = compileWorld(rnStraight(), { seed: 1, custom_props: [
    { id: 'ghost', placement: 'road_s', road: '不存在的路', s: 10 },
    { id: 'nanpos', x: 'abc', y: 5 },
    { id: 'good', x: 100, y: 20, kind: 'bollard' },
    { id: 'roadok', placement: 'road_s', road: 'main', s: 50, d: 8 },
  ]});
  ok('road_s 无目标路/坏坐标道具丢弃计数，不落原点',
     badProps.diagnostics.dropped.customProps === 2 &&
     badProps.props.length === 2 &&
     badProps.props.every(p => !(p.x === 0 && p.y === 0)),
     JSON.stringify(badProps.props.map(p => p.id)));
  const badZone = compileWorld(rnStraight(), { seed: 1, exclude_zones: [
    { x: null, y: null, radius: 500 }, { x: 300, y: 0, radius: 30 },
  ]});
  ok('坏 exclude_zone 丢弃计数（不挪原点误排）', badZone.diagnostics.dropped.excludeZones === 1);
  const empty = compileWorld(null);
  ok('null roadNetwork 编译为空世界不抛错', empty.poles.length === 0 && empty.diagnostics.warnings.length === 0);
  const badRn = compileWorld({ edges: 'nope' });
  ok('edges 非数组显式警告', badRn.diagnostics.warnings.length === 1);
  // 编译性能口径（打印不断言阈值，机器负载差异大；证据包记录实测）
  const t0 = performance.now();
  for (let i = 0; i < 5; i++) compileWorld(rnStraight(), { seed: 7 });
  console.log(`  INFO  compileWorld 直道600m 均耗时 ${((performance.now() - t0) / 5).toFixed(2)}ms/次`);
}

console.log('--- 2. 缓存失效口径 ---');
{
  const rn = rnStraight();
  const h1 = roadNetworkHash(rn);
  ok('同对象未变 hash 稳定（缓存命中）', roadNetworkHash(rn) === h1);
  rn.buildings = [{ x: 100, y: 50 }, { x: 200, y: -60 }];
  const h2 = roadNetworkHash(rn);
  ok('注入 buildings 后 hash 变化（旧 WeakMap 引用缓存不变）', h2 !== h1);
  rn.edges.push({ id: 1, name: 'side', type: 'urban', lanes: 2, lane_width: 3.5,
                  nodes: [[300, 0, 0], [300, 200, 0]] });
  ok('push 新 edge 后 hash 变化', roadNetworkHash(rn) !== h2);
  const h3 = roadNetworkHash(rn);
  rn.edges[0].nodes[0][0] = 5; // 就地改写：校验戳看不见，须显式失效
  ok('就地改写未失效时 hash 不变（口径明示）', roadNetworkHash(rn) === h3);
  invalidateRoadNetworkHash(rn);
  ok('invalidateRoadNetworkHash 后重算变化', roadNetworkHash(rn) !== h3);
  ok('非数组 edges hash 为空串', roadNetworkHash({ edges: 1 }) === '' && roadNetworkHash(null) === '');

  clearWorldLayoutCache();
  const l1 = resolveWorldLayout({ roadNetwork: rnStraight(), worldGen: { seed: 9 } });
  const l2 = resolveWorldLayout({ roadNetwork: rnStraight(), worldGen: { seed: 9 } });
  ok('fallback 缓存同 key 命中同一对象（不每帧重编译）', l1 === l2);
  const rnB = rnStraight(); rnB.buildings = [{ x: 1, y: 2 }];
  const l3 = resolveWorldLayout({ roadNetwork: rnB, worldGen: { seed: 9 } });
  ok('buildings 变化 fallback 不误命中旧编译', l3 !== l1 && l3.buildings_source === 'osm');
  // fetch 失败显式记录
  const origFetch = globalThis.fetch;
  globalThis.fetch = async () => ({ ok: false, status: 503, json: async () => null });
  const fetched = await fetchWorldLayout('hash503');
  ok('fetch HTTP 失败返回 null 且记录错误', fetched === null &&
     getWorldLayoutFetchError() && getWorldLayoutFetchError().code === 'HTTP_503');
  globalThis.fetch = origFetch;
  clearWorldLayoutCache();
}

console.log('--- 3. MapData 走廊 / TopologyModel / RoadAxis 边界 ---');
{
  const roads = [{ id: 'r1', centerline: [[0, 0, 0], [1000, 0, 0]] }];
  const buildings = [
    { x: 500, y: 500 },   // 500m：旧 100m 网格误丢，800m 走廊应保留
    { x: 500, y: 900 },   // 900m：走廊外丢弃
    { x: null, y: null }, // 坏坐标丢弃不按原点
    { footprint: [[400, 100], [420, 100], [420, 120], [400, 120]] },
  ];
  const kept = selectBuildingsForPreview(buildings, roads);
  ok('建筑走廊 800m 口径（500m 保留/900m 丢/坏坐标丢）', kept.length === 2,
     'kept=' + kept.length);
  ok('walkFromJunction 空折线不抛错回退中心',
     walkFromJunction([], false, 10, 20, 8).x === 10);
  ok('walkFromJunction 单点不抛错', walkFromJunction([{ x: 1, z: 2 }], false, 0, 0, 8).x === 1);
  const pts = sampleCleanPolyline([[0, 0, 0], [NaN, 0, 0], [100, 0, 0]], 16);
  ok('RoadAxis 非有限节点丢弃不拉原点尖刺',
     pts.length > 0 && pts.every(v => Number.isFinite(v)));
  ok('RoadAxis 全坏节点返回空', sampleCleanPolyline([[NaN, NaN, 0], [Infinity, 0, 0]], 16).length === 0);
  const axis = computeRoadAxis({ centerline: [[0, 0, 0], [200, 0, 0]], lanes: 1000000, lane_width: -5 });
  ok('RoadAxis 车道数/宽钳制不爆炸', axis.ok && axis.halfWidth <= 12 * 3.5 / 2 + 0.01,
     'halfWidth=' + axis.halfWidth);
  resetMapData();
  setMapData('m1', { road_network: { roads: [
    { id: '__proto__', centerline: [[0, 0, 0], [100, 0, 0]], lanes: [{ centerline: [[0, 0, 0], [100, 0, 0]], width: 3.5 }] },
  ], junctions: [], buildings: [] } });
  const md = mapDataForScenario('m1');
  ok('MapData __proto__ road id 不污染原型且 laneData 可查',
     md && Array.isArray(md.laneData['__proto__']) && ({}).polluted === undefined);
  resetMapData();
}

console.log('--- 4. DeadReckon 误差界 / 毒化拒绝 / 冻结 ---');
{
  initDeadReckon();
  ok('lambda 非法值拒绝且不改现值',
     setDeadReckonConfig({ lambdaPos: Infinity }) === false &&
     setDeadReckonConfig({ lambdaPos: NaN }) === false &&
     getDeadReckonConfig().lambdaPos === 8);
  ok('lambda 合法值接受', setDeadReckonConfig({ lambdaPos: 8 }) === true);
  const rejected0 = getDeadReckonRejectedCount();
  updateDeadReckon(0, 0, 10, 0, 10, 0);
  ok('NaN 真值拒绝返回 false', updateDeadReckon(NaN, 0, 10, 0) === false);
  ok('拒绝计数递增且锚点未毒化',
     getDeadReckonRejectedCount() === rejected0 + 1 && _dr.lastX === 0 && Number.isFinite(_dr.smoothX));
  // 误差界：数据停更后目标距锚点 ≤ |v|*MAX_EXTRAPOLATION_SEC
  waitMs(30); tickDeadReckon();
  waitMs(400); tickDeadReckon(); tickDeadReckon();
  const targetDist = Math.hypot(_dr.targetX - _dr.lastX, _dr.targetZ - _dr.lastZ);
  ok(`外推误差界 target 距锚点 ≤ v*${MAX_EXTRAPOLATION_SEC}s`,
     targetDist <= 10 * MAX_EXTRAPOLATION_SEC + 1e-6, 'dist=' + targetDist.toFixed(3));
  // 冻结：位姿不动、速度衰减到 0
  const fx = _dr.smoothX, fz = _dr.smoothZ, fh = _dr.smoothHeading;
  setDeadReckonFrozen(true);
  ok('冻结态可查', isDeadReckonFrozen() === true);
  for (let i = 0; i < 40; i++) { waitMs(16); tickDeadReckon(); }
  ok('冻结后位姿逐位不动', _dr.smoothX === fx && _dr.smoothZ === fz && _dr.smoothHeading === fh);
  ok('冻结后显示速度衰减到 ~0（不假活）', Math.abs(_dr.smoothSpeed) < 0.1,
     'speed=' + _dr.smoothSpeed);
  setDeadReckonFrozen(false);
  // 实体：原地转向 + 坏样本 + prune 健壮性
  initDeadReckon();
  updateEntityDeadReckon('car:1', 10, 10, 0, 0, 0, 0);
  updateEntityDeadReckon('car:1', 10, 10, 0, 1.2, 0, 0); // 仅 heading 变
  tickEntityDeadReckon(performance.now() / 1000);
  waitMs(120);
  tickEntityDeadReckon(performance.now() / 1000 + 0.12);
  const sm = getEntitySmooth('car:1');
  ok('实体原地转向 heading 被接受并平滑跟随', sm && sm.heading > 0.3,
     'heading=' + (sm && sm.heading));
  ok('实体 NaN 样本拒绝', updateEntityDeadReckon('car:1', NaN, 0, 0, 0) === false);
  ok('pruneEntities(null) 不抛错不误删', pruneEntities(null) === 0 && getEntitySmooth('car:1') !== null);
  ok('pruneEntities 数组入参可用', pruneEntities([]) === 1 && getEntitySmooth('car:1') === null);
}

console.log('--- 5. Worker 契约 / 错误路径 ---');
{
  const payload = { metrics: { scene: {
    scenario_name: 's', ego: { x: 1 }, trajectory_path: [[0, 0, 1]],
    road_network: { edges: [{ id: 0, name: 'a', type: 'urban', lanes: 2, length: 100,
                               nodes: [[0, 0, 0], [100, 0, 0]] }] },
    entities: [
      { id: 1, type: 'car', x: 1, y: 2 }, { id: 1, type: 'car', x: 9, y: 9 },
      { id: 2, type: 'car', x: 3, y: 4 }, { type: 'car', x: 5, y: 6 },
      { id: 0, type: 'ego', x: 0, y: 0 }, null,
    ],
  } } };
  const viaWorkerFn = processTopologyPayload(payload);
  const viaSync = syncProcessTopology(payload);
  ok('同步兜底与 worker 纯函数结果一致', JSON.stringify(viaWorkerFn) === JSON.stringify(viaSync));
  ok('实体去重 (type,id) + ego/null 丢弃计数',
     viaSync.entities.length === 3 && viaSync.droppedEntities === 3,
     `entities=${viaSync.entities.length} dropped=${viaSync.droppedEntities}`);
  ok('roadHash 存在且几何变化敏感', (() => {
    const p2 = JSON.parse(JSON.stringify(payload));
    p2.metrics.scene.road_network.edges[0].nodes[1] = [100, 50, 0];
    return viaSync.roadHash && processTopologyPayload(p2).roadHash !== viaSync.roadHash;
  })());
  ok('坏 JSON 字符串显式 INVALID_JSON', syncProcessTopology('{bad').code === 'INVALID_JSON');
  ok('非对象载荷显式 INVALID_PAYLOAD', syncProcessTopology(42).code === 'INVALID_PAYLOAD');
  ok('字符串 JSON 载荷同步路径可解析', syncProcessTopology(JSON.stringify(payload)).ok === true);

  // 假 Worker：三种行为（正常回 / 永不回 / 抛错）
  let mode = 'ok';
  const instances = [];
  globalThis.Worker = class FakeWorker {
    constructor() { instances.push(this); this.terminated = false; }
    postMessage(msg) {
      if (mode === 'throw') throw new Error('clone failed');
      if (mode === 'hang') return;
      if (mode === 'error') { setTimeout(() => this.onerror && this.onerror(new Error('boom')), 5); return; }
      setTimeout(() => this.onmessage && this.onmessage({
        data: { id: msg.id, success: true, result: processTopologyPayload(msg.payload) },
      }), 5);
    }
    terminate() { this.terminated = true; }
  };
  terminateWorkerBridge();
  ok('initWorkerBridge 假 worker 成功', initWorkerBridge() === true);
  ok('重复 init 幂等不泄漏新 worker', initWorkerBridge() === true && instances.length === 1);
  const r1 = await processTopologyAsync(payload);
  ok('worker 正常请求 resolve 且契约一致', r1.ok === true && r1.roadHash === viaSync.roadHash);
  mode = 'hang';
  let timeoutErr = null;
  try { await processTopologyAsync(payload, { timeoutMs: 60 }); } catch (e) { timeoutErr = e; }
  ok('worker 永不回 → 超时 reject WORKER_TIMEOUT', timeoutErr && timeoutErr.code === 'WORKER_TIMEOUT');
  ok('超时后 pending 清理不泄漏', getPendingWorkerCount() === 0);
  const rFallback = await processTopologyAsync(payload, { timeoutMs: 60, fallbackToSync: true });
  ok('fallbackToSync 超时降级同步同契约', rFallback.ok === true && rFallback.roadHash === viaSync.roadHash);
  mode = 'error';
  let workerErr = null;
  try { await processTopologyAsync(payload, { timeoutMs: 1000 }); } catch (e) { workerErr = e; }
  ok('worker onerror → pending reject WORKER_ERROR', workerErr && workerErr.code === 'WORKER_ERROR');
  ok('onerror 后 pending 清理', getPendingWorkerCount() === 0);
  // 终止清理
  mode = 'hang';
  initWorkerBridge();
  const pending = processTopologyAsync(payload, { timeoutMs: 5000 });
  const pendingCheck = pending.then(() => 'resolved', (e) => e.code);
  terminateWorkerBridge();
  ok('terminate 拒绝 pending WORKER_TERMINATED', (await pendingCheck) === 'WORKER_TERMINATED');
  ok('terminate 后 pending 为 0', getPendingWorkerCount() === 0);
  delete globalThis.Worker;
  terminateWorkerBridge();
}

console.log('--- 6. FrameValidator / Director stale 不假活 ---');
{
  const v = validateSceneFrame({ metrics: { scene: {
    road_network: rnStraight(), ego: { x: NaN, y: 0, heading: 0, speed: 5 }, entities: [],
  } } });
  ok('ego 非有限位姿 skipEgo（不瞬移原点）', v.ok && v.skipEgo === true);
  ok('cleanEntity 非有限位姿返回 null', cleanEntity({ type: 'car', x: Infinity, y: 0 }) === null);
  const cleaned = cleanEntity({ type: 'car', x: 1, y: 2, length: -3, width: NaN });
  ok('cleanEntity 坏尺寸回退默认', cleaned.length === 4.6 && cleaned.width === 2.0);

  const director = createSceneDirector(new THREE.Scene());
  director.update({ metrics: { scene: {
    scenario_name: 'vc7_test', road_network: rnStraight(),
    ego: { x: 100, y: -1.75, z: 0, heading: 0, speed: 10 },
    entities: [{ id: 1, type: 'car', x: 130, y: 1.75, heading: 0, speed: 8, vx: 8, vy: 0 }],
  } } });
  initDeadReckon();
  updateDeadReckon(100, -1.75, 10, 0, 10, 0);
  director.tickAnimation(performance.now(), 'live');
  waitMs(50);
  director.tickAnimation(performance.now(), 'live');
  const store = director.getStore();
  ok('live 态导演推进 ego', store.ego.x > 100, 'x=' + store.ego.x);
  ok('非法 freshness 值拒绝保持现值',
     director.setFreshness('bogus') === false && director.getFreshness() === 'live');
  director.setFreshness('stale');
  const frozenX = store.ego.x;
  for (let i = 0; i < 55; i++) { waitMs(16); director.tickAnimation(performance.now(), 'stale'); }
  ok('stale 态导演 ego 位姿冻结不 creep', Math.abs(store.ego.x - frozenX) < 1e-9,
     `x ${frozenX} -> ${store.ego.x}`);
  ok('stale 态 ego 显示速度衰减到 ~0', Math.abs(store.ego.speed) < 0.1,
     'speed=' + store.ego.speed);
  ok('store.freshness 同步 stale', store.freshness === 'stale');
  director.setFreshness('live');
  ok('恢复 live 解冻', isDeadReckonFrozen() === false);
  director.dispose();
  ok('dispose 清冻结态', isDeadReckonFrozen() === false);
}

console.log(`\n--- 总结: ${pass} pass, ${fail} fail ---`);
process.exit(fail ? 1 : 0);
