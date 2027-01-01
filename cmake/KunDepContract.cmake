# cmake/KunDepContract.cmake — 构建依赖契约（⑰ 模块 R2–R9）
#
# 主工程与插件子项目（modules/adas_nodes）是两次独立 configure，依赖来源
# 必须在两次之间可对账，否则「主编 A 版 flowcoro、插件编 B 版」这类 ABI
# 偏斜只能靠人肉看日志。契约三件套：
#   1. 记录文件：主 configure 把实际选用的依赖来源落盘到
#      <主构建目录>/kun_<dep>_source.txt（schema=4 的 key=value：
#      source/rev/dirty/content/pinned/origin/strict，Lanelet2 另有
#      enabled），原子写（临时文件 + rename），读侧校验 schema 与必需键。
#      记录绑内容不只绑路径：content 是工作树内容哈希（见
#      kun_dep_git_state），同一路径在两次 configure 之间被 pull/改脏/
#      增删编译输入，rev/dirty/content 任一对不上即拦。
#   2. pin 校验：实际 rev ≠ 锁定 rev 或工作树 dirty → WARNING 明示
#      「未用锁定版」；KUN_STRICT_DEPS=ON（CI/发布）时升 FATAL。CI 的
#      主/插件 configure 一律传 strict（ci.yml），build.sh 经环境变量
#      KUN_STRICT_DEPS 转发；windows-ipc.yml 同样传 strict，
#      scripts/deploy.sh 发布路径默认 strict（env 可显式覆盖），
#      demo/ci_sanitizers/longevity/perf/launcher_smoke 等脚本经
#      KUN_STRICT_DEPS 环境变量转发（本地默认不 strict）；全部
#      workflow 顶层 env 设 KUN_STRICT_DEPS=ON，demo/evaluator 等
#      间接链脚本在 CI 里拿到环境变量即两边同口径，不靠
#      CMakeCache 残留（gate 静态断言 env 在场且无 OFF 覆盖）。
#      R8 根治 scanner 打地鼠：静态扫描再全也枚举不完 shell/CMake 的
#      语义等价形态（-U 通配清 cache、引号包裹的 -D 覆盖、toolchain
#      FORCE 覆盖、env 行尾注释 OFF——R7 双席亲跑四形态全假过），
#      所以 configure 期做 env/cache 对账：环境变量 KUN_STRICT_DEPS
#      在场时必须与 cache 里的实际值同真同假，否则 FATAL。CI 顶层
#      env=ON、脚本经 env 转发、deploy 默认 export ON，全部 sanctioned
#      路径 env 都在场；任何形态把 cache 里的 strict 清掉/覆盖掉，
#      都在 configure 当场被对账拦下，不依赖扫描器认不认那个形态。
#      env 未设（本地默认）不做断言，口径不变；env 为空串/纯空白
#      与未设同口径（R9：strip 后为空按未设，不误报非布尔）。
#      R9 封对账意图擦除：preset 的 toolchainFile（或 -DCMAKE_TOOLCHAIN_FILE
#      / CMAKE_PROJECT_INCLUDE）能在本文件 include 之前 set(ENV{...} "")
#      擦掉 env 意图再 FORCE 覆盖 cache，对账看 env 已空便跳过（R8
#      可靠性席亲跑 preset 形态 rc=0 strict=OFF）。故非 allowlist
#      toolchain / project-include 在此直接 FATAL，确需自定义 toolchain
#      显式 -DKUN_ALLOW_CUSTOM_TOOLCHAIN=ON（其内容不许动
#      KUN_STRICT_DEPS 仍靠 gate 扫 presets/scripts 纵深）。
#      威胁模型明说（R11 架构 G1）：守卫是事后检测——toolchain 在
#      project() 期先于本契约执行，恶意 toolchain 可擦 env、FORCE
#      strict OFF 再把 opt-in FORCE 写进 cache 自证清白，契约层
#      看到 opt-in 只 WARNING 放行，自设 opt-in 不可 grep。本守卫
#      防的是意外漂移与 committed 形态（preset/workflow/scripts
#      里藏 opt-in/toolchain 靠 gate 静态扫描封，gate 是 committed
#      面权威），不防已执行的恶意 toolchain 本身。
#      R10 身份绑定：allowlist 不再只验路径后缀（仓外同名
#      .../cmake/mingw-w64-x86_64.cmake 曾照样放行擦 env，双席亲跑
#      实锤），REALPATH 后必须与本契约同目录的仓内 mingw toolchain
#      真实路径相等才放行；opt-in 本身进 gate 禁止清单（preset
#      include 外部文件、workflow、scripts 都不许出现），且 opt-in
#      在场时每次 configure WARNING 明示（进 cache 后持续放行，
#      与 unverified opt-out 同口径，不静默）。
#      Eigen/cJSON（R9 第二块第一刀）：系统版此前任意版本静默优先、
#      主/插件各选各的。现版本单源钉死（Eigen 3.4.0 / cJSON 1.7.17，
#      与 FetchContent/下载口径一致），实际版本从头文件宏解析，
#      不符 WARNING、strict FATAL；主 configure 落
#      kun_<dep>_source.txt 版本记录（source/version/origin），插件
#      对账 source+version，偏斜 FATAL、记录缺失 fail-closed
#      （opt-out 同 flowcoro 口径）。
#   3. 记录缺失 fail-closed：插件找不到主构建记录（老主构建未重新
#      configure，或 FLOWENGINE_BUILD 指错目录）→ FATAL，不许 WARNING
#      放行装作校验过。确需跳过（如只编插件做本地联调）显式传
#      -DKUN_ALLOW_UNVERIFIED_DEPS=ON，WARNING 明示未校验；opt-out 只
#      放行「无记录/记录不可用」，来源偏斜与内容变更照样 FATAL。
#      旧名 KUN_ALLOW_UNVERIFIED_FLOWCORO 兼容保留（传了会 WARNING 提示
#      改名）；全部 workflow/build.sh/deploy.sh 出现任一 opt-out 名
#      由负例 gate 拦下 —— CI 不许未校验构建，脚本不许转发成默认。
#
# 绑定窗口明说（TOCTOU）：content 对账发生在主/插件两次 configure
# 之间，记录是「configure 期选定的来源」，不是「构建成功」的证明；
# 插件 configure 之后、编译之前树再变，本契约不做 build-time 复检，
# .so 可能编进新内容。本地联调改依赖后须重跑两次 configure（或至少
# 插件 configure 让对账重新发生），别把 content 当全程不变式。
# opt-out 同理：-DKUN_ALLOW_UNVERIFIED_DEPS=ON 一次进 CMakeCache 后
# 该构建目录每次 configure 都放行（每次 WARNING 明示），清 cache 或
# 传 =OFF 才解除。
#
# 威胁模型明说：记录是构建目录里的明文，防的是意外偏斜/漂移（选错树、
# 两次 configure 之间树变了），不防伪造 —— 同用户进程改记录文件或伪造
# 一棵同 rev 的树不在防御面内，别把这套契约当签名/认证用。
#
# 候选链单源：flowcoro/Lanelet2 的自动候选顺序与完整树判据只在本文件
# 定义（kun_dep_flowcoro_candidates / kun_dep_lanelet2_candidates /
# kun_dep_flowcoro_tree_ok），主/插件共用同一函数，不许各写一份 ——
# R1 的偏斜正是两边候选链不一致长出来的。
#
# 本文件被主 CMakeLists、插件 CMakeLists、Lanelet2Standalone.cmake 共用，
# include 幂等。锁定 rev 单源定义在此，主/插件不许各写一份。

if(KUN_DEP_CONTRACT_INCLUDED)
  return()
endif()
set(KUN_DEP_CONTRACT_INCLUDED TRUE)

