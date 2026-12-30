#include "sim.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/chip/hal_util.h"
#include "kernel/os/os.h"
#include "log.h"

sim_board sim;

static void free_txn(sim_txn *t)
{
    free(t->bytes);
    memset(t, 0, sizeof(*t));
}

void sim_clear_log(void)
{
    for (size_t i = 0; i < sim.nlog; ++i)
        free_txn(&sim.log[i]);
    sim.nlog = 0;
    sim.clk_high_at_cs_edge = 0;
    sim.stray_clocks = 0;
    sim.bits_while_busy = 0;
    sim.miso_contention = 0;
    sim.read_non_input = 0;
    sim.reset_pulses = 0;
    sim.power_ons = 0;
    sim.log_text_len = 0;
    sim.log_text[0] = '\0';
    for (int p = 0; p < GPIO_PORT_NUM; ++p)
        for (int n = 0; n < GPIO_PIN_NUM; ++n) {
            sim_pin *s = &sim.pins[p][n];
            s->inits = s->writes = s->reads = s->output_enables = 0;
        }
}

void sim_reset(void)
{
    sim_clear_log();
    free(sim.log);
    free_txn(&sim.cur);
    memset(&sim, 0, sizeof(sim));
    sim.present[SIM_LEFT] = sim.present[SIM_RIGHT] = 1;
    /* Replies captured on the supervised F13 portrait trial. */
    for (unsigned chip = SIM_LEFT; chip <= SIM_RIGHT; ++chip) {
        sim.status[chip][0] = 0x01;
        sim.status[chip][1] = sim.status[chip][2] = 0x05;
    }
    sim.tsc[0] = 0x1e;
    sim.tsc[1] = 0x80;
    sim.usb_release_us = SIM_FOREVER;
    sim.busy_reset_ms = 50;
    sim.busy_cmd_ms[0x04] = 150;    /* PON */
    sim.busy_cmd_ms[0x12] = 20000;  /* DRF: a Spectra 6 refresh takes many seconds */
    sim.busy_cmd_ms[0x02] = 100;    /* POF */
    sim.busy_cmd_ms[0x40] = 5;      /* TSC */
    memset(sim.cmd_len, 1, sizeof(sim.cmd_len));
    sim.cmd_len[0x12] = 2;          /* DRF and POF run once their parameter is in */
    sim.cmd_len[0x02] = 2;
    sim.reset_fell_us = SIM_FOREVER;
    sim.adc_channel = (ADC_Channel)-1;
}

/* ── panel model ─────────────────────────────────────────────────────── */

int sim_busy(void)
{
    return sim.powered && sim.now_us >= sim.busy_from_us && sim.now_us < sim.busy_until_us;
}

static void start_busy(uint64_t delay_ms, uint64_t ms)
{
    sim.busy_from_us = sim.now_us + delay_ms * 1000U;
    sim.busy_until_us = ms == SIM_FOREVER ? SIM_FOREVER : sim.busy_from_us + ms * 1000U;
}

/* Reply byte idx (0 = first after the command) of controller chip, or -1. */
static int reply(unsigned chip, uint8_t cmd, unsigned idx)
{
    if (!sim.present[chip])
        return -1;
    if (cmd == 0xf2 && idx < 3)
        return sim.status[chip][idx];
    if (cmd == 0x40 && idx < 2)
        return sim.tsc[idx];
    return -1;
}

static int driven_miso(int *level)
{
    if (!sim.powered || !sim.txn_open || sim.cur_bits < 9)
        return 0;
    if (sim.sel != SIM_LEFT && sim.sel != SIM_RIGHT)
        return 0;
    unsigned n = sim.cur_bits - 1;
    int byte = reply(sim.sel, sim.cur.bytes[0], n / 8 - 1);
    if (byte < 0)
        return 0;
    *level = (byte >> (7 - n % 8)) & 1;
    return 1;
}

int sim_level(GPIO_Port port, GPIO_Pin pin)
{
    const sim_pin *s = &sim.pins[port][pin];
    if (s->configured && s->cfg.mode == GPIOx_Pn_F1_OUTPUT)
        return s->latch;
    if (port == GPIO_PORT_A && pin == SIM_BUSY && sim.powered)
        return !sim_busy();
    int level;
    if (port == GPIO_PORT_A && pin == SIM_MISO && driven_miso(&level))
        return level;
    int vbus = port == GPIO_PORT_A && pin == GPIO_PIN_6;
    if (sim.ext_driven[port][pin] && (!vbus || sim.now_us < sim.usb_release_us))
        return sim.ext_level[port][pin];
    if (s->configured && s->cfg.pull == GPIO_PULL_UP)
        return 1;
    if (s->configured && s->cfg.pull == GPIO_PULL_DOWN)
        return 0;
    /* Model the adverse case: a completely floating PA6 reads high. */
    return (port == GPIO_PORT_A && pin == SIM_MISO) ? sim.miso_float : vbus;
}

