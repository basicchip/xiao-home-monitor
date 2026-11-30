// localtime.h -- standalone UTC -> local wall-clock conversion, no libc.
//
// Small replacement for newlib's localtime()/tzset() (which drags in _reent,
// environ and malloc, and isn't linked on bare-metal targets anyway). UTC is
// an UNSIGNED 32-bit Unix time, so this is good until 2106, not 2038.
//
// Timezone = a fixed standard-time offset plus a DST rule:
//   lt_tz_offset_min  minutes east of UTC, STANDARD time (EST = -300, CET = +60)
//   lt_dst_rule       LT_DST_NONE / LT_DST_US / LT_DST_EU
// Both default to 0 (plain UTC). BASIC sets them via TIMEZONE / DSTRULE.
//
// Northern-hemisphere rules only for now; add a case in lt_is_dst() for more.

#ifndef LOCALTIME_H
#define LOCALTIME_H

#include <stdint.h>

#define LT_DST_NONE 0
#define LT_DST_US   1   // 2nd Sun Mar 02:00 local -> 1st Sun Nov 02:00 local (US/Canada)
#define LT_DST_EU   2   // last Sun Mar 01:00 UTC  -> last Sun Oct 01:00 UTC

typedef struct {
    uint16_t year;   // e.g. 2026
    uint8_t  mon;    // 1-12
    uint8_t  mday;   // 1-31
    uint8_t  hour;   // 0-23
    uint8_t  min;    // 0-59
    uint8_t  sec;    // 0-59
    uint8_t  wday;   // 0 = Sunday .. 6 = Saturday
    uint16_t yday;   // 0-365
    uint8_t  isdst;  // 1 if DST offset applied
} lt_tm_t;

extern int32_t lt_tz_offset_min;
extern uint8_t lt_dst_rule;

// Days since 1970-01-01 for a civil date (m 1-12, d 1-31).
uint32_t lt_days_from_civil(uint32_t y, uint32_t m, uint32_t d);

// 1 if DST is in effect at this UTC instant under the current settings.
int lt_is_dst(uint32_t utc);

// Local wall-clock seconds (UTC + offset + DST), same epoch as utc.
uint32_t lt_local_seconds(uint32_t utc);

// Break utc into local calendar fields.
void lt_localtime(uint32_t utc, lt_tm_t *out);

#endif
