/* Guarded provisioning and a subsequent console-free boot. The shared flash
 * mock ends below the F13 config area; model only the allowed sector here. */
#include <stdio.h>
#include <string.h>
#include "console/console.h"
#include "common/framework/net_ctrl.h"
#include "image/flash.h"
#include "lwip/dhcp.h"
#include "trial_fetch.h"
#include "trial_join.h"
#include "../../../common/all/frame_proto.c"

#define URL "http://192.168.1.1/hokku/screen/"
#define OTHER "http://192.168.1.2/hokku/screen/"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)
static int failures;
static struct netif station;
static uint8_t sector[4096], wire[102];
static int ready, reads, erases, writes, unexpected_output;
static enum { OK, SHORT_PACKET, LOST_INPUT, BAD_BLOCK, ERASE_FAIL, LOST_ERASE,
              WRITE_FAIL, LOST_WRITE, SHORT_READ, BAD_READ, LOST_READ, LOST_CONFIG } fault;

int hokku_trial_io_ready(void) { return ready; }
#define NETIF_IS_AVAILABLE(nif) NET_IS_IP4_VALID(nif)
#define dhcp_supplied_address(nif) NET_IS_IP4_VALID(nif)

/* The URL parser itself is covered by the fetch tests. Both URLs are valid
 * so a mutation from one to the other must be caught by the record CRC. */
int hokku_trial_url_valid(const char *url)
{
    return !strcmp(url, URL) || !strcmp(url, OTHER);
}

static int transcript_is(const char *text)
{
    return !unexpected_output && _mock_console_written_len == strlen(text) &&
           !memcmp(_mock_console_written, text, _mock_console_written_len);
}

static int32_t receive_packet(UART_ID uart, uint8_t *buf, int32_t size, uint32_t timeout)
{
    ++_mock_uart_polls;
    CHECK(ready && uart == console_get_uart_id() && size == sizeof(wire));
    CHECK(timeout == FRAME_PROTO_RX_TIMEOUT_MS && _mock_console_disable_called == 1 &&
          !_mock_console_enable_called && transcript_is("JOIN READY\n"));
    if (fault == LOST_INPUT)
        ready = 0;
    if (fault == SHORT_PACKET)
        --size;
    memcpy(buf, wire, size);
    return size;
}

static int32_t flash_get_erase_block(uint32_t dev, uint32_t addr, uint32_t size)
{
    CHECK(ready && !dev && addr == 0x500000 && size == sizeof(sector));
    return fault == BAD_BLOCK ? -1 : 4096;
}

static int flash_erase(uint32_t dev, uint32_t addr, uint32_t size)
{
    CHECK(ready && !dev && addr == 0x500000 && size == sizeof(sector));
    CHECK(_mock_uart_polls == 1 && !_mock_console_enable_called && !_mock_wlan_call_count);
    ++erases;
    if (fault == ERASE_FAIL)
        return -1;
    memset(sector, 0xff, sizeof(sector));
    if (fault == LOST_ERASE)
        ready = 0;
    return 0;
}

static uint32_t flash_write(uint32_t dev, uint32_t addr, const void *buf, uint32_t size)
{
    CHECK(ready && !dev && addr == 0x500000 && size <= sizeof(sector));
    CHECK(erases == 1 && !_mock_wlan_call_count && !_mock_console_enable_called);
    ++writes;
    if (fault == LOST_WRITE)
        ready = 0;
    if (fault == WRITE_FAIL)
        size /= 2;
    memcpy(sector, buf, size);
    return size;
}

static uint32_t read_sector(uint32_t dev, uint32_t addr, void *buf, uint32_t size)
{
    CHECK(ready && !dev && addr == 0x500000 && size <= sizeof(sector));
    CHECK(!_mock_wlan_call_count);
    ++reads;
    if (fault == SHORT_READ)
        --size;
    memcpy(buf, sector, size);
    if (fault == BAD_READ)
        ((uint8_t *)buf)[size - 1] ^= 1;
    if (fault == LOST_READ)
        ready = 0;
    return size;
}

static int configure(uint8_t *ssid, uint8_t len, uint8_t *psk, uint32_t flags)
{
    CHECK(ready && (!writes || reads == 1));
    CHECK(len == 32 && !memcmp(ssid, wire + 2, 32) && !memcmp(psk, wire + 34, 64));
    if (fault == LOST_CONFIG)
        ready = 0;
    return wlan_sta_config(ssid, len, psk, flags);
}

#define flash_read read_sector
#define HAL_UART_Receive_Poll receive_packet
#define wlan_sta_config configure
#define printf(...) (++unexpected_output)
#define puts(...) (++unexpected_output)
#include "../../trial_join.c"
#undef puts
#undef printf
#undef wlan_sta_config
#undef HAL_UART_Receive_Poll
#undef flash_read

static void seal_packet(void)
{
    uint32_t crc = frame_proto_crc32(0, wire, 98);
    for (unsigned i = 0; i < 4; ++i)
        wire[98 + i] = (uint8_t)(crc >> (8 * i));
}

