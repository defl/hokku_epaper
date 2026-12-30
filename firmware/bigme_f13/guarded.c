#if HOKKU_GUARDED
#include "guarded.h"

#include <stdio.h>
#include <string.h>
#include "board.h"
#include "driver/chip/hal_wakeup.h"
#include "driver/chip/hal_wdg.h"
#include "image/flash.h"
#include "image/image.h"
#include "kernel/os/os.h"
#include "pm/pm.h"
#include "pm.h"
#include "rescue.h"
#include "trial_fetch.h"
#include "trial_join.h"

/* A single console owns this after startup. The selector is stock while we
 * do anything fallible (including connecting, downloading and refreshing).
 * Only a successful timer arm earns another slot-1 boot. A cold start or
 * aborted suspend must not turn into a loop of immediate display updates. */
#if HOKKU_STATE_ADDR != 0x501000U
#error "Guarded wake records require the second private F13 sector"
#endif
static volatile int idle;
static int proof;

enum { CHECK_FIRST = 1, CHECK_SECOND, PROVEN, DAILY };
#define CHECK_SLEEP 45U
#define MIN_SLEEP 300U
#define RETRY_SLEEP 1800U

/* Separate sector from the credentials. Each valid word has a distinct tag,
 * a mode and its complement. Only timer boots consume an outstanding lease. */
static int mode_record(int set)
{
    uint32_t want = 0xf1350000U | ((unsigned)set << 8) | (unsigned)(set ^ 255);
    uint32_t got = 0;
    if (set && (!hokku_trial_io_ready() ||
                flash_get_erase_block(0, HOKKU_STATE_ADDR, 4096) != 4096 ||
                flash_erase(0, HOKKU_STATE_ADDR, 4096) != 0 ||
                !hokku_trial_io_ready() ||
                flash_write(0, HOKKU_STATE_ADDR, &want, sizeof(want)) != sizeof(want)))
        return 0;
    int valid = flash_read(0, HOKKU_STATE_ADDR, &got, sizeof(got)) == sizeof(got);
    unsigned mode = (got >> 8) & 255U;
    if (!valid || (set && want != got) || (got >> 16) != 0xf135U ||
        (got & 255U) != (mode ^ 255U) || mode < CHECK_FIRST || mode > DAILY)
        return 0;
    return (int)mode;
}

static int select_slot(image_seq_t slot)
{
    image_cfg_t cfg = { .seq = slot, .state = IMAGE_STATE_VERIFIED };
    return image_set_cfg(&cfg) == 0 && image_get_cfg(&cfg) == 0 &&
           cfg.state == IMAGE_STATE_VERIFIED && cfg.seq == slot;
}

static void suspend_for(unsigned seconds)
{
    if (!hokku_trial_io_ready() || image_check_sections(0) != IMAGE_VALID ||
        HAL_Wakeup_SetTimer_Sec(seconds) != 0) {
        printf("GUARD timer refused\n");
        return;
    }
    printf("GUARD sleeping %u s\n", seconds);
    OS_MSleep(80);
    if (select_slot(1))
        pm_enter_mode(PM_MODE_HIBERNATION); /* successful wake is a full boot */
    /* A failed write may have succeeded despite reporting an error. Never
     * reboot into an uncertain selector or re-enter sleep from this path. */
    if (!hokku_trial_io_ready() && !select_slot(0))
        hokku_rescue_enter_brom();
    printf("GUARD suspend failed; stock selected\n");
}

static int connected(char *url)
{
    if (hokku_guarded_load(url) != 0)
        return 0;
    for (unsigned i = 0; i < 100; ++i) {
        if (hokku_trial_online())
            return 1;
        OS_MSleep(250);
    }
    return 0;
}

static void check_wake(int step)
{
    char url[64];
    if (!connected(url) || hokku_trial_fetch(url, 0) != 0 || !hokku_trial_io_ready()) {
        printf("GUARD probe failed\n");
        return;
    }
    int next = step + 1;
    if (mode_record(next) != next) {
        printf("GUARD record failed\n");
        return;
    }
    printf("GUARD probe %d OK\n", step);
    if (next == PROVEN) {
        proof = 1;
        printf("GUARD two wakes passed; stock selected\n");
        return;
    }
    suspend_for(CHECK_SLEEP);
}

static void daily(int installing)
{
    char url[64];
    unsigned sleep_s = 0;
    int result = connected(url) ? hokku_guarded_fetch(url, &sleep_s) : -1;
    printf("GUARD daily %s\\n", result == 0 ? "REFRESHED" : result == 1 ? "KEEP" : "FAILED");
    if (installing && (result != 0 || mode_record(DAILY) != DAILY)) {
        printf("GUARD not installed\n");
        return;
    }
    if (result < 0 || !sleep_s)
        sleep_s = RETRY_SLEEP;
    if (sleep_s < MIN_SLEEP)
        sleep_s = MIN_SLEEP;
    if (sleep_s > HOKKU_HIBERNATE_MAX_S)
        sleep_s = HOKKU_HIBERNATE_MAX_S;
    suspend_for(sleep_s);
}

void guarded_boot(void)
{
    if (!hokku_trial_io_ready())
        return;
    int mode = mode_record(0);
    int timer = hokku_rescue_is_hibernation_wake() &&
                (HAL_Wakeup_GetEvent() & PM_WAKEUP_SRC_WKTIMER);
    printf("GUARD boot timer=%d mode=%d\n", timer, mode);
    if (timer && (mode == CHECK_FIRST || mode == CHECK_SECOND))
        check_wake(mode);
    else if (timer && mode == DAILY)
        daily(0);
    /* No autonomous work on a cold boot. A second restart goes to OEM.
     * A new session must prove both timer wakes before an install. */
    idle = 1;
    printf("GUARD idle; stock selected\n");
}

int guarded_idle(void)
{
    return idle;
}

int guarded_command(const char *command)
{
    if (!idle || !hokku_trial_io_ready())
        return -1;
    if (!strcmp(command, "wakecheck")) {
        proof = 0;
        check_wake(0);
    } else if (!strcmp(command, "install") && proof && mode_record(0) == PROVEN) {
        proof = 0;
        daily(1);
    } else if (!strcmp(command, "stock")) {
        HAL_WDG_Reboot(); /* slot 0 has just been read back */
    } else if (!strncmp(command, "save ", 5)) {
        proof = 0;
        return hokku_guarded_save(command + 5);
    } else {
        return -1;
    }
    return 0;
}
#endif
