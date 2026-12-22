/**
 * safety_control_node.cpp — FlowCoro safety gate for control commands
 *
 * Subscribes raw controller output and vehicle state, applies a small safety
 * envelope, then publishes the final control/cmd consumed by flowsim_node.
 */

#include "coroutine_task.h"
#undef LOG_TRACE
#undef LOG_DEBUG
#undef LOG_INFO
#undef LOG_WARN
#undef LOG_ERROR
#undef LOG_FATAL
#include "logger.h"
#include "node_plugin.h"
#include "topic_registry.h"
#include "adas_msgs_gen.h"
#include "perception_fusion_core.h"
#include "safety_pedestrian_guard.h"
#include "degrade_ladder.h"
#include "clock_service.h"
#include "safety_arbiter.h"
#include "health.h"
#include "safety_evidence.h"
#include "safety_fault_injection.h"
#include "clock_service.h"
#include <cjson/cJSON.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <errno.h>
#include <memory>
#include <pthread.h>
#include <string>

namespace {

constexpr uint32_t CONTROL_RAW_TYPE_ID = 0x871712d1u;  /* CONTROLRAW_TYPE_ID (adas_msgs_gen.h) */
constexpr uint32_t CONTROL_CMD_TYPE_ID = 0x2D95C6D2u;  /* CONTROLCMD_TYPE_ID (adas_msgs_gen.h) */
constexpr uint32_t VEHICLE_STATE_TYPE_ID = 0x1C0E5A7Eu;

/* 上游 perception 发布的 ObstacleList 容量。从已包含的 adas_msgs_gen.h →
 * ObstacleList.h 中实际结构体推导，避免与 adas_msgs.h 的 ADAS_MAX_OBSTACLES
 * 冲突（后者会与生成的 ObstacleList 重复定义）。当协议扩容时此常量自动跟随。 */
constexpr int kMaxObs = (int)(sizeof(::ObstacleList::obstacles) / sizeof(::Obstacle));

struct ControlCmd {
    double throttle{0.0};
    double brake{0.0};
    double steer{0.0};
    double speed{0.0};
    double target{0.0};
    double error{0.0};
    std::string mode{"RAW"};
    int    turn_signal{0};   /* 0=off, 1=left, 2=right */
    bool   hazard{false};
    int    gear{GEAR_DRIVE}; /* 档位，从 control_node 透传 */
    /* 方向四：命令自评置信度。规则主干=1.0；模型=inference pred_conf。
     * 旧版 ControlRaw 没有该字段（反序列化后为 0），这里默认 1.0 以兼容
     * 未升级的文本路径；二进制路径会显式覆盖。 */
    double confidence{1.0};
};

struct VehicleState {
    double x{0.0};
    double y{0.0};
    double z{0.0};
    double speed{0.0};
    double heading{0.0};
    double obs_x[kMaxObs]{};
    double obs_y[kMaxObs]{};
    double obs_z[kMaxObs]{};
    double obs_v[kMaxObs]{};
    double obs_vy[kMaxObs]{};
    bool obs_valid[kMaxObs]{};
    double obs_len[kMaxObs]{};
    double obs_wid[kMaxObs]{};
    double obs_height[kMaxObs]{};
    double obs_heading[kMaxObs]{};
    char obs_type[kMaxObs][16]{};   /* "car", "pedestrian", "unknown", ... */
    int  ped_index{-1};             /* index of closest same-layer pedestrian obs, -1 if none */
};

struct SafetyParams {
    double max_throttle{0.85};
    double max_brake{1.0};
    double max_steer{0.22};
    double low_speed_steer{0.18};
    double same_lane_tol{2.0};
    double min_gap{6.0};
    double time_headway{1.8};
    double hard_brake_ratio{0.45};
    bool fault_inject_raw_cmd_timeout{false};
    uint64_t fault_inject_after_us{0};
    /* 方向四：模型接管置信度门。低于此值即使影子评估过了也回退规则主干。 */
    double model_conf_min{0.50};
};

struct SafetyContext {
    MessageBus* bus{nullptr};
    Transport* transport{nullptr};
    DiscoveryManager* discovery{nullptr};
    Scheduler* scheduler{nullptr};
    /* TaskBase 包装器（由 EXPORT_COROUTINE_TASK 宏创建） */
    struct safety_control_Wrapper* task_wrapper{nullptr};
    SafetyParams params;
    pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;
    VehicleState latest_state;
    bool has_state{false};
    /* fusion 到达墙钟戳：状态新鲜度按 monotonic 到达时刻判（见
     * safety_arbiter.h 时基口径），陈旧状态不得证明停稳/低速。 */
    std::atomic<uint64_t> state_wall_us{0};
    std::atomic<bool> mrm_active{false};  /* L3-P1：safety/mrm_request.active → 制动下限+双闪 */
    /* TOR/MRM 自动化停驶（safety/mrm_request.automation_stop）：
     * 0=自动化正常，1=驾驶员接管（自动化释放油门/转向），
     * 2=MRM 执行中（制动下限），3=MRM 完成 OFF 保持（全刹锁存，
     * 直到 TOR RESET 回 ACTIVE 才解除——OFF 态不许自动驾驶）。 */
    std::atomic<int> automation_stop{0};
    /* tor mrm_request 到达墙钟戳：曾收到后心跳陈旧（tor 死亡）时
     * automation_stop=0 升级为 MRM 下限；从未收到（无 tor 的 pipeline）
     * 不升级。锁存 1/3 不因陈旧解除。 */
    std::atomic<uint64_t> mrm_wall_us{0};
    /* 机动豁免的独立证据：planning/trajectory 分类（倒车点/大曲率，
     * 与 control 机动分类器同口径）+ 新鲜度。被审查指令自身声明的
     * steer/mode/gear 不再能自授豁免。 */
    /* 单 atomic 打包 (wall_us<<1)|maneuver，防旧 true+新时间戳撕裂读 */
    std::atomic<uint64_t> traj_evidence_packed{0};
    /* 已成功订阅数 + 服务注册标记（⑭ R7）：init 部分失败回滚 /
     * cleanup 退订注销 / re-init 先退旧订以此为准。 */
    int subscribed_count{0};
    bool service_registered{false};
    /* BusQueueBridge（raw 主输入）订阅是否成立（⑭ R8）：初值 0，
     * run() 内桥构造成功才置 1；不成立 health 必须显形，看门狗
     * 制动兜底不等于节点健康。 */
    std::atomic<int> bridge_ok{0};
};

SafetyContext g;

double clamp(double value, double lo, double hi) {
    /* 入口有限性门（parse_control_cmd 整帧拒绝 + apply_safety 前置守卫）
     * 已保证进到这里的数值有限；此处非有限返回 lo 只是纵深防御，
     * 不再是 NaN 的主处理路径（旧实现靠它把 NaN 洗成满左打/不刹车）。 */
    if (!std::isfinite(value)) return lo;
    return std::max(lo, std::min(value, hi));
}

bool scan_double(const char* text, const char* key, double* out) {
    const char* p = std::strstr(text, key);
    if (!p) return false;
    return std::sscanf(p + std::strlen(key), "%lf", out) == 1;
}

std::string scan_mode(const char* text) {
    const char* p = std::strstr(text, "mode=");
    if (!p) return "RAW";
    p += 5;
    char mode[32]{};
    if (std::sscanf(p, "%31s", mode) == 1) return mode;
    return "RAW";
}

/* 入口有限性校验（fail-closed）：任一数值字段 NaN/Inf、文本帧缺
 * throttle/brake/steer 任一字段、档位/转向灯越界 → 整帧拒绝（返回 false），
 * 调用方不得更新仲裁基线、不得刷新超时看门狗。旧实现解析失败产出默认
 * 零指令且刷新计时，畸形流量能喂狗；NaN 则被 clamp 洗成满左打。 */
/* 物理范围整帧校验：有限性之外再查范围（brake=-1、throttle=2、
 * confidence 越界等），与 safety_cmd_is_valid 同口径。 */
bool cmd_fields_in_range(const ControlCmd& cmd) {
    const SafetyArbiterCmd a = {cmd.throttle, cmd.brake, cmd.steer,
                                cmd.turn_signal, cmd.hazard ? 1 : 0, cmd.gear};
    return safety_cmd_is_valid(&a) &&
           std::isfinite(cmd.speed) && cmd.speed >= -50.0 && cmd.speed <= 100.0 &&
           std::isfinite(cmd.target) && cmd.target >= -50.0 && cmd.target <= 100.0 &&
           std::isfinite(cmd.error) && cmd.error >= -100.0 && cmd.error <= 100.0 &&
           std::isfinite(cmd.confidence) &&
           cmd.confidence >= 0.0 && cmd.confidence <= 1.0 &&
           cmd.turn_signal >= 0 && cmd.turn_signal <= 2 &&
           cmd.gear >= -2 && cmd.gear <= 3;
}

bool parse_control_cmd(const Message& msg, ControlCmd* out) {
    ControlCmd cmd;

    /* Try binary deserialization first (serializer path) */
    {
        ControlRaw raw;
        if (ControlRaw_deserialize(&raw, (const uint8_t*)msg.data, msg.data_size) == 0) {
            cmd.throttle = raw.throttle;
            cmd.brake    = raw.brake;
            cmd.steer    = raw.steering;
            cmd.speed    = raw.speed;
            cmd.target   = raw.target;
            cmd.error    = raw.error;
            cmd.mode     = raw.mode;
            cmd.confidence  = raw.confidence;
            cmd.turn_signal = (int)raw.turn_signal;
            cmd.hazard      = raw.hazard;
            cmd.gear        = (int)raw.gear;
            if (!cmd_fields_in_range(cmd)) return false;
            *out = cmd;
            return true;
        }
    }

    /* Fallback: text format parsing（有界拷贝，msg.data 不保证 NUL 结尾） */
    if (msg.data_size == 0) return false;
    std::string text(reinterpret_cast<const char*>(msg.data),
                     std::min<size_t>(msg.data_size, 1024));
    if (!scan_double(text.c_str(), "throttle=", &cmd.throttle) ||
        !scan_double(text.c_str(), "brake=", &cmd.brake) ||
        !scan_double(text.c_str(), "steer=", &cmd.steer)) {
        return false;
    }
    scan_double(text.c_str(), "speed=", &cmd.speed);
    scan_double(text.c_str(), "target=", &cmd.target);
    scan_double(text.c_str(), "error=", &cmd.error);
    double conf = 1.0;
    if (scan_double(text.c_str(), "confidence=", &conf)) cmd.confidence = conf;
    cmd.mode = scan_mode(text.c_str());
    {
        /* 强转前查有限+范围：gear=nan / turn_signal=1e30 的 double→int
         * 强转是 UB（旧实现有限性检查在强转之后），整帧拒绝。 */
        double ts = 0, hz = 0, gv = 0;
        if (scan_double(text.c_str(), "turn_signal=", &ts)) {
            if (!std::isfinite(ts) || ts < 0.0 || ts > 2.0) return false;
            cmd.turn_signal = (int)ts;
        }
        if (scan_double(text.c_str(), "hazard=", &hz)) {
            if (!std::isfinite(hz)) return false;
            cmd.hazard = (hz != 0.0);
        }
        if (scan_double(text.c_str(), "gear=", &gv)) {
            if (!std::isfinite(gv) || gv < -2.0 || gv > 3.0) return false;
            cmd.gear = (int)gv;
        }
    }
    if (!cmd_fields_in_range(cmd)) return false;
    *out = cmd;
    return true;
}

void on_fusion(const Message* msg, void*) {
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    /* 状态内容有效性门：空 {} 不得置 has_state；x/y/v/heading 必填、
     * 有限且在物理量程内（fusion 三个发布点均带全四字段），缺字段/
     * 越界整帧拒绝且不刷新新鲜度——只发 {"v":0} 的流量曾让陈旧位姿
     * 长期"新鲜"，x/y/heading=1e308 有限但不可信同样不得刷活保护面
     * （⑭ R4，与 ⑪⑫「有限+量程」同口径，量程单源见
     * safety_fusion_state_in_range）。z 在场时同查量程。 */
    cJSON* jx = cJSON_GetObjectItemCaseSensitive(root, "x");
    cJSON* jy = cJSON_GetObjectItemCaseSensitive(root, "y");
    cJSON* jv = cJSON_GetObjectItemCaseSensitive(root, "v");
    cJSON* jh = cJSON_GetObjectItemCaseSensitive(root, "heading");
    cJSON* jz = cJSON_GetObjectItemCaseSensitive(root, "z");
    bool ok = cJSON_IsNumber(jx) && cJSON_IsNumber(jy) &&
              cJSON_IsNumber(jv) && cJSON_IsNumber(jh) &&
              (!jz || cJSON_IsNumber(jz)) &&
              safety_fusion_state_in_range(
                  jx->valuedouble, jy->valuedouble, jv->valuedouble,
                  jh->valuedouble, jz != nullptr,
                  jz ? jz->valuedouble : 0.0);
    if (!ok) { cJSON_Delete(root); return; }
    pthread_mutex_lock(&g.state_mutex);
    cJSON* j;
    g.latest_state.speed = jv->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "x")) && cJSON_IsNumber(j))
        g.latest_state.x = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "y")) && cJSON_IsNumber(j))
        g.latest_state.y = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "z")) && cJSON_IsNumber(j))
        g.latest_state.z = j->valuedouble;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "heading")) && cJSON_IsNumber(j))
        g.latest_state.heading = j->valuedouble;
    g.has_state = true;
    pthread_mutex_unlock(&g.state_mutex);
    g.state_wall_us.store(clock_now_monotonic_wall_us());
    cJSON_Delete(root);
}

