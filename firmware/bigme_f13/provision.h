#pragma once

#if HOKKU_BIGME_F13 && !HOKKU_TRIAL
/* Set only by the production sysinfo hook, before the SDK starts WLAN. */
int f13_provision_ready(void);

/* Caller admits/serializes the command and reconnects on success. The only
 * text argument is a screen URL. 0 means both stores verified, not DHCP. */
int f13_provision_receive(const char *args);
int f13_url_valid(const char *url);
#endif
