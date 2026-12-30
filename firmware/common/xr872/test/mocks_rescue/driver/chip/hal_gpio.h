#pragma once
static int _mock_pinmux_reboot_reset;
static inline void HAL_GPIO_PinMuxRebootReset(void) { _mock_pinmux_reboot_reset++; }
