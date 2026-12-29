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
    for (unsigned i = 0; i < sizeof(sim.adc_raw) / sizeof(sim.adc_raw[0]); ++i)
        sim.adc_raw[i] = raw;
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
    CHECK(sim.adc_param.vref_mode == ADC_VREF_MODE_1 &&
          sim.adc_param.mode == ADC_CONTI_CONV && sim.adc_param.freq >= 1000 &&
          sim.adc_param.freq <= 300000 && sim.adc_param.delay > 0,
          "adc: internal 2.5 V reference and long acquisition window for divider");
    CHECK(sim.adc_timeout_ms > 0 && sim.adc_timeout_ms < 1000,
          "adc: combined poll budget under one second");
    CHECK(mv >= 4195 && mv <= 4210, "adc: raw 1575 reads about 4.2 V on the F13 divider scale");
    CHECK(sim.adc_inits == 1 && sim.adc_deinits == 1 && !sim.adc_open,
          "adc: released after the reading");
    CHECK(read_raw(0) == 0, "adc: raw 0 is 0 mV");
    CHECK(read_raw(2000) > 4200, "adc: not clamped at the F7's 4.2 V");
    CHECK(read_raw(1650) == 4401, "adc: 4.4 V F13 charge limit preserved");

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

static void test_noisy_reading(void)
{
    sim_reset();
    /* Two spikes and eight adjacent samples averaging 1575.125 counts.
     * Truncating the average to whole counts would round down to 4201. */
    const uint32_t raw[] = {4095, 1574, 1575, 1576, 1575, 1574, 1575, 0, 1576, 1576};
    for (unsigned i = 0; i < sizeof(raw) / sizeof(raw[0]); ++i)
        sim.adc_raw[i] = raw[i];
    CHECK(hokku_battery_mv() == 4202, "adc: rejects spikes and rounds the filtered voltage once");
    CHECK(read_raw(1443) == 3849, "adc: subsequent readings independent of previous pack level");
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
    sim.adc_conv_result = HAL_TIMEOUT;
    sim.adc_fail_index = 7;
    CHECK(read_raw(1575) == 0 && !sim.adc_open, "adc: no partial average on a late timeout");
    sim.adc_conv_result = HAL_OK;
    CHECK(read_raw(1575) == 4201, "adc: can sample on the next request after timeout");

    sim_reset();
    sim.adc_deinit_result = HAL_ERROR;
    CHECK(read_raw(1575) == 0, "adc: release failure invalidates reading");

    sim_reset();
    CHECK(read_raw(4096) == 0, "adc: 13-bit value rejected");
    CHECK(read_raw(UINT32_MAX) == 0, "adc: garbage value rejected, not wrapped");
    CHECK(sim.adc_inits == 2 && sim.adc_deinits == 2, "adc: released after rejected values");
}

int main(void)
{
    test_reading();
    test_noisy_reading();
    test_errors();
    sim_reset();
    return CHECK_DONE();
}
