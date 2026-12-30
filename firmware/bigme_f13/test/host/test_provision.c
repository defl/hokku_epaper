/* Real F13 migration, binary receiver and shared config against three private
 * flash regions. The two 0x501000 state sectors aren't even mapped here. */
#include <stdio.h>
#include <setjmp.h>
#include <string.h>
#include "board.h"
#include "console/console.h"
#include "common/framework/sysinfo.h"
#include "image/fdcm.h"
#include "image/flash.h"
#include "hokku_config.h"
#include "../../../common/all/frame_proto.c"
#include "../../../common/all/screen_ident.c"

#define OLD "http://192.168.42.1:8080/hokku/screen/"
#define NEW "http://frame.home.arpa:8080/hokku/screen/"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)
static int failures, cfg_writes, sys_writes, erases, raw_writes, unexpected_output;
static uint8_t legacy[4096], config[4096], packet[102];
static struct sysinfo saved;
static enum { OK, SOURCE_READ, CONFIG_READ, START_WRITE, SYS_WRITE, SYS_VERIFY, CFG_WRITE,
              CFG_VERIFY, COMMIT_WRITE, ERASE, SHORT_PACKET, RETIRE_WRITE } fault;

static uint32_t read_private(uint32_t dev, uint32_t addr, void *buf, uint32_t n)
{
    CHECK(!dev && n <= 4096);
    if (addr >= 0x500000 && addr + n <= 0x501000) {
        if (fault == SOURCE_READ && addr == 0x500000)
            return 0;
        memcpy(buf, legacy + (addr - 0x500000), n);
    } else if (addr >= 0x504000 && addr + n <= 0x505000) {
        if (fault == CONFIG_READ)
            return 0;
        memcpy(buf, config + (addr - 0x504000), n);
    } else {
        CHECK(0);
        return 0;
    }
    return n;
}

static uint32_t flash_write(uint32_t dev, uint32_t addr, const void *buf, uint32_t n)
{
    const uint8_t *bytes = buf;
    ++raw_writes;
    CHECK(!dev && ((addr == 0x500100 && n == 1) || (addr == 0x500000 + 70 && n == 98)));
    if ((fault == START_WRITE && !sys_writes) || (fault == COMMIT_WRITE && cfg_writes))
        return 0;
    if (fault == RETIRE_WRITE && n == 98)
        n /= 2;
    for (unsigned i = 0; i < n; ++i) {
        uint8_t *p = &legacy[addr - 0x500000 + i];
        CHECK((*p & bytes[i]) == bytes[i]);
        *p &= bytes[i];
    }
    return n;
}

static int32_t flash_get_erase_block(uint32_t dev, uint32_t addr, uint32_t n)
{
    CHECK(!dev && addr == 0x504000 && n == sizeof(config));
    return 4096;
}

static int flash_erase(uint32_t dev, uint32_t addr, uint32_t n)
{
    CHECK(!dev && addr == 0x504000 && n == sizeof(config));
    ++erases;
    memset(config, 0xff, fault == ERASE ? 12 : sizeof(config));
    return fault == ERASE ? -1 : 0;
}

static fdcm_handle_t *open_private(uint32_t dev, uint32_t addr, uint32_t size)
{
    static fdcm_handle_t cfg = {0, 0x504000, 4096}, si = {0, 0x503000, 4096};
    CHECK(!dev && size == 4096 && (addr == cfg.addr || addr == si.addr));
    return addr == cfg.addr ? &cfg : &si;
}

static uint32_t read_fdcm(fdcm_handle_t *h, void *dest, uint16_t size)
{
    if (h->addr == 0x503000) {
        CHECK(size == sizeof(saved));
        memcpy(dest, &saved, size);
        if (fault == SYS_VERIFY)
            ((struct sysinfo *)dest)->wlan_sta_param.psk[0] ^= 1;
    } else {
        CHECK(h->addr == 0x504000 && size == sizeof(hokku_config_t));
        if (config[0] == 0xff)
            return 0;
        memcpy(dest, config, size);
        if (fault == CFG_VERIFY)
            ((hokku_config_t *)dest)->server_url[7] ^= 1;
    }
    return size;
}

static uint32_t write_fdcm(fdcm_handle_t *h, const void *data, uint16_t size)
{
    CHECK(h->addr == 0x504000 && size == sizeof(hokku_config_t));
    ++cfg_writes;
    if (fault == CFG_WRITE)
        size = 16; /* magic and version present, but even the URL is torn */
    memcpy(config, data, size);
    return size;
}

