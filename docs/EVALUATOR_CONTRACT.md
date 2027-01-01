# 评估器容差与 CI strict 契约

本文是两条开发者契约的权威说明：仿真评估器怎样判定「接管超时、停稳、
终段内容保持」真的成立，以及构建依赖的 strict（严格）模式在持续集成
（CI）里为什么不能被关掉。报错文案引用本文时使用下文的稳定锚点名；
改标题文字可以，锚点名不要改。

先解释几个词，后文不再重复：

- **TOR**：接管请求。系统无法继续自动驾驶时请求驾驶员接管，并给出
  倒计时（`tor_countdown_s`）。
- **MRM**：最小风险机动。驾驶员在倒计时内没有接管时，系统自己把车
  减速停稳。
- **OFF**：MRM 完成后的终态。车辆已停稳、自动驾驶退出。
- **settle**：停稳保持段，即进入 OFF 之前车辆已经停住并保持住的那
  一段时间。
- **loc**：定位可信标志（`loc_trustworthy`）。为真表示定位恢复可信，
  为假或缺席表示没有「故障已清除」的证据。
- **坏帧**：OFF 段里终态内容回退的帧——降级等级或降级原因不满足
  预期，或运行设计域（ODD，系统允许运行的道路与环境范围）退出
  内容消失。两个通道合并计数，交替回退也算连续回退。
- **strict**：构建依赖严格模式（`KUN_STRICT_DEPS`）。打开时，依赖
  版本与锁定版本不一致、工作树不干净等问题从警告升级为构建失败。
- **CI 证明（attestation）**：用 CI 平台注入的环境信号证明「这次
  配置确实发生在 CI 里」，而不是只相信构建脚本自己的声明。

<a id="evaluator-tolerance-budget"></a>
## 一、评估器容差契约：超时总预算 2.5 秒

### 规则

采样有抖动，评估器给倒计时判定留了容差，但容差只有一份，总额
**2.5 秒**，不许叠加：

```text
聚合超额 + 出口剩余 ≤ 2.5s
聚合超额 = (入段倒计时 − 出口前最后一帧倒计时) − 段内实际跨度
```

- 「聚合超额」是倒计时比真实时间多走掉的部分。段内实际跨度优先
  用帧时间戳算；完全没有时间戳时按名义采样间隔 0.25 秒/帧推算。
- 「出口剩余」是进入 MRM 前最后一帧的倒计时剩余量。它代表超时
  守卫（允许倒计时还没走完就进 MRM 的那道判定）用掉的容差。
- 两者是同一种采样不确定性的两种解释，所以共享一份 2.5 秒预算。
  旧口径各给一份时，10 秒倒计时可以在真实时间只走约 5 秒时就
  进入 MRM 还判通过——那是提前超时，不是采样抖动。

出口剩余还要单独和出口采样间隔对账：

```text
出口剩余 ≤ min(2.5s, 出口采样间隔 + 0.75s)
```

出口采样间隔是最后一帧 TOR 采样到 MRM 帧之间的时间。采样密集
（间隔 0.25 秒）时，出口剩余最多约 1.0 秒；剩余 2.5 秒意味着
MRM 在倒计时耗尽前 2.25 秒就触发了，采样再抖也解释不了。采样
稀疏（间隔较大）时，同样的剩余量可以是合法的——倒计时完全可能
在两次采样之间走完。出口间隔出现超过 0.75 秒的时基倒退同样
判为无据。

### 失败时怎么自纠

报错形如（数字与帧号随实际数据变化）：

```text
L3 MRM: tor_timeout_mrm countdown tolerance stacking
(aggregate excess X.XXs + exit remaining Y.YYs exceeds the
single 2.5s budget, segment frames A-B) — ...
L3 MRM: tor_timeout_mrm MRM entered at countdown Y.YYs
remaining over a Z.ZZs exit sampling interval — ...
```

按报错给的数字对号入座，不要去调评估器容差：

