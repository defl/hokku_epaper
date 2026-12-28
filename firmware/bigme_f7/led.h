/*
 * LED driver for Bigme F7 (XR872AT)
 *
 * Two LED output pins identified by disassembly of original firmware
 * (01_boot_payload.bin, switch-case handler at 0x002FF0, init at 0x002FA0):
 *   PA12 = RED  LED output (active HIGH)
 *   PB3  = GREEN LED output (active HIGH)
 *
 * USB/charge detect pin (polled loop with CMP at 0x002CD0):
 *   PA20 = power button, LOW while pressed; also read as USB detect (see led.c)
 *
 * Color assignment (red/green swapped in PA12/PB3 at compile time if hardware
 * turns out opposite; set LED_RED_IS_PA12 to 0 to swap):
 */

#ifndef LED_H
#define LED_H

/* Claim PA12/PB3 as LED outputs, both dark. MUST run after platform_init(): the
 * SDK's flash pinmux grabs PB3 as FLASH_HOLD at XIP enable and leaves it driven
 * HIGH. Whether that is what lights the green LED is unconfirmed — see led.c. */
void led_init(void);

/* Park both LED pins as input + pull-down before hibernation, as the OEM does. */
void led_park_for_sleep(void);

/* Turn both LEDs off (default after init). */
void led_set_off(void);

/* Red = actively fetching image + driving EPD. */
void led_set_red(void);

/* Green = USB connected and battery fully charged. */
void led_set_green(void);

/* Returns 1 while PA20 is LOW: USB on some units, a button press on others (led.c).
 * Call button_wait_release() first where a press must not pass for USB. */
int led_usb_present(void);

/* Wait up to 3 s for PA20 to go HIGH. Returns 1 if it did (nothing pressed, or a
 * press that ended), 0 if it stays LOW. */
int button_wait_release(void);

/* Arm the button (PA20 = wakeup IO 6, falling edge) as a second way out of
 * hibernation, next to the wake timer. Call right before hokku_hibernate(). */
void button_arm_wake(void);

#endif /* LED_H */
