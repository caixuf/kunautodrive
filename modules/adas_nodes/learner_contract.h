/**
 * learner_contract.h — learner 样本契约纯函数（⑯ R6 learner 第一刀）
 *
 * 旧 learner 的 has_* 锁存永不失效：fusion/planning 断流后仍以
 * 20 Hz 把同一帧陈旧特征复制进样本缓冲训练，status 还报正常步数。
 * 本头钉死样本成立条件，learner_node 真调用，定向测试直接覆盖：
 *   - 必填源（fusion/planning）完整字段 + 量程 + 新鲜度；
 *   - 两必填源到达时刻对齐（同一时刻的特征配同一时刻的标签）；
 *   - 可选源（obstacles/control）陈旧即清零特征，不锁存续命；
 *   - 模型维度只认 v1(in=4)/v2(in=16) 且 out=1，中间维度不再
 *     静默截断特征前缀冒充语义对齐。
 * 时间一律调用方传入的墙钟 monotonic 微秒（sim 时钟冻结时新鲜度
 * 仍能判死，与 ⑪/⑬ 同口径），本头不读时钟。
 */
#ifndef LEARNER_CONTRACT_H
#define LEARNER_CONTRACT_H

#include <stdbool.h>
#include <stdint.h>
#include <math.h>

/* 必填源最大年龄：采样 20 Hz、训练 0.5 Hz，1s 已是宽松上界；
 * 超过即断流，陈旧样本不得进缓冲。 */
#define LEARNER_MAX_INPUT_AGE_US 1000000ULL
/* fusion 特征与 planning 标签的到达时刻最大偏差。 */
#define LEARNER_MAX_ALIGN_SKEW_US 500000ULL

static inline bool learner_in_range(double v, double lo, double hi) {
    return isfinite(v) && v >= lo && v <= hi;
}

/* ts==0 表示从未到达；now<ts（时钟回拨/未来戳）判不新鲜。 */
static inline bool learner_fresh(uint64_t now_us, uint64_t ts_us,
                                 uint64_t max_age_us) {
    return ts_us != 0 && now_us >= ts_us && now_us - ts_us <= max_age_us;
}

static inline bool learner_aligned(uint64_t a_us, uint64_t b_us,
                                   uint64_t max_skew_us) {
    if (a_us == 0 || b_us == 0) return false;
    uint64_t skew = a_us >= b_us ? a_us - b_us : b_us - a_us;
    return skew <= max_skew_us;
}

/* fusion 四字段全必填全量程：旧实现任一字段到场就置 has_fusion，
 * 其余字段拿上电零值/陈旧值拼样本。量程与 ⑫ ego 门同族。 */
static inline bool learner_fusion_valid(double v, double y,
                                        double heading, double yaw_rate) {
    return learner_in_range(v, -5.0, 55.0) &&
           learner_in_range(y, -1000.0, 1000.0) &&
           learner_in_range(heading, -12.566370614359172, 12.566370614359172) &&
           learner_in_range(yaw_rate, -3.0, 3.0);
}

/* planning 标签 = target_speed：负速/超物理上限的标签是毒样本。 */
static inline bool learner_label_valid(double target_speed) {
    return learner_in_range(target_speed, 0.0, 55.0);
}

static inline bool learner_obstacle_valid(double x, double y, double vx,
                                          double confidence) {
    return learner_in_range(x, -300.0, 300.0) &&
           learner_in_range(y, -300.0, 300.0) &&
           learner_in_range(vx, -60.0, 60.0) &&
           learner_in_range(confidence, 0.0, 1.0);
}

static inline bool learner_control_valid(double brake) {
    return learner_in_range(brake, 0.0, 1.0);
}

/* 只认特征语义已定义的两种模型形态。 */
static inline bool learner_dims_supported(int in_dim, int out_dim) {
    return out_dim == 1 && (in_dim == 4 || in_dim == 16);
}

#endif /* LEARNER_CONTRACT_H */
