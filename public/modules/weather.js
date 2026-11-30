// Weather widget (top-left). The server's `weather` frame carries current
// conditions plus hourly/daily forecasts from one Home Assistant weather
// entity; this renders them into #weather. Hidden until the first frame, and
// with `noweather=1`. The icon table matches RoboFrameKit's
// RoboFrameWeather.symbol and native-kiosk's weather_emoji.

import { params } from './config.js';

const ICONS = {
    'clear-night': '🌙', cloudy: '☁️', exceptional: '⚠️', fog: '🌫️', hail: '🌨️',
    lightning: '🌩️', 'lightning-rainy': '⛈️', partlycloudy: '⛅', pouring: '🌧️',
    rainy: '🌦️', snowy: '🌨️', 'snowy-rainy': '🌨️', sunny: '☀️', windy: '💨',
    'windy-variant': '💨',
};
const FORECAST_CELLS = 5;

export function weatherIcon(condition) {
    return ICONS[condition] || '🌡️';
}

export function weatherTitle(condition) {
    return String(condition || 'unknown').replace(/[-_]/g, ' ')
        .replace(/^./, (c) => c.toUpperCase());
}

function degrees(value, unit) {
    return value == null ? '—' : `${Math.round(value)}${unit}`;
}

function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text != null) node.textContent = text;
    return node;
}

function forecastCell(row, kind, unit) {
    const cell = el('div', 'weather-cell');
    const when = new Date(row.datetime);
    cell.append(
        el('div', 'weather-when', kind === 'hourly'
            ? when.toLocaleTimeString([], { hour: 'numeric' })
            : when.toLocaleDateString([], { weekday: 'short' })),
        el('div', 'weather-icon', weatherIcon(row.condition)),
        el('div', 'weather-temp', degrees(row.temperature, '°')),
    );
    if (kind === 'daily' && row.templow != null) {
        cell.append(el('div', 'weather-low', degrees(row.templow, '°')));
    }
    if (row.precipitationProbability != null && row.precipitationProbability >= 20) {
        cell.append(el('div', 'weather-rain', `${Math.round(row.precipitationProbability)}%`));
    }
    return cell;
}

export function renderWeather(payload) {
    if (!params.ws || Number(params.noweather)) return;
    const root = document.getElementById('weather');
    if (!root || !payload) return;
    root.replaceChildren();
    root.hidden = false;
    const unit = payload.units?.temperature || '';

    const now = el('div', 'weather-now');
    now.append(
        el('div', 'weather-now-icon', payload.available ? weatherIcon(payload.condition) : '❗'),
        el('div', 'weather-now-temp', payload.available ? degrees(payload.temperature, unit) : '—'),
    );
    const detail = el('div', 'weather-now-detail');
    detail.append(el('div', null, payload.available ? weatherTitle(payload.condition) : 'Weather unavailable'));
    if (payload.available && payload.apparentTemperature != null) {
        detail.append(el('div', 'weather-sub', `Feels like ${degrees(payload.apparentTemperature, unit)}`));
    }
    now.append(detail);
    root.append(now);

    const kind = payload.forecast?.hourly?.length ? 'hourly' : 'daily';
    const rows = (payload.forecast?.[kind] || []).slice(0, FORECAST_CELLS);
    if (rows.length) {
        const strip = el('div', 'weather-strip');
        for (const row of rows) strip.append(forecastCell(row, kind, unit));
        root.append(strip);
    }
}
