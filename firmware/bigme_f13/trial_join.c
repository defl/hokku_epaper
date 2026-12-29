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
#if HOKKU_GUARDED
#include <stddef.h>
#include "board.h"
#include "image/flash.h"
#include "trial_fetch.h"
#endif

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

static int join_fields_valid(const uint8_t *packet)
{
    return packet[0] >= 1 && packet[0] <= 32 && packet[1] >= 8 && packet[1] <= 63 &&
           join_field_valid(packet + JOIN_SSID, packet[0], 32) &&
           join_field_valid(packet + JOIN_PSK, packet[1], 64);
}

static int join_packet_valid(const uint8_t *packet)
{
    const uint8_t *crc = packet + JOIN_CRC;
    uint32_t expected = (uint32_t)crc[0] | (uint32_t)crc[1] << 8 |
                        (uint32_t)crc[2] << 16 | (uint32_t)crc[3] << 24;
    return join_fields_valid(packet) && frame_proto_crc32(0, packet, JOIN_CRC) == expected;
}

static void join_wipe(void *data, size_t size)
{
    /* An ordinary memset of a dead stack object could be optimized away. */
    volatile uint8_t *p = data;
    while (size--)
        *p++ = 0;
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

typedef struct guarded_record guarded_record_t;

#if HOKKU_GUARDED
/* A fixed address even on a torn write: the SDK ROM's fdcm_read derives
 * its offset from a bitmap that can be empty or corrupt after power loss.
 * Only explicit provisioning erases this sector, never a scheduled boot. */
#if HOKKU_CFG_ADDR != 0x500000U
#error "Guarded join requires the F13 private config sector"
#endif
enum { GUARD_SECTOR = 4096, GUARD_VERSION = 1, GUARD_URL = 64 };
#define GUARD_MAGIC 0x4A333146U  /* F13J, little endian */

/* Replace the wire checksum with one covering the whole record. This
 * detects corruption, not tampering; the credentials are not encrypted. */
struct guarded_record {
    uint32_t magic;
    uint8_t version;
    uint8_t url_len;
    char url[GUARD_URL];
    uint8_t fields[JOIN_CRC];
    uint32_t crc;
};

static uint32_t guarded_crc(const guarded_record_t *record)
{
    return frame_proto_crc32(0, (const uint8_t *)record, offsetof(guarded_record_t, crc));
}

static int guarded_read(guarded_record_t *record)
{
    return hokku_trial_io_ready() &&
           flash_read(0, HOKKU_CFG_ADDR, record, sizeof(*record)) == sizeof(*record);
}

static int guarded_store(guarded_record_t *record, const uint8_t *packet)
{
    guarded_record_t check;
    memcpy(record->fields, packet, sizeof(record->fields));
    record->crc = guarded_crc(record);
    int ok = hokku_trial_io_ready() &&
             flash_get_erase_block(0, HOKKU_CFG_ADDR, GUARD_SECTOR) == GUARD_SECTOR &&
             hokku_trial_io_ready() && flash_erase(0, HOKKU_CFG_ADDR, GUARD_SECTOR) == 0 &&
             hokku_trial_io_ready() &&
             flash_write(0, HOKKU_CFG_ADDR, record, sizeof(*record)) == sizeof(*record) &&
             guarded_read(&check) && !memcmp(&check, record, sizeof(check));
    join_wipe(&check, sizeof(check));
    return ok;
}

int hokku_guarded_load(char url[64])
{
    guarded_record_t record;
    int result = -1;
    if (!url)
        return -1;
    url[0] = '\0';
    if (g_wlan_netif && guarded_read(&record) && record.magic == GUARD_MAGIC &&
        record.version == GUARD_VERSION && record.crc == guarded_crc(&record) &&
        join_fields_valid(record.fields) && record.url_len < sizeof(record.url) &&
        join_field_valid((const uint8_t *)record.url, record.url_len, sizeof(record.url)) &&
        hokku_trial_url_valid(record.url) && join_configure(record.fields) == 0) {
        memcpy(url, record.url, record.url_len + 1);
        result = 0;
    }
    join_wipe(&record, sizeof(record));
    if (result == 0 && hokku_trial_io_ready() && wlan_sta_enable() == 0)
        return 0;
    url[0] = '\0';
    return -1;
}
#endif

static int join_console(guarded_record_t *save)
{
    uint8_t packet[JOIN_BYTES];
    int result = -1, valid = 0;
    int receive = hokku_trial_io_ready() && g_wlan_netif;
    if (receive) {
        UART_ID uart = console_get_uart_id();
        console_disable();
        join_reply("JOIN READY\n");
        int32_t n = HAL_UART_Receive_Poll(uart, packet, JOIN_BYTES, FRAME_PROTO_RX_TIMEOUT_MS);
        valid = n == JOIN_BYTES && join_packet_valid(packet);
    }
#if HOKKU_GUARDED
    if (save) {
        if (valid)
            valid = guarded_store(save, packet);
        join_wipe(save, sizeof(*save));
    }
#endif
    if (receive) {
        if (valid)
            result = join_configure(packet);

        /* Wipe even on a short read, before starting asynchronous association. */
        join_wipe(packet, sizeof(packet));
        if (result == 0)
            result = (!save || hokku_trial_io_ready()) ? wlan_sta_enable() : -1;
        console_enable();
    }
    join_reply(result == 0 ? "JOIN ACCEPTED\n" : "JOIN FAILED\n");
    return result == 0 ? 0 : -1;
}

int hokku_trial_join(void)
{
    return join_console(NULL);
}

#if HOKKU_GUARDED
int hokku_guarded_save(const char *url)
{
    size_t n = 0;
    while (url && n < GUARD_URL && url[n])
        ++n;
    if (!n || n == GUARD_URL || !hokku_trial_url_valid(url)) {
        join_reply("JOIN FAILED\n");
        return -1;
    }
    guarded_record_t record = { .magic = GUARD_MAGIC, .version = GUARD_VERSION, .url_len = (uint8_t)n };
    memcpy(record.url, url, n);
    return join_console(&record);
}
#endif

int hokku_trial_online(void)
{
    struct netif *nif = g_wlan_netif;
    /* A cached lease without a live link is not an online station. */
    return hokku_trial_io_ready() && nif && NETIF_IS_AVAILABLE(nif) && dhcp_supplied_address(nif);
}
#endif
