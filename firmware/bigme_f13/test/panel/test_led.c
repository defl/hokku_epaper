/*
 * test_led.c — led.c against the simulated F13 board (sim.c).
 *
 * The indicators sink current (low = lit). PA6 senses VBUS and PB2 is the
 * charger's status output, so the SoC must only ever read them; PA20 is the
 * panel's MISO and belongs to epd.c.
 */
#include "check.h"
#include "led.h"
#include "sim.h"

#define LED_RED_PORT   GPIO_PORT_A
#define LED_RED_PIN    GPIO_PIN_12
#define LED_GREEN_PORT GPIO_PORT_B
#define LED_GREEN_PIN  GPIO_PIN_3

static int lit(GPIO_Port port, GPIO_Pin pin)
{
    const sim_pin *s = &sim.pins[port][pin];
    return s->configured && s->cfg.mode == GPIOx_Pn_F1_OUTPUT && !s->latch;
}

static int input_only(GPIO_Port port, GPIO_Pin pin)
{
    const sim_pin *s = &sim.pins[port][pin];
    return s->configured && s->cfg.mode == GPIOx_Pn_F0_INPUT && s->writes == 0;
}

static int only_led_pins_touched(void)
{
    for (int p = 0; p < GPIO_PORT_NUM; ++p)
        for (int n = 0; n < GPIO_PIN_NUM; ++n) {
            const sim_pin *s = &sim.pins[p][n];
            int mine = (p == GPIO_PORT_A && (n == 6 || n == 12)) ||
                       (p == GPIO_PORT_B && (n == 2 || n == 3));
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
    CHECK(input_only(GPIO_PORT_B, GPIO_PIN_2), "init: PB2 charge status is an input, never written");
    CHECK(sim.pins[LED_RED_PORT][LED_RED_PIN].cfg.mode == GPIOx_Pn_F1_OUTPUT &&
          sim.pins[LED_GREEN_PORT][LED_GREEN_PIN].cfg.mode == GPIOx_Pn_F1_OUTPUT,
          "init: PA12 and PB3 drive the indicators");
    CHECK(!lit(LED_RED_PORT, LED_RED_PIN) && !lit(LED_GREEN_PORT, LED_GREEN_PIN),
          "init: both indicators end dark");
    CHECK(only_led_pins_touched(), "init: no panel, ADC or other pin touched");
}

static void test_colours(void)
{
    sim_reset();
    led_init();
    sim_clear_log();

    led_set_red();
    CHECK(lit(LED_RED_PORT, LED_RED_PIN) && !lit(LED_GREEN_PORT, LED_GREEN_PIN), "red: PA12 sinks alone");
    led_set_green();
    CHECK(!lit(LED_RED_PORT, LED_RED_PIN) && lit(LED_GREEN_PORT, LED_GREEN_PIN), "green: PB3 sinks alone");
    led_set_red();
    led_set_off();
    CHECK(!lit(LED_RED_PORT, LED_RED_PIN) && !lit(LED_GREEN_PORT, LED_GREEN_PIN), "off: both dark");
    led_set_green();
    led_set_green();
    led_set_red();
    CHECK(sim.led_both_on == 0, "colour changes never light both at once");
    CHECK(input_only(GPIO_PORT_A, GPIO_PIN_6) && input_only(GPIO_PORT_B, GPIO_PIN_2),
          "colour changes leave the sense inputs alone");
    CHECK(only_led_pins_touched(), "colour changes touch only the LED pins");
}

static void test_usb_present(void)
{
    sim_reset();
    led_init();
    sim.ext_driven[GPIO_PORT_A][GPIO_PIN_6] = 1;
    sim.ext_level[GPIO_PORT_A][GPIO_PIN_6] = 1;
    CHECK(led_usb_present() == 1, "usb: VBUS high on PA6 reads as present");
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
    CHECK(sim.pins[GPIO_PORT_A][GPIO_PIN_6].writes == 0, "usb: PA6 never written");
}

static void test_park(void)
{
    sim_reset();
    led_init();
    led_set_green();
    led_park_for_sleep();
    const sim_pin *r = &sim.pins[LED_RED_PORT][LED_RED_PIN];
    const sim_pin *g = &sim.pins[LED_GREEN_PORT][LED_GREEN_PIN];
    CHECK(r->cfg.mode == GPIOx_Pn_F0_INPUT && g->cfg.mode == GPIOx_Pn_F0_INPUT,
          "park: indicator pins released to inputs");
    CHECK(r->cfg.pull == GPIO_PULL_UP && g->cfg.pull == GPIO_PULL_UP &&
          sim_level(LED_RED_PORT, LED_RED_PIN) && sim_level(LED_GREEN_PORT, LED_GREEN_PIN),
          "park: pulled up, so no indicator sinks during sleep");
    CHECK(!lit(LED_RED_PORT, LED_RED_PIN) && !lit(LED_GREEN_PORT, LED_GREEN_PIN), "park: both dark");
    CHECK(input_only(GPIO_PORT_A, GPIO_PIN_6) && input_only(GPIO_PORT_B, GPIO_PIN_2),
          "park: sense inputs untouched");
    CHECK(only_led_pins_touched(), "park: touches only the LED pins");
}

int main(void)
{
    test_init();
    test_colours();
    test_usb_present();
    test_park();
    sim_reset();
    return CHECK_DONE();
}
