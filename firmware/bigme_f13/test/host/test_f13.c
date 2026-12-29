/*
 * test_f13.c — host tests for the shared XR872 application
 * (firmware/common/xr872/hokku_app.c) as built for the Bigme F13
 * (HOKKU_BIGME_F13=1), against the shared SDK mocks (common/xr872/test/mocks).
 * Built twice by CMakeLists.txt: the production image (HOKKU_TRIAL=0) and the
 * trial image (HOKKU_TRIAL=1); sections below are per build where they differ.
 *
 * What it pins (the F13's brick- and data-safety properties):
 *   - level0 opens the rescue hatch first, before the flash and image init and
 *     any boot cfg write;
 *   - production: level0 writes the boot cfg only under the exact stock boot
 *     header and a cfg that reads VERIFIED for the running slot, and arms the
 *     watchdog only on a verified readback, in both slot directions; a failed
 *     flash/image init writes nothing; an image not recorded as confirmed (a
 *     USB flash) stays pending with the other slot selected until a fetch
 *     reaches the server; a panel fault blocks confirming; never reaching the
 *     server rolls back;
 *   - trial: ROM-on-reset and the watchdog are armed before the hatch; it runs
 *     only from slot 1 started by a VERIFIED cfg, writes VERIFIED slot 0 once,
 *     disarms ROM-on-reset only after reading that back, and every failure
 *     (each init, the header, the slot, slot 0, the write, the readback, the
 *     flag, XIP) enters the ROM download mode saying what the cfg is known to
 *     hold; main() writes nothing further. That the trial code cannot reach
 *     the network, panel, LED, config, state or OTA code is checked at compile
 *     time: this build includes none of their headers, mocks or sources, and
 *     -Werror=implicit-function-declaration rejects any call into them;
 *   - OTA: only an image marked for the F13 and production is selected, under
 *     the absolute slot ceiling, never past it whatever the sysinfo address;
 *   - panel: a frame begins before data, refreshes only on an exact body and
 *     aborts on a short or long one; READY is sent only after the begin.
 *
 * The panel and LED drivers are stubbed: the real ones are hardware-only.
 */

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "mocks/kernel/os/os.h"
#include "mocks/common/framework/platform_init.h"
#include "mocks/image/image.h"
#include "mocks/image/flash.h"
#include "mock_image.h"
#include "mocks/driver/chip/hal_wdg.h"
#if HOKKU_TRIAL_PANEL
#include "mocks/console/console.h"
#endif
#if !HOKKU_TRIAL
#include "mocks/common/framework/net_ctrl.h"
#include "mocks/net/HTTPClient/HTTPCUsr_api.h"
#include "mocks/net/HTTPClient/API/HTTPClient.h"
#include "mocks/net/HTTPClient/API/HTTPClientCommon.h"
#include "mocks/lwip/netif.h"
#include "mocks/lwip/dhcp.h"
#include "mocks/lwip/netifapi.h"
#include "mocks/lwip/ip_addr.h"
#include "mocks/image/fdcm.h"
#include "mocks/ota/ota.h"
#include "mocks/driver/chip/hal_adc.h"
#include "mocks/driver/chip/hal_wakeup.h"
#include "mocks/net/wlan/wlan.h"
#include "mocks/common/framework/sysinfo.h"
#include "mocks/pm/pm.h"
#endif

/* The XIP bias register is a variable here. */
static volatile uint32_t g_bias_reg;
#define OPI_MEM_CTRL_BIAS_ADDR0 g_bias_reg

#define static
#define main hokku_main_unused

#if !HOKKU_TRIAL
#include "../../../common/xr872/hokku_config.c"
#include "../../../common/all/firmware_url.c"
#include "../../../common/all/backoff.c"
#include "../../../common/all/fetch_outcome.c"
#include "../../../common/all/sleep_cal.c"
#include "../../../common/all/schedule.c"
#include "../../../common/all/messages.c"
#include "../../../common/all/ota_confirm.c"
#include "../../../common/all/frame_state.c"
#include "../../../common/all/frame_proto.c"
#include "../../../common/all/screen_ident.c"
#include "../../../common/all/interactive.c"
#include "../../../common/all/logbuf.c"
#include "../../../common/all/image_marker.c"
#include "../../../common/xr872/log.c"
#include "../../../common/xr872/clock.c"
#include "../../../common/xr872/http_util.c"
#include "../../../common/xr872/pm.c"
#include "../../../common/xr872/state.c"
#include "../../../common/xr872/image_target.c"
#elif HOKKU_TRIAL_PANEL
#include "../../../common/all/frame_proto.c"
#include "../../panel_trial.c"
#endif
#include "../../../common/xr872/hokku_app.c"

#undef main
#undef static

