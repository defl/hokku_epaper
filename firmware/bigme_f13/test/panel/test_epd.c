/*
 * test_epd.c — epd.c against the simulated F13 board (sim.c).
 *
 * Every assertion is about what the glass would see on the wire: which
 * controller was selected for each byte, whether a refresh command reached
 * it, and whether the rail and signal lines were parked afterwards.
 */
#include <stdint.h>
#include <string.h>

#include "check.h"
#include "epd.h"
#include "messages.h"
#include "sim.h"
#include "text_render.h"

#define HALF (EPD_IMAGE_BYTES / 2U)
#define CMD_DTM 0x10
#define CMD_PON 0x04
#define CMD_DRF 0x12
#define CMD_POF 0x02
#define CMD_STATUS 0xf2
#define CMD_TSC 0x40

static const GPIO_Pin panel_pins[] = {SIM_ENABLE, SIM_RESET, SIM_BUSY, SIM_CS0,
                                      SIM_CS1, SIM_CLK, SIM_MOSI, SIM_MISO};

static uint8_t pattern(uint32_t i)
{
    uint32_t h = i * 2654435761U;
    return (uint8_t)(h >> 24);
}

static void start(void)
{
    sim_reset();
    epd_init();
    sim_clear_log();
}

static void send_frame(uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        epd_send_data(pattern(i));
}

static int is_panel_pin(GPIO_Port port, int pin)
{
    if (port != GPIO_PORT_A)
        return 0;
    for (unsigned i = 0; i < sizeof(panel_pins) / sizeof(panel_pins[0]); ++i)
        if ((int)panel_pins[i] == pin)
            return 1;
    return 0;
}

/* Rail off and every panel line an input pulled low: nothing back-powers the
 * controllers and nothing floats into the glass while the SoC sleeps. */
static int parked(void)
{
    if (sim.powered || sim_level(GPIO_PORT_A, SIM_ENABLE))
        return 0;
    for (unsigned i = 0; i < sizeof(panel_pins) / sizeof(panel_pins[0]); ++i) {
        const sim_pin *p = &sim.pins[GPIO_PORT_A][panel_pins[i]];
        if (!p->configured || p->cfg.mode != GPIOx_Pn_F0_INPUT || p->cfg.pull != GPIO_PULL_DOWN)
            return 0;
    }
    return 1;
}

/* Whole bytes, one selection per transaction, mode-0 framing, no bus fights. */
static int wire_clean(void)
{
    for (size_t i = 0; i < sim.nlog; ++i) {
        const sim_txn *t = &sim.log[i];
        if (t->partial_bits || t->mixed_mask || t->cut_by_power)
            return 0;
    }
    return !sim.clk_high_at_cs_edge && !sim.stray_clocks && !sim.miso_contention &&
           !sim.read_non_input;
}

static int bytes_are(const sim_txn *t, const uint8_t *want, size_t n)
{
    return t && t->len == n && memcmp(t->bytes, want, n) == 0;
}

static int frame_matches(const sim_txn *t, uint32_t first)
{
    if (!t || t->len != HALF + 1 || t->bytes[0] != CMD_DTM)
        return 0;
    for (uint32_t i = 0; i < HALF; ++i)
        if (t->bytes[1 + i] != pattern(first + i))
            return 0;
    return 1;
}

static unsigned total_writes(void)
{
    unsigned n = 0;
    for (int p = 0; p < GPIO_PORT_NUM; ++p)
        for (int i = 0; i < GPIO_PIN_NUM; ++i)
            n += sim.pins[p][i].writes + sim.pins[p][i].inits;
    return n;
}

/* ── tests ───────────────────────────────────────────────────────────── */

static void test_init_keeps_rail_off(void)
{
    sim_reset();
    epd_init();
    CHECK(sim.power_ons == 0, "init: panel rail never switched on");
    CHECK(sim.nlog == 0, "init: nothing clocked to the controllers");
    CHECK(parked(), "init: rail and panel lines parked");
}

