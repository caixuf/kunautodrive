/**
 * safety_arbiter.c — 安全仲裁纯逻辑实现（详见 safety_arbiter.h）
 *
 * 逐行对应 safety_control_node.cpp::arbitrate_control 的语义（含未显式赋值的字段
 * 从 rule_cmd 继承这一点），只把 std::fabs/std::max/std::min 换成 C 的 fabs/fmax/fmin。
 */

#include "safety_arbiter.h"

#include <math.h>
#include <string.h>

int safety_cmd_is_finite(const SafetyArbiterCmd* cmd) {
    return cmd && isfinite(cmd->throttle) && isfinite(cmd->brake) &&
           isfinite(cmd->steer);
}

int safety_cmd_is_valid(const SafetyArbiterCmd* cmd) {
    return safety_cmd_is_finite(cmd) &&
           cmd->throttle >= SAFETY_CMD_THROTTLE_MIN &&
           cmd->throttle <= SAFETY_CMD_THROTTLE_MAX &&
           cmd->brake >= SAFETY_CMD_BRAKE_MIN &&
           cmd->brake <= SAFETY_CMD_BRAKE_MAX &&
           fabs(cmd->steer) <= SAFETY_CMD_STEER_ABS_MAX;
}



void safety_timeout_watchdog_on_message(SafetyTimeoutWatchdog* wd) {
    if (wd) wd->action_sent = 0;
}

void safety_timeout_watchdog_on_recovered(SafetyTimeoutWatchdog* wd) {
    if (wd) wd->action_sent = 0;
}

int safety_timeout_watchdog_poll(SafetyTimeoutWatchdog* wd,
                                 unsigned long long now_us,
                                 unsigned long long last_msg_us,
                                 int state_fresh, double speed,
                                 unsigned long long timeout_us) {
    if (!wd || wd->action_sent) return 0;
    /* 无法证明停稳（状态不新鲜/车速非有限）按运动中 fail-closed；
     * 只有新鲜状态证明 |speed|<=0.5 才豁免超时（停稳正常停发）。 */
    int moving = !state_fresh || !isfinite(speed) || fabs(speed) > 0.5;
    if (!moving || last_msg_us == 0 || now_us < last_msg_us) return 0;
    if (now_us - last_msg_us <= timeout_us) return 0;
    wd->action_sent = 1;
    return 1;
}



SafetyArbiterCmd safety_emergency_stop_cmd(int gear) {
    SafetyArbiterCmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.brake = 1.0;
    cmd.hazard = 1;
    cmd.gear = gear;
    return cmd;
}

int safety_rule_is_stale(unsigned long long now_us,
                         unsigned long long last_rule_us) {
    if (last_rule_us == 0 || now_us < last_rule_us) return 1;
    return (now_us - last_rule_us) >= SAFETY_RULE_STALE_US;
}

SafetyArbiterCmd safety_arbiter_apply_ex(const SafetyArbiterCmd* rule_cmd,
                                         const SafetyArbiterCmd* model_cmd,
                                         int has_fresh_model,
                                         int is_degraded,
                                         double model_conf,
                                         double conf_min,
                                         int* out_intervened) {
    /* 入口有限性门（fail-closed）：规则主干本身不可信（NULL/NaN/Inf）时
     * 没有可回退的基线，出口只能紧急刹——旧行为返回全零=不刹车滑行，
     * 且 clamp 会把 NaN 洗成满左打/油门 0.85。 */
    if (!safety_cmd_is_valid(rule_cmd)) {
        if (out_intervened) *out_intervened = 1;
        return safety_emergency_stop_cmd(rule_cmd ? rule_cmd->gear : 0);
    }
    /* 模型整帧有限性：任一字段 NaN/Inf 整帧拒绝回退规则。
     * 旧行为 steer NaN 时 delta 比较恒假→采纳 NaN，throttle NaN 时
     * fmin(NaN, cap)=cap→油门 0.85，均在此封死。 */
    if (has_fresh_model && model_cmd && !safety_cmd_is_valid(model_cmd)) {
        if (out_intervened) *out_intervened = 1;
        return *rule_cmd;
    }
    if (!has_fresh_model || is_degraded || !model_cmd) {
        if (out_intervened) *out_intervened = 0;
        return *rule_cmd;
    }

    /* 0. 置信度门（方向四）：模型自评不足 → 回退规则主干，算一次干预。
     *    NaN 视为不可判定（拒绝）；conf_min==0 关闭此门（仅旧入口）；
     *    conf_min 非有限/<0/>1 是配置不可信，整帧回退，不得静默关门
     *    （负值曾使 model_conf<conf_min 恒假，置信度门被静默关闭）。 */
    if (!isfinite(conf_min) || conf_min < 0.0 || conf_min > 1.0 ||
        (conf_min > 0.0 && (!isfinite(model_conf) || model_conf < conf_min))) {
        if (out_intervened) *out_intervened = 1;
        return *rule_cmd;
    }

    SafetyArbiterCmd out = *rule_cmd;
    int intervened = 0;

    /* 1. 转向角安全包络：模型偏离规则基线超过 6.9° 判定超限，拒绝模型转向 */
    const double delta_steer = fabs(model_cmd->steer - rule_cmd->steer);
    if (delta_steer > SAFETY_ARBITER_STEER_ENVELOPE_RAD) {
        out.steer = rule_cmd->steer;
        intervened = 1;
    } else {
        out.steer = model_cmd->steer;
    }

    /* 2. 纵向安全仲裁：brake 恒取 max，模型不得取消规则制动——轻刹
     *    （0.04 < 激活阈 0.10）旧实现被模型全油门覆盖（评审亲跑实锤）。 */
    out.brake = fmax(rule_cmd->brake, model_cmd->brake);
    if (rule_cmd->brake > SAFETY_ARBITER_RULE_BRAKE_ACTIVE) {
        out.throttle = 0.0;
        intervened = 1;
    } else if (rule_cmd->brake > 0.0) {
        /* 规则轻刹减速中：油门不得超过规则意图 */
        out.throttle = fmin(model_cmd->throttle, rule_cmd->throttle);
        if (out.throttle != model_cmd->throttle) intervened = 1;
    } else {
        const double max_thr = fmax(rule_cmd->throttle, SAFETY_ARBITER_MODEL_THROTTLE_CAP);
        out.throttle = fmin(model_cmd->throttle, max_thr);
    }

    /* 3. 灯光与档位继承规则安全态 */
    out.turn_signal = (rule_cmd->turn_signal != 0) ? rule_cmd->turn_signal
                                                   : model_cmd->turn_signal;
    out.hazard = (rule_cmd->hazard || model_cmd->hazard) ? 1 : 0;
    out.gear = rule_cmd->gear;

    if (out_intervened) *out_intervened = intervened;
    return out;
}

SafetyArbiterCmd safety_arbiter_apply(const SafetyArbiterCmd* rule_cmd,
                                      const SafetyArbiterCmd* model_cmd,
                                      int has_fresh_model,
                                      int is_degraded,
                                      int* out_intervened) {
    /* 旧入口 = 置信度门关闭，行为与重构前逐位一致。 */
    return safety_arbiter_apply_ex(rule_cmd, model_cmd, has_fresh_model,
                                   is_degraded, 1.0, 0.0, out_intervened);
}
