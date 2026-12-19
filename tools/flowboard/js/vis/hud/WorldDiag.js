/**
 * WorldDiag.js — 世界模型诊断徽标纯模型（V-C7 R3，R4 文案/时效修正）
 * 输入各诊断面状态，输出徽标短文案 + 中文详情行。纯函数无 DOM，
 * main.js 只负责渲染与点击展开，单测直接断言文案口径。
 * 详情必须可达：徽标可点击/键盘展开（旧版只有 title 悬停，
 * 触屏与小窗下详情不可达，且详情是英文代码无释义）。
 *
 * R4 口径：
 * - 短文案按失败性质准确表述：校验拒绝（INVALID_LAYOUT）不许写成
 *   「拉取失败」——拉取成功但内容被拒上图与网络失败是两回事，
 *   误报会把排查方向带偏。英文代码只进详情作对账标记，短文案
 *   与详情主体全中文；原始英文 message（Failed to fetch 等）不
 *   直出，映射成中文或省略。
 * - Worker 审计丢弃实体数带时效窗口：审计结果超过窗口未复审，
 *   计数不再上徽标（旧版最近一次审计的计数永久常驻，实体早已
 *   恢复正常徽标还挂着）。复审由 TopologyAudit 调度器保证数据
 *   流动时周期重审；数据停流时计数过期清零而非假报。
 */

/* 详情行控制在一行可读长（R5）：小窗组合态详情封顶可低至
 * 35px，一行中文（≤约 32 字）全文可读；长释义靠短文案+
 * 代码对账，不靠详情段落。 */
const FETCH_CODE_ZH = {
  FETCH_TIMEOUT: '权威布局拉取超时，本地兜底，冷却后重试',
  FETCH_FAILED: '权威布局拉取失败，本地兜底，冷却后重试',
  INVALID_LAYOUT: '权威布局校验未通过，已拒绝上图，本地兜底',
  HASH_MISMATCH: '权威布局指纹不一致，已拒绝上图，本地兜底',
  HTTP_501: '静态服务未实现布局接口，本地兜底，接后端后恢复',
};

/* 短文案（徽标一行）：按性质区分拉取失败 / 超时 / 校验拒绝。 */
const FETCH_SHORT_ZH = {
  FETCH_TIMEOUT: '权威布局拉取超时·本地兜底',
  FETCH_FAILED: '权威布局拉取失败·本地兜底',
  INVALID_LAYOUT: '权威布局校验未通过·已拒绝上图',
  HASH_MISMATCH: '权威布局指纹不一致·已拒绝上图',
  HTTP_501: '静态服务无布局接口 501·本地兜底',
};

export function fetchErrorZh(code) {
  if (FETCH_CODE_ZH[code]) return FETCH_CODE_ZH[code];
  if (typeof code === 'string' && code.startsWith('HTTP_')) {
    return '权威布局接口返回 ' + code.slice(5) + '，本地兜底，冷却后重试';
  }
  return '权威布局拉取异常，当前用本地编译布局兜底';
}

export function fetchErrorShortZh(code) {
  if (FETCH_SHORT_ZH[code]) return FETCH_SHORT_ZH[code];
  if (typeof code === 'string' && code.startsWith('HTTP_')) {
    return '权威布局接口异常 ' + code.slice(5) + '·本地兜底';
  }
  return '权威布局异常·本地兜底';
}

const MAP_CODE_ZH = {
  FETCH_TIMEOUT: '权威地图拉取超时，启发式兜底，冷却后重试',
  FETCH_FAILED: '权威地图拉取失败，启发式兜底，冷却后重试',
  FETCH_UNSUPPORTED: '环境不支持网络拉取，权威地图不可用，启发式兜底',
  INVALID_MAP: '权威地图数据无效，启发式兜底，冷却后重试',
  BUILD_FAILED: '权威地图构建失败，启发式兜底，冷却后重试',
  HTTP_501: '静态服务未实现地图接口，启发式兜底，接后端后恢复',
};
const MAP_SHORT_ZH = {
  FETCH_TIMEOUT: '地图拉取超时·启发式兜底',
  FETCH_FAILED: '地图拉取失败·启发式兜底',
  FETCH_UNSUPPORTED: '地图拉取不支持·启发式兜底',
  INVALID_MAP: '地图数据无效·启发式兜底',
  BUILD_FAILED: '地图构建失败·启发式兜底',
  HTTP_501: '静态服务无地图接口 501·启发式兜底',
};
export function mapErrorZh(code) {
  if (MAP_CODE_ZH[code]) return MAP_CODE_ZH[code];
  if (typeof code === 'string' && code.startsWith('HTTP_')) {
    return '权威地图接口返回 ' + code.slice(5) + '，启发式兜底，冷却后重试';
  }
  return '权威地图异常，当前用启发式兜底，冷却后自动重试';
}
export function mapErrorShortZh(code) {
  if (MAP_SHORT_ZH[code]) return MAP_SHORT_ZH[code];
  if (typeof code === 'string' && code.startsWith('HTTP_')) {
    return '地图接口异常 ' + code.slice(5) + '·启发式兜底';
  }
  return '地图异常·启发式兜底';
}

/* Worker 降级原因代码 → 中文（degradedReason 形如
 * 'WORKER_TIMEOUT: Worker topology request timed out…'，英文尾巴
 * 不直出，只译代码部分）。 */
