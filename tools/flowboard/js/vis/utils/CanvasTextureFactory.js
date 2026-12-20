/**
 * CanvasTextureFactory.js — 统一 Canvas 纹理工厂
 *
 * 所有视图的 Canvas 纹理创建唯一入口，消除重复代码。
 * 统一字体栈、抗锯齿、padding、颜色规范。
 *
 * 提供三类纹理：
 *   1. makeLabelTexture   — 实体标签（speed + ai_state，圆角背景）
 *   2. makeSignTexture    — 交通指示牌（文字 + 背景色 + 边框）
 *   3. makeStripeTexture  — 条纹纹理（施工围栏、警示带等）
 *
 * 所有纹理自动缓存，相同参数返回同一纹理对象。
 */

// ── 统一字体栈 ──
const FONT_MONO = `'JetBrains Mono', 'Inter', monospace, sans-serif`;
const FONT_SANS = `'Inter', 'Microsoft YaHei', 'PingFang SC', 'Noto Sans SC', sans-serif`;
const FONT_SIGN = `'Microsoft YaHei', 'SimHei', 'Noto Sans SC', 'PingFang SC', sans-serif`;

// ── 缓存 ──
const _cache = new Map();
/* 缓存上界：静态纹理（指示牌/条纹/低变化 label）数量有限，防止意外路径
 * 把缓存撑到无界（label 的 speed 是典型高变 key，已走 noCache）。 */
const _CACHE_MAX = 300;

function _cacheKey(...args) {
  return args.map(a => (typeof a === 'object' ? JSON.stringify(a) : String(a))).join('|');
}

/** 通用 canvas 创建 */
function _createCanvas(w, h) {
  const c = document.createElement('canvas');
  c.width = w;
  c.height = h;
  return c;
}

/** 通用 CanvasTexture 创建 */
function _toTexture(canvas, wrapS = THREE.ClampToEdgeWrapping, wrapT = THREE.ClampToEdgeWrapping) {
  const tex = new THREE.CanvasTexture(canvas);
  tex.wrapS = wrapS;
  tex.wrapT = wrapT;
  return tex;
}

// ═══════════════════════════════════════════════════════════
// 1. 实体标签纹理（LabelView 用）
// ═══════════════════════════════════════════════════════════

/**
 * 创建实体标签纹理（speed + ai_state，圆角半透明背景）
 * @param {number|null} speed  速度 (m/s)，null 显示 '?'
 * @param {string} aiState     AI 状态文本，空字符串不显示
 * @param {object} [opts]      可选配置
 * @param {number} [opts.width=256]   画布宽度
 * @param {number} [opts.height=64]   画布高度
 * @param {number} [opts.fontSize=28] 主文字大小
 * @returns {THREE.CanvasTexture}
 */
export function makeLabelTexture(speed, aiState, opts = {}) {
  const { width = 256, height = 64, fontSize = 28, noCache = false, primaryText = null, layout = 'inline' } = opts;
  // 车速每帧在变（20.01→20.02…），若按 speed 进缓存则每帧新增一个 key →
  // 缓存无界膨胀（浏览器 5GB 泄漏，2026-08-04 实测）。LabelView 换纹理时
  // 会 dispose 旧纹理，所以 ephemeral label 直接 noCache，不进缓存。
  if (!noCache) {
    const key = _cacheKey('label', speed, aiState, width, height, fontSize, primaryText || '', layout);
    if (_cache.has(key)) return _cache.get(key);
    const tex = _buildLabelTexture(speed, aiState, width, height, fontSize, primaryText, layout);
    // 缓存有界保护：只缓存静态 label（speed 不变才复用）；超限丢最旧。
    if (_cache.size >= _CACHE_MAX) {
      const oldest = _cache.keys().next().value;
      _cache.delete(oldest);
    }
    _cache.set(key, tex);
    return tex;
  }
  return _buildLabelTexture(speed, aiState, width, height, fontSize, primaryText, layout);
}

