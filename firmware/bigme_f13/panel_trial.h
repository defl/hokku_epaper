#pragma once

#if HOKKU_TRIAL_PANEL == 1
#if HOKKU_TRIAL != 1 || !HOKKU_BIGME_F13
#error "The panel trial requires a Bigme F13 trial image"
#endif

/* Set by hokku_app.c only after verified fallback and watchdog shutdown. */
int hokku_trial_panel_ready(void);

/* SDK command tail after "frame ": exactly eight hexadecimal CRC32 digits.
 * Returns 0 on refresh, -1 after reporting an abort, or INVALID for the SDK
 * to report a syntax error without touching the panel. */
#define HOKKU_TRIAL_FRAME_INVALID (-2)
int hokku_trial_panel_frame(const char *args);
#endif
