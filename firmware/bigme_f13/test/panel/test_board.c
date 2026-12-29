/*
 * test_board.c — hokku_battery_mv() (board.c) against the simulated ADC.
 *
 * The F13 pack sense is PA14 = ADC channel 4, never the SoC's VBAT rail. A
 * failed or out-of-range conversion reads as 0, which the shared frame-state
 * builder drops; the ADC is released after every reading.
 */
#include <stdint.h>

#include "board.h"
#include "check.h"
#include "sim.h"

static uint32_t read_raw(uint32_t raw)
{
    sim.adc_raw = raw;
    return hokku_battery_mv();
}

static int no_gpio_touched(void)
{
    for (int p = 0; p < GPIO_PORT_NUM; ++p)
        for (int n = 0; n < GPIO_PIN_NUM; ++n)
            if (sim.pins[p][n].inits || sim.pins[p][n].writes || sim.pins[p][n].reads)
                return 0;
    return 1;
}

static void test_reading(void)
{
    sim_reset();
    uint32_t mv = read_raw(1575);
    CHECK(sim.adc_channel == ADC_CHANNEL_4, "adc: reads PA14 (channel 4), not VBAT");
    CHECK(mv >= 4195 && mv <= 4210, "adc: raw 1575 reads about 4.2 V on the F13 divider scale");
    CHECK(sim.adc_inits == 1 && sim.adc_deinits == 1 && !sim.adc_open,
          "adc: released after the reading");
    CHECK(read_raw(0) == 0, "adc: raw 0 is 0 mV");
    CHECK(read_raw(2000) > 4200, "adc: not clamped at the F7's 4.2 V");

    uint32_t prev = 0;
    int monotonic = 1, fine_steps = 1;
    for (uint32_t raw = 1; raw <= 4095; ++raw) {
        uint32_t v = read_raw(raw);
        if (v < prev)
            monotonic = 0;
        if (v - prev > 3)
            fine_steps = 0;
        prev = v;
    }
    CHECK(monotonic, "adc: monotonic over the 12-bit range (no u32 overflow)");
    CHECK(fine_steps, "adc: keeps ~2.7 mV per count");
    CHECK(prev > 10000, "adc: full scale is above 10 V, not wrapped");
    CHECK(sim.adc_inits == sim.adc_deinits && !sim.adc_open, "adc: every reading released");
    CHECK(no_gpio_touched(), "adc: no GPIO touched (the HAL muxes PA14)");
}

static void test_errors(void)
{
    sim_reset();
    sim.adc_init_result = HAL_ERROR;
    CHECK(read_raw(1575) == 0, "adc: init failure reads 0");
    CHECK(sim.adc_convs == 0 && !sim.adc_open, "adc: no conversion after a failed init");

    sim_reset();
    sim.adc_conv_result = HAL_TIMEOUT;
    CHECK(read_raw(1575) == 0, "adc: conversion timeout reads 0");
    CHECK(sim.adc_deinits == 1 && !sim.adc_open, "adc: released after a failed conversion");

    sim_reset();
    CHECK(read_raw(4096) == 0, "adc: 13-bit value rejected");
    CHECK(read_raw(UINT32_MAX) == 0, "adc: garbage value rejected, not wrapped");
    CHECK(sim.adc_inits == 2 && sim.adc_deinits == 2, "adc: released after rejected values");
}

int main(void)
{
    test_reading();
    test_errors();
    sim_reset();
    return CHECK_DONE();
}
