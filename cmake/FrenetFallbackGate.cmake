# FrenetFallbackGate.cmake — planning_node Frenet 链接门禁（fail-closed）。
#
# 背景（2026-12-21 park_to_park_city 0.5m/s 蠕行实锤）：fresh worktree
# 只构建了 launcher 等目标、未构建主项目 frenet_bridge/frenet_planner
# 静态库时，modules/adas_nodes configure 期 find_library 找不到两库，
# 旧逻辑只打一行 STATUS 就把 planning_node 建成无 HAVE_FRENET 的
# fallback 版。fallback 轨迹速度剖面首点 v=ego 当前速度，control
# 近窗最小 v 自锁当前速度，ego 全程 0.5m/s 蠕行——表面像控制/规划
# 代码回归，实为构建静默降级。L3-P0③ 已定口径：缺 Eigen 直接构建
# 失败、不许静默退化；Eigen 在场但 frenet 库缺失是同一类静默降级，
# 必须同口径 fail-closed。唯一放行口是显式
# -DFLOWENGINE_ALLOW_NO_EIGEN=ON（诊断构建，greppable 的显式选择）。
#
# kun_planning_frenet_gate(<bridge> <planner> <eigen_inc> <allow_no_eigen>
#                          <out_have_frenet>)
#   三者齐全        -> out=ON
#   缺失且 allow=ON -> out=OFF（显式诊断 fallback，WARNING 明示）
#   缺失且 allow=OFF-> FATAL_ERROR（指明缺什么、怎么补、逃生口）
function(kun_planning_frenet_gate bridge planner eigen_inc allow_no_eigen out_var)
    if(bridge AND planner AND eigen_inc)
        set(${out_var} ON PARENT_SCOPE)
        return()
    endif()
    if(allow_no_eigen)
        message(WARNING
            "planning_node: building in fallback mode "
            "(frenet_bridge=${bridge}, frenet_planner=${planner}, "
            "eigen=${eigen_inc}) — explicitly allowed by "
            "FLOWENGINE_ALLOW_NO_EIGEN=ON. Diagnostics only: the ego "
            "will not change lanes/overtake and may creep at low speed. "
            "NOT a supported runtime path.")
        set(${out_var} OFF PARENT_SCOPE)
        return()
    endif()
    message(FATAL_ERROR
        "planning_node Frenet planner NOT linked "
        "(frenet_bridge=${bridge}, frenet_planner=${planner}, "
        "eigen=${eigen_inc}) — refusing to build the silent fallback "
        "planner. Without HAVE_FRENET the trajectory speed profile "
        "self-locks to the ego speed and the car creeps at ~0.5 m/s "
        "(2026-12-21 park_to_park_city incident), masquerading as a "
        "control/planning regression.\n"
        "  Fix: build the main-project targets first, e.g. "
        "`cmake --build <build> --target frenet_bridge frenet_planner`, "
        "then reconfigure modules/adas_nodes. Eigen missing: install "
        "libeigen3-dev.\n"
        "  Escape hatch (diagnostics only): "
        "`-DFLOWENGINE_ALLOW_NO_EIGEN=ON`.")
endfunction()
