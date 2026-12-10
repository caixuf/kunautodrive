/** tokens.js — FlowBoard 设计 token 单一事实源（P3 设计系统）
 *
 * 与坐标约定的 Coord.js 同构：所有颜色/字阶/间距/圆角/阴影只能从这里出，
 * view 里写裸 0x 十六进制字面量 = 违规（tests/vis_grep_enforce.mjs 有牙）。
 *
 * 3D 场景配色分层（2026-08-15 定标）：路面/匝道/路肩/人行道/路缘石
 * 五级明度拉开（16%→20%→33%→51%→66%），旧值全挤在 16~60% 暗灰区
 * 是"素"的根源。标线白/黄与绿化色值被 junction_markings 测试锁定，
 * 改值必须同步改测试（测试锁的是语义不是观感）。
 */

/* ── 3D 场景调色板（number，three.js 直接用）── */
export const SCENE = {
  asphalt: 0x3a3e46,      // 主路路面（冷灰蓝：比路肩暗、比隧道亮，标线不再"漂"在暗底上）
  rampSurface: 0x4a4d54,  // 匝道路面（明显亮一档 + 偏暖，读作独立支线）
  tunnel: 0x26282d,       // 隧道/地道降级（比主路更暗的地下走廊）
  shoulder: 0x545962,     // 路肩（比路面亮一档，勾出车行边界）
  sidewalk: 0x969aa0,     // 人行道（冷浅灰，与路肩拉开）
  curb: 0xc2c1b5,         // 路缘石（最亮的道路家具，压住路沿）
  verge: 0x355d35,        // 绿化带（测试锁定值）
  groundBase: 0x5f6650,   // 城市地块基底（无纹理兜底，降饱和与树冠分开）
  lineWhite: 0xcccccc,    // 白色标线（测试锁定值）
  lineYellow: 0xffd700,   // 双黄中心线（测试锁定值）
  crosswalk: 0xf5f5f0,    // 斑马线（测试锁定值）
  guideLine: 0xffffff,    // 转向导流/停止线/匝道斜纹（测试锁定值）
  pier: 0x767b83,         // 桥墩（冷灰，撑起高架轮廓）
  barrelRed: 0xd02020,    // 防撞桶红
  barrelWhite: 0xf0f0f0,  // 防撞桶白
  /* SR/BEV 科技风专用（非锁定语义色，可随换肤调整）：
   *  - lineEmissiveWhite/Yellow：标线自发光色（配合 Bloom 出霓虹辉光）
   *  - srGroundTint：SR/BEV 深色冷底，压暗地面让标线/车灯突出 */
  lineEmissiveWhite: 0x9fb8d8,
  lineEmissiveYellow: 0xffd700,
  srGroundTint: 0x2f3742,
  /* M5: 泊车车位、止轮器与路面摩擦系数贴花配色 */
  parkingBox: 0x00e5ff,       // 目标车位框线（科技发光青）
  parkingBoxYellow: 0xffd700, // 目标车位框线（发光黄）
  stopperRubber: 0x222225,    // 橡胶止轮器主体（深黑橡胶）
  stopperStripe: 0xffcc00,    // 止轮器黄色反光警示带
  iceSurface: 0x80d8ff,       // 结冰路面贴花（冰蓝半透明）
  wetSurface: 0x1e2630,       // 湿滑路面贴花（深灰水膜）
  /* 感知 SR / 多模态预测光带 / 动态车周特效配色 */
  percBracket: 0x00e5b0,      // 3D 感知角标框（科技翡翠青）
  percFov: 0x00d8b4,          // 传感器前视包络/地面波束（低透明度科技青）
  /* 感知线框分类色：与角标区分，车/人/两轮/静态危险物各一色 */
  percVehicle: 0x22d3ee,      // 车辆（发光青）
  percPedestrian: 0xffb020,   // 行人（琥珀）
  percCyclist: 0x7cf28a,      // 两轮（嫩绿）
  percStatic: 0x94a3b8,       // 静态危险物/未知（石板灰）
  predLaneKeep: 0x00e676,     // 预测模态：车道保持（翡翠绿）
  predCutIn: 0xff9100,        // 预测模态：切入告警（琥珀橙）
  predYield: 0x2979ff,        // 预测模态：减速让行（蔚蓝）
  predDefault: 0x00e5ff,      // 预测模态：默认（科技发光青）
  brakeGlow: 0xff2200,        // 紧急制动尾光（亮红）
  hazardOrange: 0xff4400,     // 紧急双闪（橙红）
  hazardYellow: 0xffcc00,     // 紧急双闪（警示黄）
  cutinChevron: 0xff9100,     // 旁车切入贴地警示翼（琥珀橙）
  sprayMist: 0x90b8d8,        // 雨天轮胎水雾尾迹（冷蓝白）
  /* P2P 地下车库 / 敞开坡道 / 地面寻位多车位 */
  garageFloor: 0x26323c,      // B1 环氧地坪
  garageWall: 0x454d56,       // B1 剖切结构混凝土侧墙
  garageBeam: 0x39414a,       // B1 结构顶梁
  garagePillar: 0xd0d5dc,     // B1 结构方柱
  garageHazardBand: 0xf0b400, // B1 方柱下缘黄黑警示带
  garageLedStrip: 0xe6f4ff,   // B1 顶棚 LED 灯带
  rampWall: 0x565f68,         // 敞开坡道 U 型挡墙
  rampCoping: 0x7c858e,       // 敞开坡道压顶石缘
  lotPad: 0x2f343b,           // 地面停车场沥青广场垫层
  slotCandidate: 0xffd166,    // 候选空闲车位框线（暖金）
  slotOccupied: 0x6e7681,     // 已占用车位框线（哑灰）
  slotSelected: 0x00e5ff,     // 选定目标车位框线（高亮青）
  parkOutBox: 0x58a6ff,       // B1 泊出起始车位框线（智驾蓝）
  /* 车库与地面停车场建筑/MEP/导视语义色 */
  garageAisle: 0x1e2228,      // B1 行车道深色沥青/混凝土
  garageEvZone: 0x1f4d3a,     // EV 充电车位绿色环氧分区
  garageDuct: 0x8d96a0,       // 镀锌风管与桥架
  garageSprinkler: 0xc93b3b,  // 消防喷淋管与消火栓箱红
  garageGrate: 0x555d66,      // 截水沟金属格栅
  garageGlass: 0x88c0d0,      // 电梯厅玻璃门
  exitSignBg: 0x136f3a,       // 出口指示牌绿底
  exitSignFg: 0xe6fff0,       // 出口指示牌亮字
  evChargerBody: 0x2b313a,    // 充电桩机身
  evChargerLed: 0x00e676,     // 充电桩状态灯带
  signBlueBg: 0x155799,       // P 停车场导视蓝底
  soilBed: 0x3b2f27,          // 树池种植土
  poleSteel: 0x5a636e,        // 灯杆/立柱钢材
  /* 交通信号灯龙门架与矢向信号灯 */
  tlHousing: 0x181c22,        // 信号灯箱深灰铝合金壳体
  tlBackplate: 0x0d1014,      // 信号灯防眩黑底背板
  tlBackplateBorder: 0xe2e8f0,// 国标 GB 14886 背板反光白边
  tlRed: 0xff3030,            // 信号红
  tlYellow: 0xffbb00,         // 信号黄
  tlGreen: 0x10e860,          // 信号绿
  percFacility: 0xffb347,     // 道路设施/树木/灯杆 3D 感知角标框（琥珀金）
  /* 程序化世界引擎构件语义色（交通标志 / 街道设施 / 场景精修地标） */
  signRed: 0xd62828,          // 禁令/停车标志交通红
  signYellow: 0xf4b400,       // 警告/注意标志交通黄
  signWhite: 0xf2f4f8,        // 白底反光交通标志面板
  signGreen: 0x167844,        // 高速/城市快速路绿底指路牌
  hydrantRed: 0xd93829,       // 室外地上消火栓红
  gantrySteel: 0x626c78,      // 门架/拱门桁架镀锌钢
  gantryBlue: 0x154d8a,       // 欢迎门架横幅蓝底
  shelterGlass: 0x8cb8d0,     // 公交候车亭半透玻璃
  shelterRoof: 0x353c45,      // 公交站雨棚深灰顶
  foliagePine: 0x265938,      // 常绿针叶乔木深绿
  landmarkStone: 0xb7bcc4,    // 雕塑/地标花岗岩浅灰
  benchWood: 0x8b5a2b,        // 休闲长椅防腐木棕
  plazaTile: 0x8a8f96,        // 广场石材铺装灰
};

