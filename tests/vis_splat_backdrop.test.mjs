/* vis_splat_backdrop.test.mjs — 3DGS 背景层参数/开关/隔离单测 */
import assert from 'node:assert';
import {
  parseSplatParams, rotYQuaternion, splatRotationQuaternion, attachSplatBackdrop,
  SPLAT_DEFAULT_URL,
} from '../tools/flowboard/js/vis/world/SplatBackdrop.js';

let pass = 0;
function ok(name, fn) { fn(); pass++; console.log('ok', name); }
async function okAsync(name, fn) { await fn(); pass++; console.log('ok', name); }

ok('默认关：无参数 enabled=false', () => {
  assert.equal(parseSplatParams('').enabled, false);
  assert.equal(parseSplatParams('?splat=0').enabled, false);
  assert.equal(parseSplatParams(null).enabled, false);
});

ok('splat=1 开启且默认样本/缩放', () => {
  const p = parseSplatParams('?splat=1');
  assert.equal(p.enabled, true);
  assert.equal(p.url, SPLAT_DEFAULT_URL);
  assert.equal(p.scale, 8);
  assert.deepEqual(p.position, [0, 0, 0]);
});

ok('自定义 url/scale/pos/rotY', () => {
  const p = parseSplatParams(
    '?splat=1&splatUrl=/x/street.ksplat&splatScale=2.5' +
    '&splatPos=10,-1,20&splatRotY=90');
  assert.equal(p.url, '/x/street.ksplat');
  assert.equal(p.scale, 2.5);
  assert.deepEqual(p.position, [10, -1, 20]);
  assert.equal(p.rotYDeg, 90);
});

ok('畸形参数回退不毒化', () => {
  const p = parseSplatParams(
    '?splat=1&splatScale=abc&splatPos=1,2&splatRotY=NaN');
  assert.equal(p.scale, 8);
  assert.deepEqual(p.position, [0, 0, 0]);
  assert.equal(p.rotYDeg, 0);
  assert.equal(parseSplatParams('?splat=1&splatScale=-5').scale, 0.01);
  assert.equal(parseSplatParams('?splat=1&splatScale=1e9').scale, 200);
});

ok('rotY 四元数', () => {
  assert.deepEqual(rotYQuaternion(0), [0, 0, 0, 1]);
  const q = rotYQuaternion(180);
  assert.ok(Math.abs(q[1] - 1) < 1e-9 && Math.abs(q[3]) < 1e-9);
});

ok('默认翻转 COLMAP Y-down', () => {
  assert.deepEqual(splatRotationQuaternion(0, true), [1, 0, -0, -0]);
  assert.deepEqual(splatRotationQuaternion(0, false), [0, 0, 0, 1]);
  assert.equal(parseSplatParams('?splat=1').flip, true);
  assert.equal(parseSplatParams('?splat=1&splatFlip=0').flip, false);
});

await okAsync('未启用不加载 vendor', async () => {
  let called = false;
  const h = await attachSplatBackdrop({}, parseSplatParams(''),
    async () => { called = true; });
  assert.equal(h, null);
  assert.equal(called, false);
});

await okAsync('vendor 加载失败隔离返回 null', async () => {
  const h = await attachSplatBackdrop({ add() {} },
    parseSplatParams('?splat=1'),
    async () => { throw new Error('404'); });
  assert.equal(h, null);
});

await okAsync('挂载/开关/dispose 全链（注入假 vendor）', async () => {
  const added = [];
  const scene = { add: (o) => added.push(o), remove: () => {} };
  class FakeViewer {
    constructor(opts) {
      this.opts = opts; this.visible = true;
      this.viewer = { splatMesh: { getSplatCount: () => 12345 },
        dispose() {} };
    }
    async addSplatScene(url, opts) { this.url = url; this.sceneOpts = opts; }
  }
  const h = await attachSplatBackdrop(scene,
    parseSplatParams('?splat=1&splatScale=3'),
    async () => ({ DropInViewer: FakeViewer }));
  assert.ok(h);
  assert.equal(added.length, 1);
  assert.equal(h.splatCount, 12345);
  assert.equal(added[0].opts.sharedMemoryForWorkers, false);
  assert.deepEqual(added[0].sceneOpts.scale, [3, 3, 3]);
  assert.equal(added[0].renderOrder, -10);
  h.setVisible(false);
  assert.equal(h.isVisible(), false);
  h.dispose();
});

console.log(`vis_splat_backdrop: ${pass} passed`);
