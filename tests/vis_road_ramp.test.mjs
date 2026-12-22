import { createRoadView } from '../tools/flowboard/js/vis/view/RoadView.js';
import { eq, ok, done } from './test-utils.mjs';

console.log('=== ramp transition layout ===\n');

function build(network) {
  const scene = new THREE.Scene();
  const view = createRoadView(scene);
  view.build(network);
  return view;
}

const mainEdge = {
  id: 'main', type: 'highway', lanes: 4, lane_width: 3.5,
  nodes: [[0, 0, 0], [300, 0, 0]],
};

const bidirectionalView = build({ edges: [mainEdge] });
eq('双向道路绘制连续双黄中心线', bidirectionalView.getStats().doubleYellowCenterlines, 1);

const oneWayView = build({
  edges: [{ ...mainEdge, id: 'oneway-main', oneway: true }],
});
eq('同向道路不绘制黄色对向中心线', oneWayView.getStats().doubleYellowCenterlines, 0);

const mergeView = build({
  edges: [
    mainEdge,
    {
      id: 'entry-ramp', type: 'ramp_curve', lanes: 1, lane_width: 3.2,
      taper_length_m: 80,
      nodes: [[65, -9, 0], [150, 0, 0]],
    },
  ],
});
eq('平行贴合的入口匝道生成一段加速车道', mergeView.getStats().rampTransitions, 1);
{
  const kids = mergeView.getRoadGroup().children;
  const byColor = new Map();
  for (const c of kids) {
    const hex = c.material && c.material.color ? c.material.color.getHexString() : '?';
    byColor.set(hex, (byColor.get(hex) || 0) + 1);
  }
  /* 标线开口后白线按 500m tile 分桶至多 2 个 mesh（frustum
   * culling 分桶是设计行为），其余同色表面仍单 mesh */
  ok('同色表面合批（白线 tile 分桶 ≤2，其余单 mesh）',
    [...byColor.entries()].every(([hex, n]) => n <= (hex === 'cccccc' ? 2 : 1)));
  ok('匝道路面、渐变并道线与导流线保持合批渲染',
    kids.length <= 6);
}

const divergeView = build({
  edges: [
    mainEdge,
    {
      id: 'exit-ramp', type: 'ramp_curve', lanes: 1, lane_width: 3.2,
      taper_length_m: 80,
      nodes: [[150, 0, 0], [235, -9, 0]],
    },
  ],
});
eq('平行分出的出口匝道生成一段减速车道', divergeView.getStats().rampTransitions, 1);

const turnView = build({
  edges: [
    mainEdge,
    {
      id: 'turn-link', type: 'ramp_curve', lanes: 1, lane_width: 3.2,
      nodes: [[300, 0, 0], [320, -18, 0], [320, -60, 0]],
    },
  ],
});
eq('仅在主路端点相接的普通转弯不误绘加速车道',
  turnView.getStats().rampTransitions, 0);

const endpointAlignedView = build({
  edges: [
    {
      id: 'viaduct-8l', type: 'viaduct_highway', lanes: 8, lane_width: 3.5, oneway: false,
      nodes: [[1620, 250, 9], [1820, 250, 9], [2020, 250, 9]],
    },
    {
      id: 'entry-ramp', type: 'ramp_curve', lanes: 2, lane_width: 3.5, oneway: false, accel_length_m: 150,
      nodes: [[1500, 210, 5], [1560, 232, 8], [1620, 237.75, 9]],
    },
  ],
});
eq('主路端点对齐外侧车道的匝道不在桥体外侧悬挑导流框',
  endpointAlignedView.getStats().rampTransitions, 0);

done();
