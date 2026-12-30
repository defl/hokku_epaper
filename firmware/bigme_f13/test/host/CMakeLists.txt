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

# Build the shared application against SDK mocks in each supported mode.
enable_testing()
foreach(variant f13 f13_trial f13_watchdog f13_panel_guard f13_network_guard
                trial_join trial_fetch guarded_join guarded provision fallback)
    if(variant MATCHES "^(provision|fallback)$")
        add_executable(test_${variant} test_${variant}.c)
        target_compile_definitions(test_${variant} PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=0)
    elseif(variant MATCHES "^(trial_|guarded)")
        add_executable(test_${variant} test_${variant}.c)
        target_compile_definitions(test_${variant} PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1 HOKKU_TRIAL_NETWORK=1)
    else()
        add_executable(test_${variant} test_f13.c)
    endif()
    target_include_directories(test_${variant} PRIVATE
        ../../../common/xr872/test/mocks   # mock XR872 SDK headers (searched first)
        ../../../common/xr872/test         # "mocks/..." includes, mock_image.h
        ../..                              # board.h / hokku_version.h / epd.h / led.h
        ../../../common/all
        ../../../common/xr872
    )
    add_test(NAME ${variant} COMMAND test_${variant})
endforeach()
target_compile_definitions(test_f13 PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=0)
target_compile_definitions(test_f13_trial PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1)
target_compile_definitions(test_f13_watchdog PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1 HOKKU_TRIAL_WATCHDOG=1)
target_compile_definitions(test_f13_panel_guard PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1 HOKKU_TRIAL_PANEL=1)
target_compile_definitions(test_f13_network_guard PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1 HOKKU_TRIAL_NETWORK=1)
foreach(variant guarded guarded_join trial_fetch)
    target_compile_definitions(test_${variant} PRIVATE HOKKU_GUARDED=1)
endforeach()

set_tests_properties(f13_watchdog PROPERTIES TIMEOUT 5)

# The F13 panel/LED/battery driver tests (simulated board), in the same ctest run.
add_subdirectory(../panel panel)
