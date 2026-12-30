/* Production pre-XIP checks against the SDK mocks and an independent state
 * sector. The checksum mock must never see an unbounded or cyclic chain. */
#include <stdio.h>
#include <string.h>
#include "mock_image.h"
#include "board.h"
#include "image_marker.h"
#include "state.h"
#include "../../../common/all/frame_proto.c"

/* SDK IDs not needed by the shared, app-only image mock. */
#define IMAGE_APP_PSRAM_ID 0xa5f65a09U
#define IMAGE_WLAN_BL_ID   0xa5fa5a05U
#define IMAGE_WLAN_FW_ID   0xa5f95a06U
#define IMAGE_WLAN_SDD_ID  0xa5f85a07U

const char hokku_target_marker[] = HOKKU_MARKER_TARGET(HOKKU_BOARD_ID);
const char hokku_trial_marker[] = HOKKU_MARKER_TRIAL(0);
static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static uint8_t state_area[8192];
static uint32_t fail_at = IMAGE_INVALID_ADDR;
static unsigned checks;
static image_seq_t checked;
static image_ota_param_t layout;

static uint32_t bounded_read(uint32_t flash, uint32_t addr, void *out, uint32_t size)
{
    CHECK(!flash && size && size <= 256);
    if (addr == fail_at)
        return size - 1;
    if (addr >= HOKKU_STATE_ADDR && addr - HOKKU_STATE_ADDR <= sizeof(state_area) - size) {
        memcpy(out, state_area + (addr - HOKKU_STATE_ADDR), size);
        return size;
    }
    CHECK((addr < 0x17f000 && size <= 0x17f000 - addr) ||
          (addr >= 0x181000 && addr < 0x2f8000 && size <= 0x2f8000 - addr));
    return flash_read(flash, addr, out, size);
}

static image_val_t checksum_walk(image_seq_t seq)
{
    ++checks;
    checked = seq;
    return image_check_sections(seq);
}

#define flash_read bounded_read
#define image_check_sections checksum_walk
#include "../../fallback.c"
#undef image_check_sections
#undef flash_read

static void section(uint32_t at, uint32_t id, uint32_t next)
{
    section_header_t h = {
        .magic_number = IMAGE_MAGIC_NUMBER, .version = 4, .id = id,
        .attribute = id == IMAGE_APP_XIP_ID ? 2 : 1,
        .load_addr = IMAGE_INVALID_ADDR, .entry = IMAGE_INVALID_ADDR,
        .next_addr = next, .body_len = 513,
    };
    if (id == IMAGE_BOOT_ID) {
        h.data_chksum = 0x5966;
        h.body_len = 10084;
        h.load_addr = 0x268000;
        h.entry = 0x268101;
        h.priv[0] = 0x1000ff;
        h.priv[1] = 0x180000;
        h.priv[2] = 0xffff05fc;
    } else if (id == IMAGE_APP_ID) {
        h.load_addr = 0x201000;
        h.entry = 0x201101;
    } else if (id == IMAGE_APP_PSRAM_ID) {
        h.load_addr = 0x1400000;
        h.entry = 0;
    }
    h.data_size = h.body_len;
    memcpy(_mock_flash + at, &h, sizeof(h));
}

static uint8_t *install(image_seq_t seq, int stock)
{
    uint32_t base = seq ? 0x179000 : 0;
    uint32_t xip = stock ? 0x28000 : 0x13000;
    section(base + 0x8000, IMAGE_APP_ID, xip);
    section(base + xip, IMAGE_APP_XIP_ID, stock ? 0xe1000 : 0xf5000);
    if (stock)
        section(base + 0xe1000, IMAGE_APP_PSRAM_ID, 0xf5000);
    section(base + 0xf5000, IMAGE_WLAN_BL_ID, 0xf6000);
    section(base + 0xf6000, IMAGE_WLAN_FW_ID, 0xfe800);
    section(base + 0xfe800, IMAGE_WLAN_SDD_ID, IMAGE_INVALID_ADDR);
    uint8_t *app = _mock_flash + base + 0x8040;
    memset(app, 0, 513);
    if (stock) {
        memcpy(app + 254, "F13. =F13& 2.2.8", sizeof("F13. =F13& 2.2.8"));
    } else {
        /* Unadorned scanner constants are not markers. Both true markers
         * straddle read boundaries; the last NUL is essential. */
        static const char prefixes[] = "HOKKU_TARGET:\0HOKKU_TRIAL:\0HOKKU_GUARDED:";
        memcpy(app, prefixes, sizeof(prefixes));
        memcpy(app + 245, hokku_target_marker, sizeof(hokku_target_marker));
        memcpy(app + 460, hokku_trial_marker, sizeof(hokku_trial_marker));
    }
    return app;
}

/* A malformed header must be rejected before entering the ROM walker even
 * when its checksum would pass. */
