#include "pm.h"

#include "kernel/os/os.h"
#include "driver/chip/hal_wakeup.h"
#include "driver/chip/hal_wdg.h"
#include "pm/pm.h"

#include "log.h"

void hokku_hibernate(uint32_t sleep_s)
{
    if (sleep_s < HOKKU_HIBERNATE_MIN_S)
        sleep_s = HOKKU_HIBERNATE_MIN_S;
    if (sleep_s > HOKKU_HIBERNATE_MAX_S)
        sleep_s = HOKKU_HIBERNATE_MAX_S;
    hlog("hokku: battery mode — hibernating %u s (wake -> full reboot)\n", (unsigned)sleep_s);
    OS_MSleep(60);                             /* let the log line flush over UART */
    if (HAL_Wakeup_SetTimer_Sec(sleep_s) == 0)
        pm_enter_mode(PM_MODE_HIBERNATION);
#if HOKKU_BIGME_F13
    /* A returned suspend or rejected timer must not hammer the panel,
     * selector and radio in a tight cold-boot loop. */
    hlog("hokku: hibernation failed; delaying reboot\n");
    OS_MSleep((sleep_s < 300 ? 300 : sleep_s) * 1000U);
#endif
    HAL_WDG_Reboot();                          /* unreached on success */
}
