cmake_minimum_required(VERSION 3.16)
project(flowengine_nodes C CXX)
enable_testing()

# ── 节点插件独立 cmake 子项目 ───────────────────────────────────
#
# 设计原则: 节点插件不进入主项目的 FetchContent/configure 阶段，
# 避免污染主项目编译环境（c89-gcc vs gnu11 等冲突）。
# 只 link 已构建好的 libflowengine_core.a，不重新触发框架编译。
#
# 构建方式:
#   cmake -B build/nodes -S src/nodes \
#         -DFLOWENGINE_BUILD=<项目根目录>/build
#   cmake --build build/nodes
#
# 或直接用 build.sh: ./build/buildnodes.sh

# ── 路径推导 ─────────────────────────────────────────────────
# modules/adas_nodes/ 从项目根向上三级: modules/adas_nodes -> modules -> root
get_filename_component(FLOW_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

# 允许外部传入 build 目录（主项目 build）。不传时默认 ${FLOW_ROOT}/build ——
# 保留默认是为不破坏 build.sh/CI 老路径，但必须 WARNING 明示：主构建目录
# 不叫 build 时，这个默认值会静默指向旧构建，插件会链错版 libflowengine_core。
if(NOT DEFINED FLOWENGINE_BUILD)
    set(FLOWENGINE_BUILD "${FLOW_ROOT}/build")
    message(WARNING
        "FLOWENGINE_BUILD not set — defaulting to ${FLOWENGINE_BUILD}. "
        "If the main project was built in a differently named directory, "
        "pass -DFLOWENGINE_BUILD=<main build dir> explicitly, otherwise "
        "plugins link against whatever stale build happens to sit there.")
else()
    # 确保 FLOWENGINE_BUILD 是绝对路径，避免相对路径被 CMake 解析为子项目源目录下的相对路径
    get_filename_component(FLOWENGINE_BUILD "${FLOWENGINE_BUILD}" ABSOLUTE BASE_DIR "${FLOW_ROOT}")
endif()

message(STATUS "FlowEngine root:  ${FLOW_ROOT}")
message(STATUS "FlowEngine build: ${FLOWENGINE_BUILD}")

# 依赖契约（记录对账/pin 校验/strict/opt-out）：与主工程共用单源定义。
# KUN_BUILD_ROLE=plugins 让 Lanelet2Standalone 知道自己在插件侧，需要与
# 主构建记录对账（主侧只落盘）。
set(KUN_BUILD_ROLE "plugins")
include(${FLOW_ROOT}/cmake/KunDepContract.cmake)

# Phase 6: Jolt Physics standalone 3D rigid-body backend
include(${FLOW_ROOT}/cmake/JoltPhysics.cmake)
flow_add_jolt()

if(WIN32 AND NOT TARGET m)
    add_library(m INTERFACE)
endif()
if(WIN32)
    # MSVC-only: auto-generate .def from objects. No-op on MinGW/GCC.
    set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)
    # MinGW defaults to libfoo.dll; pipeline_windows.json expects foo_node.dll (MSVC-style).
    # Drop the import-lib style prefix so LoadLibrary paths match across toolchains.
    if(NOT MSVC)
        set(CMAKE_SHARED_LIBRARY_PREFIX "")
        set(CMAKE_IMPORT_LIBRARY_PREFIX "")
    endif()
endif()

# ── 头文件目录 ────────────────────────────────────────────────
# flowcoro 查找顺序与主工程 CMakeLists 严格对齐（同一顺序同一集合）：
#   0. -DKUN_FLOWCORO_SOURCE_DIR=<检出目录>（与主工程同名变量，取其 include/）
#   0b. -DFLOWCORO_INCLUDE_DIR=<检出目录>/include（插件专属显式覆盖）
#   1. ../flowcoro/include  2. ../flowcoro-main/include
#   3. ${FLOWENGINE_BUILD}/_deps/flowcoro-src/include（主构建 FetchContent 缓存）
#   4. third_party/flowcoro/include
# 选定后与主构建落盘的 ${FLOWENGINE_BUILD}/kun_flowcoro_source.txt 对账
# （source+rev+dirty）：记录缺失/来源不一致/内容已变 = ABI 偏斜风险，
# FATAL 不许静默；显式 opt-out 见 KUN_ALLOW_UNVERIFIED_DEPS。
# 找不到也必须 configure 期报错，绝不静默空 include 推迟到编译期。
set(KUN_FLOWCORO_SOURCE_DIR "" CACHE PATH
    "Explicit flowcoro source tree (same variable as the main project); empty = auto-detect")
set(FLOWCORO_INCLUDE_DIR "" CACHE PATH
    "Explicit flowcoro include dir (must contain flowcoro/rt_executor.h); empty = auto-detect")
set(_FLOWCORO_SELECTED_SRC "")
set(_FLOWCORO_ORIGIN "")
# 双显式变量同时给且指向不同树 = 配置自相矛盾，直接报冲突并指明清哪个；
# 指向同一棵树则明示冗余。旧行为是 KUN_FLOWCORO_SOURCE_DIR 静默优先，
# FLOWCORO_INCLUDE_DIR 被吞，用户以为自己指的那棵生效了。
if(KUN_FLOWCORO_SOURCE_DIR AND FLOWCORO_INCLUDE_DIR)
    get_filename_component(_kun_fc_a "${KUN_FLOWCORO_SOURCE_DIR}"
        ABSOLUTE BASE_DIR "${FLOW_ROOT}")
    get_filename_component(_kun_fc_b_inc "${FLOWCORO_INCLUDE_DIR}"
        ABSOLUTE BASE_DIR "${FLOW_ROOT}")
    get_filename_component(_kun_fc_b "${_kun_fc_b_inc}" DIRECTORY)
    get_filename_component(_kun_fc_a_real "${_kun_fc_a}" REALPATH)
    get_filename_component(_kun_fc_b_real "${_kun_fc_b}" REALPATH)
    if(NOT _kun_fc_a_real STREQUAL _kun_fc_b_real)
        message(FATAL_ERROR
            "Conflicting explicit flowcoro overrides: "
            "KUN_FLOWCORO_SOURCE_DIR='${_kun_fc_a_real}' vs "
            "FLOWCORO_INCLUDE_DIR='${_kun_fc_b_inc}' (source "
            "'${_kun_fc_b_real}'). They must name the same flowcoro tree; "
            "clear one with -DKUN_FLOWCORO_SOURCE_DIR= or "
            "-DFLOWCORO_INCLUDE_DIR= (empty), or delete CMakeCache.txt in "
            "the plugin build dir if a stale cache entry is the culprit.")
    endif()
    message(STATUS
        "flowcoro explicit overrides agree (KUN_FLOWCORO_SOURCE_DIR and "
        "FLOWCORO_INCLUDE_DIR both name ${_kun_fc_a_real}); one is redundant.")
endif()
if(KUN_FLOWCORO_SOURCE_DIR)
    get_filename_component(KUN_FLOWCORO_SOURCE_DIR "${KUN_FLOWCORO_SOURCE_DIR}"
        ABSOLUTE BASE_DIR "${FLOW_ROOT}")
    if(NOT EXISTS "${KUN_FLOWCORO_SOURCE_DIR}/include/flowcoro/rt_executor.h"
       OR NOT EXISTS "${KUN_FLOWCORO_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "KUN_FLOWCORO_SOURCE_DIR='${KUN_FLOWCORO_SOURCE_DIR}' does not contain "
            "include/flowcoro/rt_executor.h + CMakeLists.txt. Point it at a flowcoro "
            "checkout, or clear it to auto-detect: re-run with "
            "-DKUN_FLOWCORO_SOURCE_DIR= (empty) or delete CMakeCache.txt in the "
            "plugin build dir (a stale cache entry keeps failing every reconfigure).")
    endif()
    set(_FLOWCORO_SELECTED_SRC "${KUN_FLOWCORO_SOURCE_DIR}")
    set(_FLOWCORO_ORIGIN "explicit KUN_FLOWCORO_SOURCE_DIR")
elseif(FLOWCORO_INCLUDE_DIR)
    get_filename_component(FLOWCORO_INCLUDE_DIR "${FLOWCORO_INCLUDE_DIR}"
        ABSOLUTE BASE_DIR "${FLOW_ROOT}")
    get_filename_component(_FLOWCORO_SELECTED_SRC "${FLOWCORO_INCLUDE_DIR}" DIRECTORY)
    if(NOT EXISTS "${FLOWCORO_INCLUDE_DIR}/flowcoro/rt_executor.h"
       OR NOT EXISTS "${_FLOWCORO_SELECTED_SRC}/CMakeLists.txt")
        message(FATAL_ERROR
            "FLOWCORO_INCLUDE_DIR='${FLOWCORO_INCLUDE_DIR}' does not contain "
            "flowcoro/rt_executor.h with a CMakeLists.txt in its parent. Point it "
            "at a flowcoro checkout's include/ directory, or clear it to "
            "auto-detect: re-run with -DFLOWCORO_INCLUDE_DIR= (empty) or delete "
            "CMakeCache.txt in the plugin build dir.")
    endif()
    set(_FLOWCORO_ORIGIN "explicit FLOWCORO_INCLUDE_DIR")
else()
    # 候选链单源在 KunDepContract.cmake，与主工程共用同一函数。
    kun_dep_flowcoro_candidates(_FLOWCORO_SRC_CANDIDATES
        "${FLOW_ROOT}" "${FLOWENGINE_BUILD}")
    foreach(_cand IN LISTS _FLOWCORO_SRC_CANDIDATES)
        kun_dep_flowcoro_tree_ok("${_cand}" _cand_ok)
        if(_cand_ok)
            set(_FLOWCORO_SELECTED_SRC "${_cand}")
            set(_FLOWCORO_ORIGIN "auto-detect")
            break()
        endif()
    endforeach()
    if(NOT _FLOWCORO_SELECTED_SRC)
        string(REPLACE ";" "\n  " _FLOWCORO_TRIED "${_FLOWCORO_SRC_CANDIDATES}")
        message(FATAL_ERROR
            "flowcoro headers not found. Tried (each must contain "
            "include/flowcoro/rt_executor.h + CMakeLists.txt):\n  ${_FLOWCORO_TRIED}\n"
            "Build the main project first and pass -DFLOWENGINE_BUILD=<main build dir> "
            "(flowcoro is fetched into <main build dir>/_deps/flowcoro-src), clone "
            "flowcoro next to this repo, or set "
            "-DKUN_FLOWCORO_SOURCE_DIR=<flowcoro checkout>. If a stale cache "
            "points at a deleted tree, re-run with -DKUN_FLOWCORO_SOURCE_DIR= "
            "-DFLOWCORO_INCLUDE_DIR= (empty) or delete CMakeCache.txt.")
    endif()
