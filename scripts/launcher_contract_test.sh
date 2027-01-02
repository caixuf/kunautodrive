#!/bin/bash
# launcher_contract_test.sh — ⑥ 启动成败契约负例测试（2026-12-18 第一刀）
#
# 验证 flow_launcher / flow_node_host 的启动成败契约：
#   - 必需节点（缺省）任一 dlopen/校验/init/start 失败或多进程子进程
#     异常退出 → launcher 非零退出并点名，不启动残缺 pipeline
#   - 可选节点须配置显式 "optional": true，失败只降级（退 0 + DEGRADED 点名）
#   - flow_node_host 插件失败非零退出，ABI 校验与 dlopen 模式同口径
#   - depends 拓扑排序 / 未知依赖 / 环报错；auto_start=false 不启动；
#     scheduling 声明明确报错不静默吞
#   - 关停 SIGTERM 超时 SIGKILL 升级，不永久挂
#
# 用法: BUILD_DIR=build bash scripts/launcher_contract_test.sh
# 退出码: 0 = 全部通过, 非 0 = 有失败（逐项打印）
# 注: 尚未接入 CTest（CMake 归 ⑰ 构建契约线），先以独立脚本守契约。
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"
LAUNCHER="$BUILD_DIR/bin/flow_launcher"
NODE_HOST="$BUILD_DIR/bin/flow_node_host"
[ -x "$LAUNCHER" ] && [ -x "$NODE_HOST" ] || {
    echo "FAIL: $LAUNCHER / $NODE_HOST not built"; exit 1; }

TMP="$(mktemp -d /tmp/launcher_contract.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT
PASS=0; FAIL=0

# ── 假插件：一个源文件按 FAKE_MODE 编出不同失败形态 ──
cat > "$TMP/fake_plugin.c" <<'EOF'
#include "node_plugin.h"
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
/* FAKE_MODE: 0=good 1=init fail 2=start fail 3=bad abi 4=no cleanup hook
 *            5=wedge (ignore SIGTERM) 6=stop wedge (ignore SIGTERM + stop hangs)
 *            7=grandchild ignoring SIGTERM 8=slow start fail (2s)
 *            9=slow start ok (5s) 10=die by SIGALRM 2s after start
 *            11=setsid grandchild ignoring SIGTERM
 *            12=setsid grandchild obeying SIGTERM
 *            13=grandchild exits at once (zombie in group)
 *            14=setsid grandchild ignoring SIGTERM + leader SIGALRM
 *            15=300 setsid grandchildren ignoring SIGTERM (capacity)
 *            16=setsid grandchild forks ignoring child on SIGTERM
 *            17=fork-on-TERM chain (each gen delays 0.7s, forks
 *               next gen on SIGTERM, last gen ignores SIGTERM)
 *            18=init wedge (pause forever in init)
 *            19=destructor wedge (pause forever in dlclose dtor)
 *            21=init fail + destructor wedge
 *            22=bad abi + destructor wedge (nested watchdog)
 *            23=no node_get_plugin symbol + destructor wedge
 *            24=slow ctor 1.5s + bad abi + slow dtor 1s
 * FAKE_HOOK_TRACE=<file> 时每钩子追加一行 init/start/stop/cleanup */
#ifndef FAKE_MODE
#define FAKE_MODE 0
#endif
static void hook_trace(const char* hook) {
    const char* tf = getenv("FAKE_HOOK_TRACE");
    if (!tf) return;
    FILE* f = fopen(tf, "a");
    if (f) { fprintf(f, "%s\n", hook); fclose(f); }
}
static int fake_init(MessageBus* b, Transport* t, DiscoveryManager* d,
                     Scheduler* s, const char* p) {
    (void)b; (void)t; (void)d; (void)s; (void)p;
    hook_trace("init");
    if (FAKE_MODE == 18) { for (;;) pause(); }
    return (FAKE_MODE == 1 || FAKE_MODE == 21) ? 3 : 0;
}
static void chain_handler(int sig) {
    (void)sig;
    const char* rem = getenv("FAKE_CHAIN_REMAINING");
    int remaining = rem ? atoi(rem) : 9;
    if (remaining <= 0) return;  /* 末代忽略 SIGTERM，等 SIGKILL */
    usleep(700000);  /* 每代熬 0.7s：10 代链总时长超旧单次宽限 */
    pid_t b = fork();
    if (b == 0) {
        setsid();
        /* handler 内 fork 的子代继承 SIGTERM 阻塞掩码，不解阻塞
         * 下一代永远收不到 TERM（链在第 2 代断，实测抓到）。 */
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, SIGTERM);
        sigprocmask(SIG_UNBLOCK, &unblock, NULL);
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", remaining - 1);
        setenv("FAKE_CHAIN_REMAINING", buf, 1);
        signal(SIGTERM, chain_handler);
        const char* pf = getenv("FAKE_GRANDCHILD_PIDFILE");
        if (pf) {
            FILE* f = fopen(pf, "a");
            if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
        }
        for (;;) pause();
    }
    _exit(0);
}
static void late_fork_handler(int sig) {
    (void)sig;
    pid_t b = fork();
    if (b == 0) {
        setsid();
        signal(SIGTERM, SIG_IGN);
        const char* pf = getenv("FAKE_LATE_PIDFILE");
        if (pf) {
            FILE* f = fopen(pf, "w");
            if (f) { fprintf(f, "%d", (int)getpid()); fclose(f); }
        }
        for (;;) pause();
    }
    _exit(0);  /* A 死于关停 TERM，B 临终成孤儿（末扫闭环面） */
}
static int fake_start(void) {
    hook_trace("start");
    if (FAKE_MODE == 15) {
        const char* pf = getenv("FAKE_GRANDCHILD_PIDFILE");
        for (int i = 0; i < 300; i++) {
            pid_t gc = fork();
            if (gc == 0) {
                setsid();
                signal(SIGTERM, SIG_IGN);
                if (pf) {
                    FILE* f = fopen(pf, "a");
                    if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
                }
                for (;;) pause();
            }
        }
        return 0;
    }
    if (FAKE_MODE == 17) {
        pid_t gc = fork();
        if (gc == 0) {
            setsid();
            signal(SIGTERM, chain_handler);
            const char* pf = getenv("FAKE_GRANDCHILD_PIDFILE");
            if (pf) {
                FILE* f = fopen(pf, "a");
                if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
            }
            for (;;) pause();
        }
        return 0;
    }
    if (FAKE_MODE == 16) {
        pid_t gc = fork();
        if (gc == 0) {
            setsid();
            signal(SIGTERM, late_fork_handler);
            const char* pf = getenv("FAKE_GRANDCHILD_PIDFILE");
            if (pf) {
                FILE* f = fopen(pf, "w");
                if (f) { fprintf(f, "%d", (int)getpid()); fclose(f); }
            }
            for (;;) pause();
        }
        return 0;
    }
    if (FAKE_MODE == 5 || FAKE_MODE == 6) signal(SIGTERM, SIG_IGN);
    if (FAKE_MODE == 7 || FAKE_MODE == 11 || FAKE_MODE == 12 ||
        FAKE_MODE == 13 || FAKE_MODE == 14) {
        pid_t gc = fork();
        if (gc == 0) {
            if (FAKE_MODE == 11 || FAKE_MODE == 12 || FAKE_MODE == 14)
                setsid();  /* 脱离进程组：组监督够不着（R4） */
            if (FAKE_MODE == 7 || FAKE_MODE == 11 || FAKE_MODE == 14)
                signal(SIGTERM, SIG_IGN);
            if (FAKE_MODE == 12)
                signal(SIGTERM, SIG_DFL);  /* host 的 handler 会被 fork 继承 */
            const char* pf = getenv("FAKE_GRANDCHILD_PIDFILE");
            if (pf) {
                FILE* f = fopen(pf, "w");
                if (f) { fprintf(f, "%d", (int)getpid()); fclose(f); }
            }
            if (FAKE_MODE == 13) _exit(0);  /* 组内僵尸，父不 wait */
            for (;;) pause();
        }
    }
    if (FAKE_MODE == 8) { sleep(2); return 7; }
    if (FAKE_MODE == 9) sleep(5);
    if (FAKE_MODE == 10 || FAKE_MODE == 14) alarm(2);
    return FAKE_MODE == 2 ? 7 : 0;
}
static void fake_stop(void) {
    hook_trace("stop");
    if (FAKE_MODE == 6) { for (;;) pause(); }
}
static void fake_cleanup(void) { hook_trace("cleanup"); }
static NodePlugin s_plugin = {
    .api_version = (FAKE_MODE == 3 || FAKE_MODE == 22 || FAKE_MODE == 24) ? 99u : NODE_PLUGIN_API_VERSION,
    .name = "fake", .version = "0.0.1", .description = "contract fake",
    .init = fake_init, .start = fake_start, .stop = fake_stop,
    .cleanup = FAKE_MODE == 4 ? NULL : fake_cleanup,
};
#if FAKE_MODE != 23
NODE_PLUGIN_EXPORT NodePlugin* node_get_plugin(void) { return &s_plugin; }
#endif
#if FAKE_MODE == 24
__attribute__((constructor)) static void fake_slow_ctor(void) {
    usleep(1500000);  /* 合法慢 dlopen：吃掉外层预算大半 */
}
__attribute__((destructor)) static void fake_slow_dtor(void) {
    usleep(1000000);  /* 合法慢 dlclose：各自在 2s 预算内 */
}
#endif
#if FAKE_MODE == 19 || FAKE_MODE == 21 || FAKE_MODE == 22 || FAKE_MODE == 23
__attribute__((destructor)) static void fake_dtor_wedge(void) {
    for (;;) pause();  /* dlclose 析构楔死（R8 H1 原形态） */
}
#endif
EOF
for m in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 21 22 23 24; do
    cc -shared -fPIC -DFAKE_MODE=$m -I"$ROOT/include" \
       "$TMP/fake_plugin.c" -o "$TMP/fake$m.so" || {
        echo "FAIL: cannot build fake plugin mode $m"; exit 1; }
