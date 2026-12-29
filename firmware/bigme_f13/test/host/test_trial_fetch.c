/* One fetch, including the real CRC and sleep parser, against the
 * shared XR872 SDK mocks. Script the SDK calls whose trial behavior differs
 * from the production mock (single hop, exact EOS, header iteration). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "kernel/os/os.h"
#include "net/HTTPClient/HTTPCUsr_api.h"
#include "epd.h"
#include "hokku_version.h"
#include "trial_join.h"
#include "../../../common/all/backoff.c"
#include "../../../common/all/fetch_outcome.c"
#include "../../../common/all/frame_proto.c"

#define HTTP_CLIENT_EOS 1000
#define HTTP_CLIENT_ERROR_HEADER_NOT_FOUND 12
#define HTTP_CLIENT_ERROR_SOCKET_TIME_OUT 8
#define URL "http://192.168.254.253:8080/hokku/screen/"
/* zlib CRC32 of bytes(range(256)) repeated 3750 times. */
#define SHOW "51aEeCc0 " URL
#define SUMMARY "FETCH status=200 bytes=960000 crc=51aeecc0 sleep=60\r\n"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static struct {
    int ready, online, opens, closes, sent, reads, header_index, add_count;
    int fail_header, fail_close, fail_begin, fail_refresh;
    int begins, aborts, refreshes, active;
#if HOKKU_GUARDED
    int daily;
    uint8_t bad_pixel;
#endif
    unsigned streamed, header_mask, length;
    const char *url;
    char output[160];
    enum { NORMAL, TIMEOUT, STALL, SLOW, LATE_ERROR, SEPARATE_EOS, LOST_GUARD, OFFLINE } mode;
} t;

static void reset(void)
{
    memset(&t, 0, sizeof(t));
    t.ready = t.online = 1;
    t.url = URL;
    _mock_os_time_s = 1000;
    _mock_httpc_open_result = _mock_httpc_request_result = _mock_httpc_info_result = 0;
    _mock_httpc_status = 200;
    t.length = _mock_httpc_body_len = EPD_IMAGE_BYTES;
    _mock_httpc_body_read = 0;
    _mock_httpc_headers[0] = "Content-Length: 960000";
    _mock_httpc_headers[1] = "x-sleep-seconds:\t60 ";
    _mock_httpc_header_count = 2;
}

int hokku_trial_io_ready(void) { return t.ready; }
int hokku_trial_online(void) { return t.online; }

int epd_begin_frame(void)
{
    CHECK(t.ready && t.online && !t.active && !t.reads);
    ++t.begins;
    t.active = !t.fail_begin;
    return t.active;
}

static uint8_t raster_byte(unsigned offset)
{
#if HOKKU_GUARDED
    static const uint8_t ink[] = {0x01, 0x23, 0x56, 0x65, 0x32, 0x10};
    if (t.daily)
        return ink[offset % sizeof(ink)];
#endif
    return (uint8_t)offset;
}

void epd_send_data(uint8_t byte)
{
    CHECK(t.active && t.streamed < EPD_IMAGE_BYTES && byte == raster_byte(t.streamed));
    ++t.streamed;
}

void epd_abort_frame(void)
{
    CHECK(t.active);
    t.active = 0;
    ++t.aborts;
}

int epd_refresh(void)
{
    CHECK(t.active && t.ready && t.online && t.streamed == EPD_IMAGE_BYTES && t.closes == 1);
    t.active = 0;
    ++t.refreshes;
    return !t.fail_refresh;
}

static int open_session(HTTPParameters *p)
{
    ++t.opens;
    CHECK(t.ready && t.online && p->HttpVerb == VerbGet && !p->Flags && !p->Verbose &&
          !p->AuthType && !p->UserName[0] && !p->Password[0] && !p->pLength && !p->pData);
    p->pHTTP = 1;
    return HTTPC_open(p);
}

static UINT32 add_header(HTTP_SESSION_HANDLE h, CHAR *name, CHAR *value, BOOL insert)
{
    CHECK(h == 1 && insert);
    if (!strcmp(name, "X-Screen-Model") && !strcmp(value, "bigme_f13"))
        t.header_mask |= 1;
    else if (!strcmp(name, "X-Screen-Name") && !strcmp(value, "bigme-f13"))
        t.header_mask |= 2;
    else if (!strcmp(name, "X-Firmware-Version") && !strcmp(value, FIRMWARE_VERSION))
        t.header_mask |= 4;
    ++t.add_count;
    return t.fail_header;
}