/* ── Stubs: early boot (both builds) ──────────────────────────────────── */
/* Order and state at the moment the hatch opens / XIP is mapped. */
static int _seq_hatch_after_cfg = -1, _seq_hatch_after_wdg = -1, _seq_hatch_after_flash = -1;
static int _seq_hatch_rom_armed = -1, _seq_xip_after_hatch = -1, _seq_xip_after_cfg = -1;
static int _hatch_calls, _flash_init_calls, _xip_calls;
static int _flash_init_result, _xip_result;
static uint32_t _hatch_window, _xip_offset;
static int _rom_on_reset;                   /* the boot flag as the next reset sees it */
void pm_start(void) { }
int HAL_Flash_Init(uint32_t flash) { (void)flash; _flash_init_calls++; return _flash_init_result; }
void platform_cache_init(void) { }
bool hokku_rescue_is_hibernation_wake(void) { return false; }
void hokku_rescue_hatch(uint32_t window_ms)
{
    _hatch_calls++;
    _hatch_window = window_ms;
    _seq_hatch_after_cfg = _mock_image_set_cfg_call_count;
    _seq_hatch_after_wdg = _mock_wdg_start_called;
    _seq_hatch_after_flash = _flash_init_calls;
    _seq_hatch_rom_armed = _rom_on_reset;
}
int HAL_Xip_Init(uint32_t flash, uint32_t xaddr)
{
    (void)flash;
    _xip_calls++;
    _xip_offset = xaddr;
    _seq_xip_after_hatch = _hatch_calls;
    _seq_xip_after_cfg = _mock_image_set_cfg_call_count;
    return _xip_result;
}

/* The trial's ROM-on-reset flag, its console text and its way into the ROM. */
static char _uart[1024];
static int  _rom_set_ok, _rom_clear_ok, _rom_cleared_after_writes = -1;
static int  _entered_rom, _rom_flag_at_entry = -1;
static jmp_buf g_rom;
void hokku_rescue_print(const char *s)
{
    strncat(_uart, s, sizeof(_uart) - strlen(_uart) - 1);
#if HOKKU_TRIAL_WATCHDOG
    if (strstr(s, "waiting for guard timeout") != NULL)
        longjmp(g_rom, 2);  /* intercept the last observation before the hardware wait */
#endif
}
bool hokku_rescue_brom_on_reset(bool on)
{
    if (on ? !_rom_set_ok : !_rom_clear_ok)
        return false;               /* the flag did not take */
    _rom_on_reset = on;
    if (!on)
        _rom_cleared_after_writes = _mock_image_set_cfg_call_count;
    return true;
}
void hokku_rescue_enter_brom(void)
{
    _entered_rom = 1;
    _rom_flag_at_entry = _rom_on_reset;
    longjmp(g_rom, 1);
}

#if !HOKKU_TRIAL || HOKKU_TRIAL_PANEL
/* ── Stubs: panel (epd.h), LEDs (led.h), board ────────────────────────── */
static int  _epd_begin_calls, _epd_begin_result = 1, _epd_begin_console_disabled = -1;
static long _epd_data_bytes;
static int  _epd_abort_calls, _epd_refresh_calls, _epd_refresh_result = 1, _epd_sleep_calls;
static int  _epd_text_calls;
void epd_init(void) { }
int epd_begin_frame(void)
{
    _epd_begin_calls++;
    _epd_begin_console_disabled = _mock_console_disable_called;
    return _epd_begin_result;
}
void epd_send_data(uint8_t d) { (void)d; _epd_data_bytes++; }
void epd_abort_frame(void) { _epd_abort_calls++; }
int epd_refresh(void) { _epd_refresh_calls++; return _epd_refresh_result; }
void epd_sleep(void) { _epd_sleep_calls++; }
void epd_show_text(const char *msg) { (void)msg; _epd_text_calls++; }
#endif

#if !HOKKU_TRIAL
static int _usb_present = 1;
void led_init(void) { }
void led_park_for_sleep(void) { }
void led_set_off(void) { }
void led_set_red(void) { }
void led_set_green(void) { }
int led_usb_present(void) { return _usb_present; }

uint32_t hokku_battery_mv(void) { return 3900; }

void heap_get_space(uint8_t **start, uint8_t **end, uint8_t **current)
{
    static uint8_t buf[4096];
    *start = buf;
    *end = buf + sizeof(buf);
    *current = buf;
}
#endif

/* ── Test framework ───────────────────────────────────────────────────── */
static int g_pass, g_fail;
#define CHECK(cond, name) do {                                      \
    if (cond) { printf("PASS  %s\n", name); g_pass++; }             \
    else       { printf("FAIL  %s\n", name); g_fail++; }            \
} while (0)

static image_ota_param_t g_iop;

/* The loader started the image in `seq` because the cfg read VERIFIED seq. */
static void started_from(image_seq_t seq)
{
    _mock_image_running_seq = seq;
    _mock_image_cfg.seq = seq;
    _mock_image_cfg.state = IMAGE_STATE_VERIFIED;
}

static void reset_boot(void)
{
    mock_image_layout(&g_iop);
    _mock_image_ota_param = &g_iop;
    _mock_image_init_result = 0;
    _mock_image_check_sections_result = IMAGE_VALID;
    _mock_image_set_cfg_result = 0;
    _mock_image_set_cfg_call_count = 0;
    _mock_image_set_cfg_lost = 0;
    _mock_image_get_cfg_result = 0;
    _mock_image_get_cfg_fail_after_set = 0;
    memset(&_mock_image_set_cfg_last, 0xEE, sizeof(_mock_image_set_cfg_last));
    started_from(HOKKU_TRIAL ? 1 : 0);

    _mock_wdg_init_called = 0;
    _mock_wdg_start_called = 0;
    _mock_wdg_stop_called = 0;
    _mock_wdg_reboot_called = 0;
    _mock_wdg_init_result = HAL_OK;
    memset(&_mock_wdg_init_last, 0, sizeof(_mock_wdg_init_last));

    _hatch_calls = _flash_init_calls = _xip_calls = 0;
    _flash_init_result = 0;
    _xip_result = 0;
    _xip_offset = 0;
    g_bias_reg = 0;
    _seq_hatch_after_cfg = _seq_hatch_after_wdg = _seq_hatch_after_flash = -1;
    _seq_hatch_rom_armed = _seq_xip_after_hatch = _seq_xip_after_cfg = -1;

    _uart[0] = '\0';
    _rom_on_reset = 0;
    _rom_set_ok = _rom_clear_ok = 1;
    _rom_cleared_after_writes = -1;
    _entered_rom = 0;
    _rom_flag_at_entry = -1;

    g_boot_seq = 0;
    g_rollback_armed = 0;
    g_arm_result = "not attempted";
}

