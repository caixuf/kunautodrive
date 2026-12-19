/** shell.js — F0-C1 侧栏 + F0-C2 全局壳的纯逻辑（无 DOM 依赖，可 node 单测）
 *
 * 侧栏三态：
 *  - expanded：宽屏展开（LAYOUT.sidebarWidth），完整导航/路线/过滤/状态；
 *  - rail：宽屏用户折叠后的窄栏，图标栏（状态点+关键入口+展开钮），主区让出宽度；
 *  - drawer：≤BREAKPOINTS.drawer（含 900×700 小窗）离屏抽屉，
 *    默认关闭、主区全宽（D7：不再顶部堆叠挤压主内容），
 *    由顶栏菜单钮打开、遮罩/Esc 关闭。
 * 状态指示只消费 F0-C3 新鲜度五态，不在这里编造徽标。 */

import { BREAKPOINTS } from './vis/theme/tokens.js';

export const WORKSPACES = [
  { id: 'observe', label: '观察' },
  { id: 'analyze', label: '分析' },
  { id: 'operate', label: '运维' },
  { id: 'perf', label: '性能分析' },
];

export function isWorkspace(id) {
  return WORKSPACES.some((w) => w.id === id);
}

/** 视口宽 + 用户折叠偏好 → 侧栏模式。抽屉断点优先于折叠偏好：
 * 小窗永远抽屉化，回到宽屏才恢复 expanded/rail 偏好。 */
export function sidebarModeForWidth(width, collapsedPref) {
  if (!Number.isFinite(width) || width <= BREAKPOINTS.drawer) return 'drawer';
  return collapsedPref ? 'rail' : 'expanded';
}

/** 侧栏开关状态机：state={collapsed, drawerOpen}，action='toggle'|'close-drawer'。
 * 抽屉态 toggle 只翻 drawerOpen 不动宽屏偏好；宽屏 toggle 只翻 collapsed。 */
export function nextSidebarState(state, action, width) {
  const s = { collapsed: !!(state && state.collapsed), drawerOpen: !!(state && state.drawerOpen) };
  const mode = sidebarModeForWidth(width, s.collapsed);
  if (action === 'close-drawer') {
    s.drawerOpen = false;
  } else if (action === 'toggle') {
    if (mode === 'drawer') s.drawerOpen = !s.drawerOpen;
    else s.collapsed = !s.collapsed;
  }
  return { ...s, mode: sidebarModeForWidth(width, s.collapsed) };
}

/** 工作区 tab 键盘导航（roving tabindex 配套）：左右/Home/End，
 * 返回目标 workspace id；非导航键或当前 id 非法返回 null。 */
export function workspaceKeyTarget(currentId, key) {
  const idx = WORKSPACES.findIndex((w) => w.id === currentId);
  if (idx < 0) return null;
  if (key === 'ArrowRight') return WORKSPACES[(idx + 1) % WORKSPACES.length].id;
  if (key === 'ArrowLeft') return WORKSPACES[(idx - 1 + WORKSPACES.length) % WORKSPACES.length].id;
  if (key === 'Home') return WORKSPACES[0].id;
  if (key === 'End') return WORKSPACES[WORKSPACES.length - 1].id;
  return null;
}

/** 新鲜度五态 → pill 样式后缀（真单源：app.js 五态渲染只许走这里，
 * 禁止在 app 里再写一份硬编码映射）。未知输入按 unknown：证据不足不报绿。 */
export function freshnessPillClass(state) {
  switch (state) {
    case 'live': return 'live';
    case 'stale': return 'warn';
    case 'disconnected': return 'disconnected';
    case 'demo': return 'demo';
    default: return 'unknown';
  }
}

/** 连接过程态（非新鲜度五态）登记表：连接/重连/重试/离线是传输层过程，
 * 不冒充五态判读；pill 样式后缀同样只从这里出，app 只传过程态名。
 * connecting/retrying 用 warn 琥珀（未证实不报绿），reconnecting 用
 * disconnected 红，offline 用 dead 深红。 */
export const CONNECTION_PROCESS_STATES = {
  connecting: 'warn',
  retrying: 'warn',
  reconnecting: 'disconnected',
  offline: 'dead',
};
export function connectionPillClass(processState) {
  return CONNECTION_PROCESS_STATES[processState] || 'unknown';
}

/** StatsView FPS 浮层（D3）：默认收起，不常驻遮挡；
 * 用户用顶栏 FPS 钮或 P 键显式打开后才显示（各工作区一致）。 */
export const STATS_DEFAULT_VISIBLE = false;

/** 路线 option 闭合态短文案（R2）：全文在 title/help，闭合态须整行可读。
 * 「OSM 主线（最长连接道路链，21 段）」→「OSM 主线 · 21段」；
 * 草稿保留标记；超长截断加省略号（全文仍在 title/help）。 */
export function shortRouteLabel(name, draft) {
  const full = String(name == null ? '' : name).trim();
  if (!full) return '未命名路线';
  const seg = full.match(/(\d+)\s*段/);
  let base = full.replace(/[（(][^）)]*[）)]/g, '').replace(/\s+/g, ' ').trim();
  if (!base) base = full;
  let label = base;
  if (seg && !base.includes(seg[1] + '段')) label += ' · ' + seg[1] + '段';
  if (draft && !/草稿|未验证/.test(label)) label += ' · 草稿';
  if (label.length > 18) label = label.slice(0, 17) + '…';
  return label;
}