#define REJECT(at, field, value) do { \
    section_header_t orig, bad; \
    memcpy(&orig, _mock_flash + (at), sizeof(orig)); \
    bad = orig; bad.field = (value); \
    memcpy(_mock_flash + (at), &bad, sizeof(bad)); \
    checks = 0; \
    CHECK(!f13_valid_slot(&layout, 0, 1) && !checks); \
    memcpy(_mock_flash + (at), &orig, sizeof(orig)); \
} while (0)

static void test_chain(void)
{
    install(0, 0);
    install(1, 0);
    CHECK(f13_valid_slot(&layout, 0, 0) && checked == 0);
    CHECK(f13_valid_slot(&layout, 1, 1) && checked == 1);
    CHECK(f13_valid_slot(&layout, 0, 1) == F13_SLOT_PRODUCTION);
    CHECK(!f13_valid_slot(NULL, 0, 1));
    CHECK(!f13_valid_slot(&layout, 2, 1));
    image_ota_param_t copy = layout;
    CHECK(!f13_valid_slot(&copy, 0, 1));
    layout.addr[1] += 512;
    CHECK(!f13_valid_slot(&layout, 1, 1));
    mock_image_layout(&layout);
    layout.img_xz_max_size = 0;
    CHECK(!f13_valid_slot(&layout, 0, 1));
    mock_image_layout(&layout);

    REJECT(0, version, 1);
    REJECT(0, data_chksum, 0);
    REJECT(0, priv[1], 0x100000);
    REJECT(0, priv[2], 0xffff03fc);
    REJECT(0, next_addr, 0x8200);
    REJECT(0x8000, magic_number, 0);
    REJECT(0x8000, load_addr, 0x201100);
    REJECT(0x8000, entry, 0x201100);
    REJECT(0x8000, next_addr, 0x14000);
    REJECT(0x13000, id, IMAGE_APP_ID);
    REJECT(0x13000, attribute, 2 | IMAGE_ATTR_FLAG_COMPRESS);
    REJECT(0x13000, next_addr, 0x13000);
    REJECT(0x13000, next_addr, 0x13200);  /* overlaps body */
    REJECT(0x13000, next_addr, 0xf5001);
    REJECT(0x13000, next_addr, 0x17f000);
    REJECT(0x13000, next_addr, 0xfffffe00);
    REJECT(0xf5000, next_addr, IMAGE_INVALID_ADDR);
    REJECT(0xf6000, body_len, 512);
    REJECT(0xf6000, header_chksum, 0xdead);
    REJECT(0xfe800, next_addr, 0x8000);
    section_header_t last;
    memcpy(&last, _mock_flash + 0xfe800, sizeof(last));
    last.body_len = last.data_size = 0x17f000 - 0xfe840;
    memcpy(_mock_flash + 0xfe800, &last, sizeof(last));
    CHECK(f13_valid_slot(&layout, 0, 0));
    last.body_len = last.data_size = UINT32_MAX;
    memcpy(_mock_flash + 0xfe800, &last, sizeof(last));
    checks = 0;
    CHECK(!f13_valid_slot(&layout, 0, 1) && !checks);
    last.body_len = last.data_size = 0;
    memcpy(_mock_flash + 0xfe800, &last, sizeof(last));
    CHECK(!f13_valid_slot(&layout, 0, 1) && !checks);
    install(0, 0);
    fail_at = 0x181040;
    CHECK(!f13_valid_slot(&layout, 1, 1));
    fail_at = 0xf6000;
    CHECK(!f13_valid_slot(&layout, 0, 1));
    fail_at = IMAGE_INVALID_ADDR;
    _mock_image_check_sections_result = IMAGE_INVALID;
    CHECK(!f13_valid_slot(&layout, 1, 1));
    _mock_image_check_sections_result = IMAGE_VALID;
}

static void test_identity(void)
{
    static const char *const bad[] = {
        "HOKKU_TARGET:bigme_f7;", "HOKKU_TARGET:bigme_f13;", "HOKKU_TRIAL:0;",
        "HOKKU_TRIAL:1;", "HOKKU_TRIAL:10;", "HOKKU_GUARDED:1; idle=1"
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        uint8_t *app = install(1, 0);
        memcpy(app + 100, bad[i], strlen(bad[i]) + 1);
        CHECK(!f13_valid_slot(&layout, 1, 1));
    }
    uint8_t *app = install(0, 0);
    app[460 + sizeof(hokku_trial_marker) - 1] = 'x';
    CHECK(!f13_valid_slot(&layout, 0, 1));
    app = install(0, 0);
    app[245] = 0;
    CHECK(!f13_valid_slot(&layout, 0, 1));
    app = install(0, 1);
    CHECK(f13_valid_slot(&layout, 0, 1) == F13_SLOT_FACTORY);
    CHECK(!f13_valid_slot(&layout, 0, 0));
    REJECT(0x28000, next_addr, 0xf5000);
    REJECT(0xe1000, id, IMAGE_APP_XIP_ID);
    app[254 + 11] = '9';
    CHECK(!f13_valid_slot(&layout, 0, 1));
    app = install(0, 1);
    memcpy(app + 100, "HOKKU_TRIAL:1;", sizeof("HOKKU_TRIAL:1;"));
    CHECK(!f13_valid_slot(&layout, 0, 1));
    install(1, 1);
    CHECK(!f13_valid_slot(&layout, 1, 1));
}

