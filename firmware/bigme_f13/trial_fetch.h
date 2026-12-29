#pragma once

#if HOKKU_TRIAL_NETWORK
#if HOKKU_TRIAL != 1 || HOKKU_BIGME_F13 != 1
#error "The network trial requires a Bigme F13 trial image"
#endif

/* Only a canonical private IPv4 HTTP URL for /hokku/screen/. */
int hokku_trial_url_valid(const char *url);

/* Console only: probe takes a URL, show takes eight CRC32 digits and a URL.
 * Returns 0 for a complete probe or successful refresh, -1 on failure. */
int hokku_trial_fetch(const char *args, int display);

#if HOKKU_GUARDED
/* One scheduled GET. Returns 0 after refresh, 1 for KEEP (404/503), -1 on
 * failure. Writes the parsed X-Sleep-Seconds or zero to sleep_s. */
int hokku_guarded_fetch(const char *url, unsigned *sleep_s);
#endif
#endif
