// ═══════════════════════════════════════════════════════════════
// F3 运维 / F4 性能 — 纯逻辑层（不碰 DOM，node 可测）
// 校验、确认门文案、性能去重/默认选中、新鲜度徽标、焦点陷阱下标、
// HTML 转义单处实现（app.js 本刀触及的 innerHTML 全部走这里，
// 能用 textContent 的地方仍优先 textContent）。
// ═══════════════════════════════════════════════════════════════

/* 后端字符串（进程名/话题名/模型名/日志）拼 innerHTML 前统一转义；
 * 节点名可含引号与 <img onerror> 类载荷。 */
export function escapeHtml(v) {
  return String(v == null ? '' : v)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

/* ── 新鲜度徽标（与 F0-C3 五态同口径：live 绿 / stale 琥珀 /
 * disconnected 红 / unknown 灰 / demo 紫，互不借色）── */
export function freshnessBadge(state, ageText) {
  switch (state) {
    case 'live': return { text: '实时数据', cls: 'freshness-live' };
    case 'stale': return { text: '数据陈旧' + (ageText ? ' ' + ageText : '') + ' · 以下为最后已知值', cls: 'freshness-stale' };
    case 'disconnected': return { text: '连接断开 · 以下为最后已知值', cls: 'freshness-disconnected' };
    case 'demo': return { text: '演示数据，非实时链路', cls: 'freshness-demo' };
    default: return { text: '新鲜度校验中 · 以下为最后已知值', cls: 'freshness-unknown' };
  }
}

/* 性能时序只在 live/demo 时追加采样：stale/disconnected/unknown 时
 * 载荷是冻结的最后已知值，继续追加会画出一条假装实时的平线。 */
export function perfShouldSample(state) {
  return state === 'live' || state === 'demo';
}

/* ── 性能列表去重 ──
 * 根因口径（基线图 + 实测 API）：同名两行是后端真报两个不同 pid
 * （如 flowmond pid A 9MB/18 线程 + pid B 0MB/0 线程），不是前端
 * 重复渲染——前端按 pid 键控。故只合并「同 pid/tid 重复上报」
 * （保留 CPU 最高一条，记 dupCount），同名不同 pid 全部保留并
 * 靠 PID 区分；rss=0 且线程数=0 的进程条目标记 suspect（疑似
 * 残留条目），明示不隐藏。无有效 pid/tid 的条目丢弃并计数。 */
export function dedupePerfItems(kind, items) {
  var byKey = new Map();
  var dropped = 0;
  (Array.isArray(items) ? items : []).forEach(function (it) {
    if (!it || typeof it !== 'object') { dropped += 1; return; }
    var key = kind === 'proc' ? it.pid : it.tid;
    if (typeof key !== 'number' || !isFinite(key) || key <= 0 || Math.floor(key) !== key) { dropped += 1; return; }
    // 数值字段校验：cpu/rss/线程数出现时必须是非负有限数，
    // 字符串/NaN/负数条目丢弃计数，不画假 0
    // R4：数值 null/缺失同样丢弃计数，绝不明示画 0；合并条目字段
    // 齐全才不自相矛盾（进程须 cpu/rss/线程数，线程须 cpu）。
    var reqNum = kind === 'proc' ? ['cpu_pct', 'rss_kb', 'thread_count'] : ['cpu_pct'];
    var badNum = reqNum.some(function (f) {
      return typeof it[f] !== 'number' || !isFinite(it[f]) || it[f] < 0;
    }) || ['rss_kb', 'thread_count'].some(function (f) {
      return it[f] !== undefined &&
        (typeof it[f] !== 'number' || !isFinite(it[f]) || it[f] < 0);
    });
    if (badNum) { dropped += 1; return; }
    if (typeof it.name !== 'string' || !it.name) { dropped += 1; return; }
    if (it.state !== undefined && it.state !== null && typeof it.state !== 'string') { dropped += 1; return; }
    if (it.threads !== undefined && it.threads !== null && !Array.isArray(it.threads)) { dropped += 1; return; }
    var prev = byKey.get(key);
    if (!prev) {
      var copy = Object.assign({}, it, { _dupCount: 1 });
      copy._suspect = kind === 'proc' && !(it.rss_kb > 0) && !(it.thread_count > 0);
      byKey.set(key, copy);
    } else {
      prev._dupCount += 1;
      if ((it.cpu_pct || 0) > (prev.cpu_pct || 0)) {
        var dup = prev._dupCount;
        Object.assign(prev, it);
        prev._dupCount = dup;
        prev._suspect = kind === 'proc' && !(it.rss_kb > 0) && !(it.thread_count > 0);
      }
    }
  });
  return { items: Array.from(byKey.values()), dropped: dropped };
}

/* 默认选中：CPU 最高者（并列取先到）；空列表返回 null。
 * 详情区不再空置等点击。 */
export function pickDefaultPerf(kind, items) {
  var best = null;
  (items || []).forEach(function (it) {
    if (!best || (it.cpu_pct || 0) > (best.cpu_pct || 0)) best = it;
  });
  if (!best) return null;
  return kind === 'proc' ? best.pid : best.tid;
}

/* 线程所属进程：优先按 proc.threads[].tid 精确匹配（后端 procs
 * 带嵌套线程表），退回同名匹配；都找不到返回 null（内存显示 —，
 * 不拿同名进程的 RSS 冒充线程内存时必须标注参考）。 */
export function findThreadOwner(tid, threadName, procs) {
  var list = Array.isArray(procs) ? procs : [];
  var tidMatches = [];
  for (var i = 0; i < list.length; i++) {
    var ths = Array.isArray(list[i].threads) ? list[i].threads : [];
    for (var j = 0; j < ths.length; j++) {
      if (ths[j] && ths[j].tid === tid &&
          !tidMatches.some(function (m) { return m.pid === list[i].pid; })) {
        tidMatches.push(list[i]);
      }
    }
  }
  if (tidMatches.length === 1) return { proc: tidMatches[0], via: 'tid' };
  // 同一 tid 被多个进程认领（pid 复用/上报错乱）：判未知不冒认
  if (tidMatches.length > 1) return { proc: null, via: 'ambiguous', count: tidMatches.length };
  var same = list.filter(function (p) { return threadName && p.name === threadName; });
  if (same.length === 1) return { proc: same[0], via: 'name' };
  // 同名多条无法判定归属：判未知（调用方断点不画），不冒认第一条
  if (same.length > 1) return { proc: null, via: 'ambiguous', count: same.length };
  return null;
}

/* ── 表单校验 ──
 * 返回 { ok, errors: {fieldId: 文案}, values: 规范化值 }。
 * 可选整数字段留空 = null（用后端默认值），填了就必须是
 * 范围内整数——旧代码 parseInt('abc')=NaN 直接发给后端。 */
var NAME_RE = /^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$/;

function _optInt(raw, min, max, label, errors, id) {
  var s = String(raw == null ? '' : raw).trim();
  if (!s) return null;
  if (!/^-?\d+$/.test(s)) { errors[id] = label + '必须是整数'; return null; }
  var n = parseInt(s, 10);
  if (n < min || n > max) { errors[id] = label + '须在 ' + min + '–' + max + ' 之间'; return null; }
  return n;
}
function _reqInt(raw, min, max, label, errors, id) {
  var s = String(raw == null ? '' : raw).trim();
  if (!s) { errors[id] = label + '不能为空'; return null; }
  return _optInt(s, min, max, label, errors, id);
}

export function validateTrainingForm(v) {
  v = v || {};
  var errors = {};
  var backend = v.backend === 'tiny' ? 'tiny' : (v.backend === 'torch' ? 'torch' : '');
  if (!backend) errors['train-backend'] = '请选择推理后端';
  var name = String(v.name || '').trim();
  if (!name) errors['train-name'] = '模型名称不能为空';
  else if (!NAME_RE.test(name)) errors['train-name'] = '模型名称只能含字母/数字/._-，且以字母或数字开头（≤64 字符）';
  var initFrom = String(v.init_from || '').trim();
  if (backend === 'torch' && initFrom && !NAME_RE.test(initFrom)) {
    errors['train-init'] = '初始化模型名只能含字母/数字/._-（≤64 字符）';
  }
  if (backend === 'torch' && initFrom) {
    if (!Array.isArray(v.known_models) || !v.known_models.length) {
      errors['train-init'] = '模型列表为空或未知，无法校验初始化模型；请先刷新状态，或清空初始化模型从头训练';
    } else if (v.known_models.indexOf(initFrom) < 0) {
      errors['train-init'] = '初始化模型不在当前模型列表中，请刷新状态后重选';
    }
  }
  var values = {
    backend: backend,
    name: name,
    init_from: backend === 'torch' ? String(v.init_from || '').trim() : '',
    run_demo_seconds: _optInt(v.run_demo_seconds, 1, 3600, '演示运行秒数', errors, 'train-run-demo'),
    epochs: _optInt(v.epochs, 1, 10000, '训练轮数', errors, 'train-epochs'),
    hidden: _optInt(v.hidden, 8, 8192, '隐藏层大小', errors, 'train-hidden'),
  };
  return { ok: Object.keys(errors).length === 0, errors: errors, values: values };
}

export function validateOpsForm(action, v) {
  v = v || {};
  var errors = {};
  var values = {};
  if (action === 'bag_replay_start' || action === 'bag_info') {
    var path = String(v.path || '').trim();
    if (!path) errors['ops-bag-path'] = 'Bag 文件路径不能为空';
    else if (/[\u0000-\u001f\u007f]/.test(path)) errors['ops-bag-path'] = 'Bag 文件路径不能含控制字符';
    values.path = path;
  } else if (action === 'learning_eval_start') {
    var model = String(v.model || '').trim();
    if (!model) errors['ops-eval-model'] = '评估模型名不能为空';
    else if (!NAME_RE.test(model)) errors['ops-eval-model'] = '评估模型名只能含字母/数字/._-（≤64 字符）';
    values.model = model;
    values.duration = _reqInt(v.duration, 1, 3600, '评估时长(秒)', errors, 'ops-eval-duration');
    values.promote = !!v.promote;
  } else if (action === 'learning_full_start') {
    values.backend = v.backend === 'temporal' ? 'temporal' : (v.backend === 'tiny' ? 'tiny' : '');
    if (!values.backend) errors['ops-loop-backend'] = '请选择全流程后端';
    values.collect = _reqInt(v.collect, 1, 3600, '全流程采集时长(秒)', errors, 'ops-loop-collect');
    var name = String(v.name || '').trim();
    if (name && !NAME_RE.test(name)) errors['ops-loop-name'] = '全流程模型名只能含字母/数字/._-（≤64 字符）';
    values.name = name;
    values.promote = !!v.promote;
  } else if (action === 'bag_replay_stop' || action === 'learning_stop') {
    // 停止类无表单字段，合法
  } else {
    errors['_action'] = '未知操作：' + String(action || '（空）') + '，已拒绝';
  }
  return { ok: Object.keys(errors).length === 0, errors: errors, values: values };
}

export function validateModelName(name) {
  var n = String(name || '').trim();
  return !!n && NAME_RE.test(n);
}

/* ── 确认门文案 ──
 * 危险/有副作用操作执行前必须过确认门：写清将执行什么、参数
 * 摘要、副作用与资源占用。返回 { title, lines[], confirmText }；
 * 未知 action 返回 null（调用方不得绕过确认直接执行）。 */
export function confirmSpec(action, v) {
  v = v || {};
  switch (action) {
    case 'bag_info':
      return {
        title: '确认查询 Bag 信息？',
        confirmText: '确认查询',
        lines: [
          'Bag 文件：' + (v.path || '—'),
          '风险等级：查询类（低）——但该接口是否只读尚未验证，不保证无副作用。',
          '副作用：向后端发起查询；上次操作结果未知时本查询同样禁用，先刷新状态确认。',
        ],
      };
    case 'training_start':
      return {
        title: '确认开始训练？',
        confirmText: '确认开始训练',
        lines: [
          '后端：' + (v.backend === 'tiny' ? 'TinyNN (内置)' : 'PyTorch'),
          '模型名称：' + (v.name || '—'),
          '初始化模型：' + (v.init_from || '无（从头训练）'),
          '演示运行：' + (v.run_demo_seconds ? v.run_demo_seconds + ' 秒（先跑仿真采集样本）' : '留空 = 使用已有样本'),
          '训练轮数：' + (v.epochs || '后端默认值') + ' · 隐藏层：' + (v.hidden || '后端默认值'),
          '副作用：将占用 CPU/GPU 资源运行训练进程并写入模型产物；同名模型可能被覆盖。训练接口无停止端点，启动后只能等其结束或在后端处理。' + (v.status_unknown ? '警告：当前训练状态未知，无法确认是否已有任务在跑。' : ''),
        ],
      };
    case 'training_promote':
      return {
        title: '确认上线模型？',
        confirmText: '确认上线',
        lines: [
          '模型：' + (v.name || '—'),
          '副作用：该模型将成为运行时当前模型，后续仿真/推理立即改用它；回滚需重新上线旧模型。' + (v.status_unknown ? '警告：当前训练状态未知，已禁用上线，请先刷新状态。' : ''),
        ],
      };
    case 'bag_replay_start':
      return {
        title: '确认回灌 Bag？',
        confirmText: '确认回灌',
        lines: [
          'Bag 文件：' + (v.path || '—'),
          '副作用：将启动回灌进程向总线重放录制数据，占用 CPU 与总线带宽，并可能干扰正在运行的仿真。',
        ],
      };
    case 'bag_replay_stop':
      return {
        title: '确认停止 Bag 回灌？',
        confirmText: '确认停止',
        lines: ['副作用：立即终止回灌进程，重放进度丢失，不可恢复。'],
      };
    case 'learning_eval_start':
      return {
        title: '确认仅跑评估？',
        confirmText: '确认评估',
        lines: [
          '评估模型：' + (v.model || '—') + ' · 时长：' + (v.duration || '—') + ' 秒',
          '自动上线：' + (v.promote ? '是（评估后自动上线该模型）' : '否'),
          '副作用：将运行影子评估占用计算资源' + (v.promote ? '，并在评估后切换运行时模型' : '') + '。',
        ],
      };
    case 'learning_full_start':
      return {
        title: '确认跑完整学习闭环？',
        confirmText: '确认执行',
        lines: [
          '后端：' + (v.backend === 'temporal' ? 'Temporal' : 'TinyNN') + ' · 采集时长：' + (v.collect || '—') + ' 秒',
          '模型名：' + (v.name || '（自动生成）') + ' · 自动上线：' + (v.promote ? '是' : '否'),
          '副作用：依次采集、训练、评估，长时间占用 CPU/GPU 与仿真资源' + (v.promote ? '，并在完成后自动上线新模型' : '') + '。',
        ],
      };
    case 'learning_stop':
      return {
        title: '确认停止学习任务？',
        confirmText: '确认停止',
        lines: ['副作用：立即终止学习闭环/评估进程，本轮进度丢失，不可恢复。'],
      };
    default:
      return null;
  }
}

/* 任务状态映射（训练/运维共用）：running 优先，其次 error，
 * 再次 returncode；无 job 字段时是「无任务」而非假装空闲成功。 */
export function jobStatus(job) {
  if (!job || typeof job !== 'object' || Object.keys(job).length === 0) {
    return { key: 'none', label: '无任务', tone: 'idle' };
  }
  if (typeof job.running !== 'boolean') return { key: 'unknown', label: '状态未知', tone: 'crit' };
  if (job.running) return { key: 'running', label: '运行中' + (job.pid ? ' (pid ' + job.pid + ')' : ''), tone: 'warn' };
  if (job.error) return { key: 'failed', label: '失败', tone: 'crit' };
  if (job.returncode === 0) return { key: 'done', label: '已完成', tone: 'ok' };
  if (typeof job.returncode === 'number') return { key: 'failed', label: '失败 (rc ' + job.returncode + ')', tone: 'crit' };
  return { key: 'idle', label: '空闲', tone: 'idle' };
}

/* 焦点陷阱：Tab 在模态框可聚焦元素间循环。返回下一个下标；
 * count=0 返回 -1；current 不在列表内（-1）时 Tab 去第一个、
 * Shift+Tab 去最后一个。 */
export function nextFocusIndex(count, current, shift) {
  if (!count || count < 1) return -1;
  if (current < 0 || current >= count) return shift ? count - 1 : 0;
  return shift ? (current - 1 + count) % count : (current + 1) % count;
}

/* ── R2：接口响应解码与形状校验（防假成功）──
 * HTTP 非 2xx、非 JSON、null、空对象、{ok:false} 一律是查询失败，
 * 绝不映射成「空闲」。返回 {ok:true,data} 或 {ok:false,human,detail}：
 * human 给用户看人话，detail 是原始报错（可展开查看）。 */
export function humanizeApiError(raw) {
  var m = String(raw == null ? '' : raw);
  if (/非 JSON|usage:|unrecognized arguments|modelctl/i.test(m)) {
    return '后端接口返回了无法识别的内容（疑似后端命令参数不兼容）';
  }
  if (/HTTP 5\d\d/.test(m)) return '后端服务出错（' + (m.match(/HTTP 5\d\d/) || [''])[0] + '）';
  if (/HTTP 4\d\d/.test(m)) return '请求被后端拒绝（' + (m.match(/HTTP 4\d\d/) || [''])[0] + '）';
  if (/abort|timeout|超时/i.test(m)) return '查询超时，后端未在时限内响应';
  if (/failed to fetch|network|load failed|接口离线/i.test(m)) return '连不上后端服务（接口离线或网络中断）';
  if (/形状|空对象|null|缺少/.test(m)) return '后端返回数据不完整，无法确认任务状态';
  return m ? '查询失败：' + m.slice(0, 80) : '查询失败';
}

export function decodeJsonResponse(status, httpOk, text) {
  var body = String(text == null ? '' : text);
  var data = null;
  try { data = JSON.parse(body); } catch (e) {
    var first = body.split('\n')[0].slice(0, 160);
    var detail = '接口返回非 JSON（HTTP ' + status + '）：' + (first || '空响应');
    return { ok: false, human: humanizeApiError(detail), detail: detail, status: status, kind: 'non-json' };
  }
  if (!httpOk) {
    // R8：非 2xx 也回带 data——bag_info 的 info.error/bag.error
    // 藏在 info/bag 里，只看顶层 error 会把后端原因吞掉，
    // 调用方拿 data 把 info/bag 两份都渲染呈现。
    var em = (data && (data.error || data.message)) || '';
    var nested = [];
    if (data && typeof data === 'object' && !Array.isArray(data)) {
      ['info', 'bag'].forEach(function (f) {
        var v = data[f];
        if (v && typeof v === 'object' && !Array.isArray(v) &&
            v.error !== undefined && v.error !== null && v.error !== '') {
          nested.push(f + '.error=' + String(v.error).slice(0, 120));
        }
      });
    }
    var d2 = 'HTTP ' + status + (em ? '：' + em : '') +
      (nested.length ? (em ? '；' : '：') + nested.join('；') : '');
    var httpFail = { ok: false, human: humanizeApiError(d2), detail: d2, status: status, kind: 'http' };
    if (data && typeof data === 'object' && !Array.isArray(data)) httpFail.data = data;
    return httpFail;
  }
  // R5 契约：形状异常一律 kind:'shape'+status。POST 200 含糊形状
  // （{}/null/[]/"ok"/{"ok":123} 等）默认结果未知禁重提——请求可能
  // 已在后端执行，只是响应无法证明。仅明确业务拒绝（ok:false 或
  // error，且无成功证据矛盾）kind:'rejected'，不标未知可修正重试。
  if (data === null || typeof data !== 'object' || Array.isArray(data)) {
    var d3 = '接口返回形状异常（' + (data === null ? 'null' : (Array.isArray(data) ? 'array' : typeof data)) + '），缺少任务状态字段';
    return { ok: false, human: humanizeApiError(d3), detail: d3, status: status, kind: 'shape' };
  }
  if ('ok' in data && typeof data.ok !== 'boolean') {
    var d6 = '接口返回 ok 字段类型异常（' + typeof data.ok + '），无法确认结果';
    return { ok: false, human: humanizeApiError(d6), detail: d6, status: status, kind: 'shape' };
  }
  var hasError = data.error !== undefined && data.error !== null && data.error !== '';
  if (data.ok === true && hasError) {
    var d7 = '接口返回自相矛盾（ok:true 且带 error）：' + String(data.error).slice(0, 120);
    return { ok: false, human: humanizeApiError(d7), detail: d7, status: status, kind: 'shape', data: data };
  }
  if (data.ok === false || hasError) {
    // ok:false 却带成功证据（job 在跑/promoted）是矛盾响应，不是明确拒绝
    var successEvidence = data.promoted === true ||
      (data.job && data.job.running === true) ||
      (data.jobs && Object.keys(data.jobs).some(function (k) {
        return data.jobs[k] && data.jobs[k].running === true;
      }));
    var d4 = String(data.error || data.message || '后端返回 ok:false');
    if (successEvidence) {
      var d8 = '接口返回自相矛盾（拒绝信号与任务在跑并存）：' + d4.slice(0, 120);
      return { ok: false, human: humanizeApiError(d8), detail: d8, status: status, kind: 'shape', data: data };
    }
    return { ok: false, human: humanizeApiError(d4), detail: d4, status: status, kind: 'rejected', data: data };
  }
  if (Object.keys(data).length === 0) {
    var d5 = '接口返回空对象，缺少任务状态字段';
    return { ok: false, human: humanizeApiError(d5), detail: d5, status: status, kind: 'shape' };
  }
  return { ok: true, data: data };
}

/* 训练/运维状态形状（R3 fail-closed）：job 须为对象且 running
 * 须 boolean；models/log_tail 元素类型校验；运维 bag_replay 与
 * learning_loop 须齐全且各自合法。部分形状一律查询失败禁启，
 * 绝不映射成空闲。 */
function _isPlainObj(x) { return !!x && typeof x === 'object' && !Array.isArray(x); }
export function validateJobShape(job) {
  if (!_isPlainObj(job)) return '任务字段不是对象';
  if (typeof job.running !== 'boolean') return '任务 running 字段缺失或非 boolean';
  if (job.log_tail !== undefined &&
      (!Array.isArray(job.log_tail) || job.log_tail.some(function (l) { return typeof l !== 'string'; }))) {
    return '任务 log_tail 不是字符串数组';
  }
  if (job.pid !== undefined && job.pid !== null &&
      (typeof job.pid !== 'number' || !isFinite(job.pid) || job.pid <= 0 ||
       Math.floor(job.pid) !== job.pid)) return '任务 pid 类型异常';
  if (job.model_name !== undefined && job.model_name !== null &&
      (typeof job.model_name !== 'string' || !job.model_name)) return '任务 model_name 类型异常';
  if (job.error !== undefined && job.error !== null && typeof job.error !== 'string') return '任务 error 类型异常';
  if (job.returncode !== undefined && job.returncode !== null &&
      (typeof job.returncode !== 'number' || !isFinite(job.returncode) ||
       Math.floor(job.returncode) !== job.returncode)) return '任务 returncode 类型异常';
  return '';
}
function _shapeFail(detail) {
  return { ok: false, human: humanizeApiError('缺少完整任务状态字段'), detail: detail, kind: 'shape' };
}
function _rejectedFail(detail) {
  return { ok: false, human: humanizeApiError(detail), detail: detail, kind: 'rejected' };
}
export function assertTrainingStatus(d) {
  if (!_isPlainObj(d)) return _shapeFail('training/status 形状异常（非对象）');
  var jobErr = validateJobShape(d.job);
  if (jobErr) return _shapeFail('training/status ' + jobErr + '：' + JSON.stringify(d).slice(0, 160));
  if (!Array.isArray(d.models)) {
    return _shapeFail('training/status models 缺失或非数组：' + JSON.stringify(d).slice(0, 160));
  }
  for (var i = 0; i < d.models.length; i++) {
    var m = d.models[i];
    if (!_isPlainObj(m) || typeof m.name !== 'string' || !m.name) {
      return _shapeFail('training/status models[' + i + '] 元素异常（须对象且 name 为非空字符串）');
    }
    if (m.backend !== undefined && m.backend !== null && typeof m.backend !== 'string') return _shapeFail('models[' + i + '].backend 类型异常');
    if (m.mtime !== undefined && m.mtime !== null && (typeof m.mtime !== 'number' || !isFinite(m.mtime))) return _shapeFail('models[' + i + '].mtime 类型异常');
    if (m.promotable !== undefined && typeof m.promotable !== 'boolean') return _shapeFail('models[' + i + '].promotable 类型异常');
    if (m.sample_count !== undefined && m.sample_count !== null &&
        (typeof m.sample_count !== 'number' || !isFinite(m.sample_count) || m.sample_count < 0)) return _shapeFail('models[' + i + '].sample_count 类型异常');
    if (m.metrics !== undefined && m.metrics !== null && !_isPlainObj(m.metrics)) return _shapeFail('models[' + i + '].metrics 类型异常');
    if (_isPlainObj(m.metrics)) {
      var mk = Object.keys(m.metrics);
      for (var q = 0; q < mk.length; q++) {
        var mv = m.metrics[mk[q]];
        if (mv !== null && mv !== undefined && typeof mv === 'number' && !isFinite(mv)) {
          return _shapeFail('models[' + i + '].metrics.' + mk[q] + ' 非有限数');
        }
        if ((mk[q] === 'mse' || mk[q] === 'mae') && mv !== null && mv !== undefined &&
            (typeof mv !== 'number' || !isFinite(mv) || mv < 0)) {
          return _shapeFail('models[' + i + '].metrics.' + mk[q] + ' 类型异常');
        }
      }
    }
  }
  return { ok: true, job: d.job, models: d.models };
}
export function assertOpsStatus(d) {
  if (!_isPlainObj(d) || !_isPlainObj(d.jobs)) {
    return _shapeFail('ops/status 缺少 jobs 对象：' + JSON.stringify(d || null).slice(0, 160));
  }
  var names = ['bag_replay', 'learning_loop'];
  for (var i = 0; i < names.length; i++) {
    if (!(names[i] in d.jobs)) return _shapeFail('ops/status 缺少 ' + names[i] + ' 任务字段');
    var e = validateJobShape(d.jobs[names[i]]);
    if (e) return _shapeFail('ops/status ' + names[i] + ' ' + e);
  }
  return { ok: true, jobs: d.jobs };
}
/* 执行（POST）响应校验（R4 按 action 分级，R5 契约明示）：
 * 证据契约二选一写清：①无对应 job 时 ok===true 只证明后端
 * 「受理」（不证明任务已 running，界面文案按受理口径、状态以
 * 刷新为准）；②响应带对应 job 时只认该 job——启动须
 * running===true、停止须 running===false，ok:true 与 job 矛盾
 * （启动 job 未跑/停止 job 仍跑/ok:true 带 error/promoted:false）
 * 一律形状异常 kind:'shape'，POST 按结果未知禁重提待刷新确认。
 * 明确业务拒绝（ok:false/error 且无成功证据）kind:'rejected'，
 * 不标未知。message/output/model/promoted 非空不能单独作成功
 * 证据。响应带 job/jobs/models 须先过同一形状校验。 */
var EXEC_START_JOBS = {
  training_start: null, bag_replay_start: 'bag_replay',
  learning_eval_start: 'learning_loop', learning_full_start: 'learning_loop',
};
var EXEC_STOP_JOBS = { bag_replay_stop: 'bag_replay', learning_stop: 'learning_loop' };
export function assertExecResponse(d, action) {
  if (!_isPlainObj(d)) return _shapeFail('执行响应形状异常（非对象）');
  if ('ok' in d && typeof d.ok !== 'boolean') { var okFail = _shapeFail('执行响应 ok 字段类型异常'); okFail.data = d; return okFail; }
  var hasErr = d.error !== undefined && d.error !== null && d.error !== '';
  if (d.ok === true && hasErr) { var contraTop = _shapeFail('执行响应自相矛盾（ok:true 且带 error）'); contraTop.data = d; return contraTop; }
  if (d.ok === false || hasErr) {
    var em = String(d.error || d.message || '后端返回 ok:false');
    var ev = d.promoted === true || (d.job && d.job.running === true) ||
      (d.jobs && Object.keys(d.jobs).some(function (k) { return d.jobs[k] && d.jobs[k].running === true; }));
    if (ev) { var evFail = _shapeFail('执行响应自相矛盾（拒绝信号与任务在跑并存）：' + em.slice(0, 120)); evFail.data = d; return evFail; }
    var topRej = _rejectedFail(em); topRej.data = d; return topRej;
  }
  // 内嵌 job/jobs/models 形状先行：坏形状不许借 ok:true 蒙混渲染
  if (d.job !== undefined) {
    var je = validateJobShape(d.job);
    if (je) return _shapeFail('执行响应 job ' + je);
  }
  if (d.jobs !== undefined) {
    var os = assertOpsStatus(d);
    if (!os.ok) return os;
  }
  // R6+R7 job.error 矛盾口径（job 与 jobs[x] 同，跨任务互毒）：
  // 任一 job running 与任一 job error 并存（哪怕 error 在另一任务、
  // 可能是旧 error 残留）一律 shape 结果未知禁重提——无法证明
  // 本次操作没执行；error 与 ok:true 受理 / promoted:true 成功
  // 证据并存同样 shape。rejected 只认目标任务自身的 error，且
  // 无任何在跑证据、无成功证据、也无其他任务 error 混入；
  // 非目标任务 error 单独出现无法归因，同样 shape 待刷新确认，
  // 不许忽略报成功、也不许当明确拒绝放行重提。
  var act0 = String(action || '');
  // 目标任务名；ops 响应顶层 job 是目标任务的等价表示（与
  // jobFor 成功判定同口径），其 error 同样算目标 error。
  var targetJobNames = (act0 === 'training_start' || act0 === 'training_promote') ? ['job']
    : (act0 === 'bag_replay_start' || act0 === 'bag_replay_stop' || act0 === 'bag_info')
      ? ['jobs.bag_replay', 'job']
      : (act0 === 'learning_eval_start' || act0 === 'learning_full_start' ||
         act0 === 'learning_stop') ? ['jobs.learning_loop', 'job'] : [];
  var jobEntries = [];
  if (d.job !== undefined) jobEntries.push(['job', d.job]);
  if (_isPlainObj(d.jobs)) {
    Object.keys(d.jobs).forEach(function (k) { jobEntries.push(['jobs.' + k, d.jobs[k]]); });
  }
  var anyRunning = jobEntries.some(function (e) { return e[1] && e[1].running === true; });
  var errEntries = jobEntries.filter(function (e) { return e[1] && e[1].error; });
  if (errEntries.length) {
    var jobLabel = { 'jobs.bag_replay': 'Bag 回灌任务', 'jobs.learning_loop': '学习闭环任务', job: '目标任务' };
    var errDesc = errEntries.map(function (e) {
      return (jobLabel[e[0]] || e[0]) + ' error=' + String(e[1].error).slice(0, 80);
    }).join('；');
    // R8 互毒文案明示原因：error 在另一任务时写清是另一任务的
    // 旧错误（可能是上一轮残留、未必与本次操作有关），用户能
    // 看懂为何判未知，而不是只看到「结果未知」摸不着头脑。
    var otherErr = errEntries.some(function (e) { return targetJobNames.indexOf(e[0]) < 0; });
    var otherNote = otherErr
      ? '其中含另一任务的旧错误（可能是上一轮任务残留的 error，未必是本次操作造成的），'
      : '';
    if (anyRunning || d.ok === true || d.promoted === true) {
      var crossFail = _shapeFail('执行响应自相矛盾（' + errDesc + '；' + otherNote +
        '与' + (anyRunning ? '任务在跑' : '成功证据') +
        '并存，无法确认本次操作是否已执行，结果未知待刷新确认）');
      crossFail.data = d; return crossFail;
    }
    if (errEntries.length === 1 && targetJobNames.indexOf(errEntries[0][0]) >= 0) {
      var targetRej = _rejectedFail(String(errEntries[0][1].error));
      targetRej.data = d; return targetRej;
    }
    var orphanFail = _shapeFail('执行响应 error 无法归因到本次目标任务（' + errDesc + '；' +
      (otherNote || '可能是旧 error 残留，') +
      '无法确认本次操作是否已执行，结果未知待刷新确认）');
    orphanFail.data = d; return orphanFail;
  }
  // R7+R8 bag_info info/bag 内嵌 error：{info:{error}} 不报成功。
  // R8 双字段并存都校验、不只挑一份：info 与 bag 任一非对象
  // 判 shape、任一带 error 按 shape/rejected 不报成功，失败
  // 一律带 data 回调用方把两份都渲染呈现（另一份合法内容
  // 也不许被吞）。无成功证据时明确拒绝 rejected（可修正
  // 重试）；与 ok:true/在跑并存判 shape 结果未知。
  var bagFields = ['info', 'bag'].filter(function (f) { return d[f] !== undefined; });
  var badFields = bagFields.filter(function (f) { return !_isPlainObj(d[f]); });
  if (act0 === 'bag_info' && badFields.length) {
    var badInfo = _shapeFail('Bag 信息响应 ' + badFields.join('/') +
      ' 不是对象（双字段并存时两份都校验），结果未知待刷新');
    badInfo.data = d; return badInfo;
  }
  var bagErrFields = bagFields.filter(function (f) {
    return _isPlainObj(d[f]) && d[f].error !== undefined &&
      d[f].error !== null && d[f].error !== '';
  });
  if (bagErrFields.length) {
    var badErrFields = bagErrFields.filter(function (f) { return typeof d[f].error !== 'string'; });
    if (badErrFields.length) {
      var badErr = _shapeFail('Bag 信息响应 ' + badErrFields.join('/') +
        '.error 类型异常，结果未知待刷新');
      badErr.data = d; return badErr;
    }
    var bagErrDesc = bagErrFields.map(function (f) {
      return f + '.error=' + d[f].error.slice(0, 120);
    }).join('；');
    if (d.ok === true || d.promoted === true || anyRunning) {
      var contra = _shapeFail('Bag 信息响应自相矛盾（' + bagErrDesc +
        ' 与成功/在跑证据并存，结果未知待刷新）');
      contra.data = d; return contra;
    }
    var infoRej = _rejectedFail(bagErrFields.length > 1 ? bagErrDesc : d[bagErrFields[0]].error);
    infoRej.data = d; return infoRej;
  }
  if (d.models !== undefined) {
    var ts = assertTrainingStatus({ job: d.job || { running: false }, models: d.models });
    if (!ts.ok) return ts;
  }
  if (d.message !== undefined && d.message !== null && typeof d.message !== 'string') {
    return _shapeFail('执行响应 message 类型异常');
  }
  if (d.output !== undefined && d.output !== null && typeof d.output !== 'string') {
    return _shapeFail('执行响应 output 类型异常');
  }
  var act = String(action || '');
  function jobFor(map) {
    var key = map[act];
    if (key === null) return d.job || null;         // 训练：顶层 job
    if (key && _isPlainObj(d.jobs)) return d.jobs[key] || null;
    return d.job || null;
  }
  if (Object.prototype.hasOwnProperty.call(EXEC_START_JOBS, act)) {
    var sj = jobFor(EXEC_START_JOBS);
    if (sj) {
      if (sj.running === true) return { ok: true, data: d };
      return _shapeFail('启动响应带任务但未在跑（ok:true 受理与 job 矛盾，结果未知待刷新）：' +
        JSON.stringify(d).slice(0, 160));
    }
    if (d.ok === true) return { ok: true, data: d }; // 受理证据
    return _shapeFail('启动响应无明确成功证据（须 ok:true 受理或任务 running:true）：' +
      JSON.stringify(d).slice(0, 160));
  }
  if (Object.prototype.hasOwnProperty.call(EXEC_STOP_JOBS, act)) {
    var tj = jobFor(EXEC_STOP_JOBS);
    if (tj) {
      if (tj.running === false) return { ok: true, data: d };
      return _shapeFail('停止响应带任务但仍在跑（ok:true 受理与 job 矛盾，结果未知待刷新）：' +
        JSON.stringify(d).slice(0, 160));
    }
    if (d.ok === true) return { ok: true, data: d }; // 受理证据
    return _shapeFail('停止响应无明确成功证据（须 ok:true 受理或任务 running:false）：' +
      JSON.stringify(d).slice(0, 160));
  }
  if (act === 'training_promote') {
    if (d.promoted === false) return _shapeFail('上线响应 promoted:false 与成功信号矛盾，结果未知待刷新');
    if (d.ok === true || d.promoted === true) return { ok: true, data: d };
    return _shapeFail('上线响应无明确成功证据（须 ok:true）：' + JSON.stringify(d).slice(0, 160));
  }
  if (act === 'bag_info') {
    if (d.ok === true) return { ok: true, data: d };
    if (_isPlainObj(d.info) || _isPlainObj(d.bag)) return { ok: true, data: d };
    return _shapeFail('Bag 信息响应无明确成功证据（须 ok:true 或 info 对象）：' +
      JSON.stringify(d).slice(0, 160));
  }
  return _shapeFail('未知执行 action「' + (act || '空') + '」，已拒绝判定成功');
}

/* ── R8 Bag 信息呈现：人话摘要 + 可展开全文（长字段截断）──
 * info/bag 双字段并存两份都呈现，不只挑一份；空对象明示为
 * 空；非对象明示异常。摘要只显有则显的路径/时长/话题数/
 * 消息数/大小/起止/错误，认不出的字段靠展开全文兜底。 */
function _truncText(s, max) {
  var t = String(s);
  return t.length > max ? t.slice(0, max) + '…[已截断，原长 ' + t.length + ' 字]' : t;
}
function _fmtDurationSec(v) {
  var sec = Math.round(v);
  if (sec < 60) return sec + ' 秒';
  if (sec < 3600) return Math.floor(sec / 60) + ' 分 ' + (sec % 60) + ' 秒';
  return Math.floor(sec / 3600) + ' 小时 ' + Math.floor((sec % 3600) / 60) + ' 分';
}
function _fmtBytes(v) {
  if (v < 1024) return v + ' B';
  if (v < 1024 * 1024) return (v / 1024).toFixed(1) + ' KB';
  if (v < 1024 * 1024 * 1024) return (v / 1024 / 1024).toFixed(1) + ' MB';
  return (v / 1024 / 1024 / 1024).toFixed(2) + ' GB';
}
function _bagFieldSummary(field, v) {
  var head = 'Bag 信息（' + field + ' 字段）';
  if (!_isPlainObj(v)) {
    return head + '：内容异常（不是对象，无法呈现摘要，原文见展开全文）';
  }
  var keys = Object.keys(v);
  if (!keys.length) return head + '：为空（后端返回空对象，未包含任何字段）';
  var parts = [];
  function pick(names) {
    for (var i = 0; i < names.length; i++) {
      if (v[names[i]] !== undefined && v[names[i]] !== null && v[names[i]] !== '') return v[names[i]];
    }
    return undefined;
  }
  var path = pick(['path', 'bag_path', 'file', 'file_path', 'filepath', 'filename']);
  if (typeof path === 'string') parts.push('路径 ' + _truncText(path, 120));
  var dur = pick(['duration_sec', 'duration_s', 'duration_seconds', 'duration', 'length_sec', 'elapsed_sec']);
  if (typeof dur === 'number' && isFinite(dur) && dur >= 0) parts.push('时长 ' + _fmtDurationSec(dur));
  else if (typeof dur === 'string' && dur) parts.push('时长 ' + _truncText(dur, 40));
  var topicCount = pick(['topic_count', 'topics_count', 'topic_num']);
  var topics = v.topics;
  if (typeof topicCount === 'number' && isFinite(topicCount)) parts.push('话题数 ' + topicCount);
  else if (Array.isArray(topics)) {
    var names = topics.slice(0, 5).map(function (t) {
      return _truncText(typeof t === 'string' ? t : ((t && (t.name || t.topic)) || JSON.stringify(t)), 40);
    });
    parts.push('话题数 ' + topics.length + (names.length ? '（' + names.join('、') +
      (topics.length > 5 ? ' 等' : '') + '）' : ''));
  } else if (typeof topics === 'number' && isFinite(topics)) parts.push('话题数 ' + topics);
  else if (_isPlainObj(topics)) parts.push('话题数 ' + Object.keys(topics).length);
  var msgCount = pick(['message_count', 'messages_count', 'msg_count', 'total_messages']);
  if (typeof msgCount === 'number' && isFinite(msgCount)) parts.push('消息数 ' + msgCount);
  else if (Array.isArray(v.messages)) parts.push('消息数 ' + v.messages.length);
  var sizeBytes = pick(['size_bytes', 'file_size_bytes']);
  if (typeof sizeBytes === 'number' && isFinite(sizeBytes) && sizeBytes >= 0) parts.push('大小 ' + _fmtBytes(sizeBytes));
  var start = pick(['start_time', 'start']), end = pick(['end_time', 'end']);
  if (start !== undefined) parts.push('开始 ' + _truncText(start, 40));
  if (end !== undefined) parts.push('结束 ' + _truncText(end, 40));
  if (v.error !== undefined && v.error !== null && v.error !== '') {
    parts.push('错误：' + _truncText(v.error, 160));
  }
  if (!parts.length) {
    return head + '：共 ' + keys.length + ' 个字段（无可识别的路径/时长/话题字段，见展开全文）';
  }
  return head + '：' + parts.join('；');
}
export function bagInfoSummaryLines(d) {
  if (!_isPlainObj(d)) return [];
  return ['info', 'bag'].filter(function (f) { return d[f] !== undefined; })
    .map(function (f) { return _bagFieldSummary(f, d[f]); });
}
function _truncateForDisplay(v, depth) {
  if (typeof v === 'string') return _truncText(v, 200);
  if (Array.isArray(v)) {
    if (depth > 6) return '…[已截断，嵌套过深]';
    var arr = v.slice(0, 50).map(function (x) { return _truncateForDisplay(x, depth + 1); });
    if (v.length > 50) arr.push('…[已截断，共 ' + v.length + ' 项]');
    return arr;
  }
  if (_isPlainObj(v)) {
    if (depth > 6) return '…[已截断，嵌套过深]';
    var out = {}, keys = Object.keys(v);
    keys.slice(0, 100).forEach(function (k) { out[k] = _truncateForDisplay(v[k], depth + 1); });
    if (keys.length > 100) out['…[已截断]'] = '共 ' + keys.length + ' 个字段';
    return out;
  }
  return v;
}
export function bagInfoFullText(d) {
  if (!_isPlainObj(d)) return '';
  var obj = {}, has = false;
  ['info', 'bag'].forEach(function (f) {
    if (d[f] !== undefined) { obj[f] = _truncateForDisplay(d[f], 0); has = true; }
  });
  if (!has) return '';
  try { return JSON.stringify(obj, null, 2); }
  catch (e) { return '（内容无法格式化呈现）'; }
}

/* POST 结果未知判定（R4+R5）：超时/断网、HTTP 5xx（含网关
 * 502/503/504）、非 JSON、以及 200 含糊形状 kind:'shape'
 * （{}/null/[]/"ok"/{"ok":123}/矛盾响应）都可能已在后端执行，
 * 默认标未知禁重复提交，刷新确认后才解禁。仅明确业务拒绝
 * kind:'rejected'（ok:false/error 无成功证据）与 4xx 不标。
 * GET 永不标。 */
export function isUnknownOutcome(method, info) {
  if (String(method || '').toUpperCase() !== 'POST') return false;
  info = info || {};
  if (info.kind === 'rejected') return false;
  if (info.timeout || info.network) return true;
  if (info.kind === 'non-json' || info.kind === 'shape') return true;
  var st = info.status;
  return typeof st === 'number' && st >= 500 && st <= 599;
}

/* sysmon 数值形状守卫（R4）：字段出现时须是非负有限数
 * （cpu_count 正整数）；异常字段列入 issues 由界面明示，
 * 调用方对异常字段显「—」不画 0、不抛错断轮询。 */
export function sysmonIssues(sm) {
  if (!sm || typeof sm !== 'object' || Array.isArray(sm)) return ['sysmon 非对象'];
  var issues = [];
  ['cpu_total_pct', 'cpu_user_pct', 'cpu_sys_pct', 'cpu_iowait_pct',
   'mem_used_pct', 'mem_used_kb', 'mem_total_kb', 'mem_available_kb',
   'load1', 'load5', 'load15', 'thread_count', 'disk_read_bps',
   'disk_write_bps', 'proc_rss_kb'].forEach(function (f) {
    if (sm[f] !== undefined && sm[f] !== null &&
        (typeof sm[f] !== 'number' || !isFinite(sm[f]) || sm[f] < 0)) issues.push(f);
  });
  if (sm.cpu_count !== undefined && sm.cpu_count !== null &&
      (typeof sm.cpu_count !== 'number' || !isFinite(sm.cpu_count) ||
       sm.cpu_count <= 0 || Math.floor(sm.cpu_count) !== sm.cpu_count)) issues.push('cpu_count');
  ['procs', 'threads'].forEach(function (f) {
    if (sm[f] !== undefined && sm[f] !== null && !Array.isArray(sm[f])) issues.push(f);
  });
  return issues;
}
export function numOrNull(v) {
  return (typeof v === 'number' && isFinite(v) && v >= 0) ? v : null;
}
/* 时序最后一段数值（断点之后）：平均/最高不跨段，
 * 静默断流前后的旧段不污染当前平均。 */
export function lastSegmentValues(arr) {
  var vals = [];
  (arr || []).forEach(function (d) {
    if (!d || d.v === null || d.v === undefined ||
        typeof d.v !== 'number' || !isFinite(d.v)) { vals = []; return; }
    vals.push(d.v);
  });
  return vals;
}

/* ── R2：执行防重入守卫 ── 同一 key 在途时重复调用直接拒绝，
 * 失败/成功后释放。DOM 层据此禁用按钮组。 */
export function createInFlightGuard() {
  var busy = {};
  return {
    tryAcquire: function (key) { if (busy[key]) return false; busy[key] = true; return true; },
    release: function (key) { delete busy[key]; },
    isBusy: function (key) { return !!busy[key]; },
  };
}

/* ── R2：轮询退避 ── 连续失败指数退避封顶，超上限停自动刷新。 */
export var POLL_MAX_FAILURES = 8;
export function pollDelayMs(failures, baseMs) {
  var base = baseMs || 2000;
  if (!failures) return base;
  return Math.min(base * Math.pow(2, Math.min(failures, 5)), 30000);
}
export function shouldStopPolling(failures) { return failures >= POLL_MAX_FAILURES; }

/* ── R2：性能列表排序/签名/同名聚合 ── */
export function sortPerfByCpu(items) {
  return (items || []).slice().sort(function (a, b) {
    return ((b.cpu_pct || 0) - (a.cpu_pct || 0)) ||
      (((a.pid || a.tid) || 0) - ((b.pid || b.tid) || 0));
  });
}
export function perfListSignature(kind, items) {
  // 与顺序无关（排序后拼接）：CPU 排名变化只重排 DOM 节点，
  // 不销毁重建，live 焦点/滚动不被劫持。含 _thisChain/_sameCount。
  // JSON 结构化防碰撞：name 含 '/' ',' 不与他行签名串扰
  return kind + ':' + JSON.stringify((items || []).map(function (it) {
    return [kind === 'proc' ? it.pid : it.tid, it.name || '', it._suspect ? 1 : 0,
      it._dupCount || 1, it.state || '', it._thisChain ? 1 : 0,
      it._sameCount || 1];
  }).sort(function (a, b) {
    var x = JSON.stringify(a), y = JSON.stringify(b);
    return x < y ? -1 : (x > y ? 1 : 0);
  }));
}
export function sameNameCounts(items) {
  // 无原型对象：进程名 __proto__/constructor 不污染计数
  var counts = Object.create(null);
  (items || []).forEach(function (it) { var n = it.name || '?'; counts[n] = (counts[n] || 0) + 1; });
  return counts;
}

/* 负载阈值按核数：load1/核数 <0.7 正常、<1.2 偏高、否则过载。 */
export function loadTone(load1, cpuCount) {
  var cores = cpuCount > 0 ? cpuCount : 1;
  var r = (load1 || 0) / cores;
  return r >= 1.2 ? 'crit' : (r >= 0.7 ? 'warn' : 'ok');
}
export function dropRatePct(drop, published) {
  var d = drop || 0, p = published || 0;
  if (!d && !p) return null;
  return d / Math.max(1, d + p) * 100;
}
/* 内存统一单位：≥1024MB 显示 GB。 */
export function fmtMemMB(mb) {
  var v = mb || 0;
  return v >= 1024 ? (v / 1024).toFixed(2) + 'GB' : Math.round(v) + 'MB';
}
export function memChartScale(maxMB) {
  return maxMB >= 1024 ? { unit: 'GB', divisor: 1024 } : { unit: 'MB', divisor: 1 };
}
/* 图表轴上限留余量：非固定轴至少高出峰值 15%。 */
export function axisMaxWithHeadroom(maxV, fixedMax) {
  if (fixedMax && maxV <= fixedMax) return fixedMax;
  if (fixedMax) return Math.ceil(maxV / 50) * 50;
  return Math.max(1, Math.ceil(maxV * 1.15));
}
