/*
 * XR872 A/B slot geometry and the image identity check an OTA runs before it
 * selects a freshly written slot (common/all/image_marker.h for the markers).
 *
 * Shared by the XR872 screens. Everything here reads flash only.
 */
#ifndef HOKKU_XR872_IMAGE_TARGET_H
#define HOKKU_XR872_IMAGE_TARGET_H

#include <stdbool.h>
#include <stdint.h>

#include "image/image.h"
#include "image_marker.h"

/*
 * Absolute ceiling of the A/B app slots on every XR872 hokku screen: the end of
 * the area slot 1 may span (from 0x181000 with the shared boot header; its
 * img_max_size of 0x5dc K ends it at 0x2F8000, the header's 0x5fc K would end
 * it here). Nothing at or above it is an app slot, whatever a boot header or
 * a board's sysinfo address says: the OEM sysinfo record and picture banks
 * start here. Deliberately NOT PRJCONF_SYSINFO_ADDR, which a board may move.
 */
#define HOKKU_SLOT_CEILING  0x300000U

/* Most sections an image chain may have before the walk gives up. The shared
 * image.cfg has six (boot, app, app_xip, wlan_bl, wlan_fw, wlan_sdd). */
#define HOKKU_IMAGE_MAX_SECTIONS  16U

/*
 * The flash window [*start, *end) of slot `seq` per the boot header, or -1
 * when it is not a sane app slot: no header, seq out of range, unset address
 * or size, starting inside the bootloader, wrapping, or ending past
 * HOKKU_SLOT_CEILING. Valid for either slot, so both A/B directions pass.
 */
int hokku_slot_window(const image_ota_param_t *iop, image_seq_t seq,
                      uint32_t *start, uint32_t *end);

/*
 * Scan the app section (IMAGE_APP_ID: the SRAM-loaded code and rodata, the
 * section that carries the markers) of the image in slot `seq` and decide with
 * hokku_marker_verdict(want_id, require_own). The section chain is walked from
 * the slot start with every header checked (image_check_header) and every
 * address kept inside the slot window. Returns 0 with *verdict set, or -1 when
 * the slot or its chain is unusable (then the image must not be selected).
 */
int hokku_image_check_target(const image_ota_param_t *iop, image_seq_t seq,
                             const char *want_id, bool require_own,
                             hokku_marker_verdict_t *verdict);

#endif /* HOKKU_XR872_IMAGE_TARGET_H */
