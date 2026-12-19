"""Shared feature contracts for FlowEngine E2E training tools (v3)."""

from __future__ import annotations

import math
import random

DATASET_SCHEMA_V1 = "flowengine.e2e_dataset.v1"
DATASET_SCHEMA_V2 = "flowengine.e2e_dataset.v2"
DATASET_SCHEMA_V3 = "flowengine.e2e_dataset.v3"
SAMPLE_SCHEMA_V2 = "flowengine.e2e_sample.v2"
SAMPLE_SCHEMA_V3 = "flowengine.e2e_sample.v3"

# ── scene_context 契约（R10 定案）────────────────────────────
# data_recorder_node 写入 scene_context.schema_version=1 与
# defaulted_fields 位掩码：置位字段是"源陈旧/缺失时填的默认值"，
# 语义 = 未知，不是观测值。训练侧不得把默认值当真实场景学：
# build_v3_features 把置位字段归一到未知哨兵（与缺键默认同值），
# 数据集构建（make_torch_dataset）统计并可按位过滤。
# 缺 defaulted_fields 的旧样本 = 未知（无法证明观测/默认），
# 不冒充全观测：defaulted_mask_of 返回 None，计数单列；特征层
# 对 None 同样按全未知归一哨兵（不直用烘焙 features_v3）。
# schema_version 必须恰为 1：未来版本同位异义、缺版本带掩码、
# inf/nan/未知位掩码一律 None（未知），不抛异常崩数据集构建。
# 损坏样本不捏造（R12/R13）：烘焙 features 存在但不可解析/非有限，
# 或原始字段（ego/obstacles/control）全缺席、在场但为垃圾
# （数值键非有限数、障碍物条目非对象或无 x/y、容器无已知键、
# ego 只有不进特征的 x）时 features_from_sample 显式抛
# ValueError，由调用方计数跳过，不用全默认值冒充观测。
# partial 掩码下未置位字段取值序：scene_context 在场值 > 烘焙
# features_v3 场景维 > 未知哨兵，不丢弃已烘焙的观测值。
# 超大整数（JSON 合法数值形态，如 10**400）是损坏行：有限性
# 判定单源 _finite_number 对 int 先试 float 转换、OverflowError
# 返回 False，损坏只抛 ValueError/返回未知，不整表崩（R14）。
SCENE_CONTEXT_SCHEMA_V1 = 1
DF_TL = 1            # tl_state/tl_distance
DF_LANE_WIDTH = 2
DF_LANE_COUNT = 4
DF_SPEED_LIMIT = 8
DF_CURVATURE = 16
DF_ALL = DF_TL | DF_LANE_WIDTH | DF_LANE_COUNT | DF_SPEED_LIMIT | DF_CURVATURE

# 未知哨兵：与 recorder 默认值、缺键默认三方同值，改一处须同步
_SCENE_UNKNOWN = {
    "tl_state": -1.0, "tl_distance": -1.0, "curvature": 0.0,
    "speed_limit": 30.0, "lane_count": 2.0, "lane_width": 3.5,
    "ego_lane_offset": 0.0,
}
_DF_FIELDS = {
    DF_TL: ("tl_state", "tl_distance"),
    DF_LANE_WIDTH: ("lane_width",),
    DF_LANE_COUNT: ("lane_count",),
    DF_SPEED_LIMIT: ("speed_limit",),
    DF_CURVATURE: ("curvature",),
}


def defaulted_mask_of(sample: object) -> int | None:
    """样本 scene_context 的 defaulted_fields；旧样本/畸形返回
    None（未知），不返回 0 冒充全观测。"""
    if not isinstance(sample, dict):
        return None
    ctx = sample.get("scene_context")
    if not isinstance(ctx, dict) or "defaulted_fields" not in ctx:
        return None
    ver = ctx.get("schema_version")
    if not _finite_number(ver) \
            or ver != SCENE_CONTEXT_SCHEMA_V1:
        return None
    v = ctx["defaulted_fields"]
    if not _finite_number(v) or v != int(v) or v < 0 \
            or int(v) & ~DF_ALL:
        return None
    return int(v)

