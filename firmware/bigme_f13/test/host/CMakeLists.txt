cmake_minimum_required(VERSION 3.16)
project(hokku_bigme_f13_tests C)
set(CMAKE_C_STANDARD 11)

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Catch missing stubs at compile time rather than as silent linker failures.
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Werror=implicit-function-declaration)
endif()

# test_f13.c #include-s the shared XR872 application (common/xr872/hokku_app.c)
# and its helpers as one translation unit, built as the Bigme F13, against the
# shared SDK mocks (common/xr872/test/mocks). Built twice: the production image
# and the serial-only trial image (HOKKU_TRIAL=1), whose build includes none of
# the network, panel, LED, config or state headers, mocks or sources.
foreach(variant f13 f13_trial)
    add_executable(test_${variant} test_f13.c)
    target_include_directories(test_${variant} PRIVATE
        ../../../common/xr872/test/mocks   # mock XR872 SDK headers (searched first)
        ../../../common/xr872/test         # "mocks/..." includes, mock_image.h
        ../..                              # board.h / hokku_version.h / epd.h / led.h
        ../../../common/all
        ../../../common/xr872
    )
endforeach()
target_compile_definitions(test_f13 PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=0)
target_compile_definitions(test_f13_trial PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1)

enable_testing()
add_test(NAME f13       COMMAND test_f13)
add_test(NAME f13_trial COMMAND test_f13_trial)

# The F13 panel/LED/battery driver tests (simulated board), in the same ctest run.
add_subdirectory(../panel panel)
