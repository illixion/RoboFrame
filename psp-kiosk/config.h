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
    /* Security settings */
    char netdbg_key[68];    /* 64 hex chars = 256-bit PSK for RFS1 netdbg */
    int  netdbg_insecure;   /* 1 = explicit opt-in plaintext netdbg fallback */
    int  tls;               /* 1 = use TLS 1.2 (HTTPS/WSS) for server */
    char tls_ca[128];       /* path to PEM CA bundle (e.g. ca.pem) */
    char tls_pin[68];       /* 64 hex chars = SHA-256 leaf cert fingerprint */
    char tls_psk[68];       /* 64 hex chars = ECDHE-PSK key */
    char tls_psk_id[64];    /* optional PSK identity (defaults to device_id) */
    int  tls_insecure;      /* 1 = explicit opt-in skip cert verification */
} KioskConfig;

extern KioskConfig cfg;

void configLoad(void);
int  configSave(void);

#endif
