#include "ui.h"
#include "config.h"
#include "weather.h"
#include "alarm.h"

#include <pspkernel.h>
#include <pspgu.h>
#include <psprtc.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

void uiDrawRect(int x0, int y0, int x1, int y1, unsigned int color) {
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_TEXTURE_2D);
    UiVertex *v = sceGuGetMemory(2 * sizeof(UiVertex));
    v[0] = (UiVertex){ 0, 0, color, (short)x0, (short)y0, 0 };
    v[1] = (UiVertex){ 0, 0, color, (short)x1, (short)y1, 0 };
    sceKernelDcacheWritebackRange(v, 2 * sizeof(UiVertex));
    sceGuDrawArray(GU_SPRITES, UI_VFMT, 2, 0, v);
    sceGuEnable(GU_TEXTURE_2D);
}

void uiDrawBorder(int x0, int y0, int x1, int y1, int thick, unsigned int color) {
    uiDrawRect(x0, y0, x1, y0 + thick, color);
    uiDrawRect(x0, y1 - thick, x1, y1, color);
    uiDrawRect(x0, y0, x0 + thick, y1, color);
    uiDrawRect(x1 - thick, y0, x1, y1, color);
}

static void drawCircle(int cx, int cy, int r, unsigned int color) {
    /* Approximate filled circle with horizontal rect scanlines (fast, crisp). */
    for (int dy = -r; dy <= r; dy++) {
        int dx = (int)sqrtf((float)(r * r - dy * dy));
        uiDrawRect(cx - dx, cy + dy, cx + dx + 1, cy + dy + 1, color);
    }
}

static void drawCloud(int cx, int cy, int s, unsigned int color) {
    /* Flat pill-shaped base aligned flush with the bottom of the side bumps. */
    int rl = (s * 24) / 100;
    if (rl < 2) rl = 2;
    int rr = (s * 20) / 100;
    if (rr < 2) rr = 2;
    int rt = (s * 30) / 100;
    if (rt < 3) rt = 3;
    int base = cy + (s * 30) / 100;
    int xl = cx - (s * 24) / 100;
    int xr = cx + (s * 24) / 100;
    int xt = cx - (s * 2) / 100;
    int yt = base - (s * 34) / 100;

    drawCircle(xl, base - rl, rl, color);
    drawCircle(xr, base - rr, rr, color);
    drawCircle(xt, yt, rt, color);
    /* Fill bottom bridge strictly between bump centers so corners stay rounded. */
    int bridge_h = (rl < rr ? rl : rr) * 2 - 1;
    if (bridge_h < 2) bridge_h = 2;
    uiDrawRect(xl, base - bridge_h + 1, xr + 1, base + 1, color);
}

static void drawSun(int cx, int cy, int s, unsigned int color) {
    drawCircle(cx, cy, s / 3, color);
    int r1 = s / 2;
    int r2 = s / 2 + s / 5;
    for (int i = 0; i < 8; i++) {
        float ang = (float)i * 0.78539816f;
        int x = cx + (int)(cosf(ang) * (r1 + r2) * 0.5f);
        int y = cy + (int)(sinf(ang) * (r1 + r2) * 0.5f);
        uiDrawRect(x - 1, y - 1, x + 2, y + 2, color);
    }
}

/* ABGR packed colors for GU_COLOR_8888. */
#define COL_WHITE  0xFFFFFFFFu
#define COL_DIM    0xFFBBBBBBu
#define COL_YELLOW 0xFF44D8FFu
#define COL_BLUE   0xFFFFA844u
#define COL_CYAN   0xFFFFFF88u
#define COL_CLOUD  0xFFE6E6E6u
#define COL_GRAY   0xFF888888u
#define COL_GREEN  0xFF66EE66u
#define COL_RED    0xFF5555FFu
#define COL_ORANGE 0xFF4499FFu
#define COL_PANEL  0xD8141418u
#define COL_CARD   0xCC222630u
#define COL_SEL    0xEE3A4E78u

