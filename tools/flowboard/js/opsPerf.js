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
    if (typeof key !== 'number' || !isFinite(key) || key <= 0) { dropped += 1; return; }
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
  for (var i = 0; i < list.length; i++) {
    var ths = list[i].threads || [];
    for (var j = 0; j < ths.length; j++) {
      if (ths[j] && ths[j].tid === tid) return { proc: list[i], via: 'tid' };
    }
  }
  for (var k = 0; k < list.length; k++) {
    if (threadName && list[k].name === threadName) return { proc: list[k], via: 'name' };
  }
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
  var values = {
    backend: backend,
    name: name,
    init_from: backend === 'torch' ? String(v.init_from || '') : '',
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
    else if (/[\r\n]/.test(path)) errors['ops-bag-path'] = 'Bag 文件路径不能含换行';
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
  }
  return { ok: Object.keys(errors).length === 0, errors: errors, values: values };
}

/* ── 确认门文案 ──
 * 危险/有副作用操作执行前必须过确认门：写清将执行什么、参数
 * 摘要、副作用与资源占用。返回 { title, lines[], confirmText }；
 * 未知 action 返回 null（调用方不得绕过确认直接执行）。 */
export function confirmSpec(action, v) {
  v = v || {};
  switch (action) {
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
          '副作用：将占用 CPU/GPU 资源运行训练进程并写入模型产物；同名模型可能被覆盖。训练接口无停止端点，启动后只能等其结束或在后端处理。',
        ],
      };
    case 'training_promote':
      return {
        title: '确认上线模型？',
        confirmText: '确认上线',
        lines: [
          '模型：' + (v.name || '—'),
          '副作用：该模型将成为运行时当前模型，后续仿真/推理立即改用它；回滚需重新上线旧模型。',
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
