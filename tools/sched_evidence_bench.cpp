// sched_evidence_bench.cpp — KunAutoDrive 调度确定性证据 bench(独立程序,不进 CMake)
//
// 用仓内锁定的 flowcoro pin(86ac4b3)的 rt::periodic_tick 绝对网格 +
// rt::JitterRecorder + rt::RtExecutor::idle_wait_hint,多速率周期节点同
// executor 共跑,量化:每节点 lateness(stall_lateness)分布 p50/p95/p99/
// p999/max、周期间隔分布、deadline miss(missed 计数与 miss 率)、
// skipped、累计漂移(末拍相位误差)、实际频率。
//
// 节点档位贴近管线:control 100Hz/0.5ms、fusion 50Hz/1.5ms、
// planning 20Hz/3ms、perception 10Hz/5ms、monitor 5Hz/1ms(忙工作自旋模拟)。
//
// 编译(仓根照抄,无占位符;先 cmake configure 按锁定 pin 拉 flowcoro):
//   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
//   g++ -O2 -std=c++20 -pthread -I build/_deps/flowcoro-src/include
//       tools/sched_evidence_bench.cpp -o /tmp/sched_evidence_bench -latomic
// 运行: /tmp/sched_evidence_bench --duration 600 --out-prefix docs/perf/data/run1
//       /tmp/sched_evidence_bench --duration 180 --load-threads 12 --out-prefix ...
//       /tmp/sched_evidence_bench --determinism 5
//
// determinism 模式:固定步长种子化流水线负载重复跑 N 次,每步输出进
// FNV-1a 哈希链,比对 N 次哈希是否逐位一致。注意:纯算术函数,不经
// periodic_tick/executor/线程,只证明算术确定性,不证明调度确定性;
// 整车场景级确定性另由 scenario_regression repeats 覆盖。

#include "flowcoro/rt_executor.h"
#include "flowcoro/rt_jitter.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>
#include <unistd.h>

namespace rt = flowcoro::rt;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

volatile std::uint64_t g_sink = 0;

void busy_work(std::chrono::nanoseconds d) {
    const auto end = Clock::now() + d;
    std::uint64_t x = g_sink;
    while (Clock::now() < end) {
        for (int i = 0; i < 200; ++i)
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    }
    g_sink = x;
}

double cpu_seconds() {
    struct rusage ru {};
    getrusage(RUSAGE_SELF, &ru);
    auto tv = [](const timeval& t) { return t.tv_sec + t.tv_usec / 1e6; };
    return tv(ru.ru_utime) + tv(ru.ru_stime);
}

struct NodeSpec {
    const char* name;
    int period_ms;
    double work_ms;
};

struct TickRow {
    std::uint64_t index;
    double t_s;          // 相对 bench 起点
    double lateness_ms;  // stall_lateness
    double interval_ms;  // 与上一拍起始间隔(首拍 0)
    bool missed;
    std::uint64_t skipped_before;
};

struct NodeState {
    NodeSpec spec;
    rt::PeriodicSchedule sched;
    rt::JitterRecorder late_rec{65536};
    rt::JitterRecorder interval_rec{65536};
    std::vector<TickRow> rows;
    Clock::time_point last_at{};
    Clock::time_point first_at{};
    Clock::time_point last_deadline{};
    bool have_last = false;
    explicit NodeState(NodeSpec s)
        : spec(s), sched(std::chrono::milliseconds(s.period_ms),
                          rt::MissPolicy::Skip) {}
};

Clock::time_point g_t0;