# ── 特征名定义 ────────────────────────────────────────────────

FEATURE_NAMES_V1 = ["ego_v", "ego_y", "ego_heading", "ego_yaw_rate"]

FEATURE_NAMES_V2 = [
    "ego_v", "ego_y", "ego_heading", "ego_yaw_rate",
    "front0_x", "front0_y", "front0_vx", "front0_type", "front0_confidence",
    "front1_x", "front1_y", "front1_vx", "front1_type", "front1_confidence",
    "control_brake", "control_emergency_stop",
]

FEATURE_NAMES_V3 = [
    # ── v2 基础（16 维，索引 0-15）──
    "ego_v", "ego_y", "ego_heading", "ego_yaw_rate",
    "front0_x", "front0_y", "front0_vx", "front0_type", "front0_confidence",
    "front1_x", "front1_y", "front1_vx", "front1_type", "front1_confidence",
    "control_brake", "control_emergency_stop",

    # ── 场景上下文（7 维，索引 16-22）──
    # C-3 修复：原 59 维设计含未实现的感知统计（6 维 lidar，车端未采集，恒为 0）
    # 与障碍物全貌统计（30 维，与 v2 front0/front1 冗余），这 36 维稀释有效特征。
    # 截断为实际可得的 23 维 = v2 16 + 场景上下文 7。
    "tl_state",                 # 0=green, 1=yellow, 2=red, -1=无灯
    "tl_distance",              # 距最近红灯距离 (m)
    "road_curvature",           # 当前道路曲率 (1/R, m⁻¹)
    "road_speed_limit",         # 限速 (m/s)
    "lane_count",               # 车道数
    "lane_width",               # 车道宽度 (m)
    "ego_lane_offset",          # 距车道中心偏移 (m)
]

LABEL_NAMES = ["target_speed"]

# ── 维度常量 ──────────────────────────────────────────────────

V2_DIM = len(FEATURE_NAMES_V2)   # 16
V3_DIM = len(FEATURE_NAMES_V3)   # 23


def sample_feature_names(sample: dict) -> list[str]:
    if sample.get("schema_version") == SAMPLE_SCHEMA_V3 or "features_v3" in sample:
        return FEATURE_NAMES_V3
    if sample.get("schema_version") == SAMPLE_SCHEMA_V2 or "features_v2" in sample:
        return FEATURE_NAMES_V2
    return FEATURE_NAMES_V1


# ── 辅助函数 ──────────────────────────────────────────────────

def _finite_number(value: object) -> bool:
    """有限数判定单源：bool 不算数；超大 int（10**400，JSON
    合法数值形态）float 转换 OverflowError 返回 False，不抛
    异常崩数据集构建（R14）。"""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        return math.isfinite(float(value))
    except OverflowError:
        return False


def _float(value: object) -> float:
    try:
        return float(value or 0.0)
    except (TypeError, ValueError, OverflowError):
        return 0.0


def _get(values: list, index: int) -> float:
    return values[index] if index < len(values) else 0.0


def _percentile(vals: list[float], pct: float) -> float:
    if not vals:
        return 0.0
    sorted_vals = sorted(vals)
    k = (len(sorted_vals) - 1) * pct / 100.0
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return sorted_vals[int(k)]
    return sorted_vals[f] * (c - k) + sorted_vals[c] * (k - f)


# ── 标准化障碍物列表 ──────────────────────────────────────────

def normalize_obstacles(obstacles: object, limit: int = 2) -> list[dict]:
    if not isinstance(obstacles, list):
        return []
    normalized = [obs for obs in obstacles if isinstance(obs, dict)]
    def _sort_key(obs: dict) -> tuple[float, float]:
        x, y = obs.get("x"), obs.get("y")
        kx = float(x) if _finite_number(x) and x else 1e9
        ky = abs(float(y)) if _finite_number(y) else 0.0
        return (kx, ky)
    normalized.sort(key=_sort_key)
    return normalized[:limit]


