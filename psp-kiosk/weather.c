#include "weather.h"

#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

WeatherData g_weather;

static float windToMs(double val, const char *unit) {
    if (!unit || !unit[0]) return (float)val;
    if (!strcasecmp(unit, "m/s")) return (float)val;
    if (!strcasecmp(unit, "km/h") || !strcasecmp(unit, "kmh")) return (float)(val / 3.6);
    if (!strcasecmp(unit, "mph")) return (float)(val * 0.44704);
    if (!strcasecmp(unit, "kn") || !strcasecmp(unit, "kt")) return (float)(val * (1852.0 / 3600.0));
    if (!strcasecmp(unit, "ft/s")) return (float)(val * 0.3048);
    return (float)val;
}

static void copyStr(char *dst, int dstlen, const cJSON *item) {
    if (cJSON_IsString(item) && item->valuestring)
        snprintf(dst, dstlen, "%s", item->valuestring);
    else
        dst[0] = 0;
}

/* Parse ISO-8601 datetime ("2026-12-20T14:00:00.000Z" or "+02:00") into a
 * short display label. Uses UTC offset if present; otherwise prints the
 * wall-clock time straight from the string so timezone quirks never break it. */
static void formatWhenLabel(const char *iso, int is_hourly, char *out, int outlen) {
    out[0] = 0;
    if (!iso || strlen(iso) < 13) return;

    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0;
    if (sscanf(iso, "%4d-%2d-%2dT%2d:%2d", &yr, &mo, &dy, &hr, &mn) < 4) {
        snprintf(out, outlen, "%.5s", iso);
        return;
    }

    if (is_hourly) {
        snprintf(out, outlen, "%02d:%02d", hr, mn);
        return;
    }

    /* Zeller/mktime weekday name (no tz shift needed for calendar date). */
    struct tm tm_val;
    memset(&tm_val, 0, sizeof(tm_val));
    tm_val.tm_year = yr - 1900;
    tm_val.tm_mon = mo - 1;
    tm_val.tm_mday = dy;
    tm_val.tm_hour = 12;
    mktime(&tm_val);
    static const char *DAYS[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    int wd = (tm_val.tm_wday >= 0 && tm_val.tm_wday < 7) ? tm_val.tm_wday : 0;
    snprintf(out, outlen, "%s %d", DAYS[wd], dy);
}

static int parseForecastArray(const cJSON *arr, int is_hourly,
                              WeatherRow *out, int max_rows) {
    if (!cJSON_IsArray(arr)) return 0;
    int n = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (n >= max_rows) break;
        if (!cJSON_IsObject(item)) continue;
        WeatherRow *r = &out[n];
        memset(r, 0, sizeof(*r));
        r->valid = 1;
        const cJSON *dt = cJSON_GetObjectItemCaseSensitive(item, "datetime");
        if (cJSON_IsString(dt)) formatWhenLabel(dt->valuestring, is_hourly, r->label, sizeof(r->label));
        copyStr(r->condition, sizeof(r->condition),
                cJSON_GetObjectItemCaseSensitive(item, "condition"));
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(item, "temperature");
        if (cJSON_IsNumber(t)) { r->has_temp = 1; r->temp = (float)t->valuedouble; }
        const cJSON *tl = cJSON_GetObjectItemCaseSensitive(item, "templow");
        if (cJSON_IsNumber(tl)) { r->has_templow = 1; r->templow = (float)tl->valuedouble; }
        const cJSON *pp = cJSON_GetObjectItemCaseSensitive(item, "precipitationProbability");
        if (cJSON_IsNumber(pp)) { r->has_precip_prob = 1; r->precip_prob = (int)(pp->valuedouble + 0.5); }
        const cJSON *pr = cJSON_GetObjectItemCaseSensitive(item, "precipitation");
        if (cJSON_IsNumber(pr)) { r->has_precip = 1; r->precip = (float)pr->valuedouble; }
        n++;
    }
    return n;
}

