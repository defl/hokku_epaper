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
# shared SDK mocks (common/xr872/test/mocks). Trial variants do not link
# the production refresh thread, network or persistent config.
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
endforeach()
target_compile_definitions(test_f13 PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=0)
target_compile_definitions(test_f13_trial PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1)
target_compile_definitions(test_f13_watchdog PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1 HOKKU_TRIAL_WATCHDOG=1)
target_compile_definitions(test_f13_panel_guard PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1 HOKKU_TRIAL_PANEL=1)
target_compile_definitions(test_f13_network_guard PRIVATE HOKKU_BIGME_F13=1 HOKKU_TRIAL=1 HOKKU_TRIAL_NETWORK=1)
foreach(variant guarded guarded_join trial_fetch)
    target_compile_definitions(test_${variant} PRIVATE HOKKU_GUARDED=1)
endforeach()

enable_testing()
add_test(NAME f13       COMMAND test_f13)
add_test(NAME f13_trial COMMAND test_f13_trial)
add_test(NAME f13_watchdog COMMAND test_f13_watchdog)
set_tests_properties(f13_watchdog PROPERTIES TIMEOUT 5)
add_test(NAME f13_panel_guard COMMAND test_f13_panel_guard)
add_test(NAME f13_network_guard COMMAND test_f13_network_guard)
add_test(NAME trial_join COMMAND test_trial_join)
add_test(NAME trial_fetch COMMAND test_trial_fetch)
add_test(NAME guarded_join COMMAND test_guarded_join)
add_test(NAME guarded COMMAND test_guarded)
add_test(NAME provision COMMAND test_provision)
add_test(NAME fallback COMMAND test_fallback)

# The F13 panel/LED/battery driver tests (simulated board), in the same ctest run.
add_subdirectory(../panel panel)
