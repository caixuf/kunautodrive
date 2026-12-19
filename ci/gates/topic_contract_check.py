#!/usr/bin/env python3
"""Lock pipeline subscribe/publish to NodePlugin s_inputs/s_outputs.

default profile  → set equality (JSON must declare every code topic)
experimental/hw → JSON ⊆ code only (no phantom topics)

Plus publisher-existence check (config-wide): every subscribe topic must have
a publisher somewhere in this config (any process's s_outputs or JSON publish),
otherwise → FAIL. Catches typo subscriptions and disconnected pipeline
sections that the JSON-vs-code topic contract misses. Configs may add an
`allow_hung_subs` list to opt out of specific known-conditional subscriptions.

Usage:
  python3 ci/gates/topic_contract_check.py
  python3 ci/gates/topic_contract_check.py --config config/pipeline.json
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))

from _common import strip_comments  # noqa: E402

# 发布声明的 `type` 必须是 msg_codegen 里真实存在的 IDL 结构体；否则运行时
# 只是"声明了一个不存在的类型"。2026-11 实测抓到两处静默错配：
#   sensor/gps    = 代码发 GpsData，配置写 GpsFrame
#   sensor/camera = 代码发 LidarFrame，配置写 CameraFrame
# 两者都不影响当前总线（JSON/二进制由代码决定），但会误导订阅方按错误类型
# 生成反序列化代码，且 `flowctl inspect` 展示的类型是假的。
#
# 例外按 **(topic, type) 对** 登记，而不是按类型名：`raw` / `text` 是通用标签，
# 若按类型名白名单，任何 topic 写 `raw` 都能绕过 IDL 校验。以下 topic 承载
# cJSON 文本，`type` 只是描述性标签。
JSON_PAYLOAD_PAIRS = frozenset({
    ("vehicle/state", "VehicleState"),
    ("road/geometry", "RoadGeometry"),
    ("perception/tracked_objects", "TrackedObjectList"),
    ("localization/lane_match", "raw"),
    ("perception/traversability", "text"),
    ("pem/degrade_event", "text"),
    ("perf_diag", "text"),
})


def idl_struct_names() -> set[str]:
    """msg/adas_msgs.msg（含 import 的域文件）里的 struct 名。"""
    src = ROOT / "msg" / "adas_msgs.msg"
    if not src.is_file():
        return set()
    sys.path.insert(0, str(ROOT / "tools"))
    from msg_codegen import IDLParser
    parser = IDLParser.from_file(str(src))
    return set(parser.structs.keys())

# System topics always published by the runtime/launcher, not by any
# NodePlugin's s_outputs. These need to be considered "published" without
# showing up in any process's s_outputs[] or JSON publish list.
SYSTEM_PUBLISHED_TOPICS = frozenset({
    "flowengine/node_info",  # 每个节点 init() 末尾由 launcher 广播
    # control_node / planning_node 用 transport_publish() 条件发布（不在 s_outputs[]），
    # 但常见 monitor/safety_control subscribe — 不应被 gate 误报
    "control/cte",
    "control/ldw",
    "control/debug",
    "planning/debug",
    # ⑪ R4/R5 四出口周期发布降级计数 debug JSON（停发期照发）
    # （不在 s_outputs 里，与 planning/debug 同先例）
    "perception/debug",
    # flowctl CLI 注入（model_ota/cmd 来自 `flowctl ota` 等命令，不在任何节点的
    # s_outputs[]，但 model_ota_node 必须 subscribe 它才能接收指令）
    "model_ota/cmd",
})

NAME_TO_SRC = {
    "flowsim": "modules/adas_nodes/flowsim_node.cpp",
    "sensor_model": "modules/adas_nodes/sensor_model_node.c",
    "perception": "modules/adas_nodes/perception_node.cpp",
    "object_tracker": "modules/adas_nodes/object_tracker_node.c",
    "fusion": "modules/adas_nodes/fusion_node.cpp",
    "behavior_planner": "modules/adas_nodes/behavior_planner_node.cpp",
    "navigation": "modules/adas_nodes/navigation_node.c",
    "planning": "modules/adas_nodes/planning_node.cpp",
    "control": "modules/adas_nodes/control_node.cpp",
    "safety_control": "modules/adas_nodes/safety_control_node.cpp",
    "inference": "modules/adas_nodes/inference_node.cpp",
    "data_recorder": "modules/adas_nodes/data_recorder_node.c",
    "learner": "modules/adas_nodes/learner_node.c",
    "model_ota": "modules/adas_nodes/model_ota_node.c",
    "monitor": "modules/adas_nodes/monitor_node.c",
    "prediction": "modules/adas_nodes/prediction_node.c",
    "lane_detection": "modules/adas_nodes/lane_detection_node.c",
    "odd_monitor": "modules/adas_nodes/odd_monitor_node.c",
    "tor_manager": "modules/adas_nodes/tor_manager_node.c",
    "traffic_light_recognition": "modules/adas_nodes/traffic_light_recognition_node.c",
    "slam": "modules/adas_nodes/slam_node.cpp",
    "gps_driver": "modules/adas_nodes/gps_driver_node.c",
    "imu_driver": "modules/adas_nodes/imu_driver_node.c",
    "lidar_driver": "modules/adas_nodes/lidar_driver_node.c",
    "stereo_camera": "modules/adas_nodes/stereo_camera_node.c",
    "stereo_vision": "modules/adas_nodes/stereo_vision_node.c",
    "traversability": "modules/adas_nodes/traversability_node.c",
    "actuator": "modules/adas_nodes/actuator_node.c",
    "actuator_pwm": "modules/adas_nodes/actuator_pwm_node.c",
    "waypoint_follower": "modules/adas_nodes/waypoint_follower_node.c",
    "manual_drive": "modules/adas_nodes/manual_drive_node.c",
    "scene_assembler": "modules/adas_nodes/scene_assembler_node.c",
    "pem_collector": "modules/adas_nodes/pem_collector_node.cpp",
    "perception_fusion": "modules/adas_nodes/perception_fusion_node.cpp",
    "flowrec": "modules/adas_nodes/flowrec_node.c",
    "flowmond": "modules/adas_nodes/flowmond_node.cpp",
    "bev_detection": "modules/adas_nodes/bev_detection_node.cpp",
}

# 进程身份以 library_path 为准，不以实例 name 为准（⑭ R6）：实例名
# 可任意改（name=my_manual + library=manual_drive_node.so），若按 name
# 查源码，改名即可让 gate 看不见代码实发的单写者 topic，单写者门
# 形同虚设。library 文件名归一化：去目录/扩展名/lib 前缀，再按
# NAME_TO_SRC 精确匹配或去 _node 后缀匹配（manual_drive_node.so →
# manual_drive，libsafety_control_node.so / safety_control_node.dll →
# safety_control，libsensor_model.so → sensor_model）。
# library_path 在场但归一化后不认识 → 身份未知（None），不回退到
# name 猜测（name 正是可伪造的那一面）；无 library_path 的旧配置
# 才回退 name。未知身份在 check_config 里显式报错，不静默跳过。
def library_identity(proc: dict) -> str | None:
    """从 proc 的 library_path 推导节点身份（⑭ R5/R7）。

    身份必须绑文件形态而不只是文件名（R7 架构席亲跑：manual 的
    .so 复制改名为 /tmp/libsafety_control_node.so + control 共存，
    只看 basename 时 gate 无报错，manual 可冒充 safety 写出口）。
    要求路径形态为 [.../]<build 目录>/lib/<文件名>：
      - build 目录：build / build-<后缀> / build_<后缀>
        （存量 build、build-win；worktree 构建 build-control 等）
      - 父目录恰为 lib
      - 文件名精确重构：.so/.dylib 为 lib<stem>.<ext>，
        .dll 为 <stem>.dll（Windows 存量无 lib 前缀）
      - stem 为 <ident>_node，或存量例外 sensor_model
    不满足任一条返回 None（调用方报错，不回退实例名）。
    残余：把冒充文件复制进 build/lib 并改成 safety 名仍过 gate
    ——内容/符号核对不在 gate 能力内（CI checkout 里文件可能
    不存在），属部署面；运行层冲突锁存是纵深防线。
    """
    library_path = str(proc.get("library_path") or "")
    if not library_path:
        return None
    parts = [p for p in library_path.replace("\\", "/").split("/") if p]
    if len(parts) < 3:
        return None
    filename, parent, grandparent = parts[-1], parts[-2], parts[-3]
    if parent != "lib":
        return None
    if not re.fullmatch(r"build(?:[-_][A-Za-z0-9_.-]+)?", grandparent):
        return None
    stem = None
    for ext in (".so", ".dylib"):
        if filename.endswith(ext):
            base = filename[: -len(ext)]
            if not base.startswith("lib") or len(base) <= 3:
                return None
            stem = base[3:]
            break
    if stem is None and filename.endswith(".dll"):
        stem = filename[: -len(".dll")]
        if stem.startswith("lib"):
            return None  # Windows 存量形态无 lib 前缀，多了即伪造形态
    if not stem:
        return None
    if stem in NAME_TO_SRC:
        return stem
    if stem.endswith("_node") and stem[: -len("_node")] in NAME_TO_SRC:
        return stem[: -len("_node")]
    # 存量例外：libsensor_model.so / sensor_model.dll（无 _node 后缀）
    if stem == "sensor_model" and "sensor_model" in NAME_TO_SRC:
        return "sensor_model"
    return None


def process_identity(proc: dict) -> str | None:
    if proc.get("library_path"):
        return library_identity(proc)
    name = proc.get("name")
    return name if name in NAME_TO_SRC else None


def process_label(proc: dict) -> str:
    name = str(proc.get("name") or "<unnamed>")
    ident = process_identity(proc)
    if ident is None:
        return f"{name}[unknown-library]"
    return name if ident == name else f"{name}[{ident}]"


ARR_RE = re.compile(
    r"(?:static\s+)?(?:const\s+)?char\s*\*\s*s_(inputs|outputs)\[\]\s*=\s*\{([^;]*?)\};",
    re.S,
)


def load_macros() -> dict[str, str]:
    macros: dict[str, str] = {}
    for hdr in (ROOT / "include").glob("*.h"):
        t = strip_comments(hdr.read_text(errors="ignore"))
        for m in re.finditer(r'#define\s+(TOPIC_\w+)\s+"([^"]+)"', t):
            macros[m.group(1)] = m.group(2)
        for m in re.finditer(r'#define\s+(\w+)\s+"([a-z0-9_][^"]*/[^"]+)"', t):
            macros.setdefault(m.group(1), m.group(2))
    return macros


def parse_code_topics(src: Path, macros: dict[str, str]) -> dict[str, list[str]]:
    raw = src.read_text(errors="ignore")
    loc = {
        m.group(1): m.group(2)
        for m in re.finditer(r'#define\s+(\w+)\s+"([^"]+)"', strip_comments(raw))
    }
    t = strip_comments(raw)
    out: dict[str, list[str]] = {"inputs": [], "outputs": []}
    for kind, body in ARR_RE.findall(t):
        items: list[str] = []
        for part in body.split(","):
            tok = part.strip()
            if not tok or tok in ("NULL", "nullptr"):
                continue
            if tok.startswith('"') and tok.endswith('"'):
                items.append(tok[1:-1])
            else:
                resolved = loc.get(tok) or macros.get(tok)
                if not resolved:
                    raise ValueError(f"{src}: unresolved token {tok} in s_{kind}")
                items.append(resolved)
        out[kind] = items
    return out


def json_topics(proc: dict) -> tuple[set[str], set[str]]:
    subs = set(proc.get("subscribe") or [])
    pubs: set[str] = set()
    for x in proc.get("publish") or []:
        pubs.add(x["topic"] if isinstance(x, dict) else x)
    return subs, pubs


def infer_profile(path: Path, cfg: dict) -> str:
    if cfg.get("profile"):
        return str(cfg["profile"])
    if path.name in ("pipeline.json", "pipeline_windows.json"):
        return "default"
    return "experimental"


def check_config(path: Path, macros: dict[str, str],
                 idl_types: set[str]) -> list[str]:
    cfg = json.loads(path.read_text())
    profile = infer_profile(path, cfg)
    errors: list[str] = []
    for proc in cfg.get("processes") or []:
        name = process_label(proc)
        ident = process_identity(proc)
        if ident is None:
            errors.append(
                f"{path.name}:{name}: cannot resolve node identity from "
                f"library_path {proc.get('library_path')!r} — gate refuses "
                f"to guess from instance name"
            )
            continue
        rel = NAME_TO_SRC[ident]
        src = ROOT / rel
        if not src.exists():
            errors.append(f"{path.name}: node '{name}' source missing: {rel}")
            continue
        try:
            code = parse_code_topics(src, macros)
        except ValueError as exc:
            errors.append(str(exc))
            continue
        code_in, code_out = set(code["inputs"]), set(code["outputs"])
        json_in, json_out = json_topics(proc)

        phantom_in = json_in - code_in
        phantom_out = json_out - code_out
        if phantom_in:
            errors.append(
                f"{path.name}:{name}: JSON subscribe not in s_inputs: {sorted(phantom_in)}"
            )
        if phantom_out:
            errors.append(
                f"{path.name}:{name}: JSON publish not in s_outputs: {sorted(phantom_out)}"
            )

        # ── 发布类型必须是真实 IDL 类型（或已登记的 JSON 载荷标签）──
        for pub in proc.get("publish") or []:
            if not isinstance(pub, dict):
                continue
            decl_type = pub.get("type")
            topic = pub.get("topic")
            if not decl_type or (topic, decl_type) in JSON_PAYLOAD_PAIRS:
                continue
            if decl_type not in idl_types:
                errors.append(
                    f"{path.name}:{name}: publish '{pub.get('topic')}' declares "
                    f"type '{decl_type}' which is not a struct in msg/adas_msgs.msg "
                    f"— 声明了不存在的 IDL 类型（订阅方会按错误类型反序列化）"
                )

        if profile == "default":
            missing_in = (code_in - json_in) - set(cfg.get("allow_hung_subs") or [])
            missing_out = code_out - json_out
            if missing_in:
                errors.append(
                    f"{path.name}:{name}: JSON missing s_inputs: {sorted(missing_in)}"
                )
            if missing_out:
                errors.append(
                    f"{path.name}:{name}: JSON missing s_outputs: {sorted(missing_out)}"
                )
    return errors


# 单写者 topic（⑭ R5/R6）：control/cmd 是执行器出口，control/raw_cmd
# 是 safety 的规则输入——同一 pipeline 内两个进程发布任一者，都是两路
# 指令交替覆盖（manual 直发 cmd 与 safety 共存、manual 与 control 同抢
# raw_cmd 两种形态）。发布面按 JSON publish ∪ 代码 s_outputs 并集计
# （JSON 漏写不掩盖代码实发），身份按 library_path 解析（改实例名
# 绕不过），且按进程条目计数：两个同名/同库进程条目就是两个写者，
# 不因名字相同合并成一个。运行层 manual 另订阅 control/raw_cmd/text
# 观测 control 在写 raw 时锁存停发，覆盖绕过配置门的动态共存。
EXCLUSIVE_WRITER_TOPICS = {
    "control/cmd",
    "control/raw_cmd",
    # 文本镜像同为单写者（⑭ R7）：cmd/text 是 manual 下游存活
    # 证据、raw_cmd/text 是 manual 冲突检测唯一证据，非单写者
    # 时可伪造 safety 存活 / 触发 manual 锁存停发。
    "control/cmd/text",
    "control/raw_cmd/text",
}


def check_exclusive_writers(path: Path, macros: dict[str, str]) -> list[str]:
    cfg = json.loads(path.read_text())
    writers: dict[str, list[str]] = {}
    errors: list[str] = []
    for idx, proc in enumerate(cfg.get("processes") or []):
        label = f"{process_label(proc)}#{idx}"
        code_out: set[str] = set()
        ident = process_identity(proc)
        if ident is not None:
            src = ROOT / NAME_TO_SRC[ident]
            if not src.exists():
                errors.append(
                    f"{path.name}:{label}: source missing: {NAME_TO_SRC[ident]}"
                )
            else:
                try:
                    code_out = set(parse_code_topics(src, macros)["outputs"])
                except ValueError as exc:
                    # 解析失败不得当作"不发布"放行（fail-open 绕过单写者门）
                    errors.append(f"{path.name}:{label}: {exc}")
        _, json_out = json_topics(proc)
        for t in (json_out | code_out) & EXCLUSIVE_WRITER_TOPICS:
            writers.setdefault(t, []).append(label)
    errors.extend(
        f"{path.name}: topic '{t}' has multiple writers {sorted(ws)} "
        f"— 出口/规则输入必须单写者（safety 仲裁出口、control/manual "
        f"raw 输入二选一）"
        for t, ws in sorted(writers.items()) if len(ws) > 1
    )
    return errors


def check_publisher_existence(path: Path, macros: dict[str, str]) -> list[str]:
    """For each subscribed topic, verify some process publishes it.

    Catches:
      - typo subscriptions (e.g. monitor subscribes `traffic/traffic_lights`
        while flowsim publishes `road/traffic_lights` — same root bug as
        9bb3f01-era phantom topics, but JSON-vs-code check misses it
        because monitor's code s_inputs[] also carries the typo)
      - disconnected pipeline sections (e.g. hw profile slam subscribes
        `sensor/lidar` but no sensor_model process is present to publish)

    Allows per-config opt-out via `allow_hung_subs: [...]` for documented
    conditional subscriptions (e.g. perception_fusion in hw profile only
    fires when output_topic is overridden to the obstacle_lidar/stereo
    variants — see config/pipeline_car.json header comment).
    """
    cfg = json.loads(path.read_text())
    errors: list[str] = []
    allow = set(cfg.get("allow_hung_subs") or [])

    published: set[str] = set(SYSTEM_PUBLISHED_TOPICS)
    subs: list[tuple[str, str]] = []

    for proc in cfg.get("processes") or []:
        name = process_label(proc)
        ident = process_identity(proc)
        code_in: set[str] = set()
        code_out: set[str] = set()
        if ident is not None:
            src = ROOT / NAME_TO_SRC[ident]
            if src.exists():
                try:
                    code = parse_code_topics(src, macros)
                except ValueError as exc:
                    errors.append(f"{path.name}:{name}: {exc}")
                    code = None
                if code:
                    code_in = set(code["inputs"])
                    code_out = set(code["outputs"])
        json_in, json_out = json_topics(proc)
        # JSON subscribe + code s_inputs (declarative + actual) → must have publisher
        for t in json_in | code_in:
            subs.append((name, t))
        for t in json_out | code_out:
            published.add(t)

    for proc_name, topic in subs:
        if topic in published or topic in allow:
            continue
        errors.append(
            f"{path.name}:{proc_name}: subscribe '{topic}' has no publisher in this config"
        )
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--config", action="append", default=[])
    args = ap.parse_args()
    configs = (
        [Path(p) for p in args.config]
        if args.config
        else sorted((ROOT / "config").glob("pipeline*.json"))
    )
    macros = load_macros()
    # 只读一次 / 只正则一次；空索引必须当失败，否则类型检查会静默变 no-op。
    idl_types = idl_struct_names()
    if not idl_types:
        print("::error::无法从 msg/adas_msgs.msg 解析出任何 struct —— "
              "publish type 契约检查失效（检查 msg 文件是否存在/语法是否变化）")
        return 1
    errors: list[str] = []
    for path in configs:
        resolved = path if path.is_absolute() else ROOT / path
        if not resolved.is_file():
            errors.append(f"missing config: {path}")
            continue
        errors.extend(check_config(resolved, macros, idl_types))
        errors.extend(check_publisher_existence(resolved, macros))
        errors.extend(check_exclusive_writers(resolved, macros))

    if errors:
        for e in errors:
            print(f"::error::{e}")
        print(f"topic-contract-gate FAILED ({len(errors)} issue(s)).")
        return 1
    print(f"✓ topic contract OK ({len(configs)} config(s))")
    return 0


if __name__ == "__main__":
    sys.exit(main())