/** 实际构建 label 纹理（供 noCache 路径与缓存路径共用） */
function _buildLabelTexture(speed, aiState, width, height, fontSize, primaryText = null, layout = 'inline') {
  const c = _createCanvas(width, height);
  const ctx = c.getContext('2d');

  // 主文本：primaryText 替代速度（ego 标签速度单口径归 HUD，
  // 不显示数值也不显示 '? m/s' 假缺失）；否则速度文本。
  const speedText = primaryText
    ? String(primaryText)
    : (speed != null ? speed.toFixed(1) : '—') + ' m/s';
  // 两行板（R7 全量档）：速度上行、次级下行各自居中。旧单行
  // 把速度+长次级挤在一行缩字，1920 下次级只有 ~8px 糊团；
  // 两行后次级字号独立守恒（板宽随次级长度在 LabelView 侧
  // 撑开），长状态名不再把速度一起压小。
  if (layout === 'stacked' && aiState) {
    const stateTextS = String(aiState);
    let speedFont = fontSize;
    let stateFont = Math.round(fontSize * 0.78);
    ctx.font = `bold ${speedFont}px ${FONT_MONO}`;
    const swS = ctx.measureText(speedText).width;
    ctx.font = `600 ${stateFont}px ${FONT_SANS}`;
    const twS = ctx.measureText(stateTextS).width;
    const maxWS = width - 36;
    if (swS > maxWS) speedFont = Math.max(24, Math.floor(speedFont * maxWS / swS));
    if (twS > maxWS) stateFont = Math.max(22, Math.floor(stateFont * maxWS / twS));
    ctx.font = `bold ${speedFont}px ${FONT_MONO}`;
    const bgWS = Math.min(width - 8,
      Math.max(ctx.measureText(speedText).width,
        (() => { ctx.font = `600 ${stateFont}px ${FONT_SANS}`;
          return ctx.measureText(stateTextS).width; })()) + 36);
    const bgHS = height - 14;
    ctx.beginPath();
    ctx.roundRect((width - bgWS) / 2, (height - bgHS) / 2, bgWS, bgHS, 12);
    ctx.fillStyle = 'rgba(10, 16, 24, 0.52)';
    ctx.fill();
    ctx.strokeStyle = 'rgba(255, 255, 255, 0.22)';
    ctx.lineWidth = 1.5;
    ctx.stroke();
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';
    ctx.font = `bold ${speedFont}px ${FONT_MONO}`;
    ctx.lineWidth = 4;
    ctx.strokeStyle = 'rgba(0, 0, 0, 0.75)';
    ctx.strokeText(speedText, width / 2, height * 0.30);
    ctx.fillStyle = '#ffffff';
    ctx.fillText(speedText, width / 2, height * 0.30);
    ctx.font = `600 ${stateFont}px ${FONT_SANS}`;
    ctx.lineWidth = 3.5;
    ctx.strokeText(stateTextS, width / 2, height * 0.72);
    ctx.fillStyle = '#e8f0f8';
    ctx.fillText(stateTextS, width / 2, height * 0.72);
    ctx.textAlign = 'left';
    return _toTexture(c);
  }
  // 次级全文不截断（R5）：总宽超画布时等比缩字号适配，
  // 不吃字、不溢出画布被裁。缩到下限仍超宽则以最小字号
  // 居中（调用方次级已有 48 字安全上限）。
  let fitFont = fontSize;
  const measure = (fs) => {
    ctx.font = `bold ${fs}px ${FONT_MONO}`;
    const sw = ctx.measureText(speedText).width;
    let tw = 0;
    if (aiState && aiState !== '') {
      ctx.font = `600 ${fs * 0.8}px ${FONT_SANS}`;
      tw = ctx.measureText(aiState).width;
    }
    return { sw, tw, total: sw + (tw ? 12 : 0) + tw };
  };
  let m = measure(fitFont);
  const maxW = width - 28;
  if (m.total > maxW && m.total > 0) {
    fitFont = Math.max(18, Math.floor(fontSize * maxW / m.total));
    m = measure(fitFont);
  }
  fontSize = fitFont;
  ctx.font = `bold ${fontSize}px ${FONT_MONO}`;
  const speedW = m.sw;

  // ai_state 文本
  let stateText = '';
  let stateW = 0;
  if (aiState && aiState !== '') {
    stateText = aiState;
    ctx.font = `600 ${fontSize * 0.8}px ${FONT_SANS}`;
    stateW = m.tw;
  }

  // 布局计算
  const gap = stateText ? 12 : 0;
  const totalW = speedW + gap + stateW;
  const startX = (width - totalW) / 2;
  const padX = 14, padY = 8;
  const bgX = startX - padX;
  const bgW = totalW + padX * 2;
  const bgY = (height - fontSize) / 2 - padY;
  const bgH = fontSize + padY * 2;

  // 背景圆角矩形（2026-08 淡化：0.65 太黑，观感像"一块黑的长方形"；
  // 0.4 半透明 + 细边框，文字为主背景为辅）
  ctx.beginPath();
  ctx.roundRect(bgX, bgY, bgW, bgH, 8);
  ctx.fillStyle = 'rgba(10, 16, 24, 0.40)';
  ctx.fill();
  ctx.strokeStyle = 'rgba(255, 255, 255, 0.18)';
  ctx.lineWidth = 1;
  ctx.stroke();

  // 速度文字（加细描边，浅背景上仍可读）
  ctx.font = `bold ${fontSize}px ${FONT_MONO}`;
  ctx.textBaseline = 'middle';
  ctx.lineWidth = 3;
  ctx.strokeStyle = 'rgba(0, 0, 0, 0.7)';
  ctx.strokeText(speedText, startX, height / 2);
  ctx.fillStyle = '#ffffff';
  ctx.fillText(speedText, startX, height / 2);

  // ai_state 文字
  if (stateText) {
    ctx.font = `600 ${fontSize * 0.8}px ${FONT_SANS}`;
    ctx.lineWidth = 2.5;
    ctx.strokeStyle = 'rgba(0, 0, 0, 0.7)';
    ctx.strokeText(stateText, startX + speedW + gap, height / 2);
    ctx.fillStyle = '#e8f0f8';
    ctx.fillText(stateText, startX + speedW + gap, height / 2);
  }

  return _toTexture(c);
}