/* 状态是否新鲜（墙钟到达 <=500ms）。has_state 只表示"曾经收到过"。 */
bool state_is_fresh() {
    return g.has_state &&
           safety_arrival_is_fresh(clock_now_monotonic_wall_us(),
                                   g.state_wall_us.load(), SAFETY_STATE_FRESH_US);
}

/* automation_stop 生效值：含 tor 心跳陈旧升级（见 safety_arbiter.h）。 */
int effective_automation_stop() {
    const uint64_t stamp = g.mrm_wall_us.load();
    const int fresh = safety_arrival_is_fresh(
        clock_now_monotonic_wall_us(), stamp, SAFETY_MRM_FRESH_US);
    return safety_automation_stop_effective(
        g.automation_stop.load(), stamp != 0, fresh);
}

/* L3-P1：tor_manager 的最小风险停车请求（active=true → 制动下限 + 双闪）。
 * automation_stop/takeover/state：TOR 接管与 MRM 完成后自动化真停的
 * 唯一信号源（tor_manager 发布）。旧版 tor 只发 active 时按 active 兜底。 */
void on_mrm_request(const Message* msg, void*) {
    if (!msg) return;
    cJSON* root = cJSON_Parse((const char*)((const uint8_t*)message_bus_message_data(msg)));
    if (!root) return;
    cJSON* a = cJSON_GetObjectItemCaseSensitive(root, "active");
    cJSON* stop = cJSON_GetObjectItemCaseSensitive(root, "automation_stop");
    cJSON* tk = cJSON_GetObjectItemCaseSensitive(root, "takeover");
    cJSON* st = cJSON_GetObjectItemCaseSensitive(root, "state");
    /* tor 形态门（⑭ R3，R4 收紧）：空 {}/垃圾字段/类型错误不是 tor
     * 流量，state/takeover 单独在场也不算（publish_tor 的
     * state+countdown 误路由不得喂活心跳），整帧忽略——不刷心跳、
     * 不动锁存。旧实现任何可解析 JSON 都刷 mrm_wall_us，tor 死后空
     * 消息 >1Hz 即可喂活陈旧升级永不触发。 */
    if (!safety_mrm_message_is_tor_shaped(
            cJSON_IsBool(a), cJSON_IsBool(stop))) {
        cJSON_Delete(root);
        return;
    }
    bool active = cJSON_IsBool(a) && cJSON_IsTrue(a);
    if (cJSON_IsBool(a)) g.mrm_active.store(active);
    /* 锁存转移走纯逻辑：空消息/缺字段/旧版 active=false 不得清 1/3，
     * 解除只认 automation_stop=false + state=ACTIVE。 */
    g.automation_stop.store(safety_automation_stop_next(
        g.automation_stop.load(),
        cJSON_IsBool(stop), cJSON_IsBool(stop) && cJSON_IsTrue(stop),
        cJSON_IsBool(tk) && cJSON_IsTrue(tk),
        cJSON_IsString(st) && std::strcmp(st->valuestring, "OFF") == 0,
        cJSON_IsString(st) && std::strcmp(st->valuestring, "ACTIVE") == 0,
        cJSON_IsBool(a), active));
    g.mrm_wall_us.store(clock_now_monotonic_wall_us());
    cJSON_Delete(root);
}

/* 机动豁免独立证据：planning 轨迹分类与 control 机动分类器同口径
 * （任一点 v<-0.05 或 max|kappa|>0.12）。轨迹无效/含非有限点 → 无证据。
 * 证据只由 planning 通道产生，被审查的 control/model 指令无权自授。 */
void on_trajectory_evidence(const Message* msg, void*) {
    if (!msg || msg->data_size == 0) return;
    Trajectory traj;
    std::memset(&traj, 0, sizeof(traj));
    if (Trajectory_deserialize(&traj,
            (const uint8_t*)message_bus_message_data(msg), msg->data_size) != 0 ||
        !traj.valid || traj.point_count == 0 || traj.point_count > 64) {
        g.traj_evidence_packed.store(
            safety_evidence_pack(0, clock_now_monotonic_wall_us()));
        return;
    }
    bool has_reverse = false;
    double max_kappa = 0.0;
    for (uint32_t i = 0; i < traj.point_count; i++) {
        double k = std::fabs((double)traj.points[i].kappa);
        double v = (double)traj.points[i].v;
        if (!std::isfinite(k) || !std::isfinite(v)) {
            g.traj_evidence_packed.store(
                safety_evidence_pack(0, clock_now_monotonic_wall_us()));
            return;
        }
        if (k > max_kappa) max_kappa = k;
        if (v < SAFETY_MANEUVER_REVERSE_V) has_reverse = true;
    }
    g.traj_evidence_packed.store(safety_evidence_pack(
        (has_reverse || max_kappa > SAFETY_MANEUVER_KAPPA_ABS) ? 1 : 0,
        clock_now_monotonic_wall_us()));
}

void on_perception_obstacles(const Message* msg, void*) {
    if (!msg) return;
    ObstacleList list;
    if (ObstacleList_deserialize(&list, (const uint8_t*)((const uint8_t*)message_bus_message_data(msg)), msg->data_size) != 0)
        return;

    pthread_mutex_lock(&g.state_mutex);
    VehicleState* state = &g.latest_state;
    state->ped_index = -1;
    double best_ped_d2 = 1e18;
    double ch = cos(state->heading), sh = sin(state->heading);
    for (int i = 0; i < kMaxObs; i++) {
        if (i < (int)list.count) {
            const Obstacle* o = &list.obstacles[i];
            state->obs_x[i] = state->x + o->x * ch - o->y * sh;
            state->obs_y[i] = state->y + o->x * sh + o->y * ch;
            state->obs_z[i] = state->z + (double)o->z;
            state->obs_v[i]  = o->vx * ch - o->vy * sh;
            state->obs_vy[i] = o->vx * sh + o->vy * ch;
            state->obs_valid[i] = true;
            const double def_len = (o->type == OBJ_TYPE_VEHICLE) ? 4.6
                : (o->type == OBJ_TYPE_CYCLIST) ? 1.8 : 0.8;
            const double def_wid = (o->type == OBJ_TYPE_VEHICLE) ? 2.0 : 0.8;
            state->obs_len[i] = (o->length > 0.05f) ? (double)o->length : def_len;
            state->obs_wid[i] = (o->width  > 0.05f) ? (double)o->width  : def_wid;
            state->obs_height[i] = (double)o->height;
            state->obs_heading[i] = state->heading + (double)o->heading;
            switch (o->type) {
                case OBJ_TYPE_VEHICLE:      strncpy(state->obs_type[i], "car", sizeof(state->obs_type[i])-1); break;
                case OBJ_TYPE_PEDESTRIAN:   strncpy(state->obs_type[i], "pedestrian", sizeof(state->obs_type[i])-1); break;
                case OBJ_TYPE_CYCLIST:      strncpy(state->obs_type[i], "cyclist", sizeof(state->obs_type[i])-1); break;
                case OBJ_TYPE_CONSTRUCTION: strncpy(state->obs_type[i], "construction", sizeof(state->obs_type[i])-1); break;
                case OBJ_TYPE_SIGN:         strncpy(state->obs_type[i], "sign", sizeof(state->obs_type[i])-1); break;
                default:                    strncpy(state->obs_type[i], "unknown", sizeof(state->obs_type[i])-1); break;
            }
            if (o->type == OBJ_TYPE_PEDESTRIAN && pf_same_elevation_layer((double)o->z, 0.0)) {
                const double d2 = (double)o->x * (double)o->x + (double)o->y * (double)o->y;
                if (state->ped_index < 0 || d2 < best_ped_d2) {
                    best_ped_d2 = d2;
                    state->ped_index = i;
                }
            }
        } else {
            state->obs_valid[i] = false;
            state->obs_x[i] = state->obs_y[i] = state->obs_z[i] = state->obs_v[i] = state->obs_vy[i] = 0.0;
            state->obs_len[i] = state->obs_wid[i] = state->obs_height[i] = state->obs_heading[i] = 0.0;
            state->obs_type[i][0] = '\0';
        }
    }
    pthread_mutex_unlock(&g.state_mutex);
}

