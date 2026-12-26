#ifndef SO2_FOG_SETTINGS_H
#define SO2_FOG_SETTINGS_H
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Parse the complete bridge value; locale, exponents, NaN, whitespace and
 * trailing fields cannot silently change fog controls. */
static inline int so2_fog_decimal(const char **cursor, float *value) {
    const char *p = *cursor, *first = p;
    int digits = 0, dots = 0;
    while ((*p >= '0' && *p <= '9') || *p == '.') {
        if (*p == '.') ++dots;
        else ++digits;
        if (p - first >= 12 || dots > 1) return 0;
        ++p;
    }
    if (!digits || p == first || p[-1] == '.') return 0;
    char number[16];
    const size_t length = (size_t)(p - first);
    memcpy(number, first, length);
    number[length] = 0;
    *value = strtof(number, NULL);
    if (!isfinite(*value)) return 0;
    *cursor = p;
    return 1;
}

static inline int so2_fog_parse_settings(const char *text, float *intensity,
                                         float *distance) {
    static const char prefix[] = "intensity=";
    static const char separator[] = ";distance=";
    if (strncmp(text, prefix, sizeof(prefix) - 1)) return 0;
    const char *p = text + sizeof(prefix) - 1;
    if (!so2_fog_decimal(&p, intensity) ||
        strncmp(p, separator, sizeof(separator) - 1)) return 0;
    p += sizeof(separator) - 1;
    if (!so2_fog_decimal(&p, distance) || *p) return 0;
    return *intensity >= 0.f && *intensity <= 1.f &&
           *distance >= 5.f && *distance <= 60.f;
}
#endif
