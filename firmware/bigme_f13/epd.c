/* Bigme F13: dual controller, four-wire serial with separate data out/in.
 * The first byte under a select is the command; there is no F7 D/C bit.
 * See docs/screens/bigme_f13 for the measured layout and command order. */
#include "epd.h"
#include "driver/chip/hal_gpio.h"
#include "driver/chip/hal_util.h"
#include "kernel/os/os.h"
#include "log.h"
#include "messages.h"
#include "text_render.h"

#ifndef HOKKU_TRIAL_PANEL
#define HOKKU_TRIAL_PANEL 0
#endif

#define ENABLE GPIO_PIN_8
#define RESET GPIO_PIN_13
#define BUSY GPIO_PIN_9
#define CS0 GPIO_PIN_22
#define CS1 GPIO_PIN_7
#define CLK GPIO_PIN_21
#define MOSI GPIO_PIN_19
#define MISO GPIO_PIN_20

enum { NONE = 0, LEFT = 1, RIGHT = 2, BOTH = 3 };
static const GPIO_Pin lines[] = {RESET, CS0, CS1, CLK, MOSI, MISO, BUSY, ENABLE};
static uint32_t sent;
static int streaming;

static inline void set(GPIO_Pin pin, int high)
{
    HAL_GPIO_WritePin(GPIO_PORT_A, pin, high ? GPIO_PIN_HIGH : GPIO_PIN_LOW);
}

static void select_panel(unsigned mask)
{
    set(CS0, !(mask & LEFT));
    set(CS1, !(mask & RIGHT));
    HAL_UDelay(5);
}

static void send_byte(uint8_t value)
{
    for (unsigned bit = 0x80; bit; bit >>= 1) {
        set(MOSI, value & bit);
        set(CLK, 1);
        set(CLK, 0);
    }
    set(MOSI, 1);
}

static uint8_t read_byte(void)
{
    uint8_t value = 0;
    for (int i = 0; i < 8; ++i) {
        HAL_UDelay(1);
        set(CLK, 1);
        HAL_UDelay(1);
        value = (value << 1) | (HAL_GPIO_ReadPin(GPIO_PORT_A, MISO) == GPIO_PIN_HIGH);
        set(CLK, 0);
    }
    return value;
}

static int wait_ready(int require_busy)
{
    /* DRF takes many seconds on the F13. A permanently high BUSY input
     * must not report a successful refresh and cut power after just 40 ms.
     * Use one deadline for both assertion and release. */
    for (unsigned i = 0; i <= 6000; ++i) {
        if (HAL_GPIO_ReadPin(GPIO_PORT_A, BUSY) == GPIO_PIN_LOW)
            require_busy = 0;
        else if (!require_busy)
            return 1;
        if (i < 6000)
            OS_MSleep(10);
    }
    hlog("F13: panel BUSY timeout (%s)\n", require_busy ? "never asserted" : "not ready");
    return 0;
}

void epd_sleep(void)
{
    if (streaming)
        select_panel(NONE);
    GPIO_InitParam park = {GPIOx_Pn_F0_INPUT, GPIO_DRIVING_LEVEL_1, GPIO_PULL_DOWN};
    for (unsigned i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i)
        HAL_GPIO_Init(GPIO_PORT_A, lines[i], &park);
    streaming = 0;
    sent = 0;
}

void epd_init(void)
{
    /* Do not power the glass during provisioning, KEEP or network outages. */
    epd_sleep();
}

void epd_abort_frame(void)
{
    epd_sleep();
}

static void power_up(void)
{
    GPIO_InitParam rail = {GPIOx_Pn_F1_OUTPUT, GPIO_DRIVING_LEVEL_3, GPIO_PULL_UP};
    GPIO_InitParam out = {GPIOx_Pn_F1_OUTPUT, GPIO_DRIVING_LEVEL_1, GPIO_PULL_NONE};
    GPIO_InitParam in = {GPIOx_Pn_F0_INPUT, GPIO_DRIVING_LEVEL_1, GPIO_PULL_NONE};
    GPIO_Pin outputs[] = {RESET, CS0, CS1, CLK, MOSI};
    HAL_GPIO_Init(GPIO_PORT_A, ENABLE, &rail);
    set(ENABLE, 1);
    for (unsigned i = 0; i < sizeof(outputs) / sizeof(outputs[0]); ++i) {
        GPIO_Pin pin = outputs[i];
        out.pull = (pin == CS0 || pin == CS1) ? GPIO_PULL_UP : GPIO_PULL_NONE;
        HAL_GPIO_Init(GPIO_PORT_A, pin, &out);
        set(pin, pin != CLK);
    }
    HAL_GPIO_Init(GPIO_PORT_A, BUSY, &in);
    HAL_GPIO_Init(GPIO_PORT_A, MISO, &in);
    OS_MSleep(20);
    for (int i = 0; i < 2; ++i) {
        set(RESET, 0);
        OS_MSleep(100);
        set(RESET, 1);
        if (i == 0)
            OS_MSleep(100);
    }
}

/* Controller-specific power offsets differ. A broadcast of register 03
 * to both chips, or sending F7's 800x480 TRES, is not safe here. */
