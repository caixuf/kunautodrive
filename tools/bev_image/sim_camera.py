"""sim_camera.py — 仿真相机真图像渲染 + BEV 占用真值（Kun 真图像链第一刀）。

把程序化交通场景（ego 前方车辆/行人盒 + 车道地面）用针孔相机模型
软件光栅化成真 RGB 图像，同时产出 BEV 占用真值栅格与几何感知基线
（带量测噪声/漏检的盒足迹，模拟现有 LiDAR+DBSCAN 几何链出口）。

坐标系：ego 原点，+x 前，+y 左，+z 上。相机在 (0,0,1.6)，光轴 +x。
BEV 栅格：64x64，x∈[0,48]m（行，远端在上），y∈[-24,24]m（列）。
"""
from __future__ import annotations

import numpy as np
from PIL import Image, ImageDraw

IMG_W, IMG_H = 160, 96
BEV = 64
X_MAX, Y_HALF = 48.0, 24.0
CAM_Z, FOV_DEG = 1.6, 72.0

CAR_COLORS = [(200, 60, 50), (50, 90, 200), (220, 180, 40), (230, 230, 235),
              (40, 40, 48), (60, 170, 90), (170, 80, 190), (240, 130, 40)]


def sample_scene(rng: np.random.Generator) -> list[dict]:
    agents = []
    n = int(rng.integers(1, 9))
    lanes = [-7.2, -3.6, 0.0, 3.6, 7.2]
    for _ in range(n):
        ped = rng.random() < 0.18
        x = float(rng.uniform(6.0, 44.0))
        y = float(rng.choice(lanes) + rng.uniform(-1.1, 1.1)) if not ped \
            else float(rng.uniform(-10.0, 10.0))
        agents.append(dict(
            x=x, y=y,
            length=0.6 if ped else float(rng.uniform(3.8, 5.2)),
            width=0.6 if ped else float(rng.uniform(1.7, 2.0)),
            height=1.7 if ped else float(rng.uniform(1.35, 1.75)),
            yaw=float(rng.uniform(-0.06, 0.06)),
            color=CAR_COLORS[int(rng.integers(0, len(CAR_COLORS)))],
            ped=bool(ped),
        ))
    return agents


def _project(pts: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """pts Nx3 ego 坐标 -> 像素 uv + 深度。"""
    f = (IMG_W / 2.0) / np.tan(np.radians(FOV_DEG / 2.0))
    x = np.maximum(pts[:, 0], 0.5)
    u = IMG_W / 2.0 - f * pts[:, 1] / x
    v = IMG_H / 2.0 - f * (pts[:, 2] - CAM_Z) / x
    return np.stack([u, v], axis=1), pts[:, 0]


def _box_corners(a: dict) -> np.ndarray:
    hl, hw = a["length"] / 2, a["width"] / 2
    local = np.array([[dx, dy, dz] for dz in (0.0, a["height"])
                      for dy in (-hw, hw) for dx in (-hl, hl)], dtype=float)
    c, s = np.cos(a["yaw"]), np.sin(a["yaw"])
    rot = np.array([[c, -s, 0], [s, c, 0], [0, 0, 1]])
    return local @ rot.T + np.array([a["x"], a["y"], 0.0])


# 盒面（角点序：z层内 dy,dx 二进制）：底0-3 顶4-7
_FACES = [(4, 5, 7, 6), (0, 1, 5, 4), (2, 3, 7, 6), (0, 2, 6, 4), (1, 3, 7, 5)]
_FACE_SHADE = [1.0, 0.72, 0.6, 0.82, 0.82]


def render_image(agents: list[dict], rng: np.random.Generator) -> np.ndarray:
    img = Image.new("RGB", (IMG_W, IMG_H), (135, 175, 215))  # 天空
    d = ImageDraw.Draw(img)
    horizon = IMG_H // 2
    d.rectangle([0, horizon, IMG_W, IMG_H], fill=(72, 74, 78))  # 路面
    # 车道线：y = ±1.8, ±5.4, ±9.0 的纵线投影
    for ly in (-9.0, -5.4, -1.8, 1.8, 5.4, 9.0):
        pts = np.array([[x, ly, 0.0] for x in (3.0, 48.0)])
        uv, _ = _project(pts)
        d.line([tuple(uv[0]), tuple(uv[1])], fill=(225, 225, 215), width=1)
    # 远景建筑块（背景噪声，不进真值）
    for _ in range(7):
        bx, bw, bh = rng.uniform(0, IMG_W), rng.uniform(10, 30), rng.uniform(8, 26)
        shade = int(rng.uniform(95, 150))
        d.rectangle([bx, horizon - bh, bx + bw, horizon], fill=(shade, shade + 8, shade + 22))
    # 车辆：画家算法远->近
    for a in sorted(agents, key=lambda t: -t["x"]):
        corners = _box_corners(a)
        uv, depth = _project(corners)
        if depth.min() < 2.0:
            continue
        for face, shade in zip(_FACES, _FACE_SHADE):
            poly = [tuple(uv[i]) for i in face]
            col = tuple(int(c * shade) for c in a["color"])
            d.polygon(poly, fill=col)
        # 车窗带（顶面下沿暗带，提升可学特征）
        top = uv[[4, 5, 7, 6]]
        mid = top + (uv[[0, 1, 3, 2]] - top) * 0.35
        d.polygon([tuple(p) for p in mid], fill=(28, 34, 44))
    arr = np.asarray(img).astype(np.float32)
    arr += rng.normal(0, 4.0, arr.shape)  # 传感器噪声
    arr *= rng.uniform(0.85, 1.1)         # 光照变化
    return np.clip(arr, 0, 255).astype(np.uint8)


def bev_truth(agents: list[dict]) -> np.ndarray:
    """64x64 占用真值，行0=远端(x=48)，列0=y=+24(左)。"""
    grid = np.zeros((BEV, BEV), dtype=np.float32)
    xs = (np.arange(BEV) + 0.5) * (X_MAX / BEV)          # 近->远
    ys = Y_HALF - (np.arange(BEV) + 0.5) * (2 * Y_HALF / BEV)
    gx, gy = np.meshgrid(xs, ys, indexing="ij")           # [x_idx, y_idx]
    for a in agents:
        c, s = np.cos(-a["yaw"]), np.sin(-a["yaw"])
        dx, dy = gx - a["x"], gy - a["y"]
        lx, ly = c * dx - s * dy, s * dx + c * dy
        grid[(np.abs(lx) <= a["length"] / 2) & (np.abs(ly) <= a["width"] / 2)] = 1.0
    return grid[::-1].copy()  # 翻成远端在上


def geometric_baseline(agents: list[dict], rng: np.random.Generator) -> np.ndarray:
    """模拟现有几何链：盒位姿量测噪声 + 距离相关漏检后的足迹栅格。"""
    noisy = []
    for a in agents:
        drop_p = 0.03 + 0.10 * max(0.0, (a["x"] - 25.0) / 20.0)
        if rng.random() < drop_p:
            continue
        b = dict(a)
        sigma = 0.08 + 0.006 * a["x"]
        b["x"] += rng.normal(0, sigma)
        b["y"] += rng.normal(0, sigma)
        b["yaw"] += rng.normal(0, 0.01)
        noisy.append(b)
    return bev_truth(noisy)


def make_sample(seed: int) -> dict:
    rng = np.random.default_rng(seed)
    agents = sample_scene(rng)
    return dict(image=render_image(agents, rng),
                truth=bev_truth(agents),
                geometric=geometric_baseline(agents, rng),
                agents=agents)
