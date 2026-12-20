/**
 * vis_ui_dom_smoke.test.mjs — FlowBoard 真实浏览器 DOM 冒烟（headless Chromium + CDP）
 *
 * 挡的是「静态扫描看不出来」的行为回归：
 *   1. 演示模式下 DEMO 水印必须可见 —— 上一轮 .u-hidden + style.display='' 组合把它永久藏掉；
 *   2. 非 P2P 路线下 HUD 的 6 个占位元素必须隐藏 —— .u-hidden 曾被
 *      #drive-hud .dh-chip{display:inline-block} 压过，class 写了等于没写；
 *   3. 点「线程」后线程视图出现、系统视图隐藏；
 *   4. 点侧栏节点状态能打开详情面板，且控制台没有 ReferenceError ——
 *      app.js 是 ES module，裸 onclick="showNodeDetail(...)" 点击即 ReferenceError。
 *
 * 自带静态文件服务（仓库根，importmap 用的是绝对路径）与无依赖 CDP 客户端
 * （Node 22 全局 WebSocket / fetch）。找不到 Chromium 时跳过并退出 0；
 * 设 FLOWBOARD_REQUIRE_BROWSER=1 则视为失败。
 */
import { spawn } from 'node:child_process';
import { createServer } from 'node:http';
import { createReadStream, existsSync } from 'node:fs';
import { dirname, resolve, join, extname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { ok, done } from './test-utils.mjs';

const __dirname = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(__dirname, '..');

console.log('=== FlowBoard 真实浏览器 DOM 冒烟 ===\n');

/* CDP 客户端用 Node 22 的全局 WebSocket（Node 20 及以下没有该全局对象）；
 * 缺失时跳过并退出 0，与找不到 Chromium 时一致；
 * 设 FLOWBOARD_REQUIRE_BROWSER=1 则视为失败。 */
if (typeof WebSocket === 'undefined') {
  console.log('  SKIP  当前 Node 无全局 WebSocket（需 Node 22+，当前 ' + process.version + '）');
  if (process.env.FLOWBOARD_REQUIRE_BROWSER === '1') ok('全局 WebSocket 可用（Node 22+）', false);
  else process.exit(0);
  done();
}

const CHROME = [
  process.env.FLOWBOARD_CHROME,
  '/snap/bin/chromium',
  '/usr/bin/chromium-browser',
  '/usr/bin/chromium',
  '/usr/bin/google-chrome',
].filter(Boolean).find((p) => existsSync(p));

if (!CHROME) {
  console.log('  SKIP  未找到 Chromium（可用 FLOWBOARD_CHROME 指定路径）');
  if (process.env.FLOWBOARD_REQUIRE_BROWSER === '1') ok('找到 Chromium', false);
  else process.exit(0);
  done();
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.gltf': 'model/gltf+json',
  '.bin': 'application/octet-stream',
  '.png': 'image/png',
  '.svg': 'image/svg+xml',
};

function startServer() {
  return new Promise((res) => {
    const srv = createServer((req, rsp) => {
      let rel;
      try { rel = decodeURIComponent((req.url || '/').split('?')[0]); } catch (_) { rel = '/'; }
      const file = join(ROOT, rel);
      if (!file.startsWith(ROOT) || !existsSync(file)) { rsp.writeHead(404); rsp.end('not found'); return; }
      rsp.writeHead(200, {
        'Content-Type': MIME[extname(file)] || 'application/octet-stream',
        'Cache-Control': 'no-store',
      });
      createReadStream(file).pipe(rsp);
    });
    srv.listen(0, '127.0.0.1', () => res({ srv, port: srv.address().port }));
  });
}

async function connectCDP(dbgPort) {
  let target = null;
  for (let i = 0; i < 90 && !target; i++) {
    try {
      const tabs = await (await fetch(`http://127.0.0.1:${dbgPort}/json/list`)).json();
      target = tabs.find((t) => t.type === 'page' && t.webSocketDebuggerUrl);
    } catch (_) { /* 浏览器还没起来 */ }
    if (!target) await sleep(500);
  }
  if (!target) throw new Error('no devtools target');
  const ws = new WebSocket(target.webSocketDebuggerUrl);
  await new Promise((res, rej) => { ws.onopen = res; ws.onerror = rej; });
  let id = 0;
  const pending = new Map();
  const events = [];
  ws.onmessage = (ev) => {
    const msg = JSON.parse(ev.data);
    if (msg.id && pending.has(msg.id)) {
      const p = pending.get(msg.id);
      pending.delete(msg.id);
      if (msg.error) p.rej(new Error(JSON.stringify(msg.error))); else p.res(msg.result);
    } else if (msg.method) {
      events.push(msg);
    }
  };
  const call = (method, params = {}) => new Promise((res, rej) => {
    const m = ++id;
    pending.set(m, { res, rej });
    ws.send(JSON.stringify({ id: m, method, params }));
  });
  return { call, events, close: () => { try { ws.close(); } catch (_) {} } };
}

/* 页面内脚本：点「演示」→ 逐项断言。全部用真实点击（element.click()），
 * 这样内联 onclick 的 ReferenceError 会真的冒出来。 */
const PAGE_SCRIPT = `(async () => {
  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
  const shown = (el) => !!el && getComputedStyle(el).display !== 'none';
  /* 有界轮询：等一个与被断言元素无关的 settle 信号，替代固定延时。 */
  const waitFor = async (pred, budgetMs) => {
    const t0 = performance.now();
    while (performance.now() - t0 < budgetMs) {
      if (pred()) return true;
      await sleep(50);
    }
    return !!pred();
  };
  const out = {};
  const simBtn = document.querySelector('[data-act="doSimulate"]');
  out.simBtn = !!simBtn;
  if (simBtn) simBtn.click();
  /* doSimulate() 同步摘掉水印/车辆卡片的 u-hidden，但 sysmon-card 只在 updateMetrics()
   * 里显示，而 updateMetrics() 受 _DOM_THROTTLE_MS=200 节流：节流命中时要等下一次
   * 1s 后台 tick，固定 900ms 会偶发抢跑（实测延迟 p50≈1.6s / max≈6.4s）。
   * 改等独立 settle 信号：#node-status .stat-row 由 updateMetrics() 在 sysmon 分支
   * 之后写入，它出现即证明该次 updateMetrics() 已用演示数据跑完整函数。
   * 有界等待 10s；不是同义反复——等的是 node-status，不是 sysmon-card 本身。 */
  out.settle = await waitFor(() => !!document.querySelector('#node-status .stat-row'), 10000);
  out.watermark = shown(document.getElementById('demo-watermark'));
  out.vehicleCard = shown(document.getElementById('vehicle-card'));
  out.sysmonCard = shown(document.getElementById('sysmon-card'));
  out.hud = ['dh-loc-mode','dh-bev-count','dh-tl','dh-tor','dh-incident','dh-p2p-stages']
    .map((id) => [id, shown(document.getElementById(id))]);
  const thBtn = document.querySelector('[data-act="switchSysView"][data-act-arg="threads"]');
  out.thBtn = !!thBtn;
  if (thBtn) thBtn.click();
  await sleep(400);
  out.threadsView = shown(document.getElementById('sys-view-threads'));
  out.systemView = shown(document.getElementById('sys-view-system'));
  const nodeSpan = document.querySelector('#node-status span[role="button"]');
  out.nodeSpan = !!nodeSpan;
  if (nodeSpan) nodeSpan.click();
  await sleep(400);
  const dp = document.getElementById('detail-panel');
  out.detailOpen = !!dp && dp.classList.contains('open');
  out.detName = ((document.getElementById('det-name') || {}).textContent) || '';
  out.flowboard = typeof window.flowboard === 'object';
  return out;
})()`;

const { srv, port } = await startServer();
const dbgPort = 9300 + Math.floor(Math.random() * 400);
const chrome = spawn(CHROME, [
  '--headless=new', '--no-sandbox', '--disable-gpu', '--disable-dev-shm-usage',
  '--use-gl=swiftshader', '--enable-unsafe-swiftshader',
  `--remote-debugging-port=${dbgPort}`,
  '--disable-application-cache', '--disk-cache-size=1', '--media-cache-size=1',
  `--user-data-dir=/tmp/fbchrome_smoke_${dbgPort}`,
  '--window-size=1600,900', 'about:blank',
], { stdio: 'ignore' });

let cdp = null;
try {
  cdp = await connectCDP(dbgPort);
  await cdp.call('Page.enable');
  await cdp.call('Runtime.enable');
  await cdp.call('Page.navigate', { url: `http://127.0.0.1:${port}/tools/flowboard/index.html` });

  /* 等 app.js 模块加载完（window.flowboard 挂上） */
  let ready = false;
  for (let i = 0; i < 60 && !ready; i++) {
    await sleep(500);
    const r = await cdp.call('Runtime.evaluate', {
      expression: 'typeof window.flowboard === "object" && !!document.querySelector(\'[data-act="doSimulate"]\')',
      returnByValue: true,
    });
    ready = !!(r.result && r.result.value);
  }
  ok('页面加载完成并挂上 window.flowboard', ready);

  const r = await cdp.call('Runtime.evaluate', {
    expression: PAGE_SCRIPT, awaitPromise: true, returnByValue: true,
  });
  const v = (r.result && r.result.value) || {};
  ok('演示模式：updateMetrics 已用演示数据跑完（#node-status .stat-row 出现）', v.settle === true);

  ok('演示模式：DEMO 水印可见', v.watermark === true);
  ok('演示模式：侧栏「系统」卡片出现', v.sysmonCard === true);
  ok('演示模式：侧栏「车辆状态」卡片出现', v.vehicleCard === true);
  const hudShown = (v.hud || []).filter(([, s]) => s).map(([id]) => id);
  ok('非 P2P：HUD 6 个占位元素全部隐藏（' + (v.hud || []).length + ' 个）', hudShown.length === 0);
  if (hudShown.length) console.log('        仍可见: ' + hudShown.join(', '));
  ok('点「线程」：线程视图可见', v.threadsView === true);
  ok('点「线程」：系统视图隐藏', v.systemView === false);
  ok('侧栏节点状态可点击', v.nodeSpan === true);
  ok('点节点状态：详情面板打开', v.detailOpen === true);
  ok('详情面板标题非空（' + String(v.detName || '') + '）', String(v.detName || '').length > 0);

  /* 控制台 / 未捕获异常里不能有 ReferenceError（裸内联 onclick 的典型症状） */
  const refErrs = [];
  for (const ev of cdp.events) {
    if (ev.method === 'Runtime.exceptionThrown') {
      const d = ev.params.exceptionDetails || {};
      const txt = (d.exception && (d.exception.description || d.exception.value)) || d.text || '';
      if (/ReferenceError/.test(String(txt))) refErrs.push(String(txt).slice(0, 200));
    } else if (ev.method === 'Runtime.consoleAPICalled' && ev.params.type === 'error') {
      const txt = (ev.params.args || []).map((a) => a.value || a.description || '').join(' ');
      if (/ReferenceError/.test(txt)) refErrs.push(txt.slice(0, 200));
    }
  }
  ok('控制台无 ReferenceError', refErrs.length === 0);
  if (refErrs.length) console.log('        ' + refErrs.join('\n        '));
} catch (err) {
  ok('DOM 冒烟执行', false);
  console.log('        ' + (err && err.message ? err.message : String(err)));
} finally {
  if (cdp) cdp.close();
  try { chrome.kill('SIGTERM'); } catch (_) {}
  try { srv.close(); } catch (_) {}
}

done();
