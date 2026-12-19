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
  pier: 0x6b6b6b,         // 桥墩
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

/* ── 仪表盘 UI 调色板（CSS 字符串，与 css/style.css :root 变量一一对应）── */
export const UI = {
  bg: '#0d1117',          // 页面底
  bgRaised: '#11161d',    // 卡片/弹层面板
  bgInset: '#0a0d14',     // 画布/输入框凹陷区
  border: '#30363d',      // 常规边框
  borderSoft: '#252d3a',  // 弱边框
  text: '#c9d1d9',        // 正文
  textBright: '#f0f6fc',  // 标题/强调
  textDim: '#8b949e',     // 次要
  textFaint: '#484f58',   // 占位/禁用
  accent: '#58a6ff',      // 主色（科技蓝）
  success: '#3fb950',
  warn: '#d29922',
  danger: '#f85149',
  violet: '#bc8cff',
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
