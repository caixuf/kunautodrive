/**
 * bev_cnn_native.h — 纯 C CenterPoint-Lite BEV 卷积检测与解码核
 *
 * 零外部重依赖（无 ONNXRuntime / TensorRT / CUDA / libtorch 动态库链接）。
 * 直接加载 models/bev_centernet_v1.bin 紧凑二进制权重执行全卷积前向推理与
 * 3x3 极大值抑制多头解码，产出完全独立的 BevPostDet[]。
 */
#ifndef BEV_CNN_NATIVE_H
#define BEV_CNN_NATIVE_H

#include <stdint.h>
#include <stddef.h>
#include "bev_pre.h"
#include "bev_post.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BEV_CNN_MAGIC 0x4E4E4342u  /* "BCNN" (0x42, 0x43, 0x4E, 0x4E) in Little-Endian */
#define BEV_CNN_MAX_LAYERS 8
/* ⑪ R10 模型契约（perception_contract.h §10）：load 期
 * 校验，不合规拒绝上岗——NaN 权重→热图 NaN→decode 阈值
 * 全假=确证空帧假清，形状与 precfg 不对账即越界读/错位
 * 解码，都不许靠 decode 兜底。 */
#define BEV_CNN_FORMAT_VERSION 1u
#define BEV_CNN_MAX_CHANNELS   256u
#define BEV_CNN_MAX_DIM        1024u  /* 与 BEV_PRE_MAX_DIM 同级 */
#define BEV_CNN_DECODE_CHANNELS 10u   /* decode 读 ch0..9（4 类+dx/dy/w/l/vx/vy） */

typedef struct BevCnnLayer {
    uint32_t in_channels;
    uint32_t out_channels;
    uint32_t kernel_size;
    uint32_t padding;
    uint32_t stride;
    uint32_t activation; /* 0=Linear, 1=ReLU, 2=Sigmoid(ch 0..3)+Linear(ch 4..9) */
    float*   weights;    /* [out_channels, in_channels, k, k] */
    float*   bias;       /* [out_channels] */
} BevCnnLayer;

typedef struct BevCnnModel {
    int          loaded;
    uint32_t     version;
    uint32_t     n_layers;
    uint32_t     in_c, in_h, in_w;
    uint32_t     out_c, out_h, out_w;
    BevCnnLayer  layers[BEV_CNN_MAX_LAYERS];
    /* 中间计算工作缓冲 */
    float*       buf_a;
    float*       buf_b;
    size_t       buf_elems;
} BevCnnModel;

/**
 * 加载 .bin 权重文件。R10 起 load 期验内在契约：version、
 * 维度/通道上限、层链连续（首层 in==in_c、逐层衔接、末层
 * out==out_c）、kernel∈{1,3} 且 padding 与之匹配（1x1→0、
 * 3x3→1，forward 两条路径的写死假设）、stride==1（空间
 * 尺寸不变，out_h/w 须等于 in_h/w）、activation∈{0,1,2}
 * 且 2（sigmoid 头）只许末层 1x1、权重/bias 全有限、
 * 文件无尾随字节。任一不合规返回 -1 且 model 清零。
 * @return 0 成功，-1 失败
 */
int bev_cnn_load(BevCnnModel* model, const char* bin_path);

/**
 * 模型契约校验（纯函数，节点 load/OTA 后与单测共用）。
 * precfg 非空时另对账：in_c/h/w == precfg channels/h/w、
 * out_c == BEV_CNN_DECODE_CHANNELS、out_h/w == precfg h/w
 * ——forward 按模型 in_h/in_w 读 precfg 尺寸的 feat 缓冲、
 * decode 按 precfg h/w 读 10 通道热图，不对账即越界读。
 * 含权重/bias 有限性全扫描（load 期一次，不进帧循环；
 * forward/decode 只做廉价形状复核）。
 * @param reason 非空时写首个不合规原因（静态字符串）
 * @return 1 合规，0 不合规
 */