const WORKER_REASON_ZH = {
  WORKER_TIMEOUT: '拓扑处理超时',
  WORKER_ERROR: '拓扑 Worker 出错',
  WORKER_POST_FAILED: '拓扑载荷投递失败',
  WORKER_INIT_FAILED: '拓扑 Worker 拉起失败',
  WORKER_TERMINATED: '拓扑 Worker 已终止',
};
export function workerReasonZh(reason) {
  if (!reason) return '';
  const code = String(reason).split(':')[0].trim();
  return WORKER_REASON_ZH[code] || '拓扑处理异常';
}

/* 原始 message 是否可直出：含中文才直出（编译警告/校验原因多为
 * 中文）；纯英文（Failed to fetch / hash mismatch）省略，详情
 * 主体已用中文说明性质，代码作对账标记保留。 */
function _zhMessage(message) {
  const s = String(message || '').trim();
  if (!s) return '';
  return /[\u4e00-\u9fff]/.test(s) ? s : '';
}

/** Worker 审计丢弃计数时效窗口：超过未复审不再上徽标。 */
export const DROPPED_ENTITIES_WINDOW_MS = 30000;

/**
 * @param {object} input
 * @param {object|null} input.diagnostics layout.diagnostics {warnings[], dropped{}}
 * @param {object|null} input.fetchError 权威 layout 拉取错误（已按 hash 过滤）
 * @param {object|null} input.mapError MapData 拉取/构建错误（已按当前 map 过滤）
 * @param {number} input.rejectedRecent 近窗口拒绝坏样本数
 * @param {object|null} input.worker getWorkerBridgeState()
 * @param {number} input.droppedEntities Worker 审计丢弃实体数（最近审计）
 * @param {number} [input.droppedEntitiesAgeMs] 最近审计距今 ms；
 *   缺省视为新鲜（旧调用方兼容），超过窗口计数不上徽标。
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
  const auditAge = Number.isFinite(input.droppedEntitiesAgeMs)
    ? input.droppedEntitiesAgeMs : 0;
  const droppedEntities = (Number.isFinite(input.droppedEntities) &&
      auditAge <= DROPPED_ENTITIES_WINDOW_MS)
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
    parts.push(fetchErrorShortZh(fetchErr.code));
    const zh = _zhMessage(fetchErr.message);
    details.push(fetchErrorZh(fetchErr.code) +
      (zh ? '（' + zh + '）' : '') +
      '（代码 ' + String(fetchErr.code || '未知') + '）');
  }
  if (mapErr) {
    parts.push(mapErrorShortZh(mapErr.code));
    const zh = _zhMessage(mapErr.message);
    details.push(mapErrorZh(mapErr.code) +
      (zh ? '（' + zh + '）' : '') +
      '（代码 ' + String(mapErr.code || '未知') + '）');
  }
  if (rejected > 0) {
    parts.push('近30秒拒绝坏样本' + rejected);
    details.push('近 30 秒拒绝了 ' + rejected +
      ' 个非有限位姿样本（坏帧未喂入，车辆保持最后已知位置；窗口过后自动清零）');
  }
  if (droppedEntities > 0) {
    parts.push('丢弃重复/无效实体' + droppedEntities);
    details.push('最近拓扑审计（' + Math.max(0, Math.round(auditAge / 1000)) +
      ' 秒前）丢弃 ' + droppedEntities +
      ' 个重复或无效实体（同类型同 id 去重、自车与空条目不入实体表；' +
      '审计周期复审，超过 ' + (DROPPED_ENTITIES_WINDOW_MS / 1000) +
      ' 秒未复审自动清零）');
  }
  if (worker.mode === 'sync-degraded') {
    parts.push('Worker降级同步');
    details.push('拓扑 Worker 已熔断降级为同步处理（结果口径不变），冷却后半开重试' +
      (worker.degradedReason ? '：' + workerReasonZh(worker.degradedReason) : ''));
  } else if (worker.mode === 'sync-unsupported') {
    parts.push('Worker不支持·同步');
    details.push('当前浏览器环境不支持 Web Worker，拓扑处理走同步路径（结果口径不变）');
  } else if (worker.recovering) {
    parts.push('Worker恢复验证中');
    details.push('拓扑 Worker 已半开拉起，等待首个成功响应确认恢复' +
      (worker.degradedReason ? '（此前降级：' + workerReasonZh(worker.degradedReason) + '）' : ''));
  }
  return {
    text: parts.length ? '世界模型降级 · ' + parts.join(' · ') : '',
    details,
  };
}

/** 徽标按钮文案：展开箭头与展开态同源派生（R4 箭头同步断言面）。
 * 收起显「▸ 详情」，展开显「▾ 收起」，点击后必须立即重渲染，
 * 不许等模型文本变化才更新箭头（旧版点击只切详情显隐，箭头
 * 停在收起态与实际展开态不一致）。 */
export function worldDiagBadgeLabel(text, expanded, scrollable) {
  if (!text) return '';
  if (!expanded) return text + ' ▸ 详情';
  /* 详情封顶截断时徽标本身带滚动 affordance（R5）：小窗
   * 预算不足以再放提示行时，用户仍知道详情可滚动看全文。 */
  return text + (scrollable ? ' ▾ 收起 · 详情可滚动' : ' ▾ 收起');
}