| 现象 | 先查什么 |
|------|----------|
| 聚合超额大 | 生产者倒计时走得比真实时间快：倒计时递减速率、时间基（仿真时钟与墙钟混用）、重入 TOR 时倒计时是否被错误承接 |
| 出口剩余大、采样密集 | MRM 触发太早：超时判定条件是否在倒计时未耗尽时就成立 |
| 出口间隔为负或异常 | 帧时间戳倒退、采样时间基切换、记录拼接顺序错误 |

<a id="off-flicker-gate"></a>
## 二、OFF 段闪烁门禁：开关、时间加权

MRM 进入 OFF 后，终态内容（降级等级/原因、ODD 退出）必须持续
成立。偶发单帧闪烁可以容忍，整段回退不行。判定范围与密度规则
如下。

### 门禁开关：按定位清除点切段

门禁不是只看最后一帧，而是按定位清除点切段：

- 段尾连续 `loc_trustworthy` 为真的后缀，是「故障已清除」的合法
  恢复，这部分不计入回退判定。
- 清除点之前的帧照常计数。整段回退、只在最后一帧恢复定位，
  不能豁免前面的回退。
- 定位标志缺席或始终未恢复，等于没有清除证据，整段都判定；
  缺席不会把门禁关掉。

### 密度判定：帧数与时间双算

满足任一条即判终段不连续（报错含
`beyond the OFF flicker tolerance` 并列出坏帧帧号）：

- 坏帧连续超过 2 帧；
- 任一长度 ≥8 帧的窗口内，坏帧数超过「2 + 窗口长的 15%」
  （尾部补好帧稀释不了局部回退）；
- 坏帧 ≥3 且占判定段比例 ≥40%；或判定段 ≥16 帧且坏帧比例
  超过 15%；或判定段 ≥10 帧、坏帧 ≥3 且比例 ≥20%；
- **时间加权**：坏帧覆盖时长超过 2.0 秒且占判定段记账时长超过
  15%。帧数密度会骗人：2 个坏帧跨 50 秒，帧数占比只有 10%，
  回退时长却占了整段大半。真实闪烁（约 6 帧 × 0.25 秒 ≈ 1.5
  秒、占比约 8%）不触发这一条。证据缺席不关门禁：个别帧缺
  时间戳时，坏帧覆盖按相邻在场时间锚点保守归属（缺时基帧整段
  计入坏覆盖）；锚点缺席到覆盖无界时判 `INCONCLUSIVE timebase`
  并点名缺时基帧号，不退回帧数密度放行。判定段记账时长按相邻
  锚点间隔逐段记账并设帽（按段内采样尺度，2.5–10 秒），孤立的
  远未来/远过去单帧时间戳灌不大分母；间隔跳变（>5 秒且 >8 倍
  中位正间隔）判无据并点名最大跳变帧。

### 失败时怎么自纠

先看报错列出的坏帧帧号，逐帧核对降级等级、降级原因与 ODD 退出
字段是哪一个回退了，再查生产者为什么在 OFF 段把终态内容撤掉
（状态机回跳、注入关闭后内容消失、定位恢复逻辑误清）。如果确实
是故障已清除，定位标志应在清除点之后持续为真，而不是只在末帧
闪现一次；只闪现一次仍会被判回退，这是契约不是误伤。

<a id="settle-density"></a>
## 三、settle 密度：去重后另算一份

进入 OFF 之前必须证明车辆真的停稳保持过：速度绝对值 ≤0.1 m/s，
停稳帧 ≥4 帧（有时间戳时 3 帧加跨度 ≥0.75 秒也可），且停稳段
时间证据完整：

- 相邻采样间隔 ≤0.75 秒，平均间隔 ≤0.5 秒（名义采样 0.25 秒，
  密度至少要有名义的一半）；
- 覆盖跨度 ≥0.75 秒，每个间隔至多计 0.375 秒——中间的大空洞
  不能算作保持时长；
