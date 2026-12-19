/**
 * BarrierView.js — 护栏（普通道路场景）
 *
 * Step 4 重构：新增模块。Phase 3 View 清单 9 个中补的第 9 个。
 *
 * 仿真侧 scene_pub.cpp 只发道路几何，不发护栏数据 —— 必须 3D 层
 * 从 roadNetwork.edges 自动布局。
 *
 * 设计：
 *   - 4 个 InstancedMesh：立柱 + 上下横梁 + 反光轮廓标
 *   - POST_SPACING = 2m，道路两侧对称放置
 *   - offset = halfWidth + 0.5m（紧贴路肩）
 *   - 跳过 type='viaduct_highway'（高架护栏由 ViaductView 内置）
 *
 * 坐标约定：
 *   edge.nodes 经 sampleEdgeNodes 采样后输出 [x, y_up, z_north, ...]
 *   （ENU→THREE 交换由 sampleEdgeNodes 内部完成，详见 Curve.js）
 *   所以这里直接用 p.x / p.z，不要再调 worldToThree。
 */

import { getStdMaterial, disposeOwned } from '../core/AssetFactory.js';
import { EDGE_TYPE, isGarageOrRampEdge } from '../core/Constants.js';
import { directionToRotationY, worldToThree, headingToRotationY, forwardENU } from '../math/Coord.js';
import { computeEdgeAxis } from '../model/RoadAxis.js';
import { getTopology } from '../model/TopologyModel.js';

/* 波形梁护栏观感（2026-08-14 升级）：旧版 0.18m 双板间距 0.45m（0.75/0.30），
 * 远看像两条互不相干的漂浮白条；立柱 0.08m 细得不可见。按真实 W 板收敛：
 * 板顶 ~0.71m，双板 0.66/0.46 收紧模拟 W 阴影缝，立柱 2m 间距读作连续护栏。 */
const POST_SPACING   = 2.0;  // 立柱间距（米）
const POST_OFFSET    = 0.5;  // 护栏距路缘外距离（米）
const POST_H         = 0.75; // 立柱高度
const POST_W         = 0.13; // 立柱截面（沿道路）
const BEAM_THICKNESS = 0.05; // 横梁厚度
const BEAM_W         = 0.13; // 横梁高度（单波）
const BEAM_UPPER_Y   = 0.66; // 上波中心高度
const BEAM_LOWER_Y   = 0.46; // 下波中心高度
const SEGMENT_LEN    = 2.0;  // 横梁分段长度（与立柱间距对齐）

const COLOR_POST = 0x8a9095;   // 镀锌钢立柱（略暗）
const COLOR_BEAM = 0x9aa0a4;   // 镀锌钢波形板（metalness 0.85 金属光泽）