// ═══════════════════════════════════════════════════════════
// 2. 交通指示牌纹理（ConstructionView / ETCGateView 用）
// ═══════════════════════════════════════════════════════════

/**
 * 创建交通指示牌纹理（文字 + 背景色 + 边框）
 * @param {string} text     指示牌文字
 * @param {string} bg       背景色（CSS 颜色值）
 * @param {string} fg       文字颜色（CSS 颜色值）
 * @param {string} border   边框颜色（CSS 颜色值）
 * @param {object} [opts]   可选配置
 * @param {number} [opts.width=256]   画布宽度
 * @param {number} [opts.height=192]  画布高度
 * @param {number} [opts.fontSize=54] 文字大小
 * @param {number} [opts.borderWidth=5] 边框宽度
 * @returns {THREE.CanvasTexture}
 */
/**
 * R6 牌面文字适配：按 measureText 实测宽度把字号缩进面宽（旧版
 * 固定字号直画，'ETC 停车场' 在 512px 面宽上溢出截断）。
 * 支持 \n 多行：行高 1.18em，整块须装进面高。
 * measure(line, fontSize) -> px 宽（注入便于单测）。
 * @returns {{fontSize:number, lines:string[], lineHeight:number}}
 */
export function signTextLayout(text, width, height, fontSize, measure, padX = 14, padY = 10) {
  /* R7 保证闭环：旧版 fs 下限 8 停缩、超宽仍返回溢出布局；
   * 非有限 width/height/fontSize/measure 产出 NaN 字号；
   * 长文本无换行/截断。现：非有限入参拒绝并回退安全缺省；
   * fs 可继续缩至 6；仍超宽按字换行；行数超高截断加省略号；
   * 返回恒有限且每行实测宽 <= 面宽-边距、整块高 <= 面高-边距
   * （measure 本身返回非有限时按 0.6em/字估宽回退）。 */
  const finitePos = (v, dflt) => (typeof v === 'number' && Number.isFinite(v) && v > 0 ? v : dflt);
  const W = finitePos(width, 256);
  const H = finitePos(height, 192);
  const FS0 = finitePos(fontSize, 54);
  const pX = Math.min(W / 4, Math.max(0, finitePos(padX, 14)));
  const pY = Math.min(H / 4, Math.max(0, finitePos(padY, 10)));
  const maxW = Math.max(8, W - pX * 2);
  const maxH = Math.max(8, H - pY * 2);
  const rawLines = String(text == null ? '' : text).split('\n');
  const safeMeasure = (line, fs) => {
    let w = NaN;
    try { w = typeof measure === 'function' ? measure(line, fs) : NaN; } catch (_e) { w = NaN; }
    if (typeof w !== 'number' || !Number.isFinite(w) || w < 0) {
      w = [...line].length * fs * 0.6; // 非有限测量回退估宽，不产 NaN
    }
    return w;
  };
  const MIN_FS = 6;
  const wrapAt = (fs) => {
    const out = [];
    for (const raw of rawLines) {
      if (safeMeasure(raw, fs) <= maxW) { out.push(raw); continue; }
      let cur = '';
      for (const ch of raw) {
        if (cur && safeMeasure(cur + ch, fs) > maxW) { out.push(cur); cur = ch; }
        else cur += ch;
      }
      out.push(cur);
    }
    return out;
  };
  // 先缩字号（不换行优先，保持牌面原行结构）；缩到可读下限
  // （原字号 40%）仍超宽则换行，不把长文本缩成 6px 蚂蚁字。
  const wrapFs = Math.max(10, Math.floor(FS0 * 0.4));
  let fs = Math.max(MIN_FS, Math.floor(Math.min(FS0, maxH / (rawLines.length * 1.18))));
  for (let guard = 0; guard < 80 && fs > wrapFs; guard++) {
    const widest = Math.max(...rawLines.map((l) => safeMeasure(l, fs)));
    if (widest <= maxW) break;
    const next = Math.max(wrapFs, Math.floor(fs * (maxW / widest)));
    fs = next < fs ? next : fs - 1;
  }
  let lines = rawLines;
  if (Math.max(...lines.map((l) => safeMeasure(l, fs))) > maxW) {
    lines = wrapAt(fs); // 缩到底仍超宽 → 按字换行
  }
  // 行数超高：继续缩字号装行数，缩到底仍超 → 截断 + 省略号
  while (lines.length * fs * 1.18 > maxH && fs > MIN_FS) {
    fs = Math.max(MIN_FS, Math.floor(maxH / (lines.length * 1.18)));
    lines = wrapAt(fs);
    if (lines.length * fs * 1.18 <= maxH) break;
    if (fs <= MIN_FS) break;
  }
  const maxLines = Math.max(1, Math.floor(maxH / (fs * 1.18)));
  if (lines.length > maxLines) {
    lines = lines.slice(0, maxLines);
    let last = lines[lines.length - 1] || '';
    while (last && safeMeasure(last + '…', fs) > maxW) last = [...last].slice(0, -1).join('');
    lines[lines.length - 1] = last + '…';
  }
  // 单字仍超宽的极端窄面：截断该行至可装（保证闭环断言恒成立）
  lines = lines.map((l) => {
    let s = l;
    while (s && safeMeasure(s, fs) > maxW) s = [...s].slice(0, -1).join('');
    return s;
  });
  return { fontSize: fs, lines, lineHeight: fs * 1.18 };
}