/* Keep only flash contents between runs. */
static void reset(void)
{
    fault = OK;
    ready = 1;
    g_wlan_netif = &station;
    reads = writes = erases = unexpected_output = 0;
    _mock_console_written_len = _mock_uart_polls = 0;
    _mock_console_enable_called = _mock_console_disable_called = 0;
    _mock_wlan_call_count = _mock_wlan_sta_config_result = _mock_wlan_sta_enable_result = 0;
    memset(_mock_wlan_config_ssid, 0, sizeof(_mock_wlan_config_ssid));
    wire[0] = 32;
    wire[1] = 63;
    memset(wire + 2, 'S', 32);
    memset(wire + 34, 'P', 63);
    wire[97] = 0;
    seal_packet();
}

static void rejected_save(const char *url, int received, int erased, int written)
{
    CHECK(hokku_guarded_save(url) == -1 && !_mock_wlan_call_count);
    CHECK(erases == erased && writes == written && _mock_uart_polls == received);
    CHECK(_mock_console_enable_called == received && _mock_console_disable_called == received);
    CHECK(transcript_is(received ? "JOIN READY\nJOIN FAILED\n" : "JOIN FAILED\n"));
}

static void rejected_load(void)
{
    char url[64] = URL;
    CHECK(hokku_guarded_load(url) == -1 && !url[0] && !_mock_wlan_call_count);
    CHECK(!writes && !erases && !_mock_uart_polls && transcript_is(""));
}

static void reject_resealed(guarded_record_t record)
{
    reset();
    record.crc = guarded_crc(&record);
    memcpy(sector, &record, sizeof(record));
    rejected_load();
}

int main(void)
{
    char url[64];
    reset();
    memset(sector, 0xff, sizeof(sector));
    rejected_load();
    reset();
    CHECK(hokku_trial_join() == 0 && !erases && !writes && !reads);
    CHECK(transcript_is("JOIN READY\nJOIN ACCEPTED\n"));
    reset();
    rejected_load();

    reset();
    rejected_save(NULL, 0, 0, 0);
    reset();
    rejected_save("http://example.org/hokku/screen/", 0, 0, 0);
    reset();
    memset(url, 'x', sizeof(url));
    rejected_save(url, 0, 0, 0);
    reset();
    ready = 0;
    rejected_save(URL, 0, 0, 0);
    reset();
    wire[101] ^= 1;
    rejected_save(URL, 1, 0, 0);
    reset();
    wire[1] = 64;
    seal_packet();
    rejected_save(URL, 1, 0, 0);

    for (int i = SHORT_PACKET; i <= LOST_READ; ++i) {
        reset();
        fault = i;
        rejected_save(URL, 1, i >= ERASE_FAIL, i >= WRITE_FAIL);
        CHECK(reads == (i >= SHORT_READ));
        if (i == WRITE_FAIL) {
            reset();
            rejected_load();  /* interrupted write cannot be used after reboot */
        }
    }
    reset();
    fault = LOST_CONFIG;
    CHECK(hokku_guarded_save(URL) == -1 && _mock_wlan_call_count == 2 &&
          transcript_is("JOIN READY\nJOIN FAILED\n"));
    reset();
    _mock_wlan_sta_enable_result = -1;
    CHECK(hokku_guarded_save(URL) == -1 && transcript_is("JOIN READY\nJOIN FAILED\n"));

    reset();
    CHECK(hokku_guarded_save(URL) == 0 && erases == 1 && writes == 1 && reads == 1);
    CHECK(_mock_console_enable_called == 1 && transcript_is("JOIN READY\nJOIN ACCEPTED\n"));
    reset();
    CHECK(hokku_guarded_load(url) == 0 && !strcmp(url, URL) && reads == 1 && !erases && !writes);
    CHECK(!_mock_uart_polls && !_mock_console_disable_called && !_mock_console_enable_called && transcript_is(""));
    CHECK(_mock_wlan_call_count == 3 && _mock_wlan_calls[0] == MOCK_WLAN_DISABLE &&
          _mock_wlan_calls[1] == MOCK_WLAN_CONFIG && _mock_wlan_calls[2] == MOCK_WLAN_ENABLE);
    reset();
    ready = 0;
    rejected_load();
    CHECK(!reads);
    reset();
    fault = LOST_READ;
    rejected_load();
    reset();
    _mock_wlan_sta_enable_result = -1;
    CHECK(hokku_guarded_load(url) == -1 && !url[0] && !writes && !erases && transcript_is(""));

    guarded_record_t saved, bad;
    memcpy(&saved, sector, sizeof(saved));
    reset();
    bad = saved;
    memcpy(bad.url, OTHER, sizeof(OTHER));
    memcpy(sector, &bad, sizeof(bad));
    rejected_load();
    reset();
    bad = saved;
    bad.fields[JOIN_PSK] ^= 1;
    memcpy(sector, &bad, sizeof(bad));
    rejected_load();
    bad = saved;
    ++bad.version;
    reject_resealed(bad);
    bad = saved;
    bad.fields[0] = 33;
    reject_resealed(bad);
    bad = saved;
    bad.fields[JOIN_PSK + 63] = 'P';
    reject_resealed(bad);
    bad = saved;
    bad.url[7] = '8';
    reject_resealed(bad);
    bad = saved;
    bad.url[63] = 'x';
    reject_resealed(bad);
    bad = saved;
    memset(bad.url, 'x', sizeof(bad.url));
    bad.url_len = 64;
    reject_resealed(bad);
    return failures ? 1 : 0;
}
