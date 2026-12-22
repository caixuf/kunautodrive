"""test_bev_image.py — 真图像链契约测：渲染/真值/几何基线形状与确定性。"""
import sys
from pathlib import Path

try:
    import numpy as np
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools" / "bev_image"))
    from sim_camera import BEV, IMG_H, IMG_W, make_sample  # noqa: E402
except ImportError as _e:  # CI 精简 Python 无 numpy/Pillow：显式跳过不假绿
    import unittest
    raise unittest.SkipTest(f"bev_image deps missing: {_e}")


def test_shapes_and_range():
    s = make_sample(42)
    assert s["image"].shape == (IMG_H, IMG_W, 3)
    assert s["image"].dtype == np.uint8
    assert s["truth"].shape == (BEV, BEV)
    assert set(np.unique(s["truth"])) <= {0.0, 1.0}
    assert s["geometric"].shape == (BEV, BEV)


def test_deterministic_per_seed():
    a, b = make_sample(123), make_sample(123)
    assert np.array_equal(a["image"], b["image"])
    assert np.array_equal(a["truth"], b["truth"])


def test_truth_nonempty_and_geometric_close():
    for seed in range(20):
        s = make_sample(1000 + seed)
        assert s["truth"].sum() > 0
        inter = ((s["geometric"] > 0.5) & (s["truth"] > 0.5)).sum()
        union = ((s["geometric"] > 0.5) | (s["truth"] > 0.5)).sum()
        assert inter / max(union, 1) > 0.4  # 几何基线应与真值大体重合


def test_image_not_blank():
    s = make_sample(7)
    assert s["image"].std() > 10.0
