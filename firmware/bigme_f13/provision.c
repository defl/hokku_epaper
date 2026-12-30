#if HOKKU_BIGME_F13 && !HOKKU_TRIAL
#include "provision.h"

#include <string.h>
#include "board.h"
#include "common/framework/sysinfo.h"
#include "console/console.h"
#include "driver/chip/hal_uart.h"
#include "image/fdcm.h"
#include "image/flash.h"
#include "hokku_config.h"
#include "f13_url.h"
#include "join_record.h"
#include "rescue.h"

#if HOKKU_CFG_ADDR != 0x504000U || PRJCONF_SYSINFO_ADDR != 0x503000U || HOKKU_STATE_ADDR != 0x501000U
#error "F13 migration requires dedicated config and sysinfo sectors outside F13J and both state sectors"
#endif

/* The guarded return tool compares these on-flash fields before restoring
 * credentials. Production SDK layout, not the reduced host test fixture. */
#if defined(__CONFIG_CPU_CM4F)
_Static_assert(sizeof(struct sysinfo) == 236 &&
               offsetof(struct sysinfo, wlan_mode) == 11 &&
               offsetof(struct sysinfo, wlan_sta_param) == 12 &&
               offsetof(struct sysinfo, wlan_sta_param.ssid_len) == 44 &&
               offsetof(struct sysinfo, wlan_sta_param.psk) == 45 &&
               sizeof(((struct sysinfo *)0)->wlan_sta_param.psk) == 65,
               "update guarded return checks for changed SDK sysinfo");
#endif
/* One byte in the next NOR page, outside the 1.2.5 record and its checksum.
 * Each transition programs just one bit. No erase of this sector, ever.
 * STARTED owns an initially empty destination until both readbacks succeed:
 * ROM FDCM writes the bitmap BEFORE the payload; even a record with valid
 * config magic and version may be torn. A later config loss must NOT reimport
 * old credentials. SKIPPED is the branch for pre-existing production data. */
#define MIGRATION_ADDR (GUARD_ADDR + 0x100U)
enum { FRESH = 0xff, STARTED = 0xfe, SKIPPED = 0xfd, COMMITTED = 0xfc,
       RETIRING = 0xf8, RETIRED = 0xf0 };

int f13_url_valid(const char *url)
{
    return url && strlen(url) < HOKKU_URL_MAX && f13_screen_url(url, 1);
}

static int mark(uint8_t from, uint8_t to)
{
    uint8_t byte;
    return flash_read(0, MIGRATION_ADDR, &byte, 1) == 1 && byte == from &&
           flash_write(0, MIGRATION_ADDR, &to, 1) == 1 &&
           flash_read(0, MIGRATION_ADDR, &byte, 1) == 1 && byte == to ? 0 : -1;
}

/* Only explicit replacement authorizes retiring the old credential bytes.
 * RETIRING is durable first, so even an interrupted zeroing can be resumed. */
static int retire_fields(void)
{
    /* A partially retired record no longer has a valid CRC. Its untouched
     * header must still identify a guarded record, not an unrelated sector. */
    guarded_record_t check;
    uint32_t addr = GUARD_ADDR + offsetof(guarded_record_t, fields);
    uint8_t zeros[JOIN_CRC] = {0};
    int ok = flash_read(0, GUARD_ADDR, &check, sizeof(check)) == sizeof(check) &&
             guarded_header_valid(&check) && f13_screen_url(check.url, 0) &&
             flash_write(0, addr, zeros, sizeof(zeros)) == sizeof(zeros) &&
             flash_read(0, addr, check.fields, sizeof(check.fields)) == sizeof(check.fields) &&
             !memcmp(check.fields, zeros, sizeof(zeros));
    join_wipe(&check, sizeof(check));
    return ok ? mark(RETIRING, RETIRED) : -1;
}

static int retire_legacy(void)
{
    uint8_t stage;
    if (flash_read(0, MIGRATION_ADDR, &stage, 1) != 1)
        return -1;
    if (stage == FRESH || stage == RETIRED)
        return 0;
    if (stage == SKIPPED && mark(SKIPPED, COMMITTED) != 0)
        return -1;
    if (stage != RETIRING && mark(COMMITTED, RETIRING) != 0)
        return -1;
    return retire_fields();
}

/* Read through a separate handle: compare what the next boot will load,
 * not the SDK singleton we just modified. */
static int persisted(uint32_t addr, const void *want, uint16_t size)
{
    union { struct sysinfo si; hokku_config_t cfg; } check;
    fdcm_handle_t *h = fdcm_open(0, addr, GUARD_SECTOR);
    if (!h)
        return 0;
    int ok = fdcm_read(h, &check, size) == size && !memcmp(&check, want, size);
    join_wipe(&check, size);
    fdcm_close(h);
    return ok;
}

static int persist(struct sysinfo *si, const uint8_t *fields, const char *url)
{
    hokku_config_t *cfg = hokku_config_get();
    struct sysinfo_wlan_sta_param old = si->wlan_sta_param;
    enum wlan_mode mode = si->wlan_mode;
    char old_url[HOKKU_URL_MAX];
    memcpy(old_url, cfg->server_url, sizeof(old_url));

    si->wlan_mode = WLAN_MODE_STA;
    si->wlan_sta_param.ssid_len = fields[0];
    memcpy(si->wlan_sta_param.ssid, fields + JOIN_SSID, sizeof(si->wlan_sta_param.ssid));
    memset(si->wlan_sta_param.psk, 0, sizeof(si->wlan_sta_param.psk));
    memcpy(si->wlan_sta_param.psk, fields + JOIN_PSK, fields[1]);
    memset(cfg->server_url, 0, sizeof(cfg->server_url));
    memcpy(cfg->server_url, url, strlen(url));

    int ok = sysinfo_save() == 0 && persisted(PRJCONF_SYSINFO_ADDR, si, sizeof(*si)) &&
             hokku_config_save() == 0 && persisted(HOKKU_CFG_ADDR, cfg, sizeof(*cfg));
    if (!ok) {
        /* Never reconnect from unverified RAM. A failed explicit replacement
         * can have changed flash; only the migration has a durable redo source. */
        si->wlan_sta_param = old;
        si->wlan_mode = mode;
        memcpy(cfg->server_url, old_url, sizeof(old_url));
    }
    join_wipe(&old, sizeof(old));
    return ok ? 0 : -1;
}

