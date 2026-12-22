/**
 * BridgeDims.js — 高架箱梁/桥墩真实比例单一真相源（2026-12-22 观感重做）
 *
 * 背景：旧公式三处各写一份且全是"玩具比例"——主线梁高被钳在 1.6m
 * （真实 30-35m 标准跨梁高 2.0m、高跨比约 1/15）、底板宽 = 总宽×0.62
 * 使主线悬臂长达 ~6.3m（真实悬臂 1.75-4.0m，25m 桥宽底板约 17m）、
 * 墩柱上口直径仅 ~0.85m（真实主线柱 1.5-1.7m）。细节单看都对、
 * 拼在一起比例全错，根源就在这里。现全部收敛到本模块：
 * RoadView.bridgeDeckGeo（箱梁截面）、ConnectorView（墩/盖梁/支座落位）、
 * WorldCompiler（权威 piers 尺寸）必须同源，禁止再抄公式。
 *
 * 真实尺寸依据（调研锚点）：
 *   - 杭州留石/徐州迎宾高架：标准跨 30-35m、梁高 2.0m、桥宽 25m
 *     双向六车道、悬臂 1.75-4.0m、顶板 0.25m、墩柱 1.7×1.5m、
 *     承台厚 2.5m（大半埋地，露出 0.5-1.0m）；
 *   - JTG D81 SA 级防撞护栏：高 1.0m、底宽 ≥0.43m；
 *   - 盆式支座：高 0.115m、平面约 0.52-0.62m，垫石略大，
 *     支座+垫石总高约 0.25m；
 *   - 伸缩缝联长 84-134m、80/120 型缝宽约 0.08-0.12m；
 *   - 泄水管直径 ≥150mm。
 *
 * 入参 hw = 车道组半宽（不含路肩），与 RoadAxis.halfWidth 同口径。
 */

const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));
/* 主线锚点 hw=10（六车道半宽 10.5 附近）↔ 匝道锚点 hw=3.5（双车道匝道），
 * 中间线性插值，两端钳制——宽幅并线段（hw=14）与单车道匝道（hw=1.75）
 * 都不外推成怪物比例。 */
const lerpByHw = (hw, atRamp, atMain) =>
  atRamp + (atMain - atRamp) * clamp((hw - 3.5) / 6.5, 0, 1);

/** 路肩+墙外余量：totalW = hw + SHOULDER_W(0.6) + 0.35，与旧口径一致，
 *  墙外立面位置不变（灯杆墙顶立杆 offset=hw+0.83 仍落在压顶上）。 */
export const BRIDGE_EDGE_MARGIN = 0.95;
/** 翼缘根部厚度（顶板 0.25 + 铺装）：悬臂底面距桥面高程。 */
export const FLANGE_DEPTH = 0.28;
/** 支座+垫石总高（盆式支座 0.115 + 垫石约 0.13）。 */
export const BEARING_STACK_H = 0.25;
/** 标准跨径（墩距）：国内城市高架 30m 标准跨。 */
export const PIER_SPAN_M = 30;

/**
 * 箱梁截面尺寸。返回半宽口径：
 *   totalW    桥面半宽（含路肩与墙外余量）
 *   bottomW   底板半宽 = totalW - 悬臂
 *   cantilever 悬臂长（钳 1.75-3.5m）
 *   deckDepth 梁高（桥面高程 → 梁底）：匝道 1.6m、主线 2.0m
 */
export function bridgeDims(hw) {
  const h = Math.max(0.4, Number(hw) || 0);
  const totalW = h + BRIDGE_EDGE_MARGIN;
  const cantilever = lerpByHw(h, 1.75, 3.5);
  /* lane_taper 楔形鼻端 hw 很小时底板不得宽过桥面、也不得为负。 */
  const bottomW = clamp(totalW - cantilever, 0.6, totalW - 0.3);
  const deckDepth = lerpByHw(h, 1.6, 2.0);
  return { hw: h, totalW, bottomW, cantilever: totalW - bottomW, deckDepth };
}

/**
 * 桥墩尺寸（与 bridgeDims 同 hw 口径）：
 *   columnDia 墩柱直径：匝道独柱 1.3m、主线双柱 1.6m（上下基本等径）
 *   capH/capW 盖梁高/宽：高约为宽 0.75-0.85 倍，匝道 1.25/1.8、
 *             主线 1.55/2.1（旧值 0.85/1.5 是贴在梁底的薄板）
 *   capLen    盖梁长：收到 底板宽-0.6，端部在腹板内侧收头，
 *             不再靠"压低盖梁躲箱梁"（支座栈高已把盖梁顶压到梁底下）
 *   colOffset 双柱柱距半宽（主线 hw×0.52，柱在底板投影内）
 */
export function pierDims(hw) {
  const { bottomW } = bridgeDims(hw);
  return {
    columnDia: lerpByHw(hw, 1.3, 1.6),
    capH: lerpByHw(hw, 1.25, 1.55),
    capW: lerpByHw(hw, 1.8, 2.1),
    capLen: Math.max(2.6, bottomW * 2 - 0.6),
    colOffset: Math.max(0, Number(hw) || 0) * 0.52,
    bearingH: BEARING_STACK_H,
  };
}