done
GOOD="$TMP/fake0.so"; INITFAIL="$TMP/fake1.so"; STARTFAIL="$TMP/fake2.so"
BADABI="$TMP/fake3.so"; NOHOOK="$TMP/fake4.so"; WEDGE="$TMP/fake5.so"
WEDGE_STOP="$TMP/fake6.so"; GRANDCHILD="$TMP/fake7.so"
SLOWFAIL="$TMP/fake8.so"; SLOWOK="$TMP/fake9.so"; DYING="$TMP/fake10.so"
SETSID_WEDGE="$TMP/fake11.so"; SETSID_OK="$TMP/fake12.so"
ZOMBIE_GC="$TMP/fake13.so"; SETSID_DYING="$TMP/fake14.so"
MANY_SETSID="$TMP/fake15.so"; LATE_FORK="$TMP/fake16.so"
CHAIN="$TMP/fake17.so"; INITWEDGE="$TMP/fake18.so"
DTORWEDGE="$TMP/fake19.so"; INITFAIL_DTOR="$TMP/fake21.so"
BADABI_DTOR="$TMP/fake22.so"; NOSYMBOL_DTOR="$TMP/fake23.so"
SLOWLOAD_DTOR="$TMP/fake24.so"
MISSING="$TMP/does_not_exist.so"

# mkconfig <file> <node-json>...  每节点: name|library|extra-json-fragment
mkconfig() {
    local file="$1"; shift
    python3 - "$file" "$@" <<'PY'
import json, sys
procs = []
for spec in sys.argv[2:]:
    name, lib, extra = spec.split("|", 2)
    p = {"name": name, "library_path": lib, "auto_start": True,
         "subscribe": [], "publish": []}
    if extra:
        p.update(json.loads(extra))
    procs.append(p)
json.dump({"processes": procs}, open(sys.argv[1], "w"))
PY
}

# run_case <name> <expect:zero|nonzero> <grep-pattern> <cmd...>
# 注: logger 在 log_init 前被 fault_inject 抢先初始化到 stderr，
# launcher.log 实际不落盘（⑦ logger 面问题，已登记）；契约断言
# 以进程 stdout/stderr 捕获为准，日志目录仅作辅助。
run_case() {
    local name="$1" expect="$2" pattern="$3"; shift 3
    local logdir="$TMP/logs_$name"
    mkdir -p "$logdir"
    FLOW_LOG_DIR="$logdir" timeout -k 5s 30 "$@" > "$TMP/out_$name.log" 2>&1
    local rc=$?
    local ok=1
    # 字面量在左：build-deps gate 的变量名写面扫描 fail-closed，
    # 函数体内变量在左的等号比较形态会被判 variable-name write。
    if [ zero = "$expect" ] && [ $rc -ne 0 ]; then ok=0; fi
    if [ nonzero = "$expect" ] && [ $rc -eq 0 ]; then ok=0; fi
    if [ -n "$pattern" ] && ! grep -rq "$pattern" "$logdir" "$TMP/out_$name.log"; then
        ok=0
    fi
    if [ $ok -eq 1 ]; then
        PASS=$((PASS+1)); echo "PASS $name (rc=$rc)"
    else
        FAIL=$((FAIL+1)); echo "FAIL $name (rc=$rc expect=$expect pattern='$pattern')"
        tail -5 "$TMP/out_$name.log" 2>/dev/null | sed 's/^/    /'
    fi
}

cd "$ROOT" || exit 1

# ── dlopen 模式 ──
mkconfig "$TMP/c_good.json" "alpha|$GOOD|" "beta|$GOOD|"
run_case dlopen_all_good zero "all nodes running" \
    "$LAUNCHER" "$TMP/c_good.json" --duration 1
if grep -q "lifecycle audit (dlopen):.*cleaned=2.*leaked=0 violation=0" \
        "$TMP/out_dlopen_all_good.log"; then
    PASS=$((PASS+1)); echo "PASS dlopen_lifecycle_audit"
else
    FAIL=$((FAIL+1)); echo "FAIL dlopen_lifecycle_audit"
    grep "lifecycle" "$TMP/out_dlopen_all_good.log" | sed 's/^/    /'
fi

mkconfig "$TMP/c_missing_req.json" "alpha|$GOOD|" "ghost|$MISSING|"
run_case dlopen_missing_required nonzero "required node 'ghost' failed" \
    "$LAUNCHER" "$TMP/c_missing_req.json" --duration 1
# 必需失败时不许启动残缺 pipeline：alpha 不得被 start
if grep -q "started alpha" "$TMP/out_dlopen_missing_required.log"; then
    FAIL=$((FAIL+1)); echo "FAIL dlopen_missing_required_partial_start (alpha was started)"
else
    PASS=$((PASS+1)); echo "PASS dlopen_missing_required_no_partial_start"
fi

mkconfig "$TMP/c_missing_opt.json" "alpha|$GOOD|" "ghost|$MISSING|{\"optional\":true}"
run_case dlopen_missing_optional zero "DEGRADED.*ghost" \
    "$LAUNCHER" "$TMP/c_missing_opt.json" --duration 1

mkconfig "$TMP/c_initfail.json" "alpha|$GOOD|" "broken|$INITFAIL|"
run_case dlopen_init_fail nonzero "required node 'broken' failed: init" \
    "$LAUNCHER" "$TMP/c_initfail.json" --duration 1

mkconfig "$TMP/c_startfail.json" "alpha|$GOOD|" "broken|$STARTFAIL|"
run_case dlopen_start_fail nonzero "required node 'broken' failed: start" \
    "$LAUNCHER" "$TMP/c_startfail.json" --duration 1

mkconfig "$TMP/c_badabi.json" "alpha|$BADABI|"
run_case dlopen_bad_abi nonzero "incompatible plugin ABI" \
    "$LAUNCHER" "$TMP/c_badabi.json" --duration 1

mkconfig "$TMP/c_nohook.json" "alpha|$NOHOOK|"
run_case dlopen_missing_hook nonzero "missing lifecycle hook" \
    "$LAUNCHER" "$TMP/c_nohook.json" --duration 1

mkconfig "$TMP/c_nolib.json" "alpha||"
run_case dlopen_no_library nonzero "config.processes\[0\].library_path: must not be empty" \
    "$LAUNCHER" "$TMP/c_nolib.json" --duration 1

# auto_start=false 的节点不启动（其 library 缺失也不算失败）
mkconfig "$TMP/c_autostart.json" "alpha|$GOOD|" \
    "parked|$MISSING|{\"auto_start\":false}"
run_case dlopen_auto_start_false zero "skipped parked.*auto_start=false" \
    "$LAUNCHER" "$TMP/c_autostart.json" --duration 1

# depends 拓扑排序：beta 写在前面但依赖 alpha，alpha 必须先 loaded
mkconfig "$TMP/c_depends.json" "beta|$GOOD|{\"depends\":[\"alpha\"]}" "alpha|$GOOD|"
run_case dlopen_depends_order zero "all nodes running" \
    "$LAUNCHER" "$TMP/c_depends.json" --duration 1
a_line=$(grep -n "loaded  alpha" "$TMP/out_dlopen_depends_order.log" | head -1 | cut -d: -f1)
b_line=$(grep -n "loaded  beta" "$TMP/out_dlopen_depends_order.log" | head -1 | cut -d: -f1)
if [ -n "$a_line" ] && [ -n "$b_line" ] && [ "$a_line" -lt "$b_line" ]; then
    PASS=$((PASS+1)); echo "PASS dlopen_depends_alpha_first"
else
    FAIL=$((FAIL+1)); echo "FAIL dlopen_depends_alpha_first (alpha@$a_line beta@$b_line)"
fi

mkconfig "$TMP/c_dep_unknown.json" "alpha|$GOOD|{\"depends\":[\"nope\"]}"
run_case depends_unknown nonzero "depends on unknown node 'nope'" \
    "$LAUNCHER" "$TMP/c_dep_unknown.json" --duration 1

mkconfig "$TMP/c_dep_cycle.json" "alpha|$GOOD|{\"depends\":[\"beta\"]}" \
    "beta|$GOOD|{\"depends\":[\"alpha\"]}"
run_case depends_cycle nonzero "depends cycle" \
    "$LAUNCHER" "$TMP/c_dep_cycle.json" --duration 1

