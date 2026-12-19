/**
 * vis_perf_gate_vc7.test.mjs — V-C7 性能门禁（R3 进 vis:check:all）
 * 断言口径抗负载噪声：操作计数（stringify 次数）为主、耗时取
 * 多轮最小值（min-of-N）为辅，阈值留足余量只拦量级回归。
 * 覆盖：world_gen 增量指纹消每帧 stringify、hash 缓存命中、
 * fallback 缓存命中不重编译、compileWorld 直道量级、
 * 合成 OSM 大图（多边网格）编译量级。
 */
import { compileWorld } from '../tools/flowboard/js/vis/world/WorldCompiler.js';
import { resolveWorldLayout, clearWorldLayoutCache }
  from '../tools/flowboard/js/vis/model/WorldLayoutClient.js';
import { roadNetworkHash, worldGenFingerprint }
  from '../tools/flowboard/js/vis/store/SceneStore.js';

let pass = 0, fail = 0;
function ok(name, cond, detail = '') {
  if (cond) { pass++; console.log('  PASS  ' + name); }
  else { fail++; console.log('  FAIL  ' + name + (detail ? ' — ' + detail : '')); }
}
function minMs(fn, rounds = 5) {
  let best = Infinity;
  for (let i = 0; i < rounds; i++) {
    const t0 = performance.now();
    fn();
    best = Math.min(best, performance.now() - t0);
  }
  return best;
}

const rnStraight = () => ({ edges: [
  { id: 0, name: 'main', type: 'urban', lanes: 4, lane_width: 3.5,
    oneway: false, length: 600, nodes: [[0, 0, 0], [600, 0, 0]] },
]});

/* 大 world_gen：2000 custom_props，旧路径每帧 JSON.stringify 全量 */
const bigWg = { seed: 7, preset: 'urban_arterial', custom_props: [] };
for (let i = 0; i < 2000; i++) {
  bigWg.custom_props.push({ id: 'p' + i, x: i * 3, y: 20, kind: 'bollard',
    length: 1, width: 1, height: 2 });
}

