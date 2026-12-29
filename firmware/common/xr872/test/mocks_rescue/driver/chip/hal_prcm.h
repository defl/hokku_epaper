#pragma once
#include <stdint.h>
#define PRCM_BOOT_MAGIC             0xFFA55A00U  /* as in the SDK hal_prcm.h */
#define PRCM_BOOT_VAL_WDG_SYS_RST   1
#define PRCM_BOOT_VAL_HIBERNATION   4
#define PRCM_BOOT_FLAG(v)           (PRCM_BOOT_MAGIC | (v))
#define PRCM_CPUA_BOOT_FLAG_MASK    0xFU
typedef enum { PRCM_CPUA_BOOT_FROM_COLD_RESET = 0, PRCM_CPUA_BOOT_FROM_SYS_UPDATE = 2 } PRCM_CPUABootFlag;
static int      _mock_boot_arg_reads;
static uint32_t _mock_boot_arg;
static int      _mock_boot_flag_set = -1;
/* The flag register as the next reset sees it; _mock_boot_flag_stuck >= 0
 * models a register that ignores writes and always reads that value. */
static uint32_t _mock_boot_flag_reg;
static int      _mock_boot_flag_stuck = -1;
static inline uint32_t HAL_PRCM_GetCPUABootArg(void) { _mock_boot_arg_reads++; return _mock_boot_arg; }
static inline void HAL_PRCM_SetCPUABootArg(uint32_t a) { _mock_boot_arg = a; }
static inline void HAL_PRCM_SetCPUABootFlag(PRCM_CPUABootFlag f)
{
    _mock_boot_flag_set = (int)f;
    if (_mock_boot_flag_stuck < 0)
        _mock_boot_flag_reg = (uint32_t)f;
}
static inline uint32_t HAL_PRCM_GetCPUABootFlag(void)
{
    return _mock_boot_flag_stuck >= 0 ? (uint32_t)_mock_boot_flag_stuck : _mock_boot_flag_reg;
}
static inline void HAL_PRCM_ForceSys3Reset(void) { }
static inline void HAL_PRCM_EnableCPUWClk(uint32_t e) { (void)e; }
