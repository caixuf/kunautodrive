#!/bin/bash
# fetch_splat_sample.sh — 下载 3DGS 原型样本场景（不入仓，.gitignore 覆盖）
# 样本：Tanks&Temples Truck（GaussianSplats3D demo 资产，ksplat 28MB）
# 许可：Tanks&Temples 数据集为非商业研究用途，仅本地原型验证；
#       正式演示须换自采/可商用场景（见 docs/3dgs-backdrop.md）。
set -euo pipefail
cd "$(dirname "$0")/.."
DEST="tools/flowboard/assets/splats"
mkdir -p "$DEST"
if [ -s "$DEST/truck.ksplat" ]; then
  echo "样本已存在: $DEST/truck.ksplat ($(stat -c%s "$DEST/truck.ksplat") bytes)"
  exit 0
fi
# mkkellogg 站点对伪造 UA 返回 406，须带 Referer + 默认 UA
curl -fL -e https://projects.markkellogg.org/threejs/demo_gaussian_splats_3d.php \
  -o "$DEST/truck.ksplat.tmp" \
  https://projects.markkellogg.org/threejs/assets/data/truck/truck.ksplat
mv "$DEST/truck.ksplat.tmp" "$DEST/truck.ksplat"
echo "样本就绪: $DEST/truck.ksplat ($(stat -c%s "$DEST/truck.ksplat") bytes)"
echo "开启方式: 页面 URL 加 ?splat=1（可选 splatScale/splatPos/splatRotY/splatUrl）"
