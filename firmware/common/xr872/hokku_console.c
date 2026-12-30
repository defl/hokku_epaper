#include <stdio.h>
#include <string.h>

#include "common/cmd/cmd_util.h"
#include "common/cmd/cmd.h"

/* Defined in hokku_app.c (both builds). */
extern void     hokku_status_print(void);

/*
 * `status` — this image, its slot, whether it is confirmed (or pending, or a
 * trial), what the boot cfg reads now, and how the last panel frame ended.
 * No secrets.
 */
static enum cmd_status cmd_status_exec(char *cmd)
{
    (void)cmd;
    cmd_write_respond(CMD_STATUS_OK, "OK");
    hokku_status_print();
    return CMD_STATUS_ACKED;
}

#if HOKKU_TRIAL
#if HOKKU_TRIAL_PANEL == 1
#include "panel_trial.h"

static enum cmd_status cmd_trial_frame_exec(char *cmd)
{
    /* The receiver owns the handshake; no SDK ACK between READY and data. */
    return hokku_trial_panel_frame(cmd) == HOKKU_TRIAL_FRAME_INVALID
               ? CMD_STATUS_INVALID_ARG : CMD_STATUS_ACKED;
}
#endif

#if HOKKU_TRIAL_NETWORK
#include "trial_join.h"
#include "trial_fetch.h"
#if HOKKU_GUARDED
#include "guarded.h"

static enum cmd_status cmd_guard_exec(char *args)
{
    int result = guarded_command(args);
    if (*args)
        memset(args, 0, strlen(args));
    return result == 0 ? CMD_STATUS_ACKED : CMD_STATUS_INVALID_ARG;
}
#endif

static enum cmd_status cmd_trial_join_exec(char *args)
{
    if (*args) {
        /* Reject inline credentials and scrub the SDK's recall buffer.
         * Input here has already echoed; only the binary handshake is private. */
        memset(args, 0, strlen(args));
        return CMD_STATUS_INVALID_ARG;
    }
    hokku_trial_join();
    return CMD_STATUS_ACKED;
}

static enum cmd_status cmd_trial_link_exec(char *args)
{
    (void)args;
    printf("LINK %s\r\n", hokku_trial_online() ? "UP" : "DOWN");
    return CMD_STATUS_ACKED;
}

static enum cmd_status cmd_trial_probe_exec(char *args)
{
    hokku_trial_fetch(args, 0);
    return CMD_STATUS_ACKED;
}

static enum cmd_status cmd_trial_show_exec(char *args)
{
    hokku_trial_fetch(args, 1);
    return CMD_STATUS_ACKED;
}
#endif
static const struct cmd_data g_main_cmds[] = {
    { "upgrade", cmd_upgrade_exec },
    { "status",  cmd_status_exec },
#if HOKKU_TRIAL_PANEL == 1
    { "frame",   cmd_trial_frame_exec },
#elif HOKKU_TRIAL_NETWORK
    { "join",    cmd_trial_join_exec },
    { "link",    cmd_trial_link_exec },
    { "probe",   cmd_trial_probe_exec },
    { "show",    cmd_trial_show_exec },
#if HOKKU_GUARDED
    { "guard",   cmd_guard_exec },
#endif
#endif
};
#else
#include "board.h"         /* hokku_battery_mv */
#include "hokku_config.h"
#include "interactive.h"
#include "led.h"

/* The console of the shared XR872 application. Defined in hokku_app.c. */
extern void     hokku_ota_manual(void);
#if HOKKU_BIGME_F13
#include "frame_check.h"
extern int      hokku_frame_receive(uint32_t expected_crc);
#include "provision.h"
#include "screen_ident.h"
extern int hokku_console_ready(void);
extern int hokku_provision(const char *url);
extern int hokku_cfg_lock(void);
extern void hokku_cfg_unlock(void);
extern int hokku_poll_now(void);

static enum cmd_status cmd_poll_exec(char *cmd)
{
    char *argv[1];
    if (cmd_parse_argv(cmd, argv, cmd_nitems(argv)) != 0)
        return CMD_STATUS_INVALID_ARG;
    if (!hokku_poll_now())
        return CMD_STATUS_FAIL;
    cmd_write_respond(CMD_STATUS_OK, "OK poll requested");
    return CMD_STATUS_ACKED;
}

static enum cmd_status cmd_safe_upgrade(char *cmd)
{
    if (!hokku_console_ready() || !hokku_cfg_lock())
        return CMD_STATUS_FAIL;
    enum cmd_status result = cmd_upgrade_exec(cmd);
    hokku_cfg_unlock();
    return result;
}

static enum cmd_status cmd_provision_exec(char *cmd)
{
    /* Only the URL is a console argument; the credential packet bypasses echo.
     * Do not retain a provisioning command in console recall. */
    int result = hokku_provision(cmd);
    memset(cmd, 0, strlen(cmd));
    return result == 0 ? CMD_STATUS_ACKED : CMD_STATUS_FAIL;
}
#else
extern int hokku_frame_receive(void);
extern int hokku_wifi_provision(const char *ssid, const char *psk);

