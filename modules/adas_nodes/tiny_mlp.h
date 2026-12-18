/**
 * tiny_mlp.h — 依赖无关的极小多层感知机 (v3: 支持多隐层)
 *
 * 车端学习闭环 (Stage 2) 的推理内核。刻意保持零外部依赖。
 *
 * 支持架构（通过 hidden_count + hidden_dims[] 表达）：
 *   v1/v2: 单隐层 MLP  in → hidden → out
 *   v3:    多隐层 MLP  in → hidden[0] → hidden[1] → ... → hidden[N-1] → out
 *
 * 权重文件格式 (tools/train/model.txt)，`#` 开头为注释，token 以空白分隔：
 *
 *   # flowengine-tinymlp v3
 *   in <IN>
 *   hidden <HID0> [<HID1> ...]    # 多个值 = 多隐层
 *   out <OUT>
 *   norm_mean   <IN floats>
 *   norm_scale  <IN floats>
 *   out_mean    <OUT floats>
 *   out_scale   <OUT floats>
 *   w1 <HID0*IN floats>           # 隐层 0
 *   b1 <HID0 floats>
 *   w2 <HID1*HID0 floats>        # 隐层 1（仅当 hidden_count > 1）
 *   b2 <HID1 floats>
 *   w3 <HID2*HID1 floats>        # 隐层 2
 *   b3 <HID2 floats>
 *   w4 <HID3*HID2 floats>        # 隐层 3
 *   b4 <HID3 floats>
 *   w_out <OUT*HID{N-1} floats>  # 输出层
 *   b_out <OUT floats>
 *
 * 向后兼容（单隐层）：
 *   hidden 32     → hidden_count=1，等效 v1/v2
 *   w1/b1 = 隐层，w2/b2 = 输出层（v1/v2 格式仍可加载）
 *   hidden_count==1 时 w2 关键字解读为输出层
 */
#ifndef FLOWENGINE_TINY_MLP_H
#define FLOWENGINE_TINY_MLP_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <string.h>
#include <math.h>
#include <ctype.h>

#define TINY_MLP_MAX_HID_LAYERS  4
#define TINY_MLP_MAX_IN     295   /* v3: 59 维/帧 × 5 帧 */
#define TINY_MLP_MAX_HID    256   /* 单层最大隐元数 */
#define TINY_MLP_MAX_OUT    16

typedef struct {
    int   in_dim;
    int   hid_dim;              /* backward compat: hidden_dims[0] */
    int   out_dim;
    float norm_mean[TINY_MLP_MAX_IN];
    float norm_scale[TINY_MLP_MAX_IN];
    float out_mean[TINY_MLP_MAX_OUT];
    float out_scale[TINY_MLP_MAX_OUT];
    float w1[TINY_MLP_MAX_HID * TINY_MLP_MAX_IN];    /* 隐层 0 [hid0][in] */
    float b1[TINY_MLP_MAX_HID];
    float w2[TINY_MLP_MAX_HID * TINY_MLP_MAX_HID];   /* 隐层 1 [hid1][hid0] */
    float b2[TINY_MLP_MAX_HID];
    float w_out[TINY_MLP_MAX_OUT * TINY_MLP_MAX_HID]; /* 输出层 [out][last_hid] */
    float b_out[TINY_MLP_MAX_OUT];
    int   loaded;
    /* v3 扩展 */
    int   hidden_count;          /* 隐层层数 (1..4)。1=单隐层(v1/v2) */
    int   hidden_dims[TINY_MLP_MAX_HID_LAYERS];
    float w3[TINY_MLP_MAX_HID * TINY_MLP_MAX_HID];   /* 隐层 2 */
    float b3[TINY_MLP_MAX_HID];
    float w4[TINY_MLP_MAX_HID * TINY_MLP_MAX_HID];   /* 隐层 3 */
    float b4[TINY_MLP_MAX_HID];
} TinyMLP;

/* ── 内部：读取 n 个 float 到 dst ──────────────────────────── */

