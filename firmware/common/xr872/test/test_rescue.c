/*
 * Host test for common/xr872/rescue.c (the early rescue hatch glue), against
 * mocks_rescue/. Pins the two properties review found easy to get wrong:
 *   - a hibernation wake is recognised from the SDK's decoded startup state,
 *     never from the PRCM boot argument (SystemInit clears that before main);
 *   - the window is bounded by elapsed time, and the magic reboots to the BROM;
 *   - ROM-on-reset (the trial's guard) reports whether the flag really took.
 */
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include "mocks_rescue/driver/chip/hal_prcm.h"
#include "mocks_rescue/driver/chip/hal_uart.h"
#include "mocks_rescue/kernel/os/os.h"

static jmp_buf g_reboot;
static int     g_rebooted;
void __HAL_WDG_Reboot(void) { g_rebooted = 1; longjmp(g_reboot, 1); }
static inline void __disable_irq(void) { }

#include "../../all/rescue_hatch.c"
#include "../rescue.c"

int32_t HAL_UART_Receive_Poll(UART_ID id, uint8_t *b, int32_t n, uint32_t ms)
{
    (void)id;
    (void)n;
    _mock_ticks += ms ? ms : 1;
    if (_mock_rx_pos >= _mock_rx_len)
        return 0;
    *b = _mock_rx[_mock_rx_pos++];
    return 1;
}

static int g_pass, g_fail;
#define CHECK(c, name) do { if (c) { printf("PASS  %s\n", name); g_pass++; } \
                            else { printf("FAIL  %s\n", name); g_fail++; } } while (0)

static void feed(const char *s)
{
    _mock_rx = (const uint8_t *)s;
    _mock_rx_len = s ? strlen(s) : 0;
    _mock_rx_pos = 0;
    _mock_ticks = 0;
    _mock_tx_len = 0;
    memset(_mock_tx, 0, sizeof(_mock_tx));
    g_rebooted = 0;
    _mock_boot_flag_set = -1;
}

int main(void)
{
    /* Boot argument cleared (as SystemInit leaves it), startup state = wake. */
    _mock_boot_arg = 0;
    _mock_startup_state = SYS_HIBERNATION;
    CHECK(hokku_rescue_is_hibernation_wake(), "wake: recognised from the startup state");
    /* Stale boot argument claiming hibernation on a power-on: not a wake. */
    _mock_boot_arg = PRCM_BOOT_FLAG(PRCM_BOOT_VAL_HIBERNATION);
    _mock_startup_state = SYS_POWERON;
    CHECK(!hokku_rescue_is_hibernation_wake(), "wake: power-on is not a wake");
    CHECK(_mock_boot_arg_reads == 0, "wake: the PRCM boot argument is never read");

    feed(NULL);
    hokku_rescue_hatch(3000);
    CHECK(!g_rebooted && _mock_ticks >= 3000 && _mock_ticks < 3100,
          "window: silence returns after ~the window");
    CHECK(strstr(_mock_tx, "rescue hatch open") != NULL, "window: announces itself");

    feed("garbage\x55\x55upgrade\nhokku:rescue:bro");
    hokku_rescue_hatch(150);
    CHECK(!g_rebooted, "window: near-miss traffic does not reboot");

    feed("noise" HOKKU_RESCUE_MAGIC);
    if (setjmp(g_reboot) == 0)
        hokku_rescue_hatch(3000);
    CHECK(g_rebooted && _mock_boot_flag_set == PRCM_CPUA_BOOT_FROM_SYS_UPDATE,
          "magic: SYS_UPDATE flag set, then the watchdog reboot");
    CHECK(strstr(_mock_tx, HOKKU_RESCUE_ACK) != NULL, "magic: acknowledged before the reboot");
    CHECK(_mock_boot_arg == PRCM_BOOT_FLAG(PRCM_BOOT_VAL_WDG_SYS_RST),
          "magic: boot argument says watchdog system reset, as HAL_WDG_Reboot sets it");

    feed(NULL);
    hokku_rescue_print("hokku: trial: step\r\n");
    CHECK(strcmp(_mock_tx, "hokku: trial: step\r\n") == 0, "print: the whole string goes out");

    _mock_boot_flag_stuck = -1;
    CHECK(hokku_rescue_brom_on_reset(true) &&
          _mock_boot_flag_reg == PRCM_CPUA_BOOT_FROM_SYS_UPDATE,
          "rom-on-reset: armed, the flag reads back SYS_UPDATE");
    CHECK(hokku_rescue_brom_on_reset(false) &&
          _mock_boot_flag_reg == PRCM_CPUA_BOOT_FROM_COLD_RESET,
          "rom-on-reset: disarmed, the flag reads back COLD_RESET");
    _mock_boot_flag_stuck = PRCM_CPUA_BOOT_FROM_COLD_RESET;
    CHECK(!hokku_rescue_brom_on_reset(true), "rom-on-reset: a flag that did not take is reported");
    _mock_boot_flag_stuck = PRCM_CPUA_BOOT_FROM_SYS_UPDATE;
    CHECK(!hokku_rescue_brom_on_reset(false), "rom-on-reset: a flag that will not clear is reported");
    _mock_boot_flag_stuck = -1;

    feed(NULL);
    if (setjmp(g_reboot) == 0)
        hokku_rescue_enter_brom();
    CHECK(g_rebooted && _mock_boot_flag_set == PRCM_CPUA_BOOT_FROM_SYS_UPDATE && _mock_tx_len == 0,
          "enter_brom: SYS_UPDATE and the watchdog reboot, nothing printed");

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
