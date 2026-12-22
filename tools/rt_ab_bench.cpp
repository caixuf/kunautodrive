// rt_ab_bench.cpp — KunAutoDrive flowcoro 提升线 AB 量化 bench(独立程序,不进 CMake)
//
// 背景:
//   旧模式 = node_pump 固定 200us 轮询 + 相对 sleep(sleep_for(period) 不扣工作,
//            或手写自适应 sleep(period - work))
//   新模式 = flowcoro rt::periodic_tick(PeriodicSchedule 绝对网格, MissPolicy::Skip)
//            + rt::RtExecutor::idle_wait_hint(cap) + rt::JitterRecorder
//
// 场景:
//   1 周期漂移/抖动: 20Hz, 每拍 ~3ms 忙工作, 10s。
//     旧 = sleep_for(50ms) 不扣工作(pem/bev/perception 现状) + 固定 200us pump
//     新 = periodic_tick(50ms, Skip) + idle_wait_hint(1ms)
//   2 自适应旧法 vs periodic_tick: 每 20 拍注入一次 80ms stall(该拍工作=80ms), 10s。
//     旧 = sleep(period - work)(behavior/flowsim 现状), 新 = periodic_tick Skip。
//     报新法 miss/skipped 统计、stall 后恢复拍数与相位误差。
//   3 空闲 CPU: 10Hz 周期任务(两臂同一任务,只换 pump), 各 5s。
//     旧 = 固定 sleep 200us; 新 = idle_wait_hint(cap=1ms / cap=5ms)。
//     报 getrusage 进程 CPU 时间与 host wakeup(循环迭代)次数。
//   4 消息延迟代价: 外部线程随机间隔 post_ready, cap=200us vs cap=1ms,
//     报 resume 延迟 p50/p95/p999/max。idle_wait_hint 无唤醒机制,
//     cap 即外部事件最坏响应延迟——本场景量化放大 cap 的代价。
//
// 编译(在 kun-rt-upgrade 目录下; flowcoro 头文件取 work-merge 新 main):
//   g++ -O2 -std=c++20 -Wall -Wextra -pthread -I ../work-merge/include
//       tools/rt_ab_bench.cpp -o /tmp/rt_ab_bench -latomic
//   (rt_executor/rt_jitter 为 header-only inline 实现, 无需链 flowcoro src;
//    -latomic 是 logger.h 的 atomic 操作所需, 实测缺了链接不过)
// 运行: /tmp/rt_ab_bench            全量约 60s
//       RT_AB_QUICK=1 /tmp/rt_ab_bench   冒烟(时长缩短, 数字不可引用)
//
// 口径说明:
//   - 忙工作用 steady_clock deadline 自旋模拟(保证 ~3ms/80ms 占用, 与机器速度无关)。
//   - 累计漂移 = 最后一拍实际时刻 - 理想网格时刻(旧: t0+(n-1)*P; 新: origin+n*P)。
//   - 周期分位数喂相邻拍起始时刻差给 JitterRecorder; n~200 时 p999 基本等于 max。
//   - 云 VM 抖动大: 绝对值仅供 AB 相对比较, 不代表真机/工控机数值。

#include "flowcoro/rt_executor.h"
#include "flowcoro/rt_jitter.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <vector>

#include <sys/resource.h>
#include <unistd.h>

namespace rt = flowcoro::rt;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

// ---------------- 基础工具 ----------------

volatile std::uint64_t g_sink = 0;

// 忙工作: 自旋到 deadline, 模拟一拍的真实计算占用。
void busy_work(std::chrono::nanoseconds d) {
    const auto end = Clock::now() + d;
    std::uint64_t x = g_sink;
    while (Clock::now() < end) {
        for (int i = 0; i < 200; ++i) x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    }
    g_sink = x;
}

double ms_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

double cpu_seconds() {
    struct rusage ru {};
    getrusage(RUSAGE_SELF, &ru);
    auto tv = [](const timeval& t) { return t.tv_sec + t.tv_usec / 1e6; };
    return tv(ru.ru_utime) + tv(ru.ru_stime);
}

bool quick_mode() {
    const char* v = std::getenv("RT_AB_QUICK");
    return v && v[0] == '1';
}