#if HOKKU_TRIAL
/* Run level0; 1 when it entered the ROM download mode instead of returning. */
static int run_level0(void)
{
    if (setjmp(g_rom) == 0) {
        platform_init_level0();
        return 0;
    }
    return 1;
}
#endif

/* ═══ identity ═══════════════════════════════════════════════════════════ */

static void test_identity(void)
{
    CHECK(strcmp(hokku_target_marker, "HOKKU_TARGET:bigme_f13;") == 0,
          "identity: target marker names the F13");
    CHECK(strcmp(hokku_trial_marker, HOKKU_TRIAL ? "HOKKU_TRIAL:1;" : "HOKKU_TRIAL:0;") == 0,
          "identity: trial marker matches the build");
    CHECK(strcmp(SCREEN_MODEL, "bigme_f13") == 0, "identity: model from the F13 board header");
#if !HOKKU_TRIAL
    CHECK(EPD_IMAGE_BYTES == 960000U, "identity: frame size from the F13 panel header");
#endif
}

#if !HOKKU_TRIAL
/* ── production-only fixtures ──────────────────────────────────────────── */
static void reset_all(void)
{
    reset_boot();
    _mock_os_time_s = 1000;
    _mock_http_header_present = 0;
    _mock_http_header_value = "";
    _mock_httpc_open_result = 1;
    _mock_httpc_request_result = 0;
    _mock_httpc_info_result = 0;
    _mock_httpc_status = 0;
    _mock_httpc_body_len = 0;
    _mock_httpc_body_read = 0;
    _mock_httpc_header_count = 0;

    _mock_fdcm_open_fail = 0;
    _mock_fdcm_read_size = 0;
    _mock_fdcm_write_call_count = 0;

    _mock_uart_avail = 0;
    _mock_uart_delivered = 0;
    _mock_uart_polls = 0;
    _mock_console_disable_called = 0;
    _mock_console_enable_called = 0;
    _mock_console_written_len = 0;

    _mock_ota_init_called = 0;
    _mock_ota_get_image_called = 0;
    _mock_ota_verify_image_called = 0;
    _mock_ota_reboot_called = 0;
    _mock_ota_init_result = OTA_STATUS_OK;
    _mock_ota_get_image_result = OTA_STATUS_OK;
    _mock_ota_verify_image_result = OTA_STATUS_OK;

    memset(&_mock_sysinfo_state, 0, sizeof(_mock_sysinfo_state));
    _mock_sysinfo_get_null = 0;
    _mock_sysinfo_save_result = 0;
    _mock_sysinfo_save_call_count = 0;
    _mock_wakeup_event = 0;
    _mock_pm_enter_mode_called = 0;

    _epd_begin_calls = 0;
    _epd_begin_result = 1;
    _epd_begin_console_disabled = -1;
    _epd_data_bytes = 0;
    _epd_abort_calls = 0;
    _epd_refresh_calls = 0;
    _epd_refresh_result = 1;
    _epd_sleep_calls = 0;
    _epd_text_calls = 0;
    _usb_present = 1;

    hokku_config_load();
    hokku_state_load();
    g_ota_pending = 0;
    g_panel_fault = 0;
    g_frame_open = 0;
    g_net_up = 0;
    g_timer_wake = 0;
    g_epd_ready = 1;
    hlog_reset();
}

/* Persist what the last fdcm write stored, as the next boot will read it. */
static void carry_state_to_next_boot(void)
{
    memcpy(_mock_fdcm_read_buf, _mock_fdcm_write_buf, sizeof(hokku_state_t));
    _mock_fdcm_read_size = sizeof(hokku_state_t);
}

/* One boot of the image in `seq` (the loader started it: the cfg read VERIFIED
 * seq): level0, then main() up to the thread start. Keeps the mock flash/fdcm
 * contents (the device's flash). */
static void boot(image_seq_t seq)
{
    uint32_t keep_read = _mock_fdcm_read_size;
    uint8_t  keep_buf[sizeof(hokku_state_t)];

    memcpy(keep_buf, _mock_fdcm_read_buf, sizeof(keep_buf));
    reset_all();
    memcpy(_mock_fdcm_read_buf, keep_buf, sizeof(keep_buf));
    _mock_fdcm_read_size = keep_read;
    started_from(seq);
    platform_init_level0();
    hokku_main_unused();
}

static void mock_server_reply(UINT32 status, const char *header, UINT32 body_len)
{
    g_net_up = 1;
    _mock_httpc_open_result = 0;
    _mock_httpc_status = status;
    _mock_http_header_present = header != NULL;
    _mock_http_header_value = header ? header : "";
    _mock_httpc_body_len = body_len;
    _mock_httpc_body_read = 0;
}

/* ═══ level0: hatch + arm + XIP ══════════════════════════════════════════ */

