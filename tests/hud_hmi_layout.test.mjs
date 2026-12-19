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

/* R4 静态反藏匿扫描：大小写不敏感 + 数值归一（0/0.0/.0/0%/00）
 * + CSS 转义 id 解码 + 父级/祖先选择器（.dh-lead/#drive-hud/body/*）
 * + display/visibility collapse/opacity/font-size/width/height/
 * transform scale/clip/clip-path/content-visibility 藏匿全挡。
 * 已知条件藏匿（#drive-hud.hidden 开关、game-hud 激活让位、
 * scene3d-fullpage）是产品功能不是藏匿，精确豁免。 */
const CRITICAL = ['dh-kmh', 'dh-risk', 'dh-odd', 'dh-gap', 'dh-ttc'];
const ANCESTORS = ['drive-hud', 'dh-speed', 'dh-main', 'dh-lead', 'dh-odd',
  'dh-col', 'dh-chips', 'dh-pedals', 'dh-pedal-group', 'dh-lead-grid',
  'dh-lead-head', 'dh-chip', 'dh-odd-items', 'dh-fresh'];
function cssUnescape(str) {
  return str.replace(/\\([0-9a-fA-F]{1,6})\s?/g,
      (_, h) => String.fromCodePoint(parseInt(h, 16)))
    .replace(/\\(.)/g, '$1');
}
function numVal(v) {
  const m = String(v).trim().match(/^([+-]?(?:\d+\.?\d*|\.\d+)(?:e[+-]?\d+)?)(%|px|em|rem|vh|vw)?$/i);
  return m ? parseFloat(m[1]) : null;
}
function selectorRelevant(selRaw) {
  const sel = cssUnescape(selRaw).trim().toLowerCase();
  if (!sel) return false;
  /* R5 豁免精确化：只豁免产品开关的精确形态，子串不豁免——
   * .hidden-foo / :not(.hidden) / .activex 都不许借豁免藏匿。 */
  const norm = sel.replace(/\s+/g, ' ').replace(/\s*([>+~])\s*/g, '$1');
  if (norm === '#drive-hud.hidden' || norm === '#game-hud.active~#drive-hud'
      || norm.startsWith('body.scene3d-fullpage ')
      || norm === 'body.scene3d-fullpage') return false;
  /* :not(...) 内是排除条件不是命中目标：.foo:not(#dh-kmh) 不藏
   * kmh；但 #dh-kmh:not(.x) 目标仍是 kmh（剥掉 :not 后命中）。 */
  const stripped = norm.replace(/:not\([^)]*\)/g, '');
  const compounds = stripped
    .replace(/~=/g, '\u0002').replace(/\*=/g, '\u0003')
    .replace(/\^=/g, '\u0004').replace(/\$=/g, '\u0005')
    .replace(/\|=/g, '\u0006')
    .split(/[\s>+~]+/).filter(Boolean);
  const target = compounds[compounds.length - 1] || '';
  const hits = (compound, names) => names.some((n) => {
    if (compound.includes('#' + n) || compound.includes('.' + n)) return true;
    /* 属性选择器：= 精确 / *= 子串 / ^= $= ~= |=，值可带引号；
     * 子串只要与关键名有包含关系（[id*=kmh]、[id*=dh-]）即命中。 */
    for (const m of compound.matchAll(/\[(id|class)([*^$~|]|[\u0002-\u0006])?[=\u0002-\u0006]?["']?([^"'\]]+)["']?\]/g)) {
      const val = m[3];
      if (['*', '^', '$', '\u0003', '\u0004', '\u0005'].includes(m[2])) {
        if (n.includes(val) || val.includes(n)) return true;
      } else if (val === n || val.split(/\s+/).includes(n)) return true;
    }
    return false;
  });
  if (hits(target, CRITICAL) || hits(target, ANCESTORS)) return true;
  if (target === '*' || target === 'body' || target === 'html'
      || target === ':root') return true;
  /* 祖先复合里出现关键 id（如 #dh-odd span）同样藏匿关键面 */
  return compounds.some((c) => hits(c, CRITICAL));
}
function declHides(body, vars) {
  const resolveVar = (v) => {
    const m = v.match(/^var\(\s*(--[\w-]+)\s*(?:,([\s\S]*))?\)$/);
    if (!m) return v;
    if (vars && vars[m[1]] !== undefined) return vars[m[1]];
    /* R5 var 缺失：无定义且无 fallback 的 var() 让声明失效，
     * 保守按藏匿挡（不许靠未定义变量绕过扫描）；有 fallback
     * 则按 fallback 值判。 */
    return m[2] !== undefined ? m[2].trim() : '__var_missing__';
  };
  const zeroish = (v) => {
    if (v === '__var_missing__') return true;
    /* calc(0) / calc(0px) / calc(0 * 1px) 等零表达式 */
    const calc = v.match(/^calc\(([\s\S]*)\)$/);
    if (calc) {
      const inner = calc[1].replace(/\s+/g, '');
      if (/^[+-]?0(\.0*)?(px|%|em|rem|vh|vw)?$/.test(inner)) return true;
      if (/^[+-]?0(\.0*)?\*/.test(inner) || /\*[+-]?0(\.0*)?$/.test(inner)) return true;
      return false;
    }
    return numVal(v) === 0;
  };
  for (const decl of body.split(';')) {
    const i = decl.indexOf(':');
    if (i < 0) continue;
    const prop = decl.slice(0, i).trim().toLowerCase();
    /* R5 ! important 带空格同样剥离 */
    const val = resolveVar(decl.slice(i + 1).trim().toLowerCase()
      .replace(/!\s*important\s*$/, '').trim());
    if (val === '__var_missing__'
        && ['display', 'visibility', 'opacity', 'color', 'filter',
          'font-size', 'width', 'max-width', 'height', 'max-height',
          'transform', 'scale', 'clip-path', 'content-visibility',
          'text-indent'].includes(prop)) return true;
    if (prop === 'display' && val === 'none') return true;
    if (prop === 'visibility' && (val === 'hidden' || val === 'collapse')) return true;
    if (prop === 'content-visibility' && val === 'hidden') return true;
    if (prop === 'opacity' && zeroish(val)) return true;
    /* R5 color transparent / alpha 0 */
    if (prop === 'color' && (val === 'transparent'
        || /^rgba?\([^)]*[,/]\s*0(\.0*)?\s*\)$/.test(val)
        || /^hsla?\([^)]*[,/]\s*0(\.0*)?\s*\)$/.test(val)
        || /^#[0-9a-f]{4}$/.test(val) && val.endsWith('0')
        || /^#[0-9a-f]{8}$/.test(val) && val.endsWith('00'))) return true;
    /* R5 filter opacity(0) */
    if (prop === 'filter' && /opacity\(\s*0(\.0*)?%?\s*\)/.test(val)) return true;
    /* R5 text-indent 大负值把文字推出视口 */
    if (prop === 'text-indent') {
      const n = numVal(val);
      if (n !== null && n <= -100) return true;
    }
    if (prop === 'scale') {
      if (val.split(/\s+/).some((t) => zeroish(t))) return true;
    }
    if (prop === 'font-size' && zeroish(val)) return true;
    if (['width', 'max-width', 'height', 'max-height'].includes(prop)
        && zeroish(val)) return true;
    if (prop === 'transform') {
      /* scale(1,0) 任一轴为 0 即藏匿 */
      const m = val.match(/scale[xy3d]*\(([^)]*)\)/);
      if (m && m[1].split(',').some((t) => zeroish(t.trim()))) return true;
      const mx = val.match(/matrix\(\s*([+-]?[\d.]+)\s*,\s*([+-]?[\d.]+)\s*,\s*([+-]?[\d.]+)\s*,\s*([+-]?[\d.]+)/);
      if (mx && parseFloat(mx[1]) === 0 && parseFloat(mx[4]) === 0) return true;
    }
    if (prop === 'clip-path') {
      if (/^(circle|ellipse)\(\s*0/.test(val)) return true;
      const ins = val.match(/inset\(([^)]*)\)/);
      if (ins && ins[1].split(/\s+/).some((t) => numVal(t) !== null
          && t.endsWith('%') && numVal(t) >= 50)) return true;
      if (/^polygon\(\s*0[^)]*\)$/.test(val)
          && !/[1-9]/.test(val.replace(/polygon|0/g, ''))) return true;
    }
    if (prop === 'clip' && /rect\(\s*0(px)?[\s,]+0(px)?[\s,]+0(px)?[\s,]+0(px)?\s*\)/.test(val)) return true;
  }
  return false;
}
function scanCss(css) {
  const bad = [];
  const clean = css.replace(/\/\*[\s\S]*?\*\//g, '');
  const vars = {};
  for (const m of clean.matchAll(/(--[\w-]+)\s*:\s*([^;}]+)/g)) {
    vars[m[1].toLowerCase()] = m[2].trim().toLowerCase();
  }
  for (const m of clean.matchAll(/([^{}]+)\{([^{}]*)\}/g)) {
    if (!declHides(m[2], vars)) continue;
    for (const sel of m[1].split(',')) {
      if (selectorRelevant(sel)) bad.push(sel.trim() + '{' + m[2].trim() + '}');
    }
  }
  return bad;
}
{
  const css = read('tools/flowboard/css/style.css')
    + read('tools/flowboard/css/hmi.css');
  const bad = scanCss(css);
  ok('R5 no hiding rule on critical/ancestor selectors', bad.length === 0);
  if (bad.length) console.log('  hiding rules: ' + bad.join(' | '));
  const counter = [
    '#dh-kmh{visibility:hidden!important}',
    '#drive-hud .dh-odd{opacity:0}',
    '@media (max-width:900px){#dh-risk{display:none}}',
    '#dh-kmh{opacity:0.0}', '#dh-kmh{opacity:.0}', '#dh-kmh{opacity:0%}',
    '#dh-kmh{DISPLAY:NONE}', '#dh-risk{VISIBILITY:COLLAPSE}',
    '.dh-lead{display:none}', '#drive-hud{opacity:.0}',
    '.dh-speed{visibility:collapse}', 'body{opacity:0}',
    '*{visibility:hidden}', '#dh-ttc{transform:scale(0)}',
    '#dh-ttc{transform:scaleX(.0)}', '#dh-gap{font-size:0}',
    '#dh-gap{font-size:0px}', '#dh-odd{clip-path:inset(50%)}',
    '#dh-odd{clip:rect(0,0,0,0)}', '#dh-kmh{width:0}',
    '#dh-kmh{max-width:0px}', '#dh-kmh{height:0.0}',
    '#\\64 h-kmh{display:none}', '.dh-pedals{opacity:00}',
    '#dh-risk{content-visibility:hidden}',
    '[id=dh-kmh]{display:none}', '[class~=dh-lead]{opacity:0}',
    '#dh-ttc{scale:0}', ':root{--hide:0} #dh-kmh{opacity:var(--hide)}',
    /* R5 反例：transparent/filter/text-indent/:not/子串豁免/
     * [id*=]/.dh-chip/calc0/var缺失/! important/scale(1,0)/转义属性 */
    '#dh-kmh{color:transparent}', '#dh-kmh{color:rgba(255,255,255,0)}',
    '#dh-risk{color:#ffffff00}', '#dh-kmh{filter:opacity(0)}',
    '#dh-kmh{text-indent:-9999px}', '#dh-kmh:not(.x){display:none}',
    '#dh-kmh.hidden-foo{display:none}', '#dh-kmh:not(.hidden){opacity:0}',
    '[id*=dh-kmh]{display:none}', '[id*=kmh]{opacity:0}',
    '[class*=dh-chip]{display:none}', '.dh-chip{display:none}',
    '#dh-kmh{width:calc(0px)}', '#dh-kmh{opacity:calc(0)}',
    '#dh-kmh{font-size:calc(0 * 1px)}', '#dh-kmh{opacity:var(--missing)}',
    '#dh-kmh{display:none ! important}', '#dh-kmh{opacity:0 !important}',
    '#dh-ttc{transform:scale(1,0)}', '#dh-ttc{scale:1 0}',
    '[id=\\64 h-kmh]{display:none}', '[id="dh-kmh"]{visibility:hidden}',
    '#drive-hud .dh-chip{opacity:0}',
  ];
  for (const c of counter) {
    ok('R5 scanner catches ' + c, scanCss(c).length === 1);
  }
  const benign = [
    '#dh-ttc{font-size:14px;opacity:.9}',
    '#dh-att{display:none}', '#drive-hud.hidden{display:none}',
    'body.scene3d-fullpage .ws-observe{display:none}',
    '#dh-kmh{width:100%;transform:translateX(-50%)}',
    '.dh-lead{min-width:0;opacity:.68}',
    /* R5 良性：:not 排除关键面、var 有 fallback、calc 非零 */
    '.foo:not(#dh-kmh){display:none}',
    '#dh-kmh{opacity:var(--missing,1)}',
    '#dh-kmh{width:calc(100% - 28px);color:#f0f6fc;filter:none}',
    '#dh-kmh{text-indent:0;transform:scale(1,1)}',
    '.dh-chip{font-size:11px;opacity:.9}',
  ];
  for (const c of benign) {
    ok('R5 scanner allows benign ' + c, scanCss(c).length === 0);
  }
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
    INJECT = 'async () => {\n      const panel = await import(\'/tools/flowboard/js/vis/hud/HmiPanel.js\');\n      const model = await import(\'/tools/flowboard/js/vis/hud/HmiModel.js\');\n      const cells = btoa(String.fromCharCode(...Array.from({length: 96}, () => 1)));\n      const topo = { metrics: {\n        scene: { ego: {x:0,y:0,heading:0,speed:33,vx:33,vy:0,pitch:0.1,roll:-0.05},\n          lane:{width:3.5,count:12}, weather:\'fog\', lighting:\'night\', visibility_m:80,\n          perception_entities:[{type:\'car\',x:140,y:0,vx:5,vy:0,length:4.6}],\n          trajectory_path:[[0,0,7],[15,1,7],[30,2,6],[45,2,6]] },\n        behavior:{state:\'EMERGENCY\',target_speed:33,committed_lane:0,target_lane:11,\n          route_lane_goal:11,lane_count:12,left_ok:true,right_ok:false,left_gap:306.24,right_gap:3.24},\n        control_debug:{mode:\'MRM\',speed:33,target_speed:33,throttle:1,brake:1,steer:-1.5},\n        planning_debug:{active_scenario:\'VALET_PARKING\',active_stage:\'PARK_OUT\',driver_mode:\'NOA:ACTIVE\'},\n        occupancy:{grid_w:12,grid_h:8,cells_b64:cells,occupied_cells:0,free_cells:96},\n        tor:{state:\'TOR_REQUESTED\',countdown_s:9.9},\n        odd:{in_odd:false,violations:[\'visibility\',\'loc_untrustworthy\',\'weather\'],visibility_m:80},\n        bev:{count:123}, l3_events:[\'mystery_event\'],\n      }};\n      window.__layoutTopo = topo;\n      panel.updateHmiPanel(document.getElementById(\'hmi-body\'),\n        model.buildHmiState(topo, \'live\'));\n      const set=(id,t,c,show)=>{const e=document.getElementById(id);\n        if(e){e.textContent=t; if(c)e.className=c; if(show)e.style.display=\'\';}};\n      set(\'dh-kmh\',\'252\'); set(\'dh-ms\',\'70.0 m/s\');\n      set(\'dh-target\',\'目标 252 km/h · 指令 252\');\n      set(\'dh-beh\',\'紧急\',\'dh-chip tone-bad\');\n      set(\'dh-ctl\',\'MRM 最小风险\',\'dh-chip tone-bad\');\n      set(\'dh-drv\',\'领航辅助·激活\',\'dh-chip dh-chip-dim dh-chip-secondary tone-info\',1);\n      set(\'dh-tor\',\'接管请求 (9.9s)\',\'dh-chip tone-bad\',1);\n      set(\'dh-incident\',\'未知关键事件\',\'dh-chip tone-warn\',1);\n      set(\'dh-tl\',\'信号 红 99s\',\'dh-chip tone-bad\',1);\n      set(\'dh-scenario-stage\',\'代客泊车 · 泊出\',\'dh-chip dh-chip-secondary tone-idle\',1);\n      set(\'dh-loc-mode\',\'GNSS 融合定位\',\'dh-chip tone-ok\',1);\n      set(\'dh-bev-count\',\'BEV: 123\',\'dh-chip dh-chip-dim tone-idle\',1);\n      set(\'dh-diag\',\'数据陈旧 1分51秒\',\'dh-diag-text tone-warn\');\n      set(\'dh-fresh\',\'最后已知 · 1分51秒\',\'dh-fresh tone-warn\',1);\n      set(\'dh-thr-val\',\'100%\'); set(\'dh-brk-val\',\'100%\');\n      set(\'dh-steer\',\'-86.0°\'); set(\'dh-att\',\'P +45.0° · R -45.0°\');\n      set(\'dh-mu\',\'μ=0.10\',\'dh-chip tone-warn\');\n      document.getElementById(\'dh-thr\').style.width=\'100%\';\n      document.getElementById(\'dh-brk\').style.width=\'100%\';\n      set(\'dh-risk\',\'碰撞风险\',\'dh-chip tone-bad\');\n      set(\'dh-src\',\'源: 感知\'); set(\'dh-gap\',\'123 m\');\n      set(\'dh-ttc\',\'>30 s\'); set(\'dh-lane\',\'L12/12\');\n      set(\'dh-odd\',\'超出 ODD\',\'dh-chip tone-bad\');\n      document.getElementById(\'dh-odd-items\').innerHTML =\n        \'<span class="tone-bad">能见度 80m</span><span class="tone-bad">定位不可信</span>\'\n        + \'<span class="tone-bad">天气超限</span><span class="tone-warn">夜间</span>\';\n      const hud=document.getElementById(\'drive-hud\');\n      hud.classList.remove(\'fresh-unknown\'); hud.classList.add(\'fresh-live\');\n    }'
    MEASURE = "() => {\n          const crit = {};\n          for (const id of ['dh-kmh','dh-risk','dh-odd','dh-gap','dh-ttc']) {\n            const e = document.getElementById(id);\n            if (!e) { crit[id] = null; continue; }\n            const b = e.getBoundingClientRect(); const cs = getComputedStyle(e);\n            let chainOpacity = 1, chainOk = true, node = e;\n            while (node && node !== document.body) {\n              const ncs = getComputedStyle(node);\n              chainOpacity *= parseFloat(ncs.opacity);\n              if (ncs.display === 'none' || ncs.visibility === 'hidden'\n                  || ncs.visibility === 'collapse'\n                  || parseFloat(ncs.fontSize) === 0\n                  || /rgba\\(\\s*\\d+,\\s*\\d+,\\s*\\d+,\\s*0\\s*\\)/.test(ncs.color || '')\n                  || /opacity\\(\\s*0\\s*\\)/.test(ncs.filter || '')\n                  || parseFloat(ncs.textIndent) <= -100\n                  || (ncs.clipPath && ncs.clipPath !== 'none'\n                    && /inset\\(\\s*(5\\d|[6-9]\\d|100)%/.test(ncs.clipPath))) chainOk = false;\n              const tm = /matrix\\(([\\d.e+-]+),\\s*([\\d.e+-]+),\\s*([\\d.e+-]+),\\s*([\\d.e+-]+)/.exec(ncs.transform || '');\n              if (tm && parseFloat(tm[1]) === 0 && parseFloat(tm[4]) === 0) chainOk = false;\n              node = node.parentElement;\n            }\n            crit[id] = {x:b.x,y:b.y,w:b.width,h:b.height,right:b.right,bottom:b.bottom,\n              display:cs.display, visibility:cs.visibility, color:cs.color, filter:cs.filter, clipPath:cs.clipPath,\n              opacity:parseFloat(cs.opacity), chainOpacity, chainOk,\n              text: e.textContent.trim()};\n          }\n          const r = (id) => { const e = document.getElementById(id);\n            if (!e) return null; const b = e.getBoundingClientRect();\n            return {x: b.x, y: b.y, w: b.width, h: b.height,\n              right: b.right, display: getComputedStyle(e).display}; };\n          const odd = document.querySelector('.dh-odd');\n          const oddR = odd ? odd.getBoundingClientRect() : null;\n          // 列内不重叠：HUD 可见叶元素两两 rect 交叠面积\n          const leaves = [...document.querySelectorAll(\n            '#drive-hud .dh-chip, #drive-hud .dh-pedal-label,'\n            + ' #drive-hud .dh-pedal-val, #drive-hud .dh-pedals .dh-bar,'\n            + ' #drive-hud #dh-steer, #drive-hud #dh-att,'\n            + ' #drive-hud .dh-lead-grid > *, #drive-hud .dh-odd-items span,'\n            + ' #drive-hud #dh-kmh, #drive-hud #dh-ms, #drive-hud #dh-target,'\n            + ' #drive-hud #dh-src')]\n            .filter(e => { const cs = getComputedStyle(e); const b = e.getBoundingClientRect();\n              return cs.display !== 'none' && cs.visibility !== 'hidden'\n                && parseFloat(cs.opacity) > 0 && b.width > 0 && b.height > 0; })\n            .map(e => ({id: e.id || e.className + ':' + e.textContent.slice(0,8),\n              b: e.getBoundingClientRect()}));\n          const overlaps = [];\n          for (let i = 0; i < leaves.length; i++) {\n            for (let j = i + 1; j < leaves.length; j++) {\n              const a = leaves[i].b, c = leaves[j].b;\n              const ox = Math.min(a.right, c.right) - Math.max(a.x, c.x);\n              const oy = Math.min(a.bottom, c.bottom) - Math.max(a.y, c.y);\n              if (ox > 1 && oy > 1 && ox * oy > 4) {\n                overlaps.push(leaves[i].id + ' x ' + leaves[j].id\n                  + ' ' + Math.round(ox) + 'x' + Math.round(oy));\n              }\n            }\n          }\n          const secs = [...document.querySelectorAll('.hmi-sec')].map(e =>\n            ({sw: e.scrollWidth, cw: e.clientWidth,\n              h: Math.round(e.getBoundingClientRect().height)}));\n          const banner = document.getElementById('hmi-alerts');\n          const bb = banner ? banner.getBoundingClientRect() : null;\n          const lanes = document.querySelectorAll('.hmi-lane-box');\n          return {\n            innerW: window.innerWidth, innerH: window.innerHeight,\n            docSW: document.documentElement.scrollWidth,\n            hud: r('drive-hud'), crit, overlaps,\n            odd: oddR ? {w: oddR.width, right: oddR.right,\n              display: getComputedStyle(odd).display} : null,\n            secs,\n            banner: bb ? {w: Math.round(bb.width), h: Math.round(bb.height)} : null,\n            hmiW: (document.getElementById('hmi-body')||{}).clientWidth,\n            laneBoxes: lanes.length,\n            laneTarget: lanes.length ? lanes[lanes.length-1].className : '',\n            hmiSW: (document.getElementById('hmi-body')||{}).scrollWidth,\n            hmiCW: (document.getElementById('hmi-body')||{}).clientWidth,\n            pedalStyle: (() => { const g = document.querySelector('.dh-pedal-group');\n              const bar = document.querySelector('.dh-pedal-group .dh-bar');\n              const fill = document.getElementById('dh-thr');\n              const brk = document.getElementById('dh-brk');\n              if (!g || !bar || !fill) return null;\n              return { groupBg: getComputedStyle(g).backgroundColor,\n                groupBorder: getComputedStyle(g).borderTopColor,\n                trackBg: getComputedStyle(bar).backgroundColor,\n                thrBg: getComputedStyle(fill).backgroundImage,\n                brkBg: brk ? getComputedStyle(brk).backgroundImage : '',\n                labelColor: getComputedStyle(g.querySelector('.dh-pedal-label')).color }; })(),\n            pedalGroups: [...document.querySelectorAll('.dh-pedal-group')]\n              .filter(g => getComputedStyle(g).display !== 'none')\n              .map(g => { const b = g.getBoundingClientRect();\n                return {x:b.x, right:b.right, y:b.y, bottom:b.bottom,\n                  text:g.textContent.trim()}; }),\n            diag: (() => { const e = document.getElementById('dh-diag');\n              if (!e) return null; const cs = getComputedStyle(e);\n              return {cls:e.className, font:parseFloat(cs.fontSize),\n                parent:e.parentElement ? e.parentElement.className : '',\n                text:e.textContent.trim(),\n                truncated: e.scrollWidth > e.clientWidth + 1}; })(),\n            fresh: (() => { const e = document.getElementById('dh-fresh');\n              if (!e) return null; const b = e.getBoundingClientRect();\n              return {text:e.textContent.trim(), w:b.width, h:b.height,\n                truncated: e.scrollWidth > e.clientWidth + 1}; })(),\n            secGaps: [...document.querySelectorAll('.hmi-sec')].map(sec => {\n              const kids = [...sec.children].filter(k => {\n                const b = k.getBoundingClientRect();\n                return getComputedStyle(k).display !== 'none' && b.height > 0; });\n              let maxGap = 0;\n              for (let i = 1; i < kids.length; i++) {\n                const gap = kids[i].getBoundingClientRect().top\n                  - kids[i-1].getBoundingClientRect().bottom;\n                if (gap > maxGap) maxGap = gap;\n              }\n              return Math.round(maxGap); }),\n            occCanvasH: Math.round((document.getElementById('hmi-occ-canvas')\n              || {getBoundingClientRect:()=>({height:0})})\n              .getBoundingClientRect().height),\n            trajCanvasH: Math.round((document.getElementById('hmi-traj-canvas')\n              || {getBoundingClientRect:()=>({height:0})})\n              .getBoundingClientRect().height),\n          };\n        }"
    pg.evaluate(INJECT)
    pg.wait_for_timeout(300)
    for w in (1920, 1440, 1180, 1024, 900, 768, 640, 480, 375):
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
      const risk = document.getElementById('dh-risk');
      const hrisk = document.getElementById('hmi-risk');
      return {
        hudChip: getComputedStyle(beh).color,
        hudOdd: getComputedStyle(oddChip).color,
        hmiChip: hmiColor, hmiTor: torColor,
        hudBehFont: parseFloat(getComputedStyle(beh).fontSize),
        hudRiskFont: risk ? parseFloat(getComputedStyle(risk).fontSize) : 0,
        hudBehOpacity: parseFloat(getComputedStyle(beh).opacity),
        hmiBehFont: hbeh ? parseFloat(getComputedStyle(hbeh).fontSize) : 0,
        hmiRiskFont: hrisk ? parseFloat(getComputedStyle(hrisk).fontSize) : 0,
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
for (const w of [1920, 1440, 1180, 1024, 900, 768, 640, 480, 375]) {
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
    ok(`${w} R4 #${id} ancestor chain visible + text non-empty`,
      !!c && c.chainOk && c.chainOpacity > 0 && !!c.text);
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
  ok(`${w} R4 pedal groups inseparable + separated`,
    (m.pedalGroups || []).length >= 2
    && m.pedalGroups[0].text.includes('油门')
    && m.pedalGroups[0].text.includes('100%')
    && m.pedalGroups[1].text.includes('制动')
    && (m.pedalGroups[1].y > m.pedalGroups[0].y + 4
      || m.pedalGroups[1].x - m.pedalGroups[0].right >= 6));
  ok(`${w} R4 diag secondary line not main chip`,
    !!m.diag && !m.diag.cls.includes('dh-chip')
    && m.diag.parent.includes('dh-diag-line') && m.diag.font <= 10
    && !m.diag.truncated);
  ok(`${w} R4 freshness age complete not truncated`,
    !!m.fresh && m.fresh.text.includes('1分51秒') && !m.fresh.truncated
    && m.fresh.h > 0);
  for (const id of CRITICAL) {
    const c = m.crit[id];
    ok(`${w} R5 #${id} computed color/filter/clip-path not hiding`,
      !!c && !/rgba\(\s*\d+,\s*\d+,\s*\d+,\s*0\s*\)/.test(c.color || '')
      && !/opacity\(\s*0\s*\)/.test(c.filter || '')
      && !(c.clipPath && c.clipPath !== 'none'
        && /inset\(\s*(5\d|[6-9]\d|100)%/.test(c.clipPath)));
  }
  ok(`${w} R5 pedal pill contrast track/fill/label distinct`,
    !!m.pedalStyle
    && m.pedalStyle.trackBg !== m.pedalStyle.groupBg
    && m.pedalStyle.groupBorder !== 'rgba(0, 0, 0, 0)'
    && m.pedalStyle.thrBg.includes('gradient')
    && m.pedalStyle.brkBg.includes('gradient')
    && m.pedalStyle.labelColor === 'rgb(219, 228, 238)');
}
{
  const m = data.widths['1920'];
  const hs = (m.secs || []).map((s) => s.h);
  ok(`1920 R5 HMI sections shrink to content (no stretch black-hole) hs=${hs.join('/')}`,
    hs.length === 4 && hs.every((h) => h > 0));
  ok(`1920 banner height follows content h=${m.banner && m.banner.h}`,
    !!m.banner && m.banner.h > 0 && m.banner.h <= 72);
  ok(`1920 R5 all-section internal gaps small gaps=${(m.secGaps || []).join('/')}`,
    (m.secGaps || []).length === 4 && m.secGaps.every((g) => g <= 20));
  ok(`1920 R4 occ/traj canvas enlarged occH=${m.occCanvasH} trajH=${m.trajCanvasH}`,
    m.occCanvasH >= 100 && m.trajCanvasH >= 100);
}
{
  const t = data.twoSource || {};
  ok('two-source: HUD ok chip not green under root stale',
    !!t.hudChip && !GREEN.includes(t.hudChip));
  ok('two-source: HUD ODD chip not green', !!t.hudOdd && !GREEN.includes(t.hudOdd));
  ok('two-source: HMI ok chip not green', !!t.hmiChip && !GREEN.includes(t.hmiChip));
  ok('two-source: HMI TOR val not green', !!t.hmiTor && !GREEN.includes(t.hmiTor));
  ok('R5 non-live hierarchy risk > behavior (HUD+HMI, not equal weight)',
    t.hudRiskFont > t.hudBehFont && t.hmiRiskFont > t.hmiBehFont
    && t.hudBehOpacity < 1);
}
ok('no pageerror during layout render', (data.errors || []).length === 0);
if ((data.errors || []).length) console.log('  pageerrors: ' + data.errors.join(' | '));

done();
