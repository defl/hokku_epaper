/* Host stand-in for the XR872 SDK ADC HAL (implemented in sim.c). VBAT is
 * declared so a driver reading the SoC rail instead of PA14 still compiles and
 * fails the channel check rather than the build. */
#pragma once
#include <stdint.h>
#include "hal_def.h"

typedef enum {
    ADC_CHANNEL_0 = 0, ADC_CHANNEL_1, ADC_CHANNEL_2, ADC_CHANNEL_3, ADC_CHANNEL_4,
    ADC_CHANNEL_5, ADC_CHANNEL_6, ADC_CHANNEL_8 = 8, ADC_CHANNEL_VBAT = ADC_CHANNEL_8,
} ADC_Channel;
typedef enum { ADC_CONTI_CONV = 2, ADC_BURST_CONV = 3 } ADC_WorkMode;
typedef enum { ADC_VREF_MODE_0 = 0, ADC_VREF_MODE_1, ADC_VREF_MODE_2, ADC_VREF_MODE_3 = 6 } ADC_VrefMode;

typedef struct {
    uint32_t     freq;
    uint8_t      delay;
    uint8_t      suspend_bypass;
    ADC_VrefMode vref_mode;
    ADC_WorkMode mode;
} ADC_InitParam;

HAL_Status HAL_ADC_Init(ADC_InitParam *param);
HAL_Status HAL_ADC_DeInit(void);
HAL_Status HAL_ADC_Conv_Polling(ADC_Channel chan, uint32_t *data, uint32_t msec);
