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
    .cam_pixel_thresh = 36,
    .cam_motion_pct = 6,
    .cam_idle_sec = 60,
    .alarm_snooze_min = 9,
    .alarm_volume = 90,
    .audio_volume = 85,
    .display_sync = 0,
    .ratio_mode = 0,
    .ken_burns = 1,
    .netdbg_key = "",
    .netdbg_insecure = 0,
    .tls = 0,
    .tls_ca = "",
    .tls_pin = "",
    .tls_psk = "",
    .tls_psk_id = "",
    .tls_insecure = 0,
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
        else if (!strcmp(k, "display_sync"))     cfg.display_sync = atoi(v);
        else if (!strcmp(k, "ratio_mode"))       cfg.ratio_mode = atoi(v);
        else if (!strcmp(k, "ken_burns"))        cfg.ken_burns = atoi(v);
        else if (!strcmp(k, "netdbg_key"))       snprintf(cfg.netdbg_key, sizeof(cfg.netdbg_key), "%s", v);
        else if (!strcmp(k, "netdbg_insecure"))  cfg.netdbg_insecure = atoi(v);
        else if (!strcmp(k, "tls"))              cfg.tls = atoi(v);
        else if (!strcmp(k, "tls_ca"))           snprintf(cfg.tls_ca, sizeof(cfg.tls_ca), "%s", v);
        else if (!strcmp(k, "tls_pin"))          snprintf(cfg.tls_pin, sizeof(cfg.tls_pin), "%s", v);
        else if (!strcmp(k, "tls_psk"))          snprintf(cfg.tls_psk, sizeof(cfg.tls_psk), "%s", v);
        else if (!strcmp(k, "tls_psk_id"))       snprintf(cfg.tls_psk_id, sizeof(cfg.tls_psk_id), "%s", v);
        else if (!strcmp(k, "tls_insecure"))     cfg.tls_insecure = atoi(v);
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
    cfg.display_sync = cfg.display_sync ? 1 : 0;
    cfg.ratio_mode = cfg.ratio_mode ? 1 : 0;
    cfg.ken_burns = cfg.ken_burns ? 1 : 0;
    cfg.netdbg_insecure = cfg.netdbg_insecure ? 1 : 0;
    cfg.tls = cfg.tls ? 1 : 0;
    cfg.tls_insecure = cfg.tls_insecure ? 1 : 0;
}

int configSave(void) {
    FILE *f = fopen("config.txt.tmp", "w");
    if (!f) return -1;
    fprintf(f, "host=%s\n", cfg.host);
    fprintf(f, "port=%d\n", cfg.port);
    fprintf(f, "token=%s\n", cfg.token);
    fprintf(f, "device_id=%s\n", cfg.device_id);
    if (cfg.extra_query[0]) fprintf(f, "extra_query=%s\n", cfg.extra_query);
    fprintf(f, "dwell_sec=%d\n", cfg.dwell_sec);
    fprintf(f, "fade_ms=%d\n", cfg.fade_ms);
    fprintf(f, "wifi_profile=%d\n", cfg.wifi_profile);
    fprintf(f, "clock=%d\n", cfg.clock_on ? 1 : 0);
    fprintf(f, "clock_size=%.2f\n", cfg.clock_size);
    fprintf(f, "weather=%d\n", cfg.weather_on ? 1 : 0);
    fprintf(f, "lowmem=%d\n", cfg.lowmem ? 1 : 0);
    fprintf(f, "debug_port=%d\n", cfg.debug_port);
    fprintf(f, "cam_enabled=%d\n", cfg.cam_enabled ? 1 : 0);
    fprintf(f, "cam_pixel_thresh=%d\n", cfg.cam_pixel_thresh);
    fprintf(f, "cam_motion_pct=%d\n", cfg.cam_motion_pct);
    fprintf(f, "cam_idle_sec=%d\n", cfg.cam_idle_sec);
    fprintf(f, "alarm_snooze_min=%d\n", cfg.alarm_snooze_min);
    fprintf(f, "alarm_volume=%d\n", cfg.alarm_volume);
    fprintf(f, "audio_volume=%d\n", cfg.audio_volume);
    fprintf(f, "display_sync=%d\n", cfg.display_sync ? 1 : 0);
    fprintf(f, "ratio_mode=%d\n", cfg.ratio_mode ? 1 : 0);
    fprintf(f, "ken_burns=%d\n", cfg.ken_burns ? 1 : 0);
    if (cfg.netdbg_key[0]) fprintf(f, "netdbg_key=%s\n", cfg.netdbg_key);
    if (cfg.netdbg_insecure) fprintf(f, "netdbg_insecure=1\n");
    fprintf(f, "tls=%d\n", cfg.tls ? 1 : 0);
    if (cfg.tls_ca[0]) fprintf(f, "tls_ca=%s\n", cfg.tls_ca);
    if (cfg.tls_pin[0]) fprintf(f, "tls_pin=%s\n", cfg.tls_pin);
    if (cfg.tls_psk[0]) fprintf(f, "tls_psk=%s\n", cfg.tls_psk);
    if (cfg.tls_psk_id[0]) fprintf(f, "tls_psk_id=%s\n", cfg.tls_psk_id);
    if (cfg.tls_insecure) fprintf(f, "tls_insecure=1\n");
    if (fclose(f) != 0) return -1;
    remove("config.txt");
    return rename("config.txt.tmp", "config.txt");
}