option(KUN_STRICT_DEPS
  "Require every pinned dependency to match its pinned rev with a clean tree (CI/release)" OFF)
option(KUN_ALLOW_UNVERIFIED_DEPS
  "Allow plugin configure without main-build dependency records (skips source/rev/content consistency checks, loudly)" OFF)

# env/cache 对账（R8，见文件头）：env 在场即意图，cache 是实际。
# -U 通配、-C、toolchain FORCE、引号 -D 覆盖等形态无论 scanner
# 认不认，最终都表现为 cache 值与 env 意图不一致，在这里 FATAL。
set(_kun_strict_env "")
if(DEFINED ENV{KUN_STRICT_DEPS})
  string(STRIP "$ENV{KUN_STRICT_DEPS}" _kun_strict_env)
  string(TOUPPER "${_kun_strict_env}" _kun_strict_env)
endif()
if(_kun_strict_env)
  if(_kun_strict_env MATCHES "^(ON|TRUE|YES|Y|1)$")
    if(NOT KUN_STRICT_DEPS)
      message(FATAL_ERROR
        "KUN_STRICT_DEPS environment intent is ON but the CMake cache "
        "value is OFF ('${KUN_STRICT_DEPS}'). Something cleared or "
        "overrode strict during configure (-U glob, -C cache script, "
        "toolchain FORCE, or a quoted -D override are the known forms). "
        "Refusing to configure unstrict under a strict environment: "
        "remove the override, or unset KUN_STRICT_DEPS for local "
        "development.")
    endif()
  elseif(_kun_strict_env MATCHES "^(OFF|FALSE|NO|N|0|IGNORE|NOTFOUND)$"
         OR _kun_strict_env MATCHES "-NOTFOUND$")
    if(KUN_STRICT_DEPS)
      message(FATAL_ERROR
        "KUN_STRICT_DEPS environment intent is OFF but the CMake cache "
        "value is ON (stale cache from a previous strict configure). "
        "Pass -DKUN_STRICT_DEPS=OFF explicitly or delete CMakeCache.txt "
        "so intent and cache agree; refusing to guess which one wins.")
    endif()
  else()
    message(FATAL_ERROR
      "KUN_STRICT_DEPS environment value '${_kun_strict_env}' is not a "
      "recognised boolean (ON/OFF). Fix the environment instead of "
      "letting it silently mean non-strict.")
  endif()
  unset(_kun_strict_env)
endif()

# CI 证明（R51）：env/cache 对账只在 env 意图在场时生效——workflow
# 里任何 scanner 漏网的拼写组合只要把 env 与 cache 一起关掉
# （$GITHUB_ENV 写 OFF、step env 覆盖等），对账就双双沉默、strict
# 静默 OFF。scanner 拼写枚举 50 轮证明不可完备，根治层改判据：
# CI runner 信号在场（GITHUB_ACTIONS/GITHUB_WORKFLOW/RUNNER_OS/CI/
# GITHUB_RUN_ID/RUNNER_NAME/GITLAB_CI/JENKINS_URL/BUILDKITE 任一
# 为真）即证明这是 CI configure，strict 必须 ON，与 env 意图
# 无关；本地无信号照旧默认 OFF（docs 契约节「CI strict 证明」）。
# 信号全擦时这里无信号可判，靠信号集扩大（擦除成本）+ gate
# case20 扫擦除拼写（引号 YAML 键、env -u、unset --、export -n、
# SetEnvironmentVariable、os.environ.pop 等）纵深封口。
if(NOT KUN_STRICT_DEPS)
  set(_kun_ci_signal "")
  foreach(_kun_sig GITHUB_ACTIONS GITHUB_WORKFLOW RUNNER_OS CI
          GITHUB_RUN_ID RUNNER_NAME GITLAB_CI JENKINS_URL BUILDKITE)
    if(DEFINED ENV{${_kun_sig}})
      string(STRIP "$ENV{${_kun_sig}}" _kun_sig_val)
      string(TOUPPER "${_kun_sig_val}" _kun_sig_val)
      if(_kun_sig_val AND NOT _kun_sig_val MATCHES "^(OFF|FALSE|NO|N|0)$")
        set(_kun_ci_signal "${_kun_sig}=${_kun_sig_val}")
        break()
      endif()
    endif()
  endforeach()
  if(_kun_ci_signal)
    message(FATAL_ERROR
      "CI attestation failed: runner signal ${_kun_ci_signal} is present "
      "but KUN_STRICT_DEPS is OFF (docs contract section "
      "「CI strict 证明」: docs/EVALUATOR_CONTRACT.md"
      "#ci-strict-attestation). CI/release configure must run strict; "
      "a workflow step that clears strict (env override, $GITHUB_ENV "
      "write, -U glob, cache script, or any spelling the static scanner "
      "does not recognise; docs/EVALUATOR_CONTRACT.md"
      "#strict-off-spelling) must not silently unstrict the build. "
      "Fix: pass -DKUN_STRICT_DEPS=ON in CI. Strict OFF is only for "
      "local development with no CI runner signal present "
      "(docs/EVALUATOR_CONTRACT.md#local-off-boundary); do not erase "
      "runner signals to bypass this check.")
  endif()
  unset(_kun_ci_signal)
endif()


# toolchain / project-include 守卫（R9，见文件头）：这两类文件在
# project() 期、本契约 include 之前执行，能擦 env 意图 + FORCE 覆盖
# cache，是 env/cache 对账的盲区。只放行仓内已知 mingw toolchain
# （R10：REALPATH 身份相等，不是路径后缀同名）；其余一律 FATAL，
# 自定义 toolchain 须显式 opt-in 且每次 WARNING 明示。
option(KUN_ALLOW_CUSTOM_TOOLCHAIN
  "Allow a non-allowlisted CMAKE_TOOLCHAIN_FILE / CMAKE_PROJECT_INCLUDE (can override KUN_STRICT_DEPS before the contract runs)" OFF)
if(KUN_ALLOW_CUSTOM_TOOLCHAIN)
  message(WARNING
    "KUN_ALLOW_CUSTOM_TOOLCHAIN=ON: toolchain/project-include guard "
    "is OFF for this build directory (the opt-in persists in "
    "CMakeCache.txt; pass -DKUN_ALLOW_CUSTOM_TOOLCHAIN=OFF or delete "
    "the cache to re-arm). A custom toolchain runs before the "
    "dependency contract and can erase the KUN_STRICT_DEPS "
    "environment intent; CI/presets/scripts must never set this "
    "(gate-enforced).")