endif()
get_filename_component(_FLOWCORO_SELECTED_REAL "${_FLOWCORO_SELECTED_SRC}" REALPATH)
set(FLOWCORO_INCLUDE_DIR "${_FLOWCORO_SELECTED_REAL}/include")

# 主/插件来源一致性校验（偏斜 = 硬错误）：主构建把 source+rev+dirty 落盘
# 到 kun_flowcoro_source.txt，插件在此对账 —— 记录缺失（老主构建/FLOWENGINE_BUILD
# 指错）FATAL 不许 WARNING 放行，同路径被 pull/改脏 rev/dirty 对不上也 FATAL。
# 唯一放行口是显式 -DKUN_ALLOW_UNVERIFIED_DEPS=ON（本地联调，WARNING
# 明示未校验）。pin 不符 WARNING 明示未用锁定版，strict 时 FATAL。
kun_dep_git_state("${_FLOWCORO_SELECTED_REAL}" _FLOWCORO_REV _FLOWCORO_DIRTY _FLOWCORO_CONTENT)
kun_dep_verify_against_record("flowcoro"
    "${FLOWENGINE_BUILD}/kun_flowcoro_source.txt"
    "${_FLOWCORO_SELECTED_REAL}" "${_FLOWCORO_REV}" "${_FLOWCORO_DIRTY}"
    "${_FLOWCORO_CONTENT}" "${KUN_FLOWCORO_PINNED_REV}")
kun_dep_check_pin("flowcoro" "${_FLOWCORO_SELECTED_REAL}" "${_FLOWCORO_REV}"
    "${_FLOWCORO_DIRTY}" "${KUN_FLOWCORO_PINNED_REV}" "${FLOWENGINE_BUILD}/_deps")
message(STATUS "flowcoro include: ${FLOWCORO_INCLUDE_DIR} [${_FLOWCORO_ORIGIN}] rev=${_FLOWCORO_REV} dirty=${_FLOWCORO_DIRTY} pinned=${KUN_FLOWCORO_PINNED_REV}")

# D2-03 Prefer A: Lanelet2 standalone (core/io/projection)。放在 flowcoro
# 对账之后：记录类错误先报 flowcoro（根因更常见），Lanelet2 再与主构建
# kun_lanelet2_source.txt 对账 enabled/source/rev。
include(${FLOW_ROOT}/cmake/Lanelet2Standalone.cmake)
kun_add_lanelet2()

include_directories(
    ${FLOW_ROOT}/include
    ${FLOW_ROOT}/src/algorithms            # ekf_fusion.h, dbscan_cluster.h
    ${FLOWCORO_INCLUDE_DIR}
    ${FLOWENGINE_BUILD}/gen                # 生成的 adas_msgs_gen.h
)

# Phase 3: Ensure adas_nodes rebuilds IDL headers whenever msg/*.msg or msg_codegen.py changes
find_package(Python3 COMPONENTS Interpreter REQUIRED)
file(GLOB ADAS_MSG_IDL_FILES "${FLOW_ROOT}/msg/*.msg")
set(ADAS_GEN_HEADER "${FLOWENGINE_BUILD}/gen/adas_msgs_gen.h")
add_custom_command(
    OUTPUT "${ADAS_GEN_HEADER}"
    COMMAND ${Python3_EXECUTABLE} "${FLOW_ROOT}/tools/msg_codegen.py"
            "${FLOW_ROOT}/msg/adas_msgs.msg"
            --split --output-dir "${FLOWENGINE_BUILD}"
    DEPENDS "${FLOW_ROOT}/tools/msg_codegen.py" ${ADAS_MSG_IDL_FILES}
    COMMENT "Regenerating FlowEngine IDL headers into ${FLOWENGINE_BUILD}/gen"
)
add_custom_target(adas_nodes_msg_codegen ALL DEPENDS "${ADAS_GEN_HEADER}")

# ── 链接主框架库 ──────────────────────────────────────────────
find_library(FLOWENGINE_CORE
    NAMES flowengine_core
    HINTS
        ${FLOWENGINE_BUILD}/lib
        ${FLOWENGINE_BUILD}/lib/Release
        ${FLOWENGINE_BUILD}/lib/Debug
    REQUIRED
)
message(STATUS "libflowengine_core: ${FLOWENGINE_CORE}")

if(WIN32)
    find_library(FLOWENGINE_PARAM_RUNTIME
        NAMES flowengine_param_runtime
        HINTS
            ${FLOWENGINE_BUILD}/lib
            ${FLOWENGINE_BUILD}/lib/Release
            ${FLOWENGINE_BUILD}/lib/Debug
        REQUIRED
    )
    message(STATUS "flowengine_param_runtime: ${FLOWENGINE_PARAM_RUNTIME}")
endif()

# scheduler_cpp: 提供 net_transport_start / net_transport_bridge_topic /
# net_transport_unbridge_topic 等 C++ transport 符号。所有节点 .so 在 init
# 阶段调用 transport API，dlopen RTLD_NOW 模式会立即解析这些符号，未链接 →
# "undefined symbol: net_transport_*" → Loaded 0/N plugins。主项目编译产物
# 落在 ${FLOWENGINE_BUILD}/lib/libscheduler_cpp.a（静态库，需 OBJECT 模式整体
# 链接进 .so）。find_library 缺失时降级为空字符串占位，节点链接会失败但
# cmake 仍可配置（错误在 link 阶段更明显）。
find_library(SCHEDULER_CPP
    NAMES scheduler_cpp
    HINTS
        ${FLOWENGINE_BUILD}/lib
        ${FLOWENGINE_BUILD}/lib/Release
        ${FLOWENGINE_BUILD}/lib/Debug
)
if(SCHEDULER_CPP)
    message(STATUS "libscheduler_cpp: ${SCHEDULER_CPP}")
else()
    message(WARNING "libscheduler_cpp NOT found — node plugins will fail at dlopen "
                    "(undefined symbol: net_transport_*)")
endif()

# Threads — 节点直接指定 -lpthread，不走 FindThreads（避免 c89-gcc 检测失败）
# stdc++ + atomic: launcher 是纯 C 程序，主进程符号表不含 C++ ABI（__cxxabiv1::*）
# 与 __atomic_store；C++ 节点 .so 与用 atomic 的节点在 dlopen RTLD_NOW 时会失败。
# 让每个节点 .so 自带这两个库依赖（--as-needed 会自动过滤未实际引用的库，
# 故 C 节点 .so 不会引入额外运行时依赖）。
# macOS: clang 用 libc++ 而非 libstdc++，原子操作为编译器内建、无独立 libatomic，
# 故这两个库名不存在，替换为 c++（libc++）。
if(WIN32)
    if(MSVC)
        set(NODE_LINK_LIBS ${FLOWENGINE_CORE} ${FLOWENGINE_PARAM_RUNTIME} ${SCHEDULER_CPP} ws2_32)
        set(NODE_CXX_RT "")
    else()
        # MinGW (POSIX threads): every plugin links libscheduler_cpp.a (C++),
        # including pure-C nodes linked with gcc — must pull libstdc++ always.
        # (Linux puts stdc++/atomic in NODE_LINK_LIBS for the same reason.)
        set(NODE_LINK_LIBS ${FLOWENGINE_CORE} ${FLOWENGINE_PARAM_RUNTIME} ${SCHEDULER_CPP} ws2_32 pthread stdc++ atomic)
        set(NODE_CXX_RT stdc++ atomic)
    endif()
    # flowengine_core was compiled with ZLIB; all node DLLs that pull in core must link it
    find_package(ZLIB QUIET)
    if(ZLIB_FOUND)
        list(APPEND NODE_LINK_LIBS ZLIB::ZLIB)
    endif()
elseif(APPLE)
    set(NODE_LINK_LIBS ${FLOWENGINE_CORE} ${SCHEDULER_CPP} m pthread c++)
    # 各节点 target_link_libraries 里额外重申的 C++/atomic 运行时:macOS 用 libc++,
    # 无独立 libatomic(原子为编译器内建),故为 c++;Linux 保持 stdc++ atomic 不变。
    set(NODE_CXX_RT c++)
else()
    set(NODE_LINK_LIBS ${FLOWENGINE_CORE} ${SCHEDULER_CPP} m pthread stdc++ atomic)
    set(NODE_CXX_RT stdc++ atomic)
endif()

# ── cJSON ─────────────────────────────────────────────────────
# libflowengine_core.a 是静态库，包含 scenario_loader.o，其中引用了 cJSON 符号。
# 节点插件编译为 .so，dlopen 加载时这些符号必须可解析，故也需链接 cJSON。
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(CJSON QUIET libcjson)
endif()
if(NOT CJSON_FOUND)
    # 主项目通过 FetchContent 构建的 cJSON 静态库。FetchContent 目标的产物
    # libcjson.a 落在 ${FLOWENGINE_BUILD}/lib（主项目 ARCHIVE_OUTPUT_DIRECTORY），
    # 而非 _deps/cjson-build（后者只含 .pc/cmake 配置文件）。故 HINTS 必须同时
    # 包含 build/lib，否则无系统 libcjson-dev 时 find_library 失败 → CJSON_FOUND=FALSE
    # → include_directories 被跳过 → <cjson/cJSON.h> 找不到。
    find_library(CJSON_LIB
        NAMES cjson libcjson
        HINTS
            ${FLOWENGINE_BUILD}/lib
            ${FLOWENGINE_BUILD}/lib/Release
            ${FLOWENGINE_BUILD}/lib/Debug
            ${FLOWENGINE_BUILD}/_deps/cjson-build
            ${FLOWENGINE_BUILD}/_deps/cjson-build/Debug
            ${FLOWENGINE_BUILD}/_deps/cjson-build/Release
    )
    if(CJSON_LIB)
        set(CJSON_LIBRARIES ${CJSON_LIB})
        set(CJSON_FOUND TRUE)
    endif()
