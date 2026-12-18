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
/* FAKE_MODE: 0=good 1=init fail 2=start fail 3=bad abi 4=no cleanup hook
 *            5=wedge (ignore SIGTERM) */
#ifndef FAKE_MODE
#define FAKE_MODE 0
#endif
static int fake_init(MessageBus* b, Transport* t, DiscoveryManager* d,
                     Scheduler* s, const char* p) {
    (void)b; (void)t; (void)d; (void)s; (void)p;
    return FAKE_MODE == 1 ? 3 : 0;
}
static int fake_start(void) {
    if (FAKE_MODE == 5) signal(SIGTERM, SIG_IGN);
    return FAKE_MODE == 2 ? 7 : 0;
}
static void fake_stop(void) {}
static void fake_cleanup(void) {}
static NodePlugin s_plugin = {
    .api_version = FAKE_MODE == 3 ? 99u : NODE_PLUGIN_API_VERSION,
    .name = "fake", .version = "0.0.1", .description = "contract fake",
    .init = fake_init, .start = fake_start, .stop = fake_stop,
    .cleanup = FAKE_MODE == 4 ? NULL : fake_cleanup,
};
NODE_PLUGIN_EXPORT NodePlugin* node_get_plugin(void) { return &s_plugin; }
EOF
for m in 0 1 2 3 4 5; do
    cc -shared -fPIC -DFAKE_MODE=$m -I"$ROOT/include" \
       "$TMP/fake_plugin.c" -o "$TMP/fake$m.so" || {
        echo "FAIL: cannot build fake plugin mode $m"; exit 1; }
done
GOOD="$TMP/fake0.so"; INITFAIL="$TMP/fake1.so"; STARTFAIL="$TMP/fake2.so"
BADABI="$TMP/fake3.so"; NOHOOK="$TMP/fake4.so"; WEDGE="$TMP/fake5.so"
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
    if [ "$expect" = zero ] && [ $rc -ne 0 ]; then ok=0; fi
    if [ "$expect" = nonzero ] && [ $rc -eq 0 ]; then ok=0; fi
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
run_case dlopen_no_library nonzero "required node 'alpha' failed: no library_path" \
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
run_case multi_depends_cascade nonzero "required node 'beta' failed: dependency 'ghost' died" \
    "$LAUNCHER" "$TMP/c_cascade.json" --multi --duration 5

mkconfig "$TMP/c_sched.json" "alpha|$GOOD|{\"scheduling\":{\"priority\":\"high\"}}"
run_case scheduling_declared nonzero "declares scheduling" \
    "$LAUNCHER" "$TMP/c_sched.json" --duration 1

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

echo "launcher contract: $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
