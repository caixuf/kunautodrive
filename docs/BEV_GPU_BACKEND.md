# BEV GPU 推理后端（2026-12-22 实测）

BEV CenterPoint-Lite（输入 `[1,6,88,88]`，输出 `[1,10,88,88]`，82KB ONNX）
的 GPU 推理路径。两条互补路线：

1. **C++ ONNX Runtime EP 选择**（`modules/adas_nodes/bev_onnx_backend.cpp`）：
   环境变量 `FLOW_BEV_EP=auto|cpu|migraphx|rocm|dml|cuda`（默认 auto）、
   `FLOW_BEV_EP_DEVICE=序号`、`FLOW_BEV_EP_FP16=1`（MIGraphX fp16）。
   显式指定 GPU EP 挂不上时 load 直接失败，绝不静默落 CPU 冒充 GPU；
   auto 逐个尝试 MIGraphX→ROCm→DML→CUDA 并打日志，最终落点记在
   `BevOnnxBackend.active_ep`。内置 EP 走类型化 Append 方法（通用
   `SessionOptionsAppendExecutionProvider` 只认插件 EP，ORT 1.20 实测）。
2. **Python 基准/量化工具** `tools/bench_bev_gpu.py`：同一份
   `models/bev_centernet_v1.bin` 权重测 torch CPU/GPU、ONNX EP、量化。

## 实测（家里 RX 6750 GRE 10GB，Windows 原生 ROCm PyTorch 2.14+rocm10.1，
ONNX Runtime 1.24.4 DirectML；CPU 为 i5-12600KF，200 次 p50）

| 路径 | batch1 | batch8 |
|---|---|---|
| torch CPU fp32 | 4.6–5.9 ms | 27.0 ms |
| torch ROCm GPU fp32 | 1.54 ms | 1.73 ms |
| torch ROCm GPU fp16 | **1.04 ms** | **1.29 ms** |
| torch ROCm fp16 + int8 权重 | 1.13 ms | 1.20 ms |
| ONNX CPU EP | 13.95 ms | — |
| ONNX DirectML EP | **0.60 ms** | — |
| ONNX 动态 int8（CPU EP） | 55.5 ms | — |

结论：

- 单帧 GPU fp16 约 4.4× 于 torch CPU、DirectML 约 23× 于 ONNX CPU EP；
  batch8 时 GPU fp16 约 21× 于 CPU。小模型单帧瓶颈在启动/拷贝，
  batch 越大 GPU 优势越大。
- fp16 输出与 fp32 最大绝对差约 0.12–0.14（回归头量级），热图头需
  按阈值复核后再默认开启。
- int8 权重（逐通道对称）输出差约 0.56–0.67，当前权重分布下偏大；
  ONNX 动态量化对卷积更差：体积 83KB→30KB 但延迟 55ms、输出差 1.25，
  **不推荐**。量化要上需 QAT 或静态校准，不在本次范围冒充完成。

## 平台限制（明说）

- **WSL 无 GPU**：WSL2 只有 `/dev/dxg`、无 `/dev/kfd`，gfx1031 不在
  官方 WSL ROCm 矩阵内。WSL 内 `FLOW_BEV_EP=migraphx/rocm/dml`
  显式失败、auto 落 CPU 并打日志（已真跑验证）。
- Windows 原生：ROCm PyTorch 与 DirectML EP 均可真跑（上表）。
  C++ 后端在 Windows 构建时 DML 路径由 `_WIN32` 守卫启用，
  本次未在 Windows 编译 C++ 插件（mingw 构建链无 ORT 包），
  DML 数字来自 Python ONNX Runtime 同 EP，不冒充 C++ 实测。
- Linux 裸机 AMD 卡：装含 MIGraphX/ROCm EP 的 ORT 构建后
  `FLOW_BEV_EP=migraphx` 即可，本机无此环境未验。
