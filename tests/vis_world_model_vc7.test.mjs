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
  getWorldLayoutFetchError, getWorldLayoutFetchErrorForBanner,
  WORLD_LAYOUT_MISMATCH_RETRY_COOLDOWN_MS,
  WORLD_LAYOUT_MISMATCH_BANNER_GRACE_MS,
} from '../tools/flowboard/js/vis/model/WorldLayoutClient.js';
import { roadNetworkHash, invalidateRoadNetworkHash, contentSignature, worldGenFingerprint,
  WG_FINGERPRINT_MAX_DEPTH } from '../tools/flowboard/js/vis/store/SceneStore.js';
import { selectBuildingsForPreview, resetMapData, setMapData, mapDataForScenario,
  loadSegment, getMapDataFetchError, fetchSegmentIndex, fetchMapJsonWithTimeout }
  from '../tools/flowboard/js/vis/model/MapData.js';
import { buildWorldDiagModel, worldDiagBadgeLabel, fetchErrorShortZh,
  mapErrorShortZh, DROPPED_ENTITIES_WINDOW_MS }
  from '../tools/flowboard/js/vis/hud/WorldDiag.js';
import { computeWorldDiagLayout, createWorldDiagBadge,
  estimateDetailNeededHeight, DETAIL_MIN_READABLE_PX }
  from '../tools/flowboard/js/vis/hud/WorldDiagBadge.js';
import { buildHmiState } from '../tools/flowboard/js/vis/hud/HmiModel.js';
import { minimapLabelText } from '../tools/flowboard/js/vis/MinimapHUD.js';
import { createTopologyAuditScheduler, auditContentKey, entitiesSignature }
  from '../tools/flowboard/js/vis/core/TopologyAudit.js';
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
import { getCachedWorldLayout, validateAuthoritativeLayout, LAYOUT_MAX_ENTRIES } from '../tools/flowboard/js/vis/model/WorldLayoutClient.js';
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
  ok('E1 hash 不等返回 null + HASH_MISMATCH（与内容校验失败分开报）',
     mismatch === null && getWorldLayoutFetchError().code === 'HASH_MISMATCH');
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

  // hash 对齐门控（p2p 启动横幅瞬态）：409 mismatch 宽限内不
  // 上横幅但错误本体可查、快速重试对齐后自清、持续不一致超
  // 宽限照常横幅、serverHash 抖动不重置宽限。
  {
    const origFetch4 = globalThis.fetch;
    let calls409 = 0;
    let serverHashNow = 'srv-old';
    globalThis.fetch = async () => {
      calls409++;
      return { ok: false, status: 409,
               json: async () => ({ ok: false, error: 'hash_mismatch',
                                    requested_hash: 'h-align',
                                    current_hash: serverHashNow }) };
    };
    await fetchWorldLayout('h-align');
    const rawErr = getWorldLayoutFetchError('h-align');
    ok('409 mismatch 错误本体立即记录（含 serverHash 对账）',
       rawErr && rawErr.code === 'HASH_MISMATCH' &&
       rawErr.serverHash === 'srv-old' && rawErr.count === 1);
    ok('mismatch 宽限内横幅面不误报',
       getWorldLayoutFetchErrorForBanner('h-align') === null);
    ok('mismatch 持续超宽限横幅面照常报错（真故障不隐藏）',
       getWorldLayoutFetchErrorForBanner('h-align',
         rawErr.firstAt + WORLD_LAYOUT_MISMATCH_BANNER_GRACE_MS) !== null);
    // 冷却内不重复打后端；过快速冷却（远小于 10s）即重试
    await fetchWorldLayout('h-align');
    ok('mismatch 快速冷却内不重复请求', calls409 === 1);
    await new Promise((r) => setTimeout(r,
      WORLD_LAYOUT_MISMATCH_RETRY_COOLDOWN_MS + 150));
    serverHashNow = 'srv-other'; // 文件被另一实例覆盖：抖动
    await fetchWorldLayout('h-align');
    const rawErr2 = getWorldLayoutFetchError('h-align');
    ok('mismatch 过快速冷却即重试（不对齐后等 10s）', calls409 === 2);
    ok('serverHash 抖动不重置宽限 firstAt 且 count 累计',
       rawErr2.firstAt === rawErr.firstAt && rawErr2.count === 2 &&
       rawErr2.serverHash === 'srv-other');
    // 对齐：同 hash 拉取成功后错误与横幅面一并自清
    await new Promise((r) => setTimeout(r,
      WORLD_LAYOUT_MISMATCH_RETRY_COOLDOWN_MS + 150));
    globalThis.fetch = async () => ({ ok: true, json: async () => ({
      world_hash: 'h-align', authoritative: 'world_engine',
      poles: [], trees: [], barriers: { posts: [], spans: [] } }) });
    const aligned = await fetchWorldLayout('h-align');
    ok('hash 对齐后权威 layout 上图且错误自清',
       aligned !== null && getWorldLayoutFetchError('h-align') === null &&
       getWorldLayoutFetchErrorForBanner('h-align') === null);
    // 非 mismatch 错误不享宽限：503 立即上横幅面
    clearWorldLayoutCache();
    globalThis.fetch = async () => ({ ok: false, status: 503,
                                      json: async () => null });
    await fetchWorldLayout('h-503');
    ok('非 mismatch 错误横幅面立即报错（宽限只给对齐竞态）',
       getWorldLayoutFetchErrorForBanner('h-503') !== null &&
       getWorldLayoutFetchErrorForBanner('h-503').code === 'HTTP_503');
    globalThis.fetch = origFetch4;
    clearWorldLayoutCache();
  }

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