// ---------------- host pump ----------------

enum class PumpMode { Fixed200us, Hint };

struct PumpResult {
    std::uint64_t wakeups = 0;   // host 循环迭代(= sleep 次数, 含 hint=0 的忙转)
    std::uint64_t sleeps = 0;    // 真正 sleep 的次数
    double wall_s = 0;
    double cpu_s = 0;
};

// 跑 duration 的 host 循环: run() + 按模式 sleep; 到期 request_stop 并 shutdown 收尾。
// CPU/wall 只统计主循环段(不含 shutdown)。
PumpResult run_host(rt::RtExecutor& exec, std::chrono::milliseconds duration,
                    PumpMode mode, std::chrono::microseconds cap) {
    PumpResult r;
    const double cpu0 = cpu_seconds();
    const auto t0 = Clock::now();
    const auto end = t0 + duration;
    while (Clock::now() < end && !exec.is_finished()) {
        exec.run();
        ++r.wakeups;
        std::chrono::microseconds hint =
            (mode == PumpMode::Fixed200us) ? std::chrono::microseconds(200)
                                           : exec.idle_wait_hint(cap);
        if (hint.count() > 0) {
            ++r.sleeps;
            std::this_thread::sleep_for(hint);
        }
    }
    r.wall_s = std::chrono::duration<double>(Clock::now() - t0).count();
    r.cpu_s = cpu_seconds() - cpu0;
    exec.request_stop();
    // shutdown: 反复 run 直到帧全部销毁; 加超时兜底防 bench 挂死。
    const auto guard = Clock::now() + 5s;
    while (!exec.is_finished() && Clock::now() < guard) {
        exec.run();
        std::this_thread::sleep_for(200us);
    }
    if (!exec.is_finished())
        std::printf("  !! shutdown 超时, 仍有任务未结束\n");
    return r;
}

// 跑到 executor 自然 finished(场景4: 任务收满 N 条后 co_return)。
PumpResult run_host_until_finished(rt::RtExecutor& exec, PumpMode mode,
                                   std::chrono::microseconds cap,
                                   std::chrono::seconds timeout) {
    PumpResult r;
    const double cpu0 = cpu_seconds();
    const auto t0 = Clock::now();
    const auto end = t0 + timeout;
    while (!exec.is_finished() && Clock::now() < end) {
        exec.run();
        ++r.wakeups;
        std::chrono::microseconds hint =
            (mode == PumpMode::Fixed200us) ? std::chrono::microseconds(200)
                                           : exec.idle_wait_hint(cap);
        if (hint.count() > 0) {
            ++r.sleeps;
            std::this_thread::sleep_for(hint);
        }
    }
    r.wall_s = std::chrono::duration<double>(Clock::now() - t0).count();
    r.cpu_s = cpu_seconds() - cpu0;
    if (!exec.is_finished())
        std::printf("  !! 等待 finished 超时\n");
    return r;
}

// ---------------- 周期任务状态与协程 ----------------

struct TickRecord {
    Clock::time_point at;                 // 本拍起始时刻
    Clock::time_point ideal;              // 理想网格时刻(旧法按 t0+i*P 回填)
    std::uint64_t index = 0;              // 新法网格序号; 旧法为拍序 i
    bool stall_tick = false;              // 本拍注入了 stall
    std::chrono::nanoseconds stall_lateness{0};  // 新法 TickInfo::stall_lateness
    bool missed = false;
    std::uint64_t skipped_before = 0;
};

struct PeriodicState {
    std::vector<TickRecord> ticks;
    rt::PeriodicSchedule sched;
    explicit PeriodicState(std::chrono::milliseconds period)
        : sched(period, rt::MissPolicy::Skip) {}
};

// 旧法 A: 相对 sleep(period), 不扣工作时间。
rt::RtTask task_old_relative(rt::StopToken stop, std::vector<TickRecord>& ticks,
                             std::chrono::milliseconds period,
                             std::chrono::milliseconds work) {
    while (!stop.requested()) {
        TickRecord rec;
        rec.at = Clock::now();
        rec.index = ticks.size();
        ticks.push_back(rec);
        busy_work(work);
        co_await rt::sleep_for(period);
    }
}

