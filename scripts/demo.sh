#!/bin/bash
# =============================================================================
# KunAutoDrive Demo — 一键演示脚本 (v2 — 配置驱动插件架构)
#
# 使用 flow_launcher + pipeline_demo.json（默认 demo 档；FLOW_PIPELINE 可覆盖）启动全链路节点插件。
# 主流程不再自动弹浏览器（WSL/无头环境）；仅 --replay 模式会自动打开仪表盘。
#
# 用法:
#   bash scripts/demo.sh              # 默认旗舰场景 park_to_park_city（自动按场景 duration_s=600s 限时），dlopen 单进程模式
#   bash scripts/demo.sh 30           # 30 秒演示
#   bash scripts/demo.sh --multi      # fork+exec 多进程模式
#   bash scripts/demo.sh --manual     # 游戏模式：终端 WASD 键盘直接驾驶 ego
#   bash scripts/demo.sh --scenario scenarios/straight_road.json  # 指定场景
#   bash scripts/demo.sh --scenario scenarios/roundabout.json 40   # 环岛几何
#   bash scripts/demo.sh --scenario scenarios/stop_sign.json 30    # 停止线让行
#   bash scripts/demo.sh --scenario scenarios/city_ring_map.json --route main
#   （3D 层栏右侧 GT / 感知 / Diff 可切换感知覆盖层数据源）
#   bash scripts/demo.sh --start-s 2700 --start-d -1.75            # 从 route 2700m 起跑
#   bash scripts/demo.sh --start-s 2700                            # 同上，未给 --start-d 时落最内侧本向车道中心（不压双黄线）
#   bash scripts/demo.sh --no-browser # 不自动打开浏览器（仅对 --replay 模式生效）
# =============================================================================
set -e

# ── 跨平台可移植性 ────────────────────────────────────────────
# CPU 核数：Linux 用 nproc，macOS 无 nproc 用 sysctl，都缺则退回 4。
NPROC="$( (command -v nproc >/dev/null 2>&1 && nproc) \
          || sysctl -n hw.ncpu 2>/dev/null || echo 4 )"

# ── 环境净化：剔除 IDE/TraE 注入的旧 libstdc++ 库目录（remote-agent）──
# IDE 终端会把 .../lib/remote-agent 注入 LD_LIBRARY_PATH，其自带旧版 libstdc++
# 缺 GLIBCXX_3.4.30+ 符号，导致 cmake/二进制启动即报 "version not found"。
# 本项目不依赖 remote-agent 库；系统自带 libstdc++ (6.0.33) 是新的、含所需符号。
sanitize_ld_path() {
    [ -z "${LD_LIBRARY_PATH:-}" ] && return 0
    local cleaned
    cleaned="$(printf '%s' "$LD_LIBRARY_PATH" | tr ':' '\n' \
               | grep -v 'remote-agent' | grep -v '^$' | paste -sd: -)"
    if [ -z "$cleaned" ]; then
        unset LD_LIBRARY_PATH
    else
        export LD_LIBRARY_PATH="$cleaned"
    fi
}
sanitize_ld_path

# 默认场景：车位到车位全链路（B1 泊出 + 坡道 + 高架 + 地面寻位倒库），600s 旗舰演示。
# 程序化 CBD 世界（4 车道林荫大道 + 龙门架/地标塔 + 坡道爬升 + 6m 高架桥）作独立场景，
# 用于 CI 45s 行为回归与感知线框演示（显式指定）：
#   bash scripts/demo.sh --scenario scenarios/city_procedural_world.json 45
DEFAULT_SCENARIO="${FLOWENGINE_SCENARIO:-scenarios/park_to_park_city.json}"

LOG_DIR="${FLOW_LOG_DIR:-/tmp/flow_logs}"
PID_FILE="${FLOWENGINE_DEMO_PID_FILE:-/tmp/kunautodrive_demo.pids}"
# 拓扑文件路径单源：FLOW_TOPOLOGY_FILE 与 FLOWENGINE_STATE_FILE
# 是同一文件的两个历史名字。旧逻辑 demo 只认前者、monitor 只认
# 后者（还被 pipeline params.state_file 覆写），调用方设隔离路径
# 时 demo 等一个 monitor 永不写的文件，40s 超时自 cleanup 杀
# launcher（2026-12-21 44s 事故）。两名都设且不一致直接报错点名；
# 解析结果同步导出两名，launcher/monitor/flowmond 继承同一路径。
if [ -n "${FLOW_TOPOLOGY_FILE:-}" ] && [ -n "${FLOWENGINE_STATE_FILE:-}" ] \
   && [ "$FLOW_TOPOLOGY_FILE" != "$FLOWENGINE_STATE_FILE" ]; then
  echo "✗ FLOW_TOPOLOGY_FILE ($FLOW_TOPOLOGY_FILE) 与 FLOWENGINE_STATE_FILE ($FLOWENGINE_STATE_FILE) 不一致：同一拓扑文件只能有一个路径，请只设一个或设为相同" >&2
  exit 2
fi
JSON_FILE="${FLOW_TOPOLOGY_FILE:-${FLOWENGINE_STATE_FILE:-/tmp/flow_topology.json}}"
export FLOW_TOPOLOGY_FILE="$JSON_FILE"
export FLOWENGINE_STATE_FILE="$JSON_FILE"
ENVIRONMENT_FILE="${FLOW_ENVIRONMENT_FILE:-/tmp/flow_environment.json}"
LAUNCHER_STDOUT="${FLOW_LAUNCHER_STDOUT:-/tmp/flow_launcher_stdout.txt}"
LAUNCHER_STDERR="${FLOW_LAUNCHER_STDERR:-/tmp/flow_launcher_stderr.txt}"
# 权威世界布局文件按 demo 进程隔离：旧默认全机共用
# /tmp/flow_world_layout.json，多实例并行跑不同场景时互相覆盖，
# 前端请求指纹与文件不一致全程挂「世界模型降级」横幅（p2p 视频
# 残差根因）。未显式指定时用本进程 PID 唯一文件，launcher 内
# flowsim 写、flowmond 读同继承此 env；显式指定尊重调用方。
if [ -z "${FLOW_WORLD_LAYOUT_FILE:-}" ]; then
  FLOW_WORLD_LAYOUT_FILE="/tmp/flow_world_layout_$$.json"
  FLOW_WORLD_LAYOUT_OWNED=1
else
  FLOW_WORLD_LAYOUT_OWNED=0
fi
export FLOW_WORLD_LAYOUT_FILE
SKIP_SERVICES="${FLOW_SKIP_SERVICES:-0}"
SKIP_GLOBAL_CLEANUP="${FLOW_SKIP_GLOBAL_CLEANUP:-0}"
for _arg in "$@"; do
  if [ "$_arg" = "--skip-services" ]; then
    SKIP_SERVICES=1
    SKIP_GLOBAL_CLEANUP=1
  fi
done
BUILD_LOCK="${FLOW_BUILD_LOCK:-}"
SKIP_BUILD="${FLOW_SKIP_BUILD:-0}"
# Foxglove 桥接端口：8765 是 super-agent Workbench 的端口，demo 曾在
# 启动清理时无身份校验杀掉 8765 监听者，把 Workbench 杀进重启循环。
# 默认改 18765；FLOW_FOXGLOVE_PORT 可覆盖，清理时仍按身份校验。
FOXGLOVE_PORT="${FLOW_FOXGLOVE_PORT:-18765}"
case "$FOXGLOVE_PORT" in
  ''|*[!0-9]*)
    echo "✗ FLOW_FOXGLOVE_PORT 不是合法端口: $FOXGLOVE_PORT" >&2
    exit 2
    ;;
