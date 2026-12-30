#pragma once

void led_init(void);
void led_park_for_sleep(void);
void led_set_off(void);
void led_set_red(void);
/* Thread context only: a high input is qualified over 20 ms. */
int led_usb_present(void);
