#include "time_sync.h"
#include "netdbg.h"

#include <psprtc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static volatile int g_synced = 0;
static volatile int g_sync_tls = 0;
static volatile int64_t g_offset_ticks = 0; /* signed delta: server_utc - raw_utc */

static int parseMonth(const char *m) {
    static const char *names[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    for (int i = 0; i < 12; i++) {
        if (!strncasecmp(m, names[i], 3)) return i + 1;
    }
    return 0;
}

/* Parse IMF-fixdate: "Sun, 20 Dec 2026 12:14:00 GMT" */
static int parseHttpDate(const char *s, ScePspDateTime *dt) {
    if (!s || !dt) return -1;
    while (*s == ' ') s++;
    const char *comma = strchr(s, ',');
    if (comma) s = comma + 1;
    while (*s == ' ') s++;

    int day = 0, year = 0, hour = 0, min = 0, sec = 0;
    char mon[8] = "";
    if (sscanf(s, "%d %7s %d %d:%d:%d", &day, mon, &year, &hour, &min, &sec) != 6) {
        return -1;
    }
    int month = parseMonth(mon);
    if (month < 1 || month > 12) return -1;
    if (year < 2025 || year > 2099) return -1;
    if (day < 1 || day > 31) return -1;
    if (hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 60) return -1;

    memset(dt, 0, sizeof(*dt));
    dt->year = (unsigned short)year;
    dt->month = (unsigned short)month;
    dt->day = (unsigned short)day;
    dt->hour = (unsigned short)hour;
    dt->minute = (unsigned short)min;
    dt->second = (unsigned short)(sec > 59 ? 59 : sec);
    dt->microsecond = 0;
    return 0;
}

int timeSyncFromHttpDate(const char *date_hdr, int authenticated_tls) {
    ScePspDateTime server_utc;
    if (parseHttpDate(date_hdr, &server_utc) != 0) return -1;

    u64 server_tick = 0, raw_tick = 0;
    if (sceRtcGetTick(&server_utc, &server_tick) < 0) return -1;
    if (sceRtcGetCurrentTick(&raw_tick) < 0) return -1;

    int64_t new_off = (int64_t)server_tick - (int64_t)raw_tick;
    u64 freq = sceRtcGetTickResolution();
    int64_t prev_off = g_offset_ticks;
    int was_synced = g_synced;

    g_offset_ticks = new_off;
    g_sync_tls = authenticated_tls ? 1 : 0;
    g_synced = 1;

    long diff_sec = (long)((new_off - prev_off) / (int64_t)freq);
    if (!was_synced || diff_sec > 5 || diff_sec < -5) {
        long off_sec = (long)(new_off / (int64_t)freq);
        netdbgLog("time: synced via %s (%04d-%02d-%02d %02d:%02d:%02dZ, offset=%+lds)",
                  authenticated_tls ? "TLS Date" : "HTTP Date",
                  server_utc.year, server_utc.month, server_utc.day,
                  server_utc.hour, server_utc.minute, server_utc.second,
                  off_sec);
    }
    return 0;
}

void timeSyncGetLocal(ScePspDateTime *out) {
    if (!out) return;
    if (!g_synced) {
        sceRtcGetCurrentClockLocalTime(out);
        return;
    }
    u64 raw_utc = 0, local_tick = 0;
    if (sceRtcGetCurrentTick(&raw_utc) < 0) {
        sceRtcGetCurrentClockLocalTime(out);
        return;
    }
    int64_t adj_utc = (int64_t)raw_utc + g_offset_ticks;
    if (adj_utc < 0) {
        sceRtcGetCurrentClockLocalTime(out);
        return;
    }
    u64 synced_utc = (u64)adj_utc;
    if (sceRtcConvertUtcToLocalTime(&synced_utc, &local_tick) < 0 ||
        sceRtcSetTick(out, &local_tick) < 0) {
        sceRtcGetCurrentClockLocalTime(out);
    }
}

int timeSyncIsSynced(void) {
    return g_synced;
}

long timeSyncOffsetSec(void) {
    u64 freq = sceRtcGetTickResolution();
    return freq ? (long)(g_offset_ticks / (int64_t)freq) : 0;
}

void timeSyncStatus(char *buf, int len) {
    ScePspDateTime lt;
    timeSyncGetLocal(&lt);
    snprintf(buf, len, "synced=%d src=%s offset=%+lds local=%04d-%02d-%02d %02d:%02d:%02d",
             g_synced, g_synced ? (g_sync_tls ? "tls-date" : "http-date") : "rtc",
             timeSyncOffsetSec(),
             lt.year, lt.month, lt.day, lt.hour, lt.minute, lt.second);
}
