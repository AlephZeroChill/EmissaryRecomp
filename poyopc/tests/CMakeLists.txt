# Cross-module tests. Module tests live beside their modules' CMakeLists (poyo_test in src/<module>/).
poyo_test(poyo_smoke_tests SOURCES smoke_tests.cpp DEPS poyo_base poyo_mem)
