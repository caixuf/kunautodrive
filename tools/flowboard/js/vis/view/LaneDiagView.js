/**
 * LaneDiagView.js — 车道可观测性叠加层（纯诊断，不参与任何控制）
 *
 * 目的：把"车道几何到底以谁为准"摊在同一屏，让"是不是感知出问题"肉眼可判。
 * 四组数据严格区分来源、颜色/线型互不相同：
 *
 *   ① 规划参考线     store.planningDebug.ref_x/ref_y      青·实线
 *                    —— 规划正在跟踪的 Frenet 参考线，即目标车道中心
 *   ② 车道格网       roadNetwork.lane_data 的 lanes[].centerline（有则用）
 *                    否则按 planning_debug.lane_width × n_lanes 从道路中心线推算
 *                    灰·虚线 —— "系统认为的车道在哪"
 *   ③ 权威车道定位   store.laneMatch（esmini Frenet 解算的 x/y）  绿·法向刻度
 *   ④ 感知车道线     store.perceivedLanes.boundaries[].pts（沙箱合成，synthetic）
 *                    橙·虚线 —— "感知实际输出了什么"
 *
 * 判读：② 与 ① 重合而自车不在其上 ⇒ 规划横向没收敛；④ 为空 ⇒ 感知支路没数据；
 * ①② 本身错位 ⇒ 标线来源与规划参考不同源。结论由 HUD 输出（app.js），
 * 本层只负责把四组几何画出来。
 *
 * 契约：颜色只从 theme/tokens.js 出；坐标只走 math/Coord.js；不读 DOM/window。
 * 数据缺失时本层留空——"缺失"本身就是证据，由 HUD 显式呈现。
 */

import {
  worldToThree, tangentToNormal, offsetAlongNormal, forwardENU,
} from '../math/Coord.js';
import { LANE_DIAG } from '../theme/tokens.js';
import {
  presentationOf, finiteOr, finiteOrNull, desaturateRgb, hexToRgb01,
  boundedSample, boundedIndices, frameBindingOf,
} from './PerceptionState.js';

const LINE_LIFT = 0.19;   // 高于路面(0.10m)与全部标线(<=0.17m)，避免诊断线被道路遮挡
const MAX_LINES  = 16;    // 单类最多画多少条（防止异常数据把场景刷爆）
const MAX_POINTS_PER_LINE = 512; // 单线点数上限（超量等距抽样）
const DASH_SIZE  = 1.4;
const DASH_GAP   = 1.0;
const MAX_SCAN_KEYS = 512;       // lane_data 键扫描上限（R5：旧 32 键前全无效时漏掉后面有效线；512 仍有界，空键廉价跳过）
const MAX_SCAN_LANES = 64;       // 单键 lanes 扫描上限
const MAX_SCAN_BOUNDARIES = 64;  // 感知边界扫描上限（画出仍 <= MAX_LINES）
const MAX_SCAN_REF_POINTS = 512;  // 规划参考线画出点上限（与单线一致）
const MAX_AGGREGATE_SCAN = 32768; // 聚合扫描预算（R6）：单项上限相乘
// 512键×64车道×512点=16.7M 点检/帧，对抗输入（全无效线永不
// 填满 16 条）能把 collect 拖成帧卡顿。预算按 键1+候选线
// (1+抽样点数) 聚合扣减（参考线/格网/边界共用一本账），
// 真实数据（数键×数线×百点）远低于预算；廉价无效键（空/
// 非数组）只扣 1，511 个无效键后有效线仍采得到。
// 签名口径（R3/R5）：只哈希实际画出的线（每类 ≤16 条）的全部
// 画出点，键/车道/边界迭代全部有界截断——200k 键的 lane_data
// 不许把每帧签名拖成 O(n) 全量枚举。未画出（未采样/超限）点
// 的变化不触发重建，因为画面本就不变。哈希是概率判等（双
// 32 位累加器，碰撞概率极低但非数学必然，措辞不夸大）。