endif()
# 节点插件现在直接使用 cJSON API（JSON 序列化/反序列化迁移），需要头文件路径。
if(CJSON_FOUND)
    list(APPEND NODE_LINK_LIBS ${CJSON_LIBRARIES})
    message(STATUS "cJSON found for node plugins: ${CJSON_LIBRARIES}")
    # 头文件路径（兼容系统安装的 pkg-config 和 FetchContent 构建两种来源）
    if(CJSON_INCLUDE_DIRS)
        include_directories(${CJSON_INCLUDE_DIRS})
    elseif(EXISTS "${FLOWENGINE_BUILD}/_cjson_include/cjson/cJSON.h")
        include_directories("${FLOWENGINE_BUILD}/_cjson_include")
    endif()
else()
    # R9 fail-closed：cJSON 缺失此前只 WARNING，插件编得过、dlopen
    # 才爆 undefined symbol。主构建必有 cJSON（系统或 FetchContent），
    # 插件找不到即 FLOWENGINE_BUILD 指错或主构建未 configure。
    if(KUN_DEP_ALLOW_UNVERIFIED)
        message(WARNING "cJSON not found — node plugins may fail at dlopen due to undefined cJSON symbols (UNVERIFIED opt-out)")
    else()
        message(FATAL_ERROR
            "cJSON not found for node plugins: neither system libcjson "
            "nor ${FLOWENGINE_BUILD}/lib/libcjson.a. Re-run the main "
            "project configure or pass -DFLOWENGINE_BUILD=<main build "
            "dir>; local plugin-only iteration may pass "
            "-DKUN_ALLOW_UNVERIFIED_DEPS=ON.")
    endif()
endif()
if(CJSON_FOUND)
    # 版本 + 来源对账（R9）：与主构建 kun_cjson_source.txt 比
    # source+version，偏斜 FATAL。include 目录口径与主侧一致：
    # 系统 pkg-config 首个 include，或 FetchContent wrapper 目录。
    if(CJSON_INCLUDE_DIRS)
        list(GET CJSON_INCLUDE_DIRS 0 _CJSON_INC0)
    else()
        set(_CJSON_INC0 "${FLOWENGINE_BUILD}/_cjson_include")
    endif()
    kun_dep_parse_cjson_version("${_CJSON_INC0}/cjson/cJSON.h" _CJSON_VERSION)
    if(_CJSON_VERSION STREQUAL "unknown" AND CJSON_VERSION)
        set(_CJSON_VERSION "${CJSON_VERSION}")
    endif()
    kun_dep_check_version("cJSON" "${_CJSON_VERSION}"
        "${KUN_CJSON_PINNED_VERSION}" "plugin selection")
    get_filename_component(_CJSON_REAL "${_CJSON_INC0}" REALPATH)
    kun_dep_verify_version_record("cJSON"
        "${FLOWENGINE_BUILD}/kun_cjson_source.txt"
        "${_CJSON_REAL}" "${_CJSON_VERSION}")
endif()

# ── 编译选项 ──────────────────────────────────────────────────
set(CMAKE_C_STANDARD 11)
if(MSVC)
    add_compile_options(/W4 /utf-8 /Zc:__cplusplus /experimental:c11atomics /wd4200 /wd4201 /wd4996 /UERROR)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -Wno-stringop-truncation -fPIC -D_GNU_SOURCE")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT MSVC)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -Wno-stringop-truncation -fPIC -D_GNU_SOURCE")
endif()
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# flowcoro/logger.h（经 rt_executor.h → coroutine_task.h 引入）在默认参数中用
# PROJECT_SOURCE_DIR "/flowcoro.log" 做字符串拼接，需要该宏是字符串字面量。
# 主项目通过 flowcoro_headers INTERFACE 目标提供此定义；节点子项目不链接该
# 目标，故在此显式补充（值用 FlowEngine 根目录，日志文件落在根目录下）。
add_compile_definitions(PROJECT_SOURCE_DIR="${FLOW_ROOT}")

# macOS 跨平台兼容层：全局 force-include，统一 pthread_setname_np 签名、robust
# mutex 降级等平台差异（详见 include/platform_compat.h）。仅 APPLE 生效，
# Linux 完全透明。第三方（cJSON/Eigen/flowcoro）不调用这些符号，无副作用。
if(WIN32)
    if(MSVC)
        add_compile_options(/FI${FLOW_ROOT}/include/platform_compat.h)
    else()
        add_compile_options(-include ${FLOW_ROOT}/include/platform_compat.h)
        # PE DLLs export nothing by default (unlike ELF .so). flow_launcher uses
        # GetProcAddress("node_get_plugin"). CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS is
        # MSVC-only — MinGW needs an explicit linker export switch.
        add_link_options(-Wl,--export-all-symbols)
    endif()
    include_directories(BEFORE ${FLOW_ROOT}/include/compat_win)
elseif(APPLE)
    add_compile_options(-include ${FLOW_ROOT}/include/platform_compat.h)
    # 节点 .so 是被 flow_launcher / flow_node_host 用 dlopen 加载的插件,宿主进程
    # 已链接 flowengine_core。两处差异需要对齐 Linux 的"扁平命名空间"语义:
    #
    #  (1) 未定义符号(如 monitor_server 的 zlib deflate)—— Linux dlopen 在加载时
    #      从宿主解析;macOS 两级命名空间默认链接期就报 undefined。
    #  (2) 单例全局状态 —— 每个节点 .so 都静态链入了 libflowengine_core.a,于是各自
    #      带了一份 flow_registry 的 g_tasks[]、param_registry 等全局。Linux 扁平命名
    #      空间下所有引用都绑定到宿主可执行文件里的那一份(符号插入/interposition),
    #      故注册表跨"宿主 + 各插件"共享同一实例;macOS 两级命名空间则各用各的副本,
    #      导致 flow_launcher 往宿主副本注册任务、monitor_node 却读自己那份空的 ——
    #      仪表盘/pipeline_check 里 registry.tasks 恒为空。
    #
    # -flat_namespace 让插件的符号解析改用扁平命名空间:同名符号跨所有已加载映像
    # 解析,先加载者(宿主可执行文件)胜出,与 Linux 完全一致;-undefined
    # dynamic_lookup 处理 (1) 的未定义符号推迟到 dlopen 解析。二者仅 APPLE 生效。
    add_link_options(-Wl,-flat_namespace -Wl,-undefined,dynamic_lookup)
endif()

# 输出目录: 与主项目的 build/lib 保持一致，方便 flow_launcher 查找
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${FLOWENGINE_BUILD}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${FLOWENGINE_BUILD}/lib)

# ── 节点插件 ──────────────────────────────────────────────────

# fusion_node: EKF 5D 传感器融合 (FlowCoro 协程版)
# 采用 FlowCoroTask（线程池 resume）：EKF + 序列化 + publish 单次 ~50-100μs，
# 同步 resume 会阻塞消息总线分发线程导致 drops，故改用线程池 resume。
# flowcoro 核心库为 header-only（INTERFACE），子项目已 include 其头文件目录，
# 故只需 FLOWCORO_INTEGRATION 定义 + -fcoroutines，无需额外链接 flowcoro 库。
add_library(fusion_node SHARED fusion_node.cpp)
target_compile_definitions(fusion_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(fusion_node PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fcoroutines>)
target_link_libraries(fusion_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})

# perception_node: DBSCAN 感知 + 传感器仿真 (FlowCoro 协程版)
# 采用 FlowCoroTask（线程池 resume）：DBSCAN 点云聚类为重计算，同步 resume 会阻塞
# 消息总线分发线程导致 drops，故改用线程池 resume。
# perception_points.c：点云消费纯逻辑，与 tests/test_adas_nodes_logic.c 共用同一份
# 实现（反漂移，见 tests 文件头）。
add_library(perception_node SHARED perception_node.cpp perception_points.c flowsim/building.cpp)
target_compile_definitions(perception_node PRIVATE FLOWCORO_INTEGRATION)
# -fcoroutines 只对 C++ 源有效（perception_points.c 是纯 C，加了会打
# "valid for C++/LTO but not for C" 警告）
target_compile_options(perception_node PRIVATE $<$<COMPILE_LANGUAGE:CXX>:$<$<CXX_COMPILER_ID:GNU>:-fcoroutines>>)
target_link_libraries(perception_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})

# behavior_planner_node: 行为规划节点 (FlowCoro 协程版)
# 消费感知语义输出，运行巡航/跟车/变道状态机，发布 planning/behavior。
add_library(behavior_planner_node SHARED behavior_planner_node.cpp)
target_compile_definitions(behavior_planner_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(behavior_planner_node PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fcoroutines>)
target_link_libraries(behavior_planner_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})

# navigation_node: 导航路线节点（场景 route[] -> navigation/path）。
# planning_node 只消费 navigation/path，不再自行读取 scenario route。
add_library(navigation_node SHARED navigation_node.c)
target_link_libraries(navigation_node ${NODE_LINK_LIBS})

# sensor_model_node: 噪声/FOV/遮挡传感器模型
# sensor_model_weather.c：可见度/天气 → 衰减纯逻辑，与 tests/test_adas_nodes_logic.c 共用
# lidar_scan.c：mode=1 的 3D 观测模型（3D 射线/容量守卫/可达距离），同样与单测共用
add_library(sensor_model SHARED sensor_model_node.c sensor_model_weather.c lidar_scan.c)
target_link_libraries(sensor_model ${NODE_LINK_LIBS})

# ── 新增节点插件 ──────────────────────────────────────────────

