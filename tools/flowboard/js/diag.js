// ═════════════════════════════════════════════════════════════════════
// diag.js — F0-C4 诊断条 / Toast / 详情浮层共享层
//
// 单处实现三件事，禁止各文件再造一份：
//  1. escape：后端字符串进 innerHTML 前的统一转义（D10）。能用
//     textContent/DOM 构建的地方优先不用 innerHTML；本模块自己的
//     诊断条/Toast 渲染全程 textContent，注入面为零。
//  2. 诊断中心：前端可感知错误（API 失败、SSE 断连、数据陈旧、
//     操作/导出失败、健康上报失败等）统一进这里——级别
//     info/warn/error/crit、同类合并计数、关闭留痕（dismiss 不等于
//     没发生，历史可展开追溯）、恢复自动 resolve、不刷屏
//     （合并 + 关闭后抑制窗 + Toast 上限 3 条）。
//  3. 详情模型：节点/NPC 详情的纯格式化（真实字段、无数据不编造、
//     陈旧态标注最后已知值与年龄，与 F0-C3 五态口径一致），
//     app.js 只把模型渲染进既有拓扑 inspector，不造第二套浮层。
//
// 纯逻辑（createDiagCenter / escape / 模型）无 DOM 依赖、可单测；
// DOM 渲染在文件后半，document 不存在时自动跳过。
// ═════════════════════════════════════════════════════════════════════

import { formatDataAge } from './freshness.js';

// ── 1. escape 单源 ────────────────────────────────────────────────

/**
 * escapeHtml — 文本节点与双引号/单引号属性上下文共用转义。
 * 覆盖 & < > " ' 五字符；不适用于无引号属性、URL、JS 字符串上下文
 * （那些场景禁止拼字符串，改用 DOM 属性赋值 / encodeURIComponent）。
 */
