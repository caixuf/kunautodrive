/**
 * StreetFurnitureView.js — 城市家具占位实现
 *
 * 在路口附近放置停止标志、公交站台、垃圾桶等城市家具。
 * 使用程序化简单几何体（Box + Cylinder），零外部模型。
 * 未来可替换为 glTF 模型（OSM 数据或第三方素材）。
 *
 * 设计：所有家具用 InstancedMesh 合批，城市网格 < 3000 个路口也仅
 * 数个 draw call。
 */

import { getStdMaterial, getCylinder, getBox, disposeOwned } from '../core/AssetFactory.js';
import { isGarageOrRampEdge } from '../core/Constants.js';
import { getTopology } from '../model/TopologyModel.js';
import { directionToRotationY, tangentToNormal, offsetAlongNormal } from '../math/Coord.js';
import { makeSpeedSignTexture, makeStopSignTexture } from '../utils/CanvasTextureFactory.js';

const SIGN_POLE_H = 2.0;
const STOP_SIGN_RADIUS = 0.36;
const SPEED_SIGN_RADIUS = 0.32;
const BUS_SHELTER_H = 2.0;
const BUS_SHELTER_W = 2.0;
const BUS_SHELTER_D = 1.0;

export function createStreetFurnitureView(scene) {
  const group = new THREE.Group();
  scene.add(group);

  function clear() {
    // 自有牌面/背板材质释放；共享几何（getBox/getCylinder）与共享材质跳过
    disposeOwned(group);
    while (group.children.length) group.remove(group.children[0]);
  }

  function build(roadNetwork, opts = null) {
    clear();
    if (!roadNetwork || !roadNetwork.edges) return;
    // Authoritative WorldEngine / WorldCompiler layouts render signs & furniture via WorldPropsView.
    if (opts && opts.worldLayout) return;

    /* 与其它静态 View 共享已缓存的拓扑，避免大地图重复做路口检测。 */
    const topology = getTopology(roadNetwork);
    const centers = topology ? topology.centers : [];

    // ── 停止标志（八角 STOP 牌）与限速圆牌 ──
    const stopSigns = []; // {x, z, rotY}
    const speedSigns = []; // {x, z, rotY}

    const edges = Array.isArray(roadNetwork.edges) ? roadNetwork.edges : [];
    for (let ei = 0; ei < edges.length; ei++) {
      const edge = edges[ei];
      if (isGarageOrRampEdge(edge)) continue;
      const nodes = Array.isArray(edge.nodes) ? edge.nodes : [];
      if (nodes.length < 2) continue;
      const lanes = edge.lanes || 2;
      const laneWidth = edge.lane_width || 3.5;
      const roadHalfW = (lanes * laneWidth) / 2 + 1.2;

      // 靠近路口端（倒数第二到最后一个节点）放八角 STOP 牌
      if (ei % 2 === 0) {
        const a = nodes[nodes.length - 2];
        const b = nodes[nodes.length - 1];
        const ax = Array.isArray(a) ? a[0] : (a.x || 0);
        const az = Array.isArray(a) ? -(a[1] || 0) : -(a.y || 0);
        const bx = Array.isArray(b) ? b[0] : (b.x || 0);
        const bz = Array.isArray(b) ? -(b[1] || 0) : -(b.y || 0);
        const dx = bx - ax, dz = bz - az;
        const len = Math.hypot(dx, dz);
        if (len > 5) {
          const [nx, nz] = tangentToNormal(dx, dz);
          const [sx, sz] = offsetAlongNormal(bx - dx * 0.15, bz - dz * 0.15, nx, nz, -roadHalfW);
          const rotY = directionToRotationY(-dx, -dz);
          stopSigns.push({ x: sx, z: sz, rotY });
        }
      }

      // 路段前段放限速圆牌
      if (ei % 3 === 0) {
        const a = nodes[0];
        const b = nodes[1];
        const ax = Array.isArray(a) ? a[0] : (a.x || 0);
        const az = Array.isArray(a) ? -(a[1] || 0) : -(a.y || 0);
        const bx = Array.isArray(b) ? b[0] : (b.x || 0);
        const bz = Array.isArray(b) ? -(b[1] || 0) : -(b.y || 0);
        const dx = bx - ax, dz = bz - az;
        const len = Math.hypot(dx, dz);
        if (len > 12) {
          const [nx, nz] = tangentToNormal(dx, dz);
          const [sx, sz] = offsetAlongNormal(ax + dx * 0.25, az + dz * 0.25, nx, nz, -roadHalfW);
          const rotY = directionToRotationY(-dx, -dz);
          speedSigns.push({ x: sx, z: sz, rotY });
        }
      }
    }

    // 兜底拓扑中心点
    if (!stopSigns.length && centers.length) {
      for (let ci = 0; ci < centers.length; ci++) {
        if (ci % 3 !== 0) continue;
        const c = centers[ci];
        stopSigns.push({ x: c.x + 4.0, z: c.z, rotY: 0 });
      }
    }

    // ── 公交站台（Bus Shelter）：每 5 个路口放一个 ──
    const busShelters = []; // {x, z, rotY}
    for (let ci = 0; ci < centers.length; ci++) {
      if (ci % 5 !== 0) continue;
      const c = centers[ci];
      // 沿网格方向放
      busShelters.push({ x: c.x + 6, z: c.z, rotY: 0 });
      busShelters.push({ x: c.x - 6, z: c.z, rotY: Math.PI });
    }

    // ── 渲染全部家具 ──
    const poleMat = getStdMaterial(0x888888, 0.6, 0.3);
    const dummy = new THREE.Object3D();

    // 八角 STOP 标志：八角柱 + 杆
    const stopSignMat = new THREE.MeshStandardMaterial({
      color: 0xffffff, roughness: 0.35, metalness: 0.1, map: makeStopSignTexture('STOP'),
    });
    if (stopSigns.length) {
      const poleGeo = getCylinder(0.025, 0.03, SIGN_POLE_H, 6);
      const signGeo = new THREE.CylinderGeometry(STOP_SIGN_RADIUS, STOP_SIGN_RADIUS, 0.03, 8);
      const poleMesh = new THREE.InstancedMesh(poleGeo, poleMat, stopSigns.length);
      const signMesh = new THREE.InstancedMesh(signGeo, stopSignMat, stopSigns.length);
      stopSigns.forEach((s, i) => {
        // R9 杆顶停在牌面下沿下方 6cm，杆身不进牌面投影、不穿数字
        dummy.position.set(s.x, (SIGN_POLE_H - 0.30) / 2, s.z);
        dummy.rotation.set(0, 0, 0);
        dummy.scale.set(1, (SIGN_POLE_H - 0.30) / SIGN_POLE_H, 1);
        dummy.updateMatrix();
        poleMesh.setMatrixAt(i, dummy.matrix);

        dummy.position.set(s.x, SIGN_POLE_H + 0.1, s.z);
        dummy.rotation.set(Math.PI / 2, 0, s.rotY);
        dummy.scale.set(1, 1, 1);
        dummy.updateMatrix();
        signMesh.setMatrixAt(i, dummy.matrix);
      });
      poleMesh.instanceMatrix.needsUpdate = true;
      signMesh.instanceMatrix.needsUpdate = true;
      poleMesh.name = 'furniture-sign-pole'; signMesh.name = 'furniture-sign-face';
      poleMesh.name = 'furniture-speed-pole'; signMesh.name = 'furniture-speed-face';
      group.add(poleMesh, signMesh);
    }

    // 限速圆牌：白面圆盘 + 红边
    const speedSignMat = new THREE.MeshStandardMaterial({
      color: 0xffffff, roughness: 0.3, metalness: 0.1, map: makeSpeedSignTexture(40),
    });
    if (speedSigns.length) {
      const poleGeo = getCylinder(0.025, 0.03, SIGN_POLE_H, 6);
      const signGeo = new THREE.CylinderGeometry(SPEED_SIGN_RADIUS, SPEED_SIGN_RADIUS, 0.025, 24);
      const poleMesh = new THREE.InstancedMesh(poleGeo, poleMat, speedSigns.length);
      const signMesh = new THREE.InstancedMesh(signGeo, speedSignMat, speedSigns.length);
      speedSigns.forEach((s, i) => {
        // R9 杆顶停在牌面下沿下方 6cm，杆身不进牌面投影、不穿数字
        dummy.position.set(s.x, (SIGN_POLE_H - 0.30) / 2, s.z);
        dummy.rotation.set(0, 0, 0);
        dummy.scale.set(1, (SIGN_POLE_H - 0.30) / SIGN_POLE_H, 1);
        dummy.updateMatrix();
        poleMesh.setMatrixAt(i, dummy.matrix);

        dummy.position.set(s.x, SIGN_POLE_H + 0.1, s.z);
        dummy.rotation.set(Math.PI / 2, 0, s.rotY);
        dummy.scale.set(1, 1, 1);
        dummy.updateMatrix();
        signMesh.setMatrixAt(i, dummy.matrix);
      });
      poleMesh.instanceMatrix.needsUpdate = true;
      signMesh.instanceMatrix.needsUpdate = true;
      group.add(poleMesh, signMesh);
    }

    // 公交站台：两个立柱 + 顶棚 + 背板
    if (busShelters.length) {
      const pillarGeo = getCylinder(0.04, 0.05, BUS_SHELTER_H, 6);
      const roofGeo = getBox(BUS_SHELTER_W, 0.06, BUS_SHELTER_D);
      const backGeo = getBox(BUS_SHELTER_W, BUS_SHELTER_H * 0.7, 0.03);
      const pillarMat = getStdMaterial(0x4a5158, 0.45, 0.5);
      const roofMat = getStdMaterial(0x353c45, 0.55, 0.25);
      const backMat = new THREE.MeshStandardMaterial({
        color: 0x8cb8d0, roughness: 0.15, metalness: 0.1,
        transparent: true, opacity: 0.42, side: THREE.DoubleSide,
      });
      const benchMat = getStdMaterial(0x8b5a2b, 0.72, 0.05);

      const count = busShelters.length;
      const pillarMesh = new THREE.InstancedMesh(pillarGeo, pillarMat, count * 2);
      const roofMesh = new THREE.InstancedMesh(roofGeo, roofMat, count);
      const backMesh = new THREE.InstancedMesh(backGeo, backMat, count);
      const benchGeo = getBox(BUS_SHELTER_W * 0.86, 0.07, 0.42);
      const benchMesh = new THREE.InstancedMesh(benchGeo, benchMat, count);
      const dummy = new THREE.Object3D();
      busShelters.forEach((s, i) => {
        const hw = BUS_SHELTER_W / 2;
        // 局部偏移随 rotY 旋转（旧实现柱子/背板不转，朝向 π 时整站散架）
        const place = (lx, ly, lz) => {
          const v = new THREE.Vector3(lx, ly, lz).applyAxisAngle(new THREE.Vector3(0, 1, 0), s.rotY);
          dummy.position.set(s.x + v.x, v.y, s.z + v.z); // Coord: shelter local offset
          dummy.rotation.set(0, s.rotY, 0);
          dummy.updateMatrix();
        };
        place(-hw, BUS_SHELTER_H / 2, -BUS_SHELTER_D / 2);
        pillarMesh.setMatrixAt(i * 2, dummy.matrix);
        place(hw, BUS_SHELTER_H / 2, -BUS_SHELTER_D / 2);
        pillarMesh.setMatrixAt(i * 2 + 1, dummy.matrix);
        place(0, BUS_SHELTER_H, 0);
        roofMesh.setMatrixAt(i, dummy.matrix);
        place(0, BUS_SHELTER_H * 0.42, -BUS_SHELTER_D / 2);
        backMesh.setMatrixAt(i, dummy.matrix);
        place(0, 0.46, -BUS_SHELTER_D / 2 + 0.28);
        benchMesh.setMatrixAt(i, dummy.matrix);
      });
      pillarMesh.instanceMatrix.needsUpdate = true;
      roofMesh.instanceMatrix.needsUpdate = true;
      backMesh.instanceMatrix.needsUpdate = true;
      benchMesh.instanceMatrix.needsUpdate = true;
      group.add(pillarMesh, roofMesh, backMesh, benchMesh);
    }
  }

  function getGroup() { return group; }

  return { build, clear, getGroup };
}
