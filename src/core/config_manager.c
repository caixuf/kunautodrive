#include "config_manager.h"
#include "error_codes.h"
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

/* ── 配置严格化契约（2026-12-18 ⑤ 第一刀，R2 补字段名面）──────
 * 已知字段类型错误 / 枚举非法（如 scheduler.mode 拼写错误）/ 数值越界 /
 * 必填缺失 / 字符串超长：config_load 失败返回 NULL，stderr 点名字段路径，
 * 不静默取默认、不静默切模式、不截断冒充成功。
 * 未知字段（R2）：顶层/process/scheduler/scheduling/resources/topic/qos
 * 各层一律失败点名——字段名拼写（schedular/proceses）不得静默回默认
 * 模式/0 进程。白名单仅 _comment/_comment_* 与 _governance。
 * params 内层（R3，R4 补变体面）：键名拼写是调参最常写错处。节点
 * schema 不在 config 层，故不做封闭白名单：与已知键（存量 pipeline
 * 实测键集）编辑距离 ≤2 的未知键按拼写错误失败点名并给建议
 * （pid_kpp→pid_kp）；距离更远的未知键 WARN 点名放行（新节点新键
 * 可扩展，不静默）。下划线前缀不整类放行：params 内仅
 * _comment/_comment_* 与 _governance 是注释白名单，_pid_kp 这类
 * 前缀变体与普通键同走拼写门。近似比对大小写不敏感：PID_KP 与
 * 已知键仅大小写不同同样按拼写错误失败，不 WARN 放行落默认值。
 * params 字符串形态的重复键同样递归拒绝（对象形态由根检查覆盖）。
 * params 嵌套对象/数组内层键同走拼写门（R5）：{"pid":{"_pid_kp":1}}
 * 内层变体不再零检查静默落默认；嵌套深度上限 8 层，超限明确失败。
 * 已知键表含存量嵌套键（pem_runtime 内层等），与存量 pipeline 的
 * 双向对账由 test_new_modules 漂移门禁钉住（config_params_known_*）。
 * 顶层键绑节点（R6）：已知键写错节点/嵌套通用键写到顶层失败
 * 点名归属；未知新键 WARN 放行、未知节点只走全局门（见绑键表）。
 * 重复 JSON 键、尾随垃圾、processes 缺失/为空同样失败。
 * 缺省值只在字段缺席时使用，字段在场但写错必须暴露。
 * ⑥ 新增字段（optional/has_* 等）已在波4合并时同步进 known 名单
 * 并嫁接声明语义（has_priority/has_scheduling/has_resources/
 * declared_count），严格解析口径不变。 */

static void cfg_err(const char* path, const char* msg) {
    fprintf(stderr, "[config] %s: %s\n", path, msg);
}

/* 未知字段失败（白名单 _comment* /_governance）。返回 0/-1。 */
static int check_unknown_fields(const cJSON* obj, const char* const* known,
                                int n_known, const char* path) {
    const cJSON* child;
    cJSON_ArrayForEach(child, obj) {
        if (!child->string) continue;
        if (strcmp(child->string, "_comment") == 0 ||
            strncmp(child->string, "_comment_", 9) == 0) continue;
        if (strcmp(child->string, "_governance") == 0) continue;
        int found = 0;
        for (int i = 0; i < n_known; i++)
            if (strcmp(child->string, known[i]) == 0) { found = 1; break; }
        if (!found) {
            char p[192];
            snprintf(p, sizeof(p), "%s.%s", path, child->string);
            cfg_err(p, "unknown field (typo? refusing to silently ignore)");
            return -1;
        }
    }
    return 0;
}

/* 重复 JSON 键递归检查：cJSON 保留重复键、GetObjectItem 只取第一个，
 * 第二个同名键写错会被静默忽略——整份配置拒绝。 */
static int check_duplicate_keys(const cJSON* node, const char* path) {
    if (cJSON_IsObject(node)) {
        const cJSON* a;
        cJSON_ArrayForEach(a, node) {
            if (!a->string) continue;
            for (const cJSON* b = a->next; b; b = b->next) {
                if (b->string && strcmp(a->string, b->string) == 0) {
                    char p[192];
                    snprintf(p, sizeof(p), "%s.%s", path, a->string);
                    cfg_err(p, "duplicate JSON key");
                    return -1;
                }
            }
            char p[192];
            snprintf(p, sizeof(p), "%s.%s", path, a->string);
            if (check_duplicate_keys(a, p) < 0) return -1;
        }
    } else if (cJSON_IsArray(node)) {
        int idx = 0;
        const cJSON* item;
        cJSON_ArrayForEach(item, node) {
            char p[192];
            snprintf(p, sizeof(p), "%s[%d]", path, idx++);
            if (check_duplicate_keys(item, p) < 0) return -1;
        }
    }
    return 0;
}

/* params 已知键集：存量 config/pipeline*.json 实测键（R3 生成，
 * R5 补嵌套内层键 heartbeat_timeout_ms/kind/priority/schema_version/
 * topic/topics）。表须保持字典序无重复，漂移门禁双向对账：存量
 * params 全部键（顶层+嵌套）须在表内，表内键须都在存量出现——
 * 新键先补表再进 pipeline，删键同步删表，不靠人肉记得。
 * 新节点引入新键时：距离已知键 >2 的键 WARN 放行，不必先登记；
 * 但若新键与已知键距离 ≤2 会被误判拼写——届时把新键补进本表。
 * 波4预登记（键先行、防安全波未知键被拒/误判）：expected_heartbeat_
 * nodes 属 ③ monitor（③ 未合、存量 pipeline 尚无此键）、geometry_
 * max_age_ms 属 ⑧ data_recorder（节点消费、存量未写）。两键已同步
 * 进下方节点绑键表；漂移门禁对这两键设命名例外（见 test_new_
 * modules），③ 合入存量后须删例外恢复双向对账。 */
static const char* const kKnownParamsKeys[] = {
    "ab_ratio", "algo", "allowed_weather", "backend",
    "baseline_m", "batch_size", "baud_rate", "buffer_size",
    "camera_height_m", "camera_tilt_deg", "cell_size_m", "control_mode",
    "cruise_speed", "dbscan_eps", "dbscan_min_pts", "device_id",
    "driving_speed_mps", "dry_run", "emit_hz", "enable",
    "enable_radar", "enable_simple_occlusion", "esc_channel",
    "expected_heartbeat_nodes", "export_scene",
    "fov_deg", "fps", "frequency_hz", "full_finetune",
    "geometry_max_age_ms",
    "gpio_esc_pin", "gpio_steer_pin", "gravity", "ground_tol_m",
    "ground_z_thresh", "heading_obs_min_disp", "heartbeat_timeout_ms",
    "height", "highway_speed_mps",
    "i2c_addr", "i2c_bus", "init_speed", "initial_heading",
    "initial_x", "initial_y", "input_a_topic", "input_b_topic",
    "jpeg_quality", "k_v_lat", "k_vy", "k_vy_damp", "kind",
    "lat_kd_heading", "lat_kp", "ldw_cooldown", "ldw_min_speed",
    "ldw_threshold", "lidar_azimuth_rays", "lidar_channels", "lidar_fov_deg",
    "lidar_height_m", "lidar_max_range_m", "lidar_mode", "lidar_noise_rel",
    "lidar_rate_hz", "lidar_vfov_max_deg", "lidar_vfov_min_deg", "lm_max_age_us",
    "loc_max_age_ms", "lookahead_m", "loop", "low_speed_steer",
    "lr", "max_accel", "max_age_ms", "max_points",
    "max_range", "max_range_m", "max_speed", "max_steer",
    "max_step_m", "max_throttle", "merge_dist", "min_cluster_size",
    "min_corridor_width_m", "min_range", "mode", "model_path",
    "mpc_horizon", "mrm_decel_mps2", "mrm_settle_s", "obs_noise_std_m",
    "obstacle_height_m", "obstacle_slow_dist", "obstacle_stop_dist", "odd_min_visibility_m",
    "output_path", "output_topic", "pem_runtime", "physics_model",
    "pid_kd", "pid_ki", "pid_kp", "plan_hz",
    "poll_interval_ms", "priority", "publish_hz", "pwm_freq_hz", "radar_fov_deg",
    "radar_max_range_m", "radar_rate_hz", "random_seed", "rate_hz",
    "ref_path_length_m", "region", "registry_path", "retain_mb",
    "retain_segments", "rotate_mb", "rotate_sec", "route_max_age_ms",
    "runtime_model_path", "sample_hz", "save_interval", "save_path",
    "scan_hz", "scenario_file", "schema_version", "serial_port", "startup_grace_s",
    "state_file", "status_hz", "steer_channel", "steer_min_clamp",
    "steering_scale", "stride", "target_speed", "throttle_scale",
    "time_headway", "topic", "topics", "tor_countdown_s", "tor_odd_exit_dwell_s", "tor_odd_reenter_dwell_s",
    "train_hz", "use_imu", "use_lidar", "use_sensor_input",
    "v_fov_deg", "watchdog_timeout_s", "waypoints_file", "wheelbase",
    "width", "x_range_m", "y_range_m", "yaw_damping",
};


