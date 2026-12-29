// XR872 early rescue hatch — the hardware side. From tenRabbits' Bigme F7 Pro
// port (Dmitry Novikov), shared by the XR872 screens. The byte matcher is pure C in
// common/all/rescue_hatch.c (host-tested); this file is only the UART polling
// and the reboot into the BROM.
//
// Where it runs: common/xr872/hokku_app.c calls it first thing in
// platform_init_level0 (a trial image arms ROM-on-reset just before it), before
// the flash and image init, the A/B try-boot arm and HAL_Xip_Init, so it works
// even when everything after it (flash init, the boot cfg write, XIP, the SDK
// init, the console, the app) is broken. At that point:
//   - UART0 is already initialised: the SDK's __wrap_main runs stdout_init()
//     (board_uart_init -> HAL_UART_Init, 115200 8N1) before main();
//   - no console RX callback is installed yet (the console starts later), so
//     polling the UART directly is the only reader;
//   - XIP is not mapped yet, so only ROM functions and SRAM code may run. That
//     is enforced at build time, not by hand: common/xr872/tools/check_boot_placement.sh
//     (run by ci-build.sh) walks everything reachable from platform_init_level0
//     in the linked image and fails the build on any XIP callee or unlisted
//     indirect call. HAL_WDG_Reboot() itself is NOT usable here (hal_wdg.o is
//     placed in XIP), so its body is repeated with the ROM primitive underneath.
//   - the waiting loop busy-polls and never blocks, so the scheduler never
//     switches to the idle task (whose hooks could live in XIP).
// A production image has no watchdog running yet while the hatch listens (the
// rollback watchdog starts after it); a trial image's 16 s guard watchdog is
// already running, and its window (5 s) leaves the rest of boot ample time.
#include "rescue.h"

#include "driver/chip/hal_gpio.h"
#include "driver/chip/hal_prcm.h"
#include "driver/chip/hal_uart.h"
#include "driver/chip/system_chip.h"
#include "kernel/os/os.h"

#include "rescue_hatch.h"   /* common/all: the matcher */

/* ROM primitive under HAL_WDG_Reboot (driver/chip/hal_wdg.c); no public header. */
extern void __HAL_WDG_Reboot(void);

/*
 * NOT HAL_PRCM_GetCPUABootArg(): by the time main() runs, SystemInit() ->
 * SysStartupStateInit() (xr872_sdk src/driver/chip/system_chip.c) has already
 * decoded the boot argument into the startup state and reset the argument to 0,
 * so reading it here always says "not a wake". SysGetStartupState() returns the
 * decoded value (libchip system_chip.o, linked into SRAM — not in the .xip list).
 * Pinned by a host test that the mock boot argument is never consulted.
 */
bool hokku_rescue_is_hibernation_wake(void)
{
    return SysGetStartupState() == SYS_HIBERNATION;
}

static void rescue_put(const char *s, int32_t n)
{
    HAL_UART_Transmit_Poll(UART0_ID, (const uint8_t *)s, n);
}

void hokku_rescue_print(const char *s)
{
    int32_t n = 0;

    while (s[n] != '\0')   /* no strlen: keep the pre-XIP callee set minimal */
        n++;
    rescue_put(s, n);
}

bool hokku_rescue_brom_on_reset(bool on)
{
    PRCM_CPUABootFlag want = on ? PRCM_CPUA_BOOT_FROM_SYS_UPDATE
                                : PRCM_CPUA_BOOT_FROM_COLD_RESET;

    HAL_PRCM_SetCPUABootFlag(want);
    return (HAL_PRCM_GetCPUABootFlag() & PRCM_CPUA_BOOT_FLAG_MASK) == (uint32_t)want;
}

// cppcheck-suppress staticFunction ; called from hokku_app.c's trial build (HOKKU_TRIAL=1)
void hokku_rescue_enter_brom(void)
{
    UART_T *uart = HAL_UART_GetInstance(UART0_ID);

    /* Let the acknowledgement leave the FIFO before the reset cuts it. */
    if (uart != NULL) {
        while (!HAL_UART_IsTxEmpty(uart))
            ;
    }
    /* What cmd_upgrade_exec does: boot flag SYS_UPDATE, then a watchdog system
     * reset, which the bootloader turns into "stay in the BROM". The steps are
     * HAL_WDG_Reboot()'s, which cannot be called before XIP is up. */
    HAL_PRCM_SetCPUABootFlag(PRCM_CPUA_BOOT_FROM_SYS_UPDATE);
    __disable_irq();
    HAL_GPIO_PinMuxRebootReset();
    HAL_PRCM_ForceSys3Reset();
    HAL_PRCM_EnableCPUWClk(0);
    HAL_PRCM_SetCPUABootArg(PRCM_BOOT_FLAG(PRCM_BOOT_VAL_WDG_SYS_RST));
    __HAL_WDG_Reboot();
    for (;;)
        ;
}

void hokku_rescue_hatch(uint32_t window_ms)
{
    static const char open_msg[] = "\r\nhokku: rescue hatch open\r\n";
    static const char crlf[]     = "\r\n";
    static const char ack_msg[]  = HOKKU_RESCUE_ACK;
    hokku_rescue_matcher_t m;
    OS_Time_t start = OS_GetTicks();
    uint8_t b;

    hokku_rescue_reset(&m);
    rescue_put(open_msg, (int32_t)(sizeof(open_msg) - 1));

    while (OS_TicksToMSecs(OS_GetTicks() - start) < window_ms) {
        /* 1-byte reads with a short timeout: the elapsed-time check above, not
         * the number of reads, bounds the window, so a host that floods the
         * line does not shorten it. */
        if (HAL_UART_Receive_Poll(UART0_ID, &b, 1, 5) != 1)
            continue;
        if (hokku_rescue_feed(&m, b)) {
            rescue_put(crlf, (int32_t)(sizeof(crlf) - 1));
            rescue_put(ack_msg, (int32_t)(sizeof(ack_msg) - 1));
            rescue_put(crlf, (int32_t)(sizeof(crlf) - 1));
            hokku_rescue_enter_brom();
        }
    }
}