static UINT32 HTTPClientSendRequest(HTTP_SESSION_HANDLE h, CHAR *url, VOID *body,
                                    UINT32 size, BOOL total, UINT32 timeout, UINT32 port)
{
    CHECK(h == 1 && !strcmp(url, t.url) && !body && !size && !total && !port && timeout > 0);
    CHECK(t.add_count == 3 && t.header_mask == 7);
    ++t.sent;
    return _mock_httpc_request_result;
}

static UINT32 HTTPClientRecvResponse(HTTP_SESSION_HANDLE h, UINT32 timeout)
{
    CHECK(h == 1 && timeout > 0);
    return HTTP_CLIENT_SUCCESS;
}

static UINT32 HTTPClientGetInfo(HTTP_SESSION_HANDLE h, HTTP_CLIENT *info)
{
    CHECK(h == 1);
    info->HTTPStatusCode = _mock_httpc_status;
    info->TotalResponseBodyLength = t.length;
    return _mock_httpc_info_result;
}

static UINT32 find_first(HTTP_SESSION_HANDLE h, CHAR *name, CHAR *buf, UINT32 *len)
{
    t.header_index = 0;
    return HTTPClientFindFirstHeader(h, name, buf, len);
}

static UINT32 next_header(HTTP_SESSION_HANDLE h, CHAR *buf, UINT32 *len)
{
    CHECK(h == 1);
    while (t.header_index < _mock_httpc_header_count) {
        const char *line = _mock_httpc_headers[t.header_index++];
        if (!_mock_http_header_matches(line))
            continue;
        if (strlen(line) + 2 > *len)
            return 3; /* SDK includes leading CRLF in its capacity check */
        *len = (UINT32)strlen(line);
        memcpy(buf, line, *len + 1);
        return HTTP_CLIENT_SUCCESS;
    }
    return HTTP_CLIENT_ERROR_HEADER_NOT_FOUND;
}

static int read_chunk(HTTPParameters *p, VOID *buf, UINT32 size, UINT32 *got)
{
    CHECK(p->pHTTP && p->nTimeout > 0);
    ++t.reads;
    UINT32 left = _mock_httpc_body_len - _mock_httpc_body_read;
    if ((t.mode == TIMEOUT && t.reads == 2) || (t.mode == LATE_ERROR && !left)) {
        *got = size; /* SDK leaves stale size on error */
        return HTTP_CLIENT_ERROR_SOCKET_TIME_OUT;
    }
    if (t.mode == STALL && t.reads == 2) {
        *got = 0;
        return HTTP_CLIENT_SUCCESS;
    }
    if (t.mode == SLOW)
        _mock_os_time_s += 10;
    *got = left < size ? left : size;
    if (*got > 997)
        *got = 997; /* non-aligned partial reads */
    for (UINT32 i = 0; i < *got; ++i)
        ((uint8_t *)buf)[i] = raster_byte(_mock_httpc_body_read + i);
#if HOKKU_GUARDED
    if (t.bad_pixel && *got && *got == left)
        ((uint8_t *)buf)[*got - 1] = t.bad_pixel;
#endif
    _mock_httpc_body_read += *got;
    if (_mock_httpc_body_read < _mock_httpc_body_len ||
        (*got && (t.mode == SEPARATE_EOS || t.mode == LATE_ERROR)))
        return HTTP_CLIENT_SUCCESS;
    if (t.mode == LOST_GUARD)
        t.ready = 0;
    if (t.mode == OFFLINE)
        t.online = 0;
    return HTTP_CLIENT_EOS;
}

static int close_session(HTTPParameters *p)
{
    CHECK(p->pHTTP && !t.closes);
    ++t.closes;
    return t.fail_close;
}

static int capture(const char *fmt, ...)
{
    size_t used = strlen(t.output);
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t.output + used, sizeof(t.output) - used, fmt, ap);
    va_end(ap);
    CHECK(n >= 0 && (size_t)n < sizeof(t.output) - used);
    return n;
}

#define HTTPC_open open_session
#define HTTPClientAddRequestHeaders add_header
#define HTTPClientFindFirstHeader find_first
#define HTTPClientGetNextHeader next_header
#define HTTPC_read read_chunk
#define HTTPC_close close_session
#define printf capture
#include "../../trial_fetch.c"
#undef printf

