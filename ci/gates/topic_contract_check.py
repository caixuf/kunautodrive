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
        name = proc.get("name")
        if not name:
            continue
        rel = NAME_TO_SRC.get(name)
        if not rel:
            continue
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


# 单写者 topic（⑭ R5）：control/cmd 是执行器出口，同一 pipeline 内
# 两个进程发布 = 两路指令交替覆盖、safety 出口仲裁形同虚设
# （manual_drive 第二写者与 safety_control 共存形态）。发布面按
# JSON publish ∪ 代码 s_outputs 并集计（JSON 漏写不掩盖代码实发），
# 同一进程重复声明不算两个写者。运行层 manual 另有
# control/cmd/text 观测锁存停发，覆盖绕过配置门的动态共存。
EXCLUSIVE_WRITER_TOPICS = {"control/cmd"}


def check_exclusive_writers(path: Path, macros: dict[str, str]) -> list[str]:
    cfg = json.loads(path.read_text())
    writers: dict[str, set[str]] = {}
    for proc in cfg.get("processes") or []:
        name = proc.get("name")
        if not name:
            continue
        code_out: set[str] = set()
        rel = NAME_TO_SRC.get(name)
        if rel:
            src = ROOT / rel
            if src.exists():
                try:
                    code_out = set(parse_code_topics(src, macros)["outputs"])
                except ValueError:
                    code_out = set()
        _, json_out = json_topics(proc)
        for t in (json_out | code_out) & EXCLUSIVE_WRITER_TOPICS:
            writers.setdefault(t, set()).add(name)
    return [
        f"{path.name}: topic '{t}' has multiple writers {sorted(ws)} "
        f"— control/cmd 出口必须单写者（safety 仲裁或 manual 二选一）"
        for t, ws in sorted(writers.items()) if len(ws) > 1
    ]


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
        name = proc.get("name")
        if not name:
            continue
        rel = NAME_TO_SRC.get(name)
        code_in: set[str] = set()
        code_out: set[str] = set()
        if rel:
            src = ROOT / rel
            if src.exists():
                try:
                    code = parse_code_topics(src, macros)
                except ValueError:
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