double nearest_same_lane_gap(const VehicleState& state, const SafetyParams& params) {
    double best_gap = 1e9;
    /* 方向感知（2026-08-04 掉头返程）：旧实现 dx=obs_x-ego_x 世界 +x 判"前方"，
     * 返程向西时前车在 -x（dx<0）被 skip → 同向 gap 恒 1e9 → 返程跟车失效。
     * 沿车头方向投影 ahead 后前进/返程统一。 */
    const double fwd_x = std::cos(state.heading);
    const double fwd_y = std::sin(state.heading);
    for (int i = 0; i < kMaxObs; ++i) {
        if (!state.obs_valid[i]) continue;
        const double layer_along =
            (state.obs_x[i] - state.x) * fwd_x +
            (state.obs_y[i] - state.y) * fwd_y;
        if (!pf_same_elevation_layer_along(state.obs_z[i], state.z, layer_along)) continue;
        if (std::strcmp(state.obs_type[i], "pedestrian") == 0 ||
            std::strcmp(state.obs_type[i], "construction") == 0) continue;
        const bool is_sign = (std::strcmp(state.obs_type[i], "sign") == 0);
        const bool is_unknown = (std::strcmp(state.obs_type[i], "unknown") == 0) || is_sign;
        if (is_unknown) {
            if (is_sign && (state.obs_z[i] - state.z) >= 2.1) continue;
            if (pf_is_low_ground_curb(state.obs_len[i], state.obs_wid[i], state.obs_height[i])) {
                continue;
            }
            const double obb_gap = pf_obb_forward_space_m(
                state.x, state.y, state.z, state.heading,
                state.obs_x[i], state.obs_y[i], state.obs_z[i],
                state.obs_len[i], state.obs_wid[i], state.obs_height[i], state.obs_heading[i],
                1.15, 2.3);
            if (obb_gap < 1e8 && obb_gap < best_gap) best_gap = obb_gap;
            continue;
        }
        const double ex = state.obs_x[i] - state.x;
        const double ey = state.obs_y[i] - state.y;
        const double lat = std::fabs(-ex * fwd_y + ey * fwd_x);
        if (lat > params.same_lane_tol) continue;
        const double along = ex * fwd_x + ey * fwd_y;
        const double gap = along - (2.3 + 0.5 * std::max(0.2, state.obs_len[i]));
        if (along > 0.0 && gap < best_gap) best_gap = gap;
    }
    return best_gap;
}

double pedestrian_collision_gap(const VehicleState& state) {
    return adas_safety::pedestrian_collision_gap<VehicleState, kMaxObs>(
        state, kSameElevationLayerTolM);
}

double pedestrian_crossing_hold_gap(const VehicleState& state) {
    return adas_safety::pedestrian_crossing_hold_gap<VehicleState, kMaxObs>(
        state, kSameElevationLayerTolM);
}

double min_vehicle_ttc(const VehicleState& state, double* out_dx = nullptr, double* out_dy = nullptr) {
    double best_ttc = 1e9;
    double best_dx = 0.0;
    double best_dy = 0.0;
    /* 方向感知（2026-08-04 掉头返程同向防撞失效）：旧实现用世界 dx=obs_x-ego_x，
     * 返程 ego 向西时前车在 -x（dx<0）被 skip → 同向 TTC 完全失效，返程无防撞。
     * 改为沿车头方向投影 ahead + 沿向速度，前进/返程统一。 */
    const double fwd_x = std::cos(state.heading);
    const double fwd_y = std::sin(state.heading);
    for (int i = 0; i < kMaxObs; ++i) {
        if (!state.obs_valid[i]) continue;
        const double ex = state.obs_x[i] - state.x;
        const double ey = state.obs_y[i] - state.y;
        const double along = ex * fwd_x + ey * fwd_y;      /* 沿车头前方距离 */
        if (!pf_same_elevation_layer_along(state.obs_z[i], state.z, along)) continue;
        if (std::strcmp(state.obs_type[i], "pedestrian") == 0 ||
            std::strcmp(state.obs_type[i], "construction") == 0) continue;
        const bool is_sign = (std::strcmp(state.obs_type[i], "sign") == 0);
        const bool is_unknown = (std::strcmp(state.obs_type[i], "unknown") == 0) || is_sign;
        const double lat = std::fabs(-ex * fwd_y + ey * fwd_x);  /* 横向偏移 */
        if (along < 0.0 || along > 35.0) continue;

        double clearance = 0.0;
        if (is_unknown) {
            if (is_sign && (state.obs_z[i] - state.z) >= 2.1) continue;
            if (pf_is_low_ground_curb(state.obs_len[i], state.obs_wid[i], state.obs_height[i])) {
                continue;
            }
            const double obb_gap = pf_obb_forward_space_m(
                state.x, state.y, state.z, state.heading,
                state.obs_x[i], state.obs_y[i], state.obs_z[i],
                state.obs_len[i], state.obs_wid[i], state.obs_height[i], state.obs_heading[i],
                1.15, 2.5);
            if (obb_gap >= 1e8) continue;
            clearance = obb_gap;
        } else {
            if (lat > 1.65) continue;
            clearance = along - (2.5 + 0.5 * std::max(0.2, state.obs_len[i]));
        }

        const double along_v = state.obs_v[i] * fwd_x + state.obs_vy[i] * fwd_y;
        const double closing = state.speed - along_v;
        if (closing <= 0.4) continue;

        const double ttc = clearance / std::max(0.1, closing);
        if (ttc < best_ttc) {
            best_ttc = ttc;
            best_dx = along;
            best_dy = lat;
        }
    }
    if (out_dx) *out_dx = best_dx;
    if (out_dy) *out_dy = best_dy;
    return best_ttc;
}

/* Phase 5: 对向来车 TTC.
 * 检查相邻对向车道 (2.0 < |dy| ≤ 6.0m) 是否有迎面驶来的车辆。
 * head-on closing speed = ego_speed + |obs_v_along|, 比同向 closing speed 大得多。
 *
 * |dy| 上界 6.0m ≈ 1.5×标准车道宽：只把**相邻车道**的对向车当迎头威胁。
 * 旧逻辑 |dy|>2.0 把对向任意车道都算上，多车道高速上 ego 在 lane3、对向车
 * 在 lane0（横向 10.5m，中间隔两条车道）也触发 → 巡航被压到 0.5~1.0 全刹
 * （2026-07-31 实跑：合并回 lane2 途中遇 2 车道外对向车刹停到 0）。
 *
 * 方向感知（2026-08-04 掉头返程幽灵刹车）：旧实现用世界 obs_v < -2 判"迎面"，
 * 掉头返程 ego 向西（世界 vx<0）时，**同向车**（世界 vx 也 <0）被误判为迎头 →
 * head-on TTC 用 speed+|obs_v| 硬刹 → 不敢超旁边车道同向车。改为沿车头方向
 * 投影沿向速度 along_v：沿向为负（朝 ego 靠近）才算迎头，同向车沿向恒为正。
 */
static constexpr double kOncomingSameLaneLatMax = 2.3;  /* 同车道横向容差（车宽半幅+余量） */
double min_oncoming_ttc(const VehicleState& state, double* out_dx = nullptr) {
    double best_ttc = 1e9;
    double best_dx = 0.0;
    const double fwd_x = std::cos(state.heading);
    const double fwd_y = std::sin(state.heading);
    for (int i = 0; i < kMaxObs; ++i) {
        if (!state.obs_valid[i]) continue;
        const double dx = state.obs_x[i] - state.x;
        const double dy = state.obs_y[i] - state.y;
        const double layer_along = dx * fwd_x + dy * fwd_y;
        if (!pf_same_elevation_layer_along(state.obs_z[i], state.z, layer_along)) continue;
        /* 2026-08-05 同车道头对头修复：只把**同一条车道**、迎面驶来的车当迎头威胁。
         * 旧逻辑 2.0<|dy|≤6.0 把相邻对向车道（间隔 3.5m 的分隔车道）也当迎头 → 掉头
         * 返程（heading≈π 朝西）每次接近东行对向车 head-on TTC 硬刹 = 幽灵刹车。 */
        const double along = dx * fwd_x + dy * fwd_y;
        if (along < 0.0 || along > 60.0) continue;
        const double lat = std::fabs(-dx * fwd_y + dy * fwd_x); /* 横向（车体系投影） */
        if (lat > kOncomingSameLaneLatMax) continue;           /* 只在同车道才算迎头 */
        /* 沿车头方向速度：负 = 朝 ego 驶来（迎头）。同向/静止车沿向恒 ≥ -2，不算迎头 */
        const double along_v = state.obs_v[i] * fwd_x + state.obs_vy[i] * fwd_y;
        if (along_v > -2.0) continue;

        const double closing = state.speed + std::fabs(along_v);
        const double clearance = along - 4.0;  /* 车长余量 */
        const double ttc = clearance / std::max(0.1, closing);
        if (ttc < best_ttc) {
            best_ttc = ttc;
            best_dx = along;
        }
    }
    if (out_dx) *out_dx = best_dx;
    return best_ttc;
}

