# cmake/KunDepContract.cmake — 构建依赖契约（⑰ 模块 R2/R3）
#
# 主工程与插件子项目（modules/adas_nodes）是两次独立 configure，依赖来源
# 必须在两次之间可对账，否则「主编 A 版 flowcoro、插件编 B 版」这类 ABI
# 偏斜只能靠人肉看日志。契约三件套：
#   1. 记录文件：主 configure 把实际选用的依赖来源落盘到
#      <主构建目录>/kun_<dep>_source.txt（key=value：source/rev/dirty/
#      pinned/origin，Lanelet2 另有 enabled）。记录绑内容不只绑路径：
#      同一路径在两次 configure 之间被 pull/改脏，rev/dirty 对不上即拦。
#   2. pin 校验：实际 rev ≠ 锁定 rev 或工作树 dirty → WARNING 明示
#      「未用锁定版」；KUN_STRICT_DEPS=ON（CI/发布）时升 FATAL。
#   3. 记录缺失 fail-closed：插件找不到主构建记录（老主构建未重新
#      configure，或 FLOWENGINE_BUILD 指错目录）→ FATAL，不许 WARNING
#      放行装作校验过。确需跳过（如只编插件做本地联调）显式传
#      -DKUN_ALLOW_UNVERIFIED_FLOWCORO=ON，WARNING 明示未校验。
#
# 本文件被主 CMakeLists、插件 CMakeLists、Lanelet2Standalone.cmake 共用，
# include 幂等。锁定 rev 单源定义在此，主/插件不许各写一份。

if(KUN_DEP_CONTRACT_INCLUDED)
  return()
endif()
set(KUN_DEP_CONTRACT_INCLUDED TRUE)

option(KUN_STRICT_DEPS
  "Require every pinned dependency to match its pinned rev with a clean tree (CI/release)" OFF)
option(KUN_ALLOW_UNVERIFIED_FLOWCORO
  "Allow plugin configure without main-build dependency records (skips source/rev consistency checks, loudly)" OFF)

# 锁版本单源：flowcoro 为 2026-12-18 基线实际拉取的 main rev（ls-remote
# 核实与远端 main 一致）；Lanelet2 为此前实际拉取并本地验证过的 master rev
# （GitHub API 核实可达，2026-12-18）。不锁分支名 —— 上游一推新提交，
# 干净构建就静默换版，红绿不可复现。
set(KUN_FLOWCORO_PINNED_REV "aaac885e673e01b6f21037a47930ef744668d26b")
set(KUN_LANELET2_PINNED_REV "de0b1789fa2c8966815dd6f99eeb1d09825f0111")

# kun_dep_git_state(<dir> <out_rev> <out_dirty>)
# rev = HEAD 的完整 SHA，非 git 检出为 "unknown"；dirty = 0/1，非 git 为
# "unknown"。dirty 只看已跟踪文件改动与未跟踪文件（porcelain 全量）：
# 依赖树里多一个未跟踪头文件同样改变编译输入，按 dirty 算。
function(kun_dep_git_state dir out_rev out_dirty)
  set(_rev "unknown")
  set(_dirty "unknown")
  find_program(_KUN_DEP_GIT git)
  if(_KUN_DEP_GIT AND EXISTS "${dir}/.git")
    execute_process(
      COMMAND ${_KUN_DEP_GIT} -C "${dir}" rev-parse HEAD
      OUTPUT_VARIABLE _rev_out OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _rc ERROR_QUIET)
    if(_rc EQUAL 0 AND _rev_out)
      set(_rev "${_rev_out}")
      execute_process(
        COMMAND ${_KUN_DEP_GIT} -C "${dir}" status --porcelain
        OUTPUT_VARIABLE _porcelain OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _rc2 ERROR_QUIET)
      if(_rc2 EQUAL 0)
        if(_porcelain)
          set(_dirty "1")
        else()
          set(_dirty "0")
        endif()
      endif()
    endif()
  endif()
  set(${out_rev} "${_rev}" PARENT_SCOPE)
  set(${out_dirty} "${_dirty}" PARENT_SCOPE)
endfunction()