export function makeSignTexture(text, bg, fg, border, opts = {}) {
  const { width = 256, height = 192, fontSize = 54, borderWidth = 5 } = opts;
  const key = _cacheKey('sign', text, bg, fg, border, width, height, fontSize, borderWidth);
  if (_cache.has(key)) return _cache.get(key);

  const c = _createCanvas(width, height);
  const ctx = c.getContext('2d');

  // 背景
  ctx.fillStyle = bg;
  ctx.fillRect(0, 0, width, height);

  // 边框
  ctx.strokeStyle = border;
  ctx.lineWidth = borderWidth;
  ctx.strokeRect(borderWidth / 2, borderWidth / 2, width - borderWidth, height - borderWidth);

  // 文字：measureText 适配装进面宽/面高，多行逐行居中
  ctx.fillStyle = fg;
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  const layout = signTextLayout(text, width, height, fontSize, (line, fs) => {
    ctx.font = `bold ${fs}px ${FONT_SIGN}`;
    return ctx.measureText(line).width;
  }, Math.max(12, borderWidth + 10), Math.max(14, borderWidth + 10)); // R7 首行边距
  ctx.font = `bold ${layout.fontSize}px ${FONT_SIGN}`;
  const blockH = layout.lineHeight * layout.lines.length;
  layout.lines.forEach((line, i) => {
    ctx.fillText(line, width / 2,
      height / 2 - blockH / 2 + layout.lineHeight * (i + 0.5));
  });

  const tex = _toTexture(c);
  _cache.set(key, tex);
  return tex;
}