/* 严格读 n 个 float：任一缺失/非有限（nan/inf）即失败返回 -1。
 * 旧实现忽略返回值、缺失零填充、fscanf 接受 nan/inf，截断/毒化模型
 * 也能报 loaded=1（⑯ H4）。成功返回 n。 */
static inline int tiny_mlp__read_floats(FILE* f, float* dst, int n, int cap) {
    if (n < 0 || n > cap) return -1;
    for (int i = 0; i < n; i++) {
        if (fscanf(f, " %f", &dst[i]) != 1) return -1;
        if (!isfinite(dst[i])) return -1;
    }
    return n;
}

/* 全权重有限性检查（save 前门禁 + load 后复核共用）。
 * 只查实际维度范围内的段；维度非法返回 0。 */
static inline int tiny_mlp_weights_finite(const TinyMLP* m) {
    if (!m) return 0;
    if (m->in_dim <= 0 || m->in_dim > TINY_MLP_MAX_IN) return 0;
    if (m->out_dim <= 0 || m->out_dim > TINY_MLP_MAX_OUT) return 0;
    if (m->hidden_count <= 0 || m->hidden_count > TINY_MLP_MAX_HID_LAYERS) return 0;
    for (int i = 0; i < m->in_dim; i++)
        if (!isfinite(m->norm_mean[i]) || !isfinite(m->norm_scale[i])) return 0;
    for (int k = 0; k < m->out_dim; k++)
        if (!isfinite(m->out_mean[k]) || !isfinite(m->out_scale[k]) ||
            !isfinite(m->b_out[k])) return 0;
    const float* w_layers[] = { m->w1, m->w2, m->w3, m->w4 };
    const float* b_layers[] = { m->b1, m->b2, m->b3, m->b4 };
    int prev = m->in_dim;
    for (int li = 0; li < m->hidden_count; li++) {
        int hid = m->hidden_dims[li];
        if (hid <= 0 || hid > TINY_MLP_MAX_HID) return 0;
        for (int i = 0; i < hid * prev; i++)
            if (!isfinite(w_layers[li][i])) return 0;
        for (int j = 0; j < hid; j++)
            if (!isfinite(b_layers[li][j])) return 0;
        prev = hid;
    }
    for (int i = 0; i < m->out_dim * prev; i++)
        if (!isfinite(m->w_out[i])) return 0;
    return 1;
}

/* ── 前向推理 ──────────────────────────────────────────────── */

/**
 * 前向计算: y = out_denorm( ... tanh(W2 · tanh(W1 · norm(x) + b1) + b2) ... )
 * 支持 1..4 层隐层。x[in_dim] → y[out_dim]。
 * 返回 out_dim；模型无效时返回 0。
 */
