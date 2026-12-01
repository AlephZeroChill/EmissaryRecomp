# PoyoPC oracle diff: replays dolphin_oracle case files on PoyoPC (the reference interpreter, or the whole engine in
# native / IR mode) and diffs the final state against Dolphin's results. A separate project (not part of PoyoPC's main
# build or test run).
#
#   cmake -S poyopc/tools/oracle_diff -B build/dolphin-oracle-diff -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
#     -DCMAKE_C_COMPILER=clang [-DPOYO_ROOT_OVERRIDE=/path/to/a/poyopc/snapshot]
#   ninja -C build/dolphin-oracle-diff
cmake_minimum_required(VERSION 3.24)
project(poyopc_oracle_diff LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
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
foreach(m base isa mem interp ir frontend backend runtime)
  add_subdirectory(${POYO_ROOT}/src/${m} ${CMAKE_BINARY_DIR}/poyo_${m})
endforeach()

find_package(Threads REQUIRED)
add_executable(oracle_diff oracle_diff.cpp)
poyo_defaults(oracle_diff)
target_include_directories(oracle_diff PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../dolphin_oracle
                           ${CMAKE_CURRENT_SOURCE_DIR}/../bench)
target_link_libraries(oracle_diff PRIVATE poyo_runtime poyo_ir poyo_interp poyo_mem poyo_isa poyo_base
                      Threads::Threads)
