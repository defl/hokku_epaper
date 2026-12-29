/*
 * Host-test helper: lay out XR872 AWIH images in the mock flash
 * (mocks/image/flash.h) the way the ROM walks them: the bootloader header at
 * addr[0] - bl_size, whose next_addr (image-relative, bootloader included)
 * leads to a slot's app section, then app_xip. Include after the mocks.
 */
#pragma once

#include <string.h>

#include "mocks/image/flash.h"
#include "mocks/image/image.h"

/* The boot header shared by the F7 and the F13, as the SDK's image_init()
 * decodes it: bl_size 0x8000, OTA cfg 0x180000 + 4K, slot 1 at 0x181000, and
 * img_max_size 0x5dc K (the header's 0x5fc K less the 32 K loader). */
static inline void mock_image_layout(image_ota_param_t *iop)
{
    memset(iop, 0, sizeof(*iop));
    iop->bl_size = 0x8000;
    iop->ota_addr = 0x180000;
    iop->ota_size = 0x1000;
    iop->img_max_size = 0x5dc;
    iop->img_xz_max_size = IMAGE_INVALID_SIZE;
    iop->addr[0] = 0x8000;
    iop->addr[1] = 0x181000;
}

static inline void mock_image_put_header(uint32_t at, uint32_t id, uint32_t body_len,
                                         uint32_t next_addr)
{
    section_header_t sh;
    memset(&sh, 0, sizeof(sh));
    sh.magic_number = IMAGE_MAGIC_NUMBER;
    sh.id = id;
    sh.body_len = body_len;
    sh.next_addr = next_addr;
    memcpy(&_mock_flash[at], &sh, sizeof(sh));
}

/* Erase the mock flash, then write the bootloader header and an image in slot
 * `seq` whose app section body is body[0..len). */
static inline void mock_image_write(const image_ota_param_t *iop, image_seq_t seq,
                                    const void *body, uint32_t len)
{
    uint32_t base = iop->addr[seq];

    memset(_mock_flash, 0xFF, sizeof(_mock_flash));
    mock_image_put_header(iop->addr[0] - iop->bl_size, IMAGE_BOOT_ID, 0x100, iop->bl_size);
    mock_image_put_header(base, IMAGE_APP_ID, len, iop->bl_size + 0xB000);
    memcpy(&_mock_flash[base + IMAGE_HEADER_SIZE], body, len);
    mock_image_put_header(base + 0xB000, IMAGE_APP_XIP_ID, 0x100, IMAGE_INVALID_ADDR);
}
