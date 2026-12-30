/* XR872 slot geometry + OTA image identity check — see image_target.h. */
#include "image_target.h"

#include <stddef.h>

#include "image/flash.h"

int hokku_slot_window(const image_ota_param_t *iop, image_seq_t seq,
                      uint32_t *start, uint32_t *end)
{
    uint32_t s, e;

    if (iop == NULL || seq >= IMAGE_SEQ_NUM)
        return -1;
    s = iop->addr[seq];
    if (s == IMAGE_INVALID_ADDR || iop->img_max_size == IMAGE_INVALID_SIZE ||
        iop->img_max_size == 0 || s < iop->bl_size)
        return -1;
    e = s + IMAGE_AREA_SIZE((uint32_t)iop->img_max_size);
    if (e <= s || e > HOKKU_SLOT_CEILING)
        return -1;
    *start = s;
    *end = e;
    return 0;
}

/*
 * Where a header's next_addr leads in slot [start, end): next_addr counts from
 * the image start including the bootloader, so the section sits at
 * start + next_addr - bl_size (the ROM's IMG_SEC_ADDR). 0 when the chain ends
 * or would leave the slot or go backwards (after > 0 is the previous section).
 */
static uint32_t next_section(const image_ota_param_t *iop, uint32_t next_addr,
                             uint32_t start, uint32_t end, uint32_t after)
{
    uint32_t a;

    if (next_addr == IMAGE_INVALID_ADDR || next_addr < iop->bl_size)
        return 0;
    if (next_addr - iop->bl_size >= end - start)
        return 0;
    a = start + (next_addr - iop->bl_size);
    if (a <= after || end - a < IMAGE_HEADER_SIZE)
        return 0;
    return a;
}

int hokku_image_check_target(const image_ota_param_t *iop, image_seq_t seq,
                             const char *want_id, bool require_own,
                             hokku_marker_verdict_t *verdict)
{
    section_header_t sh;
    hokku_marker_scan_t scan;
    uint8_t buf[256];
    uint32_t start, end, bl_start, bl_end, addr;
    unsigned i;

    if (hokku_slot_window(iop, seq, &start, &end) != 0 ||
        hokku_slot_window(iop, 0, &bl_start, &bl_end) != 0)
        return -1;

    /* The chain starts where the ROM starts it: the bootloader's header, just
     * below slot 0, whose next_addr leads into the slot being checked. */
    bl_start -= iop->bl_size;
    if (flash_read(iop->flash[0], bl_start, &sh, sizeof(sh)) != sizeof(sh) ||
        image_check_header(&sh) != IMAGE_VALID || sh.id != IMAGE_BOOT_ID)
        return -1;
    addr = next_section(iop, sh.next_addr, start, end, 0);

    for (i = 0; addr != 0 && i < HOKKU_IMAGE_MAX_SECTIONS; i++) {
        if (flash_read(iop->flash[seq], addr, &sh, sizeof(sh)) != sizeof(sh) ||
            image_check_header(&sh) != IMAGE_VALID)
            return -1;

        if (sh.id == IMAGE_APP_ID) {
            uint32_t body = addr + IMAGE_HEADER_SIZE;
            uint32_t left = sh.body_len;

            if ((sh.attribute & IMAGE_ATTR_FLAG_COMPRESS) || left == 0 || left > end - body)
                return -1;
            hokku_marker_scan_init(&scan, want_id);
            while (left > 0) {
                uint32_t n = left < sizeof(buf) ? left : (uint32_t)sizeof(buf);
                if (flash_read(iop->flash[seq], body, buf, n) != n)
                    return -1;
                hokku_marker_scan_feed(&scan, buf, n);
                body += n;
                left -= n;
            }
            *verdict = hokku_marker_verdict(&scan, require_own);
            return 0;
        }
        addr = next_section(iop, sh.next_addr, start, end, addr);
    }
    return -1;   /* no app section inside the slot */
}
