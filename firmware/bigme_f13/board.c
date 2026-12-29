#include "board.h"
#include "driver/chip/hal_adc.h"

uint32_t hokku_battery_mv(void)
{
    /* PA14 is the divider output. ADC_CHANNEL_VBAT measures the SoC rail. */
    ADC_InitParam p = { .freq = 500000, .delay = 10, .mode = ADC_CONTI_CONV,
                        .vref_mode = ADC_VREF_MODE_1 };
    uint32_t raw = 0;
    if (HAL_ADC_Init(&p) != HAL_OK)
        return 0;
    HAL_Status status = HAL_ADC_Conv_Polling(ADC_CHANNEL_4, &raw, 1000);
    HAL_ADC_DeInit();
    if (status != HAL_OK || raw > 4095U)
        return 0;
    /* F13 divider scale; keep mV resolution and do not clip to the F7 pack. */
    return (raw * 295000U + 55296U) / 110592U;
}
