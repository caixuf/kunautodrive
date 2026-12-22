# bev_image — 真图像 → BEV 占用小模型

大升级线②第一刀：补感知真图像链。仿真相机把场景软件光栅化成真 RGB
图像（针孔模型、画家算法、传感器噪声/光照变化），轻量 CNN
（~0.3M 参数）从单帧前视图像回归 BEV 占用栅格（64×64，
x∈[0,48]m、y∈[-24,24]m），与现有几何链（LiDAR+DBSCAN 盒足迹，
此处以量测噪声+距离漏检模拟）同栅格对账。

## 跑法

```bash
python3 tools/bev_image/train_eval.py --out out   # 训练+导出+评估+截图
python3 -m pytest tests/test_bev_image.py -q     # 渲染/真值/基线契约测
```

产物：`bev_image_v1.onnx`（输入 `image` 1×3×96×160，输出
`bev_logits` 1×1×64×64，可走 `bev_onnx_backend` 的 ORT 通路，
CPU / MIGraphX-ROCm 同图）、`report.json`（IoU/精确/召回/延迟）、
`panel_*.png`（图像|模型 BEV|真值 BEV 三联）。

## 诚实边界

- 训练数据是程序化合成场景，不是真实街景；模型学到的是
  「图像→BEV 几何映射」管线与量级，域差距未消除。
- 尚未接进 C++ 流水线热路径：下一步把 `sensor/stereo` 真帧
  （或仿真相机节点）喂给 `bev_onnx_backend` 加载本 ONNX，
  出口与 `bev_detection` 同栅格融合。
- ROCm 实测待 Windows 本机（WSL 内 gfx1031 无 ROCm）；
  本刀延迟为 CPU 实测。
