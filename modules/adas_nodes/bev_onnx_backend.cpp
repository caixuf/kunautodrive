/**
 * bev_onnx_backend.cpp — ONNX Runtime 多模态 BEV 张量后端实现
 *
 * 编译路径（与 onnx_backend.cpp 对称）：
 *   - HAVE_ONNXRUNTIME 定义时：read 图各输入输出的形状/元素类型，建 NCHW 等任意
 *     rank 张量、多输入多输出 Session::Run、按图布局拷回各输出 float 缓冲。
 *   - 未定义时：load→-1、forward→0，等价「无 BEV 模型」。
 *
 * 与 onnx_backend.cpp 的差异（为什么同一项目要第二套后端）：
 *   - onnx_backend 面向 1×in_dim 特征→控制，rank 仅 1/2、单入单出，forward 语义
 *     对齐 tiny_mlp_forward。
 *   - 本后端面向 BEV 检测头，需保留每路张量真实形状（NCHW 特征图 / heatmap /
 *     回归输出），且天然多输入（LiDAR + 相机多模态）。两者按图驱动，互不复用，
 *     避免把「保形」语义塞进一维后端的 switch 分支里。
 *
 *  必读踩坑（2026-08-05 onnx_backend.cpp 修复的同类问题）：
 *    GetTensorTypeAndShapeInfo() 返回的 info 持有指向 GetInputTypeInfo() 临时
 *    TypeInfo 内部数据的指针，临时对象语句结束即析构 → info 悬空 → 读野内存。
 *    必须把 TypeInfo 存成具名变量保活，再取 TensorTypeAndShapeInfo，最后原地拷贝
 *    出 shape（std::vector<int64_t> 独立持有，不引用临时量）。
 */
#include "bev_onnx_backend.h"
#include "perception_contract.h"  /* R12 输入/输出有限性单源 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef HAVE_ONNXRUNTIME

#include <onnxruntime_cxx_api.h>
#include <vector>
#include <string>
#include <memory>

/* session/env 擦除为 void*，此处按类型还原。 */
namespace {
struct BevOrtHolder {
    Ort::Env     env;
    Ort::Session session;
    std::vector<std::string> in_names;   /* 按 in_desc 索引对齐 */
    std::vector<std::string> out_names;
    std::string  active_ep;              /* 实际生效 provider 名 */

    /* 尝试给 opts 挂一个 EP；成功返回 true。ORT 构建未含该
     * EP / 设备不存在时 C API 返回错误状态，这里转成 false
     * 并打日志，由调用方决定显式失败还是 auto 下一个。 */
    static bool try_append_ep(Ort::SessionOptions& opts,
                              const char* provider,
                              const char* device_id) {
        /* 内置 EP 必须走类型化 Append 方法：通用
         * SessionOptionsAppendExecutionProvider 只认插件 EP
         * （QNN/SNPE/XNNPACK），传 MIGraphX/DML 名会被拒
         * （ORT 1.20 实测）。ORT 构建未含该 EP 时类型化
         * 方法抛 Ort::Exception，转 false 由调用方定性。 */
        int dev = atoi(device_id);
        try {
            if (strcmp(provider, "MIGraphXExecutionProvider") == 0) {
                OrtMIGraphXProviderOptions o{};
                o.device_id = dev;
                const char* fp16 = getenv("FLOW_BEV_EP_FP16");
                o.migraphx_fp16_enable =
                    (fp16 && fp16[0] == '1') ? 1 : 0;
                opts.AppendExecutionProvider_MIGraphX(o);
            } else if (strcmp(provider, "ROCMExecutionProvider") == 0) {
                OrtROCMProviderOptions o;
                o.device_id = dev;
                opts.AppendExecutionProvider_ROCM(o);
            } else if (strcmp(provider, "CUDAExecutionProvider") == 0) {
                OrtCUDAProviderOptions o;
                o.device_id = dev;
                opts.AppendExecutionProvider_CUDA(o);
            } else if (strcmp(provider, "DmlExecutionProvider") == 0) {
#if defined(_WIN32)
                opts.AppendExecutionProvider_DML(dev);
#else
                fprintf(stderr, "[bev-onnx] EP %s unavailable: "
                        "DirectML is Windows-only\n", provider);
                return false;
#endif
            } else {
                return false;
            }
            return true;
        } catch (const Ort::Exception& e) {
            fprintf(stderr, "[bev-onnx] EP %s unavailable: %s\n",
                    provider, e.what());
            return false;
        }
    }

