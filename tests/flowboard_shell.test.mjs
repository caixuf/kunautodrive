/** flowboard_shell.test.mjs — F0-C2 布局/token + F0-C1 侧栏门禁
 *
 * 1. token 单一真相源：tokens.generated.css 与 tokens.js cssVariables()
 *    逐字一致（漂移即红）；壳层文件零裸色值（hex/rgba 只许在 token 源
 *    与生成物里）；style.css 不再自带 :root token 定义（D11）。
 * 2. 五态色/阶段色单处定义且互不撞色，topology 消费同一份。
 * 3. 断点契约：CSS 媒体查询数值只能来自 BREAKPOINTS（或 bp+1 的 min）。
 * 4. 侧栏三态纯逻辑：宽屏展开/窄栏、≤1100 抽屉（900×700 主区全宽，
 *    D7 不再顶部堆叠）、toggle 不串偏好、键盘 tab 导航。
 * 5. D5 侧栏收敛 / D3 FPS 默认收起 / aria 契约（源码级）。
 *
 * 跑法：node tests/flowboard_shell.test.mjs
 */

import { readFileSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { ok, eq, done } from './test-utils.mjs';
import { UI, STATE, STAGE, BREAKPOINTS, LAYOUT, cssVariables } from '../tools/flowboard/js/vis/theme/tokens.js';
import {
  WORKSPACES, isWorkspace, sidebarModeForWidth, nextSidebarState,
  workspaceKeyTarget, freshnessPillClass, STATS_DEFAULT_VISIBLE,
} from '../tools/flowboard/js/shell.js';
import { STAGES, statusColor } from '../tools/flowboard/js/topology.js';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const read = (p) => readFileSync(resolve(ROOT, p), 'utf-8');

console.log('=== F0-C2/F0-C1 壳层门禁 ===\n');

// ── 1. token 单源与防漂移 ──
eq('generated CSS 与 tokens.js 逐字一致（改 token 须重跑生成器）',
  read('tools/flowboard/css/tokens.generated.css'), cssVariables());
ok('generated CSS 带 DO NOT EDIT 头',
  read('tools/flowboard/css/tokens.generated.css').includes('DO NOT EDIT'));

const SHELL_FILES = [
  'tools/flowboard/css/style.css',
  'tools/flowboard/css/hmi.css',
  'tools/flowboard/index.html',
  'tools/flowboard/showcase.html',
  'tools/flowboard/map_preview.html',
  'tools/flowboard/js/app.js',
  'tools/flowboard/js/shell.js',
  'tools/flowboard/js/topology.js',
  'tools/flowboard/js/charts.js',
  'tools/flowboard/js/vis/main.js',
  'tools/flowboard/js/vis/view/StatsView.js',
];
const HARDCODED = /#[0-9a-fA-F]{3,8}\b|rgba?\([^)]*\)/;
for (const f of SHELL_FILES) {
  const hits = read(f).match(new RegExp(HARDCODED, 'g')) || [];
  ok(`壳层零裸色值 ${f}（${hits.length} 处）`, hits.length === 0);
}
ok('style.css 无自带 :root token 定义（D11 两处真相源清除）',
  !/:root\s*\{[^}]*--[a-z-]+:/.test(read('tools/flowboard/css/style.css')));
const indexHtml = read('tools/flowboard/index.html');
ok('index 先加载 tokens.generated.css 再加载 style.css',
  indexHtml.indexOf('tokens.generated.css') > 0 &&
  indexHtml.indexOf('tokens.generated.css') < indexHtml.indexOf('css/style.css'));
for (const page of ['tools/flowboard/showcase.html', 'tools/flowboard/map_preview.html']) {
  ok(`${page} 接入同一 token 源`, read(page).includes('css/tokens.generated.css'));
}

// ── 2. 五态/阶段色 ──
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

// ── 3. 断点契约 ──
const bpValues = new Set(Object.values(BREAKPOINTS));
for (const f of ['tools/flowboard/css/style.css', 'tools/flowboard/css/hmi.css']) {
  const css = read(f);
  const media = [...css.matchAll(/@media[^{]+/g)].map((m) => m[0]).join(' ');
  const maxes = [...media.matchAll(/max-(?:width|height):(\d+)px/g)].map((m) => Number(m[1]));
  const mins = [...media.matchAll(/min-width:(\d+)px/g)].map((m) => Number(m[1]));
  ok(`${f} max 断点全部来自 BREAKPOINTS（${[...new Set(maxes)].join('/')}）`,
    maxes.every((v) => bpValues.has(v)));
  ok(`${f} min 断点全部为 bp+1（${[...new Set(mins)].join('/')}）`,
    mins.every((v) => bpValues.has(v - 1)));
}
eq('抽屉断点 1100（900×700 落抽屉态）', BREAKPOINTS.drawer, 1100);
ok('布局尺寸 token 齐全',
  ['sidebarWidth', 'sidebarRailWidth', 'sidebarDrawerWidth'].every((k) => LAYOUT[k]));

// ── 4. 侧栏三态纯逻辑 ──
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

// ── 5. 工作区键盘与五态 pill ──
eq('四工作区', WORKSPACES.map((w) => w.id).join(','), 'observe,analyze,operate,perf');
ok('isWorkspace 拒非法', isWorkspace('observe') && !isWorkspace('nope'));
eq('ArrowRight 前进', workspaceKeyTarget('observe', 'ArrowRight'), 'analyze');
eq('ArrowRight 末尾回绕', workspaceKeyTarget('perf', 'ArrowRight'), 'observe');
eq('ArrowLeft 开头回绕', workspaceKeyTarget('observe', 'ArrowLeft'), 'perf');
eq('Home/End', workspaceKeyTarget('analyze', 'Home') + '/' + workspaceKeyTarget('analyze', 'End'), 'observe/perf');
eq('非导航键 null', workspaceKeyTarget('observe', 'x'), null);
eq('非法当前 null', workspaceKeyTarget('nope', 'ArrowRight'), null);
eq('pill 五态映射',
  five.map(freshnessPillClass).join(','), 'live,warn,disconnected,unknown,demo');
eq('pill 非法输入按 unknown 不报绿', freshnessPillClass('whatever'), 'unknown');

// ── 6. 布局/D5/D3/aria 源码契约 ──
const css = read('tools/flowboard/css/style.css');
ok('D7：无 body 纵向堆叠侧栏规则', !/body\{flex-direction:column\}/.test(css));
ok('抽屉离屏 + 打开滑入',
  css.includes('transform:translateX(-105%)') && css.includes('body.drawer-open #sidebar'));
ok('侧栏宽读 token', css.includes('width:var(--sidebar-width)'));
ok('主区 min-width:0 防溢出', /#main\{[^}]*min-width:0/.test(css));
ok('焦点可见 outline', css.includes(':focus-visible{outline:2px solid var(--accent)'));
ok('hover 反馈（ws-btn/sidebar-link）',
  css.includes('.ws-btn:hover') && css.includes('.sidebar-link:hover'));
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
ok('D3：StatsView 默认 display:none',
  read('tools/flowboard/js/vis/view/StatsView.js').includes('display: none'));
ok('D3：顶栏 FPS 钮 aria-pressed 初始 false',
  indexHtml.includes('id="stats-toggle"') && indexHtml.includes('aria-pressed="false"'));

ok('aria：tablist + aria-selected',
  indexHtml.includes('role="tablist"') && indexHtml.includes('aria-selected="true"'));
ok('aria：侧栏开关 controls/expanded',
  indexHtml.includes('id="sidebar-toggle"') &&
  indexHtml.includes('aria-controls="sidebar"') &&
  indexHtml.includes('aria-expanded='));
ok('顶栏状态镜像 pill 存在', indexHtml.includes('id="conn-dot-mini"'));
const appJs = read('tools/flowboard/js/app.js');
ok('app 同步镜像 pill 与 aria-selected',
  appJs.includes('conn-dot-mini') && appJs.includes("setAttribute('aria-selected'"));
ok('app 抽屉 inert 防焦点落入离屏控件', appJs.includes('sidebar.inert'));

done();
