#pragma once
#include <stdint.h>

static inline void HAL_PRCM_SetWakeupDebClk0(uint8_t val) { (void)val; }
static inline void HAL_PRCM_SetWakeupIOxDebSrc(uint8_t ioIndex, uint8_t val)
{ (void)ioIndex; (void)val; }
static inline void HAL_PRCM_SetWakeupIOxDebounce(uint8_t ioIndex, uint8_t val)
{ (void)ioIndex; (void)val; }