double nearest_vehicle_lateral_cross_risk(const VehicleState& state, double* out_dx = nullptr, double* out_dy_signed = nullptr) {
    double best = 1e9;
    double best_dx = 0.0;
    double best_dy_signed = 0.0;
    /* 方向感知（2026-08-04 掉头返程）：旧实现用世界 dx 窗口 [-5,12]，返程
     * 时把车后的障碍算进横向穿越风险 → 误刹。改沿车头投影（ahead 窗口 + 横向）。 */
    const double fwd_x = std::cos(state.heading);
    const double fwd_y = std::sin(state.heading);
    for (int i = 0; i < kMaxObs; ++i) {
        if (!state.obs_valid[i]) continue;
        const double ex = state.obs_x[i] - state.x;
        const double ey = state.obs_y[i] - state.y;
        const double along = ex * fwd_x + ey * fwd_y;
        if (!pf_same_elevation_layer_along(state.obs_z[i], state.z, along)) continue;
        const double dy_signed = -ex * fwd_y + ey * fwd_x;
        const double dy = std::fabs(dy_signed);
        if (along < -5.0 || along > 12.0) continue;
        if (dy > 1.9) continue;
        const double metric = std::fabs(along) + 2.0 * dy;
        if (metric < best) {
            best = metric;
            best_dx = along;
            best_dy_signed = dy_signed;
        }
    }
    if (out_dx) *out_dx = best_dx;
    if (out_dy_signed) *out_dy_signed = best_dy_signed;
    return best;
}

struct ArbiterState {
    ControlCmd last_rule_cmd;
    uint64_t   last_rule_cmd_us{0};
    ControlCmd last_model_cmd;
    uint64_t   last_model_cmd_us{0};
    uint32_t   model_accept_count{0};
    uint32_t   model_reject_count{0};
};

/* 规则主干 vs 端到端模型的仲裁：纯逻辑在 safety_arbiter.c（与单测共用同一份实现，
 * 详见该头文件）。节点私有 ControlCmd（含 std::string mode）只在这里做一次映射，
 * 安全关键路径的数据结构保持不变。 */
static ControlCmd arbitrate_control(const ControlCmd& rule_cmd,
                                   const ControlCmd& model_cmd,
                                   bool has_fresh_model,
                                   bool is_degraded,
                                   double model_conf_min,
                                   bool* out_intervened = nullptr) {
    const SafetyArbiterCmd rule_a = {
        rule_cmd.throttle, rule_cmd.brake, rule_cmd.steer,
        rule_cmd.turn_signal, rule_cmd.hazard ? 1 : 0, rule_cmd.gear,
    };
    const SafetyArbiterCmd model_a = {
        model_cmd.throttle, model_cmd.brake, model_cmd.steer,
        model_cmd.turn_signal, model_cmd.hazard ? 1 : 0, model_cmd.gear,
    };

    int intervened = 0;
    /* 方向四：模型命令带自评置信度；低于阈值回退规则主干。规则主干传 1.0。 */
    const SafetyArbiterCmd res = safety_arbiter_apply_ex(
        &rule_a, &model_a, has_fresh_model ? 1 : 0, is_degraded ? 1 : 0,
        (double)model_cmd.confidence, model_conf_min, &intervened);

    ControlCmd out = rule_cmd;          /* speed/target/error 等透传字段 */
    out.throttle    = res.throttle;
    out.brake       = res.brake;
    out.steer       = res.steer;
    out.turn_signal = res.turn_signal;
    out.hazard      = res.hazard != 0;
    out.gear        = res.gear;
    const char* source = has_fresh_model ? "MODEL"
        : (rule_cmd.mode.find("MANUAL") != std::string::npos ? "MANUAL" : "RULE");
    out.mode = intervened ? "ARBITER[OVERRIDE]"
                          : std::string("ARBITER[") + source + "]";
    if (rule_cmd.mode.find("MANEUVER") != std::string::npos) {
        out.mode += "+MANEUVER";
    }

    if (out_intervened) *out_intervened = intervened != 0;
    return out;
}

class SafetyControlTask : public CoroutineTask {
public:
    SafetyControlTask(MessageBus* bus) : CoroutineTask(bus) {}

