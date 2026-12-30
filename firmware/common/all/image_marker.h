// Firmware image identity markers (pure C, no platform headers).
//
// Every XR872 hokku image carries two NUL-terminated ASCII markers in its
// SRAM-loaded app section (firmware/common/xr872/hokku_app.c):
//   "HOKKU_TARGET:<board id>;"   which screen the image was built for
//   "HOKKU_TRIAL:0;" / "...:1;"  production build, or a no-writes trial build
// Before an OTA selects a freshly written slot, the firmware scans that slot's
// app section with this scanner and refuses an image built for another screen
// or a trial image (firmware/common/xr872/image_target.c). The markers are
// plain data, so the scanner works on any byte stream fed in arbitrary chunks.
//
// A marker counts only when it is well formed and directly followed by its
// NUL: the board id is 1..HOKKU_MARKER_ID_MAX of [a-z0-9_]. Anything else
// (a log line that happens to mention a prefix, a truncated copy) is ignored.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HOKKU_MARKER_TARGET_PREFIX  "HOKKU_TARGET:"
#define HOKKU_MARKER_TRIAL_PREFIX   "HOKKU_TRIAL:"
#define HOKKU_MARKER_ID_MAX         32

// The marker strings for a build, e.g. HOKKU_MARKER_TARGET("bigme_f13")
// -> "HOKKU_TARGET:bigme_f13;" and HOKKU_MARKER_TRIAL(0) -> "HOKKU_TRIAL:0;".
#define HOKKU_MARKER_TARGET(id)     HOKKU_MARKER_TARGET_PREFIX id ";"
#define HOKKU_MARKER_TRIAL_STR_(v)  #v
#define HOKKU_MARKER_TRIAL(v)       HOKKU_MARKER_TRIAL_PREFIX HOKKU_MARKER_TRIAL_STR_(v) ";"

// Longest marker text before its NUL: the target prefix, the id and ';'.
#define HOKKU_MARKER_WINDOW \
    (sizeof(HOKKU_MARKER_TARGET_PREFIX) - 1 + HOKKU_MARKER_ID_MAX + 1)

typedef struct {
    const char *want_id;     // the board id this firmware accepts
    unsigned    own;         // well-formed target markers naming want_id
    unsigned    foreign;     // well-formed target markers naming another id
    unsigned    trial0;      // "HOKKU_TRIAL:0;" markers
    unsigned    trial1;      // "HOKKU_TRIAL:1;" markers
    size_t      len;         // bytes in win (the tail of the current string)
    uint8_t     win[HOKKU_MARKER_WINDOW];
} hokku_marker_scan_t;

typedef enum {
    HOKKU_MARKER_OK,
    HOKKU_MARKER_FOREIGN,    // built for another screen
    HOKKU_MARKER_TRIAL,      // a trial build (never installed by OTA)
    HOKKU_MARKER_MISSING,    // a required marker is absent
} hokku_marker_verdict_t;

void hokku_marker_scan_init(hokku_marker_scan_t *s, const char *want_id);
void hokku_marker_scan_feed(hokku_marker_scan_t *s, const uint8_t *p, size_t n);

// The decision for the bytes fed so far:
//   - any foreign target marker -> FOREIGN; any trial marker -> TRIAL;
//   - require_own: no own target marker, or no "HOKKU_TRIAL:0;" -> MISSING.
// Without require_own an image with no markers at all passes (images built
// before the markers existed), but a marked foreign or trial image never does.
hokku_marker_verdict_t hokku_marker_verdict(const hokku_marker_scan_t *s, bool require_own);

const char *hokku_marker_verdict_str(hokku_marker_verdict_t v);