/* params 键绑节点（R6）：已知键表是全局并集时，键拼对了但写错节点
 * （把 control 的 pid_kp 写进 behavior_planner 的 params）仍静默落
 * 默认值——正是本模块病根的残面。下表是存量 pipeline 实测的
 * 节点→顶层 params 键集（31 节点 208 对 + manual_drive 空集），
 * 与存量双向对账由漂移门禁钉住（config_params_node_*）。
 * 身份由 library_path 基名推导（R7，见 derive_node_identity），
 * 不绑实例名，改名/冒名不绕过。判定口径：节点在表内且顶层键是单归属已知键（只属于一个
 * 节点，如 control 的 pid_kp）、却写到别的节点 → 失败点名
 * 归属；嵌套内层通用键 kind/topic 等写到顶层同样失败（只在
 * 嵌套层合法）。多归属通用键（frequency_hz/enable/mode 等，
 * 多个节点都消费、存量未必每个节点都写——monitor 消费
 * frequency_hz 但存量 pipeline 没给它写）写到表外节点只 WARN
 * 放行，不误杀真实消费。未知新键（不在全局表）仍
 * WARN 放行——节点代码新消费的键（如 behavior 的 acc_standoff
 * 未进存量 pipeline）不误杀，补进存量时同步补本表。节点不在
 * 表内（新节点/自定义 pipeline）只走全局拼写门，不绑键。
 * 新键进存量 pipeline 的流程：补全局表 + 补本表对应节点，
 * 漂移门禁双向对账会替这步把关。 */
static const char* const kNodeKeys_actuator[] = {
    "backend", "dry_run", "enable", "esc_channel",
    "gpio_esc_pin", "gpio_steer_pin", "i2c_addr", "i2c_bus",
    "pwm_freq_hz", "steer_channel", "steering_scale", "throttle_scale",
    "watchdog_timeout_s",
};
static const char* const kNodeKeys_behavior_planner[] = {
    "target_speed",
};
static const char* const kNodeKeys_bev_detection[] = {
    "enable", "frequency_hz", "model_path", "use_sensor_input",
};
static const char* const kNodeKeys_control[] = {
    "k_v_lat", "k_vy", "k_vy_damp", "lat_kd_heading",
    "lat_kp", "ldw_cooldown", "ldw_min_speed", "ldw_threshold",
    "mpc_horizon", "pid_kd", "pid_ki", "pid_kp",
    "scenario_file", "steer_min_clamp", "target_speed", "wheelbase",
    "yaw_damping",
};
static const char* const kNodeKeys_data_recorder[] = {
    "frequency_hz", "geometry_max_age_ms", "output_path",
};
static const char* const kNodeKeys_flowsim[] = {
    "frequency_hz", "init_speed", "physics_model", "random_seed",
    "scenario_file", "target_speed",
};
static const char* const kNodeKeys_fusion[] = {
    "frequency_hz",
};
static const char* const kNodeKeys_gps_driver[] = {
    "baud_rate", "dry_run", "enable", "publish_hz",
    "serial_port",
};
static const char* const kNodeKeys_imu_driver[] = {
    "baud_rate", "dry_run", "enable", "gravity",
    "sample_hz", "serial_port",
};
static const char* const kNodeKeys_inference[] = {
    "backend", "control_mode", "frequency_hz", "max_speed",
    "model_path",
};
static const char* const kNodeKeys_lane_detection[] = {
    "frequency_hz",
};
static const char* const kNodeKeys_learner[] = {
    "batch_size", "buffer_size", "full_finetune", "lr",
    "model_path", "save_interval", "save_path", "train_hz",
};
static const char* const kNodeKeys_lidar_driver[] = {
    "baud_rate", "dbscan_eps", "dbscan_min_pts", "dry_run",
    "enable", "ground_z_thresh", "max_points", "max_range_m",
    "output_topic", "scan_hz", "serial_port",
};
static const char* const kNodeKeys_model_ota[] = {
    "ab_ratio", "poll_interval_ms", "registry_path", "runtime_model_path",
    "status_hz",
};
static const char* const kNodeKeys_monitor[] = {
    "expected_heartbeat_nodes", "export_scene", "mode",
    "retain_mb", "retain_segments",
    "rotate_mb", "rotate_sec", "state_file",
};
static const char* const kNodeKeys_navigation[] = {
    "rate_hz", "scenario_file",
};
static const char* const kNodeKeys_object_tracker[] = {
    "rate_hz",
};
static const char* const kNodeKeys_odd_monitor[] = {
    "allowed_weather", "frequency_hz", "loc_max_age_ms", "odd_min_visibility_m",
    "route_max_age_ms", "scenario_file",
};
static const char* const kNodeKeys_pem_collector[] = {
    "driving_speed_mps", "emit_hz", "max_step_m", "pem_runtime",
    "region", "retain_mb", "retain_segments", "rotate_mb",
    "rotate_sec",
};
static const char* const kNodeKeys_perception[] = {
    "dbscan_eps", "dbscan_min_pts", "frequency_hz", "lidar_max_range_m",
    "lm_max_age_us", "mode",
};
static const char* const kNodeKeys_perception_fusion[] = {
    "enable", "input_a_topic", "input_b_topic", "max_age_ms",
    "merge_dist", "output_topic", "publish_hz",
};
static const char* const kNodeKeys_planning[] = {
    "highway_speed_mps", "max_accel", "max_speed", "ref_path_length_m",
    "scenario_file", "target_speed",
};
static const char* const kNodeKeys_prediction[] = {
    "rate_hz",
};
static const char* const kNodeKeys_safety_control[] = {
    "low_speed_steer", "max_steer", "max_throttle", "time_headway",
};
static const char* const kNodeKeys_sensor_model[] = {
    "enable_radar", "enable_simple_occlusion", "lidar_azimuth_rays", "lidar_channels",
    "lidar_fov_deg", "lidar_height_m", "lidar_max_range_m", "lidar_mode",
    "lidar_noise_rel", "lidar_rate_hz", "lidar_vfov_max_deg", "lidar_vfov_min_deg",
    "obs_noise_std_m", "radar_fov_deg", "radar_max_range_m", "radar_rate_hz",
};
static const char* const kNodeKeys_slam[] = {
    "algo", "dry_run", "enable", "heading_obs_min_disp",
    "initial_heading", "initial_x", "initial_y", "publish_hz",
    "use_imu", "use_lidar",
};
static const char* const kNodeKeys_stereo_camera[] = {
    "baseline_m", "device_id", "dry_run", "enable",
    "fov_deg", "fps", "height", "jpeg_quality",
    "width",
};
static const char* const kNodeKeys_stereo_vision[] = {
    "dbscan_eps", "dbscan_min_pts", "enable", "ground_z_thresh",
    "max_range", "min_cluster_size", "min_range", "output_topic",
    "stride",
};
static const char* const kNodeKeys_tor_manager[] = {
    "frequency_hz", "mrm_decel_mps2", "mrm_settle_s", "scenario_file",
    "startup_grace_s", "tor_countdown_s", "tor_odd_exit_dwell_s", "tor_odd_reenter_dwell_s",
};
static const char* const kNodeKeys_traversability[] = {
    "camera_height_m", "camera_tilt_deg", "cell_size_m", "enable",
    "ground_tol_m", "max_range", "min_corridor_width_m", "min_range",
    "obstacle_height_m", "output_topic", "publish_hz", "stride",
    "v_fov_deg", "x_range_m", "y_range_m",
};
static const char* const kNodeKeys_waypoint_follower[] = {
    "cruise_speed", "lookahead_m", "loop", "obstacle_slow_dist",
    "obstacle_stop_dist", "plan_hz", "waypoints_file",
};
static const char* const kNodeKeys_manual_drive[] = { NULL };
typedef struct {
    const char* node;
    const char* const* keys;
    int key_count;
} NodeParamsKeys;
static const NodeParamsKeys kNodeParamsKeys[] = {
    { "actuator", kNodeKeys_actuator, 13 },
    { "behavior_planner", kNodeKeys_behavior_planner, 1 },
    { "bev_detection", kNodeKeys_bev_detection, 4 },
    { "control", kNodeKeys_control, 17 },
    { "data_recorder", kNodeKeys_data_recorder, 3 },
    { "flowsim", kNodeKeys_flowsim, 6 },
    { "fusion", kNodeKeys_fusion, 1 },
    { "gps_driver", kNodeKeys_gps_driver, 5 },
    { "imu_driver", kNodeKeys_imu_driver, 6 },
    { "inference", kNodeKeys_inference, 5 },
    { "lane_detection", kNodeKeys_lane_detection, 1 },
    { "learner", kNodeKeys_learner, 8 },
    { "lidar_driver", kNodeKeys_lidar_driver, 11 },
    { "manual_drive", kNodeKeys_manual_drive, 0 },
    { "model_ota", kNodeKeys_model_ota, 5 },
    { "monitor", kNodeKeys_monitor, 8 },
    { "navigation", kNodeKeys_navigation, 2 },
    { "object_tracker", kNodeKeys_object_tracker, 1 },
    { "odd_monitor", kNodeKeys_odd_monitor, 6 },
    { "pem_collector", kNodeKeys_pem_collector, 9 },
    { "perception", kNodeKeys_perception, 6 },
    { "perception_fusion", kNodeKeys_perception_fusion, 7 },
    { "planning", kNodeKeys_planning, 6 },
    { "prediction", kNodeKeys_prediction, 1 },
    { "safety_control", kNodeKeys_safety_control, 4 },
    { "sensor_model", kNodeKeys_sensor_model, 16 },
    { "slam", kNodeKeys_slam, 10 },
    { "stereo_camera", kNodeKeys_stereo_camera, 9 },
    { "stereo_vision", kNodeKeys_stereo_vision, 9 },
    { "tor_manager", kNodeKeys_tor_manager, 8 },
    { "traversability", kNodeKeys_traversability, 15 },
    { "waypoint_follower", kNodeKeys_waypoint_follower, 7 },
};