static void test_level0_arms_both_directions(void)
{
    reset_all();
    started_from(0);
    platform_init_level0();
    CHECK(g_rollback_armed && _mock_image_set_cfg_call_count == 1 &&
          _mock_image_set_cfg_last.seq == 1 &&
          _mock_image_set_cfg_last.state == IMAGE_STATE_VERIFIED && _mock_wdg_start_called == 1,
          "level0: booted from slot 0 -> cfg names slot 1, watchdog armed");
    CHECK(_xip_offset == 0x13040U && g_bias_reg == (0x80000000U | 0x13040U),
          "level0: slot 0 maps its own app_xip (pinned 0x13040)");
    CHECK(strstr(g_arm_result, "armed: boot cfg read back") == g_arm_result,
          "level0: the boot log / status says the cfg was read back");

    reset_all();
    started_from(1);
    platform_init_level0();
    CHECK(g_rollback_armed && _mock_image_set_cfg_last.seq == 0 && _mock_wdg_start_called == 1,
          "level0: booted from slot 1 -> cfg names slot 0, watchdog armed");
    CHECK(_xip_offset == 0x18C040U, "level0: slot 1 maps its own app_xip (pinned 0x18C040)");
}

static void test_level0_hatch_first(void)
{
    reset_all();
    platform_init_level0();
    CHECK(_hatch_calls == 1 && _hatch_window == HOKKU_RESCUE_WINDOW_COLD_MS,
          "level0: the rescue hatch runs once, with the cold-boot window");
    CHECK(_seq_hatch_after_flash == 0 && _seq_hatch_after_cfg == 0 && _seq_hatch_after_wdg == 0,
          "level0: the hatch runs before the flash init, the cfg write and the watchdog");
    CHECK(_seq_xip_after_hatch == 1, "level0: XIP is mapped only after the hatch");

    reset_all();
    _mock_image_check_sections_result = IMAGE_INVALID;   /* no fallback image */
    platform_init_level0();
    CHECK(_hatch_calls == 1 && _mock_image_set_cfg_call_count == 0,
          "level0: the hatch runs even when there is nothing to roll back to");
}

/* level0 under one condition: 1 if it left the boot cfg unwritten and unarmed. */
static int level0_leaves_cfg(void)
{
    platform_init_level0();
    return !g_rollback_armed && _mock_image_set_cfg_call_count == 0 && _mock_wdg_start_called == 0 &&
           _xip_calls == 1;
}

static void test_level0_leaves_selector(void)
{
    reset_all();
    _mock_image_ota_param = NULL;
    CHECK(level0_leaves_cfg(), "level0: no boot header -> cfg untouched, no watchdog, XIP mapped");

    reset_all();
    g_iop.img_max_size = 0x5fc;                    /* the header's size, loader included */
    CHECK(level0_leaves_cfg(), "level0: another image size (0x5fc, not 0x5dc) -> cfg untouched");

    reset_all();
    g_iop.addr[1] = 0x200000;
    CHECK(level0_leaves_cfg(), "level0: slot 1 not at 0x181000 -> cfg untouched");

    reset_all();
    g_iop.bl_size = 0x10000;
    g_iop.addr[0] = 0x10000;
    CHECK(level0_leaves_cfg(), "level0: another bootloader size -> cfg untouched");

    reset_all();
    g_iop.ota_addr = 0x17F000;
    g_iop.ota_size = 0x2000;                       /* slot 1 still at 0x181000 */
    CHECK(level0_leaves_cfg(), "level0: the cfg sector elsewhere -> cfg untouched");

    reset_all();
    g_iop.img_xz_max_size = 0x258;
    CHECK(level0_leaves_cfg(), "level0: an XZ slot configured -> cfg untouched");

    reset_all();
    _mock_image_check_sections_result = IMAGE_INVALID;
    CHECK(level0_leaves_cfg() && strstr(g_arm_result, "no valid image") != NULL,
          "level0: invalid fallback slot -> cfg untouched, status says why");

    reset_all();
    _mock_image_get_cfg_result = -1;               /* image_init fell back to seq 0 */
    CHECK(level0_leaves_cfg() && strstr(g_arm_result, "does not read VERIFIED") != NULL,
          "level0: an unreadable cfg -> not written (the running seq is a guess)");

    reset_all();
    _mock_image_running_seq = 1;                   /* cfg still reads VERIFIED slot 0 */
    CHECK(level0_leaves_cfg(), "level0: cfg names the other slot -> not written");

    reset_all();
    _mock_image_cfg.state = IMAGE_STATE_UNVERIFIED;
    CHECK(level0_leaves_cfg(), "level0: an unverified cfg -> not written");

    reset_all();
    _flash_init_result = -1;
    CHECK(level0_leaves_cfg() && _hatch_calls == 1 && strstr(g_arm_result, "init failed") != NULL,
          "level0: a failed flash init -> cfg untouched, hatch and XIP still run");

    reset_all();
    _mock_image_init_result = -1;
    CHECK(level0_leaves_cfg(), "level0: a failed image init -> cfg untouched");
}

