#if HOKKU_TRIAL_NETWORK
#include "trial_fetch.h"
#include "trial_join.h"

#include <stdio.h>
#include <string.h>
#include "kernel/os/os.h"
#include "net/HTTPClient/HTTPCUsr_api.h"
#include "board.h"
#include "epd.h"
#include "fetch_outcome.h"
#include "frame_proto.h"
#include "hokku_version.h"
#include "http_headers.h"

#define FETCH_IO_S    15U
#define FETCH_TOTAL_S 120U

enum fetch_mode { FETCH_PROBE, FETCH_SHOW, FETCH_DAILY };

/* Boot and console fetches are serialized. Keep the SDK's session parameters
 * and receive buffer off both stacks. */
static HTTPParameters params;
static uint8_t chunk[1024];

static int decimal(const char **p, unsigned limit, unsigned *out)
{
    const char *s = *p;
    unsigned n = 0;
    if (*s < '0' || *s > '9' || (*s == '0' && s[1] >= '0' && s[1] <= '9'))
        return 0;
    do {
        n = n * 10 + (*s++ - '0');
        if (n > limit)
            return 0;
    } while (*s >= '0' && *s <= '9');
    *out = n;
    *p = s;
    return 1;
}

/* Canonical dotted decimal only: no DNS, octal, userinfo or URL suffixes. */
int hokku_trial_url_valid(const char *s)
{
    unsigned ip[4], port;
    if (!s || strncmp(s, "http://", 7) != 0)
        return 0;
    s += 7;
    for (unsigned i = 0; i < 4; ++i) {
        if (!decimal(&s, 255, &ip[i]) || (i < 3 && *s++ != '.'))
            return 0;
    }
    if (!(ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) ||
          (ip[0] == 192 && ip[1] == 168)))
        return 0;
    if (*s == ':') {
        ++s;
        if (!decimal(&s, 65535, &port) || !port)
            return 0;
    }
    return strcmp(s, "/hokku/screen/") == 0;
}

static int show_crc(const char **args, uint32_t *crc)
{
    const char *s = *args;
    uint32_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        char c = *s++;
        unsigned digit;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return 0;
        value = (value << 4) | digit;
    }
    if (*s != ' ')
        return 0;
    *args = s + 1;
    *crc = value;
    return 1;
}

/* Unlike an optional telemetry header, frame boundaries must not be inferred
 * from truncated or duplicate fields. The SDK returns the complete Name: value
 * line, and its own Content-Length conversion accepts numeric prefixes. */
static int field(char *name, char *line, UINT32 capacity)
{
    HTTP_SESSION_HANDLE h = params.pHTTP;
    UINT32 len = capacity - 1;
    if (HTTPClientFindFirstHeader(h, name, line, &len) != HTTP_CLIENT_SUCCESS)
        return -1;
    UINT32 rc = HTTPClientGetNextHeader(h, line, &len);
    int found = rc == HTTP_CLIENT_ERROR_HEADER_NOT_FOUND ? 0 : -1;
    if (rc == HTTP_CLIENT_SUCCESS) {
        char extra[2];
        len = sizeof(extra) - 1;
        if (HTTPClientGetNextHeader(h, extra, &len) == HTTP_CLIENT_ERROR_HEADER_NOT_FOUND)
            found = 1;
    }
    HTTPClientFindCloseHeader(h);
    return found;
}

static int sleep_header(unsigned *sleep_s)
{
    char line[64];
    int found = field(HOKKU_HDR_SLEEP_SECONDS, line, sizeof(line));
    if (found < 0)
        return 0;
    if (found) {
        *sleep_s = hokku_sleep_seconds_parse(line + sizeof(HOKKU_HDR_SLEEP_SECONDS));
        if (!*sleep_s)
            return 0;
    }
    return 1;
}

#if HOKKU_GUARDED
static int octet_stream(const char *s)
{
    static const char type[] = "application/octet-stream";
    while (*s == ' ' || *s == '\t')
        ++s;
    if (strncmp(s, type, sizeof(type) - 1))
        return 0;
    s += sizeof(type) - 1;
    while (*s == ' ' || *s == '\t')
        ++s;
    return !*s;
}

/* F13 Spectra 6: black, white, yellow, red, blue, green = 0,1,2,3,5,6. */
static int valid_ink(unsigned nibble)
{
    return nibble <= 6 && nibble != 4;
}
#endif

static int frame_headers(const HTTP_CLIENT *info)
{
    char line[64];
    if (field("Transfer-Encoding", line, sizeof(line)) != 0 ||
        field("Content-Encoding", line, sizeof(line)) != 0 ||
        field("Content-Length", line, sizeof(line)) != 1)
        return 0;
    const char *s = line + sizeof("Content-Length"); /* skip name and colon */
    while (*s == ' ' || *s == '\t')
        ++s;
    unsigned length;
    if (!decimal(&s, EPD_IMAGE_BYTES, &length))
        return 0;
    while (*s == ' ' || *s == '\t')
        ++s;
    return !*s && length && length == info->TotalResponseBodyLength;
}