def get_full_obstacles(obstacles: object) -> list[dict]:
    if not isinstance(obstacles, list):
        return []
    return [obs for obs in obstacles if isinstance(obs, dict)]


# ── v3 特征构建 ──────────────────────────────────────────────

V3_DIM_TOTAL = V3_DIM  # 23


def build_v2_features(ego: object, obstacles: object, control: object, fallback_features: object = None) -> list[float]:
    """v2 特征构建（16 维），保持向后兼容。"""
    ego_obj = ego if isinstance(ego, dict) else {}
    control_obj = control if isinstance(control, dict) else {}
    fallback = fallback_features if isinstance(fallback_features, list) else []

    ego_v = _float(ego_obj.get("v", ego_obj.get("speed", _get(fallback, 0))))
    ego_y = _float(ego_obj.get("y", _get(fallback, 1)))
    ego_heading = _float(ego_obj.get("heading", _get(fallback, 2)))
    ego_yaw_rate = _float(ego_obj.get("yaw_rate", _get(fallback, 3)))

    rows = [ego_v, ego_y, ego_heading, ego_yaw_rate]
    for obstacle in normalize_obstacles(obstacles, limit=2):
        rows.extend([
            _float(obstacle.get("x")),
            _float(obstacle.get("y")),
            _float(obstacle.get("vx")),
            float(_obstacle_type_code(obstacle))
            if isinstance(obstacle.get("type"), str)
            else _float(obstacle.get("type")),
            _float(obstacle.get("confidence")),
        ])
    # 未满的 slot 用"远处无车"占位（type=1, conf=1 与训练分布一致）。
    # 障碍物 x/y 是车体系（msg/perception.msg），占位必须同为车体系：
    # front0=500m, front1=520m。不要在占位里加世界系 ego_x，否则真实障碍
    # 与占位落在不同坐标系，模型无法区分"无车"与"世界坐标原点附近的障碍"。
    real = (len(rows) - 4) // 5   # 已填入的真实障碍物数（normalize limit=2 兜底）
    for i in range(real, 2):
        rows.extend([500.0 if i == 0 else 520.0, 0.0, 0.0, 1.0, 1.0])

    rows.append(_float(control_obj.get("brake")))
    rows.append(1.0 if bool(control_obj.get("emergency_stop", False)) else 0.0)
    return rows


def _obstacle_type_code(obs: dict) -> int:
    """障碍物类型编码: 0=unknown, 1=car, 2=truck, 3=pedestrian"""
    t = str(obs.get("type", "")).lower()
    if t in ("car", "vehicle", "1"):
        return 1
    if t in ("truck", "2"):
        return 2
    if t in ("pedestrian", "3", "ped"):
        return 3
    return 0


def _is_in_lane(obs: dict, lane_center_y: float, lane_width: float, margin: float = 1.5) -> bool:
    """判断障碍物是否在给定车道内"""
    oy = _float(obs.get("y"))
    return abs(oy - lane_center_y) < lane_width * 0.5 + margin


