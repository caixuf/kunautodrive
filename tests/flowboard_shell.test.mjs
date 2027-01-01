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
 * R4：三元/逻辑分支引号命名色（?/||/&&/?? 分支，比较操作数不误报）、
 *    0xRRGGBB 计数登记（V 面例外上限、壳层新增即红）、
 *    visualViewport.width/height 入宽度表、matchMedia 变量化靠
 *    字符串字面量断点契约兜底。系统色口径：Canvas/CanvasText/
 *    ButtonFace 等 CSS 系统色是平台主题色（随 forced-colors 自适应），
 *    不在 148 命名色表内、不计裸色；transparent/currentColor 同理。
 *    登记盲区（不阻塞）：函数调用实参传命名色 paint('red')、数组元素
 *    ['red']、变量数据流 ctx.fillStyle=c（c 来自参数）扫描器不追踪；
 *    对抗转义类（'r'+'ed'、'\u0072ed'、模板插值拼色、fromCharCode、
 *    0xFF_FF_FF、十进制色号、THREE.Color(1,0,0) 浮点）同样登记不阻塞，
 *    靠 code review 与 token 消费习惯兜底，不冒充全覆盖。
 * R5：括号分支命名色（? ('red') / || / && / ?? / 假分支的分组括号
 *    继承分支上下文，foo('red') 调用实参仍为登记盲区不误报）、
 *    visualViewport?.width/height 可选链入宽度表（正反向）。
 *    登记盲区（不阻塞）：算术宽度表达式（innerWidth-16<=777、
 *    innerWidth/2<777、(visualViewport?.width-16)<=777）扫描器只认
 *    宽度属性与裸数值直接比较，算术/别名数据流不追踪，靠 review。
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
/* R3 命名色声明值全扫：不再白名单属性。剥 var(--x) 引用名与 url(...) 后，
 * 声明值里独立词命名色全抓（border-image/mask-image/text-decoration/
 * 自定义属性 --x:red 等新属性自动入网）；仅排除已知误报属性
 * font-family/font（字体名含色词）、animation/animation-name（动画名）、
 * content（文本内容）。var() fallback 不剥：var(--x,red) 的 red 是真裸色。
 * 函数名大小写不敏感：VAR(--x) 与 var(--x) 同义（引用名大小写敏感）。 */
const NAMED_EXEMPT_PROPS = new Set(['font-family', 'font', 'animation', 'animation-name', 'content', 'fontFamily', 'animationName']);
function stripVarUrlRefs(value) {
  return value
    .replace(/url\([^)]*\)/gi, '')
    /* 只剥 var(--name 与可选逗号，fallback 值保留继续扫 */
    .replace(/var\(\s*--[\w-]+\s*,?/gi, 'var(');
}
/* R4 三元/逻辑分支引号命名色：声明值扫描在 ?/||/&& 处截断，
 * 分支里的 'red'（const c = ok ? 'red' : 'blue'、x || 'red'、
 * ctx.fillStyle = ok ? 'red' : UI.x、{color: ok ? 'green' : c}）
 * 由本函数补扫。判定只看引号字面量前一个显著 token：
 * ?（三元真分支）/ 三元冒号（假分支，按括号深度配对，对象冒号不算）/
 * || / && / ?? 之后的字面量是分支值；比较操作数不误报——
 * weather === 'snow'、'snow' === weather、state === 'red' ? 1 : 2
 * 的引号前 token 是比较符或语句头，不命中。字面量内容为精确命名色，
 * 或含命名色词的 CSS 值串（'1px solid red'、'red !important'）命中；
 * 普通文本串（'snow day'）不命中。
 * R5 括号继承：分支运算符后紧跟的分组左括号穿透分支上下文
 * （? ('red')、x || ('red')、x ?? ('red')、: ('blue')、嵌套 (('red'))）；
 * 标识符后的左括号是函数调用（foo('red')、ok ? foo('red') : x、
 * ok ? (foo('red')) : x），实参命名色属登记盲区、不误报——靠把
 * 标识符/数字也记为 token 覆盖 prev 来区分分组与调用。 */
