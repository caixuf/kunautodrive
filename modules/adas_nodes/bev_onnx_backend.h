/**
 * bev_onnx_backend.h — ONNX Runtime 张量后端（BEV 感知·可选）· 纯接口
 *
 * 与 onnx_backend.h（一维向量后端，供 inference_node 控制环用）并存，但**互不干扰**：
 *   - onnx_backend.h  面向「特征向量 → 控制量」的 1×in_dim 前向，rank 1/2，单入单出。
 *   - 本后端面向「多模态 BEV 检测头」：多输入（LiDAR 分支 + 相机分支等）、多输出、
 *     任意 rank（NCHW 特征图 / heatmap / 回归张量），保留每路张量的真实形状（保形）。
 *
 * 本头文件不依赖 onnxruntime，任何编译单元都可 include；真正的 ORT 调用集中在
 * bev_onnx_backend.cpp 的 `#ifdef HAVE_ONNXRUNTIME` 块内。未编译 ORT 时所有函数走
 * 降级路径（load 返回 -1、forward 返回 0），行为等价「无 BEV 模型」。
 *
 * 设计要点（与 CLAUDE.md 张量契约一致）：
 *   - all_shape[i] 元素 <0 表示该维动态（-1=unknown），load 时读图推断并按需记录。
 *   - forward 以「每输入一个 {主机指针, shape 数组, rank}」驱动，填充到预分配的
 *     out_host[i] 数组；元素顺序按 ONNX 内存布局（NCHW 连续，row-major）。
 *   - in_elem_bytes/out_elem_bytes 让调用方知道每个元素占多少字节（float32=4），
 *     便于以字节搬运到 CPU/GPU 张量容器。load 时校验统一为 float32，非 float 拒绝。
 */
#ifndef FLOW_BEV_ONNX_BACKEND_H
#define FLOW_BEV_ONNX_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BEV_ONNX_MAX_IN   8   /* 输入张量路数上限（多模态：LiDAR/相机/IMU...） */
#define BEV_ONNX_MAX_OUT  8   /* 输出张量路数上限（heatmap/回归/向量场...）    */
#define BEV_ONNX_MAX_RANK 8   /* 维度数上限（NCHW / 更高秩时序均可覆盖）      */

/**
 * onnx tensor 元素类型枚举（与 onnxruntime_cxx_api.h 一致，仅取本项目用到的常量）。
 * load 时按此校验；forward 目前只支持 FLOAT(1)，其余类型在 forward 返回 0（即不支持）。
 */
typedef enum {
    BEV_ONNX_ELEM_UNDEFINED = 0,
    BEV_ONNX_ELEM_FLOAT     = 1,   /* float32，唯一支持的前向类型 */
    BEV_ONNX_ELEM_INT64     = 7,   /* 某些模型分类分支用 int64 输出 */
    BEV_ONNX_ELEM_INT32     = 6,
} BevOnnxElemType;

/** 单路张量的形状与元素类型描述（load 时从模型图读出）。 */
typedef struct BevOnnxTensorDesc {
    int64_t  shape[BEV_ONNX_MAX_RANK]; /* 各维长度；<0 表示动态维 */
    int32_t  rank;                     /* 实际有效维数 1..BEV_ONNX_MAX_RANK */
    int64_t  elems;                    /* 全部静态维之积（动态维按 1 估），用于预分配 */
    int32_t  elem_type;                /* BevOnnxElemType */
} BevOnnxTensorDesc;

typedef struct BevOnnxBackend {
    void*  session;   /* Ort::Session 擦除指针，NULL=未加载 */
    void*  env;       /* Ort::Env 擦除指针 */

    int    n_in;      /* 输入路数 */
    int    n_out;     /* 输入路数 */
    BevOnnxTensorDesc in_desc[BEV_ONNX_MAX_IN];
    BevOnnxTensorDesc out_desc[BEV_ONNX_MAX_OUT];
    int    loaded;    /* 1=已加载可推理 */
    /* 实际生效的 ExecutionProvider 名（load 时填，如
     * "DmlExecutionProvider"/"MIGraphXExecutionProvider"/
     * "CPUExecutionProvider"）。GPU 请求失败不静默降级：
     * FLOW_BEV_EP 显式指定时 load 直接失败；auto 时逐个
     * 尝试并打日志，最终落点写在这里可查。 */
    char   active_ep[40];
} BevOnnxBackend;

/** FLOW_BEV_EP 取值 → ORT provider 名（纯函数，可单测）。
 *  "cpu"/"migraphx"/"rocm"/"dml"/"cuda" 返回对应 provider 名；
 *  "auto"/NULL/空串返回 NULL（调用方走 auto 尝试链）；
 *  未知取值返回 ""（调用方必须显式拒绝，不许当 auto）。 */
static inline const char* bev_onnx_ep_provider_name(const char* ep) {
    if (!ep || !ep[0]) return NULL;
    /* 大小写不敏感比较，避免 "DML" 被当未知值拒绝 */
    char buf[16]; size_t n = 0;
    while (ep[n] && n < sizeof(buf) - 1) {
        char c = ep[n];
        buf[n] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
        ++n;
    }
    if (ep[n]) return "";
    buf[n] = '\0';
    /* strcmp 需 string.h，调用方 TU 均已包含；此处手写比较
     * 保持头文件零依赖。 */
    const char* names[][2] = {
        {"auto", NULL}, {"cpu", "CPUExecutionProvider"},
        {"migraphx", "MIGraphXExecutionProvider"},
        {"rocm", "ROCMExecutionProvider"},
        {"dml", "DmlExecutionProvider"},
        {"cuda", "CUDAExecutionProvider"},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        const char* a = buf; const char* b = names[i][0];
        while (*a && *a == *b) { ++a; ++b; }
        if (*a == *b) return names[i][1];
    }
    return "";
}