def build_v3_features(
    ego: object,
    obstacles: object,
    control: object,
    lidar_stats: object | None = None,
    scene_context: object | None = None,
    fallback_features: object | None = None,
) -> list[float]:
    """
    v3 特征构建（23 维）= v2 基础 16 维 + 场景上下文 7 维。

    C-3 修复：原 59 维设计含未实现的感知统计（6 维 lidar_stats，车端未采集，恒为 0）
    与障碍物全貌统计（30 维，与 v2 front0/front1 冗余），这 36 维稀释有效特征。
    截断为实际可得的 23 维 = v2 16 + 场景上下文 7。

    参数：
        ego: {v, y, heading, yaw_rate, x, lane_offset, lane_center_y}
        obstacles: [{x, y, vx, vy, type, confidence, length, width}]
        control: {throttle, brake, steering, emergency_stop}
        lidar_stats: 保留参数兼容旧调用方，v3 不再使用（车端未采集）
        scene_context: {tl_state, tl_distance, curvature, speed_limit,
                        lane_count, lane_width, ego_lane_offset}
    """
    ego_obj = ego if isinstance(ego, dict) else {}
    control_obj = control if isinstance(control, dict) else {}
    ctx = scene_context if isinstance(scene_context, dict) else {}

    # ── v2 基础（16 维，索引 0-15） ──
    features = build_v2_features(ego, obstacles, control, fallback_features)

    # ── 场景上下文（7 维，索引 16-22）──
    # defaulted_fields 置位 = 未知：归一到哨兵，不信任样本里
    # 烘焙的默认值数值（recorder 默认若漂移也不污染训练）
    # ctx 自称带契约（schema_version/defaulted_fields 任一在场）
    # 却验不过 = 未知，全字段哨兵；两者皆无 = 调用方现场构造的
    # 已知上下文（synth/live state），按观测值用。
    if "schema_version" in ctx or "defaulted_fields" in ctx:
        mask = defaulted_mask_of({"scene_context": ctx})
        if mask is None:
            mask = DF_ALL
    else:
        mask = 0
    vals = {k: _float(ctx.get(k, d)) for k, d in _SCENE_UNKNOWN.items()}
    for bit, fields in _DF_FIELDS.items():
        if mask & bit:
            for f in fields:
                vals[f] = _SCENE_UNKNOWN[f]
    features.append(vals["tl_state"])
    features.append(vals["tl_distance"])
    features.append(vals["curvature"])
    features.append(vals["speed_limit"])
    features.append(vals["lane_count"])
    features.append(vals["lane_width"])
    features.append(vals["ego_lane_offset"])

    return features


# ── 数据增强 ──────────────────────────────────────────────────

def augment_features(features: list[float], feature_names: list[str],
                     noise_scale: float = 0.05,
                     drop_prob: float = 0.15,
                     tl_flip_prob: float = 0.05) -> list[float]:
    """
    对特征向量注入传感器噪声增强（返回新副本）。

    - 障碍物位置: 高斯噪声
    - 障碍物速度: 高斯噪声
    - 随机丢弃障碍物特征: drop_prob
    - 红绿灯状态翻转: tl_flip_prob
    """
    if feature_names not in (FEATURE_NAMES_V2, FEATURE_NAMES_V3):
        return list(features)

    aug = list(features)
    n = len(feature_names)

    # 对障碍物位置/速度加噪声（v2: 4-13, v3: 4-13）
    for idx in range(4, min(14, n)):
        aug[idx] += random.gauss(0, abs(aug[idx]) * noise_scale + 0.01)

    # 随机丢弃障碍物（设为 0）
    for offset in [4, 9]:  # front0 and front1 start indices
        if random.random() < drop_prob:
            for di in range(5):
                if offset + di < n:
                    aug[offset + di] = 0.0

    # 红绿灯翻转
    if feature_names is FEATURE_NAMES_V3:
        tl_idx = feature_names.index("tl_state")
        if 0 <= tl_idx < n and random.random() < tl_flip_prob:
            s = aug[tl_idx]
            if s == 0.0:
                aug[tl_idx] = 2.0  # green → red
            elif s == 2.0:
                aug[tl_idx] = 0.0  # red → green
            elif s == 1.0:
                aug[tl_idx] = random.choice([0.0, 2.0])  # yellow → random

    return aug


# ── 从状态构建特征 ────────────────────────────────────────────

