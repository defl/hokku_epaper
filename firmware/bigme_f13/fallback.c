/* Production F13 only. Everything here (including constants) must be usable
 * before HAL_Xip_Init. Never let the ROM follow an unchecked next_addr. */
#if !HOKKU_TRIAL
#include "fallback.h"

#include <stddef.h>
#include "board.h"
#include "frame_proto.h"
#include "image/flash.h"
#include "image_marker.h"
#include "state.h"

#define BL_SIZE      0x8000U
#define IMAGE_LIMIT  0x17f000U  /* image-relative, including the common loader */
#define SLOT_STRIDE  0x179000U
#define STOCK_XIP    0x28000U
#define STOCK_PSRAM  0xe1000U

/* The ROM checksum walker uses its own live parameters, not a caller's copy. */
static int known_layout(const image_ota_param_t *p)
{
    return p && p == image_get_ota_param() && p->bl_size == BL_SIZE &&
           p->addr[0] == BL_SIZE && p->addr[1] == BL_SIZE + SLOT_STRIDE &&
           p->ota_addr == 0x180000 && p->ota_size == 4096 && !p->ota_flash &&
           !p->flash[0] && !p->flash[1] && p->img_xz_max_size == IMAGE_INVALID_SIZE &&
           IMAGE_AREA_SIZE(p->img_max_size) == IMAGE_LIMIT - BL_SIZE;
}

static int same_bytes(const uint8_t *a, const void *other, unsigned n)
{
    const uint8_t *b = other;
    for (unsigned i = 0; i < n; ++i)
        if (a[i] != b[i])
            return 0;
    return 1;
}

/* Refer to the actual SRAM markers; embedding additional copies would make
 * this build ambiguous. Bare NUL-terminated prefixes are scanner constants. */
extern const char hokku_target_marker[sizeof(HOKKU_MARKER_TARGET(HOKKU_BOARD_ID))];
extern const char hokku_trial_marker[sizeof(HOKKU_MARKER_TRIAL(0))];

static int app_identity(uint32_t addr, uint32_t left, int factory)
{
    uint8_t buf[256];
    unsigned seen = 0;
    while (left) {
        unsigned n = left < sizeof(buf) ? left : sizeof(buf);
        if (flash_read(0, addr, buf, n) != n)
            return 0;
        /* Overlap by the longest marker minus one. Visit each start once. */
        unsigned step = n == left ? n : n - sizeof(hokku_target_marker) + 1;
        for (unsigned i = 0; i < step; ++i) {
            const uint8_t *p = buf + i;
            unsigned avail = n - i;
            if (*p == 'H') {
                unsigned target = sizeof(HOKKU_MARKER_TARGET_PREFIX) - 1;
                unsigned trial = sizeof(HOKKU_MARKER_TRIAL_PREFIX) - 1;
                if (avail > target && p[target] && same_bytes(p, hokku_target_marker, target)) {
                    if (factory || (seen & 1) || avail < sizeof(hokku_target_marker) ||
                        !same_bytes(p, hokku_target_marker, sizeof(hokku_target_marker)))
                        return 0;
                    seen |= 1;
                } else if (avail > trial && p[trial] && same_bytes(p, hokku_trial_marker, trial)) {
                    if (factory || (seen & 2) || avail < sizeof(hokku_trial_marker) ||
                        !same_bytes(p, hokku_trial_marker, sizeof(hokku_trial_marker)))
                        return 0;
                    seen |= 2;
                } else if (avail >= sizeof("HOKKU_GUARDED:") && p[sizeof("HOKKU_GUARDED:") - 1] &&
                           same_bytes(p, "HOKKU_GUARDED:", sizeof("HOKKU_GUARDED:") - 1)) {
                    return 0;
                }
            } else if (factory) {
                /* Same three independent stock signatures as validate_backup. */
                if (avail >= 4 && same_bytes(p, "F13.", 4)) seen |= 1;
                if (avail >= 5 && same_bytes(p, "=F13&", 5)) seen |= 2;
                if (avail >= 5 && same_bytes(p, "2.2.8", 5)) seen |= 4;
            }
        }
        addr += step;
        left -= step;
    }
    return seen == (factory ? 7U : 3U);
}

static int same_section(uint32_t offset, uint32_t left)
{
    uint8_t a[128], b[128];
    while (left) {
        unsigned n = left < sizeof(a) ? left : sizeof(a);
        if (flash_read(0, offset, a, n) != n || flash_read(0, offset + SLOT_STRIDE, b, n) != n ||
            !same_bytes(a, b, n))
            return 0;
        offset += n;
        left -= n;
    }
    return 1;
}

/* Offset zero is the physical loader even for slot 1. Subsequent offsets
 * include that loader in the logical image, as in the ROM's IMG_SEC_ADDR. */
