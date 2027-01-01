# 调度确定性证据账 — 2027-01-02 实测

对标 CyberRT 同层的核心差异化是确定性实时调度。本账用仓内锁定的
flowcoro pin `86ac4b3` 的 `rt::periodic_tick` 绝对网格 +
`rt::JitterRecorder` + `RtExecutor::idle_wait_hint` 真跑量化，
不引用模拟数字。

## TL;DR 结论表

机器口径（全表通用）：家里 WSL，i5-12600KF / 16 线程可见 / 30GB，
非实时内核、未绑核、未提优先级，同机有其他开发线并行（每批
loadavg——系统 1/5/15 分钟平均排队任务数三元组——随批记录）。
绝对值是普通 Linux/WSL 口径，不冒充工控机/车规数值。

| 结论 | 关键数字 | 口径 |
|---|---|---|
| 600s 长跑尾部守得住 | 四档 p99 ≤0.389ms，monitor 档 p99 3.032ms（同机毛刺抬升，其 p95 仅 0.111ms）；deadline miss（迟到满周期）仅 100Hz 档 6/59999 应到拍 = 0.010%，其余四档 0；末拍漂移 <0.1ms 不累积 | 五档周期节点（100/50/20/10/5Hz），2027-01-02 01:39–01:49 CST，第二批 |
| 60s 基线干净 | 五档 p99 ≤0.116ms；p999 四档 ≤0.161ms，perception 档 p999=1.621ms（n=599，nearest-rank 下即单点 max 毛刺）；miss 三口径全 0、末拍相位误差 <0.06ms | 同上五档，第一批 |
| 高负载破防线在高频档 | 12 自旋线程超订（loadavg 冲到 35.34）下 100Hz 迟到满周期 miss 1.767%（完成超周期 1.995%、丢拍率 2.383%）、50Hz 0.645%（0.811%/0.778%），≤20Hz 档三口径 ≤0.028% 且频率不丢；退化在尾部不在中位（p50 仍 ≤0.283ms，monitor 除外） | 180s，第三批；压尾部需绑核 + 实时优先级，属部署口径未做 |
| 单 executor 串行是排队源 | 五节点共单 executor 时后排节点 p50 偏移最高 10.070ms（monitor），miss 仅 1 次 | 60s，第四批；生产形态一节点一 executor |
| 确定性分两层，不混账 | 算术负载层（纯算术函数，不经调度器）固定步长重复 10/10 哈希逐位一致，只证明算术确定性、不证明调度确定性；整车场景 straight_road ×5 全 PASS 但数值小幅漂移（纵向位移极差 2.07m），不是逐位确定 | 确定性扩样 + 整车场景级两节 |
| 未验项明说 | 跨机传输、QNX、绑核/实时优先级下的尾部、场景级逐位确定（需 sim-time 驱动整栈）均未验 | 残差与口径节 |

## 方法

- Bench：`tools/sched_evidence_bench.cpp`（独立程序，不进 CMake，
  编译命令见复现节，已照抄亲验）。五档周期节点周期/忙工作时长
  取管线量级：control 100Hz/0.5ms、fusion 50Hz/1.5ms、
  planning 20Hz/3ms、perception 10Hz/5ms、monitor 5Hz/1ms。
  **负载代表性降格明说**：忙工作是纯自旋，无内存/IO/IPC/消息传递，
  每节点独立线程，五档利用率合计约 24% 单核（5/7.5/6/5/0.5%）；
  本账测的是**绝对网格唤醒精度与超订退化**，不是全管线在共享
  内存总线+算法真实负载下的调度表现，后者未测。
- 每节点独立 executor + 宿主线程，`idle_wait_hint(1ms)` pump（空闲等待提示：有活立刻跑、无活睡到下一截止期，宿主线程以 1ms 为上限轮询唤醒执行器）。
- lateness 口径 = `TickInfo::stall_lateness`（每拍实际执行时刻相对绝对网格时刻的迟到量，不截断的真实 stall 幅度）。
  **分位数口径**：本账全表为 nearest-rank（排序后取第
  ceil(q·n) 个样本），2027-01-02 由 raw CSV 复算。注：
  JitterRecorder 自带分位数是 `floor(q*(n-1))` 截断索引，小样本
  p999 会吞掉最大值、系统性低估尾部；raw JSON 里仍是 recorder
  原始口径，本报告与 README 头条数字已全部改 nearest-rank，
  两处对不上时以本报告复算为准。