static int request(HTTP_CLIENT *info)
{
    /* HTTPC_request follows redirects, including to arbitrary external hosts.
     * Use its single-request primitives instead. No body, auth or callback. */
    HTTP_SESSION_HANDLE h = params.pHTTP;
    return HTTPClientAddRequestHeaders(h, HOKKU_HDR_SCREEN_MODEL, HOKKU_BOARD_ID, 1) == HTTP_CLIENT_SUCCESS &&
           HTTPClientAddRequestHeaders(h, HOKKU_HDR_SCREEN_NAME, HOKKU_SCREEN_NAME, 1) == HTTP_CLIENT_SUCCESS &&
           HTTPClientAddRequestHeaders(h, HOKKU_HDR_FW_VERSION, FIRMWARE_VERSION, 1) == HTTP_CLIENT_SUCCESS &&
           HTTPClientSendRequest(h, params.Uri, NULL, 0, 0, params.nTimeout, 0) == HTTP_CLIENT_SUCCESS &&
           HTTPClientRecvResponse(h, params.nTimeout) == HTTP_CLIENT_SUCCESS &&
           HTTPClientGetInfo(h, info) == HTTP_CLIENT_SUCCESS;
}

static int fetch(const char *args, enum fetch_mode mode, unsigned *sleep_s)
{
    HTTP_CLIENT info;
    uint32_t expected = 0, received = 0, crc = 0;
    unsigned status = 0;
    int started = 0, result = -1;

    *sleep_s = 0;
    if (!args || (mode == FETCH_SHOW && !show_crc(&args, &expected)) || !hokku_trial_url_valid(args) ||
        !hokku_trial_io_ready() || !hokku_trial_online())
        goto report;

    uint32_t start = OS_GetTime();
    memset(&params, 0, sizeof(params));
    strcpy(params.Uri, args); /* canonical URL is at most 42 bytes */
    params.HttpVerb = VerbGet;
    params.nTimeout = FETCH_IO_S;
    if (HTTPC_open(&params) != HTTP_CLIENT_SUCCESS)
        goto report;
    if (!request(&info))
        goto close;
    status = info.HTTPStatusCode;
    if (!sleep_header(sleep_s))
        goto close;
#if HOKKU_GUARDED
    if (mode == FETCH_DAILY) {
        char line[64];
        if (field(HOKKU_HDR_FW_UPDATE, line, sizeof(line)) != 0)
            goto close;
        /* KEEP has no image contract. Close without streaming its error page. */
        if (status == 404 || status == 503) {
            result = 1;
            goto close;
        }
        if (status != 200 || field("Content-Type", line, sizeof(line)) != 1 ||
            !octet_stream(line + sizeof("Content-Type")))
            goto close;
    }
#endif
    if (!frame_headers(&info) || OS_GetTime() - start >= FETCH_TOTAL_S)
        goto close;
    if (mode != FETCH_PROBE) {
        if (status != 200 || info.TotalResponseBodyLength != EPD_IMAGE_BYTES ||
            !hokku_trial_io_ready() || !hokku_trial_online() || !epd_begin_frame())
            goto close;
        started = 1;
    }

    /* Report a transport failure as status=0, even if a 200 was seen before
     * the timeout. A full byte count without clean EOS is not a valid probe. */
    status = 0;
    for (;;) {
        /* The SDK restarts its timeout for each read. Bound slow trickles too. */
        uint32_t elapsed = OS_GetTime() - start;
        if (elapsed >= FETCH_TOTAL_S)
            break;
        uint32_t left = FETCH_TOTAL_S - elapsed;
        params.nTimeout = left < FETCH_IO_S ? left : FETCH_IO_S;
        UINT32 n = 0;
        int rc = HTTPC_read(&params, chunk, sizeof(chunk), &n);
        /* On error the SDK can leave n at the requested size. Only EOS and
         * success carry bytes; EOS can include the last chunk. */
        if ((rc != HTTP_CLIENT_SUCCESS && rc != HTTP_CLIENT_EOS) ||
            n > info.TotalResponseBodyLength - received || OS_GetTime() - start >= FETCH_TOTAL_S)
            break;
        if (mode != FETCH_DAILY)
            crc = frame_proto_crc32(crc, chunk, n);
        received += n;
        if (started) {
            for (UINT32 i = 0; i < n; ++i) {
                uint8_t byte = chunk[i];
#if HOKKU_GUARDED
                if (mode == FETCH_DAILY && (!valid_ink(byte >> 4) || !valid_ink(byte & 15)))
                    goto close;
#endif
                epd_send_data(byte);
            }
        }
        if (rc == HTTP_CLIENT_EOS) {
            status = info.HTTPStatusCode;
            if (status == 200 && received == EPD_IMAGE_BYTES && (mode != FETCH_SHOW || crc == expected))
                result = 0;
            break;
        }
        if (!n)
            break;
    }
close:
    if (HTTPC_close(&params) != HTTP_CLIENT_SUCCESS || OS_GetTime() - start >= FETCH_TOTAL_S) {
        status = 0;
        result = -1;
    }
report:
    if (mode != FETCH_DAILY)
        printf("FETCH status=%u bytes=%u crc=%08x sleep=%u\r\n", status,
               (unsigned)received, (unsigned)crc, *sleep_s);
    if (started) {
        if (result == 0 && hokku_trial_io_ready() && hokku_trial_online())
            result = epd_refresh() ? 0 : -1; /* both outcomes park the panel */
        else {
            epd_abort_frame();
            result = -1;
        }
    }
    if (mode == FETCH_SHOW)
        printf("SHOW %s\r\n", result == 0 ? "REFRESHED" : "ABORTED");
    return result;
}

int hokku_trial_fetch(const char *args, int display)
{
    unsigned sleep_s;
    return fetch(args, display ? FETCH_SHOW : FETCH_PROBE, &sleep_s);
}

#if HOKKU_GUARDED
int hokku_guarded_fetch(const char *url, unsigned *sleep_s)
{
    if (!sleep_s)
        return -1;
    return fetch(url, FETCH_DAILY, sleep_s);
}
#endif
#endif
