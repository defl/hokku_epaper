// Unit tests for the rescue-hatch matcher (rescue_hatch.c). Pure C.
#include "test_harness.h"

#include <string.h>

#include "rescue_hatch.c"

static int feed_str(hokku_rescue_matcher_t *m, const char *s, size_t n)
{
    int hits = 0;
    for (size_t i = 0; i < n; i++)
        if (hokku_rescue_feed(m, (uint8_t)s[i]))
            hits++;
    return hits;
}

#define FEED(m, lit) feed_str((m), (lit), sizeof(lit) - 1)

int main(void)
{
    hokku_rescue_matcher_t m;

    CHECK(HOKKU_RESCUE_MAGIC_LEN >= 8, "hatch: magic is at least 8 bytes");

    hokku_rescue_reset(&m);
    CHECK(FEED(&m, HOKKU_RESCUE_MAGIC) == 1, "hatch: exact magic matches once");

    hokku_rescue_reset(&m);
    CHECK(FEED(&m, "\x55\x55\x55garbage\r\nupgrade\n" HOKKU_RESCUE_MAGIC) == 1,
          "hatch: matches after leading garbage");

    hokku_rescue_reset(&m);
    CHECK(FEED(&m, "hokku:rescue:bro") == 0, "hatch: a prefix alone is no match");
    CHECK(FEED(&m, "x") == 0 && m.matched == 0, "hatch: a broken prefix resets");
    CHECK(FEED(&m, HOKKU_RESCUE_MAGIC) == 1, "hatch: a full magic after a broken one matches");

    /* A partial match that breaks off on a byte that itself starts the magic. */
    hokku_rescue_reset(&m);
    CHECK(FEED(&m, "hokku:hokku:rescue:brom") == 1, "hatch: restart inside a partial match");
    hokku_rescue_reset(&m);
    CHECK(FEED(&m, "hhokku:rescue:brom") == 1, "hatch: doubled first byte");
    hokku_rescue_reset(&m);
    CHECK(FEED(&m, "hokku:rescue:hokku:rescue:brom") == 1, "hatch: restart late in the magic");

    hokku_rescue_reset(&m);
    CHECK(FEED(&m, HOKKU_RESCUE_MAGIC HOKKU_RESCUE_MAGIC HOKKU_RESCUE_MAGIC) == 3,
          "hatch: back-to-back repeats each match");

    hokku_rescue_reset(&m);
    CHECK(FEED(&m, "HOKKU:RESCUE:BROM") == 0, "hatch: case matters");
    hokku_rescue_reset(&m);
    CHECK(FEED(&m, "hokku:rescue:bro\x00m") == 0, "hatch: an inserted NUL breaks it");

    /* Noise of every byte value never matches. */
    {
        int hits = 0;
        hokku_rescue_reset(&m);
        for (int r = 0; r < 64; r++)
            for (int b = 0; b < 256; b++)
                hits += hokku_rescue_feed(&m, (uint8_t)b);
        CHECK(hits == 0, "hatch: no match in a sweep of all byte values");
    }

    TEST_MAIN_END();
}
