/* Single translation unit, like test_f13.c. Only substitute the input stream
 * and the observations missing from the shared XR872 mocks. */
#include <stdio.h>
#include <string.h>
#include "console/console.h"
#include "common/framework/net_ctrl.h"
#include "lwip/dhcp.h"
#include "trial_join.h"
#include "../../../common/all/frame_proto.c"

static int failures;
#define CHECK(cond, name) do { if (!(cond)) { printf("FAIL  %s\n", name); ++failures; } } while (0)

static struct netif station;
static int ready, link_up, leased, lose_guard, hostname_present;
static uint8_t wire[102];
static int32_t available;
static int unexpected_output;

int hokku_trial_io_ready(void) { return ready; }
#define NETIF_IS_AVAILABLE(nif) (NET_IS_IP4_VALID(nif) && link_up)
#define LWIP_NETIF_HOSTNAME 1
static void netif_set_hostname(struct netif *nif, const char *name)
{
    if (nif == &station)
        hostname_present = name != NULL;
}
static uint8_t dhcp_supplied_address(const struct netif *nif) { return nif == &station && leased; }

static int transcript_is(const char *text)
{
    return !unexpected_output && _mock_console_written_len == strlen(text) &&
           memcmp(_mock_console_written, text, _mock_console_written_len) == 0;
}

static int32_t receive_packet(UART_ID uart, uint8_t *buf, int32_t size, uint32_t timeout)
{
    ++_mock_uart_polls;
    CHECK(uart == console_get_uart_id() && size == sizeof(wire) && timeout && timeout != UINT32_MAX,
          "bounded poll for exactly one packet on the console UART");
    CHECK(_mock_console_disable_called == 1 && !_mock_console_enable_called &&
          transcript_is("JOIN READY\n"), "the console cannot echo input when the host starts sending");
    if (lose_guard)
        ready = 0;
    if (available > 0 && size >= available)
        memcpy(buf, wire, available);
    return available;
}

static int configure(uint8_t *ssid, uint8_t len, uint8_t *psk, uint32_t flags)
{
    CHECK(len == wire[0] && !memcmp(ssid, wire + 2, len), "SSID passed unmodified");
    CHECK(!memcmp(psk, wire + 34, wire[1] + 1), "passphrase including spaces and terminator preserved");
    CHECK(flags == WLAN_STA_CONF_FLAG_WPA3, "station supports mixed WPA2/WPA3");
    CHECK(!hostname_present, "DHCP must not advertise a hostname");
    return wlan_sta_config(ssid, len, psk, flags);
}

#define HAL_UART_Receive_Poll receive_packet
#define wlan_sta_config configure
#define printf(...) (++unexpected_output)
#define puts(...) (++unexpected_output)
#include "../../trial_join.c"
#undef puts
#undef printf
#undef wlan_sta_config
#undef HAL_UART_Receive_Poll

static void seal(void)
{
    uint32_t crc = frame_proto_crc32(0, wire, 98);
    for (unsigned i = 0; i < 4; ++i)
        wire[98 + i] = (uint8_t)(crc >> (8 * i));
}

static void prepare(unsigned ssid_len, unsigned psk_len)
{
    g_wlan_netif = &station;
    ready = hostname_present = 1;
    lose_guard = link_up = leased = _mock_net_ip4_valid = 0;
    _mock_console_enable_called = _mock_console_disable_called = 0;
    _mock_console_written_len = _mock_uart_polls = unexpected_output = 0;
    _mock_wlan_call_count = _mock_wlan_sta_enable_result = _mock_wlan_sta_config_result = 0;
    available = sizeof(wire);
    memset(wire, 0, sizeof(wire));
    wire[0] = ssid_len;
    wire[1] = psk_len;
    memset(wire + 2, 's', ssid_len);
    memset(wire + 34, 'p', psk_len);
    if (ssid_len > 1)
        wire[3] = ' ';
    wire[36] = ' ';
    seal();
}

static void invalid(const char *what)
{
    CHECK(hokku_trial_join() == -1 && !_mock_wlan_call_count, what);
    CHECK(transcript_is("JOIN READY\nJOIN FAILED\n"), "no packet contents on failure");
    CHECK(_mock_uart_polls == 1 && _mock_console_enable_called == 1, "restore console after failure");
}

int main(void)
{
    prepare(9, 11);
    ready = 0;
    CHECK(hokku_trial_join() == -1 && !_mock_console_disable_called && !_mock_uart_polls &&
          !_mock_wlan_call_count && transcript_is("JOIN FAILED\n"), "no collection before verified fallback");
    prepare(9, 11);
    lose_guard = 1;
    invalid("guard lost while receiving");
    prepare(9, 11);
    available = 40;
    invalid("partial passphrase");
    prepare(9, 11);
    available = -1;
    invalid("UART error");
    prepare(9, 11);
    wire[101] ^= 1;
    invalid("corrupt checksum");

    /* Mutations with a good CRC must still fail before touching the station. */
    prepare(0, 8);
    invalid("empty SSID");
    prepare(1, 7);
    invalid("short passphrase");
    prepare(1, 64);
    invalid("unterminated passphrase");
    static const uint8_t changes[][2] = {
        {0, 33}, {4, 0}, {40, 0}, {33, 1}, {97, 1}
    };
    for (unsigned i = 0; i < sizeof(changes) / sizeof(changes[0]); ++i) {
        prepare(9, 11);
        wire[changes[i][0]] = changes[i][1];
        seal();
        invalid("invalid length, embedded NUL or nonzero padding");
    }

    prepare(1, 8);
    _mock_wlan_sta_config_result = -1;
    CHECK(hokku_trial_join() == -1 && _mock_wlan_call_count == 2 &&
          _mock_wlan_calls[1] == MOCK_WLAN_CONFIG && _mock_console_enable_called == 1 &&
          transcript_is("JOIN READY\nJOIN FAILED\n"), "configuration failure never enables a stale station");
    prepare(1, 8);
    _mock_wlan_sta_enable_result = -1;
    CHECK(hokku_trial_join() == -1 && _mock_wlan_call_count == 3 && _mock_console_enable_called == 1 &&
          transcript_is("JOIN READY\nJOIN FAILED\n"), "station enable failure is reported");

    prepare(32, 63);
    _mock_net_ip4_valid = 1;
    CHECK(!hokku_trial_join() && _mock_uart_polls == 1 && _mock_console_enable_called == 1 &&
          transcript_is("JOIN READY\nJOIN ACCEPTED\n"), "maximum length credentials accepted without echo");
    static const int calls[] = { MOCK_NET_CONFIG_DOWN, MOCK_NETIF_CLEAR_ADDR, MOCK_WLAN_DISABLE,
                                 MOCK_WLAN_CONFIG, MOCK_WLAN_ENABLE };
    CHECK(_mock_wlan_call_count == 5 && !memcmp(_mock_wlan_calls, calls, sizeof(calls)),
          "drop a previous lease before switching networks");
    CHECK(!hokku_trial_online(), "acceptance does not imply connectivity");
    _mock_net_ip4_valid = link_up = 1;
    CHECK(!hokku_trial_online(), "no DHCP lease yet");
    leased = 1;
    CHECK(hokku_trial_online(), "linked station with a DHCP lease");
    link_up = 0;
    CHECK(!hokku_trial_online(), "cached lease while disconnected");
    link_up = 1;
    ready = 0;
    CHECK(!hokku_trial_online(), "no network use after selector changes");
    return failures ? 1 : 0;
}
