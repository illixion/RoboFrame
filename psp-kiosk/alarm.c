#include "alarm.h"
#include "netdbg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ALARMS_FILE "alarms.cfg"

AlarmState g_alarms;

static int dayOfWeek(int year, int month, int day) {
    /* Sakamoto's algorithm: 0 = Sun .. 6 = Sat */
    static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (month < 3) year--;
    return (year + year / 4 - year / 100 + year / 400 + t[month - 1] + day) % 7;
}

static int dayKey(const ScePspDateTime *t) {
    return t->year * 10000 + t->month * 100 + t->day;
}

static int minuteKey(const ScePspDateTime *t) {
    return ((t->month * 100 + t->day) * 100 + t->hour) * 100 + t->minute;
}

void alarmLoad(void) {
    memset(&g_alarms, 0, sizeof(g_alarms));
    g_alarms.ringing_index = -1;
    g_alarms.last_fire_key = -1;

    FILE *f = fopen(ALARMS_FILE, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f) && g_alarms.count < ALARM_MAX) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!line[0] || line[0] == '#') continue;
        int en = 0, hr = 7, mn = 0, mask = 0;
        char label[24] = "";
        int fields = sscanf(line, "%d,%d,%d,%d,%23[^\r\n]",
                            &en, &hr, &mn, &mask, label);
        if (fields >= 4) {
            AlarmEntry *a = &g_alarms.items[g_alarms.count++];
            a->enabled = en ? 1 : 0;
            a->hour = (hr >= 0 && hr <= 23) ? hr : 7;
            a->minute = (mn >= 0 && mn <= 59) ? mn : 0;
            a->days_mask = mask & 0x7F;
            snprintf(a->label, sizeof(a->label), "%s", label[0] ? label : "Alarm");
        }
    }
    fclose(f);
    netdbgLog("alarm: loaded %d alarm(s)", g_alarms.count);
}

void alarmSave(void) {
    FILE *f = fopen(ALARMS_FILE, "w");
    if (!f) {
        netdbgLog("alarm: failed to save %s", ALARMS_FILE);
        return;
    }
    fprintf(f, "# enabled,hour,minute,days_mask,label\n");
    for (int i = 0; i < g_alarms.count; i++) {
        AlarmEntry *a = &g_alarms.items[i];
        fprintf(f, "%d,%d,%d,%d,%s\n",
                a->enabled ? 1 : 0, a->hour, a->minute,
                a->days_mask & 0x7F, a->label[0] ? a->label : "Alarm");
    }
    fclose(f);
}

int alarmTick(const ScePspDateTime *now) {
    if (g_alarms.ringing) return 0;
    int mkey = minuteKey(now);
    if (mkey == g_alarms.last_fire_key) return 0;

    /* Check active snooze first. */
    if (g_alarms.snooze_active &&
        dayKey(now) == g_alarms.snooze_day_key &&
        now->hour == g_alarms.snooze_hour &&
        now->minute == g_alarms.snooze_minute) {
        g_alarms.snooze_active = 0;
        g_alarms.last_fire_key = mkey;
        g_alarms.ringing = 1;
        g_alarms.ringing_hour = now->hour;
        g_alarms.ringing_minute = now->minute;
        netdbgLog("alarm: snooze firing %02d:%02d (%s)",
                  now->hour, now->minute, g_alarms.ringing_label);
        return 1;
    }

    int dow = dayOfWeek(now->year, now->month, now->day);
    int dow_bit = 1 << dow;

    for (int i = 0; i < g_alarms.count; i++) {
        AlarmEntry *a = &g_alarms.items[i];
        if (!a->enabled) continue;
        if (a->hour != now->hour || a->minute != now->minute) continue;
        if (a->days_mask != ALARM_DAYS_ONCE && !(a->days_mask & dow_bit)) continue;

        g_alarms.last_fire_key = mkey;
        g_alarms.ringing = 1;
        g_alarms.ringing_index = i;
        g_alarms.ringing_hour = a->hour;
        g_alarms.ringing_minute = a->minute;
        snprintf(g_alarms.ringing_label, sizeof(g_alarms.ringing_label),
                 "%s", a->label[0] ? a->label : "Alarm");
        netdbgLog("alarm: firing #%d %02d:%02d (%s)",
                  i, a->hour, a->minute, g_alarms.ringing_label);
        return 1;
    }
    return 0;
}

