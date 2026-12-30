#pragma once

#if HOKKU_GUARDED
#if !HOKKU_TRIAL_NETWORK || !HOKKU_TRIAL || !HOKKU_BIGME_F13
#error "Guarded installation requires the F13 network trial's protected boot path"
#endif

/* Boot owns the station and panel until it returns control to the console. */
void guarded_boot(void);
int guarded_idle(void);
int guarded_command(const char *command);
#endif
