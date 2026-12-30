#pragma once
#include <stdint.h>

/* Advances the simulated clock (sim.c); never sleeps on the host. */
void HAL_UDelay(uint32_t us);
