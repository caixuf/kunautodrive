/**
 * WorldDiag.js — 世界模型诊断徽标纯模型（V-C7 R3）
 * 输入各诊断面状态，输出徽标短文案 + 中文详情行。纯函数无 DOM，
 * main.js 只负责渲染与点击展开，单测直接断言文案口径。
 * 详情必须可达：徽标可点击/键盘展开（旧版只有 title 悬停，
 * 触屏与小窗下详情不可达，且详情是英文代码无释义）。
 */

const FETCH_CODE_ZH = {
  FETCH_TIMEOUT: '权威布局拉取超时，当前用本地编译布局兜底，冷却后自动重试',
  FETCH_FAILED: '权威布局拉取失败（网络错误），当前用本地编译布局兜底，冷却后自动重试',
  INVALID_LAYOUT: '权威布局校验未通过（指纹不一致或核心数据缺失），已拒绝上图并用本地编译兜底',
  HASH_MISMATCH: '权威布局指纹与当前场景不一致，已拒绝上图并用本地编译兜底',
};

export function fetchErrorZh(code) {
  if (FETCH_CODE_ZH[code]) return FETCH_CODE_ZH[code];
  if (typeof code === 'string' && code.startsWith('HTTP_')) {
    return '权威布局接口返回 ' + code.slice(5) + '，当前用本地编译布局兜底，冷却后自动重试';
  }
  return '权威布局拉取异常（' + String(code || '未知') + '），当前用本地编译布局兜底';
}

/**
 * @param {object} input
 * @param {object|null} input.diagnostics layout.diagnostics {warnings[], dropped{}}
 * @param {object|null} input.fetchError 权威 layout 拉取错误（已按 hash 过滤）
 * @param {object|null} input.mapError MapData 拉取/构建错误
 * @param {number} input.rejectedRecent 近窗口拒绝坏样本数
 * @param {object|null} input.worker getWorkerBridgeState()
 * @param {number} input.droppedEntities Worker 审计丢弃实体数（最近审计）
 * @returns {{text:string, details:string[]}} text 为空表示无异常不显示
 */
export function buildWorldDiagModel(input = {}) {
  const diag = input.diagnostics || null;
  const dropped = (diag && diag.dropped) || {};
  const droppedTotal = (dropped.edges || 0) + (dropped.customProps || 0) +
    (dropped.excludeZones || 0);
  const warnings = (diag && Array.isArray(diag.warnings)) ? diag.warnings : [];
  const fetchErr = input.fetchError || null;
  const mapErr = input.mapError || null;
  const rejected = Number.isFinite(input.rejectedRecent) ? input.rejectedRecent : 0;
  const worker = input.worker || {};
  const droppedEntities = Number.isFinite(input.droppedEntities)
    ? input.droppedEntities : 0;

  const parts = [];
  const details = [];
  if (droppedTotal > 0) {
    parts.push('丢弃 边' + (dropped.edges || 0) + '/道具' +
      (dropped.customProps || 0) + '/排除区' + (dropped.excludeZones || 0));
    details.push('世界编译丢弃了无效输入：边 ' + (dropped.edges || 0) +
      '、道具 ' + (dropped.customProps || 0) + '、排除区 ' +
      (dropped.excludeZones || 0) + '（坐标/配置无效，未落到原点冒充）');
  }
  if (warnings.length) {
    parts.push('警告' + warnings.length);
    for (const w of warnings.slice(0, 8)) details.push('编译警告：' + w);
    if (warnings.length > 8) details.push('…其余 ' + (warnings.length - 8) + ' 条警告略');
  }
  if (fetchErr) {
    parts.push('权威布局拉取失败 ' + fetchErr.code);
    details.push(fetchErrorZh(fetchErr.code) +
      (fetchErr.message ? '（' + fetchErr.message + '）' : ''));
  }
  if (mapErr) {
    parts.push('地图数据拉取失败 ' + mapErr.code);
    details.push('权威地图（车道/路口）拉取或构建失败（' + mapErr.code +
      '），当前用启发式兜底，冷却后自动重试' +
      (mapErr.message ? '：' + mapErr.message : ''));
  }
  if (rejected > 0) {
    parts.push('近30秒拒绝坏样本' + rejected);
    details.push('近 30 秒拒绝了 ' + rejected +
      ' 个非有限位姿样本（坏帧未喂入，车辆保持最后已知位置；窗口过后自动清零）');
  }
  if (droppedEntities > 0) {
    parts.push('丢弃重复/无效实体' + droppedEntities);
    details.push('最近拓扑审计丢弃 ' + droppedEntities +
      ' 个重复或无效实体（同类型同 id 去重、自车与空条目不入实体表）');
  }
  if (worker.mode === 'sync-degraded') {
    parts.push('Worker降级同步');
    details.push('拓扑 Worker 已熔断降级为同步处理（结果口径不变），冷却后半开重试' +
      (worker.degradedReason ? '：' + worker.degradedReason : ''));
  } else if (worker.mode === 'sync-unsupported') {
    parts.push('Worker不支持·同步');
    details.push('当前浏览器环境不支持 Web Worker，拓扑处理走同步路径（结果口径不变）');
  } else if (worker.recovering) {
    parts.push('Worker恢复验证中');
    details.push('拓扑 Worker 已半开拉起，等待首个成功响应确认恢复' +
      (worker.degradedReason ? '（此前降级：' + worker.degradedReason + '）' : ''));
  }
  return {
    text: parts.length ? '世界模型降级 · ' + parts.join(' · ') : '',
    details,
  };
}