// 旧法 B: 手写自适应 sleep(period - work); work>=period 时 sleep<=0 立即下一拍。
// stall_every>0 时每 stall_every 拍把工作换成 stall_work。
rt::RtTask task_old_adaptive(rt::StopToken stop, std::vector<TickRecord>& ticks,
                             std::chrono::milliseconds period,
                             std::chrono::milliseconds work,
                             int stall_every, std::chrono::milliseconds stall_work) {
    std::uint64_t i = 0;
    while (!stop.requested()) {
        const bool stall = stall_every > 0 && (i % static_cast<std::uint64_t>(stall_every) == static_cast<std::uint64_t>(stall_every - 1));
        TickRecord rec;
        rec.at = Clock::now();
        rec.index = i;
        rec.stall_tick = stall;
        ticks.push_back(rec);
        const auto t0 = Clock::now();
        busy_work(stall ? stall_work : work);
        const auto elapsed = Clock::now() - t0;
        const auto rest = std::chrono::duration_cast<std::chrono::nanoseconds>(period) - elapsed;
        if (rest.count() > 0) co_await rt::sleep_for(rest);
        ++i;
    }
}

// 新法: periodic_tick 绝对网格 Skip; stall 注入同上。
rt::RtTask task_new_periodic(PeriodicState& st, std::chrono::milliseconds work,
                             int stall_every, std::chrono::milliseconds stall_work) {
    std::uint64_t i = 0;
    while (true) {
        rt::TickInfo info = co_await rt::periodic_tick(st.sched);
        if (info.index == 0) co_return;  // stop 取消
        const bool stall = stall_every > 0 && (i % static_cast<std::uint64_t>(stall_every) == static_cast<std::uint64_t>(stall_every - 1));
        TickRecord rec;
        rec.at = Clock::now();
        rec.ideal = info.deadline;
        rec.index = info.index;
        rec.stall_tick = stall;
        rec.stall_lateness = info.stall_lateness;
        rec.missed = info.missed;
        rec.skipped_before = info.skipped_before;
        st.ticks.push_back(rec);
        busy_work(stall ? stall_work : work);
        ++i;
    }
}

// ---------------- 周期结果分析 ----------------

struct PeriodAnalysis {
    std::size_t n = 0;
    double freq_hz = 0;        // (n-1)/(t_last-t_first)
    double drift_ms = 0;       // t_last - ideal_last
    double max_phase_ms = 0;   // max |t_i - ideal_i|
    rt::JitterReport period;   // 相邻拍间隔分布
};

PeriodAnalysis analyze(std::vector<TickRecord>& ticks, std::chrono::milliseconds period,
                       bool ideal_from_record) {
    PeriodAnalysis a;
    a.n = ticks.size();
    if (a.n == 0) return a;
    if (!ideal_from_record) {
        // 旧法理想网格: t0 + i*P
        for (std::size_t i = 0; i < ticks.size(); ++i)
            ticks[i].ideal = ticks[0].at + period * static_cast<long long>(i);
    }
    if (a.n >= 2) {
        const double span_s =
            std::chrono::duration<double>(ticks.back().at - ticks.front().at).count();
        a.freq_hz = static_cast<double>(a.n - 1) / span_s;
        rt::JitterRecorder rec(8192);
        for (std::size_t i = 1; i < ticks.size(); ++i)
            rec.record(std::chrono::duration_cast<std::chrono::nanoseconds>(
                ticks[i].at - ticks[i - 1].at));
        a.period = rec.report();
    }
    a.drift_ms = ms_between(ticks.back().ideal, ticks.back().at);
    for (const auto& t : ticks)
        a.max_phase_ms = std::max(a.max_phase_ms, std::fabs(ms_between(t.ideal, t.at)));
    return a;
}

void print_period_row(const char* label, const PeriodAnalysis& a, double expected_ticks) {
    std::printf("  %-28s 拍数=%zu (期望~%.0f) 实际频率=%.3fHz 累计漂移=%+.2fms "
                "最大相位误差=%.2fms\n",
                label, a.n, expected_ticks, a.freq_hz, a.drift_ms, a.max_phase_ms);
    std::printf("  %-28s 周期 p50=%.3fms p95=%.3fms p999=%.3fms max=%.3fms "
                "mean=%.3fms (n=%zu)\n",
                "", rt::ns_to_ms(a.period.p50), rt::ns_to_ms(a.period.p95),
                rt::ns_to_ms(a.period.p999), rt::ns_to_ms(a.period.max),
                rt::ns_to_ms(a.period.mean), a.period.n);
}

