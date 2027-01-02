/**
 * npc_ai.cpp — NPC AI 实现
 *
 * IDM 跟车模型（简化版，来自设计文档 §4.2）：
 *   safe_gap = base + v * time
 *   gap_error = gap - safe_gap
 *   if gap_error > 0:  v_desired = min(v + accel_rate*dt, target_v)
 *   else:              v_desired = max(0, v - brake*exp(-gap_error/2)*dt)
 *
 * 横向（位置）：NPC 不再用世界系直线积分（那样道路一拐弯车就飞出路网），
 * 改为沿 **中央 route** 的累计 s 推进，每步 frenet_to_world 反算世界坐标，
 * 严格贴道路几何行驶；到 route 末端回收到 ego 附近形成持续车流。
 * esmini/route 缺失时退回旧的直线积分，保证不退化（见 step_npc_vehicle 第 5 步）。
 *
 * 前车搜索：同车道（route 模式看横向 offset + 方向；旧模式看 lane_id/Δy），
 * 前方（route 模式沿 route_s，旧模式沿 Δx）、最近。
 */

#include "npc_ai.h"
#include "npc_yield.h"
#include "physics.h"
#include "road_network.h"
#include "route.h"
#include "lane_frenet.h"   /* C-2: 共享车道中心横向偏移公式 */
#include "offroute_continue.h"
#include "logger.h"        /* M3 临时诊断 */

#include <algorithm>
#include <cmath>
#include "sim_rng.h"  /* 自持 RNG：M3 路口转向意图，不碰全局 rand() */

