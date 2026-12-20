#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

KioskConfig cfg = {
    .host = "",
    .port = 3123,
    .token = "",
    .device_id = "psp-kiosk",
    .extra_query = "",
    .dwell_sec = 20,
    .fade_ms = 700,
    .wifi_profile = 1,
    .clock_on = 1,
    .clock_size = 1.4f,
    .weather_on = 1,
    .lowmem = 1,
    .debug_port = 9999,
    .cam_enabled = 1,
    .cam_pixel_thresh = 24,
    .cam_motion_pct = 3,
    .cam_idle_sec = 60,
    .alarm_snooze_min = 9,
    .alarm_volume = 90,
    .audio_volume = 85,
};

void configLoad(void) {
    FILE *f = fopen("config.txt", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (line[0] == '#' || line[0] == 0) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        if      (!strcmp(k, "host"))             snprintf(cfg.host, sizeof(cfg.host), "%s", v);
        else if (!strcmp(k, "port"))             cfg.port = atoi(v);
        else if (!strcmp(k, "token"))            snprintf(cfg.token, sizeof(cfg.token), "%s", v);
        else if (!strcmp(k, "device_id"))        snprintf(cfg.device_id, sizeof(cfg.device_id), "%s", v);
        else if (!strcmp(k, "extra_query"))      snprintf(cfg.extra_query, sizeof(cfg.extra_query), "%s", v);
        else if (!strcmp(k, "dwell_sec"))        cfg.dwell_sec = atoi(v);
        else if (!strcmp(k, "fade_ms"))          cfg.fade_ms = atoi(v);
        else if (!strcmp(k, "wifi_profile"))     cfg.wifi_profile = atoi(v);
        else if (!strcmp(k, "clock"))            cfg.clock_on = atoi(v);
        else if (!strcmp(k, "clock_size"))       cfg.clock_size = (float)atof(v);
        else if (!strcmp(k, "weather"))          cfg.weather_on = atoi(v);
        else if (!strcmp(k, "lowmem"))           cfg.lowmem = atoi(v);
        else if (!strcmp(k, "debug_port"))       cfg.debug_port = atoi(v);
        else if (!strcmp(k, "cam_enabled"))      cfg.cam_enabled = atoi(v);
        else if (!strcmp(k, "cam_pixel_thresh")) cfg.cam_pixel_thresh = atoi(v);
        else if (!strcmp(k, "cam_motion_pct"))   cfg.cam_motion_pct = atoi(v);
        else if (!strcmp(k, "cam_idle_sec"))     cfg.cam_idle_sec = atoi(v);
        else if (!strcmp(k, "alarm_snooze_min")) cfg.alarm_snooze_min = atoi(v);
        else if (!strcmp(k, "alarm_volume"))     cfg.alarm_volume = atoi(v);
        else if (!strcmp(k, "audio_volume"))     cfg.audio_volume = atoi(v);
    }
    fclose(f);
    if (cfg.dwell_sec < 3) cfg.dwell_sec = 3;
    if (cfg.fade_ms < 0) cfg.fade_ms = 0;
    if (cfg.cam_pixel_thresh < 4) cfg.cam_pixel_thresh = 4;
    if (cfg.cam_pixel_thresh > 200) cfg.cam_pixel_thresh = 200;
    if (cfg.cam_motion_pct < 1) cfg.cam_motion_pct = 1;
    if (cfg.cam_motion_pct > 100) cfg.cam_motion_pct = 100;
    if (cfg.cam_idle_sec < 5) cfg.cam_idle_sec = 5;
    if (cfg.alarm_snooze_min < 1) cfg.alarm_snooze_min = 1;
    if (cfg.alarm_volume < 0) cfg.alarm_volume = 0;
    if (cfg.alarm_volume > 100) cfg.alarm_volume = 100;
    if (cfg.audio_volume < 0) cfg.audio_volume = 0;
    if (cfg.audio_volume > 100) cfg.audio_volume = 100;
}
