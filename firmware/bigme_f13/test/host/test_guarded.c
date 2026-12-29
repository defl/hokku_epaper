/* Run the timer leases across simulated resets, keeping the mode sector and
 * the selection but discarding the volatile proof. */
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "board.h"
#include "driver/chip/hal_wakeup.h"
#include "image/flash.h"
#include "image/image.h"
#include "pm/pm.h"
#include "rescue.h"
#include "trial_join.h"
#include "trial_fetch.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static jmp_buf sleeping;
static uint32_t state = UINT32_MAX;
static int writes, probes, displays, fail_timer, fail_pm, bad_readback, suspend_calls;
static int online = 1, daily_result;
static unsigned server_delay;
static int arm(unsigned sec) { _mock_wakeup_timer_sec = sec; return fail_timer; }
static int enter(int mode)
{
    CHECK(mode == PM_MODE_HIBERNATION && _mock_image_cfg.seq == 1 &&
          _mock_image_cfg.state == IMAGE_STATE_VERIFIED);
    ++suspend_calls;
    if (!fail_pm)
        longjmp(sleeping, 1);
    return -1;
}
static int erase(unsigned f, unsigned a, unsigned n)
{
    CHECK(!f && a == HOKKU_STATE_ADDR && n == 4096 && hokku_trial_io_ready());
    state = UINT32_MAX;
    return 0;
}
static unsigned write_mode(unsigned f, unsigned a, const void *src, unsigned n)
{
    CHECK(!f && a == HOKKU_STATE_ADDR && n == 4 && state == UINT32_MAX);
    memcpy(&state, src, n);
    ++writes;
    return n;
}
static unsigned read_mode(unsigned f, unsigned a, void *dst, unsigned n)
{
    CHECK(!f && a == HOKKU_STATE_ADDR && n == 4);
    uint32_t value = state ^ bad_readback;
    memcpy(dst, &value, n);
    return n;
}
#define flash_get_erase_block(f,a,n) (4096)
#define flash_read read_mode
#define flash_write write_mode
#define flash_erase erase
#define pm_enter_mode enter
#define HAL_Wakeup_SetTimer_Sec arm
#include "../../guarded.c"

bool hokku_rescue_is_hibernation_wake(void) { return _mock_wakeup_event != 0; }
void hokku_rescue_enter_brom(void) { abort(); }
int hokku_trial_io_ready(void) { return _mock_image_cfg.seq == 0; }
int hokku_guarded_load(char url[64]) { strcpy(url, "saved"); return 0; }
int hokku_guarded_save(const char *url) { return *url ? 0 : -1; }
int hokku_trial_online(void) { return online; }
int hokku_trial_fetch(const char *args, int display)
{
    CHECK(!strcmp(args, "saved") && !display && hokku_trial_io_ready());
    ++probes;
    return 0;
}
int hokku_guarded_fetch(const char *url, unsigned *sleep_s)
{
    CHECK(!strcmp(url, "saved") && hokku_trial_io_ready());
    ++displays;
    *sleep_s = server_delay;
    return daily_result;
}

static int boot(int timer)
{
    idle = proof = 0;
    _mock_image_cfg.seq = 0; /* verified by level0 before handing over */
    _mock_wakeup_event = timer ? PM_WAKEUP_SRC_WKTIMER : 0;
    if (setjmp(sleeping))
        return 1;
    guarded_boot();
    CHECK(guarded_idle() && hokku_trial_io_ready());
    return 0;
}
static int command(const char *cmd)
{
    if (setjmp(sleeping))
        return 1;
    guarded_command(cmd);
    CHECK(hokku_trial_io_ready());
    return 0;
}
int main(void)
{
    _mock_image_check_sections_result = IMAGE_VALID;
    CHECK(!boot(0) && !command("install") && !writes && !displays);
    CHECK(command("wakecheck") && _mock_wakeup_timer_sec == 45 && probes == 1);
    CHECK(boot(1) && probes == 2);
    CHECK(!boot(1) && probes == 3 && !displays && writes == 3 && proof);
    server_delay = 3600;
    CHECK(command("install") && _mock_wakeup_timer_sec == 3600 && displays == 1);
    CHECK(writes == 4 && boot(1) && displays == 2 && writes == 4);
    online = 0;
    CHECK(boot(1) && _mock_wakeup_timer_sec == 1800 && displays == 2);
    online = 1;
    daily_result = 1;
    server_delay = 1;
    CHECK(boot(1) && _mock_wakeup_timer_sec == 300);
    server_delay = 70000;
    CHECK(boot(1) && _mock_wakeup_timer_sec == 60000);
    int count = displays;
    CHECK(!boot(0) && !command("install") && displays == count);
    CHECK(!command("stock") && _mock_wdg_reboot_called == 1);
    fail_timer = 1;
    CHECK(!command("wakecheck"));
    fail_timer = 0;
    fail_pm = 1;
    CHECK(!command("wakecheck") && _mock_image_set_cfg_last.seq == 0);
    fail_pm = 0;
    int attempts = suspend_calls;
    _mock_image_set_cfg_lost = 1;
    CHECK(!command("wakecheck") && suspend_calls == attempts);
    _mock_image_set_cfg_lost = 0;
    bad_readback = 1;
    CHECK(!command("wakecheck") && !boot(1) && suspend_calls == attempts);
    bad_readback = 0;
    CHECK(!boot(0) && !proof && !command("install") && suspend_calls == attempts);
    _mock_image_check_sections_result = IMAGE_INVALID;
    CHECK(!command("wakecheck") && suspend_calls == attempts);
    return 0;
}
