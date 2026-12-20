#ifndef PSPKIOSK_UI_H
#define PSPKIOSK_UI_H

#include <intraFont.h>

#define SCR_W 480
#define SCR_H 272
#define BUF_W 512
#define TEX_H 512

typedef struct {
    short u, v;
    unsigned int color;
    short x, y, z;
} UiVertex;

#define UI_VFMT (GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D)

void uiDrawRect(int x0, int y0, int x1, int y1, unsigned int color);
void uiDrawBorder(int x0, int y0, int x1, int y1, int thick, unsigned int color);
void uiDrawWeatherIcon(int cx, int cy, int size, const char *cond);

/* Word-wrap text into lines fitting within max_w pixels. */
void uiDrawWrappedText(intraFont *font, int cx, int y0, int max_w, int line_h,
                       float scale, unsigned int color, const char *text);

/* Compact bottom-right clock + next alarm badge + top-left weather pill. */
void uiDrawHud(intraFont *font, int clock_on, float clock_size, int weather_on);

/* Full-screen Weather Forecast overlay (tab: 0 = hourly, 1 = daily). */
void uiDrawWeatherOverlay(intraFont *font, int tab);

/* Full-screen Alarm Manager overlay. */
void uiDrawAlarmOverlay(intraFont *font, int sel, int edit_field);

/* High-contrast pulsing screen while an alarm is ringing. */
void uiDrawAlarmRinging(intraFont *font, int frame_count, int snooze_min);

/* Full-screen `showText` alert overlay. */
void uiDrawAlertOverlay(intraFont *font, const char *text, unsigned int bg_abgr,
                        const unsigned int *img_pixels, int img_w, int img_h);

/* Tag-list picker overlay. */
void uiDrawTagListOverlay(intraFont *font, int count, int sel,
                          const char *preview);

/* Quick button guide overlay. */
void uiDrawHelpOverlay(intraFont *font, int clock_on, int weather_on,
                       int wifi_up, int wifi_strength, int wifi_channel,
                       unsigned long wifi_uptime_sec);

/* Full-screen persistent Settings overlay. */
#define SETTINGS_COUNT 15
void uiDrawSettingsOverlay(intraFont *font, int sel, int brightness_pct,
                           int display_sync_active);

#endif
