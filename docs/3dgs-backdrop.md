# 3DGS 照片级背景层 — 调研与原型（2026-12-22）

结论先行：能做，已做最小原型。默认关（`?splat=1` 才开），不影响现有演示；
正式上演示还差自采/可商用街景场景与坐标标定，真 GPU 帧率待本机实测。

## 渲染器选型

| 渲染器 | 许可 | three 版本 | 格式 | 体积/性能 | 判定 |
|---|---|---|---|---|---|
| Spark（World Labs） | MIT | **r180+** | PLY/SPZ/SPLAT/KSPLAT/SOG/RAD 流式 LOD | 最强：LOD 预算（桌面 250 万/手机 50 万 splat）、多 splat 对象统一排序 | 仓内 vendored three 是 **r160**，接 Spark 须先升 three（全前端回归一波），列为二期 |
| GaussianSplats3D（mkkellogg） | MIT | **peer >=0.160** | PLY/SPLAT/KSPLAT | module 617KB，WASM SIMD 排序+八叉树剔除，SH0 上限约 1600 万 splat；作者已声明不再活跃开发 | **原型选它**：与 r160 正好匹配，DropInViewer 同 scene 混合渲染 |
| GSplat.js / antimatter15 splat | MIT 等 | 独立 WebGL | PLY/SPLAT | 轻量但与 three scene 深度混合要自己做 | 不选：混合遮挡是本项目刚需 |

## 公开街景/场景样本

| 来源 | 内容 | 体积 | 许可 | 用途 |
|---|---|---|---|---|
| GaussianSplats3D demo 资产（Tanks&Temples Truck） | 室外车辆+街景 | ksplat 29MB | 非商业研究 | **原型样本**（`scripts/fetch_splat_sample.sh` 拉取，不入仓） |
| Mip-NeRF360 Garden/Bonsai | 室外场景 | ksplat 72/21MB | 非商业研究 | 备选样本 |
| Draftmode City Street PLY | 城市街道 | PLY（大） | 见其仓库 | 街景形态参考 |
| Hard Intersection（东京路口，CC-BY-4.0） | 路口多模态+3DGS+HDMap/OpenDRIVE | 数据集级 | CC-BY-4.0 | **二期首选**：有地图坐标系，适合与路网对齐标定 |
| SplatSeg-360 / PointGauss | 城市/校园/车辆 26 场景 | 2–6GB 包 | CC-BY-NC | 研究参考，不进演示 |
| SuperSplat 街景样本 | 街道扫描 1090 万 splat | PLY 2.7GB | 见场景页 | 太大，不适合原型 |

要点：公开样本普遍非商业许可且非米制/无地图坐标，**只能验管线**；
演示级街景须自采（手机环绕/车载视频→COLMAP→3DGS 训练）或用
CC-BY 的 Hard Intersection 并做坐标标定。

## 混合渲染方案（原型已落地）

- **同 scene 同深度**：`DropInViewer` 是 `THREE.Group`，splat 与几何
  mesh 共用深度缓冲，遮挡由深度测试决定；splat 内部按视距排序
  alpha 混合。`renderOrder=-10` 让背景先画，几何语义层永远在上。
- **语义边界**：splat 只做背景氛围，不参与感知/规划/判定；
  道路、车辆、感知框仍是几何真值。照片背景与几何路网不对齐时
  以几何为准（原型样本未标定，位置/缩放靠参数手调）。
- **坐标对齐**：`?splatPos=x,y,z&splatRotY=deg&splatScale=n`
  （three 坐标 x 东、z=-北、y 上）。二期用带 HDMap 的数据集
  做相似变换标定（尺度+旋转+平移），或自采时以路口角点锚定。
- **降级开关**：默认关；`?splat=1` 懒加载 vendor（617KB）+样本；
  `window.visApp.setSplatVisible(false)` 运行时关；加载失败只
  warn 跳过，不拖垮孪生。`sharedMemoryForWorkers=false` 不要求
  COOP/COEP 头，flowmond 托管零改动。
- **性能档位**：low/ultra 档应默认关 splat（软件渲染已 3.9fps，
  splat 排序+混合是纯增量）；high/medium 真 GPU 才开。原型未接
  档位联动，列残差。

## 原型清单

- `tools/flowboard/js/vis/world/SplatBackdrop.js` — 参数解析+懒加载挂载
- `tools/flowboard/vendor/gaussian-splats-3d.module.js`（0.4.7，MIT，
  LICENSE 同目录）— 仅 `?splat=1` 时 dynamic import
- `scripts/fetch_splat_sample.sh` — 拉样本到
  `tools/flowboard/assets/splats/`（.gitignore，不入仓）
- `tests/vis_splat_backdrop.test.mjs` — 8 项单测（默认关/参数/隔离/开关）
- 开启：页面 URL 加 `?splat=1`（可选 splatUrl/splatScale/splatPos/splatRotY）

## 原型实测（2026-12-22，无头 SwiftShader 明说）

- 样本 truck.ksplat 29MB / 1,214,167 splat，加载约 3.5–5.4s。
- harness（同 SplatBackdrop 模块+vendor+几何道路/ego 盒，480×300）：
  关 splat 约 60fps；开 splat 35 帧/约 15s ≈ 2.3fps。
  软件渲染逐像素混合 121 万 splat 是纯 CPU 成本，此数字只证明
  管线通+开关有效，**不代表真 GPU**；真机须 Windows 本机测。
- 首帧截图抓到 COLMAP Y-down 上下颠倒，已默认绕 X 翻转
  （`?splatFlip=0` 可关），翻转后路灯/停车牌/树木朝向正确，
  几何道路正确遮挡 splat 背景（同深度缓冲实证）。

## 残差明说

1. 样本非街景对齐场景、非商业许可，仅验管线；演示须换场景+标定。
2. 真 GPU 帧率未测（无头 SwiftShader 数字不代表真机）。
3. 未接 perf 档位联动（low/ultra 自动关）、未接图层 chips UI。
4. Spark 二期：升 three r180+ 后换 Spark 得 LOD 流式，
   大街景（千万级 splat）才扛得住。
5. 自采管线未做：视频→COLMAP→训练（需 GPU，家里 RX 6750 GRE
   ROCm 可试 gsplat/nerfstudio，另立项）。