# depends 级联：必需节点依赖的可选节点没起来，必需节点也算失败
mkconfig "$TMP/c_cascade.json" "ghost|$MISSING|{\"optional\":true}" \
    "beta|$GOOD|{\"depends\":[\"ghost\"]}"
run_case dlopen_depends_cascade nonzero "required node 'beta' failed: dependency 'ghost'" \
    "$LAUNCHER" "$TMP/c_cascade.json" --duration 1
run_case multi_depends_cascade nonzero "required node 'beta' failed: dependency 'ghost'" \
    "$LAUNCHER" "$TMP/c_cascade.json" --multi --duration 5

mkconfig "$TMP/c_sched.json" "alpha|$GOOD|{\"scheduling\":{\"priority\":\"high\"}}"
run_case scheduling_declared nonzero "declares scheduling" \
    "$LAUNCHER" "$TMP/c_sched.json" --duration 1

# ── R2: start 阶段级联（可选依赖 start 失败，必需依赖者不得启动）──
mkconfig "$TMP/c_cascade_start.json" "dep|$STARTFAIL|{\"optional\":true}" \
    "main|$GOOD|{\"depends\":[\"dep\"]}"
run_case dlopen_cascade_start_fail nonzero \
    "required node 'main' failed: dependency 'dep' failed to start" \
    "$LAUNCHER" "$TMP/c_cascade_start.json" --duration 1
if grep -q "started main" "$TMP/out_dlopen_cascade_start_fail.log"; then
    FAIL=$((FAIL+1)); echo "FAIL dlopen_cascade_start_main_started"
else
    PASS=$((PASS+1)); echo "PASS dlopen_cascade_start_main_not_started"
fi
run_case multi_cascade_start_fail nonzero \
    "required node 'main' failed: dependency 'dep'" \
    "$LAUNCHER" "$TMP/c_cascade_start.json" --multi --duration 5

# ── R2: 零节点运行不得报 running 退 0 ──
mkconfig "$TMP/c_zero_opt.json" "only|$STARTFAIL|{\"optional\":true}"
run_case dlopen_zero_running nonzero "0 node(s) running" \
    "$LAUNCHER" "$TMP/c_zero_opt.json" --duration 1
mkconfig "$TMP/c_zero_opt_multi.json" "only|$MISSING|{\"optional\":true}"
run_case multi_zero_running nonzero "0 node process(es) running" \
    "$LAUNCHER" "$TMP/c_zero_opt_multi.json" --multi --duration 2

# ── R2: 类型错误不静默吞 ──
mkconfig "$TMP/c_type_autostart.json" "alpha|$GOOD|{\"auto_start\":\"false\"}"
run_case type_auto_start_string nonzero "config.processes\[0\].auto_start: expected bool" \
    "$LAUNCHER" "$TMP/c_type_autostart.json" --duration 1
mkconfig "$TMP/c_type_sched.json" "alpha|$GOOD|{\"scheduling\":\"high\"}"
run_case type_scheduling_string nonzero "config.processes\[0\].scheduling: expected object" \
    "$LAUNCHER" "$TMP/c_type_sched.json" --duration 1
mkconfig "$TMP/c_priority0.json" "alpha|$GOOD|{\"priority\":0}"
run_case priority_zero_declared nonzero "declares priority" \
    "$LAUNCHER" "$TMP/c_priority0.json" --duration 1

# parked 节点声明 scheduling 不拖死整批
mkconfig "$TMP/c_parked_sched.json" "alpha|$GOOD|" \
    "parked|$GOOD|{\"auto_start\":false,\"scheduling\":{\"priority\":\"high\"}}"
run_case parked_scheduling_ok zero "all nodes running" \
    "$LAUNCHER" "$TMP/c_parked_sched.json" --duration 1

# ── R2: topic/depends 超限真拒绝（声明真值，非截断后计数）──
python3 - "$TMP/c_topic_overflow.json" "$GOOD" <<'PYEOF'
import json, sys
pub = [{"topic": f"t{i}", "type": "x"} for i in range(17)]
json.dump({"processes": [{"name": "alpha", "library_path": sys.argv[2],
                          "auto_start": True, "publish": pub,
                          "subscribe": []}]}, open(sys.argv[1], "w"))
PYEOF
run_case topic_overflow nonzero "config.processes\[0\].publish: too many entries: 17 publish topics declared by node 'alpha', limit is 16" \
    "$LAUNCHER" "$TMP/c_topic_overflow.json" --duration 1
python3 - "$TMP/c_deps_overflow.json" "$GOOD" <<'PYEOF'
import json, sys
procs = [{"name": f"n{i}", "library_path": sys.argv[2],
          "auto_start": True, "publish": [], "subscribe": []}
         for i in range(9)]
procs.append({"name": "main", "library_path": sys.argv[2],
              "auto_start": True, "publish": [], "subscribe": [],
              "depends": [f"n{i}" for i in range(9)]})
json.dump({"processes": procs}, open(sys.argv[1], "w"))
PYEOF
run_case depends_overflow nonzero "config.processes\[9\].depends: too many entries: 9 depends declared by node 'main', limit is 8" \
    "$LAUNCHER" "$TMP/c_deps_overflow.json" --duration 1

# ── flow_node_host 直跑 ──
run_case host_good zero "running" "$NODE_HOST" "$TMP/c_good.json" alpha 1
mkconfig "$TMP/c_host_initfail.json" "broken|$INITFAIL|"
run_case host_init_fail nonzero "init() returned" \
    "$NODE_HOST" "$TMP/c_host_initfail.json" broken 1
mkconfig "$TMP/c_host_badabi.json" "alpha|$BADABI|"
run_case host_bad_abi nonzero "incompatible plugin ABI" \
    "$NODE_HOST" "$TMP/c_host_badabi.json" alpha 1
mkconfig "$TMP/c_host_missing.json" "ghost|$MISSING|"
run_case host_missing_lib nonzero "dlopen .* failed" \
    "$NODE_HOST" "$TMP/c_host_missing.json" ghost 1

# ── 多进程模式 ──
run_case multi_all_good zero "all nodes started" \
    "$LAUNCHER" "$TMP/c_good.json" --multi --duration 2
run_case multi_missing_required nonzero "required node 'ghost' failed" \
    "$LAUNCHER" "$TMP/c_missing_req.json" --multi --duration 5
run_case multi_missing_optional zero "DEGRADED" \
    "$LAUNCHER" "$TMP/c_missing_opt.json" --multi --duration 2

# 杀子进程：必需节点被 SIGKILL，launcher 须非零退出并点名
logdir="$TMP/logs_multi_kill"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" "$LAUNCHER" "$TMP/c_good.json" --multi --duration 30 \
    > "$TMP/out_multi_kill.log" 2>&1 &
launcher_pid=$!
child_pid=""
for _ in $(seq 1 50); do
    child_pid=$(grep -o "started alpha .*pid=[0-9]*" "$TMP/out_multi_kill.log" 2>/dev/null \
                | head -1 | grep -o "[0-9]*$")
    [ -n "$child_pid" ] && break
    sleep 0.2
done
if [ -n "$child_pid" ]; then kill -9 "$child_pid"; fi
wait $launcher_pid; rc=$?
if [ -n "$child_pid" ] && [ $rc -ne 0 ] && \
   grep -q "required node 'alpha' failed: killed by signal 9" "$TMP/out_multi_kill.log"; then
    PASS=$((PASS+1)); echo "PASS multi_kill_child (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_kill_child (rc=$rc child=$child_pid)"
    tail -5 "$TMP/out_$name.log" 2>/dev/null | sed 's/^/    /'
fi

# 关停楔死：子进程忽略 SIGTERM，launcher 须超时 SIGKILL 升级而非永久挂
mkconfig "$TMP/c_wedge.json" "wedged|$WEDGE|"
logdir="$TMP/logs_multi_wedge"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=2 \
    "$LAUNCHER" "$TMP/c_wedge.json" --multi --duration 0 \
    > "$TMP/out_multi_wedge.log" 2>&1 &
launcher_pid=$!
sleep 3
kill -TERM $launcher_pid
# 看门狗：15s 内不退出即判定永久挂
( sleep 15; kill -9 $launcher_pid 2>/dev/null ) &
watchdog=$!
wait $launcher_pid; rc=$?
kill $watchdog 2>/dev/null
if [ $rc -ne 0 ] && grep -q "ignored SIGTERM.*SIGKILL" "$TMP/out_multi_wedge.log"; then
    PASS=$((PASS+1)); echo "PASS multi_wedge_sigkill (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_wedge_sigkill (rc=$rc)"
    tail -5 "$TMP/out_$name.log" 2>/dev/null | sed 's/^/    /'
fi