// ═══════════════════════════════════════════════════════════
// 3. 条纹纹理（ConstructionView 施工围栏用）
// ═══════════════════════════════════════════════════════════

/**
 * 创建条纹纹理（横向交替色带 + 反光渐变）
 * @param {string} color1   颜色1（奇数条）
 * @param {string} color2   颜色2（偶数条）
 * @param {object} [opts]   可选配置
 * @param {number} [opts.width=64]    画布宽度
 * @param {number} [opts.height=256]  画布高度
 * @param {number} [opts.stripeCount=8] 条纹数量
 * @param {boolean} [opts.reflective=true] 是否加反光渐变
 * @returns {THREE.CanvasTexture}
 */
export function makeStripeTexture(color1, color2, opts = {}) {
  const { width = 64, height = 256, stripeCount = 8, reflective = true } = opts;
  const key = _cacheKey('stripe', color1, color2, width, height, stripeCount, reflective);
  if (_cache.has(key)) return _cache.get(key);

  const c = _createCanvas(width, height);
  const ctx = c.getContext('2d');
  const stripeH = height / stripeCount;

  for (let i = 0; i < stripeCount; i++) {
    ctx.fillStyle = i % 2 === 0 ? color1 : color2;
    ctx.fillRect(0, i * stripeH, width, stripeH);
  }

  // 反光渐变覆盖
  if (reflective) {
    const g = ctx.createLinearGradient(0, 0, width, 0);
    g.addColorStop(0, 'rgba(255,255,255,0.15)');
    g.addColorStop(0.5, 'rgba(255,255,255,0.0)');
    g.addColorStop(1, 'rgba(255,255,255,0.25)');
    ctx.fillStyle = g;
    ctx.fillRect(0, 0, width, height);
  }

  const tex = _toTexture(c, THREE.RepeatWrapping, THREE.RepeatWrapping);
  _cache.set(key, tex);
  return tex;
}

// ═══════════════════════════════════════════════════════════
// 4. GB 14886-2016 交通信号灯光学透镜与倒计时纹理
// ═══════════════════════════════════════════════════════════

export const SIGNAL_LENS_PALETTE = { // R12 导出供单测锁像素口径（圆盘/箭头同源同色）
  // dim 为未亮灯盘：R5 降饱和向灰收（旧值纯色暗红/暗黄/暗绿，
  // 日光下未亮灯也读作亮着的彩色盘，干扰相位判读）
  // R7 压白芯：core 本色加深饱和（旧 #2eff8a 等近白亮色与
  // emissive 叠加冲成白盘），亮灯靠饱和度而非亮度白芯判读。
  red:    { core: '#d81f1f', glow: '#a81212', dim: '#1a1414' }, // R12 dim 贴近面罩底 #11161f，未亮箭头不可辨
  yellow: { core: '#e09500', glow: '#b97a00', dim: '#1a1711' },
  green:  { core: '#057a14', glow: '#045c10', dim: '#121a15' }, // R12 源 B/G=0.16、G=122（源色不变，渲染明度由下方 emissive 乘子兑现，见 R13）
};

