/*
 * test_led.c — led.c against the simulated F13 board (sim.c).
 *
 * PA12 can sink red; PA6 senses VBUS. PB2 and PB3 may still be muxed to
 * the XIP flash. Even configuring them as inputs could disconnect it.
 */
#include "check.h"
#include "led.h"
#include "sim.h"

#define LED_RED_PORT   GPIO_PORT_A
#define LED_RED_PIN    GPIO_PIN_12

static int lit(GPIO_Port port, GPIO_Pin pin)
{
    const sim_pin *s = &sim.pins[port][pin];
    return s->configured && s->cfg.mode == GPIOx_Pn_F1_OUTPUT && !s->latch;
}

static int input_only(GPIO_Port port, GPIO_Pin pin)
{
    const sim_pin *s = &sim.pins[port][pin];
    return s->configured && s->cfg.mode == GPIOx_Pn_F0_INPUT &&
           s->writes == 0 && s->output_enables == 0;
}

static int only_led_pins_touched(void)
{
    for (int p = 0; p < GPIO_PORT_NUM; ++p)
        for (int n = 0; n < GPIO_PIN_NUM; ++n) {
            const sim_pin *s = &sim.pins[p][n];
            int mine = p == GPIO_PORT_A && (n == 6 || n == 12);
            if (!mine && (s->inits || s->writes || s->reads))
                return 0;
        }
    return 1;
}

static void test_init(void)
{
    sim_reset();
    led_init();
    CHECK(input_only(GPIO_PORT_A, GPIO_PIN_6), "init: PA6 VBUS sense is an input, never written");
    CHECK(input_only(LED_RED_PORT, LED_RED_PIN) && sim_level(LED_RED_PORT, LED_RED_PIN),
          "init: PA12 released high without briefly sinking current");
    CHECK(only_led_pins_touched(), "init: no flash, panel, ADC or other pin touched");
}

static void test_red(void)
{
    sim_reset();
    led_init();
    led_set_red();
    CHECK(lit(LED_RED_PORT, LED_RED_PIN), "red: PA12 sinks");
    led_set_off();
    CHECK(!lit(LED_RED_PORT, LED_RED_PIN) && sim_level(LED_RED_PORT, LED_RED_PIN),
          "off: PA12 dark");
    led_set_red();
    CHECK(lit(LED_RED_PORT, LED_RED_PIN), "red: can light again after release");
    CHECK(input_only(GPIO_PORT_A, GPIO_PIN_6), "red: sense input never driven");
    CHECK(only_led_pins_touched(), "red/off: never reclaim PB2 or PB3 from flash");
}

static void test_usb_present(void)
{
    sim_reset();
    led_init();
    CHECK(!led_usb_present(), "usb: disconnected high-impedance PA6 defaults to battery");
    sim.ext_driven[GPIO_PORT_A][GPIO_PIN_6] = 1;
    sim.ext_level[GPIO_PORT_A][GPIO_PIN_6] = 1;
    CHECK(led_usb_present() == 1, "usb: VBUS high on PA6 reads as present");
    CHECK(sim.now_us >= 20000 && sim.now_us < 100000, "usb: sustained high qualified promptly");
    sim.ext_level[GPIO_PORT_A][GPIO_PIN_6] = 0;
    CHECK(led_usb_present() == 0, "usb: VBUS low on PA6 reads as absent");
    /* Charger status and the panel's MISO must not stand in for VBUS. */
    sim.ext_driven[GPIO_PORT_B][GPIO_PIN_2] = 1;
    sim.ext_level[GPIO_PORT_B][GPIO_PIN_2] = 1;
    sim.ext_driven[GPIO_PORT_A][SIM_MISO] = 1;
    sim.ext_level[GPIO_PORT_A][SIM_MISO] = 1;
    CHECK(led_usb_present() == 0, "usb: decided by PA6 alone");
    CHECK(sim.pins[GPIO_PORT_A][SIM_MISO].reads == 0, "usb: PA20 never read");

    led_park_for_sleep();
    sim.ext_level[GPIO_PORT_A][GPIO_PIN_6] = 1;
    CHECK(led_usb_present() == 1, "usb: still sensed after the LEDs are parked");
    sim.usb_release_us = sim.now_us + 15000;
    CHECK(!led_usb_present(), "usb: unplug during qualification cancels the awake override");
    CHECK(!led_usb_present(), "usb: released line cannot keep AUTO awake");
    CHECK(input_only(GPIO_PORT_A, GPIO_PIN_6), "usb: PA6 never driven");
    CHECK(only_led_pins_touched(), "usb: no charge, flash or panel pin used");
}

static void test_park(void)
{
    sim_reset();
    led_init();
    led_set_red();
    led_park_for_sleep();
    const sim_pin *r = &sim.pins[LED_RED_PORT][LED_RED_PIN];
    CHECK(r->cfg.mode == GPIOx_Pn_F0_INPUT && r->cfg.pull == GPIO_PULL_UP &&
          sim_level(LED_RED_PORT, LED_RED_PIN) && !lit(LED_RED_PORT, LED_RED_PIN),
          "park: red released and dark even when lit before sleep");
    CHECK(input_only(GPIO_PORT_A, GPIO_PIN_6), "park: sense input never driven");
    CHECK(only_led_pins_touched(), "park: flash pinmux remains untouched");
}

int main(void)
{
    test_init();
    test_red();
    test_usb_present();
    test_park();
    sim_reset();
    return CHECK_DONE();
}