# R2: multi 子进程 stop 楔死 + duration 到期，launcher 须主动关停升级
mkconfig "$TMP/c_wedge_stop.json" "wedged|$WEDGE_STOP|"
logdir="$TMP/logs_multi_wedge_stop"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FLOW_LAUNCHER_DURATION_GRACE_SEC=1 \
    timeout -k 5s 20 "$LAUNCHER" "$TMP/c_wedge_stop.json" --multi --duration 2 \
    > "$TMP/out_multi_wedge_stop.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && [ $rc -ne 124 ] && \
   grep -q "forcing shutdown" "$TMP/out_multi_wedge_stop.log" && \
   grep -q "ignored SIGTERM.*SIGKILL" "$TMP/out_multi_wedge_stop.log"; then
    PASS=$((PASS+1)); echo "PASS multi_wedge_stop_duration (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_wedge_stop_duration (rc=$rc)"
    tail -5 "$TMP/out_multi_wedge_stop.log" 2>/dev/null | sed 's/^/    /'
fi

# R2: SIGINT 打断 multi 部分启动，不得报 all started 退 0
python3 - "$TMP/c_many.json" "$GOOD" <<'PYEOF'
import json, sys
procs = [{"name": f"n{i}", "library_path": sys.argv[2],
          "auto_start": True, "publish": [], "subscribe": []}
         for i in range(10)]
json.dump({"processes": procs}, open(sys.argv[1], "w"))
PYEOF
logdir="$TMP/logs_multi_sigint"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" "$LAUNCHER" "$TMP/c_many.json" --multi --duration 30 \
    > "$TMP/out_multi_sigint.log" 2>&1 &
launcher_pid=$!
sleep 1
kill -INT $launcher_pid
( sleep 15; kill -9 $launcher_pid 2>/dev/null ) &
watchdog=$!
wait $launcher_pid; rc=$?
kill $watchdog 2>/dev/null
if [ $rc -ne 0 ] && grep -q "interrupted during startup" \
        "$TMP/out_multi_sigint.log" && \
   ! grep -q "all nodes started" "$TMP/out_multi_sigint.log"; then
    PASS=$((PASS+1)); echo "PASS multi_sigint_partial_start (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_sigint_partial_start (rc=$rc)"
    tail -5 "$TMP/out_multi_sigint.log" 2>/dev/null | sed 's/^/    /'
fi

# ── R3: 孙进程孤儿（组长干净退出、孙进程忽略 SIGTERM）──
mkconfig "$TMP/c_grandchild.json" "alpha|$GRANDCHILD|"
logdir="$TMP/logs_multi_grandchild"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/grandchild.pid" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_grandchild.json" --multi \
    --duration 2 > "$TMP/out_multi_grandchild.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/grandchild.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -ne 0 ] && [ $gc_alive -eq 0 ] && \
   grep -q "process group" "$TMP/out_multi_grandchild.log"; then
    PASS=$((PASS+1)); echo "PASS multi_grandchild_orphan_reaped (rc=$rc gc=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_grandchild_orphan_reaped (rc=$rc gc=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_multi_grandchild.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# ── R3: 运行时传递级联 A(opt)←B(opt)←C(required)，A 运行时死亡 ──
mkconfig "$TMP/c_cascade_runtime.json" "dep|$DYING|{\"optional\":true}" \
    "beta|$GOOD|{\"optional\":true,\"depends\":[\"dep\"]}" \
    "main|$GOOD|{\"depends\":[\"beta\"]}"
run_case multi_cascade_runtime_transitive nonzero \
    "required node 'main' failed: dependency 'beta' failed" \
    "$LAUNCHER" "$TMP/c_cascade_runtime.json" --multi --duration 10

# R3: 可选依赖者被级联关停、独立必需节点跑完降级退 0
mkconfig "$TMP/c_cascade_opt.json" "dep|$DYING|{\"optional\":true}" \
    "beta|$GOOD|{\"optional\":true,\"depends\":[\"dep\"]}" \
    "alpha|$GOOD|"
run_case multi_cascade_optional_stopped zero \
    "optional node 'beta' failed: dependency 'dep' failed" \
    "$LAUNCHER" "$TMP/c_cascade_opt.json" --multi --duration 4

# ── R3: 慢失败依赖 settle（teardown 慢于 stagger）──
mkconfig "$TMP/c_slow_dep.json" "dep|$SLOWFAIL|{\"optional\":true}" \
    "main|$GOOD|{\"depends\":[\"dep\"]}"
run_case multi_slow_dep_settle nonzero \
    "required node 'main' failed: dependency 'dep'" \
    "$LAUNCHER" "$TMP/c_slow_dep.json" --multi --duration 5
if grep -q "started main" "$TMP/out_multi_slow_dep_settle.log"; then
    FAIL=$((FAIL+1)); echo "FAIL multi_slow_dep_main_started"
else
    PASS=$((PASS+1)); echo "PASS multi_slow_dep_main_not_started"
fi

# R3: 唯一可选慢失败，摘要 settle 后零运行非零、不报 all started
mkconfig "$TMP/c_slow_zero.json" "only|$SLOWFAIL|{\"optional\":true}"
run_case multi_slow_zero_settle nonzero "0 node process(es) running" \
    "$LAUNCHER" "$TMP/c_slow_zero.json" --multi --duration 5
if grep -q "all nodes started" "$TMP/out_multi_slow_zero_settle.log"; then
    FAIL=$((FAIL+1)); echo "FAIL multi_slow_zero_reported_started"
else
    PASS=$((PASS+1)); echo "PASS multi_slow_zero_not_reported_started"
fi

# R3: settle 超时（init/start 楔死形态）记失败、依赖者级联降级
mkconfig "$TMP/c_settle_timeout.json" "alpha|$GOOD|" \
    "dep|$SLOWOK|{\"optional\":true}" \
    "beta|$GOOD|{\"optional\":true,\"depends\":[\"dep\"]}"
logdir="$TMP/logs_multi_settle_timeout"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_START_SETTLE_SEC=1 \
    FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_settle_timeout.json" --multi \
    --duration 4 > "$TMP/out_multi_settle_timeout.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && \
   grep -q "optional node 'dep' failed: did not report start-ready" \
       "$TMP/out_multi_settle_timeout.log" && \
   grep -q "optional node 'beta' failed: dependency 'dep'" \
       "$TMP/out_multi_settle_timeout.log"; then
    PASS=$((PASS+1)); echo "PASS multi_settle_timeout (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_settle_timeout (rc=$rc)"
    tail -5 "$TMP/out_multi_settle_timeout.log" 2>/dev/null | sed 's/^/    /'
fi

# ── R3: 运行中归零非零（唯一可选运行时死亡）──
mkconfig "$TMP/c_runtime_zero.json" "only|$DYING|{\"optional\":true}"
run_case multi_runtime_zero nonzero "0 node process(es) running" \
    "$LAUNCHER" "$TMP/c_runtime_zero.json" --multi --duration 10

# ── R3: ledger 去重（级联记账后关停楔死不重复计数）──
mkconfig "$TMP/c_ledger_dedup.json" "dep|$DYING|{\"optional\":true}" \
    "main|$WEDGE|{\"depends\":[\"dep\"]}"
logdir="$TMP/logs_multi_ledger_dedup"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_ledger_dedup.json" --multi \
    --duration 10 > "$TMP/out_multi_ledger_dedup.log" 2>&1
rc=$?
main_fail_count=$(grep -c "required node 'main' failed" \
    "$TMP/out_multi_ledger_dedup.log" || true)
if [ $rc -ne 0 ] && [ "$main_fail_count" = "1" ]; then
    PASS=$((PASS+1)); echo "PASS multi_ledger_dedup (rc=$rc count=$main_fail_count)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_ledger_dedup (rc=$rc count=$main_fail_count)"
    tail -5 "$TMP/out_multi_ledger_dedup.log" 2>/dev/null | sed 's/^/    /'
fi



# ── R4: setsid 脱组孙进程（组长干净退出、孙进程忽略 SIGTERM）──
# 此前进程组监督够不着：孙进程 ppid=1 存活、launcher 退 0。
# R4 subreaper 收养 + 后代登记逐个回收，超时 SIGKILL 并记账非零。
mkconfig "$TMP/c_setsid_wedge.json" "alpha|$SETSID_WEDGE|"
logdir="$TMP/logs_multi_setsid_wedge"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/setsid_wedge.pid" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_setsid_wedge.json" --multi \
    --duration 2 > "$TMP/out_multi_setsid_wedge.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/setsid_wedge.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -ne 0 ] && [ $gc_alive -eq 0 ] && \
   grep -q "descendant" "$TMP/out_multi_setsid_wedge.log"; then
    PASS=$((PASS+1)); echo "PASS multi_setsid_grandchild_reaped (rc=$rc gc=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_setsid_grandchild_reaped (rc=$rc gc=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_multi_setsid_wedge.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# R4: setsid 孙进程服从 SIGTERM → 回收干净、退 0（不误记失败）
mkconfig "$TMP/c_setsid_ok.json" "alpha|$SETSID_OK|"
logdir="$TMP/logs_multi_setsid_ok"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=2 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/setsid_ok.pid" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_setsid_ok.json" --multi \
    --duration 2 > "$TMP/out_multi_setsid_ok.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/setsid_ok.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -eq 0 ] && [ $gc_alive -eq 0 ]; then
    PASS=$((PASS+1)); echo "PASS multi_setsid_grandchild_term_ok (rc=$rc gc=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_setsid_grandchild_term_ok (rc=$rc gc=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_multi_setsid_ok.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# R4: 运行时孤儿升级——可选组长运行时死亡、setsid 孙进程忽略
