#include "led.h"
#include "driver/chip/hal_gpio.h"

/* F13 indicators sink current. PA6 is VBUS sense; PA20 belongs to the panel.
 * PB2 is a charge-status input, not a pin to drive as the SDK board's WP. */
static void indicators(GPIO_WorkMode mode)
{
    GPIO_InitParam pins = { mode, GPIO_DRIVING_LEVEL_1, GPIO_PULL_UP };
    HAL_GPIO_Init(GPIO_PORT_A, GPIO_PIN_12, &pins);
    HAL_GPIO_Init(GPIO_PORT_B, GPIO_PIN_3, &pins);
}

void led_init(void)
{
    GPIO_InitParam input = { GPIOx_Pn_F0_INPUT, GPIO_DRIVING_LEVEL_1, GPIO_PULL_UP };
    HAL_GPIO_Init(GPIO_PORT_A, GPIO_PIN_6, &input);
    HAL_GPIO_Init(GPIO_PORT_B, GPIO_PIN_2, &input);
    indicators(GPIOx_Pn_F1_OUTPUT);
    led_set_off();
}

int led_usb_present(void)
{
    return HAL_GPIO_ReadPin(GPIO_PORT_A, GPIO_PIN_6) == GPIO_PIN_HIGH;
}

void led_set_off(void)
{
    HAL_GPIO_WritePin(GPIO_PORT_A, GPIO_PIN_12, GPIO_PIN_HIGH);
    HAL_GPIO_WritePin(GPIO_PORT_B, GPIO_PIN_3, GPIO_PIN_HIGH);
}

void led_set_red(void)
{
    HAL_GPIO_WritePin(GPIO_PORT_B, GPIO_PIN_3, GPIO_PIN_HIGH);
    HAL_GPIO_WritePin(GPIO_PORT_A, GPIO_PIN_12, GPIO_PIN_LOW);
}

void led_set_green(void)
{
    HAL_GPIO_WritePin(GPIO_PORT_A, GPIO_PIN_12, GPIO_PIN_HIGH);
    HAL_GPIO_WritePin(GPIO_PORT_B, GPIO_PIN_3, GPIO_PIN_LOW);
}

void led_park_for_sleep(void)
{
    indicators(GPIOx_Pn_F0_INPUT);
}
