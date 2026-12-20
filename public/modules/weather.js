// Weather widget (top-left). The server's `weather` frame carries current
// conditions plus hourly/daily forecasts from one Home Assistant weather
// entity; this renders them into #weather. Hidden until the first frame, and
// with `noweather=1`. Layout, density tiers, labels, wind conversion and
// precipitation formatting match RoboFrameKit's RoboFrameWeatherCard used by
// swift-kiosk and NativeClient.

import { params } from './config.js';

const ICONS = {
    'clear-night': '🌙', cloudy: '☁️', exceptional: '⚠️', fog: '🌫️', hail: '🌨️',
    lightning: '🌩️', 'lightning-rainy': '⛈️', partlycloudy: '⛅', pouring: '🌧️',
    rainy: '🌦️', snowy: '🌨️', 'snowy-rainy': '🌨️', sunny: '☀️', windy: '💨',
    'windy-variant': '💨',
};

const WIND_TO_MS = {
    'm/s': 1, 'km/h': 1 / 3.6, kmh: 1 / 3.6, mph: 0.44704, kn: 1852 / 3600,
    kt: 1852 / 3600, 'ft/s': 0.3048, 'in/s': 0.0254, 'cm/s': 0.01, 'mm/s': 0.001,
};

let lastPayload = null;
let lastDensity = null;
let resizeBound = false;

export function weatherIcon(condition) {
    return ICONS[condition] || '🌡️';
}

export function weatherTitle(condition) {
    if (condition === 'partlycloudy') return 'Partly cloudy';
    return String(condition || 'unknown').replace(/[-_]/g, ' ')
        .replace(/^./, (c) => c.toUpperCase());
}

export function weatherDensity(width = window.innerWidth, height = window.innerHeight) {
    if (width >= 1100 && height >= 720) return 'detailed';
    if (width >= 640 && height >= 520) return 'medium';
    return 'compact';
}

function metersPerSecond(value, unit) {
    const key = String(unit || '').trim().toLowerCase();
    return value * (WIND_TO_MS[key] ?? 1);
}

function formatNumber(value) {
    return String(Math.round(value * 10) / 10);
}

function formatPrecipitation(value, unit) {
    if (typeof value !== 'number' || !Number.isFinite(value) || value <= 0) return null;
    const tenths = Math.round(value * 10);
    if (tenths <= 0) return null;
    return formatNumber(tenths / 10) + (unit || '');
}

function degrees(value, unit) {
    return value == null || !Number.isFinite(value) ? '—' : `${Math.round(value)}${unit}`;
}

function localDayKey(date) {
    return `${date.getFullYear()}-${date.getMonth()}-${date.getDate()}`;
}

function hourLabel(date) {
    return `${String(date.getHours()).padStart(2, '0')}:00`;
}

function dayLabel(date, todayKey) {
    if (localDayKey(date) === todayKey) return 'Today';
    return date.toLocaleDateString([], { weekday: 'short' });
}

function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text != null) node.textContent = text;
    return node;
}

function buildMetrics(payload) {
    const units = payload.units || {};
    const suffix = (u) => (u ? ` ${u}` : '');
    const specs = [
        ['💧', 'Humidity', payload.humidity, '%', true],
        ['💨', 'Wind', payload.windSpeed != null ? metersPerSecond(payload.windSpeed, units.windSpeed) : null, ' m/s', false],
        ['🌬️', 'Gusts', payload.windGustSpeed != null ? metersPerSecond(payload.windGustSpeed, units.windSpeed) : null, ' m/s', false],
        ['🔆', 'UV index', payload.uvIndex, '', false],
        ['🌀', 'Pressure', payload.pressure, suffix(units.pressure), true],
        ['👁️', 'Visibility', payload.visibility, suffix(units.visibility), false],
    ];
    return specs.flatMap(([icon, label, value, unit, whole]) => {
        if (typeof value !== 'number' || !Number.isFinite(value)) return [];
        const formatted = whole ? String(Math.round(value)) : formatNumber(value);
        return [{ icon, label, value: formatted + unit }];
    });
}

