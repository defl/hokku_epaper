#pragma once
/* Mock flash: a byte array covering [0, _MOCK_FLASH_SIZE); reads past it fail
 * like a read error. Erased flash reads 0xFF (tests fill it). */
#include <stdint.h>
#include <string.h>

#define _MOCK_FLASH_SIZE 0x310000U
static uint8_t  _mock_flash[_MOCK_FLASH_SIZE];
static int      _mock_flash_reads;

static inline uint32_t flash_read(uint32_t flash, uint32_t addr, void *buf, uint32_t size)
{
    (void)flash;
    _mock_flash_reads++;
    if (addr >= _MOCK_FLASH_SIZE || size > _MOCK_FLASH_SIZE - addr)
        return 0;
    memcpy(buf, &_mock_flash[addr], size);
    return size;
}
