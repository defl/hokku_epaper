#pragma once
typedef enum { SYS_POWERON = 0, SYS_HIBERNATION, SYS_REBOOT } SystemStartupState;
static SystemStartupState _mock_startup_state;
static inline SystemStartupState SysGetStartupState(void) { return _mock_startup_state; }
