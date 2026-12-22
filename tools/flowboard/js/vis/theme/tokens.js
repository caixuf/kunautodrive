/** tokens.js — FlowBoard 设计 token 单一事实源（F0-C2，D11 清除）
 *
 * 本文件是唯一真相源：UI 颜色/五态色/阶段色/字阶/字体/间距/圆角/阴影/
 * 布局尺寸只在这里定义。CSS 侧的 css/tokens.generated.css 由
 * generate-tokens-css.mjs 从本文件生成（禁止手改、禁止靠注释同步），
 * tests/flowboard_shell.test.mjs 逐字比对生成物并扫描壳层文件裸色值，
 * 漂移即红。JS 侧（app/topology/charts/StatsView）直接 import 本文件。
 * color-mix() 最低版本口径：Chrome/Edge 111+、Safari 16.2+、Firefox 113+；
 * 低于此版本的浏览器壳层 alpha 色不生效（布局/文字仍可用），不做降级垫片。
 * 3D view 里写裸 0x 十六进制字面量 = 违规（tests/vis_grep_enforce.mjs 有牙）；
 * 3D 场景语义色在 SCENE/LANE_DIAG，同样只从这里出。
 *
 * 3D 场景配色分层（2026-08-15 定标）：路面/匝道/路肩/人行道/路缘石
 * 五级明度拉开（16%→20%→33%→51%→66%），旧值全挤在 16~60% 暗灰区
 * 是"素"的根源。标线白/黄与绿化色值被 junction_markings 测试锁定，
 * 改值必须同步改测试（测试锁的是语义不是观感）。
 */

