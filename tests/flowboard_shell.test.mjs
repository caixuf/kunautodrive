/** flowboard_shell.test.mjs — F0-C2 布局/token + F0-C1 侧栏门禁（R1 强化）
 *
 * 1. token 单一真相源：生成物逐字一致；裸色扫描走 glob
 *    （css/*.css + *.html + js/**\/*.js，新文件默认入网），例外清单
 *    带归属组件与上限计数（超限即红）；正则含 hsl/hsla/oklch/命名色
 *    （transparent/currentColor 除外）。
 * 2. var() 引用 ⊆ 生成物定义（运行时变量 --dh-h 登记除外），死 token 为 0。
 * 3. 断点契约：css + html 内联 style 的 @media、JS 宽度比较都只能来自
 *    BREAKPOINTS（FOUC 预置脚本的 1100 单独校验等于 drawer）。
 * 4. 侧栏三态/rail 图标栏/抽屉焦点陷阱/五态 pill 真单源/连接过程态登记。
 * 5. 负例四绕过必须变红：hsl+命名色、var 拼写错、未扫描文件裸色、
 *    showcase 777px 媒体查询。
 *
 * 跑法：node tests/flowboard_shell.test.mjs
 */

import { readFileSync, readdirSync } from 'node:fs';
import { dirname, resolve, relative } from 'node:path';
import { fileURLToPath } from 'node:url';
import { ok, eq, done } from './test-utils.mjs';
import { UI, STATE, STAGE, BREAKPOINTS, LAYOUT, cssVariables } from '../tools/flowboard/js/vis/theme/tokens.js';
import {
  WORKSPACES, isWorkspace, sidebarModeForWidth, nextSidebarState,
  workspaceKeyTarget, freshnessPillClass, connectionPillClass,
  CONNECTION_PROCESS_STATES, STATS_DEFAULT_VISIBLE, shortRouteLabel,
} from '../tools/flowboard/js/shell.js';
import { STAGES, statusColor } from '../tools/flowboard/js/topology.js';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const read = (p) => readFileSync(resolve(ROOT, p), 'utf-8');

console.log('=== F0-C2/F0-C1 壳层门禁 ===\n');