void uiDrawWeatherIcon(int cx, int cy, int size, const char *cond) {
    if (!cond || !cond[0]) {
        drawCloud(cx, cy, size, COL_GRAY);
        return;
    }
    if (!strcmp(cond, "sunny")) {
        drawSun(cx, cy, size, COL_YELLOW);
    } else if (!strcmp(cond, "clear-night")) {
        drawCircle(cx, cy, size / 3 + 1, 0xFFAAEEFFu);
        drawCircle(cx + size / 5, cy - size / 6, size / 3, 0xFF141418u);
    } else if (!strcmp(cond, "partlycloudy")) {
        drawSun(cx - size / 5, cy - size / 5, (size * 2) / 3, COL_YELLOW);
        drawCloud(cx + size / 10, cy + size / 10, (size * 4) / 5, COL_CLOUD);
    } else if (!strcmp(cond, "cloudy") || !strcmp(cond, "fog")) {
        drawCloud(cx, cy, size, !strcmp(cond, "fog") ? COL_GRAY : COL_CLOUD);
    } else if (!strcmp(cond, "rainy") || !strcmp(cond, "pouring")) {
        drawCloud(cx, cy - size / 8, (size * 4) / 5, COL_CLOUD);
        int drops = !strcmp(cond, "pouring") ? 3 : 2;
        for (int i = 0; i < drops; i++) {
            int dx = (i - drops / 2) * (size / 3);
            uiDrawRect(cx + dx - 1, cy + size / 4,
                       cx + dx + 1, cy + size / 2 + 2, COL_BLUE);
        }
    } else if (!strcmp(cond, "snowy") || !strcmp(cond, "hail") ||
               !strcmp(cond, "snowy-rainy")) {
        drawCloud(cx, cy - size / 8, (size * 4) / 5, COL_CLOUD);
        uiDrawRect(cx - size / 3, cy + size / 3, cx - size / 3 + 3, cy + size / 3 + 3, COL_CYAN);
        uiDrawRect(cx, cy + size / 2 - 1, cx + 3, cy + size / 2 + 2, COL_CYAN);
        uiDrawRect(cx + size / 4, cy + size / 3, cx + size / 4 + 3, cy + size / 3 + 3, COL_CYAN);
    } else if (!strcmp(cond, "lightning") || !strcmp(cond, "lightning-rainy")) {
        drawCloud(cx, cy - size / 8, (size * 4) / 5, COL_GRAY);
        uiDrawRect(cx - 2, cy + size / 8, cx + 3, cy + size / 3, COL_YELLOW);
        uiDrawRect(cx - 4, cy + size / 3, cx + 1, cy + size / 2 + 1, COL_YELLOW);
    } else if (!strcmp(cond, "windy") || !strcmp(cond, "windy-variant")) {
        uiDrawRect(cx - size / 2, cy - size / 5, cx + size / 3, cy - size / 5 + 2, COL_CYAN);
        uiDrawRect(cx - size / 3, cy + size / 10, cx + size / 2, cy + size / 10 + 2, COL_CYAN);
    } else {
        drawCircle(cx, cy, size / 4, COL_YELLOW);
    }
}

void uiDrawWrappedText(intraFont *font, int cx, int y0, int max_w, int line_h,
                       float scale, unsigned int color, const char *text) {
    if (!font || !text || !text[0]) return;
    intraFontSetStyle(font, scale, color, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);

    char line[128];
    const char *p = text;
    int y = y0;
    while (*p && y < SCR_H - 12) {
        while (*p == ' ') p++;
        if (!*p) break;
        int llen = 0;
        int last_space = -1;
        while (p[llen] && p[llen] != '\n' && llen < (int)sizeof(line) - 1) {
            line[llen] = p[llen];
            line[llen + 1] = 0;
            if (p[llen] == ' ') last_space = llen;
            if ((int)intraFontMeasureText(font, line) > max_w && llen > 0) {
                if (last_space > 0) llen = last_space;
                break;
            }
            llen++;
        }
        line[llen] = 0;
        intraFontPrint(font, (float)cx, (float)y, line);
        y += line_h;
        p += llen;
        if (*p == '\n') p++;
    }
}