static void test_level0_unverified_write_not_armed(void)
{
    reset_all();
    _mock_image_set_cfg_result = -1;
    platform_init_level0();
    CHECK(!g_rollback_armed && _mock_wdg_start_called == 0 && strstr(g_arm_result, "unknown") != NULL,
          "level0: a failed cfg write arms no watchdog and says the cfg is unknown");

    reset_all();
    _mock_image_set_cfg_lost = 1;                  /* write "succeeded", flash kept the old cfg */
    platform_init_level0();
    CHECK(!g_rollback_armed && _mock_wdg_start_called == 0 && _mock_image_set_cfg_call_count == 1,
          "level0: a write that does not read back arms no watchdog");

    reset_all();
    _mock_image_get_cfg_fail_after_set = 1;
    platform_init_level0();
    CHECK(!g_rollback_armed && _mock_wdg_start_called == 0 && strstr(g_arm_result, "unknown") != NULL,
          "level0: an unreadable cfg after the write arms no watchdog, cfg unknown");
}

/* ═══ confirmation policy ════════════════════════════════════════════════ */

static void test_usb_flash_is_pending_until_server(void)
{
    reset_all();
    _mock_fdcm_read_size = 0;                      /* fresh unit: no state record */
    boot(0);
    CHECK(g_ota_pending && g_rollback_armed && _mock_image_set_cfg_call_count == 1 &&
          _mock_image_set_cfg_last.seq == 1 && _mock_wdg_stop_called == 1,
          "usb: an unrecorded image stays pending, other slot selected, watchdog stopped");

    hokku_do_ota("2.0");
    CHECK(_mock_ota_init_called == 0, "usb: no OTA while pending (the other slot is the fallback)");

    mock_server_reply(200, "X-Sleep-Seconds: 3600", EPD_IMAGE_BYTES);
    hokku_first_fetch();
    CHECK(!g_ota_pending && !g_rollback_armed && _mock_image_set_cfg_last.seq == 0 &&
          _epd_refresh_calls == 1,
          "usb: the first fetch reaching the server (and a shown frame) confirms: cfg -> own slot");
    CHECK(hokku_state_get()->confirmed_slot == 1, "usb: the confirmation is recorded");

    carry_state_to_next_boot();
    boot(0);
    CHECK(!g_ota_pending && !g_rollback_armed && _mock_image_set_cfg_call_count == 2 &&
          _mock_image_set_cfg_last.seq == 0,
          "usb: the next boot of the recorded image commits at the milestone");

    boot(1);                                       /* same record, other slot */
    CHECK(g_ota_pending && _mock_image_set_cfg_last.seq == 0,
          "usb: the record names a slot; an image in the other slot is pending again");
}

static void test_panel_fault_blocks_confirm(void)
{
    reset_all();
    boot(0);
    _epd_refresh_result = 0;
    mock_server_reply(200, "X-Sleep-Seconds: 3600", EPD_IMAGE_BYTES);
    hokku_first_fetch();
    CHECK(g_ota_pending && g_rollback_armed && _mock_image_set_cfg_last.seq == 1 &&
          hokku_state_get()->confirmed_slot == 0,
          "confirm: server reached but the panel failed -> not confirmed, other slot stays selected");
}

static void test_never_reaching_server_rolls_back(void)
{
    reset_all();
    boot(1);
    g_net_up = 1;                                  /* server unreachable */
    hokku_first_fetch();
    CHECK(_mock_wdg_reboot_called == 1 && _mock_image_set_cfg_last.seq == 0 &&
          _epd_sleep_calls >= 1,
          "confirm: never reaching the server reboots into the other slot, panel parked");
}

static void test_no_fallback_runs_unprotected(void)
{
    reset_all();
    _mock_image_check_sections_result = IMAGE_INVALID;
    platform_init_level0();
    hokku_main_unused();
    CHECK(!g_ota_pending && _mock_image_set_cfg_call_count == 0,
          "confirm: no valid other slot -> not pending, selector never written");
}

/* ═══ OTA image selection ════════════════════════════════════════════════ */

/* A confirmed image running in `running`; returns 1 if the written slot got selected. */
static int ota_with(image_seq_t running, const void *img, uint32_t len)
{
    reset_all();
    g_boot_seq = running;
    _mock_image_running_seq = running;
    mock_image_write(&g_iop, (image_seq_t)((running + 1) % IMAGE_SEQ_NUM), img, len);
    hokku_do_ota("2.0");
    return _mock_ota_verify_image_called;
}

static void test_ota_selection(void)
{
    static const char f13[]   = "x\0HOKKU_TARGET:bigme_f13;\0HOKKU_TRIAL:0;\0y";
    static const char f7[]    = "x\0HOKKU_TARGET:bigme_f7;\0HOKKU_TRIAL:0;\0y";
    static const char old[]   = "x\0an F7 image from before the markers\0";
    static const char trial[] = "x\0HOKKU_TARGET:bigme_f13;\0HOKKU_TRIAL:1;\0";
    static const char no_t[]  = "x\0HOKKU_TARGET:bigme_f13;\0";

    CHECK(ota_with(0, f13, sizeof(f13)) == 1 && hokku_state_get()->ota_pending == 2,
          "ota: an F13 production image is selected (slot 0 -> 1) and marked pending");
    CHECK(ota_with(1, f13, sizeof(f13)) == 1 && hokku_state_get()->ota_pending == 1,
          "ota: ... and in the other direction (slot 1 -> 0)");
    CHECK(ota_with(0, f7, sizeof(f7)) == 0, "ota: an F7 image is refused");
    CHECK(ota_with(0, old, sizeof(old)) == 0, "ota: an unmarked image is refused");
    CHECK(ota_with(0, trial, sizeof(trial)) == 0, "ota: a trial image is refused");
    CHECK(ota_with(0, no_t, sizeof(no_t)) == 0, "ota: an image without the production marker is refused");
    CHECK(_mock_image_set_cfg_call_count == 0 && hokku_state_get()->ota_pending == 0,
          "ota: a refused image leaves the boot cfg and the state as they were");
}

