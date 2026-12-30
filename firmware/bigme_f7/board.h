/*
 * Bigme F7 board description for the shared XR872 application
 * (firmware/common/xr872/hokku_app.c) and the SDK (prj_config.h).
 */
#pragma once

#include <stdint.h>

#define HOKKU_BOARD_ID       "bigme_f7"   /* X-Screen-Model, OTA model, image marker */
#define HOKKU_SCREEN_NAME    "bigme-f7"   /* default screen name of a fresh config */

/*
 * Flash layout outside the A/B slots. The config blob (64 KB-aligned) and the
 * two-sector state area sit in the large free region (0x332000-0x3ff000,
 * all-0xFF on the OEM units) above the OEM config partition
 * (common/xr872/hokku_config.c, state.c).
 */
#define HOKKU_CFG_ADDR       0x340000U
#define HOKKU_STATE_ADDR     0x341000U

/*
 * WiFi credentials (sysinfo fdcm, common/xr872/hokku_prj_config.h).
 *
 * The SDK default (1020 KB = 0xFF000) targets a small single-image layout; on this
 * device it lands INSIDE slot 0's image area ([0, img_max_size*1K) = [0, 0x17F000)),
 * so sysinfo_init()'s overlap check returns -1 and sysinfo stays uninitialized —
 * WLAN never starts and `net sta config` can't persist ("sysinfo uninitialized, hdl 0").
 *
 * 0x300000 is the vendor-designated sysinfo partition: the first address past slot 1
 * ([0x181000, 0x300000) with img_max_size 0x5fc K) and clear of the OTA area, so the
 * overlap check passes. The OEM keeps its own sysinfo fdcm here too.
 */
#define PRJCONF_SYSINFO_ADDR 0x300000

/* Battery in mV (board.c), 0 when the ADC failed. */
uint32_t hokku_battery_mv(void);