function forecastCell(row, isHourly, todayKey, precipUnit, tiled) {
    const cell = el('div', tiled ? 'weather-cell weather-tile' : 'weather-cell');
    const when = new Date(row.datetime);
    cell.append(
        el('div', 'weather-when', isHourly ? hourLabel(when) : dayLabel(when, todayKey)),
        el('div', 'weather-icon', weatherIcon(row.condition)),
        el('div', 'weather-temp', degrees(row.temperature, '°')),
    );
    if (!isHourly && row.templow != null) {
        cell.append(el('div', 'weather-low', degrees(row.templow, '°')));
    }
    if (row.precipitationProbability != null && row.precipitationProbability >= 20) {
        cell.append(el('div', 'weather-rain', `${Math.round(row.precipitationProbability)}%`));
    }
    const precip = formatPrecipitation(row.precipitation, precipUnit);
    if (precip != null) {
        cell.append(el('div', 'weather-precip', precip));
    }
    return cell;
}

function bindResize() {
    if (resizeBound) return;
    resizeBound = true;
    window.addEventListener('resize', () => {
        if (!lastPayload) return;
        const density = weatherDensity();
        if (density !== lastDensity) renderWeather(lastPayload);
    });
}

export function renderWeather(payload) {
    if (!params.ws || Number(params.noweather)) return;
    const root = document.getElementById('weather');
    if (!root || !payload) return;
    lastPayload = payload;
    bindResize();

    const density = weatherDensity();
    lastDensity = density;
    const tiled = density !== 'compact';
    const cellCount = density === 'detailed' ? 6 : 5;

    root.replaceChildren();
    root.hidden = false;
    root.dataset.density = density;

    const unit = payload.units?.temperature || '';
    const precipUnit = (payload.units?.precipitation || '').trim();

    // Current conditions header.
    const now = el('div', 'weather-now');
    now.append(
        el('div', 'weather-now-icon', payload.available ? weatherIcon(payload.condition) : '❗'),
        el('div', 'weather-now-temp', payload.available ? degrees(payload.temperature, unit) : '—'),
    );
    const detail = el('div', 'weather-now-detail');
    detail.append(el('div', 'weather-title', payload.available ? weatherTitle(payload.condition) : 'Weather unavailable'));
    if (payload.available && payload.apparentTemperature != null) {
        detail.append(el('div', 'weather-sub', `Feels like ${degrees(payload.apparentTemperature, unit)}`));
    }
    now.append(detail);
    root.append(now);

    if (!payload.available) return;

    // Measurement tiles (medium & detailed), three to a row.
    if (tiled) {
        const metrics = buildMetrics(payload);
        if (metrics.length) {
            const grid = el('div', 'weather-metrics');
            for (const metric of metrics) {
                const tile = el('div', 'weather-metric weather-tile');
                tile.append(
                    el('div', 'weather-metric-label', `${metric.icon} ${metric.label}`),
                    el('div', 'weather-metric-value', metric.value),
                );
                grid.append(tile);
            }
            root.append(grid);
        }
    }

    // Forecast rows.
    const todayKey = localDayKey(new Date());
    const hourly = (payload.forecast?.hourly || []).slice(0, cellCount);
    const daily = (payload.forecast?.daily || []).slice(0, cellCount);
    const rows = density === 'detailed'
        ? [{ isHourly: true, items: hourly }, { isHourly: false, items: daily }].filter((r) => r.items.length)
        : hourly.length
            ? [{ isHourly: true, items: hourly }]
            : daily.length
                ? [{ isHourly: false, items: daily }]
                : [];

    if (rows.length) {
        if (!tiled) root.append(el('div', 'weather-divider'));
        const list = el('div', 'weather-rows');
        for (const row of rows) {
            const strip = el('div', 'weather-strip');
            strip.style.gridTemplateColumns = `repeat(${row.items.length}, minmax(0, 1fr))`;
            for (const item of row.items) {
                strip.append(forecastCell(item, row.isHourly, todayKey, precipUnit, tiled));
            }
            list.append(strip);
        }
        root.append(list);
    }
}