static int save_station(void)
{
    ++sys_writes;
    saved = *sysinfo_get();
    if (fault == SYS_WRITE) {
        memset(saved.wlan_sta_param.psk, 0xff, sizeof(saved.wlan_sta_param.psk));
        return -1;
    }
    return 0;
}

static int sysinfo_default(void)
{
    memset(sysinfo_get(), 0, sizeof(saved));
    sysinfo_get()->mac_addr[3] = 17; /* re-derived from the same chip */
    return save_station();
}

static int transcript_is(const char *text)
{
    return !unexpected_output && _mock_console_written_len == strlen(text) &&
           !memcmp(_mock_console_written, text, _mock_console_written_len);
}

static int32_t receive(UART_ID uart, uint8_t *data, int32_t n, uint32_t ms)
{
    CHECK(uart == console_get_uart_id() && n == sizeof(packet) && ms == FRAME_PROTO_RX_TIMEOUT_MS);
    CHECK(_mock_console_disable_called == 1 && !_mock_console_enable_called && transcript_is("PROVISION READY\n"));
    ++_mock_uart_polls;
    if (fault == SHORT_PACKET)
        --n;
    memcpy(data, packet, n);
    return n;
}

#define flash_read read_private
#define fdcm_open open_private
#define fdcm_write write_fdcm
#define fdcm_read read_fdcm
#define sysinfo_save save_station
#define HAL_UART_Receive_Poll receive
#include "../../../common/xr872/hokku_config.c"
#define printf(...) (++unexpected_output)
#define puts(...) (++unexpected_output)
#include "../../provision.c"
#undef puts
#undef printf

static void checksum(uint8_t *data, unsigned count)
{
    uint32_t crc = frame_proto_crc32(0, data, count);
    for (unsigned i = 0; i < 4; ++i)
        data[count + i] = (uint8_t)(crc >> (8 * i));
}

/* Lose RAM and handles, not flash, between boots. */
static void reboot(void)
{
    fault = OK;
    cfg_writes = sys_writes = erases = raw_writes = unexpected_output = 0;
    _mock_console_written_len = _mock_console_disable_called = _mock_console_enable_called = _mock_uart_polls = 0;
    _mock_sysinfo_get_null = 0;
    _mock_sysinfo_state = saved;
    g_cfg_fdcm = NULL;
    memset(&g_cfg, 0, sizeof(g_cfg));
}

/* Build a 1.2.5 image independently of the reader's struct, including the
 * 32-byte, non-NUL-terminated SSID and the largest accepted passphrase. */
static void setup(void)
{
    memset(config, 0xff, sizeof(config));
    memset(&saved, 0, sizeof(saved));
    saved.mac_addr[3] = 17;
    memset(legacy, 0xff, sizeof(legacy));
    memset(legacy, 0, 172);
    memcpy(legacy, "F13J", 4);
    legacy[4] = 1;
    legacy[5] = strlen(OLD);
    memcpy(legacy + 6, OLD, strlen(OLD));
    legacy[70] = 32;
    legacy[71] = 63;
    memset(legacy + 72, 'A', 32);
    memset(legacy + 104, 'B', 63);
    checksum(legacy, 168);
    memset(packet, 0, sizeof(packet));
    packet[0] = 3;
    packet[1] = 8;
    memcpy(packet + 2, "X Y", 3);
    memcpy(packet + 34, "a b c d!", 8);
    checksum(packet, 98);
    reboot();
}

static void check_migrated(void)
{
    CHECK(f13_provision_prepare() == 0);
    hokku_config_load();
    const struct sysinfo_wlan_sta_param *sta = &sysinfo_get()->wlan_sta_param;
    CHECK(sta->ssid_len == 32 && !memcmp(sta->ssid, legacy + 72, 32));
    CHECK(!memcmp(sta->psk, legacy + 104, 64) && !sta->psk[64] && saved.mac_addr[3] == 17);
    CHECK(!strcmp(hokku_config_get()->server_url, OLD) && hokku_config_get()->use_dhcp);
    CHECK(!memcmp(sysinfo_get(), &saved, sizeof(saved)) && transcript_is("") && !_mock_uart_polls);
}

static jmp_buf rescue;
static int sdk_error;
int __real_sysinfo_init(void) { return sdk_error; }
void hokku_rescue_enter_brom(void) { longjmp(rescue, 1); }