    BevOrtHolder(const char* path)
        : env(ORT_LOGGING_LEVEL_WARNING, "flow-bev-onnx"),
          session(nullptr) {
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(1);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        /* GPU 后端选择：FLOW_BEV_EP=auto(默认)|cpu|migraphx|
         * rocm|dml|cuda，FLOW_BEV_EP_DEVICE=序号(默认 0)。
         * 显式指定 GPU EP 挂不上 = load 失败（抛异常），绝不
         * 静默落 CPU 冒充 GPU；auto 逐个尝试 GPU EP 并打
         * 日志，最终落点记 active_ep 可查。WSL 无 /dev/kfd，
         * ROCm/MIGraphX 在 WSL 内必然挂不上，auto 会显式
         * 记录后落 CPU，Windows 原生走 DML/ROCm。 */
        const char* ep_env = getenv("FLOW_BEV_EP");
        const char* dev_env = getenv("FLOW_BEV_EP_DEVICE");
        const char* device_id = (dev_env && dev_env[0]) ? dev_env : "0";
        const char* wanted = bev_onnx_ep_provider_name(ep_env);
        if (wanted && !wanted[0]) {
            fprintf(stderr, "[bev-onnx] FLOW_BEV_EP=%s unknown "
                    "(auto|cpu|migraphx|rocm|dml|cuda)\n", ep_env);
            throw Ort::Exception("unknown FLOW_BEV_EP",
                                 ORT_INVALID_ARGUMENT);
        }
        if (wanted) {
            if (strcmp(wanted, "CPUExecutionProvider") != 0 &&
                !try_append_ep(opts, wanted, device_id)) {
                throw Ort::Exception(
                    "requested FLOW_BEV_EP unavailable",
                    ORT_FAIL);
            }
            active_ep = wanted;
        } else {
            static const char* kAuto[] = {
                "MIGraphXExecutionProvider", "ROCMExecutionProvider",
                "DmlExecutionProvider", "CUDAExecutionProvider"};
            active_ep = "CPUExecutionProvider";
            for (const char* p : kAuto) {
                if (try_append_ep(opts, p, device_id)) {
                    active_ep = p;
                    break;
                }
            }
            fprintf(stderr, "[bev-onnx] EP auto -> %s\n",
                    active_ep.c_str());
        }
        session = Ort::Session(env, path, opts);
    }
};
}  /* namespace */

/* 上限检查 + 把 shape 归入描述。rank 越界/元素类型非 float 返回非 0。 */
static int capture_desc(BevOnnxTensorDesc* d, const std::vector<int64_t>& shape,
                        int elem_type) {
    if (shape.empty() || (int)shape.size() > BEV_ONNX_MAX_RANK) {
        fprintf(stderr, "[bev-onnx] rank %zu 不在 1..%d\n",
                shape.size(), BEV_ONNX_MAX_RANK);
        return -1;
    }
    if (elem_type != BEV_ONNX_ELEM_FLOAT) {
        fprintf(stderr, "[bev-onnx] 仅支持 float32 张量 (type=%d)\n", elem_type);
        return -1;
    }
    memset(d, 0, sizeof(*d));
    d->rank  = (int32_t)shape.size();
    d->elems = 1;
    for (size_t i = 0; i < shape.size(); ++i) {
        d->shape[i] = shape[i];
        /* R10 维度合法性：0 维/小于 -1 的动态标记是损坏图，
         * elems 乘法设帽防溢出（预分配上界不得回绕成小值）。 */
        if (shape[i] == 0 || shape[i] < -1) {
            fprintf(stderr, "[bev-onnx] 非法维度 %lld\n",
                    (long long)shape[i]);
            return -1;
        }
        /* 动态维（-1）按 1 估，用于预分配；节点契约另行对账。 */
        if (shape[i] > 0) {
            if (d->elems > (int64_t)64 * 1024 * 1024 / shape[i]) {
                fprintf(stderr, "[bev-onnx] elems 超上限\n");
                return -1;
            }
            d->elems *= shape[i];
        }
    }
    d->elem_type = elem_type;
    return 0;
}

