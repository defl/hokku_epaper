/*
 * SDK project configuration shared by the XR872 screens. Included by each
 * screen's prj_config.h after its board.h (firmware/<screen>/prj_config.h).
 */
#ifndef _HOKKU_PRJ_CONFIG_H_
#define _HOKKU_PRJ_CONFIG_H_

#ifdef __cplusplus
extern "C" {
#endif

/* main thread stack — needs to handle HTTP + EPD bit-bang */
#if HOKKU_GUARDED
/* The scheduled fetch runs on main before console commands are admitted. */
#define PRJCONF_MAIN_THREAD_STACK_SIZE  (12 * 1024)
#else
#define PRJCONF_MAIN_THREAD_STACK_SIZE  (4 * 1024)
#endif
#define PRJCONF_MAIN_THREAD_PRIO        OS_THREAD_PRIO_APP

#define PRJCONF_SYS_CTRL_EN             1
#define PRJCONF_SYS_CTRL_PRIO           OS_THREAD_PRIO_SYS_CTRL
#define PRJCONF_SYS_CTRL_STACK_SIZE     (2 * 1024)
#define PRJCONF_SYS_CTRL_QUEUE_LEN      6

#define PRJCONF_IMG_FLASH               0
#define PRJCONF_IMG_ADDR                0x00000000

/*
 * WiFi credentials (MAC / wlan_mode / sta params) live in the sysinfo fdcm block
 * at PRJCONF_SYSINFO_ADDR, which the screen's board.h defines (the including
 * prj_config.h pulls it in first). It must lie outside both image slots and the
 * OTA cfg area: PRJCONF_SYSINFO_CHECK_OVERLAP makes sysinfo_init() refuse it
 * otherwise. Bigme F7: 0x300000, the vendor sysinfo partition.
 *
 * Every F13 trial uses RAM-only sysinfo, including the optional network test.
 */
#ifndef PRJCONF_SYSINFO_ADDR
#error "board.h must define PRJCONF_SYSINFO_ADDR"
#endif
#if HOKKU_TRIAL
#define PRJCONF_SYSINFO_SAVE_TO_FLASH   0
#else
#define PRJCONF_SYSINFO_SAVE_TO_FLASH   1
#endif
#define PRJCONF_SYSINFO_FLASH           0
#define PRJCONF_SYSINFO_SIZE            (4 * 1024)
#define PRJCONF_SYSINFO_CHECK_OVERLAP   1

#define PRJCONF_MAC_ADDR_SOURCE         SYSINFO_MAC_ADDR_CHIPID

/* Watchdog disabled — EPD refresh can take ~30 s */
#define PRJCONF_WDG_EN                  0

/* Hardware */
#define PRJCONF_UART_EN                 1
#define PRJCONF_CE_EN                   1
/* SPI hardware not used (EPD uses GPIO bit-bang) */
#define PRJCONF_SPI_EN                  0
#define PRJCONF_MMC_EN                  0
#define PRJCONF_INTERNAL_SOUNDCARD_EN   0
#define PRJCONF_AC107_SOUNDCARD_EN      0

/* Services */
#define PRJCONF_CONSOLE_EN              1
#define PRJCONF_PM_EN                   1   /* enable PM framework (hibernation between refreshes) */
#if HOKKU_TRIAL_NETWORK || (HOKKU_BIGME_F13 && !HOKKU_TRIAL)
/* The F13 console runs provisioning and network operations synchronously. */
#define PRJCONF_CONSOLE_STACK_SIZE      (12 * 1024)
#endif
#if HOKKU_TRIAL_NETWORK
#define PRJCONF_NET_EN                  1
#if HOKKU_GUARDED
#define PRJCONF_NET_PM_EN               1
#else
#define PRJCONF_NET_PM_EN               0
#endif
#elif HOKKU_TRIAL
/* Serial-only trial (hokku_app.c): platform_init starts no net_ctrl, WLAN or
 * lwIP, and the SDK's network console commands are compiled out. A trial never
 * hibernates, so the WLAN power hook below has nothing to do. */
#define PRJCONF_NET_EN                  0
#define PRJCONF_NET_PM_EN               0
#else
#define PRJCONF_NET_EN                  1
/* MUST be 1 with PM_EN: registers pm_register_wlan_power_onoff() so pm_enter_mode
 * powers the WLAN core down before hibernation. With it 0, hibernation aborts to an
 * immediate CPU reset -> boot/fetch/refresh/"hibernate"/reset reboot-loop. */
#define PRJCONF_NET_PM_EN               1
#endif
#define PRJCONF_ENV_TZ                  "TZ=UTC"
#define PRJCONF_SWD_EN                  0

#ifdef __cplusplus
}
#endif

#endif /* _HOKKU_PRJ_CONFIG_H_ */