# flowsim_node: FlowSim v2 仿真世界 (C++20 flowcoro + esmini RoadManager)
# 替换 sim_world_node。集成 Phase 1 组件（road_network/entity/physics/npc_ai/
# collision/scene_events）为 20Hz flowcoro 协程主循环节点。
# 采用 FlowCoroTask（线程池 resume）：物理+NPC AI+碰撞+事件+JSON 序列化单次
# ~50-200μs，同步 resume 会阻塞消息总线分发线程，故改用线程池 resume。
# 链接 esminiRMLib（C API，ABI 稳定）做道路网络 Frenet↔World 转换。
# 优先用预构建库（lib/），其次用子模块构建产物（third_party/esmini/build/）。
# 预构建库按平台存放：Linux = lib/libesminiRMLib.so（ELF），macOS = lib/libesminiRMLib.dylib（Mach-O）。
# find_library 按平台自动匹配后缀（Linux → .so，macOS → .dylib），两个文件可并存。
set(ESMINI_ROOT "${FLOW_ROOT}/third_party/esmini")
# 头文件搜索路径：子模块 → 本地预构建 include（CI 无子模块时走第二条）
set(ESMINI_RMLIB_INCLUDE
    "${ESMINI_ROOT}/EnvironmentSimulator/Libraries/esminiRMLib"
    "${FLOW_ROOT}/include"
)
if(WIN32)
    # Native MinGW build produced by scripts/demo.ps1.  Link the import library;
    # the matching DLL is copied beside the node plugins for runtime loading.
    find_library(ESMINI_RMLIB
        NAMES esminiRMLib libesminiRMLib
        HINTS "${FLOWENGINE_BUILD}/esmini/EnvironmentSimulator/Libraries/esminiRMLib"
              "${ESMINI_ROOT}/build/EnvironmentSimulator/Libraries/esminiRMLib"
              "${FLOW_ROOT}/lib"
    )
elseif(APPLE)
    # macOS：预构建为 Mach-O .dylib，显式优先 .dylib，避免误命中 Linux 的 .so
    find_library(ESMINI_RMLIB
        NAMES esminiRMLib.dylib esminiRMLib
        HINTS "${FLOW_ROOT}/lib"                                    # 预构建（CI 优先）
              "${ESMINI_ROOT}/build/EnvironmentSimulator/Libraries/esminiRMLib"  # 子模块构建
    )
else()
    find_library(ESMINI_RMLIB
        NAMES esminiRMLib
        HINTS "${FLOW_ROOT}/lib"                                    # 预构建（CI 优先）
              "${ESMINI_ROOT}/build/EnvironmentSimulator/Libraries/esminiRMLib"  # 子模块构建
    )
endif()
# ── 预构建库平台格式门禁 ─────────────────────────────────────────
# 0ca4c09 曾把 macOS 构建的 Mach-O 直接覆盖 lib/libesminiRMLib.so（Linux ELF），
# 导致 Linux 链接全部失败且报错晦涩（"file format not recognized"）。
# 这里 configure 期用 `file` 校验格式：Linux 必须 ELF、macOS 必须 Mach-O，
# 交叉提交二进制立即 FATAL_ERROR 并附恢复指引（对齐 Apollo：构建产物按平台
# 强绑定校验，绝不交叉使用）。
if(ESMINI_RMLIB)
    find_program(_ESMINI_FILE_TOOL file)
    if(_ESMINI_FILE_TOOL)
        execute_process(COMMAND ${_ESMINI_FILE_TOOL} "${ESMINI_RMLIB}"
            OUTPUT_VARIABLE _esmini_file_out ERROR_QUIET)
        if(WIN32)
            if(NOT _esmini_file_out MATCHES "archive|DLL|PE32")
                message(FATAL_ERROR
                    "esminiRMLib at ${ESMINI_RMLIB} is not a Windows import library.")
            endif()
        elseif(APPLE)
            if(NOT _esmini_file_out MATCHES "Mach-O")
                message(FATAL_ERROR
                    "esminiRMLib at ${ESMINI_RMLIB} is NOT Mach-O (macOS 需要 Mach-O).\n"
                    "  若被 Linux ELF 误覆盖，请在 macOS 上重新构建 libesminiRMLib.dylib。")
            endif()
        else()
            if(NOT _esmini_file_out MATCHES "ELF")
                message(FATAL_ERROR
                    "esminiRMLib at ${ESMINI_RMLIB} is NOT ELF (Linux 需要 ELF).\n"
                    "  若被 macOS 构建误覆盖：git checkout bd69f4a -- lib/libesminiRMLib.so\n"
                    "  恢复真实 Linux 库后重新 configure。")
            endif()
        endif()
        message(STATUS "flowsim_node: esminiRMLib format OK (${_esmini_file_out})")
    endif()
endif()
add_library(flowsim_node SHARED
    flowsim_node.cpp
    flowsim/building.cpp
    flowsim/world_engine.cpp
    flowsim/road_network.cpp
    flowsim/road_position.cpp
    flowsim/physics.cpp
    flowsim/npc_ai.cpp
    flowsim/collision.cpp
    flowsim/scene_events.cpp
    flowsim/scene_pub.cpp
    flowsim/sim_digest.cpp
    flowsim/actor/VehicleActor.cpp
    flowsim/route.cpp
    # D2-04 M3 lane_match 10 字段契约 helper（纯算法，flowsim_node.cpp 调用）
    flowsim/lane_match_helpers.cpp
    flowsim/traffic_spawner.cpp
)
if(NOT ESMINI_RMLIB)
    target_sources(flowsim_node PRIVATE flowsim/esmini_stub.cpp)
endif()
target_compile_definitions(flowsim_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(flowsim_node PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fcoroutines>)
target_include_directories(flowsim_node PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ESMINI_RMLIB_INCLUDE}
)
if(ESMINI_RMLIB)
    target_link_libraries(flowsim_node ${NODE_LINK_LIBS} ${NODE_CXX_RT} ${ESMINI_RMLIB})
    message(STATUS "flowsim_node: esminiRMLib found at ${ESMINI_RMLIB}")
else()
    target_link_libraries(flowsim_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})
    message(WARNING "flowsim_node: esminiRMLib NOT found — using limited RoadManager stub")
endif()

# D2-03 Prefer A: Lanelet2 real IDs (core/io/projection)
if(TARGET kun_lanelet2)
    target_link_libraries(flowsim_node kun_lanelet2)
    target_compile_definitions(flowsim_node PRIVATE KUN_HAS_LANELET2=1)
    message(STATUS "flowsim_node: linked kun_lanelet2 (D2-03 Prefer A)")
else()
    message(STATUS "flowsim_node: kun_lanelet2 missing — real-ID path compile-disabled")
endif()

# Phase 6: Jolt Physics 3D rigid-body vehicle & terrain engine
if(TARGET Jolt)
    target_sources(flowsim_node PRIVATE flowsim/physics_world.cpp)
    target_link_libraries(flowsim_node Jolt)
    target_compile_definitions(flowsim_node PRIVATE FLOW_HAS_JOLT=1)
    message(STATUS "flowsim_node: linked Jolt Physics 3D (physics_model=jolt3d)")
else()
    message(STATUS "flowsim_node: Jolt target missing — jolt3d physics disabled")
endif()


# ── 离线 esmini 链路自检（挂 ctest）───────────────────────────
# test_road_network 是场景无关的 invariant 测试：json_to_xodr.py 把场景 JSON 转成
# xodr，再用真实预构建 esminiRMLib 验证 load/路数/车道宽/frenet↔world 往返。
# 不启动 demo、秒级完成（对齐 pipeline_check.py 的离线哲学）。
# 曾因硬编码已删除场景的断言而无法运行，2026-07 改为通用不变式。
if(ESMINI_RMLIB)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    add_executable(test_road_network
        flowsim/test_road_network.cpp
        flowsim/road_network.cpp
        flowsim/road_position.cpp
    )
    target_include_directories(test_road_network PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${ESMINI_RMLIB_INCLUDE}
    )
    target_link_libraries(test_road_network ${ESMINI_RMLIB})
    if(Python3_Interpreter_FOUND)
        add_test(NAME gen_esmini_xodr
            COMMAND ${Python3_EXECUTABLE} ${FLOW_ROOT}/tools/json_to_xodr.py
                    ${FLOW_ROOT}/scenarios/straight_road.json
                    -o ${CMAKE_CURRENT_BINARY_DIR}/straight_road.xodr
        )
        set_tests_properties(gen_esmini_xodr PROPERTIES FIXTURES_SETUP XODR)
        add_test(NAME flowsim_road_network
            COMMAND test_road_network ${CMAKE_CURRENT_BINARY_DIR}/straight_road.xodr
        )
        set_tests_properties(flowsim_road_network PROPERTIES FIXTURES_REQUIRED XODR)
        # 十字路口夹具：4 条 road 在原点交汇 → detect_junctions 应检出 1 个 n=4 路口
        add_test(NAME gen_esmini_cross_xodr
            COMMAND ${Python3_EXECUTABLE} ${FLOW_ROOT}/tools/json_to_xodr.py
                    ${FLOW_ROOT}/scenarios/cross_intersection.json
                    -o ${CMAKE_CURRENT_BINARY_DIR}/cross_intersection.xodr
        )
        set_tests_properties(gen_esmini_cross_xodr PROPERTIES FIXTURES_SETUP XODR_CROSS)
        add_test(NAME flowsim_road_network_cross
            COMMAND test_road_network ${CMAKE_CURRENT_BINARY_DIR}/cross_intersection.xodr
        )
        set_tests_properties(flowsim_road_network_cross PROPERTIES FIXTURES_REQUIRED XODR_CROSS)
    endif()
endif()

