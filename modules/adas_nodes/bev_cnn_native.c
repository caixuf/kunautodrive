/**
 * bev_cnn_native.c — 纯 C CenterPoint-Lite BEV 卷积检测与解码核实现
 */
#include "bev_cnn_native.h"
#include "perception_contract.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef _OPENMP
#include <omp.h>
#include <stdatomic.h>
#endif

#if defined(_OPENMP) && defined(__linux__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <dlfcn.h>
/* OpenMP 运行时常驻钉住（插件 dlclose 安全）：
 * libgomp/libomp 的线程池在首次 parallel 后常驻，池线程的 PC
 * 在运行时库代码段里。插件被 launcher dlclose 时若运行时库
 * 跟着卸载，池线程踩已卸载代码段直接 SEGV，且其构造器分配
 * （calloc 96B + malloc 8B）被 LeakSanitizer 报泄漏——2026-12-20
 * ASAN 最小复现：plain 链接 dlclose 后 SEGV+96B leak，本钉住
 * 与 -Wl,-z,nodelete 均干净退出。选钉运行时而非整个插件
 * nodelete：插件自身仍可正常卸载/重载（析构照跑、新代码
 * 照换），只留线程池本就必须常驻的运行时。只钉已加载的
 * 运行时（RTLD_NOLOAD 探活），不额外拉入未用的那一个；
 * 句柄故意不 dlclose。 */
__attribute__((constructor))
static void bev_cnn_pin_omp_runtime(void) {
    static const char* const kRuntimeSonames[] = {
        "libgomp.so.1", "libomp.so",
    };
    for (size_t i = 0; i < sizeof(kRuntimeSonames) / sizeof(kRuntimeSonames[0]); ++i) {
        if (dlopen(kRuntimeSonames[i], RTLD_NOW | RTLD_NOLOAD)) {
            (void)dlopen(kRuntimeSonames[i], RTLD_NOW | RTLD_NODELETE);
        }
    }
}
#endif

#ifdef _OPENMP
static atomic_int g_bev_omp_policy_applied;

static void bev_cnn_apply_omp_policy(void) {
    if (atomic_exchange(&g_bev_omp_policy_applied, 1)) return;
    const char* env = getenv("KUN_BEV_OMP_THREADS");
    if (env && *env) {
        char* end = NULL;
        long n = strtol(env, &end, 10);
        if (end != env && *end == '\0' && n >= 1) {
            if (n > 64) n = 64;
            omp_set_num_threads((int)n);
            return;
        }
        /* 非法值不静默当 1 线程：落回下面的默认策略 */
    }
    if (!getenv("OMP_NUM_THREADS")) {
        int procs = omp_get_num_procs();
        int cap = procs < 8 ? procs : 8;
        if (cap >= 1) omp_set_num_threads(cap);
    }
}

int bev_cnn_omp_max_threads(void) {
    bev_cnn_apply_omp_policy();
    return omp_get_max_threads();
}

int bev_cnn_set_omp_threads(int n) {
    if (n < 1) return -1;
    if (n > 64) n = 64;
    atomic_store(&g_bev_omp_policy_applied, 1);
    omp_set_num_threads(n);
    return omp_get_max_threads();
}
#else
int bev_cnn_omp_max_threads(void) { return 1; }
int bev_cnn_set_omp_threads(int n) {
    if (n < 1) return -1;
    return 1; /* 串行构建：生效恒 1，调用方可据此发现未并行 */
}
#endif

void bev_cnn_free(BevCnnModel* model) {
    if (!model) return;
    /* R10 纵深：n_layers 来自文件头，损坏模型/半途失败的
     * model 可能带超限值，free 不许越 layers 数组读指针。 */
    const uint32_t n = model->n_layers > BEV_CNN_MAX_LAYERS
                           ? BEV_CNN_MAX_LAYERS : model->n_layers;
    for (uint32_t i = 0; i < n; ++i) {
        if (model->layers[i].weights) {
            free(model->layers[i].weights);
            model->layers[i].weights = NULL;
        }
        if (model->layers[i].bias) {
            free(model->layers[i].bias);
            model->layers[i].bias = NULL;
        }
    }
    if (model->buf_a) {
        free(model->buf_a);
        model->buf_a = NULL;
    }
    if (model->buf_b) {
        free(model->buf_b);
        model->buf_b = NULL;
    }
    memset(model, 0, sizeof(*model));
}