void uiDrawHud(intraFont *font, int clock_on, float clock_size, int weather_on) {
    if (!font) return;
    intraFontActivate(font);

    /* Compact weather pill (top-left). */
    if (weather_on && g_weather.valid && g_weather.available && g_weather.has_temp) {
        char wbuf[64];
        snprintf(wbuf, sizeof(wbuf), "%d%s  %s",
                 (int)(g_weather.temp + (g_weather.temp >= 0 ? 0.5f : -0.5f)),
                 g_weather.temp_unit,
                 weatherConditionTitle(g_weather.condition));
        intraFontSetStyle(font, 0.72f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
        int tw = (int)intraFontMeasureText(font, wbuf);
        uiDrawRect(8, 8, 8 + 26 + tw + 10, 34, 0x90000000);
        uiDrawWeatherIcon(22, 21, 14, g_weather.condition);
        intraFontActivate(font);
        intraFontSetStyle(font, 0.72f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
        intraFontPrint(font, 36.0f, 26.0f, wbuf);
    }

    /* Bottom-right clock + optional next-alarm indicator. */
    if (clock_on) {
        ScePspDateTime t;
        sceRtcGetCurrentClockLocalTime(&t);
        char clk[16];
        snprintf(clk, sizeof(clk), "%02d:%02d", t.hour, t.minute);
        intraFontSetStyle(font, clock_size, 0xEEFFFFFF, 0xFF000000,
                          0.0f, INTRAFONT_ALIGN_RIGHT);
        int tw = (int)intraFontMeasureText(font, clk);
        int th = (int)(16.0f * clock_size);
        char alm[24];
        int has_alm = alarmNextSummary(alm, sizeof(alm)) == 0;
        int box_top = SCR_H - 10 - th - 2 - (has_alm ? 16 : 0);
        uiDrawRect(SCR_W - 8 - tw - 10, box_top, SCR_W - 8 + 6, SCR_H - 4, 0x90000000);
        if (has_alm) {
            intraFontSetStyle(font, 0.58f, COL_YELLOW, 0xFF000000,
                              0.0f, INTRAFONT_ALIGN_RIGHT);
            intraFontPrint(font, SCR_W - 8, (float)(box_top + 13), alm);
            intraFontSetStyle(font, clock_size, 0xEEFFFFFF, 0xFF000000,
                              0.0f, INTRAFONT_ALIGN_RIGHT);
        }
        intraFontPrint(font, SCR_W - 8, SCR_H - 10, clk);
    }
}

void uiDrawWeatherOverlay(intraFont *font, int tab) {
    if (!font) return;
    uiDrawRect(12, 12, SCR_W - 12, SCR_H - 12, COL_PANEL);
    uiDrawBorder(12, 12, SCR_W - 12, SCR_H - 12, 2, 0xFF405070u);

    intraFontActivate(font);
    intraFontSetStyle(font, 0.85f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
    char title[72];
    snprintf(title, sizeof(title), "Weather Forecast%s%s",
             g_weather.name[0] ? " - " : "", g_weather.name);
    intraFontPrint(font, 26.0f, 34.0f, title);

    intraFontSetStyle(font, 0.65f, COL_YELLOW, 0xFF000000, 0.0f, INTRAFONT_ALIGN_RIGHT);
    intraFontPrint(font, SCR_W - 24, 33.0f, tab == 0 ? "[Hourly]  Daily" : "Hourly  [Daily]");

    if (!g_weather.valid || !g_weather.available) {
        intraFontSetStyle(font, 0.85f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
        intraFontPrint(font, SCR_W / 2, SCR_H / 2, "Waiting for weather data from server...");
        intraFontSetStyle(font, 0.62f, COL_GRAY, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
        intraFontPrint(font, SCR_W / 2, SCR_H - 22, "R / O: close");
        return;
    }

    /* Current conditions card. */
    uiDrawRect(24, 46, SCR_W - 24, 112, COL_CARD);
    uiDrawWeatherIcon(58, 79, 34, g_weather.condition);
    intraFontActivate(font);

    char tmp[32];
    if (g_weather.has_temp)
        snprintf(tmp, sizeof(tmp), "%.1f%s", g_weather.temp, g_weather.temp_unit);
    else
        snprintf(tmp, sizeof(tmp), "--");
    intraFontSetStyle(font, 1.35f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
    intraFontPrint(font, 94.0f, 80.0f, tmp);

    intraFontSetStyle(font, 0.72f, COL_CYAN, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
    intraFontPrint(font, 94.0f, 100.0f, weatherConditionTitle(g_weather.condition));

    /* Metrics column on right side of card. */
    char m1[64] = "", m2[64] = "", m3[64] = "";
    if (g_weather.has_humidity)
        snprintf(m1, sizeof(m1), "Hum: %d%%", g_weather.humidity);
    if (g_weather.has_wind_ms)
        snprintf(m2, sizeof(m2), "Wind: %.1f m/s", g_weather.wind_ms);
    if (g_weather.has_pressure)
        snprintf(m3, sizeof(m3), "Pres: %.0f %s", g_weather.pressure, g_weather.pressure_unit);
    intraFontSetStyle(font, 0.65f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
    intraFontPrint(font, 250.0f, 68.0f, m1);
    intraFontPrint(font, 250.0f, 84.0f, m2);
    intraFontPrint(font, 250.0f, 100.0f, m3);

    char m4[64] = "", m5[64] = "";
    if (g_weather.has_apparent)
        snprintf(m4, sizeof(m4), "Feels: %.0f%s", g_weather.apparent, g_weather.temp_unit);
    if (g_weather.has_uv)
        snprintf(m5, sizeof(m5), "UV: %.1f", g_weather.uv);
    intraFontPrint(font, 360.0f, 68.0f, m4);
    intraFontPrint(font, 360.0f, 84.0f, m5);

    /* Forecast strip (hourly or daily). */
    const WeatherRow *rows = tab == 0 ? g_weather.hourly : g_weather.daily;
    int count = tab == 0 ? g_weather.hourly_count : g_weather.daily_count;
    int show = count > 6 ? 6 : count;

    if (show > 0) {
        int area_x = 24, area_w = SCR_W - 48;
        int cell_w = area_w / show;
        for (int i = 0; i < show; i++) {
            const WeatherRow *r = &rows[i];
            int cx = area_x + i * cell_w;
            uiDrawRect(cx + 2, 124, cx + cell_w - 2, 232, COL_CARD);

            intraFontActivate(font);
            intraFontSetStyle(font, 0.64f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
            intraFontPrint(font, (float)(cx + cell_w / 2), 141.0f, r->label);

            uiDrawWeatherIcon(cx + cell_w / 2, 166, 20, r->condition);
            intraFontActivate(font);

            char tb[24];
            if (r->has_temp) snprintf(tb, sizeof(tb), "%.0f deg", r->temp);
            else snprintf(tb, sizeof(tb), "--");
            intraFontSetStyle(font, 0.72f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
            intraFontPrint(font, (float)(cx + cell_w / 2), 196.0f, tb);

            if (tab == 1 && r->has_templow) {
                snprintf(tb, sizeof(tb), "L %.0f", r->templow);
                intraFontSetStyle(font, 0.58f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
                intraFontPrint(font, (float)(cx + cell_w / 2), 211.0f, tb);
            }
            if (r->has_precip_prob && r->precip_prob >= 15) {
                snprintf(tb, sizeof(tb), "%d%% rain", r->precip_prob);
                intraFontSetStyle(font, 0.56f, COL_BLUE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
                intraFontPrint(font, (float)(cx + cell_w / 2), 225.0f, tb);
            }
        }
    } else {
        intraFontSetStyle(font, 0.75f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
        intraFontPrint(font, SCR_W / 2, 180.0f, "No forecast rows available");
    }

    intraFontSetStyle(font, 0.6f, COL_GRAY, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2, SCR_H - 20, "LEFT/RIGHT: Hourly/Daily    L: Alarms    R/O: Close");
}

void uiDrawAlarmOverlay(intraFont *font, int sel, int edit_field) {
    if (!font) return;
    uiDrawRect(12, 12, SCR_W - 12, SCR_H - 12, COL_PANEL);
    uiDrawBorder(12, 12, SCR_W - 12, SCR_H - 12, 2, 0xFF605040u);

    intraFontActivate(font);
    intraFontSetStyle(font, 0.9f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
    intraFontPrint(font, 26.0f, 35.0f, "Alarms");

    ScePspDateTime now;
    sceRtcGetCurrentClockLocalTime(&now);
    char nbuf[32];
    snprintf(nbuf, sizeof(nbuf), "Now %02d:%02d", now.hour, now.minute);
    intraFontSetStyle(font, 0.72f, COL_YELLOW, 0xFF000000, 0.0f, INTRAFONT_ALIGN_RIGHT);
    intraFontPrint(font, SCR_W - 24, 34.0f, nbuf);

    if (g_alarms.count == 0) {
        intraFontSetStyle(font, 0.78f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
        intraFontPrint(font, SCR_W / 2, 130.0f, "No alarms set. Press TRIANGLE to add one.");
    } else {
        int y = 50;
        for (int i = 0; i < g_alarms.count && i < ALARM_MAX; i++) {
            const AlarmEntry *a = &g_alarms.items[i];
            int row_h = 23;
            int is_sel = (i == sel);
            uiDrawRect(24, y, SCR_W - 24, y + row_h - 2, is_sel ? COL_SEL : COL_CARD);

            intraFontActivate(font);
            char tb[16], db[16];
            snprintf(tb, sizeof(tb), "%02d:%02d", a->hour, a->minute);
            alarmFormatDays(a->days_mask, db, sizeof(db));

            unsigned int en_col = a->enabled ? COL_GREEN : COL_GRAY;
            intraFontSetStyle(font, 0.68f, en_col, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
            intraFontPrint(font, 32.0f, (float)(y + 15), a->enabled ? "ON " : "OFF");

            unsigned int hr_col = (is_sel && edit_field == 1) ? COL_YELLOW : COL_WHITE;
            unsigned int mn_col = (is_sel && edit_field == 2) ? COL_YELLOW : COL_WHITE;
            char hb[8], mb[8];
            snprintf(hb, sizeof(hb), "%02d", a->hour);
            snprintf(mb, sizeof(mb), "%02d", a->minute);
            intraFontSetStyle(font, 0.8f, hr_col, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
            intraFontPrint(font, 74.0f, (float)(y + 16), hb);
            intraFontSetStyle(font, 0.8f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
            intraFontPrint(font, 98.0f, (float)(y + 16), ":");
            intraFontSetStyle(font, 0.8f, mn_col, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
            intraFontPrint(font, 106.0f, (float)(y + 16), mb);

            unsigned int dy_col = (is_sel && edit_field == 3) ? COL_YELLOW : COL_CYAN;
            intraFontSetStyle(font, 0.65f, dy_col, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
            intraFontPrint(font, 152.0f, (float)(y + 15), db);

            intraFontSetStyle(font, 0.65f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
            intraFontPrint(font, 232.0f, (float)(y + 15), a->label);

            if (is_sel && edit_field > 0) {
                const char *hint = edit_field == 1 ? "[HR]" :
                                   edit_field == 2 ? "[MIN]" : "[DAYS]";
                intraFontSetStyle(font, 0.58f, COL_YELLOW, 0xFF000000, 0.0f, INTRAFONT_ALIGN_RIGHT);
                intraFontPrint(font, SCR_W - 32, (float)(y + 15), hint);
            }
            y += row_h;
        }
    }

    intraFontSetStyle(font, 0.56f, COL_GRAY, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    if (edit_field == 0) {
        intraFontPrint(font, SCR_W / 2, SCR_H - 22,
                       "UP/DN: select  X: edit  START: on/off  TRI: add  SQ: del  L/O: close");
    } else {
        intraFontPrint(font, SCR_W / 2, SCR_H - 22,
                       "LEFT/RIGHT: field  UP/DN: adjust  X: save/next  O: done");
    }
}

void uiDrawAlarmRinging(intraFont *font, int frame_count, int snooze_min) {
    int pulse = (frame_count / 20) & 1;
    uiDrawRect(0, 0, SCR_W, SCR_H, pulse ? 0xFF202060u : 0xFF101028u);
    if (!font) return;

    ScePspDateTime now;
    sceRtcGetCurrentClockLocalTime(&now);
    char tbuf[16];
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d", now.hour, now.minute);

    intraFontActivate(font);
    intraFontSetStyle(font, 2.4f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2, 118.0f, tbuf);

    intraFontSetStyle(font, 1.0f, COL_YELLOW, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2, 158.0f, g_alarms.ringing_label[0] ? g_alarms.ringing_label : "ALARM");

    char sbuf[48];
    snprintf(sbuf, sizeof(sbuf), "X: Snooze (%d min)", snooze_min);
    uiDrawRect(64, 188, 224, 226, 0xEE304A78u);
    uiDrawRect(256, 188, 416, 226, 0xEE2A2A88u);

    intraFontActivate(font);
    intraFontSetStyle(font, 0.78f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, 144.0f, 212.0f, sbuf);
    intraFontPrint(font, 336.0f, 212.0f, "O / START: Dismiss");
}

void uiDrawAlertOverlay(intraFont *font, const char *text, unsigned int bg_abgr,
                        const unsigned int *img_pixels, int img_w, int img_h) {
    uiDrawRect(0, 0, SCR_W, SCR_H, bg_abgr);
    int text_y = 110;
    if (img_pixels && img_w > 0 && img_h > 0) {
        int x0 = (SCR_W - img_w) / 2;
        int y0 = 16;
        sceGuEnable(GU_TEXTURE_2D);
        sceGuTexMode(GU_PSM_8888, 0, 0, 0);
        sceGuTexImage(0, BUF_W, TEX_H, BUF_W, img_pixels);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
        sceGuTexFilter(GU_LINEAR, GU_LINEAR);
        sceGuTexWrap(GU_CLAMP, GU_CLAMP);
        sceGuTexScale(1.0f, 1.0f);
        sceGuTexOffset(0.0f, 0.0f);
        sceGuTexFlush();
        UiVertex *v = sceGuGetMemory(2 * sizeof(UiVertex));
        v[0] = (UiVertex){ 0, 0, 0xFFFFFFFF, (short)x0, (short)y0, 0 };
        v[1] = (UiVertex){ (short)img_w, (short)img_h, 0xFFFFFFFF, (short)(x0 + img_w), (short)(y0 + img_h), 0 };
        sceKernelDcacheWritebackRange(v, 2 * sizeof(UiVertex));
        sceGuDrawArray(GU_SPRITES, UI_VFMT, 2, 0, v);
        text_y = y0 + img_h + 26;
    }
    if (!font) return;
    intraFontActivate(font);
    uiDrawWrappedText(font, SCR_W / 2, text_y, SCR_W - 48, 24, 1.0f, COL_WHITE, text);
    intraFontSetStyle(font, 0.6f, 0xCCFFFFFF, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2, SCR_H - 16, "X / O: dismiss");
}

void uiDrawTagListOverlay(intraFont *font, int count, int sel,
                          const char *preview) {
    if (!font) return;
    uiDrawRect(40, 96, SCR_W - 40, 176, 0xD0000000);
    uiDrawBorder(40, 96, SCR_W - 40, 176, 2, 0xFF405070u);
    intraFontActivate(font);
    char line[96];
    if (count < 0) {
        snprintf(line, sizeof(line), "Tag list: loading...");
    } else if (sel < 0) {
        snprintf(line, sizeof(line), "Tag list: auto (server default)");
    } else {
        snprintf(line, sizeof(line), "Tag list %d of %d: %.44s",
                 sel, count - 1, (preview && preview[0]) ? preview : "(empty)");
    }
    intraFontSetStyle(font, 0.9f, COL_WHITE, 0xFF000000,
                      0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2, 124, line);
    intraFontSetStyle(font, 0.7f, 0xDDCCCCCC, 0xFF000000,
                      0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2, 156,
                   "UP/DOWN change   X apply   O cancel");
}

void uiDrawHelpOverlay(intraFont *font, int clock_on, int weather_on,
                       int wifi_up, int wifi_strength, int wifi_channel,
                       unsigned long wifi_uptime_sec) {
    if (!font) return;
    uiDrawRect(16, 12, SCR_W - 16, SCR_H - 12, COL_PANEL);
    uiDrawBorder(16, 12, SCR_W - 16, SCR_H - 12, 2, 0xFF405070u);

    intraFontActivate(font);
    intraFontSetStyle(font, 0.88f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
    intraFontPrint(font, 30.0f, 35.0f, "Button Guide");

    char wbuf[64];
    unsigned int wcol = COL_RED;
    if (wifi_up) {
        unsigned long hh = wifi_uptime_sec / 3600;
        unsigned long mm = (wifi_uptime_sec % 3600) / 60;
        unsigned long ss = wifi_uptime_sec % 60;
        if (wifi_strength >= 65) wcol = COL_GREEN;
        else if (wifi_strength >= 35) wcol = COL_YELLOW;
        if (hh > 0)
            snprintf(wbuf, sizeof(wbuf), "WiFi %d%% ch%d  up %lu:%02lu:%02lu",
                     wifi_strength, wifi_channel, hh, mm, ss);
        else
            snprintf(wbuf, sizeof(wbuf), "WiFi %d%% ch%d  up %02lu:%02lu",
                     wifi_strength, wifi_channel, mm, ss);
    } else {
        snprintf(wbuf, sizeof(wbuf), "WiFi offline");
    }
    intraFontSetStyle(font, 0.62f, wcol, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2 + 12, 34.0f, wbuf);

    char hud[32];
    snprintf(hud, sizeof(hud), "HUD: %s", (clock_on || weather_on) ? "ON" : "OFF");
    intraFontSetStyle(font, 0.62f, COL_YELLOW, 0xFF000000, 0.0f, INTRAFONT_ALIGN_RIGHT);
    intraFontPrint(font, SCR_W - 30, 34.0f, hud);

    static const char *LEFT[][2] = {
        { "L",        "Alarms (add/edit/on/off)" },
        { "R",        "Weather Forecast" },
        { "D-RIGHT",  "Next image" },
        { "D-LEFT",   "Previous image" },
        { "TRIANGLE", "Tag-list picker" },
        { "SQUARE",   "Toggle DisplaySync" },
    };
    static const char *RIGHT[][2] = {
        { "X",        "Save / Snooze alarm" },
        { "O (x2)",   "Block / Dismiss alarm" },
        { "START",    "Pause / Dismiss alarm" },
        { "SELECT",   "This button guide" },
        { "HOME",     "Exit to XMB" },
    };

    int y = 60;
    for (int i = 0; i < 6; i++) {
        intraFontSetStyle(font, 0.64f, COL_CYAN, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
        intraFontPrint(font, 30.0f, (float)y, LEFT[i][0]);
        intraFontSetStyle(font, 0.64f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
        intraFontPrint(font, 98.0f, (float)y, LEFT[i][1]);
        y += 26;
    }

    y = 60;
    for (int i = 0; i < 5; i++) {
        intraFontSetStyle(font, 0.64f, COL_CYAN, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
        intraFontPrint(font, 260.0f, (float)y, RIGHT[i][0]);
        intraFontSetStyle(font, 0.64f, COL_DIM, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
        intraFontPrint(font, 318.0f, (float)y, RIGHT[i][1]);
        y += 26;
    }

    intraFontSetStyle(font, 0.56f, COL_GRAY, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2, SCR_H - 22,
                   "SQUARE: Settings   X: HUD   L: Alarms   R: Weather   SELECT/O: close");
}

void uiDrawSettingsOverlay(intraFont *font, int sel, int brightness_pct,
                           int display_sync_active) {
    if (!font) return;
    uiDrawRect(16, 12, SCR_W - 16, SCR_H - 12, COL_PANEL);
    uiDrawBorder(16, 12, SCR_W - 16, SCR_H - 12, 2, 0xFF405070u);

    intraFontActivate(font);
    intraFontSetStyle(font, 0.88f, COL_WHITE, 0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
    intraFontPrint(font, 30.0f, 34.0f, "Settings");

    static const char *LABELS[SETTINGS_COUNT] = {
        "Display Sync",
        "Ratio Mode",
        "Clock HUD",
        "Weather HUD",
        "Clock Size",
        "Brightness",
        "Slide Interval",
        "Fade Duration",
        "Ken Burns",
        "Camera Motion",
        "Cam Pixel Thresh",
        "Cam Motion %",
        "Cam Idle Sleep",
        "Alarm Volume",
        "Audio Volume",
        "Snooze Minutes",
    };

    char vals[SETTINGS_COUNT][32];
    snprintf(vals[0],  sizeof(vals[0]),  "%s", cfg.display_sync ? (display_sync_active ? "ON (driver)" : "ON") : "OFF");
    snprintf(vals[1],  sizeof(vals[1]),  "%s", cfg.ratio_mode == 0 ? "16:9 Match" : "Any Aspect");
    snprintf(vals[2],  sizeof(vals[2]),  "%s", cfg.clock_on ? "ON" : "OFF");
    snprintf(vals[3],  sizeof(vals[3]),  "%s", cfg.weather_on ? "ON" : "OFF");
    snprintf(vals[4],  sizeof(vals[4]),  "%.1fx", cfg.clock_size);
    snprintf(vals[5],  sizeof(vals[5]),  "%d%%", brightness_pct);
    snprintf(vals[6],  sizeof(vals[6]),  "%ds", cfg.dwell_sec);
    snprintf(vals[7],  sizeof(vals[7]),  "%dms", cfg.fade_ms);
    snprintf(vals[8],  sizeof(vals[8]),  "%s", cfg.ken_burns ? "ON" : "OFF");
    snprintf(vals[9],  sizeof(vals[9]),  "%s", cfg.cam_enabled ? "ON" : "OFF");
    snprintf(vals[10], sizeof(vals[10]), "%d", cfg.cam_pixel_thresh);
    snprintf(vals[11], sizeof(vals[11]), "%d%%", cfg.cam_motion_pct);
    snprintf(vals[12], sizeof(vals[12]), "%ds", cfg.cam_idle_sec);
    snprintf(vals[13], sizeof(vals[13]), "%d%%", cfg.alarm_volume);
    snprintf(vals[14], sizeof(vals[14]), "%d%%", cfg.audio_volume);
    snprintf(vals[15], sizeof(vals[15]), "%dm", cfg.alarm_snooze_min);

    char posbuf[24];
    snprintf(posbuf, sizeof(posbuf), "%d / %d", sel + 1, SETTINGS_COUNT);
    intraFontSetStyle(font, 0.62f, COL_GRAY, 0xFF000000, 0.0f, INTRAFONT_ALIGN_RIGHT);
    intraFontPrint(font, SCR_W - 30, 33.0f, posbuf);

    const int VISIBLE = 8;
    int top = sel - VISIBLE / 2;
    if (top > SETTINGS_COUNT - VISIBLE) top = SETTINGS_COUNT - VISIBLE;
    if (top < 0) top = 0;

    for (int i = 0; i < VISIBLE && (top + i) < SETTINGS_COUNT; i++) {
        int idx = top + i;
        int y0 = 46 + i * 24;
        int is_sel = (idx == sel);
        uiDrawRect(28, y0, SCR_W - 28, y0 + 21, is_sel ? COL_SEL : COL_CARD);
        intraFontActivate(font);
        intraFontSetStyle(font, 0.68f, is_sel ? COL_WHITE : COL_DIM,
                          0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
        intraFontPrint(font, 38.0f, (float)(y0 + 15), LABELS[idx]);

        char vline[40];
        if (is_sel) snprintf(vline, sizeof(vline), "< %s >", vals[idx]);
        else snprintf(vline, sizeof(vline), "%s", vals[idx]);
        intraFontSetStyle(font, 0.68f, is_sel ? COL_YELLOW : COL_CYAN,
                          0xFF000000, 0.0f, INTRAFONT_ALIGN_RIGHT);
        intraFontPrint(font, SCR_W - 38, (float)(y0 + 15), vline);
    }

    intraFontSetStyle(font, 0.56f, COL_GRAY, 0xFF000000, 0.0f, INTRAFONT_ALIGN_CENTER);
    intraFontPrint(font, SCR_W / 2, SCR_H - 22,
                   "UP/DOWN select   LEFT/RIGHT adjust (hold)   X toggle   O/SELECT save & close");
}