/* 节点身份推导（R7，R8 canonical 化）：绑键身份绑消费 params 的
 * library 代码，不绑部署实例名——实例改名（my_behavior 跑
 * behavior 库）或冒名（name=control 跑 behavior 库）此前整段
 * 绕过绑键。由 library_path 基名推导并 canonical 化同一库的
 * 不同拼写（R7 两席探针形态）：尾斜杠、大小写、分隔符
 * -/./空格→_、已知扩展名（.so/.dll/.dylib 及 .so.N 版本后缀，
 * 可叠加）、lib 前缀、重复 _node 后缀、尾随实例数字
 * （behavior_planner_node2/control2）、别名 actuator_pwm→
 * actuator。推导结果在绑键表内即为权威身份，实例名只作展示；
 * 推导不出表内节点（自定义库/占位路径）时回退实例名判定，
 * 仍不在表内则身份未知——未知身份带单归属已知键时 check 侧
 * WARN 点名（见 check_params_keys），不与合法新节点同等静默。
 * 残余：把 .so 文件本身改名/拷贝成另一节点文件名无法由路径
 * 识破（不读文件内容），登记。 */
static int stem_in_node_table(const char* stem) {
    for (size_t i = 0; i < sizeof(kNodeParamsKeys) /
                            sizeof(kNodeParamsKeys[0]); i++)
        if (strcmp(stem, kNodeParamsKeys[i].node) == 0) return 1;
    return 0;
}

/* 有界拷贝（不用 snprintf %s，避免 -Wformat-truncation 噪声，
 * 截断语义与旧实现同：超长基名截到缓冲内再判定）。 */
static void copy_bounded(char* dst, size_t dst_size, const char* src,
                         size_t src_len) {
    if (dst_size == 0) return;
    size_t n = src_len < dst_size - 1 ? src_len : dst_size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void derive_node_identity(const char* instance_name,
                                 const char* library_path,
                                 char* out, size_t out_size) {
    char stem_buf[128] = "";
    if (library_path && library_path[0]) {
        /* 尾斜杠/反斜杠先剥（..._node.so/ 与无尾斜杠同身份） */
        size_t plen = strlen(library_path);
        while (plen > 1 &&
               (library_path[plen - 1] == '/' ||
                library_path[plen - 1] == '\\'))
            plen--;
        const char* name = library_path;
        for (size_t i = 0; i < plen; i++)
            if (library_path[i] == '/' || library_path[i] == '\\')
                name = library_path + i + 1;
        size_t nlen = plen - (size_t)(name - library_path);
        copy_bounded(stem_buf, sizeof(stem_buf), name, nlen);
        /* 大小写与分隔符 canonical：LIB..._NODE.SO、behavior-
         * planner、behavior.planner 与 behavior_planner 同身份。
         * 点先保留给扩展名剥离，其余分隔符直接归一。 */
        for (char* c = stem_buf; *c; c++) {
            if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
            else if (*c == '-' || *c == ' ') *c = '_';
        }
        /* 已知扩展名叠加剥离：.so.1 / .so.bak / .dll / .dylib。
         * 未知点段（如 behavior.planner_node 的 .planner_node）
         * 不是扩展名，留给下方点→下划线归一，不在首个点截断
         * （旧实现截成 behavior，整段绕过绑键）。 */
        for (;;) {
            char* dot = strrchr(stem_buf, '.');
            if (!dot || dot == stem_buf) break;
            const char* ext = dot + 1;
            int all_digit = *ext != '\0';
            for (const char* c = ext; *c; c++)
                if (*c < '0' || *c > '9') all_digit = 0;
            if (all_digit || strcmp(ext, "so") == 0 ||
                strcmp(ext, "dll") == 0 || strcmp(ext, "dylib") == 0 ||
                strcmp(ext, "bak") == 0 || strcmp(ext, "old") == 0 ||
                strcmp(ext, "orig") == 0)
                *dot = '\0';
            else
                break;
        }
        for (char* c = stem_buf; *c; c++)
            if (*c == '.') *c = '_';
    }
    const char* stem = stem_buf;
    if (strncmp(stem, "lib", 3) == 0 && stem[3]) stem += 3;
    if (stem != stem_buf)
        memmove(stem_buf, stem, strlen(stem) + 1);
    /* 重复 _node 后缀、尾随实例数字、别名：迭代剥到表内身份
     * 或剥无可剥。behavior_planner_node_node / _node2 / control2
     * 与本体同身份；每步先查表，命中即停，不误剥表内名。 */
    for (;;) {
        if (stem_in_node_table(stem_buf)) break;
        if (strcmp(stem_buf, "actuator_pwm") == 0) {
            copy_bounded(stem_buf, sizeof(stem_buf), "actuator", 8);
            continue;
        }
        size_t len = strlen(stem_buf);
        if (len > 5 && strcmp(stem_buf + len - 5, "_node") == 0) {
            stem_buf[len - 5] = '\0';
            continue;
        }
        if (len > 1 && stem_buf[len - 1] >= '0' &&
            stem_buf[len - 1] <= '9') {
            while (len > 1 && stem_buf[len - 1] >= '0' &&
                   stem_buf[len - 1] <= '9')
                stem_buf[--len] = '\0';
            if (len > 2 && stem_buf[len - 2] == '_' &&
                stem_buf[len - 1] == 'v')
                stem_buf[len - 2] = '\0';
            continue;
        }
        break;
    }
    /* 表内身份才权威；否则回退实例名 */
    if (stem_in_node_table(stem_buf)) {
        copy_bounded(out, out_size, stem_buf, strlen(stem_buf));
        return;
    }
    const char* fallback = instance_name ? instance_name : "";
    copy_bounded(out, out_size, fallback, strlen(fallback));
}

static const NodeParamsKeys* find_node_params_keys(const char* node) {
    if (!node) return NULL;
    for (size_t i = 0; i < sizeof(kNodeParamsKeys) / sizeof(kNodeParamsKeys[0]); i++)
        if (strcmp(node, kNodeParamsKeys[i].node) == 0)
            return &kNodeParamsKeys[i];
    return NULL;
}

static bool node_owns_params_key(const NodeParamsKeys* nk, const char* key) {
    for (int i = 0; i < nk->key_count; i++)
        if (strcmp(key, nk->keys[i]) == 0) return true;
    return false;
}

/* 节点绑键表只读暴露（R6 漂移门禁双向对账存量节点-键对）。 */
int config_params_node_count(void) {
    return (int)(sizeof(kNodeParamsKeys) / sizeof(kNodeParamsKeys[0]));
}

const char* config_params_node_at(int index) {
    if (index < 0 || index >= config_params_node_count()) return NULL;
    return kNodeParamsKeys[index].node;
}

int config_params_node_key_count(const char* node) {
    const NodeParamsKeys* nk = find_node_params_keys(node);
    return nk ? nk->key_count : -1;
}

const char* config_params_node_key_at(const char* node, int index) {
    const NodeParamsKeys* nk = find_node_params_keys(node);
    if (!nk || index < 0 || index >= nk->key_count) return NULL;
    return nk->keys[index];
}

bool config_params_key_belongs_to_node(const char* node, const char* key) {
    const NodeParamsKeys* nk = find_node_params_keys(node);
    return nk && key && node_owns_params_key(nk, key);
}

static char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* 编辑距离（封顶 >2 即返回 3，拼写门只关心 ≤2）。大小写不敏感：
 * PID_KP 距 pid_kp 为 0（仅大小写不同），调用方据此按拼写错误
 * 失败——节点按小写键取值，大写变体静默落默认值正是病根（R4）。 */
static int edit_distance_le2(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la > lb + 2 || lb > la + 2) return 3;
    int prev[128], cur[128];
    if (lb >= 128) return 3;
    for (size_t j = 0; j <= lb; j++) prev[j] = (int)j;
    for (size_t i = 1; i <= la; i++) {
        cur[0] = (int)i;
        int row_min = cur[0];
        for (size_t j = 1; j <= lb; j++) {
            int cost = ascii_lower(a[i - 1]) == ascii_lower(b[j - 1]) ? 0 : 1;
            int v = prev[j] + 1;
            if (cur[j - 1] + 1 < v) v = cur[j - 1] + 1;
            if (prev[j - 1] + cost < v) v = prev[j - 1] + cost;
            cur[j] = v;
            if (v < row_min) row_min = v;
        }
        if (row_min > 2) return 3;
        memcpy(prev, cur, (lb + 1) * sizeof(int));
    }
    return prev[lb] > 2 ? 3 : prev[lb];
}

/* params 键检查（R5 起递归）：键名须为标识符形态；近似已知键的
 * 未知键按拼写错误失败（节点按已知键取值，写错静默落默认值正是
 * 病根）；远离已知键的未知键 WARN 点名放行（schema 在节点侧，
 * 可扩展）。嵌套对象与数组内对象的内层键同走此门——只查顶层时
 * {"pid":{"_pid_kp":1}} 内层变体零检查（R4 可靠性席亲跑实锤）。
 * 深度上限防病态嵌套爆栈，超限明确失败不静默跳过。 */
#define PARAMS_KEY_MAX_DEPTH 8
static int check_params_keys(const cJSON* params_obj, const char* path,
                             int depth, const char* node_name);
/* params 值下钻：对象查键，数组逐元素下钻，标量无键可查。 */
static int check_params_value(const cJSON* value, const char* path,
                              int depth) {
    if (depth > PARAMS_KEY_MAX_DEPTH) {
        cfg_err(path, "params nesting too deep (refusing to skip inner keys)");
        return -1;
    }
    if (cJSON_IsObject(value))
        return check_params_keys(value, path, depth, NULL);
    if (cJSON_IsArray(value)) {
        int idx = 0;
        const cJSON* item;
        cJSON_ArrayForEach(item, value) {
            char ip[224];
            snprintf(ip, sizeof(ip), "%s[%d]", path, idx++);
            if (check_params_value(item, ip, depth + 1) < 0) return -1;
        }
    }
    return 0;
}