- **miss 三口径**（分母一律应到拍数 = 已执行 ticks + skipped）：
  ①迟到满周期 `lateness >= period`；②完成超周期
  `lateness + 忙工作时长 > period`（含执行时间）；③skipped
  丢拍率（`MissPolicy::Skip` 跳过的拍数/应到拍数，是管线实际
  丢帧口径）。旧账 miss 率分母用已执行 ticks，已按应到拍重算。
- p50 地板说明：`idle_wait_hint(1ms)` pump 的 1ms 轮询使
  lateness 地板约 50–70µs，各档 p50 0.05–0.07ms 是唤醒机制
  地板，不是网格精度上限。
- 机器：家里 WSL（i5-12600KF，16 线程可见，30GB），非实时内核、
  未绑核、未提优先级；同机有其他开发线在跑，loadavg 随每批记录。
  绝对值是普通 Linux/WSL 口径，不冒充工控机/车规数值。

## 第一批：60s 基线（2027-01-02 01:37 CST）

loadavg 起 1.48/3.54/2.18，止 1.04/3.04/2.09。原始数据
`docs/perf/raw/sched_60s_20270102.{json,csv}`。

| 节点 | ticks | miss | skipped | 实际频率 | 末拍漂移 | lateness p50 (ms) | p95 (ms) | p99 (ms) | p999 (ms) | max (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| control 100Hz | 5999 | 0 | 0 | 100.000Hz | +0.058ms | 0.057 | 0.074 | 0.092 | 0.136 | 0.488 |
| fusion 50Hz | 2999 | 0 | 0 | 50.000Hz | +0.011ms | 0.026 | 0.066 | 0.088 | 0.161 | 0.312 |
| planning 20Hz | 1199 | 0 | 0 | 20.000Hz | +0.053ms | 0.034 | 0.072 | 0.094 | 0.147 | 0.157 |
| perception 10Hz | 599 | 0 | 0 | 10.000Hz | +0.040ms | 0.050 | 0.086 | 0.116 | 1.621 | 1.621 |
| monitor 5Hz | 299 | 0 | 0 | 5.000Hz | +0.054ms | 0.051 | 0.090 | 0.101 | 0.126 | 0.126 |

结论：五档 p99 全部 ≤0.116ms；p999 四档 ≤0.161ms，
perception 档 p999=1.621ms——n=599 时 nearest-rank p999 即
最大值，该档出现一次 1.621ms 单点毛刺（同机其他线干扰，
未达 100ms 周期 miss 线），小样本 p999 本质是 max 读数，
不作尾部分布结论。miss 三口径（迟到满周期/完成超周期/
丢拍率）五档全 0，频率锁网格、末拍相位误差 <0.06ms 不累积。

进程 CPU 18.06s/60s（模拟忙工作本身占大头）；host wakeups（宿主线程被唤醒轮询的次数）
276,859（5 宿主合计，1ms hint cap 的轮询代价）。

## 确定性（算术负载层，不经调度器）

固定步长 60Hz×3600 步种子化流水线负载重复 5 次，输出哈希链
逐位一致：`cfe0b9acdafa4536` ×5，verdict IDENTICAL（判定结论：各次哈希全同）。
哈希对象：种子 `0xC0FFEE` 的 LCG 伪随机测量噪声驱动感知→融合→规划→控制数值链，每步把自车纵向位置 `ego_x` 与融合状态 `fused` 的 double 位模式喂入 FNV-1a 64 位哈希链；比的是整条 3600 步状态轨迹的逐位一致性，不是单个终值。
**口径降格明说**：`determinism_run` 是纯算术函数（种子 LCG +
双精度流水线），不经 periodic_tick/executor/线程，重复一致
只证明**算术确定性**，不证明调度确定性。真调度确定性证据
只有 lock-step 60=60（2026-12-21 旧账）与整车场景包络
（下文 straight_road ×5）。

## 后续批次

600s 长跑、高负载、单 executor、确定性扩样见下文第二至四批。
跨机/QNX 仍未验，不在本账冒充。

## 第二批：600s 长跑（2027-01-02 01:39–01:49 CST）

loadavg 起 1.29/2.76/2.05，止 5.32/3.41/2.72（同机其他开发线在跑）。
原始数据 `docs/perf/raw/sched_600s_20270102.{json,csv}`（CSV 5.4MB）。

| 节点 | ticks | miss | miss率 | 实际频率 | 末拍漂移 | p50 (ms) | p95 (ms) | p99 (ms) | p999 (ms) | max (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| control 100Hz | 59993 | 6 | 0.010% | 99.990Hz | +0.056ms | 0.061 | 0.091 | 0.126 | 1.584 | 17.982 |
| fusion 50Hz | 29999 | 0 | 0 | 50.000Hz | +0.094ms | 0.068 | 0.096 | 0.136 | 2.569 | 7.972 |
| planning 20Hz | 11999 | 0 | 0 | 20.000Hz | +0.061ms | 0.060 | 0.096 | 0.134 | 1.626 | 15.992 |
| perception 10Hz | 5999 | 0 | 0 | 10.000Hz | +0.072ms | 0.066 | 0.100 | 0.389 | 3.592 | 5.810 |
| monitor 5Hz | 2999 | 0 | 0 | 5.000Hz | +0.088ms | 0.071 | 0.111 | 3.032 | 6.534 | 7.066 |

读法：p99 四档 ≤0.389ms，monitor 档 p99 被同机
干扰毛刺抬到 3.032ms（其 p95 只有 0.111ms）；10 分钟里只有
100Hz 档出现 6 次迟到满周期 miss（6/59999 应到拍=0.010%，
完成超周期同为 6 次、丢拍率同为 0.010%，其余四档三口径
全 0；每次跳 1 拍、Skip 后
立即回网格，末拍漂移仍 <0.1ms——不累积）。max 毛刺 5.8–18.0ms
五档同现，是同机其他线抢占的整机 stall，不是调度器自身漂移：
频率与末拍相位全程锁网格。

## 第三批：高负载复测（12 自旋线程，180s，01:49–01:53 CST）

12 个纯自旋线程占核 + 同机其他线，loadavg 冲到 35.34/17.76/8.28
（16 线程机器严重超订）。原始数据
`docs/perf/raw/sched_load12_180s_20270102.{json,csv}`。

| 节点 | ticks | 应到拍 | 迟到满周期 miss | 完成超周期 miss | 丢拍率 | 实际频率 | p50 (ms) | p95 (ms) | p99 (ms) | p999 (ms) | max (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| control 100Hz | 17570 | 17999 | 318 (1.767%) | 359 (1.995%) | 429 (2.383%) | 97.616Hz | 0.058 | 6.451 | 13.050 | 35.326 | 86.930 |
| fusion 50Hz | 8929 | 8999 | 58 (0.645%) | 73 (0.811%) | 70 (0.778%) | 49.611Hz | 0.053 | 9.199 | 15.851 | 42.682 | 80.503 |
| planning 20Hz | 3598 | 3599 | 1 (0.028%) | 1 (0.028%) | 1 (0.028%) | 19.995Hz | 0.283 | 8.637 | 15.868 | 34.011 | 54.342 |
| perception 10Hz | 1799 | 1799 | 0 | 0 | 0 | 10.000Hz | 0.051 | 11.712 | 18.717 | 35.249 | 35.351 |
| monitor 5Hz | 899 | 899 | 0 | 0 | 0 | 5.000Hz | 5.512 | 12.396 | 20.770 | 43.806 | 43.806 |

诚实结论：非实时内核、无绑核无优先级下，整机超订时高频档先破：
100Hz 迟到满周期 miss 1.767%、完成超周期 1.995%、丢拍率
2.383%（管线实际丢帧口径）；50Hz 三口径 0.645%/0.811%/
0.778%；≤20Hz 档三口径均 ≤0.028% 且
频率不丢。p50 仍 ≤0.283ms（monitor 除外 5.512ms）——退化在尾部
不在中位。Skip 策略下 miss 只跳拍不雪崩，末拍漂移 ≤0.488ms。
要把高频档尾部压下去，路径是绑核 + `SCHED_FIFO`（Linux 实时先进先出调度策略）/优先级继承，
属部署口径而非调度网格本身；本账不冒充已做。

## 第四批：五节点共单 executor（60s，01:53–01:54 CST）

`SCHED_SHARED=1`，单线程串行五档。原始数据
`docs/perf/raw/sched_shared_60s_20270102.{json,csv}`。
结果：迟到满周期 miss 仅 control 1 次（1/5999 应到拍=
0.017%，完成超周期同 1 次、丢拍 2 拍=0.033%，其余四档
三口径全 0），但出现系统性排队偏移——
同相位对齐时后排节点等前排忙工作：fusion p50 0.561ms、
planning 2.015ms、perception 5.068ms、monitor 10.070ms。
结论：单 executor 串行是排队延迟源，生产形态应一节点一
executor/线程（第一批口径）或做相位错开；网格不累积漂移，
相位偏移即排队延迟本身。

## 确定性扩样

算术负载层 determinism 扩到 10 次：哈希 `cfe0b9acdafa4536`
×10 逐位一致——再次明说，这是纯算术函数重复一致，不经
调度器，不作调度确定性证据。整车场景级
`scenario_regression --only straight_road --repeats 5`
结果见后续补记。

## 复现

编译（无占位符，仓根目录照抄；第一步 cmake configure 按仓内
锁定 pin `86ac4b3` 把 flowcoro 拉到 `build/_deps/flowcoro-src`，
2027-01-02 照抄亲验 rc=0、determinism 2 次哈希一致）：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
g++ -O2 -std=c++20 -pthread -I build/_deps/flowcoro-src/include \
  tools/sched_evidence_bench.cpp -o /tmp/sched_evidence_bench -latomic
```

各批运行（out-prefix 决定 raw json/csv 落点，本账入仓在 `docs/perf/raw/`）：

```bash
/tmp/sched_evidence_bench --duration 60  --out-prefix docs/perf/raw/sched_60s_20270102
/tmp/sched_evidence_bench --duration 600 --out-prefix docs/perf/raw/sched_600s_20270102
/tmp/sched_evidence_bench --duration 180 --load-threads 12 --out-prefix docs/perf/raw/sched_load12_180s_20270102
SCHED_SHARED=1 /tmp/sched_evidence_bench --duration 60 --out-prefix docs/perf/raw/sched_shared_60s_20270102
/tmp/sched_evidence_bench --determinism 10
python3 ci/evaluators/scenario_regression.py --only straight_road --repeats 5
```

## README 回填映射（同分支落地）

- 实测表三行：600s 长跑 p99/miss 率、高负载破防线、算术确定性 10/10 + 场景 ×5，数字与 TL;DR 同口径（nearest-rank、miss 三口径、机器/负载/采样量标注）。
- 诚实边界句：删「p99/p999 长跑还没测」，改为已测口径 + 尾部毛刺与未绑核边界。
- 残差表：p99 行改已测并链本报告；确定性行改算术层 10/10（不经调度器）+ 场景 5/5，下一步改为 sim-time 整栈逐位确定。

## 残差与口径

- 跨机传输、QNX 未验；本账只覆盖单机调度网格。
- 未绑核、未提优先级、非实时内核：尾部数字是普通 WSL 口径，
  工控机部署需另测。
- 同机多线并行开发，毛刺含整机抢占成分，已逐批记录 loadavg。
- host wakeups 长跑 2,752,934/600s（5 宿主，1ms hint cap）；
  放大 cap 降 wakeup 的代价已由 rt_ab_bench 场景 4 量化。

## 整车场景级确定性（straight_road ×5，01:55–02:01 CST）

`scenario_regression.py --only straight_road --repeats 5`，
全栈真跑 45s 场景五次，5/5 PASS（exit=0），原始合并结果 41.8MB/约 144 万行不进 git（证据价值在下表
五跑指标），入仓摘要
`docs/perf/raw/straight_road_repeats5_20270102.summary.json`
含末跑 run/metrics/summary 全字段 + 原文件 sha256 与字节数；
复现命令见复现节，重跑可再生成原始文件。

| 跑次 | samples | x_delta_m（纵向位移，m） | avg_speed_mps | lane_keep_worst_offset_m |
|---:|---:|---:|---:|---:|
| 1 | 180 | 294.515 | 6.496 | 0.067 |
| 2 | 180 | 293.202 | 6.478 | 0.091 |
| 3 | 181 | 293.601 | 6.467 | 0.301 |
| 4 | 179 | 292.448 | 6.449 | 0.509 |
| 5 | 181 | 293.637 | 6.474 | 0.088 |

诚实口径：场景级不是逐位确定——demo 路径是墙钟驱动，
x_delta 极差 2.07m（0.7%）、avg_speed 极差 0.047m/s、
worst lane offset 在 0.067–0.509m 间漂。结论是「行为包络
5/5 稳定 PASS、数值小幅漂移」，不是 lock-step（仿真时钟锁步推进、同输入必同输出）逐位一致；
逐位一致只在固定步长算术负载层（上文 determinism 10/10，
纯算术不经调度器）成立。
要场景级逐位确定，需 sim-time/lock-step 驱动整栈，登记为残差。