rt::RtTask node_task(NodeState& st) {
    while (true) {
        rt::TickInfo info = co_await rt::periodic_tick(st.sched);
        if (info.index == 0) co_return;
        const auto now = Clock::now();
        if (!st.have_last) st.first_at = now;
        TickRow row;
        row.index = info.index;
        row.t_s = std::chrono::duration<double>(now - g_t0).count();
        row.lateness_ms = rt::ns_to_ms(info.stall_lateness);
        row.interval_ms =
            st.have_last
                ? std::chrono::duration<double, std::milli>(now - st.last_at)
                      .count()
                : 0.0;
        row.missed = info.missed;
        row.skipped_before = info.skipped_before;
        st.rows.push_back(row);
        st.late_rec.record(info.stall_lateness);
        if (st.have_last)
            st.interval_rec.record(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - st.last_at));
        st.last_at = now;
        st.last_deadline = info.deadline;
        st.have_last = true;
        busy_work(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::duration<double, std::milli>(st.spec.work_ms)));
    }
}

std::string json_escape(const char* s) { return std::string(s); }

void print_report_json(FILE* f, const char* key, const rt::JitterReport& r,
                       bool last) {
    std::fprintf(f,
                 "      \"%s\": {\"n\": %zu, \"retained\": %zu, \"dropped\": %llu, "
                 "\"min_ms\": %.4f, \"p50_ms\": %.4f, \"p95_ms\": %.4f, "
                 "\"p99_ms\": %.4f, \"p999_ms\": %.4f, \"max_ms\": %.4f, "
                 "\"mean_ms\": %.4f, \"stddev_ms\": %.4f, \"histogram\": [",
                 key, r.n, r.retained, (unsigned long long)r.dropped,
                 rt::ns_to_ms(r.min), rt::ns_to_ms(r.p50), rt::ns_to_ms(r.p95),
                 rt::ns_to_ms(r.p99), rt::ns_to_ms(r.p999), rt::ns_to_ms(r.max),
                 rt::ns_to_ms(r.mean), rt::ns_to_ms(r.stddev));
    for (std::size_t i = 0; i < r.histogram.size(); ++i)
        std::fprintf(f, "%s%llu", i ? ", " : "",
                     (unsigned long long)r.histogram[i]);
    std::fprintf(f, "]}%s\n", last ? "" : ",");
}

// ---------------- determinism ----------------
// 固定步长流水线:感知->融合->规划->控制的种子化数值负载,每步输出哈希链。
std::uint64_t determinism_run(std::uint64_t seed, int steps) {
    std::uint64_t h = 1469598103934665603ULL;
    auto mix = [&](std::uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    std::uint64_t rng = seed;
    auto next = [&]() {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        return rng >> 33;
    };
    double ego_x = 0, ego_v = 8.0, fused = 0, plan = 0;
    for (int i = 0; i < steps; ++i) {
        const double meas = (next() % 10000) / 10000.0 - 0.5;
        fused = 0.7 * fused + 0.3 * (ego_x + meas);
        plan = fused + ego_v * 0.5;
        const double ctrl = std::max(-3.0, std::min(3.0, (plan - ego_x) * 0.1));
        ego_v += ctrl * (1.0 / 60.0);
        ego_x += ego_v * (1.0 / 60.0);
        std::uint64_t bits;
        std::memcpy(&bits, &ego_x, 8);
        mix(bits);
        std::memcpy(&bits, &fused, 8);
        mix(bits);
    }
    return h;
}

}  // namespace

