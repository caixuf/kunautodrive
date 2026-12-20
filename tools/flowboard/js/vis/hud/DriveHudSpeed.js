/**
 * DriveHudSpeed.js — HUD 速度呈现口径纯函数（V-C7 R3，R4 负小值修正）
 * 负速（倒车）口径：km/h 与 m/s 同为带符号值并标注「倒车」，
 * 速度条按绝对值填充。旧版 km/h 钳 0、m/s 显负数，同一速度
 * 两处自相矛盾（0 km/h 却 -1.9 m/s）。
 * stale/disconnected/unknown 显最后已知帧真值速度 +「最后已知」
 * （R5：不显死推算衰减值、不编 0.5 下限；无最后已知显 —）。
 *
 * R4 负小值：|v| < 0.05 m/s（m/s 一位小数显示分辨率以下）归一
 * 为 0——旧版 -0.04 显「0 km/h / -0.0 m/s」带负号的零、且不标
 * 倒车，-0.06 显「0 km/h / -0.1 m/s · 倒车」，小负值三处口径
 * 打架。归一后 -0.0 永不出现，倒车标注与 m/s 显示值同阈值。
 */

export const HUD_SPEED_ZERO_EPS_MS = 0.05;

export function formatHudSpeed(dispSpeed, stale) {
  if (dispSpeed === null || dispSpeed === undefined ||
      typeof dispSpeed !== 'number' || !Number.isFinite(dispSpeed)) {
    // 无最后已知速度（R5）：stale 显 — 并标注，不编 0/0.5 下限。
    return stale
      ? { kmhText: '—', msText: '— m/s · 最后已知' }
      : { kmhText: '--', msText: '-- m/s' };
  }
  const v = Math.abs(dispSpeed) < HUD_SPEED_ZERO_EPS_MS ? 0 : dispSpeed;
  const kmh = v * 3.6;
  const kmhRounded = Math.round(kmh);
  const kmhText = String(kmhRounded === 0 ? 0 : kmhRounded);
  let msText = v.toFixed(1) + ' m/s';
  if (v <= -HUD_SPEED_ZERO_EPS_MS) msText += ' · 倒车';
  if (stale) msText += ' · 最后已知';
  return { kmhText, msText };
}

/** 速度条填充比例 [0,1]：按绝对速度，倒车同样有填充。 */
export function speedFillFraction(dispSpeed, cruiseSpeed) {
  const disp = Number.isFinite(dispSpeed) ? Math.abs(dispSpeed) : 0;
  const cruise = Number.isFinite(cruiseSpeed) ? Math.abs(cruiseSpeed) : 0;
  const scale = Math.max(cruise, disp, 1) * 1.15;
  return Math.max(0, Math.min(1, disp / scale));
}