endif()
if(NOT KUN_ALLOW_CUSTOM_TOOLCHAIN)
  if(CMAKE_TOOLCHAIN_FILE)
    # 身份绑定：候选是本契约同目录的仓内文件（主工程/插件/Lanelet2
    # 三处 include 的都是 <repo>/cmake/KunDepContract.cmake，
    # CMAKE_CURRENT_LIST_DIR 即仓内 cmake/）。给定路径按 CMake 自身
    # 口径绝对化（相对路径相对顶层 source dir 解析，实测
    # CMAKE_TOOLCHAIN_FILE 变量已被 CMake 绝对化、cache 里保留
    # 原样）再 REALPATH（解符号链接与 ..），与候选真实路径相等
    # 才算仓内文件；仓外同名后缀、拷贝、硬链接都不放行。只用
    # source 口径不用 binary/cwd：多口径任一命中会让「实际加载的
    # 是 A、按另一口径算成仓内 B」蒙混过关。
    get_filename_component(_kun_tc_allow
      "${CMAKE_CURRENT_LIST_DIR}/mingw-w64-x86_64.cmake" REALPATH)
    get_filename_component(_kun_tc_abs "${CMAKE_TOOLCHAIN_FILE}"
      ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    get_filename_component(_kun_tc_real "${_kun_tc_abs}" REALPATH)
    string(REPLACE "\\" "/" _kun_tc_real "${_kun_tc_real}")
    string(REPLACE "\\" "/" _kun_tc_allow_cmp "${_kun_tc_allow}")
    if(CMAKE_HOST_WIN32)
      # 只认宿主文件系统：Windows 宿主大小写不敏感，路径大小写
      # 不同（或 8.3 短名展开后）仍是同一仓内文件，大小写敏感
      # 比较会误拒真文件、逼用户走 opt-in 反关守卫（R11 架构
      # G3）。目标 WIN32 不算——Linux 宿主 mingw 交叉（CI
      # build-windows-mingw 正是此形态）文件系统大小写敏感，
      # 大小写变体路径是另一个 distinct 文件，TOLOWER 会把仓外
      # 变体文件误认 allowlist（R12 架构 H1 亲跑实锤）。
      string(TOLOWER "${_kun_tc_real}" _kun_tc_real)
      string(TOLOWER "${_kun_tc_allow_cmp}" _kun_tc_allow_cmp)
    endif()
    set(_kun_tc_ok FALSE)
    if(_kun_tc_real STREQUAL _kun_tc_allow_cmp)
      set(_kun_tc_ok TRUE)
    endif()
    if(NOT _kun_tc_ok)
      message(FATAL_ERROR
        "Non-allowlisted CMAKE_TOOLCHAIN_FILE '${CMAKE_TOOLCHAIN_FILE}' "
        "refused: a toolchain file runs before the dependency contract "
        "and can erase the KUN_STRICT_DEPS environment intent and "
        "FORCE-override the cache (preset toolchainFile form). Only "
        "the in-tree cmake/mingw-w64-x86_64.cmake itself is "
        "allowlisted (real-path identity, not a same-named file "
        "elsewhere). Use it, or pass "
        "-DKUN_ALLOW_CUSTOM_TOOLCHAIN=ON as an explicit "
        "command-line choice for a custom toolchain that does not "
        "touch KUN_STRICT_DEPS.")
    endif()
    unset(_kun_tc_allow)
    unset(_kun_tc_allow_cmp)
    unset(_kun_tc_abs)
    unset(_kun_tc_real)
    unset(_kun_tc_ok)
    unset(_kun_tc_abs)
    unset(_kun_tc_real)
    unset(_kun_tc_allow_cmp)
  endif()
  foreach(_kun_inc_var CMAKE_PROJECT_INCLUDE
      CMAKE_PROJECT_TOP_LEVEL_INCLUDES CMAKE_PROJECT_INCLUDE_BEFORE)
    if(${_kun_inc_var})
      message(FATAL_ERROR
        "${_kun_inc_var}='${${_kun_inc_var}}' refused: project-include "
        "files run before the dependency contract and can erase the "
        "KUN_STRICT_DEPS environment intent and FORCE-override the "
        "cache. Remove it, or pass -DKUN_ALLOW_CUSTOM_TOOLCHAIN=ON as "
        "an explicit, greppable choice.")
    endif()
  endforeach()
  unset(_kun_inc_var)
endif()

# 旧名兼容：R3 的 KUN_ALLOW_UNVERIFIED_FLOWCORO 改名为
# KUN_ALLOW_UNVERIFIED_DEPS（放行口实际覆盖 flowcoro+Lanelet2 全部依赖
# 记录，旧名误导）。旧名传 ON 仍生效但 WARNING 提示改名，不静默 breaking。
set(KUN_DEP_ALLOW_UNVERIFIED FALSE)
if(KUN_ALLOW_UNVERIFIED_DEPS)
  set(KUN_DEP_ALLOW_UNVERIFIED TRUE)
endif()
if(DEFINED KUN_ALLOW_UNVERIFIED_FLOWCORO AND KUN_ALLOW_UNVERIFIED_FLOWCORO)
  set(KUN_DEP_ALLOW_UNVERIFIED TRUE)
  message(WARNING
    "KUN_ALLOW_UNVERIFIED_FLOWCORO is deprecated; use "
    "KUN_ALLOW_UNVERIFIED_DEPS (the opt-out covers all dependency "
    "records, not just flowcoro). The old name still works for now.")
endif()

# 锁版本单源：flowcoro 为 2026-12-22 新 main rev（PR #31 合并，CI 五 job
# 全绿；带来 periodic_tick 绝对网格/idle_wait_hint/JitterRecorder 与
# Windows timeBeginPeriod 修复，Kun 周期节点已迁移 NodePeriodic）；
# Lanelet2 为此前实际拉取并本地验证过的 master rev
# （GitHub API 核实可达，2026-12-18）。不锁分支名 —— 上游一推新提交，
# 干净构建就静默换版，红绿不可复现。
set(KUN_FLOWCORO_PINNED_REV "86ac4b37e07e969dbf931f3f93a8da9bdc3754b2")
set(KUN_LANELET2_PINNED_REV "de0b1789fa2c8966815dd6f99eeb1d09825f0111")


# Eigen/cJSON 版本单源（R9）：与下载/FetchContent 口径一致。系统包
# 版本不符时 WARNING、strict FATAL —— CI ubuntu-24.04 的
# libeigen3-dev=3.4.0 / libcjson-dev=1.7.17 与钉版一致。
set(KUN_EIGEN_PINNED_VERSION "3.4.0")
set(KUN_CJSON_PINNED_VERSION "1.7.17")
# zstd（波4 ⑧ 合入对齐）：可选依赖——缺席时 MCAP zstd chunk 显式
# 点名拒绝（FLOWENGINE_REQUIRE_ZSTD=ON 才 configure 失败），不像
# Eigen/cJSON 有 vendored/FetchContent 兜底。找到时版本口径与
# Eigen/cJSON 一致：钉版 1.5.5（ubuntu-24.04 libzstd-dev 同版），
# 不符 WARNING、KUN_STRICT_DEPS=ON 时 FATAL。zstd 只进主构建
# flowengine_core PRIVATE，插件构建不单独选版，故不写版本记录。
set(KUN_ZSTD_PINNED_VERSION "1.5.5")
set(KUN_CJSON_PINNED_REV "87d8f0961a01bf09bef98ff89bae9fdec42181ee")

# kun_dep_parse_eigen_version(<include_dir> <out>)：从
# Eigen/src/Core/util/Macros.h 解析 x.y.z，解析不到 out=unknown。
function(kun_dep_parse_eigen_version dir out)
  set(${out} "unknown" PARENT_SCOPE)
  set(_macros "${dir}/Eigen/src/Core/util/Macros.h")
  if(EXISTS "${_macros}")
    file(STRINGS "${_macros}" _lines
      REGEX "^#define EIGEN_(WORLD|MAJOR|MINOR)_VERSION ")
    set(_v "")
    foreach(_ln IN LISTS _lines)
      if(_ln MATCHES "^#define EIGEN_(WORLD|MAJOR|MINOR)_VERSION ([0-9]+)")
        set(_v_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
      endif()
    endforeach()
    if(DEFINED _v_WORLD AND DEFINED _v_MAJOR AND DEFINED _v_MINOR)
      set(${out} "${_v_WORLD}.${_v_MAJOR}.${_v_MINOR}" PARENT_SCOPE)
    endif()
  endif()
endfunction()

# kun_dep_parse_cjson_version(<header> <out>)：从 cJSON.h 解析 x.y.z。
function(kun_dep_parse_cjson_version header out)
  set(${out} "unknown" PARENT_SCOPE)
  if(EXISTS "${header}")
    file(STRINGS "${header}" _lines
      REGEX "^#define CJSON_VERSION_(MAJOR|MINOR|PATCH) ")
    foreach(_ln IN LISTS _lines)
      if(_ln MATCHES "^#define CJSON_VERSION_(MAJOR|MINOR|PATCH) ([0-9]+)")
        set(_v_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
      endif()
    endforeach()
    if(DEFINED _v_MAJOR AND DEFINED _v_MINOR AND DEFINED _v_PATCH)
      set(${out} "${_v_MAJOR}.${_v_MINOR}.${_v_PATCH}" PARENT_SCOPE)
    endif()
  endif()
endfunction()

# kun_dep_parse_zstd_version(<header> <out>)：从 zstd.h 解析
# ZSTD_VERSION_MAJOR/MINOR/RELEASE，解析不到 out=unknown。
function(kun_dep_parse_zstd_version header out)
  set(${out} "unknown" PARENT_SCOPE)
  if(EXISTS "${header}")
    file(STRINGS "${header}" _lines
      REGEX "^#define ZSTD_VERSION_(MAJOR|MINOR|RELEASE) +")
    set(_v "")
    foreach(_ln IN LISTS _lines)
      if(_ln MATCHES "^#define ZSTD_VERSION_(MAJOR|MINOR|RELEASE) +([0-9]+)")
        set(_v_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
      endif()
    endforeach()
    if(DEFINED _v_MAJOR AND DEFINED _v_MINOR AND DEFINED _v_RELEASE)
      set(${out} "${_v_MAJOR}.${_v_MINOR}.${_v_RELEASE}" PARENT_SCOPE)
    endif()
  endif()
endfunction()

# kun_dep_check_version(<name> <version> <pinned> <origin>)
function(kun_dep_check_version name version pinned origin)
  if(version STREQUAL pinned)
    message(STATUS "${name} version ${version} (${origin}) matches pin")
    return()
  endif()
  if(KUN_STRICT_DEPS)
    message(FATAL_ERROR
      "${name} version '${version}' (${origin}) != pinned '${pinned}' "
      "under KUN_STRICT_DEPS=ON. Install the pinned version or use the "
      "vendored/FetchContent source; refusing a silent version skew.")
  endif()
  message(WARNING
    "${name} version '${version}' (${origin}) != pinned '${pinned}' — "
    "NOT using the pinned version (KUN_STRICT_DEPS=ON makes this fatal).")
endfunction()

# 版本记录（Eigen/cJSON）：source/version/origin 三键。主写插件对账，
# 口径同 flowcoro 记录：缺失/损坏 fail-closed（opt-out 放行明示），
# source 或 version 偏斜 FATAL 不吃 opt-out。disabled 形态
# source 空、version=none、origin=disabled（仅 Eigen ALLOW_NO_EIGEN）。
function(kun_dep_write_version_record path source version origin)
  get_filename_component(_dir "${path}" DIRECTORY)
  file(MAKE_DIRECTORY "${_dir}")
  string(RANDOM LENGTH 8 _suffix)
  set(_tmp "${path}.tmp.${_suffix}")
  file(WRITE "${_tmp}"
    "source=${source}\nversion=${version}\norigin=${origin}\n")
  file(RENAME "${_tmp}" "${path}")
endfunction()

function(kun_dep_verify_version_record name record_path source version)
  if(NOT EXISTS "${record_path}")
    if(KUN_DEP_ALLOW_UNVERIFIED)
      message(WARNING
        "${name} consistency UNVERIFIED: main-build record "
        "${record_path} not found and KUN_ALLOW_UNVERIFIED_DEPS=ON. "
        "Plugins selected '${source}' version=${version} with no proof "
        "the main build used the same. Do not ship .so built this way.")
      return()
    endif()
    message(FATAL_ERROR
      "${name} consistency cannot be verified: main-build record "
      "${record_path} not found. Re-run the main project configure, "
      "pass -DFLOWENGINE_BUILD=<main build dir>, or — local "
      "plugin-only iteration only — pass "
      "-DKUN_ALLOW_UNVERIFIED_DEPS=ON to proceed unverified.")
  endif()
  file(STRINGS "${record_path}" _lines)
  set(_rec_SOURCE "")
  set(_rec_VERSION "")
  set(_rec_ORIGIN "")
  set(_bad "")
  foreach(_line IN LISTS _lines)
    if(_line MATCHES "^(source|version|origin)=(.*)$")
      string(TOUPPER "${CMAKE_MATCH_1}" _k)
      if(_rec_${_k})
        list(APPEND _bad "duplicate:${_k}")
      endif()
      set(_rec_${_k} "${CMAKE_MATCH_2}")
    elseif(NOT _line STREQUAL "")
      list(APPEND _bad "garbage-line")
    endif()
  endforeach()
  if(NOT _rec_VERSION OR NOT _rec_ORIGIN)
    list(APPEND _bad "missing version/origin")
  endif()
  if(_bad)
    string(REPLACE ";" ", " _bad_str "${_bad}")
    if(KUN_DEP_ALLOW_UNVERIFIED)
      message(WARNING
        "${name} consistency UNVERIFIED: record ${record_path} is "
        "invalid (${_bad_str}) and KUN_ALLOW_UNVERIFIED_DEPS=ON.")
      return()
    endif()
    message(FATAL_ERROR
      "${name} main-build record ${record_path} is invalid "
      "(${_bad_str}); re-run the main project configure to rewrite it.")
  endif()
  get_filename_component(_rec_real "${_rec_SOURCE}" REALPATH)
  get_filename_component(_src_real "${source}" REALPATH)
  if(NOT _src_real STREQUAL _rec_real
     OR NOT version STREQUAL _rec_VERSION)
    message(FATAL_ERROR
      "${name} source skew: plugins selected '${_src_real}' "
      "version=${version} but the main build used '${_rec_real}' "
      "version=${_rec_VERSION} (recorded in ${record_path}). "
      "Building plugins against a different ${name} than "
      "libflowengine_core risks silent ABI/behaviour skew. Fix: "
      "point the plugin configure at the main build's source, or "
      "reconfigure the main build with the ${name} you want both "
      "sides to use. (KUN_ALLOW_UNVERIFIED_DEPS does not bypass a "
      "proven skew.)")
  endif()
  message(STATUS
    "${name} source verified vs main build: ${_src_real} "
    "version=${version} (${_rec_ORIGIN})")
endfunction()

# ── 候选链单源 ────────────────────────────────────────────────────────
# kun_dep_flowcoro_candidates(<out> <repo_root> <main_build_dir>)
# 主侧 main_build_dir=CMAKE_BINARY_DIR，插件侧 =FLOWENGINE_BUILD，指向
# 同一位置。显式变量（KUN_FLOWCORO_SOURCE_DIR 等）由调用方先行处理，
# 这里只给自动候选，顺序即优先级。
function(kun_dep_flowcoro_candidates out repo_root main_build_dir)
  set(${out}
    "${repo_root}/../flowcoro"
    "${repo_root}/../flowcoro-main"
    "${main_build_dir}/_deps/flowcoro-src"
    "${repo_root}/third_party/flowcoro"
    PARENT_SCOPE)
endfunction()

# flowcoro 完整树判据：头文件 + CMakeLists 双查。只有头文件的残缺目录
# （半截 clone/vendor）不能冒充完整检出，否则 add_subdirectory 阶段才爆。
function(kun_dep_flowcoro_tree_ok dir out_var)
  if(EXISTS "${dir}/include/flowcoro/rt_executor.h"
     AND EXISTS "${dir}/CMakeLists.txt")
    set(${out_var} TRUE PARENT_SCOPE)
  else()
    set(${out_var} FALSE PARENT_SCOPE)
  endif()
endfunction()

# kun_dep_lanelet2_candidates(<out> <repo_root> <binary_dir> <main_build_dir>)
# 插件侧 main_build_dir=FLOWENGINE_BUILD：先认主构建 _deps（与主构建同一
# 棵树），再认自己构建目录的残留，顺序反了插件会先命中自己的旧残留再被
# 对账拦下。主侧传空串：只认 third_party 与自己构建目录。
function(kun_dep_lanelet2_candidates out repo_root binary_dir main_build_dir)
  if(main_build_dir)
    set(${out}
      "${repo_root}/third_party/lanelet2"
      "${main_build_dir}/_deps/lanelet2-src"
      "${binary_dir}/_deps/lanelet2-src"
      PARENT_SCOPE)
  else()
    set(${out}
      "${repo_root}/third_party/lanelet2"
      "${binary_dir}/_deps/lanelet2-src"
      PARENT_SCOPE)
  endif()
endfunction()

# ── 工作树状态 + 内容哈希 ─────────────────────────────────────────────
# kun_dep_git_state(<dir> <out_rev> <out_dirty> <out_content>)
# rev = HEAD 完整 SHA，非 git 检出为 "unknown"；dirty = 0/1，非 git 为
# "unknown"。dirty 看 porcelain 全量（已跟踪改动 + 未跟踪文件），另查
# `git ls-files -v` 的隐藏标志：assume-unchanged（小写字母）/
# skip-worktree（S）会让 status/diff 对已改文件装瞎，带这类标志的树
# 直接按 dirty=1 算 —— strict 下即 FATAL，不给「改了还报 clean」的口子。
#
# content = 工作树内容哈希，绑定「实际编译输入」而不只是 rev/dirty 布尔：
#   - git diff HEAD 全文（已跟踪文件相对 HEAD 的改动）；
#   - 未跟踪文件清单 + 逐文件 SHA256；
#   - 全文件清单哈希：树内全部文件（不限扩展名）的相对路径 + 逐文件
#     SHA256，直读文件字节不经 git。这一层盖住 git 看不见的改动：
#     ignored 的新增文件、assume-unchanged/skip-worktree 隐藏的改动、
#     非 git 树的内容变化，两次 configure 之间发生都会让 content
#     对不上。R5 前是编译输入扩展名白名单，.tpp/.inc/无扩展名头文件/
#     build-foo/ 下源码逐项漏网（双席亲跑实锤），枚举口径是打地鼠，
#     R6 改全文件：正确性边界不再依赖扩展名清单，升 pin 不用同步清单。
#     代价是 configure 期多哈希一遍依赖树（含测试数据等非编译文件），
#     依赖树量级下可接受；非编译文件变化也会让 content 变、要求重配
#     主构建——宁可误拦一次重配，不漏放 ABI 漂移。
# 防到什么程度明说：两次 configure 之间的文件变化全盖；但主
# configure 之前就已用 assume-unchanged 改好、且 rev==pinned 的树，
# dirty 已被隐藏标志查出（strict 拦、非 strict 记录 dirty=1 明示），
# content 本身没有「pinned 树的期望哈希」可比（换行符/检出差异使跨机
# 期望值不可靠），不宣称能验「内容等于 pinned 原版」。
# 排除面只有两类：.git（目录或 gitdir 文件，含嵌套子模块的 .git）与
# 经核实的真实构建目录。R6 只凭「子目录含 CMakeCache.txt」整棵排除，
# 双席亲跑实锤误放的 stray cache 能把 include/ 整棵解绑且零提示
# （R6 H1/H2）；R7 收紧：子目录须同时满足 cache 内
# CMAKE_CACHEFILE_DIR 与该目录真实路径一致、且 CMakeFiles/ 目录
# 在场，才整棵排除，且排除时 WARNING 列名显形——stray cache 不再
# 解绑任何源码，真构建目录排除也不再静默。按核实判定不按名字
# 形态：build-foo/ 是源码目录就入清单（R5 亲跑漏网形态）。根目录
# 自身的 CMakeCache.txt（in-source 构建）不触发整树排除，只排除
# 该文件本身与 CMakeFiles/，其余文件照常入清单。
# 符号链接目录跟随入清单（FOLLOW_SYMLINKS，编译器跟随、哈希也
# 跟随，R6 外链目录漂移静默实锤），链接本身另记目标路径；指向
# 祖先的环 CMake glob 不展开环内内容，链接目标记录仍在清单里。
# 特殊文件（FIFO/socket/设备）不读字节——file(SHA256) 读 FIFO 会
# 无限挂死 configure（R6 亲跑实锤）——只记类型标记入清单并
# WARNING 列名，增删特殊文件仍让 content 变化、可见不挂死。
# kun_dep_is_regular_file(<path> <out>): UNIX 用 test -f（跟随符号
# 链接，链接到 FIFO 同样判非普通）；Windows 无 FIFO 语义，存在且
# 非目录即普通。凡是要读字节的路径（哈希、读 CMakeCache 核实）
# 都必须先过这一关——FIFO 冒充 CMakeCache.txt 时 file(STRINGS)
# 同样无限挂死（R7 可靠性席亲跑 timeout 124），不只是哈希路径。
function(kun_dep_is_regular_file path out_var)
  if(NOT EXISTS "${path}" OR IS_DIRECTORY "${path}")
    set(${out_var} FALSE PARENT_SCOPE)
    return()
  endif()
  if(CMAKE_HOST_UNIX)
    execute_process(COMMAND test -f "${path}"
      RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_QUIET)
    if(NOT _rc EQUAL 0)
      set(${out_var} FALSE PARENT_SCOPE)
      return()
    endif()
  endif()
  set(${out_var} TRUE PARENT_SCOPE)
endfunction()

# kun_dep_file_digest(<path> <out>): 普通文件 SHA256；特殊文件
# （FIFO/socket/设备）只记带类型的 "special:<type>" 标记 + WARNING，
# 绝不读字节（读 FIFO 无写端时无限阻塞，configure 挂死且无诊断；
# 类型入标记，同路径 FIFO 换 socket 也让 content 变化，R7 双席 G1）。
# TOCTOU 窗口明说：test -f 与 file(SHA256) 之间文件被换成 FIFO
# 仍会挂死——威胁模型是意外漂移不是同用户主动竞态，此窗口不设防，
# 与记录不防伪造同口径。
function(kun_dep_file_digest path out_var)
  if(NOT EXISTS "${path}" OR IS_DIRECTORY "${path}")
    set(${out_var} "missing" PARENT_SCOPE)
    return()
  endif()
  kun_dep_is_regular_file("${path}" _regular)
  if(NOT _regular)
    set(_type "other")
    if(CMAKE_HOST_UNIX)
      foreach(_pair "p:fifo" "S:socket" "b:block" "c:char")
        string(REPLACE ":" ";" _kv "${_pair}")
        list(GET _kv 0 _flag)
        list(GET _kv 1 _name)
        execute_process(COMMAND test -${_flag} "${path}"
          RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_QUIET)
        if(_rc EQUAL 0)
          set(_type "${_name}")
          break()
        endif()
      endforeach()
    endif()
    message(WARNING
      "kun_dep_git_state: special file (${_type}) in dependency tree, "
      "recording type marker instead of hashing bytes: ${path}")
    set(${out_var} "special:${_type}" PARENT_SCOPE)
    return()
  endif()
  file(SHA256 "${path}" _h)
  set(${out_var} "${_h}" PARENT_SCOPE)
endfunction()

# kun_dep_find_git(<out>): git 可执行文件单源解析。不能只 find_program(git)
# 查 PATH：windows-latest + MSYS2 MinGW64 环境 PATH 里没有 git（MSYS2
# install 清单未装 git、setup-msys2 默认不继承 Windows PATH），但
# FetchContent/ExternalProject 克隆 flowcoro/cJSON 用的是 FindGit ——
# 它在 Windows 上经注册表/Program Files 找到 Git for Windows，克隆成功；
# 契约此前只查 PATH，探不到 rev/dirty，strict 下把刚按 pin 拉好的树
# 误拒（CI run 50587793204，rev=unknown）。故与克隆同一口径：
# 已缓存的 GIT_EXECUTABLE 优先（就是克隆用的那个 git，它检出的树
# 由它自己 status 才不会因 autocrlf 口径不同误报 dirty），其次
# find_package(Git)（FindGit：PATH + Windows 注册表提示），最后
# find_program 查 PATH 兜底。找不到返回空串，调用方按 unknown 处理
# 并 WARNING 明示原因，不静默。Eigen 下载段同口径（CMakeLists）。
function(kun_dep_find_git out_var)
  set(_git "")
  if(GIT_EXECUTABLE AND EXISTS "${GIT_EXECUTABLE}")
    set(_git "${GIT_EXECUTABLE}")
  else()
    find_package(Git QUIET)
    if(GIT_EXECUTABLE AND EXISTS "${GIT_EXECUTABLE}")
      set(_git "${GIT_EXECUTABLE}")
    else()
      find_program(_kun_git_fallback NAMES git)
      if(_kun_git_fallback)
        set(_git "${_kun_git_fallback}")
      endif()
    endif()
  endif()
  set(${out_var} "${_git}" PARENT_SCOPE)
endfunction()

function(kun_dep_git_state dir out_rev out_dirty out_content)
  set(_rev "unknown")
  set(_dirty "unknown")
  set(_manifest "")
  kun_dep_find_git(_KUN_DEP_GIT)
  if(_KUN_DEP_GIT AND EXISTS "${dir}/.git")
    execute_process(
      COMMAND ${_KUN_DEP_GIT} -C "${dir}" rev-parse HEAD
      OUTPUT_VARIABLE _rev_out OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _rc ERROR_VARIABLE _rev_err)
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
      # 隐藏标志：assume-unchanged/skip-worktree 让 porcelain 装瞎。
      execute_process(
        COMMAND ${_KUN_DEP_GIT} -C "${dir}" ls-files -v
        OUTPUT_VARIABLE _lsv OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _rc3 ERROR_QUIET)
      if(_rc3 EQUAL 0 AND _lsv MATCHES "(^|\n)[a-zS] ")
        set(_dirty "1")
      endif()
      execute_process(
        COMMAND ${_KUN_DEP_GIT} -C "${dir}" diff HEAD -- .
        OUTPUT_VARIABLE _diff RESULT_VARIABLE _rc4 ERROR_QUIET)
      if(_rc4 EQUAL 0)
        string(APPEND _manifest "diff:\n${_diff}\n")
      endif()
      execute_process(
        COMMAND ${_KUN_DEP_GIT} -C "${dir}" ls-files --others
                --exclude-standard
        OUTPUT_VARIABLE _untracked OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _rc5 ERROR_QUIET)
      if(_rc5 EQUAL 0 AND _untracked)
        string(REPLACE "\n" ";" _untracked_list "${_untracked}")
        foreach(_rel IN LISTS _untracked_list)
          kun_dep_file_digest("${dir}/${_rel}" _h)
          string(APPEND _manifest "untracked:${_rel}:${_h}\n")
        endforeach()
      endif()
    else()
      # .git 在场却探不到 rev：把原因说出来，不许只剩 rev=unknown
      # 让 strict FATAL 无从下手（dubious ownership / 损坏的 .git
      # 都走这里）。rev/dirty 保持 unknown，strict 照样拒，不放行。
      string(STRIP "${_rev_err}" _rev_err_stripped)
      message(WARNING
        "kun_dep_git_state(${dir}): '${_KUN_DEP_GIT} rev-parse HEAD' "
        "failed (rc=${_rc}): ${_rev_err_stripped} — rev/dirty stay "
        "unknown and KUN_STRICT_DEPS=ON will refuse this tree.")
    endif()
  elseif(EXISTS "${dir}/.git")
    message(WARNING
      "kun_dep_git_state(${dir}): .git present but no git executable "
      "found (GIT_EXECUTABLE/find_package(Git)/PATH all empty) — "
      "rev/dirty stay unknown and KUN_STRICT_DEPS=ON will refuse "
      "this tree. Install git or put it on PATH.")
  endif()
  # 全文件清单：直读字节，git 的 ignore/隐藏标志都绕不过去，
  # 扩展名也不再是正确性边界（.tpp/.inc/无扩展名一并盖住）。
  # FOLLOW_SYMLINKS：外链目录内容跟随入清单（编译器跟随）。
  file(GLOB_RECURSE _all_files FOLLOW_SYMLINKS LIST_DIRECTORIES false
    RELATIVE "${dir}" "${dir}/*")
  # 核实的真实构建目录：cache 的 CMAKE_CACHEFILE_DIR 与目录真实
  # 路径一致 + CMakeFiles/ 在场（根目录除外，见上）。stray cache
  # 两条都不满足，所在子树照常入清单。
  set(_build_dirs "")
  foreach(_rel IN LISTS _all_files)
    if(_rel MATCHES "^(.+)/CMakeCache\\.txt$")
      set(_cand "${CMAKE_MATCH_1}")
      if(NOT IS_DIRECTORY "${dir}/${_cand}/CMakeFiles")
        continue()
      endif()
      # FIFO/socket 冒充 CMakeCache.txt：读它核实会无限挂死
      # （R7 实锤）。非普通文件不核实、不排除，照常入清单记
      # special 标记；symlink 指向 FIFO 同口径（test -f 跟随）。
      kun_dep_is_regular_file("${dir}/${_rel}" _cache_regular)
      if(NOT _cache_regular)
        continue()
      endif()
      file(STRINGS "${dir}/${_rel}" _cache_lines
        REGEX "^CMAKE_CACHEFILE_DIR:[^=]*=")
      set(_cache_dir "")
      foreach(_ln IN LISTS _cache_lines)
        string(REGEX REPLACE "^CMAKE_CACHEFILE_DIR:[^=]*=" "" _cache_dir
          "${_ln}")
      endforeach()
      if(NOT _cache_dir)
        continue()
      endif()
      get_filename_component(_cand_real "${dir}/${_cand}" REALPATH)
      get_filename_component(_cache_real "${_cache_dir}" REALPATH)
      if(_cand_real STREQUAL _cache_real)
        list(APPEND _build_dirs "${_cand}")
      endif()
    endif()
  endforeach()
  if(_build_dirs)
    list(REMOVE_DUPLICATES _build_dirs)
    string(REPLACE ";" ", " _bd_str "${_build_dirs}")
    message(WARNING
      "kun_dep_git_state(${dir}): excluding verified build dir(s) "
      "from the content hash: ${_bd_str} (CMakeCache CMAKE_CACHEFILE_DIR "
      "verified + CMakeFiles present). Files under them are build "
      "outputs, not bound compile inputs.")
  endif()
  set(_kept "")
  foreach(_rel IN LISTS _all_files)
    if(_rel MATCHES "(^|/)\\.git(/|$)"
       OR _rel MATCHES "^CMakeFiles/")
      continue()
    endif()
    if(_rel STREQUAL "CMakeCache.txt")
      # 根 cache（in-source 构建）普通文件才排除；特殊文件形态
      # 不静默吞，留清单记 special 标记可见。
      kun_dep_is_regular_file("${dir}/${_rel}" _root_cache_regular)
      if(_root_cache_regular)
        continue()
      endif()
    endif()
    set(_in_build_dir FALSE)
    foreach(_bd IN LISTS _build_dirs)
      string(FIND "${_rel}" "${_bd}/" _pos)
      if(_pos EQUAL 0)
        set(_in_build_dir TRUE)
        break()
      endif()
    endforeach()
    if(_in_build_dir)
      continue()
    endif()
    list(APPEND _kept "${_rel}")
  endforeach()
  list(SORT _kept)
  list(REMOVE_DUPLICATES _kept)
  foreach(_rel IN LISTS _kept)
    kun_dep_file_digest("${dir}/${_rel}" _h)
    string(APPEND _manifest "file:${_rel}:${_h}\n")
  endforeach()
  # 符号链接本身记目标：目标换了但内容恰好相同也要可见（环链接的
  # 内容 glob 不展开，靠这条记录绑定）。
  file(GLOB_RECURSE _all_entries LIST_DIRECTORIES true RELATIVE "${dir}"
    "${dir}/*")
  foreach(_rel IN LISTS _all_entries)
    if(IS_SYMLINK "${dir}/${_rel}"
       AND NOT _rel MATCHES "(^|/)\\.git(/|$)")
      set(_in_build_dir FALSE)
      foreach(_bd IN LISTS _build_dirs)
        string(FIND "${_rel}" "${_bd}/" _pos)
        if(_pos EQUAL 0)
          set(_in_build_dir TRUE)
          break()
        endif()
      endforeach()
      if(NOT _in_build_dir)
        file(READ_SYMLINK "${dir}/${_rel}" _tgt)
        string(APPEND _manifest "symlink:${_rel}->${_tgt}\n")
      endif()
    endif()
  endforeach()
  string(SHA256 _content "rev=${_rev}\n${_manifest}")
  set(${out_rev} "${_rev}" PARENT_SCOPE)
  set(${out_dirty} "${_dirty}" PARENT_SCOPE)
  set(${out_content} "${_content}" PARENT_SCOPE)
endfunction()

# kun_dep_write_record(<path> <source> <rev> <dirty> <content> <pinned>
#                      <origin> [enabled])
# enabled 仅可选依赖（Lanelet2）传 0/1；必填依赖不传则不写该键。
# 原子写：先写同目录临时文件再 rename，避免并发/中断读到半截记录被当
# 「记录损坏」误拦或误放。
function(kun_dep_write_record path source rev dirty content pinned origin)
  if(KUN_STRICT_DEPS)
    set(_strict "1")
  else()
    set(_strict "0")
  endif()
  set(_record_content
    "schema=4\nsource=${source}\nrev=${rev}\ndirty=${dirty}\ncontent=${content}\npinned=${pinned}\norigin=${origin}\nstrict=${_strict}\n")
  if(ARGC GREATER 7)
    string(APPEND _record_content "enabled=${ARGV7}\n")
  endif()
  get_filename_component(_dir "${path}" DIRECTORY)
  file(MAKE_DIRECTORY "${_dir}")
  string(RANDOM LENGTH 8 _suffix)
  set(_tmp "${path}.tmp.${_suffix}")
  file(WRITE "${_tmp}" "${_record_content}")
  file(RENAME "${_tmp}" "${path}")
endfunction()

# kun_dep_read_record(<path> <prefix>)
# 解析 key=value 记录到 <prefix>_SCHEMA/_SOURCE/_REV/_DIRTY/_CONTENT/
# _PINNED/_ORIGIN/_STRICT/_ENABLED（缺键为空串）。_VALID=1 仅当
# schema=4、必需键齐全且值合法：重复键、未知键、非 key=value 垃圾行、
# 必需键空值、origin 不在已知枚举、enabled∉{0,1}、
# dirty∉{0,1,unknown}、strict∉{0,1}、rev 非 40 位 hex/unknown、
# pinned 非 40 位 hex、content 非 64 位 hex（enabled=0 的禁用记录
# content=none、source 可空，其余 source 必须非空）一律 _VALID=0，
# _MISSING 列缺失/非法项。只查键存在不查值会让 enabled=2 这类记录
# 把 mismatch 检查两分支都绕过去（R4 可靠性席实锤形态）。
# R2 旧格式（单行纯路径）_LEGACY=1、_VALID=0；schema<4 的旧记录
# （R3 无 schema/content、R5 清单哈希、R6 全文件哈希、R7 特殊文件
# 标记不带类型且 FIFO cache 未设防，口径不同）同样 _VALID=0 —— 调用方按「记录不可用」处理，
# 不许把旧记录当校验通过，重跑主 configure 即升级。
function(kun_dep_read_record path prefix)
  foreach(_k SCHEMA SOURCE REV DIRTY CONTENT PINNED ORIGIN STRICT ENABLED)
    set(${prefix}_${_k} "" PARENT_SCOPE)
    set(_v_${_k} "")
  endforeach()
  set(${prefix}_LEGACY "0" PARENT_SCOPE)
  set(${prefix}_VALID "0" PARENT_SCOPE)
  set(${prefix}_MISSING "" PARENT_SCOPE)
  file(STRINGS "${path}" _lines)
  set(_saw_kv FALSE)
  set(_seen "")
  set(_bad "")
  set(_known_keys SCHEMA SOURCE REV DIRTY CONTENT PINNED ORIGIN STRICT
      ENABLED)
  foreach(_line IN LISTS _lines)
    if(_line STREQUAL "")
      continue()
    endif()
    if(_line MATCHES "^([a-z_]+)=(.*)$")
      set(_saw_kv TRUE)
      string(TOUPPER "${CMAKE_MATCH_1}" _key)
      if(NOT _key IN_LIST _known_keys)
        # 未知键不许静默吞：未来 schema 加字段时旧代码必须显形失败，
        # 不能把没看懂的记录当校验通过（R5 双席 M4/G2）。
        list(APPEND _bad "unknown:${_key}")
        continue()
      endif()
      if(_key IN_LIST _seen)
        list(APPEND _bad "duplicate:${_key}")
      endif()
      list(APPEND _seen "${_key}")
      set(_v_${_key} "${CMAKE_MATCH_2}")
      set(${prefix}_${_key} "${CMAKE_MATCH_2}" PARENT_SCOPE)
    else()
      # 非 key=value 行（尾随垃圾、大写键 SCHEMA=2 等）：与 kv 混排
      # 时记非法；整文件无 kv 时走下面的 legacy 判定。
      list(APPEND _bad "garbage-line")
    endif()
  endforeach()
  if(NOT _saw_kv)
    set(${prefix}_LEGACY "1" PARENT_SCOPE)
    return()
  endif()
  set(_missing "${_bad}")
  foreach(_req SCHEMA SOURCE REV DIRTY CONTENT PINNED ORIGIN STRICT)
    if(NOT _req IN_LIST _seen)
      list(APPEND _missing "${_req}")
    endif()
  endforeach()
  # 值校验（键在场才查，缺键已在上面记账）。
  if("SCHEMA" IN_LIST _seen AND NOT _v_SCHEMA STREQUAL "4")
    list(APPEND _missing "SCHEMA=4(got '${_v_SCHEMA}')")
  endif()
  if("ORIGIN" IN_LIST _seen AND _v_ORIGIN
     AND NOT _v_ORIGIN MATCHES
       "^(explicit KUN_FLOWCORO_SOURCE_DIR|explicit FLOWCORO_INCLUDE_DIR|auto-detect|FetchContent pinned rev|disabled|resolved)$")
    list(APPEND _missing "ORIGIN known-enum(got '${_v_ORIGIN}')")
  endif()
  foreach(_req REV DIRTY CONTENT PINNED ORIGIN STRICT)
    if(_req IN_LIST _seen AND _v_${_req} STREQUAL "")
      list(APPEND _missing "empty:${_req}")
    endif()
  endforeach()
  if("SOURCE" IN_LIST _seen AND _v_SOURCE STREQUAL ""
     AND NOT _v_ENABLED STREQUAL "0")
    list(APPEND _missing "empty:SOURCE")
  endif()
  if("ENABLED" IN_LIST _seen
     AND NOT _v_ENABLED MATCHES "^[01]$")
    list(APPEND _missing "ENABLED in {0,1}(got '${_v_ENABLED}')")
  endif()
  if("DIRTY" IN_LIST _seen AND _v_DIRTY
     AND NOT _v_DIRTY MATCHES "^(0|1|unknown)$")
    list(APPEND _missing "DIRTY in {0,1,unknown}(got '${_v_DIRTY}')")
  endif()
  if("STRICT" IN_LIST _seen AND _v_STRICT
     AND NOT _v_STRICT MATCHES "^[01]$")
    list(APPEND _missing "STRICT in {0,1}(got '${_v_STRICT}')")
  endif()
  if("REV" IN_LIST _seen AND _v_REV
     AND NOT _v_REV STREQUAL "unknown")
    string(LENGTH "${_v_REV}" _rlen)
    if(NOT _rlen EQUAL 40 OR NOT _v_REV MATCHES "^[0-9a-fA-F]+$")
      list(APPEND _missing "REV 40-hex/unknown(got '${_v_REV}')")
    endif()
  endif()
  if("PINNED" IN_LIST _seen AND _v_PINNED)
    string(LENGTH "${_v_PINNED}" _plen)
    if(NOT _plen EQUAL 40 OR NOT _v_PINNED MATCHES "^[0-9a-fA-F]+$")
      list(APPEND _missing "PINNED 40-hex(got '${_v_PINNED}')")
    endif()
  endif()
  if("CONTENT" IN_LIST _seen AND _v_CONTENT
     AND NOT _v_CONTENT STREQUAL "none")
    string(LENGTH "${_v_CONTENT}" _clen)
    if(NOT _clen EQUAL 64 OR NOT _v_CONTENT MATCHES "^[0-9a-fA-F]+$")
      list(APPEND _missing "CONTENT 64-hex(got '${_v_CONTENT}')")
    endif()
  endif()
  if("CONTENT" IN_LIST _seen AND _v_CONTENT STREQUAL "none"
     AND NOT _v_ENABLED STREQUAL "0")
    list(APPEND _missing "CONTENT=none only when ENABLED=0")
  endif()
  set(${prefix}_MISSING "${_missing}" PARENT_SCOPE)
  if(NOT _missing)
    set(${prefix}_VALID "1" PARENT_SCOPE)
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

# kun_dep_verify_against_record(<name> <record_path> <source> <rev>
#                               <dirty> <content> [expected_pinned])
# expected_pinned 给定时与记录 pinned 对账：pin 升版后旧记录（主构建
# 在旧 pin 下 configure）WARNING 明示须重配主构建，不许插件无从知道
# 主构建的 pin 口径已经过期。
# 插件侧对账：记录缺失/旧格式/schema 不符/必需键缺失 → FATAL
# （KUN_ALLOW_UNVERIFIED_DEPS=ON 时 WARNING 明示未校验并放行）；
# source 不一致 → FATAL 报 skew；同路径 rev/dirty/content 与记录不一致
# （两次 configure 之间被 pull/改脏/增删编译输入，含 dirty→dirty 只改
# 头文件、ignored 新增头文件这类 dirty 布尔不变的形态）→ FATAL。
# skew 与内容变更不吃 opt-out：opt-out 是「没有记录可对」的放行口，
# 不是「对不上也放行」。记录 rev=unknown（非 git 树）时 content 仍绑
# 内容，strict 下另行 FATAL（pin 校验也会拦）。
function(kun_dep_verify_against_record name record_path source rev dirty content)
  if(NOT EXISTS "${record_path}")
    if(KUN_DEP_ALLOW_UNVERIFIED)
      message(WARNING
        "${name} consistency UNVERIFIED: main-build record ${record_path} "
        "not found and KUN_ALLOW_UNVERIFIED_DEPS=ON. Plugins selected "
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
      "-DKUN_ALLOW_UNVERIFIED_DEPS=ON to proceed unverified.")
  endif()
  kun_dep_read_record("${record_path}" _rec)
  if(NOT _rec_VALID)
    if(_rec_LEGACY)
      set(_why "is in the legacy path-only format (no rev/dirty/content binding)")
    else()
      string(REPLACE ";" ", " _missing_str "${_rec_MISSING}")
      set(_why "is not a valid schema=4 record (missing/invalid: ${_missing_str})")
    endif()
    if(KUN_DEP_ALLOW_UNVERIFIED)
      message(WARNING
        "${name} consistency UNVERIFIED: main-build record ${record_path} "
        "${_why} and KUN_ALLOW_UNVERIFIED_DEPS=ON. Re-configure the main "
        "build to write a current content-bound record.")
      return()
    endif()
    message(FATAL_ERROR
      "${name} main-build record ${record_path} ${_why}, so content "
      "consistency cannot be verified. Re-run the main project configure "
      "to rewrite it, or pass -DKUN_ALLOW_UNVERIFIED_DEPS=ON for local "
      "plugin-only iteration.")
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
      "with the ${name} you want both sides to use. "
      "(KUN_ALLOW_UNVERIFIED_DEPS does not bypass a proven skew.)")
  endif()
  if(ARGC GREATER 6 AND ARGV6 AND NOT _rec_PINNED STREQUAL ARGV6)
    message(WARNING
      "${name} main-build record was written under pinned=${_rec_PINNED} "
      "but the current contract pin is ${ARGV6} (record ${record_path}). "
      "The main build was configured before the pin changed — re-configure "
      "the main project so its record carries the current pin.")
  endif()
  # strict 未传播警告放在 unknown 早返回之前：rev 不可知时更不能把
  # 「主 strict、插件没 strict」这条一起吞掉。
  if(_rec_STRICT STREQUAL "1" AND NOT KUN_STRICT_DEPS)
    message(WARNING
      "Main build was configured with KUN_STRICT_DEPS=ON but this plugin "
      "configure is not — pin enforcement is not propagated. Pass "
      "-DKUN_STRICT_DEPS=ON here too (CI/release).")
  endif()
  if(NOT content STREQUAL _rec_CONTENT)
    message(FATAL_ERROR
      "${name} content changed since the main build configured: "
      "source=${_src_real} recorded rev=${_rec_REV} dirty=${_rec_DIRTY} "
      "content=${_rec_CONTENT} but actual rev=${rev} dirty=${dirty} "
      "content=${content} (record ${record_path}). The tree's compile "
      "inputs changed between the two configures (pull, dirty edit, or "
      "added/removed headers — including ignored or assume-unchanged "
      "files git status cannot see), so plugins would compile against "
      "different ${name} content than libflowengine_core. Fix: "
      "re-configure (and rebuild) the main project against the current "
      "tree, then re-configure plugins. "
      "(KUN_ALLOW_UNVERIFIED_DEPS does not bypass a proven content change.)")
  endif()
  if(_rec_REV STREQUAL "unknown" OR rev STREQUAL "unknown")
    if(KUN_STRICT_DEPS)
      message(FATAL_ERROR
        "${name} content cannot be bound to a rev under "
        "KUN_STRICT_DEPS=ON: source=${_src_real} recorded "
        "rev=${_rec_REV} actual rev=${rev} (non-git tree). Strict builds "
        "require a git checkout at the pinned rev.")
    endif()
    message(WARNING
      "${name} source path and content hash match the main build "
      "(${_src_real}) but rev cannot be bound (recorded rev=${_rec_REV}, "
      "actual rev=${rev}; non-git tree) — content drift would be caught "
      "by the hash, but the tree's identity vs the pin is unverified.")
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
  string(SUBSTRING "${content}" 0 12 _content_short)
  message(STATUS
    "${name} source verified vs main build: ${_src_real} rev=${rev} dirty=${dirty} content=${_content_short}...")
endfunction()
