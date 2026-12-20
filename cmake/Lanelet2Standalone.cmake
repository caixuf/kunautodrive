if(NOT DEFINED FLOW_ROOT)
  set(FLOW_ROOT "${CMAKE_SOURCE_DIR}")
endif()

# 显式开关：默认 OFF。ON 时若本地找不到 Lanelet2 源码，则 configure 期联网拉取
# （本地想验证 flowsim 的"真 lanelet::Id"路径时才开；CI 一律不开 —— 见 kun_add_lanelet2 注释）。
option(FLOWENGINE_FETCH_LANELET2
       "Fetch Lanelet2 source from GitHub at configure time (needs network)" OFF)

# 依赖契约与锁定 rev（KUN_LANELET2_PINNED_REV）单源在 KunDepContract.cmake。
include(${FLOW_ROOT}/cmake/KunDepContract.cmake)
# 仓库地址可覆盖（镜像/离线源/负例回归用），默认上游。
set(KUN_LANELET2_GIT_REPOSITORY
    "https://github.com/fzi-forschungszentrum-informatik/Lanelet2.git"
    CACHE STRING "Lanelet2 git repository used when FLOWENGINE_FETCH_LANELET2=ON")

# cmake/Lanelet2Standalone.cmake — Lanelet2 without ROS/mrt (D2-03 Prefer A)
# Builds lanelet2_core + lanelet2_io + lanelet2_projection from source tree.
# Candidates: explicit KUN_LANELET2_SOURCE_DIR → third_party/lanelet2 (if fully
# checked out) → this build dir's _deps/lanelet2-src → the main build dir's
# _deps/lanelet2-src (FLOWENGINE_BUILD, plugin subproject only). Never anchor
# on a hard-coded <source>/build: a differently named build dir must neither
# silently parasite on, nor miss, another build's fetched sources.
# Lanelet2 stays optional: unset + not found = real-ID path disabled (below);
# only an explicitly wrong KUN_LANELET2_SOURCE_DIR is a configure error.
# matching needs traffic_rules — not linked in this thin knife (see PR out-of-scope).

set(KUN_LANELET2_SOURCE_DIR "" CACHE PATH
    "Explicit Lanelet2 source tree (must contain lanelet2_core + lanelet2_io headers); empty = auto-detect")

# 完整树校验：Lanelet2 根目录没有 CMakeLists.txt（mrt 体系），只查双头文件
# 会让半截 clone（有头无源、缺 projection）冒充可用、编译期才爆。按本文件
# 实际编译的面查：core/io/projection 三模块头文件 + 全部被编的源文件。
# 按编译清单逐文件必需：core/projection 是 glob 编译，少一个 .cpp 时
# glob 不报错、链接期才爆或静默少一个 TU —— 锁定 rev 的被编源文件逐个
# 列死（2026-12-18 对照锁定 rev 实际树核实），缺任一即树不完整。
# 上游升 pin 时同步更新此清单。头文件只列入口面，其余头文件完整性由
# 记录的 content 哈希（编译输入清单）在主/插件对账时绑定。
set(_KUN_LL2_REQUIRED_FILES
  lanelet2_core/include/lanelet2_core/LaneletMap.h
  lanelet2_core/src/Attribute.cpp
  lanelet2_core/src/BasicRegulatoryElements.cpp
  lanelet2_core/src/Lanelet.cpp
  lanelet2_core/src/LaneletMap.cpp
  lanelet2_core/src/LaneletSequence.cpp
  lanelet2_core/src/LineStringGeometry.cpp
  lanelet2_core/src/PolygonTriangulationGeometry.cpp
  lanelet2_core/src/RegulatoryElement.cpp
  lanelet2_core/src/RegulatoryElementGeometry.cpp
  lanelet2_io/include/lanelet2_io/Io.h
  lanelet2_io/src/Io.cpp
  lanelet2_io/src/OsmFile.cpp
  lanelet2_io/src/Factory.cpp
  lanelet2_io/src/OsmHandlerLoad.cpp
  lanelet2_io/src/OsmHandlerWrite.cpp
  lanelet2_projection/include/lanelet2_projection/UTM.h
  lanelet2_projection/include/lanelet2_projection/LocalCartesian.h
  lanelet2_projection/src/Geocentric.cpp
  lanelet2_projection/src/LocalCartesian.cpp
  lanelet2_projection/src/UTM.cpp
)
function(kun_lanelet2_tree_ok dir out_var)
  foreach(_f IN LISTS _KUN_LL2_REQUIRED_FILES)
    if(NOT EXISTS "${dir}/${_f}")
      set(${out_var} FALSE PARENT_SCOPE)
      return()
    endif()
  endforeach()
  set(${out_var} TRUE PARENT_SCOPE)