/* fdcm_read cannot distinguish a read error from an empty store. Require
 * positive evidence that the entire dedicated destination is blank. */
static int config_blank(void)
{
    uint8_t buf[256];
    for (unsigned offset = 0; offset < GUARD_SECTOR; offset += sizeof(buf)) {
        if (flash_read(0, HOKKU_CFG_ADDR + offset, buf, sizeof(buf)) != sizeof(buf))
            return -1;
        for (unsigned i = 0; i < sizeof(buf); ++i)
            if (buf[i] != 0xff)
                return 0;
    }
    return 1;
}

static int migrate(struct sysinfo *si, uint8_t stage, guarded_record_t *record)
{
    if (flash_read(0, GUARD_ADDR, record, sizeof(*record)) != sizeof(*record))
        return -1;
    if (!guarded_record_valid(record) || !f13_screen_url(record->url, 0))
        return stage == FRESH ? 0 : -1;

    int blank = config_blank();
    if (blank < 0)
        return -1;
    if (stage == FRESH) {
        if (!blank || (si->wlan_sta_param.ssid_len && si->wlan_sta_param.ssid_len <= SYSINFO_SSID_LEN_MAX))
            return mark(FRESH, SKIPPED);
        if (mark(FRESH, STARTED) != 0)
            return -1;
    } else if (!blank) {
        /* This was blank at STARTED. Discard an incomplete ROM FDCM write
         * before the shared loader can use an unterminated string. */
        if (flash_get_erase_block(0, HOKKU_CFG_ADDR, GUARD_SECTOR) != GUARD_SECTOR ||
            flash_erase(0, HOKKU_CFG_ADDR, GUARD_SECTOR) != 0 || config_blank() != 1)
            return -1;
    }
    /* FDCM can point at a partially programmed record whose leading
     * wlan_mode is intact. Rebuild all defaults on a migration retry. */
    if ((stage == STARTED || si->wlan_mode != WLAN_MODE_STA) && sysinfo_default() != 0)
        return -1;
    hokku_config_load();
    if (persist(si, record->fields, record->url) != 0)
        return -1;
    return mark(STARTED, COMMITTED);
}

static int f13_provision_prepare(void)
{
    struct sysinfo *si = sysinfo_get();
    uint8_t stage;
    if (!si || flash_read(0, MIGRATION_ADDR, &stage, 1) != 1)
        return -1;
    if (stage == FRESH || stage == STARTED) {
        guarded_record_t record;
        int result = migrate(si, stage, &record);
        join_wipe(&record, sizeof(record));
        if (result != 0)
            return -1;
    } else if (stage == RETIRING) {
        if (retire_fields() != 0)
            return -1;
    } else if (stage != SKIPPED && stage != COMMITTED && stage != RETIRED) {
        return -1;
    }

    /* Do not pass a torn SDK station record to wlan_sta_config. Leave the
     * device unassociated and available for explicit provisioning. */
    struct sysinfo_wlan_sta_param *sta = &si->wlan_sta_param;
    if (sta->ssid_len && (sta->ssid_len > sizeof(sta->ssid) || memchr(sta->ssid, 0, sta->ssid_len) ||
                          memchr(sta->psk, 0, 8) || !memchr(sta->psk, 0, 64)))
        join_wipe(sta, sizeof(*sta));
    return 0;
}

/* The SDK ignores sysinfo_init's return value and immediately consumes
 * wlan_mode. A failed import must not fall through to net_sys_start. */
extern int __real_sysinfo_init(void);
static int prepared;

int __wrap_sysinfo_init(void)
{
    prepared = 0;
    if (__real_sysinfo_init() != 0 || f13_provision_prepare() != 0 ||
        sysinfo_get()->wlan_mode != WLAN_MODE_STA)
        hokku_rescue_enter_brom();
    prepared = 1;
    return 0;
}

int f13_provision_ready(void)
{
    return prepared;
}

static void provision_reply(const char *text)
{
    console_write((uint8_t *)text, (int32_t)strlen(text));
}

int f13_provision_receive(const char *args)
{
    struct sysinfo *si = sysinfo_get();
    int ok = 0;
    if (si && f13_url_valid(args)) {
        uint8_t packet[JOIN_BYTES];
        UART_ID uart = console_get_uart_id();
        console_disable();
        provision_reply("PROVISION READY\n");
        int32_t n = HAL_UART_Receive_Poll(uart, packet, sizeof(packet), FRAME_PROTO_RX_TIMEOUT_MS);
        ok = n == JOIN_BYTES && join_packet_valid(packet) && persist(si, packet, args) == 0;
        join_wipe(packet, sizeof(packet));
        if (ok)
            ok = retire_legacy() == 0;
        console_enable();
    }
    provision_reply(ok ? "PROVISION ACCEPTED\n" : "PROVISION FAILED\n");
    return ok ? 0 : -1;
}
#endif