static void test_ota_slot_ceiling(void)
{
    static const char f13[] = "HOKKU_TARGET:bigme_f13;\0HOKKU_TRIAL:0;\0";

    reset_all();
    g_iop.img_max_size = 0x600;                    /* slot 1 end 0x301000 */
    mock_image_write(&g_iop, 1, f13, sizeof(f13));
    hokku_do_ota("2.0");
    CHECK(_mock_ota_init_called == 0,
          "ota: a slot past 0x300000 is refused before any erase (sysinfo at 0x503000 is no excuse)");
    CHECK(PRJCONF_SYSINFO_ADDR > HOKKU_SLOT_CEILING,
          "ota: (this board's sysinfo sits above the ceiling, so it cannot be the guard)");

    reset_all();
    g_iop.addr[1] = 0x7000;                        /* inside the bootloader */
    hokku_do_ota("2.0");
    CHECK(_mock_ota_init_called == 0, "ota: a slot inside the bootloader is refused");
}

/* ═══ panel frame path ═══════════════════════════════════════════════════ */

static void test_frame_exact_body_refreshes(void)
{
    reset_all();
    mock_server_reply(200, "X-Sleep-Seconds: 3600", EPD_IMAGE_BYTES);
    hokku_fetch_action_t a = refresh_once();
    CHECK(a == HOKKU_FETCH_DISPLAY && _epd_begin_calls == 1 &&
          _epd_data_bytes == (long)EPD_IMAGE_BYTES && _epd_refresh_calls == 1 && _epd_abort_calls == 0,
          "frame: exact body -> begin, every byte via epd_send_data, one refresh, no abort");
}

static void test_frame_short_and_long_abort(void)
{
    reset_all();
    mock_server_reply(200, "X-Sleep-Seconds: 3600", EPD_IMAGE_BYTES - 1);
    refresh_once();
    CHECK(_epd_refresh_calls == 0 && _epd_abort_calls == 1, "frame: short body -> aborted, not refreshed");

    reset_all();
    mock_server_reply(200, "X-Sleep-Seconds: 3600", EPD_IMAGE_BYTES + 1);
    refresh_once();
    CHECK(_epd_refresh_calls == 0 && _epd_abort_calls == 1 &&
          _epd_data_bytes == (long)EPD_IMAGE_BYTES,
          "frame: long body -> aborted, never more than a frame sent to the panel");

    reset_all();
    mock_server_reply(404, "X-Sleep-Seconds: 600", 0);
    refresh_once();
    CHECK(_epd_begin_calls == 0 && _epd_abort_calls == 0 && _epd_refresh_calls == 0,
          "frame: a no-image reply never starts a frame");
}

static void test_frame_begin_failure(void)
{
    reset_all();
    _epd_begin_result = 0;
    mock_server_reply(200, "X-Sleep-Seconds: 3600", EPD_IMAGE_BYTES);
    hokku_fetch_action_t a = refresh_once();
    CHECK(a != HOKKU_FETCH_DISPLAY && _epd_data_bytes == 0 && _epd_refresh_calls == 0 &&
          _epd_abort_calls == 0 && g_panel_fault,
          "frame: a failed begin sends no data, refreshes nothing and records a panel fault");
}

static void test_console_frame_upload(void)
{
    reset_all();
    OS_MutexCreate(&g_ota_lock);
    _mock_uart_avail = EPD_IMAGE_BYTES;
    CHECK(hokku_frame_receive() == 0 && _epd_refresh_calls == 1 && _epd_abort_calls == 0,
          "frame cmd: a full upload is refreshed");
    CHECK(_epd_begin_console_disabled == 0,
          "frame cmd: the panel frame begins before READY / the console handover");

    reset_all();
    OS_MutexCreate(&g_ota_lock);
    _mock_uart_avail = FRAME_PROTO_CHUNK_BYTES + 5;
    CHECK(hokku_frame_receive() != 0 && _epd_abort_calls == 1 && _epd_refresh_calls == 0 &&
          _mock_console_enable_called == 1,
          "frame cmd: a truncated upload is aborted and the console restored");

    reset_all();
    OS_MutexCreate(&g_ota_lock);
    _epd_begin_result = 0;
    _mock_uart_avail = EPD_IMAGE_BYTES;
    CHECK(hokku_frame_receive() != 0 && _mock_console_disable_called == 0 && _mock_uart_polls == 0,
          "frame cmd: a failed begin never takes the console or reads the UART");
    CHECK(OS_MutexLock(&g_ota_lock, 0) == OS_OK, "frame cmd: the lock is released on a failed begin");
}
#else /* HOKKU_TRIAL */

/* ═══ trial: the verified first boot ═════════════════════════════════════ */

