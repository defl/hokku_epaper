#pragma once
#include <stdint.h>

#define HOKKU_BOARD_ID "bigme_f13"
#define HOKKU_SCREEN_NAME "bigme-f13"
/* Private to Hokku. Never load the OEM's differently sized sysinfo or write
 * into either stock picture bank. The installer checks these sectors first. */
/* The guarded record must survive interruption while importing it. */
#define F13_GUARDED_ADDR     0x500000U
#if HOKKU_TRIAL
#define HOKKU_CFG_ADDR       F13_GUARDED_ADDR
#else
#define HOKKU_CFG_ADDR       0x504000U
#endif
#define HOKKU_STATE_ADDR     0x501000U
#define PRJCONF_SYSINFO_ADDR 0x503000U

uint32_t hokku_battery_mv(void);