static void refused(const char *args, int display)
{
    CHECK(hokku_trial_fetch(args, display) < 0);
    CHECK(!t.opens && !t.sent && !t.begins && !t.refreshes);
    CHECK(!strcmp(t.output, display ? "FETCH status=0 bytes=0 crc=00000000 sleep=0\r\nSHOW ABORTED\r\n"
                                   : "FETCH status=0 bytes=0 crc=00000000 sleep=0\r\n"));
}

static void test_arguments(void)
{
    CHECK(hokku_trial_url_valid(URL));
    const char *bad[] = {
        NULL, "", "https://10.0.0.1/hokku/screen/", "http://host.invalid/hokku/screen/",
        "http://127.0.0.1/hokku/screen/", "http://172.15.0.1/hokku/screen/",
        "http://172.32.0.1/hokku/screen/", "http://192.0.2.1/hokku/screen/",
        "http://10.0.0.256/hokku/screen/", "http://010.0.0.1/hokku/screen/",
        "http://10.0.1/hokku/screen/", "http://10.0.0.1@host.invalid/hokku/screen/",
        "http://10.0.0.1:/hokku/screen/", "http://10.0.0.1:0/hokku/screen/",
        "http://10.0.0.1:65536/hokku/screen/", "http://10.0.0.1/hokku/screen",
        "http://10.0.0.1/hokku/firmware.bin", URL "?x", URL "#x", URL "\r\nX: x", URL " "
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        reset();
        CHECK(!hokku_trial_url_valid(bad[i]));
        refused(bad[i], 0);
    }
    const char *bad_show[] = {URL, "1234567 " URL, "123456789 " URL, "1234567z " URL,
                              "51aeecc0  " URL, "51aeecc0" URL, "51aeecc0 " URL "?x"};
    for (unsigned i = 0; i < sizeof(bad_show) / sizeof(bad_show[0]); ++i) {
        reset();
        refused(bad_show[i], 1);
    }
    reset();
    t.ready = 0;
    refused(SHOW, 1);
    reset();
    t.online = 0;
    refused(URL, 0);
}

static void no_frame(void)
{
    CHECK(hokku_trial_fetch(SHOW, 1) < 0 && !t.begins && !t.reads && !t.refreshes);
    CHECK(t.opens == 1 && t.closes == !_mock_httpc_open_result && strstr(t.output, "SHOW ABORTED\r\n"));
}

static void test_responses(void)
{
    reset();
    _mock_httpc_open_result = 1;
    no_frame();
    reset();
    t.fail_header = 1;
    no_frame();
    CHECK(!t.sent);
    reset();
    _mock_httpc_request_result = HTTP_CLIENT_ERROR_SOCKET_TIME_OUT;
    no_frame();
    reset();
    _mock_httpc_info_result = 1;
    no_frame();
    reset();
    _mock_httpc_status = 302;
    _mock_httpc_headers[_mock_httpc_header_count++] = "Location: http://host.invalid/";
    no_frame();
    CHECK(t.sent == 1 && !strcmp(t.output, "FETCH status=302 bytes=0 crc=00000000 sleep=60\r\nSHOW ABORTED\r\n"));
    reset();
    _mock_httpc_header_count = 0;
    no_frame();
    reset();
    _mock_httpc_headers[0] = "Content-Length: 960000junk";
    no_frame();
    reset();
    _mock_httpc_headers[1] = "X-Sleep-Seconds: 1junk";
    no_frame();
    const char *bad[] = {"Content-Length: 960001", "Transfer-Encoding: chunked", "Content-Encoding: gzip"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        reset();
        _mock_httpc_headers[_mock_httpc_header_count++] = bad[i];
        no_frame();
    }
    reset();
    t.length = EPD_IMAGE_BYTES + 1;
    _mock_httpc_headers[0] = "Content-Length: 960001";
    no_frame();
    reset();
    t.length = EPD_IMAGE_BYTES - 1;
    _mock_httpc_headers[0] = "Content-Length: 959999";
    no_frame();
}

static void aborted(const char *args)
{
    CHECK(hokku_trial_fetch(args, 1) < 0 && t.closes == 1 && !t.active);
    CHECK(t.begins == 1 && t.aborts == 1 && !t.refreshes && strstr(t.output, "SHOW ABORTED\r\n"));
}