// stall 后恢复分析: 每个 stall 拍之后, 相位误差回到 <2ms 需要几拍;
// 报各次 stall 后第一拍相位误差、恢复拍数(未恢复记 -1)与最终相位。
void print_stall_recovery(const char* label, const std::vector<TickRecord>& ticks) {
    std::printf("  %s stall 恢复明细:\n", label);
    int stall_no = 0;
    for (std::size_t i = 0; i < ticks.size(); ++i) {
        if (!ticks[i].stall_tick) continue;
        ++stall_no;
        double phase_next = 0;
        long recover = -1;
        if (i + 1 < ticks.size())
            phase_next = ms_between(ticks[i + 1].ideal, ticks[i + 1].at);
        for (std::size_t j = i + 1; j < ticks.size(); ++j) {
            if (std::fabs(ms_between(ticks[j].ideal, ticks[j].at)) < 2.0) {
                recover = static_cast<long>(j - i);
                break;
            }
            if (ticks[j].stall_tick) break;  // 下一次 stall 前未恢复
        }
        std::printf("    stall#%d @拍%zu: 下一拍相位误差=%+.2fms 恢复(<2ms)=%s\n",
                    stall_no, i, phase_next,
                    recover < 0 ? "未恢复(相位永久偏移)" : (std::to_string(recover) + "拍").c_str());
    }
    if (!ticks.empty())
        std::printf("    最终相位误差=%+.2fms\n",
                    ms_between(ticks.back().ideal, ticks.back().at));
}

// ---------------- 场景 1 ----------------

void scenario1(std::chrono::milliseconds dur) {
    const auto period = 50ms, work = 3ms;
    std::printf("\n== 场景1 周期漂移/抖动: 20Hz period=50ms work=3ms 时长=%lldms ==\n",
                static_cast<long long>(dur.count()));
    const double expected = dur.count() / 50.0;

    {   // 旧: sleep_for(50ms) 不扣工作 + 固定 200us pump
        std::vector<TickRecord> ticks;
        rt::RtExecutor exec;
        exec.spawn(task_old_relative(exec.stop_token(), ticks, period, work), "old-rel");
        PumpResult p = run_host(exec, dur, PumpMode::Fixed200us, 200us);
        auto a = analyze(ticks, period, false);
        print_period_row("旧 sleep_for(period)", a, expected);
        std::printf("  %-28s host wakeups=%llu (固定200us轮询) miss计数=无(手写无统计)\n",
                    "", static_cast<unsigned long long>(p.wakeups));
    }
    {   // 新: periodic_tick Skip + idle_wait_hint(1ms)
        PeriodicState st(period);
        rt::RtExecutor exec;
        exec.spawn(task_new_periodic(st, work, 0, 0ms), "new-periodic");
        PumpResult p = run_host(exec, dur, PumpMode::Hint, 1ms);
        auto a = analyze(st.ticks, period, true);
        print_period_row("新 periodic_tick Skip", a, expected);
        const auto& s = st.sched.stats();
        const auto ts = exec.timer_stats();
        std::printf("  %-28s host wakeups=%llu (hint cap=1ms) stats: ticks=%llu misses=%llu "
                    "skipped=%llu catchups=%llu max_lateness=%.3fms | timer fired=%llu late(>=1ms)=%llu\n",
                    "", static_cast<unsigned long long>(p.wakeups),
                    static_cast<unsigned long long>(s.ticks),
                    static_cast<unsigned long long>(s.misses),
                    static_cast<unsigned long long>(s.skipped),
                    static_cast<unsigned long long>(s.catchups),
                    rt::ns_to_ms(s.max_lateness),
                    static_cast<unsigned long long>(ts.fired),
                    static_cast<unsigned long long>(ts.late));
    }
}

// ---------------- 场景 2 ----------------

