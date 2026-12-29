#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "frame_proto.h"

/* F13 binary UART packet: two byte counts, two zero-padded fields and an
 * unaligned little-endian CRC32. Never put either field in the command line. */
enum {
    JOIN_SSID = 2,
    JOIN_PSK = JOIN_SSID + 32,
    JOIN_CRC = JOIN_PSK + 64,
    JOIN_BYTES = JOIN_CRC + 4
};

static inline int join_field_valid(const uint8_t *field, unsigned len, unsigned width)
{
    for (unsigned i = 0; i < width; ++i) {
        if ((field[i] != 0) != (i < len))
            return 0;
    }
    return 1;
}

static inline int join_fields_valid(const uint8_t *packet)
{
    return packet[0] >= 1 && packet[0] <= 32 && packet[1] >= 8 && packet[1] <= 63 &&
           join_field_valid(packet + JOIN_SSID, packet[0], 32) &&
           join_field_valid(packet + JOIN_PSK, packet[1], 64);
}

static inline int join_packet_valid(const uint8_t *packet)
{
    const uint8_t *crc = packet + JOIN_CRC;
    uint32_t expected = (uint32_t)crc[0] | (uint32_t)crc[1] << 8 |
                        (uint32_t)crc[2] << 16 | (uint32_t)crc[3] << 24;
    return join_fields_valid(packet) && frame_proto_crc32(0, packet, JOIN_CRC) == expected;
}

static inline void join_wipe(void *data, size_t size)
{
    /* An ordinary memset of a dead stack object could be optimized away. */
    volatile uint8_t *p = data;
    while (size--)
        *p++ = 0;
}

/* Installed 1.2.5 guarded record. Its CRC covers the URL and credential
 * fields instead of storing the wire checksum. Integrity, not encryption. */
#define GUARD_ADDR  0x500000U
#define GUARD_MAGIC 0x4A333146U  /* F13J, little endian */
enum { GUARD_SECTOR = 4096, GUARD_VERSION = 1, GUARD_URL = 64 };

typedef struct guarded_record {
    uint32_t magic;
    uint8_t version;
    uint8_t url_len;
    char url[GUARD_URL];
    uint8_t fields[JOIN_CRC];
    uint32_t crc;
} guarded_record_t;

_Static_assert(offsetof(guarded_record_t, fields) == 70 && offsetof(guarded_record_t, crc) == 168 &&
               sizeof(guarded_record_t) == 172, "F13J disk format changed");

static inline uint32_t guarded_crc(const guarded_record_t *record)
{
    return frame_proto_crc32(0, (const uint8_t *)record, offsetof(guarded_record_t, crc));
}

static inline int guarded_header_valid(const guarded_record_t *record)
{
    return record->magic == GUARD_MAGIC && record->version == GUARD_VERSION &&
           record->url_len < sizeof(record->url) &&
           join_field_valid((const uint8_t *)record->url, record->url_len, sizeof(record->url));
}

static inline int guarded_record_valid(const guarded_record_t *record)
{
    return guarded_header_valid(record) && record->crc == guarded_crc(record) &&
           join_fields_valid(record->fields);
}