int main(int argc, char** argv) {
    int duration_s = 60;
    int load_threads = 0;
    int determinism_n = 0;
    std::string out_prefix;
    for (int i = 1; i < argc; ++i) {
        auto arg = [&](const char* name) {
            return std::strcmp(argv[i], name) == 0 && i + 1 < argc;
        };
        if (arg("--duration")) duration_s = std::atoi(argv[++i]);
        else if (arg("--load-threads")) load_threads = std::atoi(argv[++i]);
        else if (arg("--determinism")) determinism_n = std::atoi(argv[++i]);
        else if (arg("--out-prefix")) out_prefix = argv[++i];
    }

    if (determinism_n > 0) {
        const int steps = 3600;  // 60Hz x 60s
        std::uint64_t first = 0;
        bool all_same = true;
        for (int i = 0; i < determinism_n; ++i) {
            const auto h = determinism_run(0xC0FFEEULL, steps);
            std::printf("determinism run %d/%d steps=%d hash=%016llx\n", i + 1,
                        determinism_n, steps, (unsigned long long)h);
            if (i == 0) first = h;
            else if (h != first) all_same = false;
        }
        std::printf("determinism verdict: %s (%d/%d identical)\n",
                    all_same ? "IDENTICAL" : "DIVERGED", determinism_n,
                    determinism_n);
        return all_same ? 0 : 1;
    }

    // 背景负载线程(高负载复测):纯自旋,占满指定核数。
    std::atomic<bool> load_stop{false};
    std::vector<std::thread> loaders;
    for (int i = 0; i < load_threads; ++i) {
        loaders.emplace_back([&] {
            std::uint64_t x = 1;
            while (!load_stop.load(std::memory_order_relaxed)) {
                for (int k = 0; k < 100000; ++k)
                    x = x * 6364136223846793005ULL + 1;
            }
            g_sink = x;
        });
    }

    const NodeSpec specs[] = {
        {"control_100hz", 10, 0.5}, {"fusion_50hz", 20, 1.5},
        {"planning_20hz", 50, 3.0}, {"perception_10hz", 100, 5.0},
        {"monitor_5hz", 200, 1.0},
    };
    std::vector<NodeState> nodes;
    nodes.reserve(5);
    for (auto s : specs) nodes.emplace_back(s);

    // 每节点独立 executor+宿主线程(贴近节点宿主一节点一线程);--shared
    // 则五节点共一个 executor 单线程,量化串行排队代价。
    const bool shared = std::getenv("SCHED_SHARED") != nullptr;
    std::vector<std::unique_ptr<rt::RtExecutor>> execs;
    if (shared) {
        execs.push_back(std::make_unique<rt::RtExecutor>());
        for (auto& n : nodes) execs[0]->spawn(node_task(n), n.spec.name);
    } else {
        for (auto& n : nodes) {
            execs.push_back(std::make_unique<rt::RtExecutor>());
            execs.back()->spawn(node_task(n), n.spec.name);
        }
    }
    const double cpu0 = cpu_seconds();
    g_t0 = Clock::now();
    const auto end = g_t0 + std::chrono::seconds(duration_s);
    std::atomic<std::uint64_t> wakeups{0};
    std::vector<std::thread> hosts;
    for (auto& e : execs) {
        hosts.emplace_back([&] {
            while (Clock::now() < end && !e->is_finished()) {
                e->run();
                wakeups.fetch_add(1, std::memory_order_relaxed);
                auto hint = e->idle_wait_hint(1ms);
                if (hint.count() > 0) std::this_thread::sleep_for(hint);
            }
        });
    }
    for (auto& t : hosts) t.join();
    const double wall =
        std::chrono::duration<double>(Clock::now() - g_t0).count();
    const double cpu = cpu_seconds() - cpu0;
    for (auto& e : execs) e->request_stop();
    const auto guard = Clock::now() + 5s;
    for (auto& e : execs) {
        while (!e->is_finished() && Clock::now() < guard) {
            e->run();
            std::this_thread::sleep_for(200us);
        }
    }
    const std::uint64_t wakeups_v = wakeups.load();
    load_stop.store(true);
    for (auto& t : loaders) t.join();

    std::printf("wall=%.2fs cpu=%.2fs cpu_pct=%.1f wakeups=%llu load_threads=%d\n",
                wall, cpu, 100.0 * cpu / wall, (unsigned long long)wakeups_v,
                load_threads);
    for (auto& n : nodes) {
        auto st = n.sched.stats();
        auto late = n.late_rec.report();
        double freq = 0;
        if (n.rows.size() >= 2)
            freq = (n.rows.size() - 1) /
                   std::chrono::duration<double>(n.last_at - n.first_at)
                       .count();
        const double drift_ms =
            std::chrono::duration<double, std::milli>(n.last_at -
                                                      n.last_deadline)
                .count();
        std::printf(
            "%-16s ticks=%llu misses=%llu skipped=%llu miss_rate=%.5f%% "
            "freq=%.3fHz drift_last=%+.3fms late p50=%.3f p95=%.3f p99=%.3f "
            "p999=%.3f max=%.3f mean=%.3f std=%.3f (ms, n=%zu)\n",
            n.spec.name, (unsigned long long)st.ticks,
            (unsigned long long)st.misses, (unsigned long long)st.skipped,
            st.ticks ? 100.0 * (double)st.misses / (double)st.ticks : 0.0,
            freq, drift_ms, rt::ns_to_ms(late.p50), rt::ns_to_ms(late.p95),
            rt::ns_to_ms(late.p99), rt::ns_to_ms(late.p999),
            rt::ns_to_ms(late.max), rt::ns_to_ms(late.mean),
            rt::ns_to_ms(late.stddev), late.n);
    }

    if (!out_prefix.empty()) {
        const std::string json_path = out_prefix + ".json";
        const std::string csv_path = out_prefix + ".csv";
        FILE* f = std::fopen(json_path.c_str(), "w");
        if (!f) { std::perror(json_path.c_str()); return 2; }
        std::fprintf(f,
                     "{\n  \"duration_s\": %d, \"wall_s\": %.3f, \"cpu_s\": %.3f, "
                     "\"load_threads\": %d, \"wakeups\": %llu,\n  \"nodes\": [\n",
                     duration_s, wall, cpu, load_threads,
                     (unsigned long long)wakeups_v);
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            auto& n = nodes[i];
            auto st = n.sched.stats();
            double freq = 0;
            if (n.rows.size() >= 2)
                freq = (n.rows.size() - 1) /
                       std::chrono::duration<double>(n.last_at - n.first_at)
                           .count();
            const double drift_ms =
                std::chrono::duration<double, std::milli>(n.last_at -
                                                          n.last_deadline)
                    .count();
            std::fprintf(f,
                         "    {\n      \"name\": \"%s\", \"period_ms\": %d, "
                         "\"work_ms\": %.2f, \"ticks\": %llu, \"misses\": %llu, "
                         "\"skipped\": %llu, \"miss_rate_pct\": %.6f, "
                         "\"freq_hz\": %.4f, \"drift_last_ms\": %.4f,\n",
                         json_escape(n.spec.name).c_str(), n.spec.period_ms,
                         n.spec.work_ms, (unsigned long long)st.ticks,
                         (unsigned long long)st.misses,
                         (unsigned long long)st.skipped,
                         st.ticks ? 100.0 * (double)st.misses / (double)st.ticks
                                  : 0.0,
                         freq, drift_ms);
            print_report_json(f, "lateness", n.late_rec.report(), false);
            print_report_json(f, "interval", n.interval_rec.report(), true);
            std::fprintf(f, "    }%s\n", i + 1 < nodes.size() ? "," : "");
        }
        std::fprintf(f, "  ]\n}\n");
        std::fclose(f);

        FILE* c = std::fopen(csv_path.c_str(), "w");
        if (!c) { std::perror(csv_path.c_str()); return 2; }
        std::fprintf(c, "node,index,t_s,lateness_ms,interval_ms,missed,skipped_before\n");
        for (auto& n : nodes)
            for (auto& r : n.rows)
                std::fprintf(c, "%s,%llu,%.6f,%.4f,%.4f,%d,%llu\n",
                             n.spec.name, (unsigned long long)r.index, r.t_s,
                             r.lateness_ms, r.interval_ms, r.missed ? 1 : 0,
                             (unsigned long long)r.skipped_before);
        std::fclose(c);
        std::printf("wrote %s and %s\n", json_path.c_str(), csv_path.c_str());
    }
    return 0;
}