# SIGTERM，监护期超时 SIGKILL 记账降级，独立必需节点跑完退 0。
mkconfig "$TMP/c_setsid_runtime.json" "dep|$SETSID_DYING|{\"optional\":true}" \
    "alpha|$GOOD|"
logdir="$TMP/logs_multi_setsid_runtime"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/setsid_runtime.pid" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_setsid_runtime.json" --multi \
    --duration 6 > "$TMP/out_multi_setsid_runtime.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/setsid_runtime.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -eq 0 ] && [ $gc_alive -eq 0 ] && \
   grep -q "optional node 'dep' failed" \
       "$TMP/out_multi_setsid_runtime.log"; then
    PASS=$((PASS+1)); echo "PASS multi_setsid_runtime_escalation (rc=$rc gc=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_setsid_runtime_escalation (rc=$rc gc=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_multi_setsid_runtime.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# R4: 组内只有僵尸孙进程不算残留——不吃关停超时、不误记失败
mkconfig "$TMP/c_zombie_gc.json" "alpha|$ZOMBIE_GC|"
logdir="$TMP/logs_multi_zombie_gc"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/zombie_gc.pid" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_zombie_gc.json" --multi \
    --duration 2 > "$TMP/out_multi_zombie_gc.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/zombie_gc.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -eq 0 ] && [ $gc_alive -eq 0 ]; then
    PASS=$((PASS+1)); echo "PASS multi_zombie_grandchild_not_residual (rc=$rc gc=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_zombie_grandchild_not_residual (rc=$rc gc=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_multi_zombie_gc.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# R4: 非法 env 超时只 WARN 一次（缓存解析，监护循环不刷屏）
logdir="$TMP/logs_env_cache"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=abc \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --multi \
    --duration 2 > "$TMP/out_env_cache.log" 2>&1
rc=$?
warn_count=$(grep -c "FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC='abc' invalid" \
    "$TMP/out_env_cache.log" || true)
if [ $rc -eq 0 ] && [ "$warn_count" = "1" ]; then
    PASS=$((PASS+1)); echo "PASS env_timeout_warn_once (rc=$rc count=$warn_count)"
else
    FAIL=$((FAIL+1)); echo "FAIL env_timeout_warn_once (rc=$rc count=$warn_count)"
    tail -5 "$TMP/out_env_cache.log" 2>/dev/null | sed 's/^/    /'
fi

# R4: launcher 被 SIGKILL，host 经 PDEATHSIG 收到 SIGTERM 退出
logdir="$TMP/logs_pdeathsig"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" "$LAUNCHER" "$TMP/c_good.json" --multi \
    --duration 30 > "$TMP/out_pdeathsig.log" 2>&1 &
launcher_pid=$!
child_pid=""
for _ in $(seq 1 50); do
    child_pid=$(grep -o "started alpha .*pid=[0-9]*" \
        "$TMP/out_pdeathsig.log" 2>/dev/null \
        | head -1 | grep -o "[0-9]*$")
    [ -n "$child_pid" ] && break
    sleep 0.2
done
sleep 1
kill -9 $launcher_pid 2>/dev/null
wait $launcher_pid 2>/dev/null
child_alive=1
for _ in $(seq 1 50); do
    if [ -z "$child_pid" ] || ! kill -0 "$child_pid" 2>/dev/null; then
        child_alive=0; break
    fi
    # 僵尸也算已退出（父已死、init/subreaper 未及时回收时 kill -0 仍成功）
    if [ -r "/proc/$child_pid/stat" ] && \
       grep -q ") Z " "/proc/$child_pid/stat"; then
        child_alive=0; break
    fi
    sleep 0.2
done
if [ -n "$child_pid" ] && [ $child_alive -eq 0 ]; then
    PASS=$((PASS+1)); echo "PASS pdeathsig_host_exits (child=$child_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL pdeathsig_host_exits (child=$child_pid alive=$child_alive)"
    [ -n "$child_pid" ] && kill -9 "$child_pid" 2>/dev/null
    pkill -9 -f "flow_node_host $TMP/c_good.json" 2>/dev/null
fi


# ── R5: 容量 fail-closed / 关停末扫闭环 / dlopen 边界 ──
# R5: 300 个 setsid 孙进程忽略 SIGTERM（>旧登记表 256 上限）：
# 动态登记表全信号，超时全 SIGKILL、launcher 非零、无一存活。
# 此前 257+ 静默漏管，服从 SIGTERM 也收不到信号可退 0 留孤儿。
mkconfig "$TMP/c_many_setsid.json" "alpha|$MANY_SETSID|"
logdir="$TMP/logs_multi_many_setsid"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/many_setsid.pids" \
    timeout -k 5s 60 "$LAUNCHER" "$TMP/c_many_setsid.json" --multi \
    --duration 2 > "$TMP/out_multi_many_setsid.log" 2>&1
rc=$?
many_total=$(wc -l < "$TMP/many_setsid.pids" 2>/dev/null || echo 0)
many_alive=0
for _ in $(seq 1 25); do
    many_alive=0
    while read -r p; do
        [ -n "$p" ] && kill -0 "$p" 2>/dev/null && \
            ! grep -q ") Z " "/proc/$p/stat" 2>/dev/null && \
            many_alive=$((many_alive+1))
    done < "$TMP/many_setsid.pids" 2>/dev/null
    [ "$many_alive" -eq 0 ] && break
    sleep 0.2
done
if [ $rc -ne 0 ] && [ "$many_total" -ge 300 ] && [ "$many_alive" -eq 0 ]; then
    PASS=$((PASS+1)); echo "PASS multi_many_setsid_capacity (rc=$rc total=$many_total alive=$many_alive)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_many_setsid_capacity (rc=$rc total=$many_total alive=$many_alive)"
    tail -5 "$TMP/out_multi_many_setsid.log" 2>/dev/null | sed 's/^/    /'
    while read -r p; do [ -n "$p" ] && kill -9 "$p" 2>/dev/null; done \
        < "$TMP/many_setsid.pids" 2>/dev/null
fi

# R5: 关停临终 fork——A 收 SIGTERM 时 fork 出忽略 SIGTERM 的 B
# 后退出，B 在关停窗口成孤儿；末扫闭环须信号→超时 KILL→非零。
mkconfig "$TMP/c_late_fork.json" "alpha|$LATE_FORK|"
logdir="$TMP/logs_multi_late_fork"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/late_a.pid" \
    FAKE_LATE_PIDFILE="$TMP/late_b.pid" \
    timeout -k 5s 60 "$LAUNCHER" "$TMP/c_late_fork.json" --multi \
    --duration 2 > "$TMP/out_multi_late_fork.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/late_b.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null || \
       grep -q ") Z " "/proc/$gc_pid/stat" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -ne 0 ] && [ -n "$gc_pid" ] && [ $gc_alive -eq 0 ]; then
    PASS=$((PASS+1)); echo "PASS multi_late_fork_sweep (rc=$rc b=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL multi_late_fork_sweep (rc=$rc b=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_multi_late_fork.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# R5: dlopen 模式 setsid 孙进程忽略 SIGTERM——此前退 0 留孤儿，
# 现在 subreaper 收养 + stop/cleanup 后末扫 KILL 并非零。
mkconfig "$TMP/c_dlopen_setsid_wedge.json" "alpha|$SETSID_WEDGE|"
logdir="$TMP/logs_dlopen_setsid_wedge"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/dlopen_setsid_wedge.pid" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_dlopen_setsid_wedge.json" \
    --duration 1 > "$TMP/out_dlopen_setsid_wedge.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/dlopen_setsid_wedge.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null || \
       grep -q ") Z " "/proc/$gc_pid/stat" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -ne 0 ] && [ $gc_alive -eq 0 ]; then
    PASS=$((PASS+1)); echo "PASS dlopen_setsid_grandchild_reaped (rc=$rc gc=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL dlopen_setsid_grandchild_reaped (rc=$rc gc=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_dlopen_setsid_wedge.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# R5: dlopen setsid 孙进程服从 SIGTERM → 回收干净退 0
mkconfig "$TMP/c_dlopen_setsid_ok.json" "alpha|$SETSID_OK|"
logdir="$TMP/logs_dlopen_setsid_ok"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=2 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/dlopen_setsid_ok.pid" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_dlopen_setsid_ok.json" \
    --duration 1 > "$TMP/out_dlopen_setsid_ok.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/dlopen_setsid_ok.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null || \
       grep -q ") Z " "/proc/$gc_pid/stat" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -eq 0 ] && [ $gc_alive -eq 0 ]; then
    PASS=$((PASS+1)); echo "PASS dlopen_setsid_grandchild_term_ok (rc=$rc gc=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL dlopen_setsid_grandchild_term_ok (rc=$rc gc=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_dlopen_setsid_ok.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# ── R6: fork 链双界 / 降级注入 / 生命周期 ──