export function createBarrierView(scene) {
  let group = new THREE.Group();
  scene.add(group);

  let postMesh, upperBeamMesh, lowerBeamMesh, reflectorMesh;

  function clear() {
    // 自有 reflector 材质/几何释放；共享 post/beam 材质跳过
    disposeOwned(group);
    while (group.children.length) group.remove(group.children[0]);
    postMesh = upperBeamMesh = lowerBeamMesh = reflectorMesh = null;
  }

  function build(roadNetwork, worldLayout = null) {
    clear();
    // R3：空 posts 不算权威布局——WorldCompiler 对非高架场景恒返回
    // barriers:{posts:[],spans:[]}，旧判定把 highway 自动护栏整段吞掉
    // （multi_light 近景无护栏，机位无辜、几何逻辑 bug）。
    /* spans/posts 契约（R4，R5 权威判定后置过滤）：WorldCompiler 两者
     * 同源生成（span 由相邻 post 派生），但任一侧单独非空也算权威
     * 布局，缺失侧本地派生：posts-only 按相邻桩距补横梁，spans-only
     * 按 span 端点补桩。两侧皆空才回退 highway 自动布局（R3 空布局
     * 吞护栏修复不回退）。
     * R5：先过滤非法条目再判权威——旧判定在过滤前，全非法 posts/
     * spans 也算权威，highway 自动护栏被整段吞掉且无任何几何生成
     * （V-C5 窄回退）。过滤口径：x/y/z/heading 有限（缺省 z/heading
     * 按 0），span 另须 len 有限且 0<len≤50m（超大 len 是数据损坏，
     * 一根 4000m 横梁拉满全场比缺护栏更糟）。过滤后任一侧非空才
     * 权威，两侧皆空回退自动布局。
     * R6 严格类型：只认 typeof number 且有限——空串/数字串/布尔/
     * 数组/对象一律拒绝（旧 Number(v) 把 ''→0、true→1、[]→0、
     * '12'→12，全空串权威数据在原点生成假护栏且吞自动布局）。
     * 坐标另加量级界：|x|,|y|≤20000m（地面尺度）、|z|≤1000m、
     * |heading|≤4π，超界视为数据损坏。缺省 z/heading（undefined/
     * null）仍按 0。 */
    const _fin = (v, dflt, maxAbs) => {
      if (v === undefined || v === null) return dflt === undefined ? null : dflt;
      if (typeof v !== 'number' || !Number.isFinite(v)) return null;
      if (maxAbs !== undefined && Math.abs(v) > maxAbs) return null;
      return v;
    };
    const _validPost = (p) => !!p && typeof p === 'object' && !Array.isArray(p)
      && _fin(p.x, undefined, 20000) !== null && _fin(p.y, undefined, 20000) !== null
      && _fin(p.z, 0, 1000) !== null && _fin(p.heading, 0, Math.PI * 4) !== null;
    const _validSpan = (s) => {
      if (!_validPost(s)) return false;
      const len = _fin(s.len, undefined, 50);
      return len !== null && len > 0;
    };
    const authPosts = ((worldLayout && worldLayout.barriers
      && Array.isArray(worldLayout.barriers.posts)) ? worldLayout.barriers.posts : [])
      .filter(_validPost);
    const authSpans = ((worldLayout && worldLayout.barriers
      && Array.isArray(worldLayout.barriers.spans)) ? worldLayout.barriers.spans : [])
      .filter(_validSpan);
    const hasAuthBarriers = authPosts.length > 0 || authSpans.length > 0;
    if (!hasAuthBarriers && (!roadNetwork || !roadNetwork.edges || roadNetwork.edges.length === 0)) return;

    const posts = [];
    const upperBeamSegs = [];
    const lowerBeamSegs = [];
    if (hasAuthBarriers) {
      for (const p of authPosts) { // 已过滤：x/y/z/heading 皆有限
        const [tx, ty, tz] = worldToThree(p.x, p.y, p.z || 0);
        posts.push({ x: tx, y: ty + POST_H / 2, z: tz, rotY: headingToRotationY(p.heading || 0) });
      }
      for (const s of authSpans) { // 已过滤：坐标/heading 有限、len∈(0,50]
        const len = s.len; // R6 已过滤：number 且 0<len≤50
        const [sx, sy, sz] = worldToThree(s.x, s.y, s.z || 0);
        const rotY = headingToRotationY(s.heading || 0);
        upperBeamSegs.push({ x: sx, z: sz, len, rotY, py: sy });
        lowerBeamSegs.push({ x: sx, z: sz, len, rotY, py: sy });
      }
      if (posts.length > 0 && upperBeamSegs.length === 0) {
        /* posts-only：相邻桩（同侧链，桩距 0.4..6m）补横梁段。
         * 桩序假设：posts 按同一条护栏链的走向顺序排列（WorldCompiler
         * 同源生成即如此）；乱序/双侧交错输入会把横梁连到对侧桩上，
         * 桩距 >6m 的跨侧连线被 0.4..6m 窗口挡掉大半，但窄路双侧
         * 交错仍可能误连——上游契约保证顺序，此处不做链重建。 */
        for (let i = 1; i < posts.length; i++) {
          const a = posts[i - 1], b = posts[i];
          const len = Math.hypot(b.x - a.x, b.z - a.z);
          if (len < 0.4 || len > 6) continue;
          const seg = {
            x: (a.x + b.x) / 2, z: (a.z + b.z) / 2, len,
            rotY: directionToRotationY(b.x - a.x, b.z - a.z),
            py: (a.y + b.y) / 2 - POST_H / 2,
          };
          upperBeamSegs.push(seg);
          lowerBeamSegs.push({ ...seg });
        }
      }
      if (posts.length === 0 && upperBeamSegs.length > 0) {
        // spans-only：每 span 两端补桩，相邻 span 共享端点去重
        const seen = new Set();
        for (const s of authSpans) { // 已过滤，同上
          const len = s.len; // R6 已过滤：number 且 0<len≤50
          const [fx, fy] = forwardENU(s.heading || 0);
          for (const sign of [-1, 1]) {
            const ex = s.x + fx * sign * len / 2;
            const ey = s.y + fy * sign * len / 2;
            const key = ex.toFixed(2) + ',' + ey.toFixed(2);
            if (seen.has(key)) continue;
            seen.add(key);
            const [tx, ty, tz] = worldToThree(ex, ey, s.z || 0);
            posts.push({ x: tx, y: ty + POST_H / 2, z: tz, rotY: headingToRotationY(s.heading || 0) });
          }
        }
      }
    } else {
    /* P0（2026-08-14）：拓扑单一事实源。旧版护栏从 edge 首通铺到尾、毫无路口
     * 感知——路口/弯道接缝处多条 edge 的护栏互相穿插成圈（用户报障"栏杆在弯道
     * 地方交叉圆圈"）。现在 spine 点落在路口圆内即断链，护栏在路口边界终止。 */
    const topo = getTopology(roadNetwork);

    for (const edge of roadNetwork.edges) {
      if (edge.type === EDGE_TYPE.VIADUCT_HIGHWAY || edge.name === EDGE_TYPE.VIADUCT_HIGHWAY || isGarageOrRampEdge(edge)) continue;
      /* 只有高速（highway）才需要金属护栏。城市道路（urban）有路缘石 +
       * 人行道隔离，加金属护栏既不符合真实城市（路口护栏会四向交叉重叠），
       * 也让十字路口视觉一团糟。 */
      if (edge.type !== EDGE_TYPE.HIGHWAY && String(edge.name || '').toLowerCase().indexOf('highway') === -1) continue;

      /* 共享路轴（单一事实源）：road.centerline 是最左车道左缘，须由 computeEdgeAxis
       * 推导 TRUE 中心 spine + 车道组半宽。护栏相对 TRUE 中心偏移，才不会压路 /
       * 与 RoadView 错位。lane_data 缺失时 fromLanes=false、居中回退（零回归）。 */
      const axis = computeEdgeAxis(edge, roadNetwork.lane_data);
      if (!axis.ok || axis.spine.length < 2) continue;
      const spine = axis.spine;
      for (let i = 0; i < spine.length; i++) spine[i].cum = axis.cum[i];
      const halfWidth = axis.halfWidth;

      const totalLen = axis.cum[axis.cum.length - 1];
      const postCount = Math.floor(totalLen / POST_SPACING);
      if (postCount === 0) continue;

      // 两侧对称放置
      for (const side of [+1, -1]) {
        const sideOffset = (halfWidth + POST_OFFSET) * side;
        let prev = null;   // {x, z} 上一根保留立柱位置；路口/打结处断链（横梁不跨缺口）
        for (let i = 0; i <= postCount; i++) {
          const targetArc = i * POST_SPACING;
          let j = 1;
          while (j < spine.length && spine[j].cum < targetArc) j++;
          if (j >= spine.length) j = spine.length - 1;
          // R3 沿弧长插值：旧版直接取 spine[j]，长直道 spine 稀疏
          // （4000m 两节点边采样点距 ~63m）时桩位全吸附到采样点成对
          // 重叠、横梁段长 285m 拉伸，画面上护栏等于不存在。
          const s1 = spine[j];
          const s0 = spine[j - 1] || s1;
          const segLen = Math.max(1e-6, (s1.cum || 0) - (s0.cum || 0));
          const ft = Math.max(0, Math.min(1, (targetArc - (s0.cum || 0)) / segLen));
          // 法线插值后归一化：弯道上两端法线夹角使 lerp 模长 <1，
          // 不归一化则侧向偏移在段中点收缩、桩位向路内漂移
          let inx = s0.nx + (s1.nx - s0.nx) * ft;
          let inz = s0.nz + (s1.nz - s0.nz) * ft;
          const inl = Math.hypot(inx, inz) || 1;
          inx /= inl; inz /= inl;
          const s = {
            px: s0.px + (s1.px - s0.px) * ft,
            pz: s0.pz + (s1.pz - s0.pz) * ft,
            py: (s0.py || 0) + ((s1.py || 0) - (s0.py || 0)) * ft,
            nx: inx,
            nz: inz,
          };

          const x = s.px + s.nx * sideOffset;
          const z = s.pz + s.nz * sideOffset;

          // 路口裁剪：spine 点或护栏桩落在路口圆内 → 断链（护栏终止于路口边界，
          // 横梁绝不跨路口——否则路口处多路护栏互相穿插成圈或穿入沥青路面）
          if (topo && (topo.pointInJunction(edge.id, s.px, s.pz) || topo.nearJunction(x, z, 0.5))) { prev = null; continue; }

          /* 弯道打结防护：相邻偏移点弦长 / 弧长（POST_SPACING）< 0.35 → 内侧
           * 偏移曲线在急弯处收缩打结（曲率半径 R < 偏移量时偏移曲线自交）。
           * 跳过此柱并断链留缝——留缝读作护栏端部开口，好过穿插扭结。 */
          if (prev) {
            const chord = Math.hypot(x - prev.x, z - prev.z);
            if (chord < POST_SPACING * 0.35) { prev = null; continue; }
          }

          // 立柱旋转：让 box 沿道路切向
          // 切线 = (tx, tz) = (nz, -nx)（从法线 nx=-tz/l, nz=tx/l 反推）
          const rotY = directionToRotationY(s.nz, -s.nx);
          const py = s.py || 0;   // 高架护栏随路面高程
          posts.push({ x, y: py + POST_H / 2, z, rotY });

          // 横梁段（除链首外，每根立柱连一段到前一根）
          if (prev) {
            const midX = (prev.x + x) / 2;
            const midZ = (prev.z + z) / 2;
            const dx = x - prev.x;
            const dz = z - prev.z;
            const len = Math.sqrt(dx * dx + dz * dz);
            if (len > 0.01) {
              const beamRotY = directionToRotationY(dx, dz);
              upperBeamSegs.push({ x: midX, z: midZ, len, rotY: beamRotY, py });
              lowerBeamSegs.push({ x: midX, z: midZ, len, rotY: beamRotY, py });
            }
          }
          prev = { x, z };
        }
      }
    }
    }

    if (posts.length === 0) return;

    const N = posts.length;
    const postGeo = new THREE.BoxGeometry(POST_W, POST_H, BEAM_THICKNESS * 2);
    const postMat = getStdMaterial(COLOR_POST, 0.45, 0.8);
    postMesh = new THREE.InstancedMesh(postGeo, postMat, N);

    const M = upperBeamSegs.length;
    const beamGeo = new THREE.BoxGeometry(SEGMENT_LEN, BEAM_W, BEAM_THICKNESS);
    const beamMat = getStdMaterial(COLOR_BEAM, 0.35, 0.85);
    upperBeamMesh = new THREE.InstancedMesh(beamGeo, beamMat, M);
    lowerBeamMesh = new THREE.InstancedMesh(beamGeo, beamMat, M);

    const dummy = new THREE.Object3D();
    for (let i = 0; i < N; i++) {
      const p = posts[i];
      dummy.position.set(p.x, p.y, p.z);
      dummy.rotation.set(0, p.rotY, 0);
      dummy.scale.set(1, 1, 1);
      dummy.updateMatrix();
      postMesh.setMatrixAt(i, dummy.matrix);
    }
    for (let i = 0; i < M; i++) {
      const b = upperBeamSegs[i];
      const scale = b.len / SEGMENT_LEN;
      dummy.position.set(b.x, (b.py || 0) + BEAM_UPPER_Y, b.z);
      dummy.rotation.set(0, b.rotY, 0);
      dummy.scale.set(scale, 1, 1);
      dummy.updateMatrix();
      upperBeamMesh.setMatrixAt(i, dummy.matrix);

      const lb = lowerBeamSegs[i];
      dummy.position.set(lb.x, (lb.py || 0) + BEAM_LOWER_Y, lb.z);
      dummy.rotation.set(0, lb.rotY, 0);
      dummy.scale.set(lb.len / SEGMENT_LEN, 1, 1);
      dummy.updateMatrix();
      lowerBeamMesh.setMatrixAt(i, dummy.matrix);
    }
    // 轮廓标反光片：每 4 根立柱一枚红色反光片（夜间/远距读作连续护栏）
    const reflectorGeo = new THREE.BoxGeometry(0.10, 0.06, 0.02);
    const reflectorMat = new THREE.MeshStandardMaterial({
      color: 0xd62828, roughness: 0.25, metalness: 0.1,
      emissive: 0xd62828, emissiveIntensity: 0.35,
    });
    const reflectorIdx = posts.map((_, i) => i).filter((i) => i % 4 === 0);
    reflectorMesh = new THREE.InstancedMesh(reflectorGeo, reflectorMat, reflectorIdx.length);
    reflectorIdx.forEach((pi, k) => {
      const pp = posts[pi];
      dummy.position.set(pp.x, BEAM_UPPER_Y + (pp.y - POST_H / 2), pp.z); // Coord: post local
      dummy.rotation.set(0, pp.rotY, 0);
      dummy.scale.set(1, 1, 1);
      dummy.updateMatrix();
      reflectorMesh.setMatrixAt(k, dummy.matrix);
    });
    reflectorMesh.instanceMatrix.needsUpdate = true;

    postMesh.instanceMatrix.needsUpdate = true;
    upperBeamMesh.instanceMatrix.needsUpdate = true;
    lowerBeamMesh.instanceMatrix.needsUpdate = true;

    // R4：恢复视锥裁剪。R3 因默认包围球在原点整批关裁剪；现按实例
    // 矩阵 computeBoundingSphere（three r160 InstancedMesh 支持），
    // 包围球覆盖全部桩位后 frustumCulled 保持 true，离屏整批可裁。
    postMesh.name = 'barrier-posts';
    upperBeamMesh.name = 'barrier-beams-upper';
    lowerBeamMesh.name = 'barrier-beams-lower';
    reflectorMesh.name = 'barrier-reflectors';
    for (const m of [postMesh, upperBeamMesh, lowerBeamMesh, reflectorMesh]) {
      if (typeof m.computeBoundingSphere === 'function') m.computeBoundingSphere();
      m.frustumCulled = true;
    }
    group.add(postMesh, upperBeamMesh, lowerBeamMesh, reflectorMesh);
  }

  function getGroup() { return group; }

  return { build, clear, getGroup };
}