namespace flowsim {

/* 模块自持 RNG（只有路口转向意图用）。seed 由 flowsim init 按场景 seed 播种；
 * 与全局 rand() 隔离后，其他节点的 srand(42) 不再改变 NPC 的意图序列。 */
static SimRng g_npc_rng = {0x9E3779B97F4A7C15ULL};

void npc_ai_seed_rng(uint64_t seed) {
    sim_rng_seed(&g_npc_rng, seed);
}

/* ── 稳定道路切线航向 ──
 * esmini 对 lane_id=0（type="none" 参考线）RM_SetLanePosition/world 可能返回
 * h=0 或 h=π（无行驶方向），对向 NPC 路径又强制 +π → heading 每帧在 0/π 间翻转，
 * motion_direction / temporal Δheading invariant 必炸（弯道 road_network 场景必现）。
 * 用中心线两点差分的几何切线，再按 route_dir 取 ±s 方向，与 lane 驾驶方向解耦。 */
static bool road_tangent_heading(FlowRoadNetwork& roads, int rid, double s,
                                 double offset, int route_dir, double& out_h) {
    return compute_road_tangent_heading(roads, rid, s, offset, route_dir, out_h);
}

/* 落位后 heading 对齐：offroute 落位残差未对齐切线时，后续 tick 不无条件
 * 覆写 snap，而是以 0.6 rad/s 向当前道路切线限速渐变（切线随位置更新，
 * 弯道上目标同步移动）；对齐后清标记回正常覆写。vx/vy 始终跟随实际
 * heading，保证 Δheading 与速度方向一致。 */
static void apply_road_heading(Entity& npc, double target_h, double dt) {
    if (npc.offroute_heading_align) {
        bool aligned = false;
        npc.heading = offroute_blend_heading(npc.heading, target_h, dt,
                                             aligned);
        if (aligned) {
            npc.offroute_heading_align = false;
        }
    } else {
        npc.heading = target_h;
    }
    npc.vx = npc.speed * std::cos(npc.heading);
    npc.vy = npc.speed * std::sin(npc.heading);
}

/* ── 判断两车是否同车道 ── */
static bool same_lane(const Entity& a, const Entity& b, const NpcAiConfig& cfg) {
    // 高程隔离：不同层（地面/高架/地下）永不算同车道
    if (std::fabs(a.z - b.z) > 2.2) return false;
    // route 模式：同方向 + 横向偏移接近（沿车道行驶，offset 就是车道横向位置）
    if (a.route_dir != 0 && b.route_dir != 0) {
        return a.route_dir == b.route_dir &&
               std::fabs(a.offset - b.offset) < cfg.same_lane_tol;
    }
    // 旧格式：road_id/lane_id 严格匹配。
    // P2 修复：原 `road_id > 0` 漏掉 road_id == 0 的合法道路（OpenDRIVE 允许
    // road id 从 0 起，straight_road.json 的 edges[0].id 即为 0；road_network.cpp
    // 的 world_to_frenet 也以 road_id >= 0 判定合法）。改为 `>= 0` 与
    // flowsim_node.cpp::spawn_npc / road_network.cpp::world_to_frenet 一致。
    if (a.road_id >= 0 && b.road_id >= 0 && a.lane_id != 0 && b.lane_id != 0) {
        if (a.road_id != b.road_id || a.lane_id != b.lane_id) return false;
        if (a.parked_fixed || b.parked_fixed) {
            return std::fabs(a.offset - b.offset) < cfg.same_lane_tol;
        }
        return true;
    }
    // 更旧：横向距离 < 容差
    return std::fabs(a.y - b.y) < cfg.same_lane_tol;
}

/* ── 找同车道/入侵走廊最近前车（并输出统一计算的纵向间距 out_gap） ── */
static EntityId find_lead(const Entity& npc, const EntityPool& pool,
                          const NpcAiConfig& cfg, bool ego_maneuvering,
                          double* out_gap) {
    EntityId   best     = INVALID_ENTITY;
    double     best_gap = 1e9;
    for (int i = 0; i < pool.size(); ++i) {
        const Entity& o = pool[i];
        if (!o.active || &o == &npc) continue;
        if (!o.is_vehicle() && o.type != EntityType::Pedestrian) continue;

        bool is_same_lane = false;
        if (o.type != EntityType::Pedestrian) {
            const bool in_target_corridor =
                (npc.state == NpcState::LaneChange || npc.state == NpcState::CutIn) &&
                npc.route_dir != 0 && o.route_dir == npc.route_dir &&
                std::fabs(o.offset - npc.target_offset) < cfg.same_lane_tol;
            is_same_lane = same_lane(npc, o, cfg) || in_target_corridor;
        }

        double gap = 1e9;
        if (!compute_corridor_lead_gap(npc, o, is_same_lane, ego_maneuvering,
                                       cfg.look_ahead, gap)) {
            continue;
        }
        if (gap < best_gap) {
            best_gap = gap;
            best = i;
        }
    }
    if (out_gap) *out_gap = best_gap;
    return best;
}

/* ── IDM 期望速度 ── */
static double idm_desired_speed(double v, double gap, double target_v,
                                const NpcAiConfig& cfg, double dt,
                                double gap_time_scale = 1.0) {
    double safe_gap = cfg.idm_safe_gap_base + v * (cfg.idm_safe_gap_time * gap_time_scale);
    double gap_error = gap - safe_gap;
    if (gap_error > 0) {
        // 间距充足：平稳加速到 target_v
        return std::min(v + cfg.accel_rate * dt, target_v);
    }
    // 间距不足：减速，gap_error 越负刹车越猛；钳到物理 ABS 上限
    // 11.5 m/s²（指数项无界时实测 -12.59 触 temporal invariant
    // ACCEL_MIN=-12.5，park actor24；真车也刹不出更大减速度）。
    double brake = std::min(11.5,
        cfg.follow_decel_factor * std::exp(-gap_error / 2.0));
    return std::max(0.0, v - brake * dt);
}

/* ── MOBIL 辅助：在指定车道找前车（leader） ──
 * 返回实体索引，未找到返回 INVALID_ENTITY。 */
static EntityId find_leader_in_lane(const Entity& npc, double lane_offset,
                                    const EntityPool& pool, const NpcAiConfig& cfg,
                                    double& out_gap) {
    EntityId best = INVALID_ENTITY;
    double best_gap = 1e9;
    out_gap = 1e9;
    for (int i = 0; i < pool.size(); ++i) {
        const Entity& o = pool[i];
        if (!o.active || &o == &npc) continue;
        if (!o.is_vehicle()) continue;
        if (std::fabs(o.z - npc.z) > 2.2) continue;
        if (o.route_dir != npc.route_dir) continue;
        if (std::fabs(o.offset - lane_offset) >= cfg.same_lane_tol) continue;
        double ahead = (o.route_s - npc.route_s) * (double)npc.route_dir;
        if (ahead <= 0) continue;
        if (!is_route_lead_physically_consistent(npc, o, ahead)) continue;
        double gap = ahead - (o.length * 0.5 + npc.length * 0.5);
        if (gap < best_gap && gap < cfg.look_ahead) {
            best_gap = gap;
            best = i;
        }
    }
    if (best != INVALID_ENTITY) out_gap = best_gap;
    return best;
}

/* ── MOBIL 辅助：在指定车道找后车（follower） ──
 * 返回实体索引，未找到返回 INVALID_ENTITY。 */
static EntityId find_follower_in_lane(const Entity& npc, double lane_offset,
                                      const EntityPool& pool, const NpcAiConfig& cfg,
                                      double& out_gap) {
    EntityId best = INVALID_ENTITY;
    double best_gap = 1e9;
    out_gap = 1e9;
    for (int i = 0; i < pool.size(); ++i) {
        const Entity& o = pool[i];
        if (!o.active || &o == &npc) continue;
        if (!o.is_vehicle()) continue;
        if (std::fabs(o.z - npc.z) > 2.2) continue;
        if (o.route_dir != npc.route_dir) continue;
        if (std::fabs(o.offset - lane_offset) >= cfg.same_lane_tol) continue;
        double behind = (npc.route_s - o.route_s) * (double)npc.route_dir;
        if (behind <= 0) continue;
        if (!is_route_lead_physically_consistent(npc, o, -behind)) continue;
        double gap = behind - (o.length * 0.5 + npc.length * 0.5);
        if (gap < best_gap && gap < cfg.mobil_back_look) {
            best_gap = gap;
            best = i;
        }
    }
    if (best != INVALID_ENTITY) out_gap = best_gap;
    return best;
}

/* ── MOBIL 辅助：计算 IDM 加速度（给定前车和间距） ──
 * 无前车时返回 target_vx 对应的自由巡航加速度。 */
/* 标准 IDM 自由流加速项：a_max·(1 − (v/v0)^4)。
 * 旧实现 min(a_max,(v0−v)/0.5) 在 v0<v 时返回未标定的大负加速度（如 v=10、
 * v0=5 → −10 m/s²），且无 lead 分支在 v>v0 时干脆返回 0 从不减速。标准项在
 * v<v0 平滑趋近 a_max、v>v0 平滑给出减速。v0<=0（目标停车）给全力减速避免除零。 */
static double idm_free_accel(double v, double v0, double accel_rate) {
    if (v0 <= 0.01) return -accel_rate;
    double r = v / v0;
    return accel_rate * (1.0 - r * r * r * r);
}

static double mobil_idm_accel(const Entity& vehicle, double gap, double target_v,
                              const Entity* lead, const NpcAiConfig& cfg) {
    double v = vehicle.speed;
    if (lead) {
        double safe_gap = cfg.idm_safe_gap_base + v * cfg.idm_safe_gap_time;
        double gap_err = gap - safe_gap;
        if (gap_err > 0) {
            return idm_free_accel(v, target_v, cfg.accel_rate);  // 自由流：标准 IDM
        }
        return -std::min(11.5,
            cfg.follow_decel_factor * std::exp(-gap_err / 2.0));
    }
    // 自由巡航：向 target_v 收敛（标准 IDM 自由流项）
    return idm_free_accel(v, target_v, cfg.accel_rate);
}

/* ── MOBIL 变道代价函数 ──
 * gain = a'_c - a_c + p * (a'_n - a_n + a'_o - a_o)
 * 返回值 > mobil_gain_threshold 表示变道有益。
 * 安全约束：a'_n > -mobil_safe_brake（新跟随者不会被迫急刹）。
 *
 * @param npc         变道主体
 * @param target_offset 目标车道横向位置
 * @param pool        实体池
 * @param cfg         AI 配置
 * @param out_safety  [out] 安全约束是否满足
 * @return MOBIL gain 值 */
static double mobil_gain(const Entity& npc, double target_offset,
                         const EntityPool& pool, const NpcAiConfig& cfg,
                         bool& out_safety) {
    out_safety = true;

    // ── 当前车道：前车 + 后车 ──
    double cur_leader_gap, cur_follower_gap;
    EntityId cur_leader = find_leader_in_lane(npc, npc.offset, pool, cfg, cur_leader_gap);
    EntityId cur_follower = find_follower_in_lane(npc, npc.offset, pool, cfg, cur_follower_gap);

    const Entity* cur_lead_ptr = (cur_leader != INVALID_ENTITY) ? &pool[cur_leader] : nullptr;
    double a_c = mobil_idm_accel(npc, cur_leader_gap, npc.target_vx, cur_lead_ptr, cfg);

    // ── 目标车道：前车 + 后车 ──
    double tgt_leader_gap, tgt_follower_gap;
    EntityId tgt_leader = find_leader_in_lane(npc, target_offset, pool, cfg, tgt_leader_gap);
    EntityId tgt_follower = find_follower_in_lane(npc, target_offset, pool, cfg, tgt_follower_gap);

    const Entity* tgt_lead_ptr = (tgt_leader != INVALID_ENTITY) ? &pool[tgt_leader] : nullptr;
    double a_c_prime = mobil_idm_accel(npc, tgt_leader_gap, npc.target_vx, tgt_lead_ptr, cfg);

    // ── 安全约束：新跟随者（目标车道后车）不会被迫急刹 ──
    double a_n = 0.0, a_n_prime = 0.0;
    if (tgt_follower != INVALID_ENTITY) {
        const Entity& nf = pool[tgt_follower];
        // 变道前：新跟随者跟它原来的前车
        double nf_old_gap;
        EntityId nf_old_leader = find_leader_in_lane(nf, nf.offset, pool, cfg, nf_old_gap);
        const Entity* nf_old_ptr = (nf_old_leader != INVALID_ENTITY) ? &pool[nf_old_leader] : nullptr;
        a_n = mobil_idm_accel(nf, nf_old_gap, nf.target_vx, nf_old_ptr, cfg);
        // 变道后：新跟随者跟 npc（npc 插入到它前面）
        double new_gap = tgt_follower_gap;
        a_n_prime = mobil_idm_accel(nf, new_gap, nf.target_vx, &npc, cfg);
        // 安全约束
        if (a_n_prime < -cfg.mobil_safe_brake) out_safety = false;
    }

    // ── 旧跟随者（当前车道后车）──
    double a_o = 0.0, a_o_prime = 0.0;
    if (cur_follower != INVALID_ENTITY) {
        const Entity& of = pool[cur_follower];
        // 变道前：旧跟随者跟 npc
        a_o = mobil_idm_accel(of, cur_follower_gap, of.target_vx, &npc, cfg);
        // 变道后：旧跟随者跟 npc 原来的前车
        const Entity* of_new_ptr = cur_lead_ptr;  // npc 离开后，of 跟原来的前车
        double of_new_gap = 1e9;
        if (cur_lead_ptr) {
            // 旧跟随者到原前车的间距 = cur_follower_gap + cur_leader_gap + npc.length
            of_new_gap = cur_follower_gap + cur_leader_gap + npc.length;
        }
        a_o_prime = mobil_idm_accel(of, of_new_gap, of.target_vx, of_new_ptr, cfg);
    }

    // ── 安全约束：目标车道前后及并行车辆间隙充足（含同步变道/不同路线来车）──
    if (!is_target_lane_safe_for_change(npc, target_offset, pool, cfg.same_lane_tol)) {
        out_safety = false;
    }

    double gain = (a_c_prime - a_c)
                + cfg.mobil_politeness * ((a_n_prime - a_n) + (a_o_prime - a_o));
    return gain;
}

/* ── 边界权限门：检查当前车道边界是否允许变道 ──
 * 判断逻辑：
 *   1. 中心线保护：双向道路参考线 (offset=0) 是对向分界（双黄/实线），严禁跨越。
 *      同向 NPC (route_dir>0) 只能在 offset<0 侧；对向 NPC (route_dir<0) 只能在 offset>0 侧。
 *   2. 路面范围：目标 offset 不得超出同向可行驶半宽。
 *   3. 跨度限制：单次变道最多跨 2 车道。
 * CutIn 状态机：跨实线变道，bypass 此检查。 */
static bool boundary_permissive(const Entity& npc, double target_offset,
                                FlowRoadNetwork* roads) {
    // CutIn 状态机：跨实线变道，直接放行
    if (npc.state == NpcState::CutIn) return true;
    if (!roads || !roads->loaded()) return true;  // 无路网时保守放行

    // 中心线保护：offset=0 是对向分界线，严禁跨越。留 0.5m 余量防越线。
    if (npc.route_dir > 0 && target_offset >= -0.5) return false;
    if (npc.route_dir < 0 && target_offset <=  0.5) return false;

    const int same_dir_lanes = count_same_dir_lanes(
        roads->drivable_lane_ids(npc.road_id, npc.s), npc.route_dir);
    if (same_dir_lanes <= 0) return true;  // 无法查询 → 保守放行

    double lw = roads->lane_width(npc.road_id, 0, npc.s);
    if (lw < 1.0) lw = 3.5;  /* 查询失败兜底 */
    // 最外侧机动车道中心线 = (same_dir_lanes - 0.5) * lw，留 0.25m 数值容差；
    // 旧实现 `- same_dir_half - 1.0` 允许车道中心落到路缘/非机动车道外 1m。
    double max_center = std::max(0.5 * lw, (same_dir_lanes - 0.5) * lw) + 0.25;

    // 目标 offset 必须在同向机动车道中心范围内
    if (npc.route_dir > 0) {
        if (target_offset < -max_center) return false;
    } else if (npc.route_dir < 0) {
        if (target_offset >  max_center) return false;
    }

    // 单次变道最多跨 2 车道
    if (std::fabs(target_offset - npc.offset) > 7.0) return false;

    return true;
}

/* ── 回收：跑到 route 末端的 NPC 放回 ego 附近，形成持续车流 ──
 * B4: 检查目标点附近是否已有同方向 NPC，被占则再后退一段，避免多车叠在同一点。
 * Phase 2: 若 npc.road_pos.ok() 且 roads 可用，回收后用 road_pos.init 重新定位
 * 到新 (road_id, s_local, offset)，使后续 step5 走 road_pos.advance 分支而非旧
 * route_s+frenet_to_world。 */
static void recycle_npc(Entity& npc, const Route& route, double ego_route_s,
                        const EntityPool& pool, FlowRoadNetwork* roads,
                        uint32_t cycle, const NpcAiConfig& cfg, double dt) {
    const double total = route.total_length();
    const double surface_start_s =
        (roads && roads->loaded()) ? find_surface_route_s(route, roads) : 0.0;
    // 按 id 错开回收距离（50..230m），避免所有车叠在同一点。
    // 用 id%10 产生 10 个不同位置（每类最多 4 个 NPC），20m 间距够 IDM 跟车安全。
    // 旧 id%5 只有 5 个位置（每类 8 个 NPC），B4 防叠车 5 次重试不够，第 6-8 个叠车。
    const double back = 50.0 + (double)(npc.id % 10) * 20.0;
    double target;
    /* Oncoming stretch bounds (route_s) when the two-way-stretch
     * landing is used; occupancy stepping must stay inside them. */
    double stretch_lo = -1.0, stretch_hi = -1.0;
    if (npc.route_dir > 0) {
        /* 顺行：回 ego 后方（ego 未定位时回起点 0）形成持续车流 */
        target = (ego_route_s > 1.0) ? (ego_route_s - back) : 0.0;
    } else {
        /* 对向（route_dir<0）：在当前双向段内循环，保持当前 offset
         * 车道。旧实现放 ego 前方 (ego_route_s+back)：ego 在单向高速
         * 时对向 offset 超出路面 → 回收出路外与同向 NPC 冲撞并把 ego
         * 推出路缘（d4ac6b0 事故）；再旧「到起点即 inactive」又让对向
         * 车流跑完就消失。上一版循环回 route 末端同样有病：中央 route
         * 是 ego 路线，cbd_avenue 里是大环（主干→支路→高架→单向匝道
         * →虚拟跳段），末端落在单向 off-ramp，对向车逆行穿两条匝道
         * 再逆穿 671m 虚拟跳段，匝道起点 heading 翻转 + spatial
         * invariant total=15（nightly 2027-01-02）。对向车流只在自己
         * 的双向路段内循环：目标 = 当前双向段末端 - back。找不到可用
         * 双向段（纯单向 route）才回退末端旧行为。 */
        target = total - back;
        if (roads && roads->loaded()) {
            std::vector<OncomingSegInfo> infos;
            infos.reserve((size_t)route.count());
            for (int i = 0; i < route.count(); ++i) {
                const RouteSeg& sg = route.seg(i);
                OncomingSegInfo info;
                info.s_start = sg.s_start;
                info.length = sg.length;
                info.is_virtual = sg.is_virtual;
                if (!sg.is_virtual && sg.road_id >= 0) {
                    const std::vector<int> lanes = roads->drivable_lane_ids(
                        sg.road_id, sg.s0 + sg.length * 0.5);
                    for (int lid : lanes)
                        if (lid > 0) info.has_oncoming_lane = true;
                }
                infos.push_back(info);
            }
            int cur_rid = 0, cur_idx = -1;
            double cur_s = 0.0;
            route.locate(npc.route_s, cur_rid, cur_s, cur_idx);
            const double stretch_target = oncoming_recycle_target(
                infos.data(), (int)infos.size(), cur_idx, back,
                &stretch_lo, &stretch_hi);
            if (stretch_target >= 0.0) {
                target = stretch_target;
            } else {
                LOG_WARN("flowsim",
                         "npc actor%d oncoming recycle: no usable "
                         "two-way stretch on route, falling back to "
                         "legacy route-end landing s=%.1f",
                         npc.scenario_id, target);
            }
        }
        if (target < 0.0) target = 0.0;
    }
    target = adjust_recycle_target_for_surface(
        target, npc.route_dir, ego_route_s, total, surface_start_s, npc.id);
    // B4: 防叠车 — 目标点 8m 内若已有同方向 NPC，再错开 15m，最多重试 8 次。
    // 当目标位于 ego 前方（例如 ego 仍在地下车库未出坡道）时，顺向步进 +15m 避免退回地库/靠近 ego。
    double occupancy_step =
        (npc.route_dir > 0 && target > ego_route_s) ? 15.0
                                                    : ((npc.route_dir > 0) ? -15.0 : 15.0);
    for (int attempt = 0; attempt < 8; ++attempt) {
        bool occupied = false;
        for (int i = 0; i < pool.size(); ++i) {
            const Entity& o = pool[i];
            if (!o.active || &o == &npc) continue;
            if (!o.is_npc_vehicle()) continue;
            if (o.route_dir != npc.route_dir) continue;
            if (std::fabs(o.route_s - target) < 8.0) { occupied = true; break; }
        }
        if (!occupied) break;
        double next_t = target + occupancy_step;
        if (npc.route_dir > 0 && surface_start_s > 0.5 && next_t < surface_start_s) {
            break;
        }
        /* Oncoming stretch landing: stepping must not leave the
         * two-way stretch (8x+15m could push past stretch_end into
         * the forbidden one-way/virtual segment). Reverse direction
         * at the bound; give up stepping if still outside. */
        if (stretch_hi >= 0.0 && (next_t > stretch_hi || next_t < stretch_lo)) {
            occupancy_step = -occupancy_step;
            next_t = target + occupancy_step;
            if (next_t > stretch_hi || next_t < stretch_lo) break;
        }
        target = next_t;
    }
    target = adjust_recycle_target_for_surface(
        target, npc.route_dir, ego_route_s, total, surface_start_s, npc.id);
    if (target < 0.0)   target = 0.0;
    if (target > total) target = total;
    if (stretch_hi >= 0.0) {
        if (target < stretch_lo) target = stretch_lo;
        if (target > stretch_hi) target = stretch_hi;
    }
    npc.route_s = target;
    npc.offroute_transition = false;
    npc.offroute_wait_time = 0.0;
    npc.offroute_hold_warned = false;
    npc.offroute_pre_hold_step_m = 0.0;
    /* 传送重生不是 offroute 物理落位：清掉旧落位的 heading blend 标记，
     * 落位朝向在本帧直接取新路段切线（位姿整体不连续，speed 同步清零，
     * temporal invariant 对传送窗豁免 Δpos/Δheading/accel，见
     * sim_digest check_temporal_invariants）。若保留 blend 标记，旧朝向
     * 会以 0.6rad/s 蟹行数秒才对齐新车道，比同帧 snap 更假。 */
    npc.offroute_heading_align = false;
    /* 标记本次显式传送，供 temporal invariant 跳过传送窗检查 */
    npc.last_teleport_cycle = cycle;
    // 重置动态状态：之前 recycle 只改 route_s，speed/ai_state/lead_id/crash_cooldown
    // 残留旧值——刚刹停的车回收后 speed=0 顶在新位置不动；刚撞车冻结的车回收后
    // crash_cooldown>0 继续冻结；follow 状态的车回收后还在追一辆已不存在的 lead。
    // 重置后 NPC 在新位置以 Cruise 状态、原 target_vx 起步。
    npc.speed = 0.0;
    npc.vx = 0.0; npc.vy = 0.0;
    npc.throttle = 0.0; npc.brake = 0.0;
    /* P2 修复：状态转移改走统一入口 npc_request_state（与 apply_actor_override
     * P1.3 修复同模式）。
     *
     * 原实现直接 `npc.state = NpcState::Cruise` 绕过状态机，导致 cutin_active
     * 孤儿——若回收前 NPC 处于 CutIn 状态，cutin_active 保持 true 不被清除
     * （state==CutIn 时 boundary_permissive 直接放行跨实线变道、MOBIL 跳过
     * 评估），后续帧逻辑误判。改用 NpcEvent::Recycle 走统一入口：
     *   - CutIn→Cruise：npc_request_state 内部"离开 CutIn"块清 cutin_active
     *     + cutin_pid_integral/prev；
     *   - 任意→Cruise：Recycle 块无条件清 lead_id/follow_gap/lane_change_timer
     *     /crash_cooldown。
     * speed/vx/vy/throttle/brake/route_fail_count/target_offset 不在状态机内
     * 管理，仍手动清零。 */
    NpcTransitionRequest req;
    req.event = NpcEvent::Recycle;
    npc_request_state(npc, req, cfg);
    npc.route_fail_count = 0;
    npc.target_offset = npc.offset;  /* recycle 后保持当前车道，不残留变道目标 */

    /* Phase 2: road_pos 重定位到回收点。
     * route.locate 把 route_s 转成 (road_id, s_local)，再用 npc.lane_id（保持
     * 横向车道）relocate road_pos。失败则 road_pos 失效，下一帧 step5 走旧 route 逻辑。
     *
     * P4 修复：改用 relocate 而非 init。init 内部 RM_DeletePosition + RM_CreatePosition
     * 会破坏 esmini 内部 handle 数组连续性（delete 后数组移位），导致其他 NPC 的
     * handle 指向错误位置 → 全体 NPC 协同位移 ~200m（= NPC 间距）。relocate 仅对
     * 已有 handle 调 RM_SetLanePosition，不触碰 handle 数组。
     *
     * P3 修复：原代码硬编码 lane_id=0（参考线），RM_SetLanePosition 对 type="none"
     * 的中心线车道返回 h=PI，导致同向 NPC (route_dir=+1) 回收后 heading 翻转为 PI
     * （车头朝后），后续帧逆向行驶 → motion_direction invariant 失败 + 与 ego 对撞。
     * 这与 flowsim_node.cpp:548-555 (P1 修复) 是同一个 bug 模式：spawn 时已用真实
     * lane_id，但 recycle 漏改。改用 npc.lane_id（回收前已由 road_pos.frenet 同步），
     * offset 用 0.0（lane-internal，车道中心），与 flowsim_node.cpp:611-615 一致。 */
    bool landing_heading_applied = false;
    if (npc.road_pos.ok() && roads && roads->loaded()) {
        int rid = 0, ridx = -1;
        double s_local = 0.0;
        route.locate(npc.route_s, rid, s_local, ridx);
        if (rid < 0 && ridx >= 0) {
            if (ridx + 1 < route.count() && route.seg(ridx + 1).road_id >= 0) {
                ridx = ridx + 1;
                rid = route.seg(ridx).road_id;
                s_local = route.seg(ridx).s0;
            } else if (ridx > 0 && route.seg(ridx - 1).road_id >= 0) {
                ridx = ridx - 1;
                rid = route.seg(ridx).road_id;
                s_local = route.seg(ridx).s0 + route.seg(ridx).length;
            }
        }
        if (rid >= 0) {
            double lane_off = lane_internal_from_offset(
                *roads, rid, npc.lane_id, s_local, npc.offset);
            if (!npc.road_pos.relocate(*roads, rid, npc.lane_id, s_local, lane_off)) {
                int fb_lane = (npc.route_dir >= 0) ? -1 : 1;
                double fb_off = lane_internal_from_offset(
                    *roads, rid, fb_lane, s_local, npc.offset);
                if (npc.road_pos.relocate(*roads, rid, fb_lane, s_local, fb_off)) {
                    /* Keep the fallback lane, otherwise every tick retries the
                     * stale (possibly -2) lane and esmini logs an error. */
                    npc.lane_id = fb_lane;
                    npc.offset = offset_from_lane_internal(
                        *roads, rid, fb_lane, s_local, fb_off);
                    npc.target_offset = npc.offset;
                }
            }
        }
        if (npc.road_pos.ok()) {
            WorldPos wp;
            if (npc.road_pos.world(wp)) {
                npc.x = wp.x;
                npc.y = wp.y;
                npc.z = wp.z;
                double h = wp.h + (npc.route_dir < 0 ? M_PI : 0.0);
                /* 对向：lane/参考线 h 不稳，改用几何切线；失败则回退 wp.h+π */
                if (npc.route_dir < 0 && rid >= 0) {
                    if (!road_tangent_heading(*roads, rid, s_local, npc.offset,
                                              npc.route_dir, h)) {
                        h = wp.h + M_PI;
                    }
                }
                while (h >  M_PI) h -= 2.0 * M_PI;
                while (h < -M_PI) h += 2.0 * M_PI;
                /* 传送帧内直接取新路段切线（align 标记已清，不走 blend） */
                apply_road_heading(npc, h, dt);
                landing_heading_applied = true;
                /* speed=0，apply_road_heading 同步 vx/vy=0 */
            }
            FrenetPos fp;
            if (npc.road_pos.frenet(fp)) {
                npc.road_id = fp.road_id;
                npc.lane_id = fp.lane_id;
                npc.s = fp.s;
            }
        }
    }
    if (!landing_heading_applied && roads && roads->loaded()) {
        /* 传送帧一致性兜底：road_pos 不可用/world() 失败时也不能把旧朝向
         * 留到下一 tick 再 snap——那次跳变可能落在传送采样窗外被 invariant
         * 当真 snap，且起步帧车头与车道不一致。用 route 几何切线在本帧
         * 落位（sample_pose 的 h 是 route 正向切线，对向 +π）。
         * 兜底不是静默的：限频 WARN 点名 actor+原因，主路径（road_pos/
         * world 落位）坏死时兜底命中率上升可从日志审计。 */
        static uint32_t fallback_last_warn_cycle = 0;
        static uint32_t fallback_suppressed = 0;
        const bool warn_due =
            cycle - fallback_last_warn_cycle >= 1800;  // 30s @60Hz
        double px = 0.0, py = 0.0, ph = 0.0;
        if (route.sample_pose(*roads, npc.route_s, px, py, ph)) {
            double h = ph + (npc.route_dir < 0 ? M_PI : 0.0);
            while (h >  M_PI) h -= 2.0 * M_PI;
            while (h < -M_PI) h += 2.0 * M_PI;
            apply_road_heading(npc, h, dt);
            if (warn_due) {
                LOG_WARN("flowsim",
                         "npc actor%d recycle landing-heading fallback: "
                         "road_pos/world path unavailable, landed via "
                         "route tangent s=%.1f (suppressed=%u)",
                         npc.scenario_id, npc.route_s, fallback_suppressed);
                fallback_last_warn_cycle = cycle;
                fallback_suppressed = 0;
            } else {
                fallback_suppressed++;
            }
        } else if (warn_due) {
            LOG_WARN("flowsim",
                     "npc actor%d recycle landing-heading fallback FAILED: "
                     "sample_pose unavailable s=%.1f, old heading kept "
                     "(suppressed=%u)",
                     npc.scenario_id, npc.route_s, fallback_suppressed);
            fallback_last_warn_cycle = cycle;
            fallback_suppressed = 0;
        } else {
            fallback_suppressed++;
        }
    }
}

/* ── 声明 actor 投影 sanity（首帧一次性）──
 * world_to_frenet 无投影距离校验：声明在路网外的 actor 会被硬吸附到最近
 * road 端点/车道（unprotected_left_turn actor2 曾声明在无东支路网外 120m，
 * s 被钳到西支末端、route_s 落虚拟连接段，5 帧后静默停用、从未进世界）。
 * spawn 时 npc.x/y 仍是声明坐标、road_id/lane_id/s/offset 是吸附结果，
 * 首帧把吸附结果回投世界系与声明坐标对账：
 *   - 回投距离 > 20m：纵向越出 road 端点被钳制（吸附丢了这段距离）；
 *   - |offset| > 路面半宽 + 5m：横向落在路面外（回投能精确重构、距离查不出）。
 * 只 WARN 点名不改行为：配置错误要显式暴露，单独防御不替代场景配置修复。
 * parked_fixed 跳过（停车位本可在 carriageway 外）；roads 未加载时推迟到
 * 后续帧再查，不置 checked。 */
static void check_spawn_projection(Entity& npc, FlowRoadNetwork* roads) {
    if (npc.spawn_projection_checked) return;
    if (!roads || !roads->loaded()) return;  /* 路网未就绪：下帧再查 */
    npc.spawn_projection_checked = true;
    if (npc.parked_fixed) return;
    if (npc.road_id < 0) {
        LOG_WARN("flowsim",
                 "npc actor%d declared at (%.1f,%.1f) has no road projection "
                 "(road_id=%d) — off-network spawn?",
                 npc.scenario_id, npc.x, npc.y, npc.road_id);
        return;
    }
    const double lane_off = lane_internal_from_offset(
        *roads, npc.road_id, npc.lane_id, npc.s, npc.offset);
    WorldPos wp;
    if (roads->frenet_to_world(npc.road_id, npc.lane_id, npc.s, lane_off, wp)) {
        const double dist = std::hypot(wp.x - npc.x, wp.y - npc.y);
        if (dist > 20.0) {
            LOG_WARN("flowsim",
                     "npc actor%d declared at (%.1f,%.1f) projected to "
                     "road=%d lane=%d s=%.1f offset=%.2f, back-projection "
                     "(%.1f,%.1f) is %.1fm away — declared off-network?",
                     npc.scenario_id, npc.x, npc.y, npc.road_id, npc.lane_id,
                     npc.s, npc.offset, wp.x, wp.y, dist);
            return;
        }
    }
    const int lanes = roads->drivable_lane_count(npc.road_id, npc.s);
    if (lanes > 0) {
        double lw = roads->lane_width(npc.road_id, npc.lane_id, npc.s);
        if (lw <= 0.0) lw = LANE_WIDTH_FALLBACK;
        const double half_width = lanes * lw * 0.5;
        if (std::fabs(npc.offset) > half_width + 5.0) {
            LOG_WARN("flowsim",
                     "npc actor%d declared at (%.1f,%.1f) projected to "
                     "road=%d lane=%d s=%.1f offset=%.2f beyond road "
                     "half-width %.2fm — declared off-road?",
                     npc.scenario_id, npc.x, npc.y, npc.road_id, npc.lane_id,
                     npc.s, npc.offset, half_width);
        }
    }
}

void step_npc_vehicle(Entity& npc, const EntityPool& pool,
                      double dt, const NpcAiConfig& cfg,
                      FlowRoadNetwork* roads, const Route* route,
                      double ego_route_s, uint32_t cycle,
                      bool ego_maneuvering) {
    check_spawn_projection(npc, roads);
    if (npc.parked_fixed) {
        npc.vx = 0.0;
        npc.vy = 0.0;
        npc.speed = 0.0;
        npc.throttle = 0.0;
        npc.brake = 1.0;
        return;
    }
    bool in_crash_cooldown = (npc.crash_cooldown > 0.0);
    /* ── 对向车让行掉头中的 ego ──
     * 对向 NPC（route_dir<0）循环回收回 route 末端（掉头区）重新发车后，
     * 会在 ego 掉头时迎面驶来 → safety 近场 TTC 刹停 ego → 掉头失败卡死
     * （2026-08-03 实测：best_gap=6.4 卡在路端，U_TURN 10s+ v=0）。
     * ego 机动（off_rails 掉头/倒车）期间，对向车在掉头区（末端 150m 内）
     * 停车等待（uturn_yield 压制纵向目标），掉头完成（ego_maneuvering=
     * false）后恢复行驶。横向（E2 保持车道）不受影响。 */
    bool uturn_yield = false;
    if (ego_maneuvering && npc.route_dir < 0 && route && route->ok()) {
        const double uturn_zone_start = route->total_length() - 150.0;
        if (npc.route_s > uturn_zone_start && npc.route_s <= route->total_length()) {
            uturn_yield = true;
            npc.speed = 0.0;
            npc.throttle = 0.0;
            npc.brake = 1.0;
            /* 注意：不写 npc.target_vx = 0.0 —— 掉头完成（ego_maneuvering
             * 变 false）后 uturn_yield 不再压制，但 target_vx 是持久状态，
             * 一旦被永久清零，NPC 掉头后永远以 target_vx=0 巡航/跟车 → 停在
             * 掉头区（2026-08-04 实测：car14 停在返程车道 x=2870 不动，
             * 堵死 ego 返程 25s+）。纵向压制由下方 v_desired=0 分支负责，
             * 无需（也不应）污染 target_vx。 */
        }
    }
    if (in_crash_cooldown) {
        npc.crash_cooldown -= dt;
        if (npc.crash_cooldown < 0.0) npc.crash_cooldown = 0.0;
        npc.speed = 0.0;
        npc.throttle = 0.0;
        npc.brake = 1.0;
        /* E3: 不 return！crash_cooldown 期间仍执行 route 位置刷新（offset 平滑
         * + frenet_to_world），让被碰撞弹偏的车自动回到车道里。之前直接 return
         * 导致 crash_cooldown 2s 内车停在被推到的错误位置/朝向，冷却结束后
         * 在路外 world_to_frenet 失败 → 飞出路面。 */
    } else if (npc.is_dynamic_traffic && npc.state == NpcState::Stopped &&
               !npc.parked_fixed && npc.target_vx > 0.1) {
        /* 碰撞冷却结束后恢复巡航/跟车（避免动态交通流 NPC 因一次擦碰永久变成路障）。
         * 仅限 Poisson 动态交通：场景脚本显式 ai_state="stop" 的 actor 必须
         * 能保持停车，不能被下一帧自动改成 Cruise。 */
        npc_request_state(npc, {NpcEvent::LeadLost}, cfg);
    }

    // ── 横向控制仲裁 ──
    // NPC 横向由以下系统之一控制，优先级从高到低：
    //   Choreo/Script > CutIn > Mobil > None（E2 保持当前车道）
    // 横向控制权由写入 target_offset 的系统隐式持有，CutIn 完成时释放。
    // 脚本/编舞（状态=CutIn/LaneChange）期间 MOBIL 跳过评估，
    // 防止两套系统互相覆盖。

    // ── E2: offset → target_offset 平滑插值（换道不瞬移，1.5s 完成 3.5m 变道）──
    // 变道速率 ≈ 2.3 m/s（3.5m / 1.5s），视觉上是平滑横移，不会突然跳。
    // 未在变道时 target_offset == offset，插值无变化。
    //
    // CutIn 状态机（ai_state==CutIn）走专属 PID 横向控制，跳过 E2 固定速率：
    //   u = Kp*e + Ki*∫e + Kd*de/dt   （e = target_offset - offset）
    //   offset += clamp(u, ±max_lateral_speed) * dt
    // PID 比 2.3 m/s 固定插值更"激进"且可控（超调后回拉），符合加塞场景；
    // 同时 bypass lane_change_safe（跨实线变道本就要"硬挤"）。
    if (!in_crash_cooldown && npc.state == NpcState::CutIn) {
        double err = npc.target_offset - npc.offset;
        npc.cutin_pid_integral += err * dt;
        // 积分项防饱和（误差大时积分不持续累积，避免过冲后回拉过度）
        double int_lim = cfg.cutin_max_lateral_speed / std::max(0.01, cfg.cutin_pid_ki);
        if (npc.cutin_pid_integral >  int_lim) npc.cutin_pid_integral =  int_lim;
        if (npc.cutin_pid_integral < -int_lim) npc.cutin_pid_integral = -int_lim;
        double deriv = (err - npc.cutin_pid_prev) / std::max(1e-4, dt);
        npc.cutin_pid_prev = err;
        double u = cfg.cutin_pid_kp * err
                 + cfg.cutin_pid_ki * npc.cutin_pid_integral
                 + cfg.cutin_pid_kd * deriv;
        // 横向速度限幅，防止初帧大误差引起突变
        if (u >  cfg.cutin_max_lateral_speed) u =  cfg.cutin_max_lateral_speed;
        if (u < -cfg.cutin_max_lateral_speed) u = -cfg.cutin_max_lateral_speed;
        double step = u * dt;
        // 防过冲：剩余距离不足一个 step 时直接收敛到目标
        double remain = npc.target_offset - npc.offset;
        if (std::fabs(step) > std::fabs(remain)) step = remain;
        /* CutIn 车头偏转（2026-08 修复"NPC 屁股先动"）：
         * 旧实现 offset 直推平移 + world 回写把 heading 钉回路切线（零
         * 偏航）→ 车身纯横移 = "屁股先"。自行车模型语义：横向速度由
         * 车头偏转角产生（v_lat = v·sin(dh)）→ 车头先转、车身沿弧线。
         * npc.steer 存偏转角（前端前轮转向 + world 回写保留偏转）。 */
        const double npc_v = std::max(npc.speed, 0.5);
        double dh = std::atan2(u, npc_v);
        if (dh >  0.5) dh =  0.5;
        if (dh < -0.5) dh = -0.5;
        npc.steer = dh;
        npc.offset += npc_v * std::sin(dh) * dt;
        /* 中心线硬 clamp（同 E2 分支）：CutIn 跨实线变道允许跨车道线，
         * 但严禁跨过道路中心线进入对向。 */
        if (npc.route_dir > 0 && npc.offset > -0.3) npc.offset = -0.3;
        if (npc.route_dir < 0 && npc.offset <  0.3) npc.offset =  0.3;
        npc.cutin_active = true;
        // 到达目标通道 → 完成，回 Cruise（清积分项防残留影响下次）
        // 释放横向控制权，后续 MOBIL/IDM 可接管
        if (std::fabs(npc.target_offset - npc.offset) < cfg.cutin_completion_threshold) {
            npc.offset = npc.target_offset;
            npc.lane_changes_completed++;   /* 加塞也是一次完成的横向机动 */
            /* ── P1.1 修复：状态转移改走统一入口 npc_request_state ──
             *
             * 原 4 行手动副作用（state=Cruise + 清 PID 积分 + 清 cutin_active）
             * 已在 npc_request_state 内部统一处理（line 882-886）。
             *
             * 用 LeadLost 事件而非新增 CutInCompleted 的原因：CutIn 完成后下一帧
             * step_npc_vehicle 会自动评估 lead（line 600-604）：有前车 → Follow，
             * 无前车 → Cruise。所以 CutIn 完成等价于"释放横向控制权，让状态机
             * 重新评估纵向行为"——LeadLost 语义最贴近。
             *
             * 这同时把"CutIn 退出时清理 PID 状态"集中到 npc_request_state，
             * 避免 apply_actor_override / recycle_npc 等其他写 state 的地方
             * 重复实现清理逻辑（之前就有遗漏 case，见 P1.3）。 */
            npc_request_state(npc, {NpcEvent::LeadLost}, cfg);
        }
    } else if (!in_crash_cooldown && npc.state == NpcState::LaneChange) {
        /* ── E2: 平滑横移到 target_offset（MOBIL 自主变道）──
         *
         * 状态门禁 `state==LaneChange` 防止 Cruise/Follow 下被残留 target_offset
         * 拽着横移（历史 bug）。变道**完成**时不能只停止横移 —— 还要显式离开
         * LaneChange 状态，否则纵向分发会一直看到该状态（见下方保持分支），
         * 且 lane_change_timer 冷却/下一次 MOBIL 评估都无从恢复。
         * 2026-11 修复：此前完成判据放在分支条件里（`>0.01` 才进入），
         * 到达目标后既不转移也不计数 → 变道"永不完成"；同时纵向分发同帧
         * 把 state 改回 Follow/Cruise → 只横移一帧即中止。 */
        /* 接缝过渡：offset 从连续值渐变到目标车道中心，目标走廊被占
         * 时暂停横移不中止（中止会把 offset 残留在参考线外侧）。
         * 中心线 clamp 豁免：分流接缝 offset 起点可为 +5.25。 */
        if (npc.seam_transition) {
            const double seam_remain =
                std::fabs(npc.seam_target_offset - npc.offset);
            if (seam_remain > 0.01) {
                const double lat_scale =
                    std::min(1.0, std::max(0.35, npc.speed / 3.0));
                const bool target_safe = is_target_lane_safe_for_change(
                    npc, npc.seam_target_offset, pool, cfg.same_lane_tol,
                    5.0, 5.0);
                if (target_safe) {
                    const double dir =
                        (npc.seam_target_offset > npc.offset) ? 1.0 : -1.0;
                    double step = 2.3 * lat_scale * dt;
                    if (step > seam_remain) step = seam_remain;
                    npc.offset += dir * step;
                }
                npc.target_offset = npc.seam_target_offset;
            } else {
                npc.offset = npc.seam_target_offset;
                npc.target_offset = npc.offset;
                npc.seam_transition = false;
                npc_request_state(npc, {NpcEvent::LeadLost}, cfg);
            }
        } else if (std::fabs(npc.target_offset - npc.offset) > 0.01) {
            double remain = std::fabs(npc.target_offset - npc.offset);
            /* A lane change started at zero/low speed must still be able to
             * finish (2.3 * speed/3 would be 0 at v=0 and lock the car in
             * LaneChange forever). Use a minimum lateral rate instead. */
            const double lat_scale = std::min(1.0, std::max(0.35, npc.speed / 3.0));
            const bool target_safe = is_target_lane_safe_for_change(
                npc, npc.target_offset, pool, cfg.same_lane_tol, 5.0, 5.0);
            if (!target_safe) {
                npc.lane_change_blocked_time += dt;
                if (npc.lane_change_blocked_time > 1.0) {
                    /* The target lane stayed occupied for >1s (e.g. ego pulled
                     * alongside while the NPC was creeping). Abort in place:
                     * the next tick sees remain==0 and returns to Cruise,
                     * instead of the NPC sitting forever in LaneChange. */
                    npc.target_offset = npc.offset;
                    npc.lane_change_blocked_time = 0.0;
                    npc_request_state(npc, {NpcEvent::LeadLost}, cfg);
                }
            } else {
                npc.lane_change_blocked_time = 0.0;
                double dir = (npc.target_offset > npc.offset) ? 1.0 : -1.0;
                double step = 2.3 * lat_scale * dt;
                if (step > remain) step = remain;
                npc.offset += dir * step;
            }
        } else {
            npc.offset = npc.target_offset;
            npc.lane_changes_completed++;
            npc_request_state(npc, {NpcEvent::LeadLost}, cfg);
        }
        /* 中心线硬 clamp：同向 NPC(route_dir>0) 的 offset 严禁跨过 0 进入对向。
         * 即使 target_offset 异常为正（cutin 时 ego.y>0、或 Frenet 同步错误），
         * 也强制卡在 -0.3m（留余量防越线）。对向 NPC(route_dir<0) 对称处理。
         * 这是防止"NPC 频繁向逆向车道变来变去"的最后防线。
         * 接缝过渡豁免：offset 起点是旧参考线下的连续坐标，可在对侧。 */
        if (!npc.seam_transition) {
            if (npc.route_dir > 0 && npc.offset > -0.3) npc.offset = -0.3;
            if (npc.route_dir < 0 && npc.offset <  0.3) npc.offset =  0.3;
        }
    }

    /* ── NPC 横向控制权归零：非变道状态下强制 target_offset = offset ──
     *
     * 用户需求：演示场景中 NPC 各守其道不变道。MOBIL 已 #if 0 禁用，
     * LaneChange 状态永不被设置；CutIn 完成后状态切回 Cruise/Follow。
     * 此时若 target_offset != offset（残留值/Frenet 投影漂移/外部代码误写），
     * 会让下一帧的 E2 分支（虽已加 state 门禁）或 CutIn PID 误动作。
     *
     * 此处兜底：非 CutIn 且非 LaneChange 状态下，强制 target_offset = offset，
     * 彻底断绝"target_offset 残留导致 NPC 漂移"的可能。
     * 不影响 CutIn PID（PID 分支在上面已执行完毕）和 LaneChange E2（上面已执行）。 */
    bool lane_drop_yield = false;
    double dist_to_seg_end = 1e9;
    int next_real_same_dir = -1;
    if (roads && roads->loaded() && npc.road_id >= 0 && npc.route_dir != 0 &&
        route && route->ok()) {
        int cur_rid = 0, ridx = -1;
        double s_loc = 0.0;
        route->locate(npc.route_s, cur_rid, s_loc, ridx);
        if (ridx >= 0) {
            const int step = (npc.route_dir > 0) ? 1 : -1;
            for (int hop = 1; hop <= 2; ++hop) {
                const int nxt_idx = ridx + step * hop;
                if (nxt_idx < 0 || nxt_idx >= route->count()) break;
                const auto& nxt_seg = route->seg(nxt_idx);
                if (nxt_seg.is_virtual || nxt_seg.road_id < 0) continue;
                dist_to_seg_end = (npc.route_dir > 0)
                    ? std::max(0.0, nxt_seg.s_start - npc.route_s)
                    : std::max(0.0, npc.route_s - (nxt_seg.s_start + nxt_seg.length));
                const double nxt_probe_s = (npc.route_dir > 0)
                    ? nxt_seg.s0 + 0.5
                    : nxt_seg.s0 + std::max(0.0, nxt_seg.length - 0.5);
                next_real_same_dir = count_same_dir_lanes(
                    roads->drivable_lane_ids(nxt_seg.road_id, nxt_probe_s),
                    npc.route_dir);
                break;
            }
        }
    }
    auto step_offset_toward = [&](double tgt, double base_rate, double min_scale) {
        const double diff = tgt - npc.offset;
        const double lat_scale = std::min(1.0, std::max(min_scale, std::fabs(npc.speed) / 3.0));
        const double step = base_rate * lat_scale * dt;
        npc.offset = (std::fabs(diff) <= step) ? tgt : (npc.offset + (diff > 0.0 ? step : -step));
    };
    if (npc.state != NpcState::CutIn && npc.state != NpcState::LaneChange) {
        bool handled_lane_drop = false;
        if (!in_crash_cooldown && roads && roads->loaded() &&
            npc.road_id >= 0 && npc.route_dir != 0) {
            const int curr_same_dir = count_same_dir_lanes(
                roads->drivable_lane_ids(npc.road_id, npc.s), npc.route_dir);
            const int eff_same_dir = compute_eff_lane_drop_same_dir_lanes(
                curr_same_dir, next_real_same_dir, dist_to_seg_end, 65.0);
            const bool approaching_narrower = (eff_same_dir < curr_same_dir);
            if (eff_same_dir > 0) {
                double lw = roads->lane_width(npc.road_id, 0, npc.s);
                if (lw < 1.0) lw = 3.5;
                double max_center = std::max(0.5 * lw, (eff_same_dir - 0.5) * lw);
                double clamped_off = npc.offset;
                if (npc.route_dir > 0 && npc.offset < -max_center - 0.1) {
                    clamped_off = -max_center;
                } else if (npc.route_dir < 0 && npc.offset > max_center + 0.1) {
                    clamped_off = max_center;
                }
                if (clamped_off != npc.offset) {
                    handled_lane_drop = true;
                    if (is_target_lane_safe_for_change(
                            npc, clamped_off, pool, cfg.same_lane_tol, 6.0, 6.0)) {
                        step_offset_toward(clamped_off, 2.3, 0.35);
                    } else if (!approaching_narrower || dist_to_seg_end < 35.0) {
                        lane_drop_yield = true;
                    }
                    npc.target_offset = npc.offset;
                }
            }
        }
        if (!handled_lane_drop) {
            if (npc.state == NpcState::StopForTL && !in_crash_cooldown &&
                std::fabs(npc.target_offset - npc.offset) > 0.01) {
                // 红灯中断变道后平滑归位到较近车道中心，不瞬移不骑线
                step_offset_toward(npc.target_offset, 2.0, 0.25);
            } else {
                npc.target_offset = npc.offset;
            }
        }
    }

    // 1. 找前车（碰撞冷却期间跳过，保持 speed=0）
    EntityId lead = INVALID_ENTITY;
    double gap = 1e9;
    if (!in_crash_cooldown) {
        lead = find_lead(npc, pool, cfg, ego_maneuvering, &gap);
        npc.lead_id = lead;
        npc.follow_gap = (lead != INVALID_ENTITY) ? gap : 1e9;
    }

    // 1.5 MOBIL 变道决策：用代价函数评估变道收益 + 边界权限门 + 安全约束
    //    候选车道：当前 offset ± lane_width（3.5m），不超过路面半宽。
    //    每个候选评估：boundary_permissive(是否虚线可跨越) + mobil_gain(收益>阈值)
    //    + safety(新跟随者不会被迫急刹)。同时保留避障触发：前车太慢时主动评估。
    //    仲裁检查：CutIn/LaneChange（脚本/编舞/CutIn 活跃中）时跳过，
    //    防止 MOBIL 覆盖场景导演的横向指令。
    //    红绿灯/让行期间不评估变道（StopForTL/Yield 状态下保持当前车道）
    /* ──────────────────────────────────────────────────────────────
     * MOBIL 自主变道：运行时开关 `enable_mobil`（NpcAiConfig，默认 false）；
     * 场景 `npc_lane_change: true` 会打开（lane_change_traffic / 部分 osm 场景）。
     *
     * 2026-11 修复：状态机此前"变道一帧中止"——MOBIL 置 LaneChange 后，
     * 同一帧纵向分发无条件改回 Follow/Cruise；下一帧横向分支因状态已变而
     * 不再插值，target_offset 又被重置。现在：
     *   - 纵向分发对 LaneChange 保持状态（只算纵向目标）；
     *   - E2 到达 target_offset 后显式 LeadLost → Cruise，并累计
     *     lane_changes_completed（scene/frame 暴露给门禁）；
     *   - 进入 LaneChange 走 npc_request_state（冷却计时统一）。
     * 注：mobil_idm_accel 的自由流加速项已修为标准 IDM (1−(v/v0)^4)。
     * ────────────────────────────────────────────────────────────── */
    if (cfg.enable_mobil) {
        // 仲裁门禁：存在更高优先级横向控制、处于路口让行/红灯或临近段末/路口 (<40m) 时跳过
        if (npc.state == NpcState::CutIn ||
            npc.state == NpcState::LaneChange ||
            npc.state == NpcState::StopForTL ||
            npc.state == NpcState::Yield ||
            dist_to_seg_end < 20.0) { goto mobil_done; }
        if (npc.lane_change_timer > 0.0) {
            npc.lane_change_timer -= dt;
            if (npc.lane_change_timer < 0.0) npc.lane_change_timer = 0.0;
        } else if (npc.route_dir > 0) {
            // 避障触发条件：前车太慢或已停在队列中且间距不足
            bool blocked = false;
            if (lead != INVALID_ENTITY) {
                const Entity& lead_e = pool[lead];
                double trigger_gap = 12.0 + npc.speed * 1.5;
                if (gap < trigger_gap && (lead_e.speed < npc.speed * 0.7 || lead_e.speed < 2.0)) {
                    blocked = true;
                }
            }
            // 候选车道：右移（更负）和左移（向 0 靠近）。
            // 中心线保护：同向 NPC (route_dir>0) 在 offset<0 侧行驶，严禁跨过
            // offset=0 进入对向车道。留 0.5m 余量防 E2 平滑插值期间越线。
            // 原 `> 0.0` 判断允许 cand_left==0.0 → NPC 变到中心线，下一帧又变回，
            // 表现为"向逆向车道来回变道"。
            // 车道宽从路网查询（旧硬编码 3.5 在非标准路宽场景候选车道错位）。
            double lw = roads->lane_width(npc.road_id, 0, npc.s);
            if (lw < 1.0) lw = 3.5;
            double cand_right = npc.target_offset - lw;
            double cand_left  = npc.target_offset + lw;
            if (npc.route_dir > 0 && cand_left >= -0.5) cand_left = -999;

            double best_gain = -1e9;
            double chosen = -999;
            for (double cand : {cand_right, cand_left}) {
                if (cand < -900) continue;
                if (std::fabs(cand) > 20.0) continue;  // 不超过路面范围

                // 边界权限门：虚线才可变道
                if (!boundary_permissive(npc, cand, roads)) continue;

                // MOBIL 代价函数
                bool safe = false;
                double gain = mobil_gain(npc, cand, pool, cfg, safe);
                if (!safe) continue;  // 安全约束不满足（新跟随者会急刹）

                if (gain > best_gain && gain > cfg.mobil_gain_threshold) {
                    best_gain = gain;
                    chosen = cand;
                }
            }

            // 如果 MOBIL 没找到好车道，但被前车阻挡，仍尝试基础安全换道（不跨对向）
            if (chosen < -900 && blocked) {
                for (double cand : {cand_right, cand_left}) {
                    if (cand < -900) continue;
                    if (std::fabs(cand) > 20.0) continue;
                    if (!boundary_permissive(npc, cand, roads)) continue;
                    double req_front = (npc.speed < 2.0) ? 14.0 : 22.0;
                    double req_rear  = (npc.speed < 2.0) ? 10.0 : 14.0;
                    if (is_target_lane_safe_for_change(
                            npc, cand, pool, cfg.same_lane_tol, req_front, req_rear)) {
                        chosen = cand;
                        break;
                    }
                }
            }

            if (chosen > -900) {
                npc.target_offset = chosen;
                /* 统一入口：设置 state + 变道冷却（npc_request_state 内部处理）。 */
                npc_request_state(npc, {NpcEvent::MobilChange}, cfg);
            }
        }
mobil_done: ;
    }

    // 2. 计算 v_desired（碰撞冷却期间 v_desired=0）
    double v = npc.speed;
    double v_desired = 0.0;
    double eff_target_vx = npc.target_vx;
    if (roads && roads->loaded() && npc.road_id >= 0) {
        double r_lim = roads->speed_limit(npc.road_id, npc.lane_id, npc.s, 33.3);
        if (r_lim > 0.5 && r_lim < eff_target_vx) {
            eff_target_vx = r_lim;
        }
        if (route && route->ok() && npc.route_dir > 0) {
            double look_s = std::min(route->total_length(), npc.route_s + 20.0);
            int rid_ahead = -1, ridx_ahead = -1;
            double s_ahead = 0.0;
            route->locate(look_s, rid_ahead, s_ahead, ridx_ahead);
            if (rid_ahead >= 0) {
                double a_lim = roads->speed_limit(rid_ahead, npc.lane_id, s_ahead, 33.3);
                if (a_lim > 0.5 && a_lim < eff_target_vx) {
                    eff_target_vx = a_lim;
                }
            }
        }
    }
    if (uturn_yield) {
        /* 对向车让行掉头中的 ego：压制一切纵向目标（保持刹车），
         * 掉头完成（ego_maneuvering=false）后恢复。 */
        v_desired = 0.0;
    } else if (!in_crash_cooldown) {
        if (npc.state == NpcState::Stopped || npc.state == NpcState::StopForTL) {
            v_desired = 0.0;
        } else if (npc.state == NpcState::CutIn) {
            // CutIn 期间：纵向减速 cfg.cutin_longitudinal_decel m/s（避免变道时冲撞侧后车），
            // 仍按 IDM 跟前车（gap 不足时进一步减速），但上限为 eff_target_vx - decel。
            double cap = std::max(0.0, eff_target_vx - cfg.cutin_longitudinal_decel);
            if (lead != INVALID_ENTITY) {
                v_desired = idm_desired_speed(v, gap, cap, cfg, dt);
            } else {
                v_desired = cap;
            }
            // 保持 ai_state==CutIn（不要被 lead 分支覆盖成 Follow）
            npc.state = NpcState::CutIn;
        } else if (npc.state == NpcState::LaneChange) {
            /* 保持 ai_state==LaneChange（MOBIL 横向插值进行中）：
             * 纵向只按 IDM/目标速度推进，不得把状态改回 Follow/Cruise ——
             * 旧实现无条件覆盖，导致变道只横移一帧即中止（2026-11 修复）。 */
            const double headway_scale = 0.85 + 0.075 * static_cast<double>(npc.id % 5);
            v_desired = (lead != INVALID_ENTITY)
                ? idm_desired_speed(v, gap, eff_target_vx, cfg, dt, headway_scale)
                : eff_target_vx;
        } else if (lead != INVALID_ENTITY) {
            npc.state = NpcState::Follow;
            /* E4: 碰撞死锁恢复 — 碰撞分离后两车间距过小（gap < 2m），
             * IDM 计算 gap_error 极负 → v_desired=0 → 两车都停住不动。
             * 仅当前车已开始拉远（speed > 0.5）时临时放宽 gap 起步，避免追尾静止前车。 */
            if (gap < 2.0 && npc.speed < 0.5 && pool[lead].speed > 0.5) {
                gap = 10.0;
            }
            const double headway_scale = 0.85 + 0.075 * static_cast<double>(npc.id % 5);
            v_desired = idm_desired_speed(v, gap, eff_target_vx, cfg, dt, headway_scale);
        } else {
            npc.state = NpcState::Cruise;
            v_desired = eff_target_vx;
        }
        if (lane_drop_yield) {
            /* 拉链合流防死锁：若前方本身有足够安全距（> 6.5m）却因并排卡在 0 速，
             * 保持 1.2 m/s 低速蠕行以错开车身、让出/寻找空当，避免两车永远原地互锁。 */
            if (v < 0.8 && gap > 6.5) {
                v_desired = std::min(v_desired, 1.2);
            } else {
                v_desired = std::min(v_desired, std::max(0.0, v - cfg.brake_rate * dt));
            }
            if (npc.state == NpcState::Cruise || npc.state == NpcState::Follow) {
                npc.state = NpcState::Yield;
            }
        }
    }

    // 2.5 交叉冲突区预测让行（非 Stop/StopForTL 时避免路口硬挤或侧碰）
    if (!in_crash_cooldown &&
        npc.state != NpcState::Stopped &&
        npc.state != NpcState::StopForTL) {
        auto yres = evaluate_crossing_conflict_yield(npc, pool);
        if (yres.should_yield && yres.speed_cap < v_desired) {
            v_desired = yres.speed_cap;
            if (npc.state == NpcState::Cruise || npc.state == NpcState::Follow) {
                npc.state = NpcState::Yield;
            }
        }
    }

    // 3. v_desired → throttle/brake（碰撞冷却期间保持刹车）
    double throttle = 0.0, brake = in_crash_cooldown ? 1.0 : 0.0;
    if (!in_crash_cooldown) {
        double dv = v_desired - v;
        if (dv > 0.01) {
            throttle = std::min(1.0, dv / (cfg.accel_rate * dt + 0.01));
            throttle = std::max(0.2, throttle);
        } else if (dv < -0.01) {
            brake = std::min(1.0, -dv / (cfg.brake_rate * dt + 0.01));
        }
    }
    npc.throttle = throttle;
    npc.brake = brake;

    // 4. 纵向积分：step_bicycle 只用来更新 speed（steer=0），位置随后覆盖
    step_bicycle(npc, dt, throttle, brake, 0.0);

    // 5. 位置更新
    // Phase 2: npc.road_pos.ok() 时优先用 RoadPosition 推进——沿真实 OpenDRIVE
    // 拓扑 RM_PositionMoveForward，过路口按 junction_angle 选支路，杜绝单链 Route
    // 在 fork/merge/toll 多通道处丢支路。否则走旧 route/世界系兜底逻辑。
    //
    // 对向 NPC (route_dir < 0) 不能用 road_pos.advance：该 API 只能沿道路 +s 方向
    // 推进，对向车需要 -s 方向。交给 road_pos 会导致位置前进但朝向翻转（车头朝后
    // 却向前移动），route_s 只增不减永远不触发回收，最终在路网末端被回收后反复
    // 出现在 ego 前方——与 ego 同向行驶但 OBB 朝向相反，在窄路段易发生碰撞。
    // 改走旧 route 分支（route_s += route_dir * speed * dt）正确处理对向后退，
    // 到达 route 起点时直接停用（不 recycle，见下方说明）。
    if (npc.offroute_transition && roads && roads->loaded() &&
        !in_crash_cooldown) {
        // 路口穿盒过渡：世界系直行到续接落点再落位，位置连续不瞬移。
        (void)step_offroute_transition(
            npc, pool, *roads, dt,
            [](const char* msg) { LOG_WARN("flowsim", "%s", msg); });
    } else if (npc.road_pos.ok() && roads && roads->loaded() && npc.route_dir >= 0) {
        // ── RoadPosition 推进分支 ──
        // junction_angle 由 NPC 路口转向意图（turn_intent）决定：直行/左/右，
        // esmini 只在 advance 遇到 junction 时用它选连接 road（M3 路口按需选支路）。
        // esmini 语义（RoadManager.cpp MoveToConnectingRoad，2026-08 实测）：
        //   deltaHeading = (连接 road 行驶方向航向 - 本车行驶航向) mod 2π，
        //   junctionSelectorAngle 取 |deltaHeading - angle| 最小者。
        //   故 0=直行（deltaHeading≈0）、M_PI/2=左转、3M_PI/2=右转。
        //   ⚠ esmini 头文件注释写 "pi=straight pi/2=right 3pi/2=left" 是错的，
        //   straight 的 deltaHeading 恒为 0，绝不可能等于 π（=180° 掉头）。
        double dist = npc.speed * dt;
        double junc_angle = 0.0;
        if (npc.turn_intent == 1) {
            junc_angle = M_PI / 2.0;          /* 左转 */
        } else if (npc.turn_intent == 2) {
            junc_angle = 3.0 * M_PI / 2.0;    /* 右转 */
        } else {
            junc_angle = 0.0;                 /* 直行 */
        }
        /* 多 OD 路线在环道/急弯 junction 的接管：esmini 的 advance 只沿
         * OpenDRIVE lane successor 走，inline 路网在环道入口可能选到反向
         * 连接（实测 roundabout_yield：NPC 到北点后 x 39→2→6→10 反向）。
         * 当 route_s 跨到下一段真实 road 时，直接 relocate 到该段的 route
         * 位置，绕过 successor 选择；其余情况仍走 advance（保留路口转向）。 */
        bool route_relocated = false;
        if (route && route->ok() && dist > 0.0) {
            int cur_rid = 0, cur_idx = -1;
            int nxt_rid = 0, nxt_idx = -1;
            double cur_s = 0.0, nxt_s = 0.0;
            route->locate(npc.route_s, cur_rid, cur_s, cur_idx);
            route->locate(npc.route_s + dist, nxt_rid, nxt_s, nxt_idx);
            if (cur_idx >= 0 && nxt_idx > cur_idx && nxt_rid >= 0) {
                double lane_off = lane_internal_from_offset(
                    *roads, nxt_rid, npc.lane_id, nxt_s, npc.offset);
                const double old_x = npc.x, old_y = npc.y;
                const double old_offset = npc.offset;
                if (npc.road_pos.relocate(*roads, nxt_rid, npc.lane_id, nxt_s, lane_off)) {
                    npc.route_s += dist;
                    route_relocated = true;
                    /* beside join 接缝：相邻段参考线横向错开 10.5m（设计值），
                     * offset 原样保留会让世界坐标整段平移 10.5m 瞬移
                     * （park 38 次跳移、actor23 跳入 ego 走廊后追尾）。
                     * 世界位置连续是硬约束：offset 改为旧位置在新参考线
                     * 下的横向坐标，再以变道速率渐变回目标车道中心，
                     * 与 ego align_ref_path_step taper 等价。 */
                    WorldPos seam_wp;
                    if (npc.road_pos.world(seam_wp)) {
                        const double nx = -std::sin(seam_wp.h);
                        const double ny = std::cos(seam_wp.h);
                        const double lat_shift =
                            (seam_wp.x - old_x) * nx +
                            (seam_wp.y - old_y) * ny;
                        if (std::fabs(lat_shift) > 1.5) {
                            npc.offset = old_offset - lat_shift;
                            npc.seam_target_offset = old_offset;
                            npc.seam_transition = true;
                            NpcTransitionRequest seam_req;
                            seam_req.event = NpcEvent::MobilChange;
                            seam_req.target_offset = old_offset;
                            (void)npc_request_state(npc, seam_req, cfg);
                        }
                    }
                }
            }
        }
        bool adv_ok = true;
        if (!route_relocated && dist > 0.0) {
            adv_ok = npc.road_pos.advance(dist, junc_angle);
        }
        if (!adv_ok) {
            // 推进失败（路网边界）→ route NPC recycles；无 route 标记的支路 NPC 优先续接 route、
            // 其次扫描回绕本段空位；若临时全占则原地停车等待，严禁强行 180° 翻转跳回主路线。
            if (route && route->ok() && npc.route_dir != 0) {
                recycle_npc(npc, *route, ego_route_s, pool, roads, cycle, cfg, dt);
            } else if (try_continue_offroute_npc(npc, pool, roads, route, cycle)) {
                NpcTransitionRequest reset_req;
                reset_req.event = NpcEvent::Recycle;
                (void)npc_request_state(npc, reset_req, cfg);
            } else {
                npc.speed = 0.0;
                npc.vx = 0.0; npc.vy = 0.0;
            }
        } else {
            // sync 横向 offset 到 road_pos（E2/CutIn 平滑插值后的 npc.offset）
            // 然后用 road_pos.world() 取路网对齐世界坐标
            //
            // ── Bug 修复（"NPC 骑线行驶" / "车晃来晃去"）──
            // npc.offset 语义是「相对道路参考线（lane_id=0）的横向偏移」，
            // 与 init 时 (flowsim_node.cpp:554) `e.offset = lane_center_t + fp.offset`
            // 一致。但 RoadPosition::set_offset 内部调用
            //   RM_SetLanePosition(handle, roadId, laneId, offset, s, false)
            // 当 laneId != 0 时 offset 语义为「相对车道中心的偏移」(lane-internal)。
            //
            // 旧格式 NPC init road_pos 时用真实 lane_id (flowsim_node.cpp:602，
            // 如 -1/-2/+1)，直接传 npc.offset(road ref) 会让车被推到车道边界
            // （实测 NPC1 在 y=-3.50 骑线行驶、motion_direction invariant 失败）。
            // 新格式 NPC 用 lane_id=0 init，offset 语义匹配，不报此 bug。
            //
            // 修复：先取 road_pos 刚 advance 后的 lane_id（可能与上一帧 npc.lane_id
            // 不同，过路口时 esmini 可能切车道），把 npc.offset 转换为
            //   lane_internal = npc.offset - lane_center_t
            // C-2: 用 lane_frenet.h::lane_internal_from_offset 替换手写公式，
            // lane_id == 0 时 helper 直接返回 ref_offset（即 npc.offset），无需转换。
            double lane_internal = npc.offset;
            int rp_lane = npc.road_pos.lane_id();
            if (rp_lane != 0 && roads && roads->loaded()) {
                int    rp_road = npc.road_pos.road_id();
                double rp_s    = npc.road_pos.s();
                lane_internal = lane_internal_from_offset(*roads, rp_road, rp_lane,
                                                          rp_s, npc.offset);
            }
            npc.road_pos.set_offset(lane_internal);
            WorldPos wp;
            /* 接缝过渡期 offset 可在路面外侧（分流 +8.75），esmini
             * lane position 会把位置钳回路缘（实测仍跳 8.9m）。
             * 过渡期世界坐标改走参考线 + offset 直算（lane 0 无钳制），
             * road_pos 只负责 s 推进；过渡完成自动回正常路径。 */
            bool seam_world_ok = false;
            if (npc.seam_transition && roads && roads->loaded()) {
                seam_world_ok = roads->frenet_to_world(
                    npc.road_pos.road_id(), 0, npc.road_pos.s(),
                    npc.offset, wp);
            }
            if (!seam_world_ok && npc.road_pos.world(wp)) {
                /* 通用接缝检测：分流接缝不走跨段 relocate（advance 沿
                 * successor 直接换段），relocate 处的 seam 设置触发不到，
                 * 世界坐标仍整段平移（实测跳 8.9m）。此处以世界坐标
                 * 横向跳变 >1.5m 为准统一触发 offset 连续化；recycle/
                 * 编舞传送已先写 npc.x/y，不会误触发。 */
                if (!npc.seam_transition && !in_crash_cooldown &&
                    npc.speed > 0.5 && roads && roads->loaded()) {
                    const double nx = -std::sin(wp.h);
                    const double ny = std::cos(wp.h);
                    const double lat_shift =
                        (wp.x - npc.x) * nx + (wp.y - npc.y) * ny;
                    const double along_shift =
                        (wp.x - npc.x) * std::cos(wp.h) +
                        (wp.y - npc.y) * std::sin(wp.h);
                    if (std::fabs(lat_shift) > 0.5 &&
                        std::fabs(along_shift) < 5.0) {
                        npc.seam_target_offset = npc.offset;
                        npc.offset -= lat_shift;
                        npc.seam_transition = true;
                        NpcTransitionRequest seam_req;
                        seam_req.event = NpcEvent::MobilChange;
                        seam_req.target_offset = npc.seam_target_offset;
                        (void)npc_request_state(npc, seam_req, cfg);
                        seam_world_ok = roads->frenet_to_world(
                            npc.road_pos.road_id(), 0, npc.road_pos.s(),
                            npc.offset, wp);
                    }
                }
                seam_world_ok = true;
            }
            if (seam_world_ok) {
                /* ── P1.2 修复：crash_cooldown 期间不覆写 npc.x/y ──
                 *
                 * 原实现无条件 `npc.x = wp.x; npc.y = wp.y;` —— 但 crash_cooldown
                 * 期间 collision.cpp::apply_collision_response 已把车纵向分离
                 * （route_dir!=0 改 route_s；route_dir==0 改 npc.x/y）。road_pos
                 * 内部 s 未同步 → world() 取回碰撞前位置 → 覆盖 collision 写入
                 * 的分离位置 → 两车再次重叠 → cooldown 重置 → 永久卡死。
                 *
                 * 修复：crash_cooldown 期间保留 collision 写入的 npc.x/y/heading，
                 * 仅同步 Frenet 字段（road_id/lane_id/s/route_s）。同时用
                 * world_to_frenet 反向 sync road_pos 到分离后位置，让 cooldown
                 * 结束后第一帧 advance 用正确 s，不会跳回碰撞前位置。 */
                if (!in_crash_cooldown) {
                    npc.x = wp.x;
                    npc.y = wp.y;
                    npc.z = wp.z;
                    double h = wp.h + (npc.route_dir < 0 ? M_PI : 0.0);
                    while (h >  M_PI) h -= 2.0 * M_PI;
                    while (h < -M_PI) h += 2.0 * M_PI;
                    apply_road_heading(npc, h, dt);
                } else {
                    /* crash_cooldown: 用 collision-separated route_s 重建 road_pos，
                     * 而非用 (x,y) 反向 sync — 后者会回到碰撞前位置，使分离失效。
                     * 同时同步世界坐标，让 crash_cooldown 结束后第一帧位置正确。
                     * P3: 同 recycle_npc，用 npc.lane_id + lane-internal offset=0
                     * 而非 lane_id=0（否则 esmini 返回 h=PI 致 heading 翻转）。
                     * P4: 用 relocate 而非 init（同 recycle_npc 修复），
                     * 避免 RM_DeletePosition 破坏 esmini handle 数组。 */
                    if (route && route->ok() && npc.route_dir != 0) {
                        int rid = 0, ridx = -1;
                        double s_local = 0.0;
                        route->locate(npc.route_s, rid, s_local, ridx);
                        if (rid < 0 && ridx >= 0) {
                            if (ridx + 1 < route->count() && route->seg(ridx + 1).road_id >= 0) {
                                ridx = ridx + 1;
                                rid = route->seg(ridx).road_id;
                                s_local = route->seg(ridx).s0;
                            } else if (ridx > 0 && route->seg(ridx - 1).road_id >= 0) {
                                ridx = ridx - 1;
                                rid = route->seg(ridx).road_id;
                                s_local = route->seg(ridx).s0 + route->seg(ridx).length;
                            }
                        }
                        if (rid >= 0) {
                            double lane_off = lane_internal_from_offset(
                                *roads, rid, npc.lane_id, s_local, npc.offset);
                            if (!npc.road_pos.relocate(*roads, rid, npc.lane_id, s_local, lane_off)) {
                                int fb_lane = (npc.route_dir >= 0) ? -1 : 1;
                                double fb_off = lane_internal_from_offset(
                                    *roads, rid, fb_lane, s_local, npc.offset);
                                if (npc.road_pos.relocate(*roads, rid, fb_lane, s_local, fb_off)) {
                                    npc.lane_id = fb_lane;
                                    npc.offset = offset_from_lane_internal(
                                        *roads, rid, fb_lane, s_local, fb_off);
                                    npc.target_offset = npc.offset;
                                }
                            }
                            WorldPos wp_sep;
                            if (npc.road_pos.world(wp_sep)) {
                                npc.x = wp_sep.x;
                                npc.y = wp_sep.y;
                                npc.z = wp_sep.z;
                                double h = wp_sep.h + (npc.route_dir < 0 ? M_PI : 0.0);
                                while (h >  M_PI) h -= 2.0 * M_PI;
                                while (h < -M_PI) h += 2.0 * M_PI;
                                /* 碰撞分离同步也不绕过落位对齐 blend */
                                apply_road_heading(npc, h, dt);
                            }
                        }
                    } else if (npc.road_id >= 0 && roads && roads->loaded()) {
                        // Off-route road_pos vehicles (cross streets / side branches): keep road_pos
                        // synchronized on current road_id after collision separation so cooldown expiry
                        // does not snap back to the pre-collision pose.
                        WorldPos own_wp{};
                        if (roads->frenet_to_world(npc.road_id, 0, std::max(0.0, npc.s), 0.0, own_wp)) {
                            const OwnRoadProjection proj = project_onto_road_tangent(
                                npc.x, npc.y, npc.z, own_wp.x, own_wp.y, own_wp.z, own_wp.h);
                            if (proj.valid) {
                                const double s_sep = std::max(0.0, npc.s + proj.along);
                                int sync_lane = (npc.lane_id != 0) ? npc.lane_id : -1;
                                /* Lane ids belong to the current road; a -2
                                 * from a wide road is invalid on a 2-lane
                                 * ramp and spams esmini SetLanePosition. */
                                const std::vector<int> valid_lanes =
                                    roads->drivable_lane_ids(npc.road_id, s_sep);
                                if (!valid_lanes.empty() &&
                                    std::find(valid_lanes.begin(), valid_lanes.end(), sync_lane) == valid_lanes.end()) {
                                    sync_lane = (npc.route_dir >= 0) ? -1 : 1;
                                    npc.lane_id = sync_lane;
                                }
                                const double lane_off = lane_internal_from_offset(
                                    *roads, npc.road_id, sync_lane, s_sep, proj.lat);
                                if (npc.road_pos.relocate(*roads, npc.road_id, sync_lane, s_sep, lane_off)) {
                                    npc.s = s_sep;
                                    npc.offset = proj.lat;
                                    npc.target_offset = proj.lat;
                                }
                            }
                        }
                    }
                }
            }
            // 同步 Frenet 字段（same_lane/lane_change_safe 等用 npc.offset 比较，
            // 但 npc.road_id/lane_id/s 也需更新供下游逻辑/调试使用）
            FrenetPos fp;
            if (npc.road_pos.frenet(fp)) {
                /* M3：过路口（road_id 变化）后重新随机转向意图，避免一直右转
                 * 绕圈/死循环。只在顺行推进分支内做，recycle 传送（recycle_npc
                 * 会改 road_id）不触发——recycle 后 road_pos.relocate 已重新定位，
                 * 此处 fp 反映的是推进后位置，正常路口穿越才会跨 road。 */
                if (fp.road_id != npc.road_id) {
                    int r = sim_rng_below(&g_npc_rng, 10);
                    npc.turn_intent = (r < 6) ? 0 : ((r % 2) ? 1 : 2);  /* 60% 直, 20% 左, 20% 右 */
                    LOG_INFO("flowsim", "M3 diag: npc%d crossed %d -> %d intent=%d",
                             npc.scenario_id, npc.road_id, fp.road_id, npc.turn_intent);
                    /* route 多链：NPC 在路口左转/右转进入主 route 之外的分支/匝道
                     * 时，route.index_of 无法映射 route_s。在此提前标记 off-route，
                     * 下方 route_s 同步块据此把 route_dir 置 0，让 find_lead/recycle
                     * 回退世界系比较，NPC 仍由 road_pos.advance 沿真实拓扑行驶。 */
                    if (route && route->ok() && route->index_of(fp.road_id) < 0) {
                        npc.route_dir = 0;
                    }
                    /* 路口连接段几何可能与主路中心相差数米；road 切换本身是
                     * 拓扑跳变，不标记会被 temporal invariant 当成物理瞬移
                     * （600s 场景在 x≈558 左转 NPC 实测 Δpos=10.8m / 1s）。
                     * 标记为显式传送；真实物理连续性由连接段/road_pos 负责。 */
                    npc.last_teleport_cycle = cycle;
                }
                npc.road_id = fp.road_id;
                npc.lane_id = fp.lane_id;
                npc.s = fp.s;
                // 注意：fp.offset 是 lane 内 offset（lane_id=0 时 = npc.offset）。
                // npc.offset 保持由 E2/CutIn 插值驱动的值，不覆盖。
            }
            // route_s 同步：用 route.index_of + to_route_s 把 road_pos 的 (road,s)
            // 映射回 route 累计 s，让 recycle_npc / find_lead 的 route_s 比较仍有效
            // crash_cooldown 期间跳过此同步，保留 collision 分离后的 route_s，
            // 避免碰撞分离 2m 后被 road_pos 的碰撞前位置覆盖→分离失效→永久卡死。
            if (route && route->ok() && npc.route_dir != 0 && !in_crash_cooldown) {
                int ei = route->index_of(npc.road_id);
                if (ei >= 0) {
                    npc.route_s = route->to_route_s(ei, npc.s);
                    // 越界 → recycle
                    if ((npc.route_dir > 0 && npc.route_s > route->total_length()) ||
                        (npc.route_dir < 0 && npc.route_s < 0.0)) {
                        recycle_npc(npc, *route, ego_route_s, pool, roads, cycle, cfg, dt);
                    }
                }
            }
            npc.route_fail_count = 0;  // 成功 → 清零
        }
    } else if (route && route->ok() && npc.route_dir != 0 && roads) {
        // ── 中央 Frenet 车道跟随：沿 route 推进 s，反算世界坐标 ──
        // 对向 NPC (route_dir<0) 走此分支（road_pos.advance 不支持 -s 方向）。
        // B1: 保存推进前的 route_s，frenet_to_world 失败时回滚。
        //     原实现失败时 route_s 已推进但 npc.x/y 未更新，下一帧 step_bicycle
        //     会用旧 heading 做世界系直线积分把 NPC 沿切线推离路网 → 飞出。
        double old_route_s = npc.route_s;
        /* 对向车不得逆行进入长虚拟跳段/单向段：中央 route 是 ego
         * 路线，虚拟跳段（cbd 大环 671m）与单向匝道没有对向车道，
         * 逆穿必然 heading 翻转/浮空（nightly cbd_avenue total=15）。
         * 路口盒 fillet 虚拟段（<60m）是合法穿越，不拦。触发即在
         * 当前双向段内回收循环（recycle_npc 对向目标同口径）。 */
        if (npc.route_dir < 0 && npc.speed > 0.0) {
            const double next_s = npc.route_s - npc.speed * dt;
            int n_rid = 0, n_idx = -1, c_rid = 0, c_idx = -1;
            double n_sl = 0.0, c_sl = 0.0;
            route->locate(next_s, n_rid, n_sl, n_idx);
            route->locate(npc.route_s, c_rid, c_sl, c_idx);
            if (n_idx >= 0 && n_idx != c_idx) {
                const RouteSeg& nseg = route->seg(n_idx);
                bool forbidden = nseg.is_virtual && nseg.length > 60.0;
                if (!forbidden && !nseg.is_virtual && n_rid >= 0 &&
                    roads->loaded()) {
                    bool has_oncoming = false;
                    for (int lid : roads->drivable_lane_ids(
                             n_rid, nseg.s0 + nseg.length * 0.5))
                        if (lid > 0) has_oncoming = true;
                    forbidden = !has_oncoming;
                }
                if (forbidden) {
                    LOG_WARN("flowsim",
                             "npc actor%d oncoming blocked from "
                             "entering %s segment (road=%d len=%.0fm) "
                             "at route_s=%.1f -- recycling inside "
                             "two-way stretch",
                             npc.scenario_id,
                             nseg.is_virtual ? "long virtual"
                                             : "one-way",
                             n_rid, nseg.length, npc.route_s);
                    recycle_npc(npc, *route, ego_route_s, pool, roads,
                                cycle, cfg, dt);
                    return;
                }
            }
        }
        npc.route_s += (double)npc.route_dir * npc.speed * dt;
        // 顺行 NPC (route_dir>0) 到达 route 末端 → recycle 到 ego 后方形成持续车流。
        // 对向 NPC (route_dir<0) 到达 route 起点 → recycle 回 route 末端（循环车流）。
        //   历史：旧实现到起点即 inactive（对向车流跑完就消失）；更早的
        //   "回 ego 前方"回收在单向高速把对向车放到路外（d4ac6b0 事故），
        //   recycle_npc 对向目标已改为 route 末端（2026-08 修复），循环安全。
        if (npc.route_dir > 0 && npc.route_s > route->total_length()) {
            recycle_npc(npc, *route, ego_route_s, pool, roads, cycle, cfg, dt);
        } else if (npc.route_dir < 0 && npc.route_s < 0.0) {
            recycle_npc(npc, *route, ego_route_s, pool, roads, cycle, cfg, dt);
            return;
        }
        int rid = 0, ridx = -1;
        double s_local = 0.0;
        route->locate(npc.route_s, rid, s_local, ridx);
        WorldPos wp;
        /* 虚拟 fillet 段 rid=-1：frenet_to_world 必失败，旧实现把对向车
         * 在路口盒接缝处速度瞬清零、5 帧后停用（park actor208 等多车
         * route_s=318.2 同点死亡，temporal accel=-12.59 FAIL）。
         * 与 ego ref_path 同口径走 sample_pose 折线插值，中心点加
         * offset 法向（n=(-sin h, cos h)，与 seam 连续化同约定）。 */
        bool frenet_ok;
        if (rid >= 0) {
            frenet_ok = roads->frenet_to_world(rid, 0, s_local, npc.offset, wp);
        } else {
            double cx = 0.0, cy = 0.0, ch = 0.0;
            frenet_ok = route->sample_pose(*roads, npc.route_s, cx, cy, ch);
            if (frenet_ok) {
                wp.x = cx - std::sin(ch) * npc.offset;
                wp.y = cy + std::cos(ch) * npc.offset;
                wp.z = npc.z;
                wp.h = ch;
            }
        }
        if (frenet_ok) {
            npc.x = wp.x;
            npc.y = wp.y;
            npc.z = wp.z;
            /* 位置用 lane0+offset（横向正确）；航向不用 esmini lane0 的 h
             * （type=none 参考线 h 在 0/π 间跳 → 对向 +π 后仍翻转），
             * 改用中心线两点几何切线 × route_dir。 */
            double h = wp.h + (npc.route_dir < 0 ? M_PI : 0.0);
            if (!road_tangent_heading(*roads, rid, s_local, npc.offset,
                                     npc.route_dir, h)) {
                while (h >  M_PI) h -= 2.0 * M_PI;
                while (h < -M_PI) h += 2.0 * M_PI;
            }
            apply_road_heading(npc, h, dt);
            if (rid >= 0) {  // 虚拟段保留上一真实 road 归属
                npc.road_id = rid;
                npc.s = s_local;
            }
            npc.route_fail_count = 0;  // 成功 → 清零
        } else {
            // B1: frenet_to_world 失败。回滚 route_s，速度归零防切线飞出；
            //     顺行 NPC 连续失败 ≥5 帧（250ms）强制 recycle；
            //     对向 NPC 连续失败 ≥5 帧直接停用（同样避免错误回收）。
            npc.route_s = old_route_s;
            npc.speed = 0.0;
            npc.vx = 0.0; npc.vy = 0.0;
            npc.route_fail_count++;
            if (npc.route_fail_count >= 5) {
                if (npc.route_dir < 0) {
                    /* 停用 = 声明 actor 从世界消失，绝不静默：点名 + 全部
                     * 定位字段，配置/路网问题靠这行日志定位（曾有 actor
                     * 出生路外吸附到虚拟段、5 帧后无声消失）。 */
                    LOG_ERROR("flowsim",
                              "npc actor%d deactivated: frenet_to_world failed "
                              "%d frames (road=%d lane=%d s=%.1f offset=%.2f "
                              "route_s=%.1f route_dir=%d locate_rid=%d "
                              "locate_idx=%d at (%.1f,%.1f))",
                              npc.scenario_id, npc.route_fail_count,
                              npc.road_id, npc.lane_id, npc.s, npc.offset,
                              npc.route_s, npc.route_dir, rid, ridx,
                              npc.x, npc.y);
                    npc.active = false;
                    return;
                }
                LOG_WARN("flowsim",
                         "npc actor%d force-recycled: frenet_to_world failed "
                         "%d frames (road=%d lane=%d s=%.1f offset=%.2f "
                         "route_s=%.1f route_dir=%d locate_rid=%d "
                         "locate_idx=%d at (%.1f,%.1f))",
                         npc.scenario_id, npc.route_fail_count,
                         npc.road_id, npc.lane_id, npc.s, npc.offset,
                         npc.route_s, npc.route_dir, rid, ridx,
                         npc.x, npc.y);
                recycle_npc(npc, *route, ego_route_s, pool, roads, cycle, cfg, dt);
            }
        }
    } else if (roads && roads->loaded()) {
        // ── 兜底（route/esmini 缺失或该 NPC 不在主 route 上）──
        FrenetPos f;
        if (roads->world_to_frenet(npc.x, npc.y, f, npc.z)) {
            npc.road_id = f.road_id;
            npc.lane_id = f.lane_id;
            npc.s = f.s;
            /* ── Bug 修复：原 `npc.offset = f.offset` 把「车道内偏移」当成
             * 「相对参考线偏移」直接覆盖，是"NPC 在车道间变来变去"的根因。
             *
             * f.offset 是 esmini 报告的 lane 内偏移（车相对 lane 中心的横向偏移），
             * 范围约 [-lw/2, +lw/2]，对在车道中心的 NPC ≈ 0。而 npc.offset 语义是
             * 「相对道路参考线（lane_id=0）的横向偏移」，与 init 时
             * (flowsim_node.cpp:540) `e.offset = lane_center_t + fp.offset` 一致：
             *   lane_center_t = sign(lane_id) * (|lane_id| - 0.5) * lane_width
             *
             * 原代码用 f.offset（≈0）覆盖 npc.offset（如 -1.75）→ 下一帧
             * frenet_to_world(f.road_id, 0, f.s, npc.offset=0, wp) 把 NPC 投到
             * 参考线（y=0）而非原车道（y=-1.75）→ world_to_frenet 在车道边界
             * 抖动把 NPC 反复 snap 到不同 lane_id → npc.y 在 -1.75 / 0 / +1.75
             * 间"变来变去"。
             *
             * 修复：与 init 一致，把 f.offset 转换为 lane_center + f.offset 后
             * 再写入 npc.offset，保持横向位置语义一致。
             * C-2: 用 lane_frenet.h::offset_from_lane_internal 替换手写公式。 */
            npc.offset = offset_from_lane_internal(*roads, f.road_id, f.lane_id,
                                                    f.s, f.offset);
            /* NPC 横向控制权归零：兜底 NPC 通常 route_dir=0（不在主 route 上），
             * 不参与变道，强制 target_offset = offset 让它沿当前车道直行。
             * 注意此处 offset 已是正确的 lane_center + f.offset。 */
            npc.target_offset = npc.offset;
            // B2: world→frenet→world 回投闭环。原实现只用 world_to_frenet
            //     更新 Frenet 字段，npc.x/y 仍是 step_bicycle 世界系直线积分结果
            //     —— 弯道/匝道上车会沿切线飞出。frenet_to_world 把 NPC 投回路面。
            //     注意第四个参数用 npc.offset（lane_center + f.offset）而非 f.offset，
            //     与上面的转换保持一致，否则 wp.y 仍会落到参考线而非车道中心。
            WorldPos wp;
            if (roads->frenet_to_world(f.road_id, 0, f.s, npc.offset, wp)) {
                npc.x = wp.x;
                npc.y = wp.y;
                apply_road_heading(npc, wp.h, dt);
            }
        }
    }
}

void npc_init_route(Entity& npc, const Route& route, int dir) {
    int idx = route.index_of(npc.road_id);
    if (idx < 0) {
        npc.route_dir = 0;   // 不在主 route（横交支路等合法情形）→ road_pos 推进
        return;
    }
    // B5: 负 s（actor 放在 road 起点之前，或对向车 road 链上的 s 反向）
    // 会让 to_route_s 算出负 route_s，多个负 s NPC 被 locate() clamp 到 0
    // 后全部叠在 route 起点。直接置 route_dir=0 让其走世界系兜底分支。
    if (!std::isfinite(npc.s) || npc.s < 0.0) {
        LOG_WARN("flowsim",
                 "npc actor%d not hung on route: invalid s=%.1f "
                 "(road=%d lane=%d at (%.1f,%.1f)) — declared off-network?",
                 npc.scenario_id, npc.s, npc.road_id, npc.lane_id,
                 npc.x, npc.y);
        npc.route_dir = 0;
        return;
    }
    /* 段合法性校验：route 段经路口 fillet 修剪后 length < road 全长、
     * s0 > 0，声明位置落在修剪区（或越出段末被 world_to_frenet 钳到
     * road 端点）时，to_route_s 会落进相邻虚拟连接段（road_id=-1），
     * 步进 locate rid=-1 → frenet_to_world 连败 5 帧 → 对向车被停用
     * （unprotected_left_turn actor2 出生路外 120m 即此路径）。
     * 挂 route 前用 locate 回环对账：候选 route_s 必须仍定位回本段
     * 本 road；否则不挂 route（route_dir=0 走 road_pos 沿真实拓扑
     * 推进，至少车还在世界里）并 WARN 点名。 */
    const RouteSeg& seg = route.seg(idx);
    /* span 段（高架中段）外、road 内的声明是合法贯通车流：不挂 ego
     * route，road_pos 沿整条主线推进（两端出画处 off-route 续接回绕）。
     * 这不是配置错误，不 WARN；s 越出 road 全长才是声明路外。 */
    if (!seg.is_virtual && seg.road_length > seg.length + 1e-6 &&
        npc.s >= 0.0 && npc.s <= seg.road_length &&
        /* >30m 才算 span 外贯通段；路口 fillet 修剪区 (<=25m) 内的
         * 声明仍走下方 WARN，那是真配置可疑区。 */
        (npc.s < seg.s0 - 30.0 || npc.s > seg.s0 + seg.length + 30.0)) {
        npc.route_dir = 0;
        return;
    }
    const double cand_route_s = route.to_route_s(idx, npc.s);
    int loc_rid = 0, loc_idx = -1;
    double loc_s = 0.0;
    route.locate(cand_route_s, loc_rid, loc_s, loc_idx);
    if (seg.is_virtual || seg.road_id < 0 || loc_idx != idx ||
        loc_rid != npc.road_id) {
        LOG_WARN("flowsim",
                 "npc actor%d not hung on route: s=%.1f outside route seg "
                 "idx=%d road=%d [s0=%.1f, s0+len=%.1f] -> route_s=%.1f "
                 "locates to idx=%d rid=%d (virtual/overshoot) at (%.1f,%.1f)"
                 " — declared off-network or in junction trim zone?",
                 npc.scenario_id, npc.s, idx, npc.road_id, seg.s0,
                 seg.s0 + seg.length, cand_route_s, loc_idx, loc_rid,
                 npc.x, npc.y);
        npc.route_dir = 0;
        return;
    }
    npc.route_dir = (dir < 0) ? -1 : 1;
    npc.route_s   = cand_route_s;
}

void step_npc_pedestrian(Entity& ped, double dt, const NpcAiConfig& cfg,
                         FlowRoadNetwork* roads, const EntityPool* pool) {
    // 完全静止的行人（vx=0 && vy=0）保持原地
    if (ped.vx == 0.0 && ped.vy == 0.0) {
        ped.speed = 0.0;
        return;
    }

    // 已停在路边：累计等待计时器，到时反向
    if (ped.ped_parked) {
        ped.ped_wait_timer += dt;
        if (ped.ped_wait_timer >= cfg.ped_wait_time) {
            ped.ped_wait_timer = 0.0;
            ped.ped_parked = 0;
            ped.vx = -ped.vx;
            ped.vy = -ped.vy;
        }
        return;
    }

    // 沿路网步行（有 road_id 的路边行人）：推进 s 并按车道几何取世界坐标，
    // 弯道/OSM 路上不会沿世界直线走出路面。横穿行人（vy!=0 或 road_id<0）走世界系。
    if (roads && roads->loaded() && ped.road_id >= 0 &&
        std::fabs(ped.vy) < 0.01 && std::fabs(ped.vx) > 0.01) {
        const double cand_s = ped.s + std::fabs(ped.vx) * dt;
        const double lane_off = lane_internal_from_offset(
            *roads, ped.road_id, ped.lane_id, cand_s, ped.offset);
        WorldPos wp;
        if (roads->frenet_to_world(ped.road_id, ped.lane_id, cand_s, lane_off, wp)) {
            if (pool && is_pedestrian_step_blocked_by_vehicle(ped, wp.x, wp.y, *pool)) {
                ped.speed = 0.0;
                return;
            }
            ped.s = cand_s;
            ped.x = wp.x;
            ped.y = wp.y;
            ped.z = wp.z;
            ped.heading = wp.h;
            ped.speed = std::fabs(ped.vx);
            return;
        }
    }

    if (!ped.ped_home_init) {
        ped.ped_home_init = true;
        ped.ped_home_x = ped.x;
        ped.ped_home_y = ped.y;
        const double spd0 = std::hypot(ped.vx, ped.vy);
        if (spd0 > 0.01) {
            ped.ped_axis_x = ped.vx / spd0;
            ped.ped_axis_y = ped.vy / spd0;
            // 非 y=0 中心横穿行人（如十字路口斑马线）：自动按 2*ped_boundary (≈16m) 做斑马线两端往返
            const bool is_legacy_y0 = (std::fabs(ped.vx) < 0.01 &&
                                       std::fabs(ped.y) <= cfg.ped_boundary + 0.5);
            if (!is_legacy_y0 && ped.road_id < 0 && ped.ped_cross_span <= 0.0) {
                ped.ped_cross_span = cfg.ped_boundary * 2.0;
            }
        }
    }

    // 斑马线前/中遇到占道或正在通过的车辆时让行停候，不走入静止或行驶车辆体内
    if (pool && is_pedestrian_step_blocked_by_vehicle(
            ped, ped.x + ped.vx * dt, ped.y + ped.vy * dt, *pool)) {
        ped.speed = 0.0;
        return;
    }

    // 移动
    step_pedestrian(ped, dt);

    // 斑马线往返（兼容任意位置/任意方向的 E/W/N/S 十字路口斑马线）
    if (ped.ped_cross_span > 0.0) {
        const double proj = (ped.x - ped.ped_home_x) * ped.ped_axis_x +
                            (ped.y - ped.ped_home_y) * ped.ped_axis_y;
        const double dir_dot = ped.vx * ped.ped_axis_x + ped.vy * ped.ped_axis_y;
        if (dir_dot > 0.0 && proj >= ped.ped_cross_span) {
            ped.x = ped.ped_home_x + ped.ped_axis_x * ped.ped_cross_span;
            ped.y = ped.ped_home_y + ped.ped_axis_y * ped.ped_cross_span;
            ped.ped_parked = 1;
        } else if (dir_dot < 0.0 && proj <= 0.0) {
            ped.x = ped.ped_home_x;
            ped.y = ped.ped_home_y;
            ped.ped_parked = 1;
        }
    } else if (std::fabs(ped.vy) > 0.01) {
        // 旧有 y=0 横穿行人：到达 ±ped_boundary 后停车等待
        if (ped.vy > 0 && ped.y >= cfg.ped_boundary) {
            ped.y = cfg.ped_boundary;
            ped.ped_parked = 1;
        } else if (ped.vy < 0 && ped.y <= -cfg.ped_boundary) {
            ped.y = -cfg.ped_boundary;
            ped.ped_parked = 1;
        }
    }
}

/* ── 统一状态转移入口 ──
 * 唯一合法修改 npc.state 的函数。
 * 按 NpcEvent 映射到 NpcState，并重置状态相关字段。 */
bool npc_request_state(Entity& npc, const NpcTransitionRequest& req,
                       const NpcAiConfig& cfg) {
    (void)cfg;
    NpcState old = npc.state;
    NpcState target = old;

    switch (req.event) {
        case NpcEvent::LeadFound:       target = NpcState::Follow;     break;
        case NpcEvent::LeadLost:        target = NpcState::Cruise;     break;
        case NpcEvent::TL_Red:          target = NpcState::StopForTL;  break;
        case NpcEvent::TL_Green:        target = NpcState::Cruise;     break;
        case NpcEvent::MobilChange:     target = NpcState::LaneChange; break;
        case NpcEvent::ChoreoCutIn:     target = NpcState::CutIn;      break;
        case NpcEvent::ChoreoOvertake:  target = NpcState::Cruise;     break;
        case NpcEvent::ScriptOverride:  target = NpcState::CutIn;     break;
        case NpcEvent::ScriptSet:        target = req.target_state;    break;
        case NpcEvent::Collision:       target = NpcState::Stopped;    break;
        case NpcEvent::Recycle:         target = NpcState::Cruise;     break;
        case NpcEvent::None:            return false;
    }

    /* 状态切换时重置状态相关字段 */
    if (target != old) {
        npc.state = target;
        /* 离开 CutIn → 释放横向控制权 */
        if (old == NpcState::CutIn && target != NpcState::CutIn) {
            npc.cutin_active = false;
            npc.cutin_pid_integral = 0.0;
            npc.cutin_pid_prev = 0.0;
        }
        /* 进入 CutIn → 初始化 PID 状态 */
        if (target == NpcState::CutIn) {
            npc.cutin_active = true;
            npc.cutin_pid_integral = 0.0;
            npc.cutin_pid_prev = 0.0;
        }
        /* 进入 LaneChange → 设冷却 + 记录源车道（中止时回退，避免停在两车道之间） */
        if (target == NpcState::LaneChange) {
            npc.lane_change_timer = cfg.mobil_lane_change_cooldown;
            npc.lane_change_from_offset = npc.offset;
            npc.lane_change_blocked_time = 0.0;
        }
        if (old == NpcState::LaneChange && target != NpcState::LaneChange) {
            npc.lane_change_blocked_time = 0.0;
        }
        /* 离开 LaneChange 但**未完成**（外部事件锁死：红灯/脚本 override 等）→
         * 回到源车道。否则 target_offset=offset 的兜底会把半途的跨线 offset
         * 当成新车道中心，车永久骑线。 */
        /* 离开 LaneChange 但未完成时，不再瞬移回源车道（会造成 50m/s+ 横向跳变与穿模）；
         * 碰撞时就地锁停，红灯/其他中止则选较近车道作为 target_offset 平滑归位。 */
        if (old == NpcState::LaneChange && target != NpcState::LaneChange &&
            std::fabs(npc.offset - npc.target_offset) > 0.01) {
            if (target == NpcState::Stopped) {
                npc.target_offset = npc.offset;
            } else {
                const double d_tgt = std::fabs(npc.offset - npc.target_offset);
                const double d_src = std::fabs(npc.offset - npc.lane_change_from_offset);
                if (d_src < d_tgt) {
                    npc.target_offset = npc.lane_change_from_offset;
                }
            }
        }
        /* 进入 StopForTL/Stopped → 立即减速 */
        if (target == NpcState::StopForTL || target == NpcState::Stopped) {
            npc.brake = 1.0;
            npc.throttle = 0.0;
        }
    }
    /* Recycle → 全量重置（无论状态是否变化）。
     * P2 修复：原本在 `if (target != old)` 内，导致已处于 Cruise 的 NPC
     * 回收时 lead_id/follow_gap/lane_change_timer/crash_cooldown 不被清零
     * （Cruise→Cruise 时 target==old 跳过整块），残留旧值（如已不存在的
     * lead_id）。移出到状态切换块外，使 Recycle 事件无条件重置这些字段。
     * cutin_active 不在此清——它只可能在 state==CutIn 时为 true，而
     * CutIn→Cruise 必有 target!=old，上面的"离开 CutIn"块已覆盖。 */
    if (req.event == NpcEvent::Recycle) {
        npc.lead_id = INVALID_ENTITY;
        npc.follow_gap = 1e9;
        npc.lane_change_timer = 0.0;
        npc.crash_cooldown = 0.0;
    }

    /* 应用请求覆盖字段（无论是否发生状态切换） */
    if (req.target_offset != NPC_REQ_UNSET) {
        npc.target_offset = req.target_offset;
    }
    if (req.target_vx != NPC_REQ_UNSET) {
        npc.target_vx = req.target_vx;
    }
    if (req.vx != NPC_REQ_UNSET) {
        npc.vx = req.vx;
        npc.speed = std::fabs(req.vx);
    }
    if (req.vy != NPC_REQ_UNSET) {
        npc.vy = req.vy;
    }
    if (req.x != NPC_REQ_UNSET) {
        npc.x = req.x;
    }
    if (req.y != NPC_REQ_UNSET) {
        npc.y = req.y;
    }
    if (req.heading != NPC_REQ_UNSET) {
        npc.heading = req.heading;
    }

    return true;
}

}  // namespace flowsim
