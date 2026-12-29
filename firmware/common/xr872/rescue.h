// XR872 early rescue hatch — see rescue.c. Shared by the XR872 screens.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Listening windows. A cold start (power-on, a long-press, a watchdog or
// software reset) gets a long one: on a long-press power-up the CH340 itself
// only enumerates ~0.8-1.4 s after the board powers, and a host has to open the
// port and start sending after that. A hibernation wake gets a short one: it
// happens on every scheduled refresh on battery, where no host is attached. That
// a host which IS attached keeps the port across a wake (CH340 stays powered),
// so a tool already sending still catches a short window, is an assumption —
// NOT measured.
#define HOKKU_RESCUE_WINDOW_COLD_MS  3000U
#define HOKKU_RESCUE_WINDOW_WAKE_MS   150U
// A trial image (HOKKU_TRIAL) never hibernates, and its first boot is the one
// boot a host is watching: the window opens before the flash is even
// initialised, closer to power-up than a production image's, so it gets more
// room for the CH340 to enumerate and the host to open the port. Its 16 s
// watchdog leaves the rest of level0 and the SDK init ample time.
#define HOKKU_RESCUE_WINDOW_TRIAL_MS 5000U

// Which window this boot gets: hibernation_wake comes from the SDK's decoded
// startup state (SysGetStartupState() == SYS_HIBERNATION). The raw PRCM boot
// argument is useless here: SystemInit() decodes it and clears it before main().
static inline uint32_t hokku_rescue_window_ms(bool hibernation_wake)
{
    return hibernation_wake ? HOKKU_RESCUE_WINDOW_WAKE_MS : HOKKU_RESCUE_WINDOW_COLD_MS;
}

// True when this boot is a hibernation wake, per SysGetStartupState() ==
// SYS_HIBERNATION. Trap: NOT the PRCM boot argument — SystemInit() decodes and
// clears it before main(), so it always reads 0 here (see rescue.c; pinned by
// firmware/common/xr872/test/test_rescue.c).
bool hokku_rescue_is_hibernation_wake(void);

// Write a NUL-terminated string to the console UART by polling. For the boot
// path before XIP is up (no printf there): ROM and SRAM code only.
void hokku_rescue_print(const char *s);

// Arm (on) or disarm the ROM download mode on the next reset: the CPUA boot
// flag SYS_UPDATE, which the boot ROM turns into "stay in the download mode"
// on a watchdog reset (what `upgrade` and the bootloader's own load-failure
// path use). Reads the flag back; true when it now holds the value asked for.
// A power cut clears it. That a watchdog TIMEOUT reset keeps it as a
// watchdog reboot does is inferred from the SDK, not measured.
bool hokku_rescue_brom_on_reset(bool on);

// Reboot into the ROM download mode (prints nothing): boot flag SYS_UPDATE,
// then a watchdog system reset. Never returns. Pre-XIP safe.
void hokku_rescue_enter_brom(void) __attribute__((noreturn));

// Listen on the console UART (UART0) for window_ms. On HOKKU_RESCUE_MAGIC:
// answer HOKKU_RESCUE_ACK, set the boot flag to SYS_UPDATE and reset through
// the watchdog — the bootloader then stays in the BROM (exactly what the
// `upgrade` console command does). Returns only when the window passed without
// the magic. Safe in platform_init_level0 before XIP is up: it calls only ROM
// functions and code linked into SRAM, and never blocks (no idle task, no
// XIP-resident hooks run while it waits).
void hokku_rescue_hatch(uint32_t window_ms);