    void set_params(Transport* transport, const SafetyParams& params) {
        transport_ = transport;
        params_ = params;
    }

protected:
    Task run() override {
        uint32_t cycle = 0;
        /* 到达新鲜度/看门狗按 monotonic 墙钟（时基口径见 safety_arbiter.h）：
         * sim 冻结时逻辑时钟停走不得让陈旧/超时永不触发。 */
        uint64_t last_msg_us = clock_now_monotonic_wall_us();
        const uint64_t run_start_us = last_msg_us;
        bool ever_received_rule = false;  /* 首帧 rule 到达后启动宽限结束 */
        bool startup_grace_warned = false;
        SafetyFaultInjection fault_injection;
        safety_fault_injection_init(&fault_injection,
                                    params_.fault_inject_raw_cmd_timeout,
                                    params_.fault_inject_after_us);
        safety_fault_injection_start(&fault_injection, last_msg_us);
        uint64_t injected_at_us = 0;
        /* 看门狗 latch（⑭ SafetyTimeoutWatchdog，波6对账：含 ③
         * SafetyRawCmdWatchdog 的消息/恢复复位语义，且 moving
         * fail-closed + 启动宽限为超集，单源只留这一套）。 */
        SafetyTimeoutWatchdog timeout_watchdog{0};
        uint64_t last_enforce_wall_us = 0;
        uint64_t last_grace_brake_wall_us = 0;

        /* 常驻订阅桥：替代 when_any_bus_for——该适配器（WhenAnyBusAwaitableT
         * 反复订阅/退订）多次循环后消息与超时 fire 双失效，safety 曾 3 次
         * run 均在启动后 1-3s 永久挂起（control/cmd 断流 → 内置巡航追尾）。
         * 桥订阅生命周期=节点，5ms 轮询取槽，不再依赖事件唤醒。 */
        BusQueueBridge cmd_bridge(bus(), {"control/raw_cmd", "inference/raw_cmd"});
        g.bridge_ok.store(cmd_bridge.ok() ? 1 : 0);
        if (!cmd_bridge.ok()) {
            LOG_ERROR("safety_control",
                      "BusQueueBridge subscribe failed (%d topic(s)); "
                      "raw_cmd main input surface incomplete",
                      cmd_bridge.subscribe_failures());
            health_record_error("safety_control",
                                "raw_cmd bridge subscribe failed");
        }
        ArbiterState arbiter;

        LOG_INFO("safety_control", "safety gate started (bus bridge polling + dynamic arbiter)");
        /* 5ms 轮询节拍走 periodic_tick 绝对网格：工作时间不累积漂移，
         * miss 计数 + 抖动分位见 NodePeriodic。 */
        NodePeriodic periodic{"safety_control", 5000};
        while (!should_stop()) {
            /* L3-P2 看门狗：安全闸门**自身**必须被监控。
             * 此前 supervisor 只覆盖 control/fusion/planning 三个节点 ——
             * safety_control 掉线时没有任何机制发现，而它正是最后一层保护。
             * 名字用 "safety_control_node" 与 reason_for_node 的映射对齐。 */
            /* supervisor 心跳表在本分支是逻辑时钟口径（③ 已切 monotonic，
             * 合并以 ③ 为准）；到达新鲜度判定不走这张表，走墙钟戳。 */
            degrade_supervisor_record_heartbeat("safety_control_node",
                                                (int64_t)(clock_now_monotonic_wall_us() / 1000));
            std::string topic;
            Message msg;
            if (cmd_bridge.try_take_any(&topic, &msg)) {
                uint64_t now_us = clock_now_monotonic_wall_us();
                bool is_rule = (topic == "control/raw_cmd");
                ControlCmd parsed;
                if (!parse_control_cmd(msg, &parsed)) {
                    /* 整帧拒绝：不更新仲裁基线、不刷新看门狗。
                     * rule 帧不可信 → 无可回退基线，出口紧急刹；
                     * model 帧不可信 → 丢弃模型，规则新鲜时等规则拍仲裁，
                     * 规则陈旧时同样紧急刹（模型不得裸奔）。 */
                    LOG_ERROR("safety_control",
                              "invalid %s frame rejected (non-finite/malformed)",
                              is_rule ? "rule" : "model");
                    health_record_error("safety_control", "invalid control frame");
                    if (!is_rule) arbiter.last_model_cmd_us = 0;
                    /* 接管态驾驶员在控：紧急刹不得覆盖驾驶员释放 */
                    if (effective_automation_stop() != 1 &&
                        (is_rule || safety_rule_is_stale(now_us, arbiter.last_rule_cmd_us))) {
                        ControlCmd emergency;
                        emergency.brake = 1.0;
                        emergency.hazard = true;
                        emergency.mode = "INVALID_CMD+SAFE";
                        publish_cmd(emergency, true);
                    }
                    continue;
                }
                if (is_rule) {
                    ever_received_rule = true;
                    arbiter.last_rule_cmd = parsed;
                    arbiter.last_rule_cmd_us = now_us;
                } else {
                    arbiter.last_model_cmd = parsed;
                    arbiter.last_model_cmd_us = now_us;
                    /* 模型指令无条件走仲裁，永不裸奔：
                     * 规则新鲜（<100ms）→ 由规则主拍统一仲裁，避免双倍频率重发；
                     * 规则陈旧 >=100ms（含从未到达，如 cortex 无 control 配置）
                     * → 出口紧急刹，不刷新看门狗，2s 超时仍会升 L3。 */
                    if (!safety_rule_is_stale(now_us, arbiter.last_rule_cmd_us)) {
                        continue;
                    }
                    LOG_ERROR("safety_control",
                              "rule cmd stale >=100ms with model cmd present: emergency brake");
                    health_record_error("safety_control", "rule cmd stale");
                    if (effective_automation_stop() != 1) {
                        ControlCmd emergency;
                        emergency.brake = 1.0;
                        emergency.hazard = true;
                        emergency.mode = "RULE_STALE+SAFE";
                        publish_cmd(emergency, true);
                    }
                    continue;
                }

                if (safety_fault_injection_drop_raw_command(&fault_injection, now_us)) {
                    if (injected_at_us == 0) {
                        injected_at_us = now_us;
                        health_record_error("safety_control",
                                            "fault injection: raw command timeout");
                        publish_fault_evidence(true, injected_at_us, 0,
                                               now_us - last_msg_us);
                        LOG_WARN("safety_control",
                                 "FAULT_INJECTION raw_cmd_timeout active; dropping raw commands");
                    }
                } else {
                    last_msg_us = now_us;
                    safety_timeout_watchdog_on_message(&timeout_watchdog);
                    health_heartbeat("safety_control");

                    bool has_fresh_model = (arbiter.last_model_cmd_us > 0 &&
                                            (now_us - arbiter.last_model_cmd_us) < 250000ULL);
                    /* 降级单源：只读 ③ degrade_layer_action，不再裸读全局字段 */
                    bool is_degraded = (degrade_layer_action().degrade_level > DEGRADE_L0);
                    bool arbiter_intervened = false;
                    /* 出口唯一权威：任何路径都过 arbitrate_control，
                     * 不存在模型原样下发的分支。 */
                    ControlCmd cmd = arbitrate_control(
                        arbiter.last_rule_cmd, arbiter.last_model_cmd,
                        has_fresh_model, is_degraded,
                        g.params.model_conf_min, &arbiter_intervened);

                    VehicleState state;
                    pthread_mutex_lock(&g.state_mutex);
                    state = g.latest_state;
                    pthread_mutex_unlock(&g.state_mutex);
                    /* 陈旧状态按无状态处理：不得证明低速/停稳 */
                    bool has_state = state_is_fresh();
                    bool safety_intervened = apply_safety(cmd, state, has_state);
                    bool final_intervened = arbiter_intervened || safety_intervened;
                    publish_cmd(cmd, final_intervened);
                    /* L3-P0④：控频发周期状态证据（每 20 拍 ≈ 0.5s@40Hz 轮询），
                     * 使正常场景也带安全证据。频率远低于 cmd，不冲击 IPC 带宽。 */
                    if (cycle % 20 == 0) {
                        publish_state_evidence(cmd, final_intervened);
                    }

                    ++cycle;
                    if (final_intervened || cycle % 20 == 1) {
                        LOG_INFO("safety_control", "#%u thr=%.2f brk=%.2f st=%.4f spd=%.1f tgt=%.1f %s [mode=%s]",
                                 cycle, cmd.throttle, cmd.brake, cmd.steer, cmd.speed, cmd.target,
                                 final_intervened ? "INTERVENED" : "pass", cmd.mode.c_str());
                    }
                }
            }

            /* 每个轮询节拍都检查数据超时。故障注入期间 raw_cmd 仍持续抵达
             * 但被故意丢弃，不能把检测藏在“队列为空”的分支里。 */
            uint64_t now_us = clock_now_monotonic_wall_us();
            /* 车已停稳（speed<=0.5）时 raw_cmd 停发属正常行为：
                 * 例如红灯前刹停后 control 不再高频发 cmd。此时心跳缺失
                 * 不应判 L3，否则与 degrade_ladder 的自动恢复形成 MRM 拉锯
                 * （车停稳却反复 降级→恢复→降级）。仅当车仍在运动而 2s 无
                 * cmd 时才视为真实失联 → L3。
                 *
                 * 超时从 1s 提升到 2s（2026-08-03）：与 flowsim 的
                 * CONTROL_STALE_TIMEOUT_US(2s) 保持一致。高负载下消息总线
                 * 丢包率高，1s 超时导致 MRM 拉锯循环：
                 *   车停→L3清除→起步加速→speed>0.5→raw_cmd 1s stale→L3
                 *   →刹车→停稳→3s 恢复→起步→... 无限循环车速恒为 0 */
            double cur_speed = 0.0;
            pthread_mutex_lock(&g.state_mutex);
            cur_speed = g.latest_state.speed;
            pthread_mutex_unlock(&g.state_mutex);
            /* 降级已恢复（level<L3）→ 看门狗重武装，第二次超时照样触发 */
            if (degrade_layer_action().degrade_level < DEGRADE_L3) {
                safety_timeout_watchdog_on_recovered(&timeout_watchdog);
            }
            /* moving fail-closed：状态不新鲜无法证明停稳，按运动中判超时
             * （control+fusion 双死旧实现永不超时）。新鲜停稳才豁免。
             * 启动宽限（⑭ R3）：首帧 rule 未到且在 5s 宽限窗内、又未
             * 证明运动中时，不升 L3——safety 先于 control/fusion 就绪
             * 的启动抖动不得放大成 MRM/OFF 锁存链；宽限有界，到期仍
             * 无首帧照常升 L3，新鲜状态证明运动中立即判。宽限窗内
             * 出口不静默：下方周期制动 hold（R4）。 */
            const bool in_startup_grace = safety_startup_grace_active(
                now_us, run_start_us, ever_received_rule ? 1 : 0,
                state_is_fresh() ? 1 : 0, cur_speed);
            if (in_startup_grace && !startup_grace_warned &&
                now_us - last_msg_us > 2000000ULL) {
                startup_grace_warned = true;
                LOG_WARN("safety_control",
                         "startup grace: no rule cmd yet (%.0fms), "
                         "suppressing L3 until first frame or grace expiry",
                         (double)(now_us - run_start_us) / 1000.0);
            }
            if (!in_startup_grace &&
                safety_timeout_watchdog_poll(&timeout_watchdog, now_us, last_msg_us,
                                             state_is_fresh(), cur_speed,
                                             2000000ULL)) {
                /* 行驶中数据超时 > 2s → L3，并由安全闸门主动下发制动，
                 * 不能只等待一个可能永远不会再来的 raw_cmd。 */
                degrade_set_level_at(DEGRADE_L3, DEGRADE_REASON_HEARTBEAT,
                                     (int64_t)(clock_now_monotonic_wall_us() / 1000));
                health_record_error("safety_control", "raw command timeout");
                ControlCmd emergency_stop;
                emergency_stop.brake = 1.0;
                emergency_stop.hazard = true;
                emergency_stop.mode = "DATA_TIMEOUT+SAFE";
                publish_cmd(emergency_stop, true);
                publish_fault_evidence(fault_injection.activated,
                                       injected_at_us, now_us,
                                       now_us - last_msg_us);
                LOG_ERROR("safety_control",
                          "raw_cmd timeout %.0fms while moving/unknown: L3 emergency stop published",
                          (double)(now_us - last_msg_us) / 1000.0);
            }
            /* 启动宽限周期制动（⑭ R4）：宽限只抑制 L3 升级，不得连
             * 出口一起静默——control 从启动就缺席且无 model 帧时旧
             * 实现最长 5s 无指令。首帧陈旧阈值后每 100ms 下发全刹
             * hold，直到首帧到达或宽限到期（到期看门狗升 L3）。
             * 接管态（1）驾驶员在控不强制；MRM/OFF（2/3）由下方停驶
             * 周期强制按其下限处理，不在此叠加。 */
            if (effective_automation_stop() == 0 &&
                safety_startup_grace_brake_due(
                    now_us, run_start_us, ever_received_rule ? 1 : 0,
                    state_is_fresh() ? 1 : 0, cur_speed,
                    last_grace_brake_wall_us)) {
                if (last_grace_brake_wall_us == 0) {
                    LOG_WARN("safety_control",
                             "startup grace: no rule cmd yet, publishing "
                             "periodic brake hold until first frame");
                }
                last_grace_brake_wall_us = now_us;
                ControlCmd hold;
                hold.throttle = 0.0;
                hold.brake = 1.0;
                hold.steer = 0.0;
                hold.hazard = true;
                hold.mode = "STARTUP_GRACE_HOLD+SAFE";
                publish_cmd(hold, true);
            }
            /* TOR/MRM 停驶的周期强制：apply_safety 只在 raw_cmd 到达时
             * 执行，control 与 tor 双死时出口无新指令。停驶生效（2/3，
             * 含 tor 心跳陈旧升级）且 raw_cmd 已陈旧 >100ms 时，每 100ms
             * 墙钟主动下发制动下限/全刹，不等下一帧。接管态（1）不强制。 */
            {
                const int stop_eff = effective_automation_stop();
                if ((stop_eff == 2 || stop_eff == 3) &&
                    now_us >= last_msg_us && now_us - last_msg_us > 100000ULL &&
                    now_us - last_enforce_wall_us >= 100000ULL) {
                    last_enforce_wall_us = now_us;
                    ControlCmd hold;
                    hold.throttle = 0.0;
                    hold.brake = (stop_eff == 3) ? 1.0 : 0.60;
                    hold.steer = 0.0;
                    hold.hazard = true;
                    hold.mode = (stop_eff == 3) ? "MRM_OFF_HOLD+SAFE"
                                                : "MRM_HOLD+SAFE";
                    publish_cmd(hold, true);
                }
            }
            co_await periodic.tick();  /* 5ms 轮询节拍（消息驱动 → 固定周期） */
        }
        periodic.log_summary();
        g.bridge_ok.store(0);  /* R8：run 退出桥即销毁，health 不得残留绿 */
        LOG_INFO("safety_control", "safety gate stopped");
    }

private:
    bool apply_safety(ControlCmd& cmd, const VehicleState& state, bool has_state) const {
        /* 纵深防御：入口已整帧拒绝非有限帧；万一仍漏到这里，
         * 直接收敛为紧急刹，绝不让 clamp 把 NaN 洗成满左打/不刹车。 */
        if (!std::isfinite(cmd.throttle) || !std::isfinite(cmd.brake) ||
            !std::isfinite(cmd.steer)) {
            cmd.throttle = 0.0;
            cmd.brake = 1.0;
            cmd.steer = 0.0;
            cmd.hazard = true;
            if (cmd.mode.find("SAFE") == std::string::npos) cmd.mode += "+SAFE";
            return true;
        }
        bool changed = false;
        auto set_changed = [&](double& field, double value) {
            if (std::fabs(field - value) > 1e-6) changed = true;
            field = value;
        };

        /* §11.2 降级触发：has_state 是 500ms 新鲜口径（保护面），但 L1
         * 触发须更宽——tor 把任一 degrade>0 当 SYSTEM_FAULT 进 MRM，
         * 负载下 fusion 到达抖动 >500ms 就升 L1 会把瞬时抖动放大成
         * MRM/OFF 永久锁存（r157 场景实测）。融合从未到达或陈旧 >2s
         * 才判丢失升 L1；500ms~2s 窗口内保护面按无状态 fail-closed，
         * 但不升降级。 */
        {
            const uint64_t stamp = g.state_wall_us.load();
            if (!g.has_state ||
                !safety_arrival_is_fresh(clock_now_monotonic_wall_us(), stamp,
                                         2000000ULL)) {
                degrade_set_level(DEGRADE_L1, DEGRADE_REASON_FUSION_TO);
            }
        }

        /* ── 机动窗口（掉头/倒车）──
         * 豁免授权改独立证据：planning 轨迹分类（倒车点/大曲率，与 control
         * 机动分类器同口径）新鲜（<=500ms）且车速 <=4m/s 才成立。
         * 旧实现由被审查指令自身声明（gear==REVERSE || |steer|>0.30 ||
         * mode 含 "MANEUVER"），任何上游发 steer=0.31 即自授豁免绕过
         * gap/TTC/对向/行人全部巡航防护——自授条件全部删除。
         * 无证据时按巡航防护处理（fail-closed），伪机动帧会被 TTC 刹住。 */
        const uint64_t packed = g.traj_evidence_packed.load();
        const bool maneuver = safety_evidence_maneuver(packed) &&
                              safety_arrival_is_fresh(
                                  clock_now_monotonic_wall_us(),
                                  safety_evidence_wall_us(packed),
                                  SAFETY_MANEUVER_EVIDENCE_US) &&
                              has_state && std::isfinite(state.speed) &&
                              std::fabs(state.speed) <= 4.0;

        /* 倒挡时油门为负（flowsim 负油门=倒车驱动），钳位下界随挡位放开 */
        const double thr_lo = (cmd.gear == GEAR_REVERSE) ? -params_.max_throttle : 0.0;
        set_changed(cmd.throttle, clamp(cmd.throttle, thr_lo, params_.max_throttle));
        set_changed(cmd.brake, clamp(cmd.brake, 0.0, params_.max_brake));
        double steer_limit = maneuver ? 0.62
                           : (has_state && state.speed < 3.0) ? params_.low_speed_steer
                                                              : params_.max_steer;
        set_changed(cmd.steer, clamp(cmd.steer, -steer_limit, steer_limit));

        if (has_state && maneuver) {
            /* 硬碰撞保护：沿运动方向 2m 内有障碍才全刹，其余放行。
             * 不复用 min_vehicle_ttc——它无候选时返回 dx=0，会被误判
             * "0m 处有障碍" → 恒全刹（2026-08-03 掉头两次死于此）。
             * 方向性：前进只看前方障碍，倒车只看后方——倒车逃离前方
             * 障碍是 Phase 0 腾挪的合法动作，不得拦截。 */
            const bool backing = (cmd.gear == GEAR_REVERSE);
            for (int i = 0; i < kMaxObs; ++i) {
                if (!state.obs_valid[i]) continue;
                /* 施工区是 planning 生成机动轨迹的边界约束，不是动态碰撞体。
                 * Phase 0 的语义正是从施工前缘倒车腾挪；若把墙体感知点纳入
                 * 倒车硬门，墙在车后 4.8m 内时会永久 brake=1，机动直到 40s
                 * TIMEOUT。真实车辆/行人仍保留双向硬碰撞保护。 */
                if (std::strcmp(state.obs_type[i], "construction") == 0) continue;
                if (pf_3d_obb_safety_hit(
                        state.x, state.y, state.z, state.heading,
                        state.obs_x[i], state.obs_y[i], state.obs_z[i],
                        state.obs_len[i], state.obs_wid[i],
                        state.obs_height[i], state.obs_heading[i],
                        backing)) {
                    set_changed(cmd.throttle, 0.0);
                    set_changed(cmd.brake, 1.0);
                    break;
                }
            }
        }

        if (has_state && !maneuver) {
            double gap = nearest_same_lane_gap(state, params_);
            double safe_gap = params_.min_gap + state.speed * params_.time_headway;
            if (gap < safe_gap && gap < 80.0) {
                double ratio = clamp(gap / safe_gap, 0.0, 1.0);
                double limited_throttle = cmd.throttle * ratio;
                set_changed(cmd.throttle, std::min(cmd.throttle, limited_throttle));
                if (ratio < params_.hard_brake_ratio) {
                    set_changed(cmd.brake, std::max(cmd.brake, 1.0 - ratio));
                }
            }

            /* Near-field vehicle guard: 2026-09-21 升级
             * 1. 制动距离模型：从恒速 TTC 改为基于 v²/(2·a) 的停车距离判断
             *    ——低速时停车距离自然变小，自动松开刹车（无残留刹停）。
             * 2. Hysteresis：safety_vehicle_brake_latched 跨帧保持，进入
             *    制动后直到间隙 > stop_dist + 2m 才释放，避免边界振荡。
             * 3. TTC 仍作为兜底触发条件（避免停车距离模型在低速/感知瞬丢
             *    时漏报）。ego/control 对齐留待 #7 抽纯逻辑后做。 */
            static bool safety_vehicle_brake_latched = false;
            double risk_dx = 0.0;
            double risk_dy = 0.0;
            double ttc = min_vehicle_ttc(state, &risk_dx, &risk_dy);
            /* 停车距离 = v²/(2·a_brake) + τ·v + safety_margin
             * 参数：5 m/s² 满刹（typical dry pavement）+ 0.3s 反应 + 1.5m 余量。
             * engagement 上限 35m 匹配 min_vehicle_ttc 的感知范围。 */
            constexpr double kBrakeDecel = 5.0;
            constexpr double kBrakeTau = 0.3;
            constexpr double kBrakeMargin = 1.5;
            constexpr double kHysteresisGap = 2.0;  /* 释放比触发多这么多 */
            const double stop_dist = state.speed * state.speed / (2.0 * kBrakeDecel)
                                    + kBrakeTau * state.speed + kBrakeMargin;
            const double engage_dist = std::min(stop_dist + 0.5, 35.0);
            const double release_dist = stop_dist + kHysteresisGap;

            /* 无障碍（ttc 巨大）或间隙足够 → 释放 */
            const bool no_obstacle = (ttc > 1e8);
            if (no_obstacle) {
                safety_vehicle_brake_latched = false;
            } else {
                const bool in_brake_zone = safety_vehicle_brake_latched
                    ? (risk_dx < release_dist)
                    : (risk_dx < engage_dist);
                /* TTC 兜底：低速（v<3m/s）时 stop_dist<3m，engage_dist 太小
                 * → TTC 2.5s 兜底确保感知丢帧时不漏报 */
                const bool ttc_trigger = (ttc < 2.5);

                if (in_brake_zone || ttc_trigger) {
                    safety_vehicle_brake_latched = true;
                    set_changed(cmd.throttle, 0.0);
                    if (risk_dx < stop_dist) {
                        /* 已进入停车距离：必须制动，按超出比例 0.45→1.0 ramp */
                        double deficit = clamp((stop_dist - risk_dx) / stop_dist, 0.0, 1.0);
                        double brake_floor = 0.45 + deficit * 0.55;
                        set_changed(cmd.brake, std::max(cmd.brake, brake_floor));
                    } else {
                        /* 停车距离够但间隙紧：温和减速（hysteresis 留出的余量） */
                        set_changed(cmd.brake, std::max(cmd.brake, 0.30));
                    }
                    if (ttc < 1.0 || (risk_dx < 6.5 && risk_dy < 1.9)) {
                        set_changed(cmd.brake, 1.0);
                    }
                    /* §11.2 仅极端高速碰撞风险触发 L2 MRM 降级（低速 cut-in 仅由全刹处理，避免 3s 锁死） */
                    if (ttc < 0.75 && state.speed > 6.0 && risk_dx < 10.0) {
                        degrade_set_level(DEGRADE_L2, DEGRADE_REASON_COLLISION);
                    }
                } else {
                    safety_vehicle_brake_latched = false;
                }
            }

            /* Lateral crossing guard: if another car is near while ego is crossing lanes,
             * suppress steering authority and force stronger braking. */
            double cross_dx = 0.0;
            double cross_dy_signed = 0.0;
            double cross_risk = nearest_vehicle_lateral_cross_risk(state, &cross_dx, &cross_dy_signed);
            const bool crossing_intent = std::fabs(cmd.steer) > 0.08 &&
                                         cmd.mode.find("ROAD_GUARD") == std::string::npos;
            if (crossing_intent && cross_risk < 9.0 && state.speed > 7.0) {
                set_changed(cmd.throttle, 0.0);
                set_changed(cmd.brake, std::max(cmd.brake, 0.65));
                double steer_guard = 0.06;
                const double cross_dy = std::fabs(cross_dy_signed);
                if (std::fabs(cross_dx) < 5.0 && cross_dy < 1.9) {
                    set_changed(cmd.brake, 1.0);
                    steer_guard = 0.03;
                }

                /* 转向安全约束：只在风险车仍在前方时限制转向方向
                 * （防止变道过半后回正方向被错误覆盖——此时风险车已到侧后方，
                 * 自然的回正转向看似"朝向风险车"但实为正确的变道收尾动作）。 */
                if (cross_dx > 0.0) {
                    if (cross_dy_signed < 0.0) {
                        cmd.steer = std::max(cmd.steer, steer_guard);
                    } else {
                        cmd.steer = std::min(cmd.steer, -steer_guard);
                    }
                }
            }

            /* Phase 5: 对向碰撞安全检查。
             * 对向车道来车 (dy>2.0m, vx<-2m/s) 时计算 head-on TTC。
             * closing speed = ego_v + |obs_v|, 比同向大得多, 需要更早刹车。 */
            double oncoming_dx = 0.0;
            double oncoming_ttc = min_oncoming_ttc(state, &oncoming_dx);
            if (oncoming_ttc < 4.0) {
                set_changed(cmd.throttle, 0.0);
                double brake_floor = clamp((4.0 - oncoming_ttc) / 4.0, 0.5, 1.0);
                if (oncoming_dx < 15.0) brake_floor = std::max(brake_floor, 0.85);
                set_changed(cmd.brake, std::max(cmd.brake, brake_floor));
                if (oncoming_ttc < 1.5 || oncoming_dx < 8.0) {
                    set_changed(cmd.brake, 1.0);  /* 紧急制动 */
                }
            }

            double ped_gap = pedestrian_collision_gap(state);
            double ped_stop_gap = adas_safety::pedestrian_stop_gap(state.speed);
            if (ped_gap < ped_stop_gap) {
                double ratio = clamp(ped_gap / ped_stop_gap, 0.0, 1.0);
                set_changed(cmd.throttle, 0.0);
                set_changed(cmd.brake, std::max(cmd.brake, 1.0 - ratio));
                if (ped_gap < ped_stop_gap * 0.55) {
                    set_changed(cmd.brake, 1.0);
                }
            }

            /* Crossing-line hold: do not stop on/near the pedestrian crossing line. */
            double hold_gap = pedestrian_crossing_hold_gap(state);
            double hold_activate = adas_safety::pedestrian_hold_activate_gap(state.speed);
            if (hold_gap < hold_activate) {
                double ratio = clamp(hold_gap / hold_activate, 0.0, 1.0);
                set_changed(cmd.throttle, 0.0);
                set_changed(cmd.brake, std::max(cmd.brake, 1.0 - ratio));
                if (hold_gap < 1.0) {
                    set_changed(cmd.brake, 1.0);
                }
            }

            /* 死锁恢复职责归属 control 节点（SPEED_ZERO_RECOVERY / STUCK_RECOVER）。
             *
             * safety_control 此前有独立的 5s low-speed deadlock recovery，与 control
             * 的 SPEED_ZERO_RECOVERY 同时触发后互相矛盾：control 设 throttle=0.15/brake=0，
             * safety 又覆写为 throttle=0.20/brake=0.30 → ego 既前进又刹车，无法移动。
             * 更严重的是 safety 不订阅红绿灯 topic，红灯停车 5s 后会强制蠕行闯红灯。
             *
             * 职责边界：safety 是纯安全闸门（clamp + 碰撞制动覆写），不发起恢复。
             * control 负责所有死锁恢复（已含 target_speed 检查，红灯时不触发）。 */
        }
        /* degrade_ladder 是全局安全策略的唯一权威。先由本层完成碰撞/TTC
         * 限幅，再在出口处执行 L2/L3，保证上游恢复出新 raw_cmd 时不会绕过
         * 已锁存的最小风险动作。 */
        /* L3-P1 MRM（safety/mrm_request）：tor_manager 请求最小风险停车。
         * 纯安全闸门职责——只做出口制动下限 + 双闪，不改任务意图；纵向减速由
         * control 执行（与本层正交，不碰 degrade_ladder 的单调升级语义）。 */
        if (g.mrm_active.load()) {
            set_changed(cmd.throttle, 0.0);
            set_changed(cmd.brake, std::max(cmd.brake, 0.60));
            cmd.hazard = true;
        }
        /* TOR/MRM 自动化停驶：接管后自动化释放（油门/转向归零、刹车放开
         * 给驾驶员）；MRM 中制动下限；MRM 完成 OFF 全刹锁存，直到 TOR
         * RESET 回 ACTIVE。旧实现接管/OFF 后 control 照常自动驾驶。 */
        const int automation_stop = effective_automation_stop();
        if (automation_stop == 1) {
            set_changed(cmd.throttle, 0.0);
            set_changed(cmd.brake, 0.0);
            set_changed(cmd.steer, 0.0);
        } else if (automation_stop == 2) {
            set_changed(cmd.throttle, 0.0);
            set_changed(cmd.brake, std::max(cmd.brake, 0.60));
            cmd.hazard = true;
        } else if (automation_stop == 3) {
            set_changed(cmd.throttle, 0.0);
            set_changed(cmd.brake, 1.0);
            set_changed(cmd.steer, 0.0);
            cmd.hazard = true;
        }
        /* 降级单源：只读 ③ degrade_layer_action，限速经
         * safety_degrade_speed_limit 解析（L1 的 0 哨兵在此兜底，
         * 禁止"降级不限速"）。control 侧同口径钳 acc_target。 */
        const DegradeAction degrade_action = degrade_layer_action();
        /* 契约：驾驶员接管（1）赢降级制动下限——接管的意义就是自动化
         * 释放，L3 全刹锁存会阻止驾驶员驶离；MRM（2）/OFF 锁存（3）
         * 不是接管，降级下限照常叠加。 */
        if (automation_stop == 1) {
            /* 自动化已释放，不再叠加降级制动 */
        } else if (degrade_action.immediate_stop) {
            set_changed(cmd.throttle, 0.0);
            set_changed(cmd.brake, 1.0);
            set_changed(cmd.steer, 0.0);
            cmd.hazard = true;
        } else if (degrade_action.mrm_stop) {
            set_changed(cmd.throttle, 0.0);
            set_changed(cmd.brake, std::max(cmd.brake, 0.70));
            cmd.hazard = true;
        } else if (degrade_action.degrade_level == DEGRADE_L1 && has_state) {
            const double limit = safety_degrade_speed_limit(
                degrade_action.degrade_level, degrade_action.speed_limit);
            if (limit >= 0.0 && state.speed > limit) {
                set_changed(cmd.throttle, 0.0);
                set_changed(cmd.brake, std::max(cmd.brake, 0.30));
            }
        }

        if (changed && cmd.mode.find("SAFE") == std::string::npos) {
            cmd.mode += "+SAFE";
        }
        return changed;
    }