static const struct cmd_data g_net_cmds[] = {
    { "sta", cmd_wlan_sta_exec },
};

static enum cmd_status cmd_net_exec(char *cmd)
{
    return cmd_exec(cmd, g_net_cmds, cmd_nitems(g_net_cmds));
}

/*
 * `wifi <ssid> <password>` — provision WiFi and persist it across reboots.
 * Unlike `net sta config` (runtime-only), this writes the creds to sysinfo so
 * the firmware auto-connects on every cold boot.
 */
static enum cmd_status cmd_wifi_exec(char *cmd)
{
    char *argv[2];
    int argc = cmd_parse_argv(cmd, argv, cmd_nitems(argv));

    if (argc != 2)
        return CMD_STATUS_INVALID_ARG;   /* usage: wifi <ssid> <password> */

    cmd_write_respond(CMD_STATUS_OK, "OK");
    hokku_wifi_provision(argv[0], argv[1]);
    return CMD_STATUS_ACKED;
}
#endif

/*
 * `cfg ...` — inspect/change persistent app config (server URL, screen name,
 * static IP / DHCP, power mode). Changes are in-RAM until `cfg save`.
 *   cfg show
 *   cfg server <url>
 *   cfg name <screen_name>
 *   cfg ip <ip> <gw> <nm>      (also selects static)
 *   cfg dhcp | cfg static
 *   cfg power auto|sleep|awake
 *   cfg save
 */
static enum cmd_status cfg_command(char *cmd)
{
    char           *argv[5];
    int             argc = cmd_parse_argv(cmd, argv, cmd_nitems(argv));
    hokku_config_t *c = hokku_config_get();

    if (argc == 0 || cmd_strcmp(argv[0], "show") == 0) {
        cmd_write_respond(CMD_STATUS_OK, "OK");
        printf("cfg: name='%s'\n", c->screen_name);
        printf("cfg: url='%s'\n", c->server_url);
        printf("cfg: net=%s ip=%s gw=%s nm=%s\n",
               c->use_dhcp ? "dhcp" : "static", c->ip, c->gw, c->nm);
        printf("cfg: power=%s cfg_ver=%u\n",
               c->power_mode == HOKKU_PWR_SLEEP ? "sleep" :
               c->power_mode == HOKKU_PWR_AWAKE ? "awake" : "auto",
               (unsigned)c->version);
        /* Both readings come from the selected board, not the shared pin map. */
        printf("cfg: usb_present=%d bat_mv=%u\n",
               led_usb_present(), (unsigned)hokku_battery_mv());
        return CMD_STATUS_ACKED;
    }
    if (cmd_strcmp(argv[0], "power") == 0 && argc == 2) {
        if (cmd_strcmp(argv[1], "auto") == 0)
            c->power_mode = HOKKU_PWR_AUTO;
        else if (cmd_strcmp(argv[1], "sleep") == 0)
            c->power_mode = HOKKU_PWR_SLEEP;
        else if (cmd_strcmp(argv[1], "awake") == 0)
            c->power_mode = HOKKU_PWR_AWAKE;
        else
            return CMD_STATUS_INVALID_ARG;
        return CMD_STATUS_OK;
    }
    if (cmd_strcmp(argv[0], "server") == 0 && argc == 2) {
#if HOKKU_BIGME_F13
        if (!f13_url_valid(argv[1]) || strlen(argv[1]) >= sizeof(c->server_url))
            return CMD_STATUS_INVALID_ARG;
#endif
        strncpy(c->server_url, argv[1], HOKKU_URL_MAX - 1);
        c->server_url[HOKKU_URL_MAX - 1] = 0;
        return CMD_STATUS_OK;
    }
    if (cmd_strcmp(argv[0], "name") == 0 && argc == 2) {
#if HOKKU_BIGME_F13
        if (!hokku_screen_name_valid(argv[1]))
            return CMD_STATUS_INVALID_ARG;
#endif
        strncpy(c->screen_name, argv[1], HOKKU_NAME_MAX - 1);
        c->screen_name[HOKKU_NAME_MAX - 1] = 0;
        return CMD_STATUS_OK;
    }
    if (cmd_strcmp(argv[0], "ip") == 0 && argc == 4) {
        c->use_dhcp = 0;
        strncpy(c->ip, argv[1], HOKKU_IP_MAX - 1); c->ip[HOKKU_IP_MAX - 1] = 0;
        strncpy(c->gw, argv[2], HOKKU_IP_MAX - 1); c->gw[HOKKU_IP_MAX - 1] = 0;
        strncpy(c->nm, argv[3], HOKKU_IP_MAX - 1); c->nm[HOKKU_IP_MAX - 1] = 0;
        return CMD_STATUS_OK;
    }
    if (cmd_strcmp(argv[0], "dhcp") == 0) {
        c->use_dhcp = 1;
        return CMD_STATUS_OK;
    }
    if (cmd_strcmp(argv[0], "static") == 0) {
        c->use_dhcp = 0;
        return CMD_STATUS_OK;
    }
    if (cmd_strcmp(argv[0], "save") == 0) {
        cmd_write_respond(CMD_STATUS_OK, "OK");
        printf(hokku_config_save() == 0 ? "cfg: saved to flash\n" : "cfg: SAVE FAILED\n");
        return CMD_STATUS_ACKED;
    }
    return CMD_STATUS_INVALID_ARG;
}

