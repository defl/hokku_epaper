/*
 * Host tests for common/xr872/image_target.c: the slot window and the walk an
 * OTA runs over a freshly written slot before selecting it. Against the shared
 * SDK mocks (mocks/) with images laid out by mock_image.h.
 */
#include <stdio.h>
#include <string.h>

#include "mocks/image/image.h"
#include "mocks/image/flash.h"
#include "mock_image.h"

#include "../../all/image_marker.c"
#include "../image_target.c"

static int g_pass, g_fail;
#define CHECK(c, name) do { if (c) { printf("PASS  %s\n", name); g_pass++; } \
                            else { printf("FAIL  %s\n", name); g_fail++; } } while (0)

static const char IMG[] = "code\0HOKKU_TARGET:bigme_f13;\0HOKKU_TRIAL:0;\0tail";

static int check(const image_ota_param_t *iop, image_seq_t seq, hokku_marker_verdict_t *v)
{
    *v = (hokku_marker_verdict_t)-1;
    return hokku_image_check_target(iop, seq, "bigme_f13", true, v);
}

static section_header_t *hdr(uint32_t at) { return (section_header_t *)&_mock_flash[at]; }

int main(void)
{
    image_ota_param_t iop;
    hokku_marker_verdict_t v;
    uint32_t s, e;

    mock_image_layout(&iop);
    CHECK(hokku_slot_window(&iop, 0, &s, &e) == 0 && s == 0x8000 && e == 0x17F000,
          "window: slot 0 ends below the boot cfg at 0x180000");
    CHECK(hokku_slot_window(&iop, 1, &s, &e) == 0 && s == 0x181000 && e == 0x2F8000,
          "window: slot 1");
    CHECK(hokku_slot_window(NULL, 0, &s, &e) != 0 && hokku_slot_window(&iop, 2, &s, &e) != 0,
          "window: no header / bad seq");
    iop.img_max_size = 0x5fc;
    CHECK(hokku_slot_window(&iop, 1, &s, &e) == 0 && e == HOKKU_SLOT_CEILING,
          "window: a slot 1 ending exactly at the ceiling is accepted");
    iop.img_max_size = 0x5fd;
    CHECK(hokku_slot_window(&iop, 1, &s, &e) != 0, "window: 1 KB past the ceiling is refused");
    mock_image_layout(&iop);
    iop.addr[1] = IMAGE_INVALID_ADDR;
    CHECK(hokku_slot_window(&iop, 1, &s, &e) != 0, "window: unset slot address");
    mock_image_layout(&iop);
    iop.img_max_size = IMAGE_INVALID_SIZE;
    CHECK(hokku_slot_window(&iop, 0, &s, &e) != 0, "window: unset image size");
    mock_image_layout(&iop);
    iop.addr[0] = 0x4000;
    CHECK(hokku_slot_window(&iop, 0, &s, &e) != 0, "window: slot inside the bootloader");

    mock_image_layout(&iop);
    for (image_seq_t seq = 0; seq < 2; seq++) {
        mock_image_write(&iop, seq, IMG, sizeof(IMG));
        CHECK(check(&iop, seq, &v) == 0 && v == HOKKU_MARKER_OK,
              seq ? "walk: slot 1 image found via the bootloader's next_addr"
                  : "walk: slot 0 image found via the bootloader's next_addr");
    }

    /* The app section after another section (chain followed). */
    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    memmove(&_mock_flash[0x181000 + 0x200], &_mock_flash[0x181000], 0x100);
    mock_image_put_header(0x181000, 0xB4FF4B00u, 0x10, 0x8000 + 0x200);
    CHECK(check(&iop, 1, &v) == 0 && v == HOKKU_MARKER_OK, "walk: follows next_addr to the app");

    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    hdr(0)->header_chksum = 0xDEAD;
    CHECK(check(&iop, 1, &v) != 0, "walk: a corrupt bootloader header is refused");

    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    hdr(0)->id = IMAGE_APP_ID;
    CHECK(check(&iop, 1, &v) != 0, "walk: the chain must start at a bootloader header");

    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    hdr(0x181000)->attribute = IMAGE_ATTR_FLAG_COMPRESS;
    CHECK(check(&iop, 1, &v) != 0, "walk: a compressed app section is refused (cannot be scanned)");

    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    hdr(0x181000)->body_len = HOKKU_SLOT_CEILING - 0x181000;
    CHECK(check(&iop, 1, &v) != 0, "walk: an app body running past the slot is refused");

    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    hdr(0x181000)->id = IMAGE_APP_XIP_ID;
    hdr(0x181000)->next_addr = 0x8000;            /* points back at itself */
    CHECK(check(&iop, 1, &v) != 0, "walk: a chain that does not move forward is refused");

    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    hdr(0)->next_addr = 0x8000 + (HOKKU_SLOT_CEILING - 0x181000);
    CHECK(check(&iop, 1, &v) != 0, "walk: a next_addr leaving the slot is refused");

    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    hdr(0)->next_addr = 0x100;                    /* below bl_size: would underflow */
    CHECK(check(&iop, 1, &v) != 0, "walk: a next_addr inside the bootloader is refused");

    mock_image_write(&iop, 1, IMG, sizeof(IMG));
    hdr(0x181000)->id = IMAGE_APP_XIP_ID;         /* no app section in the chain */
    CHECK(check(&iop, 1, &v) != 0, "walk: no app section is refused");

    {
        static const char f7[] = "HOKKU_TARGET:bigme_f7;\0HOKKU_TRIAL:0;\0";
        mock_image_write(&iop, 0, f7, sizeof(f7));
        CHECK(check(&iop, 0, &v) == 0 && v == HOKKU_MARKER_FOREIGN,
              "walk: the verdict comes from the markers in the app section");
    }

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
