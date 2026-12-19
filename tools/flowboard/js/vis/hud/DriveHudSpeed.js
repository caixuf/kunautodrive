/**
 * DriveHudSpeed.js — HUD 速度呈现口径纯函数（V-C7 R3）
 * 负速（倒车）口径：km/h 与 m/s 同为带符号值并标注「倒车」，
 * 速度条按绝对值填充。旧版 km/h 钳 0、m/s 显负数，同一速度
 * 两处自相矛盾（0 km/h 却 -1.9 m/s）。
 * stale/disconnected/unknown 显衰减显示速度 +「最后已知」，
 * 与 ego 标签同口径（导演冻结衰减的 smoothSpeed）。
 */

export function formatHudSpeed(dispSpeed, stale) {
  if (dispSpeed === null || dispSpeed === undefined ||
      typeof dispSpeed !== 'number' || !Number.isFinite(dispSpeed)) {
    return { kmhText: '--', msText: '-- m/s' };
  }
  const kmh = dispSpeed * 3.6;
  /* -0 归一：-0.04 m/s 显「-0 km/h」是噪声，归到 0。 */
  const kmhText = String(Math.round(kmh) === 0 ? 0 : Math.round(kmh));
  let msText = dispSpeed.toFixed(1) + ' m/s';
  if (dispSpeed < -0.05) msText += ' · 倒车';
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