void scenario2(std::chrono::milliseconds dur) {
    const auto period = 50ms, work = 3ms, stall_work = 80ms;
    const int stall_every = 20;
    std::printf("\n== 场景2 自适应旧法 vs periodic_tick: 20Hz work=3ms 每%d拍注入%dms stall 时长=%lldms ==\n",
                stall_every, static_cast<int>(stall_work.count()),
                static_cast<long long>(dur.count()));
    std::printf("  注: miss_threshold 默认=period=50ms; 80ms stall 使下一拍迟到约30ms(<50ms),\n"
                "      按定义不计 miss、不跳拍——看 max_lateness 与相位恢复, 别只看 miss 数。\n");
    const double expected = dur.count() / 50.0;

    {
        std::vector<TickRecord> ticks;
        rt::RtExecutor exec;
        exec.spawn(task_old_adaptive(exec.stop_token(), ticks, period, work,
                                     stall_every, stall_work), "old-adaptive");
        PumpResult p = run_host(exec, dur, PumpMode::Fixed200us, 200us);
        auto a = analyze(ticks, period, false);
        print_period_row("旧 sleep(period-work)", a, expected);
        std::printf("  %-28s host wakeups=%llu miss计数=无(手写无统计, stall 静默吞掉)\n",
                    "", static_cast<unsigned long long>(p.wakeups));
        print_stall_recovery("旧法", ticks);
    }
    {
        PeriodicState st(period);
        rt::RtExecutor exec;
        exec.spawn(task_new_periodic(st, work, stall_every, stall_work), "new-periodic");
        PumpResult p = run_host(exec, dur, PumpMode::Hint, 1ms);
        auto a = analyze(st.ticks, period, true);
        print_period_row("新 periodic_tick Skip", a, expected);
        const auto& s = st.sched.stats();
        std::printf("  %-28s host wakeups=%llu stats: ticks=%llu misses=%llu skipped=%llu "
                    "catchups=%llu max_lateness=%.3fms total_lateness=%.3fms\n",
                    "", static_cast<unsigned long long>(p.wakeups),
                    static_cast<unsigned long long>(s.ticks),
                    static_cast<unsigned long long>(s.misses),
                    static_cast<unsigned long long>(s.skipped),
                    static_cast<unsigned long long>(s.catchups),
                    rt::ns_to_ms(s.max_lateness), rt::ns_to_ms(s.total_lateness));
        print_stall_recovery("新法", st.ticks);
    }
}

// ---------------- 场景 3 ----------------

void scenario3(std::chrono::milliseconds dur) {
    const auto period = 100ms;  // 10Hz
    std::printf("\n== 场景3 空闲 CPU: 10Hz 周期任务(两臂同一任务,只换 pump) 各%lldms ==\n",
                static_cast<long long>(dur.count()));
    struct Arm { const char* label; PumpMode mode; std::chrono::microseconds cap; };
    const Arm arms[] = {
        {"旧 固定 sleep 200us", PumpMode::Fixed200us, 200us},
        {"新 idle_wait_hint cap=1ms", PumpMode::Hint, 1ms},
        {"新 idle_wait_hint cap=5ms", PumpMode::Hint, 5ms},
    };
    for (const auto& arm : arms) {
        PeriodicState st(period);
        rt::RtExecutor exec;
        exec.spawn(task_new_periodic(st, 0ms, 0, 0ms), "idle-10hz");
        PumpResult p = run_host(exec, dur, arm.mode, arm.cap);
        std::printf("  %-28s 任务拍数=%zu wall=%.2fs 进程CPU=%.3fs (%.2f%% 单核) "
                    "host wakeups=%llu sleeps=%llu wakeup率=%.0f/s\n",
                    arm.label, st.ticks.size(), p.wall_s, p.cpu_s,
                    p.wall_s > 0 ? 100.0 * p.cpu_s / p.wall_s : 0.0,
                    static_cast<unsigned long long>(p.wakeups),
                    static_cast<unsigned long long>(p.sleeps),
                    p.wall_s > 0 ? p.wakeups / p.wall_s : 0.0);
    }
    std::printf("  注: getrusage 为进程级(含主线程外开销); 本场景无外部线程, 差值即 pump 代价。\n");
}