static void push_log(sim_txn *t)
{
    if (sim.nlog == sim.logcap) {
        sim.logcap = sim.logcap ? sim.logcap * 2 : 64;
        sim.log = realloc(sim.log, sim.logcap * sizeof(*sim.log));
        if (!sim.log)
            abort();
    }
    sim.log[sim.nlog++] = *t;
    memset(t, 0, sizeof(*t));
}

static void close_txn(int cut)
{
    if (!sim.txn_open)
        return;
    sim.txn_open = 0;
    if (sim.cur_bits == 0) {
        free_txn(&sim.cur);
        return;
    }
    sim.cur.partial_bits = sim.cur_bits % 8;
    sim.cur.cut_by_power = cut;
    push_log(&sim.cur);
    sim.cur_bits = 0;
}

static void append_byte(uint8_t b)
{
    sim_txn *t = &sim.cur;
    if (t->len == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 16;
        t->bytes = realloc(t->bytes, t->cap);
        if (!t->bytes)
            abort();
    }
    t->bytes[t->len++] = b;
}

static void clock_bit(int mosi)
{
    if (!sim.sel) {
        ++sim.stray_clocks;
        return;
    }
    if (sim_busy())
        ++sim.bits_while_busy;
    if (sim.cur_bits == 0) {
        sim.cur.mask = sim.sel;
        sim.cur.start_us = sim.now_us;
    } else if (sim.sel != sim.cur.mask) {
        sim.cur.mixed_mask = 1;
    }
    sim.shift = (sim.shift << 1) | (unsigned)(mosi & 1);
    if (++sim.cur_bits % 8 == 0) {
        append_byte((uint8_t)sim.shift);
        uint8_t cmd = sim.cur.bytes[0];
        /* A best-effort POF on a wedged controller can be ignored. Don't
         * make BUSY magically clear just because we saw it on the wire. */
        if (sim.cur.len == sim.cmd_len[cmd] && sim.busy_cmd_ms[cmd] && !sim_busy())
            start_busy(sim.busy_delay_ms[cmd], sim.busy_cmd_ms[cmd]);
    }
}

/* Each HAL call changes only one pin. Sample MOSI at the rising edge,
 * rather than rescanning the entire port on every bit of a 960 kB frame. */
static void after_change(GPIO_Port port, GPIO_Pin pin)
{
    if (port != GPIO_PORT_A)
        return;
    if (pin == SIM_CLK) {
        int clk = sim_level(port, pin);
        if (sim.powered && clk && !sim.last_clk)
            clock_bit(sim_level(port, SIM_MOSI));
        sim.last_clk = clk;
        return;
    }
    if (pin == SIM_RESET) {
        int reset = sim_level(port, pin);
        if (sim.powered && reset != sim.last_reset) {
            if (!reset) {
                sim.reset_fell_us = sim.now_us;
            } else if (sim.reset_fell_us != SIM_FOREVER) {
                ++sim.reset_pulses;
                sim.last_reset_low_us = sim.now_us - sim.reset_fell_us;
                sim.last_reset_rise_us = sim.now_us;
                sim.reset_fell_us = SIM_FOREVER;
                start_busy(0, sim.busy_reset_ms);
            }
        }
        sim.last_reset = reset;
        return;
    }
    if (pin == SIM_ENABLE) {
        int enabled = sim_level(port, pin);
        if (enabled == sim.powered)
            return;
        sim.powered = enabled;
        sim.busy_until_us = 0;
        if (!enabled) {
            close_txn(1);
            sim.sel = 0;
            sim.reset_fell_us = SIM_FOREVER;
            return;
        }
        ++sim.power_ons;
        sim.reset_fell_us = sim.last_reset ? SIM_FOREVER : sim.now_us;
    } else if (!sim.powered || (pin != SIM_CS0 && pin != SIM_CS1)) {
        return;
    }

    unsigned sel = (sim_level(port, SIM_CS0) ? 0U : SIM_LEFT) |
                   (sim_level(port, SIM_CS1) ? 0U : SIM_RIGHT);
    if (sel != sim.sel) {
        if (sim.last_clk)
            ++sim.clk_high_at_cs_edge;
        if (!sel) {
            close_txn(0);
        } else if (!sim.txn_open) {
            sim.txn_open = 1;
            sim.cur_bits = 0;
            sim.shift = 0;
        }
        sim.sel = sel;
    }
}

