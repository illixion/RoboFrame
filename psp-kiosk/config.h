#ifndef PSPKIOSK_CONFIG_H
#define PSPKIOSK_CONFIG_H

typedef struct {
    char host[128];
    int  port;
    char token[128];
    char device_id[64];
    char extra_query[256];  /* appended verbatim to /random */
    int  dwell_sec;
    int  fade_ms;
    int  wifi_profile;
    int  clock_on;
    float clock_size;
    int  weather_on;        /* compact weather badge on slideshow */
    int  lowmem;
    int  debug_port;        /* TCP netdbg console port (0 disables) */
    int  cam_enabled;       /* Go!Cam motion wake/sleep (0 disables) */
    int  cam_pixel_thresh;  /* per-pixel luma diff threshold (1..255) */
    int  cam_motion_pct;    /* % of sampled pixels changed to trigger */
    int  cam_idle_sec;      /* seconds without motion before panel off */
    int  alarm_snooze_min;  /* snooze duration in minutes */
    int  alarm_volume;      /* 0..100 */
    int  audio_volume;      /* 0..100 for network playAudio */
    int  display_sync;      /* 1 = claim displaySync on connect */
    int  ratio_mode;        /* 0 = match 16:9 (1.765), 1 = any aspect */
    int  ken_burns;         /* 1 = slow zoom/pan on still images */
} KioskConfig;

extern KioskConfig cfg;

void configLoad(void);
int  configSave(void);

#endif