static inline int tiny_mlp_forward(const TinyMLP* m, const float* x, float* y) {
    if (!m || !x || !y) return 0;
    if (m->in_dim <= 0 || m->hidden_count <= 0 || m->out_dim <= 0) return 0;

    /* 标准化并进入隐层 0 输入 */
    float buf[TINY_MLP_MAX_IN], *prev = buf;
    int prev_dim = m->in_dim;
    for (int i = 0; i < m->in_dim && i < TINY_MLP_MAX_IN; i++) {
        float s = m->norm_scale[i] != 0.0f ? m->norm_scale[i] : 1.0f;
        float xn = (x[i] - m->norm_mean[i]) / s;
        /* 防御性钳制：归一化后输入 clamp 到 [-5,5]。
         * 特征缺失/异常（如 type/confidence 的 norm_scale≈1e-6 却 fill 0，
         * (0-1)/1e-6 ≈ -1e6）会让 tanh 饱和 → 输出冻结成常量（"模型变死鸭子"）。
         * ±5 远超 tanh 有效区（tanh(±5)≈±0.9999），钳制不丢信息，只阻断爆炸。 */
        if (xn > 5.0f) xn = 5.0f;
        if (xn < -5.0f) xn = -5.0f;
        prev[i] = xn;
    }

    /* 逐隐层计算（最多 TINY_MLP_MAX_HID_LAYERS 层） */
    float h[TINY_MLP_MAX_HID];
    const float* w_layers[] = { m->w1, m->w2, m->w3, m->w4 };
    const float* b_layers[] = { m->b1, m->b2, m->b3, m->b4 };
    int nl = m->hidden_count > TINY_MLP_MAX_HID_LAYERS ? TINY_MLP_MAX_HID_LAYERS : m->hidden_count;

    for (int layer = 0; layer < nl; layer++) {
        int hid = m->hidden_dims[layer];
        if (hid <= 0 || hid > TINY_MLP_MAX_HID) break;
        if (prev_dim <= 0) break;

        const float* w = w_layers[layer];
        const float* b = b_layers[layer];

        for (int j = 0; j < hid; j++) {
            float acc = b[j];
            for (int i = 0; i < prev_dim; i++) {
                acc += w[j * prev_dim + i] * prev[i];
            }
            h[j] = tanhf(acc);
        }

        /* 准备下一层输入 */
        memcpy(buf, h, hid * sizeof(float));
        prev = buf;
        prev_dim = hid;
    }

    /* 输出层 */
    for (int k = 0; k < m->out_dim; k++) {
        float acc = m->b_out[k];
        for (int j = 0; j < prev_dim; j++) {
            acc += m->w_out[k * prev_dim + j] * (prev ? prev[j] : 0.0f);
        }
        y[k] = acc * m->out_scale[k] + m->out_mean[k];
    }
    return m->out_dim;
}
/* backward compat: 旧 forward 接口，等价于新 forward */
#define tiny_mlp_forward_v1 tiny_mlp_forward

/* ── 从文件加载模型 ─────────────────────────────────────────── */

/**
 * 加载模型权重文件。成功返回 0 并置 m->loaded=1；失败返回 -1。
 *
 * 解析策略：
 *   - `hidden` 字段后跟 1 个值 → hidden_count=1，单隐层
 *   - `hidden` 字段后跟 N 个值 → hidden_count=N
 *   - `w2` 关键字：hidden_count==1 时读作输出层 (w_out)，
 *                  hidden_count>1 时读作隐层 1 (m->w2)
 *   - `w_out` 关键字：始终读作输出层
 */