/* R10 模型契约廉价形状复核（不扫权重）：load/forward/
 * decode 共用。check_weights=1 时另扫权重/bias 有限性
 * （公开契约函数用，帧循环不扫）。reason 写首因。 */
static int bev_cnn_shape_ok(const BevCnnModel* model,
                            const BevPreConfig* precfg,
                            int check_weights, const char** reason) {
#define BEV_CNN_REJECT(msg) do { if (reason) *reason = (msg); return 0; } while (0)
    if (reason) *reason = NULL;
    if (!model) BEV_CNN_REJECT("null model");
    if (model->version != BEV_CNN_FORMAT_VERSION)
        BEV_CNN_REJECT("unsupported format version");
    if (model->n_layers == 0 || model->n_layers > BEV_CNN_MAX_LAYERS)
        BEV_CNN_REJECT("layer count out of range");
    if (model->in_c == 0 || model->in_c > BEV_CNN_MAX_CHANNELS ||
        model->out_c == 0 || model->out_c > BEV_CNN_MAX_CHANNELS)
        BEV_CNN_REJECT("in/out channels out of range");
    if (model->in_h == 0 || model->in_h > BEV_CNN_MAX_DIM ||
        model->in_w == 0 || model->in_w > BEV_CNN_MAX_DIM ||
        model->out_h != model->in_h || model->out_w != model->in_w)
        BEV_CNN_REJECT("spatial dims out of range or out != in");
    uint32_t expect_in = model->in_c;
    for (uint32_t i = 0; i < model->n_layers; ++i) {
        const BevCnnLayer* l = &model->layers[i];
        if (l->in_channels != expect_in)
            BEV_CNN_REJECT("layer chain discontinuity");
        if (l->out_channels == 0 ||
            l->out_channels > BEV_CNN_MAX_CHANNELS)
            BEV_CNN_REJECT("layer out_channels out of range");
        /* forward 两条写死路径：1x1 快速路径要求 padding=0，
         * 其余一律按 3x3/padding=1 读 9 权重——kernel/padding
         * 其它组合与文件布局分叉，load 期拒绝不静默错读。 */
        if (!((l->kernel_size == 1 && l->padding == 0) ||
              (l->kernel_size == 3 && l->padding == 1)))
            BEV_CNN_REJECT("kernel/padding not in {(1,0),(3,1)}");
        if (l->stride != 1)
            BEV_CNN_REJECT("stride != 1 (spatial size would change)");
        if (l->activation > 2)
            BEV_CNN_REJECT("unknown activation");
        /* activation=2 只在 1x1 路径实现 sigmoid(ch0..3)，
         * 3x3 路径静默无激活；且语义上是检测头，只许末层。 */
        if (l->activation == 2 &&
            (l->kernel_size != 1 || i != model->n_layers - 1))
            BEV_CNN_REJECT("sigmoid head only on last 1x1 layer");
        if (!l->weights || !l->bias)
            BEV_CNN_REJECT("missing weights/bias");
        if (check_weights) {
            const size_t n_w = (size_t)l->out_channels *
                               l->in_channels * l->kernel_size *
                               l->kernel_size;
            for (size_t k = 0; k < n_w; ++k)
                if (!isfinite(l->weights[k]))
                    BEV_CNN_REJECT("non-finite weight");
            for (uint32_t k = 0; k < l->out_channels; ++k)
                if (!isfinite(l->bias[k]))
                    BEV_CNN_REJECT("non-finite bias");
        }
        expect_in = l->out_channels;
    }
    if (expect_in != model->out_c)
        BEV_CNN_REJECT("last layer out != model out_c");
    if (precfg) {
        if (precfg->channels <= 0 || precfg->h <= 0 || precfg->w <= 0)
            BEV_CNN_REJECT("invalid precfg");
        if (model->in_c != (uint32_t)precfg->channels ||
            model->in_h != (uint32_t)precfg->h ||
            model->in_w != (uint32_t)precfg->w)
            BEV_CNN_REJECT("model input shape != precfg grid");
        if (model->out_c != BEV_CNN_DECODE_CHANNELS ||
            model->out_h != (uint32_t)precfg->h ||
            model->out_w != (uint32_t)precfg->w)
            BEV_CNN_REJECT("model output shape != decode head");
    }
    return 1;
#undef BEV_CNN_REJECT
}