def features_from_state(state: dict, feature_names: list[str]) -> tuple[list[float], dict]:
    scene = state.get("scene", {}) if isinstance(state.get("scene"), dict) else {}
    scene_ego = scene.get("ego", {}) if isinstance(scene.get("ego"), dict) else {}
    metrics_vehicle = state.get("metrics", {}).get("vehicle", {}) if isinstance(state.get("metrics"), dict) else {}

    ego_v = _float(scene_ego.get("speed", metrics_vehicle.get("speed", 0.0)))
    ego_y = _float(scene_ego.get("y", metrics_vehicle.get("y", 0.0)))
    ego_heading = _float(scene_ego.get("heading", scene_ego.get("hdg", 0.0)))
    ego_yaw_rate = _float(scene_ego.get("yaw_rate", 0.0))
    ego_x = _float(scene_ego.get("x", metrics_vehicle.get("x", 0.0)))
    lane_center_y = _float(scene.get("lane", {}).get("center", 0.0)) if isinstance(scene.get("lane"), dict) else 0.0
    lane_width = _float(scene.get("lane", {}).get("width", 3.5)) if isinstance(scene.get("lane"), dict) else 3.5
    ego_lane_offset = ego_y - lane_center_y

    ego = {"x": ego_x, "y": ego_y, "v": ego_v, "heading": ego_heading,
           "yaw_rate": ego_yaw_rate, "lane_offset": ego_lane_offset, "lane_center_y": lane_center_y}

    fallback = [ego_v, ego_y, ego_heading, ego_yaw_rate]
    if feature_names == FEATURE_NAMES_V1:
        return fallback, ego
    if feature_names == FEATURE_NAMES_V2:
        control = state.get("control", {}) if isinstance(state.get("control"), dict) else {}
        return build_v2_features(ego, scene.get("obstacles", []), control, fallback), ego
    if feature_names == FEATURE_NAMES_V3:
        control = state.get("control", {}) if isinstance(state.get("control"), dict) else {}
        lidar_stats = state.get("lidar_stats", {}) if isinstance(state.get("lidar_stats"), dict) else {}
        road_data = state.get("road_network", {}) if isinstance(state.get("road_network"), dict) else {}
        scene_context = {
            "tl_state": _float(scene.get("tl_state", -1)),
            "tl_distance": _float(scene.get("tl_distance", -1)),
            "curvature": _float(scene.get("curvature", scene.get("road", {}).get("curve_offset_m", 0))),
            "speed_limit": _float(scene.get("speed_limit", 30)),
            "lane_count": _float(scene.get("lane", {}).get("count", 2)),
            "lane_width": _float(scene.get("lane", {}).get("width", 3.5)),
            "ego_lane_offset": ego_lane_offset,
        }
        return build_v3_features(ego, scene.get("obstacles", []), control,
                                 lidar_stats, scene_context, fallback), ego
    raise ValueError(f"unsupported feature schema: {feature_names!r}")


_SCENE_KEYS = ("tl_state", "tl_distance", "curvature",
               "speed_limit", "lane_count", "lane_width",
               "ego_lane_offset")


def _validated_baked(sample: dict, key: str, dim: int) -> list[float] | None:
    """烘焙特征向量：缺席返回 None；在场但形态/数值损坏显式
    抛错（不回退默认值捏造样本）。"""
    if key not in sample:
        return None
    feats = sample[key]
    if not isinstance(feats, list) or len(feats) != dim:
        raise ValueError(f"sample {key} malformed")
    vals = []
    for v in feats:
        if not _finite_number(v):
            raise ValueError(f"sample {key} not finite numbers")
        vals.append(float(v))
    return vals



# 原始观测字段表：已知数值键在场必须有限数；容器非空却一个
# 已知键都没有 = 垃圾形态，不静默忽略洗默认值（R13）。
_EGO_NUMERIC_KEYS = ("v", "speed", "y", "heading", "yaw_rate", "x",
                     "lane_offset", "lane_center_y")
# 真正进特征向量的 ego 字段（x 只定位不进特征，单独在场不算
# 观测证据，ego={"x": 5} 不得捏造全默认样本）
_EGO_FEATURE_KEYS = ("v", "speed", "y", "heading", "yaw_rate")
_OBSTACLE_NUMERIC_KEYS = ("id", "x", "y", "vx", "vy", "confidence",
                          "length", "width")
