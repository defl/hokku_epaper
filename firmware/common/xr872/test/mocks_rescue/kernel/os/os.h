#pragma once
#include <stdint.h>
typedef uint32_t OS_Time_t;
/* 1 tick = 1 ms; every UART poll advances time by its timeout. */
static OS_Time_t _mock_ticks;
static inline OS_Time_t OS_GetTicks(void) { return _mock_ticks; }
#define OS_TicksToMSecs(t) ((OS_Time_t)(t))