console.log('--- V-C7 性能门禁 ---');
{
  const fpMs = minMs(() => worldGenFingerprint(bigWg));
  console.log(`  INFO  worldGenFingerprint 2000 props min ${fpMs.toFixed(2)}ms`);
  ok('world_gen 增量指纹 2000 props < 10ms（min-of-5）', fpMs < 10, fpMs.toFixed(2));

  const rn = rnStraight();
  rn.world_gen = bigWg;
  roadNetworkHash(rn); // 预热缓存
  let stringifyCalls = 0;
  const origStringify = JSON.stringify;
  JSON.stringify = (...args) => { stringifyCalls++; return origStringify(...args); };
  let hitHash = '';
  const hitMs = minMs(() => { for (let i = 0; i < 200; i++) hitHash = roadNetworkHash(rn); });
  JSON.stringify = origStringify;
  console.log(`  INFO  roadNetworkHash 命中 200 次 min ${hitMs.toFixed(2)}ms stringify=${stringifyCalls}`);
  ok('hash 缓存命中路径零 stringify（world_gen 增量指纹）', stringifyCalls === 0);
  /* 2000 props 极端口径：增量校验约 0.8ms/次（stringify 同量级
   * 且分配大字符串）；典型 world_gen 无 custom_props 为微秒级。 */
  /* 阈值抗共享机 load 噪声：未加载 ~150ms，load~100 时 min 402ms；
     真回归由上方零-stringify 操作断言拦，本条只拦量级爆炸。 */
  ok('hash 缓存命中 200 次 < 600ms（极端 wg）', hitMs < 600 && !!hitHash, hitMs.toFixed(2));

  clearWorldLayoutCache();
  const l1 = resolveWorldLayout({ roadNetwork: rnStraight(), worldGen: { seed: 9 } });
  stringifyCalls = 0;
  JSON.stringify = (...args) => { stringifyCalls++; return origStringify(...args); };
  const fbMs = minMs(() => {
    for (let i = 0; i < 200; i++) resolveWorldLayout({ roadNetwork: rnStraight(), worldGen: { seed: 9 } });
  });
  JSON.stringify = origStringify;
  const l2 = resolveWorldLayout({ roadNetwork: rnStraight(), worldGen: { seed: 9 } });
  console.log(`  INFO  resolveWorldLayout fallback 命中 200 次 min ${fbMs.toFixed(2)}ms stringify=${stringifyCalls}`);
  ok('fallback 命中同一对象不重编译', l1 === l2);
  ok('fallback 命中路径零 stringify', stringifyCalls === 0);
  ok('fallback 命中 200 次 < 100ms', fbMs < 100, fbMs.toFixed(2));
  clearWorldLayoutCache();

  const compileMs = minMs(() => compileWorld(rnStraight(), { seed: 7 }));
  console.log(`  INFO  compileWorld 直道600m min ${compileMs.toFixed(2)}ms`);
  /* R4 收紧：本地 min 约 1.5ms，阈值 100→50ms 仍留 30 倍余量
   * 抗共享机负载，只拦量级回归。 */
  ok('compileWorld 直道 < 50ms（min-of-5，R4 收紧）', compileMs < 50, compileMs.toFixed(2));

  /* 合成 OSM 大图量级：40 边网格 2400m（真实 OSM 实测见证据包，
   * 门禁内用确定性合成图拦量级回归）。 */
  const edges = [];
  for (let i = 0; i < 20; i++) {
    edges.push({ id: i, name: 'h' + i, type: 'urban', lanes: 2, lane_width: 3.5,
      oneway: false, length: 2400, nodes: [[0, i * 120, 0], [2400, i * 120, 0]] });
    edges.push({ id: 100 + i, name: 'v' + i, type: 'urban', lanes: 2, lane_width: 3.5,
      oneway: false, length: 2400, nodes: [[i * 120, 0, 0], [i * 120, 2400, 0]] });
  }
  const bigRn = { edges };
  const bigMs = minMs(() => compileWorld(bigRn, { seed: 3 }), 3);
  const bigLayout = compileWorld(bigRn, { seed: 3 });
  console.log(`  INFO  compileWorld 合成40边网格 min ${bigMs.toFixed(1)}ms ` +
    `poles=${bigLayout.poles.length} trees=${bigLayout.trees.length} ` +
    `buildings=${bigLayout.buildings.length}`);
  /* R4 收紧：本地 min 约 210ms、共享机 load~100 时约 144-400ms，
   * 2000→1200ms 仍留 3 倍余量。 */
  ok('合成大图编译 < 1200ms（min-of-3，R4 收紧）', bigMs < 1200, bigMs.toFixed(1));
  ok('合成大图 world_hash 16 hex', /^[0-9a-f]{16}$/.test(bigLayout.world_hash));

  /* 大图上限：超上限显式降级不挂死（郑东 42516 路实测 >90s） */
  const hugeEdges = [];
  for (let i = 0; i < 5000; i++) {
    hugeEdges.push({ id: i, name: 'e' + i, type: 'urban', lanes: 2, lane_width: 3.5,
      oneway: false, length: 100, nodes: [[i * 10, 0, 0], [i * 10 + 100, 0, 0]] });
  }
  const hugeMs = minMs(() => compileWorld({ edges: hugeEdges }, { seed: 1 }), 3);
  const hugeLayout = compileWorld({ edges: hugeEdges }, { seed: 1 });
  console.log(`  INFO  compileWorld 5000边降级 min ${hugeMs.toFixed(1)}ms`);
  ok('大图超上限显式降级 + 警告 + 不挂死',
     hugeMs < 500 && hugeLayout.poles.length === 0 &&
     hugeLayout.diagnostics.warnings.some(w => w.includes('超本地编译上限')));

  /* 长边预算（R4）：单边 200km 旧版生成万级条目约 304ms 且
   * 渲染爆炸，现总长度超限显式降级、预扫描早退近零成本。 */
  const longRn = { edges: [{ id: 0, name: 'long', type: 'urban', lanes: 2,
    lane_width: 3.5, oneway: false, length: 200000,
    nodes: [[0, 0, 0], [200000, 0, 0]] }] };
  const longMs = minMs(() => compileWorld(longRn, { seed: 1 }), 3);
  const longLayout = compileWorld(longRn, { seed: 1 });
  console.log(`  INFO  compileWorld 单边200km降级 min ${longMs.toFixed(1)}ms`);
  ok('长边总长度超限降级 + 警告 + 不挂死',
     longMs < 100 && longLayout.poles.length === 0 &&
     longLayout.diagnostics.warnings.some(w => w.includes('总长度超本地编译上限')),
     longMs.toFixed(1));
  /* 节点预算：单边 20 万节点旧版约 1.4s 量级，现降级早退。 */
  const denseNodes = [];
  for (let i = 0; i < 200000; i++) denseNodes.push([i * 0.1, 0, 0]);
  const denseRn = { edges: [{ id: 0, name: 'dense', type: 'urban', lanes: 2,
    lane_width: 3.5, oneway: false, length: 20000, nodes: denseNodes }] };
  const denseMs = minMs(() => compileWorld(denseRn, { seed: 1 }), 3);
  const denseLayout = compileWorld(denseRn, { seed: 1 });
  console.log(`  INFO  compileWorld 单边20万节点降级 min ${denseMs.toFixed(1)}ms`);
  ok('节点超限降级 + 警告 + 不挂死',
     denseMs < 100 && denseLayout.poles.length === 0 &&
     denseLayout.diagnostics.warnings.some(w => w.includes('总节点数超本地编译上限')),
     denseMs.toFixed(1));

  const bigHashMs = minMs(() => { for (let i = 0; i < 50; i++) roadNetworkHash(bigRn); });
  console.log(`  INFO  roadNetworkHash 40边命中 50 次 min ${bigHashMs.toFixed(2)}ms`);
  ok('大图 hash 命中 50 次 < 100ms', bigHashMs < 100, bigHashMs.toFixed(2));
}

console.log(`\n--- 总结: ${pass} pass, ${fail} fail ---`);
process.exit(fail ? 1 : 0);