_CONTROL_NUMERIC_KEYS = ("throttle", "brake", "steering", "steer")
_CONTROL_FEATURE_KEYS = ("brake", "emergency_stop")


def _require_raw_fields(sample: dict) -> None:
    """无烘焙特征时原始观测字段须形态合法且有特征承载证据。

    全缺席（只有 label）、在场但为垃圾（ego.v="z"、
    obstacles=["junk"]、control={"x": "z"}、obstacles 条目无
    x/y、ego 只有不进特征的 x）一律抛错，由调用方计数跳过，
    不经 _float 洗成全默认值捏造样本（R12/R13）。空容器
    （ego={} 等）只在其它字段提供证据时容忍，占位语义与
    障碍物空槽一致。scene_context 已知键与 fallback
    features 在场同样须有限数，不洗成 0。
    """
    evidence = False

    if "ego" in sample:
        ego = sample["ego"]
        if not isinstance(ego, dict):
            raise ValueError("sample ego is not an object")
        if ego and not any(k in ego for k in _EGO_NUMERIC_KEYS):
            raise ValueError("sample ego has no known fields")
        for k in _EGO_NUMERIC_KEYS:
            if k in ego and not _finite_number(ego[k]):
                raise ValueError(f"sample ego.{k} not finite number")
        if any(k in ego for k in _EGO_FEATURE_KEYS):
            evidence = True

    if "obstacles" in sample:
        obstacles = sample["obstacles"]
        if not isinstance(obstacles, list):
            raise ValueError("sample obstacles is not a list")
        for obs in obstacles:
            if not isinstance(obs, dict):
                raise ValueError("sample obstacle is not an object")
            for k in _OBSTACLE_NUMERIC_KEYS:
                if k in obs and not _finite_number(obs[k]):
                    raise ValueError(
                        f"sample obstacle.{k} not finite number")
            if "type" in obs and not _finite_number(obs["type"]) \
                    and not (isinstance(obs["type"], str)
                             and obs["type"]):
                raise ValueError("sample obstacle.type malformed")
            if not (_finite_number(obs.get("x"))
                    and _finite_number(obs.get("y"))):
                raise ValueError(
                    "sample obstacle lacks finite x/y")
        if obstacles:
            evidence = True

    if "control" in sample:
        control = sample["control"]
        if not isinstance(control, dict):
            raise ValueError("sample control is not an object")
        known = _CONTROL_NUMERIC_KEYS + _CONTROL_FEATURE_KEYS
        if control and not any(k in control for k in known):
            raise ValueError("sample control has no known fields")
        for k in _CONTROL_NUMERIC_KEYS:
            if k in control and not _finite_number(control[k]):
                raise ValueError(
                    f"sample control.{k} not finite number")
        if "emergency_stop" in control:
            es = control["emergency_stop"]
            if not isinstance(es, bool) and es not in (0, 1):
                raise ValueError(
                    "sample control.emergency_stop malformed")
        if any(k in control for k in _CONTROL_FEATURE_KEYS):
            evidence = True

    ctx = sample.get("scene_context")
    if ctx is not None:
        if not isinstance(ctx, dict):
            raise ValueError("sample scene_context is not an object")
        for k in _SCENE_KEYS:
            if k in ctx and not _finite_number(ctx[k]):
                raise ValueError(
                    f"sample scene_context.{k} not finite number")

    if "features" in sample:
        # raw 路径 fallback：垃圾 fallback 不经 _float 洗成 0
        feats = sample["features"]
        if not isinstance(feats, list) or not all(
                _finite_number(v) for v in feats):
            raise ValueError("sample features fallback malformed")

    if not evidence:
        raise ValueError("sample has no baked features and no raw "
                         "ego/obstacles/control fields")