    void publish_cmd(const ControlCmd& cmd, bool intervened) const {
        /* Binary serialized ControlCmd (serializer path) */
        ::ControlCmd bin;
        bin.seq            = 0;
        bin.gear           = (int8_t)cmd.gear;

        /* NaN/Inf 兜底：clamp 已把 NaN/Inf 收敛到 lo，但 brake 的 lo=0.0 意味着
         * "不刹车"，对制动不安全。发布前再做一次显式 isfinite 复查，任一字段
         * 非有限 → 强制 emergency_stop（brake=1.0, throttle=0.0, steer=0.0）。 */
        if (!std::isfinite(cmd.throttle) || !std::isfinite(cmd.brake) || !std::isfinite(cmd.steer)) {
            bin.throttle       = 0.0f;
            bin.brake          = 1.0f;
            bin.steering       = 0.0f;
            bin.emergency_stop = true;
            fprintf(stderr, "[safety] NaN/Inf in control cmd, forcing emergency stop\n");
        } else {
            bin.throttle       = (float)cmd.throttle;
            bin.brake          = (float)cmd.brake;
            bin.steering       = (float)cmd.steer;
            bin.emergency_stop = cmd.brake > 0.95;
        }
        bin.turn_signal = (uint8_t)cmd.turn_signal;
        bin.hazard      = cmd.hazard;
        /* 方向四：把仲裁后的置信度透传到 control/cmd（否则该 wire 字段是
         * 未初始化栈值，消费者读到随机字节）。 */
        bin.confidence  = (float)cmd.confidence;

        uint8_t buf[32];
        size_t len = sizeof(buf);
        ControlCmd_serialize(&bin, buf, &len);
        /* 无条件发布：QoS depth+drop_oldest 兜底，确保最新指令必达。
         * 原反压跳过（topic_is_full 时丢弃本帧）配合 control/cmd 的 depth=1
         * QoS，会在 dispatch 瞬时抖动时持续跳过 → flowsim 断流 → FSAFE/MRM
         * 永久停车（2026-07-31 复现：safety #61 后 flowsim cb 永停）。 */
        transport_publish(transport_, "control/cmd", buf, (uint32_t)len);

        /* Text format for logging/backward compat */
        char out[320];
        std::snprintf(out, sizeof(out),
                      "throttle=%.2f brake=%.2f steer=%.4f speed=%.1f target=%.1f "
                      "error=%.1f mode=%s safety=%s",
                      cmd.throttle, cmd.brake, cmd.steer, cmd.speed, cmd.target, cmd.error,
                      cmd.mode.c_str(), intervened ? "intervened" : "pass");
        transport_publish(transport_, "control/cmd/text", out,
                          static_cast<uint32_t>(std::strlen(out) + 1));
    }

