/* Bigme F7 board specifics for the shared XR872 application (board.h). */
#include <string.h>

#include "driver/chip/hal_adc.h"

#include "board.h"

/*
 * Battery read on ADC channel 4 (pin PA14) — the pack-sense line the OEM firmware
 * uses (NOT ADC_CHANNEL_VBAT, which reads the SoC's regulated internal rail and was
 * the source of the bogus steady ~2.58 V). Returns mV, or 0 if the ADC failed; the
 * shared frame-state builder drops an implausible reading, like on every board.
 * Channel + scaling confirmed by disassembling the OEM firmware.
 * HAL_ADC_Conv_Polling auto-configures the PA14->CH4 pinmux.
 */
static int g_adc_ready = 0;
uint32_t hokku_battery_mv(void)          /* also used by the `cfg show` diagnostics */
{
    uint32_t data = 0, mv;

    if (!g_adc_ready) {
        ADC_InitParam p;
        memset(&p, 0, sizeof(p));
        p.freq  = 1000000;
        p.delay = 10;
        p.mode  = ADC_CONTI_CONV;
#if (__CONFIG_CHIP_ARCH_VER == 2)
        p.vref_mode = ADC_VREF_MODE_1;
#endif
        if (HAL_ADC_Init(&p) != HAL_OK)
            return 0;
        g_adc_ready = 1;
    }
    if (HAL_ADC_Conv_Polling(ADC_CHANNEL_4, &data, 1000) != HAL_OK)   /* PA14 pack sense, NOT VBAT */
        return 0;
    /* OEM battery scaling (reverse-engineered from the OEM boot partition's
     * adc_voltage_get @VMA 0x20122c): a ratio-1 external channel (2500 mV ref,
     * 12-bit) behind a ~4.37:1 divider on PA14, compiled as
     * (raw*295000/1105920)*10 (= raw * 2.6674). No u32 overflow (4095*295000 <
     * 2^32). Clamp to the 4.2 V charge limit exactly like the OEM. */
    mv = (data * 295000U / 1105920U) * 10U;
    if (mv > 4200U)
        mv = 4200U;
    return mv;
}