- 时基单步或累计倒退超过 0.75 秒、或出现两次以上倒退，判无据；
- 时间戳半缺席判无据；全缺席时才退回帧数口径（名义采样假设）。

**去重与聚类规则**：密度与覆盖还要按去重后的时间戳另算一份，
同一时刻的复制样本只算一个采样点；间隔 ≤0.1 秒（含恰 0.1 秒整点）的近同刻样本聚类
合并为一个采样纪元（epoch），微扰复制（给复制帧加几毫秒偏移）
同样不发放密度。去重/聚类后平均间隔超过 0.5 秒，或覆盖不足
0.75 秒，判停稳无据（报错含 `without proven settle` 并点名纪元数
与平均纪元间隔）。

自纠方向：查采样链路为什么丢帧、重复帧或时间戳停滞（记录器
重放、采样线程卡顿、时间基冻结），而不是在夹具里复制帧凑密度。
真实停稳保持 0.75 秒以上、采样不断档，自然满足本节全部条件。

<a id="ci-strict-attestation"></a>
## 四、CI strict 证明：信号在场，strict 必须开

### 规则

构建配置时，只要检测到任一 CI 平台注入的运行器（runner）信号，
且其值不是假值（空、`OFF`、`FALSE`、`NO`、`N`、`0` 不算信号），
就证明这次配置发生在 CI 里，此时 `KUN_STRICT_DEPS` 必须为 ON，
否则配置直接失败：

```text
CI attestation failed: runner signal <信号名>=<值> is present
but KUN_STRICT_DEPS is OFF. ...
```

信号集（任一在场即成立，互为冗余）：

| 信号 | 来源 |
|------|------|
| `GITHUB_ACTIONS` | GitHub Actions |
| `GITHUB_WORKFLOW` | GitHub Actions |
| `GITHUB_RUN_ID` | GitHub Actions 每次运行的编号 |
| `RUNNER_OS` | GitHub Actions 运行器操作系统 |
| `RUNNER_NAME` | GitHub Actions 运行器名称 |
| `GITLAB_CI` | GitLab CI |
| `JENKINS_URL` | Jenkins |
| `BUILDKITE` | Buildkite |
| `CI` | 多数 CI 平台的通用标志 |

判定只看最终状态（信号在场 + strict 关闭），不看 strict 是被哪种
写法关掉的，也与环境变量里声明的意图无关。这是故意的：靠静态
扫描枚举「关 strict 的写法」永远枚举不完，证明层改判据后，扫描
没认出的写法也当场被拦。

### 为什么擦信号、拼写组合会被拦

<a id="strict-off-spelling"></a>

以下形态在 CI 里都会以同一条 `CI attestation failed` 失败，
不需要逐个认识：

- 步骤级环境覆盖把 strict 设为 OFF；
- 向 `$GITHUB_ENV` 写 `KUN_STRICT_DEPS=OFF` 影响后续步骤；
- `-U` 通配清除缓存、缓存脚本（`-C`）预置 OFF、带引号的
  `-D` 覆盖、工具链文件强制覆盖缓存；
- 环境意图与缓存被同一种写法一起清掉，导致环境/缓存对账双双
  沉默——对账看不见意图时，CI 证明仍然看得见运行器信号。

擦除信号本身也被拦：工作流与脚本里给上述信号赋值或擦除
（`env:` 块赋值、`export`、`unset`、PowerShell `$env:` 赋值、
CMake `set(ENV{...})`、向 `$GITHUB_ENV` 写信号）会被负例门禁
点名报错；变量间接擦除（unset $s 循环、env -u $s、${X:-CI} 默认值、引号拼接信号名、nameref、反引号命令替换拼名、Python `environ` 通用擦除（`clear()`、非字面下标 `pop`/`del`、env dict 推导过滤、environ 副本 `pop`）、perl/ruby/node 的 ENV 删除）同样按通用形态拦截，合法的 unset FOO、env -u FOO 与整行注释提及不受影响。读取信号（判断是否在 CI、打印日志）不受影响。多信号
冗余加赋值扫描是纵深：擦掉一个信号还有其他信号，成批擦除会被
扫描拦下。
用 `eval`、base64、xxd 等混淆构造擦信号或关 strict 属评审红线：scanner 不追混淆枚举，代码评审发现即拦，不以「扫描没报」为合规依据。