static void test_full_frame(void)
{
    start();
    CHECK(epd_begin_frame() == 1, "frame: begin succeeds");
    CHECK(sim.power_ons == 1, "frame: rail switched on once");
    CHECK(sim.reset_pulses >= 1 && sim.last_reset_low_us >= 1000,
          "frame: controllers reset (>= 1 ms low) before setup");
    CHECK(sim.nlog > 0 && sim.log[0].start_us > sim.last_reset_rise_us,
          "frame: first command follows the last reset release");

    /* Controller-specific setup. */
    static const uint8_t vcom_l[] = {0x03, 0, 0xc0, 3, 0xa8};
    static const uint8_t vcom_r[] = {0x03, 0, 0xc0, 3, 0x9a};
    CHECK(bytes_are(sim_find_cmd(0x03, SIM_LEFT, 0, NULL), vcom_l, sizeof(vcom_l)),
          "setup: register 03 to the left controller alone, 0xa8");
    CHECK(bytes_are(sim_find_cmd(0x03, SIM_RIGHT, 0, NULL), vcom_r, sizeof(vcom_r)),
          "setup: register 03 to the right controller alone, 0x9a");
    CHECK(!sim_find_cmd(0x03, SIM_BOTH, 0, NULL), "setup: register 03 never broadcast");

    static const uint8_t tres[] = {0x61, 0x04, 0xb0, 0x03, 0x20};
    const sim_txn *t61 = sim_find_cmd(0x61, 0, 0, NULL);
    CHECK(sim_count_cmd(0x61) == 1 && t61 && t61->mask == SIM_BOTH &&
          bytes_are(t61, tres, sizeof(tres)),
          "setup: TRES 1200x800 per controller (no F7 800x480)");
    CHECK(HALF == 1200U * 800U / 2U, "setup: TRES matches one half of the frame");

    /* Status read on PA20, each controller on its own, then the TSC. */
    size_t il = 0, ir = 0, it = 0;
    const sim_txn *sl = sim_find_cmd(CMD_STATUS, SIM_LEFT, 0, &il);
    const sim_txn *sr = sim_find_cmd(CMD_STATUS, SIM_RIGHT, 0, &ir);
    const sim_txn *ts = sim_find_cmd(CMD_TSC, 0, 0, &it);
    CHECK(sl && sr && il < ir, "status: left then right, each selected alone");
    CHECK(!sim_find_cmd(CMD_STATUS, SIM_BOTH, 0, NULL), "status: never read under a broadcast");
    CHECK(sl && sl->len == 4 && sl->reads[0] == 0 && sl->reads[1] == 8 &&
          sl->reads[2] == 8 && sl->reads[3] == 8,
          "status: three reply bytes sampled bit by bit on PA20");
    CHECK(ts && ts->mask == SIM_LEFT && it > ir && ts->len == 3 && ts->reads[1] == 8 &&
          ts->reads[2] == 8, "tsc: left controller sampled after both status checks");
    CHECK(sim.pins[GPIO_PORT_A][SIM_MISO].reads == 8 * 8, "status: PA20 read only for the 8 reply bytes");
    CHECK(sim_count_cmd(CMD_PON) == 0 && sim_count_cmd(CMD_DRF) == 0,
          "begin: nothing powers or refreshes the glass yet");

    /* Data: left half under PA22, then right half under PA7. */
    send_frame(HALF);
    CHECK(sim.sel == SIM_LEFT && !sim_level(GPIO_PORT_A, SIM_CS0) &&
          sim_level(GPIO_PORT_A, SIM_CS1),
          "data: first 480000 bytes with only PA22 low");
    epd_send_data(pattern(HALF));
    CHECK(sim.sel == SIM_RIGHT && sim_level(GPIO_PORT_A, SIM_CS0) &&
          !sim_level(GPIO_PORT_A, SIM_CS1),
          "data: byte 480000 moves the select to PA7 alone");
    for (uint32_t i = HALF + 1; i < EPD_IMAGE_BYTES; ++i)
        epd_send_data(pattern(i));
    CHECK(sim_count_cmd(CMD_PON) == 0 && sim_count_cmd(CMD_DRF) == 0 && sim.sel == SIM_RIGHT,
          "data: 960000 bytes alone neither power nor refresh the glass");

    CHECK(epd_refresh() == 1, "refresh: succeeds");
    /* The right transfer stays selected until refresh deselects it. */
    size_t idl = 0, idr = 0;
    const sim_txn *dl = sim_find_cmd(CMD_DTM, 0, 0, &idl);
    const sim_txn *dr = dl ? sim_find_cmd(CMD_DTM, 0, idl + 1, &idr) : NULL;
    CHECK(dl && dl->mask == SIM_LEFT && frame_matches(dl, 0),
          "data: left controller got DTM + bytes 0..479999 intact");
    CHECK(dr && dr->mask == SIM_RIGHT && idr == idl + 1 && frame_matches(dr, HALF),
          "data: right controller got DTM + bytes 480000..959999 intact");
    CHECK(sim_count_cmd(CMD_DTM) == 2, "data: exactly two DTM transactions");

    size_t ip = 0, id = 0, io = 0;
    const sim_txn *pon = sim_find_cmd(CMD_PON, SIM_BOTH, 0, &ip);
    const sim_txn *drf = sim_find_cmd(CMD_DRF, SIM_BOTH, 0, &id);
    const sim_txn *pof = sim_find_cmd(CMD_POF, SIM_BOTH, 0, &io);
    CHECK(pon && drf && pof && idr < ip && ip < id && id < io,
          "refresh: PON, DRF, POF to both controllers after the data");
    CHECK(pon && pon->len == 1, "refresh: PON carries no data");
    CHECK(drf && drf->len == 2 && drf->bytes[1] == 1 &&
          pof && pof->len == 2 && pof->bytes[1] == 1,
          "refresh: DRF and POF each carry the required 01 parameter");
    CHECK(pon && drf && pof && drf->start_us >= pon->start_us + 180000 &&
          pof->start_us >= drf->start_us + 20000000 && sim.now_us >= pof->start_us + 100000,
          "refresh: allow PON and 30 ms setup, then wait out DRF and shutdown");
    CHECK(sim_count_cmd(CMD_DRF) == 1, "refresh: exactly one visible refresh");
    CHECK(sim.bits_while_busy == 0, "frame: nothing clocked while BUSY was low");
    CHECK(wire_clean(), "frame: wire framing clean");
    CHECK(parked(), "refresh: rail off and lines parked afterwards");
    CHECK(sim.power_ons == 1, "refresh: no second power-up");

    CHECK(epd_refresh() == 0 && sim_count_cmd(CMD_DRF) == 1,
          "refresh: a second refresh of the same frame is refused");
}