static int check_chain(const image_ota_param_t *iop, image_seq_t seq, int allow_factory, int compare)
{
    static const uint32_t ids[] = {
        IMAGE_BOOT_ID, IMAGE_APP_ID, IMAGE_APP_XIP_ID, IMAGE_APP_PSRAM_ID,
        IMAGE_WLAN_BL_ID, IMAGE_WLAN_FW_ID, IMAGE_WLAN_SDD_ID
    };
    section_header_t h;
    uint32_t off = 0;
    int factory = 0;
    if (seq >= IMAGE_SEQ_NUM || !known_layout(iop))
        return 0;
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        uint32_t id = ids[i];
        if (id == IMAGE_APP_PSRAM_ID && !factory)
            continue;
        uint32_t addr = off && seq ? off + SLOT_STRIDE : off;
        if (off > IMAGE_LIMIT - sizeof(h) || (off & 511) ||
            flash_read(0, addr, &h, sizeof(h)) != sizeof(h) ||
            image_check_header(&h) != IMAGE_VALID || h.version != 4 || h.id != id ||
            h.attribute != (id == IMAGE_APP_XIP_ID ? 2U : 1U) ||
            !h.body_len || h.body_len != h.data_size || h.body_len > IMAGE_LIMIT - off - sizeof(h))
            return 0;
        uint32_t size = sizeof(h) + h.body_len;
        if (id == IMAGE_WLAN_SDD_ID ? h.next_addr != IMAGE_INVALID_ADDR : h.next_addr < off + size)
            return 0;
        if (id == IMAGE_BOOT_ID) {
            /* Pinned SDK boot_40M.bin length and AWIH checksum, and the
             * original F13 selector/size words (not the OTA file's header). */
            if (h.body_len != 10084 || h.data_chksum != 0x5966 || h.next_addr != BL_SIZE ||
                h.load_addr != 0x268000 || h.entry != 0x268101 || h.priv[0] != 0x1000ff ||
                h.priv[1] != iop->ota_addr || h.priv[2] != 0xffff05fc)
                return 0;
        } else if (id == IMAGE_APP_ID) {
            factory = !seq && allow_factory && h.next_addr == STOCK_XIP;
            if (h.load_addr != 0x201000 || h.entry != 0x201101 || h.body_len <= 0x100 ||
                (!factory && h.next_addr != 0x13000) || !app_identity(addr + sizeof(h), h.body_len, factory))
                return 0;
        } else if (id == IMAGE_APP_PSRAM_ID) {
            if (off != STOCK_PSRAM || h.load_addr != 0x1400000 || h.entry != 0)
                return 0;
        } else if (h.load_addr != IMAGE_INVALID_ADDR || h.entry != IMAGE_INVALID_ADDR) {
            return 0;
        }
        /* Compare all code and firmware, not just the SRAM app: a rejected
         * update might have changed only XIP. Inter-section padding is unused. */
        if (compare && off && !same_section(off, size))
            return 0;
        off = h.next_addr;
    }
    return image_check_sections(seq) == IMAGE_VALID;
}

int f13_valid_slot(const image_ota_param_t *iop, image_seq_t seq, int allow_factory)
{
    return check_chain(iop, seq, allow_factory, 0);
}

int f13_same_application(const image_ota_param_t *iop)
{
    return check_chain(iop, 0, 0, 1);
}

int f13_factory_slot(const image_ota_param_t *iop)
{
    section_header_t h;
    return known_layout(iop) && flash_read(0, BL_SIZE, &h, sizeof(h)) == sizeof(h) &&
           image_check_header(&h) == IMAGE_VALID && h.id == IMAGE_APP_ID && h.next_addr == STOCK_XIP;
}

int f13_peer_trusted(image_seq_t peer)
{
    /* SDK FDCM: 8-byte header, 16-byte bitmap, 127 complete 64-byte
     * records. Never let a corrupt on-flash length size or position a read. */
    struct {
        uint32_t id;
        uint16_t bitmap_size, record_size;
        uint8_t bitmap[16];
    } journal;
    hokku_state_t rec;
    _Static_assert(sizeof(journal) == 24 && sizeof(rec) == 64, "F13 state journal layout");
    if (peer >= IMAGE_SEQ_NUM ||
        flash_read(0, HOKKU_STATE_ADDR, &journal, sizeof(journal)) != sizeof(journal) ||
        journal.id != 0xa55a5aa5 || journal.bitmap_size != sizeof(journal.bitmap) ||
        journal.record_size != sizeof(rec))
        return 0;
    unsigned used = 0;
    for (unsigned i = 0; i < 128; ++i) {
        if (!(journal.bitmap[i / 8] & (1U << (i % 8)))) {
            if (i != used) return 0;  /* tear: a programmed bit after a hole */
            ++used;
        }
    }
    if (!used || used > 127)
        return 0;
    uint32_t addr = HOKKU_STATE_ADDR + sizeof(journal) + (used - 1) * sizeof(rec);
    return flash_read(0, addr, &rec, sizeof(rec)) == sizeof(rec) &&
           rec.magic == HOKKU_STATE_MAGIC && rec.version == HOKKU_STATE_VERSION &&
           rec.crc == frame_proto_crc32(0, (const uint8_t *)&rec, offsetof(hokku_state_t, crc)) &&
           rec.confirmed_slot && rec.confirmed_slot <= IMAGE_SEQ_NUM &&
           rec.ota_pending <= IMAGE_SEQ_NUM && rec.ota_pending != rec.confirmed_slot &&
           rec.ota_pending != peer + 1;
}
#endif
