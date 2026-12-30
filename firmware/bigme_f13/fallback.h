#pragma once

#include "image/image.h"
#include "state.h"

typedef enum {
    F13_SLOT_INVALID = 0,
    F13_SLOT_PRODUCTION,
    F13_SLOT_FACTORY
} f13_slot_kind_t;

/* Production, usable before XIP. Pass the live image_get_ota_param() object.
 * Checks geometry, AWIH checksums and identity, not authenticity. Only allow
 * the original slot-0 image as a boot fallback, never as an OTA target. */
f13_slot_kind_t f13_valid_slot(const image_ota_param_t *iop, image_seq_t seq, int allow_factory);

/* Bounded raw FDCM read, before SDK state loading. Only use *rec on success;
 * the caller must still compare the slot and the running build's tag. */
int f13_read_confirmation(hokku_state_t *rec);

/* A USB-repaired exact clone can be recognized without the journal. */
int f13_same_application(const image_ota_param_t *iop);
