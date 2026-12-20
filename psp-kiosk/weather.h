#ifndef PSPKIOSK_WEATHER_H
#define PSPKIOSK_WEATHER_H

#define WEATHER_MAX_HOURLY 24
#define WEATHER_MAX_DAILY  7

typedef struct {
    int  valid;
    char label[16];     /* "14:00" for hourly, "Today"/"Tue" for daily */
    char condition[24];
    int  has_temp;
    float temp;
    int  has_templow;
    float templow;
    int  has_precip_prob;
    int  precip_prob;
    int  has_precip;
    float precip;
} WeatherRow;

typedef struct {
    int  valid;
    int  available;
    char name[48];
    char condition[24];
    int  has_temp;
    float temp;
    int  has_apparent;
    float apparent;
    int  has_humidity;
    int  humidity;
    int  has_wind_ms;
    float wind_ms;
    int  has_gust_ms;
    float gust_ms;
    int  has_uv;
    float uv;
    int  has_pressure;
    float pressure;
    int  has_visibility;
    float visibility;
    char temp_unit[8];
    char pressure_unit[12];
    char visibility_unit[12];
    char precip_unit[12];
    char updated_at[32];
    int  hourly_count;
    WeatherRow hourly[WEATHER_MAX_HOURLY];
    int  daily_count;
    WeatherRow daily[WEATHER_MAX_DAILY];
} WeatherData;

extern WeatherData g_weather;

/* Parse a broker `weather` WS frame JSON into g_weather. Returns 0 on ok. */
int weatherParseFrame(const char *json);

/* Human-readable title for an HA condition string. */
const char *weatherConditionTitle(const char *cond);

#endif