/* ── 车道诊断叠加层配色（诊断语义色，不参与 junction_markings 换肤锁定）──
 * 四组数据必须一眼可分，任何一组与其它组撞色都会让"谁跟谁不一致"读不出来：
 *   ① 规划参考线（规划在追的车道中心）  ② 车道格网（系统认为的车道在哪）
 *   ③ 权威车道定位（esmini Frenet 解算） ④ 感知车道线（沙箱合成边界）
 * 刻意避开 SCENE.lineWhite/lineYellow —— 那是路面标线本身，不是诊断量。 */
export const LANE_DIAG = {
  plannerRef: 0x00e5ff,   // 青：规划参考线
  lattice:    0x8b949e,   // 灰：车道格网
  laneMatch:  0x3fb950,   // 绿：权威车道定位
  detected:   0xff9f1c,   // 橙：感知车道线（synthetic）
};

/* ── 仪表盘 UI 调色板（CSS 字符串，与 css/style.css :root 变量一一对应）──
 * 2026-12-09 视觉统一：css/style.css 的裸色已全部收敛到 :root，
 * 本表按同一套语义 token 重新生成（含 tone-* 语义色族与 surface/border/text 层），
 * 保证「JS 侧看到的颜色」与「CSS 实际渲染的颜色」不再漂移。 */