static int check_params_keys(const cJSON* params_obj, const char* path,
                             int depth, const char* node_name) {
    if (depth > PARAMS_KEY_MAX_DEPTH) {
        cfg_err(path, "params nesting too deep (refusing to skip inner keys)");
        return -1;
    }
    const cJSON* child;
    cJSON_ArrayForEach(child, params_obj) {
        if (!child->string) continue;
        const char* k = child->string;
        /* 注释白名单只认 _comment/_comment_* 与 _governance（与顶层
         * 同口径）；其余下划线前缀键（_pid_kp）不整类放行，与普通
         * 键同走下方拼写门——整类跳过正是 R3 残留的静默落默认。 */
        if (strcmp(k, "_comment") == 0 ||
            strncmp(k, "_comment_", 9) == 0 ||
            strcmp(k, "_governance") == 0) continue;
        int ident = (k[0] >= 'a' && k[0] <= 'z') ||
                    (k[0] >= 'A' && k[0] <= 'Z') || k[0] == '_';
        for (const char* c = k; ident && *c; c++)
            ident = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                    (*c >= '0' && *c <= '9') || *c == '_';
        char p[192];
        snprintf(p, sizeof(p), "%s.%s", path, k);
        if (!ident) {
            cfg_err(p, "params key must be an identifier");
            return -1;
        }
        const char* near_key = NULL;
        int near_dist = 3;
        for (size_t i = 0; i < sizeof(kKnownParamsKeys) / sizeof(kKnownParamsKeys[0]); i++) {
            if (strcmp(k, kKnownParamsKeys[i]) == 0) {
                near_dist = 0; near_key = NULL; break;   /* 逐字命中 */
            }
            int d = edit_distance_le2(k, kKnownParamsKeys[i]);
            if (d < near_dist) { near_dist = d; near_key = kKnownParamsKeys[i]; }
        }
        /* near_dist==0 有两种：与已知键逐字相同（上方 strcmp 命中，
         * near_key 未置）放行；仅大小写不同（near_key 已置）是拼写
         * 错误，落入下方失败分支（阈值判定对 0 恒成立）。 */
        if (near_dist == 0 && !near_key) {
            /* 节点绑键（R6）：顶层已知键须属于本节点。写错节点
             * （control 的 pid_kp 进 behavior_planner）或嵌套通用键
             * （kind/topic）写到顶层，节点都不会消费、静默落默认
             * ——失败点名归属，不 WARN 放行。未知新键不在此列
             * （下方 WARN 路径），节点新消费键不误杀。 */
            if (depth == 0 && node_name) {
                const NodeParamsKeys* nk = find_node_params_keys(node_name);
                if (!nk) {
                    /* 身份未知（自定义库+改名实例，R8）：单归属
                     * 已知键写进来绑键无从判定——不静默放行，
                     * WARN 点名归属与未知身份（合法新节点真消费
                     * 时可见、可补表；多归属通用键不警告）。 */
                    const char* owner = NULL;
                    int owner_count = 0;
                    for (size_t i = 0; i < sizeof(kNodeParamsKeys) /
                                            sizeof(kNodeParamsKeys[0]); i++) {
                        if (!node_owns_params_key(&kNodeParamsKeys[i], k))
                            continue;
                        owner = kNodeParamsKeys[i].node;
                        owner_count++;
                    }
                    if (owner_count == 1)
                        fprintf(stderr, "[config] WARN %s: params key "
                                        "'%s' belongs to node '%s' but "
                                        "node identity '%s' is unknown "
                                        "(library/instance not in binding "
                                        "table) — binding not enforced\n",
                                p, k, owner, node_name);
                    else if (owner_count == 0)
                        fprintf(stderr, "[config] WARN %s: params key "
                                        "'%s' is a nested-only key but "
                                        "node identity '%s' is unknown "
                                        "(library/instance not in binding "
                                        "table) — binding not enforced\n",
                                p, k, node_name);
                }
                if (nk && !node_owns_params_key(nk, k)) {
                    char owners[160] = "";
                    for (size_t i = 0; i < sizeof(kNodeParamsKeys) /
                                            sizeof(kNodeParamsKeys[0]); i++) {
                        if (!node_owns_params_key(&kNodeParamsKeys[i], k))
                            continue;
                        size_t used = strlen(owners);
                        snprintf(owners + used, sizeof(owners) - used,
                                 "%s%s", used ? "/" : "",
                                 kNodeParamsKeys[i].node);
                        if (strlen(owners) > sizeof(owners) - 40) break;
                    }
                    int owner_count = 0;
                    for (size_t i = 0; i < sizeof(kNodeParamsKeys) /
                                            sizeof(kNodeParamsKeys[0]); i++)
                        if (node_owns_params_key(&kNodeParamsKeys[i], k))
                            owner_count++;
                    if (owner_count > 1) {
                        /* 多归属通用键：别的节点也可能真消费
                         * （存量没写不等于不消费），WARN 放行。 */
                        fprintf(stderr, "[config] WARN %s: generic "
                                        "params key '%s' not in stock "
                                        "key set of '%s' (owners: %s)\n",
                                p, k, node_name, owners);
                    } else {
                        char msg[320];
                        if (owners[0])
                            snprintf(msg, sizeof(msg),
                                     "params key '%s' belongs to node "
                                     "%s, not '%s' (node would silently "
                                     "use its default)",
                                     k, owners, node_name);
                        else
                            snprintf(msg, sizeof(msg),
                                     "params key '%s' is a nested-only "
                                     "key, not a top-level key of '%s' "
                                     "(node would silently use its "
                                     "default)", k, node_name);
                        cfg_err(p, msg);
                        return -1;
                    }
                }
            }
            /* 已知键放行，但其嵌套内层键仍须过门（见下方递归）。 */
            goto recurse;
        }
        /* 短键距离天然小（k 距 lr 为 2），阈值随长度收紧防误伤：
         * len<5 只拦距离 1，len>=5 拦距离 <=2。 */
        int typo_thresh = strlen(k) >= 5 ? 2 : 1;
        if (near_dist <= typo_thresh) {
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "unknown params key (typo of '%s'? node would silently "
                     "use its default)", near_key);
            cfg_err(p, msg);
            return -1;
        }
        fprintf(stderr, "[config] WARN %s: unknown params key "
                        "(not in known set; node schema decides)\n", p);
    recurse:
        /* 嵌套内层同门：对象/数组值递归下钻查内层键。注释白名单
         * 键上方已 continue，其值不查（注释内容任意）。 */
        if (check_params_value(child, p, depth + 1) < 0) return -1;
    }
    return 0;
}

/* 已知键表只读暴露（R5 漂移门禁）：test_new_modules 双向对账
 * 存量 pipeline params 全部键与本表，防表与存量静默漂移。 */
int config_params_known_key_count(void) {
    return (int)(sizeof(kKnownParamsKeys) / sizeof(kKnownParamsKeys[0]));
}

const char* config_params_known_key_at(int index) {
    if (index < 0 || index >= config_params_known_key_count())
        return NULL;
    return kKnownParamsKeys[index];
}

bool config_params_key_is_known(const char* key) {
    if (!key) return false;
    for (int i = 0; i < config_params_known_key_count(); i++)
        if (strcmp(key, kKnownParamsKeys[i]) == 0) return true;
    return false;
}

/* 返回 1=在场且已写入，0=缺席，-1=写错（已点名报错）。 */
static int get_string(const cJSON* obj, const char* key, const char* path,
                      char* dest, size_t dest_size, int required) {
    const cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, key);
    char p[160];
    snprintf(p, sizeof(p), "%s.%s", path, key);
    if (!j) {
        if (required) { cfg_err(p, "required field missing"); return -1; }
        return 0;
    }
    if (!cJSON_IsString(j) || !j->valuestring) {
        cfg_err(p, "expected string");
        return -1;
    }
    if (required && !j->valuestring[0]) {
        cfg_err(p, "must not be empty");
        return -1;
    }
    if (strlen(j->valuestring) >= dest_size) {
        cfg_err(p, "string too long (would be truncated)");
        return -1;
    }
    snprintf(dest, dest_size, "%s", j->valuestring);
    return 1;
}

static int get_int(const cJSON* obj, const char* key, const char* path,
                   long min, long max, int* dest) {
    const cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, key);
    char p[160];
    snprintf(p, sizeof(p), "%s.%s", path, key);
    if (!j) return 0;
    /* 先查范围再转换：1e30 直接 (long) 转换是 UB。 */
    if (!cJSON_IsNumber(j) || !isfinite(j->valuedouble) ||
        j->valuedouble != trunc(j->valuedouble)) {
        cfg_err(p, "expected integer");
        return -1;
    }
    if (j->valuedouble < (double)min || j->valuedouble > (double)max) {
        char msg[128];
        snprintf(msg, sizeof(msg), "value %.17g out of range [%ld, %ld]",
                 j->valuedouble, min, max);
        cfg_err(p, msg);
        return -1;
    }
    long v = (long)j->valuedouble;
    *dest = (int)v;
    return 1;
}

static int get_bool(const cJSON* obj, const char* key, const char* path, bool* dest) {
    const cJSON* j = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!j) return 0;
    if (!cJSON_IsBool(j)) {
        char p[160];
        snprintf(p, sizeof(p), "%s.%s", path, key);
        cfg_err(p, "expected bool");
        return -1;
    }
    *dest = cJSON_IsTrue(j);
    return 1;
}