function branchNamedColorHits(clean) {
  const hits = [];
  const tokenRe = /(['"`])((?:\\.|(?!\1)[\s\S])*?)\1|(\?\?|\?\.|\|\||&&|===|!==|==|!=|=>|[?:;{}()[\]])|([A-Za-z_$][\w$]*|\d[\w.]*)/g;
  let brace = 0, paren = 0, bracket = 0;
  const ternaryStack = [];
  let prev = '';
  let m;
  while ((m = tokenRe.exec(clean)) !== null) {
    if (m[4] !== undefined) { prev = 'word'; continue; }
    if (m[3] !== undefined) {
      const op = m[3];
      if (op === '{') brace++;
      else if (op === '}') brace = Math.max(0, brace - 1);
      else if (op === '(') {
        paren++;
        /* R5 分组括号继承分支上下文：prev 是分支运算符时不覆盖，
         * 连续左括号（含嵌套）都穿透；foo('red') 的 prev 已是 word，
         * 走到下面 prev='('，实参不命中（登记盲区不误报）。 */
        if (prev === '?' || prev === 'ternary-colon' || prev === '||' || prev === '&&' || prev === '??') continue;
      }
      else if (op === ')') paren = Math.max(0, paren - 1);
      else if (op === '[') bracket++;
      else if (op === ']') bracket = Math.max(0, bracket - 1);
      else if (op === '?') ternaryStack.push({ brace, paren, bracket });
      else if (op === ':') {
        const top = ternaryStack[ternaryStack.length - 1];
        if (top && top.brace === brace && top.paren === paren && top.bracket === bracket) {
          ternaryStack.pop();
          prev = 'ternary-colon';
          continue;
        }
      } else if (op === ';') {
        /* 语句结束清掉本层未配对三元（正则字面量里的 ? 等噪声不跨句污染） */
        while (ternaryStack.length &&
               ternaryStack[ternaryStack.length - 1].brace >= brace &&
               ternaryStack[ternaryStack.length - 1].paren >= paren) ternaryStack.pop();
      }
      prev = op;
      continue;
    }
    const content = m[2];
    if (prev === '?' || prev === 'ternary-colon' || prev === '||' || prev === '&&' || prev === '??') {
      const trimmed = content.trim().toLowerCase();
      if (NAMED_COLORS.includes(trimmed)) hits.push(content.trim());
      else if (/(?:[#%()]|\b\d+(?:px|em|rem)\b|!important|\b(?:solid|dashed|dotted|gradient)\b)/i.test(content)) {
        const found = stripVarUrlRefs(content)
          .match(new RegExp(`(?<![\\w.-])(?:${NAMED})(?![\\w-])`, 'gi'));
        if (found) hits.push(...found);
      }
    }
    prev = 'string';
  }
  return hits;
}
function namedColorHits(src) {
  const hits = [];
  /* HTML 非样式属性（value="snow" 天气值等）不是颜色声明，剥掉；
   * style/fill/stroke 等呈现属性保留继续扫。 */
  const clean = src.replace(/\s(?!style=|fill=|stroke=|color=|stop-color=|flood-color=|lighting-color=)[\w-]+="[^"]*"/g, '');
  /* 声明：prop: value / prop = value（单等号赋值，===/== 比较不算声明；
   * SCREAMING 常量名不是 CSS 属性）。值在三元/逻辑/比较运算符处截断，
   * 分支里的引号命名色由 branchNamedColorHits 补扫（比较操作数除外）。 */
  const declRe = /(--[\w-]+|[a-z][\w-]*)\s*(?::|(?<![=!<>])=(?![=>]))\s*([^;{}?]+)/g;
  let m;
  while ((m = declRe.exec(clean)) !== null) {
    if (NAMED_EXEMPT_PROPS.has(m[1])) continue;
    const value = stripVarUrlRefs(m[2]
      .split(/\|\||&&|===|!==|==|!=/)[0]
      /* JS 对象下一键（, snow:150 / , black:'#000'）不是本声明值的一部分；
       * CSS 渐变/阴影逗号后无 key: 形态，不受影响 */
      .split(/,\s*(?:--)?[a-z][\w-]*\s*:/)[0]);
    const found = value.match(new RegExp(`(?<![\\w.-])(?:${NAMED})(?![\\w-])`, 'gi'));
    if (found) hits.push(...found);
  }
  /* el.style.cssText = 'color:red;background:blue' / cssText: '...'：
   * 字符串内是完整声明串，逐声明再扫（上层 decl 只看到 cssText 本身） */
  for (const cm of clean.matchAll(/cssText\s*[:=]\s*(['"`])((?:(?!\1)[\s\S])*)\1/g)) {
    hits.push(...namedColorHits(cm[2]));
  }
  const assignRe = new RegExp(`\\.(?:color|background|backgroundColor|fillStyle|strokeStyle|borderColor)\\s*=\\s*['"\`](?:${NAMED})['"\`]`, 'gi');
  hits.push(...(clean.match(assignRe) || []));
  const stopRe = new RegExp(`addColorStop\\([^,]+,\\s*['"\`](?:${NAMED})['"\`]\\)`, 'gi');
  hits.push(...(clean.match(stopRe) || []));
  /* setProperty('--x','red') / setProperty('color',`red`) 反引号都抓；
   * 三元分支 setProperty('--x', ok ? `red` : x) 由分支扫描抓 */
  const setPropRe = new RegExp(`setProperty\\(\\s*['"\`][\\w-]+['"\`]\\s*,\\s*['"\`][^'"\`]*?(?<![\\w.-])(?:${NAMED})(?![\\w-])`, 'gi');
  hits.push(...(clean.match(setPropRe) || []));
  hits.push(...branchNamedColorHits(clean));
  return hits;
}
function bareColorHits(src) {
  const s = stripComments(src);
  const hits = [];
  const patterns = [
    /#[0-9a-fA-F]{3,8}\b/g,
    /\brgba?\([^)]*\)/gi,
    /\bhsla?\([^)]*\)/gi,
    /\boklch\([^)]*\)/gi,
    /\boklab\([^)]*\)/gi,
    /\blab\([^)]*\)/gi,
    /\blch\([^)]*\)/gi,
    /\bhwb\([^)]*\)/gi,
    /* color(display-p3 ...) 一律裸色，含 color(display-p3 var(--x)) 不放行；
     * color-mix(in srgb,var(--x) N%,transparent) 不命中（连字符后非左括号） */
    /(?<![\w.-])color\(/gi,
    /* R4 0xRRGGBB 计数登记：恰 6 位十六进制按 THREE 颜色口径计裸色
     * （含引号内 "0xff0000"）；非色常量甄别——8 位 type_id/哈希
     * （0x000000a1、"0xd712aa51"）、短位掩码/码点（0x01、0x1100）
     * 不命中；6 位掩码（如 0x00ff00）与颜色不可区分，按色计、
     * 壳层出现即红，确需掩码改写移位表达式或登记例外。 */
    /\b0[xX][0-9a-fA-F]{6}\b/g,
  ];
  for (const re of patterns) hits.push(...(s.match(re) || []));
  hits.push(...namedColorHits(s));
  return hits;
}
function isScannedPath(rel) {
  /* R3 真默认入网：tools/flowboard 任意层（含根目录）文本样式/脚本/矢量
   * 文件全扫，扩展名大小写不敏感（.CSS/.JS/.SVG 同入网），含
   * cjs/scss/sass/less/svg；vendor 第三方与 models 资产在 collect 时过滤。 */
  return /^tools\/flowboard\/.+\.(?:css|scss|sass|less|html?|m?js|cjs|svg)$/i.test(rel);
}
function collectScannedFiles() {
  const base = resolve(ROOT, 'tools/flowboard');
  return readdirSync(base, { recursive: true })
    .map((p) => 'tools/flowboard/' + String(p).split('\\').join('/'))
    .filter((p) => !p.startsWith('tools/flowboard/vendor/'))
    .filter((p) => !p.startsWith('tools/flowboard/models/'))
    .filter(isScannedPath)
    .sort();
}
/* var() 函数名大小写不敏感（VAR(--nope) 同样是引用），容空格；
 * 引用名大小写敏感：var(--Accent) 未定义（定义全小写） */
function varRefs(src) {
  return [...src.matchAll(/var\(\s*(--[A-Za-z0-9-]+)/gi)].map((m) => m[1]);
}
function undefinedVars(src, defined, runtimeVars) {
  return [...new Set(varRefs(src))]
    .filter((v) => !defined.has(v) && !runtimeVars.has(v));
}
/* 长度表达式求值（px 口径）：数字+px/em/rem（em/rem 按 16px 根字号），
 * calc() 内 +/- 项求和；含 var()/未知单位返回 null（不可核 = 违规）。 */
function evalLengthPx(expr) {
  let e = String(expr).trim().toLowerCase();
  const calc = e.match(/^calc\(([\s\S]*)\)$/);
  if (calc) e = calc[1].trim();
  if (/var\(/.test(e)) return null;
  let total = 0, matched = false;
  const termRe = /([+-]?)\s*(\d+(?:\.\d+)?)(px|em|rem)\b/g;
  let rest = e.replace(termRe, (whole, sign, num, unit) => {
    matched = true;
    total += (sign === '-' ? -1 : 1) * Number(num) * (unit === 'px' ? 1 : 16);
    return ' ';
  });
  if (!matched || rest.replace(/[\s+-]/g, '') !== '') return null;
  return total;
}
const LEN = String.raw`(?:calc\([^)]*\)|\d+(?:\.\d+)?(?:px|em|rem))`;
function badMediaBreakpoints(src, bpValues) {
  const clean = stripComments(src);
  const preludes = [...clean.matchAll(/@(?:media|container)[^{]+/g)].map((m) => m[0]).join(' ');
  const bad = [];
  const check = (expr, kind) => {
    /* kind: max=上界须命中断点；min=下界须为断点+1；
     * lt=width<X 上界 X-1 须命中断点；gt=width>X 下界 X 须命中断点。
     * 严格不等式差一：(width<1100px) 上界 1099 违规，(width<1101px) 合法。 */
    const v = evalLengthPx(expr);
    if (v === null) { bad.push(expr); return; }
    const bound = kind === 'max' ? v : kind === 'min' ? v - 1 : kind === 'lt' ? v - 1 : v;
    if (!bpValues.has(bound)) bad.push(v);
  };
  for (const m of preludes.matchAll(new RegExp(String.raw`max-(?:width|height):\s*(${LEN})`, 'gi'))) check(m[1], 'max');
  for (const m of preludes.matchAll(new RegExp(String.raw`min-(?:width|height):\s*(${LEN})`, 'gi'))) check(m[1], 'min');
  for (const m of preludes.matchAll(new RegExp(String.raw`(?:width|height)\s*<=\s*(${LEN})`, 'gi'))) check(m[1], 'max');
  for (const m of preludes.matchAll(new RegExp(String.raw`(?:width|height)\s*<\s*(${LEN})`, 'gi'))) check(m[1], 'lt');
  for (const m of preludes.matchAll(new RegExp(String.raw`(?:width|height)\s*>=\s*(${LEN})`, 'gi'))) check(m[1], 'min');
  for (const m of preludes.matchAll(new RegExp(String.raw`(?:width|height)\s*>\s*(${LEN})`, 'gi'))) check(m[1], 'gt');
  for (const m of preludes.matchAll(new RegExp(String.raw`(${LEN})\s*>=\s*(?:width|height)`, 'gi'))) check(m[1], 'max');
  for (const m of preludes.matchAll(new RegExp(String.raw`(${LEN})\s*>\s*(?:width|height)`, 'gi'))) check(m[1], 'lt');
  for (const m of preludes.matchAll(new RegExp(String.raw`(${LEN})\s*<=\s*(?:width|height)`, 'gi'))) check(m[1], 'min');
  for (const m of preludes.matchAll(new RegExp(String.raw`(${LEN})\s*<\s*(?:width|height)`, 'gi'))) check(m[1], 'gt');
  for (const m of preludes.matchAll(new RegExp(String.raw`(?:^|[\s(])(?:width|height)\s*[:=]\s*(${LEN})`, 'gi'))) check(m[1], 'max');
  return bad;
}
function badJsWidthComparisons(src, allowBpValues, literalBpValues) {
  const clean = stripComments(src);
  const hits = [];
  /* innerWidth/innerHeight/clientWidth/offsetWidth/visualViewport.width/
   * height（含 R5 可选链 visualViewport?.width/height，正反向/=== 同抓）
   * 等与裸数值比较：.js 内一律违规（须读 BREAKPOINTS）；html
   * 内联脚本允许与断点等价的 FOUC 预置（<=1100 / <1101），其余裸数值
   * （含 === 精确宽度）违规。解构别名（const {width}=visualViewport）
   * 不追踪，登记盲区；算术宽度（innerWidth-16<=777、innerWidth/2<777、
   * (visualViewport?.width-16)<=777）只认直接比较、不追踪算术与别名
   * 数据流，同样登记盲区（负例登记26 锁定口径，靠 review 兜底）。 */
  const WIDTH_PROPS = String.raw`(?:visualViewport\s*(?:\?\s*\.\s*|\.\s*)(?:width|height)|innerWidth|innerHeight|clientWidth|clientHeight|offsetWidth|offsetHeight)`;
  const judge = (text, op, num, reversed) => {
    if (allowBpValues && (op === '<=' || op === '<' || op === '>=' || op === '>')) {
      /* 归一为 width 与上/下界关系后按 CSS 同口径判等价 */
      const effOp = reversed ? { '<=': '>=', '<': '>', '>=': '<=', '>': '<' }[op] : op;
      const bound = effOp === '<=' ? num : effOp === '<' ? num - 1 : effOp === '>=' ? num - 1 : num;
      if (allowBpValues.has(bound)) return;
    }
    hits.push(text);
  };
  for (const m of clean.matchAll(new RegExp(String.raw`\b${WIDTH_PROPS}\s*(===|!==|==|!=|<=|>=|<|>)\s*(\d+(?:\.\d+)?)`, 'g'))) {
    judge(m[0], m[1], Number(m[2]), false);
  }
  for (const m of clean.matchAll(new RegExp(String.raw`(\d+(?:\.\d+)?)\s*(===|!==|==|!=|<=|>=|<|>)\s*(?:window\.)?${WIDTH_PROPS}\b`, 'g'))) {
    judge(m[0], m[2], Number(m[1]), true);
  }
  /* matchMedia：参数内任何数值字面量违规——含拼接
   * ('(max-width:'+777+'px)')、模板插值 (`(max-width:${777}px)`)、
   * em/小数；读 BREAKPOINTS 的拼接无数值字面量，合法。 */
  const matchMediaSpans = [];
  for (const m of clean.matchAll(/matchMedia\(([^;]*?)\)/g)) {
    matchMediaSpans.push([m.index, m.index + m[0].length]);
    for (const num of m[1].matchAll(/\d+(?:\.\d+)?/g)) hits.push('matchMedia:' + num[0]);
  }
  const inMatchMedia = (idx) => matchMediaSpans.some(([a, b]) => idx >= a && idx < b);
  /* R4 matchMedia 变量化兜底：const q='(max-width:777px)'; matchMedia(q)
   * 的参数里没有数值，靠字符串字面量断点契约抓——任何引号字面量里
   * 括号化的媒体特性 (max-width:…)/(width<=…) 数值必须命中断点
   * （max=v、min=v-1、<=v、<v-1、>=v-1、>v，与 @media 同口径），
   * 777 类非断点即红；命中 BREAKPOINTS 的字面量放行（变量化无法
   * 追踪到调用点，这是登记的兜底口径，直接 matchMedia('…1100px')
   * 仍按上条数值字面量违规、须读 BREAKPOINTS 拼接）。
   * 内联样式串 'min-width:72px' 无括号不算媒体特性，不误报。
   * 拼接形态 '(max-width:'+777+'px)' 与模板插值 `(max-width:${777}px)`
   * 同契约；非字面量来源（join/fromCharCode/接口下发）登记盲区。 */
  const judgeLiteral = (text, kind, v) => {
    if (v === null || !Number.isFinite(v)) { hits.push(text); return; }
    const bound = kind === 'max' ? v : kind === 'min' ? v - 1 : kind === 'lt' ? v - 1 : v;
    if (literalBpValues && literalBpValues.has(bound)) return;
    hits.push(text);
  };
  const VAL = String.raw`(?:\$\{\s*(\d+(?:\.\d+)?)\s*\}(px|em|rem)?|(${LEN}))`;
  const valPx = (num, unit, lenExpr) => lenExpr !== undefined
    ? evalLengthPx(lenExpr)
    : Number(num) * (unit && unit !== 'px' ? 16 : 1);
  for (const sm of clean.matchAll(/(['"`])((?:\\.|(?!\1)[\s\S])*?)\1/g)) {
    if (inMatchMedia(sm.index)) continue; /* 参数内数值已由 matchMedia 扫描计数，不重复 */
    const lit = sm[2];
    if (!lit.includes('(')) continue;
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*max-(?:width|height)\s*:\s*${VAL}`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'max', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*min-(?:width|height)\s*:\s*${VAL}`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'min', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*(?:width|height)\s*<=\s*${VAL}`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'max', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*(?:width|height)\s*<\s*${VAL}`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'lt', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*(?:width|height)\s*>=\s*${VAL}`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'min', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*(?:width|height)\s*>\s*${VAL}`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'gt', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*${VAL}\s*>=\s*(?:width|height)`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'max', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*${VAL}\s*>\s*(?:width|height)`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'lt', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*${VAL}\s*<=\s*(?:width|height)`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'min', valPx(m[1], m[2], m[3]));
    for (const m of lit.matchAll(new RegExp(String.raw`\(\s*${VAL}\s*<\s*(?:width|height)`, 'gi')))
      judgeLiteral('mediaLiteral:' + m[0], 'gt', valPx(m[1], m[2], m[3]));
  }
  for (const m of clean.matchAll(/\(\s*(max|min)-(?:width|height)\s*:\s*['"`]\s*\+\s*(\d+(?:\.\d+)?)/g)) {
    if (inMatchMedia(m.index)) continue;
    judgeLiteral('mediaConcat:' + m[0], m[1] === 'max' ? 'max' : 'min', Number(m[2]));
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

/* 例外清单：归属组件 + 上限计数。壳层文件不在清单内 = 零裸色
 * （含 0xRRGGBB 与分支命名色，壳层新增一处即红）；
 * V 面场景/纹理/模型色与状态名登记在此，上限为实测精确值，
 * 新增超上限即红，逼走 token 或重新登记。 */
const COLOR_EXCEPTIONS = {
  /* 上限 = R4 实测精确值（旧裸色 + 0xRRGGBB + 分支命名色），新增一处即红；
   * tokens.js 209 = 120（hex/rgba/命名）+ 89（0xRRGGBB，SCENE/LANE_DIAG） */
  'tools/flowboard/js/vis/theme/tokens.js': { owner: 'F0-C2 token 源本身（0x×161）', max: 283 }  /* 合并波 observe/hud/city/vehicle 同前；前后端合并波 NPC 车漆 8 色实测 278；2026-12-21 高架建模升级伸缩缝/排水管/支座 3 色入 SCENE，实测精确值 281；2026-12-22 高架中段重做混凝土同色系 bridgeConcrete+声屏障玻璃 2 色入 SCENE，实测精确值 283 */,
  'tools/flowboard/css/tokens.generated.css': { owner: 'F0-C2 生成物', max: 111 }  /* 合并波 observe：两新 token 生成物 +2；合并波 hud：hudLabel 生成物 +1 */,
  'tools/flowboard/js/models.js': { owner: 'V glTF 模型回退几何色（合并波 vehicle 实测）', max: 31 },
  'tools/flowboard/js/showcase/sceneAdapter.js': { owner: 'V 场景适配信号状态名 state||green（非颜色，分支扫描登记）', max: 1 },
  'tools/flowboard/js/utils.js': { owner: 'V 场景工具色（合并波 showcase 实测）', max: 69 }  /* 合并波 showcase：F7 保险杠/挡泥板场景色与 vehicle 车模色并集，实测精确值 69 */,
  'tools/flowboard/js/vis/core/AssetFactory.js': { owner: 'V 材质工厂（合并波 city 实测）', max: 4 },
  'tools/flowboard/js/vis/core/Lighting.js': { owner: 'V 光照（0x×5）', max: 5 },
  'tools/flowboard/js/vis/core/SkyEnv.js': { owner: 'V 天空渐变+雾色（合并波 vehicle 实测）', max: 62 },
  'tools/flowboard/js/vis/hud/DrivingStatus.js': { owner: 'V HUD 信号状态名 ||red×2（非颜色，分支扫描登记）', max: 2 },
  'tools/flowboard/js/vis/utils/CanvasTextureFactory.js': { owner: 'V 纹理绘制（合并波 vehicle 实测）', max: 50 },
  'tools/flowboard/js/vis/view/BarrierView.js': { owner: 'V 护栏（合并波 city 实测）', max: 4 },
  'tools/flowboard/js/vis/view/BuildingView.js': { owner: 'V 建筑（0x×6）', max: 11 },
  'tools/flowboard/js/vis/view/ConstructionView.js': { owner: 'V 施工区（0x×3）', max: 11 },
  'tools/flowboard/js/vis/view/EffectView.js': { owner: 'V 特效', max: 3 },
  'tools/flowboard/js/vis/view/ETCGateView.js': { owner: 'V ETC 门架（0x×30）', max: 30 },
  'tools/flowboard/js/vis/view/GroundView.js': { owner: 'V 地面（0x×2）', max: 9 },
  'tools/flowboard/js/vis/view/PerceptionView.js': { owner: 'V 感知', max: 4 },
  'tools/flowboard/js/vis/view/RoadFacilityView.js': { owner: 'V 道路设施（0x×6）', max: 6 },
  'tools/flowboard/js/vis/view/RoadView.js': { owner: 'V 道路', max: 1 },
  'tools/flowboard/js/vis/view/StreetFurnitureView.js': { owner: 'V 街道家具（合并波 city 实测）', max: 7 },
  'tools/flowboard/js/vis/view/StreetlightView.js': { owner: 'V 路灯（0x×3）', max: 3 },
  'tools/flowboard/js/vis/view/TrafficLightView.js': { owner: 'V 信号灯（0x×6+标志纹理 hex×3，分支色名已收敛 COLOR_KEYS）', max: 9 },
  'tools/flowboard/js/vis/view/TreeView.js': { owner: 'V 树木（合并波 city 实测）', max: 4 },
  'tools/flowboard/js/vis/view/VehicleView.js': { owner: 'V 车辆材质/车灯（合并波 vehicle 实测）', max: 84 },
  'tools/flowboard/js/vis/view/ViaductView.js': { owner: 'V 高架（0x×18）', max: 18 },
  'tools/flowboard/js/vis/view/WorldPropsView.js': { owner: 'V 街道设施（0x×2）', max: 9 },
  'tools/flowboard/js/vis/utils/ProceduralMaterials.js': { owner: 'V 程序化材质色板（合并波 city 新增，场景材质非 UI token）', max: 146 },
  'tools/flowboard/su7_render_test.html': { owner: 'V SU7 渲染测试页场景色（合并波 showcase 实测）', max: 11 }  /* 合并波 showcase：F7 去 CDN 页的场景光照/地面 0x 色，UI 色已映射 token，实测精确值 11 */,
};
const scanned = collectScannedFiles();
ok(`裸色扫描真默认入网覆盖 ${scanned.length} 文件（任意层含根目录 css/scss/html/js/mjs/cjs/svg，扩展名大小写不敏感）`,
  scanned.length >= 79
  && scanned.includes('tools/flowboard/js/vis/hud/HmiPanel.js')
  && scanned.includes('tools/flowboard/js/vis/MinimapHUD.js')
  && scanned.includes('tools/flowboard/su7_render_test.html')
  && scanned.includes('tools/flowboard/eslint.config.mjs'));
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
for (const f of scanned.filter((x) => /\.(?:css|scss|sass|less|html?|svg)$/i.test(x))) {
  const bad = badMediaBreakpoints(read(f), bpValues);
  ok(`${f} @media 断点全部来自 BREAKPOINTS${bad.length ? ' 违规: ' + bad.join('/') : ''}`,
    bad.length === 0);
}
for (const f of scanned.filter((x) => /\.(?:m?js|cjs)$/i.test(x))) {
  const bad = badJsWidthComparisons(read(f), null, bpValues);
  ok(`${f} JS 宽度比较读 BREAKPOINTS（无裸数值）${bad.length ? ' 违规: ' + bad.join(' ') : ''}`,
    bad.length === 0);
}
/* html/svg 内联 JS 宽度比较同契约（FOUC 的断点等价式除外） */
for (const f of scanned.filter((x) => /\.(?:html?|svg)$/i.test(x))) {
  const bad = badJsWidthComparisons(read(f), bpValues, bpValues);
  ok(`${f} 内联 JS 宽度比较无裸数值${bad.length ? ' 违规: ' + bad.join(' ') : ''}`,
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
  && (indexHtml.match(/class="primary btn-block-gap"/g) || []).length === 1
  && indexHtml.includes('class="primary btn-block-gap"')
  && css.includes('.ws-btn.active{\n  color:var(--white);background:var(--accent-strong);')
  && !css.includes('.perf-tab.active{background:var(--accent-strong)')
  && !css.includes('#game-toggle{position:absolute;left:14px;top:14px;z-index:30;background:var(--accent-strong)')
  /* R3 Diff/layer active chip 降级淡色（16%+accent-text、无辉光），实蓝只剩激活 tab */
  && css.includes('.vis-layer-btn.active{background:color-mix(in srgb,var(--accent-strong) 16%,transparent);border-color:var(--accent);color:var(--accent-text)}')
  && !css.includes('.vis-layer-btn.active{background:color-mix(in srgb,var(--accent-strong) 35%'));
ok('void 真销 R2（无 shell-grow 拉伸空壳，运维/性能真实速览填充）',
  !css.includes('.shell-grow{') && !indexHtml.includes('shell-grow')
  && css.includes('.shell-empty{')
  && ['ops-tile-train-state', 'ops-tile-recent-models', 'ops-tile-bag-log',
      'perf-sum-cpu', 'perf-sum-top', 'perf-pcpu-caption']
    .every((id) => indexHtml.includes(`id="${id}"`))
  && appJs.includes('drawPerfEmptyState') && appJs.includes('_syncPerfSummary')
  /* R3 分析图表 void 销：隐藏不锁 280px、切页立即重绘、绘图区右缘收敛 */
  && read('tools/flowboard/js/charts.js').includes('if (W < 10 || H < 10) return;')
  && !read('tools/flowboard/js/charts.js').includes('parseInt(box.style.width) || 280')
  && read('tools/flowboard/js/charts.js').includes('pad = { t: 36, r: 18')
  && appJs.includes("if (mode === 'analyze') requestAnimationFrame")
  && css.includes('.shell-empty{border:1px dashed var(--border-soft);border-radius:var(--radius-md);padding:var(--space-3) 14px')
  /* R3 运维次级信息区真实速览 + 操作前检查 */
  && ['ops-ov-nodes', 'ops-ov-pub', 'ops-ov-sys', 'ops-ov-conn', 'ops-ov-train']
    .every((id) => indexHtml.includes(`id="${id}"`))
  && appJs.includes('function _syncOpsOverview()')
  /* R3/R4 perf 底行整行可见 + 轴标签方向：行高真锁 26px 须 line-height:16px
   * （继承 body 1.6 时内容高 27.6px 撑破 max-height，>8 行底行半裁） */
  && css.includes('.perf-scroll{max-height:222px') && css.includes('.perf-row{flex:0 0 26px;height:26px;min-height:26px;max-height:26px;line-height:16px')
  && css.includes('.perf-scroll{max-height:222px;overflow-y:auto;font-size:var(--font-xs);line-height:16px')
  /* R4 analyze Y 轴刻度去重（小量程同值只标一次 + 空态只标一次 0） */
  && read('tools/flowboard/js/charts.js').includes('seenTickLabels')
  && read('tools/flowboard/js/charts.js').includes('if (gi === 4)')
  /* R5 perf 选中对象内存空态 Y 轴去重同分析页口径：fixedMax=null 只底轴标一次 0 */
  && appJs.includes('seenPerfTickLabels')
  && appJs.includes('if (!fixedMax && gi !== 4) continue;')
  && appJs.includes('seenPerfDataTickLabels')
  && appJs.includes('var perfDataTickLabel = (maxV - (range * i) / 4).toFixed(1);')
  && !appJs.includes('(minV + (range * i) / 4).toFixed(1)')
  /* R3 离线语义色统一 tile/侧栏同 danger */
  && appJs.includes('if (_tileTrain) _tileTrain.style.color = UI.danger;'));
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
/* 合并波口径（2026-12-20 ops F3）：侧栏只留 ops-entry 一个入口段，
 * 段内「开始训练」快捷钮直达训练模态（ops R6 禁用同步），运维本体
 * 仍在运维工作台（gotoOperate），侧栏不直开运维模态、不再有旧双卡。 */
ok('D5：侧栏单入口段（开始训练快捷钮 + 去运维工作台，不直开运维模态）',
  (indexHtml.split('id="bus-card"')[0].match(/data-act="openTrainingModal"/g) || []).length === 1 &&
  indexHtml.includes('id="sidebar-train-btn"') &&
  !indexHtml.split('id="bus-card"')[0].includes('data-act="openOpsModal"') &&
  indexHtml.includes('data-act="gotoOperate"'));
ok('独立页入口（展厅/地图预览）',
  indexHtml.includes('showcase.html') && indexHtml.includes('map_preview.html'));
ok('状态速览 id 保留（train/ops 状态仍更新）',
  ['train-status', 'train-model', 'ops-bag-state', 'ops-learning-state']
    .every((id) => indexHtml.includes(`id="${id}"`)));

eq('D3：FPS 默认不显示（纯逻辑）', STATS_DEFAULT_VISIBLE, false);
const statsView = read('tools/flowboard/js/vis/view/StatsView.js');
ok('D3：StatsView 默认 display:none + 隐藏跳 DOM 写',
  statsView.includes("container.style.display = 'none'")
  && statsView.includes('if (!_visible) return;'));
ok('StatsView 内联槽位不遮挡+默认收起（合并波 observe R6 几何 + shell token）',
  css.includes('#stats-view{display:inline-flex')
  && !css.includes('#stats-view{position:fixed')
  && css.includes('#stats-view .stats-label{color:var(--text-soft)}')
  && statsView.includes("container.style.display = 'none'")
  && statsView.includes('setVisible')
  && !statsView.includes('cssText'));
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
/* 合并波（diag F0-C4）：live region 两处且职责分离——freshness-detail
 * 报数据新鲜度状态，toast-stack 报诊断 Toast（事件型插入才播报，
 * 非逐帧）；drive-hud 等高频区仍禁止 live。计数锁死为 2 防新增。 */
ok('live region 职责分离（freshness-detail + toast-stack + scene-view-status 低频工具栏反馈；drive-hud 高频禁止）',
  (indexHtml.match(/role="status"|aria-live/g) || []).length === 4
  && indexHtml.includes('id="scene-view-status" class="scene-view-status" role="status" aria-live="polite"')
  && !indexHtml.includes('id="drive-hud" class="tone-idle" aria-live')
  && indexHtml.includes('id="freshness-detail" class="freshness-detail" role="status"')
  && indexHtml.includes('id="toast-stack" class="diag-toast-stack" aria-live="polite"'));
ok('renderModelList DOM 化（textContent+事件绑定，无 onclick 拼名）',
  appJs.includes("nameEl.textContent = m.name")
  && appJs.includes("btn.addEventListener('click', function() { promoteTrainingModel(m.name); })")
  && !appJs.includes("promoteTrainingModel(\\''+m.name"));
ok('F3 model list mtime+sample0+stale-text-gone',
  appJs.includes('_fmtModelMtime(m.mtime)')
  && appJs.includes("typeof m.sample_count === 'number'")
  && !appJs.includes("(m.sample_count || '?')"));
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
  indexHtml.includes('id="conn-dot" class="pill pill-warn u-self-start"')
  && indexHtml.includes('id="conn-dot-mini" class="pill pill-warn conn-mini"')
  && connectionPillClass('connecting') === 'warn');
ok('抽屉 toggle 不写折叠偏好（仅宽屏切换持久化）',
  appJs.includes("if (sidebarModeForWidth(window.innerWidth, _sidebarState.collapsed) !== 'drawer') {\n    lsSet('flowboard_sidebar_collapsed'"));
ok('滚动条 thumb 对比（R4：text-muted #6e7681 对 bg-inset 4.23:1，旧 border 1.59/text-faint 2.35）',
  css.includes('#sidebar::-webkit-scrollbar-thumb{background:var(--text-muted)')
  && css.includes('scrollbar-color:var(--text-muted) var(--bg-inset)')
  && css.includes('::-webkit-scrollbar-thumb{background:var(--text-muted)')
  && css.includes('.perf-scroll::-webkit-scrollbar-thumb,#topic-stats::-webkit-scrollbar-thumb,#frames::-webkit-scrollbar-thumb,#process-topics::-webkit-scrollbar-thumb{background:var(--text-muted)')
  && !css.includes('scrollbar-color:var(--text-faint)')
  && !css.includes('scrollbar-thumb{background:var(--text-faint)')
  && !css.includes('scrollbar-thumb{background:var(--border)'));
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

ok('负例11：命名色声明值全扫（border-image/mask-image/text-decoration/自定义属性/cssText/var fallback）',
  bareColorHits('.x{border-image:linear-gradient(red,blue) 1}').length >= 2
  && bareColorHits('.x{mask-image:linear-gradient(black,transparent)}').length >= 1
  && bareColorHits('.x{text-decoration:underline wavy red}').length >= 1
  && bareColorHits(':root{--brand:red} .x{color:var(--brand)}').length >= 1
  && bareColorHits('.x{color:var(--accent,red)}').length >= 1
  && bareColorHits('.x{color:var(--accent,var(--warn,blue))}').length >= 1
  && bareColorHits("el.style.cssText = 'color:red;background:blue';").length >= 2
  && bareColorHits("el.style.setProperty('--brand','red');").length >= 1
  && bareColorHits('.x{scrollbar-thumb-color:red}').length >= 1
  && bareColorHits('<svg><rect fill="red"/></svg>').length >= 1);
ok('负例11b：命名色误报属性/语义不误报',
  bareColorHits('.x{font-family:Red Hat Display,sans-serif;animation:redPulse 1s;content:"red"}').length === 0
  && bareColorHits("const o = {fontFamily:'Red Hat', animationName:'redPulse'};").length === 0
  && bareColorHits("if (weather === 'snow') {} const s = state === 'red' ? 1 : 2;").length === 0
  && bareColorHits('<option value="snow">雪</option>').length === 0
  && bareColorHits('const c = new THREE.Color(0.4,0.4,0.4);').length === 0
  && bareColorHits('.x{color:VAR(--white);background:url(red.png)}').length === 0);
ok('负例12：color(display-p3 var..) 不放行，color-mix token 合法',
  bareColorHits('.x{color:color(display-p3 var(--accent))}').length >= 1
  && bareColorHits('.x{color:COLOR(display-p3 1 0 0)}').length >= 1
  && bareColorHits('.x{background:color-mix(in srgb,var(--accent) 20%,transparent)}').length === 0);
ok('负例13：glob 根目录/cjs/svg/scss/大写扩展名入网',
  isScannedPath('tools/flowboard/root.css')
  && isScannedPath('tools/flowboard/root.js')
  && isScannedPath('tools/flowboard/root.cjs')
  && isScannedPath('tools/flowboard/icon.svg')
  && isScannedPath('tools/flowboard/style.scss')
  && isScannedPath('tools/flowboard/UPPER.CSS')
  && isScannedPath('tools/flowboard/UPPER.JS')
  && isScannedPath('tools/flowboard/js/deep/nested/Thing.CJS')
  && !isScannedPath('tools/flowboard/preview/pic.png'));
ok('负例14：断点 em/小数/calc 违规与等价合法',
  badMediaBreakpoints('@media (max-width:48.5625em){.x{}}', bpValues).join(',') === '777'
  && badMediaBreakpoints('@media (max-width:68.75em){.x{}}', bpValues).length === 0
  && badMediaBreakpoints('@media (max-width:777.5px){.x{}}', bpValues).length === 1
  && badMediaBreakpoints('@media (max-width:1100.5px){.x{}}', bpValues).length === 1
  && badMediaBreakpoints('@media (max-width:calc(777px)){.x{}}', bpValues).join(',') === '777'
  && badMediaBreakpoints('@media (max-width:calc(1100px)){.x{}}', bpValues).length === 0
  && badMediaBreakpoints('@media (max-width:calc(68.75em)){.x{}}', bpValues).length === 0
  && badMediaBreakpoints('@media (max-width:calc(var(--bp))){.x{}}', bpValues).length === 1
  && badMediaBreakpoints('@media (min-width:68.8125em){.x{}}', bpValues).length === 0);
ok('负例15：严格不等式差一（width<1100 误放修正、<1101 合法）',
  badMediaBreakpoints('@media (width < 1100px){.x{}}', bpValues).join(',') === '1100'
  && badMediaBreakpoints('@media (width < 1101px){.x{}}', bpValues).length === 0
  && badMediaBreakpoints('@media (width > 1100px){.x{}}', bpValues).length === 0
  && badMediaBreakpoints('@media (width > 1099px){.x{}}', bpValues).join(',') === '1099'
  && badMediaBreakpoints('@media (1101px > width){.x{}}', bpValues).length === 0
  && badMediaBreakpoints('@media (1100px > width){.x{}}', bpValues).length === 1
  && badMediaBreakpoints('@media (width >= 1101px){.x{}}', bpValues).length === 0
  && badMediaBreakpoints('@media (width >= 1100px){.x{}}', bpValues).length === 1);
ok('负例16：html 内联 JS 宽度/innerWidth===/offsetWidth/matchMedia 拼接',
  badJsWidthComparisons('<script>if(window.innerWidth<=777){}</script>', bpValues).length === 1
  && badJsWidthComparisons('<script>if(window.innerWidth<=1100){}</script>', bpValues).length === 0
  && badJsWidthComparisons('<script>if(window.innerWidth<1101){}</script>', bpValues).length === 0
  && badJsWidthComparisons('<script>if(window.innerWidth<1100){}</script>', bpValues).length === 1
  && badJsWidthComparisons('if (window.innerWidth === 1100) {}').length === 1
  && badJsWidthComparisons('if (el.offsetWidth < 777) {}').length === 1
  && badJsWidthComparisons("matchMedia('(max-width:' + 777 + 'px)')").length === 1
  && badJsWidthComparisons('matchMedia(`(max-width:${777}px)`)').length === 1
  && badJsWidthComparisons("matchMedia('(max-width:48.5625em)')").length === 1
  && badJsWidthComparisons("matchMedia('(max-width:' + BREAKPOINTS.drawer + 'px)')").length === 0);
ok('负例17：VAR(--nope) 函数名大小写不敏感、引用名大小写敏感',
  undefinedVars('.x{color:VAR(--nope)}', definedVars, RUNTIME_VARS).join(',') === '--nope'
  && undefinedVars('.x{color:Var( --Accent )}', definedVars, RUNTIME_VARS).join(',') === '--Accent'
  && undefinedVars('.x{color:VAR(--accent)}', definedVars, RUNTIME_VARS).length === 0
  && varRefs('.x{color:VAR(--accent)}').join(',') === '--accent');


ok('负例18：三元/逻辑分支引号命名色全抓（?/||/&&/??/嵌套/对象 color 键）',
  bareColorHits("const c = ok ? 'red' : 'blue';").length >= 2
  && bareColorHits("const c = x || 'red';").length >= 1
  && bareColorHits("const c = x && 'red';").length >= 1
  && bareColorHits("const c = x ?? 'red';").length >= 1
  && bareColorHits("const c = a ? 'red' : b ? 'blue' : 'green';").length >= 3
  && bareColorHits("rows.push({ color: st === 'flashing' ? 'green' : st });").length >= 1
  && bareColorHits("const c = ok ? '1px solid red' : 'none';").length >= 1
  && bareColorHits('const c = ok ? `red` : `blue`;').length >= 2);
ok('负例18b：分支扫描不误报比较操作数（weather snow 口径）',
  bareColorHits("if (weather === 'snow') {}").length === 0
  && bareColorHits("if ('snow' === weather) {}").length === 0
  && bareColorHits("if (weather !== 'snow' && weather !== 'rain') {}").length === 0
  && bareColorHits("const s = state === 'red' ? 1 : state === 'yellow' ? 2 : 3;").length === 0
  && bareColorHits("if (leftSt === 'green' || mainSt === 'green') tone = OK;").length === 0
  && bareColorHits("const label = ok ? 'snow day' : 'rain day';").length === 0
  && bareColorHits("switch (weather) { case 'snow': break; }").length === 0);
ok('负例19：ctx.fillStyle 三元 + setProperty 反引号/三元全抓',
  bareColorHits("ctx.fillStyle = ok ? 'red' : UI.accent;").length >= 1
  && bareColorHits("ctx.fillStyle = ok ? UI.accent : 'blue';").length >= 1
  && bareColorHits('ctx.fillStyle = `red`;').length >= 1
  && bareColorHits('el.style.setProperty("--brand", `red`);').length >= 1
  && bareColorHits('el.style.setProperty("--brand", ok ? `red` : UI.accent);').length >= 1
  && bareColorHits("el.style.setProperty('--brand', ok ? 'red' : 'blue');").length >= 2
  && bareColorHits('g.addColorStop(0, `red`);').length >= 1);
ok('负例20：0xRRGGBB 计数（壳层新增即红）与非色常量甄别',
  bareColorHits('const c = 0xff0000;').length >= 1
  && bareColorHits('const c = 0XFF0000;').length >= 1
  && bareColorHits('mat.color.setHex(0xffffff);').length >= 1
  && bareColorHits('const id = "0xff0000";').length >= 1
  && bareColorHits('const typeId = "0x000000a1"; const h = 0xd712aa51;').length === 0
  && bareColorHits('mask |= 0x01; const cp = 0x1100;').length === 0
  && read('tools/flowboard/js/vis/theme/tokens.js').match(/\b0[xX][0-9a-fA-F]{6}\b/g).length === 161); /* 前后端合并波 +NPC 车漆 8 色；2026-12-21 高架建模 +3 色；2026-12-22 高架中段重做 +2 色 */
ok('负例21：visualViewport.width/height 入宽度表（正反向/===）',
  badJsWidthComparisons('if (window.visualViewport.width <= 777) {}').length === 1
  && badJsWidthComparisons('if (visualViewport.height < 777) {}').length === 1
  && badJsWidthComparisons('if (777 >= visualViewport.width) {}').length === 1
  && badJsWidthComparisons('if (visualViewport.width === 1100) {}').length === 1
  && badJsWidthComparisons('if (visualViewport.width <= BREAKPOINTS.drawer) {}').length === 0);
ok('负例22：matchMedia 变量化靠字符串字面量断点契约兜底',
  badJsWidthComparisons("const q = '(max-width:777px)'; matchMedia(q);", null, bpValues).length === 1
  && badJsWidthComparisons('const q = `(max-width:${777}px)`; matchMedia(q);', null, bpValues).length === 1
  && badJsWidthComparisons("const q = '(max-width:' + 777 + 'px)'; matchMedia(q);", null, bpValues).length === 1
  && badJsWidthComparisons("const q = '(width <= 777px)'; matchMedia(q);", null, bpValues).length === 1
  && badJsWidthComparisons("const q = '(min-width:778px)'; matchMedia(q);", null, bpValues).length === 1
  && badJsWidthComparisons("const q = '(max-width:1100px)'; matchMedia(q);", null, bpValues).length === 0
  && badJsWidthComparisons("const q = '(min-width:1101px)'; matchMedia(q);", null, bpValues).length === 0
  && badJsWidthComparisons("const q = '(max-width:' + BREAKPOINTS.drawer + 'px)'; matchMedia(q);", null, bpValues).length === 0
  && badJsWidthComparisons("el.innerHTML = '<span style=\"min-width:72px\">x</span>';", null, bpValues).length === 0);
ok('负例23：系统色口径（Canvas/ButtonFace 平台主题色不计裸色）',
  bareColorHits('.x{color:CanvasText;background:Canvas;border-color:ButtonFace}').length === 0
  && bareColorHits('.x{color:LinkText;outline-color:Highlight}').length === 0);
ok('负例24：括号分支命名色继承上下文（?/||/&&/??/假分支/嵌套/CSS串）',
  bareColorHits("const c = ok ? ('red') : ('blue');").length >= 2
  && bareColorHits("const c = x || ('red');").length >= 1
  && bareColorHits("const c = x && ('red');").length >= 1
  && bareColorHits("const c = x ?? ('red');").length >= 1
  && bareColorHits("const c = ok ? (('red')) : x;").length >= 1
  && bareColorHits("const c = ok ? ('1px solid red') : 'none';").length >= 1
  && bareColorHits('const c = ok ? (`red`) : x;').length >= 1);
ok('负例24b：foo(red) 实参盲区不误报（括号前标识符=调用，非分组）',
  bareColorHits("foo('red');").length === 0
  && bareColorHits("paint('red'); el.setColor('blue');").length === 0
  && bareColorHits("const c = ok ? foo('red') : x;").length === 0
  && bareColorHits("const c = ok ? (foo('red')) : x;").length === 0
  && bareColorHits("const c = x || foo('red');").length === 0
  && bareColorHits("if ((weather === 'snow')) {}").length === 0);
ok('负例25：visualViewport?.width/height 可选链入宽度表（正反向/===）',
  badJsWidthComparisons('if (window.visualViewport?.width <= 777) {}').length === 1
  && badJsWidthComparisons('if (visualViewport?.height < 777) {}').length === 1
  && badJsWidthComparisons('if (777 >= visualViewport?.width) {}').length === 1
  && badJsWidthComparisons('if (777 < window.visualViewport?.height) {}').length === 1
  && badJsWidthComparisons('if (visualViewport?.width === 1100) {}').length === 1
  && badJsWidthComparisons('if (visualViewport?.width <= BREAKPOINTS.drawer) {}').length === 0);
ok('登记26：算术宽度盲区（innerWidth-16 等算术表达式不追踪，靠 review）',
  badJsWidthComparisons('if (innerWidth - 16 <= 777) {}').length === 0
  && badJsWidthComparisons('if (innerWidth / 2 < 777) {}').length === 0
  && badJsWidthComparisons('if ((visualViewport?.width - 16) <= 777) {}').length === 0);
ok('R4 TrafficLightView 活例收敛（分支色名走 COLOR_KEYS，无引号色名分支）',
  read('tools/flowboard/js/vis/view/TrafficLightView.js').includes('COLOR_KEYS[2]')
  && !read('tools/flowboard/js/vis/view/TrafficLightView.js').includes("? 'green'")
  && !read('tools/flowboard/js/vis/view/TrafficLightView.js').includes("|| 'red'"));

done();
