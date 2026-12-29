#if HOKKU_TRIAL_PANEL == 1
#include "panel_trial.h"

#include <stdio.h>
#include "console/console.h"
#include "driver/chip/hal_uart.h"
#include "epd.h"
#include "frame_proto.h"

/* The SDK passes a NUL-terminated argument without the command's CR/LF. */
static int parse_frame_crc(const char *args, uint32_t *crc)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        char c = args[i];
        unsigned digit;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return 0;
        value = (value << 4) | digit;
    }
    *crc = value;
    return args[8] == '\0';
}

int hokku_trial_panel_frame(const char *args)
{
    static uint8_t buf[FRAME_PROTO_CHUNK_BYTES];
    uint8_t ack = FRAME_PROTO_ACK;
    uint32_t expected, crc = 0, received = 0;

    if (!parse_frame_crc(args, &expected))
        return HOKKU_TRIAL_FRAME_INVALID;
    if (!hokku_trial_panel_ready()) {
        printf("ABORTED boot guard\r\n");
        return -1;
    }
    if (!epd_begin_frame()) {  /* parks the panel on failure */
        printf("ABORTED panel begin\r\n");
        return -1;
    }

    /* Leave the SDK RX callback active through panel startup to consume any
     * trailing LF, then take the UART before inviting the first chunk. Never
     * strip CR/LF from the binary stream: either may be a real pixel byte. */
    UART_ID uart = console_get_uart_id();
    console_disable();
    printf("%s %u %u\r\n", FRAME_PROTO_READY,
           (unsigned)EPD_IMAGE_BYTES, (unsigned)FRAME_PROTO_CHUNK_BYTES);
    while (received < EPD_IMAGE_BYTES) {
        uint32_t want = frame_proto_chunk_size(EPD_IMAGE_BYTES, FRAME_PROTO_CHUNK_BYTES,
                                               received / FRAME_PROTO_CHUNK_BYTES);
        int32_t n = HAL_UART_Receive_Poll(uart, buf, (int32_t)want, FRAME_PROTO_RX_TIMEOUT_MS);
        if (n != (int32_t)want)
            break;
        crc = frame_proto_crc32(crc, buf, want);
        for (uint32_t i = 0; i < want; ++i)
            epd_send_data(buf[i]);
        received += want;
        console_write(&ack, 1);
    }
    console_enable();  /* single restore point, including timeout and RX error */

    if (received != EPD_IMAGE_BYTES || crc != expected) {
        epd_abort_frame();
        printf("ABORTED bytes=%u crc=%08x\r\n", (unsigned)received, (unsigned)crc);
        return -1;
    }
    printf("%s %08x\r\n", FRAME_PROTO_DONE, (unsigned)crc);
    if (!epd_refresh()) {  /* parks the panel on either outcome */
        printf("ABORTED panel refresh\r\n");
        return -1;
    }
    printf("%s\r\n", FRAME_PROTO_REFRESHED);
    return 0;
}
#endif
