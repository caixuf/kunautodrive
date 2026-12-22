# 难例挖掘数据闭环（大升级线④）

个人 PC 极限口径：不拼量产数据飞轮的量，拼闭环方法完整——
批量跑、自动挖掘、去重、回归集、回放，五步一条命令链。

## 闭环

```bash
# 1+2+3 批量跑（suite 启用场景 × fuzz 变体）→ 挖掘 → 生成回归集
python3 tools/hard_case_loop.py batch --variants 2 --duration-cap 30 \
    --out artifacts/hard_cases/run1
# 只挖掘已有结果
python3 tools/hard_case_loop.py mine --results <results_dir> \
    --variants-dir <variants_dir> --out <regression_dir>
# 4 回放回归集（修复后验证难例是否转绿）
python3 tools/hard_case_loop.py replay \
    --suite artifacts/hard_cases/run1/regression/suite.json
```

复用既有件：`tools/scenario_fuzzer.py`（确定性变体）、
`ci/evaluators/scenario_regression.py`（批量真跑+判定）、
`tools/train_e2e/mine_hard_cases.py`（样本级 e2e 难例，互补不重复）。

## 量化口径

- 难例发现率 = 难例数 / 批量总跑数；唯一签名率 = 去重签名 / 难例数。
- 难例 = FAIL（100 分）+ warnings（10/条）+ 近失指标（25/项：
  路缘余量 <0.30m、车道误差 >1.20m、停滞 >3s、转向抖动 >1Hz）。
- 近失阈值是挖掘阈值，比 PASS 判据严，**不改任何 gate 判据**。
- 去重键 = (基场景, 归一化失败签名)，同键留分数最高一例进回归集。

## 公开数据接入评估（PC 极限）

| 数据集 | 体积/门槛 | 仓内现状 | 结论 |
|---|---|---|---|
| nuScenes mini | ~4GB，公开直下 | `scripts/download_nuscenes_mini.sh` 已有，LiDAR demo 骨架在 | ✅ 首选接入：难例挖掘的真实分布锚点 |
| KITTI | ~12GB（raw 子集可小），公开 | `scripts/run_kitti.sh` 已有 | ✅ 次选：相机链（线②）共用 |
| NAVSIM | 需注册，数百 GB 级 | 无 | ⏸ 方法学借鉴（PDMS 评分），数据暂缓 |
| Waymo Open | 需账号审批，TB 级 | 无 | ⏸ 资源墙，不计落后 |
| Argoverse 2 | 公开，~数十 GB | 无 | 🔜 轨迹预测难例候选，二期 |

接入方式：公开数据不直接进仿真判定，只作难例分布锚点——
从真实数据统计难例特征（低 TTC、高 jerk、遮挡）回灌 fuzz 参数分布，
让变体生成往真实难例靠。样本级挖掘走既有
`tools/train_e2e/mine_hard_cases.py`。

## 残差明说

- 批量跑时长受单机串行限制（workers 并行受共享 SHM 约束，见
  scenario_regression 既有口径），发现率随 variants 数增长需夜跑攒。
- 公开数据特征回灌 fuzz 分布尚未落地，本期只完成评估与接口位。
