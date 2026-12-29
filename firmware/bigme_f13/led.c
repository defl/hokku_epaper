#include "led.h"
#include "driver/chip/hal_gpio.h"
#include "kernel/os/os.h"

/* Leave PB2/PB3 entirely to the SDK: possible flash WP/HOLD and reset
 * straps, even if this revision also routes charge status or a green LED
 * there. PA20 belongs to the panel, not USB as on the F7. */
void led_init(void)
{
    GPIO_InitParam sense = {GPIOx_Pn_F0_INPUT, GPIO_DRIVING_LEVEL_1, GPIO_PULL_DOWN};
    HAL_GPIO_Init(GPIO_PORT_A, GPIO_PIN_6, &sense);
    led_set_off();
}

int led_usb_present(void)
{
    /* Only a sustained external high on PA6 may hold AUTO awake. A
     * floating pin, a short pulse or an unplug must default to battery. */
    if (HAL_GPIO_ReadPin(GPIO_PORT_A, GPIO_PIN_6) != GPIO_PIN_HIGH)
        return 0;
    for (unsigned i = 0; i < 2; ++i) {
        OS_MSleep(10);
        if (HAL_GPIO_ReadPin(GPIO_PORT_A, GPIO_PIN_6) != GPIO_PIN_HIGH)
            return 0;
    }
    return 1;
}

void led_set_off(void)
{
    /* Release the active-low red indicator rather than driving it high. */
    GPIO_InitParam off = {GPIOx_Pn_F0_INPUT, GPIO_DRIVING_LEVEL_1, GPIO_PULL_UP};
    HAL_GPIO_Init(GPIO_PORT_A, GPIO_PIN_12, &off);
}

void led_set_red(void)
{
    GPIO_InitParam sink = {GPIOx_Pn_F1_OUTPUT, GPIO_DRIVING_LEVEL_1, GPIO_PULL_NONE};
    HAL_GPIO_WritePin(GPIO_PORT_A, GPIO_PIN_12, GPIO_PIN_LOW);
    HAL_GPIO_Init(GPIO_PORT_A, GPIO_PIN_12, &sink);
}

void led_park_for_sleep(void)
{
    led_set_off();
}
