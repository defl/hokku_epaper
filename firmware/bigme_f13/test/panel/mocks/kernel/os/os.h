#pragma once
#include <stdint.h>

typedef uint32_t OS_Time_t;

/* Advances the simulated clock (sim.c); never sleeps on the host. */
void OS_MSleep(OS_Time_t msec);