/* ⑥ parse_error 延迟报错已被 ⑤ 严格解析取代：字段类型错误在
 * config_load 当场失败点名，不再带病进宿主。parse_error 字段与
 * 宿主侧检查保留作纵深（手工构造 ProcessConfig 时仍拒绝）。 */

static char* read_file(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return NULL;

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long len = ftell(f);
    if (len < 0) { fclose(f); return NULL; }
    rewind(f);

    char* buf = (char*)malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }

    size_t read = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (read != (size_t)len) { free(buf); return NULL; }
    buf[read] = '\0';
    return buf;
}

static int parse_topics(ProcessConfig* pc, const cJSON* item, const char* path);
static int parse_scheduling(ProcessConfig* pc, const cJSON* item, const char* path);

LauncherConfig* config_load(const char* config_file) {
    if (!config_file) return NULL;

    char* content = read_file(config_file);
    if (!content) {
        fprintf(stderr, "[config] cannot read '%s'\n", config_file);
        return NULL;
    }

    const char* parse_end = NULL;
    cJSON* root = cJSON_ParseWithOpts(content, &parse_end, 0);
    if (root && parse_end) {
        while (*parse_end == ' ' || *parse_end == '\t' ||
               *parse_end == '\n' || *parse_end == '\r') parse_end++;
        if (*parse_end != '\0') {
            fprintf(stderr, "[config] '%s': trailing garbage after JSON: '%.32s'\n",
                    config_file, parse_end);
            cJSON_Delete(root);
            root = NULL;
        }
    }
    free(content);
    if (!root) {
        fprintf(stderr, "[config] '%s': invalid JSON\n", config_file);
        return NULL;
    }
    if (check_duplicate_keys(root, "config") < 0) {
        cJSON_Delete(root);
        return NULL;
    }
    if (!cJSON_IsObject(root)) {
        cfg_err(config_file, "root must be a JSON object");
        cJSON_Delete(root);
        return NULL;
    }

    LauncherConfig* cfg = (LauncherConfig*)calloc(1, sizeof(LauncherConfig));
    if (!cfg) { cJSON_Delete(root); return NULL; }

    /* scheduler.mode 缺省 = CHOREO(1)：历史默认，字段缺席时保持；
     * 字段在场但拼写错误在下面严格报错，不再静默切 classic。 */
    cfg->scheduler.mode = 1;  /* SCHEDULER_MODE_CHOREO */
    cfg->monitor_interval = 5;
    snprintf(cfg->profile, sizeof(cfg->profile), "default");

    static const char* const top_known[] = {
        "log_file", "log_level", "monitor_interval", "enable_monitor",
        "profile", "scheduler", "processes", "allow_hung_subs",
    };
    if (check_unknown_fields(root, top_known,
                             (int)(sizeof(top_known) / sizeof(top_known[0])),
                             "config") < 0) {
        cJSON_Delete(root);
        config_free(cfg);
        return NULL;
    }

#define CFG_FAIL() do { cJSON_Delete(root); config_free(cfg); return NULL; } while (0)

    if (get_string(root, "log_file", "config", cfg->log_file,
                   sizeof(cfg->log_file), 0) < 0) CFG_FAIL();
    if (get_int(root, "log_level", "config", 0, 10, &cfg->log_level) < 0) CFG_FAIL();
    if (get_int(root, "monitor_interval", "config", 0, 86400,
                &cfg->monitor_interval) < 0) CFG_FAIL();
    if (get_bool(root, "enable_monitor", "config", &cfg->enable_monitor) < 0) CFG_FAIL();
    {
        /* allow_hung_subs: topic 字符串数组，由 launcher 侧单独消费，
         * 此处只验形态，写错类型仍点名失败。 */
        const cJSON* jah = cJSON_GetObjectItemCaseSensitive(root, "allow_hung_subs");
        if (jah) {
            if (!cJSON_IsArray(jah)) {
                cfg_err("config.allow_hung_subs", "expected array of topic strings");
                CFG_FAIL();
            }
            const cJSON* t;
            cJSON_ArrayForEach(t, jah) {
                if (!cJSON_IsString(t) || !t->valuestring || !t->valuestring[0] ||
                    strlen(t->valuestring) >= sizeof(cfg->allow_hung_subs[0])) {
                    cfg_err("config.allow_hung_subs",
                            "entries must be non-empty strings within length limit");
                    CFG_FAIL();
                }
                if (cfg->allow_hung_subs_count >=
                    (int)(sizeof(cfg->allow_hung_subs) / sizeof(cfg->allow_hung_subs[0]))) {
                    char msg[160];
                    snprintf(msg, sizeof(msg),
                             "too many entries: %d declared, limit is %d",
                             cJSON_GetArraySize(jah),
                             (int)(sizeof(cfg->allow_hung_subs) /
                                   sizeof(cfg->allow_hung_subs[0])));
                    cfg_err("config.allow_hung_subs", msg);
                    CFG_FAIL();
                }
                snprintf(cfg->allow_hung_subs[cfg->allow_hung_subs_count++],
                         sizeof(cfg->allow_hung_subs[0]), "%s", t->valuestring);
            }
        }
    }
    if (get_string(root, "profile", "config", cfg->profile,
                   sizeof(cfg->profile), 0) < 0) CFG_FAIL();
    if (strcmp(cfg->profile, "default") != 0 &&
        strcmp(cfg->profile, "experimental") != 0 &&
        strcmp(cfg->profile, "hw") != 0) {
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "unknown profile '%s' (want default|experimental|hw)", cfg->profile);
        cfg_err("config.profile", msg);
        CFG_FAIL();
    }

    /* ── scheduler (global) ───────────────────────────── */
    const cJSON* jsch = cJSON_GetObjectItemCaseSensitive(root, "scheduler");
    if (jsch) {
        if (!cJSON_IsObject(jsch)) {
            cfg_err("config.scheduler", "expected object");
            CFG_FAIL();
        }
        static const char* const sch_known[] = {"mode", "worker_threads", "tick_us"};
        if (check_unknown_fields(jsch, sch_known, 3, "config.scheduler") < 0)
            CFG_FAIL();
        char mode[32] = {0};
        int has_mode = get_string(jsch, "mode", "config.scheduler",
                                  mode, sizeof(mode), 0);
        if (has_mode < 0) CFG_FAIL();
        if (has_mode == 1) {
            if (strcmp(mode, "choreo") == 0)       cfg->scheduler.mode = 1;
            else if (strcmp(mode, "classic") == 0) cfg->scheduler.mode = 0;
            else {
                char msg[96];
                snprintf(msg, sizeof(msg),
                         "unknown mode '%s' (want choreo|classic)", mode);
                cfg_err("config.scheduler.mode", msg);
                CFG_FAIL();
            }
        }
        if (get_int(jsch, "worker_threads", "config.scheduler", 0, 1024,
                    &cfg->scheduler.worker_threads) < 0) CFG_FAIL();
        if (get_int(jsch, "tick_us", "config.scheduler", 0, 10000000,
                    &cfg->scheduler.tick_us) < 0) CFG_FAIL();
    }

    /* ── processes ────────────────────────────────────── */
    const cJSON* jprocs = cJSON_GetObjectItemCaseSensitive(root, "processes");
    if (!jprocs) {
        cfg_err("config.processes",
                "required field missing (typo in field name?)");
        CFG_FAIL();
    }
    if (cJSON_IsArray(jprocs) && cJSON_GetArraySize(jprocs) == 0) {
        cfg_err("config.processes", "must not be empty (0-process pipeline)");
        CFG_FAIL();
    }
    if (jprocs) {
        if (!cJSON_IsArray(jprocs)) {
            cfg_err("config.processes", "expected array");
            CFG_FAIL();
        }
        int count = cJSON_GetArraySize(jprocs);
        cfg->processes = (ProcessConfig*)calloc((size_t)(count > 0 ? count : 1),
                                                sizeof(ProcessConfig));
        if (!cfg->processes) CFG_FAIL();
        cfg->process_count = 0;

        static const char* const proc_known[] = {
            "name", "library_path", "config_data", "priority", "auto_start",
            "publish", "subscribe", "depends", "params", "scheduling",
            "resources", "optional",
        };
        const cJSON* item;
        int idx = 0;
        cJSON_ArrayForEach(item, jprocs) {
            char path[64];
            snprintf(path, sizeof(path), "config.processes[%d]", idx++);
            if (!cJSON_IsObject(item)) {
                cfg_err(path, "expected object");
                CFG_FAIL();
            }
            if (check_unknown_fields(item, proc_known,
                                     (int)(sizeof(proc_known) / sizeof(proc_known[0])),
                                     path) < 0) CFG_FAIL();
            ProcessConfig* pc = &cfg->processes[cfg->process_count];
            pc->auto_start = true;   /* 缺省启动；显式 false 才 parked */
            pc->scheduling.cpuset_start = 0;
            pc->scheduling.cpuset_end = -1;

            if (get_string(item, "name", path, pc->name,
                           sizeof(pc->name), 1) < 0) CFG_FAIL();
            if (get_string(item, "library_path", path, pc->library_path,
                           sizeof(pc->library_path), 1) < 0) CFG_FAIL();
            if (get_string(item, "config_data", path, pc->config_data,
                           sizeof(pc->config_data), 0) < 0) CFG_FAIL();
            /* ⑥ has_priority: explicit priority (incl. 0) is recorded so
             * the host can refuse unimplemented scheduling intent instead
             * of guessing from a non-zero value. ⑤ strict parse stays. */
            pc->has_priority =
                cJSON_GetObjectItemCaseSensitive(item, "priority") != NULL;
            if (get_int(item, "priority", path, -1000, 1000, &pc->priority) < 0)
                CFG_FAIL();
            if (get_bool(item, "auto_start", path, &pc->auto_start) < 0) CFG_FAIL();
            /* ⑥ optional: default false = required node; explicit true
             * allows degraded start. Strict bool via ⑤ get_bool. */
            if (get_bool(item, "optional", path, &pc->optional) < 0) CFG_FAIL();

            /* 重名进程：WARN 点名不失败——存量 pipeline_windows.json 有
             * 整段重复的 monitor 条目，第一刀不擅自改存量配置；
             * 配置去重后应升为失败（见报告登记）。 */
            for (int k = 0; k < cfg->process_count; k++) {
                if (strcmp(cfg->processes[k].name, pc->name) == 0) {
                    fprintf(stderr,
                            "[config] WARN %s: duplicate process name '%s'\n",
                            path, pc->name);
                    break;
                }
            }

            if (parse_topics(pc, item, path) < 0) CFG_FAIL();

            /* depends */
            const cJSON* jdep = cJSON_GetObjectItemCaseSensitive(item, "depends");
            if (jdep) {
                if (!cJSON_IsArray(jdep)) {
                    char p[96]; snprintf(p, sizeof(p), "%s.depends", path);
                    cfg_err(p, "expected array");
                    CFG_FAIL();
                }
                int n = cJSON_GetArraySize(jdep);
                pc->depends_declared_count = n;  /* ⑥ declared count */
                if (n > PROC_MAX_DEPS) {
                    char p[96], msg[192];
                    snprintf(p, sizeof(p), "%s.depends", path);
                    snprintf(msg, sizeof(msg),
                             "too many entries: %d depends declared by "
                             "node '%s', limit is %d (would be truncated)",
                             n, pc->name, PROC_MAX_DEPS);
                    cfg_err(p, msg);
                    CFG_FAIL();
                }
                for (int k = 0; k < n; k++) {
                    const cJSON* jd = cJSON_GetArrayItem(jdep, k);
                    if (!cJSON_IsString(jd) || !jd->valuestring ||
                        !jd->valuestring[0] ||
                        strlen(jd->valuestring) >= sizeof(pc->depends[k])) {
                        char p[96]; snprintf(p, sizeof(p), "%s.depends[%d]", path, k);
                        cfg_err(p, "expected non-empty string within length limit");
                        CFG_FAIL();
                    }
                    snprintf(pc->depends[k], sizeof(pc->depends[k]),
                             "%s", jd->valuestring);
                    pc->depends_count++;
                }
            }

            /* resources */
            const cJSON* jres = cJSON_GetObjectItemCaseSensitive(item, "resources");
            if (jres) {
                pc->has_resources = true;  /* ⑥ explicit declaration */
                char rp[96];
                snprintf(rp, sizeof(rp), "%s.resources", path);
                if (!cJSON_IsObject(jres)) { cfg_err(rp, "expected object"); CFG_FAIL(); }
                static const char* const res_known[] = {
                    "max_memory_mb", "max_cpu_percent"};
                if (check_unknown_fields(jres, res_known, 2, rp) < 0) CFG_FAIL();
                if (get_int(jres, "max_memory_mb", rp, 0, 1048576,
                            &pc->resources.max_memory_mb) < 0) CFG_FAIL();
                if (get_int(jres, "max_cpu_percent", rp, 0, 10000,
                            &pc->resources.max_cpu_percent) < 0) CFG_FAIL();
            }

            /* 绑键身份由 library 推导（R7），不绑实例名。 */
            char node_identity[64];
            derive_node_identity(pc->name, pc->library_path,
                                 node_identity, sizeof(node_identity));
            /* params：内嵌对象或转义 JSON 字符串两种形态都支持；
             * 其他类型 / 超长严格报错，不静默丢弃或截断。 */
            const cJSON* jprm = cJSON_GetObjectItemCaseSensitive(item, "params");
            if (jprm) {
                char pp[96];
                snprintf(pp, sizeof(pp), "%s.params", path);
                if (cJSON_IsObject(jprm)) {
                    if (check_params_keys(jprm, pp, 0, node_identity) < 0) CFG_FAIL();
                    char* ps = cJSON_PrintUnformatted(jprm);
                    if (!ps) { cfg_err(pp, "cannot serialize params object"); CFG_FAIL(); }
                    if (strlen(ps) >= sizeof(pc->params)) {
                        free(ps);
                        cfg_err(pp, "params too long (would be truncated)");
                        CFG_FAIL();
                    }
                    snprintf(pc->params, sizeof(pc->params), "%s", ps);
                    free(ps);
                } else if (cJSON_IsString(jprm) && jprm->valuestring) {
                    if (strlen(jprm->valuestring) >= sizeof(pc->params)) {
                        cfg_err(pp, "params too long (would be truncated)");
                        CFG_FAIL();
                    }
                    /* 字符串形态必须是合法 JSON 对象，不把垃圾留给节点
                     * init 时静默退回硬编码默认值。 */
                    const char* pend = NULL;
                    cJSON* pj = cJSON_ParseWithOpts(jprm->valuestring, &pend, 0);
                    int pok = pj && cJSON_IsObject(pj);
                    if (pok && pend) {
                        while (*pend==' '||*pend=='\t'||*pend=='\n'||*pend=='\r') pend++;
                        pok = *pend == '\0';
                    }
                    /* 字符串形态同样查重复键与键名拼写（R3：此前
                     * {"pid_kp":1,"pid_kp":999} 静默加载取第一个）。 */
                    if (pok && (check_duplicate_keys(pj, pp) < 0 ||
                                check_params_keys(pj, pp, 0, node_identity) < 0)) {
                        cJSON_Delete(pj);
                        CFG_FAIL();   /* 具体原因已由检查函数点名 */
                    }
                    if (pj) cJSON_Delete(pj);
                    if (!pok) {
                        cfg_err(pp, "params string must be a valid JSON object");
                        CFG_FAIL();
                    }
                    snprintf(pc->params, sizeof(pc->params), "%s", jprm->valuestring);
                } else {
                    cfg_err(pp, "expected object or JSON string");
                    CFG_FAIL();
                }
            }

            if (parse_scheduling(pc, item, path) < 0) CFG_FAIL();

            cfg->process_count++;
        }
    }

    cJSON_Delete(root);
    return cfg;