/* R13 亮灯 emissive 中性乘子（单一事实源，圆盘/箭头/三色同口径）。
 * 真源：旧链 emissive=灯色 token（linear G≈0.196）×0.10 再乘
 * emissiveMap 同色 texel（G≈0.478）×intensity 2.0，emissive
 * 线性贡献仅 ≈0.019，亮灯明度实际靠 diffuse（白×map）日光撑；
 * 灯面不受光时（r12 图）盘心 G≈19 近黑不可读，受光时（r11 图）
 * 天光又把 B/G 抬到 0.63。修法：emissive 改中性灰乘子、色相
 * 全由 emissiveMap 调色板承载（不再同色双乘），亮灯 diffuse
 * 压至近黑（SCENE.tlLitDiffuse）使渲染明度只由 emissive 决定、
 * 不随日光漂移。乘子按 r13 tl-front 实拍像素标定：盘心
 * G 90–130 且 B/G≤0.45（采样见 evidence R13）。 */
export const SIGNAL_LENS_EMISSIVE_SCALE = 0.16;

function _putCachedTex(key, tex) {
  if (_cache.size >= _CACHE_MAX) {
    const oldest = _cache.keys().next().value;
    _cache.delete(oldest);
  }
  _cache.set(key, tex);
  return tex;
}

/**
 * 创建 GB 14886-2016 信号灯透镜纹理（光学半径 0.145m，见 TrafficLightView OPTICAL_R）（满盘圆灯 / 左转箭头 / 直行箭头）。
 * 配合 MeshStandardMaterial 的 map + emissiveMap：亮灯时仅图形区域高亮度发光，
 * 熄灯时呈深邃暗色光学孔径，清晰区分黑底面罩与箭头轮廓。
 * @param {'circle'|'left'|'straight'} kind
 * @param {'red'|'yellow'|'green'} colorKey
 * @param {boolean} [active=true]  true=高对比亮态轮廓，false=暗态微弱余晖底纹
 */
export function makeSignalLensTexture(kind, colorKey, active = true) {
  if (typeof document === 'undefined') return null;
  const key = _cacheKey('sigLens', kind, colorKey, active ? 1 : 0);
  if (_cache.has(key)) return _cache.get(key);

  const size = 128;
  const c = _createCanvas(size, size);
  const ctx = c.getContext('2d');
  const pal = SIGNAL_LENS_PALETTE[colorKey] || SIGNAL_LENS_PALETTE.red;

  ctx.fillStyle = '#080b10';
  ctx.fillRect(0, 0, size, size);

  // 圆形光学面罩底孔
  ctx.beginPath();
  ctx.arc(64, 64, 56, 0, Math.PI * 2);
  ctx.fillStyle = '#11161f';
  ctx.fill();
  ctx.lineWidth = 3;
  ctx.strokeStyle = '#1f2836';
  ctx.stroke();

  const drawShape = () => {
    if (kind === 'left') {
      ctx.beginPath();
      ctx.moveTo(20, 64);
      ctx.lineTo(54, 30);
      ctx.lineTo(66, 42);
      ctx.lineTo(48, 57);
      ctx.lineTo(106, 57);
      ctx.lineTo(106, 71);
      ctx.lineTo(48, 71);
      ctx.lineTo(66, 86);
      ctx.lineTo(54, 98);
      ctx.closePath();
      ctx.fill();
    } else if (kind === 'straight') {
      ctx.beginPath();
      ctx.moveTo(64, 20);
      ctx.lineTo(98, 54);
      ctx.lineTo(86, 66);
      ctx.lineTo(71, 48);
      ctx.lineTo(71, 106);
      ctx.lineTo(57, 106);
      ctx.lineTo(57, 48);
      ctx.lineTo(42, 66);
      ctx.lineTo(30, 54);
      ctx.closePath();
      ctx.fill();
    } else {
      ctx.beginPath();
      ctx.arc(64, 64, 46, 0, Math.PI * 2);
      ctx.fill();
    }
  };

  if (active) {
    // R6 压白芯：中心即本色（旧版白芯+emissive 2.0 读作白盘），
    // 只留一枚小高光点，透镜主体全程本色
    const grad = ctx.createRadialGradient(64, 64, 6, 64, 64, 52);
    grad.addColorStop(0.0, pal.core);
    grad.addColorStop(0.55, pal.core);
    grad.addColorStop(1.0, pal.glow);
    ctx.fillStyle = grad;
    drawShape();
    ctx.beginPath();
    ctx.arc(50, 48, 5, 0, Math.PI * 2);
    ctx.fillStyle = 'rgba(255,255,255,0.08)'; // R8 高光点再收淡
    ctx.fill();

    // 细微 LED 像素点阵纹理（增强近景工程质感）
    ctx.fillStyle = 'rgba(0, 0, 0, 0.10)'; // R5 LED 点阵减淡，不切碎光盘
    for (let y = 16; y < size - 12; y += 8) {
      for (let x = 16; x < size - 12; x += 8) {
        ctx.fillRect(x, y, 2, 2);
      }
    }
  } else {
    ctx.fillStyle = pal.dim;
    drawShape();
  }

  return _putCachedTex(key, _toTexture(c));
}