static void test_clones(void)
{
    install(0, 0);
    install(1, 0);
    CHECK(f13_same_application(&layout));
    _mock_flash[0x181040 + 500] ^= 1;
    CHECK(!f13_same_application(&layout));
    _mock_flash[0x181040 + 500] ^= 1;
    _mock_flash[0x18c040 + 512] ^= 1;  /* last byte, XIP-only change */
    CHECK(!f13_same_application(&layout));
    _mock_flash[0x18c040 + 512] ^= 1;
    _mock_flash[0x179000 + 0xfe800 + 12] ^= 1;
    CHECK(!f13_same_application(&layout));
    install(1, 0);
    fail_at = 0x18c000;
    CHECK(!f13_same_application(&layout));
    fail_at = IMAGE_INVALID_ADDR;
    CHECK(f13_same_application(&layout));
}

static void record(unsigned count, unsigned pending, unsigned confirmed)
{
    static const uint8_t header[] = {0xa5, 0x5a, 0x5a, 0xa5, 16, 0, 64, 0};
    hokku_state_t rec = { .magic = HOKKU_STATE_MAGIC, .version = HOKKU_STATE_VERSION,
                          .ota_pending = pending, .confirmed_slot = confirmed,
                          .confirmed_tag = {0x23, 0x45} };
    rec.crc = frame_proto_crc32(0, (const uint8_t *)&rec, 56);
    memset(state_area, 0xff, sizeof(state_area));
    memcpy(state_area, header, sizeof(header));
    for (unsigned i = 0; i < count; ++i)
        state_area[8 + i / 8] &= ~(1U << (i % 8));
    if (count && count <= 127)
        memcpy(state_area + 24 + 64 * (count - 1), &rec, 64);
}

static void test_trust(void)
{
    hokku_state_t rec;
    memset(state_area, 0xff, sizeof(state_area));
    CHECK(!f13_read_confirmation(&rec));
    record(1, 0, 2);
    CHECK(f13_read_confirmation(&rec) && rec.confirmed_slot == 2 && !rec.ota_pending);
    record(8, 1, 2);
    CHECK(f13_read_confirmation(&rec) && rec.confirmed_slot == 2 && rec.ota_pending == 1);
    record(127, 2, 1);
    CHECK(f13_read_confirmation(&rec) && rec.confirmed_slot == 1 && rec.ota_pending == 2 &&
          rec.confirmed_tag[0] == 0x23 && rec.confirmed_tag[1] == 0x45);
    state_area[24 + 126 * 64 + 54] ^= 1;  /* damaged tag */
    CHECK(!f13_read_confirmation(&rec));
    record(2, 0, 1);
    state_area[24 + 64 + 52] ^= 2;  /* pending byte torn */
    CHECK(!f13_read_confirmation(&rec));
    record(2, 0, 1);
    state_area[8] = 0xfd;  /* SDK would still select record two */
    CHECK(!f13_read_confirmation(&rec));
    record(1, 0, 1);
    state_area[4] = 0xff;
    CHECK(!f13_read_confirmation(&rec));
    record(0, 0, 1);
    CHECK(!f13_read_confirmation(&rec));
    record(128, 0, 1);
    CHECK(!f13_read_confirmation(&rec));
    record(1, 3, 1);
    CHECK(!f13_read_confirmation(&rec));
    record(1, 1, 1);
    CHECK(!f13_read_confirmation(&rec));
    record(1, 0, 0);
    CHECK(!f13_read_confirmation(&rec));
    record(1, 0, 3);
    CHECK(!f13_read_confirmation(&rec));
    record(1, 0, 2);
    fail_at = HOKKU_STATE_ADDR + 24;
    CHECK(!f13_read_confirmation(&rec));
    fail_at = HOKKU_STATE_ADDR;
    CHECK(!f13_read_confirmation(&rec));
}

int main(void)
{
    mock_image_layout(&layout);
    _mock_image_ota_param = &layout;
    _mock_image_check_sections_result = IMAGE_VALID;
    memset(_mock_flash, 0xff, sizeof(_mock_flash));
    section(0, IMAGE_BOOT_ID, 0x8000);
    test_chain();
    test_identity();
    test_clones();
    test_trust();
    return failures != 0;
}