# kun_dep_write_record(<path> <source> <rev> <dirty> <pinned> <origin> [enabled])
# enabled 仅可选依赖（Lanelet2）传 0/1；必填依赖不传则不写该键。
function(kun_dep_write_record path source rev dirty pinned origin)
  if(KUN_STRICT_DEPS)
    set(_strict "1")
  else()
    set(_strict "0")
  endif()
  set(_content
    "source=${source}\nrev=${rev}\ndirty=${dirty}\npinned=${pinned}\norigin=${origin}\nstrict=${_strict}\n")
  if(ARGC GREATER 6)
    string(APPEND _content "enabled=${ARGV6}\n")
  endif()
  file(WRITE "${path}" "${_content}")
endfunction()

# kun_dep_read_record(<path> <prefix>)
# 解析 key=value 记录到 <prefix>_SOURCE/_REV/_DIRTY/_PINNED/_ORIGIN/_STRICT/
# _ENABLED（缺键为空串）。R2 的旧格式（单行纯路径）解析出 _SOURCE 为空、
# _LEGACY=1 —— 调用方按「记录不可用」处理，不许把旧记录当校验通过。
function(kun_dep_read_record path prefix)
  foreach(_k SOURCE REV DIRTY PINNED ORIGIN STRICT ENABLED)
    set(${prefix}_${_k} "" PARENT_SCOPE)
  endforeach()
  set(${prefix}_LEGACY "0" PARENT_SCOPE)
  file(STRINGS "${path}" _lines)
  set(_saw_kv FALSE)
  foreach(_line IN LISTS _lines)
    if(_line MATCHES "^([a-z]+)=(.*)$")
      set(_saw_kv TRUE)
      string(TOUPPER "${CMAKE_MATCH_1}" _key)
      set(${prefix}_${_key} "${CMAKE_MATCH_2}" PARENT_SCOPE)
    endif()
  endforeach()
  if(NOT _saw_kv)
    set(${prefix}_LEGACY "1" PARENT_SCOPE)
  endif()
endfunction()

# kun_dep_check_pin(<name> <source> <rev> <dirty> <pinned> <managed_deps_dir>)
# 实际来源未用锁定版（rev 不符 / dirty / rev 不可知）→ WARNING 明示；
# KUN_STRICT_DEPS=ON → FATAL。来源位于 managed_deps_dir（本构建目录
# _deps 的 FetchContent/克隆残留）且与 pin 不符时，额外提示清理重拉 ——
# 残留树顶替 pin 是最常见的「锁了却没锁住」形态。
function(kun_dep_check_pin name source rev dirty pinned managed_deps_dir)
  set(_problems "")
  if(NOT rev STREQUAL pinned)
    list(APPEND _problems "rev=${rev} != pinned=${pinned}")
  endif()
  if(NOT dirty STREQUAL "0")
    list(APPEND _problems "working tree dirty=${dirty} (0=clean required)")
  endif()
  if(NOT _problems)
    return()
  endif()
  string(REPLACE ";" "; " _problems_str "${_problems}")
  set(_hint "")
  if(managed_deps_dir AND source MATCHES "^${managed_deps_dir}/")
    set(_hint
      "\n  This source is a leftover under ${managed_deps_dir} that no longer "
      "matches the pin — delete it and re-configure to re-fetch the pinned "
      "rev instead of silently building against the residue.")
  endif()
  if(KUN_STRICT_DEPS)
    message(FATAL_ERROR
      "${name} does not match its pinned rev under KUN_STRICT_DEPS=ON: "
      "source=${source} ${_problems_str}.${_hint}\n"
      "  Use the pinned rev with a clean tree, or drop KUN_STRICT_DEPS for "
      "local development against a sibling checkout.")
  else()
    message(WARNING
      "${name} is NOT using the pinned rev: source=${source} "
      "${_problems_str}. Builds are not reproducible against the pin until "
      "this matches (KUN_STRICT_DEPS=ON makes this fatal).${_hint}")
  endif()
endfunction()

