#pragma once
#include <stdint.h>

#define EPD_WIDTH 1200U
#define EPD_HEIGHT 1600U
#define EPD_IMAGE_BYTES (EPD_WIDTH * EPD_HEIGHT / 2U)

void epd_init(void);
/* A successful begin leaves the first controller selected for streaming.
 * Failed begin, abort, sleep and refresh always park the panel. */
int epd_begin_frame(void);
void epd_send_data(uint8_t data);
void epd_abort_frame(void);
int epd_refresh(void);
void epd_sleep(void);
void epd_show_text(const char *msg);