# R6: 代代 fork-on-TERM 链（10 代、每代熬 0.7s、末代忽略 TERM）：
# 旧单次宽限（timeout=1 → 截止约 6s）熬穿后末代存活 abandoned；
# 现在每代续宽限（总上限封顶）逐代回收，全部 pid 实测死亡、非零。
mkconfig "$TMP/c_chain.json" "alpha|$CHAIN|"
logdir="$TMP/logs_dlopen_chain"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FAKE_GRANDCHILD_PIDFILE="$TMP/chain.pids" FAKE_CHAIN_REMAINING=9 \
    timeout -k 5s 60 "$LAUNCHER" "$TMP/c_chain.json" \
    --duration 1 > "$TMP/out_dlopen_chain.log" 2>&1
rc=$?
chain_total=$(wc -l < "$TMP/chain.pids" 2>/dev/null || echo 0)
chain_alive=0
for _ in $(seq 1 25); do
    chain_alive=0
    while read -r p; do
        [ -n "$p" ] && kill -0 "$p" 2>/dev/null && \
            ! grep -q ") Z " "/proc/$p/stat" 2>/dev/null && \
            chain_alive=$((chain_alive+1))
    done < "$TMP/chain.pids" 2>/dev/null
    [ "$chain_alive" -eq 0 ] && break
    sleep 0.2
done
if [ $rc -ne 0 ] && [ "$chain_total" -ge 10 ] && [ "$chain_alive" -eq 0 ] && \
   grep -q "descendant generation" "$TMP/out_dlopen_chain.log"; then
    PASS=$((PASS+1)); echo "PASS dlopen_fork_chain_sweep (rc=$rc gens=$chain_total alive=$chain_alive)"
else
    FAIL=$((FAIL+1)); echo "FAIL dlopen_fork_chain_sweep (rc=$rc gens=$chain_total alive=$chain_alive)"
    tail -5 "$TMP/out_dlopen_chain.log" 2>/dev/null | sed 's/^/    /'
    while read -r p; do [ -n "$p" ] && kill -9 "$p" 2>/dev/null; done \
        < "$TMP/chain.pids" 2>/dev/null
fi

# R6 降级注入：subreaper 失败 → 监督降级进退出码（好节点也非零）
logdir="$TMP/logs_inject_subreaper"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT=subreaper \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
    > "$TMP/out_inject_subreaper.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && grep -q "PR_SET_CHILD_SUBREAPER failed (injected)" \
        "$TMP/out_inject_subreaper.log"; then
    PASS=$((PASS+1)); echo "PASS inject_subreaper_degraded (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL inject_subreaper_degraded (rc=$rc)"
    tail -5 "$TMP/out_inject_subreaper.log" 2>/dev/null | sed 's/^/    /'
fi

# R6 降级注入：/proc 不可读 → 降级非零
logdir="$TMP/logs_inject_proc"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT=proc \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
    > "$TMP/out_inject_proc.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && grep -q "cannot open /proc" \
        "$TMP/out_inject_proc.log"; then
    PASS=$((PASS+1)); echo "PASS inject_proc_degraded (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL inject_proc_degraded (rc=$rc)"
    tail -5 "$TMP/out_inject_proc.log" 2>/dev/null | sed 's/^/    /'
fi

# R6 降级注入：快照扩容失败 → 截断降级非零
logdir="$TMP/logs_inject_snapshot"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT=snapshot-alloc \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
    > "$TMP/out_inject_snapshot.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && grep -q "proc snapshot allocation failed (injected)" \
        "$TMP/out_inject_snapshot.log"; then
    PASS=$((PASS+1)); echo "PASS inject_snapshot_alloc_degraded (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL inject_snapshot_alloc_degraded (rc=$rc)"
    tail -5 "$TMP/out_inject_snapshot.log" 2>/dev/null | sed 's/^/    /'
fi

# R6 降级注入：登记表扩容失败 → 直扫收养兜底信号孙进程（服从
# TERM 实测死亡），但监督降级使退出非零，不退 0 藏漏管。
mkconfig "$TMP/c_inject_alloc.json" "alpha|$SETSID_OK|"
logdir="$TMP/logs_inject_alloc"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=2 \
    FLOW_LAUNCHER_TEST_INJECT=alloc \
    FAKE_GRANDCHILD_PIDFILE="$TMP/inject_alloc.pid" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_inject_alloc.json" --multi \
    --duration 2 > "$TMP/out_inject_alloc.log" 2>&1
rc=$?
gc_pid=$(cat "$TMP/inject_alloc.pid" 2>/dev/null)
gc_alive=1
for _ in $(seq 1 25); do
    if [ -z "$gc_pid" ] || ! kill -0 "$gc_pid" 2>/dev/null || \
       grep -q ") Z " "/proc/$gc_pid/stat" 2>/dev/null; then
        gc_alive=0; break
    fi
    sleep 0.2
done
if [ $rc -ne 0 ] && [ $gc_alive -eq 0 ] && \
   grep -q "descendant tracking allocation failed (injected)" \
       "$TMP/out_inject_alloc.log"; then
    PASS=$((PASS+1)); echo "PASS inject_alloc_degraded (rc=$rc gc=$gc_pid)"
else
    FAIL=$((FAIL+1)); echo "FAIL inject_alloc_degraded (rc=$rc gc=$gc_pid alive=$gc_alive)"
    tail -5 "$TMP/out_inject_alloc.log" 2>/dev/null | sed 's/^/    /'
    [ -n "$gc_pid" ] && kill -9 "$gc_pid" 2>/dev/null
fi

# R6 降级注入：GROUP_UNKNOWN 拒绝整组信号（只单 pid 升级），
# 楔死节点最终 SIGKILL 回收、非零，日志点名 unknown。
mkconfig "$TMP/c_inject_group.json" "alpha|$WEDGE|"
logdir="$TMP/logs_inject_group"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_SHUTDOWN_TIMEOUT_SEC=1 \
    FLOW_LAUNCHER_TEST_INJECT=group-unknown \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_inject_group.json" --multi \
    --duration 2 > "$TMP/out_inject_group.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && grep -q "group state unknown" \
        "$TMP/out_inject_group.log"; then
    PASS=$((PASS+1)); echo "PASS inject_group_unknown_refused (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL inject_group_unknown_refused (rc=$rc)"
    tail -5 "$TMP/out_inject_group.log" 2>/dev/null | sed 's/^/    /'
fi

# ── R7: 必需 start 失败钩子序列 init,start,stop,cleanup（H1）──
# alpha(good)+broken(start fail)：序列须为
# init,init,start,start,stop,cleanup,stop,cleanup
# （broken 立即 stop+cleanup，alpha 关停 stop+cleanup）
logdir="$TMP/logs_r7_startfail"; mkdir -p "$logdir"
FAKE_HOOK_TRACE="$TMP/r7_trace.txt" FLOW_LOG_DIR="$logdir" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_startfail.json" --duration 1 \
    > "$TMP/out_r7_startfail.log" 2>&1
rc=$?
seq_got=$(paste -sd, "$TMP/r7_trace.txt" 2>/dev/null)
if [ $rc -ne 0 ] && \
   [ "$seq_got" = "init,init,start,start,stop,cleanup,stop,cleanup" ]; then
    PASS=$((PASS+1)); echo "PASS r7_required_start_fail_hook_sequence (rc=$rc seq=$seq_got)"
else
    FAIL=$((FAIL+1)); echo "FAIL r7_required_start_fail_hook_sequence (rc=$rc seq=$seq_got)"
    tail -5 "$TMP/out_r7_startfail.log" 2>/dev/null | sed 's/^/    /'
fi

# R7: 早退路径跑 lifecycle audit（必需缺库：alpha cleaned/ghost configured）
if grep -q "lifecycle audit (dlopen):.*cleaned=1.*leaked=0" \
        "$TMP/out_dlopen_missing_required.log"; then
    PASS=$((PASS+1)); echo "PASS r7_early_exit_lifecycle_audit"
else
    FAIL=$((FAIL+1)); echo "FAIL r7_early_exit_lifecycle_audit"
    grep "lifecycle" "$TMP/out_dlopen_missing_required.log" | sed 's/^/    /'
fi

# R7: 注入 token 拼写错误 → 降级非零（不假绿）
logdir="$TMP/logs_r7_inject_typo"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT=subreaperr \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
    > "$TMP/out_r7_inject_typo.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && grep -q "token 'subreaperr' unknown" \
        "$TMP/out_r7_inject_typo.log"; then
    PASS=$((PASS+1)); echo "PASS r7_inject_unknown_token_degraded (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r7_inject_unknown_token_degraded (rc=$rc)"
    tail -5 "$TMP/out_r7_inject_typo.log" 2>/dev/null | sed 's/^/    /'
fi

# R7: 注入 env 超长（尾部合法 token 不许截断后静默）→ 非零
logdir="$TMP/logs_r7_inject_long"; mkdir -p "$logdir"
long_inject=$(python3 -c "print('x'*300 + ',subreaper')")
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT="$long_inject" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
    > "$TMP/out_r7_inject_long.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && grep -q "TEST_INJECT too long" \
        "$TMP/out_r7_inject_long.log"; then
    PASS=$((PASS+1)); echo "PASS r7_inject_overlong_degraded (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r7_inject_overlong_degraded (rc=$rc)"
    tail -5 "$TMP/out_r7_inject_long.log" 2>/dev/null | sed 's/^/    /'