static void test_stream(void)
{
    reset();
    _mock_httpc_headers[_mock_httpc_header_count++] = "X-Firmware-Update: ignored";
    CHECK(hokku_trial_fetch(URL, 0) == 0 && t.sent == 1 && t.closes == 1);
    CHECK(!t.begins && !t.streamed && !t.aborts && !t.refreshes && !strcmp(t.output, SUMMARY));
    reset();
    CHECK(hokku_trial_fetch(SHOW, 1) == 0 && t.refreshes == 1 && !t.aborts && !t.active);
    CHECK(!strcmp(t.output, SUMMARY "SHOW REFRESHED\r\n"));
    reset();
    t.mode = SEPARATE_EOS;
    t.url = "http://172.16.0.1:65535/hokku/screen/";
    CHECK(hokku_trial_fetch(t.url, 0) == 0 && !strcmp(t.output, SUMMARY) && !t.begins);
    reset();
    t.url = "http://10.0.0.1/hokku/screen/";
    _mock_httpc_header_count = 1;
    CHECK(hokku_trial_fetch(t.url, 0) == 0 && !strcmp(t.output, "FETCH status=200 bytes=960000 crc=51aeecc0 sleep=0\r\n"));
    reset();
    t.fail_begin = 1;
    CHECK(hokku_trial_fetch(SHOW, 1) < 0 && !t.reads && !t.active && !t.refreshes && t.closes == 1);
    reset();
    t.fail_refresh = 1;
    CHECK(hokku_trial_fetch(SHOW, 1) < 0 && t.refreshes == 1 && !t.active && !strcmp(t.output, SUMMARY "SHOW ABORTED\r\n"));
    reset();
    aborted("51aeecc1 " URL);
    reset();
    --_mock_httpc_body_len;
    aborted(SHOW);
    reset();
    ++_mock_httpc_body_len;
    aborted(SHOW);
    reset();
    t.fail_close = 1;
    aborted(SHOW);
    reset();
    t.mode = TIMEOUT;
    aborted(SHOW);
    CHECK(t.reads == 2 && t.streamed == 997);
    reset();
    t.mode = STALL;
    aborted(SHOW);
    CHECK(t.reads == 2);
    reset();
    t.mode = SLOW;
    aborted(SHOW);
    CHECK(t.streamed < EPD_IMAGE_BYTES);
    reset();
    t.mode = LATE_ERROR;
    aborted(SHOW);
    reset();
    t.mode = LATE_ERROR;
    CHECK(hokku_trial_fetch(URL, 0) < 0 && !t.begins && !t.refreshes &&
          !strcmp(t.output, "FETCH status=0 bytes=960000 crc=51aeecc0 sleep=60\r\n"));
    reset();
    t.mode = LOST_GUARD;
    aborted(SHOW);
    reset();
    t.mode = OFFLINE;
    aborted(SHOW);
}

#if HOKKU_GUARDED
static void daily_reset(void)
{
    reset();
    t.daily = 1;
    _mock_httpc_headers[_mock_httpc_header_count++] = "Content-Type: application/octet-stream";
}

static void daily_result(int expected, unsigned expected_sleep)
{
    unsigned sleep_s = 123;
    CHECK(hokku_guarded_fetch(URL, &sleep_s) == expected);
    CHECK(sleep_s == expected_sleep);
    CHECK(t.opens == 1 && t.sent == 1 && t.closes == 1 && !t.active);
}

static void daily_no_frame(int expected, unsigned expected_sleep)
{
    daily_result(expected, expected_sleep);
    CHECK(!t.begins && !t.reads && !t.refreshes && !t.aborts);
}

