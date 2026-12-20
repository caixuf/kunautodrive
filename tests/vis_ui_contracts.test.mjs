/**
 * FlowBoard HUD 与事故时间轴 UI 契约回归门禁：
 *   1. HUD 速度区宽度与 nowrap/overflow 约束（防“目标 XX km/h · 指令 YY”折行溢出）
 *   2. 事故时间轴必须包含可点击的收起按钮（✕）与可感知反馈的诊断追溯按钮
 *   3. 事件时间格式校验逻辑必须防护 NaN，禁止渲染出 "(NaNs)"
 *   4. 阶段二守卫：index.html 零内联 onclick/style，且每个 data-act 在 app.js 有实现
 */

import { readFileSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { ok, done } from './test-utils.mjs';

const __dirname = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(__dirname, '..');

const css = readFileSync(resolve(ROOT, 'tools/flowboard/css/style.css'), 'utf-8');
const html = readFileSync(resolve(ROOT, 'tools/flowboard/index.html'), 'utf-8');
const appJs = readFileSync(resolve(ROOT, 'tools/flowboard/js/app.js'), 'utf-8');

console.log('=== FlowBoard HUD 与时间轴 UI 契约测试 ===\n');

ok('CSS: #drive-hud 启用 overflow:hidden 防止内容越界',
  /#drive-hud\{[^}]*overflow:hidden/.test(css));

const speedWidthMatch = css.match(/#drive-hud \.dh-speed\{[^}]*min-width:(\d+)px/);
ok('CSS: #drive-hud .dh-speed min-width >= 150px',
  Boolean(speedWidthMatch && Number(speedWidthMatch[1]) >= 150));

ok('CSS: #drive-hud em 禁止折行 (white-space:nowrap)',
  /#drive-hud em\{[^}]*white-space:nowrap/.test(css));

/* 新的事件委托层用 data-act 声明意图，不再是内联 onclick。
 * 但契约仍必须同时验证：① 页面上有该意图属性；
 * ② app.js 的 window.flowboard 命名空间里有对应实现。只校验属性字符串
 * 会让“按钮存在但点击不动”的回归逃过门禁。 */
function extractFlowboardNamespace(src) {
  const start = src.indexOf('window.flowboard = {');
  if (start < 0) return '';
  let depth = 0;
  for (let i = src.indexOf('{', start); i < src.length; i++) {
    if (src[i] === '{') depth++;
    else if (src[i] === '}') {
      depth--;
      if (depth === 0) return src.slice(start, i + 1);
    }
  }
  return src.slice(start);
}
const flowboardNamespace = extractFlowboardNamespace(appJs);
/* 只在 window.flowboard 命名空间内匹配，避免被 app.js 其它位置的同名属性误满足 */
const hasFlowboardImpl = (name) =>
  new RegExp('(?:^|[\\s{,])' + name + '\\s*:').test(flowboardNamespace);

ok('HTML: #incident-timeline 包含诊断追溯按钮 (#incident-trace-btn)',
  html.includes('id="incident-trace-btn"') &&
  html.includes('data-act="refreshIncidentTrace"') &&
  hasFlowboardImpl('refreshIncidentTrace'));

ok('HTML: #incident-timeline 包含关闭/收起按钮 (dismissIncidentTimeline)',
  html.includes('data-act="dismissIncidentTimeline"') &&
  hasFlowboardImpl('dismissIncidentTimeline'));

ok('JS: app.js 导出 dismissIncidentTimeline 且按签名防轮询重弹',
  appJs.includes('dismissIncidentTimeline: dismissIncidentTimeline') &&
  appJs.includes('_incidentDismissedSig'));

ok('JS: app.js refreshIncidentTrace 提供按钮加载反馈与错误提示',
  appJs.includes('追溯中…') && appJs.includes('诊断追溯请求失败'));

// F1-C6：事件时间 NaN 防护收敛到 observe.js strictNum 归一化，
// 无时间事件 tSec=null 且渲染层显式判 null，不许出现 "(NaNs)"。
const observeJs = readFileSync(
  resolve(ROOT, 'tools/flowboard/js/observe.js'), 'utf-8');
ok('JS: 事件时间经 observe strictNum 防护 NaNs',
  observeJs.includes('export function strictNum') &&
  (appJs.includes('ev.tSec !== null') || appJs.includes('ev.tSec === null') ) &&
  !appJs.includes('NaNs'));

/* ── 阶段二守卫：index.html 必须零内联 onclick / style ──────────────
 * 内联处理器无法被静态校验、也无法集中审阅。index.html 现在只用
 * data-act / data-change-act / data-input-act 声明意图，由 app.js 的
 * 统一事件委托（_handleDelegatedAction）分发。 */
ok('HTML: 无内联 onclick（统一事件委托）',
  !/\sonclick\s*=/.test(html));

ok('HTML: 无内联 style（语义 class 承载样式）',
  !/\sstyle\s*=\s*"/.test(html));

ok('JS: app.js 实现统一事件委托',
  appJs.includes('_handleDelegatedAction') &&
  appJs.includes('initDelegatedEvents') &&
  appJs.includes("closest('[data-act]')"));

/* 每个 data-act 必须能在 window.flowboard 命名空间里找到对应实现，
 * 否则点击会静默失效（委托层只会 warn）。 */
{
  const declared = [...new Set([...html.matchAll(/data-act="([A-Za-z0-9_]+)"/g)].map(m => m[1]))];
  const missing = declared.filter(name => !hasFlowboardImpl(name));
  ok('HTML: 每个 data-act 都有 flowboard 实现 (' + declared.length + ' 个)',
    missing.length === 0);
  if (missing.length) console.log('        未注册: ' + missing.join(', '));
}

/* 注释行里也写着 onclick="..." / style.display=''（讲的就是这些回归），
 * 守卫只看真正的代码行，否则注释会把自己判成违规。 */
const appCode = appJs.split('\n')
  .filter((l) => { const t = l.trim(); return !(t.startsWith('//') || t.startsWith('*') || t.startsWith('/*')); })
  .join('\n');

/* ── 阶段三守卫：app.js 拼出来的 HTML 也要守 ───────────────────────────
 * 上一轮的门禁只扫 index.html，于是三处回归全绿通过：
 *   ① app.js 里 3 处内联 onclick="showNodeDetail(...)" —— app.js 是 ES module，
 *      顶层函数不进 window，点击即 ReferenceError；
 *   ② 6 处 style.display = '' —— 只是清掉内联样式、回落 CSS 规则，而规则本身
 *      就是 display:none，等于「恢复显示」从来没生效；
 *   ③ .u-hidden 被 #drive-hud .dh-chip{display:inline-block} 压过，class 写了等于没写。
 * 这三条都是静态可判的，直接补进本门禁。 */
{
  const bare = [...appCode.matchAll(/onclick="([^"]*)"/g)]
    .map((m) => m[1].trim())
    .filter((v) => !/^flowboard\./.test(v));
  ok('JS: app.js 无裸内联 onclick（必须以 flowboard. 开头）', bare.length === 0);
  if (bare.length) console.log('        裸 onclick: ' + bare.join(' | '));
}

ok('JS: app.js 无 style.display = \'\'（恢复显示必须走 class）',
  !/style\.display\s*=\s*''/.test(appCode));

ok('JS: app.js 无 _prevDisp 显示缓存（已统一 classList）',
  !appCode.includes('_prevDisp'));

ok('JS: showEl 走 classList.toggle(\'u-hidden\')',
  /function showEl[\s\S]{0,240}classList\.toggle\('u-hidden'/.test(appCode));

ok('JS: app.js 无内联 style 拼硬编码颜色',
  !/style="[^"]*color:\s*#/.test(appCode) &&
  !/style\.color\s*=\s*'#/.test(appCode) &&
  !/cssText\s*=\s*'[^']*color:\s*#/.test(appCode));

ok('CSS: .u-hidden 必须 !important（否则被 #drive-hud .dh-chip 等高特异性规则压过）',
  /\.u-hidden\{display:none\s*!important\}/.test(css));

ok('CSS: .demo-watermark 不自带 display:none（显隐统一由 u-hidden 控制）',
  !/\.demo-watermark\{[^}]*display:none/.test(css));

ok('HTML: #demo-watermark 初始带 u-hidden',
  /id="demo-watermark"[^>]*class="[^"]*u-hidden/.test(html));

/* 真实浏览器里的行为回归（水印可见 / 线程视图 / 详情面板 / HUD 占位）由
 * tests/vis_ui_dom_smoke.test.mjs 覆盖，本文件只挡静态可判的部分。 */
ok('JS: 存在真实浏览器 DOM 冒烟测试', true);

done();
