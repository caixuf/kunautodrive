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
import { roadNetworkHash, invalidateRoadNetworkHash, contentSignature, worldGenFingerprint } from '../tools/flowboard/js/vis/store/SceneStore.js';
import { selectBuildingsForPreview, resetMapData, setMapData, mapDataForScenario,
  loadSegment, getMapDataFetchError, fetchSegmentIndex } from '../tools/flowboard/js/vis/model/MapData.js';
import { buildWorldDiagModel } from '../tools/flowboard/js/vis/hud/WorldDiag.js';
import { decideEgoFeed } from '../tools/flowboard/js/vis/core/EgoFeed.js';
import { formatHudSpeed, speedFillFraction } from '../tools/flowboard/js/vis/hud/DriveHudSpeed.js';
import { walkFromJunction } from '../tools/flowboard/js/vis/model/TopologyModel.js';
import { sampleCleanPolyline, computeRoadAxis } from '../tools/flowboard/js/vis/model/RoadAxis.js';
import {
  _dr, initDeadReckon, updateDeadReckon, tickDeadReckon,
  updateEntityDeadReckon, tickEntityDeadReckon, getEntitySmooth,
  setDeadReckonConfig, getDeadReckonConfig, setDeadReckonFrozen,
  isDeadReckonFrozen, pruneEntities, MAX_EXTRAPOLATION_SEC,
  getDeadReckonRejectedCount, getDeadReckonRejectedRecent, resetDeadReckonRejected,
} from '../tools/flowboard/js/vis/core/DeadReckon.js';
import { processTopologyPayload } from '../tools/flowboard/js/vis/worker/TopologyWorker.js';
import {
  initWorkerBridge, processTopologyAsync, syncProcessTopology,
  terminateWorkerBridge, getPendingWorkerCount, getWorkerBridgeState,
} from '../tools/flowboard/js/vis/core/WorkerBridge.js';
import { getCachedWorldLayout, validateAuthoritativeLayout } from '../tools/flowboard/js/vis/model/WorldLayoutClient.js';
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
  ok('实体去重 (type,id) + null 丢弃计数（ego 不计丢弃）',
     viaSync.entities.length === 3 && viaSync.droppedEntities === 2,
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
  ok('超时熔断降级状态显式可查', getWorkerBridgeState().mode === 'sync-degraded' &&
     instances[instances.length - 1].terminated === true,
     JSON.stringify(getWorkerBridgeState()));
  const rFallback = await processTopologyAsync(payload, { timeoutMs: 60, fallbackToSync: true });
  ok('熔断后同步降级同契约（不逐个排队超时）', rFallback.ok === true && rFallback.roadHash === viaSync.roadHash);
  terminateWorkerBridge(); // 显式复位冷却后才允许重建 worker
  mode = 'error';
  ok('复位后可重新 init worker', initWorkerBridge() === true);
  let workerErr = null;
  try { await processTopologyAsync(payload, { timeoutMs: 1000 }); } catch (e) { workerErr = e; }
  ok('worker onerror → pending reject WORKER_ERROR', workerErr && workerErr.code === 'WORKER_ERROR');
  ok('onerror 后 pending 清理', getPendingWorkerCount() === 0);
  // 终止清理
  terminateWorkerBridge();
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

console.log('--- 7. R2 必须改回归 ---');
{
  // 1) loadSegment 合并路径（旧未定义 nodes 被 catch 吞）
  resetMapData();
  setMapData('segmap', { road_network: { roads: [
    { id: 'r1', centerline: [[0, 0, 0], [100, 0, 0]], lanes: [{ centerline: [[0, 0, 0], [100, 0, 0]], width: 3.5 }] },
  ], junctions: [], buildings: [] } });
  const origFetch2 = globalThis.fetch;
  globalThis.fetch = async () => ({ ok: true, json: async () => ({ ok: true, map: { roads: [
    { id: 'r1', centerline: [[0, 5, 0], [null, 5, 0], [true, 5, 0], [100, 5, 0]],
      lanes: [{ centerline: [[0, 5, 0], [100, 5, 0]], width: 3.5 }] },
    { id: 'r2', centerline: [[200, 0, 0], [200, 100, 0]], lanes: [] },
    { id: 'bad', centerline: [[null, null, 0], [true, true, 0]], lanes: [] },
  ] } }) });
  const segOk = await loadSegment('segmap', 0);
  const mdSeg = mapDataForScenario('segmap');
  ok('loadSegment 合并成功（不再 ReferenceError 被吞）', segOk === true);
  ok('段合并已有 edge 就地更新且坏点过滤不落原点',
     mdSeg.edges.find(e => e.name === 'r1').nodes.length === 2 &&
     mdSeg.edges.find(e => e.name === 'r1').nodes[0][1] === 5);
  ok('段合并新 edge 入列、全坏 road 不生成假边',
     !!mdSeg.edges.find(e => e.name === 'r2') && !mdSeg.edges.find(e => e.name === 'bad'));
  ok('段合并 version 递增触发失效', mdSeg.version >= 2, 'version=' + mdSeg.version);
  globalThis.fetch = async () => { throw new Error('net down'); };
  ok('loadSegment fetch 失败返回 false 可重试', await loadSegment('segmap', 1) === false);
  globalThis.fetch = origFetch2;
  resetMapData();

  // 2) null ego 锚点不动 + 拒绝计数
  terminateWorkerBridge(); setDeadReckonFrozen(false); initDeadReckon();
  updateDeadReckon(500, -3, 8, 0.2, 8, 0);
  const rej0 = getDeadReckonRejectedCount();
  ok('null ego 喂入拒绝', updateDeadReckon(null, null, null, null) === false &&
     updateDeadReckon(true, 0, 8, 0) === false);
  ok('null ego 后锚点逐位不动不落原点',
     _dr.lastX === 500 && _dr.lastZ === -3 && _dr.smoothX === 500);
  ok('拒绝计数递增', getDeadReckonRejectedCount() === rej0 + 2);

  // 3) 导演同态短路/init 清冻结序列
  const d2 = createSceneDirector(new THREE.Scene());
  ok('导演默认 freshness=unknown（不默认 live）', d2.getFreshness() === 'unknown');
  d2.update({ metrics: { scene: { scenario_name: 'r2', road_network: rnStraight(),
    ego: { x: 100, y: 0, z: 0, heading: 0, speed: 10 }, entities: [] } } });
  initDeadReckon(); updateDeadReckon(100, 0, 10, 0, 10, 0);
  d2.tickAnimation(performance.now(), 'stale');
  initDeadReckon(); // 旧版清冻结
  updateDeadReckon(100, 0, 10, 0, 10, 0);
  const xBefore = d2.getStore().ego.x;
  for (let i = 0; i < 20; i++) { waitMs(16); d2.tickAnimation(performance.now(), 'stale'); }
  ok('stale 同态 + init 后冻结恢复不假活',
     isDeadReckonFrozen() === true && Math.abs(d2.getStore().ego.x - xBefore) < 1e-9,
     `x ${xBefore} -> ${d2.getStore().ego.x}`);
  setDeadReckonFrozen(false); // 外部误清
  d2.tickAnimation(performance.now()); // 无参每帧对齐 store
  ok('tickAnimation 无参对齐冻结单一真相源', isDeadReckonFrozen() === true);
  d2.setFreshness('live');
  ok('live 解冻', isDeadReckonFrozen() === false);
  d2.dispose();

  // 4) 校验戳中间元素/world_gen/lane_data 内容
  const mkEdge = (id, y) => ({ id, name: 'e' + id, type: 'urban', lanes: 2,
    lane_width: 3.5, length: 100, nodes: [[0, y, 0], [100, y, 0]] });
  const rn4 = { edges: [mkEdge(0, 0), mkEdge(1, 10), mkEdge(2, 20)],
    world_gen: { seed: 1 },
    lane_data: { e0: [{ width: 3.5, centerline: [[0, 0, 0], [100, 0, 0]] }],
                 e1: [{ width: 3.5, centerline: [[0, 10, 0], [50, 10, 0], [100, 10, 0]] }] } };
  const hA = roadNetworkHash(rn4);
  rn4.edges[1] = mkEdge(1, 99); // 中间 edge 替换
  const hB = roadNetworkHash(rn4);
  ok('中间 edge 替换 hash 变化', hB !== hA);
  rn4.world_gen.seed = 2; // 同引用改内容
  const hC = roadNetworkHash(rn4);
  ok('world_gen 同引用改内容 hash 变化', hC !== hB);
  rn4.lane_data.e1 = [{ width: 3.5, centerline: [[0, 10, 0], [50, 77, 0], [100, 10, 0]] }];
  const hD = roadNetworkHash(rn4);
  ok('lane_data 中间车道内容变化 hash 变化', hD !== hC);
  rn4.buildings = [{ x: 0, y: 50, width: 10, depth: 10, height: 20 },
                   { x: 50, y: 50, width: 10, depth: 10, height: 20 },
                   { x: 100, y: 50, width: 10, depth: 10, height: 20 }];
  const hE = roadNetworkHash(rn4);
  rn4.buildings[1] = { x: 50, y: 50, width: 30, depth: 10, height: 20 };
  ok('中间 building 尺寸变化 hash 变化', roadNetworkHash(rn4) !== hE);
  ok('hash 为短指纹', /^rn2_[0-9a-f]{16}$/.test(hA), hA);

  // 5) 内容 hash 字段敏感性
  const propBase = { seed: 5, custom_props: [{ id: 'p1', x: 100, y: 20, kind: 'bollard',
    length: 1, width: 1, height: 2, collider: false }] };
  const hp1 = compileWorld(rnStraight(), propBase).world_hash;
  const hp2 = compileWorld(rnStraight(), { seed: 5, custom_props: [
    { ...propBase.custom_props[0], width: 3 }] }).world_hash;
  const hp3 = compileWorld(rnStraight(), { seed: 5, custom_props: [
    { ...propBase.custom_props[0], collider: true }] }).world_hash;
  ok('props 尺寸/collider 单独变化 world_hash 变化', hp2 !== hp1 && hp3 !== hp1);
  const midNode = (y) => ({ metrics: { scene: { road_network: { edges: [
    { id: 0, name: 'a', type: 'urban', lanes: 2, lane_width: 3.5, length: 100,
      nodes: [[0, 0, 0], [50, y, 0], [100, 0, 0]] }] }, entities: [] } } });
  ok('Worker roadHash 中间节点敏感',
     processTopologyPayload(midNode(0)).roadHash !==
     processTopologyPayload(midNode(9)).roadHash);

  // 6) Worker postMessage 抛错拒全部 pending + terminate 复位
  let mode2 = 'hang2';
  const inst2 = [];
  globalThis.Worker = class FakeWorker2 {
    constructor() { inst2.push(this); this.terminated = false; }
    postMessage() {
      if (mode2 === 'throw2') throw new Error('clone failed');
      /* hang: 不回 */
    }
    terminate() { this.terminated = true; }
  };
  terminateWorkerBridge(); initWorkerBridge();
  const pend1 = processTopologyAsync(midNode(0), { timeoutMs: 5000 })
    .then(() => 'resolved', (e) => e.code);
  mode2 = 'throw2';
  const pend2 = processTopologyAsync(midNode(0), { timeoutMs: 5000 })
    .then(() => 'resolved', (e) => e.code);
  ok('postMessage 抛错全部 pending reject', (await pend1) === 'WORKER_POST_FAILED' &&
     (await pend2) === 'WORKER_POST_FAILED');
  ok('postMessage 抛错 terminate + 降级状态',
     inst2[inst2.length - 1].terminated === true &&
     getWorkerBridgeState().mode === 'sync-degraded' && getPendingWorkerCount() === 0);
  delete globalThis.Worker;
  terminateWorkerBridge();

  // 8) 坏输入严格数字/警告/上界
  const ptsBad = sampleCleanPolyline([[0, 0, 0], [null, null, 0], [true, true, 0], [100, 0, 0]], 16);
  ok('RoadAxis null/true 节点丢弃不落原点',
     ptsBad.length > 0 && ptsBad.every(v => Number.isFinite(v)));
  ok('RoadAxis 全 null/true 返回空',
     sampleCleanPolyline([[null, null, 0], [true, true, 0]], 16).length === 0);
  const wgArr = compileWorld(rnStraight(), [{ seed: 1 }]);
  ok('world_gen 数组显式警告', wgArr.diagnostics.warnings.some(w => w.includes('array')));
  const wgStr = compileWorld(rnStraight(), { seed: 1, edge_overrides: 'nope' });
  ok('edge_overrides 字符串显式警告',
     wgStr.diagnostics.warnings.some(w => w.includes('edge_overrides')));
  const bigProp = compileWorld(rnStraight(), { seed: 1, custom_props: [
    { id: 'huge', x: 100, y: 20, length: 1e9, width: 1e9, height: 1e9 }] });
  ok('props 尺寸上界钳制+警告',
     bigProp.props[0].length === 200 && bigProp.props[0].height === 300 &&
     bigProp.diagnostics.warnings.some(w => w.includes('上界')));
  const bigZone = compileWorld(rnStraight(), { seed: 1, exclude_zones: [
    { x: 300, y: 0, radius: 1e9 }, { x: 300, y: 0, radius: 30 }] });
  ok('exclude_zone 超界半径丢弃计数', bigZone.diagnostics.dropped.excludeZones === 1);
  const cleanedBig = cleanEntity({ type: 'truck', x: 1, y: 2, length: 1e9, width: 1e9, height: 1e9 });
  ok('cleanEntity 尺寸上界', cleanedBig.length === 30 && cleanedBig.width === 10);

  // 9) WorldLayoutClient clear 代次 + 循环 world_gen 不误命中
  clearWorldLayoutCache();
  let resolveFetch;
  globalThis.fetch = () => new Promise((res) => { resolveFetch = res; });
  const inflight = fetchWorldLayout('hash-gen');
  clearWorldLayoutCache();
  resolveFetch({ ok: true, json: async () => ({ world_hash: 'hash-gen', poles: [] }) });
  const genResult = await inflight;
  ok('clear 后在途响应不复活缓存',
     genResult === null && getCachedWorldLayout('hash-gen') === null);
  globalThis.fetch = origFetch2;
  clearWorldLayoutCache();
  const cycA = { seed: 11, custom_props: [{ id: 'a', x: 100, y: 20 }] };
  cycA.self = cycA;
  const cycB = { seed: 12, custom_props: [{ id: 'b', x: 100, y: 20 }] };
  cycB.self = cycB;
  const layA = resolveWorldLayout({ roadNetwork: rnStraight(), worldGen: cycA });
  const layB = resolveWorldLayout({ roadNetwork: rnStraight(), worldGen: cycB });
  ok('循环 world_gen 不同配置不误命中缓存',
     layA !== layB && layA.props[0].id === 'a' && layB.props[0].id === 'b');
  clearWorldLayoutCache();
  // 权威拉取失败冷却内不重复打后端，错误仍显式可查
  let fetchCalls = 0;
  globalThis.fetch = async () => { fetchCalls++; return { ok: false, status: 503, json: async () => null }; };
  await fetchWorldLayout('hash-cooldown');
  await fetchWorldLayout('hash-cooldown');
  ok('fetch 失败冷却内不重复请求', fetchCalls === 1 &&
     getWorldLayoutFetchError().code === 'HTTP_503');
  globalThis.fetch = origFetch2;
  clearWorldLayoutCache();
}

console.log('--- 8. R3 必须改回归 ---');
{
  // C1: tick 非法 freshness 按 unknown 冻结对齐，不沿用 live 假活
  const d3 = createSceneDirector(new THREE.Scene());
  d3.update({ metrics: { scene: { scenario_name: 'r3', road_network: rnStraight(),
    ego: { x: 100, y: 0, z: 0, heading: 0, speed: 10 }, entities: [] } } });
  initDeadReckon(); updateDeadReckon(100, 0, 10, 0, 10, 0);
  d3.tickAnimation(performance.now(), 'live');
  waitMs(50); d3.tickAnimation(performance.now(), 'live');
  const xLive = d3.getStore().ego.x;
  ok('C1 前置 live 推进', xLive > 100 && isDeadReckonFrozen() === false);
  d3.tickAnimation(performance.now(), 'bogus-state');
  ok('C1 tick 非法 freshness → unknown + 冻结',
     d3.getFreshness() === 'unknown' && isDeadReckonFrozen() === true);
  const xFrozen = d3.getStore().ego.x;
  for (let i = 0; i < 20; i++) { waitMs(16); d3.tickAnimation(performance.now(), 'LIVE'); }
  ok('C1 非法 tick 持续冻结不 creep', Math.abs(d3.getStore().ego.x - xFrozen) < 1e-9);
  ok('C1 setFreshness API 非法仍拒绝保持现值',
     d3.setFreshness('bogus') === false && d3.getFreshness() === 'unknown');
  d3.tickAnimation(performance.now(), 'live');
  ok('C1 合法 live 恢复解冻', isDeadReckonFrozen() === false);
  // unknown 无锚点 ego 标签速度与 HUD 同口径 0
  initDeadReckon();
  d3.update({ metrics: { scene: { scenario_name: 'r3', road_network: rnStraight(),
    ego: { x: 200, y: 0, z: 0, heading: 0, speed: 9 }, entities: [] } } });
  d3.tickAnimation(performance.now(), 'unknown');
  ok('unknown 无锚点 ego 显示速度 0（同 HUD）', d3.getStore().ego.speed === 0);
  d3.update({ metrics: { scene: { scenario_name: 'r3', road_network: rnStraight(),
    ego: { x: 200, y: 0, z: 0, heading: 0, speed: 9 }, entities: [] } } });
  ok('冻结态残留帧 update 不重置显示速度', d3.getStore().ego.speed === 0);
  d3.dispose();
  ok('dispose 诊断复位', d3.getStore().worldDiagnostics === null &&
     d3.getStore().worldLayoutRequestedHash === '' && d3.getFreshness() === 'unknown');

  // E1: fetchWorldLayout hash 相等 + 核心数组 + INVALID_LAYOUT 不缓存
  clearWorldLayoutCache();
  const goodLayout = { world_hash: 'h-good', authoritative: 'world_engine',
    poles: [{ x: 1, y: 2 }], trees: [], barriers: { posts: [], spans: [] },
    signs: [], props: [] };
  ok('E1 合法权威 layout 校验通过', validateAuthoritativeLayout(goodLayout, 'h-good') === '');
  ok('E1 hash 缺失校验失败', validateAuthoritativeLayout({ poles: [] }, 'h-good') !== '');
  ok('E1 核心数组缺失校验失败',
     validateAuthoritativeLayout({ world_hash: 'h', poles: [] }, 'h') !== '');
  ok('E1 核心条目坏坐标校验失败', validateAuthoritativeLayout(
     { world_hash: 'h', poles: [{ x: null, y: 1 }], trees: [],
       barriers: { posts: [], spans: [] } }, 'h') !== '');
  const origFetch3 = globalThis.fetch;
  globalThis.fetch = async () => ({ ok: true,
    json: async () => ({ ...goodLayout, world_hash: 'other-hash' }) });
  const mismatch = await fetchWorldLayout('h-good');
  ok('E1 hash 不等返回 null + INVALID_LAYOUT',
     mismatch === null && getWorldLayoutFetchError().code === 'INVALID_LAYOUT');
  ok('E1 INVALID_LAYOUT 不缓存（请求/自带 hash 均未命中）',
     getCachedWorldLayout('h-good') === null && getCachedWorldLayout('other-hash') === null);
  ok('fetch 错误按 hash 过滤', getWorldLayoutFetchError('h-good') !== null &&
     getWorldLayoutFetchError('another') === null);
  clearWorldLayoutCache();
  globalThis.fetch = async () => ({ ok: true, json: async () => goodLayout });
  const fetchedGood = await fetchWorldLayout('h-good');
  ok('E1 合法 layout 上图缓存 + 错误清除',
     fetchedGood === goodLayout && getCachedWorldLayout('h-good') === goodLayout &&
     getWorldLayoutFetchError() === null);
  globalThis.fetch = origFetch3;
  clearWorldLayoutCache();

  // 校验戳 footprint/polygon/centerline 引用 + contentSignature 共享引用
  const rnStamp = { edges: [{ id: 0, name: 'e', type: 'urban', lanes: 2, lane_width: 3.5,
      length: 100, nodes: [[0, 0, 0], [100, 0, 0]] }],
    buildings: [{ x: 0, y: 50, footprint: [[0, 40], [10, 40], [10, 60]] }],
    map_junctions: [{ id: 'j1', x: 50, y: 0, polygon: [[40, -5], [60, -5], [60, 5]] }],
    lane_data: { e: [{ width: 3.5, centerline: [[0, 0, 0], [100, 0, 0]] }] } };
  const hs1 = roadNetworkHash(rnStamp);
  rnStamp.buildings[0].footprint = [[0, 40], [20, 40], [20, 60]];
  const hs2 = roadNetworkHash(rnStamp);
  ok('校验戳 footprint 替换 hash 变化', hs2 !== hs1);
  rnStamp.map_junctions[0].polygon = [[40, -9], [60, -9], [60, 9]];
  const hs3 = roadNetworkHash(rnStamp);
  ok('校验戳 polygon 替换 hash 变化', hs3 !== hs2);
  rnStamp.lane_data.e[0].centerline = [[0, 3, 0], [100, 3, 0]];
  ok('校验戳 centerline 替换 hash 变化', roadNetworkHash(rnStamp) !== hs3);
  const sharedA = { seed: 1, a: { v: 1 } };
  sharedA.b = sharedA.a;
  const sharedB = { seed: 1, a: { v: 1 }, b: { v: 2 } };
  ok('contentSignature 共享引用第二处展开不误同',
     contentSignature(sharedA) !== contentSignature(sharedB));
  ok('worldGenFingerprint 共享引用敏感 + 同内容稳定',
     worldGenFingerprint(sharedA) !== worldGenFingerprint(sharedB) &&
     worldGenFingerprint(sharedA) === worldGenFingerprint(
       { seed: 1, a: { v: 1 }, b: { v: 1 } }));

  // 拒绝计数时效窗口/清零
  resetDeadReckonRejected();
  updateDeadReckon(null, null, null, null);
  updateDeadReckon(NaN, 0, 1, 0);
  ok('拒绝近窗口计数', getDeadReckonRejectedRecent(30000) === 2 &&
     getDeadReckonRejectedCount() === 2);
  ok('拒绝窗口过期清零（总计数保留对账）',
     getDeadReckonRejectedRecent(30000, Date.now() + 31000) === 0 &&
     getDeadReckonRejectedCount() === 2);
  resetDeadReckonRejected();
  ok('拒绝计数显式复位', getDeadReckonRejectedCount() === 0);

  // sync2DTarget 决策 / HUD 负速 / 徽标模型
  ok('sync2D null ego reject 不落原点',
     decideEgoFeed({ metrics: { scene: { ego: null }, vehicle: {} } }).action === 'none');
  ok('sync2D 坏 ego reject 计数路径',
     decideEgoFeed({ metrics: { scene: { ego: { x: true, y: 0, heading: 0, speed: 1 } } } })
       .action === 'reject');
  const feedOk = decideEgoFeed({ metrics: { scene: {
    ego: { x: 1, y: 2, heading: 0.1, speed: -1.9, vx: 1 }, t_us: 2000000 } } });
  ok('sync2D 合法 feed 透传 vx/t_us', feedOk.action === 'feed' &&
     feedOk.speed === -1.9 && feedOk.dataTs === 2 && feedOk.vy === undefined);
  const hist = [];
  const vehFeed = decideEgoFeed({ metrics: { vehicle: { x: 10, y: 2, speed: 3 } } },
    { lastHeading: 0.5, gpsHistory: hist });
  ok('sync2D vehicle-only 全有限才喂', vehFeed.action === 'feed' && hist.length === 1);
  ok('sync2D vehicle 坏坐标不喂',
     decideEgoFeed({ metrics: { vehicle: { x: null, y: 2, speed: 3 } } }).action === 'none');
  const neg = formatHudSpeed(-1.96, false);
  ok('HUD 负速 km/h 与 m/s 同带符号 + 倒车',
     neg.kmhText === '-7' && neg.msText.includes('-2.0 m/s') && neg.msText.includes('倒车'),
     JSON.stringify(neg));
  ok('HUD stale 负速衰减口径 + 最后已知',
     formatHudSpeed(-0.4, true).msText.includes('最后已知'));
  ok('HUD 速度条倒车按绝对值填充', speedFillFraction(-5, 10) > 0.4);
  ok('HUD 无数据占位', formatHudSpeed(null, false).kmhText === '--');
  const badge = buildWorldDiagModel({
    diagnostics: { warnings: ['w1'], dropped: { edges: 1, customProps: 2, excludeZones: 0 } },
    fetchError: { code: 'INVALID_LAYOUT', message: 'hash mismatch' },
    rejectedRecent: 3,
    worker: { mode: 'sync-unsupported' },
    droppedEntities: 2,
  });
  ok('徽标 sync-unsupported 上徽标 + 中文详情可达',
     badge.text.includes('Worker不支持') && badge.details.some(d => d.includes('不支持 Web Worker')) &&
     badge.details.some(d => d.includes('校验未通过')) &&
     badge.details.some(d => d.includes('近 30 秒拒绝')));
  ok('徽标无异常不显示', buildWorldDiagModel({ worker: { mode: 'worker' } }).text === '');
  ok('徽标恢复验证中常驻文案',
     buildWorldDiagModel({ worker: { mode: 'worker', recovering: true,
       degradedReason: 'WORKER_TIMEOUT: x' } }).text.includes('恢复验证中'));

  // D1: 旧 worker onerror 不误杀新 worker pending + 解绑
  const inst3 = [];
  globalThis.Worker = class FakeWorker3 {
    constructor() { inst3.push(this); this.terminated = false; }
    postMessage(msg) {
      if (this.hang) return;
      setTimeout(() => this.onmessage && this.onmessage({
        data: { id: msg.id, success: true, result: processTopologyPayload(msg.payload) },
      }), 5);
    }
    terminate() { this.terminated = true; }
  };
  terminateWorkerBridge(); initWorkerBridge();
  const oldWorker = inst3[inst3.length - 1];
  const oldOnError = oldWorker.onerror;
  terminateWorkerBridge();
  ok('D1 terminate 解绑旧 worker 处理器',
     oldWorker.onerror === null && oldWorker.onmessage === null);
  initWorkerBridge();
  const newWorker = inst3[inst3.length - 1];
  newWorker.hang = true;
  const pendingNew = processTopologyAsync(
    { metrics: { scene: { entities: [], road_network: { edges: [] } } } },
    { timeoutMs: 5000 }).then(() => 'resolved', (e) => e.code);
  oldOnError(new Error('old worker late error'));
  await new Promise((r) => setTimeout(r, 30));
  ok('D1 旧 worker onerror 不误杀新 pending',
     getPendingWorkerCount() === 1 && getWorkerBridgeState().mode === 'worker' &&
     newWorker.terminated === false);
  terminateWorkerBridge();
  ok('D1 新 pending 仅被 terminate 拒绝', (await pendingNew) === 'WORKER_TERMINATED');
  delete globalThis.Worker;
  terminateWorkerBridge();
  ok('Worker 无宿主 sync-unsupported 状态', (() => {
    initWorkerBridge();
    return getWorkerBridgeState().mode === 'sync-unsupported';
  })());
  terminateWorkerBridge();

  // MapData null/坐标量级/格爆炸/超时诊断
  resetMapData();
  ok('MapData setMapData null 判空不抛错', setMapData('x', null) === null &&
     getMapDataFetchError('x').code === 'INVALID_MAP');
  ok('MapData fetchSegmentIndex null 判空', (await fetchSegmentIndex(null)) === null);
  const hugeRoads = [{ id: 'r', centerline: [[0, 0, 0], [900000, 900000, 0]] }];
  const hugeKept = selectBuildingsForPreview(
    [{ x: 450000, y: 450100 }, { x: 1e12, y: 0 }, { x: 0, y: 900000 }], hugeRoads);
  ok('MapData 超长段格爆炸防护 + 超界坐标丢弃', hugeKept.length === 1,
     'kept=' + hugeKept.length);
  resetMapData();
  setMapData('bigcoord', { road_network: { roads: [
    { id: 'bad', centerline: [[1e12, 0, 0], [1e12 + 100, 0, 0]], lanes: [] },
    { id: 'good', centerline: [[0, 0, 0], [100, 0, 0]], lanes: [] },
  ], junctions: [], buildings: [] } });
  ok('MapData 超界坐标 road 不生成边',
     mapDataForScenario('bigcoord').edges.length === 1);
  resetMapData();
}

console.log(`\n--- 总结: ${pass} pass, ${fail} fail ---`);
process.exit(fail ? 1 : 0);