# kun_dep_verify_against_record(<name> <record_path> <source> <rev> <dirty>)
# 插件侧对账：记录缺失/旧格式 → FATAL（KUN_ALLOW_UNVERIFIED_FLOWCORO=ON
# 时 WARNING 明示未校验并放行）；source 不一致 → FATAL 报 skew；同路径
# rev/dirty 与记录不一致（两次 configure 之间被 pull/改脏）→ FATAL。
# 记录 rev=unknown（主构建用了非 git 树）时内容无法绑定 → WARNING 明示，
# strict 下 FATAL（pin 校验另行也会拦）。
function(kun_dep_verify_against_record name record_path source rev dirty)
  if(NOT EXISTS "${record_path}")
    if(KUN_ALLOW_UNVERIFIED_FLOWCORO)
      message(WARNING
        "${name} consistency UNVERIFIED: main-build record ${record_path} "
        "not found and KUN_ALLOW_UNVERIFIED_FLOWCORO=ON. Plugins selected "
        "'${source}' rev=${rev} dirty=${dirty} with no proof the main build "
        "used the same tree. Do not ship .so built this way.")
      return()
    endif()
    message(FATAL_ERROR
      "${name} consistency cannot be verified: main-build record "
      "${record_path} not found. Either FLOWENGINE_BUILD points at the "
      "wrong directory, or the main build was configured before dependency "
      "records existed. Fix: re-run the main project configure (it writes "
      "the record), pass -DFLOWENGINE_BUILD=<main build dir>, or — local "
      "plugin-only iteration only — pass "
      "-DKUN_ALLOW_UNVERIFIED_FLOWCORO=ON to proceed unverified.")
  endif()
  kun_dep_read_record("${record_path}" _rec)
  if(_rec_LEGACY OR NOT _rec_SOURCE)
    if(KUN_ALLOW_UNVERIFIED_FLOWCORO)
      message(WARNING
        "${name} consistency UNVERIFIED: main-build record ${record_path} "
        "is in the legacy path-only format (no rev/dirty binding) and "
        "KUN_ALLOW_UNVERIFIED_FLOWCORO=ON. Re-configure the main build to "
        "write a content-bound record.")
      return()
    endif()
    message(FATAL_ERROR
      "${name} main-build record ${record_path} is in the legacy path-only "
      "format without rev/dirty binding, so content consistency cannot be "
      "verified. Re-run the main project configure to rewrite it, or pass "
      "-DKUN_ALLOW_UNVERIFIED_FLOWCORO=ON for local plugin-only iteration.")
  endif()
  get_filename_component(_rec_real "${_rec_SOURCE}" REALPATH)
  get_filename_component(_src_real "${source}" REALPATH)
  if(NOT _src_real STREQUAL _rec_real)
    message(FATAL_ERROR
      "${name} source skew: plugins selected '${_src_real}' rev=${rev} but "
      "the main build used '${_rec_real}' rev=${_rec_REV} (recorded in "
      "${record_path}). Building plugins against a different ${name} than "
      "libflowengine_core risks silent ABI skew. Fix: point the plugin "
      "configure at the main build's source, or reconfigure the main build "
      "with the ${name} you want both sides to use.")
  endif()
  if(_rec_REV STREQUAL "unknown" OR rev STREQUAL "unknown")
    if(KUN_STRICT_DEPS)
      message(FATAL_ERROR
        "${name} content cannot be bound under KUN_STRICT_DEPS=ON: "
        "source=${_src_real} recorded rev=${_rec_REV} actual rev=${rev} "
        "(non-git tree). Strict builds require a git checkout at the "
        "pinned rev.")
    endif()
    message(WARNING
      "${name} source path matches the main build (${_src_real}) but rev "
      "cannot be bound (recorded rev=${_rec_REV}, actual rev=${rev}; "
      "non-git tree) — content changes between configures would go "
      "undetected.")
    return()
  endif()
  if(NOT rev STREQUAL _rec_REV OR NOT dirty STREQUAL _rec_DIRTY)
    message(FATAL_ERROR
      "${name} content changed since the main build configured: "
      "source=${_src_real} recorded rev=${_rec_REV} dirty=${_rec_DIRTY} "
      "but actual rev=${rev} dirty=${dirty} (record ${record_path}). The "
      "tree was pulled or dirtied between the two configures, so plugins "
      "would compile against different ${name} content than "
      "libflowengine_core. Fix: re-configure (and rebuild) the main "
      "project against the current tree, then re-configure plugins.")
  endif()
  if(_rec_STRICT STREQUAL "1" AND NOT KUN_STRICT_DEPS)
    message(WARNING
      "Main build was configured with KUN_STRICT_DEPS=ON but this plugin "
      "configure is not — pin enforcement is not propagated. Pass "
      "-DKUN_STRICT_DEPS=ON here too (CI/release).")
  endif()
  message(STATUS
    "${name} source verified vs main build: ${_src_real} rev=${rev} dirty=${dirty}")
endfunction()
