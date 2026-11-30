// localtime.c -- see localtime.h. Pure 32-bit unsigned integer math (no
// 64-bit divides, so no libgcc __aeabi_uldivmod), no libc.
//
// Calendar conversions are Howard Hinnant's days_from_civil/civil_from_days
// (public domain), specialised for 1970..2106.

#include "localtime.h"

int32_t lt_tz_offset_min = 0;
uint8_t lt_dst_rule      = LT_DST_NONE;

uint32_t lt_days_from_civil(uint32_t y, uint32_t m, uint32_t d) {
    if (m <= 2) y--;
    uint32_t era = y / 400;
    uint32_t yoe = y - era * 400;
    uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(uint32_t z, uint32_t *y, uint32_t *m, uint32_t *d) {
    z += 719468;
    uint32_t era = z / 146097;
    uint32_t doe = z - era * 146097;
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp  = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = yoe + era * 400 + (*m <= 2);
}

static uint32_t wday(uint32_t days) { return (days + 4) % 7; }   // 1970-01-01 = Thursday

// nth (1-based) Sunday of month, or last Sunday if nth == 0
static uint32_t sunday_of(uint32_t y, uint32_t m, uint32_t nth) {
    if (nth == 0) {
        uint32_t last = lt_days_from_civil(m == 12 ? y + 1 : y, m == 12 ? 1 : m + 1, 1) - 1;
        return last - wday(last);
    }
    uint32_t first = lt_days_from_civil(y, m, 1);
    return first + (7 - wday(first)) % 7 + 7 * (nth - 1);
}

int lt_is_dst(uint32_t utc) {
    uint32_t std = utc + (uint32_t)(lt_tz_offset_min * 60);
    uint32_t y, m, d;
    civil_from_days(std / 86400u, &y, &m, &d);
    uint32_t off = (uint32_t)(lt_tz_offset_min * 60);
    uint32_t start, end;   // UTC instants
    switch (lt_dst_rule) {
    case LT_DST_US:   // 02:00 local standard -> 02:00 local daylight (= 01:00 standard)
        start = sunday_of(y, 3, 2)  * 86400u + 7200u - off;
        end   = sunday_of(y, 11, 1) * 86400u + 3600u - off;
        break;
    case LT_DST_EU:   // 01:00 UTC both ends
        start = sunday_of(y, 3, 0)  * 86400u + 3600u;
        end   = sunday_of(y, 10, 0) * 86400u + 3600u;
        break;
    default:
        return 0;
    }
    return utc >= start && utc < end;
}

uint32_t lt_local_seconds(uint32_t utc) {
    uint32_t s = utc + (uint32_t)(lt_tz_offset_min * 60);
    if (lt_is_dst(utc)) s += 3600u;
    return s;
}

void lt_localtime(uint32_t utc, lt_tm_t *out) {
    uint32_t s    = lt_local_seconds(utc);
    uint32_t days = s / 86400u;
    uint32_t sod  = s - days * 86400u;
    uint32_t y, m, d;
    civil_from_days(days, &y, &m, &d);
    out->year  = (uint16_t)y;
    out->mon   = (uint8_t)m;
    out->mday  = (uint8_t)d;
    out->hour  = (uint8_t)(sod / 3600u);
    out->min   = (uint8_t)((sod / 60u) % 60u);
    out->sec   = (uint8_t)(sod % 60u);
    out->wday  = (uint8_t)wday(days);
    out->yday  = (uint16_t)(days - lt_days_from_civil(y, 1, 1));
    out->isdst = (uint8_t)lt_is_dst(utc);
}
