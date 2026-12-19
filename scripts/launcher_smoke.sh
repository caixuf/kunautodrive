#!/bin/bash
#
# launcher_smoke.sh — flow_launcher 多节点集成冒烟测试
#
# 验证 dlopen 单进程模式下，flow_launcher 能按 config/pipeline.json 加载全部
# 节点插件、正常运行一小段时间并优雅退出。用于 CI 的多进程/多节点集成验证。
#
# 用法:  bash scripts/launcher_smoke.sh [duration]
#
# 退出码: 0 = 通过, 非 0 = 失败
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"
DURATION="${1:-3}"
LOG="$(mktemp /tmp/launcher_smoke.XXXXXX.log)"

cd "$ROOT" || { echo "FAIL: cannot cd to repo root"; exit 1; }

# ── 1. 确保 flow_launcher 已构建 ──────────────────────────────
if [ ! -x "$BUILD_DIR/bin/flow_launcher" ]; then
    echo "FAIL: $BUILD_DIR/bin/flow_launcher not found — build the main project first"
    exit 1
fi

# ── 2. 确保节点插件已构建（独立 cmake 子项目） ────────────────
if [ ! -f "$BUILD_DIR/lib/libflowsim_node.so" ]; then
    echo "INFO: node plugins missing — building modules/adas_nodes ..."
    STRICT_ARG=""
    [ -n "${KUN_STRICT_DEPS:-}" ] && STRICT_ARG="-DKUN_STRICT_DEPS=${KUN_STRICT_DEPS}"
    cmake -B "$BUILD_DIR/modules/adas_nodes" -S "$ROOT/modules/adas_nodes" \
          -DFLOWENGINE_BUILD="$BUILD_DIR" $STRICT_ARG >/dev/null 2>&1 \
        && cmake --build "$BUILD_DIR/modules/adas_nodes" -j"$(nproc)" >/dev/null 2>&1
    if [ ! -f "$BUILD_DIR/lib/libflowsim_node.so" ]; then
        echo "FAIL: could not build node plugins"
        exit 1
    fi
fi

# ── 2.5 pipeline 配置里的插件路径写死 build/lib，按实际 BUILD_DIR 重写 ──
# 构建目录不叫 build 时（CI/独立目录验证），原配置会去不存在的 build/lib
# dlopen，全部插件加载失败。生成临时配置，只改 library_path 前缀，
# 其余相对路径仍从仓库根解析（与 quickstart.sh 的重写口径一致）。
PIPELINE_TMP="$(mktemp /tmp/launcher_smoke_pipeline.XXXXXX.json)"
ROOT="$ROOT" BUILD_DIR="$BUILD_DIR" PIPELINE_TMP="$PIPELINE_TMP" python3 - <<'PY'
import json, os
with open(os.path.join(os.environ["ROOT"], "config", "pipeline.json"),
          encoding="utf-8") as f:
    pipeline = json.load(f)
for process in pipeline.get("processes", []):
    lp = process.get("library_path")
    if isinstance(lp, str) and lp.startswith("build/lib/"):
        process["library_path"] = os.path.join(
            os.environ["BUILD_DIR"], "lib", lp[len("build/lib/"):])
with open(os.environ["PIPELINE_TMP"], "w", encoding="utf-8") as f:
    json.dump(pipeline, f)
PY

# ── 3. 运行 launcher 一小段时间 ───────────────────────────────
# 外层 timeout 是安全网（节点插件构建后 8 节点按 300ms 错峰加载 + DURATION 运行
# + 优雅退出），取固定 90s 上限，独立于较小的 DURATION。
# 2026-08-05 修复：launcher 日志经 f412132 模块化后写到
# ${FLOW_LOG_DIR:-/tmp/flow_logs}/launcher.log，不再出现在 stdout ——
# 旧实现 grep 捕获的 stdout 恒为 0，smoke 从日志模块化起必挂（CI e2e_smoke/
# flow_launcher_smoke 复现）。改数日志文件里**本次 run 的增量**（文件追加式
# 写入，跨 run 累积，必须在 run 前取 before 再取差值）。
LOGDIR="${FLOW_LOG_DIR:-/tmp/flow_logs}"
loaded_before=$(grep -c "loaded  " "$LOGDIR/launcher.log" 2>/dev/null || true)
loaded_before=${loaded_before:-0}
echo "INFO: running flow_launcher (duration=${DURATION}s) ..."
# -k: launcher's SIGTERM handler may itself block on a wedged node thread;
# without a hard kill, `timeout` can wait forever and CTest reports Timeout.
timeout -k 5s 90 "$BUILD_DIR/bin/flow_launcher" "$PIPELINE_TMP" --duration "$DURATION" \
    > "$LOG" 2>&1
rc=$?

# ── 4. 断言 ───────────────────────────────────────────────────
fail=0

if [ $rc -ne 0 ]; then
    echo "FAIL: flow_launcher exited with code $rc (expected clean exit 0)"
    fail=1
fi

# 至少加载的节点数（planning_node 依赖 Eigen，可能缺失，故用下限 6）。
loaded_after=$(grep -c "loaded  " "$LOGDIR/launcher.log" 2>/dev/null || true)
loaded_after=${loaded_after:-0}
loaded=$((loaded_after - loaded_before))
if [ "$loaded" -lt 6 ]; then
    echo "FAIL: only $loaded nodes loaded (expected >= 6)"
    fail=1
else
    echo "INFO: $loaded nodes loaded"
fi

if grep -q "init() failed" "$LOG"; then
    echo "FAIL: a node reported init() failure"
    fail=1
fi

if grep -qiE "incompatible plugin ABI" "$LOG"; then
    echo "FAIL: plugin ABI mismatch detected"
    fail=1
fi

if [ $fail -ne 0 ]; then
    echo "───── launcher log tail ─────"
    tail -30 "$LOG"
    rm -f "$LOG" "$PIPELINE_TMP"
    exit 1
fi

echo "PASS: flow_launcher integration smoke test"
rm -f "$LOG" "$PIPELINE_TMP"
exit 0
