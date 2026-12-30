/* Minimal test framework, as in firmware/common/all/test. */
#pragma once
#include <stdio.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, name) do {                                      \
    if (cond) { printf("PASS  %s\n", name); g_pass++; }            \
    else       { printf("FAIL  %s  (%s:%d)\n", name, __FILE__, __LINE__); g_fail++; } \
} while (0)

#define CHECK_DONE() (printf("\n%d passed, %d failed\n", g_pass, g_fail), g_fail ? 1 : 0)
