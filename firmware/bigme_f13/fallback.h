#pragma once

#include "image/image.h"

/* Production, usable before XIP. Pass the live image_get_ota_param() object.
 * Checks geometry, AWIH checksums and identity, not authenticity. Only allow
 * the original slot-0 image as a boot fallback, never as an OTA target. */
int f13_valid_slot(const image_ota_param_t *iop, image_seq_t seq, int allow_factory);

/* Discriminate OEM from production AFTER f13_valid_slot(iop, 0, 1). */
int f13_factory_slot(const image_ota_param_t *iop);

/* Independent of image validity. Missing/torn state or a pending peer fails
 * closed. A USB-repaired exact clone can be recognized without the journal. */
int f13_peer_trusted(image_seq_t peer);
int f13_same_application(const image_ota_param_t *iop);
