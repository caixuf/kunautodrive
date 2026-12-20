/**
 * EgoFeed.js — ego 喂入 DeadReckon 的决策纯函数（V-C7 R3 抽出）
 * app.js sync2DTarget 原内联逻辑抽到此处单测：x/y/speed/heading
 * 严格有限才喂；坏帧走 reject（调用方经 updateDeadReckon 拒绝
 * 路径计数、锚点不动）；ego 缺失时 vehicle-only 全有限才喂，
 * heading 由 GPS 历史推导。null/true/数字串一律不落原点。
 */

import { headingBetweenPoints } from "../math/Coord.js";

function _finite(v) { return typeof v === 'number' && Number.isFinite(v); }

/**
 * @param {object} topoData 拓扑帧 {metrics:{scene, vehicle}}
 * @param {object} ctx {lastHeading, gpsHistory[]} gpsHistory 会被
 *   vehicle-only 分支追加（与旧 app.js 行为一致，上限 60）
 * @returns {{action:'feed'|'reject'|'none', x?,y?,speed?,heading?,
 *   vx?,vy?,yawRate?,dataTs?}}
 */
export function decideEgoFeed(topoData, ctx = {}) {
  const m = (topoData && topoData.metrics) || {};
  const scn = m.scene;
  const v = m.vehicle || {};
  if (scn && scn.ego && typeof scn.ego === 'object') {
    const egoSpeed = _finite(scn.ego.speed) ? scn.ego.speed
      : (_finite(v.speed) ? v.speed : null);
    if (!_finite(scn.ego.x) || !_finite(scn.ego.y) ||
        !_finite(scn.ego.heading) || egoSpeed === null) {
      return { action: 'reject', x: scn.ego.x, y: scn.ego.y,
               speed: egoSpeed, heading: scn.ego.heading };
    }
    return {
      action: 'feed',
      x: scn.ego.x, y: scn.ego.y, speed: egoSpeed, heading: scn.ego.heading,
      vx: _finite(scn.ego.vx) ? scn.ego.vx : undefined,
      vy: _finite(scn.ego.vy) ? scn.ego.vy : undefined,
      yawRate: _finite(scn.ego.yaw_rate) ? scn.ego.yaw_rate : undefined,
      dataTs: (_finite(scn.t_us) && scn.t_us > 0) ? scn.t_us / 1e6 : undefined,
    };
  }
  if (_finite(v.x) && _finite(v.y) && _finite(v.speed)) {
    let heading = ctx.lastHeading;
    const history = Array.isArray(ctx.gpsHistory) ? ctx.gpsHistory : null;
    if (history) {
      history.push({ x: v.x, z: v.y * 5 });
      if (history.length > 60) history.shift();
      if (history.length > 1) {
        const l = history[history.length - 1];
        const p = history[history.length - 2];
        heading = headingBetweenPoints(p.z, p.x, l.z, l.x); // 等价旧 atan2(dx,dz)，走 Coord 统一口径
      }
    }
    if (_finite(heading)) {
      return { action: 'feed', x: v.x, y: v.y, speed: v.speed, heading };
    }
  }
  return { action: 'none' };
}
