cmake_minimum_required(VERSION 3.16)
project(hokku_common_xr872_tests C)
set(CMAKE_C_STANDARD 11)

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Catch missing stubs at compile time rather than as silent linker failures.
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Werror=implicit-function-declaration -Wall)
endif()

# Tests for the XR872 helpers that need no screen: each #include-s the unit
# under test. mocks/ is the shared XR872 SDK mock set (also used by the
# screens' test/host suites); mocks_rescue/ is the rescue hatch's own.
add_executable(test_image_target test_image_target.c)
target_include_directories(test_image_target PRIVATE mocks . ../../all ..)

add_executable(test_rescue test_rescue.c)
target_include_directories(test_rescue PRIVATE mocks_rescue ../../all ..)

enable_testing()
add_test(NAME image_target COMMAND test_image_target)
add_test(NAME rescue       COMMAND test_rescue)