export function createLaneDiagView(scene) {
  const group = new THREE.Group();
  group.name = 'laneDiag';
  group.userData.vc4 = { lineCount: 0, latticeKind: 'none',
    boundaryCount: 0, hasRef: false, rebuilds: 0 };
  scene.add(group);

  let visible = false;      // 默认关闭：诊断叠加层不参与常规观感，由 app.js 打开
  let signature = '';
  let _missingFrameTick = 0; // frame_id 缺失时逐帧变签名，强制重建
  const pool = [];
  group.visible = false;

  /** 释放位置 i 之后的线（几何 + 材质一起回收） */
  function _releaseFrom(i) {
    while (pool.length > i) {
      const line = pool.pop();
      group.remove(line);
      if (line.geometry) line.geometry.dispose();
      if (line.material) line.material.dispose();
    }
  }

  function _addLine(points3, color, dashed, opacity, pres) {
    if (!Array.isArray(points3) || points3.length < 2) return false;
    // 新鲜度一致降级：去饱和 + 降透明度（诊断线也是最后已知数据）。
    const [r, g, b] = desaturateRgb(hexToRgb01(color), pres.saturation);
    const tinted = (Math.round(r * 255) << 16)
      | (Math.round(g * 255) << 8) | Math.round(b * 255);
    color = tinted;
    opacity = opacity * pres.opacity;
    const arr = new Float32Array(points3.length * 3);
    for (let i = 0; i < points3.length; i++) {
      arr[i * 3]     = points3[i][0];
      arr[i * 3 + 1] = points3[i][1];
      arr[i * 3 + 2] = points3[i][2];
    }
    const geometry = new THREE.BufferGeometry();
    geometry.setAttribute('position', new THREE.BufferAttribute(arr, 3));
    const material = dashed
      ? new THREE.LineDashedMaterial({
          color, dashSize: DASH_SIZE, gapSize: DASH_GAP,
          transparent: true, opacity, depthWrite: false,
        })
      : new THREE.LineBasicMaterial({ color, transparent: true, opacity, depthWrite: false });
    const line = new THREE.Line(geometry, material);
    if (dashed) line.computeLineDistances();
    line.renderOrder = 26;
    line.frustumCulled = false;
    group.add(line);
    pool.push(line);
    return true;
  }

  /** ENU 折线 [[x,y],...] → THREE 世界点 [[x, lift, z],...]（唯一坐标入口） */
  function _enuToThree(nodes) {
    const out = [];
    // 入口有界抽样；坐标只认 number 有限数，null/''/true/数字串
    // 一律丢弃，绝不强转落原点画出假车道线。
    for (const p of boundedSample(nodes, MAX_POINTS_PER_LINE)) {
      if (!Array.isArray(p) || p.length < 2) continue;
      const x = finiteOrNull(p[0]);
      const y = finiteOrNull(p[1]);
      if (x === null || y === null) continue;
      const t = worldToThree(x, y, 0);
      out.push([t[0], LINE_LIFT, t[2]]);
    }
    return out;
  }

  /** 把 THREE 折线沿法向平移 offset（m） */
  function _offsetPolyline(points3, offset) {
    if (points3.length < 2) return [];
    const out = [];
    for (let i = 0; i < points3.length; i++) {
      const a = points3[Math.max(0, i - 1)];
      const b = points3[Math.min(points3.length - 1, i + 1)];
      const normal = tangentToNormal(b[0] - a[0], b[2] - a[2]);
      const q = offsetAlongNormal(points3[i][0], points3[i][2], normal[0], normal[1], offset);
      out.push([q[0], LINE_LIFT, q[2]]);
    }
    return out;
  }

  /** 画出节点集：入口有界平滑抽样到单线点上限，签名与绘制共用。 */
  function _drawnNodes(nodes) {
    return Array.isArray(nodes) ? boundedSample(nodes, MAX_POINTS_PER_LINE) : [];
  }

  /** 有效点满 2 早退（R6）：采集只需判线可画（>=2 有效点），
   * 旧 _validPointCount 全扫 512 点计数纯浪费；对抗线
   * （1 有效+511 无效）仍全扫，但聚合预算封顶总账。 */
  function _hasTwoValidPoints(nodes) {
    let n = 0;
    for (const pt of nodes) {
      if (Array.isArray(pt) && finiteOrNull(pt[0]) !== null
          && finiteOrNull(pt[1]) !== null) {
        n++;
        if (n >= 2) return true;
      }
    }
    return false;
  }

  /** 聚合预算扣减：够扣返回 true 并扣减；不足标记 truncated
   * 返回 false（R7 队头阻塞修复：调用方拒贵候选后继续试
   * 后面廉价候选，不再 break 整面停采；预算封顶与截断
   * 明示口径不变）。 */
  function _spendScan(budget, cost) {
    if (!budget) return true;
    if (budget.used + cost > MAX_AGGREGATE_SCAN) {
      budget.truncated = true;
      return false;
    }
    budget.used += cost;
    return true;
  }

  /** 候选线成本预估（不采样先算账）：1 + 抽样点数上限。
   * 拒贵时不先 boundedSample 白烧 O(cap) 再丢弃。 */
  function _candidateCost(nodes) {
    return 1 + (Array.isArray(nodes)
      ? Math.min(nodes.length, MAX_POINTS_PER_LINE) : 0);
  }

  /** 分区标记混入（R4）：签名各分区（参考线/格网/中心线/边界）
   * 与每条线之间混入不可与坐标值混淆的标记+计数——旧单累加器
   * 下一条线从格网挪到边界（颜色/线型不同）哈希不变、不重建。 */
  function _mixTag(h, tag, count) {
    h = (Math.imul(h, 131) + tag) | 0;
    h = (Math.imul(h, 131) + (count | 0)) | 0;
    h = (Math.imul(h, 131) ^ 1540483477) | 0; // 哈希混入常数（非颜色）
    return h;
  }

  /** 全点哈希：画出节点的每一点都混入（量化 1mm）；无效点先混
   * 标记再混哨兵，不与真实坐标 7.919/104.729 撞值。 */
  function _hashNodes(nodes, h) {
    h = _mixTag(h, 977, nodes.length);
    for (const pt of nodes) {
      const x = Array.isArray(pt) ? finiteOrNull(pt[0]) : null;
      const y = Array.isArray(pt) ? finiteOrNull(pt[1]) : null;
      h = _mixTag(h, x === null ? 7919 : 17, 0);
      h = (Math.imul(h, 31) + (x === null ? 0 : Math.round(x * 1000))) | 0;
      h = _mixTag(h, y === null ? 104729 : 23, 0);
      h = (Math.imul(h, 31) + (y === null ? 0 : Math.round(y * 1000))) | 0;
    }
    return h;
  }

  /**
   * 采集实际要画的格网线（签名与绘制同源，R3）：
   * lane_data 键迭代有界（for-in 早停，200k 键不全量枚举）、
   * 每键车道扫描有界、只收前 MAX_LINES 条有效线；无有效线时
   * 回退道路中心线推算。返回 {kind, lines, centerNodes, nLanes, laneW}。
   */
  function _collectLattice(roadNetwork, planningDebug, budget) {
    const laneData = roadNetwork && roadNetwork.lane_data;
    const lines = [];
    if (laneData && typeof laneData === 'object') {
      // 继承键有界枚举（R4）：for-in 会枚举原型链可枚举键，
      // 旧实现只对自有键计数，原型上挂 200k 继承键时整表
      // 枚举无界。每枚举一键（自有/继承）都计数、到限即停，
      // 总枚举量恒 <= MAX_SCAN_KEYS。
      let keysSeen = 0;
      for (const key in laneData) {
        if (keysSeen >= MAX_SCAN_KEYS || lines.length >= MAX_LINES) break;
        keysSeen++;
        // 键成本 1 都付不起时预算已耗尽，后面无廉价候选可试。
        if (!_spendScan(budget, 1)) break;
        if (!Object.prototype.hasOwnProperty.call(laneData, key)) continue;
        const lanes = laneData[key];
        if (!Array.isArray(lanes)) continue;
        const scan = Math.min(lanes.length, MAX_SCAN_LANES);
        for (let li = 0; li < scan && lines.length < MAX_LINES; li++) {
          const raw = lanes[li] && lanes[li].centerline;
          // 拒贵继续试廉价（R7）：旧 break 让预算剩 383 时
          // 下一候选成本 514 被拒、后面廉价有效线全采不到。
          if (!_spendScan(budget, _candidateCost(raw))) continue;
          const nodes = _drawnNodes(raw);
          if (_hasTwoValidPoints(nodes)) lines.push(nodes);
        }
      }
    }
    if (lines.length > 0) return { kind: 'lane_data', lines };

    const edges = (roadNetwork && Array.isArray(roadNetwork.edges))
      ? roadNetwork.edges : [];
    const edge0 = edges[0] || {};
    if (!_spendScan(budget, _candidateCost(edge0.nodes))) {
      return { kind: 'none', lines: [] };
    }
    const centerNodes = _drawnNodes(edge0.nodes);
    if (!_hasTwoValidPoints(centerNodes)) {
      return { kind: 'none', lines: [] };
    }
    const nLanesRaw = finiteOrNull(planningDebug && planningDebug.n_lanes)
      ?? finiteOrNull(edge0.lanes) ?? 2;
    const nLanes = Math.max(1, Math.min(MAX_LINES, Math.round(nLanesRaw)));
    const laneWRaw = finiteOrNull(planningDebug && planningDebug.lane_width)
      ?? finiteOrNull(edge0.lane_width) ?? 3.5;
    const laneW = Math.max(1, Math.min(8, laneWRaw));
    return { kind: 'fallback', lines: [], centerNodes, nLanes, laneW,
             edgeLanes: finiteOr(edge0.lanes, 'na'),
             edgeLaneW: finiteOr(edge0.lane_width, 'na') };
  }

  /** 采集实际要画的感知边界（扫描有界、只收前 MAX_LINES 条有效线）。 */
  function _collectBoundaries(perceived, budget) {
    const raw = perceived && Array.isArray(perceived.boundaries)
      ? perceived.boundaries : [];
    const scan = Math.min(raw.length, MAX_SCAN_BOUNDARIES);
    const lines = [];
    for (let i = 0; i < scan && lines.length < MAX_LINES; i++) {
      const rawPts = raw[i] && raw[i].pts;
      if (!_spendScan(budget, _candidateCost(rawPts))) continue;
      const nodes = _drawnNodes(rawPts);
      if (_hasTwoValidPoints(nodes)) lines.push(nodes);
    }
    return lines;
  }

  /** 采集实际要画的规划参考线节点（配对数组有界抽样）。 */
  function _collectRef(planningDebug, budget) {
    if (!planningDebug || !Array.isArray(planningDebug.ref_x)
        || !Array.isArray(planningDebug.ref_y)) return null;
    const n = Math.min(planningDebug.ref_x.length, planningDebug.ref_y.length);
    if (n < 2) return null;
    const nodes = boundedIndices(n, MAX_SCAN_REF_POINTS)
      .map((i) => [planningDebug.ref_x[i], planningDebug.ref_y[i]]);
    if (!_spendScan(budget, 1 + nodes.length)) return null;
    return nodes;
  }

  function _rebuild(store, pres, collected) {
    _releaseFrom(0);
    const planningDebug = store.planningDebug || null;
    const laneMatch     = store.laneMatch || null;

    /* ① 规划参考线 */
    if (collected.refNodes) {
      _addLine(_enuToThree(collected.refNodes), LANE_DIAG.plannerRef, false, 0.95, pres);
    }

    /* ② 车道格网 */
    const lattice = collected.lattice;
    if (lattice.kind === 'lane_data') {
      for (const nodes of lattice.lines) {
        _addLine(_enuToThree(nodes), LANE_DIAG.lattice, true, 0.55, pres);
      }
    } else if (lattice.kind === 'fallback') {
      const center3 = _enuToThree(lattice.centerNodes);
      for (let i = 0; i < lattice.nLanes; i++) {
        const off = (i - (lattice.nLanes - 1) / 2) * lattice.laneW;
        _addLine(_offsetPolyline(center3, off), LANE_DIAG.lattice, true, 0.45, pres);
      }
    }

    /* ③ 权威车道定位：在 esmini 解算出的自车位置画一段横跨本车道的法向刻度，
     * 刻度长度取一个车道宽 —— 一眼看出车压在车道内还是骑在线上。 */
    const lx = finiteOrNull(laneMatch && laneMatch.x);
    const ly = finiteOrNull(laneMatch && laneMatch.y);
    if (lx !== null && ly !== null) {
      const laneWRaw = finiteOrNull(planningDebug && planningDebug.lane_width) ?? 3.5;
      const half = Math.max(1, Math.min(8, laneWRaw)) / 2;
      // 刻度垂直于自车航向（旧实现恒沿南北向，东西向道路上读数全错）；
      // 无航向时画十字，不假装知道方向。
      const heading = finiteOrNull(store.ego && store.ego.heading);
      if (heading !== null) {
        const [fx, fy] = forwardENU(heading);
        _addLine(_enuToThree([
          [lx - fy * half, ly + fx * half],
          [lx + fy * half, ly - fx * half],
        ]), LANE_DIAG.laneMatch, false, 0.95, pres);
      } else {
        _addLine(_enuToThree([[lx, ly - half], [lx, ly + half]]),
                 LANE_DIAG.laneMatch, false, 0.95, pres);
        _addLine(_enuToThree([[lx - half, ly], [lx + half, ly]]),
                 LANE_DIAG.laneMatch, false, 0.95, pres);
      }
    }

    /* ④ 感知车道线 */
    for (const nodes of collected.boundaries) {
      _addLine(_enuToThree(nodes), LANE_DIAG.detected, true, 0.85, pres);
    }
    group.userData.vc4 = {
      lineCount: pool.length,
      latticeKind: lattice.kind,
      boundaryCount: collected.boundaries.length,
      hasRef: !!collected.refNodes,
      rebuilds: (group.userData.vc4 ? group.userData.vc4.rebuilds : 0) + 1,
      scanUsed: collected.scanUsed, scanBudget: MAX_AGGREGATE_SCAN,
      scanTruncated: collected.scanTruncated, visible: true,
      ...frameBindingOf(store, pres),
    };
  }

  /** 数据签名（R3 有界全覆盖，R5 双哈希）：采集与绘制同源，
   * 只哈希实际画出的线（每类 ≤16 条）全部画出点；键迭代
   * for-in 早停有界，200k 键不全量枚举。画出几何变化时签名
   * 以极高概率变化（双累加器碰撞可忽略，非必然保证）；未画
   * 出点变化不重建（画面不变）。perceivedLanes 存在但
   * frame_id 缺失时不信任缓存，逐帧强制重建。 */
  function _hashNodes2(nodes, h) {
    h = _mixTag(h, 31337, nodes.length);
    for (const pt of nodes) {
      const x = Array.isArray(pt) ? finiteOrNull(pt[0]) : null;
      const y = Array.isArray(pt) ? finiteOrNull(pt[1]) : null;
      h = (Math.imul(h, 65599) + (x === null ? 7919 : Math.round(x * 1000))) | 0;
      h = (Math.imul(h, 65599) ^ (y === null ? 104729 : Math.round(y * 1000))) | 0;
    }
    return h;
  }

  function _signature(store, pres, collected) {
    const pd = store.planningDebug || {};
    const lm = store.laneMatch || {};
    const pl = store.perceivedLanes || null;
    let h = 17;
    // 分区标记（R4）：每区先混标记+线数、每线再混序号标记，
    // 线在分区间移动/分区内重排都必变签名触发重建。
    h = _mixTag(h, 101, collected.refNodes ? 1 : 0);
    if (collected.refNodes) h = _hashNodes(collected.refNodes, h);
    const lattice = collected.lattice;
    h = _mixTag(h, 202, lattice.lines.length);
    lattice.lines.forEach((nodes, i) => {
      h = _mixTag(h, 500 + i, nodes.length);
      h = _hashNodes(nodes, h);
    });
    h = _mixTag(h, 303, lattice.centerNodes ? 1 : 0);
    if (lattice.centerNodes) h = _hashNodes(lattice.centerNodes, h);
    h = _mixTag(h, 404, collected.boundaries.length);
    collected.boundaries.forEach((nodes, i) => {
      h = _mixTag(h, 700 + i, nodes.length);
      h = _hashNodes(nodes, h);
    });
    const heading = finiteOrNull(store.ego && store.ego.heading);
    const frameId = pl ? pl.frame_id : null;
    const frameMissing = !!pl
      && (frameId === null || frameId === undefined || frameId === '');
    // 字符串字段类型+长度前缀编码（R4）：lane_id/frame_id/
    // roadHash 含 '|' 时旧 join 分区可被伪造碰撞。
    const enc = (v) => (v === null || v === undefined)
      ? 'null' : `${typeof v}:${String(v).length}:${String(v)}`;
    let h2 = 424243;
    if (collected.refNodes) h2 = _hashNodes2(collected.refNodes, h2);
    lattice.lines.forEach((nodes) => { h2 = _hashNodes2(nodes, h2); });
    if (lattice.centerNodes) h2 = _hashNodes2(lattice.centerNodes, h2);
    collected.boundaries.forEach((nodes) => { h2 = _hashNodes2(nodes, h2); });
    return [
      pres.state, h, h2, lattice.kind,
      lattice.nLanes ?? 'na', lattice.laneW ?? 'na',
      lattice.edgeLanes ?? 'na', lattice.edgeLaneW ?? 'na',
      finiteOr(pd.target_lane_offset, 'na'), finiteOr(pd.ego_d, 'na'),
      finiteOr(pd.lane_width, 'na'), finiteOr(pd.n_lanes, 'na'),
      heading === null ? 'na' : heading.toFixed(3),
      enc(lm.lane_id), finiteOr(lm.offset, 'na'),
      finiteOr(lm.x, 'na'), finiteOr(lm.y, 'na'),
      frameMissing ? `noframe:${++_missingFrameTick}` : enc(frameId),
      enc(store.roadHash),
      collected.scanTruncated ? 'scan-truncated' : 'scan-full',
    ].join('|');
  }

  function _collect(store) {
    // 聚合预算一本账（R6）：参考线/格网/边界共用，任一面
    // 对抗输入吃满预算后其余面停采并标记 truncated，探针
    // scanUsed/scanTruncated 可对账，不静默截断冒充全采。
    const budget = { used: 0, truncated: false };
    const collected = {
      refNodes: _collectRef(store.planningDebug || null, budget),
      lattice: _collectLattice(store.roadNetwork || null,
        store.planningDebug || null, budget),
      boundaries: _collectBoundaries(store.perceivedLanes || null, budget),
      scanUsed: budget.used,
      scanTruncated: budget.truncated,
    };
    return collected;
  }

  /** 探针计数置空（R7 P2）：不可见/null store 时几何已清
   * 或未画，scanUsed/lineCount 不许停在旧值冒充当前采集；
   * visible 明示当前是否呈现，rebuilds 历史计数保留。 */
  function _resetProbe(store) {
    group.userData.vc4 = {
      lineCount: 0, latticeKind: 'none', boundaryCount: 0,
      hasRef: false,
      rebuilds: (group.userData.vc4
        ? group.userData.vc4.rebuilds : 0) || 0,
      scanUsed: null, scanBudget: MAX_AGGREGATE_SCAN,
      scanTruncated: null, visible,
      ...(store ? frameBindingOf(store, presentationOf(store))
        : { freshness: 'unknown', frameId: null }),
    };
  }

  function update(store) {
    if (!visible) {
      // 帧绑定探针每 tick 刷新（R5）+ 计数置空（R7）。
      _resetProbe(store || null);
      return;
    }
    if (!store) {
      // 空 store 清残留诊断线，不留上一帧几何假活；探针
      // 计数同步置空，不停旧 scanUsed/lineCount。
      _releaseFrom(0);
      signature = '';
      _resetProbe(null);
      return;
    }
    const pres = presentationOf(store);
    const collected = _collect(store);
    const sig = _signature(store, pres, collected);
    if (sig === signature) {
      group.userData.vc4 = { ...group.userData.vc4,
        scanUsed: collected.scanUsed, scanBudget: MAX_AGGREGATE_SCAN,
        scanTruncated: collected.scanTruncated, visible: true,
        ...frameBindingOf(store, pres) };
      return;
    }
    signature = sig;
    _rebuild(store, pres, collected);
  }

  function setVisible(on) {
    visible = !!on;
    group.visible = visible;
    if (visible) signature = '';   // 重新打开时强制重建一次，避免显示过期几何
    else _resetProbe(null);        // 关闭即置空计数，不等下一 tick
  }

  function isVisible() { return visible; }

  function clear() {
    _releaseFrom(0);
    signature = '';
    _resetProbe(null);
  }

  function dispose() {
    clear();
    if (group.parent) group.parent.remove(group);
  }

  return { update, clear, dispose, setVisible, isVisible };
}