int bev_cnn_model_contract_ok(const BevCnnModel* model,
                              const BevPreConfig* precfg,
                              const char** reason) {
    return bev_cnn_shape_ok(model, precfg, 1, reason);
}

int bev_cnn_load(BevCnnModel* model, const char* bin_path) {
    if (!model || !bin_path) return -1;
    bev_cnn_free(model);

    FILE* fp = fopen(bin_path, "rb");
    if (!fp) {
        return -1;
    }

    /* R10 头字段先读进局部量校验再提交 model：损坏头
     * （n_layers 超限等）不许在 model 里留下半成品状态，
     * 旧口径 free 按文件头 n_layers 循环可越界读。 */
    uint32_t hdr[9];
    if (fread(hdr, sizeof(uint32_t), 9, fp) != 9 ||
        hdr[0] != BEV_CNN_MAGIC) {
        fclose(fp);
        return -1;
    }
    model->version  = hdr[1];
    model->n_layers = hdr[2];
    model->in_c     = hdr[3];
    model->in_h     = hdr[4];
    model->in_w     = hdr[5];
    model->out_c    = hdr[6];
    model->out_h    = hdr[7];
    model->out_w    = hdr[8];
    /* 头级契约（层指针未分配，借 shape 复核的头段判定：
     * 先把 n_layers 临时清零走 free 安全路径不可行，故
     * 此处逐项与 bev_cnn_shape_ok 头段同口径校验）。 */
    if (model->version != BEV_CNN_FORMAT_VERSION ||
        model->n_layers == 0 || model->n_layers > BEV_CNN_MAX_LAYERS ||
        model->in_c == 0 || model->in_c > BEV_CNN_MAX_CHANNELS ||
        model->out_c == 0 || model->out_c > BEV_CNN_MAX_CHANNELS ||
        model->in_h == 0 || model->in_h > BEV_CNN_MAX_DIM ||
        model->in_w == 0 || model->in_w > BEV_CNN_MAX_DIM ||
        model->out_h != model->in_h || model->out_w != model->in_w) {
        fclose(fp);
        bev_cnn_free(model);
        return -1;
    }

    size_t max_channel_map = 0;
    uint32_t expect_in = model->in_c;

    for (uint32_t i = 0; i < model->n_layers; ++i) {
        BevCnnLayer* l = &model->layers[i];
        if (fread(&l->in_channels, sizeof(uint32_t), 1, fp) != 1 ||
            fread(&l->out_channels, sizeof(uint32_t), 1, fp) != 1 ||
            fread(&l->kernel_size, sizeof(uint32_t), 1, fp) != 1 ||
            fread(&l->padding, sizeof(uint32_t), 1, fp) != 1 ||
            fread(&l->stride, sizeof(uint32_t), 1, fp) != 1 ||
            fread(&l->activation, sizeof(uint32_t), 1, fp) != 1) {
            fclose(fp);
            bev_cnn_free(model);
            return -1;
        }
        /* R10 层头契约在 malloc 前校验：链连续、通道上限、
         * kernel/padding/stride/activation 与 forward 写死
         * 路径一致。极端通道数不再先 malloc 巨缓冲再失败。 */
        if (l->in_channels != expect_in ||
            l->out_channels == 0 ||
            l->out_channels > BEV_CNN_MAX_CHANNELS ||
            !((l->kernel_size == 1 && l->padding == 0) ||
              (l->kernel_size == 3 && l->padding == 1)) ||
            l->stride != 1 || l->activation > 2 ||
            (l->activation == 2 &&
             (l->kernel_size != 1 || i != model->n_layers - 1))) {
            fclose(fp);
            bev_cnn_free(model);
            return -1;
        }

        const size_t n_w = (size_t)l->out_channels * l->in_channels *
                           l->kernel_size * l->kernel_size;
        const size_t n_b = (size_t)l->out_channels;

        l->weights = (float*)malloc(n_w * sizeof(float));
        l->bias = (float*)malloc(n_b * sizeof(float));
        if (!l->weights || !l->bias) {
            fclose(fp);
            bev_cnn_free(model);
            return -1;
        }

        if (fread(l->weights, sizeof(float), n_w, fp) != n_w ||
            fread(l->bias, sizeof(float), n_b, fp) != n_b) {
            fclose(fp);
            bev_cnn_free(model);
            return -1;
        }
        /* R10 权重有限性：NaN/Inf 权重上岗即热图 NaN、
         * decode 全假发确证空帧（假清），load 期拒绝。 */
        for (size_t k = 0; k < n_w; ++k) {
            if (!isfinite(l->weights[k])) {
                fclose(fp);
                bev_cnn_free(model);
                return -1;
            }
        }
        for (size_t k = 0; k < n_b; ++k) {
            if (!isfinite(l->bias[k])) {
                fclose(fp);
                bev_cnn_free(model);
                return -1;
            }
        }

        expect_in = l->out_channels;
        if (l->out_channels > max_channel_map) {
            max_channel_map = l->out_channels;
        }
    }
    if (expect_in != model->out_c) {
        fclose(fp);
        bev_cnn_free(model);
        return -1;
    }
    /* R10 尾随字节拒绝：文件与声明布局不一致（拼接/截断
     * 后补齐/版本漂移）不许静默当好模型。 */
    if (fgetc(fp) != EOF) {
        fclose(fp);
        bev_cnn_free(model);
        return -1;
    }
    fclose(fp);

    /* 分配中间层缓冲（上限内乘法不溢出 size_t） */
    model->buf_elems = max_channel_map * model->in_h * model->in_w;
    model->buf_a = (float*)malloc(model->buf_elems * sizeof(float));
    model->buf_b = (float*)malloc(model->buf_elems * sizeof(float));
    if (!model->buf_a || !model->buf_b) {
        bev_cnn_free(model);
        return -1;
    }

    model->loaded = 1;
    return 0;
}

