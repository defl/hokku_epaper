#pragma once
#include <stdint.h>

static inline int parse_frame_crc(const char *args, uint32_t *crc)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        char c = args[i];
        unsigned digit;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return 0;
        value = (value << 4) | digit;
    }
    *crc = value;
    return args[8] == '\0';
}

static inline int f13_valid_pair(uint8_t b)
{
    unsigned hi = b >> 4, lo = b & 15;
    return hi <= 6 && hi != 4 && lo <= 6 && lo != 4;
}