/**
 * 创建 GA/T 508 信号灯数字倒计时牌纹理（支持单相或 ←左 / ↑直 双排显示）。
 * 仅在整数秒或相位变化时刷新 key，复用有界缓存。
 */
export function makeSignalCountdownTexture(rows, useCache = true) {
  if (typeof document === 'undefined') return null;
  const sig = rows.map(r => `${r.prefix}:${r.sec}:${r.color}`).join(';');
  const key = _cacheKey('sigCd', sig);
  if (useCache && _cache.has(key)) return _cache.get(key);

  const w = 128, h = rows.length > 1 ? 160 : 96;
  const c = _createCanvas(w, h);
  const ctx = c.getContext('2d');

  ctx.fillStyle = '#070a0f';
  ctx.fillRect(0, 0, w, h);
  ctx.strokeStyle = '#d8e0eb';
  ctx.lineWidth = 4;
  ctx.strokeRect(3, 3, w - 6, h - 6);

  const colorCss = (st) => (st === 'green' ? '#36ff94' : st === 'yellow' ? '#ffca3a' : '#ff4747');
  const rowH = h / Math.max(1, rows.length);
  rows.forEach((row, idx) => {
    const cy = rowH * (idx + 0.5);
    const col = colorCss(row.color);
    if (idx > 0) {
      ctx.fillStyle = '#243040';
      ctx.fillRect(10, rowH * idx - 1, w - 20, 2);
    }
    ctx.fillStyle = '#9aa8ba';
    ctx.font = `bold 24px ${FONT_SIGN}`;
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    ctx.fillText(row.prefix || '', 12, cy);

    const secTxt = row.sec >= 0 ? String(row.sec).padStart(2, '0') : '--';
    ctx.fillStyle = col;
    ctx.font = `bold 48px ${FONT_MONO}`;
    ctx.textAlign = 'right';
    ctx.fillText(secTxt, w - 12, cy + 1);
  });

  const tex = _toTexture(c);
  return useCache ? _putCachedTex(key, tex) : tex;
}

// ═══════════════════════════════════════════════════════════
// 5. GB 5768 交通标志与门架横幅程序化纹理
// ═══════════════════════════════════════════════════════════

