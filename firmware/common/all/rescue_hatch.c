// Early rescue hatch matcher — see rescue_hatch.h.
#include "rescue_hatch.h"

#include <string.h>

// Streaming match with fallback: on a mismatch, keep the longest suffix of what
// was matched (plus the new byte) that is still a prefix of the magic. The magic
// is short, so the naive search is cheap and needs no precomputed table.
bool hokku_rescue_feed(hokku_rescue_matcher_t *m, uint8_t byte)
{
    static const char magic[] = HOKKU_RESCUE_MAGIC;
    size_t n = m->matched;

    if (n < HOKKU_RESCUE_MAGIC_LEN && (uint8_t)magic[n] == byte) {
        m->matched = n + 1;
    } else {
        // Candidate text = magic[0..n) + byte; find its longest proper suffix
        // that is a prefix of the magic.
        size_t k;
        m->matched = 0;
        for (k = n; k > 0; k--) {
            // suffix of length k: magic[n-k+1 .. n) + byte
            if ((uint8_t)magic[k - 1] == byte &&
                memcmp(magic, magic + (n - k + 1), k - 1) == 0) {
                m->matched = k;
                break;
            }
        }
    }
    if (m->matched == HOKKU_RESCUE_MAGIC_LEN) {
        m->matched = 0;
        return true;
    }
    return false;
}