#undef CFG_FAIL
}

/* publish/subscribe 共用 qos 解析：订阅侧 qos 此前在 known 名单里
 * 却从不解析，写错全吞（R2 修）。 */
static int parse_qos(TopicDecl* td, const cJSON* jt, const char* tp) {
    const cJSON* jqos = cJSON_GetObjectItemCaseSensitive(jt, "qos");
    if (!jqos) return 0;
    char qp[160];
    snprintf(qp, sizeof(qp), "%s.qos", tp);
    if (!cJSON_IsObject(jqos)) { cfg_err(qp, "expected object"); return -1; }
    static const char* const qos_known[] = {
        "depth", "policy", "reliability", "deadline_ms", "lifespan_ms"};
    if (check_unknown_fields(jqos, qos_known, 5, qp) < 0) return -1;
    if (get_int(jqos, "depth", qp, 0, 1000000, &td->qos_depth) < 0) return -1;
    if (get_string(jqos, "policy", qp, td->qos_policy,
                   sizeof(td->qos_policy), 0) < 0) return -1;
    if (td->qos_policy[0] &&
        strcmp(td->qos_policy, "drop_oldest") != 0 &&
        strcmp(td->qos_policy, "drop_latest") != 0 &&
        strcmp(td->qos_policy, "block") != 0) {
        char msg[96], fp[192];
        snprintf(msg, sizeof(msg), "unknown policy '%s'", td->qos_policy);
        snprintf(fp, sizeof(fp), "%s.policy", qp);
        cfg_err(fp, msg);
        return -1;
    }
    if (get_string(jqos, "reliability", qp, td->qos_reliability,
                   sizeof(td->qos_reliability), 0) < 0) return -1;
    if (td->qos_reliability[0] &&
        strcmp(td->qos_reliability, "best_effort") != 0 &&
        strcmp(td->qos_reliability, "reliable") != 0) {
        char msg[96], fp[192];
        snprintf(msg, sizeof(msg), "unknown reliability '%s'", td->qos_reliability);
        snprintf(fp, sizeof(fp), "%s.reliability", qp);
        cfg_err(fp, msg);
        return -1;
    }
    if (get_int(jqos, "deadline_ms", qp, 0, 3600000, &td->qos_deadline_ms) < 0)
        return -1;
    if (get_int(jqos, "lifespan_ms", qp, 0, 3600000, &td->qos_lifespan_ms) < 0)
        return -1;
    return 0;
}