/* 并行口径：按 out_channels 切分，每 oc 独立写自己的输出平面、
 * 归约顺序与串行逐 oc 相同，故任意线程数/调度下输出逐位一致
 * （test_bev_pre_post 以 1 线程 vs 多线程 memcmp 守）。
 * schedule(dynamic,1)：oc 数（24/32/32/10）与线程数常不整除，
 * 且异构核/同机负载使各线程速度不一，static 分块会被最慢
 * 一块拖尾；每 oc 工作量 >=0.5ms 量级，动态派发开销可忽略。
 * if(总 MAC >= 1M)：小模型/小网格（如单测 4x4 合成模型）
 * 并行收益抵不过线程池唤醒，直接串行。 */
static void conv_forward_layer(const BevCnnLayer* l, uint32_t H, uint32_t W,
                               const float* in, float* out) {
    const uint32_t hw = H * W;

    if (l->kernel_size == 1 && l->padding == 0) {
        /* 1x1 卷积快速路径 */
#ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 1) if((size_t)l->out_channels * l->in_channels * l->kernel_size * l->kernel_size * hw >= ((size_t)1 << 20))
#endif
        for (uint32_t oc = 0; oc < l->out_channels; ++oc) {
            float b = l->bias[oc];
            float* out_plane = out + (size_t)oc * hw;
            const float* w_oc = l->weights + (size_t)oc * l->in_channels;

            for (uint32_t i = 0; i < hw; ++i) {
                out_plane[i] = b;
            }

            for (uint32_t ic = 0; ic < l->in_channels; ++ic) {
                float w = w_oc[ic];
                const float* in_plane = in + (size_t)ic * hw;
                for (uint32_t i = 0; i < hw; ++i) {
                    out_plane[i] += in_plane[i] * w;
                }
            }

            if (l->activation == 1) {
                for (uint32_t i = 0; i < hw; ++i) {
                    if (out_plane[i] < 0.0f) out_plane[i] = 0.0f;
                }
            } else if (l->activation == 2 && oc < 4) {
                for (uint32_t i = 0; i < hw; ++i) {
                    out_plane[i] = 1.0f / (1.0f + expf(-out_plane[i]));
                }
            }
        }
        return;
    }

    /* 3x3 卷积：流式内存访问 + 无内部分支向量化 */
#ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 1) if((size_t)l->out_channels * l->in_channels * l->kernel_size * l->kernel_size * hw >= ((size_t)1 << 20))
#endif
    for (uint32_t oc = 0; oc < l->out_channels; ++oc) {
        float b = l->bias[oc];
        float* out_plane = out + (size_t)oc * hw;
        const float* w_oc = l->weights + (size_t)oc * l->in_channels * 9;

        for (uint32_t i = 0; i < hw; ++i) {
            out_plane[i] = b;
        }

        for (uint32_t ic = 0; ic < l->in_channels; ++ic) {
            const float* in_plane = in + (size_t)ic * hw;
            const float* w_ic = w_oc + ic * 9;

            for (uint32_t kr = 0; kr < 3; ++kr) {
                int r_start = (kr == 0) ? 1 : 0;
                int r_end   = (kr == 2) ? (int)H - 1 : (int)H;

                for (uint32_t kc = 0; kc < 3; ++kc) {
                    float w = w_ic[kr * 3 + kc];
                    int c_start = (kc == 0) ? 1 : 0;
                    int c_end   = (kc == 2) ? (int)W - 1 : (int)W;

                    for (int r = r_start; r < r_end; ++r) {
                        int in_r = r + (int)kr - 1;
                        const float* in_row = in_plane + (size_t)in_r * W;
                        float* out_row = out_plane + (size_t)r * W;

                        for (int c = c_start; c < c_end; ++c) {
                            int in_c = c + (int)kc - 1;
                            out_row[c] += in_row[in_c] * w;
                        }
                    }
                }
            }
        }

        if (l->activation == 1) {
            for (uint32_t i = 0; i < hw; ++i) {
                if (out_plane[i] < 0.0f) out_plane[i] = 0.0f;
            }
        }
    }
}

