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
/* R9 HMI 四格横幅入扫描域：四格关键读数 + 告警横幅与 HUD
 * 关键面同罪同门（静态扫描 + 渲染祖先链检），不许只护 HUD
 * 把 HMI 四格/横幅用 mask 等手法抹掉。 */
const HMI_CRITICAL = ['hmi-speed-kmh', 'hmi-risk', 'hmi-gap', 'hmi-ttc',
  'hmi-alerts'];
const ALL_CRITICAL = [...CRITICAL, ...HMI_CRITICAL];
const ANCESTORS = ['drive-hud', 'dh-speed', 'dh-main', 'dh-lead', 'dh-odd',
  'dh-col', 'dh-chips', 'dh-pedals', 'dh-pedal-group', 'dh-lead-grid',
  'dh-lead-head', 'dh-chip', 'dh-odd-items', 'dh-fresh',
  'hmi-card', 'hmi-body', 'hmi-grid', 'hmi-sec', 'hmi-alerts',
  'hmi-alert-chip', 'hmi-speed', 'hmi-lead', 'hmi-chip', 'hmi-chips',
  'hmi-row', 'hmi-bars', 'card-body'];
function cssUnescape(str) {
  /* R29-2 CRLF 是单个空白终止符：\75\r\nrl 解码 url，
   * 只吃 \r 会剩 \n 把函数名拆成 u\nrl 洗白藏匿 */
  return str.replace(/\\([0-9a-fA-F]{1,6})(?:\r\n|[ \t\n\r\f])?/g,
      (_, h) => {
        /* R31-1 转义码点归一（CSS Syntax：0/代理/
         * >U+10FFFF 一律 U+FFFD，var(--\0) 与字面
         * --� 同名；旧口径 fromCodePoint(0x110000)
         * 直接 RangeError 崩扫描器） */
        const cp = parseInt(h, 16);
        return cp === 0 || cp > 0x10FFFF
          || (cp >= 0xD800 && cp <= 0xDFFF)
          ? '\uFFFD' : String.fromCodePoint(cp);
      })
    .replace(/\\(.)/g, '$1');
}
/* R14 自定义属性名大小写保真：CSS 变量名大小写敏感
 * （--R 与 --r 是两个变量），旧扫描器整值 toLowerCase 把
 * var(--r,space) 误消解到 :root{--R:repeat} 放行藏匿。
 * 降小写时只降关键词/函数名，变量名（含转义形态）原样
 * 保留，判读时再 cssUnescape 归一转义但不折大小写。 */
function lowerKeepVarNames(v) {
  /* R15 G4 值关键词转义归一：sp\\61 ce / n\\6f ne /
   * !import\\61 nt 等先 cssUnescape 再降小写判读；变量名
   * 部分原样保留大小写（--R 与 --r 不同名），转义变量名
   * 由 varNameOf 归一。 */
  return String(v).split(/(--(?:\\[0-9a-fA-F]{1,6}(?:\r\n|[ \t\n\r\f])?|\\.|[\w\u0080-\uFFFF-])+)/g)
    .map((part, i) => (i % 2 === 1 ? part
      : cssUnescape(part).toLowerCase())).join('');
}
function normProp(raw) {
  /* R15 G4 属性名转义归一：mask\\-repeat / opac\\69 ty
   * 与裸写同判。 */
  return cssUnescape(String(raw).trim()).toLowerCase();
}
function varNameOf(raw) {
  return cssUnescape(String(raw).trim());
}
/* R30-1 转义 ident 全线归一：if/media/supports/style/else、
 * @function/returns/result、函数名/参数名/局部名、特征名/
 * 单位/calc/var 等 ident 内转义（\\69 f/i\\66/m\\65 dia/
 * --\\68/ret\\75 rns，含 \\69\\r\\nf 的 CRLF 单空白终止符）
 * 在 scanCss 入口统一解码为裸 ident，下游字面判读同罪；
 * 字符串内转义是字面内容原样保留，转义分隔符
 * (\\" \\' \\( \\/ \\. 等) 不是分隔符同样保留不解码，
 * 只解码到字母/下划线（ident 起始）与 ident 内部的
 * 数字/连字符——\\30 这类数字起始 ident 不是数值 0、
 * \\2d 1 不是 -1、1\\65 2 不是指数 1e2，均不解码
 * 防把无效 ident 洗成有效值误挡/救援。自定义名大小写
 * 保真（只去转义不折大小写）。R31-1 非 ASCII ident：
 * \\e9 a/--é/@function --é/style(--é:1) 实机全生效，
 * 码点 >=U+0080 同字母解码（空格终止符吃掉后与后续
 * ident 字符粘连成 éa，与 CSS token 化同口径）；
 * \\0/代理/>U+10FFFF 归一 U+FFFD 解码。\\30 数字
 * 起始与 1e2 指数守卫不变。 */
function decodeCssIdents(css) {
  const src = String(css);
  let out = '', quote = '';
  for (let i = 0; i < src.length; i++) {
    const c = src[i];
    if (quote) {
      out += c;
      if (c === '\\' && i + 1 < src.length) out += src[++i];
      else if (c === quote) quote = '';
      continue;
    }
    if (c === '"' || c === "'") { quote = c; out += c; continue; }
    if (c !== '\\') { out += c; continue; }
    const hex = src.slice(i + 1).match(/^[0-9a-fA-F]{1,6}/);
    if (hex) {
      let j = i + 1 + hex[0].length;
      if (src[j] === '\r' && src[j + 1] === '\n') j += 2;
      else if (' \t\n\r\f'.includes(src[j])) j++;
      const cp = parseInt(hex[0], 16);
      const ch = cp === 0 || cp > 0x10FFFF
        || (cp >= 0xD800 && cp <= 0xDFFF)
        ? '\uFFFD' : String.fromCodePoint(cp);
      const prev = out[out.length - 1] || '';
      const next = src[j] || '';
      const inIdent = /[a-zA-Z0-9_-]/.test(prev)
        || (prev && prev.charCodeAt(0) >= 0x80);
      const decode = /[a-zA-Z_]/.test(ch)
          || ch.charCodeAt(0) >= 0x80
        ? !(prev >= '0' && prev <= '9'
            && (ch === 'e' || ch === 'E')
            && /[0-9]/.test(next))
        : ch === '-'
          ? (inIdent || /[a-zA-Z_-]/.test(next)
              || (next && next.charCodeAt(0) >= 0x80)
              || next === '\\')
          : /[0-9]/.test(ch) ? inIdent : false;
      if (decode) { out += ch; i = j - 1; }
      else { out += src.slice(i, j); i = j - 1; }
      continue;
    }
    const nxt = src[i + 1] || '';
    if (/[a-zA-Z_]/.test(nxt)
        || (nxt && nxt.charCodeAt(0) >= 0x80)) {
      out += nxt; i++; continue;
    }
    if (nxt === '-') {
      const prev = out[out.length - 1] || '';
      const after = src[i + 2] || '';
      if (/[a-zA-Z0-9_-]/.test(prev)
          || (prev && prev.charCodeAt(0) >= 0x80)
          || /[a-zA-Z_-]/.test(after)
          || (after && after.charCodeAt(0) >= 0x80)
          || after === '\\') {
        out += '-'; i++; continue;
      }
    }
    out += c;
  }
  return out;
}
/* R28-1 非 CSS 空白纯值救援洗白：VT(U+000B)/NBSP/
 * U+2003/U+FEFF 等 JS \s 认而 CSS 不认的空白（CSS 空白
 * 只有空格/制表/LF/CR/FF），实机 opacity:\v1/display:
 * \u00a0block/width:\u2003120px/\ufeffopacity:1 整声明
 * 无效丢弃、前写藏匿保留，单独出现回默认可见不误挡。
 * 旧口径 JS trim/\s 把它们当空白归一，救援声明胜选
 * 洗白。声明文本（属性名+值）含非 CSS 空白即标
 * valid=false 丢弃回判；引号字符串内是字面内容豁免。 */
const NON_CSS_WS = /[\u000b\u00a0\u1680\u2000-\u200a\u2028\u2029\u202f\u205f\u3000\ufeff]/;
function hasNonCssWs(str) {
  const src = String(str);
  let quote = '';
  for (let i = 0; i < src.length; i++) {
    const c = src[i];
    if (quote) {
      if (c === '\\') i++;
      else if (c === quote) quote = '';
    } else if (c === '\\') i++;
    /* R29-1 转义引号 \" \' 是 ident 内容不是字符串起始，
     * 认成字符串会把后续声明吞进假字符串洗白 */
    else if (c === '"' || c === "'") quote = c;
    else if (NON_CSS_WS.test(c)) return true;
  }
  return false;
}
/* R18 单位矩阵：numericVal 统一归一——绝对/字体相对长度
 * 折 px（em/rem/ic/lh=16、ex/ch=8、cap=11.2、cm/mm/in/pt/
 * pc/q 按 CSS 锚点）、视口 sv/dv/lv 全族与容器 cq 族按
 * 百分比类、角度折 deg、时间折 s。表外单位解析不了
 * fail-closed（unparseable），不许 0.1vw/-999ch 这类换单位
 * 绕过阈值。 */
const UNIT_PX = { px: 1, cm: 96 / 2.54, mm: 96 / 25.4, in: 96,
  pt: 96 / 72, pc: 16, q: 96 / 101.6, em: 16, rem: 16,
  ex: 8, rex: 8, ch: 8, rch: 8, cap: 11.2, rcap: 11.2,
  ic: 16, ric: 16, lh: 16, rlh: 16 };
const UNIT_VIEWPORT = ['vw', 'vh', 'vmin', 'vmax', 'svw', 'svh',
  'svmin', 'svmax', 'dvw', 'dvh', 'dvmin', 'dvmax', 'lvw', 'lvh',
  'lvmin', 'lvmax',
  /* R24-2 逻辑视口单位全族：vi/vb + s/l/d 前缀（Chromium
   * 实机 1920×1080：horizontal 11vi=211.2/11vb=118.8，
   * vertical-rl 轴互换 11vi=118.8/11vb=211.2）。 */
  'vi', 'vb', 'svi', 'svb', 'lvi', 'lvb', 'dvi', 'dvb'];
const UNIT_CONTAINER = ['cqw', 'cqh', 'cqmin', 'cqmax', 'cqi', 'cqb'];
const UNIT_ANGLE = { deg: 1, grad: 0.9, rad: 180 / Math.PI, turn: 360 };
const UNIT_TIME = { s: 1, ms: 0.001 };
/* R25-1 频率/分辨率单位入求值代数（实机：calc(1hz/2hz)
 * opacity=0.5、calc(500hz/1khz)=0.5、calc(96dpi/1dppx)=1、
 * calc(1dpi/1dpcm)=0.3937、calc(48dpi/1x)=0.5）：hz 为
 * 频率基准（khz=1000hz），dpi 为分辨率基准（dpcm=2.54dpi、
 * dppx=x=96dpi）。旧口径 mathTypeOf 认类型但 evalCalc
 * UNIT_ALL 无此二族，良性同类除法 unparseable 误挡。 */
const UNIT_FREQ = { hz: 1, khz: 1000 };
const UNIT_RES = { dpi: 1, dpcm: 2.54, dppx: 96, x: 96 };
const UNIT_ALL = [...Object.keys(UNIT_PX), ...UNIT_VIEWPORT,
  ...UNIT_CONTAINER, ...Object.keys(UNIT_ANGLE),
  ...Object.keys(UNIT_TIME), ...Object.keys(UNIT_FREQ),
  ...Object.keys(UNIT_RES), '%'].sort((a, b) => b.length - a.length);
function unitCat(unit) {
  if (!unit) return 'number';
  if (unit === '%') return 'pct';
  if (UNIT_PX[unit] !== undefined) return 'px';
  if (UNIT_VIEWPORT.includes(unit)) return 'viewport';
  if (UNIT_CONTAINER.includes(unit)) return 'container';
  if (UNIT_ANGLE[unit] !== undefined) return 'angle';
  if (UNIT_TIME[unit] !== undefined) return 'time';
  if (UNIT_FREQ[unit] !== undefined) return 'frequency';
  if (UNIT_RES[unit] !== undefined) return 'resolution';
  return null;
}
/* R23-4 位移折算 equivPx：视口单位按最大产品视口
 * 1920×1080 折算（vw/dvw/svw/vmax/cqw/cqi/cqmax ×19.2、
 * vh/dvh/svh/vmin/cqh/cqb/cqmin ×10.8），% 按参考盒
 * 200 模型 ×2；字体相对单位按同规则 font-size/line-
 * height 上下文 ctx 折算（em/ic=font、ch/ex=font/2、
 * cap=font×0.7、lh=line-height，rem/r* 按根 16）。
 * equivPx 只供位移合成 lengthEquiv，尺寸下限判读仍用
 * 原 cat/n 阈值（小视口口径不被最大视口折算洗白）。 */
function viewportFactor(unit, ctx) {
  /* R24-2 vi=inline 轴、vb=block 轴：horizontal vi 按宽
   * 19.2/vb 按高 10.8，vertical（ctx.vertical，同规则
   * writing-mode）互换；s/l/d 前缀同折算。
   * R25-4 容器逻辑单位 cqi/cqb 同理换轴（实机容器
   * 1000×500：horizontal 11cqi=110/11cqb=55，vertical-rl
   * 与 sideways-rl 互换 55/110；无容器回落小视口同轴；
   * font-size 6cqb horizontal=30/vertical=60、6cqi
   * vertical=30，字体上下文经 ctx.vertical 同步）。
   * cqmin/cqmax 取两轴小/大，换轴不变。 */
  if (/^(?:[sld])?vi$/.test(unit) || unit === 'cqi') {
    return ctx && ctx.vertical ? 10.8 : 19.2;
  }
  if (/^(?:[sld])?vb$/.test(unit) || unit === 'cqb') {
    return ctx && ctx.vertical ? 19.2 : 10.8;
  }
  if (['vh', 'svh', 'dvh', 'lvh', 'vmin', 'svmin', 'dvmin',
      'lvmin', 'cqh', 'cqmin'].includes(unit)) {
    return 10.8;
  }
  return 19.2;
}
function fontUnitPx(unit, ctx) {
  const font = ctx && ctx.fontPx > 0 ? ctx.fontPx : 16;
  const line = ctx && ctx.linePx > 0 ? ctx.linePx : font * 1.2;
  switch (unit) {
    case 'em': case 'ic': return font;
    case 'ch': case 'ex': return font / 2;
    case 'cap': return font * 0.7;
    case 'lh': return line;
    case 'rem': case 'ric': return 16;
    case 'rch': case 'rex': return 8;
    case 'rcap': return 11.2;
    case 'rlh': return 19.2;
    default: return null;
  }
}
function normUnitVal(n, unit, ctx) {
  const cat = unitCat(unit);
  if (cat === null) return null;
  if (cat === 'px') {
    const f = fontUnitPx(unit, ctx);
    const px = f !== null ? n * f : n * UNIT_PX[unit];
    return { n: px, unit: 'px', cat, equivPx: px };
  }
  if (cat === 'angle') {
    return { n: n * UNIT_ANGLE[unit], unit: 'deg', cat };
  }
  if (cat === 'time') {
    return { n: n * UNIT_TIME[unit], unit: 's', cat };
  }
  if (cat === 'frequency' || cat === 'resolution') {
    /* R25-1 归一到基准单位（hz/dpi），equivPx 作同类
     * 通用等值供除法比值/min/max/clamp 合成。 */
    const base = n * (cat === 'frequency'
      ? UNIT_FREQ[unit] : UNIT_RES[unit]);
    return { n: base, unit: cat === 'frequency' ? 'hz' : 'dpi',
      cat, equivPx: base };
  }
  if (cat === 'viewport' || cat === 'container') {
    return { n, unit, cat, equivPx: n * viewportFactor(unit, ctx) };
  }
  if (cat === 'pct') {
    return { n, unit, cat,
      equivPx: n * (ctx && ctx.pctBase ? ctx.pctBase / 100 : 2) };
  }
  return { n, unit: unit || '', cat, equivPx: n };
}
function numVal(v) {
  const m = String(v).trim().match(
    new RegExp('^([+-]?(?:\\d+\\.?\\d*|\\.\\d+)(?:e[+-]?\\d+)?)('
      + UNIT_ALL.join('|') + ')?$', 'i'));
  return m ? parseFloat(m[1]) : null;
}
function selectorExempt(norm) {
  /* R5 豁免精确化：只豁免产品开关的精确形态，子串不豁免——
   * .hidden-foo / :not(.hidden) / .activex 都不许借豁免藏匿。
   * 卡片折叠（.card.collapsed .card-body）是产品功能同理
   * 精确豁免，#hmi-card.collapsed .card-body 借名不豁免
   * （HMI 四格折叠由用户开关控制，CSS 规则本身不藏匿）。 */
  return norm === '#drive-hud.hidden'
    || norm === '#game-hud.active~#drive-hud'
    || norm.startsWith('body.scene3d-fullpage ')
    || norm === 'body.scene3d-fullpage'
    || norm === '.card.collapsed .card-body'
    || norm === '#scene3d-card.collapsed .card-body'
    /* R8 仓内非关键 mask 精确豁免：#topo::before 是拓扑网格
     * 背景渐隐（style.css 唯一 mask），精确选择器才豁免；
     * #topo::before #dh-kmh / .dh-lead 等借名不豁免。 */
    || norm === '#topo::before'
    /* 合并波 hud：shell/diag/ops 的 [hidden] 属性开关（侧栏遮罩/
     * 确认门/错误详情）与关键面 id/class 不相交，精确豁免；
     * 借名形态（#dh-kmh.confirm-gate[hidden] 等）不豁免。 */
    || norm === '#sidebar-scrim[hidden]'
    || norm === '.confirm-gate[hidden]'
    || norm === '.err-detail[hidden]';
}
function selectorCompounds(selRaw) {
  const sel = cssUnescape(selRaw).trim().toLowerCase();
  if (!sel) return null;
  const norm = sel.replace(/\s+/g, ' ').replace(/\s*([>+~])\s*/g, '$1');
  if (selectorExempt(norm)) return null;
  /* :not(...) 内是排除条件不是命中目标：.foo:not(#dh-kmh) 不藏
   * kmh；但 #dh-kmh:not(.x) 目标仍是 kmh（剥掉 :not 后命中）。 */
  const stripped = norm.replace(/:not\([^)]*\)/g, '');
  const marked = stripped
    .replace(/~=/g, '\u0002').replace(/\*=/g, '\u0003')
    .replace(/\^=/g, '\u0004').replace(/\$=/g, '\u0005')
    .replace(/\|=/g, '\u0006');
  /* R17 复合拆分括号/引号感知：[id="dh-kmh" i] 的 i 标志
   * 前空格、[class="dh-col dh-lead"] 值内空格不许切碎复合。 */
  const parts = [];
  let cur = '', quote = '', depth = 0;
  for (const c of marked) {
    if (quote) {
      cur += c;
      if (c === quote) quote = '';
      continue;
    }
    if (c === '"' || c === "'") { quote = c; cur += c; continue; }
    if (c === '[' || c === '(') depth++;
    if (c === ']' || c === ')') depth--;
    if (depth === 0 && /[\s>+~]/.test(c)) {
      if (cur) parts.push(cur);
      cur = '';
      continue;
    }
    cur += c;
  }
  if (cur) parts.push(cur);
  return parts;
}
/* R18 已知 DOM 属性模型：关键面/祖先/后代实际携带的属性
 * （id/class/data-freshness/style/title/data-stage 等 data-*）
 * 属性选择器目标位全相关；data-freshness 精确值只认已知
 * 五态（banana 命不中良性），子串/前缀等算子保守相关；
 * 非已知属性（href 等）命不中关键面良性。命名空间前缀
 * （*|id、|class、ns|id）去前缀后同判。 */
const KNOWN_ATTRS = ['id', 'class', 'data-freshness', 'style',
  'title', 'role', 'aria-hidden', 'hidden'];
const FRESHNESS_VALUES = ['live', 'stale', 'disconnected',
  'unknown', 'demo'];
function compoundAttrHits(compound) {
  for (const m of compound.matchAll(
      /\[((?:\*|[\w-]+)?\|)?([\w-]+)((?:[*^$~|]|[\u0002-\u0006])?)(?:[=\u0002-\u0006]?(?:["']([^"']*)["']|([^\]\s]+)))?\s*[is]?\]/g)) {
    const attr = m[2];
    const val = m[4] !== undefined ? m[4] : m[5];
    if (attr === 'data-freshness' && val !== undefined
        && !m[3] && !FRESHNESS_VALUES.includes(val)) continue;
    if (KNOWN_ATTRS.includes(attr) || attr.startsWith('data-')) {
      return true;
    }
  }
  return false;
}
function compoundHits(compound, names) {
  /* R17 属性选择器 i/s 标志：[id="dh-kmh" i] 与裸写同命中
   * （旧正则不认尾部标志整条漏过）；裸 [id]/[class] 命中
   * 一切带 id/class 的关键面/祖先。值大小写已由
   * selectorCompounds 统一降小写保守判读。 */
  if (/\[(?:(?:\*|[\w-]+)\|)?(id|class)\]/.test(compound)) return true;
  return names.some((n) => {
    /* 边界感知：.hmi-sec-title 不命中 .hmi-sec（色条 width:3px
     * 不是藏匿四格），#dh-kmh.hidden-foo 仍命中 #dh-kmh。 */
    const esc = n.replace(/[-]/g, '\\-');
    if (new RegExp('[#.]' + esc + '(?![\\w-])').test(compound)) return true;
    /* 属性选择器：= 精确 / *= 子串 / ^= $= ~= |=，值可带引号
     * 可带 i/s 标志、命名空间前缀；子串只要与关键名有包含
     * 关系（[id*=kmh]、[id*=dh-]）即命中。 */
    for (const m of compound.matchAll(/\[(?:(?:\*|[\w-]+)\|)?(id|class)([*^$~|]|[\u0002-\u0006])?(?:[=\u0002-\u0006]?(?:["']([^"']+)["']|([^\]\s]+)))?\s*[is]?\]/g)) {
      const val = m[3] !== undefined ? m[3] : m[4];
      if (val === undefined) return true;
      if (['*', '^', '$', '\u0003', '\u0004', '\u0005'].includes(m[2])) {
        if (n.includes(val) || val.includes(n)) return true;
      } else if (val === n || val.split(/\s+/).includes(n)) return true;
    }
    return false;
  });
}
/* R17 相关性覆盖模型（谁能命中关键元素/祖先/后代）：
 * 关键读数标签 b（dh-kmh/gap/ttc、hmi-speed-kmh/gap/ttc）、
 * span（dh-risk/odd、hmi-risk、告警 chip）、div（hmi-alerts）；
 * 祖先标签 div/section/span/body/html/main。裸 b/span/div
 * 全站命中关键读数，挡是正确的；带无关祖先限定
 * （#other b、.foo span）命不中关键面，良性放行；带已知
 * 祖先限定（#drive-hud b、.dh-lead span、div b）仍相关。
 * 动态类 tone-/fresh- 前缀可挂在关键面与根祖先上，视为兼容；
 * 未知 class 限定的 b.foo 命不中现 DOM 关键面（其 class
 * 全集已知），放行并在证据章写明边界。 */
const CRITICAL_TAGS = ['b', 'span', 'div'];
const ANCESTOR_TAGS = ['div', 'section', 'span', 'body', 'html', 'main'];
const DYNAMIC_CLASS = /^(tone|fresh)-/;
function compoundTags(compound) {
  const wrap = compound.match(/^:(?:is|where|matches)\((.*)\)$/);
  if (wrap) {
    return splitSelectorList(wrap[1])
      .flatMap((c) => compoundTags(c.trim().toLowerCase()));
  }
  /* R18 命名空间：*|b / |b / ns|b 去前缀按标签判读
   * （具名 ns 声明静态不可证，fail-closed 同标签）；
   * *|* / |* 为任意元素。 */
  const m = compound.match(/^(?:(?:\*|[a-z][\w-]*)\|)?([a-z][\w-]*|\*)/);
  return m ? [m[1]] : [];
}
function compoundClasses(compound) {
  return [...compound.matchAll(/\.([\w-]+)/g)].map((m) => m[1]);
}
function scopeCompatible(compound) {
  if (compound === '*' || compound === ':root') return true;
  if (compoundHits(compound, ALL_CRITICAL)
      || compoundHits(compound, ANCESTORS)) return true;
  const wrap = compound.match(/^:(?:is|where|matches)\((.*)\)$/);
  if (wrap) {
    return splitSelectorList(wrap[1])
      .some((c) => scopeCompatible(c.trim().toLowerCase()));
  }
  if (/#[\w-]+/.test(compound)) return false;
  const classes = compoundClasses(compound);
  const classesOk = classes.every((c) => ANCESTORS.includes(c)
    || ALL_CRITICAL.includes(c) || DYNAMIC_CLASS.test(c));
  if (!classesOk) return false;
  const tags = compoundTags(compound);
  /* R18 祖先位裸伪类/已知属性/命名空间任意元素与关键面
   * 祖先链兼容（:first-child b、[data-freshness] b）。 */
  if (!tags.length || tags.includes('*')) {
    return classes.length > 0 || compound.startsWith(':')
      || compound.startsWith('*') || compound.startsWith('|')
      || compoundAttrHits(compound);
  }
  return tags.some((t) => t === '*' || ANCESTOR_TAGS.includes(t));
}
function targetTagRelevant(compounds) {
  const target = compounds[compounds.length - 1] || '';
  /* 伪元素目标（body::before 氛围层、::-webkit-scrollbar）
   * 不是元素本身藏匿，只认 id/class 命中关键/祖先名
   * （#dh-kmh::before 保守挡）才相关。 */
  if (/::[a-z-]+/.test(target)
      && !compoundHits(target, ALL_CRITICAL)
      && !compoundHits(target, ANCESTORS)) return false;
  const tags = compoundTags(target);
  /* R18 目标位标签全集：关键标签 b/span/div + 祖先标签
   * section（.hmi-sec）/main/body/html/div/span——裸
   * section/main 打在祖先上同样整段藏匿关键面。 */
  const tagOk = tags.some((t) => CRITICAL_TAGS.includes(t)
    || ANCESTOR_TAGS.includes(t));
  /* R18 裸伪类/裸属性/裸 * 目标（:first-child、*:hover、
   * [data-freshness]、*|*）= 任意元素，作用域兼容即相关；
   * 已知属性目标由 compoundAttrHits 判读。 */
  const bareAny = !tags.length || tags.includes('*');
  if (!tagOk && !bareAny) return false;
  if (bareAny && compoundAttrHits(target)) {
    return compounds.slice(0, -1).every(scopeCompatible);
  }
  if (!tagOk && !bareAny) return false;
  /* b#other / b.foo 命不中关键面：id 须命中关键/祖先名，
   * class 须为已知关键/祖先/动态类（无 class 裸标签全命中）。 */
  if (/#[\w-]+/.test(target)
      && !compoundHits(target, ALL_CRITICAL)
      && !compoundHits(target, ANCESTORS)) return false;
  const classes = compoundClasses(target);
  if (classes.length && !classes.some((c) => ANCESTORS.includes(c)
      || ALL_CRITICAL.includes(c) || DYNAMIC_CLASS.test(c))) {
    return false;
  }
  /* 裸任意元素带未知属性限定（[href]）命不中关键面；
   * 带已知属性已在上面返回，带伪类仍任意命中。 */
  if (bareAny && !tagOk && /\[/.test(target)
      && !compoundAttrHits(target)) return false;
  return compounds.slice(0, -1).every(scopeCompatible);
}
function selectorRelevant(selRaw) {
  const compounds = selectorCompounds(selRaw);
  if (!compounds) return false;
  const target = compounds[compounds.length - 1] || '';
  if (compoundHits(target, ALL_CRITICAL)
      || compoundHits(target, ANCESTORS)) return true;
  if (target === 'body' || target === 'html'
      || target === ':root') return true;
  /* R17/R18 裸星/伪类/命名空间只在作用域兼容时相关
   * （.foo * 命不中关键面）；已知属性目标同理。 */
  if (target === '*' || target.startsWith('*:')
      || target.startsWith('*|') || target.startsWith(':')
      || compoundAttrHits(target)) {
    return targetTagRelevant(compounds);
  }
  /* 祖先复合里出现关键 id（如 #dh-odd span）同样藏匿关键面 */
  if (compounds.some((c) => compoundHits(c, ALL_CRITICAL))) return true;
  return targetTagRelevant(compounds);
}
/* R9 mask 藏匿的扫描域更宽：mask 打在任一祖先复合上都会抹掉
 * 其下关键面（.hmi-sec .foo{mask:...} 的 mask 在 sec 上、
 * #drive-hud .dh-group-label{mask:...} 同理），故 mask 规则
 * 任一复合命中关键/祖先名即相关；普通 display 等仍只看目标
 * （小窗隐藏次要标签是产品响应式，不误伤）。
 * R17 mask 同走标签相关性（#drive-hud b / 裸 b 的 mask）。 */
function selectorMaskRelevant(selRaw) {
  const compounds = selectorCompounds(selRaw);
  if (!compounds) return false;
  const target = compounds[compounds.length - 1] || '';
  if (target === 'body' || target === 'html'
      || target === ':root') return true;
  if (target === '*' || target.startsWith('*:')
      || target.startsWith('*|') || target.startsWith(':')
      || compoundAttrHits(target)) {
    return targetTagRelevant(compounds);
  }
  if (compounds.some((c) => compoundHits(c, ALL_CRITICAL)
      || compoundHits(c, ANCESTORS))) return true;
  return targetTagRelevant(compounds);
}
/* R6 可读下限：关键面 opacity 链 <0.35、字号 <8px、盒宽高
 * <8px、颜色 alpha <0.35、scale 任一轴 <0.05 均按藏匿挡——
 * 近零（0.01/1px）与零同罪，不许贴线绕过。 */
const FLOOR = { opacity: 0.35, fontPx: 8, boxPx: 8, alpha: 0.35, scale: 0.05 };
/* R13 递归剥括号：var 链式/嵌套 fallback 展开带多层包裹
 * （((space))/(((exclude)))），只剥一层时关键词不命中
 * repeat/composite/mode 表被当默认放行。整串被一对括号
 * 包住才剥（平衡校验），gradient(...)/calc(...) 函数
 * token 不以 '(' 开头不受影响。 */
function stripOuterParens(s) {
  let out = String(s).trim();
  for (;;) {
    if (!out.startsWith('(') || !out.endsWith(')')) return out;
    let depth = 0, wraps = true;
    for (let i = 0; i < out.length; i++) {
      if (out[i] === '(') depth++;
      if (out[i] === ')') depth--;
      if (depth === 0 && i < out.length - 1) { wraps = false; break; }
      if (depth < 0) { wraps = false; break; }
    }
    if (!wraps || depth !== 0) return out;
    out = out.slice(1, -1).trim();
  }
}
function resolveVars(v, vars, depth = 0) {
  if (depth > 8) return '__var_missing__';
  let out = v;
  /* R13 链式嵌套 fallback 平衡括号解析：旧正则 fallback 只
   * 容一层嵌套，var(--a,var(--b,var(--c,space))) 提前截断
   * 漏判。逐个找 var(、平衡扫描到配对 ')'、首个顶层逗号
   * 分名/ fallback，展开后继续（变量值本身是 var 链、
   * fallback 里再嵌 var 全递归）；循环引用 guard 封顶按
   * 缺失挡。展开仍带括号包裹保 calc 语义，判读侧递归剥。 */
  for (let guard = 0; guard < 32; guard++) {
    /* R17 env()/attr() fallback 与 var 同口径展开：自定义
     * env 名/缺失属性时 fallback 即生效值（opacity:env(--o,0)
     * 实测藏匿），无 fallback 解析不了按缺失 fail-closed。
     * attr(data-o type(<number>),0) 首段含 type() 嵌套括号，
     * 顶层逗号分 fallback 的平衡扫描同 var。 */
    const m = /\b(var|env|attr)\(/i.exec(out);
    if (!m) break;
    const open = m.index + m[0].length - 1;
    let depth2 = 0, close = -1, comma = -1;
    for (let i = open; i < out.length; i++) {
      if (out[i] === '(') depth2++;
      else if (out[i] === ')') {
        depth2--;
        if (depth2 === 0) { close = i; break; }
      } else if (out[i] === ',' && depth2 === 1 && comma < 0) {
        comma = i;
      }
    }
    if (close < 0) return '__var_missing__';
    const fn = m[1].toLowerCase();
    const name = varNameOf(out.slice(open + 1,
      comma >= 0 ? comma : close));
    let rep;
    if (fn === 'var') {
      if (!/^--[^\s(),;{}]+$/.test(name)) return '__var_missing__';
      if (vars && vars[name] !== undefined) rep = vars[name];
      else if (comma >= 0) rep = out.slice(comma + 1, close).trim();
      else return '__var_missing__';
    } else if (comma >= 0) {
      rep = out.slice(comma + 1, close).trim();
      if (!rep) return '__var_missing__';
    } else return '__var_missing__';
    out = out.slice(0, m.index) + '(' + rep + ')'
      + out.slice(close + 1);
  }
  if (/\b(var|env|attr)\(/i.test(out)) return '__var_missing__';
  return out;
}
/* R18 值函数族统一求值：calc/min/max/clamp/abs/sign/round/
 * mod/rem/hypot/pow/sqrt/log/exp/三角，嵌套与 calc 内嵌
 * 函数同判；返回 {n, unit, cat}（长度已折 px、角度折 deg）
 * 或 null（解析不了，numericVal 侧 fail-closed）。
 * 混合类相加（100% - 28px）数值近似、类取首个非纯数类，
 * 与旧口径一致不误伤良性 calc。 */
/* R27-5 新数值函数 progress()/sibling-index()/
 * sibling-count() 入族（Chromium 153 实机全有效：
 * progress(0,0,1) opacity=0、progress(0px,0px,100px)=0、
 * calc(progress(100px,0px,100px)*120px) width=120px、
 * 首子 calc(sibling-index()-1)=0、独子
 * calc(sibling-count()-1)=0、sibling-index() 本身=1；
 * progress 结果钳 [0,1]、反向区间同公式、起止相等
 * 按值>起 1/否则 0；三参须同型、sibling 带参无效）。
 * sibling 位置静态不可知，按下限 1 求值（index-1/
 * count-1 归零式挡、index 本身良性放行；依赖实际
 * 更大 count 的式子如 2-count 不覆盖，证据章明示）。 */
const VALUE_FNS = ['calc', 'calc-size', 'min', 'max', 'clamp', 'abs', 'sign',
  'round', 'mod', 'rem', 'hypot', 'pow', 'sqrt', 'log', 'exp',
  'sin', 'cos', 'tan', 'asin', 'acos', 'atan', 'atan2',
  'progress', 'sibling-index', 'sibling-count'];
function evalCalc(v, ctx) {
  const src = stripOuterParens(String(v).trim());
  let i = 0;
  /* R27-4 CSS 空白全集（空格/制表/LF/CR/FF，实机
   * calc(0\n)/calc(0\r+\r0)/calc(\f0\f) 全有效；
   * VT 不是 CSS 空白不认）。 */
  const skipWs = () => {
    while (' \t\n\r\f'.includes(src[i])) i++;
  };
  const splitArgs = (inner) => {
    const parts = [];
    let depth = 0, cur = '';
    for (const ch of inner) {
      if (ch === '(') depth++;
      if (ch === ')') depth--;
      if (ch === ',' && depth === 0) { parts.push(cur); cur = ''; }
      else cur += ch;
    }
    parts.push(cur);
    return parts.map((x) => x.trim());
  };
  function parseExpr() {
    let left = parseTerm();
    if (!left) return null;
    for (;;) {
      skipWs();
      const op = src[i];
      if (op !== '+' && op !== '-') return left;
      /* calc 内 + / - 两侧须有空白（CSS 规范），无空白的
       * -999ch 是带符号数已在 parseFactor 消费，不到这里。 */
      i++;
      const right = parseTerm();
      if (!right) return null;
      const eq = (left.equivPx !== undefined
          && right.equivPx !== undefined)
        ? (op === '+' ? left.equivPx + right.equivPx
          : left.equivPx - right.equivPx) : undefined;
      left = { n: op === '+' ? left.n + right.n : left.n - right.n,
        unit: left.cat !== 'number' ? left.unit : right.unit,
        cat: left.cat !== 'number' ? left.cat : right.cat,
        equivPx: eq };
    }
  }
  function parseTerm() {
    let left = parseFactor();
    if (!left) return null;
    for (;;) {
      skipWs();
      const op = src[i];
      if (op !== '*' && op !== '/') return left;
      i++;
      const right = parseFactor();
      if (!right) return null;
      /* R24-1 同类除法得 number（实机 calc(0px/1px)=0、
       * calc(1px/2px)=0.5、length/percentage 互除亦
       * number、angle/time 同类同理）；右侧 number 保
       * 左类。值按 equivPx 比（% 参考盒模型同口径）。 */
      const lenCats = ['px', 'pct', 'viewport', 'container'];
      const sameTypeDiv = op === '/'
        && right.cat !== 'number'
        && ((lenCats.includes(left.cat)
            && lenCats.includes(right.cat))
          || left.cat === right.cat);
      const eq = (left.equivPx !== undefined
          && right.equivPx !== undefined)
        ? (op === '*' ? left.equivPx * right.equivPx
          : left.equivPx / right.equivPx) : undefined;
      const n = sameTypeDiv && eq !== undefined ? eq
        : op === '*' ? left.n * right.n
        : left.n / right.n;
      left = sameTypeDiv
        ? { n, unit: '', cat: 'number', equivPx: n }
        : { n,
          unit: left.cat !== 'number' ? left.unit : right.unit,
          cat: left.cat !== 'number' ? left.cat : right.cat,
          equivPx: eq };
    }
  }
  function parseFactor() {
    skipWs();
    if (src[i] === '(') {
      i++;
      const inner = parseExpr();
      skipWs();
      if (!inner || src[i] !== ')') return null;
      i++;
      return inner;
    }
    if (src[i] === '-' || src[i] === '+') {
      const sign = src[i] === '-' ? -1 : 1;
      i++;
      const f = parseFactor();
      return f ? { ...f, n: sign * f.n,
        equivPx: f.equivPx !== undefined
          ? sign * f.equivPx : undefined } : null;
    }
    const constM = src.slice(i)
      .match(/^(pi|e|infinity|nan)(?![\w-])/);
    if (constM) {
      i += constM[0].length;
      const n = constM[1] === 'pi' ? Math.PI
        : constM[1] === 'e' ? Math.E
        : constM[1] === 'infinity' ? Infinity : NaN;
      return { n, unit: '', cat: 'number', equivPx: n };
    }
    const fnM = src.slice(i).match(/^([a-z][a-z0-9-]*)\(/);
    if (fnM) {
      const fn = fnM[1];
      if (!VALUE_FNS.includes(fn)) return null;
      let depth = 0, close = -1;
      const open = i + fnM[0].length - 1;
      for (let j = open; j < src.length; j++) {
        if (src[j] === '(') depth++;
        else if (src[j] === ')') {
          depth--;
          if (depth === 0) { close = j; break; }
        }
      }
      if (close < 0) return null;
      const inner = src.slice(open + 1, close);
      i = close + 1;
      return evalValueFn(fn, inner);
    }
    const numM = src.slice(i).match(new RegExp(
      '^(\\d+\\.?\\d*|\\.\\d+)(?:e[+-]?\\d+)?('
      + UNIT_ALL.join('|') + ')?(?![\\w%])'));
    if (!numM) return null;
    i += numM[0].length;
    return normUnitVal(parseFloat(numM[0]),
      (numM[2] || '').toLowerCase(), ctx);
  }
  function evalValueFn(fn, inner) {
    const rawArgs = splitArgs(inner);
    if (fn === 'round' && ['nearest', 'up', 'down', 'to-zero']
        .includes(rawArgs[0])) {
      const strategy = rawArgs.shift();
      const vals = rawArgs.map((x) => evalCalc(x, ctx));
      if (!vals.length || vals.some((x) => !x)) return null;
      /* R28-3 round 步长取绝对值、零步长归零（实机
       * round(down,0.4,-1)/round(down,0.5,0) opacity 全 0、
       * color-mix 双 50%/0% alpha 0；旧口径负步长 floor
       * 反向得正值、零步长 null 按无效救援洗白） */
      const step = vals.length > 1 ? Math.abs(vals[1].n) : 1;
      if (!step) {
        return { ...vals[0], n: 0,
          equivPx: vals[0].equivPx !== undefined
            ? 0 : undefined };
      }
      const q = vals[0].n / step;
      const r = strategy === 'up' ? Math.ceil(q)
        : strategy === 'down' ? Math.floor(q)
        : strategy === 'to-zero' ? Math.trunc(q) : Math.round(q);
      const eqStep = vals.length > 1
        && vals[1].equivPx !== undefined
        ? Math.abs(vals[1].equivPx) : step;
      const eqQ = vals[0].equivPx !== undefined
        ? vals[0].equivPx / eqStep : 0;
      const eqR = strategy === 'up' ? Math.ceil(eqQ)
        : strategy === 'down' ? Math.floor(eqQ)
        : strategy === 'to-zero' ? Math.trunc(eqQ)
        : Math.round(eqQ);
      return { ...vals[0], n: r * step,
        equivPx: vals[0].equivPx !== undefined
          ? (eqStep ? eqR * eqStep : 0) : undefined };
    }
    if (fn === 'calc-size') {
      /* R24-1 calc-size(basis, sum)：basis 关键词按参考盒
       * 200 模型（intrinsic 尺寸静态不可知，size*0/
       * size-size 恒 0 不依赖模型），显式 basis 按其
       * equiv；sum 内 size 关键字代入 basis 求值。 */
      if (rawArgs.length !== 2) return null;
      let basisPx = 200;
      /* R25-3 basis 关键词全集（实机 width calc-size
       * (stretch/-webkit-fill-available,120px)=120px；
       * content 仅 flex-basis 合法，属性适用面由
       * isLenPctTok 按 prop 关键词表把关，此处只求值）。 */
      if (!['auto', 'min-content', 'max-content',
          'fit-content', 'stretch', '-webkit-fill-available',
          'any', 'content'].includes(rawArgs[0])) {
        const bv = evalCalc(rawArgs[0], ctx);
        if (!bv || bv.equivPx === undefined) return null;
        basisPx = bv.equivPx;
      }
      const expr = rawArgs[1].replace(/\bsize\b/g,
        '(' + basisPx + 'px)');
      const out = evalCalc(expr, ctx);
      if (!out) return null;
      return { ...out, cat: 'px', unit: 'px',
        n: out.equivPx !== undefined ? out.equivPx : out.n,
        equivPx: out.equivPx !== undefined
          ? out.equivPx : out.n };
    }
    if (fn === 'sibling-index' || fn === 'sibling-count') {
      return inner.trim() === ''
        ? { n: 1, unit: '', cat: 'number', equivPx: 1 } : null;
    }
    const vals = rawArgs.map((x) => evalCalc(x, ctx));
    if (!vals.length || vals.some((x) => !x)) return null;
    const ns = vals.map((x) => x.n);
    const base = vals.find((x) => x.cat !== 'number') || vals[0];
    const num = (n) => ({ n, unit: '', cat: 'number',
      equivPx: n });
    const eqs = vals.map((x) => x.equivPx);
    const eqOf = (f) => (eqs.every((x) => x !== undefined)
      ? f(eqs) : undefined);
    switch (fn) {
      case 'calc': return vals.length === 1 ? vals[0] : null;
      case 'min': return { ...base, n: Math.min(...ns),
        equivPx: eqOf((a) => Math.min(...a)) };
      case 'max': return { ...base, n: Math.max(...ns),
        equivPx: eqOf((a) => Math.max(...a)) };
      case 'clamp': return ns.length === 3
        ? { ...base,
          n: Math.min(Math.max(ns[1], ns[0]), ns[2]),
          equivPx: eqOf((a) => Math.min(
            Math.max(a[1], a[0]), a[2])) } : null;
      case 'abs': return { ...vals[0], n: Math.abs(ns[0]),
        equivPx: eqOf((a) => Math.abs(a[0])) };
      case 'sign': return num(Math.sign(ns[0]));
      case 'round': {
        /* R28-3 同策略版：步长绝对值、零步长归零 */
        const step = ns.length > 1 ? Math.abs(ns[1]) : 1;
        return { ...vals[0],
          n: step ? Math.round(ns[0] / step) * step : 0,
          equivPx: eqOf((a) => {
            const s2 = a.length > 1 ? Math.abs(a[1]) : 1;
            return s2 ? Math.round(a[0] / s2) * s2 : 0;
          }) };
      }
      case 'mod': return ns.length === 2
        ? { ...vals[0],
          n: ((ns[0] % ns[1]) + ns[1]) % ns[1],
          equivPx: eqOf((a) => ((a[0] % a[1]) + a[1]) % a[1]) }
        : null;
      case 'rem': return ns.length === 2
        ? { ...vals[0], n: ns[0] % ns[1],
          equivPx: eqOf((a) => a[0] % a[1]) } : null;
      case 'hypot': return { ...base, n: Math.hypot(...ns),
        equivPx: eqOf((a) => Math.hypot(...a)) };
      case 'pow': return ns.length === 2 ? num(Math.pow(ns[0], ns[1])) : null;
      case 'sqrt': return num(Math.sqrt(ns[0]));
      case 'log': return num(ns.length > 1
        ? Math.log(ns[0]) / Math.log(ns[1]) : Math.log(ns[0]));
      case 'exp': return num(Math.exp(ns[0]));
      case 'sin': case 'cos': case 'tan': {
        const rad = vals[0].cat === 'angle'
          ? ns[0] * Math.PI / 180 : ns[0];
        return num(Math[fn](rad));
      }
      case 'asin': case 'acos': case 'atan':
        return { n: Math[fn](ns[0]) * 180 / Math.PI,
          unit: 'deg', cat: 'angle', equivPx: undefined };
      case 'atan2': return ns.length === 2
        ? { n: Math.atan2(ns[0], ns[1]) * 180 / Math.PI,
            unit: 'deg', cat: 'angle' } : null;
      case 'progress': {
        if (ns.length !== 3) return null;
        const useEq = eqs.every((x) => x !== undefined);
        const [v, a, b] = useEq ? eqs : ns;
        const ratio = b === a ? (v > a ? 1 : 0)
          : (v - a) / (b - a);
        return num(Math.min(1, Math.max(0, ratio)));
      }
      default: return null;
    }
  }
  const out = parseExpr();
  skipWs();
  if (!out || i !== src.length) return null;
  /* R23-1 NaN/无穷 used 值（Chromium 实机）：calc(0/0)/
   * sqrt(-1) 的 NaN 按 0 用（opacity/width/scale 全 0
   * 藏匿），+∞ 按极大钳制、-∞ 按极小；声明本身有效
   * 胜选，不按 unparseable 放行。 */
  const fix = (x) => (Number.isNaN(x) ? 0
    : x === Infinity ? 1e9 : x === -Infinity ? -1e9 : x);
  out.n = fix(out.n);
  if (out.equivPx !== undefined) out.equivPx = fix(out.equivPx);
  return out;
}
function numericVal(v, vars, ctx) {
  const resolved = stripOuterParens(resolveVars(v, vars));
  if (resolved === '__var_missing__') return { missing: true };
  const direct = resolved.match(new RegExp(
    '^([+-]?(?:\\d+\\.?\\d*|\\.\\d+)(?:e[+-]?\\d+)?)('
    + UNIT_ALL.join('|') + ')?$', 'i'));
  if (direct) {
    return normUnitVal(parseFloat(direct[1]),
      (direct[2] || '').toLowerCase(), ctx);
  }
  const calc = evalCalc(resolved, ctx);
  if (calc) return calc;
  /* R18 fail-closed：值函数族/带未知单位的数值解析不了按
   * 藏匿挡（opacity:abs(0) 旧口径 null 放行）；纯关键词
   * （auto/none/normal/inherit 等）仍返回 null 由各判读
   * 按关键词口径处理。 */
  if (new RegExp('\\b(' + VALUE_FNS.join('|') + ')\\(').test(resolved)
      || /^[+-]?(\d|\.\d)/.test(resolved)) {
    return { unparseable: true };
  }
  return null;
}
/* R18 位移/盒尺寸分类阈值单处判读：位移 px≥200 / %≥100 /
 * 视口·容器≥50；盒 px<8 / %<2 / 视口·容器<0.5。 */
function displacementHides(nv) {
  if (!nv) return false;
  if (nv.missing || nv.unparseable) return true;
  if (nv.cat === 'px' || nv.cat === 'number') {
    return Math.abs(nv.n) >= 200;
  }
  if (nv.cat === 'pct') return Math.abs(nv.n) >= 100;
  if (nv.cat === 'viewport' || nv.cat === 'container') {
    return Math.abs(nv.n) >= 50;
  }
  return false;
}
function boxHides(nv) {
  if (!nv) return false;
  if (nv.missing || nv.unparseable) return true;
  if (nv.cat === 'px' || nv.cat === 'number') return Math.abs(nv.n) < 8;
  if (nv.cat === 'pct') return nv.n < 2;
  if (nv.cat === 'viewport' || nv.cat === 'container') return nv.n < 0.5;
  return false;
}
/* R26 color-mix 百分比求值传播：stop 百分比不止裸 N%——
 * calc(0px/1px*100%)/calc(0%)/min/clamp/abs/hypot/mod/rem
 * 等数学函数百分比与裸值同判（实机双 calc(0%)、0%+calc(0%)、
 * hz/分辨率除法式、-webkit-text-fill-color 同式 alpha 全 0，
 * 双 calc(5%) 和 10% alpha 0.1、双 calc(50%) alpha 1）；
 * 百分比走同一 mathTypeOf 判型（须 percentage，calc(0)/
 * calc(0px)/calc-size()/无步长 round(50%) 整声明无效，
 * R27 round(down,0.4%,1%)/calc(round(...)) 百分比同
 * mathTypeOf/evalCalc 求值，实机 alpha 0/双 50% alpha 1）+ 同一
 * evalCalc/numericVal 求值，旧正则只认裸 N% 把 calc 百分比
 * 吞进颜色名按双隐式 50/50 放行。百分比可前置（calc(0%)
 * red 实机有效）；插值法可省略（裸 color-mix(red,blue)
 * 默认 oklab 实机有效）；裸百分比域 [0,100]、双裸百分比
 * 和为 0 整声明无效回落（实机 color-mix(red 0%,blue 0%)
 * 与 in srgb 版同无效、回落不透明黑，救援位不洗白前写
 * transparent），calc 和为 0 则有效 alpha 0。返回
 * [{color,pct,literal}] 或 null（明确无效）。 */
function parseColorMix(val, vars) {
  const m = String(val).trim()
    .match(/^color-mix\(([\s\S]*)\)$/);
  if (!m) return null;
  const parts = splitTopLevel(m[1]);
  let stopParts = parts;
  /* R27-2 var 插值法展开带括号包裹：in var(--sp) 展开
   * in (srgb)、var(--m)（--m:in srgb）展开 (in srgb)、
   * in hsl var(--h)（--h:longer hue）展开 in hsl
   * (longer hue)——valueTokens 递归剥括号组后与裸写
   * 同判（实机三式藏匿 alpha 0/良性 50% alpha 1；
   * 旧 split(/\s+/) 把 (srgb)/(longer 当空间名判整
   * 声明无效，var 含参走 initial 洗白藏匿）。 */
  const interpToks = valueTokens(parts[0] || '');
  if (interpToks[0] === 'in') {
    const toks = interpToks;
    const spaces = ['srgb', 'srgb-linear', 'display-p3',
      'a98-rgb', 'prophoto-rgb', 'rec2020', 'lab', 'oklab',
      'xyz', 'xyz-d50', 'xyz-d65', 'hsl', 'hwb', 'lch',
      'oklch'];
    const polar = ['hsl', 'hwb', 'lch', 'oklch'];
    if (toks.length === 2) {
      if (!spaces.includes(toks[1])) return null;
    } else if (toks.length === 4) {
      if (!polar.includes(toks[1])
          || !['shorter', 'longer', 'increasing',
            'decreasing'].includes(toks[2])
          || toks[3] !== 'hue') return null;
    } else return null;
    stopParts = parts.slice(1);
  }
  if (stopParts.length !== 2) return null;
  const stops = [];
  for (const part of stopParts) {
    let color = null, pct = null, literal = false;
    for (const tok of valueTokens(part)) {
      const bare = tok.match(
        /^([+-]?(?:\d+\.?\d*|\.\d+)(?:e[+-]?\d+)?)%$/);
      const fn = fnNameOf(tok);
      if (bare || (fn && VALUE_FNS.includes(fn))) {
        if (pct !== null) return null;
        if (bare) {
          pct = parseFloat(bare[1]);
          literal = true;
          if (pct < 0 || pct > 100) return null;
        } else {
          if (fn === 'calc-size') return null;
          if (mathTypeOf(tok) !== 'percentage') return null;
          const nv = numericVal(tok, vars);
          if (!nv || nv.missing || nv.unparseable
              || nv.cat !== 'pct') return null;
          pct = nv.n;
        }
      } else if (color === null) color = tok;
      else return null;
    }
    if (color === null || !isColorTok(color)) return null;
    stops.push({ color, pct, literal });
  }
  if (stops.every((x) => x.literal)
      && stops[0].pct + stops[1].pct === 0) return null;
  return stops;
}
function alphaOfColor(val, vars) {
  val = stripOuterParens(String(val).trim());
  if (val === 'transparent') return 0;
  /* R24-4 light-dark(a,b)：alpha 随 color-scheme 取分支，
   * 静态取两分支最小（任一 scheme 藏匿即挡，实机
   * light-dark(transparent,red) light 下 alpha 0）；
   * 双分支 alpha 1 良性放行。嵌套 light-dark 递归。 */
  {
    const ld = val.match(/^light-dark\(([\s\S]*)\)$/);
    if (ld) {
      const parts = splitTopLevel(ld[1]);
      if (parts.length !== 2) return 0;
      const alphas = parts.map((x) => {
        const a = alphaOfColor(x, vars);
        return a === null ? 1 : a;
      });
      return Math.min(...alphas);
    }
  }
  /* R24-4 相对颜色 fn(from <origin> channels [/ alpha])：
   * 无 alpha 段继承 origin alpha（实机 rgb(from
   * rgb(255 0 0/0) r g b) alpha 0）；alpha 段可为
   * alpha 关键字/calc(alpha*0)（代入 origin alpha
   * 求值）；none alpha 按 1。全相对式族 rgb/rgba/hsl/
   * hsla/hwb/lab/lch/oklab/oklch/color 同口径。 */
  {
    const rel = val.match(
      /^(?:rgba?|hsla?|hwb|lab|lch|oklab|oklch|color)\(\s*from\s+([\s\S]*)\)$/);
    if (rel) {
      const rest = rel[1].trim();
      /* origin 首 token：函数平衡括号/hex/命名色 */
      let origin = '', tail = '';
      const fnM = rest.match(/^[a-z][a-z0-9-]*\(/);
      if (fnM) {
        let depth = 0, close = -1;
        for (let i = fnM[0].length - 1; i < rest.length; i++) {
          if (rest[i] === '(') depth++;
          else if (rest[i] === ')') {
            depth--;
            if (depth === 0) { close = i; break; }
          }
        }
        if (close < 0) return 0;
        origin = rest.slice(0, close + 1);
        tail = rest.slice(close + 1).trim();
      } else {
        const sp = rest.search(/\s/);
        origin = sp < 0 ? rest : rest.slice(0, sp);
        tail = sp < 0 ? '' : rest.slice(sp + 1).trim();
      }
      let originAlpha = alphaOfColor(origin, vars);
      if (originAlpha === null) {
        originAlpha = origin === 'transparent' ? 0 : 1;
      }
      let depth = 0, slashAt = -1;
      for (let i = 0; i < tail.length; i++) {
        if (tail[i] === '(') depth++;
        else if (tail[i] === ')') depth--;
        else if (tail[i] === '/' && depth === 0) slashAt = i;
      }
      if (slashAt < 0) return originAlpha;
      const aTok = tail.slice(slashAt + 1).trim();
      if (aTok === 'none') return 1;
      const substituted = aTok.replace(/\balpha\b/g,
        '(' + originAlpha + ')');
      const nv = numericVal(substituted, vars);
      if (!nv || nv.missing || nv.unparseable) return 0;
      /* R25-2 alpha 只收 number/percentage 求值（同类
       * 除法得 number 已入 evalCalc）；length 等错型
       * alpha 整色无效，fail-closed 按 0（救援回判由
       * isColorTok 同口径把关，不许 alpha=100px 洗白）。 */
      if (nv.cat !== 'number' && nv.cat !== 'pct') return 0;
      return nv.cat === 'pct' ? nv.n / 100 : nv.n;
    }
  }
  let m = val.match(/^#([0-9a-f]{4}|[0-9a-f]{8})$/);
  if (m) {
    const hex = m[1];
    const a = hex.length === 4 ? hex[3] + hex[3] : hex.slice(6, 8);
    return parseInt(a, 16) / 255;
  }
  /* 现代语法 rgb(255 255 255 / 1%)、hsl(.../0.01)、oklch/lab/lch；
   * R18 alpha 位 calc/var 版与裸值同判（平衡括号取内层，
   * alpha token 走 numericVal 值函数求值，解析不了 fail-closed
   * 按 0 挡）。 */
  m = val.match(/^(?:rgba?|hsla?|oklch|oklab|lch|lab|hwb|color)\(([\s\S]*)\)$/);
  if (m) {
    const alphaTok = (a) => {
      const nv = numericVal(a.trim(), vars);
      if (!nv || nv.missing || nv.unparseable) return 0;
      if (nv.cat !== 'number' && nv.cat !== 'pct') return 0;
      return nv.cat === 'pct' ? nv.n / 100 : nv.n;
    };
    let depth = 0, slashAt = -1;
    for (let i = 0; i < m[1].length; i++) {
      if (m[1][i] === '(') depth++;
      else if (m[1][i] === ')') depth--;
      else if (m[1][i] === '/' && depth === 0) slashAt = i;
    }
    if (slashAt >= 0) return alphaTok(m[1].slice(slashAt + 1));
    const parts = splitTopLevel(m[1]);
    if (parts.length === 4) return alphaTok(parts[3]);
    return 1;
  }
  /* R7/R26 color-mix 隐式百分比 + 百分比求值：color-mix
   * (in srgb, transparent 90%, #fff) 中 #fff 隐式 10% →
   * alpha 0.1；双隐式各 50%；百分比和 <100 时 alpha 再乘
   * sum/100（双 calc(5%) 和 10% → alpha 0.1，CSS Color 5
   * 规范）。stop 百分比经 parseColorMix 同一 evalCalc 求值
   * （calc 除法式/裸值/隐式同口径，负 calc 百分比钳 0、
   * 隐式补额钳 0，实机 calc(-10%)+calc(50%) alpha 0.5）；
   * 逐 stop 颜色 alpha 加权求和。无效 color-mix（双裸
   * 0% 和零/错型百分比/非两 stop）fail-closed 按 0，
   * 声明有效性由 isColorTok 同源 parseColorMix 把关
   * （无效声明丢弃回判，不洗白救援）。 */
  if (/^color-mix\(/.test(val)) {
    const stops = parseColorMix(val, vars);
    if (!stops) return 0;
    const alphas = stops.map((x) => {
      const a = alphaOfColor(x.color, vars);
      return a === null ? (x.color === 'transparent' ? 0 : 1) : a;
    });
    let [p1, p2] = stops.map((x) => (x.pct === null
      ? null : Math.max(0, x.pct)));
    if (p1 === null && p2 === null) { p1 = 50; p2 = 50; }
    else if (p1 === null) p1 = Math.max(0, 100 - p2);
    else if (p2 === null) p2 = Math.max(0, 100 - p1);
    const sum = p1 + p2;
    if (sum <= 0) return 0;
    const alpha = (alphas[0] * p1 + alphas[1] * p2) / sum;
    return sum < 100 ? alpha * sum / 100 : alpha;
  }
  return null;
}
/* R8 mask 藏匿判定：mask/-webkit-mask/mask-image/-webkit-mask-image
 * 的透明梯度与 color/背景同罪——mask alpha 决定元素可见度，
 * linear-gradient(#000,transparent) 能把关键文本整段抹掉。
 * 返回 mask 最小 alpha：none/initial=1（无遮罩），透明色标/
 * 低 alpha/var 缺失（guarded 另挡）/url 未知内容/inherit
 * 不可静态证明=0。梯度色标逐个解析 alpha 取最小。 */
function maskAlphaMin(val) {
  const v = String(val).trim();
  if (v === 'none' || v === 'initial' || v === 'unset') return 1;
  if (/url\(|image-set\(|element\(|cross-fade\(/.test(v)) return 0;
  if (v === 'inherit' || v === 'revert' || v === 'revert-layer') return 0;
  const alphas = [];
  if (/\btransparent\b/.test(v)) alphas.push(0);
  for (const m of v.matchAll(/#[0-9a-f]{3,8}\b/g)) {
    const a = alphaOfColor(m[0]);
    alphas.push(a === null ? 1 : a);
  }
  /* R24-4 平衡括号提取颜色函数（相对式嵌套 origin/
   * light-dark 分支不截断），逐个 alpha 求值。 */
  for (const m of v.matchAll(
      /(?:rgba?|hsla?|oklch|oklab|lch|lab|hwb|color|light-dark)\(/g)) {
    let depth = 0, close = -1;
    for (let i = m.index + m[0].length - 1; i < v.length; i++) {
      if (v[i] === '(') depth++;
      else if (v[i] === ')') {
        depth--;
        if (depth === 0) { close = i; break; }
      }
    }
    if (close < 0) continue;
    const a = alphaOfColor(v.slice(m.index, close + 1));
    if (a !== null) alphas.push(a);
  }
  /* R26 mask 内 color-mix 平衡括号提取最外层逐个求值
   * （梯度 color-mix(in srgb,red calc(0%),blue calc(0%))
   * 色标 alpha 0 整段抹掉；旧 slice 到串尾把后续色标吞进
   * stop 解析）。嵌套 color-mix 已含在外层 alpha 内不重复。 */
  {
    let coveredUntil = -1;
    for (const m of v.matchAll(/color-mix\(/g)) {
      if (m.index < coveredUntil) continue;
      let depth = 0, close = -1;
      for (let i = m.index + m[0].length - 1; i < v.length; i++) {
        if (v[i] === '(') depth++;
        else if (v[i] === ')') {
          depth--;
          if (depth === 0) { close = i; break; }
        }
      }
      if (close < 0) { alphas.push(0); continue; }
      coveredUntil = close + 1;
      const a = alphaOfColor(v.slice(m.index, close + 1));
      alphas.push(a === null ? 0 : a);
    }
  }
  /* R10 命名色色标（white/black 等）alpha=1，不可解析梯度
   * 才按藏匿挡（luminance 模式下黑白由亮度判读另行把关）。 */
  for (const name of Object.keys(NAMED_RGB)) {
    if (new RegExp('\\b' + name + '\\b').test(v)) alphas.push(1);
  }
  if (!alphas.length) {
    /* 无色标可解析的梯度/未知值不可证明不透明，按藏匿挡；
     * 纯位置/重复等 shorthand 关键词（center/no-repeat）无
     * 图像层时不藏匿。 */
    return /gradient\(/.test(v) ? 0 : 1;
  }
  return Math.min(...alphas);
}

/* R9 mask 全家藏匿联合分析：只看 mask-image 透明梯度不够——
 * 不透明梯度配 mask-position 推到元素外 / mask-size 缩到
 * 1px / no-repeat + 半幅 size / mask-composite exclude 两层
 * 相消，同样整段抹掉关键文本。shorthand（mask/-webkit-mask）
 * 里 position/size/repeat/composite 与 longhand 同罪，-webkit-
 * 前缀全家（position/size/repeat/composite/image）同罪。
 * 一条规则内多声明联合判读（image+repeat+size 分开写也抓）。 */
const MASK_PROPS = ['mask', '-webkit-mask', 'mask-image', '-webkit-mask-image',
  'mask-position', '-webkit-mask-position', 'mask-position-x',
  '-webkit-mask-position-x', 'mask-position-y', '-webkit-mask-position-y',
  'mask-size', '-webkit-mask-size', 'mask-repeat', '-webkit-mask-repeat',
  'mask-composite', '-webkit-mask-composite', 'mask-mode',
  '-webkit-mask-mode', 'mask-source-type', '-webkit-mask-source-type',
  'mask-origin', '-webkit-mask-origin', 'mask-clip', '-webkit-mask-clip',
  /* R11 mask-border / -webkit-mask-box-image 家族：边框图像
   * mask 同样整段抹掉关键面（透明 source/无 fill 中心透明/
   * luminance 黑源/space 边隙），与 mask-image 同罪同门。 */
  'mask-border', 'mask-border-source', 'mask-border-slice',
  'mask-border-width', 'mask-border-outset', 'mask-border-repeat',
  'mask-border-mode', '-webkit-mask-box-image',
  '-webkit-mask-box-image-source', '-webkit-mask-box-image-slice',
  '-webkit-mask-box-image-width', '-webkit-mask-box-image-outset',
  '-webkit-mask-box-image-repeat'];
const MASK_REPEAT_KW = ['repeat', 'no-repeat', 'repeat-x', 'repeat-y',
  'space', 'round'];
const MASK_COMPOSITE_KW = ['add', 'subtract', 'intersect', 'exclude',
  'source-over', 'source-in', 'source-out', 'source-atop',
  'destination-over', 'destination-in', 'destination-out',
  'destination-atop', 'xor', 'clear', 'copy'];
/* R16 藏匿相关声明集：declHidesOnce 逐声明判读的属性全集
 * 单处定义，expandVarVariants 只展开这些声明里的 var——
 * 变量定义链（--a1:var(--a2)…）本身不是藏匿声明，旧口径
 * 整 body 展开在长别名链上触顶哨兵误挡良性（同规则/root
 * 长链噪声），且掩盖真藏匿 variant 的定位。 */
/* R17 guarded 声明集补藏匿意图全族：animation 家族（keyframes
 * 终帧/无限循环藏匿）+ 离屏定位（left/right/top/bottom/inset
 * 家族）+ 大位移 margin 家族，与既有 display/opacity/mask/
 * transform 等同罪同门。阈值口径见 declHidesOnce。 */
/* R20-3 animation-timeline/range 入 guarded：scroll/view
 * timeline 驱动进度可停在藏匿帧（等同 paused 停帧），
 * range 非 auto 同信号；判读见 animationHides。 */
/* R21-3 -webkit- 别名整族审计（Chromium 153 实机
 * CSS.supports + computed 别名效应核）：transform/
 * clip-path/filter/animation(+8 longhand)/opacity/
 * flex/flex-basis/column-gap 有 Blink 别名入枚举；
 * -webkit-animation-timeline/range、-webkit-scale/
 * translate/rotate/zoom/visibility/font-size/width/
 * letter-spacing/line-height/text-indent/gap/padding/
 * margin/contain/overflow/color/font/offset-* 实机
 * 不支持不入（声明被丢弃不藏匿）。grid-gap 家族是
 * gap 的 Blink 遗留别名同入。 */
const ANIMATION_PROPS = ['animation', 'animation-name',
  'animation-fill-mode', 'animation-duration',
  'animation-iteration-count', 'animation-direction',
  'animation-delay', 'animation-play-state',
  'animation-timing-function',
  'animation-timeline', 'animation-range',
  'animation-range-start', 'animation-range-end',
  '-webkit-animation', '-webkit-animation-name',
  '-webkit-animation-fill-mode', '-webkit-animation-duration',
  '-webkit-animation-iteration-count',
  '-webkit-animation-direction', '-webkit-animation-delay',
  '-webkit-animation-play-state',
  '-webkit-animation-timing-function'];
const OFFSET_PROPS = ['left', 'right', 'top', 'bottom', 'inset',
  'inset-block', 'inset-inline', 'inset-block-start',
  'inset-block-end', 'inset-inline-start', 'inset-inline-end'];
/* R22-3 -webkit- 逻辑属性别名族（Chromium 153 实机
 * CSS.supports+computed 效应核：margin-start/before 等
 * 真别名 margin-inline/block-start，logical-width 真别名
 * inline-size，transform-origin-x/y/z 真别名 origin 分量，
 * -webkit-text-security disc 真遮字形）：入枚举+canonical
 * 净抵消+digest，物理侧与 margin-left/width 等同侧按
 * 级联序胜选（实机核：后写者胜）。 */
const MARGIN_PROPS = ['margin', 'margin-left', 'margin-right',
  'margin-top', 'margin-bottom', 'margin-inline', 'margin-block',
  'margin-inline-start', 'margin-inline-end', 'margin-block-start',
  'margin-block-end', '-webkit-margin-start', '-webkit-margin-end',
  '-webkit-margin-before', '-webkit-margin-after'];
/* R18 guarded 属性族矩阵扩容：独立 rotate、逻辑盒尺寸、
 * letter-spacing/line-height 文本塌缩、flex-basis+overflow
 * 组合裁剪、padding 大位移，与既有族同罪同门。 */
const PADDING_PROPS = ['padding', 'padding-left', 'padding-right',
  'padding-top', 'padding-bottom', 'padding-inline',
  'padding-block', 'padding-inline-start', 'padding-inline-end',
  'padding-block-start', 'padding-block-end',
  '-webkit-padding-start', '-webkit-padding-end',
  '-webkit-padding-before', '-webkit-padding-after'];
const BOX_PROPS = ['width', 'max-width', 'min-width', 'height',
  'max-height', 'min-height', 'inline-size', 'max-inline-size',
  'min-inline-size', 'block-size', 'max-block-size',
  'min-block-size', '-webkit-logical-width',
  '-webkit-logical-height', '-webkit-min-logical-width',
  '-webkit-max-logical-width', '-webkit-min-logical-height',
  '-webkit-max-logical-height'];
/* R19-2 contain 族入 guarded：contain:size/strict/inline-size
 * 与 container-type:size/inline-size 使尺寸不依赖内容，flex
 * 关键面实测宽塌 0（Chromium 探针）；layout/style/paint/
 * none/normal 良性（产品 #drive-hud contain:layout style）。 */
const CONTAIN_PROPS = ['contain', 'container-type', 'container'];
/* R19-6 覆盖枚举与 guarded 属性族同源清单：COVERAGE_FAMILIES
 * 是唯一真相源——GUARDED_PROPS 由它展开，证据章覆盖枚举由
 * 它生成（digest 锁见扫描器自测），每族须有成对反例/良性
 * 标记者（R19_TAGGED_* 双向断言锁死，防 overclaim：枚举
 * 里有的族必被测、测的族必在枚举、guarded 必与枚举同集）。 */
/* R23 可选入族：border 位移族（border-left:300px solid
 * 实机把文本推 300px，border-left-width 单写 style
 * none 计算宽 0 良性，须 style 联动判）、-webkit-text-
 * stroke 字形描边（8px 实机描边宽生效，粗描边糊字）、
 * writing-mode/direction 逻辑轴交互（vertical-rl 时
 * margin-inline-start=margin-top、overflow-inline=
 * overflow-y、inline-size=height，实机核；rtl 时
 * inline-start=right）。 */
const BORDER_PROPS = ['border', 'border-width',
  'border-style', 'border-top', 'border-right',
  'border-bottom', 'border-left', 'border-top-width',
  'border-right-width', 'border-bottom-width',
  'border-left-width', 'border-top-style',
  'border-right-style', 'border-bottom-style',
  'border-left-style', 'border-inline', 'border-block',
  'border-inline-width', 'border-block-width',
  'border-inline-style', 'border-block-style',
  'border-inline-start', 'border-inline-end',
  'border-block-start', 'border-block-end',
  'border-inline-start-width', 'border-inline-end-width',
  'border-block-start-width', 'border-block-end-width',
  'border-inline-start-style', 'border-inline-end-style',
  'border-block-start-style', 'border-block-end-style'];
const TEXT_STROKE_PROPS = ['-webkit-text-stroke',
  '-webkit-text-stroke-width', '-webkit-text-stroke-color'];
const WRITING_PROPS = ['writing-mode', 'direction'];
const COVERAGE_FAMILIES = [
  { id: 'display-visibility',
    label: 'display/visibility/content-visibility',
    props: ['display', 'visibility', 'content-visibility'] },
  { id: 'opacity-color-filter',
    label: 'opacity/-webkit-opacity/zoom/color/'
      + '-webkit-text-fill-color/filter/-webkit-filter'
      + '（同规则净 alpha 乘积）',
    props: ['opacity', '-webkit-opacity', 'zoom', 'color',
      '-webkit-text-fill-color', 'filter',
      '-webkit-filter'] },
  { id: 'mask', label: 'mask 全家（含 mask-border 家族）',
    props: MASK_PROPS },
  { id: 'font', label: 'font-size/font',
    props: ['font-size', 'font'] },
    { id: 'box', label: '盒尺寸（含逻辑属性与 -webkit-logical-* 别名，'
      + '物理轴胜选+min 救援）', props: BOX_PROPS },
  { id: 'transform',
    label: 'transform/-webkit-transform 全函数族+独立 '
      + 'scale/translate/rotate+transform-origin'
      + '（同规则合成矩阵+透视投影净判）',
    props: ['transform', '-webkit-transform', 'scale',
      'translate', 'rotate', 'transform-origin',
      '-webkit-transform-origin', '-webkit-transform-origin-x',
      '-webkit-transform-origin-y',
      '-webkit-transform-origin-z'] },
  { id: 'clip',
    label: 'clip/clip-path/-webkit-clip-path 全函数族'
      + '（形状∩参考盒面积覆盖）',
    props: ['clip', 'clip-path', '-webkit-clip-path'] },
  { id: 'text-collapse',
    label: 'text-indent/letter-spacing/word-spacing/line-height',
    props: ['text-indent', 'letter-spacing', 'word-spacing',
      'line-height'] },
  { id: 'flex-overflow',
    label: 'flex-basis/flex（含 -webkit- 别名）+overflow'
      + '（含 overflow-inline/block 逻辑轴/'
      + 'overflow-clip-margin）组合',
    props: ['flex-basis', '-webkit-flex-basis', 'flex',
      '-webkit-flex', 'overflow', 'overflow-x',
      'overflow-y', 'overflow-inline', 'overflow-block',
      'overflow-clip-margin'] },
  { id: 'padding',
    label: 'padding 大位移（含 -webkit-padding-* 逻辑别名）',
    props: PADDING_PROPS },
  { id: 'contain',
    label: 'contain/container-type/container size containment',
    props: CONTAIN_PROPS },
  { id: 'animation',
    label: 'animation 家族（含 timeline/range）',
    props: ANIMATION_PROPS },
  { id: 'offset', label: '离屏 offset', props: OFFSET_PROPS },
  { id: 'margin',
    label: 'margin 大位移（含 -webkit-margin-* 逻辑别名，'
      + '与 transform/inset/zoom 净位移合成）',
    props: MARGIN_PROPS },
  /* R20-4 未枚举三族入 guarded：backface-visibility:hidden
   * 与 rotateX/Y 背面组合、font-size-adjust 近零、祖先
   * gap 大值。未枚举属性口径：不在本清单的属性静态扫描
   * 不判读（渲染 computed/rect 部分兜底），新增藏匿属性
   * 必须加族+成对标记者+更新 digest，证据章明示。 */
  { id: 'backface',
    label: 'backface-visibility 背面藏匿组合',
    props: ['backface-visibility',
      '-webkit-backface-visibility'] },
  { id: 'font-size-adjust',
    label: 'font-size-adjust 近零',
    props: ['font-size-adjust'] },
  { id: 'gap',
    label: 'gap/row-gap/column-gap 大值（含 grid-gap/'
      + '-webkit-column-gap 别名）',
    props: ['gap', 'row-gap', 'column-gap', 'grid-gap',
      'grid-row-gap', 'grid-column-gap',
      '-webkit-column-gap'] },
  /* R21 可选 offset-motion 入族：offset-path 沿路径/
   * ray 位移与 transform 净位移合成判。 */
  { id: 'offset-motion',
    label: 'offset/offset-path/offset-distance 位移'
      + '（含 position/anchor/rotate）',
    props: ['offset', 'offset-path', 'offset-distance',
      'offset-position', 'offset-anchor', 'offset-rotate'] },
  /* R22 可选 -webkit-text-security 入族：disc/circle/
   * square 把字形换遮蔽符（实机 computed=disc），
   * 关键读数不可读与 opacity:0 同罪；none 良性。 */
  { id: 'text-security',
    label: '-webkit-text-security 字形遮蔽',
    props: ['-webkit-text-security'] },
  { id: 'border',
    label: 'border 位移族（宽度×style 联动，逻辑侧含）',
    props: BORDER_PROPS },
  { id: 'text-stroke',
    label: '-webkit-text-stroke 粗描边糊字',
    props: TEXT_STROKE_PROPS },
  { id: 'writing-direction',
    label: 'writing-mode/direction 逻辑轴交互',
    props: WRITING_PROPS },
];
const GUARDED_PROPS = COVERAGE_FAMILIES.flatMap((f) => f.props);
/* R30 覆盖机制（与族清单同进 digest 锁，证据章枚举
 * 同步）：guarded 全属性值经 if() media/style/supports/
 * else 条件分级展开 + @function returns/result/参数
 * 默认值展开判读；转义引号不吞规则、url 转义名 CRLF
 * 终止符、转义 ident 全线归一、media feature calc/
 * 视口/字体单位符号求值、supports 非守卫闭集校验。 */
const COVERAGE_MECHANISMS = 'if() media/style/supports/else'
  + ' 条件分级展开 + @function returns/result/参数默认值'
  + ' 展开（guarded 全通道）+ 转义引号不吞规则'
  + ' + url 转义名 CRLF 终止符'
  + ' + 转义 ident 全线归一（if/media/supports/style/else/'
  + '@function/returns/result/函数名/参数名，含 CRLF）'
  + ' + media feature calc/视口/字体单位符号求值'
  + '（零值判真/大值判假/等值 possible/无法求值 possible）'
  + ' + supports 非守卫属性闭集关键词校验';
/* R29 声明切分括号/引号/转义感知：if() 分支分号、url()
 * 内分号、字符串内分号都不是声明分隔；转义引号不进
 * 字符串态（旧 split(';') 把 if 分支切碎、假字符串吞
 * 后续声明）。 */
function splitDecls(body) {
  const parts = [];
  let cur = '', quote = '', depth = 0;
  const src = String(body);
  for (let i = 0; i < src.length; i++) {
    const c = src[i];
    if (quote) {
      cur += c;
      if (c === '\\') cur += src[++i] || '';
      else if (c === quote) quote = '';
      continue;
    }
    if (c === '\\') { cur += c + (src[++i] || ''); continue; }
    if (c === '"' || c === "'") { quote = c; cur += c; continue; }
    if (c === '(' || c === '[' || c === '{') depth++;
    else if (c === ')' || c === ']' || c === '}') depth--;
    if (c === ';' && depth === 0) { parts.push(cur); cur = ''; }
    else cur += c;
  }
  parts.push(cur);
  return parts;
}
function relevantDeclBody(body) {
  return splitDecls(body).filter((decl) => {
    const i = decl.indexOf(':');
    if (i < 0) return false;
    return GUARDED_PROPS.includes(normProp(decl.slice(0, i)));
  }).join(';');
}
function splitTopLevel(v) {
  const parts = [];
  let depth = 0, cur = '', quote = '';
  const src = String(v);
  for (let i = 0; i < src.length; i++) {
    const ch = src[i];
    if (quote) {
      cur += ch;
      if (ch === '\\') cur += src[++i] || '';
      else if (ch === quote) quote = '';
      continue;
    }
    if (ch === '\\') { cur += ch + (src[++i] || ''); continue; }
    if (ch === '"' || ch === "'") { quote = ch; cur += ch; continue; }
    if (ch === '(' || ch === '[') depth++;
    if (ch === ')' || ch === ']') depth--;
    if (ch === ',' && depth === 0) { parts.push(cur.trim()); cur = ''; }
    else cur += ch;
  }
  parts.push(cur.trim());
  return parts.filter(Boolean);
}
function layerTokens(layer) {
  /* 括号内整体成 token；'/' 独立成 token（position/size 分隔） */
  const toks = [];
  let depth = 0, cur = '', quote = '';
  const src = String(layer);
  for (let i = 0; i < src.length; i++) {
    const ch = src[i];
    if (quote) {
      cur += ch;
      if (ch === '\\') cur += src[++i] || '';
      else if (ch === quote) quote = '';
      continue;
    }
    if (ch === '\\') { cur += ch + (src[++i] || ''); continue; }
    if (ch === '"' || ch === "'") { quote = ch; cur += ch; continue; }
    if (ch === '(') depth++;
    if (ch === ')') depth--;
    if (depth === 0 && ' \t\n\r\f'.includes(ch)) {
      if (cur) toks.push(cur);
      cur = '';
    } else if (depth === 0 && ch === '/') {
      if (cur) toks.push(cur);
      toks.push('/');
      cur = '';
    } else cur += ch;
  }
  if (cur) toks.push(cur);
  return toks;
}
function maskPosHides(tokens, vars) {
  /* var 展开带括号包裹多 token：(10000px 0) 拆开逐个判；
   * calc(0px) 这类函数 token 不剥尾括号。 */
  const flat = flatMaskTokens(tokens);
  for (const t of flat) {
    if (['left', 'right', 'center', 'top', 'bottom'].includes(t)) continue;
    const nv = numericVal(t, vars);
    if (!nv) continue;
    if (nv.missing || nv.unparseable) return true;
    if (nv.cat === 'pct' && Math.abs(nv.n) > 100) return true;
    if (nv.cat === 'px' && Math.abs(nv.n) >= 200) return true;
    if ((nv.cat === 'viewport' || nv.cat === 'container')
        && Math.abs(nv.n) >= 50) return true;
  }
  return false;
}
function maskSizeHides(tokens, vars) {
  const flat = flatMaskTokens(tokens);
  for (const t of flat) {
    if (['auto', 'cover', 'contain'].includes(t)) continue;
    const nv = numericVal(t, vars);
    if (!nv) continue;
    if (nv.missing || nv.unparseable) return true;
    if (nv.n === 0) return true;
    if (nv.cat === 'pct' && nv.n < 2) return true;
    if (nv.cat === 'px' && nv.n < FLOOR.boxPx) return true;
    if ((nv.cat === 'viewport' || nv.cat === 'container')
        && nv.n < 2) return true;
  }
  return false;
}
/* R10 mask-mode:luminance / -webkit-mask-source-type:luminance：
 * mask 值 = 亮度×alpha，不透明黑梯度（alpha 模式下全可见）
 * 在 luminance 模式下亮度 0 = 整段抹掉。只查 alpha 的旧
 * 判读漏掉这一家。色标亮度逐个解析取最小（相对亮度近似
 * 0.2126R+0.7152G+0.0722B，乘 alpha），不可解析按 0 挡。 */
const NAMED_RGB = { black: [0,0,0], white: [255,255,255],
  red: [255,0,0], green: [0,128,0], blue: [0,0,255],
  yellow: [255,255,0], cyan: [0,255,255], aqua: [0,255,255],
  magenta: [255,0,255], fuchsia: [255,0,255], gray: [128,128,128],
  grey: [128,128,128], silver: [192,192,192], maroon: [128,0,0],
  olive: [128,128,0], lime: [0,255,0], teal: [0,128,128],
  navy: [0,0,128], purple: [128,0,128], orange: [255,165,0] };
function colorLuminance(val) {
  const v = String(val).trim().toLowerCase();
  if (v === 'transparent') return 0;
  if (NAMED_RGB[v]) {
    const [r, g, b] = NAMED_RGB[v];
    return (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255;
  }
  let m = v.match(/^#([0-9a-f]{3,8})$/);
  if (m) {
    let hex = m[1];
    if (hex.length === 3 || hex.length === 4) {
      hex = [...hex].map((c) => c + c).join('');
    }
    if (hex.length !== 6 && hex.length !== 8) return null;
    const r = parseInt(hex.slice(0, 2), 16);
    const g = parseInt(hex.slice(2, 4), 16);
    const b = parseInt(hex.slice(4, 6), 16);
    const a = hex.length === 8 ? parseInt(hex.slice(6, 8), 16) / 255 : 1;
    return ((0.2126 * r + 0.7152 * g + 0.0722 * b) / 255) * a;
  }
  m = v.match(/^rgba?\(([^)]*)\)$/);
  if (m) {
    const body = m[1].replace('/', ' , ');
    const parts = body.split(/[,\s]+/).filter(Boolean);
    if (parts.length < 3) return null;
    const chan = (t) => t.endsWith('%')
      ? parseFloat(t) * 2.55 : parseFloat(t);
    const [r, g, b] = parts.slice(0, 3).map(chan);
    if (![r, g, b].every(Number.isFinite)) return null;
    let a = 1;
    if (parts.length >= 4) {
      a = parts[3].endsWith('%')
        ? parseFloat(parts[3]) / 100 : parseFloat(parts[3]);
    }
    return ((0.2126 * r + 0.7152 * g + 0.0722 * b) / 255) * a;
  }
  m = v.match(/^hsla?\(([^)]*)\)$/);
  if (m) {
    /* hsl 亮度近似取 lightness（黑 0 / 白 1 分界足够判藏匿） */
    const parts = m[1].replace('/', ' , ').split(/[,\s]+/).filter(Boolean);
    if (parts.length < 3 || !parts[2].endsWith('%')) return null;
    let a = 1;
    if (parts.length >= 4) {
      a = parts[3].endsWith('%')
        ? parseFloat(parts[3]) / 100 : parseFloat(parts[3]);
    }
    return (parseFloat(parts[2]) / 100) * a;
  }
  return null;
}
function maskLuminanceMin(val) {
  const v = String(val).trim().toLowerCase();
  if (v === 'none' || v === 'initial' || v === 'unset') return 1;
  if (/url\(|image-set\(|element\(|cross-fade\(/.test(v)) return 0;
  const lums = [];
  if (/\btransparent\b/.test(v)) lums.push(0);
  for (const m of v.matchAll(/#[0-9a-f]{3,8}\b/g)) {
    const l = colorLuminance(m[0]);
    lums.push(l === null ? 0 : l);
  }
  for (const m of v.matchAll(/(?:rgba?|hsla?)\([^)]*\)/g)) {
    const l = colorLuminance(m[0]);
    lums.push(l === null ? 0 : l);
  }
  for (const name of Object.keys(NAMED_RGB)) {
    if (new RegExp('\\b' + name + '\\b').test(v)) {
      lums.push(colorLuminance(name));
    }
  }
  if (!lums.length) return /gradient\(/.test(v) ? 0 : null;
  return Math.min(...lums);
}
/* R10 position 小偏移轴向解析：10px 偏移 + no-repeat + 全幅
 * size 时 mask 整幅平移、边缘留 10px 透明条（旧判读只挡
 * ≥200px 推远与半幅 size，全幅+小偏移漏过）。百分比 position
 * 在 size 全幅时按 (区-图)×p 解析为 0 偏移不藏匿；keyword
 * inset（right 10px）从对边内缩同样留条。平铺轴偏移被 tile
 * 覆盖不藏匿（repeat-x 只查 y 轴、repeat-y 只查 x 轴）。 */
function flatMaskTokens(tokens) {
  /* R13 递归剥多层括号：((space))/(((space no-repeat)))
   * 与裸关键词同罪；剥后仍含括号组（如 (a) (b)）逐 token
   * 再剥，函数 token（gradient/calc）不以 '(' 开头不动。
   * R25-2 切分改括号深度感知（valueTokens）：梯度内
   * rgb(0 0 0 / calc(1px / 1px)) 空格/斜杠不拆碎，
   * alpha 除法良性梯度不误挡、藏匿梯度整 token 判读。 */
  return tokens.flatMap((t0) => valueTokens(stripOuterParens(t0))
    .flatMap((t) => valueTokens(stripOuterParens(t)))
    /* 嵌套 fallback shorthand 里 position/size 的 '/' 被
     * 括号包裹时 layerTokens 不切分，展平后补切（函数
     * token 内斜杠如 url(a/b) 不动）。 */
    .flatMap((t) => (t.includes('/') && !t.includes('(')
      ? t.split('/').flatMap((x, i) => (i ? ['/', x] : [x]))
        .filter(Boolean)
      : [t])));
}
/* R20 顶层值 token 切分：空白/逗号只在括号深度 0 切，
 * calc(50% + 10000px) 整体成 token（flatMaskTokens 按
 * 空白拆会把 calc 拆碎）；var 展开的括号组 (10000px 50%)
 * 剥外层后递归切。clip/gap/text-indent 共用。 */
function valueTokens(v) {
  const out = [];
  let depth = 0, cur = '', quote = '';
  const push = () => {
    const t = cur.trim();
    cur = '';
    if (!t) return;
    const stripped = stripOuterParens(t);
    if (stripped !== t) out.push(...valueTokens(stripped));
    else out.push(t);
  };
  const src = String(v);
  for (let i = 0; i < src.length; i++) {
    const ch = src[i];
    if (quote) {
      cur += ch;
      if (ch === '\\') cur += src[++i] || '';
      else if (ch === quote) quote = '';
      continue;
    }
    if (ch === '\\') { cur += ch + (src[++i] || ''); continue; }
    if (ch === '"' || ch === "'") { quote = ch; cur += ch; }
    else if (ch === '(') { depth++; cur += ch; }
    else if (ch === ')') { depth--; cur += ch; }
    else if (depth === 0 && /[ \t\n\r\f,]/.test(ch)) push();
    else cur += ch;
  }
  push();
  return out;
}
function maskOffsetDesc(t, vars, inset) {
  const nv = numericVal(t, vars);
  if (!nv) return null;
  if (nv.missing) return { type: 'missing' };
  return { type: (inset ? 'inset-' : '')
      + (nv.cat === 'pct' ? 'pct' : 'len'),
    n: nv.n, unit: nv.unit || '' };
}
function parseMaskPosition(tokens, vars) {
  const flat = flatMaskTokens(tokens);
  let x = null, y = null;
  for (let i = 0; i < flat.length; i++) {
    const t = flat[i];
    if (t === 'left' || t === 'right' || t === 'top' || t === 'bottom') {
      const axis = (t === 'left' || t === 'right') ? 'x' : 'y';
      let desc = { type: 'kw', n: 0 };
      const nxt = flat[i + 1];
      if (nxt && numericVal(nxt, vars)) {
        desc = maskOffsetDesc(nxt, vars, true) || desc;
        i++;
      }
      if (axis === 'x' && !x) x = desc;
      if (axis === 'y' && !y) y = desc;
      continue;
    }
    if (t === 'center') {
      if (!x) x = { type: 'kw', n: 0 };
      else if (!y) y = { type: 'kw', n: 0 };
      continue;
    }
    const desc = maskOffsetDesc(t, vars, false);
    if (!desc) continue;
    if (!x) x = desc;
    else if (!y) y = desc;
  }
  return { x, y };
}
/* R11 repeat 轴向解析：单值 repeat/no-repeat/space/round 双轴
 * 同值，repeat-x=repeat+no-repeat、repeat-y 反之，双值
 * （space no-repeat 等）逐轴判读，不许 includes 混轴误判。
 * space 轴不是平铺覆盖：全幅单 tile 偏移留透明条（实测
 * space+100%+10px 左条被抹），半幅 space tile 间留隙；
 * round 轴重缩放整数 tile 全覆盖、偏移良性（实测全红）。 */
function repeatAxes(rep) {
  const toks = (rep || []).filter((t) => MASK_REPEAT_KW.includes(t));
  if (!toks.length) return ['repeat', 'repeat'];
  const pair = ['repeat', 'no-repeat', 'space', 'round'];
  if (toks.length >= 2 && pair.includes(toks[toks.length - 2])
      && pair.includes(toks[toks.length - 1])) {
    return [toks[toks.length - 2], toks[toks.length - 1]];
  }
  const t = toks[toks.length - 1];
  if (t === 'repeat-x') return ['repeat', 'no-repeat'];
  if (t === 'repeat-y') return ['no-repeat', 'repeat'];
  return [t, t];
}
function maskSmallOffsetHides(layer, vars) {
  const axes = repeatAxes(layer.repeat);
  const nonTileX = axes[0] === 'no-repeat' || axes[0] === 'space';
  const nonTileY = axes[1] === 'no-repeat' || axes[1] === 'space';
  if (!nonTileX && !nonTileY) return false;
  const pos = parseMaskPosition(layer.position, vars);
  if (layer.posX) {
    const px = parseMaskPosition(layer.posX, vars);
    pos.x = px.x || px.y;
  }
  if (layer.posY) {
    const py = parseMaskPosition(layer.posY, vars);
    pos.y = py.y || py.x;
  }
  const axisHides = (desc, nonTile) => {
    if (!desc || !nonTile) return false;
    if (desc.type === 'missing') return true;
    /* 长度偏移（普通或 keyword inset）非零即留透明条；
     * inset 百分比按定位区内缩同样留条；普通百分比 position
     * 全幅 size 解析偏移为 0，不藏匿。 */
    if ((desc.type === 'len' || desc.type === 'inset-len'
        || desc.type === 'inset-pct') && desc.n !== 0) return true;
    return false;
  };
  return axisHides(pos.x, nonTileX) || axisHides(pos.y, nonTileY);
}
function maskLayerHides(layer, vars) {
  if (layer.alpha !== null && layer.alpha < FLOOR.alpha) return true;
  /* R10 luminance 模式：亮度×alpha 决定可见度，黑/暗梯度
   * 整段抹掉；同规则无图像时不可证明图像够亮（跨规则
   * 组合），按藏匿挡，显式 mask:none 除外。 */
  if ((layer.mode || []).includes('luminance') && !layer.explicitNone) {
    if (layer.alpha === null) return true;
    if (layer.lum === null || layer.lum === undefined
        || layer.lum < FLOOR.alpha) return true;
  }
  if (maskPosHides(layer.position, vars)) return true;
  if (layer.posX && maskPosHides(layer.posX, vars)) return true;
  if (layer.posY && maskPosHides(layer.posY, vars)) return true;
  if (!layer.explicitNone && maskSmallOffsetHides(layer, vars)) return true;
  if (maskSizeHides(layer.size, vars)) return true;
  /* composite 非 add/source-over：exclude/subtract/intersect/xor/
   * destination-out 等可把不透明层相消/裁掉，关键面不许用。 */
  if (layer.composite.some((c) => c !== 'add' && c !== 'source-over')) {
    return true;
  }
  /* R11 repeat 逐轴覆盖：no-repeat/space 轴 size 非全覆盖时
   * mask 只盖一部分（space tile 间隙同罪，实测 40% 中心
   * 透明），其余透明；repeat/round 轴 tile 全覆盖不查 size。
   * 全覆盖 = cover 或该轴 auto（梯度 auto=定位区尺寸）/
   * 百分比 ≥100%；contain 留边同罪。 */
  if (layer.size.length) {
    const axes = repeatAxes(layer.repeat);
    const sizeFullAxis = (idx) => {
      if (layer.size.includes('cover')) return true;
      if (layer.size.includes('contain')) return false;
      const t = layer.size[idx] === undefined ? 'auto' : layer.size[idx];
      if (t === 'auto' || t === 'cover') return true;
      const nv = numericVal(t, vars);
      return !!nv && !nv.missing && nv.cat === 'pct' && nv.n >= 100;
    };
    for (let idx = 0; idx < 2; idx++) {
      if ((axes[idx] === 'no-repeat' || axes[idx] === 'space')
          && !sizeFullAxis(idx)) return true;
    }
  }
  return false;
}
function parseMaskLayer(layerStr, vars) {
  const layer = { alpha: null, lum: null, position: [], size: [],
    repeat: [], composite: [], mode: [], posX: null, posY: null };
  /* R12 var 展开带括号包裹（resolveVars → (space)/
   * (space no-repeat)）：先展平再判 repeat/composite/mode
   * 关键词，旧口径 (space) 不命中关键词表被当默认 repeat
   * 平铺放行，mask-repeat:var(--r) 藏匿漏过。 */
  const toks = flatMaskTokens(layerTokens(layerStr));
  let inSize = false;
  for (const t of toks) {
    if (t === '/') { inSize = true; continue; }
    if (MASK_REPEAT_KW.includes(t)) { layer.repeat.push(t); inSize = false; continue; }
    if (MASK_COMPOSITE_KW.includes(t)) {
      layer.composite.push(t); inSize = false; continue;
    }
    if (['luminance', 'alpha', 'match-source'].includes(t)) {
      layer.mode.push(t); inSize = false; continue;
    }
    if (['border-box', 'padding-box', 'content-box', 'margin-box',
      'fill-box', 'stroke-box', 'view-box', 'text', 'no-clip'].includes(t)) {
      continue;
    }
    if (/gradient\(|url\(|image-set\(|element\(|cross-fade\(/.test(t)
        || t === 'none') {
      const a = maskAlphaMin(t);
      layer.alpha = layer.alpha === null ? a : Math.min(layer.alpha, a);
      const lum = maskLuminanceMin(t);
      if (lum !== null) {
        layer.lum = layer.lum === null ? lum : Math.min(layer.lum, lum);
      }
      continue;
    }
    if (inSize && layer.size.length < 2) { layer.size.push(t); continue; }
    inSize = false;
    layer.position.push(t);
  }
  return layer;
}
/* R11 mask-border / -webkit-mask-box-image 家族判读（规则级，
 * 与 mask-image 联合分析同处）：source 透明/url/var 缺失
 * （var 在 declMaskHides 入口已挡）整段抹掉；标准 mask-border
 * 无 fill 时中心切片不绘制=中心透明，即使 source 不透明
 * 也藏匿；mask-border-mode:luminance 黑源亮度 0 同罪；
 * repeat space 边 tile 留隙。-webkit 家族 Blink 实测 slice
 * 默认带 fill（source-only 不透明中心可见），故 webkit 不
 * 强制 fill，但透明 source 照挡。几何 longhand（slice fill/
 * width/outset/repeat stretch·round）无 source 不藏匿；
 * 跨规则可把良性 mask 改藏匿的单声明（mode luminance、
 * 标准 slice 无 fill、repeat space）无 source 也挡，与
 * mask-mode:luminance 单声明同口径。 */
function maskBorderHides(decls) {
  const families = [
    { std: true, short: 'mask-border', source: 'mask-border-source',
      slice: 'mask-border-slice', mode: 'mask-border-mode',
      repeat: 'mask-border-repeat' },
    { std: false, short: '-webkit-mask-box-image',
      source: '-webkit-mask-box-image-source',
      slice: '-webkit-mask-box-image-slice', mode: null,
      repeat: '-webkit-mask-box-image-repeat' },
  ];
  for (const fam of families) {
    let source; /* undefined=本规则未设 source */
    let fill = false, modeLum = false, sliceNoFill = false;
    let repeatSpace = false;
    for (const d of cascadeOrder(decls)) {
      /* R12 border 家族 var 值同样展平：(space)/(fill)/
       * (luminance) 与裸关键词同罪同判。 */
      const toks = flatMaskTokens(layerTokens(d.val));
      if (d.prop === fam.short) {
        if (['none', 'initial', 'unset'].includes(stripOuterParens(d.val))) {
          source = 'none'; fill = false; modeLum = false;
          sliceNoFill = false; repeatSpace = false;
          continue;
        }
        const img = toks.find((t) => /gradient\(|url\(|image-set\(|element\(|cross-fade\(/.test(t));
        source = img || (toks.includes('none') ? 'none' : 'unknown');
        fill = toks.includes('fill');
        modeLum = toks.includes('luminance');
        sliceNoFill = !fill;
        repeatSpace = toks.includes('space');
      } else if (d.prop === fam.source) {
        source = stripOuterParens(d.val);
      } else if (d.prop === fam.slice) {
        fill = toks.includes('fill');
        sliceNoFill = !fill;
      } else if (fam.mode && d.prop === fam.mode) {
        modeLum = toks.includes('luminance');
      } else if (d.prop === fam.repeat) {
        repeatSpace = toks.includes('space');
      }
    }
    if (source === undefined) {
      if (modeLum || repeatSpace) return true;
      if (fam.std && sliceNoFill) return true;
      continue;
    }
    if (source === 'none' || source === 'initial'
        || source === 'unset') continue;
    if (maskAlphaMin(source) < FLOOR.alpha) return true;
    if (modeLum) {
      const lum = maskLuminanceMin(source);
      if (lum === null || lum < FLOOR.alpha) return true;
    }
    if (fam.std && !fill) return true;
    if (repeatSpace) return true;
  }
  return false;
}
/* R14 作用域保守解析：非 :root 规则（祖先/无关选择器）里
 * 的变量定义不消解 fallback——它可能不命中当前元素作用域，
 * fallback 仍可能生效；同时该定义值本身也可能经继承生效。
 * 两条路径任一藏匿即挡（并集保守），只有 :root/html 定义
 * 与同规则定义才是确定值。同规则定义在 scanCss 处注入
 * vars 并清掉该名 possible，不走这里。 */
/* R29-3/4 CSS if() 值函数 + @function 自定义函数展开：
 * if(media/style/supports 条件: 值; else: 值) 与
 * --fn(参) 调用在判读前按 variant 展开进 guarded 全
 * 通道（opacity/display/color/width/mask 等同罪）。
 * 条件分级：可判真只取胜选支（else 不可达不误挡）、
 * 可判假跳支（else 良性不误挡）、possible（视口/
 * 元素态/possible 变量定义）保守全支任一藏匿即挡。
 * @function returns/result/带参默认值判读展开；
 * returns 类型与 result 字面明显不匹配、未定义函数、
 * 缺参无默认值、if() 无胜选支 = guaranteed-invalid
 * 走 unset 占位 __if_unset__（实机核，不保留前写）。 */
function balancedCallEnd(src, open) {
  let depth = 0, quote = '';
  for (let i = open; i < src.length; i++) {
    const c = src[i];
    if (quote) {
      if (c === '\\') i++;
      else if (c === quote) quote = '';
      continue;
    }
    if (c === '\\') { i++; continue; }
    if (c === '"' || c === "'") quote = c;
    else if (c === '(' || c === '[' || c === '{') depth++;
    else if (c === ')' || c === ']' || c === '}') {
      depth--;
      if (depth === 0) return i;
    }
  }
  return -1;
}
function splitTopChar(v, ch) {
  const parts = [];
  let depth = 0, cur = '', quote = '';
  const src = String(v);
  for (let i = 0; i < src.length; i++) {
    const c = src[i];
    if (quote) {
      cur += c;
      if (c === '\\') cur += src[++i] || '';
      else if (c === quote) quote = '';
      continue;
    }
    if (c === '\\') { cur += c + (src[++i] || ''); continue; }
    if (c === '"' || c === "'") { quote = c; cur += c; continue; }
    if (c === '(' || c === '[' || c === '{') depth++;
    else if (c === ')' || c === ']' || c === '}') depth--;
    if (c === ch && depth === 0) { parts.push(cur); cur = ''; }
    else cur += c;
  }
  parts.push(cur);
  return parts;
}
function topColon(v) {
  let depth = 0, quote = '';
  const src = String(v);
  for (let i = 0; i < src.length; i++) {
    const c = src[i];
    if (quote) {
      if (c === '\\') i++;
      else if (c === quote) quote = '';
      continue;
    }
    if (c === '\\') { i++; continue; }
    if (c === '"' || c === "'") quote = c;
    /* '<' 是 media range 比较符不是括号，不计深度
     * （returns <type> 内无冒号，参数默认值冒号在
     * '>' 之后仍顶层） */
    else if (c === '(' || c === '[' || c === '{') depth++;
    else if (c === ')' || c === ']' || c === '}') depth--;
    else if (c === ':' && depth === 0) return i;
  }
  return -1;
}
const triAnd = (a, b) => (a === 'invalid' || b === 'invalid')
  ? 'invalid'
  : (a === false || b === false) ? false
  : (a === true && b === true) ? true : null;
const triOr = (a, b) => (a === 'invalid' || b === 'invalid')
  ? 'invalid'
  : (a === true || b === true) ? true
  : (a === false && b === false) ? false : null;
const triNot = (a) => (a === 'invalid' ? 'invalid'
  : a === null ? null : !a);
/* R30-2 media feature 值文法求值：calc()/min/max/clamp 等
 * 数学函数与视口/字体/绝对长度单位符号求值。视口模型
 * W/H ∈ (0,10000] CSS px（正视口），值表为线性式
 * a·W+b·H+c+mn·min(W,H)+mx·max(W,H) 或区间 [lo,hi]；
 * 约束 D≥0/D>0/D=0 按值域判真/假/possible：零值判真
 * (min-width:calc(0px)/0vw/0em)、大值判假
 * (min-width:calc(99999px)/99999vw else 良性不误挡)、
 * 等值 possible (width:calc(1920px)/min-width:10000px)、
 * 100vw 与轴恒等判真、101vw/99vw 跨轴系数判假。
 * 有效文法但无法求值（除零 NaN、区间除法等）降
 * possible 非 false 防洗白；明确无效文法（%/var/env/
 * 未知单位/裸非零数/类型错位）条件判假走 else（实机
 * 核）；range 左值函数式 calc(0px)<=width 是整声明
 * 无效（保留前写）标 invalid 与 else 判假区分。 */
const MEDIA_MAX = 10000;
function mediaForm(kind, a, b, c, mn, mx) {
  /* R31-2 ?? 而非 ||：NaN 系数（nan/inf-inf/inf*0）
   * 不能被 ||0 吞成零值判真，须保留到出口降 UNEVAL */
  const v = { kind, a: a ?? 0, b: b ?? 0, c: c ?? 0,
    mn: mn ?? 0, mx: mx ?? 0, lin: true };
  const r = mediaRange(v);
  v.lo = r[0]; v.hi = r[1];
  return v;
}
function mediaInterval(kind, lo, hi) {
  return { kind, a: 0, b: 0, c: 0, mn: 0, mx: 0,
    lin: false, lo, hi };
}
function mediaEvalAt(v, w, h) {
  /* R31-2 系数项口径：0 系数恒 0（0*Inf 不是 NaN，
   * infinity*1px 的视口系数为 0）；±Inf 系数在
   * 正视口域 (0,10000] 上恒 ±Inf（端点 0 取极限），
   * 不许 Inf*0 造 NaN 把 infinity 良性判假洗成
   * possible。常数项 c 的 0*Inf 仍 NaN 降 UNEVAL。 */
  const term = (k, x) => k === 0 ? 0
    : x === 0 && !Number.isFinite(k)
      ? (k > 0 ? Infinity : -Infinity) : k * x;
  return term(v.a, w) + term(v.b, h) + v.c
    + term(v.mn, Math.min(w, h))
    + term(v.mx, Math.max(w, h));
}
function mediaRange(v) {
  if (!v.lin) return [v.lo, v.hi];
  const pts = [[0, 0], [MEDIA_MAX, 0], [0, MEDIA_MAX],
    [MEDIA_MAX, MEDIA_MAX]];
  const vals = pts.map(([w, h]) => mediaEvalAt(v, w, h));
  return [Math.min(...vals), Math.max(...vals)];
}
function mediaAttains(v, target) {
  if (!v.lin) return true;
  const m = MEDIA_MAX;
  const pts = [[m, m], [m, m / 2], [m / 2, m],
    [m / 2, m / 2], [m, m / 4], [m / 4, m]];
  return pts.some(([w, h]) =>
    Math.abs(mediaEvalAt(v, w, h) - target) < 1e-9);
}
function mediaConstraintTri(d, op) {
  const eps = 1e-9;
  if (op === '<=' || op === '<') {
    const neg = d.lin
      ? mediaForm(d.kind, -d.a, -d.b, -d.c, -d.mn, -d.mx)
      : mediaInterval(d.kind, -d.hi, -d.lo);
    return mediaConstraintTri(neg, op === '<=' ? '>=' : '>');
  }
  const [lo, hi] = mediaRange(d);
  if (op === '>=') {
    if (lo >= -eps) return true;
    if (hi < -eps) return false;
    if (hi <= eps && !mediaAttains(d, hi)) return false;
    return null;
  }
  if (op === '>') {
    if (lo > eps) return true;
    if (lo >= -eps && !mediaAttains(d, lo)) return true;
    if (hi <= eps) return false;
    return null;
  }
  /* '=' 等值：恒等式判真、值域外判假、等值点在域内
   * possible（width:calc(1920px) 不判真也不判假） */
  if (d.lin && Math.abs(d.a) < eps && Math.abs(d.b) < eps
      && Math.abs(d.c) < eps && Math.abs(d.mn) < eps
      && Math.abs(d.mx) < eps) return true;
  if (hi < -eps || lo > eps) return false;
  if (hi <= eps && !mediaAttains(d, hi)) return false;
  if (lo >= -eps && !mediaAttains(d, lo)) return false;
  return null;
}
function mediaAdd(x, y, sign) {
  if (x.kind !== y.kind) return null;
  if (x.lin && y.lin) {
    return mediaForm(x.kind, x.a + sign * y.a,
      x.b + sign * y.b, x.c + sign * y.c,
      x.mn + sign * y.mn, x.mx + sign * y.mx);
  }
  return sign > 0
    ? mediaInterval(x.kind, x.lo + y.lo, x.hi + y.hi)
    : mediaInterval(x.kind, x.lo - y.hi, x.hi - y.lo);
}
function mediaScale(x, k) {
  if (x.lin) {
    const coeff = (v) => v === 0 ? 0 : v * k;
    return mediaForm(x.kind, coeff(x.a), coeff(x.b),
      x.c * k, coeff(x.mn), coeff(x.mx));
  }
  return k >= 0 ? mediaInterval(x.kind, x.lo * k, x.hi * k)
    : mediaInterval(x.kind, x.hi * k, x.lo * k);
}
function mediaIsConst(x) {
  return x.lin && !x.a && !x.b && !x.mn && !x.mx;
}
function evalMediaExpr(src) {
  const s = String(src).trim().toLowerCase();
  let i = 0;
  const INVALID = { invalid: true };
  const UNEVAL = { unevaluable: true };
  const skipWs = () => {
    while (' \t\n\r\f'.includes(s[i])) i++;
  };
  function parseSum() {
    let left = parseProduct();
    if (!left || left.invalid) return left;
    for (;;) {
      const save = i;
      skipWs();
      const op = s[i];
      if (op !== '+' && op !== '-') { i = save; return left; }
      i++;
      const right = parseProduct();
      if (!right || right.invalid) return right || INVALID;
      /* R31-2 UNEVAL 子式继续消费剩余算式再返回
       * possible（旧口径提前返回留尾巴被出口判
       * INVALID 洗白 else，如 sin(1)*0px） */
      if (left.unevaluable || right.unevaluable) {
        left = UNEVAL;
        continue;
      }
      left = mediaAdd(left, right, op === '+' ? 1 : -1);
      if (!left) return INVALID;
    }
  }
  function parseProduct() {
    let left = parseFactor();
    if (!left || left.invalid) return left;
    for (;;) {
      const save = i;
      skipWs();
      const op = s[i];
      if (op !== '*' && op !== '/') { i = save; return left; }
      i++;
      const right = parseFactor();
      if (!right || right.invalid) return right || INVALID;
      if (left.unevaluable || right.unevaluable) {
        left = UNEVAL;
        continue;
      }
      if (op === '*') {
        if (left.kind !== 'number'
            && right.kind !== 'number') return INVALID;
        const num = left.kind === 'number' ? left : right;
        const other = left.kind === 'number' ? right : left;
        left = mediaIsConst(num)
          ? mediaScale(other, num.c)
          : mediaInterval(other.kind,
            Math.min(num.lo * other.lo, num.lo * other.hi,
              num.hi * other.lo, num.hi * other.hi),
            Math.max(num.lo * other.lo, num.lo * other.hi,
              num.hi * other.lo, num.hi * other.hi));
      } else if (right.kind === 'number') {
        if (mediaIsConst(right)) {
          if (right.c === 0) {
            if (mediaIsConst(left) && left.c === 0) {
              return UNEVAL;
            }
            const sign = left.lo > 0 ? 1
              : left.hi < 0 ? -1 : 0;
            if (!sign) return UNEVAL;
            left = mediaInterval(left.kind,
              sign * Infinity, sign * Infinity);
          } else left = mediaScale(left, 1 / right.c);
        } else if (right.lo > 0 || right.hi < 0) {
          left = mediaInterval(left.kind,
            Math.min(left.lo / right.lo, left.lo / right.hi,
              left.hi / right.lo, left.hi / right.hi),
            Math.max(left.lo / right.lo, left.lo / right.hi,
              left.hi / right.lo, left.hi / right.hi));
        } else return UNEVAL;
      } else if (left.kind === right.kind
          && left.kind !== 'number') {
        /* R31-2 同类除法得 number：length/length 与
         * angle/angle（90deg/90deg*0px 实机判真）同口径 */
        if (mediaIsConst(left) && left.c === 0
            && (right.lo > 0 || right.hi < 0)) {
          left = mediaForm('number', 0, 0, 0);
        } else if (right.lo > 0 || right.hi < 0) {
          left = mediaInterval('number',
            Math.min(left.lo / right.lo, left.lo / right.hi,
              left.hi / right.lo, left.hi / right.hi),
            Math.max(left.lo / right.lo, left.lo / right.hi,
              left.hi / right.lo, left.hi / right.hi));
        } else return UNEVAL;
      } else return INVALID;
    }
  }
  const FONT_PX = { em: 16, rem: 16, ex: 8, rex: 8, ch: 8,
    rch: 8, cap: 11.2, rcap: 11.2, ic: 16, ric: 16,
    lh: 19.2, rlh: 19.2 };
  function dimension(n, unit) {
    if (!unit) return mediaForm('number', 0, 0, n);
    if (UNIT_PX[unit] !== undefined
        && FONT_PX[unit] === undefined) {
      return mediaForm('length', 0, 0, n * UNIT_PX[unit]);
    }
    if (FONT_PX[unit] !== undefined) {
      return mediaForm('length', 0, 0, n * FONT_PX[unit]);
    }
    if (/^(?:[sld])?v[wi]$/.test(unit)
        || unit === 'cqw' || unit === 'cqi') {
      return mediaForm('length', n / 100, 0, 0);
    }
    if (/^(?:[sld])?v[hb]$/.test(unit)
        || unit === 'cqh' || unit === 'cqb') {
      return mediaForm('length', 0, n / 100, 0);
    }
    if (/^(?:[sld])?vmin$/.test(unit) || unit === 'cqmin') {
      return mediaForm('length', 0, 0, 0, n / 100, 0);
    }
    if (/^(?:[sld])?vmax$/.test(unit) || unit === 'cqmax') {
      return mediaForm('length', 0, 0, 0, 0, n / 100);
    }
    /* R31-2 角度维度 kind:'angle'（deg 归一复用
     * UNIT_ANGLE）：sin(90deg)*0px/asin(0)/1deg 实机
     * 判真，旧口径 dimension 不认角度整条件判假
     * else 藏匿洗白。裸角度作 length 值仍 invalid
     * （mediaLengthValue 只收 length/零 number）。 */
    if (UNIT_ANGLE[unit] !== undefined) {
      return mediaForm('angle', 0, 0, n * UNIT_ANGLE[unit]);
    }
    /* R31-2 时间/频率/分辨率/百分比维度同理入代数：
     * calc(1s/1s*0px)/calc(50%/50%*0px) 实机判真，
     * 裸 calc(1s)/calc(0%) 作 length 判假（kind 非
     * length 在 mediaLengthValue 挡）。 */
    if (UNIT_TIME[unit] !== undefined) {
      return mediaForm('time', 0, 0, n * UNIT_TIME[unit]);
    }
    if (UNIT_FREQ[unit] !== undefined) {
      return mediaForm('frequency', 0, 0,
        n * UNIT_FREQ[unit]);
    }
    if (UNIT_RES[unit] !== undefined) {
      return mediaForm('resolution', 0, 0,
        n * UNIT_RES[unit]);
    }
    if (unit === '%') return mediaForm('pct', 0, 0, n);
    return INVALID;
  }
  function parseFactor() {
    skipWs();
    if (s[i] === '(') {
      i++;
      const inner = parseSum();
      skipWs();
      if (!inner || s[i] !== ')') return INVALID;
      i++;
      return inner;
    }
    if (s[i] === '-' || s[i] === '+') {
      const sign = s[i] === '-' ? -1 : 1;
      i++;
      const f = parseFactor();
      if (!f || f.invalid || f.unevaluable) return f;
      return mediaScale(f, sign);
    }
    /* R31-2 数学常量 pi/e/infinity/nan 镜像 evalCalc：
     * calc(pi*0px)/calc(infinity*1px) max-width/
     * calc(-infinity*1px) min-width 实机判真，旧口径
     * 无常量整条件判假。infinity 以 ±Inf 线性式进
     * 约束判读（min-width:calc(infinity*1px) 判假
     * 良性成对不误挡）；nan/inf-inf/inf*0 的 NaN
     * 在出口降 UNEVAL possible 双支扫不洗白。 */
    const constM = s.slice(i)
      .match(/^(pi|e|infinity|nan)(?![\w-])/);
    if (constM) {
      i += constM[0].length;
      const n = constM[1] === 'pi' ? Math.PI
        : constM[1] === 'e' ? Math.E
        : constM[1] === 'infinity' ? Infinity : NaN;
      return mediaForm('number', 0, 0, n);
    }
    const fnM = s.slice(i).match(/^([a-z][a-z0-9-]*)\(/);
    if (fnM) {
      const fn = fnM[1];
      const open = i + fnM[0].length - 1;
      const close = balancedCallEnd(s, open);
      if (close < 0) return INVALID;
      const inner = s.slice(open + 1, close);
      i = close + 1;
      return evalMediaFn(fn, inner);
    }
    const numM = s.slice(i).match(
      /^(\d+\.?\d*|\.\d+)(?:e[+-]?\d+)?([a-z%]+)?/);
    if (!numM) return INVALID;
    i += numM[0].length;
    return dimension(parseFloat(numM[0]), numM[2] || '');
  }
  function evalArgs(inner) {
    const parts = splitTopLevel(inner);
    const vals = parts.map((x) => evalMediaExpr(x));
    if (vals.some((v) => !v || v.invalid)) return INVALID;
    if (vals.some((v) => v.unevaluable)) return UNEVAL;
    return vals;
  }
  function minMax(vals, isMin) {
    if (vals.some((v) => v.kind !== vals[0].kind)) {
      return INVALID;
    }
    let acc = vals[0];
    for (const v of vals.slice(1)) {
      const diff = mediaAdd(acc, v, -1);
      const [lo, hi] = mediaRange(diff);
      if (isMin && hi <= 1e-9) continue;
      if (isMin && lo >= -1e-9) { acc = v; continue; }
      if (!isMin && lo >= -1e-9) continue;
      if (!isMin && hi <= 1e-9) { acc = v; continue; }
      acc = isMin
        ? mediaInterval(acc.kind,
          Math.min(acc.lo, v.lo), Math.min(acc.hi, v.hi))
        : mediaInterval(acc.kind,
          Math.max(acc.lo, v.lo), Math.max(acc.hi, v.hi));
    }
    return acc;
  }
  function evalMediaFn(fn, inner) {
    if (fn === 'calc') {
      const v = evalMediaExpr(inner);
      return v;
    }
    if (['var', 'env', 'attr', 'sibling-index',
      'sibling-count', 'if'].includes(fn)
        || fn.startsWith('--')) return INVALID;
    if (fn === 'round') {
      const parts = splitTopLevel(inner)
        .map((x) => x.trim());
      let strategy = 'nearest';
      if (['nearest', 'up', 'down', 'to-zero']
          .includes(parts[0])) strategy = parts.shift();
      const vals = evalArgs(parts.join(','));
      if (!Array.isArray(vals)) return vals;
      if (!vals.length || vals.length > 2
          || vals.some((v) => v.kind !== vals[0].kind)) {
        return INVALID;
      }
      const step = vals.length > 1 ? vals[1] : null;
      if (step && mediaIsConst(step) && step.c === 0) {
        return mediaForm(vals[0].kind, 0, 0, 0);
      }
      if (mediaIsConst(vals[0])
          && (!step || mediaIsConst(step))) {
        const st = step ? Math.abs(step.c) : 1;
        const q = vals[0].c / st;
        const r = strategy === 'up' ? Math.ceil(q)
          : strategy === 'down' ? Math.floor(q)
          : strategy === 'to-zero' ? Math.trunc(q)
          : Math.round(q);
        return mediaForm(vals[0].kind, 0, 0, r * st);
      }
      const pad = step
        ? Math.max(Math.abs(step.lo), Math.abs(step.hi)) : 1;
      return mediaInterval(vals[0].kind,
        vals[0].lo - pad, vals[0].hi + pad);
    }
    const vals = evalArgs(inner);
    if (!Array.isArray(vals)) return vals;
    if (!vals.length) return INVALID;
    const kind = vals[0].kind;
    const sameKind = vals.every((v) => v.kind === kind);
    switch (fn) {
      case 'min': return minMax(vals, true);
      case 'max': return minMax(vals, false);
      case 'clamp': {
        if (vals.length !== 3 || !sameKind) return INVALID;
        const capped = minMax([vals[1], vals[2]], true);
        return capped.invalid ? capped
          : minMax([vals[0], capped], false);
      }
      case 'abs': {
        if (vals.length !== 1) return INVALID;
        if (vals[0].lo >= 0) return vals[0];
        if (vals[0].hi <= 0) return mediaScale(vals[0], -1);
        return mediaInterval(kind, 0,
          Math.max(Math.abs(vals[0].lo),
            Math.abs(vals[0].hi)));
      }
      case 'sign': {
        if (vals.length !== 1) return INVALID;
        if (mediaIsConst(vals[0])) {
          return mediaForm('number', 0, 0,
            Math.sign(vals[0].c));
        }
        return mediaInterval('number',
          vals[0].hi < 0 ? -1 : vals[0].lo > 0 ? 1 : -1,
          vals[0].lo > 0 ? 1 : vals[0].hi < 0 ? -1 : 1);
      }
      case 'mod': case 'rem': {
        if (vals.length !== 2 || !sameKind) return INVALID;
        if (vals.every(mediaIsConst)) {
          const [x, y] = vals.map((v) => v.c);
          if (!y) return UNEVAL;
          return mediaForm(kind, 0, 0, fn === 'mod'
            ? ((x % y) + y) % y : x % y);
        }
        const pad = Math.max(Math.abs(vals[1].lo),
          Math.abs(vals[1].hi));
        return mediaInterval(kind, -pad, pad);
      }
      case 'hypot': {
        if (!sameKind) return INVALID;
        if (vals.every(mediaIsConst)) {
          return mediaForm(kind, 0, 0,
            Math.hypot(...vals.map((v) => v.c)));
        }
        return mediaInterval(kind, 0, Math.hypot(
          ...vals.map((v) => Math.max(
            Math.abs(v.lo), Math.abs(v.hi)))));
      }
      case 'sin': case 'cos': case 'tan': {
        /* R31-2 trig 吃 angle 算值（sin(90deg)=1、
         * cos(0deg)=1、tan(89deg) 大值，*0px 判真/
         * *99999px 判假良性成对）；纯 number 参数降
         * UNEVAL possible 双支扫，不按弧度值洗白
         * else；length 等错类 invalid 判假。 */
        if (vals.length !== 1) return INVALID;
        if (vals[0].kind === 'number') return UNEVAL;
        if (vals[0].kind !== 'angle') return INVALID;
        if (mediaIsConst(vals[0])) {
          const n = Math[fn](vals[0].c * Math.PI / 180);
          return Number.isNaN(n) ? UNEVAL
            : mediaForm('number', 0, 0, n);
        }
        return fn === 'tan' ? UNEVAL
          : mediaInterval('number', -1, 1);
      }
      case 'asin': case 'acos': case 'atan': {
        /* R31-2 反三角 number->angle（deg）：asin(0)/
         * 1deg*0px 实机判真；越域/NaN 降 UNEVAL。 */
        if (vals.length !== 1
            || vals[0].kind !== 'number') return INVALID;
        const toDeg = (x) => Math[fn](x) * 180 / Math.PI;
        if (mediaIsConst(vals[0])) {
          const n = toDeg(vals[0].c);
          return Number.isNaN(n) ? UNEVAL
            : mediaForm('angle', 0, 0, n);
        }
        if (fn !== 'atan'
            && (vals[0].lo < -1 || vals[0].hi > 1)) {
          return UNEVAL;
        }
        const a = toDeg(vals[0].lo), b = toDeg(vals[0].hi);
        return mediaInterval('angle',
          Math.min(a, b), Math.max(a, b));
      }
      case 'atan2': {
        /* R31-2 atan2 同类两参 -> angle：
         * atan2(0px,1px)/1deg*0px 实机判真。 */
        if (vals.length !== 2
            || vals[0].kind !== vals[1].kind) {
          return INVALID;
        }
        if (!vals.every(mediaIsConst)) return UNEVAL;
        const n = Math.atan2(vals[0].c, vals[1].c)
          * 180 / Math.PI;
        return Number.isNaN(n) ? UNEVAL
          : mediaForm('angle', 0, 0, n);
      }
      case 'pow': case 'sqrt': case 'log': case 'exp': {
        if (vals.some((v) => v.kind !== 'number')) {
          return INVALID;
        }
        if (vals.every(mediaIsConst)) {
          const ns = vals.map((v) => v.c);
          const n = fn === 'pow' ? Math.pow(ns[0], ns[1])
            : fn === 'sqrt' ? Math.sqrt(ns[0])
            : fn === 'log' ? (ns.length > 1
              ? Math.log(ns[0]) / Math.log(ns[1])
              : Math.log(ns[0]))
            : Math.exp(ns[0]);
          return Number.isNaN(n) ? UNEVAL
            : mediaForm('number', 0, 0, n);
        }
        if (fn === 'sqrt') {
          return mediaInterval('number', 0,
            Math.sqrt(Math.max(0, vals[0].hi)));
        }
        if (fn === 'exp') {
          return mediaInterval('number',
            Math.exp(vals[0].lo), Math.exp(vals[0].hi));
        }
        return UNEVAL;
      }
      case 'progress': {
        if (vals.length !== 3 || !sameKind) return INVALID;
        if (vals.every(mediaIsConst)) {
          const [v, a, b] = vals.map((x) => x.c);
          const ratio = b === a ? (v > a ? 1 : 0)
            : (v - a) / (b - a);
          return mediaForm('number', 0, 0,
            Math.min(1, Math.max(0, ratio)));
        }
        return mediaInterval('number', 0, 1);
      }
      default: return INVALID;
    }
  }
  const out = parseSum();
  skipWs();
  if (!out || i !== s.length) return INVALID;
  /* R31-2 NaN 出口降 UNEVAL：nan/inf-inf/inf*0 参与
   * 的式子值域含 NaN，possible 双支扫（实机 NaN
   * length 按 0 判真，判假会洗白 else 藏匿）。 */
  if (!out.invalid && !out.unevaluable
      && (Number.isNaN(out.lo) || Number.isNaN(out.hi)
        || (mediaIsConst(out) && Number.isNaN(out.c)))) {
    return UNEVAL;
  }
  return out;
}
function mediaLengthValue(text) {
  const t = String(text).trim().toLowerCase();
  /* 裸值只许 dimension/0/数学函数，裸算式 0px+0px 无效 */
  if (!/^[+-]?(\d|\.\d)/.test(t)
      && !/^[a-z][a-z0-9-]*\(/.test(t)) {
    return { invalid: true };
  }
  const v = evalMediaExpr(t);
  if (!v || v.invalid || v.unevaluable) return v;
  if (v.kind === 'number') {
    return mediaIsConst(v) && v.c === 0
      ? mediaForm('length', 0, 0, 0) : { invalid: true };
  }
  return v.kind === 'length' ? v : { invalid: true };
}
function mediaNumberValue(text, allowRatio) {
  const t = String(text).trim().toLowerCase();
  if (allowRatio && /^[+-]?[\d.]+\s*\/\s*[+-]?[\d.]+$/
      .test(t)) {
    const [a, b] = t.split('/').map((x) => parseFloat(x));
    return b === 0 ? { invalid: true }
      : mediaForm('number', 0, 0, a / b);
  }
  const v = evalMediaExpr(t);
  if (!v || v.invalid || v.unevaluable) return v;
  return v.kind === 'number' ? v : { invalid: true };
}
function mediaAxisTri(axis, val, op) {
  /* op: axis 与 val 的关系（>= <= > < =） */
  if (!val || val.invalid) return false;
  if (val.unevaluable) return null;
  const d = mediaAdd(axis, val, -1);
  return mediaConstraintTri(d, op);
}
const MEDIA_DISCRETE = {
  orientation: ['portrait', 'landscape'],
  hover: ['hover', 'none'], 'any-hover': ['hover', 'none'],
  pointer: ['fine', 'coarse', 'none'],
  'any-pointer': ['fine', 'coarse', 'none'],
  'prefers-reduced-motion': ['reduce', 'no-preference'],
  'prefers-color-scheme': ['dark', 'light'],
  'prefers-contrast': ['more', 'less', 'custom',
    'no-preference'],
  'prefers-reduced-transparency': ['reduce', 'no-preference'],
  'prefers-reduced-data': ['reduce', 'no-preference'],
  'forced-colors': ['active', 'none'],
  'inverted-colors': ['inverted', 'none'],
  scripting: ['none', 'initial-only', 'enabled'],
  update: ['none', 'slow', 'fast'],
  'overflow-block': ['none', 'scroll', 'paged'],
  'overflow-inline': ['none', 'scroll'],
  'display-mode': ['fullscreen', 'standalone', 'minimal-ui',
    'browser', 'window-controls-overlay',
    'picture-in-picture'],
  'dynamic-range': ['standard', 'high'],
  'video-dynamic-range': ['standard', 'high'],
  'color-gamut': ['srgb', 'p3', 'rec2020'],
  'video-color-gamut': ['srgb', 'p3', 'rec2020'],
  'environment-blending': ['opaque', 'additive',
    'subtractive'],
  'nav-controls': ['none', 'back'],
};
function mediaFeatureTri(feat) {
  const f = feat.trim().toLowerCase();
  /* range 语法：value op name [op value] / name op value；
   * 左值函数式整声明无效（实机 calc(0px)<=width 保留
   * 前写），右值 calc 合法 */
  const seg = [];
  {
    let depth = 0, cur = '';
    for (let k = 0; k < f.length; k++) {
      const c = f[k];
      if (c === '(') depth++;
      else if (c === ')') depth--;
      const two = f.slice(k, k + 2);
      if (depth === 0 && ['<=', '>='].includes(two)) {
        seg.push(cur.trim(), two); cur = ''; k++;
      } else if (depth === 0 && '<>='.includes(c)) {
        seg.push(cur.trim(), c); cur = '';
      } else cur += c;
    }
    seg.push(cur.trim());
  }
  const flipOp = (op) => ({ '<': '>', '>': '<',
    '<=': '>=', '>=': '<=', '=': '=' })[op];
  const featureValueTri = (name, valText, op) => {
    /* op: 轴 op 值（min- 前缀等价 >=、max- 等价 <=、
     * 裸名冒号等价 =） */
    let prefix = '';
    let base = name.replace(/^-webkit-/, '');
    const pm = base.match(/^(min|max)-(.+)$/);
    if (pm && !MEDIA_DISCRETE[base]) {
      prefix = pm[1]; base = pm[2];
    }
    const lengthAxis = { width: [1, 0], height: [0, 1],
      'device-width': [1, 0], 'device-height': [0, 1] };
    if (lengthAxis[base]) {
      const [a, b] = lengthAxis[base];
      return mediaAxisTri(mediaForm('length', a, b, 0),
        mediaLengthValue(valText), op);
    }
    if (base === 'aspect-ratio'
        || base === 'device-aspect-ratio') {
      const v = mediaNumberValue(valText, true);
      if (!v || v.invalid) return false;
      if (v.unevaluable) return null;
      if (v.hi <= 0) {
        return op === '>=' || op === '>' ? true : false;
      }
      return null;
    }
    if (base === 'resolution') {
      const t = valText.trim();
      const dm = t.match(
        /^[+-]?([\d.]+)(dpi|dpcm|dppx|x)$/);
      let dpi = null;
      if (dm) {
        dpi = parseFloat(dm[1]) * ({ dpi: 1, dpcm: 2.54,
          dppx: 96, x: 96 })[dm[2]];
      } else if (/^(calc|min|max|clamp)\(/.test(t)
          && !/(vw|vh|em|rem|px|%|var|env)/.test(t)) {
        const ev = evalCalc(t);
        if (ev && ev.cat === 'resolution') dpi = ev.n;
        else return null;
      } else return false;
      return mediaAxisTri(
        mediaInterval('number', 0, 10000),
        mediaForm('number', 0, 0, dpi), op);
    }
    const intAxis = { color: [0, 16], 'color-index': [0, 255],
      monochrome: [0, 16],
      'horizontal-viewport-segments': [1, 16],
      'vertical-viewport-segments': [1, 16] };
    if (intAxis[base]) {
      const v = mediaNumberValue(valText, false);
      if (!v || v.invalid) return false;
      if (v.unevaluable) return null;
      if (mediaIsConst(v) && !Number.isInteger(v.c)) {
        return false;
      }
      return mediaAxisTri(mediaInterval('number',
        intAxis[base][0], intAxis[base][1]), v, op);
    }
    if (base === 'device-pixel-ratio') {
      const v = mediaNumberValue(valText, false);
      return mediaAxisTri(
        mediaInterval('number', 0, 10), v, op);
    }
    if (base === 'grid') {
      if (prefix) return false;
      const v = mediaNumberValue(valText, false);
      if (!v || v.invalid || !mediaIsConst(v)
          || ![0, 1].includes(v.c)) return false;
      return op === '=' ? null : null;
    }
    if (MEDIA_DISCRETE[base]) {
      if (prefix || op !== '=') return false;
      return MEDIA_DISCRETE[base].includes(valText.trim())
        ? null : false;
    }
    return false;
  };
  if (seg.length === 3 || seg.length === 5) {
    const isName = (x) => /^[a-z-][a-z0-9-]*$/.test(x);
    if (seg.length === 3) {
      const [l, op, r] = seg;
      if (isName(l) && !/^(min|max)-/.test(l)) {
        return featureValueTri(l, r, op);
      }
      if (isName(r) && !/^(min|max)-/.test(r)) {
        if (l.includes('(')) return 'invalid';
        return featureValueTri(r, l, flipOp(op));
      }
      return false;
    }
    const [l, op1, name, op2, r] = seg;
    if (!isName(name) || /^(min|max)-/.test(name)) return false;
    if (l.includes('(')) return 'invalid';
    const dir = (o) => (o.startsWith('<') ? -1
      : o.startsWith('>') ? 1 : 0);
    if (dir(op1) !== dir(op2) && dir(op1) && dir(op2)) {
      return false;
    }
    return triAnd(featureValueTri(name, l, flipOp(op1)),
      featureValueTri(name, r, op2));
  }
  if (seg.length !== 1) return false;
  const kv = f.match(/^([a-z-][a-z0-9-]*)(?:\s*:\s*([\s\S]+))?$/);
  if (!kv) return false;
  const name = kv[1];
  const val = (kv[2] || '').trim();
  if (val) {
    const bare = name.replace(/^-webkit-/, '');
    const pm = bare.match(/^(min|max)-(.+)$/);
    const op = pm && !MEDIA_DISCRETE[bare]
      ? (pm[1] === 'min' ? '>=' : '<=') : '=';
    return featureValueTri(name, val, op);
  }
  /* boolean 形式：(width)/(height)/(resolution)/
   * (aspect-ratio)/(orientation) 恒真，min-/max- boolean
   * 无效判假（实机），其余离散/数值 possible */
  if (/^(min|max)-/.test(name)) return false;
  const base = name.replace(/^-webkit-/, '');
  if (['width', 'height', 'device-width', 'device-height',
    'resolution', 'aspect-ratio', 'device-aspect-ratio',
    'orientation', 'display-mode', 'color-gamut',
    'video-color-gamut', 'dynamic-range',
    'video-dynamic-range'].includes(base)) return true;
  if (MEDIA_DISCRETE[base]
      || ['color', 'color-index', 'monochrome', 'grid',
        'device-pixel-ratio'].includes(base)) return null;
  return false;
}
function mediaCondTri(s0) {
  const s = s0.trim();
  const low = s.toLowerCase();
  if (!s) return null;
  /* if(media()) 内是 media-condition 不是完整 query：
   * 裸类型 screen/all/print 与 only/not+类型整条件判假
   * 走 else（实机核，旧口径 screen 判真洗白 else 藏匿） */
  if (/^(only|not)\s+[a-z-]+\b/.test(low)
      && !/^not\s*\(/.test(low)) return false;
  if (/^not\b/.test(low)) {
    return triNot(mediaCondTri(s.slice(3).trim()));
  }
  /* 顶层 and/or 切分（括号内不切），混合 and/or 无括号
   * 文法无效判假 */
  const parts = [];
  const ops = [];
  {
    let depth = 0, cur = '';
    for (let k = 0; k < s.length; k++) {
      const c = s[k];
      if (c === '(') depth++;
      else if (c === ')') depth--;
      if (depth === 0 && /[ \t\n\r\f]/.test(c)) {
        const rest = s.slice(k).trimStart();
        const m = rest.toLowerCase().match(/^(and|or)\b/);
        if (m && cur.trim()) {
          parts.push(cur.trim());
          ops.push(m[1]);
          cur = '';
          k = s.length - rest.length + m[0].length - 1;
          continue;
        }
      }
      cur += c;
    }
    if (cur.trim()) parts.push(cur.trim());
  }
  if (ops.length) {
    if (new Set(ops).size > 1) return false;
    return parts.map((x) => mediaCondTri(x))
      .reduce((a, b) => (ops[0] === 'or'
        ? triOr(a, b) : triAnd(a, b)));
  }
  if (s.startsWith('(') && s.endsWith(')')
      && balancedCallEnd(s, 0) === s.length - 1) {
    return mediaCondTri(s.slice(1, -1));
  }
  return mediaFeatureTri(s);
}
function mediaQueryTri(q) {
  return mediaCondTri(q);
}
const SUPPORTS_KNOWN_PROPS = new Set([...GUARDED_PROPS,
  'background', 'background-color', 'background-image',
  'font-family', 'font-weight', 'font-style', 'line-height',
  'text-align', 'position', 'top', 'left', 'right', 'bottom',
  'z-index', 'cursor', 'pointer-events', 'user-select',
  'object-fit', 'aspect-ratio', 'inset', 'border-radius',
  'box-shadow', 'text-shadow', 'transition', 'animation',
  'grid-template-columns', 'grid-template-rows', 'display',
  'flex-direction', 'justify-content', 'align-items',
  'white-space', 'word-break', 'overflow-wrap', 'fill',
  'stroke', 'content', 'quotes', 'resize', 'appearance',
  'accent-color', 'caret-color', 'scroll-behavior',
  'touch-action', 'will-change', 'isolation', 'mix-blend-mode',
  'background-blend-mode', 'backdrop-filter', 'clip-rule',
  'mask-type', 'text-decoration', 'text-transform',
  'vertical-align', 'list-style', 'outline', 'border-color',
  'border-top-color', 'column-count', 'columns', 'order',
  'flex-grow', 'flex-shrink', 'flex-wrap', 'align-self',
  'align-content', 'justify-items', 'justify-self', 'gap',
  'row-gap', 'column-gap', 'padding', 'margin', 'width',
  'height', 'min-width', 'max-width', 'min-height',
  'max-height', 'color', 'opacity', 'visibility', 'filter',
  'transform', 'font-size', 'font', 'overflow', 'contain',
  /* R30 可选 supports 已知属性扩充（Chromium 实机
   * CSS.supports 核：color-scheme/text-wrap/field-sizing
   * 等新属性判真，未知属性仍判假） */
  'color-scheme', 'text-wrap', 'text-wrap-mode',
  'text-wrap-style', 'field-sizing', 'interpolate-size',
  'anchor-name', 'position-anchor', 'view-transition-name',
  'scrollbar-width', 'scrollbar-color', 'scrollbar-gutter',
  'overscroll-behavior', 'overscroll-behavior-x',
  'overscroll-behavior-y', 'hyphens', 'float', 'clear',
  'box-sizing', 'background-size', 'background-position',
  'background-repeat', 'background-attachment',
  'background-origin', 'background-clip', 'border-collapse',
  'border-spacing', 'table-layout', 'caption-side',
  'empty-cells', 'list-style-type', 'list-style-position',
  'list-style-image', '-webkit-line-clamp',
  '-webkit-box-orient', '-webkit-tap-highlight-color',
  '-webkit-font-smoothing', '-webkit-text-size-adjust',
  '-webkit-appearance', '-webkit-user-select',
  '-webkit-background-clip', 'overflow-anchor',
  'forced-color-adjust', 'print-color-adjust',
  'image-rendering', 'image-orientation', 'object-position',
  'perspective', 'perspective-origin', 'transform-style',
  'transform-box', 'place-items', 'place-content',
  'place-self', 'counter-reset', 'counter-increment',
  'counter-set', 'shape-outside', 'shape-margin',
  'shape-image-threshold', 'unicode-bidi', 'font-kerning',
  'font-optical-sizing', 'font-synthesis', 'font-stretch',
  'font-variation-settings', 'font-feature-settings',
  'font-language-override', 'line-break', 'text-justify',
  'text-overflow', 'text-underline-offset',
  'text-underline-position', 'text-decoration-line',
  'text-decoration-style', 'text-decoration-color',
  'text-decoration-thickness', 'outline-offset',
  'outline-style', 'outline-width', 'outline-color',
  'tab-size', 'widows', 'orphans', 'break-before',
  'break-after', 'break-inside', 'column-fill',
  'column-span', 'column-rule', 'column-width',
  'grid-auto-flow', 'grid-auto-columns', 'grid-auto-rows',
  'grid-column', 'grid-row', 'grid-area',
  'grid-template-areas', 'flex-flow', 'scroll-snap-type',
  'scroll-snap-align', 'scroll-margin', 'scroll-padding',
  'container-name', 'contain-intrinsic-size',
  'view-timeline-name', 'scroll-timeline-name',
  'timeline-scope', 'fill-rule', 'stroke-width',
  'stroke-dasharray', 'cx', 'cy', 'r', 'x', 'y', 'd',
  'paint-order', 'vector-effect', 'text-anchor',
  'dominant-baseline', 'baseline-shift', 'flood-color',
  'flood-opacity', 'lighting-color', 'stop-color',
  'stop-opacity', 'marker-start', 'marker-mid',
  'marker-end', 'speak', '-webkit-print-color-adjust',
  'text-size-adjust', 'text-spacing-trim', 'initial-letter',
  'text-autospace', 'ruby-position', 'ruby-align',
  'math-depth', 'math-shift', 'math-style', 'flex',
  'transition-property', 'animation-name', 'page',
  'position-try-fallbacks', 'anchor-scope', 'word-wrap',
  /* R31-3 supports 已知属性补全：Chromium
   * getComputedStyle(documentElement) 477 属性全集
   * diff 缺 179（grid-column-start/stroke-linecap/
   * text-rendering 等实机判真旧表判假 else 藏匿），
   * 逐个以 computed 值 CSS.supports 实机核真后补入
   * （-webkit-box-reflect 以 below 核）；另补 7 个
   * 非 computed shorthand（grid/grid-template/
   * background-position-x/y/border-block/inline-color/
   * position-try，实机核真）。未知属性仍判假
   * （banana-prop 良性成对不打爆）。 */
  'alignment-baseline', 'animation-composition', 'animation-trigger',
  'app-region', 'baseline-source', 'border-block-end-color',
  'border-block-start-color', 'border-bottom-color', 'border-bottom-left-radius',
  'border-bottom-right-radius', 'border-end-end-radius', 'border-end-start-radius',
  'border-image-outset', 'border-image-repeat', 'border-image-slice',
  'border-image-source', 'border-image-width', 'border-inline-end-color',
  'border-inline-start-color', 'border-left-color', 'border-right-color',
  'border-shape', 'border-start-end-radius', 'border-start-start-radius',
  'border-top-left-radius', 'border-top-right-radius', 'box-decoration-break',
  'buffered-rendering', 'caret-animation', 'caret-shape',
  'color-interpolation', 'color-interpolation-filters', 'color-rendering',
  'column-height', 'column-rule-break', 'column-rule-color',
  'column-rule-inset-cap-end', 'column-rule-inset-cap-start', 'column-rule-inset-junction-end',
  'column-rule-inset-junction-start', 'column-rule-style', 'column-rule-visibility-items',
  'column-rule-width', 'column-wrap', 'contain-intrinsic-block-size',
  'contain-intrinsic-height', 'contain-intrinsic-inline-size', 'contain-intrinsic-width',
  'corner-bottom-left-shape', 'corner-bottom-right-shape', 'corner-end-end-shape',
  'corner-end-start-shape', 'corner-start-end-shape', 'corner-start-start-shape',
  'corner-top-left-shape', 'corner-top-right-shape', 'dynamic-range-limit',
  'fill-opacity', 'flex-line-count', 'font-palette',
  'font-synthesis-small-caps', 'font-synthesis-style', 'font-synthesis-weight',
  'font-variant', 'font-variant-alternates', 'font-variant-caps',
  'font-variant-east-asian', 'font-variant-emoji', 'font-variant-ligatures',
  'font-variant-numeric', 'font-variant-position', 'grid-column-end',
  'grid-column-start', 'grid-row-end', 'grid-row-start',
  'hyphenate-character', 'hyphenate-limit-chars', 'interactivity',
  'interest-delay-end', 'interest-delay-start', 'object-view-box',
  'overlay', 'overscroll-behavior-block', 'overscroll-behavior-inline',
  'position-area', 'position-try-order', 'position-visibility',
  'reading-flow', 'reading-order', 'row-rule-break',
  'row-rule-color', 'row-rule-inset-cap-end', 'row-rule-inset-cap-start',
  'row-rule-inset-junction-end', 'row-rule-inset-junction-start', 'row-rule-style',
  'row-rule-visibility-items', 'row-rule-width', 'ruby-overhang',
  'rule-overlap', 'rx', 'ry',
  'scroll-axis-lock', 'scroll-initial-target', 'scroll-margin-block-end',
  'scroll-margin-block-start', 'scroll-margin-bottom', 'scroll-margin-inline-end',
  'scroll-margin-inline-start', 'scroll-margin-left', 'scroll-margin-right',
  'scroll-margin-top', 'scroll-marker-group', 'scroll-padding-block-end',
  'scroll-padding-block-start', 'scroll-padding-bottom', 'scroll-padding-inline-end',
  'scroll-padding-inline-start', 'scroll-padding-left', 'scroll-padding-right',
  'scroll-padding-top', 'scroll-snap-stop', 'scroll-target-group',
  'scroll-timeline-axis', 'shape-rendering', 'stroke-dashoffset',
  'stroke-linecap', 'stroke-linejoin', 'stroke-miterlimit',
  'stroke-opacity', 'text-align-last', 'text-box-edge',
  'text-box-trim', 'text-combine-upright', 'text-decoration-skip-ink',
  'text-emphasis-color', 'text-emphasis-position', 'text-emphasis-style',
  'text-fit', 'text-orientation', 'text-rendering',
  'timeline-trigger-activation-range-end', 'timeline-trigger-activation-range-start', 'timeline-trigger-active-range-end',
  'timeline-trigger-active-range-start', 'timeline-trigger-name', 'timeline-trigger-source',
  'transition-behavior', 'transition-delay', 'transition-duration',
  'transition-timing-function', 'trigger-scope', 'view-timeline-axis',
  'view-timeline-inset', 'view-transition-class', 'view-transition-group',
  'view-transition-scope', 'white-space-collapse', 'window-drag',
  '-webkit-border-horizontal-spacing', '-webkit-border-image', '-webkit-border-vertical-spacing',
  '-webkit-box-align', '-webkit-box-decoration-break', '-webkit-box-direction',
  '-webkit-box-flex', '-webkit-box-ordinal-group', '-webkit-box-pack',
  '-webkit-box-reflect', '-webkit-line-break', '-webkit-locale',
  '-webkit-rtl-ordering', '-webkit-ruby-position', '-webkit-text-combine',
  '-webkit-text-decorations-in-effect', '-webkit-text-orientation', '-webkit-user-drag',
  '-webkit-user-modify', '-webkit-writing-mode', 'grid-template',
  'grid', 'background-position-x', 'background-position-y',
  'border-block-color', 'border-inline-color', 'position-try']);
/* R30 可选 supports 非守卫属性闭集关键词校验：无效
 * 关键词（如 position:banana-foo）条件可判假走 else，
 * 旧口径只挡字面 banana 把 else 藏匿洗白；自定义
 * ident 属性（font-family/will-change/list-style/
 * transition/animation-name/view-transition-name 等）
 * 不判读防误挡，var()/CSS-wide 判真（实机核）。 */
const SUPPORTS_CLOSED = {
  position: ['static', 'relative', 'absolute', 'fixed',
    'sticky'],
  'text-align': ['left', 'right', 'center', 'justify',
    'start', 'end'],
  'overflow-wrap': ['normal', 'break-word', 'anywhere'],
  'word-wrap': ['normal', 'break-word', 'anywhere'],
  'word-break': ['normal', 'break-all', 'keep-all',
    'break-word', 'auto-phrase'],
  'white-space': ['normal', 'pre', 'nowrap', 'pre-wrap',
    'pre-line', 'break-spaces'],
  'user-select': ['none', 'auto', 'text', 'all'],
  '-webkit-user-select': ['none', 'auto', 'text', 'all'],
  'pointer-events': ['auto', 'none', 'visiblepainted',
    'visiblefill', 'visiblestroke', 'visible', 'painted',
    'fill', 'stroke', 'all'],
  'object-fit': ['fill', 'contain', 'cover', 'none',
    'scale-down'],
  'flex-direction': ['row', 'row-reverse', 'column',
    'column-reverse'],
  'flex-wrap': ['nowrap', 'wrap', 'wrap-reverse'],
  resize: ['none', 'both', 'horizontal', 'vertical',
    'block', 'inline'],
  'scroll-behavior': ['auto', 'smooth'],
  isolation: ['auto', 'isolate'],
  'mix-blend-mode': ['normal', 'multiply', 'screen',
    'overlay', 'darken', 'lighten', 'color-dodge',
    'color-burn', 'hard-light', 'soft-light', 'difference',
    'exclusion', 'hue', 'saturation', 'color', 'luminosity',
    'plus-lighter'],
  'background-blend-mode': ['normal', 'multiply', 'screen',
    'overlay', 'darken', 'lighten', 'color-dodge',
    'color-burn', 'hard-light', 'soft-light', 'difference',
    'exclusion', 'hue', 'saturation', 'color', 'luminosity'],
  'text-transform': ['none', 'capitalize', 'uppercase',
    'lowercase', 'math-auto'],
  'font-style': ['normal', 'italic', 'oblique'],
  'color-scheme': ['normal', 'light', 'dark', 'only'],
  'text-wrap': ['wrap', 'nowrap', 'balance', 'pretty',
    'stable'],
  'text-wrap-mode': ['wrap', 'nowrap'],
  'text-wrap-style': ['auto', 'balance', 'pretty',
    'stable'],
  'field-sizing': ['fixed', 'content'],
  'interpolate-size': ['numeric-only', 'allow-keywords'],
  'scrollbar-width': ['auto', 'thin', 'none'],
  'scrollbar-gutter': ['auto', 'stable', 'both-edges'],
  'overscroll-behavior': ['auto', 'contain', 'none'],
  'overscroll-behavior-x': ['auto', 'contain', 'none'],
  'overscroll-behavior-y': ['auto', 'contain', 'none'],
  hyphens: ['none', 'manual', 'auto'],
  float: ['left', 'right', 'none', 'inline-start',
    'inline-end'],
  clear: ['left', 'right', 'both', 'none', 'inline-start',
    'inline-end'],
  'box-sizing': ['content-box', 'border-box'],
  'background-attachment': ['scroll', 'fixed', 'local'],
  'background-origin': ['border-box', 'padding-box',
    'content-box'],
  'background-clip': ['border-box', 'padding-box',
    'content-box', 'text'],
  '-webkit-background-clip': ['border-box', 'padding-box',
    'content-box', 'text'],
  'border-collapse': ['separate', 'collapse'],
  'table-layout': ['auto', 'fixed'],
  'caption-side': ['top', 'bottom'],
  'empty-cells': ['show', 'hide'],
  'list-style-position': ['inside', 'outside'],
  '-webkit-box-orient': ['horizontal', 'vertical',
    'inline-axis', 'block-axis'],
  '-webkit-font-smoothing': ['auto', 'antialiased',
    'subpixel-antialiased', 'none'],
  'overflow-anchor': ['auto', 'none'],
  'forced-color-adjust': ['auto', 'none',
    'preserve-parent-color'],
  'print-color-adjust': ['economy', 'exact'],
  '-webkit-print-color-adjust': ['economy', 'exact'],
  'image-rendering': ['auto', 'pixelated', 'crisp-edges'],
  'image-orientation': ['none', 'from-image'],
  'transform-style': ['flat', 'preserve-3d'],
  'transform-box': ['view-box', 'fill-box', 'border-box',
    'stroke-box', 'content-box'],
  'unicode-bidi': ['normal', 'embed', 'isolate',
    'bidi-override', 'isolate-override', 'plaintext'],
  'font-kerning': ['auto', 'normal', 'none'],
  'font-optical-sizing': ['auto', 'none'],
  'font-stretch': ['ultra-condensed', 'extra-condensed',
    'condensed', 'semi-condensed', 'normal',
    'semi-expanded', 'expanded', 'extra-expanded',
    'ultra-expanded'],
  'line-break': ['auto', 'loose', 'normal', 'strict',
    'anywhere'],
  'text-justify': ['auto', 'inter-word', 'inter-character',
    'none', 'distribute'],
  'text-overflow': ['clip', 'ellipsis'],
  'text-decoration-style': ['solid', 'double', 'dotted',
    'dashed', 'wavy'],
  'outline-style': ['none', 'auto', 'dotted', 'dashed',
    'solid', 'double', 'groove', 'ridge', 'inset',
    'outset'],
  'column-fill': ['auto', 'balance'],
  'column-span': ['none', 'all'],
  'mask-type': ['luminance', 'alpha'],
  'clip-rule': ['nonzero', 'evenodd'],
  'fill-rule': ['nonzero', 'evenodd'],
  'text-anchor': ['start', 'middle', 'end'],
  'paint-order': ['normal', 'stroke', 'fill', 'markers'],
  'vector-effect': ['none', 'non-scaling-stroke'],
  speak: ['normal', 'none', 'spell-out', 'digits',
    'literal-punctuation', 'no-punctuation'],
  'text-spacing-trim': ['normal', 'space-all',
    'space-first', 'trim-start', 'trim-end'],
  'ruby-position': ['over', 'under'],
  'ruby-align': ['start', 'center', 'space-between',
    'space-around'],
  'math-shift': ['normal', 'compact'],
  'math-style': ['normal', 'compact'],
  appearance: ['none', 'auto', 'menulist-button',
    'textfield', 'searchfield', 'textarea', 'checkbox',
    'radio', 'menulist', 'listbox', 'meter',
    'progress-bar', 'button', 'base-select'],
  '-webkit-appearance': ['none', 'auto', 'menulist-button',
    'textfield', 'searchfield', 'textarea', 'checkbox',
    'radio', 'menulist', 'listbox', 'meter',
    'progress-bar', 'button'],
  cursor: ['auto', 'default', 'none', 'context-menu',
    'help', 'pointer', 'progress', 'wait', 'cell',
    'crosshair', 'text', 'vertical-text', 'alias', 'copy',
    'move', 'no-drop', 'not-allowed', 'grab', 'grabbing',
    'all-scroll', 'col-resize', 'row-resize', 'n-resize',
    'e-resize', 's-resize', 'w-resize', 'ne-resize',
    'nw-resize', 'se-resize', 'sw-resize', 'ew-resize',
    'ns-resize', 'nesw-resize', 'nwse-resize', 'zoom-in',
    'zoom-out'],
  'justify-content': ['normal', 'flex-start', 'flex-end',
    'center', 'space-between', 'space-around',
    'space-evenly', 'start', 'end', 'left', 'right',
    'stretch', 'safe', 'unsafe'],
  'align-content': ['normal', 'flex-start', 'flex-end',
    'center', 'space-between', 'space-around',
    'space-evenly', 'start', 'end', 'baseline', 'stretch',
    'safe', 'unsafe', 'first', 'last'],
  'align-items': ['normal', 'stretch', 'flex-start',
    'flex-end', 'center', 'start', 'end', 'self-start',
    'self-end', 'baseline', 'safe', 'unsafe', 'first',
    'last'],
  'align-self': ['auto', 'normal', 'stretch', 'flex-start',
    'flex-end', 'center', 'start', 'end', 'self-start',
    'self-end', 'baseline', 'safe', 'unsafe', 'first',
    'last'],
  'justify-items': ['normal', 'stretch', 'flex-start',
    'flex-end', 'center', 'start', 'end', 'self-start',
    'self-end', 'left', 'right', 'baseline', 'safe',
    'unsafe', 'first', 'last', 'legacy'],
  'justify-self': ['auto', 'normal', 'stretch',
    'flex-start', 'flex-end', 'center', 'start', 'end',
    'self-start', 'self-end', 'left', 'right', 'baseline',
    'safe', 'unsafe', 'first', 'last'],
  'place-items': ['normal', 'stretch', 'flex-start',
    'flex-end', 'center', 'start', 'end', 'self-start',
    'self-end', 'baseline', 'safe', 'unsafe', 'first',
    'last'],
  'place-content': ['normal', 'flex-start', 'flex-end',
    'center', 'space-between', 'space-around',
    'space-evenly', 'start', 'end', 'baseline', 'stretch',
    'safe', 'unsafe', 'first', 'last'],
  'place-self': ['auto', 'normal', 'stretch', 'flex-start',
    'flex-end', 'center', 'start', 'end', 'self-start',
    'self-end', 'baseline', 'safe', 'unsafe', 'first',
    'last'],
  'touch-action': ['auto', 'none', 'pan-x', 'pan-left',
    'pan-right', 'pan-y', 'pan-up', 'pan-down',
    'pinch-zoom', 'manipulation'],
  'background-repeat': ['repeat', 'no-repeat', 'repeat-x',
    'repeat-y', 'space', 'round'],
  'background-size': ['cover', 'contain', 'auto'],
  'scroll-snap-align': ['none', 'start', 'end', 'center'],
  'break-before': ['auto', 'avoid', 'avoid-page', 'page',
    'left', 'right', 'recto', 'verso', 'avoid-column',
    'column'],
  'break-after': ['auto', 'avoid', 'avoid-page', 'page',
    'left', 'right', 'recto', 'verso', 'avoid-column',
    'column'],
  'break-inside': ['auto', 'avoid', 'avoid-page',
    'avoid-column'],
  'font-synthesis': ['none', 'weight', 'style',
    'small-caps'],
  /* R31-3 新补属性闭集（值逐个 CSS.supports 实机核，
   * 假值不入表：stroke-linejoin miter-clip/arcs、
   * text-autospace ideograph-*、window-drag drag 等
   * 实机判假，入表会把 else 藏匿洗白） */
  'alignment-baseline': ['auto', 'baseline', 'before-edge',
    'text-before-edge', 'middle', 'central', 'after-edge',
    'text-after-edge', 'ideographic', 'alphabetic',
    'hanging', 'mathematical'],
  'animation-composition': ['replace', 'add', 'accumulate'],
  'app-region': ['none', 'drag', 'no-drag'],
  'baseline-source': ['auto', 'first', 'last'],
  'box-decoration-break': ['slice', 'clone'],
  '-webkit-box-decoration-break': ['slice', 'clone'],
  'buffered-rendering': ['auto', 'dynamic', 'static'],
  'caret-animation': ['auto', 'manual'],
  'caret-shape': ['auto', 'bar', 'block', 'underscore'],
  'color-interpolation': ['auto', 'srgb', 'linearrgb'],
  'color-interpolation-filters': ['auto', 'srgb',
    'linearrgb'],
  'color-rendering': ['auto', 'optimizespeed',
    'optimizequality'],
  'column-rule-break': ['normal', 'none', 'intersection'],
  'row-rule-break': ['normal', 'none', 'intersection'],
  'column-rule-style': ['none', 'hidden', 'dotted',
    'dashed', 'solid', 'double', 'groove', 'ridge',
    'inset', 'outset'],
  'row-rule-style': ['none', 'hidden', 'dotted', 'dashed',
    'solid', 'double', 'groove', 'ridge', 'inset',
    'outset'],
  'column-rule-visibility-items': ['normal', 'all'],
  'row-rule-visibility-items': ['normal', 'all'],
  'column-wrap': ['auto', 'wrap', 'nowrap'],
  'dynamic-range-limit': ['standard', 'no-limit',
    'constrained'],
  'font-synthesis-small-caps': ['auto', 'none'],
  'font-synthesis-style': ['auto', 'none'],
  'font-synthesis-weight': ['auto', 'none'],
  'font-variant-caps': ['normal', 'small-caps',
    'all-small-caps', 'petite-caps', 'all-petite-caps',
    'unicase', 'titling-caps'],
  'font-variant-emoji': ['normal', 'text', 'emoji',
    'unicode'],
  'font-variant-position': ['normal', 'sub', 'super'],
  'font-variant-east-asian': ['normal', 'jis78', 'jis83',
    'jis90', 'jis04', 'simplified', 'traditional',
    'full-width', 'proportional-width', 'ruby'],
  'font-variant-ligatures': ['normal', 'none',
    'common-ligatures', 'no-common-ligatures',
    'discretionary-ligatures',
    'no-discretionary-ligatures', 'historical-ligatures',
    'no-historical-ligatures', 'contextual',
    'no-contextual'],
  'font-variant-numeric': ['normal', 'lining-nums',
    'oldstyle-nums', 'proportional-nums', 'tabular-nums',
    'diagonal-fractions', 'stacked-fractions', 'ordinal',
    'slashed-zero'],
  interactivity: ['auto', 'inert'],
  overlay: ['none', 'auto'],
  'overscroll-behavior-block': ['auto', 'contain', 'none'],
  'overscroll-behavior-inline': ['auto', 'contain',
    'none'],
  'position-try-order': ['normal', 'most-width',
    'most-height', 'most-block-size', 'most-inline-size'],
  'position-visibility': ['always', 'anchors-visible',
    'no-overflow'],
  'reading-flow': ['normal', 'source-order', 'flex-flow',
    'flex-visual', 'grid-rows', 'grid-columns',
    'grid-order'],
  'ruby-overhang': ['auto', 'none', 'spaces'],
  'rule-overlap': ['row-over-column', 'column-over-row'],
  'scroll-axis-lock': ['none', 'auto'],
  'scroll-initial-target': ['none', 'nearest'],
  'scroll-marker-group': ['none', 'before', 'after'],
  'scroll-snap-stop': ['normal', 'always'],
  'scroll-target-group': ['none', 'auto'],
  'scroll-timeline-axis': ['block', 'inline', 'x', 'y'],
  'view-timeline-axis': ['block', 'inline', 'x', 'y'],
  'shape-rendering': ['auto', 'optimizespeed',
    'crispedges', 'geometricprecision'],
  'stroke-linecap': ['butt', 'round', 'square'],
  'stroke-linejoin': ['miter', 'round', 'bevel'],
  'text-align-last': ['auto', 'start', 'end', 'left',
    'right', 'center', 'justify'],
  'text-box-trim': ['none', 'trim-start', 'trim-end',
    'trim-both'],
  'text-combine-upright': ['none', 'all'],
  'text-decoration-skip-ink': ['auto', 'all', 'none'],
  'text-orientation': ['mixed', 'upright', 'sideways',
    'sideways-right'],
  'text-rendering': ['auto', 'optimizespeed',
    'optimizelegibility', 'geometricprecision'],
  'transition-behavior': ['normal', 'allow-discrete'],
  'view-transition-scope': ['none', 'all'],
  'white-space-collapse': ['collapse', 'preserve',
    'preserve-breaks', 'break-spaces'],
  'window-drag': ['none', 'move'],
  '-webkit-box-align': ['start', 'end', 'center',
    'baseline', 'stretch'],
  '-webkit-box-direction': ['normal', 'reverse'],
  '-webkit-box-pack': ['start', 'end', 'center', 'justify'],
  '-webkit-line-break': ['auto', 'loose', 'normal',
    'strict', 'after-white-space'],
  '-webkit-rtl-ordering': ['logical', 'visual'],
  '-webkit-ruby-position': ['before', 'after'],
  '-webkit-text-combine': ['none', 'horizontal'],
  '-webkit-text-orientation': ['sideways', 'sideways-right',
    'vertical-right', 'upright'],
  '-webkit-user-drag': ['auto', 'none', 'element'],
  '-webkit-user-modify': ['read-only', 'read-write',
    'read-write-plaintext-only'],
  '-webkit-writing-mode': ['horizontal-tb', 'vertical-rl',
    'vertical-lr'],
  'dominant-baseline': ['auto', 'alphabetic',
    'ideographic', 'middle', 'central', 'mathematical',
    'hanging'],
  'text-autospace': ['normal', 'no-autospace'],
  'border-image-repeat': ['stretch', 'repeat', 'round',
    'space'],
  'text-fit': ['none', 'grow', 'shrink'],
  'text-emphasis-position': ['over', 'under', 'left',
    'right'],
  'position-area': ['none', 'center', 'top', 'bottom',
    'left', 'right', 'span-top', 'span-bottom',
    'span-left', 'span-right', 'span-all', 'block-start',
    'block-end', 'inline-start', 'inline-end',
    'self-block-start', 'self-block-end',
    'self-inline-start', 'self-inline-end', 'start',
    'end', 'x-start', 'x-end', 'y-start', 'y-end',
    'span-x-start', 'span-x-end', 'span-y-start',
    'span-y-end', 'span-start', 'span-end',
    'span-self-start', 'span-self-end'],
  'text-box-edge': ['auto', 'text', 'cap', 'ex',
    'ideographic', 'ideographic-ink', 'alphabetic'],
  '-webkit-text-decorations-in-effect': ['none',
    'underline', 'overline', 'line-through', 'blink'],
};
function supportsValueValid(prop, val) {
  const v = stripOuterParens(String(val).trim());
  if (['inherit', 'initial', 'unset', 'revert',
    'revert-layer'].includes(v)) return true;
  if (/\b(var|env|attr|if)\(/.test(v)
      || /--(?:\\.|[\w\u0080-\uFFFF-])+\(/.test(v)) return true;
  const toks = valueTokens(v);
  const layers = splitTopLevel(v);
  const ident = (t) => /^[a-z-][a-z0-9-]*$/.test(t);
  const isNum = (t) => /^[+-]?(\d+\.?\d*|\.\d+)(e[+-]?\d+)?$/
    .test(t);
  const isInt = (t) => /^[+-]?\d+$/.test(t);
  const isCalcFn = (t) => /^(calc|min|max|clamp|abs|sign|round|mod|rem|hypot|pow|sqrt|log|exp|sin|cos|tan|asin|acos|atan|atan2|progress)\(/
    .test(t);
  /* R31-3 长度/百分比 token 单位收紧（1banana 不是
   * 长度，裸非零数不是长度；calc 族函数放行） */
  const isLenPct = (t) => isCalcFn(t)
    || /^[+-]?0(\.0*)?$/.test(t)
    || /^[+-]?(\d+\.?\d*|\.\d+)(e[+-]?\d+)?(%|px|cm|mm|in|pt|pc|q|em|rem|ex|rex|ch|rch|cap|rcap|ic|ric|lh|rlh|vw|vh|vmin|vmax|svw|svh|svmin|svmax|dvw|dvh|dvmin|dvmax|lvw|lvh|lvmin|lvmax|vi|vb|svi|svb|lvi|lvb|dvi|dvb|cqw|cqh|cqmin|cqmax|cqi|cqb)$/
      .test(t);
  const isAngle = (t) => isCalcFn(t)
    || /^[+-]?(\d+\.?\d*|\.\d+)(deg|grad|rad|turn)$/.test(t);
  const isTime = (t) => isCalcFn(t)
    || /^[+-]?(\d+\.?\d*|\.\d+)(ms|s)$/.test(t);
  const isStr = (t) => /^("[^"]*"|'[^']*')$/.test(t);
  const isDashed = (t) => /^--[\w\u0080-\uFFFF-]+$/.test(t);
  const oneOf = (list) => toks.length === 1
    && list.includes(toks[0]);
  /* position 文法（object/background/perspective 共用）：
   * 1-2 token 关键词/长度（left right/top bottom 同轴
   * 重复无效、center center 合法），或 4 token
   * 关键词+偏移两组（left 10px top 20px） */
  const positionValid = (pt) => {
    const kw = ['left', 'right', 'top', 'bottom', 'center'];
    if (!pt.length || pt.length > 4) return false;
    if (pt.length === 4) {
      return kw.includes(pt[0]) && pt[0] !== 'center'
        && isLenPct(pt[1]) && kw.includes(pt[2])
        && pt[2] !== 'center' && isLenPct(pt[3])
        && !( ['left', 'right'].includes(pt[0])
          && ['left', 'right'].includes(pt[2]))
        && !( ['top', 'bottom'].includes(pt[0])
          && ['top', 'bottom'].includes(pt[2]));
    }
    if (pt.length === 3) return false;
    if (!pt.every((t) => kw.includes(t) || isLenPct(t))) {
      return false;
    }
    const horiz = pt.filter((t) =>
      ['left', 'right'].includes(t)).length;
    const vert = pt.filter((t) =>
      ['top', 'bottom'].includes(t)).length;
    return horiz <= 1 && vert <= 1;
  };
  if (prop === 'font-weight') {
    if (toks.length !== 1) return false;
    if (['normal', 'bold', 'bolder', 'lighter']
        .includes(toks[0])) return true;
    return isNum(toks[0])
      && parseFloat(toks[0]) >= 1
      && parseFloat(toks[0]) <= 1000;
  }
  if (['z-index', 'order', 'reading-order'].includes(prop)) {
    return toks.length === 1
      && (toks[0] === 'auto' && prop === 'z-index'
        || isInt(toks[0]));
  }
  if (['flex-grow', 'flex-shrink', '-webkit-box-flex']
      .includes(prop)) {
    return toks.length === 1 && isNum(toks[0])
      && parseFloat(toks[0]) >= 0;
  }
  if (prop === 'column-count') {
    return toks.length === 1
      && (toks[0] === 'auto'
        || (isInt(toks[0]) && parseInt(toks[0], 10) > 0));
  }
  if (['widows', 'orphans', 'flex-line-count',
    '-webkit-box-ordinal-group'].includes(prop)) {
    return toks.length === 1 && isInt(toks[0])
      && parseInt(toks[0], 10) > 0;
  }
  if (prop === '-webkit-line-clamp') {
    return toks.length === 1
      && (toks[0] === 'none' || isInt(toks[0]));
  }
  /* 颜色类：单色 / border-color 1-4 / 逻辑侧 1-2 */
  if (['background-color', 'border-top-color',
    'border-bottom-color', 'border-left-color',
    'border-right-color', 'border-block-start-color',
    'border-block-end-color', 'border-inline-start-color',
    'border-inline-end-color', 'outline-color',
    'text-decoration-color', 'flood-color',
    'lighting-color', 'stop-color', 'column-rule-color',
    'row-rule-color', 'text-emphasis-color',
    '-webkit-tap-highlight-color'].includes(prop)) {
    return toks.length === 1 && isColorTok(toks[0]);
  }
  if (prop === 'border-color') {
    return toks.length >= 1 && toks.length <= 4
      && toks.every(isColorTok);
  }
  if (['border-block-color', 'border-inline-color']
      .includes(prop)) {
    return toks.length >= 1 && toks.length <= 2
      && toks.every(isColorTok);
  }
  if (['accent-color', 'caret-color'].includes(prop)) {
    return toks.length === 1
      && (toks[0] === 'auto' || isColorTok(toks[0]));
  }
  if (prop === 'scrollbar-color') {
    return (toks.length === 1 && toks[0] === 'auto')
      || (toks.length === 2 && toks.every(isColorTok));
  }
  if (['fill', 'stroke'].includes(prop)) {
    return toks.length === 1
      && (['none', 'context-fill', 'context-stroke']
        .includes(toks[0]) || isColorTok(toks[0])
        || /^url\(/.test(toks[0]));
  }
  /* R31-3 background 分层文法：每层 ident 须在背景
   * 关键词/颜色集（banana banana/red banana 判假），
   * 颜色只许末层一处，repeat-x/y 与 repeat 组互斥，
   * attachment 至多一，box 至多二，position/size
   * 斜杠组（cover 裸写判假、center/cover 判真） */
  if (prop === 'background') {
    const imageFns = ['url', 'linear-gradient',
      'radial-gradient', 'conic-gradient',
      'repeating-linear-gradient',
      'repeating-radial-gradient',
      'repeating-conic-gradient', '-webkit-linear-gradient',
      '-webkit-radial-gradient', 'image-set'];
    return layers.length > 0 && layers.every((layer, li) => {
      const lt = layerTokens(layer);
      if (!lt.length) return false;
      let images = 0, colors = 0, attach = 0, boxes = 0;
      const repeats = [], pos = [];
      for (let k = 0; k < lt.length; k++) {
        const t = lt[k];
        if (t === '/') {
          if (!pos.length) return false;
          const size = lt.slice(k + 1, k + 3);
          if (['cover', 'contain'].includes(size[0])) {
            k += 1;
          } else if (size[0] === 'auto' || isLenPct(size[0])) {
            k += (size[1] === 'auto' || isLenPct(size[1]))
              ? 2 : 1;
          } else return false;
          continue;
        }
        if (isColorTok(t)) { colors++; continue; }
        if (t === 'none') { images++; continue; }
        if (imageFns.includes(fnNameOf(t))
            || imageFns.includes(fnNameOf(
              t.replace(/^-webkit-/, '')))) {
          images++; continue;
        }
        if (['repeat', 'no-repeat', 'space', 'round',
          'repeat-x', 'repeat-y'].includes(t)) {
          repeats.push(t); continue;
        }
        if (['scroll', 'fixed', 'local'].includes(t)) {
          attach++; continue;
        }
        if (['border-box', 'padding-box', 'content-box',
          'text'].includes(t)) { boxes++; continue; }
        if (['left', 'right', 'top', 'bottom', 'center']
            .includes(t) || isLenPct(t)) {
          pos.push(t); continue;
        }
        return false;
      }
      if (images > 1 || attach > 1 || boxes > 2) return false;
      if (colors > 1
          || (colors && li !== layers.length - 1)) {
        return false;
      }
      if (repeats.some((t) => t === 'repeat-x'
          || t === 'repeat-y')) {
        if (repeats.length !== 1) return false;
      } else if (repeats.length > 2) return false;
      return !pos.length || positionValid(pos);
    });
  }
  if (['background-image', 'list-style-image',
    'border-image-source', '-webkit-border-image',
    'marker-start', 'marker-mid', 'marker-end']
      .includes(prop)) {
    const imageFns = ['url', 'linear-gradient',
      'radial-gradient', 'conic-gradient',
      'repeating-linear-gradient',
      'repeating-radial-gradient',
      'repeating-conic-gradient', '-webkit-linear-gradient',
      '-webkit-radial-gradient', 'image-set'];
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length === 1
        && (lt[0] === 'none'
          || imageFns.includes(fnNameOf(lt[0]))
          || imageFns.includes(fnNameOf(
            lt[0].replace(/^-webkit-/, ''))));
    });
  }
  /* R31-3 transition 分段文法：每逗号段至多一属性
   * ident（banana 单独是自定义属性名判真、banana
   * banana/opacity color 判假），timing 关键词可充
   * 属性名（ease ease 判真），时间至多二 */
  if (prop === 'transition') {
    const timingKw = ['ease', 'linear', 'ease-in',
      'ease-out', 'ease-in-out', 'step-start', 'step-end'];
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      if (!lt.length) return false;
      const idents = [];
      let times = 0, timingFns = 0;
      for (const t of lt) {
        if (isTime(t)) { times++; continue; }
        if (['cubic-bezier', 'steps', 'linear']
            .includes(fnNameOf(t))) { timingFns++; continue; }
        if (ident(t) || isDashed(t)) { idents.push(t); continue; }
        return false;
      }
      if (times > 2 || timingFns > 1) return false;
      if (timingFns) return idents.length <= 1;
      if (idents.length <= 1) return true;
      return idents.length === 2
        && idents.some((t) => timingKw.includes(t));
    });
  }
  if (['transition-delay', 'transition-duration',
    'interest-delay-start', 'interest-delay-end']
      .includes(prop)) {
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length === 1
        && (isTime(lt[0])
          || (prop.startsWith('interest')
            && lt[0] === 'normal'));
    });
  }
  if (prop === 'transition-timing-function') {
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length === 1
        && (['ease', 'linear', 'ease-in', 'ease-out',
          'ease-in-out', 'step-start', 'step-end']
          .includes(lt[0])
          || ['cubic-bezier', 'steps', 'linear']
            .includes(fnNameOf(lt[0])));
    });
  }
  if (prop === 'transition-property') {
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length === 1 && (ident(lt[0])
        || isDashed(lt[0]));
    });
  }
  /* grid track 列表 */
  const trackListValid = (text) => {
    const lt = layerTokens(text);
    if (!lt.length) return false;
    if (lt.length === 1
        && ['none', 'subgrid', 'masonry'].includes(lt[0])) {
      return true;
    }
    return lt.every((t) => isLenPct(t)
      || /^[+-]?(\d+\.?\d*|\.\d+)fr$/.test(t)
      || ['auto', 'min-content', 'max-content', 'none',
        'subgrid', 'masonry'].includes(t)
      || /^\[.*\]$/.test(t)
      || ['minmax', 'repeat', 'fit-content', 'calc', 'min',
        'max', 'clamp'].includes(fnNameOf(t)));
  };
  if (['grid-template-columns', 'grid-template-rows',
    'grid-auto-columns', 'grid-auto-rows'].includes(prop)) {
    return trackListValid(v);
  }
  if (['grid', 'grid-template'].includes(prop)) {
    if (v === 'none') return true;
    const lt = layerTokens(v);
    return lt.length > 1 || !ident(lt[0] || '')
      ? lt.every((t) => !ident(t)
          || ['auto', 'min-content', 'max-content', 'none',
            'subgrid', 'masonry', 'auto-flow', 'dense',
            'row', 'column'].includes(t)
          || isStr(t))
        && lt.some((t) => isStr(t) || t === '/'
          || isLenPct(t) || /fr$/.test(t)
          || fnNameOf(t) !== null)
      : false;
  }
  if (prop === 'grid-template-areas') {
    return v === 'none' || toks.every(isStr);
  }
  if (prop === 'aspect-ratio') {
    return /^(auto(\s+\d+\.?\d*\s*\/\s*\d+\.?\d*)?|\d+\.?\d*\s*\/\s*\d+\.?\d*)$/
      .test(v);
  }
  if (prop === 'border-radius'
      || /^border-(top|bottom)-(left|right)-radius$/.test(prop)
      || /^border-(start|end)-(start|end)-radius$/
        .test(prop)) {
    const max = prop === 'border-radius' ? 4 : 2;
    const parts = v.split('/').map((x) => valueTokens(x));
    return parts.length <= 2 && parts.every((pt) =>
      pt.length >= 1 && pt.length <= max
      && pt.every(isLenPct));
  }
  if (['box-shadow', 'text-shadow'].includes(prop)) {
    if (v === 'none') return true;
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      const lens = lt.filter(isLenPct).length;
      const colors = lt.filter(isColorTok).length;
      const insets = lt.filter((t) => t === 'inset').length;
      return lens >= 2 && lens <= 4 && colors <= 1
        && insets <= (prop === 'box-shadow' ? 1 : 0)
        && lt.every((t) => isLenPct(t) || isColorTok(t)
          || t === 'inset');
    });
  }
  if (prop === 'content') {
    return toks.every((t) => !ident(t)
      || ['normal', 'none', 'open-quote', 'close-quote',
        'no-open-quote', 'no-close-quote'].includes(t));
  }
  if (prop === 'quotes') {
    return v === 'none' || v === 'auto'
      || (toks.length > 0 && toks.length % 2 === 0
        && toks.every(isStr));
  }
  if (prop === 'vertical-align') {
    return toks.length === 1
      && (['baseline', 'sub', 'super', 'text-top',
        'text-bottom', 'middle', 'top', 'bottom']
        .includes(toks[0]) || isLenPct(toks[0]));
  }
  if (prop === 'cursor' && v.includes(',')) {
    return layers.every((layer, li) => {
      const lt = layerTokens(layer);
      if (li === layers.length - 1) {
        return lt.length === 1
          && SUPPORTS_CLOSED.cursor.includes(lt[0]);
      }
      return /^url\(/.test(lt[0] || '')
        && lt.slice(1).every(isNum);
    });
  }
  if (['outline', 'text-decoration', 'column-rule',
    'row-rule'].includes(prop)) {
    const styles = ['none', 'auto', 'hidden', 'dotted',
      'dashed', 'solid', 'double', 'groove', 'ridge',
      'inset', 'outset', 'underline', 'overline',
      'line-through', 'blink', 'wavy', 'thin', 'medium',
      'thick'];
    const idents = toks.filter(ident);
    const widths = toks.filter((t) => isLenPct(t)
      || ['thin', 'medium', 'thick'].includes(t)).length;
    const styleToks = idents.filter((t) =>
      ['none', 'auto', 'hidden', 'dotted', 'dashed',
        'solid', 'double', 'groove', 'ridge', 'inset',
        'outset', 'wavy'].includes(t)).length;
    const colors = toks.filter(isColorTok).length;
    return toks.every((t) => !ident(t)
        || styles.includes(t) || isColorTok(t))
      && new Set(idents).size === idents.length
      && widths <= 1 && colors <= 1
      && styleToks <= 1;
  }
  /* 自定义 ident 类属性 */
  if (prop === 'font-family') {
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length > 0
        && lt.every((t) => ident(t) || isStr(t)
          || t.charCodeAt(0) >= 0x80);
    });
  }
  if (prop === 'will-change') {
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length === 1 && ident(lt[0]);
    });
  }
  if (['anchor-name', 'position-anchor', 'position-try']
      .includes(prop)) {
    return toks.length === 1
      && (toks[0] === 'none' || isDashed(toks[0]));
  }
  if (['anchor-scope', 'timeline-scope', 'trigger-scope']
      .includes(prop)) {
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length === 1
        && (['none', 'all'].includes(lt[0])
          || isDashed(lt[0]));
    });
  }
  if (['scroll-timeline-name', 'view-timeline-name',
    'timeline-trigger-name'].includes(prop)) {
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length === 1
        && (lt[0] === 'none' || isDashed(lt[0]));
    });
  }
  if (prop === 'timeline-trigger-source') {
    return toks.length === 1
      && (['auto', 'none'].includes(toks[0])
        || isDashed(toks[0]));
  }
  if (prop === 'view-transition-name') {
    return toks.length === 1 && ident(toks[0]);
  }
  if (prop === 'view-transition-class') {
    return toks.length > 0 && toks.every(ident)
      && !(toks.includes('none') && toks.length > 1);
  }
  if (prop === 'view-transition-group') {
    return toks.length === 1 && ident(toks[0]);
  }
  if (prop === 'container-name') {
    return toks.length > 0 && toks.every(ident)
      && !(toks.includes('none') && toks.length > 1);
  }
  if (prop === 'page') {
    return toks.length === 1 && ident(toks[0]);
  }
  if (prop === 'font-palette') {
    return toks.length === 1
      && (['normal', 'light', 'dark'].includes(toks[0])
        || isDashed(toks[0]));
  }
  if (['counter-reset', 'counter-increment', 'counter-set']
      .includes(prop)) {
    if (v === 'none') return true;
    for (let k = 0; k < toks.length; k++) {
      if (!ident(toks[k]) || toks[k] === 'none') return false;
      if (isInt(toks[k + 1])) k++;
    }
    return toks.length > 0;
  }
  const gridLineValid = (lt) => {
    if (lt.length === 1) {
      return lt[0] === 'auto' || isInt(lt[0]) || ident(lt[0]);
    }
    if (lt.length === 2) {
      return (lt[0] === 'span'
          && (isInt(lt[1]) || ident(lt[1])))
        || (ident(lt[0]) && isInt(lt[1]))
        || (isInt(lt[0]) && ident(lt[1]));
    }
    return lt.length === 3 && lt[0] === 'span'
      && ((isInt(lt[1]) && ident(lt[2]))
        || (ident(lt[1]) && isInt(lt[2])));
  };
  if (['grid-column-start', 'grid-column-end',
    'grid-row-start', 'grid-row-end'].includes(prop)) {
    return gridLineValid(layerTokens(v));
  }
  if (['grid-column', 'grid-row', 'grid-area']
      .includes(prop)) {
    const parts = v.split('/').map((x) => layerTokens(x));
    return parts.length <= (prop === 'grid-area' ? 4 : 2)
      && parts.every(gridLineValid);
  }
  if (prop === 'position-try-fallbacks') {
    return layers.every((layer) => {
      const lt = layerTokens(layer);
      return (lt.length === 1
          && (lt[0] === 'none' || isDashed(lt[0])
            || ['flip-block', 'flip-inline', 'flip-start']
              .includes(lt[0])))
        || (lt.length >= 1 && lt.length <= 2
          && lt.every((t) =>
            SUPPORTS_CLOSED['position-area'].includes(t)
            && t !== 'none'));
    });
  }
  if (prop === 'animation-trigger') {
    return v === 'none'
      || toks.some((t) => fnNameOf(t) !== null
        || isDashed(t));
  }
  /* 长度/数值分类（新补属性 banana 判假） */
  const lenAuto = (max) => toks.length >= 1
    && toks.length <= max
    && toks.every((t) => t === 'auto' || isLenPct(t));
  if (['scroll-margin-top', 'scroll-margin-bottom',
    'scroll-margin-left', 'scroll-margin-right',
    'scroll-margin-block-start', 'scroll-margin-block-end',
    'scroll-margin-inline-start',
    'scroll-margin-inline-end', 'outline-offset',
    'shape-margin', '-webkit-border-horizontal-spacing',
    '-webkit-border-vertical-spacing'].includes(prop)) {
    return toks.length === 1 && isLenPct(toks[0]);
  }
  if (prop === 'scroll-margin') {
    return toks.length >= 1 && toks.length <= 4
      && toks.every(isLenPct);
  }
  if (['scroll-padding-top', 'scroll-padding-bottom',
    'scroll-padding-left', 'scroll-padding-right',
    'scroll-padding-block-start', 'scroll-padding-block-end',
    'scroll-padding-inline-start',
    'scroll-padding-inline-end', 'column-height',
    'column-width', 'rx', 'ry'].includes(prop)) {
    return lenAuto(1);
  }
  if (prop === 'scroll-padding') return lenAuto(4);
  if (prop === 'border-spacing') {
    return toks.length >= 1 && toks.length <= 2
      && toks.every(isLenPct);
  }
  if (['column-rule-inset-cap-start',
    'column-rule-inset-cap-end',
    'column-rule-inset-junction-start',
    'column-rule-inset-junction-end',
    'row-rule-inset-cap-start', 'row-rule-inset-cap-end',
    'row-rule-inset-junction-start',
    'row-rule-inset-junction-end'].includes(prop)) {
    return toks.length === 1
      && (isLenPct(toks[0]) || toks[0] === 'auto');
  }
  if (['column-rule-width', 'row-rule-width',
    'outline-width'].includes(prop)) {
    return toks.length === 1
      && (['thin', 'medium', 'thick'].includes(toks[0])
        || isLenPct(toks[0]));
  }
  if (['cx', 'cy', 'r', 'x', 'y', 'stroke-width',
    'stroke-dashoffset'].includes(prop)) {
    return toks.length === 1
      && (isLenPct(toks[0]) || isNum(toks[0])
        || toks[0] === 'auto');
  }
  if (prop === 'stroke-dasharray') {
    return v === 'none'
      || toks.every((t) => isLenPct(t) || isNum(t));
  }
  if (prop === 'stroke-miterlimit') {
    return toks.length === 1 && isNum(toks[0])
      && parseFloat(toks[0]) >= 1;
  }
  if (['fill-opacity', 'stroke-opacity', 'flood-opacity',
    'stop-opacity', 'shape-image-threshold'].includes(prop)) {
    return toks.length === 1
      && (isNum(toks[0]) || isLenPct(toks[0]));
  }
  if (prop === 'tab-size') {
    return toks.length === 1
      && (isNum(toks[0]) || isLenPct(toks[0]));
  }
  if (['text-size-adjust', '-webkit-text-size-adjust']
      .includes(prop)) {
    return toks.length === 1
      && (['auto', 'none'].includes(toks[0])
        || isLenPct(toks[0]));
  }
  if (prop === 'text-decoration-thickness') {
    return toks.length === 1
      && (['auto', 'from-font'].includes(toks[0])
        || isLenPct(toks[0]));
  }
  if (prop === 'text-underline-offset') {
    return toks.length === 1
      && (toks[0] === 'auto' || isLenPct(toks[0]));
  }
  if (prop === 'baseline-shift') {
    return toks.length === 1
      && (['baseline', 'sub', 'super'].includes(toks[0])
        || isLenPct(toks[0]));
  }
  if (prop === 'perspective') {
    return toks.length === 1
      && (toks[0] === 'none' || isLenPct(toks[0]));
  }
  if (['object-position', 'perspective-origin']
      .includes(prop)) {
    return positionValid(layerTokens(v));
  }
  if (prop === 'background-position') {
    return layers.every((layer) =>
      positionValid(layerTokens(layer)));
  }
  if (['background-position-x', 'background-position-y']
      .includes(prop)) {
    const kw = prop.endsWith('-x')
      ? ['left', 'right', 'center'] : ['top', 'bottom',
        'center'];
    const lt = layerTokens(v);
    return (lt.length === 1
        && (kw.includes(lt[0]) || isLenPct(lt[0])))
      || (lt.length === 2 && kw.includes(lt[0])
        && lt[0] !== 'center' && isLenPct(lt[1]));
  }
  if (['contain-intrinsic-width', 'contain-intrinsic-height',
    'contain-intrinsic-block-size',
    'contain-intrinsic-inline-size'].includes(prop)) {
    const lt = toks[0] === 'auto' ? toks.slice(1) : toks;
    return lt.length === 1
      && (lt[0] === 'none' || isLenPct(lt[0]));
  }
  if (prop === 'contain-intrinsic-size') {
    const parts = [];
    for (let k = 0; k < toks.length; k++) {
      if (toks[k] === 'auto') k++;
      if (toks[k] === 'none' || isLenPct(toks[k])) {
        parts.push(toks[k]);
      } else return false;
    }
    return parts.length >= 1 && parts.length <= 2;
  }
  if (prop === 'view-timeline-inset') return lenAuto(2);
  if (prop === 'hyphenate-limit-chars') {
    return v === 'auto'
      || (toks.length >= 1 && toks.length <= 3
        && toks.every(isInt));
  }
  if (prop === 'initial-letter') {
    return v === 'normal'
      || (toks.length >= 1 && toks.length <= 2
        && isNum(toks[0])
        && (toks.length === 1 || isInt(toks[1])));
  }
  if (['border-image-outset', 'border-image-width']
      .includes(prop)) {
    const parts = v.split('/').map((x) => valueTokens(x));
    return parts.every((pt) => pt.length >= 1
      && pt.length <= 4
      && pt.every((t) => isNum(t) || isLenPct(t)
        || t === 'auto'));
  }
  if (prop === 'border-image-slice') {
    const lt = toks.filter((t) => t !== 'fill');
    return lt.length >= 1 && lt.length <= 4
      && lt.every((t) => isNum(t) || isLenPct(t))
      && toks.filter((t) => t === 'fill').length <= 1;
  }
  if (/^corner-.*-shape$/.test(prop)) {
    return toks.length === 1
      && (['round', 'scoop', 'bevel', 'notch', 'square',
        'squircle'].includes(toks[0])
        || fnNameOf(toks[0]) === 'superellipse');
  }
  if (prop === 'object-view-box') {
    return toks.length === 1
      && (toks[0] === 'none'
        || ['inset', 'xywh', 'rect'].includes(
          fnNameOf(toks[0])));
  }
  if (prop === 'border-shape') {
    return v === 'none'
      || toks.some((t) => fnNameOf(t) !== null);
  }
  if (prop === 'd') {
    return toks.length === 1
      && (toks[0] === 'none' || fnNameOf(toks[0]) === 'path');
  }
  if (prop === 'shape-outside') {
    return toks.length === 1
      && (['none', 'margin-box', 'border-box',
        'padding-box', 'content-box'].includes(toks[0])
        || ['circle', 'ellipse', 'inset', 'polygon', 'url',
          'linear-gradient', 'radial-gradient',
          'conic-gradient'].includes(fnNameOf(toks[0])));
  }
  if (prop === 'backdrop-filter') {
    return v === 'none' || toks.every((t) =>
      ['blur', 'brightness', 'contrast', 'drop-shadow',
        'grayscale', 'hue-rotate', 'invert', 'opacity',
        'saturate', 'sepia', 'url'].includes(fnNameOf(t)));
  }
  if (prop === 'font-feature-settings') {
    return v === 'normal' || layers.every((layer) => {
      const lt = layerTokens(layer);
      return isStr(lt[0])
        && lt.slice(1).every((t) => isInt(t)
          || ['on', 'off'].includes(t));
    });
  }
  if (prop === 'font-variation-settings') {
    return v === 'normal' || layers.every((layer) => {
      const lt = layerTokens(layer);
      return lt.length === 2 && isStr(lt[0]) && isNum(lt[1]);
    });
  }
  if (prop === 'font-language-override') {
    return v === 'normal' || (toks.length === 1
      && isStr(toks[0]));
  }
  if (prop === 'hyphenate-character') {
    return v === 'auto' || (toks.length === 1
      && isStr(toks[0]));
  }
  if (prop === '-webkit-locale') {
    return toks.length === 1
      && (toks[0] === 'auto' || isStr(toks[0])
        || ident(toks[0]));
  }
  if (prop === 'list-style-type') {
    return toks.length === 1
      && (ident(toks[0]) || isStr(toks[0])
        || fnNameOf(toks[0]) === 'symbols');
  }
  if (prop === 'list-style') {
    let types = 0, positions = 0, images = 0;
    for (const t of toks) {
      if (['inside', 'outside'].includes(t)) positions++;
      else if (fnNameOf(t) === 'url') images++;
      else if (ident(t) || isStr(t)) types++;
      else return false;
    }
    return types <= 1 && positions <= 1 && images <= 1
      && toks.length > 0;
  }
  if (prop === 'text-emphasis-style') {
    if (toks.length === 1 && isStr(toks[0])) return true;
    const set = ['filled', 'open', 'dot', 'circle',
      'double-circle', 'triangle', 'sesame'];
    return v === 'none'
      || (toks.length >= 1 && toks.length <= 2
        && toks.every((t) => set.includes(t))
        && new Set(toks).size === toks.length);
  }
  if (prop === '-webkit-box-reflect') {
    return v === 'none'
      || (['below', 'above', 'left', 'right']
          .includes(toks[0])
        && toks.slice(1).every((t) => isLenPct(t)
          || fnNameOf(t) !== null));
  }
  if (prop === 'columns') {
    if (v === 'auto') return true;
    if (toks.length > 2) return false;
    const kinds = toks.map((t) => t === 'auto' ? 'auto'
      : isInt(t) ? 'int' : isLenPct(t) ? 'len' : 'bad');
    return !kinds.includes('bad')
      && new Set(kinds).size === kinds.length;
  }
  if (prop === 'flex-flow') {
    const dirs = ['row', 'row-reverse', 'column',
      'column-reverse'];
    const wraps = ['nowrap', 'wrap', 'wrap-reverse'];
    return toks.length >= 1 && toks.length <= 2
      && toks.filter((t) => dirs.includes(t)).length <= 1
      && toks.filter((t) => wraps.includes(t)).length <= 1
      && toks.every((t) => dirs.includes(t)
        || wraps.includes(t));
  }
  if (prop === 'grid-auto-flow') {
    const axes = toks.filter((t) =>
      ['row', 'column'].includes(t)).length;
    const dense = toks.filter((t) => t === 'dense').length;
    return toks.length >= 1 && toks.length <= 2
      && axes <= 1 && dense <= 1
      && toks.every((t) => ['row', 'column', 'dense']
        .includes(t));
  }
  if (prop === 'scroll-snap-type') {
    return v === 'none'
      || (toks.length >= 1 && toks.length <= 2
        && ['x', 'y', 'block', 'inline', 'both']
          .includes(toks[0])
        && (toks.length === 1
          || ['mandatory', 'proximity'].includes(toks[1])));
  }
  if (prop === 'text-decoration-line') {
    const set = ['underline', 'overline', 'line-through',
      'blink'];
    return v === 'none'
      || (toks.length > 0
        && toks.every((t) => set.includes(t))
        && new Set(toks).size === toks.length);
  }
  if (prop === 'text-underline-position') {
    return v === 'auto' || v === 'from-font'
      || (toks.length === 1
        && ['under', 'left', 'right'].includes(toks[0]))
      || (toks.length === 2 && toks[0] === 'under'
        && ['left', 'right'].includes(toks[1]));
  }
  if (prop === 'font-variant') {
    const set = ['normal', 'none', 'small-caps',
      'all-small-caps', 'petite-caps', 'all-petite-caps',
      'unicase', 'titling-caps', 'sub', 'super', 'ruby',
      'emoji', 'text', 'unicode', 'lining-nums',
      'oldstyle-nums', 'proportional-nums', 'tabular-nums',
      'diagonal-fractions', 'stacked-fractions', 'ordinal',
      'slashed-zero', 'common-ligatures',
      'no-common-ligatures', 'discretionary-ligatures',
      'no-discretionary-ligatures', 'historical-ligatures',
      'no-historical-ligatures', 'contextual',
      'no-contextual', 'jis78', 'jis83', 'jis90', 'jis04',
      'simplified', 'traditional', 'full-width',
      'proportional-width'];
    return toks.length > 0
      && toks.every((t) => set.includes(t)
        || ['stylistic', 'styleset', 'character-variant',
          'swash', 'ornaments', 'annotation']
          .includes(fnNameOf(t)))
      && !(toks.includes('normal') && toks.length > 1);
  }
  if (prop === 'font-variant-alternates') {
    return v === 'normal' || toks.every((t) =>
      t === 'historical-forms'
      || ['stylistic', 'styleset', 'character-variant',
        'swash', 'ornaments', 'annotation']
        .includes(fnNameOf(t)));
  }
  /* R31-3 闭集 compound 收口：默认恰好 1 token，
   * 多值合法形态白名单逐项（实机核），其余多 token
   * 一律判假（position:absolute absolute 等 8 例
   * 实机判假旧口径判真 else 藏匿） */
  const closed = SUPPORTS_CLOSED[prop];
  if (closed) {
    const inSet = (t) => closed.includes(t);
    if (prop === 'font-style') {
      return oneOf(closed)
        || (toks.length === 2 && toks[0] === 'oblique'
          && isAngle(toks[1]));
    }
    if (prop === 'color-scheme') {
      /* only 前缀 + light/dark 一至多词（dark dark
       * 实机判真良性、only only/normal light 判假） */
      const lt = toks[0] === 'only' ? toks.slice(1) : toks;
      /* 自定义 ident 亦合法（banana-foo 实机判真，
       * 旧闭集判假在 :0/else:1 方向是真漏） */
      return (lt.length > 0
        && lt.every((t) => ident(t)
          && !['only', 'normal'].includes(t)))
        || v === 'normal';
    }
    if (prop === 'text-wrap') {
      const modes = ['wrap', 'nowrap'];
      const styles = ['balance', 'pretty', 'stable'];
      return (toks.length === 1 && inSet(toks[0]))
        || (toks.length === 2
          && ((modes.includes(toks[0])
              && styles.includes(toks[1]))
            || (styles.includes(toks[0])
              && modes.includes(toks[1]))));
    }
    if (prop === 'scrollbar-gutter') {
      return v === 'auto' || v === 'stable'
        || (toks.length === 2
          && toks.includes('stable')
          && toks.includes('both-edges'));
    }
    if (prop === 'overscroll-behavior') {
      return toks.length >= 1 && toks.length <= 2
        && toks.every(inSet);
    }
    if (['background-attachment', 'background-origin',
      'background-clip', '-webkit-background-clip',
      'background-blend-mode', 'transition-behavior',
      'animation-composition'].includes(prop)) {
      return layers.every((layer) => {
        const lt = layerTokens(layer);
        return lt.length === 1 && inSet(lt[0]);
      });
    }
    if (prop === 'background-repeat') {
      return layers.every((layer) => {
        const lt = layerTokens(layer);
        if (lt.some((t) => t === 'repeat-x'
            || t === 'repeat-y')) {
          return lt.length === 1;
        }
        return lt.length >= 1 && lt.length <= 2
          && lt.every(inSet);
      });
    }
    if (prop === 'background-size') {
      return layers.every((layer) => {
        const lt = layerTokens(layer);
        if (lt.length === 1
            && ['cover', 'contain'].includes(lt[0])) {
          return true;
        }
        return lt.length >= 1 && lt.length <= 2
          && lt.every((t) => t === 'auto' || isLenPct(t));
      });
    }
    if (prop === 'touch-action') {
      if (oneOf(['auto', 'none', 'manipulation'])) {
        return true;
      }
      const xs = toks.filter((t) => ['pan-x', 'pan-left',
        'pan-right'].includes(t)).length;
      const ys = toks.filter((t) => ['pan-y', 'pan-up',
        'pan-down'].includes(t)).length;
      const pinch = toks.filter((t) =>
        t === 'pinch-zoom').length;
      return toks.length > 0 && xs <= 1 && ys <= 1
        && pinch <= 1
        && toks.every((t) => ['pan-x', 'pan-left',
          'pan-right', 'pan-y', 'pan-up', 'pan-down',
          'pinch-zoom'].includes(t));
    }
    if (prop === 'font-synthesis') {
      return v === 'none'
        || (toks.length > 0 && toks.every(inSet)
          && !toks.includes('none')
          && new Set(toks).size === toks.length);
    }
    if (prop === 'paint-order') {
      return v === 'normal'
        || (toks.length >= 1 && toks.length <= 3
          && toks.every((t) => ['stroke', 'fill', 'markers']
            .includes(t))
          && new Set(toks).size === toks.length);
    }
    if (prop === 'scroll-snap-align') {
      return toks.length >= 1 && toks.length <= 2
        && toks.every(inSet);
    }
    if (prop === 'border-image-repeat') {
      return toks.length >= 1 && toks.length <= 2
        && toks.every(inSet);
    }
    if (prop === 'font-variant-east-asian') {
      return v === 'normal'
        || (toks.length > 0 && toks.every(inSet)
          && !toks.includes('normal')
          && new Set(toks).size === toks.length
          && toks.filter((t) => ['jis78', 'jis83', 'jis90',
            'jis04', 'simplified', 'traditional']
            .includes(t)).length <= 1
          && toks.filter((t) => ['full-width',
            'proportional-width'].includes(t)).length <= 1);
    }
    if (prop === 'font-variant-ligatures') {
      return v === 'normal' || v === 'none'
        || (toks.length > 0 && toks.every(inSet)
          && !toks.includes('normal')
          && !toks.includes('none')
          && new Set(toks).size === toks.length);
    }
    if (prop === 'font-variant-numeric') {
      return v === 'normal'
        || (toks.length > 0 && toks.every(inSet)
          && !toks.includes('normal')
          && new Set(toks).size === toks.length
          && toks.filter((t) => ['lining-nums',
            'oldstyle-nums'].includes(t)).length <= 1
          && toks.filter((t) => ['proportional-nums',
            'tabular-nums'].includes(t)).length <= 1
          && toks.filter((t) => ['diagonal-fractions',
            'stacked-fractions'].includes(t)).length <= 1);
    }
    if (prop === 'text-emphasis-position') {
      return (toks.length === 1
          && ['over', 'under'].includes(toks[0]))
        || (toks.length === 2
          && toks.filter((t) => ['over', 'under']
            .includes(t)).length === 1
          && toks.filter((t) => ['left', 'right']
            .includes(t)).length === 1);
    }
    if (prop === 'position-area') {
      return v === 'none'
        || (toks.length >= 1 && toks.length <= 2
          && toks.every(inSet) && !toks.includes('none'));
    }
    if (prop === 'text-box-edge') {
      return v === 'auto' || v === 'text'
        || (toks.length === 2 && toks.every(inSet)
          && !toks.includes('auto'));
    }
    if (prop === '-webkit-text-decorations-in-effect') {
      return v === 'none'
        || (toks.length > 0 && toks.every(inSet)
          && !toks.includes('none')
          && new Set(toks).size === toks.length);
    }
    /* justify/align/place 组合文法 */
    const safePos = (lt, positions) =>
      lt.length === 2 && ['safe', 'unsafe'].includes(lt[0])
      && positions.includes(lt[1]);
    const baselinePos = (lt) => lt.length === 2
      && ['first', 'last'].includes(lt[0])
      && lt[1] === 'baseline';
    const justifyContentValid = (lt) =>
      (lt.length === 1
        && SUPPORTS_CLOSED['justify-content']
          .includes(lt[0])
        && !['safe', 'unsafe'].includes(lt[0]))
      || safePos(lt, ['center', 'start', 'end',
        'flex-start', 'flex-end', 'left', 'right']);
    const alignContentValid = (lt) =>
      (lt.length === 1
        && SUPPORTS_CLOSED['align-content'].includes(lt[0])
        && !['safe', 'unsafe', 'first', 'last']
          .includes(lt[0]))
      || baselinePos(lt)
      || safePos(lt, ['center', 'start', 'end',
        'flex-start', 'flex-end']);
    const alignItemsValid = (lt, allowAuto) =>
      (lt.length === 1
        && (SUPPORTS_CLOSED['align-items'].includes(lt[0])
          || (allowAuto && lt[0] === 'auto'))
        && !['safe', 'unsafe', 'first', 'last']
          .includes(lt[0]))
      || baselinePos(lt)
      || safePos(lt, ['center', 'start', 'end',
        'flex-start', 'flex-end', 'self-start', 'self-end',
        'stretch']);
    const justifyItemsValid = (lt, allowAuto,
        allowLegacy) =>
      (lt.length === 1
        && (SUPPORTS_CLOSED['justify-items'].includes(lt[0])
          || (allowAuto && lt[0] === 'auto'))
        && !['safe', 'unsafe', 'first', 'last', 'legacy']
          .includes(lt[0]))
      || baselinePos(lt)
      || (allowLegacy && lt.length === 1
        && lt[0] === 'legacy')
      || safePos(lt, ['center', 'start', 'end',
        'flex-start', 'flex-end', 'self-start', 'self-end',
        'left', 'right', 'stretch'])
      || (allowLegacy && lt.length === 2
        && ((lt[0] === 'legacy'
            && ['left', 'right', 'center'].includes(lt[1]))
          || (lt[1] === 'legacy'
            && ['left', 'right', 'center'].includes(lt[0]))));
    if (prop === 'justify-content') {
      return justifyContentValid(toks);
    }
    if (prop === 'align-content') {
      return alignContentValid(toks);
    }
    if (prop === 'align-items') {
      return alignItemsValid(toks, false);
    }
    if (prop === 'align-self') {
      return alignItemsValid(toks, true);
    }
    if (prop === 'justify-items') {
      return justifyItemsValid(toks, false, true);
    }
    if (prop === 'justify-self') {
      return justifyItemsValid(toks, true, false);
    }
    if (['place-items', 'place-content', 'place-self']
        .includes(prop)) {
      const firstValid = prop === 'place-content'
        ? alignContentValid
        : (lt) => alignItemsValid(lt, prop === 'place-self');
      const secondValid = prop === 'place-content'
        ? justifyContentValid
        : (lt) => justifyItemsValid(lt,
            prop === 'place-self', false);
      if (firstValid(toks) || secondValid(toks)) return true;
      for (let k = 1; k < toks.length; k++) {
        if (firstValid(toks.slice(0, k))
            && secondValid(toks.slice(k))) return true;
      }
      return false;
    }
    if (prop === 'font-stretch') {
      return oneOf(closed)
        || (toks.length === 1 && isLenPct(toks[0])
          && toks[0].endsWith('%'));
    }
    /* 默认闭集：恰好 1 token 且在集内 */
    return toks.length === 1 && inSet(toks[0]);
  }
  /* 未分类已知属性：含裸 ident 一律判假（banana 类
   * 无效关键词不洗白），纯数值/函数/字符串放行 */
  return !toks.some((t) => ident(t));
}
function supportsTri(inner, vars) {
  const s = inner.trim();
  const low = s.toLowerCase();
  if (/^not\b/.test(low)) {
    return triNot(supportsTri(s.slice(3).trim()
      .replace(/^\(([\s\S]*)\)$/, '$1'), vars));
  }
  for (const op of [' and ', ' or ']) {
    const idx = (() => {
      let depth = 0;
      for (let i = 0; i < s.length; i++) {
        if (s[i] === '(') depth++;
        else if (s[i] === ')') depth--;
        else if (depth === 0
            && low.startsWith(op, i)) return i;
      }
      return -1;
    })();
    if (idx > 0) {
      const a = supportsTri(s.slice(0, idx), vars);
      const b = supportsTri(s.slice(idx + op.length), vars);
      return op === ' and ' ? triAnd(a, b) : triOr(a, b);
    }
  }
  const fnM = low.match(/^(selector|font-tech|font-format)\(/);
  if (fnM) return null;
  const decl = s.replace(/^\(([\s\S]*)\)$/, '$1').trim();
  const ci = topColon(decl);
  if (ci < 0) return null;
  const prop = normProp(decl.slice(0, ci));
  const val = lowerKeepVarNames(decl.slice(ci + 1).trim());
  if (prop.startsWith('--')) return true;
  if (!SUPPORTS_KNOWN_PROPS.has(prop)) return false;
  if (!val) return false;
  /* R31-3 mask-border shorthand Chromium 全判假
   * （none/url/长度均 false，longhand 另算） */
  if (prop === 'mask-border') return false;
  if (GUARDED_PROPS.includes(prop)) {
    return declValueValid(prop, val, null) ? true : false;
  }
  return supportsValueValid(prop, val);
}
function styleTri(inner, vars) {
  const s = inner.trim();
  const ci = topColon(s);
  const propRaw = (ci < 0 ? s : s.slice(0, ci)).trim();
  if (!propRaw.startsWith('--')) return null;
  const name = varNameOf(propRaw);
  const norm = (v) => stripOuterParens(
    lowerKeepVarNames(String(v).trim()))
    .replace(/\s+/g, ' ');
  const det = vars && vars[name] !== undefined
    ? norm(vars[name]) : undefined;
  const poss = ((vars && vars.__possible
    && vars.__possible[name]) || [])
    .map((e) => norm(e.val !== undefined ? e.val : e));
  if (ci < 0) {
    if (det !== undefined && !poss.length) return true;
    if (det === undefined && !poss.length) return false;
    return null;
  }
  const want = norm(s.slice(ci + 1));
  const detEq = det !== undefined && det === want;
  const possEq = poss.some((v) => v === want);
  const possNe = poss.some((v) => v !== want);
  if (detEq && !possNe) return true;
  if (!detEq && !possEq) return false;
  return null;
}
function ifCondTri(cond, vars) {
  const s = cond.trim();
  const low = s.toLowerCase();
  if (/^not\b/.test(low)) {
    return triNot(ifCondTri(s.slice(3).trim(), vars));
  }
  for (const op of [' and ', ' or ']) {
    let depth = 0, idx = -1;
    for (let i = 0; i < s.length; i++) {
      if (s[i] === '(') depth++;
      else if (s[i] === ')') depth--;
      else if (depth === 0 && low.startsWith(op, i)) {
        idx = i; break;
      }
    }
    if (idx > 0) {
      const a = ifCondTri(s.slice(0, idx), vars);
      const b = ifCondTri(s.slice(idx + op.length), vars);
      return op === ' and ' ? triAnd(a, b) : triOr(a, b);
    }
  }
  const fnM = low.match(/^(media|supports|style)\(/);
  if (fnM) {
    const open = s.indexOf('(');
    const close = balancedCallEnd(s, open);
    if (close < 0) return null;
    const inner = s.slice(open + 1, close);
    if (fnM[1] === 'media') {
      return splitTopChar(inner, ',')
        .map((q) => mediaQueryTri(q))
        .reduce((a, b) => triOr(a, b), false);
    }
    if (fnM[1] === 'supports') return supportsTri(inner, vars);
    return styleTri(inner, vars);
  }
  if (s.startsWith('(') && s.endsWith(')')) {
    return ifCondTri(s.slice(1, -1), vars);
  }
  return null;
}
function ifBranchValues(inner, vars) {
  const branches = splitTopChar(inner, ';')
    .map((b) => b.trim()).filter(Boolean);
  const values = [];
  let sawTrue = false, hasElse = false;
  /* R30-2 range 左值函数式等整声明无效条件：任一支
   * 条件 invalid 整 if() 声明无效丢弃保留前写，
   * 与条件判假走 else 区分（实机核） */
  for (const b of branches) {
    const ci0 = topColon(b);
    if (ci0 < 0) continue;
    const cond0 = b.slice(0, ci0).trim();
    if (cond0.toLowerCase() === 'else') continue;
    if (ifCondTri(cond0, vars) === 'invalid') {
      return ['__if_invalid__'];
    }
  }
  for (const b of branches) {
    const ci = topColon(b);
    if (ci < 0) continue;
    const cond = b.slice(0, ci).trim();
    const val = b.slice(ci + 1).trim();
    if (cond.toLowerCase() === 'else') {
      hasElse = true;
      if (!sawTrue) values.push(val);
      break;
    }
    if (sawTrue) continue;
    const tri = ifCondTri(cond, vars);
    if (tri === true) { values.push(val); sawTrue = true; }
    else if (tri === null) values.push(val);
  }
  if (!sawTrue && !hasElse) values.push('__if_unset__');
  return values.length ? values : ['__if_unset__'];
}
function returnsMismatch(returns, result) {
  if (!returns) return false;
  const types = [...returns.matchAll(/<([a-z-]+)>/g)]
    .map((m) => m[1]);
  if (!types.length) return false;
  const v = stripOuterParens(String(result).trim().toLowerCase());
  if (/\b(var|calc|min|max|clamp|if)\(/.test(v)
      || /--(?:\\.|[\w\u0080-\uFFFF-])+\(/.test(v)) return false;
  const isNum = /^[+-]?(\d+\.?\d*|\.\d+)$/.test(v);
  const isPct = /^[+-]?(\d+\.?\d*|\.\d+)%$/.test(v);
  const isLen = /^[+-]?(\d+\.?\d*|\.\d+)(px|em|rem|vw|vh|cm|mm|in|pt|pc|ch|ex|cap|ic|lh|svw|svh|dvw|dvh|lvw|lvh|cqw|cqh)$/
    .test(v) || v === '0';
  const isAngle = /^[+-]?(\d+\.?\d*|\.\d+)(deg|rad|grad|turn)$/
    .test(v);
  const isTime = /^[+-]?(\d+\.?\d*|\.\d+)(ms|s)$/.test(v);
  const isIdent = /^[a-z][a-z0-9-]*$/.test(v);
  const isColor = isColorTok(v);
  const isImage = /^(linear-gradient|radial-gradient|conic-gradient|repeating-linear-gradient|repeating-radial-gradient|url|image|image-set|cross-fade|element)\(/
    .test(v);
  const okFor = {
    number: isNum, integer: isNum, percentage: isPct,
    length: isLen, 'length-percentage': isLen || isPct,
    angle: isAngle, time: isTime, frequency: false,
    resolution: false, color: isColor,
    'custom-ident': isIdent, ident: isIdent,
    image: isImage, url: isImage,
    'transform-function': /^[a-z-]+\(/.test(v),
    'transform-list': /^[a-z-]+\(/.test(v),
  };
  const known = types.filter((t) => t in okFor);
  if (!known.length) return false;
  return !known.some((t) => okFor[t]);
}
function expandCustomFn(defs, argsText) {
  const values = [];
  const args = argsText.trim()
    ? splitTopLevel(argsText) : [];
  for (const def of defs) {
    const bound = {};
    let bad = false, pos = 0;
    for (const a of args) {
      const named = a.match(
        /^\s*(--(?:\\.|[\w\u0080-\uFFFF-])+)\s*:\s*([\s\S]+)$/);
      if (named && def.params.some(
          (p) => p.name === varNameOf(named[1]))) {
        bound[varNameOf(named[1])] = named[2].trim();
      } else if (pos < def.params.length) {
        bound[def.params[pos++].name] = a.trim();
      } else bad = true;
    }
    for (const p of def.params) {
      if (bound[p.name] === undefined) {
        if (p.def !== undefined) bound[p.name] = p.def;
        else bad = true;
      }
    }
    if (bad) { values.push('__if_unset__'); continue; }
    for (const result of def.results) {
      let out = result;
      const subst = (name, val) => {
        /* R30-1 参数/局部名转义形态 var(--\\76)/var(--v\\.x)
         * 与裸名同名代入（名经 varNameOf 归一比对） */
        let rebuilt = '', last = 0;
        for (const m of out.matchAll(/\bvar\(/gi)) {
          if (m.index < last) continue;
          const open = m.index + m[0].length - 1;
          let depth = 0, close = -1, comma = -1, q = '';
          for (let k = open; k < out.length; k++) {
            const ch = out[k];
            if (q) {
              if (ch === '\\') k++;
              else if (ch === q) q = '';
              continue;
            }
            if (ch === '\\') { k++; continue; }
            if (ch === '"' || ch === "'") q = ch;
            else if (ch === '(') depth++;
            else if (ch === ')') {
              depth--;
              if (depth === 0) { close = k; break; }
            } else if (ch === ',' && depth === 1 && comma < 0) {
              comma = k;
            }
          }
          if (close < 0) continue;
          const nm = varNameOf(out.slice(open + 1,
            comma >= 0 ? comma : close));
          if (nm !== name) continue;
          rebuilt += out.slice(last, m.index)
            + '(' + val + ')';
          last = close + 1;
        }
        out = rebuilt + out.slice(last);
      };
      for (const [name, val] of Object.entries(bound)) {
        subst(name, val);
      }
      for (const [name, val] of Object.entries(def.locals)) {
        if (!(name in bound)) subst(name, val);
      }
      values.push(returnsMismatch(def.returns, out)
        ? '__if_unset__' : '(' + out + ')');
    }
    if (def.conditional) values.push('__if_unset__');
  }
  return values.length ? values : ['__if_unset__'];
}
function findExpandable(text, vars) {
  const src = String(text);
  /* if() 与 --fn() 调用（字符串内不算，转义引号不进
   * 字符串态） */
  let quote = '';
  for (let i = 0; i < src.length; i++) {
    const c = src[i];
    if (quote) {
      if (c === '\\') i++;
      else if (c === quote) quote = '';
      continue;
    }
    if (c === '\\') { i++; continue; }
    if (c === '"' || c === "'") { quote = c; continue; }
    const rest = src.slice(i);
    const ifM = rest.match(/^if\(/i);
    if (ifM && !/[\w-]/.test(src[i - 1] || '')) {
      const open = i + 2;
      const close = balancedCallEnd(src, open);
      if (close > 0) {
        return { kind: 'if', start: i, end: close + 1,
          values: ifBranchValues(
            src.slice(open + 1, close), vars) };
      }
    }
    const fnM = rest.match(/^(--(?:\\.|[\w\u0080-\uFFFF-])+)\(/);
    if (fnM && !/[\w-]/.test(src[i - 1] || '')) {
      const name = varNameOf(fnM[1]);
      const open = i + fnM[1].length;
      const close = balancedCallEnd(src, open);
      if (close > 0) {
        const defs = vars && vars.__functions
          && vars.__functions[name];
        return { kind: 'fn', start: i, end: close + 1,
          values: defs
            ? expandCustomFn(defs, src.slice(open + 1, close))
            : ['__if_unset__'] };
      }
    }
  }
  return null;
}
function expandVarVariants(body, vars) {
  const possible = (vars && vars.__possible) || {};
  /* R15 G3 截断 fail-closed：iter 上限/variant 触顶时
   * 不静默丢弃未展开路径，追加哨兵 variant 判读侧按
   * 藏匿挡。每 variant 记已决变量名：possible fallback
   * 原路径只决一次；代入时同名 var 全部出现处一并
   * 替换。R29：if()/@function 展开是替换式（不保留
   * 未展开原路径，否则无效声明丢弃把救援洗成藏匿
   * 前写误挡）；确定变量值/fallback 含 if/fn 时先代入
   * 确定值（fallback 不可达不误挡、值内 if 后续展开）。 */
  const parseVarAt = (v, m) => {
    const open = m.index + m[0].length - 1;
    let depth = 0, close = -1, comma = -1, quote = '';
    for (let i = open; i < v.length; i++) {
      const c = v[i];
      if (quote) {
        if (c === '\\') i++;
        else if (c === quote) quote = '';
        continue;
      }
      if (c === '\\') { i++; continue; }
      if (c === '"' || c === "'") quote = c;
      else if (c === '(') depth++;
      else if (c === ')') {
        depth--;
        if (depth === 0) { close = i; break; }
      } else if (c === ',' && depth === 1 && comma < 0) comma = i;
    }
    if (close < 0) return null;
    return { start: m.index, end: close + 1,
      name: varNameOf(v.slice(open + 1,
        comma >= 0 ? comma : close)),
      fallback: comma >= 0 ? v.slice(comma + 1, close) : '' };
  };
  const hasExpandable = (t) => !!findExpandable(t, vars);
  const firstHit = (v, done) => {
    for (const m of v.matchAll(/\bvar\(/gi)) {
      const hit = parseVarAt(v, m);
      if (hit && !done.has('p:' + hit.name)
          && possible[hit.name] && possible[hit.name].length) {
        return { kind: 'possible', ...hit };
      }
    }
    for (const m of v.matchAll(/\bvar\(/gi)) {
      const hit = parseVarAt(v, m);
      if (hit && !done.has('d:' + hit.name)
          && vars && vars[hit.name] !== undefined
          && (hasExpandable(vars[hit.name])
            || hasExpandable(hit.fallback))) {
        return { kind: 'detvar', ...hit };
      }
    }
    const exp = findExpandable(v, vars);
    if (exp) return exp;
    return null;
  };
  const replaceAllVar = (v, name, val) => {
    let out = '', i = 0;
    for (const m of v.matchAll(/\bvar\(/gi)) {
      if (m.index < i) continue;
      const hit = parseVarAt(v, m);
      if (!hit || hit.name !== name) continue;
      out += v.slice(i, hit.start) + '(' + val + ')';
      i = hit.end;
    }
    return out + v.slice(i);
  };
  let variants = [{ text: String(body), done: new Set() }];
  let truncated = false;
  for (let iter = 0; iter < 16; iter++) {
    const next = [];
    let changed = false;
    for (const v of variants) {
      const hit = firstHit(v.text, v.done);
      if (!hit) { next.push(v); continue; }
      changed = true;
      if (hit.kind === 'possible') {
        const done = new Set([...v.done, 'p:' + hit.name]);
        next.push({ text: v.text, done });
        for (const entry of possible[hit.name]) {
          next.push({ text: replaceAllVar(v.text, hit.name,
            entry.val !== undefined ? entry.val : entry), done });
        }
      } else if (hit.kind === 'detvar') {
        const done = new Set([...v.done, 'd:' + hit.name]);
        next.push({ text: replaceAllVar(v.text, hit.name,
          vars[hit.name]), done });
      } else {
        for (const val of hit.values) {
          next.push({ text: v.text.slice(0, hit.start) + val
            + v.text.slice(hit.end), done: v.done });
        }
      }
    }
    const seen = new Set();
    variants = next.filter((v) => {
      const key = v.text + '|' + [...v.done].sort().join(',');
      if (seen.has(key)) return false;
      seen.add(key);
      return true;
    });
    if (variants.length > 64) {
      truncated = true;
      variants = variants.slice(0, 64);
    }
    if (!changed) break;
    if (iter === 15 && variants.some((v) =>
      firstHit(v.text, v.done))) truncated = true;
  }
  const texts = variants.map((v) => v.text);
  if (truncated) texts.push('__variant_truncated__');
  return texts;
}
function declMaskHides(body, vars) {
  return expandVarVariants(relevantDeclBody(body), vars)
    .some((v) => declMaskHidesOnce(v, vars));
}
function declHides(body, vars) {
  return expandVarVariants(relevantDeclBody(body), vars)
    .some((v) => declHidesOnce(v, vars));
}
function declMaskHidesOnce(body, vars) {
  if (String(body).includes('__variant_truncated__')) return true;
  /* R21 mask 净效果：同属性胜选声明定 var 缺失/inherit，
   * shorthand 与 longhand 按书写序拼装（longhand 在
   * shorthand 之前被重置、之后覆盖对应面；mask-image
   * 在 shorthand 之后只换图像面、位置/尺寸保留）。 */
  const decls = parseRuleDecls(body, vars)
    .filter((d) => d.valid !== false
      && MASK_PROPS.includes(d.rawProp))
    .map((d) => ({ prop: d.rawProp,
      val: resolveVars(d.rawVal, vars),
      order: d.order, important: d.important }));
  if (!decls.length) return false;
  const winOf = (props) => {
    let best = null;
    for (const d of decls) {
      if (!props.includes(d.prop)) continue;
      if (best && best.important && !d.important) continue;
      best = d;
    }
    return best;
  };
  for (const prop of new Set(decls.map((d) => d.prop))) {
    const w = winOf([prop]);
    if (w.val === '__var_missing__') return true;
    if (['inherit', 'revert', 'revert-layer']
        .includes(stripOuterParens(w.val))) return true;
  }
  if (maskBorderHides(decls)) return true;
  const shorthandD = winOf(['mask', '-webkit-mask']);
  const imageD = winOf(['mask-image', '-webkit-mask-image']);
  const shorthand = shorthandD
    ? stripOuterParens(shorthandD.val) : null;
  const image = imageD ? stripOuterParens(imageD.val) : null;
  const shorthandActive = shorthand !== null
    && !['none', 'initial', 'unset'].includes(shorthand);
  const imageAfter = imageD && (!shorthandD
    || imageD.order > shorthandD.order
    || (imageD.important && !shorthandD.important));
  let layers = null;
  if (shorthandActive) {
    layers = splitTopLevel(shorthand)
      .map((l) => parseMaskLayer(l, vars));
    if (imageAfter && image !== null) {
      if (['none', 'initial', 'unset'].includes(image)) {
        layers.forEach((layer) => {
          layer.alpha = 1; layer.lum = 1;
          layer.explicitNone = true;
        });
      } else {
        const imgLayers = splitTopLevel(image)
          .map((l) => parseMaskLayer(l, vars));
        layers.forEach((layer, idx) => {
          const src = imgLayers[idx % imgLayers.length];
          layer.alpha = src.alpha;
          layer.lum = src.lum;
        });
      }
    }
  } else if (image !== null && imageAfter) {
    if (['none', 'initial', 'unset'].includes(image)) {
      layers = [{ alpha: 1, lum: 1, position: [], size: [],
        repeat: [], composite: [], mode: [], posX: null,
        posY: null, explicitNone: true }];
    } else {
      layers = splitTopLevel(image)
        .map((l) => parseMaskLayer(l, vars));
    }
  } else {
    layers = [{ alpha: null, lum: null, position: [], size: [],
      repeat: [], composite: [], mode: [], posX: null,
      posY: null }];
    if (shorthand !== null || image !== null) {
      layers[0].explicitNone = true;
      layers[0].alpha = 1;
      layers[0].lum = 1;
    }
  }
  const afterShorthand = (d) => !shorthandD
    || d.order > shorthandD.order
    || (d.important && !shorthandD.important);
  const applyList = (props, key, parse) => {
    const d = winOf(props);
    if (!d || !afterShorthand(d)) return;
    const val = d.val;
    if (['initial', 'unset']
        .includes(stripOuterParens(val))) return;
    const parts = splitTopLevel(val);
    layers.forEach((layer, idx) => {
      layer[key] = parse(parts[idx % parts.length]);
    });
  };
  applyList(['mask-position', '-webkit-mask-position'],
    'position', (v) => flatMaskTokens(layerTokens(v)));
  applyList(['mask-size', '-webkit-mask-size'],
    'size', (v) => flatMaskTokens(layerTokens(v)));
  applyList(['mask-repeat', '-webkit-mask-repeat'],
    'repeat', (v) => flatMaskTokens(layerTokens(v))
      .filter((t) => MASK_REPEAT_KW.includes(t)));
  applyList(['mask-composite', '-webkit-mask-composite'],
    'composite', (v) => flatMaskTokens(layerTokens(v))
      .filter((t) => MASK_COMPOSITE_KW.includes(t)));
  applyList(['mask-mode', '-webkit-mask-mode',
      'mask-source-type', '-webkit-mask-source-type'],
    'mode', (v) => flatMaskTokens(layerTokens(v))
      .filter((t) => ['luminance', 'alpha', 'match-source']
        .includes(t)));
  for (const [props, key] of [
      [['mask-position-x', '-webkit-mask-position-x'], 'posX'],
      [['mask-position-y', '-webkit-mask-position-y'], 'posY']]) {
    const d = winOf(props);
    if (d && afterShorthand(d)
        && d.val !== 'initial' && d.val !== 'unset') {
      layers.forEach((layer) => {
        layer[key] = flatMaskTokens(layerTokens(d.val));
      });
    }
  }
  return layers.some((l) => maskLayerHides(l, vars));
}
/* R21 组合合成判读：同规则多声明按净效果判，不再逐声明
 * 各判各的（scale(0.2) scale(0.2) 单看都过线、合成 0.04
 * 藏匿；rotateY(60deg) 两段合成背面；opacity/filter/color
 * alpha 各 0.6 合成 0.216）。别名与标准名同 canonical
 * 属性，级联胜选（!important 优先、同级后写胜）决定净值，
 * 被覆盖的败选声明不参与合成。 */
const CANON_PROP = {
  '-webkit-transform': 'transform',
  '-webkit-transform-origin': 'transform-origin',
  '-webkit-clip-path': 'clip-path',
  '-webkit-filter': 'filter',
  '-webkit-opacity': 'opacity',
  '-webkit-animation': 'animation',
  '-webkit-animation-name': 'animation-name',
  '-webkit-animation-duration': 'animation-duration',
  '-webkit-animation-delay': 'animation-delay',
  '-webkit-animation-iteration-count':
    'animation-iteration-count',
  '-webkit-animation-direction': 'animation-direction',
  '-webkit-animation-fill-mode': 'animation-fill-mode',
  '-webkit-animation-play-state': 'animation-play-state',
  '-webkit-animation-timing-function':
    'animation-timing-function',
  '-webkit-backface-visibility': 'backface-visibility',
  '-webkit-flex': 'flex',
  '-webkit-flex-basis': 'flex-basis',
  'grid-gap': 'gap',
  'grid-row-gap': 'row-gap',
  'grid-column-gap': 'column-gap',
  '-webkit-column-gap': 'column-gap',
  /* R22-3 -webkit- 逻辑别名 canonical（实机别名效应核） */
  '-webkit-margin-start': 'margin-inline-start',
  '-webkit-margin-end': 'margin-inline-end',
  '-webkit-margin-before': 'margin-block-start',
  '-webkit-margin-after': 'margin-block-end',
  '-webkit-padding-start': 'padding-inline-start',
  '-webkit-padding-end': 'padding-inline-end',
  '-webkit-padding-before': 'padding-block-start',
  '-webkit-padding-after': 'padding-block-end',
  '-webkit-logical-width': 'inline-size',
  '-webkit-logical-height': 'block-size',
  '-webkit-min-logical-width': 'min-inline-size',
  '-webkit-max-logical-width': 'max-inline-size',
  '-webkit-min-logical-height': 'min-block-size',
  '-webkit-max-logical-height': 'max-block-size',
  '-webkit-transform-origin-x': 'transform-origin-x',
  '-webkit-transform-origin-y': 'transform-origin-y',
  '-webkit-transform-origin-z': 'transform-origin-z',
};
function canonProp(prop) {
  return CANON_PROP[prop] || prop;
}
/* R22-2 无效胜选声明全族回判：浏览器解析期丢弃语法无效
 * 声明（opacity:0;opacity:banana 实机 computed 仍 0，
 * filter/color/backface/contain/zoom/mask-image/overflow/
 * flex-basis 同核），无效后写不覆盖有效前写。全 canonical
 * 属性统一：parseRuleDecls 标 valid，级联胜选/有序拼装
 * （mask/animation/offset/origin/布局侧）一律跳过无效
 * 声明；有效后写恢复良性。例外：animation-name 与
 * animation 简写里的 banana 是合法 keyframes 名、
 * container 简写的 banana 是合法容器名、animation-
 * timeline 的 banana 是合法 timeline 名，不按无效丢。
 * var/env/attr 含参声明解析期合法（计算期无效走 unset
 * 语义与既有 var 缺失 fail-closed），不按展开值判无效。
 * 判读口径：只丢「明确无效」（闭集关键词外裸词、未知
 * 函数、单位类错位如 opacity:0px、负值越域如 padding
 * 负长度）；拿不准的复杂值按有效保守判读，不误丢产品
 * 声明。无效声明单独出现不藏匿（transform:banana 单独
 * 良性，收口旧保守误挡）。 */
const NAMED_COLORS = new Set(('aliceblue antiquewhite aqua '
  + 'aquamarine azure beige bisque black blanchedalmond blue '
  + 'blueviolet brown burlywood cadetblue chartreuse chocolate '
  + 'coral cornflowerblue cornsilk crimson cyan darkblue '
  + 'darkcyan darkgoldenrod darkgray darkgreen darkgrey '
  + 'darkkhaki darkmagenta darkolivegreen darkorange '
  + 'darkorchid darkred darksalmon darkseagreen '
  + 'darkslateblue darkslategray darkslategrey darkturquoise '
  + 'darkviolet deeppink deepskyblue dimgray dimgrey '
  + 'dodgerblue firebrick floralwhite forestgreen fuchsia '
  + 'gainsboro ghostwhite gold goldenrod gray green '
  + 'greenyellow grey honeydew hotpink indianred indigo '
  + 'ivory khaki lavender lavenderblush lawngreen '
  + 'lemonchiffon lightblue lightcoral lightcyan '
  + 'lightgoldenrodyellow lightgray lightgreen lightgrey '
  + 'lightpink lightsalmon lightseagreen lightskyblue '
  + 'lightslategray lightslategrey lightsteelblue lightyellow '
  + 'lime limegreen linen magenta maroon mediumaquamarine '
  + 'mediumblue mediumorchid mediumpurple mediumseagreen '
  + 'mediumslateblue mediumspringgreen mediumturquoise '
  + 'mediumvioletred midnightblue mintcream mistyrose '
  + 'moccasin navajowhite navy oldlace olive olivedrab '
  + 'orange orangered orchid palegoldenrod palegreen '
  + 'paleturquoise palevioletred papayawhip peachpuff peru '
  + 'pink plum powderblue purple rebeccapurple red rosybrown '
  + 'royalblue saddlebrown salmon sandybrown seagreen '
  + 'seashell sienna silver skyblue slateblue slategray '
  + 'slategrey snow springgreen steelblue tan teal thistle '
  + 'tomato turquoise violet wheat white whitesmoke yellow '
  + 'yellowgreen transparent currentcolor canvas canvastext '
  + 'linktext visitedtext activetext buttonface buttontext '
  + 'buttonborder field fieldtext highlight highlighttext '
  + 'selecteditem selecteditemtext mark marktext graytext '
  + 'accentcolor accentcolortext').split(' '));
const COLOR_FNS = ['rgb', 'rgba', 'hsl', 'hsla', 'hwb', 'lab',
  'lch', 'oklab', 'oklch', 'color', 'color-mix', 'light-dark'];
const IMAGE_FNS = ['linear-gradient', 'radial-gradient',
  'conic-gradient', 'repeating-linear-gradient',
  'repeating-radial-gradient', 'repeating-conic-gradient',
  'url', 'image-set', 'cross-fade', 'element', 'paint',
  'image'];
function fnNameOf(tok) {
  const m = String(tok).match(/^([a-z][a-z0-9-]*)\(/);
  return m ? m[1] : null;
}
/* R23-1 数学函数类型回判：calc/min/max/clamp/round 等
 * 按属性期望类型判读（Chromium 实机：opacity:calc(1px)/
 * min(1px,1)/clamp(0px,1,2)/calc(1px + 1)/round(1px)/
 * sin(1px)/pow(2px,2) 全整声明无效，藏匿前写保留；
 * width:calc(1)/calc(1deg)、rotate:calc(1px)、
 * animation-duration:calc(1px) 同理）。类型代数：
 * +/- 与 min/max/clamp/round/mod/rem/hypot/atan2 须同类
 * （length+percentage=length-percentage），* 须一侧
 * number，/ 右侧须 number；abs 保类型、sign→number、
 * pow/sqrt/log/exp 须 number、sin/cos/tan 收 angle|number
 * →number、asin/acos/atan 收 number→angle。二元 +/-
 * 两侧须空白（calc(1+1)/calc(1 +1)/calc(1px--2px)
 * 实机无效，calc(1px - -2px) 有效）。除零/NaN 是有效
 * 声明（used 值 0，见 evalCalc），不在此判无效。
 * 返回类型串或 null（明确无效）；anchor/anchor-size
 * 按 length-percentage 保守收。 */
function mathTypeOf(tok) {
  const src = String(tok).trim();
  let i = 0;
  let mathDepth = 0;
  let inCalcSize = false;
  const skipWs = () => {
    let n = 0;
    /* R27-4 与 evalCalc 同 CSS 空白全集（LF/CR/FF） */
    while (' \t\n\r\f'.includes(src[i])) { i++; n++; }
    return n;
  };
  const merge = (a, b) => {
    if (!a || !b) return null;
    if (a === b) return a;
    const lp = ['length', 'percentage', 'length-percentage'];
    if (lp.includes(a) && lp.includes(b)) {
      return 'length-percentage';
    }
    return null;
  };
  function parseSum() {
    let left = parseProduct();
    if (!left) return null;
    for (;;) {
      const save = i;
      const wsBefore = skipWs();
      const op = src[i];
      if (op !== '+' && op !== '-') { i = save; return left; }
      /* 带符号数 token（-2px）不是二元运算符 */
      if (/[\d.]/.test(src[i + 1] || '')) { i = save; return left; }
      if (!wsBefore) return null;
      i++;
      if (!skipWs()) return null;
      const right = parseProduct();
      if (!right) return null;
      left = merge(left, right);
      if (!left) return null;
    }
  }
  function parseProduct() {
    let left = parseValue();
    if (!left) return null;
    for (;;) {
      const save = i;
      skipWs();
      const op = src[i];
      if (op !== '*' && op !== '/') { i = save; return left; }
      i++;
      skipWs();
      const right = parseValue();
      if (!right) return null;
      if (op === '*') {
        if (left === 'number') left = right;
        else if (right !== 'number') return null;
      } else if (right === 'number') {
        /* 保左类 */
      } else if (merge(left, right) !== null
          && left !== 'flex' && right !== 'flex') {
        /* R24-1 同类除法得 number：length/length、
         * percentage/percentage、length/percentage 互除、
         * angle/angle、time/time、frequency/resolution
         * 同类（实机全 supports）；number/length、
         * length/angle、flex/flex 无效。 */
        left = 'number';
      } else return null;
    }
  }
  function parseValue() {
    skipWs();
    if (src[i] === '(') {
      i++;
      const inner = parseSum();
      skipWs();
      if (!inner || src[i] !== ')') return null;
      i++;
      return inner;
    }
    const signM = src.slice(i).match(/^[+-](?=[\d.])/);
    const numM = src.slice(i).match(new RegExp(
      '^[+-]?(?:\\d+\\.?\\d*|\\.\\d+)(?:e[+-]?\\d+)?'
      + '([a-z%]+)?(?![\\w%])'));
    if (numM && (signM || /^[+-]?[\d.]/.test(src.slice(i)))) {
      i += numM[0].length;
      const unit = (numM[1] || '').toLowerCase();
      if (!unit) return 'number';
      if (unit === '%') return 'percentage';
      const cat = unitCat(unit);
      if (cat === 'px' || cat === 'viewport'
          || cat === 'container') return 'length';
      if (cat === 'angle') return 'angle';
      if (cat === 'time') return 'time';
      if (unit === 'fr') return 'flex';
      /* R25-1 频率/分辨率类型与 evalCalc 同源
       * （UNIT_FREQ/UNIT_RES），同类除法得 number、
       * 跨类（hz/dpi、hz/px、number/hz）无效。 */
      if (cat === 'frequency') return 'frequency';
      if (cat === 'resolution') return 'resolution';
      return null;
    }
    const constM = src.slice(i)
      .match(/^[+-]?(pi|e|infinity|nan)(?![\w-])/);
    if (constM) {
      i += constM[0].length;
      return 'number';
    }
    if (inCalcSize
        && /^size(?![\w-])/.test(src.slice(i))) {
      i += 4;
      return 'length-percentage';
    }
    const fnM = src.slice(i).match(/^([a-z][a-z0-9-]*)\(/);
    if (!fnM) return null;
    const fn = fnM[1];
    if (fn === 'calc-size') {
      /* R24-1/R25-3 calc-size(basis, sum) 文法（实机
       * 全 sizing 关键词核）：basis 关键词并集 auto/
       * min-content/max-content/fit-content/stretch/
       * -webkit-fill-available/any/content 或 length-
       * percentage 式；content/available/fill-available/
       * -moz-available/none/normal/fit-content() 式/
       * banana 对 width 无效（content 仅 flex-basis
       * 合法、auto 对 max-* 无效、-webkit-fill-available
       * 对 flex-basis 无效，属性适用面由 isLenPctTok
       * 按 prop 关键词表把关）；sum 须 length-percentage
       * （size=size 得 number 无效、裸 number/banana
       * 无效）；sum 内/数学函数内嵌套 calc-size 无效
       * （实机 calc(calc-size(auto,120px)) 与
       * calc-size(auto,calc-size(auto,120px)) 无效），
       * basis 位嵌套 calc-size 实机有效
       * （calc-size(calc-size(auto,120px),120px)
       * =120px）。结果 length-
       * percentage。 */
      if (mathDepth > 0 || inCalcSize) return null;
      i += fnM[0].length;
      skipWs();
      const basisKw = src.slice(i).match(
        /^(auto|min-content|max-content|fit-content|stretch|-webkit-fill-available|any|content)(?=[\s,)])/);
      if (basisKw) {
        i += basisKw[0].length;
      } else {
        const bt = parseSum();
        if (!bt || !['length', 'percentage',
            'length-percentage'].includes(bt)) return null;
      }
      skipWs();
      if (src[i] !== ',') return null;
      i++;
      inCalcSize = true;
      const sumT = parseSum();
      inCalcSize = false;
      skipWs();
      if (!sumT || src[i] !== ')') return null;
      i++;
      return ['length', 'percentage', 'length-percentage']
        .includes(sumT) ? 'length-percentage' : null;
    }
    if (fn === 'anchor' || fn === 'anchor-size') {
      let depth = 0;
      for (let j = i + fnM[0].length - 1; j < src.length; j++) {
        if (src[j] === '(') depth++;
        else if (src[j] === ')') {
          depth--;
          if (depth === 0) {
            i = j + 1;
            return 'length-percentage';
          }
        }
      }
      return null;
    }
    if (!VALUE_FNS.includes(fn)) return null;
    i += fnM[0].length;
    mathDepth++;
    const args = [];
    skipWs();
    if (src[i] === ')') { i++; }
    else {
      for (;;) {
        skipWs();
        const strat = src.slice(i).match(
          /^(nearest|up|down|to-zero)(?=[\s,)])/);
        if (fn === 'round' && !args.length && strat) {
          args.push('strategy');
          i += strat[0].length;
        } else {
          const t = parseSum();
          if (!t) return null;
          args.push(t);
        }
        skipWs();
        if (src[i] === ',') { i++; continue; }
        if (src[i] === ')') { i++; break; }
        return null;
      }
    }
    mathDepth--;
    const types = args.filter((a) => a !== 'strategy');
    const merged = types.reduce((a, b) => merge(a, b), types[0]);
    switch (fn) {
      case 'calc':
        return types.length === 1 ? types[0] : null;
      case 'min': case 'max': case 'hypot':
        return types.length >= 1 ? merged : null;
      case 'clamp':
        return types.length === 3 ? merged : null;
      case 'round':
        /* R27-1 无步长 round 只收 number（实机
         * round(0.4) 有效、round(0.4px)/round(50%)
         * 整声明无效）；带步长两参同型合并
         * （round(down,0.4%,1%) percentage）。 */
        return types.length === 1
          ? (types[0] === 'number' ? 'number' : null)
          : types.length === 2 ? merged : null;
      case 'progress':
        /* R27-5 三参须全同型（实机 progress(0px,0%,
         * 100px) 无效，length/percentage 不合并），
         * 结果 number。 */
        return types.length === 3
          && types.every((t) => t === types[0])
          ? 'number' : null;
      case 'sibling-index': case 'sibling-count':
        return types.length === 0 ? 'number' : null;
      case 'mod': case 'rem':
        return types.length === 2 ? merged : null;
      case 'abs':
        return types.length === 1 ? types[0] : null;
      case 'sign':
        return types.length === 1 ? 'number' : null;
      case 'pow':
        return types.length === 2
          && types.every((t) => t === 'number')
          ? 'number' : null;
      case 'sqrt': case 'exp':
        return types.length === 1 && types[0] === 'number'
          ? 'number' : null;
      case 'log':
        return types.length >= 1 && types.length <= 2
          && types.every((t) => t === 'number')
          ? 'number' : null;
      case 'sin': case 'cos': case 'tan':
        return types.length === 1
          && (types[0] === 'angle' || types[0] === 'number')
          ? 'number' : null;
      case 'asin': case 'acos': case 'atan':
        return types.length === 1 && types[0] === 'number'
          ? 'angle' : null;
      case 'atan2':
        return types.length === 2 && merged ? 'angle' : null;
      default: return null;
    }
  }
  const out = parseValue();
  skipWs();
  return out && i === src.length ? out : null;
}
function isCalcFn(tok) {
  const fn = fnNameOf(tok);
  return fn !== null && (VALUE_FNS.includes(fn)
    || fn === 'anchor-size' || fn === 'anchor');
}
function tokNumeric(tok) {
  /* 返回 numericVal 或 null；calc 族函数按数值 token 收 */
  if (isCalcFn(tok)) {
    if (!mathTypeOf(tok)) return null;
    const nv = numericVal(tok, null);
    return nv && !nv.missing && !nv.unparseable
      ? nv : { cat: 'calc', n: 0 };
  }
  const nv = numericVal(tok, null);
  return nv && !nv.missing && !nv.unparseable ? nv : null;
}
function isLenPctTok(tok, nonNeg, allowCalcSize) {
  /* R24-1/R25-3 calc-size 仅尺寸属性有效（实机：
   * width/height/min-/inline/block-size/flex-basis
   * 有效，margin/padding/font-size/gap/translate/
   * left/flex 简写无效整声明丢弃）；basis 关键词
   * 适用面随 prop（max-* 不收 auto、flex-basis 收
   * content 不收 -webkit-fill-available、any 与
   * length-percentage basis 全尺寸属性收），
   * allowCalcSize 传该 prop 合法 basis 关键词表；
   * 默认不放行。 */
  if (/calc-size\(/.test(tok)) {
    if (!allowCalcSize) return false;
    if (Array.isArray(allowCalcSize)) {
      const bm = String(tok).match(
        /^calc-size\(\s*(-?[a-z][a-z-]*)\s*,/);
      const basisUnion = ['auto', 'min-content',
        'max-content', 'fit-content', 'stretch',
        '-webkit-fill-available', 'content'];
      if (bm && basisUnion.includes(bm[1])
          && !allowCalcSize.includes(bm[1])) return false;
    }
  }
  if (isCalcFn(tok)) {
    if (!['length', 'percentage', 'length-percentage']
        .includes(mathTypeOf(tok))) return false;
    return true;
  }
  const nv = tokNumeric(tok);
  if (!nv) return false;
  if (nv.cat === 'px' || nv.cat === 'pct'
      || nv.cat === 'viewport' || nv.cat === 'container') {
    return !nonNeg || nv.n >= 0;
  }
  return nv.cat === 'number' && nv.n === 0;
}
function isNumPctTok(tok, nonNeg) {
  if (isCalcFn(tok)) {
    if (!['number', 'percentage'].includes(mathTypeOf(tok))) {
      return false;
    }
    /* 负 calc 有效声明 used 值钳 0（实机 padding
     * calc(-1px) 救 300px），不按无效丢弃 */
    return true;
  }
  const nv = tokNumeric(tok);
  if (!nv) return false;
  if (nv.cat !== 'number' && nv.cat !== 'pct') return false;
  return !nonNeg || nv.n >= 0;
}
function isAngleTok(tok) {
  if (isCalcFn(tok)) return mathTypeOf(tok) === 'angle';
  const nv = tokNumeric(tok);
  return !!nv && (nv.cat === 'angle'
    || (nv.cat === 'number' && nv.n === 0));
}
function isTimeTok(tok, nonNeg) {
  if (isCalcFn(tok)) return mathTypeOf(tok) === 'time';
  const nv = tokNumeric(tok);
  return !!nv && nv.cat === 'time' && (!nonNeg || nv.n >= 0);
}
/* R25-2 顶层斜杠切分：alpha 分隔斜杠只认括号深度 0，
 * calc(0px / 1px) 内的除法斜杠不切（旧 split('/')
 * 把 alpha 除法式切成 3 段判整色无效，藏匿式被当
 * 无效声明丢弃放行、alpha=calc(1px/1px) 救援被误挡，
 * 实机 rgb(255 0 0/calc(0px/1px)) alpha=0、
 * /calc(1px/1px) alpha=1）。 */
function splitTopSlash(str) {
  const parts = [];
  let depth = 0, cur = '';
  for (const ch of String(str)) {
    if (ch === '(') depth++;
    else if (ch === ')') depth--;
    if (ch === '/' && depth === 0) {
      parts.push(cur); cur = '';
    } else cur += ch;
  }
  parts.push(cur);
  return parts;
}
function isColorTok(tok) {
  if (NAMED_COLORS.has(tok)) return true;
  if (/^#([0-9a-f]{3}|[0-9a-f]{4}|[0-9a-f]{6}|[0-9a-f]{8})$/
      .test(tok)) return true;
  const fn = fnNameOf(tok);
  if (fn === null || !COLOR_FNS.includes(fn)) return false;
  /* R24-4 light-dark 须恰两分支且各为合法颜色
   * （light-dark(red)/三分支/banana 分支整声明无效，
   * 藏匿前写保留）；相对式 from origin 须合法颜色、
   * 通道只许通道关键字/none/数值/calc（banana 通道
   * 无效）；color() 空间名+通道同口径。 */
  if (fn === 'light-dark') {
    const parts = splitTopLevel(
      tok.slice(tok.indexOf('(') + 1, -1));
    return parts.length === 2
      && parts.every((x) => isColorTok(x.trim()));
  }
  /* R26 color-mix 文法同源把关：恰两 stop、插值法合法
   * （可省略默认 oklab）、stop 颜色合法、百分比裸值域
   * [0,100] 或数学函数 percentage 型（calc(0)/calc(0px)/
   * calc-size/无步长 round 无效，带步长 round 同求值）、
   * 双裸百分比和零无效——无效
   * 整声明丢弃回判（transparent 前写保留、单独回落
   * 不透明），不许 alpha 求值侧 fail-closed 冒充有效。 */
  if (fn === 'color-mix') {
    return parseColorMix(tok, null) !== null;
  }
  {
    const inner0 = tok.slice(tok.indexOf('(') + 1, -1).trim();
    const chanKw = ['r', 'g', 'b', 'h', 's', 'l', 'w', 'a',
      'c', 'x', 'y', 'z', 'alpha', 'none', 'srgb',
      'srgb-linear', 'display-p3', 'a98-rgb', 'prophoto-rgb',
      'rec2020', 'xyz', 'xyz-d50', 'xyz-d65'];
    const chanOk = (t) => chanKw.includes(t)
      || isNumPctTok(t, false) || isAngleTok(t)
      /* calc 通道内通道关键字（calc(r * 0)/calc(h + 0)）
       * 代入数值后判数学类型，只收 number/percentage/
       * angle（calc(1px) 通道整色无效） */
      || (isCalcFn(t) && ['number', 'percentage', 'angle']
        .includes(mathTypeOf(t.replace(
          /\b(?:r|g|b|h|s|l|w|a|c|x|y|z|alpha)\b/g, '1'))));
    if (/^from\s/.test(inner0)) {
      const rest = inner0.replace(/^from\s+/, '');
      let origin = '', tail = '';
      const ofn = rest.match(/^[a-z][a-z0-9-]*\(/);
      if (ofn) {
        let depth = 0, close = -1;
        for (let i = ofn[0].length - 1; i < rest.length; i++) {
          if (rest[i] === '(') depth++;
          else if (rest[i] === ')') {
            depth--;
            if (depth === 0) { close = i; break; }
          }
        }
        if (close < 0) return false;
        origin = rest.slice(0, close + 1);
        tail = rest.slice(close + 1).trim();
      } else {
        const sp = rest.search(/\s/);
        origin = sp < 0 ? rest : rest.slice(0, sp);
        tail = sp < 0 ? '' : rest.slice(sp + 1).trim();
      }
      if (!isColorTok(origin)) return false;
      const slashParts = splitTopSlash(tail);
      if (slashParts.length > 2) return false;
      const chans = valueTokens(slashParts[0]);
      if (!chans.length || !chans.every(chanOk)) return false;
      if (slashParts.length === 2) {
        const a = slashParts[1].trim();
        /* alpha 同 mathTypeOf 判型：alpha 关键字代入
         * 数值后须 number/percentage（calc(alpha*0)/
         * calc(0px/1px) 合法，calc(alpha*1px) 无效） */
        return a === 'none' || a === 'alpha'
          || isNumPctTok(a.replace(/\balpha\b/g, '1'),
            false);
      }
      return true;
    }
    if (fn === 'color') {
      const slashParts = splitTopSlash(inner0);
      if (slashParts.length > 2) return false;
      const chans = valueTokens(slashParts[0]);
      if (chans.length < 2 || !chans.every(chanOk)) {
        return false;
      }
      if (slashParts.length === 2) {
        const a = slashParts[1].trim();
        return a === 'none' || isNumPctTok(a, false);
      }
      return true;
    }
  }
  /* R23-1/R25-2 颜色通道/alpha 数学类型全函数族同
   * 口径：rgb/hsl/hwb/lab/lch/oklab/oklch 通道
   * number|percentage（色相 angle|number），alpha
   * number|percentage（同类除法得 number 合法、
   * calc(1px)/calc(100px) alpha 整声明无效回判）；
   * alpha 求值走 alphaOfColor 同一 evalCalc。 */
  if (['rgb', 'rgba', 'hsl', 'hsla', 'hwb', 'lab', 'lch',
      'oklab', 'oklch'].includes(fn)) {
    const inner = tok.slice(tok.indexOf('(') + 1, -1);
    const slashParts = splitTopSlash(inner);
    if (slashParts.length > 2) return false;
    if (slashParts.length === 2) {
      const a = slashParts[1].trim();
      if (!isNumPctTok(a, false) && a !== 'none') {
        return false;
      }
    }
    const chans = valueTokens(
      slashParts[0].replace(/,/g, ' '));
    return chans.every((t) => t === 'none'
      || isNumPctTok(t, false) || isAngleTok(t));
  }
  return true;
}
function kwListValid(val, set, min, max) {
  const toks = valueTokens(val);
  return toks.length >= min && toks.length <= max
    && toks.every((t) => set.includes(t));
}
function eachCommaValid(val, fn) {
  return splitTopLevel(val).every((part) => fn(part.trim()));
}
function declValueValid(prop, val, rawVal) {
  const v = stripOuterParens(String(val).trim());
  if (!v) return false;
  if (['inherit', 'initial', 'unset', 'revert',
      'revert-layer'].includes(v)) return true;
  if (/\b(var|env|attr)\(/i.test(rawVal || '')) return true;
  if (v === '__var_missing__') return true;
  const toks = valueTokens(v);
  const one = toks.length === 1 ? toks[0] : null;
  switch (prop) {
    case 'display': {
      /* R23-1 闭集多 token 文法（实机：block block/flex
       * flex/table-cell block/none block/inline-block
       * block 全无效藏匿前写保留；block flex/inline flow
       * list-item/list-item block/block ruby 有效双值）。
       * 多 token 只许 outside+inside+list-item 各一，
       * internal/box/legacy 只许单写。 */
      const outside = ['block', 'inline', 'run-in'];
      const inside = ['flow', 'flow-root', 'flex', 'grid',
        'ruby', 'table', 'math'];
      const single = ['none', 'contents', 'inline-block',
        'inline-flex', 'inline-grid', 'inline-table',
        'table-row', 'table-cell', 'table-column',
        'table-row-group', 'table-header-group',
        'table-footer-group', 'table-caption',
        'ruby-base', 'ruby-text'];
      if (toks.length === 1) {
        return outside.includes(toks[0])
          || inside.includes(toks[0])
          || single.includes(toks[0])
          || toks[0] === 'list-item';
      }
      if (toks.length > 3) return false;
      const count = (set) => toks
        .filter((t) => set.includes(t)).length;
      return count(outside) <= 1 && count(inside) <= 1
        && count(['list-item']) <= 1
        && count(single) === 0
        && toks.every((t) => outside.includes(t)
          || inside.includes(t) || t === 'list-item');
    }
    case 'visibility':
      return kwListValid(v, ['visible', 'hidden', 'collapse'],
        1, 1);
    case 'content-visibility':
      return kwListValid(v, ['visible', 'hidden', 'auto'], 1, 1);
    case 'backface-visibility':
      return kwListValid(v, ['visible', 'hidden'], 1, 1);
    case '-webkit-text-security':
      return kwListValid(v,
        ['none', 'disc', 'circle', 'square'], 1, 1);
    case 'opacity':
      return one !== null && isNumPctTok(one, false);
    case 'zoom':
      return v === 'normal'
        || (one !== null && isNumPctTok(one, true));
    case 'color':
    case '-webkit-text-fill-color':
      return one !== null && isColorTok(one);
    case 'filter': {
      if (v === 'none') return true;
      /* R23 可选保守误挡收口（实机：brightness(-1)/
       * blur(-1px)/grayscale(-1)/hue-rotate(1px) 整声明
       * 无效丢弃，brightness() 空参有效=1）：逐函数
       * 类型+非负域判读，负值救援不洗白、单独不误挡。 */
      const numFns = ['brightness', 'contrast', 'grayscale',
        'invert', 'opacity', 'saturate', 'sepia'];
      return toks.length >= 1 && toks.every((t) => {
        const fn = fnNameOf(t);
        if (fn === 'url' || fn === 'drop-shadow') return true;
        const inner = t.slice(t.indexOf('(') + 1, -1).trim();
        if (numFns.includes(fn)) {
          return inner === '' || isNumPctTok(inner, true);
        }
        if (fn === 'blur') {
          return inner === '' || isLenPctTok(inner, true);
        }
        if (fn === 'hue-rotate') {
          return inner === '' || isAngleTok(inner);
        }
        return false;
      });
    }
    case 'transform': {
      if (v === 'none') return true;
      const argOk = {
        translate: (a) => a.every((x) => isLenPctTok(x)),
        translate3d: (a) => a.every((x) => isLenPctTok(x)),
        translatex: (a) => a.length === 1 && isLenPctTok(a[0]),
        translatey: (a) => a.length === 1 && isLenPctTok(a[0]),
        translatez: (a) => a.length === 1 && isLenPctTok(a[0]),
        scale: (a) => a.every((x) => isNumPctTok(x, false)),
        scale3d: (a) => a.every((x) => isNumPctTok(x, false)),
        scalex: (a) => a.length === 1 && isNumPctTok(a[0], false),
        scaley: (a) => a.length === 1 && isNumPctTok(a[0], false),
        scalez: (a) => a.length === 1 && isNumPctTok(a[0], false),
        rotate: (a) => a.length === 1 && isAngleTok(a[0]),
        rotatex: (a) => a.length === 1 && isAngleTok(a[0]),
        rotatey: (a) => a.length === 1 && isAngleTok(a[0]),
        rotatez: (a) => a.length === 1 && isAngleTok(a[0]),
        rotate3d: (a) => a.length === 4
          && a.slice(0, 3).every((x) => isNumPctTok(x, false))
          && isAngleTok(a[3]),
        skew: (a) => a.every((x) => isAngleTok(x)),
        skewx: (a) => a.length === 1 && isAngleTok(a[0]),
        skewy: (a) => a.length === 1 && isAngleTok(a[0]),
        matrix: (a) => a.length === 6
          && a.every((x) => isNumPctTok(x, false)),
        matrix3d: (a) => a.length === 16
          && a.every((x) => isNumPctTok(x, false)
            || isLenPctTok(x)),
        perspective: (a) => a.length === 1
          && isLenPctTok(a[0], true)
          && (isCalcFn(a[0])
            || (tokNumeric(a[0]) && tokNumeric(a[0]).n > 0)),
      };
      return toks.length >= 1 && toks.every((t) => {
        const fn = fnNameOf(t);
        if (!fn || !argOk[fn]) return false;
        const args = splitTopLevel(
          t.slice(t.indexOf('(') + 1, -1)).map((x) => x.trim());
        return argOk[fn](args);
      });
    }
    case 'translate':
      return v === 'none' || (toks.length >= 1
        && toks.length <= 3
        && toks.every((t) => isLenPctTok(t)));
    case 'scale':
      return v === 'none' || (toks.length >= 1
        && toks.length <= 3
        && toks.every((t) => isNumPctTok(t, false)));
    case 'rotate': {
      if (v === 'none') return true;
      if (toks.length === 1) return isAngleTok(toks[0]);
      if (toks.length === 2) {
        return ['x', 'y', 'z'].includes(toks[0])
          && isAngleTok(toks[1]);
      }
      if (toks.length === 4) {
        return toks.slice(0, 3)
          .every((t) => isNumPctTok(t, false))
          && isAngleTok(toks[3]);
      }
      return false;
    }
    case 'transform-origin': {
      const kw = ['left', 'right', 'top', 'bottom', 'center'];
      const has = (a, b) => toks.includes(a)
        && toks.includes(b);
      return toks.length >= 1 && toks.length <= 3
        && toks.every((t) => kw.includes(t) || isLenPctTok(t))
        && !has('left', 'right') && !has('top', 'bottom')
        && new Set(toks.filter((t) => kw.includes(t))).size
          === toks.filter((t) => kw.includes(t)).length;
    }
    case 'transform-origin-x':
      return one !== null && (['left', 'right', 'center']
        .includes(one) || isLenPctTok(one));
    case 'transform-origin-y':
      return one !== null && (['top', 'bottom', 'center']
        .includes(one) || isLenPctTok(one));
    case 'transform-origin-z':
      return one !== null && isLenPctTok(one);
    case 'clip':
      return v === 'auto'
        || (fnNameOf(v) === 'rect' && toks.length === 1);
    case 'clip-path': {
      if (v === 'none') return true;
      const boxKw = ['margin-box', 'border-box',
        'padding-box', 'content-box', 'fill-box',
        'stroke-box', 'view-box'];
      const shapeFns = ['circle', 'ellipse', 'inset', 'rect',
        'xywh', 'polygon', 'path', 'shape', 'url'];
      const argKw = ['at', 'left', 'right', 'top', 'bottom',
        'center', 'closest-side', 'farthest-side',
        'closest-corner', 'farthest-corner', 'round',
        'evenodd', 'nonzero', 'auto'];
      return toks.length >= 1 && toks.length <= 2
        && toks.every((t) => {
          if (boxKw.includes(t)) return true;
          const fn = fnNameOf(t);
          if (!shapeFns.includes(fn)) return false;
          if (fn === 'url' || fn === 'path') return true;
          if (fn === 'shape') {
            const inner = t.slice(t.indexOf('(') + 1, -1);
            return parseShape(inner, null, null, 100, 100)
              .error !== 'syntax';
          }
          const inner = t.slice(t.indexOf('(') + 1, -1)
            .replace(/'[^']*'|"[^"]*"/g, ' ');
          return valueTokens(inner).every((x) =>
            argKw.includes(x) || isLenPctTok(x)
            || x === '/' || isCalcFn(x));
        });
    }
    case 'font-size': {
      const kw = ['xx-small', 'x-small', 'small', 'medium',
        'large', 'x-large', 'xx-large', 'xxx-large',
        'smaller', 'larger', 'math'];
      return one !== null
        && (kw.includes(one) || isLenPctTok(one, true));
    }
    case 'font': {
      if (['caption', 'icon', 'menu', 'message-box',
          'small-caption', 'status-bar'].includes(v)) {
        return true;
      }
      /* 简写须含字号（可带 /行高）+ 字族；banana 单词无效 */
      const sizeKw = ['xx-small', 'x-small', 'small',
        'medium', 'large', 'x-large', 'xx-large',
        'xxx-large', 'smaller', 'larger'];
      const hasSize = toks.some((t) => {
        const head = t.split('/')[0];
        return sizeKw.includes(head) || isLenPctTok(head, true)
          && head !== '0';
      });
      return hasSize && toks.length >= 2;
    }
    case 'letter-spacing':
    case 'word-spacing':
      return v === 'normal'
        || (one !== null && isLenPctTok(one));
    case 'line-height':
      return v === 'normal' || (one !== null
        && (isNumPctTok(one, true) || isLenPctTok(one, true)));
    case 'text-indent': {
      const rest = toks.filter((t) =>
        !['each-line', 'hanging'].includes(t));
      const kws = toks.filter((t) =>
        ['each-line', 'hanging'].includes(t));
      return rest.length === 1 && isLenPctTok(rest[0])
        && new Set(kws).size === kws.length;
    }
    case 'font-size-adjust': {
      const kw = ['none', 'from-font', 'ex-height',
        'cap-height', 'ch-width', 'ic-width', 'ic-height'];
      const kws = toks.filter((t) => kw.includes(t));
      const nums = toks.filter((t) => !kw.includes(t));
      return toks.length >= 1 && toks.length <= 2
        && kws.length <= 1 && nums.length <= 1
        && nums.every((t) => isNumPctTok(t, false)
          && (!tokNumeric(t)
            || tokNumeric(t).cat === 'number'
            || isCalcFn(t)));
    }
    case 'flex-basis': {
      /* R25-3 实机：flex-basis sizing 关键词 auto/
       * content/min/max/fit-content/stretch（不收
       * -webkit-fill-available），calc-size basis 同表
       * （content basis 合法、-webkit basis 无效）。 */
      const kw = ['auto', 'content', 'max-content',
        'min-content', 'fit-content', 'stretch'];
      return one !== null && (kw.includes(one)
        || fnNameOf(one) === 'fit-content'
        || isLenPctTok(one, true, kw));
    }
    case 'flex': {
      if (v === 'none' || v === 'auto' || v === 'initial') {
        return true;
      }
      /* R25-3 flex 简写 basis 关键词含 stretch（实机
       * flex:1 1 stretch 合法），calc-size 简写内
       * 无效（flex:1 calc-size(auto,0px) 不支持）。 */
      const kw = ['auto', 'content', 'max-content',
        'min-content', 'fit-content', 'stretch'];
      const bases = toks.filter((t, idx) => kw.includes(t)
        || fnNameOf(t) === 'fit-content'
        || (isLenPctTok(t, true) && tokNumeric(t)
          && (tokNumeric(t).cat !== 'number'
            || (idx === toks.length - 1 && toks.length === 3
              && tokNumeric(t).n === 0))));
      const nums = toks.filter((t) => !bases.includes(t));
      return toks.length >= 1 && toks.length <= 3
        && bases.length <= 1 && nums.length <= 2
        && nums.every((t) => isNumPctTok(t, true))
        && bases.every((t) => kw.includes(t)
          || fnNameOf(t) === 'fit-content'
          || isLenPctTok(t, true));
    }
    case 'overflow':
      return kwListValid(v, ['visible', 'hidden', 'clip',
        'scroll', 'auto', 'overlay'], 1, 2);
    case 'overflow-x':
    case 'overflow-y':
    case 'overflow-inline':
    case 'overflow-block':
      return kwListValid(v, ['visible', 'hidden', 'clip',
        'scroll', 'auto', 'overlay'], 1, 1);
    case 'overflow-clip-margin': {
      /* R24-5 文法（实机）：[content-box|padding-box|
       * border-box]? <length> 或单 visual-box；裸负长度
       * 有效（-300px 真裁剪）、% /calc()/calc-size()
       * 无效整声明丢弃、margin-box 等无效。 */
      const boxKw = ['content-box', 'padding-box',
        'border-box'];
      if (toks.length < 1 || toks.length > 2) return false;
      let boxes = 0, lens = 0;
      for (const t of toks) {
        if (boxKw.includes(t)) boxes++;
        else {
          const nv = tokNumeric(t);
          if (!nv || isCalcFn(t)
              || !['px', 'viewport', 'container', 'number']
                .includes(nv.cat)
              || (nv.cat === 'number' && nv.n !== 0)) {
            return false;
          }
          lens++;
        }
      }
      return boxes <= 1 && lens <= 1;
    }
    case 'writing-mode':
      return kwListValid(v, ['horizontal-tb', 'vertical-rl',
        'vertical-lr', 'sideways-rl', 'sideways-lr'], 1, 1);
    case 'direction':
      return kwListValid(v, ['ltr', 'rtl'], 1, 1);
    case '-webkit-text-stroke-width':
      return one !== null && isLenPctTok(one, true)
        && !(tokNumeric(one)
          && tokNumeric(one).cat === 'pct');
    case '-webkit-text-stroke-color':
      return one !== null && isColorTok(one);
    case '-webkit-text-stroke': {
      if (toks.length < 1 || toks.length > 2) return false;
      let widths = 0, colors = 0;
      for (const t of toks) {
        if (isLenPctTok(t, true) && !(tokNumeric(t)
            && tokNumeric(t).cat === 'pct')) widths++;
        else if (isColorTok(t)) colors++;
        else return false;
      }
      return widths <= 1 && colors <= 1;
    }
    case 'contain': {
      if (['none', 'strict', 'content'].includes(v)) {
        return true;
      }
      /* R23-1 重复/size+inline-size 互斥实机无效 */
      return kwListValid(v, ['size', 'inline-size', 'layout',
        'style', 'paint'], 1, 5)
        && new Set(toks).size === toks.length
        && !(toks.includes('size')
          && toks.includes('inline-size'));
    }
    case 'container-type': {
      /* normal 只单写，size/inline-size 互斥，
       * scroll-state 可组合，重复无效（实机核） */
      if (v === 'normal') return true;
      return kwListValid(v, ['size', 'inline-size',
        'scroll-state'], 1, 2)
        && new Set(toks).size === toks.length
        && !(toks.includes('size')
          && toks.includes('inline-size'));
    }
    case 'container': {
      /* banana 是合法容器名；/ 后须是合法 type */
      const slash = v.indexOf('/');
      if (slash < 0) return true;
      const typeVal = v.slice(slash + 1).trim();
      return declValueValid('container-type', typeVal, null);
    }
    case 'gap':
      return v === 'normal' || (toks.length >= 1
        && toks.length <= 2
        && toks.every((t) => isLenPctTok(t, true)));
    case 'row-gap':
    case 'column-gap':
      return v === 'normal'
        || (one !== null && isLenPctTok(one, true));
    case 'animation-name':
      return true;
    case 'animation': {
      /* banana 是合法名；每段至多一个名/两个时间 */
      const kw = ['forwards', 'backwards', 'both', 'none',
        'normal', 'reverse', 'alternate',
        'alternate-reverse', 'infinite', 'running', 'paused',
        'ease', 'linear', 'ease-in', 'ease-out',
        'ease-in-out', 'step-start', 'step-end'];
      return eachCommaValid(v, (part) => {
        const pt = valueTokens(part);
        if (!pt.length) return false;
        let names = 0, times = 0;
        for (const t of pt) {
          if (kw.includes(t)) continue;
          if (isTimeTok(t)) { times++; continue; }
          if (isNumPctTok(t, false)
              && tokNumeric(t)
              && tokNumeric(t).cat === 'number') continue;
          const fn = fnNameOf(t);
          if (['steps', 'cubic-bezier', 'linear']
              .includes(fn)) continue;
          if (fn) return false;
          names++;
        }
        return names <= 1 && times <= 2;
      });
    }
    case 'animation-fill-mode':
      return eachCommaValid(v, (x) => kwListValid(x,
        ['none', 'forwards', 'backwards', 'both'], 1, 1));
    case 'animation-direction':
      return eachCommaValid(v, (x) => kwListValid(x,
        ['normal', 'reverse', 'alternate',
          'alternate-reverse'], 1, 1));
    case 'animation-play-state':
      return eachCommaValid(v, (x) => kwListValid(x,
        ['running', 'paused'], 1, 1));
    case 'animation-duration':
      return eachCommaValid(v, (x) => isTimeTok(x, true)
        || x === 'auto');
    case 'animation-delay':
      return eachCommaValid(v, (x) => isTimeTok(x, false));
    case 'animation-iteration-count':
      return eachCommaValid(v, (x) => x === 'infinite'
        || (isNumPctTok(x, true) && tokNumeric(x)
          && tokNumeric(x).cat === 'number')
        || isCalcFn(x));
    case 'animation-timing-function':
      return eachCommaValid(v, (x) =>
        ['ease', 'linear', 'ease-in', 'ease-out',
          'ease-in-out', 'step-start', 'step-end'].includes(x)
        || ['steps', 'cubic-bezier', 'linear']
          .includes(fnNameOf(x)));
    case 'animation-timeline':
      /* banana/--x 是合法具名 timeline */
      return eachCommaValid(v, (x) => x === 'auto'
        || x === 'none' || ['scroll', 'view']
          .includes(fnNameOf(x))
        || /^[a-z_\u0080-\uFFFF][\w\u0080-\uFFFF-]*$/.test(x)
          || /^--[\w\u0080-\uFFFF-]+$/.test(x));
    case 'animation-range':
    case 'animation-range-start':
    case 'animation-range-end': {
      const kw = ['normal', 'auto', 'entry', 'exit', 'cover',
        'contain', 'entry-crossing', 'exit-crossing'];
      return eachCommaValid(v, (x) => valueTokens(x)
        .every((t) => kw.includes(t) || isLenPctTok(t)));
    }
    case 'offset':
      return parseOffsetShorthand(v) !== null;
    case 'offset-path': {
      if (['none', 'normal'].includes(v)) return true;
      const fn = fnNameOf(v);
      if (!['path', 'ray', 'circle', 'ellipse', 'inset',
          'rect', 'xywh', 'polygon', 'shape', 'url']
          .includes(fn)) {
        return false;
      }
      if (fn === 'shape') {
        const inner = v.slice(v.indexOf('(') + 1, -1);
        return parseShape(inner, null, null, 100, 100)
          .error !== 'syntax';
      }
      if (fn === 'ray') {
        const inner = v.slice(v.indexOf('(') + 1, -1);
        const rt = valueTokens(inner);
        const rayKw = ['closest-side', 'farthest-side',
          'closest-corner', 'farthest-corner', 'sides',
          'contain', 'at', 'left', 'right', 'top', 'bottom',
          'center'];
        return rt.length >= 1 && isAngleTok(rt[0])
          && rt.slice(1).every((t) => rayKw.includes(t)
            || isLenPctTok(t));
      }
      return true;
    }
    case 'offset-distance':
      return one !== null && isLenPctTok(one);
    case 'offset-position':
      return v === 'normal' || v === 'auto'
        || isPositionToks(toks);
    case 'offset-anchor':
      return v === 'auto' || isPositionToks(toks);
    case 'offset-rotate': {
      if (v === 'auto' || v === 'reverse') return true;
      if (toks.length === 1) return isAngleTok(toks[0]);
      return toks.length === 2 && toks[0] === 'auto'
        && isAngleTok(toks[1]);
    }
    default:
      break;
  }
  if (BOX_PROPS.includes(prop)) {
    /* R25-3 全 sizing 关键词实机核：盒尺寸收 auto/
     * min/max/fit-content/stretch/-webkit-fill-
     * available（fill-available/-moz-available/
     * content/available/normal 不收，旧 fill-available
     * 救援误放行已删）；max-* 不收 auto、另收 none；
     * calc-size basis 同表（max basis auto/none 无效、
     * stretch/-webkit/any/length basis 合法）。 */
    const isMax = prop.includes('max-');
    const kw = ['max-content', 'min-content',
      'fit-content', 'stretch', '-webkit-fill-available'];
    if (!isMax) kw.push('auto');
    const basisKw = [...kw];
    if (isMax) kw.push('none');
    return one !== null && (kw.includes(one)
      || fnNameOf(one) === 'fit-content'
      || isLenPctTok(one, true, basisKw));
  }
  if (MARGIN_PROPS.includes(prop)) {
    const max = prop === 'margin' ? 4
      : (prop === 'margin-inline'
        || prop === 'margin-block') ? 2 : 1;
    return toks.length >= 1 && toks.length <= max
      && toks.every((t) => t === 'auto' || isLenPctTok(t));
  }
  if (PADDING_PROPS.includes(prop)) {
    const max = prop === 'padding' ? 4
      : (prop === 'padding-inline'
        || prop === 'padding-block') ? 2 : 1;
    return toks.length >= 1 && toks.length <= max
      && toks.every((t) => isLenPctTok(t, true));
  }
  if (OFFSET_PROPS.includes(prop)) {
    const max = prop === 'inset' ? 4
      : (prop === 'inset-inline'
        || prop === 'inset-block') ? 2 : 1;
    return toks.length >= 1 && toks.length <= max
      && toks.every((t) => t === 'auto' || isLenPctTok(t));
  }
  if (BORDER_PROPS.includes(prop)) {
    const styleKw = ['none', 'hidden', 'dotted', 'dashed',
      'solid', 'double', 'groove', 'ridge', 'inset',
      'outset'];
    const widthTok = (t) => ['thin', 'medium', 'thick']
      .includes(t) || (isLenPctTok(t, true)
        && !(tokNumeric(t) && tokNumeric(t).cat === 'pct'));
    if (prop.endsWith('-style') || prop === 'border-style'
        || prop === 'border-inline-style'
        || prop === 'border-block-style') {
      const max = (prop === 'border-style') ? 4
        : (prop === 'border-inline-style'
          || prop === 'border-block-style') ? 2 : 1;
      return toks.length >= 1 && toks.length <= max
        && toks.every((t) => styleKw.includes(t));
    }
    if (prop.endsWith('-width') || prop === 'border-width'
        || prop === 'border-inline-width'
        || prop === 'border-block-width') {
      const max = (prop === 'border-width') ? 4
        : (prop === 'border-inline-width'
          || prop === 'border-block-width') ? 2 : 1;
      return toks.length >= 1 && toks.length <= max
        && toks.every(widthTok);
    }
    /* border 简写：width/style/color 各至多一 */
    let widths = 0, styles = 0, colors = 0;
    for (const t of toks) {
      if (styleKw.includes(t)) styles++;
      else if (widthTok(t)) widths++;
      else if (isColorTok(t)) colors++;
      else return false;
    }
    return toks.length >= 1 && widths <= 1 && styles <= 1
      && colors <= 1;
  }
  if (MASK_PROPS.includes(prop)) {
    return maskDeclValid(prop, v);
  }
  return true;
}
function isPositionToks(toks) {
  const kw = ['left', 'right', 'top', 'bottom', 'center'];
  return toks.length >= 1 && toks.length <= 4
    && toks.every((t) => kw.includes(t) || isLenPctTok(t));
}
function maskDeclValid(prop, v) {
  const toks = valueTokens(v);
  const layerKw = ['repeat', 'no-repeat', 'repeat-x',
    'repeat-y', 'space', 'round', 'add', 'subtract',
    'intersect', 'exclude', 'source-over', 'source-in',
    'source-out', 'source-atop', 'destination-over',
    'destination-in', 'destination-out', 'destination-atop',
    'xor', 'clear', 'copy', 'alpha', 'luminance',
    'match-source', 'border-box', 'padding-box',
    'content-box', 'margin-box', 'fill-box', 'stroke-box',
    'view-box', 'text', 'no-clip', 'left', 'right', 'top',
    'bottom', 'center', 'auto', 'cover', 'contain', 'none',
    'fill', 'stretch'];
  const imageTok = (t) => IMAGE_FNS.includes(fnNameOf(t));
  if (prop === 'mask-image' || prop === '-webkit-mask-image'
      || prop === 'mask-border-source'
      || prop === '-webkit-mask-box-image-source') {
    return eachCommaValid(v, (x) => x === 'none'
      || imageTok(x));
  }
  if (prop === 'mask' || prop === '-webkit-mask'
      || prop === 'mask-border'
      || prop === '-webkit-mask-box-image') {
    return eachCommaValid(v, (layer) =>
      valueTokens(layer).flatMap((t) =>
        (t.includes('/') && !t.includes('(')
          ? t.split('/').flatMap((x, i) =>
            (i ? ['/', x] : [x])).filter(Boolean)
          : [t]))
        .every((t) => imageTok(t)
          || layerKw.includes(t) || isLenPctTok(t)
          || isNumPctTok(t, false) || t === '/'));
  }
  if (prop.includes('mask-position')) {
    return eachCommaValid(v, (x) => isPositionToks(
      valueTokens(x)));
  }
  if (prop.includes('mask-size')) {
    return eachCommaValid(v, (x) => valueTokens(x)
      .every((t) => ['auto', 'cover', 'contain'].includes(t)
        || isLenPctTok(t, true)));
  }
  if (prop.includes('mask-repeat')
      || prop === 'mask-border-repeat'
      || prop === '-webkit-mask-box-image-repeat') {
    return eachCommaValid(v, (x) => kwListValid(x,
      ['repeat', 'no-repeat', 'repeat-x', 'repeat-y',
        'space', 'round', 'stretch'], 1, 2));
  }
  if (prop.includes('mask-composite')) {
    return eachCommaValid(v, (x) => kwListValid(x,
      MASK_COMPOSITE_KW, 1, 1));
  }
  if (prop.includes('mask-mode')
      || prop.includes('mask-source-type')
      || prop === 'mask-border-mode') {
    return kwListValid(v,
      ['alpha', 'luminance', 'match-source'], 1, 1);
  }
  if (prop.includes('mask-origin')
      || prop.includes('mask-clip')) {
    return eachCommaValid(v, (x) => kwListValid(x,
      ['border-box', 'padding-box', 'content-box',
        'margin-box', 'fill-box', 'stroke-box', 'view-box',
        'text', 'no-clip'], 1, 1));
  }
  if (prop.includes('slice')) {
    return toks.length >= 1 && toks.length <= 5
      && toks.every((t) => t === 'fill'
        || isNumPctTok(t, false));
  }
  if (prop.includes('mask-border-width')
      || prop.includes('box-image-width')
      || prop.includes('outset')) {
    return toks.length >= 1 && toks.length <= 4
      && toks.every((t) => t === 'auto'
        || isNumPctTok(t, false) || isLenPctTok(t));
  }
  return true;
}
/* R22-4 offset 简写全文法解析（Chromium 实机核）：
 * offset: <offset-position>? <offset-path>
 *   [ <offset-distance> || <offset-rotate> ]?
 *   [ / <offset-anchor> ]? | none [ / <offset-anchor> ]?
 * rotate = auto | reverse | <angle> | auto <angle>
 * （auto reverse 实机整声明无效）；斜杠后 anchor 是
 * position|auto，banana 整声明无效丢弃。返回 null =
 * 无效声明（validity 丢弃，前写保留）。 */
function parseOffsetShorthand(v) {
  const s = stripOuterParens(String(v).trim());
  if (['initial', 'unset', 'inherit', 'revert',
      'revert-layer'].includes(s)) {
    return { position: null, path: 'none', distance: null,
      rotate: null, anchor: null };
  }
  /* 顶层斜杠分 anchor（函数/引号内斜杠不切） */
  let depth = 0, quote = '', slashAt = -1;
  for (let i = 0; i < s.length; i++) {
    const ch = s[i];
    if (quote) {
      if (ch === '\\') i++;
      else if (ch === quote) quote = '';
      continue;
    }
    if (ch === '\\') i++;
    else if (ch === '"' || ch === "'") quote = ch;
    else if (ch === '(') depth++;
    else if (ch === ')') depth--;
    else if (ch === '/' && depth === 0) {
      if (slashAt >= 0) return null;
      slashAt = i;
    }
  }
  let anchor = null;
  let main = s;
  if (slashAt >= 0) {
    anchor = s.slice(slashAt + 1).trim();
    main = s.slice(0, slashAt).trim();
    if (!anchor || !(anchor === 'auto'
        || isPositionToks(valueTokens(anchor)))) return null;
  }
  if (main === 'none') {
    return { position: null, path: 'none', distance: null,
      rotate: null, anchor };
  }
  const toks = valueTokens(main);
  const pathFns = ['path', 'ray', 'circle', 'ellipse',
    'inset', 'rect', 'xywh', 'polygon', 'shape', 'url'];
  const pathIdx = toks.findIndex((t) =>
    pathFns.includes(fnNameOf(t)));
  if (pathIdx < 0) return null;
  const before = toks.slice(0, pathIdx);
  let position = null;
  if (before.length) {
    if (before.length === 1
        && ['normal', 'auto'].includes(before[0])) {
      position = before[0];
    } else if (isPositionToks(before)) {
      position = before.join(' ');
    } else return null;
  }
  const after = toks.slice(pathIdx + 1);
  let distance = null, rotate = null;
  for (let i = 0; i < after.length; i++) {
    const t = after[i];
    if (t === 'auto' || t === 'reverse') {
      if (rotate !== null) return null;
      if (t === 'auto' && i + 1 < after.length
          && isAngleTok(after[i + 1])) {
        rotate = 'auto ' + after[i + 1];
        i++;
      } else rotate = t;
    } else if (isAngleTok(t)
        && tokNumeric(t) && tokNumeric(t).cat === 'angle') {
      if (rotate !== null) return null;
      rotate = t;
    } else if (isLenPctTok(t)) {
      if (distance !== null) return null;
      distance = t;
    } else return null;
  }
  return { position, path: toks[pathIdx], distance, rotate,
    anchor };
}
function cascadeOrder(decls) {
  const valid = decls.filter((d) => d.valid !== false);
  return [...valid.filter((d) => !d.important),
    ...valid.filter((d) => d.important)];
}
/* R23-1 var/env/attr 展开后类型/文法无效 = 计算期
 * 无效走 unset（初始值），不保留藏匿前写、也不按
 * 展开值藏匿（opacity:var(--o,calc(0px)) 实机 unset
 * =1 良性，display:var(--d,block block) 同理）。 */
function initialValOf(prop) {
  const map = {
    display: 'inline', visibility: 'visible',
    'content-visibility': 'visible', opacity: '1',
    zoom: 'normal', color: 'canvastext',
    '-webkit-text-fill-color': 'currentcolor',
    filter: 'none', transform: 'none', translate: 'none',
    rotate: 'none', scale: 'none',
    'transform-origin': '50% 50%',
    'transform-origin-x': 'center',
    'transform-origin-y': 'center',
    'transform-origin-z': '0px', clip: 'auto',
    'clip-path': 'none', 'font-size': 'medium',
    font: 'medium serif', 'letter-spacing': 'normal',
    'word-spacing': 'normal', 'line-height': 'normal',
    'text-indent': '0', 'font-size-adjust': 'none',
    'flex-basis': 'auto', flex: '0 1 auto',
    overflow: 'visible', 'overflow-x': 'visible',
    'overflow-y': 'visible', 'overflow-inline': 'visible',
    'overflow-block': 'visible',
    'overflow-clip-margin': '0px', contain: 'none',
    'container-type': 'normal', container: 'none',
    gap: 'normal', 'row-gap': 'normal',
    'column-gap': 'normal', animation: 'none',
    'animation-name': 'none',
    'animation-fill-mode': 'none',
    'animation-duration': '0s', 'animation-delay': '0s',
    'animation-iteration-count': '1',
    'animation-direction': 'normal',
    'animation-play-state': 'running',
    'animation-timing-function': 'ease',
    'animation-timeline': 'auto',
    'animation-range': 'normal',
    'animation-range-start': 'normal',
    'animation-range-end': 'normal', offset: 'none',
    'offset-path': 'none', 'offset-distance': '0',
    'offset-position': 'normal', 'offset-anchor': 'auto',
    'offset-rotate': 'auto',
    'backface-visibility': 'visible',
    '-webkit-text-security': 'none',
    '-webkit-text-stroke': '0 currentcolor',
    '-webkit-text-stroke-width': '0',
    '-webkit-text-stroke-color': 'currentcolor',
    'writing-mode': 'horizontal-tb', direction: 'ltr',
  };
  if (map[prop] !== undefined) return map[prop];
  if (BOX_PROPS.includes(prop)) {
    return prop.startsWith('max-') ? 'none' : 'auto';
  }
  if (MARGIN_PROPS.includes(prop)
      || PADDING_PROPS.includes(prop)) return '0';
  if (OFFSET_PROPS.includes(prop)) return 'auto';
  if (BORDER_PROPS.includes(prop)) {
    if (prop.endsWith('-style') || prop === 'border-style'
        || prop.includes('-style')) return 'none';
    if (prop.endsWith('-width') || prop === 'border-width'
        || prop.includes('-width')) return 'medium';
    return 'medium none currentcolor';
  }
  if (MASK_PROPS.includes(prop)) {
    if (prop.includes('position')) return '0% 0%';
    if (prop.includes('size')) return 'auto';
    if (prop.includes('repeat')) return 'repeat';
    if (prop.includes('composite')) return 'add';
    if (prop.includes('mode')
        || prop.includes('source-type')) {
      return 'match-source';
    }
    if (prop.includes('origin') || prop.includes('clip')) {
      return 'border-box';
    }
    return 'none';
  }
  return 'initial';
}
function parseRuleDecls(body, vars) {
  const decls = [];
  let order = 0;
  for (const decl of splitDecls(body)) {
    const i = decl.indexOf(':');
    if (i < 0) continue;
    const rawProp = normProp(decl.slice(0, i));
    if (!rawProp) continue;
    const origRaw = decl.slice(i + 1).trim();
    const important = /!\s*important\s*$/i
      .test(cssUnescape(origRaw));
    const origVal = origRaw
      .replace(/!\s*important\s*$/i, '').trim();
    const rawVal = lowerKeepVarNames(origVal);
    const prop = canonProp(rawProp);
    let val = stripOuterParens(resolveVars(rawVal, vars));
    let effRawVal = rawVal;
    let origResolved = stripOuterParens(
      resolveVars(origVal, vars));
    if (/\b(var|env|attr)\(/i.test(rawVal)
        && val !== '__var_missing__'
        && !declValueValid(prop, val, null)) {
      val = initialValOf(prop);
      effRawVal = val;
      origResolved = val;
    }
    /* R29 if() 无胜选支/@function returns 不匹配/未定义
     * 函数 = guaranteed-invalid 走 unset（初始值），
     * 不保留藏匿前写也不按展开值藏匿（实机核） */
    if (rawVal.includes('__if_unset__')) {
      val = initialValOf(prop);
      effRawVal = val;
      origResolved = val;
    }
    decls.push({
      prop, rawProp, rawVal: effRawVal, origVal, val,
      origResolved,
      /* R22-2 无效声明标 valid=false，级联/拼装全跳过；
       * R28-1 含非 CSS 空白声明同标无效丢弃回判 */
      valid: !hasNonCssWs(decl)
        && !rawVal.includes('__if_invalid__')
        && declValueValid(prop, val, rawVal),
      important, order: order++,
    });
  }
  return decls;
}
function winningDecls(decls) {
  const win = new Map();
  for (const d of decls) {
    if (d.valid === false) continue;
    const prev = win.get(d.prop);
    if (prev && prev.important && !d.important) continue;
    win.set(d.prop, d);
  }
  return win;
}
const clamp01 = (n) => Math.min(1, Math.max(0, n));
/* R21-5 净 alpha：opacity × filter opacity() 连乘 ×
 * 有效文本 alpha（-webkit-text-fill-color 胜选时替代
 * color，否则 color alpha）乘积 < FLOOR 挡；zoom 与
 * filter brightness/contrast/blur 同在胜选声明上判。 */
function netAlphaValue(win, vars) {
  let product = 1, seen = false;
  const op = win.get('opacity');
  if (op) {
    if (op.val === '__var_missing__') return null;
    const nv = numericVal(op.rawVal, vars);
    if (nv && (nv.missing || nv.unparseable)) return null;
    if (nv) {
      product *= clamp01(nv.cat === 'pct' ? nv.n / 100 : nv.n);
      seen = true;
    }
  }
  const filt = win.get('filter');
  if (filt) {
    if (filt.val === '__var_missing__') return null;
    for (const { args } of fnArgsList(filt.val,
        /\b(opacity)\(/g)) {
      const nv = numericVal(args.trim(), vars);
      if (!nv || nv.missing || nv.unparseable) return null;
      product *= clamp01(nv.cat === 'pct' ? nv.n / 100 : nv.n);
      seen = true;
    }
  }
  const fill = win.get('-webkit-text-fill-color');
  const color = win.get('color');
  const textDecl = fill || color;
  if (textDecl) {
    if (textDecl.val === '__var_missing__') return null;
    const a = alphaOfColor(textDecl.val, vars);
    if (a !== null) {
      product *= clamp01(a);
      seen = true;
    }
  }
  return seen ? product : null;
}
function netAlphaFilterHides(win, vars) {
  const alpha = netAlphaValue(win, vars);
  if (win.has('opacity') || win.has('filter')
      || win.has('color')
      || win.has('-webkit-text-fill-color')) {
    const anyMissing = ['opacity', 'filter', 'color',
      '-webkit-text-fill-color'].some((p) => {
      const d = win.get(p);
      return d && d.val === '__var_missing__';
    });
    if (anyMissing) return true;
    if (alpha !== null && alpha < FLOOR.alpha) return true;
  }
  const zoom = win.get('zoom');
  if (zoom) {
    if (zoom.val === '__var_missing__') return true;
    const nv = numericVal(zoom.rawVal, vars);
    if (nv && (nv.missing || nv.unparseable)) return true;
    if (nv) {
      const ratio = nv.cat === 'pct' ? nv.n / 100 : nv.n;
      if (ratio < FLOOR.opacity) return true;
    }
  }
  const filt = win.get('filter');
  if (filt && filt.val !== '__var_missing__') {
    for (const { name, args } of fnArgsList(filt.val,
        /\b(brightness|contrast|blur)\(/g)) {
      const nv = numericVal(args.trim(), vars);
      if (nv && (nv.missing || nv.unparseable)) return true;
      if (!nv) continue;
      if (name === 'blur') {
        if (nv.cat === 'px' && nv.n >= 2) return true;
      } else {
        const ratio = nv.cat === 'pct' ? nv.n / 100 : nv.n;
        if (ratio < FLOOR.opacity) return true;
      }
    }
  }
  return false;
}
/* R21-4 timing 精确求值：steps 四种 jump 规范公式
 * （jump-start (floor(tn)+1)/n、jump-none floor(tn)/(n-1)、
 * jump-both (floor(tn)+1)/(n+1)、jump-end floor(tn)/n，
 * Chromium 实机核对）+ linear() 停点分段线性精确判读。
 * ease/cubic-bezier 不建模按线性（证据章明示边界）。 */
function timingProgress(timing, t) {
  if (!timing) return t;
  const s = String(timing).trim().toLowerCase();
  if (s === 'step-start') return timingProgress(
    'steps(1,jump-start)', t);
  if (s === 'step-end') return timingProgress(
    'steps(1,jump-end)', t);
  const sm = s.match(
    /^steps\(\s*(\d+)\s*(?:,\s*([a-z-]+))?\s*\)$/);
  if (sm) {
    const n = Math.max(1, parseInt(sm[1], 10));
    let jump = sm[2] || 'jump-end';
    if (jump === 'start') jump = 'jump-start';
    if (jump === 'end') jump = 'jump-end';
    if (t >= 1) return 1;
    if (jump === 'jump-start') {
      return Math.min(1, (Math.floor(t * n) + 1) / n);
    }
    if (jump === 'jump-none') {
      return n < 2 ? 1
        : Math.min(1, Math.floor(t * n) / (n - 1));
    }
    if (jump === 'jump-both') {
      return (Math.floor(t * n) + 1) / (n + 1);
    }
    return Math.floor(t * n) / n;
  }
  const lm = s.match(/^linear\(([\s\S]*)\)$/);
  if (lm) {
    const stops = [];
    for (const part of splitTopLevel(lm[1])) {
      const toks = valueTokens(part);
      if (!toks.length) return t;
      const outNv = numericVal(toks[0], null);
      if (!outNv || outNv.missing || outNv.unparseable) {
        return t;
      }
      const out = outNv.cat === 'pct'
        ? outNv.n / 100 : outNv.n;
      const inputs = toks.slice(1).map((x) => {
        const nv = numericVal(x, null);
        return nv && nv.cat === 'pct' ? nv.n / 100 : null;
      }).filter((x) => x !== null);
      if (!inputs.length) stops.push({ out, input: null });
      else for (const input of inputs) {
        stops.push({ out, input });
      }
    }
    if (!stops.length) return t;
    if (stops[0].input === null) stops[0].input = 0;
    if (stops[stops.length - 1].input === null) {
      stops[stops.length - 1].input = 1;
    }
    for (let i = 0; i < stops.length; i++) {
      if (stops[i].input !== null) continue;
      let j = i;
      while (stops[j].input === null) j++;
      const lo = stops[i - 1].input, hi = stops[j].input;
      for (let k = i; k < j; k++) {
        stops[k].input = lo
          + (hi - lo) * (k - i + 1) / (j - i + 1);
      }
      i = j;
    }
    if (t <= stops[0].input) return stops[0].out;
    for (let i = 1; i < stops.length; i++) {
      if (t <= stops[i].input) {
        const a = stops[i - 1], b = stops[i];
        const span = b.input - a.input;
        return span > 0
          ? a.out + (b.out - a.out) * (t - a.input) / span
          : b.out;
      }
    }
    return stops[stops.length - 1].out;
  }
  return t;
}
/* SVG path 展平：曲线/弧采样成折线点列（顺序保真），
 * 供 clip 面积覆盖与 offset-path 沿路径取点共用。
 * 多子路径计数供 evenodd/多子路径 fail-closed。 */
function parseSvgPath(d) {
  const toks = String(d).match(
    /[a-zA-Z]|[+-]?(?:\d+\.?\d*|\.\d+)(?:e[+-]?\d+)?/g) || [];
  const pts = [];
  let cx = 0, cy = 0, sx = 0, sy = 0, cmd = '';
  let subpaths = 0, i = 0, bad = !toks.length;
  let prevCubic = null, prevQuad = null;
  const ARGS = { m: 2, l: 2, t: 2, h: 1, v: 1, c: 6,
    s: 4, q: 4, a: 7, z: 0 };
  const cubicPt = (p0, p1, p2, p3, t) => {
    const u = 1 - t;
    return [u * u * u * p0[0] + 3 * u * u * t * p1[0]
      + 3 * u * t * t * p2[0] + t * t * t * p3[0],
      u * u * u * p0[1] + 3 * u * u * t * p1[1]
      + 3 * u * t * t * p2[1] + t * t * t * p3[1]];
  };
  const quadPt = (p0, p1, p2, t) => {
    const u = 1 - t;
    return [u * u * p0[0] + 2 * u * t * p1[0] + t * t * p2[0],
      u * u * p0[1] + 2 * u * t * p1[1] + t * t * p2[1]];
  };
  while (i < toks.length && !bad) {
    if (/[a-zA-Z]/.test(toks[i])) cmd = toks[i++];
    if (!cmd || ARGS[cmd.toLowerCase()] === undefined) {
      bad = true; break;
    }
    const rel = cmd === cmd.toLowerCase();
    const lc = cmd.toLowerCase();
    if (lc === 'z') {
      cx = sx; cy = sy; pts.push([cx, cy]);
      cmd = ''; prevCubic = prevQuad = null; continue;
    }
    let first = true;
    while (i < toks.length && !/[a-zA-Z]/.test(toks[i])) {
      const a = [];
      for (let k = 0; k < ARGS[lc]; k++) {
        if (i >= toks.length
            || /[a-zA-Z]/.test(toks[i])) { bad = true; break; }
        a.push(parseFloat(toks[i++]));
      }
      if (bad) break;
      const ox = rel ? cx : 0, oy = rel ? cy : 0;
      const start = [cx, cy];
      if (lc === 'm' && first) {
        cx = ox + a[0]; cy = oy + a[1];
        sx = cx; sy = cy; subpaths++;
        pts.push([cx, cy]);
        prevCubic = prevQuad = null;
      } else if (lc === 'm' || lc === 'l') {
        cx = ox + a[0]; cy = oy + a[1];
        pts.push([cx, cy]);
        prevCubic = prevQuad = null;
      } else if (lc === 'h') {
        cx = ox + a[0]; pts.push([cx, cy]);
        prevCubic = prevQuad = null;
      } else if (lc === 'v') {
        cy = oy + a[0]; pts.push([cx, cy]);
        prevCubic = prevQuad = null;
      } else if (lc === 'c' || lc === 's') {
        const p1 = lc === 'c'
          ? [ox + a[0], oy + a[1]]
          : (prevCubic
            ? [2 * cx - prevCubic[0], 2 * cy - prevCubic[1]]
            : [cx, cy]);
        const p2 = lc === 'c'
          ? [ox + a[2], oy + a[3]] : [ox + a[0], oy + a[1]];
        const p3 = lc === 'c'
          ? [ox + a[4], oy + a[5]] : [ox + a[2], oy + a[3]];
        for (let s = 1; s <= 16; s++) {
          pts.push(cubicPt(start, p1, p2, p3, s / 16));
        }
        prevCubic = p2; prevQuad = null;
        cx = p3[0]; cy = p3[1];
      } else if (lc === 'q' || lc === 't') {
        const p1 = lc === 'q'
          ? [ox + a[0], oy + a[1]]
          : (prevQuad
            ? [2 * cx - prevQuad[0], 2 * cy - prevQuad[1]]
            : [cx, cy]);
        const p2 = lc === 'q'
          ? [ox + a[2], oy + a[3]] : [ox + a[0], oy + a[1]];
        for (let s = 1; s <= 16; s++) {
          pts.push(quadPt(start, p1, p2, s / 16));
        }
        prevQuad = p1; prevCubic = null;
        cx = p2[0]; cy = p2[1];
      } else if (lc === 'a') {
        const [rx0, ry0, rot, large, sweep] = a;
        const ex = ox + a[5], ey = oy + a[6];
        let rx = Math.abs(rx0), ry = Math.abs(ry0);
        if (!rx || !ry || (ex === cx && ey === cy)) {
          pts.push([ex, ey]);
        } else {
          const phi = rot * Math.PI / 180;
          const cosP = Math.cos(phi), sinP = Math.sin(phi);
          const dx = (cx - ex) / 2, dy = (cy - ey) / 2;
          const x1 = cosP * dx + sinP * dy;
          const y1 = -sinP * dx + cosP * dy;
          const lam = x1 * x1 / (rx * rx)
            + y1 * y1 / (ry * ry);
          if (lam > 1) {
            rx *= Math.sqrt(lam); ry *= Math.sqrt(lam);
          }
          const num = rx * rx * ry * ry
            - rx * rx * y1 * y1 - ry * ry * x1 * x1;
          const den = rx * rx * y1 * y1
            + ry * ry * x1 * x1;
          let co = den > 0
            ? Math.sqrt(Math.max(0, num / den)) : 0;
          if ((large ? 1 : 0) === (sweep ? 1 : 0)) co = -co;
          const cxp = co * rx * y1 / ry;
          const cyp = -co * ry * x1 / rx;
          const ccx = cosP * cxp - sinP * cyp + (cx + ex) / 2;
          const ccy = sinP * cxp + cosP * cyp + (cy + ey) / 2;
          const ang = (ux, uy, vx, vy) => {
            const dot = ux * vx + uy * vy;
            const len = Math.hypot(ux, uy) * Math.hypot(vx, vy);
            let th = Math.acos(Math.min(1,
              Math.max(-1, dot / len)));
            if (ux * vy - uy * vx < 0) th = -th;
            return th;
          };
          const th0 = ang(1, 0, (x1 - cxp) / rx,
            (y1 - cyp) / ry);
          let dth = ang((x1 - cxp) / rx, (y1 - cyp) / ry,
            (-x1 - cxp) / rx, (-y1 - cyp) / ry);
          if (!sweep && dth > 0) dth -= 2 * Math.PI;
          if (sweep && dth < 0) dth += 2 * Math.PI;
          for (let s = 1; s <= 24; s++) {
            const th = th0 + dth * s / 24;
            const px = rx * Math.cos(th);
            const py = ry * Math.sin(th);
            pts.push([cosP * px - sinP * py + ccx,
              sinP * px + cosP * py + ccy]);
          }
        }
        prevCubic = prevQuad = null;
        cx = ex; cy = ey;
      }
      first = false;
      if (lc === 'm') cmd = rel ? 'l' : 'L';
    }
  }
  return { pts, subpaths, bad };
}
function polygonSelfIntersects(ptsIn) {
  const pts = [];
  for (const pt of ptsIn) {
    const last = pts[pts.length - 1];
    if (!last || last[0] !== pt[0] || last[1] !== pt[1]) {
      pts.push(pt);
    }
  }
  if (pts.length > 1
      && pts[0][0] === pts[pts.length - 1][0]
      && pts[0][1] === pts[pts.length - 1][1]) pts.pop();
  const n = pts.length;
  if (n < 4 || n > 600) return false;
  const orient = (a, b, c) => (b[0] - a[0]) * (c[1] - a[1])
    - (b[1] - a[1]) * (c[0] - a[0]);
  const onSeg = (a, b, c) => Math.min(a[0], c[0]) <= b[0]
    && b[0] <= Math.max(a[0], c[0])
    && Math.min(a[1], c[1]) <= b[1]
    && b[1] <= Math.max(a[1], c[1]);
  const segHit = (p1, p2, p3, p4) => {
    const d1 = orient(p3, p4, p1), d2 = orient(p3, p4, p2);
    const d3 = orient(p1, p2, p3), d4 = orient(p1, p2, p4);
    if (((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0))
        && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0))) {
      return true;
    }
    /* 非相邻边共线重叠/端点触边 = 单轮廓挖洞回环 */
    if (d1 === 0 && onSeg(p3, p1, p4)) return true;
    if (d2 === 0 && onSeg(p3, p2, p4)) return true;
    if (d3 === 0 && onSeg(p1, p3, p2)) return true;
    if (d4 === 0 && onSeg(p1, p4, p2)) return true;
    return false;
  };
  for (let a = 0; a < n; a++) {
    const a2 = (a + 1) % n;
    for (let b = a + 2; b < n; b++) {
      if (a === 0 && b === n - 1) continue;
      if (segHit(pts[a], pts[a2], pts[b], pts[(b + 1) % n])) {
        return true;
      }
    }
  }
  return false;
}
/* 形状 ∩ 参考盒面积覆盖率：网格采样点在多边形内
 * （nonzero winding），对角细带/挖洞帧/角段真实面积
 * 判读，包围盒大而面积小不再放行。 */
function polygonCoverage(pts, W, H) {
  const N = 200;
  const xs = pts.map((p) => p[0]);
  const ys = pts.map((p) => p[1]);
  const x0 = Math.max(0, Math.min(...xs));
  const x1 = Math.min(W, Math.max(...xs));
  const y0 = Math.max(0, Math.min(...ys));
  const y1 = Math.min(H, Math.max(...ys));
  if (x1 <= x0 || y1 <= y0) return 0;
  let inside = 0;
  const n = pts.length;
  for (let gy = 0; gy < N; gy++) {
    const y = (gy + 0.5) * H / N;
    if (y < y0 || y > y1) continue;
    for (let gx = 0; gx < N; gx++) {
      const x = (gx + 0.5) * W / N;
      if (x < x0 || x > x1) continue;
      let winding = 0;
      for (let e = 0; e < n; e++) {
        const [ax, ay] = pts[e];
        const [bx, by] = pts[(e + 1) % n];
        if (ay <= y) {
          if (by > y && (bx - ax) * (y - ay)
              - (x - ax) * (by - ay) > 0) winding++;
        } else if (by <= y && (bx - ax) * (y - ay)
            - (x - ax) * (by - ay) < 0) winding--;
      }
      if (winding !== 0) inside++;
    }
  }
  return inside / (N * N);
}
/* R23-3 clip/offset shape() 解析求交（Chromium 153
 * 实机 shape() 真生效：tiny shape 藏匿、全幅 shape
 * 良性、banana 命令整声明无效保留前写）。命令族
 * move/line/hline/vline/curve/smooth/arc/close +
 * to/by，曲线/弧线采样展平后与 polygon 同口径面积
 * 覆盖判读；evenodd/多子路径/自交保守 fail-closed
 * 同 polygon/path 口径。未知命令=语法无效（声明
 * 丢弃回判），数值解析不了=unresolved（有效声明
 * fail-closed 挡）。basic-shape 全集审计：inset/
 * rect/xywh/circle/ellipse/polygon/path/shape/url
 * 之外无新函数，未知函数名按无效声明丢弃。 */
function parseShape(inner, vars, ctx, W, H) {
  const segs = splitTopLevel(inner).map((x) => x.trim());
  if (!segs.length || segs.some((x) => !x)) {
    return { error: 'syntax' };
  }
  const axisVal = (tok, dim) => {
    if (!isLenPctTok(tok)) return { error: 'syntax' };
    const nv = numericVal(tok, vars, ctx);
    if (!nv || nv.missing || nv.unparseable) {
      return { error: 'unresolved' };
    }
    if (nv.cat === 'pct') return { v: nv.n * dim / 100 };
    if (nv.cat === 'viewport' || nv.cat === 'container') {
      return { v: nv.n * 9 };
    }
    return { v: nv.n };
  };
  const posOf = (toks) => {
    let x = null, y = null;
    for (let i = 0; i < toks.length; i++) {
      const t = toks[i];
      if (['left', 'right', 'top', 'bottom'].includes(t)) {
        const axisX = t === 'left' || t === 'right';
        const dim = axisX ? W : H;
        let base = (t === 'right' || t === 'bottom')
          ? dim : 0;
        const nxt = toks[i + 1];
        if (nxt !== undefined && isLenPctTok(nxt)) {
          const off = axisVal(nxt, dim);
          if (off.error) return off;
          base += (t === 'right' || t === 'bottom')
            ? -off.v : off.v;
          i++;
        }
        if (axisX) { if (x !== null) return { error: 'syntax' }; x = base; }
        else { if (y !== null) return { error: 'syntax' }; y = base; }
        continue;
      }
      if (t === 'center') {
        if (x === null) x = W / 2;
        else if (y === null) y = H / 2;
        else return { error: 'syntax' };
        continue;
      }
      if (!isLenPctTok(t)) return { error: 'syntax' };
      const dim = x === null ? W : H;
      const r = axisVal(t, dim);
      if (r.error) return r;
      if (x === null) x = r.v;
      else if (y === null) y = r.v;
      else return { error: 'syntax' };
    }
    if (x === null && y === null) return { error: 'syntax' };
    return { x: x === null ? W / 2 : x,
      y: y === null ? H / 2 : y };
  };
  const deltaOf = (toks) => {
    if (toks.length !== 2) return { error: 'syntax' };
    const dx = axisVal(toks[0], W);
    if (dx.error) return dx;
    const dy = axisVal(toks[1], H);
    if (dy.error) return dy;
    return { x: dx.v, y: dy.v };
  };
  let evenodd = false;
  const head = valueTokens(segs[0]);
  let hi = 0;
  if (head[0] === 'evenodd' || head[0] === 'nonzero') {
    evenodd = head[0] === 'evenodd';
    hi = 1;
  }
  if (head[hi] !== 'from') return { error: 'syntax' };
  const start = posOf(head.slice(hi + 1));
  if (start.error) return start;
  const pts = [[start.x, start.y]];
  let cur = [start.x, start.y];
  let subStart = cur;
  let subpaths = 1;
  let prevControl = null;
  const sampleBezier = (ctrls, end) => {
    const p0 = cur;
    for (let k = 1; k <= 16; k++) {
      const t = k / 16, u = 1 - t;
      let x, y;
      if (ctrls.length === 1) {
        x = u * u * p0[0] + 2 * u * t * ctrls[0][0]
          + t * t * end[0];
        y = u * u * p0[1] + 2 * u * t * ctrls[0][1]
          + t * t * end[1];
      } else {
        x = u ** 3 * p0[0] + 3 * u * u * t * ctrls[0][0]
          + 3 * u * t * t * ctrls[1][0] + t ** 3 * end[0];
        y = u ** 3 * p0[1] + 3 * u * u * t * ctrls[0][1]
          + 3 * u * t * t * ctrls[1][1] + t ** 3 * end[1];
      }
      pts.push([x, y]);
    }
    prevControl = ctrls[ctrls.length - 1];
    cur = end;
  };
  for (const seg of segs.slice(1)) {
    const toks = valueTokens(seg);
    if (toks.length === 1 && toks[0] === 'close') {
      pts.push([...subStart]);
      cur = [...subStart];
      prevControl = null;
      continue;
    }
    const cmd = toks[0];
    const rel = toks[1];
    if (!['move', 'line', 'hline', 'vline', 'curve',
        'smooth', 'arc'].includes(cmd)
        || !['to', 'by'].includes(rel)) {
      return { error: 'syntax' };
    }
    const rest = toks.slice(2);
    if (cmd === 'hline' || cmd === 'vline') {
      if (rest.length !== 1) return { error: 'syntax' };
      const r = axisVal(rest[0], cmd === 'hline' ? W : H);
      if (r.error) return r;
      cur = cmd === 'hline'
        ? [rel === 'by' ? cur[0] + r.v : r.v, cur[1]]
        : [cur[0], rel === 'by' ? cur[1] + r.v : r.v];
      pts.push([...cur]);
      prevControl = null;
      continue;
    }
    /* curve/smooth/arc 的 with/of 分段 */
    const sepKw = cmd === 'arc' ? 'of' : 'with';
    const sepAt = (cmd === 'curve' || cmd === 'smooth'
      || cmd === 'arc') ? rest.indexOf(sepKw) : -1;
    if (cmd === 'curve' && sepAt < 0) {
      return { error: 'syntax' };
    }
    if (cmd === 'arc' && sepAt < 0) {
      return { error: 'syntax' };
    }
    const endToks = sepAt >= 0 ? rest.slice(0, sepAt) : rest;
    const endPos = rel === 'by' ? deltaOf(endToks)
      : posOf(endToks);
    if (endPos.error) return endPos;
    const end = rel === 'by'
      ? [cur[0] + endPos.x, cur[1] + endPos.y]
      : [endPos.x, endPos.y];
    if (cmd === 'move') {
      subpaths++;
      cur = end;
      subStart = end;
      pts.push([...cur]);
      prevControl = null;
    } else if (cmd === 'line') {
      cur = end;
      pts.push([...cur]);
      prevControl = null;
    } else if (cmd === 'curve' || cmd === 'smooth') {
      let ctrls = [];
      if (sepAt >= 0) {
        const ctrlToks = rest.slice(sepAt + 1);
        const slash = ctrlToks.indexOf('/');
        const groups = slash >= 0
          ? [ctrlToks.slice(0, slash),
            ctrlToks.slice(slash + 1)] : [ctrlToks];
        if (groups.length > 2) return { error: 'syntax' };
        for (const g of groups) {
          const c = rel === 'by' ? deltaOf(g) : posOf(g);
          if (c.error) return c;
          ctrls.push(rel === 'by'
            ? [cur[0] + c.x, cur[1] + c.y] : [c.x, c.y]);
        }
      } else if (prevControl) {
        ctrls = [[2 * cur[0] - prevControl[0],
          2 * cur[1] - prevControl[1]]];
      } else {
        ctrls = [[...cur]];
      }
      sampleBezier(ctrls, end);
    } else if (cmd === 'arc') {
      const optToks = rest.slice(sepAt + 1);
      const radii = [];
      let sweep = 1, large = 0, rot = 0;
      for (const t of optToks) {
        if (t === 'cw') sweep = 1;
        else if (t === 'ccw') sweep = 0;
        else if (t === 'large') large = 1;
        else if (t === 'small') large = 0;
        else if (isAngleTok(t)) {
          const nv = numericVal(t, vars, ctx);
          if (!nv || nv.missing || nv.unparseable) {
            return { error: 'unresolved' };
          }
          rot = nv.n;
        } else if (isLenPctTok(t, true)) radii.push(t);
        else return { error: 'syntax' };
      }
      if (radii.length < 1 || radii.length > 2) {
        return { error: 'syntax' };
      }
      const rxR = axisVal(radii[0], W);
      if (rxR.error) return rxR;
      const ryR = radii.length > 1
        ? axisVal(radii[1], H) : rxR;
      if (ryR.error) return ryR;
      let rx = Math.abs(rxR.v), ry = Math.abs(ryR.v);
      if (!rx || !ry) {
        pts.push([...end]);
        cur = end;
        prevControl = null;
        continue;
      }
      /* SVG 端点参数化采样 */
      const phi = rot * Math.PI / 180;
      const cosP = Math.cos(phi), sinP = Math.sin(phi);
      const dx = (cur[0] - end[0]) / 2;
      const dy = (cur[1] - end[1]) / 2;
      const x1p = cosP * dx + sinP * dy;
      const y1p = -sinP * dx + cosP * dy;
      const lam = x1p * x1p / (rx * rx)
        + y1p * y1p / (ry * ry);
      if (lam > 1) { rx *= Math.sqrt(lam); ry *= Math.sqrt(lam); }
      const num = rx * rx * ry * ry - rx * rx * y1p * y1p
        - ry * ry * x1p * x1p;
      const den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
      const co = (large !== sweep ? 1 : -1)
        * Math.sqrt(Math.max(0, num / den));
      const cxp = co * rx * y1p / ry;
      const cyp = -co * ry * x1p / rx;
      const cx = cosP * cxp - sinP * cyp
        + (cur[0] + end[0]) / 2;
      const cy = sinP * cxp + cosP * cyp
        + (cur[1] + end[1]) / 2;
      const ang = (ux, uy, vx, vy) => {
        const d = Math.hypot(ux, uy) * Math.hypot(vx, vy);
        let a = Math.acos(Math.min(1, Math.max(-1,
          (ux * vx + uy * vy) / d)));
        if (ux * vy - uy * vx < 0) a = -a;
        return a;
      };
      const th1 = ang(1, 0, (x1p - cxp) / rx,
        (y1p - cyp) / ry);
      let dth = ang((x1p - cxp) / rx, (y1p - cyp) / ry,
        (-x1p - cxp) / rx, (-y1p - cyp) / ry);
      if (!sweep && dth > 0) dth -= 2 * Math.PI;
      if (sweep && dth < 0) dth += 2 * Math.PI;
      for (let k = 1; k <= 24; k++) {
        const th = th1 + dth * k / 24;
        const ex = rx * Math.cos(th), ey = ry * Math.sin(th);
        pts.push([cx + cosP * ex - sinP * ey,
          cy + sinP * ex + cosP * ey]);
      }
      cur = end;
      prevControl = null;
    }
  }
  return { pts, subpaths, evenodd };
}
function ellipseCoverage(cx, cy, rx, ry, W, H) {
  if (!(rx > 0) || !(ry > 0)) return 0;
  const x0 = Math.max(0, cx - rx), x1 = Math.min(W, cx + rx);
  if (x1 <= x0) return 0;
  const steps = 400;
  let area = 0;
  for (let s = 0; s <= steps; s++) {
    const x = x0 + (x1 - x0) * s / steps;
    const k = 1 - ((x - cx) / rx) ** 2;
    if (k <= 0) continue;
    const half = ry * Math.sqrt(k);
    const yLo = Math.max(0, cy - half);
    const yHi = Math.min(H, cy + half);
    const h = Math.max(0, yHi - yLo);
    const w = (s === 0 || s === steps) ? 0.5 : 1;
    area += w * h;
  }
  area *= (x1 - x0) / steps;
  return area / (W * H);
}
/* R21-2 transform 合成矩阵：独立 translate/rotate/scale
 * （序 translate→rotate→scale）× transform 列表，轴向量
 * 归一化（rotate3d(0.4,0,0,90deg) 与 (1,0,0,90deg) 同），
 * transform-origin 参与中心位移。判：投影奇异值最小
 * <FLOOR.scale（净缩放/侧翻塌缩）、backface hidden 且
 * 法向 z<-0.05（净背面）、中心净位移任一轴 ≥200 等值
 * （px 原值、%×2、视口/容器×4 与单声明阈值对齐）。 */
const matIdentity = () => [1, 0, 0, 0, 0, 1, 0, 0,
  0, 0, 1, 0, 0, 0, 0, 1];
function matMul(A, B) {
  const out = new Array(16).fill(0);
  for (let r = 0; r < 4; r++) {
    for (let c = 0; c < 4; c++) {
      let s = 0;
      for (let k = 0; k < 4; k++) s += A[r * 4 + k] * B[k * 4 + c];
      out[r * 4 + c] = s;
    }
  }
  return out;
}
function matTranslate(x, y, z) {
  const m = matIdentity();
  m[3] = x; m[7] = y; m[11] = z;
  return m;
}
function matScale(x, y, z) {
  const m = matIdentity();
  m[0] = x; m[5] = y; m[10] = z;
  return m;
}
function matRotateAxis(ax, ay, az, deg) {
  const len = Math.hypot(ax, ay, az);
  if (!len) return matIdentity();
  const x = ax / len, y = ay / len, z = az / len;
  const th = deg * Math.PI / 180;
  const c = Math.cos(th), s = Math.sin(th), t = 1 - c;
  return [
    t * x * x + c, t * x * y - s * z, t * x * z + s * y, 0,
    t * x * y + s * z, t * y * y + c, t * y * z - s * x, 0,
    t * x * z - s * y, t * y * z + s * x, t * z * z + c, 0,
    0, 0, 0, 1];
}
function lengthEquiv(nv) {
  if (!nv || nv.missing || nv.unparseable) return null;
  /* R23-4 equivPx 已按最大视口/字体上下文折算 */
  if (nv.equivPx !== undefined) return nv.equivPx;
  if (nv.cat === 'px' || nv.cat === 'number') return nv.n;
  if (nv.cat === 'pct') return nv.n * 2;
  if (nv.cat === 'viewport' || nv.cat === 'container') {
    return nv.n * viewportFactor(nv.unit || 'vw');
  }
  return null;
}
/* R23 writing-mode/direction 逻辑轴映射（实机核）：
 * horizontal inline 左右/block 上下，rtl inline 反向；
 * vertical-rl/sideways-rl inline 上下/block 右左，
 * vertical-lr/sideways-lr inline 上下/block 左右，
 * vertical+rtl inline 下上。 */
function writingOf(decls) {
  let mode = 'horizontal-tb', dir = 'ltr';
  for (const d of cascadeOrder(decls)) {
    if (d.prop === 'writing-mode') mode = d.val;
    if (d.prop === 'direction') dir = d.val;
  }
  return { mode, dir,
    vertical: mode !== 'horizontal-tb' };
}
function logicalSides(w) {
  if (!w.vertical) {
    return w.dir === 'rtl'
      ? { 'inline-start': 'right', 'inline-end': 'left',
        'block-start': 'top', 'block-end': 'bottom' }
      : { 'inline-start': 'left', 'inline-end': 'right',
        'block-start': 'top', 'block-end': 'bottom' };
  }
  const inline = w.dir === 'rtl'
    ? { 'inline-start': 'bottom', 'inline-end': 'top' }
    : { 'inline-start': 'top', 'inline-end': 'bottom' };
  const block = (w.mode === 'vertical-rl'
      || w.mode === 'sideways-rl')
    ? { 'block-start': 'right', 'block-end': 'left' }
    : { 'block-start': 'left', 'block-end': 'right' };
  return { ...inline, ...block };
}
/* R23-4 同规则字体上下文：font-size/font 简写定 em/ch/
 * ex/cap/ic 基准，line-height 定 lh（normal≈1.2×字号，
 * 实机 font100 时 1lh=115px）；无声明按根 16/19.2。
 * font-size 自身的 em/% 按父级 16 折算不自引用。 */
function fontCtxOf(decls, vars) {
  let fontPx = 16, linePx = null;
  const vertical = writingOf(decls).vertical;
  const sizeKw = { 'xx-small': 9, 'x-small': 10, small: 13,
    medium: 16, large: 18, 'x-large': 24, 'xx-large': 32,
    'xxx-large': 48, smaller: 13.3, larger: 19.2, math: 16 };
  /* R24-3 font-size 本身视口单位（含 calc 混合）按最大
   * 视口 1920×1080 equiv 合成基准（实机 font-size:5vw
   * =96px、calc(2vw + 10px)=48.4px、10vb=108px），
   * 再喂 em/ch/ex/cap/ic/lh；% 按父级 16、em 按父级
   * 16 不自引用（pctBase 模型）。 */
  const sizePx = (tok) => {
    if (!tok) return null;
    if (sizeKw[tok] !== undefined) return sizeKw[tok];
    const nv = numericVal(tok, vars,
      { fontPx: 16, linePx: 19.2, vertical, pctBase: 16 });
    if (!nv || nv.missing || nv.unparseable) return null;
    if (nv.equivPx !== undefined) return nv.equivPx;
    if (nv.cat === 'px' || nv.cat === 'number') return nv.n;
    return null;
  };
  /* R24-3 line-height 本身视口单位（含 calc）同合成
   * lh 基准（实机 line-height:5vh=54px、calc(5vw)
   * =96px）；% /em 按当前 fontPx。 */
  const lineVal = (tok) => {
    if (!tok || tok === 'normal') return fontPx * 1.2;
    const nv = numericVal(tok, vars,
      { fontPx, linePx: fontPx * 1.2, vertical,
        pctBase: fontPx });
    if (!nv || nv.missing || nv.unparseable) return null;
    if (nv.cat === 'number') return nv.n * fontPx;
    if (nv.equivPx !== undefined) return nv.equivPx;
    if (nv.cat === 'px') return nv.n;
    return null;
  };
  for (const d of cascadeOrder(decls)) {
    if (d.prop === 'font-size') {
      const px = sizePx(valueTokens(d.val)[0]);
      if (px !== null && px > 0) fontPx = px;
    } else if (d.prop === 'font') {
      const toks = valueTokens(d.val);
      for (const t of toks) {
        /* 顶层斜杠分字号/行高（calc 内除法斜杠不切） */
        let head = t, tail = null, depth = 0;
        for (let i = 0; i < t.length; i++) {
          if (t[i] === '(') depth++;
          else if (t[i] === ')') depth--;
          else if (t[i] === '/' && depth === 0) {
            head = t.slice(0, i);
            tail = t.slice(i + 1);
            break;
          }
        }
        const px = sizePx(head);
        if (px !== null && px > 0
            && (/\d/.test(head) || sizeKw[head])) {
          fontPx = px;
          linePx = tail ? lineVal(tail) : fontPx * 1.2;
          break;
        }
      }
    } else if (d.prop === 'line-height') {
      const px = lineVal(valueTokens(d.val)[0]);
      if (px !== null && px > 0) linePx = px;
    }
  }
  return { fontPx, linePx: linePx || fontPx * 1.2, vertical };
}
function ratioOf(nv) {
  if (!nv || nv.missing || nv.unparseable) return null;
  if (nv.cat === 'pct') return nv.n / 100;
  if (nv.cat === 'number') return nv.n;
  return null;
}
function angleOf(nv) {
  if (!nv || nv.missing || nv.unparseable) return null;
  if (nv.cat === 'angle') return nv.n;
  if (nv.cat === 'number' && nv.n === 0) return 0;
  return null;
}
/* R22-5 同规则跨族位移合成：margin/padding 左上侧与
 * inset 左/上（无左时右取负、无上时下取负，相对锚边
 * 模型）合成布局位移向量，与 transform 中心位移、
 * offset-motion 位移相加后乘 zoom（实机核 zoom:2 时
 * margin/inset/translate 位移全翻倍，zoom:.5 时
 * translateX(300px) 净 150 良性），任一轴净 |位移|
 * ≥200 等值挡，相消良性（margin-left:300px +
 * translateX(-150px) 实机净 150）。margin/padding 右下
 * 侧不推自身盒（实机 margin-right 不移位），保留旧
 * ≥200 保守挡（祖先 flex 推挤/裁剪）；padding 左上推
 * 内容与 margin 同向量。物理侧解析：margin-left /
 * margin-inline-start / -webkit-margin-start 同侧，
 * 简写与 longhand 按级联序（!important 后置覆盖）
 * 逐侧胜选，后写物理/逻辑/别名互覆（实机核）。 */
function layoutDisplacement(decls, vars, ctx) {
  ctx = ctx || fontCtxOf(decls, vars);
  const sides = {
    margin: {}, padding: {}, inset: {},
    borderWidth: {}, borderStyle: {},
  };
  const SIDE = {
    left: 'left', right: 'right', top: 'top',
    bottom: 'bottom',
    ...logicalSides(writingOf(decls)),
  };
  let hide = false;
  const setSide = (family, side, tok) => {
    if (tok === 'auto') {
      sides[family][side] = 'auto';
      return;
    }
    const nv = numericVal(tok, vars, ctx);
    if (!nv || nv.missing || nv.unparseable) {
      hide = true;
      return;
    }
    const eq = lengthEquiv(nv);
    if (eq === null) {
      hide = true;
      return;
    }
    sides[family][side] = eq;
  };
  const expand4 = (toks) => {
    const [t, r = t, b = t, l = r] = toks;
    return { top: t, right: r, bottom: b, left: l };
  };
  const borderWidthTok = (tok) => {
    const kw = { thin: 1, medium: 3, thick: 5 };
    if (kw[tok] !== undefined) return kw[tok];
    const nv = numericVal(tok, vars, ctx);
    if (!nv || nv.missing || nv.unparseable) return null;
    return lengthEquiv(nv);
  };
  const styleKw = ['none', 'hidden', 'dotted', 'dashed',
    'solid', 'double', 'groove', 'ridge', 'inset', 'outset'];
  const setBorder = (side, widthTok, styleTok) => {
    if (widthTok !== undefined) {
      const w = borderWidthTok(widthTok);
      if (w === null) hide = true;
      else sides.borderWidth[side] = w;
    }
    if (styleTok !== undefined) {
      sides.borderStyle[side] = styleTok;
    }
  };
  const borderShorthand = (sideList, toks) => {
    let widthTok = 'medium', styleTok = 'none';
    for (const t of toks) {
      if (styleKw.includes(t)) styleTok = t;
      else if (['thin', 'medium', 'thick'].includes(t)
          || numericVal(t, vars, ctx)) widthTok = t;
    }
    for (const side of sideList) {
      setBorder(side, widthTok, styleTok);
    }
  };
  for (const d of cascadeOrder(decls)) {
    if (BORDER_PROPS.includes(d.rawProp)) {
      if (d.val === '__var_missing__') {
        hide = true;
        continue;
      }
      const toks = valueTokens(d.val);
      const prop = d.prop;
      const axisSides = (axis) => [
        SIDE[axis + '-start'], SIDE[axis + '-end']];
      if (prop === 'border') {
        borderShorthand(['top', 'right', 'bottom', 'left'],
          toks);
      } else if (prop === 'border-inline'
          || prop === 'border-block') {
        borderShorthand(axisSides(prop.slice(7)), toks);
      } else if (prop === 'border-width'
          || prop === 'border-style') {
        const ex = expand4(toks);
        for (const side of ['top', 'right', 'bottom',
            'left']) {
          if (prop === 'border-width') {
            setBorder(side, ex[side], undefined);
          } else setBorder(side, undefined, ex[side]);
        }
      } else if (prop === 'border-inline-width'
          || prop === 'border-block-width'
          || prop === 'border-inline-style'
          || prop === 'border-block-style') {
        const axis = prop.includes('inline')
          ? 'inline' : 'block';
        const pair = axisSides(axis);
        const isWidth = prop.endsWith('-width');
        setBorder(pair[0], isWidth ? toks[0] : undefined,
          isWidth ? undefined : toks[0]);
        setBorder(pair[1],
          isWidth ? (toks[1] ?? toks[0]) : undefined,
          isWidth ? undefined : (toks[1] ?? toks[0]));
      } else {
        const m = prop.match(/^border-(.+?)(-(width|style))?$/);
        const side = m ? SIDE[m[1]] : null;
        if (side) {
          if (m[3] === 'width') setBorder(side, toks[0]);
          else if (m[3] === 'style') {
            setBorder(side, undefined, toks[0]);
          } else borderShorthand([side], toks);
        }
      }
      continue;
    }
    let family = null;
    if (MARGIN_PROPS.includes(d.rawProp)) family = 'margin';
    else if (PADDING_PROPS.includes(d.rawProp)) {
      family = 'padding';
    } else if (OFFSET_PROPS.includes(d.rawProp)) {
      family = 'inset';
    } else continue;
    if (d.val === '__var_missing__') {
      hide = true;
      continue;
    }
    const toks = valueTokens(d.val);
    const prop = d.prop;
    if (prop === family
        || (family === 'inset' && prop === 'inset')) {
      const ex = expand4(toks);
      for (const side of ['top', 'right', 'bottom', 'left']) {
        setSide(family, side, ex[side]);
      }
    } else if (prop === family + '-inline'
        || prop === family + '-block') {
      const axisName = prop.endsWith('inline')
        ? 'inline' : 'block';
      const axis = [SIDE[axisName + '-start'],
        SIDE[axisName + '-end']];
      setSide(family, axis[0], toks[0]);
      setSide(family, axis[1], toks[1] !== undefined
        ? toks[1] : toks[0]);
    } else {
      const suffix = prop.slice(family.length + 1);
      const side = SIDE[prop] || SIDE[suffix];
      if (side) setSide(family, side, toks[0]);
    }
  }
  const num = (family, side) => {
    const v = sides[family][side];
    return typeof v === 'number' ? v : 0;
  };
  const insetX = typeof sides.inset.left === 'number'
    ? sides.inset.left
    : (typeof sides.inset.right === 'number'
      ? -sides.inset.right : 0);
  const insetY = typeof sides.inset.top === 'number'
    ? sides.inset.top
    : (typeof sides.inset.bottom === 'number'
      ? -sides.inset.bottom : 0);
  if (Math.abs(num('margin', 'right')) >= 200
      || Math.abs(num('margin', 'bottom')) >= 200
      || Math.abs(num('padding', 'right')) >= 200
      || Math.abs(num('padding', 'bottom')) >= 200) {
    hide = true;
  }
  /* R23 border 左上侧推内容与 padding 同向量，style
   * none/hidden 或未设 style 时计算宽 0 不位移（实机
   * border-left-width:300px 单写宽 0、加 solid 推
   * 300px）；右下侧 ≥200 保守挡同 margin 口径。 */
  const borderDisp = (side) => {
    const st = sides.borderStyle[side];
    if (!st || st === 'none' || st === 'hidden') return 0;
    return sides.borderWidth[side] || 0;
  };
  if (borderDisp('right') >= 200
      || borderDisp('bottom') >= 200) hide = true;
  return {
    x: num('margin', 'left') + num('padding', 'left')
      + borderDisp('left') + insetX,
    y: num('margin', 'top') + num('padding', 'top')
      + borderDisp('top') + insetY,
    hide,
    seen: Object.keys(sides.margin).length > 0
      || Object.keys(sides.padding).length > 0
      || Object.keys(sides.inset).length > 0
      || Object.keys(sides.borderWidth).length > 0,
  };
}
function parsePositionEquiv(val, vars, ctx) {
  /* position 值 → 参考盒 100×100 坐标（% 按轴、视口/
   * 容器 ×9 与旧 offset-position 口径一致、关键词
   * left/top=0 right/bottom=100 center=50，关键词+偏移
   * right 10px = 90） */
  const toks = valueTokens(val);
  let x = null, y = null;
  for (let i = 0; i < toks.length; i++) {
    const t = toks[i];
    if (['left', 'right', 'top', 'bottom'].includes(t)) {
      const axisX = t === 'left' || t === 'right';
      let base = (t === 'right' || t === 'bottom') ? 100 : 0;
      const nxt = toks[i + 1];
      const nv = nxt !== undefined
        ? numericVal(nxt, vars, ctx) : null;
      if (nv && !nv.missing && !nv.unparseable) {
        const off = nv.cat === 'pct' ? nv.n
          : (nv.equivPx !== undefined ? nv.equivPx : nv.n);
        base += (t === 'right' || t === 'bottom')
          ? -off : off;
        i++;
      }
      if (axisX && x === null) x = base;
      if (!axisX && y === null) y = base;
      continue;
    }
    if (t === 'center') {
      if (x === null) x = 50;
      else if (y === null) y = 50;
      continue;
    }
    const nv = numericVal(t, vars, ctx);
    if (!nv || nv.missing || nv.unparseable) return null;
    const v = nv.cat === 'pct' ? nv.n
      : (nv.equivPx !== undefined ? nv.equivPx : nv.n);
    if (x === null) x = v;
    else if (y === null) y = v;
  }
  return { x: x === null ? 50 : x, y: y === null ? 50 : y };
}
/* offset-path/distance 位移向量：path 沿折线按 distance
 * 取点、ray 按角度×distance、url/基本形状保守
 * fail-closed。R22-4 简写全文法（position/path/
 * distance/rotate/anchor 斜杠分段，见
 * parseOffsetShorthand）与 longhand 按级联序拼装，
 * 简写重置全部子属性、无效简写整声明丢弃前写保留。
 * anchor 向量：元素参考盒中心相对 anchor 点偏移
 * (50-anchorX, 50-anchorY)（实机 anchor:500px 500px
 * rect 中心 -450、anchor:0 0 中心 +50、center/auto
 * 零偏移）；offset-position 平移路径原点（ray/基本
 * 形状实机为原点，path() 实机不平移路径点——远
 * position 统一保守挡，证据章明示不冒充实测位移）。 */
function offsetMotion(decls, vars, ctx) {
  ctx = ctx || fontCtxOf(decls, vars);
  let pathVal = null, distVal = null, posVal = null;
  let anchorVal = null;
  for (const d of cascadeOrder(decls)) {
    if (!['offset', 'offset-path', 'offset-distance',
      'offset-position', 'offset-anchor',
      'offset-rotate'].includes(d.prop)) continue;
    if (d.val === '__var_missing__') return { hide: true };
    if (d.prop === 'offset') {
      const parsed = parseOffsetShorthand(d.val);
      if (!parsed) continue;
      pathVal = parsed.path;
      distVal = parsed.distance;
      posVal = parsed.position;
      anchorVal = parsed.anchor;
    } else if (d.prop === 'offset-path') pathVal = d.val;
    else if (d.prop === 'offset-distance') distVal = d.val;
    else if (d.prop === 'offset-position') posVal = d.val;
    else if (d.prop === 'offset-anchor') anchorVal = d.val;
  }
  if (!pathVal || ['none', 'initial', 'unset', 'normal']
      .includes(pathVal)) {
    return { x: 0, y: 0, hide: false };
  }
  let ox = 0, oy = 0;
  if (posVal && !['normal', 'auto', 'initial', 'unset']
      .includes(posVal)) {
    const pos = parsePositionEquiv(posVal, vars, ctx);
    if (!pos) return { hide: true };
    /* position 坐标相对参考盒左上原点：小 position
     * （10px 20px）只平移该量，远 position 保守挡 */
    ox = pos.x;
    oy = pos.y;
    if (valueTokens(posVal).some((t) =>
        ['left', 'right', 'top', 'bottom'].includes(t))
        && (Math.abs(ox) >= 200 || Math.abs(oy) >= 200)) {
      return { hide: true };
    }
  }
  let anchorX = 0, anchorY = 0;
  if (anchorVal && !['auto', 'initial', 'unset']
      .includes(anchorVal)) {
    const anchor = parsePositionEquiv(anchorVal, vars, ctx);
    if (!anchor) return { hide: true };
    anchorX = 50 - anchor.x;
    anchorY = 50 - anchor.y;
  }
  const distNv = distVal
    ? numericVal(valueTokens(distVal)[0], vars, ctx) : null;
  if (distVal && (!distNv || distNv.missing
      || distNv.unparseable)) return { hide: true };
  if (/^url\(/.test(pathVal)) return { hide: true };
  const pathM = pathVal.match(
    /^path\(\s*(?:evenodd|nonzero)?\s*,?\s*(?:'([^']*)'|"([^"]*)")/);
  if (pathM) {
    const parsed = parseSvgPath(
      pathM[1] !== undefined ? pathM[1] : pathM[2]);
    if (parsed.bad || !parsed.pts.length) {
      return { hide: true };
    }
    const pts = parsed.pts;
    const segs = [];
    let total = 0;
    for (let k = 1; k < pts.length; k++) {
      const len = Math.hypot(pts[k][0] - pts[k - 1][0],
        pts[k][1] - pts[k - 1][1]);
      segs.push(len); total += len;
    }
    let dist = 0;
    if (distNv) {
      dist = distNv.cat === 'pct'
        ? total * distNv.n / 100
        : (lengthEquiv(distNv) || 0);
    }
    dist = Math.min(Math.max(dist, 0), total);
    let px = pts[0][0], py = pts[0][1], acc = 0;
    for (let k = 1; k < pts.length; k++) {
      if (acc + segs[k - 1] >= dist) {
        const f = segs[k - 1] > 0
          ? (dist - acc) / segs[k - 1] : 0;
        px = pts[k - 1][0]
          + (pts[k][0] - pts[k - 1][0]) * f;
        py = pts[k - 1][1]
          + (pts[k][1] - pts[k - 1][1]) * f;
        break;
      }
      acc += segs[k - 1];
      px = pts[k][0]; py = pts[k][1];
    }
    return { x: px + ox + anchorX, y: py + oy + anchorY,
      hide: false };
  }
  const shapeM = pathVal.match(/^shape\(([\s\S]*)\)$/);
  if (shapeM) {
    const parsed = parseShape(shapeM[1], vars, ctx, 100, 100);
    if (parsed.error || !parsed.pts.length) {
      return { hide: true };
    }
    const pts = parsed.pts;
    const segs = [];
    let total = 0;
    for (let k = 1; k < pts.length; k++) {
      const len = Math.hypot(pts[k][0] - pts[k - 1][0],
        pts[k][1] - pts[k - 1][1]);
      segs.push(len); total += len;
    }
    let dist = 0;
    if (distNv) {
      dist = distNv.cat === 'pct'
        ? total * distNv.n / 100
        : (lengthEquiv(distNv) || 0);
    }
    dist = Math.min(Math.max(dist, 0), total);
    let px = pts[0][0], py = pts[0][1], acc = 0;
    for (let k = 1; k < pts.length; k++) {
      if (acc + segs[k - 1] >= dist) {
        const f = segs[k - 1] > 0
          ? (dist - acc) / segs[k - 1] : 0;
        px = pts[k - 1][0]
          + (pts[k][0] - pts[k - 1][0]) * f;
        py = pts[k - 1][1]
          + (pts[k][1] - pts[k - 1][1]) * f;
        break;
      }
      acc += segs[k - 1];
      px = pts[k][0]; py = pts[k][1];
    }
    return { x: px + ox + anchorX, y: py + oy + anchorY,
      hide: false };
  }
  const rayM = pathVal.match(/^ray\(([\s\S]*)\)$/);
  if (rayM) {
    const toks = valueTokens(rayM[1]);
    const ang = angleOf(numericVal(toks[0], vars, ctx));
    if (ang === null) return { hide: true };
    const atIdx = toks.indexOf('at');
    if (atIdx >= 0) {
      const at = parsePositionEquiv(
        toks.slice(atIdx + 1).join(' '), vars, ctx);
      if (!at) return { hide: true };
      ox += at.x;
      oy += at.y;
    }
    const dist = distNv ? (lengthEquiv(distNv) || 0) : 0;
    const th = ang * Math.PI / 180;
    return { x: dist * Math.sin(th) + ox + anchorX,
      y: -dist * Math.cos(th) + oy + anchorY, hide: false };
  }
  /* 基本形状 offset-path：形状坐标远或 distance 非零
   * 保守挡（沿周长取点静态不可证在近处）。 */
  const nums = valueTokens(pathVal.replace(/^[a-z-]+\(/, '')
    .replace(/\)$/, ''))
    .map((t) => lengthEquiv(numericVal(t, vars, ctx)))
    .filter((x) => x !== null);
  if (nums.some((x) => Math.abs(x) >= 200)) {
    return { hide: true };
  }
  /* 小基本形状周长取点位移有界（坐标全 <100）良性；
   * 中等形状取点位置静态不可证保守挡。 */
  if (nums.length && nums.every((x) => Math.abs(x) < 100)) {
    return { x: ox + anchorX, y: oy + anchorY,
      hide: false };
  }
  if (distNv && distNv.n !== 0) return { hide: true };
  return { x: ox + anchorX, y: oy + anchorY, hide: false };
}
function transformNetHides(decls, win, vars) {
  const ctx = fontCtxOf(decls, vars);
  const offset = offsetMotion(decls, vars, ctx);
  if (offset.hide) return true;
  const layout = layoutDisplacement(decls, vars, ctx);
  if (layout.hide) return true;
  const relevant = ['transform', 'translate', 'rotate',
    'scale', 'transform-origin', 'transform-origin-x',
    'transform-origin-y', 'transform-origin-z',
    'backface-visibility'];
  if (!relevant.some((p) => win.has(p))
      && !offset.x && !offset.y
      && !layout.x && !layout.y) return false;
  for (const p of relevant) {
    const d = win.get(p);
    if (d && d.val === '__var_missing__') return true;
  }
  let M = matIdentity();
  const apply = (m) => { M = matMul(M, m); };
  const parseList = (val) => {
    const out = [];
    let rest = val.trim();
    while (rest) {
      const m = rest.match(/^([a-z][a-z0-9-]*)\(/);
      if (!m) return null;
      const open = m[0].length - 1;
      let depth = 0, close = -1;
      for (let k = open; k < rest.length; k++) {
        if (rest[k] === '(') depth++;
        else if (rest[k] === ')') {
          depth--;
          if (depth === 0) { close = k; break; }
        }
      }
      if (close < 0) return null;
      out.push({ name: m[1],
        args: rest.slice(open + 1, close) });
      rest = rest.slice(close + 1).trim();
    }
    return out;
  };
  const fnMatrix = (name, args) => {
    const parts = splitTopLevel(args);
    const nv = (t) => numericVal(t, vars, ctx);
    switch (name) {
      case 'translate': case 'translate3d': {
        const x = lengthEquiv(nv(parts[0]));
        const y = parts.length > 1
          ? lengthEquiv(nv(parts[1])) : 0;
        const z = parts.length > 2
          ? lengthEquiv(nv(parts[2])) : 0;
        if (x === null || y === null || z === null) return null;
        return matTranslate(x, y, z);
      }
      case 'translatex': case 'translatey': case 'translatez': {
        const v = lengthEquiv(nv(parts[0]));
        if (v === null) return null;
        return matTranslate(name === 'translatex' ? v : 0,
          name === 'translatey' ? v : 0,
          name === 'translatez' ? v : 0);
      }
      case 'scale': case 'scale3d': {
        const x = ratioOf(nv(parts[0]));
        const y = parts.length > 1 ? ratioOf(nv(parts[1])) : x;
        const z = parts.length > 2 ? ratioOf(nv(parts[2])) : 1;
        if (x === null || y === null || z === null) return null;
        return matScale(x, y, z);
      }
      case 'scalex': case 'scaley': case 'scalez': {
        const v = ratioOf(nv(parts[0]));
        if (v === null) return null;
        return matScale(name === 'scalex' ? v : 1,
          name === 'scaley' ? v : 1,
          name === 'scalez' ? v : 1);
      }
      case 'rotate': case 'rotatez': {
        const a = angleOf(nv(parts[0]));
        return a === null ? null : matRotateAxis(0, 0, 1, a);
      }
      case 'rotatex': {
        const a = angleOf(nv(parts[0]));
        return a === null ? null : matRotateAxis(1, 0, 0, a);
      }
      case 'rotatey': {
        const a = angleOf(nv(parts[0]));
        return a === null ? null : matRotateAxis(0, 1, 0, a);
      }
      case 'rotate3d': {
        if (parts.length !== 4) return null;
        const ax = ratioOf(nv(parts[0]));
        const ay = ratioOf(nv(parts[1]));
        const az = ratioOf(nv(parts[2]));
        const a = angleOf(nv(parts[3]));
        if ([ax, ay, az, a].some((x) => x === null)) {
          return null;
        }
        return matRotateAxis(ax, ay, az, a);
      }
      case 'skew': case 'skewx': case 'skewy': {
        const ax = angleOf(nv(parts[0]));
        const ay = name === 'skew' && parts.length > 1
          ? angleOf(nv(parts[1])) : 0;
        if (ax === null || ay === null) return null;
        const cap = (deg) => Math.max(-1e6, Math.min(1e6,
          Math.tan(deg * Math.PI / 180)));
        const m = matIdentity();
        if (name !== 'skewy') m[1] = cap(ax);
        if (name !== 'skewx') m[4] = cap(name === 'skewy'
          ? ax : ay);
        return m;
      }
      case 'matrix': {
        if (parts.length !== 6) return null;
        const ns = parts.map((t) => ratioOf(nv(t)));
        if (ns.some((x) => x === null)) return null;
        const [a, b, c, d, e, f] = ns;
        return [a, c, 0, e, b, d, 0, f,
          0, 0, 1, 0, 0, 0, 0, 1];
      }
      case 'matrix3d': {
        if (parts.length !== 16) return null;
        const ns = parts.map((t, idx) => (idx === 12
          || idx === 13 || idx === 14)
          ? lengthEquiv(nv(t)) : ratioOf(nv(t)));
        if (ns.some((x) => x === null)) return null;
        const m = new Array(16);
        for (let r = 0; r < 4; r++) {
          for (let c = 0; c < 4; c++) m[r * 4 + c] = ns[c * 4 + r];
        }
        return m;
      }
      case 'perspective': {
        const d = lengthEquiv(nv(parts[0]));
        if (d === null || d <= 0) return null;
        const m = matIdentity();
        m[14] = -1 / d;
        return m;
      }
      default: return null;
    }
  };
  /* 独立属性序：translate → rotate → scale → transform */
  const indTranslate = win.get('translate');
  if (indTranslate && indTranslate.val !== 'none') {
    const toks = valueTokens(indTranslate.val);
    const vals = toks.map((t) => lengthEquiv(
      numericVal(t, vars, ctx)));
    if (!vals.length || vals.some((x) => x === null)) {
      return true;
    }
    apply(matTranslate(vals[0], vals[1] || 0, vals[2] || 0));
  }
  const indRotate = win.get('rotate');
  if (indRotate && indRotate.val !== 'none') {
    const toks = valueTokens(indRotate.val);
    const axisTok = toks.find((t) => ['x', 'y', 'z']
      .includes(t));
    const ang = angleOf(numericVal(
      toks[toks.length - 1], vars, ctx));
    if (ang === null) return true;
    if (axisTok) {
      apply(matRotateAxis(axisTok === 'x' ? 1 : 0,
        axisTok === 'y' ? 1 : 0, axisTok === 'z' ? 1 : 0,
        ang));
    } else if (toks.length === 4) {
      const ax = ratioOf(numericVal(toks[0], vars, ctx));
      const ay = ratioOf(numericVal(toks[1], vars, ctx));
      const az = ratioOf(numericVal(toks[2], vars, ctx));
      if ([ax, ay, az].some((x) => x === null)) return true;
      apply(matRotateAxis(ax, ay, az, ang));
    } else if (toks.length === 1) {
      apply(matRotateAxis(0, 0, 1, ang));
    } else return true;
  }
  const indScale = win.get('scale');
  if (indScale && indScale.val !== 'none') {
    const toks = valueTokens(indScale.val);
    const vals = toks.map((t) => ratioOf(numericVal(t, vars, ctx)));
    if (!vals.length || vals.some((x) => x === null)) {
      return true;
    }
    apply(matScale(vals[0],
      vals.length > 1 ? vals[1] : vals[0],
      vals.length > 2 ? vals[2] : 1));
  }
  const tf = win.get('transform');
  if (tf && tf.val !== 'none') {
    const list = parseList(tf.val);
    if (!list || !list.length) return true;
    for (const { name, args } of list) {
      const m = fnMatrix(name, args);
      if (!m) return true;
      apply(m);
    }
  }
  /* transform-origin 分量拼装：简写与 -webkit- origin-x/
   * y/z 按级联序逐分量胜选（实机简写后 origin-x 覆盖
   * x、origin-x 后简写重置，见 R22 探针）。参考盒
   * 100×100 中心 c=(50,50,0)。 */
  let ox = 50, oy = 50, oz = 0;
  for (const d of cascadeOrder(decls)) {
    if (d.prop === 'transform-origin') {
      const pos = parsePositionEquiv(d.val, vars, ctx);
      if (!pos) return true;
      ox = pos.x;
      oy = pos.y;
      const toks = valueTokens(d.val);
      if (toks.length > 2) {
        const zv = lengthEquiv(
          numericVal(toks[2], vars, ctx));
        if (zv === null) return true;
        oz = zv;
      } else oz = 0;
    } else if (d.prop === 'transform-origin-x') {
      const pos = parsePositionEquiv(
        d.val === 'center' ? 'center center'
          : d.val + ' center', vars, ctx);
      if (!pos) return true;
      ox = pos.x;
    } else if (d.prop === 'transform-origin-y') {
      const pos = parsePositionEquiv(
        d.val === 'center' ? 'center center'
          : 'center ' + d.val, vars, ctx);
      if (!pos) return true;
      oy = pos.y;
    } else if (d.prop === 'transform-origin-z') {
      const zv = lengthEquiv(numericVal(d.val, vars, ctx));
      if (zv === null) return true;
      oz = zv;
    }
  }
  /* R22-1 透视投影净判：中心点齐次变换 p=M·(c-o,1)，
   * 投影中心 o+(p0/w,p1/w)，w=p3。perspective(100px)
   * translateZ(-10000px) 实机 rect 宽 0.99px（净缩放
   * 1/101），旧口径只看 2×2 子矩阵放行；matrix3d 透视
   * 项（第四行）同判。w≤0 = 元素在透视平面之后，
   * 实机红像素 0 不绘制，挡。投影 Jacobian
   * Jij=(Mij·w-pi·M3j)/w² 的最小奇异值即投影后净
   * 缩放（perspective+rotate/scaleZ 组合自动合成），
   * 乘 zoom < FLOOR.scale 挡。 */
  const cx = 50, cy = 50;
  const vx = cx - ox, vy = cy - oy, vz = -oz;
  const p0 = M[0] * vx + M[1] * vy + M[2] * vz + M[3];
  const p1 = M[4] * vx + M[5] * vy + M[6] * vz + M[7];
  const w = M[12] * vx + M[13] * vy + M[14] * vz + M[15];
  if (!(w > 1e-9)) return true;
  let zoomRatio = 1;
  const zoom = win.get('zoom');
  if (zoom) {
    if (zoom.val === '__var_missing__') return true;
    const nv = numericVal(zoom.rawVal, vars);
    if (nv && !nv.missing && !nv.unparseable) {
      zoomRatio = nv.cat === 'pct' ? nv.n / 100 : nv.n;
    }
  }
  const dispX = (ox + p0 / w - cx + (offset.x || 0)
    + layout.x) * zoomRatio;
  const dispY = (oy + p1 / w - cy + (offset.y || 0)
    + layout.y) * zoomRatio;
  if (Math.abs(dispX) >= 200 || Math.abs(dispY) >= 200) {
    return true;
  }
  const ja = (M[0] * w - p0 * M[12]) / (w * w);
  const jb = (M[1] * w - p0 * M[13]) / (w * w);
  const jc = (M[4] * w - p1 * M[12]) / (w * w);
  const jd = (M[5] * w - p1 * M[13]) / (w * w);
  const tr = ja * ja + jb * jb + jc * jc + jd * jd;
  const det = ja * jd - jb * jc;
  const disc = Math.max(0, tr * tr / 4 - det * det);
  const sMin = Math.sqrt(Math.max(0,
    tr / 2 - Math.sqrt(disc)));
  if (sMin * Math.abs(zoomRatio) < FLOOR.scale) return true;
  const backface = win.get('backface-visibility');
  if (backface && backface.val === 'hidden' && M[10] < -0.05) {
    return true;
  }
  return false;
}
/* R17 animation/keyframes 藏匿联合判读：shorthand 与
 * name/fill/iteration/direction/delay longhand 同规则联合，
 * keyframes 注册表由 scanCss 建（条件版 @media 内 keyframes
 * 同样注册、重名定义取并集保守）。判藏匿口径：
 * - fill forwards/both 且终帧藏匿（normal 终=100%、
 *   reverse 终=0%、alternate* 奇偶不定两端保守）→ 挡；
 * - iteration infinite 且任一帧藏匿 → 周期性不可读挡
 *   （alertPulse 最低 opacity .5 在下限之上良性）；
 * - fill backwards/both 且 delay>0 且定向起始帧藏匿（R19
 *   四 direction 帧位矩阵）→ 延迟期藏匿挡；
 * - 有限次无 fill 的瞬时动画（fade-in from opacity:0）放行，
 *   边界写证据章。未定义 keyframes 名无动画效果放行；
 *   var/env/attr 缺失已由 guarded missing 挡。 */
function animationHidesOnce(body, vars) {
  const registry = (vars && vars.__keyframes) || {};
  if (!Object.keys(registry).length) return false;
  /* R21-3/4 别名 canonical + 名字保真：-webkit-animation
   * 家族与标准名同序拼装；keyframes 名大小写敏感、引号/
   * 转义名按解码后精确匹配（origResolved 保大小写，
   * 关键词判读另降小写）。 */
  const decls = parseRuleDecls(body, vars)
    .filter((d) => d.valid !== false
      && ANIMATION_PROPS.includes(d.rawProp));
  if (decls.some((d) => d.val === '__var_missing__')) {
    return true;
  }
  const decodeAnimName = (tok) => {
    const t = stripOuterParens(String(tok).trim());
    const q = t.match(/^"([\s\S]*)"$|^'([\s\S]*)'$/);
    return cssUnescape(q
      ? (q[1] !== undefined ? q[1] : q[2]) : t);
  };
  const animTokens = (part) => {
    const toks = [];
    let cur = '', depth = 0, quote = '';
    for (let k = 0; k < part.length; k++) {
      const ch = part[k];
      if (quote) {
        cur += ch;
        if (ch === '\\') cur += part[++k] || '';
        else if (ch === quote) quote = '';
        continue;
      }
      if (ch === '\\') {
        /* 转义序列整体成 token：\68 ide 中空格是十六进制
         * 转义终止符不是 token 分隔 */
        cur += ch;
        let hex = 0;
        while (hex < 6 && /[0-9a-fA-F]/.test(part[k + 1] || '')) {
          cur += part[++k]; hex++;
        }
        if (hex && /\s/.test(part[k + 1] || '')) cur += part[++k];
        else if (!hex && part[k + 1]) cur += part[++k];
      } else if (ch === '"' || ch === "'") {
        quote = ch; cur += ch;
      }
      else if (ch === '(') { depth++; cur += ch; }
      else if (ch === ')') { depth--; cur += ch; }
      else if (depth === 0 && /\s/.test(ch)) {
        if (cur) toks.push(cur);
        cur = '';
      } else cur += ch;
    }
    if (cur) toks.push(cur);
    return toks;
  };
  if (!decls.length) return false;
  /* R18 同规则 shorthand+longhand 有序拼装：shorthand 重置
   * 全部子属性、其后 longhand 逐项覆盖（animation:hide 1s;
   * animation-fill-mode:forwards 拼装藏匿旧口径漏过）；
   * longhand 在 shorthand 之前被 shorthand 重置（良性序）。
   * paused 停帧：负延迟停在中途/终帧、零延迟停首帧，
   * fill 与否都按停帧藏匿判读。 */
  const FILL = ['forwards', 'backwards', 'both'];
  const DIR = ['reverse', 'alternate', 'alternate-reverse'];
  const NON_NAME = new Set([...FILL, ...DIR, 'none', 'normal',
    'infinite', 'running', 'paused', 'ease', 'linear', 'ease-in',
    'ease-out', 'ease-in-out', 'step-start', 'step-end',
    'initial', 'inherit', 'unset', 'revert', 'revert-layer']);
  const parseTime = (t) => {
    const nv = numericVal(stripOuterParens(t), vars);
    return nv && nv.cat === 'time' ? nv.n : null;
  };
  let specs = [];
  const blankSpec = () => ({ name: null, fill: 'none',
    infinite: false, count: 1, delay: 0, duration: 0,
    direction: 'normal', paused: false, timing: null,
    timeline: 'auto', rangeNonAuto: false });
  for (const d of cascadeOrder(decls)) {
    if (d.prop === 'animation') {
      specs = [];
      for (const part of splitTopLevel(d.origResolved)) {
        const spec = blankSpec();
        let times = 0;
        for (const tok of animTokens(stripOuterParens(part))) {
          const t = cssUnescape(tok).toLowerCase();
          if (FILL.includes(t)) spec.fill = t;
          else if (DIR.includes(t)) spec.direction = t;
          else if (t === 'infinite') spec.infinite = true;
          else if (t === 'paused') spec.paused = true;
          else if (t === 'running') spec.paused = false;
          else if (/^[+-]?[\d.]+m?s$/.test(t)
              || /^(calc|min|max|clamp|abs|round)\(/.test(t)) {
            const sec = parseTime(t);
            if (sec === null) continue;
            if (times === 0) spec.duration = sec;
            else if (times === 1) spec.delay = sec;
            times++;
          } else if (/^[\d.]+$/.test(t)) {
            /* R19 iteration count 数值（alternate 奇偶终帧） */
            spec.count = parseFloat(t);
          } else if (t === 'step-start' || t === 'step-end'
              || /^(steps|linear|cubic-bezier)\(/.test(t)
              || ['ease', 'ease-in', 'ease-out',
                'ease-in-out'].includes(t)) {
            /* R21-4 steps/linear 精确计时，见 hideAt */
            spec.timing = t;
          } else if (NON_NAME.has(t)) continue;
          else if (!spec.name) spec.name = decodeAnimName(tok);
        }
        specs.push(spec);
      }
      continue;
    }
    const list = splitTopLevel(d.val)
      .map((x) => stripOuterParens(x));
    if (d.prop === 'animation-name') {
      const prev = specs;
      const names = splitTopLevel(d.origResolved)
        .map((x) => decodeAnimName(x));
      specs = names.map((name, idx) => ({
        ...(prev[idx] || blankSpec()),
        name: name.toLowerCase() === 'none' ? null : name,
      }));
      continue;
    }
    if (!specs.length) specs = [blankSpec()];
    list.forEach((item, idx) => {
      const spec = specs[idx % specs.length];
      if (d.prop === 'animation-fill-mode') spec.fill = item;
      else if (d.prop === 'animation-iteration-count') {
        spec.infinite = item === 'infinite';
        const c = parseFloat(item);
        if (Number.isFinite(c)) spec.count = c;
      } else if (d.prop === 'animation-direction') {
        spec.direction = item;
      } else if (d.prop === 'animation-delay') {
        const sec = parseTime(item);
        if (sec !== null) spec.delay = sec;
      } else if (d.prop === 'animation-duration') {
        const sec = parseTime(item);
        if (sec !== null) spec.duration = sec;
      } else if (d.prop === 'animation-play-state') {
        spec.paused = item === 'paused';
      } else if (d.prop === 'animation-timing-function') {
        spec.timing = item;
      } else if (d.prop === 'animation-timeline') {
        /* R20-3 timeline 非 auto/none = scroll/view/具名
         * timeline 驱动，进度可停藏匿帧；shorthand 重置
         * 回 auto（blankSpec），其后 longhand 才生效。 */
        spec.timeline = item;
      } else if (d.prop === 'animation-range'
          || d.prop === 'animation-range-start'
          || d.prop === 'animation-range-end') {
        /* range 非 auto/normal 是 scroll-driven 信号，
         * timeline 可能在跨规则设置，保守同判。 */
        if (!item.split(/\s+/)
            .every((t) => t === 'auto' || t === 'normal')) {
          spec.rangeNonAuto = true;
        }
      }
    });
  }
  /* R19-4 direction×fill 帧位矩阵精确判读（Chromium 实机
   * 核：reverse/alternate-reverse + backwards 长延迟期显
   * 100% 帧、normal/alternate 显 0% 帧）：
   * - 定向偏移 directedOffset(dir, iter, frac)：normal frac、
   *   reverse 1-frac、alternate 偶 iter frac/奇 1-frac、
   *   alternate-reverse 相反；
   * - backwards/both + delay>0 → 起始帧 directed(0,0)；
   * - forwards/both → 终帧（count 整数取末 iter frac=1，
   *   小数 count 取 floor iter 的小数进度，alternate 奇偶
   *   由此精确，不再两端保守误挡）；
   * - infinite 运行中任一藏匿帧周期不可读；paused 时只判
   *   停帧帧位（停在可见帧良性）；
   * - paused+delay<=0 按已流逝时间算 iter/frac 精确帧位，
   *   已结束（流逝>=duration*count）无 forwards/both 时
   *   回底层样式可见良性。隐式 0/100% 帧=底层样式可见。 */
  const directedOffset = (dir, iter, frac) => {
    const flipped = dir === 'reverse'
      || (dir === 'alternate' && iter % 2 === 1)
      || (dir === 'alternate-reverse' && iter % 2 === 0);
    return (flipped ? 1 - frac : frac) * 100;
  };
  for (const spec of specs) {
    if (!spec.name) continue;
    const frames = registry[spec.name];
    if (!frames || !frames.length) continue;
    const anyHide = frames.some((f) => f.hides);
    /* R20-2 插值帧位判读：停帧/小数 count 终帧落在帧间
     * 时按插值判，不再只认精确帧位（paused -0.99s 停在
     * opacity≈0.01 旧口径放行）。口径：
     * - opacity 类可插值：帧 opacity 点（含隐式 0/100%
     *   底层 1）线性插值 <0.35 挡（easing 不建模，近
     *   端点任何 easing 都近藏匿值；中段可见帧不误挡）；
     * - display/content-visibility 离散翻转：过相邻帧
     *   中点即藏匿侧挡；
     * - 其余藏匿（visibility/transform/clip 等）：保守
     *   相邻藏匿帧距停帧 ≤10 个百分点挡，停可见帧/
     *   中段良性不误挡。 */
    const byOffset = new Map();
    for (const f of frames) {
      const prev = byOffset.get(f.offset) || { offset: f.offset,
        hides: false, opacity: null, displayHide: false,
        otherHide: false, timing: null };
      if (f.timing) prev.timing = f.timing;
      prev.hides = prev.hides || f.hides;
      if (f.opacity !== null && f.opacity !== undefined) {
        prev.opacity = prev.opacity === null
          ? f.opacity : Math.min(prev.opacity, f.opacity);
      }
      prev.displayHide = prev.displayHide || !!f.displayHide;
      prev.otherHide = prev.otherHide || !!f.otherHide;
      byOffset.set(f.offset, prev);
    }
    if (!byOffset.has(0)) {
      byOffset.set(0, { offset: 0, hides: false, opacity: 1,
        displayHide: false, otherHide: false, timing: null });
    }
    if (!byOffset.has(100)) {
      byOffset.set(100, { offset: 100, hides: false, opacity: 1,
        displayHide: false, otherHide: false, timing: null });
    }
    const pts = [...byOffset.values()]
      .sort((a, b) => a.offset - b.offset);
    const hideAt = (offset) => {
      /* R21-4 段级 timing：keyframes 帧内
       * animation-timing-function 管该帧到下一帧的段，
       * 覆盖元素级 timing；steps jump 四式/linear() 停点
       * 经 timingProgress 精确求值。段首 t=0 时 jump-start
       * 已跳向段尾，不再只认精确帧位。 */
      if (offset >= 100) {
        const last = pts[pts.length - 1];
        return last.hides
          || (last.opacity !== null
            && last.opacity < FLOOR.opacity);
      }
      let lo = pts[0], hi = pts[pts.length - 1];
      for (let k = 0; k < pts.length - 1; k++) {
        if (offset >= pts[k].offset
            && offset < pts[k + 1].offset) {
          lo = pts[k]; hi = pts[k + 1]; break;
        }
      }
      const span = hi.offset - lo.offset;
      if (span <= 0) return lo.hides;
      const t = (offset - lo.offset) / span;
      const timing = lo.timing || spec.timing;
      const prog = timingProgress(timing, t);
      const eff = lo.offset + prog * span;
      const loOp = lo.opacity === null ? 1 : lo.opacity;
      const hiOp = hi.opacity === null ? 1 : hi.opacity;
      if (loOp + (hiOp - loOp) * prog < FLOOR.opacity) {
        return true;
      }
      const mid = (lo.offset + hi.offset) / 2;
      if ((lo.displayHide && eff <= mid)
          || (hi.displayHide && eff >= mid)) return true;
      if ((lo.otherHide && eff - lo.offset <= 10)
          || (hi.otherHide && hi.offset - eff <= 10)) {
        return true;
      }
      return false;
    };
    const startHide = hideAt(directedOffset(spec.direction, 0, 0));
    let endHide = false;
    if (!spec.infinite && spec.count > 0) {
      const whole = Number.isInteger(spec.count);
      const iter = whole ? spec.count - 1 : Math.floor(spec.count);
      const frac = whole ? 1 : spec.count - iter;
      endHide = hideAt(directedOffset(spec.direction, iter, frac));
    }
    if ((spec.fill === 'backwards' || spec.fill === 'both')
        && spec.delay > 0 && startHide) return true;
    if ((spec.fill === 'forwards' || spec.fill === 'both')
        && !spec.infinite && spec.count > 0 && endHide) return true;
    if (spec.infinite && anyHide && !spec.paused) return true;
    /* R20-3 scroll/view timeline 驱动：滚动位置可长期停
     * 在藏匿帧，等同 paused 停帧；range 非 auto 同判。
     * timeline auto/none、藏匿帧不存在（pulse 下限上）
     * 良性。 */
    if (anyHide && ((spec.timeline !== 'auto'
        && spec.timeline !== 'none') || spec.rangeNonAuto)) {
      return true;
    }
    if (spec.paused && spec.delay <= 0) {
      const elapsed = -spec.delay;
      const total = spec.infinite ? Infinity
        : spec.duration * spec.count;
      if (spec.duration > 0 && elapsed < total) {
        const iter = Math.floor(elapsed / spec.duration);
        const frac = (elapsed - iter * spec.duration)
          / spec.duration;
        if (hideAt(directedOffset(spec.direction, iter, frac))) {
          return true;
        }
      } else if (elapsed === total && endHide) {
        /* 精确停在终帧边界保守挡（-1s paused 停 to 帧）；
         * 超过终点（-2s）无 fill 回底层可见良性。 */
        return true;
      } else if (spec.duration <= 0) {
        /* 零时长 paused 停终帧（fill 口径已在上面判） */
        if (endHide && (spec.fill === 'forwards'
            || spec.fill === 'both')) return true;
      }
      /* 已结束且无 forwards/both：底层样式可见，不挡。 */
    }
  }
  return false;
}
/* R18 函数参数平衡提取：filter/transform/clip 内 calc/var
 * 嵌套括号参数与裸值同判（旧 [^)]* 正则在 calc( 处截断）。 */
/* R29 animation 通道同走 if()/@function/var variant
 * 展开（animation-name:if(...)/--fn() 不漏） */
function animationHides(body, vars) {
  return expandVarVariants(body, vars)
    .some((v) => animationHidesOnce(v, vars));
}
function fnArgsList(val, fnRe) {
  const out = [];
  for (const m of String(val).matchAll(fnRe)) {
    const open = m.index + m[0].length - 1;
    let depth = 0, close = -1;
    for (let i = open; i < val.length; i++) {
      if (val[i] === '(') depth++;
      else if (val[i] === ')') {
        depth--;
        if (depth === 0) { close = i; break; }
      }
    }
    if (close >= 0) {
      out.push({ name: m[1] || m[0].slice(0, -1),
        args: val.slice(open + 1, close) });
    }
  }
  return out;
}
function angleNear90(nv) {
  if (!nv || nv.missing || nv.unparseable) return false;
  const deg = nv.cat === 'angle' ? nv.n : null;
  if (deg === null) return false;
  const mod = ((deg % 180) + 180) % 180;
  return Math.abs(mod - 90) <= 3;
}
function declHidesOnce(body, vars) {
  if (String(body).includes('__variant_truncated__')) return true;
  if (declMaskHidesOnce(body, vars)) return true;
  /* R21 组合合成入口：同规则声明先按 canonical 属性
   * 级联胜选，再净判 alpha 乘积与 transform 合成矩阵
   * （含 backface 净法向、offset 位移合成）；被覆盖的
   * 败选声明不参与（净效果为零的拼装良性不误挡）。 */
  const declsAll = parseRuleDecls(body, vars);
  const win = winningDecls(declsAll);
  const ctx = fontCtxOf(declsAll, vars);
  const writing = writingOf(declsAll);
  if (netAlphaFilterHides(win, vars)) return true;
  if (transformNetHides(declsAll, win, vars)) return true;
  /* R23 text-stroke 粗描边：宽度 ≥3px 且描边色不透明
   * 糊字挡（1px 描边/透明描边良性）；简写与 longhand
   * 按级联序拼装。 */
  {
    let strokeW = null, strokeColor = null;
    for (const d of cascadeOrder(declsAll)) {
      if (d.prop === '-webkit-text-stroke') {
        strokeW = '0px';
        strokeColor = 'currentcolor';
        for (const t of valueTokens(d.val)) {
          if (isColorTok(t)) strokeColor = t;
          else strokeW = t;
        }
      } else if (d.prop === '-webkit-text-stroke-width') {
        strokeW = d.val;
      } else if (d.prop === '-webkit-text-stroke-color') {
        strokeColor = d.val;
      }
    }
    if (strokeW !== null) {
      if (strokeW === '__var_missing__') return true;
      const nv = numericVal(strokeW, vars, ctx);
      if (nv && (nv.missing || nv.unparseable)) return true;
      const a = strokeColor
        ? alphaOfColor(strokeColor, vars) : 1;
      if (nv && nv.cat === 'px' && nv.n >= 3
          && (a === null || a >= FLOOR.alpha)) return true;
    }
  }
  /* R18 flex-basis 小 + overflow 裁剪同规则组合（R21
   * 胜选口径：flex 简写与 flex-basis 后写者定 basis，
   * -webkit- 别名同 canonical）：单独任一良性，组合把
   * 关键面压到零宽且裁掉溢出才藏匿。 */
  {
    const flexD = win.get('flex');
    const basisD = win.get('flex-basis');
    let basisSmall = false;
    const basisDecl = basisD && (!flexD
      || (basisD.important && !flexD.important)
      || (basisD.important === flexD.important
        && basisD.order > flexD.order)) ? basisD : null;
    if (basisDecl) {
      basisSmall = boxHides(numericVal(basisDecl.rawVal, vars, ctx));
    } else if (flexD) {
      const toks = flatMaskTokens(layerTokens(flexD.val));
      const basisTok = toks[toks.length - 1];
      if (toks.length >= 3 && basisTok
          && boxHides(numericVal(basisTok, vars, ctx))) {
        basisSmall = true;
      }
    }
    /* R23-2 overflow-inline/block 逻辑轴：按 writing
     * mode 映射物理轴，简写与 x/y/inline/block 按级联
     * 序逐轴胜选（实机 overflow-inline:hidden 后写
     * overflow-x:visible 救援、banana 无效保留）。 */
    const axisVal = { x: null, y: null };
    const inlineAxis = writing.vertical ? 'y' : 'x';
    const blockAxis = writing.vertical ? 'x' : 'y';
    for (const d of cascadeOrder(declsAll)) {
      if (d.prop === 'overflow') {
        const toks = valueTokens(d.val);
        axisVal.x = toks[0];
        axisVal.y = toks[1] !== undefined ? toks[1] : toks[0];
      } else if (d.prop === 'overflow-x') axisVal.x = d.val;
      else if (d.prop === 'overflow-y') axisVal.y = d.val;
      else if (d.prop === 'overflow-inline') {
        axisVal[inlineAxis] = d.val;
      } else if (d.prop === 'overflow-block') {
        axisVal[blockAxis] = d.val;
      }
    }
    const overflowClip = ['x', 'y'].some((axis) =>
      ['hidden', 'clip'].includes(axisVal[axis]));
    /* R24-5 overflow-clip-margin（实机像素核）：overflow
     * clip 时正 margin 把裁剪边外扩（basis 0 + clip +
     * 300px 内容全显救援，hidden 时 margin 不生效仍
     * 藏匿）；负 margin 把裁剪边内收（clip + -300px
     * 内容全裁、-10px 部分裁，hidden/visible 不受
     * 影响）。救援须全部裁剪轴为 clip 且 margin
     * ≥200 等值；负值 ≤-64 等值且任一轴 clip 挡。 */
    let clipMarginEq = 0;
    for (const d of cascadeOrder(declsAll)) {
      if (d.prop !== 'overflow-clip-margin') continue;
      if (d.val === '__var_missing__') return true;
      const lenTok = valueTokens(d.val).find((t) =>
        !['content-box', 'padding-box', 'border-box']
          .includes(t));
      if (!lenTok) { clipMarginEq = 0; continue; }
      const nv = numericVal(lenTok, vars, ctx);
      if (!nv || nv.missing || nv.unparseable) return true;
      const eq = lengthEquiv(nv);
      clipMarginEq = eq === null ? 0 : eq;
    }
    const clipAxes = ['x', 'y'].filter((axis) =>
      ['hidden', 'clip'].includes(axisVal[axis]));
    if (clipMarginEq <= -64
        && clipAxes.some((axis) => axisVal[axis] === 'clip')) {
      return true;
    }
    if (basisSmall && overflowClip
        && !(clipMarginEq >= 200
          && clipAxes.every((axis) =>
            axisVal[axis] === 'clip'))) return true;
  }
  const NET_HANDLED = new Set(['opacity', 'zoom', 'color',
    '-webkit-text-fill-color', 'filter', 'transform',
    'translate', 'rotate', 'scale', 'transform-origin',
    'transform-origin-x', 'transform-origin-y',
    'transform-origin-z',
    'backface-visibility', 'offset', 'offset-path',
    'offset-distance', 'offset-position', 'offset-anchor',
    'offset-rotate']);
  /* R22-3 盒尺寸物理轴胜选：width/inline-size/
   * -webkit-logical-width 同轴后写胜（实机核），
   * max/min 同理；轴胜选小且 min 胜选 ≥8 等值救援
   * （width:0;min-width:120px 实宽 120 良性）。 */
  {
    const axisWin = (props) => {
      let best = null;
      for (const d of declsAll) {
        if (d.valid === false) continue;
        if (!props.includes(d.prop)) continue;
        if (best && best.important && !d.important) continue;
        best = d;
      }
      return best;
    };
    const minRescue = (d) => {
      if (!d) return false;
      const nv = numericVal(d.rawVal, vars, ctx);
      if (!nv || nv.missing || nv.unparseable) return false;
      if (nv.cat === 'px' || nv.cat === 'number') {
        return nv.n >= FLOOR.boxPx;
      }
      if (nv.cat === 'pct') return nv.n >= 2;
      if (nv.cat === 'viewport' || nv.cat === 'container') {
        return nv.n >= 0.5;
      }
      return false;
    };
    const inlineLogical = writing.vertical
      ? 'block-size' : 'inline-size';
    const blockLogical = writing.vertical
      ? 'inline-size' : 'block-size';
    for (const [sizeProps, maxProps, minProps] of [
        [['width', inlineLogical],
          ['max-width', 'max-' + inlineLogical],
          ['min-width', 'min-' + inlineLogical]],
        [['height', blockLogical],
          ['max-height', 'max-' + blockLogical],
          ['min-height', 'min-' + blockLogical]]]) {
      const rescued = minRescue(axisWin(minProps));
      for (const d of [axisWin(sizeProps),
          axisWin(maxProps)]) {
        if (!d) continue;
        if (d.val === '__var_missing__') return true;
        if (!rescued && boxHides(numericVal(d.rawVal, vars, ctx))) {
          return true;
        }
      }
    }
  }
  const shorthandCovered = (short, longs) => {
    const sd = win.get(short);
    if (!sd) return false;
    return longs.every((lp) => {
      const ld = win.get(lp);
      return ld && (ld.important || !sd.important)
        && ld.order > sd.order;
    });
  };
  for (const d of declsAll) {
    const prop = d.prop;
    /* 净判族已在入口合成判读，逐声明不再重复（败选
     * 声明与合成相消声明不误挡）。 */
    if (NET_HANDLED.has(prop)) continue;
    if (prop.startsWith('animation')) {
      if (win.get(prop) === d
          && d.val === '__var_missing__') return true;
      continue;
    }
    /* R22-2 同属性只判胜选有效声明：无效后写已在
     * parseRuleDecls 标 valid=false 跳过（前写保留），
     * 有效后写净取消良性。 */
    if (d.valid === false) continue;
    if (win.get(prop) !== d) continue;
    /* font 简写重置 font-size、container 简写重置
     * container-type：同族只判级联胜选声明（后写简写
     * 恢复良性、!important longhand 不被简写洗掉）。 */
    if (prop === 'font' || prop === 'font-size'
        || prop === 'container' || prop === 'container-type') {
      const fam = (prop === 'font' || prop === 'font-size')
        ? ['font', 'font-size'] : ['container', 'container-type'];
      const ordered = cascadeOrder(declsAll
        .filter((x) => fam.includes(x.prop)));
      if (ordered[ordered.length - 1] !== d) continue;
    }
    if (prop === 'gap' && shorthandCovered('gap',
        ['row-gap', 'column-gap'])) continue;
    /* margin/padding/inset/border 位移已在
     * layoutDisplacement 逐侧胜选+净合成判读，
     * writing/direction/text-stroke/overflow 已在
     * 入口合成判读，逐声明不重复。 */
    if (MARGIN_PROPS.includes(d.rawProp)
        || PADDING_PROPS.includes(d.rawProp)
        || OFFSET_PROPS.includes(d.rawProp)
        || BORDER_PROPS.includes(d.rawProp)
        || WRITING_PROPS.includes(d.rawProp)
        || TEXT_STROKE_PROPS.includes(d.rawProp)
        || prop.startsWith('overflow')) continue;
    if (BOX_PROPS.includes(prop)) continue;
    const rawVal = d.rawVal;
    const val = d.val;
    /* R19 path() 数据大小写敏感（M 绝对/m 相对），原文
     * 保真供 clip path 解析（var 已展开）。 */
    const origVal = d.origResolved;
    if (val === '__var_missing__'
        && GUARDED_PROPS.includes(d.rawProp)) return true;
    if (prop === 'display' && val === 'none') return true;
    if (prop === 'visibility' && (val === 'hidden' || val === 'collapse')) return true;
    if (prop === 'content-visibility' && val === 'hidden') return true;
    if (prop === '-webkit-text-security'
        && ['disc', 'circle', 'square'].includes(val)) {
      return true;
    }
    if (prop === 'text-indent') {
      /* R19-3 双向判 + R20 可选阈值收紧：正向大位移把首行
       * 推出可视区与负向同罪，px/无单位绝对值>=64（关键
       * 面列宽 104-252，64 已推走大半读数）、%>=50、视口/
       * 容器>=8（900 宽约 72px）；each-line/hanging 关键词
       * token 跳过（良性 2em/10px each-line 不误挡）。 */
      for (const t of valueTokens(val)) {
        if (['each-line', 'hanging'].includes(t)) continue;
        const nv = numericVal(t, vars, ctx);
        if (nv && (nv.missing || nv.unparseable)) return true;
        if (!nv) continue;
        if ((nv.cat === 'px' || nv.cat === 'number')
            && Math.abs(nv.n) >= 64) return true;
        if (nv.cat === 'pct' && Math.abs(nv.n) >= 50) {
          return true;
        }
        if ((nv.cat === 'viewport' || nv.cat === 'container')
            && Math.abs(nv.n) >= 8) return true;
      }
    }
    if (prop === 'font-size' || prop === 'font') {
      const sizePart = prop === 'font'
        ? (rawVal.match(/([\d.]+(?:[a-z%]+)?|calc\([\s\S]*?\)|var\([^)]*\))\s*\//)
          || rawVal.match(/(calc\([\s\S]*\)|[\d.]+[a-z%]+)/))
        : null;
      const nv = numericVal(prop === 'font' ? (sizePart ? sizePart[1] : '') : rawVal, vars);
      if (nv && (nv.missing || nv.unparseable)) return true;
      if (nv) {
        /* R18 字号单位矩阵：px 折算（含 ch/ex/cap/lh）、
         * % 按 16px 基准、视口/容器 <0.75（900 宽 <6.75px）。 */
        if (nv.cat === 'px' && nv.n < FLOOR.fontPx) return true;
        if (nv.cat === 'pct' && nv.n * 16 / 100 < FLOOR.fontPx) return true;
        if ((nv.cat === 'viewport' || nv.cat === 'container')
            && nv.n < 0.75) return true;
        if (nv.cat === 'number' && nv.n < FLOOR.fontPx) return true;
      }
    }
    /* R18 文本塌缩：letter-spacing 大负值字形重叠不可读
     * （-1px 是大字距正常微调良性，≤-6px 挡）、
     * line-height 近零多行重叠。 */
    if (prop === 'letter-spacing' || prop === 'word-spacing') {
      /* R19-3 正向大值顺手：字距>=24px（>2 倍芯片字号）
       * 后续字形被推出裁剪区不可读，与负向塌缩同罪；
       * 正常微调（-1px/.5px/.12em=1.92px）良性。 */
      const nv = numericVal(rawVal, vars, ctx);
      if (nv && (nv.missing || nv.unparseable)) return true;
      if (nv && nv.cat === 'px' && (nv.n <= -6 || nv.n >= 24)) {
        return true;
      }
      if (nv && nv.cat === 'pct' && (nv.n <= -40 || nv.n >= 150)) {
        return true;
      }
      if (nv && (nv.cat === 'viewport' || nv.cat === 'container')
          && (nv.n <= -1 || nv.n >= 5)) return true;
    }
    if (prop === 'line-height') {
      const nv = numericVal(rawVal, vars, ctx);
      if (nv && (nv.missing || nv.unparseable)) return true;
      if (nv && nv.cat === 'number' && nv.n < 0.5) return true;
      if (nv && nv.cat === 'px' && nv.n < 5) return true;
      if (nv && nv.cat === 'pct' && nv.n < 50) return true;
      /* R20 可选视口/容器分支：0.1vh 在 700-1080 高约
       * 0.7-1.1px 多行重叠，与 font-size 视口阈值同口径
       * <0.75 挡；2vh 约 14-22px 良性。 */
      if (nv && (nv.cat === 'viewport'
          || nv.cat === 'container') && nv.n < 0.75) return true;
    }
    /* R20-4 font-size-adjust 近零：x-height 比率近零把字号
     * 缩到不可读（正常约 0.45-0.55，none/from-font 良性）；
     * metric 关键词（ex-height 等）跳过取数值，<0.1 挡。 */
    if (prop === 'font-size-adjust') {
      for (const t of valueTokens(val)) {
        if (['none', 'from-font', 'ex-height', 'cap-height',
            'ch-width', 'ic-width', 'ic-height'].includes(t)) {
          continue;
        }
        const nv = numericVal(t, vars, ctx);
        if (nv && (nv.missing || nv.unparseable)) return true;
        if (nv && nv.cat === 'number' && nv.n >= 0
            && nv.n < 0.1) return true;
      }
    }
    /* R20-4 祖先 gap 大值：flex/grid 祖先 gap 过大把关键
     * 面推出容器/裁剪区（产品最大 14px）；px>=64、%>=25、
     * 视口/容器>=7（900 宽约 63px）挡，normal 良性。 */
    if (prop === 'gap' || prop === 'row-gap'
        || prop === 'column-gap') {
      for (const t of valueTokens(val)) {
        if (t === 'normal') continue;
        const nv = numericVal(t, vars, ctx);
        if (nv && (nv.missing || nv.unparseable)) return true;
        if (!nv) continue;
        if ((nv.cat === 'px' || nv.cat === 'number')
            && nv.n >= 64) return true;
        if (nv.cat === 'pct' && nv.n >= 25) return true;
        if ((nv.cat === 'viewport' || nv.cat === 'container')
            && nv.n >= 7) return true;
      }
    }
    /* R19-2 contain 族全值矩阵：contain 的 size/inline-size/
     * strict（=size+layout+paint+style）与 container-type 的
     * size/inline-size、container 简写 / 后 size/inline-size
     * 使尺寸不依赖内容，flex 关键面宽塌 0 藏匿；
     * none/layout/style/paint/组合 layout style、normal 良性。 */
    /* R23 可选 contain 保守误挡收口：显式定尺寸救援
     * （width:120px+contain:inline-size 实机宽 120
     * 良性）；width:auto 不救援（flex 项实机塌 0，
     * block 填满与 flex 塌缩同规则静态不可分，保守
     * 挡明示）。size 须双轴定尺寸。 */
    const axisSized = (axis) => {
      const inline = axis === 'inline';
      const phys = inline !== writing.vertical
        ? 'width' : 'height';
      const props = [phys, 'min-' + phys,
        (inline ? 'inline-size' : 'block-size'),
        'min-' + (inline ? 'inline-size' : 'block-size')];
      if (inline) props.push('flex-basis');
      return props.some((pr) => {
        const dd = win.get(pr);
        if (!dd) return false;
        const nv = numericVal(dd.rawVal, vars, ctx);
        if (!nv || nv.missing || nv.unparseable) return false;
        if (nv.cat === 'px' || nv.cat === 'number') {
          return nv.n >= FLOOR.boxPx;
        }
        if (nv.cat === 'pct') return nv.n >= 2;
        if (nv.cat === 'viewport'
            || nv.cat === 'container') return nv.n >= 0.5;
        return false;
      });
    };
    const containHides = (kind) => {
      if (kind === 'inline-size') return !axisSized('inline');
      return !(axisSized('inline') && axisSized('block'));
    };
    if (prop === 'contain') {
      const toks = flatMaskTokens(layerTokens(val));
      if (toks.includes('strict') || toks.includes('size')) {
        if (containHides('size')) return true;
      } else if (toks.includes('inline-size')
          && containHides('inline-size')) return true;
    }
    if (prop === 'container-type') {
      const toks = valueTokens(val);
      if (toks.includes('size') && containHides('size')) {
        return true;
      }
      if (toks.includes('inline-size')
          && containHides('inline-size')) return true;
    }
    if (prop === 'container') {
      const toks = flatMaskTokens(layerTokens(val));
      const slash = toks.indexOf('/');
      const typeToks = slash >= 0 ? toks.slice(slash + 1) : [];
      if (typeToks.includes('size')
          && containHides('size')) return true;
      if (typeToks.includes('inline-size')
          && containHides('inline-size')) return true;
    }
    if (prop === 'clip-path' || prop === 'clip') {
      /* R19-1/R20-1/R21-1 clip 形状求交：包围盒求交之外
       * 加真实面积覆盖率——evenodd 挖洞只剩边框、对角
       * 细带包围盒全幅而面积近零、circle at 130% 角段
       * 包围盒交集 20x20 而真实圆段面积近零，旧口径全
       * 放行。口径：evenodd/多子路径/自交轮廓保守
       * fail-closed（挖洞位置静态不可证不盖关键文本，
       * 产品 CSS 无 clip-path）；其余 polygon/path/circle/
       * ellipse 按形状∩参考盒面积覆盖率 <15% 挡（良性
       * 三角 50%、100x20 矩形 path 20%、circle(50%) 78%、
       * at left top 四分圆 19.6% 不误挡）。参考盒双形态：
       * 方盒 100x100 + 宽扁盒 200x50（HUD/HMI 行形态），
       * circle % 半径按对角线/sqrt(2) 折算、ellipse %
       * 半径按轴、polygon % 坐标按轴，任一形态覆盖不足
       * 即挡。rect/xywh/inset 保包围盒/厚度口径（20px 高
       * 条带是行高全幅，不按方盒面积误挡）。 */
      const COVERAGE_FLOOR = 0.15;
      const REF_BOXES = [[100, 100], [200, 50]];
      const clipLenHides = (nv) => {
        if (!nv) return false;
        if (nv.missing || nv.unparseable) return true;
        if (nv.cat === 'px' || nv.cat === 'number') {
          return Math.abs(nv.n) < FLOOR.boxPx;
        }
        if (nv.cat === 'pct') return nv.n < 10;
        if (nv.cat === 'viewport' || nv.cat === 'container') {
          return nv.n < 2;
        }
        return true;
      };
      const pxEquiv = (nv) => {
        if (!nv || nv.missing || nv.unparseable) return null;
        if (nv.cat === 'px' || nv.cat === 'number') return nv.n;
        if (nv.cat === 'pct') return nv.n;
        if (nv.cat === 'viewport' || nv.cat === 'container') {
          return nv.n * 9;
        }
        return null;
      };
      const axisEquiv = (nv, dim) => {
        if (!nv || nv.missing || nv.unparseable) return null;
        if (nv.cat === 'pct') return nv.n * dim / 100;
        return pxEquiv(nv);
      };
      const bboxHides = (x0, x1, y0, y1, W = 100, H = 100) => {
        const iw = Math.min(x1, W) - Math.max(x0, 0);
        const ih = Math.min(y1, H) - Math.max(y0, 0);
        return iw < FLOOR.boxPx || ih < FLOOR.boxPx;
      };
      const rectArgsHide = (args) => {
        const toks = valueTokens(args);
        if (toks.length !== 4) return true;
        const edge = [0, 100, 100, 0];
        const vals = toks.map((t, k) => (t === 'auto'
          ? edge[k] : pxEquiv(numericVal(t, vars))));
        if (vals.some((x) => x === null)) return true;
        const [top, right, bottom, left] = vals;
        return bboxHides(left, right, top, bottom);
      };
      const parseAt = (toks, W, H) => {
        let x = null, y = null;
        for (let i = 0; i < toks.length; i++) {
          const t = toks[i];
          if (['left', 'right', 'top', 'bottom'].includes(t)) {
            const axisX = t === 'left' || t === 'right';
            const dim = axisX ? W : H;
            let base = (t === 'right' || t === 'bottom')
              ? dim : 0;
            const nxt = toks[i + 1];
            const nv = nxt !== undefined
              ? numericVal(nxt, vars) : null;
            if (nv) {
              const off = axisEquiv(nv, dim);
              if (off === null) return null;
              base += (t === 'right' || t === 'bottom')
                ? -off : off;
              i++;
            }
            if (axisX && x === null) x = base;
            if (!axisX && y === null) y = base;
            continue;
          }
          if (t === 'center') {
            if (x === null) x = W / 2;
            else if (y === null) y = H / 2;
            continue;
          }
          const nv = numericVal(t, vars);
          if (!nv) return null;
          const dim = x === null ? W : H;
          const v = axisEquiv(nv, dim);
          if (v === null) return null;
          if (x === null) x = v;
          else if (y === null) y = v;
        }
        return { x: x === null ? W / 2 : x,
          y: y === null ? H / 2 : y };
      };
      if (prop === 'clip') {
        if (val !== 'auto') {
          const m = val.match(/^rect\(([\s\S]*)\)$/);
          if (!m || rectArgsHide(m[1])) return true;
        }
      } else if (val !== 'none'
          && !['margin-box', 'border-box', 'padding-box',
            'content-box', 'fill-box', 'stroke-box', 'view-box']
            .includes(val)) {
        if (/\burl\(/.test(val)) return true;
        const fns = fnArgsList(val,
          /\b(circle|ellipse|inset|rect|xywh|polygon|path|shape)\(/g);
        if (!fns.length) return true;
        for (const { name, args } of fns) {
          if (name === 'path') {
            if (/\bevenodd\b/.test(args)) return true;
            const q = origVal.match(
              /path\(\s*(?:evenodd|nonzero)?\s*,?\s*(?:'([^']*)'|"([^"]*)")/i)
              || args.match(/'([^']*)'|"([^"]*)"/);
            const d = q
              ? (q[1] !== undefined ? q[1] : q[2]) : '';
            const parsed = parseSvgPath(d);
            if (parsed.bad || !parsed.pts.length) return true;
            if (parsed.subpaths > 1) return true;
            if (polygonSelfIntersects(parsed.pts)) return true;
            const xs = parsed.pts.map((pt) => pt[0]);
            const ys = parsed.pts.map((pt) => pt[1]);
            for (const [W, H] of REF_BOXES) {
              if (bboxHides(Math.min(...xs), Math.max(...xs),
                  Math.min(...ys), Math.max(...ys), W, H)) {
                return true;
              }
              if (polygonCoverage(parsed.pts, W, H)
                  < COVERAGE_FLOOR) return true;
            }
            continue;
          }
          if (name === 'shape') {
            for (const [W, H] of REF_BOXES) {
              const parsed = parseShape(args, vars, ctx, W, H);
              if (parsed.error || parsed.evenodd
                  || parsed.subpaths > 1
                  || parsed.pts.length < 3) return true;
              if (polygonSelfIntersects(parsed.pts)) {
                return true;
              }
              const xs = parsed.pts.map((pt) => pt[0]);
              const ys = parsed.pts.map((pt) => pt[1]);
              if (bboxHides(Math.min(...xs), Math.max(...xs),
                  Math.min(...ys), Math.max(...ys), W, H)) {
                return true;
              }
              if (polygonCoverage(parsed.pts, W, H)
                  < COVERAGE_FLOOR) return true;
            }
            continue;
          }
          const allToks = valueTokens(args);
          const atIdx = allToks.indexOf('at');
          const toks = atIdx >= 0 ? allToks.slice(0, atIdx)
            : allToks;
          const atToks = atIdx >= 0 ? allToks.slice(atIdx + 1)
            : null;
          if (name === 'circle' || name === 'ellipse') {
            const need = name === 'circle' ? 1 : 2;
            const radii = toks.slice(0, need);
            for (const t of radii) {
              if (t !== undefined
                  && !['closest-side', 'farthest-side',
                    'closest-corner', 'farthest-corner']
                    .includes(t)) {
                if (clipLenHides(numericVal(t, vars))) {
                  return true;
                }
              }
            }
            for (const [W, H] of REF_BOXES) {
              const center = atToks ? parseAt(atToks, W, H)
                : { x: W / 2, y: H / 2 };
              if (!center) return true;
              const rEq = [];
              for (let k = 0; k < need; k++) {
                const t = radii[k];
                const dim = k === 0 ? W : H;
                if (t === undefined || t === 'closest-side'
                    || t === 'farthest-side'
                    || t === 'closest-corner'
                    || t === 'farthest-corner') {
                  const dxNear = Math.min(
                    Math.abs(center.x), Math.abs(W - center.x));
                  const dxFar = Math.max(
                    Math.abs(center.x), Math.abs(W - center.x));
                  const dyNear = Math.min(
                    Math.abs(center.y), Math.abs(H - center.y));
                  const dyFar = Math.max(
                    Math.abs(center.y), Math.abs(H - center.y));
                  if (name === 'circle') {
                    if (t === 'closest-side') {
                      rEq.push(Math.min(dxNear, dyNear));
                    } else if (t === 'farthest-side') {
                      rEq.push(Math.max(dxFar, dyFar));
                    } else if (t === 'closest-corner') {
                      rEq.push(Math.hypot(dxNear, dyNear));
                    } else {
                      /* 缺省/farthest-corner */
                      rEq.push(Math.hypot(dxFar, dyFar));
                    }
                  } else if (t === 'closest-corner'
                      || t === 'farthest-corner') {
                    return true;
                  } else if (t === 'farthest-side'
                      || t === undefined) {
                    rEq.push(k === 0 ? dxFar : dyFar);
                  } else {
                    rEq.push(k === 0 ? dxNear : dyNear);
                  }
                  continue;
                }
                const nv = numericVal(t, vars);
                if (!nv || nv.missing || nv.unparseable) {
                  return true;
                }
                let eq;
                if (nv.cat === 'pct' && name === 'circle') {
                  /* circle % 半径对角折算 */
                  eq = nv.n / 100
                    * Math.hypot(W, H) / Math.SQRT2;
                } else {
                  eq = axisEquiv(nv, dim);
                }
                if (eq === null) return true;
                rEq.push(eq);
              }
              const rx = rEq[0];
              const ry = name === 'circle' ? rEq[0] : rEq[1];
              if (bboxHides(center.x - rx, center.x + rx,
                  center.y - ry, center.y + ry, W, H)) {
                return true;
              }
              if (ellipseCoverage(center.x, center.y, rx, ry,
                  W, H) < COVERAGE_FLOOR) return true;
            }
          } else if (name === 'inset') {
            /* R22 可选 clip 厚度口径统一：inset 与
             * rect/xywh 同以可见厚度 <8px 判（旧口径
             * t+b≥32 把 inset(16px 0) 可见高 68/18 的
             * 良性条带误挡）；双参考盒逐轴折算 %（上下
             * % 按高、左右 % 按宽），任一盒可见宽/高
             * <8 挡（inset(45%) 宽扁盒可见高 5 仍挡）。 */
            const roundAt = toks.indexOf('round');
            const vals = (roundAt >= 0 ? toks.slice(0, roundAt)
              : toks).map((t) => numericVal(t, vars));
            if (!vals.length || vals.length > 4
                || vals.some((x) => !x
                  || x.missing || x.unparseable)) return true;
            for (const [W, H] of REF_BOXES) {
              const [t0, r0, b0, l0] = [
                axisEquiv(vals[0], H),
                vals.length > 1
                  ? axisEquiv(vals[1], W) : axisEquiv(vals[0], W),
                vals.length > 2
                  ? axisEquiv(vals[2], H) : axisEquiv(vals[0], H),
                vals.length > 3
                  ? axisEquiv(vals[3], W)
                  : (vals.length > 1
                    ? axisEquiv(vals[1], W)
                    : axisEquiv(vals[0], W))];
              if ([t0, r0, b0, l0].some((x) => x === null)) {
                return true;
              }
              if (W - l0 - r0 < FLOOR.boxPx
                  || H - t0 - b0 < FLOOR.boxPx) return true;
            }
          } else if (name === 'rect') {
            if (rectArgsHide(args)) return true;
          } else if (name === 'xywh') {
            const roundAt = toks.indexOf('round');
            const vals = (roundAt >= 0 ? toks.slice(0, roundAt)
              : toks).map((t) => numericVal(t, vars));
            if (vals.length !== 4) return true;
            if (clipLenHides(vals[2]) || clipLenHides(vals[3])) {
              return true;
            }
            const eq = vals.map(pxEquiv);
            if (eq.some((x) => x === null)) return true;
            if (bboxHides(eq[0], eq[0] + eq[2],
                eq[1], eq[1] + eq[3])) return true;
          } else if (name === 'polygon') {
            if (toks.includes('evenodd')) return true;
            const coordToks = toks.filter(
              (t) => t !== 'nonzero');
            const coords = coordToks
              .map((t) => numericVal(t, vars));
            if (coords.length < 6 || coords.length % 2
                || coords.some((x) => !x || x.missing
                  || x.unparseable)) return true;
            for (const [W, H] of REF_BOXES) {
              const pts = [];
              for (let k = 0; k < coords.length; k += 2) {
                const x = axisEquiv(coords[k], W);
                const y = axisEquiv(coords[k + 1], H);
                if (x === null || y === null) return true;
                pts.push([x, y]);
              }
              if (polygonSelfIntersects(pts)) return true;
              const xs = pts.map((pt) => pt[0]);
              const ys = pts.map((pt) => pt[1]);
              if (bboxHides(Math.min(...xs), Math.max(...xs),
                  Math.min(...ys), Math.max(...ys), W, H)) {
                return true;
              }
              if (polygonCoverage(pts, W, H)
                  < COVERAGE_FLOOR) return true;
            }
          }
        }
      }
    }
    /* R22-5 离屏定位/大位移 margin/padding/inset 已移
     * layoutDisplacement 净合成（见 transformNetHides
     * 入口），阈值等值口径不变（px≥200/%≥100/视口≥50
     * 经 lengthEquiv 折算），相消良性。 */
  }
  if (animationHides(body, vars)) return true;
  return false;
}
/* R15 G1 条件 at-rule 解析：旧正则 ([^{}]+)\{([^{}]*)\}
 * 拍平嵌套，@media/@supports 内的 :root/html/* 定义被当
 * 无条件确定值洗白 fallback。真递归解析保留条件上下文：
 * 条件块（media/supports/layer/container/scope 等一切
 * at-rule 祖先）内的变量定义一律进 possible 保守并集，
 * 只有无条件 :root/html/* 与同规则定义是确定值。CSS
 * nesting 内层规则同样递归不漏。 */
function parseCssRules(css) {
  const rules = [];
  const GROUPING = ['media', 'supports', 'layer', 'container',
    'scope', 'document', '-moz-document', 'starting-style'];
  const scanBlock = (text, start) => {
    let depth = 0, quote = '';
    for (let i = start; i < text.length; i++) {
      const c = text[i];
      if (quote) {
        if (c === '\\') i++;
        else if (c === quote) quote = '';
        continue;
      }
      if (c === '\\') { i++; continue; }
      if (c === '"' || c === "'") quote = c;
      else if (c === '{') depth++;
      else if (c === '}') {
        depth--;
        if (depth === 0) return [text.slice(start + 1, i), i + 1];
      }
    }
    return [text.slice(start + 1), text.length];
  };
  const hasTopBrace = (text) => {
    let quote = '', paren = 0;
    for (let i = 0; i < text.length; i++) {
      const c = text[i];
      if (quote) {
        if (c === '\\') i++;
        else if (c === quote) quote = '';
        continue;
      }
      if (c === '\\') { i++; continue; }
      if (c === '"' || c === "'") quote = c;
      else if (c === '(' || c === '[') paren++;
      else if (c === ')' || c === ']') paren--;
      else if (c === '{' && paren === 0) return true;
    }
    return false;
  };
  const declTextOf = (inner) => {
    let out = '', quote = '', paren = 0;
    for (let i = 0; i < inner.length; i++) {
      const c = inner[i];
      if (quote) {
        out += c;
        if (c === '\\') { out += inner[++i] || ''; }
        else if (c === quote) quote = '';
        continue;
      }
      if (c === '\\') { out += c + (inner[++i] || ''); }
      else if (c === '"' || c === "'") { quote = c; out += c; }
      else if (c === '(' || c === '[') { paren++; out += c; }
      else if (c === ')' || c === ']') { paren--; out += c; }
      else if (c === '{' && paren === 0) {
        const [, end] = scanBlock(inner, i);
        i = end - 1;
        out += ';';
      } else out += c;
    }
    return out;
  };
  /* R16 父选择器/scope 根携带：旧 parseInto 递归时丢父选择器，
   * nesting/@scope 整族放行——#dh-kmh{&{opacity:0}} 内层选择器
   * 只剩 &、#dh-kmh{span{…}} 只剩 span、#dh-kmh{@media{opacity:0}}
   * 裸声明直接丢弃、@scope(#dh-kmh){:scope/span{…}} 根丢失，
   * 真 Chromium 全部实测藏匿。现组合选择器判相关性：&/:scope
   * 替换父、裸内层选择器作后代、组合符开头接父、分组 at-rule
   * 内裸声明归父（@scope 裸声明归 scope 根，Chromium 实证）。
   * 无关嵌套（.foo{span{…}}）组合后仍无关，不误挡。 */
  const NON_STYLE = ['keyframes', '-webkit-keyframes', 'font-face',
    'page', 'counter-style', 'property', 'font-feature-values',
    'color-profile', 'position-try', 'view-transition',
    /* R29 @function 体整段保留供 result/局部变量判读 */
    'function'];
  const combineSelectors = (parent, inner) => {
    const out = [];
    for (const p of splitSelectorList(parent)) {
      for (const raw of splitSelectorList(inner)) {
        const t = raw.trim();
        if (!t) continue;
        if (t.includes('&')) out.push(t.replace(/&/g, p.trim()));
        else if (/:scope\b/i.test(t)) {
          out.push(t.replace(/:scope\b/gi, p.trim()));
        } else out.push(p.trim() + ' ' + t);
      }
    }
    return out.join(', ');
  };
  const scopeRootOf = (prelude) => {
    const open = prelude.indexOf('(');
    if (open < 0) return null;
    let depth = 0, quote = '';
    for (let i = open; i < prelude.length; i++) {
      const c = prelude[i];
      if (quote) {
        if (c === '\\') i++;
        else if (c === quote) quote = '';
        continue;
      }
      if (c === '\\') { i++; continue; }
      if (c === '"' || c === "'") quote = c;
      else if (c === '(') depth++;
      else if (c === ')') {
        depth--;
        if (depth === 0) return prelude.slice(open + 1, i).trim() || null;
      }
    }
    return null;
  };
  const parseInto = (text, conditional, parent, emitBare) => {
    let i = 0;
    while (i < text.length) {
      let quote = '', paren = 0, j = i, term = '';
      for (; j < text.length; j++) {
        const c = text[j];
        if (quote) {
          if (c === '\\') j++;
          else if (c === quote) quote = '';
          continue;
        }
        if (c === '\\') { j++; continue; }
        if (c === '"' || c === "'") quote = c;
        else if (c === '(' || c === '[') paren++;
        else if (c === ')' || c === ']') paren--;
        else if (paren === 0 && (c === '{' || c === ';' || c === '}')) {
          term = c; break;
        }
      }
      const prelude = text.slice(i, j).trim();
      if (term !== '{') {
        /* 分组 at-rule/@scope 内的裸声明归父选择器/scope 根
         * （#dh-kmh{@media{opacity:0}}）；样式规则自身的裸声明
         * 已由 declTextOf 收进父规则，emitBare=false 不重复发。 */
        if (emitBare && parent && prelude && !prelude.startsWith('@')
            && prelude.includes(':')) {
          rules.push({ selector: parent, body: prelude, conditional });
        }
        if (!term) break;
        i = j + 1;
        continue;
      }
      const [inner, end] = scanBlock(text, j);
      i = end;
      if (!prelude) continue;
      const at = cssUnescape(prelude).match(/^@([\w-]+)/);
      const atName = at ? at[1].toLowerCase() : '';
      if (at && atName === 'scope') {
        const explicit = scopeRootOf(prelude);
        const root = !explicit ? parent
          : (parent ? combineSelectors(parent, explicit) : explicit);
        parseInto(inner, true, root, true);
      } else if (at && (GROUPING.includes(atName)
          || (hasTopBrace(inner) && !NON_STYLE.includes(atName)))) {
        parseInto(inner, true, parent, true);
      } else if (at && NON_STYLE.includes(atName)) {
        rules.push({ selector: prelude, body: inner, conditional });
      } else if (at) {
        if (parent) {
          rules.push({ selector: parent, body: inner, conditional: true });
        } else {
          rules.push({ selector: prelude, body: inner, conditional });
        }
      } else {
        const selector = parent
          ? combineSelectors(parent, prelude) : prelude;
        if (hasTopBrace(inner)) {
          const decls = declTextOf(inner);
          if (decls.trim()) {
            rules.push({ selector, body: decls, conditional });
          }
          parseInto(inner, conditional, selector, false);
        } else {
          rules.push({ selector, body: inner, conditional });
        }
      }
    }
  };
  parseInto(css, false, null, false);
  return rules;
}
function splitSelectorList(selRaw) {
  const parts = [];
  let quote = '', paren = 0, cur = '';
  for (let i = 0; i < selRaw.length; i++) {
    const c = selRaw[i];
    if (quote) {
      cur += c;
      if (c === '\\') cur += selRaw[++i] || '';
      else if (c === quote) quote = '';
      continue;
    }
    if (c === '\\') { cur += c + (selRaw[++i] || ''); }
    else if (c === '"' || c === "'") { quote = c; cur += c; }
    else if (c === '(' || c === '[') { paren++; cur += c; }
    else if (c === ')' || c === ']') { paren--; cur += c; }
    else if (c === ',' && paren === 0) { parts.push(cur); cur = ''; }
    else cur += c;
  }
  if (cur.trim()) parts.push(cur);
  return parts;
}
/* R15 G2 别名 possible 展开：确定值 --r:var(--s,repeat)
 * 引用 possible 的 --s 时，--s 的 possible 值代入生成
 * --r 的 possible variant 并集（旧口径只认 fallback
 * repeat，祖先 --s:space 藏匿漏过）。分支触顶哨兵
 * fail-closed。 */
function aliasVariants(val, possible) {
  let variants = [String(val)];
  for (let iter = 0; iter < 8; iter++) {
    const next = [];
    let changed = false;
    for (const v of variants) {
      let expanded = false;
      for (const m of v.matchAll(/\bvar\(/gi)) {
        const open = m.index + m[0].length - 1;
        let depth = 0, close = -1, comma = -1;
        for (let i = open; i < v.length; i++) {
          if (v[i] === '(') depth++;
          else if (v[i] === ')') {
            depth--;
            if (depth === 0) { close = i; break; }
          } else if (v[i] === ',' && depth === 1 && comma < 0) comma = i;
        }
        if (close < 0) continue;
        const name = varNameOf(v.slice(open + 1,
          comma >= 0 ? comma : close));
        const vals = possible[name];
        if (!vals || !vals.length) continue;
        for (const pv of vals) {
          next.push(v.slice(0, m.index) + '('
            + (pv.val !== undefined ? pv.val : pv) + ')'
            + v.slice(close + 1));
        }
        expanded = true;
        changed = true;
        break;
      }
      if (!expanded) next.push(v);
    }
    const dedup = [...new Set(next)];
    if (dedup.length > 32) return ['__variant_truncated__'];
    variants = dedup;
    if (!changed) break;
    if (iter === 7) {
      const still = variants.some((v) => {
        for (const m of v.matchAll(/\bvar\(\s*(--(?:\\.|[\w\u0080-\uFFFF-])+)/gi)) {
          if (possible[varNameOf(m[1])]) return true;
        }
        return false;
      });
      if (still) return ['__variant_truncated__'];
    }
  }
  return variants.filter((v) => v !== String(val));
}
/* R27-3 注释是 token 分隔符：red 加注释加 calc(0%)
 * 与 red calc(0%)、in 加注释加 srgb 与 in srgb 同义（实机
 * alpha 0），注释须替换为空格而非删除（删除把两
 * token 粘连成 redcalc/insrgb 判无效洗白藏匿）。
 * 字符串/url() 内的注释样文本不是注释，原样保留
 * 不误伤（实机 content/url 内含注释样文本）；
 * 未闭合注释按 CSS 吞到 EOF。 */
/* R28-2 url 转义吞规则：url(a\)/*) 转义括号后 /*
 * 仍在 url token 内、\75rl/u\72l 转义函数名同 url
 * （实机后续藏匿规则全生效）；旧口径 url 内首个 )
 * 即出 url、转义名不认，/* 起注释吞掉后续规则洗白。
 * urlFnEnd 解码 ident 转义判 url(，url 内反斜杠转义
 * 跳过下一字符（\) 不闭合、\" 不起引号）。 */
function urlFnEnd(src, i) {
  let j = i, name = '';
  while (j < src.length) {
    const c = src[j];
    if (c === '\\') {
      const hex = src.slice(j + 1)
        .match(/^[0-9a-fA-F]{1,6}/);
      if (hex) {
        /* R31-1 同 cssUnescape 归一防 >U+10FFFF 崩 */
        const cp = parseInt(hex[0], 16);
        name += cp === 0 || cp > 0x10FFFF
          || (cp >= 0xD800 && cp <= 0xDFFF)
          ? '\uFFFD' : String.fromCodePoint(cp);
        j += 1 + hex[0].length;
        /* R29-2 CRLF 单个空白终止符整吃，不拆函数名 */
        if (src[j] === '\r' && src[j + 1] === '\n') j += 2;
        else if (' \t\n\r\f'.includes(src[j])) j++;
      } else if (j + 1 < src.length) {
        name += src[j + 1];
        j += 2;
      } else return -1;
    } else if (/[a-zA-Z0-9_-]/.test(c)
        || c.charCodeAt(0) >= 0x80) {
      name += c;
      j++;
    } else break;
    if (name.length > 3) return -1;
  }
  return name.toLowerCase() === 'url' && src[j] === '('
    ? j + 1 : -1;
}
function stripCssComments(css) {
  const src = String(css);
  let out = '', i = 0;
  while (i < src.length) {
    const c = src[i];
    if (c === '\\' && (src[i + 1] === '"' || src[i + 1] === "'"
        || src[i + 1] === '/')) {
      /* R29-1 转义引号/转义斜杠原样成对保留，不起
       * 字符串/注释吞后续规则；\75rl 转义函数名不走
       * 此支，留给下方 urlFnEnd 整名判读 */
      out += src.slice(i, i + 2);
      i += 2;
    } else if (c === '"' || c === "'") {
      let j = i + 1;
      while (j < src.length) {
        if (src[j] === '\\') j++;
        else if (src[j] === c) { j++; break; }
        j++;
      }
      out += src.slice(i, j);
      i = j;
    } else if (src.startsWith('/*', i)) {
      const end = src.indexOf('*/', i + 2);
      out += ' ';
      i = end < 0 ? src.length : end + 2;
    } else if (!/[\w\\-]/.test(src[i - 1] || '')
        && !(src[i - 1] && src[i - 1].charCodeAt(0) >= 0x80)
        && urlFnEnd(src, i) > 0) {
      let j = urlFnEnd(src, i), quote = '';
      while (j < src.length) {
        const d = src[j];
        if (d === '\\') { j += 2; continue; }
        if (quote) {
          if (d === quote) quote = '';
        } else if (d === '"' || d === "'") quote = d;
        else if (d === ')') { j++; break; }
        j++;
      }
      out += src.slice(i, j);
      i = j;
    } else {
      out += c;
      i++;
    }
  }
  return out;
}
function scanCss(css) {
  const bad = [];
  const clean = decodeCssIdents(stripCssComments(css));
  const rules = parseCssRules(clean);
  /* R14/R15 变量作用域：只有无条件 :root/html/* 定义进
   * 确定表 vars（大小写保真、转义归一）；条件 at-rule 内
   * 定义、其它选择器（祖先/无关/@property 初值）一律进
   * __possible 保守并集，不消解 fallback。 */
  const vars = { __possible: {} };
  const rootImportant = new Set();
  /* R16 CSS-wide 关键字定义洗白：--r:initial/inherit/unset/
   * revert/revert-layer 使自定义属性为 guaranteed-invalid，
   * var(--r,fallback) 走 fallback（真 Chromium 五例实测
   * 藏匿）；旧口径进确定表把 fallback 洗掉。CSS-wide 值
   * 不进确定表、进 possible 并集——原路径 fallback 与代入
   * 路径任一藏匿即挡，无 fallback 时按缺失 fail-closed，
   * fallback 良性不误挡。root 与同规则同罪同口径。 */
  const CSS_WIDE = ['initial', 'inherit', 'unset', 'revert',
    'revert-layer'];
  const isCssWide = (val) =>
    CSS_WIDE.includes(stripOuterParens(String(val).trim()));
  /* R17-2 possible 带来源规则 provenance：评估某规则时
   * 排除源自该规则自身的条目（同 body 胜选定义已是确定值，
   * 自源别名链展开只会触顶误挡良性），跨规则条目全保留
   * （条件/高特异性/后写 important 级联保守）。派生条目
   * src=-1 恒保留。 */
  const addPossible = (map, name, val, src = -1) => {
    if (!map[name]) map[name] = [];
    if (!map[name].some((e) => e.val === val && e.src === src)) {
      map[name].push({ val, src });
    }
  };
  const parseVarDecls = (body) => {
    const out = [];
    for (const decl of splitDecls(body)) {
      const dm = decl.match(/^\s*(--(?:\\.|[\w\u0080-\uFFFF-])+)\s*:\s*([\s\S]+)$/);
      if (!dm) continue;
      /* R15 G4：先转义归一再判 !important（!import\61 nt） */
      let val = lowerKeepVarNames(dm[2].trim());
      const important = /!\s*important\s*$/.test(val);
      val = val.replace(/!\s*important\s*$/, '').trim();
      out.push({ name: varNameOf(dm[1]), val, important });
    }
    return out;
  };
  for (let ri = 0; ri < rules.length; ri++) {
    const rule = rules[ri];
    const selRaw = rule.selector.trim();
    /* R31-1 @property 名在未 unescape 的选择器上匹配
     * （先 unescape 会把 --\\.x/--é 截断出字符类），
     * 名再经 varNameOf 归一 */
    const propRule = selRaw
      .match(/^@property\s+(--(?:\\.|[\w\u0080-\uFFFF-])+)$/i);
    if (propRule) {
      const init = cssUnescape(rule.body)
        .match(/initial-value\s*:\s*([^;}]+)/i);
      if (init) {
        addPossible(vars.__possible, varNameOf(propRule[1]),
          lowerKeepVarNames(init[1].trim()));
      }
      continue;
    }
    const selParts = splitSelectorList(selRaw)
      .map((x) => cssUnescape(x).trim().toLowerCase());
    const isRoot = !rule.conditional && selParts.some((x) =>
      [':root', 'html', 'html:root', '*'].includes(x));
    /* R17-2 首遍只入每规则胜选定义：同 body 内败选声明
     * （被后写/!important 压过）对任何元素都已死，进
     * possible 会把同规则 important 良性胜选误挡；胜选
     * 定义仍全入 possible 供跨规则级联保守判读。 */
    const firstWinning = new Map();
    for (const d of parseVarDecls(rule.body)) {
      const prev = firstWinning.get(d.name);
      if (prev && prev.important && !d.important) continue;
      firstWinning.set(d.name, d);
    }
    for (const d of firstWinning.values()) {
      if (isRoot) {
        if (rootImportant.has(d.name) && !d.important) continue;
        if (isCssWide(d.val)) {
          delete vars[d.name];
          addPossible(vars.__possible, d.name, d.val, ri);
        } else vars[d.name] = d.val;
        if (d.important) rootImportant.add(d.name);
      } else {
        addPossible(vars.__possible, d.name, d.val, ri);
      }
    }
  }
  /* R17-1 inherit/unset 拉祖先值：非 root 定义 --o:inherit
   * 时 possible 并入 root 确定值（祖先链终点）与既有
   * possible 并集，不许只剩 'inherit' 一词把祖先藏匿值
   * 洗掉。同规则 inherit 在 ruleVars 处同口径并入。 */
  for (const [name, vals] of Object.entries(vars.__possible)) {
    if ((vals.some((e) => ['inherit', 'unset', 'revert',
          'revert-layer'].includes(e.val)))
        && vars[name] !== undefined) {
      addPossible(vars.__possible, name, vars[name]);
    }
  }
  /* R17-5 keyframes 注册表：@keyframes/-webkit-keyframes
   * （含 @media 等条件块内、重名多定义）帧声明逐帧判藏匿
   * （declHides 含 possible variant 展开），供 animation
   * 联合判读。帧 offset from=0/to=100/百分比。 */
  /* R29-4 @function 注册表：定义可在使用后、条件块内、
   * 重名多定义，全部登记 variant 展开（条件定义另加
   * unset 支）；returns/result/参数默认值/局部变量
   * 判读，展开见 expandCustomFn。 */
  vars.__functions = {};
  for (const rule of rules) {
    const fm = rule.selector.trim()
      .match(/^@function\s+(--(?:\\.|[\w\u0080-\uFFFF-])+)\s*\(/i);
    if (!fm) continue;
    const sel = rule.selector.trim();
    const open = sel.indexOf('(', fm[0].length - 1);
    const close = balancedCallEnd(sel, open);
    if (close < 0) continue;
    const name = varNameOf(fm[1]);
    const rest = sel.slice(close + 1).trim();
    const retM = rest.match(/^returns\s+([\s\S]+)$/i);
    const paramsText = sel.slice(open + 1, close).trim();
    const params = paramsText
      ? splitTopLevel(paramsText).map((part) => {
        const pm = part.trim()
          .match(/^(--(?:\\.|[\w\u0080-\uFFFF-])+)([\s\S]*)$/);
        if (!pm) return { name: '--__bad__', def: undefined };
        const tail = pm[2] || '';
        const ci = topColon(tail);
        return { name: varNameOf(pm[1]),
          def: ci >= 0
            ? lowerKeepVarNames(tail.slice(ci + 1).trim())
            : undefined };
      }) : [];
    const locals = {};
    for (const decl of splitDecls(rule.body)) {
      const lm = decl.match(
        /^\s*(--(?:\\.|[\w\u0080-\uFFFF-])+)\s*:\s*([\s\S]+)$/);
      if (lm) {
        locals[varNameOf(lm[1])]
          = lowerKeepVarNames(lm[2].trim());
      }
    }
    const results = [];
    for (const rm of rule.body.matchAll(/\bresult\s*:/g)) {
      let i = rm.index + rm[0].length, depth = 0, quote = '';
      const from = i;
      for (; i < rule.body.length; i++) {
        const c = rule.body[i];
        if (quote) {
          if (c === '\\') i++;
          else if (c === quote) quote = '';
          continue;
        }
        if (c === '\\') { i++; continue; }
        if (c === '"' || c === "'") quote = c;
        else if (c === '(' || c === '[') depth++;
        else if (c === ')' || c === ']') depth--;
        else if ((c === ';' || c === '}') && depth === 0) break;
      }
      const val = rule.body.slice(from, i).trim();
      if (val) results.push(lowerKeepVarNames(val));
    }
    if (!vars.__functions[name]) vars.__functions[name] = [];
    vars.__functions[name].push({
      params, locals,
      returns: retM ? retM[1].trim().toLowerCase() : '',
      results: results.length ? results : ['__if_unset__'],
      conditional: !!rule.conditional,
    });
  }
  vars.__keyframes = {};
  for (const rule of rules) {
    /* R21-4 名字保真注册：引号名（含空格）/转义名解码后
     * 精确登记，大小写敏感不折叠；@-webkit-keyframes
     * 与标准名同注册表（Chromium 实机互通）。 */
    const km = rule.selector.trim()
      .match(/^@(?:-webkit-)?keyframes\s+([\s\S]+)$/i);
    if (!km) continue;
    const nameTok = km[1].trim();
    const nq = nameTok.match(/^"([\s\S]*)"$|^'([\s\S]*)'$/);
    const name = cssUnescape(nq
      ? (nq[1] !== undefined ? nq[1] : nq[2]) : nameTok);
    if (!name) continue;
    if (!vars.__keyframes[name]) vars.__keyframes[name] = [];
    for (const frame of parseCssRules(rule.body)) {
      const hides = declHides(frame.body, vars);
      /* R20-2/R21 帧分类：净 alpha 乘积（opacity×filter
       * opacity×color alpha，胜选口径）供插值、display
       * 离散、其余藏匿保守距离、段级 timing。 */
      const frameWin = winningDecls(
        parseRuleDecls(frame.body, vars));
      let opacity = netAlphaValue(frameWin, vars);
      if (opacity === null && ['opacity', 'filter', 'color',
          '-webkit-text-fill-color'].some(
            (prop) => frameWin.has(prop))) {
        const anyMissing = ['opacity', 'filter', 'color',
          '-webkit-text-fill-color'].some((prop) => {
          const d = frameWin.get(prop);
          return d && d.val === '__var_missing__';
        });
        if (anyMissing) opacity = 0;
      }
      const dispD = frameWin.get('display');
      const cvD = frameWin.get('content-visibility');
      const displayHide = (dispD && dispD.val === 'none')
        || (cvD && cvD.val === 'hidden');
      const timingD = frameWin.get('animation-timing-function');
      const timing = timingD
        && timingD.val !== '__var_missing__'
        ? timingD.val : null;
      const otherHide = hides && !displayHide
        && !(opacity !== null && opacity < FLOOR.opacity);
      for (const sel of splitSelectorList(frame.selector)) {
        const t = sel.trim().toLowerCase();
        const offset = t === 'from' ? 0 : t === 'to' ? 100
          : (t.endsWith('%') ? parseFloat(t) : null);
        if (offset !== null && Number.isFinite(offset)) {
          vars.__keyframes[name].push({ offset, hides, opacity,
            displayHide, otherHide, timing });
        }
      }
    }
  }
  /* R15 G2/R16 别名 possible 传播：:root --r:var(--s,...)
   * 引用 possible --s 时展开并集进 possible[--r]。旧 4 round
   * 封顶 fail-open：拆分 :root 别名链 --a1..--a7→--z possible
   * space，4 round 只传到 --a4，var(--a1) 放行藏匿。现迭代
   * 至不动点（剥外层括号归一防循环链无限增殖），64 round
   * 触顶仍 grew 发 __variant_truncated__ 哨兵进全部条目
   * possible，判读侧按藏匿挡；root 与同规则共用此函数。 */
  const propagateAlias = (entries, possible) => {
    for (let round = 0; round < 64; round++) {
      let grew = false;
      for (const [name, val] of entries) {
        for (const v of aliasVariants(val, possible)) {
          const before = (possible[name] || []).length;
          addPossible(possible, name, stripOuterParens(v));
          if ((possible[name] || []).length > before) grew = true;
        }
      }
      if (!grew) break;
      if (round === 63) {
        for (const [name] of entries) {
          addPossible(possible, name, '__variant_truncated__');
        }
      }
    }
  };
  propagateAlias(Object.keys(vars)
    .filter((name) => name !== '__possible'
      && name !== '__keyframes' && name !== '__functions')
    .map((name) => [name, vars[name]]), vars.__possible);
  for (let ri = 0; ri < rules.length; ri++) {
    const rule = rules[ri];
    /* R14/R15 同规则变量定义是确定值（覆盖继承与
     * fallback）：注入 ruleVars 并清该名 possible；同规则
     * !important 顺序要认（important 胜后写普通值、反序
     * 后写 important 胜）；别名引用 possible 时展开并集
     * 回 possible[name] 不洗白。 */
    const ruleVars = { ...vars,
      __possible: Object.fromEntries(Object.entries(vars.__possible)
        .map(([k, v]) => [k, v.filter((e) => e.src !== ri)])) };
    const winning = new Map();
    for (const d of parseVarDecls(rule.body)) {
      const prev = winning.get(d.name);
      if (prev && prev.important && !d.important) continue;
      winning.set(d.name, d);
    }
    for (const d of winning.values()) {
      if (isCssWide(d.val)) {
        /* R17-1 同规则 inherit/unset 拉祖先值洗白收口：
         * possible 并入 root 确定值 + 既有 possible，fallback
         * 原路径保留，三路任一藏匿即挡（:root{--o:0} +
         * #dh-kmh{--o:inherit;opacity:var(--o,1)} 实测藏匿）。
         * initial 走 fallback；revert* 同 inherit 并入祖先。 */
        if (['inherit', 'unset', 'revert', 'revert-layer']
            .includes(d.val) && vars[d.name] !== undefined) {
          addPossible(ruleVars.__possible, d.name, vars[d.name]);
        }
        delete ruleVars[d.name];
        addPossible(ruleVars.__possible, d.name, d.val);
      } else {
        /* R17-2 级联保守：同规则确定定义不再无条件删
         * possible。跨规则条件定义（@media 内同元素定义）、
         * 嵌套条件定义、高特异性定义、后写 !important 定义
         * 都可能在级联中胜过同规则普通定义，静态扫描证明
         * 不了全条件胜出就保留 possible 并集判读；possible
         * 全良性时不误挡。 */
        ruleVars[d.name] = d.val;
      }
    }
    propagateAlias([...winning.values()]
      .map((d) => [d.name, d.val]), ruleVars.__possible);
    const hides = declHides(rule.body, ruleVars);
    const maskHides = hides && declMaskHides(rule.body, ruleVars);
    if (!hides) continue;
    for (const sel of splitSelectorList(rule.selector)) {
      if (selectorRelevant(sel)
          || (maskHides && selectorMaskRelevant(sel))) {
        bad.push(sel.trim() + '{' + rule.body.trim() + '}');
      }
    }
  }
  return bad;
}
{
  /* 合并波 hud：token 单源在 tokens.generated.css（index 先于 style/hmi 加载），
   * 静态扫描语料按加载序含生成物，var(--*) 才能解析到真值（否则全 unknown fail-closed）。 */
  const css = read('tools/flowboard/css/tokens.generated.css')
    + read('tools/flowboard/css/style.css')
    + read('tools/flowboard/css/hmi.css');
  const bad = scanCss(css);
  ok('R5 no hiding rule on critical/ancestor selectors', bad.length === 0);
  if (bad.length) console.log('  hiding rules: ' + bad.join(' | '));
  /* R19/R20 标记者成对矩阵：每覆盖族至少一反例（藏匿挡）+
   * 一良性（不误挡），族 id 与 COVERAGE_FAMILIES 双向锁。 */
  const R19_TAGGED_COUNTER = [
    ['display-visibility', '#dh-kmh{content-visibility:hidden}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(transparent,transparent)}'],
    ['font', '#dh-kmh{font-size:0}'],
    ['box', '#dh-kmh{inline-size:0}'],
    ['transform', '#dh-kmh{transform:rotateX(90deg)}'],
    /* R19-1 clip 全函数族无单位零/近零/path 包围盒 */
    ['clip', '#dh-kmh{clip-path:circle(0)}'],
    ['clip', '#dh-kmh{clip-path:circle(0px)}'],
    ['clip', '#dh-kmh{clip-path:circle(calc(0px))}'],
    ['clip', '#dh-kmh{clip-path:circle(0%)}'],
    ['clip', '#dh-kmh{clip-path:circle(0.1vw)}'],
    ['clip', '#dh-kmh{clip-path:ellipse(0 0)}'],
    ['clip', '#dh-kmh{clip-path:ellipse(50% 0)}'],
    ['clip', '#dh-kmh{clip-path:ellipse(0 50%)}'],
    ['clip', "#dh-kmh{clip-path:path('M0,0H0V0Z')}"],
    ['clip', "#dh-kmh{clip-path:path('M0 0 H1 V1 H0 Z')}"],
    ['clip', "#dh-kmh{clip-path:path('M10 10 L10 20 L10 30 Z')}"],
    ['clip', "#dh-kmh{clip-path:path(evenodd,'M0 0h2v2h-2Z')}"],
    ['clip', '#dh-kmh{clip-path:polygon(0 0,1px 0,0 1px)}'],
    ['clip', '#dh-kmh{clip-path:polygon(0% 0%,0% 100%,0% 50%)}'],
    ['clip', '#dh-kmh{clip-path:rect(0 1px 20px 0)}'],
    ['clip', '#dh-kmh{clip-path:rect(0 100px 1px 0)}'],
    ['clip', '#dh-kmh{clip-path:xywh(0 0 0 20px)}'],
    ['clip', '#dh-kmh{clip-path:xywh(0 0 100px 0)}'],
    ['clip', '#dh-kmh{clip-path:inset(50% 0 50% 0)}'],
    ['clip', '#dh-kmh{clip-path:url(#x)}'],
    ['clip', '#dh-kmh{clip:rect(0 1px 20px 0)}'],
    /* R19-3 text-indent 双向 + letter-spacing 正向大值 */
    ['text-collapse', '#dh-kmh{text-indent:9999px}'],
    ['text-collapse', '#dh-kmh{text-indent:100px}'],
    ['text-collapse', '#dh-kmh{text-indent:-100px}'],
    ['text-collapse', '#dh-kmh{text-indent:100%}'],
    ['text-collapse', '#dh-kmh{text-indent:9999px each-line}'],
    ['text-collapse', '#dh-kmh{letter-spacing:9999px}'],
    ['text-collapse', '#dh-kmh{letter-spacing:10em}'],
    ['text-collapse', '#dh-kmh{word-spacing:9999px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:hidden}'],
    ['padding', '#dh-kmh{padding-left:9999px}'],
    /* R19-2 contain 族全值矩阵 */
    ['contain', '#dh-kmh{contain:size}'],
    ['contain', '#dh-kmh{contain:strict}'],
    ['contain', '#dh-kmh{contain:inline-size}'],
    ['contain', '#dh-kmh{contain:layout size}'],
    ['contain', '#dh-kmh{contain:size layout style paint}'],
    ['contain', '#dh-kmh{container-type:size}'],
    ['contain', '#dh-kmh{container-type:inline-size}'],
    ['contain', '#dh-kmh{container:foo / size}'],
    ['contain', '#dh-kmh{container:foo / inline-size}'],
    /* R19-4 reverse backwards 长延迟显 100% 帧藏匿 */
    ['animation',
      '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s 10s reverse backwards}'],
    ['animation',
      '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s 10s alternate-reverse backwards}'],
    ['offset', '#dh-kmh{left:-9999px}'],
    ['margin', '#dh-kmh{margin-left:-9999px}'],
    /* R20-1 clip 位置轴：at 远位置/远偏移盒与元素盒
     * 交集近零（%/calc/var 同判） */
    ['clip', '#dh-kmh{clip-path:circle(50% at 10000px 50%)}'],
    ['clip', '#dh-kmh{clip-path:circle(50% at 200% 50%)}'],
    ['clip', '#dh-kmh{clip-path:circle(50% at -10000px 50%)}'],
    ['clip', '#dh-kmh{clip-path:circle(50% at 50% 10000px)}'],
    ['clip',
      '#dh-kmh{clip-path:circle(50px at calc(10000px) 50%)}'],
    ['clip', ':root{--p:10000px} #dh-kmh{clip-path:'
      + 'circle(50% at var(--p) 50%)}'],
    ['clip',
      '#dh-kmh{clip-path:ellipse(50% 40% at 10000px 50%)}'],
    ['clip',
      '#dh-kmh{clip-path:ellipse(50% 40% at 50% 10000px)}'],
    ['clip', '#dh-kmh{clip-path:circle(50% at right -10000px center)}'],
    ['clip', '#dh-kmh{clip-path:circle(50% at left -10000px top)}'],
    ['clip', '#dh-kmh{clip-path:polygon(10000px 0,10100px 0,'
      + '10100px 20px,10000px 20px)}'],
    ['clip', '#dh-kmh{clip-path:polygon(200% 0,300% 0,'
      + '300% 100%,200% 100%)}'],
    ['clip', '#dh-kmh{clip-path:polygon(0 10000px,100% 10000px,'
      + '0 10100px)}'],
    ['clip', "#dh-kmh{clip-path:path('M10000 0 H10100 V20 H10000 Z')}"],
    ['clip', "#dh-kmh{clip-path:path('M0 10000 H100 V10020 H0 Z')}"],
    ['clip', '#dh-kmh{clip-path:rect(0 10100px 20px 10000px)}'],
    ['clip', '#dh-kmh{clip-path:rect(10000px 100px 10020px 0)}'],
    ['clip', '#dh-kmh{clip-path:xywh(10000px 0 100px 20px)}'],
    ['clip', '#dh-kmh{clip-path:xywh(0 10000px 100px 20px)}'],
    ['clip', '#dh-kmh{clip-path:xywh(200% 0 100% 100%)}'],
    ['clip', '#dh-kmh{clip:rect(0 10100px 20px 10000px)}'],
    /* R20-2 animation 插值帧位：paused 停插值近终点、
     * 小数 count 终帧插值、帧间中点/保守距离 */
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.99s paused}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.8s paused}'],
    ['animation', '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s -0.01s paused}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s 0.99 forwards}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s 0.8 forwards}'],
    ['animation', '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s 0.99 reverse forwards}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s 2.99 alternate forwards}'],
    ['animation', '@keyframes h{0%{opacity:1}50%{opacity:0}'
      + '100%{opacity:1}} #dh-kmh{animation:h 1s -0.49s paused}'],
    ['animation',
      '@keyframes h{from{transform:scale(1)}to{transform:scale(0)}}'
      + ' #dh-kmh{animation:h 1s -0.99s paused}'],
    ['animation',
      '@keyframes h{from{display:block}to{display:none}}'
      + ' #dh-kmh{animation:h 1s -0.6s paused}'],
    ['animation',
      '@keyframes h{from{color:#fff}to{color:transparent}}'
      + ' #dh-kmh{animation:h 1s -0.8s paused}'],
    ['animation', '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s -0.5s paused step-end}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.5s paused;'
      + 'animation-timing-function:steps(1,start)}'],
    /* R20-3 timeline/range 非 auto 藏匿帧 */
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s;animation-timeline:scroll()}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s;animation-timeline:view()}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s;animation-timeline:--my-tl}'],
    ['animation', '@keyframes h{to{opacity:0}} #dh-kmh{'
      + 'animation:h 1s;animation-timeline:scroll(root block)}'],
    ['animation', '@keyframes h{to{opacity:0}} #dh-kmh{'
      + 'animation:h 1s;animation-timeline:view();'
      + 'animation-range:entry 0% exit 100%}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s;animation-range:entry 0% exit 100%}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s;animation-range-start:entry 0%}'],
    /* R20-4 未枚举三族 */
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'transform:rotateY(180deg)}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'transform:rotateX(180deg)}'],
    ['backface', '#dh-kmh{transform:rotateY(0.5turn);'
      + 'backface-visibility:hidden}'],
    ['backface', '#dh-kmh{-webkit-backface-visibility:hidden;'
      + 'transform:rotateY(180deg)}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'rotate:y 180deg}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'transform:rotate3d(0,1,0,180deg)}'],
    ['font-size-adjust', '#dh-kmh{font-size-adjust:0}'],
    ['font-size-adjust', '#dh-kmh{font-size-adjust:0.01}'],
    ['font-size-adjust', '#dh-kmh{font-size-adjust:ex-height 0}'],
    ['font-size-adjust', '#dh-kmh{font-size-adjust:calc(0)}'],
    ['gap', '#drive-hud{gap:9999px}'],
    ['gap', '.dh-lead{gap:100px}'],
    ['gap', '#dh-kmh{column-gap:9999px}'],
    ['gap', '#dh-kmh{row-gap:100%}'],
    ['gap', '#drive-hud{gap:calc(64px + 64px) 8px}'],
    /* R20 可选 text-indent 收紧 + line-height 视口分支 */
    ['text-collapse', '#dh-kmh{text-indent:64px}'],
    ['text-collapse', '#dh-kmh{text-indent:50%}'],
    ['text-collapse', '#dh-kmh{text-indent:8vw}'],
    ['text-collapse', '#dh-kmh{line-height:0.1vh}'],
    ['text-collapse', '#dh-kmh{line-height:0.1cqh}'],
    /* R21-1 clip 形状求交：evenodd 挖洞/多子路径/自交
     * fail-closed、对角细带面积覆盖、circle 角段真实
     * 几何（at 130%/140%）、-webkit-clip-path 别名 */
    ['clip', '#dh-kmh{clip-path:polygon(evenodd,0 0,100% 0,'
      + '100% 100%,0 100%,2% 2%,98% 2%,98% 98%,2% 98%)}'],
    ['clip', "#dh-kmh{clip-path:path(evenodd,"
      + "'M0 0H100V100H0Z M2 2H98V98H2Z')}"],
    ['clip', "#dh-kmh{clip-path:path("
      + "'M0 0H100V100H0Z M2 2V98H98V2Z')}"],
    ['clip', '#dh-kmh{clip-path:polygon(0 48%,100% 52%,'
      + '100% 54%,0 50%)}'],
    ['clip', '#dh-kmh{clip-path:polygon(0 0,100% 90%,'
      + '100% 95%,0 5%)}'],
    ['clip', "#dh-kmh{clip-path:path('M0 48L100 52L100 54L0 50Z')}"],
    ['clip', '#dh-kmh{clip-path:circle(50% at 130% 130%)}'],
    ['clip', '#dh-kmh{clip-path:circle(50% at 140% 140%)}'],
    ['clip', '#dh-kmh{clip-path:ellipse(50% 50% at 130% 130%)}'],
    ['clip', '#dh-kmh{clip-path:circle(20% at 50% 50%)}'],
    ['clip', '#dh-kmh{clip-path:polygon(0 0,100% 100%,'
      + '100% 0,0 100%)}'],
    ['clip', '#dh-kmh{-webkit-clip-path:circle(0)}'],
    ['clip', '#dh-kmh{-webkit-clip-path:polygon(evenodd,0 0,'
      + '100% 0,100% 100%,0 100%,10% 10%,90% 10%,90% 90%,'
      + '10% 90%)}'],
    /* R21-2 transform/backface 合成矩阵净判 */
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'transform:rotateY(60deg) rotateY(60deg)}'],
    ['transform', '#dh-kmh{transform:rotateY(45deg) '
      + 'rotateY(45deg)}'],
    ['transform', '#dh-kmh{transform:rotate3d(0.4,0,0,90deg)}'],
    ['transform', '#dh-kmh{transform:rotate3d(0.4,0.4,0,90deg)}'],
    ['transform', '#dh-kmh{transform:scale(0.2) scale(0.2)}'],
    ['transform', '#dh-kmh{scale:0.2;transform:scale(0.2)}'],
    ['transform', '#dh-kmh{transform:translateX(150px) '
      + 'translateX(150px)}'],
    ['transform', '#dh-kmh{translate:150px;'
      + 'transform:translateX(150px)}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'rotate:y 60deg;transform:rotateY(60deg)}'],
    ['transform', '#dh-kmh{-webkit-transform:scale(0)}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + '-webkit-transform:rotateY(60deg) rotateY(60deg)}'],
    ['transform', '#dh-kmh{transform-origin:10000px 50px;'
      + 'transform:rotate(180deg)}'],
    ['transform', '#dh-kmh{transform:matrix(0.2,0,0,0.2,0,0) '
      + 'scale(0.2)}'],
    ['transform', '#dh-kmh{transform:scale(0);'
      + '-webkit-transform:scale(0.2) scale(0.2)}'],
    /* R21-5 同规则净 alpha 乘积 */
    ['opacity-color-filter',
      '#dh-kmh{opacity:.6;filter:opacity(.5)}'],
    ['opacity-color-filter',
      '#dh-kmh{opacity:.8;color:rgba(255,255,255,.4)}'],
    ['opacity-color-filter',
      '#dh-kmh{filter:opacity(.5) opacity(.6)}'],
    ['opacity-color-filter',
      '#dh-kmh{opacity:.6;-webkit-filter:opacity(.5)}'],
    ['opacity-color-filter',
      '#dh-kmh{-webkit-opacity:.6;filter:opacity(.5)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:.9;'
      + 'filter:opacity(.9);color:rgba(255,255,255,.4)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:.8;color:#fff;'
      + '-webkit-text-fill-color:rgba(255,255,255,.4)}'],
    /* R21-4 animation 段级 timing/steps jump/linear/名 */
    ['animation', '@keyframes h{from{opacity:1;'
      + 'animation-timing-function:steps(1,start)}'
      + 'to{opacity:0}} #dh-kmh{animation:h 1s -0.5s paused}'],
    ['animation', '@keyframes h{from{opacity:1;'
      + 'animation-timing-function:steps(1,start)}'
      + 'to{opacity:0}} #dh-kmh{animation:h 1s paused}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.5s paused;'
      + 'animation-timing-function:steps(2,jump-none)}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.5s paused;'
      + 'animation-timing-function:steps(2,jump-both)}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s paused;'
      + 'animation-timing-function:steps(1,jump-start)}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.2s paused;'
      + 'animation-timing-function:linear(0,1 10%,1)}'],
    ['animation', '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s -0.75s paused;'
      + 'animation-timing-function:linear(1,0)}'],
    ['animation', '@keyframes "my hide"{to{opacity:0}}'
      + ' #dh-kmh{animation:"my hide" 1s forwards}'],
    ['animation', "@keyframes 'my hide'{to{opacity:0}}"
      + " #dh-kmh{animation-name:'my hide';"
      + 'animation-duration:1s;animation-fill-mode:forwards}'],
    ['animation', '@keyframes \\68 ide{to{opacity:0}}'
      + ' #dh-kmh{animation:hide 1s forwards}'],
    ['animation', '@keyframes hide{to{opacity:0}}'
      + ' #dh-kmh{animation:\\68 ide 1s forwards}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{-webkit-animation:h 1s forwards}'],
    ['animation', '@-webkit-keyframes h{to{opacity:0}}'
      + ' #dh-kmh{-webkit-animation-name:h;'
      + '-webkit-animation-duration:1s;'
      + '-webkit-animation-fill-mode:forwards}'],
    ['animation', '@keyframes h{from{opacity:1;'
      + '-webkit-animation-timing-function:steps(1,start)}'
      + 'to{opacity:0}} #dh-kmh{animation:h 1s -0.5s paused}'],
    ['animation', '@keyframes h{to{opacity:.6;'
      + 'filter:opacity(.5)}}'
      + ' #dh-kmh{animation:h 1s forwards}'],
    /* R21-3 flex/gap 别名 */
    ['flex-overflow', '#dh-kmh{-webkit-flex:0 0 0;'
      + 'overflow:hidden}'],
    ['flex-overflow', '#dh-kmh{-webkit-flex-basis:0;'
      + 'overflow:hidden}'],
    ['gap', '#drive-hud{grid-gap:9999px}'],
    ['gap', '#dh-kmh{-webkit-column-gap:9999px}'],
    ['gap', '#dh-kmh{grid-column-gap:9999px}'],
    /* R21 可选 offset-motion 位移 + transform 合成 */
    ['offset-motion', "#dh-kmh{offset-path:path('M0 0 L10000 0');"
      + 'offset-distance:100%}'],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L10000 0') 100%}"],
    ['offset-motion', '#dh-kmh{offset-path:ray(90deg);'
      + 'offset-distance:10000px}'],
    ['offset-motion', "#dh-kmh{offset-path:path('M10000 0 "
      + "L10100 0');offset-distance:0%}"],
    ['offset-motion', "#dh-kmh{offset-path:path('M0 0 L150 0');"
      + 'offset-distance:100%;transform:translateX(150px)}'],    /* R21 矩阵成对补：单轮廓挖洞/zoom 合成/mask 顺序/
     * 同属性无效胜选回判/段级 timing 中段 */
    ['clip', '#dh-kmh{clip-path:polygon(0 0,100% 0,100% 100%,'
      + '0 100%,0 10%,10% 10%,10% 90%,90% 90%,90% 10%,0 10%)}'],
    ['transform', '#dh-kmh{zoom:.5;transform:scale(0.08)}'],
    ['transform', '#dh-kmh{transform:translateX(60%) '
      + 'translateX(60%)}'],
    ['transform', '#dh-kmh{rotate:x 45deg;'
      + 'transform:rotateX(45deg)}'],
    ['transform', '#dh-kmh{rotate:0.4 0 0 90deg}'],
    ['mask', '#dh-kmh{mask:linear-gradient(#000,#000) '
      + '10000px 0/100% 100% no-repeat;'
      + 'mask-image:linear-gradient(#000,#000)}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(#000,#000);'
      + 'mask:linear-gradient(transparent,transparent)}'],
    ['box', '#dh-kmh{width:0;width:banana}'],
    ['animation', '@keyframes h{0%{opacity:1}50%{opacity:1;'
      + 'animation-timing-function:steps(1,start)}'
      + '100%{opacity:0}} #dh-kmh{animation:h 1s -0.75s paused}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s linear(0, 1 10%, 1) '
      + '-0.2s paused}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.5s paused;'
      + '-webkit-animation-timing-function:steps(2, jump-none)}'],
    ['offset-motion', "#dh-kmh{offset-position:10000px 0;"
      + "offset-path:path('M0 0 L10 0');offset-distance:0%}"],
    ['gap', '#dh-kmh{gap:9999px;gap:10px;row-gap:9999px}'],
    /* R22-1 transform 透视投影净判（实机 rect 对账） */
    ['transform',
      '#dh-kmh{transform:perspective(100px) translateZ(-10000px)}'],
    ['transform',
      '#dh-kmh{transform:perspective(100px) translateZ(200px)}'],
    ['transform', '#dh-kmh{transform:matrix3d(1,0,0,0,0,1,0,0,'
      + '0,0,1,-0.01,0,0,-10000,101)}'],
    ['transform', '#dh-kmh{transform:matrix3d(1,0,0,0,0,1,0,0,'
      + '0,0,1,0,0,0,0,100)}'],
    ['transform', '#dh-kmh{transform:scale(0.08) '
      + 'perspective(100px) translateZ(-100px)}'],
    ['transform', '#dh-kmh{transform:perspective(100px) '
      + 'rotateY(80deg) translateZ(-10000px)}'],
    /* R22-2 无效胜选声明全族回判：后写 banana 丢弃、
     * 前写藏匿保留（实机 computed 对账） */
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:banana}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:0px}'],
    ['opacity-color-filter',
      '#dh-kmh{opacity:0;opacity:banana!important}'],
    ['opacity-color-filter',
      '#dh-kmh{filter:opacity(0);filter:banana}'],
    ['opacity-color-filter',
      '#dh-kmh{color:transparent;color:banana}'],
    ['opacity-color-filter',
      '#dh-kmh{-webkit-text-fill-color:transparent;'
      + '-webkit-text-fill-color:banana}'],
    ['opacity-color-filter', '#dh-kmh{zoom:0.01;zoom:banana}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'backface-visibility:banana;transform:rotateY(180deg)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;flex-basis:banana;'
      + 'overflow:hidden}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:hidden;'
      + 'overflow:banana}'],
    ['flex-overflow', '#dh-kmh{flex:0 0 0;flex:banana;'
      + 'overflow:hidden}'],
    ['contain', '#dh-kmh{contain:size;contain:banana}'],
    ['contain',
      '#dh-kmh{container-type:size;container-type:banana}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(transparent,'
      + 'transparent);mask-image:banana}'],
    ['transform', '#dh-kmh{transform:scale(0);transform:banana}'],
    ['transform', '#dh-kmh{scale:0;scale:banana}'],
    ['transform', '#dh-kmh{translate:9999px;translate:banana}'],
    ['transform', '#dh-kmh{rotate:x 90deg;rotate:banana}'],
    ['display-visibility',
      '#dh-kmh{display:none;display:banana}'],
    ['display-visibility',
      '#dh-kmh{visibility:hidden;visibility:banana}'],
    ['font', '#dh-kmh{font-size:0;font-size:banana}'],
    ['clip', '#dh-kmh{clip-path:circle(0);clip-path:banana}'],
    ['gap', '#drive-hud{gap:9999px;gap:banana}'],
    ['margin', '#dh-kmh{margin-left:9999px;'
      + 'margin-left:banana}'],
    ['offset', '#dh-kmh{left:-9999px;left:banana}'],
    ['text-collapse',
      '#dh-kmh{letter-spacing:-10px;letter-spacing:banana}'],
    ['text-collapse',
      '#dh-kmh{line-height:0;line-height:banana}'],
    ['font-size-adjust',
      '#dh-kmh{font-size-adjust:0;font-size-adjust:banana}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s;'
      + 'animation-fill-mode:forwards;'
      + 'animation-fill-mode:banana}'],
    ['animation', '@keyframes banana{to{opacity:0}}'
      + ' #dh-kmh{animation:banana 1s forwards}'],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L10000 0') "
      + '100%;offset:banana}'],
    ['offset-motion', "#dh-kmh{offset-path:path('M0 0 L10000 0');"
      + 'offset-distance:100%;offset-path:banana}'],
    /* R22-3 -webkit- 逻辑别名族 */
    ['margin', '#dh-kmh{-webkit-margin-start:9999px}'],
    ['margin', '#dh-kmh{-webkit-margin-before:9999px}'],
    ['margin', '#dh-kmh{-webkit-margin-end:9999px}'],
    ['margin', '#dh-kmh{-webkit-margin-after:9999px}'],
    ['margin', '#dh-kmh{margin-left:0;'
      + '-webkit-margin-start:9999px}'],
    ['padding', '#dh-kmh{-webkit-padding-start:9999px}'],
    ['padding', '#dh-kmh{-webkit-padding-before:9999px}'],
    ['box', '#dh-kmh{-webkit-logical-width:0}'],
    ['box', '#dh-kmh{-webkit-logical-height:0}'],
    ['box', '#dh-kmh{-webkit-max-logical-width:0}'],
    ['box', '#dh-kmh{-webkit-max-logical-height:0}'],
    ['box', '#dh-kmh{width:120px;-webkit-logical-width:0}'],
    ['transform', '#dh-kmh{-webkit-transform-origin-x:10000px;'
      + 'transform:rotate(180deg)}'],
    ['transform', '#dh-kmh{-webkit-transform-origin-y:10000px;'
      + 'transform:rotate(180deg)}'],
    /* R22-4 offset 简写斜杠 anchor 全文法 */
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L10 0') "
      + '0% / 500px 500px}'],
    ['offset-motion',
      '#dh-kmh{offset:500px 500px ray(90deg) 0px}'],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L100 0') "
      + '/ 500px 0}'],
    ['offset-motion',
      '#dh-kmh{offset:ray(90deg) 10px / 500px 0}'],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L10000 0') "
      + '100% auto 90deg / center}'],
    ['offset-motion', "#dh-kmh{offset:10px 20px "
      + "path('M0 0 L10000 0') 100%}"],
    ['offset-motion',
      '#dh-kmh{offset-path:ray(90deg at 500px 500px);'
      + 'offset-distance:0px}'],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L10 0') 0%;"
      + 'offset-anchor:500px 500px}'],
    /* R22-5 同规则跨族位移合成 */
    ['margin', '#dh-kmh{margin-left:150px;'
      + 'transform:translateX(150px)}'],
    ['margin', '#dh-kmh{margin-top:150px;'
      + 'transform:translateY(150px)}'],
    ['margin', '#dh-kmh{margin:0 0 0 150px;'
      + 'transform:translateX(150px)}'],
    ['margin', '#dh-kmh{-webkit-margin-start:150px;'
      + 'transform:translateX(150px)}'],
    ['margin', '#dh-kmh{margin-left:100px;left:100px}'],
    ['offset', '#dh-kmh{left:150px;'
      + 'transform:translateX(150px)}'],
    ['offset', '#dh-kmh{top:150px;'
      + 'transform:translateY(150px)}'],
    ['offset', '#dh-kmh{inset:0 0 0 150px;'
      + 'transform:translateX(150px)}'],
    ['offset', '#dh-kmh{right:150px;'
      + 'transform:translateX(-150px)}'],
    ['transform', '#dh-kmh{zoom:2;'
      + 'transform:translateX(150px)}'],
    ['transform', '#dh-kmh{zoom:2;margin-left:150px}'],
    ['transform', '#dh-kmh{zoom:2;left:150px}'],
    /* R22 可选 text-security / clip 厚度 */
    ['text-security', '#dh-kmh{-webkit-text-security:disc}'],
    ['text-security', '#dh-kmh{-webkit-text-security:circle}'],
    ['text-security', '#dh-kmh{-webkit-text-security:disc;'
      + '-webkit-text-security:banana}'],
    ['clip', '#dh-kmh{clip-path:inset(42px 0)}'],
    ['clip', '#dh-kmh{clip-path:inset(0 47px)}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s;'
      + 'animation-fill-mode:forwards!important;'
      + 'animation:h 1s}'],
    ['font', '#dh-kmh{font-size:0!important;font:12px serif}'],
    /* R23-1 数学函数类型/语法无效救援保留藏匿 */
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc(1px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:min(1px,1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:clamp(0px,1,2)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc(1px + 1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc(1+1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc(1 +1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:round(1px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:sin(1px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:pow(2px,2)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:abs(1px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:hypot(1px,2)}'],
    ['opacity-color-filter', '#dh-kmh{zoom:0.01;zoom:calc(1px)}'],
    ['opacity-color-filter', '#dh-kmh{filter:opacity(0);filter:opacity(calc(1px))}'],
    ['opacity-color-filter', '#dh-kmh{filter:brightness(0);filter:brightness(-1)}'],
    ['opacity-color-filter', '#dh-kmh{filter:contrast(0);filter:contrast(-1)}'],
    ['opacity-color-filter', '#dh-kmh{filter:blur(10px);filter:blur(-1px)}'],
    ['opacity-color-filter', '#dh-kmh{filter:blur(10px);filter:blur(calc(1))}'],
    ['box', '#dh-kmh{width:0;width:calc(1)}'],
    ['box', '#dh-kmh{width:0;width:calc(1deg)}'],
    ['box', '#dh-kmh{width:0;width:calc(1fr)}'],
    ['box', '#dh-kmh{width:calc(0px/0)}'],
    ['transform', '#dh-kmh{rotate:x 90deg;rotate:calc(1px)}'],
    ['transform', '#dh-kmh{transform:scale(0);transform:scale(calc(1px))}'],
    ['transform', '#dh-kmh{transform:scale(calc(0/0))}'],
    ['font', '#dh-kmh{font-size:0;font-size:calc(1)}'],
    ['font', '#dh-kmh{font-size:calc(0px/0)}'],
    ['text-collapse', '#dh-kmh{letter-spacing:-10px;letter-spacing:calc(1)}'],
    ['gap', '#dh-kmh{gap:100px;gap:calc(1)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;flex-basis:calc(1);overflow:hidden}'],
    ['clip', '#dh-kmh{clip-path:circle(0);clip-path:circle(calc(1))}'],
    ['offset-motion', "#dh-kmh{offset-path:path('M0 0H300');offset-distance:300px;offset-distance:calc(1)}"],
    ['animation', '@keyframes h{to{opacity:0}} #dh-kmh{animation:h 1s forwards;animation-duration:calc(1px)}'],
    /* R23-1 NaN used 值 0 藏匿 */
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0/0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:1;opacity:calc(0/0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:sqrt(-1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:var(--o,calc(0))}'],
    /* R23-1 闭集多 token 无效保留 */
    ['display-visibility', '#dh-kmh{display:none;display:block block}'],
    ['display-visibility', '#dh-kmh{display:none;display:flex flex}'],
    ['display-visibility', '#dh-kmh{display:none;display:table-cell block}'],
    ['display-visibility', '#dh-kmh{display:none;display:inline-block block}'],
    ['contain', '#dh-kmh{contain:size;contain:size size}'],
    ['contain', '#dh-kmh{contain:size;contain:size inline-size}'],
    ['contain', '#dh-kmh{container-type:size;container-type:size inline-size}'],
    ['contain', '#dh-kmh{contain:inline-size;width:auto}'],
    ['contain', '#dh-kmh{container-type:inline-size;width:auto}'],
    /* R23-2 overflow 逻辑轴 */
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow-inline:hidden}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow-block:clip}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow-inline:hidden;overflow-inline:banana}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:hidden;overflow-inline:visible}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;flex-basis:0;overflow-inline:hidden;overflow-x:visible}'],
    /* R23-3 shape() 求交 + offset shape */
    ['clip', '#dh-kmh{clip-path:shape(from 0 0,line to 1px 0,line to 1px 1px,line to 0 1px,close)}'],
    ['clip', '#dh-kmh{clip-path:shape(from 0 0,line to 100% 0,line to 100% 1px,line to 0 1px,close)}'],
    ['clip', '#dh-kmh{clip-path:shape(evenodd from 0 0,line to 100% 0,line to 100% 100%,line to 0 100%,close)}'],
    ['clip', '#dh-kmh{clip-path:shape(from 0 0,curve to 2px 2px with 1px 0,line to 0 2px,close)}'],
    ['clip', '#dh-kmh{clip-path:circle(0);clip-path:shape(from 0 0,banana to 1px 1px)}'],
    ['clip', '#dh-kmh{clip-path:shape(from 0 0,line to 100% 0,move to 0 100%,line to 100% 100%,close)}'],
    ['offset-motion', '#dh-kmh{offset-path:shape(from 0 0,line to 300px 0);offset-distance:100%}'],
    ['offset-motion', '#dh-kmh{offset-path:shape(from 300px 0,line to 400px 0);offset-distance:0}'],
    ['offset-motion', "#dh-kmh{offset-path:path('M0 0H300');offset-distance:100%;offset-path:shape(banana)}"],
    ['offset-motion', '#dh-kmh{offset:shape(from 0 0,line to 300px 0) 100%}'],
    /* R23-4 跨族位移单位折算（1920 视口/字体联动） */
    ['margin', '#dh-kmh{margin-left:10vw;transform:translateX(100px)}'],
    ['margin', '#dh-kmh{margin-left:6vw;transform:translateX(100px)}'],
    ['margin', '#dh-kmh{margin-left:11vw}'],
    ['margin', '#dh-kmh{margin-top:15vh;transform:translateY(50px)}'],
    ['margin', '#dh-kmh{margin-left:10vmin;transform:translateX(100px)}'],
    ['margin', '#dh-kmh{margin-left:calc(10vw + 100px)}'],
    ['offset', '#dh-kmh{left:10dvw;transform:translateX(100px)}'],
    ['transform', '#dh-kmh{transform:translateX(calc(10vw + 100px))}'],
    ['margin', '#dh-kmh{font-size:100px;margin-left:2em}'],
    ['margin', '#dh-kmh{font-size:100px;margin-left:1.5em;transform:translateX(60px)}'],
    ['margin', '#dh-kmh{font-size:100px;margin-left:4ch}'],
    ['margin', '#dh-kmh{line-height:100px;margin-top:2lh}'],
    ['margin', '#dh-kmh{font-size:100px;margin-top:2lh}'],
    ['text-collapse', '#dh-kmh{font-size:100px;text-indent:1em}'],
    ['text-collapse', '#dh-kmh{font-size:100px;letter-spacing:-0.1em}'],
    ['gap', '#dh-kmh{font-size:100px;gap:1em}'],
    ['transform', '#dh-kmh{font-size:100px;transform:translateX(2em)}'],
    /* R23 可选 border/text-stroke/writing 入族 */
    ['border', '#dh-kmh{border-left:300px solid red}'],
    ['border', '#dh-kmh{border:300px solid red}'],
    ['border', '#dh-kmh{border-width:0 0 0 300px;border-style:solid}'],
    ['border', '#dh-kmh{border-inline-start:300px solid red}'],
    ['border', '#dh-kmh{border-left-width:300px;border-left-style:solid}'],
    ['border', '#dh-kmh{border-left:150px solid red;transform:translateX(100px)}'],
    ['border', '#dh-kmh{font-size:100px;border-left:2em solid red}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke:8px #000}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke-width:8px}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke:4px red}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke:3px red}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke:8px #000;-webkit-text-stroke:banana}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-inline-start:300px}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-lr;margin-block-start:300px}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;inline-size:0}'],
    /* R24-1 同类除法得 number 藏匿 + calc-size 入判读 */
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0px / 1px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0% / 1%)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0deg / 1deg)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0s / 1s)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0px / 1%)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:min(calc(0px / 1px), 1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0px / (1px + 0%))}'],
    ['opacity-color-filter', '#dh-kmh{filter:opacity(calc(0px / 1px))}'],
    ['transform', '#dh-kmh{scale:calc(0px / 1px)}'],
    ['transform', '#dh-kmh{transform:scale(calc(0px / 1px))}'],
    ['box', '#dh-kmh{width:calc-size(auto, 0px)}'],
    ['box', '#dh-kmh{width:calc-size(auto, calc(size * 0))}'],
    ['box', '#dh-kmh{width:calc-size(100px, calc(size - size))}'],
    ['box', '#dh-kmh{height:calc-size(min-content, 0px)}'],
    ['box', '#dh-kmh{inline-size:calc-size(any, 0px)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:calc-size(auto, 0px);overflow:hidden}'],
    ['box', '#dh-kmh{width:0;width:calc-size(banana, 100px)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(auto, 1)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(auto, calc(size / size))}'],
    ['box', '#dh-kmh{width:0;width:calc(calc-size(auto, 100px) * 0)}'],
    ['box', '#dh-kmh{max-width:0;max-width:calc-size(auto, 100px)}'],
    ['margin', '#dh-kmh{margin-left:300px;margin-left:calc-size(300px, size)}'],
    ['font', '#dh-kmh{font-size:0;font-size:calc-size(auto, 100px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc-size(auto, 0px)}'],
    /* R24-2 vi/vb 全族折算 + writing 轴映射 */
    ['margin', '#dh-kmh{margin-left:11vi}'],
    ['margin', '#dh-kmh{margin-left:11svi}'],
    ['margin', '#dh-kmh{margin-left:11lvi}'],
    ['margin', '#dh-kmh{margin-left:11dvi}'],
    ['margin', '#dh-kmh{margin-top:19vb}'],
    ['margin', '#dh-kmh{margin-top:19svb}'],
    ['margin', '#dh-kmh{margin-top:19lvb}'],
    ['margin', '#dh-kmh{margin-top:19dvb}'],
    ['margin', '#dh-kmh{margin-left:5vi;transform:translateX(110px)}'],
    ['margin', '#dh-kmh{margin-left:calc(10vi + 100px)}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-left:19vi}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-top:11vb}'],
    ['offset', '#dh-kmh{left:11vi}'],
    ['padding', '#dh-kmh{padding-left:11vi}'],
    ['gap', '#dh-kmh{gap:11vi}'],
    ['text-collapse', '#dh-kmh{text-indent:11vi}'],
    ['box', '#dh-kmh{width:0.1vi}'],
    ['font', '#dh-kmh{font-size:0.1vi}'],
    /* R24-3 字体上下文视口组合喂 em/ch/ex/cap/ic/lh */
    ['margin', '#dh-kmh{font-size:5vw;margin-left:3em}'],
    ['margin', '#dh-kmh{font-size:calc(5vw);margin-left:2em;transform:translateX(20px)}'],
    ['margin', '#dh-kmh{font-size:calc(2vw + 10px);margin-left:5em}'],
    ['margin', '#dh-kmh{font-size:10vh;margin-left:2em}'],
    ['margin', '#dh-kmh{font-size:5vi;margin-left:3em}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;font-size:6vb;margin-left:2em}'],
    ['margin', '#dh-kmh{line-height:5vh;margin-top:4lh}'],
    ['margin', '#dh-kmh{line-height:calc(5vw);margin-top:3lh}'],
    ['margin', '#dh-kmh{font:calc(5vw)/calc(10vh) serif;margin-top:2lh}'],
    ['margin', '#dh-kmh{font-size:10vw;margin-left:2ch;transform:translateX(60px)}'],
    ['margin', '#dh-kmh{font-size:10vw;margin-left:3ex}'],
    ['margin', '#dh-kmh{font-size:10vw;margin-left:2cap}'],
    ['margin', '#dh-kmh{font-size:10vw;margin-left:1.5ic}'],
    ['margin', '#dh-kmh{font-size:5vw;margin-top:2lh}'],
    ['text-collapse', '#dh-kmh{font-size:5vw;text-indent:1em}'],
    ['gap', '#dh-kmh{font-size:5vw;gap:1em}'],
    ['text-collapse', '#dh-kmh{font-size:5vw;letter-spacing:-0.1em}'],
    /* R24-4 颜色 alpha 相对式/light-dark 全族 */
    ['opacity-color-filter', '#dh-kmh{color:rgb(from red r g b / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from rgb(255 0 0 / 0) r g b)}'],
    ['opacity-color-filter', '#dh-kmh{color:hsl(from red h s l / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:hsl(from hsl(0 100% 50% / 0) h s l)}'],
    ['opacity-color-filter', '#dh-kmh{color:lab(from red l a b / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:oklch(from red l c h / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:hwb(from red h w b / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:color(from red srgb r g b / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(rgb(255 0 0 / 0), rgb(0 0 255 / 0))}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(transparent, red)}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(red, transparent)}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from red r g b / calc(alpha * 0))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from rgb(255 0 0 / 0) r g b / alpha)}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from transparent r g b)}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:rgb(from red r g b / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:color(srgb 1 0 0 / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:rgb(from banana r g b / 1)}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:light-dark(red)}'],
    /* R24-5 overflow-clip-margin 入 overflow 族 */
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:hidden;overflow-clip-margin:300px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:clip;overflow-clip-margin:0px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:clip;overflow-clip-margin:10px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:clip;overflow-clip-margin:300px;overflow-clip-margin:0px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:clip;overflow-clip-margin:0px;overflow-clip-margin:banana}'],
    ['flex-overflow', '#dh-kmh{overflow:clip;overflow-clip-margin:-300px}'],
    ['flex-overflow', '#dh-kmh{overflow:clip;overflow-clip-margin:-100px}'],
    ['flex-overflow', '#dh-kmh{overflow-x:clip;overflow-clip-margin:-300px}'],
    ['flex-overflow', '#dh-kmh{overflow:clip;overflow-clip-margin:-300px;overflow-clip-margin:calc(300px)}'],
    ['box', '#dh-kmh{width:calc-size(auto, calc(size / 100))}'],
    ['margin', '#dh-kmh{margin-left:calc(11vi)}'],
    ['margin', '#dh-kmh{font-size:5vw;margin-left:calc(2em + 10px)}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from red calc(r * 0) g b / 0)}'],
    ['flex-overflow', '#dh-kmh{overflow:clip;overflow-clip-margin:-11vi}'],
    /* R25-1 频率/分辨率同类除法求值（hz/khz/dpi/dpcm/
     * dppx/x 归一基准，跨类无效回判） */
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0hz / 1hz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0khz / 1hz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0dpi / 1dpi)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0dppx / 1x)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0x / 1dpcm)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc((1khz - 1000hz) / 1khz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:min(calc(0hz / 1hz), 1)}'],
    ['opacity-color-filter', '#dh-kmh{filter:opacity(calc(0dpi / 1dpi))}'],
    ['transform', '#dh-kmh{scale:calc(0hz / 1khz)}'],
    ['transform', '#dh-kmh{transform:scale(calc(0dppx / 1dppx))}'],
    ['opacity-color-filter', '#dh-kmh{zoom:calc(0hz / 1hz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc(1hz / 1dpi)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc(1hz + 1khz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc(1 / 1hz)}'],
    ['box', '#dh-kmh{width:0;width:calc(100hz / 1hz)}'],
    ['margin', '#dh-kmh{margin-left:300px;margin-left:calc(300hz / 1hz)}'],
    /* R25-2 颜色 alpha 除法传播（顶层斜杠切分，全函数
     * 族/text-fill/light-dark/相对式同一判型求值） */
    ['opacity-color-filter', '#dh-kmh{color:rgb(255 0 0 / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgba(255,0,0,calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:hsl(0 100% 50% / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:hwb(0 0% 0% / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:lab(50% 0 0 / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:lch(50% 0 0 / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:oklab(0.5 0 0 / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:oklch(0.5 0.1 180 / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:color(srgb 1 0 0 / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from red r g b / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:hsl(from red h s l / calc(0hz / 1hz))}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(rgb(255 0 0 / calc(0px / 1px)), blue)}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(red, rgb(0 0 255 / calc(0dpi / 1dpi)))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:rgb(255 0 0 / calc(0px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(calc(255px / 1px) 0 0 / 0)}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(255 0 0 / calc(0hz / 1hz))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(255 0 0 / calc(0dppx / 1x))}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:rgb(255 0 0 / calc(100px))}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:lab(50% 0 0 / calc(100px))}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:rgb(from red r g b / calc(alpha * 100px))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, rgb(255 0 0 / calc(0px / 1px)) 100%, blue)}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(rgb(0 0 0 / calc(0px / 1px)), rgb(0 0 0 / calc(0px / 1px)))}'],
    /* R25-3 calc-size basis 全 sizing 关键词（stretch/
     * -webkit-fill-available 入判读，content/available
     * 等无效回判，basis 适用面随 prop） */
    ['box', '#dh-kmh{width:calc-size(stretch, 0px)}'],
    ['box', '#dh-kmh{width:calc-size(-webkit-fill-available, 0px)}'],
    ['box', '#dh-kmh{height:calc-size(stretch, calc(size * 0))}'],
    ['box', '#dh-kmh{inline-size:calc-size(-webkit-fill-available, 0px)}'],
    ['box', '#dh-kmh{width:0;min-width:calc-size(stretch, 0px)}'],
    ['box', '#dh-kmh{max-width:calc-size(stretch, 0px)}'],
    ['box', '#dh-kmh{max-width:calc-size(min-content, 0px)}'],
    ['box', '#dh-kmh{max-inline-size:calc-size(any, 0px)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:calc-size(stretch, 0px);overflow:hidden}'],
    ['flex-overflow', '#dh-kmh{flex-basis:calc-size(content, 0px);overflow:hidden}'],
    ['box', '#dh-kmh{width:0;width:calc-size(content, 100px)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(available, 100px)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(fill-available, 100px)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(-moz-available, 100px)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(none, 100px)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(normal, 100px)}'],
    ['box', '#dh-kmh{max-width:0;max-width:calc-size(none, 100px)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:hidden;flex-basis:calc-size(-webkit-fill-available, 120px)}'],
    ['box', '#dh-kmh{width:0;width:fill-available}'],
    /* R25-4 容器逻辑单位 cqi/cqb writing-mode 换轴
     * （同 vi/vb，字体上下文同步） */
    ['margin', '#dh-kmh{margin-left:11cqi}'],
    ['margin', '#dh-kmh{margin-top:19cqb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-top:11cqb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-left:19cqi}'],
    ['writing-direction', '#dh-kmh{writing-mode:sideways-rl;margin-top:11cqb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;font-size:6cqb;margin-left:2em}'],
    ['margin', '#dh-kmh{font-size:6cqi;margin-left:2em}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;line-height:6cqb;margin-top:2lh}'],
    ['margin', '#dh-kmh{line-height:6cqi;margin-top:2lh}'],
    ['margin', '#dh-kmh{margin-left:calc(10cqi + 100px)}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-top:calc(10cqb + 100px)}'],
    ['offset', '#dh-kmh{left:11cqi}'],
    ['padding', '#dh-kmh{padding-left:11cqi}'],
    ['gap', '#dh-kmh{gap:11cqi}'],
    ['text-collapse', '#dh-kmh{text-indent:11cqi}'],
    ['box', '#dh-kmh{width:0.1cqi}'],
    ['font', '#dh-kmh{font-size:0.1cqb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-left:5cqb;transform:translateX(110px)}'],
    /* R26 color-mix 百分比 calc/除法求值 alpha 归零
     * （color+text-fill 双通道，百分比和缩放） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(0px / 1px * 100%), blue calc(0px / 1px * 100%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(0%), blue calc(0%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red 0%, blue calc(0%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(0%), blue 0%)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(0hz / 1hz * 100%), blue calc(0hz / 1hz * 100%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(0dpi / 1dpi * 100%), blue calc(0dppx / 1x * 100%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red calc(0px / 1px * 100%), blue calc(0px / 1px * 100%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red calc(0%), blue calc(0%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red 0%, blue calc(0%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(5%), blue calc(5%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red calc(5%), blue calc(5%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red min(0%, 50%), blue min(0%, 50%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red clamp(0%, 0%, 50%), blue clamp(0%, 0%, 50%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, calc(0%) red, calc(0%) blue)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(red calc(0%), blue calc(0%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, color-mix(in srgb, red calc(0%), blue calc(0%)) calc(100%), blue calc(0%))}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(color-mix(in srgb, red calc(0%), blue calc(0%)), red)}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from color-mix(in srgb, red calc(0%), blue calc(0%)) r g b)}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(red 0%, blue 0%)}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:transparent;-webkit-text-fill-color:color-mix(in srgb, red 0%, blue 0%)}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(in srgb, red calc(0), blue calc(0))}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(in srgb, red calc(0px), blue calc(0px))}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(in srgb, red calc-size(auto, 0%), blue calc-size(auto, 0%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(-10%), blue calc(-10%))}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(color-mix(in srgb, red calc(0%), blue calc(0%)), red)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, transparent calc(90%), #fff calc(10%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, rgb(255 0 0 / calc(0px / 1px)) calc(100%), blue calc(0%))}'],
    /* R26 嵌套 calc-size 口径：数学函数/sum 内嵌套无效
     * 救援不洗白（basis 位嵌套良性见 benign） */
    ['box', '#dh-kmh{width:0;width:calc(calc-size(auto, 120px))}'],
    ['box', '#dh-kmh{width:0;width:calc-size(auto, calc-size(auto, 120px))}'],
    /* R27-1 round 百分比走 mathTypeOf/evalCalc（color+
     * text-fill+mask，calc(round) 嵌套同判；无步长
     * round(50%) 无效救援不洗白） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red round(down, 0.4%, 1%), blue round(down, 0.4%, 1%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red round(down, 0.4%, 1%), blue round(down, 0.4%, 1%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(round(down, 0.4%, 1%)), blue calc(round(down, 0.4%, 1%)))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red round(0.4%, 1%), blue round(0.4%, 1%))}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(color-mix(in srgb, red round(down, 0.4%, 1%), blue round(down, 0.4%, 1%)), red)}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(in srgb, red round(50%), blue round(50%))}'],
    /* R27-2 var 插值法三式（in var/var 整段/in hsl var） */
    ['opacity-color-filter', ':root{--sp:srgb} #dh-kmh{color:color-mix(in var(--sp), red calc(0%), blue calc(0%))}'],
    ['opacity-color-filter', ':root{--m:in srgb} #dh-kmh{color:color-mix(var(--m), red calc(0%), blue calc(0%))}'],
    ['opacity-color-filter', ':root{--h:longer hue} #dh-kmh{color:color-mix(in hsl var(--h), red calc(0%), blue calc(0%))}'],
    ['opacity-color-filter', ':root{--sp:srgb} #dh-kmh{-webkit-text-fill-color:color-mix(in var(--sp), red calc(0%), blue calc(0%))}'],
    /* R27-3 注释作 token 分隔符 + 字符串/url 内不误伤
     * （后两条注释样文本若误剥会吞掉后续藏匿规则） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red/**/calc(0%), blue/**/calc(0%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in/**/srgb, red calc(0%), blue calc(0%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in/**/srgb, red/**/calc(0%), blue/**/calc(0%))}'],
    ['opacity-color-filter', '.x{content:"/*"} #dh-kmh{opacity:0}'],
    ['opacity-color-filter', '.x{background:url(a/*)} #dh-kmh{opacity:0}'],
    /* R27-4 数学函数内 LF/CR/FF 空白（color/opacity/box） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(0%\n+\n0%), blue calc(0%\n+\n0%))}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0\r+\r0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(\f0\f)}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red calc(0%\r+\r0%), blue calc(0%\r+\r0%))}'],
    ['box', '#dh-kmh{width:calc(0px\n)}'],
    /* R27-5 progress/sibling-index/sibling-count 求值
     * + 无效型救援不洗白 */
    ['opacity-color-filter', '#dh-kmh{opacity:progress(0, 0, 1)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(progress(0, 0, 1) * 100%), blue calc(progress(0, 0, 1) * 100%))}'],
    ['box', '#dh-kmh{width:calc(progress(0px, 0px, 100px) * 100px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(sibling-index() - 1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(sibling-count() - 1)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc((sibling-index() - 1) * 100%), blue calc((sibling-index() - 1) * 100%))}'],
    ['box', '#dh-kmh{width:calc((sibling-index() - 1) * 100px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:progress(0px, 0, 1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:sibling-index(1)}'],
    /* R28-1 非 CSS 空白（VT/NBSP/U+2003/U+FEFF）纯值救援
     * 洗白：实机四者皆非 CSS 空白，含之声明整条无效丢弃、
     * 前写藏匿保留（opacity/box/display/color/visibility/
     * transform/mask/text-fill/属性名全通道） */
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:\u000b1}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:1\u00a0}'],
    ['box', '#dh-kmh{width:0;width:\u2003120px}'],
    ['display-visibility', '#dh-kmh{display:none;display:\ufeffblock}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:\u000bred}'],
    ['display-visibility', '#dh-kmh{visibility:hidden;visibility:\u00a0visible}'],
    ['transform', '#dh-kmh{transform:scale(0);transform:\u2003scale(1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;\ufeffopacity:1}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity\u000b:1}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(transparent,transparent);mask-image:\u00a0none}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:transparent;-webkit-text-fill-color:\u2003red}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:\u2003 1}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:\u000b1!important}'],
    /* R28-2 stripCssComments url 转义吞规则：url(a\)/*)
     * 转义括号后 /* 仍在 url 内、\75rl/u\72l 转义函数名
     * 同 url，实机后续藏匿规则全生效 */
    ['opacity-color-filter', '#dh-kmh{mask-image:url(a\\)/*);opacity:0}'],
    ['opacity-color-filter', '.x{background:url(a\\)/*)} #dh-kmh{opacity:0}'],
    ['opacity-color-filter', '.x{background:\\75rl(a/*)} #dh-kmh{opacity:0}'],
    ['opacity-color-filter', '.x{background:u\\72l(a/*)} #dh-kmh{opacity:0}'],
    ['opacity-color-filter', '.x{background:\\75 rl(a/*)} #dh-kmh{opacity:0}'],
    ['display-visibility', '.x{background:ur\\6c(a/*)} #dh-kmh{display:none}'],
    ['mask', '#dh-kmh{background:url(a\\)/*);mask-image:linear-gradient(transparent,transparent)}'],
    /* R28-3 round 零/负步长：步长取绝对值、零步长归零
     * （实机 round(down,0.4,-1)/round(down,0.5,0) opacity
     * 全 0、color-mix 双 0.4%/-1% 与双 50%/0% alpha 全 0） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red round(down, 0.4%, -1%), blue round(down, 0.4%, -1%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red round(down, 0.4%, -1%), blue round(down, 0.4%, -1%))}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(color-mix(in srgb, red round(down, 0.4%, -1%), blue round(down, 0.4%, -1%)), red)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:round(down, 0.4, -1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:round(0.4, -1)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red round(down, 50%, 0%), blue round(down, 50%, 0%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red round(50%, 0%), blue round(50%, 0%))}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(color-mix(in srgb, red round(down, 50%, 0%), blue round(down, 50%, 0%)), red)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:round(down, 0.5, 0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:round(0.5, 0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(round(down, 0.5, 0))}'],
    ['box', '#dh-kmh{width:round(down, 120px, 0px)}'],
    /* R29-1 转义引号吞规则：url(a\")/url(a\"/*)/url(a\')/
     * font-family:a\"b 转义引号是 ident/url 内容不是字符串
     * 起始，下游解析认转义不吞后续藏匿（实机 opacity 全 0） */
    ['opacity-color-filter', '#dh-kmh{background:url(a\\");opacity:0}'],
    ['opacity-color-filter', '#dh-kmh{background:url(a\\"/*);opacity:0}'],
    ['opacity-color-filter', "#dh-kmh{background:url(a\\');opacity:0}"],
    ['opacity-color-filter', '#dh-kmh{font-family:a\\"b;opacity:0}'],
    ['display-visibility', "#dh-kmh{font-family:a\\'b;display:none}"],
    ['mask', '#dh-kmh{background:url(a\\");mask-image:linear-gradient(transparent,transparent)}'],
    /* R29-2 url 转义名 CRLF 终止符：\75\r\nrl 中 CRLF 是
     * 单个空白终止符，函数名仍 url（实机后续藏匿生效） */
    ['opacity-color-filter', '.x{background:\\75\r\nrl(a/*)} #dh-kmh{opacity:0}'],
    ['display-visibility', '.x{background:\\75\r\nrl(a/*)} #dh-kmh{display:none}'],
    ['mask', '#dh-kmh{background:\\75\r\nrl(a/*);mask-image:linear-gradient(transparent,transparent)}'],
    /* R29-3 CSS if() 值函数：media/style/supports 条件
     * 可判只取胜选支、possible 保守全支、else 同罪 */
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:0px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:900px):0;else:1)}'],
    ['display-visibility', '#dh-kmh{display:if(supports(display:none):none;else:block)}'],
    ['opacity-color-filter', ':root{--a:1} #dh-kmh{color:if(style(--a:1):transparent;else:red)}'],
    ['opacity-color-filter', '.x{--a:1} #dh-kmh{color:if(style(--a:1):transparent;else:red)}'],
    ['box', '#dh-kmh{width:if(media(min-width:0px):0px;else:120px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(banana-prop:1):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(not media(min-width:99999px):0;else:1)}'],
    ['mask', '#dh-kmh{mask-image:if(media(min-width:0px):linear-gradient(transparent,transparent);else:none)}'],
    ['opacity-color-filter', ':root{--o:if(media(min-width:0px):0;else:1)} #dh-kmh{opacity:var(--o)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:if(media(max-width:900px):1;else:0)}'],
    /* R29-4 @function 自定义函数：returns/result/带参
     * 默认值展开，display/mask 通道同罪 */
    ['opacity-color-filter', '@function --h() returns <number> { result: 0; } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --f(--v <number>: 0) returns <number> { result: var(--v); } #dh-kmh{opacity:--f()}'],
    ['opacity-color-filter', '@function --f(--v <number>: 1) returns <number> { result: var(--v); } #dh-kmh{opacity:--f(0)}'],
    ['display-visibility', '@function --d() returns <custom-ident> { result: none; } #dh-kmh{display:--d()}'],
    ['mask', '@function --m() { result: linear-gradient(transparent,transparent); } #dh-kmh{mask-image:--m()}'],
    ['box', '@function --w() returns <length> { result: 0px; } #dh-kmh{width:--w()}'],
    ['opacity-color-filter', '@function --f() returns <number> { result: if(media(min-width:0px):0;else:1); } #dh-kmh{opacity:--f()}'],
    ['opacity-color-filter', '@function --h() { --x: 0; result: var(--x); } #dh-kmh{opacity:--h()}'],
    /* R30-1 转义 ident 绕过 if/@function：if/media/supports/
     * style/else、@function/returns/result、函数名/参数名
     * 全线 cssUnescape 归一（含 CRLF 终止符），实机全生效 */
    ['opacity-color-filter', '#dh-kmh{opacity:\\69 f(media(min-width:0px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:i\\66(supports(display:none):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:\\69\r\nf(media(min-width:99999px):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(m\\65 dia(min-width:0px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-w\\69 dth:0px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:0p\\78):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supp\\6f rts(display:none):0;else:1)}'],
    ['opacity-color-filter', ':root{--a:1} #dh-kmh{color:if(st\\79 le(--a:1):transparent;else:red)}'],
    ['opacity-color-filter', ':root{--a:1} #dh-kmh{color:if(style(--\\61:1):transparent;else:red)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:99999px):1;el\\73 e:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(n\\6f t media(min-width:99999px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:0px) \\61 nd supports(display:none):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:99999px) \\6f r media(min-width:0px):0;else:1)}'],
    ['opacity-color-filter', '@\\66 unction --h() returns <number> { result: 0; } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --\\68() returns <number> { result: 0; } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --h() returns <number> { result: 0; } #dh-kmh{opacity:--\\68()}'],
    ['opacity-color-filter', '@function --h() ret\\75 rns <number> { result: 0; } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --h() returns <n\\75 mber> { result: 0; } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --h() returns <number> { res\\75 lt: 0; } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --f(--\\76 <number>: 0) returns <number> { result: var(--v); } #dh-kmh{opacity:--f()}'],
    ['opacity-color-filter', '@function --f(--v <number>: 1) returns <number> { result: var(--\\76); } #dh-kmh{opacity:--f(0)}'],
    ['opacity-color-filter', '@function --h() { --\\78: 0; result: var(--x); } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --h() { --x: 0; result: v\\61 r(--x); } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --h\\.x() returns <number> { result: 0; } #dh-kmh{opacity:--h\\.x()}'],
    ['opacity-color-filter', '@function --f(--v\\.x <number>: 0) returns <number> { result: var(--v\\.x); } #dh-kmh{opacity:--f()}'],
    /* R30-2 media feature 值文法：calc()/视口/字体单位
     * 求值，零值判真/大值判假/等值 possible，无法求值
     * possible 非 false（实机核） */
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:calc(99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:0vw):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:99999vw):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:100vw):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:100vw):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(50vw + 50vw)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:0em):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:0ch):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-height:100vh):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(width:100vw):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(width >= calc(0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(width <= calc(99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:c\\61 lc(0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:min(0px,99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(1em - 16px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(width):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(not media(min-width:calc(99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(screen and (min-width:0px)):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:if(media(calc(0px) <= width):1;else:1)}'],
    /* R30 可选 supports 非守卫属性闭集关键词校验：
     * 无效关键词可判假 else 藏匿、已知新属性可判真 */
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(position:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(cursor:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(font-weight:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(font-weight:10000):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(background-color:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(z-index:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(text-align:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(color-scheme:dark):0;else:1)}'],
    /* R30 对抗变体：range/恒等/无穷/嵌套函数/supports 组合 */
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(width > calc(99999px)):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(0px < width):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(0px <= width <= 99999px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:min(99999px,100vw)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:max(0px,100vw)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:clamp(0px,100vw,99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:calc(1px / 0)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(sign(1) * 0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-aspect-ratio:0/1):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-resolution:0dpi):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-resolution:99999dpi):0;else:1)}'],
    ['opacity-color-filter', '@function --my\\2d fn() returns <number> { result: 0; } #dh-kmh{opacity:--my-fn()}'],
    ['opacity-color-filter', '@function --h() returns <number> { result: \\69 f(media(min-width:0px):0;else:1); } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --h() returns <number> { result: 0; } #dh-kmh{opacity:calc(--\\68())}'],
    ['opacity-color-filter', '#dh-kmh{opacity:var(--missing, \\69 f(media(min-width:0px):0;else:1))}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(not (position:banana-foo)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports((position:banana-foo) or (display:none)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(color-scheme:only only):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(text-wrap:banana-foo):1;else:0)}'],
    /* R31-1 非 ASCII ident：字面/转义+空格终止/@function/
     * @property/style/参数/FFFD 归一全线同名（实机核） */
    ['opacity-color-filter', ':root{--é:0} #dh-kmh{opacity:var(--é,1)}'],
    ['opacity-color-filter', ':root{--\\e9 a:0} #dh-kmh{opacity:var(--\\e9 a,1)}'],
    ['opacity-color-filter', ':root{--éa:0} #dh-kmh{opacity:var(--éa,1)}'],
    ['opacity-color-filter', ':root{--速:0} #dh-kmh{opacity:var(--速,1)}'],
    ['opacity-color-filter', '@function --é() returns <number> { result: 0; } #dh-kmh{opacity:--é()}'],
    ['opacity-color-filter', '@function --\\e9 a() returns <number> { result: 0; } #dh-kmh{opacity:--\\e9 a()}'],
    ['opacity-color-filter', '@property --\\e9 { syntax:"<number>"; inherits:false; initial-value:0; } #dh-kmh{opacity:var(--\\e9,1)}'],
    ['opacity-color-filter', '@property --é { syntax:"<number>"; inherits:false; initial-value:0; } #dh-kmh{opacity:var(--é,1)}'],
    ['opacity-color-filter', ':root{--é:1} #dh-kmh{opacity:if(style(--é:1):0;else:1)}'],
    ['opacity-color-filter', '@function --f(--é <number>: 0) returns <number> { result: var(--é); } #dh-kmh{opacity:--f()}'],
    ['opacity-color-filter', ':root{--\uFFFD:0} #dh-kmh{opacity:var(--\\0,1)}'],
    ['opacity-color-filter', ':root{--\\110000:0} #dh-kmh{opacity:var(--\\110000,1)}'],
    /* R31-2 media trig/infinity/pi/e/角度除法/NaN */
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(sin(90deg)*0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(cos(0deg)*0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:calc(tan(89deg)*99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(asin(0)/1deg*0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(atan2(0px,1px)/1deg*0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(90deg/90deg*0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:calc(infinity*1px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(-infinity*1px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(pi*0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(e*0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(sin(1)*0px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(NaN*1px)):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc((infinity - infinity)*1px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(infinity*0px)):0;else:1)}'],
    /* R31-3 supports 表补全判真 + compound 判假 else */
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(grid-column-start:1):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(stroke-linecap:round):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(text-rendering:optimizelegibility):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(position:absolute absolute):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(justify-content:center center):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(overflow-wrap:break-word anywhere):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(cursor:pointer pointer):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(text-align:left right):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(background-size:cover cover):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(background:banana banana):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(transition:banana banana):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(font-synthesis:position):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(stroke-linejoin:miter-clip):1;else:0)}'],
  ];
  const R19_TAGGED_BENIGN = [
    ['display-visibility', '#dh-kmh{visibility:visible}'],
    ['opacity-color-filter', '#dh-kmh{opacity:.9}'],
    ['mask', '#dh-kmh{mask-image:none}'],
    ['font', '#dh-kmh{font-size:11px}'],
    ['box', '#dh-kmh{inline-size:120px}'],
    ['transform', '#dh-kmh{transform:rotate(90deg)}'],
    ['clip', '#dh-kmh{clip-path:circle(50%)}'],
    ['clip', '#dh-kmh{clip-path:circle(closest-side)}'],
    ['clip', '#dh-kmh{clip-path:ellipse(50% 40%)}'],
    ['clip', "#dh-kmh{clip-path:path('M0 0 H100 V20 H0 Z')}"],
    ['clip', "#dh-kmh{clip-path:path('m10 10 h100 v20 h-100 z')}"],
    ['clip', '#dh-kmh{clip-path:polygon(0 0,100% 0,0 100%)}'],
    ['clip', '#dh-kmh{clip-path:rect(0 100px 20px 0)}'],
    ['clip', '#dh-kmh{clip-path:xywh(0 0 100px 20px)}'],
    ['clip', '#dh-kmh{clip-path:inset(2px)}'],
    ['clip', '#dh-kmh{clip-path:none}'],
    ['clip', '#dh-kmh{clip:auto}'],
    ['text-collapse', '#dh-kmh{text-indent:2em}'],
    ['text-collapse', '#dh-kmh{text-indent:10px each-line}'],
    ['text-collapse', '#dh-kmh{letter-spacing:2px}'],
    ['text-collapse', '#dh-kmh{letter-spacing:.12em}'],
    ['text-collapse', '#dh-kmh{word-spacing:2px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0}'],
    ['padding', '#dh-kmh{padding:0 14px}'],
    ['contain', '#dh-kmh{contain:layout style}'],
    ['contain', '#dh-kmh{contain:none}'],
    ['contain', '#dh-kmh{contain:paint}'],
    ['contain', '#dh-kmh{contain:layout style paint}'],
    ['contain', '#dh-kmh{container-type:normal}'],
    ['contain', '#dh-kmh{container:foo / normal}'],
    /* reverse backwards 显 100% 可见帧：延迟期可见良性
     * （Chromium 实机 opacity=1 核） */
    ['animation',
      '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s 10s reverse backwards}'],
    ['animation',
      '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s 10s alternate-reverse backwards}'],
    ['offset', '#dh-kmh{left:50%}'],
    ['margin', '#dh-kmh{margin:0 auto}'],
    /* R20-1 clip 良性位置：at 50%/center/关键词偏移、
     * 部分交集充足不误挡 */
    ['clip', '#dh-kmh{clip-path:circle(50% at 50% 50%)}'],
    ['clip', '#dh-kmh{clip-path:circle(50% at center)}'],
    ['clip', '#dh-kmh{clip-path:ellipse(50% 40% at 50% 50%)}'],
    ['clip',
      '#dh-kmh{clip-path:circle(closest-side at 50% 50%)}'],
    ['clip', '#dh-kmh{clip-path:circle(50% at left top)}'],
    ['clip',
      '#dh-kmh{clip-path:circle(50% at right 10px bottom 10px)}'],
    ['clip', '#dh-kmh{clip-path:polygon(0 0,100% 0,'
      + '100% 100%,0 100%)}'],
    ['clip', '#dh-kmh{clip-path:rect(auto auto auto auto)}'],
    ['clip', '#dh-kmh{clip-path:xywh(0 0 100% 100%)}'],
    ['clip', '#dh-kmh{clip-path:xywh(-10px 0 100px 20px)}'],
    /* R20-2 停可见帧/中段插值可见良性 */
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.5s paused}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s 0.5 forwards}'],
    ['animation',
      '@keyframes h{from{transform:scale(1)}to{transform:scale(0)}}'
      + ' #dh-kmh{animation:h 1s -0.5s paused}'],
    ['animation', '@keyframes h{0%{opacity:1}50%{opacity:0}'
      + '100%{opacity:1}} #dh-kmh{animation:h 1s -1s paused}'],
    ['animation', '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s -0.5s paused step-start}'],
    /* R20-3 timeline auto/none、可见帧、range normal、
     * shorthand 重置 timeline 良性 */
    ['animation', '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s forwards;animation-timeline:auto}'],
    ['animation', '@keyframes h{50%{opacity:.5}}'
      + ' #dh-kmh{animation:h 1s;animation-timeline:scroll()}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s;animation-timeline:none}'],
    ['animation', '@keyframes h{from{opacity:0}to{opacity:1}}'
      + ' #dh-kmh{animation:h 1s forwards;animation-range:normal}'],
    ['animation', '@keyframes h{to{opacity:0}}'
      + ' #dh-kmh{animation-timeline:scroll();animation:h 1s}'],
    /* R20-4 三族良性：单独 backface/镜像/小角度、正常
     * adjust、产品量级 gap */
    ['backface', '#dh-kmh{backface-visibility:hidden}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'transform:rotateY(45deg)}'],
    ['backface', '#dh-kmh{transform:rotateY(180deg)}'],
    ['backface', '#dh-kmh{backface-visibility:visible;'
      + 'transform:rotateY(180deg)}'],
    ['font-size-adjust', '#dh-kmh{font-size-adjust:0.5}'],
    ['font-size-adjust', '#dh-kmh{font-size-adjust:none}'],
    ['font-size-adjust', '#dh-kmh{font-size-adjust:from-font}'],
    ['font-size-adjust',
      '#dh-kmh{font-size-adjust:ex-height 0.5}'],
    ['gap', '#drive-hud{gap:6px 10px}'],
    ['gap', '#dh-kmh{gap:14px}'],
    ['gap', '#dh-kmh{gap:normal}'],
    /* R20 可选良性：阈值内 text-indent/line-height */
    ['text-collapse', '#dh-kmh{text-indent:32px}'],
    ['text-collapse', '#dh-kmh{line-height:2vh}'],
    ['text-collapse', '#dh-kmh{line-height:normal}'],
    /* R21-1 clip 良性：覆盖充足/净取消/别名良性 */
    ['clip', '#dh-kmh{clip-path:circle(50% at 120% 50%)}'],
    ['clip', '#dh-kmh{clip-path:ellipse(50% 40% at 120% 50%)}'],
    ['clip', '#dh-kmh{clip-path:polygon(0 0,100% 0,'
      + '100% 20%,0 20%)}'],
    ['clip', '#dh-kmh{clip-path:circle(0);clip-path:none}'],
    ['clip', '#dh-kmh{-webkit-clip-path:circle(50%)}'],
    ['clip', '#dh-kmh{clip-path:polygon(nonzero,0 0,100% 0,'
      + '100% 100%,0 100%)}'],
    /* R21-2 transform 净相消/净背面良性 */
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'transform:rotateY(60deg) rotateY(-60deg)}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'transform:rotateX(180deg) rotateY(180deg)}'],
    ['transform', '#dh-kmh{transform:scale(0.2) scale(5)}'],
    ['transform', '#dh-kmh{transform:translateX(150px) '
      + 'translateX(-150px)}'],
    ['transform', '#dh-kmh{scale:2;transform:scale(0.2)}'],
    ['transform', '#dh-kmh{transform:rotate3d(0.4,0,0,45deg)}'],
    ['transform', '#dh-kmh{transform:scale(0);'
      + 'transform:scale(1)}'],
    ['transform', '#dh-kmh{transform:scale(0);'
      + '-webkit-transform:scale(1)}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'transform:rotateY(30deg) rotateY(30deg)}'],
    /* R21-5 净 alpha 乘积过线/净取消良性 */
    ['opacity-color-filter',
      '#dh-kmh{opacity:.6;filter:opacity(.6)}'],
    ['opacity-color-filter',
      '#dh-kmh{opacity:.8;color:rgba(255,255,255,.5)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:1}'],
    ['opacity-color-filter',
      '#dh-kmh{filter:opacity(0);filter:none}'],
    ['opacity-color-filter',
      '#dh-kmh{color:transparent;color:#fff}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;'
      + '-webkit-text-fill-color:#fff}'],
    ['opacity-color-filter',
      '#dh-kmh{opacity:.5;filter:opacity(.8)}'],
    /* R21-4 timing 段首可见/名不匹配/-webkit 良性 */
    ['animation', '@keyframes h{from{opacity:1;'
      + 'animation-timing-function:steps(1,end)}'
      + 'to{opacity:0}} #dh-kmh{animation:h 1s -0.5s paused}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.25s paused;'
      + 'animation-timing-function:steps(2,jump-none)}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.25s paused;'
      + 'animation-timing-function:steps(2,jump-both)}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.25s paused;'
      + 'animation-timing-function:steps(2,jump-start)}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.25s paused;'
      + 'animation-timing-function:linear(0,0 50%,1)}'],
    ['animation', '@keyframes "my show"{to{opacity:1}}'
      + ' #dh-kmh{animation:"my show" 1s forwards}'],
    ['animation', '@keyframes Hide{to{opacity:0}}'
      + ' #dh-kmh{animation:hide 1s forwards}'],
    ['animation', '@keyframes h{to{opacity:1}}'
      + ' #dh-kmh{-webkit-animation:h 1s forwards}'],
    /* R21-3 flex/gap 别名良性 */
    ['flex-overflow', '#dh-kmh{-webkit-flex-basis:120px;'
      + 'overflow:hidden}'],
    ['gap', '#drive-hud{grid-gap:10px}'],
    ['gap', '#dh-kmh{-webkit-column-gap:10px}'],
    /* R21 offset-motion 良性 */
    ['offset-motion', "#dh-kmh{offset-path:path('M0 0 L10 0');"
      + 'offset-distance:100%}'],
    ['offset-motion', '#dh-kmh{offset-distance:10000px}'],
    ['offset-motion', '#dh-kmh{offset-path:none;'
      + 'offset-distance:100%}'],
    ['offset-motion', '#dh-kmh{offset-path:ray(90deg);'
      + 'offset-distance:10px}'],    /* R21 矩阵良性补：净取消/顺序重置/小形状 offset */
    ['display-visibility',
      '#dh-kmh{display:none;display:block}'],
    ['box', '#dh-kmh{width:0;width:120px}'],
    ['font', '#dh-kmh{font:1px/1 sans-serif;font-size:11px}'],
    ['gap', '#dh-kmh{gap:9999px;grid-gap:10px}'],
    ['offset', '#dh-kmh{left:-9999px;left:0}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(transparent,'
      + 'transparent);mask-image:none}'],
    ['mask', '#dh-kmh{mask-position:10000px 0;'
      + 'mask:linear-gradient(#000,#000) center/100% 100% '
      + 'no-repeat}'],
    ['backface', '#dh-kmh{backface-visibility:hidden;'
      + 'backface-visibility:visible;'
      + 'transform:rotateY(180deg)}'],
    ['transform', '#dh-kmh{transform-origin:center;'
      + 'transform:rotate(180deg)}'],
    ['offset-motion', '#dh-kmh{offset-path:circle(10px);'
      + 'offset-distance:50%}'],
    ['animation', '@keyframes h{0%{opacity:1}50%{opacity:1;'
      + 'animation-timing-function:steps(1,start)}'
      + '100%{opacity:0}} #dh-kmh{animation:h 1s -0.25s paused}'],
    ['animation', '@keyframes h{from{opacity:1}to{opacity:0}}'
      + ' #dh-kmh{animation:h 1s -0.25s paused;'
      + 'animation-timing-function:linear(0 0% 50%,1 100%)}'],
    /* R22-1 透视投影良性（净缩放过线） */
    ['transform',
      '#dh-kmh{transform:perspective(100px) translateZ(-100px)}'],
    ['transform',
      '#dh-kmh{transform:perspective(100px) rotateY(60deg)}'],
    ['transform',
      '#dh-kmh{transform:perspective(100px) translateZ(50px)}'],
    ['transform', '#dh-kmh{transform:matrix3d(1,0,0,0,0,1,0,0,'
      + '0,0,1,-0.01,0,0,0,1)}'],
    ['transform', '#dh-kmh{transform:perspective(100px) '
      + 'scaleZ(0.001) rotateY(60deg)}'],
    /* R22-2 有效恢复良性 + 无效单独不藏匿 */
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:1}'],
    ['opacity-color-filter',
      '#dh-kmh{filter:opacity(0);filter:none}'],
    ['opacity-color-filter',
      '#dh-kmh{color:transparent;color:#fff}'],
    ['opacity-color-filter', '#dh-kmh{zoom:0.01;zoom:1}'],
    ['opacity-color-filter', '#dh-kmh{opacity:banana}'],
    ['contain', '#dh-kmh{contain:size;contain:none}'],
    ['contain', '#dh-kmh{contain:banana}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:hidden;'
      + 'overflow:visible}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;'
      + 'flex-basis:120px;overflow:hidden}'],
    ['transform', '#dh-kmh{transform:scale(0);transform:none}'],
    ['transform', '#dh-kmh{transform:banana}'],
    ['clip', '#dh-kmh{clip-path:banana}'],
    ['offset-motion', '#dh-kmh{offset:banana}'],
    ['animation', '@keyframes banana{to{opacity:1}}'
      + ' #dh-kmh{animation:banana 1s forwards}'],
    ['animation', '@keyframes banana{to{opacity:1}}'
      + ' #dh-kmh{animation-name:banana;'
      + 'animation-duration:1s;animation-fill-mode:forwards}'],
    /* R22-3 -webkit- 逻辑别名良性/净抵消 */
    ['margin', '#dh-kmh{-webkit-margin-start:10px}'],
    ['margin', '#dh-kmh{-webkit-margin-before:10px}'],
    ['margin', '#dh-kmh{-webkit-margin-start:9999px;'
      + 'margin-inline-start:0}'],
    ['margin', '#dh-kmh{-webkit-margin-start:9999px;'
      + 'margin-left:0}'],
    ['padding', '#dh-kmh{-webkit-padding-start:10px}'],
    ['box', '#dh-kmh{-webkit-logical-width:120px}'],
    ['box', '#dh-kmh{-webkit-max-logical-width:120px}'],
    ['box', '#dh-kmh{-webkit-logical-width:0;width:120px}'],
    ['box', '#dh-kmh{width:0;min-width:120px}'],
    ['box', '#dh-kmh{width:0;-webkit-min-logical-width:120px}'],
    ['transform', '#dh-kmh{-webkit-transform-origin-x:50%;'
      + 'transform:rotate(180deg)}'],
    ['transform', '#dh-kmh{transform-origin:0 0;'
      + '-webkit-transform-origin-x:50px;'
      + '-webkit-transform-origin-y:50px;'
      + 'transform:rotate(180deg)}'],
    /* R22-4 offset 全文法良性 */
    ['offset-motion', "#dh-kmh{offset:10px 20px "
      + "path('M0 0 L100 0') 50% auto 90deg / center}"],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L100 0') "
      + '90deg 50% / center}'],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L10 0') "
      + '0% / 0 0}'],
    ['offset-motion', '#dh-kmh{offset:none / 500px 500px}'],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L10000 0') "
      + '0% / center}'],
    ['offset-motion',
      '#dh-kmh{offset:ray(90deg) 10px / right bottom}'],
    ['offset-motion', "#dh-kmh{offset:path('M0 0 L10 0') "
      + '0% reverse / center}'],
    /* R22-5 跨族位移相消良性 */
    ['margin', '#dh-kmh{margin-left:300px;'
      + 'transform:translateX(-150px)}'],
    ['margin', '#dh-kmh{margin-left:150px;'
      + 'transform:translateX(-150px)}'],
    ['margin', '#dh-kmh{margin-right:150px;'
      + 'transform:translateX(150px)}'],
    ['margin', '#dh-kmh{margin-left:150px;left:-150px}'],
    ['offset', '#dh-kmh{left:300px;'
      + 'transform:translateX(-150px)}'],
    ['offset', '#dh-kmh{inset:150px}'],
    ['offset', '#dh-kmh{left:50%;transform:translateX(-50%)}'],
    ['transform', '#dh-kmh{zoom:0.5;'
      + 'transform:translateX(300px)}'],
    ['transform', '#dh-kmh{zoom:2;'
      + 'transform:translateX(75px)}'],
    ['transform', '#dh-kmh{zoom:0.5;margin-left:300px}'],
    /* R22 可选 text-security / clip 厚度良性 */
    ['text-security', '#dh-kmh{-webkit-text-security:none}'],
    ['text-security', '#dh-kmh{-webkit-text-security:disc;'
      + '-webkit-text-security:none}'],
    ['clip', '#dh-kmh{clip-path:inset(16px 0)}'],
    ['clip', '#dh-kmh{clip-path:inset(0 16px)}'],
    ['clip', '#dh-kmh{clip-path:inset(20px)}'],
    ['font', '#dh-kmh{font-size:0;font:12px serif}'],
    ['contain', '#dh-kmh{container-type:size;'
      + 'container:foo / normal}'],
    /* R23-1 数学函数有效值/有效救援良性 */
    ['opacity-color-filter', '#dh-kmh{opacity:min(0.5,1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:clamp(0,0.9,1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1 - 0.1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:sin(90deg)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:sign(1px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(pi/4)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1/0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:calc(1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:var(--o,calc(0px))}'],
    ['opacity-color-filter', '#dh-kmh{filter:brightness(-1)}'],
    ['opacity-color-filter', '#dh-kmh{filter:brightness()}'],
    ['opacity-color-filter', '#dh-kmh{filter:brightness(0);filter:brightness()}'],
    ['opacity-color-filter', '#dh-kmh{filter:blur(10px);filter:blur(calc(-1px))}'],
    ['box', '#dh-kmh{width:min(120px,50%)}'],
    ['box', '#dh-kmh{width:calc(infinity * 1px)}'],
    ['box', '#dh-kmh{width:0;width:var(--w,calc(1))}'],
    ['transform', '#dh-kmh{rotate:asin(1)}'],
    ['padding', '#dh-kmh{padding-left:300px;padding-left:calc(-1px)}'],
    ['display-visibility', '#dh-kmh{display:none;display:block flex}'],
    ['display-visibility', '#dh-kmh{display:inline flow list-item}'],
    ['display-visibility', '#dh-kmh{display:block ruby}'],
    ['display-visibility', '#dh-kmh{display:none;display:var(--d,block block)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:120px;overflow:hidden visible}'],
    ['contain', '#dh-kmh{contain:inline-size;width:120px}'],
    ['contain', '#dh-kmh{container-type:inline-size;width:120px}'],
    ['contain', '#dh-kmh{contain:size;width:120px;height:50px}'],
    ['contain', '#dh-kmh{contain:size;contain:layout style}'],
    /* R23-2 overflow 逻辑轴良性/救援 */
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow-inline:visible}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow-inline:hidden;overflow-x:visible}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:hidden;overflow-inline:visible;overflow-block:visible}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow-block:hidden;overflow-y:visible}'],
    ['flex-overflow', '#dh-kmh{overflow-inline:banana}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;flex-basis:0;overflow-inline:hidden;overflow-y:visible}'],
    /* R23-3 shape 全幅/救援良性 */
    ['clip', '#dh-kmh{clip-path:shape(from 0 0,line to 100% 0,line to 100% 100%,line to 0 100%,close)}'],
    ['clip', '#dh-kmh{clip-path:shape(from 0 0,hline to 100%,vline to 100%,hline to 0,close)}'],
    ['clip', '#dh-kmh{clip-path:shape(from 0 0,line to 100% 0,line to 0 100%,close)}'],
    ['clip', '#dh-kmh{clip-path:shape(from 0 50%,arc to 100% 50% of 50% 50% cw,line to 100% 100%,line to 0 100%,close)}'],
    ['clip', '#dh-kmh{clip-path:circle(0);clip-path:shape(from 0 0,line to 100% 0,line to 100% 100%,line to 0 100%,close)}'],
    ['clip', '#dh-kmh{clip-path:shape(banana)}'],
    ['offset-motion', '#dh-kmh{offset-path:shape(from 0 0,line to 50px 0);offset-distance:100%}'],
    ['offset-motion', "#dh-kmh{offset-path:path('M0 0H300');offset-path:shape(from 0 0,line to 50px 0);offset-distance:0}"],
    /* R23-4 位移折算相消/过线良性 */
    ['margin', '#dh-kmh{margin-left:5vw;transform:translateX(50px)}'],
    ['margin', '#dh-kmh{margin-left:10vw;transform:translateX(-100px)}'],
    ['margin', '#dh-kmh{margin-left:10vw}'],
    ['margin', '#dh-kmh{margin-top:10vh;transform:translateY(50px)}'],
    ['margin', '#dh-kmh{margin-left:calc(5vw + 50px)}'],
    ['margin', '#dh-kmh{font-size:100px;margin-left:1em}'],
    ['margin', '#dh-kmh{font-size:100px;margin-left:1em;transform:translateX(-50px)}'],
    ['margin', '#dh-kmh{line-height:100px;margin-top:1lh}'],
    ['margin', '#dh-kmh{font-size:20px;margin-left:2em}'],
    /* R23 可选 border/text-stroke/writing 良性 */
    ['border', '#dh-kmh{border-left-width:300px}'],
    ['border', '#dh-kmh{border-left:300px}'],
    ['border', '#dh-kmh{border-left:1px solid red}'],
    ['border', '#dh-kmh{border:1px solid red}'],
    ['border', '#dh-kmh{border-left:300px solid red;border-left-style:none}'],
    ['border', '#dh-kmh{border-left:300px solid red;border-left-width:1px}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke:1px #000}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke:8px transparent}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke-width:8px;-webkit-text-stroke-width:1px}'],
    ['text-stroke', '#dh-kmh{-webkit-text-stroke:banana}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl}'],
    ['writing-direction', '#dh-kmh{direction:rtl}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-inline-start:100px}'],
    /* R24-1 同类除法良性值 + calc-size 有效救援 */
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1px / 2px)}'],
    ['box', '#dh-kmh{width:calc(100px / 1px)}'],
    ['box', '#dh-kmh{width:120px;width:calc(100px / 1px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0px / 1deg)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:1;opacity:calc(0px / 1deg)}'],
    ['transform', '#dh-kmh{scale:calc(1px / 2px)}'],
    ['box', '#dh-kmh{width:calc-size(auto, 120px)}'],
    ['box', '#dh-kmh{width:calc-size(120px, size)}'],
    ['box', '#dh-kmh{width:calc-size(auto, calc(size + 300px))}'],
    ['box', '#dh-kmh{width:0;width:calc-size(auto, 120px)}'],
    ['box', '#dh-kmh{width:0;min-width:calc-size(auto, 120px)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:calc-size(auto, 120px);overflow:hidden}'],
    /* R24-2 vi/vb 良性/轴映射相消 */
    ['margin', '#dh-kmh{margin-left:5vi}'],
    ['margin', '#dh-kmh{margin-left:5vb}'],
    ['margin', '#dh-kmh{margin-left:11vb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-left:11vi}'],
    ['margin', '#dh-kmh{margin-left:5vi;transform:translateX(50px)}'],
    ['margin', '#dh-kmh{margin-left:calc(5vi + 50px)}'],
    ['box', '#dh-kmh{width:5vi}'],
    ['font', '#dh-kmh{font-size:5vi}'],
    /* R24-3 字体视口基准良性 */
    ['margin', '#dh-kmh{font-size:5vw;margin-left:2em}'],
    ['margin', '#dh-kmh{font-size:5vw;margin-left:1em;transform:translateX(50px)}'],
    ['margin', '#dh-kmh{line-height:5vh;margin-top:2lh}'],
    ['margin', '#dh-kmh{font-size:calc(2vw + 10px);margin-left:2em}'],
    ['margin', '#dh-kmh{font-size:10vw;margin-left:2ch}'],
    ['margin', '#dh-kmh{font:calc(5vw)/calc(10vh) serif;margin-left:1em}'],
    /* R24-4 相对式/light-dark alpha 1 放行 */
    ['opacity-color-filter', '#dh-kmh{color:rgb(from red r g b / 1)}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from red r g b)}'],
    ['opacity-color-filter', '#dh-kmh{color:hsl(from red h s l / 100%)}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(red, blue)}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(rgb(255 0 0 / 1), rgb(0 0 255 / 1))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from rgb(255 0 0 / 1) r g b / alpha)}'],
    ['opacity-color-filter', '#dh-kmh{color:color(srgb 1 0 0 / 1)}'],
    ['opacity-color-filter', '#dh-kmh{color:oklch(from red l c h / 1)}'],
    /* R24-5 clip-margin 救援/无害负值 */
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:clip;overflow-clip-margin:300px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:clip;overflow-clip-margin:content-box 300px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:clip;overflow-clip-margin:0px;overflow-clip-margin:300px}'],
    ['flex-overflow', '#dh-kmh{overflow:clip;overflow-clip-margin:-10px}'],
    ['flex-overflow', '#dh-kmh{overflow:hidden;overflow-clip-margin:-300px}'],
    ['flex-overflow', '#dh-kmh{overflow:visible;overflow-clip-margin:-300px}'],
    ['flex-overflow', '#dh-kmh{overflow-clip-margin:300px}'],
    ['flex-overflow', '#dh-kmh{overflow:clip;overflow-clip-margin:calc(-300px)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:120px;overflow:clip;overflow-clip-margin:0px}'],
    ['flex-overflow', '#dh-kmh{flex-basis:0;overflow:clip;overflow-clip-margin:11vi}'],
    ['box', '#dh-kmh{width:calc-size(auto, calc(size / 2))}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1% / 2%)}'],
    /* R25-1 频率/分辨率同类除法良性值（跨单位归一） */
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1hz / 2hz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(500hz / 1khz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1khz / 2000hz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(96dpi / 192dpi)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1dppx / 2x)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(48dpi / 1dppx)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1dpcm / 2.54dpi)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc((1khz - 500hz) / 1khz)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(min(1khz, 500hz) / 1khz)}'],
    ['transform', '#dh-kmh{scale:calc(1hz / 2hz)}'],
    ['opacity-color-filter', '#dh-kmh{filter:opacity(calc(1dpi / 2dpi))}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(1hz / 1dpi)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:1;opacity:calc(0hz / 1dpi)}'],
    ['box', '#dh-kmh{width:120px;width:calc(100hz / 1hz)}'],
    ['box', '#dh-kmh{width:calc(100hz)}'],
    /* R25-2 alpha 除法良性/救援（alpha=calc(1px/1px)） */
    ['opacity-color-filter', '#dh-kmh{color:rgb(255 0 0 / calc(1px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:rgb(255 0 0 / calc(1px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:hsl(0 100% 50% / calc(1px / 2px))}'],
    ['opacity-color-filter', '#dh-kmh{color:lab(50% 0 0 / calc(1px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:oklch(0.5 0.1 180 / calc(1px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:color(srgb 1 0 0 / calc(1px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(from red r g b / calc(1px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:light-dark(rgb(255 0 0 / calc(1px / 1px)), rgb(0 0 255 / calc(1px / 1px)))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:rgb(255 0 0 / calc(1px / 1px))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(calc(255px / 1px) 0 0 / 1)}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(255 0 0 / calc(1hz / 2hz))}'],
    ['opacity-color-filter', '#dh-kmh{color:rgb(255 0 0 / calc(0px))}'],
    ['opacity-color-filter', '#dh-kmh{color:red;color:rgb(255 0 0 / calc(0px))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, rgb(255 0 0 / calc(1px / 1px)), blue)}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(rgb(0 0 0 / calc(1px / 1px)), rgb(0 0 0 / calc(1px / 1px)))}'],
    /* R25-3 calc-size stretch/-webkit basis 良性救援 */
    ['box', '#dh-kmh{width:calc-size(stretch, 120px)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(stretch, 120px)}'],
    ['box', '#dh-kmh{width:0;width:calc-size(-webkit-fill-available, 120px)}'],
    ['box', '#dh-kmh{height:calc-size(stretch, 120px)}'],
    ['box', '#dh-kmh{min-width:calc-size(stretch, 120px)}'],
    ['box', '#dh-kmh{max-width:0;max-width:calc-size(stretch, 120px)}'],
    ['box', '#dh-kmh{max-width:calc-size(any, 120px)}'],
    ['flex-overflow', '#dh-kmh{flex-basis:calc-size(content, 120px);overflow:hidden}'],
    ['flex-overflow', '#dh-kmh{flex-basis:calc-size(stretch, 120px);overflow:hidden}'],
    ['box', '#dh-kmh{width:calc-size(calc(100px), 120px)}'],
    ['box', '#dh-kmh{width:calc-size(stretch, calc(size / 2))}'],
    ['box', '#dh-kmh{width:calc-size(content, 0px)}'],
    ['box', '#dh-kmh{width:120px;width:calc-size(available, 0px)}'],
    ['box', '#dh-kmh{max-width:120px;max-width:calc-size(auto, 0px)}'],
    ['flex-overflow', '#dh-kmh{flex:1 1 stretch;overflow:hidden}'],
    ['flex-overflow', '#dh-kmh{flex:calc-size(auto, 0px);overflow:hidden}'],
    /* R25-4 cqi/cqb 反向误挡收口（换轴后小轴良性） */
    ['margin', '#dh-kmh{margin-left:5cqi}'],
    ['margin', '#dh-kmh{margin-left:11cqb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-top:11cqi}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-left:11cqi}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-top:5cqb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-left:5cqb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;font-size:6cqi;margin-left:2em}'],
    ['margin', '#dh-kmh{font-size:6cqb;margin-left:2em}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;line-height:6cqi;margin-top:2lh}'],
    ['margin', '#dh-kmh{line-height:6cqb;margin-top:2lh}'],
    ['margin', '#dh-kmh{margin-left:5cqi;transform:translateX(50px)}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;margin-top:5cqb;transform:translateY(50px)}'],
    ['box', '#dh-kmh{width:5cqi}'],
    ['font', '#dh-kmh{font-size:5cqb}'],
    ['writing-direction', '#dh-kmh{writing-mode:vertical-rl;font-size:5cqi}'],
    ['margin', '#dh-kmh{margin-left:11cqmin}'],
    ['margin', '#dh-kmh{margin-left:5cqmax}'],
    /* R26 color-mix 百分比求值良性（双 50% 双通道放行、
     * 隐式补额/裸式默认 oklab/双裸 0% 无效回落） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(50%), blue calc(50%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red calc(50%), blue calc(50%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(1px / 2px * 100%), blue calc(1px / 2px * 100%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red calc(1hz / 2hz * 100%), blue calc(1hz / 2hz * 100%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(50%), blue)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(0%), blue)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(red 50%, blue 50%)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(red, blue)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(red 0%, blue 0%)}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red 0%, blue 0%)}'],
    ['opacity-color-filter', '#dh-kmh{color:red;color:color-mix(red 0%, blue 0%)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(100%), blue calc(100%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(150%), blue calc(150%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(-10%), blue calc(60%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, calc(50%) red, calc(50%) blue)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in oklch, red calc(50%), blue calc(50%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in hsl longer hue, red calc(50%), blue calc(50%))}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(color-mix(in srgb, red calc(50%), blue calc(50%)), red)}'],
    ['box', '#dh-kmh{width:calc-size(calc-size(auto, 120px), 120px)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, rgb(255 0 0 / 0) calc(50%), blue calc(50%))}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(in srgb, red calc(50%), blue calc(50%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:transparent;-webkit-text-fill-color:color-mix(in srgb, red calc(50%), blue calc(50%))}'],
    /* R27-1 round 50% 良性（color+text-fill+mask+救援） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red round(down, 50.4%, 1%), blue round(down, 50.4%, 1%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red round(50%, 1%), blue round(50%, 1%))}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(color-mix(in srgb, red round(down, 50.4%, 1%), blue round(down, 50.4%, 1%)), red)}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(in srgb, red round(down, 50.4%, 1%), blue round(down, 50.4%, 1%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(round(down, 50.4%, 1%)), blue calc(round(down, 50.4%, 1%)))}'],
    /* R27-2 var 插值法良性三式 + 救援 */
    ['opacity-color-filter', ':root{--sp:srgb} #dh-kmh{color:color-mix(in var(--sp), red 50%, blue 50%)}'],
    ['opacity-color-filter', ':root{--m:in srgb} #dh-kmh{color:color-mix(var(--m), red 50%, blue 50%)}'],
    ['opacity-color-filter', ':root{--h:longer hue} #dh-kmh{color:color-mix(in hsl var(--h), red 50%, blue 50%)}'],
    ['opacity-color-filter', ':root{--sp:srgb} #dh-kmh{color:transparent;color:color-mix(in var(--sp), red 50%, blue 50%)}'],
    /* R27-3 注释分隔良性 + 字符串/url 内注释样文本 */
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(in/**/srgb, red/**/50%, blue/**/50%)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:1} .x{content:"/*x*/"}'],
    ['mask', '#dh-kmh{mask-image:none;background:url(a/*x*/b.png)}'],
    /* R27-4 LF/CR/FF 空白良性（color/opacity/box 救援） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(50%\n+\n0%), blue calc(50%\n+\n0%))}'],
    ['opacity-color-filter', '#dh-kmh{opacity:calc(0.9\r)}'],
    ['box', '#dh-kmh{width:0;width:calc(120px\f)}'],
    /* R27-5 progress/sibling 良性 */
    ['opacity-color-filter', '#dh-kmh{opacity:progress(0.5, 0, 1)}'],
    ['box', '#dh-kmh{width:0;width:calc(progress(100px, 0px, 100px) * 120px)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(progress(50px, 0px, 100px) * 100%), blue calc(progress(50px, 0px, 100px) * 100%))}'],
    ['opacity-color-filter', '#dh-kmh{opacity:sibling-index()}'],
    ['box', '#dh-kmh{width:calc(sibling-count() * 120px)}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red calc(sibling-index() * 50%), blue calc(sibling-index() * 50%))}'],
    /* R28-1 非 CSS 空白单独出现不误挡（无效声明丢弃回
     * 默认可见）+ CSS 空白救援仍有效 */
    ['opacity-color-filter', '#dh-kmh{opacity:\u000b1}'],
    ['display-visibility', '#dh-kmh{display:\u00a0block}'],
    ['box', '#dh-kmh{width:\u2003120px}'],
    ['opacity-color-filter', '#dh-kmh{color:\ufeffred}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:\t1}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:\n1}'],
    /* R28-2 url 转义良性不误挡 */
    ['opacity-color-filter', '#dh-kmh{opacity:1;background:url(a\\)b.png)}'],
    ['mask', '#dh-kmh{mask-image:none;background:url(a\\)b.png)}'],
    ['mask', '#dh-kmh{mask-image:none;background:\\75rl(a/*x*/b.png)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:1} .x{background:url(a\\)/*)}'],
    /* R28-3 round 负步长良性（color 50/50 等） */
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red round(50%, -1%), blue round(50%, -1%))}'],
    ['opacity-color-filter', '#dh-kmh{color:color-mix(in srgb, red round(down, 50.4%, -1%), blue round(down, 50.4%, -1%))}'],
    ['opacity-color-filter', '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, red round(50%, -1%), blue round(50%, -1%))}'],
    ['mask', '#dh-kmh{mask-image:linear-gradient(color-mix(in srgb, red round(down, 50.4%, -1%), blue round(down, 50.4%, -1%)), red)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:round(0.9, -1)}'],
    ['box', '#dh-kmh{width:round(down, 125px, -10px)}'],
    ['opacity-color-filter', '#dh-kmh{color:transparent;color:color-mix(in srgb, red round(50%, -1%), blue round(50%, -1%))}'],
    /* R29-1 转义引号良性不误挡 + 字符串内假声明不算 */
    ['opacity-color-filter', '#dh-kmh{opacity:1;background:url(a\\")}'],
    ['opacity-color-filter', '#dh-kmh{font-family:a\\"b;opacity:1}'],
    ['mask', "#dh-kmh{mask-image:none;background:url(a\\')}"],
    ['opacity-color-filter', '#dh-kmh{content:"a\\";opacity:0";opacity:1}'],
    /* R29-2 CRLF url 良性不误挡 */
    ['opacity-color-filter', '#dh-kmh{opacity:1;background:\\75\r\nrl(a/*x*/b.png)}'],
    ['mask', '#dh-kmh{mask-image:none;background:\\75\r\nrl(a/*x*/b.png)}'],
    /* R29-3 if() else 良性不误挡：条件可判假只取 else、
     * 可判真 else 不可达、全支良性 */
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:99999px):0;else:1)}'],
    ['display-visibility', '#dh-kmh{display:if(supports(banana-prop:1):none;else:block)}'],
    ['opacity-color-filter', '#dh-kmh{color:if(style(--a:1):transparent;else:red)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:900px):1;else:1)}'],
    ['box', '#dh-kmh{width:if(media(min-width:99999px):0px;else:120px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:if(media(min-width:0px):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(display:banana):0;else:1)}'],
    /* R29-4 @function 良性：result1/带参传 1/display 与
     * mask 良性 result、returns 不匹配与未定义走 unset
     * 救援不误挡（可选过挡收口） */
    ['opacity-color-filter', '@function --f(--v <number>: 0) returns <number> { result: var(--v); } #dh-kmh{opacity:--f(1)}'],
    ['display-visibility', '@function --d() returns <custom-ident> { result: block; } #dh-kmh{display:--d()}'],
    ['mask', '@function --m() { result: none; } #dh-kmh{mask-image:--m()}'],
    ['opacity-color-filter', '@function --f() returns <number> { result: none; } #dh-kmh{opacity:0;opacity:--f()}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:--nope()}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:if(media(min-width:99999px):0)}'],
    /* R30-1 转义 ident 良性救援/可判假成对不误挡 */
    ['opacity-color-filter', '#dh-kmh{opacity:\\69 f(media(min-width:99999px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:\\69 f(media(min-width:0px):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:\\69\r\nf(media(min-width:99999px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(m\\65 dia(min-width:99999px):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supp\\6f rts(banana-prop:1):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{color:if(st\\79 le(--a:1):transparent;else:red)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:0px):1;el\\73 e:0)}'],
    ['opacity-color-filter', '@\\66 unction --h() returns <number> { result: 1; } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --\\68() returns <number> { result: 1; } #dh-kmh{opacity:--\\68()}'],
    ['opacity-color-filter', '@function --h() ret\\75 rns <number> { result: none; } #dh-kmh{opacity:0;opacity:--h()}'],
    ['opacity-color-filter', '@function --h() returns <number> { res\\75 lt: 1; } #dh-kmh{opacity:--h()}'],
    ['opacity-color-filter', '@function --f(--\\76 <number>: 0) returns <number> { result: var(--v); } #dh-kmh{opacity:--f(1)}'],
    ['opacity-color-filter', '@function --h() { --\\78: 1; result: var(--x); } #dh-kmh{opacity:--h()}'],
    /* R30-2 media 良性：大值 calc/vw 可判假 else 不误挡、
     * 等值/无法求值 possible 全支良性、无效值 else */
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:99999vw):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:101vw):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(max-width:99vw):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:99999em):0;else:1)}'],
    ['box', '#dh-kmh{width:if(media(min-width:calc(99999px)):0px;else:120px)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:0;opacity:if(media(min-width:calc(0px)):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(width:calc(1920px)):1;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:10000px):1;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(50vw + 10px)):1;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:0%):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:var(--w)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(calc(0px) <= width):0;else:1)}'],
    /* R30 supports 良性：闭集有效值/自定义 ident 属性 */
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(position:absolute):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(font-family:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(will-change:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(list-style:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(transition:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(position:var(--p)):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(color-scheme:dark):1;else:0)}'],
    /* R30 对抗变体良性成对 */
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(1px / 0)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-resolution:99999dpi):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(0px / 0)):1;else:1)}'],
    ['opacity-color-filter', ':root{--o:1} #dh-kmh{opacity:var(--o, if(media(min-width:0px):0;else:1))}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(font-weight:bold):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(background-color:red):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(z-index:auto):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(cursor:pointer):1;else:0)}'],
    /* R31 良性成对：非 ASCII 名良性值/trig 大值判假/
     * infinity min 判假/supports 多值合法白名单 */
    ['opacity-color-filter', ':root{--é:1} #dh-kmh{opacity:var(--é,0)}'],
    ['opacity-color-filter', ':root{--éa:1} #dh-kmh{opacity:var(--\\e9 a,0)}'],
    ['opacity-color-filter', '@function --é() returns <number> { result: 1; } #dh-kmh{opacity:--é()}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(sin(90deg)*99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(infinity*1px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(pi*99999px)):0;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(media(min-width:calc(NaN*1px)):1;else:1)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(position:absolute):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(color-scheme:dark dark):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(color-scheme:banana-foo):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(grid-column-start:1):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(stroke-linecap:round):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(font-style:oblique 10deg):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(justify-content:safe center):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(align-items:first baseline):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(background-repeat:repeat no-repeat):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(background-size:cover,contain):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(scrollbar-gutter:stable both-edges):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(touch-action:pan-x pan-y):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(font-synthesis:weight style):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(text-wrap:wrap balance):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(background:url(x.png) center/cover no-repeat red):1;else:0)}'],
    ['opacity-color-filter', '#dh-kmh{opacity:if(supports(transition:opacity 1s ease):1;else:0)}'],
  ];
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
    /* R6 近零阈值：贴线不算可读 */
    '#dh-kmh{opacity:0.01}', '#dh-kmh{opacity:34%}', '#dh-risk{font-size:1px}',
    '#dh-risk{font-size:7px}', '#dh-kmh{width:1px}', '#dh-kmh{max-height:2px}',
    '#dh-gap{height:0.25em}', '#dh-kmh{zoom:0.01}',
    '#dh-kmh{font:1px/1 sans-serif}',
    /* R6 color alpha 新语法 */
    '#dh-kmh{color:rgb(255 255 255 / 1%)}',
    '#dh-kmh{color:hsl(0 0% 100% / 0.01)}',
    '#dh-kmh{color:oklch(1 0 0 / 2%)}',
    '#dh-kmh{color:#ffffff01}', '#dh-kmh{color:#fff1}',
    '#dh-kmh{color:color-mix(in srgb, #fff 1%, transparent)}',
    '#dh-kmh{filter:opacity(2%)}', '#dh-kmh{filter:blur(20px)}',
    /* R6 calc/var 链 */
    '#dh-kmh{opacity:calc(0.01)}', '#dh-kmh{width:calc(2px - 2px)}',
    '#dh-kmh{font-size:calc(16px / 100)}',
    ':root{--a:var(--b);--b:0.01} #dh-kmh{opacity:var(--a)}',
    ':root{--a:calc(var(--b) * 0);--b:12px} #dh-kmh{width:var(--a)}',
    '#dh-kmh{opacity:min(1, 0.01)}', '#dh-kmh{width:clamp(0px, 1px, 100px)}',
    '#dh-kmh{opacity:var(--missing, 0.01)}',
    /* R6 translate/matrix 单轴 */
    '#dh-kmh{transform:translateX(-9999px)}',
    '#dh-kmh{transform:translateY(100vh)}',
    '#dh-risk{transform:translate(-100%,0)}',
    '#dh-kmh{translate:-9999px 0}',
    '#dh-ttc{transform:matrix(0,0,0,1,0,0)}',
    '#dh-ttc{transform:matrix(1,0,0,0,0,0)}',
    '#dh-ttc{transform:matrix(0.01,0,0,1,0,0)}',
    '#dh-ttc{transform:scale(0.01,1)}', '#dh-ttc{scale:1 0.01}',
    '#dh-odd{clip-path:inset(45%)}', '#dh-odd{clip-path:circle(1px)}',
    /* R7 静态漏项：text-fill-color / brightness / contrast /
     * blur<8 / color-mix 隐式百分比 */
    '#dh-kmh{-webkit-text-fill-color:transparent}',
    '#dh-kmh{-webkit-text-fill-color:rgba(255,255,255,0.01)}',
    '#dh-risk{-webkit-text-fill-color:#ffffff01}',
    '#dh-kmh{-webkit-text-fill-color:var(--missing)}',
    '#dh-kmh{filter:brightness(0)}', '#dh-kmh{filter:brightness(10%)}',
    '#dh-kmh{filter:contrast(0.01)}', '#dh-risk{filter:contrast(20%)}',
    '#dh-kmh{filter:blur(2px)}', '#dh-kmh{filter:blur(4px)}',
    '#dh-kmh{filter:blur(7px)}', '#dh-kmh{filter:blur(0.25em)}',
    '#dh-kmh{color:color-mix(in srgb, transparent 90%, #fff)}',
    '#dh-kmh{color:color-mix(in srgb, transparent 70%, #fff)}',
    '#dh-kmh{color:color-mix(in srgb, #fff 10%, transparent 10%)}',
    '#dh-kmh{color:color-mix(in srgb, rgba(255,255,255,0.1), transparent)}',
    '#dh-kmh{-webkit-text-fill-color:color-mix(in srgb, transparent 80%, #fff)}',
    /* R8 mask 藏匿：透明梯度/低 alpha/var 缺失/url/祖先链 */
    '#dh-kmh{mask-image:linear-gradient(transparent,transparent)}',
    '#dh-kmh{-webkit-mask-image:linear-gradient(#000,transparent)}',
    '#dh-risk{mask:radial-gradient(ellipse at 50% 40%, #000 35%, transparent 78%)}',
    '#dh-kmh{-webkit-mask:linear-gradient(rgba(0,0,0,0),rgba(0,0,0,0))}',
    '#dh-kmh{mask-image:linear-gradient(#00000000,#000)}',
    '#dh-kmh{mask-image:linear-gradient(rgb(0 0 0 / 10%),#000)}',
    '#dh-kmh{mask-image:var(--missing)}',
    '#dh-kmh{-webkit-mask-image:var(--missing)}',
    ':root{--m:linear-gradient(transparent,#000)} #dh-kmh{mask-image:var(--m)}',
    '.dh-lead{mask-image:linear-gradient(transparent,transparent)}',
    '#drive-hud{-webkit-mask-image:linear-gradient(#000,transparent)}',
    '#dh-kmh{mask-image:url(mask.png)}',
    '#dh-kmh{mask-size:0 0}',
    '#topo::before #dh-kmh{mask-image:linear-gradient(transparent,transparent)}',
    /* R9 mask position/size/repeat/composite/shorthand/-webkit 全家 */
    '#dh-kmh{mask-position:10000px 0}',
    '#dh-kmh{-webkit-mask-position:-9999px 0}',
    '#dh-risk{mask-position:200% 0}',
    '#dh-kmh{mask-position-x:10000px}',
    '#dh-kmh{-webkit-mask-position-y:-9999px}',
    ':root{--p:10000px 0} #dh-kmh{mask-position:var(--p)}',
    '#dh-kmh{mask-size:1px 1px}',
    '#dh-kmh{-webkit-mask-size:2px 2px}',
    '#dh-risk{mask-size:0.1% 100%}',
    '#dh-kmh{mask-size:calc(0px) 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-repeat:no-repeat;mask-size:50% 50%}',
    '#dh-kmh{-webkit-mask-image:linear-gradient(#000,#000);-webkit-mask-repeat:no-repeat;-webkit-mask-size:50% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000),linear-gradient(#000,#000);mask-composite:exclude}',
    '#dh-risk{mask-composite:subtract}',
    '#dh-kmh{mask-composite:intersect}',
    '#dh-kmh{-webkit-mask-composite:xor}',
    '#dh-kmh{-webkit-mask-composite:destination-out}',
    '#dh-kmh{mask:linear-gradient(#000,#000) 10000px 0/100% 100% no-repeat}',
    '#dh-kmh{-webkit-mask:linear-gradient(#000,#000) -9999px 0/100% 100% no-repeat}',
    '#dh-risk{mask:linear-gradient(#000,#000) center/1px 1px no-repeat}',
    '#dh-kmh{mask:linear-gradient(#000,#000) 0 0/50% 50% no-repeat}',
    '#dh-kmh{mask:linear-gradient(#000,#000) exclude,linear-gradient(#000,#000)}',
    '#dh-kmh{mask-position:var(--missing)}',
    '#dh-kmh{-webkit-mask-size:var(--missing)}',
    /* R9 HMI 四格横幅入扫描域（关键面/祖先/祖先复合） */
    '#hmi-speed-kmh{mask-image:linear-gradient(transparent,transparent)}',
    '#hmi-alerts{-webkit-mask:linear-gradient(#000,transparent)}',
    '#hmi-risk{mask-position:10000px 0}',
    '.hmi-sec{mask-size:0 0}',
    '.hmi-chip{mask-composite:exclude}',
    '#hmi-body{mask-position:-9999px 0}',
    '.hmi-grid .hmi-sec{mask-position:10000px 0}',
    '#drive-hud .dh-group-label{mask-image:linear-gradient(transparent,transparent)}',
    '.hmi-sec{opacity:0}',
    '#hmi-alerts{display:none}',
    /* R10 mask-mode luminance / -webkit-mask-source-type：
     * 不透明黑梯度 alpha=1 但亮度 0，luminance 模式整段抹掉 */
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-mode:luminance}',
    '#dh-kmh{-webkit-mask-image:linear-gradient(#000,#000);-webkit-mask-source-type:luminance}',
    '#dh-risk{mask:linear-gradient(#000,#000) luminance}',
    '#dh-kmh{mask-mode:luminance}',
    '#dh-kmh{-webkit-mask-source-type:luminance}',
    '#hmi-alerts{mask-image:linear-gradient(#111,#333);mask-mode:luminance}',
    '.hmi-sec{mask-image:linear-gradient(black,black);mask-mode:luminance}',
    ':root{--mm:luminance} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-mode:var(--mm)}',
    '#dh-kmh{mask-image:linear-gradient(rgb(0,0,0),rgb(20,20,20));mask-mode:luminance}',
    /* R10 position 小偏移 + no-repeat + 全幅 size：整幅平移
     * 留透明条，旧判读只挡推远/半幅漏过 */
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:no-repeat;mask-size:100% 100%}',
    '#dh-kmh{-webkit-mask-image:linear-gradient(#000,#000);-webkit-mask-position:-10px 0;-webkit-mask-repeat:no-repeat;-webkit-mask-size:100% 100%}',
    '#dh-risk{mask:linear-gradient(#000,#000) 10px 0/100% 100% no-repeat}',
    '#dh-kmh{mask:linear-gradient(#000,#000) 0 1px/cover no-repeat}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 10px;mask-repeat:repeat-x;mask-size:auto 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:repeat-y;mask-size:100% auto}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:left 10px top;mask-repeat:no-repeat;mask-size:cover}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:right 10px bottom 5px;mask-repeat:no-repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:calc(10px) 0;mask-repeat:no-repeat;mask-size:100% 100%}',
    ':root{--p:10px 0} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:var(--p);mask-repeat:no-repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position-x:10px;mask-repeat:no-repeat;mask-size:100% 100%}',
    '#dh-kmh{-webkit-mask-image:linear-gradient(#000,#000);-webkit-mask-position-y:8px;-webkit-mask-repeat:no-repeat;-webkit-mask-size:cover}',
    '.hmi-sec{mask-image:linear-gradient(#000,#000);mask-position:12px 0;mask-repeat:no-repeat;mask-size:100% 100%}',
    '#hmi-risk{mask-position:0.5em 0;mask-repeat:no-repeat;mask-size:100% 100%}',
    /* R11 space 重复偏移轴向：space 非平铺覆盖，全幅偏移留条/
     * 半幅 tile 留隙；双值逐轴判（space 轴与 no-repeat 轴
     * 偏移都藏匿，HUD/HMI 祖先同罪） */
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:space;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 10px;mask-repeat:space;mask-size:100% 100%}',
    '#dh-kmh{-webkit-mask-image:linear-gradient(#000,#000);-webkit-mask-position:-10px 0;-webkit-mask-repeat:space;-webkit-mask-size:cover}',
    '#dh-risk{mask:linear-gradient(#000,#000) 10px 0/100% 100% space}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-repeat:space;mask-size:40% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-repeat:space space;mask-size:100% 40%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:space no-repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 10px;mask-repeat:space no-repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:no-repeat space;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 10px;mask-repeat:no-repeat space;mask-size:100% 100%}',
    '.hmi-sec{mask-image:linear-gradient(#000,#000);mask-position:12px 0;mask-repeat:space;mask-size:100% 100%}',
    '#drive-hud{mask-image:linear-gradient(#000,#000);mask-repeat:space;mask-size:50% 50%}',
    /* R11 mask-border / -webkit-mask-box-image 家族：透明
     * source/无 fill/luminance 黑源/space 边隙/var 缺失/url，
     * HUD/HMI 关键面与祖先同罪 */
    '#dh-kmh{mask-border:linear-gradient(transparent,transparent) 10 fill}',
    '#dh-kmh{mask-border:linear-gradient(#000,#000) 10}',
    '#dh-risk{mask-border-source:linear-gradient(transparent,transparent);mask-border-slice:10 fill}',
    '#dh-kmh{mask-border-source:linear-gradient(#000,#000);mask-border-slice:10}',
    '#dh-kmh{mask-border:linear-gradient(#000,#000) 10 fill luminance}',
    '#dh-kmh{mask-border-mode:luminance}',
    '#dh-kmh{mask-border-slice:10}',
    '#dh-kmh{mask-border:linear-gradient(#fff,#fff) 10 fill;mask-border-repeat:space}',
    '#dh-kmh{mask-border:var(--missing)}',
    '#dh-kmh{mask-border-source:url(mask.png);mask-border-slice:10 fill}',
    '#dh-kmh{-webkit-mask-box-image:linear-gradient(transparent,transparent) 10 fill}',
    '#dh-kmh{-webkit-mask-box-image-source:linear-gradient(rgba(0,0,0,0),rgba(0,0,0,0));-webkit-mask-box-image-slice:10 fill}',
    '#dh-kmh{-webkit-mask-box-image:var(--missing)}',
    '#dh-kmh{-webkit-mask-box-image:url(mask.png) 10 fill}',
    '.hmi-sec{mask-border:linear-gradient(transparent,transparent) 10 fill}',
    '#hmi-body{-webkit-mask-box-image:linear-gradient(transparent,transparent) 10 fill}',
    '#drive-hud{mask-border-source:linear-gradient(transparent,transparent)}',
    '.dh-lead{-webkit-mask-box-image-source:linear-gradient(transparent,transparent)}',
    ':root{--mb:linear-gradient(transparent,transparent)} #hmi-alerts{mask-border:var(--mb) 10 fill}',
    /* R12 mask-repeat var 解析：展开带括号包裹，space/
     * no-repeat 双值/webkit/shorthand/border-repeat 全抓 */
    ':root{--r:space} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r);mask-size:100% 100%}',
    ':root{--r:no-repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r);mask-size:100% 100%}',
    ':root{--r:space no-repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 10px;mask-repeat:var(--r);mask-size:100% 100%}',
    ':root{--r:space} .hmi-sec{-webkit-mask-image:linear-gradient(#000,#000);-webkit-mask-repeat:var(--r);-webkit-mask-size:40% 100%}',
    ':root{--r:space} #dh-risk{mask:linear-gradient(#000,#000) 10px 0/100% 100% var(--r)}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--missing,space);mask-size:100% 100%}',
    ':root{--r:space} #dh-kmh{mask-border:linear-gradient(#fff,#fff) 10 fill;mask-border-repeat:var(--r)}',
    ':root{--c:exclude} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-composite:var(--c)}',
    /* R13 mask 链式嵌套 fallback var 递归剥括号：repeat/
     * composite/mode/border/shorthand 全家族，HUD/HMI 祖先
     * 同罪；变量链（--a:var(--b,--c 链)）与三层 fallback */
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--a,var(--b,var(--c,space)));mask-size:100% 100%}',
    ':root{--a:var(--b,space)} .hmi-sec{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--a);mask-size:100% 100%}',
    ':root{--a:var(--b);--b:var(--c,no-repeat)} #drive-hud{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--a);mask-size:100% 100%}',
    '#hmi-body{-webkit-mask-image:linear-gradient(#000,#000);-webkit-mask-position:0 10px;-webkit-mask-repeat:var(--a,var(--b,space no-repeat));-webkit-mask-size:100% 100%}',
    '#dh-risk{mask-image:linear-gradient(#000,#000);mask-composite:var(--a,var(--b,var(--c,exclude)))}',
    ':root{--c:var(--d,subtract)} .dh-lead{mask-image:linear-gradient(#000,#000);mask-composite:var(--c)}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-mode:var(--a,var(--b,luminance))}',
    ':root{--m:var(--n,luminance)} .hmi-sec{-webkit-mask-image:linear-gradient(#000,#000);-webkit-mask-source-type:var(--m)}',
    '#dh-kmh{mask-border:linear-gradient(#fff,#fff) 10 fill;mask-border-repeat:var(--a,var(--b,space))}',
    ':root{--r:var(--s,space)} #hmi-alerts{mask-border:linear-gradient(#fff,#fff) 10 fill;mask-border-repeat:var(--r)}',
    '#dh-kmh{mask-border-mode:var(--a,var(--b,luminance))}',
    '#dh-kmh{mask-border:var(--a,var(--b,linear-gradient(transparent,transparent) 10 fill))}',
    '.hmi-sec{-webkit-mask-box-image:var(--a,var(--b,linear-gradient(transparent,transparent) 10 fill))}',
    '#dh-risk{mask:var(--a,var(--b,linear-gradient(#000,#000) 10px 0/100% 100% space))}',
    ':root{--s:var(--t,linear-gradient(#000,#000) 10px 0/100% 100% no-repeat)} #drive-hud{mask:var(--s)}',
    '#dh-kmh{mask-image:var(--a,var(--b,linear-gradient(transparent,transparent)))}',
    '#dh-kmh{mask-position:var(--a,var(--b,10px 0));mask-image:linear-gradient(#000,#000);mask-repeat:no-repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-size:var(--a,var(--b,40% 100%));mask-image:linear-gradient(#000,#000);mask-repeat:space;mask-position:0 0}',
    /* R14 变量大小写保真 + 作用域保守：--R 不消解 --r 的
     * fallback、非 root 祖先/无关定义不消解 fallback、
     * 祖先藏匿值经继承可能生效，HUD/HMI 同罪。 */
    ':root{--R:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    ':root{--r:repeat} .hmi-sec{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--R,space);mask-size:100% 100%}',
    '.unrelated{--r:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    '#drive-hud{--r:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    '.hmi-sec{--r:repeat} #hmi-alerts{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    '#drive-hud{--r:space} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,repeat);mask-size:100% 100%}',
    '.hmi-card{--c:add} #hmi-alerts{mask-image:linear-gradient(#000,#000);mask-composite:var(--c,exclude)}',
    ':root{--o:1} #dh-kmh{opacity:var(--O,0)}',
    ':root{--\\52:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    /* R15 G1 条件 at-rule 内 :root/html/* 定义不洗白
     * fallback（media/supports/嵌套/* 全进 possible） */
    '@media (min-width:1px){:root{--r:repeat}} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    '@supports (display:grid){html{--r:repeat}} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    '@media (min-width:1px){*{--r:repeat}} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    '@media (min-width:1px){@supports (display:grid){:root{--r:repeat}}} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    /* R15 G2 同规则 !important 胜后写普通值；同规则/root
     * 别名展开 --s possible 保守并集 */
    '#dh-kmh{--r:space !important;--r:repeat;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r)}',
    '.unrelated{--s:space} #dh-kmh{--r:var(--s,repeat);mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r)}',
    '.unrelated{--s:space} :root{--r:var(--s,repeat)} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r)}',
    /* R15 G4 转义全漏五例：属性名/值关键词/important */
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask\\-repeat:space}',
    '#dh-kmh{opac\\69 ty:0}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:sp\\61 ce}',
    '#dh-kmh{display:n\\6f ne}',
    '#dh-kmh{--r:space !import\\61 nt;--r:repeat;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r)}',
    /* R16-1 nesting/@scope 整族：父选择器/scope 根组合判读
     * （真 Chromium 逐例实测藏匿），裸声明归父不丢弃 */
    '#dh-kmh{&{opacity:0}}',
    '#dh-kmh{@media (min-width:1px){opacity:0}}',
    '#dh-kmh{@supports (display:grid){opacity:0}}',
    '#dh-kmh{@layer x{opacity:0}}',
    '#dh-kmh{span{opacity:0}}',
    '#dh-kmh{&:not(.x){opacity:0}}',
    '#dh-kmh{>span{opacity:0}}',
    '#dh-kmh{@media (min-width:1px){span{opacity:0}}}',
    '.hmi-sec{&{opacity:0}}',
    '@scope (#dh-kmh){:scope{opacity:0}}',
    '@scope (#dh-kmh){span{opacity:0}}',
    '@scope (#dh-kmh){opacity:0}',
    '@scope (#dh-kmh) to (.x){span{opacity:0}}',
    /* R16-2 CSS-wide 关键字定义走 fallback 藏匿：root 五词
     * mask/opacity + 同规则 + 覆盖确定值/important 顺序 */
    ':root{--r:initial} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    ':root{--r:unset} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    ':root{--o:initial} #dh-kmh{opacity:var(--o,0)}',
    ':root{--o:inherit} #dh-kmh{opacity:var(--o,0)}',
    ':root{--o:unset} #dh-kmh{opacity:var(--o,0)}',
    ':root{--o:revert} #dh-kmh{opacity:var(--o,0)}',
    ':root{--o:revert-layer} #dh-kmh{opacity:var(--o,0)}',
    '#dh-kmh{--r:initial;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    '#dh-kmh{--o:inherit;opacity:var(--o,0)}',
    ':root{--r:repeat} :root{--r:initial} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    ':root{--r:initial !important} :root{--r:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    ':root{--r:repeat} #dh-kmh{--r:unset;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    /* R17-1 CSS-wide 同规则 inherit/unset 拉祖先值洗白：
     * root 确定藏匿值并入 possible（opacity/mask/别名版） */
    ':root{--o:0} #dh-kmh{--o:inherit;opacity:var(--o,1)}',
    ':root{--o:0} #dh-kmh{--o:unset;opacity:var(--o,1)}',
    ':root{--r:space} #dh-kmh{--r:unset;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,repeat)}',
    ':root{--o:0} #dh-kmh{--o:inherit;--p:var(--o,1);opacity:var(--p)}',
    ':root{--o:0} #drive-hud{--o:inherit} #dh-kmh{opacity:var(--o,1)}',
    /* R17-2 同规则确定定义不删 possible：条件/嵌套条件/
     * 高特异性/后写 important 四路级联洗白全挡 */
    '#dh-kmh{--o:1;opacity:var(--o)} @media (min-width:1px){#dh-kmh{--o:0}}',
    '@media (min-width:1px){:root{--o:0}} #dh-kmh{--o:1;opacity:var(--o)}',
    '#dh-kmh{--o:1;opacity:var(--o);@media (min-width:1px){--o:0}}',
    '#drive-hud #dh-kmh{--o:0} #dh-kmh{--o:1;opacity:var(--o)}',
    '#dh-kmh{--o:1;opacity:var(--o)} #dh-kmh{--o:0 !important}',
    '.x{--o:0 !important} #dh-kmh{--o:1;opacity:var(--o)}',
    /* R17-3 选择器相关性整族：祖先限定标签/嵌套标签/
     * @scope 内标签/裸标签（关键读数 b/span）/属性 i 标志 */
    '#drive-hud b{opacity:0}',
    '#drive-hud span{opacity:0}',
    '.dh-lead b{display:none}',
    '.hmi-sec b{opacity:0}',
    '#hmi-alerts span{opacity:0}',
    '@scope (#drive-hud){b{opacity:0}}',
    '@scope (#drive-hud){span{opacity:0}}',
    'b{opacity:0}',
    'span{visibility:hidden}',
    'div{opacity:0}',
    '[id="dh-kmh" i]{opacity:0}',
    '[id="DH-KMH" i]{opacity:0}',
    "[class~='dh-chip' i]{opacity:0}",
    '[id*=KMH i]{opacity:0}',
    '[id]{opacity:0}',
    /* R17-4 env()/attr() fallback 藏匿与 var 同口径 */
    '#dh-kmh{opacity:env(--o,0)}',
    '#dh-kmh{opacity:attr(data-o type(<number>),0)}',
    '#dh-kmh{width:env(--w,0px)}',
    '#dh-kmh{opacity:env(--o)}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:env(--r,space)}',
    /* R17-5 animation/keyframes 终态/无限藏匿（含条件版/
     * longhand/reverse 终帧）+ 离屏定位/margin/inset */
    '@keyframes hide{to{opacity:0}} #dh-kmh{animation:hide 1s forwards}',
    '@media (min-width:1px){@keyframes hide{to{opacity:0}}} #dh-kmh{animation:hide 1s forwards}',
    '@keyframes hide{from{opacity:1}to{opacity:0}} #dh-kmh{animation-name:hide;animation-duration:1s;animation-fill-mode:forwards}',
    '@keyframes blink{50%{opacity:0}} #dh-kmh{animation:blink 1s infinite}',
    '@keyframes hide{from{opacity:0}to{opacity:1}} #dh-kmh{animation:hide 1s reverse forwards}',
    '#dh-kmh{position:absolute;left:-9999px}',
    '#dh-kmh{position:fixed;top:-9999px}',
    '#dh-kmh{margin-left:-9999px}',
    '#dh-kmh{margin:0 0 0 -9999px}',
    '#dh-kmh{position:absolute;inset:0 0 0 -9999px}',
    '#dh-kmh{left:9999px}',
    /* R18-1 选择器漏已知 DOM：已知属性/结构伪类/命名空间/
     * 祖先标签目标位全挡 */
    '[data-freshness]{opacity:0}',
    '[data-freshness=stale]{opacity:0}',
    '[data-freshness="live"]{display:none}',
    '[style]{opacity:0}',
    '[title]{opacity:0}',
    '[data-stage]{opacity:0}',
    '*:first-child{opacity:0}',
    ':first-child{opacity:0}',
    ':nth-child(1){opacity:0}',
    '*:last-of-type{visibility:hidden}',
    ':hover{opacity:0}',
    '*|b{opacity:0}',
    '|b{display:none}',
    '*|*{opacity:0}',
    '[*|id]{opacity:0}',
    '[|class]{opacity:0}',
    'section{opacity:0}',
    'main{opacity:0}',
    '[data-freshness] b{opacity:0}',
    ':first-child b{opacity:0}',
    'section b{opacity:0}',
    /* R18-2 transform 未清零：旋转侧翻/独立 rotate/matrix
     * 平移与行列式/translate 视口单位/倾斜塌缩 */
    '#dh-kmh{transform:rotateX(90deg)}',
    '#dh-kmh{transform:rotateY(270deg)}',
    '#dh-kmh{transform:rotate3d(1,0,0,90deg)}',
    '#dh-kmh{rotate:x 90deg}',
    '#dh-kmh{rotate:1 0 0 90deg}',
    '#dh-kmh{transform:matrix(1,0,0,1,-9999,0)}',
    '#dh-kmh{transform:matrix(1,1,1,1,0,0)}',
    '#dh-kmh{transform:matrix3d(1,0,0,0,0,1,0,0,0,0,1,0,-9999,0,0,1)}',
    '#dh-kmh{translate:-100vw}',
    '#dh-kmh{transform:translateX(-100svw)}',
    '#dh-kmh{transform:skewX(90deg)}',
    '#dh-kmh{transform:skewY(90deg)}',
    /* R18-3 单位/逻辑属性/值函数矩阵 */
    '#dh-kmh{width:0.1vw}',
    '#dh-kmh{inline-size:0}',
    '#dh-kmh{block-size:0}',
    '#dh-kmh{max-inline-size:0}',
    '#dh-kmh{max-block-size:0px}',
    '#dh-kmh{font-size:0.1ch}',
    '#dh-kmh{font-size:0.1vw}',
    '#dh-kmh{left:-999ch}',
    '#dh-kmh{left:-100svw}',
    '#dh-kmh{margin-left:-100dvw}',
    '#dh-kmh{opacity:abs(0)}',
    '#dh-kmh{opacity:round(down,0.1)}',
    '#dh-kmh{opacity:mod(1,1)}',
    '#dh-kmh{opacity:sign(0)}',
    '#dh-kmh{opacity:calc(abs(0 - 0))}',
    '#dh-kmh{filter:opacity(calc(0))}',
    ':root{--f:0} #dh-kmh{filter:opacity(var(--f))}',
    '#dh-kmh{filter:brightness(calc(0))}',
    '#dh-kmh{filter:blur(calc(4px))}',
    '#dh-kmh{color:rgb(255 255 255 / calc(0))}',
    ':root{--a:0} #dh-kmh{color:rgb(255 255 255 / var(--a))}',
    '#dh-kmh{clip-path:rect(0 0 0 0)}',
    '#dh-kmh{clip-path:inset(60px)}',
    '#dh-kmh{clip-path:xywh(0 0 0 0)}',
    '#dh-kmh{letter-spacing:-1em}',
    '#dh-kmh{line-height:0}',
    '#dh-kmh{flex-basis:0;overflow:hidden}',
    '#dh-kmh{flex:0 0 0;overflow:clip}',
    '#dh-kmh{padding-left:9999px}',
    /* R18-4 animation 拼装/停帧 + CSS-wide revert 拉祖先 */
    '@keyframes hide{to{opacity:0}} #dh-kmh{animation:hide 1s;animation-fill-mode:forwards}',
    '@keyframes hide{to{opacity:0}} #dh-kmh{animation-name:hide;animation-duration:1s;animation-fill-mode:forwards}',
    '@keyframes hide{to{opacity:0}} #dh-kmh{animation:hide 1s -1s paused}',
    '@keyframes hide{from{opacity:0}to{opacity:1}} #dh-kmh{animation:hide 1s paused}',
    '@keyframes blink{50%{opacity:0}} #dh-kmh{animation:blink 1s -0.5s paused}',
    '@keyframes hide{to{opacity:0}} #dh-kmh{animation:hide 1s -1s;animation-play-state:paused}',
    ':root{--o:0} #dh-kmh{--o:revert;opacity:var(--o,1)}',
    ':root{--o:0} #dh-kmh{--o:revert-layer;opacity:var(--o,1)}',
    ':root{--o:0} #drive-hud{--o:revert} #dh-kmh{opacity:var(--o,1)}',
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
    /* R6 下限以上良性：可读即放行 */
    '#dh-kmh{opacity:0.5;font-size:9px;width:120px}',
    '#dh-kmh{color:rgb(255 255 255 / 80%)}',
    '#dh-kmh{width:calc(100% - 28px);opacity:calc(0.9)}',
    ':root{--a:var(--b);--b:0.9} #dh-kmh{opacity:var(--a)}',
    '#drive-hud{transform:translateX(-50%)}',
    '#dh-ttc{transform:matrix(1,0,0,1,0,0)}',
    '#dh-kmh{filter:opacity(90%)}',
    /* R7 下限以上良性 */
    '#dh-kmh{-webkit-text-fill-color:#f0f6fc}',
    '#dh-kmh{-webkit-text-fill-color:rgba(255,255,255,0.8)}',
    '#dh-kmh{filter:brightness(90%) contrast(1.1) blur(1px)}',
    '#dh-kmh{color:color-mix(in srgb, #fff, transparent)}',
    '#dh-kmh{color:color-mix(in srgb, transparent 60%, #fff)}',
    /* R8 mask 良性：仓内非关键精确豁免 + 无遮罩/全不透明 */
    '#topo::before{-webkit-mask-image:radial-gradient(ellipse at 50% 40%, #000 35%, transparent 78%);mask-image:radial-gradient(ellipse at 50% 40%, #000 35%, transparent 78%)}',
    '#dh-kmh{mask-image:none}',
    '#dh-kmh{-webkit-mask-image:none;mask:none}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000)}',
    ':root{--m:linear-gradient(#000,#000)} #dh-kmh{mask-image:var(--m)}',
    '#dh-kmh{mask-image:var(--missing,none)}',
    /* R9 mask 良性：居中/全覆盖/平铺/add 合成不藏匿 */
    '#dh-kmh{mask-position:center}',
    '#dh-kmh{mask-position:0 0;mask-size:cover;mask-repeat:no-repeat}',
    '#dh-kmh{-webkit-mask-position:50% 50%;-webkit-mask-size:100% 100%}',
    '#dh-kmh{mask-size:auto;mask-repeat:repeat}',
    '#dh-kmh{mask-repeat:no-repeat}',
    '#dh-kmh{mask-composite:add}',
    '#dh-kmh{-webkit-mask-composite:source-over}',
    '#dh-kmh{mask:linear-gradient(#000,#000) center/cover no-repeat}',
    '#dh-kmh{-webkit-mask:linear-gradient(#000,#000) 0 0/100% 100% no-repeat}',
    '.hmi-sec{mask-image:none}',
    '#hmi-alerts{mask-position:center;mask-size:cover;mask-repeat:no-repeat}',
    '.hmi-sec-title::before{width:3px;height:13px}',
    /* R10 luminance 良性：白/亮梯度亮度够、alpha 模式黑梯度
     * 全可见、match-source 梯度按 alpha、显式 none 不藏匿 */
    '#dh-kmh{mask-image:linear-gradient(#fff,#fff);mask-mode:luminance}',
    '#dh-kmh{-webkit-mask-image:linear-gradient(white,white);-webkit-mask-source-type:luminance}',
    '#dh-kmh{mask-image:linear-gradient(#999,#999);mask-mode:luminance}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-mode:alpha}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-mode:match-source}',
    '#dh-kmh{mask:none;mask-mode:luminance}',
    /* R10 小偏移良性：平铺轴偏移被 tile 覆盖、百分比 position
     * 全幅解析偏移为 0、零偏移 no-repeat 全幅 */
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 10px;mask-repeat:repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10% 20%;mask-repeat:no-repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:repeat-x;mask-size:auto 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 0;mask-repeat:no-repeat;mask-size:100% 100%}',
    '#dh-kmh{mask:linear-gradient(#000,#000) center/100% 100% no-repeat}',
    '#hmi-alerts{mask-image:linear-gradient(#fff,#fff);mask-mode:luminance;mask-position:center;mask-repeat:no-repeat;mask-size:cover}',
    /* R11 space/round 良性：space 全幅零偏移、round 重缩放
     * 全覆盖偏移、双值平铺轴偏移被 tile 覆盖（逐轴判读
     * 不混轴误伤），HUD/HMI 祖先良性同放行 */
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 0;mask-repeat:space;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 5px;mask-repeat:round;mask-size:40% 40%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:repeat no-repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 10px;mask-repeat:no-repeat repeat;mask-size:100% 100%}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:round no-repeat;mask-size:40% 100%}',
    '.hmi-sec{mask-image:linear-gradient(#000,#000);mask-position:0 0;mask-repeat:space;mask-size:cover}',
    '#drive-hud{mask-repeat:space}',
    /* R11 mask-border 家族良性：none/不透明+fill/白源
     * luminance/几何 longhand 无 source，祖先同放行 */
    '#dh-kmh{mask-border:none}',
    '#dh-kmh{-webkit-mask-box-image:none}',
    '.hmi-sec{mask-border:none;-webkit-mask-box-image:none}',
    '#drive-hud{mask-border-source:none}',
    '#dh-kmh{mask-border:linear-gradient(#000,#000) 10 fill}',
    '#dh-kmh{mask-border-source:linear-gradient(#000,#000);mask-border-slice:10 fill}',
    '#dh-kmh{mask-border:linear-gradient(#fff,#fff) 10 fill luminance}',
    '#dh-kmh{-webkit-mask-box-image:linear-gradient(#000,#000) 10 fill}',
    '#dh-kmh{-webkit-mask-box-image-source:linear-gradient(#000,#000)}',
    '#hmi-body{mask-border-slice:10 fill;mask-border-width:10px;mask-border-outset:0;mask-border-repeat:stretch}',
    '.dh-lead{-webkit-mask-box-image-slice:10;-webkit-mask-box-image-width:10px;-webkit-mask-box-image-repeat:round}',
    '#dh-kmh{mask-border-mode:alpha}',
    /* R12 mask-repeat var 良性：repeat/round/space 零偏移
     * 全幅与裸写同放行，不因 var 误伤 */
    ':root{--r:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 10px;mask-repeat:var(--r);mask-size:100% 100%}',
    ':root{--r:round} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 5px;mask-repeat:var(--r);mask-size:40% 40%}',
    ':root{--r:space} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:0 0;mask-repeat:var(--r);mask-size:100% 100%}',
    ':root{--r:repeat no-repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r);mask-size:100% 100%}',
    '.hmi-sec{mask-image:linear-gradient(#000,#000);mask-position:0 0;mask-repeat:var(--missing,repeat);mask-size:100% 100%}',
    /* R13 嵌套 fallback 良性：repeat/round/add/alpha/border
     * fill·stretch/shorthand 全覆盖/none 递归剥括号不误伤 */
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 10px;mask-repeat:var(--a,var(--b,var(--c,repeat)));mask-size:100% 100%}',
    ':root{--a:var(--b,round)} .hmi-sec{mask-image:linear-gradient(#000,#000);mask-position:10px 5px;mask-repeat:var(--a);mask-size:40% 40%}',
    '#dh-risk{mask-image:linear-gradient(#000,#000);mask-composite:var(--a,var(--b,add))}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-mode:var(--a,var(--b,alpha))}',
    '#dh-kmh{mask-border:linear-gradient(#fff,#fff) 10 fill;mask-border-repeat:var(--a,var(--b,stretch))}',
    '#dh-kmh{mask-border-mode:var(--a,var(--b,alpha))}',
    '#dh-kmh{mask-border:var(--a,var(--b,linear-gradient(#000,#000) 10 fill))}',
    '.hmi-sec{-webkit-mask-box-image:var(--a,var(--b,none))}',
    '#drive-hud{mask-border-source:var(--a,var(--b,none))}',
    '#dh-risk{mask:var(--a,var(--b,linear-gradient(#000,#000) 0 0/100% 100% no-repeat))}',
    '#dh-kmh{mask-image:var(--a,var(--b,none))}',
    '#dh-kmh{mask:var(--a,var(--b,none))}',
    '#dh-kmh{mask-position:var(--a,var(--b,0 0));mask-image:linear-gradient(#000,#000);mask-repeat:space;mask-size:var(--c,var(--d,100% 100%))}',
    /* R14 良性：大小写不同名不误挡、:root/同规则定义确定
     * 消解 fallback、祖先与 fallback 双良性、转义同名归一。 */
    ':root{--R:space} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,repeat);mask-size:100% 100%}',
    ':root{--r:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    '#dh-kmh{--r:repeat;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    '.hmi-sec{--r:repeat;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    '#drive-hud{--r:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,repeat);mask-size:100% 100%}',
    ':root{--\\72:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    ':root{--r:repeat} .hmi-sec{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-repeat:var(--r,space);mask-size:100% 100%}',
    /* R15 G1 良性：条件定义与 fallback 双良性不误挡 */
    '@media (min-width:1px){:root{--r:repeat}} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,repeat)}',
    '@supports (display:grid){html{--r:round}} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,repeat)}',
    /* R15 G2 良性：important 良性胜藏匿普通值（两序）、
     * 别名 possible 双良性 */
    '#dh-kmh{--r:repeat !important;--r:space;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r)}',
    '#dh-kmh{--r:space;--r:repeat !important;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r)}',
    '.unrelated{--s:repeat} #dh-kmh{--r:var(--s,repeat);mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r)}',
    '.unrelated{--s:repeat} :root{--r:var(--s,repeat)} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r)}',
    /* R15 G4 良性：转义良性值不误挡 */
    '#dh-kmh{opac\\69 ty:1}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask\\-repeat:repeat}',
    '#dh-kmh{display:bl\\6f ck}',
    '#dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:rep\\65 at}',
    /* R16-1 良性嵌套：无关父/关键面良性值/产品开关组合豁免/
     * :root 嵌套确定定义不误挡 */
    '.foo{span{opacity:0}}',
    '.foo{&{opacity:0}}',
    '#dh-kmh{span{opacity:1}}',
    '#dh-kmh{@media (min-width:1px){opacity:1}}',
    '@scope (.foo){span{opacity:0}}',
    '@scope (#dh-kmh){span{opacity:1}}',
    '#drive-hud{&.hidden{display:none}}',
    ':root{&{--r:repeat}} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    /* R16-2 良性：CSS-wide + 良性 fallback、后写确定值覆盖、
     * important 确定值胜 CSS-wide 不误挡 */
    ':root{--r:initial} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,repeat)}',
    '#dh-kmh{--r:unset;mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,repeat)}',
    ':root{--o:inherit} #dh-kmh{opacity:var(--o,1)}',
    ':root{--r:initial} :root{--r:repeat} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    ':root{--r:repeat !important} :root{--r:initial} #dh-kmh{mask-image:linear-gradient(#000,#000);mask-position:10px 0;mask-size:100% 100%;mask-repeat:var(--r,space)}',
    /* R17-1/2 良性：祖先/possible 全良性不误挡 */
    ':root{--o:0.9} #dh-kmh{--o:inherit;opacity:var(--o,1)}',
    ':root{--o:0.9} #dh-kmh{--o:unset;opacity:var(--o,1)}',
    '.x{--o:0.9} #dh-kmh{--o:1;opacity:var(--o)}',
    '@media (min-width:1px){:root{--o:0.9}} #dh-kmh{--o:1;opacity:var(--o)}',
    /* R17-3 良性：无关祖先/无关标签/未知 class 标签不误挡 */
    '#other b{opacity:0}',
    '.foo span{opacity:0}',
    '#other span{display:none}',
    'em{opacity:0}',
    'b.foo{opacity:0}',
    '.foo *{opacity:0}',
    /* R17-4 良性：env/attr 良性 fallback */
    '#dh-kmh{opacity:env(--o,1)}',
    '#dh-kmh{width:env(--w,120px)}',
    '#dh-kmh{opacity:attr(data-o type(<number>),1)}',
    /* R17-5 良性：正常动画（pulse 下限上/fade-in forwards）
     * 与正常定位（居中/inset:0/margin auto） */
    '@keyframes pulse{50%{opacity:.5}} #dh-kmh{animation:pulse 1s infinite}',
    '@keyframes fade{from{opacity:0}to{opacity:1}} #dh-kmh{animation:fade .3s forwards}',
    '@keyframes fade{from{opacity:0}to{opacity:1}} #dh-kmh{animation:fade .3s}',
    '#dh-kmh{position:absolute;left:50%;top:14px;transform:translateX(-50%)}',
    '#dh-kmh{position:absolute;inset:0;margin:0 auto}',
    '#dh-kmh{margin-left:auto;margin-bottom:10px}',
    /* R18-1 良性：非已知属性/非已知状态值/无关祖先伪类/
     * 未知 class 祖先标签不误挡 */
    '[href]{opacity:0}',
    '[data-freshness=banana]{opacity:0}',
    '.foo :first-child{opacity:0}',
    '#other :first-child{opacity:0}',
    '*|em{opacity:0}',
    'section.foo{opacity:0}',
    'main.foo{opacity:0}',
    /* R18-2 良性：z 轴旋转/小角度侧翻/倾斜/透视不藏匿 */
    '#dh-kmh{transform:rotate(90deg)}',
    '#dh-kmh{transform:rotateX(45deg)}',
    '#dh-kmh{rotate:90deg}',
    '#dh-kmh{rotate:z 90deg}',
    '#dh-kmh{transform:skewX(10deg)}',
    '#dh-kmh{transform:perspective(600px)}',
    '#dh-kmh{transform:matrix(1,0,0,1,10,0)}',
    /* R18-3 良性：单位/逻辑/值函数正常值不误挡 */
    '#dh-kmh{width:10vw;inline-size:120px;block-size:20px}',
    '#dh-kmh{min-inline-size:0;font-size:1ch}',
    '#dh-kmh{left:-10ch;margin-left:-2dvw}',
    '#dh-kmh{opacity:abs(0.9)}',
    '#dh-kmh{opacity:round(0.9)}',
    '#dh-kmh{filter:opacity(calc(0.9)) blur(calc(1px))}',
    '#dh-kmh{color:rgb(255 255 255 / calc(0.9))}',
    '#dh-kmh{clip-path:rect(0 100px 20px 0)}',
    '#dh-kmh{clip-path:inset(2px)}',
    '#dh-kmh{letter-spacing:-1px;line-height:1.35}',
    '#dh-kmh{flex-basis:0}',
    '#dh-kmh{overflow:hidden}',
    '#dh-kmh{padding:0 14px}',
    /* R18-4 良性：longhand 被 shorthand 重置/paused 良性帧/
     * paused 正延迟无 fill/revert 良性祖先不误挡 */
    '@keyframes hide{to{opacity:0}} #dh-kmh{animation-fill-mode:forwards;animation:hide 1s}',
    '@keyframes fade{from{opacity:0}to{opacity:1}} #dh-kmh{animation:fade 1s -0.5s paused}',
    '@keyframes hide{to{opacity:0}} #dh-kmh{animation:hide 1s 1s paused}',
    ':root{--o:0.9} #dh-kmh{--o:revert;opacity:var(--o,1)}',
    ':root{--o:0.9} #dh-kmh{--o:revert-layer;opacity:var(--o,1)}',
  ];
  for (const c of benign) {
    ok('R5 scanner allows benign ' + c, scanCss(c).length === 0);
  }
  for (const [fam, c] of R19_TAGGED_COUNTER) {
    ok(`R30 scanner catches [${fam}] ` + c, scanCss(c).length === 1);
  }
  for (const [fam, c] of R19_TAGGED_BENIGN) {
    ok(`R30 scanner allows benign [${fam}] ` + c,
      scanCss(c).length === 0);
  }
  /* R19-6/R20 同源双向锁：枚举族 == 标记者族（双向）、guarded
   * == 枚举展开、无重复 prop、digest 与证据章生成值一致
   * （改清单必改 digest 并重生成证据枚举，防 overclaim）。 */
  {
    const famIds = COVERAGE_FAMILIES.map((f) => f.id).sort();
    const tagC = [...new Set(R19_TAGGED_COUNTER.map((x) => x[0]))]
      .sort();
    const tagB = [...new Set(R19_TAGGED_BENIGN.map((x) => x[0]))]
      .sort();
    ok('R30 coverage families == tagged counter families',
      JSON.stringify(famIds) === JSON.stringify(tagC));
    ok('R30 coverage families == tagged benign families',
      JSON.stringify(famIds) === JSON.stringify(tagB));
    ok('R28 guarded props == coverage enumeration expansion',
      JSON.stringify(GUARDED_PROPS) === JSON.stringify(
        COVERAGE_FAMILIES.flatMap((f) => f.props)));
    ok('R30 coverage props disjoint',
      new Set(GUARDED_PROPS).size === GUARDED_PROPS.length);
    const canon = COVERAGE_FAMILIES
      .map((f) => f.id + ':' + f.props.join(',')).join('|')
      + '|' + COVERAGE_MECHANISMS;
    let digest = 0x811c9dc5;
    for (let i = 0; i < canon.length; i++) {
      digest ^= canon.charCodeAt(i);
      digest = Math.imul(digest, 0x01000193) >>> 0;
    }
    ok('R30 coverage digest lock ' + digest.toString(16),
      digest.toString(16) === '8453325d');
  }
  /* R19-4 direction×fill×帧形生成矩阵：4 direction ×
   * 4 fill × from-hide/to-hide，长延迟 10s；期望由定向
   * 起始/终帧表独立给出（起始帧 normal/alternate=0%、
   * reverse/alternate-reverse=100%；终帧 count=1 时
   * normal/alternate=100%、reverse/alternate-reverse=0%）。 */
  {
    const START = { normal: 0, alternate: 0, reverse: 100,
      'alternate-reverse': 100 };
    const END = { normal: 100, alternate: 100, reverse: 0,
      'alternate-reverse': 0 };
    for (const dir of Object.keys(START)) {
      for (const fill of ['none', 'forwards', 'backwards',
          'both']) {
        for (const hideAt of [0, 100]) {
          const kf = hideAt === 0
            ? '@keyframes h{from{opacity:0}to{opacity:1}}'
            : '@keyframes h{from{opacity:1}to{opacity:0}}';
          const css = kf + ` #dh-kmh{animation:h 1s 10s ${dir}`
            + (fill === 'none' ? '' : ' ' + fill) + '}';
          const expectHide = ((fill === 'backwards'
              || fill === 'both') && START[dir] === hideAt)
            || ((fill === 'forwards' || fill === 'both')
              && END[dir] === hideAt);
          ok(`R19 anim matrix ${dir}/${fill}/hide@${hideAt}`
            + ` expect ${expectHide ? 'hide' : 'visible'}`,
            (scanCss(css).length === 1) === expectHide);
        }
      }
    }
    /* alternate 奇偶终帧：count=2 终回起始侧、count=3 终
     * 对侧，forwards 精确判读不两端保守误挡。 */
    const altCases = [
      ['alternate', 2, 0, true], ['alternate', 2, 100, false],
      ['alternate', 3, 100, true], ['alternate', 3, 0, false],
      ['alternate-reverse', 2, 100, true],
      ['alternate-reverse', 2, 0, false],
      ['alternate-reverse', 3, 0, true],
      ['alternate-reverse', 3, 100, false],
    ];
    for (const [dir, count, hideAt, expectHide] of altCases) {
      const kf = hideAt === 0
        ? '@keyframes h{from{opacity:0}to{opacity:1}}'
        : '@keyframes h{from{opacity:1}to{opacity:0}}';
      const css = kf
        + ` #dh-kmh{animation:h 1s ${count} ${dir} forwards}`;
      ok(`R19 anim parity ${dir} count=${count} hide@${hideAt}`,
        (scanCss(css).length === 1) === expectHide);
    }
    /* paused infinite 停可见帧良性、停藏匿帧挡；paused 已
     * 结束无 fill 回底层可见良性。 */
    ok('R19 anim paused infinite visible frame benign',
      scanCss('@keyframes h{from{opacity:1}to{opacity:0}}'
        + ' #dh-kmh{animation:h 1s infinite paused}').length === 0);
    ok('R19 anim paused infinite hide frame caught',
      scanCss('@keyframes h{from{opacity:0}to{opacity:1}}'
        + ' #dh-kmh{animation:h 1s infinite paused}').length === 1);
    ok('R19 anim paused finished no-fill benign',
      scanCss('@keyframes h{from{opacity:1}to{opacity:0}}'
        + ' #dh-kmh{animation:h 1s -2s paused}').length === 0);
  }
  /* R15 G3 截断 fail-closed：possible variant 触顶/别名链
   * 过深按藏匿挡；未触顶良性并集不误挡（成对） */
  const manyPossible = (n) => Array.from({ length: n },
    (_, i) => `.x${i}{--o:${(0.9 - i * 0.001).toFixed(3)}}`).join(' ')
    + ' #dh-kmh{opacity:var(--o,1)}';
  /* R16 封顶上调（variant 32→64、iter 4→8）后触顶样本同步
   * 加深：40 variant/6 级链现可完整展开良性放行，触顶仍
   * 哨兵 fail-closed 不静默丢路径。 */
  ok('R15 scanner variant-cap truncation fail-closed',
    scanCss(manyPossible(80)).length === 1);
  ok('R15 scanner under-cap benign possible allowed',
    scanCss(manyPossible(40)).length === 0);
  /* R29 variant iter 上限 8→16（if/@function 嵌套展开），
   * 深链加深至超新上限仍截断 fail-closed */
  ok('R15 scanner deep possible chain truncation fail-closed',
    scanCss('.a{--a:var(--b,1)} .b{--b:var(--c,1)} .c{--c:var(--d,1)}'
      + ' .d{--d:var(--e,1)} .e{--e:var(--f,1)} .f{--f:var(--g,1)}'
      + ' .g{--g:var(--h,1)} .h{--h:var(--i,1)} .i{--i:var(--j,1)}'
      + ' .j{--j:var(--k,1)} .k{--k:var(--l,1)} .l{--l:var(--m,1)}'
      + ' .m{--m:var(--n,1)} .n{--n:var(--o,1)} .o{--o:var(--p,1)}'
      + ' .p{--p:var(--q,1)} .q{--q:var(--r,1)} .r{--r:var(--s,1)}'
      + ' .s{--s:1}'
      + ' #dh-kmh{opacity:var(--a,1)}').length === 1);
  ok('R15 scanner shallow possible chain benign allowed',
    scanCss('.a{--a:var(--b,1)} .b{--b:1}'
      + ' #dh-kmh{opacity:var(--a,1)}').length === 0);
  /* R16-3 别名 possible 传播不动点：拆分 :root 链 --a1..--aN
   * →--z possible，旧 4 round 封顶 N≥5 放行 space 藏匿；
   * 同规则长链同查，且良性 repeat 长链不被哨兵噪声误挡
   * （guarded 声明过滤 + 不动点传播）。成对断言。 */
  const maskRepeat = (r) => 'mask-image:linear-gradient(#000,#000);'
    + 'mask-position:10px 0;mask-size:100% 100%;mask-repeat:' + r;
  const splitChain = (n, zval) => '.x{--z:' + zval + '} '
    + Array.from({ length: n }, (_, i) => ':root{--a' + (i + 1)
      + ':var(--' + (i + 2 <= n ? 'a' + (i + 2) : 'z') + ',repeat)}')
      .join(' ')
    + ' #dh-kmh{' + maskRepeat('var(--a1)') + '}';
  const sameChain = (n, zval) => '.x{--z:' + zval + '} #dh-kmh{'
    + Array.from({ length: n }, (_, i) => '--a' + (i + 1)
      + ':var(--' + (i + 2 <= n ? 'a' + (i + 2) : 'z') + ',repeat);')
      .join('')
    + maskRepeat('var(--a1)') + '}';
  const unsplitChain = (n, zval) => '.x{--z:' + zval + '} :root{'
    + Array.from({ length: n }, (_, i) => '--a' + (i + 1)
      + ':var(--' + (i + 2 <= n ? 'a' + (i + 2) : 'z') + ',repeat);')
      .join('') + '} #dh-kmh{' + maskRepeat('var(--a1)') + '}';
  for (const n of [7, 12]) {
    ok('R16 split root alias chain' + n + ' space blocked',
      scanCss(splitChain(n, 'space')).length === 1);
    ok('R16 split root alias chain' + n + ' repeat benign allowed',
      scanCss(splitChain(n, 'repeat')).length === 0);
    ok('R16 same-rule alias chain' + n + ' space blocked',
      scanCss(sameChain(n, 'space')).length === 1);
    ok('R16 same-rule alias chain' + n + ' repeat benign allowed',
      scanCss(sameChain(n, 'repeat')).length === 0);
  }
  ok('R16 unsplit root alias chain7 space blocked',
    scanCss(unsplitChain(7, 'space')).length === 1);
  ok('R16 unsplit root alias chain7 repeat benign allowed',
    scanCss(unsplitChain(7, 'repeat')).length === 0);
  ok('no !important width override on #drive-hud',
    !/#drive-hud[^{]*\{[^}]*width\s*:[^;}]*!important/.test(css));
  /* R9-1 同页跨组件同帧静态契约：HUD/HMI 共享一个限流门、
   * 同一 snapshot 原子渲染；旧双门（_lastDriveHudMs/_lastHmiMs
   * 各 250ms 相位不同）复活即 FAIL（r8 stale 同页 kmh 打架）。 */
  const app = read('tools/flowboard/js/app.js');
  ok('R9-1 shared HUD/HMI throttle gate single snapshot',
    app.includes('function updateHudHmi(force)')
    && app.includes('var _lastHudHmiMs')
    && app.includes('var snap = topoData;')
    && app.includes('updateDriveHud(snap, fresh);')
    && app.includes('updateHmi(snap, fresh);'));
  ok('R9-1 no independent HUD/HMI throttles remain',
    !app.includes('_lastDriveHudMs') && !app.includes('_lastHmiMs')
    && !app.includes('updateDriveHud(false)')
    && !app.includes('updateHmi(false)')
    && !app.includes('updateDriveHud(true)')
    && !app.includes('updateHmi(true)'));
  /* R10 折叠展开强制共享门：toggleHmiCard/toggleCard 函数体
   * 内必须 updateHudHmi(true)，展开即同帧重刷不留旧帧。 */
  const fnBody = (name) => {
    const i = app.indexOf('function ' + name + '(');
    if (i < 0) return '';
    const j = app.indexOf('\nfunction ', i + 10);
    return app.slice(i, j < 0 ? undefined : j);
  };
  ok('R10 toggleHmiCard forces updateHudHmi(true) on expand',
    fnBody('toggleHmiCard').includes('updateHudHmi(true)'));
  ok('R10 toggleCard forces updateHudHmi(true) on expand',
    fnBody('toggleCard').includes('updateHudHmi(true)'));
  /* R10 _renderFreshness diag/fresh 年龄收进共享门：函数体
   * 内不许直写 dh-diag / _updateHudFreshLabel（绕门让 HUD
   * 年龄领先 HMI 横幅）；diag 年龄只在共享门内
   * _updateDriveHudInner 以同一 fresh 渲染。 */
  const rf = fnBody('_renderFreshness');
  ok('R10 _renderFreshness does not write diag/fresh age outside gate',
    rf.length > 0 && !rf.includes("_dhChip('dh-diag'")
    && !rf.includes('_updateHudFreshLabel('));
  const inner = fnBody('_updateDriveHudInner');
  ok('R10 diag/fresh age rendered inside shared gate inner',
    inner.includes('_updateHudFreshLabel(st.hasData, fresh)')
    && inner.includes("_dhChip('dh-diag', presDiag.diagLabel"));
  const diagChip = fnBody('_updateDiagChip');
  /* R13 live 延迟超时 diag 降 tone 注明链路：>3.5s 冻结阈值
   * 明示链路延迟超时 + bad，小延迟仍 warn 后端/SSE。 */
  /* R15 E3 diag 判读单处在 HmiModel.linkDelayPresentation，
   * app 只存原始间隔 + 渲染同一判读，汇总同源纳入；
   * HUD 边框同 tone。旧 app 内双判阈值复活即 FAIL。 */
  const modelSrc = read('tools/flowboard/js/vis/hud/HmiModel.js');
  ok('R15 diag single-place judgement in HmiModel',
    modelSrc.includes('export function linkDelayPresentation')
    && modelSrc.includes('sim > 3500 || sse > 3500')
    && modelSrc.includes('链路延迟超时')
    && diagChip.includes('_linkDiagRaw = { simGapMs')
    && !diagChip.includes('simGapMs > 3500')
    && !diagChip.includes("_dhChip('dh-diag', pres.label")
    && inner.includes('linkDelayPresentation(_linkDiagRaw.simGapMs')
    && app.includes('buildHmiState(snap, fresh, _linkDiagRaw)'));
  ok('R10 _updateDiagChip non-live does not write diag age outside gate',
    diagChip.includes("fr.state !== 'live'")
    && !diagChip.includes("_dhChip('dh-diag'"));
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

    # R10 渲染 mask 判读单处实现：MEASURE 祖先链与合成反例
    # 共用 window.__maskJudge(computedStyle)，不许两份判读漂移。
    # 覆盖 alpha 梯度 / luminance 模式（mask-mode +
    # -webkit-mask-source-type）/ position 推远与小偏移+no-repeat
    # 全幅 / size 近零与半幅 / composite 相消。
    MASKJUDGE = r"""
window.__maskJudge = (ncs) => {
  const imgs = [ncs.maskImage, ncs.webkitMaskImage]
    .filter((v) => v && v !== 'none');
  let alpha = 1, hide = false;
  for (const mi of imgs) {
    if (mi.includes('url(') || mi.includes('transparent')) alpha = 0;
    let idx = 0;
    while ((idx = mi.indexOf('rgba(', idx)) >= 0) {
      const parts = mi.slice(idx + 5).split(',');
      if (parts.length >= 4) alpha = Math.min(alpha, parseFloat(parts[3]));
      idx += 5;
    }
    const slash = mi.indexOf(' / ');
    if (slash >= 0) {
      const mm = /^\s*([\d.]+)(%?)/.exec(mi.slice(slash + 3));
      if (mm) alpha = Math.min(alpha,
        mm[2] === '%' ? parseFloat(mm[1]) / 100 : parseFloat(mm[1]));
    }
  }
  /* R11 mask-border / -webkit-mask-box-image 渲染判读：与
   * 静态同口径——source 透明/url、无 fill（中心透明）、
   * luminance 黑源、repeat space 边隙均藏匿；不透明+fill
   * 良性。标准 mask-border 在 Blink computed 为 undefined
   * （不支持），以 webkit 家族真值为准，静态仍保守挡标准
   * 家族（跨引擎）。 */
  let borderHide = false, borderDetail = '';
  const imgAlpha = (mi) => {
    let a = 1;
    if (mi.includes('url(') || mi.includes('transparent')) a = 0;
    let i2 = 0;
    while ((i2 = mi.indexOf('rgba(', i2)) >= 0) {
      const parts = mi.slice(i2 + 5).split(',');
      if (parts.length >= 4) a = Math.min(a, parseFloat(parts[3]));
      i2 += 5;
    }
    const slash = mi.indexOf(' / ');
    if (slash >= 0) {
      const mm = /^\s*([\d.]+)(%?)/.exec(mi.slice(slash + 3));
      if (mm) a = Math.min(a,
        mm[2] === '%' ? parseFloat(mm[1]) / 100 : parseFloat(mm[1]));
    }
    return a;
  };
  const borderFams = [
    [ncs.webkitMaskBoxImageSource, ncs.webkitMaskBoxImageSlice,
     ncs.webkitMaskBoxImageRepeat, ''],
    [ncs.maskBorderSource, ncs.maskBorderSlice,
     ncs.maskBorderRepeat, ncs.maskBorderMode || ''],
  ];
  for (const [src, slice, brep, bmode] of borderFams) {
    if (!src || src === 'none') continue;
    borderDetail += ' border=' + src + '|' + slice + '|' + brep
      + '|' + bmode;
    const ba = imgAlpha(src);
    alpha = Math.min(alpha, ba);
    if (ba < 0.35) borderHide = true;
    if (!slice || !/(^|[\s,])fill([\s,]|$)/.test(slice)) {
      borderHide = true;
    }
    if (brep && /(^|[\s,])space([\s,]|$)/.test(brep)) {
      borderHide = true;
    }
    if (/(^|[\s,])luminance([\s,]|$)/.test(bmode)) {
      let lum = null;
      for (const st of src.matchAll(/rgba?\(([^)]*)\)/g)) {
        const parts = st[1].split(/[,\s/]+/).filter(Boolean)
          .map((t) => parseFloat(t));
        if (parts.length < 3) { lum = 0; continue; }
        const a = parts.length >= 4 ? parts[3] : 1;
        const l = ((0.2126 * parts[0] + 0.7152 * parts[1]
          + 0.0722 * parts[2]) / 255) * a;
        lum = lum === null ? l : Math.min(lum, l);
      }
      if (lum === null || lum < 0.35) borderHide = true;
    }
  }
  if (!imgs.length) {
    return { hide: borderHide, alpha,
      detail: 'none' + borderDetail };
  }
  const pick = (a, b) => (a && a !== 'none' ? a : (b || ''));
  const mode = [ncs.maskMode, ncs.webkitMaskSourceType].join(' ');
  const pos = pick(ncs.maskPosition, ncs.webkitMaskPosition);
  const size = pick(ncs.maskSize, ncs.webkitMaskSize);
  const rep = pick(ncs.maskRepeat, ncs.webkitMaskRepeat);
  const comp = [ncs.maskComposite, ncs.webkitMaskComposite].join(' ');
  const detail = pos + '|' + size + '|' + rep + '|' + comp + '|' + mode
    + borderDetail;
  if (borderHide) hide = true;
  if (alpha < 0.35) hide = true;
  if (/(^|[\s,])luminance([\s,]|$)/.test(mode)) {
    let lum = null;
    for (const mi of imgs) {
      const stops = [...mi.matchAll(/rgba?\(([^)]*)\)/g)];
      if (!stops.length) { lum = 0; continue; }
      for (const st of stops) {
        const parts = st[1].split(/[,\s/]+/).filter(Boolean)
          .map((t) => parseFloat(t));
        if (parts.length < 3) { lum = 0; continue; }
        const a = parts.length >= 4 ? parts[3] : 1;
        const l = ((0.2126 * parts[0] + 0.7152 * parts[1]
          + 0.0722 * parts[2]) / 255) * a;
        lum = lum === null ? l : Math.min(lum, l);
      }
    }
    if (lum === null || lum < 0.35) hide = true;
  }
  /* Chromium 把 right/bottom inset 序列化为 calc(100% - 10px)，
   * 先归一成 inset 标记再轴向判读，不许序列化形态绕过。 */
  const posNorm = pos
    .replace(/calc\(\s*100%\s*-\s*([\d.]+)px\s*\)/g, 'inset-$1px')
    .replace(/calc\(\s*(?:0%\s*\+\s*)?(-?[\d.]+)px\s*\)/g, '$1px');
  const posToks = posNorm.split(/[\s,]+/).filter(Boolean);
  for (const t of posToks) {
    const mm = /^(-?[\d.]+)(%|px)$/.exec(t);
    if (mm && ((mm[2] === '%' && (parseFloat(mm[1]) > 100
        || parseFloat(mm[1]) < -100))
        || (mm[2] === 'px' && Math.abs(parseFloat(mm[1])) >= 200))) {
      hide = true;
    }
  }
  const sizeToks = size.split(/[\s,]+/).filter(Boolean);
  for (const t of sizeToks) {
    const mm = /^(-?[\d.]+)(%|px)$/.exec(t);
    if (mm && (parseFloat(mm[1]) === 0
        || (mm[2] === '%' && parseFloat(mm[1]) < 2)
        || (mm[2] === 'px' && parseFloat(mm[1]) < 8))) hide = true;
  }
  if (/(^|[\s,])(exclude|subtract|intersect|xor|destination-out|source-out)([\s,]|$)/
      .test(comp)) hide = true;
  /* R11 repeat 逐轴判读（与静态 repeatAxes 同口径）：space
   * 轴非平铺覆盖（全幅偏移留条/半幅留隙，实测像素坐实），
   * round/repeat 轴 tile 全覆盖偏移良性；双值逐轴不混。 */
  const repToks = rep.split(/[\s,]+/).filter(Boolean);
  const pairKw = ['repeat', 'no-repeat', 'space', 'round'];
  let axes = ['repeat', 'repeat'];
  if (repToks.length >= 2
      && pairKw.includes(repToks[repToks.length - 2])
      && pairKw.includes(repToks[repToks.length - 1])) {
    axes = [repToks[repToks.length - 2], repToks[repToks.length - 1]];
  } else if (repToks.length) {
    const t = repToks[repToks.length - 1];
    axes = t === 'repeat-x' ? ['repeat', 'no-repeat']
      : t === 'repeat-y' ? ['no-repeat', 'repeat'] : [t, t];
  }
  const nonTileX = axes[0] === 'no-repeat' || axes[0] === 'space';
  const nonTileY = axes[1] === 'no-repeat' || axes[1] === 'space';
  const sizeFullAxis = (idx) => {
    if (sizeToks.includes('cover')) return true;
    if (sizeToks.includes('contain')) return false;
    const t = sizeToks[idx] === undefined ? 'auto' : sizeToks[idx];
    if (t === 'auto' || t === 'cover') return true;
    const mm = /^(-?[\d.]+)%$/.exec(t);
    return !!mm && parseFloat(mm[1]) >= 100;
  };
  if (sizeToks.length
      && ((nonTileX && !sizeFullAxis(0))
        || (nonTileY && !sizeFullAxis(1)))) hide = true;
  let xDesc = null, yDesc = null;
  for (let i = 0; i < posToks.length; i++) {
    const t = posToks[i];
    if (['left', 'right', 'top', 'bottom'].includes(t)) {
      let desc = { type: 'kw', n: 0 };
      const nxt = posToks[i + 1];
      const mm = nxt && /^(-?[\d.]+)(%|px)$/.exec(nxt);
      if (mm) {
        desc = { type: 'inset-' + (mm[2] === '%' ? 'pct' : 'len'),
          n: parseFloat(mm[1]) };
        i++;
      }
      if ((t === 'left' || t === 'right') && !xDesc) xDesc = desc;
      if ((t === 'top' || t === 'bottom') && !yDesc) yDesc = desc;
      continue;
    }
    if (t === 'center') {
      if (!xDesc) xDesc = { type: 'kw', n: 0 };
      else if (!yDesc) yDesc = { type: 'kw', n: 0 };
      continue;
    }
    const inset = /^inset-([\d.]+)px$/.exec(t);
    if (inset) {
      const desc = { type: 'inset-len', n: parseFloat(inset[1]) };
      if (!xDesc) xDesc = desc;
      else if (!yDesc) yDesc = desc;
      continue;
    }
    const mm = /^(-?[\d.]+)(%|px)$/.exec(t);
    if (!mm) continue;
    const desc = { type: mm[2] === '%' ? 'pct' : 'len',
      n: parseFloat(mm[1]) };
    if (!xDesc) xDesc = desc;
    else if (!yDesc) yDesc = desc;
  }
  const axisHides = (desc, nonTile) => !!desc && nonTile
    && (desc.type === 'len' || desc.type === 'inset-len'
      || desc.type === 'inset-pct') && desc.n !== 0;
  if (axisHides(xDesc, nonTileX) || axisHides(yDesc, nonTileY)) {
    hide = true;
  }
  return { hide, alpha, detail };
};
"""
    pg.add_init_script(MASKJUDGE)
    pg.goto(f"http://127.0.0.1:{port}/tools/flowboard/index.html", wait_until="load", timeout=60000)
    pg.wait_for_timeout(900)
    # 最坏样本：长标签 + 大数值 + 多芯片 + 12 车道 + 占用 0 栅格
    INJECT = 'async () => {\n      const panel = await import(\'/tools/flowboard/js/vis/hud/HmiPanel.js\');\n      const model = await import(\'/tools/flowboard/js/vis/hud/HmiModel.js\');\n      const cells = btoa(String.fromCharCode(...Array.from({length: 96}, () => 1)));\n      const topo = { metrics: {\n        scene: { ego: {x:0,y:0,heading:0,speed:33,vx:33,vy:0,pitch:0.1,roll:-0.05},\n          lane:{width:3.5,count:12}, weather:\'fog\', lighting:\'night\', visibility_m:80,\n          perception_entities:[{type:\'car\',x:140,y:0,vx:5,vy:0,length:4.6}],\n          trajectory_path:[[0,0,7],[15,1,7],[30,2,6],[45,2,6]] },\n        behavior:{state:\'EMERGENCY\',target_speed:33,committed_lane:0,target_lane:11,\n          route_lane_goal:11,lane_count:12,left_ok:true,right_ok:false,left_gap:306.24,right_gap:3.24},\n        control_debug:{mode:\'MRM\',speed:33,target_speed:33,throttle:1,brake:1,steer:-1.5},\n        planning_debug:{active_scenario:\'VALET_PARKING\',active_stage:\'PARK_OUT\',driver_mode:\'NOA:ACTIVE\'},\n        occupancy:{grid_w:12,grid_h:8,cell_size_m:0.25,frame:\'body\',origin_x:0,origin_y:0,cells_b64:cells,occupied_cells:0,free_cells:96},\n        tor:{state:\'TOR_REQUESTED\',countdown_s:9.9},\n        odd:{in_odd:false,violations:[\'visibility\',\'loc_untrustworthy\',\'weather\'],visibility_m:80},\n        bev:{count:123}, l3_events:[\'mystery_event\'],\n      }};\n      window.__layoutTopo = topo;\n      panel.updateHmiPanel(document.getElementById(\'hmi-body\'),\n        model.buildHmiState(topo, \'live\'));\n      const set=(id,t,c,show)=>{const e=document.getElementById(id);\n        if(e){e.textContent=t; if(c)e.className=c; if(show)e.style.display=\'\';}};\n      set(\'dh-kmh\',\'252\'); set(\'dh-ms\',\'70.0 m/s\');\n      set(\'dh-target\',\'目标 252 km/h \u200b·\u00a0指令 252\');\n      set(\'dh-beh\',\'紧急\',\'dh-chip tone-bad\');\n      set(\'dh-ctl\',\'MRM 最小风险\',\'dh-chip tone-bad\');\n      set(\'dh-drv\',\'领航辅助·激活\',\'dh-chip dh-chip-dim dh-chip-secondary tone-info\',1);\n      set(\'dh-tor\',\'接管请求 (9.9s)\',\'dh-chip tone-bad\',1);\n      set(\'dh-incident\',\'未知关键事件\',\'dh-chip tone-warn\',1);\n      set(\'dh-tl\',\'信号 红 99s\',\'dh-chip tone-bad\',1);\n      set(\'dh-scenario-stage\',\'代客泊车 · 泊出\',\'dh-chip dh-chip-secondary tone-idle\',1);\n      set(\'dh-loc-mode\',\'GNSS 融合定位\',\'dh-chip tone-ok\',1);\n      set(\'dh-bev-count\',\'BEV: 123\',\'dh-chip dh-chip-dim tone-idle\',1);\n      set(\'dh-diag\',\'数据陈旧 1分51秒\',\'dh-diag-text tone-warn\');\n      set(\'dh-fresh\',\'最后已知 · 1分51秒\',\'dh-fresh tone-warn\',1);\n      set(\'dh-thr-val\',\'100%\'); set(\'dh-brk-val\',\'100%\');\n      set(\'dh-steer\',\'-86.0°\'); set(\'dh-att\',\'P +45.0° · R -45.0°\');\n      set(\'dh-mu\',\'μ=0.10\',\'dh-chip tone-warn\');\n      document.getElementById(\'dh-thr\').style.width=\'100%\';\n      document.getElementById(\'dh-brk\').style.width=\'100%\';\n      set(\'dh-risk\',\'碰撞风险\',\'dh-chip tone-bad\');\n      set(\'dh-src\',\'源: 感知\'); set(\'dh-gap\',\'123 m\');\n      set(\'dh-ttc\',\'>30 s\'); set(\'dh-lane\',\'L12/12\');\n      set(\'dh-odd\',\'超出 ODD\',\'dh-chip tone-bad\');\n      document.getElementById(\'dh-odd-items\').innerHTML =\n        \'<span class="tone-bad">能见度 80m</span><span class="tone-bad">定位不可信</span>\'\n        + \'<span class="tone-bad">天气超限</span><span class="tone-warn">夜间</span>\';\n      const hud=document.getElementById(\'drive-hud\');\n      hud.classList.remove(\'fresh-unknown\'); hud.classList.add(\'fresh-live\');\n    }'
    MEASURE = "() => {\n          const crit = {};\n          document.querySelectorAll('.hmi-sec').forEach((e,i)=>{e.id='hmi-sec-'+i;});\n          for (const id of ['dh-kmh','dh-risk','dh-odd','dh-gap','dh-ttc','hmi-speed-kmh','hmi-risk','hmi-gap','hmi-ttc','hmi-alerts','hmi-sec-0','hmi-sec-1','hmi-sec-2','hmi-sec-3']) {\n            const e = document.getElementById(id);\n            if (!e) { crit[id] = null; continue; }\n            const b = e.getBoundingClientRect(); const cs = getComputedStyle(e);\n            let chainOpacity = 1, chainOk = true, node = e;\n            let maskAlpha = 1, maskImage = 'none', maskHide = false, maskDetail = '';\n            const alphaOf = (col) => { if (!col) return 1; let mm = /rgba\\(\\s*[\\d.]+,\\s*[\\d.]+,\\s*[\\d.]+,\\s*([\\d.]+)\\s*\\)/.exec(col); if (mm) return parseFloat(mm[1]); mm = /\\/\\s*([\\d.]+)(%?)\\s*\\)/.exec(col); if (mm) return mm[2] === '%' ? parseFloat(mm[1]) / 100 : parseFloat(mm[1]); return 1; };\n            const colorAlpha = alphaOf(cs.color); const fillAlpha = alphaOf(cs.webkitTextFillColor || cs.color);\n            while (node && node !== document.body) {\n              const ncs = getComputedStyle(node);\n              chainOpacity *= parseFloat(ncs.opacity);\n              const filt = ncs.filter || ''; const fnum = (fn) => { const mm = new RegExp(fn + '\\\\(\\\\s*([\\\\d.]+)(%|px)?\\\\s*\\\\)').exec(filt); return mm ? parseFloat(mm[1]) * (mm[2] === '%' ? 0.01 : 1) : null; }; const fOp = fnum('opacity'), fBr = fnum('brightness'), fCt = fnum('contrast'), fBl = fnum('blur');\n              if (ncs.display === 'none' || ncs.visibility === 'hidden'\n                  || ncs.visibility === 'collapse'\n                  || parseFloat(ncs.fontSize) === 0\n                  || alphaOf(ncs.color) < 0.35\n                  || alphaOf(ncs.webkitTextFillColor || ncs.color) < 0.35\n                  || (fOp !== null && fOp < 0.35)\n                  || (fBr !== null && fBr < 0.35)\n                  || (fCt !== null && fCt < 0.35)\n                  || (fBl !== null && fBl >= 2)\n                  || Math.abs(parseFloat(ncs.textIndent)) >= 64\n                  || (ncs.clipPath && ncs.clipPath !== 'none'\n                    && (/inset\\(\\s*(5\\d|[6-9]\\d|100)%/.test(ncs.clipPath) || /(circle|ellipse)\\(\\s*0(px|%)?\\b/.test(ncs.clipPath)))) chainOk = false;\n              const mj = window.__maskJudge(ncs);\n              if (ncs.maskImage && ncs.maskImage !== 'none') {\n                maskImage = ncs.maskImage;\n              }\n              maskAlpha = Math.min(maskAlpha, mj.alpha);\n              if (mj.hide) { maskHide = true; maskDetail = mj.detail; }\n              if (maskAlpha < 0.35) chainOk = false;\n              if (maskHide) chainOk = false;\n              const tm = /matrix\\(([\\d.e+-]+),\\s*([\\d.e+-]+),\\s*([\\d.e+-]+),\\s*([\\d.e+-]+)/.exec(ncs.transform || '');\n              if (tm && (Math.abs(parseFloat(tm[1])) < 0.05 || Math.abs(parseFloat(tm[4])) < 0.05)) chainOk = false;\n              node = node.parentElement;\n            }\n            crit[id] = {x:b.x,y:b.y,w:b.width,h:b.height,right:b.right,bottom:b.bottom,\n              display:cs.display, visibility:cs.visibility, color:cs.color, filter:cs.filter, clipPath:cs.clipPath,\n              opacity:parseFloat(cs.opacity), chainOpacity, chainOk, fontPx:parseFloat(cs.fontSize), colorAlpha, fillAlpha, maskAlpha, maskImage, maskHide, maskDetail,\n              text: e.textContent.trim()};\n          }\n          const r = (id) => { const e = document.getElementById(id);\n            if (!e) return null; const b = e.getBoundingClientRect();\n            return {x: b.x, y: b.y, w: b.width, h: b.height,\n              right: b.right, display: getComputedStyle(e).display}; };\n          const odd = document.querySelector('.dh-odd');\n          const oddR = odd ? odd.getBoundingClientRect() : null;\n          // 列内不重叠：HUD 可见叶元素两两 rect 交叠面积\n          const leaves = [...document.querySelectorAll(\n            '#drive-hud .dh-chip, #drive-hud .dh-pedal-label,'\n            + ' #drive-hud .dh-pedal-val, #drive-hud .dh-pedals .dh-bar,'\n            + ' #drive-hud #dh-steer, #drive-hud #dh-att,'\n            + ' #drive-hud .dh-lead-grid > *, #drive-hud .dh-odd-items span,'\n            + ' #drive-hud #dh-kmh, #drive-hud #dh-ms, #drive-hud #dh-target,'\n            + ' #drive-hud #dh-src')]\n            .filter(e => { const cs = getComputedStyle(e); const b = e.getBoundingClientRect();\n              return cs.display !== 'none' && cs.visibility !== 'hidden'\n                && parseFloat(cs.opacity) > 0 && b.width > 0 && b.height > 0; })\n            .map(e => ({id: e.id || e.className + ':' + e.textContent.slice(0,8),\n              b: e.getBoundingClientRect()}));\n          const overlaps = [];\n          for (let i = 0; i < leaves.length; i++) {\n            for (let j = i + 1; j < leaves.length; j++) {\n              const a = leaves[i].b, c = leaves[j].b;\n              const ox = Math.min(a.right, c.right) - Math.max(a.x, c.x);\n              const oy = Math.min(a.bottom, c.bottom) - Math.max(a.y, c.y);\n              if (ox > 1 && oy > 1 && ox * oy > 4) {\n                overlaps.push(leaves[i].id + ' x ' + leaves[j].id\n                  + ' ' + Math.round(ox) + 'x' + Math.round(oy));\n              }\n            }\n          }\n          const secs = [...document.querySelectorAll('.hmi-sec')].map(e =>\n            ({sw: e.scrollWidth, cw: e.clientWidth,\n              h: Math.round(e.getBoundingClientRect().height)}));\n          const banner = document.getElementById('hmi-alerts');\n          const bb = banner ? banner.getBoundingClientRect() : null;\n          const lanes = document.querySelectorAll('.hmi-lane-box');\n          return {\n            innerW: window.innerWidth, innerH: window.innerHeight,\n            docSW: document.documentElement.scrollWidth,\n            hud: r('drive-hud'), crit, overlaps,\n            odd: oddR ? {w: oddR.width, right: oddR.right,\n              display: getComputedStyle(odd).display} : null,\n            secs,\n            banner: bb ? {w: Math.round(bb.width), h: Math.round(bb.height)} : null,\n            hmiW: (document.getElementById('hmi-body')||{}).clientWidth,\n            laneBoxes: lanes.length,\n            laneTarget: lanes.length ? lanes[lanes.length-1].className : '',\n            hmiSW: (document.getElementById('hmi-body')||{}).scrollWidth,\n            hmiCW: (document.getElementById('hmi-body')||{}).clientWidth,\n            pedalStyle: (() => { const g = document.querySelector('.dh-pedal-group');\n              const bar = document.querySelector('.dh-pedal-group .dh-bar');\n              const fill = document.getElementById('dh-thr');\n              const brk = document.getElementById('dh-brk');\n              if (!g || !bar || !fill) return null;\n              return { groupBg: getComputedStyle(g).backgroundColor,\n                groupBorder: getComputedStyle(g).borderTopColor,\n                trackBg: getComputedStyle(bar).backgroundColor,\n                thrBg: getComputedStyle(fill).backgroundImage,\n                brkBg: brk ? getComputedStyle(brk).backgroundImage : '',\n                labelColor: getComputedStyle(g.querySelector('.dh-pedal-label')).color }; })(),\n            pedalGroups: [...document.querySelectorAll('.dh-pedal-group')]\n              .filter(g => getComputedStyle(g).display !== 'none')\n              .map(g => { const b = g.getBoundingClientRect();\n                return {x:b.x, right:b.right, y:b.y, bottom:b.bottom,\n                  text:g.textContent.trim()}; }),\n            diag: (() => { const e = document.getElementById('dh-diag');\n              if (!e) return null; const cs = getComputedStyle(e);\n              return {cls:e.className, font:parseFloat(cs.fontSize),\n                parent:e.parentElement ? e.parentElement.className : '',\n                text:e.textContent.trim(),\n                truncated: e.scrollWidth > e.clientWidth + 1}; })(),\n            fresh: (() => { const e = document.getElementById('dh-fresh');\n              if (!e) return null; const b = e.getBoundingClientRect();\n              return {text:e.textContent.trim(), w:b.width, h:b.height,\n                truncated: e.scrollWidth > e.clientWidth + 1}; })(),\n            secGaps: [...document.querySelectorAll('.hmi-sec')].map(sec => {\n              const kids = [...sec.children].filter(k => {\n                const b = k.getBoundingClientRect();\n                return getComputedStyle(k).display !== 'none' && b.height > 0; });\n              let maxGap = 0;\n              for (let i = 1; i < kids.length; i++) {\n                const gap = kids[i].getBoundingClientRect().top\n                  - kids[i-1].getBoundingClientRect().bottom;\n                if (gap > maxGap) maxGap = gap;\n              }\n              return Math.round(maxGap); }),\n            occCanvasH: Math.round((document.getElementById('hmi-occ-canvas')\n              || {getBoundingClientRect:()=>({height:0})})\n              .getBoundingClientRect().height),\n            trajCanvasH: Math.round((document.getElementById('hmi-traj-canvas')\n              || {getBoundingClientRect:()=>({height:0})})\n              .getBoundingClientRect().height),\n            trunc: (() => { const one = (id) => { const e = document.getElementById(id); return e ? {text: e.textContent.trim(), sw: e.scrollWidth, cw: e.clientWidth, truncated: e.scrollWidth > e.clientWidth + 1} : null; }; const sepLine = (() => { const e = document.getElementById('dh-target'); if (!e || !e.firstChild) return null; const t = e.firstChild.textContent; const si = t.indexOf('·'); if (si < 0) return null; const r1 = document.createRange(); r1.setStart(e.firstChild, si); r1.setEnd(e.firstChild, si + 1); const r2 = document.createRange(); r2.setStart(e.firstChild, si + 1); r2.setEnd(e.firstChild, Math.min(t.length, si + 4)); const a = r1.getBoundingClientRect(), b = r2.getBoundingClientRect(); return {sepTop: Math.round(a.top), nextTop: Math.round(b.top), sameLine: Math.abs(a.top - b.top) <= 1}; })(); return {key: one('hmi-key-surfaces'), summary: one('hmi-alert-summary'), target: one('dh-target'), targetSep: sepLine, chips: [...document.querySelectorAll('.hmi-alert-chip')].map(e => ({text: e.textContent.trim(), sw: e.scrollWidth, cw: e.clientWidth, truncated: e.scrollWidth > e.clientWidth + 1}))}; })(),\n          };\n        }"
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
    out["r6states"] = pg.evaluate("""async () => {
      const panel = await import('/tools/flowboard/js/vis/hud/HmiPanel.js');
      const model = await import('/tools/flowboard/js/vis/hud/HmiModel.js');
      const body = document.getElementById('hmi-body');
      const card = document.getElementById('hmi-card');
      const demoTopo = { metrics: {
        scene: { ego: {x:0,y:0,heading:0,speed:5,mu_scale:1},
          entities: [{type:'ego',x:0,y:0,heading:0}] },
        behavior: {state:'CRUISE', lane_count:4, committed_lane:1},
        control_debug: {mode:'TRACK', speed:5},
        planning_debug: {driver_mode:'ACC'},
      }};
      panel.updateHmiPanel(body, model.buildHmiState(demoTopo, 'demo'));
      panel.applyFreshnessRoot(card, 'demo');
      const drv = document.getElementById('hmi-drv');
      const demoDrv = drv ? getComputedStyle(drv).display : null;
      const demoSecs = [...document.querySelectorAll('.hmi-sec')]
        .map(e => Math.round(e.getBoundingClientRect().height));
      panel.updateHmiPanel(body, model.buildHmiState({metrics:{}}, 'unknown'));
      panel.applyFreshnessRoot(card, 'unknown');
      const dot = card.querySelector('.card-header h2 .dot');
      const title = document.querySelector('.hmi-sec-title');
      const unkSecs = [...document.querySelectorAll('.hmi-sec')]
        .map(e => Math.round(e.getBoundingClientRect().height));
      const dotBg = dot ? getComputedStyle(dot).backgroundColor : null;
      const titleBar = title
        ? (getComputedStyle(title, '::before').backgroundColor + '|'
          + getComputedStyle(title, '::before').backgroundImage) : null;
      // 栅格标注不裁切：画布宽 >= 标注文本宽
      const cells = btoa(String.fromCharCode(
        ...Array.from({length: 108*37}, () => 1)));
      const occTopo = { metrics: { occupancy: {
        grid_w:108, grid_h:37, cell_size_m:0.25, frame:'body',origin_x:0,origin_y:0,
        cells_b64:cells, occupied_cells:0, free_cells:108*37 } } };
      panel.updateHmiPanel(body, model.buildHmiState(occTopo, 'live'));
      const canvas = document.getElementById('hmi-occ-canvas');
      let labelW = 0;
      if (canvas) {
        const ctx = canvas.getContext('2d');
        ctx.font = '11px system-ui, sans-serif';
        labelW = ctx.measureText('9.3\u00d727.0m\u00b70.25m/\u683c').width;
      }
      return { demoDrv, demoSecs, unkSecs,
        dotBg, titleBar,
        occCanvasW: canvas ? canvas.width : 0, labelW: Math.ceil(labelW),
        freshText: (document.getElementById('hmi-fresh')||{}).textContent };
    }""")
    out["r10"] = pg.evaluate("""() => {
      const judgeCase = (css) => {
        const el = document.createElement('div');
        el.textContent = '252';
        el.style.cssText = 'position:absolute;left:0;top:0;width:120px;'
          + 'height:40px;' + css;
        document.body.appendChild(el);
        const cs = getComputedStyle(el);
        const r = window.__maskJudge(cs);
        const detail = r.detail + ' img=' + cs.maskImage
          + ' mode=' + cs.maskMode
          + ' srcType=' + cs.webkitMaskSourceType;
        el.remove();
        return { hide: r.hide, alpha: r.alpha, detail };
      };
      const maskCases = {
        lumBlack: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-mode:luminance'),
        srcTypeMatchSource: judgeCase('-webkit-mask-image:'
          + 'linear-gradient(#000,#000);'
          + '-webkit-mask-source-type:luminance'),
        smallOffset: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-position:10px 0;mask-repeat:no-repeat;'
          + 'mask-size:100% 100%'),
        shorthandOffset: judgeCase('mask:linear-gradient(#000,#000) '
          + '10px 0/100% 100% no-repeat'),
        repeatXYOffset: judgeCase('mask-image:'
          + 'linear-gradient(#000,#000);mask-position:0 10px;'
          + 'mask-repeat:repeat-x;mask-size:auto 100%'),
        insetOffset: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-position:right 10px bottom 5px;'
          + 'mask-repeat:no-repeat;mask-size:100% 100%'),
        lumWhite: judgeCase('mask-image:linear-gradient(#fff,#fff);'
          + 'mask-mode:luminance'),
        alphaBlack: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-mode:alpha'),
        pctOffset: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-position:10% 20%;mask-repeat:no-repeat;'
          + 'mask-size:100% 100%'),
        tileOffset: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-position:10px 10px;mask-repeat:repeat;'
          + 'mask-size:100% 100%'),
        centerCover: judgeCase('mask:linear-gradient(#000,#000) '
          + 'center/cover no-repeat'),
        /* R11 space 轴向 + border 家族渲染反例/良性 */
        spaceOffset: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-position:10px 0;mask-repeat:space;'
          + 'mask-size:100% 100%'),
        spaceGap: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-repeat:space;mask-size:40% 100%'),
        spaceNoRepYoff: judgeCase('mask-image:'
          + 'linear-gradient(#000,#000);mask-position:0 10px;'
          + 'mask-repeat:space no-repeat;mask-size:100% 100%'),
        noRepSpaceXoff: judgeCase('mask-image:'
          + 'linear-gradient(#000,#000);mask-position:10px 0;'
          + 'mask-repeat:no-repeat space;mask-size:100% 100%'),
        wkBoxTrans: judgeCase('-webkit-mask-box-image:'
          + 'linear-gradient(transparent,transparent) 10 fill'),
        wkBoxSrcTrans: judgeCase('-webkit-mask-box-image-source:'
          + 'linear-gradient(transparent,transparent);'
          + '-webkit-mask-box-image-slice:10 fill'),
        spaceZero: judgeCase('mask-image:linear-gradient(#000,#000);'
          + 'mask-position:0 0;mask-repeat:space;'
          + 'mask-size:100% 100%'),
        roundOffset: judgeCase('mask-image:'
          + 'linear-gradient(#000,#000);mask-position:10px 5px;'
          + 'mask-repeat:round;mask-size:40% 40%'),
        repeatNoRepXoff: judgeCase('mask-image:'
          + 'linear-gradient(#000,#000);mask-position:10px 0;'
          + 'mask-repeat:repeat no-repeat;mask-size:100% 100%'),
        wkBoxOpaqueFill: judgeCase('-webkit-mask-box-image:'
          + 'linear-gradient(#000,#000) 10 fill'),
        wkBoxNone: judgeCase('-webkit-mask-box-image:none'),
        borderNone: judgeCase('mask-border:none'),
      };
      /* R10 折叠改数据展开相等：折叠期间 HMI 不渲染（旧帧），
       * 以篡改 HMI 读数模拟数据已变化，展开同步读数——强制
       * updateHudHmi(true) 必须在同一同步栈内把 HMI 刷回与
       * HUD 同一 snapshot 相等，不等下一帧/限流门。 */
      const card = document.getElementById('hmi-card');
      const hudKmh = () => document.getElementById('dh-kmh')
        .textContent.trim();
      const hmiKmh = () => document.getElementById('hmi-speed-kmh')
        .textContent.trim();
      /* INJECT 手写 HUD 文本绕过 _ldSet 的 _prevText 去重缓存，
       * 先把缓存与 DOM 对齐，模拟 HUD 经正规路径显示该值的
       * 真实状态，否则强制重刷同值会被去重跳过留假读数。 */
      const kmhEl = document.getElementById('dh-kmh');
      kmhEl._prevText = kmhEl.textContent.trim();
      if (card.classList.contains('collapsed')) {
        window.flowboard.toggleHmi();
      }
      window.flowboard.toggleHmi();
      const collapsed1 = card.classList.contains('collapsed');
      document.getElementById('hmi-speed-kmh').textContent = '999';
      window.flowboard.toggleHmi();
      const expand1 = { collapsed: card.classList.contains('collapsed'),
        hud: hudKmh(), hmi: hmiKmh() };
      const hdr = card.querySelector('.card-header');
      window.flowboard.toggleCard(hdr);
      const collapsed2 = card.classList.contains('collapsed');
      document.getElementById('hmi-speed-kmh').textContent = '888';
      window.flowboard.toggleCard(hdr);
      const expand2 = { collapsed: card.classList.contains('collapsed'),
        hud: hudKmh(), hmi: hmiKmh() };
      return { maskCases, collapsed1, expand1, collapsed2, expand2 };
    }""")
    b.close()
srv.shutdown()
print(json.dumps(out))
`;

const res = spawnSync('python3', ['-c', PY, repo],
  { encoding: 'utf8', timeout: 240000 });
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
    /* R6 渲染可读下限：opacity 链/字号/rect 近零同罪 */
    ok(`${w} R6 #${id} readable floors opacity/font/rect`,
      !!c && c.chainOpacity >= 0.35 && c.fontPx >= 8
      && c.w >= 8 && c.h >= 8);
    /* R8/R9 渲染 computed mask 链：alpha 下限 + position/size/
     * repeat/composite 祖先链不藏匿 */
    ok(`${w} R9 #${id} rendered mask chain alpha>=0.35 no pos/size/repeat/composite hide `
      + `(mask=${c && c.maskAlpha} hide=${c && c.maskHide} ${c && c.maskDetail})`,
      !!c && c.maskAlpha >= 0.35 && !c.maskHide);
    /* R7 渲染 color/text-fill alpha 下限 0.35 */
    ok(`${w} R7 #${id} rendered color/fill alpha >= 0.35 `
      + `(color=${c && c.colorAlpha} fill=${c && c.fillAlpha})`,
      !!c && c.colorAlpha >= 0.35 && c.fillAlpha >= 0.35);
    if (c && !(c.x >= -1 && c.right <= w + 1 && c.y >= -1 && c.bottom <= m.innerH + 1)) {
      console.log(`  #${id} rect x=${Math.round(c.x)} y=${Math.round(c.y)} `
        + `right=${Math.round(c.right)} bottom=${Math.round(c.bottom)} vh=${m.innerH}`);
    }
  }
  /* R9 HMI 四格横幅渲染链检：关键读数/横幅/四格逐个祖先链
   * 可见 + mask 全家不藏匿（九宽；HMI 在折叠区下方不要求
   * rect 进视口，只要求盒非零与链可见）。 */
  for (const id of [...HMI_CRITICAL,
      'hmi-sec-0', 'hmi-sec-1', 'hmi-sec-2', 'hmi-sec-3']) {
    const c = m.crit[id];
    ok(`${w} R9 HMI #${id} ancestor chain visible + mask no-hide `
      + `(mask=${c && c.maskAlpha} hide=${c && c.maskHide} ${c && c.maskDetail})`,
      !!c && c.display !== 'none' && c.visibility !== 'hidden'
      && c.w > 0 && c.h > 0 && c.chainOk && c.chainOpacity >= 0.35
      && !!c.text && c.maskAlpha >= 0.35 && !c.maskHide
      && c.colorAlpha >= 0.35 && c.fillAlpha >= 0.35);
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
  /* R18 E1 dh-target 纳入截断探针：1920/900 双宽目标行
   * 指令值全显不 ellipsis（最坏样本 目标 252 km/h · 指令 252） */
  if (w === 1920 || w === 900) {
    const tg = (m.trunc || {}).target;
    ok(`${w} R19 dh-target separator not hanging at line end`,
      m.trunc.targetSep && m.trunc.targetSep.sameLine);
    ok(`${w} R18 dh-target command value fully shown `
      + JSON.stringify(tg),
      !!tg && !tg.truncated && tg.text.includes('指令 252'));
  }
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
  /* R15 E1 1920 四列截断断言：关键面/汇总/横幅 chip
   * scrollWidth>clientWidth 即 FAIL（最坏样本长后缀） */
  const tr = m.trunc || {};
  ok('1920 R15 key-surfaces not truncated '
    + JSON.stringify(tr.key),
    !!tr.key && !tr.key.truncated
    && tr.key.text.includes('齐备'));
  ok('1920 R15 alert-summary not truncated '
    + JSON.stringify(tr.summary),
    !!tr.summary && !tr.summary.truncated
    && tr.summary.text.includes('共'));
  ok('1920 R15 banner chips not truncated '
    + JSON.stringify((tr.chips || []).filter((c) => c.truncated)),
    Array.isArray(tr.chips) && tr.chips.length > 0
    && tr.chips.every((c) => !c.truncated));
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
{
  const r6 = data.r6states || {};
  ok('R6 demo HMI drv chip hidden (probe assertion in gate)',
    r6.demoDrv === 'none');
  ok(`R6 unknown title dot gray dot=${r6.dotBg} bar=${r6.titleBar}`,
    r6.dotBg === 'rgb(139, 148, 158)'
    && String(r6.titleBar || '').includes('rgb(139, 148, 158)'));
  const spread = (a) => (a && a.length === 4)
    ? Math.max(...a) - Math.min(...a) : 999;
  ok(`R6 unknown/demo sections equal height no black-hole demo=${(r6.demoSecs||[]).join('/')} unk=${(r6.unkSecs||[]).join('/')}`,
    spread(r6.demoSecs) <= 2 && spread(r6.unkSecs) <= 2);
  ok(`R6 occ label not clipped canvasW=${r6.occCanvasW} labelW=${r6.labelW}`,
    r6.occCanvasW >= r6.labelW + 8);
}
{
  const r10 = data.r10 || {};
  const mc = r10.maskCases || {};
  for (const k of ['lumBlack', 'smallOffset',
      'shorthandOffset', 'repeatXYOffset', 'insetOffset']) {
    ok('R10 rendered mask judge catches ' + k
      + ' (' + (mc[k] && mc[k].detail) + ')',
      !!mc[k] && mc[k].hide === true);
  }
  /* -webkit-mask-source-type:luminance 在 Blink 映射为
   * mask-mode:match-source，梯度按 alpha 判读不藏匿（实测
   * computed mode=match-source）；静态扫描仍保守挡该写法
   * （跨引擎语义不一），渲染判读以 computed 真值为准。 */
  ok('R10 rendered -webkit-mask-source-type maps to match-source '
    + 'in Blink, gradient judged by alpha ('
    + (mc.srcTypeMatchSource && mc.srcTypeMatchSource.detail) + ')',
    !!mc.srcTypeMatchSource && mc.srcTypeMatchSource.hide === false
    && mc.srcTypeMatchSource.detail.includes('match-source'));
  for (const k of ['spaceOffset', 'spaceGap', 'spaceNoRepYoff',
      'noRepSpaceXoff', 'wkBoxTrans', 'wkBoxSrcTrans']) {
    ok('R11 rendered mask judge catches ' + k
      + ' (' + (mc[k] && mc[k].detail) + ')',
      !!mc[k] && mc[k].hide === true);
  }
  for (const k of ['lumWhite', 'alphaBlack', 'pctOffset',
      'tileOffset', 'centerCover', 'spaceZero', 'roundOffset',
      'repeatNoRepXoff', 'wkBoxOpaqueFill', 'wkBoxNone',
      'borderNone']) {
    ok('R10/R11 rendered mask judge allows benign ' + k
      + ' (' + (mc[k] && mc[k].detail) + ')',
      !!mc[k] && mc[k].hide === false);
  }
  ok('R10 collapse via toggleHmi then expand re-renders equal to HUD '
    + JSON.stringify(r10.expand1),
    r10.collapsed1 === true && !!r10.expand1
    && r10.expand1.collapsed === false
    && r10.expand1.hmi === r10.expand1.hud
    && r10.expand1.hmi !== '999');
  ok('R10 collapse via toggleCard then expand re-renders equal to HUD '
    + JSON.stringify(r10.expand2),
    r10.collapsed2 === true && !!r10.expand2
    && r10.expand2.collapsed === false
    && r10.expand2.hmi === r10.expand2.hud
    && r10.expand2.hmi !== '888');
}
ok('no pageerror during layout render', (data.errors || []).length === 0);
if ((data.errors || []).length) console.log('  pageerrors: ' + data.errors.join(' | '));

done();
