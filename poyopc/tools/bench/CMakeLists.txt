# SPDX-License-Identifier: GPL-2.0-or-later
#
# poyo_bench: same-code benchmark of PoyoPC (native engine, IR engine, reference interpreter) against Brawl Online's
# Dolphin Jit64 (tools/dolphin_oracle `bench`). A separate project, never part of PoyoPC's main build or test run.
#
#   cmake -S poyopc/tools/bench -B build/bench-poyo -G Ninja -DCMAKE_BUILD_TYPE=Release \
#     -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang [-DPOYO_ROOT_OVERRIDE=/path/to/a/poyopc/snapshot]
#   ninja -C build/bench-poyo
#
# POYO_ROOT_OVERRIDE builds the engine from another copy of the PoyoPC tree (a snapshot taken while the main tree is
# mid-edit); the tool's own sources always come from this directory.
cmake_minimum_required(VERSION 3.24)
project(poyopc_bench LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(POYO_BUILD_TESTS OFF)
set(POYO_WERROR OFF)
set(POYO_SANITIZE "")
set(POYO_ROOT_OVERRIDE "" CACHE PATH "PoyoPC tree to build the engine from (default: this checkout)")
if(POYO_ROOT_OVERRIDE)
  set(_poyo_root ${POYO_ROOT_OVERRIDE})
else()
  get_filename_component(_poyo_root ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)
endif()
include(${_poyo_root}/cmake/PoyoTargets.cmake)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  set(POYO_HOST_X64 ON)
else()
  set(POYO_HOST_A64 ON)
endif()
foreach(m base isa interp mem ir frontend backend runtime)
  add_subdirectory(${POYO_ROOT}/src/${m} ${CMAKE_BINARY_DIR}/poyo_${m})
endforeach()
message(STATUS "poyo_bench: engine from ${POYO_ROOT}")

find_package(Threads REQUIRED)
add_executable(poyo_bench poyo_bench.cpp workloads.cpp)
poyo_defaults(poyo_bench)
target_include_directories(poyo_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../dolphin_oracle)
target_link_libraries(poyo_bench PRIVATE poyo_runtime poyo_interp poyo_mem Threads::Threads)

# poyo_dump (the engine's own region dump tool), for looking at the code of a hot region.
add_subdirectory(${POYO_ROOT}/tools/poyo_dump ${CMAKE_BINARY_DIR}/poyo_dump)