extern "C" int bev_onnx_backend_load(BevOnnxBackend* b, const char* path) {
    if (!b || !path) return -1;
    memset(b, 0, sizeof(*b));

    try {
        auto h = std::make_unique<BevOrtHolder>(path);

        size_t n_in  = h->session.GetInputCount();
        size_t n_out = h->session.GetOutputCount();
        if (n_in == 0 || n_out == 0 ||
            n_in > BEV_ONNX_MAX_IN || n_out > BEV_ONNX_MAX_OUT) {
            fprintf(stderr, "[bev-onnx] %s: 输入/输出路数超上限 "
                    "(in=%zu/%d out=%zu/%d)\n",
                    path, n_in, BEV_ONNX_MAX_IN, n_out, BEV_ONNX_MAX_OUT);
            return -1;
        }

        Ort::AllocatorWithDefaultOptions alloc;
        for (size_t i = 0; i < n_in; ++i) {
            Ort::AllocatedStringPtr nm = h->session.GetInputNameAllocated(i, alloc);
            h->in_names.emplace_back(nm.get());
            /* 保活临时 TypeInfo（见文件头踩坑） */
            Ort::TypeInfo tti   = h->session.GetInputTypeInfo(i);
            auto ti             = tti.GetTensorTypeAndShapeInfo();
            std::vector<int64_t> shape = ti.GetShape();
            if (capture_desc(&b->in_desc[i], shape,
                             (int)ti.GetElementType()) != 0) {
                return -1;
            }
        }
        for (size_t i = 0; i < n_out; ++i) {
            Ort::AllocatedStringPtr nm = h->session.GetOutputNameAllocated(i, alloc);
            h->out_names.emplace_back(nm.get());
            Ort::TypeInfo tti   = h->session.GetOutputTypeInfo(i);
            auto ti             = tti.GetTensorTypeAndShapeInfo();
            std::vector<int64_t> shape = ti.GetShape();
            if (capture_desc(&b->out_desc[i], shape,
                             (int)ti.GetElementType()) != 0) {
                return -1;
            }
        }

        BevOrtHolder* raw = h.release();
        b->session = raw;
        b->env     = &raw->env;
        b->n_in    = (int)n_in;
        b->n_out   = (int)n_out;
        b->loaded  = 1;
        snprintf(b->active_ep, sizeof(b->active_ep), "%s",
                 raw->active_ep.c_str());
        fprintf(stderr, "[bev-onnx] loaded %s EP=%s\n",
                path, b->active_ep);
        return 0;
    } catch (const Ort::Exception& e) {
        fprintf(stderr, "[bev-onnx] load %s failed: %s\n", path, e.what());
        return -1;
    } catch (...) {
        fprintf(stderr, "[bev-onnx] load %s failed: unknown\n", path);
        return -1;
    }
}

