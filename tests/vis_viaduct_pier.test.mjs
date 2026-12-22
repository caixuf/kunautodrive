/**
 * vis_viaduct_pier.test.mjs — 高架桥墩消费 bridge 标记 + centerline.z 回归
 *
 * 锁死 2026-08-16 修复（用户报障"道路没高度/分层"）：ConnectorView._buildViaductPier
 * 原读 edge.elevation_profile（本仓库 map.json 从不产出）→ 永远跳过、桥墩死代码。
 * 现改为消费 bridge 标记 + edge.nodes z（osm2kmap 写 6.0*max(1,layer)），高架
 * 每 20m 落墩。本测试锁：
 *   1. bridge:true 且 z>0.5 → 生成桥墩
 *   2. 桥墩从地面立到路面下沿（position.y = h/2，scale.y = h）
 *   3. 非 bridge（普通路 / 隧道）→ 不生成桥墩
 */

import { createConnectorView }
  from '../tools/flowboard/js/vis/view/ConnectorView.js';
import { SCENE } from '../tools/flowboard/js/vis/theme/tokens.js';
import { ok, done } from './test-utils.mjs';

console.log('=== 高架桥墩消费 bridge + centerline.z ===\n');

// 100m 直桥，z=6（高架）
const bridgeEdge = {
  id: 'viaduct', name: 'viaduct', type: 'primary', lanes: 3, lane_width: 3.5,
  bridge: true, oneway: false,
  nodes: [[0, 0, 6], [50, 0, 6], [100, 0, 6]],
};
// 普通地面路（无 bridge）
const groundEdge = {
  id: 'ground', name: 'ground', type: 'urban', lanes: 2, lane_width: 3.5,
  bridge: false, oneway: false,
  nodes: [[0, 50, 0], [100, 50, 0]],
};
// 隧道（z=-4，桥墩只服务于高架）
const tunnelEdge = {
  id: 'tun', name: 'tun', type: 'secondary', lanes: 2, lane_width: 3.5,
  tunnel: true, bridge: false, oneway: true,
  nodes: [[0, 100, -4], [100, 100, -4]],
};

const scene = new THREE.Group();
createConnectorView(scene).build({ edges: [bridgeEdge, groundEdge, tunnelEdge] });

/* 2026-12-21 建模升级后墩系含喇叭口/承台/支座/排水管多个同色
 * InstancedMesh，按 mesh name 精确识别立柱与盖梁（旧几何类型启发式
 * 会把喇叭口算成立柱、承台算成盖梁）。 */
let columns = [];
let caps = [];
const partCounts = {};
scene.traverse((ch) => {
  if (!ch.isInstancedMesh || !ch.name) return;
  partCounts[ch.name] = (partCounts[ch.name] || 0) + ch.count;
  if (ch.name !== 'viaduct-pier' && ch.name !== 'viaduct-pier-cap') return;
  const dummy = new THREE.Object3D();
  for (let i = 0; i < ch.count; i++) {
    ch.getMatrixAt(i, dummy.matrix);
    dummy.matrix.decompose(dummy.position, dummy.quaternion, dummy.scale);
    const item = {
      position: { x: dummy.position.x, y: dummy.position.y, z: dummy.position.z },
      scale: { x: dummy.scale.x, y: dummy.scale.y, z: dummy.scale.z },
    };
    if (ch.name === 'viaduct-pier') columns.push(item);
    else caps.push(item);
  }
});

ok('高架生成桥墩立柱（>0）', columns.length > 0);
/* 2026-12-22 真实比例：30m 标准跨，100m 桥 3 墩（15/45/75） */
ok('桥墩立柱数量符合 30m 标准跨（3 根立柱 @100m）', columns.length === 3);
ok('桥墩盖梁数量符合分布（3 个盖梁 @100m）', caps.length === 3);
ok('墩顶喇叭口/承台/排水管与立柱同数，支座/垫石每盖梁 2 个',
  partCounts['pier-flare'] === 3 && partCounts['pier-footing'] === 3
  && partCounts['pier-drainpipe'] === 3 && partCounts['pier-bearing'] === 6
  && partCounts['pier-pad'] === 6);

let badH = 0;
for (const p of columns) {
  /* z=6, hw=5.25 → deckDepth≈1.71, 梁底 4.29; 柱顶入盖梁底:
     h = 4.29 - 支座栈 0.25 - 盖梁高 1.33 + 嵌固 0.15 ≈ 2.86 */
  if (Math.abs(p.position.y - p.scale.y / 2) > 1e-4
    || Math.abs(p.scale.y - 2.86) > 0.05) badH++;
  /* 柱径真实化: hw=5.25 → Ø≈1.38 (旧锥台上口仅 Ø0.85) */
  if (Math.abs(p.scale.x - 1.38) > 0.05) badH++;
}
ok('桥墩立柱高度/柱径自洽（h≈2.86m, Ø≈1.38m）', badH === 0);

// 桥墩位置应在桥的 ENU x∈[10,90] 范围内（worldToThree x 不变）
const xs = columns.map((p) => p.position.x).sort((a, b) => a - b);
ok('桥墩沿桥分布（首墩 x≈15, 末墩 x≈75）',
  Math.abs(xs[0] - 15) < 1 && Math.abs(xs[xs.length - 1] - 75) < 1);