static void test_abort_mid_frame(void)
{
    start();
    epd_begin_frame();
    send_frame(1000);
    epd_abort_frame();
    const sim_txn *dl = sim_find_cmd(CMD_DTM, SIM_LEFT, 0, NULL);
    CHECK(dl && dl->len == 1001 && !dl->cut_by_power,
          "abort: open transfer deselected before the rail drops");
    CHECK(sim_count_cmd(CMD_PON) == 0 && sim_count_cmd(CMD_DRF) == 0,
          "abort: no visible refresh");
    CHECK(parked(), "abort: rail off and lines parked");
    CHECK(wire_clean(), "abort: wire framing clean");

    size_t nlog = sim.nlog;
    unsigned writes = total_writes();
    send_frame(10);
    CHECK(sim.nlog == nlog && total_writes() == writes, "abort: later data touches no pin");
    CHECK(epd_refresh() == 0, "abort: refresh afterwards fails");
    CHECK(sim_count_cmd(CMD_DRF) == 0 && sim.power_ons == 1,
          "abort: refresh afterwards neither powers nor refreshes");
    CHECK(parked(), "abort: still parked after the refused refresh");
}

static void test_sleep_mid_frame(void)
{
    start();
    CHECK(epd_begin_frame(), "sleep: transfer started");
    send_frame(HALF + 1);
    epd_sleep();
    const sim_txn *right = sim_find_cmd(CMD_DTM, SIM_RIGHT, 0, NULL);
    CHECK(right && right->len == 2 && !right->cut_by_power && wire_clean(),
          "sleep: deselect an interrupted second half before dropping the rail");
    CHECK(parked() && !epd_refresh() && !sim_count_cmd(CMD_DRF),
          "sleep: partial frame cannot refresh after parking");
}