fi

# R7: dlopen init 楔死看门狗（2s 超时有界非零，不永久挂）
mkconfig "$TMP/c_initwedge.json" "alpha|$INITWEDGE|"
logdir="$TMP/logs_r7_initwedge"; mkdir -p "$logdir"
t0=$(date +%s)
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=2 \
    timeout -k 5s 20 "$LAUNCHER" "$TMP/c_initwedge.json" --duration 1 \
    > "$TMP/out_r7_initwedge.log" 2>&1
rc=$?
elapsed=$(( $(date +%s) - t0 ))
if [ $rc -eq 124 ] && [ $elapsed -lt 10 ] && \
   grep -q "hook-watchdog.*alpha.*init() wedged" \
        "$TMP/out_r7_initwedge.log"; then
    PASS=$((PASS+1)); echo "PASS r7_dlopen_init_watchdog (rc=$rc elapsed=${elapsed}s)"
else
    FAIL=$((FAIL+1)); echo "FAIL r7_dlopen_init_watchdog (rc=$rc elapsed=${elapsed}s)"
    tail -5 "$TMP/out_r7_initwedge.log" 2>/dev/null | sed 's/^/    /'
fi

# R7: dlopen stop 楔死看门狗（mode6 stop pause，2s 超时）
mkconfig "$TMP/c_stopwedge.json" "alpha|$WEDGE_STOP|"
logdir="$TMP/logs_r7_stopwedge"; mkdir -p "$logdir"
t0=$(date +%s)
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=2 \
    timeout -k 5s 20 "$LAUNCHER" "$TMP/c_stopwedge.json" --duration 1 \
    > "$TMP/out_r7_stopwedge.log" 2>&1
rc=$?
elapsed=$(( $(date +%s) - t0 ))
if [ $rc -eq 124 ] && [ $elapsed -lt 12 ] && \
   grep -q "hook-watchdog.*alpha.*stop() wedged" \
        "$TMP/out_r7_stopwedge.log"; then
    PASS=$((PASS+1)); echo "PASS r7_dlopen_stop_watchdog (rc=$rc elapsed=${elapsed}s)"
else
    FAIL=$((FAIL+1)); echo "FAIL r7_dlopen_stop_watchdog (rc=$rc elapsed=${elapsed}s)"
    tail -5 "$TMP/out_r7_stopwedge.log" 2>/dev/null | sed 's/^/    /'
fi

# R8: 注入空 token 三形态（strtok 折叠连续分隔符曾静默退 0）
for inject_val in "," ",," ",subreaper"; do
    logdir="$TMP/logs_r8_inject_empty"; mkdir -p "$logdir"
    FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT="$inject_val" \
        timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
        > "$TMP/out_r8_inject_empty.log" 2>&1
    rc=$?
    if [ $rc -ne 0 ] && grep -q "token '' unknown" \
            "$TMP/out_r8_inject_empty.log"; then
        PASS=$((PASS+1)); echo "PASS r8_inject_empty_token_degraded (inject='$inject_val' rc=$rc)"
    else
        FAIL=$((FAIL+1)); echo "FAIL r8_inject_empty_token_degraded (inject='$inject_val' rc=$rc)"
        tail -5 "$TMP/out_r8_inject_empty.log" 2>/dev/null | sed 's/^/    /'
    fi
done

# R8: dlclose 析构楔死看门狗 — dlopen 收尾形态
mkconfig "$TMP/c_dtorwedge.json" "alpha|$DTORWEDGE|"
logdir="$TMP/logs_r8_dtorwedge"; mkdir -p "$logdir"
t0=$(date +%s)
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=2 \
    timeout -k 5s 20 "$LAUNCHER" "$TMP/c_dtorwedge.json" --duration 1 \
    > "$TMP/out_r8_dtorwedge.log" 2>&1
rc=$?
elapsed=$(( $(date +%s) - t0 ))
if [ $rc -eq 124 ] && [ $elapsed -lt 12 ] && \
   grep -q "hook-watchdog.*alpha.*dlclose wedged" \
        "$TMP/out_r8_dtorwedge.log"; then
    PASS=$((PASS+1)); echo "PASS r8_dlopen_dtor_watchdog (rc=$rc elapsed=${elapsed}s)"
else
    FAIL=$((FAIL+1)); echo "FAIL r8_dlopen_dtor_watchdog (rc=$rc elapsed=${elapsed}s)"
    tail -5 "$TMP/out_r8_dtorwedge.log" 2>/dev/null | sed 's/^/    /'
fi

# R8: dlclose 析构楔死看门狗 — node_host 直跑形态
logdir="$TMP/logs_r8_host_dtorwedge"; mkdir -p "$logdir"
t0=$(date +%s)
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=2 \
    timeout -k 5s 20 "$NODE_HOST" "$TMP/c_dtorwedge.json" alpha 1 \
    > "$TMP/out_r8_host_dtorwedge.log" 2>&1
rc=$?
elapsed=$(( $(date +%s) - t0 ))
if [ $rc -eq 124 ] && [ $elapsed -lt 12 ] && \
   grep -q "hook-watchdog.*alpha.*dlclose wedged" \
        "$TMP/out_r8_host_dtorwedge.log"; then
    PASS=$((PASS+1)); echo "PASS r8_node_host_dtor_watchdog (rc=$rc elapsed=${elapsed}s)"
else
    FAIL=$((FAIL+1)); echo "FAIL r8_node_host_dtor_watchdog (rc=$rc elapsed=${elapsed}s)"
    tail -5 "$TMP/out_r8_host_dtorwedge.log" 2>/dev/null | sed 's/^/    /'
fi

# R8: init 失败后 dlclose 析构楔死（加载段 disarm 之后形态）
mkconfig "$TMP/c_initfail_dtor.json" "alpha|$INITFAIL_DTOR|"
logdir="$TMP/logs_r8_initfail_dtor"; mkdir -p "$logdir"
t0=$(date +%s)
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=2 \
    timeout -k 5s 20 "$LAUNCHER" "$TMP/c_initfail_dtor.json" --duration 1 \
    > "$TMP/out_r8_initfail_dtor.log" 2>&1
rc=$?
elapsed=$(( $(date +%s) - t0 ))
if [ $rc -eq 124 ] && [ $elapsed -lt 12 ] && \
   grep -q "hook-watchdog.*alpha.*dlclose wedged" \
        "$TMP/out_r8_initfail_dtor.log"; then
    PASS=$((PASS+1)); echo "PASS r8_initfail_dtor_watchdog (rc=$rc elapsed=${elapsed}s)"
else
    FAIL=$((FAIL+1)); echo "FAIL r8_initfail_dtor_watchdog (rc=$rc elapsed=${elapsed}s)"
    tail -5 "$TMP/out_r8_initfail_dtor.log" 2>/dev/null | sed 's/^/    /'
fi

# R8: 看门狗 env 严格纯数字（" 2" 不再静默生效，判非法回缺省点名）
logdir="$TMP/logs_r8_wd_env"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=" 2" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
    > "$TMP/out_r8_wd_env.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "HOOK_TIMEOUT_SEC=' 2' invalid" \
        "$TMP/out_r8_wd_env.log"; then
    PASS=$((PASS+1)); echo "PASS r8_watchdog_env_strict_digits (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r8_watchdog_env_strict_digits (rc=$rc)"
    tail -5 "$TMP/out_r8_wd_env.log" 2>/dev/null | sed 's/^/    /'
fi

# R9: 嵌套看门狗 — 坏 ABI + 析构楔死须点名 dlclose（非 dlopen/get_plugin）
mkconfig "$TMP/c_badabi_dtor.json" "alpha|$BADABI_DTOR|"
logdir="$TMP/logs_r9_badabi_dtor"; mkdir -p "$logdir"
t0=$(date +%s)
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=2 \
    timeout -k 5s 20 "$LAUNCHER" "$TMP/c_badabi_dtor.json" --duration 1 \
    > "$TMP/out_r9_badabi_dtor.log" 2>&1
rc=$?
elapsed=$(( $(date +%s) - t0 ))
if [ $rc -eq 124 ] && [ $elapsed -lt 12 ] && \
   grep -q "hook-watchdog.*alpha.*dlclose wedged" \
        "$TMP/out_r9_badabi_dtor.log" && \
   ! grep -q "dlopen/get_plugin wedged" "$TMP/out_r9_badabi_dtor.log"; then
    PASS=$((PASS+1)); echo "PASS r9_badabi_dtor_names_dlclose (rc=$rc elapsed=${elapsed}s)"
else
    FAIL=$((FAIL+1)); echo "FAIL r9_badabi_dtor_names_dlclose (rc=$rc elapsed=${elapsed}s)"
    tail -5 "$TMP/out_r9_badabi_dtor.log" 2>/dev/null | sed 's/^/    /'
fi

# R9: 嵌套看门狗 — 无符号 + 析构楔死须点名 dlclose
mkconfig "$TMP/c_nosymbol_dtor.json" "alpha|$NOSYMBOL_DTOR|"
logdir="$TMP/logs_r9_nosymbol_dtor"; mkdir -p "$logdir"
t0=$(date +%s)
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=2 \
    timeout -k 5s 20 "$LAUNCHER" "$TMP/c_nosymbol_dtor.json" --duration 1 \
    > "$TMP/out_r9_nosymbol_dtor.log" 2>&1
