# SPDX-License-Identifier: GPL-2.0-or-later
#
# PoyoPC Dolphin oracle: runs PowerPC instruction sequences inside Brawl Online's Dolphin (Jit64 and
# Interpreter) and reports the final state. A separate project, never part of PoyoPC's build: it
# links GPL Dolphin and its whole dependency set from an existing Dolphin build tree.
#
#   CXX=g++ cmake -S poyopc/tools/dolphin_oracle -B build/dolphin-oracle -G Ninja \
#     -DDOLPHIN_SOURCE_DIR=../brawlonline-test-all/dolphin \
#     -DDOLPHIN_BUILD_DIR=../brawlonline-test-all-ci-cache/dolphin-build-linux
#
# The compile flags (defines, include directories) and the link line are read from the Dolphin build
# tree (compile_commands.json and build.ninja: those of its dolphin-tool target), so the oracle is
# compiled exactly like Dolphin's own translation units and links the same archives.
cmake_minimum_required(VERSION 3.24)
project(poyopc_dolphin_oracle LANGUAGES CXX)

# Defaults: the Brawl Online checkouts next to the EmissaryRecomp checkout.
get_filename_component(_projects ${CMAKE_CURRENT_SOURCE_DIR}/../../../.. ABSOLUTE)
set(DOLPHIN_SOURCE_DIR "${_projects}/brawlonline-test-all/dolphin" CACHE PATH "Dolphin source tree")
set(DOLPHIN_BUILD_DIR "${_projects}/brawlonline-test-all-ci-cache/dolphin-build-linux"
    CACHE PATH "Configured and built Dolphin build tree (Linux, Ninja)")

if(NOT EXISTS "${DOLPHIN_BUILD_DIR}/build.ninja" OR NOT EXISTS "${DOLPHIN_BUILD_DIR}/compile_commands.json")
  message(FATAL_ERROR "DOLPHIN_BUILD_DIR must be a Ninja Dolphin build tree with compile_commands.json")
endif()

# ---- The generator library: dependency-free C++20, reusable from PoyoPC tests. ----
add_library(oracle_case_gen STATIC case_gen.cpp)
target_compile_features(oracle_case_gen PUBLIC cxx_std_20)
target_include_directories(oracle_case_gen PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(oracle_case_gen PRIVATE -O2 -Wall -Wextra)

add_executable(oracle_tool gen_main.cpp)
target_link_libraries(oracle_tool PRIVATE oracle_case_gen)

# ---- Compile flags of Dolphin's dolphin-tool ToolMain.cpp (same defines and include paths). ----
file(STRINGS "${DOLPHIN_BUILD_DIR}/compile_commands.json" _cmd_lines REGEX "dolphin-tool\\.dir/ToolMain\\.cpp\\.o -c")
list(LENGTH _cmd_lines _n)
if(_n EQUAL 0)
  message(FATAL_ERROR "No compile command for DolphinTool/ToolMain.cpp in ${DOLPHIN_BUILD_DIR}/compile_commands.json")
endif()
list(GET _cmd_lines 0 _cmd)
string(REGEX REPLACE "^.*\"command\": \"" "" _cmd "${_cmd}")
string(REGEX REPLACE "\",?$" "" _cmd "${_cmd}")
separate_arguments(_args UNIX_COMMAND "${_cmd}")
set(DOLPHIN_DEFINES "")
set(DOLPHIN_INCLUDES "")
set(DOLPHIN_SYSINCLUDES "")
set(_next "")
foreach(a IN LISTS _args)
  if(_next STREQUAL "isystem")
    list(APPEND DOLPHIN_SYSINCLUDES "${a}")
    set(_next "")
  elseif(a STREQUAL "-isystem")
    set(_next "isystem")
  elseif(a MATCHES "^-D(.*)$")
    set(_d "${CMAKE_MATCH_1}")
    # Skip string-valued defines with escaped quotes (DATA_DIR, IMGUI_USER_CONFIG): unused here.
    if(NOT _d MATCHES "\\\\")
      list(APPEND DOLPHIN_DEFINES "${_d}")
    endif()
  elseif(a MATCHES "^-I(.+)$")
    if(NOT CMAKE_MATCH_1 STREQUAL "/usr/include")
      list(APPEND DOLPHIN_INCLUDES "${CMAKE_MATCH_1}")
    endif()
  endif()
endforeach()

# ---- Link line of Dolphin's dolphin-tool (it links core, uicommon and everything they need). ----
file(STRINGS "${DOLPHIN_BUILD_DIR}/build.ninja" _ninja REGEX "^build Binaries/dolphin-tool:|^  LINK_LIBRARIES = ")
set(_found OFF)
set(_libs_line "")
foreach(l IN LISTS _ninja)
  if(_found)
    set(_libs_line "${l}")
    break()
  endif()
  if(l MATCHES "^build Binaries/dolphin-tool:")
    set(_found ON)
  endif()
endforeach()
if(_libs_line STREQUAL "")
  message(FATAL_ERROR "No dolphin-tool link line in ${DOLPHIN_BUILD_DIR}/build.ninja (ENABLE_CLI_TOOL off?)")
endif()
string(REGEX REPLACE "^  LINK_LIBRARIES = " "" _libs_line "${_libs_line}")
separate_arguments(_libs UNIX_COMMAND "${_libs_line}")
set(DOLPHIN_LINK "")
foreach(l IN LISTS _libs)
  if(l MATCHES "\\.a$" AND NOT IS_ABSOLUTE "${l}")
    list(APPEND DOLPHIN_LINK "${DOLPHIN_BUILD_DIR}/${l}")
  elseif(l STREQUAL "-lgcc_s_asneeded")
    # CMake artifact in Dolphin's line; not a real library.
  else()
    list(APPEND DOLPHIN_LINK "${l}")
  endif()
endforeach()

add_executable(dolphin_oracle oracle_main.cpp oracle_dolphin.cpp oracle_host_stubs.cpp)
target_link_libraries(dolphin_oracle PRIVATE oracle_case_gen)
set_target_properties(dolphin_oracle PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_definitions(dolphin_oracle PRIVATE ${DOLPHIN_DEFINES})
target_include_directories(dolphin_oracle PRIVATE ${DOLPHIN_INCLUDES})
target_include_directories(dolphin_oracle SYSTEM PRIVATE ${DOLPHIN_SYSINCLUDES})
# Dolphin's own flags that change code generation or ABI-visible behaviour.
target_compile_options(dolphin_oracle PRIVATE -O2 -msse2 -fno-strict-aliasing -fno-exceptions -ffp-contract=off
                       -fvisibility-inlines-hidden -fvisibility=hidden -Wall)
target_link_options(dolphin_oracle PRIVATE -pthread)
target_link_libraries(dolphin_oracle PRIVATE -Wl,--start-group ${DOLPHIN_LINK} -Wl,--end-group)

message(STATUS "dolphin_oracle: ${DOLPHIN_BUILD_DIR}")