console.log('--- 9. R4 必须改回归 ---');
{
  /* ── 小窗组合态统一排布：900×700 场景区约 872×354 实测矩形 ── */
  const R = (left, top, width, height) =>
    ({ left, top, width, height, right: left + width, bottom: top + height });
  const scene = { sceneWidth: 872, sceneHeight: 354, badgeHeight: 32,
    hud: R(14, 219, 844, 121), minimap: R(642, 10, 220, 160) };
  const overlaps = (a, b) => a && b && a.left < b.right && a.right > b.left &&
    a.top < b.bottom && a.bottom > b.top;
  const badgeRect = (l) => R(l.left, l.top, l.maxWidth, 32);
  const detailRect = (l) => R(l.detailLeft, l.detailTop, l.detailWidth, l.detailMaxHeight); // R5 详情可拐角偏移，按实际矩形验
  const checkCombo = (name, env) => {
    const l = computeWorldDiagLayout({ ...scene, ...env });
    const obstacles = [env.banner, env.laneDiag, env.timeline,
      scene.hud, scene.minimap].filter(Boolean);
    const bad = obstacles.some((o) => overlaps(badgeRect(l), o) ||
      overlaps(detailRect(l), o));
    ok('R4 组合排布不叠压：' + name, !bad && l.detailMaxHeight >= 28,
       JSON.stringify(l));
    return l;
  };
  const banner = R(12, 96, 260, 28);
  const lane = R(14, 90, 306, 170);
  const timeline = R(44, 145, 784, 64);
  checkCombo('stale 横幅+降级展开', { banner });
  checkCombo('车道诊断+降级', { laneDiag: lane });
  checkCombo('事故时间轴+降级', { timeline });
  checkCombo('stale+车道诊断（横幅锚诊断右侧）',
    { banner: R(332, 96, 260, 28), laneDiag: lane });
  checkCombo('stale+时间轴+降级', { banner, timeline });
  checkCombo('无组合默认左列', {});

  /* ── 展开箭头同步：假 DOM 点击后箭头/aria/详情同帧一致 ── */
  const fakeEl = () => ({
    children: [], style: {}, attrs: {}, listeners: {}, textContent: '',
    id: '', type: '', title: '',
    setAttribute(k, v) { this.attrs[k] = v; },
    addEventListener(ev, fn) { this.listeners[ev] = fn; },
    appendChild(c) { this.children.push(c); c.parentNode = this; },
    remove() { this.removed = true; },
  });
  const fakeDoc = { createElement: () => fakeEl() };
  const host = fakeEl();
  const ctl = createWorldDiagBadge(fakeDoc, host);
  const model = { text: '世界模型降级 · 警告1', details: ['编译警告：x'] };
  ctl.update(model, { ...scene, banner });
  const els = ctl.elements;
  ok('R4 徽标收起箭头 ▸ 详情 + aria=false',
     els.badge.textContent.endsWith('▸ 详情') &&
     els.badge.attrs['aria-expanded'] === 'false' &&
     els.detail.style.display === 'none', els.badge.textContent);
  els.badge.listeners.click();
  ok('R4 点击展开箭头同步 ▾ 收起 + aria=true + 详情可见',
     els.badge.textContent.endsWith('▾ 收起') &&
     els.badge.attrs['aria-expanded'] === 'true' &&
     els.detail.style.display === '' && ctl.expanded === true,
     els.badge.textContent);
  els.badge.listeners.click();
  ok('R4 点击收起箭头同步回 ▸',
     els.badge.textContent.endsWith('▸ 详情') && ctl.expanded === false);
  ok('R4 badgeLabel 纯函数同源', worldDiagBadgeLabel('t', true) === 't ▾ 收起' &&
     worldDiagBadgeLabel('t', false) === 't ▸ 详情' &&
     worldDiagBadgeLabel('', true) === '');
  ctl.dispose();
  ok('R4 徽标 dispose 移除 DOM + 复位展开态',
     els.wrap.removed === true && ctl.expanded === false && !ctl.visible);

  /* ── droppedEntities 时效窗 + 文案准确/中文 ── */
  const fresh = buildWorldDiagModel({ droppedEntities: 3,
    droppedEntitiesAgeMs: 5000, worker: { mode: 'worker' } });
  ok('R4 审计计数时效窗内上徽标', fresh.text.includes('丢弃重复/无效实体3'));
  const staleAudit = buildWorldDiagModel({ droppedEntities: 3,
    droppedEntitiesAgeMs: DROPPED_ENTITIES_WINDOW_MS + 1000,
    worker: { mode: 'worker' } });
  ok('R4 审计计数过期清零不上徽标', staleAudit.text === '', staleAudit.text);
  ok('R4 INVALID_LAYOUT 短文案准确（校验拒绝非拉取失败）',
     fetchErrorShortZh('INVALID_LAYOUT').includes('校验未通过') &&
     !fetchErrorShortZh('INVALID_LAYOUT').includes('拉取失败') &&
     fetchErrorShortZh('FETCH_FAILED').includes('拉取失败'));
  const zhBadge = buildWorldDiagModel({
    fetchError: { code: 'FETCH_FAILED', message: 'Failed to fetch' },
    mapError: { code: 'HTTP_500', message: 'map preview HTTP 500' },
    worker: { mode: 'sync-degraded',
      degradedReason: 'WORKER_TIMEOUT: Worker topology request timed out' },
  });
  ok('R4 警告全中文（英文 message 不直出、代码对账保留）',
     !zhBadge.text.includes('FETCH_FAILED') &&
     zhBadge.details.every((d) => !d.includes('Failed to fetch') &&
       !d.includes('timed out')) &&
     zhBadge.details.some((d) => d.includes('代码 FETCH_FAILED')) &&
     zhBadge.details.some((d) => d.includes('拓扑处理超时')),
     JSON.stringify(zhBadge));

  /* ── HUD 负小值 ── */
  const negSmall = formatHudSpeed(-0.04, false);
  ok('R4 HUD 负小值归一 0（无 -0.0、无假倒车）',
     negSmall.kmhText === '0' && negSmall.msText === '0.0 m/s',
     JSON.stringify(negSmall));
  const negTiny = formatHudSpeed(-0.001, true);
  ok('R4 HUD stale 负小值 0.0 + 最后已知',
     negTiny.msText === '0.0 m/s · 最后已知', negTiny.msText);
  ok('R4 HUD 真倒车仍带符号+倒车',
     formatHudSpeed(-0.5, false).msText.includes('-0.5 m/s · 倒车'));

  /* ── E1 全数组条目校验 + null 回归 + 量级上界 ── */
  const baseLayout = () => ({ world_hash: 'h', poles: [{ x: 1, y: 2 }],
    trees: [{ x: 3, y: 4 }], barriers: { posts: [{ x: 5, y: 6 }],
      spans: [{ x: 7, y: 8, len: 3 }] },
    piers: [{ x: 1, y: 1 }], signs: [{ x: 2, y: 2 }],
    furniture: [{ x: 3, y: 3 }], buildings: [{ x: 4, y: 4, height: 20 }],
    props: [{ x: 5, y: 5 }] });
  ok('R4 E1 全数组合法通过', validateAuthoritativeLayout(baseLayout(), 'h') === '');
  for (const k of ['poles', 'trees', 'piers', 'signs', 'furniture',
                   'buildings', 'props']) {
    const l = baseLayout(); l[k] = [null];
    ok('R4 E1 null 条目拒绝：' + k, validateAuthoritativeLayout(l, 'h') !== '');
  }
  const lPost = baseLayout(); lPost.barriers.posts = [null];
  ok('R4 E1 null 条目拒绝：barriers.posts',
     validateAuthoritativeLayout(lPost, 'h') !== '');
  const lSpan = baseLayout(); lSpan.barriers.spans = [null];
  ok('R4 E1 null 条目拒绝：barriers.spans',
     validateAuthoritativeLayout(lSpan, 'h') !== '');
  const lHuge = baseLayout(); lHuge.trees = [{ x: 1e12, y: 0 }];
  ok('R4 E1 坐标量级上界拒绝', validateAuthoritativeLayout(lHuge, 'h') !== '');
  const lHuge2 = baseLayout(); lHuge2.buildings = [{ x: 0, y: -2e6 }];
  ok('R4 E1 可选数组量级上界拒绝', validateAuthoritativeLayout(lHuge2, 'h') !== '');
  const lBadSize = baseLayout(); lBadSize.barriers.spans = [{ x: 1, y: 1, len: -3 }];
  ok('R4 E1 坏尺寸拒绝', validateAuthoritativeLayout(lBadSize, 'h') !== '');
  const lArr = baseLayout(); lArr.props = [[1, 2]];
  ok('R4 E1 数组条目拒绝', validateAuthoritativeLayout(lArr, 'h') !== '');

  /* ── 编译多维预算：总长度/节点超限降级 ── */
  const longEdge = compileWorld({ edges: [{ id: 0, name: 'long', type: 'urban',
    lanes: 2, lane_width: 3.5, length: 200000,
    nodes: [[0, 0, 0], [200000, 0, 0]] }] }, { seed: 1 });
  ok('R4 编译总长度超限降级+警告',
     longEdge.poles.length === 0 &&
     longEdge.diagnostics.warnings.some((w) => w.includes('总长度超本地编译上限')),
     longEdge.diagnostics.warnings.join('|'));
  const manyNodes = [];
  for (let i = 0; i < 200000; i++) manyNodes.push([i * 0.1, 0, 0]);
  const nodeHeavy = compileWorld({ edges: [{ id: 0, name: 'dense', type: 'urban',
    lanes: 2, lane_width: 3.5, length: 20000, nodes: manyNodes }] }, { seed: 1 });
  ok('R4 编译总节点超限降级+警告',
     nodeHeavy.poles.length === 0 &&
     nodeHeavy.diagnostics.warnings.some((w) => w.includes('总节点数超本地编译上限')));
  const withinBudget = compileWorld(rnStraight(), { seed: 1 });
  ok('R4 预算内正常编译不降级', withinBudget.poles.length > 0 &&
     withinBudget.diagnostics.warnings.length === 0);

  /* ── Worker 审计调度：内容键/单飞合并/节流/复审/reset ── */
  const rnA = rnStraight();
  const keyA = auditContentKey('s', rnA, [{ id: 1, type: 'car', x: 1, y: 2 }]);
  const keyB = auditContentKey('s', rnA, [{ id: 1, type: 'car', x: 1, y: 2 },
    { id: 1, type: 'car', x: 9, y: 9 }]);
  ok('R4 审计内容键实体变化敏感', keyA !== keyB);
  ok('R4 实体签名 ego 不入表口径',
     entitiesSignature([{ id: 0, type: 'ego', x: 5, y: 5 }]) !==
     entitiesSignature([]) &&
     entitiesSignature([{ id: 1, type: 'car', x: 1, y: 2 }]) ===
     entitiesSignature([{ id: 1, type: 'car', x: 1, y: 2 }]));
  {
    let clock = 0;
    const timers = [];
    const calls = [];
    const results = [];
    let release = null;
    const sched = createTopologyAuditScheduler({
      process: (payload) => {
        calls.push(payload.tag);
        return new Promise((res) => { release = () => res({ tag: payload.tag }); });
      },
      onResult: (r) => results.push(r.tag),
      now: () => clock,
      setTimer: (fn, ms) => { timers.push({ fn, at: clock + ms }); return timers.length; },
      clearTimer: () => {},
      minIntervalMs: 1000, reviewIntervalMs: 20000,
    });
    sched.submit('k1', { tag: 'a' });
    sched.submit('k2', { tag: 'b' }); // 在途合并
    sched.submit('k3', { tag: 'c' }); // 只留最新
    ok('R4 审计单飞： 在途只发一份', calls.length === 1 && sched.hasPending);
    release(); await Promise.resolve(); await Promise.resolve();
    /* 节流窗内待审不立即发，定时器到点补发最新 */
    ok('R4 审计节流：窗内不补发', calls.length === 1 && timers.length === 1);
    clock = 1000; timers[0].fn();
    ok('R4 审计合并补发最新（跳过中间态）',
       calls.length === 2 && calls[1] === 'c', calls.join(','));
    release(); await Promise.resolve(); await Promise.resolve();
    ok('R4 审计结果序 a→c', results.join(',') === 'a,c', results.join(','));
    ok('R4 内容未变未到复审期不重审', sched.submit('k3', { tag: 'c2' }) === false);
    clock = 1000 + 20001;
    ok('R4 到复审期同内容重审（时效不断档）',
       sched.submit('k3', { tag: 'c3' }) === true);
    sched.reset();
    ok('R4 审计 reset 清待审/在途态', !sched.hasPending && !sched.inFlight);
  }

  /* ── D1 _worker=null 窗口旧 onerror 不熔断 ── */
  {
    const inst = [];
    globalThis.Worker = class FakeWorkerR4 {
      constructor() { inst.push(this); this.terminated = false; }
      postMessage(msg) {
        setTimeout(() => this.onmessage && this.onmessage({
          data: { id: msg.id, success: true, result: processTopologyPayload(msg.payload) },
        }), 5);
      }
      terminate() { this.terminated = true; }
    };
    terminateWorkerBridge(); initWorkerBridge();
    const w = inst[inst.length - 1];
    const savedOnError = w.onerror;
    terminateWorkerBridge(); // _worker=null 窗口
    const failuresBefore = getWorkerBridgeState().failureCount;
    savedOnError(new Error('late error after terminate'));
    ok('R4 D1 _worker=null 旧 onerror 不熔断不记失败',
       getWorkerBridgeState().failureCount === failuresBefore &&
       getWorkerBridgeState().mode !== 'sync-degraded',
       JSON.stringify(getWorkerBridgeState()));
    /* 超时不主线程重算：syncFallback unsupported + 载荷 getter 计数 */
    initWorkerBridge();
    const w2 = inst[inst.length - 1];
    w2.postMessage = () => {}; // 永不回
    let payloadReads = 0;
    const countingPayload = {};
    Object.defineProperty(countingPayload, 'metrics', {
      get() { payloadReads++; return { scene: { entities: [] } }; },
    });
    let timeoutCode = '';
    try {
      await processTopologyAsync(countingPayload,
        { timeoutMs: 40, syncFallback: 'unsupported' });
    } catch (e) { timeoutCode = e.code; }
    ok('R4 Worker 超时 reject 且不主线程重算载荷',
       timeoutCode === 'WORKER_TIMEOUT' && payloadReads === 0,
       'code=' + timeoutCode + ' reads=' + payloadReads);
    let degradedCode = '';
    try {
      await processTopologyAsync(countingPayload,
        { timeoutMs: 40, syncFallback: 'unsupported' });
    } catch (e) { degradedCode = e.code; }
    ok('R4 熔断冷却期审计档 reject 不同步重算',
       degradedCode === 'WORKER_DEGRADED' && payloadReads === 0,
       'code=' + degradedCode + ' reads=' + payloadReads);
    delete globalThis.Worker;
    terminateWorkerBridge();
  }

  /* ── MapData 段 HTTP 诊断/成功清/代次/body 超时 ── */
  {
    resetMapData();
    setMapData('segmap', { road_network: { roads: [
      { id: 'r1', centerline: [[0, 0, 0], [100, 0, 0]], lanes: [] },
    ], junctions: [], buildings: [] } });
    const origFetch = globalThis.fetch;
    globalThis.fetch = async () => ({ ok: false, status: 500,
      json: async () => ({}) });
    const segFail = await loadSegment('segmap', 0);
    ok('R4 段 HTTP 500 记诊断（不静默 false）',
       segFail === false && getMapDataFetchError('segmap') &&
       getMapDataFetchError('segmap').code === 'HTTP_500');
    ok('R4 mapError 按 map 过滤', getMapDataFetchError('other') === null);
    globalThis.fetch = async () => ({ ok: true, json: async () => ({
      ok: true, map: { roads: [
        { id: 'r2', centerline: [[0, 50, 0], [100, 50, 0]], lanes: [] }] } }) });
    const segOk = await loadSegment('segmap', 0);
    ok('R4 段成功合并 + 清同 map 错误',
       segOk === true && getMapDataFetchError('segmap') === null &&
       mapDataForScenario('segmap').edges.length === 2);
    /* 代次：段在途时同 mapId 重注入，旧段不合并进新数据 */
    let releaseSeg = null;
    globalThis.fetch = () => new Promise((res) => {
      releaseSeg = () => res({ ok: true, json: async () => ({
        ok: true, map: { roads: [
          { id: 'stale-road', centerline: [[0, 99, 0], [100, 99, 0]], lanes: [] }] } }) });
    });
    const pendingSeg = loadSegment('segmap', 1);
    await new Promise((r) => setTimeout(r, 10)); // fetch 已发出、在途
    setMapData('segmap', { road_network: { roads: [
      { id: 'fresh', centerline: [[0, 0, 0], [100, 0, 0]], lanes: [] },
    ], junctions: [], buildings: [] } });
    releaseSeg();
    const staleSegResult = await pendingSeg;
    ok('R4 loadSegment 代次：旧段不合并进重注入数据',
       staleSegResult === false &&
       mapDataForScenario('segmap').edges.every((e) => e.name !== 'stale-road'));
    /* 段索引 HTTP 诊断 + 成功清 */
    globalThis.fetch = async () => ({ ok: false, status: 503,
      json: async () => ({}) });
    const idxFail = await fetchSegmentIndex('segmap');
    ok('R4 段索引 HTTP 503 记诊断',
       idxFail === null && getMapDataFetchError('segmap').code === 'HTTP_503');
    globalThis.fetch = async () => ({ ok: true, json: async () => ({
      ok: true, map: { n_segments: 2 } }) });
    const idxOk = await fetchSegmentIndex('segmap');
    ok('R4 段索引成功 + 清错误',
       idxOk && idxOk.n_segments === 2 && getMapDataFetchError('segmap') === null);
    /* body 超时：响应头到、json 永不回（且不响应 abort） */
    globalThis.fetch = async () => ({ ok: true,
      json: () => new Promise(() => {}) });
    let bodyTimeoutCode = '';
    try {
      await fetchMapJsonWithTimeout('/api/map/segment', { method: 'POST' }, 40);
    } catch (e) { bodyTimeoutCode = e.code; }
    ok('R4 fetch 超时覆盖 body 读取', bodyTimeoutCode === 'FETCH_TIMEOUT',
       bodyTimeoutCode);
    globalThis.fetch = origFetch;
    resetMapData();
  }

  /* ── diagnostics dispose 清拒绝/审计 ── */
  {
    resetDeadReckonRejected();
    updateDeadReckon(null, null, null, null);
    const d = createSceneDirector(new THREE.Scene());
    d.init();
    d.getStore().workerTopology = { droppedEntities: 5, at: Date.now() };
    d.dispose();
    ok('R4 director dispose 清拒绝计数 + 审计结果',
       getDeadReckonRejectedCount() === 0 &&
       d.getStore().workerTopology === null);
  }

  /* ── hash64 两半断言：内容变化两半都变 ── */
  {
    const halves = (h) => [h.slice(-16, -8), h.slice(-8)];
    const w1 = compileWorld(rnStraight(), { seed: 42 }).world_hash;
    const rnMoved = rnStraight();
    rnMoved.edges[0].nodes = [[0, 10, 0], [600, 10, 0]];
    const w2 = compileWorld(rnMoved, { seed: 42 }).world_hash;
    ok('R4 world_hash 两半均随内容变化',
       halves(w1)[0] !== halves(w2)[0] && halves(w1)[1] !== halves(w2)[1],
       w1 + ' vs ' + w2);
    const r1 = roadNetworkHash(rnStraight());
    const r2 = roadNetworkHash(rnMoved);
    ok('R4 roadNetworkHash 两半均随内容变化',
       halves(r1)[0] !== halves(r2)[0] && halves(r1)[1] !== halves(r2)[1],
       r1 + ' vs ' + r2);
    const t1 = processTopologyPayload({ metrics: { scene: {
      road_network: rnStraight(), entities: [] } } }).roadHash;
    const t2 = processTopologyPayload({ metrics: { scene: {
      road_network: rnMoved, entities: [] } } }).roadHash;
    ok('R4 worker roadHash 两半均随内容变化',
       halves(t1)[0] !== halves(t2)[0] && halves(t1)[1] !== halves(t2)[1],
       t1 + ' vs ' + t2);
    const g1 = worldGenFingerprint({ seed: 1, preset: 'urban_arterial' });
    const g2 = worldGenFingerprint({ seed: 2, preset: 'urban_arterial' });
    ok('R4 worldGen 指纹两半均随内容变化',
       halves(g1)[0] !== halves(g2)[0] && halves(g1)[1] !== halves(g2)[1],
       g1 + ' vs ' + g2);
  }

  /* ── 指纹 getter 兜底 / 深度与量化登记 ── */
  {
    const evil = { seed: 1 };
    Object.defineProperty(evil, 'boom', {
      enumerable: true, get() { throw new Error('getter boom'); },
    });
    let fpEvil = '';
    let threw = false;
    try { fpEvil = worldGenFingerprint(evil); } catch { threw = true; }
    ok('R4 指纹 getter 抛错兜底不炸', !threw && fpEvil.startsWith('wg_'), fpEvil);
    ok('R4 指纹 getter 兜底稳定且其余键敏感',
       worldGenFingerprint(evil) === fpEvil &&
       worldGenFingerprint({ seed: 2, boom: 1 }) !== fpEvil);
    const deep = (depth, leaf) => {
      let v = { leaf };
      for (let i = 0; i < depth; i++) v = { child: v };
      return v;
    };
    ok('R4 指纹深度内差异可检出',
       worldGenFingerprint(deep(10, 1)) !== worldGenFingerprint(deep(10, 2)));
    ok('R4 指纹超深度差异同指纹（登记边界 ' + WG_FINGERPRINT_MAX_DEPTH + '）',
       worldGenFingerprint(deep(WG_FINGERPRINT_MAX_DEPTH + 10, 1)) ===
       worldGenFingerprint(deep(WG_FINGERPRINT_MAX_DEPTH + 10, 2)));
    ok('R4 指纹数字量化 0.001 登记边界',
       worldGenFingerprint({ v: 1.0001 }) === worldGenFingerprint({ v: 1.0002 }) &&
       worldGenFingerprint({ v: 1.001 }) !== worldGenFingerprint({ v: 1.002 }));
  }
}


