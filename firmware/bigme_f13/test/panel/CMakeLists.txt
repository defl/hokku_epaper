# Bigme F13 panel/LED/battery driver tests (epd.c, led.c, board.c) on a
# simulated board: mocks/ stands in for the XR872 SDK headers and sim.c turns
# the GPIO calls into wire-level panel transactions. No SDK needed.
#
# Standalone:  cmake -B build . && cmake --build build && ctest --test-dir build
# Or add_subdirectory() it from firmware/bigme_f13/test/host.
cmake_minimum_required(VERSION 3.16)
project(hokku_bigme_f13_panel_tests C)
set(CMAKE_C_STANDARD 11)

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(F13_DIR    ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../common)

add_library(f13_panel_sim STATIC
    sim.c
    ${COMMON_DIR}/all/text_render.c
)
target_include_directories(f13_panel_sim PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/mocks   # mock XR872 SDK headers (searched first)
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${F13_DIR}                          # epd.h / led.h / board.h (real)
    ${COMMON_DIR}/all                   # messages.h / text_render.h
    ${COMMON_DIR}/xr872                 # log.h
)
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(f13_panel_sim PUBLIC -Wall -Werror=implicit-function-declaration)
endif()

enable_testing()

foreach(unit epd led board)
    add_executable(test_f13_${unit} test_${unit}.c ${F13_DIR}/${unit}.c)
    target_link_libraries(test_f13_${unit} PRIVATE f13_panel_sim)
    add_test(NAME panel_${unit} COMMAND test_f13_${unit})
endforeach()

add_executable(test_f13_epd_diagnostic test_epd.c ${F13_DIR}/epd.c)
target_compile_definitions(test_f13_epd_diagnostic PRIVATE HOKKU_TRIAL_PANEL=1)
target_link_libraries(test_f13_epd_diagnostic PRIVATE f13_panel_sim)
add_test(NAME panel_epd_diagnostic COMMAND test_f13_epd_diagnostic)
