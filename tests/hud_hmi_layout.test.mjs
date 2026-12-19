/**
 * hud_hmi_layout.test.mjs — HUD/HMI 布局契约渲染级门禁（R2-12/13 + R3-G1）
 *
 * G1：关键元素 dh-kmh/risk/odd/gap/ttc 逐个 computed
 * display/visibility/opacity + rect 视口内；静态扫描挡
 * visibility/opacity/id 选择器 !important 藏匿反例（含扫描器自测）；
 * 最坏样本（长标签/大数值/多芯片/12 车道）真渲染，四宽测
 * 列内元素两两不重叠（900 踏板/ODD 压字回归）。
 * 双状态源不一致：body=live 而根节点 fresh-stale 时不裸报绿。
 * 无 playwright 环境直接 FAIL（不假装通过）。
 */
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { ok, done } from './test-utils.mjs';

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const read = (p) => fs.readFileSync(path.join(repo, p), 'utf8');

console.log('=== HUD/HMI layout contract (rendered, R3-G1) ===\n');

/* 静态反藏匿扫描：关键选择器 + display:none/visibility:hidden/opacity:0
 * （含 !important、id 选择器）一律违规。 */
const CRITICAL = ['dh-kmh', 'dh-risk', 'dh-odd', 'dh-gap', 'dh-ttc'];
function scanCss(css) {
  const bad = [];
  const clean = css.replace(/\/\*[\s\S]*?\*\//g, '');
  for (const m of clean.matchAll(/([^{}]+)\{([^{}]*)\}/g)) {
    const sel = m[1].trim(); const body = m[2];
    if (!CRITICAL.some((c) => sel.includes(c))) continue;
    if (/display\s*:\s*none/.test(body)
        || /visibility\s*:\s*hidden/.test(body)
        || /opacity\s*:\s*0(?![\d.])/.test(body)) bad.push(sel + '{' + body.trim() + '}');
  }
  return bad;
}
{
  const css = read('tools/flowboard/css/style.css')
    + read('tools/flowboard/css/hmi.css');
  const bad = scanCss(css);
  ok('G1 no hiding rule on critical dh-kmh/risk/odd/gap/ttc', bad.length === 0);
  if (bad.length) console.log('  hiding rules: ' + bad.join(' | '));
  ok('G1 scanner catches #dh-kmh visibility hidden !important',
    scanCss('#dh-kmh{visibility:hidden!important}').length === 1);
  ok('G1 scanner catches .dh-odd opacity 0',
    scanCss('#drive-hud .dh-odd{opacity:0}').length === 1);
  ok('G1 scanner catches #dh-risk display none',
    scanCss('@media (max-width:900px){#dh-risk{display:none}}').length === 1);
  ok('G1 scanner allows benign critical rule',
    scanCss('#dh-ttc{font-size:14px;opacity:.9}').length === 0);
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
    # 最坏样本：长标签 + 大数值 + 多芯片 + 12 车道 + 占用 0 栅格
    INJECT = 'async () => {\n      const panel = await import(\'/tools/flowboard/js/vis/hud/HmiPanel.js\');\n      const model = await import(\'/tools/flowboard/js/vis/hud/HmiModel.js\');\n      const cells = btoa(String.fromCharCode(...Array.from({length: 96}, () => 1)));\n      const topo = { metrics: {\n        scene: { ego: {x:0,y:0,heading:0,speed:33,vx:33,vy:0,pitch:0.1,roll:-0.05},\n          lane:{width:3.5,count:12}, weather:\'fog\', lighting:\'night\', visibility_m:80,\n          perception_entities:[{type:\'car\',x:140,y:0,vx:5,vy:0,length:4.6}],\n          trajectory_path:[[0,0,7],[15,1,7],[30,2,6],[45,2,6]] },\n        behavior:{state:\'EMERGENCY\',target_speed:33,committed_lane:0,target_lane:11,\n          route_lane_goal:11,lane_count:12,left_ok:true,right_ok:false,left_gap:306.24,right_gap:3.24},\n        control_debug:{mode:\'MRM\',speed:33,target_speed:33,throttle:1,brake:1,steer:-1.5},\n        planning_debug:{active_scenario:\'VALET_PARKING\',active_stage:\'PARK_OUT\',driver_mode:\'NOA:ACTIVE\'},\n        occupancy:{grid_w:12,grid_h:8,cells_b64:cells,occupied_cells:0,free_cells:96},\n        tor:{state:\'TOR_REQUESTED\',countdown_s:9.9},\n        odd:{in_odd:false,violations:[\'visibility\',\'loc_untrustworthy\',\'weather\'],visibility_m:80},\n        bev:{count:123}, l3_events:[\'mystery_event\'],\n      }};\n      window.__layoutTopo = topo;\n      panel.updateHmiPanel(document.getElementById(\'hmi-body\'),\n        model.buildHmiState(topo, \'live\'));\n      const set=(id,t,c,show)=>{const e=document.getElementById(id);\n        if(e){e.textContent=t; if(c)e.className=c; if(show)e.style.display=\'\';}};\n      set(\'dh-kmh\',\'252\'); set(\'dh-ms\',\'70.0 m/s\');\n      set(\'dh-target\',\'目标 252 km/h · 指令 252\');\n      set(\'dh-beh\',\'紧急\',\'dh-chip tone-bad\');\n      set(\'dh-ctl\',\'MRM 最小风险\',\'dh-chip tone-bad\');\n      set(\'dh-drv\',\'领航辅助·激活\',\'dh-chip dh-chip-dim dh-chip-secondary tone-info\',1);\n      set(\'dh-tor\',\'接管请求 (9.9s)\',\'dh-chip tone-bad\',1);\n      set(\'dh-incident\',\'未知关键事件\',\'dh-chip tone-warn\',1);\n      set(\'dh-tl\',\'信号 红 99s\',\'dh-chip tone-bad\',1);\n      set(\'dh-scenario-stage\',\'代客泊车 · 泊出\',\'dh-chip dh-chip-secondary tone-idle\',1);\n      set(\'dh-loc-mode\',\'GNSS 融合定位\',\'dh-chip tone-ok\',1);\n      set(\'dh-bev-count\',\'BEV: 123\',\'dh-chip dh-chip-dim tone-idle\',1);\n      set(\'dh-diag\',\'后端延迟 2.2s\',\'dh-chip tone-warn\');\n      set(\'dh-thr-val\',\'100%\'); set(\'dh-brk-val\',\'100%\');\n      set(\'dh-steer\',\'-86.0°\'); set(\'dh-att\',\'P +45.0° · R -45.0°\');\n      set(\'dh-mu\',\'μ=0.10\',\'dh-chip tone-warn\');\n      document.getElementById(\'dh-thr\').style.width=\'100%\';\n      document.getElementById(\'dh-brk\').style.width=\'100%\';\n      set(\'dh-risk\',\'碰撞风险\',\'dh-chip tone-bad\');\n      set(\'dh-src\',\'源: 感知\'); set(\'dh-gap\',\'123 m\');\n      set(\'dh-ttc\',\'>30 s\'); set(\'dh-lane\',\'L12/12\');\n      set(\'dh-odd\',\'超出 ODD\',\'dh-chip tone-bad\');\n      document.getElementById(\'dh-odd-items\').innerHTML =\n        \'<span class="tone-bad">能见度 80m</span><span class="tone-bad">定位不可信</span>\'\n        + \'<span class="tone-bad">天气超限</span><span class="tone-warn">夜间</span>\';\n      const hud=document.getElementById(\'drive-hud\');\n      hud.classList.remove(\'fresh-unknown\'); hud.classList.add(\'fresh-live\');\n    }'
    MEASURE = "() => {\n          const crit = {};\n          for (const id of ['dh-kmh','dh-risk','dh-odd','dh-gap','dh-ttc']) {\n            const e = document.getElementById(id);\n            if (!e) { crit[id] = null; continue; }\n            const b = e.getBoundingClientRect(); const cs = getComputedStyle(e);\n            crit[id] = {x:b.x,y:b.y,w:b.width,h:b.height,right:b.right,bottom:b.bottom,\n              display:cs.display, visibility:cs.visibility,\n              opacity:parseFloat(cs.opacity)};\n          }\n          const r = (id) => { const e = document.getElementById(id);\n            if (!e) return null; const b = e.getBoundingClientRect();\n            return {x: b.x, y: b.y, w: b.width, h: b.height,\n              right: b.right, display: getComputedStyle(e).display}; };\n          const odd = document.querySelector('.dh-odd');\n          const oddR = odd ? odd.getBoundingClientRect() : null;\n          // 列内不重叠：HUD 可见叶元素两两 rect 交叠面积\n          const leaves = [...document.querySelectorAll(\n            '#drive-hud .dh-chip, #drive-hud .dh-pedal-label,'\n            + ' #drive-hud .dh-pedal-val, #drive-hud .dh-pedals .dh-bar,'\n            + ' #drive-hud #dh-steer, #drive-hud #dh-att,'\n            + ' #drive-hud .dh-lead-grid > *, #drive-hud .dh-odd-items span,'\n            + ' #drive-hud #dh-kmh, #drive-hud #dh-ms, #drive-hud #dh-target,'\n            + ' #drive-hud #dh-src')]\n            .filter(e => { const cs = getComputedStyle(e); const b = e.getBoundingClientRect();\n              return cs.display !== 'none' && cs.visibility !== 'hidden'\n                && parseFloat(cs.opacity) > 0 && b.width > 0 && b.height > 0; })\n            .map(e => ({id: e.id || e.className + ':' + e.textContent.slice(0,8),\n              b: e.getBoundingClientRect()}));\n          const overlaps = [];\n          for (let i = 0; i < leaves.length; i++) {\n            for (let j = i + 1; j < leaves.length; j++) {\n              const a = leaves[i].b, c = leaves[j].b;\n              const ox = Math.min(a.right, c.right) - Math.max(a.x, c.x);\n              const oy = Math.min(a.bottom, c.bottom) - Math.max(a.y, c.y);\n              if (ox > 1 && oy > 1 && ox * oy > 4) {\n                overlaps.push(leaves[i].id + ' x ' + leaves[j].id\n                  + ' ' + Math.round(ox) + 'x' + Math.round(oy));\n              }\n            }\n          }\n          const secs = [...document.querySelectorAll('.hmi-sec')].map(e =>\n            ({sw: e.scrollWidth, cw: e.clientWidth,\n              h: Math.round(e.getBoundingClientRect().height)}));\n          const banner = document.getElementById('hmi-alerts');\n          const bb = banner ? banner.getBoundingClientRect() : null;\n          const lanes = document.querySelectorAll('.hmi-lane-box');\n          return {\n            innerW: window.innerWidth, innerH: window.innerHeight,\n            docSW: document.documentElement.scrollWidth,\n            hud: r('drive-hud'), crit, overlaps,\n            odd: oddR ? {w: oddR.width, right: oddR.right,\n              display: getComputedStyle(odd).display} : null,\n            secs,\n            banner: bb ? {w: Math.round(bb.width), h: Math.round(bb.height)} : null,\n            hmiW: (document.getElementById('hmi-body')||{}).clientWidth,\n            laneBoxes: lanes.length,\n            laneTarget: lanes.length ? lanes[lanes.length-1].className : '',\n            hmiSW: (document.getElementById('hmi-body')||{}).scrollWidth,\n            hmiCW: (document.getElementById('hmi-body')||{}).clientWidth,\n          };\n        }"
    pg.evaluate(INJECT)
    pg.wait_for_timeout(300)
    for w in (1920, 900, 640, 375):
        pg.set_viewport_size({"width": w, "height": 800})
        pg.wait_for_timeout(200)
        pg.evaluate("""() => {
          document.getElementById('drive-hud')
            .scrollIntoView({block:'center', behavior:'instant'});
        }""")
        pg.wait_for_timeout(250)
        # 注入+测量同一 evaluate，app 轮询无竞态窗口
        out["widths"][str(w)] = pg.evaluate(
            "async () => { await (" + INJECT + ")(); return (" + MEASURE + ")(); }")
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
  for (const id of CRITICAL) {
    const c = m.crit[id];
    ok(`${w} G1 #${id} computed visible + rect in viewport`,
      !!c && c.display !== 'none' && c.visibility !== 'hidden'
      && c.opacity > 0 && c.w > 0 && c.h > 0
      && c.x >= -1 && c.right <= w + 1 && c.y >= -1 && c.bottom <= m.innerH + 1);
    if (c && !(c.x >= -1 && c.right <= w + 1 && c.y >= -1 && c.bottom <= m.innerH + 1)) {
      console.log(`  #${id} rect x=${Math.round(c.x)} y=${Math.round(c.y)} `
        + `right=${Math.round(c.right)} bottom=${Math.round(c.bottom)} vh=${m.innerH}`);
    }
  }
  ok(`${w} no intra-HUD overlap (worst-case sample)`,
    (m.overlaps || []).length === 0);
  if ((m.overlaps || []).length) console.log('  overlaps: ' + m.overlaps.slice(0, 8).join(' | '));
  ok(`${w} HMI no section overflow`,
    m.secs.length === 4 && m.secs.every((s) => s.sw <= s.cw + 1));
  ok(`${w} HMI body no overflow`, m.hmiSW <= m.hmiCW + 1);
  ok(`${w} 12 lane boxes, target L12 highlighted`,
    m.laneBoxes === 12 && String(m.laneTarget).includes('is-target'));
}
{
  const m = data.widths['1920'];
  const hs = (m.secs || []).map((s) => s.h);
  ok(`1920 HMI four sections equal height (no black-hole stagger) hs=${hs.join('/')}`,
    hs.length === 4 && Math.max(...hs) - Math.min(...hs) <= 2);
  ok(`1920 banner height follows content h=${m.banner && m.banner.h}`,
    !!m.banner && m.banner.h > 0 && m.banner.h <= 72);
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