static inline int tiny_mlp_load(TinyMLP* m, const char* path) {
    if (!m || !path) return -1;
    FILE* f = fopen(path, "r");
    if (!f) return -1;

    memset(m, 0, sizeof(*m));
    /* 默认归一化为恒等 */
    for (int i = 0; i < TINY_MLP_MAX_IN; i++)  m->norm_scale[i] = 1.0f;
    for (int i = 0; i < TINY_MLP_MAX_OUT; i++) m->out_scale[i]  = 1.0f;
    /* v3: default to single hidden if not specified */
    m->hidden_count = 1;
    m->hidden_dims[0] = 0;

    char tok[64];
    int ok = 1;
    /* 段齐全性：必需段缺一即拒绝，不再零填充冒充完整模型（⑯ H4）。
     * norm/out 归一化段可缺（恒等默认是既有格式约定）；权重段必需：
     * 每隐层 w/b + 输出层 w/b（单隐层 w2/b2 即输出层）。 */
    int seen_in = 0, seen_hidden = 0, seen_out = 0;
    int seen_w[TINY_MLP_MAX_HID_LAYERS] = {0};
    int seen_b[TINY_MLP_MAX_HID_LAYERS] = {0};
    int seen_w_out = 0, seen_b_out = 0;
    while (ok && fscanf(f, " %63s", tok) == 1) {
        if (tok[0] == '#') {
            int c;
            while ((c = fgetc(f)) != EOF && c != '\n') { }
            continue;
        }
        if (strcmp(tok, "in") == 0) {
            if (fscanf(f, " %d", &m->in_dim) != 1) { ok = 0; break; }
            seen_in = 1;
        } else if (strcmp(tok, "hidden") == 0) {
            /* 读入一个或多个隐层维度 */
            m->hidden_count = 0;
            char line[256];
            if (!fgets(line, sizeof(line), f)) { ok = 0; break; }
            char* p = line;
            int val, nread;
            while (sscanf(p, " %d%n", &val, &nread) == 1) {
                if (m->hidden_count < TINY_MLP_MAX_HID_LAYERS) {
                    m->hidden_dims[m->hidden_count++] = val;
                }
                p += nread;
            }
            if (m->hidden_count > 0) {
                m->hid_dim = m->hidden_dims[0];
                seen_hidden = 1;
            } else { ok = 0; break; }
        } else if (strcmp(tok, "out") == 0) {
            if (fscanf(f, " %d", &m->out_dim) != 1) { ok = 0; break; }
            seen_out = 1;
        } else if (strcmp(tok, "norm_mean") == 0) {
            if (!seen_in || tiny_mlp__read_floats(f, m->norm_mean, m->in_dim, TINY_MLP_MAX_IN) < 0) { ok = 0; break; }
        } else if (strcmp(tok, "norm_scale") == 0) {
            if (!seen_in || tiny_mlp__read_floats(f, m->norm_scale, m->in_dim, TINY_MLP_MAX_IN) < 0) { ok = 0; break; }
        } else if (strcmp(tok, "out_mean") == 0) {
            if (!seen_out || tiny_mlp__read_floats(f, m->out_mean, m->out_dim, TINY_MLP_MAX_OUT) < 0) { ok = 0; break; }
        } else if (strcmp(tok, "out_scale") == 0) {
            if (!seen_out || tiny_mlp__read_floats(f, m->out_scale, m->out_dim, TINY_MLP_MAX_OUT) < 0) { ok = 0; break; }
        } else if (strcmp(tok, "w1") == 0) {
            int n = m->hidden_dims[0] * m->in_dim;
            if (!seen_in || !seen_hidden ||
                tiny_mlp__read_floats(f, m->w1, n, TINY_MLP_MAX_HID * TINY_MLP_MAX_IN) < 0) { ok = 0; break; }
            seen_w[0] = 1;
        } else if (strcmp(tok, "b1") == 0) {
            if (!seen_hidden || tiny_mlp__read_floats(f, m->b1, m->hidden_dims[0], TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
            seen_b[0] = 1;
        } else if (strcmp(tok, "w2") == 0) {
            if (m->hidden_count > 1) {
                /* v3 多隐层: w2 = 隐层 1 */
                int n = m->hidden_dims[1] * m->hidden_dims[0];
                if (tiny_mlp__read_floats(f, m->w2, n, TINY_MLP_MAX_HID * TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
                seen_w[1] = 1;
            } else {
                /* v1/v2 兼容: w2 = 输出层 */
                int n = m->out_dim * m->hid_dim;
                if (!seen_out || !seen_hidden ||
                    tiny_mlp__read_floats(f, m->w_out, n, TINY_MLP_MAX_OUT * TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
                seen_w_out = 1;
            }
        } else if (strcmp(tok, "b2") == 0) {
            if (m->hidden_count > 1) {
                if (tiny_mlp__read_floats(f, m->b2, m->hidden_dims[1], TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
                seen_b[1] = 1;
            } else {
                if (!seen_out || tiny_mlp__read_floats(f, m->b_out, m->out_dim, TINY_MLP_MAX_OUT) < 0) { ok = 0; break; }
                seen_b_out = 1;
            }
        } else if (strcmp(tok, "w3") == 0) {
            if (m->hidden_count < 3) { ok = 0; break; }
            int n = m->hidden_dims[2] * m->hidden_dims[1];
            if (tiny_mlp__read_floats(f, m->w3, n, TINY_MLP_MAX_HID * TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
            seen_w[2] = 1;
        } else if (strcmp(tok, "b3") == 0) {
            if (m->hidden_count < 3 || tiny_mlp__read_floats(f, m->b3, m->hidden_dims[2], TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
            seen_b[2] = 1;
        } else if (strcmp(tok, "w4") == 0) {
            if (m->hidden_count < 4) { ok = 0; break; }
            int n = m->hidden_dims[3] * m->hidden_dims[2];
            if (tiny_mlp__read_floats(f, m->w4, n, TINY_MLP_MAX_HID * TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
            seen_w[3] = 1;
        } else if (strcmp(tok, "b4") == 0) {
            if (m->hidden_count < 4 || tiny_mlp__read_floats(f, m->b4, m->hidden_dims[3], TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
            seen_b[3] = 1;
        } else if (strcmp(tok, "w_out") == 0) {
            if (!seen_hidden || !seen_out || m->hidden_count < 1) { ok = 0; break; }
            int last_hid = m->hidden_dims[m->hidden_count - 1];
            int n = m->out_dim * last_hid;
            if (tiny_mlp__read_floats(f, m->w_out, n, TINY_MLP_MAX_OUT * TINY_MLP_MAX_HID) < 0) { ok = 0; break; }
            seen_w_out = 1;
        } else if (strcmp(tok, "b_out") == 0) {
            if (!seen_out || tiny_mlp__read_floats(f, m->b_out, m->out_dim, TINY_MLP_MAX_OUT) < 0) { ok = 0; break; }
            seen_b_out = 1;
        }
        /* 未知关键字忽略 */
    }
    fclose(f);

    if (!ok || !seen_in || !seen_hidden || !seen_out ||
        !seen_w_out || !seen_b_out ||
        m->in_dim <= 0 || m->in_dim > TINY_MLP_MAX_IN ||
        m->hidden_count <= 0 || m->hidden_count > TINY_MLP_MAX_HID_LAYERS ||
        m->out_dim <= 0 || m->out_dim > TINY_MLP_MAX_OUT) {
        m->loaded = 0;
        return -1;
    }
    for (int li = 0; li < m->hidden_count; li++) {
        if (m->hidden_dims[li] <= 0 || m->hidden_dims[li] > TINY_MLP_MAX_HID ||
            !seen_w[li] || !seen_b[li]) {
            m->loaded = 0;
            return -1;
        }
    }
    if (!tiny_mlp_weights_finite(m)) { m->loaded = 0; return -1; }

    m->loaded = 1;
    return 0;
}

/* ── 保存模型到文件 ─────────────────────────────────────────── */

/**
 * 保存模型权重到文本文件（与 tiny_mlp_load 兼容的格式）。
 * 单隐层模型写入 v1/v2 兼容格式（w2 作为输出层），
 * 多隐层模型写入 v3 格式（w_out）。
 * 成功返回 0，失败返回 -1。
 */
/* 写到已打开的流（⑯ R7）：原子保存 fdopen mkstemp 的 fd 直写，
 * 不再 close 后按路径重开——临时名窗口内可被换成符号链接写穿。 */
static inline int tiny_mlp_save_stream(const TinyMLP* m, FILE* f) {
    if (!m || !f || !m->loaded) return -1;
    if (!tiny_mlp_weights_finite(m)) return -1;

    fprintf(f, "# flowengine-tinymlp v%d\n", m->hidden_count > 1 ? 3 : 1);
    fprintf(f, "in %d\n", m->in_dim);
    fprintf(f, "hidden");
    for (int li = 0; li < m->hidden_count; li++)
        fprintf(f, " %d", m->hidden_dims[li]);
    fprintf(f, "\n");
    fprintf(f, "out %d\n", m->out_dim);

    fprintf(f, "norm_mean");
    for (int i = 0; i < m->in_dim; i++) fprintf(f, " %g", (double)m->norm_mean[i]);
    fprintf(f, "\n");
    fprintf(f, "norm_scale");
    for (int i = 0; i < m->in_dim; i++) fprintf(f, " %g", (double)m->norm_scale[i]);
    fprintf(f, "\n");
    fprintf(f, "out_mean");
    for (int i = 0; i < m->out_dim; i++) fprintf(f, " %g", (double)m->out_mean[i]);
    fprintf(f, "\n");
    fprintf(f, "out_scale");
    for (int i = 0; i < m->out_dim; i++) fprintf(f, " %g", (double)m->out_scale[i]);
    fprintf(f, "\n");

    /* w1/b1 — always layer 0 */
    fprintf(f, "w1");
    for (int j = 0; j < m->hidden_dims[0]; j++)
        for (int i = 0; i < m->in_dim; i++)
            fprintf(f, " %g", (double)m->w1[j * m->in_dim + i]);
    fprintf(f, "\n");
    fprintf(f, "b1");
    for (int j = 0; j < m->hidden_dims[0]; j++) fprintf(f, " %g", (double)m->b1[j]);
    fprintf(f, "\n");

    /* 多隐层: w2/w3/w4 */
    const float* w_arr[] = { m->w2, m->w3, m->w4 };
    const float* b_arr[] = { m->b2, m->b3, m->b4 };
    for (int li = 1; li < m->hidden_count; li++) {
        int pdim = m->hidden_dims[li - 1];
        int cd = m->hidden_dims[li];
        fprintf(f, "w%d", li + 1);
        for (int j = 0; j < cd; j++)
            for (int i = 0; i < pdim; i++)
                fprintf(f, " %g", (double)w_arr[li - 1][j * pdim + i]);
        fprintf(f, "\n");
        fprintf(f, "b%d", li + 1);
        for (int j = 0; j < cd; j++) fprintf(f, " %g", (double)b_arr[li - 1][j]);
        fprintf(f, "\n");
    }

    /* 输出层: w_out/b_out（单隐层时用 w2/b2 标签保持兼容） */
    int last_hid = m->hidden_dims[m->hidden_count - 1];
    if (m->hidden_count <= 1) {
        fprintf(f, "w2");
    } else {
        fprintf(f, "w_out");
    }
    for (int k = 0; k < m->out_dim; k++)
        for (int j = 0; j < last_hid; j++)
            fprintf(f, " %g", (double)m->w_out[k * last_hid + j]);
    fprintf(f, "\n");

    if (m->hidden_count <= 1) {
        fprintf(f, "b2");
    } else {
        fprintf(f, "b_out");
    }
    for (int k = 0; k < m->out_dim; k++) fprintf(f, " %g", (double)m->b_out[k]);
    fprintf(f, "\n");

    if (ferror(f)) return -1;
    if (fflush(f) != 0) return -1;
    return 0;
}

static inline int tiny_mlp_save(const TinyMLP* m, const char* path) {
    if (!m || !path || !m->loaded) return -1;
    /* 有限性门：NaN/Inf 权重拒绝落盘（learner 一条毒标签训成 NaN 模型
     * 一路 save→OTA→inference，⑯ H4）。写错误同样报失败，不假成功。 */
    if (!tiny_mlp_weights_finite(m)) return -1;
    FILE* f = fopen(path, "w");
    if (!f) return -1;
    int rc = tiny_mlp_save_stream(m, f);
    if (fclose(f) != 0) rc = -1;
    return rc;
}

/**
 * 原子保存（⑯ R6 learner save_path 面，R7 fdopen 直写）：同目录
 * mkstemp → fdopen 写流 → fsync → rename → fsync 目录。返回
 * 0 成功；-1 未保存；-2 rename 已提交但目录 fsync 未证耐久。
 * 直写 save_path
 * 跟随符号链接且原地截断，崩溃留半个模型；rename 替换符号链接
 * 本身不跟随目标，读者永远看到完整旧版或完整新版。
 * Windows 无 mkstemp/fsync 目录语义，退化为直写并明说（节点
 * 插件 Windows 包尚未包含 learner，与 PEM retention 同口径）。
 */
static inline int tiny_mlp_save_atomic(const TinyMLP* m, const char* path) {
    if (!m || !path || !path[0] || !m->loaded) return -1;
    if (!tiny_mlp_weights_finite(m)) return -1;
#if defined(_WIN32)
    return tiny_mlp_save(m, path);
#else
    char dir[512];
    const char* slash = strrchr(path, '/');
    if (!slash) {
        snprintf(dir, sizeof(dir), ".");
    } else if (slash == path) {
        snprintf(dir, sizeof(dir), "/");
    } else {
        size_t len = (size_t)(slash - path);
        if (len >= sizeof(dir)) return -1;
        memcpy(dir, path, len);
        dir[len] = '\0';
    }
    char tmp_path[576];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s/.tiny_mlp_XXXXXX", dir) >=
        (int)sizeof(tmp_path))
        return -1;
    int fd = mkstemp(tmp_path);
    if (fd < 0) return -1;
    /* mkstemp 落 0600：异 uid 的 inference/OTA 读者会断（⑯ R7）。
     * 对齐既有 save_path 的 mode，无既有文件用旧直写口径 0644。 */
    {
        struct stat st;
        mode_t mode = (stat(path, &st) == 0 && S_ISREG(st.st_mode))
                          ? (st.st_mode & 0777) : 0644;
        if (fchmod(fd, mode) != 0) {
            close(fd);
            unlink(tmp_path);
            return -1;
        }
    }
    FILE* f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp_path);
        return -1;
    }
    int rc = tiny_mlp_save_stream(m, f);
    if (rc == 0 && fsync(fileno(f)) != 0) rc = -1;
    if (fclose(f) != 0) rc = -1;
    if (rc != 0) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    /* rename 已提交：目录 fsync 失败是「已保存、耐久未证」，
     * 返回 -2 与未保存分账（⑯ R7），调用方不得报假失败锁存。 */
    int dfd = open(dir, O_RDONLY);
    if (dfd < 0) return -2;
    rc = fsync(dfd);
    close(dfd);
    return rc == 0 ? 0 : -2;
#endif
}

/* ── SGD 权重更新 ───────────────────────────────────────────── */

/**
 * 单样本 SGD 更新。
 * 损失: L = 0.5 * ||y_pred - y_true||^2  (反归一化空间 MSE)
 *
 * full_finetune=0: 仅更新输出层 W_out/b_out（保留隐层特征）
 * full_finetune=1: 更新全部参数（全量微调）
 *
 * 返回本步 MSE loss（反归一化）；模型无效时返回 0。
 */
static inline float tiny_mlp_sgd_step(TinyMLP* m, const float* x,
                                       const float* y_true,
                                       float lr, int full_finetune) {
    if (!m || !x || !y_true || !m->loaded) return -1.0f;
    int nl = m->hidden_count;
    if (nl <= 0 || nl > TINY_MLP_MAX_HID_LAYERS) return -1.0f;
    /* acts[0] 容量 TINY_MLP_MAX_HID：in_dim 超出即栈越界（shipped in=115
     * 在界内，in=295 的 v3 模型进来必溢出）。 */
    if (m->in_dim <= 0 || m->in_dim > TINY_MLP_MAX_HID ||
        m->out_dim <= 0 || m->out_dim > TINY_MLP_MAX_OUT) return -1.0f;
    /* 毒样本门：非有限特征/标签/学习率整步拒绝，权重保持不变。
     * 返回 -1 与合法 loss>=0 可区分，调用方须查（旧返回 0 冒充零损失）。 */
    if (!isfinite(lr) || lr < 0.0f) return -1.0f;
    for (int i = 0; i < m->in_dim; i++) if (!isfinite(x[i])) return -1.0f;
    for (int k = 0; k < m->out_dim; k++) if (!isfinite(y_true[k])) return -1.0f;
    if (!tiny_mlp_weights_finite(m)) return -1.0f;

    /* ── 隐层权重/偏置指针数组 ── */
    const float* w_layers[] = { m->w1, m->w2, m->w3, m->w4 };
    float* w_layers_rw[] = { m->w1, m->w2, m->w3, m->w4 };
    float* b_layers_rw[] = { m->b1, m->b2, m->b3, m->b4 };

    /* ── Forward ── */
    float xn[TINY_MLP_MAX_IN];
    for (int i = 0; i < m->in_dim; i++) {
        float s = m->norm_scale[i] != 0.0f ? m->norm_scale[i] : 1.0f;
        xn[i] = (x[i] - m->norm_mean[i]) / s;
    }

    /* 逐层计算并存储激活值用于反向传播 */
    float acts[TINY_MLP_MAX_HID_LAYERS + 1][TINY_MLP_MAX_HID];
    int   act_dims[TINY_MLP_MAX_HID_LAYERS + 1];
    /* acts[0] = 输入 (norm 后) */
    for (int i = 0; i < m->in_dim; i++) acts[0][i] = xn[i];
    act_dims[0] = m->in_dim;

    for (int layer = 0; layer < nl; layer++) {
        int cd = m->hidden_dims[layer];
        int pd = act_dims[layer];
        if (cd <= 0 || cd > TINY_MLP_MAX_HID) break;
        const float* w = w_layers[layer];
        const float* b = b_layers_rw[layer];
        for (int j = 0; j < cd; j++) {
            float acc = b[j];
            for (int i = 0; i < pd; i++)
                acc += w[j * pd + i] * acts[layer][i];
            acts[layer + 1][j] = tanhf(acc);
        }
        act_dims[layer + 1] = cd;
    }

    /* 输出层 */
    int last_hid = act_dims[nl];
    float y_pred[TINY_MLP_MAX_OUT];
    for (int k = 0; k < m->out_dim; k++) {
        float acc = m->b_out[k];
        for (int j = 0; j < last_hid; j++)
            acc += m->w_out[k * last_hid + j] * acts[nl][j];
        y_pred[k] = acc * m->out_scale[k] + m->out_mean[k];
    }

    /* ── MSE Loss ── */
    float loss = 0.0f;
    for (int k = 0; k < m->out_dim; k++) {
        float e = y_pred[k] - y_true[k];
        loss += e * e;
    }
    loss *= 0.5f;

    /* ── Backward ── */
    float delta_out[TINY_MLP_MAX_OUT];
    for (int k = 0; k < m->out_dim; k++) {
        float s = m->out_scale[k] != 0.0f ? m->out_scale[k] : 1.0f;
        delta_out[k] = (y_pred[k] - y_true[k]) * s;
    }

    /* 更新输出层 */
    for (int k = 0; k < m->out_dim; k++) {
        for (int j = 0; j < last_hid; j++)
            m->w_out[k * last_hid + j] -= lr * delta_out[k] * acts[nl][j];
        m->b_out[k] -= lr * delta_out[k];
    }

    if (!full_finetune) return loss;

    /* 反向传播到各隐层 */
    float delta[TINY_MLP_MAX_HID_LAYERS + 1][TINY_MLP_MAX_HID];
    /* delta[nl][j] = sum_k delta_out[k] * w_out[k,j] * (1 - h[j]²) */
    for (int layer = nl - 1; layer >= 0; layer--) {
        int cd = m->hidden_dims[layer];
        int nd = layer < nl - 1 ? m->hidden_dims[layer + 1] : m->out_dim;
        float* w_w = (layer < nl - 1) ? w_layers_rw[layer + 1] : m->w_out;
        int w_stride = (layer < nl - 1) ? act_dims[layer + 1] : last_hid;
        float* d_prev = (layer < nl - 1) ? delta[layer + 1] : delta_out;
        int d_prev_dim = nd;

        for (int j = 0; j < cd; j++) {
            float acc = 0.0f;
            for (int k = 0; k < d_prev_dim; k++)
                acc += d_prev[k] * w_w[k * w_stride + j];
            delta[layer][j] = acc * (1.0f - acts[layer + 1][j] * acts[layer + 1][j]);
        }
    }

    /* 更新各隐层权重 */
    for (int layer = 0; layer < nl; layer++) {
        int cd = m->hidden_dims[layer];
        int pd = act_dims[layer];
        float* w = w_layers_rw[layer];
        float* b = b_layers_rw[layer];
        for (int j = 0; j < cd; j++) {
            for (int i = 0; i < pd; i++)
                w[j * pd + i] -= lr * delta[layer][j] * acts[layer][i];
            b[j] -= lr * delta[layer][j];
        }
    }

    return loss;
}

/* backward compat: sgd_step v1/v2 */
#define tiny_mlp_sgd_step_v1 tiny_mlp_sgd_step

#endif /* FLOWENGINE_TINY_MLP_H */
