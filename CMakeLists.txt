cmake_minimum_required(VERSION 3.16)
project(KunAutoDrive VERSION 1.2.0 LANGUAGES C CXX)

# 设置C和C++标准
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ── 编译缓存 (ccache) ────────────────────────────────────────────────────────
# 存在则自动挂到 C/C++ 编译器前作为 launcher，重复编译（/verify→/review→/simplify
# 循环、切分支）命中缓存近乎瞬时。不存在则完全 no-op —— CI/Linux 未装 ccache 时
# 行为零变化。装法：Linux `apt install ccache` / macOS `brew install ccache`。
find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set(CMAKE_C_COMPILER_LAUNCHER   "${CCACHE_PROGRAM}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    message(STATUS "ccache enabled: ${CCACHE_PROGRAM}")
endif()

# 设置编译选项
if(MSVC)
    add_compile_options(/W4 /utf-8 /Zc:__cplusplus /experimental:c11atomics /wd4200 /wd4201 /wd4996 /UERROR)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -fPIC -D_GNU_SOURCE")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -fPIC -D_GNU_SOURCE")
endif()
# -fcoroutines 是 GCC 专属开关;Clang(含 Apple clang)的 C++20 协程随 -std=c++20
# 自动启用,传 -fcoroutines 会报 "unknown argument"。故仅对 GNU 编译器追加。
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fcoroutines")
endif()
if(MSVC)
    set(CMAKE_C_FLAGS_DEBUG "/Zi /Od /DDEBUG")
    set(CMAKE_CXX_FLAGS_DEBUG "/Zi /Od /DDEBUG")
    set(CMAKE_C_FLAGS_RELEASE "/O2 /DNDEBUG")
    set(CMAKE_CXX_FLAGS_RELEASE "/O2 /DNDEBUG")
else()
    set(CMAKE_C_FLAGS_DEBUG "-g -O0 -DDEBUG")
    set(CMAKE_CXX_FLAGS_DEBUG "-g -O0 -DDEBUG")
    set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")
    set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")
endif()

# ── Sanitizer options ──────────────────────────────────────
option(ENABLE_ASAN "Enable Address Sanitizer" OFF)
option(ENABLE_TSAN "Enable Thread Sanitizer" OFF)
option(ENABLE_UBSAN "Enable Undefined Behavior Sanitizer" OFF)
option(ENABLE_COVERAGE "Enable code coverage" OFF)

