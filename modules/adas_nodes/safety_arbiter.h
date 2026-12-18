#ifndef SAFETY_ARBITER_H
#define SAFETY_ARBITER_H

/**
 * safety_arbiter.h — "规则主干 vs 端到端模型" 控制命令仲裁（纯逻辑）
 *
 * 从 safety_control_node.cpp 抽出，理由与 imu_protocol / perception_points /
 * pwm_map 相同：节点内的纯逻辑只能靠测试副本覆盖，副本漂移时 CI 不报。抽成 .c 后
 * tests/test_adas_nodes_logic.c 直接编同一份实现。
 *
 * 只用普通 C 结构体 —— 节点私有的 ControlCmd（含 std::string mode）留在节点侧做映射，
 * 这样安全关键路径的数据结构不动，行为逐位一致。
 */

#ifdef __cplusplus
extern "C" {
#endif

/** 仲裁输入/输出（只含仲裁关心的字段）。 */
typedef struct {
    double throttle;    /**< [0, 1] */
    double brake;       /**< [0, 1] */
    double steer;       /**< rad，正右负左 */
    int    turn_signal; /**< 0=off, 1=left, 2=right */
    int    hazard;      /**< 0/1 双闪 */
    int    gear;        /**< 档位（透传规则主干） */
} SafetyArbiterCmd;

/** 模型转向偏离规则基线超过该值（rad）→ 拒绝模型转向。 */
#define SAFETY_ARBITER_STEER_ENVELOPE_RAD  0.12
/** 规则制动力超过该值 → 纵向以规则安全制动为准，禁止模型油门。 */
#define SAFETY_ARBITER_RULE_BRAKE_ACTIVE   0.10
/** 规则未制动时，模型油门的上限基准（取 max(rule.throttle, 它)）。 */
#define SAFETY_ARBITER_MODEL_THROTTLE_CAP  0.85
/** 模型命令自评置信度低于该值 → 回退规则主干（"逐步接管"的置信度门）。 */
#define SAFETY_ARBITER_MODEL_CONF_MIN      0.50
/** 规则主干陈旧阈值（us）：距上次 rule cmd >= 该值时模型指令不得裸奔，
 *  出口直接紧急刹（fail-closed）。control 标称 40Hz（25ms），100ms=连丢 4 拍。 */
#define SAFETY_RULE_STALE_US               100000ULL
/** L1 降级限速默认值（m/s）：③ degrade_layer_action 在 L1 时 speed_limit
 *  可能为 0（"不限"哨兵与未写字段同形），⑭ 消费侧以此兜底，禁止 L1 不限速。 */
#define SAFETY_L1_SPEED_LIMIT_MPS          8.0
/** L2 爬行限速默认值（m/s），与 degrade_ladder 的 3.0 口径一致。 */
#define SAFETY_L2_SPEED_LIMIT_MPS          3.0

/** 命令全部数值字段有限（throttle/brake/steer）。NULL → 0。 */
int safety_cmd_is_finite(const SafetyArbiterCmd* cmd);

/** 紧急刹命令：throttle=0、brake=1、steer=0、双闪开。fail-closed 出口统一形态。 */
SafetyArbiterCmd safety_emergency_stop_cmd(int gear);

/**
 * 规则主干是否陈旧：从未收到（last_rule_us==0）或 now-last >= SAFETY_RULE_STALE_US。
 * now < last（时钟回拨/时基误接）同样判陈旧——不可判定即 fail-closed。
 */
int safety_rule_is_stale(unsigned long long now_us, unsigned long long last_rule_us);

/**
 * 降级限速单源解析：输入 ③ degrade_layer_action 的 (level, speed_limit)，
 * 输出 ⑭ 实际执行的速度上限（m/s）；-1 = 不限（仅 L0）。
 * L1 时 action 给 0/非有限 → SAFETY_L1_SPEED_LIMIT_MPS 兜底，禁止"降级不限速"；
 * L2 同理兜底爬行速；L3 → 0。未知等级按 L3 处理（fail-closed）。
 */
/* static inline：control_node 与 safety_control 两个 .so 共用同一份解析，
 * 不依赖链接关系（safety_arbiter.c 只编进 safety_control 与单测）。 */
static inline double safety_degrade_speed_limit(int degrade_level,
                                                double action_speed_limit) {
    switch (degrade_level) {
    case 0:
        return -1.0;
    case 1:
        return (action_speed_limit > 0.0 && action_speed_limit < 1e9)
                   ? action_speed_limit
                   : SAFETY_L1_SPEED_LIMIT_MPS;
    case 2:
        return (action_speed_limit > 0.0 && action_speed_limit < 1e9)
                   ? action_speed_limit
                   : SAFETY_L2_SPEED_LIMIT_MPS;
    default:
        return 0.0; /* L3 与未知等级：停 */
    }
}

/**
 * 仲裁规则主干与模型命令。
 *
 *   1) 无新鲜模型 或 系统降级 → 原样返回 rule_cmd（不算干预）
 *   2) 转向：|model.steer − rule.steer| > 0.12 → 用规则转向并标记干预；否则采纳模型
 *   3) 纵向：rule.brake > 0.10 → 取 max(rule.brake, model.brake)、throttle 归零、标记干预；
 *            否则 throttle = min(model.throttle, max(rule.throttle, 0.85))、brake 采纳模型
 *   4) 灯光/档位：转向灯规则优先、双闪取或、档位透传规则
 *
 * @param rule_cmd         规则主干命令（NULL 或任一字段非有限 → 紧急刹、标记干预；
 *                         模型任一字段非有限 → 整帧拒绝回退规则、标记干预）
 * @param model_cmd        模型命令（NULL 视为无新鲜模型）
 * @param has_fresh_model  模型是否新鲜
 * @param is_degraded      系统是否降级
 * @param out_intervened   输出：是否发生干预（可为 NULL）
 * @return                 仲裁后的命令
 */
SafetyArbiterCmd safety_arbiter_apply(const SafetyArbiterCmd* rule_cmd,
                                      const SafetyArbiterCmd* model_cmd,
                                      int has_fresh_model,
                                      int is_degraded,
                                      int* out_intervened);

/**
 * 带置信度门的仲裁（方向四"逐步接管"）。
 *
 * 在 safety_arbiter_apply 的三条规则之前先判：
 *   model_conf < conf_min（或 NaN）→ 直接返回规则命令并标记干预。
 * 规则主干本身无置信度概念，传 1.0；模型用 inference 的 pred_conf。
 * conf_min <= 0 表示关闭置信度门（等价旧行为）。
 */
SafetyArbiterCmd safety_arbiter_apply_ex(const SafetyArbiterCmd* rule_cmd,
                                         const SafetyArbiterCmd* model_cmd,
                                         int has_fresh_model,
                                         int is_degraded,
                                         double model_conf,
                                         double conf_min,
                                         int* out_intervened);

#ifdef __cplusplus
}
#endif

#endif /* SAFETY_ARBITER_H */
