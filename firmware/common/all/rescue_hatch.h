// Early rescue hatch: the byte matcher (pure C, no platform headers).
//
// A screen whose only way into its chip's download mode runs through its own
// firmware (the XR872 Bigme screens: `upgrade` on the console) needs a way in that
// does not depend on the rest of the firmware booting. The hatch listens on the
// console UART for a short window at the very start of boot and, when it sees
// HOKKU_RESCUE_MAGIC, reboots into the download mode. The window and the reboot
// are per SoC (common/xr872/hokku_app.c, platform_init_level0); this is only the
// matcher, so it can be tested on the host.
//
// The magic is plain ASCII, long enough that line noise, a boot log echoed back
// or another tool's traffic (the XR872 BROM sync 0x55, the OEM's `upgrade`) can
// never produce it. Host side: send it in a loop on the console UART (115200
// 8N1) while the unit powers up. From tenRabbits' Bigme F7 Pro port.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HOKKU_RESCUE_MAGIC      "hokku:rescue:brom"
#define HOKKU_RESCUE_MAGIC_LEN  (sizeof(HOKKU_RESCUE_MAGIC) - 1)

// Reply the device sends when the magic matched, right before it reboots.
#define HOKKU_RESCUE_ACK        "hokku:rescue:ok"

typedef struct {
    size_t matched;  // bytes of the magic matched so far
} hokku_rescue_matcher_t;

static inline void hokku_rescue_reset(hokku_rescue_matcher_t *m)
{
    m->matched = 0;
}

// Feed one received byte. Returns true exactly when this byte completes the
// magic (anywhere in the stream: leading garbage, a partial match that breaks
// off and restarts, and back-to-back repeats are all fine). After a match the
// matcher starts over.
bool hokku_rescue_feed(hokku_rescue_matcher_t *m, uint8_t byte);