# planning_node: Frenet 轨迹规划 (FlowCoro 协程版)
# 采用 FlowCoroTask（线程池 resume）：Frenet 轨迹规划为重计算，同步 resume 会阻塞
# 消息总线分发线程导致 drops，故改用线程池 resume。
# ── Eigen3 detection (Frenet planner needs the headers) ──
# Accept any of: system find_package, top-level downloaded tree, vendored
# third_party/eigen, or the system libeigen3-dev install path directly.
# Previously we only looked at ${FLOWENGINE_BUILD}/_deps/eigen-src, which is
# EMPTY when the top-level build used the system Eigen (find_package succeeded
# without downloading) — so a machine WITH libeigen3-dev installed still fell
# back to "no Eigen". Now we probe all four sources.
set(_EIGEN_INC "")
set(KUN_EIGEN_SOURCE_DIR "" CACHE PATH
    "Explicit Eigen source tree (must contain Eigen/Core); empty = auto-detect")
if(KUN_EIGEN_SOURCE_DIR)
    get_filename_component(KUN_EIGEN_SOURCE_DIR "${KUN_EIGEN_SOURCE_DIR}"
        ABSOLUTE BASE_DIR "${FLOW_ROOT}")
    if(NOT EXISTS "${KUN_EIGEN_SOURCE_DIR}/Eigen/Core")
        message(FATAL_ERROR
            "KUN_EIGEN_SOURCE_DIR='${KUN_EIGEN_SOURCE_DIR}' does not "
            "contain Eigen/Core. Clear it to auto-detect: "
            "-DKUN_EIGEN_SOURCE_DIR= (empty) or delete CMakeCache.txt.")
    endif()
    set(_EIGEN_INC "${KUN_EIGEN_SOURCE_DIR}")
    message(STATUS "Eigen found (explicit KUN_EIGEN_SOURCE_DIR): ${_EIGEN_INC}")
endif()
if(NOT _EIGEN_INC)
find_package(Eigen3 3.3 QUIET NO_MODULE)
if(Eigen3_FOUND AND Eigen3_INCLUDE_DIRS)
    list(GET Eigen3_INCLUDE_DIRS 0 _EIGEN_INC)
    message(STATUS "Eigen found (system, find_package): ${_EIGEN_INC}")
elseif(EXISTS "${FLOWENGINE_BUILD}/_deps/eigen-src/Eigen/Core")
    set(_EIGEN_INC "${FLOWENGINE_BUILD}/_deps/eigen-src")
    message(STATUS "Eigen found (downloaded): ${_EIGEN_INC}")
elseif(EXISTS "${FLOW_ROOT}/third_party/eigen/Eigen/Core")
    set(_EIGEN_INC "${FLOW_ROOT}/third_party/eigen")
    message(STATUS "Eigen found (vendored): ${_EIGEN_INC}")
elseif(EXISTS "/usr/include/eigen3/Eigen/Core")
    set(_EIGEN_INC "/usr/include/eigen3")
    message(STATUS "Eigen found (system /usr/include/eigen3): ${_EIGEN_INC}")
elseif(EXISTS "/usr/local/include/eigen3/Eigen/Core")
    set(_EIGEN_INC "/usr/local/include/eigen3")
    message(STATUS "Eigen found (system /usr/local/include/eigen3): ${_EIGEN_INC}")
endif()
endif()
if(_EIGEN_INC)
    kun_dep_parse_eigen_version("${_EIGEN_INC}" _EIGEN_VERSION)
    kun_dep_check_version("Eigen" "${_EIGEN_VERSION}"
        "${KUN_EIGEN_PINNED_VERSION}" "plugin selection")
    get_filename_component(_EIGEN_REAL "${_EIGEN_INC}" REALPATH)
    kun_dep_verify_version_record("Eigen"
        "${FLOWENGINE_BUILD}/kun_eigen_source.txt"
        "${_EIGEN_REAL}" "${_EIGEN_VERSION}")
elseif(FLOWENGINE_ALLOW_NO_EIGEN)
    kun_dep_verify_version_record("Eigen"
        "${FLOWENGINE_BUILD}/kun_eigen_source.txt" "" "none")
    message(WARNING
        "Eigen NOT found but FLOWENGINE_ALLOW_NO_EIGEN=ON — planning_node builds "
        "in fallback mode (lane-keep-only; ego will never change lanes). "
        "Diagnostics-only, not a supported runtime path.")
else()
    # L3-P0③：缺 Eigen 直接构建失败，不再静默退化（见顶层 CMakeLists.txt 同名分支）。
    message(FATAL_ERROR
        "Eigen3 not found — refusing to build planning_node's Frenet planner. "
        "Without Eigen the planner silently degrades to lane-keep-only and the ego "
        "NEVER changes lanes or overtakes, yet the build stays green.\n"
        "  Fix: install libeigen3-dev (`sudo apt-get install -y libeigen3-dev`) or "
        "vendor headers at third_party/eigen/, then reconfigure.\n"
        "  Escape hatch: `cmake -DFLOWENGINE_ALLOW_NO_EIGEN=ON ...`")
endif()