def features_from_sample(sample: dict, feature_names: list[str] | None = None) -> list[float]:
    names = feature_names or sample_feature_names(sample)
    if names == FEATURE_NAMES_V1:
        vals = _validated_baked(sample, "features",
                                len(FEATURE_NAMES_V1))
        if vals is None:
            raise ValueError("sample does not contain v1 features")
        return vals

    if names == FEATURE_NAMES_V2:
        vals = _validated_baked(sample, "features_v2",
                                len(FEATURE_NAMES_V2))
        if vals is not None:
            return vals
        _require_raw_fields(sample)
        return build_v2_features(
            ego=sample.get("ego", {}),
            obstacles=sample.get("obstacles", []),
            control=sample.get("control", {}),
            fallback_features=sample.get("features"),
        )

    if names == FEATURE_NAMES_V3:
        # 烘焙 features_v3 在场先全验（损坏显式抛错，不回退
        # 默认值捏造）；只有掩码确证为 0（全观测）才直用。
        # 置位/未知（None：旧样本、畸形掩码、版本不符）场景
        # 维按 mask 归一哨兵，未知不冒充全观测。
        baked = _validated_baked(sample, "features_v3",
                                 len(FEATURE_NAMES_V3))
        mask = defaulted_mask_of(sample)
        if baked is not None and mask == 0:
            return baked
        ctx = sample.get("scene_context", {})
        if baked is not None:
            # 基础 16 维与场景无关、烘焙值可信；场景 7 维未
            # 置位字段取值序 ctx 在场值 > 烘焙场景维 > 哨兵
            # （partial 掩码 + ctx 缺字段时不丢烘焙观测值），
            # 置位/未知一律哨兵。
            eff = mask if mask is not None else DF_ALL
            defaulted = {f for bit, fields in _DF_FIELDS.items()
                         if eff & bit for f in fields}
            scene = []
            for i, key in enumerate(_SCENE_KEYS):
                # 未知（mask None）全哨兵含 ego_lane_offset；
                # 已知掩码下它无对应位，按 ctx/烘焙观测值用
                if mask is None or key in defaulted:
                    scene.append(_SCENE_UNKNOWN[key])
                elif isinstance(ctx, dict) and key in ctx:
                    v = ctx[key]
                    if not _finite_number(v):
                        raise ValueError(
                            f"scene_context {key} not finite number")
                    scene.append(float(v))
                else:
                    scene.append(baked[16 + i])
            return baked[:16] + scene
        _require_raw_fields(sample)
        if mask is None:
            # 旧样本 ctx 无契约键时 build 层会按现场构造信任，
            # 样本层须显式标全未知再进 build。
            ctx = dict(ctx) if isinstance(ctx, dict) else {}
            ctx["schema_version"] = SCENE_CONTEXT_SCHEMA_V1
            ctx["defaulted_fields"] = DF_ALL
        return build_v3_features(
            ego=sample.get("ego", {}),
            obstacles=sample.get("obstacles", []),
            control=sample.get("control", {}),
            lidar_stats=sample.get("lidar_stats", {}),
            scene_context=ctx,
            fallback_features=sample.get("features"),
        )

    raise ValueError(f"unsupported feature schema: {names!r}")


# ══════════════════════════════════════════════════════════════
#  执行端语义唯一事实源（2026-08-05 收敛，禁止三处各自写阈值）
# ══════════════════════════════════════════════════════════════

# throttle/brake 互斥阈值：brake 超过此值才 brake 优先、throttle 归零。
# 历史：0.05 太敏感（模型输出 brk=0.09 噪声被当刹车 → 油门禁 → cruise
# 永不动）；0.2 只认真刹车。训练标签 / 执行端 / DAgger 采样必须同值。
BRAKE_PRIORITY_THRESHOLD = 0.2


def brake_throttle_exclusive(throttle: float, brake: float) -> tuple[float, float]:
    """执行端互斥归一（唯一实现）。

    训练标签（build_windows）、闭环执行（eval_closed_loop）、DAgger 采样
    三处都调它 —— 语义收敛，杜绝「训练 0.05 / 执行 0.2」不同步反复修。
    """
    if brake > BRAKE_PRIORITY_THRESHOLD:
        return 0.0, brake
    return throttle, 0.0