endfunction()

# 缺失清单（报错文案用，让半截树一眼看出缺什么）。
function(kun_lanelet2_tree_missing dir out_var)
  set(_missing "")
  foreach(_f IN LISTS _KUN_LL2_REQUIRED_FILES)
    if(NOT EXISTS "${dir}/${_f}")
      list(APPEND _missing "${_f}")
    endif()
  endforeach()
  set(${out_var} "${_missing}" PARENT_SCOPE)
endfunction()

function(kun_find_lanelet2_src out_var)
  if(KUN_LANELET2_SOURCE_DIR)
    get_filename_component(_ll2_explicit "${KUN_LANELET2_SOURCE_DIR}"
      ABSOLUTE BASE_DIR "${FLOW_ROOT}")
    kun_lanelet2_tree_ok("${_ll2_explicit}" _ll2_ok)
    if(NOT _ll2_ok)
      kun_lanelet2_tree_missing("${_ll2_explicit}" _ll2_missing)
      string(REPLACE ";" ", " _ll2_missing_str "${_ll2_missing}")
      message(FATAL_ERROR
        "KUN_LANELET2_SOURCE_DIR='${KUN_LANELET2_SOURCE_DIR}' is not a complete "
        "Lanelet2 tree (missing: ${_ll2_missing_str}). Point it at a full "
        "Lanelet2 checkout (core+io+projection headers and sources), "
        "or clear it to auto-detect: re-run with -DKUN_LANELET2_SOURCE_DIR= "
        "(empty) or delete CMakeCache.txt in the build dir (a stale cache entry "
        "keeps failing every reconfigure).")
    endif()
    set(${out_var} "${_ll2_explicit}" PARENT_SCOPE)
    return()
  endif()
  # 插件侧先认主构建 _deps（与主构建同一棵树），再认自己构建目录的残留；
  # 主侧只认自己构建目录。顺序反了会让插件先命中自己的旧残留再被对账拦下。
  # 候选链单源在 KunDepContract.cmake（主/插件共用同一函数）。
  if(KUN_BUILD_ROLE STREQUAL "plugins" AND DEFINED FLOWENGINE_BUILD)
    kun_dep_lanelet2_candidates(_cands
      "${FLOW_ROOT}" "${CMAKE_BINARY_DIR}" "${FLOWENGINE_BUILD}")
  else()
    kun_dep_lanelet2_candidates(_cands
      "${FLOW_ROOT}" "${CMAKE_BINARY_DIR}" "")
  endif()
  foreach(_c IN LISTS _cands)
    kun_lanelet2_tree_ok("${_c}" _ll2_cand_ok)
    if(_ll2_cand_ok)
      set(${out_var} "${_c}" PARENT_SCOPE)
      return()
    elseif(EXISTS "${_c}")
      # 目录在但树不完整（半截 clone/残留）：明示跳过，不许静默当不存在，
      # 否则用户以为放了源码、真 ID 却悄悄关着。例外：third_party/lanelet2
      # 只有 README 占位（必需文件一个都没有）是仓库常态，不报噪音警告。
      kun_lanelet2_tree_missing("${_c}" _ll2_cand_missing)
      list(LENGTH _ll2_cand_missing _ll2_missing_n)
      list(LENGTH _KUN_LL2_REQUIRED_FILES _ll2_required_n)
      if(_ll2_missing_n LESS _ll2_required_n)
      string(REPLACE ";" ", " _ll2_cand_missing_str "${_ll2_cand_missing}")
        message(WARNING
          "Lanelet2 candidate '${_c}' exists but is incomplete "
          "(missing: ${_ll2_cand_missing_str}) — skipping it. Complete the "
          "checkout or remove the directory.")
      endif()
    endif()
  endforeach()
  set(${out_var} "" PARENT_SCOPE)
endfunction()