static const struct {
    uint8_t target, cmd, len, data[9];
    uint16_t pause_us;
} setup[] = {
    {LEFT,  0x74, 9, {0, 0x0c, 0x0c, 0xd9, 0xdd, 0xdd, 0x15, 0x15, 0x55}, 200},
    {BOTH,  0xf0, 6, {0x49, 0x55, 0x13, 0x5d, 0x05, 0x10}, 200},
    {BOTH,  0x00, 2, {0xdf, 0x6b}, 3000},
    {LEFT,  0xa5, 3, {0x44, 0x54, 0}, 0},
    {BOTH,  0x30, 1, {8}, 0},
    {BOTH,  0x50, 1, {0x37}, 3000},
    {BOTH,  0x60, 2, {3, 3}, 3000},
    {LEFT,  0x03, 4, {0, 0xc0, 3, 0xa8}, 0},
    {RIGHT, 0x03, 4, {0, 0xc0, 3, 0x9a}, 0},
    {BOTH,  0x86, 1, {0x10}, 3000},
    {BOTH,  0xe3, 1, {0x22}, 3000},
    {BOTH,  0xe0, 1, {1}, 3000},
    {BOTH,  0x61, 4, {4, 0xb0, 3, 0x20}, 3000},
    {LEFT,  0xa4, 9, {3, 0, 1, 3, 0, 3, 0, 0, 0}, 0},
    {LEFT,  0x01, 6, {0x0f, 0, 0x28, 0x2c, 0x28, 0x38}, 3000},
    {LEFT,  0xb6, 1, {7}, 3000},
    {LEFT,  0x06, 2, {0xe0, 0x20}, 3000},
    {LEFT,  0xb7, 1, {1}, 3000},
    {LEFT,  0x05, 2, {0xe0, 0x20}, 3000},
    {LEFT,  0xb0, 1, {1}, 3000},
    {LEFT,  0xb1, 1, {2}, 3000},
};

int epd_begin_frame(void)
{
    if (streaming)
        epd_abort_frame();
    power_up();
    if (!wait_ready(0))
        goto fail;
    OS_MSleep(20);
    for (unsigned i = 0; i < sizeof(setup) / sizeof(setup[0]); ++i) {
        select_panel(setup[i].target);
        send_byte(setup[i].cmd);
        for (unsigned j = 0; j < setup[i].len; ++j)
            send_byte(setup[i].data[j]);
        HAL_UDelay(1);
        select_panel(NONE);
        if (setup[i].pause_us)
            HAL_UDelay(setup[i].pause_us);
    }
    /* Check both driver ICs independently, then sample the primary's TSC. */
    for (unsigned mask = LEFT; mask <= RIGHT; ++mask) {
        select_panel(mask);
        send_byte(0xf2);
        uint8_t status0 = read_byte();
        uint8_t status1 = read_byte();
        uint8_t status2 = read_byte();
        select_panel(NONE);
        if (HOKKU_TRIAL_PANEL)
            hlog("F13: controller %u status (f2): %02x %02x %02x\n",
                 mask, status0, status1, status2);
        /* Undriven MISO can read high even on the ready bit. Reject a
         * constant level over all 24 samples, not an individual ff byte. */
        if ((status0 == 0 || status0 == 0xff) && status0 == status1 && status0 == status2) {
            hlog("F13: controller %u constant MISO during status\n", mask);
            goto fail;
        }
        if (!(status0 & 1)) {
            hlog("F13: controller %u not ready (0x%02x)\n", mask, status0);
            goto fail;
        }
    }
    select_panel(LEFT);
    send_byte(0x40);
    if (!wait_ready(0))
        goto fail;
    uint8_t tsc0 = read_byte();
    uint8_t tsc1 = read_byte();
    select_panel(NONE);
    if (HOKKU_TRIAL_PANEL)
        hlog("F13: controller 1 temperature (40): %02x %02x\n", tsc0, tsc1);
    OS_MSleep(30);
    sent = 0;
    streaming = 1;
    select_panel(LEFT);
    send_byte(0x10);
    return 1;
fail:
    select_panel(NONE);
    epd_sleep();
    return 0;
}

void epd_send_data(uint8_t value)
{
    if (!streaming)
        return;
    if (sent == EPD_IMAGE_BYTES) {
        epd_abort_frame();
        return;
    }
    if (sent == EPD_IMAGE_BYTES / 2) {
        select_panel(NONE);
        select_panel(RIGHT);
        send_byte(0x10);
    }
    send_byte(value);
    HAL_UDelay(1);
    ++sent;
}

static int update(unsigned cmd, unsigned settle_ms)
{
    select_panel(BOTH);
    if (cmd == 0x12)
        OS_MSleep(30);
    send_byte(cmd);
    if (cmd != 0x04)
        send_byte(1);
    OS_MSleep(settle_ms);
    int ok = wait_ready(cmd == 0x12);
    select_panel(NONE);
    return ok;
}

int epd_refresh(void)
{
    if (!streaming || sent != EPD_IMAGE_BYTES) {
        epd_abort_frame();
        return 0;
    }
    select_panel(NONE);
    streaming = 0;
    if (!wait_ready(0)) {
        epd_sleep();
        return 0;
    }
    int ok = update(0x04, 10) && update(0x12, 40);
    int powered_off = update(0x02, 15);
    epd_sleep();
    return ok && powered_off;
}

void epd_show_text(const char *msg)
{
    static uint8_t row[EPD_WIDTH / 2];
    if (!epd_begin_frame())
        return;
    for (unsigned half = 0; half < 2; ++half) {
        for (unsigned y = 0; y < EPD_HEIGHT; ++y) {
            text_render_row(row, EPD_WIDTH, EPD_HEIGHT, y, HOKKU_MSG_X, HOKKU_MSG_Y,
                            msg, HOKKU_MSG_COLOR, HOKKU_MSG_BG, HOKKU_MSG_SCALE);
            for (unsigned x = 0; x < EPD_WIDTH / 4; ++x)
                epd_send_data(row[half * EPD_WIDTH / 4 + x]);
        }
    }
    epd_refresh();
}
