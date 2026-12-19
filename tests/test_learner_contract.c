/* learner 契约负例（⑯ R6 learner 第一刀）：新鲜度/对齐/量程/维度。
 * 定向编译运行（未注册 CTest，⑰ 合并波）：
 *   cc -I modules/adas_nodes tests/test_learner_contract.c -lm -o /tmp/t && /tmp/t
 */
#include "learner_contract.h"

#include <math.h>
#include <stdio.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

int main(void) {
    const uint64_t now = 10000000ULL;
    /* 新鲜度：从未到达/未来戳/超龄全判死，边界内放行。 */
    CHECK(!learner_fresh(now, 0, LEARNER_MAX_INPUT_AGE_US));
    CHECK(!learner_fresh(now, now + 1, LEARNER_MAX_INPUT_AGE_US));
    CHECK(!learner_fresh(now, now - LEARNER_MAX_INPUT_AGE_US - 1,
                         LEARNER_MAX_INPUT_AGE_US));
    CHECK(learner_fresh(now, now - LEARNER_MAX_INPUT_AGE_US,
                        LEARNER_MAX_INPUT_AGE_US));
    CHECK(learner_fresh(now, now, LEARNER_MAX_INPUT_AGE_US));
    /* 对齐：任一未到达不对齐，偏差边界。 */
    CHECK(!learner_aligned(0, now, LEARNER_MAX_ALIGN_SKEW_US));
    CHECK(!learner_aligned(now, 0, LEARNER_MAX_ALIGN_SKEW_US));
    CHECK(learner_aligned(now, now - LEARNER_MAX_ALIGN_SKEW_US,
                          LEARNER_MAX_ALIGN_SKEW_US));
    CHECK(!learner_aligned(now, now - LEARNER_MAX_ALIGN_SKEW_US - 1,
                           LEARNER_MAX_ALIGN_SKEW_US));
    /* fusion 量程：NaN/Inf/超物理值拒绝，正常值放行。 */
    CHECK(learner_fusion_valid(10.0, 1.0, 0.1, 0.01));
    CHECK(!learner_fusion_valid(NAN, 1.0, 0.1, 0.01));
    CHECK(!learner_fusion_valid(10.0, INFINITY, 0.1, 0.01));
    CHECK(!learner_fusion_valid(1e308, 1.0, 0.1, 0.01));
    CHECK(!learner_fusion_valid(10.0, 1.0, 100.0, 0.01));
    CHECK(!learner_fusion_valid(10.0, 1.0, 0.1, -50.0));
    /* 标签量程。 */
    CHECK(learner_label_valid(0.0));
    CHECK(learner_label_valid(30.0));
    CHECK(!learner_label_valid(-1.0));
    CHECK(!learner_label_valid(NAN));
    CHECK(!learner_label_valid(1e30));
    /* 障碍/控制量程。 */
    CHECK(learner_obstacle_valid(20.0, 1.0, -2.0, 0.9));
    CHECK(!learner_obstacle_valid(20.0, 1.0, -2.0, 1.5));
    CHECK(!learner_obstacle_valid(NAN, 1.0, -2.0, 0.9));
    CHECK(learner_control_valid(0.0));
    CHECK(learner_control_valid(1.0));
    CHECK(!learner_control_valid(-0.1));
    CHECK(!learner_control_valid(2.0));
    /* 维度：只认 in=4/16,out=1（现网 v3 in=115/out=5 不支持明说）。 */
    CHECK(learner_dims_supported(4, 1));
    CHECK(learner_dims_supported(16, 1));
    CHECK(!learner_dims_supported(8, 1));
    CHECK(!learner_dims_supported(115, 5));
    CHECK(!learner_dims_supported(16, 5));
    CHECK(!learner_dims_supported(0, 1));
    puts("learner contract PASS");
    return 0;
}