extern "C" int bev_onnx_backend_forward(const BevOnnxBackend* b,
                                        const float* const* inputs,
                                        const size_t* in_caps,
                                        const int64_t* const* in_shapes,
                                        const int* in_ranks,
                                        float* const* out_seq,
                                        const size_t* out_caps) {
    if (!b || !b->loaded || !b->session || !inputs || !out_seq ||
        !in_caps || !out_caps) return 0;
    /* R11 desc 合法性：手工拼/损坏 backend 的路数不许越
     * 数组读 desc（load 期已验，forward 纵深）。 */
    if (b->n_in <= 0 || b->n_in > BEV_ONNX_MAX_IN ||
        b->n_out <= 0 || b->n_out > BEV_ONNX_MAX_OUT) return 0;
    BevOrtHolder* h = static_cast<BevOrtHolder*>(b->session);

    try {
        Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(
            OrtArenaAllocator, OrtMemTypeDefault);

        std::vector<Ort::Value> in_tensors;
        in_tensors.reserve((size_t)b->n_in);
        std::vector<const char*> in_names;  in_names.reserve((size_t)b->n_in);
        std::vector<const char*> out_names; out_names.reserve((size_t)b->n_out);

        for (int i = 0; i < b->n_in; ++i) {
            const BevOnnxTensorDesc& d = b->in_desc[i];
            if (!inputs[i]) return 0;
            /* R10 调用方 shape 须与图 desc 对账：rank 一致、
             * 每维 >0、静态维精确相等（动态维任意正值）。
             * 旧口径只重算 elems，错形状喂给 ORT 靠异常兜底，
             * 且 out_names 误在输入循环里按 i 取（n_in>n_out
             * 时越界读 out_names）。 */
            int      rank = in_ranks ? in_ranks[i] : (int)d.rank;
            if (rank != (int)d.rank) return 0;
            if (rank <= 0 || rank > BEV_ONNX_MAX_RANK) return 0;
            if (d.elem_type != BEV_ONNX_ELEM_FLOAT) return 0;
            int64_t  elems = 1;
            std::unique_ptr<int64_t[]> shape;
            const int64_t* sptr = d.shape;
            if (in_shapes) {
                if (!in_shapes[i]) return 0;
                shape.reset(new int64_t[rank]);
                for (int r = 0; r < rank; ++r) {
                    shape[r] = in_shapes[i][r];
                    if (shape[r] <= 0) return 0;
                    /* R11 动态维只认 -1：-2 等损坏 desc 不许
                     * 当任意正值放行。 */
                    if (d.shape[r] == 0 || d.shape[r] < -1) return 0;
                    if (d.shape[r] > 0 && shape[r] != d.shape[r])
                        return 0;
                    if (elems > (int64_t)64 * 1024 * 1024 / shape[r])
                        return 0;
                    elems *= shape[r];
                }
                sptr = shape.get();
            } else {
                for (int r = 0; r < rank; ++r) {
                    if (d.shape[r] <= 0) return 0; /* 动态维须调用方给 shape */
                    if (elems > (int64_t)64 * 1024 * 1024 / d.shape[r])
                        return 0;
                    elems *= d.shape[r];
                }
            }
            /* R11 输入容量门：喂入元素数超调用方缓冲容量
             * 在 CreateTensor 读缓冲前拒绝。 */
            if ((uint64_t)elems > (uint64_t)in_caps[i]) return 0;
            /* R12 输入有限性：与原生 CNN 同口径，特征面
             * NaN/Inf 在 CreateTensor 前整帧拒绝，不靠
             * 模型传播语义（sigmoid 饱和未必传播）。 */
            if (!perception_floats_finite(inputs[i],
                                          (size_t)elems))
                return 0;
            in_tensors.emplace_back(Ort::Value::CreateTensor<float>(
                mem, const_cast<float*>(inputs[i]), (size_t)elems,
                sptr, rank));
            in_names.push_back(h->in_names[i].c_str());
        }
        for (int i = 0; i < b->n_out; ++i) {
            if (!out_seq[i]) return 0;
            out_names.push_back(h->out_names[i].c_str());
        }

        std::vector<Ort::Value> outs = h->session.Run(
            Ort::RunOptions{nullptr}, in_names.data(), in_tensors.data(),
            (size_t)b->n_in, out_names.data(), (size_t)b->n_out);

        if (outs.size() != (size_t)b->n_out) return 0;
        /* R11 两遍：全部输出验完才拷贝，任一路失败不留
         * 半成品缓冲给调用方误读。 */
        const float* out_data[BEV_ONNX_MAX_OUT] = {};
        size_t out_elems[BEV_ONNX_MAX_OUT] = {};
        for (int i = 0; i < b->n_out; ++i) {
            if (!outs[i].IsTensor()) return 0;
            const BevOnnxTensorDesc& d = b->out_desc[i];
            if (d.rank <= 0 || d.rank > BEV_ONNX_MAX_RANK ||
                d.elem_type != BEV_ONNX_ELEM_FLOAT) return 0;
            auto info = outs[i].GetTensorTypeAndShapeInfo();
            std::vector<int64_t> actual = info.GetShape();
            /* R11 实际输出形状逐维对账：rank 一致、静态维
             * 精确相等、动态维（-1）须正值。同元素数异
             * 形状（[2,1,H,W/2] 冒充 [1,1,H,W]）旧口径
             * 只比元素数会按热图错位读。 */
            if ((int)actual.size() != (int)d.rank) return 0;
            int64_t actual_elems = 1;
            for (int r = 0; r < d.rank; ++r) {
                if (actual[r] <= 0) return 0;
                if (d.shape[r] == 0 || d.shape[r] < -1) return 0;
                if (d.shape[r] > 0 && actual[r] != d.shape[r])
                    return 0;
                if (actual_elems >
                    (int64_t)64 * 1024 * 1024 / actual[r])
                    return 0;
                actual_elems *= actual[r];
            }
            const float* data = outs[i].GetTensorData<float>();
            size_t elems = info.GetElementCount();
            /* R11 容量门：实际元素数超调用方容量整帧拒绝
             * 不截断（动态批实际批 >1 时节点单批容量在此
             * 拒绝）；desc 静态时 actual_elems==d.elems 已
             * 由逐维对账保证，动态批以实际为准。 */
            if (!data || elems != (size_t)actual_elems ||
                elems > out_caps[i]) return 0;
            /* R12 输出有限性纵深：拷贝前整段扫，热图
             * decode 门之外通用后端不回非有限缓冲。 */
            if (!perception_floats_finite(data, elems))
                return 0;
            out_data[i] = data;
            out_elems[i] = elems;
        }
        for (int i = 0; i < b->n_out; ++i)
            memcpy(out_seq[i], out_data[i],
                   out_elems[i] * sizeof(float));
        return b->n_out;
    } catch (const Ort::Exception& e) {
        fprintf(stderr, "[bev-onnx] forward failed: %s\n", e.what());
        return 0;
    } catch (...) {
        return 0;
    }
}

extern "C" void bev_onnx_backend_free(BevOnnxBackend* b) {
    if (!b) return;
    if (b->session) {
        delete static_cast<BevOrtHolder*>(b->session);
    }
    memset(b, 0, sizeof(*b));
}

#else  /* !HAVE_ONNXRUNTIME —— 降级：无 BEV 后端 */

extern "C" int bev_onnx_backend_load(BevOnnxBackend* b, const char* path) {
    (void)path;
    if (b) memset(b, 0, sizeof(*b));
    return -1;
}

extern "C" int bev_onnx_backend_forward(const BevOnnxBackend* b,
                                        const float* const* inputs,
                                        const size_t* in_caps,
                                        const int64_t* const* in_shapes,
                                        const int* in_ranks,
                                        float* const* out_seq,
                                        const size_t* out_caps) {
    (void)b; (void)inputs; (void)in_caps; (void)in_shapes;
    (void)in_ranks; (void)out_seq; (void)out_caps;
    return 0;
}

extern "C" void bev_onnx_backend_free(BevOnnxBackend* b) {
    if (b) memset(b, 0, sizeof(*b));
}

#endif /* HAVE_ONNXRUNTIME */