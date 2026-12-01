# x86-64 backend (xbyak, vendored header-only in third_party/xbyak, used in no-exception mode).
if(NOT POYO_HOST_X64)
  return()
endif()

poyo_library(poyo_backend_x64 SOURCES
  x64_asm.cpp
  x64_emit.cpp
  x64_emit_fp.cpp
  x64_emit_psq.cpp
  x64_backend.cpp
DEPS poyo_backend_common poyo_ir poyo_mem poyo_isa poyo_base)
target_include_directories(poyo_backend_x64 SYSTEM PRIVATE ${POYO_ROOT}/third_party/xbyak)
target_compile_definitions(poyo_backend_x64 PRIVATE XBYAK_NO_EXCEPTION)

if(POYO_BUILD_TESTS)
  set(POYO_X64_TEST_SUPPORT
    ${POYO_ROOT}/tests/backend_x64_test_support.cpp
    ${POYO_ROOT}/tests/ir_test_support.cpp)
  foreach(t IN ITEMS poyo_backend_x64_ops_tests poyo_backend_x64_fp_tests
                     poyo_backend_x64_flow_tests poyo_backend_x64_fuzz_tests)
    string(REPLACE "poyo_" "" src_stem "${t}")
    poyo_test(${t} SOURCES ${POYO_ROOT}/tests/${src_stem}.cpp ${POYO_X64_TEST_SUPPORT}
    DEPS poyo_backend_x64)
    target_include_directories(${t} SYSTEM PRIVATE ${POYO_ROOT}/third_party/xbyak)
    target_compile_definitions(${t} PRIVATE XBYAK_NO_EXCEPTION)
  endforeach()
endif()

# End to end through the frontend (when it is built): real PPC programs, native vs the reference interpreter.
if(POYO_BUILD_TESTS AND TARGET poyo_frontend)
  poyo_test(poyo_backend_x64_e2e_tests SOURCES
    ${POYO_ROOT}/tests/backend_x64_e2e_tests.cpp ${POYO_X64_TEST_SUPPORT}
    ${POYO_ROOT}/tools/dolphin_oracle/case_gen.cpp
  DEPS poyo_backend_x64 poyo_frontend)
  target_include_directories(poyo_backend_x64_e2e_tests PRIVATE ${POYO_ROOT}/tools/dolphin_oracle)
  target_include_directories(poyo_backend_x64_e2e_tests SYSTEM PRIVATE ${POYO_ROOT}/third_party/xbyak)
  target_compile_definitions(poyo_backend_x64_e2e_tests PRIVATE XBYAK_NO_EXCEPTION)
endif()

# The AArch64 end-to-end test (families and Brawl's main.dol functions, natively) built for this backend. POSIX only
# (it makes the guard page readable with mprotect).
if(POYO_BUILD_TESTS AND TARGET poyo_frontend AND NOT WIN32)
  poyo_test(poyo_backend_x64_dol_tests SOURCES
    ${POYO_ROOT}/tests/backend_a64_e2e_tests.cpp
    ${POYO_ROOT}/tests/frontend_test_util.cpp
    ${POYO_ROOT}/tools/dolphin_oracle/case_gen.cpp
  DEPS poyo_backend_x64 poyo_frontend poyo_interp poyo_mem poyo_isa)
  target_include_directories(poyo_backend_x64_dol_tests PRIVATE ${POYO_ROOT}/tools/dolphin_oracle)
  target_compile_definitions(poyo_backend_x64_dol_tests PRIVATE POYO_E2E_X64 POYO_DISC_DIR="${POYO_ROOT}/../Disc")
endif()
