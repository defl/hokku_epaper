/*
 * Hokku EPaper firmware for the XR872 screens — one application, built per
 * screen by a thin target directory that supplies the hardware:
 *   firmware/bigme_f7/   Bigme F7  (XR872AT + EK79655, 800x480)
 *   firmware/bigme_f13/  Bigme F13 (XR872AT, 13.3" 1200x1600, HOKKU_BIGME_F13)
 * Each target provides board.h (board id, default screen name, flash
 * addresses, hokku_battery_mv), hokku_version.h (FIRMWARE_VERSION), epd.h/epd.c
 * (panel), led.h/led.c and prj_config.h. Behaviour differences are compile-time
 * features, listed under "Per-screen features" below; the F7 build has none of
 * them and behaves exactly as before this file was shared.
 *
 * Flow:
 *   platform_init(); the boot cfg + watchdog handling is in "A/B try-boot
 *   rollback" below. main() loads config + state, connects WiFi from the saved
 *   sysinfo credentials and starts the refresh thread, which loops:
 *     wait for the network -> POST /hokku/screen/ -> stream the 192000-byte
 *     4bpp body into the EPD -> act on the reply exactly like every other
 *     screen (common/all: fetch_outcome, schedule, messages, ota_confirm) ->
 *     hibernate (battery) or wait (USB) until the server's next fetch time.
 *
 * WiFi provisioning via UART console:
 *   wifi <ssid> <password>
 *
 * A trial image (HOKKU_TRIAL=1, Bigme F13 only) is a different program built
 * from this file: level0 puts the image in the other slot back in charge and
 * verifies that by reading the boot cfg back, or enters the ROM download mode;
 * The default trial then offers `status` and `upgrade`. Separate bench
 * variants exercise watchdog expiry or an explicitly requested USB frame.
 * The network diagnostic uses volatile settings. Only its separately
 * marked guarded variant can persist settings and schedule another boot.
 * Neither runs the production application, LEDs or OTA.
 */

#ifndef HOKKU_TRIAL
#define HOKKU_TRIAL             0
#endif

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

#include "kernel/os/os.h"
#include "common/framework/platform_init.h"
#include "image/image.h"
#include "driver/chip/hal_wdg.h"

#include "board.h"        /* target: board id, flash layout, battery */
#include "hokku_version.h" /* target: FIRMWARE_VERSION */
#include "image_marker.h"
#include "image_target.h"
#if HOKKU_GUARDED
#include "guarded.h"
#endif
#include "rescue.h"

#if !HOKKU_TRIAL
#include "common/framework/net_ctrl.h"
#include "net/HTTPClient/HTTPCUsr_api.h"
#include "net/HTTPClient/API/HTTPClient.h"
#include "net/HTTPClient/API/HTTPClientCommon.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/netifapi.h"
#include "lwip/ip_addr.h"

#include "ota/ota.h"
#include "console/console.h"
#include "driver/chip/hal_uart.h"
#include "driver/chip/hal_wakeup.h"
#include "net/wlan/wlan.h"
#include "common/framework/sysinfo.h"
#include "pm/pm.h"

#include "epd.h"
#include "led.h"
#include "hokku_config.h"
#if HOKKU_BIGME_F13
#include "provision.h"
#include "fallback.h"
#include "frame_check.h"
#endif

/* SoC-agnostic shared code (firmware/common/all — pure C, no SDK headers). */
#include "firmware_url.h"
#include "frame_state.h"
#include "fetch_outcome.h"
#include "schedule.h"
#include "messages.h"
#include "ota_confirm.h"
#include "http_headers.h"
#include "logbuf.h"
#include "frame_proto.h"
#include "interactive.h"
#include "screen_ident.h"

/* SoC-shared XR872 code (firmware/common/xr872 — usable by any XR872/XR872AT
 * screen): activity log, software clock, HTTP-header helpers, hibernation,
 * persistent runtime state. */
#include "log.h"
#include "clock.h"
#include "http_util.h"
#include "pm.h"
#include "state.h"
#endif /* !HOKKU_TRIAL */

/*
 * Per-screen features (compile time). HOKKU_BIGME_F13 is set by the F13 build
 * (firmware/bigme_f13/gcc/Makefile, and its host tests):
 *   HOKKU_PANEL_FRAME_API  the panel driver has epd_begin_frame/epd_abort_frame/
 *                          epd_sleep and an epd_refresh that reports failure;
 *                          the F7 keeps its original epd_send_cmd(0x10) calls.
 *   HOKKU_REQUIRE_MARKER   an OTA image must carry this screen's target marker
 *                          and the production marker (else any marked foreign
 *                          or trial image is still refused, unmarked passes).
 *   HOKKU_CONFIRM_BY_TAG   an image confirms itself only once it is recorded as
 *                          confirmed (state.h confirmed_*): a USB-flashed image
 *                          stays pending until a successful fetch (with a
 *                          displayed frame when falling back to stock).
 *                          The F7 confirms a USB-flashed
 *                          image at the boot milestone.
 *   HOKKU_RESCUE_HATCH     platform_init_level0 arms ROM-on-reset and the
 *                          watchdog, opens the hatch before flash init, then
 *                          checks their results, the exact boot header and
 *                          the boot cfg before writing it and reads it back
 *                          after (production: arms only on a verified
 *                          readback; trial: see below).
 *   HOKKU_TRIAL            (F13 only, `HOKKU_TRIAL=1` build) a one-boot
 *                          trial: level0 arms ROM-on-reset and a watchdog
 *                          before anything else, requires that slot 1 was
 *                          started by a VERIFIED boot cfg, points the boot cfg
 *                          at slot 0, reads it back and only then disarms
 *                          ROM-on-reset; any failure enters the ROM download
 *                          mode. Only the guarded installation can subsequently
 *                          write settings and reselect slot 1 for a timer wake.
 *                          Default commands: `status` and `upgrade`.
 */
#if HOKKU_BIGME_F13
#define HOKKU_PANEL_FRAME_API   1
#define HOKKU_REQUIRE_MARKER    1
#define HOKKU_CONFIRM_BY_TAG    1
#define HOKKU_RESCUE_HATCH      1
#else
#define HOKKU_PANEL_FRAME_API   0
#define HOKKU_REQUIRE_MARKER    0
#define HOKKU_CONFIRM_BY_TAG    0
#define HOKKU_RESCUE_HATCH      0
#endif
#if HOKKU_TRIAL && !HOKKU_BIGME_F13
#error "trial builds exist for the Bigme F13 only"
#endif
#if (HOKKU_TRIAL_WATCHDOG || HOKKU_TRIAL_PANEL || HOKKU_TRIAL_NETWORK) && !HOKKU_TRIAL
#error "bench modes require the guarded trial"
#endif
#if (HOKKU_TRIAL_WATCHDOG + HOKKU_TRIAL_PANEL + HOKKU_TRIAL_NETWORK) > 1
#error "select exactly one diagnostic per trial"
#endif

#define SCREEN_NAME             HOKKU_SCREEN_NAME
#define SCREEN_MODEL            HOKKU_BOARD_ID

/* Reserve SRAM app space for the pre-XIP safety checks. No boot code or
 * interrupt handlers may use this annotation. */
#if HOKKU_BIGME_F13 && defined(__CONFIG_SECTION_ATTRIBUTE_XIP)
#define AFTER_BOOT __attribute__((section(".xip_text")))
#else
#define AFTER_BOOT
#endif

/*
 * Image identity (common/all/image_marker.h): which screen this image is for,
 * and whether it is a trial build. Plain const data in this (SRAM-loaded app)
 * object, so they land in the app section of the image, never in the
 * bootloader or XIP; ci-build checks that in the built image. Printed at boot,
 * which also keeps the linker from dropping them.
 */
const char hokku_target_marker[] = HOKKU_MARKER_TARGET(HOKKU_BOARD_ID);
const char hokku_trial_marker[]  = HOKKU_MARKER_TRIAL(HOKKU_TRIAL);

#if !HOKKU_TRIAL   /* the production application, up to the A/B boot code */
/* The SDK HTTP client applies this per operation (connect, headers, each
 * HTTPC_read), not to the whole transfer, so it bounds silence. The F13 gets
 * more room for the wait before the first byte while the server renders a
 * frame five times the F7's. */
#if HOKKU_BIGME_F13
#define HTTP_TIMEOUT_S          120
#else
#define HTTP_TIMEOUT_S          90       /* covers 192KB DL + EPD streaming time */
#endif

/* How long a fetch waits for the network before it counts as "WiFi connect
 * failed". Covers WLAN bring-up after a boot, association and DHCP. */
#define HOKKU_WIFI_WAIT_S       30

/* With no WiFi saved at boot, how long to leave the console alone (a flasher
 * provisions WiFi over it right after the first boot) before putting the
 * config message on the glass. */
#define HOKKU_NO_WIFI_GRACE_S   15

/* How a person asks this screen to retry right now (common/all/messages.h).
 * The button is a hardware power latch the firmware cannot see
 * (docs/screens/bigme_f7/hardware_facts.md), so: a power cycle. */
#define HOKKU_RETRY_HINT        "Turn the screen off\nand on again to\ntry again now."

#define REFRESH_THREAD_STACK    (8 * 1024)
#define REFRESH_THREAD_PRIO     OS_THREAD_PRIO_APP

/* Config schema version reported to the server (frame-state cfg_ver). */
#define HOKKU_CFG_VER           1
/* Firmware build stamp (X-Firmware-Build), passed in by gcc/Makefile in the
 * ESP32 boards' format; the fallback only serves the host tests. */
#ifndef HOKKU_BUILD_TS
#define HOKKU_BUILD_TS          (__DATE__ " " __TIME__)
#endif

static OS_Thread_t g_refresh_thread;
static int         g_epd_ready = 0;

/* NETWORK_UP seen and not followed by NETWORK_DOWN (set by net_cb). */
static volatile int g_net_up;

/*
 * Serializes the network+flash critical section so an OTA (flash erase/write via a
 * second HTTP session) can never run concurrently with a periodic refresh or a
 * second OTA. The refresh thread holds it around each fetch; the console `ota`
 * command TRY-locks it and refuses if the refresh thread is busy. hokku_do_ota()
 * itself does NOT lock — its callers already hold the lock (no recursive lock).
 */
static OS_Mutex_t  g_ota_lock;

/*
 * Wakes the awake-mode refresh wait early. The server can hand out a sleep of
 * many hours (overnight), and the refresh thread used to OS_MSleep() through it,
 * so a `wifi` switch (or any reconnect) was not followed by a check-in until that
 * sleep ended — it looked like the unit had stopped checking in. net_cb releases
 * this on NETWORK_UP, so the unit checks in on the new network straight away.
 * Binary: repeated releases collapse into one wake.
 */
static OS_Semaphore_t g_refresh_kick;

/* --------------------------------------------------------------------------
 * Reporting: wake reason, battery, and frame-state telemetry. The activity log
 * (hlog) and the software wall-clock (hokku_clock_*) are now shared XR872 code
 * in firmware/common/xr872 (log.h / clock.h).
 * ------------------------------------------------------------------------ */

/* SDK SRAM heap span (same accessor the `heap` console command uses). */
extern void heap_get_space(uint8_t **start, uint8_t **end, uint8_t **current);

/* Wake reason captured once at boot (frame-state "wake"): "timer" = hibernation wake. */
static const char *g_wake = "first_boot";
static int         g_timer_wake;   /* this boot is the end of an armed hibernation */
#if HOKKU_BIGME_F13
static int g_ota_pending;
#endif

static void hokku_capture_wake(void)
{
    uint32_t ev = HAL_Wakeup_GetEvent();
    if (ev & PM_WAKEUP_SRC_WKTIMER) {
        g_wake = "timer";
        g_timer_wake = 1;
    } else if (ev != 0) {                      /* 0 == cold power-on */
        g_wake = "wake_io";
    }
}

/* hokku_battery_mv() (board.h) is the target's: firmware/<screen>/board.c. */

static int hokku_should_sleep(void);
#if HOKKU_BIGME_F13
static int hokku_ab_ready(void);
static volatile int g_console_ready;
static int g_degraded;
static int g_factory_fallback;
static int g_boot_confirmed;  /* matching durable record, checked before XIP */
#endif

/* Build the compact X-Frame-State telemetry JSON (server parses ota/bat_mv/clk_now). */
static void build_frame_state(char *buf, size_t sz)
{
    const hokku_state_t *st = hokku_state_get();
    wlan_sta_ap_t   ap;
    int             rssi = 0;
    uint8_t        *hs, *he, *hc;
    uint32_t        bat = hokku_battery_mv();

    if (wlan_sta_ap_info(&ap) == 0)
        rssi = (int)(int8_t)ap.rssi;         /* stored as signed dBm in a u8 */

    heap_get_space(&hs, &he, &hc);           /* free ~= end - current watermark */

    /* Gather XR872-specific values, then hand off to the shared (SoC-agnostic)
     * builder in common/all so the F7 reports the same schema as the ESP32
     * boards. spurious and wifi_cached are ESP32 mechanics (spurious EXT1
     * wakes, a BSSID fast-reconnect cache) this board does not have. */
    frame_state_t fs = {
        .fw       = FIRMWARE_VERSION,
        .boot     = (unsigned)st->boot_count,
        .wake     = g_wake,
        .regime   = hokku_should_sleep() ? "battery_idle" : "usb_awake",
        .uptime_s = (long long)(unsigned)OS_GetTime(),
        .bat_mv   = (int)bat,
        .usb      = led_usb_present() ? "host" : "none",
        .last_sleep = g_timer_wake ? "timer_wake" : "none",
        .rssi     = rssi,
        .heap_kb  = (unsigned)((he - hc) / 1024),
        .spurious = 0,
        .cfg_ver  = (unsigned)HOKKU_CFG_VER,
        .clk_now  = (long long)(unsigned)hokku_clock_now(),
        .wifi_cached     = false,
#if HOKKU_BIGME_F13
        .ota_blocked     = !hokku_ab_ready(),
        .ota_trial       = g_ota_pending != 0,
        .ota_oem         = g_factory_fallback != 0,
        .running_slot    = image_get_running_seq() + 1,
#endif
    };
    frame_state_set_schedule(&fs, &st->sched);
    frame_state_build(buf, sz, &fs);
}
/* This device's WiFi MAC as X-Screen-Mac ("" if unknown). sysinfo derives it
 * from the chip ID at every boot (PRJCONF_MAC_ADDR_SOURCE), so it is stable per
 * unit and is what the network sees. The server keys the screen by it, so a
 * rename or reflash keeps the screen's history. */