static void test_trial_verified_boot(void)
{
    reset_boot();
    CHECK(run_level0() == 0, "trial: slot 1 started by VERIFIED slot 1 -> level0 returns");
    CHECK(_mock_image_set_cfg_call_count == 1 && _mock_image_set_cfg_last.seq == 0 &&
          _mock_image_set_cfg_last.state == IMAGE_STATE_VERIFIED &&
          _mock_image_cfg.seq == 0 && _mock_image_cfg.state == IMAGE_STATE_VERIFIED,
          "trial: exactly one cfg write, VERIFIED slot 0, and the cfg holds it");
    CHECK(_seq_hatch_rom_armed == 1 && _seq_hatch_after_wdg == 1 && _seq_hatch_after_flash == 0 &&
          _seq_hatch_after_cfg == 0,
          "trial: ROM-on-reset and the watchdog are armed before the hatch, the hatch before flash init");
    CHECK(_hatch_window == HOKKU_RESCUE_WINDOW_TRIAL_MS && HOKKU_RESCUE_WINDOW_TRIAL_MS > 3000U,
          "trial: the hatch gets the longer trial window");
    CHECK(_mock_wdg_init_last.hw.event == WDG_EVT_RESET &&
          _mock_wdg_init_last.hw.timeout == WDG_TIMEOUT_16SEC,
          "trial: the guard watchdog is a 16 s system reset");
    CHECK(_rom_on_reset == 0 && _rom_cleared_after_writes == 1,
          "trial: ROM-on-reset is cleared only after the slot 0 write read back");
    CHECK(_xip_offset == 0x18C040U && _seq_xip_after_cfg == 1 && g_rollback_armed && g_boot_seq == 1,
          "trial: XIP for slot 1, mapped only after the readback");
    CHECK(strstr(_uart, "read back VERIFIED slot 0") != NULL &&
          strstr(g_arm_result, "read back VERIFIED slot 0") != NULL,
          "trial: console and status report the read-back cfg");

#if HOKKU_TRIAL_WATCHDOG
    int reached = setjmp(g_rom);
    if (!reached)
        hokku_main_unused();
    CHECK(reached == 2 && !_entered_rom && !_rom_on_reset && _mock_image_cfg.seq == 0 &&
          _mock_wdg_start_called == 1 && !_mock_wdg_stop_called && !_mock_wdg_reboot_called,
          "watchdog: with verified slot 0, wait for expiry without stopping or forcing a reboot");
    _mock_image_cfg.seq = 1;
    reached = setjmp(g_rom);
    if (!reached)
        hokku_main_unused();
    CHECK(reached == 1 && _entered_rom && _mock_image_set_cfg_call_count == 1,
          "watchdog: changed fallback enters rescue instead of waiting");
#else
#if HOKKU_TRIAL_NETWORK
    CHECK(!hokku_trial_io_ready(), "network locked until watchdog stopped");
#elif HOKKU_TRIAL_PANEL
    CHECK(!hokku_trial_io_ready(), "panel locked until watchdog stopped");
    CHECK(hokku_trial_panel_frame("51aeecc0") != 0 && !_epd_begin_calls,
          "panel: a valid command cannot power the panel during boot");
#endif
    hokku_main_unused();
    CHECK(_mock_wdg_stop_called == 1 && _mock_image_set_cfg_call_count == 1 && !_entered_rom,
          "trial: main() stops the watchdog and writes nothing more");
#if HOKKU_TRIAL_NETWORK
    CHECK(hokku_trial_io_ready(), "network unlocked only with stock fallback");
    _mock_image_cfg.seq = 1;
    CHECK(!hokku_trial_io_ready(), "network refused when stock is no longer selected");
    _mock_image_cfg.seq = 0;
    _mock_image_get_cfg_result = -1;
    CHECK(!hokku_trial_io_ready(), "network refused if fallback cannot be read");
#elif HOKKU_TRIAL_PANEL
    CHECK(hokku_trial_io_ready(), "panel unlocked only with stock fallback");
    CHECK(!_epd_begin_calls && !_epd_refresh_calls, "panel: boot never powers the panel");
    CHECK(hokku_trial_panel_frame("") != 0 && hokku_trial_panel_frame("0000000g") != 0 &&
          hokku_trial_panel_frame("51aeecc00") != 0 && !_epd_begin_calls,
          "panel: absent, malformed and oversize checksums do not energize the panel");
    _mock_uart_avail = EPD_IMAGE_BYTES - 1;
    CHECK(hokku_trial_panel_frame("51aeecc0") != 0 && !_epd_refresh_calls &&
          _epd_abort_calls == 1 && _mock_console_enable_called == 1,
          "panel: even a one-byte truncation parks the panel and restores the console");
    _mock_uart_delivered = 0;
    _mock_uart_avail = EPD_IMAGE_BYTES;
    CHECK(hokku_trial_panel_frame("51aeecc1") != 0 && !_epd_refresh_calls &&
          _epd_abort_calls == 2 && _mock_console_enable_called == 2,
          "panel: corrupted payload must not refresh");
    _mock_uart_delivered = _mock_console_written_len = 0;
    _mock_uart_avail = EPD_IMAGE_BYTES;
    _epd_data_bytes = 0;
    /* Independent zlib CRC32 of bytes(range(256)) repeated 3750 times. */
    CHECK(hokku_trial_panel_frame("51AEECC0") == 0 && _epd_refresh_calls == 1 &&
          _epd_data_bytes == EPD_IMAGE_BYTES && _mock_console_enable_called == 3 &&
          _mock_console_written_len == 235,
          "panel: full matching raster gets 235 ACKs and exactly one refresh");
    _mock_image_cfg.seq = 1;
    CHECK(!hokku_trial_io_ready(), "panel refused if fallback changed");
    CHECK(hokku_trial_panel_frame("51aeecc0") != 0 && _epd_begin_calls == 3,
          "panel: a changed boot selector blocks even a valid command");
    _mock_image_cfg.seq = 0;
    _mock_image_get_cfg_result = -1;
    CHECK(!hokku_trial_io_ready(), "panel refused if selector unreadable");
#endif
#endif
}