export const UI = {
  bg: '#0d1117',                // --bg
  bgRaised: '#11161d',          // --bg-raised
  bgInset: '#0a0d14',           // --bg-inset
  bgDeep: '#090c10',            // --bg-deep
  bgSidebar: '#0b0f16',         // --bg-sidebar
  bgControl: '#161b22',         // --bg-control
  bgControlRaised: '#21262d',   // --bg-control-raised
  bgHover: '#111820',           // --bg-hover
  bgHoverStrong: '#111a2b',     // --bg-hover-strong
  bgActive: '#1c2330',          // --bg-active
  bgPanel: '#0f1726',           // --bg-panel
  bgNav: '#101826',             // --bg-nav
  bgTooltip: '#1c2128',         // --bg-tooltip
  bgScene: '#5588aa',           // --bg-scene
  border: '#30363d',            // --border
  borderSoft: '#252d3a',        // --border-soft
  borderFaint: '#1a1f2b',       // --border-faint
  borderStrong: '#3d444d',      // --border-strong
  borderAccent: '#2a3550',      // --border-accent
  borderNav: '#2b3343',         // --border-nav
  borderSuccess: '#1a5c38',     // --border-success
  borderWarn: '#5c401a',        // --border-warn
  borderDangerDeep: '#5c1a1a',  // --border-danger-deep
  text: '#c9d1d9',              // --text
  textBright: '#f0f6fc',        // --text-bright
  textDim: '#8b949e',           // --text-dim
  textFaint: '#484f58',         // --text-faint
  textMuted: '#6e7681',         // --text-muted
  textSoft: '#9ca7ba',          // --text-soft
  textAccent: '#79c0ff',        // --text-accent
  textWhite: '#ffffff',         // --text-white
  textBlack: '#000000',         // --text-black
  accent: '#58a6ff',            // --accent
  accentStrong: '#1f6feb',      // --accent-strong
  accentStrong2: '#388bfd',     // --accent-strong-2
  violet: '#bc8cff',            // --violet
  violetStrong: '#8b5cf6',      // --violet-strong
  success: '#3fb950',           // --success
  successDeep: '#238636',       // --success-deep
  successBg2: '#1a4d30',        // --success-bg-2
  warn: '#d29922',              // --warn
  warnDeep: '#e36209',          // --warn-deep
  danger: '#f85149',            // --danger
  dangerDeep: '#da3633',        // --danger-deep
  dangerBtn: '#b42318',         // --danger-btn
  dangerBg: '#5a1616',          // --danger-bg
  cyan: '#00e5ff',              // --cyan
  cyanDeep: '#05505e',          // --cyan-deep
  orange: '#ff9f1c',            // --orange
  gold: '#ffd166',              // --gold
  toneOkBg: '#0d3320',          // --tone-ok-bg
  toneOkBorder: '#2ea04366',      // --tone-ok-border
  toneOkText: '#3fb950',        // --tone-ok-text
  toneInfoBg: '#0c2d6b',        // --tone-info-bg
  toneInfoBorder: '#388bfd66',    // --tone-info-border
  toneInfoText: '#79c0ff',      // --tone-info-text
  toneWarnBg: '#4d2a0a',        // --tone-warn-bg
  toneWarnBorder: '#d2992288',    // --tone-warn-border
  toneWarnText: '#ffa94d',      // --tone-warn-text
  toneBadBg: '#5a1616',         // --tone-bad-bg
  toneBadBorder: '#f85149',     // --tone-bad-border
  toneBadText: '#ffdcd7',       // --tone-bad-text
  toneIdleBg: '#161b22',        // --tone-idle-bg
  toneIdleBorder: '#30363d',    // --tone-idle-border
  toneIdleText: '#6e7681',      // --tone-idle-text
};

/* ── 字阶（数据面板必须 tabular-nums，数字不跳动）── */
export const FONT = {
  xs: '11px', sm: '12px', md: '13px', lg: '16px', xl: '20px',
  numeric: 'font-variant-numeric: tabular-nums',
};

/* ── 间距（4 的倍数）── */
export const SPACE = { s1: '4px', s2: '8px', s3: '12px', s4: '16px', s5: '20px' };

/* ── 圆角 ── */
export const RADIUS = { sm: '6px', md: '10px' };

/* ── 阴影分级 ── */
export const SHADOW = {
  card: '0 2px 8px rgba(0,0,0,.4)',
  popover: '0 18px 48px rgba(0,0,0,.55)',
};
