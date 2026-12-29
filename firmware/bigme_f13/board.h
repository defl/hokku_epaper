#pragma once
#include <stdint.h>

#define HOKKU_BOARD_ID "bigme_f13"
#define HOKKU_SCREEN_NAME "bigme-f13"
/* Private to Hokku. Never load the OEM's differently sized sysinfo or write
 * into either stock picture bank. The installer checks these sectors first. */
#define HOKKU_CFG_ADDR       0x500000U
#define HOKKU_STATE_ADDR     0x501000U
#define PRJCONF_SYSINFO_ADDR 0x503000U

uint32_t hokku_battery_mv(void);