static void test_sdk_handoff(void)
{
    setup();
    sdk_error = 1;
    if (!setjmp(rescue)) {
        __wrap_sysinfo_init();
        CHECK(0);
    }
    CHECK(!f13_provision_ready() && !sys_writes && !cfg_writes);
    sdk_error = 0;
    fault = SYS_WRITE;
    if (!setjmp(rescue)) {
        __wrap_sysinfo_init();
        CHECK(0);
    }
    CHECK(!f13_provision_ready() && legacy[0x100] == STARTED);
    /* A torn record can have valid mode and a damaged tail. The SDK loads
     * it without a CRC; replay from clean defaults before starting WLAN. */
    reboot();
    CHECK(__wrap_sysinfo_init() == 0 && f13_provision_ready());
    CHECK(sys_writes == 2 && saved.mac_addr[3] == 17);
    CHECK(legacy[0x100] == COMMITTED && !memcmp(saved.wlan_sta_param.psk, legacy + 104, 64));
    saved.wlan_mode = WLAN_MODE_HOSTAP;
    reboot();
    if (!setjmp(rescue)) {
        __wrap_sysinfo_init();
        CHECK(0);
    }
    CHECK(!f13_provision_ready() && !sys_writes && !cfg_writes);
}

static void test_interrupted_migration(void)
{
    for (int f = SOURCE_READ; f <= COMMIT_WRITE; ++f) {
        setup();
        uint8_t original[172];
        memcpy(original, legacy, sizeof(original));
        fault = f;
        CHECK(f13_provision_prepare() == -1);
        CHECK(!memcmp(original, legacy, sizeof(original)) && transcript_is(""));
        reboot();
        if (f == CFG_WRITE) {
            fault = ERASE;
            CHECK(f13_provision_prepare() == -1 && erases == 1);
            reboot();
        }
        check_migrated();
        CHECK(!memcmp(original, legacy, sizeof(original)));
        reboot();
        check_migrated();
        CHECK(!sys_writes && !cfg_writes && !raw_writes && !erases);
    }
}

static void test_priority(void)
{
    setup();
    saved.wlan_sta_param.ssid_len = packet[0];
    memcpy(saved.wlan_sta_param.ssid, packet + 2, 32);
    memcpy(saved.wlan_sta_param.psk, packet + 34, 64);
    reboot();
    CHECK(f13_provision_prepare() == 0 && !sys_writes && !cfg_writes && !erases);
    CHECK(sysinfo_get()->wlan_sta_param.ssid_len == 3);
    setup();
    config[4095] = 0; /* not proven blank, even though no FDCM record can be read */
    CHECK(f13_provision_prepare() == 0 && !sys_writes && !cfg_writes && !erases);
    setup();
    hokku_config_load();
    strcpy(hokku_config_get()->server_url, NEW);
    CHECK(hokku_config_save() == 0);
    reboot();
    CHECK(f13_provision_prepare() == 0 && !sys_writes && !cfg_writes && !erases);
    hokku_config_load();
    CHECK(!strcmp(hokku_config_get()->server_url, NEW));
    setup();
    check_migrated();
    strcpy(hokku_config_get()->server_url, NEW);
    CHECK(hokku_config_save() == 0);
    saved.wlan_sta_param.ssid[1] = 'Z';
    reboot();
    CHECK(f13_provision_prepare() == 0 && !sys_writes && !cfg_writes && !erases);
    hokku_config_load();
    CHECK(!strcmp(hokku_config_get()->server_url, NEW) && sysinfo_get()->wlan_sta_param.ssid[1] == 'Z');
    memset(config, 0xff, sizeof(config));
    memset(&saved, 0, sizeof(saved));
    reboot();
    CHECK(f13_provision_prepare() == 0 && !sys_writes && !cfg_writes && !saved.wlan_sta_param.ssid_len);
}

static void test_invalid_source(void)
{
    for (int i = 0; i < 7; ++i) {
        setup();
        switch (i) {
        case 0: memset(legacy, 0xff, 172); break;
        case 1: legacy[104] ^= 1; break;
        case 2: legacy[0] = 'X'; break;
        case 3: legacy[4] = 2; break;
        case 4: legacy[167] = 'P'; break;
        case 5: legacy[5] = 64; break;
        case 6: legacy[13] = '8'; break;
        }
        if (i >= 2)
            checksum(legacy, 168);
        CHECK(f13_provision_prepare() == 0 && !sys_writes && !cfg_writes && !erases && !raw_writes);
    }
    setup();
    legacy[0x100] = 0x55;
    CHECK(f13_provision_prepare() == -1 && !sys_writes && !cfg_writes && !erases && !raw_writes);
    setup();
    memset(legacy, 0, 172);
    legacy[0x100] = 0xf8;
    CHECK(f13_provision_prepare() == -1 && !raw_writes);
    setup();
    memset(legacy, 0xff, sizeof(legacy));
    memset(saved.wlan_sta_param.psk, 0xff, sizeof(saved.wlan_sta_param.psk));
    saved.wlan_sta_param.ssid_len = 3;
    memcpy(saved.wlan_sta_param.ssid, "aaa", 3);
    reboot();
    CHECK(f13_provision_prepare() == 0 && sysinfo_get()->wlan_sta_param.ssid_len == 0 && !sys_writes);
    setup();
    fault = CFG_WRITE;
    CHECK(f13_provision_prepare() == -1);
    reboot();
    legacy[104] ^= 1;
    CHECK(f13_provision_prepare() == -1 && !sys_writes && !cfg_writes && !erases && !raw_writes);
}

