#pragma once

#if HOKKU_BIGME_F13 && !HOKKU_TRIAL
/* After platform_init, before loading the production config or connecting.
 * Returns 0 on success (including no migration), -1 on storage failure. */
int f13_provision_prepare(void);

/* Caller admits/serializes the command and reconnects on success. The only
 * text argument is a screen URL. 0 means both stores verified, not DHCP. */
int f13_provision_receive(const char *args);
int f13_url_valid(const char *url);
#endif