static void test_abort_idle(void)
{
    start();
    epd_abort_frame();
    CHECK(sim.power_ons == 0 && sim.nlog == 0, "abort idle: rail untouched, nothing clocked");
    CHECK(parked(), "abort idle: parked");
}

static void test_refresh_without_begin(void)
{
    start();
    CHECK(epd_refresh() == 0, "refresh idle: fails");
    CHECK(sim.power_ons == 0 && sim.nlog == 0, "refresh idle: rail untouched, nothing clocked");
    CHECK(parked(), "refresh idle: parked");
}

static void test_short_frame(void)
{
    start();
    epd_begin_frame();
    send_frame(EPD_IMAGE_BYTES - 1);
    CHECK(epd_refresh() == 0, "short: refresh of 959999 bytes fails");
    CHECK(sim_count_cmd(CMD_PON) == 0 && sim_count_cmd(CMD_DRF) == 0 &&
          sim_count_cmd(CMD_POF) == 0, "short: glass never powered or refreshed");
    CHECK(parked(), "short: parked");
    CHECK(wire_clean(), "short: wire framing clean");

    start();
    epd_begin_frame();
    send_frame(HALF);
    CHECK(epd_refresh() == 0, "short: refresh of the left half alone fails");
    CHECK(!sim_find_cmd(CMD_DTM, SIM_RIGHT, 0, NULL), "short: right controller never got DTM");
    CHECK(sim_count_cmd(CMD_DRF) == 0, "short: no visible refresh");
    CHECK(parked(), "short: parked after a half frame");
}

static void test_long_frame(void)
{
    start();
    epd_begin_frame();
    send_frame(EPD_IMAGE_BYTES);
    CHECK(sim.powered, "long: still streaming after exactly 960000 bytes");
    epd_send_data(0xaa);
    CHECK(parked(), "long: byte 960001 aborts and parks");
    const sim_txn *dr = sim_find_cmd(CMD_DTM, SIM_RIGHT, 0, NULL);
    CHECK(frame_matches(dr, HALF), "long: the extra byte never reached the controller");
    size_t nlog = sim.nlog;
    unsigned writes = total_writes();
    send_frame(100);
    CHECK(sim.nlog == nlog && total_writes() == writes, "long: further data touches no pin");
    CHECK(epd_refresh() == 0, "long: refresh after an overrun fails");
    CHECK(sim_count_cmd(CMD_PON) == 0 && sim_count_cmd(CMD_DRF) == 0,
          "long: no visible refresh");
    CHECK(wire_clean(), "long: wire framing clean");
}

static void test_begin_while_streaming(void)
{
    start();
    epd_begin_frame();
    send_frame(5000);
    CHECK(epd_begin_frame() == 1, "restart: begin during a transfer succeeds");
    CHECK(sim.power_ons == 2, "restart: rail cycled for the new frame");
    send_frame(EPD_IMAGE_BYTES);
    CHECK(epd_refresh() == 1, "restart: new frame refreshes");
    size_t i0 = 0, i1 = 0, i2 = 0;
    const sim_txn *old = sim_find_cmd(CMD_DTM, SIM_LEFT, 0, &i0);
    const sim_txn *l = sim_find_cmd(CMD_DTM, SIM_LEFT, i0 + 1, &i1);
    const sim_txn *r = sim_find_cmd(CMD_DTM, SIM_RIGHT, i1 + 1, &i2);
    CHECK(old && old->len == 5001 && !old->cut_by_power,
          "restart: abandoned transfer deselected before power-down");
    CHECK(frame_matches(l, 0) && frame_matches(r, HALF), "restart: new frame intact");
    CHECK(sim_count_cmd(CMD_DRF) == 1, "restart: one refresh only");
    CHECK(wire_clean() && parked(), "restart: clean and parked");
}

static void test_startup_busy_timeout(void)
{
    start();
    sim.busy_reset_ms = SIM_FOREVER;
    uint64_t t0 = sim.now_us;
    CHECK(epd_begin_frame() == 0, "busy timeout: begin fails");
    uint64_t waited = sim.now_us - t0;
    CHECK(waited >= 30000000U && waited <= 61000000U,
          "busy timeout: gives up within a minute plus reset");
    CHECK(sim.nlog == 0, "busy timeout: no command clocked to a busy controller");
    CHECK(parked(), "busy timeout: parked");
    CHECK(strstr(sim.log_text, "BUSY") != NULL, "busy timeout: logged");
}