int bev_cnn_model_contract_ok(const BevCnnModel* model,
                              const BevPreConfig* precfg,
                              const char** reason);

/**
 * 释放模型内存
 */
void bev_cnn_free(BevCnnModel* model);

/**
 * OpenMP 并行线程数（卷积核按 out_channels 并行）。
 *
 * 线程数策略（首次 load/forward 时定版，之后可用 setter 改）：
 *   1. 环境变量 KUN_BEV_OMP_THREADS（1..64，非法值忽略）；
 *   2. 否则尊重 OpenMP 标准 OMP_NUM_THREADS；
 *   3. 否则默认封顶 min(8, 处理器数)——本模型最大 out_channels=32，
 *      2026-12-20 家里机（i5-12600KF/WSL 16 vCPU）实测 8 线程最快，
 *      16 线程（OpenMP 默认）反而慢于串行（异构核/超线程拖尾 +
 *      barrier 等最慢者），不许把默认线程数直接交给运行时。
 * 串行构建（Windows/无 OpenMP）恒为 1。
 * @return 当前生效的最大线程数（>=1）
 */
int bev_cnn_omp_max_threads(void);

/**
 * 显式设置 OpenMP 线程数（覆盖上述环境策略）。
 * @param n 期望线程数，>64 封顶 64
 * @return 生效线程数（串行构建恒 1，调用方可据此发现未并行）；
 *         n<1 返回 -1 且不改现状
 */
int bev_cnn_set_omp_threads(int n);

/**
 * 前向推理：输入 [in_c, in_h, in_w] → 输出 [out_c, in_h, in_w]。
 * R11 缓冲容量随调用传入：in_elems/out_elems 须分别 ≥
 * in_c*in_h*in_w / out_c*out_h*out_w，中间缓冲 buf_elems
 * 须 ≥ 最大中间层 out_channels*in_h*in_w，入/出/中间
 * 缓冲不得别名重叠——容量不足在读缓冲前返回 -1。
 * 输出有限性门：整段输出任一非有限（有限大权重溢出
 * Inf / Inf-Inf=NaN）返回 -1，调用方按 producer_fail
 * 停发，不许 decode 阈值全假发确证空帧。
 * @return 0 成功，-1 失败
 */
int bev_cnn_forward(const BevCnnModel* model,
                    const float* in_feat, size_t in_elems,
                    float* out_feat, size_t out_elems);

/**
 * 多头解码：[10, 88, 88] 特征图 → BevPostDet 目标列表
 *   - 3x3 局部极大值 NMS
 *   - 阈值过滤 (score >= 0.35)
 *   - 亚像素坐标 (dx, dy) 还原
 *   - 尺寸 (w, l) 与速度 (vx, vy) 头部直接读取
 *   - 100% 独立，绝不读取 vehicle/state 真值
 *
 * R11：out_elems 须 ≥ 10*h*w；整段输出非有限或形状/
 * 容量不合规返回 -1（与确证空场景 0 可区分，调用方
 * 按 producer_fail 停发）；峰值回归头非有限的目标不
 * 产出（纵深，整段门已先行）。
 * R13：4 类热图毛值整段扫描 |v|<=10，超域整帧 -1；
 * 峰值超 max_dets 不静默截断——继续扫描计数，
 * *truncated_out 回填被截目标数（可为 NULL，调用方
 * 须据此置 TRUNCATED 位），域外峰值仍整帧 -1。
 * @return 解码出的目标数，-1 失败
 */
int bev_cnn_decode(const BevCnnModel* model,
                   const float* out_feat, size_t out_elems,
                   const BevPreConfig* precfg,
                   double ego_heading,
                   double ego_y,
                   BevPostDet* dets,
                   int max_dets,
                   uint32_t* truncated_out);

#ifdef __cplusplus
}
#endif

#endif /* BEV_CNN_NATIVE_H */
