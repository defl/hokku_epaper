// Unit tests for the firmware image identity markers (image_marker.c). Pure C.
#include "test_harness.h"

#include <string.h>

#include "../image_marker.c"

// Feed a byte image (may contain NULs) in chunks of `chunk` bytes.
static hokku_marker_verdict_t scan(const char *id, const void *img, size_t n, size_t chunk,
                                   bool require_own, hokku_marker_scan_t *out)
{
    hokku_marker_scan_t s;
    const uint8_t *p = (const uint8_t *)img;

    hokku_marker_scan_init(&s, id);
    for (size_t off = 0; off < n; off += chunk)
        hokku_marker_scan_feed(&s, p + off, (n - off < chunk) ? n - off : chunk);
    if (out)
        *out = s;
    return hokku_marker_verdict(&s, require_own);
}

#define IMG(lit) lit, sizeof(lit)   /* includes the literal's final NUL */

int main(void)
{
    hokku_marker_scan_t s;

    CHECK(strcmp(HOKKU_MARKER_TARGET("bigme_f13"), "HOKKU_TARGET:bigme_f13;") == 0,
          "marker: target string format");
    CHECK(strcmp(HOKKU_MARKER_TRIAL(0), "HOKKU_TRIAL:0;") == 0 &&
          strcmp(HOKKU_MARKER_TRIAL(1), "HOKKU_TRIAL:1;") == 0, "marker: trial string format");

    /* A production image for the right screen, markers among other rodata. */
    static const char prod[] = "\x7f" "ELFjunk\0hokku: OTA start\0HOKKU_TARGET:bigme_f13;\0"
                               "\xff\xff\0HOKKU_TRIAL:0;\0tail";
    for (size_t chunk = 1; chunk <= sizeof(prod); chunk++) {
        if (scan("bigme_f13", prod, sizeof(prod), chunk, true, NULL) != HOKKU_MARKER_OK) {
            CHECK(0, "marker: production image accepted at every chunk size");
            goto chunks_done;
        }
    }
    CHECK(1, "marker: production image accepted at every chunk size");
chunks_done:

    CHECK(scan("bigme_f13", IMG("HOKKU_TARGET:bigme_f7;\0HOKKU_TRIAL:0;"), 7, true, NULL) ==
          HOKKU_MARKER_FOREIGN, "marker: F7 image refused by the F13");
    CHECK(scan("bigme_f7", IMG("HOKKU_TARGET:bigme_f13;\0HOKKU_TRIAL:0;"), 5, false, NULL) ==
          HOKKU_MARKER_FOREIGN, "marker: F13 image refused by the F7 (even without require_own)");
    CHECK(scan("bigme_f13", IMG("HOKKU_TARGET:bigme_f13;\0HOKKU_TRIAL:1;"), 3, true, NULL) ==
          HOKKU_MARKER_TRIAL, "marker: trial image refused");
    CHECK(scan("bigme_f7", IMG("HOKKU_TARGET:bigme_f7;\0HOKKU_TRIAL:1;"), 3, false, NULL) ==
          HOKKU_MARKER_TRIAL, "marker: trial image refused without require_own");
    CHECK(scan("bigme_f13", IMG("no markers here\0at all"), 4, true, NULL) == HOKKU_MARKER_MISSING,
          "marker: unmarked image refused when required");
    CHECK(scan("bigme_f7", IMG("no markers here\0at all"), 4, false, NULL) == HOKKU_MARKER_OK,
          "marker: unmarked (pre-marker) image allowed when not required");
    CHECK(scan("bigme_f13", IMG("HOKKU_TARGET:bigme_f13;"), 64, true, NULL) == HOKKU_MARKER_MISSING,
          "marker: target alone without the production trial marker is not enough");
    CHECK(scan("bigme_f13", IMG("HOKKU_TARGET:bigme_f13;\0HOKKU_TRIAL:0;\0HOKKU_TARGET:bigme_f7;"),
               9, true, NULL) == HOKKU_MARKER_FOREIGN, "marker: own plus foreign is foreign");

    /* Not a marker: no NUL right after it, wrong case, prefix of the id, bad chars. */
    static const char near[] = "HOKKU_TARGET:bigme_f13;x\0HOKKU_TARGET:bigme_f13\0"
                               "hokku_target:bigme_f13;\0HOKKU_TARGET:;\0HOKKU_TARGET:Bigme;\0"
                               "HOKKU_TRIAL:2;\0HOKKU_TRIAL:;\0HOKKU_TRIAL:0\0HOKKU_TRIAL:1;x\0";
    scan("bigme_f13", near, sizeof(near), 2, true, &s);
    CHECK(s.own == 0 && s.foreign == 0 && s.trial0 == 0 && s.trial1 == 0,
          "marker: malformed near-misses are not markers");

    /* Exactly at the id limit, and one past it. */
    static const char lim[] = "HOKKU_TARGET:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa;\0"      /* 32 */
                              "HOKKU_TARGET:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa;\0";    /* 33 */
    scan("bigme_f13", lim, sizeof(lim), 11, false, &s);
    CHECK(s.foreign == 1, "marker: 32-char id counts, 33-char id does not");

    /* A long string that only ends in a marker still counts (tail match). */
    static const char longs[] = "................................................................"
                                "HOKKU_TARGET:bigme_f13;\0HOKKU_TRIAL:0;";
    scan("bigme_f13", longs, sizeof(longs), 13, true, &s);
    CHECK(s.own == 1 && s.trial0 == 1, "marker: marker at the end of a long string");

    CHECK(scan("bigme_f13", "", 0, 1, true, NULL) == HOKKU_MARKER_MISSING,
          "marker: empty input is missing");

    TEST_MAIN_END();
}