static void hokku_screen_mac_str(char *out, size_t len)
{
    const struct sysinfo *si = sysinfo_get();
    if (si == NULL) {
        if (len) out[0] = '\0';
        return;
    }
    hokku_mac_format(si->mac_addr, out, len);
}
#endif /* !HOKKU_TRIAL */

/*
 * A/B try-boot rollback state.
 *
 * g_boot_seq is the image sequence the bootloader launched US from (captured in
 * platform_init_level0 before we touch the OTA cfg). g_rollback_armed is set once
 * we have (a) repointed the OTA cfg at the OTHER (known-good) slot and (b) started
 * the watchdog; it stays set until the cfg points back at our own slot.
 *
 * The semantics, as the bootloader sees them. The OTA cfg (fdcm at 0x180000,
 * image_cfg_t {seq, state}) names the slot the bootloader launches on EVERY
 * reset — power-on, watchdog, HAL_WDG_Reboot, and every hibernation wake, which
 * on this SoC is a full reboot through the bootloader. Each boot:
 *   level0  F7: cfg -> valid peer, then start watchdog (16 s).
 *           F13: start watchdog with ROM-on-reset before the hatch. Require
 *           exact layout, VERIFIED running slot and a trusted fallback;
 *           clear ROM-on-reset only after reading back its selection.
 *           Without a trusted peer, only the already confirmed build can
 *           continue, with ROM-on-reset through the boot milestone.
 *   main()  boot milestone (XIP, SDK init, console up): watchdog stopped
 *           (hokku_rollback_boot_ok). A normally booted image points the cfg
 *           back at itself here (hokku_rollback_commit): it is confirmed.
 * So a reset of a confirmed image reboots it; a reset while the cfg still points
 * at the other slot boots the other slot.
 *
 * An image an OTA just installed is NOT confirmed at the boot milestone: its cfg
 * stays on the previous slot until a qualifying fetch (common/all/ota_confirm.h;
 * F13 with factory fallback requires DISPLAY). The state record carries
 * the marker hokku_do_ota() set for it ("slot N, not confirmed"). Consequences:
 *   - the confirm-or-rollback decision completes in this first boot, before any
 *     hibernation: a hibernation wake while unconfirmed IS a rollback;
 *   - out of attempts -> HAL_WDG_Reboot() -> the previous slot boots;
 *   - a crash, a power cycle or power loss while unconfirmed -> the previous
 *     slot boots (F13 quarantines a pending peer; F7 drops its marker);
 *   - a crash before the milestone -> the watchdog, exactly as before.
 * The watchdog is stopped at the milestone either way: the confirm attempts run
 * minutes (WiFi, a 90 s HTTP timeout, a 30 s panel refresh), far past its 16 s.
 * A hang after the milestone therefore waits for a power cycle, which then boots
 * the previous slot (the ESP32 boards behave the same: their task watchdog does
 * not reset either). On the F7 an image flashed over USB carries no marker and
 * confirms at the milestone, as before. On screens with HOKKU_CONFIRM_BY_TAG
 * (the F13) only an image already recorded as confirmed in its slot does; any
 * other image (a USB flash included) is pending exactly like an OTA'd one. A
 * trial image (HOKKU_TRIAL) is never confirmed: it runs from slot 1 only,
 * and level0 requires verified selection of slot 0 before XIP. Only the
 * guarded variant can later schedule another trial boot.
 *
 * On the Bigme F7 target unit the candidate lives in slot 0 and the live OEM
 * firmware in slot 1, so g_boot_seq==0 and the rollback target is seq 1. The logic
 * is unit-agnostic: the good slot is always (g_boot_seq + 1) % IMAGE_SEQ_NUM.
 */
static image_seq_t g_boot_seq;
static int         g_rollback_armed = 0;
#if !HOKKU_TRIAL && !HOKKU_BIGME_F13
static int g_ota_pending;
#endif
#if HOKKU_RESCUE_HATCH
/* What level0 found and did about the fallback slot, in words, for the boot
 * log and `status`: what the boot cfg read back, never what it should hold. */
static const char *g_arm_result = "not attempted";
#define HOKKU_ARM_RESULT(s)     (g_arm_result = (s))
#else
#define HOKKU_ARM_RESULT(s)     ((void)0)
#endif

/*
 * Phase B0 — brick-safe watchdog-semantics bench test.
 *
 * Set HOKKU_B0_WDGTEST to 1 to build the B0 test firmware (a one-off). It does NOT
 * arm the A/B rollback (never repoints the OTA cfg), so the device just reboots into
 * itself. Purpose: prove the load-bearing assumption that a HAL_WDG_Init(WDG_EVT_RESET)
 * TIMEOUT (not HAL_WDG_Reboot) yields a full system reset that re-enters the bootloader
 * with CPUA_BOOT_FLAG == COLD_RESET (0). The community SDK source cannot establish this
 * (its ROM WDG_HwInit has no XR872 WDG->CFG path), so we measure it on the real silicon.
 *
 * On cold boot: print the reset registers, arm WDG (RESET, 2 s), then hang (no feed).
 * After the timeout, if the assumption holds we reboot through the bootloader and land
 * here again with a watchdog reset-source bit set and boot flag 0 -> print CONFIRMED and
 * halt. If it drops to BROM instead, the assumption is false (caught safely, USB-recoverable).
 */
#define HOKKU_B0_WDGTEST 0

/* Reset-cause registers, captured raw in level0 (earliest app code) to avoid any
 * later SDK clear. Addresses from hal_prcm.h / hal_wdg.h (arch v2). */
#define PRCM_CPUA_BOOT_FLAG_REG   (*(volatile uint32_t *)0x40040100U)
#define PRCM_CPUA_BOOT_ARG_REG    (*(volatile uint32_t *)0x40040108U)
#define PRCM_CPU_RESET_SOURCE_REG (*(volatile uint32_t *)0x40040218U)
#define WDG_CFG_REG               (*(volatile uint32_t *)0x40040954U)  /* TIMER_BASE+0xA0+0xB4 */
#define RST_SRC_PWRON_BIT         (1U << 0)
#define RST_SRC_WDG_ALL_BIT       (1U << 8)
#define RST_SRC_WDG_CPU_MASK      (0x3U << 9)

#if HOKKU_B0_WDGTEST
static uint32_t g_b0_rst_src, g_b0_boot_flag, g_b0_boot_arg, g_b0_wdg_cfg;
#endif

#if !HOKKU_TRIAL   /* OTA, panel frames, fetches, confirmation, refresh thread, net events */
/*
 * Derive the firmware.bin URL from the configured screen server_url, e.g.
 *   "http://host:port/hokku/screen/" -> "http://host:port/hokku/firmware.bin?model=bigme_f7"
 * by keeping everything up to and including "/hokku/" and appending the OTA path.
 */
/* Model-tagged firmware endpoint from the server base URL. Delegates to the
 * shared (SoC-agnostic) derivation in common/all — same algorithm this used to
 * inline (anchor on /hokku/, raw fallback). */
static void hokku_build_firmware_url(char *out, size_t outsz)
{
    char path[64];

    snprintf(path, sizeof(path), "firmware.bin?model=%s", SCREEN_MODEL);
    firmware_url_build(out, outsz, hokku_config_get()->server_url, path);
}

/* Message text buffer. File scope rather than on the stack: the refresh thread
 * also runs the SDK's OTA download, and its 8 KB stack has better uses. Only used
 * under g_ota_lock (refresh thread, or the console `ota` which try-locks it). */
static char g_msg[HOKKU_MSG_MAX];

#if HOKKU_BIGME_F13
static int hokku_layout_known(const image_ota_param_t *iop);
static int hokku_confirmed_here(const hokku_state_t *st);

static AFTER_BOOT int f13_selected(image_seq_t seq)
{
    image_cfg_t cfg;
    return image_get_cfg(&cfg) == 0 && cfg.state == IMAGE_STATE_VERIFIED && cfg.seq == seq;
}

/* A failed SDK write can mean its internal readback failed AFTER programming.
 * Never reboot normally, or promise rollback, on the strength of RAM flags. */
static void f13_fail_boot(void) __attribute__((noreturn));
static AFTER_BOOT void f13_fail_boot(void)
{
    image_seq_t peer = (image_seq_t)(1 - g_boot_seq);
    if (g_rollback_armed && f13_selected(peer)) {
        hlog("hokku: rolling back to verified seq %d\n", (int)peer);
        HAL_WDG_Reboot();
    }
    hokku_rescue_enter_brom();
}

/* Advertise first OTA separately from paired OTA. The fallback was checked
 * before XIP; check it again at the point of use, not on every status poll. */
static AFTER_BOOT int hokku_ab_ready(void)
{
    const image_ota_param_t *iop = image_get_ota_param();
    hokku_marker_verdict_t verdict;
    if (g_degraded || g_ota_pending || g_rollback_armed || hokku_state_get()->ota_pending ||
        g_boot_seq >= IMAGE_SEQ_NUM ||
        !f13_url_valid(hokku_config_get()->server_url) ||
        !hokku_layout_known(iop) || iop->running_seq != g_boot_seq ||
        image_get_running_seq() != g_boot_seq || !hokku_confirmed_here(hokku_state_get()) ||
        !f13_selected(g_boot_seq))
        return 0;
    if (g_factory_fallback)
        return g_boot_seq == 1;
    image_seq_t other = (image_seq_t)(1 - g_boot_seq);
    return hokku_image_check_target(iop, other, SCREEN_MODEL, true, &verdict) == 0 &&
           verdict == HOKKU_MARKER_OK;
}
#endif

/* Put a message on the glass, once the panel is up (common/all/messages.h). */
static void hokku_show(const char *msg)
{
#if HOKKU_BIGME_F13
    /* Text refresh has no success result. Do not drive a pending panel
     * except through the checked frame path, even on missing WiFi. */
    if (g_ota_pending)
        return;
#endif
    if (g_epd_ready)
        epd_show_text(msg);
}

static void hokku_ota_show_failed(const char *stage)
{
    hokku_msg_ota_failed(g_msg, sizeof(g_msg), stage);
    hokku_show(g_msg);
}

/* UART and OTA transfers are mutually exclusive under g_ota_lock. */
static uint8_t g_frame_buf[FRAME_PROTO_CHUNK_BYTES];

#if HOKKU_BIGME_F13
static AFTER_BOOT int binary_response(HTTPParameters *p)
{
    char type[48];
    return read_resp_header_str(p->pHTTP, "Content-Type", type, sizeof(type)) &&
           !strcmp(type, "application/octet-stream") &&
           !read_resp_header_str(p->pHTTP, "Transfer-Encoding", type, sizeof(type)) &&
           !read_resp_header_str(p->pHTTP, "Content-Encoding", type, sizeof(type));
}

/* ota_get_image erases before connecting and follows arbitrary next_addr
 * links in ROM. Use only the SDK's bounded writer. f13_valid_slot checks
 * the chain before the ROM checksum walk; only ota_verify_image commits. */
static AFTER_BOOT int f13_download(const char *url, const image_ota_param_t *iop,
                                   image_seq_t upd, const char *factory_target)
{
    HTTPParameters p = {0};
    HTTP_CLIENT info;
    uint32_t received = 0, started = OS_GetTime();
    int ok = 0;
    if (strlen(url) >= sizeof(p.Uri))
        return 0;
    strcpy(p.Uri, url);
    p.HttpVerb = VerbGet;
    p.nTimeout = HTTP_TIMEOUT_S;
    if (HTTPC_open(&p) != HTTP_CLIENT_SUCCESS)
        return 0;
    if (HTTPClientSendRequest(p.pHTTP, p.Uri, NULL, 0, 1, p.nTimeout, 0) ||
        HTTPClientRecvResponse(p.pHTTP, p.nTimeout) || HTTPC_get_request_info(&p, &info) ||
        info.HTTPStatusCode != 200 || !binary_response(&p) ||
        info.TotalResponseBodyLength <= iop->bl_size + IMAGE_HEADER_SIZE ||
        info.TotalResponseBodyLength > iop->bl_size + IMAGE_AREA_SIZE(iop->img_max_size))
        goto out;
    if (factory_target) {
        char offered[64];
        if (!read_resp_header_str(p.pHTTP, HOKKU_HDR_FW_VERSION, offered, sizeof(offered)) ||
            strcmp(offered, factory_target) || !f13_selected(1))
            goto out;
    }
    for (;;) {
        UINT32 n = 0;
        int ret = HTTPC_read(&p, g_frame_buf, sizeof(g_frame_buf), &n);
        if ((ret != HTTP_CLIENT_SUCCESS && ret != HTTP_CLIENT_EOS) ||
            n > sizeof(g_frame_buf) || n > info.TotalResponseBodyLength - received ||
            (!n && ret != HTTP_CLIENT_EOS) || OS_GetTime() - started >= HTTP_TIMEOUT_S)
            break;
        if (!received) {
            if (n < 4 || memcmp(g_frame_buf, "AWIH", 4))
                break;
            hokku_state_get()->ota_pending = (uint8_t)(upd + 1);
            if (hokku_state_save() != 0) {
                hokku_state_get()->ota_pending = 0;
                break;
            }
            g_degraded = 1;
            if (ota_push_start() != OTA_STATUS_OK)
                break;
        }
        if (n && ota_push_data(g_frame_buf, n) != OTA_STATUS_OK)
            break;
        received += n;
        if (ret == HTTP_CLIENT_EOS) {
            ok = received == info.TotalResponseBodyLength;
            break;
        }
    }
out:
    return HTTPC_close(&p) == HTTP_CLIENT_SUCCESS && ok;
}
#endif