static int parse_topics(ProcessConfig* pc, const cJSON* item, const char* path) {
    /* publish */
    const cJSON* jpub = cJSON_GetObjectItemCaseSensitive(item, "publish");
    if (jpub) {
        char pp[96];
        snprintf(pp, sizeof(pp), "%s.publish", path);
        if (!cJSON_IsArray(jpub)) { cfg_err(pp, "expected array"); return -1; }
        int n = cJSON_GetArraySize(jpub);
        pc->publish_declared_count = n;  /* ⑥ declared count */
        if (n > PROC_MAX_TOPICS) {
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "too many entries: %d publish topics declared by "
                     "node '%s', limit is %d (would be truncated)",
                     n, pc->name, PROC_MAX_TOPICS);
            cfg_err(pp, msg);
            return -1;
        }
        static const char* const pub_known[] = {"topic", "type", "qos"};
        for (int k = 0; k < n; k++) {
            const cJSON* jt = cJSON_GetArrayItem(jpub, k);
            char tp[128];
            snprintf(tp, sizeof(tp), "%s[%d]", pp, k);
            if (!cJSON_IsObject(jt)) { cfg_err(tp, "expected object"); return -1; }
            if (check_unknown_fields(jt, pub_known, 3, tp) < 0) return -1;
            TopicDecl* td = &pc->publish[pc->publish_count];
            if (get_string(jt, "topic", tp, td->topic, sizeof(td->topic), 1) < 0)
                return -1;
            if (get_string(jt, "type", tp, td->type, sizeof(td->type), 0) < 0)
                return -1;
            if (parse_qos(td, jt, tp) < 0) return -1;
            pc->publish_count++;
        }
    }

    /* subscribe */
    const cJSON* jsub = cJSON_GetObjectItemCaseSensitive(item, "subscribe");
    if (jsub) {
        char sp[96];
        snprintf(sp, sizeof(sp), "%s.subscribe", path);
        if (!cJSON_IsArray(jsub)) { cfg_err(sp, "expected array"); return -1; }
        int n = cJSON_GetArraySize(jsub);
        pc->subscribe_declared_count = n;  /* ⑥ declared count */
        if (n > PROC_MAX_TOPICS) {
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "too many entries: %d subscribe topics declared by "
                     "node '%s', limit is %d (would be truncated)",
                     n, pc->name, PROC_MAX_TOPICS);
            cfg_err(sp, msg);
            return -1;
        }
        static const char* const sub_known[] = {"topic", "type", "remap", "qos"};
        for (int k = 0; k < n; k++) {
            const cJSON* jt = cJSON_GetArrayItem(jsub, k);
            char tp[128];
            snprintf(tp, sizeof(tp), "%s[%d]", sp, k);
            TopicDecl* td = &pc->subscribe[pc->subscribe_count];
            if (cJSON_IsString(jt) && jt->valuestring) {
                if (!jt->valuestring[0] ||
                    strlen(jt->valuestring) >= sizeof(td->topic)) {
                    cfg_err(tp, "topic name empty or too long");
                    return -1;
                }
                snprintf(td->topic, sizeof(td->topic), "%s", jt->valuestring);
            } else if (cJSON_IsObject(jt)) {
                if (check_unknown_fields(jt, sub_known, 4, tp) < 0) return -1;
                if (get_string(jt, "topic", tp, td->topic,
                               sizeof(td->topic), 1) < 0) return -1;
                if (get_string(jt, "type", tp, td->type,
                               sizeof(td->type), 0) < 0) return -1;
                if (get_string(jt, "remap", tp, td->remap,
                               sizeof(td->remap), 0) < 0) return -1;
                if (parse_qos(td, jt, tp) < 0) return -1;
            } else {
                cfg_err(tp, "expected topic string or object");
                return -1;
            }
            pc->subscribe_count++;
        }
    }
    return 0;
}

static int parse_scheduling(ProcessConfig* pc, const cJSON* item, const char* path) {
    const cJSON* jsched = cJSON_GetObjectItemCaseSensitive(item, "scheduling");
    if (!jsched) return 0;
    pc->has_scheduling = true;  /* ⑥ explicit declaration */
    char sp[96];
    snprintf(sp, sizeof(sp), "%s.scheduling", path);
    if (!cJSON_IsObject(jsched)) { cfg_err(sp, "expected object"); return -1; }
    static const char* const sched_known[] = {
        "priority", "max_frequency_hz", "cpu_affinity", "cpuset"};
    if (check_unknown_fields(jsched, sched_known, 4, sp) < 0) return -1;

    const cJSON* jp = cJSON_GetObjectItemCaseSensitive(jsched, "priority");
    if (jp) {
        char pp[128];
        snprintf(pp, sizeof(pp), "%s.priority", sp);
        if (cJSON_IsString(jp) && jp->valuestring) {
            if      (strcmp(jp->valuestring, "critical") == 0) pc->scheduling.priority = 3;
            else if (strcmp(jp->valuestring, "high") == 0)     pc->scheduling.priority = 2;
            else if (strcmp(jp->valuestring, "normal") == 0)   pc->scheduling.priority = 1;
            else if (strcmp(jp->valuestring, "low") == 0)      pc->scheduling.priority = 0;
            else {
                char msg[96];
                snprintf(msg, sizeof(msg), "unknown priority '%s' "
                         "(want low|normal|high|critical)", jp->valuestring);
                cfg_err(pp, msg);
                return -1;
            }
        } else if (cJSON_IsNumber(jp)) {
            if (get_int(jsched, "priority", sp, 0, 3,
                        &pc->scheduling.priority) < 0) return -1;
        } else {
            cfg_err(pp, "expected string or integer 0..3");
            return -1;
        }
    }

    const cJSON* jfreq = cJSON_GetObjectItemCaseSensitive(jsched, "max_frequency_hz");
    if (jfreq) {
        if (!cJSON_IsNumber(jfreq) || !isfinite(jfreq->valuedouble) ||
            jfreq->valuedouble < 0) {
            char pp[128];
            snprintf(pp, sizeof(pp), "%s.max_frequency_hz", sp);
            cfg_err(pp, "expected finite number >= 0");
            return -1;
        }
        pc->scheduling.max_frequency_hz = jfreq->valuedouble;
    }

    const cJSON* jaff = cJSON_GetObjectItemCaseSensitive(jsched, "cpu_affinity");
    if (jaff) {
        char pp[128];
        snprintf(pp, sizeof(pp), "%s.cpu_affinity", sp);
        if (cJSON_IsArray(jaff)) {
            int n = cJSON_GetArraySize(jaff);
            for (int k = 0; k < n; k++) {
                const cJSON* ji = cJSON_GetArrayItem(jaff, k);
                if (!cJSON_IsNumber(ji) || !isfinite(ji->valuedouble) ||
                    ji->valuedouble != trunc(ji->valuedouble) ||
                    ji->valuedouble < 0 || ji->valuedouble > 63) {
                    cfg_err(pp, "core index must be integer 0..63");
                    return -1;
                }
                pc->scheduling.cpu_affinity_mask |= (1ULL << (int)ji->valuedouble);
            }
        } else if (cJSON_IsNumber(jaff) && isfinite(jaff->valuedouble) &&
                   jaff->valuedouble >= 0 &&
                   jaff->valuedouble == trunc(jaff->valuedouble) &&
                   jaff->valuedouble <= 9007199254740991.0) {
            /* bitmask 须整数且 ≤2^53-1（double 精确整数上限），
             * 更大的掩码用数组形态写，不静默丢精度。 */
            pc->scheduling.cpu_affinity_mask = (uint64_t)jaff->valuedouble;
        } else {
            cfg_err(pp, "expected array of core indices or bitmask number");
            return -1;
        }
    }

    const cJSON* jset = cJSON_GetObjectItemCaseSensitive(jsched, "cpuset");
    if (jset) {
        char pp[128];
        snprintf(pp, sizeof(pp), "%s.cpuset", sp);
        if (!cJSON_IsString(jset) || !jset->valuestring || !jset->valuestring[0]) {
            cfg_err(pp, "expected string like \"0-3\" or \"0,2,4\"");
            return -1;
        }
        /* 严格解析 "0-3" 或 "0,2,4"，解析不干净就报错，不静默忽略 */
        const char* s = jset->valuestring;
        char* end = NULL;
        long first = strtol(s, &end, 10);
        if (end == s || first < 0 || first > 63) {
            cfg_err(pp, "invalid cpuset");
            return -1;
        }
        if (*end == '-') {
            char* end2 = NULL;
            long last = strtol(end + 1, &end2, 10);
            if (end2 == end + 1 || *end2 != '\0' || last < first || last > 63) {
                cfg_err(pp, "invalid cpuset range");
                return -1;
            }
            pc->scheduling.cpuset_start = (int)first;
            pc->scheduling.cpuset_end = (int)last;
            for (long c = first; c <= last; c++)
                pc->scheduling.cpu_affinity_mask |= (1ULL << c);
        } else {
            pc->scheduling.cpuset_start = (int)first;
            pc->scheduling.cpuset_end = (int)first;
            pc->scheduling.cpu_affinity_mask |= (1ULL << first);
            while (*end == ',') {
                char* end2 = NULL;
                long core = strtol(end + 1, &end2, 10);
                if (end2 == end + 1 || core < 0 || core > 63) {
                    cfg_err(pp, "invalid cpuset list");
                    return -1;
                }
                if (core > pc->scheduling.cpuset_end)
                    pc->scheduling.cpuset_end = (int)core;
                pc->scheduling.cpu_affinity_mask |= (1ULL << core);
                end = end2;
            }
            if (*end != '\0') {
                cfg_err(pp, "invalid cpuset");
                return -1;
            }
        }
    }
    return 0;
}

void config_free(LauncherConfig* config) {
    if (!config) return;
    if (config->processes) free(config->processes);
    free(config);
}