static void test_daily_responses(void)
{
    unsigned sleep_s = 123;
    daily_reset();
    CHECK(hokku_guarded_fetch(NULL, &sleep_s) == -1 && !sleep_s && !t.opens);
    CHECK(hokku_guarded_fetch("http://192.0.2.1/hokku/screen/", &sleep_s) == -1 && !t.opens);
    t.online = 0;
    CHECK(hokku_guarded_fetch(URL, &sleep_s) == -1 && !t.opens && !t.begins);
    daily_reset();
    _mock_httpc_request_result = HTTP_CLIENT_ERROR_SOCKET_TIME_OUT;
    daily_no_frame(-1, 0);
    daily_reset();
    _mock_httpc_status = 302;
    _mock_httpc_headers[_mock_httpc_header_count++] = "Location: http://host.invalid/";
    daily_no_frame(-1, 60);
    daily_reset();
    _mock_httpc_status = 500;
    daily_no_frame(-1, 60);
    daily_reset();
    _mock_httpc_status = 404;
    _mock_httpc_header_count = 0;
    daily_no_frame(1, 0);
    daily_reset();
    _mock_httpc_status = 503;
    _mock_httpc_headers[0] = "Content-Length: 17";
    _mock_httpc_headers[2] = "Content-Type: text/plain";
    t.length = 17;
    daily_no_frame(1, 60);
    daily_reset();
    _mock_httpc_status = 503;
    t.fail_close = 1;
    daily_no_frame(-1, 60);

    daily_reset();
    --_mock_httpc_header_count; /* no Content-Type */
    daily_no_frame(-1, 60);
    const char *bad_types[] = {
        "Content-Type: image/png", "Content-Type: application/octet-streamjunk",
        "Content-Type: application/octet-stream; charset=utf-8"
    };
    for (unsigned i = 0; i < sizeof(bad_types) / sizeof(bad_types[0]); ++i) {
        daily_reset();
        _mock_httpc_headers[2] = bad_types[i];
        daily_no_frame(-1, 60);
    }
    const char *extra[] = {
        "Content-Type: application/octet-stream", "X-Firmware-Update: 2.0.0",
        "Transfer-Encoding: chunked", "Content-Length: 960000"
    };
    for (unsigned i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i) {
        daily_reset();
        _mock_httpc_headers[_mock_httpc_header_count++] = extra[i];
        daily_no_frame(-1, 60);
    }
    daily_reset();
    _mock_httpc_headers[1] = "X-Sleep-Seconds: 60junk";
    daily_no_frame(-1, 0);
    daily_reset();
    _mock_httpc_headers[0] = "Content-Length: 959999";
    t.length = EPD_IMAGE_BYTES - 1;
    daily_no_frame(-1, 60);
}

static void daily_aborted(void)
{
    daily_result(-1, 60);
    CHECK(t.begins == 1 && t.aborts == 1 && !t.refreshes);
}

static void test_daily_stream(void)
{
    daily_reset();
    _mock_httpc_headers[1] = "X-Sleep-Seconds: 86400";
    _mock_httpc_headers[2] = "content-type:\tapplication/octet-stream ";
    daily_result(0, 86400);
    CHECK(t.refreshes == 1 && !t.aborts);
    daily_reset();
    t.mode = SEPARATE_EOS;
    _mock_httpc_headers[1] = _mock_httpc_headers[2];
    --_mock_httpc_header_count; /* no sleep header */
    daily_result(0, 0);
    CHECK(t.refreshes == 1 && !t.aborts);
    daily_reset();
    t.fail_begin = 1;
    daily_result(-1, 60);
    CHECK(!t.reads && !t.refreshes && !t.aborts);
    daily_reset();
    t.fail_refresh = 1;
    daily_result(-1, 60);
    CHECK(t.refreshes == 1 && !t.aborts);
    const uint8_t invalid[] = {0x40, 0x04, 0x70, 0x07, 0xf0, 0x0f};
    for (unsigned i = 0; i < sizeof(invalid); ++i) {
        daily_reset();
        t.bad_pixel = invalid[i];
        daily_aborted();
        CHECK(t.streamed == EPD_IMAGE_BYTES - 1);
    }
    daily_reset();
    --_mock_httpc_body_len;
    daily_aborted();
    daily_reset();
    ++_mock_httpc_body_len;
    daily_aborted();
    daily_reset();
    t.mode = TIMEOUT;
    daily_aborted();
    daily_reset();
    t.mode = LATE_ERROR;
    daily_aborted();
    daily_reset();
    t.fail_close = 1;
    daily_aborted();
    daily_reset();
    t.mode = LOST_GUARD;
    daily_aborted();
    daily_reset();
    t.mode = OFFLINE;
    daily_aborted();
}
#endif

int main(void)
{
    test_arguments();
    test_responses();
    test_stream();
#if HOKKU_GUARDED
    test_daily_responses();
    test_daily_stream();
#endif
    return failures != 0;
}
