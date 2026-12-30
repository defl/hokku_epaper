#pragma once

#include <string.h>

static inline int f13_decimal(const char **p, unsigned limit, unsigned *out)
{
    const char *s = *p;
    unsigned n = 0;
    if (*s < '0' || *s > '9' || (*s == '0' && s[1] >= '0' && s[1] <= '9'))
        return 0;
    do {
        n = n * 10 + (*s++ - '0');
        if (n > limit)
            return 0;
    } while (*s >= '0' && *s <= '9');
    *out = n;
    *p = s;
    return 1;
}

static inline int f13_lan_ipv4(const char **host)
{
    const char *s = *host;
    unsigned ip[4];
    for (unsigned i = 0; i < 4; ++i) {
        if (!f13_decimal(&s, 255, &ip[i]) || (i < 3 && *s++ != '.'))
            return 0;
    }
    if (!(*s == ':' || *s == '/') ||
        !(ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) ||
          (ip[0] == 192 && ip[1] == 168)))
        return 0;
    *host = s;
    return 1;
}

static inline int f13_hostname(const char **host)
{
    const char *s = *host;
    for (;;) {
        const char *label = s;
        int letters_only = 1;
        while (*s && *s != '.' && *s != ':' && *s != '/') {
            if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z'))) {
                if (*s != '-' && (*s < '0' || *s > '9'))
                    return 0;
                letters_only = 0;
            }
            ++s;
        }
        if (s == label || s - label > 63 || *label == '-' || s[-1] == '-')
            return 0;
        if (*s != '.') {
            /* No numeric/hex final labels masquerading as IPv4. */
            if (label == *host || !letters_only || s - label < 2)
                return 0;
            *host = s;
            return 1;
        }
        ++s;
    }
}

/* Trials and the original F13J record accept RFC1918 dotted decimal only.
 * Production also accepts DNS labels. Neither permits URL credentials. */
static inline int f13_screen_url(const char *s, int allow_dns)
{
    unsigned port;
    if (!s || strncmp(s, "http://", 7) != 0)
        return 0;
    s += 7;
    if (!f13_lan_ipv4(&s) && !(allow_dns && f13_hostname(&s)))
        return 0;
    if (*s == ':') {
        ++s;
        if (!f13_decimal(&s, 65535, &port) || !port)
            return 0;
    }
    return strcmp(s, "/hokku/screen/") == 0;
}
