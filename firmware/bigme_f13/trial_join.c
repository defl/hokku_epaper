#if HOKKU_TRIAL_NETWORK
#include "trial_join.h"

#include <string.h>
#include "common/framework/net_ctrl.h"
#include "console/console.h"
#include "driver/chip/hal_uart.h"
#include "lwip/dhcp.h"
#include "lwip/netifapi.h"
#include "net/wlan/wlan.h"
#include "frame_proto.h"

/* Two byte counts, two zero-padded fields, then an unaligned LE CRC32. */
enum {
    JOIN_SSID = 2,
    JOIN_PSK = JOIN_SSID + 32,
    JOIN_CRC = JOIN_PSK + 64,
    JOIN_BYTES = JOIN_CRC + 4
};

static int join_field_valid(const uint8_t *field, unsigned len, unsigned width)
{
    for (unsigned i = 0; i < width; ++i) {
        if ((field[i] != 0) != (i < len))
            return 0;
    }
    return 1;
}

static int join_packet_valid(const uint8_t *packet)
{
    const uint8_t *crc = packet + JOIN_CRC;
    uint32_t expected = (uint32_t)crc[0] | (uint32_t)crc[1] << 8 |
                        (uint32_t)crc[2] << 16 | (uint32_t)crc[3] << 24;
    return packet[0] >= 1 && packet[0] <= 32 && packet[1] >= 8 && packet[1] <= 63 &&
           frame_proto_crc32(0, packet, JOIN_CRC) == expected &&
           join_field_valid(packet + JOIN_SSID, packet[0], 32) &&
           join_field_valid(packet + JOIN_PSK, packet[1], 64);
}

static int join_configure(uint8_t *packet)
{
    struct netif *nif = g_wlan_netif;
    if (!nif || !hokku_trial_io_ready())
        return -1;

    /* The SDK keeps a bound lease across disconnects for roaming. A second
     * join may be on a different subnet, so drop it before changing APs. */
    if (NET_IS_IP4_VALID(nif)) {
        net_config(nif, 0);
        if (netifapi_netif_set_addr(nif, NULL, NULL, NULL) != 0)
            return -1;
    }
    if (wlan_sta_disable() != 0)
        return -1;
#if LWIP_NETIF_HOSTNAME
    /* Omit DHCP option 12 even if the SDK provided a default name. */
    netif_set_hostname(nif, NULL);
#endif
    /* The last PSK byte is always zero. The SSID is length-delimited. */
    return wlan_sta_config(packet + JOIN_SSID, packet[0], packet + JOIN_PSK,
                           WLAN_STA_CONF_FLAG_WPA3);
}

static void join_reply(const char *line)
{
    /* Bypass stdio newline translation. The SDK's TX buffer is non-const. */
    console_write((uint8_t *)line, (int32_t)strlen(line));
}

int hokku_trial_join(void)
{
    uint8_t packet[JOIN_BYTES];
    int result = -1;
    if (hokku_trial_io_ready() && g_wlan_netif) {
        UART_ID uart = console_get_uart_id();
        console_disable();
        join_reply("JOIN READY\n");
        int32_t n = HAL_UART_Receive_Poll(uart, packet, JOIN_BYTES, FRAME_PROTO_RX_TIMEOUT_MS);
        if (n == JOIN_BYTES && join_packet_valid(packet))
            result = join_configure(packet);

        /* Wipe even on a short read, before starting asynchronous association.
         * Ordinary memset of a dead stack object could be optimized away. */
        volatile uint8_t *p = packet;
        for (unsigned i = 0; i < sizeof(packet); ++i)
            p[i] = 0;
        if (result == 0)
            result = wlan_sta_enable();
        console_enable();
    }
    join_reply(result == 0 ? "JOIN ACCEPTED\n" : "JOIN FAILED\n");
    return result == 0 ? 0 : -1;
}

int hokku_trial_online(void)
{
    struct netif *nif = g_wlan_netif;
    /* A cached lease without a live link is not an online station. */
    return hokku_trial_io_ready() && nif && NETIF_IS_AVAILABLE(nif) && dhcp_supplied_address(nif);
}
#endif