export function escapeHtml(v) {
  return String(v == null ? '' : v)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

/** 属性上下文别名：语义同 escapeHtml，调用点自明。 */
export const escapeAttr = escapeHtml;

/** class token 白名单：后端字符串进 class 前只留 [a-zA-Z0-9_-]。 */
export function safeClassToken(v, fallback) {
  var s = String(v == null ? '' : v).replace(/[^a-zA-Z0-9_-]/g, '');
  return s || (fallback || 'unknown');
}

/**
 * escapeCsvCell — CSV 单元格：含逗号/引号/换行时引号包裹并双写引号；
 * 以 = + - @ 或制表/回车开头的单元格前置单引号，防表格公式注入
 * （话题名等后端字符串导出后被 Excel 当公式执行）。
 */
export function escapeCsvCell(v) {
  var s = String(v == null ? '' : v);
  if (/^[=+\-@\t\r]/.test(s)) s = "'" + s;
  if (/[",\n\r]/.test(s)) s = '"' + s.replace(/"/g, '""') + '"';
  return s;
}

// ── 2. 级别 / 五态映射 ────────────────────────────────────────────

export const DIAG_LEVELS = ['info', 'warn', 'error', 'crit'];
const LEVEL_RANK = Object.assign(Object.create(null),
  { info: 0, warn: 1, error: 2, crit: 3 });
const LEVEL_LABEL = Object.assign(Object.create(null),
  { info: '信息', warn: '警告', error: '错误', crit: '严重' });

export function normalizeLevel(level) {
  return LEVEL_RANK[level] !== undefined ? level : 'error';
}
export function levelRank(level) { return LEVEL_RANK[normalizeLevel(level)]; }
export function levelLabel(level) { return LEVEL_LABEL[normalizeLevel(level)]; }

/** Toast 存续时长：crit 不自动消失（须手动关闭，诊断条同步留痕）。 */
export function toastDurationMs(level) {
  var l = normalizeLevel(level);
  if (l === 'crit') return Infinity;
  if (l === 'error') return 9000;
  if (l === 'warn') return 6000;
  return 3500;
}

/**
 * freshnessDiag — F0-C3 五态 → 诊断级别/色调，与 pill/徽标/芯片
 * 同口径不串色：stale 琥珀（>30s 升 crit 红）、disconnected 红、
 * demo 紫、unknown 灰；live 返回 null（真活才许绿，由恢复 Toast
 * 单独报，不在诊断条常驻）。
 */
export function freshnessDiag(state, ageSec) {
  var age = formatDataAge(ageSec);
  if (state === 'stale') {
    var crit = typeof ageSec === 'number' && ageSec > 30;
    return {
      level: crit ? 'crit' : 'warn', tone: crit ? 'crit' : 'stale',
      message: '数据陈旧' + (age ? ' ' + age : '') + '，画面为最后已知状态',
    };
  }
  if (state === 'disconnected') {
    return { level: 'crit', tone: 'disconnected',
      message: '连接断开，画面为最后已知状态' };
  }
  if (state === 'demo') {
    return { level: 'info', tone: 'demo', message: '演示数据，非实时链路' };
  }
  if (state === 'unknown') {
    return { level: 'warn', tone: 'unknown',
      message: '数据新鲜度校验中，暂不报实时' };
  }
  return null; // live / 未知状态值：不进诊断条
}

/** 详情浮层顶部新鲜度注记：非 live 一律标注最后已知 + 年龄。 */
export function freshnessNote(state, ageSec) {
  var age = formatDataAge(ageSec);
  if (state === 'live') return null;
  if (state === 'stale') return { tone: 'stale',
    text: '数据陈旧' + (age ? ' ' + age : '') + ' · 以下为最后已知值' };
  if (state === 'disconnected') return { tone: 'disconnected',
    text: '连接断开' + (age ? ' · 数据年龄 ' + age : '') + ' · 以下为最后已知值' };
  if (state === 'demo') return { tone: 'demo', text: '演示数据 · 以下为模拟值' };
  return { tone: 'unknown', text: '新鲜度校验中 · 以下为最后已知值' };
}

// ── 3. 详情字段格式化（纯） ───────────────────────────────────────

/** 真实字段格式化：缺失/非有限数一律 '—'，不编造 0。 */
export function formatDetailValue(v) {
  if (v == null || v === '') return '—';
  if (typeof v === 'number') return Number.isFinite(v) ? String(v) : '—';
  if (typeof v === 'boolean') return v ? '是' : '否';
  return String(v);
}

function _finite(v) {
  var n = Number(v);
  return (v != null && v !== '' && Number.isFinite(n)) ? n : null;
}

/**
 * nodeDetailModel — 节点详情模型（inspector 渲染用）。
 * opts: { freshnessState, ageSec, aliveLabel, aliveColor,
 *         topicStats:[], threads:[], roleOf(topic)->role }
 * 只呈现载荷里真实存在的字段；话题/统计/线程无数据时明示空态
 * 或省略整段，不填假值。
 */
export function nodeDetailModel(node, opts) {
  opts = opts || {};
  var n = node || {};
  var roleOf = typeof opts.roleOf === 'function' ? opts.roleOf : function () { return 'unknown'; };
  var roleLabel = Object.assign(Object.create(null),
    { pub: '发布', sub: '订阅', pubsub: '发/订', unknown: '—' });
  var rows = [
    { label: 'PID', value: formatDetailValue(n.pid) },
    { label: '状态', value: opts.aliveLabel || '—', color: opts.aliveColor || '' },
  ];
  if (n.description) rows.push({ label: '描述', value: String(n.description), wide: true });
  if (n.plugin) rows.push({ label: '插件', value: String(n.plugin), mono: true, wide: true });
  if (n.version) rows.push({ label: '版本', value: String(n.version), mono: true });

  var topics = (Array.isArray(n.topics) ? n.topics : []).filter(Boolean);
  var topicRows = topics.map(function (t) {
    var role = roleOf(t);
    var freq = _finite(t.freq);
    return {
      label: String(t.topic || t.name || '—'), labelClass: 'diag-det-topic',
      value: (roleLabel[role] || String(role)) +
        (freq !== null ? ' · ' + freq.toFixed(1) + 'Hz' : ''),
      role: safeClassToken(role),
    };
  });
  var sections = [{
    title: '话题列表',
    rows: topicRows.length ? topicRows : [{ label: '话题', value: '无话题数据' }],
  }];

  var names = topics.map(function (t) { return t.topic || t.name; });
  var stats = (Array.isArray(opts.topicStats) ? opts.topicStats : [])
    .filter(function (t) { return t && names.indexOf(t.topic || t.name) >= 0; });
  if (stats.length) {
    sections.push({ title: '实时统计', rows: stats.map(function (t) {
      return {
        label: String(t.topic || t.name || '').split('/').pop() || '—',
        value: '发:' + formatDetailValue(t.pub) + ' 收:' + formatDetailValue(t.del) +
          ' 延:' + formatDetailValue(t.lat_us) + 'µs',
      };
    }) });
  }

  var threads = (Array.isArray(opts.threads) ? opts.threads : [])
    .filter(function (th) { return th && th.name && n.name && th.name.indexOf(n.name) >= 0; });
  if (threads.length) {
    sections.push({ title: '线程资源', rows: threads.map(function (th) {
      var cpu = _finite(th.cpu_pct);
      return {
        label: String(th.name) + ' (TID ' + formatDetailValue(th.tid) + ')',
        value: cpu === null ? '—' : cpu.toFixed(1) + '%',
        color: cpu === null ? '' : (cpu > 50 ? '#f85149' : (cpu > 20 ? '#d29922' : '#3fb950')),
      };
    }) });
  }

  return {
    kind: 'node', title: String(n.name || '—'),
    note: freshnessNote(opts.freshnessState, opts.ageSec),
    rows: rows, sections: sections,
  };
}

/**
 * npcDetailModel — NPC/实体详情模型，与节点共用同一 inspector。
 * 只呈现实体载荷真实字段（id/type/x/y/heading/speed 等），
 * 缺失字段整行省略；sourceLabel 标注真值/感知来源。
 */
export function npcDetailModel(entity, opts) {
  opts = opts || {};
  var e = entity || {};
  var rows = [];
  if (e.id != null && e.id !== '') rows.push({ label: 'ID', value: String(e.id), mono: true });
  if (e.type) rows.push({ label: '类型', value: String(e.type) });
  if (opts.sourceLabel) rows.push({ label: '数据来源', value: String(opts.sourceLabel) });
  var x = _finite(e.x), y = _finite(e.y);
  if (x !== null || y !== null) {
    rows.push({ label: '位置', value: 'x ' + (x === null ? '—' : x.toFixed(1)) +
      ' · y ' + (y === null ? '—' : y.toFixed(1)) + ' m' });
  }
  var heading = _finite(e.heading);
  if (heading !== null) {
    var deg = ((heading * 180 / Math.PI) % 360 + 360) % 360;
    rows.push({ label: '航向', value: deg.toFixed(0) + '°' });
  }
  var speed = _finite(e.speed);
  if (speed !== null) {
    rows.push({ label: '速度', value: speed.toFixed(1) + ' m/s · ' +
      (speed * 3.6).toFixed(0) + ' km/h' });
  }
  if (!rows.length) rows.push({ label: '实体', value: '无更多字段' });
  return {
    kind: 'npc',
    title: 'NPC ' + (e.id != null && e.id !== '' ? String(e.id) : '') +
      (e.type ? ' · ' + String(e.type) : ''),
    note: freshnessNote(opts.freshnessState, opts.ageSec),
    rows: rows, sections: [],
  };
}

// ── 4. 诊断中心（纯状态机，时钟注入） ─────────────────────────────

export function createDiagCenter(opts) {
  opts = opts || {};
  var maxHistory = opts.maxHistory || 60;
  var suppressMs = opts.suppressMs != null ? opts.suppressMs : 60000;
  var maxToasts = opts.maxToasts || 3;
  var entries = [];
  var nextId = 1;

  function prune() {
    while (entries.length > maxHistory) {
      var idx = entries.findIndex(function (e) { return e.resolvedAt || e.dismissedAt; });
      if (idx < 0) idx = 0; // 全是活跃条目时淘汰最旧，活跃 crit 由排序靠前保护展示
      entries.splice(idx, 1);
    }
  }

  /**
   * report — 登记一条诊断/通知。同 key 未恢复条目合并（计数+1、
   * 更新时间/文案/级别）；已关闭条目在抑制窗内复发只计数不重弹
   * （级别升级除外）；已恢复后同 key 再报是新条目，旧条目留历史。
   * input: {level, source, message, detail, key, tone,
   *         diag(进诊断条,默认 true;纯成功通知传 false),
   *         toast(弹 Toast,默认 true), persistent, now}
   */
  function report(input) {
    input = input || {};
    var now = input.now != null ? input.now : Date.now();
    var level = normalizeLevel(input.level);
    var source = String(input.source || 'app');
    var message = String(input.message == null ? '' : input.message);
    var key = String(input.key || (source + '|' + level + '|' + message));
    var entry = entries.find(function (e) { return e.key === key && !e.resolvedAt; });
    if (!entry) {
      entry = {
        id: nextId++, key: key, level: level, tone: input.tone || level,
        source: source, message: message, detail: input.detail || '',
        count: 0, firstAt: now, lastAt: now,
        diag: input.diag !== false, persistent: !!input.persistent,
        dismissedAt: 0, resolvedAt: 0, resolveNote: '', toastExpiresAt: 0,
      };
      entries.push(entry);
    }
    if (input.updateOnly && entry.count > 0 && !entry.resolvedAt) {
      // 只刷新文案（如陈旧年龄增长）：不计数、不重弹、不解除已读
      if (message) entry.message = message;
      if (input.detail != null) entry.detail = String(input.detail);
      return entry;
    }
    var escalated = levelRank(level) > levelRank(entry.level);
    // persistent 条目（新鲜度）的状态迁移/升级是同一持续条件，
    // 不冒充「发生了 N 次」；普通错误复发才计数。
    if (!(entry.persistent && input.persistent && entry.count > 0)) {
      entry.count += 1;
    }
    entry.lastAt = now;
    entry.level = level;
    if (input.tone) entry.tone = input.tone;
    if (message) entry.message = message;
    if (input.detail != null) entry.detail = String(input.detail);
    if (input.diag != null) entry.diag = !!input.diag;
    if (input.persistent != null) entry.persistent = !!input.persistent;

    var suppressed = entry.dismissedAt && !escalated &&
      (now - entry.dismissedAt < suppressMs);
    if (!suppressed) {
      entry.dismissedAt = 0;
      if (input.toast !== false) {
        var dur = toastDurationMs(level);
        entry.toastExpiresAt = dur === Infinity ? Infinity : now + dur;
      }
    }
    prune();
    return entry;
  }

  function dismiss(id, now) {
    var e = entries.find(function (x) { return x.id === id; });
    if (!e || e.resolvedAt) return null;
    e.dismissedAt = now != null ? now : Date.now();
    e.toastExpiresAt = 0;
    return e;
  }

  function dismissAll(now) {
    var t = now != null ? now : Date.now();
    var n = 0;
    entries.forEach(function (e) {
      if (!e.resolvedAt && !e.dismissedAt && e.diag) {
        e.dismissedAt = t; e.toastExpiresAt = 0; n++;
      }
    });
    return n;
  }

  /** resolveKey — 条件恢复（如数据回 live、上报成功）：条目转历史。 */
  function resolveKey(key, note, now) {
    var e = entries.find(function (x) { return x.key === key && !x.resolvedAt; });
    if (!e) return null;
    e.resolvedAt = now != null ? now : Date.now();
    e.resolveNote = note || '';
    e.toastExpiresAt = 0;
    return e;
  }

  /** clearHistory — 只清已读/已恢复；活跃条目不许一键抹掉。 */
  function clearHistory() {
    var before = entries.length;
    entries = entries.filter(function (e) { return !e.resolvedAt && !e.dismissedAt; });
    return before - entries.length;
  }

  function activeDiags() {
    return entries
      .filter(function (e) { return e.diag && !e.dismissedAt && !e.resolvedAt; })
      .sort(function (a, b) {
        return levelRank(b.level) - levelRank(a.level) || b.lastAt - a.lastAt;
      });
  }

  function visibleToasts(now) {
    var t = now != null ? now : Date.now();
    return entries
      .filter(function (e) {
        return !e.dismissedAt && !e.resolvedAt && e.toastExpiresAt > t;
      })
      .sort(function (a, b) {
        return levelRank(b.level) - levelRank(a.level) || b.lastAt - a.lastAt;
      })
      .slice(0, maxToasts);
  }

  function toastOverflow(now) {
    var t = now != null ? now : Date.now();
    var total = entries.filter(function (e) {
      return !e.dismissedAt && !e.resolvedAt && e.toastExpiresAt > t;
    }).length;
    return Math.max(0, total - maxToasts);
  }

  function history() {
    return entries.slice().sort(function (a, b) { return b.lastAt - a.lastAt; });
  }

  function counts() {
    var active = activeDiags();
    return {
      active: active.length,
      dismissed: entries.filter(function (e) { return e.dismissedAt && !e.resolvedAt; }).length,
      resolved: entries.filter(function (e) { return !!e.resolvedAt; }).length,
      total: entries.length,
      diagTotal: entries.filter(function (e) { return e.diag; }).length,
      worstLevel: active.length ? active[0].level : null,
    };
  }

  return {
    report: report, dismiss: dismiss, dismissAll: dismissAll,
    resolveKey: resolveKey, clearHistory: clearHistory,
    activeDiags: activeDiags, visibleToasts: visibleToasts,
    toastOverflow: toastOverflow, history: history, counts: counts,
  };
}

/** HH:MM:SS 本地时钟（诊断条/历史追溯时间）。 */
export function formatClock(ts) {
  var d = new Date(ts);
  if (!Number.isFinite(d.getTime())) return '--:--:--';
  var p = function (v) { return String(v).padStart(2, '0'); };
  return p(d.getHours()) + ':' + p(d.getMinutes()) + ':' + p(d.getSeconds());
}

// ── 5. 单例 + DOM 渲染（textContent 构建，零 innerHTML 拼接） ─────

export const diagCenter = createDiagCenter();
var _historyOpen = false;
var _toastTimer = null;
var _domBound = false;

function _el(tag, cls, text) {
  var el = document.createElement(tag);
  if (cls) el.className = cls;
  if (text != null) el.textContent = text;
  return el;
}

function _diagRow(e, inHistory) {
  var row = _el('div', 'diag-row diag-tone-' + safeClassToken(e.tone) +
    ' diag-level-' + e.level);
  row.appendChild(_el('span', 'diag-chip', levelLabel(e.level)));
  var main = _el('div', 'diag-row-main');
  var head = _el('div', 'diag-row-head');
  head.appendChild(_el('span', 'diag-row-msg', e.message));
  if (e.count > 1) head.appendChild(_el('span', 'diag-count', '×' + e.count));
  main.appendChild(head);
  var meta = formatClock(e.firstAt) +
    (e.count > 1 ? '–' + formatClock(e.lastAt) : '') + ' · ' + e.source +
    (e.detail ? ' · ' + e.detail : '');
  if (inHistory) {
    meta += e.resolvedAt
      ? ' · 已恢复 ' + formatClock(e.resolvedAt) + (e.resolveNote ? '（' + e.resolveNote + '）' : '')
      : (e.dismissedAt ? ' · 已读 ' + formatClock(e.dismissedAt) : ' · 活跃');
  }
  main.appendChild(_el('div', 'diag-row-meta', meta));
  row.appendChild(main);
  if (!inHistory) {
    var btn = _el('button', 'diag-close', '×');
    btn.type = 'button';
    btn.setAttribute('aria-label', '关闭诊断：' + e.message);
    btn.addEventListener('click', function () { dismissDiag(e.id); });
    row.appendChild(btn);
  }
  return row;
}

function _renderDiagBar() {
  var bar = document.getElementById('diag-bar');
  if (!bar) return;
  var c = diagCenter.counts();
  var active = diagCenter.activeDiags();
  // 无活跃且无历史：整条隐藏，不占侧栏；有历史则保留入口可追溯。
  bar.style.display = c.diagTotal ? '' : 'none';
  bar.className = 'diag-bar' + (c.worstLevel ? ' diag-worst-' + c.worstLevel : '');
  var title = document.getElementById('diag-title');
  if (title) {
    title.textContent = '诊断' + (c.active ? ' · ' + c.active + ' 条活跃' : ' · 无活跃问题');
  }
  var list = document.getElementById('diag-list');
  if (list) {
    list.textContent = '';
    active.slice(0, 3).forEach(function (e) { list.appendChild(_diagRow(e, false)); });
    if (active.length > 3) {
      list.appendChild(_el('div', 'diag-more',
        '还有 ' + (active.length - 3) + ' 条，展开历史查看全部'));
    }
    if (!active.length && c.diagTotal) {
      list.appendChild(_el('div', 'diag-empty', '活跃问题已清，历史可追溯'));
    }
  }
  var hist = document.getElementById('diag-history');
  if (hist) {
    hist.style.display = _historyOpen ? '' : 'none';
    hist.textContent = '';
    if (_historyOpen) {
      diagCenter.history().filter(function (e) { return e.diag; })
        .forEach(function (e) { hist.appendChild(_diagRow(e, true)); });
    }
  }
  var toggle = document.getElementById('diag-history-toggle');
  if (toggle) {
    toggle.textContent = _historyOpen ? '收起历史' : '历史（' + c.diagTotal + '）';
    toggle.setAttribute('aria-expanded', _historyOpen ? 'true' : 'false');
  }
}

function _renderToasts() {
  var stack = document.getElementById('toast-stack');
  if (!stack) return;
  var now = Date.now();
  var toasts = diagCenter.visibleToasts(now);
  stack.textContent = '';
  toasts.forEach(function (e) {
    var t = _el('div', 'diag-toast diag-tone-' + safeClassToken(e.tone) +
      ' diag-level-' + e.level);
    t.setAttribute('role', (e.level === 'error' || e.level === 'crit') ? 'alert' : 'status');
    var main = _el('div', 'diag-toast-main');
    var head = _el('div', 'diag-toast-head');
    head.appendChild(_el('span', 'diag-chip', levelLabel(e.level)));
    head.appendChild(_el('span', 'diag-toast-msg', e.message));
    if (e.count > 1) head.appendChild(_el('span', 'diag-count', '×' + e.count));
    main.appendChild(head);
    main.appendChild(_el('div', 'diag-row-meta',
      formatClock(e.lastAt) + ' · ' + e.source + (e.detail ? ' · ' + e.detail : '')));
    t.appendChild(main);
    var btn = _el('button', 'diag-close', '×');
    btn.type = 'button';
    btn.setAttribute('aria-label', '关闭通知：' + e.message);
    btn.addEventListener('click', function () { dismissDiag(e.id); });
    t.appendChild(btn);
    stack.appendChild(t);
  });
  var overflow = diagCenter.toastOverflow(now);
  if (overflow > 0) {
    stack.appendChild(_el('div', 'diag-toast-overflow',
      '还有 ' + overflow + ' 条通知，见侧栏诊断'));
  }
  // 到期重渲染：取最近一个有限到期时刻。
  if (_toastTimer) { clearTimeout(_toastTimer); _toastTimer = null; }
  var next = Infinity;
  diagCenter.history().forEach(function (e) {
    if (!e.dismissedAt && !e.resolvedAt &&
        e.toastExpiresAt > now && e.toastExpiresAt < next) next = e.toastExpiresAt;
  });
  if (next !== Infinity) {
    _toastTimer = setTimeout(renderDiag, Math.max(50, next - now + 20));
  }
}

function _bindDiagDom() {
  if (_domBound || typeof document === 'undefined') return;
  var toggle = document.getElementById('diag-history-toggle');
  var readAll = document.getElementById('diag-read-all');
  var clearHist = document.getElementById('diag-clear-history');
  if (!toggle && !readAll && !clearHist) return;
  _domBound = true;
  if (toggle) toggle.addEventListener('click', function () {
    _historyOpen = !_historyOpen; renderDiag();
  });
  if (readAll) readAll.addEventListener('click', function () {
    diagCenter.dismissAll(); renderDiag();
  });
  if (clearHist) clearHist.addEventListener('click', function () {
    diagCenter.clearHistory(); renderDiag();
  });
}

export function renderDiag() {
  if (typeof document === 'undefined') return;
  _bindDiagDom();
  _renderDiagBar();
  _renderToasts();
}

/** reportDiagEvent — 全站统一上报入口（app/utils/vis 共用）。 */
export function reportDiagEvent(input) {
  var e = diagCenter.report(input);
  renderDiag();
  return e;
}

export function resolveDiag(key, note) {
  var e = diagCenter.resolveKey(key, note);
  if (e) renderDiag();
  return e;
}

export function dismissDiag(id) {
  var e = diagCenter.dismiss(id);
  if (e) renderDiag();
  return e;
}