static void test_status_not_ready(void)
{
    start();
    sim.status[SIM_LEFT][0] = 0x00;
    sim.status[SIM_LEFT][1] = 0x01;
    CHECK(epd_begin_frame() == 0, "status: left not ready fails begin");
    CHECK(!sim_find_cmd(CMD_TSC, 0, 0, NULL) && !sim_find_cmd(CMD_DTM, 0, 0, NULL),
          "status: left not ready stops before TSC and data");
    CHECK(strstr(sim.log_text, "controller 1") != NULL, "status: left failure names controller 1");
    CHECK(parked() && wire_clean(), "status: left failure parks cleanly");

    start();
    sim.status[SIM_RIGHT][0] = 0xfe;
    CHECK(epd_begin_frame() == 0, "status: right with bit 0 clear fails begin");
    CHECK(sim_find_cmd(CMD_STATUS, SIM_RIGHT, 0, NULL) && !sim_find_cmd(CMD_DTM, 0, 0, NULL),
          "status: right checked, no data started");
    CHECK(strstr(sim.log_text, "controller 2") != NULL, "status: right failure names controller 2");
    CHECK(parked(), "status: right failure parked");
}

static void test_silent_controller(void)
{
    for (unsigned chip = SIM_LEFT; chip <= SIM_RIGHT; ++chip) {
        for (int level = 0; level <= 1; ++level) {
            start();
            sim.present[chip] = 0;
            sim.miso_float = level;
            CHECK(epd_begin_frame() == 0, "silent: floating high or low fails begin");
            const sim_txn *t = sim_find_cmd(CMD_STATUS, chip, 0, NULL);
            CHECK(t && t == &sim.log[sim.nlog - 1] && t->reads[1] == 8 &&
                  t->reads[2] == 8 && t->reads[3] == 8,
                  "silent: stop at the silent IC after sampling its complete reply");
            CHECK(strstr(sim.log_text, chip == SIM_LEFT ? "controller 1 constant MISO" :
                                                        "controller 2 constant MISO") != NULL,
                  "silent: identifies the unresponsive controller");
            CHECK(parked() && wire_clean(), "silent: deselected and parked on failure");
            epd_send_data(0xaa);
            CHECK(epd_refresh() == 0, "silent: subsequent refresh refused");
            CHECK(!sim_count_cmd(CMD_TSC) && !sim_count_cmd(CMD_DTM) &&
                  !sim_count_cmd(CMD_PON) && !sim_count_cmd(CMD_DRF) && !sim_count_cmd(CMD_POF),
                  "silent: no temperature, data, power or refresh commands");
            CHECK(sim.power_ons == 1 && parked() && wire_clean(),
                  "silent: no restart or stray clocks after failure");
        }
    }
}

static void test_mixed_status(void)
{
    start();
    /* A single low bit in either trailing byte rules out a stuck-high line. */
    static const uint8_t left[] = {0xff, 0xfe, 0xff};
    static const uint8_t right[] = {0xff, 0xff, 0x7f};
    memcpy(sim.status[SIM_LEFT], left, sizeof(left));
    memcpy(sim.status[SIM_RIGHT], right, sizeof(right));
    sim.tsc[0] = 0x1a;
    sim.tsc[1] = 0x80;
    CHECK(epd_begin_frame() == 1, "status: mixed replies with ff first byte are accepted");
#if defined(HOKKU_TRIAL_PANEL) && HOKKU_TRIAL_PANEL
    CHECK(strstr(sim.log_text, "controller 1 status (f2): ff fe ff") &&
          strstr(sim.log_text, "controller 2 status (f2): ff ff 7f") &&
          strstr(sim.log_text, "controller 1 temperature (40): 1a 80"),
          "panel trial: raw status and temperature available before begin returns");
#else
    CHECK(sim.log_text_len == 0, "status: no successful probe diagnostics outside panel trial");
#endif
    epd_abort_frame();
    CHECK(parked() && wire_clean(), "status: mixed reply frame aborts cleanly");
}

