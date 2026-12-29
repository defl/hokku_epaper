/* Simulated Bigme F13 board for host tests of epd.c, led.c and board.c.
 *
 * The GPIO HAL (mocks/driver/chip/hal_gpio.h) lands here. Each pin has a mode,
 * pull and output latch; the level the board sees is the latch for an output,
 * otherwise the pull or what the panel drives. A model of the panel watches
 * those levels the way the glass would:
 *
 *   PA8  ENABLE  panel rail; nothing below happens while it is low
 *   PA13 RESET   a rising edge starts the controller's busy period
 *   PA22 CS0     selects the left controller  (active low)
 *   PA7  CS1     selects the right controller (active low)
 *   PA21 CLK     the controller samples PA19 MOSI on each rising edge
 *   PA20 MISO    the one selected controller shifts a reply out, MSB first
 *   PA9  BUSY    low while busy, high when ready; time-based
 *
 * A transaction spans one stretch of the selection being non-empty; byte 0
 * is the command. Time only moves through OS_MSleep and HAL_UDelay. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "driver/chip/hal_adc.h"
#include "driver/chip/hal_gpio.h"

#define SIM_LEFT  1U
#define SIM_RIGHT 2U
#define SIM_BOTH  3U
#define SIM_FOREVER UINT64_MAX
#define SIM_READ_TRACK 16U   /* MISO samples are counted for the first bytes */

#define SIM_ENABLE GPIO_PIN_8
#define SIM_RESET  GPIO_PIN_13
#define SIM_BUSY   GPIO_PIN_9
#define SIM_CS0    GPIO_PIN_22
#define SIM_CS1    GPIO_PIN_7
#define SIM_CLK    GPIO_PIN_21
#define SIM_MOSI   GPIO_PIN_19
#define SIM_MISO   GPIO_PIN_20

typedef struct {
    unsigned  mask;          /* chips selected when the first bit was clocked */
    int       mixed_mask;    /* a later bit was clocked under another selection */
    uint8_t  *bytes;
    size_t    len, cap;
    uint8_t   reads[SIM_READ_TRACK];  /* PA20 samples taken during byte i */
    unsigned  partial_bits;  /* bits after the last whole byte when it ended */
    int       cut_by_power;  /* the rail dropped while it was open */
    uint64_t  start_us;
} sim_txn;

typedef struct {
    int           configured;
    GPIO_InitParam cfg;
    int           latch;
    unsigned      inits, writes, reads;
    unsigned      output_enables;
} sim_pin;

typedef struct {
    uint64_t now_us;
    sim_pin  pins[GPIO_PORT_NUM][GPIO_PIN_NUM];
    /* Board-side drive into an input (VBUS sense, charge status, ...): wins
     * over the SoC pull when ext_driven is set. */
    int      ext_driven[GPIO_PORT_NUM][GPIO_PIN_NUM];
    int      ext_level[GPIO_PORT_NUM][GPIO_PIN_NUM];
    uint64_t usb_release_us;   /* PA6 returns to high impedance on unplug */

    /* panel model inputs */
    int      present[3];       /* [SIM_LEFT], [SIM_RIGHT] answer on MISO */
    uint8_t  status[3][3];     /* three reply bytes to 0xf2 per controller */
    uint8_t  tsc[2];           /* reply to 0x40 */
    int      miso_float;       /* PA20 level when no controller drives it */
    uint64_t busy_reset_ms;    /* busy after RESET rises */
    uint64_t busy_cmd_ms[256]; /* busy after command N (0: none) ... */
    uint64_t busy_delay_ms[256]; /* command accepted before BUSY asserts */
    uint8_t  cmd_len[256];     /* ... once this many bytes, command included, arrived */

    /* panel model state */
    int      powered;
    unsigned power_ons;
    uint64_t busy_from_us, busy_until_us;
    unsigned sel;              /* chips currently selected */
    int      txn_open;
    sim_txn  cur;
    unsigned cur_bits;
    unsigned shift;
    int      last_clk, last_reset;
    unsigned reset_pulses;
    uint64_t reset_fell_us, last_reset_low_us;
    uint64_t last_reset_rise_us;

    /* recorded */
    sim_txn *log;
    size_t   nlog, logcap;
    unsigned clk_high_at_cs_edge;  /* CS moved while CLK was high */
    unsigned stray_clocks;         /* CLK rose while powered, nothing selected */
    unsigned bits_while_busy;      /* bits clocked with BUSY low */
    unsigned miso_contention;      /* PA20 sampled with both chips selected */
    unsigned read_non_input;       /* BUSY/MISO read while not an input */

    /* ADC */
    HAL_Status    adc_init_result, adc_conv_result, adc_deinit_result;
    uint32_t      adc_raw[10];
    unsigned      adc_index, adc_fail_index;
    uint32_t      adc_timeout_ms;
    unsigned      adc_inits, adc_deinits, adc_convs;
    int           adc_open;
    ADC_InitParam adc_param;
    ADC_Channel   adc_channel;

    /* hlog */
    char     log_text[4096];
    size_t   log_text_len;
} sim_board;

extern sim_board sim;

void sim_reset(void);          /* cold boot: all pins unconfigured, latches 0 */
void sim_clear_log(void);      /* forget transactions, counters and hlog text */
int  sim_level(GPIO_Port port, GPIO_Pin pin);
int  sim_busy(void);

size_t         sim_count_cmd(uint8_t cmd);
const sim_txn *sim_find_cmd(uint8_t cmd, unsigned mask, size_t from, size_t *index);