/*
 * Run an A/B OTA update: stream the server's firmware image into the INACTIVE
 * slot, flip the boot cfg to it, and reboot into it. On success this does NOT
 * return — it reboots, and the new image confirms itself or rolls back under the
 * shared policy (see "A/B try-boot rollback"). On F13 a failed or ambiguous
 * selector commit may return only if the running image is still selected.
 *
 * Safe because: (1) the rollback WDG was already stopped at the boot milestone,
 * so the multi-second download won't trip it; (2) each path validates the
 * written section chain before we flip anything; (3) the cfg flip is the last
 * step; (4) it refuses while this image is itself unconfirmed: the other slot is
 * its rollback.
 */
static AFTER_BOOT void hokku_do_ota(const char *server_ver, bool replace_factory)
{
    char url[192];
#if !HOKKU_BIGME_F13
    hokku_state_t *st = hokku_state_get();
#endif
    const image_ota_param_t *iop = image_get_ota_param();
    image_seq_t upd = (image_seq_t)((image_get_running_seq() + 1) % IMAGE_SEQ_NUM);
    uint32_t wr_start = 0, wr_end = 0;
    hokku_marker_verdict_t verdict = HOKKU_MARKER_MISSING;

    if (g_ota_pending) {
        hlog("hokku: OTA refused — this image is not confirmed yet (slot %d is its rollback)\n",
             (int)upd);
        return;
    }

#if HOKKU_BIGME_F13
    if (!hokku_ab_ready() || replace_factory != !!g_factory_fallback ||
        f13_valid_slot(iop, g_boot_seq, 0) != F13_SLOT_PRODUCTION ||
        f13_valid_slot(iop, upd, replace_factory) !=
            (replace_factory ? F13_SLOT_FACTORY : F13_SLOT_PRODUCTION)) {
        hlog("hokku: OTA refused: check confirmation, peer and factory replacement consent\n");
        return;
    }
    if (replace_factory) {
        hokku_state_t rec;
        uint32_t mv = hokku_battery_mv();
        if (upd != 0 || !*server_ver || mv < 3800 || mv > HOKKU_BATT_MV_MAX ||
            !f13_read_confirmation(&rec) || !hokku_confirmed_here(&rec) || rec.ota_pending) {
            hlog("hokku: first OTA refused: check charge and durable slot 1 confirmation\n");
            return;
        }
    }
#else
    (void)replace_factory;
#endif
    /* Safety guard: the SDK OTA erases [addr[upd], addr[upd]+img_max_size) BEFORE
     * a single byte is downloaded. The update target ALTERNATES by A/B policy:
     * running seq0 -> writes slot1 (0x181000); running seq1 -> writes slot0
     * (bl_size, 0x8000). BOTH are valid — the guard must allow either. It only
     * rejects an address BELOW the bootloader (would erase the bootloader) or one
     * whose end runs into the sysinfo/config partition at 0x300000 — e.g. a
     * mis-provisioned header (ota_addr=0xFFFFFFFF) that wraps addr[1] to ~0x7FFF.
     * Cheap insurance; a no-op on the confirmed unit in either direction. The
     * ceiling is the absolute HOKKU_SLOT_CEILING, never a board's sysinfo
     * address (image_target.h). */
    if (hokku_slot_window(iop, upd, &wr_start, &wr_end) != 0) {
        if (iop) {
            wr_start = iop->addr[upd];
            wr_end = wr_start + IMAGE_AREA_SIZE(iop->img_max_size);
        }
        hlog("hokku: OTA refused — update slot 0x%x..0x%x outside safe window\n",
             (unsigned)wr_start, (unsigned)wr_end);
        return;
    }

    hokku_build_firmware_url(url, sizeof(url));
    hlog("hokku: OTA start (server ver '%s') <- %s\n", server_ver, url);
    hokku_show(HOKKU_MSG_OTA_START);

    if (ota_init() != OTA_STATUS_OK) {
        hlog("hokku: OTA ota_init failed\n");
        hokku_ota_show_failed("download");
        return;
    }
#if HOKKU_BIGME_F13
    if (!f13_download(url, iop, upd, replace_factory ? server_ver : NULL)) {
#else
    if (ota_get_image(OTA_PROTOCOL_HTTP, url) != OTA_STATUS_OK) {
#endif
        hlog("hokku: OTA download/write failed (slot unchanged)\n");
        hokku_ota_show_failed("download");
        return;
    }
#if HOKKU_BIGME_F13
    if (!f13_valid_slot(iop, upd, 0)) {
        hokku_ota_show_failed("check");
        return;
    }
#endif
    /* Is the written image for this screen? Checked before anything selects
     * it: the image identity markers in its app section (image_marker.h). A
     * marked image for another screen or a trial image is always refused; on
     * screens with HOKKU_REQUIRE_MARKER an unmarked one is too. The boot cfg
     * still names this image, so a refusal leaves the unit as it was. */
    if (hokku_image_check_target(iop, upd, SCREEN_MODEL, HOKKU_REQUIRE_MARKER, &verdict) != 0) {
        hlog("hokku: OTA refused — no readable app section in slot %d\n", (int)upd);
        hokku_ota_show_failed("check");
        return;
    }
    if (verdict != HOKKU_MARKER_OK) {
        hlog("hokku: OTA refused — image in slot %d is not a %s image (%s)\n", (int)upd,
             SCREEN_MODEL, hokku_marker_verdict_str(verdict));
        hokku_ota_show_failed("check");
        return;
    }
#if !HOKKU_BIGME_F13
    /* Mark the new slot "not confirmed" BEFORE the cfg flips to it: from the
     * flip on, its first boot must find the marker. If the flip then fails the
     * marker is dropped again (it would not match the running slot anyway). */
    st->ota_pending = (uint8_t)(upd + 1);
    if (hokku_state_save() != 0) {
        st->ota_pending = 0;
        hlog("hokku: OTA refused: could not persist pending record\n");
        hokku_ota_show_failed("state");
        return;
    }
#endif
    /* No verify trailer in our image (built without mkimage -O); the per-section
     * checksum walk already ran. VERIFY_NONE still commits
     * the boot cfg to the freshly written slot. */
    if (ota_verify_image(OTA_VERIFY_NONE, NULL) != OTA_STATUS_OK) {
        hlog("hokku: OTA verify/commit failed\n");
#if HOKKU_BIGME_F13
        if (!f13_selected(g_boot_seq))
            hokku_rescue_enter_brom();
#else
        st->ota_pending = 0;
        hokku_state_save();
#endif
        hokku_ota_show_failed("commit");
        return;
    }
#if HOKKU_BIGME_F13
    if (!f13_selected(upd)) {
        hlog("hokku: OTA selector uncertain; entering USB recovery\n");
        hokku_rescue_enter_brom();
    }
#endif
    hlog("hokku: OTA OK — rebooting into new image\n");
    hokku_show(HOKKU_MSG_OTA_DONE);
    OS_MSleep(200);                                 /* flush log over UART first */
    ota_reboot();                                   /* HAL_WDG_Reboot(); no return */
    hlog("hokku: OTA reboot returned?!\n");         /* unreached */
}

/* Console-triggered OTA (`ota` command) — updates from the configured server.
 * TRY-locks the OTA/flash mutex so it refuses (rather than racing) if the refresh
 * thread is mid-cycle. On OTA success hokku_do_ota reboots and never returns. */
void hokku_ota_manual(void)
{
    if (!OS_MutexIsValid(&g_ota_lock) || OS_MutexLock(&g_ota_lock, 0) != OS_OK) {
        hlog("hokku: OTA busy (refresh in progress) — retry in a few seconds\n");
        return;
    }
    hlog("hokku: manual OTA requested from console\n");
    hokku_do_ota("manual", false);             /* never replace factory from the console */
    OS_MutexUnlock(&g_ota_lock);               /* only reached if OTA failed */
}

/*
 * Console-triggered raw frame upload (`frame` command). Receives one ready-made
 * panel buffer over the console UART and streams it to the EPD — no server, no
 * WiFi, no render pipeline. Used for bring-up and for colour measurement, where
 * an exact known raster has to reach the glass on demand.
 *
 * The device stays a dumb pipe: the host decides what to send, so new test
 * images never need a rebuild. See firmware/common/all/frame_proto.h for the
 * wire exchange and tools/send_frame.py for the host side.
 *
 * Console recovery is the load-bearing property here. Taking the UART means
 * detaching the console's RX callback, so EVERY exit path must put it back or
 * the unit loses its command interface (and with it the `upgrade` route into
 * BROM). Hence: one exit, no early returns, and a bounded per-chunk timeout so a
 * host that dies mid-transfer cannot wedge us. Belt and braces, console_disable
 * state is pure RAM; any reboot restores it.
 */

/*
 * One panel frame upload: begin, EPD_IMAGE_BYTES x epd_send_data(), then
 * exactly one of show (refresh) or abort. Every path that streams a picture
 * (an HTTP body, `frame`) goes through these, so the F13's panel is powered
 * down on every way out. On the F7 (no HOKKU_PANEL_FRAME_API) they are the
 * original calls: 0x10 to start, epd_refresh() to show, and an aborted
 * upload simply leaves the controller mid-DTM until the next 0x10.
 */
static int g_frame_open;    /* a frame was begun and is neither shown nor aborted */
static int g_panel_fault;   /* a panel operation failed this boot */
/* How the last frame ended, for the `status` console command. */
static const char *g_frame_last = "none";

static int hokku_frame_begin(void)
{
#if HOKKU_PANEL_FRAME_API
    if (!epd_begin_frame()) {
        g_panel_fault = 1;
        g_frame_last = "begin failed";
        hlog("hokku: panel did not start a frame\n");
        return 0;
    }
#else
    epd_send_cmd(0x10);                     /* DTM: data start transmission */
#endif
    g_frame_open = 1;
    return 1;
}

static void hokku_frame_abort(void)
{
#if HOKKU_PANEL_FRAME_API
    if (g_frame_open)
        epd_abort_frame();                  /* parks the panel */
#endif
    if (g_frame_open)
        g_frame_last = "aborted";
    g_frame_open = 0;
}

/* Refresh the panel with the frame just streamed. 1 on success. */
static int hokku_frame_show(void)
{
    g_frame_open = 0;
#if HOKKU_PANEL_FRAME_API
    if (!epd_refresh()) {                   /* parks the panel either way */
        g_panel_fault = 1;
        g_frame_last = "refresh failed";
        hlog("hokku: panel refresh FAILED\n");
        return 0;
    }
#else
    epd_refresh();
#endif
    g_frame_last = "shown";
    return 1;
}

#if HOKKU_BIGME_F13
AFTER_BOOT int hokku_frame_receive(uint32_t expected_crc)
#else
int hokku_frame_receive(void)
#endif
{
    UART_ID  uart;
    uint32_t received = 0;
    uint32_t crc = 0;
    uint8_t  ack = FRAME_PROTO_ACK;
    int      ok = 1;

    if (!OS_MutexIsValid(&g_ota_lock) || OS_MutexLock(&g_ota_lock, 0) != OS_OK) {
        hlog("hokku: frame busy (refresh/OTA in progress) — retry shortly\n");
        return -1;
    }

    /* Start the frame before READY: the host streams as soon as it sees it,
     * and the F13 panel takes a while to power up. */
    if (!hokku_frame_begin()) {
        OS_MutexUnlock(&g_ota_lock);
        return -1;
    }

    uart = console_get_uart_id();
    /* Detach RX before READY: a fast host can send immediately. */
    console_disable();
    printf("%s %u %u\r\n", FRAME_PROTO_READY,
           (unsigned)EPD_IMAGE_BYTES, (unsigned)FRAME_PROTO_CHUNK_BYTES);

    while (received < EPD_IMAGE_BYTES) {
        uint32_t want = frame_proto_chunk_size(EPD_IMAGE_BYTES,
                                               FRAME_PROTO_CHUNK_BYTES,
                                               received / FRAME_PROTO_CHUNK_BYTES);
        int32_t  n = HAL_UART_Receive_Poll(uart, g_frame_buf, (int32_t)want,
                                           FRAME_PROTO_RX_TIMEOUT_MS);
        uint32_t i;

        if (n != (int32_t)want) {           /* timeout or short read: host gone */
            ok = 0;
            break;
        }
        crc = frame_proto_crc32(crc, g_frame_buf, want);
        for (i = 0; i < want; i++) {
#if HOKKU_BIGME_F13
            if (!f13_valid_pair(g_frame_buf[i]))
                ok = 0;
#endif
            if (ok)
                epd_send_data(g_frame_buf[i]);
        }
        received += want;
        console_write(&ack, 1);             /* flow control: host may send more */
    }

    console_enable();                       /* single restore point */
#if HOKKU_BIGME_F13
    /* Drain and ACK all chunks even on invalid ink: never let panel bytes
     * following the error become console commands. */
    if (crc != expected_crc)
        ok = 0;
#endif
    if (!ok) {
        /* Deliberately NOT refreshing — showing a half-received picture
         * during colour measurement is worse than showing nothing. A later
         * `frame` starts over. */
        hokku_frame_abort();
        hlog("hokku: frame ABORTED at %u/%u bytes — not refreshing\n",
             (unsigned)received, (unsigned)EPD_IMAGE_BYTES);
        OS_MutexUnlock(&g_ota_lock);
        return -1;
    }

    printf("%s %08x\r\n", FRAME_PROTO_DONE, (unsigned)crc);
    hlog("hokku: frame received (%u B, crc %08x) — refreshing\n",
         (unsigned)received, (unsigned)crc);
    ok = hokku_frame_show();                /* ~30 s */
    // cppcheck-suppress knownConditionTrueFalse ; always 1 on the F7 (no refresh status)
    if (ok)
        printf("%s\r\n", FRAME_PROTO_REFRESHED);

    OS_MutexUnlock(&g_ota_lock);
    // cppcheck-suppress knownConditionTrueFalse ; always 1 on the F7 (no refresh status)
    return ok ? 0 : -1;
}

/*
 * Fetch one image from the server, transport only: fills *res with what the
 * reply carried. The body is streamed byte-by-byte into the EPD's frame memory
 * as it arrives; refresh_once() decides whether the panel then refreshes, so a
 * "keep your picture" reply or a broken download leaves the glass untouched.
 * A server-signalled OTA runs from here (and reboots when it succeeds).
 */
static AFTER_BOOT void do_refresh(hokku_fetch_result_t *res)
{
    hokku_config_t *cfg = hokku_config_get();
    HTTPParameters  params;
    HTTP_CLIENT     info;
    char            buf[512];
    char            frame_state[384];
    UINT32          received = 0;
    uint32_t        log_sent;                 /* bytes snapshotted for the POST body */
    int             ret;

    build_frame_state(frame_state, sizeof(frame_state));

    /* Snapshot the circular log into a contiguous body for the POST. Log the
     * POST line first so it rides along in this upload. */
    hlog("hokku: POST %s (log %u B)\n", cfg->server_url, (unsigned)hlog_len());
    const char *log_body = hlog_snapshot(&log_sent);
    memset(&params, 0, sizeof(params));
    strncpy(params.Uri, cfg->server_url, sizeof(params.Uri) - 1);
    params.HttpVerb  = VerbPost;              /* POST so the log rides as the body */
    params.nTimeout  = HTTP_TIMEOUT_S;
    params.pData     = (void *)log_body;      /* request body = accumulated activity log */
    params.pLength   = log_sent;              /* dropped only after a 200 */
    ret = HTTPC_open(&params);
    if (ret != HTTP_CLIENT_SUCCESS) {
        hlog("hokku: HTTP open failed (%d)\n", ret);
        return;
    }

#if HOKKU_BIGME_F13
    if (!f13_url_valid(cfg->server_url)) {
        HTTPC_close(&params);
        return;
    }
#endif

    /* Request headers (common/all/http_headers.h) */
    char mac_str[HOKKU_MAC_STR_LEN];
    hokku_screen_mac_str(mac_str, sizeof(mac_str));

    if (cfg->screen_name[0])
        HTTPClientAddRequestHeaders(params.pHTTP, HOKKU_HDR_SCREEN_NAME, cfg->screen_name, 1);
    HTTPClientAddRequestHeaders(params.pHTTP, HOKKU_HDR_SCREEN_MODEL, SCREEN_MODEL, 1);
    if (mac_str[0])
        HTTPClientAddRequestHeaders(params.pHTTP, HOKKU_HDR_SCREEN_MAC, mac_str, 1);
    HTTPClientAddRequestHeaders(params.pHTTP, HOKKU_HDR_FW_VERSION, FIRMWARE_VERSION, 1);
    HTTPClientAddRequestHeaders(params.pHTTP, HOKKU_HDR_FW_BUILD, HOKKU_BUILD_TS, 1);
    HTTPClientAddRequestHeaders(params.pHTTP, HOKKU_HDR_FRAME_STATE, frame_state, 1);
    if (log_sent)
        HTTPClientAddRequestHeaders(params.pHTTP, "Content-Type", "text/plain", 1);

#if HOKKU_BIGME_F13
    /* Never let the SDK forward the device identity and diagnostic body
     * to a redirect target. The frame endpoint responds directly. */
    ret = HTTPClientSendRequest(params.pHTTP, params.Uri, params.pData, params.pLength,
                                1, params.nTimeout, 0);
    if (ret == HTTP_CLIENT_SUCCESS)
        ret = HTTPClientRecvResponse(params.pHTTP, params.nTimeout);
#else
    ret = HTTPC_request(&params, NULL);
#endif
    if (ret != HTTP_CLIENT_SUCCESS) {
        hlog("hokku: HTTP request failed (%d)\n", ret);
        HTTPC_close(&params);
        return;
    }

    if (HTTPC_get_request_info(&params, &info) != HTTP_CLIENT_SUCCESS) {
        HTTPC_close(&params);
        return;
    }

    /* The server answered. X-Sleep-Seconds, the server time and the drift seed
     * ride on every reply, including the no-image ones (503 converting, 404 no
     * label match / empty library); a reply carrying the time sets the clock. */
    res->http_status = (int)info.HTTPStatusCode;
    {
        char v[24], n[16];
        if (read_resp_header_str(params.pHTTP, HOKKU_HDR_SLEEP_SECONDS, v, sizeof(v)))
            res->sleep_s = hokku_sleep_seconds_parse(v);
        if (read_resp_header_str(params.pHTTP, HOKKU_HDR_SERVER_TIME, v, sizeof(v)))
            res->server_epoch = hokku_server_epoch_parse(v);
        read_resp_header_str(params.pHTTP, HOKKU_HDR_SLEEP_CAL_PPM, v, sizeof(v));
        read_resp_header_str(params.pHTTP, HOKKU_HDR_SLEEP_CAL_N, n, sizeof(n));
        if (!hokku_cal_seed_parse(v, n, &res->cal_seed_ppm, &res->cal_seed_n))
            res->cal_seed_n = 0;
    }
#if HOKKU_BIGME_F13
    if (info.HTTPStatusCode != 200 && info.HTTPStatusCode != 404 && info.HTTPStatusCode != 503) {
        /* A login redirect or unrelated error is not a KEEP acknowledgement. */
        res->sleep_s = 0;
        HTTPC_close(&params);
        return;
    }
#endif
    if (res->server_epoch > 0)
        hokku_clock_set((uint32_t)res->server_epoch);

    if (info.HTTPStatusCode != 200) {
        hlog("hokku: server returned %u\n", (unsigned)info.HTTPStatusCode);
        HTTPC_close(&params);
        return;
    }

    /* The POST body (log) reached the server in a 200 — clear the buffer so the
     * next cycle starts fresh. (A handful of lines logged during this exchange
     * are dropped too; the F7 uploads every cycle so little accumulates.) */
    hlog_reset();

    char fw_update[48] = "";
    read_resp_header_str(params.pHTTP, HOKKU_HDR_FW_UPDATE, fw_update, sizeof(fw_update));
    {
        /* The server owns the name of a screen it knows (set in its web UI):
         * adopt it when it differs, so the next request carries it. One byte
         * beyond the max so an over-long value is refused rather than
         * truncated into a valid one. */
        char name[HOKKU_SCREEN_NAME_MAX + 2];
        if (read_resp_header_str(params.pHTTP, HOKKU_HDR_SCREEN_NAME, name, sizeof(name)) &&
            strcmp(name, cfg->screen_name) != 0) {
            if (hokku_config_set_screen_name(name) == 0)
                hlog("hokku: renamed to '%s'\n", cfg->screen_name);
            else
                hlog("hokku: rename refused\n");
        }
    }

    /* OTA takes priority over display: the server told us to update. Discard the
     * image body, close the socket, and run the A/B update (reboots on success;
     * returns only on failure, in which case we keep the current image). */
    if (fw_update[0]
#if HOKKU_BIGME_F13
        && hokku_ab_ready()
#endif
    ) {
        bool replace_factory = false;
#if HOKKU_BIGME_F13
        /* Both fields must arrive on this same poll. Never persist consent
         * in config or infer it from the presence of an update alone. */
        char consent[128];
        replace_factory = read_resp_header_str(params.pHTTP, HOKKU_HDR_REPLACE_FACTORY,
                                               consent, sizeof(consent)) && !strcmp(consent, "1");
#endif
        hlog("hokku: firmware update signalled -> %s\n", fw_update);
        HTTPC_close(&params);
        hokku_do_ota(fw_update, replace_factory);
        res->ota_failed = true;
        return;
    }

    /* Stream the body into the EPD frame memory. Read until the stream ends so
     * an over-long body is seen (hokku_image_size_ok wants it exact); stop as
     * soon as it is past the panel size. refresh_once() then shows the frame
     * or aborts it; a body of the wrong size is aborted right here. */
#if HOKKU_BIGME_F13
    if (info.TotalResponseBodyLength != EPD_IMAGE_BYTES || !binary_response(&params)) {
        HTTPC_close(&params);
        return;
    }
#endif
    if (!hokku_frame_begin()) {
        HTTPC_close(&params);
        return;
    }
    uint32_t started = OS_GetTime();
    do {
        UINT32 n = 0;
        ret = HTTPC_read(&params, buf, (UINT32)sizeof(buf), &n);
        if ((ret != HTTP_CLIENT_SUCCESS && ret != HTTP_CLIENT_EOS) || n > sizeof(buf) ||
            (ret == HTTP_CLIENT_SUCCESS && !n) || n > EPD_IMAGE_BYTES - received ||
            OS_GetTime() - started >= HTTP_TIMEOUT_S) {
            ret = -1;
            break;
        }
        for (UINT32 i = 0; i < n; i++) {
            uint8_t b = (uint8_t)buf[i];
#if HOKKU_BIGME_F13
            if (!f13_valid_pair(b)) {
                ret = -1;
                break;
            }
#endif
            epd_send_data(b);
        }
        received += n;
    } while (ret == HTTP_CLIENT_SUCCESS);

    int closed = HTTPC_close(&params);
    res->image_ok = ret == HTTP_CLIENT_EOS && closed == HTTP_CLIENT_SUCCESS &&
                    hokku_image_size_ok(received, EPD_IMAGE_BYTES);
    if (!res->image_ok) {
        hlog("hokku: image size %u, expected %u\n",
             (unsigned)received, (unsigned)EPD_IMAGE_BYTES);
        hokku_frame_abort();
    }
}

/* Wait up to timeout_s for the network to be up. */
static int hokku_wait_network(uint32_t timeout_s)
{
    uint32_t waited_ms = 0;
    while (!g_net_up && waited_ms < timeout_s * 1000U) {
        OS_MSleep(100);
        waited_ms += 100;
    }
    return g_net_up;
}

/*
 * One fetch, acted on like every other screen does: the shared decision, next
 * fetch time and drift calibration (hokku_sched_apply_fetch), then the image or
 * the shared error message on the glass. Returns the outcome's action.
 */
static AFTER_BOOT hokku_fetch_action_t refresh_once(void)
{
    hokku_state_t *st = hokku_state_get();
    hokku_fetch_result_t res = { .http_status = 0 };   /* 0 = no response */

    if (!hokku_wait_network(HOKKU_WIFI_WAIT_S)) {
        hlog("hokku: WiFi connect failed (no network after %u s)\n",
             (unsigned)HOKKU_WIFI_WAIT_S);
        res.wifi_failed = true;
    } else {
        do_refresh(&res);
    }

    uint32_t up = OS_GetTime();
    hokku_sched_now_t now = {
        .now_epoch  = (int64_t)hokku_clock_now(),
        .mono_us    = (int64_t)up * 1000000LL,
        .awake_s    = (int64_t)up,
        .timer_wake = g_timer_wake != 0,
    };
    /* Capture timing on receipt (not after a slow EPD update), but commit
     * the schedule only once we know whether the glass actually updated. */
    if (res.image_ok) {
        hlog("hokku: image received, refreshing display...\n");
        if (hokku_frame_show()) {
            hlog("hokku: refresh done\n");
        } else {
            res.image_ok = false;
        }
    }
    hokku_fetch_outcome_t o = hokku_sched_apply_fetch(&st->sched, &res, &now);
    hlog("hokku: fetch status=%d -> %s, next in %d s (cal %d ppm, %u samples)\n",
         res.http_status, o.reason, (int)o.sleep_s,
         (int)st->sched.cal_ppm, (unsigned)st->sched.cal_samples);

    if (o.action != HOKKU_FETCH_DISPLAY && !g_panel_fault) {
        hokku_frame_abort();
        if (hokku_msg_fetch_error(g_msg, sizeof(g_msg), &res, &o,
                                  hokku_config_get()->server_url, HOKKU_RETRY_HINT))
            hokku_show(g_msg);
    }
    return o.action;
}

/* ── New-firmware confirmation (common/all/ota_confirm.h), F7 mechanics ── */

void hokku_rollback_commit(void);

#if HOKKU_CONFIRM_BY_TAG
/*
 * The state ABI uses a 16-bit version/build tag, not authentication.
 * Called before XIP: both literals and frame_proto_crc32 must be in SRAM.
 */
static uint16_t hokku_build_tag(void)
{
    uint32_t c = frame_proto_crc32(0, (const uint8_t *)FIRMWARE_VERSION,
                                   (uint32_t)(sizeof(FIRMWARE_VERSION) - 1));
    c = frame_proto_crc32(c, (const uint8_t *)HOKKU_BUILD_TS, sizeof(HOKKU_BUILD_TS) - 1);
    return (uint16_t)(c ^ (c >> 16));
}

/* Is the image running from g_boot_seq recorded as confirmed? */
static int hokku_confirmed_here(const hokku_state_t *st)
{
    uint16_t tag = hokku_build_tag();
    return st->confirmed_slot == (uint8_t)(g_boot_seq + 1) &&
           st->confirmed_tag[0] == (uint8_t)(tag & 0xFF) &&
           st->confirmed_tag[1] == (uint8_t)(tag >> 8);
}
#endif

/* Keep this image: point the boot cfg at our own slot and drop the marker. */
static AFTER_BOOT void hokku_ota_confirm(void)
{
    hokku_state_t *st = hokku_state_get();

#if HOKKU_PANEL_FRAME_API
    if (g_panel_fault) {
        hlog("hokku: panel failed; cannot confirm\n");
        f13_fail_boot();
    }
    if (!g_rollback_armed || !f13_selected(1 - g_boot_seq))
        hokku_rescue_enter_brom();
#endif
    hokku_rollback_commit();
#if !HOKKU_BIGME_F13
    if (g_rollback_armed) {
        /* Could not repoint the cfg: the next reset rolls back. Better than
         * adopting an image we could not confirm. */
        hlog("hokku: new firmware reached the server but could not be confirmed\n");
        return;
    }
    g_ota_pending = 0;
#endif
    st->ota_pending = 0;
#if HOKKU_CONFIRM_BY_TAG
    {
        uint16_t tag = hokku_build_tag();
        st->confirmed_slot   = (uint8_t)(g_boot_seq + 1);
        st->confirmed_tag[0] = (uint8_t)(tag & 0xFF);
        st->confirmed_tag[1] = (uint8_t)(tag >> 8);
    }
#endif
    if (hokku_state_save() != 0) {
#if HOKKU_CONFIRM_BY_TAG
        /* The selector now names us, not the fallback. The state write
         * may also have landed; do not retry, reboot normally or advertise
         * confirmation without the independent state readback. */
        st->confirmed_slot = 0;
        hlog("hokku: confirmation record uncertain; entering USB recovery\n");
        hokku_rescue_enter_brom();
#else
        hlog("hokku: could not record the confirmation — the next boot asks again\n");
#endif
    }
#if HOKKU_BIGME_F13
    g_ota_pending = 0;
#endif
    hlog("hokku: new firmware reached the server: confirmed (seq %d)\n", (int)g_boot_seq);
}

static AFTER_BOOT hokku_fetch_action_t ota_fetch(void *c)
{
    (void)c;
    /* A panel failure is not a network outage. Don't repeat the drive. */
    if (g_panel_fault)
        return HOKKU_FETCH_BACKOFF;
#if HOKKU_BIGME_F13
    if (g_ota_pending && (!g_rollback_armed || !f13_selected(1 - g_boot_seq)))
        hokku_rescue_enter_brom();
#endif
    hokku_fetch_action_t action = refresh_once();
#if HOKKU_BIGME_F13
    /* Stock-preserving installation must exercise the actual frame path.
     * Treat KEEP as an unsuccessful attempt only for this decision. */
    if (g_ota_pending && g_factory_fallback && action == HOKKU_FETCH_KEEP)
        return HOKKU_FETCH_BACKOFF;
#endif
    return action;
}
static AFTER_BOOT void ota_wait_s(void *c, unsigned s)
{
    (void)c;
    if (g_panel_fault)
        return;
    hlog("hokku: new firmware: confirmation pending, trying again in %u s\n", s);
    OS_MSleep(s * 1000U);
}
static void ota_confirm(void *c)  { (void)c; hokku_ota_confirm(); }
static AFTER_BOOT void ota_rollback(void *c)
{
    (void)c;
#if HOKKU_BIGME_F13
    epd_sleep();
    f13_fail_boot();
#else
    hlog("hokku: new firmware never reached the server: rolling back to seq %d\n",
         (g_boot_seq + 1) % IMAGE_SEQ_NUM);
    OS_MSleep(200);          /* flush the log over UART */
    HAL_WDG_Reboot();        /* the cfg still names the previous slot */
#endif
}

/* A boot's first fetch: under the confirm policy when this image is pending. */
static hokku_fetch_action_t hokku_first_fetch(void)
{
    hokku_ota_first_fetch_t ops = {
        .pending  = g_ota_pending != 0,
        .fetch    = ota_fetch,
        .wait_s   = ota_wait_s,
        .confirm  = ota_confirm,
        .rollback = ota_rollback,
        .ctx      = NULL,
    };
    return hokku_ota_first_fetch(&ops);
}


/* hokku_hibernate() is now shared XR872 code in firmware/common/xr872/pm.h. */

/* True when the device should deep-sleep (vs stay awake) between refreshes. */
static int hokku_should_sleep(void)
{
    /* A host driving this screen over USB needs the console to still be there
     * next time it looks. Hibernating closes it, so interactive mode outranks
     * the configured power mode — including an explicit `power sleep`, which is
     * a standing preference rather than an instruction about right now.
     *
     * Gated on USB inside hokku_interactive_engaged(): if the cable is pulled
     * while the mode is set, this falls straight back to the configured
     * behaviour instead of sitting awake until the battery is flat. */
    if (hokku_interactive_engaged(led_usb_present()))
        return 0;

    switch (hokku_config_get()->power_mode) {
    case HOKKU_PWR_SLEEP: return 1;
    case HOKKU_PWR_AWAKE: return 0;
    default:              return !led_usb_present();   /* AUTO: sleep only on battery */
    }
}

/* Caller holds the same mutex as provisioning, interactive uploads and OTA. */
static void sleep_until_refresh(void)
{
    hokku_state_t *st = hokku_state_get();
    uint32_t secs = (uint32_t)hokku_sched_arm_sleep(&st->sched,
        (int64_t)hokku_clock_now(), (int64_t)OS_GetTime() * 1000000LL,
        HOKKU_FALLBACK_SLEEP_S, HOKKU_HIBERNATE_MAX_S);
    hokku_state_save();
    led_park_for_sleep();
#if HOKKU_PANEL_FRAME_API
    epd_sleep();
#endif
    hokku_hibernate(secs);
}

/* Awake-mode wait between refreshes: `ms`, or less if net_cb kicks it. */
static void hokku_refresh_wait(uint32_t ms)
{
    if (!OS_SemaphoreIsValid(&g_refresh_kick)) {
        OS_MSleep(ms);
        return;
    }
    while (ms > 0) {
        uint32_t slice = ms;
#if HOKKU_BIGME_F13
        if (hokku_config_get()->power_mode == HOKKU_PWR_AUTO && slice > 5000)
            slice = 5000;
#endif
        if (OS_SemaphoreWait(&g_refresh_kick, slice) == OS_OK) {
            hlog("hokku: refresh requested — fetching now\n");
            return;
        }
        ms -= slice;
#if HOKKU_BIGME_F13
        if (ms && hokku_should_sleep()) {
            OS_MutexLock(&g_ota_lock, OS_WAIT_FOREVER);
            if (hokku_should_sleep())
                sleep_until_refresh();
            OS_MutexUnlock(&g_ota_lock);
        }
#endif
    }
}

static int hokku_wifi_saved(void)
{
    const struct sysinfo *si = sysinfo_get();
    return si != NULL && si->wlan_sta_param.ssid_len > 0;
}

/*
 * No WiFi saved: wait for console provisioning. Pending F13 images leave
 * the glass alone rather than drawing the shared "cannot read config" text.
 * Unlike the ESP32 boards it stays awake rather than sleeping: the console is
 * how this board is provisioned, and hibernation would close it. The grace
 * period leaves a flasher's provisioning, right after the first boot, alone.
 */
static void hokku_wait_for_wifi_config(void)
{
    uint32_t s;

    for (s = 0; !hokku_wifi_saved() && s < HOKKU_NO_WIFI_GRACE_S; s++)
        OS_MSleep(1000);
    if (hokku_wifi_saved())
        return;
#if HOKKU_BIGME_F13
    hlog("hokku: no WiFi saved — provision with tools/f13_join.py\n");
#else
    hlog("hokku: no WiFi saved — provision with: wifi <ssid> <password>\n");
#endif
    if (!hokku_interactive_engaged(led_usb_present())) {
        OS_MutexLock(&g_ota_lock, OS_WAIT_FOREVER);
        if (!hokku_wifi_saved())
            hokku_show(HOKKU_MSG_CONFIG_MISSING);
        OS_MutexUnlock(&g_ota_lock);
    }
    while (!hokku_wifi_saved()) {
#if HOKKU_BIGME_F13
        /* Provisioning needs a USB host. Do not drain the battery waiting
         * forever when an unconfigured pending installation loses USB. */
        if (g_ota_pending && !led_usb_present() && OS_GetTime() >= 180) {
            OS_MutexLock(&g_ota_lock, OS_WAIT_FOREVER);
            if (!hokku_wifi_saved())
                ota_rollback(NULL);
            OS_MutexUnlock(&g_ota_lock);
            return;
        }
#endif
        OS_MSleep(1000);
    }
}

static AFTER_BOOT void refresh_thread_fn(void *arg)
{
    (void)arg;
#if HOKKU_BIGME_F13
    while (!g_console_ready)
        OS_MSleep(10);
    if (!g_timer_wake && g_ota_pending)
        OS_MSleep(60000);
#endif
    hlog("hokku: refresh thread started (wake=%s%s)\n", g_wake,
         g_ota_pending ? ", new firmware" : "");

    OS_MutexLock(&g_ota_lock, OS_WAIT_FOREVER);
    if (!g_epd_ready) {
        hlog("hokku: EPD init\n");
        epd_init();
        g_epd_ready = 1;
    }

    OS_MutexUnlock(&g_ota_lock);
    hokku_wait_for_wifi_config();

    int first = 1;
    while (1) {
        /* USB-interactive mode: a host owns the screen, so do not fetch and do
         * not repaint. Checked before taking the lock — a fetch holds it for the
         * length of a network round trip, and a `frame` upload waiting behind
         * that would stall for seconds with the host already mid-protocol.
         * Polled rather than event-driven because the thread has to keep
         * re-testing anyway: the mode is plain RAM and the USB cable can move.
         * Except for the first fetch of a new firmware image: it decides there,
         * in this boot, whether it stays (common/all/ota_confirm.h). */
        if (!(first && g_ota_pending) && hokku_interactive_engaged(led_usb_present())) {
            OS_MSleep(500);
            continue;
        }

        /* Hold the OTA/flash lock across the fetch (which may itself run an OTA
         * on X-Firmware-Update) so a console `ota` can't run concurrently. */
        OS_MutexLock(&g_ota_lock, OS_WAIT_FOREVER);
#if HOKKU_BIGME_F13
        led_set_red();
#endif
        if (first)
            hokku_first_fetch();     /* may confirm, or roll back (reboot) */
        else
            refresh_once();          /* may reboot via OTA */
#if HOKKU_BIGME_F13
        led_set_off();
#endif
        first = 0;

        hokku_state_t *st = hokku_state_get();
        int64_t now  = (int64_t)hokku_clock_now();
        int64_t mono = (int64_t)OS_GetTime() * 1000000LL;

        if (hokku_should_sleep()) {
            /* Battery: hibernate until the server's next fetch time, the timer
             * corrected for the learned drift and capped at the wake timer's
             * range. The record goes to flash first: hibernation is a reboot. */
            sleep_until_refresh();
            OS_MutexUnlock(&g_ota_lock);
        } else {
            /* USB/awake: wait out the schedule on the running clock (no drift
             * correction while awake), or less if the network comes back up. A
             * kick from before this wait (the boot's own NETWORK_UP) is stale. */
            hokku_state_save();
            if (OS_SemaphoreIsValid(&g_refresh_kick))
                OS_SemaphoreWait(&g_refresh_kick, 0);
            uint32_t wait_ms = (uint32_t)hokku_sched_remaining_s(&st->sched, now, mono,
                                                                  HOKKU_FALLBACK_SLEEP_S) * 1000U;
            OS_MutexUnlock(&g_ota_lock);
            hokku_refresh_wait(wait_ms);
        }
    }
}

static void net_cb(uint32_t event, uint32_t data, void *arg)
{
    uint16_t type = EVENT_SUBTYPE(event);

    hlog("hokku: net event 0x%04x data=0x%08x\n", (unsigned)type, (unsigned)data);

    switch (type) {
    case NET_CTRL_MSG_WLAN_CONNECTED: {
        hokku_config_t *cfg = hokku_config_get();
        struct netif   *nif = netif_list;
        ip_addr_t       ip, gw, nm;

        if (!nif) {
            hlog("hokku: WLAN connected but no netif yet\n");
            break;
        }
        if (cfg->use_dhcp) {
            /* Leave the SDK's DHCP client running; it fires NETWORK_UP on lease. */
            hlog("hokku: WLAN connected, using DHCP\n");
            break;
        }
        /* Static IP from config. The SDK has already brought the netif up (it
         * started DHCP on link-up), so a bare netif_set_up() is a no-op and fires
         * no callback. lwIP 2.x only fires the status callback (which the SDK maps
         * to NETWORK_UP) when the address actually changes via netif_set_addr() —
         * direct nif->ip_addr = ... does NOT trigger it. ip_2_ip4() pulls the v4
         * address out of the dual-stack ip_addr_t union. */
        if (!ipaddr_aton(cfg->ip, &ip) || !ipaddr_aton(cfg->gw, &gw) ||
            !ipaddr_aton(cfg->nm, &nm)) {
            hlog("hokku: bad static IP in config — leaving DHCP to run\n");
            break;
        }
        dhcp_stop(nif);
        netif_set_addr(nif, ip_2_ip4(&ip), ip_2_ip4(&nm), ip_2_ip4(&gw));
        netif_set_up(nif);
        hlog("hokku: static IP set  %s  gw=%s\n", cfg->ip, cfg->gw);
        break;
    }
    case NET_CTRL_MSG_NETWORK_UP: {
        struct netif *nif2 = netif_list;
        if (nif2)
            hlog("hokku: network up  ip=%s\n", ipaddr_ntoa(&nif2->ip_addr));
        g_net_up = 1;
        /* Reconnect / network switch: check in now, don't sleep it out. */
        if (OS_ThreadIsValid(&g_refresh_thread) && OS_SemaphoreIsValid(&g_refresh_kick))
            OS_SemaphoreRelease(&g_refresh_kick);
        break;
    }
    case NET_CTRL_MSG_NETWORK_DOWN:
        hlog("hokku: network down\n");
        g_net_up = 0;
        break;
    default:
        break;
    }
}
#endif /* !HOKKU_TRIAL */

/*
 * XR872AT XIP bias fix.
 *
 * On this silicon the flash instruction cache maps the XIP VMA window (base
 * 0x400000) to flash via OPI_MEM_CTRL->BIAS_ADDR0 (0x4000B088): the low 28 bits
 * hold the flash byte offset where the XIP image starts, bit31 enables the bias.
 * (The arch-v1 FLASH_CACHE->READ_BIAS_ADDR register at 0x4000C098 does NOT exist
 *  on this part — confirmed: zero references in OEM firmware.)
 *
 * Our app_xip section data sits at flash 0x13040 (header at 0x13000). When the
 * bias is left at 0 the bootloader's identity map sends VMA 0x470534
 * (platform_init_level1) to flash[0x70534] = wrong code -> MemManage fault at
 * PC=0x40000000. The SDK's stock platform_init_level0 is supposed to program the
 * bias via image_get_section_addr()+HAL_Xip_Init(), but on our build it ends up
 * 0 (suspected: section lookup fails before the console UART is up, so its error
 * print is lost). We override the __weak level0 to mirror the stock minimal init
 * (pm_start, flash, image), call HAL_Xip_Init() with the offset hardcoded so it
 * cannot depend on the failing lookup, then force BIAS_ADDR0 as a safety net.
 */
#ifndef OPI_MEM_CTRL_BIAS_ADDR0   /* the host tests point it at a variable */
#define OPI_MEM_CTRL_BIAS_ADDR0   (*(volatile uint32_t *)0x4000B088U)
#endif
#define XIP_BIAS_ENABLE           0x80000000U

/*
 * Phase B rollback test: set HOKKU_B_BREAK_XIP to 1 to build a DELIBERATELY BROKEN
 * candidate. The XIP bias is pointed at a wrong flash offset (slot-1's app_xip),
 * so the first XIP instruction after platform_init_level0 faults — reproducing the
 * no-boot brick class. The rollback arm in hokku_rollback_arm() runs BEFORE
 * HAL_Xip_Init(), so the candidate still repoints the cfg to the good slot and arms
 * the watchdog before it faults; the watchdog must then roll back to the OEM.
 */
#define HOKKU_B_BREAK_XIP 0

/*
 * app_xip flash offset is PER-SLOT. slot 0's app_xip data sits at 0x13040 (header
 * 0x13000 + 0x40); the two A/B app-chains are one image-area apart, so slot 1's is
 * 0x13040 + XIP_SLOT_STRIDE = 0x18C040. XIP_SLOT_STRIDE is the app-base spacing
 * (slot1 app base 0x181000 - slot0 app base 0x8000). An image running from slot N
 * MUST map its OWN app_xip: a fixed slot-0 offset would send a slot-1 (OTA'd) image
 * to slot 0's code on its first XIP instruction and MemManage-fault. So the offset
 * is derived from the slot we actually booted, not hardcoded.
 *
 * Both values are pinned by the build: image.cfg places app_xip at flash_offs
 * 76K (0x13000, + the 64-byte section header) of every image, and the slot
 * spacing is the boot header's (bl_size 0x8000, slot 1 at 0x181000), which the
 * Bigme F13 shares with the F7. ci-build checks the app_xip offset in the
 * built image (common/xr872/tools/check_image.sh).
 */
#define XIP_FLASH_DATA_OFFSET     0x13040U   /* slot 0 app_xip data */
#define XIP_SLOT_STRIDE           0x179000U  /* per-slot app_xip spacing */
#define XIP_SLOT0_APP_ADDR        0x8000U    /* slot 0 app base = bl_size */

extern void pm_start(void);
extern int  HAL_Flash_Init(uint32_t flash);
extern int  image_init(uint32_t flash, uint32_t addr, uint32_t max_size);
extern int  HAL_Xip_Init(uint32_t flash, uint32_t xaddr);
extern void platform_cache_init(void);

/* Flash offset of the app_xip section for the slot we booted from (boot_seq). */
static uint32_t hokku_xip_offset(uint32_t boot_seq)
{
#if HOKKU_B_BREAK_XIP
    (void)boot_seq;
    return 0x18C040U;   /* deliberately slot-1's offset while on slot 0 -> XIP fault (rollback test) */
#else
    return XIP_FLASH_DATA_OFFSET + boot_seq * XIP_SLOT_STRIDE;
#endif
}

/*
 * Arm A/B try-boot rollback. Runs from SRAM in platform_init_level0, BEFORE
 * HAL_Xip_Init() and before any XIP code executes — so it guards the exact
 * no-boot brick class (a wrong XIP bias faults the moment the
 * first XIP instruction runs, which is after level0 returns).
 *
 * F7 starts the watchdog after writing the selector. F13 starts it with
 * ROM-on-reset before the hatch and keeps that flag until fallback selection
 * is verified. check_boot_placement.sh checks the ROM/SRAM call tree.
 *
 * Either slot may be the one booted: the target is always the other one, so an
 * image in slot 0 falls back to slot 1 and an image in slot 1 to slot 0.
 */
#if HOKKU_RESCUE_HATCH
/*
 * The boot header this firmware is built for, exactly: the stock Bigme F13
 * layout (the F7's too), as the SDK's image_init() decodes it into the OTA
 * parameters. bl_size 0x8000, slot 0 at 0x8000, slot 1 one XIP_SLOT_STRIDE
 * further (the pinned XIP offsets), the boot cfg ("selector") in its own 4 KB
 * at 0x180000 on flash 0, and no XZ slot (an XZ size would let the loader
 * decompress into slot 0). The header's image size (priv[2], 0x5FC KB)
 * includes the 32 KB loader, so img_max_size is 0x5DC KB (slot 1
 * [0x181000, 0x2F8000)). Anything else is not a layout this firmware knows:
 * the boot cfg is not touched.
 */
#define HOKKU_OTA_CFG_ADDR        0x180000U
#define HOKKU_OTA_CFG_SIZE        0x1000U
#define HOKKU_IMG_MAX_KB          (0x5FCU - XIP_SLOT0_APP_ADDR / 1024U)

static int hokku_layout_known(const image_ota_param_t *iop)
{
    return iop != NULL &&
           iop->bl_size == XIP_SLOT0_APP_ADDR &&
           iop->addr[0] == XIP_SLOT0_APP_ADDR &&
           iop->addr[1] == XIP_SLOT0_APP_ADDR + XIP_SLOT_STRIDE &&
           iop->ota_addr == HOKKU_OTA_CFG_ADDR && iop->ota_size == HOKKU_OTA_CFG_SIZE &&
           iop->ota_flash == 0 && iop->flash[0] == 0 && iop->flash[1] == 0 &&
           iop->img_max_size == HOKKU_IMG_MAX_KB &&
           iop->img_xz_max_size == IMAGE_INVALID_SIZE;
}
#endif

#if !HOKKU_TRIAL
static void hokku_rollback_arm(void)
{
    image_cfg_t   cfg;
#if !HOKKU_BIGME_F13
    WDG_InitParam wdg;
#endif
    g_boot_seq = image_get_running_seq();
    image_seq_t good = (image_seq_t)((g_boot_seq + 1) % IMAGE_SEQ_NUM);

#if HOKKU_RESCUE_HATCH
    /* Touch the boot cfg only under the exact boot header this image is built
     * for, and only when it reads as VERIFIED for the slot we run from: the
     * SDK's image_init() falls back to seq 0 when it cannot read the cfg, and
     * a slot-1 image trusting that would take ITSELF for the fallback. */
    const image_ota_param_t *iop = image_get_ota_param();
    if (g_boot_seq >= IMAGE_SEQ_NUM || !hokku_layout_known(iop) || iop->running_seq != g_boot_seq) {
        hokku_rescue_enter_brom();
    }
    if (image_get_cfg(&cfg) != 0 || cfg.state != IMAGE_STATE_VERIFIED || cfg.seq != g_boot_seq) {
        hokku_rescue_enter_brom();
    }
#endif

#if HOKKU_BIGME_F13
    hokku_state_t rec;
    int recorded = f13_read_confirmation(&rec);
    g_boot_confirmed = recorded && hokku_confirmed_here(&rec);
    f13_slot_kind_t kind = f13_valid_slot(iop, good, 1);
    g_factory_fallback = kind == F13_SLOT_FACTORY;
    if (kind == F13_SLOT_INVALID ||
        (!g_factory_fallback && (!recorded || rec.ota_pending == good + 1) &&
         !f13_same_application(iop))) {
        /* An interrupted paired OTA can leave a blank or quarantined peer.
         * A new build cannot use that exception to get as far as XIP or
         * SDK init (which can itself write sysinfo). */
        /* Only a journalled OTA can explain a missing peer. A confirmed
         * stock-preserving installation must still validate OEM on every boot. */
        if (!g_boot_confirmed || rec.ota_pending != good + 1)
            hokku_rescue_enter_brom();
        g_degraded = 1;
        HOKKU_ARM_RESULT("not armed: no trusted peer; confirmed build only");
        return;
    }
#else
    if (image_check_sections(good) != IMAGE_VALID)
        return;
#endif

    cfg.seq   = good;
    cfg.state = IMAGE_STATE_VERIFIED;
    if (image_set_cfg(&cfg) != 0) {
        /* No proven fallback selection. F13 must not continue to XIP. */
#if HOKKU_BIGME_F13
        hokku_rescue_enter_brom();
#else
        return;
#endif
    }
#if HOKKU_RESCUE_HATCH
    /* image_set_cfg() compares its own write; this reads the cfg back the way
     * the next boot's image_init() decodes it. */
    if (image_get_cfg(&cfg) != 0 || cfg.seq != good || cfg.state != IMAGE_STATE_VERIFIED) {
        hokku_rescue_enter_brom();
    }
#endif

#if !HOKKU_BIGME_F13
    memset(&wdg, 0, sizeof(wdg));
    wdg.hw.event      = WDG_EVT_RESET;
    wdg.hw.timeout    = WDG_TIMEOUT_16SEC;
    wdg.hw.resetCycle = WDG_DEFAULT_RESET_CYCLE;
    HAL_WDG_Init(&wdg);
    HAL_WDG_Start();
#endif
    g_rollback_armed = 1;
    HOKKU_ARM_RESULT("armed: boot cfg read back VERIFIED for the other slot before XIP");
}

/*
 * Confirm this image: re-point the OTA cfg back at our own slot and stop the
 * watchdog. A normally booted image does this at the boot milestone
 * (hokku_rollback_boot_ok); an image an OTA just installed does it once a fetch
 * has reached the server (hokku_ota_confirm). Reaching the milestone means the
 * brick class (no-boot) did not occur, which is exactly what the watchdog
 * guards against; functional faults past here are recoverable normally.
 */
AFTER_BOOT void hokku_rollback_commit(void)
{
    image_cfg_t cfg;

    if (!g_rollback_armed)
        return;

    cfg.seq   = g_boot_seq;
    cfg.state = IMAGE_STATE_VERIFIED;
    if (image_set_cfg(&cfg) != 0) {
#if HOKKU_BIGME_F13
        f13_fail_boot();
#else
        hlog("hokku: rollback COMMIT FAILED (set_cfg) — will roll back to seq %d\n",
               (g_boot_seq + 1) % IMAGE_SEQ_NUM);
        return;
#endif
    }
#if HOKKU_BIGME_F13
    if (!f13_selected(g_boot_seq))
        hokku_rescue_enter_brom();
#endif
    HAL_WDG_Stop();
    g_rollback_armed = 0;
#if !HOKKU_BIGME_F13
    hlog("hokku: boot confirmed healthy; running seq %d, rollback disarmed\n",
           g_boot_seq);
#endif
}

/*
 * Boot milestone: after SDK init (F13 also requires settings, observer and
 * refresh task setup), before waiting for a fetch or driving the EPD. A
 * pending image stops the watchdog but leaves the fallback selected.
 */
static void hokku_rollback_boot_ok(int pending)
{
    if (!g_rollback_armed)
        return;
    if (!pending) {
        hokku_rollback_commit();
        return;
    }
    HAL_WDG_Stop();
    hlog("hokku: new firmware in seq %d; seq %d stays selected until confirmation\n",
         (int)g_boot_seq, (g_boot_seq + 1) % IMAGE_SEQ_NUM);
}
#endif /* !HOKKU_TRIAL */

#if HOKKU_TRIAL
/*
 * Trial image (HOKKU_TRIAL=1): a boot from slot 1 must put slot 0 back
 * in charge and prove that it did before any diagnostic runs.
 * The SDK loader has no one-shot boot: a
 * VERIFIED cfg naming slot 1 starts slot 1 on EVERY reset, so until the cfg
 * reads slot 0 again any reset must end in the ROM download mode instead
 * (the host repairs the cfg from there), never in this image again or in
 * code that has not run before.
 *
 * Order (level0, before XIP):
 *   1. guard: boot flag SYS_UPDATE (read back) and a 16 s watchdog, so a hang
 *      or fault anywhere below resets into the ROM download mode;
 *   2. the rescue hatch (5 s window);
 *   3. pm_start, HAL_Flash_Init, image_init: both must succeed;
 *   4. the exact stock boot header (hokku_layout_known);
 *   5. started from slot 1 by a cfg that reads VERIFIED slot 1 (image_init's
 *      running seq falls back to 0 on a read error, so the cfg is read here);
 *   6. slot 0 passes image_check_sections();
 *   7. cfg -> VERIFIED slot 0, then read back as VERIFIED slot 0;
 *   8. boot flag back to COLD_RESET (read back): from here any reset starts
 *      slot 0;
 *   9. XIP for slot 1 (must succeed).
 * Any failure prints what happened and what the boot cfg is known to hold,
 * then enters the ROM download mode. Nothing else here writes flash.
 */
enum { TRIAL_CFG_UNTOUCHED, TRIAL_CFG_UNKNOWN, TRIAL_CFG_SLOT0 };

static void hokku_trial_fail(const char *step, int cfg_known) __attribute__((noreturn));
static void hokku_trial_fail(const char *step, int cfg_known)
{
    static const char *const cfg_msg[] = {
        "hokku: trial: boot cfg not written\r\n",
        "hokku: trial: boot cfg state UNKNOWN - read it from the ROM before anything else\r\n",
        "hokku: trial: boot cfg read back VERIFIED slot 0\r\n",
    };

    hokku_rescue_print("\r\nhokku: trial: FAILED: ");
    hokku_rescue_print(step);
    hokku_rescue_print("\r\n");
    hokku_rescue_print(cfg_msg[cfg_known]);
    hokku_rescue_print("hokku: trial: entering the ROM download mode\r\n");
    hokku_rescue_enter_brom();
}

/* Step 1: from here on a reset enters the ROM download mode. */
static void hokku_trial_guard(void)
{
    WDG_InitParam wdg;

    if (!hokku_rescue_brom_on_reset(true))
        hokku_trial_fail("ROM-on-reset could not be set", TRIAL_CFG_UNTOUCHED);
    memset(&wdg, 0, sizeof(wdg));
    wdg.hw.event      = WDG_EVT_RESET;
    wdg.hw.timeout    = WDG_TIMEOUT_16SEC;
    wdg.hw.resetCycle = WDG_DEFAULT_RESET_CYCLE;
    if (HAL_WDG_Init(&wdg) != HAL_OK)
        hokku_trial_fail("watchdog init", TRIAL_CFG_UNTOUCHED);
    HAL_WDG_Start();
    hokku_rescue_print("\r\nhokku: trial: ROM download mode on any reset until the boot cfg "
                       "reads slot 0\r\n");
}

/* Steps 4-8. Returns only with the boot cfg read back as VERIFIED slot 0. */
static void hokku_trial_arm(int init_ok)
{
    image_cfg_t cfg;

    if (!init_ok)
        hokku_trial_fail("flash or image init", TRIAL_CFG_UNTOUCHED);
    if (!hokku_layout_known(image_get_ota_param()))
        hokku_trial_fail("not the stock boot header", TRIAL_CFG_UNTOUCHED);
    g_boot_seq = image_get_running_seq();
    if (g_boot_seq != 1 || image_get_cfg(&cfg) != 0 || cfg.seq != 1 ||
        cfg.state != IMAGE_STATE_VERIFIED)
        hokku_trial_fail("not started from slot 1 by a VERIFIED boot cfg", TRIAL_CFG_UNTOUCHED);
    if (image_check_sections(0) != IMAGE_VALID)
        hokku_trial_fail("slot 0 holds no valid image", TRIAL_CFG_UNTOUCHED);

    cfg.seq   = 0;
    cfg.state = IMAGE_STATE_VERIFIED;
    if (image_set_cfg(&cfg) != 0)
        hokku_trial_fail("boot cfg write", TRIAL_CFG_UNKNOWN);
    if (image_get_cfg(&cfg) != 0 || cfg.seq != 0 || cfg.state != IMAGE_STATE_VERIFIED)
        hokku_trial_fail("boot cfg readback", TRIAL_CFG_UNKNOWN);
    g_rollback_armed = 1;

    if (!hokku_rescue_brom_on_reset(false))
        hokku_trial_fail("ROM-on-reset could not be cleared", TRIAL_CFG_SLOT0);
    HOKKU_ARM_RESULT("boot cfg read back VERIFIED slot 0 before XIP; any reset starts slot 0");
    hokku_rescue_print("hokku: trial: boot cfg read back VERIFIED slot 0; any reset now "
                       "starts slot 0\r\n");
}
#endif /* HOKKU_TRIAL */

#if HOKKU_B0_WDGTEST
/* Phase B0 watchdog-semantics test. Prints reset cause; on a cold/power-on boot it
 * arms WDG_EVT_RESET (2 s) and hangs; on a watchdog-induced boot it reports and halts. */
static void hokku_b0_wdgtest(void)
{
    int pwron   = !!(g_b0_rst_src & RST_SRC_PWRON_BIT);
    int wdg_all = !!(g_b0_rst_src & RST_SRC_WDG_ALL_BIT);
    int wdg_cpu = (g_b0_rst_src & RST_SRC_WDG_CPU_MASK) >> 9;

    printf("\nB0: reset_source=0x%08x (pwron=%d wdg_all=%d wdg_cpu=%d)\n",
           (unsigned)g_b0_rst_src, pwron, wdg_all, wdg_cpu);
    printf("B0: boot_flag=0x%x (0==COLD_RESET) boot_arg=0x%08x wdg_cfg=0x%08x\n",
           (unsigned)g_b0_boot_flag, (unsigned)g_b0_boot_arg, (unsigned)g_b0_wdg_cfg);

    if (wdg_all || wdg_cpu) {
        /* Loop-print the verdict so a UART capture started any time after the
         * CH340 re-enumerates (post power-on) will catch it. No re-arm. */
        const char *verdict = (wdg_all && g_b0_boot_flag == 0)
            ? "PASS — rollback reset semantics are SAFE"
            : "FAIL — DO NOT trust rollback";
        while (1) {
            printf("B0: *** WATCHDOG RESET CONFIRMED — bootloader ran, app re-reached. ***\n");
            printf("B0: WDG timeout %s a full system reset; boot_flag %s COLD_RESET.\n",
                   wdg_all ? "PRODUCED" : "did NOT produce (CPU-only)",
                   g_b0_boot_flag == 0 ? "==" : "!=");
            printf("B0: F1 verdict: %s\n", verdict);
            OS_MSleep(2000);
        }
    }

    printf("B0: cold/power-on boot — arming HAL_WDG_Init(WDG_EVT_RESET, 2s)+Start, then hanging.\n");
    printf("B0: expect a reset in ~2 s; watch for the bootloader log + this app re-running.\n");
    {
        WDG_InitParam wdg;
        memset(&wdg, 0, sizeof(wdg));
        wdg.hw.event      = WDG_EVT_RESET;
        wdg.hw.timeout    = WDG_TIMEOUT_2SEC;
        wdg.hw.resetCycle = WDG_DEFAULT_RESET_CYCLE;
        HAL_WDG_Init(&wdg);
        HAL_WDG_Start();
    }
    while (1) { }   /* hang, no feed -> watchdog must fire */
}
#endif /* HOKKU_B0_WDGTEST */

#if HOKKU_RESCUE_HATCH
/*
 * `status`: the boot cfg as it reads right now and the slot it selects. Per
 * the SDK loader only a VERIFIED cfg selects its slot; any other cfg,
 * unreadable included, selects slot 0 (and a slot that fails to load falls
 * back to slot 0 too, which this cannot see).
 */
static int hokku_status_boot_cfg(void)
{
    image_cfg_t cfg;
    int sel;

    if (image_get_cfg(&cfg) != 0) {
        printf("status: boot_cfg=unreadable\n");
        return -1;
    }
    sel = cfg.state == IMAGE_STATE_VERIFIED ? (int)cfg.seq : 0;
    printf("status: boot_cfg=seq %d %s (selects slot %d, %s)\n", (int)cfg.seq,
           cfg.state == IMAGE_STATE_VERIFIED ? "VERIFIED" : "NOT verified", sel,
           sel == (int)g_boot_seq ? "this image" : "the other slot");
    return cfg.state == IMAGE_STATE_VERIFIED ? sel : -1;
}
#endif

#if HOKKU_TRIAL
/* `status` (trial): which image this is and what the boot cfg holds. */
void hokku_status_print(void)
{
    printf("status: fw=%s model=%s image=%s %s\n", FIRMWARE_VERSION, SCREEN_MODEL,
           hokku_target_marker, hokku_trial_marker);
#if HOKKU_GUARDED
    printf("status: slot=%d HOKKU_GUARDED:1; idle=%d ota=off\n",
           (int)g_boot_seq, guarded_idle());
#elif HOKKU_TRIAL_NETWORK
    printf("status: slot=%d trial: RAM network, never confirmed\n", (int)g_boot_seq);
#elif HOKKU_TRIAL_PANEL
    printf("status: slot=%d trial: USB panel, never confirmed\n", (int)g_boot_seq);
#elif HOKKU_TRIAL_WATCHDOG
    printf("status: slot=%d trial: watchdog expiry, never confirmed\n", (int)g_boot_seq);
#else
    printf("status: slot=%d trial: serial only, never confirmed\n", (int)g_boot_seq);
#endif
    printf("status: fallback=%s\n", g_arm_result);
    hokku_status_boot_cfg();
}
#else
/*
 * `status` console command: which image this is, where it booted from, whether
 * it is confirmed, and how the panel is doing. Facts only, no secrets (no WiFi
 * credentials, no server URL).
 */
AFTER_BOOT void hokku_status_print(void)
{
    const char *confirm;
    printf("status: fw=%s model=%s image=%s %s\n", FIRMWARE_VERSION, SCREEN_MODEL,
           hokku_target_marker, hokku_trial_marker);
#if HOKKU_BIGME_F13
    /* Don't even inspect the selector during SDK startup or a transfer.
     * Keep the same lock through the entire snapshot. The setup tool reads
     * only through confirm=, so upgrade readiness has to precede it. */
    if (!g_console_ready || OS_MutexLock(&g_ota_lock, 0) != OS_OK) {
        printf("status: upgrade=busy\nstatus: provision=busy\nstatus: ota=blocked\n");
        return;
    }
    if (hokku_status_boot_cfg() != (g_rollback_armed ? 1 - g_boot_seq : g_boot_seq)) {
        printf("status: upgrade=busy\nstatus: provision=busy\nstatus: ota=blocked\n");
        OS_MutexUnlock(&g_ota_lock);
        return;
    }
    printf("status: upgrade=ready\n");
    if (g_degraded)
        confirm = "degraded (no trusted fallback; USB repair required)";
    else if (g_ota_pending && g_factory_fallback)
        confirm = "pending (display required)";
    else
#endif
    if (g_ota_pending)
        confirm = "pending (confirms when a fetch reaches the server)";
    else if (g_rollback_armed)
        confirm = "NOT confirmed (boot cfg could not be pointed back here)";
    else
        confirm = "confirmed";

    const hokku_state_t *st = hokku_state_get();
    printf("status: slot=%d rollback_armed=%d confirm=%s\n", (int)g_boot_seq,
           g_rollback_armed, confirm);
#if HOKKU_RESCUE_HATCH
    printf("status: fallback=%s\n", g_arm_result);
    printf("status: provision=ready\n");
    printf("status: ota=%s\n", !hokku_ab_ready() ? "blocked" :
           g_factory_fallback ? "factory-consent-required" : "ready");
#else
    {
        image_cfg_t cfg;

        if (image_get_cfg(&cfg) == 0)
            printf("status: boot_cfg=seq %d (%s)\n", (int)cfg.seq,
                   cfg.seq == g_boot_seq ? "this image" : "the other slot");
        else
            printf("status: boot_cfg=unreadable\n");
    }
#endif
    printf("status: confirmed_record=%d ota_pending_record=%d\n",
           (int)st->confirmed_slot - 1, (int)st->ota_pending - 1);
    printf("status: panel=%s fault=%d last_frame=%s\n",
           g_epd_ready ? "ready" : "not initialised", g_panel_fault, g_frame_last);
#if HOKKU_BIGME_F13
    OS_MutexUnlock(&g_ota_lock);
#endif
}
#endif /* HOKKU_TRIAL */

#if HOKKU_RESCUE_HATCH
/*
 * Strong override of the SDK's __weak platform_init_level0 (runs from SRAM,
 * before XIP is mapped), Bigme F13.
 *
 * The early rescue hatch (AGENTS.md, flashing rule 3; design and code after
 * tenRabbits' Bigme F7 Pro port, Dmitry Novikov) opens FIRST, before
 * pm_start, the flash and image init and the boot cfg write, so none of
 * those can take it with them. Both trial and production arm ROM-on-reset
 * and start the watchdog before listening. The hatch needs only UART0
 * (stdout_init, before main) and ROM/SRAM code. On the magic it reboots
 * into the BROM. Verify the boot path before mapping the running slot.
 */
void platform_init_level0(void)
{
    uint32_t xip_off;
    int      init_ok;

#if HOKKU_TRIAL
    hokku_trial_guard();
    hokku_rescue_hatch(HOKKU_RESCUE_WINDOW_TRIAL_MS);
#else
    WDG_InitParam guard = {0};
    guard.hw.event = WDG_EVT_RESET;
    guard.hw.timeout = WDG_TIMEOUT_16SEC;
    guard.hw.resetCycle = WDG_DEFAULT_RESET_CYCLE;
    if (!hokku_rescue_brom_on_reset(true) || HAL_WDG_Init(&guard) != HAL_OK)
        hokku_rescue_enter_brom();
    HAL_WDG_Start();
    hokku_rescue_hatch(hokku_rescue_is_hibernation_wake() ?
                       HOKKU_RESCUE_WINDOW_WAKE_MS : HOKKU_RESCUE_WINDOW_TRIAL_MS);
#endif
    pm_start();
    init_ok = HAL_Flash_Init(0) == 0 && image_init(0, 0, 0) == 0;
#if HOKKU_TRIAL
    hokku_trial_arm(init_ok);
    xip_off = hokku_xip_offset(g_boot_seq);
    if (HAL_Xip_Init(0, xip_off) != 0)
        hokku_trial_fail("XIP init", TRIAL_CFG_SLOT0);
#else
    /* Never guess a slot on a failed init or map another image into XIP. */
    if (!init_ok)
        hokku_rescue_enter_brom();
    hokku_rollback_arm();
    if (g_rollback_armed && !hokku_rescue_brom_on_reset(false))
        hokku_rescue_enter_brom();
    xip_off = hokku_xip_offset(g_boot_seq);
    if (HAL_Xip_Init(0, xip_off) != 0)
        hokku_rescue_enter_brom();
#endif
    platform_cache_init();
    /* Belt-and-suspenders, as on the F7: force the bias. */
    OPI_MEM_CTRL_BIAS_ADDR0 = XIP_BIAS_ENABLE | xip_off;
}
#else
/* Strong override of the SDK's __weak platform_init_level0 (runs from SRAM). */
void platform_init_level0(void)
{
    uint32_t boot_seq;

    pm_start();
    HAL_Flash_Init(0);
    image_init(0, 0, 0);
    /* Cached from image_init's cfg read; capture BEFORE hokku_rollback_arm()
     * repoints the persisted cfg, so it reflects the slot we actually booted. */
    boot_seq = (uint32_t)image_get_running_seq();
#if HOKKU_B0_WDGTEST
    /* Capture reset-cause registers as early as possible (raw, no HAL/XIP dependency)
     * and do NOT arm the A/B rollback — B0 must keep the cfg pointing at itself. */
    g_b0_rst_src   = PRCM_CPU_RESET_SOURCE_REG;
    g_b0_boot_flag = PRCM_CPUA_BOOT_FLAG_REG & 0xF;
    g_b0_boot_arg  = PRCM_CPUA_BOOT_ARG_REG;
    g_b0_wdg_cfg   = WDG_CFG_REG;
#else
    hokku_rollback_arm();                     /* repoint cfg to good slot + arm WDG */
#endif
    {
        uint32_t xip_off = hokku_xip_offset(boot_seq);   /* per-slot: booted slot's app_xip */
        HAL_Xip_Init(0, xip_off);            /* sets read mode + BIAS_ADDR0 */
        platform_cache_init();
        /* Belt-and-suspenders: force the bias in case HAL_Xip_Init bailed early
         * (e.g. flash chip not recognized) before programming the register. */
        OPI_MEM_CTRL_BIAS_ADDR0 = XIP_BIAS_ENABLE | xip_off;
    }
}
#endif /* HOKKU_RESCUE_HATCH */

#if HOKKU_TRIAL
#if HOKKU_TRIAL_PANEL || HOKKU_TRIAL_NETWORK
/* The SDK starts the console inside platform_init(), so a command may arrive
 * before main has stopped the guard. Never power a panel in that window. */
static volatile int g_trial_ready;

int hokku_trial_io_ready(void)
{
    image_cfg_t cfg;
    return g_trial_ready && g_rollback_armed && g_boot_seq == 1 &&
           image_get_cfg(&cfg) == 0 && cfg.state == IMAGE_STATE_VERIFIED && cfg.seq == 0;
}
#endif

int main(void)
{
    platform_init();
#if !HOKKU_TRIAL_WATCHDOG
    HAL_WDG_Stop();
#endif
    printf("\nhokku %s TRIAL firmware\n", SCREEN_NAME);
    printf("hokku: image %s %s\n", hokku_target_marker, hokku_trial_marker);
    hokku_status_print();
#if HOKKU_TRIAL_WATCHDOG
    /* Unlike the old self-rebooting B0 experiment, level0 has already put
     * stock back in charge. Recheck before deliberately withholding service. */
    image_cfg_t cfg;
    if (!g_rollback_armed || g_boot_seq != 1 || image_get_cfg(&cfg) != 0 ||
        cfg.seq != 0 || cfg.state != IMAGE_STATE_VERIFIED)
        hokku_trial_fail("watchdog fallback recheck", TRIAL_CFG_UNKNOWN);
    hokku_rescue_print("hokku: trial: waiting for guard timeout; stock selected\r\n");
    for (;;) { }   /* hardware timeout only: no feed, reset command or software reboot */
#else
#if HOKKU_GUARDED
    g_trial_ready = 1;
    guarded_boot();
#elif HOKKU_TRIAL_NETWORK
    g_trial_ready = 1;
    printf("hokku: trial: network diagnostic; RAM only, no automatic refresh\n");
#elif HOKKU_TRIAL_PANEL
    g_trial_ready = 1;
    printf("hokku: trial: USB panel idle; no automatic refresh\n");
#else
    printf("hokku: trial: serial only; commands: status, upgrade\n");
#endif
    return 0;
#endif
}
#else
/*
 * WiFi credential persistence.
 *
 * The SDK's `net sta config` only sets the runtime wpa_supplicant config — it is
 * NOT written to flash, so a cold boot comes up with no network. sysinfo (fdcm at
 * PRJCONF_SYSINFO_ADDR, see prj_config.h) is the persistent store: wlan_sta_param
 * holds ssid/psk and sysinfo_save() writes it to flash. Nothing in the SDK auto-
 * connects from it, so we do both halves here:
 *   - hokku_wifi_provision(): save creds to sysinfo + connect now  (`wifi` command)
 *   - hokku_wifi_connect_saved(): at boot, connect from saved sysinfo creds
 *
 * WLAN_STA_CONF_FLAG_WPA3 advertises WPA3 support but negotiates down to WPA2-PSK,
 * which is what a WPA2/WPA3-mixed AP actually associates with.
 *
 * The station is disabled BEFORE it is reconfigured, matching every SDK path that
 * re-points a live station (at_demo join, sc_assistant_port.c). Without it, a
 * `wifi` switch while associated replaced the supplicant config under a running
 * connection, and wlan_sta_enable() on an already-enabled station is a no-op: the
 * unit never left the old AP and stopped checking in until a reboot (issue #44).
 * Disabling an idle station at boot is harmless (the SDK paths do it unconditionally).
 *
 * The IPv4 address is dropped first, as the SDK's net_switch_mode() does. On a
 * plain disconnect the SDK keeps a BOUND lease (roaming), so on reconnect it
 * logs "netif is already up", never restarts DHCP and never sends NETWORK_UP:
 * a unit moved to another subnet would keep a stale address, and net_cb would
 * never kick the refresh thread. net_config(nif, 0) releases the DHCP lease; the
 * explicit clear also covers a static address (lwIP's release leaves those in
 * place). With no address, the reconnect runs DHCP (or net_cb's static set) and
 * the address change fires NETWORK_UP. Seen on hardware 2026-09-29 (1.2.14 test).
 */
static int hokku_wifi_connect(const uint8_t *ssid, uint8_t ssid_len, const uint8_t *psk)
{
    struct netif *nif = g_wlan_netif;

    if (nif != NULL && NET_IS_IP4_VALID(nif)) {
        net_config(nif, 0);                                /* release the lease */
        netifapi_netif_set_addr(nif, NULL, NULL, NULL);   /* and any static address */
    }
    wlan_sta_disable();
    if (wlan_sta_config((uint8_t *)ssid, ssid_len, (uint8_t *)psk,
                        WLAN_STA_CONF_FLAG_WPA3) != 0) {
        hlog("hokku: wlan_sta_config failed\n");
        wlan_sta_enable();   /* don't leave the radio off: retry whatever config remains */
        return -1;
    }
    return wlan_sta_enable();
}

#if !HOKKU_BIGME_F13
/* Persist creds to sysinfo and connect. `psk` must be NUL-terminated. */
int hokku_wifi_provision(const char *ssid, const char *psk)
{
    struct sysinfo *si = sysinfo_get();
    size_t slen = strlen(ssid);
    size_t plen = strlen(psk);

    if (si == NULL) {
        hlog("hokku: sysinfo unavailable — cannot persist WiFi\n");
        return -1;
    }
    if (slen == 0 || slen > SYSINFO_SSID_LEN_MAX || plen >= SYSINFO_PSK_LEN_MAX) {
        hlog("hokku: bad ssid (%u) / psk (%u) length\n",
               (unsigned)slen, (unsigned)plen);
        return -1;
    }

    memset(si->wlan_sta_param.ssid, 0, sizeof(si->wlan_sta_param.ssid));
    memcpy(si->wlan_sta_param.ssid, ssid, slen);
    si->wlan_sta_param.ssid_len = (uint8_t)slen;
    memset(si->wlan_sta_param.psk, 0, sizeof(si->wlan_sta_param.psk));
    memcpy(si->wlan_sta_param.psk, psk, plen);
    si->wlan_mode = WLAN_MODE_STA;

    if (sysinfo_save() != 0)
        hlog("hokku: WARNING sysinfo_save failed — creds NOT persisted\n");
    else
        hlog("hokku: WiFi creds saved to sysinfo\n");

    return hokku_wifi_connect(si->wlan_sta_param.ssid, si->wlan_sta_param.ssid_len,
                              si->wlan_sta_param.psk);
}

#endif

/* Connect using creds previously saved in sysinfo. No-op if none saved. */
static void hokku_wifi_connect_saved(void)
{
    const struct sysinfo *si = sysinfo_get();

    if (si == NULL || si->wlan_sta_param.ssid_len == 0) {
        hlog("hokku: no saved WiFi — provision once with: wifi <ssid> <password>\n");
        return;
    }
    hlog("hokku: auto-connecting to the saved network\n");
    hokku_wifi_connect(si->wlan_sta_param.ssid, si->wlan_sta_param.ssid_len,
                       si->wlan_sta_param.psk);
}

#if HOKKU_BIGME_F13
int hokku_console_ready(void) { return g_console_ready; }
void hokku_cfg_unlock(void) { OS_MutexUnlock(&g_ota_lock); }

/* Recheck on the command itself: a ready status does not reserve the UART
 * or selector between the host's status and upgrade/provision commands. */
AFTER_BOOT int hokku_cfg_lock(void)
{
    if (!g_console_ready || OS_MutexLock(&g_ota_lock, 0) != OS_OK)
        return 0;
    if (f13_selected(g_rollback_armed ? 1 - g_boot_seq : g_boot_seq))
        return 1;
    hokku_cfg_unlock();
    return 0;
}

/* Request a normal server poll, not an unconditional firmware download.
 * The refresh thread owns the HTTP transaction and any subsequent flash. */
AFTER_BOOT int hokku_poll_now(void)
{
    if (!hokku_cfg_lock())
        return 0;
    int ok = !g_ota_pending && !g_rollback_armed && led_usb_present() &&
             !hokku_interactive_engaged(1) && OS_SemaphoreIsValid(&g_refresh_kick) &&
             OS_SemaphoreRelease(&g_refresh_kick) == OS_OK;
    hokku_cfg_unlock();
    return ok;
}

AFTER_BOOT int hokku_provision(const char *url)
{
    if (!hokku_cfg_lock())
        return -1;
    int rc = f13_provision_receive(url);
    if (rc == 0) {
        g_net_up = 0;
        hokku_wifi_connect_saved();
    }
    hokku_cfg_unlock();
    return rc;
}
#endif

static int init_failed(void)
{
#if HOKKU_BIGME_F13
    f13_fail_boot();
#else
    return -1;
#endif
}

int main(void)
{
#if HOKKU_BIGME_F13
    /* Only status is admitted until the mutex and network tasks are ready. */
    platform_init();
#endif
    if (OS_MutexCreate(&g_ota_lock) != OS_OK ||
        OS_SemaphoreCreateBinary(&g_refresh_kick) != OS_OK)
        return init_failed();
#if !HOKKU_BIGME_F13
    platform_init();
#endif

    /* Board-specific: the F13 does not reclaim the flash HOLD/WP pair. */
    led_init();

    printf("\nhokku %s firmware\n", SCREEN_NAME);
    printf("hokku: image %s %s\n", hokku_target_marker, hokku_trial_marker);
#if HOKKU_RESCUE_HATCH
    printf("hokku: slot %d, fallback %s\n", (int)g_boot_seq, g_arm_result);
#endif

#if HOKKU_B0_WDGTEST
    hokku_b0_wdgtest();   /* hangs on cold boot (WDG fires); reports+returns on WDG boot */
    return 0;
#else
    observer_base *net_ob;

    /* Runtime state (schedule, drift calibration, boot count, OTA marker). */
    hokku_state_load();
    hokku_state_t *st = hokku_state_get();
    st->boot_count++;

    /* An outstanding peer on F13 remains quarantined until a checked repair. */
    if (st->ota_pending) {
        if (g_rollback_armed && st->ota_pending == (uint8_t)(g_boot_seq + 1))
            g_ota_pending = 1;
#if HOKKU_BIGME_F13
        else if (g_rollback_armed) /* peer trusted again (verified repair) */
            st->ota_pending = 0;
#else
        else
            st->ota_pending = 0;
#endif
    }
#if HOKKU_CONFIRM_BY_TAG
    /* Both the bounded pre-XIP read and SDK load must confirm this build.
     * If they disagree, never adopt a build with no fallback. */
    if (!g_boot_confirmed || !hokku_confirmed_here(st) ||
        st->ota_pending == (uint8_t)(g_boot_seq + 1)) {
        if (!g_rollback_armed)
            hokku_rescue_enter_brom();
        g_ota_pending = 1;
    }
#else
    hokku_rollback_boot_ok(g_ota_pending);
#endif

    /* Load persistent app config (server URL, screen name, static IP, ...) from
     * flash, or compile-time defaults on first boot. Must precede WiFi/refresh. */
#if HOKKU_BIGME_F13
    if (!f13_provision_ready()) {
        hlog("hokku: settings migration failed\n");
        return init_failed();
    }
#endif
    hokku_config_load();

    /* Capture why we booted (timer = returned from hibernation) for frame-state. */
    hokku_capture_wake();

    /* Hibernation stops the clock. After a timer wake, carry it on from the
     * armed sleep (corrected for the learned drift) until a reply sets it, as
     * the ESP32's RTC clock does through deep sleep. Any other boot is a power
     * cycle or a reset, which on the ESP32 boards clears the RTC state: start
     * the schedule and outage streak afresh the same way, keeping only the
     * calibration (which the ESP32 boards keep in NVS). */
    if (g_timer_wake) {
        int64_t est = hokku_sched_wake_estimate(&st->sched);
        if (est > 0)
            hokku_clock_set((uint32_t)(est + (int64_t)OS_GetTime()));
    } else {
        int32_t  ppm = st->sched.cal_ppm;
        uint16_t n   = st->sched.cal_samples;
        hokku_sched_init(&st->sched);
        st->sched.cal_ppm     = ppm;
        st->sched.cal_samples = n;
    }

#if HOKKU_BIGME_F13
    printf("WiFi: use tools/f13_join.py --provision-url; 'cfg' for settings\n");
#else
    printf("WiFi: 'wifi <ssid> <password>' to provision, 'cfg' to configure\n\n");
#endif

    net_ob = sys_callback_observer_create(CTRL_MSG_TYPE_NETWORK,
                                          NET_CTRL_MSG_ALL,
                                          net_cb,
                                          NULL);
    if (!net_ob || sys_ctrl_attach(net_ob) != 0)
        return init_failed();

    /* Auto-connect from saved creds. The observer is attached first so the
     * connect/network-up events reach net_cb (which sets the static IP and
     * marks the network up). */
    hokku_wifi_connect_saved();

    /* The refresh thread waits for the network itself, so an unreachable
     * network ends in the same outage handling as on every other screen. */
    if (OS_ThreadCreate(&g_refresh_thread, "hokku_refresh", refresh_thread_fn, NULL,
                        REFRESH_THREAD_PRIO, REFRESH_THREAD_STACK) != OS_OK)
        return init_failed();
#if HOKKU_BIGME_F13
    if (!f13_selected(g_rollback_armed ? 1 - g_boot_seq : g_boot_seq))
        hokku_rescue_enter_brom();
    if (g_degraded) {
        if (!hokku_rescue_brom_on_reset(false))
            hokku_rescue_enter_brom();
        HAL_WDG_Stop();
        hlog("hokku: no trusted peer; repair the inactive slot over USB\n");
    } else {
        hokku_rollback_boot_ok(g_ota_pending);
    }
    g_console_ready = 1;
#endif

    return 0;
#endif
}
#endif /* HOKKU_TRIAL */