    void publish_fault_evidence(bool injected, uint64_t injected_at_us,
                                uint64_t detected_at_us,
                                uint64_t last_input_age_us) const {
        const DegradeAction action = degrade_layer_action();
        SafetyEvidence evidence = {
            .fault_id = "raw_cmd_timeout",
            .fault_type = "data_timeout",
            .component = "safety_control",
            .injected = injected,
            .periodic = false,
            .injected_at_us = injected_at_us,
            .detected_at_us = detected_at_us,
            .last_input_age_us = last_input_age_us,
            .action = action,
            .command_throttle = 0.0,
            .command_brake = action.immediate_stop ? 1.0 : 0.0,
            .command_steer = 0.0,
        };
        char* json = safety_evidence_to_json(&evidence);
        if (!json) return;
        transport_publish(transport_, "safety/evidence",
                          reinterpret_cast<const uint8_t*>(json),
                          static_cast<uint32_t>(std::strlen(json) + 1));
        cJSON_free(json);
    }

    /* L3-P0④：周期状态快照证据。每个评估 run 都应携带安全证据 —— 此前
     * safety/evidence 只在故障注入/超时时刻发布，正常场景全程无证据，
     * demo_evaluator 的 safety_evidence_present 恒为 False，"系统负责的那一半"
     * 在报告里是空白。本方法按固定节拍发一条 evidence_type="safety_state" 的
     * 快照（fault.id="none"、injected=false），反映当前 degrade/action 状态，
     * 使任何 run 都有可审计的安全证据；真正的故障证据（periodic=false）语义不变。 */
    void publish_state_evidence(const ControlCmd& cmd, bool intervened) const {
        const DegradeAction action = degrade_layer_action();
        SafetyEvidence evidence = {
            .fault_id = "none",
            .fault_type = "none",
            .component = "safety_control",
            .injected = false,
            .periodic = true,
            .injected_at_us = 0,
            .detected_at_us = 0,
            .last_input_age_us = 0,
            .action = action,
            .command_throttle = cmd.throttle,
            .command_brake = cmd.brake,
            .command_steer = cmd.steer,
        };
        (void)intervened;
        char* json = safety_evidence_to_json(&evidence);
        if (!json) return;
        transport_publish(transport_, "safety/evidence",
                          reinterpret_cast<const uint8_t*>(json),
                          static_cast<uint32_t>(std::strlen(json) + 1));
        cJSON_free(json);
    }

    Transport* transport_;
    SafetyParams params_;
};

/* ── TaskBase 包装器（宏生成） — 必须在 safety_init 前展开 ─────── */
EXPORT_COROUTINE_TASK(SafetyControlTask, safety_control)

const char* s_inputs[] = {"control/raw_cmd", "inference/raw_cmd", TOPIC_FUSION_LOCALIZATION, TOPIC_PERCEPTION_OBSTACLES, TOPIC_SAFETY_MRM, TOPIC_PLANNING_TRAJECTORY, nullptr};
/* control/cmd/text 是 safety 独有的文本镜像（⑭ R5 声明入册）：
 * manual_drive 订阅它做下游仲裁出口存活证明（R6 manual 改发
 * raw 经 safety 出口，镜像缺席/陈旧 manual health 失败）。
 * 旧实现发了不声明，topic 契约门禁看不见这条实际发布面。 */
