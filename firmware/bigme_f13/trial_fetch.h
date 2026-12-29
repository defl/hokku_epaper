#pragma once

#if HOKKU_TRIAL_NETWORK
#if HOKKU_TRIAL != 1 || HOKKU_BIGME_F13 != 1
#error "The network trial requires a Bigme F13 trial image"
#endif

/* Console only: probe takes a URL, show takes eight CRC32 digits and a URL.
 * Returns 0 for a complete probe or successful refresh, -1 on failure. */
int hokku_trial_fetch(const char *args, int display);
#endif