if(ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
    add_compile_definitions(FLOWENGINE_ASAN=1)
    message(STATUS "ASAN enabled")
endif()
if(ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
    add_compile_definitions(FLOWENGINE_TSAN=1)
    message(STATUS "TSAN enabled")
endif()
if(ENABLE_UBSAN)
    # float-cast-overflow is NOT part of GCC's -fsanitize=undefined
    # (R8 reliability H2: (int)1e308 passed a UBSan build silently,
    # which is how the random_seed cast survived R7 acceptance).
    # Name it explicitly so the sanitizer actually covers the
    # integer-cast contract this codebase keeps fixing.
    add_compile_options(-fsanitize=undefined,float-cast-overflow -fno-omit-frame-pointer)
    add_link_options(-fsanitize=undefined,float-cast-overflow)
    add_compile_definitions(FLOWENGINE_UBSAN=1)
    message(STATUS "UBSAN enabled")
endif()
if(ENABLE_COVERAGE)
    add_compile_options(--coverage -O0 -g)
    add_link_options(--coverage)
    add_compile_definitions(FLOWENGINE_COVERAGE=1)
    message(STATUS "Coverage enabled")
endif()

# 如果没有指定构建类型，默认为Release
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# 设置输出目录
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# 包含目录
include_directories(include)

# ── macOS 跨平台兼容层 ───────────────────────────────────────────────────────
# 在 APPLE 平台全局强制包含 include/platform_compat.h(-include),把 Linux/macOS
# 的 pthread 差异(线程命名签名、robust mutex)透明抹平,调用点零改动。
# 所有兼容内容都在 __APPLE__ 守卫内,Linux 上此选项不生效、行为零变化。
if(WIN32)
    if(MSVC)
        add_compile_options(/FI${CMAKE_CURRENT_SOURCE_DIR}/include/platform_compat.h)
    else()
        add_compile_options(-include ${CMAKE_CURRENT_SOURCE_DIR}/include/platform_compat.h)
        # Main-thread stack: PE default ~1MB; raise to 8MB (matches Linux).
        add_link_options(-Wl,--stack,8388608)
    endif()
    include_directories(BEFORE ${CMAKE_CURRENT_SOURCE_DIR}/include/compat_win)
elseif(APPLE)
    add_compile_options(-include ${CMAKE_CURRENT_SOURCE_DIR}/include/platform_compat.h)
    # epoll/eventfd 平替：把 include/compat 抢在系统头之前,让 flowcoro/net 的
    # `#include <sys/epoll.h>` / `<sys/eventfd.h>` 命中 kqueue/self-pipe 实现。
    # 必须在 add_subdirectory(flowcoro) 之前,子目录才继承此包含路径。
    include_directories(BEFORE ${CMAKE_CURRENT_SOURCE_DIR}/include/compat)
endif()

# QNX is intentionally limited to the PAL foundation in this increment.  This
# does not make the full runtime, flowcoro stack, or hardware plugins supported.
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    add_compile_definitions(FLOWENGINE_TARGET_QNX=1)
    message(STATUS "QNX target: PAL compile foundation only; runtime support is not enabled")
endif()

# 「忽略目标文件里的未解析符号」链接选项 —— GNU ld 与 Apple ld64 语法不同。
# 用途:flow_launcher/flow_node_host/flow_bag 链接静态 flowengine_core 时,允许
# 存在 dlopen 加载的节点 .so 才会提供的符号(以及 frenet/eigen 可选符号)。
if(WIN32)
    set(FLOW_IGNORE_UNDEF_LINKOPT "")
elseif(APPLE)
    set(FLOW_IGNORE_UNDEF_LINKOPT -Wl,-undefined,dynamic_lookup)
else()
    set(FLOW_IGNORE_UNDEF_LINKOPT -Wl,--unresolved-symbols=ignore-in-object-files)
endif()

# 查找依赖库
find_package(Threads REQUIRED)
# PkgConfig 非强制:macOS 无 Homebrew 时可能缺失,缺失时 cjson 走 FetchContent 兜底。
find_package(PkgConfig)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(WIN32 AND NOT TARGET m)
    add_library(m INTERFACE)
endif()

# =============================================================================
# Phase 1: IDL 代码生成 (msg/*.msg -> 序列化头文件)
# =============================================================================
set(MSG_CODEGEN "${CMAKE_SOURCE_DIR}/tools/msg_codegen.py")
set(GEN_DIR     "${CMAKE_BINARY_DIR}/gen")

# 主 IDL 文件（及被 import 的域 .msg 文件）
set(MSG_FILES
    msg/adas_msgs.msg
)
file(GLOB MSG_IDL_FILES "${CMAKE_SOURCE_DIR}/msg/*.msg")

set(PRODUCT_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/config/product.json"
    CACHE FILEPATH "Product deployment metadata JSON")
file(READ "${PRODUCT_CONFIG_FILE}" PRODUCT_CONFIG_JSON)
string(JSON PRODUCT_ID GET "${PRODUCT_CONFIG_JSON}" product_id)
string(JSON PRODUCT_PLUGIN_DIR GET "${PRODUCT_CONFIG_JSON}" plugin_dir)
set(PRODUCT_SHARE_DIR "share/${PRODUCT_ID}")

# 为每个 .msg 生成拆分的 per-struct 头文件 + umbrella 头文件
foreach(MSG_FILE ${MSG_FILES})
    get_filename_component(MSG_NAME ${MSG_FILE} NAME_WE)
    set(GEN_HEADER "${GEN_DIR}/${MSG_NAME}_gen.h")
    add_custom_command(
        OUTPUT ${GEN_HEADER}
        COMMAND ${Python3_EXECUTABLE} ${MSG_CODEGEN} "${CMAKE_SOURCE_DIR}/${MSG_FILE}"
                --split --output-dir ${CMAKE_BINARY_DIR}
        DEPENDS ${MSG_CODEGEN} ${CMAKE_SOURCE_DIR}/${MSG_FILE} ${MSG_IDL_FILES}
        COMMENT "Generating split serialization headers from ${MSG_FILE}"
    )
    list(APPEND GEN_HEADERS ${GEN_HEADER})
endforeach()

# 便捷目标：只生成代码
add_custom_target(msg_codegen DEPENDS ${GEN_HEADERS})

# =============================================================================
# flowcoro — C++20 高性能协程库 (https://github.com/caixuf/flowcoro)
include(FetchContent)

# 依赖契约须在 cJSON/Eigen 选择之前 include：strict env/cache 对账、
# toolchain 守卫、版本单源都在契约里（R9；下方 flowcoro 段的重复
# include 由契约 include guard 幂等跳过）。
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/KunDepContract.cmake)

# 查找cjson库 — 优先使用系统版本，否则从源码构建
# PKG_CONFIG_FOUND 为假时(如 macOS 无 pkg-config)跳过探测,直接走 FetchContent。
# 交叉编译(mingw 目标 Windows, WIN32=TRUE)时宿主 pkg-config 返回 Linux 路径
# (/usr/include, /usr/include/cjson)并注入 mingw 编译,令 <stdint.h> 解析到 glibc
# 头 → bits/libc-header-start.h 缺失。故 Windows 目标一律跳过宿主探测,内置 cjson。
if(PKG_CONFIG_FOUND AND NOT WIN32)
    pkg_check_modules(CJSON libcjson)
endif()
if(NOT CJSON_FOUND)
    message(STATUS "libcjson not found via pkg-config — building from source via FetchContent")
    FetchContent_Declare(
        cjson
        GIT_REPOSITORY https://github.com/DaveGamble/cJSON.git
        # 锁 SHA 不锁 tag 名：v1.7.17 轻量 tag 指向此 commit（ls-remote 核实
        # 2026-12-18），tag 被上游挪动时干净构建不许静默换版。
        GIT_TAG        ${KUN_CJSON_PINNED_REV}
        GIT_SHALLOW    FALSE  # 锁旧 SHA 必须全量克隆：浅克隆拉非 tip SHA 会 unable to read tree（flowcoro main 前进后 CI 实证）
    )
    set(ENABLE_CJSON_TEST   OFF CACHE BOOL "" FORCE)
    set(ENABLE_CJSON_UTILS  OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS   OFF CACHE BOOL "" FORCE)
    # cJSON 默认(ENABLE_CUSTOM_COMPILER_FLAGS=ON)注入一大串 -Werror -Wcast-qual
    # -Wconversion 等严苛标志。在 Windows 工具链(mingw)下,cJSON 自身的
    # isnan/isinf 宏展开触发 -Werror=float-conversion,force-include 的
    # platform_compat.h strcasestr 触发 -Werror=cast-qual —— 都把第三方构建打断。
    # 关掉这组"上游自定义严苛标志",仅影响 cjson 子项目,不改本工程告警级别。
    if(WIN32)
        set(ENABLE_CUSTOM_COMPILER_FLAGS OFF CACHE BOOL "" FORCE)
    endif()
    # cJSON v1.7.17 的 CMakeLists 声明 cmake_minimum_required(VERSION 2.8.x)，
    # CMake 4.x 已移除对 < 3.5 的兼容会直接报错。用此变量放宽下限，让上游
    # 老项目按 3.5 策略配置通过（仅影响 FetchContent 子项目，不改本项目行为）。
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
    FetchContent_MakeAvailable(cjson)
    # config_manager.c uses <cjson/cJSON.h> (the system install layout).
    # When bundling, create a cjson/ subdirectory so the same include path works.
    set(_CJSON_WRAPPER_DIR "${CMAKE_BINARY_DIR}/_cjson_include/cjson")
    file(MAKE_DIRECTORY "${_CJSON_WRAPPER_DIR}")
    configure_file("${cjson_SOURCE_DIR}/cJSON.h" "${_CJSON_WRAPPER_DIR}/cJSON.h" COPYONLY)
    # Map FetchContent target to the variables used below
    set(CJSON_LIBRARIES    cjson)
    set(CJSON_INCLUDE_DIRS "${CMAKE_BINARY_DIR}/_cjson_include")
    set(CJSON_CFLAGS_OTHER "")
    set(_CJSON_ORIGIN "FetchContent pinned rev")
else()
    set(_CJSON_ORIGIN "system pkg-config")
endif()
# cJSON 版本钉死 + 记录落盘（R9）：系统版此前任意版本静默优先，
# 主/插件各选各的。实际版本从头文件宏解析（pkg-config 版本只作
# 交叉参考），不符 pinned WARNING、strict FATAL；记录给插件对账。
list(GET CJSON_INCLUDE_DIRS 0 _CJSON_INC0)
kun_dep_parse_cjson_version("${_CJSON_INC0}/cjson/cJSON.h" _CJSON_VERSION)
if(_CJSON_VERSION STREQUAL "unknown" AND CJSON_VERSION)
    set(_CJSON_VERSION "${CJSON_VERSION}")
endif()
kun_dep_check_version("cJSON" "${_CJSON_VERSION}"
    "${KUN_CJSON_PINNED_VERSION}" "${_CJSON_ORIGIN}")
get_filename_component(_CJSON_REAL "${_CJSON_INC0}" REALPATH)
kun_dep_write_version_record("${CMAKE_BINARY_DIR}/kun_cjson_source.txt"
    "${_CJSON_REAL}" "${_CJSON_VERSION}" "${_CJSON_ORIGIN}")


# 查找顺序（与 modules/adas_nodes 插件子项目严格对齐，同一顺序同一集合，
# 防主/插件静默选到不同 flowcoro 编出 ABI 偏斜的 .so）：
#   0. -DKUN_FLOWCORO_SOURCE_DIR=<flowcoro 检出目录>（显式指定，写错直接报错）
#   1. ../flowcoro       (与本仓同级的本地仓库)
#   2. ../flowcoro-main  (同级备用名；此前只有插件认它，主工程不认 = 偏斜源)
#   3. ${CMAKE_BINARY_DIR}/_deps/flowcoro-src（本构建目录的 FetchContent 缓存；
#      插件侧对应 ${FLOWENGINE_BUILD}/_deps/flowcoro-src，同一位置）
#   4. third_party/flowcoro (vendored)
#   5. FetchContent 从 GitHub 拉取锁定 rev（需要网络，见 KUN_FLOWCORO_PINNED_REV）
# 选定后把 source+rev+dirty+content 写进 ${CMAKE_BINARY_DIR}/kun_flowcoro_source.txt，
# 插件 configure 时读它对账：记录缺失/来源不一致/同路径内容已变都 FATAL
# （契约见 cmake/KunDepContract.cmake）。
# =============================================================================
# 关闭 flowcoro 自身的测试/示例/文档，只编译核心库
set(FLOWCORO_BUILD_TESTS     OFF CACHE BOOL "" FORCE)
set(FLOWCORO_BUILD_EXAMPLES  OFF CACHE BOOL "" FORCE)
set(FLOWCORO_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(FLOWCORO_BUILD_DOCS      OFF CACHE BOOL "" FORCE)
set(FLOWCORO_ENABLE_DATABASE OFF CACHE BOOL "" FORCE)
set(FLOWCORO_BUILD_V3        OFF CACHE BOOL "" FORCE)
if(WIN32)
    set(FLOWENGINE_COMPAT_WIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include/compat_win" CACHE PATH "" FORCE)
endif()

# 依赖契约（记录落盘/pin 校验/strict/opt-out）与锁定 rev 单源定义在
# cmake/KunDepContract.cmake，主/插件/Lanelet2 共用，不许各写一份。
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/KunDepContract.cmake)

set(KUN_FLOWCORO_SOURCE_DIR "" CACHE PATH
    "Explicit flowcoro source tree (must contain include/flowcoro/rt_executor.h and CMakeLists.txt); empty = auto-detect")
if(KUN_FLOWCORO_SOURCE_DIR)
    get_filename_component(KUN_FLOWCORO_SOURCE_DIR "${KUN_FLOWCORO_SOURCE_DIR}"
        ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    if(NOT EXISTS "${KUN_FLOWCORO_SOURCE_DIR}/include/flowcoro/rt_executor.h"
       OR NOT EXISTS "${KUN_FLOWCORO_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "KUN_FLOWCORO_SOURCE_DIR='${KUN_FLOWCORO_SOURCE_DIR}' does not contain "
            "include/flowcoro/rt_executor.h + CMakeLists.txt. Point it at a flowcoro "
            "checkout, or clear it to auto-detect: re-run with "
            "-DKUN_FLOWCORO_SOURCE_DIR= (empty) or delete CMakeCache.txt in the "
            "build dir (a stale cache entry keeps failing every reconfigure).")
    endif()
    set(_FLOWCORO_CANDIDATES "${KUN_FLOWCORO_SOURCE_DIR}")
    set(_FLOWCORO_ORIGIN "explicit KUN_FLOWCORO_SOURCE_DIR")
else()
    # 缓存路径必须锚定 CMAKE_BINARY_DIR：写死源码树下 build/_deps 会让非 build 命名的
    # 构建目录寄生旧构建的依赖，且插件子项目在新构建目录里找不到 flowcoro 头文件。
    # 候选链单源在 KunDepContract.cmake（主/插件共用同一函数），
    # 缓存锚定 CMAKE_BINARY_DIR，插件侧对应 FLOWENGINE_BUILD 同一位置。
    kun_dep_flowcoro_candidates(_FLOWCORO_CANDIDATES
        "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_BINARY_DIR}")
    set(_FLOWCORO_ORIGIN "auto-detect")
endif()
set(_FLOWCORO_FOUND_LOCAL FALSE)
foreach(_cand IN LISTS _FLOWCORO_CANDIDATES)
    # 头文件 + CMakeLists 双查：只有头文件的残缺目录（如半截 clone/vendor）
    # 不能冒充完整检出，否则 add_subdirectory 阶段才爆更难懂的错。
    kun_dep_flowcoro_tree_ok("${_cand}" _cand_ok)
    if(_cand_ok)
        add_subdirectory("${_cand}" "${CMAKE_BINARY_DIR}/_deps/flowcoro-build")
        set(flowcoro_SOURCE_DIR "${_cand}")
        set(_FLOWCORO_FOUND_LOCAL TRUE)
        break()
    endif()
endforeach()

if(NOT _FLOWCORO_FOUND_LOCAL)
    message(STATUS "Local flowcoro not found, fetching pinned rev ${KUN_FLOWCORO_PINNED_REV} from GitHub...")
    FetchContent_Declare(
        flowcoro
        GIT_REPOSITORY https://github.com/caixuf/flowcoro.git
        GIT_TAG        ${KUN_FLOWCORO_PINNED_REV}
        GIT_SHALLOW    FALSE  # 锁旧 SHA 必须全量克隆：浅克隆拉非 tip SHA 会 unable to read tree（flowcoro main 前进后 CI 实证）
    )
    FetchContent_MakeAvailable(flowcoro)
    set(_FLOWCORO_ORIGIN "FetchContent pinned rev")
endif()

if(NOT EXISTS "${flowcoro_SOURCE_DIR}/include/flowcoro/rt_executor.h"
   OR NOT EXISTS "${flowcoro_SOURCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "flowcoro source incomplete under '${flowcoro_SOURCE_DIR}' (expected "
        "include/flowcoro/rt_executor.h + CMakeLists.txt). Clone flowcoro next "
        "to this repo (../flowcoro), vendor it at third_party/flowcoro, set "
        "-DKUN_FLOWCORO_SOURCE_DIR=<flowcoro checkout>, or allow FetchContent "
        "network access. If a stale cache points at a deleted tree, re-run "
        "with -DKUN_FLOWCORO_SOURCE_DIR= (empty) or delete CMakeCache.txt.")
endif()

# 来源汇总 + 落盘给插件校验：记录绑内容（source+rev+dirty），同级检出
# 顶替锁定 rev、或两次 configure 之间同路径被 pull/改脏，都必须可见可拦，
# 偏斜不许静默。pin 不符 WARNING 明示未用锁定版，KUN_STRICT_DEPS=ON 时
# FATAL（见 cmake/KunDepContract.cmake）。
get_filename_component(_FLOWCORO_REAL "${flowcoro_SOURCE_DIR}" REALPATH)
kun_dep_git_state("${_FLOWCORO_REAL}" _FLOWCORO_REV _FLOWCORO_DIRTY _FLOWCORO_CONTENT)
message(STATUS "flowcoro source: ${_FLOWCORO_REAL} [${_FLOWCORO_ORIGIN}] rev=${_FLOWCORO_REV} dirty=${_FLOWCORO_DIRTY} pinned=${KUN_FLOWCORO_PINNED_REV}")
kun_dep_check_pin("flowcoro" "${_FLOWCORO_REAL}" "${_FLOWCORO_REV}"
    "${_FLOWCORO_DIRTY}" "${KUN_FLOWCORO_PINNED_REV}" "${CMAKE_BINARY_DIR}/_deps")
kun_dep_write_record("${CMAKE_BINARY_DIR}/kun_flowcoro_source.txt"
    "${_FLOWCORO_REAL}" "${_FLOWCORO_REV}" "${_FLOWCORO_DIRTY}"
    "${_FLOWCORO_CONTENT}" "${KUN_FLOWCORO_PINNED_REV}" "${_FLOWCORO_ORIGIN}")
set(KUN_FLOWCORO_RESOLVED_SOURCE_DIR "${_FLOWCORO_REAL}" CACHE INTERNAL
    "flowcoro source tree actually used by the main build" FORCE)

# flowcoro >= 9a7d9ea 已修复 Windows 下的 0ms 字面量问题，无需再打补丁

# flowcoro 的 CMakeLists 用 `CACHE ... FORCE` 往全局塞了 GNU/x86/Linux 专属构建
# 标志(-march=native -flto=auto -Wl,--as-needed -Wl,-O1)。这些在 Apple ld64/MSVC
# 下非法,且 FORCE 会泄漏到本工程所有目标。Linux 保留 flowcoro 原有优化标志;
# Apple/Windows 在 flowcoro add_subdirectory 后立即复位为本工程安全值。
if(APPLE OR WIN32)
    if(MSVC)
        set(CMAKE_C_FLAGS_RELEASE        "/O2 /DNDEBUG" CACHE STRING "" FORCE)
        set(CMAKE_CXX_FLAGS_RELEASE      "/O2 /DNDEBUG" CACHE STRING "" FORCE)
    else()
        set(CMAKE_C_FLAGS_RELEASE        "-O2 -DNDEBUG" CACHE STRING "" FORCE)
        set(CMAKE_CXX_FLAGS_RELEASE      "-O2 -DNDEBUG" CACHE STRING "" FORCE)
    endif()
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE    "" CACHE STRING "" FORCE)
    set(CMAKE_SHARED_LINKER_FLAGS_RELEASE "" CACHE STRING "" FORCE)
    set(CMAKE_MODULE_LINKER_FLAGS_RELEASE "" CACHE STRING "" FORCE)
endif()
if(WIN32 AND TARGET flowcoro_net)
    # flowcoro_net 当前仍是 epoll/eventfd 实现;Windows 原生 demo 只用
    # rt_executor(header-only) 驱动节点协程,不要让默认 ALL 构建被网络库卡死。
    set_target_properties(flowcoro_net PROPERTIES EXCLUDE_FROM_ALL TRUE)
endif()

# mingw/gcc:flowcoro 的 std::atomic<非 lock-free 大对象> 会下沉到 libatomic 的
# __atomic_load/__atomic_store 运行时符号。MSVC 用 Interlocked 内建、无此依赖,故
# 仅 GNU Windows 工具链(mingw)显式链接 libatomic;MSVC 分支不受影响。
# 放在第三方(cJSON/flowcoro FetchContent)之后:link_libraries 是目录作用域,只对
# 其后定义的 FlowEngine 自有 target 生效,不污染第三方 target 的链接标志。
if(WIN32 AND NOT MSVC)
    # 工具链漂移防御（2027-01-02 msys2 mingw gcc16.2 实锤）：新版 msys2
    # 不再随 gcc 提供 libatomic，无条件 -latomic 让纯 C target（Win32 IPC
    # 测试）链接期直接 ld: cannot find -latomic。先探测再链：存在才链；
    # 不存在跳过并明说——C target 本不需要它，C++ atomic 符号若真缺失
    # 会在链接期以 undefined reference 暴露，不被这里掩盖。
    include(CheckLibraryExists)
    check_library_exists(atomic __atomic_load "" KUN_HAVE_LIBATOMIC)
    if(KUN_HAVE_LIBATOMIC)
        link_libraries(atomic)
        message(STATUS "libatomic found: linking atomic (mingw std::atomic runtime)")
    else()
        message(STATUS "libatomic NOT found in this toolchain: skipping -latomic "
                       "(C targets unaffected; missing C++ atomic symbols would "
                       "surface as link errors, not be hidden)")
    endif()
endif()

# flowcoro main 新增 C ABI：include/flowcoro/c_api.h + src/c_api.cpp。
# 纯 C 节点 / FFI 宿主可直接 #include <flowcoro/c_api.h> 调用
# flowcoro_pool_create / flowcoro_pool_submit / flowcoro_task_wait /
# flowcoro_alloc / flowcoro_shutdown。C 接口实现随 flowcoro_net 静态库一起产出，
# 链接 flowcoro_net 即可拿到 C ABI 符号。

# ── Eigen3 (header-only linear algebra, for Frenet planner) ──
# R9 版本/来源契约：版本钉死 KUN_EIGEN_PINNED_VERSION（契约单源），
# 实际版本从 Macros.h 解析，不符 WARNING、strict FATAL；来源落盘
# kun_eigen_source.txt 给插件对账（主/插件各选各的是 ABI 偏斜面）。
# 选择顺序与插件严格对齐：显式 KUN_EIGEN_SOURCE_DIR → 系统
# find_package → _deps 已下载树 → third_party/eigen → 系统头文件
# 路径 → 联网下载钉版。系统在场时不再先联网克隆（旧顺序每次干净
# 构建都克隆一遍再被系统版顶替，网络抖动白等 90s×2）。
set(EIGEN_BUILD_DOC OFF CACHE BOOL "" FORCE)
set(EIGEN_BUILD_PKGCONFIG OFF CACHE BOOL "" FORCE)
option(FLOWENGINE_ALLOW_NO_EIGEN "Permit building without Eigen (planning_node skipped; NOT a supported runtime path)" OFF)
set(KUN_EIGEN_SOURCE_DIR "" CACHE PATH
    "Explicit Eigen source tree (must contain Eigen/Core); empty = auto-detect")
set(_EIGEN_INC "")
set(_EIGEN_ORIGIN "")
if(KUN_EIGEN_SOURCE_DIR)
    get_filename_component(KUN_EIGEN_SOURCE_DIR "${KUN_EIGEN_SOURCE_DIR}"
        ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    if(NOT EXISTS "${KUN_EIGEN_SOURCE_DIR}/Eigen/Core")
        message(FATAL_ERROR
            "KUN_EIGEN_SOURCE_DIR='${KUN_EIGEN_SOURCE_DIR}' does not "
            "contain Eigen/Core. Point it at an Eigen checkout, or clear "
            "it to auto-detect: re-run with -DKUN_EIGEN_SOURCE_DIR= "
            "(empty) or delete CMakeCache.txt.")
    endif()
    set(_EIGEN_INC "${KUN_EIGEN_SOURCE_DIR}")
    set(_EIGEN_ORIGIN "explicit KUN_EIGEN_SOURCE_DIR")
endif()
if(NOT _EIGEN_INC)
    find_package(Eigen3 3.3 QUIET NO_MODULE)
    if(Eigen3_FOUND AND Eigen3_INCLUDE_DIRS)
        list(GET Eigen3_INCLUDE_DIRS 0 _EIGEN_INC)
        set(_EIGEN_ORIGIN "system find_package")
    elseif(EXISTS "${CMAKE_BINARY_DIR}/_deps/eigen-src/Eigen/Core")
        set(_EIGEN_INC "${CMAKE_BINARY_DIR}/_deps/eigen-src")
        set(_EIGEN_ORIGIN "downloaded _deps")
    elseif(EXISTS "${CMAKE_SOURCE_DIR}/third_party/eigen/Eigen/Core")
        set(_EIGEN_INC "${CMAKE_SOURCE_DIR}/third_party/eigen")
        set(_EIGEN_ORIGIN "vendored third_party/eigen")
    elseif(EXISTS "/usr/include/eigen3/Eigen/Core")
        set(_EIGEN_INC "/usr/include/eigen3")
        set(_EIGEN_ORIGIN "system headers")
    elseif(EXISTS "/usr/local/include/eigen3/Eigen/Core")
        set(_EIGEN_INC "/usr/local/include/eigen3")
        set(_EIGEN_ORIGIN "system headers")
    endif()
endif()
if(NOT _EIGEN_INC AND NOT FLOWENGINE_ALLOW_NO_EIGEN)
    # 联网下载钉版（tag 名口径与版本校验双保险：克隆后解析版本，
    # 不符 pinned 在下方 check_version 拦，strict FATAL）。
    set(_EIGEN_DL_DIR "${CMAKE_BINARY_DIR}/_deps/eigen-src")
    if(EXISTS "${_EIGEN_DL_DIR}" AND NOT EXISTS "${_EIGEN_DL_DIR}/Eigen/Core")
        # 残缺 clone 陷阱：半截目录让后续 clone 永远因目标非空失败。
        # 移开留证（不直接删），再克隆。
        string(TIMESTAMP _eigen_stamp "%Y%m%d%H%M%S")
        file(RENAME "${_EIGEN_DL_DIR}" "${_EIGEN_DL_DIR}.partial-${_eigen_stamp}")
        message(WARNING
            "Partial Eigen tree at ${_EIGEN_DL_DIR} (no Eigen/Core) "
            "moved aside to ${_EIGEN_DL_DIR}.partial-${_eigen_stamp}; "
            "re-downloading pinned Eigen ${KUN_EIGEN_PINNED_VERSION}.")
    endif()
    message(STATUS "Attempting to download Eigen ${KUN_EIGEN_PINNED_VERSION} (non-interactive)...")
    find_package(Git QUIET)
    if(Git_FOUND OR GIT_FOUND)
        set(_GIT_EXE "${GIT_EXECUTABLE}")
    else()
        find_program(_GIT_EXE git)
    endif()
    foreach(_eigen_url
            "https://gitlab.com/libeigen/eigen.git"
            "https://github.com/libeigen/eigen.git")
        execute_process(
            COMMAND ${_GIT_EXE} clone
                --depth 1 --branch ${KUN_EIGEN_PINNED_VERSION} --quiet
                -c credential.helper=
                ${_eigen_url} "${_EIGEN_DL_DIR}"
            TIMEOUT 90
            RESULT_VARIABLE _eigen_clone_result
            OUTPUT_QUIET ERROR_QUIET)
        if(_eigen_clone_result EQUAL 0
           AND EXISTS "${_EIGEN_DL_DIR}/Eigen/Core")
            break()
        endif()
        if(EXISTS "${_EIGEN_DL_DIR}")
            file(REMOVE_RECURSE "${_EIGEN_DL_DIR}")
        endif()
    endforeach()
    if(EXISTS "${_EIGEN_DL_DIR}/Eigen/Core")
        set(_EIGEN_INC "${_EIGEN_DL_DIR}")
        set(_EIGEN_ORIGIN "downloaded pinned version")
        message(STATUS "Eigen ${KUN_EIGEN_PINNED_VERSION} downloaded to ${_EIGEN_DL_DIR}")
    else()
        message(STATUS "Eigen download failed (network unavailable)")
    endif()
endif()
if(_EIGEN_INC)
    if(NOT TARGET Eigen3::Eigen)
        add_library(Eigen3::Eigen INTERFACE IMPORTED GLOBAL)
        target_include_directories(Eigen3::Eigen INTERFACE "${_EIGEN_INC}")
    endif()
    set(FLOWENGINE_HAVE_EIGEN TRUE)
    kun_dep_parse_eigen_version("${_EIGEN_INC}" _EIGEN_VERSION)
    kun_dep_check_version("Eigen" "${_EIGEN_VERSION}"
        "${KUN_EIGEN_PINNED_VERSION}" "${_EIGEN_ORIGIN}")
    get_filename_component(_EIGEN_REAL "${_EIGEN_INC}" REALPATH)
    message(STATUS "Eigen found (${_EIGEN_ORIGIN}): ${_EIGEN_REAL} "
        "version=${_EIGEN_VERSION} — frenet planner will be built")
    kun_dep_write_version_record(
        "${CMAKE_BINARY_DIR}/kun_eigen_source.txt"
        "${_EIGEN_REAL}" "${_EIGEN_VERSION}" "${_EIGEN_ORIGIN}")
elseif(FLOWENGINE_ALLOW_NO_EIGEN)
    set(FLOWENGINE_HAVE_EIGEN FALSE)
    kun_dep_write_version_record(
        "${CMAKE_BINARY_DIR}/kun_eigen_source.txt" "" "none" "disabled")
    message(WARNING
        "Eigen3 not found but FLOWENGINE_ALLOW_NO_EIGEN=ON — building WITHOUT the "
        "Frenet planner. planning_node degrades to lane-keep-only: the ego will "
        "NEVER change lanes or overtake. This is a diagnostics-only path.")
else()
    set(FLOWENGINE_HAVE_EIGEN FALSE)
    # 缺 Eigen 时**直接构建失败**，不再静默退化（L3-P0③）。判据：
    # 每个会跑 `cmake -S . -B` 的 Linux job，其 apt install 行必须含
    # libeigen3-dev（ci-eigen-gate 静态断言）。
    message(FATAL_ERROR
        "Eigen3 not found — refusing to build. The Frenet planner (planning_node) "
        "requires Eigen; without it the ego silently degrades to lane-keep-only and "
        "NEVER changes lanes or overtakes.\n"
        "  Fix:  install libeigen3-dev (Debian/Ubuntu: "
        "`sudo apt-get install -y libeigen3-dev`), or vendored headers at "
        "third_party/eigen/, then reconfigure.\n"
        "  Escape hatch (unit tests / core-only builds that don't need planning): "
        "`cmake -DFLOWENGINE_ALLOW_NO_EIGEN=ON ...` — planning_node is still skipped, "
        "but this is an explicit, greppable choice rather than a silent fallback.")
endif()
set(BUILD_TESTING ON CACHE BOOL "" FORCE)

# =============================================================================
# flowcoro_headers — 全局 INTERFACE 目标
#
# 暴露 flowcoro 头文件路径 + C++20 协程支持，供所有协程相关目标统一引用。
# 避免继承 flowcoro INTERFACE 的激进编译参数影响整个项目。
# 使用方式：
#   target_link_libraries(<target> flowcoro_headers)
#   target_compile_definitions(<target> PRIVATE FLOWCORO_INTEGRATION)
# =============================================================================
add_library(flowcoro_headers INTERFACE)
target_include_directories(flowcoro_headers INTERFACE
    ${flowcoro_SOURCE_DIR}/include
)
target_compile_features(flowcoro_headers INTERFACE cxx_std_20)
# GCC 需要显式 -fcoroutines（C++20 模式下通常已隐含，但显式更安全）
target_compile_options(flowcoro_headers INTERFACE
    $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU>>:-fcoroutines>
)
target_compile_definitions(flowcoro_headers INTERFACE
    PROJECT_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(flowcoro_headers INTERFACE Threads::Threads)

# 定义源文件
set(CORE_SOURCES
    src/core/config_manager.c
    src/core/logger.c
    src/core/task_interface.c
    src/core/task_manager.c
    src/core/message_bus.c
    src/core/ipc_channel.c
    src/core/shm_arena.c
    src/core/clock_service.c
    src/core/bag.c
    src/core/flowrec.c
    src/core/msg_schema.c
    src/core/serializer.c
    src/core/scheduler.c
    src/core/state_machine.c
    src/core/discovery.c
    src/core/fusion.c
    src/core/proto_support.c
    src/core/transport.c
    src/core/flow_registry.c
    src/core/param_registry.c
    src/core/param_bridge.c
    src/core/monitor_server.c
    src/core/stats_bridge.c
    src/core/dashboard_bridge.c
    src/core/mcap_writer.c
    src/core/mcap_reader.c
    src/core/sysmonitor.c
    src/core/scenario_loader.c
    src/core/topic_bridge.c
    src/core/json_extract.c
    src/core/json_schema.c
    src/core/node_plugin.c
    src/core/crash_handler.c
    src/core/health.c
    src/core/auto_tuner.c
    src/core/degrade_ladder.c
    src/core/safety_fault_injection.c
    src/core/fault_inject.c
    src/core/localization_integrity.c
    src/core/l3_edr.c
    src/core/safety_evidence.c
    # src/core/mpc_controller.c — removed 2026-07-28, per ALGORITHM_REFACTOR_PLAN §12
    # src/core/intent_predictor.c — removed 2026-07-28, per ALGORITHM_REFACTOR_PLAN §12
)

# ── 算法库 (纯 C，无外部依赖) ─────────────────────────────────
set(ALGORITHM_SOURCES
    src/algorithms/ekf_fusion.c
    src/algorithms/dbscan_cluster.c
    src/algorithms/kalman_tracker.c
    src/algorithms/nuscenes_loader.c
    src/algorithms/nmea_parser.c
    src/algorithms/serial_port.c
    src/algorithms/piecewise_jerk_qp.c
    src/algorithms/scenario_router.c
    src/algorithms/ltv_mpc.c
)

# ── Optional: Protobuf support ────────────────────────────
find_package(protobuf-c QUIET)
if(protobuf-c_FOUND)
    set(ProtobufC_FOUND TRUE)
    message(STATUS "Protobuf-C found: enabling FLOWENGINE_USE_PROTOBUF")
else()
    message(STATUS "Protobuf-C not found — protobuf support disabled (install libprotobuf-c-dev)")
endif()

# ── zlib: monitor_server 静态资源 gzip 压缩（P1-4 加载速度优化） ──
# 系统级 zlib（libz.so）几乎必然存在；找不到则降级为不压缩。
find_package(ZLIB QUIET)
if(ZLIB_FOUND)
    message(STATUS "zlib found: enabling monitor_server gzip")
else()
    message(STATUS "zlib not found — monitor_server gzip disabled (install zlib1g-dev)")
endif()

# ── libzstd: MCAP zstd chunk 解压（官方 writer 默认压缩形态）──
# 可选（⑰ dep 契约口径，波4对齐）：找不到则 zstd chunk 显式点名
# 拒绝，不静默丢数据；FLOWENGINE_REQUIRE_ZSTD=ON 时缺失升为
# configure 失败。找到时按 KUN_ZSTD_PINNED_VERSION 钉版核对
# （kun_dep_check_version：不符 WARNING、strict FATAL，与
# Eigen/cJSON 同口径）；无 vendored 兜底，故缺席不进 strict 必需。
option(FLOWENGINE_REQUIRE_ZSTD
    "Fail configure if libzstd is missing (MCAP zstd chunk support)" OFF)
# Windows 目标跳过宿主探测（与上方 cJSON 同因）：mingw 交叉时宿主
# pkg-config 注入 /usr/include 令 <stdint.h> 解析到 glibc 头；原生
# Windows runner 的 zstd 1.6.0 又与 pin 1.5.5 冲突被 strict 误杀。
# zstd 是可选能力（缺席显式拒绝 chunk），Windows 上直接走缺席路径。
if(PkgConfig_FOUND AND NOT WIN32)
    pkg_check_modules(ZSTD QUIET IMPORTED_TARGET libzstd)
endif()
if(NOT ZSTD_FOUND AND NOT WIN32)
    find_path(ZSTD_INCLUDE_DIRS zstd.h)
    find_library(ZSTD_LIBRARIES NAMES zstd)
    if(ZSTD_INCLUDE_DIRS AND ZSTD_LIBRARIES)
        set(ZSTD_FOUND TRUE)
    endif()
endif()
if(ZSTD_FOUND)
    # 版本钉版核对：pkg-config 系统包 include 目录可为空（/usr/include
    # 隐含），候选目录逐个找 zstd.h 解析版本，不拿 unknown 误杀。
    set(_ZSTD_VERSION "unknown")
    set(_ZSTD_ORIGIN "find_library")
    if(TARGET PkgConfig::ZSTD)
        set(_ZSTD_ORIGIN "pkg-config")
    endif()
    foreach(_zstd_dir IN LISTS ZSTD_INCLUDE_DIRS)
        if(EXISTS "${_zstd_dir}/zstd.h")
            kun_dep_parse_zstd_version("${_zstd_dir}/zstd.h" _ZSTD_VERSION)
            break()
        endif()
    endforeach()
    if(_ZSTD_VERSION STREQUAL "unknown")
        foreach(_zstd_dir IN ITEMS /usr/include /usr/local/include)
            if(EXISTS "${_zstd_dir}/zstd.h")
                kun_dep_parse_zstd_version("${_zstd_dir}/zstd.h" _ZSTD_VERSION)
                break()
            endif()
        endforeach()
    endif()
    kun_dep_check_version("zstd" "${_ZSTD_VERSION}"
        "${KUN_ZSTD_PINNED_VERSION}" "${_ZSTD_ORIGIN}")
    message(STATUS "libzstd found: enabling MCAP zstd chunk decompression")
elseif(FLOWENGINE_REQUIRE_ZSTD)
    message(FATAL_ERROR "FLOWENGINE_REQUIRE_ZSTD=ON but libzstd not found (install libzstd-dev)")
else()
    message(STATUS "libzstd not found — MCAP zstd chunks will be rejected by name (install libzstd-dev)")
endif()

set(PLUGIN_SOURCES
    src/plugins/example_process.c
    src/plugins/example_task.c
)

# PE/COFF 没有 ELF 的宿主符号 interposition。若 param_registry.c 被静态链接
# 到 launcher 和每个节点 DLL，每个映像都会得到独立的 g_params[]，导致节点
# 注册的参数对 flowctl 不可见。Windows 使用一个小型共享运行库作为参数状态的
# 唯一实例；其它平台继续依赖现有静态核心/扁平命名空间行为，保持零变化。
if(WIN32)
    list(REMOVE_ITEM CORE_SOURCES src/core/param_registry.c)
    add_library(flowengine_param_runtime SHARED src/core/param_registry.c)
    target_link_libraries(flowengine_param_runtime Threads::Threads)
    if(MSVC)
        set_target_properties(flowengine_param_runtime PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    else()
        target_link_options(flowengine_param_runtime PRIVATE -Wl,--export-all-symbols)
    endif()
endif()

# 创建核心静态库 (核心 + 算法)
add_library(flowengine_core STATIC ${CORE_SOURCES} ${ALGORITHM_SOURCES})
target_include_directories(flowengine_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms
)
# 依赖代码生成（msg_codegen 先完成再编译 core）
add_dependencies(flowengine_core msg_codegen)
target_link_libraries(flowengine_core
    Threads::Threads
    ${CMAKE_DL_LIBS}
    ${CJSON_LIBRARIES}
)
if(WIN32)
    target_link_libraries(flowengine_core flowengine_param_runtime ws2_32 psapi)
endif()
target_include_directories(flowengine_core PUBLIC
    ${CJSON_INCLUDE_DIRS}
    ${GEN_DIR}              # 代码生成的头文件
)
target_compile_options(flowengine_core PUBLIC ${CJSON_CFLAGS_OTHER})

# ── 在 flowengine_core 创建后才能 target_link_libraries ──
if(ProtobufC_FOUND)
    target_compile_definitions(flowengine_core PUBLIC FLOWENGINE_USE_PROTOBUF)
    target_link_libraries(flowengine_core protobuf-c::protobuf-c)
endif()
if(ZLIB_FOUND)
    target_compile_definitions(flowengine_core PUBLIC FLOWENGINE_USE_ZLIB)
    target_link_libraries(flowengine_core ZLIB::ZLIB)
endif()
if(ZSTD_FOUND)
    # PRIVATE：公开头文件不用此宏，不泄漏给所有 core 消费方；
    # 能力查询走 mcap_reader_zstd_supported()。
    # pkg-config 路径用 IMPORTED_TARGET（带 library dirs，
    # 非标准前缀不丢路径），find_library 回退用绝对路径。
    target_compile_definitions(flowengine_core PRIVATE FLOWENGINE_USE_ZSTD)
    target_include_directories(flowengine_core PRIVATE ${ZSTD_INCLUDE_DIRS})
    if(TARGET PkgConfig::ZSTD)
        target_link_libraries(flowengine_core PkgConfig::ZSTD)
    else()
        target_link_libraries(flowengine_core ${ZSTD_LIBRARIES})
    endif()
endif()

# 创建插件动态库
add_library(example_process SHARED src/plugins/example_process.c)
target_link_libraries(example_process flowengine_core)

add_library(example_task SHARED src/plugins/example_task.c)
target_link_libraries(example_task flowengine_core)

# 简化的C++任务插件 (替代复杂版本)
add_library(cpp_example_task SHARED src/plugins/simple_cpp_task.cpp)
target_link_libraries(cpp_example_task flowengine_core)

# 监控守护进程 (独立进程, cyber_monitor 等价物)
add_executable(flowmond src/flowmond.c)
target_link_libraries(flowmond flowengine_core)

# 命令行工具
add_executable(flowctl src/flowctl.c)
target_link_libraries(flowctl flowengine_core scheduler_cpp)
add_dependencies(flowctl msg_codegen)

# 性能基准测试程序
# macOS 排除:benchmark.c 用无名信号量 sem_init(macOS 已废弃,运行时返回 -1)
# 且依赖 Linux CPU 亲和性。纯性能工具,不在 demo 链路,APPLE 下不构建。
if(NOT APPLE AND NOT WIN32)
    add_executable(benchmark src/benchmark.c)
    target_link_libraries(benchmark flowengine_core m)

    # 消息总线压测（对标 ROS2/CyberRT 高并发：多生产者 × 多订阅者扇出）
    add_executable(stress_test src/stress_test.c)
    target_link_libraries(stress_test flowengine_core m)
endif()

# 消息总线可执行程序
add_executable(flow_bus src/bus_demo.c)
target_link_libraries(flow_bus flowengine_core m)

# ── Step 1: IPC 跨进程通道 ───────────────────────────────
add_executable(flow_ipc src/ipc_demo.c)
# librt 仅 Linux 存在;macOS 的 shm_open/clock 等在 libSystem 中,无需 -lrt。
target_link_libraries(flow_ipc flowengine_core $<$<AND:$<NOT:$<PLATFORM_ID:Darwin>>,$<NOT:$<PLATFORM_ID:Windows>>>:rt>)

# 书中可运行示例。默认关闭，避免进日常构建；以后各章的示例目标放进同一个 if。
option(FLOW_BUILD_BOOK_EXAMPLES "Build KunAutoDrive book examples" OFF)
if(FLOW_BUILD_BOOK_EXAMPLES AND NOT WIN32)
    add_executable(ipc_chapter examples/ipc_channel/chapter04.c)
    target_link_libraries(ipc_chapter flowengine_core $<$<AND:$<NOT:$<PLATFORM_ID:Darwin>>,$<NOT:$<PLATFORM_ID:Windows>>>:rt>)

    # 第 14 章：布局、离线滤波、耗时，以及驱动 fusion_node 的故障实验。
    # transport.c 在 REMOTE/AUTO 分支引用 net_transport_*，符号在 scheduler_cpp。
    add_executable(ekf_chapter
        examples/ekf_chapter/ekf_chapter.c
        modules/adas_nodes/ekf_slam.c
        modules/adas_nodes/slam_math.c)
    target_include_directories(ekf_chapter PRIVATE modules/adas_nodes)
    add_dependencies(ekf_chapter msg_codegen)
    target_link_libraries(ekf_chapter flowengine_core scheduler_cpp m
        $<$<AND:$<NOT:$<PLATFORM_ID:Darwin>>,$<NOT:$<PLATFORM_ID:Windows>>>:rt>)
    set_target_properties(ekf_chapter PROPERTIES LINKER_LANGUAGE CXX)
endif()

# ── Step 3: Bag 录制回放（含 Step 5 统一时钟）────────────
add_executable(flow_bag src/bag_demo.c)
target_link_libraries(flow_bag flowengine_core m)
target_link_options(flow_bag PRIVATE ${FLOW_IGNORE_UNDEF_LINKOPT})

# ── Step 3b: Bag 检查工具 ────────────────────────────────
add_executable(bag_check tools/bag_check.c)
target_link_libraries(bag_check flowengine_core m)

# ── Step 4: 消息驱动任务插件 ─────────────────────────────
add_library(reactive_task SHARED src/plugins/reactive_task.c)
target_link_libraries(reactive_task flowengine_core)

# ── Algorithm plugins (real implementations) ──

# ── Frenet Optimal Trajectory Planner (from open-source, Apache-2.0) ──
# Source: https://github.com/fangedward/frenet-optimal-trajectory-planner
# Eigen is fetched via CMake FetchContent (no local dependency)
if(FLOWENGINE_HAVE_EIGEN)
set(FRENET_PLANNER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/frenet_planner/src")
set(FRENET_PLANNER_SOURCES
    ${FRENET_PLANNER_DIR}/CubicSpline/CubicSpline1D.cpp
    ${FRENET_PLANNER_DIR}/CubicSpline/CubicSpline2D.cpp
    ${FRENET_PLANNER_DIR}/FrenetOptimalTrajectory/FrenetPath.cpp
    ${FRENET_PLANNER_DIR}/FrenetOptimalTrajectory/FrenetOptimalTrajectory.cpp
    ${FRENET_PLANNER_DIR}/FrenetOptimalTrajectory/fot_wrapper.cpp
    ${FRENET_PLANNER_DIR}/Polynomials/QuinticPolynomial.cpp
    ${FRENET_PLANNER_DIR}/Polynomials/QuarticPolynomial.cpp
    ${FRENET_PLANNER_DIR}/Obstacle/Obstacle.cpp
    ${FRENET_PLANNER_DIR}/Car/Car.cpp
)

add_library(frenet_planner STATIC ${FRENET_PLANNER_SOURCES})
target_include_directories(frenet_planner PUBLIC
    ${FRENET_PLANNER_DIR}
    ${FRENET_PLANNER_DIR}/CubicSpline
    ${FRENET_PLANNER_DIR}/FrenetOptimalTrajectory
    ${FRENET_PLANNER_DIR}/Polynomials
    ${FRENET_PLANNER_DIR}/Obstacle
    ${FRENET_PLANNER_DIR}/Car
)
target_compile_options(frenet_planner PRIVATE
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wno-unused-variable -Wno-sign-compare>)
target_link_libraries(frenet_planner PUBLIC Eigen3::Eigen m)

# ── Frenet C Bridge (C++ → C wrapper for e2e demo) ──
add_library(frenet_bridge STATIC src/algorithms/frenet_bridge.cpp)
target_include_directories(frenet_bridge PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/frenet_planner/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/frenet_planner/src/FrenetOptimalTrajectory
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/frenet_planner/src/CubicSpline
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/frenet_planner/src/Polynomials
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/frenet_planner/src/Obstacle
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/frenet_planner/src/Car
)
target_link_libraries(frenet_bridge PUBLIC frenet_planner Eigen3::Eigen m)
target_compile_options(frenet_bridge PRIVATE
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wno-unused-variable -Wno-sign-compare>)
else()
    # When Eigen is absent, provide dummy targets so that commands building
    # frenet_bridge / frenet_planner do not fail with "No rule to make target".
    # planning_node will detect the absence of the static libraries and fall back.
    add_custom_target(frenet_planner)
    add_custom_target(frenet_bridge)
endif() # FLOWENGINE_HAVE_EIGEN

# =============================================================================
# flowcoro 协程集成目标（统一管理）
#
# 所有协程相关目标均链接 flowcoro_headers 并定义 FLOWCORO_INTEGRATION，
# 确保编译开关与头文件路径一致。
# =============================================================================

# ── Phase 2: C++ 调度器 (M:N coroutine scheduling) ────────
add_library(scheduler_cpp STATIC src/cpp/scheduler_cpp.cpp src/cpp/network_transport.cpp)
# network_transport 用 flowcoro::CoroutineManager，其非内联符号
# (ensure_flowcoro_atexit / schedule_coroutine_enhanced_ex) 在
# flowcoro_net 编译库里（86ac4b3 起头文件引用）。PUBLIC 传播给所有
# 链 scheduler_cpp 的目标，否则只链 flowengine_core 的测试目标在
# ASan 构建下 undefined reference（Release 靠 --as-needed 蒙混）。
if(WIN32)
    target_link_libraries(scheduler_cpp flowengine_core flowcoro_headers)
else()
    target_link_libraries(scheduler_cpp PUBLIC flowengine_core flowcoro_headers flowcoro_net)
endif()
target_include_directories(scheduler_cpp PUBLIC ${GEN_DIR})
target_compile_options(scheduler_cpp PRIVATE
    $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU>>:-fcoroutines>
)

# ── 协程任务插件（动态库，供 launcher 动态加载）────────────
add_library(flowcoro_task SHARED src/plugins/flowcoro_task.cpp)
if(WIN32)
    target_link_libraries(flowcoro_task flowengine_core flowcoro_headers scheduler_cpp)
else()
    target_link_libraries(flowcoro_task flowengine_core flowcoro_headers flowcoro_net scheduler_cpp)
endif()
target_compile_definitions(flowcoro_task PRIVATE FLOWCORO_INTEGRATION)

# ── 协程 + 消息总线综合演示程序 ───────────────────────────
add_executable(flow_coro src/coro_bus_demo.cpp)
if(WIN32)
    target_link_libraries(flow_coro flowengine_core flowcoro_headers scheduler_cpp)
else()
    target_link_libraries(flow_coro flowengine_core flowcoro_headers flowcoro_net scheduler_cpp)
endif()
target_compile_definitions(flow_coro PRIVATE FLOWCORO_INTEGRATION)

# ── 协程路径性能基准测试程序 ──────────────────────────────
add_executable(benchmark_coro src/benchmark_coro.cpp)
if(WIN32)
    target_link_libraries(benchmark_coro flowengine_core flowcoro_headers m)
else()
    target_link_libraries(benchmark_coro flowengine_core flowcoro_headers flowcoro_net m)
endif()
target_compile_definitions(benchmark_coro PRIVATE FLOWCORO_INTEGRATION)

# ── localhost loopback TCP 传输基准（NetworkTransport）────
# Windows 上 network_transport 是 stub，不构建。默认 ctest 不跑
#（LABELS benchmark;manual），与 benchmark_coro 相同。
# 运行: ./build/bin/benchmark_tcp    或  bash build.sh bench
if(NOT WIN32)
    add_executable(benchmark_tcp src/benchmark_tcp.c)
    target_link_libraries(benchmark_tcp flowengine_core scheduler_cpp m)
    set_target_properties(benchmark_tcp PROPERTIES LINKER_LANGUAGE CXX)
endif()

# ── 协程集成层正确性测试程序 ──────────────────────────────
add_executable(coro_correctness_test tests/coro_correctness_test.cpp)
if(WIN32)
    target_link_libraries(coro_correctness_test flowengine_core flowcoro_headers)
else()
    target_link_libraries(coro_correctness_test flowengine_core flowcoro_headers flowcoro_net)
endif()
target_compile_definitions(coro_correctness_test PRIVATE FLOWCORO_INTEGRATION)

# ── 20Hz RtExecutor 心跳演示（对齐 flowcoro rt_control_loop_demo）──
# 测 tick 间隔 / tardiness，request_stop + shutdown 干净退出。
# 构建：优先把 flowcoro clone 到与本仓库同级的 ../flowcoro（见 CMake 查找顺序）。
# 运行：./build/bin/rt_heartbeat_demo [秒数=2]
add_executable(rt_heartbeat_demo src/rt_heartbeat_demo.cpp)
if(WIN32)
    target_link_libraries(rt_heartbeat_demo flowengine_core flowcoro_headers)
else()
    target_link_libraries(rt_heartbeat_demo flowengine_core flowcoro_headers flowcoro_net)
endif()
target_compile_definitions(rt_heartbeat_demo PRIVATE FLOWCORO_INTEGRATION)

# ── Config-driven Launcher ──
# 读 config/pipeline.json → 按顺序 fork+exec 各节点进程
# 是 e2e_demo --multi 的解耦升级版: 编排逻辑完全在配置文件里
add_executable(flow_launcher src/flow_launcher.c)
# scheduler_cpp: 提供 net_transport_unbridge_topic 等 C++ 符号
if(WIN32)
    target_link_libraries(flow_launcher
        flowengine_core scheduler_cpp ${CMAKE_DL_LIBS} ${CJSON_LIBRARIES} ws2_32)
elseif(APPLE)
    # macOS 两级命名空间:节点 .so 各自静态链接 cJSON/core(见 modules CMake),
    # 无需 launcher 导出符号;plugin->init(bus,transport,...) 以指针传入总线,
    # 各 .so 的符号副本互不干扰,核心 pub/sub 走同一 bus 指针。故普通链接
    # cJSON 即可,dynamic_lookup 兜底 frenet/eigen 等可选未解析符号。
    # Apple ld64 无 --whole-archive/--export-dynamic 语法。
    target_link_libraries(flow_launcher
        flowengine_core scheduler_cpp m ${CMAKE_DL_LIBS} ${CJSON_LIBRARIES})
    target_link_options(flow_launcher PRIVATE -Wl,-undefined,dynamic_lookup)
else()
    # --whole-archive: 强制拉入 cJSON 全部符号（否则链接器丢弃未直接引用的 .o）
    target_link_libraries(flow_launcher
        flowengine_core scheduler_cpp m ${CMAKE_DL_LIBS}
        -Wl,--whole-archive ${CJSON_LIBRARIES} -Wl,--no-whole-archive)
    # --export-dynamic: 让主程序导出 cJSON 等符号，使 dlopen 加载的 .so 能解析它们
    target_link_options(flow_launcher PRIVATE
        -Wl,--export-dynamic
        ${FLOW_IGNORE_UNDEF_LINKOPT})
endif()

# ── Node Host: 单节点插件宿主进程 ──
# 多进程模式的正确载体: 每个进程 dlopen 一个 NodePlugin .so, 走 IPC 桥接。
# 让「进程模式」与「线程/dlopen 模式」复用同一份节点 .so。
add_executable(flow_node_host src/flow_node_host.c)
if(WIN32)
    target_link_libraries(flow_node_host
        flowengine_core scheduler_cpp ${CMAKE_DL_LIBS} ${CJSON_LIBRARIES} ws2_32)
else()
    target_link_libraries(flow_node_host flowengine_core m ${CMAKE_DL_LIBS})
    # FLOW_IGNORE_UNDEF_LINKOPT: Linux=--unresolved-symbols=ignore, macOS=-undefined,dynamic_lookup
    target_link_options(flow_node_host PRIVATE ${FLOW_IGNORE_UNDEF_LINKOPT})
endif()

# ── Node Plugins 有独立 cmake 子项目: modules/adas_nodes/ ──
# 节点不依赖主项目的 FetchContent 依赖，只 link 已编译的 libflowengine_core.a。
# 构建方式: cmake -B build/modules/adas_nodes -S modules/adas_nodes && cmake --build build/modules/adas_nodes
# 参见 modules/adas_nodes/CMakeLists.txt

# ── MCAP Replay Tool ──
add_executable(flow_mcap_replay src/mcap_replay.c)
if(FLOWENGINE_HAVE_EIGEN)
target_link_libraries(flow_mcap_replay flowengine_core scheduler_cpp frenet_bridge frenet_planner m)
else()
target_link_libraries(flow_mcap_replay flowengine_core scheduler_cpp m)
target_compile_definitions(flow_mcap_replay PRIVATE NO_FRENET)
endif()
set_target_properties(flow_mcap_replay PROPERTIES LINKER_LANGUAGE CXX)

# ── nuScenes Demo ──
add_executable(flow_nuscenes_demo src/nuscenes_demo.c)
target_link_libraries(flow_nuscenes_demo flowengine_core m)
# 安装规则
# benchmark(无名信号量)仅 Linux 构建,故从通用 install 列表拆出、条件安装。
install(TARGETS flowmond flowctl flow_bus flow_ipc flow_bag bag_check flow_coro flow_launcher flow_node_host flow_mcap_replay flow_nuscenes_demo benchmark_coro coro_correctness_test
    RUNTIME DESTINATION bin
)
if(NOT APPLE AND NOT WIN32)
    install(TARGETS benchmark RUNTIME DESTINATION bin)
endif()
if(NOT WIN32)
    install(TARGETS benchmark_tcp RUNTIME DESTINATION bin)
endif()

install(TARGETS flowengine_core
    ARCHIVE DESTINATION lib
)

# ── ADAS 节点插件（全装） ───────────────────────────────────
# 不能用 configure-time GLOB：首次配置时节点 .so 还没生成，会导致安装包漏掉插件。
# 用 install(DIRECTORY ... FILES_MATCHING) 在 install 阶段按模式收集构建产物。
install(DIRECTORY "${CMAKE_BINARY_DIR}/lib/"
    DESTINATION ${PRODUCT_PLUGIN_DIR}
    FILES_MATCHING
    PATTERN "lib*_node.so"
    PATTERN "libsensor_model.so"
    PATTERN "lib*_node.dylib"
    PATTERN "libsensor_model.dylib"
    PATTERN "*_node.dll"
    PATTERN "sensor_model.dll"
)

install(TARGETS example_process example_task cpp_example_task reactive_task flowcoro_task
    LIBRARY DESTINATION lib/flowengine/plugins
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/lib/libesminiRMLib.so")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/lib/libesminiRMLib.so"
        DESTINATION lib
    )
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/lib/libesminiRMLib.dylib")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/lib/libesminiRMLib.dylib"
        DESTINATION lib
    )
endif()

install(DIRECTORY include/
    DESTINATION include/flowengine
    FILES_MATCHING PATTERN "*.h"
)
install(FILES include/pem_log_layout.def
    DESTINATION include/flowengine
)

# ── pkg-config ──────────────────────────────────────────────
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/flowengine.pc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/flowengine.pc"
    @ONLY
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/flowengine.pc"
    DESTINATION lib/pkgconfig
)

install(FILES "${PRODUCT_CONFIG_FILE}" DESTINATION . RENAME product.json)

# ── Python Tools ────────────────────────────────────────────
install(PROGRAMS
    tools/train_demo_model.py
    tools/modelctl.py
    tools/learning_loop.py
    tools/foxglove_bridge.py
    tools/pipeline_check.py
    tools/quick_verify.py
    tools/trace_incident.py
    DESTINATION ${PRODUCT_SHARE_DIR}/tools
)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/train_e2e")
    install(DIRECTORY tools/train_e2e/
        DESTINATION ${PRODUCT_SHARE_DIR}/tools/train_e2e
        FILES_MATCHING PATTERN "*.py"
    )
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/dataset")
    install(DIRECTORY tools/dataset/
        DESTINATION ${PRODUCT_SHARE_DIR}/tools/dataset
        FILES_MATCHING PATTERN "*.py"
    )
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ci/evaluators")
    install(DIRECTORY ci/evaluators/
        DESTINATION ${PRODUCT_SHARE_DIR}/evaluators
        FILES_MATCHING PATTERN "*.py"
    )
endif()

# ── Scripts ─────────────────────────────────────────────────
install(PROGRAMS
    scripts/demo.sh
    scripts/quickstart.sh
    scripts/stress_test.sh
    scripts/product_run.sh
    scripts/product_install.sh
    DESTINATION ${PRODUCT_SHARE_DIR}/scripts
)

install(PROGRAMS scripts/quickstart.sh
    DESTINATION .
)

install(DIRECTORY config/
    DESTINATION ${PRODUCT_SHARE_DIR}/config
    FILES_MATCHING PATTERN "*.json"
)

install(DIRECTORY config/vehicles/
    DESTINATION ${PRODUCT_SHARE_DIR}/vehicles
    FILES_MATCHING PATTERN "*.json"
)

install(PROGRAMS tools/product_config.py tools/vehicle_config.py
    tools/verify_release.py tools/pem_dump.py
    DESTINATION ${PRODUCT_SHARE_DIR}/tools
)

install(DIRECTORY scenarios/
    DESTINATION ${PRODUCT_SHARE_DIR}/scenarios
    FILES_MATCHING PATTERN "*.json"
)

install(DIRECTORY tools/flowboard/
    DESTINATION ${PRODUCT_SHARE_DIR}/flowboard
)

install(PROGRAMS tools/foxglove_bridge.py
    DESTINATION ${PRODUCT_SHARE_DIR}/tools
)

# 创建配置文件
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/config.json.in"
    "${CMAKE_BINARY_DIR}/config/example.json"
    @ONLY
)

# 自定义目标：创建配置目录和文件
add_custom_target(config
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/config
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/config.json.in
        ${CMAKE_BINARY_DIR}/config/example.json
    COMMENT "Creating configuration files"
)

# 自定义目标：运行启动器（已退役，flow_launcher 替代）
# add_custom_target(run_launcher ...) 已删除 — 文档入口请用：
#   ./build/bin/flow_launcher config/pipeline.json --duration 30

# 测试支持
enable_testing()

# 简单的测试
add_test(NAME flow_bus_test
    COMMAND ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/flow_bus
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)
set_tests_properties(flow_bus_test PROPERTIES TIMEOUT 10)

add_test(NAME flow_coro_test
    COMMAND ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/flow_coro
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)
set_tests_properties(flow_coro_test PROPERTIES TIMEOUT 10)

add_test(NAME flow_coro_bench
    COMMAND ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/benchmark_coro
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)
set_tests_properties(flow_coro_bench PROPERTIES TIMEOUT 300 LABELS "benchmark;manual")

if(NOT WIN32)
    add_test(NAME flow_tcp_bench
        COMMAND ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/benchmark_tcp
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
    set_tests_properties(flow_tcp_bench PROPERTIES TIMEOUT 120 LABELS "benchmark;manual")
endif()

add_test(NAME coro_correctness_test
    COMMAND ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/coro_correctness_test
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)
set(coro_correctness_test_timeout 60)
if(ENABLE_ASAN)
    set(coro_correctness_test_timeout 120)
endif()
set_tests_properties(coro_correctness_test PROPERTIES TIMEOUT ${coro_correctness_test_timeout})

add_test(NAME rt_heartbeat_demo
    COMMAND ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/rt_heartbeat_demo 2
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)
set_tests_properties(rt_heartbeat_demo PROPERTIES TIMEOUT 15)

# ── Unit tests ────────────────────────────────────────────
# Rename to .cpp for C++ compilation (uses lambdas in tests)
add_executable(test_modules tests/test_modules.c)
set_source_files_properties(tests/test_modules.c PROPERTIES LANGUAGE CXX)
target_link_libraries(test_modules flowengine_core scheduler_cpp)
add_dependencies(test_modules msg_codegen)
target_include_directories(test_modules PRIVATE ${GEN_DIR})
add_test(NAME unit_tests COMMAND test_modules)

add_executable(test_scheduler_overload tests/test_scheduler_overload.c)
# node_start_managed (dual-driver regression) pulls node_plugin.o -> transport -> net_transport in scheduler_cpp
target_link_libraries(test_scheduler_overload flowengine_core scheduler_cpp)
add_test(NAME scheduler_overload_tests COMMAND test_scheduler_overload)
set_tests_properties(unit_tests PROPERTIES TIMEOUT 10)

# PAL runtime coverage runs on Linux only. The sibling object target forces
# the QNX capability branch through a host compiler across every migrated core
# TU; it is compile-only and makes no QNX runtime-support claim.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_platform_pal tests/test_platform_pal.c)
    target_link_libraries(test_platform_pal Threads::Threads)
    add_test(NAME platform_pal_tests COMMAND test_platform_pal)
    set_tests_properties(platform_pal_tests PROPERTIES TIMEOUT 10)

    add_library(platform_pal_qnx_compile_guard OBJECT
        tests/platform_pal_qnx_compile.c
        src/core/clock_service.c
        src/core/message_bus.c
        src/core/ipc_channel.c
        src/core/scheduler.c
        src/core/task_interface.c
    )
    target_compile_definitions(platform_pal_qnx_compile_guard PRIVATE
        FLOW_PAL_COMPILE_TEST_QNX=1)
    add_dependencies(test_platform_pal platform_pal_qnx_compile_guard)
endif()

# ── 新增模块单元测试（Task Manager / IPC / Discovery / Bag / FlowRegistry）──
add_executable(test_new_modules tests/test_new_modules.c)
target_link_libraries(test_new_modules flowengine_core m)
add_dependencies(test_new_modules msg_codegen)
target_include_directories(test_new_modules PRIVATE ${GEN_DIR}
                                                    modules/adas_nodes)
# 漂移门禁定位存量 config/ 用源目录，不绑 CTest cwd 猜测（⑤ R6）
target_compile_definitions(test_new_modules PRIVATE
    KUN_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

add_test(NAME new_module_tests COMMAND test_new_modules)
set_tests_properties(new_module_tests PROPERTIES TIMEOUT 10)

# ── 车道级 A* 路由（扩容后：二维网格 >256 lane）─────────────
add_executable(test_scenario_router tests/test_scenario_router.c)
target_link_libraries(test_scenario_router flowengine_core)
target_link_libraries(test_scenario_router m)
add_test(NAME scenario_router_tests COMMAND test_scenario_router)
set_tests_properties(scenario_router_tests PROPERTIES TIMEOUT 10)
# DBSCAN 第一刀负例（陈旧簇/坏点/截断/边界回收）
add_executable(test_dbscan_cluster tests/test_dbscan_cluster.c)
target_link_libraries(test_dbscan_cluster flowengine_core m)
add_test(NAME dbscan_cluster_tests COMMAND test_dbscan_cluster)
set_tests_properties(dbscan_cluster_tests PROPERTIES TIMEOUT 10)
# kalman_tracker 第一刀负例（非法 dt/参数/检测、COASTING 外推、更新失败不确认）
add_executable(test_kalman_tracker tests/test_kalman_tracker.c)
target_link_libraries(test_kalman_tracker flowengine_core m)
add_test(NAME kalman_tracker_tests COMMAND test_kalman_tracker)
set_tests_properties(kalman_tracker_tests PROPERTIES TIMEOUT 10)
# serial_port 负例（pty：部分行保留/超长 -2 重同步/deadline；
# 波4按 ⑰ 注册口径对齐：无条件注册、非 Linux 测试自跳过 stub，
# 不在 CMake 层静默少注册一个测试冒充全绿）
add_executable(test_serial_port tests/test_serial_port.c)
target_link_libraries(test_serial_port flowengine_core)
add_test(NAME serial_port_tests COMMAND test_serial_port)
set_tests_properties(serial_port_tests PROPERTIES TIMEOUT 10)
# frenet_bridge 负例（入参校验/障碍上限/陈旧状态 fail-closed；
# 波4按 ⑰ dep 契约对齐：Eigen 守卫用 FLOWENGINE_HAVE_EIGEN，
# 与 frenet_bridge 目标本身同守卫，ALLOW_NO_EIGEN 时同步缺席）
if(FLOWENGINE_HAVE_EIGEN)
    add_executable(test_frenet_bridge tests/test_frenet_bridge.cpp)
    target_link_libraries(test_frenet_bridge frenet_bridge m)
    add_test(NAME frenet_bridge_tests COMMAND test_frenet_bridge)
    set_tests_properties(frenet_bridge_tests PROPERTIES TIMEOUT 30)
endif()
# D3-2: traffic_density scenario 契约单测
add_executable(test_traffic_density_scenario tests/test_traffic_density_scenario.c)
target_link_libraries(test_traffic_density_scenario flowengine_core)
target_link_libraries(test_traffic_density_scenario m)
add_test(NAME traffic_density_scenario_tests COMMAND test_traffic_density_scenario)
set_tests_properties(traffic_density_scenario_tests PROPERTIES TIMEOUT 10)

# M3-lite：city_grid 单路口、路口前 A* 重规划（读真实 map.json successors）
add_executable(test_junction_reroute tests/test_junction_reroute.c)
target_link_libraries(test_junction_reroute flowengine_core)
target_link_libraries(test_junction_reroute m)
target_compile_definitions(test_junction_reroute PRIVATE
    CITY_GRID_MAP_JSON="${CMAKE_SOURCE_DIR}/maps/city_grid/map.json")
add_test(NAME junction_reroute_tests COMMAND test_junction_reroute)
set_tests_properties(junction_reroute_tests PROPERTIES TIMEOUT 30)

# ── 安全故障注入 / 证据链：确定性心跳丢失和 raw_cmd timeout ──
add_executable(test_safety_fault_evidence tests/test_safety_fault_evidence.c)
target_link_libraries(test_safety_fault_evidence flowengine_core)
if(UNIX AND NOT APPLE)
    # 合成时间轴(178s) vs 开机时长：墙钟地板 wrap，见测试文件头注释
    target_link_options(test_safety_fault_evidence PRIVATE
        -Wl,--wrap=clock_now_monotonic_wall_us)
endif()
add_test(NAME safety_fault_evidence_tests COMMAND test_safety_fault_evidence)
set_tests_properties(safety_fault_evidence_tests PROPERTIES TIMEOUT 10)

# ── L3-P2 传输层故障注入：规格解析 / 时间窗口 / 计数（方向六）──
# 覆盖 include/fault_inject.h 的契约：非法段落跳过、限时窗口到点恢复、
# 丢弃计数可回读（门禁据此区分"注入没生效"与"降级路径没走到"）。
add_executable(test_fault_inject tests/test_fault_inject.c)
target_link_libraries(test_fault_inject flowengine_core)
add_test(NAME fault_inject_tests COMMAND test_fault_inject)
set_tests_properties(fault_inject_tests PROPERTIES TIMEOUT 10)

# ── L3-P2 定位完整性交叉校验（方向六 冗余）──
# 覆盖 include/localization_integrity.h 的判定语义：单源陈旧=冗余生效（可信但
# 上报原因）、两源全丢/不一致/滤波器被拒=critical、无法判定≠通过。
add_executable(test_localization_integrity tests/test_localization_integrity.c)
target_link_libraries(test_localization_integrity flowengine_core m)
add_test(NAME localization_integrity_tests COMMAND test_localization_integrity)
set_tests_properties(localization_integrity_tests PROPERTIES TIMEOUT 10)

# ── L3-P2 EDR：L3 法规事件分类（方向六）──
# 覆盖 include/l3_edr.h 的契约：状态码映射（未知必须 -1，不得伪造 OFF）、
# 8 槽字段清零、事件名统一 l3_ 前缀且唯一、碰撞前后窗口为正。
add_executable(test_l3_edr tests/test_l3_edr.c)
target_link_libraries(test_l3_edr flowengine_core)
add_test(NAME l3_edr_tests COMMAND test_l3_edr)
set_tests_properties(l3_edr_tests PROPERTIES TIMEOUT 10)

# ── flowrec 配置驱动 Bag v2 采集单元测试 ───────────────────
add_executable(test_flowrec tests/test_flowrec.c)
target_link_libraries(test_flowrec flowengine_core)

add_test(NAME flowrec_tests COMMAND test_flowrec)
set_tests_properties(flowrec_tests PROPERTIES TIMEOUT 15)

# ── Bag replay 回放/CLI/IPC 边界单元测试 ───────────────────
add_executable(test_bag_replay tests/test_bag_replay.c)
target_link_libraries(test_bag_replay flowengine_core scheduler_cpp)
target_compile_definitions(test_bag_replay PRIVATE
    FLOWCTL_TEST_BIN="${CMAKE_BINARY_DIR}/bin/flowctl")
if(ZSTD_FOUND)
    # 测试需真压缩造 zstd chunk：宏/include/link 只给本目标
    # （core 侧已收 PRIVATE，不再靠 PUBLIC 传播）
    target_compile_definitions(test_bag_replay PRIVATE FLOWENGINE_USE_ZSTD)
    target_include_directories(test_bag_replay PRIVATE ${ZSTD_INCLUDE_DIRS})
    if(TARGET PkgConfig::ZSTD)
        target_link_libraries(test_bag_replay PkgConfig::ZSTD)
    else()
        target_link_libraries(test_bag_replay ${ZSTD_LIBRARIES})
    endif()
endif()

add_test(NAME bag_replay_tests COMMAND test_bag_replay)
set_tests_properties(bag_replay_tests PROPERTIES TIMEOUT 60)

# ── 传输/可视化桥接栈单元测试（transport / stats_bridge / dashboard_bridge）──
add_executable(test_bridges tests/test_bridges.c)
target_link_libraries(test_bridges flowengine_core scheduler_cpp)
add_dependencies(test_bridges msg_codegen)
target_include_directories(test_bridges PRIVATE ${GEN_DIR})

add_test(NAME bridge_tests COMMAND test_bridges)
# R10: suite legitimately runs ~30s (5s WARN-cadence lifecycle
# tests + freshness ageing); 30s timeout flaked under load.
set_tests_properties(bridge_tests PROPERTIES TIMEOUT 60)

# ── JSON Schema 严格校验单元测试 ──
add_executable(test_json_schema tests/test_json_schema.c)
target_link_libraries(test_json_schema flowengine_core)

add_test(NAME json_schema_tests COMMAND test_json_schema)
set_tests_properties(json_schema_tests PROPERTIES TIMEOUT 10)

# ── fusion 降级契约回归（2026-09 真车定位沉默失败修复）──
# 钉死「sensor/lidar 上没有 LidarFrame 时仍应发布降级定位」这一契约。
# 旧实现在空 lidar 缓冲处 continue，导致 fusion/localization 永不发布。
add_executable(test_fusion_degraded tests/test_fusion_degraded.c)
target_link_libraries(test_fusion_degraded flowengine_core m)
add_dependencies(test_fusion_degraded msg_codegen)
add_test(NAME fusion_degraded_tests COMMAND test_fusion_degraded)
set_tests_properties(fusion_degraded_tests PROPERTIES TIMEOUT 20)

# ── ADAS 节点纯逻辑单元测试（imu / slam / actuator_pwm dry-run 路径）──
# 真车部署 roadmap 第一步：把"两头"占位实现的纯逻辑钉死，避免后续接入真实
# 算法/驱动时回归掉已验证过的行为。副本 + 行号标注策略，详见文件头注释。
# D2-03 Prefer A: Lanelet2 for logic tests (real-ID proof)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/Lanelet2Standalone.cmake)
kun_add_lanelet2()

# Phase 6: Jolt Physics standalone 3D rigid-body backend
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/JoltPhysics.cmake)
flow_add_jolt()

add_executable(test_adas_nodes_logic tests/test_adas_nodes_logic.c
                                modules/adas_nodes/imu_protocol.c
                                modules/adas_nodes/perception_points.c
                                modules/adas_nodes/pwm_map.c
                                modules/adas_nodes/sensor_model_weather.c
                                modules/adas_nodes/slam_math.c
                                modules/adas_nodes/safety_arbiter.c
                                modules/adas_nodes/traj_safety.c
                                modules/adas_nodes/lidar_scan.c
                                modules/adas_nodes/st_graph.c
                                # D2-04 M3 lane_match 10 字段契约 helper（纯算法）
                                modules/adas_nodes/flowsim/lane_match_helpers.cpp)
set_source_files_properties(tests/test_adas_nodes_logic.c PROPERTIES LANGUAGE CXX)
target_link_libraries(test_adas_nodes_logic flowengine_core scheduler_cpp)  # R7: transport 回滚负例需 net_transport 符号
if(TARGET kun_lanelet2)
  target_link_libraries(test_adas_nodes_logic kun_lanelet2)
  target_compile_definitions(test_adas_nodes_logic PRIVATE KUN_HAS_LANELET2=1)
endif()
add_dependencies(test_adas_nodes_logic msg_codegen)
target_include_directories(test_adas_nodes_logic PRIVATE ${GEN_DIR}
                                                    modules/adas_nodes)

add_test(NAME adas_nodes_logic_tests COMMAND test_adas_nodes_logic)

# D2-07 Prefer A: Obstacle.obs_lane_match_hint int8 serialize round-trip + IDL contract
# （原 commit 322e66c 引入但未注册到 ctest；A-F2 修复）。
add_executable(test_obstacle_hint_field tests/test_obstacle_hint_field.c)
add_dependencies(test_obstacle_hint_field msg_codegen)
target_include_directories(test_obstacle_hint_field PRIVATE ${GEN_DIR}
                                                       modules/adas_nodes)
target_link_libraries(test_obstacle_hint_field flowengine_core)
add_test(NAME obstacle_hint_field_tests COMMAND test_obstacle_hint_field)

add_executable(test_shm_arena tests/test_shm_arena.c)
add_dependencies(test_shm_arena msg_codegen)
target_include_directories(test_shm_arena PRIVATE ${GEN_DIR})
target_link_libraries(test_shm_arena flowengine_core scheduler_cpp flowcoro_net)
add_test(NAME shm_arena_tests COMMAND test_shm_arena)

add_executable(test_clock_service tests/test_clock_service.c)
target_link_libraries(test_clock_service flowengine_core scheduler_cpp flowcoro_net)
add_test(NAME clock_service_tests COMMAND test_clock_service)

# D2-07 Prefer A: whole-publish hint fixtures (A3/A4)
add_executable(test_obs_lane_match_hint_prefer_a tests/test_obs_lane_match_hint_prefer_a.c)
add_dependencies(test_obs_lane_match_hint_prefer_a msg_codegen)
target_include_directories(test_obs_lane_match_hint_prefer_a PRIVATE ${GEN_DIR}
    ${CMAKE_SOURCE_DIR}/modules/adas_nodes)
target_link_libraries(test_obs_lane_match_hint_prefer_a flowengine_core)
add_test(NAME obs_lane_match_hint_prefer_a_tests COMMAND test_obs_lane_match_hint_prefer_a)

add_executable(test_lidar_contract tests/test_lidar_contract.c modules/adas_nodes/lidar_scan.c)
add_dependencies(test_lidar_contract msg_codegen)
target_include_directories(test_lidar_contract PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${GEN_DIR}
)
target_link_libraries(test_lidar_contract flowengine_core m)
add_test(NAME lidar_contract_tests COMMAND test_lidar_contract)
set_tests_properties(adas_nodes_logic_tests PROPERTIES TIMEOUT 10)

# ── ManeuverTracker 通用机动跟踪器单元测试（纯算法，无 transport/param 依赖）──
add_executable(test_maneuver_tracker tests/test_maneuver_tracker.cpp)
target_link_libraries(test_maneuver_tracker m)
add_dependencies(test_maneuver_tracker msg_codegen)
target_include_directories(test_maneuver_tracker PRIVATE ${GEN_DIR} modules/adas_nodes)
add_test(NAME maneuver_tracker_tests COMMAND test_maneuver_tracker)
set_tests_properties(maneuver_tracker_tests PROPERTIES TIMEOUT 10)

# ── BEV 前/后处理单元测试（纯算法，无 transport/param 依赖）──
add_executable(test_bev_pre_post
    tests/test_bev_pre_post.c
    modules/adas_nodes/bev_pre.c
    modules/adas_nodes/bev_post.c
    modules/adas_nodes/bev_cnn_native.c
)
# 只探 C 组件（bev_cnn_native.c 是 C）；Windows 与插件同口径串行：
# mingw win32 线程模型 + libgomp 配对未验证、exe 会新增
# libgomp-1.dll 依赖，测试须镜像生产插件的并行口径，不许测出
# 一个生产不存在的并行延迟。非 Windows 时本测试与插件同为并行。
find_package(OpenMP QUIET COMPONENTS C)
target_compile_options(test_bev_pre_post PRIVATE -O3)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    target_compile_options(test_bev_pre_post PRIVATE -mavx2 -mfma)
endif()
if(OpenMP_C_FOUND AND NOT WIN32)
    target_link_libraries(test_bev_pre_post m OpenMP::OpenMP_C ${CMAKE_DL_LIBS})
else()
    target_link_libraries(test_bev_pre_post m)
endif()
add_dependencies(test_bev_pre_post msg_codegen)
target_include_directories(test_bev_pre_post PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${GEN_DIR}
)
add_test(NAME bev_pre_post_tests COMMAND test_bev_pre_post)
# Instrumented builds (esp. gcov + -O0) run the CNN benchmark ~60x slower;
# the wall-clock gate is disabled there but the ctest timeout still needs room.
set_tests_properties(bev_pre_post_tests PROPERTIES TIMEOUT 60)

# ── BEV ONNX EP 选择纯函数单测（GPU 后端，零 ORT 依赖）──
add_executable(test_bev_ep_select tests/test_bev_ep_select.c)
add_dependencies(test_bev_ep_select msg_codegen)
target_include_directories(test_bev_ep_select PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${GEN_DIR}
)
add_test(NAME bev_ep_select_tests COMMAND test_bev_ep_select)
set_tests_properties(bev_ep_select_tests PROPERTIES TIMEOUT 10)

# ── EKF 融合 / EKF-SLAM 纯 C 单元测试 ──
# 这两个测试文件此前存在却未进门禁：test_ekf_slam 只在 adas_nodes 子项目里有
# add_executable 而无 add_test（且子项目不 enable_testing()、不被标准 ctest 覆盖）；
# test_ekf_fusion 零引用。二者纯 C、仅依赖各自算法源 + libm，直接在主项目门禁里注册。
add_executable(test_ekf_fusion modules/adas_nodes/test_ekf_fusion.c src/algorithms/ekf_fusion.c)
target_include_directories(test_ekf_fusion PRIVATE src/algorithms)
target_link_libraries(test_ekf_fusion m)
add_test(NAME ekf_fusion_tests COMMAND test_ekf_fusion)
set_tests_properties(ekf_fusion_tests PROPERTIES TIMEOUT 10)

add_executable(test_ekf_slam modules/adas_nodes/test_ekf_slam.c
                            modules/adas_nodes/ekf_slam.c
                            modules/adas_nodes/slam_math.c)
# slam_math.h 用到生成的 Pose2D（dry-run 圆轨迹位姿），故需 gen 头文件目录
target_include_directories(test_ekf_slam PRIVATE modules/adas_nodes ${GEN_DIR})
add_dependencies(test_ekf_slam msg_codegen)
target_link_libraries(test_ekf_slam m)
add_test(NAME ekf_slam_tests COMMAND test_ekf_slam)
set_tests_properties(ekf_slam_tests PROPERTIES TIMEOUT 10)

# LTV-MPC Riccati + KKT 单测（2026-09 handoff §4.4 控制 W1 修复证据）
# 暴露 p 递推的 3 个 bug（用 P_k 当 P_{k+1}、漏 p_{k+1}、多 K'R·kff），
# kappa≠0 场景下修前 u[0] 是精确解的 0.173×。所有容差 1e-9，确保不退化。
add_executable(test_ltv_mpc modules/adas_nodes/test_ltv_mpc.c src/algorithms/ltv_mpc.c)
target_include_directories(test_ltv_mpc PRIVATE src/algorithms)
target_link_libraries(test_ltv_mpc m)
add_test(NAME ltv_mpc_kkt COMMAND test_ltv_mpc)
set_tests_properties(ltv_mpc_kkt PROPERTIES TIMEOUT 10)

# ⑮ QP 求解核心单测（LDLᵀ 残差/稠密参考/失败语义，2026-12-18 第一刀）
add_executable(test_pjqp tests/test_pjqp.c src/algorithms/piecewise_jerk_qp.c)
target_include_directories(test_pjqp PRIVATE include)
target_link_libraries(test_pjqp m)
add_test(NAME pjqp_tests COMMAND test_pjqp)
set_tests_properties(pjqp_tests PROPERTIES TIMEOUT 10)

# D2-06 / A11: localization/lane_match 失效降级单测 (planning nearest_lane fallback)
add_executable(test_planning_fallback_when_match_invalid modules/adas_nodes/test_planning_fallback_when_match_invalid.cpp)
target_include_directories(test_planning_fallback_when_match_invalid PRIVATE modules/adas_nodes)
add_test(NAME test_planning_fallback_when_match_invalid COMMAND test_planning_fallback_when_match_invalid)
set_tests_properties(test_planning_fallback_when_match_invalid PROPERTIES TIMEOUT 10)

# traversability_node 算法单元测试（单 TU 包含节点 .c 以访问 static 函数）
add_executable(test_traversability tests/test_traversability.c)
target_link_libraries(test_traversability flowengine_core scheduler_cpp m)
add_dependencies(test_traversability msg_codegen)
target_include_directories(test_traversability PRIVATE ${GEN_DIR} modules/adas_nodes)
add_test(NAME traversability_tests COMMAND test_traversability)
set_tests_properties(traversability_tests PROPERTIES TIMEOUT 10)

# flowsim 实体池 + 自行车模型（运动学 + 动力学）单元测试。此前是孤儿文件，
# 未在任何 CMakeLists 注册。Entity 内嵌 RoadPosition（移动赋值/析构在
# road_position.cpp 中经 esminiRMLib 实现），故需与 flowsim_node 相同链接 esminiRMLib。
find_library(ESMINI_RMLIB_TEST
    NAMES esminiRMLib
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/lib"
          "${CMAKE_CURRENT_SOURCE_DIR}/third_party/esmini/build/EnvironmentSimulator/Libraries/esminiRMLib"
)
if(ESMINI_RMLIB_TEST)
    add_executable(test_entity_physics
        modules/adas_nodes/flowsim/test_entity_physics.cpp
        modules/adas_nodes/flowsim/physics.cpp
        modules/adas_nodes/flowsim/building.cpp
        modules/adas_nodes/flowsim/road_position.cpp)
    target_include_directories(test_entity_physics PRIVATE
        modules/adas_nodes
        ${CJSON_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/esmini/EnvironmentSimulator/Libraries/esminiRMLib
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_entity_physics m ${ESMINI_RMLIB_TEST} ${CJSON_LIBRARIES})
    add_test(NAME entity_physics_tests COMMAND test_entity_physics)
    set_tests_properties(entity_physics_tests PROPERTIES TIMEOUT 10)

    add_executable(test_viaduct_join
        tests/test_viaduct_join.cpp
        modules/adas_nodes/flowsim/route.cpp
        modules/adas_nodes/flowsim/road_network.cpp
        modules/adas_nodes/flowsim/road_position.cpp)
    target_include_directories(test_viaduct_join PRIVATE
        modules/adas_nodes
        modules/adas_nodes/flowsim
        ${CJSON_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/esmini/EnvironmentSimulator/Libraries/esminiRMLib
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(test_viaduct_join PRIVATE
        FLOW_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        FLOW_BINARY_DIR="${CMAKE_BINARY_DIR}")
    target_link_libraries(test_viaduct_join m ${ESMINI_RMLIB_TEST} ${CJSON_LIBRARIES})
    add_test(NAME viaduct_join_tests COMMAND test_viaduct_join)
    set_tests_properties(viaduct_join_tests PROPERTIES TIMEOUT 60)

    if(TARGET Jolt)
        add_executable(test_jolt_physics
            modules/adas_nodes/flowsim/test_jolt_physics.cpp
            modules/adas_nodes/flowsim/physics_world.cpp
            modules/adas_nodes/flowsim/physics.cpp
            modules/adas_nodes/flowsim/building.cpp
            modules/adas_nodes/flowsim/road_network.cpp
            modules/adas_nodes/flowsim/road_position.cpp)
        target_include_directories(test_jolt_physics PRIVATE
            modules/adas_nodes
            ${CJSON_INCLUDE_DIRS}
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/esmini/EnvironmentSimulator/Libraries/esminiRMLib
            ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(test_jolt_physics m Jolt ${ESMINI_RMLIB_TEST} ${CJSON_LIBRARIES})
        target_compile_definitions(test_jolt_physics PRIVATE FLOW_HAS_JOLT=1)
        add_test(NAME jolt_physics_tests COMMAND test_jolt_physics)
        set_tests_properties(jolt_physics_tests PROPERTIES TIMEOUT 30)

        add_executable(test_world_engine
            modules/adas_nodes/flowsim/test_world_engine.cpp
            modules/adas_nodes/flowsim/world_engine.cpp
            modules/adas_nodes/flowsim/physics_world.cpp
            modules/adas_nodes/flowsim/physics.cpp
            modules/adas_nodes/flowsim/building.cpp
            modules/adas_nodes/flowsim/road_network.cpp
            modules/adas_nodes/flowsim/road_position.cpp)
        target_include_directories(test_world_engine PRIVATE
            modules/adas_nodes
            ${CJSON_INCLUDE_DIRS}
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/esmini/EnvironmentSimulator/Libraries/esminiRMLib
            ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(test_world_engine m Jolt ${ESMINI_RMLIB_TEST} ${CJSON_LIBRARIES})
        target_compile_definitions(test_world_engine PRIVATE FLOW_HAS_JOLT=1)
        add_test(NAME world_engine_tests COMMAND test_world_engine)
        set_tests_properties(world_engine_tests PROPERTIES TIMEOUT 30)
    endif()
else()
    message(WARNING "test_entity_physics: esminiRMLib NOT found — physics unit test not registered")
endif()

# ── Scenario-Stage-Task 决策规划框架单元测试 (Milestone 1) ──
add_executable(test_scenario_pipeline
    tests/test_scenario_pipeline.cpp
    modules/adas_nodes/planning_framework/scenario_manager.cpp
    modules/adas_nodes/planning_framework/lane_follow_scenario.cpp
    modules/adas_nodes/planning_framework/emergency_stop_scenario.cpp
    modules/adas_nodes/planning_framework/valet_parking_scenario.cpp
    modules/adas_nodes/planning_framework/park_out_scenario.cpp
    modules/adas_nodes/planning_framework/open_space/box2d.cpp
    modules/adas_nodes/planning_framework/open_space/reeds_shepp_path.cpp
    modules/adas_nodes/planning_framework/open_space/grid_search.cpp
    modules/adas_nodes/planning_framework/open_space/hybrid_a_star.cpp
)
target_include_directories(test_scenario_pipeline PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes/planning_framework
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes/planning_framework/open_space
    ${CMAKE_BINARY_DIR}/gen
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_scenario_pipeline m)
add_dependencies(test_scenario_pipeline msg_codegen)
add_test(NAME scenario_pipeline_tests COMMAND test_scenario_pipeline)
set_tests_properties(scenario_pipeline_tests PROPERTIES TIMEOUT 10)

add_executable(test_commute_mission tests/test_commute_mission.cpp)
target_include_directories(test_commute_mission PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes/planning_framework
    ${CMAKE_BINARY_DIR}/gen
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_commute_mission m)
add_dependencies(test_commute_mission msg_codegen)
add_test(NAME commute_mission_tests COMMAND test_commute_mission)
set_tests_properties(commute_mission_tests PROPERTIES TIMEOUT 10)

add_executable(test_road_speed_policy tests/test_road_speed_policy.cpp)
target_include_directories(test_road_speed_policy PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_road_speed_policy m)
add_test(NAME road_speed_policy_tests COMMAND test_road_speed_policy)
set_tests_properties(road_speed_policy_tests PROPERTIES TIMEOUT 10)

add_executable(test_accel_lane tests/test_accel_lane.cpp)
target_include_directories(test_accel_lane PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_accel_lane m)
add_test(NAME accel_lane_tests COMMAND test_accel_lane)
set_tests_properties(accel_lane_tests PROPERTIES TIMEOUT 10)

add_executable(test_network_transport tests/test_network_transport.cpp)
target_include_directories(test_network_transport PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_network_transport flowengine_core scheduler_cpp pthread)
add_test(NAME network_transport_tests COMMAND test_network_transport)
# R7/R8: departed flap/inbound timing/PSK auth + flood/timeout/slow-handshake segments, ~46s local
set_tests_properties(network_transport_tests PROPERTIES TIMEOUT 90)

add_executable(test_windows_message_capacity tests/test_windows_message_capacity.c)
target_include_directories(test_windows_message_capacity PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(test_windows_message_capacity PRIVATE _WIN32)
add_test(NAME windows_message_capacity_tests COMMAND test_windows_message_capacity)

add_executable(test_windows_ipc_roundtrip tests/test_windows_ipc_roundtrip.c)
target_include_directories(test_windows_ipc_roundtrip PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_windows_ipc_roundtrip flowengine_core Threads::Threads)
add_test(NAME windows_ipc_roundtrip_tests COMMAND test_windows_ipc_roundtrip)
set_tests_properties(windows_ipc_roundtrip_tests PROPERTIES TIMEOUT 20)

add_executable(test_park_out_and_slot_search
    tests/test_park_out_and_slot_search.cpp
    modules/adas_nodes/planning_framework/scenario_manager.cpp
    modules/adas_nodes/planning_framework/valet_parking_scenario.cpp
    modules/adas_nodes/planning_framework/park_out_scenario.cpp
    modules/adas_nodes/planning_framework/open_space/box2d.cpp
    modules/adas_nodes/planning_framework/open_space/reeds_shepp_path.cpp
    modules/adas_nodes/planning_framework/open_space/grid_search.cpp
    modules/adas_nodes/planning_framework/open_space/hybrid_a_star.cpp
)
target_include_directories(test_park_out_and_slot_search PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes/planning_framework
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes/planning_framework/open_space
    ${CMAKE_BINARY_DIR}/gen
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_park_out_and_slot_search m)
add_dependencies(test_park_out_and_slot_search msg_codegen)
add_test(NAME park_out_and_slot_search_tests COMMAND test_park_out_and_slot_search)
set_tests_properties(park_out_and_slot_search_tests PROPERTIES TIMEOUT 15)

# ── Hybrid A* 与 Reeds-Shepp 自由空间规划器单元与性能测试 (Milestone 2) ──
add_executable(test_hybrid_a_star
    tests/test_hybrid_a_star.cpp
    modules/adas_nodes/planning_framework/open_space/box2d.cpp
    modules/adas_nodes/planning_framework/open_space/reeds_shepp_path.cpp
    modules/adas_nodes/planning_framework/open_space/grid_search.cpp
    modules/adas_nodes/planning_framework/open_space/hybrid_a_star.cpp
)
target_include_directories(test_hybrid_a_star PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes/planning_framework/open_space
)
target_link_libraries(test_hybrid_a_star m)
add_test(NAME hybrid_a_star_tests COMMAND test_hybrid_a_star)
set_tests_properties(hybrid_a_star_tests PROPERTIES TIMEOUT 20)

# ── Phase 3 (P3-4): Elevation Z-layer isolation + generic rotated 3D OBB checks ──
add_executable(test_elevation_isolation_and_obb
    tests/test_elevation_isolation_and_obb.cpp
    modules/adas_nodes/perception_points.c
    $<$<BOOL:${ESMINI_RMLIB_TEST}>:modules/adas_nodes/flowsim/road_network.cpp>
    $<$<BOOL:${ESMINI_RMLIB_TEST}>:modules/adas_nodes/flowsim/road_position.cpp>
)
target_include_directories(test_elevation_isolation_and_obb PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${GEN_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
if(ESMINI_RMLIB_TEST)
    target_compile_definitions(test_elevation_isolation_and_obb PRIVATE HAS_ESMINI_RMLIB=1)
    target_include_directories(test_elevation_isolation_and_obb PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/esmini/EnvironmentSimulator/Libraries/esminiRMLib
    )
    target_link_libraries(test_elevation_isolation_and_obb flowengine_core m ${ESMINI_RMLIB_TEST})
else()
    target_link_libraries(test_elevation_isolation_and_obb flowengine_core m)
endif()
add_dependencies(test_elevation_isolation_and_obb msg_codegen)
add_test(NAME elevation_isolation_and_obb_tests COMMAND test_elevation_isolation_and_obb)
set_tests_properties(elevation_isolation_and_obb_tests PROPERTIES TIMEOUT 15)

# ── 3D 目标与车道线端侧模型推理包装器单元测试 (Milestone 3) ──
add_executable(test_model_inference_pipeline
    tests/test_model_inference_pipeline.cpp
    modules/adas_nodes/perception/model_inference_backend.cpp
    modules/adas_nodes/perception/obstacle_detection_postprocess.cpp
)
target_include_directories(test_model_inference_pipeline PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes/perception
    ${CMAKE_BINARY_DIR}/gen
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_model_inference_pipeline flowengine_core m pthread)
add_test(NAME model_inference_pipeline_tests COMMAND test_model_inference_pipeline)
set_tests_properties(model_inference_pipeline_tests PROPERTIES TIMEOUT 20)

# ── 16 PEM/OTA 契约负例注册（合并波按 17 CMake 契约补注册；此前
# test_ota_txn/test_learner_contract/test_pem_dump 只靠定向编译运行，
# 不进 ctest 即无人守。两 C 测为 header-only 契约 + libm，无 core 依赖）──
add_executable(test_ota_txn tests/test_ota_txn.c)
target_include_directories(test_ota_txn PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
)
target_link_libraries(test_ota_txn m)
add_test(NAME ota_txn_tests COMMAND test_ota_txn)
set_tests_properties(ota_txn_tests PROPERTIES TIMEOUT 30)

add_executable(test_learner_contract tests/test_learner_contract.c)
target_include_directories(test_learner_contract PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adas_nodes
)
target_link_libraries(test_learner_contract m)
add_test(NAME learner_contract_tests COMMAND test_learner_contract)
set_tests_properties(learner_contract_tests PROPERTIES TIMEOUT 10)

add_test(NAME pem_dump_tests
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pem_dump.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(pem_dump_tests PROPERTIES TIMEOUT 30)


add_test(NAME e2e_training_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ci/evaluators/test_e2e_training_tools.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(e2e_training_tools PROPERTIES TIMEOUT 120)

add_test(NAME demo_evaluator_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ci/evaluators/test_demo_evaluator.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(demo_evaluator_tools PROPERTIES TIMEOUT 30)

# monitor_server 响应完整性：长度自洽 + /api JSON 合法 + 大 body 慢读不截断 +
# keep-alive 复用安全（接收端守护"裸 write 丢返回值 → 静默截断"那类缺陷）。
add_test(NAME monitor_http_integrity
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_monitor_http_integrity.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
# TIMEOUT 预算：本用例含 test_bridges/test_windows_ipc_roundtrip 全量播种、
# 8s 停读停顿与 monitor 源码静态效应扫描，2026-12-19 合并波实测单跑 92s
# （负载下更久），90s 预算必超时；300s 只放宽预算不放宽任何断言。
set_tests_properties(monitor_http_integrity PROPERTIES TIMEOUT 300)

# demo 呈现渲染器 demo_status_panel：横幅栈行按 pipeline 配置生成，
# 状态行按拓扑快照生成（总线延迟取核心链 topic 的 lat_us，不用 metrics.latency）。
add_test(NAME demo_status_panel
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_demo_status_panel.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(demo_status_panel PROPERTIES TIMEOUT 60)

# demo 状态行宽度预算：预算段从 scripts/demo.sh 原样抽取后在 bash 下执行，
# 断言 STATUS_OVERHEAD=17、STATUS_WIDTH=max(0, TERM_COLS-17)、整行不折行，
# 以及 python3 正常 / 桩 exit 127 / PATH 无 python3 三条降级路径一致。
add_test(NAME demo_status_budget
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_demo_status_budget.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(demo_status_budget PROPERTIES TIMEOUT 60)

# demo 端口清理身份校验：异己监听者（如 super-agent Workbench 8765）
# 不杀并显式报错，自家 foxglove/flowmond 残留真杀；foxglove 默认 18765。
add_test(NAME demo_port_cleanup
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_demo_port_cleanup.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(demo_port_cleanup PROPERTIES TIMEOUT 60)

# demo 拓扑文件 env 名单源：FLOW_TOPOLOGY_FILE/FLOWENGINE_STATE_FILE
# 不一致 exit 2 点名，只设任一名字双导出一致（44s 自 cleanup 事故）。
add_test(NAME demo_topology_env
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_demo_topology_env.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(demo_topology_env PROPERTIES TIMEOUT 60)

add_test(NAME shadow_mode_evaluator_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_evaluate_shadow_mode.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(shadow_mode_evaluator_tools PROPERTIES TIMEOUT 30)

add_test(NAME xodr_compatibility_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_xodr_compat.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(xodr_compatibility_tools PROPERTIES TIMEOUT 30)

add_test(NAME map_compiler_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_map_compiler.py
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(map_compiler_tools PROPERTIES
    TIMEOUT 30
    ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}:$ENV{PYTHONPATH}"
)

add_test(NAME astar_route_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_astar_route.py
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(astar_route_tools PROPERTIES
    TIMEOUT 30
    ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}:$ENV{PYTHONPATH}"
)

# L3-P1（方向六）：TOR / MRM 状态机 Python 仿真门禁。CLAUDE.md 铁律要求算法升级
# 先 Python 仿真先行；C 侧 tor_manager 的转移表逐行镜像本文件的 TOR_TRANSITIONS。
# 退出码 = 失败断言数，故直接作 ctest 判据（--run-all = FSM 自检 + 两场景）。
add_test(NAME tor_mrm_sim_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/tor_mrm_sim.py --run-all
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(tor_mrm_sim_tools PROPERTIES TIMEOUT 60)

# L3-P2（方向六）：故障注入 → 降级路径矩阵自检（Python 先行）。
# 校验表自洽（无重复类/无空路径/落点合法）+ supervisor 递进语义 + raw_cmd
# 守卫（停稳不误报）。**真跑**注入的端到端门禁是 fault_inject_gate.py，
# 它需要构建产物，故挂 CI integration-test 而非本 ctest。
add_test(NAME fault_degrade_sim_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/fault_degrade_sim.py --run-all
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(fault_degrade_sim_tools PROPERTIES TIMEOUT 30)

# L3-P2（方向六 冗余）：定位完整性交叉校验矩阵自检（Python 先行）。
# 校验判定语义：单源陈旧=冗余生效（可信但上报原因）、两源全丢/不一致/滤波器
# 被拒=critical、无法判定≠通过。C 侧实现为 src/core/localization_integrity.c。
add_test(NAME localization_integrity_sim_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/localization_integrity_sim.py --run-all
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(localization_integrity_sim_tools PROPERTIES TIMEOUT 30)

# L3-P2 EDR 分类自检（Python 先行）。**真跑**写 PEM 的端到端门禁是
# ci/gates/l3_edr_gate.py（需构建产物），故挂 CI integration-test。
add_test(NAME l3_edr_sim_tools
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/l3_edr_sim.py --run-all
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(l3_edr_sim_tools PROPERTIES TIMEOUT 30)

# 方向五：场景模糊测试工具自检与 16 场景合法性校验
add_test(NAME scenario_fuzzer_tests
    COMMAND ${Python3_EXECUTABLE} -m unittest tests/test_scenario_fuzzer.py
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(scenario_fuzzer_tests PROPERTIES TIMEOUT 30)

# 事故追溯 JSON 契约：巡航不误报 TOR，碰撞/出路沿/接管才出事件
add_test(NAME trace_incident_tests
    COMMAND ${Python3_EXECUTABLE} -m unittest tests/test_trace_incident.py
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(trace_incident_tests PROPERTIES TIMEOUT 30)

# ── Smoke test: flow_launcher short integration run ──
find_program(BASH_EXECUTABLE bash)
if(BASH_EXECUTABLE AND NOT WIN32)
    add_test(NAME e2e_smoke
        COMMAND ${CMAKE_COMMAND} -E env BUILD_DIR=${CMAKE_BINARY_DIR}
                ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/launcher_smoke.sh 3
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(e2e_smoke PROPERTIES TIMEOUT 150 LABELS "integration")

    # ── Integration smoke: flow_launcher loads all node plugins & runs pipeline ──
    # Labeled "integration" so the standard build jobs (which don't build the
    # separate adas_nodes .so subproject) skip it; a dedicated CI job runs it.
    add_test(NAME flow_launcher_smoke
        COMMAND ${CMAKE_COMMAND} -E env BUILD_DIR=${CMAKE_BINARY_DIR}
                ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/launcher_smoke.sh 3
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(flow_launcher_smoke PROPERTIES TIMEOUT 150 LABELS "integration")

    add_test(NAME pem_runtime_smoke
        COMMAND ${CMAKE_COMMAND} -E env BUILD_DIR=${CMAKE_BINARY_DIR}
                ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/pem_smoke.sh 4
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(pem_runtime_smoke PROPERTIES TIMEOUT 150 LABELS "integration")
else()
    message(STATUS "skip e2e_smoke/flow_launcher_smoke tests (bash unavailable or WIN32)")
endif()

# ── Stability test: long-running pipeline (10 min, optional/manual) ──
option(FLOW_ENABLE_LONG_TESTS "Enable long-running stability tests" OFF)
if(FLOW_ENABLE_LONG_TESTS)
    add_test(NAME e2e_stability
        COMMAND ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/flow_launcher
                ${CMAKE_CURRENT_SOURCE_DIR}/config/pipeline.json --duration 600
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(e2e_stability PROPERTIES TIMEOUT 660 LABELS "stability;manual;integration")
else()
    message(STATUS "FLOW_ENABLE_LONG_TESTS=OFF: skip e2e_stability")
endif()

# 打印构建信息
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "C flags: ${CMAKE_C_FLAGS}")
message(STATUS "Install prefix: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "flowcoro source dir: ${flowcoro_SOURCE_DIR}")

# 创建开发者友好的别名（benchmark 仅 Linux 构建，APPLE 下从依赖列表剔除）
if(WIN32)
    add_custom_target(dev DEPENDS flow_bus flow_coro benchmark_coro coro_correctness_test example_process example_task flowcoro_task config)
elseif(APPLE)
    add_custom_target(dev DEPENDS flow_bus flow_coro benchmark_coro benchmark_tcp coro_correctness_test example_process example_task flowcoro_task config)
else()
    add_custom_target(dev DEPENDS flow_bus flow_coro benchmark benchmark_coro benchmark_tcp coro_correctness_test example_process example_task flowcoro_task config)
endif()

# CPack配置（用于创建安装包）
set(CPACK_PACKAGE_NAME "KunAutoDrive")
set(CPACK_PACKAGE_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(CPACK_PACKAGE_VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(CPACK_PACKAGE_VERSION_PATCH ${PROJECT_VERSION_PATCH})
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Lightweight middleware for autonomous driving & robotics — C kernel + C++20 coroutine shell")
set(CPACK_PACKAGE_VENDOR "KunAutoDrive")
set(CPACK_PACKAGE_CONTACT "https://github.com/caixuf/kunautodrive")

include(CPack)