/* R11 缓冲别名判定：[a,a+na) 与 [b,b+nb) 元素区间重叠。
 * 入/出/中间缓冲别名时卷积边读边写自毁输入，拒绝。 */
static int bev_cnn_ranges_overlap(const float* a, size_t na,
                                  const float* b, size_t nb) {
    const uintptr_t a0 = (uintptr_t)a, b0 = (uintptr_t)b;
    const uintptr_t a1 = a0 + na * sizeof(float);
    const uintptr_t b1 = b0 + nb * sizeof(float);
    return a0 < b1 && b0 < a1;
}

int bev_cnn_forward(const BevCnnModel* model,
                    const float* in_feat, size_t in_elems,
                    float* out_feat, size_t out_elems) {
    if (!model || !model->loaded || !in_feat || !out_feat) return -1;
    /* R10 廉价形状复核：手工拼/损坏的 model 不许按层参数
     * 越界读 in_feat/权重（权重有限性 load 期已扫，不重扫）。 */
    if (!bev_cnn_shape_ok(model, NULL, 0, NULL)) return -1;
    if (!model->buf_a || !model->buf_b) return -1;

    const uint32_t H = model->in_h;
    const uint32_t W = model->in_w;
    const size_t hw = (size_t)H * W;
    /* R11 容量对账：调用方实际分配与模型形状逐项对账，
     * 中间缓冲须容纳最大中间层（末层直写 out 不占中间）。 */
    if (in_elems < (size_t)model->in_c * hw) return -1;
    if (out_elems < (size_t)model->out_c * hw) return -1;
    size_t need_buf = 0;
    for (uint32_t i = 0; i + 1 < model->n_layers; ++i) {
        const size_t n = (size_t)model->layers[i].out_channels * hw;
        if (n > need_buf) need_buf = n;
    }
    if (model->buf_elems < need_buf) return -1;
    if (bev_cnn_ranges_overlap(in_feat, (size_t)model->in_c * hw,
                               out_feat, (size_t)model->out_c * hw))
        return -1;
    if (need_buf > 0 &&
        (bev_cnn_ranges_overlap(in_feat, (size_t)model->in_c * hw,
                                model->buf_a, need_buf) ||
         bev_cnn_ranges_overlap(in_feat, (size_t)model->in_c * hw,
                                model->buf_b, need_buf) ||
         bev_cnn_ranges_overlap(out_feat, (size_t)model->out_c * hw,
                                model->buf_a, need_buf) ||
         bev_cnn_ranges_overlap(out_feat, (size_t)model->out_c * hw,
                                model->buf_b, need_buf) ||
         bev_cnn_ranges_overlap(model->buf_a, need_buf,
                                model->buf_b, need_buf)))
        return -1;
    /* 输入有限性：特征面 NaN/Inf 直入模型，输出门虽能兜
     * 住（0*NaN=NaN），但 sigmoid 饱和等路径未必传播，
     * 入口整段拒绝不靠传播语义。 */
    if (!perception_floats_finite(in_feat, (size_t)model->in_c * hw))
        return -1;
#ifdef _OPENMP
    bev_cnn_apply_omp_policy();
#endif

    const float* cur_in = in_feat;
    float* cur_out = model->buf_a;

    for (uint32_t i = 0; i < model->n_layers; ++i) {
        const BevCnnLayer* l = &model->layers[i];
        if (i == model->n_layers - 1) {
            cur_out = out_feat;
        } else if (i % 2 == 0) {
            cur_out = model->buf_a;
        } else {
            cur_out = model->buf_b;
        }

        conv_forward_layer(l, H, W, cur_in, cur_out);
        cur_in = cur_out;
    }
    /* R11 输出有限性门：有限权重×有限特征仍可溢出 Inf、
     * Inf-Inf=NaN，decode 阈值全假=确证空帧假清。整段
     * 非有限即前向失败，节点停发/直通打标。 */
    if (!perception_floats_finite(out_feat, (size_t)model->out_c * hw))
        return -1;
    return 0;
}