/* ── 3D 场景调色板（number，three.js 直接用）── */
export const SCENE = {
  asphalt: 0x6e7987,      // 主路路面（R9 深半档：R8 0x7a8595 与人行道明度差被吃掉，路面读作浅灰板）
  rampSurface: 0x77828f,  // 匝道路面（R9 随主路深半档保持明度序）
  tunnel: 0x1b1b1d,       // 隧道/地道降级（比主路更暗的地下走廊）
  shoulder: 0x8a9096,     // 路肩（R7 提亮：verge 消除后路肩是路面→草地唯一过渡带）
  sidewalk: 0x969ca2,     // 人行道
  curb: 0xa9a89e,         // 路缘石（最亮的道路家具）
  verge: 0x355d35,        // 绿化带（测试锁定值）
  groundBase: 0x6b7257,   // 城市地块基底（无纹理兜底）
  lineWhite: 0xcccccc,    // 白色标线（测试锁定值）
  lineYellow: 0xffd700,   // 双黄中心线（测试锁定值）
  crosswalk: 0xf5f5f0,    // 斑马线（测试锁定值）
  guideLine: 0xffffff,    // 转向导流/停止线/匝道斜纹（测试锁定值）
  /* 高架混凝土一个色系（2026-12-22 观感重做）：箱梁/防撞墙/墩/盖梁
   * 同基色微差明度——旧值箱梁借路缘石暖色 0xa9a89e、墩身中性深灰
   * 0x6b6b6b，各画各的，拼在一起像两种材料。真实照片里全桥是同一
   * 批混凝土，只有受光面/背光面之差（顶点色 AO 承担）。 */
  bridgeConcrete: 0xa6abae, // 箱梁/防撞墙（受光面基准，顶点色再分面）
  pier: 0x99a0a4,         // 桥墩/盖梁/承台（同色系略深一档）
  bridgeJoint: 0x1c1e22,  // 伸缩缝暗线（沥青填缝料）
  /* 钢构件统一深灰：支座/排水管/灯杆/声屏障骨架同一档，不各配各的 */
  pierPipe: 0x454d55,     // 桥墩排水立管（深灰 PVC/铸铁）
  pierBearing: 0x33383f,  // 盆式支座（深色钢）
  soundBarrierGlass: 0x9fc4d4, // 声屏障透明板（浅蓝灰亚克力）
  barrelRed: 0xd02020,    // 防撞桶红
  barrelWhite: 0xf0f0f0,  // 防撞桶白
  /* SR/BEV 科技风专用（非锁定语义色，可随换肤调整）：
   *  - lineEmissiveWhite/Yellow：标线自发光色（配合 Bloom 出霓虹辉光）
   *  - srGroundTint：SR/BEV 深色冷底，压暗地面让标线/车灯突出 */
  lineEmissiveWhite: 0x9fb8d8,
  lineEmissiveYellow: 0xffd700,
  srGroundTint: 0x39424d,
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
  /* V-C4 标签新鲜度色调（与 HUD/HMI 状态色系一致） */
  labelTintDemo: 0xcbb8e8,    // 演示紫灰
  labelTintUnknown: 0x9aa4ae, // 校验中灰
  labelTintStale: 0xd8b26a,   // 陈旧琥珀灰
  labelTintDisconnected: 0xc98a8a, // 断连灰红
  labelEgoBacking: 0x7dd3fc, // ego 标签底板染色（青，与 NPC 深底区分，一眼认自车）
  labelBacking: 0xffffff,    // NPC 标签底板原色（不染色）
  /* NPC 车漆色板（合并波自后端线并入）：按 id 稳定选色，城区车流不再一水同色；
   * 自车 su7 授权模型不走此板。 */
  npcPaint: [0xe9ecef, 0x14171c, 0x9aa3ad, 0x1f3f6b,
             0x7b2d2d, 0x33513f, 0x4d5259, 0xc8ccd2],
  predLaneKeep: 0x00c853,     // 预测模态：车道保持（深翡翠绿，R8 与青轨迹/stale 滤镜后仍可分）
  predCutIn: 0xff2d78,        // 预测模态：切入告警（品红，与琥珀标签/橙切入翼拉开，R5）
  predYield: 0x651fff,        // 预测模态：减速让行（深紫，R8 与品红切入拉开色距，stale 滤镜后仍可分）
  predDefault: 0xf5f7fa,      // 预测模态：默认（近白，与青轨迹拉开，R5）
  brakeGlow: 0xff2200,        // 紧急制动尾光（亮红）
  hazardOrange: 0xff4400,     // 紧急双闪（橙红）
  hazardYellow: 0xffcc00,     // 紧急双闪（警示黄）
  cutinChevron: 0xff9100,     // 旁车切入贴地警示翼（琥珀橙）
  sprayMist: 0x90b8d8,        // 雨天轮胎水雾尾迹（冷蓝白）
  /* P2P 地下车库 / 敞开坡道 / 地面寻位多车位 */
  garageFloor: 0x303b45,      // B1 环氧地坪（R7 提亮降饱和）
  garageWall: 0x454d56,       // B1 剖切结构混凝土侧墙
  garageBeam: 0x39414a,       // B1 结构顶梁
  garagePillar: 0xd0d5dc,     // B1 结构方柱
  garageHazardBand: 0xb3a06e, // R11 黄警示再压饱和（灰黄）
  garageStopperStripe: 0xb8a468, // R11 车库止轮/减速带黄（旧借 stopperStripe 荧光黄 0xffcc00）
  garageLedStrip: 0xd9dee2,   // B1 顶棚 LED（R10 去冷白纯白）
  rampWall: 0x565f68,         // 敞开坡道 U 型挡墙
  rampCoping: 0x7c858e,       // 敞开坡道压顶石缘
  lotPad: 0x2f343b,           // 地面停车场沥青广场垫层
  slotCandidate: 0xffd166,    // 候选空闲车位框线（暖金）
  slotOccupied: 0x6e7681,     // 已占用车位框线（哑灰）
  slotSelected: 0x00e5ff,     // 选定目标车位框线（高亮青）
  parkOutBox: 0x58a6ff,       // B1 泊出起始车位框线（智驾蓝）
  /* 车库与地面停车场建筑/MEP/导视语义色 */
  garageAisle: 0x39424c,      // B1 行车道（R7 提亮：旧值近黑，与车位带只剩饱和差）
  garageCenterLine: 0x9d9478, // R11 中央黄线再压饱和向灰收
  garageStallZone: 0x55636f,  // B1 车位带环氧（R7 灰蓝降饱和，靠明度差分车位）
  garageStallZoneAlt: 0x5f6d79, // B1 相邻车位交替明度（R7 同步降饱和）
  garageEvZone: 0x33584a,     // R11 EV 分区压饱和（灰绿）
  garageDuct: 0x8d96a0,       // 镀锌风管与桥架
  garageSprinkler: 0x8a5a52,  // R11 消防管再压饱和（砖灰红）
  garageGrate: 0x555d66,      // 截水沟金属格栅
  garageGlass: 0x7e97a3,      // R11 电梯厅玻璃压饱和
  exitSignBg: 0x3d6650,       // R11 出口牌绿底压饱和
  exitSignFg: 0xe6fff0,       // 出口指示牌亮字
  evChargerBody: 0x2b313a,    // 充电桩机身
  evChargerLed: 0x00e676,     // 充电桩状态灯带
  signBlueBg: 0x3a5468,       // R11 P 导视蓝底压饱和
  soilBed: 0x77685a,          // 树池种植土（R8 土色：旧值乘树皮纹理读作黑盘）
  poleSteel: 0x5a636e,        // 灯杆/立柱钢材
  /* 交通信号灯龙门架与矢向信号灯 */
  tlHousing: 0x424d59,        // 信号灯箱深灰铝合金壳体（R7 提亮：背面不再纯黑）
  tlBackplate: 0x39434e,      // 信号灯防眩背板（R7 非纯黑，正面仍压暗衬灯盘）
  tlBackplateBorder: 0x9fb0bd, // R9 再压白框：反光边降灰蓝，背面提亮靠面板不靠白框
  tlRed: 0xff3030,            // 信号红
  tlYellow: 0xffbb00,         // 信号黄
  tlGreen: 0x067a16,          // R12 像素口径深绿：r11 图实测绿盘像素 B/G=0.63（蓝天光放大 B 通道），源 B/G 压至 0.18、G 125→122 明度下沉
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
  /* ETC 收费广场/停车道闸（R6 裸 hex token 化，值与 R5 观感一致） */
  etcPlaza: 0x2a2d31, etcIslandYellow: 0xc9a84c, etcIslandEmissive: 0x332200,
  etcBooth: 0xdfe3e8, etcBoothRoof: 0x2255aa, etcBoothRoofEmissive: 0x113355,
  etcGlass: 0x0a1a2a, etcGlassEmissive: 0x081020, etcPole: 0x445566,
  etcSignBlue: 0x2266aa, etcSignBlueEmissive: 0x1166aa,
  etcBoomYellow: 0xc9a84c, etcBoomEmissive: 0x442200, etcTipRed: 0xff2222,
  etcSignFaceFallback: 0x1d4ed8, etcSignGreen: 0x14532d,
  etcScreenBg: 0x052e16, etcScreenFg: 0x4ade80, etcSignFg: 0xffffff,
  etcIslandConcrete: 0x6a727c, etcPlinthConcrete: 0x7a828c, etcHazard: 0xc9a24d, etcCabinet: 0xc98a3d, // R9 安全岛混凝土灰（旧 0x3a4048 近黑）
  etcDarkMetal: 0x1f2937, etcPoleLight: 0x64748b, etcLedRed: 0xef4444,
  etcLedGreen: 0x22c55e, etcBarWhite: 0xf8fafc, etcBarRed: 0xdc2626,
  etcLensBlue: 0x38bdf8, etcSignBack: 0x7c8a99, etcSignBackRib: 0x5b6b7c, // R7 牌背非纯黑
  /* 信号灯补充（R6 裸 hex token 化） */
  tlPole: 0x5a626d, tlDimDiffuse: 0x4c545e, // R12 未亮灯盘 diffuse 压暗，箭头不可辨
  tlLitDiffuse: 0x14181d, // R13 亮灯 diffuse 近黑：明度只由 emissive 兑现，日光/天光不再抬 B/G 或撑明度
  tlCountdownFace: 0xffffff,
  /* R7 背面结构对比 + 顶部辅标牌（capTex 三 CSS 色 token 化） */
  tlBackPanel: 0x6d7d8c, tlDoor: 0x80909f, tlVent: 0x2a333f, tlVisor: 0x2e3742, // R12 深色薄檐：R11 浅灰厚檐读作货架层板，现深色薄檐+投影阴影
  tlCapBg: 0x0f1620, tlCapFg: 0xffffff, tlCapBorder: 0xe2e8f0,
  garageWallBand: 0x3d4c5a, // R11 墙面导视带压饱和（灰蓝，旧 0x2c4a66 近景饱和蓝带）
  vergeSoil: 0x5c6b4a,       // R8 路侧土草带（人行道外收边层次，非 verge 锁定色）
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

/* ── 仪表盘 UI 调色板（壳层全部颜色；CSS 变量由本表生成）──
 * 命名按语义不按色值：近重复的暗蓝/灰已收敛到同一 token，
 * 改主题只改这里一处，生成 CSS 与 JS 消费方同步生效。 */
export const UI = {
  bg: '#0d1117',            // 页面/卡片底
  bgDeep: '#090c10',        // 最深底（画布/日志/图表）
  bgRaised: '#151c26',      // 卡片/弹层面板（R1 层级：与 bgDeep 拉开）
  bgInset: '#0a0d14',       // 凹陷区
  bgSidebar: '#0b0f16',     // 侧栏/模态底
  surface: '#161b22',       // 控件底
  surfaceHover: '#1c2330',  // 控件 hover
  surfaceChip: '#21262d',   // chip/未知态底
  surfaceCardTop: '#182231',// 卡片渐变顶（R1：卡与背景可分离）
  surfaceNav: '#101826',    // 导航/提示块底
  surfaceTopoChip: '#131a24',
  surfaceTopoChipHover: '#1a2434',
  surfaceTopoChipSelected: '#16283f',
  border: '#30363d',
  borderSoft: '#334155',    // R1：卡边框升档，暗底上可辨
  borderFaint: '#1a1f2b',
  borderNav: '#2b3343',
  borderOps: '#2a3550',
  text: '#c9d1d9',
  textBright: '#f0f6fc',
  textStrong: '#e6edf3',
  textDim: '#8b949e',
  textFaint: '#484f58',
  textMuted: '#6e7681',
  textSoft: '#9fb0c3',
  white: '#ffffff',
  black: '#000000',
  accent: '#58a6ff',        // 主色（科技蓝）
  accentStrong: '#1f6feb',
  accentHover: '#388bfd',
  accentSoft: '#79c0ff',
  accentText: '#8fb4ff',
  accentEdge: '#5b7fa6',    // 拓扑边
  accentEdgeHl: '#79b8ff',  // 拓扑边高亮
  success: '#3fb950',
  successStrong: '#2ea043',
  successDeep: '#238636',
  successSoft: '#7ee787',
  warn: '#d29922',
  warnSoft: '#f0c674',
  warnText: '#ffa94d',
  orange: '#ff9f1c',
  orangeDeep: '#e36209',
  danger: '#f85149',
  dangerSoft: '#ff7b72',
  dangerStrong: '#da3633',
  dangerDeep: '#b42318',
  dangerText: '#ffdcd7',
  violet: '#bc8cff',
  violetStrong: '#8b5cf6',
  violetDeep: '#6e40c9',
  violetSoft: '#9b7bff',
  cyan: '#39c5cf',
  cyanBright: '#00e5ff',
  cyanText: '#8be9fd',
  cyanDeep: '#0b7285',
  teal: '#2fbf9b',
  pink: '#f778ba',
  yellow: '#ffd166',
  auroraViolet: '#7d2cff',
  auroraCyan: '#00d4ff',
  scenePlaceholder: '#5588aa',
  /* 语义 tone 底（chip/横幅/HMI 共用） */
  toneOkBg: '#0d3320',
  toneInfoBg: '#0c2d6b',
  toneWarnBg: '#4d2a0a',
  toneBadBg: '#5a1616',
  toneCritBg: '#7a1a1a',
  toneDemoBg: '#2a1a4d',
  toneDemoBg2: '#3a2566',
  toneStaleBg: '#332a16',
  toneDisconnectedBg: '#2d2126',
  /* 新鲜度降级文字/边框（F0-C3 五态呈现，色值保持不变只收敛出处） */
  staleText: '#d8b26a',
  minimapStaleText: '#ffe08a',   // 小地图 stale 标签提亮（observe R6 实测对比）
  minimapBg: '#080c14',          // 小地图底（HUD.minimapBg 引用此处，CSS/JS 同源）
  staleBorder: '#8a6d2f',
  staleValue: '#d8c9a3',
  disconnectedText: '#c98a8a',
  disconnectedBorder: '#7a3a3a',
  disconnectedValue: '#b8a3a3',
  unknownText: '#9aa4ae',
  demoValue: '#d8c9f5',
  /* pill 渐变端点（五态） */
  pillLiveBg2: '#1a4d30',
  pillLiveBorder: '#1a5c38',
  pillDeadBg: '#330d0d',
  pillDeadBg2: '#4d1a1a',
  pillDeadBorder: '#5c1a1a',
  pillWarnBg: '#33220d',
  pillWarnBg2: '#4d351a',
  pillWarnBorder: '#5c401a',
  pillCritBg2: '#5c1010',
  diagBg: '#3a1414',
  diagText: '#f0a0a0',
  roleSubBg: '#0d2140',
  roleSubBorder: '#1a3a6e',
  rolePubsubBg: '#1f1440',
  rolePubsubBorder: '#3a1a6e',
  opsTileBg: '#0f1726',
  opsHintText: '#9ca7ba',
  hudBg: '#08111d',
  hudBg2: '#060b14',
  incidentBg: '#0d1524',
  incidentBg2: '#080d17',
  navBg2: '#0b1220',
  topoOverflowBorder: '#3a4356',
  topoChipBorder: '#2b3648',
  resizeHandle: '#3d444d',
  bannerLiveBg: '#0d2818',
  routeOrange: '#f0883e',
  hudLabel: '#dbe4ee',       // HUD 踏板标签/姿态读数（hud 波 R5 对比锁定色，合并登记）
};

/* ── Canvas HUD 调色板（HmiPanel/MinimapHUD 2D canvas 专用，不生成 CSS 变量；
 * 与 UI 同源定义，禁止在组件里抄 RGB/hex 副本）── */
export const HUD = {
  minimapBg: UI.minimapBg,
  minimapRoad: '#253246',
  minimapRoadEdge: '#44546d',
  minimapRoadDivider: '#8392aa',
  minimapNpcVehicle: '#f7a825',
  minimapNpcOther: '#a0b4c8',
  minimapEgoHead: '#5cff7a',
  mapProjRoad: '#151b26',
  mapProjEdge: '#8a94a6',
  mapProjDivider: '#d6d9df',
  mapProjCenter: '#f2c94c',
};

/** token hex + alpha → rgba() 字符串（canvas fillStyle 用，避免抄 RGB 副本）。 */
export function tokenRgba(hex, alpha) {
  const n = parseInt(String(hex).replace('#', ''), 16);
  return `rgba(${(n >> 16) & 255},${(n >> 8) & 255},${n & 255},${alpha})`;
}

/* ── 新鲜度五态色（F0-C3 口径：live 绿 / stale 琥珀 / disconnected 红 /
 * unknown 灰 / demo 紫；offline 与 disconnected 同红）── */
export const STATE = {
  live: UI.success,
  stale: UI.warn,
  disconnected: UI.danger,
  unknown: UI.textDim,
  demo: UI.violet,
  offline: UI.danger,
};

/* ── 拓扑七层阶段色（F1-C1 布局的列色，未分组灰）── */
export const STAGE = {
  sim: UI.accent,
  perception: UI.cyan,
  fusion: UI.teal,
  prediction: UI.violet,
  decision: UI.warn,
  control: UI.pink,
  platform: UI.textDim,
  unknown: UI.textMuted,
};

/* ── 字阶与字体栈（数据面板必须 tabular-nums，数字不跳动）── */
export const FONT = {
  xs: '11px', sm: '12px', md: '13px', lg: '16px', xl: '20px',
  family: "-apple-system,BlinkMacSystemFont,'Segoe UI','PingFang SC','Hiragino Sans GB','Microsoft YaHei','Helvetica Neue',Helvetica,Arial,sans-serif",
  familyMono: "'JetBrains Mono',ui-monospace,monospace",
  numeric: 'font-variant-numeric: tabular-nums',
};

/* ── 间距（4 的倍数）── */
export const SPACE = { s1: '4px', s2: '8px', s3: '12px', s4: '16px', s5: '20px', s6: '24px' };

/* ── 圆角 ── */
export const RADIUS = { sm: '6px', md: '10px', lg: '12px', pill: '999px' };

/* ── 阴影分级 ── */
export const SHADOW = {
  card: '0 2px 8px rgba(0,0,0,.4)',
  popover: '0 18px 48px rgba(0,0,0,.55)',
};

/* ── 壳层布局尺寸（F0-C1/F0-C2：侧栏展开/窄栏/抽屉与主区留白）── */
export const LAYOUT = {
  sidebarWidth: '288px',
  sidebarRailWidth: '64px',
  sidebarDrawerWidth: 'min(320px,88vw)',
  mainPadding: '18px 20px',
  mainPaddingSmall: '12px',
  navHeight: '52px',
};

/* ── 响应式断点（px 数值；CSS 媒体查询不能读 var()，由契约测试
 * 校验 style.css/hmi.css 里的媒体查询数值与本表一致，防漂移）── */
export const BREAKPOINTS = {
  observeWide: 1400,  // ≤1400 图层条/小地图避让（observe F1-C5）
  observeMid: 1280,   // ≤1280 横幅/小地图下移（observe F1-C5）
  drawer: 1100,   // ≤1100 侧栏抽屉化（900×700 小窗主区全宽，D7）
  compact: 900,   // ≤900 行/图表纵排、拓扑定高
  hudNarrow: 1180,   // ≤1180 HUD 次要芯片让位（hud 波 F1-C3）
  hudCompact: 860,
  hmiSingle: 640,
  phone: 500,
  phoneSmall: 420,   // ≤420 HMI/HUD 极窄收紧（hud 波 F1-C3/C4）
  shortViewport: 860,
};

/* ── CSS 变量生成（唯一生成路径，generate-tokens-css.mjs 落盘）── */
function _kebab(key) {
  return key.replace(/([a-z0-9])([A-Z])/g, '$1-$2').toLowerCase();
}
export function cssVariables() {
  const lines = [
    '/* GENERATED from js/vis/theme/tokens.js — DO NOT EDIT.',
    ' * Regenerate: node tools/flowboard/js/vis/theme/generate-tokens-css.mjs */',
    ':root{',
  ];
  const emit = (prefix, obj, skip) => {
    for (const [k, v] of Object.entries(obj)) {
      if (skip && skip.includes(k)) continue;
      lines.push(`  --${prefix}${_kebab(k)}:${v};`);
    }
  };
  emit('', UI);
  /* STATE/STAGE/BREAKPOINTS 是 JS 侧 token（canvas/SVG/媒体契约消费），
   * 不生成 CSS 变量：媒体查询读不了 var()，生成了也是死 token（R1 清理）。 */
  emit('font-', FONT, ['numeric']);
  for (const [k, v] of Object.entries(SPACE)) lines.push(`  --space-${k.slice(1)}:${v};`);
  emit('radius-', RADIUS);
  emit('shadow-', SHADOW);
  emit('', LAYOUT);
  lines.push('}');
  return lines.join('\n') + '\n';
}