static void test_tsc_busy_timeout(void)
{
    start();
    sim.busy_cmd_ms[CMD_TSC] = SIM_FOREVER;
    CHECK(epd_begin_frame() == 0, "tsc: BUSY stuck after 0x40 fails begin");
    CHECK(!sim_find_cmd(CMD_DTM, 0, 0, NULL), "tsc: no data started");
    CHECK(sim.now_us <= 61000000U && sim.bits_while_busy == 0,
          "tsc: no read clocks while busy and no repeated timeout");
    CHECK(parked() && wire_clean(), "tsc: parked cleanly");
}

static void refresh_with_busy(uint8_t cmd, uint64_t ms)
{
    start();
    sim.busy_cmd_ms[cmd] = ms;
    epd_begin_frame();
    send_frame(EPD_IMAGE_BYTES);
}

static void test_refresh_timeouts(void)
{
    size_t i = 0;

    refresh_with_busy(CMD_DRF, 0);
    sim.busy_until_us = SIM_FOREVER;
    uint64_t start_us = sim.now_us;
    CHECK(!epd_refresh() && !sim_count_cmd(CMD_PON) && !sim_count_cmd(CMD_DRF),
          "pre-PON: stuck BUSY after data cannot start the high-voltage sequence");
    CHECK(sim.now_us - start_us <= 61000000U && !sim.bits_while_busy && parked() && wire_clean(),
          "pre-PON: bounded wait, no commands clocked while busy, then park");

    refresh_with_busy(CMD_DRF, 0);
    start_us = sim.now_us;
    CHECK(!epd_refresh(), "DRF: no BUSY pulse cannot count as a successful refresh");
    CHECK(sim.now_us - start_us >= 30000000U && sim.now_us - start_us <= 61000000U &&
          sim_count_cmd(CMD_POF) == 1 && parked() && wire_clean(),
          "DRF: stuck-high line neither cuts power immediately nor leaves the rail on");

    refresh_with_busy(CMD_PON, SIM_FOREVER);
    CHECK(epd_refresh() == 0, "PON timeout: refresh fails");
    CHECK(sim_count_cmd(CMD_DRF) == 0, "PON timeout: no visible refresh");
    CHECK(sim_find_cmd(CMD_PON, SIM_BOTH, 0, &i) && sim_find_cmd(CMD_POF, SIM_BOTH, i + 1, NULL),
          "PON timeout: power-off still sent");
    CHECK(parked() && wire_clean(), "PON timeout: parked cleanly");

    refresh_with_busy(CMD_DRF, SIM_FOREVER);
    start_us = sim.now_us;
    CHECK(epd_refresh() == 0, "DRF timeout: refresh fails");
    CHECK(sim_find_cmd(CMD_DRF, SIM_BOTH, 0, &i) && sim_find_cmd(CMD_POF, SIM_BOTH, i + 1, NULL),
          "DRF timeout: power-off still sent");
    CHECK(parked() && wire_clean(), "DRF timeout: parked cleanly");
    CHECK(sim.now_us - start_us <= 121000000U && sim_count_cmd(CMD_POF) == 1,
          "DRF timeout: even an ignored power-off cannot hold the rail indefinitely");

    refresh_with_busy(CMD_POF, SIM_FOREVER);
    CHECK(epd_refresh() == 0, "POF timeout: refresh reports failure");
    CHECK(parked(), "POF timeout: rail dropped and lines parked anyway");

    refresh_with_busy(CMD_DRF, 35000);
    sim.busy_delay_ms[CMD_DRF] = 80;
    CHECK(epd_refresh() == 1, "slow DRF: a 35 s refresh with late BUSY is waited out");
    const sim_txn *drf = sim_find_cmd(CMD_DRF, SIM_BOTH, 0, NULL);
    const sim_txn *pof = sim_find_cmd(CMD_POF, SIM_BOTH, 0, NULL);
    CHECK(drf && pof && pof->start_us >= drf->start_us + 35080000 &&
          sim.bits_while_busy == 0 && parked(), "slow DRF: power-off after BUSY, then parked");
}

