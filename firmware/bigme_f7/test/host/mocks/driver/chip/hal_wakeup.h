#pragma once
#include <stdint.h>

#define PM_WAKEUP_SRC_WKTIMER (1U << 10)

/* ── Controllable/recording mock state ──────────────────────────────────── */
static uint32_t _mock_wakeup_event;      /* what HAL_Wakeup_GetEvent() returns */
static uint32_t _mock_wakeup_timer_sec;  /* last value passed to SetTimer_Sec */

static inline uint32_t HAL_Wakeup_GetEvent(void) { return _mock_wakeup_event; }
/* Real macro is HAL_Wakeup_SetTimer((sec) * HAL_GetLFClock()); the mock just
 * records the seconds argument directly — hokku_hibernate's clamping logic
 * (5..60000) is what's under test, not the underlying timer-tick conversion. */
static inline void HAL_Wakeup_SetTimer_Sec(uint32_t sec) { _mock_wakeup_timer_sec = sec; }

typedef enum {
    WKUPIO_WK_MODE_FALLING_EDGE = 0U,
    WKUPIO_WK_MODE_RISING_EDGE  = 1U,
} WKUPIO_WK_MODE;

static uint32_t _mock_wakeup_io_en;      /* bit per armed wakeup IO */
static uint32_t _mock_wakeup_io_rising;  /* bit per IO armed for the rising edge */
static uint32_t _mock_wakeup_io_pull;    /* pull of the last armed IO */

static inline void HAL_Wakeup_SetIO(uint32_t pn, WKUPIO_WK_MODE mode, uint32_t pull)
{
    _mock_wakeup_io_en |= 1U << pn;
    if (mode == WKUPIO_WK_MODE_RISING_EDGE)
        _mock_wakeup_io_rising |= 1U << pn;
    else
        _mock_wakeup_io_rising &= ~(1U << pn);
    _mock_wakeup_io_pull = pull;
}