另外一条既有对账仍然有效：环境变量 `KUN_STRICT_DEPS=ON` 声明了
严格意图、但缓存实际值是 OFF 时，配置同样失败（报错含
`environment intent is ON but the CMake cache value is OFF`）。
两条规则分工：对账防「声明与实际不一致」，CI 证明防「声明本身
被一起擦掉」。

<a id="local-off-boundary"></a>
## 五、本地 OFF 的合法边界：为什么本地能过、CI 不过

strict 关闭在本地是合法的，边界只有一条：**没有 CI 信号**。

| 场景 | 结果 |
|------|------|
| 本地无 CI 信号，strict 默认 OFF 或显式 OFF | 合法，依赖不一致只警告 |
| 本地无 CI 信号，strict ON | 合法，提前按 CI 口径自查 |
| CI 信号在场，strict ON | 合法，CI 的正常形态 |
| CI 信号在场，strict OFF（任何写法） | 配置失败，见第四节 |
| 只有 `CI=false`、无其他信号，strict OFF | 合法，`CI=false` 不算信号 |
| 本地 shell 里残留了 CI 信号（如手动导出过 `CI=true`），strict OFF | 按 CI 处理而失败；清掉残留信号或改开 strict |

所以「本地能过、CI 不过」不是 CI 误杀：本地 OFF 时依赖版本漂移
只是警告，CI 要求 strict 是为了让漂移在合并前暴露。CI 报错时
正确的自纠顺序是：

1. 确认工作流传了 `-DKUN_STRICT_DEPS=ON`（或环境变量为 ON 且
   脚本正确转发），并删掉任何把 strict 改回 OFF 的覆盖；
2. 如果开 strict 后因依赖版本不一致失败，去修依赖本身（切回
   锁定版本、清理工作树），不要关 strict 绕过；
3. 想在本地复现 CI 判定：临时带上一个信号再配置，例如
   `GITHUB_ACTIONS=true cmake -S . -B build -DKUN_STRICT_DEPS=OFF`
   应失败，改成 `=ON` 应通过（依赖本身满足锁定时）。

<a id="failure-self-correction"></a>
## 六、报错速查

| 报错关键句 | 契约节 | 第一动作 |
|------------|--------|----------|
| `countdown tolerance stacking` | [一、超时总预算](#evaluator-tolerance-budget) | 查倒计时速率与 MRM 触发时机 |
| `MRM entered at countdown ... remaining over a ... exit sampling interval` | [一、超时总预算](#evaluator-tolerance-budget) | 查 MRM 是否提前触发、出口采样间隔 |
| `beyond the OFF flicker tolerance` | [二、OFF 闪烁门禁](#off-flicker-gate) | 按坏帧帧号查终态内容回退 |
| `without proven settle` | [三、settle 密度](#settle-density) | 查采样丢帧/重复帧/时间戳停滞 |
| `CI attestation failed` | [四、CI strict 证明](#ci-strict-attestation) | CI 里开 strict，删 OFF 覆盖 |
| `environment intent is ON but the CMake cache value is OFF` | [四、CI strict 证明](#ci-strict-attestation) | 删清除/覆盖缓存的写法 |

实现位置：评估器判定在 `ci/evaluators/demo_evaluator.py`，CI 证明
与环境/缓存对账在 `cmake/KunDepContract.cmake`，负例矩阵在
`ci/gates/build_deps_negative_check.py` 与评估器单测里。契约数值
以本文为准；改数值时本文与实现同改。
