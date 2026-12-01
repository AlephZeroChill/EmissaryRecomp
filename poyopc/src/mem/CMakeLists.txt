# Guest memory, executable memory, dirty tracking and snapshots. Explicit source lists, no globbing.
if(WIN32)
  set(POYO_MEM_PLATFORM_SOURCES vm_win.cpp)
else()
  set(POYO_MEM_PLATFORM_SOURCES vm_posix.cpp)
endif()
poyo_library(poyo_mem SOURCES
  test_window.cpp
  guest_memory.cpp
  exec_memory.cpp
  snapshot.cpp
  ${POYO_MEM_PLATFORM_SOURCES}
DEPS poyo_base)

if(POYO_BUILD_TESTS)
  find_package(Threads REQUIRED)
  poyo_test(poyo_mem_guest_tests SOURCES ${POYO_ROOT}/tests/mem_guest_tests.cpp DEPS poyo_mem)
  poyo_test(poyo_mem_exec_tests SOURCES ${POYO_ROOT}/tests/mem_exec_tests.cpp DEPS poyo_mem Threads::Threads)
  poyo_test(poyo_mem_snapshot_tests SOURCES ${POYO_ROOT}/tests/mem_snapshot_tests.cpp DEPS poyo_mem)
  # Timing report (prints save / restore times; fails only on wrong results).
  poyo_test(poyo_mem_snapshot_bench SOURCES ${POYO_ROOT}/tests/mem_snapshot_bench.cpp DEPS poyo_mem)
endif()
