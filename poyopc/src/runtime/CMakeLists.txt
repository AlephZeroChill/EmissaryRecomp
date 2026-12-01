# runtime: the Engine (dispatch, code cache, invalidation, hooks, rollback helper). Explicit source lists.
# The host's native backend is linked once its target defines its factory (CreateX64Backend / CreateA64Backend; the
# backend sources are scanned at configure time and re-scanned when they change). Without it, or with
# -DPOYO_RUNTIME_NATIVE=OFF, the engine runs in IR-interpreter mode.
option(POYO_RUNTIME_NATIVE "Link the host's native backend into the runtime when it is available" ON)
set(POYO_RUNTIME_BACKEND "")
if(POYO_HOST_X64)
  set(_poyo_rt_target poyo_backend_x64)
  set(_poyo_rt_factory CreateX64Backend)
else()
  set(_poyo_rt_target poyo_backend_a64)
  set(_poyo_rt_factory CreateA64Backend)
endif()
if(POYO_RUNTIME_NATIVE AND TARGET ${_poyo_rt_target})
  get_target_property(_poyo_rt_srcs ${_poyo_rt_target} SOURCES)
  get_target_property(_poyo_rt_dir ${_poyo_rt_target} SOURCE_DIR)
  foreach(_src IN LISTS _poyo_rt_srcs)
    if(NOT IS_ABSOLUTE ${_src})
      set(_src ${_poyo_rt_dir}/${_src})
    endif()
    if(_src MATCHES "\\.cpp$" AND EXISTS ${_src})
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_src})
      file(STRINGS ${_src} _hit REGEX "${_poyo_rt_factory}\\(\\)[^;]*\\{")
      if(_hit)
        set(POYO_RUNTIME_BACKEND ${_poyo_rt_target})
      endif()
    endif()
  endforeach()
endif()

find_package(Threads REQUIRED)
poyo_library(poyo_runtime SOURCES
  runtime.cpp
  drive.cpp
  rollback.cpp
  portable.cpp
  cache_io.cpp
  disk_cache.cpp
  precompile.cpp
  gqr.cpp
DEPS Threads::Threads poyo_frontend poyo_backend_common poyo_ir poyo_interp poyo_isa poyo_mem poyo_base ${POYO_RUNTIME_BACKEND})
if(POYO_RUNTIME_BACKEND)
  target_compile_definitions(poyo_runtime PRIVATE POYO_RT_HAVE_BACKEND=1)
  message(STATUS "PoyoPC runtime: native backend ${POYO_RUNTIME_BACKEND}")
else()
  message(STATUS "PoyoPC runtime: no native backend for this host yet (IR-interpreter mode only)")
endif()

if(POYO_BUILD_TESTS)
  poyo_test(poyo_runtime_tests SOURCES
    ${POYO_ROOT}/tests/runtime_engine_tests.cpp
    ${POYO_ROOT}/tests/runtime_gqr_tests.cpp
    ${POYO_ROOT}/tests/runtime_test_util.cpp
  DEPS poyo_runtime poyo_interp poyo_mem Threads::Threads)
  poyo_test(poyo_runtime_mt_tests SOURCES
    ${POYO_ROOT}/tests/runtime_mt_tests.cpp
    ${POYO_ROOT}/tests/runtime_test_util.cpp
  DEPS poyo_runtime poyo_interp poyo_mem Threads::Threads)
  # Disk cache / Precompile (the loader target is defined after this directory; target names resolve at generate time).
  foreach(_t runtime_cache_tests runtime_cache_mt_tests runtime_cache_dol_tests)
    poyo_test(poyo_${_t} SOURCES
      ${POYO_ROOT}/tests/${_t}.cpp
      ${POYO_ROOT}/tests/runtime_test_util.cpp
    DEPS poyo_runtime poyo_loader poyo_interp poyo_mem Threads::Threads)
    target_compile_definitions(poyo_${_t} PRIVATE POYO_DISC_DIR="${POYO_ROOT}/../Disc")
  endforeach()
  # Embedding features: hook results and boundaries, the MMIO store handler and the write-gather pipe, reclamation
  # under suspended fibers.
  poyo_test(poyo_runtime_hook_tests SOURCES
    ${POYO_ROOT}/tests/runtime_hook_tests.cpp
    ${POYO_ROOT}/tests/runtime_mmio_tests.cpp
    ${POYO_ROOT}/tests/runtime_pipe_tests.cpp
    ${POYO_ROOT}/tests/runtime_test_util.cpp
  DEPS poyo_runtime poyo_loader poyo_interp poyo_mem Threads::Threads)
  target_compile_definitions(poyo_runtime_hook_tests PRIVATE POYO_DISC_DIR="${POYO_ROOT}/../Disc")
  poyo_test(poyo_runtime_reclaim_tests SOURCES
    ${POYO_ROOT}/tests/runtime_reclaim_tests.cpp
    ${POYO_ROOT}/tests/runtime_test_util.cpp
  DEPS poyo_runtime poyo_interp poyo_mem Threads::Threads)
endif()
