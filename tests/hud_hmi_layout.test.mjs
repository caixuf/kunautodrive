/**
 * hud_hmi_layout.test.mjs — HUD/HMI 布局契约渲染级门禁（R2-12/13）
 *
 * 字符串断言挡不住 !important/后置 override 绕过，所以这里用无头
 * Chromium（python playwright）真渲染 index.html，在 1920/900/640/375
 * 四宽测 rect / scrollWidth / ODD 可见性，并验双状态源不一致时刻：
 * body[data-freshness]=live 而 HUD/HMI 根节点 fresh-stale 时，
 * ok 芯片必须按根节点转色、不裸报绿。
 * 无 playwright 环境直接 FAIL（不假装通过），装法见 evidence。
 */
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { ok, done } from './test-utils.mjs';

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const read = (p) => fs.readFileSync(path.join(repo, p), 'utf8');

console.log('=== HUD/HMI layout contract (rendered) ===\n');

/* 静态反绕过：主读数/风险/ODD 不许被 display:none（含 !important）藏掉 */
{
  const css = read('tools/flowboard/css/style.css')
    + read('tools/flowboard/css/hmi.css');
  ok('no display:none on dh-odd/dh-lead/dh-speed (incl !important)',
    !/\.(dh-odd|dh-lead|dh-speed)[^{]*\{[^}]*display\s*:\s*none/.test(css));
  ok('no !important width override on #drive-hud',
    !/#drive-hud[^{]*\{[^}]*width\s*:[^;}]*!important/.test(css));
}

const PY = String.raw`
import json, threading, http.server, functools, sys
root = sys.argv[1]
handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=root)
srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()
from playwright.sync_api import sync_playwright
import glob, os
# playwright 包版本与已装浏览器可能错位：优先用 cache 里现有的 chromium
_cands = sorted(glob.glob(os.path.expanduser(
    "~/.cache/ms-playwright/chromium_headless_shell-*/chrome-headless-shell-linux64/chrome-headless-shell"))
    + glob.glob(os.path.expanduser(
    "~/.cache/ms-playwright/chromium-*/chrome-linux64/chrome")))
_exe = _cands[-1] if _cands else None
out = {"widths": {}, "errors": []}
with sync_playwright() as pw:
    b = pw.chromium.launch(executable_path=_exe, args=["--no-sandbox","--disable-gpu","--disable-dev-shm-usage"])
    pg = b.new_page(viewport={"width": 1920, "height": 1080})
    pg.on("pageerror", lambda e: out["errors"].append(str(e)[:200]))
    pg.goto(f"http://127.0.0.1:{port}/tools/flowboard/index.html", wait_until="load", timeout=30000)
    pg.wait_for_timeout(900)
    # 注入真实形态状态（静态服务无 SSE，面板懒初始化）：富数据四格 + HUD 长标签
    pg.evaluate("""async () => {
      const panel = await import('/tools/flowboard/js/vis/hud/HmiPanel.js');
      const model = await import('/tools/flowboard/js/vis/hud/HmiModel.js');
      const cells = btoa(String.fromCharCode(...Array.from({length: 96}, (_, i) => i % 7 === 0 ? 2 : 1)));
      const topo = { metrics: {
        scene: { ego: {x:0,y:0,heading:0,speed:7,vx:7,vy:0,pitch:0,roll:0},
          lane:{width:3.5,count:4}, weather:'clear', lighting:'day', visibility_m:1200,
          entities:[{type:'car',x:35,y:0,vx:4,vy:0,length:4.6}],
          perception_entities:[{type:'car',x:35,y:0,vx:4,vy:0,length:4.6}],
          trajectory_path:[[0,0,7],[15,1,7],[30,2,6],[45,2,6]] },
        behavior:{state:'FOLLOW',target_speed:12,committed_lane:1,target_lane:2,
          route_lane_goal:2,lane_count:4,left_ok:true,right_ok:false,left_gap:8.5,right_gap:3.2},
        control_debug:{mode:'TRACK',speed:7,target_speed:11,throttle:.3,brake:0,steer:.02},
        planning_debug:{active_scenario:'LANE_FOLLOW',active_stage:'CRUISE',driver_mode:'NOA:ACTIVE'},
        occupancy:{grid_w:12,grid_h:8,cells_b64:cells,occupied_cells:14,free_cells:82},
        tor:{state:'ACTIVE'}, odd:{in_odd:true,violations:[],visibility_m:1200},
        bev:{count:3}, l3_events:[],
      }};
      window.__layoutTopo = topo;
      panel.updateHmiPanel(document.getElementById('hmi-body'),
        model.buildHmiState(topo, 'live'));
      const set=(id,t,c)=>{const e=document.getElementById(id); if(e){e.textContent=t; if(c)e.className=c;}};
      set('dh-kmh','25'); set('dh-ms','7.0 m/s'); set('dh-target','目标 43 km/h · 指令 40');
      set('dh-beh','跟车','dh-chip tone-info'); set('dh-ctl','轨迹跟随','dh-chip tone-ok');
      set('dh-drv','领航辅助·激活','dh-chip dh-chip-dim dh-chip-secondary tone-info');
      set('dh-risk','安全跟随','dh-chip tone-ok'); set('dh-gap','30.4 m');
      set('dh-ttc','>30 s'); set('dh-lane','L2/4');
      set('dh-odd','ODD 域内','dh-chip tone-ok');
      document.getElementById('dh-odd-items').innerHTML =
        '<span class="tone-ok">能见度 1.2km</span><span class="tone-ok">晴</span><span class="tone-ok">白天</span>';
      const hud=document.getElementById('drive-hud');
      hud.classList.remove('fresh-unknown'); hud.classList.add('fresh-live');
    }""")
    pg.wait_for_timeout(300)
    for w in (1920, 900, 640, 375):
        pg.set_viewport_size({"width": w, "height": 800})
        pg.wait_for_timeout(350)
        out["widths"][str(w)] = pg.evaluate("""() => {
          const r = (id) => { const e = document.getElementById(id);
            if (!e) return null; const b = e.getBoundingClientRect();
            return {x: b.x, y: b.y, w: b.width, h: b.height,
              right: b.right, display: getComputedStyle(e).display}; };
          const odd = document.querySelector('.dh-odd');
          const oddR = odd ? odd.getBoundingClientRect() : null;
          const secs = [...document.querySelectorAll('.hmi-sec')].map(e =>
            ({sw: e.scrollWidth, cw: e.clientWidth}));
          return {
            innerW: window.innerWidth,
            docSW: document.documentElement.scrollWidth,
            hud: r('drive-hud'), scene: r('scene3d'),
            odd: oddR ? {w: oddR.width, right: oddR.right,
              display: getComputedStyle(odd).display} : null,
            hmiBody: r('hmi-body'), secs,
            hmiSW: (document.getElementById('hmi-body')||{}).scrollWidth,
            hmiCW: (document.getElementById('hmi-body')||{}).clientWidth,
          };
        }""")
    # 双状态源不一致：body=live，根节点=stale -> 以根节点为准转色
    pg.set_viewport_size({"width": 1280, "height": 900})
    pg.wait_for_timeout(250)
    out["twoSource"] = pg.evaluate("""() => {
      const st = document.createElement('style');
      st.textContent = '*{transition:none !important}';
      document.head.appendChild(st);
      document.body.setAttribute('data-freshness', 'live');
      const hud = document.getElementById('drive-hud');
      hud.classList.remove('fresh-live','fresh-unknown','fresh-demo','fresh-disconnected');
      hud.classList.add('fresh-stale');
      const beh = document.getElementById('dh-beh');
      beh.className = 'dh-chip tone-ok'; beh.textContent = '巡航';
      const hmi = document.getElementById('hmi-body');
      hmi.classList.remove('fresh-live','fresh-unknown','fresh-demo','fresh-disconnected');
      hmi.classList.add('fresh-stale');
      const hbeh = document.getElementById('hmi-beh');
      let hmiColor = null, torColor = null;
      if (hbeh) { hbeh.className = 'hmi-chip tone-ok'; hbeh.textContent = '巡航';
        hmiColor = getComputedStyle(hbeh).color; }
      const tor = document.getElementById('hmi-tor');
      if (tor) { tor.className = 'hmi-val hmi-row-val tone-ok'; tor.textContent = 'L3 激活';
        torColor = getComputedStyle(tor).color; }
      const oddChip = document.getElementById('dh-odd');
      oddChip.className = 'dh-chip tone-ok'; oddChip.textContent = 'ODD 域内';
      return {
        hudChip: getComputedStyle(beh).color,
        hudOdd: getComputedStyle(oddChip).color,
        hmiChip: hmiColor, hmiTor: torColor,
      };
    }""")
    b.close()
srv.shutdown()
print(json.dumps(out))
`;

const res = spawnSync('python3', ['-c', PY, repo],
  { encoding: 'utf8', timeout: 120000 });
let data = null;
try { data = JSON.parse((res.stdout || '').trim().split('\n').pop()); } catch (_) { /* below */ }
ok('headless chromium rendered page (python playwright available)', !!data);
if (!data) {
  console.log('  stderr: ' + String(res.stderr || '').slice(0, 500));
  done();
}

const GREEN = ['rgb(63, 185, 80)', 'rgb(126, 231, 135)', 'rgb(46, 160, 67)'];
for (const w of [1920, 900, 640, 375]) {
  const m = data.widths[String(w)];
  ok(`${w} hud rendered`, !!m && !!m.hud && m.hud.w > 0 && m.hud.display !== 'none');
  if (!m || !m.hud) continue;
  ok(`${w} hud within viewport (right=${Math.round(m.hud.right)} <= ${w})`,
    m.hud.x >= -1 && m.hud.right <= w + 1);
  ok(`${w} no horizontal overflow (docSW=${m.docSW} <= ${w})`, m.docSW <= w + 1);
  ok(`${w} ODD visible (w=${m.odd ? Math.round(m.odd.w) : 0})`,
    !!m.odd && m.odd.w > 40 && m.odd.display !== 'none' && m.odd.right <= w + 1);
  ok(`${w} HMI no section overflow`,
    m.secs.length === 4 && m.secs.every((s) => s.sw <= s.cw + 1));
  ok(`${w} HMI body no overflow`, m.hmiSW <= m.hmiCW + 1);
}
{
  const t = data.twoSource || {};
  ok('two-source: HUD ok chip not green under root stale',
    !!t.hudChip && !GREEN.includes(t.hudChip));
  ok('two-source: HUD ODD chip not green', !!t.hudOdd && !GREEN.includes(t.hudOdd));
  ok('two-source: HMI ok chip not green', !!t.hmiChip && !GREEN.includes(t.hmiChip));
  ok('two-source: HMI TOR val not green', !!t.hmiTor && !GREEN.includes(t.hmiTor));
}
ok('no pageerror during layout render', (data.errors || []).length === 0);
if ((data.errors || []).length) console.log('  pageerrors: ' + data.errors.join(' | '));

done();