find_library(FRENET_BRIDGE
    NAMES frenet_bridge
    HINTS ${FLOWENGINE_BUILD}/lib ${FLOWENGINE_BUILD}/lib/Release ${FLOWENGINE_BUILD}/lib/Debug
)
find_library(FRENET_PLANNER
    NAMES frenet_planner
    HINTS ${FLOWENGINE_BUILD}/lib ${FLOWENGINE_BUILD}/lib/Release ${FLOWENGINE_BUILD}/lib/Debug
)
# open_space_planner: Apollo 对标 Hybrid A* 与 Reeds-Shepp 自由空间规划器 (Milestone 2)
add_library(open_space_planner STATIC
    planning_framework/open_space/box2d.cpp
    planning_framework/open_space/reeds_shepp_path.cpp
    planning_framework/open_space/grid_search.cpp
    planning_framework/open_space/hybrid_a_star.cpp
)
set_target_properties(open_space_planner PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(open_space_planner PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/planning_framework/open_space
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${FLOW_ROOT}/include
)
target_link_libraries(open_space_planner PUBLIC m)

# planning_framework: Apollo 对标 Scenario-Stage-Task 决策规划框架 (Milestone 1 & 3)
add_library(planning_framework STATIC
    planning_framework/scenario_manager.cpp
    planning_framework/lane_follow_scenario.cpp
    planning_framework/emergency_stop_scenario.cpp
    planning_framework/valet_parking_scenario.cpp
    planning_framework/park_out_scenario.cpp
)
set_target_properties(planning_framework PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(planning_framework PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/planning_framework
    ${CMAKE_CURRENT_SOURCE_DIR}/planning_framework/open_space
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${FLOWENGINE_BUILD}/gen
    ${FLOW_ROOT}/include
)
target_link_libraries(planning_framework PUBLIC open_space_planner m)

# traj_safety.c：W3 诊断用的轨迹扫掠碰撞检查，与 tests/test_adas_nodes_logic.c 共用
add_library(planning_node SHARED planning_node.cpp planning_uturn.cpp st_graph.c traj_safety.c)
target_compile_definitions(planning_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(planning_node PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fcoroutines>)
# Fail-closed：Eigen 在场但 frenet 库未构建时旧逻辑只打 STATUS 就建成
# 无 HAVE_FRENET 的 fallback planning，ego 全程 0.5m/s 蠕行（2026-12-21
# park_to_park_city 实锤）。与 L3-P0③ 缺 Eigen 同口径：configure 期
# FATAL，唯一放行口显式 FLOWENGINE_ALLOW_NO_EIGEN=ON。决策函数与
# 回归门禁见 cmake/FrenetFallbackGate.cmake /
# ci/gates/frenet_fallback_failclosed_check.py。
include(${FLOW_ROOT}/cmake/FrenetFallbackGate.cmake)
kun_planning_frenet_gate("${FRENET_BRIDGE}" "${FRENET_PLANNER}"
    "${_EIGEN_INC}" "${FLOWENGINE_ALLOW_NO_EIGEN}" _PLANNING_HAVE_FRENET)
if(_PLANNING_HAVE_FRENET)
    target_link_libraries(planning_node ${NODE_LINK_LIBS}
        ${FRENET_BRIDGE} ${FRENET_PLANNER} ${NODE_CXX_RT}
        planning_framework open_space_planner)
    target_include_directories(planning_node PRIVATE
        ${FLOW_ROOT}/third_party/frenet_planner/src
        ${FLOW_ROOT}/third_party/frenet_planner/src/FrenetOptimalTrajectory
        ${_EIGEN_INC}
        ${CMAKE_CURRENT_SOURCE_DIR}/planning_framework
        ${CMAKE_CURRENT_SOURCE_DIR}/planning_framework/open_space
    )
    target_compile_definitions(planning_node PRIVATE HAVE_FRENET)
    message(STATUS "planning_node: frenet_bridge=${FRENET_BRIDGE}; eigen=${_EIGEN_INC}")
else()
    target_link_libraries(planning_node ${NODE_LINK_LIBS} ${NODE_CXX_RT}
        planning_framework open_space_planner)
    target_include_directories(planning_node PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/planning_framework
        ${CMAKE_CURRENT_SOURCE_DIR}/planning_framework/open_space
    )
    message(WARNING "planning_node: fallback mode explicitly allowed "
        "by FLOWENGINE_ALLOW_NO_EIGEN=ON (diagnostics only, NOT a "
        "supported runtime path)")
endif()

add_executable(test_control_lat_gain test_control_lat_gain.cpp)
target_include_directories(test_control_lat_gain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME control_lat_gain COMMAND test_control_lat_gain)

add_executable(test_planning_coordinates test_planning_coordinates.cpp)
target_include_directories(test_planning_coordinates PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME planning_coordinates COMMAND test_planning_coordinates)

add_executable(test_behavior_gap_eval test_behavior_gap_eval.cpp)
target_include_directories(test_behavior_gap_eval PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME behavior_gap_eval COMMAND test_behavior_gap_eval)

add_executable(test_behavior_route_goal test_behavior_route_goal.cpp)
target_include_directories(test_behavior_route_goal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME behavior_route_goal COMMAND test_behavior_route_goal)

add_executable(test_planning_speed_smooth test_planning_speed_smooth.cpp)
target_include_directories(test_planning_speed_smooth PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME planning_speed_smooth COMMAND test_planning_speed_smooth)

add_executable(test_planning_diffusion test_planning_diffusion.cpp)
target_include_directories(test_planning_diffusion PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_planning_diffusion PRIVATE m)
add_test(NAME planning_diffusion COMMAND test_planning_diffusion)

add_executable(test_npc_yield test_npc_yield.cpp flowsim/road_position.cpp flowsim/esmini_stub.cpp)
target_include_directories(test_npc_yield PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_npc_yield PRIVATE ${CJSON_LIBRARIES} m)
add_test(NAME npc_yield COMMAND test_npc_yield)

add_executable(test_temporal_invariant test_temporal_invariant.cpp
    flowsim/sim_digest.cpp flowsim/collision.cpp flowsim/road_network.cpp
    flowsim/route.cpp flowsim/road_position.cpp flowsim/esmini_stub.cpp)
target_include_directories(test_temporal_invariant PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_temporal_invariant PRIVATE ${CJSON_LIBRARIES} m)
add_test(NAME temporal_invariant COMMAND test_temporal_invariant)

add_executable(test_inference_latency_guard test_inference_latency_guard.cpp)
target_include_directories(test_inference_latency_guard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME inference_latency_guard COMMAND test_inference_latency_guard)

add_executable(test_planning_uturn test_planning_uturn.cpp planning_uturn.cpp)
target_include_directories(test_planning_uturn PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_planning_uturn ${NODE_LINK_LIBS} ${NODE_CXX_RT} m)
add_test(NAME planning_uturn COMMAND test_planning_uturn)

add_executable(test_behavior_uturn_approach test_behavior_uturn_approach.cpp)
target_include_directories(test_behavior_uturn_approach PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_behavior_uturn_approach m)
add_test(NAME behavior_uturn_approach COMMAND test_behavior_uturn_approach)

add_executable(test_planning_fallback_when_match_invalid test_planning_fallback_when_match_invalid.cpp)
target_include_directories(test_planning_fallback_when_match_invalid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_planning_fallback_when_match_invalid COMMAND test_planning_fallback_when_match_invalid)

add_executable(test_hybrid_a_star
    ../../tests/test_hybrid_a_star.cpp
)
target_include_directories(test_hybrid_a_star PRIVATE
    ${FLOW_ROOT}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/planning_framework/open_space
)
target_link_libraries(test_hybrid_a_star open_space_planner m)
add_test(NAME hybrid_a_star_tests COMMAND test_hybrid_a_star)

# perception_model_inference: Apollo 对标 3D 目标与车道线端侧推理包装器 (Milestone 3)
add_library(perception_model_inference STATIC
    perception/model_inference_backend.cpp
    perception/obstacle_detection_postprocess.cpp
)
target_include_directories(perception_model_inference PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/perception
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${FLOWENGINE_BUILD}/gen
    ${FLOW_ROOT}/include
)
target_link_libraries(perception_model_inference PUBLIC m)
if(ENABLE_ONNX)
    if(onnxruntime_FOUND)
        target_compile_definitions(perception_model_inference PRIVATE HAVE_ONNXRUNTIME)
        target_link_libraries(perception_model_inference PUBLIC onnxruntime::onnxruntime)
    elseif(ONNXRUNTIME_INCLUDE_DIR AND ONNXRUNTIME_LIB)
        target_compile_definitions(perception_model_inference PRIVATE HAVE_ONNXRUNTIME)
        target_include_directories(perception_model_inference PRIVATE ${ONNXRUNTIME_INCLUDE_DIR})
        target_link_libraries(perception_model_inference PUBLIC ${ONNXRUNTIME_LIB})
    endif()
endif()

# control_node: PID 纵向/横向控制 (FlowCoro 协程版)
# 采用 CoroutineTask（同步 resume）：control 是延迟敏感的闭环控制，FlowCoroTask
# 线程池 resume 的调度抖动会导致 20Hz 周期不一致，prev_steer 低通滤波时间间隔
# 波动，steer 产生小幅振荡。CoroutineTask 周期精确，且 PID+Stanley 计算量小，
# 同步 resume 阻塞可忽略。与 safety_control 一致。
# FLOWCORO_INTEGRATION + -fcoroutines 与 fusion/planning 等 EXPORT_COROUTINE_TASK
# 节点对齐：子项目不继承主工程 CMAKE_CXX_FLAGS 里的 -fcoroutines。
add_library(control_node SHARED control_node.cpp)
target_compile_definitions(control_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(control_node PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fcoroutines>)
target_link_libraries(control_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})

# safety_control_node: safety envelope for control commands
# Uses CoroutineTask (synchronous resume on bus delivery thread) instead of
# FlowCoroTask — the safety check is lightweight (<10us) and synchronous resume
# avoids thread-pool starvation that caused control/cmd staleness.
# safety_arbiter.c：规则主干 vs 端到端模型的仲裁纯逻辑，与 tests/test_adas_nodes_logic.c 共用
add_library(safety_control_node SHARED safety_control_node.cpp safety_arbiter.c)
target_compile_definitions(safety_control_node PRIVATE FLOWCORO_INTEGRATION)
# -fcoroutines 只给 C++（safety_arbiter.c 是纯 C，加了会打警告）
target_compile_options(safety_control_node PRIVATE $<$<COMPILE_LANGUAGE:CXX>:$<$<CXX_COMPILER_ID:GNU>:-fcoroutines>>)
target_link_libraries(safety_control_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})

# PEM is an independent library. Node adapters only provide collection policy
# and the durable-writer callback.
add_subdirectory("${FLOW_ROOT}/modules/pem" "${CMAKE_CURRENT_BINARY_DIR}/pem")

# monitor_node: 系统监控 + 仪表盘 JSON 导出
add_library(monitor_node SHARED monitor_node.c)
target_link_libraries(monitor_node ${NODE_LINK_LIBS} FlowEngine::pem)

# pem_collector_node: FlowCoro business telemetry callbacks. Transport callbacks
# aggregate only; one coroutine owns the durable PEM writer.
add_library(pem_collector_node SHARED pem_collector_node.cpp)
target_compile_definitions(pem_collector_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(pem_collector_node PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fcoroutines>)
target_link_libraries(pem_collector_node ${NODE_LINK_LIBS} ${NODE_CXX_RT} FlowEngine::pem)

# ── 车端学习闭环节点 (data → train → inference → learner → ota) ─

# inference_node: 内置 tiny-MLP 车端推理（影子模式，支持 OTA 热重载，FlowCoro 协程版）
# 采用 FlowCoroTask（线程池 resume）：MLP 推理为重计算，同步 resume 会阻塞
# 消息总线分发线程导致 drops，故改用线程池 resume。
#
# 前向计算有两个可切换后端：tiny-MLP（纯 C，默认，零依赖）与 ONNX Runtime（可选）。
# ENABLE_ONNX 开关：cmake -DENABLE_ONNX=ON ...。开启且系统装有 onnxruntime 时，
# 定义 HAVE_ONNXRUNTIME 并链接 ORT，inference_node 可加载 .onnx 模型；未开启或未找到
# 时 onnx_backend.cpp 编成降级桩（load→-1），运行时自动回退 tiny-MLP，行为零变化。
# 后端切换只影响「前向计算」一步，特征组装/输出映射/影子逻辑完全复用（见 onnx_backend.h）。
option(ENABLE_ONNX "Enable ONNX Runtime inference backend (requires onnxruntime)" OFF)
add_library(inference_node SHARED inference_node.cpp onnx_backend.cpp)
target_compile_definitions(inference_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(inference_node PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fcoroutines>)
target_link_libraries(inference_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})

if(ENABLE_ONNX)
    # 优先 CONFIG 包（onnxruntime 官方 CMake 导出），兜底 find_path + find_library。
    find_package(onnxruntime CONFIG QUIET)
    if(onnxruntime_FOUND)
        target_compile_definitions(inference_node PRIVATE HAVE_ONNXRUNTIME)
        target_link_libraries(inference_node onnxruntime::onnxruntime)
        message(STATUS "inference_node: HAVE_ONNXRUNTIME enabled (onnxruntime CONFIG package)")
    else()
        find_path(ONNXRUNTIME_INCLUDE_DIR onnxruntime_cxx_api.h
                  HINTS $ENV{HOME}/.local/onnxruntime/include
                  PATH_SUFFIXES onnxruntime onnxruntime/core/session)
        find_library(ONNXRUNTIME_LIB NAMES onnxruntime
                     HINTS $ENV{HOME}/.local/onnxruntime/lib)
        if(ONNXRUNTIME_INCLUDE_DIR AND ONNXRUNTIME_LIB)
            target_compile_definitions(inference_node PRIVATE HAVE_ONNXRUNTIME)
            target_include_directories(inference_node PRIVATE ${ONNXRUNTIME_INCLUDE_DIR})
            target_link_libraries(inference_node ${ONNXRUNTIME_LIB})
            message(STATUS "inference_node: HAVE_ONNXRUNTIME enabled (${ONNXRUNTIME_LIB})")
        else()
            message(WARNING "ENABLE_ONNX=ON 但未找到 onnxruntime，onnx_backend 编为降级桩，运行时回退 tiny-MLP")
        endif()
    endif()
endif()

# bev_detection_node: BEV 多模态感知检测节点 (FlowCoro 协程版, 影子模式)
add_library(bev_detection_node SHARED
    bev_detection_node.cpp
    bev_cnn_native.c
    bev_onnx_backend.cpp
    bev_pre.c
    bev_post.c
)
target_compile_definitions(bev_detection_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(bev_detection_node PRIVATE $<$<COMPILE_LANGUAGE:CXX>:$<$<CXX_COMPILER_ID:GNU>:-fcoroutines>> -O3)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    target_compile_options(bev_detection_node PRIVATE -mavx2 -mfma)
endif()
target_link_libraries(bev_detection_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})
# OpenMP 并行（2026-12-20 真接通）：历史病根是链 OpenMP::OpenMP_CXX，
# 其 -fopenmp 只作用于 CXX 源文件，bev_cnn_native.c 从未拿到标志
# （flags.make 实测 C_FLAGS 无 -fopenmp、.so 无未定义 GOMP 符号），
# CNN 一直串行、libgomp 纯死依赖。正解：链 OpenMP::OpenMP_C——
# 其接口编译标志按语言过滤、只给目标内 C 源文件（bev_pre/post
# 无 pragma 不受影响），CXX 源文件不拿；另以 per-source 属性
# 显式标注 bev_cnn_native.c 是唯一并行 TU。dlclose 安全靠
# bev_cnn_native.c 构造器把已加载的 OpenMP 运行时 RTLD_NODELETE 钉住（池线程 PC 在运行时代码段，
# 跟着插件卸载会 SEGV + LSan 泄漏，ASAN 最小复现已验），故这里
# 不给整个插件加 -z,nodelete，插件仍可正常卸载/重载。
# Windows 守卫：mingw 工具链是 win32 线程模型变体（见
# cmake/mingw-w64-x86_64.cmake，配 compat_win/pthread.h 垫片），
# libgomp 与之配对未验证，且插件 dll 会新增 libgomp-1.dll 运行时
# 依赖；MSVC /openmp 语义亦未验证。故 Windows 保持串行（与接通
# 前行为一致，mingw CI 不受影响），并行只在非 Windows 生效。
# 线程数策略见 bev_cnn_native.h（KUN_BEV_OMP_THREADS >
# OMP_NUM_THREADS > 默认封顶 8）。KUN_BEV_OPENMP=OFF 可整体关。
option(KUN_BEV_OPENMP "Enable OpenMP parallel bev CNN conv (non-Windows)" ON)
if(KUN_BEV_OPENMP AND NOT WIN32)
    find_package(OpenMP QUIET COMPONENTS C)
    if(OpenMP_C_FOUND)
        set_source_files_properties(bev_cnn_native.c PROPERTIES
            COMPILE_OPTIONS "${OpenMP_C_FLAGS}")
        target_link_libraries(bev_detection_node
            OpenMP::OpenMP_C ${CMAKE_DL_LIBS})
        message(STATUS
            "bev_detection_node: OpenMP C enabled for bev_cnn_native.c (${OpenMP_C_FLAGS})")
    else()
        message(WARNING
            "bev_detection_node: OpenMP C not found, bev CNN serial fallback")
    endif()
elseif(WIN32)
    message(STATUS
        "bev_detection_node: OpenMP disabled on Windows, bev CNN serial")
endif()
if(ENABLE_ONNX)
    if(onnxruntime_FOUND)
        target_compile_definitions(bev_detection_node PRIVATE HAVE_ONNXRUNTIME)
        target_link_libraries(bev_detection_node onnxruntime::onnxruntime)
    elseif(ONNXRUNTIME_INCLUDE_DIR AND ONNXRUNTIME_LIB)
        target_compile_definitions(bev_detection_node PRIVATE HAVE_ONNXRUNTIME)
        target_include_directories(bev_detection_node PRIVATE ${ONNXRUNTIME_INCLUDE_DIR})
        target_link_libraries(bev_detection_node ${ONNXRUNTIME_LIB})
    endif()
endif()

# data_recorder_node: 训练样本采集（模仿学习 JSONL）
add_library(data_recorder_node SHARED data_recorder_node.c)
target_link_libraries(data_recorder_node ${NODE_LINK_LIBS})

# flowrec_node: 配置驱动 Bag v2 采集（常开 + topic_value 事件窗口）
add_library(flowrec_node SHARED flowrec_node.c)
target_link_libraries(flowrec_node ${NODE_LINK_LIBS})

# learner_node: 车端增量 SGD 微调（Stage 3）
add_library(learner_node SHARED learner_node.c)
target_link_libraries(learner_node ${NODE_LINK_LIBS})

# model_ota_node: 模型 OTA + 版本管理 + A-B 对比（Stage 4）
add_library(model_ota_node SHARED model_ota_node.c)
target_link_libraries(model_ota_node ${NODE_LINK_LIBS})

# flowmond_node: HTTP 监控仪表盘服务（C++ NodePlugin）
add_library(flowmond_node SHARED flowmond_node.cpp)
target_link_libraries(flowmond_node ${NODE_LINK_LIBS})

# actuator_node: SocketCAN 执行器节点（control/raw_cmd → CAN 总线 → ESC/舵机）
# 真车硬件接入的最后一环。订阅 control_node 输出的 ControlRaw，编码成 SocketCAN 帧
# 发到 can0 接口。无 CAN 设备时（沙箱/CI/开发机）自动降级为 dry-run 日志模式。
# 依赖 linux/can.h（Linux 内核头自带，无需额外库）。
add_library(actuator_node SHARED actuator_node.c)
target_link_libraries(actuator_node ${NODE_LINK_LIBS})

# manual_drive_node: 终端 WASD 键盘侧车工具（游戏模式）
# 用键盘直接驱动 ego，不依赖感知-融合-规划-控制 AI 链，用于人工验证场景几何。
# 订阅 stdin（termios raw 模式）→ 发布 control/cmd。配合 config/pipeline_manual.json 使用。
add_library(manual_drive_node SHARED manual_drive_node.c)
target_link_libraries(manual_drive_node ${NODE_LINK_LIBS})

# lidar_driver_node: 真实 LiDAR 驱动节点（点云 → DBSCAN → ObstacleList）
# 真车感知入口，替代仿真用的 perception_node（后者依赖 vehicle/state 真值）。
# 直接读串口点云 → DBSCAN 聚类 → 发布 perception/obstacles。无硬件时自动降级为
# dry-run（生成模拟点云走完整链路）。read_lidar_frame() 是硬件适配点，社区用户
# 按自己 LiDAR 协议（RPLIDAR/速腾浦/Velodyne）改它即可。
# 依赖 serial_port.h (POSIX termios)、dbscan_cluster.h，均随 libflowengine_core 提供。
add_library(lidar_driver_node SHARED lidar_driver_node.c)
target_link_libraries(lidar_driver_node ${NODE_LINK_LIBS})

# gps_driver_node: 真实 GPS 串口驱动节点（NMEA 0183 → GpsData → sensor/gps）
# 真车定位入口，替代仿真用的 sensor_model_node（后者从 vehicle/state 真值加噪声）。
# 从串口读 NMEA → nmea_parser 解析 → GpsData 序列化发布。无硬件时自动降级为 dry-run。
# 依赖 serial_port.h (POSIX termios)、nmea_parser.h，均随 libflowengine_core 提供。
add_library(gps_driver_node SHARED gps_driver_node.c)
target_link_libraries(gps_driver_node ${NODE_LINK_LIBS})

# imu_driver_node: 真实 IMU 串口驱动节点（6-axis IMU → ImuData → sensor/imu）
# 高频惯性输入入口，为 fusion EKF 提供 predict 增量、为 SLAM 提供运动先验。
# 从串口读 ASCII IMU 行 → parse_imu_line 解析 → ImuData 序列化发布。无硬件时自动降级
# 为 dry-run（生成静止模拟 IMU 走完整链路）。parse_imu_line() 是硬件适配点，社区用户
# 按自己 IMU 协议（MPU6050/ICM-42688/Xsens MTi-300/WIT-Motion）改它即可。
# 依赖 serial_port.h (POSIX termios)，随 libflowengine_core 提供。
# imu_protocol.c：行解析/静态合成纯逻辑（2026-09 抽离时漏加进节点目标 →
# libimu_driver_node.so 里对 imu_protocol_parse_line 未解析，dlopen 时会
# symbol lookup error。由 ci/gates/plugin_symbol_check.py 抓到）
add_library(imu_driver_node SHARED imu_driver_node.c imu_protocol.c)
target_link_libraries(imu_driver_node ${NODE_LINK_LIBS})

# slam_node: SLAM 适配层节点（LiDAR + IMU → Pose2D → sensor/pose）
# 为 GPS 丢失场景（室内/隧道）提供定位。支持三种算法模式：
#   - dead_reckon: 默认简易里程计（陀螺仪积分 heading，加速度计积分速度）
#   - ekf_slam:   轻量 EKF-SLAM（5维状态估计器，内置实现，无需外部依赖）
#   - fast_lio2:  FAST-LIO2 紧耦合（后端未实现；sensor/lidar_points 契约已定义，一律拒绝降级）
# 无传感器时自动降级为 dry-run（生成圆形轨迹模拟位姿）。
# 编译依赖: adas_msgs_gen.h (LidarFrame/ImuData/Pose2D 序列化)，随构建生成。
#
# EKF-SLAM 已内置（algo="ekf_slam"），无需额外编译开关，直接启用即可。
# 状态向量: [x, y, heading, v, omega]，完整协方差传播与量测更新。
#
# ENABLE_FAST_LIO2 开关：cmake -DENABLE_FAST_LIO2=ON ...
# 启用后 slam_node 定义 HAVE_FAST_LIO2 宏。但**即便开启也无法真正运行 FAST-LIO2**：
# 当前 sensor/lidar 的 LidarFrame 是单点伪传感器（非点云），fast_lio2_init() 一律
# 拒绝并降级 dead_reckon（见 slam_node.cpp 文件头 + HAVE_FAST_LIO2 块注释）。
# 前置里程碑（不在本轮）：先把 LidarFrame 扩成真实点云 topic，才谈得上接 FAST_LIO。
option(ENABLE_FAST_LIO2 "Enable FAST-LIO2 SLAM backend (requires PCL/Eigen/Sophus + libfast_lio2.a)" OFF)
# slam_math.c：slam_wrap_pi（航向归一化）+ slam_dry_run_pose，与单测共用
add_library(slam_node SHARED slam_node.cpp ekf_slam.c slam_math.c)
target_link_libraries(slam_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})
if(ENABLE_FAST_LIO2)
    target_compile_definitions(slam_node PRIVATE HAVE_FAST_LIO2)
    # 用户预装好依赖后取消注释以下行：
    # find_package(PCL REQUIRED COMPONENTS common io)
    # find_package(Eigen3 REQUIRED)
    # find_package(Sophus REQUIRED)
    # find_library(FAST_LIO2_LIB NAMES fast_lio2 HINTS /usr/local/lib)
    # target_link_libraries(slam_node ${NODE_LINK_LIBS} stdc++
    #     ${PCL_LIBRARIES} Eigen3::Eigen Sophus::Sophus ${FAST_LIO2_LIB})
    message(STATUS "slam_node: HAVE_FAST_LIO2 enabled (后端未实现；运行时拒绝降级 dead_reckon)")
endif()

# test_ekf_slam / test_ekf_fusion 已移至主项目 CMakeLists.txt 注册（enable_testing
# + add_test，纳入标准 ctest 门禁）。此子项目不 enable_testing()，此前的 add_executable
# 只编译不进门禁，形同虚设，故删除。

# stereo_camera_node: 双目摄像头驱动节点（OAK-D left+depth → StereoFrame → sensor/stereo）
# 真车视觉感知入口，为 perception 提供 RGB+深度输入。默认 dry-run 占位（生成模拟左图
# + 中心近/边缘远模拟深度走完整链路），真实 OAK-D 通过 depthai 库经 HAVE_DEPTHAI 宏
# 启用（板载 NPU 算深度，主机零 CPU 负担）。read_stereo_frame() 是硬件适配点，社区用户
# 按自己方案（OAK-D NPU / OAK-D 原始图+OpenCV SGBM / DIY 双目 V4L2）改它即可。
# 集成 depthai：find_package(depthai) + 链接 + target_compile_definitions(... HAVE_DEPTHAI)。
# 编译依赖: adas_msgs_gen.h (StereoFrame 序列化)，随构建生成。
add_library(stereo_camera_node SHARED stereo_camera_node.c)
target_link_libraries(stereo_camera_node ${NODE_LINK_LIBS})

# waypoint_follower_node: Pure Pursuit 航点跟随规划器（L2 自主跟随，RC 小车用）
# 替代 planning_node 为 RC 小车提供轻量规划能力。读取预录制 GPS 航点文件，用 Pure
# Pursuit 算法跟踪航点，输出 planning/trajectory。遇前方障碍物自动减速（不做绕行，
# 绕行交给 control/safety 限速）。planning_node 是为高速 NOA 设计的（Frenet+状态机），
# 对 RC 小车（<5m/s，校园/公园）过重且参数不匹配，pipeline_car.json 里二选一。
# 编译依赖: adas_msgs_gen.h (Localization/ObstacleList 反序列化)，随构建生成。
add_library(waypoint_follower_node SHARED waypoint_follower_node.c)
target_link_libraries(waypoint_follower_node ${NODE_LINK_LIBS})

# stereo_vision_node: 双目视觉感知节点（StereoFrame 深度反投影 → DBSCAN → ObstacleList）
# 订阅 stereo_camera_node 发布的 sensor/stereo，把 80×60 深度图反投影成 3D 点云，
# DBSCAN 聚类后输出 ObstacleList 到 perception/obstacles。与 lidar_driver 互补：
# LiDAR 测远距（8-60m），双目测近距稠密（0.5-8m）。RC 小车场景二选一即可。
# 依赖 dbscan_cluster.h，随 libflowengine_core 提供。
add_library(stereo_vision_node SHARED stereo_vision_node.c)
target_link_libraries(stereo_vision_node ${NODE_LINK_LIBS})

# actuator_pwm_node: RC 小车 PWM 执行器节点（control/cmd → PCA9685 I2C / GPIO PWM）
# 替代 actuator_node 的 SocketCAN 方案。RC 小车用舵机+电调（PWM 信号），不接 CAN。
# 通过 PCA9685 I2C-PWM 扩展板（¥10）或树莓派 GPIO 硬件 PWM 输出。backend 参数
# 选 "pca9685" / "gpio" / "dry_run"。带看门狗：3s 无 cmd 强制 ESC 中位（防失控）。
# I2C 打开失败自动降级 dry_run，不阻塞流水线。Linux 平台用 linux/i2c-dev.h。
# pwm_map.c：ControlCmd → PWM 脉宽纯映射，与 tests/test_adas_nodes_logic.c 共用
add_library(actuator_pwm_node SHARED actuator_pwm_node.c pwm_map.c)
target_link_libraries(actuator_pwm_node ${NODE_LINK_LIBS})

# perception_fusion_node: 感知融合节点（LiDAR + Stereo 两路 ObstacleList 去重合并 + 跨帧追踪）
# 解决 lidar_driver 和 stereo_vision 都发 perception/obstacles 时的"后写者覆盖"问题。
# 两源各发到独立 topic，本节点订阅两路按 (x,y) 距离去重合并 + 最近邻跨帧关联，
# 输出带持久 ID 和差分速度的 perception/obstacles。
# FlowCoro 协程版（参照 fusion_node.cpp）：select_for 等两路输入 + MessageBuffer 时间对齐，
# 替代旧 pthread_create + usleep 轮询。fuse_obstacles/associate_and_track 业务算法原样保留。
add_library(perception_fusion_node SHARED perception_fusion_node.cpp)
target_compile_definitions(perception_fusion_node PRIVATE FLOWCORO_INTEGRATION)
target_compile_options(perception_fusion_node PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fcoroutines>)
target_link_libraries(perception_fusion_node ${NODE_LINK_LIBS} ${NODE_CXX_RT})

# traversability_node: 可通行区域检测节点（StereoFrame 深度图 → 3D 反投影 → 地面分割 → 占用栅格）
# 订阅 stereo_camera_node 发布的 sensor/stereo，把 80×60 深度图反投影成带 Z 高度的 3D 点云
# (与 stereo_vision 的 2D z=0 不同)，用"相机高度+高度阈值"做地面分割，构建占用栅格，
# 提取可通行走廊，输出 JSON 摘要到 perception/traversability。回答"前方哪里是路"的问题，
# 是 L2 → L3 的桥梁（obstacles 只告诉"哪有障碍"，本节点告诉"哪能走"）。
# 算法为沙箱简化版（无 PCL 依赖），RANSAC 地面拟合/Octomap 可作为后续替换点。
# 编译依赖: adas_msgs_gen.h (StereoFrame 反序列化)，随构建生成。
add_library(traversability_node SHARED traversability_node.c)
target_link_libraries(traversability_node ${NODE_LINK_LIBS})

# lane_detection_node: Lane boundary detection (sandbox: from road_geometry)
add_library(lane_detection_node SHARED lane_detection_node.c)
target_link_libraries(lane_detection_node ${NODE_LINK_LIBS})

# odd_monitor_node: ODD (Operational Design Domain) monitor (L3-P1 方向六)
add_library(odd_monitor_node SHARED odd_monitor_node.c)
target_link_libraries(odd_monitor_node ${NODE_LINK_LIBS})

# tor_manager_node: TOR state machine + DMS model + MRM authority (L3-P1 方向六)
add_library(tor_manager_node SHARED tor_manager_node.c)
target_link_libraries(tor_manager_node ${NODE_LINK_LIBS})

# traffic_light_recognition_node: Traffic light perception (sandbox: from sim_world)
add_library(traffic_light_recognition_node SHARED traffic_light_recognition_node.c)
target_link_libraries(traffic_light_recognition_node ${NODE_LINK_LIBS})

# object_tracker_node: Multi-object Kalman tracker
add_library(object_tracker_node SHARED object_tracker_node.c)
target_link_libraries(object_tracker_node ${NODE_LINK_LIBS})

# prediction_node: Multi-trajectory motion prediction
add_library(prediction_node SHARED prediction_node.c)
target_link_libraries(prediction_node ${NODE_LINK_LIBS} m)

# guardian_node: 已删除（C-4）。
# 原为独立安全看门狗（Apollo Guardian 等价），监控碰撞风险/车道偏离/超速/CMD 合法性/
# 传感器超时。但当前 in-process NodePlugin 架构下"独立进程"假设不成立——所有节点在
# 同一进程内，guardian 无法在 control 崩溃时幸存。其安全功能由 safety_control_node
# 覆盖（对 control/cmd 做最终 envelope 检查，是 pipeline 最后一环）。

# scene_assembler_node: Aggregate all perception into unified EnvironmentModel
add_library(scene_assembler_node SHARED scene_assembler_node.c)
target_link_libraries(scene_assembler_node ${NODE_LINK_LIBS})

# ── macOS 插件后缀强制 .so ─────────────────────────────────────
# macOS 上 SHARED 库默认后缀为 .dylib，但 pipeline.json 与 flow_launcher 均按
# build/lib/libXXX_node.so 硬编码查找。dlopen 对后缀无要求（按路径加载即可），
# 故统一把本目录所有 SHARED 目标的后缀强制成 .so，让路径与 Linux 完全一致。
if(APPLE)
    get_property(_flow_node_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_t ${_flow_node_targets})
        get_target_property(_ty ${_t} TYPE)
        if(_ty STREQUAL "SHARED_LIBRARY")
            set_target_properties(${_t} PROPERTIES SUFFIX ".so")
        endif()
    endforeach()
endif()

# ── 安装 ──────────────────────────────────────────────────────
set(FLOWENGINE_NODE_PLUGIN_TARGETS
    fusion_node
    perception_node
    behavior_planner_node
    sensor_model
    flowsim_node
    planning_node
    control_node
    safety_control_node
    monitor_node
    inference_node
    data_recorder_node
    flowrec_node
    learner_node
    model_ota_node
    flowmond_node
    actuator_node
    manual_drive_node
    lidar_driver_node
    gps_driver_node
    imu_driver_node
    slam_node
    stereo_camera_node
    waypoint_follower_node
    stereo_vision_node
    actuator_pwm_node
    perception_fusion_node
    traversability_node
    lane_detection_node
    odd_monitor_node
    tor_manager_node
    traffic_light_recognition_node
    object_tracker_node
    prediction_node
    scene_assembler_node
    bev_detection_node
)

install(TARGETS ${FLOWENGINE_NODE_PLUGIN_TARGETS}
        LIBRARY DESTINATION lib/flowengine/plugins)

message(STATUS "Node plugins will be installed to: lib/flowengine/plugins")