static void test_receive(void)
{
    const char *bad[] = { NULL, "", "https://a.local/hokku/screen/", "http://user:a@b.local/hokku/screen/",
        "http://bad-.local/hokku/screen/", "http://a..local/hokku/screen/", "http://a.local:65536/hokku/screen/",
        "http://a.local:01/hokku/screen/", "http://10.0.00.1/hokku/screen/", "http://8.8.8.8/hokku/screen/",
        "http://127.1/hokku/screen/", NEW "?token=private", NEW "\nstatus" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        setup();
        CHECK(f13_provision_receive(bad[i]) == -1 && !_mock_uart_polls && !sys_writes && !cfg_writes);
        CHECK(transcript_is("PROVISION FAILED\n"));
    }
    CHECK(f13_url_valid("http://a.local/hokku/screen/") && f13_url_valid("http://server-2.Example:65535/hokku/screen/"));
    for (int i = 0; i < 7; ++i) {
        setup();
        check_migrated();
        reboot();
        hokku_config_load();
        switch (i) {
        case 0: fault = SHORT_PACKET; break;
        case 1: packet[101] ^= 1; break;
        case 2: packet[33] = 'X'; checksum(packet, 98); break;
        case 3: fault = SYS_WRITE; break;
        case 4: fault = SYS_VERIFY; break;
        case 5: fault = CFG_WRITE; break;
        case 6: fault = CFG_VERIFY; break;
        }
        CHECK(f13_provision_receive(NEW) == -1 && transcript_is("PROVISION READY\nPROVISION FAILED\n"));
        CHECK(_mock_console_enable_called == 1 && _mock_uart_polls == 1 && !raw_writes);
        CHECK(sysinfo_get()->wlan_sta_param.ssid_len == 32 && !strcmp(hokku_config_get()->server_url, OLD));
        if (i < 3)
            CHECK(!sys_writes && !cfg_writes);
    }
    for (int interrupted = 0; interrupted <= 1; ++interrupted) {
        setup();
        check_migrated();
        hokku_config_get()->power_mode = HOKKU_PWR_AWAKE;
        if (interrupted)
            fault = RETIRE_WRITE;
        CHECK(f13_provision_receive(NEW) == -interrupted);
        CHECK(_mock_console_enable_called == 1 && _mock_uart_polls == 1);
        CHECK(transcript_is(interrupted ? "PROVISION READY\nPROVISION FAILED\n" : "PROVISION READY\nPROVISION ACCEPTED\n"));
        CHECK(!strcmp(hokku_config_get()->server_url, NEW) && sysinfo_get()->wlan_sta_param.ssid_len == 3);
        reboot();
        CHECK(f13_provision_prepare() == 0 && !sys_writes && !cfg_writes);
        hokku_config_load();
        CHECK(!strcmp(hokku_config_get()->server_url, NEW) && hokku_config_get()->power_mode == HOKKU_PWR_AWAKE);
        CHECK(!memcmp(saved.wlan_sta_param.ssid, packet + 2, 32) && !memcmp(saved.wlan_sta_param.psk, packet + 34, 64));
        for (unsigned i = 70; i < 168; ++i)
            CHECK(legacy[i] == 0);
    }
    setup();
    memset(legacy, 0xff, sizeof(legacy));
    CHECK(f13_provision_prepare() == 0);
    hokku_config_load();
    CHECK(f13_provision_receive(NEW) == 0 && !raw_writes && !erases);
    CHECK(transcript_is("PROVISION READY\nPROVISION ACCEPTED\n"));
}

int main(void)
{
    test_sdk_handoff();
    test_invalid_source();
    test_interrupted_migration();
    test_priority();
    test_receive();
    return failures ? 1 : 0;
}