// ── 扫描器（负例与正例共用同一实现）──
const NAMED_COLORS = (
  'aliceblue antiquewhite aqua aquamarine azure beige bisque black blanchedalmond blue blueviolet brown' +
  ' burlywood cadetblue chartreuse chocolate coral cornflowerblue cornsilk crimson cyan darkblue' +
  ' darkcyan darkgoldenrod darkgray darkgreen darkgrey darkkhaki darkmagenta darkolivegreen darkorange' +
  ' darkorchid darkred darksalmon darkseagreen darkslateblue darkslategray darkslategrey darkturquoise' +
  ' darkviolet deeppink deepskyblue dimgray dimgrey dodgerblue firebrick floralwhite forestgreen fuchsia' +
  ' gainsboro ghostwhite gold goldenrod gray green greenyellow grey honeydew hotpink indianred indigo' +
  ' ivory khaki lavender lavenderblush lawngreen lemonchiffon lightblue lightcoral lightcyan' +
  ' lightgoldenrodyellow lightgray lightgreen lightgrey lightpink lightsalmon lightseagreen lightskyblue' +
  ' lightslategray lightslategrey lightsteelblue lightyellow lime limegreen linen magenta maroon' +
  ' mediumaquamarine mediumblue mediumorchid mediumpurple mediumseagreen mediumslateblue' +
  ' mediumspringgreen mediumturquoise mediumvioletred midnightblue mintcream mistyrose moccasin' +
  ' navajowhite navy oldlace olive olivedrab orange orangered orchid palegoldenrod palegreen' +
  ' paleturquoise palevioletred papayawhip peachpuff peru pink plum powderblue purple rebeccapurple red' +
  ' rosybrown royalblue saddlebrown salmon sandybrown seagreen seashell sienna silver skyblue slateblue' +
  ' slategray slategrey snow springgreen steelblue tan teal thistle tomato turquoise violet wheat white' +
  ' whitesmoke yellow yellowgreen'
).split(' ');
const NAMED = NAMED_COLORS.join('|');
/* 剥注释：块注释 + HTML 注释 + 整行 // 注释（死 token/裸色统计不算注释里的词） */
function stripComments(src) {
  return src.replace(/\/\*[\s\S]*?\*\//g, '')
    .replace(/<!--[\s\S]*?-->/g, '')
    .replace(/^[ \t]*\/\/.*$/gm, '');
}
function stripBlockComments(src) { return stripComments(src); }
/* 声明值里的命名色独立词：简写（border:1px solid red）、渐变
 * （linear-gradient(red,blue)）、shadow（0 0 4px red）都抓；
 * var(--white)/url(...) 内的词不算，--accent-red 这类连字符名不算独立词。 */
const COLOR_PROPS = new Set(('color background background-color background-image border border-top border-right border-bottom border-left border-color border-top-color border-right-color border-bottom-color border-left-color outline outline-color box-shadow text-shadow fill stroke stop-color flood-color lighting-color caret-color accent-color text-decoration-color column-rule column-rule-color scrollbar-color backgroundColor borderColor borderTopColor borderRightColor borderBottomColor borderLeftColor outlineColor boxShadow textShadow fillStyle strokeStyle caretColor accentColor').split(' '));
function namedColorHits(src) {
  const hits = [];
  const declRe = /([A-Za-z-]+)\s*[:=]\s*([^;{}]+)/g;
  let m;
  while ((m = declRe.exec(src)) !== null) {
    if (!COLOR_PROPS.has(m[1])) continue;
    const value = m[2].replace(/var\([^)]*\)/g, '').replace(/url\([^)]*\)/g, '');
    const found = value.match(new RegExp(`(?<![\\w.-])(?:${NAMED})(?![\\w-])`, 'gi'));
    if (found) hits.push(...found);
  }
  const assignRe = new RegExp(`\\.(?:color|background|backgroundColor|fillStyle|strokeStyle|borderColor)\\s*=\\s*['"](?:${NAMED})['"]`, 'gi');
  hits.push(...(src.match(assignRe) || []));
  const stopRe = new RegExp(`addColorStop\\([^,]+,\\s*['"](?:${NAMED})['"]\\)`, 'gi');
  hits.push(...(src.match(stopRe) || []));
  const setPropRe = new RegExp(`setProperty\\(\\s*['"][a-z-]+['"]\\s*,\\s*['"][^'"]*?(?<![\\w.-])(?:${NAMED})(?![\\w-])`, 'gi');
  hits.push(...(src.match(setPropRe) || []));
  return hits;
}
function bareColorHits(src) {
  const s = stripComments(src);
  const hits = [];
  const patterns = [
    /#[0-9a-fA-F]{3,8}\b/g,
    /\brgba?\([^)]*\)/g,
    /\bhsla?\([^)]*\)/g,
    /\boklch\([^)]*\)/g,
    /\boklab\([^)]*\)/g,
    /\blab\([^)]*\)/g,
    /\blch\([^)]*\)/g,
    /\bhwb\([^)]*\)/g,
    /\bcolor\((?![^)]*var\()/g,
  ];
  for (const re of patterns) hits.push(...(s.match(re) || []));
  hits.push(...namedColorHits(s));
  return hits;
}
function isScannedPath(rel) {
  /* R2 glob 递归：css 子目录 css + 任意层 html/htm + js 子目录，
   * 新子目录文件默认入网（vendor 第三方除外，collect 时过滤） */
  return /^tools\/flowboard\/css\/.+\.css$/.test(rel)
    || /^tools\/flowboard\/.+\.html?$/.test(rel)
    || /^tools\/flowboard\/js\/.+\.m?js$/.test(rel);
}
function collectScannedFiles() {
  const base = resolve(ROOT, 'tools/flowboard');
  return readdirSync(base, { recursive: true })
    .map((p) => 'tools/flowboard/' + String(p).split('\\').join('/'))
    .filter((p) => !p.startsWith('tools/flowboard/vendor/'))
    .filter(isScannedPath)
    .sort();
}
/* var() 容空格、大小写敏感：var( --Accent ) 是未定义（定义全小写） */
function varRefs(src) {
  return [...src.matchAll(/var\(\s*(--[A-Za-z0-9-]+)/g)].map((m) => m[1]);
}
function undefinedVars(src, defined, runtimeVars) {
  return [...new Set(varRefs(src))]
    .filter((v) => !defined.has(v) && !runtimeVars.has(v));
}
function badMediaBreakpoints(src, bpValues) {
  const clean = stripComments(src);
  const preludes = [...clean.matchAll(/@(?:media|container)[^{]+/g)].map((m) => m[0]).join(' ');
  const bad = [];
  for (const m of preludes.matchAll(/max-(?:width|height):\s*(\d+)px/g)) {
    if (!bpValues.has(Number(m[1]))) bad.push(Number(m[1]));
  }
  for (const m of preludes.matchAll(/min-(?:width|height):\s*(\d+)px/g)) {
    if (!bpValues.has(Number(m[1]) - 1)) bad.push(Number(m[1]));
  }
  /* 区间语法：(width <= 777px) 是 max 口径，(width >= 1101px) 是 min 口径，
   * (777px >= width) 同 max，(1101px <= width) 同 min，(width: 777px) 精确须命中断点 */
  for (const m of preludes.matchAll(/(?:width|height)\s*(<=|<)\s*(\d+)px/g)) {
    if (!bpValues.has(Number(m[2]))) bad.push(Number(m[2]));
  }
  for (const m of preludes.matchAll(/(?:width|height)\s*(>=|>)\s*(\d+)px/g)) {
    if (!bpValues.has(Number(m[2]) - 1)) bad.push(Number(m[2]));
  }
  for (const m of preludes.matchAll(/(\d+)px\s*(>=|>)\s*(?:width|height)/g)) {
    if (!bpValues.has(Number(m[1]))) bad.push(Number(m[1]));
  }
  for (const m of preludes.matchAll(/(\d+)px\s*(<=|<)\s*(?:width|height)/g)) {
    if (!bpValues.has(Number(m[1]) - 1)) bad.push(Number(m[1]));
  }
  for (const m of preludes.matchAll(/(?:^|[\s(])(?:width|height):\s*(\d+)px/g)) {
    if (!bpValues.has(Number(m[1]))) bad.push(Number(m[1]));
  }
  return bad;
}
function badJsWidthComparisons(src) {
  const clean = stripComments(src);
  const hits = [];
  /* innerWidth/clientWidth 等与裸数值比较，两个方向都抓（777 >= innerWidth） */
  hits.push(...[...clean.matchAll(/\b(?:innerWidth|innerHeight|clientWidth|clientHeight)\s*(?:<=|>=|<|>)\s*(\d+)/g)].map((m) => m[0]));
  hits.push(...[...clean.matchAll(/(\d+)\s*(?:<=|>=|<|>)\s*(?:window\.)?(?:innerWidth|innerHeight|clientWidth|clientHeight)\b/g)].map((m) => m[0]));
  /* matchMedia 单/双/反引号 + 区间语法里的 px 数值 */
  for (const m of clean.matchAll(/matchMedia\(\s*(['"`])([^'"`]*)\1/g)) {
    for (const px of m[2].matchAll(/(\d+)px/g)) hits.push('matchMedia:' + px[1] + 'px');
  }
  return hits;
}

// ── 1. token 单源与防漂移 ──
eq('generated CSS 与 tokens.js 逐字一致（改 token 须重跑生成器）',
  read('tools/flowboard/css/tokens.generated.css'), cssVariables());
ok('generated CSS 带 DO NOT EDIT 头',
  read('tools/flowboard/css/tokens.generated.css').includes('DO NOT EDIT'));
ok('color-mix 最低版本口径写明（Chrome/Edge 111+）',
  read('tools/flowboard/js/vis/theme/tokens.js').includes('Chrome/Edge 111+'));

/* 例外清单：归属组件 + 上限计数。壳层文件不在清单内 = 零裸色；
 * V 面场景/纹理色登记在此，新增裸色超上限即红，逼走 token。 */
const COLOR_EXCEPTIONS = {
  'tools/flowboard/js/vis/theme/tokens.js': { owner: 'F0-C2 token 源本身', max: 120 },
  'tools/flowboard/css/tokens.generated.css': { owner: 'F0-C2 生成物', max: 108 },
  'tools/flowboard/js/vis/core/SkyEnv.js': { owner: 'V 天空渐变', max: 4 },
  'tools/flowboard/js/vis/utils/CanvasTextureFactory.js': { owner: 'V 纹理绘制', max: 44 },
  'tools/flowboard/js/vis/view/BuildingView.js': { owner: 'V 建筑', max: 5 },
  'tools/flowboard/js/vis/view/ConstructionView.js': { owner: 'V 施工区', max: 8 },
  'tools/flowboard/js/vis/view/EffectView.js': { owner: 'V 特效', max: 3 },
  'tools/flowboard/js/vis/view/GroundView.js': { owner: 'V 地面', max: 7 },
  'tools/flowboard/js/vis/view/PerceptionView.js': { owner: 'V 感知', max: 4 },
  'tools/flowboard/js/vis/view/RoadView.js': { owner: 'V 道路', max: 1 },
  'tools/flowboard/js/vis/view/TrafficLightView.js': { owner: 'V 信号灯', max: 3 },
  'tools/flowboard/js/vis/view/VehicleView.js': { owner: 'V 车辆', max: 30 },
  'tools/flowboard/js/vis/view/WorldPropsView.js': { owner: 'V 街道设施', max: 7 },
};
const scanned = collectScannedFiles();
ok(`裸色扫描 glob 递归覆盖 ${scanned.length} 文件（css/**/*.css + **/*.html/.htm + js/**/*.js）`,
  scanned.length >= 60
  && scanned.includes('tools/flowboard/js/vis/hud/HmiPanel.js')
  && scanned.includes('tools/flowboard/js/vis/MinimapHUD.js')
  && scanned.includes('tools/flowboard/su7_render_test.html'));
for (const f of scanned) {
  const hits = bareColorHits(read(f));
  const ex = COLOR_EXCEPTIONS[f];
  if (ex) ok(`例外 ${f}（${ex.owner}）裸色 ${hits.length} ≤ 上限 ${ex.max}`, hits.length <= ex.max);
  else ok(`零裸色值 ${f}（${hits.length} 处${hits.length ? ': ' + hits.slice(0, 3).join(' ') : ''}）`, hits.length === 0);
}
for (const f of Object.keys(COLOR_EXCEPTIONS)) {
  ok(`例外文件仍在扫描网内 ${f}`, scanned.includes(f));
}
ok('HmiPanel/MinimapHUD 已收敛读 token（无 RGB/hex 副本）',
  bareColorHits(read('tools/flowboard/js/vis/hud/HmiPanel.js')).length === 0
  && bareColorHits(read('tools/flowboard/js/vis/MinimapHUD.js')).length === 0
  && read('tools/flowboard/js/vis/hud/HmiPanel.js').includes('tokenRgba(UI.')
  && read('tools/flowboard/js/vis/MinimapHUD.js').includes('HUD.'));
ok('style.css 无自带 :root token 定义（D11 两处真相源清除）',
  !/:root\s*\{[^}]*--[a-z-]+:/.test(read('tools/flowboard/css/style.css')));
const indexHtml = read('tools/flowboard/index.html');
ok('index 先加载 tokens.generated.css 再加载 style.css',
  indexHtml.indexOf('tokens.generated.css') > 0 &&
  indexHtml.indexOf('tokens.generated.css') < indexHtml.indexOf('css/style.css'));
for (const page of ['tools/flowboard/showcase.html', 'tools/flowboard/map_preview.html']) {
  ok(`${page} 接入同一 token 源`, read(page).includes('css/tokens.generated.css'));
}

// ── 2. var() 引用 ⊆ 定义 + 死 token ──
const definedVars = new Set([...cssVariables().matchAll(/(--[a-z0-9-]+):/g)].map((m) => m[1]));
const RUNTIME_VARS = new Set(['--dh-h']); // app.js 实测 HUD 高度 setProperty
const usedVars = new Set();
for (const f of scanned) {
  if (f.endsWith('tokens.generated.css')) continue;
  const src = read(f);
  for (const v of varRefs(stripComments(src))) usedVars.add(v);
  const bad = undefinedVars(src, definedVars, RUNTIME_VARS);
  ok(`var() 引用均有定义 ${f}${bad.length ? ' 未定义: ' + bad.join(',') : ''}`, bad.length === 0);
}
const deadVars = [...definedVars].filter((v) => !usedVars.has(v));
ok(`死 token 为 0（${deadVars.length}${deadVars.length ? ': ' + deadVars.join(',') : ''}）`, deadVars.length === 0);
ok('STATE/STAGE/BREAKPOINTS 不生成死 CSS 变量',
  !cssVariables().includes('--state-') && !cssVariables().includes('--stage-')
  && !cssVariables().includes('--bp-'));

// ── 3. 五态/阶段色 ──
const five = ['live', 'stale', 'disconnected', 'unknown', 'demo'];
ok('五态色齐全且互不撞色',
  five.every((s) => /^#[0-9a-f]{6}$/.test(STATE[s])) &&
  new Set(five.map((s) => STATE[s])).size === 5);
eq('live 绿 = success', STATE.live, UI.success);
ok('stale 不绿', STATE.stale !== STATE.live);
for (const s of five) eq(`statusColor ${s} 读 STATE`, statusColor(true, s), STATE[s]);
eq('statusColor 离线恒红', statusColor(false, 'live'), STATE.offline);
eq('阶段色 7 层 + 未分组', Object.keys(STAGE).length, 8);
ok('topology STAGES 颜色全部读 STAGE token',
  STAGES.every((st) => st.color === STAGE[st.key]));

// ── 4. 断点契约（css + html 内联 + JS 宽度比较）──
const bpValues = new Set(Object.values(BREAKPOINTS));
for (const f of scanned.filter((x) => x.endsWith('.css') || x.endsWith('.html'))) {
  const bad = badMediaBreakpoints(read(f), bpValues);
  ok(`${f} @media 断点全部来自 BREAKPOINTS${bad.length ? ' 违规: ' + bad.join('/') : ''}`,
    bad.length === 0);
}
for (const f of scanned.filter((x) => /\.m?js$/.test(x))) {
  const bad = badJsWidthComparisons(read(f));
  ok(`${f} JS 宽度比较读 BREAKPOINTS（无裸数值）${bad.length ? ' 违规: ' + bad.join(' ') : ''}`,
    bad.length === 0);
}
eq('抽屉断点 1100（900×700 落抽屉态）', BREAKPOINTS.drawer, 1100);
ok('FOUC 预置脚本断点 = BREAKPOINTS.drawer 且 head 预置 data-sidebar',
  indexHtml.includes(`window.innerWidth<=${BREAKPOINTS.drawer}`)
  && indexHtml.indexOf('data-sidebar') < indexHtml.indexOf('css/style.css'));
ok('app.js 宽度比较读 BREAKPOINTS.compact',
  read('tools/flowboard/js/app.js').includes('window.innerWidth <= BREAKPOINTS.compact'));
ok('布局尺寸 token 齐全',
  ['sidebarWidth', 'sidebarRailWidth', 'sidebarDrawerWidth'].every((k) => LAYOUT[k]));

// ── 5. 侧栏三态纯逻辑 ──
eq('1920 默认展开', sidebarModeForWidth(1920, false), 'expanded');
eq('1920 折叠偏好窄栏', sidebarModeForWidth(1920, true), 'rail');
eq('1101 展开', sidebarModeForWidth(1101, false), 'expanded');
eq('1100 抽屉', sidebarModeForWidth(1100, false), 'drawer');
eq('900×700 抽屉（D7）', sidebarModeForWidth(900, false), 'drawer');
eq('900 折叠偏好不影响抽屉', sidebarModeForWidth(900, true), 'drawer');
eq('非法宽度按抽屉（不挤主区）', sidebarModeForWidth(NaN, false), 'drawer');

let s = nextSidebarState({ collapsed: false, drawerOpen: false }, 'toggle', 900);
ok('小窗 toggle 开抽屉且不动宽屏偏好', s.drawerOpen === true && s.collapsed === false && s.mode === 'drawer');
s = nextSidebarState(s, 'toggle', 900);
ok('小窗再 toggle 关抽屉', s.drawerOpen === false);
s = nextSidebarState({ collapsed: false, drawerOpen: true }, 'close-drawer', 900);
ok('close-drawer 只关抽屉', s.drawerOpen === false && s.collapsed === false);
s = nextSidebarState({ collapsed: false, drawerOpen: false }, 'toggle', 1920);
ok('宽屏 toggle 折叠成窄栏', s.collapsed === true && s.mode === 'rail');
s = nextSidebarState(s, 'toggle', 1920);
ok('宽屏再 toggle 展开', s.collapsed === false && s.mode === 'expanded');

// ── 6. 工作区键盘与五态 pill 真单源 ──
eq('四工作区', WORKSPACES.map((w) => w.id).join(','), 'observe,analyze,operate,perf');
ok('isWorkspace 拒非法', isWorkspace('observe') && !isWorkspace('nope'));
eq('ArrowRight 前进', workspaceKeyTarget('observe', 'ArrowRight'), 'analyze');
eq('ArrowRight 末尾回绕', workspaceKeyTarget('perf', 'ArrowRight'), 'observe');
eq('ArrowLeft 开头回绕', workspaceKeyTarget('observe', 'ArrowLeft'), 'perf');
eq('Home/End', workspaceKeyTarget('analyze', 'Home') + '/' + workspaceKeyTarget('analyze', 'End'), 'observe/perf');
eq('非导航键 null', workspaceKeyTarget('observe', 'x'), null);
eq('非法当前 null', workspaceKeyTarget('nope', 'ArrowRight'), null);
eq('pill 五态映射（shell 单源）',
  five.map(freshnessPillClass).join(','), 'live,warn,disconnected,unknown,demo');
eq('pill 非法输入按 unknown 不报绿', freshnessPillClass('whatever'), 'unknown');
eq('连接过程态登记映射',
  ['connecting', 'retrying', 'reconnecting', 'offline'].map(connectionPillClass).join(','),
  'warn,warn,disconnected,dead');
ok('连接过程态登记表齐全', Object.keys(CONNECTION_PROCESS_STATES).length === 4);
const appJs = read('tools/flowboard/js/app.js');
ok('app 五态走 freshnessPillClass（无硬编码 pill 映射双源）',
  appJs.includes('freshnessPillClass(state)')
  && !/setConnStatus\('(live|warn|disconnected|demo|unknown|dead)'/.test(appJs)
  && five.every((st) => appJs.includes(`setFreshnessPill('${st}'`)));
ok('app 连接过程态走 connectionPillClass',
  appJs.includes('connectionPillClass(processState)')
  && ['connecting', 'retrying', 'reconnecting', 'offline']
    .every((st) => appJs.includes(`setConnectionPill('${st}'`)));

// ── 7. 布局/D5/D3/aria/rail/陷阱源码契约 ──
const css = read('tools/flowboard/css/style.css');
ok('D7：无 body 纵向堆叠侧栏规则', !/body\{flex-direction:column\}/.test(css));
ok('抽屉离屏 + 打开滑入',
  css.includes('transform:translateX(-105%)') && css.includes('body.drawer-open #sidebar'));
ok('侧栏宽读 token', css.includes('width:var(--sidebar-width)'));
ok('主区 min-width:0 防溢出', /#main\{[^}]*min-width:0/.test(css));
ok('焦点可见 outline', css.includes(':focus-visible{outline:2px solid var(--accent)'));
ok('抽屉关闭/菜单钮程序化焦点环',
  css.includes('#sidebar-close:focus,#sidebar-toggle:focus{outline:2px solid var(--accent)'));
ok('hover 反馈（ws-btn/sidebar-link）',
  css.includes('.ws-btn:hover') && css.includes('.sidebar-link:hover'));
ok('大卡去 hover 上浮', !/\.card:hover\{[^}]*translateY/.test(css));
ok('aurora 静止降强（无 animation）', !css.includes('animation:auroraShift'));
ok('primary 分级 R2（一屏 ≤1 渐变 + ≤1 实蓝，primary-soft 淡色不计实蓝）',
  css.includes('button.primary-soft{background:color-mix(in srgb,var(--accent-strong) 20%,transparent)')
  && !css.includes('button.primary-soft{background:var(--accent-strong)')
  && (indexHtml.match(/class="primary"/g) || []).length === 1
  && indexHtml.includes('class="primary" style="width:100%;margin-top:7px"')
  && css.includes('.ws-btn.active{\n  color:var(--white);background:var(--accent-strong);')
  && !css.includes('.perf-tab.active{background:var(--accent-strong)')
  && !css.includes('#game-toggle{position:absolute;left:14px;top:14px;z-index:30;background:var(--accent-strong)'));
ok('void 真销 R2（无 shell-grow 拉伸空壳，运维/性能真实速览填充）',
  !css.includes('.shell-grow{') && !indexHtml.includes('shell-grow')
  && css.includes('.shell-empty{')
  && ['ops-tile-train-state', 'ops-tile-recent-models', 'ops-tile-bag-log',
      'perf-sum-cpu', 'perf-sum-top', 'perf-pcpu-caption']
    .every((id) => indexHtml.includes(`id="${id}"`))
  && appJs.includes('drawPerfEmptyState') && appJs.includes('_syncPerfSummary'));
ok('层级对比（卡头升档 + 卡边框/底分离）',
  css.includes('.card-header h2{font-size:var(--font-md);font-weight:700;color:var(--text-strong)')
  && css.includes('border:1px solid var(--border-soft)') && css.includes('var(--surface-card-top)'));
ok('小窗 tabs 不淡激活 tab（无 mask 渐隐，激活滚入可视 + 箭头）',
  !css.includes('mask-image:linear-gradient(90deg') && indexHtml.includes('ws-scroll-hint')
  && appJs.includes("scrollIntoView({ block: 'nearest', inline: 'nearest' })"));
ok('侧栏滚动 affordance（可见滚动条）',
  css.includes('scrollbar-width:thin') && css.includes('::-webkit-scrollbar{width:8px'));
ok('reduced-motion 降级', css.includes('prefers-reduced-motion'));

ok('D5：侧栏训练/运维收敛为一个入口段', indexHtml.includes('id="ops-entry"'));
ok('D5：旧双卡已删', !indexHtml.includes('id="training-card"') && !indexHtml.includes('id="ops-card"'));
ok('D5：侧栏不再直开训练/运维模态（本体在运维工作台）',
  !indexHtml.split('id="bus-card"')[0].includes('openTrainingModal()') &&
  indexHtml.includes('flowboard.gotoOperate()'));
ok('独立页入口（展厅/地图预览）',
  indexHtml.includes('showcase.html') && indexHtml.includes('map_preview.html'));
ok('状态速览 id 保留（train/ops 状态仍更新）',
  ['train-status', 'train-model', 'ops-bag-state', 'ops-learning-state']
    .every((id) => indexHtml.includes(`id="${id}"`)));

eq('D3：FPS 默认不显示（纯逻辑）', STATS_DEFAULT_VISIBLE, false);
const statsView = read('tools/flowboard/js/vis/view/StatsView.js');
ok('D3：StatsView 默认 display:none + 隐藏跳 DOM 写',
  statsView.includes("container.style.display = 'none'")
  && statsView.includes('if (!visible) return;'));
ok('StatsView 不透明底+右下避拓扑+可拖可钉（R2）',
  css.includes('#stats-view{position:fixed;bottom:18px;right:20px')
  && css.includes('background:var(--bg-raised);border:1px solid var(--border)')
  && css.includes('#stats-view .stats-label{color:var(--text-soft)}')
  && statsView.includes('stats-pin') && statsView.includes('pointerdown'));
ok('StatsView 中性 token 面板（无彩虹行色）',
  css.includes('#stats-view .stats-value{color:var(--text-strong)')
  && !statsView.includes('UI.accentSoft') && !statsView.includes('UI.violet'));
ok('D3：顶栏 FPS 钮 aria-pressed 初始 false',
  indexHtml.includes('id="stats-toggle"') && indexHtml.includes('aria-pressed="false"'));
ok('StatsView 无实例钮有反馈（togglePerfOverlay 返回 null + toast）',
  read('tools/flowboard/js/vis/main.js').includes('if (!_statsView) return null;')
  && appJs.includes('3D 性能面板尚未初始化'));

ok('rail 全高构图（底部锚定+文字标签+状态形状冗余）',
  indexHtml.includes('id="rail-nav"') && indexHtml.includes('rail-spacer')
  && indexHtml.includes('id="rail-status-text"') && indexHtml.includes('rail-label')
  && css.includes('html[data-sidebar="rail"] #rail-nav{display:flex;flex-direction:column;align-items:center;gap:var(--space-2);margin-top:var(--space-2);flex:1;width:100%}')
  && css.includes('.rail-dot.pill-warn{border-radius:2px;transform:rotate(45deg)}')
  && css.includes('clip-path:polygon(50% 0,100% 100%,0 100%)')
  && appJs.includes('rail-status-text'));
ok('rail 不再整栏 inert（图标栏可达）',
  appJs.includes('sidebar.inert = drawerClosed;'));
ok('路线下拉闭合态短文案整行可读（全文 title/help）',
  shortRouteLabel('OSM 主线（最长连接道路链，21 段）') === 'OSM 主线 · 21段'
  && shortRouteLabel('上匝道（草稿）', true) === '上匝道 · 草稿'
  && appJs.includes('opt.textContent = shortRouteLabel(item.name, item.draft)')
  && appJs.includes('route.title ='));
ok('服务地址可见标签', indexHtml.includes('<label class="field-label" for="url">监控服务地址</label>'));
ok('pill 与详情年龄去重（pill 不带年龄）',
  appJs.includes("setFreshnessPill('stale', '● 数据陈旧')"));
ok('抽屉焦点陷阱（main inert + Tab 循环）',
  appJs.includes('main.inert = drawerOpen;')
  && appJs.includes("e.key !== 'Tab'") && appJs.includes('closeSidebarDrawer()'));
ok('resize 跨断点焦点迁移', appJs.includes('resize 跨断点焦点迁移'));
ok('工作区导航降级为导航组（aria-current，无假 tablist）',
  indexHtml.includes('role="group" aria-label="工作区导航"')
  && !indexHtml.includes('role="tablist"') && appJs.includes("setAttribute('aria-current', 'page')"));
ok('live region 只留一处（freshness-detail）',
  (indexHtml.match(/role="status"|aria-live/g) || []).length === 1
  && indexHtml.includes('id="freshness-detail" class="freshness-detail" role="status"'));
ok('renderModelList DOM 化（textContent+事件绑定，无 onclick 拼名）',
  appJs.includes("nameEl.textContent = m.name")
  && appJs.includes("btn.addEventListener('click', function() { promoteTrainingModel(m.name); })")
  && !appJs.includes("promoteTrainingModel(\\''+m.name"));
ok('localStorage 失败 console.warn（lsGet/lsSet 单入口）',
  appJs.includes("console.warn('[flowboard] localStorage 读取失败'")
  && appJs.includes("console.warn('[flowboard] localStorage 写入失败'")
  && (appJs.match(/localStorage\.(get|set)Item/g) || []).length === 2);
ok('app 同步镜像 pill 与 rail 状态点',
  appJs.includes('conn-dot-mini') && appJs.includes('rail-dot'));
ok('app 抽屉 inert 防焦点落入离屏控件', appJs.includes('sidebar.inert'));
ok('unknown pill 不被连接过程 pill 覆盖（五态三处同口径）',
  appJs.includes("if (!_freshnessResult) {\n    setConnectionPill('connecting','● 连接中...');")
  && appJs.includes("if (!_freshnessResult) {\n      setConnectionPill('connecting','● 连接中 · 校验数据');")
  && appJs.includes("setFreshnessPill('unknown', '● 校验数据中')"));
ok('初始 pill 与 connecting 口径一致（warn，非 dead/unknown）',
  indexHtml.includes('id="conn-dot" class="pill pill-warn"')
  && indexHtml.includes('id="conn-dot-mini" class="pill pill-warn conn-mini"')
  && connectionPillClass('connecting') === 'warn');
ok('抽屉 toggle 不写折叠偏好（仅宽屏切换持久化）',
  appJs.includes("if (sidebarModeForWidth(window.innerWidth, _sidebarState.collapsed) !== 'drawer') {\n    lsSet('flowboard_sidebar_collapsed'"));
ok('侧栏滚动条可见 affordance（thumb 强对比）',
  css.includes('#sidebar::-webkit-scrollbar-thumb{background:var(--text-faint)')
  && css.includes('scrollbar-color:var(--text-faint) var(--bg-inset)'));
ok('训练/运维速览在服务地址之前（首屏不截断）',
  indexHtml.indexOf('id="ops-entry"') < indexHtml.indexOf('for="url"'));

// ── 8. 负例四绕过必须变红 ──
ok('负例1：hsl + 命名色被裸色扫描抓到',
  bareColorHits('.x{color:hsl(120,50%,50%);background:red}').length >= 2
  && bareColorHits("el.style.color = 'red'; ctx.fillStyle = 'blue';").length >= 2
  && bareColorHits('.x{color:oklch(0.7 0.1 20)}').length >= 1);
ok('负例1b：transparent/currentColor 不误报',
  bareColorHits('.x{color:currentColor;background:transparent;border-color:transparent}').length === 0);
ok('负例2：var 拼写错被未定义校验抓到',
  undefinedVars('.x{color:var(--accnet)}', definedVars, RUNTIME_VARS).join(',') === '--accnet');
ok('负例3：新文件默认入网（vis/hud 新文件裸色必红）',
  isScannedPath('tools/flowboard/js/vis/hud/NewThing.js')
  && isScannedPath('tools/flowboard/css/new.css')
  && isScannedPath('tools/flowboard/newpage.html')
  && bareColorHits("ctx.fillStyle = '#ff0000';").length === 1);
ok('负例4：showcase 777px 媒体查询被断点契约抓到',
  badMediaBreakpoints('@media (max-width:777px){.x{display:none}}', bpValues).join(',') === '777'
  && badJsWidthComparisons('if (window.innerWidth <= 777) {}').length === 1);
ok('负例5：命名色简写/渐变/shadow 独立词全抓（148 全表）',
  NAMED_COLORS.length === 148 && NAMED_COLORS.includes('rebeccapurple')
  && NAMED_COLORS.includes('lightgoldenrodyellow') && NAMED_COLORS.includes('darkslategrey')
  && bareColorHits('.x{border:1px solid red}').length >= 1
  && bareColorHits('.x{background:linear-gradient(135deg,red,blue)}').length >= 2
  && bareColorHits('.x{box-shadow:0 0 4px crimson}').length >= 1
  && bareColorHits(".x{background:'linear-gradient(red, blue)'}").length >= 2
  && bareColorHits('.x{color:var(--white);border:1px solid var(--accent-red)}').length === 0
  && bareColorHits('ctx.fillStyle = UI.white; x = MARKING.yellow.color;').length === 0);
ok('负例6：lab/lch/hwb/color() 裸色被抓，color-mix token 不误报',
  bareColorHits('.x{color:lab(50% 20 -30)}').length >= 1
  && bareColorHits('.x{color:lch(50% 30 120)}').length >= 1
  && bareColorHits('.x{color:hwb(120 0% 0%)}').length >= 1
  && bareColorHits('.x{color:color(display-p3 1 0 0)}').length >= 1
  && bareColorHits('.x{background:color-mix(in srgb,var(--accent) 20%,transparent)}').length === 0);
ok('负例7：glob 递归新子目录 css/html/htm 入网',
  isScannedPath('tools/flowboard/css/sub/new.css')
  && isScannedPath('tools/flowboard/pages/new.html')
  && isScannedPath('tools/flowboard/pages/legacy.htm')
  && !isScannedPath('tools/flowboard/js/vis/view/Thing.png'));
ok('负例8：var 空格容忍 + 大小写敏感',
  undefinedVars('.x{color:var( --accnet )}', definedVars, RUNTIME_VARS).join(',') === '--accnet'
  && undefinedVars('.x{color:var(--Accent)}', definedVars, RUNTIME_VARS).join(',') === '--Accent'
  && undefinedVars('.x{color:var( --accent )}', definedVars, RUNTIME_VARS).length === 0);
ok('负例9：断点区间语法/@container/clientWidth/反引号/反向比较全抓',
  badMediaBreakpoints('@media (width <= 777px){.x{}}', bpValues).join(',') === '777'
  && badMediaBreakpoints('@media (777px >= width){.x{}}', bpValues).join(',') === '777'
  && badMediaBreakpoints('@container (max-width:777px){.x{}}', bpValues).join(',') === '777'
  && badMediaBreakpoints('@media (width <= 1100px){.x{}}', bpValues).length === 0
  && badJsWidthComparisons('if (el.clientWidth <= 777) {}').length === 1
  && badJsWidthComparisons('if (777 >= window.innerWidth) {}').length === 1
  && badJsWidthComparisons('matchMedia(`(max-width: 777px)`)').length === 1
  && badJsWidthComparisons("matchMedia('(width <= 777px)')").length === 1);
ok('负例10：注释里的 var/命名色不算使用（死 token 剥注释）',
  varRefs(stripComments('/* var(--accent) */ .x{color:var(--warn)}')).join(',') === '--warn'
  && bareColorHits('/* .x{color:red} */ .y{color:var(--accent)}').length === 0);

done();