int weatherParseFrame(const char *json) {
    cJSON *root = cJSON_Parse(json);
    if (!root) return -1;

    const cJSON *p = cJSON_GetObjectItemCaseSensitive(root, "payload");
    if (!cJSON_IsObject(p)) {
        cJSON_Delete(root);
        return -1;
    }

    WeatherData w;
    memset(&w, 0, sizeof(w));
    w.valid = 1;
    const cJSON *avail = cJSON_GetObjectItemCaseSensitive(p, "available");
    w.available = cJSON_IsBool(avail) ? cJSON_IsTrue(avail) : 1;

    copyStr(w.name, sizeof(w.name), cJSON_GetObjectItemCaseSensitive(p, "name"));
    copyStr(w.condition, sizeof(w.condition), cJSON_GetObjectItemCaseSensitive(p, "condition"));
    copyStr(w.updated_at, sizeof(w.updated_at), cJSON_GetObjectItemCaseSensitive(p, "updatedAt"));

    const cJSON *units = cJSON_GetObjectItemCaseSensitive(p, "units");
    char wind_unit[16] = "m/s";
    if (cJSON_IsObject(units)) {
        copyStr(w.temp_unit, sizeof(w.temp_unit), cJSON_GetObjectItemCaseSensitive(units, "temperature"));
        copyStr(w.pressure_unit, sizeof(w.pressure_unit), cJSON_GetObjectItemCaseSensitive(units, "pressure"));
        copyStr(w.visibility_unit, sizeof(w.visibility_unit), cJSON_GetObjectItemCaseSensitive(units, "visibility"));
        copyStr(w.precip_unit, sizeof(w.precip_unit), cJSON_GetObjectItemCaseSensitive(units, "precipitation"));
        const cJSON *wu = cJSON_GetObjectItemCaseSensitive(units, "windSpeed");
        if (cJSON_IsString(wu) && wu->valuestring)
            snprintf(wind_unit, sizeof(wind_unit), "%s", wu->valuestring);
    }
    if (!w.temp_unit[0]) snprintf(w.temp_unit, sizeof(w.temp_unit), "C");

    const cJSON *it;
    if (cJSON_IsNumber(it = cJSON_GetObjectItemCaseSensitive(p, "temperature"))) {
        w.has_temp = 1; w.temp = (float)it->valuedouble;
    }
    if (cJSON_IsNumber(it = cJSON_GetObjectItemCaseSensitive(p, "apparentTemperature"))) {
        w.has_apparent = 1; w.apparent = (float)it->valuedouble;
    }
    if (cJSON_IsNumber(it = cJSON_GetObjectItemCaseSensitive(p, "humidity"))) {
        w.has_humidity = 1; w.humidity = (int)(it->valuedouble + 0.5);
    }
    if (cJSON_IsNumber(it = cJSON_GetObjectItemCaseSensitive(p, "windSpeed"))) {
        w.has_wind_ms = 1; w.wind_ms = windToMs(it->valuedouble, wind_unit);
    }
    if (cJSON_IsNumber(it = cJSON_GetObjectItemCaseSensitive(p, "windGustSpeed"))) {
        w.has_gust_ms = 1; w.gust_ms = windToMs(it->valuedouble, wind_unit);
    }
    if (cJSON_IsNumber(it = cJSON_GetObjectItemCaseSensitive(p, "uvIndex"))) {
        w.has_uv = 1; w.uv = (float)it->valuedouble;
    }
    if (cJSON_IsNumber(it = cJSON_GetObjectItemCaseSensitive(p, "pressure"))) {
        w.has_pressure = 1; w.pressure = (float)it->valuedouble;
    }
    if (cJSON_IsNumber(it = cJSON_GetObjectItemCaseSensitive(p, "visibility"))) {
        w.has_visibility = 1; w.visibility = (float)it->valuedouble;
    }

    const cJSON *fc = cJSON_GetObjectItemCaseSensitive(p, "forecast");
    if (cJSON_IsObject(fc)) {
        w.hourly_count = parseForecastArray(
            cJSON_GetObjectItemCaseSensitive(fc, "hourly"), 1,
            w.hourly, WEATHER_MAX_HOURLY);
        w.daily_count = parseForecastArray(
            cJSON_GetObjectItemCaseSensitive(fc, "daily"), 0,
            w.daily, WEATHER_MAX_DAILY);
    }

    g_weather = w;
    cJSON_Delete(root);
    return 0;
}

const char *weatherConditionTitle(const char *cond) {
    if (!cond || !cond[0]) return "Unknown";
    if (!strcmp(cond, "clear-night")) return "Clear night";
    if (!strcmp(cond, "partlycloudy")) return "Partly cloudy";
    if (!strcmp(cond, "lightning-rainy")) return "Thunderstorm";
    if (!strcmp(cond, "snowy-rainy")) return "Sleet";
    if (!strcmp(cond, "windy-variant")) return "Windy";
    if (!strcmp(cond, "sunny")) return "Sunny";
    if (!strcmp(cond, "cloudy")) return "Cloudy";
    if (!strcmp(cond, "fog")) return "Fog";
    if (!strcmp(cond, "hail")) return "Hail";
    if (!strcmp(cond, "lightning")) return "Lightning";
    if (!strcmp(cond, "pouring")) return "Heavy rain";
    if (!strcmp(cond, "rainy")) return "Rain";
    if (!strcmp(cond, "snowy")) return "Snow";
    if (!strcmp(cond, "windy")) return "Windy";
    if (!strcmp(cond, "exceptional")) return "Alert";
    return cond;
}