function(kun_add_lanelet2)
  if(TARGET kun_lanelet2_core)
    return()
  endif()
  # 主/插件对账记录：主侧落盘 kun_lanelet2_source.txt（enabled/source/rev/
  # dirty），插件侧读 FLOWENGINE_BUILD 下的记录对账。主 OFF 插件 ON（或反之）
  # = flowsim 真 ID 路径两边不一致，拦下明示，不许一侧静默降级。
  set(_ll2_is_plugins FALSE)
  if(KUN_BUILD_ROLE STREQUAL "plugins" AND DEFINED FLOWENGINE_BUILD)
    set(_ll2_is_plugins TRUE)
    set(_ll2_main_record "${FLOWENGINE_BUILD}/kun_lanelet2_source.txt")
  endif()
  kun_find_lanelet2_src(_LL2_SRC)

  # 插件侧先对账再 fetch：主构建 disabled 而插件要启用（显式 fetch 或已找到
  # 源码）时直接拦，省一次无谓克隆；记录缺失同样 fail-closed（与 flowcoro
  # 同口径，opt-out 同一变量）。
  if(_ll2_is_plugins)
    if(NOT EXISTS "${_ll2_main_record}")
      if(KUN_DEP_ALLOW_UNVERIFIED)
        message(WARNING
          "Lanelet2 consistency UNVERIFIED: main-build record "
          "${_ll2_main_record} not found and "
          "KUN_ALLOW_UNVERIFIED_DEPS=ON.")
      else()
        message(FATAL_ERROR
          "Lanelet2 consistency cannot be verified: main-build record "
          "${_ll2_main_record} not found (FLOWENGINE_BUILD points at the "
          "wrong directory, or the main build predates dependency "
          "records). Re-run the main project configure, pass "
          "-DFLOWENGINE_BUILD=<main build dir>, or pass "
          "-DKUN_ALLOW_UNVERIFIED_DEPS=ON for local plugin-only "
          "iteration.")
      endif()
    else()
      kun_dep_read_record("${_ll2_main_record}" _ll2_rec)
      if(NOT _ll2_rec_VALID OR _ll2_rec_ENABLED STREQUAL "")
        # 记录在但 schema/必需键/enabled 不可用：按记录缺失同口径
        # fail-closed，不许 enabled 读成空串就把 mismatch 检查跳过。
        if(KUN_DEP_ALLOW_UNVERIFIED)
          message(WARNING
            "Lanelet2 consistency UNVERIFIED: main-build record "
            "${_ll2_main_record} is not a valid schema=4 record with an "
            "enabled key, and KUN_ALLOW_UNVERIFIED_DEPS=ON.")
        else()
          message(FATAL_ERROR
            "Lanelet2 main-build record ${_ll2_main_record} is not a "
            "valid schema=4 record with an enabled key (missing/invalid: ${_ll2_rec_MISSING}), so enabled/source "
            "consistency cannot be verified. Re-run the main project "
            "configure to rewrite it, or pass "
            "-DKUN_ALLOW_UNVERIFIED_DEPS=ON for local plugin-only "
            "iteration.")
        endif()
      elseif(_ll2_rec_ENABLED STREQUAL "0" AND (_LL2_SRC OR FLOWENGINE_FETCH_LANELET2))
        message(FATAL_ERROR
          "Lanelet2 enabled mismatch: main build has the real-ID path "
          "DISABLED (record ${_ll2_main_record}) but plugins would ENABLE "
          "it (source='${_LL2_SRC}' FLOWENGINE_FETCH_LANELET2="
          "${FLOWENGINE_FETCH_LANELET2}). Re-configure the main build with "
          "Lanelet2 enabled the same way, or configure plugins without it "
          "(-DFLOWENGINE_FETCH_LANELET2=OFF and no explicit source).")
      endif()
    endif()
  endif()

  # 第三级兜底：显式开关下联网拉源码。默认 OFF —— configure 期联网是本仓库
  # 明令避免的失败形态（2026-10-22 三个 CI job 因 libeigen3-dev 漏装退到
  # 联网下载、网络一抖整片红，见 ci-eigen-gate）。
  # 手工 git 克隆不用 FetchContent_Populate：仓库能克隆但缺锁定 rev/树不
  # 完整时，FetchContent 的 git 错误会先行 fatal 且文案不可控；手工流程把
  # 「克隆失败/检不出锁定 rev/半截树」统一收口成同一条可行动 FATAL。
  if(NOT _LL2_SRC AND FLOWENGINE_FETCH_LANELET2)
    set(_ll2_dest "${CMAKE_BINARY_DIR}/_deps/lanelet2-src")
    message(STATUS "Lanelet2 source not local — fetching pinned rev ${KUN_LANELET2_PINNED_REV} (FLOWENGINE_FETCH_LANELET2=ON)")
    # 与契约同口径找 git（FindGit 注册表提示，见 kun_dep_find_git）：
    # 只查 PATH 在 MSYS2/Windows 上找不到 git，fetch 会误判失败。
    kun_dep_find_git(_KUN_GIT_LL2)
    set(_ll2_fetch_ok FALSE)
    if(_KUN_GIT_LL2)
      if(EXISTS "${_ll2_dest}")
        # 托管目录里的半截残留（上次克隆中断）：清掉重拉，不拿残留冒充。
        message(WARNING
          "Removing incomplete Lanelet2 residue at ${_ll2_dest} before re-fetch.")
        file(REMOVE_RECURSE "${_ll2_dest}")
      endif()
      execute_process(
        COMMAND ${_KUN_GIT_LL2} clone --quiet --depth 1
                "${KUN_LANELET2_GIT_REPOSITORY}" "${_ll2_dest}"
        RESULT_VARIABLE _ll2_clone_rc ERROR_VARIABLE _ll2_clone_err)
      if(_ll2_clone_rc EQUAL 0)
        execute_process(
          COMMAND ${_KUN_GIT_LL2} -C "${_ll2_dest}" fetch --quiet --depth 1
                  origin "${KUN_LANELET2_PINNED_REV}"
          RESULT_VARIABLE _ll2_fetch_rc ERROR_QUIET)
        if(_ll2_fetch_rc EQUAL 0)
          execute_process(
            COMMAND ${_KUN_GIT_LL2} -C "${_ll2_dest}" checkout --quiet
                    "${KUN_LANELET2_PINNED_REV}"
            RESULT_VARIABLE _ll2_co_rc ERROR_QUIET)
          if(_ll2_co_rc EQUAL 0)
            kun_lanelet2_tree_ok("${_ll2_dest}" _ll2_fetched_ok)
            if(_ll2_fetched_ok)
              set(_LL2_SRC "${_ll2_dest}")
              set(_ll2_fetch_ok TRUE)
            endif()
          endif()
        endif()
      endif()
    endif()
    if(NOT _ll2_fetch_ok)
      message(FATAL_ERROR
        "FLOWENGINE_FETCH_LANELET2=ON but no usable Lanelet2 source was "
        "obtained (repository '${KUN_LANELET2_GIT_REPOSITORY}', pinned rev "
        "${KUN_LANELET2_PINNED_REV}; clone/checkout/tree check failed). "
        "Check network/repository access and that the repository contains "
        "the pinned rev with a complete core+io+projection tree, or "
        "provide the source explicitly via -DKUN_LANELET2_SOURCE_DIR=<checkout> "
        "/ third_party/lanelet2, or turn the option off "
        "(-DFLOWENGINE_FETCH_LANELET2=OFF) to build without the real-ID path. "
        "A stale cache can also pin a deleted tree: delete CMakeCache.txt.")
    endif()
  endif()

  if(NOT _LL2_SRC)
    if(FLOWENGINE_FETCH_LANELET2)
      # 上面 fetch 分支失败已 FATAL；走到这里只剩逻辑兜底，保持同一文案口径。
      message(FATAL_ERROR
        "FLOWENGINE_FETCH_LANELET2=ON but no usable Lanelet2 source was "
        "obtained (pinned rev ${KUN_LANELET2_PINNED_REV}). Provide "
        "-DKUN_LANELET2_SOURCE_DIR=<checkout> or turn the option off.")
    endif()
    # 插件侧：主构建 ENABLED 而插件没找到源码 = 静默丢真 ID，拦下。
    if(_ll2_is_plugins AND EXISTS "${_ll2_main_record}")
      kun_dep_read_record("${_ll2_main_record}" _ll2_rec)
      if(_ll2_rec_ENABLED STREQUAL "1")
        message(FATAL_ERROR
          "Lanelet2 enabled mismatch: main build has the real-ID path "
          "ENABLED (source='${_ll2_rec_SOURCE}' rev=${_ll2_rec_REV}, record "
          "${_ll2_main_record}) but plugins found no usable Lanelet2 "
          "source. Pass -DKUN_LANELET2_SOURCE_DIR=${_ll2_rec_SOURCE} to "
          "the plugin configure, or re-configure the main build without "
          "Lanelet2.")
      endif()
    endif()
    message(WARNING
      "Lanelet2 source not found — flowsim real-ID path DISABLED "
      "(FLOWENGINE_FETCH_LANELET2=OFF, optional).\n"
      "  想启用：cmake -DFLOWENGINE_FETCH_LANELET2=ON ...（联网拉锁定 rev，需 libpugixml-dev + libgeographiclib-dev）\n"
      "  或把源码放到 third_party/lanelet2（须含 lanelet2_core + lanelet2_io + lanelet2_projection 头文件与源文件）\n"
      "  或显式指定 -DKUN_LANELET2_SOURCE_DIR=<Lanelet2 检出目录>")
    kun_dep_write_record("${CMAKE_BINARY_DIR}/kun_lanelet2_source.txt"
      "" "unknown" "unknown" "none" "${KUN_LANELET2_PINNED_REV}" "disabled" "0")
    set(KUN_HAS_LANELET2 OFF PARENT_SCOPE)
    return()
  endif()
  get_filename_component(_LL2_REAL "${_LL2_SRC}" REALPATH)
  kun_dep_git_state("${_LL2_REAL}" _LL2_REV _LL2_DIRTY _LL2_CONTENT)
  # 插件侧与主记录对账 source/rev/dirty/content（enabled 已在上面拦过）。
  # opt-out 且记录缺失/不可用时上面已 WARNING 明示，这里跳过对账；
  # 记录可用时 skew/内容变更照样 FATAL，opt-out 不放行已证偏斜。
  if(_ll2_is_plugins AND EXISTS "${_ll2_main_record}")
    kun_dep_read_record("${_ll2_main_record}" _ll2_rec2)
    if(_ll2_rec2_VALID)
      kun_dep_verify_against_record("Lanelet2" "${_ll2_main_record}"
        "${_LL2_REAL}" "${_LL2_REV}" "${_LL2_DIRTY}" "${_LL2_CONTENT}"
        "${KUN_LANELET2_PINNED_REV}")
    endif()
  endif()
  kun_dep_check_pin("Lanelet2" "${_LL2_REAL}" "${_LL2_REV}" "${_LL2_DIRTY}"
    "${KUN_LANELET2_PINNED_REV}" "${CMAKE_BINARY_DIR}/_deps")
  message(STATUS "Lanelet2 source: ${_LL2_REAL} rev=${_LL2_REV} dirty=${_LL2_DIRTY} pinned=${KUN_LANELET2_PINNED_REV} — flowsim real-ID path ENABLED")
  kun_dep_write_record("${CMAKE_BINARY_DIR}/kun_lanelet2_source.txt"
    "${_LL2_REAL}" "${_LL2_REV}" "${_LL2_DIRTY}" "${_LL2_CONTENT}"
    "${KUN_LANELET2_PINNED_REV}" "resolved" "1")
  set(KUN_HAS_LANELET2 ON PARENT_SCOPE)
  set(KUN_LANELET2_SRC "${_LL2_REAL}" PARENT_SCOPE)

  find_package(Boost REQUIRED COMPONENTS filesystem)
  find_package(Eigen3 3.3 QUIET NO_MODULE)
  find_library(PUGIXML_LIB pugixml)
  find_path(PUGIXML_INC pugixml.hpp)
  if(NOT PUGIXML_LIB OR NOT PUGIXML_INC)
    message(FATAL_ERROR "pugixml required for Lanelet2 io (apt: libpugixml-dev)")
  endif()
  find_library(GEOGRAPHICLIB_LIB GeographicLib Geographic)
  find_path(GEOGRAPHICLIB_INC GeographicLib/Config.h)
  if(NOT GEOGRAPHICLIB_LIB OR NOT GEOGRAPHICLIB_INC)
    message(FATAL_ERROR "GeographicLib required for Lanelet2 projection (apt: libgeographiclib-dev)")
  endif()

  set(_EIGEN_INC "")
  if(NOT TARGET Eigen3::Eigen)
    if(EXISTS "/usr/include/eigen3/Eigen/Core")
      set(_EIGEN_INC "/usr/include/eigen3")
    endif()
  endif()

  # ── core ──
  file(GLOB _LL2_CORE_SRC "${_LL2_SRC}/lanelet2_core/src/*.cpp")
  add_library(kun_lanelet2_core STATIC ${_LL2_CORE_SRC})
  target_include_directories(kun_lanelet2_core PUBLIC
    "${_LL2_SRC}/lanelet2_core/include"
  )
  if(_EIGEN_INC)
    target_include_directories(kun_lanelet2_core PUBLIC ${_EIGEN_INC})
  endif()
  if(TARGET Eigen3::Eigen)
    target_link_libraries(kun_lanelet2_core PUBLIC Eigen3::Eigen)
  endif()
  target_link_libraries(kun_lanelet2_core PUBLIC Boost::boost)
  target_compile_features(kun_lanelet2_core PUBLIC cxx_std_17)
  set_target_properties(kun_lanelet2_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

  # ── io (no Register* TUs — those live in kun_lanelet2_io_plugins) ──
  set(_LL2_IO_SRC
    ${_LL2_SRC}/lanelet2_io/src/Io.cpp
    ${_LL2_SRC}/lanelet2_io/src/OsmFile.cpp
    ${_LL2_SRC}/lanelet2_io/src/Factory.cpp
  )
  add_library(kun_lanelet2_io STATIC ${_LL2_IO_SRC})
  target_include_directories(kun_lanelet2_io PUBLIC
    "${_LL2_SRC}/lanelet2_io/include"
    ${PUGIXML_INC}
  )
  target_link_libraries(kun_lanelet2_io PUBLIC kun_lanelet2_core ${PUGIXML_LIB} Boost::boost Boost::filesystem)
  target_compile_features(kun_lanelet2_io PUBLIC cxx_std_17)
  set_target_properties(kun_lanelet2_io PROPERTIES POSITION_INDEPENDENT_CODE ON)

  # Handlers with file-scope RegisterParser/RegisterWriter — must be WHOLE_ARCHIVE
  # linked (see INTERFACE below) or the ".osm" extension never registers.
  set(_LL2_IO_PLUGIN_SRC
    ${_LL2_SRC}/lanelet2_io/src/OsmHandlerLoad.cpp
    ${_LL2_SRC}/lanelet2_io/src/OsmHandlerWrite.cpp
  )
  add_library(kun_lanelet2_io_plugins STATIC ${_LL2_IO_PLUGIN_SRC})
  target_link_libraries(kun_lanelet2_io_plugins PUBLIC kun_lanelet2_io)
  target_compile_features(kun_lanelet2_io_plugins PUBLIC cxx_std_17)
  set_target_properties(kun_lanelet2_io_plugins PROPERTIES POSITION_INDEPENDENT_CODE ON)

  # ── projection ──
  file(GLOB _LL2_PROJ_SRC "${_LL2_SRC}/lanelet2_projection/src/*.cpp")
  add_library(kun_lanelet2_projection STATIC ${_LL2_PROJ_SRC})
  target_include_directories(kun_lanelet2_projection PUBLIC
    "${_LL2_SRC}/lanelet2_projection/include"
    ${GEOGRAPHICLIB_INC}
  )
  target_link_libraries(kun_lanelet2_projection PUBLIC kun_lanelet2_io ${GEOGRAPHICLIB_LIB})
  target_compile_features(kun_lanelet2_projection PUBLIC cxx_std_17)
  set_target_properties(kun_lanelet2_projection PROPERTIES POSITION_INDEPENDENT_CODE ON)

  # Convenience INTERFACE: Prefer A subset (core/io/projection + osm plugins).
  # Plugins linked WHOLE_ARCHIVE only here (not via projection) to avoid CMake
  # "feature already occurred" errors while keeping RegisterParser ctors.
  add_library(kun_lanelet2 INTERFACE)
  target_link_libraries(kun_lanelet2 INTERFACE
    kun_lanelet2_core
    kun_lanelet2_io
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,kun_lanelet2_io_plugins>"
    kun_lanelet2_projection)
  target_compile_definitions(kun_lanelet2 INTERFACE KUN_HAS_LANELET2=1)
endfunction()