console.log('--- 10. R5 必须改回归 ---');
{
  const R = (left, top, width, height) =>
    ({ left, top, width, height, right: left + width, bottom: top + height });
  const overlaps = (a, b) => a && b && a.left < b.right && a.right > b.left &&
    a.top < b.bottom && a.bottom > b.top;
  const details = ['权威布局拉取失败，本地兜底，冷却后重试（代码 FETCH_FAILED）'];
  const badgeText = '世界模型降级 · 权威布局拉取失败·本地兜底 ▾ 收起 · 详情可滚动';
  /* R4 三组合实测几何 + R5 补障碍：冻结框/图层 chips */
  const base = { sceneWidth: 874, sceneHeight: 320, badgeHeight: 28,
    details, badgeText, hud: R(14, 214, 846, 96),
    minimap: R(644, 10, 220, 160), layerBar: R(270, 10, 594, 30),
    freezeBox: R(12, 162, 424, 62) };
  const checkR5 = (name, env) => {
    const l = computeWorldDiagLayout({ ...base, ...env });
    const badge = R(l.left, l.top, l.maxWidth, 62);
    const detail = R(l.detailLeft, l.detailTop, l.detailWidth,
      Math.min(l.detailMaxHeight, l.detailNeededHeight));
    const obs = [base.hud, base.minimap, base.layerBar, base.freezeBox,
      env.banner, env.laneDiag, env.timeline].filter(Boolean);
    const bad = obs.some((o) => overlaps(detail, o));
    ok('R5 组合全文可读不叠压（含冻结框/chips）：' + name,
       !bad && !l.scrollable &&
       l.detailMaxHeight >= l.detailNeededHeight,
       JSON.stringify(l));
    return l;
  };
  checkR5('stale+降级', { banner: R(12, 96, 238, 30) });
  checkR5('车道诊断+降级', { banner: R(332, 96, 238, 30),
    laneDiag: R(14, 90, 306, 165) });
  checkR5('时间轴+降级', { banner: R(12, 96, 238, 30),
    timeline: R(57, 124, 760, 78) });
  /* showcase：徽标避场景说明 topbar + controls + 演示冻结框 */
  const show = computeWorldDiagLayout({ sceneWidth: 1920,
    sceneHeight: 1080, badgeHeight: 28, details, badgeText,
    topbar: R(120, 12, 520, 128), controls: R(810, 1010, 300, 44),
    freezeBox: R(12, 930, 300, 54) });
  ok('R5 showcase 徽标避场景说明',
     !overlaps(R(show.left, show.top, show.maxWidth, 28),
       R(120, 12, 520, 128)) && show.top >= 148, JSON.stringify(show));
  /* 详情最低可读高/滚动 affordance：长详情在时间轴组合被封顶
   * 时 scrollable 明示 + 徽标文案带滚动提示 */
  const longDetails = ['编译警告：' + 'x'.repeat(120),
    '编译警告：' + 'y'.repeat(120)];
  const capped = computeWorldDiagLayout({ ...base,
    details: longDetails, banner: R(12, 96, 238, 30),
    timeline: R(57, 124, 760, 78) });
  ok('R5 长详情封顶 scrollable 明示',
     capped.scrollable === true &&
     capped.detailMaxHeight >= 28, JSON.stringify(capped));
  ok('R5 滚动 affordance 文案',
     worldDiagBadgeLabel('t', true, true).includes('详情可滚动') &&
     !worldDiagBadgeLabel('t', true, false).includes('可滚动'));
  ok('R5 详情所需高估算单调',
     estimateDetailNeededHeight(details, 378) <=
       estimateDetailNeededHeight(details, 192) &&
     estimateDetailNeededHeight(details, 378) <= DETAIL_MIN_READABLE_PX);
  /* 位置连续性：同环境带 previous 不跳位 */
  const first = computeWorldDiagLayout({ ...base, banner: R(12, 96, 238, 30) });
  const second = computeWorldDiagLayout({ ...base,
    banner: R(12, 96, 238, 30),
    previous: { top: first.top, left: first.left } });
  ok('R5 位置连续性同环境不跳位',
     second.top === first.top && second.left === first.left,
     JSON.stringify([first, second]));
  /* 501 文案：静态服务未实现，非接口异常 */
  ok('R5 501 文案准确（地图/布局）',
     mapErrorShortZh('HTTP_501').includes('静态服务无地图接口 501') &&
     fetchErrorShortZh('HTTP_501').includes('静态服务无布局接口 501'));
  const m501 = buildWorldDiagModel({
    mapError: { code: 'HTTP_501', message: 'map preview HTTP 501' } });
  ok('R5 501 详情中文释义',
     m501.details[0].includes('静态服务未实现地图接口') &&
     m501.details[0].includes('代码 HTTP_501'), m501.details[0]);

  /* E1 预算早退：超预算且条目全坏时先报预算（未逐条扫描） */
  const hugeBad = { world_hash: 'h',
    poles: new Array(LAYOUT_MAX_ENTRIES + 1).fill(null), trees: [],
    barriers: { posts: [], spans: [] } };
  const hugeReason = validateAuthoritativeLayout(hugeBad, 'h');
  ok('R5 E1 预算早退先于条目校验',
     hugeReason.includes('超预算'), hugeReason);
  const atBudgetBad = { world_hash: 'h', poles: [null], trees: [],
    barriers: { posts: [], spans: [] } };
  ok('R5 E1 预算内仍逐条校验',
     validateAuthoritativeLayout(atBudgetBad, 'h').includes('非对象'));

  /* 审计 reset 单飞序列：A 在途→reset→B 在途+C 待审→A 落定
   * 不许清 B 的 inFlight 放行 C 并行，B 落定后 C 才补发 */
  {
    let clock = 0;
    const timers = [];
    const calls = [];
    const results = [];
    const releases = {};
    const sched = createTopologyAuditScheduler({
      process: (payload) => {
        calls.push(payload.tag);
        return new Promise((res, rej) => {
          releases[payload.tag] = { res: () => res({ tag: payload.tag }),
            rej: () => rej(new Error('boom ' + payload.tag)) };
        });
      },
      onResult: (r) => results.push(r.tag),
      now: () => clock,
      setTimer: (fn, ms) => { timers.push({ fn, at: clock + ms }); return timers.length; },
      clearTimer: () => {},
      minIntervalMs: 1000, reviewIntervalMs: 20000,
    });
    sched.submit('kA', { tag: 'A' });
    sched.reset();
    ok('R5 审计 reset 清 inFlight', !sched.inFlight);
    sched.submit('kB', { tag: 'B' });
    sched.submit('kC', { tag: 'C' });
    ok('R5 reset 后 B 在途 C 待审', sched.inFlight && sched.hasPending &&
       calls.join(',') === 'A,B', calls.join(','));
    releases.A.res();
    await Promise.resolve(); await Promise.resolve();
    ok('R5 旧 A 落定不清 B 单飞（C 不并行）',
       sched.inFlight && calls.join(',') === 'A,B' &&
       results.length === 0, calls.join(',') + ' results=' + results);
    releases.B.res();
    await Promise.resolve(); await Promise.resolve();
    clock = 1000;
    for (const t of timers.splice(0)) t.fn();
    ok('R5 B 落定后 C 节流补发', calls.join(',') === 'A,B,C', calls.join(','));
    releases.C.res();
    await Promise.resolve(); await Promise.resolve();
    ok('R5 审计结果序 B→C（A 作废）', results.join(',') === 'B,C',
       results.join(','));
    /* 旧代次 reject 同样不清新单飞 */
    sched.submit('kD', { tag: 'D' });
    clock = 2000;
    for (const t of timers.splice(0)) t.fn();
    sched.reset();
    sched.submit('kE', { tag: 'E' });
    if (releases.D) releases.D.rej();
    await Promise.resolve(); await Promise.resolve();
    ok('R5 旧 D reject 不清 E 单飞',
       sched.inFlight && results.join(',') === 'B,C',
       'inFlight=' + sched.inFlight + ' results=' + results);
    if (releases.E) releases.E.res();
    await Promise.resolve(); await Promise.resolve();
  }

  /* 跨面标注：HMI 速度口径 / 小地图降级 */
  const hmiStale = buildHmiState({ metrics: { scene: {
    ego: { speed: 22.3 }, entities: [] } } }, 'stale');
  ok('R5 HMI 速度冲突协调标注',
     hmiStale.driving.speedNote.includes('最后已知速度') &&
     hmiStale.driving.speedNote.includes('HUD'), hmiStale.driving.speedNote);
  const hmiLive = buildHmiState({ metrics: { scene: {
    ego: { speed: 5 }, entities: [] } } }, 'live');
  ok('R5 HMI live 无速度标注', hmiLive.driving.speedNote === '');
  ok('R5 小地图降级标注',
     minimapLabelText('stale', true) === '地图·最后已知' &&
     minimapLabelText('demo', true) === '地图·演示' &&
     minimapLabelText('live', false) === '地图·无路网' &&
     minimapLabelText('live', true) === '地图');
}


console.log(`\n--- 总结: ${pass} pass, ${fail} fail ---`);
process.exit(fail ? 1 : 0);
