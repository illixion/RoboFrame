'use strict';

// Weather widget feed. One Home Assistant `weather.*` entity becomes one
// `weather` frame: current conditions from the entity's state and attributes,
// plus hourly and daily forecasts. Forecasts are not attributes any more (HA
// 2024.3 moved them behind the response-bearing `weather.get_forecasts`
// action), so the broker asks for them on a timer and hands the rows here.
// The frame is the same shape for every client; formatting stays client-side.

const FORECAST_FEATURE = { daily: 1, hourly: 2 };
const FORECAST_LIMIT = { hourly: 24, daily: 7 };

function finite(value) {
    return typeof value === 'number' && Number.isFinite(value) ? value : null;
}

function text(value) {
    return typeof value === 'string' && value ? value : null;
}

// Forecast kinds the entity advertises through `supported_features`.
function supportedForecasts(attributes) {
    const flags = Number(attributes?.supported_features) || 0;
    return Object.keys(FORECAST_FEATURE).filter((kind) => flags & FORECAST_FEATURE[kind]);
}

function normalizeForecastRows(kind, rows) {
    if (!Array.isArray(rows)) return [];
    const now = Date.now();
    return rows
        .map((row) => ({ at: Date.parse(row?.datetime), row }))
        .filter(({ at }) => Number.isFinite(at))
        // An hourly list can open with the hour that just ended.
        .filter(({ at }) => kind !== 'hourly' || at >= now - 3600 * 1000)
        .sort((a, b) => a.at - b.at)
        .slice(0, FORECAST_LIMIT[kind])
        .map(({ at, row }) => ({
            datetime: new Date(at).toISOString(),
            condition: text(row.condition) || 'unknown',
            temperature: finite(row.temperature),
            templow: finite(row.templow),
            precipitationProbability: finite(row.precipitation_probability),
            precipitation: finite(row.precipitation),
            isDaytime: typeof row.is_daytime === 'boolean' ? row.is_daytime : null,
        }));
}

// Builds the `weather` payload. `state` is HA's state object for the entity
// (`{ state, attributes, last_updated }`) or null before the first reading;
// `forecasts` maps kind → raw HA rows.
function buildWeatherPayload(entityId, state, forecasts = {}, forecastFetchedAt = null) {
    const attributes = state?.attributes || {};
    const available = !!state && state.state !== 'unavailable' && state.state !== 'unknown';
    const forecast = {};
    for (const kind of supportedForecasts(attributes)) {
        forecast[kind] = normalizeForecastRows(kind, forecasts[kind]);
    }
    return {
        entity: entityId,
        name: text(attributes.friendly_name) || entityId,
        available,
        condition: available ? state.state : 'unknown',
        temperature: finite(attributes.temperature),
        apparentTemperature: finite(attributes.apparent_temperature),
        humidity: finite(attributes.humidity),
        windSpeed: finite(attributes.wind_speed),
        windGustSpeed: finite(attributes.wind_gust_speed),
        uvIndex: finite(attributes.uv_index),
        pressure: finite(attributes.pressure),
        visibility: finite(attributes.visibility),
        units: {
            temperature: text(attributes.temperature_unit) || '',
            windSpeed: text(attributes.wind_speed_unit) || '',
            pressure: text(attributes.pressure_unit) || '',
            visibility: text(attributes.visibility_unit) || '',
            precipitation: text(attributes.precipitation_unit) || '',
        },
        attribution: text(attributes.attribution),
        updatedAt: text(state?.last_updated),
        forecastFetchedAt,
        forecast,
    };
}

module.exports = { buildWeatherPayload, normalizeForecastRows, supportedForecasts };