int config_save(const LauncherConfig* config, const char* config_file) {
    if (!config || !config_file) return ERR_INVALID_PARAM;
    /* 非法枚举值拒绝保存，不静默写成 classic/low/default 冒充往返等价。 */
    if (config->scheduler.mode != 0 && config->scheduler.mode != 1)
        return ERR_INVALID_PARAM;
    if (config->profile[0] &&
        strcmp(config->profile, "default") != 0 &&
        strcmp(config->profile, "experimental") != 0 &&
        strcmp(config->profile, "hw") != 0)
        return ERR_INVALID_PARAM;
    for (int i = 0; i < config->process_count; i++) {
        int pr = config->processes[i].scheduling.priority;
        if (pr < 0 || pr > 3) return ERR_INVALID_PARAM;
    }

    cJSON* root = cJSON_CreateObject();
    if (!root) return ERR_INVALID_PARAM;

    cJSON_AddStringToObject(root, "log_file", config->log_file);
    cJSON_AddNumberToObject(root, "log_level", config->log_level);
    cJSON_AddNumberToObject(root, "monitor_interval", config->monitor_interval);
    cJSON_AddBoolToObject(root, "enable_monitor", config->enable_monitor);
    cJSON_AddStringToObject(root, "profile",
                            config->profile[0] ? config->profile : "default");
    if (config->allow_hung_subs_count > 0) {
        cJSON* jah = cJSON_CreateArray();
        for (int i = 0; i < config->allow_hung_subs_count; i++)
            cJSON_AddItemToArray(jah, cJSON_CreateString(config->allow_hung_subs[i]));
        cJSON_AddItemToObject(root, "allow_hung_subs", jah);
    }

    /* scheduler global */
    cJSON* jsch = cJSON_CreateObject();
    cJSON_AddStringToObject(jsch, "mode", config->scheduler.mode == 1 ? "choreo" : "classic");
    cJSON_AddNumberToObject(jsch, "worker_threads", config->scheduler.worker_threads);
    cJSON_AddNumberToObject(jsch, "tick_us", config->scheduler.tick_us);
    cJSON_AddItemToObject(root, "scheduler", jsch);

    cJSON* jprocs = cJSON_CreateArray();
    for (int i = 0; i < config->process_count; i++) {
        const ProcessConfig* pc = &config->processes[i];
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", pc->name);
        cJSON_AddStringToObject(item, "library_path", pc->library_path);
        cJSON_AddStringToObject(item, "config_data", pc->config_data);
        if (pc->has_priority)
            cJSON_AddNumberToObject(item, "priority", pc->priority);
        cJSON_AddBoolToObject(item, "auto_start", pc->auto_start);
        if (pc->optional)
            cJSON_AddBoolToObject(item, "optional", true);

        /* scheduling：只在显式声明过时才写回。旧实现无条件写 scheduling
         * 对象，往返后「声明过」与「没声明」不可区分，宿主的未实现字段
         * 报错会被自己保存的配置触发。 */
        if (pc->has_scheduling) {
        cJSON* js = cJSON_CreateObject();
        const char* pname = (pc->scheduling.priority == 3) ? "critical" :
                            (pc->scheduling.priority == 2) ? "high" :
                            (pc->scheduling.priority == 1) ? "normal" : "low";
        cJSON_AddStringToObject(js, "priority", pname);
        if (pc->scheduling.max_frequency_hz > 0)
            cJSON_AddNumberToObject(js, "max_frequency_hz", pc->scheduling.max_frequency_hz);
        if (pc->scheduling.cpu_affinity_mask != 0)
            cJSON_AddNumberToObject(js, "cpu_affinity", (double)pc->scheduling.cpu_affinity_mask);
        cJSON_AddItemToObject(item, "scheduling", js);
        }

        /* resources：只在显式声明过时写回（与 scheduling 同口径，
         * 否则往返后宿主未实现字段报错会被自己保存的配置触发） */
        if (pc->has_resources) {
            cJSON* jr = cJSON_CreateObject();
            if (pc->resources.max_memory_mb > 0)
                cJSON_AddNumberToObject(jr, "max_memory_mb", pc->resources.max_memory_mb);
            if (pc->resources.max_cpu_percent > 0)
                cJSON_AddNumberToObject(jr, "max_cpu_percent", pc->resources.max_cpu_percent);
            cJSON_AddItemToObject(item, "resources", jr);
        }

        /* publish topics */
        if (pc->publish_count > 0) {
            cJSON* jp = cJSON_CreateArray();
            for (int k = 0; k < pc->publish_count; k++) {
                cJSON* jt = cJSON_CreateObject();
                cJSON_AddStringToObject(jt, "topic", pc->publish[k].topic);
                if (pc->publish[k].type[0])
                    cJSON_AddStringToObject(jt, "type", pc->publish[k].type);
                if (pc->publish[k].qos_depth > 0 || pc->publish[k].qos_policy[0]
                    || pc->publish[k].qos_deadline_ms > 0 || pc->publish[k].qos_reliability[0]) {
                    cJSON* jq = cJSON_CreateObject();
                    if (pc->publish[k].qos_depth > 0)
                        cJSON_AddNumberToObject(jq, "depth", pc->publish[k].qos_depth);
                    if (pc->publish[k].qos_policy[0])
                        cJSON_AddStringToObject(jq, "policy", pc->publish[k].qos_policy);
                    if (pc->publish[k].qos_reliability[0])
                        cJSON_AddStringToObject(jq, "reliability", pc->publish[k].qos_reliability);
                    if (pc->publish[k].qos_deadline_ms > 0)
                        cJSON_AddNumberToObject(jq, "deadline_ms", pc->publish[k].qos_deadline_ms);
                    if (pc->publish[k].qos_lifespan_ms > 0)
                        cJSON_AddNumberToObject(jq, "lifespan_ms", pc->publish[k].qos_lifespan_ms);
                    cJSON_AddItemToObject(jt, "qos", jq);
                }
                cJSON_AddItemToArray(jp, jt);
            }
            cJSON_AddItemToObject(item, "publish", jp);
        }

        /* subscribe topics */
        if (pc->subscribe_count > 0) {
            cJSON* jsb = cJSON_CreateArray();
            for (int k = 0; k < pc->subscribe_count; k++) {
                const TopicDecl* td = &pc->subscribe[k];
                int has_qos = td->qos_depth > 0 || td->qos_policy[0] ||
                              td->qos_deadline_ms > 0 || td->qos_lifespan_ms > 0 ||
                              td->qos_reliability[0];
                if (td->remap[0] || td->type[0] || has_qos) {
                    cJSON* jt = cJSON_CreateObject();
                    cJSON_AddStringToObject(jt, "topic", td->topic);
                    if (td->type[0]) cJSON_AddStringToObject(jt, "type", td->type);
                    if (td->remap[0]) cJSON_AddStringToObject(jt, "remap", td->remap);
                    if (has_qos) {
                        cJSON* jq = cJSON_CreateObject();
                        if (td->qos_depth > 0)
                            cJSON_AddNumberToObject(jq, "depth", td->qos_depth);
                        if (td->qos_policy[0])
                            cJSON_AddStringToObject(jq, "policy", td->qos_policy);
                        if (td->qos_reliability[0])
                            cJSON_AddStringToObject(jq, "reliability", td->qos_reliability);
                        if (td->qos_deadline_ms > 0)
                            cJSON_AddNumberToObject(jq, "deadline_ms", td->qos_deadline_ms);
                        if (td->qos_lifespan_ms > 0)
                            cJSON_AddNumberToObject(jq, "lifespan_ms", td->qos_lifespan_ms);
                        cJSON_AddItemToObject(jt, "qos", jq);
                    }
                    cJSON_AddItemToArray(jsb, jt);
                } else {
                    cJSON_AddItemToArray(jsb, cJSON_CreateString(td->topic));
                }
            }
            cJSON_AddItemToObject(item, "subscribe", jsb);
        }

        /* depends */
        if (pc->depends_count > 0) {
            cJSON* jd = cJSON_CreateArray();
            for (int k = 0; k < pc->depends_count; k++)
                cJSON_AddItemToArray(jd, cJSON_CreateString(pc->depends[k]));
            cJSON_AddItemToObject(item, "depends", jd);
        }

        /* params */
        if (pc->params[0]) {
            cJSON* jpm = cJSON_Parse(pc->params);
            if (jpm) {
                cJSON_AddItemToObject(item, "params", jpm);
            } else {
                cJSON_AddStringToObject(item, "params", pc->params);
            }
        }

        cJSON_AddItemToArray(jprocs, item);
    }
    cJSON_AddItemToObject(root, "processes", jprocs);

    char* str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!str) return ERR_INVALID_PARAM;

    /* 原子覆写：mkstemp 同目录随机临时文件（不跟随预置 symlink、
     * 0600 出生），写全+fsync 后 rename，再 fsync 目录；任一步失败
     * ERR_IO 并清临时文件，不恒报成功。 */
    char tmp_path[512];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmpXXXXXX", config_file) >=
        (int)sizeof(tmp_path)) {
        free(str);
        return ERR_INVALID_PARAM;
    }
#if defined(_WIN32)
    FILE* f = fopen(tmp_path, "wx");
    if (!f) { free(str); return ERR_IO; }
    int ok = fputs(str, f) >= 0 && fflush(f) == 0;
    if (fclose(f) != 0) ok = 0;
#else
    int fd = mkstemp(tmp_path);
    if (fd < 0) { free(str); return ERR_IO; }
    FILE* f = fdopen(fd, "w");
    if (!f) { close(fd); remove(tmp_path); free(str); return ERR_IO; }
    int ok = fputs(str, f) >= 0 && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = 0;
#endif
    free(str);
    if (!ok || rename(tmp_path, config_file) != 0) {
        remove(tmp_path);
        return ERR_IO;
    }
#if !defined(_WIN32)
    /* fsync 父目录，rename 本身落盘 */
    char dir_path[512];
    snprintf(dir_path, sizeof(dir_path), "%s", config_file);
    char* slash = strrchr(dir_path, '/');
    const char* dir = ".";
    if (slash == dir_path) dir = "/";
    else if (slash) { *slash = '\0'; dir = dir_path; }
    int dfd = open(dir, O_RDONLY);
    if (dfd >= 0) { fsync(dfd); close(dfd); }
#endif
    return 0;
}