/** 创建圆形白底红圈限速标志纹理 (e.g. 60 / 80)。 */
export function makeSpeedSignTexture(speedKph = 60) {
  if (typeof document === 'undefined') return null;
  const val = Math.round(Number(speedKph) || 60);
  const key = _cacheKey('speedSign', val);
  if (_cache.has(key)) return _cache.get(key);

  const size = 128;
  const c = _createCanvas(size, size);
  const ctx = c.getContext('2d');
  ctx.fillStyle = '#0d1117';
  ctx.fillRect(0, 0, size, size);

  ctx.beginPath();
  ctx.arc(64, 64, 58, 0, Math.PI * 2);
  ctx.fillStyle = '#f5f7fa';
  ctx.fill();
  ctx.lineWidth = 12;
  ctx.strokeStyle = '#d62828';
  ctx.stroke();

  ctx.fillStyle = '#11161d';
  ctx.font = `bold 52px ${FONT_SIGN}`;
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.fillText(String(val), 64, 66);

  return _putCachedTex(key, _toTexture(c));
}

/** 创建八角形 STOP 停车让行标志纹理。 */
export function makeStopSignTexture(label = 'STOP') {
  if (typeof document === 'undefined') return null;
  const key = _cacheKey('stopSign', label);
  if (_cache.has(key)) return _cache.get(key);

  const size = 128;
  const c = _createCanvas(size, size);
  const ctx = c.getContext('2d');
  ctx.fillStyle = '#d62828';
  ctx.fillRect(0, 0, size, size);
  ctx.strokeStyle = '#f5f7fa';
  ctx.lineWidth = 6;
  ctx.strokeRect(5, 5, size - 10, size - 10);

  ctx.fillStyle = '#ffffff';
  ctx.font = `bold 36px ${FONT_SIGN}`;
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.fillText(String(label || 'STOP'), 64, 66);

  return _putCachedTex(key, _toTexture(c));
}

/** 创建黄底黑框警告标志纹理。 */
export function makeWarningSignTexture(symbol = '!') {
  if (typeof document === 'undefined') return null;
  const key = _cacheKey('warnSign', symbol);
  if (_cache.has(key)) return _cache.get(key);

  const size = 128;
  const c = _createCanvas(size, size);
  const ctx = c.getContext('2d');
  ctx.fillStyle = '#f4b400';
  ctx.fillRect(0, 0, size, size);
  ctx.strokeStyle = '#181c22';
  ctx.lineWidth = 8;
  ctx.strokeRect(6, 6, size - 12, size - 12);

  ctx.fillStyle = '#181c22';
  ctx.font = `bold 58px ${FONT_SIGN}`;
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.fillText(String(symbol || '!'), 64, 68);

  return _putCachedTex(key, _toTexture(c));
}

/** 创建门架/入口地标横幅纹理。 */
export function makeGantryBannerTexture(title = 'FLOWENGINE CITY', subtitle = 'PROCEDURAL WORLD ENGINE', bg = '#154d8a') {
  if (typeof document === 'undefined') return null;
  const key = _cacheKey('gantryBanner', title, subtitle, bg);
  if (_cache.has(key)) return _cache.get(key);

  const w = 512, h = 128;
  const c = _createCanvas(w, h);
  const ctx = c.getContext('2d');
  ctx.fillStyle = bg;
  ctx.fillRect(0, 0, w, h);
  ctx.strokeStyle = '#e8eef5';
  ctx.lineWidth = 6;
  ctx.strokeRect(6, 6, w - 12, h - 12);

  ctx.fillStyle = '#ffffff';
  ctx.font = `bold 40px ${FONT_SANS}`;
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.fillText(String(title), w / 2, subtitle ? 48 : 64);

  if (subtitle) {
    ctx.fillStyle = '#cfe4ff';
    ctx.font = `bold 20px ${FONT_SANS}`;
    ctx.fillText(String(subtitle), w / 2, 92);
  }

  return _putCachedTex(key, _toTexture(c));
}

// ═══════════════════════════════════════════════════════════
// 工具函数
// ═══════════════════════════════════════════════════════════

/** 清空缓存（测试/切场景时调用） */
export function clearTextureCache() {
  for (const [, tex] of _cache) {
    tex.dispose();
  }
  _cache.clear();
}

/** 获取缓存大小（调试用） */
export function getTextureCacheSize() {
  return _cache.size;
}
