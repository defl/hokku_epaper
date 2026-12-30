#pragma once

#if HOKKU_TRIAL_NETWORK
#if HOKKU_TRIAL != 1 || HOKKU_BIGME_F13 != 1
#error "The network trial requires a Bigme F13 trial image"
#endif

/* Rechecks the fallback selector after guard shutdown (hokku_app.c). */
int hokku_trial_io_ready(void);

/* A return of 0 means the station accepted the RAM configuration, not that
 * association or DHCP has completed. Failure is reported on the UART as well. */
int hokku_trial_join(void);
int hokku_trial_online(void);

#if HOKKU_GUARDED
/* Only the explicit save command may provision the private flash sector.
 * Both functions return 0 when association has started, not when online.
 * Load is silent and returns only the validated screen URL. */
int hokku_guarded_save(const char *url);
int hokku_guarded_load(char url[64]);
#endif
#endif