/* ── HAL ─────────────────────────────────────────────────────────────── */

void HAL_GPIO_Init(GPIO_Port port, GPIO_Pin pin, const GPIO_InitParam *param)
{
    sim_pin *s = &sim.pins[port][pin];
    s->configured = 1;
    s->cfg = *param;
    ++s->inits;
    if (param->mode == GPIOx_Pn_F1_OUTPUT)
        ++s->output_enables;
    after_change(port, pin);
}

void HAL_GPIO_WritePin(GPIO_Port port, GPIO_Pin pin, GPIO_PinState state)
{
    sim_pin *s = &sim.pins[port][pin];
    s->latch = state == GPIO_PIN_HIGH;
    ++s->writes;
    after_change(port, pin);
}

GPIO_PinState HAL_GPIO_ReadPin(GPIO_Port port, GPIO_Pin pin)
{
    sim_pin *s = &sim.pins[port][pin];
    ++s->reads;
    if (port == GPIO_PORT_A && (pin == SIM_BUSY || pin == SIM_MISO) &&
        (!s->configured || s->cfg.mode != GPIOx_Pn_F0_INPUT))
        ++sim.read_non_input;
    if (port == GPIO_PORT_A && pin == SIM_MISO && sim.txn_open && sim.cur_bits) {
        unsigned n = (sim.cur_bits - 1) / 8;
        if (n < SIM_READ_TRACK)
            ++sim.cur.reads[n];
        if (sim.sel == SIM_BOTH)
            ++sim.miso_contention;
    }
    return sim_level(port, pin) ? GPIO_PIN_HIGH : GPIO_PIN_LOW;
}

void HAL_UDelay(uint32_t us)
{
    sim.now_us += us;
}

void OS_MSleep(OS_Time_t msec)
{
    sim.now_us += (uint64_t)msec * 1000U;
}

HAL_Status HAL_ADC_Init(ADC_InitParam *param)
{
    ++sim.adc_inits;
    sim.adc_param = *param;
    sim.adc_index = 0;
    sim.adc_timeout_ms = 0;
    if (sim.adc_init_result == HAL_OK)
        sim.adc_open = 1;
    return sim.adc_init_result;
}

HAL_Status HAL_ADC_DeInit(void)
{
    ++sim.adc_deinits;
    sim.adc_open = 0;
    return sim.adc_deinit_result;
}

HAL_Status HAL_ADC_Conv_Polling(ADC_Channel chan, uint32_t *data, uint32_t msec)
{
    ++sim.adc_convs;
    sim.adc_channel = chan;
    sim.adc_timeout_ms += msec;
    if (!sim.adc_open || sim.adc_index >= sizeof(sim.adc_raw) / sizeof(sim.adc_raw[0]))
        return HAL_ERROR;
    unsigned i = sim.adc_index++;
    if (i == sim.adc_fail_index && sim.adc_conv_result != HAL_OK)
        return sim.adc_conv_result;
    *data = sim.adc_raw[i];
    return HAL_OK;
}

void hlog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t room = sizeof(sim.log_text) - sim.log_text_len;
    int n = vsnprintf(sim.log_text + sim.log_text_len, room, fmt, ap);
    va_end(ap);
    if (n > 0)
        sim.log_text_len += (size_t)n < room ? (size_t)n : room - 1;
}

/* ── queries ─────────────────────────────────────────────────────────── */

size_t sim_count_cmd(uint8_t cmd)
{
    size_t count = 0;
    for (size_t i = 0; i < sim.nlog; ++i)
        if (sim.log[i].len && sim.log[i].bytes[0] == cmd)
            ++count;
    return count;
}

const sim_txn *sim_find_cmd(uint8_t cmd, unsigned mask, size_t from, size_t *index)
{
    for (size_t i = from; i < sim.nlog; ++i) {
        const sim_txn *t = &sim.log[i];
        if (t->len && t->bytes[0] == cmd && (!mask || t->mask == mask)) {
            if (index)
                *index = i;
            return t;
        }
    }
    return NULL;
}
