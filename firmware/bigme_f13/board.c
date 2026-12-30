#include "board.h"
#include "driver/chip/hal_adc.h"

uint32_t hokku_battery_mv(void)
{
    /* The XR872 EVB HAL muxes just PA14 for ADC4 on each poll. VBAT is
     * the SoC rail. At <=300 kHz the ROM uses its longest acquisition
     * window (2 us), preferable for the divider. Mode 1 is 0..2500 mV. */
    ADC_InitParam p = { .freq = 100000, .delay = 10, .mode = ADC_CONTI_CONV,
                        .vref_mode = ADC_VREF_MODE_1 };
    if (HAL_ADC_Init(&p) != HAL_OK)
        return 0;

    /* As in the SDK ADC example, discard one high and one low sample.
     * A failed conversion invalidates the reading, not just that sample. */
    uint32_t sum = 0, min = 4095, max = 0;
    for (unsigned i = 0; i < 10; ++i) {
        uint32_t raw;
        if (HAL_ADC_Conv_Polling(ADC_CHANNEL_4, &raw, 20) != HAL_OK || raw > 4095U) {
            HAL_ADC_DeInit();
            return 0;
        }
        sum += raw;
        if (raw < min)
            min = raw;
        if (raw > max)
            max = raw;
    }
    if (HAL_ADC_DeInit() != HAL_OK)
        return 0;

    /* Inferred factory scale: 2500/4096 * 118/27 mV per count.
     * Divide the multiplier by eight exactly; the product fits uint32_t.
     * Round only once, and don't clamp the 4.4 V pack at the F7's 4.2 V. */
    return ((sum - min - max) * (295000U / 8U) + 55296U) / 110592U;
}
