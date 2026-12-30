// Firmware image identity markers — see image_marker.h.
#include "image_marker.h"

#include <string.h>

#define TARGET_PFX_LEN  (sizeof(HOKKU_MARKER_TARGET_PREFIX) - 1)
#define TRIAL_PFX_LEN   (sizeof(HOKKU_MARKER_TRIAL_PREFIX) - 1)

void hokku_marker_scan_init(hokku_marker_scan_t *s, const char *want_id)
{
    memset(s, 0, sizeof(*s));
    s->want_id = want_id;
}

static bool id_char(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

// A string just ended (NUL): does its tail, win[0..len), end in a marker?
static void scan_string_end(hokku_marker_scan_t *s)
{
    const uint8_t *w = s->win;
    size_t n = s->len;

    // "HOKKU_TRIAL:<0|1>;"
    if (n >= TRIAL_PFX_LEN + 2 && w[n - 1] == ';' &&
        memcmp(w + n - TRIAL_PFX_LEN - 2, HOKKU_MARKER_TRIAL_PREFIX, TRIAL_PFX_LEN) == 0) {
        if (w[n - 2] == '0')
            s->trial0++;
        else if (w[n - 2] == '1')
            s->trial1++;
        return;
    }

    if (n < TARGET_PFX_LEN + 2 || w[n - 1] != ';')
        return;
    {
        size_t id_len = 0;
        while (id_len < HOKKU_MARKER_ID_MAX && id_len + 1 < n && id_char(w[n - 2 - id_len]))
            id_len++;
        if (id_len == 0 || n < TARGET_PFX_LEN + id_len + 1)
            return;
        if (memcmp(w + n - 1 - id_len - TARGET_PFX_LEN, HOKKU_MARKER_TARGET_PREFIX,
                   TARGET_PFX_LEN) != 0)
            return;
        if (s->want_id != NULL && strlen(s->want_id) == id_len &&
            memcmp(w + n - 1 - id_len, s->want_id, id_len) == 0)
            s->own++;
        else
            s->foreign++;
    }
}

void hokku_marker_scan_feed(hokku_marker_scan_t *s, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (c == 0) {
            scan_string_end(s);
            s->len = 0;
            continue;
        }
        if (s->len == sizeof(s->win)) {
            // Keep only the tail a marker could still end in.
            memmove(s->win, s->win + 1, sizeof(s->win) - 1);
            s->len--;
        }
        s->win[s->len++] = c;
    }
}

hokku_marker_verdict_t hokku_marker_verdict(const hokku_marker_scan_t *s, bool require_own)
{
    if (s->foreign)
        return HOKKU_MARKER_FOREIGN;
    if (s->trial1)
        return HOKKU_MARKER_TRIAL;
    if (require_own && (s->own == 0 || s->trial0 == 0))
        return HOKKU_MARKER_MISSING;
    return HOKKU_MARKER_OK;
}

const char *hokku_marker_verdict_str(hokku_marker_verdict_t v)
{
    switch (v) {
    case HOKKU_MARKER_OK:      return "ok";
    case HOKKU_MARKER_FOREIGN: return "built for another screen";
    case HOKKU_MARKER_TRIAL:   return "trial build";
    case HOKKU_MARKER_MISSING: return "no marker for this screen";
    }
    return "?";
}