esac

terminate_pids() {
  local pids=()
  local pid
  for pid in "$@"; do
    case "$pid" in
      ''|*[!0-9]*) continue ;;
      "$$") continue ;;
    esac
    kill -0 "$pid" 2>/dev/null && pids+=("$pid")
  done
  [ ${#pids[@]} -eq 0 ] && return 0

  for pid in "${pids[@]}"; do kill -TERM "$pid" 2>/dev/null || true; done
  for _ in 1 2 3 4 5 6; do
    local alive=()
    for pid in "${pids[@]}"; do kill -0 "$pid" 2>/dev/null && alive+=("$pid"); done
    [ ${#alive[@]} -eq 0 ] && return 0
    pids=("${alive[@]}")
    sleep 0.5
  done
  for pid in "${pids[@]}"; do kill -KILL "$pid" 2>/dev/null || true; done
}

process_alive() {
  local pid="$1"
  case "$pid" in
    ''|*[!0-9]*) return 1 ;;
  esac
  kill -0 "$pid" 2>/dev/null || return 1
  local stat
  stat="$(ps -p "$pid" -o stat= 2>/dev/null | awk '{print $1}' || true)"
  case "$stat" in
    Z*) return 1 ;;
  esac
  return 0
}

# 查监听 TCP 端口的 PID。不用 ss：WSL2 上 `ss -tlnp` 会卡在
# rtnetlink_rcv_msg（D 状态）并一直握着 rtnl_lock，随后 flow_launcher
# 的 IP_ADD_MEMBERSHIP 也进 D 状态，流水线停在加载节点之前。
listener_pids_for_port() {
  local port="$1"
  local port_hex inodes inode fd target pid
  port_hex=$(printf '%04X' "$port")
  inodes=$(awk -v p="$port_hex" '
    NR > 1 {
      n = split($2, a, ":")
      if (n >= 2 && a[n] == p && $4 == "0A") { print $10 }
    }
  ' /proc/net/tcp /proc/net/tcp6 2>/dev/null | sort -u || true)
  [ -n "$inodes" ] || return 0
  for fd in /proc/[0-9]*/fd/*; do
    target=$(readlink "$fd" 2>/dev/null || true)
    case "$target" in
      socket:\[*\])
        inode="${target#socket:[}"
        inode="${inode%]}"
        if printf '%s\n' "$inodes" | grep -qx "$inode"; then
          pid=$(printf '%s\n' "$fd" | cut -d/ -f3)
          printf '%s\n' "$pid"
        fi
        ;;
    esac
  done | sort -un
}

record_pid() {
  case "${1:-}" in
    ''|*[!0-9]*) return 0 ;;
  esac
  printf '%s %s\n' "$1" "${2:-unknown}" >> "$PID_FILE"
}

pid_matches_label() {
  local pid="$1"
  local label="$2"
  local args
  args="$(ps -p "$pid" -o args= 2>/dev/null || true)"
  [ -z "$args" ] && return 1
  case "$label" in
    flow_launcher) [[ "$args" =~ (^|/)flow_launcher([[:space:]]|$) ]] ;;
    flowmond) [[ "$args" =~ (^|/)flowmond([[:space:]]|$) ]] ;;
    foxglove_bridge) [[ "$args" =~ (^|/)foxglove_bridge\.py([[:space:]]|$) ]] ;;
    beh_log_watcher) [[ "$args" == *flow_beh_monitor.txt* ]] ;;
    *) return 1 ;;
  esac
}

terminate_recorded_pids() {
  [ -f "$PID_FILE" ] || return 0
  local pid label
  local pids=()
  while read -r pid label _; do
    case "$pid" in
      ''|*[!0-9]*) continue ;;
    esac
    if pid_matches_label "$pid" "$label"; then
      pids+=("$pid")
    fi
  done < "$PID_FILE"
  terminate_pids "${pids[@]}"
}

# 端口清理只杀自家残留：按端口绑定期望身份（8800=flowmond、
# FOXGLOVE_PORT=foxglove_bridge），cmdline 对不上的一律不杀并显式
# 报错跳过。教训：8765 曾是 foxglove 默认端口，与 super-agent
# Workbench 撞口，无校验清理把 Workbench 杀进重启循环 60 次。
cleanup_port_listeners() {
  local pair port label pids pid args
  for pair in "8800:flowmond" "$FOXGLOVE_PORT:foxglove_bridge"; do
    port="${pair%%:*}"
    label="${pair##*:}"
    if [ "$port" = "8800" ] && [ "$label" = "foxglove_bridge" ]; then
      echo "⚠ FLOW_FOXGLOVE_PORT=8800 与 flowmond 撞口，跳过 foxglove 端口清理" >&2
      continue
    fi
    pids=""
    if [ -r /proc/net/tcp ]; then
      pids=$(listener_pids_for_port "$port")
    elif command -v lsof >/dev/null 2>&1; then
      pids=$(lsof -ti "tcp:$port" -sTCP:LISTEN 2>/dev/null || true)
    fi
    for pid in $pids; do
      if pid_matches_label "$pid" "$label"; then
        echo "↷ 清理自家残留 $label (PID $pid, 端口 $port)"
        terminate_pids "$pid"
      else
        args="$(ps -p "$pid" -o args= 2>/dev/null | cut -c1-120 || true)"
        echo "⚠ 端口 $port 被非 KunAutoDrive 进程占用 (PID $pid: ${args:-未知})，跳过不杀；自家 $label 可能起不来" >&2
      fi
    done
  done
}

# Kill stale children recorded by the previous demo run. Avoid process-name
# sweeps: this environment may be shared, so only PIDs created by demo.sh are
# eligible for cleanup. Concurrent matrix workers opt out of global cleanup.
if [ "$SKIP_GLOBAL_CLEANUP" != "1" ]; then
  if [ -f "$PID_FILE" ]; then
    terminate_recorded_pids
    rm -f "$PID_FILE"
  fi
  sleep 0.5
fi
# Clean up old per-module log files from previous run
rm -rf "$LOG_DIR" 2>/dev/null || true
mkdir -p "$LOG_DIR"
if [ "$SKIP_GLOBAL_CLEANUP" != "1" ]; then
  cleanup_port_listeners
  sleep 0.5
fi

DURATION=0  # 0 = 自动从场景 duration_s 读取，设置正数 = 覆盖
# 默认无限时模式：场景可能跑超过 duration_s（NPC/事件还在继续），
# 退出由用户 Ctrl+C 触发。需要限时演示时显式传数字：bash demo.sh 60。
AUTO_DURATION_DEFAULT=0  # 0 = 不限时；改非零则恢复"无字段时默认 60s"旧行为
OPEN_BROWSER=true
MULTI_MODE=false
RECORD_MODE=false
GAME_MODE=false
REPLAY_FILE=""
SCENARIO=""  # 留空则用 DEFAULT_SCENARIO（旗舰场景）
START_S=""
START_D=""
ROUTE_ID=""
ROUTE_SCENARIO_TMP=""
MANUAL_MODE=false
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$ROOT/build"
LAUNCHER_BIN="$BUILD_DIR/bin/flow_launcher"
# 默认用 demo 专用档（A3 高阶档落点）；FLOW_PIPELINE 仍可覆盖。
PIPELINE="${FLOW_PIPELINE:-$ROOT/config/pipeline_demo.json}"
BAG_FILE="/tmp/flow_demo_$(date +%Y%m%d_%H%M%S).bag"

while [ $# -gt 0 ]; do
  case "$1" in
    --no-browser) OPEN_BROWSER=false ;;
    --multi) MULTI_MODE=true ;;
    --manual) MANUAL_MODE=true ;;
    --record) RECORD_MODE=true ;;
    --replay) REPLAY_FILE="$2"; shift ;;
    --game) GAME_MODE=true ;;
    --scenario) SCENARIO="$2"; shift ;;
    --route) ROUTE_ID="$2"; shift ;;
    --start-s) START_S="$2"; shift ;;
    --start-d) START_D="$2"; shift ;;
    ''|*[!0-9]*) ;;
    *) DURATION="$1" ;;
  esac
  shift
done

# ── Manual mode: 用 pipeline_manual.json 替代默认 pipeline_demo.json ──
# 游戏模式：删除 planning/control/safety_control/inference，新增 manual_drive
# 节点（终端 WASD 键盘 → control/cmd）。flowsim 无感知地消费 manual_drive
# 发布的 ControlCmd 驱动 ego。--manual 与 --scenario 可组合使用。
if [ "$MANUAL_MODE" = true ]; then
  PIPELINE="$ROOT/config/pipeline_manual.json"
fi

# ── Scenario override: patch pipeline_demo.json's scenario_file ──
# 未指定 --scenario 时用 DEFAULT_SCENARIO（旗舰场景），patch 进临时 pipeline_demo.json。
# --manual 模式下 patch 基底换成 pipeline_manual.json（flowsim 仍读 scenario_file）。
if [ "$MANUAL_MODE" = true ]; then
  PIPELINE_ORIG="$ROOT/config/pipeline_manual.json"
else
  # FLOW_PIPELINE 允许外部注入自定义 pipeline（如 learning_loop.py 换 inference
  # model_path 做影子评估），scenario patch 以它为基底而不是覆盖它。
  PIPELINE_ORIG="${FLOW_PIPELINE:-$ROOT/config/pipeline_demo.json}"
fi
PIPELINE_TMP=""
cleanup_pipeline_tmp() {
  [ -n "$PIPELINE_TMP" ] && rm -f "$PIPELINE_TMP"
  [ -n "${ROUTE_SCENARIO_TMP:-}" ] && rm -f "$ROUTE_SCENARIO_TMP"
  return 0
}
if [ -z "$SCENARIO" ]; then
  SCENARIO="$DEFAULT_SCENARIO"
fi
if [ -n "$SCENARIO" ]; then
  # mktemp 模板差异:GNU 接受 XXXX 后带后缀,BSD(macOS)只认结尾的 X(否则
  # 原样建出 "pipeline_XXXX.json" 并残留、阻塞下次 mkstemp)。用 -t + 结尾 X 的
  # 可移植写法先建无后缀临时文件,再改名加 .json —— 两平台一致。
  PIPELINE_TMP="$(mktemp /tmp/pipeline_XXXXXX)" || { echo "  ✗ mktemp failed"; exit 1; }
  mv "$PIPELINE_TMP" "$PIPELINE_TMP.json"
  PIPELINE_TMP="$PIPELINE_TMP.json"
  trap 'cleanup_pipeline_tmp' EXIT
  SCENARIO_ABS="$([ -f "$SCENARIO" ] && echo "$(cd "$(dirname "$SCENARIO")" && pwd)/$(basename "$SCENARIO")" || echo "$SCENARIO")"
  if [ -n "$ROUTE_ID" ]; then
    ROUTE_SCENARIO_TMP="$(mktemp "$(dirname "$SCENARIO_ABS")/.route_XXXXXX.json")" || {
      echo "  ✗ cannot create route scenario"; exit 1;
    }
    jq --arg route_id "$ROUTE_ID" '.route_id = $route_id' "$SCENARIO_ABS" > "$ROUTE_SCENARIO_TMP"
    SCENARIO_ABS="$ROUTE_SCENARIO_TMP"
  fi
  # `params` is itself a JSON string, so its inner quotes are escaped.
  # 冒号后的空白用 ` *`（零或多个）而非固定一个空格：老节点写成
  # `"scenario_file": "..."`（带空格），而 L3 新增的 odd_monitor / tor_manager
  # 用 compact 形式 `"scenario_file":"..."`（无空格）。原模式强制要求一个空格，
  # 这两个节点永远拿不到 --scenario 指定的场景，其 `odd` / `driver` 注入块静默
  # 失效（L3 场景判 ODD 退出必 FAIL）。
  sed 's|\\\"scenario_file\\\": *\\\"[^\\\"]*\\\"|\\\"scenario_file\\\": \\\"'"$SCENARIO_ABS"'\\\"|g' \
    "$PIPELINE_ORIG" > "$PIPELINE_TMP"
  if [ -n "$START_S" ] || [ -n "$START_D" ]; then
    python3 - "$PIPELINE_TMP" "$START_S" "$START_D" <<'PY'
import json
import sys

path, start_s, start_d = sys.argv[1:]
with open(path, encoding="utf-8") as f:
    pipeline = json.load(f)
for process in pipeline.get("processes", []):
    if process.get("name") != "flowsim":
        continue
    params = json.loads(process.get("params", "{}"))
    if start_s:
        params["start_s"] = float(start_s)
    if start_d:
        params["start_d"] = float(start_d)
    process["params"] = json.dumps(params, separators=(",", ":"))
with open(path, "w", encoding="utf-8") as f:
    json.dump(pipeline, f, indent=2)
PY
    echo "  Start override: s=${START_S:-scenario} d=${START_D:-lane-center}"
  fi
  PIPELINE="$PIPELINE_TMP"
  echo "  Scenario: $SCENARIO_ABS"
fi

# ── Replay: 完整 pipeline 回放 → monitor 重新融合 → 3D 完整还原 ──
# 走 flow_launcher --replay-bag：把 bag 里录的 scene/frame、vehicle/state、
# planning/trajectory、road/geometry 注入 message bus，monitor_node 照常运行
# 并重新生成完整 topology(road_network + 全部 entities + 轨迹 + 红绿灯)。
# 旧实现走 flow_bag --replay 只回放 vehicle/state 单 topic → 3D 只剩空车。
if [ -n "$REPLAY_FILE" ]; then
  echo "═══ Replay Mode: $REPLAY_FILE ═══"
  rm -f "$JSON_FILE"
  cd "$ROOT"
  LAUNCHER_ARGS=("$PIPELINE" --replay-bag "$REPLAY_FILE")
  "$LAUNCHER_BIN" "${LAUNCHER_ARGS[@]}" \
    > "$LAUNCHER_STDOUT" 2>"$LAUNCHER_STDERR" &
  LAUNCHER_PID=$!
  echo "  Replaying via full pipeline (launcher PID $LAUNCHER_PID)..."

  "$BUILD_DIR/bin/flowmond" --port 8800 --html-path "$ROOT/tools/flowboard/index.html" \
    > "${FLOWMOND_LOG:-/tmp/flowmond.log}" 2>&1 &
  SERVER_PID=$!
  echo "  Dashboard: http://localhost:8800"
  if $OPEN_BROWSER; then
    # 等服务器就绪再开浏览器（复用 main path 的 health check 写法）
    for _ in $(seq 1 20); do
      HEALTH_CODE=$(curl -s --max-time 2 -o /dev/null -w '%{http_code}' http://127.0.0.1:8800/api/health 2>/dev/null || echo "000")
      if [ "$HEALTH_CODE" = "200" ]; then break; fi
      sleep 0.25
    done
    xdg-open http://localhost:8800 2>/dev/null || open http://localhost:8800 2>/dev/null || true
  fi
  # launcher 在 bag EOF 后自动停止节点并退出；等待结束再收尾
  wait "$LAUNCHER_PID" 2>/dev/null
  echo "  Replay finished."
  kill "$SERVER_PID" 2>/dev/null
  exit 0
fi

# ── Banner ──────────────────────────────────────────────────
if [ -t 1 ] && [ -n "${TERM:-}" ] && [ "${TERM}" != "dumb" ] && command -v clear >/dev/null 2>&1; then
  clear
fi
cat << 'BANNER'

  ╔══════════════════════════════════════════════════════════╗
  ║                                                          ║
  ║   ███████╗██╗      ██████╗ ██╗    ██╗                  ║
  ║   ██╔════╝██║     ██╔═══██╗██║    ██║                  ║
  ║   █████╗  ██║     ██║   ██║██║ █╗ ██║                  ║
  ║   ██╔══╝  ██║     ██║   ██║██║███╗██║                  ║
  ║   ██║     ███████╗╚██████╔╝╚███╔███╔╝                  ║
  ║   ╚═╝     ╚══════╝ ╚═════╝  ╚══╝╚══╝                   ║
  ║                                                          ║
  ║   E N G I N E                                           ║
  ║   Lightweight Middleware for Autonomous Driving          ║
  ║                                                          ║
  ╚══════════════════════════════════════════════════════════╝

BANNER

   SCENARIO_DISPLAY="${SCENARIO:-$(grep -o 'scenarios/[^\"]*' "$PIPELINE_ORIG" | head -1)}"
   # Auto-detect duration from scenario if not explicitly given
   if [ "$DURATION" -le 0 ] 2>/dev/null; then
     DURATION=$(python3 -c "import json; d=json.load(open('$SCENARIO_ABS')); print(int(d.get('duration_s',0) or 0))" 2>/dev/null || echo 0)
     # DURATION 仍 ≤0 时不再默认 60s 限时：场景里的事件/NPC 在 duration_s 之后
     # 还会继续跑（回收车流、ETC 重复触发等），限时退出会让用户错过后续。
     # 默认 0 = 不限时，由 Ctrl+C 退出。需要限时显式传数字：bash demo.sh 60。
     [ "$DURATION" -le 0 ] 2>/dev/null && DURATION=$AUTO_DURATION_DEFAULT
   fi
   if [ "$DURATION" -gt 0 ] 2>/dev/null; then
     echo "Demo Duration: ${DURATION}s   Mode: $([ "$MULTI_MODE" = true ] && echo "Multi-Process" || echo "Single-Process (dlopen)")   Scenario: ${SCENARIO_DISPLAY:-default}"
   else
     echo "Demo Duration: ∞ (Ctrl+C 退出)   Mode: $([ "$MULTI_MODE" = true ] && echo "Multi-Process" || echo "Single-Process (dlopen)")   Scenario: ${SCENARIO_DISPLAY:-default}"
   fi
   if [ "$MANUAL_MODE" = true ]; then
     echo "  🎮 Manual Drive Mode: WASD=油门/刹车/转向  空格=手刹  q=退出  (pipeline_manual.json)"
   fi
echo ""

# ── Build ───────────────────────────────────────────────────
echo "───[1/4] Building..."
if [ "$SKIP_BUILD" = "1" ]; then
  echo "  ↷ Build skipped (prebuilt isolated evaluation runtime)"
elif [ -n "$BUILD_LOCK" ] && command -v flock >/dev/null 2>&1; then
  exec 9>"$BUILD_LOCK"
  flock 9
fi
if [ "$SKIP_BUILD" != "1" ]; then
  # 依赖契约 strict 转发（与 build.sh 同口径）：KUN_STRICT_DEPS 环境变量
  # 同时传主构建与插件，CI 里 demo.sh 不再靠 CMakeCache 残留 strict；
  # 本地未设环境变量时不传，sibling 联调口径不变。
  STRICT_ARG=""
  [ -n "${KUN_STRICT_DEPS:-}" ] && STRICT_ARG="-DKUN_STRICT_DEPS=${KUN_STRICT_DEPS}"
  if [ ! -f "$BUILD_DIR/CMakeCache.txt" ] || [ -n "$STRICT_ARG" ]; then
    echo "  First build, this may take a moment..."
    # 仅 Linux 强制 gcc（项目在 Ubuntu/CI 上以 gcc 为准）；macOS 无 gcc，用系统
    # 默认 Apple clang（C++20 协程 -std=c++20 原生支持，无需 -fcoroutines）。
    CC_ARG=""
    [ "$(uname -s)" = "Linux" ] && CC_ARG="-DCMAKE_C_COMPILER=gcc"
    cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release $CC_ARG $STRICT_ARG > /dev/null 2>&1
  fi

  # 确定构建目标：flow_launcher、flow_node_host、flowmond 为核心目标；
  # frenet_bridge 与 frenet_planner 在可用时一同构建，若目标尚未生成则跳过避免阻断构建
  BUILD_TARGETS=(flow_launcher flow_node_host flowmond)
  if cmake --build "$BUILD_DIR" --target help 2>/dev/null | grep -q ' frenet_bridge'; then
    BUILD_TARGETS+=(frenet_bridge frenet_planner)
  fi

set -o pipefail  # scoped to this build block only — restored via `set +o pipefail`
                 # below once both `cmake --build ... | tail -1` calls are done, so
                 # a build failure surfaces (pipeline exit = cmake's, not tail's)
                 # without changing pipe-failure semantics for the rest of the script.
if ! cmake --build "$BUILD_DIR" --target "${BUILD_TARGETS[@]}" -j"$NPROC" 2>&1 | tail -1; then
  echo "  ✗ Build failed for ${BUILD_TARGETS[*]} — re-run without the trailing"
  echo "    'tail -1' filter (cmake --build \"$BUILD_DIR\" --target ${BUILD_TARGETS[*]}) to see the full error."
  exit 1
fi
# Also build node plugins. They live in a separate CMake project, so the main
# flow_launcher target does not automatically rebuild them after node source edits.
echo "  Building node plugins..."
# 自动检测 ONNX Runtime：头文件存在则启用 ONNX（可选，缺失时回退 tiny-MLP，不影响 demo）
ONNX_FLAG=""
if [ -f /usr/local/include/onnxruntime/onnxruntime_cxx_api.h ] || \
   [ -f /usr/include/onnxruntime/onnxruntime_cxx_api.h ]; then
    ONNX_FLAG="-DENABLE_ONNX=ON"
    echo "    ONNX Runtime detected — enabling HAVE_ONNXRUNTIME"
fi
ADAS_CFG_LOG=$(cmake -B "$BUILD_DIR/modules/adas_nodes" -S "$ROOT/modules/adas_nodes" \
  -DFLOWENGINE_BUILD="$BUILD_DIR" $ONNX_FLAG $STRICT_ARG 2>&1)
ADAS_CFG_STATUS=$?
if [ $ADAS_CFG_STATUS -ne 0 ]; then
  echo "$ADAS_CFG_LOG"
  echo "  ✗ Node plugin CMake configuration failed (exit $ADAS_CFG_STATUS)"
  exit 1
fi
# Surface any other configure-time warnings/errors too (not just the Eigen/
# Frenet fallback case handled separately below) — this log used to be
# swallowed entirely (> /dev/null), which meant genuine misconfigurations
# were undebuggable from demo.sh output.
ADAS_CFG_EXTRA_WARN=$(echo "$ADAS_CFG_LOG" | grep -i "warning\|error" || true)
if [ -n "$ADAS_CFG_EXTRA_WARN" ]; then
  echo "  ⚠ Node plugin CMake configuration reported warnings/errors:"
  echo "$ADAS_CFG_EXTRA_WARN" | sed 's/^/    /'
fi
if ! cmake --build "$BUILD_DIR/modules/adas_nodes" -j"$NPROC" 2>&1 | tail -1; then
  echo "  ✗ Build failed for node plugins — re-run without the trailing 'tail -1' filter"
  echo "    (cmake --build \"$BUILD_DIR/modules/adas_nodes\") to see the full error."
  exit 1
fi
set +o pipefail
echo "  ✓ Build complete"
# planning_node silently degrades to a lane-keep-only fallback (no overtaking /
# lane changes) when the Frenet planner isn't linked in (missing Eigen). Make
# this loud instead of a one-line cmake log nobody reads.
if echo "$ADAS_CFG_LOG" | grep -q "planning_node: building in fallback mode"; then
  # Fail-closed（2026-12-21 park_to_park_city 0.5m/s 蠕行实锤）：
  # fallback planning 的速度剖面首点 v=ego 当前速度，control 近窗
  # 最小 v 自锁，ego 全程蠕行且表面像控制/规划回归。demo 是运行
  # 路径不是诊断路径，见 fallback 直接失败，不许带病跑。正常路径
  # 下 modules configure 已 FATAL（cmake/FrenetFallbackGate.cmake），
  # 这里是纵深防御（旧构建缓存/显式 ALLOW_NO_EIGEN 漏入时兜底）。
  echo ""
  echo "  ✗ Frenet planner NOT built — planning_node in fallback mode; refusing to run."
  echo "    The configure log above reports the ACTUAL reason (frenet_bridge / frenet_planner libs"
  echo "    and/or Eigen). Common fixes:"
  echo "      - Eigen missing:        sudo apt install libeigen3-dev"
  echo "      - frenet libs missing:  cmake --build \"$BUILD_DIR\" --target frenet_bridge frenet_planner"
  echo "                              then re-run this script."
  echo ""
  exit 1
fi
if [ -n "$BUILD_LOCK" ] && command -v flock >/dev/null 2>&1; then
  flock -u 9
  exec 9>&-
fi
fi

# ── Cleanup handler ─────────────────────────────────────────
# Runs on normal exit AND on Ctrl+C (INT) / TERM. It must:
#   1. run at most once (INT → cleanup → exit → EXIT would otherwise re-enter),
#   2. never block forever (a plain `wait` hangs if a child ignores SIGTERM —
#      that is exactly why a "demo.sh" process was left lingering after Ctrl+C),
#   3. reap the whole process tree, including flow_node_host children that
#      flow_launcher fork+execs in --multi mode.
CLEANED_UP=false
cleanup() {
  $CLEANED_UP && return 0
  CLEANED_UP=true
  echo ""
  echo "───[Cleanup] Shutting down..."

  terminate_pids "${TAIL_BEH_PID:-}" "${LAUNCHER_PID:-}" "${BRIDGE_PID:-}" "${SERVER_PID:-}"
  if [ -f "$PID_FILE" ]; then
    terminate_recorded_pids
    rm -f "$PID_FILE"
  fi

  # 保留拓扑文件供评估器/evaluator 事后分析（不删除）
  [ -f "$JSON_FILE" ] && cp "$JSON_FILE" "${JSON_FILE%.json}_$(date +%Y%m%d_%H%M%S).json" 2>/dev/null || true
  # 退出游戏模式（flowsim 恢复正常 control_node 驱动）
  rm -f /tmp/game_mode /tmp/game_input.json "$ENVIRONMENT_FILE" 2>/dev/null || true
  # 自有隔离布局文件退出时先回拷默认路径（evaluator/事后工具
  # 按 /tmp/flow_world_layout.json 取证的兼容口径），再删除
  # 隔离文件不攒 /tmp 垃圾。运行期隔离不变，退出后 last-wins。
  if [ "${FLOW_WORLD_LAYOUT_OWNED:-0}" = "1" ]; then
    [ -f "$FLOW_WORLD_LAYOUT_FILE" ] && cp "$FLOW_WORLD_LAYOUT_FILE" /tmp/flow_world_layout.json 2>/dev/null || true
    rm -f "$FLOW_WORLD_LAYOUT_FILE" 2>/dev/null || true
  fi
  cleanup_pipeline_tmp

  echo ""
  echo "  ╔══════════════════════════════════════╗"
  echo "  ║  Demo Complete — KunAutoDrive v2.0     ║"
  echo "  ║  Plugin Architecture                 ║"
  echo "  ║  github.com/caixuf/kunautodrive        ║"
  echo "  ╚══════════════════════════════════════╝"
  # Note: no explicit `exit` here — the INT/TERM traps below exit after us,
  # and the EXIT trap just unwinds (guarded so we only run once).
}
# On Ctrl+C / TERM we must actually terminate: without an explicit exit the
# interrupted `sleep` in the monitor loop would resume and keep the demo alive.
# Exit codes follow the shell convention 128+signal (SIGINT=2 → 130, SIGTERM=15 → 143).
trap 'cleanup' EXIT
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM

# ── Start flow_launcher with pipeline ───────────────────────
echo "───[2/4] Starting pipeline (flowsim→sensor_model→perception→fusion→planning→control→monitor)..."
rm -f "$JSON_FILE" "$ENVIRONMENT_FILE"
cd "$ROOT"  # run from root so build/lib/ paths resolve

LAUNCHER_ARGS=("$PIPELINE")
[ "$DURATION" -gt 0 ] 2>/dev/null && LAUNCHER_ARGS+=(--duration "$DURATION")
[ "$MULTI_MODE" = true ] && LAUNCHER_ARGS+=(--multi)
if [ "$RECORD_MODE" = true ]; then
  LAUNCHER_ARGS+=(--bag "$BAG_FILE")
  echo "  Recording to: $BAG_FILE"
fi
if [ "$GAME_MODE" = true ]; then
  # 游戏模式：flowsim 主循环读 /tmp/game_input.json 当控制指令（玩家键盘）
  touch /tmp/game_mode
  echo "  🎮 GAME MODE: 浏览器打开 http://localhost:8800/?game=1"
  echo "     方向键/WASD 开车（↑油门 ↓刹车 ←→转向，空格手刹）"
fi
[ "$MULTI_MODE" = true ] && echo "  Multi-process mode: each node runs as a separate process"

"$LAUNCHER_BIN" "${LAUNCHER_ARGS[@]}" \
  > "$LAUNCHER_STDOUT" 2>"$LAUNCHER_STDERR" &
LAUNCHER_PID=$!
LAUNCHER_STARTED_AT=$(date +%s)
record_pid "$LAUNCHER_PID" flow_launcher
sleep 1
if ! kill -0 $LAUNCHER_PID 2>/dev/null; then
  echo "  ✗ Pipeline failed! Check $LAUNCHER_STDERR"
  cat "$LAUNCHER_STDERR" 2>/dev/null || true
  exit 1
fi
echo "  ✓ Pipeline running (PID $LAUNCHER_PID)"

# ── Start dashboard server (file bridge: read the topology snapshot) ──
# 依据 VISUALIZATION_ARCHITECTURE.md: flowmond 拥有独立 MessageBus,
# 看不到 flow_launcher 进程内的数据, launch 演示必须用文件桥接。
echo "───[3/4] Starting dashboard..."
# Wait for monitor node to write first snapshot.
# 预算（2026-10-08 放宽 15s→40s）：CI nightly 跑 scenario_regression（workers=1
# 顺序）时，每个场景都是完整 pipeline + monitor；CI runner 冷启动/高负载下
# monitor 首帧常 >15s，于是整矩阵齐刷刷 "no topology samples collected" 被判
# FAIL（实测 nightly 2026-10-04~10-08 连续失败）。这是启动竞态，不是行为回归。
#
# 预算上限自适应：等待步数不得让"等待 + 运行"超过 demo 时长 —— 短 demo（如
# 评估器默认 20s）若等 40s 会先耗尽时长再退出，反而制造"没采到样本"。取
# min(默认上限, 时长相关)，并保留 FLOW_TOPO_WAIT_STEPS 显式覆盖。
WAIT_STEPS="${FLOW_TOPO_WAIT_STEPS:-80}"   # 默认上限 80 × 0.5s = 40s
if [ "${FLOW_TOPO_WAIT_STEPS:-}" = "" ] && [ "${DURATION:-0}" -gt 0 ] 2>/dev/null; then
  # 至少给 10s，至多不超过 "时长 - 5s"（留出实际运行时间）
  _cap=$(( (DURATION - 5) * 2 ))
  [ "$_cap" -lt 20 ] && _cap=20
  [ "$_cap" -lt "$WAIT_STEPS" ] && WAIT_STEPS="$_cap"
fi
for _ in $(seq 1 "$WAIT_STEPS"); do
  if [ -s "$JSON_FILE" ]; then break; fi
  sleep 0.5
done
if [ ! -s "$JSON_FILE" ]; then
  echo "  ✗ Timeout waiting for $JSON_FILE after $((WAIT_STEPS/2))s — monitor node may have failed"
  # 路径不一致点名：launcher 还活着、且默认路径有本轮新拓扑，
  # 说明 monitor 写去了别处（pipeline params.state_file 覆写或
  # env 名对不上），不是 monitor 没起来，别误导排查方向。
  if kill -0 "$LAUNCHER_PID" 2>/dev/null \
     && [ "$JSON_FILE" != "/tmp/flow_topology.json" ] \
     && [ -s /tmp/flow_topology.json ] \
     && [ /tmp/flow_topology.json -nt "$LAUNCHER_STDERR" ]; then
    echo "    ⚠ launcher 仍在运行且 /tmp/flow_topology.json 有新拓扑：monitor 写到了默认路径，与等待路径 $JSON_FILE 不一致（查 pipeline params.state_file / FLOWENGINE_STATE_FILE / FLOW_TOPOLOGY_FILE）"
  fi
  echo "    检查 $LAUNCHER_STDERR；CI/并行可调大 FLOW_TOPO_WAIT_STEPS"
  # 把失败原因带进评估器日志。nightly 2026-10 全部插件 dlopen 失败时，
  # 原因只写在 launcher stderr，这里不打印的话上游只看得到 "no topology samples"。
  if [ -s "$LAUNCHER_STDERR" ]; then
    echo "    --- $LAUNCHER_STDERR (tail) ---"
    tail -n 40 "$LAUNCHER_STDERR" || true
  fi
  # discovery_create 返回后才会打 "scheduler mode"。停在 QoS 那一行，
  # 就是组播加入卡在 rtnl，不是 monitor 没起来。
  _DISC_SRC="$LAUNCHER_STDERR"
  if [ -s "$LOG_DIR/launcher.log" ]; then
    _DISC_SRC="$LOG_DIR/launcher.log"
  fi
  if [ -s "$_DISC_SRC" ] && ! grep -q "scheduler mode" "$_DISC_SRC"; then
    echo "    launcher 还停在 discovery 之前（rtnl_lock）。别的 ss/ip 可能卡在 rtnetlink。"
    echo "    进程状态: $(ps -p "$LAUNCHER_PID" -o stat=,wchan= 2>/dev/null || true)"
  fi
  if ! kill -0 "$LAUNCHER_PID" 2>/dev/null; then
    echo "    launcher PID $LAUNCHER_PID already exited"
  fi
  if [ "$SKIP_SERVICES" = "1" ] || [ "${FLOW_REQUIRE_TOPOLOGY:-0}" = "1" ]; then
    # 非交互调用方：无 topology 即无法评估，直接失败而非让下游误报空样本
    exit 4
  fi
fi
if [ "$SKIP_SERVICES" = "1" ]; then
  echo "  ↷ Dashboard and Foxglove bridge disabled for isolated evaluation worker"
else
  "$BUILD_DIR/bin/flowmond" --port 8800 --html-path "$ROOT/tools/flowboard/index.html" \
    > "${FLOWMOND_LOG:-/tmp/flowmond.log}" 2>&1 &
  SERVER_PID=$!
  record_pid "$SERVER_PID" flowmond
  sleep 2
  if kill -0 $SERVER_PID 2>/dev/null; then
      # Self-check: verify the server actually responds
      CHECK=$(curl -s --max-time 3 -o /dev/null -w '%{http_code}' http://127.0.0.1:8800/api/health 2>/dev/null || echo "000")
      if [ "$CHECK" = "200" ]; then
          echo "  ✓ Dashboard at http://localhost:8800"
          # 一键演示：有图形会话才自动开浏览器（CI/无头环境静默跳过）
          if $OPEN_BROWSER && { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ] || [ "$(uname)" = "Darwin" ]; }; then
              ( xdg-open http://localhost:8800 >/dev/null 2>&1 || open http://localhost:8800 >/dev/null 2>&1 || true ) &
          fi
      else
          echo "  ✗ Dashboard started but not responding (HTTP $CHECK)"
          echo "  Server log:"
          cat "${FLOWMOND_LOG:-/tmp/flowmond.log}"
      fi
    else
      echo "  ✗ flowmond failed! Check ${FLOWMOND_LOG:-/tmp/flowmond.log}"
      cat "${FLOWMOND_LOG:-/tmp/flowmond.log}"
    fi
  python3 "$ROOT/tools/foxglove_bridge.py" --port "$FOXGLOVE_PORT" --json-file "$JSON_FILE" \
    > "${FOXGLOVE_LOG:-/tmp/foxglove_bridge.log}" 2>&1 &
  BRIDGE_PID=$!
  record_pid "$BRIDGE_PID" foxglove_bridge
  sleep 1
  if kill -0 $BRIDGE_PID 2>/dev/null; then
    echo "  ✓ 3D Bridge at ws://localhost:$FOXGLOVE_PORT (Foxglove Studio)"
  else
    echo "  ✗ foxglove_bridge failed! 端口 $FOXGLOVE_PORT 可能被占用，log:"
    cat "${FOXGLOVE_LOG:-/tmp/foxglove_bridge.log}"
  fi
fi

# ── Live monitor ────────────────────────────────────────────
echo "───[4/4] Live monitor (${DURATION}s)..."
echo ""

# 准备行为日志过滤（筛选 [BEH]、[SM] 和 [INV] 日志行）
BEH_LOG="${FLOW_BEH_LOG:-/tmp/flow_beh_monitor.txt}"
: > "$BEH_LOG"  # 清空
sleep 1  # 等日志文件就绪
# 旧实现是 `tail -F | grep &`：EXIT trap 只能杀到管道最后一个进程，
# macOS 又没有 GNU tail --pid，tail 孙进程会泄漏并持有评估器 stdout 管道。
# 用一个 Python watcher 轮询文件，cleanup 只需按 PID 杀一个进程。
python3 - "$LOG_DIR/launcher.log" "$LAUNCHER_STDERR" "$BEH_LOG" <<'PY' &
import os
import re
import sys
import time

primary, fallback, out_path = sys.argv[1:4]
pat = re.compile(r"\[(BEH|SM|INV)\]")
path = None
fp = None
pos = 0

def select_path():
    return primary if os.path.exists(primary) else fallback

while True:
    wanted = select_path()
    try:
        st = os.stat(wanted)
    except OSError:
        time.sleep(0.2)
        continue
    if wanted != path or fp is None:
        if fp:
            fp.close()
        path = wanted
        fp = open(path, "r", encoding="utf-8", errors="replace")
        pos = 0
    if st.st_size < pos:
        fp.seek(0)
    for line in fp:
        if pat.search(line):
            with open(out_path, "a", encoding="utf-8") as out:
                out.write(line)
                out.flush()
    pos = fp.tell()
    time.sleep(0.2)
PY
TAIL_BEH_PID=$!
record_pid "$TAIL_BEH_PID" beh_log_watcher

# ── 栈行：按生效配置生成，不硬编码 ──────────────────────────
# 口径铁律：横幅必须与实跑一致。物理/感知/控制标签一律从 pipeline JSON 读；
# MPC 开关读 ltv_mpc_enable（control_node.cpp:1577 的真键，mpc_horizon 是死配置）。
# 感知源标签（GT/SENSOR）由渲染器的 perception_source() 独家给出——demo.sh 不自己
# 解析 perception.mode，否则节点默认值一改，横幅与状态栏的标签就会打架。
PERC_SRC="$(python3 - "$PIPELINE" "$ROOT/tools/demo_status_panel.py" 2>/dev/null <<'PY'
import importlib.util, json, sys
try:
    spec = importlib.util.spec_from_file_location("demo_status_panel", sys.argv[2])
    panel = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(panel)
    cfg = json.load(open(sys.argv[1], encoding="utf-8"))
except Exception:
    raise SystemExit(1)
print(panel.perception_source(cfg))
PY
)" || true
[ -n "$PERC_SRC" ] || PERC_SRC="GT"
# 终端宽度：tput cols 与 COLUMNS 取较大者。stdout 非 tty 时 tput 只报 terminfo
# 默认值（通常 80），而 bash 交互式 shell 设置的 COLUMNS 未必导出给子进程——
# 只看 tput 会把 200 列终端当成 80 列，状态行被过度截断。COLUMNS 只在纯数字时
# 才参与比较；两边都拿不到合法值时仍回落到 120。
TERM_COLS="$(tput cols 2>/dev/null || echo '')"
case "$TERM_COLS" in ''|*[!0-9]*) TERM_COLS='' ;; esac
_cols_env="${COLUMNS:-}"
case "$_cols_env" in ''|*[!0-9]*) _cols_env='' ;; esac
if [ -n "$_cols_env" ]; then
  if [ -z "$TERM_COLS" ] || [ "$(( 10#$_cols_env ))" -gt "$(( 10#$TERM_COLS ))" ]; then
    TERM_COLS="$_cols_env"
  fi
fi
case "$TERM_COLS" in ''|*[!0-9]*) TERM_COLS=120 ;; esac

# ── 状态行的宽度预算 ────────────────────────────────────────────
# 渲染器只知道自己输出的那段内容有多宽，不知道外面还套着固定前缀和末尾空格；
# 把整行终端宽原样交给它，窄终端下状态行会超出终端宽而折行（spec §4.2
# 「不让终端悄悄折行」），可选字段（mpc=off / bus max）也会被挤掉。
# 所以先把固定开销量出来，只把剩下的宽度交给渲染器。
#
# 开销 = 前缀 + 末尾，按「显示列数」与「UTF-8 字节数」取大者：⏱ 是 3 字节
# 但只占 1 列（East-Asian Ambiguous，本仓库按 1 列计，同 tools/driving_test.py
# 的 _disp_width），取字节数兜底，终端把它当宽字形渲染时也不会超宽。
# 前缀里的 %3ds 至少渲染 3 位数字，但**不截断**：秒数 ≥1000 时前缀多占 1 列
# （显示列 999→13、1000→14、10000→15、100000→16；字节 15/16/17/18）。
# 开销按字节上界 15 预留（真实显示宽 13，余 2 列），所以整行宽在 1000~9999 秒
# 时 ≤ cols−1、10000~99999 秒时 ≤ cols，仅 ≥100000 秒（27.8 小时）才超 1 列。
# demo 默认 15~30 秒，--manual 无限模式到 10000 秒之前也不触发。
STATUS_PREFIX='  ⏱ %3ds  |  '   # 状态行前缀（printf 格式片段）
STATUS_SUFFIX='  '               # 状态行末尾
STATUS_OVERHEAD="$(python3 - "$ROOT/tools/demo_status_panel.py" "$STATUS_PREFIX" "$STATUS_SUFFIX" <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("demo_status_panel", sys.argv[1])
panel = importlib.util.module_from_spec(spec)
spec.loader.exec_module(panel)
prefix = sys.argv[2] % 999          # %3ds → 999s（3 位秒数样本；≥1000 秒时前缀更宽）
suffix = sys.argv[3]
def span(text):
    # 显示列数与 UTF-8 字节数取大者
    return max(panel.display_width(text), len(text.encode("utf-8")))
print(span(prefix) + span(suffix))
PY
)" || true
case "$STATUS_OVERHEAD" in ''|*[!0-9]*) STATUS_OVERHEAD=0 ;; esac
if [ "$STATUS_OVERHEAD" -eq 0 ]; then
  # python 不可用时退回同一对字符串的 UTF-8 字节长度（字节数 >= 显示列数，
  # 宁可少显示，也不折行）。只用 bash 内建：LC_ALL=C 下 ${#s} 按字节计，
  # 不依赖 PATH 上的 wc/tr，PATH 坏了也不会把余量退化成 0。
  _pre_rendered="$(printf "$STATUS_PREFIX" 999 2>/dev/null || true)"
  _pre_bytes="$(LC_ALL=C; printf '%s' "${#_pre_rendered}")"
  case "$_pre_bytes" in ''|*[!0-9]*) _pre_bytes=0 ;; esac
  if [ "$_pre_bytes" -eq 0 ]; then
    # printf 也不行时退回未展开 %3ds 的字面量长度（同样 >= 显示列数）。
    _pre_bytes="$(LC_ALL=C; printf '%s' "${#STATUS_PREFIX}")"
    case "$_pre_bytes" in ''|*[!0-9]*) _pre_bytes=0 ;; esac
  fi
  _suf_bytes="$(LC_ALL=C; printf '%s' "${#STATUS_SUFFIX}")"
  case "$_suf_bytes" in ''|*[!0-9]*) _suf_bytes=0 ;; esac
  STATUS_OVERHEAD=$(( _pre_bytes + _suf_bytes ))
fi
# 内容预算 = 终端宽 - 固定开销；窄到 <= 0 时退成 0（渲染器对 width<=0 返回空串，
# 下面已有 "waiting for data..." 兜底），绝不给渲染器负宽度。
STATUS_WIDTH=$(( 10#$TERM_COLS - 10#$STATUS_OVERHEAD ))
if [ "$STATUS_WIDTH" -lt 0 ]; then
  STATUS_WIDTH=0
fi

# 栈行盒（含上下边框）由渲染器整体输出，demo.sh 不再自己拼边框——
# 边框宽度与内容宽度同源，不可能对不齐。
STACK_LINES="$(python3 "$ROOT/tools/demo_status_panel.py" stack "$PIPELINE" 2>/dev/null || true)"
if [ -n "$STACK_LINES" ]; then
  printf '%s\n' "$STACK_LINES"
else
  echo "  (pipeline 读取失败，无法生成栈行；检查 config/pipeline_demo.json)"
fi
echo ""

ELAPSED=0
BEH_LINECOUNT=0
PIPELINE_EXITED_EARLY=false
LAUNCHER_RC=""
# 持续运行: DURATION=0 时无限循环，直到脚本被 Ctrl+C 终止
while true; do
  # 限时模式: 达到时长后退出循环
  if [ "$DURATION" -gt 0 ] 2>/dev/null && [ $ELAPSED -ge $DURATION ]; then break; fi
  if ! process_alive "$LAUNCHER_PID"; then
    set +e
    wait "$LAUNCHER_PID"
    LAUNCHER_RC=$?
    set -e
    LAUNCHER_RUNTIME=$(( $(date +%s) - LAUNCHER_STARTED_AT ))
    # flow_launcher exits by itself when --duration elapses. Compare against
    # launcher wall time, not the live-monitor counter: dashboard setup happens
    # after launcher start and can make ELAPSED several seconds behind.
    if [ "$LAUNCHER_RC" -ne 0 ] || [ "$DURATION" -le 0 ] 2>/dev/null || [ $LAUNCHER_RUNTIME -lt $((DURATION - 2)) ]; then
      PIPELINE_EXITED_EARLY=true
      echo ""
      echo "  ✗ Pipeline exited before demo duration completed (PID $LAUNCHER_PID, rc=$LAUNCHER_RC, runtime=${LAUNCHER_RUNTIME}s)"
    fi
    break
  fi

  # ── 显示新增的 [BEH] / [SM] 日志行 ──
  if [ -f "$BEH_LOG" ]; then
    CURRENT_LC=$(wc -l < "$BEH_LOG" 2>/dev/null || echo 0)
    if [ "$CURRENT_LC" -gt "$BEH_LINECOUNT" ]; then
      # 显示新增的行（最多 5 行，避免刷屏）
      DISPLAY_LINES=$((CURRENT_LC - BEH_LINECOUNT))
      [ "$DISPLAY_LINES" -gt 5 ] && DISPLAY_LINES=5
      START_LINE=$((CURRENT_LC - DISPLAY_LINES + 1))
      [ "$START_LINE" -le 0 ] && START_LINE=1
      sed -n "${START_LINE},${CURRENT_LC}p" "$BEH_LOG" 2>/dev/null | while IFS= read -r line; do
        # 高亮：[BEH] 用青色，[SM] 用黄色
        if echo "$line" | grep -q '\[BEH\]'; then
          echo -e "\n  \033[36m$(echo "$line" | grep -oE '\[BEH\].*' || echo "$line")\033[0m"
        elif echo "$line" | grep -q '\[SM\]'; then
          echo -e "\n  \033[33m$(echo "$line" | grep -oE '\[SM\].*' || echo "$line")\033[0m"
        elif echo "$line" | grep -q '\[INV\]'; then
          echo -e "\n  \033[31m$(echo "$line" | grep -oE '\[INV\].*' || echo "$line")\033[0m"
        fi
      done
      BEH_LINECOUNT=$CURRENT_LC
    fi
  fi

  # ── 主状态行 ──
  if [ -f "$JSON_FILE" ]; then
    # 总线延迟由渲染器从核心链 topic 的 lat_us 取，不再用 metrics.latency
    # （那是 fusion 的 GPS 路径延迟，无 GPS 样本时恒 0，会显示成"零延迟"）。
    STATS=$(python3 "$ROOT/tools/demo_status_panel.py" status "$JSON_FILE" "$PERC_SRC" "$STATUS_WIDTH" 2>/dev/null || true)
    [ -n "$STATS" ] || STATS="waiting for data..."
    printf "\r${STATUS_PREFIX}%s${STATUS_SUFFIX}" "$ELAPSED" "$STATS"
  else
    printf "\r${STATUS_PREFIX}waiting for data..." "$ELAPSED"
  fi
  sleep 1
  ELAPSED=$((ELAPSED + 1))
done
echo ""
echo ""

# ── Print summary ───────────────────────────────────────────
echo "═══ Pipeline Summary ═══"

# 汇总唯一事实源 = /tmp/flow_topology.json（monitor 聚合后的公共数据源）。
# 收尾证据块由渲染器统一出口（tools/demo_status_panel.py summary），与状态行同源：
# 同一套渲染器、同一份 perc_src，感知源等口径不会各说各话。
# 但 MPC 这两处口径本就不同：横幅的 MPC 读**配置档** control.ltv_mpc_enable
# （配置未声明则显示"节点默认"），收尾的 mpc= 读**运行时**
# metrics.control_debug.mpc_used（这一轮是否真走了 MPC）。配置关掉而运行时
# 回退条件成立时 control 仍可能把 mpc_used 置 true，于是横幅与收尾会不一致
# ——那是如实呈现两个不同口径，不是 bug。
python3 "$ROOT/tools/demo_status_panel.py" summary "$JSON_FILE" "$PERC_SRC" || true
echo ""
echo "  Logs       : $LOG_DIR/{launcher,flowsim,planning,control,...}.log"
echo ""
echo "  Dashboard  : http://localhost:8800"
echo "  Topology   : tools/topology_viewer.html (standalone)"
if [ "$RECORD_MODE" = true ] && [ -f "$BAG_FILE" ]; then
  BAG_SIZE=$(du -h "$BAG_FILE" 2>/dev/null | cut -f1)
  echo "  Bag        : $BAG_FILE ($BAG_SIZE)"
fi
echo "  CI Status  : github.com/caixuf/kunautodrive/actions"

if [ "$PIPELINE_EXITED_EARLY" = true ]; then
  exit 1
fi