const char* s_outputs[] = {"control/cmd", "control/cmd/text", "safety/evidence", nullptr};
extern NodePlugin s_plugin;

/* 订阅表单源（⑭ R7）：init 顺序订阅、部分失败回滚、cleanup
 * 退订、re-init 退旧订共用同一张表。raw 主输入走 BusQueueBridge
 * （run() 内构造，订阅失败进 bridge_ok/health），本表是 init
 * 显式订阅面。launcher 对 init 失败节点随即 dlclose，残留回调
 * 指向已卸载 .so 是合并阻断级。 */
static const struct { const char* topic; MessageCallback cb; } kSafetySubs[] = {
    { TOPIC_FUSION_LOCALIZATION, on_fusion },
    { TOPIC_PERCEPTION_OBSTACLES, on_perception_obstacles },
    { TOPIC_SAFETY_MRM,          on_mrm_request },
    { TOPIC_PLANNING_TRAJECTORY, on_trajectory_evidence },
};
static constexpr int kSafetySubCount =
    (int)(sizeof(kSafetySubs) / sizeof(kSafetySubs[0]));

static void safety_unsubscribe_all() {
    while (g.subscribed_count > 0) {
        g.subscribed_count--;
        if (g.transport)
            transport_unsubscribe_ex(g.transport,
                                     kSafetySubs[g.subscribed_count].topic,
                                     kSafetySubs[g.subscribed_count].cb,
                                     nullptr);
    }
    if (g.service_registered && g.bus) {
        message_bus_unregister_service(g.bus, "safety/status");
        g.service_registered = false;
    }
}

int safety_init(MessageBus* bus, Transport* transport, DiscoveryManager* discovery,
                Scheduler* scheduler, const char* params_json) {
    /* re-init：先退旧订/注销旧服务（用旧 transport/bus）。 */
    if (g.subscribed_count > 0 || g.service_registered)
        safety_unsubscribe_all();
    g.bus = bus;
    g.transport = transport;
    g.discovery = discovery;
    g.scheduler = scheduler;
    g.params = SafetyParams{};
    g.has_state = false;
    g.state_wall_us.store(0);
    g.mrm_wall_us.store(0);
    g.automation_stop.store(0);
    g.mrm_active.store(false);
    g.traj_evidence_packed.store(0);
    g.bridge_ok.store(0);  /* R8：桥在 run() 构造，init 不得预置绿 */
    health_init();
    health_register("safety_control",
                    (HealthCapability)(HEALTH_CAP_CONTROL | HEALTH_CAP_SAFETY_CRITICAL));

    if (params_json) {
        cJSON* params = cJSON_Parse(params_json);
        if (params) {
            /* 安全参数范围校验：非法值（Inf/<=0/超物理域）拒绝并保留
             * 默认，点名日志——不得静默关置信度门或使 clamp 上界失效。 */
            auto param_checked = [&](const char* name, double* dst,
                                     double lo_excl, double hi_incl) {
                cJSON* item = cJSON_GetObjectItemCaseSensitive(params, name);
                if (!item) return;
                if (cJSON_IsNumber(item) &&
                    safety_param_in_range(item->valuedouble, lo_excl, hi_incl)) {
                    *dst = item->valuedouble;
                } else {
                    LOG_ERROR("safety_control",
                              "invalid safety param %s rejected, keeping default %.3f",
                              name, *dst);
                }
            };
            param_checked("model_conf_min", &g.params.model_conf_min, 0.0, 1.0);
            param_checked("max_throttle", &g.params.max_throttle, 0.0, 1.0);
            param_checked("max_steer", &g.params.max_steer, 0.0, 1.0);
            param_checked("low_speed_steer", &g.params.low_speed_steer, 0.0, 1.0);
            param_checked("time_headway", &g.params.time_headway, 0.0, 10.0);

            /* 显式 opt-in 的闭环故障注入。默认 pipeline 不包含此对象，量产
             * 配置不会触发；测试配置设 raw_cmd_timeout 后，节点在 after_ms
             * 之后丢弃 raw_cmd，复用真实 2s timeout/L3/制动路径。 */
            cJSON* fault = cJSON_GetObjectItemCaseSensitive(params, "fault_injection");
            if (cJSON_IsObject(fault)) {
                cJSON* type = cJSON_GetObjectItemCaseSensitive(fault, "type");
                cJSON* after = cJSON_GetObjectItemCaseSensitive(fault, "after_ms");
                if (cJSON_IsString(type) &&
                    strcmp(type->valuestring, "raw_cmd_timeout") == 0 &&
                    cJSON_IsNumber(after) && after->valuedouble >= 0.0 &&
                    after->valuedouble <= 600000.0) {
                    g.params.fault_inject_raw_cmd_timeout = true;
                    g.params.fault_inject_after_us =
                        (uint64_t)(after->valuedouble * 1000.0);
                }
            }
            cJSON_Delete(params);
        }
    }

    /* 订阅/广播 rc 全查（⑭ R6）：状态/障碍/MRM/机动证据任一订阅
     * 失败 = 安全包络输入残缺，init 直接失败，不得带病启动。 */
    for (int i = 0; i < kSafetySubCount; i++) {
        if (transport_subscribe(transport, kSafetySubs[i].topic,
                                kSafetySubs[i].cb, nullptr) != 0) {
            LOG_ERROR("safety_control",
                      "subscribe %s failed; refusing to start",
                      kSafetySubs[i].topic);
            safety_unsubscribe_all();  /* 回滚已成功的前序订阅 */
            return -1;
        }
        g.subscribed_count++;
    }
    {
        const struct { const char* topic; uint32_t type_id; } kAdv[] = {
            { "control/cmd",      CONTROL_CMD_TYPE_ID },
            { "control/cmd/text", 0u },
            { "safety/evidence",  0u },
        };
        for (const auto& a : kAdv) {
            if (transport_advertise(transport, a.topic, a.type_id) != 0) {
                LOG_ERROR("safety_control",
                          "advertise %s failed; refusing to start", a.topic);
                safety_unsubscribe_all();
                return -1;
            }
        }
    }

    /* §n: 注册 Req/Reply 服务 — 查询安全状态。rc 全查（⑭ R7）：
     * 服务回调同样是 .so 内代码指针，注册失败/回滚注销与订阅
     * 同口径。 */
    if (message_bus_register_service(bus, "safety/status", [](const Message* req, Message* rep, void*) {
        (void)req;
        char buf[128];
        int n = snprintf(buf, sizeof(buf),
            "{\"speed\":%.1f,\"has_state\":%s}",
            g.latest_state.speed,
            g.has_state ? "true" : "false");
        if (n > 0 && (size_t)n < sizeof(buf) && (size_t)n <= sizeof(rep->data)) {
            memcpy(rep->data, buf, (size_t)n);
            rep->data_size = (uint32_t)n;
        }
    }, nullptr) != 0) {
        LOG_ERROR("safety_control",
                  "register safety/status service failed; refusing to start");
        safety_unsubscribe_all();
        return -1;
    }
    g.service_registered = true;

    /* discovery 拓扑声明 best-effort（dlopen 单进程共享容量 32，
     * safety 靠后启动常已满）：失败 WARN 显形，不作致命门——
     * 曾误作致命门把 safety 整个杀掉，smoke 实测抓到。 */
    if (discovery_advertise(discovery, "control/raw_cmd", CONTROL_RAW_TYPE_ID, CAP_SUBSCRIBER, 0) != 0 ||
        discovery_advertise(discovery, TOPIC_FUSION_LOCALIZATION, 0xF0ED10C0u, CAP_SUBSCRIBER, 0) != 0 ||
        discovery_advertise(discovery, TOPIC_PERCEPTION_OBSTACLES, OBSTACLELIST_TYPE_ID, CAP_SUBSCRIBER, 0) != 0 ||
        discovery_advertise(discovery, "control/cmd", CONTROL_CMD_TYPE_ID, CAP_PUBLISHER, 100.0) != 0)
        LOG_WARN("safety_control", "discovery advertise failed (topology declaration only)");

    /* 创建 TaskBase 包装器（托管模式） */
    TaskConfig tcfg = {};
    snprintf(tcfg.name, sizeof(tcfg.name), "safety_control");
    tcfg.priority = TASK_PRIORITY_NORMAL;
    g.task_wrapper = safety_control_create(&tcfg, bus);
    if (!g.task_wrapper) {
        LOG_ERROR("safety_control", "safety_control_create failed");
        safety_unsubscribe_all();
        return -1;
    }
    g.task_wrapper->impl->set_params(transport, g.params);
    s_plugin.taskbase = safety_control_get_base(g.task_wrapper);

    LOG_INFO("safety_control", "initialized (FlowCoro, max_thr=%.2f max_steer=%.2f, managed mode)",
             g.params.max_throttle, g.params.max_steer);
    return 0;
}

int safety_start() {
    if (!g.task_wrapper) return -1;
    /* 托管模式：注册到调度器 + 派生工作线程 + 设置 choreo trigger */
    int rc = node_start_managed(&s_plugin, g.scheduler);
    if (rc != 0) {
        LOG_ERROR("safety_control", "node_start_managed failed: %d", rc);
        return rc;
    }
    node_announce_self(g.transport, &s_plugin);
    LOG_INFO("safety_control", "started (managed mode)");
    return 0;
}

void safety_stop() {
    if (g.task_wrapper) {
        safety_control_stop(&g.task_wrapper->base);
    }
}

void safety_cleanup() {
    if (g.task_wrapper) {
        safety_control_destroy(g.task_wrapper);
        g.task_wrapper = nullptr;
    }
    /* 退订/注销服务并等待在途回调完成（⑭ R7）：dlclose 安全。 */
    safety_unsubscribe_all();
    g.bridge_ok.store(0);
    s_plugin.taskbase = nullptr;
    LOG_INFO("safety_control", "cleanup done");
}

int safety_health() {
    return safety_bridge_health_ok(g.task_wrapper != nullptr,
                                   g.bridge_ok.load()) ? 0 : -1;
}

NodePlugin s_plugin = {
    NODE_PLUGIN_API_VERSION,
    "safety_control",
    "1.0.0",
    "FlowCoro safety envelope for control commands",
    s_inputs,
    s_outputs,
    safety_init,
    safety_start,
    safety_stop,
    safety_cleanup,
    safety_health,
    nullptr,  /* taskbase: 在 init() 中通过 safety_control_create 设置 */
};

} // namespace

extern "C" NodePlugin* node_get_plugin(void) { return &s_plugin; }