ok('地面路 / 隧道不生成桥墩（立柱仅 3 根）', columns.length === 3);

const fallbackCapMaxY = caps.reduce((m, c) => Math.max(m, c.position.y + c.scale.y * 0.5), -Infinity);
ok(`回退桥墩盖梁顶面严格 <= 桥面下沿 (${fallbackCapMaxY.toFixed(3)}m <= 5.55m)`,
   caps.length > 0 && fallbackCapMaxY <= 6.0 - 0.45 + 1e-6);

// 权威 worldLayout.piers 指定 z_top 时，盖梁顶压到梁底-支座栈，绝不穿透桥面
const scene2 = new globalThis.THREE.Scene();
createConnectorView(scene2).build(
  { edges: [bridgeEdge, groundEdge, tunnelEdge] },
  { worldLayout: { piers: [{ x: 30, y: 0, z_ground: 0, z_top: 4.5, heading: 0, columns: 1, radius: 0.55, cap_len: 5.0, cap_w: 1.5, cap_h: 0.85 }] } },
);
const dummy2 = new globalThis.THREE.Object3D();
let authCapMaxY = -Infinity;
let authCapCount = 0;
scene2.traverse((ch) => {
  if (ch.isInstancedMesh && ch.name === 'viaduct-pier-cap') {
    for (let i = 0; i < ch.count; i++) {
      ch.getMatrixAt(i, dummy2.matrix);
      dummy2.matrix.decompose(dummy2.position, dummy2.quaternion, dummy2.scale);
      const topY = dummy2.position.y + dummy2.scale.y * 0.5;
      if (topY > authCapMaxY) authCapMaxY = topY;
      authCapCount++;
    }
  }
});
ok(`权威桥墩盖梁顶面严格 <= z_top (count=${authCapCount}, maxY=${authCapMaxY.toFixed(3)}m <= 4.50m)`,
   authCapCount > 0 && authCapMaxY <= 4.5 + 1e-6);

// garage_hall 路型不重复绘制 RoadView 双黄中线
const { createRoadView } = await import('../tools/flowboard/js/vis/view/RoadView.js');
const roadScene = new globalThis.THREE.Scene();
const roadView = createRoadView(roadScene);
roadView.build({
  edges: [
    { id: 'b1_hall', name: 'b1_hall', type: 'garage_hall', lanes: 4, lane_width: 3.5, oneway: false,
      nodes: [[-40, 0, -4.5], [40, 0, -4.5]] },
  ],
});
ok('garage_hall 零 RoadView 重复双黄中线', roadView.getStats().doubleYellowCenterlines === 0);

/* BridgeDims 真实比例锚点（2026-12-22）：主线/匝道两端 + 中间插值 */
const { bridgeDims, pierDims } = await import(
  '../tools/flowboard/js/vis/model/BridgeDims.js');
const mainDims = bridgeDims(10.5);
ok('主线梁高 2.0m', Math.abs(mainDims.deckDepth - 2.0) < 1e-9);
ok('主线悬臂钳 3.5m、底板半宽≈7.95m',
  Math.abs(mainDims.cantilever - 3.5) < 1e-9
  && Math.abs(mainDims.bottomW - 7.95) < 1e-9);
const rampDims = bridgeDims(3.5);
ok('匝道梁高 1.6m、悬臂 1.75m、底板半宽 2.7m',
  Math.abs(rampDims.deckDepth - 1.6) < 1e-9
  && Math.abs(rampDims.cantilever - 1.75) < 1e-9
  && Math.abs(rampDims.bottomW - 2.7) < 1e-9);
ok('主线柱 Ø1.6/盖梁 1.55×2.1，匝道柱 Ø1.3/盖梁 1.25×1.8',
  Math.abs(pierDims(10.5).columnDia - 1.6) < 1e-9
  && Math.abs(pierDims(10.5).capH - 1.55) < 1e-9
  && Math.abs(pierDims(10.5).capW - 2.1) < 1e-9
  && Math.abs(pierDims(3.5).columnDia - 1.3) < 1e-9
  && Math.abs(pierDims(3.5).capH - 1.25) < 1e-9
  && Math.abs(pierDims(3.5).capW - 1.8) < 1e-9);

/* 长主线：北侧中段声屏障 + 桥下中央绿化带各生成一份 */
const mainScene = new globalThis.THREE.Scene();
const mainView = createRoadView(mainScene);
mainView.build({
  edges: [
    { id: 'main', name: 'main', type: 'viaduct_highway', lanes: 6,
      lane_width: 3.5, bridge: true, oneway: false,
      nodes: [[0, 0, 9], [300, 0, 9], [600, 0, 9]] },
  ],
});
const mainStats = mainView.getStats();
ok('主线中段生成声屏障', (mainStats.soundBarrierGeos || 0) >= 1,
  JSON.stringify(mainStats.soundBarrierGeos));
ok('桥下生成中央绿化带', (mainStats.underPlantingGeos || 0) >= 1,
  JSON.stringify(mainStats.underPlantingGeos));

done();