/**
 * 加载 .onnx 模型。成功返回 0（填满 in/out 描述与 loaded=1）；
 * 失败——文件不存在 / 未编译 HAVE_ONNXRUNTIME / 输入输出路数超上限 /
 * 元素类型非 float32 / 存在 rank>BEV_ONNX_MAX_RANK 的张量 / 动态维导致
 * elems 无法静态估算——返回 -1 且 loaded=0。
 * 注意：允许动态批维（首维 -1），forward 时由调用方以实际 batch 提供形状。
 */
int bev_onnx_backend_load(BevOnnxBackend* b, const char* path);

/**
 * ⑪ R10 BEV 节点模型契约（纯函数，load/OTA 后与单测共用）：
 * 本节点只喂 1 路 NCHW 特征、只解码首个输出热图，故契约
 * 为单入单出：in_desc = [1|-1, channels, h, w]、out_desc =
 * [1|-1, 1, h, w]（动态只许批维且只认 -1，R11：-2 等
 * 其它负值是损坏 desc 不是动态批；elems 与 precfg 精确
 * 对账），元素类型 float32。不对账的模型上岗即 decode
 * 按 precfg h/w 越界读热图、或多输出互相覆盖同一缓冲，
 * 必须在 load 期拒绝走直通打标/producer_fail 路径。
 * 批维动态时 forward 实际输出形状逐维对账 + 调用方
 * 容量门兜底（见 bev_onnx_backend_forward），节点喂
 * batch=1、容量=单批热图，实际批 >1 整帧拒绝。
 * @param reason 非空时写首个不合规原因（静态字符串）
 * @return 1 合规，0 不合规
 */
static inline int bev_onnx_bev_contract_ok(const BevOnnxBackend* b,
                                           int channels, int h, int w,
                                           const char** reason) {
#define BEV_ONNX_REJECT(msg) do { if (reason) *reason = (msg); return 0; } while (0)
    if (reason) *reason = NULL;
    if (!b || !b->loaded) BEV_ONNX_REJECT("backend not loaded");
    if (channels <= 0 || h <= 0 || w <= 0)
        BEV_ONNX_REJECT("invalid precfg grid");
    if (b->n_in != 1) BEV_ONNX_REJECT("expected single input");
    if (b->n_out != 1) BEV_ONNX_REJECT("expected single output");
    const BevOnnxTensorDesc* in = &b->in_desc[0];
    const BevOnnxTensorDesc* out = &b->out_desc[0];
    if (in->elem_type != BEV_ONNX_ELEM_FLOAT ||
        out->elem_type != BEV_ONNX_ELEM_FLOAT)
        BEV_ONNX_REJECT("non-float32 tensor");
    if (in->rank != 4 || out->rank != 4)
        BEV_ONNX_REJECT("expected rank-4 NCHW tensors");
    if (!((in->shape[0] == 1 || in->shape[0] == -1) &&
          in->shape[1] == channels && in->shape[2] == h &&
          in->shape[3] == w))
        BEV_ONNX_REJECT("input shape != [1,channels,h,w] precfg");
    if (!((out->shape[0] == 1 || out->shape[0] == -1) &&
          out->shape[1] == 1 && out->shape[2] == h &&
          out->shape[3] == w))
        BEV_ONNX_REJECT("output shape != [1,1,h,w] heatmap");
    if (in->elems != (int64_t)channels * h * w)
        BEV_ONNX_REJECT("input elems != precfg feat elems");
    if (out->elems != (int64_t)h * w)
        BEV_ONNX_REJECT("output elems != heatmap elems");
    return 1;
#undef BEV_ONNX_REJECT
}

/**
 * 前向。以「每输入一个 {数据指针, shape 数组, rank}」的形式喂张量，
 * 输出写入预分配数组 out_host[i]（按 out_desc[i].elems × 4 字节）。
 *
 * @param b          已加载后端
 * @param inputs    inputs_seq[i] = 第 i 个输入张量的主机数据（float32，按 shape 展平）
 * @param in_caps   inputs[i] 容量（元素数，R11 必填）：实际
 *                  喂入元素数不得超容量，读缓冲前拒绝
 * @param in_shapes inputs_seq 对应 shape（可为 NULL=用图原始静态形状）；
 *                  传入形状的 rank 必须与 in_desc[i].rank 一致
 * @param in_ranks  inputs_seq 对应 rank 数组
 * @param out_seq   输出主机缓冲数组
 * @param out_caps  out_seq[i] 容量（元素数，R11 必填）：
 *                  实际输出元素数超容量整帧拒绝不截断
 * @return 成功返回已填充输出路数 n_out；未加载/不支持类型/形状不匹配等返回 0。
 *         R10：实际输出元素数与 out_desc.elems 不符返回 0，
 *         不再静默截断拷贝（截断热图被 decode 当完整图读）。
 *         R11：实际输出形状逐维与 out_desc 对账（静态维
 *         精确相等、动态维须正值），同元素数异形状拒绝；
 *         动态批维实际批由容量门约束（节点容量=单批，
 *         实际批 >1 拒绝），容量足够时多批可正常返回。
 */
int bev_onnx_backend_forward(const BevOnnxBackend* b,
                             const float* const* inputs,
                             const size_t* in_caps,
                             const int64_t* const* in_shapes,
                             const int* in_ranks,
                             float* const* out_seq,
                             const size_t* out_caps);

/** 释放底层 session/env，loaded 置 0（幂等，可重复调用）。 */
void bev_onnx_backend_free(BevOnnxBackend* b);

#ifdef __cplusplus
}
#endif

#endif /* FLOW_BEV_ONNX_BACKEND_H */