int bev_cnn_decode(const BevCnnModel* model,
                   const float* out_feat, size_t out_elems,
                   const BevPreConfig* precfg,
                   double ego_heading,
                   double ego_y,
                   BevPostDet* dets,
                   int max_dets,
                   uint32_t* truncated_out) {
    if (truncated_out) *truncated_out = 0;
    /* R10 decode 按 precfg h/w 读 10 通道热图，模型输出
     * 形状不对账即越界读；R11 容量随调用传入、整段输出
     * 有限性门，失败返回 -1 与确证空场景 0 可区分
     * （旧口径失败与空场景同形，节点无从停发）。 */
    if (!out_feat || !precfg || !dets || max_dets <= 0) return -1;
    if (!bev_cnn_shape_ok(model, precfg, 0, NULL)) return -1;
    /* R12 range 量级 + ego 值域：range 极大坐标强转 Inf、
     * 极小全目标塌缩原点、ego_y 极大 world_y Inf，均整帧
     * 拒绝不发貌似确证的假帧。 */
    if (!perception_heading_ok(ego_heading) ||
        !isfinite(ego_y) || fabs(ego_y) > 1000000.0)
        return -1;
    if (!perception_bev_range_ok(precfg->range_x,
                                 precfg->range_y_half))
        return -1;
    const size_t need = (size_t)BEV_CNN_DECODE_CHANNELS *
                        (size_t)precfg->h * (size_t)precfg->w;
    if (out_elems < need) return -1;
    if (!perception_floats_finite(out_feat, need)) return -1;
    /* R13 热图毛值整段扫描（4 类通道）：非峰极大值压制
     * 真峰、极负整图假清与选中峰钳 1 同处置整帧 -1，
     * 不只查选中峰。回归通道（dx/尺寸/速度）各有值域
     * 门，不在此扫。 */
    for (int cls = 0; cls < 4; ++cls) {
        if (!perception_heatmap_raw_scan(
                out_feat + (size_t)cls * (size_t)precfg->h *
                               (size_t)precfg->w,
                (size_t)precfg->h * (size_t)precfg->w))
            return -1;
    }
    const int H = precfg->h;
    const int W = precfg->w;
    const double res_x = (2.0 * precfg->range_x) / W;
    const double res_y = (2.0 * precfg->range_y_half) / H;
    const double ch = cos(ego_heading);
    const double sh = sin(ego_heading);

    const float conf_thresh = 0.33f;
    int n_dets = 0;

    uint32_t truncated = 0;
    for (int r = 0; r < H; ++r) {
        for (int c = 0; c < W; ++c) {
            /* Cross-class argmax per cell so one object never duplicates across classes */
            int best_cls = -1;
            float best_v = conf_thresh;
            for (int cls = 0; cls < 4; ++cls) {
                float v = out_feat[((size_t)cls * H + r) * W + c];
                if (v >= best_v) {
                    best_v = v;
                    best_cls = cls;
                }
            }
            if (best_cls < 0) continue;

            /* 3x3 cross-class local maximum NMS with deterministic tie-breaking */
            int is_max = 1;
            for (int dr = -1; dr <= 1 && is_max; ++dr) {
                int nr = r + dr;
                if (nr < 0 || nr >= H) continue;
                for (int dc = -1; dc <= 1; ++dc) {
                    if (dr == 0 && dc == 0) continue;
                    int nc = c + dc;
                    if (nc < 0 || nc >= W) continue;
                    for (int ncls = 0; ncls < 4; ++ncls) {
                        float nv = out_feat[((size_t)ncls * H + nr) * W + nc];
                        if (nv > best_v ||
                            (nv == best_v && (nr < r || (nr == r && nc < c)))) {
                            is_max = 0;
                            break;
                        }
                    }
                    if (!is_max) break;
                }
            }
            if (!is_max) continue;
            /* R12/R13 置信度毛值域单源（整段扫描已先行，
             * 此处纵深）：线性头小超 1 钳制，毛值极大是
             * 模型损坏，不钳成置信度 1 假目标。 */
            if (!perception_heatmap_raw_ok(best_v)) return -1;

            /* Sub-pixel offset (ch4: dx, ch5: dy) */
            float dx = out_feat[(4 * H + r) * W + c];
            float dy = out_feat[(5 * H + r) * W + c];
            if (fabsf(dx) > 2.0f || fabsf(dy) > 2.0f) return -1;
            if (dx < -0.5f) dx = -0.5f; else if (dx > 0.5f) dx = 0.5f;
            if (dy < -0.5f) dy = -0.5f; else if (dy > 0.5f) dy = 0.5f;

            double xb = -precfg->range_x + ((double)c + 0.5 + (double)dx) * res_x;
            double yb =  precfg->range_y_half - ((double)r + 0.5 + (double)dy) * res_y;

            /* Dimensions (ch6: width, ch7: length) */
            float w = out_feat[(6 * H + r) * W + c];
            float l = out_feat[(7 * H + r) * W + c];
            if (w < -20.0f || w > 20.0f ||
                l < -30.0f || l > 30.0f) return -1;
            if (w < 0.2f) w = 0.2f; else if (w > 8.0f) w = 8.0f;
            if (l < 0.2f) l = 0.2f; else if (l > 15.0f) l = 15.0f;

            /* Ego-frame velocity (ch8: vx, ch9: vy) */
            float vx = out_feat[(8 * H + r) * W + c];
            float vy = out_feat[(9 * H + r) * W + c];
            /* R12 速度值域：有限极大速度不钳成 80m/s 假
             * 目标，整帧 -1 停发（与非有限同处置）。 */
            if (fabsf(vx) > PERCEPTION_DECODE_VEL_MAX_MPS ||
                fabsf(vy) > PERCEPTION_DECODE_VEL_MAX_MPS)
                return -1;
            if (fabs(ego_y + xb * sh + yb * ch) > 1000000.0)
                return -1;

            /* R13 截断显形：超容量峰值继续过值域门后计数，
             * 不静默丢弃冒充完整场景。 */
            if (n_dets >= max_dets) { truncated++; continue; }
            BevPostDet* d = &dets[n_dets++];
            d->x = (float)xb;
            d->y = (float)yb;
            d->vx = vx;
            d->vy = vy;
            d->width = w;
            d->length = l;
            d->type = best_cls;
            /* R11 置信度钳 [0,1]：末层线性头输出可 >1，
             * 下游按概率消费不许超域（整段有限门已过）。 */
            d->confidence = best_v > 1.0f ? 1.0f : best_v;
            d->world_y = (float)(ego_y + xb * sh + yb * ch);
            d->z = 0.0f;
            d->height = (best_cls == 1) ? 1.7f : 1.5f;
            d->heading = 0.0f;
        }
    }
    if (truncated_out) *truncated_out = truncated;
    return n_dets;
}