rc=$?
elapsed=$(( $(date +%s) - t0 ))
if [ $rc -eq 124 ] && [ $elapsed -lt 12 ] && \
   grep -q "hook-watchdog.*alpha.*dlclose wedged" \
        "$TMP/out_r9_nosymbol_dtor.log" && \
   ! grep -q "dlopen/get_plugin wedged" "$TMP/out_r9_nosymbol_dtor.log"; then
    PASS=$((PASS+1)); echo "PASS r9_nosymbol_dtor_names_dlclose (rc=$rc elapsed=${elapsed}s)"
else
    FAIL=$((FAIL+1)); echo "FAIL r9_nosymbol_dtor_names_dlclose (rc=$rc elapsed=${elapsed}s)"
    tail -5 "$TMP/out_r9_nosymbol_dtor.log" 2>/dev/null | sed 's/^/    /'
fi

# R9: 合法慢 dlopen(1.5s)+合法慢 dlclose(1s) 各自在 2s 预算内，
# 不得被外层总计时杀（rc 非 124；坏 ABI 本身非零）
mkconfig "$TMP/c_slowload.json" "alpha|$SLOWLOAD_DTOR|"
logdir="$TMP/logs_r9_slowload"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_HOOK_TIMEOUT_SEC=2 \
    timeout -k 5s 20 "$LAUNCHER" "$TMP/c_slowload.json" --duration 1 \
    > "$TMP/out_r9_slowload.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && [ $rc -ne 124 ] && \
   ! grep -q "wedged" "$TMP/out_r9_slowload.log"; then
    PASS=$((PASS+1)); echo "PASS r9_slow_load_slow_dlclose_not_killed (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r9_slow_load_slow_dlclose_not_killed (rc=$rc)"
    tail -5 "$TMP/out_r9_slowload.log" 2>/dev/null | sed 's/^/    /'
fi

# R9: 纯空白注入 env 与空 env 同口径放行（好节点退 0）
logdir="$TMP/logs_r9_inject_ws"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT=" " \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
    > "$TMP/out_r9_inject_ws.log" 2>&1
rc=$?
if [ $rc -eq 0 ]; then
    PASS=$((PASS+1)); echo "PASS r9_inject_whitespace_only_ok (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r9_inject_whitespace_only_ok (rc=$rc)"
    tail -5 "$TMP/out_r9_inject_ws.log" 2>/dev/null | sed 's/^/    /'
fi

# R10: 纯空白 isspace 全集（\r/\v/\f/\n 此前判 unknown token 降级）
for inject_val in $'\r' $'\v\f' $'\n' $' \r\n\t '; do
    logdir="$TMP/logs_r10_inject_ws"; mkdir -p "$logdir"
    FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT="$inject_val" \
        timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
        > "$TMP/out_r10_inject_ws.log" 2>&1
    rc=$?
    if [ $rc -eq 0 ]; then
        PASS=$((PASS+1)); echo "PASS r10_inject_isspace_only_ok (rc=$rc)"
    else
        FAIL=$((FAIL+1)); echo "FAIL r10_inject_isspace_only_ok (rc=$rc)"
        tail -5 "$TMP/out_r10_inject_ws.log" 2>/dev/null | sed 's/^/    /'
    fi
done

# R10: CRLF token 两侧 isspace 裁剪（subreaper\r\n 须识别为注入项，
# 不是 unknown token；注入生效本身降级非零）
logdir="$TMP/logs_r10_inject_crlf"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" FLOW_LAUNCHER_TEST_INJECT=$' subreaper\r\n' \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_good.json" --duration 1 \
    > "$TMP/out_r10_inject_crlf.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && grep -q "active — supervision" \
        "$TMP/out_r10_inject_crlf.log" && \
   ! grep -q "unknown" "$TMP/out_r10_inject_crlf.log"; then
    PASS=$((PASS+1)); echo "PASS r10_inject_crlf_token_trimmed (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r10_inject_crlf_token_trimmed (rc=$rc)"
    tail -5 "$TMP/out_r10_inject_crlf.log" 2>/dev/null | sed 's/^/    /'
fi

# R10: 加载失败路径 dlclose rc 进账 — 可选坏 ABI 节点本走 DEGRADED
# 退 0，dlclose 同时失败（LD_PRELOAD 只让 launcher 首个 helper
# dlclose 失败）必须非零，不得只点名。真实 dlclose 失败无确定性
# 形态，preload 注入是本负例的故障源（明说）。
cat > "$TMP/dlclose_fail_once.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <string.h>
static int calls;
int dlclose(void* h) {
    Dl_info info;
    void* ra = __builtin_return_address(0);
    if (dladdr(ra, &info) && info.dli_fname &&
        strstr(info.dli_fname, "flow_launcher") &&
        __sync_fetch_and_add(&calls, 1) == 0)
        return -1;  /* 首个 launcher helper dlclose 模拟失败 */
    static int (*real_dlclose)(void*);
    if (!real_dlclose)
        real_dlclose = (int (*)(void*))dlsym(RTLD_NEXT, "dlclose");
    return real_dlclose(h);
}
EOF
cc -shared -fPIC "$TMP/dlclose_fail_once.c" -o "$TMP/dlclose_fail_once.so" -ldl || {
    echo "FAIL: cannot build dlclose_fail_once shim"; exit 1; }
mkconfig "$TMP/c_opt_badabi.json" "alpha|$GOOD|" \
    "broken|$BADABI|{\"optional\":true}"
# 对照：无注入时可选坏 ABI 降级退 0
run_case r10_opt_badabi_degraded_zero zero "DEGRADED.*broken" \
    "$LAUNCHER" "$TMP/c_opt_badabi.json" --duration 1
logdir="$TMP/logs_r10_dlclose_rc"; mkdir -p "$logdir"
FLOW_LOG_DIR="$logdir" LD_PRELOAD="$TMP/dlclose_fail_once.so" \
    timeout -k 5s 30 "$LAUNCHER" "$TMP/c_opt_badabi.json" --duration 1 \
    > "$TMP/out_r10_dlclose_rc.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && \
   grep -q "broken.*dlclose failed after load failure" \
        "$TMP/out_r10_dlclose_rc.log"; then
    PASS=$((PASS+1)); echo "PASS r10_load_dlclose_rc_accounted (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r10_load_dlclose_rc_accounted (rc=$rc)"
    tail -5 "$TMP/out_r10_dlclose_rc.log" 2>/dev/null | sed 's/^/    /'
fi

# R10: 嵌套看门狗机制守卫 — 外层 armed 时调 dlclose helper 须点名
# 契约违例并置 arm_failed（此前只有注释）；非嵌套同形态不误报。
cat > "$TMP/nested_wd_probe.c" <<'EOF'
#include "hook_watchdog.h"
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char** argv) {
    if (argc < 3) return 2;
    void* h = dlopen(argv[2], RTLD_LAZY | RTLD_GLOBAL);
    if (!h) return 2;
    int nested = strcmp(argv[1], "nested") == 0;
    HookWatchdog wd;
    if (nested) hook_watchdog_arm(&wd, "probe", "dlopen/get_plugin");
    int rc = hook_watchdog_dlclose("probe", h);
    if (nested) hook_watchdog_disarm(&wd);
    printf("dlclose_rc=%d arm_failed=%d\n", rc,
           hook_watchdog_arm_failed());
    if (rc != 0) return 3;
    return (hook_watchdog_arm_failed() == (nested ? 1 : 0)) ? 0 : 4;
}
EOF
cc -I"$ROOT/include" "$TMP/nested_wd_probe.c" \
   -o "$TMP/nested_wd_probe" -ldl -pthread || {
    echo "FAIL: cannot build nested_wd_probe"; exit 1; }
"$TMP/nested_wd_probe" nested "$GOOD" > "$TMP/out_r10_nested_wd.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "nested watchdog contract violation" \
        "$TMP/out_r10_nested_wd.log" && \
   grep -q "arm_failed=1" "$TMP/out_r10_nested_wd.log"; then
    PASS=$((PASS+1)); echo "PASS r10_nested_watchdog_guarded (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r10_nested_watchdog_guarded (rc=$rc)"
    cat "$TMP/out_r10_nested_wd.log" 2>/dev/null | sed 's/^/    /'
fi
"$TMP/nested_wd_probe" plain "$GOOD" > "$TMP/out_r10_plain_wd.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "arm_failed=0" "$TMP/out_r10_plain_wd.log" && \
   ! grep -q "contract violation" "$TMP/out_r10_plain_wd.log"; then
    PASS=$((PASS+1)); echo "PASS r10_plain_dlclose_not_flagged (rc=$rc)"
else
    FAIL=$((FAIL+1)); echo "FAIL r10_plain_dlclose_not_flagged (rc=$rc)"
    cat "$TMP/out_r10_plain_wd.log" 2>/dev/null | sed 's/^/    /'
fi

echo "launcher contract: $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