static void test_pins_isolated(void)
{
    start();
    epd_begin_frame();
    send_frame(EPD_IMAGE_BYTES);
    epd_refresh();
    epd_begin_frame();
    epd_abort_frame();
    int stray = 0;
    for (int p = 0; p < GPIO_PORT_NUM; ++p)
        for (int n = 0; n < GPIO_PIN_NUM; ++n) {
            const sim_pin *s = &sim.pins[p][n];
            if (!is_panel_pin((GPIO_Port)p, n) && (s->inits || s->writes || s->reads))
                stray = 1;
        }
    CHECK(!stray, "pins: panel driver touches only its eight port A lines");
    CHECK(!sim.pins[GPIO_PORT_A][SIM_MISO].output_enables &&
          !sim.pins[GPIO_PORT_A][SIM_BUSY].output_enables,
          "pins: MISO and BUSY never driven even transiently");
    CHECK(!sim.pins[GPIO_PORT_A][GPIO_PIN_6].inits && !sim.pins[GPIO_PORT_A][GPIO_PIN_14].inits &&
          !sim.pins[GPIO_PORT_B][GPIO_PIN_2].inits,
          "pins: VBUS sense, ADC PA14 and charge status left alone");
}

/* Reassemble the 1200x1600 picture from the two controllers' streams: each
 * 600-byte memory row is 300 bytes to the left controller, then 300 right. */
static uint8_t wire_image[EPD_IMAGE_BYTES];
static uint8_t ref_image[EPD_IMAGE_BYTES];

static int show_text_matches(const char *msg, int *right_has_ink)
{
    start();
    epd_show_text(msg);
    size_t il;
    const sim_txn *l = sim_find_cmd(CMD_DTM, SIM_LEFT, 0, &il);
    const sim_txn *r = sim_find_cmd(CMD_DTM, SIM_RIGHT, il + 1, NULL);
    if (!l || !r || l->len != HALF + 1 || r->len != HALF + 1)
        return 0;
    const unsigned row = EPD_WIDTH / 2U, half_row = row / 2U;
    for (unsigned y = 0; y < EPD_HEIGHT; ++y) {
        memcpy(&wire_image[y * row], &l->bytes[1 + y * half_row], half_row);
        memcpy(&wire_image[y * row + half_row], &r->bytes[1 + y * half_row], half_row);
    }
    uint8_t bg = (uint8_t)(HOKKU_MSG_BG << 4 | HOKKU_MSG_BG);
    memset(ref_image, bg, sizeof(ref_image));
    draw_string(ref_image, EPD_WIDTH, EPD_HEIGHT, HOKKU_MSG_X, HOKKU_MSG_Y, msg,
                HOKKU_MSG_COLOR, HOKKU_MSG_SCALE);
    *right_has_ink = 0;
    for (uint32_t i = 1; i <= HALF; ++i)
        if (r->bytes[i] != bg)
            *right_has_ink = 1;
    return memcmp(wire_image, ref_image, sizeof(ref_image)) == 0;
}

static void test_show_text(void)
{
    int right_ink = 0;
    CHECK(show_text_matches("Cannot reach the Hokku server at 192.168.1.10\nRetrying in 15 min",
                            &right_ink),
          "text: glass memory equals draw_string across the seam");
    CHECK(right_ink, "text: message actually crosses into the right controller");
    CHECK(sim_count_cmd(CMD_DRF) == 1 && parked() && wire_clean(),
          "text: one refresh, then parked");

    start();
    sim.busy_reset_ms = SIM_FOREVER;
    epd_show_text("unreachable");
    CHECK(!sim_find_cmd(CMD_DTM, 0, 0, NULL) && sim_count_cmd(CMD_DRF) == 0,
          "text: dead panel gets no data and no refresh");
    CHECK(parked(), "text: dead panel parked");
}

int main(void)
{
    test_init_keeps_rail_off();
    test_full_frame();
    test_abort_mid_frame();
    test_sleep_mid_frame();
    test_abort_idle();
    test_refresh_without_begin();
    test_short_frame();
    test_long_frame();
    test_begin_while_streaming();
    test_startup_busy_timeout();
    test_status_not_ready();
    test_silent_controller();
    test_mixed_status();
    test_tsc_busy_timeout();
    test_refresh_timeouts();
    test_pins_isolated();
    test_show_text();
    sim_reset();
    return CHECK_DONE();
}