// ---------------- 场景 4 ----------------

struct PostState {
    std::atomic<std::coroutine_handle<>> slot{nullptr};
    std::atomic<bool> parked{false};
    std::atomic<std::int64_t> post_ns{0};  // steady_clock ns(相对 epoch)
    rt::JitterRecorder latency{8192};
    int target = 0;
};

struct ExternalWait {
    PostState& s;
    bool await_ready() noexcept { return false; }
    template <typename Promise>
    void await_suspend(std::coroutine_handle<Promise> h) noexcept {
        s.slot.store(std::coroutine_handle<>(h), std::memory_order_release);
        s.parked.store(true, std::memory_order_release);
    }
    void await_resume() noexcept {}
};

rt::RtTask task_post_receiver(PostState& s) {
    for (int i = 0; i < s.target; ++i) {
        co_await ExternalWait{s};
        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                Clock::now().time_since_epoch()).count();
        s.latency.record(std::chrono::nanoseconds(now_ns - s.post_ns.load(std::memory_order_acquire)));
    }
}

void scenario4(int samples) {
    std::printf("\n== 场景4 消息延迟代价: 外部线程随机间隔(2~7ms) post_ready, 每臂 %d 条 ==\n",
                samples);
    std::printf("  注: idle_wait_hint 无唤醒机制, post_ready 不叫醒正按 hint 睡眠的 host;\n"
                "      cap 即外部事件最坏响应延迟。run_blocking 有 CV 唤醒, 不在本场景。\n");
    struct Arm { const char* label; std::chrono::microseconds cap; };
    const Arm arms[] = {
        {"cap=200us", 200us},
        {"cap=1ms", 1ms},
    };
    for (const auto& arm : arms) {
        PostState s;
        s.target = samples;
        rt::RtExecutor exec;
        exec.spawn(task_post_receiver(s), "post-receiver");
        std::thread producer([&] {
            std::mt19937 rng(42);  // 固定种子: 两臂同分布、同序列
            std::uniform_int_distribution<int> dist(2000, 7000);
            for (int i = 0; i < samples; ++i) {
                std::this_thread::sleep_for(std::chrono::microseconds(dist(rng)));
                while (!s.parked.load(std::memory_order_acquire))
                    std::this_thread::sleep_for(50us);
                s.parked.store(false, std::memory_order_release);
                s.post_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    Clock::now().time_since_epoch()).count(),
                                std::memory_order_release);
                exec.post_ready(s.slot.load(std::memory_order_acquire));
            }
        });
        PumpResult p = run_host_until_finished(exec, PumpMode::Hint, arm.cap, 30s);
        producer.join();
        const auto r = s.latency.report();
        std::printf("  %-12s n=%zu resume延迟 p50=%.1fus p95=%.1fus p999=%.1fus max=%.1fus "
                    "mean=%.1fus | host wakeups=%llu wall=%.2fs\n",
                    arm.label, r.n,
                    r.p50.count() / 1000.0, r.p95.count() / 1000.0,
                    r.p999.count() / 1000.0, r.max.count() / 1000.0,
                    r.mean.count() / 1000.0,
                    static_cast<unsigned long long>(p.wakeups), p.wall_s);
    }
}

}  // namespace

int main() {
    const bool quick = quick_mode();
    std::printf("rt_ab_bench: Kun 旧模式(node_pump 200us + 相对/自适应 sleep) vs "
                "新模式(periodic_tick Skip + idle_wait_hint)\n");
    std::printf("环境: hardware_concurrency=%u 编译器=%s 模式=%s\n",
                std::thread::hardware_concurrency(),
#ifdef __VERSION__
                __VERSION__,
#else
                "unknown",
#endif
                quick ? "QUICK(冒烟,数字不可引用)" : "全量");
    std::printf("警告: 云 VM 抖动大, 绝对值仅供 AB 相对比较。\n");

    scenario1(quick ? 2000ms : 10000ms);
    scenario2(quick ? 3000ms : 10000ms);
    scenario3(quick ? 1500ms : 5000ms);
    scenario4(quick ? 60 : 400);

    std::printf("\n完成。sink=%llu\n", static_cast<unsigned long long>(g_sink));
    return 0;
}
