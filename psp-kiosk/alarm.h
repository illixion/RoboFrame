#ifndef PSPKIOSK_ALARM_H
#define PSPKIOSK_ALARM_H

#include <psprtc.h>

#define ALARM_MAX 8

/* days_mask bits: bit 0 = Sun, bit 1 = Mon, ..., bit 6 = Sat.
 * days_mask == 0 means one-shot (auto-disables when dismissed). */
#define ALARM_DAYS_ONCE     0x00
#define ALARM_DAYS_WEEKDAYS 0x3E  /* Mon-Fri */
#define ALARM_DAYS_WEEKENDS 0x41  /* Sat-Sun */
#define ALARM_DAYS_DAILY    0x7F

typedef struct {
    int  enabled;
    int  hour;          /* 0..23 */
    int  minute;        /* 0..59 */
    int  days_mask;     /* bitmask or ALARM_DAYS_ONCE */
    char label[24];
} AlarmEntry;

typedef struct {
    AlarmEntry items[ALARM_MAX];
    int count;
    int ringing;            /* 1 while an alarm is actively sounding */
    int ringing_index;      /* index in items, or -1 for test/snooze */
    char ringing_label[24];
    int ringing_hour;
    int ringing_minute;
    int last_fire_key;      /* YYYYMMDDHHMM dedup so it only triggers once/min */
    int snooze_active;
    int snooze_hour;
    int snooze_minute;
    int snooze_day_key;     /* YYYYMMDD */
} AlarmState;

extern AlarmState g_alarms;

void alarmLoad(void);
void alarmSave(void);

/* Check RTC once per second or frame. Returns 1 on the edge when an alarm
 * starts ringing. */
int  alarmTick(const ScePspDateTime *now);

void alarmDismiss(void);
void alarmSnooze(int minutes, const ScePspDateTime *now);
void alarmTriggerTest(const ScePspDateTime *now, const char *label);

/* Format short summary of repeat mask (e.g. "Daily", "Wkdays", "Once"). */
void alarmFormatDays(int mask, char *out, int outlen);

/* Find the next enabled alarm label/time (returns 0 if found, -1 if none). */
int  alarmNextSummary(char *out, int outlen);

/* Cycle repeat mask through common presets: Once -> Daily -> Weekdays -> Weekends. */
int  alarmNextDaysPreset(int mask);

/* Add a default alarm (07:30 Daily). Returns index or -1 if full. */
int  alarmAddDefault(void);
void alarmDelete(int index);

#endif