void alarmDismiss(void) {
    if (!g_alarms.ringing) return;
    int idx = g_alarms.ringing_index;
    g_alarms.ringing = 0;
    g_alarms.snooze_active = 0;
    if (idx >= 0 && idx < g_alarms.count &&
        g_alarms.items[idx].days_mask == ALARM_DAYS_ONCE) {
        g_alarms.items[idx].enabled = 0;
        alarmSave();
    }
    g_alarms.ringing_index = -1;
    netdbgLog("alarm: dismissed");
}

void alarmSnooze(int minutes, const ScePspDateTime *now) {
    if (!g_alarms.ringing) return;
    if (minutes < 1) minutes = 9;
    int total = now->hour * 60 + now->minute + minutes;
    int day_offset = total / (24 * 60);
    total %= (24 * 60);

    g_alarms.ringing = 0;
    g_alarms.snooze_active = 1;
    g_alarms.snooze_hour = total / 60;
    g_alarms.snooze_minute = total % 60;
    g_alarms.snooze_day_key = dayKey(now) + day_offset;
    /* Note: month rollover edge is harmless for a quick bedtime snooze;
     * compute properly for the 28/30/31 boundary. */
    if (day_offset > 0) {
        static const int mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
        int y = now->year, m = now->month, d = now->day + day_offset;
        int dim = mdays[m - 1];
        if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) dim = 29;
        if (d > dim) {
            d = 1;
            m++;
            if (m > 12) { m = 1; y++; }
        }
        g_alarms.snooze_day_key = y * 10000 + m * 100 + d;
    }
    netdbgLog("alarm: snoozed for %d min -> %02d:%02d",
              minutes, g_alarms.snooze_hour, g_alarms.snooze_minute);
}

void alarmTriggerTest(const ScePspDateTime *now, const char *label) {
    g_alarms.ringing = 1;
    g_alarms.ringing_index = -1;
    g_alarms.ringing_hour = now->hour;
    g_alarms.ringing_minute = now->minute;
    snprintf(g_alarms.ringing_label, sizeof(g_alarms.ringing_label),
             "%s", (label && label[0]) ? label : "Test alarm");
    netdbgLog("alarm: test triggered (%s)", g_alarms.ringing_label);
}

void alarmFormatDays(int mask, char *out, int outlen) {
    mask &= 0x7F;
    if (mask == ALARM_DAYS_ONCE) {
        snprintf(out, outlen, "Once");
    } else if (mask == ALARM_DAYS_DAILY) {
        snprintf(out, outlen, "Daily");
    } else if (mask == ALARM_DAYS_WEEKDAYS) {
        snprintf(out, outlen, "Wkdays");
    } else if (mask == ALARM_DAYS_WEEKENDS) {
        snprintf(out, outlen, "Wkends");
    } else {
        static const char *L = "SMTWTFS";
        char buf[8];
        for (int i = 0; i < 7; i++) buf[i] = (mask & (1 << i)) ? L[i] : '-';
        buf[7] = 0;
        snprintf(out, outlen, "%s", buf);
    }
}

int alarmNextSummary(char *out, int outlen) {
    if (g_alarms.snooze_active) {
        snprintf(out, outlen, "SNZ %02d:%02d",
                 g_alarms.snooze_hour, g_alarms.snooze_minute);
        return 0;
    }
    for (int i = 0; i < g_alarms.count; i++) {
        if (g_alarms.items[i].enabled) {
            snprintf(out, outlen, "ALM %02d:%02d",
                     g_alarms.items[i].hour, g_alarms.items[i].minute);
            return 0;
        }
    }
    out[0] = 0;
    return -1;
}

int alarmNextDaysPreset(int mask) {
    mask &= 0x7F;
    if (mask == ALARM_DAYS_ONCE) return ALARM_DAYS_DAILY;
    if (mask == ALARM_DAYS_DAILY) return ALARM_DAYS_WEEKDAYS;
    if (mask == ALARM_DAYS_WEEKDAYS) return ALARM_DAYS_WEEKENDS;
    return ALARM_DAYS_ONCE;
}

int alarmAddDefault(void) {
    if (g_alarms.count >= ALARM_MAX) return -1;
    int idx = g_alarms.count++;
    AlarmEntry *a = &g_alarms.items[idx];
    a->enabled = 1;
    a->hour = 7;
    a->minute = 30;
    a->days_mask = ALARM_DAYS_DAILY;
    snprintf(a->label, sizeof(a->label), "Alarm %d", idx + 1);
    alarmSave();
    return idx;
}

void alarmDelete(int index) {
    if (index < 0 || index >= g_alarms.count) return;
    for (int i = index; i < g_alarms.count - 1; i++)
        g_alarms.items[i] = g_alarms.items[i + 1];
    g_alarms.count--;
    alarmSave();
}
