# gc_host: a GameCube disc booted on Poyo with the hardware emulated at the register level (README.md).
# gc_machine is the machine itself (CPU loop, devices, AX, GX walker), for any front end: the gc_host tool here, and
# Emissary's runtime (its GameCube mode, wiicompiled/runtime/src/gamecube_mode.cpp).
add_library(gc_machine STATIC machine.cpp video.cpp io.cpp audio.cpp ax.cpp gx_fifo.cpp)
poyo_defaults(gc_machine)
find_package(Threads REQUIRED)
target_include_directories(gc_machine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(gc_machine PUBLIC poyo_runtime poyo_mem poyo_base Threads::Threads)

if(NOT POYO_BUILD_TOOLS)
  return()
endif()

add_executable(gc_host main.cpp)
poyo_defaults(gc_host)
target_link_libraries(gc_host PRIVATE gc_machine)

# The DSP coefficient ROM the AX voices' polyphase resampling reads (gc_host also looks next to itself).
set(GC_HOST_DSP_COEF "${POYO_ROOT}/../wiicompiled/runtime/assets/dsp/dsp_coef.bin")
if(NOT EXISTS "${GC_HOST_DSP_COEF}")
  set(GC_HOST_DSP_COEF "")
endif()
target_compile_definitions(gc_host PRIVATE GC_HOST_DSP_COEF="${GC_HOST_DSP_COEF}")

# Playable: a window drawn by Aurora, sound and controllers through SDL (Aurora's own build: SDL3 and its other
# dependencies are fetched on configure).
option(GC_HOST_LIVE "gc_host: a window, sound and controllers through Aurora" OFF)
if(GC_HOST_LIVE)
  set(GC_HOST_AURORA_DIR "${POYO_ROOT}/../wiicompiled/aurora-main" CACHE PATH "Aurora's source tree")
  set(AURORA_BUILD_DFF_RUNNER OFF CACHE BOOL "" FORCE)
  set(AURORA_ENABLE_CARD OFF CACHE BOOL "" FORCE)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST OFF CACHE BOOL "" FORCE)
  set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
  add_subdirectory("${GC_HOST_AURORA_DIR}" "${CMAKE_BINARY_DIR}/aurora" EXCLUDE_FROM_ALL)
  target_sources(gc_host PRIVATE live.cpp)
  target_compile_definitions(gc_host PRIVATE GC_HOST_LIVE=1)
  target_link_libraries(gc_host PRIVATE aurora::core aurora::gx aurora::pad aurora::vi aurora::si aurora::mtx)
endif()

if(POYO_BUILD_TESTS)
  poyo_test(gc_host_gx_fifo_tests SOURCES gx_fifo_tests.cpp gx_fifo.cpp)
  target_include_directories(gc_host_gx_fifo_tests PRIVATE ${POYO_ROOT}/tests ${CMAKE_CURRENT_SOURCE_DIR})
  poyo_test(gc_host_ax_tests SOURCES ax_tests.cpp ax.cpp)
  target_include_directories(gc_host_ax_tests PRIVATE ${POYO_ROOT}/tests ${CMAKE_CURRENT_SOURCE_DIR})
endif()