static enum cmd_status cmd_cfg_exec(char *cmd)
{
#if HOKKU_BIGME_F13
    if (!hokku_cfg_lock())
        return CMD_STATUS_FAIL;
#endif
    enum cmd_status status = cfg_command(cmd);
#if HOKKU_BIGME_F13
    hokku_cfg_unlock();
#endif
    return status;
}

/* Manual updates use the same slot, pending and identity checks as a poll. */
static enum cmd_status cmd_hokku_ota_exec(char *cmd)
{
    (void)cmd;
    cmd_write_respond(CMD_STATUS_OK, "OK");
    hokku_ota_manual();                  /* reboots on success; returns on failure */
    return CMD_STATUS_ACKED;
}

/*
 * `frame` — upload one ready-made panel buffer over this console and display it.
 * No server, no WiFi, no render pipeline: the host sends exact bytes, the device
 * shows them. For bring-up and colour measurement, where the picture on the
 * glass has to be known precisely. Protocol in firmware/common/all/frame_proto.h;
 * host side is tools/send_frame.py.
 */
static enum cmd_status cmd_frame_exec(char *cmd)
{
#if HOKKU_BIGME_F13
    uint32_t expected;
    if (!cmd || !*cmd) {
        printf("FRAME CRC32 REQUIRED\r\n");
        return CMD_STATUS_ACKED;
    }
    if (!parse_frame_crc(cmd, &expected))
        return CMD_STATUS_INVALID_ARG;
    hokku_frame_receive(expected);
#else
    (void)cmd;
    hokku_frame_receive();
#endif
    return CMD_STATUS_ACKED;
}

/*
 * `interactive on|off` — hand the screen to a host driving it over USB.
 *
 * While on, the refresh thread stops fetching and the device stops hibernating,
 * so the console stays where the host left it. Without this, host-driven work is
 * a race: the refresh loop can hibernate between two uploads and take the console
 * with it, and a host can only poll and hope to land in a gap.
 *
 * Deliberately not persisted. Any reset clears it, so a screen cannot be left
 * mute by a host that crashed or forgot to turn it off — power-cycling is always
 * the way out. It also only takes effect on USB (see interactive.h), so pulling
 * the cable restores normal behaviour rather than draining the battery.
 */
static enum cmd_status cmd_interactive_exec(char *cmd)
{
    char *argv[1];
    int argc = cmd_parse_argv(cmd, argv, cmd_nitems(argv));

    if (argc != 1)
        return CMD_STATUS_INVALID_ARG;

    if (cmd_strcmp(argv[0], "on") == 0) {
        hokku_interactive_set(1);
    } else if (cmd_strcmp(argv[0], "off") == 0) {
        hokku_interactive_set(0);
    } else {
        return CMD_STATUS_INVALID_ARG;
    }

    /* Report engaged state, not just the request: on battery the mode is set but
     * inert, and a host that saw a bare "OK" would think it had the screen. */
    cmd_write_respond(CMD_STATUS_OK, hokku_interactive_engaged(led_usb_present())
                                         ? "OK interactive engaged"
                                         : "OK interactive requested (no USB — inert)");
    return CMD_STATUS_ACKED;
}

static const struct cmd_data g_main_cmds[] = {
#if HOKKU_BIGME_F13
    { "provision", cmd_provision_exec },
    { "poll",    cmd_poll_exec },
#else
    { "net",     cmd_net_exec },
    { "wifi",    cmd_wifi_exec },
#endif
    { "cfg",     cmd_cfg_exec },
    { "ota",     cmd_hokku_ota_exec },
    { "frame",   cmd_frame_exec },
#if HOKKU_BIGME_F13
    { "upgrade", cmd_safe_upgrade },
#else
    { "upgrade", cmd_upgrade_exec },
#endif
    { "interactive", cmd_interactive_exec },
    { "status",  cmd_status_exec },
};
#endif /* HOKKU_TRIAL */

void main_cmd_exec(char *cmd)
{
#if HOKKU_GUARDED
    /* One owner of the UART, station, panel and flash at a time. */
    if (!guarded_idle())
        return;
#elif HOKKU_BIGME_F13 && !HOKKU_TRIAL
    if (!hokku_console_ready() && strcmp(cmd, "status"))
        return;
#endif
    cmd_main_exec(cmd, g_main_cmds, cmd_nitems(g_main_cmds));
}