/* level0 under one fault: 1 if it entered the ROM without mapping XIP. */
static int trial_rom(void)
{
    return run_level0() == 1 && _entered_rom && _xip_calls == 0;
}

static void test_trial_fails_closed_before_writing(void)
{
    reset_boot();
    _rom_set_ok = 0;
    CHECK(trial_rom() && _hatch_calls == 0 && _flash_init_calls == 0 &&
          _mock_image_set_cfg_call_count == 0,
          "trial: ROM-on-reset that does not take -> ROM before anything else");

    reset_boot();
    _mock_wdg_init_result = HAL_ERROR;
    CHECK(trial_rom() && _hatch_calls == 0 && _mock_image_set_cfg_call_count == 0,
          "trial: watchdog init failure -> ROM");

    reset_boot();
    _flash_init_result = -1;
    CHECK(trial_rom() && _hatch_calls == 1 && _mock_image_set_cfg_call_count == 0 &&
          _rom_flag_at_entry == 1,
          "trial: flash init failure -> ROM (hatch already offered), cfg not written");

    reset_boot();
    _mock_image_init_result = -1;
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0, "trial: image init failure -> ROM");

    reset_boot();
    _mock_image_ota_param = NULL;
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0, "trial: no boot header -> ROM");

    reset_boot();
    g_iop.img_xz_max_size = 0x258;
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0, "trial: an XZ slot configured -> ROM");

    reset_boot();
    g_iop.ota_addr = 0x17F000;
    g_iop.ota_size = 0x2000;
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0, "trial: cfg sector elsewhere -> ROM");

    reset_boot();
    g_iop.img_max_size = 0x5fc;
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0,
          "trial: another image size (0x5fc, not 0x5dc) -> ROM");

    reset_boot();
    started_from(0);
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0,
          "trial: started from slot 0 -> ROM (a trial runs from slot 1 only)");

    reset_boot();
    _mock_image_get_cfg_result = -1;               /* image_init's running seq is a guess */
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0, "trial: unreadable cfg -> ROM");

    reset_boot();
    _mock_image_cfg.state = IMAGE_STATE_UNVERIFIED;
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0, "trial: unverified cfg -> ROM");

    reset_boot();
    _mock_image_cfg.seq = 0;                       /* running seq 1, cfg says 0 */
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0,
          "trial: cfg not naming slot 1 -> ROM");

    reset_boot();
    _mock_image_check_sections_result = IMAGE_INVALID;
    CHECK(trial_rom() && _mock_image_set_cfg_call_count == 0 &&
          strstr(_uart, "slot 0 holds no valid image") != NULL &&
          strstr(_uart, "boot cfg not written") != NULL &&
          strstr(_uart, "entering the ROM download mode") != NULL,
          "trial: invalid slot 0 -> ROM, saying the cfg was not written");
}

static void test_trial_fails_closed_after_writing(void)
{
    reset_boot();
    _mock_image_set_cfg_result = -1;
    CHECK(trial_rom() && _rom_flag_at_entry == 1 && strstr(_uart, "UNKNOWN") != NULL,
          "trial: cfg write failure -> ROM, cfg reported UNKNOWN");

    reset_boot();
    _mock_image_set_cfg_lost = 1;
    CHECK(trial_rom() && strstr(_uart, "boot cfg readback") != NULL &&
          strstr(_uart, "UNKNOWN") != NULL,
          "trial: a write that does not read back -> ROM, cfg UNKNOWN");

    reset_boot();
    _mock_image_get_cfg_fail_after_set = 1;
    CHECK(trial_rom() && strstr(_uart, "UNKNOWN") != NULL,
          "trial: cfg unreadable after the write -> ROM, cfg UNKNOWN");

    reset_boot();
    _rom_clear_ok = 0;
    CHECK(trial_rom() && _mock_image_cfg.seq == 0 &&
          strstr(_uart, "boot cfg read back VERIFIED slot 0\r\n") != NULL,
          "trial: ROM-on-reset that will not clear -> ROM, cfg reported as read back");

    reset_boot();
    _xip_result = -1;
    CHECK(run_level0() == 1 && _entered_rom && _xip_calls == 1 && _mock_image_cfg.seq == 0 &&
          strstr(_uart, "XIP init") != NULL,
          "trial: XIP init failure -> ROM (the cfg already reads slot 0)");
}
#endif /* HOKKU_TRIAL */

int main(void)
{
    printf("=== test_f13 (bigme_f13, %s) ===\n\n", HOKKU_TRIAL ? "trial" : "production");

    test_identity();
#if !HOKKU_TRIAL
    test_level0_arms_both_directions();
    test_level0_hatch_first();
    test_level0_leaves_selector();
    test_level0_unverified_write_not_armed();
    test_usb_flash_is_pending_until_server();
    test_panel_fault_blocks_confirm();
    test_never_reaching_server_rolls_back();
    test_no_fallback_runs_unprotected();
    test_ota_selection();
    test_ota_slot_ceiling();
    test_frame_exact_body_refreshes();
    test_frame_short_and_long_abort();
    test_frame_begin_failure();
    test_console_frame_upload();
#else
    test_trial_verified_boot();
    test_trial_fails_closed_before_writing();
    test_trial_fails_closed_after_writing();
#endif

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
